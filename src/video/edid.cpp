#include "keel/bare/edid.h"

namespace keel::bare {

namespace {

[[nodiscard]] constexpr bool is_ws(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

[[nodiscard]] constexpr bool is_dec_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] u32 parse_u32_span(StringRef s, usize& pos) noexcept {
    u32 val = 0u;
    bool any = false;
    while (pos < s.size() && is_dec_digit(s[pos])) {
        any = true;
        const u32 d = as<u32>(s[pos] - '0');
        if (val <= 100000u) {
            val = val * 10u + d;
        }
        ++pos;
    }
    return any ? val : 0u;
}

} // namespace

Result<EdidInfo> parse_edid(ByteRef raw_edid) noexcept {
    if (raw_edid.size() < 128u || !raw_edid.data()) {
        return Error{ErrorCode::InvalidData, 0};
    }

    static constexpr u8 kEdidHeader[8] = {
        0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u,
    };
    const u8* b = raw_edid.data();
    for (usize i = 0u; i < 8u; ++i) {
        if (b[i] != kEdidHeader[i]) {
            return Error{ErrorCode::InvalidData, 0};
        }
    }

    u32 sum = 0u;
    for (usize i = 0u; i < 128u; ++i) {
        sum += as<u32>(b[i]);
    }
    if ((sum & 0xFFu) != 0u) {
        return Error{ErrorCode::InvalidData, 0};
    }

    EdidInfo out{};

    // Fallback physical screen size in cm (EDID 1.4: zero in either byte means aspect ratio, not cm).
    const u32 cm_w_mm = (b[21] > 0u && b[22] > 0u) ? (as<u32>(b[21]) * 10u) : 0u;
    const u32 cm_h_mm = (b[21] > 0u && b[22] > 0u) ? (as<u32>(b[22]) * 10u) : 0u;

    static constexpr usize kDescOffsets[4] = {54u, 72u, 90u, 108u};
    for (usize off : kDescOffsets) {
        const u8* d = b + off;
        if (d[0] == 0u && d[1] == 0u) {
            continue;
        }
        const u32 h_active = as<u32>(d[2]) | ((as<u32>(d[4]) >> 4u) << 8u);
        const u32 v_active = as<u32>(d[5]) | ((as<u32>(d[7]) >> 4u) << 8u);
        const u32 h_mm = as<u32>(d[12]) | ((as<u32>(d[14]) >> 4u) << 8u);
        const u32 v_mm = as<u32>(d[13]) | ((as<u32>(d[14]) & 0x0Fu) << 8u);
        if (h_active >= 320u && v_active >= 240u && out.preferred_width == 0u) {
            out.preferred_width = h_active;
            out.preferred_height = v_active;
            if (h_mm >= 50u && v_mm >= 30u) {
                out.width_mm = h_mm;
                out.height_mm = v_mm;
            }
        }
    }

    if (out.width_mm == 0u && cm_w_mm >= 50u && cm_h_mm >= 30u) {
        out.width_mm = cm_w_mm;
        out.height_mm = cm_h_mm;
    }

    return out;
}

BootVideoOverride parse_boot_video_cmdline(StringRef cmdline) noexcept {
    BootVideoOverride out{};
    usize i = 0u;
    while (i < cmdline.size()) {
        while (i < cmdline.size() && is_ws(cmdline[i])) {
            ++i;
        }
        const usize start = i;
        while (i < cmdline.size() && !is_ws(cmdline[i])) {
            ++i;
        }
        if (i <= start) {
            break;
        }
        const StringRef tok(cmdline.data() + start, i - start);
        StringRef spec{};
        if (tok.starts_with("video=")) {
            spec = StringRef(tok.data() + 6u, tok.size() - 6u);
        } else if (tok.starts_with("keel.video=")) {
            spec = StringRef(tok.data() + 11u, tok.size() - 11u);
        } else {
            continue;
        }

        usize p = 0u;
        const u32 w = parse_u32_span(spec, p);
        if (w == 0u || p >= spec.size() || (spec[p] != 'x' && spec[p] != 'X')) {
            continue;
        }
        ++p;
        const u32 h = parse_u32_span(spec, p);
        if (w < 320u || w > 8192u || h < 240u || h > 8192u) {
            continue;
        }

        u32 dpi = out.dpi;
        if (p < spec.size() && spec[p] == '@') {
            ++p;
            const u32 parsed_dpi = parse_u32_span(spec, p);
            if (p < spec.size()) {
                const StringRef tail(spec.data() + p, spec.size() - p);
                if (tail != "dpi" && tail != "DPI") {
                    continue;
                }
            }
            if (parsed_dpi >= 48u && parsed_dpi <= 600u) {
                dpi = parsed_dpi;
            }
        } else if (p < spec.size()) {
            continue;
        }

        out.has_resolution = true;
        out.width = w;
        out.height = h;
        out.dpi = dpi;
    }
    return out;
}

} // namespace keel::bare
