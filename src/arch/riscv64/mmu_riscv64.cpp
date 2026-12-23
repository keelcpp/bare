#include "keel/atomic.h"
#include "keel/bare/cpu.h"
#include "keel/bare/fdt.h"
#include "keel/bare/mmu.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"
#include "keel/memory.h"

extern "C" {
extern keel::u8 __image_start[];
extern keel::u8 __text_start[];
extern keel::u8 __text_end[];
extern keel::u8 __rodata_start[];
extern keel::u8 __rodata_end[];
extern keel::u8 __heap_start[];
}

namespace keel::bare {

namespace {

// Sv48 PTE layout (satp.MODE = 9).
constexpr u64 kSv48Mode   = u64{9} << 60;
constexpr u64 kPteV       = u64{1} << 0;
constexpr u64 kPteR       = u64{1} << 1;
constexpr u64 kPteW       = u64{1} << 2;
constexpr u64 kPteX       = u64{1} << 3;
constexpr u64 kPteU       = u64{1} << 4;
constexpr u64 kPteG       = u64{1} << 5;
constexpr u64 kPteA       = u64{1} << 6;
constexpr u64 kPteD       = u64{1} << 7;
constexpr u64 kPteRswShift = 8u;
constexpr u64 kPteRswMask = u64{3} << kPteRswShift;
constexpr u64 kPtePbmtNc  = u64{1} << 61;
constexpr u64 kPtePbmtIo  = u64{2} << 61;
constexpr u64 kPteLeafMask = kPteR | kPteW | kPteX;
constexpr u64 kPtePpnShift = 10u;
constexpr u64 kPtePpnMask  = 0x003FFFFFFFFFFC00ULL; // bits [53:10]
constexpr u64 kBlock2M     = 2ULL * 1024ULL * 1024ULL;

constexpr u64 kSbiEidRfence = 0x52464E43ULL;
constexpr u64 kSbiFidRemoteFenceI = 0u;

constinit bool g_mmu_ready = false;
constinit bool g_has_svpbmt = false;
constinit u64 g_kernel_root_phys = 0u;
constinit PageBitmapAllocator* g_pt_pool = nullptr;
constinit IrqSpinLock g_mmu_lock{};
constinit IrqSpinLock g_probe_lock{};
constinit Atomic<u64> g_cpu_active_user_root[kMaxCpus]{};

// Fault probe state accessed by bare_riscv64_handle_trap().
volatile u8 g_probe_active = 0u;
volatile bool g_probe_faulted = false;
volatile u64 g_probe_bad_addr = 0u;
volatile u64 g_probe_insn_pc = 0u;

[[nodiscard]] u64* table_virt(u64 table_phys) noexcept {
    return reinterpret_cast<u64*>(as<usize>(kHhdmOffset + table_phys));
}

[[nodiscard]] u64 pa_to_pte(u64 pa, u64 flags) noexcept {
    return ((pa >> 12) << kPtePpnShift) | flags;
}

[[nodiscard]] u64 pte_to_pa(u64 pte) noexcept {
    return ((pte & kPtePpnMask) >> kPtePpnShift) << 12;
}

[[nodiscard]] bool is_table_pte(u64 pte) noexcept {
    return (pte & kPteV) != 0u && (pte & kPteLeafMask) == 0u;
}

[[nodiscard]] bool is_leaf_pte(u64 pte) noexcept {
    return (pte & kPteV) != 0u && (pte & kPteLeafMask) != 0u;
}

[[nodiscard]] u64 alloc_zero_table() noexcept {
    if (!g_pt_pool) return 0u;
    const u64 pa = g_pt_pool->alloc_page();
    if (pa == 0u) return 0u;
    mem_zero(table_virt(pa), kPageSize);
    return pa;
}

[[nodiscard]] u64 encode_pte_attrs(PagePerms perms) noexcept {
    // Eagerly set A|D so hardware without Svadu never traps on first access/write.
    u64 pte = kPteV | kPteA | kPteD;
    if (perms.readable) pte |= kPteR;
    if (perms.writable) pte |= kPteR | kPteW;
    if (perms.executable) pte |= kPteR | kPteX;
    if (perms.user) pte |= kPteU;
    if (perms.global && !perms.user) pte |= kPteG;
    switch (perms.cache) {
    case CacheMode::WriteBack:
        pte |= (u64{0} << kPteRswShift);
        break;
    case CacheMode::DeviceMmio:
        pte |= (u64{1} << kPteRswShift);
        if (g_has_svpbmt) pte |= kPtePbmtIo;
        break;
    case CacheMode::WriteCombining:
        pte |= (u64{2} << kPteRswShift);
        if (g_has_svpbmt) pte |= kPtePbmtNc;
        break;
    }
    return pte;
}

[[nodiscard]] PagePerms decode_pte_perms(u64 pte) noexcept {
    PagePerms perms{};
    perms.readable = (pte & kPteR) != 0u;
    perms.writable = (pte & kPteW) != 0u;
    perms.executable = (pte & kPteX) != 0u;
    perms.user = (pte & kPteU) != 0u;
    perms.global = (pte & kPteG) != 0u;
    const u64 cm = (pte & kPteRswMask) >> kPteRswShift;
    if (cm == 1u) {
        perms.cache = CacheMode::DeviceMmio;
    } else if (cm == 2u) {
        perms.cache = CacheMode::WriteCombining;
    } else {
        perms.cache = CacheMode::WriteBack;
    }
    return perms;
}

[[nodiscard]] usize pt_index(u64 va, u32 level) noexcept {
    // level 0 = L3 [47:39], level 1 = L2 [38:30], level 2 = L1 [29:21], level 3 = L0 [20:12]
    const u32 shift = 12u + (3u - level) * 9u;
    return as<usize>((va >> shift) & 0x1FFu);
}

void sfence_vma_page_local(u64 va) noexcept {
    asm volatile("sfence.vma %0, zero" : : "r"(va) : "memory");
}

void sfence_vma_all_local() noexcept {
    asm volatile("sfence.vma zero, zero" ::: "memory");
}

void remote_tlb_page_cb(void* ctx) noexcept {
    const u64 va = as<u64>(reinterpret_cast<usize>(ctx));
    sfence_vma_page_local(va);
}

void remote_tlb_all_cb(void* /*ctx*/) noexcept {
    sfence_vma_all_local();
}

void broadcast_tlb_page_remote(u64 va) noexcept {
    if (online_cpu_count() > 1u && local_irqs_enabled() && !in_irq_context()) {
        keel::discard(smp_call_on_others_sync(&remote_tlb_page_cb, reinterpret_cast<void*>(as<usize>(va))));
    }
}

void flush_tlb_page(u64 va) noexcept {
    sfence_vma_page_local(va);
    broadcast_tlb_page_remote(va);
}

void flush_tlb_all() noexcept {
    sfence_vma_all_local();
    if (online_cpu_count() > 1u && local_irqs_enabled() && !in_irq_context()) {
        keel::discard(smp_call_on_others_sync(&remote_tlb_all_cb, nullptr));
    }
}

void sbi_remote_fence_i_all() noexcept {
    u64 hart_mask = 0u;
    const u32 online = online_cpu_count();
    for (u32 i = 0u; i < online && i < kMaxCpus; ++i) {
        const u32 hid = cpu_by_id(i).hw_id;
        if (hid < 64u) {
            hart_mask |= (u64{1} << hid);
        }
    }
    if (hart_mask == 0u) return;
    register u64 a0 asm("a0") = hart_mask;
    register u64 a1 asm("a1") = 0u;
    register u64 a6 asm("a6") = kSbiFidRemoteFenceI;
    register u64 a7 asm("a7") = kSbiEidRfence;
    asm volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a6), "r"(a7) : "memory");
}

