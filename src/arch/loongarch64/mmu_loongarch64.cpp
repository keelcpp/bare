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
void bare_loongarch64_tlb_refill() noexcept;
}

namespace keel::bare {

namespace {

// LoongArch64 4 KiB leaf PTE layout (4-level 48-bit paging: PGDL/PGDH).
constexpr u64 kPteV        = u64{1} << 0;  // Valid
constexpr u64 kPteD        = u64{1} << 1;  // Dirty (writable)
constexpr u64 kPtePlv3     = u64{3} << 2;  // PLV = 3 (user)
constexpr u64 kPteMatMask  = u64{3} << 4;
constexpr u64 kPteMatSuc   = u64{0} << 4;  // Strongly-ordered UnCached (MMIO)
constexpr u64 kPteMatCc    = u64{1} << 4;  // Coherent Cached (WriteBack)
constexpr u64 kPteMatWuc   = u64{2} << 4;  // Weakly-ordered UnCached (WriteCombining)
constexpr u64 kPteG        = u64{1} << 6;  // Global
constexpr u64 kPteP        = u64{1} << 7;  // Present
constexpr u64 kPteW        = u64{1} << 8;  // Writable
constexpr u64 kPteNr       = u64{1} << 61; // No-Read
constexpr u64 kPteNx       = u64{1} << 62; // No-Execute
constexpr u64 kPteAddrMask = 0x0000FFFFFFFFF000ULL;
constexpr u64 kBlock2M     = 2ULL * 1024ULL * 1024ULL;

constinit bool g_mmu_ready = false;
constinit u64 g_pgdl_phys = 0u;
constinit u64 g_pgdh_phys = 0u;
constinit PageBitmapAllocator* g_pt_pool = nullptr;
constinit IrqSpinLock g_mmu_lock{};
constinit IrqSpinLock g_probe_lock{};
constinit Atomic<u64> g_cpu_active_user_root[kMaxCpus]{};

// Fault probe state accessed by bare_loongarch64_handle_trap().
volatile u8 g_probe_active = 0u;
volatile bool g_probe_faulted = false;
volatile u64 g_probe_bad_addr = 0u;
volatile u64 g_probe_insn_pc = 0u;

[[nodiscard]] u64* table_virt(u64 table_phys) noexcept {
    if (g_mmu_ready) {
        return reinterpret_cast<u64*>(as<usize>(kHhdmOffset + table_phys));
    }
    return reinterpret_cast<u64*>(as<usize>(table_phys));
}

[[nodiscard]] u64 alloc_zero_table() noexcept {
    if (!g_pt_pool) return 0u;
    const u64 pa = g_pt_pool->alloc_page();
    if (pa == 0u) return 0u;
    mem_zero(table_virt(pa), kPageSize);
    return pa;
}

[[nodiscard]] u64 encode_pte_attrs(PagePerms perms) noexcept {
    u64 pte = kPteV | kPteP;
    if (!perms.readable) pte |= kPteNr;
    if (perms.writable) pte |= kPteD | kPteW;
    if (!perms.executable) pte |= kPteNx;
    if (perms.user) {
        pte |= kPtePlv3;
    } else if (perms.global) {
        pte |= kPteG;
    }
    switch (perms.cache) {
    case CacheMode::WriteBack:
        pte |= kPteMatCc;
        break;
    case CacheMode::DeviceMmio:
        pte |= kPteMatSuc;
        break;
    case CacheMode::WriteCombining:
        pte |= kPteMatWuc;
        break;
    }
    return pte;
}

[[nodiscard]] PagePerms decode_pte_perms(u64 pte) noexcept {
    PagePerms perms{};
    perms.readable = (pte & kPteNr) == 0u;
    perms.writable = (pte & kPteW) != 0u;
    perms.executable = (pte & kPteNx) == 0u;
    perms.user = (pte & kPtePlv3) == kPtePlv3;
    perms.global = (pte & kPteG) != 0u;
    const u64 mat = pte & kPteMatMask;
    if (mat == kPteMatSuc) {
        perms.cache = CacheMode::DeviceMmio;
    } else if (mat == kPteMatWuc) {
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

[[nodiscard]] u64 root_for_va(u64 va) noexcept {
    return ((va >> 63) != 0u) ? g_pgdh_phys : g_pgdl_phys;
}

void invtlb_page_local(u64 va) noexcept {
    asm volatile("invtlb 0x6, $zero, %0" : : "r"(va) : "memory");
}

void invtlb_all_local() noexcept {
    asm volatile("invtlb 0x0, $zero, $zero" ::: "memory");
}

void remote_tlb_page_cb(void* ctx) noexcept {
    invtlb_page_local(as<u64>(reinterpret_cast<usize>(ctx)));
}

void remote_tlb_all_cb(void* /*ctx*/) noexcept {
    invtlb_all_local();
}

void remote_ibar_cb(void* /*ctx*/) noexcept {
    asm volatile("ibar 0" ::: "memory");
}

void broadcast_tlb_page_remote(u64 va) noexcept {
    if (online_cpu_count() > 1u && local_irqs_enabled() && !in_irq_context()) {
        keel::discard(smp_call_on_others_sync(&remote_tlb_page_cb, reinterpret_cast<void*>(as<usize>(va))));
    }
}

void flush_tlb_page(u64 va) noexcept {
    invtlb_page_local(va);
    broadcast_tlb_page_remote(va);
}

void flush_tlb_all() noexcept {
    invtlb_all_local();
    if (online_cpu_count() > 1u && local_irqs_enabled() && !in_irq_context()) {
        keel::discard(smp_call_on_others_sync(&remote_tlb_all_cb, nullptr));
    }
}

[[nodiscard]] Error ensure_table_child(u64* tbl, usize idx, u64& out_child_phys) noexcept {
    const u64 entry = tbl[idx];
    if (entry == 0u) {
        const u64 next_phys = alloc_zero_table();
        if (next_phys == 0u) {
            return Error{ErrorCode::OutOfRange, 0};
        }
        tbl[idx] = next_phys;
        out_child_phys = next_phys;
        return Error::ok();
    }
    out_child_phys = entry & kPteAddrMask;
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
        const Error e = ensure_table_child(table_virt(cur_phys), pt_index(va, lvl), cur_phys);
        if (e.is_err()) return e;
    }
    table_virt(cur_phys)[pt_index(va, 3u)] = (pa & kPteAddrMask) | encode_pte_attrs(perms);
    return Error::ok();
}

[[nodiscard]] Error map_2m_as_4k_in_root(u64 root_phys, u64 va_base, u64 pa_base, PagePerms perms) noexcept {
    if (!perms.is_wx_valid()) return Error{ErrorCode::InvalidArgument, 0};
    u64 cur_phys = root_phys;
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const Error e = ensure_table_child(table_virt(cur_phys), pt_index(va_base, lvl), cur_phys);
        if (e.is_err()) return e;
    }
    u64* l0 = table_virt(cur_phys);
    const u64 attrs = encode_pte_attrs(perms);
    for (usize i = 0u; i < 512u; ++i) {
        l0[i] = ((pa_base + as<u64>(i) * as<u64>(kPageSize)) & kPteAddrMask) | attrs;
    }
    return Error::ok();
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
            if (entry != 0u) {
                free_user_subtree(pages, entry & kPteAddrMask, level + 1u);
            }
        }
    }
    keel::discard(pages.free_pages(table_phys, 1u));
}

} // namespace

