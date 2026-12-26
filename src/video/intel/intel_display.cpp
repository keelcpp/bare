#include "keel/bare/intel_gpu.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

// Forcewake registers (Gen9 / Gen11 / Gen12 Xe)
constexpr usize kForcewakeRender = 0xA278u;
constexpr usize kForcewakeAckRender = 0x0D84u;
constexpr usize kForcewakeBlitter = 0xA188u;
constexpr usize kForcewakeAckBlitter = 0x130044u;
constexpr usize kForcewakeMedia = 0xA270u;
constexpr usize kForcewakeAckMedia = 0x0D88u;

// Display pipe/plane/cursor offsets
constexpr usize kPipeStride = 0x1000u;
constexpr usize kPlaneCtl1Base = 0x70180u;
constexpr usize kPlaneStride1Base = 0x70188u;
constexpr usize kPlaneSize1Base = 0x70190u;
constexpr usize kPlaneSurf1Base = 0x7019Cu;
constexpr usize kPipeFrmCountBase = 0x70040u;
constexpr usize kDePipeIirBase = 0x44408u;
constexpr usize kDePipeIirStride = 0x10u;
constexpr u32 kDePipeVblankBit = 1u << 0;

constexpr usize kCurCtlBase = 0x70080u;
constexpr usize kCurBaseBase = 0x70084u;
constexpr usize kCurPosBase = 0x70088u;
constexpr u32 kCurMode64x64ArgbPremul = 0x27u;

// GMBUS EDID registers (i915)
constexpr usize kGmbus0 = 0xC5100u;
constexpr usize kGmbus1 = 0xC5104u;
constexpr usize kGmbus2 = 0xC5108u;
constexpr usize kGmbus3 = 0xC510Cu;
constexpr usize kGmbus5 = 0xC5120u;
constexpr u32 kGmbusHwRdy = 1u << 11;
constexpr u32 kGmbusNak = 1u << 10;
constexpr u32 kGmbusSwRdy = 1u << 30;
constexpr u32 kGmbusCycleWait = 1u << 25;
constexpr u32 kGmbusCycleIndex = 1u << 26;
constexpr u32 kGmbusCycleStop = 1u << 27;

// DP-AUX (DDI A)
constexpr usize kDpAuxCtlA = 0x64010u;
constexpr usize kDpAuxDataA = 0x64014u;
constexpr u32 kDpAuxSendBusy = 1u << 31;
constexpr u32 kDpAuxDone = 1u << 30;
constexpr u32 kDpAuxTimeout = 1u << 28;

constexpr u32 kPlaneCtlEnable = 1u << 31;
constexpr u32 kPlaneCtlTiledMask = 7u << 10;
constexpr u32 kPlaneCtlCcsMask = (1u << 15) | (1u << 13);
constexpr u32 kPlaneCtlFmtMask = 0xFu << 24;
constexpr u32 kPlaneCtlFmtXrgb8888 = 0x4u << 24;
constexpr u32 kMaxPipes = 4u;
constexpr usize kMinGgttEntries = 4096u;
constexpr usize kMaxGgttEntries = 262144u; // 1 GiB GGTT VA cap

// GuC firmware DMA transfer registers
constexpr usize kGucWopcmSize = 0xC050u;
constexpr usize kGucDmaAddr0Low = 0xC300u;
constexpr usize kGucDmaAddr0High = 0xC304u;
constexpr usize kGucDmaAddr1Low = 0xC308u;
constexpr usize kGucDmaAddr1High = 0xC30Cu;
constexpr usize kGucDmaTotalSize = 0xC310u;
constexpr usize kGucDmaCtrl = 0xC314u;
constexpr u32 kGucDmaStart = (1u << 16) | 1u;

} // namespace

