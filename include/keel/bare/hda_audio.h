#pragma once

#include "keel/bare/audio_hal.h"
#include "keel/bare/dma.h"
#include "keel/bare/gpu_hal.h"
#include "keel/bare/hda_codec.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"
#include "keel/bare/spinlock.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/string.h"

namespace keel::bare {

/// Intel HD Audio 1.0a / AMD Azalia / Intel Smart Sound (with PPCTL.GPROCEN DSP bypass)
/// controller driver supporting CORB/RIRB verbs and cyclic 4-entry BDL DMA playback + capture.
class HdaAudioDevice final : public AudioDriver {
public:
    static constexpr u32 kSampleRate = 48000u;
    static constexpr u32 kChannels = 2u;
    static constexpr usize kBdlEntries = 4u;
    static constexpr usize kFramesPerChunk = 256u; // 1024 B stereo i16 per chunk; 4 KiB cyclic ring
    static constexpr usize kRingFrames = kBdlEntries * kFramesPerChunk;
    static constexpr usize kRingBytes = kRingFrames * kChannels * sizeof(i16);

    HdaAudioDevice() noexcept = default;
    ~HdaAudioDevice() noexcept override { shutdown(); }

    HdaAudioDevice(const HdaAudioDevice&) = delete;
    HdaAudioDevice& operator=(const HdaAudioDevice&) = delete;

    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages, GpuMmioIo& mmio) noexcept;

#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept;
#endif

    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool dsp_bypassed() const noexcept { return m_dsp_bypassed; }
    [[nodiscard]] u8 active_codec_addr() const noexcept { return m_codec_addr; }
    [[nodiscard]] const HdaCodecRouteInfo& route_info() const noexcept { return m_route; }

    /// Sends a 20-bit HDA verb to `(cad, nid)` via CORB/RIRB (falling back to Immediate Command).
    [[nodiscard]] bool send_verb(u8 cad, u16 nid, u32 verb20, u32& out_resp) noexcept;

    /// Returns pointer to raw cyclic playback PCM DMA buffer (for deterministic Host test checks).
    [[nodiscard]] ByteRef playback_dma_bytes() const noexcept {
        if (!m_out_pcm_dma.is_valid()) return {};
        return ByteRef(m_out_pcm_dma.virt(), kRingBytes);
    }

    // AudioDriver HAL overrides
    [[nodiscard]] StringRef backend_name() const noexcept override { return "intel-hda"; }
    [[nodiscard]] StringRef codec_name() const noexcept override { return m_route.profile_name; }
    [[nodiscard]] u32 sample_rate() const noexcept override { return kSampleRate; }
    [[nodiscard]] u32 playback_channels() const noexcept override { return kChannels; }
    [[nodiscard]] u32 capture_channels() const noexcept override { return kChannels; }
    [[nodiscard]] bool is_running() const noexcept override { return m_running; }

    [[nodiscard]] Error start() noexcept override;
    void stop() noexcept override;
    [[nodiscard]] usize write_playback_f32(ArrayRef<f32> interleaved_samples) noexcept override;
    [[nodiscard]] usize read_capture_f32(MutArrayRef<f32> interleaved_samples) noexcept override;
    void poll_service() noexcept override {}

private:
    void bypass_intel_adsp_if_present() noexcept;
    void setup_stream_dma(usize sd_off, u8 stream_tag, const DmaBuffer& bdl, const DmaBuffer& pcm) noexcept;

    IrqSpinLock m_io_lock{};
    bool m_initialized = false;
    bool m_running = false;
    bool m_dsp_bypassed = false;
    GpuMmioIo* m_mmio = nullptr;
    LiveMmioIo m_live_mmio{};
    u8* m_mapped = nullptr;
    usize m_mapped_bytes = 0u;

    u32 m_iss = 0u;
    u32 m_oss = 0u;
    usize m_out_sd_off = 0u;
    usize m_in_sd_off = 0u;
    u8 m_codec_addr = 0u;
    HdaCodecRouteInfo m_route{};

    DmaBuffer m_corb_dma{};
    DmaBuffer m_rirb_dma{};
    DmaBuffer m_out_bdl_dma{};
    DmaBuffer m_out_pcm_dma{};
    DmaBuffer m_in_bdl_dma{};
    DmaBuffer m_in_pcm_dma{};

    u16 m_corb_wp = 0u;
    u16 m_rirb_rp = 0u;
    usize m_pb_write_frame = 0u;
    usize m_cap_read_frame = 0u;
};

} // namespace keel::bare