bool loongarch64_try_recover_fault_probe(u64 ecode, u64 badv, u64& era) noexcept {
    // PIL=1, PIS=2, PME=4, PNR=5, PPI=7, ADE=8
    const bool is_mem_fault =
        (ecode == 1u || ecode == 2u || ecode == 4u || ecode == 5u || ecode == 7u || ecode == 8u);
    if (g_probe_active == 0u || !is_mem_fault || era != g_probe_insn_pc) {
        return false;
    }
    g_probe_faulted = true;
    g_probe_bad_addr = badv;
    era += 4u; // All LoongArch64 instructions are fixed 4 bytes.
    return true;
}

u64 loongarch64_pgdl_phys() noexcept { return g_pgdl_phys; }
u64 loongarch64_pgdh_phys() noexcept { return g_pgdh_phys; }

Error loongarch64_init_mmu(PageBitmapAllocator& pages, ArrayRef<MemRange> ram_ranges) noexcept {
    g_pt_pool = &pages;
    g_pgdl_phys = alloc_zero_table();
    g_pgdh_phys = alloc_zero_table();
    if (g_pgdl_phys == 0u || g_pgdh_phys == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    const u64 kwin_start = reinterpret_cast<u64>(__image_start) & ~(kBlock2M - 1u);
    const u64 kwin_end = (reinterpret_cast<u64>(__heap_start) + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
    const u64 text_s = align_down_page_u64(reinterpret_cast<u64>(__text_start));
    const u64 text_e = align_up_page_u64(reinterpret_cast<u64>(__text_end));
    const u64 ro_s = align_down_page_u64(reinterpret_cast<u64>(__rodata_start));
    const u64 ro_e = align_up_page_u64(reinterpret_cast<u64>(__rodata_end));

    // 1. Map all RAM ranges into HHDM (PGDH, WriteBack RW+NX) and identity (PGDL, W^X on kernel image, Page 0 unmapped).
    for (usize i = 0u; i < ram_ranges.size(); ++i) {
        const MemRange r = ram_ranges[i];
        if (r.size == 0u) continue;
        const u64 bank_start = r.base & ~(kBlock2M - 1u);
        const u64 end_raw = (r.size > Limits<u64>::kMax - r.base) ? Limits<u64>::kMax : (r.base + r.size);
        const u64 bank_end = (end_raw + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
        for (u64 blk = bank_start; blk < bank_end; blk += kBlock2M) {
            const Error he = map_2m_as_4k_in_root(g_pgdh_phys, kHhdmOffset + blk, blk,
                                                  PagePerms::kernel_rw(CacheMode::WriteBack));
            if (he.is_err()) return he;
            if (blk >= kUserRegionBase) continue;
            if (blk == 0u || (blk >= kwin_start && blk < kwin_end)) {
                for (u64 pa = blk; pa < blk + kBlock2M; pa += as<u64>(kPageSize)) {
                    if (pa == 0u) continue; // Null page trap!
                    PagePerms perms = PagePerms::kernel_rw(CacheMode::WriteBack);
                    if (pa >= text_s && pa < text_e) {
                        perms = PagePerms::kernel_rx();
                    } else if (pa >= ro_s && pa < ro_e) {
                        perms = PagePerms::kernel_ro();
                    }
                    const Error ie = map_page_in_root(g_pgdl_phys, pa, pa, perms);
                    if (ie.is_err()) return ie;
                }
            } else {
                const Error ie = map_2m_as_4k_in_root(g_pgdl_phys, blk, blk,
                                                      PagePerms::kernel_rw(CacheMode::WriteBack));
                if (ie.is_err()) return ie;
            }
        }
    }

    // 2. Map platform MMIO [0x1000_0000 .. 0x2800_0000) and [0x2FE0_0000 .. 0x3000_0000) as DeviceMmio (MAT=SUC).
    for (u64 pa = 0x10000000ULL; pa < 0x28000000ULL; pa += kBlock2M) {
        const Error he = map_2m_as_4k_in_root(g_pgdh_phys, kHhdmOffset + pa, pa,
                                              PagePerms::kernel_rw(CacheMode::DeviceMmio));
        if (he.is_err()) return he;
        const Error ie = map_2m_as_4k_in_root(g_pgdl_phys, pa, pa,
                                              PagePerms::kernel_rw(CacheMode::DeviceMmio));
        if (ie.is_err()) return ie;
    }
    const Error me_h = map_2m_as_4k_in_root(g_pgdh_phys, kHhdmOffset + 0x2FE00000ULL, 0x2FE00000ULL,
                                            PagePerms::kernel_rw(CacheMode::DeviceMmio));
    const Error me_l = map_2m_as_4k_in_root(g_pgdl_phys, 0x2FE00000ULL, 0x2FE00000ULL,
                                            PagePerms::kernel_rw(CacheMode::DeviceMmio));
    if (me_h.is_err() || me_l.is_err()) return Error{ErrorCode::OutOfRange, 0};

    // 3. Program 4-level 4 KiB hardware page walker CSRs and switch CRMD to PG=1!
    u64 ps = 12u;
    asm volatile("csrwr %0, 0x1e" : "+r"(ps)); // STLBPS
    ps = 12u;
    asm volatile("csrwr %0, 0x8e" : "+r"(ps)); // TLBREHI
    u64 pwcl = (9ULL << 25) | (30ULL << 20) | (9ULL << 15) | (21ULL << 10) | (9ULL << 5) | 12ULL;
    u64 pwch = (9ULL << 6) | 39ULL;
    asm volatile("csrwr %0, 0x1c" : "+r"(pwcl)); // PWCL
    asm volatile("csrwr %0, 0x1d" : "+r"(pwch)); // PWCH
    u64 l_pa = g_pgdl_phys;
    u64 h_pa = g_pgdh_phys;
    asm volatile("csrwr %0, 0x19" : "+r"(l_pa)); // PGDL
    asm volatile("csrwr %0, 0x1a" : "+r"(h_pa)); // PGDH
    u64 tlbr = reinterpret_cast<u64>(&bare_loongarch64_tlb_refill);
    asm volatile("csrwr %0, 0x88" : "+r"(tlbr)); // TLBRENTRY
    invtlb_all_local();

    u64 crmd = 0xB0ULL; // PLV=0, IE=0, DA=0, PG=1, DATF=CC, DATM=CC
    asm volatile("csrwr %0, 0x0" : "+r"(crmd) :: "memory");
    asm volatile("dbar 0\nibar 0\n" ::: "memory");
    g_mmu_ready = true;
    return Error::ok();
}

bool mmu_is_active() noexcept { return g_mmu_ready; }

Error loongarch64_map_mmio_2m_range(u64 phys_addr, u64 size_bytes) noexcept {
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
            const Error e = map_2m_as_4k_in_root(g_pgdh_phys, kHhdmOffset + pa, pa, perms);
            if (e.is_err()) return e;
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
        e = map_page_in_root(root_for_va(virt_addr), virt_addr, phys_addr, perms);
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
        u64 cur_phys = root_for_va(virt_addr);
        for (u32 lvl = 0u; lvl < 3u; ++lvl) {
            const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
            if (entry == 0u) return Error{ErrorCode::NotFound, 0};
            cur_phys = entry & kPteAddrMask;
        }
        u64* l0 = table_virt(cur_phys);
        const usize idx = pt_index(virt_addr, 3u);
        if ((l0[idx] & kPteV) == 0u) return Error{ErrorCode::NotFound, 0};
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
        u64 cur_phys = root_for_va(virt_addr);
        for (u32 lvl = 0u; lvl < 3u; ++lvl) {
            const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
            if (entry == 0u) return Error{ErrorCode::NotFound, 0};
            cur_phys = entry & kPteAddrMask;
        }
        u64* l0 = table_virt(cur_phys);
        const usize idx = pt_index(virt_addr, 3u);
        if ((l0[idx] & kPteV) == 0u) return Error{ErrorCode::NotFound, 0};
        const u64 pa = l0[idx] & kPteAddrMask;
        l0[idx] = pa | encode_pte_attrs(perms);
    }
    flush_tlb_page(virt_addr);
    return Error::ok();
}

Optional<u64> mmu_translate(u64 virt_addr) noexcept {
    if (!g_mmu_ready) return kNullOpt;
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = root_for_va(virt_addr);
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
        if (entry == 0u) return kNullOpt;
        cur_phys = entry & kPteAddrMask;
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(virt_addr, 3u)];
    if ((leaf & kPteV) == 0u) return kNullOpt;
    return (leaf & kPteAddrMask) | (virt_addr & as<u64>(kPageMask));
}

Optional<PagePerms> mmu_query_perms(u64 virt_addr) noexcept {
    if (!g_mmu_ready) return kNullOpt;
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = root_for_va(virt_addr);
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
        if (entry == 0u) return kNullOpt;
        cur_phys = entry & kPteAddrMask;
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(virt_addr, 3u)];
    if ((leaf & kPteV) == 0u) return kNullOpt;
    return decode_pte_perms(leaf);
}

