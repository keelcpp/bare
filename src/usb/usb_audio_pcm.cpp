#include "keel/bare/usb_audio.h"
#include "keel/math.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

[[nodiscard]] inline i32 clamp_i32(f64 v, f64 lo, f64 hi) noexcept {
    if (is_nan(v)) return 0;
    if (v <= lo) return as<i32>(lo);
    if (v >= hi) return as<i32>(hi);
    return round_i32(v);
}

[[nodiscard]] inline i64 clamp_i64(f64 v, f64 lo, f64 hi) noexcept {
    if (is_nan(v)) return 0;
    if (v <= lo) return as<i64>(lo);
    if (v >= hi) return as<i64>(hi);
    return round_i64(v);
}

inline void write_pcm_sample(u8* dst, UsbAudioPcmFormat fmt, f64 sample) noexcept {
    switch (fmt) {
    case UsbAudioPcmFormat::U8: {
        const i32 q = clamp_i32(sample * 128.0 + 128.0, 0.0, 255.0);
        dst[0] = as<u8>(q);
        return;
    }
    case UsbAudioPcmFormat::S8: {
        const i32 q = clamp_i32(sample * 128.0, -128.0, 127.0);
        dst[0] = as<u8>(as<i8>(q));
        return;
    }
    case UsbAudioPcmFormat::S16Le: {
        const i32 q = clamp_i32(sample * 32768.0, -32768.0, 32767.0);
        const u16 u = as<u16>(as<i16>(q));
        dst[0] = as<u8>(u & 0xFFu);
        dst[1] = as<u8>((u >> 8) & 0xFFu);
        return;
    }
    case UsbAudioPcmFormat::S24Le3: {
        const i32 q = clamp_i32(sample * 8388608.0, -8388608.0, 8388607.0);
        const u32 u = as<u32>(q);
        dst[0] = as<u8>(u & 0xFFu);
        dst[1] = as<u8>((u >> 8) & 0xFFu);
        dst[2] = as<u8>((u >> 16) & 0xFFu);
        return;
    }
    case UsbAudioPcmFormat::S24In32Le: {
        // MSB-aligned signed 24-bit in 32-bit LE container: bits [31:8] = sample24, bits [7:0] = 0.
        const i32 q = clamp_i32(sample * 8388608.0, -8388608.0, 8388607.0);
        const u32 u = as<u32>(q) << 8;
        dst[0] = 0u;
        dst[1] = as<u8>((u >> 8) & 0xFFu);
        dst[2] = as<u8>((u >> 16) & 0xFFu);
        dst[3] = as<u8>((u >> 24) & 0xFFu);
        return;
    }
    case UsbAudioPcmFormat::S32Le: {
        const i64 q = clamp_i64(sample * 2147483648.0, -2147483648.0, 2147483647.0);
        const u32 u = as<u32>(as<i32>(q));
        dst[0] = as<u8>(u & 0xFFu);
        dst[1] = as<u8>((u >> 8) & 0xFFu);
        dst[2] = as<u8>((u >> 16) & 0xFFu);
        dst[3] = as<u8>((u >> 24) & 0xFFu);
        return;
    }
    case UsbAudioPcmFormat::F32Le: {
        const f32 v = as<f32>(sample);
        mem_copy(dst, &v, sizeof(v));
        return;
    }
    case UsbAudioPcmFormat::Unknown:
        return;
    }
}

[[nodiscard]] inline f64 read_pcm_sample(const u8* src, UsbAudioPcmFormat fmt) noexcept {
    switch (fmt) {
    case UsbAudioPcmFormat::U8:
        return (as<f64>(src[0]) - 128.0) * (1.0 / 128.0);
    case UsbAudioPcmFormat::S8:
        return as<f64>(as<i8>(src[0])) * (1.0 / 128.0);
    case UsbAudioPcmFormat::S16Le: {
        const u16 u = as<u16>(as<u32>(src[0]) | (as<u32>(src[1]) << 8));
        return as<f64>(as<i16>(u)) * (1.0 / 32768.0);
    }
    case UsbAudioPcmFormat::S24Le3: {
        u32 u = as<u32>(src[0]) | (as<u32>(src[1]) << 8) | (as<u32>(src[2]) << 16);
        if ((u & 0x00800000u) != 0u) u |= 0xFF000000u;
        return as<f64>(as<i32>(u)) * (1.0 / 8388608.0);
    }
    case UsbAudioPcmFormat::S24In32Le: {
        // MSB-aligned signed 24-bit in 32-bit LE container -> arithmetic shift right by 8.
        const u32 u = as<u32>(src[0]) | (as<u32>(src[1]) << 8) |
                      (as<u32>(src[2]) << 16) | (as<u32>(src[3]) << 24);
        const i32 v24 = as<i32>(u) >> 8;
        return as<f64>(v24) * (1.0 / 8388608.0);
    }
    case UsbAudioPcmFormat::S32Le: {
        const u32 u = as<u32>(src[0]) | (as<u32>(src[1]) << 8) |
                      (as<u32>(src[2]) << 16) | (as<u32>(src[3]) << 24);
        return as<f64>(as<i32>(u)) * (1.0 / 2147483648.0);
    }
    case UsbAudioPcmFormat::F32Le: {
        f32 v = 0.0f;
        mem_copy(&v, src, sizeof(v));
        return as<f64>(v);
    }
    case UsbAudioPcmFormat::Unknown:
        return 0.0;
    }
    return 0.0;
}

