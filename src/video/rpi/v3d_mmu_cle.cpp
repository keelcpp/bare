#include "keel/bare/rpi_gpu.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

// V3D Hub MMU registers
constexpr usize kV3dMmuCtl = 0x1200u;
constexpr usize kV3dMmuPtPaBase = 0x1220u;
constexpr u32 kV3dMmuCtlEnable = 1u << 0;
constexpr u32 kV3dMmuCtlTlbClear = 1u << 4;

// V3D Core CLE registers
constexpr usize kV3dCleCt0ca = 0x0110u;
constexpr usize kV3dCleCt0ea = 0x0118u;
constexpr usize kV3dCleCt1ca = 0x0114u;
constexpr usize kV3dCleCt1ea = 0x011Cu;
constexpr usize kV3dCleBfc = 0x0134u;
constexpr usize kV3dCleRfc = 0x0138u;

inline void push_u8(Array<u8>& buf, u8 v) noexcept { buf.push_back(v); }
inline void push_u16_le(Array<u8>& buf, u16 v) noexcept {
    buf.push_back(as<u8>(v & 0xFFu));
    buf.push_back(as<u8>((v >> 8) & 0xFFu));
}
inline void push_u32_le(Array<u8>& buf, u32 v) noexcept {
    buf.push_back(as<u8>(v & 0xFFu));
    buf.push_back(as<u8>((v >> 8) & 0xFFu));
    buf.push_back(as<u8>((v >> 16) & 0xFFu));
    buf.push_back(as<u8>((v >> 24) & 0xFFu));
}

} // namespace

// ============================================================================
// V3D 1-level 4 KiB GPU MMU
// ============================================================================

Error V3dMmu::init(PageBitmapAllocator& pages, GpuMmioIo& hub_mmio, usize pt_pages) noexcept {
    shutdown();
    if (pt_pages == 0u) return Error{ErrorCode::InvalidArgument, 0};
    auto d = DmaBuffer::alloc(pages, pt_pages, 1u);
    if (d.is_err()) return d.error();
    m_pt_dma = keel::move(d.value());
    m_hub = &hub_mmio;
    m_entry_count = m_pt_dma.size_bytes() / sizeof(u32);
    m_hub->write32(kV3dMmuPtPaBase, as<u32>(m_pt_dma.phys() >> 12));
    m_hub->write32(kV3dMmuCtl, kV3dMmuCtlEnable | kV3dMmuCtlTlbClear);
    return Error::ok();
}

void V3dMmu::shutdown() noexcept {
    if (m_hub) {
        m_hub->write32(kV3dMmuCtl, 0u);
    }
    m_pt_dma.reset();
    m_hub = nullptr;
    m_entry_count = 0u;
}

