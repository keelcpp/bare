#include "keel/bare/fdt.h"
#include "keel/bare/mmu.h"
#include "keel/bare/spinlock.h"
#include "keel/memory.h"

extern "C" {
extern keel::u8 __image_start[];
extern keel::u8 __text_start[];
extern keel::u8 __text_end[];
extern keel::u8 __rodata_start[];
extern keel::u8 __rodata_end[];
extern keel::u8 __data_start[];
extern keel::u8 __heap_start[];
}

namespace keel::bare {

namespace {

constexpr u64 kPteValid = 1ULL << 0;
constexpr u64 kPteTable = 1ULL << 1;
constexpr u64 kPtePage  = 3ULL;
constexpr u64 kPteAf    = 1ULL << 10;
constexpr u64 kPteShIsh = 3ULL << 8;
constexpr u64 kPteApRo  = 2ULL << 6; // AP[2:1] = 0b10 (EL1 RO)
constexpr u64 kPteApUsr = 1ULL << 6; // AP[2:1] = 0b01 (EL0+EL1 RW)
constexpr u64 kPtePxn   = 1ULL << 53;
constexpr u64 kPteUxn   = 1ULL << 54;
constexpr u64 kPteAddrMask = 0x0000FFFFFFFFF000ULL;

constinit bool g_mmu_ready = false;
constinit u64 g_ttbr0_l0_phys = 0u;
constinit u64 g_ttbr1_l0_phys = 0u;
constinit PageBitmapAllocator* g_pt_pool = nullptr;
constinit IrqSpinLock g_mmu_lock{};
constinit IrqSpinLock g_probe_lock{};

// Fault probe state accessed by bare_aarch64_handle_exception().
volatile u8 g_probe_active = 0u;
volatile bool g_probe_faulted = false;
volatile u64 g_probe_far = 0u;
volatile u64 g_probe_insn_pc = 0u;

[[nodiscard]] u64* table_virt(u64 table_phys) noexcept {
    return reinterpret_cast<u64*>(as<usize>(kHhdmOffset + table_phys));
}

[[nodiscard]] u64 alloc_zero_table() noexcept {
    if (!g_pt_pool) return 0u;
    const u64 pa = g_pt_pool->alloc_page();
    if (pa == 0u) return 0u;
    mem_zero(table_virt(pa), kPageSize);
    return pa;
}

[[nodiscard]] u64 encode_pte_attrs(PagePerms perms) noexcept {
    u64 pte = kPtePage | kPteAf;
    switch (perms.cache) {
    case CacheMode::WriteBack:
        pte |= (u64{0} << 2) | kPteShIsh;
        break;
    case CacheMode::DeviceMmio:
        pte |= (u64{1} << 2);
        break;
    case CacheMode::WriteCombining:
        pte |= (u64{2} << 2) | kPteShIsh;
        break;
    }
    if (perms.user) {
        pte |= kPteApUsr;
    }
    if (!perms.writable) {
        pte |= kPteApRo;
    }
    if (!perms.executable) {
        pte |= kPtePxn | kPteUxn;
    } else if (!perms.user) {
        pte |= kPteUxn;
    }
    return pte;
}

[[nodiscard]] usize pt_index(u64 va, u32 level) noexcept {
    const u32 shift = 12u + (3u - level) * 9u;
    return as<usize>((va >> shift) & 0x1FFu);
}

[[nodiscard]] u64 root_table_for_va(u64 va) noexcept {
    return ((va >> 48) != 0u) ? g_ttbr1_l0_phys : g_ttbr0_l0_phys;
}

void tlbi_page(u64 va) noexcept {
    const u64 shifted = (va >> 12) & 0x00000FFFFFFFFFFFULL;
    asm volatile(
        "dsb ishst\n"
        "tlbi vaae1is, %0\n"
        "dsb ish\n"
        "isb\n"
        :
        : "r"(shifted)
        : "memory"
    );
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
        const u64 entry = tbl[idx];
        if ((entry & kPteValid) == 0u) {
            const u64 next_phys = alloc_zero_table();
            if (next_phys == 0u) {
                return Error{ErrorCode::OutOfRange, 0};
            }
            tbl[idx] = next_phys | kPteValid | kPteTable;
            cur_phys = next_phys;
        } else if ((entry & kPteTable) == 0u) {
            return Error{ErrorCode::InvalidArgument, 0};
        } else {
            cur_phys = entry & kPteAddrMask;
        }
    }
    u64* l3 = table_virt(cur_phys);
    l3[pt_index(va, 3u)] = (pa & kPteAddrMask) | encode_pte_attrs(perms);
    return Error::ok();
}

void map_2m_block_in_root(u64 root_phys, u64 va, u64 pa, PagePerms perms) noexcept {
    constexpr u64 kBlockAttr = kPteValid | kPteAf;
    u64 cur_phys = root_phys;
    for (u32 lvl = 0u; lvl < 2u; ++lvl) {
        u64* tbl = table_virt(cur_phys);
        const usize idx = pt_index(va, lvl);
        if ((tbl[idx] & kPteValid) == 0u) {
            const u64 next_phys = alloc_zero_table();
            if (next_phys == 0u) return;
            tbl[idx] = next_phys | kPteValid | kPteTable;
            cur_phys = next_phys;
        } else {
            cur_phys = tbl[idx] & kPteAddrMask;
        }
    }
    u64 attr = kBlockAttr;
    switch (perms.cache) {
    case CacheMode::WriteBack:
        attr |= (u64{0} << 2) | kPteShIsh;
        break;
    case CacheMode::DeviceMmio:
        attr |= (u64{1} << 2);
        break;
    case CacheMode::WriteCombining:
        attr |= (u64{2} << 2) | kPteShIsh;
        break;
    }
    if (!perms.writable) attr |= kPteApRo;
    if (!perms.executable) attr |= kPtePxn | kPteUxn;
    table_virt(cur_phys)[pt_index(va, 2u)] = (pa & 0x0000FFFFFFE00000ULL) | attr;
}

[[nodiscard]] PagePerms decode_pte_perms(u64 pte) noexcept {
    PagePerms perms{};
    perms.readable = true;
    perms.writable = (pte & kPteApRo) == 0u;
    perms.user = (pte & kPteApUsr) != 0u;
    perms.executable = perms.user ? ((pte & kPteUxn) == 0u) : ((pte & kPtePxn) == 0u);
    perms.global = true;
    const u64 attr_idx = (pte >> 2) & 0x7u;
    if (attr_idx == 1u) {
        perms.cache = CacheMode::DeviceMmio;
    } else if (attr_idx == 2u) {
        perms.cache = CacheMode::WriteCombining;
    } else {
        perms.cache = CacheMode::WriteBack;
    }
    return perms;
}

} // namespace

