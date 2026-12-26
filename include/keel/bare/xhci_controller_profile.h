#pragma once

#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/string.h"

#if defined(KEEL_FREESTANDING)
#include "keel/bare/pcie.h"
#endif

namespace keel::bare {

struct XhciControllerMatch {
    u16 vendor_id = 0u;
    u16 device_id = 0xFFFFu; // 0xFFFF matches any device ID for vendor_id
};

// Static, zero-allocation profile describing vendor/controller-specific xHCI quirks and hooks.
// Standard xHCI 1.0/1.2 controllers require no profile at all ("one isolated file per controller").
struct XhciControllerProfile {
    StringRef name{};
    u32 match_priority = 100u; // Higher priority wins; exact device_id adds +1000 bonus
    ArrayRef<XhciControllerMatch> matches{};
    bool use_explicit_isoch_frame_id = false;
    bool is_virtualized = false;

#if defined(KEEL_FREESTANDING)
    void (*pre_reset)(PcieBus& pci,
                      const PcieDeviceInfo& dev,
                      volatile u8* bar0,
                      usize bar0_len,
                      usize op_off,
                      u32 hccparams1) noexcept = nullptr;
    void (*post_reset)(PcieBus& pci,
                       const PcieDeviceInfo& dev,
                       volatile u8* bar0,
                       usize bar0_len,
                       usize op_off,
                       u32 hccparams1) noexcept = nullptr;
#endif
};

[[nodiscard]] Error register_xhci_controller_profile(const XhciControllerProfile& profile) noexcept;
void register_builtin_xhci_controller_profiles() noexcept;
[[nodiscard]] const XhciControllerProfile* find_xhci_controller_profile(u16 vendor_id,
                                                                        u16 device_id) noexcept;

// Built-in isolated xHCI controller profiles (src/usb/controllers/xhci_*.cpp).
[[nodiscard]] const XhciControllerProfile& xhci_profile_intel_pch() noexcept;
[[nodiscard]] const XhciControllerProfile& xhci_profile_amd_fch() noexcept;
[[nodiscard]] const XhciControllerProfile& xhci_profile_qemu() noexcept;

// Portable, host-testable Intel PCH xHCI helpers.
[[nodiscard]] bool intel_xhci_is_switchable_pci_id(u16 device_id) noexcept;
[[nodiscard]] u32 intel_xhci_sanitize_usblegctlsts(u32 raw_legctlsts) noexcept;

} // namespace keel::bare
