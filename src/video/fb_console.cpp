#include "keel/bare/fb_console.h"
#include "keel/bare/dma.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr u32 kAnsiPalette16[16] = {
    0x0012161Eu, // 0 black
    0x00BF616Au, // 1 red
    0x00A3BE8Cu, // 2 green
    0x00EBCB8Bu, // 3 yellow
    0x005E81ACu, // 4 blue
    0x00B48EADu, // 5 magenta
    0x0088C0D0u, // 6 cyan
    0x00D8DEE9u, // 7 white
    0x004C566Au, // 8 bright black
    0x00D57780u, // 9 bright red
    0x00B5D19Fu, // 10 bright green
    0x00F4DAA0u, // 11 bright yellow
    0x0081A1C1u, // 12 bright blue
    0x00C8A4C2u, // 13 bright magenta
    0x009AD2E0u, // 14 bright cyan
    0x00ECEFF4u, // 15 bright white
};

[[nodiscard]] u32 blend_rgb(u32 bg_rgb, u32 fg_rgb, u8 alpha) noexcept {
    if (alpha == 0u) return bg_rgb;
    if (alpha == 255u) return fg_rgb;
    const u32 a = as<u32>(alpha);
    const u32 ia = 255u - a;
    const u32 br = (bg_rgb >> 16) & 0xFFu;
    const u32 bg = (bg_rgb >> 8) & 0xFFu;
    const u32 bb = bg_rgb & 0xFFu;
    const u32 fr = (fg_rgb >> 16) & 0xFFu;
    const u32 fg = (fg_rgb >> 8) & 0xFFu;
    const u32 fb = fg_rgb & 0xFFu;
    const u32 rr = (fr * a + br * ia + 127u) / 255u;
    const u32 rg = (fg * a + bg * ia + 127u) / 255u;
    const u32 rb = (fb * a + bb * ia + 127u) / 255u;
    return (rr << 16) | (rg << 8) | rb;
}

void sort_entries(Array<FbAtlasEntry>& entries) noexcept {
    for (usize i = 0u; i < entries.size(); ++i) {
        for (usize j = i + 1u; j < entries.size(); ++j) {
            if (entries[j].codepoint < entries[i].codepoint) {
                const FbAtlasEntry tmp = entries[i];
                entries[i] = entries[j];
                entries[j] = tmp;
            }
        }
    }
}

void write_row_wc(u8* dst, const u32* src, usize pixel_count) noexcept {
    const usize total_bytes = pixel_count * 4u;
    usize off = 0u;
    if ((reinterpret_cast<usize>(dst) & 7u) == 0u &&
        (reinterpret_cast<usize>(src) & 7u) == 0u) {
        auto* dst64 = reinterpret_cast<volatile u64*>(dst);
        const usize qwords = total_bytes / 8u;
        for (usize i = 0u; i < qwords; ++i) {
            u64 word = 0u;
            mem_copy(&word, src + i * 2u, sizeof(u64));
            dst64[i] = word;
        }
        off = qwords * 8u;
    }
    if (off < total_bytes) {
        const usize p_start = off / 4u;
        auto* dst32 = reinterpret_cast<volatile u32*>(dst);
        for (usize i = p_start; i < pixel_count; ++i) {
            dst32[i] = src[i];
        }
    }
}

} // namespace

