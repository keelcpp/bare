#include "keel/bare/rockchip_mali_gpu.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr u32 kMaxVps = 4u;
constexpr usize kVop2RegCfgDone = 0x0000u;
constexpr usize kVop2OvlCtrl = 0x0600u;
constexpr usize kVop2OvlLayerSel = 0x0604u;
constexpr usize kVop2OvlPortSel = 0x0608u;

constexpr usize kVop2VpBase = 0x0C00u;
constexpr usize kVop2VpStride = 0x0100u;
constexpr usize kVop2VpDspCtrl = 0x0000u;
constexpr usize kVop2VpIntStatus = 0x0040u;
constexpr usize kVop2VpPostHactInfo = 0x0058u;
constexpr usize kVop2VpPostVactInfo = 0x005Cu;
constexpr u32 kVop2FsIntrBit = 1u << 0;

// Authentic RK356x / RK3588 ESMART0 (primary) & ESMART1 (cursor) register blocks
constexpr usize kEsmart0Base = 0x1800u;
constexpr usize kEsmart1Base = 0x1A00u;
constexpr usize kEsmartRegion0Ctrl = 0x0010u; // bit0=EN, bits[5:1]=0 (ARGB8888)
constexpr usize kEsmartRegion0Vir = 0x0018u;  // stride in dwords
constexpr usize kEsmartRegion0YrgbMst = 0x0020u;
constexpr usize kEsmartRegion0ActInfo = 0x0030u;
constexpr usize kEsmartRegion0DspInfo = 0x0034u;
constexpr usize kEsmartRegion0DspSt = 0x0038u;

constexpr u32 kEsmartCtrlArgb8888En = 1u | (0u << 1);
constexpr u32 kEsmartLayerId0 = 2u; // Esmart0 layer ID in OVL_LAYER_SEL
constexpr u32 kEsmartLayerId1 = 3u; // Esmart1 layer ID in OVL_LAYER_SEL

constexpr usize kPmuPwrGateSftcon = 0x00A0u;
constexpr usize kCruGateCon0 = 0x0300u;

[[nodiscard]] inline u32 vop2_cfg_done_mask(u32 vp) noexcept {
    return (1u << vp) | (1u << (vp + 16u)) | (1u << 15) | (1u << 31);
}

} // namespace

