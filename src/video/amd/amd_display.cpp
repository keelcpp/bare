#include "keel/bare/amd_display.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr u32 kMaxPipes = 4u;

// VRAM size register (MiB) for IP_DISCOVERY TMR discovery at top of VRAM
constexpr usize kMmRccConfigMemsize = 0x378Cu;
constexpr usize kDefaultDcnBaseBytes = 0xD300u;

// Authentic DCN 1.0-3.5 relative offsets (HUBP base = m_dcn_base + pipe * 0x0580,
// OTG base = m_dcn_base + 0x1B00 + pipe * 0x0400).
constexpr usize kDcnHubpStride = 0x0580u;
constexpr usize kDcnOtgBaseRel = 0x1B00u;
constexpr usize kDcnOtgStride = 0x0400u;

constexpr usize kDcnSurfConfig = 0x0000u;
constexpr usize kDcnAddrConfig = 0x0004u;
constexpr usize kDcnTilingConfig = 0x0008u; // 0 = SW_LINEAR
constexpr usize kDcnSurfPitch = 0x000Cu;
constexpr usize kDcnPriViewportDim = 0x0014u;
constexpr usize kDcnSurfAddrLo = 0x001Cu;
constexpr usize kDcnSurfAddrHi = 0x0020u;
constexpr usize kDcnHubpCntl = 0x004Cu; // bit 0 = HUBP_BLANK_EN (0 = active)

constexpr usize kDcnCurAddrLo = 0x00E0u;
constexpr usize kDcnCurAddrHi = 0x00E4u;
constexpr usize kDcnCurSize = 0x00E8u;
constexpr usize kDcnCurControl = 0x00ECu;
constexpr usize kDcnCurPos = 0x00F0u;
constexpr usize kDcnCurHotSpot = 0x00F4u;

constexpr usize kDcnOtgControl = 0x0000u;
constexpr usize kDcnOtgLock = 0x0030u;
constexpr usize kDcnOtgVblankStatus = 0x0094u;
constexpr usize kDcnOtgFrameCount = 0x00A4u;

// Authentic DCE 11/12 (Polaris / Vega) MMIO byte offsets (pipe stride 0x0C00).
constexpr usize kDcePipeStride = 0x0C00u;
constexpr usize kDceGrphEnable = 0x6800u;
constexpr usize kDceGrphControl = 0x6804u; // 0x02 = 32bpp ARGB8888 linear
constexpr usize kDceGrphSurfLo = 0x6810u;
constexpr usize kDceGrphSurfHi = 0x681Cu;
constexpr usize kDceGrphPitch = 0x6820u;
constexpr usize kDceGrphXEnd = 0x6834u;
constexpr usize kDceGrphYEnd = 0x6838u;
constexpr usize kDceGrphUpdateLock = 0x6844u; // bit 16 = GRPH_UPDATE_LOCK
constexpr usize kDceCurControl = 0x6998u;
constexpr usize kDceCurAddrLo = 0x699Cu;
constexpr usize kDceCurSize = 0x69A0u;
constexpr usize kDceCurPos = 0x69A8u;
constexpr usize kDceCurAddrHi = 0x69ACu;
constexpr usize kDceCurHotSpot = 0x69B0u;
constexpr usize kDceCrtcFrameCount = 0x6E58u;

[[nodiscard]] constexpr bool is_pow2_usize(usize v) noexcept {
    return v != 0u && (v & (v - 1u)) == 0u;
}

} // namespace

