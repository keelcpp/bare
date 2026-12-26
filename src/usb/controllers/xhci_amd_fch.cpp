#include "keel/bare/xhci_controller_profile.h"

#if defined(KEEL_FREESTANDING)
#include "keel/bare/irq.h"
#endif

namespace keel::bare {

namespace {

constexpr XhciControllerMatch kAmdFchMatches[] = {
    {0x1022u, 0xFFFFu},
};

#if defined(KEEL_FREESTANDING)
void amd_fch_pre_reset(PcieBus& /*pci*/,
                       const PcieDeviceInfo& /*dev*/,
                       volatile u8* bar0,
                       usize bar0_len,
                       usize /*op_off*/,
                       u32 hccparams1) noexcept {
    if (!bar0) return;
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
}
#endif

constinit const XhciControllerProfile kAmdFchProfile = {
    StringRef("amd-fch-xhci"),
    50u,
    ArrayRef<XhciControllerMatch>(kAmdFchMatches, sizeof(kAmdFchMatches) / sizeof(kAmdFchMatches[0])),
    false,
    false,
#if defined(KEEL_FREESTANDING)
    &amd_fch_pre_reset,
    nullptr,
#endif
};

} // namespace

const XhciControllerProfile& xhci_profile_amd_fch() noexcept {
    return kAmdFchProfile;
}

} // namespace keel::bare
