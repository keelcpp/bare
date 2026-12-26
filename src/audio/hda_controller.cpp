#include "keel/bare/hda_audio.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr usize kRegGcap = 0x00u;
constexpr usize kRegGctl = 0x08u;
constexpr usize kRegStatests = 0x0Eu;
constexpr usize kRegGcapll = 0x10u;

constexpr usize kRegCorblbase = 0x40u;
constexpr usize kRegCorbubase = 0x44u;
constexpr usize kRegCorbwp = 0x48u;
constexpr usize kRegCorbrp = 0x4Au;
constexpr usize kRegCorbctl = 0x4Cu;
constexpr usize kRegCorbsize = 0x4Eu;

constexpr usize kRegRirblbase = 0x50u;
constexpr usize kRegRirbubase = 0x54u;
constexpr usize kRegRirbwp = 0x58u;
constexpr usize kRegRintcnt = 0x5Au;
constexpr usize kRegRirbctl = 0x5Cu;
constexpr usize kRegRirbsts = 0x5Du;
constexpr usize kRegRirbsize = 0x5Eu;

constexpr usize kRegIcw = 0x60u;
constexpr usize kRegIrr = 0x64u;
constexpr usize kRegIcs = 0x68u;

// Stream descriptor register offsets relative to `sd_off`
constexpr usize kSdCtl = 0x00u;
constexpr usize kSdSts = 0x03u;
constexpr usize kSdLpib = 0x04u;
constexpr usize kSdCbl = 0x08u;
constexpr usize kSdLvi = 0x0Cu;
constexpr usize kSdFmt = 0x12u;
constexpr usize kSdBdlpl = 0x18u;
constexpr usize kSdBdlpu = 0x1Cu;

constexpr u16 kHdaFmt48kS16Stereo = 0x0011u;

struct HdaBdlEntry {
    u64 addr = 0u;
    u32 length = 0u;
    u32 ioc = 0u;
};
static_assert(sizeof(HdaBdlEntry) == 16u, "HdaBdlEntry must be 16 bytes");

[[nodiscard]] inline i16 f32_to_i16(f32 x) noexcept {
    const f32 c = (x < -1.0f) ? -1.0f : ((x > 1.0f) ? 1.0f : x);
    return as<i16>(c * 32767.0f);
}

[[nodiscard]] inline f32 i16_to_f32(i16 x) noexcept {
    return as<f32>(x) / 32768.0f;
}

} // namespace

void HdaAudioDevice::bypass_intel_adsp_if_present() noexcept {
    if (!m_mmio || m_mmio->window_size() < 0x14u) return;
    u32 cap_off = m_mmio->read32(kRegGcapll) & 0xFFFFu;
    for (u32 iter = 0u; cap_off != 0u && cap_off + 8u <= m_mmio->window_size() && iter < 16u; ++iter) {
        const u32 ch = m_mmio->read32(as<usize>(cap_off));
        const u32 cap_id = (ch >> 16) & 0x3Fu;
        const u32 next = ch & 0xFFFFu;
        if (cap_id == 3u) { // Processing Pipe capability (Intel Smart Sound / cAVS / SOF)
            const usize ppctl_off = as<usize>(cap_off) + 0x04u;
            const u32 ppctl = m_mmio->read32(ppctl_off);
            if ((ppctl & (1u << 30)) != 0u) {
                // Clear GPROCEN (bit 30) to bypass ADSP and drive HDA codec directly.
                m_mmio->write32(ppctl_off, ppctl & ~(1u << 30));
            }
            m_dsp_bypassed = true;
            return;
        }
        if (next == 0u || next == cap_off) break;
        cap_off = next;
    }
}

