#pragma once

#include "keel/array.h"
#include "keel/bare/net_device.h"
#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/optional.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/static_array.h"
#include "keel/string.h"

namespace keel::bare {

class XhciController;

// Values match xHCI Slot Context Speed field (PSIV defaults).
enum class UsbSpeed : u8 {
    Unknown = 0,
    Full = 1,
    Low = 2,
    High = 3,
    Super = 4,
    SuperPlus = 5,
};

enum class UsbEndpointType : u8 {
    Control = 0,
    Isochronous = 1,
    Bulk = 2,
    Interrupt = 3,
};

enum class UsbIsochSyncType : u8 {
    None = 0,
    Async = 1,
    Adaptive = 2,
    Sync = 3,
};

enum class UsbIsochUsageType : u8 {
    Data = 0,
    Feedback = 1,
    ImplicitFeedbackData = 2,
};

struct UsbSetupPacket {
    u8 request_type = 0u;
    u8 request = 0u;
    u16 value = 0u;
    u16 index = 0u;
    u16 length = 0u;
};
static_assert(sizeof(UsbSetupPacket) == 8u, "UsbSetupPacket must be 8 bytes");

struct UsbDeviceDescriptor {
    u16 bcd_usb = 0u;
    u8 dev_class = 0u;
    u8 dev_subclass = 0u;
    u8 dev_protocol = 0u;
    u8 max_packet_size0 = 0u;
    u16 vendor_id = 0u;
    u16 product_id = 0u;
    u16 bcd_device = 0u;
    u8 i_manufacturer = 0u;
    u8 i_product = 0u;
    u8 i_serial = 0u;
    u8 num_configurations = 0u;
};

struct UsbEndpointInfo {
    u8 addr = 0u;            // e.g. 0x81 = EP1 IN, 0x02 = EP2 OUT
    u8 dci = 0u;             // xHCI Device Context Index (2..31)
    UsbEndpointType type = UsbEndpointType::Control;
    UsbIsochSyncType isoch_sync = UsbIsochSyncType::None;
    UsbIsochUsageType isoch_usage = UsbIsochUsageType::Data;
    u16 max_packet_size = 0u; // Base MPS (bits [10:0] of wMaxPacketSize)
    u8 extra_tx_per_uframe = 0u; // HS transactions per microframe minus 1 (bits [12:11])
    u8 max_burst = 0u;        // SS Companion bMaxBurst
    u8 interval = 0u;         // Descriptor bInterval
    u8 synch_address = 0u;    // UAC 1.0 9-byte Endpoint bSynchAddress (0 if absent)
    u32 ss_bytes_per_interval = 0u;
    u32 cs_offset = 0u;       // Offset inside raw config descriptor for class-specific 0x25 descriptors
    u32 cs_length = 0u;

    [[nodiscard]] constexpr bool is_in() const noexcept { return (addr & 0x80u) != 0u; }
    [[nodiscard]] constexpr u8 ep_num() const noexcept { return as<u8>(addr & 0x0Fu); }
    [[nodiscard]] constexpr u32 max_esit_payload() const noexcept {
        if (ss_bytes_per_interval > 0u) return ss_bytes_per_interval;
        return as<u32>(max_packet_size) * (as<u32>(extra_tx_per_uframe) + 1u);
    }
};

struct UsbInterfaceAltInfo {
    static constexpr usize kMaxEndpoints = 12u;

    u8 iface_num = 0u;
    u8 alt_setting = 0u;
    u8 class_code = 0u;
    u8 subclass = 0u;
    u8 protocol = 0u;
    u8 i_interface = 0u;
    u16 hid_report_desc_len = 0u; // wDescriptorLength for HID Report Descriptor (0x22) from class descriptor 0x21
    u32 cs_offset = 0u; // Offset inside raw config descriptor for class-specific 0x24 descriptors
    u32 cs_length = 0u;
    StaticArray<UsbEndpointInfo, kMaxEndpoints> endpoints{};
    usize endpoint_count = 0u;