Error AmdDisplayDevice::init_mmio(PageBitmapAllocator& pages,
                                  GpuMmioIo& mmio,
                                  MutByteRef visible_vram,
                                  u64 vram_phys_base,
                                  u16 device_id,
                                  ByteRef ip_discovery_blob,
                                  u32 scanout_buffers) noexcept {
    shutdown();

    bool resolved = false;
    if (!ip_discovery_blob.empty()) {
        auto ip_r = parse_amd_ip_discovery(ip_discovery_blob);
        if (ip_r.is_ok()) {
            m_info = ip_r.value();
            resolved = true;
        }
    }
    if (!resolved) {
        auto cls = classify_amd_gpu_pci_id(0x1002u, device_id);
        if (!cls.has_value()) {
            return Error{ErrorCode::NotFound, 0};
        }
        m_info = cls.value();
    }

    m_mmio = &mmio;
    if (is_dcn()) {
        if (m_info.segment_count >= 3u && m_info.dce_base_dword_off[2] != 0u) {
            m_dcn_base = m_info.dce_base_dword_off[2] * 4u;
        } else if (m_info.dce_base_dword_off[0] != 0u) {
            m_dcn_base = m_info.dce_base_dword_off[0] * 4u;
        } else {
            m_dcn_base = as<u32>(kDefaultDcnBaseBytes);
        }
    } else {
        m_dcn_base = 0u;
    }

    // 1. Discover active UEFI GOP pipe/crtc and capture boot GPU MC address.
    u32 found_pipe = 0u;
    u32 width = 1280u;
    u32 height = 800u;
    u32 pitch_bytes = width * 4u;
    u64 boot_gpu_addr = 0u;
    bool pipe_found = false;

    if (is_dcn()) {
        for (u32 p = 0u; p < kMaxPipes; ++p) {
            const usize hb = as<usize>(m_dcn_base) + as<usize>(p) * kDcnHubpStride;
            const u32 cntl = mmio.read32(hb + kDcnHubpCntl);
            const u32 lo = mmio.read32(hb + kDcnSurfAddrLo);
            const u32 hi = mmio.read32(hb + kDcnSurfAddrHi);
            const u64 addr = as<u64>(lo) | (as<u64>(hi) << 32);
            const u32 dim = mmio.read32(hb + kDcnPriViewportDim);
            const u32 pw = dim & 0x3FFFu;
            const u32 ph = (dim >> 16) & 0x3FFFu;
            if ((cntl & 1u) != 0u) continue; // HUBP_BLANK_EN set
            if (addr == 0u && pw == 0u && ph == 0u) continue;
            if (pw >= 64u && ph >= 64u && pw <= 7680u && ph <= 4320u) {
                const u32 pt_raw = mmio.read32(hb + kDcnSurfPitch) & 0x3FFFu;
                const u32 pt_px = (pt_raw >= pw) ? pt_raw : pw;
                found_pipe = p;
                width = pw;
                height = ph;
                pitch_bytes = pt_px * 4u;
                boot_gpu_addr = addr;
                pipe_found = true;
                break;
            }
        }
    } else {
        for (u32 p = 0u; p < kMaxPipes; ++p) {
            const usize pb = as<usize>(p) * kDcePipeStride;
            if ((mmio.read32(pb + kDceGrphEnable) & 1u) == 0u) continue;
            const u32 pw = mmio.read32(pb + kDceGrphXEnd);
            const u32 ph = mmio.read32(pb + kDceGrphYEnd);
            const u32 pt_px = mmio.read32(pb + kDceGrphPitch);
            const u64 addr = as<u64>(mmio.read32(pb + kDceGrphSurfLo)) |
                             (as<u64>(mmio.read32(pb + kDceGrphSurfHi)) << 32);
            if (pw >= 64u && ph >= 64u && pw <= 7680u && ph <= 4320u) {
                found_pipe = p;
                width = pw;
                height = ph;
                pitch_bytes = (pt_px >= pw) ? (pt_px * 4u) : (pw * 4u);
                boot_gpu_addr = addr;
                pipe_found = true;
                break;
            }
        }
    }
    m_pipe = pipe_found ? found_pipe : 0u;

    // 2. Allocate 2-3 linear scanout buffers (prefer Visible VRAM BAR preserving GPU MC base).
    const u32 req_bufs = (scanout_buffers < 2u) ? 2u : ((scanout_buffers > kMaxScanouts) ? kMaxScanouts : scanout_buffers);
    const usize buf_bytes = as<usize>(pitch_bytes) * as<usize>(height);
    const usize buf_aligned = (buf_bytes + kPageSize - 1u) & ~(kPageSize - 1u);
    const usize buf_pages = buf_aligned / kPageSize;
    constexpr usize kCursorBytes = as<usize>(kCursorSize) * as<usize>(kCursorSize) * 4u;

    m_scanout_count = 0u;
    if (!visible_vram.empty() && visible_vram.size() >= buf_aligned * as<usize>(req_bufs) + kCursorBytes) {
        u64 mc_base = vram_phys_base;
        if (boot_gpu_addr != 0u && is_pow2_usize(visible_vram.size())) {
            mc_base = boot_gpu_addr & ~as<u64>(visible_vram.size() - 1u);
        }
        usize off = 0u;
        for (u32 i = 0u; i < req_bufs; ++i) {
            m_scanout_ref[i] = MutByteRef(visible_vram.data() + off, buf_bytes);
            m_scanout_phys[i] = vram_phys_base + as<u64>(off);
            m_scanout_gpu_addr[i] = mc_base + as<u64>(off);
            off += buf_aligned;
            ++m_scanout_count;
        }
        m_cursor_ref = MutByteRef(visible_vram.data() + off, kCursorBytes);
        m_cursor_phys = vram_phys_base + as<u64>(off);
        m_cursor_gpu_addr = mc_base + as<u64>(off);
    } else {
        for (u32 i = 0u; i < req_bufs; ++i) {
            auto d = DmaBuffer::alloc(pages, buf_pages, 1u);
            if (d.is_err()) break;
            m_scanout_dma[m_scanout_count] = keel::move(d.value());
            m_scanout_ref[m_scanout_count] = MutByteRef(m_scanout_dma[m_scanout_count].virt(), buf_bytes);
            m_scanout_phys[m_scanout_count] = m_scanout_dma[m_scanout_count].phys();
            m_scanout_gpu_addr[m_scanout_count] = m_scanout_dma[m_scanout_count].phys();
            ++m_scanout_count;
        }
        auto cd = DmaBuffer::alloc(pages, kCursorBytes / kPageSize, 1u);
        if (cd.is_ok()) {
            m_cursor_dma = keel::move(cd.value());
            m_cursor_ref = m_cursor_dma.bytes();
            m_cursor_phys = m_cursor_dma.phys();
            m_cursor_gpu_addr = m_cursor_dma.phys();
        }
    }

    if (m_scanout_count == 0u) {
        shutdown();
        return Error{ErrorCode::OutOfRange, 0};
    }

    m_fb = FramebufferInfo{};
    m_fb.phys_base = m_scanout_phys[0];
    m_fb.width = width;
    m_fb.height = height;
    m_fb.pitch_bytes = pitch_bytes;
    m_fb.format = PixelFormat::Bgra8888;
    m_active_buf = 0u;
    m_initialized = true;

    // Immediately commit linear buf[0] onto the active pipe.
    if (is_dcn()) {
        const usize hb = as<usize>(m_dcn_base) + as<usize>(m_pipe) * kDcnHubpStride;
        const usize ob = as<usize>(m_dcn_base) + kDcnOtgBaseRel + as<usize>(m_pipe) * kDcnOtgStride;
        m_mmio->write32(ob + kDcnOtgLock, 1u);
        m_mmio->write32(hb + kDcnSurfConfig, 8u); // ARGB8888
        m_mmio->write32(hb + kDcnAddrConfig, 0u);
        m_mmio->write32(hb + kDcnTilingConfig, 0u); // SW_LINEAR
        m_mmio->write32(hb + kDcnSurfPitch, width);
        m_mmio->write32(hb + kDcnPriViewportDim, ((height & 0x3FFFu) << 16u) | (width & 0x3FFFu));
        m_mmio->write32(hb + kDcnSurfAddrHi, as<u32>(m_scanout_gpu_addr[0] >> 32));
        m_mmio->write32(hb + kDcnSurfAddrLo, as<u32>(m_scanout_gpu_addr[0] & 0xFFFFFFFFULL));
        m_mmio->write32(hb + kDcnHubpCntl, 0u);
        m_mmio->write32(ob + kDcnOtgControl, 1u);
        m_mmio->write32(ob + kDcnOtgLock, 0u);
    } else {
        const usize pb = as<usize>(m_pipe) * kDcePipeStride;
        m_mmio->write32(pb + kDceGrphUpdateLock, 1u << 16);
        m_mmio->write32(pb + kDceGrphControl, 0x02u); // 32bpp ARGB8888 linear
        m_mmio->write32(pb + kDceGrphPitch, width);
        m_mmio->write32(pb + kDceGrphXEnd, width);
        m_mmio->write32(pb + kDceGrphYEnd, height);
        m_mmio->write32(pb + kDceGrphSurfHi, as<u32>(m_scanout_gpu_addr[0] >> 32));
        m_mmio->write32(pb + kDceGrphSurfLo, as<u32>(m_scanout_gpu_addr[0] & 0xFFFFFFFFULL));
        m_mmio->write32(pb + kDceGrphEnable, 1u);
        m_mmio->write32(pb + kDceGrphUpdateLock, 0u);
    }
    return Error::ok();
}