Error RkVop2DisplayDevice::init_mmio(PageBitmapAllocator& pages,
                                     GpuMmioIo& vop2_mmio,
                                     GpuMmioIo* pmu_mmio,
                                     GpuMmioIo* cru_mmio,
                                     bool is_rk3588,
                                     u32 width,
                                     u32 height,
                                     u32 scanout_buffers) noexcept {
    shutdown();
    m_vop2 = &vop2_mmio;
    m_pmu = pmu_mmio;
    m_cru = cru_mmio;
    m_is_3588 = is_rk3588;

    // Optional PMU power-up and CRU clock ungate
    if (m_pmu) {
        m_pmu->write32(kPmuPwrGateSftcon, 0xFFFF0000u);
    }
    if (m_cru) {
        m_cru->write32(kCruGateCon0, 0xFFFF0000u);
    }

    // Discover active Video Port (VP0..VP3) left enabled by U-Boot / UEFI
    u32 found_vp = 0u;
    u32 probed_w = 0u;
    u32 probed_h = 0u;
    for (u32 vp = 0u; vp < kMaxVps; ++vp) {
        const usize vpb = kVop2VpBase + as<usize>(vp) * kVop2VpStride;
        const u32 ctl = m_vop2->read32(vpb + kVop2VpDspCtrl);
        if ((ctl & 1u) != 0u) {
            found_vp = vp;
            const u32 hact = m_vop2->read32(vpb + kVop2VpPostHactInfo);
            const u32 vact = m_vop2->read32(vpb + kVop2VpPostVactInfo);
            const u32 hw = (hact & 0x1FFFu);
            const u32 hh = (vact & 0x1FFFu);
            if (hw >= 64u && hh >= 64u) {
                probed_w = hw;
                probed_h = hh;
            }
            break;
        }
    }
    m_vp = found_vp;

    const u32 w = (width > 0u) ? width : ((probed_w > 0u) ? probed_w : 1280u);
    const u32 h = (height > 0u) ? height : ((probed_h > 0u) ? probed_h : 800u);
    const u32 pitch = w * 4u;
    const usize buf_bytes = as<usize>(pitch) * as<usize>(h);
    const usize buf_pages = (buf_bytes + kPageSize - 1u) / kPageSize;
    const u32 req = (scanout_buffers < 2u) ? 2u : ((scanout_buffers > kMaxScanouts) ? kMaxScanouts : scanout_buffers);

#if defined(KEEL_FREESTANDING)
    constexpr u64 kVop2MaxPa = 0xFFFFFFFFULL;
#else
    constexpr u64 kVop2MaxPa = 0u;
#endif

    m_scanout_count = 0u;
    for (u32 i = 0u; i < req; ++i) {
        auto d = DmaBuffer::alloc(pages, buf_pages, 1u, kVop2MaxPa);
        if (d.is_err()) break;
        m_scanout_dma[m_scanout_count++] = keel::move(d.value());
    }
    if (m_scanout_count == 0u) {
        shutdown();
        return Error{ErrorCode::OutOfRange, 0};
    }

    constexpr usize kCursorBytes = as<usize>(kCursorSize) * as<usize>(kCursorSize) * 4u;
    auto cd = DmaBuffer::alloc(pages, kCursorBytes / kPageSize, 1u, kVop2MaxPa);
    if (cd.is_ok()) {
        m_cursor_dma = keel::move(cd.value());
    }

    m_fb = FramebufferInfo{};
    m_fb.phys_base = m_scanout_dma[0].phys();
    m_fb.width = w;
    m_fb.height = h;
    m_fb.pitch_bytes = pitch;
    m_fb.format = PixelFormat::Bgra8888;
    m_active_buf = 0u;

    // Configure overlay routing: Esmart0 (bottom primary) + Esmart1 (top cursor) -> m_vp
    m_vop2->write32(kVop2OvlCtrl, 0u);
    m_vop2->write32(kVop2OvlLayerSel, kEsmartLayerId0 | (kEsmartLayerId1 << 4u));
    m_vop2->write32(kVop2OvlPortSel, (m_vp << 16u) | (m_vp << 18u));

    // Bind Esmart0 primary layer (ARGB8888) & commit via REG_CFG_DONE
    const u32 wh = ((h - 1u) << 16u) | (w - 1u);
    m_vop2->write32(kEsmart0Base + kEsmartRegion0Ctrl, kEsmartCtrlArgb8888En);
    m_vop2->write32(kEsmart0Base + kEsmartRegion0Vir, pitch / 4u);
    m_vop2->write32(kEsmart0Base + kEsmartRegion0ActInfo, wh);
    m_vop2->write32(kEsmart0Base + kEsmartRegion0DspInfo, wh);
    m_vop2->write32(kEsmart0Base + kEsmartRegion0DspSt, 0u);
    m_vop2->write32(kEsmart0Base + kEsmartRegion0YrgbMst, as<u32>(m_scanout_dma[0].phys() & 0xFFFFFFFFULL));
    m_vop2->write32(kVop2RegCfgDone, vop2_cfg_done_mask(m_vp));
    ++m_cfg_done_commits;

    m_initialized = true;
    return Error::ok();
}

