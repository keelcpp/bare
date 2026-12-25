#include "keel/atomic.h"
#include "keel/bare/cpu.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/mmu.h"
#include "keel/bare/mtrr.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"
#include "keel/memory.h"
#include "mmu_x86_64_init.h"

namespace keel::bare {

namespace {

constexpr u64 kPtePresent  = 1ULL << 0;
constexpr u64 kPteWrite    = 1ULL << 1;
constexpr u64 kPteUser     = 1ULL << 2;
constexpr u64 kPtePwt      = 1ULL << 3;
constexpr u64 kPtePcd      = 1ULL << 4;
constexpr u64 kPtePs       = 1ULL << 7; // 2 MiB page on PD
constexpr u64 kPtePat4k    = 1ULL << 7;
constexpr u64 kPteGlobal   = 1ULL << 8;
constexpr u64 kPtePat2m    = 1ULL << 12;
constexpr u64 kPteNx       = 1ULL << 63;
constexpr u64 kPteAddrMask = 0x000FFFFFFFFFF000ULL;

constexpr u32 kMsrEfer = 0xC0000080u;
constexpr u32 kMsrPat  = 0x00000277u;

constinit bool g_mmu_ready = false;
constinit u64 g_pml4_phys = 0u;
constinit PageBitmapAllocator* g_pt_pool = nullptr;
constinit Atomic<u64> g_cpu_active_user_root[kMaxCpus]{};
constinit IrqSpinLock g_mmu_lock{};
constinit IrqSpinLock g_probe_lock{};

volatile u8 g_probe_active = 0u;
volatile bool g_probe_faulted = false;
volatile u64 g_probe_far = 0u;
volatile u64 g_probe_insn_rip = 0u;
volatile u64 g_probe_resume_rip = 0u;

[[nodiscard]] u64 rdmsr(u32 msr) noexcept {
    u32 lo = 0u;
    u32 hi = 0u;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return as<u64>(lo) | (as<u64>(hi) << 32);
}

void wrmsr(u32 msr, u64 val) noexcept {
    const u32 lo = as<u32>(val & 0xFFFFFFFFULL);
    const u32 hi = as<u32>(val >> 32);
    asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

[[nodiscard]] u64* table_virt(u64 table_phys) noexcept {
    const u64 va = g_mmu_ready ? (kHhdmOffset + table_phys) : table_phys;
    return reinterpret_cast<u64*>(as<usize>(va));
}

[[nodiscard]] u16 read_le16(const u8* p) noexcept {
    return as<u16>(as<u16>(p[0]) | as<u16>(as<u16>(p[1]) << 8));
}

[[nodiscard]] u32 read_le32(const u8* p) noexcept {
    return as<u32>(p[0]) |
           (as<u32>(p[1]) << 8) |
           (as<u32>(p[2]) << 16) |
           (as<u32>(p[3]) << 24);
}

[[nodiscard]] u64 read_le64(const u8* p) noexcept {
    return as<u64>(read_le32(p)) | (as<u64>(read_le32(p + 4u)) << 32);
}

[[nodiscard]] bool is_mmio_desc(u32 type) noexcept {
    return type == 11u || type == 12u; // EfiMemoryMappedIO / EfiMemoryMappedIOPortSpace
}

[[nodiscard]] bool is_wb_desc(u32 type, u64 attr) noexcept {
    if (is_mmio_desc(type)) return false;
    if ((attr & 0x8ULL) != 0u) return true; // EFI_MEMORY_WB
    switch (type) {
    case 1u:  // EfiLoaderCode
    case 2u:  // EfiLoaderData
    case 3u:  // EfiBootServicesCode
    case 4u:  // EfiBootServicesData
    case 5u:  // EfiRuntimeServicesCode
    case 6u:  // EfiRuntimeServicesData
    case 7u:  // EfiConventionalMemory
    case 9u:  // EfiACPIReclaimMemory
    case 10u: // EfiACPIMemoryNVS
    case 14u: // EfiPersistentMemory
        return true;
    default:
        return false;
    }
}

[[nodiscard]] bool range_overlaps(u64 a_start, u64 a_end, u64 b_start, u64 b_end) noexcept {
    return a_start < b_end && b_start < a_end;
}

[[nodiscard]] bool desc_bounds(const X86EfiMemMapView& map, usize idx, u32& out_type, u64& out_start, u64& out_end,
                               u64& out_attr) noexcept {
    if (!map.base || map.desc_stride < 40u || idx >= map.entry_count) return false;
    const u8* d = map.base + idx * map.desc_stride;
    out_type = read_le32(d + 0u);
    out_start = read_le64(d + 8u);
    const u64 pages = read_le64(d + 24u);
    out_attr = read_le64(d + 32u);
    if (pages == 0u) return false;
    if (pages > (Limits<u64>::kMax - out_start) / as<u64>(kPageSize)) {
        out_end = Limits<u64>::kMax;
    } else {
        out_end = out_start + pages * as<u64>(kPageSize);
    }
    return out_end > out_start;
}

[[nodiscard]] u64 alloc_zero_table() noexcept {
    if (!g_pt_pool) return 0u;
    // Before CR3 switches to HHDM, keep bootstrap page tables below 4 GiB for UEFI identity access
    // and 32-bit CR3 compatibility in the x86_64 AP SIPI trampoline.
    const u64 pa = g_mmu_ready ? g_pt_pool->alloc_page() : g_pt_pool->alloc_page(0xFFFFFFFFULL);
    if (pa == 0u) return 0u;
    mem_zero(table_virt(pa), kPageSize);
    return pa;
}

[[nodiscard]] usize pt_index(u64 va, u32 level) noexcept {
    const u32 shift = 12u + (3u - level) * 9u;
    return as<usize>((va >> shift) & 0x1FFu);
}

void invlpg(u64 va) noexcept {
    asm volatile("invlpg (%0)" : : "r"(va) : "memory");
}

[[nodiscard]] u64 encode_4k_flags(PagePerms perms) noexcept {
    u64 f = kPtePresent;
    if (perms.writable) f |= kPteWrite;
    if (perms.user) f |= kPteUser;
    if (perms.global) f |= kPteGlobal;
    if (!perms.executable) f |= kPteNx;
    switch (perms.cache) {
    case CacheMode::WriteBack:
        break;
    case CacheMode::WriteCombining:
        f |= kPtePat4k; // PA4 = 0x01 (WC)
        break;
    case CacheMode::DeviceMmio:
        f |= kPtePcd | kPtePwt; // UC
        break;
    }
    return f;
}

[[nodiscard]] u64 encode_2m_flags(PagePerms perms) noexcept {
    u64 f = kPtePresent | kPtePs;
    if (perms.writable) f |= kPteWrite;
    if (perms.user) f |= kPteUser;
    if (perms.global) f |= kPteGlobal;
    if (!perms.executable) f |= kPteNx;
    switch (perms.cache) {
    case CacheMode::WriteBack:
        break;
    case CacheMode::WriteCombining:
        f |= kPtePat2m; // PA4 = 0x01 (WC)
        break;
    case CacheMode::DeviceMmio:
        f |= kPtePcd | kPtePwt; // UC
        break;
    }
    return f;
}

[[nodiscard]] PagePerms decode_x86_perms(u64 entry, bool is_2m) noexcept {
    PagePerms perms{};
    perms.readable = true;
    perms.writable = (entry & kPteWrite) != 0u;
    perms.executable = (entry & kPteNx) == 0u;
    perms.user = (entry & kPteUser) != 0u;
    perms.global = (entry & kPteGlobal) != 0u;
    const bool pat = (entry & (is_2m ? kPtePat2m : kPtePat4k)) != 0u;
    const bool pcd = (entry & kPtePcd) != 0u;
    const bool pwt = (entry & kPtePwt) != 0u;
    if (pcd || pwt) {
        perms.cache = CacheMode::DeviceMmio;
    } else if (pat) {
        perms.cache = CacheMode::WriteCombining;
    } else {
        perms.cache = CacheMode::WriteBack;
    }
    return perms;
}

[[nodiscard]] Error split_pd_2m_entry(u64* pd, usize pd_idx) noexcept {
    const u64 pde = pd[pd_idx];
    if ((pde & (kPtePresent | kPtePs)) != (kPtePresent | kPtePs)) {
        return Error::ok();
    }
    const u64 pt_phys = alloc_zero_table();
    if (pt_phys == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const u64 pa_base = pde & 0x000FFFFFFFE00000ULL;
    u64 pte_flags = kPtePresent;
    if ((pde & kPteWrite) != 0u) pte_flags |= kPteWrite;
    if ((pde & kPteUser) != 0u) pte_flags |= kPteUser;
    if ((pde & kPtePwt) != 0u) pte_flags |= kPtePwt;
    if ((pde & kPtePcd) != 0u) pte_flags |= kPtePcd;
    if ((pde & kPteGlobal) != 0u) pte_flags |= kPteGlobal;
    if ((pde & kPteNx) != 0u) pte_flags |= kPteNx;
    if ((pde & kPtePat2m) != 0u) pte_flags |= kPtePat4k;
    u64* pt = table_virt(pt_phys);
    for (usize i = 0u; i < 512u; ++i) {
        pt[i] = (pa_base + as<u64>(i) * as<u64>(kPageSize)) | pte_flags;
    }
    pd[pd_idx] = pt_phys | kPtePresent | kPteWrite | (pde & kPteUser);
    return Error::ok();
}

[[nodiscard]] Error map_2m_page(u64 va, u64 pa, PagePerms perms) noexcept {
    if (!perms.is_wx_valid()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    u64 cur_phys = g_pml4_phys;
    for (u32 lvl = 0u; lvl < 2u; ++lvl) {
        u64* tbl = table_virt(cur_phys);
        const usize idx = pt_index(va, lvl);
        if ((tbl[idx] & kPtePresent) == 0u) {
            const u64 next = alloc_zero_table();
            if (next == 0u) return Error{ErrorCode::OutOfRange, 0};
            tbl[idx] = next | kPtePresent | kPteWrite;
            cur_phys = next;
        } else {
            cur_phys = tbl[idx] & kPteAddrMask;
        }
    }
    table_virt(cur_phys)[pt_index(va, 2u)] = (pa & 0x000FFFFFFFE00000ULL) | encode_2m_flags(perms);
    return Error::ok();
}

[[nodiscard]] bool has_split_4k_pt(u64 va) noexcept {
    u64 cur_phys = g_pml4_phys;
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(va, lvl)];
        if ((entry & kPtePresent) == 0u) {
            return false;
        }
        if (lvl == 2u) {
            return (entry & kPtePs) == 0u;
        }
        cur_phys = entry & kPteAddrMask;
    }
    return false;
}

[[nodiscard]] Error map_4k_page(u64 va, u64 pa, PagePerms perms) noexcept {
    if (!perms.is_wx_valid()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if ((va & as<u64>(kPageMask)) != 0u || (pa & as<u64>(kPageMask)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    u64 cur_phys = g_pml4_phys;
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        u64* tbl = table_virt(cur_phys);
        const usize idx = pt_index(va, lvl);
        u64 entry = tbl[idx];
        if ((entry & kPtePresent) == 0u) {
            const u64 next = alloc_zero_table();
            if (next == 0u) return Error{ErrorCode::OutOfRange, 0};
            tbl[idx] = next | kPtePresent | kPteWrite;
            cur_phys = next;
        } else if (lvl == 2u && (entry & kPtePs) != 0u) {
            const Error s_err = split_pd_2m_entry(tbl, idx);
            if (s_err.is_err()) return s_err;
            entry = tbl[idx];
            cur_phys = entry & kPteAddrMask;
        } else {
            cur_phys = entry & kPteAddrMask;
        }
    }
    table_virt(cur_phys)[pt_index(va, 3u)] = (pa & kPteAddrMask) | encode_4k_flags(perms);
    return Error::ok();
}

[[nodiscard]] Error apply_pe_wx(const X86PeImageRange& pe) noexcept {
    if (pe.image_base == 0u || pe.image_size < as<u64>(kPageSize)) {
        return Error::ok();
    }
    const u8* img = reinterpret_cast<const u8*>(as<usize>(pe.image_base));
    if (img[0] != 'M' || img[1] != 'Z') {
        return Error::ok();
    }
    const usize pe_off = as<usize>(read_le32(img + 0x3Cu));
    if (pe_off >= pe.image_size || pe.image_size - pe_off < 24u) {
        return Error::ok();
    }
    if (img[pe_off + 0u] != 'P' || img[pe_off + 1u] != 'E' ||
        img[pe_off + 2u] != 0u || img[pe_off + 3u] != 0u) {
        return Error::ok();
    }
    const u16 num_sections = read_le16(img + pe_off + 6u);
    const u16 opt_hdr_size = read_le16(img + pe_off + 20u);
    const usize sec_table_off = pe_off + 24u + as<usize>(opt_hdr_size);
    if (sec_table_off >= pe.image_size ||
        as<u64>(num_sections) * 40u > pe.image_size - as<u64>(sec_table_off)) {
        return Error::ok();
    }

    // First pass: find lowest non-zero section RVA to mark PE headers Read-Only.
    u32 first_sec_rva = Limits<u32>::kMax;
    for (u16 s = 0u; s < num_sections; ++s) {
        const u8* sh = img + sec_table_off + as<usize>(s) * 40u;
        const u32 rva = read_le32(sh + 12u);
        if (rva > 0u && rva < first_sec_rva) {
            first_sec_rva = rva;
        }
    }
    if (first_sec_rva != Limits<u32>::kMax && first_sec_rva > 0u) {
        const u64 hdr_s = align_down_page_u64(pe.image_base);
        const u64 hdr_e = align_down_page_u64(pe.image_base + as<u64>(first_sec_rva));
        for (u64 pa = hdr_s; pa < hdr_e; pa += as<u64>(kPageSize)) {
            const Error e = map_4k_page(pa, pa, PagePerms::kernel_ro(CacheMode::WriteBack));
            if (e.is_err()) return e;
        }
    }

    // Second pass: apply strict W^X per PE section.
    for (u16 s = 0u; s < num_sections; ++s) {
        const u8* sh = img + sec_table_off + as<usize>(s) * 40u;
        const u32 vsize = read_le32(sh + 8u);
        const u32 rva = read_le32(sh + 12u);
        const u32 raw_size = read_le32(sh + 16u);
        const u32 chars = read_le32(sh + 36u);
        const u32 span = (vsize != 0u) ? vsize : raw_size;
        if (span == 0u) continue;
        if (as<u64>(rva) >= pe.image_size) continue;
        const u64 clamped_span = (as<u64>(span) > pe.image_size - as<u64>(rva))
                                     ? (pe.image_size - as<u64>(rva))
                                     : as<u64>(span);
        const u64 sec_s = align_down_page_u64(pe.image_base + as<u64>(rva));
        const u64 sec_e = align_up_page_u64(pe.image_base + as<u64>(rva) + clamped_span);

        PagePerms perms = PagePerms::kernel_ro(CacheMode::WriteBack);
        if ((chars & 0x20000000u) != 0u) {
            perms = PagePerms::kernel_rx();
        } else if ((chars & 0x80000000u) != 0u) {
            perms = PagePerms::kernel_rw(CacheMode::WriteBack);
        }
        for (u64 pa = sec_s; pa < sec_e; pa += as<u64>(kPageSize)) {
            const Error e = map_4k_page(pa, pa, perms);
            if (e.is_err()) return e;
        }
    }
    return Error::ok();
}

} // namespace

bool x86_64_try_recover_fault_probe(u64 vector, u64 fault_addr, u64& rip) noexcept {
    if (g_probe_active == 0u || vector != 14u || rip != g_probe_insn_rip) {
        return false;
    }
    g_probe_faulted = true;
    g_probe_far = fault_addr;
    rip = g_probe_resume_rip;
    return true;
}

Error x86_64_init_mmu(PageBitmapAllocator& pages,
                      const X86EfiMemMapView& mem_map,
                      const X86PeImageRange& kernel_pe,
                      const FramebufferInfo* fb) noexcept {
    // 1. Enable IA32_EFER.SCE (bit 0) and IA32_EFER.NXE (bit 11) before loading CR3.
    wrmsr(kMsrEfer, rdmsr(kMsrEfer) | (1ULL << 0) | (1ULL << 11));

    // Enable CR4.SMEP (bit 20) when supported so Ring 0 never executes Ring 3 pages.
    {
        u32 eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
        asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7u), "c"(0u));
        if ((ebx & (1u << 7)) != 0u) {
            u64 cr4 = 0u;
            asm volatile("mov %%cr4, %0\nor $(1 << 20), %0\nmov %0, %%cr4" : "=&r"(cr4) : : "memory");
        }
    }

    // 2. Program IA32_PAT: keep PA0=WB(6), PA1=WT(4), PA2=UC-(7), PA3=UC(0); set PA4=WC(1).
    u64 pat = rdmsr(kMsrPat);
    pat &= ~(0xFFULL << 32);
    pat |= (0x01ULL << 32);
    wrmsr(kMsrPat, pat);

    g_pt_pool = &pages;
    g_pml4_phys = alloc_zero_table();
    if (g_pml4_phys == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    constexpr u64 kBlock2M = 2ULL * 1024ULL * 1024ULL;
    constexpr u64 kLow4G = 0x100000000ULL;
    constexpr u64 kMaxHhdmPhys = kHhdmLimit - kHhdmOffset;

    // 3. Default all low 4 GiB physical space in HHDM to Uncached DeviceMmio (RW + NX).
    //    This guarantees PCIe ECAM, IOAPIC, HPET, LAPIC, and MMIO holes are never cached as WB RAM.
    for (u64 pa = 0u; pa < kLow4G; pa += kBlock2M) {
        const Error e = map_2m_page(kHhdmOffset + pa, pa, PagePerms::kernel_rw(CacheMode::DeviceMmio));
        if (e.is_err()) return e;
    }

    // 4a. Overlay WB RAM / ACPI regions inside [0 .. 4 GiB) (strictly RW + NX; Page 0x0 unmapped).
    for (u64 blk = 0u; blk < kLow4G; blk += kBlock2M) {
        const u64 blk_end = blk + kBlock2M;
        bool has_wb = false;
        bool has_mmio = false;
        for (usize i = 0u; i < mem_map.entry_count; ++i) {
            u32 type = 0u;
            u64 d_start = 0u;
            u64 d_end = 0u;
            u64 attr = 0u;
            if (!desc_bounds(mem_map, i, type, d_start, d_end, attr)) continue;
            if (!range_overlaps(blk, blk_end, d_start, d_end)) continue;
            if (is_mmio_desc(type)) {
                has_mmio = true;
            } else if (is_wb_desc(type, attr)) {
                has_wb = true;
            }
        }
        if (!has_wb) {
            continue;
        }
        if (!has_mmio) {
            const Error hh_err = map_2m_page(kHhdmOffset + blk, blk, PagePerms::kernel_rw(CacheMode::WriteBack));
            if (hh_err.is_err()) return hh_err;
            if (blk == 0u) {
                // Split [0 .. 2 MiB) into 4 KiB pages with Page 0x0 UNMAPPED (nullptr trap!).
                for (u64 pa = as<u64>(kPageSize); pa < kBlock2M; pa += as<u64>(kPageSize)) {
                    const Error e = map_4k_page(pa, pa, PagePerms::kernel_rw(CacheMode::WriteBack));
                    if (e.is_err()) return e;
                }
            } else {
                const Error id_err = map_2m_page(blk, blk, PagePerms::kernel_rw(CacheMode::WriteBack));
                if (id_err.is_err()) return id_err;
            }
        } else {
            // Mixed RAM/MMIO 2 MiB block: refine at 4 KiB granularity.
            for (u64 pa = blk; pa < blk_end; pa += as<u64>(kPageSize)) {
                const u64 pa_end = pa + as<u64>(kPageSize);
                bool page_wb = false;
                bool page_mmio = false;
                for (usize i = 0u; i < mem_map.entry_count; ++i) {
                    u32 type = 0u;
                    u64 d_start = 0u;
                    u64 d_end = 0u;
                    u64 attr = 0u;
                    if (!desc_bounds(mem_map, i, type, d_start, d_end, attr)) continue;
                    if (!range_overlaps(pa, pa_end, d_start, d_end)) continue;
                    if (is_mmio_desc(type)) {
                        page_mmio = true;
                    } else if (is_wb_desc(type, attr)) {
                        page_wb = true;
                    }
                }
                if (page_wb && !page_mmio) {
                    const Error hh_err = map_4k_page(kHhdmOffset + pa, pa, PagePerms::kernel_rw(CacheMode::WriteBack));
                    if (hh_err.is_err()) return hh_err;
                    if (pa != 0u) {
                        const Error id_err = map_4k_page(pa, pa, PagePerms::kernel_rw(CacheMode::WriteBack));
                        if (id_err.is_err()) return id_err;
                    }
                } else {
                    const Error hh_err = map_4k_page(kHhdmOffset + pa, pa, PagePerms::kernel_rw(CacheMode::DeviceMmio));
                    if (hh_err.is_err()) return hh_err;
                }
            }
        }
    }

    // 4b. Sparsely map physical memory descriptors strictly above 4 GiB (avoids scanning multi-GiB holes).
    for (usize i = 0u; i < mem_map.entry_count; ++i) {
        u32 type = 0u;
        u64 d_start = 0u;
        u64 d_end = 0u;
        u64 attr = 0u;
        if (!desc_bounds(mem_map, i, type, d_start, d_end, attr)) continue;
        if (d_end <= kLow4G || !is_mmio_desc(type)) continue;
        const u64 s = ((d_start < kLow4G ? kLow4G : d_start) & ~(kBlock2M - 1u));
        u64 e = (d_end > kMaxHhdmPhys) ? kMaxHhdmPhys : d_end;
        e = (e + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
        for (u64 pa = s; pa < e && pa < kMaxHhdmPhys; pa += kBlock2M) {
            const Error err = map_2m_page(kHhdmOffset + pa, pa, PagePerms::kernel_rw(CacheMode::DeviceMmio));
            if (err.is_err()) return err;
        }
    }
    for (usize i = 0u; i < mem_map.entry_count; ++i) {
        u32 type = 0u;
        u64 d_start = 0u;
        u64 d_end = 0u;
        u64 attr = 0u;
        if (!desc_bounds(mem_map, i, type, d_start, d_end, attr)) continue;
        if (d_end <= kLow4G || !is_wb_desc(type, attr)) continue;

        const u64 wb_start = align_up_page_u64((d_start < kLow4G) ? kLow4G : d_start);
        const u64 wb_end = align_down_page_u64((d_end > kMaxHhdmPhys) ? kMaxHhdmPhys : d_end);
        u64 cur = wb_start;
        while (cur < wb_end) {
            const u64 blk = cur & ~(kBlock2M - 1u);
            const u64 blk_end = blk + kBlock2M;
            bool mmio_conflict = false;
            for (usize j = 0u; j < mem_map.entry_count; ++j) {
                u32 t2 = 0u;
                u64 s2 = 0u;
                u64 e2 = 0u;
                u64 a2 = 0u;
                if (!desc_bounds(mem_map, j, t2, s2, e2, a2)) continue;
                if (is_mmio_desc(t2) && range_overlaps(blk, blk_end, s2, e2)) {
                    mmio_conflict = true;
                    break;
                }
            }
            if (cur == blk && blk_end <= wb_end && !mmio_conflict &&
                !has_split_4k_pt(kHhdmOffset + blk)) {
                const Error hh_err = map_2m_page(kHhdmOffset + blk, blk, PagePerms::kernel_rw(CacheMode::WriteBack));
                if (hh_err.is_err()) return hh_err;
                if (blk < kUserRegionBase && !has_split_4k_pt(blk)) {
                    const Error id_err = map_2m_page(blk, blk, PagePerms::kernel_rw(CacheMode::WriteBack));
                    if (id_err.is_err()) return id_err;
                }
                cur = blk_end;
            } else {
                // Partial 2 MiB boundary or MMIO overlap: map strictly valid WB pages at 4 KiB granularity.
                const u64 chunk_end = (wb_end < blk_end) ? wb_end : blk_end;
                for (u64 pa = cur; pa < chunk_end; pa += as<u64>(kPageSize)) {
                    const u64 pa_end = pa + as<u64>(kPageSize);
                    bool page_mmio = false;
                    for (usize j = 0u; j < mem_map.entry_count; ++j) {
                        u32 t2 = 0u;
                        u64 s2 = 0u;
                        u64 e2 = 0u;
                        u64 a2 = 0u;
                        if (!desc_bounds(mem_map, j, t2, s2, e2, a2)) continue;
                        if (is_mmio_desc(t2) && range_overlaps(pa, pa_end, s2, e2)) {
                            page_mmio = true;
                            break;
                        }
                    }
                    if (page_mmio) continue;
                    const Error hh_err = map_4k_page(kHhdmOffset + pa, pa, PagePerms::kernel_rw(CacheMode::WriteBack));
                    if (hh_err.is_err()) return hh_err;
                    if (pa < kUserRegionBase) {
                        const Error id_err = map_4k_page(pa, pa, PagePerms::kernel_rw(CacheMode::WriteBack));
                        if (id_err.is_err()) return id_err;
                    }
                }
                cur = chunk_end;
            }
        }
    }

    // 5. Enforce strict per-section PE/COFF W^X on the loaded BOOTX64.EFI image in lower-half.
    const Error pe_err = apply_pe_wx(kernel_pe);
    if (pe_err.is_err()) return pe_err;

    // 6. Mark GOP framebuffer in HHDM as Write-Combining (2 MiB aligned slices).
    if (fb && fb->is_valid()) {
        const u64 fb_start = fb->phys_base & ~(kBlock2M - 1u);
        const u64 fb_end = (fb->phys_base + as<u64>(fb->byte_size()) + (kBlock2M - 1u)) & ~(kBlock2M - 1u);
        for (u64 pa = fb_start; pa < fb_end; pa += kBlock2M) {
            const Error e = map_2m_page(kHhdmOffset + pa, pa, PagePerms::kernel_rw(CacheMode::WriteCombining));
            if (e.is_err()) return e;
        }
    }

    // Pre-allocate KernelVM PDPT + PD[0] + initial 8 MiB PT tables (4 x 2 MiB) so every
    // cloned user PML4 shares KernelVM and early thread/kmod stacks don't lazily fault-in PTs.
    {
        u64* pml4 = table_virt(g_pml4_phys);
        const usize kvm_idx = pt_index(kKernelVmBase, 0u);
        u64 pdpt_pa = pml4[kvm_idx] & kPteAddrMask;
        if ((pml4[kvm_idx] & kPtePresent) == 0u) {
            pdpt_pa = alloc_zero_table();
            if (pdpt_pa == 0u) return Error{ErrorCode::OutOfRange, 0};
            pml4[kvm_idx] = pdpt_pa | kPtePresent | kPteWrite;
        }
        u64* pdpt = table_virt(pdpt_pa);
        const usize pdpt_idx = pt_index(kKernelVmBase, 1u);
        u64 pd_pa = pdpt[pdpt_idx] & kPteAddrMask;
        if ((pdpt[pdpt_idx] & kPtePresent) == 0u) {
            pd_pa = alloc_zero_table();
            if (pd_pa == 0u) return Error{ErrorCode::OutOfRange, 0};
            pdpt[pdpt_idx] = pd_pa | kPtePresent | kPteWrite;
        }
        u64* pd = table_virt(pd_pa);
        for (usize i = 0u; i < 4u; ++i) {
            if ((pd[i] & kPtePresent) == 0u) {
                const u64 pt_pa = alloc_zero_table();
                if (pt_pa == 0u) return Error{ErrorCode::OutOfRange, 0};
                pd[i] = pt_pa | kPtePresent | kPteWrite;
            }
        }
    }

    // 7. Load CR3 and enable CR0.WP (bit 16) so Ring 0 enforces Read-Only W^X pages.
    u64 cr0 = 0u;
    asm volatile(
        "mov %1, %%cr3\n"
        "mov %%cr0, %0\n"
        "or $(1 << 16), %0\n"
        "mov %0, %%cr0\n"
        : "=&r"(cr0)
        : "r"(g_pml4_phys)
        : "memory"
    );

    g_mmu_ready = true;
    if (fb && fb->is_valid()) {
        x86_64_init_mtrr_wc_bsp(fb->phys_base, as<u64>(fb->byte_size()));
    }
    return Error::ok();
}

[[nodiscard]] Optional<PagePerms> query_perms_locked(u64 virt_addr) noexcept {
    u64 cur_phys = g_pml4_phys;
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
        if ((entry & kPtePresent) == 0u) return kNullOpt;
        if (lvl == 2u && (entry & kPtePs) != 0u) {
            return decode_x86_perms(entry, true);
        }
        cur_phys = entry & kPteAddrMask;
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(virt_addr, 3u)];
    if ((leaf & kPtePresent) == 0u) return kNullOpt;
    return decode_x86_perms(leaf, false);
}

namespace {

[[nodiscard]] bool can_shootdown_remote_tlbs() noexcept {
    return online_cpu_count() <= 1u || (local_irqs_enabled() && !in_irq_context());
}

struct TlbRangeShootdown {
    u64 start_va = 0u;
    u64 end_va = 0u;
    usize page_count = 0u;
};

void flush_all_local_tlb() noexcept {
    u64 cr3 = 0u;
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    asm volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

void tlb_shootdown_ipi_cb(void* ctx) noexcept {
    invlpg(as<u64>(reinterpret_cast<usize>(ctx)));
}

void tlb_range_shootdown_ipi_cb(void* ctx) noexcept {
    const auto* range = static_cast<const TlbRangeShootdown*>(ctx);
    if (!range) return;
    if (range->page_count > 32u) {
        flush_all_local_tlb();
        return;
    }
    for (u64 va = range->start_va; va < range->end_va; va += as<u64>(kPageSize)) {
        invlpg(va);
    }
}

void broadcast_tlb_shootdown(u64 virt_addr) noexcept {
    if (online_cpu_count() > 1u && local_irqs_enabled() && !in_irq_context()) {
        keel::discard(smp_call_on_others_sync(&tlb_shootdown_ipi_cb,
                                              reinterpret_cast<void*>(as<usize>(virt_addr))));
    }
}

} // namespace

Error x86_64_ensure_mmio_uc(u64 phys_addr, usize byte_len) noexcept {
    if (!g_mmu_ready || phys_addr == 0u || byte_len == 0u) {
        return Error::ok();
    }
    const bool can_sd = can_shootdown_remote_tlbs();
    bool any_modified = false;
    u64 mod_start = 0u;
    u64 mod_end = 0u;
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        constexpr u64 kBlock2M = 2ULL * 1024ULL * 1024ULL;
        const u64 s_pa = align_down_page_u64(phys_addr);
        const u64 end_raw = (as<u64>(byte_len) > Limits<u64>::kMax - phys_addr)
                                ? Limits<u64>::kMax
                                : (phys_addr + as<u64>(byte_len));
        const u64 e_pa = align_up_page_u64(end_raw);
        const PagePerms mmio_perms = PagePerms::kernel_rw(CacheMode::DeviceMmio);

        u64 pa = s_pa;
        while (pa < e_pa) {
            const u64 va = kHhdmOffset + pa;
            const bool aligned_2m = (pa & (kBlock2M - 1u)) == 0u;
            if (aligned_2m && (e_pa - pa) >= kBlock2M) {
                if (const auto q = query_perms_locked(va); q.has_value() && q->cache == CacheMode::DeviceMmio && !q->executable) {
                    pa += kBlock2M;
                    continue;
                }
                if (!can_sd) {
                    return Error{ErrorCode::InvalidArgument, 0};
                }
                const Error e = map_2m_page(va, pa, mmio_perms);
                if (e.is_err()) return e;
                invlpg(va);
                if (!any_modified) {
                    mod_start = va;
                    any_modified = true;
                }
                mod_end = va + kBlock2M;
                pa += kBlock2M;
                continue;
            }
            if (const auto q = query_perms_locked(va); q.has_value() && q->cache == CacheMode::DeviceMmio && !q->executable) {
                pa += as<u64>(kPageSize);
                continue;
            }
            if (!can_sd) {
                return Error{ErrorCode::InvalidArgument, 0};
            }
            const Error e = map_4k_page(va, pa, mmio_perms);
            if (e.is_err()) return e;
            invlpg(va);
            if (!any_modified) {
                mod_start = va;
                any_modified = true;
            }
            mod_end = va + as<u64>(kPageSize);
            pa += as<u64>(kPageSize);
        }
    }
    if (any_modified && online_cpu_count() > 1u) {
        TlbRangeShootdown range{mod_start, mod_end, as<usize>((mod_end - mod_start) / as<u64>(kPageSize))};
        keel::discard(smp_call_on_others_sync(&tlb_range_shootdown_ipi_cb, &range));
    }
    return Error::ok();
}

bool mmu_is_active() noexcept { return g_mmu_ready; }

u64 x86_64_pml4_phys() noexcept { return g_pml4_phys; }

void x86_64_init_ap_efer_pat() noexcept {
    wrmsr(kMsrEfer, rdmsr(kMsrEfer) | (1ULL << 0) | (1ULL << 11));
    u32 eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7u), "c"(0u));
    if ((ebx & (1u << 7)) != 0u) {
        u64 cr4 = 0u;
        asm volatile("mov %%cr4, %0\nor $(1 << 20), %0\nmov %0, %%cr4" : "=&r"(cr4) : : "memory");
    }
    u64 pat = rdmsr(kMsrPat);
    pat &= ~(0xFFULL << 32);
    pat |= (0x01ULL << 32);
    wrmsr(kMsrPat, pat);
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
    const bool can_sd = can_shootdown_remote_tlbs();
    bool was_present = false;
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        was_present = query_perms_locked(virt_addr).has_value();
        if (was_present && !can_sd) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
        const Error e = map_4k_page(virt_addr, phys_addr, perms);
        if (e.is_err()) return e;
        invlpg(virt_addr);
    }
    if (was_present) {
        broadcast_tlb_shootdown(virt_addr);
    }
    return Error::ok();
}