Error AmdDisplayDevice::init_pci(PageBitmapAllocator& pages,
                                 PcieBus& bus,
                                 const PcieDeviceInfo& dev,
                                 u32 scanout_buffers) noexcept {
#if defined(KEEL_FREESTANDING)
    shutdown();
    if (!classify_amd_gpu_pci_id(dev.vendor_id, dev.device_id).has_value()) {
        return Error{ErrorCode::NotFound, 0};
    }
    const u16 cmd = bus.read_cfg16(dev.bdf, 0x04u);
    bus.write_cfg16(dev.bdf, 0x04u, as<u16>(cmd | 0x06u));

    const u64 mmio_phys = (dev.bars[5].phys_addr != 0u) ? dev.bars[5].phys_addr : dev.bars[2].phys_addr;
    const u64 mmio_sz_raw = (dev.bars[5].phys_addr != 0u) ? dev.bars[5].size : dev.bars[2].size;
    const usize mmio_bytes = as<usize>((mmio_sz_raw > 0x00100000ULL) ? 0x00100000ULL : mmio_sz_raw);
    if (mmio_phys == 0u || mmio_bytes < 0x4000u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    auto mmio_r = mmu_map_mmio(mmio_phys, mmio_bytes);
    if (mmio_r.is_err()) return mmio_r.error();
    m_mapped_mmio = static_cast<u8*>(mmio_r.value());
    m_mapped_mmio_bytes = mmio_bytes;
    m_live_mmio = LiveMmioIo(m_mapped_mmio, m_mapped_mmio_bytes);

    MutByteRef vram{};
    u64 vram_phys = dev.bars[0].phys_addr;
    if (vram_phys != 0u && dev.bars[0].size >= 0x01000000ULL) {
        const usize map_sz = as<usize>((dev.bars[0].size > 0x04000000ULL) ? 0x04000000ULL : dev.bars[0].size);
        auto vr = mmu_map_wc(vram_phys, map_sz);
        if (vr.is_ok()) {
            m_mapped_vram = static_cast<u8*>(vr.value());
            m_mapped_vram_bytes = map_sz;
            vram = MutByteRef(m_mapped_vram, map_sz);
        }
    }

    // Probe VRAM TMR IP_DISCOVERY binary table at top of VRAM when size fits within BAR0.
    Array<u8> ipds_copy{};
    ByteRef ipds_ref{};
    if (vram_phys != 0u && dev.bars[0].size >= 0x10000ULL) {
        const u32 memsize_mib = m_live_mmio.read32(kMmRccConfigMemsize);
        const u64 memsize_bytes = as<u64>(memsize_mib) << 20;
        if (memsize_mib > 0u && memsize_bytes >= 0x10000ULL && memsize_bytes <= dev.bars[0].size) {
            constexpr usize kTmrProbeBytes = 0x10000u;
            const u64 tmr_phys = vram_phys + memsize_bytes - as<u64>(kTmrProbeBytes);
            auto tmr_r = mmu_map_mmio(tmr_phys, kTmrProbeBytes);
            if (tmr_r.is_ok()) {
                const u8* tmr_ptr = static_cast<const u8*>(tmr_r.value());
                const usize offsets[2]{0u, 0xC000u};
                for (usize off : offsets) {
                    if (off + 16u > kTmrProbeBytes) continue;
                    u32 sig = 0u;
                    mem_copy(&sig, tmr_ptr + off, 4u);
                    if (sig == kAmdIpdsSignature) {
                        const usize copy_len = kTmrProbeBytes - off;
                        ipds_copy.resize(copy_len, u8{0});
                        mem_copy(ipds_copy.data(), tmr_ptr + off, copy_len);
                        ipds_ref = ByteRef(ipds_copy.data(), ipds_copy.size());
                        break;
                    }
                }
                mmu_unmap_mmio(tmr_r.value(), kTmrProbeBytes);
            }
        }
    }

    const Error e = init_mmio(pages, m_live_mmio, vram, vram_phys, dev.device_id, ipds_ref, scanout_buffers);
    if (e.is_err()) {
        shutdown();
    }
    return e;
#else
    keel::discard(pages);
    keel::discard(bus);
    keel::discard(dev);
    keel::discard(scanout_buffers);
    return Error{ErrorCode::NotSupported, 0};
#endif
}

void AmdDisplayDevice::shutdown() noexcept {
    if (m_mmio && m_cursor_phys != 0u) {
        if (is_dcn()) {
            m_mmio->write32(as<usize>(m_dcn_base) + as<usize>(m_pipe) * kDcnHubpStride + kDcnCurControl, 0u);
        } else {
            m_mmio->write32(as<usize>(m_pipe) * kDcePipeStride + kDceCurControl, 0u);
        }
    }
    m_cursor_dma.reset();
    m_cursor_ref = {};
    m_cursor_phys = 0u;
    m_cursor_gpu_addr = 0u;
    m_cursor_uploaded = false;

    for (u32 i = 0u; i < kMaxScanouts; ++i) {
        m_scanout_dma[i].reset();
        m_scanout_ref[i] = {};
        m_scanout_phys[i] = 0u;
        m_scanout_gpu_addr[i] = 0u;
    }
    m_scanout_count = 0u;
    m_active_buf = 0u;

#if defined(KEEL_FREESTANDING)
    if (m_mapped_vram && m_mapped_vram_bytes > 0u) {
        mmu_unmap_wc(m_mapped_vram, m_mapped_vram_bytes);
    }
    if (m_mapped_mmio && m_mapped_mmio_bytes > 0u) {
        mmu_unmap_mmio(m_mapped_mmio, m_mapped_mmio_bytes);
    }
#endif
    m_mapped_vram = nullptr;
    m_mapped_vram_bytes = 0u;
    m_mapped_mmio = nullptr;
    m_mapped_mmio_bytes = 0u;
    m_live_mmio = {};
    m_mmio = nullptr;
    m_fb = {};
    m_info = {};
    m_pipe = 0u;
    m_dcn_base = 0u;
    m_initialized = false;
}

Error AmdDisplayDevice::wait_vblank() noexcept {
    if (!m_initialized || !m_mmio) return Error{ErrorCode::InvalidArgument, 0};
    if (is_dcn()) {
        const usize ob = as<usize>(m_dcn_base) + kDcnOtgBaseRel + as<usize>(m_pipe) * kDcnOtgStride;
        const u32 start_cnt = m_mmio->read32(ob + kDcnOtgFrameCount);
        for (u32 spin = 0u; spin < 2000u; ++spin) {
            const u32 cur = m_mmio->read32(ob + kDcnOtgFrameCount);
            const u32 irq = m_mmio->read32(ob + kDcnOtgVblankStatus);
            if (cur != start_cnt || (irq & 1u) != 0u) {
                if ((irq & 1u) != 0u) m_mmio->write32(ob + kDcnOtgVblankStatus, 1u);
                return Error::ok();
            }
            m_mmio->udelay(25u);
        }
    } else {
        const usize pb = as<usize>(m_pipe) * kDcePipeStride;
        const u32 start_cnt = m_mmio->read32(pb + kDceCrtcFrameCount);
        for (u32 spin = 0u; spin < 2000u; ++spin) {
            if (m_mmio->read32(pb + kDceCrtcFrameCount) != start_cnt) {
                return Error::ok();
            }
            m_mmio->udelay(25u);
        }
    }
    return Error::ok();
}

Error AmdDisplayDevice::flip_scanout(u32 buffer_index, bool wait_vsync) noexcept {
    {
        LockGuard<Mutex> lk(m_display_mu);
        if (!m_initialized || !m_mmio || buffer_index >= m_scanout_count) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
        const u64 gpu_addr = m_scanout_gpu_addr[buffer_index];

        if (is_dcn()) {
            const usize hb = as<usize>(m_dcn_base) + as<usize>(m_pipe) * kDcnHubpStride;
            const usize ob = as<usize>(m_dcn_base) + kDcnOtgBaseRel + as<usize>(m_pipe) * kDcnOtgStride;
            m_mmio->write32(ob + kDcnOtgLock, 1u);
            m_mmio->write32(hb + kDcnTilingConfig, 0u); // SW_LINEAR
            m_mmio->write32(hb + kDcnSurfAddrHi, as<u32>(gpu_addr >> 32));
            m_mmio->write32(hb + kDcnSurfAddrLo, as<u32>(gpu_addr & 0xFFFFFFFFULL));
            m_mmio->write32(ob + kDcnOtgLock, 0u);
        } else {
            const usize pb = as<usize>(m_pipe) * kDcePipeStride;
            m_mmio->write32(pb + kDceGrphUpdateLock, 1u << 16);
            m_mmio->write32(pb + kDceGrphSurfHi, as<u32>(gpu_addr >> 32));
            m_mmio->write32(pb + kDceGrphSurfLo, as<u32>(gpu_addr & 0xFFFFFFFFULL));
            m_mmio->write32(pb + kDceGrphUpdateLock, 0u);
        }

        m_active_buf = buffer_index;
        m_fb.phys_base = m_scanout_phys[buffer_index];
    }

    if (wait_vsync) {
        keel::discard(wait_vblank());
    }
    return Error::ok();
}

Error AmdDisplayDevice::flip_next_buffer(bool wait_vsync) noexcept {
    return flip_scanout(back_scanout_index(), wait_vsync);
}

Error AmdDisplayDevice::present_flip(u64 fb_phys, u32) noexcept {
    if (!m_initialized || !m_mmio) return Error{ErrorCode::InvalidArgument, 0};
    for (u32 i = 0u; i < m_scanout_count; ++i) {
        if (m_scanout_phys[i] == fb_phys || m_scanout_gpu_addr[i] == fb_phys) {
            return flip_scanout(i, true);
        }
    }
    return flip_next_buffer(true);
}

void AmdDisplayDevice::display_flush_rect(u32 x, u32 y, u32 w, u32 h) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || m_scanout_count == 0u || w == 0u || h == 0u) return;
    if (m_scanout_count >= 2u) {
        const u32 back = back_scanout_index();
        if (back != m_active_buf) {
            const auto& src = m_scanout_ref[back];
            copy_dirty_rect_bgra32(m_scanout_ref[m_active_buf],
                                   ByteRef(src.data(), src.size()),
                                   m_fb.width, m_fb.height, m_fb.pitch_bytes,
                                   x, y, w, h);
        }
    }
}