void HdaAudioDevice::setup_stream_dma(usize sd_off, u8 stream_tag, const DmaBuffer& bdl, const DmaBuffer& pcm) noexcept {
    auto* entries = reinterpret_cast<HdaBdlEntry*>(bdl.virt());
    const usize chunk_bytes = kFramesPerChunk * kChannels * sizeof(i16);
    for (usize i = 0u; i < kBdlEntries; ++i) {
        entries[i].addr = pcm.phys() + as<u64>(i * chunk_bytes);
        entries[i].length = as<u32>(chunk_bytes);
        entries[i].ioc = 0u;
    }
    dma_wmb();

    // Reset stream descriptor
    m_mmio->write8(sd_off + kSdCtl, 0x01u);
    for (u32 s = 0u; s < 200u && (m_mmio->read8(sd_off + kSdCtl) & 0x01u) == 0u; ++s) m_mmio->udelay(10u);
    m_mmio->write8(sd_off + kSdCtl, 0x00u);
    for (u32 s = 0u; s < 200u && (m_mmio->read8(sd_off + kSdCtl) & 0x01u) != 0u; ++s) m_mmio->udelay(10u);

    m_mmio->write8(sd_off + kSdSts, 0x1Cu); // W1C
    m_mmio->write32(sd_off + kSdCbl, as<u32>(kRingBytes));
    m_mmio->write16(sd_off + kSdLvi, as<u16>(kBdlEntries - 1u));
    m_mmio->write16(sd_off + kSdFmt, kHdaFmt48kS16Stereo);
    m_mmio->write32(sd_off + kSdBdlpl, as<u32>(bdl.phys() & 0xFFFFFFFFULL));
    m_mmio->write32(sd_off + kSdBdlpu, as<u32>(bdl.phys() >> 32));
    // Stream tag in bits [23:20] -> byte at sd_off + 2
    m_mmio->write8(sd_off + 2u, as<u8>((stream_tag & 0x0Fu) << 4));
}

