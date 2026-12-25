#include "keel/bare/intel_gpu.h"
#include "intel_pci_ids.h"
#include "keel/memory.h"

namespace keel::bare {

Optional<IntelSkuInfo> classify_intel_gpu_pci_id(u16 vendor_id, u16 device_id) noexcept {
    if (vendor_id != 0x8086u) return kNullOpt;
    for (const auto& entry : intel_detail::kIntelGpuTable) {
        if (entry.device_id == device_id) {
            return entry;
        }
    }
    return kNullOpt;
}

// ============================================================================
// GGTT (Global Graphics Translation Table)
// ============================================================================

Error IntelGgtt::init(GpuMmioIo& bar0, usize entry_count, usize reserved_low_pages) noexcept {
    shutdown();
    if (entry_count == 0u) return Error{ErrorCode::InvalidArgument, 0};
    m_mmio = &bar0;
    m_entry_count = entry_count;
    const usize bitmap_bytes = (entry_count + 7u) / 8u;
    m_used_bitmap.resize(bitmap_bytes, u8{0});
    const usize res = (reserved_low_pages < entry_count) ? reserved_low_pages : entry_count;
    for (usize i = 0u; i < res; ++i) {
        m_used_bitmap[i >> 3u] |= as<u8>(1u << (i & 7u));
    }
    m_next_free_page = res;
    m_boot_reserved_end = as<u64>(res) * as<u64>(kPageSize);
    return Error::ok();
}

void IntelGgtt::shutdown() noexcept {
    m_used_bitmap.clear();
    m_mmio = nullptr;
    m_entry_count = 0u;
    m_next_free_page = 0u;
    m_boot_reserved_end = 0u;
}

u64 IntelGgtt::alloc_pages(usize page_count) noexcept {
    if (!is_initialized() || page_count == 0u || page_count > m_entry_count) return 0u;
    usize run = 0u;
    usize start = m_next_free_page;
    for (usize i = m_next_free_page; i < m_entry_count; ++i) {
        const bool used = (m_used_bitmap[i >> 3u] & (1u << (i & 7u))) != 0u;
        if (!used) {
            if (run == 0u) start = i;
            if (++run == page_count) {
                for (usize k = start; k < start + page_count; ++k) {
                    m_used_bitmap[k >> 3u] |= as<u8>(1u << (k & 7u));
                }
                m_next_free_page = start + page_count;
                return as<u64>(start) * as<u64>(kPageSize);
            }
        } else {
            run = 0u;
        }
    }
    // Retry from start in case low pages were freed
    run = 0u;
    for (usize i = 1u; i < m_next_free_page && i < m_entry_count; ++i) {
        const bool used = (m_used_bitmap[i >> 3u] & (1u << (i & 7u))) != 0u;
        if (!used) {
            if (run == 0u) start = i;
            if (++run == page_count) {
                for (usize k = start; k < start + page_count; ++k) {
                    m_used_bitmap[k >> 3u] |= as<u8>(1u << (k & 7u));
                }
                return as<u64>(start) * as<u64>(kPageSize);
            }
        } else {
            run = 0u;
        }
    }
    return 0u;
}

void IntelGgtt::free_pages(u64 ggtt_offset, usize page_count) noexcept {
    if (!is_initialized() || page_count == 0u) return;
    const usize start = as<usize>(ggtt_offset >> kPageShift);
    if (start >= m_entry_count) return;
    const usize end = (start + page_count <= m_entry_count) ? (start + page_count) : m_entry_count;
    for (usize i = start; i < end; ++i) {
        m_used_bitmap[i >> 3u] &= as<u8>(~(1u << (i & 7u)));
    }
    if (start < m_next_free_page && as<u64>(start) * as<u64>(kPageSize) >= m_boot_reserved_end) {
        m_next_free_page = start;
    }
}

Error IntelGgtt::map_pages(u64 ggtt_offset, u64 phys_addr, usize page_count, bool cacheable) noexcept {
    if (!is_initialized()) return Error{ErrorCode::InvalidArgument, 0};
    const usize start = as<usize>(ggtt_offset >> kPageShift);
    if (start + page_count > m_entry_count) return Error{ErrorCode::OutOfRange, 0};
    const u64 flags = kPteValid | (cacheable ? kPteLlc : 0ULL);
    for (usize i = 0u; i < page_count; ++i) {
        const u64 pte = ((phys_addr + as<u64>(i) * as<u64>(kPageSize)) & ~0xFFFULL) | flags;
        const usize off = kBar0GgttOffset + (start + i) * sizeof(u64);
        m_mmio->write64(off, pte);
    }
    return Error::ok();
}

void IntelGgtt::unmap_pages(u64 ggtt_offset, usize page_count) noexcept {
    if (!is_initialized()) return;
    const usize start = as<usize>(ggtt_offset >> kPageShift);
    if (start >= m_entry_count) return;
    const usize end = (start + page_count <= m_entry_count) ? (start + page_count) : m_entry_count;
    for (usize i = start; i < end; ++i) {
        m_mmio->write64(kBar0GgttOffset + i * sizeof(u64), 0ULL);
    }
}

u64 IntelGgtt::read_pte(usize index) const noexcept {
    if (!is_initialized() || index >= m_entry_count) return 0ULL;
    return m_mmio->read64(kBar0GgttOffset + index * sizeof(u64));
}

void IntelGgtt::set_boot_reserved_end(u64 end_offset) noexcept {
    m_boot_reserved_end = end_offset;
    if (!is_initialized() || end_offset == 0u) return;
    const usize pages_raw = as<usize>((end_offset + as<u64>(kPageSize) - 1ULL) >> kPageShift);
    const usize end_page = (pages_raw < m_entry_count) ? pages_raw : m_entry_count;
    for (usize i = 0u; i < end_page; ++i) {
        m_used_bitmap[i >> 3u] |= as<u8>(1u << (i & 7u));
    }
    if (m_next_free_page < end_page) {
        m_next_free_page = end_page;
    }
}

// ============================================================================
// 48-bit 4-level PPGTT (PML4 -> PDPT -> PD -> PT)
// ============================================================================

u64* IntelPpgtt48::alloc_table(u64& out_phys) noexcept {
    out_phys = 0u;
    if (!m_pages) return nullptr;
    auto dma_r = DmaBuffer::alloc(*m_pages, 1u, 1u);
    if (dma_r.is_err()) return nullptr;
    out_phys = dma_r.value().phys();
    u64* virt = reinterpret_cast<u64*>(dma_r.value().virt());
    m_tables.push_back(keel::move(dma_r.value()));
    return virt;
}

u64* IntelPpgtt48::phys_to_table(u64 phys) const noexcept {
    for (usize i = 0u; i < m_tables.size(); ++i) {
        if (m_tables[i].phys() == phys) {
            return reinterpret_cast<u64*>(m_tables[i].virt());
        }
    }
    return nullptr;
}

Error IntelPpgtt48::init(PageBitmapAllocator& pages) noexcept {
    shutdown();
    m_pages = &pages;
    m_pml4_virt = alloc_table(m_pml4_phys);
    if (!m_pml4_virt || m_pml4_phys == 0u) {
        shutdown();
        return Error{ErrorCode::OutOfRange, 0};
    }
    return Error::ok();
}

void IntelPpgtt48::shutdown() noexcept {
    for (usize i = m_tables.size(); i > 0u; --i) {
        m_tables[i - 1u].reset();
    }
    m_tables.clear();
    m_pml4_phys = 0u;
    m_pml4_virt = nullptr;
    m_pages = nullptr;
}

Error IntelPpgtt48::map_pages(u64 gpu_va, u64 phys_addr, usize page_count, bool writable, bool uncached) noexcept {
    if (!is_initialized() || (gpu_va & 0xFFFULL) != 0u || (phys_addr & 0xFFFULL) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 leaf_flags = kPtePresent | (writable ? kPteWrite : 0ULL) | (uncached ? (kPtePcd | kPtePwt) : 0ULL);
    const u64 dir_flags = kPtePresent | kPteWrite;

    for (usize p = 0u; p < page_count; ++p) {
        const u64 va = gpu_va + as<u64>(p) * as<u64>(kPageSize);
        const u64 pa = phys_addr + as<u64>(p) * as<u64>(kPageSize);
        const usize i4 = as<usize>((va >> 39u) & 0x1FFu);
        const usize i3 = as<usize>((va >> 30u) & 0x1FFu);
        const usize i2 = as<usize>((va >> 21u) & 0x1FFu);
        const usize i1 = as<usize>((va >> 12u) & 0x1FFu);

        u64* table = m_pml4_virt;
        const usize idxs[3]{i4, i3, i2};
        for (usize lvl = 0u; lvl < 3u; ++lvl) {
            u64 entry = table[idxs[lvl]];
            if ((entry & kPtePresent) == 0u) {
                u64 child_phys = 0u;
                u64* child = alloc_table(child_phys);
                if (!child) return Error{ErrorCode::OutOfRange, 0};
                table[idxs[lvl]] = (child_phys & kPteAddrMask) | dir_flags;
                table = child;
            } else {
                table = phys_to_table(entry & kPteAddrMask);
                if (!table) return Error{ErrorCode::InvalidData, 0};
            }
        }
        table[i1] = (pa & kPteAddrMask) | leaf_flags;
    }
    return Error::ok();
}

void IntelPpgtt48::unmap_pages(u64 gpu_va, usize page_count) noexcept {
    if (!is_initialized()) return;
    for (usize p = 0u; p < page_count; ++p) {
        const u64 va = gpu_va + as<u64>(p) * as<u64>(kPageSize);
        const usize i4 = as<usize>((va >> 39u) & 0x1FFu);
        const usize i3 = as<usize>((va >> 30u) & 0x1FFu);
        const usize i2 = as<usize>((va >> 21u) & 0x1FFu);
        const usize i1 = as<usize>((va >> 12u) & 0x1FFu);

        const u64 e4 = m_pml4_virt[i4];
        if ((e4 & kPtePresent) == 0u) continue;
        u64* pdpt = phys_to_table(e4 & kPteAddrMask);
        if (!pdpt || (pdpt[i3] & kPtePresent) == 0u) continue;
        u64* pd = phys_to_table(pdpt[i3] & kPteAddrMask);
        if (!pd || (pd[i2] & kPtePresent) == 0u) continue;
        u64* pt = phys_to_table(pd[i2] & kPteAddrMask);
        if (!pt) continue;
        pt[i1] = 0ULL;
    }
}

Optional<u64> IntelPpgtt48::translate(u64 gpu_va) const noexcept {
    if (!is_initialized()) return kNullOpt;
    const usize i4 = as<usize>((gpu_va >> 39u) & 0x1FFu);
    const usize i3 = as<usize>((gpu_va >> 30u) & 0x1FFu);
    const usize i2 = as<usize>((gpu_va >> 21u) & 0x1FFu);
    const usize i1 = as<usize>((gpu_va >> 12u) & 0x1FFu);

    const u64 e4 = m_pml4_virt[i4];
    if ((e4 & kPtePresent) == 0u) return kNullOpt;
    const u64* pdpt = phys_to_table(e4 & kPteAddrMask);
    if (!pdpt) return kNullOpt;
    const u64 e3 = pdpt[i3];
    if ((e3 & kPtePresent) == 0u) return kNullOpt;
    const u64* pd = phys_to_table(e3 & kPteAddrMask);
    if (!pd) return kNullOpt;
    const u64 e2 = pd[i2];
    if ((e2 & kPtePresent) == 0u) return kNullOpt;
    const u64* pt = phys_to_table(e2 & kPteAddrMask);
    if (!pt) return kNullOpt;
    const u64 e1 = pt[i1];
    if ((e1 & kPtePresent) == 0u) return kNullOpt;
    return (e1 & kPteAddrMask) | (gpu_va & 0xFFFULL);
}

} // namespace keel::bare
