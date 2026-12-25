#include "keel/bare/rpi_gpu.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr usize kScalerDisplist0 = 0x20u;
constexpr usize kScalerDlistMemBaseHvs4 = 0x2000u; // BCM2711 HVS4 dlist SRAM
constexpr usize kScalerDlistMemBaseHvs5 = 0x4000u; // BCM2712 HVS5 dlist SRAM
constexpr usize kDlistSlotWords = 32u;             // 2 slots for atomic swap

constexpr usize kPvIntStat = 0x28u;
constexpr u32 kPvVblankBit = 1u << 4;

// HVS CTL0 word bits (BCM2711 / BCM2712)
constexpr u32 kHvsCtlValid = 1u << 30;
constexpr u32 kHvsCtlUnity = 1u << 4;
constexpr u32 kHvsFmtRgba8888 = 0x07u; // XRGB/ARGB 8888
constexpr u32 kHvsCtlWords7 = 7u << 24;
constexpr u32 kHvsCtlWords8 = 8u << 24;
constexpr u32 kBcm2711BusAlias = 0xC0000000u; // uncached VideoCore bus alias

[[nodiscard]] inline usize dlist_mem_base(bool is_2712) noexcept {
    return is_2712 ? kScalerDlistMemBaseHvs5 : kScalerDlistMemBaseHvs4;
}

} // namespace

u32 RpiHvsDisplayDevice::dlist_word_at(usize word_idx) const noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_hvs) return 0u;
    return m_hvs->read32(dlist_mem_base(m_is_2712) + word_idx * sizeof(u32));
}

void RpiHvsDisplayDevice::rebuild_and_commit_dlist(u32 buf_idx, bool cursor_vis, u32 cx, u32 cy) noexcept {
    if (!m_hvs || buf_idx >= m_scanout_count) return;
    // Alternate between two dlist SRAM slots so the live scanout is never torn.
    const u32 slot = m_dlist_slot ^ 1u;
    const u32 head = slot * as<u32>(kDlistSlotWords);
    const usize base = dlist_mem_base(m_is_2712);
    usize w = as<usize>(head);

    auto emit = [&](u32 val) noexcept {
        m_hvs->write32(base + w * sizeof(u32), val);
        ++w;
    };

    auto emit_plane = [&](u64 pa, u32 x, u32 y, u32 pw, u32 ph, u32 pitch) noexcept {
        if (m_is_2712) {
            // HVS5 (BCM2712) 8-word Unity plane descriptor
            emit(kHvsCtlValid | kHvsCtlUnity | kHvsCtlWords8 | kHvsFmtRgba8888);
            emit(((y & 0x3FFFu) << 16u) | (x & 0x3FFFu));    // POS0
            emit(0xFFu << 4u);                               // CTRL2 (opaque/alpha)
            emit(((ph & 0x3FFFu) << 16u) | (pw & 0x3FFFu));  // POS2
            emit(as<u32>(pa & 0xFFFFFFFFULL));               // PTR0_LO
            emit(as<u32>((pa >> 32) & 0xFFULL) | (1u << 31));// PTR0_HI + valid
            emit(0u);                                        // PTR_CTX0
            emit(pitch);                                     // PITCH0
        } else {
            // HVS4 (BCM2711) 7-word Unity plane descriptor with bus alias
            emit(kHvsCtlValid | kHvsCtlUnity | kHvsCtlWords7 | kHvsFmtRgba8888);
            emit((x & 0xFFFu) | ((y & 0xFFFu) << 12u) | (0xFFu << 24u)); // POS0
            emit(((ph & 0xFFFFu) << 16u) | (pw & 0xFFFFu));              // POS2
            emit(0u);                                                    // POS3
            emit(kBcm2711BusAlias | as<u32>(pa & 0x3FFFFFFFULL));        // PTR0
            emit(0u);                                                    // PTR_CTX
            emit(pitch);                                                 // PITCH0
        }
    };

    emit_plane(m_scanout_dma[buf_idx].phys(), 0u, 0u, m_fb.width, m_fb.height, m_fb.pitch_bytes);

    if (cursor_vis && m_cursor_uploaded && m_cursor_dma.is_valid()) {
        const u32 sx = (cx > m_cursor_hot_x) ? (cx - m_cursor_hot_x) : 0u;
        const u32 sy = (cy > m_cursor_hot_y) ? (cy - m_cursor_hot_y) : 0u;
        emit_plane(m_cursor_dma.phys(), sx, sy, kCursorSize, kCursorSize, kCursorSize * 4u);
    }

    emit(kDlistEndMarker);

    // Atomic head pointer update on SCALER_DISPLISTx
    m_hvs->write32(kScalerDisplist0 + as<usize>(m_channel) * sizeof(u32), head);
    m_dlist_slot = slot;
    m_last_dlist_head = head;
}