template <typename SampleT>
void pack_from_planar_t(const SampleT* const* src_planes,
                        u32 user_channels,
                        u32 hw_first_channel,
                        u32 hw_channels,
                        u32 frames,
                        UsbAudioPcmFormat dst_fmt,
                        MutByteRef dst_bytes) noexcept {
    const usize subslot = as<usize>(usb_audio_subslot_bytes(dst_fmt));
    if (subslot == 0u || hw_channels == 0u || frames == 0u || dst_bytes.empty()) {
        return;
    }
    const usize frame_bytes = as<usize>(hw_channels) * subslot;
    const usize total_bytes = as<usize>(frames) * frame_bytes;
    if (dst_bytes.size() < total_bytes) {
        return;
    }
    u8* base = dst_bytes.data();
    for (u32 f = 0u; f < frames; ++f) {
        u8* row = base + as<usize>(f) * frame_bytes;
        for (u32 hc = 0u; hc < hw_channels; ++hc) {
            f64 sample = 0.0;
            if (src_planes && hc >= hw_first_channel && (hc - hw_first_channel) < user_channels) {
                const u32 uc = hc - hw_first_channel;
                if (src_planes[uc]) {
                    sample = as<f64>(src_planes[uc][f]);
                }
            }
            write_pcm_sample(row + as<usize>(hc) * subslot, dst_fmt, sample);
        }
    }
}

template <typename SampleT>
void unpack_to_planar_t(ByteRef src_bytes,
                        UsbAudioPcmFormat src_fmt,
                        u32 hw_channels,
                        u32 hw_first_channel,
                        u32 user_channels,
                        u32 frames,
                        SampleT* const* dst_planes) noexcept {
    const usize subslot = as<usize>(usb_audio_subslot_bytes(src_fmt));
    if (subslot == 0u || hw_channels == 0u || user_channels == 0u || frames == 0u || !dst_planes) {
        return;
    }
    const usize frame_bytes = as<usize>(hw_channels) * subslot;
    const usize avail_frames = src_bytes.size() / frame_bytes;
    const u32 eff_frames = (as<usize>(frames) <= avail_frames) ? frames : as<u32>(avail_frames);
    const u8* base = src_bytes.data();
    for (u32 f = 0u; f < eff_frames; ++f) {
        const u8* row = base + as<usize>(f) * frame_bytes;
        for (u32 uc = 0u; uc < user_channels; ++uc) {
            const u32 hc = hw_first_channel + uc;
            if (!dst_planes[uc]) continue;
            if (hc < hw_channels) {
                dst_planes[uc][f] = as<SampleT>(read_pcm_sample(row + as<usize>(hc) * subslot, src_fmt));
            } else {
                dst_planes[uc][f] = SampleT{0};
            }
        }
    }
    for (u32 f = eff_frames; f < frames; ++f) {
        for (u32 uc = 0u; uc < user_channels; ++uc) {
            if (dst_planes[uc]) dst_planes[uc][f] = SampleT{0};
        }
    }
}

} // namespace

void usb_audio_pack_from_f32_planar(const f32* const* src_planes,
                                    u32 user_channels,
                                    u32 hw_first_channel,
                                    u32 hw_channels,
                                    u32 frames,
                                    UsbAudioPcmFormat dst_fmt,
                                    MutByteRef dst_bytes) noexcept {
    pack_from_planar_t<f32>(src_planes, user_channels, hw_first_channel, hw_channels, frames, dst_fmt, dst_bytes);
}

void usb_audio_unpack_to_f32_planar(ByteRef src_bytes,
                                    UsbAudioPcmFormat src_fmt,
                                    u32 hw_channels,
                                    u32 hw_first_channel,
                                    u32 user_channels,
                                    u32 frames,
                                    f32* const* dst_planes) noexcept {
    unpack_to_planar_t<f32>(src_bytes, src_fmt, hw_channels, hw_first_channel, user_channels, frames, dst_planes);
}

void usb_audio_pack_from_f64_planar(const f64* const* src_planes,
                                    u32 user_channels,
                                    u32 hw_first_channel,
                                    u32 hw_channels,
                                    u32 frames,
                                    UsbAudioPcmFormat dst_fmt,
                                    MutByteRef dst_bytes) noexcept {
    pack_from_planar_t<f64>(src_planes, user_channels, hw_first_channel, hw_channels, frames, dst_fmt, dst_bytes);
}

void usb_audio_unpack_to_f64_planar(ByteRef src_bytes,
                                    UsbAudioPcmFormat src_fmt,
                                    u32 hw_channels,
                                    u32 hw_first_channel,
                                    u32 user_channels,
                                    u32 frames,
                                    f64* const* dst_planes) noexcept {
    unpack_to_planar_t<f64>(src_bytes, src_fmt, hw_channels, hw_first_channel, user_channels, frames, dst_planes);
}

} // namespace keel::bare
