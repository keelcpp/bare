#pragma once

#include "keel/core.h"
#include "keel/ref.h"

namespace keel::bare {

enum class PixelFormat : u8 {
    Unknown = 0,
    Bgra8888 = 1,
    Rgba8888 = 2,
};

struct FramebufferInfo {
    u64 phys_base = 0u;
    u32 width = 0u;
    u32 height = 0u;
    u32 pitch_bytes = 0u;
    PixelFormat format = PixelFormat::Unknown;

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        return phys_base != 0u && width > 0u && height > 0u &&
               pitch_bytes >= width * 4u && format != PixelFormat::Unknown;
    }

    [[nodiscard]] constexpr usize byte_size() const noexcept {
        return as<usize>(pitch_bytes) * as<usize>(height);
    }

    [[nodiscard]] constexpr u32 encode_rgb(u8 r, u8 g, u8 b, u8 a = 0xFFu) const noexcept {
        if (format == PixelFormat::Rgba8888) {
            return as<u32>(r) | (as<u32>(g) << 8) | (as<u32>(b) << 16) | (as<u32>(a) << 24);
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