[[nodiscard]] Error ensure_table_child(u64* tbl, usize idx, u64& out_child_phys) noexcept {
    const u64 entry = tbl[idx];
    if ((entry & kPteV) == 0u) {
        const u64 next_phys = alloc_zero_table();
        if (next_phys == 0u) {
            return Error{ErrorCode::OutOfRange, 0};
        }
        tbl[idx] = pa_to_pte(next_phys, kPteV);
        out_child_phys = next_phys;
        return Error::ok();
    }
    if (!is_table_pte(entry)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    out_child_phys = pte_to_pa(entry);
    return Error::ok();
}

[[nodiscard]] Error split_l1_2m_entry(u64* l1_tbl, usize idx) noexcept {
    const u64 entry = l1_tbl[idx];
    const u64 base_pa = pte_to_pa(entry) & ~(kBlock2M - 1u);
    const u64 attrs = entry & ~kPtePpnMask;
    const u64 pt_pa = alloc_zero_table();
    if (pt_pa == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    u64* l0 = table_virt(pt_pa);
    for (usize i = 0u; i < 512u; ++i) {
        l0[i] = pa_to_pte(base_pa + as<u64>(i) * as<u64>(kPageSize), attrs);
    }
    l1_tbl[idx] = pa_to_pte(pt_pa, kPteV);
    return Error::ok();
}

[[nodiscard]] Error map_page_in_root(u64 root_phys, u64 va, u64 pa, PagePerms perms) noexcept {
    if (!perms.is_wx_valid()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if ((va & as<u64>(kPageMask)) != 0u || (pa & as<u64>(kPageMask)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    u64 cur_phys = root_phys;
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        u64* tbl = table_virt(cur_phys);
        const usize idx = pt_index(va, lvl);
        if (lvl == 2u && is_leaf_pte(tbl[idx])) {
            const Error se = split_l1_2m_entry(tbl, idx);
            if (se.is_err()) return se;
        }
        const Error e = ensure_table_child(tbl, idx, cur_phys);
        if (e.is_err()) return e;
    }
    table_virt(cur_phys)[pt_index(va, 3u)] = pa_to_pte(pa, encode_pte_attrs(perms));
    return Error::ok();
}

void map_2m_block_in_root(u64 root_phys, u64 va, u64 pa, PagePerms perms) noexcept {
    u64 cur_phys = root_phys;
    for (u32 lvl = 0u; lvl < 2u; ++lvl) {
        if (ensure_table_child(table_virt(cur_phys), pt_index(va, lvl), cur_phys).is_err()) {
            return;
        }
    }
    table_virt(cur_phys)[pt_index(va, 2u)] = pa_to_pte(pa & ~(kBlock2M - 1u), encode_pte_attrs(perms));
}

[[nodiscard]] bool is_valid_user_va(u64 va) noexcept {
    return va >= kUserRegionBase && va < kUserSpaceLimit && (va & as<u64>(kPageMask)) == 0u;
}

[[nodiscard]] bool is_user_root_active_local(u64 user_root_phys) noexcept {
    const u32 cid = current_cpu_id();
    return cid < kMaxCpus && g_cpu_active_user_root[cid].load(MemoryOrder::Relaxed) == user_root_phys;
}

[[nodiscard]] bool is_user_root_active_remote(u64 user_root_phys) noexcept {
    const u32 self_cid = current_cpu_id();
    const u32 n = online_cpu_count();
    for (u32 c = 0u; c < n && c < kMaxCpus; ++c) {
        if (c != self_cid && g_cpu_active_user_root[c].load(MemoryOrder::Acquire) == user_root_phys) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] u64 alloc_zero_table_from(PageBitmapAllocator& pages) noexcept {
    const u64 pa = pages.alloc_page();
    if (pa == 0u) return 0u;
    mem_zero(table_virt(pa), kPageSize);
    return pa;
}

void free_user_subtree(PageBitmapAllocator& pages, u64 table_phys, u32 level) noexcept {
    if (table_phys == 0u) return;
    u64* tbl = table_virt(table_phys);
    if (level < 3u) {
        for (usize i = 0u; i < 512u; ++i) {
            const u64 entry = tbl[i];
            if (is_table_pte(entry)) {
                free_user_subtree(pages, pte_to_pa(entry), level + 1u);
            }
        }
    }
    keel::discard(pages.free_pages(table_phys, 1u));
}

} // namespace

bool riscv64_try_recover_fault_probe(u64 scause, u64 stval, u64& sepc) noexcept {
    // Load/Store/AMO access or page fault codes: 5, 7, 13, 15.
    const bool is_mem_fault = (scause == 5u || scause == 7u || scause == 13u || scause == 15u);
    if (g_probe_active == 0u || !is_mem_fault || sepc != g_probe_insn_pc) {
        return false;
    }
    g_probe_faulted = true;
    g_probe_bad_addr = stval;
    const u16 insn = *reinterpret_cast<const u16*>(as<usize>(sepc));
    sepc += ((insn & 3u) != 3u) ? 2u : 4u;
    return true;
}

u64 riscv64_kernel_satp() noexcept {
    return kSv48Mode | (g_kernel_root_phys >> 12);
}

Error riscv64_init_mmu(PageBitmapAllocator& pages, ArrayRef<MemRange> ram_ranges, bool enable_svpbmt) noexcept {
    g_pt_pool = &pages;
    g_has_svpbmt = enable_svpbmt;
    g_kernel_root_phys = alloc_zero_table();
    if (g_kernel_root_phys == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    // Pre-allocate L2 subtrees for L3[0] (identity/low), L3[256..263] (4 TiB HHDM),
    // and L3[384..387] (2 TiB KernelVM) so upper-half growth stays visible in all user address spaces.
    u64 dummy = 0u;
    u64* root = table_virt(g_kernel_root_phys);
    if (ensure_table_child(root, 0u, dummy).is_err()) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const usize hhdm_base_idx = pt_index(kHhdmOffset, 0u);
    for (usize i = 0u; i < 8u; ++i) {
        if (ensure_table_child(root, hhdm_base_idx + i, dummy).is_err()) {
            return Error{ErrorCode::OutOfRange, 0};
        }
    }
    const usize kvm_base_idx = pt_index(kKernelVmBase, 0u);
    for (usize i = 0u; i < 4u; ++i) {
        if (ensure_table_child(root, kvm_base_idx + i, dummy).is_err()) {
            return Error{ErrorCode::OutOfRange, 0};
        }
    }

    // 1. HHDM: map low 2 GiB [0x0000_0000 .. 0x8000_0000) as DeviceMmio (UART, PLIC/APLIC/IMSIC, fw_cfg, ECAM, PCIe MMIO32).
    for (u64 pa = 0u; pa < 0x80000000ULL; pa += kBlock2M) {
        map_2m_block_in_root(g_kernel_root_phys, kHhdmOffset + pa, pa,
                             PagePerms::kernel_rw(CacheMode::DeviceMmio));
    }

    // 2. HHDM: map all discovered RAM banks as WriteBack RW+NX (2 MiB blocks).
    for (usize i = 0u; i < ram_ranges.size(); ++i) {
        const MemRange r = ram_ranges[i];
        if (r.size == 0u) continue;
        const u64 bank_start = r.base & ~(kBlock2M - 1u);
        const u64 end_raw = (r.size > Limits<u64>::kMax - r.base) ? Limits<u64>::kMax : (r.base + r.size);
        const u64 bank_end = (end_raw + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
        for (u64 pa = bank_start; pa < bank_end; pa += kBlock2M) {
            map_2m_block_in_root(g_kernel_root_phys, kHhdmOffset + pa, pa,
                                 PagePerms::kernel_rw(CacheMode::WriteBack));
        }
    }

    // 3. Identity map (supervisor-only, Page 0x0 unmapped for nullptr fault trapping):
    //    Map low MMIO [0x0010_0000 .. 0x8000_0000) as DeviceMmio (keep [0..2MiB) split at 4 KiB without page 0).
    for (u64 pa = 0x00200000ULL; pa < 0x80000000ULL; pa += kBlock2M) {
        map_2m_block_in_root(g_kernel_root_phys, pa, pa,
                             PagePerms::kernel_rw(CacheMode::DeviceMmio));
    }
    for (u64 pa = as<u64>(kPageSize); pa < kBlock2M; pa += as<u64>(kPageSize)) {
        const Error e = map_page_in_root(g_kernel_root_phys, pa, pa,
                                         PagePerms::kernel_rw(CacheMode::DeviceMmio));
        if (e.is_err()) return e;
    }

    const u64 kwin_start = reinterpret_cast<u64>(__image_start) & ~(kBlock2M - 1u);
    const u64 kwin_end = (reinterpret_cast<u64>(__heap_start) + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
    const u64 text_s = align_down_page_u64(reinterpret_cast<u64>(__text_start));
    const u64 text_e = align_up_page_u64(reinterpret_cast<u64>(__text_end));
    const u64 ro_s = align_down_page_u64(reinterpret_cast<u64>(__rodata_start));
    const u64 ro_e = align_up_page_u64(reinterpret_cast<u64>(__rodata_end));

    for (usize i = 0u; i < ram_ranges.size(); ++i) {
        const MemRange r = ram_ranges[i];
        if (r.size == 0u) continue;
        const u64 bank_start = r.base & ~(kBlock2M - 1u);
        const u64 end_raw = (r.size > Limits<u64>::kMax - r.base) ? Limits<u64>::kMax : (r.base + r.size);
        const u64 bank_end = (end_raw + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
        for (u64 blk = bank_start; blk < bank_end; blk += kBlock2M) {
            if (blk >= kUserRegionBase) continue;
            if (blk >= kwin_start && blk < kwin_end) {
                for (u64 pa = blk; pa < blk + kBlock2M; pa += as<u64>(kPageSize)) {
                    PagePerms perms = PagePerms::kernel_rw();
                    if (pa >= text_s && pa < text_e) {
                        perms = PagePerms::kernel_rx();
                    } else if (pa >= ro_s && pa < ro_e) {
                        perms = PagePerms::kernel_ro();
                    }
                    const Error e = map_page_in_root(g_kernel_root_phys, pa, pa, perms);
                    if (e.is_err()) return e;
                }
            } else {
                map_2m_block_in_root(g_kernel_root_phys, blk, blk,
                                     PagePerms::kernel_rw(CacheMode::WriteBack));
            }
        }
    }

    const u64 satp = riscv64_kernel_satp();
    sfence_vma_all_local();
    asm volatile("csrw satp, %0" : : "r"(satp) : "memory");
    sfence_vma_all_local();
    asm volatile("fence.i" ::: "memory");
    g_mmu_ready = true;
    return Error::ok();
}

bool mmu_is_active() noexcept { return g_mmu_ready; }

Error riscv64_map_mmio_2m_range(u64 phys_addr, u64 size_bytes) noexcept {
    if (!g_mmu_ready || phys_addr == 0u || size_bytes == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 s_pa = phys_addr & ~(kBlock2M - 1u);
    const u64 end_raw = (size_bytes > Limits<u64>::kMax - phys_addr)
                            ? Limits<u64>::kMax
                            : (phys_addr + size_bytes);
    const u64 e_pa = (end_raw + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
    if (e_pa > (kHhdmLimit - kHhdmOffset)) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        const PagePerms perms = PagePerms::kernel_rw(CacheMode::DeviceMmio);
        for (u64 pa = s_pa; pa < e_pa; pa += kBlock2M) {
            map_2m_block_in_root(g_kernel_root_phys, kHhdmOffset + pa, pa, perms);
        }
    }
    flush_tlb_all();
    return Error::ok();
}

void* phys_to_virt(u64 phys_addr) noexcept {
    return reinterpret_cast<void*>(as<usize>(kHhdmOffset + phys_addr));
}

u64 virt_to_phys_hhdm(const void* virt_addr) noexcept {
    const u64 va = as<u64>(reinterpret_cast<usize>(virt_addr));
    if (va >= kHhdmOffset && va < kHhdmLimit) {
        return va - kHhdmOffset;
    }
    return 0u;
}

Error mmu_map_page(u64 virt_addr, u64 phys_addr, PagePerms perms) noexcept {
    if (!g_mmu_ready) return Error{ErrorCode::InvalidArgument, 0};
    Error e = Error::ok();
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        e = map_page_in_root(g_kernel_root_phys, virt_addr, phys_addr, perms);
    }
    if (e.is_ok()) flush_tlb_page(virt_addr);
    return e;
}

Error mmu_unmap_page(u64 virt_addr) noexcept {
    if (!g_mmu_ready || (virt_addr & as<u64>(kPageMask)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        u64 cur_phys = g_kernel_root_phys;
        for (u32 lvl = 0u; lvl < 3u; ++lvl) {
            u64* tbl = table_virt(cur_phys);
            const usize idx = pt_index(virt_addr, lvl);
            u64 entry = tbl[idx];
            if (lvl == 2u && is_leaf_pte(entry)) {
                const Error se = split_l1_2m_entry(tbl, idx);
                if (se.is_err()) return se;
                entry = tbl[idx];
            }
            if (!is_table_pte(entry)) {
                return Error{ErrorCode::NotFound, 0};
            }
            cur_phys = pte_to_pa(entry);
        }
        u64* l0 = table_virt(cur_phys);
        const usize idx = pt_index(virt_addr, 3u);
        if ((l0[idx] & kPteV) == 0u) {
            return Error{ErrorCode::NotFound, 0};
        }
        l0[idx] = 0u;
    }
    flush_tlb_page(virt_addr);
    return Error::ok();
}

Error mmu_protect_page(u64 virt_addr, PagePerms perms) noexcept {
    if (!g_mmu_ready || !perms.is_wx_valid() || (virt_addr & as<u64>(kPageMask)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        u64 cur_phys = g_kernel_root_phys;
        for (u32 lvl = 0u; lvl < 3u; ++lvl) {
            u64* tbl = table_virt(cur_phys);
            const usize idx = pt_index(virt_addr, lvl);
            u64 entry = tbl[idx];
            if (lvl == 2u && is_leaf_pte(entry)) {
                const Error se = split_l1_2m_entry(tbl, idx);
                if (se.is_err()) return se;
                entry = tbl[idx];
            }
            if (!is_table_pte(entry)) {
                return Error{ErrorCode::NotFound, 0};
            }
            cur_phys = pte_to_pa(entry);
        }
        u64* l0 = table_virt(cur_phys);
        const usize idx = pt_index(virt_addr, 3u);
        if (!is_leaf_pte(l0[idx])) {
            return Error{ErrorCode::NotFound, 0};
        }
        const u64 pa = pte_to_pa(l0[idx]);
        l0[idx] = pa_to_pte(pa, encode_pte_attrs(perms));
    }
    flush_tlb_page(virt_addr);
    return Error::ok();
}

Optional<u64> mmu_translate(u64 virt_addr) noexcept {
    if (!g_mmu_ready) return kNullOpt;
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = g_kernel_root_phys;
    for (u32 lvl = 0u; lvl < 4u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
        if ((entry & kPteV) == 0u) return kNullOpt;
        if (is_leaf_pte(entry)) {
            const u32 shift = 12u + (3u - lvl) * 9u;
            const u64 blk_mask = (u64{1} << shift) - 1u;
            return (pte_to_pa(entry) & ~blk_mask) | (virt_addr & blk_mask);
        }
        cur_phys = pte_to_pa(entry);
    }
    return kNullOpt;
}

Optional<PagePerms> mmu_query_perms(u64 virt_addr) noexcept {
    if (!g_mmu_ready) return kNullOpt;
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = g_kernel_root_phys;
    for (u32 lvl = 0u; lvl < 4u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
        if ((entry & kPteV) == 0u) return kNullOpt;
        if (is_leaf_pte(entry)) {
            return decode_pte_perms(entry);
        }
        cur_phys = pte_to_pa(entry);
    }
    return kNullOpt;
}

FaultProbeResult mmu_probe_read_u8(u64 virt_addr) noexcept {
    IrqSpinLockGuard guard(g_probe_lock);
    g_probe_faulted = false;
    g_probe_bad_addr = 0u;
    u8 val = 0u;
    u64 tmp_pc = 0u;
    u64 tmp_flag = 0u;
    asm volatile(
        "la   %1, 1f\n"
        "sd   %1, 0(%3)\n"
        "li   %2, 1\n"
        "sb   %2, 0(%4)\n"
        ".option push\n"
        ".option norvc\n"
        "1: lbu %0, 0(%5)\n"
        ".option pop\n"
        "sb   zero, 0(%4)\n"
        : "+r"(val), "=&r"(tmp_pc), "=&r"(tmp_flag)
        : "r"(const_cast<u64*>(&g_probe_insn_pc)),
          "r"(const_cast<u8*>(&g_probe_active)),
          "r"(virt_addr)
        : "memory"
    );
    return FaultProbeResult{g_probe_faulted, g_probe_bad_addr, val};
}

FaultProbeResult mmu_probe_write_u8(u64 virt_addr, u8 val) noexcept {
    IrqSpinLockGuard guard(g_probe_lock);
    g_probe_faulted = false;
    g_probe_bad_addr = 0u;
    u64 tmp_pc = 0u;
    u64 tmp_flag = 0u;
    asm volatile(
        "la   %0, 1f\n"
        "sd   %0, 0(%2)\n"
        "li   %1, 1\n"
        "sb   %1, 0(%3)\n"
        ".option push\n"
        ".option norvc\n"
        "1: sb %5, 0(%4)\n"
        ".option pop\n"
        "sb   zero, 0(%3)\n"
        : "=&r"(tmp_pc), "=&r"(tmp_flag)
        : "r"(const_cast<u64*>(&g_probe_insn_pc)),
          "r"(const_cast<u8*>(&g_probe_active)),
          "r"(virt_addr),
          "r"(val)
        : "memory"
    );
    return FaultProbeResult{g_probe_faulted, g_probe_bad_addr, 0u};
}

Result<u64> mmu_create_user_root(PageBitmapAllocator& pages) noexcept {
    if (!g_mmu_ready) return Error{ErrorCode::InvalidArgument, 0};
    const u64 root_pa = alloc_zero_table_from(pages);
    if (root_pa == 0u) return Error{ErrorCode::OutOfRange, 0};
    IrqSpinLockGuard guard(g_mmu_lock);
    u64* k_l3 = table_virt(g_kernel_root_phys);
    u64* u_l3 = table_virt(root_pa);
    // Share L3[0] (supervisor-only identity/kernel) and upper half L3[256..511] (HHDM + KernelVM).
    u_l3[0] = k_l3[0];
    for (usize i = 256u; i < 512u; ++i) {
        u_l3[i] = k_l3[i];
    }
    return root_pa;
}

Error mmu_destroy_user_root(PageBitmapAllocator& pages, u64 user_root_phys) noexcept {
    if (!g_mmu_ready || user_root_phys == 0u || user_root_phys == g_kernel_root_phys) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (mmu_active_user_root() == user_root_phys) {
        mmu_switch_user_root(0u);
    }
    u64* u_l3 = table_virt(user_root_phys);
    // Walk strictly L3[1..255]; NEVER touch shared [0] or [256..511].
    for (usize i = 1u; i < 256u; ++i) {
        const u64 entry = u_l3[i];
        if (is_table_pte(entry)) {
            free_user_subtree(pages, pte_to_pa(entry), 1u);
            u_l3[i] = 0u;
        }
    }
    return pages.free_pages(user_root_phys, 1u);
}

Error mmu_user_map_page(PageBitmapAllocator& pages,
                        u64 user_root_phys,
                        u64 user_va,
                        u64 phys_addr,
                        PagePerms perms) noexcept {
    if (!g_mmu_ready || user_root_phys == 0u || !perms.user || !perms.is_wx_valid()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (!is_valid_user_va(user_va) || (phys_addr & as<u64>(kPageMask)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    bool need_flush = false;
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        u64 cur_phys = user_root_phys;
        for (u32 lvl = 0u; lvl < 3u; ++lvl) {
            u64* tbl = table_virt(cur_phys);
            const usize idx = pt_index(user_va, lvl);
            const u64 entry = tbl[idx];
            if ((entry & kPteV) == 0u) {
                const u64 next_phys = alloc_zero_table_from(pages);
                if (next_phys == 0u) return Error{ErrorCode::OutOfRange, 0};
                tbl[idx] = pa_to_pte(next_phys, kPteV);
                cur_phys = next_phys;
            } else if (!is_table_pte(entry)) {
                return Error{ErrorCode::InvalidArgument, 0};
            } else {
                cur_phys = pte_to_pa(entry);
            }
        }
        u64* l0 = table_virt(cur_phys);
        const usize idx = pt_index(user_va, 3u);
        need_flush = (l0[idx] & kPteV) != 0u;
        l0[idx] = pa_to_pte(phys_addr, encode_pte_attrs(perms));
        if (need_flush && is_user_root_active_local(user_root_phys)) {
            sfence_vma_page_local(user_va);
        }
    }
    if (need_flush && is_user_root_active_remote(user_root_phys)) {
        broadcast_tlb_page_remote(user_va);
    }
    return Error::ok();
}

Optional<u64> mmu_user_unmap_page(u64 user_root_phys, u64 user_va) noexcept {
    if (!g_mmu_ready || user_root_phys == 0u || !is_valid_user_va(user_va)) {
        return kNullOpt;
    }
    Optional<u64> out = kNullOpt;
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        u64 cur_phys = user_root_phys;
        for (u32 lvl = 0u; lvl < 3u; ++lvl) {
            const u64 entry = table_virt(cur_phys)[pt_index(user_va, lvl)];
            if (!is_table_pte(entry)) return kNullOpt;
            cur_phys = pte_to_pa(entry);
        }
        u64* l0 = table_virt(cur_phys);
        const usize idx = pt_index(user_va, 3u);
        const u64 leaf = l0[idx];
        if (!is_leaf_pte(leaf)) return kNullOpt;
        l0[idx] = 0u;
        out = pte_to_pa(leaf);
        if (is_user_root_active_local(user_root_phys)) {
            sfence_vma_page_local(user_va);
        }
    }
    if (out.has_value() && is_user_root_active_remote(user_root_phys)) {
        broadcast_tlb_page_remote(user_va);
    }
    return out;
}

Error mmu_user_protect_page(u64 user_root_phys, u64 user_va, PagePerms perms) noexcept {
    if (!g_mmu_ready || user_root_phys == 0u || !perms.user || !perms.is_wx_valid() || !is_valid_user_va(user_va)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        u64 cur_phys = user_root_phys;
        for (u32 lvl = 0u; lvl < 3u; ++lvl) {
            const u64 entry = table_virt(cur_phys)[pt_index(user_va, lvl)];
            if (!is_table_pte(entry)) return Error{ErrorCode::NotFound, 0};
            cur_phys = pte_to_pa(entry);
        }
        u64* l0 = table_virt(cur_phys);
        const usize idx = pt_index(user_va, 3u);
        if (!is_leaf_pte(l0[idx])) return Error{ErrorCode::NotFound, 0};
        l0[idx] = pa_to_pte(pte_to_pa(l0[idx]), encode_pte_attrs(perms));
        if (is_user_root_active_local(user_root_phys)) {
            sfence_vma_page_local(user_va);
        }
    }
    if (is_user_root_active_remote(user_root_phys)) {
        broadcast_tlb_page_remote(user_va);
    }
    return Error::ok();
}

Optional<u64> mmu_user_translate(u64 user_root_phys, u64 user_va) noexcept {
    if (!g_mmu_ready || user_root_phys == 0u || user_va < kUserRegionBase || user_va >= kUserSpaceLimit) {
        return kNullOpt;
    }
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = user_root_phys;
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(user_va, lvl)];
        if (!is_table_pte(entry)) return kNullOpt;
        cur_phys = pte_to_pa(entry);
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(user_va, 3u)];
    if (!is_leaf_pte(leaf)) return kNullOpt;
    return pte_to_pa(leaf) | (user_va & as<u64>(kPageMask));
}

Optional<PagePerms> mmu_user_query_perms(u64 user_root_phys, u64 user_va) noexcept {
    if (!g_mmu_ready || user_root_phys == 0u || user_va < kUserRegionBase || user_va >= kUserSpaceLimit) {
        return kNullOpt;
    }
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = user_root_phys;
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(user_va, lvl)];
        if (!is_table_pte(entry)) return kNullOpt;
        cur_phys = pte_to_pa(entry);
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(user_va, 3u)];
    if (!is_leaf_pte(leaf)) return kNullOpt;
    return decode_pte_perms(leaf);
}

void mmu_switch_user_root(u64 user_root_phys) noexcept {
    if (!g_mmu_ready) return;
    const u32 cid = current_cpu_id();
    if (cid < kMaxCpus) {
        g_cpu_active_user_root[cid].store(user_root_phys, MemoryOrder::Release);
    }
    const u64 target_root = (user_root_phys != 0u) ? user_root_phys : g_kernel_root_phys;
    const u64 target_satp = kSv48Mode | (target_root >> 12);
    u64 cur_satp = 0u;
    asm volatile("csrr %0, satp" : "=r"(cur_satp));
    if (cur_satp != target_satp) {
        sfence_vma_all_local();
        asm volatile("csrw satp, %0" : : "r"(target_satp) : "memory");
        sfence_vma_all_local();
    }
}

u64 mmu_active_user_root() noexcept {
    if (!g_mmu_ready) return 0u;
    u64 cur_satp = 0u;
    asm volatile("csrr %0, satp" : "=r"(cur_satp));
    const u64 pa = (cur_satp & 0x00000FFFFFFFFFFFULL) << 12;
    return (pa == g_kernel_root_phys) ? 0u : pa;
}

void mmu_sync_icache_range(u64 virt_addr, usize size_bytes) noexcept {
    keel::unused(virt_addr);
    keel::unused(size_bytes);
    asm volatile("fence rw, rw\nfence.i\n" ::: "memory");
    if (online_cpu_count() > 1u) {
        sbi_remote_fence_i_all();
    }
}

} // namespace keel::bare
