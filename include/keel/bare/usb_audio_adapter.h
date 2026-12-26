#pragma once

#include "keel/bare/audio_hal.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/usb_audio.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/static_array.h"
#include "keel/string.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING)

/// Zero-allocation AudioDriver HAL adapter wrapping `UsbAudioDevice` (UAC 1.0 / 2.0).
class UsbAudioDriverAdapter final : public AudioDriver {
public:
    static constexpr usize kRingFrames = 4096u;
    static constexpr usize kChannels = 2u;
    static constexpr usize kPktScratchFrames = 256u;

    UsbAudioDriverAdapter() noexcept = default;
    ~UsbAudioDriverAdapter() noexcept override { shutdown(); }

    UsbAudioDriverAdapter(const UsbAudioDriverAdapter&) = delete;
    UsbAudioDriverAdapter& operator=(const UsbAudioDriverAdapter&) = delete;

    [[nodiscard]] Error init(UsbAudioDevice& dev) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }

    [[nodiscard]] StringRef backend_name() const noexcept override { return "usb-audio"; }
    [[nodiscard]] StringRef codec_name() const noexcept override {
        return m_dev ? m_dev->display_name() : StringRef("usb-audio");
    }
    [[nodiscard]] u32 sample_rate() const noexcept override { return m_sample_rate; }
    [[nodiscard]] u32 playback_channels() const noexcept override { return kChannels; }
    [[nodiscard]] u32 capture_channels() const noexcept override { return (m_in_ch > 0u) ? kChannels : 0u; }
    [[nodiscard]] bool is_running() const noexcept override { return m_running; }

    [[nodiscard]] Error start() noexcept override;
    void stop() noexcept override;
    [[nodiscard]] usize write_playback_f32(ArrayRef<f32> interleaved_samples) noexcept override;
    [[nodiscard]] usize read_capture_f32(MutArrayRef<f32> interleaved_samples) noexcept override;
    void poll_service() noexcept override;

private:
    IrqSpinLock m_lock{};
    UsbAudioDevice* m_dev = nullptr;
    u32 m_sample_rate = 48000u;
    u32 m_out_ch = 0u;
    u32 m_in_ch = 0u;
    bool m_initialized = false;
    bool m_running = false;

    StaticArray<f32, kRingFrames * kChannels> m_pb_ring{};
    usize m_pb_head = 0u;
    usize m_pb_tail = 0u;
    usize m_pb_count = 0u;

    StaticArray<f32, kRingFrames * kChannels> m_cap_ring{};
    usize m_cap_head = 0u;
    usize m_cap_tail = 0u;
    usize m_cap_count = 0u;
};

#endif // KEEL_FREESTANDING

} // namespace keel::bare
