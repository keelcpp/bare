#pragma once

#include "keel/core.h"
#include "keel/error.h"

namespace keel::bare {

struct Ps2KeyEvent {
    u8 scancode = 0u;
    bool extended = false;
    bool pressed = false;
    char ascii = '\0';
};

// Portable PS/2 Scancode Set 1 decoder (testable on Host and used by Ps2Keyboard on x86_64).
class Ps2ScancodeDecoder {
public:
    constexpr Ps2ScancodeDecoder() noexcept = default;

    void reset() noexcept;
    [[nodiscard]] bool feed_byte(u8 byte, Ps2KeyEvent& out_event) noexcept;

    [[nodiscard]] bool shift_down() const noexcept { return m_left_shift || m_right_shift; }
    [[nodiscard]] bool ctrl_down() const noexcept { return m_ctrl; }
    [[nodiscard]] bool alt_down() const noexcept { return m_alt; }
    [[nodiscard]] bool caps_lock() const noexcept { return m_caps_lock; }

private:
    bool m_extended = false;
    u8 m_pause_skip = 0u;
    bool m_left_shift = false;
    bool m_right_shift = false;
    bool m_ctrl = false;
    bool m_alt = false;
    bool m_caps_lock = false;
};

struct Ps2MouseEvent {
    u8 buttons = 0u; // bit0=left, bit1=right, bit2=middle, bit3=btn4, bit4=btn5
    i16 dx = 0;
    i16 dy = 0;      // screen-space (+down)
    i8 wheel = 0;    // +scroll up / -scroll down (IntelliMouse Z-axis)
};

// Portable PS/2 Mouse / IntelliMouse packet decoder (3-byte standard or 4-byte wheel/5-button).
class Ps2MouseDecoder {
public:
    constexpr Ps2MouseDecoder() noexcept = default;

    void reset() noexcept;
    void set_intellimouse(bool has_wheel, bool has_five_buttons = false) noexcept;
    [[nodiscard]] bool feed_byte(u8 byte, Ps2MouseEvent& out_event) noexcept;

    [[nodiscard]] bool has_wheel() const noexcept { return m_has_wheel; }
    [[nodiscard]] bool has_five_buttons() const noexcept { return m_has_five_buttons; }

private:
    bool m_has_wheel = false;
    bool m_has_five_buttons = false;
    u8 m_cycle = 0u;
    u8 m_packet[4]{};
};

// Non-blocking polling driver for legacy i8042 PS/2 laptop keyboards (ports 0x60 / 0x64).
// Safely detects i8042 absence (status 0xFF) so modern PS/2-less ultrabooks never hang.
// Uses a shared dual-port i8042 demuxer so AUX mouse bytes are never lost.
class Ps2Keyboard {
public:
    Ps2Keyboard() noexcept = default;

    [[nodiscard]] Error init() noexcept;
    [[nodiscard]] bool is_present() const noexcept { return m_present; }
    [[nodiscard]] bool poll_event(Ps2KeyEvent& out_event) noexcept;
    [[nodiscard]] char poll_ascii() noexcept;

private:
    bool m_present = false;
    Ps2ScancodeDecoder m_decoder{};
};

// Non-blocking polling driver for i8042 PS/2 AUX mice, TrackPoints, and legacy touchpads.
class Ps2Mouse {
public:
    Ps2Mouse() noexcept = default;

    [[nodiscard]] Error init() noexcept;
    [[nodiscard]] bool is_present() const noexcept { return m_present; }
    [[nodiscard]] bool has_wheel() const noexcept { return m_decoder.has_wheel(); }
    [[nodiscard]] bool poll_event(Ps2MouseEvent& out_event) noexcept;

private:
    bool m_present = false;
    Ps2MouseDecoder m_decoder{};
};

} // namespace keel::bare