void AmdDisplayDevice::display_flush_full() noexcept {
    if (m_initialized && m_scanout_count >= 2u) {
        keel::discard(flip_scanout(back_scanout_index(), true));
    }
}

void AmdDisplayDevice::display_set_cursor_image(const u32* bgra64x64,
                                                u32 hot_x,
                                                u32 hot_y,
                                                u32 x,
                                                u32 y,
                                                bool visible) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || !m_mmio || m_cursor_ref.empty()) return;
    if (bgra64x64) {
        mem_copy(m_cursor_ref.data(), bgra64x64, as<usize>(kCursorSize) * as<usize>(kCursorSize) * 4u);
        m_cursor_uploaded = true;
    }
    m_cursor_hot_x = (hot_x < kCursorSize) ? hot_x : 0u;
    m_cursor_hot_y = (hot_y < kCursorSize) ? hot_y : 0u;
    const u32 sz_reg = ((kCursorSize - 1u) << 16u) | (kCursorSize - 1u);
    const u32 pos_reg = ((x & 0xFFFFu) << 16u) | (y & 0xFFFFu);
    const u32 hot_reg = ((m_cursor_hot_x & 0x3Fu) << 16u) | (m_cursor_hot_y & 0x3Fu);
    const u32 ctl_reg = (visible && m_cursor_uploaded) ? (1u | (2u << 8)) : 0u;

    if (is_dcn()) {
        const usize hb = as<usize>(m_dcn_base) + as<usize>(m_pipe) * kDcnHubpStride;
        m_mmio->write32(hb + kDcnCurAddrHi, as<u32>(m_cursor_gpu_addr >> 32));
        m_mmio->write32(hb + kDcnCurAddrLo, as<u32>(m_cursor_gpu_addr & 0xFFFFFFFFULL));
        m_mmio->write32(hb + kDcnCurSize, sz_reg);
        m_mmio->write32(hb + kDcnCurHotSpot, hot_reg);
        m_mmio->write32(hb + kDcnCurPos, pos_reg);
        m_mmio->write32(hb + kDcnCurControl, ctl_reg);
    } else {
        const usize pb = as<usize>(m_pipe) * kDcePipeStride;
        m_mmio->write32(pb + kDceCurAddrHi, as<u32>(m_cursor_gpu_addr >> 32));
        m_mmio->write32(pb + kDceCurAddrLo, as<u32>(m_cursor_gpu_addr & 0xFFFFFFFFULL));
        m_mmio->write32(pb + kDceCurSize, sz_reg);
        m_mmio->write32(pb + kDceCurHotSpot, hot_reg);
        m_mmio->write32(pb + kDceCurPos, pos_reg);
        m_mmio->write32(pb + kDceCurControl, ctl_reg);
    }
}