Error RkVop2DisplayDevice::init_fdt(PageBitmapAllocator& pages,
                                    const FdtSummary& fdt,
                                    u32 width,
                                    u32 height) noexcept {
#if defined(KEEL_FREESTANDING)
    shutdown();
    if (fdt.rk_vop2_base == 0u) return Error{ErrorCode::NotFound, 0};
    const usize sz = as<usize>((fdt.rk_vop2_size >= 0x4000u) ? fdt.rk_vop2_size : 0x4000u);
    auto vr = mmu_map_mmio(fdt.rk_vop2_base, sz);
    if (vr.is_err()) return vr.error();
    m_mapped_vop2 = static_cast<u8*>(vr.value());
    m_mapped_vop2_bytes = sz;
    m_live_vop2 = LiveMmioIo(m_mapped_vop2, m_mapped_vop2_bytes);

    void* pmu_ptr = nullptr;
    void* cru_ptr = nullptr;
    LiveMmioIo pmu_io{};
    LiveMmioIo cru_io{};
    if (fdt.rk_pmu_base != 0u) {
        auto pr = mmu_map_mmio(fdt.rk_pmu_base, kPageSize);
        if (pr.is_ok()) {
            pmu_ptr = pr.value();
            pmu_io = LiveMmioIo(static_cast<u8*>(pmu_ptr), kPageSize);
        }
    }
    if (fdt.rk_cru_base != 0u) {
        auto cr = mmu_map_mmio(fdt.rk_cru_base, kPageSize);
        if (cr.is_ok()) {
            cru_ptr = cr.value();
            cru_io = LiveMmioIo(static_cast<u8*>(cru_ptr), kPageSize);
        }
    }
    const Error e = init_mmio(pages, m_live_vop2,
                              pmu_ptr ? &pmu_io : nullptr,
                              cru_ptr ? &cru_io : nullptr,
                              fdt.rk_is_3588, width, height, 2u);
    if (cru_ptr) mmu_unmap_mmio(cru_ptr, kPageSize);
    if (pmu_ptr) mmu_unmap_mmio(pmu_ptr, kPageSize);
    if (e.is_err()) shutdown();
    return e;
#else
    keel::discard(pages);
    keel::discard(fdt);
    keel::discard(width);
    keel::discard(height);
    return Error{ErrorCode::NotSupported, 0};
#endif
}

void RkVop2DisplayDevice::shutdown() noexcept {
    if (m_vop2 && m_cursor_uploaded) {
        m_vop2->write32(kEsmart1Base + kEsmartRegion0Ctrl, 0u);
    }
    m_cursor_dma.reset();
    m_cursor_uploaded = false;
    for (u32 i = 0u; i < kMaxScanouts; ++i) {
        m_scanout_dma[i].reset();
    }
    m_scanout_count = 0u;
    m_active_buf = 0u;
#if defined(KEEL_FREESTANDING)
    if (m_mapped_vop2 && m_mapped_vop2_bytes > 0u) {
        mmu_unmap_mmio(m_mapped_vop2, m_mapped_vop2_bytes);
    }
#endif
    m_mapped_vop2 = nullptr;
    m_mapped_vop2_bytes = 0u;
    m_live_vop2 = {};
    m_vop2 = nullptr;
    m_pmu = nullptr;
    m_cru = nullptr;
    m_fb = {};
    m_cfg_done_commits = 0u;
    m_initialized = false;
}

Error RkVop2DisplayDevice::wait_vblank() noexcept {
    if (!m_initialized || !m_vop2) return Error{ErrorCode::InvalidArgument, 0};
    const usize st_reg = kVop2VpBase + as<usize>(m_vp) * kVop2VpStride + kVop2VpIntStatus;
    for (u32 spin = 0u; spin < 2000u; ++spin) {
        if ((m_vop2->read32(st_reg) & kVop2FsIntrBit) != 0u) {
            m_vop2->write32(st_reg, kVop2FsIntrBit); // W1C
            return Error::ok();
        }
        m_vop2->udelay(25u);
    }
    return Error::ok();
}

Error RkVop2DisplayDevice::flip_scanout(u32 buffer_index, bool wait_vsync) noexcept {
    {
        LockGuard<Mutex> lk(m_display_mu);
        if (!m_initialized || !m_vop2 || buffer_index >= m_scanout_count) return Error{ErrorCode::InvalidArgument, 0};
        const u64 pa = m_scanout_dma[buffer_index].phys();
        m_vop2->write32(kEsmart0Base + kEsmartRegion0YrgbMst, as<u32>(pa & 0xFFFFFFFFULL));
        m_vop2->write32(kVop2RegCfgDone, vop2_cfg_done_mask(m_vp));
        ++m_cfg_done_commits;
        m_active_buf = buffer_index;
        m_fb.phys_base = pa;
    }
    if (wait_vsync) {
        keel::discard(wait_vblank());
    }
    return Error::ok();
}

Error RkVop2DisplayDevice::flip_next_buffer(bool wait_vsync) noexcept {
    return flip_scanout(back_scanout_index(), wait_vsync);
}

