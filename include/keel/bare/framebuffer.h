#pragma once

#include "keel/core.h"
#include "keel/ref.h"

namespace keel::bare {

enum class PixelFormat : u8 {
    Unknown = 0,
    Bgra8888 = 1,
    Rgba8888 = 2,
    BitMask = 3,
};

struct FramebufferInfo {
    u64 phys_base = 0u;
    u32 width = 0u;
    u32 height = 0u;
    u32 pitch_bytes = 0u;
    PixelFormat format = PixelFormat::Unknown;
    u8 r_pos = 16u;
    u8 r_size = 8u;
    u8 g_pos = 8u;
    u8 g_size = 8u;
    u8 b_pos = 0u;
    u8 b_size = 8u;
    u8 rsvd_pos = 24u;
    u8 rsvd_size = 8u;
    u32 width_mm = 0u;
    u32 height_mm = 0u;
    u32 dpi_hint = 0u;

    [[nodiscard]] constexpr u32 effective_dpi() const noexcept {
        if (dpi_hint >= 48u && dpi_hint <= 600u) {
            return dpi_hint;
        }
        if (width > 0u && width_mm >= 50u) {
            const u32 d = (width * 254u + width_mm * 5u) / (width_mm * 10u);
            if (d < 72u) return 72u;
            if (d > 600u) return 600u;
            return d;
        }
        return 96u;
    }

    static constexpr void decode_channel_mask(u32 mask, u8& out_pos, u8& out_size) noexcept {
        if (mask == 0u) {
            out_pos = 0u;
            out_size = 0u;
            return;
        }
        u8 pos = 0u;
        while ((mask & 1u) == 0u) {
            mask >>= 1u;
            ++pos;
        }
        u8 size = 0u;
        while ((mask & 1u) != 0u && size < 32u) {
            mask >>= 1u;
            ++size;
        }
        out_pos = pos;
        out_size = size;
    }

    constexpr bool configure_bitmasks(u32 r_mask,
                                      u32 g_mask,
                                      u32 b_mask,
                                      u32 rsvd_mask = 0u) noexcept {
        if ((r_mask | g_mask | b_mask) == 0u) {
            format = PixelFormat::Unknown;
            return false;
        }
        decode_channel_mask(r_mask, r_pos, r_size);
        decode_channel_mask(g_mask, g_pos, g_size);
        decode_channel_mask(b_mask, b_pos, b_size);
        decode_channel_mask(rsvd_mask, rsvd_pos, rsvd_size);
        format = PixelFormat::BitMask;
        return true;
    }

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        return phys_base != 0u && width > 0u && height > 0u &&
               pitch_bytes >= width * 4u && format != PixelFormat::Unknown;
    }

    [[nodiscard]] constexpr usize byte_size() const noexcept {
        return as<usize>(pitch_bytes) * as<usize>(height);
    }

    [[nodiscard]] static constexpr u32 scale_channel(u8 v, u8 pos, u8 size) noexcept {
        if (size == 0u) return 0u;
        const u32 max_v = (size >= 32u) ? Limits<u32>::kMax : ((u32{1} << size) - 1u);
        const u32 scaled = (as<u32>(v) * max_v + 127u) / 255u;
        return scaled << pos;
    }

    [[nodiscard]] constexpr u32 encode_rgb(u8 r, u8 g, u8 b, u8 a = 0xFFu) const noexcept {
        if (format == PixelFormat::Rgba8888) {
            return as<u32>(r) | (as<u32>(g) << 8) | (as<u32>(b) << 16) | (as<u32>(a) << 24);
        }
        if (format == PixelFormat::BitMask) {
            return scale_channel(r, r_pos, r_size) |
                   scale_channel(g, g_pos, g_size) |
                   scale_channel(b, b_pos, b_size) |
                   scale_channel(a, rsvd_pos, rsvd_size);
        }
        return as<u32>(b) | (as<u32>(g) << 8) | (as<u32>(r) << 16) | (as<u32>(a) << 24);
    }

    void put_pixel(MutByteRef mapped, u32 x, u32 y, u32 encoded_pixel) const noexcept {
        if (x >= width || y >= height) return;
        const usize offset = as<usize>(y) * as<usize>(pitch_bytes) + as<usize>(x) * 4u;
        if (offset + 4u > mapped.size()) return;
        u8* dst = mapped.data() + offset;
        dst[0] = as<u8>(encoded_pixel & 0xFFu);
        dst[1] = as<u8>((encoded_pixel >> 8) & 0xFFu);
        dst[2] = as<u8>((encoded_pixel >> 16) & 0xFFu);
        dst[3] = as<u8>((encoded_pixel >> 24) & 0xFFu);
    }

    void fill_rect(MutByteRef mapped, u32 x, u32 y, u32 w, u32 h, u32 encoded_pixel) const noexcept {
        if (x >= width || y >= height || w == 0u || h == 0u) return;
        const u32 max_x = (w > width - x) ? width : (x + w);
        const u32 max_y = (h > height - y) ? height : (y + h);
        for (u32 py = y; py < max_y; ++py) {
            const usize row_off = as<usize>(py) * as<usize>(pitch_bytes);
            for (u32 px = x; px < max_x; ++px) {
                const usize offset = row_off + as<usize>(px) * 4u;
                if (offset + 4u > mapped.size()) return;
                u8* dst = mapped.data() + offset;
                dst[0] = as<u8>(encoded_pixel & 0xFFu);
                dst[1] = as<u8>((encoded_pixel >> 8) & 0xFFu);
                dst[2] = as<u8>((encoded_pixel >> 16) & 0xFFu);
                dst[3] = as<u8>((encoded_pixel >> 24) & 0xFFu);
            }
        }
    }
};

} // namespace keel::bare