void AmdDisplayDevice::display_move_cursor(u32 x, u32 y, bool visible) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || !m_mmio || m_cursor_phys == 0u) return;
    const u32 pos_reg = ((x & 0xFFFFu) << 16u) | (y & 0xFFFFu);
    const u32 ctl_reg = (visible && m_cursor_uploaded) ? (1u | (2u << 8)) : 0u;
    if (is_dcn()) {
        const usize hb = as<usize>(m_dcn_base) + as<usize>(m_pipe) * kDcnHubpStride;
        m_mmio->write32(hb + kDcnCurPos, pos_reg);
        m_mmio->write32(hb + kDcnCurControl, ctl_reg);
    } else {
        const usize pb = as<usize>(m_pipe) * kDcePipeStride;
        m_mmio->write32(pb + kDceCurPos, pos_reg);
        m_mmio->write32(pb + kDceCurControl, ctl_reg);
    }
}

Error AmdDisplayDevice::display_set_backlight_percent(u8 percent) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || !m_mmio) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u8 clamped = (percent < 1u) ? 1u : ((percent > 100u) ? 100u : percent);
    // Standard DCE/DCN BL_PWM_CNTL byte offset when firmware already enabled eDP PWM.
    constexpr usize kDceBlPwmCntl = 0x64DCu;
    constexpr usize kDcnBlPwmCntl = 0x4FE8u;
    const usize reg = is_dcn() ? kDcnBlPwmCntl : kDceBlPwmCntl;
    const u32 cur = m_mmio->read32(reg);
    if (cur == 0u || cur == 0xFFFFFFFFu) {
        return Error{ErrorCode::NotSupported, 0};
    }
    const u32 period = (cur >> 16) & 0xFFFFu;
    if (period == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    const u32 duty = as<u32>((as<u64>(period) * as<u64>(clamped)) / 100ULL);
    m_mmio->write32(reg, (cur & 0xFFFF0000u) | ((duty == 0u ? 1u : duty) & 0xFFFFu));
    m_backlight_pct = clamped;
    return Error::ok();
}

} // namespace keel::bare