u32 IntelGpuDevice::encode_cursor_pos_reg(i32 x, i32 y) noexcept {
    u32 reg = 0u;
    if (x < 0) {
        const u32 ax = as<u32>((x < -4095) ? 4095 : -x);
        reg |= (1u << 15) | (ax & 0x1FFFu);
    } else {
        const u32 px = as<u32>((x > 4095) ? 4095 : x);
        reg |= (px & 0x1FFFu);
    }
    if (y < 0) {
        const u32 ay = as<u32>((y < -4095) ? 4095 : -y);
        reg |= (1u << 31) | ((ay & 0x1FFFu) << 16);
    } else {
        const u32 py = as<u32>((y > 4095) ? 4095 : y);
        reg |= ((py & 0x1FFFu) << 16);
    }
    return reg;
}

Error IntelGpuDevice::forcewake_get(u32 domain_mask) noexcept {
    if (!m_mmio) return Error{ErrorCode::InvalidArgument, 0};
    struct Domain { u32 bit; usize reg; usize ack; usize ref_idx; };
    const Domain domains[3]{
        {1u << 0, kForcewakeRender, kForcewakeAckRender, 0u},
        {1u << 1, kForcewakeBlitter, kForcewakeAckBlitter, 1u},
        {1u << 2, kForcewakeMedia, kForcewakeAckMedia, 2u},
    };
    for (const auto& d : domains) {
        if ((domain_mask & d.bit) == 0u) continue;
        if (m_forcewake_refs[d.ref_idx]++ > 0u) continue;
        m_mmio->write32(d.reg, (1u << 16) | 1u);
        bool acked = false;
        for (u32 spin = 0u; spin < 1000u; ++spin) {
            if ((m_mmio->read32(d.ack) & 1u) != 0u) {
                acked = true;
                break;
            }
            m_mmio->udelay(5u);
        }
        if (!acked) {
            --m_forcewake_refs[d.ref_idx];
            return Error{ErrorCode::TimedOut, as<i32>(d.ref_idx)};
        }
    }
    return Error::ok();
}

void IntelGpuDevice::forcewake_put(u32 domain_mask) noexcept {
    if (!m_mmio) return;
    struct Domain { u32 bit; usize reg; usize ref_idx; };
    const Domain domains[3]{
        {1u << 0, kForcewakeRender, 0u},
        {1u << 1, kForcewakeBlitter, 1u},
        {1u << 2, kForcewakeMedia, 2u},
    };
    for (const auto& d : domains) {
        if ((domain_mask & d.bit) == 0u) continue;
        if (m_forcewake_refs[d.ref_idx] == 0u) continue;
        if (--m_forcewake_refs[d.ref_idx] == 0u) {
            m_mmio->write32(d.reg, (1u << 16) | 0u);
        }
    }
}

bool IntelGpuDevice::read_edid_gmbus() noexcept {
    if (!m_mmio) return false;
    u8 edid_raw[128]{};
    // Probe pin pairs 1..6 (typically 2=VGA/DP, 4/5=HDMI/eDP)
    for (u32 pin = 1u; pin <= 6u; ++pin) {
        m_mmio->write32(kGmbus0, pin);
        m_mmio->write32(kGmbus5, 0u);
        // Start indexed read at address 0x50, offset 0x00, 128 bytes
        const u32 cmd = kGmbusSwRdy | kGmbusCycleStop | kGmbusCycleWait | kGmbusCycleIndex |
                        (128u << 16) | (0x50u << 1) | 1u;
        m_mmio->write32(kGmbus1, cmd);

        bool ok = true;
        for (usize off = 0u; off < 128u; off += 4u) {
            bool rdy = false;
            for (u32 spin = 0u; spin < 256u; ++spin) {
                const u32 st = m_mmio->read32(kGmbus2);
                if ((st & kGmbusNak) != 0u) { ok = false; break; }
                if ((st & kGmbusHwRdy) != 0u) { rdy = true; break; }
                m_mmio->udelay(2u);
            }
            if (!ok || !rdy) { ok = false; break; }
            const u32 dw = m_mmio->read32(kGmbus3);
            edid_raw[off + 0u] = as<u8>(dw & 0xFFu);
            edid_raw[off + 1u] = as<u8>((dw >> 8) & 0xFFu);
            edid_raw[off + 2u] = as<u8>((dw >> 16) & 0xFFu);
            edid_raw[off + 3u] = as<u8>((dw >> 24) & 0xFFu);
        }
        m_mmio->write32(kGmbus0, 0u);
        if (!ok) continue;
        auto parsed = parse_edid(ByteRef(edid_raw, sizeof(edid_raw)));
        if (parsed.is_ok()) {
            m_edid = parsed.value();
            return true;
        }
    }
    return false;
}