Error mmu_unmap_page(u64 virt_addr) noexcept {
    if (!g_mmu_ready || (virt_addr & as<u64>(kPageMask)) != 0u || !can_shootdown_remote_tlbs()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        u64 cur_phys = g_pml4_phys;
        for (u32 lvl = 0u; lvl < 3u; ++lvl) {
            u64* tbl = table_virt(cur_phys);
            const usize idx = pt_index(virt_addr, lvl);
            u64 entry = tbl[idx];
            if ((entry & kPtePresent) == 0u) {
                return Error{ErrorCode::NotFound, 0};
            }
            if (lvl == 2u && (entry & kPtePs) != 0u) {
                const Error s_err = split_pd_2m_entry(tbl, idx);
                if (s_err.is_err()) return s_err;
                entry = tbl[idx];
            }
            cur_phys = entry & kPteAddrMask;
        }
        u64* pt = table_virt(cur_phys);
        const usize idx = pt_index(virt_addr, 3u);
        if ((pt[idx] & kPtePresent) == 0u) {
            return Error{ErrorCode::NotFound, 0};
        }
        pt[idx] = 0u;
        invlpg(virt_addr);
    }
    // Broadcast synchronous TLB shootdown strictly AFTER releasing g_mmu_lock (IRQs restored).
    broadcast_tlb_shootdown(virt_addr);
    return Error::ok();
}

