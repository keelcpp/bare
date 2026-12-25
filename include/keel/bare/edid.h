#pragma once

#include "keel/core.h"
#include "keel/ref.h"
#include "keel/result.h"

namespace keel::bare {

struct EdidInfo {
    u32 preferred_width = 0u;
    u32 preferred_height = 0u;
    u32 width_mm = 0u;
    u32 height_mm = 0u;

    [[nodiscard]] constexpr u32 computed_dpi() const noexcept {
        if (preferred_width == 0u || width_mm < 50u) return 0u;
        const u32 d = (preferred_width * 254u + width_mm * 5u) / (width_mm * 10u);
        if (d < 72u) return 72u;
        if (d > 600u) return 600u;
        return d;
    }
};

struct BootVideoOverride {
    bool has_resolution = false;
    u32 width = 0u;
    u32 height = 0u;
    u32 dpi = 0u;
};

/// Parses a 128+ byte VESA EDID 1.3/1.4 block (validating header and 128-byte modulo-256 checksum).
[[nodiscard]] Result<EdidInfo> parse_edid(ByteRef raw_edid) noexcept;

/// Parses `video=<W>x<H>[@<DPI>[dpi]]` (or `keel.video=...`) from a space-separated kernel command line.
[[nodiscard]] BootVideoOverride parse_boot_video_cmdline(StringRef cmdline) noexcept;

} // namespace keel::bare
