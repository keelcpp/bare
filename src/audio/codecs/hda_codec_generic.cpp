#include "keel/bare/hda_codec.h"

namespace keel::bare {

namespace {

[[nodiscard]] constexpr u32 hda_get_param(u8 param) noexcept {
    return 0xF0000u | as<u32>(param);
}

[[nodiscard]] bool generic_match(u32 /*vendor_device_id*/) noexcept {
    return true;
}

[[nodiscard]] u16 pick_first_conn_nid(HdaVerbFn send_verb, u8 cad, u16 nid) noexcept {
    u32 clen_resp = 0u;
    if (!send_verb(cad, nid, hda_get_param(0x0Eu), clen_resp)) {
        return 0u;
    }
    const bool long_form = (clen_resp & 0x80u) != 0u;
    const u32 count = clen_resp & 0x7Fu;
    if (count == 0u) return 0u;
    if (count > 1u) {
        u32 dummy = 0u;
        keel::discard(send_verb(cad, nid, 0x70100u, dummy)); // SET_CONNECT_SEL = 0
    }
    u32 entry = 0u;
    if (!send_verb(cad, nid, 0xF0200u, entry)) {
        return 0u;
    }
    const u16 conn = long_form ? as<u16>(entry & 0x7FFFu) : as<u16>(entry & 0x7Fu);
    return conn;
}

[[nodiscard]] constexpr u32 calc_0db_gain(u32 amp_cap) noexcept {
    if (amp_cap == 0u) return 0x40u;
    const u32 off0 = amp_cap & 0x7Fu;
    const u32 nsteps = (amp_cap >> 8) & 0x7Fu;
    return (off0 != 0u) ? off0 : nsteps;
}

void unmute_node_amps(HdaVerbFn send_verb, u8 cad, u16 nid, u32 wcap, u32 afg_out_amp_cap) noexcept {
    u32 dummy = 0u;
    if ((wcap & (1u << 2)) != 0u) { // OutAmpPresent
        u32 amp_cap = afg_out_amp_cap;
        if ((wcap & (1u << 3)) != 0u) { // AmpParamOverride
            u32 ov = 0u;
            if (send_verb(cad, nid, hda_get_param(0x12u), ov) && ov != 0u) {
                amp_cap = ov;
            }
        }
        const u32 gain = calc_0db_gain(amp_cap);
        // Set Amp Gain/Mute: Output (bit 15), Left+Right (bits 13:12), Unmute (bit 7=0), 0 dB gain
        keel::discard(send_verb(cad, nid, 0x3B000u | (gain & 0x7Fu), dummy));
    }
    if ((wcap & (1u << 1)) != 0u) { // InAmpPresent
        // Input (bit 14), Left+Right (bits 13:12), index 0, Unmute, nominal gain
        keel::discard(send_verb(cad, nid, 0x37020u, dummy));
    }
}

} // namespace

Error hda_configure_generic_afg(HdaVerbFn send_verb,
                                u8 cad,
                                u32 vendor_device_id,
                                HdaCodecRouteInfo& out) noexcept {
    out = HdaCodecRouteInfo{};
    out.vendor_device_id = vendor_device_id;
    out.profile_name = "hda-generic";

    u32 root_nodes = 0u;
    if (!send_verb(cad, 0u, hda_get_param(0x04u), root_nodes)) {
        return Error{ErrorCode::IoError, 0};
    }
    const u16 fg_start = as<u16>((root_nodes >> 16) & 0xFFu);
    const u16 fg_count = as<u16>(root_nodes & 0xFFu);
    if (fg_count == 0u) {
        return Error{ErrorCode::NotFound, 0};
    }

    u16 afg_nid = 0u;
    for (u16 i = 0u; i < fg_count; ++i) {
        const u16 nid = as<u16>(fg_start + i);
        u32 fg_type = 0u;
        if (send_verb(cad, nid, hda_get_param(0x05u), fg_type) && (fg_type & 0xFFu) == 0x01u) {
            afg_nid = nid;
            break;
        }
    }
    if (afg_nid == 0u) {
        return Error{ErrorCode::NotFound, 0};
    }
    out.afg_nid = afg_nid;

    u32 dummy = 0u;
    keel::discard(send_verb(cad, afg_nid, 0x70500u, dummy)); // Power state D0
    u32 afg_out_amp_cap = 0u;
    keel::discard(send_verb(cad, afg_nid, hda_get_param(0x12u), afg_out_amp_cap));
    if (afg_out_amp_cap != 0u) {
        const u32 afg_gain = calc_0db_gain(afg_out_amp_cap);
        keel::discard(send_verb(cad, afg_nid, 0x3B000u | (afg_gain & 0x7Fu), dummy));
    }

    u32 sub_nodes = 0u;
    if (!send_verb(cad, afg_nid, hda_get_param(0x04u), sub_nodes)) {
        return Error{ErrorCode::IoError, 0};
    }
    const u16 start = as<u16>((sub_nodes >> 16) & 0xFFu);
    const u16 count = as<u16>(sub_nodes & 0xFFu);

    u16 first_dac = 0u;
    u16 first_adc = 0u;
    u16 fallback_out_pin = 0u;
    u16 fallback_in_pin = 0u;

    for (u16 i = 0u; i < count && i < 128u; ++i) {
        const u16 nid = as<u16>(start + i);
        u32 wcap = 0u;
        if (!send_verb(cad, nid, hda_get_param(0x09u), wcap)) continue;
        const u32 wtype = (wcap >> 20) & 0x0Fu;

        if (wtype == 0x0u && first_dac == 0u) { // Audio Output (DAC)
            first_dac = nid;
        } else if (wtype == 0x1u && first_adc == 0u) { // Audio Input (ADC)
            first_adc = nid;
        } else if (wtype == 0x4u) { // Pin Complex
            u32 cfg = 0u;
            if (!send_verb(cad, nid, 0xF1C00u, cfg)) continue;
            const u32 port_conn = (cfg >> 30) & 0x3u;
            if (port_conn == 0x1u) continue; // No physical connection
            const u32 def_dev = (cfg >> 20) & 0x0Fu;
            if (def_dev == 0x1u && out.speaker_pin_nid == 0u) { // Speaker
                out.speaker_pin_nid = nid;
            } else if (def_dev == 0x2u && out.hp_pin_nid == 0u) { // HP Out
                out.hp_pin_nid = nid;
            } else if (def_dev == 0x0u && fallback_out_pin == 0u) { // Line Out
                fallback_out_pin = nid;
            } else if (def_dev == 0xAu && out.mic_pin_nid == 0u) { // Mic In
                out.mic_pin_nid = nid;
            } else if (def_dev == 0x8u && fallback_in_pin == 0u) { // Line In
                fallback_in_pin = nid;
            }
        }
    }

    if (out.speaker_pin_nid == 0u && fallback_out_pin != 0u) {
        out.speaker_pin_nid = fallback_out_pin;
    }
    if (out.mic_pin_nid == 0u && fallback_in_pin != 0u) {
        out.mic_pin_nid = fallback_in_pin;
    }

    auto enable_out_pin = [&](u16 pin_nid, bool is_hp) noexcept {
        if (pin_nid == 0u) return;
        u32 pcaps = 0u;
        keel::discard(send_verb(cad, pin_nid, hda_get_param(0x0Cu), pcaps));
        u32 wcap = 0u;
        keel::discard(send_verb(cad, pin_nid, hda_get_param(0x09u), wcap));
        keel::discard(send_verb(cad, pin_nid, 0x70500u, dummy)); // D0
        // Pin Widget Control: OUT enable (0x40) | HP amp enable (0x80) if headphone
        keel::discard(send_verb(cad, pin_nid, 0x70700u | (is_hp ? 0xC0u : 0x40u), dummy));
        if ((pcaps & (1u << 16)) != 0u) { // EAPD capable
            keel::discard(send_verb(cad, pin_nid, 0x70C02u, dummy));
        }
        unmute_node_amps(send_verb, cad, pin_nid, wcap, afg_out_amp_cap);

        // Walk up to 2 hops from pin to locate DAC (handles Pin -> Mixer -> DAC topologies)
        u16 hop = pick_first_conn_nid(send_verb, cad, pin_nid);
        for (u32 depth = 0u; depth < 2u && hop != 0u; ++depth) {
            u32 hcap = 0u;
            if (!send_verb(cad, hop, hda_get_param(0x09u), hcap)) break;
            keel::discard(send_verb(cad, hop, 0x70500u, dummy));
            unmute_node_amps(send_verb, cad, hop, hcap, afg_out_amp_cap);
            if (((hcap >> 20) & 0x0Fu) == 0x0u) {
                if (out.out_dac_nid == 0u) out.out_dac_nid = hop;
                break;
            }
            hop = pick_first_conn_nid(send_verb, cad, hop);
        }
    };

    enable_out_pin(out.speaker_pin_nid, false);
    enable_out_pin(out.hp_pin_nid, true);
    if (out.out_dac_nid == 0u) {
        out.out_dac_nid = first_dac;
    }

    if (out.out_dac_nid != 0u) {
        u32 dcap = 0u;
        keel::discard(send_verb(cad, out.out_dac_nid, hda_get_param(0x09u), dcap));
        keel::discard(send_verb(cad, out.out_dac_nid, 0x70500u, dummy));
        unmute_node_amps(send_verb, cad, out.out_dac_nid, dcap, afg_out_amp_cap);
        keel::discard(send_verb(cad, out.out_dac_nid, 0x70610u, dummy)); // Stream 1, Channel 0
        keel::discard(send_verb(cad, out.out_dac_nid, 0x20011u, dummy)); // 48 kHz, 16-bit, 2ch
    }

    if (out.mic_pin_nid != 0u) {
        u32 mcap = 0u;
        keel::discard(send_verb(cad, out.mic_pin_nid, hda_get_param(0x09u), mcap));
        keel::discard(send_verb(cad, out.mic_pin_nid, 0x70500u, dummy));
        keel::discard(send_verb(cad, out.mic_pin_nid, 0x70720u, dummy)); // IN enable
        unmute_node_amps(send_verb, cad, out.mic_pin_nid, mcap, afg_out_amp_cap);
    }

    out.in_adc_nid = first_adc;
    if (out.in_adc_nid != 0u) {
        u32 acap = 0u;
        keel::discard(send_verb(cad, out.in_adc_nid, hda_get_param(0x09u), acap));
        keel::discard(send_verb(cad, out.in_adc_nid, 0x70500u, dummy));
        unmute_node_amps(send_verb, cad, out.in_adc_nid, acap, afg_out_amp_cap);
        keel::discard(send_verb(cad, out.in_adc_nid, 0x70620u, dummy)); // Stream 2, Channel 0
        keel::discard(send_verb(cad, out.in_adc_nid, 0x20011u, dummy)); // 48 kHz, 16-bit, 2ch
    }

    return (out.out_dac_nid != 0u || out.in_adc_nid != 0u) ? Error::ok() : Error{ErrorCode::NotFound, 0};
}

namespace {

constinit const HdaCodecProfile kGenericProfile = {
    StringRef("hda-generic"),
    &generic_match,
    [](HdaVerbFn send_verb, u8 cad, HdaCodecRouteInfo& out) noexcept -> Error {
        return hda_configure_generic_afg(send_verb, cad, out.vendor_device_id, out);
    },
};

} // namespace

const HdaCodecProfile& hda_codec_profile_generic() noexcept {
    return kGenericProfile;
}

} // namespace keel::bare