bool IntelGpuDevice::read_edid_dp_aux() noexcept {
    if (!m_mmio) return false;
    // Quick DP-AUX presence/EDID probe over DDI A (non-fatal if no panel responds).
    u8 edid_raw[128]{};
    // Write offset 0x00 to I2C addr 0x50 via AUX MOT write
    m_mmio->write32(kDpAuxDataA, 0x00500000u);
    m_mmio->write32(kDpAuxCtlA, kDpAuxSendBusy | (4u << 20));
    bool done = false;
    for (u32 spin = 0u; spin < 64u; ++spin) {
        const u32 ctl = m_mmio->read32(kDpAuxCtlA);
        if ((ctl & kDpAuxTimeout) != 0u) return false;
        if ((ctl & kDpAuxDone) != 0u) { done = true; break; }
        m_mmio->udelay(5u);
    }
    if (!done) return false;
    for (usize off = 0u; off < 128u; off += 16u) {
        m_mmio->write32(kDpAuxDataA, 0x10500F00u);
        m_mmio->write32(kDpAuxCtlA, kDpAuxSendBusy | (4u << 20));
        done = false;
        for (u32 spin = 0u; spin < 64u; ++spin) {
            const u32 ctl = m_mmio->read32(kDpAuxCtlA);
            if ((ctl & kDpAuxDone) != 0u) { done = true; break; }
            if ((ctl & kDpAuxTimeout) != 0u) return false;
            m_mmio->udelay(5u);
        }
        if (!done) return false;
        for (usize w = 0u; w < 4u; ++w) {
            const u32 dw = m_mmio->read32(kDpAuxDataA + 4u + w * 4u);
            edid_raw[off + w * 4u + 0u] = as<u8>(dw & 0xFFu);
            edid_raw[off + w * 4u + 1u] = as<u8>((dw >> 8) & 0xFFu);
            edid_raw[off + w * 4u + 2u] = as<u8>((dw >> 16) & 0xFFu);
            edid_raw[off + w * 4u + 3u] = as<u8>((dw >> 24) & 0xFFu);
        }
    }
    auto parsed = parse_edid(ByteRef(edid_raw, sizeof(edid_raw)));
    if (parsed.is_ok()) {
        m_edid = parsed.value();
        return true;
    }
    return false;
}

