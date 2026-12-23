#pragma once

#include "keel/array.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/spinlock.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/function_ref.h"
#include "keel/optional.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/static_array.h"
#include "keel/string.h"

namespace keel::bare {

// Builds a self-contained valid OpenType/TrueType (.ttf) monospace vector font ("KeelMono")
// covering printable ASCII (0x20..0x7E), Russian Cyrillic (U+0401, U+0410..U+044F, U+0451),
// full block (U+2588), and replacement box (U+FFFD).
[[nodiscard]] Array<u8> build_builtin_mono_ttf(Allocator* alloc = nullptr);

// Returns the default list of non-ASCII codepoints pre-rasterized into console glyph atlases.
[[nodiscard]] ArrayRef<u32> default_console_extra_codepoints() noexcept;

struct FbAtlasEntry {
    u32 codepoint = 0u;
    u32 slot = 0u;
};

// Pre-rasterized 8-bit grayscale monospace glyph atlas with O(1) ASCII LUT
// and sorted binary search for Unicode (Cyrillic + box/replacement symbols).
class FbGlyphAtlas {
public:
    FbGlyphAtlas() noexcept = default;

    [[nodiscard]] static Result<FbGlyphAtlas> build_from_callback(
        u32 cell_w,
        u32 cell_h,
        u32 baseline_y,
        ArrayRef<u32> extra_codepoints,
        FunctionRef<void(u32 codepoint, MutByteRef cell_out)> raster_cb,
        Allocator* alloc = nullptr
    );

    [[nodiscard]] bool is_valid() const noexcept {
        return m_cell_w > 0u && m_cell_h > 0u && m_slot_count > 0u && !m_pixels.empty();
    }

    [[nodiscard]] u32 cell_w() const noexcept { return m_cell_w; }
    [[nodiscard]] u32 cell_h() const noexcept { return m_cell_h; }
    [[nodiscard]] u32 baseline_y() const noexcept { return m_baseline_y; }
    [[nodiscard]] u32 slot_count() const noexcept { return m_slot_count; }

    [[nodiscard]] ByteRef lookup_glyph(u32 codepoint) const noexcept;

private:
    u32 m_cell_w = 0u;
    u32 m_cell_h = 0u;
    u32 m_baseline_y = 0u;
    u32 m_slot_count = 0u;
    u32 m_fallback_slot = 0u;
    StaticArray<u32, 128> m_ascii_slots{};
    Array<FbAtlasEntry> m_unicode_slots{};
    Array<u8> m_pixels{};
};

struct FbCell {
    u32 codepoint = u32{' '};
    u32 fg_rgb = 0x00E5E9F0u; // 0x00RRGGBB
    u32 bg_rgb = 0x0012161Eu;
};

// Write-Combining-safe monospace framebuffer console:
// - Maintains an entire character grid and row staging buffer in fast RAM (zero VRAM reads).
// - Flushes only dirty rows sequentially using 64-bit/32-bit writes.
// - Supports streaming UTF-8, ANSI CSI SGR (16-color + 24-bit TrueColor), cursor, scroll,
//   and an IRQ-safe keyboard input ring buffer fed by USB HID keyboards.
class FramebufferConsole {
public:
    static constexpr usize kInputRingCap = 256u;

    FramebufferConsole() noexcept = default;
    FramebufferConsole(const FramebufferConsole&) = delete;
    FramebufferConsole& operator=(const FramebufferConsole&) = delete;
    FramebufferConsole(FramebufferConsole&&) = delete;
    FramebufferConsole& operator=(FramebufferConsole&&) = delete;

    [[nodiscard]] Error init(const FramebufferInfo& fb_info,
                             MutByteRef vram_wc_mapped,
                             FbGlyphAtlas atlas,
                             Allocator* alloc = nullptr);

    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] u32 cols() const noexcept { return m_cols; }
    [[nodiscard]] u32 rows() const noexcept { return m_rows; }
    [[nodiscard]] u32 cursor_col() const noexcept { return m_cursor_col; }
    [[nodiscard]] u32 cursor_row() const noexcept { return m_cursor_row; }
    [[nodiscard]] bool cursor_visible() const noexcept { return m_cursor_visible; }
    [[nodiscard]] u64 flush_count() const noexcept { return m_flush_count; }
    [[nodiscard]] u64 dirty_rows_flushed() const noexcept { return m_dirty_rows_flushed; }
    [[nodiscard]] bool has_dirty_rows() const noexcept;

    void set_colors(u32 fg_rgb, u32 bg_rgb) noexcept;
    void set_cursor_visible(bool visible) noexcept;
    void clear() noexcept;

    // Appends UTF-8 text with ANSI CSI escape handling; call flush() to push dirty rows to VRAM.
    void write(StringRef text) noexcept;
    void flush() noexcept;

    [[nodiscard]] const FbCell* cell_at(u32 col, u32 row) const noexcept;
    [[nodiscard]] const FbGlyphAtlas& atlas() const noexcept { return m_atlas; }

    // IRQ-safe keyboard input queue (used by USB HID keyboard driver).
    void push_input_char(char c) noexcept;
    void push_input(StringRef bytes) noexcept;
    [[nodiscard]] Optional<char> pop_input_char() noexcept;
    [[nodiscard]] usize input_available() const noexcept;

private:
    enum class EscState : u8 {
        None = 0,
        Esc = 1,
        Csi = 2,
    };

    void put_codepoint_locked(u32 cp) noexcept;
    void newline_locked() noexcept;
    void scroll_up_locked() noexcept;
    void mark_row_dirty_locked(u32 row) noexcept;
    void handle_csi_locked(char final_byte) noexcept;
    void apply_sgr_locked() noexcept;
    void reset_sgr_locked() noexcept;
    [[nodiscard]] u32 effective_fg_locked() const noexcept;
    [[nodiscard]] u32 effective_bg_locked() const noexcept;
    void render_row_to_staging_and_vram(u32 row) noexcept;

    FramebufferInfo m_fb{};
    MutByteRef m_vram{};
    FbGlyphAtlas m_atlas{};
    bool m_initialized = false;

    u32 m_cols = 0u;
    u32 m_rows = 0u;
    u32 m_cursor_col = 0u;
    u32 m_cursor_row = 0u;
    bool m_cursor_visible = true;

    u32 m_default_fg = 0x00E5E9F0u;
    u32 m_default_bg = 0x0012161Eu;
    u32 m_cur_fg = 0x00E5E9F0u;
    u32 m_cur_bg = 0x0012161Eu;
    bool m_bold = false;
    bool m_reverse = false;

    // Streaming UTF-8 decoder state.
    u32 m_utf8_cp = 0u;
    u8 m_utf8_rem = 0u;
    u32 m_utf8_min = 0u;

    // Streaming ANSI CSI parser state.
    EscState m_esc_state = EscState::None;
    bool m_csi_private = false;
    StaticArray<u32, 16> m_csi_params{};
    usize m_csi_param_count = 0u;
    bool m_csi_has_digits = false;

    Array<FbCell> m_cells{};
    Array<u8> m_row_dirty{};
    Array<u32> m_row_staging{};
    bool m_margin_dirty = true;

    u64 m_flush_count = 0u;
    u64 m_dirty_rows_flushed = 0u;

    mutable IrqSpinLock m_lock{};
    mutable IrqSpinLock m_input_lock{};
    StaticArray<char, kInputRingCap> m_input_ring{};
    usize m_input_head = 0u;
    usize m_input_tail = 0u;
    usize m_input_count = 0u;
};

} // namespace keel::bare