// Called by bare_aarch64_handle_exception() in platform.cpp.
bool aarch64_try_recover_fault_probe(u64 esr, u64 far, u64& elr) noexcept {
    const u64 ec = (esr >> 26) & 0x3Fu;
    if (g_probe_active == 0u || ec != 0x25u || elr != g_probe_insn_pc) {
        return false;
    }
    g_probe_faulted = true;
    g_probe_far = far;
    elr += 4u; // Skip the single 4-byte ldrb/strb instruction.
    return true;
}

Error aarch64_init_mmu(PageBitmapAllocator& pages, ArrayRef<MemRange> ram_ranges) noexcept {
    g_pt_pool = &pages;
    g_ttbr0_l0_phys = alloc_zero_table();
    g_ttbr1_l0_phys = alloc_zero_table();
    if (g_ttbr0_l0_phys == 0u || g_ttbr1_l0_phys == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    // 1. HHDM (TTBR1_EL1): map low MMIO [0x0000_0000 .. 0x4000_0000) as Device-nGnRnE (2 MiB blocks).
    constexpr u64 kBlock2M = 2ULL * 1024ULL * 1024ULL;
    for (u64 pa = 0u; pa < 0x40000000ULL; pa += kBlock2M) {
        map_2m_block_in_root(g_ttbr1_l0_phys, kHhdmOffset + pa, pa,
                             PagePerms::kernel_rw(CacheMode::DeviceMmio));
    }

    // 2. HHDM (TTBR1_EL1): map all discovered RAM banks as Normal WB ISH (2 MiB blocks, RW+NX).
    for (usize i = 0u; i < ram_ranges.size(); ++i) {
        const MemRange r = ram_ranges[i];
        if (r.size == 0u) continue;
        const u64 bank_start = r.base & ~(kBlock2M - 1u);
        const u64 end_raw = (r.size > Limits<u64>::kMax - r.base) ? Limits<u64>::kMax : (r.base + r.size);
        const u64 bank_end = (end_raw + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
        for (u64 pa = bank_start; pa < bank_end; pa += kBlock2M) {
            map_2m_block_in_root(g_ttbr1_l0_phys, kHhdmOffset + pa, pa,
                                 PagePerms::kernel_rw(CacheMode::WriteBack));
        }
    }

    // Ensure Raspberry Pi 4 BCM2711 peripheral MMIO window [0xFE00_0000 .. 0x1_0000_0000) is Device-nGnRnE.
    for (u64 pa = 0xFE000000ULL; pa < 0x100000000ULL; pa += kBlock2M) {
        map_2m_block_in_root(g_ttbr1_l0_phys, kHhdmOffset + pa, pa,
                             PagePerms::kernel_rw(CacheMode::DeviceMmio));
    }

    // 3. Boot identity map (TTBR0_EL1): leave 0x0 unmapped, enforce W^X ONLY on the 2 MiB kernel window.
    const u64 kwin_start = reinterpret_cast<u64>(__image_start) & ~(kBlock2M - 1u);
    const u64 kwin_end = (reinterpret_cast<u64>(__heap_start) + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
    const u64 text_s = align_down_page_u64(reinterpret_cast<u64>(__text_start));
    const u64 text_e = align_up_page_u64(reinterpret_cast<u64>(__text_end));
    const u64 ro_s = align_down_page_u64(reinterpret_cast<u64>(__rodata_start));
    const u64 ro_e = align_up_page_u64(reinterpret_cast<u64>(__rodata_end));

    // Map MMIO range [0x0800_0000 .. 0x0C00_0000) for PL011/virtio/GIC early boot access.
    for (u64 pa = 0x08000000ULL; pa < 0x0C000000ULL; pa += kBlock2M) {
        map_2m_block_in_root(g_ttbr0_l0_phys, pa, pa, PagePerms::kernel_rw(CacheMode::DeviceMmio));
    }

    // O(1) page table scaling: split only block 0 (null trap) and the kernel image 2 MiB window into 4 KiB L3 pages.
    for (usize i = 0u; i < ram_ranges.size(); ++i) {
        const MemRange r = ram_ranges[i];
        if (r.size == 0u) continue;
        const u64 bank_start = r.base & ~(kBlock2M - 1u);
        const u64 end_raw = (r.size > Limits<u64>::kMax - r.base) ? Limits<u64>::kMax : (r.base + r.size);
        const u64 bank_end = (end_raw + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
        for (u64 blk = bank_start; blk < bank_end; blk += kBlock2M) {
            if (blk == 0u || (blk >= kwin_start && blk < kwin_end)) {
                for (u64 pa = blk; pa < blk + kBlock2M; pa += as<u64>(kPageSize)) {
                    if (pa == 0u) continue;
                    PagePerms perms = PagePerms::kernel_rw();
                    if (pa >= text_s && pa < text_e) {
                        perms = PagePerms::kernel_rx();
                    } else if (pa >= ro_s && pa < ro_e) {
                        perms = PagePerms::kernel_ro();
                    }
                    const Error e = map_page_in_root(g_ttbr0_l0_phys, pa, pa, perms);
                    if (e.is_err()) return e;
                }
            } else {
                map_2m_block_in_root(g_ttbr0_l0_phys, blk, blk,
                                     PagePerms::kernel_rw(CacheMode::WriteBack));
            }
        }
    }

    // Pre-ensure KernelVM L0 entry slot exists before dynamic Guard allocations.
    asm volatile(
        "dsb ishst\n"
        "msr ttbr0_el1, %0\n"
        "msr ttbr1_el1, %1\n"
        "dsb ish\n"
        "tlbi vmalle1is\n"
        "dsb ish\n"
        "isb\n"
        :
        : "r"(g_ttbr0_l0_phys), "r"(g_ttbr1_l0_phys)
        : "memory"
    );
    g_mmu_ready = true;
    return Error::ok();
}

bool mmu_is_active() noexcept { return g_mmu_ready; }

Error aarch64_map_mmio_2m_range(u64 phys_addr, u64 size_bytes) noexcept {
    if (!g_mmu_ready || phys_addr == 0u || size_bytes == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    constexpr u64 kBlock2M = 2ULL * 1024ULL * 1024ULL;
    const u64 s_pa = phys_addr & ~(kBlock2M - 1u);
    const u64 end_raw = (size_bytes > Limits<u64>::kMax - phys_addr)
                            ? Limits<u64>::kMax
                            : (phys_addr + size_bytes);
    const u64 e_pa = (end_raw + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
    if (e_pa > (kHhdmLimit - kHhdmOffset)) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    IrqSpinLockGuard guard(g_mmu_lock);
    const PagePerms perms = PagePerms::kernel_rw(CacheMode::DeviceMmio);
    for (u64 pa = s_pa; pa < e_pa; pa += kBlock2M) {
        map_2m_block_in_root(g_ttbr1_l0_phys, kHhdmOffset + pa, pa, perms);
    }
    asm volatile(
        "dsb ishst\n"
        "tlbi vmalle1is\n"
        "dsb ish\n"
        "isb\n"
        ::: "memory"
    );
    return Error::ok();
}

u64 aarch64_ttbr0_phys() noexcept { return g_ttbr0_l0_phys; }
u64 aarch64_ttbr1_phys() noexcept { return g_ttbr1_l0_phys; }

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
    IrqSpinLockGuard guard(g_mmu_lock);
    const Error e = map_page_in_root(root_table_for_va(virt_addr), virt_addr, phys_addr, perms);
    if (e.is_ok()) tlbi_page(virt_addr);
    return e;
}

Error mmu_unmap_page(u64 virt_addr) noexcept {
    if (!g_mmu_ready || (virt_addr & as<u64>(kPageMask)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = root_table_for_va(virt_addr);
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
        if ((entry & kPteValid) == 0u || (entry & kPteTable) == 0u) {
            return Error{ErrorCode::NotFound, 0};
        }
        cur_phys = entry & kPteAddrMask;
    }
    u64* l3 = table_virt(cur_phys);
    const usize idx = pt_index(virt_addr, 3u);
    if ((l3[idx] & kPteValid) == 0u) {
        return Error{ErrorCode::NotFound, 0};
    }
    l3[idx] = 0u;
    tlbi_page(virt_addr);
    return Error::ok();
}

Error mmu_protect_page(u64 virt_addr, PagePerms perms) noexcept {
    if (!g_mmu_ready || !perms.is_wx_valid() || (virt_addr & as<u64>(kPageMask)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = root_table_for_va(virt_addr);
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
        if ((entry & kPteValid) == 0u || (entry & kPteTable) == 0u) {
            return Error{ErrorCode::NotFound, 0};
        }
        cur_phys = entry & kPteAddrMask;
    }
    u64* l3 = table_virt(cur_phys);
    const usize idx = pt_index(virt_addr, 3u);
    if ((l3[idx] & kPteValid) == 0u) {
        return Error{ErrorCode::NotFound, 0};
    }
    const u64 pa = l3[idx] & kPteAddrMask;
    l3[idx] = pa | encode_pte_attrs(perms);
    tlbi_page(virt_addr);
    return Error::ok();
}

Optional<u64> mmu_translate(u64 virt_addr) noexcept {
    if (!g_mmu_ready) return kNullOpt;
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = root_table_for_va(virt_addr);
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
        if ((entry & kPteValid) == 0u) return kNullOpt;
        if ((entry & kPteTable) == 0u) {
            const u32 shift = 12u + (3u - lvl) * 9u;
            const u64 block_mask = (u64{1} << shift) - 1u;
            return (entry & (kPteAddrMask & ~block_mask)) | (virt_addr & block_mask);
        }
        cur_phys = entry & kPteAddrMask;
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(virt_addr, 3u)];
    if ((leaf & kPteValid) == 0u) return kNullOpt;
    return (leaf & kPteAddrMask) | (virt_addr & as<u64>(kPageMask));
}

Optional<PagePerms> mmu_query_perms(u64 virt_addr) noexcept {
    if (!g_mmu_ready) return kNullOpt;
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = root_table_for_va(virt_addr);
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
        if ((entry & kPteValid) == 0u) return kNullOpt;
        if ((entry & kPteTable) == 0u) {
            return decode_pte_perms(entry);
        }
        cur_phys = entry & kPteAddrMask;
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(virt_addr, 3u)];
    if ((leaf & kPteValid) == 0u) return kNullOpt;
    return decode_pte_perms(leaf);
}

FaultProbeResult mmu_probe_read_u8(u64 virt_addr) noexcept {
    IrqSpinLockGuard guard(g_probe_lock);
    g_probe_faulted = false;
    g_probe_far = 0u;
    u8 val = 0u;
    u64 tmp_pc = 0u;
    u64 tmp_flag = 0u;
    asm volatile(
        "adr %1, 1f\n"
        "str %1, [%3]\n"
        "mov %w2, #1\n"
        "strb %w2, [%4]\n"
        "1: ldrb %w0, [%5]\n"
        "strb wzr, [%4]\n"
        : "+r"(val), "=&r"(tmp_pc), "=&r"(tmp_flag)
        : "r"(const_cast<u64*>(&g_probe_insn_pc)),
          "r"(const_cast<u8*>(&g_probe_active)),
          "r"(virt_addr)
        : "memory"
    );
    return FaultProbeResult{g_probe_faulted, g_probe_far, val};
}

FaultProbeResult mmu_probe_write_u8(u64 virt_addr, u8 val) noexcept {
    IrqSpinLockGuard guard(g_probe_lock);
    g_probe_faulted = false;
    g_probe_far = 0u;
    u64 tmp_pc = 0u;
    u64 tmp_flag = 0u;
    asm volatile(
        "adr %0, 1f\n"
        "str %0, [%2]\n"
        "mov %w1, #1\n"
        "strb %w1, [%3]\n"
        "1: strb %w5, [%4]\n"
        "strb wzr, [%3]\n"
        : "=&r"(tmp_pc), "=&r"(tmp_flag)
        : "r"(const_cast<u64*>(&g_probe_insn_pc)),
          "r"(const_cast<u8*>(&g_probe_active)),
          "r"(virt_addr),
          "r"(val)
        : "memory"
    );
    return FaultProbeResult{g_probe_faulted, g_probe_far, 0u};
}

} // namespace keel::bare