    [[nodiscard]] const UsbEndpointInfo* find_endpoint(UsbEndpointType type,
                                                       bool is_in,
                                                       Optional<UsbIsochUsageType> usage = kNullOpt) const noexcept;
};

struct UsbIadInfo {
    u8 first_iface = 0u;
    u8 iface_count = 0u;
    u8 fn_class = 0u;
    u8 fn_subclass = 0u;
    u8 fn_protocol = 0u;
    u8 i_function = 0u;
};

struct UsbParsedConfig {
    static constexpr usize kMaxInterfaceAlts = 32u;
    static constexpr usize kMaxIads = 8u;

    u8 config_value = 0u;
    u8 num_interfaces = 0u;
    u8 attributes = 0u;
    u16 total_length = 0u;
    StaticArray<UsbIadInfo, kMaxIads> iads{};
    usize iad_count = 0u;
    StaticArray<UsbInterfaceAltInfo, kMaxInterfaceAlts> alts{};
    usize alt_count = 0u;

    [[nodiscard]] const UsbInterfaceAltInfo* find_alt(u8 iface_num, u8 alt_setting) const noexcept;
    [[nodiscard]] const UsbInterfaceAltInfo* find_class_alt(u8 cls,
                                                            Optional<u8> sub = kNullOpt,
                                                            Optional<u8> proto = kNullOpt) const noexcept;
};

[[nodiscard]] constexpr u8 usb_ep_dci(u8 ep_addr) noexcept {
    const u8 ep_num = as<u8>(ep_addr & 0x0Fu);
    if (ep_num == 0u) return 1u;
    return as<u8>(ep_num * 2u + (((ep_addr & 0x80u) != 0u) ? 1u : 0u));
}

// Parses a raw USB Device Descriptor (18 bytes).
[[nodiscard]] Result<UsbDeviceDescriptor> parse_usb_device_descriptor(ByteRef raw18) noexcept;

// Bounds-checked parser for a complete USB Configuration Descriptor (including IAD, alt-settings,
// endpoints, SS Endpoint Companions, and class-specific 0x24/0x25 functional descriptor slices).
[[nodiscard]] Result<UsbParsedConfig> parse_usb_configuration(ByteRef raw_cfg) noexcept;

// Scores multi-configuration devices so standard classes (Audio, CDC-ECM, HID, MSC BOT, Hub)
// are preferred over vendor-specific / RNDIS configurations.
[[nodiscard]] usize select_best_usb_configuration(ArrayRef<UsbParsedConfig> configs) noexcept;

// Decodes a USB UTF-16LE String Descriptor (bLength, bDescriptorType=0x03, UTF-16LE chars) into UTF-8.
[[nodiscard]] StringRef decode_usb_string_utf16le(ByteRef raw_str_desc, MutStringRef out_utf8) noexcept;

// Parses a 12-hex-digit MAC string (as used by USB CDC-ECM iMACAddress, e.g. "525400123458").
[[nodiscard]] Optional<MacAddr> parse_usb_hex_mac(StringRef hex12) noexcept;

// ============================================================================
// Enumerated Device Registry & USB Hub Helpers
// ============================================================================

struct UsbDeviceRecord {
    u8 slot_id = 0u;
    u8 parent_slot_id = 0u; // 0 = root hub
    u8 root_port = 0u;      // 1-based root hub port
    u8 hub_port = 0u;       // 1-based downstream port on parent hub (0 if root-attached)
    u8 tier = 1u;           // 1 = root, 2 = behind 1 hub, ...
    u8 tt_hub_slot = 0u;    // High-Speed TT Hub Slot ID (for LS/FS behind HS Hub)
    u8 tt_port = 0u;        // High-Speed TT Port Number
    u32 route_string = 0u;  // 20-bit xHCI Route String
    UsbSpeed speed = UsbSpeed::Unknown;
    UsbDeviceDescriptor dev_desc{};
    FixedString<64> manufacturer{};
    FixedString<64> product{};
    FixedString<64> serial{};
    UsbParsedConfig active_config{};
    Array<u8> raw_config_bytes{};

