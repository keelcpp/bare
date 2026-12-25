#include "keel/bare/rockchip_mali_gpu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

// Mali MMU AS register offsets
constexpr usize kMaliMmuAsBase = 0x2400u;
constexpr usize kMaliMmuAsStride = 0x40u;
constexpr usize kAsTranstabLo = 0x00u;
constexpr usize kAsTranstabHi = 0x04u;
constexpr usize kAsMemattrLo = 0x08u;
constexpr usize kAsMemattrHi = 0x0Cu;
constexpr usize kAsCommand = 0x18u;
constexpr usize kAsTranscfgLo = 0x30u;
constexpr u32 kAsCommandUpdate = 0x01u;
constexpr u32 kAsCommandFlushPt = 0x04u;

} // namespace

u64* MaliMmu::alloc_table(u64& out_phys) noexcept {
    out_phys = 0u;
    if (!m_pages) return nullptr;
    auto d = DmaBuffer::alloc(*m_pages, 1u, 1u);
    if (d.is_err()) return nullptr;
    out_phys = d.value().phys();
    u64* virt = reinterpret_cast<u64*>(d.value().virt());
    m_tables.push_back(keel::move(d.value()));
    return virt;
}

u64* MaliMmu::phys_to_table(u64 phys) const noexcept {
    for (usize i = 0u; i < m_tables.size(); ++i) {
        if (m_tables[i].phys() == phys) return reinterpret_cast<u64*>(m_tables[i].virt());
    }
    return nullptr;
}

Error MaliMmu::init(PageBitmapAllocator& pages, GpuMmioIo& gpu_mmio, u32 as_idx) noexcept {
    shutdown();
    m_pages = &pages;
    m_mmio = &gpu_mmio;
    m_as_idx = (as_idx < 8u) ? as_idx : 0u;
    m_pgd_virt = alloc_table(m_pgd_phys);
    if (!m_pgd_virt || m_pgd_phys == 0u) {
        shutdown();
        return Error{ErrorCode::OutOfRange, 0};
    }

    const usize ab = kMaliMmuAsBase + as<usize>(m_as_idx) * kMaliMmuAsStride;
    m_mmio->write32(ab + kAsMemattrLo, 0x88u | (0x48u << 8)); // attr0=WB, attr1=WC
    m_mmio->write32(ab + kAsMemattrHi, 0u);
    m_mmio->write32(ab + kAsTranscfgLo, 0x08u); // AArch64 4-level LPAE mode
    m_mmio->write32(ab + kAsTranstabLo, as<u32>(m_pgd_phys & 0xFFFFFFFFULL));
    m_mmio->write32(ab + kAsTranstabHi, as<u32>(m_pgd_phys >> 32));
    m_mmio->write32(ab + kAsCommand, kAsCommandUpdate);
    return Error::ok();
}

void MaliMmu::shutdown() noexcept {
    if (m_mmio) {
        const usize ab = kMaliMmuAsBase + as<usize>(m_as_idx) * kMaliMmuAsStride;
        m_mmio->write32(ab + kAsCommand, kAsCommandFlushPt);
        m_mmio->write32(ab + kAsTranstabLo, 0u);
        m_mmio->write32(ab + kAsTranstabHi, 0u);
    }
    for (usize i = m_tables.size(); i > 0u; --i) {
        m_tables[i - 1u].reset();
    }
    m_tables.clear();
    m_pgd_phys = 0u;
    m_pgd_virt = nullptr;
    m_mmio = nullptr;
    m_pages = nullptr;
}

