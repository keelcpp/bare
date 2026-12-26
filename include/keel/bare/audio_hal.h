#pragma once

#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/string.h"

namespace keel::bare {

/// Zero-allocation, RT-safe abstract audio device interface implemented by
/// built-in Intel HD Audio (`HdaAudioDevice`) and USB Audio (`UsbAudioDriverAdapter`).
class AudioDriver {
public:
    virtual ~AudioDriver() noexcept = default;

    [[nodiscard]] virtual StringRef backend_name() const noexcept = 0;
    [[nodiscard]] virtual StringRef codec_name() const noexcept = 0;
    [[nodiscard]] virtual u32 sample_rate() const noexcept = 0;
    [[nodiscard]] virtual u32 playback_channels() const noexcept = 0;
    [[nodiscard]] virtual u32 capture_channels() const noexcept = 0;
    [[nodiscard]] virtual bool is_running() const noexcept = 0;

    [[nodiscard]] virtual Error start() noexcept = 0;
    virtual void stop() noexcept = 0;

    /// Queues interleaved float32 PCM frames (`[-1.0, +1.0]`). Returns frames accepted.
    [[nodiscard]] virtual usize write_playback_f32(ArrayRef<f32> interleaved_samples) noexcept = 0;

    /// Reads captured interleaved float32 PCM frames (`[-1.0, +1.0]`). Returns frames read.
    [[nodiscard]] virtual usize read_capture_f32(MutArrayRef<f32> interleaved_samples) noexcept = 0;

    /// Non-blocking DMA / isochronous ring service safe under `NoAllocScope`.
    virtual void poll_service() noexcept {}
};

} // namespace keel::bare
