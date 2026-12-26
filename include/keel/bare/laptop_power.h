#pragma once

#include "keel/core.h"

namespace keel::bare {

struct LaptopTelemetrySnapshot {
    i32 cpu_temp_c = -1;
    u32 cpu_freq_mhz = 0u;
    i32 battery_percent = -1;
    bool ac_online = true;
    bool battery_present = false;
    u8 backlight_percent = 100u;
};

/// Encodes ACPI PM1x_CNT value for entering S5 Soft-Off (`SLP_TYP << 10 | SLP_EN`).
[[nodiscard]] constexpr u16 encode_acpi_pm1_s5_control(u8 slp_typ) noexcept {
    return as<u16>((as<u16>(slp_typ & 0x7u) << 10u) | (u16{1} << 13u));
}

/// Samples CPU temperature (Intel DTS MSR / AMD Zen SMN), base frequency, and ACPI EC power state.
[[nodiscard]] LaptopTelemetrySnapshot sample_laptop_telemetry(u8 current_backlight_pct = 100u) noexcept;

/// Requests clean ACPI S5 power-off (with hypervisor fallback), halting if power-off does not return.
void system_power_off() noexcept;

/// Requests clean system reboot (`FADT RESET_REG` -> PCI `0xCF9` -> `i8042 0xFE`).
void system_reboot() noexcept;

} // namespace keel::bare