Error MaliMmu::map_pages(u64 gpu_va, u64 phys_addr, usize page_count, bool writable, bool uncached) noexcept {
    if (!is_initialized() || (gpu_va & 0xFFFULL) != 0u || (phys_addr & 0xFFFULL) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 attr_idx = uncached ? 1ULL : 0ULL;
    const u64 ap = writable ? 0ULL : (2ULL << 6);
    const u64 leaf_flags = kLpaeEntryPage | (attr_idx << kLpaeAttrIdxShift) | ap | kLpaeAccessFlag;

    for (usize p = 0u; p < page_count; ++p) {
        const u64 va = gpu_va + as<u64>(p) * as<u64>(kPageSize);
        const u64 pa = phys_addr + as<u64>(p) * as<u64>(kPageSize);
        const usize i0 = as<usize>((va >> 39u) & 0x1FFu);
        const usize i1 = as<usize>((va >> 30u) & 0x1FFu);
        const usize i2 = as<usize>((va >> 21u) & 0x1FFu);
        const usize i3 = as<usize>((va >> 12u) & 0x1FFu);

        u64* table = m_pgd_virt;
        const usize idxs[3]{i0, i1, i2};
        for (usize lvl = 0u; lvl < 3u; ++lvl) {
            const u64 e = table[idxs[lvl]];
            if ((e & 1ULL) == 0u) {
                u64 child_pa = 0u;
                u64* child = alloc_table(child_pa);
                if (!child) return Error{ErrorCode::OutOfRange, 0};
                table[idxs[lvl]] = (child_pa & kLpaeAddrMask) | kLpaeEntryTable;
                table = child;
            } else {
                table = phys_to_table(e & kLpaeAddrMask);
                if (!table) return Error{ErrorCode::InvalidData, 0};
            }
        }
        table[i3] = (pa & kLpaeAddrMask) | leaf_flags;
    }
    flush_pt();
    return Error::ok();
}

void MaliMmu::unmap_pages(u64 gpu_va, usize page_count) noexcept {
    if (!is_initialized()) return;
    for (usize p = 0u; p < page_count; ++p) {
        const u64 va = gpu_va + as<u64>(p) * as<u64>(kPageSize);
        const usize i0 = as<usize>((va >> 39u) & 0x1FFu);
        const usize i1 = as<usize>((va >> 30u) & 0x1FFu);
        const usize i2 = as<usize>((va >> 21u) & 0x1FFu);
        const usize i3 = as<usize>((va >> 12u) & 0x1FFu);
        const u64 e0 = m_pgd_virt[i0];
        if ((e0 & 1ULL) == 0u) continue;
        u64* t1 = phys_to_table(e0 & kLpaeAddrMask);
        if (!t1 || (t1[i1] & 1ULL) == 0u) continue;
        u64* t2 = phys_to_table(t1[i1] & kLpaeAddrMask);
        if (!t2 || (t2[i2] & 1ULL) == 0u) continue;
        u64* t3 = phys_to_table(t2[i2] & kLpaeAddrMask);
        if (!t3) continue;
        t3[i3] = 0ULL;
    }
    flush_pt();
}

void MaliMmu::flush_pt() noexcept {
    if (!m_mmio) return;
    const usize ab = kMaliMmuAsBase + as<usize>(m_as_idx) * kMaliMmuAsStride;
    m_mmio->write32(ab + kAsCommand, kAsCommandFlushPt);
}

Optional<u64> MaliMmu::translate(u64 gpu_va) const noexcept {
    if (!is_initialized()) return kNullOpt;
    const usize i0 = as<usize>((gpu_va >> 39u) & 0x1FFu);
    const usize i1 = as<usize>((gpu_va >> 30u) & 0x1FFu);
    const usize i2 = as<usize>((gpu_va >> 21u) & 0x1FFu);
    const usize i3 = as<usize>((gpu_va >> 12u) & 0x1FFu);
    const u64 e0 = m_pgd_virt[i0];
    if ((e0 & 1ULL) == 0u) return kNullOpt;
    const u64* t1 = phys_to_table(e0 & kLpaeAddrMask);
    if (!t1) return kNullOpt;
    const u64 e1 = t1[i1];
    if ((e1 & 1ULL) == 0u) return kNullOpt;
    const u64* t2 = phys_to_table(e1 & kLpaeAddrMask);
    if (!t2) return kNullOpt;
    const u64 e2 = t2[i2];
    if ((e2 & 1ULL) == 0u) return kNullOpt;
    const u64* t3 = phys_to_table(e2 & kLpaeAddrMask);
    if (!t3) return kNullOpt;
    const u64 e3 = t3[i3];
    if ((e3 & 1ULL) == 0u) return kNullOpt;
    return (e3 & kLpaeAddrMask) | (gpu_va & 0xFFFULL);
}

} // namespace keel::bare