Error HdaAudioDevice::init_mmio(PageBitmapAllocator& pages, GpuMmioIo& mmio) noexcept {
    if (&mmio != &m_live_mmio) {
        shutdown();
    }
    m_mmio = &mmio;

    const u16 gcap = mmio.read16(kRegGcap);
    if (gcap == 0xFFFFu) {
        shutdown();
        return Error{ErrorCode::NotFound, 0};
    }
    m_iss = as<u32>((gcap >> 8) & 0x0Fu);
    m_oss = as<u32>((gcap >> 12) & 0x0Fu);
    if (m_oss == 0u) {
        shutdown();
        return Error{ErrorCode::NotSupported, 0};
    }

    bypass_intel_adsp_if_present();

    // Reset controller via GCTL.CRST (bit 0)
    mmio.write32(kRegGctl, 0u);
    for (u32 s = 0u; s < 200u && (mmio.read32(kRegGctl) & 1u) != 0u; ++s) mmio.udelay(20u);
    mmio.write32(kRegGctl, 1u);
    for (u32 s = 0u; s < 500u && (mmio.read32(kRegGctl) & 1u) == 0u; ++s) mmio.udelay(20u);
    if ((mmio.read32(kRegGctl) & 1u) == 0u) {
        shutdown();
        return Error{ErrorCode::TimedOut, 0};
    }
    // Poll STATESTS up to 5 ms for codecs to announce presence after CRST=1.
    for (u32 s = 0u; s < 250u && (mmio.read16(kRegStatests) & 0x7FFFu) == 0u; ++s) mmio.udelay(20u);

    auto corb_r = DmaBuffer::alloc(pages, 1u, 1u);
    auto rirb_r = DmaBuffer::alloc(pages, 1u, 1u);
    auto obdl_r = DmaBuffer::alloc(pages, 1u, 1u);
    auto opcm_r = DmaBuffer::alloc(pages, 1u, 1u);
    auto ibdl_r = DmaBuffer::alloc(pages, 1u, 1u);
    auto ipcm_r = DmaBuffer::alloc(pages, 1u, 1u);
    if (corb_r.is_err() || rirb_r.is_err() || obdl_r.is_err() || opcm_r.is_err() || ibdl_r.is_err() || ipcm_r.is_err()) {
        shutdown();
        return Error{ErrorCode::OutOfRange, 0};
    }
    m_corb_dma = keel::move(corb_r.value());
    m_rirb_dma = keel::move(rirb_r.value());
    m_out_bdl_dma = keel::move(obdl_r.value());
    m_out_pcm_dma = keel::move(opcm_r.value());
    m_in_bdl_dma = keel::move(ibdl_r.value());
    m_in_pcm_dma = keel::move(ipcm_r.value());
    mem_zero(m_corb_dma.virt(), kPageSize);
    mem_zero(m_rirb_dma.virt(), kPageSize);
    mem_zero(m_out_bdl_dma.virt(), kPageSize);
    mem_zero(m_out_pcm_dma.virt(), kPageSize);
    mem_zero(m_in_bdl_dma.virt(), kPageSize);
    mem_zero(m_in_pcm_dma.virt(), kPageSize);

    // Configure 256-entry CORB & RIRB rings
    mmio.write8(kRegCorbctl, 0u);
    mmio.write8(kRegRirbctl, 0u);
    mmio.write32(kRegCorblbase, as<u32>(m_corb_dma.phys() & 0xFFFFFFFFULL));
    mmio.write32(kRegCorbubase, as<u32>(m_corb_dma.phys() >> 32));
    mmio.write8(kRegCorbsize, 0x02u); // 256 entries
    mmio.write16(kRegCorbwp, 0u);
    mmio.write16(kRegCorbrp, 0x8000u); // Reset RP
    mmio.udelay(20u);
    mmio.write16(kRegCorbrp, 0u);

    mmio.write32(kRegRirblbase, as<u32>(m_rirb_dma.phys() & 0xFFFFFFFFULL));
    mmio.write32(kRegRirbubase, as<u32>(m_rirb_dma.phys() >> 32));
    mmio.write8(kRegRirbsize, 0x02u); // 256 entries
    mmio.write16(kRegRirbwp, 0x8000u); // Reset WP
    mmio.write16(kRegRintcnt, 1u);

    mmio.write8(kRegCorbctl, 0x02u); // CORBRUN
    mmio.write8(kRegRirbctl, 0x02u); // RIRBDMAEN
    m_corb_wp = 0u;
    m_rirb_rp = 0u;

    // Discover codecs in STATESTS (fallback probe 0..3 if hardware leaves STATESTS clear),
    // preferring any analog codec (!is_hdmi) over HDMI/DP audio codecs.
    u16 statests = as<u16>(mmio.read16(kRegStatests) & 0x7FFFu);
    if (statests == 0u) {
        statests = 0x000Fu;
    }
    bool found_analog = false;
    bool has_fallback = false;
    u8 fallback_cad = 0u;
    u32 fallback_vid = 0u;
    HdaCodecRouteInfo fallback_route{};
    for (u8 cad = 0u; cad < 15u; ++cad) {
        if ((statests & (u16{1} << cad)) == 0u) continue;
        u32 vid = 0u;
        if (!send_verb(cad, 0u, 0xF0000u, vid) || vid == 0u || vid == 0xFFFFFFFFu) {
            continue;
        }
        const HdaCodecProfile& prof = select_hda_codec_profile(vid);
        HdaCodecRouteInfo cand_route{};
        cand_route.vendor_device_id = vid;
        auto verb_cb = [&](u8 c, u16 n, u32 v, u32& r) noexcept -> bool {
            return send_verb(c, n, v, r);
        };
        if (prof.configure && prof.configure(verb_cb, cad, cand_route).is_ok()) {
            if (!cand_route.is_hdmi && cand_route.out_dac_nid != 0u) {
                m_codec_addr = cad;
                m_route = cand_route;
                found_analog = true;
                break;
            }
            if (!has_fallback) {
                has_fallback = true;
                fallback_cad = cad;
                fallback_vid = vid;
                fallback_route = cand_route;
            }
        }
    }
    if (!found_analog) {
        if (!has_fallback) {
            shutdown();
            return Error{ErrorCode::NotFound, 0};
        }
        const HdaCodecProfile& fb_prof = select_hda_codec_profile(fallback_vid);
        m_codec_addr = fallback_cad;
        m_route = fallback_route;
        auto verb_cb = [&](u8 c, u16 n, u32 v, u32& r) noexcept -> bool {
            return send_verb(c, n, v, r);
        };
        if (fb_prof.configure) {
            keel::discard(fb_prof.configure(verb_cb, m_codec_addr, m_route));
        }
    }

    m_out_sd_off = 0x80u + as<usize>(m_iss) * 0x20u;
    m_in_sd_off = 0x80u;
    setup_stream_dma(m_out_sd_off, 1u, m_out_bdl_dma, m_out_pcm_dma);
    if (m_iss > 0u) {
        setup_stream_dma(m_in_sd_off, 2u, m_in_bdl_dma, m_in_pcm_dma);
    }

    m_pb_write_frame = 0u;
    m_cap_read_frame = 0u;
    m_initialized = true;
    return Error::ok();
}