Error V3dMmu::map_pages(u32 gpu_va, u64 phys_addr, usize page_count, bool writable) noexcept {
    if (!is_initialized() || (gpu_va & 0xFFFu) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    const usize start = as<usize>(gpu_va >> 12);
    if (start + page_count > m_entry_count) return Error{ErrorCode::OutOfRange, 0};
    u32* ptes = reinterpret_cast<u32*>(m_pt_dma.virt());
    const u32 flags = kPteValid | (writable ? kPteWritable : 0u);
    for (usize i = 0u; i < page_count; ++i) {
        const u64 pa = phys_addr + as<u64>(i) * as<u64>(kPageSize);
        ptes[start + i] = as<u32>((pa >> 12) & 0x0FFFFFFFu) | flags;
    }
    flush_tlb();
    return Error::ok();
}

void V3dMmu::unmap_pages(u32 gpu_va, usize page_count) noexcept {
    if (!is_initialized()) return;
    const usize start = as<usize>(gpu_va >> 12);
    if (start >= m_entry_count) return;
    const usize end = (start + page_count <= m_entry_count) ? (start + page_count) : m_entry_count;
    u32* ptes = reinterpret_cast<u32*>(m_pt_dma.virt());
    for (usize i = start; i < end; ++i) ptes[i] = 0u;
    flush_tlb();
}

void V3dMmu::flush_tlb() noexcept {
    if (!m_hub) return;
    m_hub->write32(kV3dMmuCtl, kV3dMmuCtlEnable | kV3dMmuCtlTlbClear);
}

Optional<u64> V3dMmu::translate(u32 gpu_va) const noexcept {
    if (!is_initialized()) return kNullOpt;
    const usize idx = as<usize>(gpu_va >> 12);
    if (idx >= m_entry_count) return kNullOpt;
    const u32* ptes = reinterpret_cast<const u32*>(m_pt_dma.virt());
    const u32 pte = ptes[idx];
    if ((pte & kPteValid) == 0u) return kNullOpt;
    return (as<u64>(pte & 0x0FFFFFFFu) << 12) | as<u64>(gpu_va & 0xFFFu);
}

// ============================================================================
// V3D BCL / RCL Packet Builders
// ============================================================================

void build_v3d_bcl(Array<u8>& out_bcl, const V3dCleDrawParams& p, u32 v3d_ver) noexcept {
    keel::discard(v3d_ver);
    // TILE_BINNING_MODE_CFG (opcode 120)
    push_u8(out_bcl, 120u);
    push_u32_le(out_bcl, p.tile_alloc_va);
    push_u32_le(out_bcl, p.tile_alloc_size);
    push_u32_le(out_bcl, p.tile_state_va);
    push_u16_le(out_bcl, as<u16>((p.width + 63u) / 64u));
    push_u16_le(out_bcl, as<u16>((p.height + 63u) / 64u));
    push_u8(out_bcl, 0x00u);

    // START_TILE_BINNING (opcode 6)
    push_u8(out_bcl, 6u);

    // CLIP_WINDOW (opcode 102)
    const u32 cw = (p.clip_w > 0u || p.clip_h > 0u) ? p.clip_w : p.width;
    const u32 ch = (p.clip_w > 0u || p.clip_h > 0u) ? p.clip_h : p.height;
    push_u8(out_bcl, 102u);
    push_u16_le(out_bcl, as<u16>(p.clip_x));
    push_u16_le(out_bcl, as<u16>(p.clip_y));
    push_u16_le(out_bcl, as<u16>(cw));
    push_u16_le(out_bcl, as<u16>(ch));

    // CFG_BITS (opcode 96)
    push_u8(out_bcl, 96u);
    push_u8(out_bcl, 0x03u); // front + back facing
    push_u8(out_bcl, p.depth_test ? 0x10u : 0x00u);
    push_u8(out_bcl, 0x00u);

    // VIEWPORT_OFFSET (opcode 103)
    const i32 cx = (p.vp_cx_fixed16 != 0 || p.vp_cy_fixed16 != 0)
        ? p.vp_cx_fixed16
        : as<i32>((p.width * 16u) / 2u);
    const i32 cy = (p.vp_cx_fixed16 != 0 || p.vp_cy_fixed16 != 0)
        ? p.vp_cy_fixed16
        : as<i32>((p.height * 16u) / 2u);
    push_u8(out_bcl, 103u);
    push_u16_le(out_bcl, as<u16>(cx & 0xFFFF));
    push_u16_le(out_bcl, as<u16>(cy & 0xFFFF));

    if (p.blend_enable) {
        // BLEND_CFG (opcode 84)
        push_u8(out_bcl, 84u);
        push_u16_le(out_bcl, 0x0221u);
        push_u16_le(out_bcl, 0x0221u);
    }
    if (p.stencil_enable) {
        // STENCIL_CFG (opcode 80)
        push_u8(out_bcl, 80u);
        push_u32_le(out_bcl, 0x0000FF01u);
        push_u8(out_bcl, 0u);
    }

    // GL_SHADER_STATE (opcode 64)
    push_u8(out_bcl, 64u);
    push_u32_le(out_bcl, p.shader_state_va);

    // Draw packet
    if (p.indexed) {
        // INDEXED_INSTANCED_PRIMS (opcode 34)
        push_u8(out_bcl, 34u);
        push_u8(out_bcl, as<u8>((p.prim_mode & 0x0Fu) | (p.index_type << 4)));
        push_u32_le(out_bcl, p.vertex_count);
        push_u32_le(out_bcl, p.instance_count);
        push_u32_le(out_bcl, p.index_va);
    } else {
        // VERTEX_ARRAY_INSTANCED_PRIMS (opcode 33)
        push_u8(out_bcl, 33u);
        push_u8(out_bcl, as<u8>(p.prim_mode & 0x0Fu));
        push_u32_le(out_bcl, p.vertex_count);
        push_u32_le(out_bcl, p.instance_count);
        push_u32_le(out_bcl, 0u);
    }

    // FLUSH (opcode 5)
    push_u8(out_bcl, 5u);
}

void build_v3d_rcl(Array<u8>& out_rcl, const V3dCleDrawParams& p, u32 v3d_ver) noexcept {
    keel::discard(v3d_ver);
    // TILE_RENDERING_MODE_CFG_COMMON (opcode 121)
    push_u8(out_rcl, 121u);
    push_u16_le(out_rcl, as<u16>(p.width));
    push_u16_le(out_rcl, as<u16>(p.height));
    push_u8(out_rcl, 0x00u);

    // TILE_RENDERING_MODE_CFG_COLOR (opcode 122)
    push_u8(out_rcl, 122u);
    push_u32_le(out_rcl, p.rt_color_va);
    push_u8(out_rcl, p.rt_is_bgra ? 0x02u : 0x01u); // BGRA8 scanout vs RGBA8 FBO

    // TILE_RENDERING_MODE_CFG_CLEAR_COLORS_PART1 (opcode 124)
    push_u8(out_rcl, 124u);
    push_u32_le(out_rcl, p.clear_color_rgba);
    push_u32_le(out_rcl, p.clear_color_rgba);

    // SUPERTILE_COORDS (opcode 115) for full frame coverage
    const u32 tiles_x = (p.width + 63u) / 64u;
    const u32 tiles_y = (p.height + 63u) / 64u;
    push_u8(out_rcl, 115u);
    push_u8(out_rcl, as<u8>(tiles_x & 0xFFu));
    push_u8(out_rcl, as<u8>(tiles_y & 0xFFu));

    // END_OF_RENDERING (opcode 13)
    push_u8(out_rcl, 13u);
}

// ============================================================================
// V3D Device
// ============================================================================

Error V3dDevice::init_mmio(PageBitmapAllocator& pages,
                           GpuMmioIo& hub_mmio,
                           GpuMmioIo& core_mmio,
                           u32 v3d_ver) noexcept {
    shutdown();
    m_hub = &hub_mmio;
    m_core = &core_mmio;
    m_v3d_ver = v3d_ver;
    const usize avail = pages.free_pages();
    const usize pt_pages = (avail >= 512u) ? 64u : ((avail >= 128u) ? 16u : 8u);
    const Error me = m_mmu.init(pages, hub_mmio, pt_pages);
    if (me.is_err()) {
        shutdown();
        return me;
    }
    m_bfc = m_core->read32(kV3dCleBfc);
    m_rfc = m_core->read32(kV3dCleRfc);
    m_initialized = true;
    return Error::ok();
}

Error V3dDevice::init_fdt(PageBitmapAllocator& pages, const FdtSummary& fdt) noexcept {
#if defined(KEEL_FREESTANDING)
    shutdown();
    if (fdt.bcm_v3d_hub_base == 0u || fdt.bcm_v3d_core_base == 0u) {
        return Error{ErrorCode::NotFound, 0};
    }
    constexpr usize kV3dRegSize = 0x4000u;
    auto hr = mmu_map_mmio(fdt.bcm_v3d_hub_base, kV3dRegSize);
    if (hr.is_err()) return hr.error();
    m_mapped_hub = static_cast<u8*>(hr.value());
    m_mapped_hub_bytes = kV3dRegSize;
    m_live_hub = LiveMmioIo(m_mapped_hub, m_mapped_hub_bytes);

    auto cr = mmu_map_mmio(fdt.bcm_v3d_core_base, kV3dRegSize);
    if (cr.is_err()) {
        shutdown();
        return cr.error();
    }
    m_mapped_core = static_cast<u8*>(cr.value());
    m_mapped_core_bytes = kV3dRegSize;
    m_live_core = LiveMmioIo(m_mapped_core, m_mapped_core_bytes);

    const Error e = init_mmio(pages, m_live_hub, m_live_core, fdt.bcm_is_2712 ? 71u : 42u);
    if (e.is_err()) shutdown();
    return e;
#else
    keel::discard(pages);
    keel::discard(fdt);
    return Error{ErrorCode::NotSupported, 0};
#endif
}

void V3dDevice::shutdown() noexcept {
    m_mmu.shutdown();
#if defined(KEEL_FREESTANDING)
    if (m_mapped_core && m_mapped_core_bytes > 0u) mmu_unmap_mmio(m_mapped_core, m_mapped_core_bytes);
    if (m_mapped_hub && m_mapped_hub_bytes > 0u) mmu_unmap_mmio(m_mapped_hub, m_mapped_hub_bytes);
#endif
    m_mapped_core = nullptr;
    m_mapped_core_bytes = 0u;
    m_mapped_hub = nullptr;
    m_mapped_hub_bytes = 0u;
    m_live_core = {};
    m_live_hub = {};
    m_hub = nullptr;
    m_core = nullptr;
    m_bfc = 0u;
    m_rfc = 0u;
    m_initialized = false;
}

Error V3dDevice::submit_cl(u32 bcl_va, u32 bcl_size, u32 rcl_va, u32 rcl_size) noexcept {
    if (!m_initialized || !m_core || bcl_size == 0u || rcl_size == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u32 start_bfc = m_core->read32(kV3dCleBfc);
    m_core->write32(kV3dCleCt0ca, bcl_va);
    m_core->write32(kV3dCleCt0ea, bcl_va + bcl_size);
    for (u32 spin = 0u; spin < 256u; ++spin) {
        if (m_core->read32(kV3dCleBfc) != start_bfc) break;
        m_core->udelay(2u);
    }
    const u32 start_rfc = m_core->read32(kV3dCleRfc);
    m_core->write32(kV3dCleCt1ca, rcl_va);
    m_core->write32(kV3dCleCt1ea, rcl_va + rcl_size);
    for (u32 spin = 0u; spin < 256u; ++spin) {
        if (m_core->read32(kV3dCleRfc) != start_rfc) break;
        m_core->udelay(2u);
    }
    ++m_bfc;
    ++m_rfc;
    return Error::ok();
}

} // namespace keel::bare
