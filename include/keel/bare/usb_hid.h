#pragma once

#include "keel/bare/dma.h"
#include "keel/bare/fb_console.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/usb.h"
#include "keel/bare/xhci.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/optional.h"
#include "keel/ref.h"
#include "keel/static_array.h"
#include "keel/string.h"

namespace keel::bare {

struct UsbKeyEvent {
    u8 usage = 0u;
    u8 modifiers = 0u;
    bool pressed = false;
    char ascii = '\0';
};

struct UsbKeyboardState {
    u8 modifiers = 0u;
    bool caps_lock = false;
    StaticArray<u8, 6> keys{};
};

// Decodes an 8-byte USB HID Boot Keyboard report into press/release events and UTF-8/ANSI text.
// Returns the number of events written to `out_events`, and sets `out_text_len`.
[[nodiscard]] usize decode_hid_boot_keyboard_report(ByteRef report8,
                                                    UsbKeyboardState& state,
                                                    MutArrayRef<UsbKeyEvent> out_events,
                                                    MutStringRef out_text,
                                                    usize& out_text_len) noexcept;

struct UsbPointerEvent {
    u8 buttons = 0u;
    i16 dx = 0;
    i16 dy = 0;
    i8 wheel = 0;
    u16 abs_x = 0u;
    u16 abs_y = 0u;
    bool is_absolute = false;
};

// Decodes either a boot mouse relative report (3..4 bytes) or a QEMU usb-tablet absolute report (6 bytes).
[[nodiscard]] Optional<UsbPointerEvent> decode_hid_pointer_report(ByteRef report,
                                                                  bool is_absolute_tablet) noexcept;

#if defined(KEEL_FREESTANDING)

class UsbHidKeyboard {
public:
    static constexpr usize kRingSlots = 16u;
    static constexpr usize kSlotStride = 64u;

    UsbHidKeyboard() noexcept = default;
    ~UsbHidKeyboard() noexcept { shutdown(); }

    UsbHidKeyboard(const UsbHidKeyboard&) = delete;
    UsbHidKeyboard& operator=(const UsbHidKeyboard&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages,
                             XhciController& xhci,
                             const UsbDeviceRecord& dev) noexcept;
    void shutdown() noexcept;

    void attach_console(FramebufferConsole* console) noexcept { m_console = console; }

    // Polls completed Interrupt IN reports, forwarding decoded characters to any attached console.
    [[nodiscard]] usize poll(MutArrayRef<UsbKeyEvent> out_events = {}) noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] u8 slot_id() const noexcept { return m_slot_id; }
    [[nodiscard]] u64 report_count() const noexcept { return m_report_count; }

private:
    XhciController* m_xhci = nullptr;
    FramebufferConsole* m_console = nullptr;
    u8 m_slot_id = 0u;
    u8 m_ep_in = 0u;
    u16 m_mps = 8u;
    bool m_initialized = false;
    u8 m_head = 0u;
    u8 m_in_flight = 0u;
    u64 m_report_count = 0u;
    StaticArray<u64, kRingSlots> m_slot_trb_phys{};
    DmaBuffer m_dma{};
    UsbKeyboardState m_state{};
};

class UsbHidPointer {
public:
    static constexpr usize kRingSlots = 16u;
    static constexpr usize kSlotStride = 64u;

    UsbHidPointer() noexcept = default;
    ~UsbHidPointer() noexcept { shutdown(); }

    UsbHidPointer(const UsbHidPointer&) = delete;
    UsbHidPointer& operator=(const UsbHidPointer&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages,
                             XhciController& xhci,
                             const UsbDeviceRecord& dev) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] Optional<UsbPointerEvent> poll() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool is_absolute() const noexcept { return m_is_absolute; }
    [[nodiscard]] u8 slot_id() const noexcept { return m_slot_id; }

private:
    XhciController* m_xhci = nullptr;
    u8 m_slot_id = 0u;
    u8 m_ep_in = 0u;
    u16 m_mps = 8u;
    bool m_is_absolute = false;
    bool m_initialized = false;
    u8 m_head = 0u;
    u8 m_in_flight = 0u;
    StaticArray<u64, kRingSlots> m_slot_trb_phys{};
    DmaBuffer m_dma{};
};

#endif // KEEL_FREESTANDING

} // namespace keel::bare