#if defined(KEEL_FREESTANDING)
Error HdaAudioDevice::init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept {
    shutdown();
    const bool is_hda_class = (dev.class_code == 0x04u && dev.subclass == 0x03u);
    const bool is_intel_amd_dsp = (dev.class_code == 0x04u && dev.subclass == 0x01u &&
                                   (dev.vendor_id == 0x8086u || dev.vendor_id == 0x1022u));
    if (!is_hda_class && !is_intel_amd_dsp) {
        return Error{ErrorCode::NotFound, 0};
    }
    if (!dev.bars[0].is_mmio || dev.bars[0].phys_addr == 0u || dev.bars[0].size < 0x100u) {
        return Error{ErrorCode::NotFound, 0};
    }
    bus.enable_bus_master_mmio(dev.bdf);
    const usize span = as<usize>((dev.bars[0].size > 0x4000u) ? 0x4000u : dev.bars[0].size);
    auto r = mmu_map_mmio(dev.bars[0].phys_addr, span);
    if (r.is_err()) return r.error();
    m_mapped = static_cast<u8*>(r.value());
    m_mapped_bytes = span;
    m_live_mmio = LiveMmioIo(m_mapped, m_mapped_bytes);
    const Error e = init_mmio(pages, m_live_mmio);
    if (e.is_err()) shutdown();
    return e;
}
#endif

void HdaAudioDevice::shutdown() noexcept {
    stop();
    if (m_mmio) {
        m_mmio->write8(kRegCorbctl, 0u);
        m_mmio->write8(kRegRirbctl, 0u);
    }
    m_in_pcm_dma.reset();
    m_in_bdl_dma.reset();
    m_out_pcm_dma.reset();
    m_out_bdl_dma.reset();
    m_rirb_dma.reset();
    m_corb_dma.reset();
#if defined(KEEL_FREESTANDING)
    if (m_mapped && m_mapped_bytes > 0u) {
        mmu_unmap_mmio(m_mapped, m_mapped_bytes);
    }
#endif
    m_mapped = nullptr;
    m_mapped_bytes = 0u;
    m_live_mmio = {};
    m_mmio = nullptr;
    m_dsp_bypassed = false;
    m_route = {};
    m_initialized = false;
    keel::discard(kRegStatests);
}

bool HdaAudioDevice::send_verb(u8 cad, u16 nid, u32 verb20, u32& out_resp) noexcept {
    if (!m_mmio || !m_corb_dma.is_valid() || !m_rirb_dma.is_valid()) return false;
    const u32 cmd = (as<u32>(cad & 0x0Fu) << 28) |
                    (as<u32>(nid & 0x7Fu) << 20) |
                    (verb20 & 0xFFFFFu);

    // Primary path: CORB / RIRB DMA
    const u16 next_wp = as<u16>((m_corb_wp + 1u) & 0xFFu);
    auto* corb = reinterpret_cast<u32*>(m_corb_dma.virt());
    corb[next_wp] = cmd;
    dma_wmb();
    m_corb_wp = next_wp;
    m_mmio->write16(kRegCorbwp, m_corb_wp);

    for (u32 s = 0u; s < 500u; ++s) {
        const u16 rirb_wp = as<u16>(m_mmio->read16(kRegRirbwp) & 0xFFu);
        if (rirb_wp != m_rirb_rp) {
            dma_rmb();
            m_rirb_rp = as<u16>((m_rirb_rp + 1u) & 0xFFu);
            const auto* rirb = reinterpret_cast<const u64*>(m_rirb_dma.virt());
            out_resp = as<u32>(rirb[m_rirb_rp] & 0xFFFFFFFFULL);
            m_mmio->write8(kRegRirbsts, 0x05u);
            return true;
        }
        m_mmio->udelay(10u);
    }

    // Fallback: Immediate Command Interface (ICW/IRR/ICS)
    m_mmio->write16(kRegIcs, 0x02u); // Clear IRV
    m_mmio->write32(kRegIcw, cmd);
    m_mmio->write16(kRegIcs, 0x01u); // Set ICB
    for (u32 s = 0u; s < 200u; ++s) {
        if ((m_mmio->read16(kRegIcs) & 0x02u) != 0u) {
            out_resp = m_mmio->read32(kRegIrr);
            m_mmio->write16(kRegIcs, 0x02u);
            return true;
        }
        m_mmio->udelay(10u);
    }
    return false;
}

