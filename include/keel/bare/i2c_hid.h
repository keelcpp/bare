#pragma once

#include "keel/bare/gpu_hal.h"
#include "keel/bare/pcie.h"
#include "keel/bare/usb_hid.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/static_array.h"
#include "keel/sync.h"

namespace keel::bare {

/// Synopsys DesignWare APB I2C master controller (Intel LPSS PCI 0x8086:0x0C80 & AMD FCH MMIO).
class DwI2cController {
public:
    DwI2cController() noexcept = default;
    ~DwI2cController() noexcept { shutdown(); }

    DwI2cController(const DwI2cController&) = delete;
    DwI2cController& operator=(const DwI2cController&) = delete;

    /// Initializes over a caller-provided `GpuMmioIo` (used on Host MockMMIO and bare-metal).
    /// When `is_intel_lpss` is true, wakes LPSS_PRIV_RESETS (BAR0 + 0x204 = 0x07).
    [[nodiscard]] Error init_mmio(GpuMmioIo& mmio, bool is_intel_lpss = false) noexcept;

#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_pci(PcieBus& bus, const PcieDeviceInfo& dev) noexcept;
    [[nodiscard]] Error init_phys(u64 mmio_phys, usize map_bytes = 0x1000u) noexcept;
#endif

    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }

    /// Writes `tx` (if non-empty) and optionally reads `rx` bytes using repeated START.
    [[nodiscard]] Error write_read(u16 addr7, ByteRef tx, MutByteRef rx) noexcept;
    [[nodiscard]] Error write(u16 addr7, ByteRef tx) noexcept {
        return write_read(addr7, tx, MutByteRef{});
    }
    [[nodiscard]] Error read(u16 addr7, MutByteRef rx) noexcept {
        return write_read(addr7, ByteRef{}, rx);
    }

private:
    [[nodiscard]] Error wait_disabled() noexcept;
    [[nodiscard]] Error set_target(u16 addr7) noexcept;

    Mutex m_mu{};
    bool m_initialized = false;
    bool m_is_lpss = false;
    GpuMmioIo* m_mmio = nullptr;
    LiveMmioIo m_live_mmio{};
    u8* m_mapped = nullptr;
    usize m_mapped_bytes = 0u;
    u16 m_cur_target = 0xFFFFu;
};

/// Parsed 30-byte Microsoft HID-over-I2C v1.0 descriptor.
struct I2cHidDescriptor {
    u16 desc_length = 0u;
    u16 bcd_version = 0u;
    u16 report_desc_length = 0u;
    u16 report_desc_register = 0u;
    u16 input_register = 0u;
    u16 max_input_length = 0u;
    u16 output_register = 0u;
    u16 max_output_length = 0u;
    u16 command_register = 0u;
    u16 data_register = 0u;
    u16 vendor_id = 0u;
    u16 product_id = 0u;
    u16 version_id = 0u;
};

/// Validates and parses the 30-byte HID-over-I2C descriptor (`wHIDDescLength == 30`, `bcdVersion == 0x0100`).
[[nodiscard]] bool parse_i2c_hid_descriptor(ByteRef bytes, I2cHidDescriptor& out) noexcept;

/// Precision Touchpad (PTP) contact report layout extracted from a HID Report Descriptor.
struct PtpContactField {
    u16 tip_bit = 0u;
    u16 conf_bit = 0u;
    bool has_conf = false;
    u16 id_bit = 0u;
    u8 id_bits = 0u;
    u16 x_bit = 0u;
    u8 x_bits = 0u;
    i32 x_min = 0;
    i32 x_max = 1000;
    u16 y_bit = 0u;
    u8 y_bits = 0u;
    i32 y_min = 0;
    i32 y_max = 1000;
    bool valid = false;
};

struct PtpReportLayout {
    static constexpr usize kMaxContacts = 5u;

    bool valid = false;
    u8 report_id = 0u;
    bool uses_report_id = false;
    u8 input_mode_report_id = 0u;
    bool has_input_mode = false;
    bool has_button = false;
    u16 button_bit = 0u;
    bool has_contact_count = false;
    u16 contact_count_bit = 0u;
    u8 contact_count_bits = 0u;
    u32 contact_field_count = 0u;
    StaticArray<PtpContactField, kMaxContacts> contacts{};
};

/// Parses a HID Report Descriptor looking for Windows Precision Touchpad (Digitizer/Touch Pad) fields.
[[nodiscard]] bool parse_ptp_report_descriptor(ByteRef desc, PtpReportLayout& out) noexcept;

/// Microsoft HID-over-I2C v1.0 Touchpad driver supporting both Boot Mouse and PTP multi-touch modes.
class I2cHidTouchpad {
public:
    I2cHidTouchpad() noexcept = default;

    /// Probes and initializes a touchpad at `(addr7, hid_desc_reg)` over `i2c`.
    [[nodiscard]] Error init(DwI2cController& i2c, u16 addr7, u16 hid_desc_reg) noexcept;

    /// Probes ACPI-discovered hints first, then standard ELAN/Synaptics/FocalTech addresses.
    [[nodiscard]] Error init_auto_probe(DwI2cController& i2c,
                                        ArrayRef<u16> hint_addrs = {},
                                        ArrayRef<u16> hint_regs = {}) noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool is_ptp_mode() const noexcept { return m_ptp_mode; }
    [[nodiscard]] u16 slave_addr() const noexcept { return m_addr7; }
    [[nodiscard]] const I2cHidDescriptor& descriptor() const noexcept { return m_desc; }

    /// Polls one input report over I2C and decodes it into `out_ev`.
    [[nodiscard]] bool poll(UsbPointerEvent& out_ev) noexcept;

    /// Portable packet decoder (testable directly on Host without hardware I2C).
    /// Handles 2-byte I2C-HID length prefix, PTP 1-finger move / tap-to-click / 2-finger scroll,
    /// and standard relative/absolute mouse reports.
    [[nodiscard]] bool feed_input_report(ByteRef packet, u64 now_ns, UsbPointerEvent& out_ev) noexcept;

    /// Configures a PTP layout directly (used by deterministic host unit tests).
    void set_ptp_layout_for_test(const PtpReportLayout& layout) noexcept {
        m_ptp = layout;
        m_ptp_mode = layout.valid;
        m_initialized = true;
    }

private:
    [[nodiscard]] Error send_reset_cmd() noexcept;
    [[nodiscard]] Error send_set_power(bool on) noexcept;
    [[nodiscard]] Error send_set_feature_input_mode(u8 report_id, u8 mode) noexcept;

    Mutex m_mu{};
    DwI2cController* m_i2c = nullptr;
    u16 m_addr7 = 0u;
    u16 m_desc_reg = 0x0001u;
    I2cHidDescriptor m_desc{};
    HidReportLayout m_mouse_layout{};
    PtpReportLayout m_ptp{};
    bool m_initialized = false;
    bool m_ptp_mode = false;

    // PTP gesture state
    bool m_prev_active = false;
    u8 m_prev_count = 0u;
    u8 m_prev_btn = 0u;
    i32 m_prev_x0 = 0;
    i32 m_prev_y0 = 0;
    i32 m_prev_avg_y = 0;
    i32 m_rem_x = 0;
    i32 m_rem_y = 0;
    i32 m_rem_scroll_y = 0;
    i32 m_scroll_accum = 0;
    i32 m_tap_move_accum = 0;
    u64 m_touch_down_ns = 0u;
    u64 m_last_idle_poll_ns = 0u;
    bool m_tap_pending = false;
    u8 m_tap_pulse = 0u;
    StaticArray<u8, 128> m_rx_buf{};
};

} // namespace keel::bare