FaultProbeResult mmu_probe_read_u8(u64 virt_addr) noexcept {
    IrqSpinLockGuard guard(g_probe_lock);
    g_probe_faulted = false;
    g_probe_bad_addr = 0u;
    u8 val = 0u;
    u64 tmp_pc = 0u;
    u64 tmp_flag = 0u;
    asm volatile(
        "la.pcrel %1, 1f\n"
        "st.d     %1, %3, 0\n"
        "li.w     %2, 1\n"
        "st.b     %2, %4, 0\n"
        "1: ld.bu %0, %5, 0\n"
        "st.b     $zero, %4, 0\n"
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
        "la.pcrel %0, 1f\n"
        "st.d     %0, %2, 0\n"
        "li.w     %1, 1\n"
        "st.b     %1, %3, 0\n"
        "1: st.b  %5, %4, 0\n"
        "st.b     $zero, %3, 0\n"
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
    // Share PGDL L3[0] (strictly PLV0-only identity/kernel/MMIO). PGDH stays separate & PLV0-only!
    table_virt(root_pa)[0] = table_virt(g_pgdl_phys)[0];
    return root_pa;
}

Error mmu_destroy_user_root(PageBitmapAllocator& pages, u64 user_root_phys) noexcept {
    if (!g_mmu_ready || user_root_phys == 0u || user_root_phys == g_pgdl_phys) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (mmu_active_user_root() == user_root_phys) {
        mmu_switch_user_root(0u);
    }
    u64* u_l3 = table_virt(user_root_phys);
    for (usize i = 1u; i < 256u; ++i) {
        const u64 entry = u_l3[i];
        if (entry != 0u) {
            free_user_subtree(pages, entry & kPteAddrMask, 1u);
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
            if (entry == 0u) {
                const u64 next_phys = alloc_zero_table_from(pages);
                if (next_phys == 0u) return Error{ErrorCode::OutOfRange, 0};
                tbl[idx] = next_phys;
                cur_phys = next_phys;
            } else {
                cur_phys = entry & kPteAddrMask;
            }
        }
        u64* l0 = table_virt(cur_phys);
        const usize idx = pt_index(user_va, 3u);
        need_flush = (l0[idx] & kPteV) != 0u;
        l0[idx] = (phys_addr & kPteAddrMask) | encode_pte_attrs(perms);
        if (need_flush && is_user_root_active_local(user_root_phys)) {
            invtlb_page_local(user_va);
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
            if (entry == 0u) return kNullOpt;
            cur_phys = entry & kPteAddrMask;
        }
        u64* l0 = table_virt(cur_phys);
        const usize idx = pt_index(user_va, 3u);
        const u64 leaf = l0[idx];
        if ((leaf & kPteV) == 0u) return kNullOpt;
        l0[idx] = 0u;
        out = leaf & kPteAddrMask;
        if (is_user_root_active_local(user_root_phys)) {
            invtlb_page_local(user_va);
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
            if (entry == 0u) return Error{ErrorCode::NotFound, 0};
            cur_phys = entry & kPteAddrMask;
        }
        u64* l0 = table_virt(cur_phys);
        const usize idx = pt_index(user_va, 3u);
        if ((l0[idx] & kPteV) == 0u) return Error{ErrorCode::NotFound, 0};
        l0[idx] = (l0[idx] & kPteAddrMask) | encode_pte_attrs(perms);
        if (is_user_root_active_local(user_root_phys)) {
            invtlb_page_local(user_va);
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
        if (entry == 0u) return kNullOpt;
        cur_phys = entry & kPteAddrMask;
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(user_va, 3u)];
    if ((leaf & kPteV) == 0u) return kNullOpt;
    return (leaf & kPteAddrMask) | (user_va & as<u64>(kPageMask));
}

Optional<PagePerms> mmu_user_query_perms(u64 user_root_phys, u64 user_va) noexcept {
    if (!g_mmu_ready || user_root_phys == 0u || user_va < kUserRegionBase || user_va >= kUserSpaceLimit) {
        return kNullOpt;
    }
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = user_root_phys;
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(user_va, lvl)];
        if (entry == 0u) return kNullOpt;
        cur_phys = entry & kPteAddrMask;
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(user_va, 3u)];
    if ((leaf & kPteV) == 0u) return kNullOpt;
    return decode_pte_perms(leaf);
}