Error IntelGpuDevice::init_mmio(PageBitmapAllocator& pages,
                                GpuMmioIo& bar0_mmio,
                                MutByteRef aperture_mem,
                                u64 aperture_phys,
                                u16 device_id,
                                const IntelGpuInitOptions& opts) noexcept {
    shutdown();
    auto sku_opt = classify_intel_gpu_pci_id(0x8086u, device_id);
    if (!sku_opt.has_value()) {
        return Error{ErrorCode::NotFound, 0};
    }

    m_pages = &pages;
    m_mmio = &bar0_mmio;
    m_aperture = aperture_mem;
    m_aperture_phys = aperture_phys;
    m_sku = sku_opt.value();

    // 1. Acquire Render + Blitter Forcewake
    const Error fw_err = forcewake_get(0x3u);
    if (fw_err.is_err()) {
        shutdown();
        return fw_err;
    }

    // 2. Discover active UEFI GOP display pipe (PIPE_A..D) FIRST so GGTT can reserve boot_surf.
    u32 found_pipe = 0u;
    u32 width = opts.pref_width;
    u32 height = opts.pref_height;
    u32 stride_bytes = width * 4u;
    u64 boot_surf = 0u;
    u64 boot_reserved_end = 0u;
    bool pipe_found = false;
    for (u32 p = 0u; p < kMaxPipes; ++p) {
        const u32 ctl = m_mmio->read32(kPlaneCtl1Base + as<usize>(p) * kPipeStride);
        if ((ctl & kPlaneCtlEnable) == 0u) continue;
        const u32 sz = m_mmio->read32(kPlaneSize1Base + as<usize>(p) * kPipeStride);
        const u32 pw = (sz & 0xFFFFu) + 1u;
        const u32 ph = ((sz >> 16) & 0xFFFFu) + 1u;
        const u32 st_raw = m_mmio->read32(kPlaneStride1Base + as<usize>(p) * kPipeStride);
        const u32 ps = (st_raw > 0u) ? ((st_raw & 0x3FFu) * 64u) : (pw * 4u);
        if (pw >= 64u && ph >= 64u && pw <= 4096u && ph <= 4096u) {
            found_pipe = p;
            width = pw;
            height = ph;
            stride_bytes = (ps >= pw * 4u) ? ps : (pw * 4u);
            boot_surf = as<u64>(m_mmio->read32(kPlaneSurf1Base + as<usize>(p) * kPipeStride) & ~0xFFFu);
            if (boot_surf != 0u) {
                boot_reserved_end = boot_surf + as<u64>(stride_bytes) * as<u64>(height);
            }
            pipe_found = true;
            break;
        }
    }
    m_pipe = pipe_found ? found_pipe : 0u;
    if (width == 0u) width = 1280u;
    if (height == 0u) height = 800u;
    if (stride_bytes < width * 4u) stride_bytes = width * 4u;

    // 3. Size GGTT dynamically from BAR0 window so boot GOP surface is preserved without overlap.
    const usize win_sz = m_mmio->window_size();
    const usize max_bar_entries = (win_sz > IntelGgtt::kBar0GgttOffset)
                                      ? ((win_sz - IntelGgtt::kBar0GgttOffset) / sizeof(u64))
                                      : kMinGgttEntries;
    const usize bar_cap = (max_bar_entries < kMaxGgttEntries) ? max_bar_entries : kMaxGgttEntries;
    const usize boot_pages = as<usize>((boot_reserved_end + as<u64>(kPageSize) - 1ULL) >> kPageShift);
    usize want_entries = boot_pages + 8192u;
    if (want_entries < kMinGgttEntries) want_entries = kMinGgttEntries;
    const usize ggtt_entries = (want_entries <= bar_cap) ? want_entries : bar_cap;
    const Error gg_err = m_ggtt.init(*m_mmio, ggtt_entries, 256u);
    if (gg_err.is_err()) {
        forcewake_put(0x3u);
        shutdown();
        return gg_err;
    }
    if (boot_reserved_end != 0u) {
        m_ggtt.set_boot_reserved_end(boot_reserved_end);
    }

    // 4. Read EDID via GMBUS (fallback to DP-AUX)
    m_has_edid = read_edid_gmbus();
    if (!m_has_edid) {
        m_has_edid = read_edid_dp_aux();
    }

    // 5. Allocate 2-3 linear scanout buffers and map into GGTT
    const u32 req_bufs = (opts.scanout_buffers < 2u) ? 2u : ((opts.scanout_buffers > kMaxScanouts) ? kMaxScanouts : opts.scanout_buffers);
    const usize buf_bytes = as<usize>(stride_bytes) * as<usize>(height);
    const usize buf_pages = (buf_bytes + kPageSize - 1u) / kPageSize;
    m_scanout_count = 0u;
    for (u32 i = 0u; i < req_bufs; ++i) {
        auto dma_r = DmaBuffer::alloc(pages, buf_pages, 1u);
        if (dma_r.is_err()) break;
        const u64 ggtt_off = m_ggtt.alloc_pages(buf_pages);
        if (ggtt_off == 0u) break;
        if (m_ggtt.map_pages(ggtt_off, dma_r.value().phys(), buf_pages, false).is_err()) {
            m_ggtt.free_pages(ggtt_off, buf_pages);
            break;
        }
        m_scanout_dma[m_scanout_count] = keel::move(dma_r.value());
        m_scanout_ggtt[m_scanout_count] = ggtt_off;
        ++m_scanout_count;
    }
    if (m_scanout_count == 0u) {
        forcewake_put(0x3u);
        shutdown();
        return Error{ErrorCode::OutOfRange, 0};
    }
    m_active_buf = 0u;

    // 5b. Untile GOP plane (clear X/Y tiling & CCS bits) and immediately commit linear buf[0].
    {
        const usize p_off = as<usize>(m_pipe) * kPipeStride;
        u32 ctl = m_mmio->read32(kPlaneCtl1Base + p_off);
        ctl &= ~(kPlaneCtlTiledMask | kPlaneCtlCcsMask);
        if ((ctl & kPlaneCtlFmtMask) == 0u) {
            ctl |= kPlaneCtlFmtXrgb8888;
        }
        ctl |= kPlaneCtlEnable;
        m_mmio->write32(kPlaneCtl1Base + p_off, ctl);
        m_mmio->write32(kPlaneStride1Base + p_off, stride_bytes / 64u);
        m_mmio->write32(kPlaneSize1Base + p_off, ((height - 1u) << 16u) | (width - 1u));
        m_mmio->write32(kPlaneSurf1Base + p_off, as<u32>(m_scanout_ggtt[0] & ~0xFFFULL));
    }

    // 6. Allocate 64x64 ARGB premultiplied hardware cursor buffer in GGTT
    constexpr usize kCursorBytes = as<usize>(kCursorSize) * as<usize>(kCursorSize) * 4u;
    constexpr usize kCursorPages = kCursorBytes / kPageSize;
    auto cur_r = DmaBuffer::alloc(pages, kCursorPages, 1u);
    if (cur_r.is_ok()) {
        const u64 cur_ggtt = m_ggtt.alloc_pages(kCursorPages);
        if (cur_ggtt != 0u && m_ggtt.map_pages(cur_ggtt, cur_r.value().phys(), kCursorPages, false).is_ok()) {
            m_cursor_dma = keel::move(cur_r.value());
            m_cursor_ggtt = cur_ggtt;
        }
    }

    m_fb = FramebufferInfo{};
    m_fb.phys_base = m_scanout_dma[0].phys();
    m_fb.width = width;
    m_fb.height = height;
    m_fb.pitch_bytes = stride_bytes;
    m_fb.format = PixelFormat::Bgra8888;
    if (m_has_edid) {
        m_fb.width_mm = m_edid.width_mm;
        m_fb.height_mm = m_edid.height_mm;
    }
    m_fb.dpi_hint = (opts.pref_dpi > 0u) ? opts.pref_dpi : (m_has_edid ? m_edid.computed_dpi() : 0u);

    // 7. 3D Engine (48-bit PPGTT + RCS0/BCS0 LRCA Execlists)
    //    If SKU requires GuC and no firmware blob is supplied, fall back cleanly to 2D DisplayDriver.
    const bool need_guc = m_sku.default_requires_guc || opts.force_require_guc;
    if (opts.enable_3d && need_guc && opts.guc_firmware_blob.empty()) {
        m_guc_fallback = true;
        m_3d_ready = false;
    } else if (opts.enable_3d) {
        bool guc_ok = true;
        if (need_guc && !opts.guc_firmware_blob.empty()) {
            const usize fw_sz = opts.guc_firmware_blob.size();
            const usize fw_pages = (fw_sz + kPageSize - 1u) / kPageSize;
            auto fw_r = DmaBuffer::alloc(pages, fw_pages, 1u);
            if (fw_r.is_ok()) {
                const u64 fw_ggtt = m_ggtt.alloc_pages(fw_pages);
                if (fw_ggtt != 0u && m_ggtt.map_pages(fw_ggtt, fw_r.value().phys(), fw_pages, false).is_ok()) {
                    mem_copy(fw_r.value().virt(), opts.guc_firmware_blob.data(), fw_sz);
                    m_guc_fw_dma = keel::move(fw_r.value());
                    m_guc_fw_ggtt = fw_ggtt;
                    m_mmio->write32(kGucWopcmSize, as<u32>((fw_sz + 0xFFFFu) & ~0xFFFFu));
                    m_mmio->write32(kGucDmaAddr0Low, as<u32>(fw_ggtt & ~0xFFFULL));
                    m_mmio->write32(kGucDmaAddr0High, as<u32>(fw_ggtt >> 32));
                    m_mmio->write32(kGucDmaAddr1Low, 0x20000u);
                    m_mmio->write32(kGucDmaAddr1High, 0u);
                    m_mmio->write32(kGucDmaTotalSize, as<u32>(fw_sz));
                    m_mmio->write32(kGucDmaCtrl, kGucDmaStart);
                } else {
                    if (fw_ggtt != 0u) m_ggtt.free_pages(fw_ggtt, fw_pages);
                    guc_ok = false;
                }
            } else {
                guc_ok = false;
            }
        }
        const Error pg_err = guc_ok ? m_ppgtt.init(pages) : Error{ErrorCode::IoError, 0};
        if (pg_err.is_ok() &&
            init_engine_lrca(pages, m_rcs0, kRcs0Base).is_ok() &&
            init_engine_lrca(pages, m_bcs0, kBcs0Base).is_ok()) {
            m_3d_ready = true;
        } else {
            destroy_engine_lrca(m_bcs0);
            destroy_engine_lrca(m_rcs0);
            m_ppgtt.shutdown();
            m_3d_ready = false;
            if (!guc_ok) m_guc_fallback = true;
        }
    }

    m_initialized = true;
    return Error::ok();
}

