#include "keel/bare/xhci_controller_profile.h"

namespace keel::bare {

namespace {

// QEMU virtual xHCI controller (hw/usb/hcd-xhci.c, PCI 1B36:000D).
// Using explicit sequential 11-bit Frame IDs (with SIA=1 guard across MFINDEX wrap)
// prevents QEMU's xhci_calc_iso_kick SIA re-anchor quirk from skipping 1-ms USB audio slots
// when host timer dispatches overshoot.
constexpr XhciControllerMatch kQemuXhciMatches[] = {
    {0x1B36u, 0x000Du},
};

constexpr XhciControllerProfile kQemuXhciProfile{
    StringRef("qemu-xhci"),
    200u,
    ArrayRef<XhciControllerMatch>(kQemuXhciMatches, sizeof(kQemuXhciMatches) / sizeof(kQemuXhciMatches[0])),
    true,
    true,
#if defined(KEEL_FREESTANDING)
    nullptr,
    nullptr,
#endif
};

} // namespace

const XhciControllerProfile& xhci_profile_qemu() noexcept {
    return kQemuXhciProfile;
}

} // namespace keel::bare