Error RpiHvsDisplayDevice::init_mmio(PageBitmapAllocator& pages,
                                     GpuMmioIo& hvs_mmio,
                                     GpuMmioIo* pv_mmio,
                                     u32 width,
                                     u32 height,
                                     bool is_bcm2712,
                                     u32 scanout_buffers) noexcept {
    shutdown();
    if (width == 0u || height == 0u) return Error{ErrorCode::InvalidArgument, 0};

    m_hvs = &hvs_mmio;
    m_pv = pv_mmio;
    m_is_2712 = is_bcm2712;
    m_channel = 0u;

#if defined(KEEL_FREESTANDING)
    const u64 max_pa = is_bcm2712 ? 0xFFFFFFFFFFULL : 0x3FFFFFFFULL;
#else
    const u64 max_pa = 0u;
#endif

    const u32 pitch = width * 4u;
    const usize buf_bytes = as<usize>(pitch) * as<usize>(height);
    const usize buf_pages = (buf_bytes + kPageSize - 1u) / kPageSize;
    const u32 req = (scanout_buffers < 2u) ? 2u : ((scanout_buffers > kMaxScanouts) ? kMaxScanouts : scanout_buffers);

    m_scanout_count = 0u;
    for (u32 i = 0u; i < req; ++i) {
        auto d = DmaBuffer::alloc(pages, buf_pages, 1u, max_pa);
        if (d.is_err()) break;
        m_scanout_dma[m_scanout_count++] = keel::move(d.value());
    }
    if (m_scanout_count == 0u) {
        shutdown();
        return Error{ErrorCode::OutOfRange, 0};
    }

    constexpr usize kCursorBytes = as<usize>(kCursorSize) * as<usize>(kCursorSize) * 4u;
    auto cd = DmaBuffer::alloc(pages, kCursorBytes / kPageSize, 1u, max_pa);
    if (cd.is_ok()) {
        m_cursor_dma = keel::move(cd.value());
    }

    m_fb = FramebufferInfo{};
    m_fb.phys_base = m_scanout_dma[0].phys();
    m_fb.width = width;
    m_fb.height = height;
    m_fb.pitch_bytes = pitch;
    m_fb.format = PixelFormat::Bgra8888;
    m_active_buf = 0u;
    m_dlist_slot = 0u;
    rebuild_and_commit_dlist(0u, false, 0u, 0u);
    m_initialized = true;
    return Error::ok();
}