Result<FbGlyphAtlas> FbGlyphAtlas::build_from_callback(
    u32 cell_w,
    u32 cell_h,
    u32 baseline_y,
    ArrayRef<u32> extra_codepoints,
    FunctionRef<void(u32 codepoint, MutByteRef cell_out)> raster_cb,
    Allocator* alloc
) {
    if (cell_w == 0u || cell_h == 0u || cell_w > 64u || cell_h > 96u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    Allocator* use_alloc = alloc ? alloc : default_allocator();
    FbGlyphAtlas atlas;
    atlas.m_cell_w = cell_w;
    atlas.m_cell_h = cell_h;
    atlas.m_baseline_y = baseline_y;
    atlas.m_ascii_slots.fill(0u);
    atlas.m_unicode_slots = Array<FbAtlasEntry>(use_alloc);
    atlas.m_pixels = Array<u8>(use_alloc);

    // Slot 0 = blank space; slots 1..95 = printable ASCII 0x21..0x7E.
    const usize cell_bytes = as<usize>(cell_w) * as<usize>(cell_h);
    u32 next_slot = 1u;
    for (u32 cp = 0x21u; cp <= 0x7Eu; ++cp) {
        atlas.m_ascii_slots[cp] = next_slot++;
    }

    // Deduplicate and register non-ASCII Unicode codepoints.
    for (usize i = 0u; i < extra_codepoints.size(); ++i) {
        const u32 cp = extra_codepoints[i];
        if (cp < 128u) continue;
        bool dup = false;
        for (usize j = 0u; j < atlas.m_unicode_slots.size(); ++j) {
            if (atlas.m_unicode_slots[j].codepoint == cp) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        const u32 slot = next_slot++;
        if (cp == 0xFFFDu) {
            atlas.m_fallback_slot = slot;
        }
        atlas.m_unicode_slots.push_back(FbAtlasEntry{cp, slot});
    }
    sort_entries(atlas.m_unicode_slots);

    if (atlas.m_fallback_slot == 0u) {
        atlas.m_fallback_slot = atlas.m_ascii_slots[u32{'?'}];
    }

    atlas.m_slot_count = next_slot;
    atlas.m_pixels.resize(as<usize>(next_slot) * cell_bytes, u8{0});

    for (u32 cp = 0x21u; cp <= 0x7Eu; ++cp) {
        const u32 slot = atlas.m_ascii_slots[cp];
        u8* dst = atlas.m_pixels.data() + as<usize>(slot) * cell_bytes;
        raster_cb(cp, MutByteRef(dst, cell_bytes));
    }
    for (usize i = 0u; i < atlas.m_unicode_slots.size(); ++i) {
        const FbAtlasEntry& ent = atlas.m_unicode_slots[i];
        u8* dst = atlas.m_pixels.data() + as<usize>(ent.slot) * cell_bytes;
        raster_cb(ent.codepoint, MutByteRef(dst, cell_bytes));
    }
    return atlas;
}

ByteRef FbGlyphAtlas::lookup_glyph(u32 codepoint) const noexcept {
    if (!is_valid()) return {};
    u32 slot = m_fallback_slot;
    if (codepoint < 128u) {
        slot = m_ascii_slots[codepoint];
    } else if (!m_unicode_slots.empty()) {
        usize lo = 0u;
        usize hi = m_unicode_slots.size();
        while (lo < hi) {
            const usize mid = lo + (hi - lo) / 2u;
            const u32 mid_cp = m_unicode_slots[mid].codepoint;
            if (mid_cp == codepoint) {
                slot = m_unicode_slots[mid].slot;
                break;
            }
            if (mid_cp < codepoint) {
                lo = mid + 1u;
            } else {
                hi = mid;
            }
        }
    }
    if (slot >= m_slot_count) {
        slot = 0u;
    }
    const usize cell_bytes = as<usize>(m_cell_w) * as<usize>(m_cell_h);
    return ByteRef(m_pixels.data() + as<usize>(slot) * cell_bytes, cell_bytes);
}

Error FramebufferConsole::init(const FramebufferInfo& fb_info,
                               MutByteRef vram_wc_mapped,
                               FbGlyphAtlas atlas,
                               Allocator* alloc) {
    if (!fb_info.is_valid() || !atlas.is_valid() ||
        vram_wc_mapped.data() == nullptr || vram_wc_mapped.size() < fb_info.byte_size()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u32 cols = fb_info.width / atlas.cell_w();
    const u32 rows = fb_info.height / atlas.cell_h();
    if (cols == 0u || rows == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    Allocator* use_alloc = alloc ? alloc : default_allocator();
    IrqSpinLockGuard guard(m_lock);
    m_fb = fb_info;
    m_vram = vram_wc_mapped;
    m_atlas = keel::move(atlas);
    m_cols = cols;
    m_rows = rows;
    m_cursor_col = 0u;
    m_cursor_row = 0u;
    m_cursor_visible = true;
    m_cur_fg = m_default_fg;
    m_cur_bg = m_default_bg;
    m_bold = false;
    m_reverse = false;
    m_utf8_cp = 0u;
    m_utf8_rem = 0u;
    m_utf8_min = 0u;
    m_esc_state = EscState::None;
    m_flush_count = 0u;
    m_dirty_rows_flushed = 0u;
    m_margin_dirty = true;

    m_cells = Array<FbCell>(use_alloc);
    m_cells.resize(as<usize>(cols) * as<usize>(rows), FbCell{u32{' '}, m_default_fg, m_default_bg});
    m_row_dirty = Array<u8>(use_alloc);
    m_row_dirty.resize(as<usize>(rows), u8{1});
    m_row_staging = Array<u32>(use_alloc);
    m_row_staging.resize(as<usize>(fb_info.width) * as<usize>(m_atlas.cell_h()), u32{0});
    m_initialized = true;
    return Error::ok();
}

void FramebufferConsole::shutdown() noexcept {
    IrqSpinLockGuard guard(m_lock);
    m_initialized = false;
    m_vram = {};
    m_cols = 0u;
    m_rows = 0u;
    m_cells.clear();
    m_cells.shrink_to_fit();
    m_row_dirty.clear();
    m_row_dirty.shrink_to_fit();
    m_row_staging.clear();
    m_row_staging.shrink_to_fit();
    m_atlas = FbGlyphAtlas{};
}

bool FramebufferConsole::has_dirty_rows() const noexcept {
    IrqSpinLockGuard guard(m_lock);
    for (usize r = 0u; r < m_row_dirty.size(); ++r) {
        if (m_row_dirty[r] != 0u) return true;
    }
    return false;
}

void FramebufferConsole::set_colors(u32 fg_rgb, u32 bg_rgb) noexcept {
    IrqSpinLockGuard guard(m_lock);
    m_default_fg = fg_rgb & 0x00FFFFFFu;
    m_default_bg = bg_rgb & 0x00FFFFFFu;
    m_cur_fg = m_default_fg;
    m_cur_bg = m_default_bg;
}

void FramebufferConsole::set_cursor_visible(bool visible) noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (m_cursor_visible != visible) {
        m_cursor_visible = visible;
        mark_row_dirty_locked(m_cursor_row);
    }
}

void FramebufferConsole::clear() noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (!m_initialized) return;
    const FbCell blank{u32{' '}, effective_fg_locked(), effective_bg_locked()};
    for (usize i = 0u; i < m_cells.size(); ++i) {
        m_cells[i] = blank;
    }
    for (usize r = 0u; r < m_row_dirty.size(); ++r) {
        m_row_dirty[r] = 1u;
    }
    m_margin_dirty = true;
    m_cursor_col = 0u;
    m_cursor_row = 0u;
}

void FramebufferConsole::mark_row_dirty_locked(u32 row) noexcept {
    if (row < m_rows) {
        m_row_dirty[as<usize>(row)] = 1u;
    }
}

u32 FramebufferConsole::effective_fg_locked() const noexcept {
    return m_reverse ? m_cur_bg : m_cur_fg;
}

u32 FramebufferConsole::effective_bg_locked() const noexcept {
    return m_reverse ? m_cur_fg : m_cur_bg;
}

void FramebufferConsole::reset_sgr_locked() noexcept {
    m_cur_fg = m_default_fg;
    m_cur_bg = m_default_bg;
    m_bold = false;
    m_reverse = false;
}

void FramebufferConsole::apply_sgr_locked() noexcept {
    if (m_csi_param_count == 0u) {
        reset_sgr_locked();
        return;
    }
    usize i = 0u;
    while (i < m_csi_param_count) {
        const u32 p = m_csi_params[i++];
        if (p == 0u) {
            reset_sgr_locked();
        } else if (p == 1u) {
            m_bold = true;
        } else if (p == 7u) {
            m_reverse = true;
        } else if (p == 22u) {
            m_bold = false;
        } else if (p == 27u) {
            m_reverse = false;
        } else if (p >= 30u && p <= 37u) {
            m_cur_fg = kAnsiPalette16[(p - 30u) + (m_bold ? 8u : 0u)];
        } else if (p >= 90u && p <= 97u) {
            m_cur_fg = kAnsiPalette16[8u + (p - 90u)];
        } else if (p == 39u) {
            m_cur_fg = m_default_fg;
        } else if (p >= 40u && p <= 47u) {
            m_cur_bg = kAnsiPalette16[p - 40u];
        } else if (p >= 100u && p <= 107u) {
            m_cur_bg = kAnsiPalette16[8u + (p - 100u)];
        } else if (p == 49u) {
            m_cur_bg = m_default_bg;
        } else if ((p == 38u || p == 48u) && i + 3u < m_csi_param_count && m_csi_params[i] == 2u) {
            const u32 r = m_csi_params[i + 1u] & 0xFFu;
            const u32 g = m_csi_params[i + 2u] & 0xFFu;
            const u32 b = m_csi_params[i + 3u] & 0xFFu;
            const u32 rgb = (r << 16) | (g << 8) | b;
            if (p == 38u) {
                m_cur_fg = rgb;
            } else {
                m_cur_bg = rgb;
            }
            i += 4u;
        }
    }
}

void FramebufferConsole::handle_csi_locked(char final_byte) noexcept {
    if (m_csi_has_digits && m_csi_param_count < m_csi_params.size()) {
        ++m_csi_param_count;
    }
    const u32 p0 = (m_csi_param_count >= 1u) ? m_csi_params[0] : 0u;
    const u32 p1 = (m_csi_param_count >= 2u) ? m_csi_params[1] : 0u;

    if (m_csi_private) {
        if (p0 == 25u) {
            if (final_byte == 'l') {
                m_cursor_visible = false;
                mark_row_dirty_locked(m_cursor_row);
            } else if (final_byte == 'h') {
                m_cursor_visible = true;
                mark_row_dirty_locked(m_cursor_row);
            }
        }
        return;
    }

    switch (final_byte) {
    case 'm':
        apply_sgr_locked();
        break;
    case 'J':
        if (p0 == 2u) {
            const FbCell blank{u32{' '}, effective_fg_locked(), effective_bg_locked()};
            for (usize i = 0u; i < m_cells.size(); ++i) m_cells[i] = blank;
            for (usize r = 0u; r < m_row_dirty.size(); ++r) m_row_dirty[r] = 1u;
            m_margin_dirty = true;
            m_cursor_col = 0u;
            m_cursor_row = 0u;
        }
        break;
    case 'K': {
        const FbCell blank{u32{' '}, effective_fg_locked(), effective_bg_locked()};
        const usize row_base = as<usize>(m_cursor_row) * as<usize>(m_cols);
        for (u32 c = m_cursor_col; c < m_cols; ++c) {
            m_cells[row_base + as<usize>(c)] = blank;
        }
        mark_row_dirty_locked(m_cursor_row);
        break;
    }
    case 'H':
    case 'f': {
        mark_row_dirty_locked(m_cursor_row);
        const u32 row1 = (p0 == 0u) ? 1u : p0;
        const u32 col1 = (p1 == 0u) ? 1u : p1;
        m_cursor_row = (row1 - 1u < m_rows) ? (row1 - 1u) : (m_rows - 1u);
        m_cursor_col = (col1 - 1u < m_cols) ? (col1 - 1u) : (m_cols - 1u);
        mark_row_dirty_locked(m_cursor_row);
        break;
    }
    case 'A': {
        const u32 n = (p0 == 0u) ? 1u : p0;
        mark_row_dirty_locked(m_cursor_row);
        m_cursor_row = (n >= m_cursor_row) ? 0u : (m_cursor_row - n);
        mark_row_dirty_locked(m_cursor_row);
        break;
    }
    case 'B': {
        const u32 n = (p0 == 0u) ? 1u : p0;
        mark_row_dirty_locked(m_cursor_row);
        m_cursor_row = (m_cursor_row + n < m_rows) ? (m_cursor_row + n) : (m_rows - 1u);
        mark_row_dirty_locked(m_cursor_row);
        break;
    }
    case 'C': {
        const u32 n = (p0 == 0u) ? 1u : p0;
        m_cursor_col = (m_cursor_col + n < m_cols) ? (m_cursor_col + n) : (m_cols - 1u);
        mark_row_dirty_locked(m_cursor_row);
        break;
    }
    case 'D': {
        const u32 n = (p0 == 0u) ? 1u : p0;
        m_cursor_col = (n >= m_cursor_col) ? 0u : (m_cursor_col - n);
        mark_row_dirty_locked(m_cursor_row);
        break;
    }
    default:
        break;
    }
}

void FramebufferConsole::scroll_up_locked() noexcept {
    if (m_rows <= 1u) return;
    const usize row_cells = as<usize>(m_cols);
    mem_move(m_cells.data(),
             m_cells.data() + row_cells,
             row_cells * as<usize>(m_rows - 1u) * sizeof(FbCell));
    const FbCell blank{u32{' '}, m_default_fg, m_default_bg};
    const usize last_base = as<usize>(m_rows - 1u) * row_cells;
    for (usize c = 0u; c < row_cells; ++c) {
        m_cells[last_base + c] = blank;
    }
    for (usize r = 0u; r < m_row_dirty.size(); ++r) {
        m_row_dirty[r] = 1u;
    }
}

void FramebufferConsole::newline_locked() noexcept {
    mark_row_dirty_locked(m_cursor_row);
    m_cursor_col = 0u;
    if (m_cursor_row + 1u < m_rows) {
        ++m_cursor_row;
    } else {
        scroll_up_locked();
    }
    mark_row_dirty_locked(m_cursor_row);
}

void FramebufferConsole::put_codepoint_locked(u32 cp) noexcept {
    if (cp == u32{'\r'}) {
        m_cursor_col = 0u;
        mark_row_dirty_locked(m_cursor_row);
        return;
    }
    if (cp == u32{'\n'}) {
        newline_locked();
        return;
    }
    if (cp == u32{'\b'}) {
        if (m_cursor_col > 0u) {
            --m_cursor_col;
            m_cells[as<usize>(m_cursor_row) * as<usize>(m_cols) + as<usize>(m_cursor_col)] =
                FbCell{u32{' '}, effective_fg_locked(), effective_bg_locked()};
            mark_row_dirty_locked(m_cursor_row);
        }
        return;
    }
    if (cp == u32{'\t'}) {
        const u32 next_stop = (m_cursor_col + 8u) & ~u32{7u};
        while (m_cursor_col < next_stop && m_cursor_col < m_cols) {
            put_codepoint_locked(u32{' '});
        }
        return;
    }
    if (cp < 0x20u) {
        return;
    }
    if (m_cursor_col >= m_cols) {
        newline_locked();
    }
    m_cells[as<usize>(m_cursor_row) * as<usize>(m_cols) + as<usize>(m_cursor_col)] =
        FbCell{cp, effective_fg_locked(), effective_bg_locked()};
    mark_row_dirty_locked(m_cursor_row);
    ++m_cursor_col;
    if (m_cursor_col >= m_cols) {
        newline_locked();
    }
}

void FramebufferConsole::write(StringRef text) noexcept {
    if (text.empty()) return;
    IrqSpinLockGuard guard(m_lock);
    if (!m_initialized) return;

    for (usize i = 0u; i < text.size(); ++i) {
        const u8 b = as<u8>(text[i]);

        // Handle ANSI escape state machine first.
        if (m_esc_state == EscState::Esc) {
            if (b == as<u8>('[')) {
                m_esc_state = EscState::Csi;
                m_csi_private = false;
                m_csi_params.fill(0u);
                m_csi_param_count = 0u;
                m_csi_has_digits = false;
            } else {
                m_esc_state = EscState::None;
            }
            continue;
        }
        if (m_esc_state == EscState::Csi) {
            if (b == as<u8>('?') && !m_csi_has_digits && m_csi_param_count == 0u) {
                m_csi_private = true;
            } else if (b >= as<u8>('0') && b <= as<u8>('9')) {
                if (m_csi_param_count < m_csi_params.size()) {
                    const u32 cur = m_csi_params[m_csi_param_count];
                    if (cur < 100000u) {
                        m_csi_params[m_csi_param_count] = cur * 10u + as<u32>(b - as<u8>('0'));
                    }
                    m_csi_has_digits = true;
                }
            } else if (b == as<u8>(';')) {
                if (m_csi_param_count + 1u < m_csi_params.size()) {
                    ++m_csi_param_count;
                }
                m_csi_has_digits = false;
            } else if (b >= 0x40u && b <= 0x7Eu) {
                handle_csi_locked(as<char>(b));
                m_esc_state = EscState::None;
            } else if (b < 0x20u || b > 0x3Fu) {
                m_esc_state = EscState::None;
            }
            continue;
        }

        // Streaming UTF-8 decoder.
        if (m_utf8_rem > 0u) {
            if ((b & 0xC0u) == 0x80u) {
                m_utf8_cp = (m_utf8_cp << 6) | as<u32>(b & 0x3Fu);
                --m_utf8_rem;
                if (m_utf8_rem == 0u) {
                    const bool valid = m_utf8_cp >= m_utf8_min && m_utf8_cp <= 0x10FFFFu &&
                                       !(m_utf8_cp >= 0xD800u && m_utf8_cp <= 0xDFFFu);
                    put_codepoint_locked(valid ? m_utf8_cp : 0xFFFDu);
                }
                continue;
            }
            // Invalid continuation byte: emit replacement and reprocess current byte.
            m_utf8_rem = 0u;
            put_codepoint_locked(0xFFFDu);
        }

        if (b == 0x1Bu) {
            m_esc_state = EscState::Esc;
            continue;
        }
        if (b < 0x80u) {
            put_codepoint_locked(as<u32>(b));
        } else if ((b & 0xE0u) == 0xC0u) {
            m_utf8_cp = as<u32>(b & 0x1Fu);
            m_utf8_rem = 1u;
            m_utf8_min = 0x80u;
        } else if ((b & 0xF0u) == 0xE0u) {
            m_utf8_cp = as<u32>(b & 0x0Fu);
            m_utf8_rem = 2u;
            m_utf8_min = 0x800u;
        } else if ((b & 0xF8u) == 0xF0u) {
            m_utf8_cp = as<u32>(b & 0x07u);
            m_utf8_rem = 3u;
            m_utf8_min = 0x10000u;
        } else {
            put_codepoint_locked(0xFFFDu);
        }
    }
}

void FramebufferConsole::render_row_to_staging_and_vram(u32 row) noexcept {
    const u32 cw = m_atlas.cell_w();
    const u32 ch = m_atlas.cell_h();
    const u32 fb_w = m_fb.width;
    const usize row_base = as<usize>(row) * as<usize>(m_cols);
    const u32 bg_fill_enc = m_fb.encode_rgb(
        as<u8>((m_default_bg >> 16) & 0xFFu),
        as<u8>((m_default_bg >> 8) & 0xFFu),
        as<u8>(m_default_bg & 0xFFu)
    );

    // Fill unused right margin pixels if width is not divisible by cell_w.
    const u32 used_w = m_cols * cw;
    if (used_w < fb_w) {
        for (u32 gy = 0u; gy < ch; ++gy) {
            u32* sline = m_row_staging.data() + as<usize>(gy) * as<usize>(fb_w);
            for (u32 x = used_w; x < fb_w; ++x) {
                sline[x] = bg_fill_enc;
            }
        }
    }

    for (u32 col = 0u; col < m_cols; ++col) {
        const FbCell cell = m_cells[row_base + as<usize>(col)];
        const bool is_cursor = m_cursor_visible && row == m_cursor_row && col == m_cursor_col;
        const u32 fg = is_cursor ? cell.bg_rgb : cell.fg_rgb;
        const u32 bg = is_cursor ? cell.fg_rgb : cell.bg_rgb;
        const ByteRef glyph = m_atlas.lookup_glyph(cell.codepoint);

        for (u32 gy = 0u; gy < ch; ++gy) {
            u32* dst = m_row_staging.data() + as<usize>(gy) * as<usize>(fb_w) + as<usize>(col * cw);
            const usize g_off = as<usize>(gy) * as<usize>(cw);
            for (u32 gx = 0u; gx < cw; ++gx) {
                const u8 alpha = (g_off + as<usize>(gx) < glyph.size()) ? glyph[g_off + as<usize>(gx)] : 0u;
                const u32 rgb = blend_rgb(bg, fg, alpha);
                dst[gx] = m_fb.encode_rgb(
                    as<u8>((rgb >> 16) & 0xFFu),
                    as<u8>((rgb >> 8) & 0xFFu),
                    as<u8>(rgb & 0xFFu)
                );
            }
        }
    }

    // Sequential write-only blit into Write-Combining VRAM (zero reads from VRAM).
    const u32 py_base = row * ch;
    for (u32 gy = 0u; gy < ch; ++gy) {
        const u32 py = py_base + gy;
        if (py >= m_fb.height) break;
        const usize vram_off = as<usize>(py) * as<usize>(m_fb.pitch_bytes);
        if (vram_off + as<usize>(fb_w) * 4u > m_vram.size()) break;
        const u32* src_line = m_row_staging.data() + as<usize>(gy) * as<usize>(fb_w);
        write_row_wc(m_vram.data() + vram_off, src_line, as<usize>(fb_w));
    }
}

void FramebufferConsole::flush() noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (!m_initialized) return;
    u64 flushed = 0u;
    for (u32 r = 0u; r < m_rows; ++r) {
        if (m_row_dirty[as<usize>(r)] != 0u) {
            render_row_to_staging_and_vram(r);
            m_row_dirty[as<usize>(r)] = 0u;
            ++flushed;
        }
    }
    if (m_margin_dirty) {
        const u32 used_h = m_rows * m_atlas.cell_h();
        if (used_h < m_fb.height) {
            const u32 bg_enc = m_fb.encode_rgb(
                as<u8>((m_default_bg >> 16) & 0xFFu),
                as<u8>((m_default_bg >> 8) & 0xFFu),
                as<u8>(m_default_bg & 0xFFu)
            );
            const u32 fb_w = m_fb.width;
            for (u32 x = 0u; x < fb_w; ++x) {
                m_row_staging[as<usize>(x)] = bg_enc;
            }
            for (u32 py = used_h; py < m_fb.height; ++py) {
                const usize vram_off = as<usize>(py) * as<usize>(m_fb.pitch_bytes);
                if (vram_off + as<usize>(fb_w) * 4u > m_vram.size()) break;
                write_row_wc(m_vram.data() + vram_off, m_row_staging.data(), as<usize>(fb_w));
            }
            if (flushed == 0u) {
                dma_wmb();
            }
        }
        m_margin_dirty = false;
    }
    if (flushed > 0u) {
        dma_wmb();
        m_dirty_rows_flushed += flushed;
        ++m_flush_count;
    }
}

const FbCell* FramebufferConsole::cell_at(u32 col, u32 row) const noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (!m_initialized || col >= m_cols || row >= m_rows) {
        return nullptr;
    }
    return &m_cells[as<usize>(row) * as<usize>(m_cols) + as<usize>(col)];
}

void FramebufferConsole::push_input_char(char c) noexcept {
    IrqSpinLockGuard guard(m_input_lock);
    if (m_input_count >= kInputRingCap) {
        // Drop oldest byte so fresh keystrokes always register.
        m_input_head = (m_input_head + 1u) % kInputRingCap;
        --m_input_count;
    }
    m_input_ring[m_input_tail] = c;
    m_input_tail = (m_input_tail + 1u) % kInputRingCap;
    ++m_input_count;
}

void FramebufferConsole::push_input(StringRef bytes) noexcept {
    for (usize i = 0u; i < bytes.size(); ++i) {
        push_input_char(bytes[i]);
    }
}

Optional<char> FramebufferConsole::pop_input_char() noexcept {
    IrqSpinLockGuard guard(m_input_lock);
    if (m_input_count == 0u) {
        return kNullOpt;
    }
    const char c = m_input_ring[m_input_head];
    m_input_head = (m_input_head + 1u) % kInputRingCap;
    --m_input_count;
    return c;
}

usize FramebufferConsole::input_available() const noexcept {
    IrqSpinLockGuard guard(m_input_lock);
    return m_input_count;
}

} // namespace keel::bare
