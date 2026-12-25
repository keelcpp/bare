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

enum class HidFieldKind : u8 {
    None = 0u,
    Buttons = 1u,
    PointerX = 2u,
    PointerY = 3u,
    Wheel = 4u,
    TipSwitch = 5u,
    KeyModifiers = 6u,
    KeyArray = 7u,
    KeyBitmap = 8u,
};

struct HidFieldDesc {
    u8 report_id = 0u;
    HidFieldKind kind = HidFieldKind::None;
    bool is_relative = false;
    bool is_signed = false;
    u16 bit_offset = 0u;   // Bit offset AFTER optional 8-bit Report ID prefix
    u8 bit_size = 0u;      // 1..32 bits per item
    u8 report_count = 0u;  // Number of items in this field
    u16 usage_base = 0u;   // Starting button number or keyboard usage (for KeyBitmap/KeyModifiers)
    i32 logical_min = 0;
    i32 logical_max = 0;
};

struct HidReportLayout {
    static constexpr usize kMaxFields = 32u;

    bool valid = false;
    bool uses_report_id = false;
    bool has_keyboard = false;
    bool has_pointer = false;
    bool pointer_is_absolute = false;
    u32 field_count = 0u;
    StaticArray<HidFieldDesc, kMaxFields> fields{};
};

// Parses a USB HID 1.11 Report Descriptor (type 0x22) into a zero-heap `HidReportLayout`.
[[nodiscard]] bool parse_hid_report_descriptor(ByteRef desc, HidReportLayout& out) noexcept;

// Bit-accurate little-endian HID field extractors.
[[nodiscard]] u32 extract_hid_bits_unsigned(ByteRef payload, u32 bit_offset, u8 bit_size) noexcept;
[[nodiscard]] i32 extract_hid_bits_signed(ByteRef payload, u32 bit_offset, u8 bit_size) noexcept;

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

// Decodes a keyboard report using a parsed HID Report Descriptor layout (supports Report ID,
// 6KRO/N-byte key arrays, and NKRO bitmaps), falling back to Boot Protocol when layout has no keyboard.
[[nodiscard]] usize decode_hid_keyboard_report_ex(const HidReportLayout& layout,
                                                  ByteRef report,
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

// Decodes a mouse/tablet/touchscreen report using a parsed HID Report Descriptor layout (supports
// Report ID, arbitrary bit widths, signed relative X/Y/Wheel, and normalized 0..32767 absolute X/Y),
// falling back to Boot Mouse / absolute tablet decoding when layout has no pointer fields.
[[nodiscard]] Optional<UsbPointerEvent> decode_hid_pointer_report_ex(const HidReportLayout& layout,
                                                                     ByteRef report,
                                                                     bool fallback_abs_tablet) noexcept;

#if defined(KEEL_FREESTANDING)

// Fetches and parses HID Report Descriptor (0x22) for `iface_num` on `slot_id`.
[[nodiscard]] bool fetch_hid_report_descriptor(XhciController& xhci,
                                               u8 slot_id,
                                               u8 iface_num,
                                               u16 hint_len,
                                               HidReportLayout& out_layout) noexcept;

class UsbHidKeyboard {
public:
    static constexpr usize kRingSlots = 16u;
    static constexpr usize kSlotStride = 64u;
    static constexpr usize kCompanionPointerQueueSize = 16u;

    UsbHidKeyboard() noexcept = default;
    ~UsbHidKeyboard() noexcept { shutdown(); }

    UsbHidKeyboard(const UsbHidKeyboard&) = delete;
    UsbHidKeyboard& operator=(const UsbHidKeyboard&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages,
                             XhciController& xhci,
                             const UsbDeviceRecord& dev,
                             const UsbInterfaceAltInfo* iface_override = nullptr,
                             const HidReportLayout* layout_override = nullptr) noexcept;
    void shutdown() noexcept;

    void attach_console(FramebufferConsole* console) noexcept { m_console = console; }

    // Polls completed Interrupt IN reports, forwarding decoded characters to any attached console.
    [[nodiscard]] usize poll(MutArrayRef<UsbKeyEvent> out_events = {}) noexcept;

    [[nodiscard]] bool has_companion_pointer() const noexcept {
        return m_initialized && m_layout.valid && m_layout.has_pointer;
    }
    [[nodiscard]] Optional<UsbPointerEvent> pop_companion_pointer() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] u8 slot_id() const noexcept { return m_slot_id; }
    [[nodiscard]] u8 iface_num() const noexcept { return m_iface_num; }
    [[nodiscard]] u64 report_count() const noexcept { return m_report_count; }

private:
    void push_companion_pointer(const UsbPointerEvent& ev) noexcept;

    XhciController* m_xhci = nullptr;
    FramebufferConsole* m_console = nullptr;
    u8 m_slot_id = 0u;
    u8 m_iface_num = 0u;
    u8 m_ep_in = 0u;
    u16 m_mps = 8u;
    bool m_initialized = false;
    u8 m_head = 0u;
    u8 m_in_flight = 0u;
    u64 m_report_count = 0u;
    StaticArray<u64, kRingSlots> m_slot_trb_phys{};
    DmaBuffer m_dma{};
    UsbKeyboardState m_state{};
    HidReportLayout m_layout{};
    StaticArray<UsbPointerEvent, kCompanionPointerQueueSize> m_ptr_queue{};
    u8 m_ptr_head = 0u;
    u8 m_ptr_count = 0u;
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
                             const UsbDeviceRecord& dev,
                             const UsbInterfaceAltInfo* iface_override = nullptr,
                             const HidReportLayout* layout_override = nullptr) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] Optional<UsbPointerEvent> poll() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool is_absolute() const noexcept { return m_is_absolute; }
    [[nodiscard]] u8 slot_id() const noexcept { return m_slot_id; }
    [[nodiscard]] u8 iface_num() const noexcept { return m_iface_num; }

private:
    XhciController* m_xhci = nullptr;
    u8 m_slot_id = 0u;
    u8 m_iface_num = 0u;
    u8 m_ep_in = 0u;
    u16 m_mps = 8u;
    bool m_is_absolute = false;
    bool m_initialized = false;
    u8 m_head = 0u;
    u8 m_in_flight = 0u;
    StaticArray<u64, kRingSlots> m_slot_trb_phys{};
    DmaBuffer m_dma{};
    HidReportLayout m_layout{};
};

#endif // KEEL_FREESTANDING

} // namespace keel::bare