Error RpiHvsDisplayDevice::init_fdt(PageBitmapAllocator& pages,
                                    const FdtSummary& fdt,
                                    u32 width,
                                    u32 height) noexcept {
#if defined(KEEL_FREESTANDING)
    shutdown();
    if (fdt.bcm_hvs_base == 0u) return Error{ErrorCode::NotFound, 0};
    const usize hvs_sz = as<usize>((fdt.bcm_hvs_size >= 0x4000u) ? fdt.bcm_hvs_size : 0x4000u);
    auto hvs_r = mmu_map_mmio(fdt.bcm_hvs_base, hvs_sz);
    if (hvs_r.is_err()) return hvs_r.error();
    m_mapped_hvs = static_cast<u8*>(hvs_r.value());
    m_mapped_hvs_bytes = hvs_sz;
    m_live_hvs = LiveMmioIo(m_mapped_hvs, m_mapped_hvs_bytes);

    GpuMmioIo* pv_ptr = nullptr;
    if (fdt.bcm_pv_count > 0u && fdt.bcm_pv_bases[0] != 0u) {
        auto pv_r = mmu_map_mmio(fdt.bcm_pv_bases[0], kPageSize);
        if (pv_r.is_ok()) {
            m_mapped_pv = static_cast<u8*>(pv_r.value());
            m_mapped_pv_bytes = kPageSize;
            m_live_pv = LiveMmioIo(m_mapped_pv, m_mapped_pv_bytes);
            pv_ptr = &m_live_pv;
        }
    }
    const Error e = init_mmio(pages, m_live_hvs, pv_ptr, width, height, fdt.bcm_is_2712, 2u);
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

void RpiHvsDisplayDevice::shutdown() noexcept {
    m_cursor_dma.reset();
    m_cursor_uploaded = false;
    m_cursor_visible = false;
    for (u32 i = 0u; i < kMaxScanouts; ++i) {
        m_scanout_dma[i].reset();
    }
    m_scanout_count = 0u;
    m_active_buf = 0u;
#if defined(KEEL_FREESTANDING)
    if (m_mapped_pv && m_mapped_pv_bytes > 0u) mmu_unmap_mmio(m_mapped_pv, m_mapped_pv_bytes);
    if (m_mapped_hvs && m_mapped_hvs_bytes > 0u) mmu_unmap_mmio(m_mapped_hvs, m_mapped_hvs_bytes);
#endif
    m_mapped_pv = nullptr;
    m_mapped_pv_bytes = 0u;
    m_mapped_hvs = nullptr;
    m_mapped_hvs_bytes = 0u;
    m_live_pv = {};
    m_live_hvs = {};
    m_pv = nullptr;
    m_hvs = nullptr;
    m_fb = {};
    m_last_dlist_head = 0u;
    m_initialized = false;
}

Error RpiHvsDisplayDevice::wait_vblank() noexcept {
    if (!m_initialized) return Error{ErrorCode::InvalidArgument, 0};
    if (!m_pv) return Error::ok();
    for (u32 spin = 0u; spin < 2000u; ++spin) {
        if ((m_pv->read32(kPvIntStat) & kPvVblankBit) != 0u) {
            m_pv->write32(kPvIntStat, kPvVblankBit); // W1C
            return Error::ok();
        }
        m_pv->udelay(25u);
    }
    return Error::ok();
}

Error RpiHvsDisplayDevice::flip_scanout(u32 buffer_index, bool wait_vsync) noexcept {
    if (!m_initialized || buffer_index >= m_scanout_count) return Error{ErrorCode::InvalidArgument, 0};
    if (wait_vsync) {
        keel::discard(wait_vblank());
    }
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || buffer_index >= m_scanout_count) return Error{ErrorCode::InvalidArgument, 0};
    rebuild_and_commit_dlist(buffer_index, m_cursor_visible, m_cursor_x, m_cursor_y);
    m_active_buf = buffer_index;
    m_fb.phys_base = m_scanout_dma[m_active_buf].phys();
    return Error::ok();
}

Error RpiHvsDisplayDevice::flip_next_buffer(bool wait_vsync) noexcept {
    return flip_scanout(back_scanout_index(), wait_vsync);
}

Error RpiHvsDisplayDevice::present_flip(u64 fb_phys, u32) noexcept {
    if (!m_initialized) return Error{ErrorCode::InvalidArgument, 0};
    for (u32 i = 0u; i < m_scanout_count; ++i) {
        if (m_scanout_dma[i].phys() == fb_phys) {
            return flip_scanout(i, true);
        }
    }
    return flip_next_buffer(true);
}

void RpiHvsDisplayDevice::display_flush_rect(u32 x, u32 y, u32 w, u32 h) noexcept {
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

void RpiHvsDisplayDevice::display_flush_full() noexcept {
    if (m_initialized && m_scanout_count >= 2u) {
        keel::discard(flip_next_buffer(true));
    }
}

void RpiHvsDisplayDevice::display_set_cursor_image(const u32* bgra64x64,
                                                   u32 hot_x,
                                                   u32 hot_y,
                                                   u32 x,
                                                   u32 y,
                                                   bool visible) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || !m_cursor_dma.is_valid()) return;
    if (bgra64x64) {
        mem_copy(m_cursor_dma.virt(), bgra64x64, as<usize>(kCursorSize) * as<usize>(kCursorSize) * 4u);
        m_cursor_uploaded = true;
    }
    m_cursor_hot_x = (hot_x < kCursorSize) ? hot_x : 0u;
    m_cursor_hot_y = (hot_y < kCursorSize) ? hot_y : 0u;
    m_cursor_x = x;
    m_cursor_y = y;
    m_cursor_visible = visible;
    rebuild_and_commit_dlist(m_active_buf, m_cursor_visible, m_cursor_x, m_cursor_y);
}

void RpiHvsDisplayDevice::display_move_cursor(u32 x, u32 y, bool visible) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || !m_cursor_dma.is_valid()) return;
    m_cursor_x = x;
    m_cursor_y = y;
    m_cursor_visible = visible;
    rebuild_and_commit_dlist(m_active_buf, m_cursor_visible, m_cursor_x, m_cursor_y);
}

} // namespace keel::bare