    [[nodiscard]] ByteRef slice_raw_config(u32 offset, u32 length) const noexcept {
        if (length == 0u || as<usize>(offset) > raw_config_bytes.size() ||
            as<usize>(length) > raw_config_bytes.size() - as<usize>(offset)) {
            return {};
        }
        return ByteRef(raw_config_bytes.data() + as<usize>(offset), as<usize>(length));
    }

    [[nodiscard]] bool is_hub() const noexcept {
        if (dev_desc.dev_class == 0x09u) return true;
        return active_config.find_class_alt(0x09u) != nullptr;
    }
};

#if defined(KEEL_FREESTANDING)

// External USB Hub (Class 0x09) enumeration helper (declared in usb.h, defined in usb_hub.cpp).
[[nodiscard]] Error usb_enumerate_hub_children(PageBitmapAllocator& pages,
                                               XhciController& xhci,
                                               class UsbBus& bus,
                                               usize hub_dev_index);

struct UsbHotplugSummary {
    usize added = 0u;
    usize removed = 0u;
};

class UsbBus {
public:
    static constexpr usize kMaxDevices = 32u;

    UsbBus() noexcept = default;
    UsbBus(const UsbBus&) = delete;
    UsbBus& operator=(const UsbBus&) = delete;

    // Enumerates all root hub ports and recursively enumerates external USB Hubs.
    [[nodiscard]] Result<usize> enumerate(PageBitmapAllocator& pages, XhciController& xhci);
    // Polls xHCI root ports for connect/disconnect changes and updates m_devices dynamically.
    [[nodiscard]] UsbHotplugSummary poll_hotplug(PageBitmapAllocator& pages);
    // Forces a retry on any connected root port that has not yet enumerated cleanly.
    void request_rescan() noexcept {
        m_force_rescan = true;
        m_port_fail_strikes.fill(0u);
    }
    // Tears down all devices attached behind `root_port` (descending tier order) and disables their slots.
    usize disconnect_root_port(u8 root_port) noexcept;
    void shutdown() noexcept;

    void set_bus_id(u8 id) noexcept { m_bus_id = id; }
    [[nodiscard]] u8 bus_id() const noexcept { return m_bus_id; }

    [[nodiscard]] XhciController* controller() const noexcept { return m_xhci; }
    [[nodiscard]] ArrayRef<UsbDeviceRecord> devices() const noexcept {
        return ArrayRef<UsbDeviceRecord>(m_devices.data(), m_devices.size());
    }
    [[nodiscard]] const UsbDeviceRecord* find_by_slot(u8 slot_id) const noexcept;
    [[nodiscard]] const UsbDeviceRecord* find_by_interface_class(u8 cls,
                                                                 Optional<u8> sub = kNullOpt,
                                                                 Optional<u8> proto = kNullOpt,
                                                                 usize index = 0u) const noexcept;

    // Enumerates a single newly-reset device and registers it in m_devices; returns index.
    [[nodiscard]] Result<usize> register_device(u8 parent_slot_id,
                                                u8 root_port,
                                                u8 hub_port,
                                                u8 tier,
                                                u32 route_string,
                                                UsbSpeed speed,
                                                u8 tt_hub_slot,
                                                u8 tt_port);

    // Standard USB control helpers.
    [[nodiscard]] Error get_string_descriptor(u8 slot_id, u8 str_index, MutStringRef out_utf8) noexcept;
    [[nodiscard]] Error set_interface(u8 slot_id, u8 iface_num, u8 alt_setting) noexcept;
    [[nodiscard]] Error clear_endpoint_halt(u8 slot_id, u8 ep_addr) noexcept;

private:
    XhciController* m_xhci = nullptr;
    u8 m_bus_id = 0u;
    bool m_force_rescan = false;
    u32 m_hotplug_idle_ticks = 0u;
    StaticArray<u8, 64> m_port_fail_strikes{};
    Array<UsbDeviceRecord> m_devices{};
};

#endif // KEEL_FREESTANDING

} // namespace keel::bare
