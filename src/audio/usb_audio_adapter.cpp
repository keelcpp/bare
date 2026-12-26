#include "keel/bare/usb_audio_adapter.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING)

Error UsbAudioDriverAdapter::init(UsbAudioDevice& dev) noexcept {
    shutdown();
    if (!dev.is_initialized() || dev.max_output_channels() == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }

    const u32 out_ch = (dev.max_output_channels() >= 2u) ? 2u : 1u;
    const u32 in_ch = (dev.max_input_channels() >= 2u) ? 2u : dev.max_input_channels();
    static constexpr u32 kPreferredRates[3] = {48000u, 44100u, 96000u};

    bool opened = false;
    u32 chosen_rate = 48000u;
    u32 chosen_in = 0u;
    for (u32 rate : kPreferredRates) {
        UsbAudioStreamConfig cfg{};
        cfg.sample_rate = rate;
        cfg.output_channels = out_ch;
        cfg.output_first_channel = 0u;
        cfg.input_channels = in_ch;
        cfg.input_first_channel = 0u;
        cfg.prefer_high_precision = true;
        if (dev.open_stream(cfg).is_ok()) {
            opened = true;
            chosen_rate = rate;
            chosen_in = in_ch;
            break;
        }
        if (in_ch > 0u) {
            cfg.input_channels = 0u;
            if (dev.open_stream(cfg).is_ok()) {
                opened = true;
                chosen_rate = rate;
                chosen_in = 0u;
                break;
            }
        }
    }
    if (!opened) {
        return Error{ErrorCode::NotSupported, 0};
    }

    m_dev = &dev;
    m_sample_rate = chosen_rate;
    m_out_ch = out_ch;
    m_in_ch = chosen_in;
    m_pb_head = 0u;
    m_pb_tail = 0u;
    m_pb_count = 0u;
    m_cap_head = 0u;
    m_cap_tail = 0u;
    m_cap_count = 0u;
    m_running = false;
    m_initialized = true;
    return Error::ok();
}

void UsbAudioDriverAdapter::shutdown() noexcept {
    stop();
    if (m_initialized && m_dev) {
        m_dev->close_stream();
    }
    m_dev = nullptr;
    m_out_ch = 0u;
    m_in_ch = 0u;
    m_pb_head = 0u;
    m_pb_tail = 0u;
    m_pb_count = 0u;
    m_cap_head = 0u;
    m_cap_tail = 0u;
    m_cap_count = 0u;
    m_initialized = false;
}

Error UsbAudioDriverAdapter::start() noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (!m_initialized || !m_dev) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (m_running) return Error::ok();
    const Error e = m_dev->start_stream();
    if (e.is_ok()) {
        m_running = true;
    }
    return e;
}

void UsbAudioDriverAdapter::stop() noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (m_running && m_dev) {
        m_dev->stop_stream();
    }
    m_running = false;
}

usize UsbAudioDriverAdapter::write_playback_f32(ArrayRef<f32> interleaved_samples) noexcept {
    if (!m_initialized || interleaved_samples.empty()) return 0u;
    const usize frames_in = interleaved_samples.size() / kChannels;
    usize accepted = 0u;
    {
        IrqSpinLockGuard guard(m_lock);
        const usize free_frames = kRingFrames - m_pb_count;
        accepted = (frames_in < free_frames) ? frames_in : free_frames;
        for (usize f = 0u; f < accepted; ++f) {
            const usize slot = m_pb_tail * kChannels;
            m_pb_ring[slot + 0u] = interleaved_samples[f * kChannels + 0u];
            m_pb_ring[slot + 1u] = interleaved_samples[f * kChannels + 1u];
            m_pb_tail = (m_pb_tail + 1u) % kRingFrames;
            ++m_pb_count;
        }
    }
    poll_service();
    return accepted;
}

usize UsbAudioDriverAdapter::read_capture_f32(MutArrayRef<f32> interleaved_samples) noexcept {
    if (!m_initialized || m_in_ch == 0u || interleaved_samples.empty()) return 0u;
    poll_service();
    const usize frames_cap = interleaved_samples.size() / kChannels;
    IrqSpinLockGuard guard(m_lock);
    const usize to_read = (frames_cap < m_cap_count) ? frames_cap : m_cap_count;
    for (usize f = 0u; f < to_read; ++f) {
        const usize slot = m_cap_head * kChannels;
        interleaved_samples[f * kChannels + 0u] = m_cap_ring[slot + 0u];
        interleaved_samples[f * kChannels + 1u] = m_cap_ring[slot + 1u];
        m_cap_head = (m_cap_head + 1u) % kRingFrames;
        --m_cap_count;
    }
    return to_read;
}

void UsbAudioDriverAdapter::poll_service() noexcept {
    if (!m_initialized || !m_running || !m_dev) return;
    if (m_dev->is_disconnected()) {
        m_running = false;
        return;
    }

    UsbAudioPumpStatus st{};
    m_dev->service_feedback_and_clock_capture(st);

    // Zero-allocation planar scratch buffers for isochronous packet pumping.
    StaticArray<f32, kPktScratchFrames> p0{};
    StaticArray<f32, kPktScratchFrames> p1{};
    f32* out_planes[2] = {p0.data(), p1.data()};

    for (u32 iter = 0u; iter < 8u; ++iter) {
        u32 frames = m_dev->next_out_slot_frames(st);
        if (frames == 0u) break;
        if (frames > kPktScratchFrames) {
            frames = as<u32>(kPktScratchFrames);
        }
        {
            IrqSpinLockGuard guard(m_lock);
            for (u32 f = 0u; f < frames; ++f) {
                if (m_pb_count > 0u) {
                    const usize slot = m_pb_head * kChannels;
                    p0[f] = m_pb_ring[slot + 0u];
                    p1[f] = m_pb_ring[slot + 1u];
                    m_pb_head = (m_pb_head + 1u) % kRingFrames;
                    --m_pb_count;
                } else {
                    p0[f] = 0.0f;
                    p1[f] = 0.0f;
                }
            }
        }
        const f32* const_planes[2] = {out_planes[0], out_planes[1]};
        if (!m_dev->submit_out_slot(const_planes, nullptr, m_out_ch, frames, st)) {
            break;
        }
    }

    if (m_in_ch > 0u) {
        f32* in_planes[2] = {p0.data(), p1.data()};
        for (u32 iter = 0u; iter < 8u; ++iter) {
            st.in_frames = 0u;
            if (!m_dev->poll_completed_in(in_planes, nullptr, m_in_ch, as<u32>(kPktScratchFrames), st)) {
                break;
            }
            if (st.in_frames == 0u) continue;
            IrqSpinLockGuard guard(m_lock);
            for (u32 f = 0u; f < st.in_frames; ++f) {
                if (m_cap_count >= kRingFrames) break;
                const usize slot = m_cap_tail * kChannels;
                m_cap_ring[slot + 0u] = p0[f];
                m_cap_ring[slot + 1u] = (m_in_ch >= 2u) ? p1[f] : p0[f];
                m_cap_tail = (m_cap_tail + 1u) % kRingFrames;
                ++m_cap_count;
            }
        }
    }
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
