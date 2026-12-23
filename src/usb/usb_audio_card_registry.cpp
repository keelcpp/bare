#include "keel/bare/usb_audio_card.h"

namespace keel::bare {

namespace {

[[nodiscard]] bool matches_entry(const UsbDeviceDescriptor& desc, const UsbAudioCardMatch& m) noexcept {
    return desc.vendor_id == m.vendor_id &&
           desc.product_id == m.product_id &&
           desc.bcd_device >= m.bcd_device_min &&
           desc.bcd_device <= m.bcd_device_max;
}

} // namespace

const UsbAudioCardProfile* find_usb_audio_card_profile(const UsbDeviceRecord& dev) noexcept {
    using CardProfileFn = const UsbAudioCardProfile& (*)() noexcept;
    static constexpr CardProfileFn kProfiles[] = {
        &motu_m_series_card_profile,
    };
    for (usize i = 0u; i < (sizeof(kProfiles) / sizeof(kProfiles[0])); ++i) {
        const UsbAudioCardProfile& profile = kProfiles[i]();
        for (usize j = 0u; j < profile.matches.size(); ++j) {
            if (matches_entry(dev.dev_desc, profile.matches[j])) {
                return &profile;
            }
        }
    }
    return nullptr;
}

bool is_usb_audio_device(const UsbDeviceRecord& dev) noexcept {
    if (find_usb_audio_card_profile(dev) != nullptr) {
        return true;
    }
    // Standard USB Audio Class (0x01) AudioStreaming (0x02) interface.
    return dev.active_config.find_class_alt(0x01u, 0x02u) != nullptr;
}

} // namespace keel::bare