Error mmu_protect_page(u64 virt_addr, PagePerms perms) noexcept {
    if (!g_mmu_ready || !perms.is_wx_valid() || (virt_addr & as<u64>(kPageMask)) != 0u || !can_shootdown_remote_tlbs()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        u64 cur_phys = g_pml4_phys;
        for (u32 lvl = 0u; lvl < 3u; ++lvl) {
            u64* tbl = table_virt(cur_phys);
            const usize idx = pt_index(virt_addr, lvl);
            u64 entry = tbl[idx];
            if ((entry & kPtePresent) == 0u) {
                return Error{ErrorCode::NotFound, 0};
            }
            if (lvl == 2u && (entry & kPtePs) != 0u) {
                const Error s_err = split_pd_2m_entry(tbl, idx);
                if (s_err.is_err()) return s_err;
                entry = tbl[idx];
            }
            cur_phys = entry & kPteAddrMask;
        }
        u64* pt = table_virt(cur_phys);
        const usize idx = pt_index(virt_addr, 3u);
        if ((pt[idx] & kPtePresent) == 0u) {
            return Error{ErrorCode::NotFound, 0};
        }
        const u64 pa = pt[idx] & kPteAddrMask;
        pt[idx] = pa | encode_4k_flags(perms);
        invlpg(virt_addr);
    }
    // Broadcast synchronous TLB shootdown strictly AFTER releasing g_mmu_lock (IRQs restored).
    broadcast_tlb_shootdown(virt_addr);
    return Error::ok();
}

