#pragma once

#include "keel/core.h"
#include "keel/ref.h"
#include "keel/static_array.h"

namespace keel::bare {

namespace detail {

[[nodiscard]] constexpr StaticArray<u32, 256> make_crc32_table() noexcept {
    StaticArray<u32, 256> table{};
    for (u32 i = 0u; i < 256u; ++i) {
        u32 c = i;
        for (u32 k = 0u; k < 8u; ++k) {
            c = ((c & 1u) != 0u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        table[i] = c;
    }
    return table;
}

inline constexpr StaticArray<u32, 256> kCrc32Table = make_crc32_table();

} // namespace detail

// Computes IEEE 802.3 CRC-32 (polynomial 0xEDB88320, reflected) over `data`.
[[nodiscard]] constexpr u32 crc32_ieee(ByteRef data, u32 initial = 0u) noexcept {
    u32 crc = ~initial;
    for (usize i = 0u; i < data.size(); ++i) {
        const u32 idx = (crc ^ as<u32>(data[i])) & 0xFFu;
        crc = detail::kCrc32Table[idx] ^ (crc >> 8);
    }
    return ~crc;
}

} // namespace keel::bare