void mmu_switch_user_root(u64 user_root_phys) noexcept {
    if (!g_mmu_ready) return;
    const u32 cid = current_cpu_id();
    if (cid < kMaxCpus) {
        g_cpu_active_user_root[cid].store(user_root_phys, MemoryOrder::Release);
    }
    const u64 target = (user_root_phys != 0u) ? user_root_phys : g_pgdl_phys;
    u64 cur = 0u;
    asm volatile("csrrd %0, 0x19" : "=r"(cur));
    if (cur != target) {
        u64 tmp = target;
        asm volatile("csrwr %0, 0x19" : "+r"(tmp) :: "memory");
        invtlb_all_local();
    }
}

u64 mmu_active_user_root() noexcept {
    if (!g_mmu_ready) return 0u;
    u64 cur = 0u;
    asm volatile("csrrd %0, 0x19" : "=r"(cur));
    return (cur == g_pgdl_phys) ? 0u : cur;
}

void mmu_sync_icache_range(u64 virt_addr, usize size_bytes) noexcept {
    keel::unused(virt_addr);
    keel::unused(size_bytes);
    asm volatile("dbar 0\nibar 0\n" ::: "memory");
    if (online_cpu_count() > 1u && local_irqs_enabled() && !in_irq_context()) {
        keel::discard(smp_call_on_others_sync(&remote_ibar_cb, nullptr));
    }
}

} // namespace keel::bare
