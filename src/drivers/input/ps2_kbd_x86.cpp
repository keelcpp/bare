#include "keel/bare/ps2_kbd.h"
#if defined(KEEL_FREESTANDING) && defined(__x86_64__)
#include "keel/bare/irq.h"
#include "keel/bare/spinlock.h"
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

struct I8042ByteRing {
    static constexpr usize kCap = 64u;
    u8 data[kCap]{};
    usize head = 0u;
    usize tail = 0u;
    usize count = 0u;

    void clear() noexcept { head = 0u; tail = 0u; count = 0u; }
    void push(u8 b) noexcept {
        if (count >= kCap) {
            head = (head + 1u) % kCap;
            --count;
        }
        data[tail] = b;
        tail = (tail + 1u) % kCap;
        ++count;
    }
    [[nodiscard]] bool pop(u8& out) noexcept {
        if (count == 0u) return false;
        out = data[head];
        head = (head + 1u) % kCap;
        --count;
        return true;
    }
};

constinit IrqSpinLock g_i8042_lock{};
constinit I8042ByteRing g_kbd_ring{};
constinit I8042ByteRing g_aux_ring{};

void i8042_service_ports_locked() noexcept {
    for (u32 i = 0u; i < 32u; ++i) {
        const u8 st = ps2_inb(kPortStatus);
        if (st == 0xFFu || (st & kStatusOutputFull) == 0u) {
            break;
        }
        const u8 b = ps2_inb(kPortData);
        if ((st & kStatusAuxData) != 0u) {
            g_aux_ring.push(b);
        } else {
            g_kbd_ring.push(b);
        }
    }
}

[[nodiscard]] bool ps2_aux_send_byte(u8 val, u8& out_resp) noexcept {
    if (!ps2_wait_ibf_clear()) return false;
    ps2_outb(kPortStatus, 0xD4u); // Write next byte to AUX (Port 2)
    if (!ps2_wait_ibf_clear()) return false;
    ps2_outb(kPortData, val);
    u8 st = 0u;
    for (u32 tries = 0u; tries < 8u; ++tries) {
        if (!ps2_wait_obf_set(st)) return false;
        const u8 b = ps2_inb(kPortData);
        if ((st & kStatusAuxData) != 0u) {
            out_resp = b;
            return true;
        }
        g_kbd_ring.push(b);
    }
    return false;
}

