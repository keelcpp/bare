#include "keel/bare/hda_codec.h"

namespace keel::bare {

namespace {

[[nodiscard]] bool realtek_alc_match(u32 vendor_device_id) noexcept {
    const u16 vendor = as<u16>(vendor_device_id >> 16);
    const u16 device = as<u16>(vendor_device_id & 0xFFFFu);
    if (vendor != 0x10ECu) return false;
    return (device >= 0x0230u && device <= 0x0299u) ||
           (device >= 0x0880u && device <= 0x0900u);
}

Error realtek_alc_configure(HdaVerbFn send_verb, u8 cad, HdaCodecRouteInfo& out) noexcept {
    const u32 vid = out.vendor_device_id;
    const Error e = hda_configure_generic_afg(send_verb, cad, vid, out);
    if (e.is_err()) return e;
    out.profile_name = "realtek-alc";

    // Trigger EXECUTE_PIN_SENSE (0x70900) before reading GET_PIN_SENSE (0xF0900) on HP pin.
    if (out.hp_pin_nid != 0u) {
        u32 dummy = 0u;
        keel::discard(send_verb(cad, out.hp_pin_nid, 0x70900u, dummy));
        u32 sense = 0u;
        if (send_verb(cad, out.hp_pin_nid, 0xF0900u, sense)) {
            out.hp_plugged_in = (sense & (1u << 31)) != 0u;
            if (out.hp_plugged_in && out.speaker_pin_nid != 0u) {
                keel::discard(send_verb(cad, out.speaker_pin_nid, 0x70700u, dummy)); // mute speaker when HP inserted
            }
        }
    }
    return Error::ok();
}

constinit const HdaCodecProfile kRealtekAlcProfile = {
    StringRef("realtek-alc"),
    &realtek_alc_match,
    &realtek_alc_configure,
};

} // namespace

const HdaCodecProfile& hda_codec_profile_realtek_alc() noexcept {
    return kRealtekAlcProfile;
}

} // namespace keel::bare
