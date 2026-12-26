#include "keel/bare/hda_codec.h"

namespace keel::bare {

namespace {

[[nodiscard]] bool hdmi_codec_match(u32 vendor_device_id) noexcept {
    const u16 vendor = as<u16>(vendor_device_id >> 16);
    const u16 device = as<u16>(vendor_device_id & 0xFFFFu);
    if (vendor == 0x8086u && (device & 0xFF00u) == 0x2800u) return true; // Intel HDMI/DP
    if (vendor == 0x1002u && device == 0xAA01u) return true;            // AMD HDMI/DP
    return false;
}

Error hdmi_codec_configure(HdaVerbFn send_verb, u8 cad, HdaCodecRouteInfo& out) noexcept {
    const u32 vid = out.vendor_device_id;
    const Error e = hda_configure_generic_afg(send_verb, cad, vid, out);
    if (e.is_err()) return e;
    out.profile_name = "hda-hdmi";
    out.is_hdmi = true;
    u32 dummy = 0u;
    if (out.out_dac_nid != 0u) {
        // Digital Converter Control: DIGEN (bit 0)
        keel::discard(send_verb(cad, out.out_dac_nid, 0x70D01u, dummy));
    }
    return Error::ok();
}

constinit const HdaCodecProfile kHdmiProfile = {
    StringRef("hda-hdmi"),
    &hdmi_codec_match,
    &hdmi_codec_configure,
};

} // namespace

const HdaCodecProfile& hda_codec_profile_hdmi() noexcept {
    return kHdmiProfile;
}

} // namespace keel::bare