Error IntelGpuDevice::init_pci(PageBitmapAllocator& pages,
                               PcieBus& bus,
                               const PcieDeviceInfo& dev,
                               const IntelGpuInitOptions& opts) noexcept {
#if defined(KEEL_FREESTANDING)
    shutdown();
    if (!classify_intel_gpu_pci_id(dev.vendor_id, dev.device_id).has_value()) {
        return Error{ErrorCode::NotFound, 0};
    }
    // Enable PCI Memory Space + Bus Mastering
    const u16 cmd = bus.read_cfg16(dev.bdf, 0x04u);
    bus.write_cfg16(dev.bdf, 0x04u, as<u16>(cmd | 0x06u));

    const u64 bar0_phys = dev.bars[0].phys_addr;
    const usize bar0_size = as<usize>((dev.bars[0].size > 0x01000000ULL) ? 0x01000000ULL : dev.bars[0].size);
    if (bar0_phys == 0u || bar0_size < 0x800000u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    auto bar0_r = mmu_map_mmio(bar0_phys, bar0_size);
    if (bar0_r.is_err()) return bar0_r.error();
    m_mapped_bar0 = static_cast<u8*>(bar0_r.value());
    m_mapped_bar0_bytes = bar0_size;
    m_live_mmio = LiveMmioIo(m_mapped_bar0, m_mapped_bar0_bytes);

    MutByteRef aper{};
    u64 aper_phys = 0u;
    if (dev.bars[2].phys_addr != 0u) {
        aper_phys = dev.bars[2].phys_addr;
    }
    const Error e = init_mmio(pages, m_live_mmio, aper, aper_phys, dev.device_id, opts);
    if (e.is_err()) {
        mmu_unmap_mmio(m_mapped_bar0, m_mapped_bar0_bytes);
        m_mapped_bar0 = nullptr;
        m_mapped_bar0_bytes = 0u;
    }
    return e;
#else
    keel::discard(pages);
    keel::discard(bus);
    keel::discard(dev);
    keel::discard(opts);
    return Error{ErrorCode::NotSupported, 0};
#endif
}

void IntelGpuDevice::shutdown() noexcept {
    destroy_engine_lrca(m_bcs0);
    destroy_engine_lrca(m_rcs0);
    m_ppgtt.shutdown();

    if (m_guc_fw_ggtt != 0u) {
        const usize fp = m_guc_fw_dma.page_count();
        m_ggtt.unmap_pages(m_guc_fw_ggtt, fp);
        m_ggtt.free_pages(m_guc_fw_ggtt, fp);
        m_guc_fw_ggtt = 0u;
    }
    m_guc_fw_dma.reset();

    if (m_mmio && m_cursor_ggtt != 0u) {
        m_mmio->write32(kCurCtlBase + as<usize>(m_pipe) * kPipeStride, 0u);
        const usize cp = m_cursor_dma.page_count();
        m_ggtt.unmap_pages(m_cursor_ggtt, cp);
        m_ggtt.free_pages(m_cursor_ggtt, cp);
        m_cursor_ggtt = 0u;
    }
    m_cursor_dma.reset();
    m_cursor_uploaded = false;

    for (u32 i = 0u; i < m_scanout_count; ++i) {
        if (m_scanout_ggtt[i] != 0u) {
            const usize sp = m_scanout_dma[i].page_count();
            m_ggtt.unmap_pages(m_scanout_ggtt[i], sp);
            m_ggtt.free_pages(m_scanout_ggtt[i], sp);
            m_scanout_ggtt[i] = 0u;
        }
        m_scanout_dma[i].reset();
    }
    m_scanout_count = 0u;
    m_active_buf = 0u;

    m_ggtt.shutdown();
    if (m_mmio) {
        forcewake_put(0x7u);
    }

#if defined(KEEL_FREESTANDING)
    if (m_mapped_bar0 && m_mapped_bar0_bytes > 0u) {
        mmu_unmap_mmio(m_mapped_bar0, m_mapped_bar0_bytes);
    }
#endif
    m_mapped_bar0 = nullptr;
    m_mapped_bar0_bytes = 0u;
    m_live_mmio = {};
    m_mmio = nullptr;
    m_pages = nullptr;
    m_aperture = {};
    m_aperture_phys = 0u;
    m_fb = {};
    m_edid = {};
    m_has_edid = false;
    m_3d_ready = false;
    m_guc_fallback = false;
    m_initialized = false;
}

Error IntelGpuDevice::wait_vblank() noexcept {
    if (!m_initialized || !m_mmio) return Error{ErrorCode::InvalidArgument, 0};
    const usize frm_reg = kPipeFrmCountBase + as<usize>(m_pipe) * kPipeStride;
    const usize iir_reg = kDePipeIirBase + as<usize>(m_pipe) * kDePipeIirStride;
    const u32 start_frm = m_mmio->read32(frm_reg);
    for (u32 spin = 0u; spin < 2000u; ++spin) {
        const u32 cur_frm = m_mmio->read32(frm_reg);
        const u32 iir = m_mmio->read32(iir_reg);
        if (cur_frm != start_frm || (iir & kDePipeVblankBit) != 0u) {
            if ((iir & kDePipeVblankBit) != 0u) {
                m_mmio->write32(iir_reg, kDePipeVblankBit); // W1C
            }
            return Error::ok();
        }
        m_mmio->udelay(25u);
    }
    return Error::ok(); // Non-fatal on mocked/virtual pipes without live timer
}

Error IntelGpuDevice::flip_scanout(u32 buffer_index, bool wait_vsync) noexcept {
    {
        LockGuard<Mutex> lk(m_display_mu);
        if (!m_initialized || !m_mmio || buffer_index >= m_scanout_count) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
        const u32 stride_reg = m_fb.pitch_bytes / 64u;
        const usize p_off = as<usize>(m_pipe) * kPipeStride;
        m_mmio->write32(kPlaneStride1Base + p_off, stride_reg);
        m_mmio->write32(kPlaneSurf1Base + p_off, as<u32>(m_scanout_ggtt[buffer_index] & ~0xFFFULL));
        m_active_buf = buffer_index;
        m_fb.phys_base = m_scanout_dma[m_active_buf].phys();
    }
    if (wait_vsync) {
        keel::discard(wait_vblank());
    }
    return Error::ok();
}

Error IntelGpuDevice::flip_next_buffer(bool wait_vsync) noexcept {
    return flip_scanout(back_scanout_index(), wait_vsync);
}

Error IntelGpuDevice::present_flip(u64 fb_phys, u32 pitch_bytes) noexcept {
    if (!m_initialized || !m_mmio) return Error{ErrorCode::InvalidArgument, 0};
    for (u32 i = 0u; i < m_scanout_count; ++i) {
        if (m_scanout_dma[i].phys() == fb_phys) {
            if (pitch_bytes > 0u) {
                m_fb.pitch_bytes = pitch_bytes;
            }
            return flip_scanout(i, true);
        }
    }
    return flip_next_buffer(true);
}

void IntelGpuDevice::display_flush_rect(u32 x, u32 y, u32 w, u32 h) noexcept {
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

void IntelGpuDevice::display_flush_full() noexcept {
    if (m_initialized && m_scanout_count >= 2u) {
        keel::discard(flip_next_buffer(true));
    }
}

void IntelGpuDevice::display_set_cursor_image(const u32* bgra64x64,
                                              u32 hot_x,
                                              u32 hot_y,
                                              u32 x,
                                              u32 y,
                                              bool visible) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || !m_mmio || !m_cursor_dma.is_valid()) return;
    if (bgra64x64) {
        mem_copy(m_cursor_dma.virt(), bgra64x64, as<usize>(kCursorSize) * as<usize>(kCursorSize) * 4u);
        m_cursor_uploaded = true;
    }
    m_cursor_hot_x = as<i32>((hot_x < kCursorSize) ? hot_x : 0u);
    m_cursor_hot_y = as<i32>((hot_y < kCursorSize) ? hot_y : 0u);
    const usize p_off = as<usize>(m_pipe) * kPipeStride;
    m_mmio->write32(kCurPosBase + p_off, encode_cursor_pos_reg(as<i32>(x) - m_cursor_hot_x, as<i32>(y) - m_cursor_hot_y));
    m_mmio->write32(kCurBaseBase + p_off, as<u32>(m_cursor_ggtt & ~0xFFFULL));
    m_mmio->write32(kCurCtlBase + p_off, (visible && m_cursor_uploaded) ? kCurMode64x64ArgbPremul : 0u);
}