Error RkVop2DisplayDevice::present_flip(u64 fb_phys, u32) noexcept {
    if (!m_initialized || !m_vop2) return Error{ErrorCode::InvalidArgument, 0};
    for (u32 i = 0u; i < m_scanout_count; ++i) {
        if (m_scanout_dma[i].phys() == fb_phys) {
            return flip_scanout(i, true);
        }
    }
    return flip_next_buffer(true);
}

void RkVop2DisplayDevice::display_flush_rect(u32 x, u32 y, u32 w, u32 h) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || m_scanout_count == 0u || w == 0u || h == 0u) return;
    if (m_scanout_count >= 2u) {
        const u32 back = back_scanout_index();
        if (back != m_active_buf) {
            const auto& src = m_scanout_dma[back];
            copy_dirty_rect_bgra32(m_scanout_dma[m_active_buf].bytes(),
                                   ByteRef(src.virt(), src.size_bytes()),
                                   m_fb.width, m_fb.height, m_fb.pitch_bytes,
                                   x, y, w, h);
        }
    }
}

void RkVop2DisplayDevice::display_flush_full() noexcept {
    if (m_initialized && m_scanout_count >= 2u) {
        keel::discard(flip_scanout(back_scanout_index(), true));
    }
}

void RkVop2DisplayDevice::display_set_cursor_image(const u32* bgra64x64,
                                                   u32 hot_x,
                                                   u32 hot_y,
                                                   u32 x,
                                                   u32 y,
                                                   bool visible) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || !m_vop2 || !m_cursor_dma.is_valid()) return;
    if (bgra64x64) {
        mem_copy(m_cursor_dma.virt(), bgra64x64, as<usize>(kCursorSize) * as<usize>(kCursorSize) * 4u);
        m_cursor_uploaded = true;
    }
    m_cursor_hot_x = (hot_x < kCursorSize) ? hot_x : 0u;
    m_cursor_hot_y = (hot_y < kCursorSize) ? hot_y : 0u;
    const u32 sx = (x > m_cursor_hot_x) ? (x - m_cursor_hot_x) : 0u;
    const u32 sy = (y > m_cursor_hot_y) ? (y - m_cursor_hot_y) : 0u;
    const u32 wh = ((kCursorSize - 1u) << 16u) | (kCursorSize - 1u);
    m_vop2->write32(kEsmart1Base + kEsmartRegion0Vir, kCursorSize);
    m_vop2->write32(kEsmart1Base + kEsmartRegion0ActInfo, wh);
    m_vop2->write32(kEsmart1Base + kEsmartRegion0DspInfo, wh);
    m_vop2->write32(kEsmart1Base + kEsmartRegion0DspSt, ((sy & 0xFFFFu) << 16u) | (sx & 0xFFFFu));
    m_vop2->write32(kEsmart1Base + kEsmartRegion0YrgbMst, as<u32>(m_cursor_dma.phys() & 0xFFFFFFFFULL));
    m_vop2->write32(kEsmart1Base + kEsmartRegion0Ctrl, (visible && m_cursor_uploaded) ? kEsmartCtrlArgb8888En : 0u);
    m_vop2->write32(kVop2RegCfgDone, vop2_cfg_done_mask(m_vp));
    ++m_cfg_done_commits;
}

void RkVop2DisplayDevice::display_move_cursor(u32 x, u32 y, bool visible) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || !m_vop2 || !m_cursor_dma.is_valid()) return;
    const u32 sx = (x > m_cursor_hot_x) ? (x - m_cursor_hot_x) : 0u;
    const u32 sy = (y > m_cursor_hot_y) ? (y - m_cursor_hot_y) : 0u;
    m_vop2->write32(kEsmart1Base + kEsmartRegion0DspSt, ((sy & 0xFFFFu) << 16u) | (sx & 0xFFFFu));
    m_vop2->write32(kEsmart1Base + kEsmartRegion0Ctrl, (visible && m_cursor_uploaded) ? kEsmartCtrlArgb8888En : 0u);
    m_vop2->write32(kVop2RegCfgDone, vop2_cfg_done_mask(m_vp));
    ++m_cfg_done_commits;
}

} // namespace keel::bare