Optional<u64> mmu_translate(u64 virt_addr) noexcept {
    if (!g_mmu_ready) return kNullOpt;
    IrqSpinLockGuard guard(g_mmu_lock);
    u64 cur_phys = g_pml4_phys;
    for (u32 lvl = 0u; lvl < 3u; ++lvl) {
        const u64 entry = table_virt(cur_phys)[pt_index(virt_addr, lvl)];
        if ((entry & kPtePresent) == 0u) return kNullOpt;
        if (lvl == 2u && (entry & kPtePs) != 0u) {
            constexpr u64 kMask2M = (2ULL * 1024ULL * 1024ULL) - 1u;
            return (entry & (kPteAddrMask & ~kMask2M)) | (virt_addr & kMask2M);
        }
        cur_phys = entry & kPteAddrMask;
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(virt_addr, 3u)];
    if ((leaf & kPtePresent) == 0u) return kNullOpt;
    return (leaf & kPteAddrMask) | (virt_addr & as<u64>(kPageMask));
}

Optional<PagePerms> mmu_query_perms(u64 virt_addr) noexcept {
    if (!g_mmu_ready) return kNullOpt;
    IrqSpinLockGuard guard(g_mmu_lock);
    return query_perms_locked(virt_addr);
}

FaultProbeResult mmu_probe_read_u8(u64 virt_addr) noexcept {
    IrqSpinLockGuard guard(g_probe_lock);
    g_probe_faulted = false;
    g_probe_far = 0u;
    u8 val = 0u;
    u64 tmp_ip = 0u;
    asm volatile(
        "leaq 1f(%%rip), %1\n"
        "movq %1, (%2)\n"
        "leaq 2f(%%rip), %1\n"
        "movq %1, (%3)\n"
        "movb $1, (%4)\n"
        "1: movb (%5), %0\n"
        "2: movb $0, (%4)\n"
        : "+q"(val), "=&r"(tmp_ip)
        : "r"(const_cast<u64*>(&g_probe_insn_rip)),
          "r"(const_cast<u64*>(&g_probe_resume_rip)),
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
    u64 tmp_ip = 0u;
    asm volatile(
        "leaq 1f(%%rip), %0\n"
        "movq %0, (%1)\n"
        "leaq 2f(%%rip), %0\n"
        "movq %0, (%2)\n"
        "movb $1, (%3)\n"
        "1: movb %5, (%4)\n"
        "2: movb $0, (%3)\n"
        : "=&r"(tmp_ip)
        : "r"(const_cast<u64*>(&g_probe_insn_rip)),
          "r"(const_cast<u64*>(&g_probe_resume_rip)),
          "r"(const_cast<u8*>(&g_probe_active)),
          "r"(virt_addr),
          "q"(val)
        : "memory"
    );
    return FaultProbeResult{g_probe_faulted, g_probe_far, 0u};
}

namespace {

[[nodiscard]] bool is_valid_user_va_x64(u64 va) noexcept {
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

[[nodiscard]] u64 alloc_zero_user_table(PageBitmapAllocator& pages) noexcept {
    const u64 pa = pages.alloc_page();
    if (pa == 0u) return 0u;
    mem_zero(table_virt(pa), kPageSize);
    return pa;
}

void free_x64_user_subtree(PageBitmapAllocator& pages, u64 table_phys, u32 level) noexcept {
    if (table_phys == 0u) return;
    u64* tbl = table_virt(table_phys);
    if (level < 3u) {
        for (usize i = 0u; i < 512u; ++i) {
            const u64 entry = tbl[i];
            if ((entry & kPtePresent) != 0u && !(level == 2u && (entry & kPtePs) != 0u)) {
                free_x64_user_subtree(pages, entry & kPteAddrMask, level + 1u);
            }
        }
    }
    keel::discard(pages.free_pages(table_phys, 1u));
}

} // namespace

Result<u64> mmu_create_user_root(PageBitmapAllocator& pages) noexcept {
    if (!g_mmu_ready) return Error{ErrorCode::InvalidArgument, 0};
    const u64 root_pa = alloc_zero_user_table(pages);
    if (root_pa == 0u) return Error{ErrorCode::OutOfRange, 0};
    IrqSpinLockGuard guard(g_mmu_lock);
    u64* k_pml4 = table_virt(g_pml4_phys);
    u64* u_pml4 = table_virt(root_pa);
    // Keep PML4[0] (lower identity/kernel) strictly supervisor-only.
    u_pml4[0] = k_pml4[0] & ~kPteUser;
    // Share upper kernel half PML4[256..511] strictly supervisor-only.
    for (usize i = 256u; i < 512u; ++i) {
        u_pml4[i] = k_pml4[i] & ~kPteUser;
    }
    return root_pa;
}

Error mmu_destroy_user_root(PageBitmapAllocator& pages, u64 user_root_phys) noexcept {
    if (!g_mmu_ready || user_root_phys == 0u || user_root_phys == g_pml4_phys) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (mmu_active_user_root() == user_root_phys) {
        mmu_switch_user_root(0u);
    }
    u64* u_pml4 = table_virt(user_root_phys);
    // Walk strictly PML4[1..255]; NEVER touch shared [0] or [256..511].
    for (usize i = 1u; i < 256u; ++i) {
        const u64 entry = u_pml4[i];
        if ((entry & kPtePresent) != 0u) {
            free_x64_user_subtree(pages, entry & kPteAddrMask, 1u);
            u_pml4[i] = 0u;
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
    if (!is_valid_user_va_x64(user_va) || (phys_addr & as<u64>(kPageMask)) != 0u) {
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
            if ((entry & kPtePresent) == 0u) {
                const u64 next = alloc_zero_user_table(pages);
                if (next == 0u) return Error{ErrorCode::OutOfRange, 0};
                tbl[idx] = next | kPtePresent | kPteWrite | kPteUser;
                cur_phys = next;
            } else {
                cur_phys = entry & kPteAddrMask;
            }
        }
        u64* pt = table_virt(cur_phys);
        const usize idx = pt_index(user_va, 3u);
        need_flush = (pt[idx] & kPtePresent) != 0u;
        pt[idx] = (phys_addr & kPteAddrMask) | encode_4k_flags(perms);
        if (is_user_root_active_local(user_root_phys)) {
            invlpg(user_va);
        }
    }
    if (need_flush && is_user_root_active_remote(user_root_phys)) {
        broadcast_tlb_shootdown(user_va);
    }
    return Error::ok();
}

Optional<u64> mmu_user_unmap_page(u64 user_root_phys, u64 user_va) noexcept {
    if (!g_mmu_ready || user_root_phys == 0u || !is_valid_user_va_x64(user_va)) {
        return kNullOpt;
    }
    Optional<u64> unmapped = kNullOpt;
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        u64 cur_phys = user_root_phys;
        for (u32 lvl = 0u; lvl < 3u; ++lvl) {
            const u64 entry = table_virt(cur_phys)[pt_index(user_va, lvl)];
            if ((entry & kPtePresent) == 0u) return kNullOpt;
            cur_phys = entry & kPteAddrMask;
        }
        u64* pt = table_virt(cur_phys);
        const usize idx = pt_index(user_va, 3u);
        const u64 leaf = pt[idx];
        if ((leaf & kPtePresent) == 0u) return kNullOpt;
        pt[idx] = 0u;
        unmapped = leaf & kPteAddrMask;
        if (is_user_root_active_local(user_root_phys)) {
            invlpg(user_va);
        }
    }
    if (unmapped.has_value() && is_user_root_active_remote(user_root_phys)) {
        broadcast_tlb_shootdown(user_va);
    }
    return unmapped;
}

Error mmu_user_protect_page(u64 user_root_phys, u64 user_va, PagePerms perms) noexcept {
    if (!g_mmu_ready || user_root_phys == 0u || !perms.user || !perms.is_wx_valid() || !is_valid_user_va_x64(user_va)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    {
        IrqSpinLockGuard guard(g_mmu_lock);
        u64 cur_phys = user_root_phys;
        for (u32 lvl = 0u; lvl < 3u; ++lvl) {
            const u64 entry = table_virt(cur_phys)[pt_index(user_va, lvl)];
            if ((entry & kPtePresent) == 0u) return Error{ErrorCode::NotFound, 0};
            cur_phys = entry & kPteAddrMask;
        }
        u64* pt = table_virt(cur_phys);
        const usize idx = pt_index(user_va, 3u);
        if ((pt[idx] & kPtePresent) == 0u) return Error{ErrorCode::NotFound, 0};
        pt[idx] = (pt[idx] & kPteAddrMask) | encode_4k_flags(perms);
        if (is_user_root_active_local(user_root_phys)) {
            invlpg(user_va);
        }
    }
    if (is_user_root_active_remote(user_root_phys)) {
        broadcast_tlb_shootdown(user_va);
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
        if ((entry & kPtePresent) == 0u) return kNullOpt;
        cur_phys = entry & kPteAddrMask;
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(user_va, 3u)];
    if ((leaf & kPtePresent) == 0u) return kNullOpt;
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
        if ((entry & kPtePresent) == 0u) return kNullOpt;
        cur_phys = entry & kPteAddrMask;
    }
    const u64 leaf = table_virt(cur_phys)[pt_index(user_va, 3u)];
    if ((leaf & kPtePresent) == 0u) return kNullOpt;
    return decode_x86_perms(leaf, false);
}

void mmu_switch_user_root(u64 user_root_phys) noexcept {
    if (!g_mmu_ready) return;
    const u32 cid = current_cpu_id();
    if (cid < kMaxCpus) {
        g_cpu_active_user_root[cid].store(user_root_phys, MemoryOrder::Release);
    }
    const u64 target = (user_root_phys != 0u) ? user_root_phys : g_pml4_phys;
    u64 cr3 = 0u;
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    if ((cr3 & kPteAddrMask) != target) {
        asm volatile("mov %0, %%cr3" : : "r"(target) : "memory");
    }
}

u64 mmu_active_user_root() noexcept {
    if (!g_mmu_ready) return 0u;
    u64 cr3 = 0u;
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    const u64 pa = cr3 & kPteAddrMask;
    return (pa == g_pml4_phys) ? 0u : pa;
}

void mmu_sync_icache_range(u64 virt_addr, usize size_bytes) noexcept {
    keel::discard(virt_addr);
    keel::discard(size_bytes);
    asm volatile("mfence" ::: "memory");
}

} // namespace keel::bare