void IntelGpuDevice::display_move_cursor(u32 x, u32 y, bool visible) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || !m_mmio || !m_cursor_dma.is_valid()) return;
    const usize p_off = as<usize>(m_pipe) * kPipeStride;
    m_mmio->write32(kCurPosBase + p_off, encode_cursor_pos_reg(as<i32>(x) - m_cursor_hot_x, as<i32>(y) - m_cursor_hot_y));
    m_mmio->write32(kCurBaseBase + p_off, as<u32>(m_cursor_ggtt & ~0xFFFULL));
    m_mmio->write32(kCurCtlBase + p_off, (visible && m_cursor_uploaded) ? kCurMode64x64ArgbPremul : 0u);
}

Error IntelGpuDevice::display_set_backlight_percent(u8 percent) noexcept {
    LockGuard<Mutex> lk(m_display_mu);
    if (!m_initialized || !m_mmio) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u8 clamped = (percent < 1u) ? 1u : ((percent > 100u) ? 100u : percent);
    constexpr usize kPchPwmCtl2 = 0xC8254u; // Gen9 PCH BLC_PWM_PCH_CTL2 (high16=period, low16=duty)
    constexpr usize kPchPwmDuty = 0xC8258u; // Gen11+ BXT/ICL/TGL SBLC_PWM_DUTY
    if (m_sku.gen >= IntelGen::Gen11) {
        const u32 period = m_mmio->read32(kPchPwmCtl2);
        if (period == 0u || period == 0xFFFFFFFFu) {
            return Error{ErrorCode::NotSupported, 0};
        }
        const u32 duty = as<u32>((as<u64>(period) * as<u64>(clamped)) / 100ULL);
        m_mmio->write32(kPchPwmDuty, (duty == 0u) ? 1u : duty);
    } else {
        const u32 ctl2 = m_mmio->read32(kPchPwmCtl2);
        const u32 period = ctl2 >> 16;
        if (period == 0u || ctl2 == 0xFFFFFFFFu) {
            return Error{ErrorCode::NotSupported, 0};
        }
        const u32 duty = as<u32>((as<u64>(period) * as<u64>(clamped)) / 100ULL);
        m_mmio->write32(kPchPwmCtl2, (period << 16) | ((duty == 0u ? 1u : duty) & 0xFFFFu));
    }
    m_backlight_pct = clamped;
    return Error::ok();
}

} // namespace keel::bare
