#pragma once

#include "keel/core.h"
#include "keel/error.h"
#include "keel/function_ref.h"
#include "keel/ref.h"
#include "keel/string.h"

namespace keel::bare {

using HdaVerbFn = FunctionRef<bool(u8 cad, u16 nid, u32 verb20, u32& out_resp)>;

struct HdaCodecRouteInfo {
    u32 vendor_device_id = 0u;
    u16 afg_nid = 0u;
    u16 out_dac_nid = 0u;
    u16 speaker_pin_nid = 0u;
    u16 hp_pin_nid = 0u;
    u16 in_adc_nid = 0u;
    u16 mic_pin_nid = 0u;
    bool hp_plugged_in = false;
    bool is_hdmi = false;
    StringRef profile_name{};
};

struct HdaCodecProfile {
    StringRef name{};
    bool (*matches)(u32 vendor_device_id) noexcept = nullptr;
    Error (*configure)(HdaVerbFn send_verb, u8 cad, HdaCodecRouteInfo& out) noexcept = nullptr;
};

[[nodiscard]] const HdaCodecProfile& hda_codec_profile_generic() noexcept;
[[nodiscard]] const HdaCodecProfile& hda_codec_profile_realtek_alc() noexcept;
[[nodiscard]] const HdaCodecProfile& hda_codec_profile_hdmi() noexcept;

[[nodiscard]] const HdaCodecProfile& select_hda_codec_profile(u32 vendor_device_id) noexcept;

/// Shared generic AFG graph solver usable by both generic and vendor-specific codec profiles.
[[nodiscard]] Error hda_configure_generic_afg(HdaVerbFn send_verb,
                                              u8 cad,
                                              u32 vendor_device_id,
                                              HdaCodecRouteInfo& out) noexcept;

} // namespace keel::bare
