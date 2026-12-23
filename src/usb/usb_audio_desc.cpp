#include "keel/bare/usb_audio.h"

namespace keel::bare {

namespace {

[[nodiscard]] u16 read_le16(const u8* p) noexcept {
    return as<u16>(as<u32>(p[0]) | (as<u32>(p[1]) << 8));
}

[[nodiscard]] u32 read_le24(const u8* p) noexcept {
    return as<u32>(p[0]) | (as<u32>(p[1]) << 8) | (as<u32>(p[2]) << 16);
}

[[nodiscard]] u32 read_le32(const u8* p) noexcept {
    return as<u32>(p[0]) | (as<u32>(p[1]) << 8) | (as<u32>(p[2]) << 16) | (as<u32>(p[3]) << 24);
}

[[nodiscard]] UsbAudioPcmFormat classify_pcm_format(bool is_float, u8 subslot_bytes, u8 bit_res) noexcept {
    if (is_float && subslot_bytes == 4u) {
        return UsbAudioPcmFormat::F32Le;
    }
    if (subslot_bytes == 1u) {
        return (bit_res <= 8u) ? UsbAudioPcmFormat::U8 : UsbAudioPcmFormat::Unknown;
    }
    if (subslot_bytes == 2u) {
        return UsbAudioPcmFormat::S16Le;
    }
    if (subslot_bytes == 3u) {
        return UsbAudioPcmFormat::S24Le3;
    }
    if (subslot_bytes == 4u) {
        return (bit_res <= 24u) ? UsbAudioPcmFormat::S24In32Le : UsbAudioPcmFormat::S32Le;
    }
    return UsbAudioPcmFormat::Unknown;
}

struct ClockSelectorEntry {
    u8 id = 0u;
    u8 first_source_id = 0u;
};

[[nodiscard]] u8 resolve_clock_source_id(u8 raw_id,
                                         const StaticArray<ClockSelectorEntry, 8>& selectors,
                                         usize selector_count,
                                         const UsbAudioTopology& topo) noexcept {
    if (raw_id == 0u) return 0u;
    if (topo.find_clock(raw_id) != nullptr) {
        return raw_id;
    }
    u8 cur = raw_id;
    for (usize depth = 0u; depth < 4u; ++depth) {
        bool found = false;
        for (usize i = 0u; i < selector_count; ++i) {
            if (selectors[i].id == cur) {
                cur = selectors[i].first_source_id;
                found = true;
                break;
            }
        }
        if (!found) break;
        if (topo.find_clock(cur) != nullptr) return cur;
    }
    return raw_id;
}

void add_terminal(UsbAudioTopology& topo, const UsbAudioTerminal& t) noexcept {
    if (t.id == 0u) return;
    if (topo.terminal_count < kUsbAudioMaxTerminals) {
        topo.terminals[topo.terminal_count++] = t;
    }
}

[[nodiscard]] u8 resolve_terminal_channels(const UsbAudioTopology& topo, u8 term_id) noexcept {
    u8 cur = term_id;
    for (usize depth = 0u; depth < 8u && cur != 0u; ++depth) {
        bool advanced = false;
        for (usize i = 0u; i < topo.terminal_count; ++i) {
            if (topo.terminals[i].id == cur) {
                if (topo.terminals[i].channels > 0u) {
                    return topo.terminals[i].channels;
                }
                cur = topo.terminals[i].source_id;
                advanced = true;
                break;
            }
        }
        if (advanced) continue;
        for (usize i = 0u; i < topo.feature_unit_count; ++i) {
            if (topo.feature_units[i].id == cur) {
                cur = topo.feature_units[i].source_id;
                advanced = true;
                break;
            }
        }
        if (!advanced) break;
    }
    return 0u;
}

void parse_ac_descriptors(const UsbDeviceRecord& dev,
                          const UsbInterfaceAltInfo& ac_alt,
                          UsbAudioTopology& topo) noexcept {
    const ByteRef cs = dev.slice_raw_config(ac_alt.cs_offset, ac_alt.cs_length);
    if (cs.empty()) return;

    StaticArray<ClockSelectorEntry, 8> selectors{};
    usize selector_count = 0u;

    usize pos = 0u;
    while (pos + 3u <= cs.size()) {
        const usize dlen = as<usize>(cs[pos]);
        const u8 dtype = cs[pos + 1u];
        const u8 subtype = cs[pos + 2u];
        if (dlen < 3u || dlen > cs.size() - pos) break;
        const u8* p = cs.data() + pos;
        const bool is_uac2 = (topo.version == UsbAudioVersion::Uac2);

        if (dtype == 0x24u) {
            if (subtype == 0x01u && dlen >= 5u) {
                // AC HEADER
                const u16 bcd_adc = read_le16(p + 3u);
                if (bcd_adc >= 0x0200u) {
                    topo.version = UsbAudioVersion::Uac2;
                } else if (topo.version == UsbAudioVersion::Unknown) {
                    topo.version = UsbAudioVersion::Uac1;
                }
            } else if (subtype == 0x02u) {
                // INPUT_TERMINAL
                if (is_uac2 && dlen >= 17u) {
                    add_terminal(topo, UsbAudioTerminal{
                        p[3], true, read_le16(p + 4u), p[7], p[8], 0u
                    });
                } else if (!is_uac2 && dlen >= 12u) {
                    add_terminal(topo, UsbAudioTerminal{
                        p[3], true, read_le16(p + 4u), 0u, p[7], 0u
                    });
                }
            } else if (subtype == 0x03u) {
                // OUTPUT_TERMINAL (p[7] = bSourceID in both UAC 1.0 and UAC 2.0)
                if (is_uac2 && dlen >= 12u) {
                    add_terminal(topo, UsbAudioTerminal{
                        p[3], false, read_le16(p + 4u), p[8], 0u, p[7]
                    });
                } else if (!is_uac2 && dlen >= 9u) {
                    add_terminal(topo, UsbAudioTerminal{
                        p[3], false, read_le16(p + 4u), 0u, 0u, p[7]
                    });
                }
            } else if (subtype == 0x06u && dlen >= 7u) {
                // FEATURE_UNIT
                if (topo.feature_unit_count < kUsbAudioMaxFeatureUnits) {
                    UsbAudioFeatureUnit fu{};
                    fu.id = p[3];
                    fu.source_id = p[4];
                    if (is_uac2 && dlen >= 10u) {
                        const u32 bma0 = read_le32(p + 5u);
                        fu.master_mute_control = (bma0 & 0x03u) != 0u;
                        fu.master_volume_control = ((bma0 >> 2) & 0x03u) != 0u;
                    } else if (!is_uac2) {
                        const u8 ctrl_sz = p[5];
                        if (ctrl_sz > 0u && dlen >= 6u + as<usize>(ctrl_sz)) {
                            fu.master_mute_control = (p[6] & 0x01u) != 0u;
                            fu.master_volume_control = (p[6] & 0x02u) != 0u;
                        }
                    }
                    topo.feature_units[topo.feature_unit_count++] = fu;
                }
            } else if (is_uac2 && subtype == 0x0Au && dlen >= 8u) {
                // UAC 2.0 CLOCK_SOURCE
                if (topo.clock_count < kUsbAudioMaxClocks) {
                    UsbAudioClockSource cs_ent{};
                    cs_ent.id = p[3];
                    cs_ent.attributes = p[4];
                    cs_ent.controls = p[5];
                    cs_ent.has_freq_control = (p[5] & 0x03u) != 0u;
                    topo.clocks[topo.clock_count++] = cs_ent;
                }
            } else if (is_uac2 && subtype == 0x0Bu && dlen >= 6u) {
                // UAC 2.0 CLOCK_SELECTOR
                const u8 nr_pins = p[4];
                if (nr_pins > 0u && dlen >= 5u + as<usize>(nr_pins) && selector_count < 8u) {
                    selectors[selector_count++] = ClockSelectorEntry{p[3], p[5]};
                }
            }
        }
        pos += dlen;
    }

    // Resolve terminals pointing through a Clock Selector to their underlying Clock Source ID.
    if (selector_count > 0u) {
        for (usize i = 0u; i < topo.terminal_count; ++i) {
            topo.terminals[i].clock_id = resolve_clock_source_id(
                topo.terminals[i].clock_id, selectors, selector_count, topo
            );
        }
    }
}

void parse_as_alt(const UsbDeviceRecord& dev,
                  const UsbInterfaceAltInfo& alt,
                  UsbAudioTopology& topo) noexcept {
    topo.add_streaming_iface(alt.iface_num);
    if (alt.alt_setting == 0u || alt.endpoint_count == 0u) {
        return;
    }

    // Pick data Isochronous endpoint and optional explicit feedback endpoint.
    const UsbEndpointInfo* data_ep = nullptr;
    const UsbEndpointInfo* fb_ep = nullptr;
    for (usize i = 0u; i < alt.endpoint_count; ++i) {
        const UsbEndpointInfo& ep = alt.endpoints[i];
        if (ep.type != UsbEndpointType::Isochronous) continue;
        if (ep.isoch_usage == UsbIsochUsageType::Feedback) {
            fb_ep = &ep;
        } else if (!data_ep) {
            data_ep = &ep;
        }
    }
    if (!data_ep) return;

    const bool is_uac2 = (topo.version == UsbAudioVersion::Uac2);
    UsbAudioAltFormat fmt{};
    fmt.iface_num = alt.iface_num;
    fmt.alt_setting = alt.alt_setting;
    fmt.is_input = data_ep->is_in();
    fmt.data_ep_addr = data_ep->addr;
    fmt.data_ep_interval = (data_ep->interval == 0u) ? 1u : data_ep->interval;
    fmt.data_ep_mps = data_ep->max_packet_size;
    fmt.data_ep_extra_tx = data_ep->extra_tx_per_uframe;
    fmt.data_ep_max_burst = data_ep->max_burst;
    fmt.data_ep_ss_bpi = data_ep->ss_bytes_per_interval;

    switch (data_ep->isoch_sync) {
    case UsbIsochSyncType::Adaptive:
        fmt.sync_mode = UsbAudioSyncMode::Adaptive;
        break;
    case UsbIsochSyncType::Async:
        if (fb_ep && fb_ep->addr != 0u) {
            fmt.sync_mode = UsbAudioSyncMode::AsyncExplicitFb;
            fmt.fb_ep_addr = fb_ep->addr;
            fmt.fb_ep_interval = (fb_ep->interval == 0u) ? 1u : fb_ep->interval;
            fmt.fb_ep_mps = fb_ep->max_packet_size;
        } else if (data_ep->synch_address != 0u) {
            fmt.sync_mode = UsbAudioSyncMode::AsyncExplicitFb;
            fmt.fb_ep_addr = data_ep->synch_address;
            fmt.fb_ep_interval = fmt.data_ep_interval;
            fmt.fb_ep_mps = (dev.speed == UsbSpeed::Full) ? 3u : 4u;
        } else {
            fmt.sync_mode = UsbAudioSyncMode::AsyncExplicitFb;
        }
        break;
    case UsbIsochSyncType::Sync:
    case UsbIsochSyncType::None:
        fmt.sync_mode = UsbAudioSyncMode::Sync;
        break;
    }

    // Inspect class-specific endpoint descriptor (0x25 EP_GENERAL) for UAC 1.0 freq control flag.
    const ByteRef ep_cs = dev.slice_raw_config(data_ep->cs_offset, data_ep->cs_length);
    if (ep_cs.size() >= 4u && ep_cs[1] == 0x25u && ep_cs[2] == 0x01u) {
        fmt.ep_supports_pitch_or_freq_ctrl = (ep_cs[3] & 0x01u) != 0u;
    }

    bool is_float = false;
    u8 as_channels = 0u;
    u8 subslot_bytes = 0u;
    u8 bit_res = 0u;
    bool format_supported = false;

    const ByteRef cs = dev.slice_raw_config(alt.cs_offset, alt.cs_length);
    usize pos = 0u;
    while (pos + 3u <= cs.size()) {
        const usize dlen = as<usize>(cs[pos]);
        const u8 dtype = cs[pos + 1u];
        const u8 subtype = cs[pos + 2u];
        if (dlen < 3u || dlen > cs.size() - pos) break;
        const u8* p = cs.data() + pos;

        if (dtype == 0x24u && subtype == 0x01u) {
            // AS_GENERAL
            if (is_uac2 && dlen >= 16u) {
                fmt.terminal_link = p[3];
                const u8 format_type = p[5];
                const u32 bm_formats = read_le32(p + 6u);
                as_channels = p[10];
                if (format_type == 0x01u) {
                    if ((bm_formats & (1u << 0)) != 0u) {
                        format_supported = true;
                        is_float = false;
                    } else if ((bm_formats & (1u << 2)) != 0u) {
                        format_supported = true;
                        is_float = true;
                    }
                }
            } else if (!is_uac2 && dlen >= 7u) {
                fmt.terminal_link = p[3];
                const u16 wfmt_tag = read_le16(p + 5u);
                if (wfmt_tag == 0x0001u) {
                    format_supported = true;
                    is_float = false;
                } else if (wfmt_tag == 0x0003u) {
                    format_supported = true;
                    is_float = true;
                }
            }
        } else if (dtype == 0x24u && subtype == 0x02u) {
            // FORMAT_TYPE (Type I)
            if (is_uac2 && dlen >= 6u && p[3] == 0x01u) {
                subslot_bytes = p[4];
                bit_res = p[5];
            } else if (!is_uac2 && dlen >= 8u && p[3] == 0x01u) {
                as_channels = p[4];
                subslot_bytes = p[5];
                bit_res = p[6];
                const u8 sam_freq_type = p[7];
                if (sam_freq_type == 0u && dlen >= 14u) {
                    fmt.sample_rate_min = read_le24(p + 8u);
                    fmt.sample_rate_max = read_le24(p + 11u);
                } else {
                    usize off = 8u;
                    for (u8 fi = 0u; fi < sam_freq_type && off + 3u <= dlen; ++fi) {
                        fmt.add_sample_rate(read_le24(p + off));
                        off += 3u;
                    }
                }
            }
        }
        pos += dlen;
    }

    if (!format_supported) return;

    if (const UsbAudioTerminal* term = topo.find_terminal(fmt.terminal_link)) {
        if (as_channels == 0u) as_channels = resolve_terminal_channels(topo, fmt.terminal_link);
        if (fmt.clock_id == 0u) fmt.clock_id = term->clock_id;
    }
    if (as_channels == 0u || as<u32>(as_channels) > kUsbAudioMaxChannels) {
        return;
    }

    fmt.channels = as_channels;
    fmt.subslot_bytes = subslot_bytes;
    fmt.bit_resolution = bit_res;
    fmt.format = classify_pcm_format(is_float, subslot_bytes, bit_res);
    if (fmt.format == UsbAudioPcmFormat::Unknown) return;

    // For UAC 2.0, copy any already-known clock source rates.
    if (const UsbAudioClockSource* clk = topo.find_clock(fmt.clock_id)) {
        for (usize i = 0u; i < clk->sample_rate_count; ++i) {
            fmt.add_sample_rate(clk->sample_rates[i]);
        }
    }

    if (topo.format_count < kUsbAudioMaxAltFormats) {
        topo.formats[topo.format_count++] = fmt;
    }
}

} // namespace

Result<UsbAudioTopology> parse_usb_audio_topology(const UsbDeviceRecord& dev) noexcept {
    const UsbAudioCardProfile* profile = find_usb_audio_card_profile(dev);
    if (profile && profile->build_topology) {
        auto built = profile->build_topology(dev);
        if (built.is_ok() && profile->patch_topology) {
            profile->patch_topology(dev, built.value());
        }
        return built;
    }

    const UsbInterfaceAltInfo* ac_alt = dev.active_config.find_class_alt(0x01u, 0x01u);
    if (!ac_alt) {
        return Error{ErrorCode::NotFound, 0};
    }

    UsbAudioTopology topo{};
    topo.control_iface = ac_alt->iface_num;
    topo.version = (ac_alt->protocol == 0x20u) ? UsbAudioVersion::Uac2 : UsbAudioVersion::Uac1;

    parse_ac_descriptors(dev, *ac_alt, topo);

    for (usize i = 0u; i < dev.active_config.alt_count; ++i) {
        const UsbInterfaceAltInfo& alt = dev.active_config.alts[i];
        if (alt.class_code == 0x01u && alt.subclass == 0x02u) {
            parse_as_alt(dev, alt, topo);
        }
    }

    // Generic implicit feedback auto-detection for standard class-compliant UAC 2.0 interfaces:
    // If an Async OUT endpoint has no explicit feedback endpoint, pair it with an IN endpoint
    // marked ImplicitFeedbackData (usage == 2) on the same clock domain.
    for (usize i = 0u; i < topo.format_count; ++i) {
        UsbAudioAltFormat& out_fmt = topo.formats[i];
        if (out_fmt.is_input || out_fmt.sync_mode != UsbAudioSyncMode::AsyncExplicitFb ||
            out_fmt.fb_ep_addr != 0u) {
            continue;
        }
        for (usize j = 0u; j < dev.active_config.alt_count; ++j) {
            const UsbInterfaceAltInfo& alt = dev.active_config.alts[j];
            if (alt.class_code != 0x01u || alt.subclass != 0x02u || alt.alt_setting == 0u) continue;
            const UsbEndpointInfo* imp_in = alt.find_endpoint(
                UsbEndpointType::Isochronous, true, UsbIsochUsageType::ImplicitFeedbackData
            );
            if (imp_in) {
                out_fmt.sync_mode = UsbAudioSyncMode::AsyncImplicitFb;
                out_fmt.fb_ep_addr = imp_in->addr;
                out_fmt.fb_ep_interval = (imp_in->interval == 0u) ? 1u : imp_in->interval;
                out_fmt.fb_ep_mps = imp_in->max_packet_size;
                break;
            }
        }
    }

    if (profile && profile->patch_topology) {
        profile->patch_topology(dev, topo);
    }

    if (topo.format_count == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    return topo;
}

u32 usb_audio_packets_per_sec(UsbSpeed speed, u8 binterval, UsbAudioVersion ver) noexcept {
    const u8 shift = (binterval == 0u) ? 0u : as<u8>((binterval - 1u) & 0x0Fu);
    if (speed == UsbSpeed::High || speed == UsbSpeed::Super || speed == UsbSpeed::SuperPlus) {
        const u32 pps = 8000u >> shift;
        return (pps == 0u) ? 1u : pps;
    }
    // Full-Speed: UAC 1.0 always uses 1 ms frames (1000 pkt/s); UAC 2.0 allows 2^(bInterval-1) ms.
    if (ver == UsbAudioVersion::Uac2) {
        const u32 pps = 1000u >> shift;
        return (pps == 0u) ? 1u : pps;
    }
    return 1000u;
}

u32 decode_usb_feedback_q16(ByteRef raw_pkt, UsbSpeed /*speed*/) noexcept {
    if (raw_pkt.empty() || !raw_pkt.data()) return 0u;
    if (raw_pkt.size() == 3u) {
        // 10.14 fixed-point format in 3 bytes LE -> convert to 16.16 by shifting left 2.
        const u32 f10_14 = read_le24(raw_pkt.data());
        return f10_14 << 2;
    }
    if (raw_pkt.size() >= 4u) {
        // 16.16 fixed-point format in 4 bytes LE (used by UAC 2.0 on both FS and HS/SS).
        return read_le32(raw_pkt.data());
    }
    return 0u;
}

void UsbAudioPacketizer::configure(u32 sample_rate, u32 packets_per_sec, u32 max_frames_per_pkt) noexcept {
    m_sample_rate = (sample_rate > 0u) ? sample_rate : 48000u;
    m_packets_per_sec = (packets_per_sec > 0u) ? packets_per_sec : 1000u;
    m_max_frames = (max_frames_per_pkt > 0u) ? max_frames_per_pkt : 1u;

    const u64 nom = (as<u64>(m_sample_rate) << 16) / as<u64>(m_packets_per_sec);
    m_nominal_q16 = as<u32>(nom);
    m_active_q16 = m_nominal_q16;
    m_min_q16 = (m_nominal_q16 > 65536u) ? (m_nominal_q16 - 65536u) : 0u;
    m_max_q16 = m_nominal_q16 + 65536u;
    const u64 cap_q16 = as<u64>(m_max_frames) << 16;
    if (as<u64>(m_max_q16) > cap_q16) {
        m_max_q16 = as<u32>(cap_q16);
    }
    reset_phase();
}

void UsbAudioPacketizer::set_explicit_feedback_q16(u32 fb_q16) noexcept {
    if (fb_q16 == 0u) return;
    u32 clamped = fb_q16;
    if (clamped < m_min_q16) clamped = m_min_q16;
    if (clamped > m_max_q16) clamped = m_max_q16;
    m_active_q16 = clamped;
    m_use_feedback = true;
}

void UsbAudioPacketizer::reset_phase() noexcept {
    m_frac_accum = 0u;
    m_rational_rem = 0u;
    m_active_q16 = m_nominal_q16;
    m_use_feedback = false;
}

u32 UsbAudioPacketizer::next_packet_frames() noexcept {
    if (m_use_feedback) {
        const u64 sum = as<u64>(m_frac_accum) + as<u64>(m_active_q16);
        u32 frames = as<u32>(sum >> 16);
        m_frac_accum = as<u32>(sum & 0xFFFFu);
        if (frames > m_max_frames) frames = m_max_frames;
        return frames;
    }
    // Exact rational Bresenham accumulator so e.g. 44100 Hz over 8000 HS uframes sums to EXACTLY 44100/sec.
    const u64 num = m_rational_rem + as<u64>(m_sample_rate);
    u32 frames = as<u32>(num / as<u64>(m_packets_per_sec));
    m_rational_rem = num % as<u64>(m_packets_per_sec);
    if (frames > m_max_frames) frames = m_max_frames;
    return frames;
}

} // namespace keel::bare