Error HdaAudioDevice::start() noexcept {
    IrqSpinLockGuard guard(m_io_lock);
    if (!m_initialized || !m_mmio) return Error{ErrorCode::InvalidArgument, 0};
    m_mmio->write8(m_out_sd_off + kSdCtl, 0x02u); // RUN
    if (m_iss > 0u) {
        m_mmio->write8(m_in_sd_off + kSdCtl, 0x02u);
    }
    m_running = true;
    return Error::ok();
}

void HdaAudioDevice::stop() noexcept {
    IrqSpinLockGuard guard(m_io_lock);
    if (m_running && m_mmio) {
        m_mmio->write8(m_out_sd_off + kSdCtl, 0x00u);
        if (m_iss > 0u) {
            m_mmio->write8(m_in_sd_off + kSdCtl, 0x00u);
        }
    }
    m_running = false;
}

usize HdaAudioDevice::write_playback_f32(ArrayRef<f32> interleaved_samples) noexcept {
    IrqSpinLockGuard guard(m_io_lock);
    if (!m_initialized || !m_out_pcm_dma.is_valid() || interleaved_samples.empty()) return 0u;
    const usize frames_in = interleaved_samples.size() / kChannels;
    auto* dst = reinterpret_cast<i16*>(m_out_pcm_dma.virt());
    const u32 lpib = m_mmio->read32(m_out_sd_off + kSdLpib);
    const usize hw_frame = (as<usize>(lpib) / (kChannels * sizeof(i16))) % kRingFrames;
    const usize free_frames = (hw_frame + kRingFrames - m_pb_write_frame - 1u) % kRingFrames;
    const usize to_write = m_running ? ((frames_in < free_frames) ? frames_in : free_frames) : ((frames_in < kRingFrames) ? frames_in : kRingFrames);
    for (usize f = 0u; f < to_write; ++f) {
        const usize slot = (m_pb_write_frame + f) % kRingFrames;
        dst[slot * kChannels + 0u] = f32_to_i16(interleaved_samples[f * kChannels + 0u]);
        dst[slot * kChannels + 1u] = f32_to_i16(interleaved_samples[f * kChannels + 1u]);
    }
    dma_wmb();
    m_pb_write_frame = (m_pb_write_frame + to_write) % kRingFrames;
    return to_write;
}

usize HdaAudioDevice::read_capture_f32(MutArrayRef<f32> interleaved_samples) noexcept {
    IrqSpinLockGuard guard(m_io_lock);
    if (!m_initialized || m_iss == 0u || !m_in_pcm_dma.is_valid() || interleaved_samples.empty()) return 0u;
    const usize frames_cap = interleaved_samples.size() / kChannels;
    const auto* src = reinterpret_cast<const i16*>(m_in_pcm_dma.virt());
    const u32 lpib = m_mmio->read32(m_in_sd_off + kSdLpib);
    const usize hw_frame = (as<usize>(lpib) / (kChannels * sizeof(i16))) % kRingFrames;
    const usize avail = (hw_frame + kRingFrames - m_cap_read_frame) % kRingFrames;
    const usize to_read = (frames_cap < avail) ? frames_cap : avail;
    dma_rmb();
    for (usize f = 0u; f < to_read; ++f) {
        const usize slot = (m_cap_read_frame + f) % kRingFrames;
        interleaved_samples[f * kChannels + 0u] = i16_to_f32(src[slot * kChannels + 0u]);
        interleaved_samples[f * kChannels + 1u] = i16_to_f32(src[slot * kChannels + 1u]);
    }
    m_cap_read_frame = (m_cap_read_frame + to_read) % kRingFrames;
    return to_read;
}

} // namespace keel::bare
