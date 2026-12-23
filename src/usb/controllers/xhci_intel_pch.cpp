#include "keel/bare/xhci_controller_profile.h"

#if defined(KEEL_FREESTANDING)
#include "keel/bare/irq.h"
#endif

namespace keel::bare {

bool intel_xhci_is_switchable_pci_id(u16 device_id) noexcept {
    // Matches Linux usb_is_intel_switchable_xhci(): only legacy dual EHCI/xHCI PCHs
    // expose PCI offsets 0xD0..0xDC (XUSB2PR, XUSB2PRM, USB3_PSSEN, USB3PRM).
    switch (device_id) {
    case 0x1E31u: // Panther Point (7 Series)
    case 0x8C31u: // Lynx Point (8 Series)
    case 0x8CB1u: // Wildcat Point (9 Series)
    case 0x9C31u: // Lynx Point-LP
    case 0x9CB1u: // Wildcat Point-LP
    case 0x0F35u: // BayTrail
    case 0x22B5u: // Braswell / Cherry Trail
        return true;
    default:
        return false;
    }
}

u32 intel_xhci_sanitize_usblegctlsts(u32 raw_legctlsts) noexcept {
    // Preserve RO status bits [20:16], clear all SMI enable bits (0, 4, 13, 14, 15, ...),
    // and write-1-to-clear SMI status bits [31:29] (OS Ownership, PCI Command, BAR).
    constexpr u32 kRoStatusMask = 0x001F0000u;
    constexpr u32 kRw1cSmiStatusMask = 0xE0000000u;
    return (raw_legctlsts & kRoStatusMask) | kRw1cSmiStatusMask;
}

namespace {

constexpr XhciControllerMatch kIntelPchMatches[] = {
    {0x8086u, 0xFFFFu},
};

#if defined(KEEL_FREESTANDING)

constexpr u16 kPciRegXusb2Pr = 0xD0u;
constexpr u16 kPciRegXusb2Prm = 0xD4u;
constexpr u16 kPciRegUsb3Pssen = 0xD8u;
constexpr u16 kPciRegUsb3Prm = 0xDCu;

void intel_pch_route_switchable_ports(PcieBus& pci, const PcieDeviceInfo& dev) noexcept {
    if (!intel_xhci_is_switchable_pci_id(dev.device_id)) {
        return;
    }
    const u32 usb3_mask = pci.read_cfg32(dev.bdf, kPciRegUsb3Prm);
    pci.write_cfg32(dev.bdf, kPciRegUsb3Pssen, usb3_mask);
    const u32 usb2_mask = pci.read_cfg32(dev.bdf, kPciRegXusb2Prm);
    pci.write_cfg32(dev.bdf, kPciRegXusb2Pr, usb2_mask);
}

void intel_pch_pre_reset(PcieBus& pci,
                         const PcieDeviceInfo& dev,
                         volatile u8* bar0,
                         usize bar0_len,
                         usize /*op_off*/,
                         u32 hccparams1) noexcept {
    if (!bar0) return;

    // Ensure Intel SMM legacy SMIs are completely disarmed and acknowledged.
    usize off = as<usize>((hccparams1 >> 16) & 0xFFFFu) << 2;
    for (u32 iter = 0u; off != 0u && off + 8u <= bar0_len && iter < 64u; ++iter) {
        auto* legsup = reinterpret_cast<volatile u32*>(const_cast<u8*>(bar0) + off);
        const u32 dw0 = *legsup;
        const u8 cap_id = as<u8>(dw0 & 0xFFu);
        const u8 next = as<u8>((dw0 >> 8) & 0xFFu);
        if (cap_id == 1u) {
            *legsup = dw0 | (1u << 24);
            for (u32 tries = 0u; tries < 200u; ++tries) {
                if ((*legsup & (1u << 16)) == 0u) break;
                sleep_us(500u);
            }
            auto* legctl = reinterpret_cast<volatile u32*>(const_cast<u8*>(bar0) + off + 4u);
            *legctl = intel_xhci_sanitize_usblegctlsts(*legctl);
        }
        if (next == 0u) break;
        off += as<usize>(next) << 2;
    }

    intel_pch_route_switchable_ports(pci, dev);
}

void intel_pch_post_reset(PcieBus& pci,
                          const PcieDeviceInfo& dev,
                          volatile u8* /*bar0*/,
                          usize /*bar0_len*/,
                          usize /*op_off*/,
                          u32 /*hccparams1*/) noexcept {
    intel_pch_route_switchable_ports(pci, dev);
}

#endif // KEEL_FREESTANDING

constinit const XhciControllerProfile kIntelPchProfile = {
    StringRef("intel-pch-xhci"),
    50u,
    ArrayRef<XhciControllerMatch>(kIntelPchMatches, sizeof(kIntelPchMatches) / sizeof(kIntelPchMatches[0])),
    false,
    false,
#if defined(KEEL_FREESTANDING)
    &intel_pch_pre_reset,
    &intel_pch_post_reset,
#endif
};

} // namespace

const XhciControllerProfile& xhci_profile_intel_pch() noexcept {
    return kIntelPchProfile;
}

} // namespace keel::bare
