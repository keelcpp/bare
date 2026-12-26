#include "keel/bare/hda_codec.h"

namespace keel::bare {

const HdaCodecProfile& select_hda_codec_profile(u32 vendor_device_id) noexcept {
    if (hda_codec_profile_realtek_alc().matches && hda_codec_profile_realtek_alc().matches(vendor_device_id)) {
        return hda_codec_profile_realtek_alc();
    }
    if (hda_codec_profile_hdmi().matches && hda_codec_profile_hdmi().matches(vendor_device_id)) {
        return hda_codec_profile_hdmi();
    }
    return hda_codec_profile_generic();
}

} // namespace keel::bare
