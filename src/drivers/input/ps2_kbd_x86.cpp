#include "keel/bare/ps2_kbd.h"
#if defined(KEEL_FREESTANDING) && defined(__x86_64__)
#include "keel/bare/irq.h"
#endif

namespace keel::bare {

namespace {

constexpr char kSet1Normal[128] = {
    '\0', '\x1B', '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b', '\t',
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n', '\0', 'a', 's',
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', '\0', '\\', 'z', 'x', 'c', 'v',
    'b', 'n', 'm', ',', '.', '/', '\0', '*', '\0', ' ',
};

constexpr char kSet1Shift[128] = {
    '\0', '\x1B', '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b', '\t',
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n', '\0', 'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', '\0', '|', 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', '<', '>', '?', '\0', '*', '\0', ' ',
};

[[nodiscard]] constexpr bool is_alpha_lower(char c) noexcept {
    return c >= 'a' && c <= 'z';
}

#if defined(KEEL_FREESTANDING) && defined(__x86_64__)
constexpr u16 kPortData = 0x60u;
constexpr u16 kPortStatus = 0x64u;
constexpr u8 kStatusOutputFull = 0x01u;
constexpr u8 kStatusInputFull = 0x02u;
constexpr u8 kStatusAuxData = 0x20u;

[[nodiscard]] inline u8 ps2_inb(u16 port) noexcept {
    u8 val = 0u;
    __asm__ __volatile__("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

inline void ps2_outb(u16 port, u8 val) noexcept {
    __asm__ __volatile__("outb %0, %1" : : "a"(val), "Nd"(port));
}

[[nodiscard]] bool ps2_wait_ibf_clear() noexcept {
    // Bounded <= 2 ms wait so missing/wedged i8042 can never hang boot.
    for (u32 i = 0u; i < 200u; ++i) {
        if ((ps2_inb(kPortStatus) & kStatusInputFull) == 0u) {
            return true;
        }
        sleep_us(10u);
    }
    return false;
}

[[nodiscard]] bool ps2_wait_obf_set(u8& out_status) noexcept {
    // Bounded <= 5 ms wait for controller configuration/ACK byte.
    for (u32 i = 0u; i < 500u; ++i) {
        const u8 st = ps2_inb(kPortStatus);
        if (st == 0xFFu) {
            out_status = st;
            return false;
        }
        if ((st & kStatusOutputFull) != 0u) {
            out_status = st;
            return true;
        }
        sleep_us(10u);
    }
    out_status = 0u;
    return false;
}

void ps2_drain_obf() noexcept {
    for (u32 i = 0u; i < 32u; ++i) {
        const u8 st = ps2_inb(kPortStatus);
        if (st == 0xFFu || (st & kStatusOutputFull) == 0u) {
            break;
        }
        keel::discard(ps2_inb(kPortData));
    }
}
#endif

} // namespace

void Ps2ScancodeDecoder::reset() noexcept {
    m_extended = false;
    m_pause_skip = 0u;
    m_left_shift = false;
    m_right_shift = false;
    m_ctrl = false;
    m_alt = false;
    m_caps_lock = false;
}

bool Ps2ScancodeDecoder::feed_byte(u8 byte, Ps2KeyEvent& out_event) noexcept {
    out_event = Ps2KeyEvent{};
    if (m_pause_skip > 0u) {
        --m_pause_skip;
        return false;
    }
    if (byte == 0xE0u) {
        m_extended = true;
        return false;
    }
    if (byte == 0xE1u) {
        // Pause/Break sends 0xE1 followed by 5 bytes in Set 1.
        m_pause_skip = 5u;
        return false;
    }
    if (byte == 0x00u || byte == 0xFAu || byte == 0xFEu || byte == 0xFFu) {
        return false;
    }

    const bool released = (byte & 0x80u) != 0u;
    const u8 code = as<u8>(byte & 0x7Fu);
    const bool ext = m_extended;
    m_extended = false;

    out_event.scancode = code;
    out_event.extended = ext;
    out_event.pressed = !released;

    if (!ext) {
        if (code == 0x2Au) {
            m_left_shift = !released;
            return true;
        }
        if (code == 0x36u) {
            m_right_shift = !released;
            return true;
        }
        if (code == 0x1Du) {
            m_ctrl = !released;
            return true;
        }
        if (code == 0x38u) {
            m_alt = !released;
            return true;
        }
        if (code == 0x3Au) {
            if (!released) {
                m_caps_lock = !m_caps_lock;
            }
            return true;
        }
    } else {
        if (code == 0x1Du) {
            m_ctrl = !released;
            return true;
        }
        if (code == 0x38u) {
            m_alt = !released;
            return true;
        }
        if (!released && code == 0x1Cu) {
            out_event.ascii = '\n';
        } else if (!released && code == 0x35u) {
            out_event.ascii = '/';
        }
        return true;
    }

    if (!released && code < 128u) {
        const bool shift = shift_down();
        const char base = kSet1Normal[code];
        if (is_alpha_lower(base)) {
            const bool upper = (shift != m_caps_lock);
            out_event.ascii = upper ? as<char>(base - ('a' - 'A')) : base;
        } else {
            out_event.ascii = shift ? kSet1Shift[code] : base;
        }
    }
    return true;
}

Error Ps2Keyboard::init() noexcept {
    m_decoder.reset();
    m_present = false;
#if defined(KEEL_FREESTANDING) && defined(__x86_64__)
    const u8 initial_status = ps2_inb(kPortStatus);
    if (initial_status == 0xFFu) {
        return Error{ErrorCode::NotFound, 0};
    }
    ps2_drain_obf();

    // Disable both ports while reading/updating Controller Configuration Byte so AUX touchpad
    // traffic cannot race with the 0x20 response byte.
    if (!ps2_wait_ibf_clear()) {
        return Error{ErrorCode::NotFound, 0};
    }
    ps2_outb(kPortStatus, 0xADu); // Disable Port 1 (Keyboard)
    if (ps2_wait_ibf_clear()) {
        ps2_outb(kPortStatus, 0xA7u); // Disable Port 2 (AUX / Touchpad)
    }
    ps2_drain_obf();

    // Read Controller Configuration Byte (0x20). On modern 8042-less ultrabooks returning 0x00
    // on port 0x64, this timed wait fails cleanly in <= 5 ms.
    if (!ps2_wait_ibf_clear()) {
        return Error{ErrorCode::NotFound, 0};
    }
    ps2_outb(kPortStatus, 0x20u);
    u8 ccb_status = 0u;
    if (!ps2_wait_obf_set(ccb_status)) {
        return Error{ErrorCode::NotFound, 0};
    }
    u8 ccb = ps2_inb(kPortData);

    // Clear Port 1/2 IRQ enables (bits 0,1) for clean polling, enable Port 1 clock (clear bit 4),
    // and force Scancode Set 2 -> Set 1 hardware translation (set bit 6).
    ccb = as<u8>((ccb & ~0x13u) | 0x40u);

    if (!ps2_wait_ibf_clear()) {
        return Error{ErrorCode::NotFound, 0};
    }
    ps2_outb(kPortStatus, 0x60u); // Write Controller Configuration Byte
    if (!ps2_wait_ibf_clear()) {
        return Error{ErrorCode::NotFound, 0};
    }
    ps2_outb(kPortData, ccb);

    // Enable Port 1 and request keyboard scanning (0xF4); ACK wait is best-effort.
    if (!ps2_wait_ibf_clear()) {
        return Error{ErrorCode::NotFound, 0};
    }
    ps2_outb(kPortStatus, 0xAEu);
    if (ps2_wait_ibf_clear()) {
        ps2_outb(kPortData, 0xF4u);
        u8 ack_status = 0u;
        if (ps2_wait_obf_set(ack_status)) {
            keel::discard(ps2_inb(kPortData));
        }
    }
    ps2_drain_obf();
    m_present = true;
    return Error::ok();
#else
    return Error{ErrorCode::NotSupported, 0};
#endif
}

bool Ps2Keyboard::poll_event(Ps2KeyEvent& out_event) noexcept {
    out_event = Ps2KeyEvent{};
#if defined(KEEL_FREESTANDING) && defined(__x86_64__)
    if (!m_present) return false;
    for (u32 i = 0u; i < 16u; ++i) {
        const u8 status = ps2_inb(kPortStatus);
        if (status == 0xFFu) {
            m_present = false;
            return false;
        }
        if ((status & kStatusOutputFull) == 0u) {
            return false;
        }
        const u8 data = ps2_inb(kPortData);
        // Ignore AUX (PS/2 touchpad/mouse) bytes so they never corrupt keyboard decoding.
        if ((status & kStatusAuxData) != 0u) {
            continue;
        }
        if (m_decoder.feed_byte(data, out_event)) {
            return true;
        }
    }
    return false;
#else
    keel::discard(out_event);
    return false;
#endif
}

char Ps2Keyboard::poll_ascii() noexcept {
    for (u32 i = 0u; i < 8u; ++i) {
        Ps2KeyEvent ev{};
        if (!poll_event(ev)) {
            break;
        }
        if (ev.pressed && ev.ascii != '\0') {
            return ev.ascii;
        }
    }
    return '\0';
}

} // namespace keel::bare