[[nodiscard]] bool ps2_aux_read_byte(u8& out_byte) noexcept {
    u8 st = 0u;
    for (u32 tries = 0u; tries < 8u; ++tries) {
        if (!ps2_wait_obf_set(st)) return false;
        const u8 b = ps2_inb(kPortData);
        if ((st & kStatusAuxData) != 0u) {
            out_byte = b;
            return true;
        }
        g_kbd_ring.push(b);
    }
    return false;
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
    IrqSpinLockGuard guard(g_i8042_lock);
    i8042_service_ports_locked();
    u8 data = 0u;
    while (g_kbd_ring.pop(data)) {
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

void Ps2MouseDecoder::reset() noexcept {
    m_cycle = 0u;
    m_packet[0] = 0u;
    m_packet[1] = 0u;
    m_packet[2] = 0u;
    m_packet[3] = 0u;
}

void Ps2MouseDecoder::set_intellimouse(bool has_wheel, bool has_five_buttons) noexcept {
    m_has_wheel = has_wheel;
    m_has_five_buttons = has_five_buttons;
    reset();
}

bool Ps2MouseDecoder::feed_byte(u8 byte, Ps2MouseEvent& out_event) noexcept {
    out_event = Ps2MouseEvent{};
    if (m_cycle == 0u) {
        // Bit 3 of byte 0 is always 1 in valid PS/2 mouse packets; reject desynced bytes.
        if ((byte & 0x08u) == 0u) {
            return false;
        }
        m_packet[0] = byte;
        m_cycle = 1u;
        return false;
    }
    m_packet[m_cycle++] = byte;
    const u8 need = m_has_wheel ? 4u : 3u;
    if (m_cycle < need) {
        return false;
    }
    m_cycle = 0u;

    const u8 b0 = m_packet[0];
    // Discard overflowed packets.
    if ((b0 & 0xC0u) != 0u) {
        return false;
    }

    i32 raw_dx = as<i32>(m_packet[1]);
    i32 raw_dy = as<i32>(m_packet[2]);
    if ((b0 & 0x10u) != 0u) raw_dx -= 256;
    if ((b0 & 0x20u) != 0u) raw_dy -= 256;

    out_event.buttons = as<u8>(b0 & 0x07u);
    out_event.dx = as<i16>(raw_dx);
    out_event.dy = as<i16>(-raw_dy); // PS/2 +Y is up; screen +Y is down.

    if (m_has_wheel) {
        const u8 b3 = m_packet[3];
        if (m_has_five_buttons) {
            if ((b3 & 0x10u) != 0u) out_event.buttons |= 0x08u;
            if ((b3 & 0x20u) != 0u) out_event.buttons |= 0x10u;
            i8 z = as<i8>(b3 & 0x0Fu);
            if ((z & 0x08) != 0) z = as<i8>(z | 0xF0);
            out_event.wheel = as<i8>(-z); // Positive wheel = scroll up
        } else {
            out_event.wheel = as<i8>(-as<i8>(b3));
        }
    }
    return true;
}

Error Ps2Mouse::init() noexcept {
    m_decoder.reset();
    m_present = false;
#if defined(KEEL_FREESTANDING) && defined(__x86_64__)
    IrqSpinLockGuard guard(g_i8042_lock);
    if (ps2_inb(kPortStatus) == 0xFFu) {
        return Error{ErrorCode::NotFound, 0};
    }
    g_aux_ring.clear();

    // Enable Auxiliary PS/2 Port (Port 2).
    if (!ps2_wait_ibf_clear()) {
        return Error{ErrorCode::NotFound, 0};
    }
    ps2_outb(kPortStatus, 0xA8u);

    // Ensure AUX clock is enabled (clear bit 5) and AUX IRQ masked (clear bit 1) for clean polling.
    if (!ps2_wait_ibf_clear()) {
        return Error{ErrorCode::NotFound, 0};
    }
    ps2_outb(kPortStatus, 0x20u);
    u8 ccb_st = 0u;
    if (!ps2_wait_obf_set(ccb_st)) {
        return Error{ErrorCode::NotFound, 0};
    }
    u8 ccb = ps2_inb(kPortData);
    ccb = as<u8>(ccb & ~0x22u);
    if (!ps2_wait_ibf_clear()) {
        return Error{ErrorCode::NotFound, 0};
    }
    ps2_outb(kPortStatus, 0x60u);
    if (!ps2_wait_ibf_clear()) {
        return Error{ErrorCode::NotFound, 0};
    }
    ps2_outb(kPortData, ccb);

    u8 ack = 0u;
    if (!ps2_aux_send_byte(0xF6u, ack) || ack != 0xFAu) { // Set Defaults
        return Error{ErrorCode::NotFound, 0};
    }

    // Attempt IntelliMouse wheel sequence: set sample rate 200, 100, 80 -> Get ID (expect 3).
    bool has_wheel = false;
    bool has_5btn = false;
    const u8 im_seq[3] = {200u, 100u, 80u};
    bool seq_ok = true;
    for (u8 rate : im_seq) {
        if (!ps2_aux_send_byte(0xF3u, ack) || ack != 0xFAu ||
            !ps2_aux_send_byte(rate, ack) || ack != 0xFAu) {
            seq_ok = false;
            break;
        }
    }
    if (seq_ok && ps2_aux_send_byte(0xF2u, ack) && ack == 0xFAu) {
        u8 dev_id = 0u;
        if (ps2_aux_read_byte(dev_id)) {
            if (dev_id == 3u) {
                has_wheel = true;
            } else if (dev_id == 4u) {
                has_wheel = true;
                has_5btn = true;
            }
        }
    }
    m_decoder.set_intellimouse(has_wheel, has_5btn);

    if (!ps2_aux_send_byte(0xF4u, ack) || ack != 0xFAu) { // Enable Data Reporting
        return Error{ErrorCode::IoError, 0};
    }
    m_present = true;
    return Error::ok();
#else
    return Error{ErrorCode::NotSupported, 0};
#endif
}

bool Ps2Mouse::poll_event(Ps2MouseEvent& out_event) noexcept {
    out_event = Ps2MouseEvent{};
#if defined(KEEL_FREESTANDING) && defined(__x86_64__)
    if (!m_present) return false;
    IrqSpinLockGuard guard(g_i8042_lock);
    i8042_service_ports_locked();
    u8 data = 0u;
    while (g_aux_ring.pop(data)) {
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

} // namespace keel::bare
