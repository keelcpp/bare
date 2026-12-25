#include "keel/bare/usb.h"
#include "keel/bare/xhci.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

[[nodiscard]] u16 read_le16(const u8* p) noexcept {
    return as<u16>(as<u32>(p[0]) | (as<u32>(p[1]) << 8));
}

[[nodiscard]] i8 hex_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return as<i8>(c - '0');
    if (c >= 'a' && c <= 'f') return as<i8>(10 + (c - 'a'));
    if (c >= 'A' && c <= 'F') return as<i8>(10 + (c - 'A'));
    return -1;
}

void append_utf8_cp(MutStringRef dst, usize& len, u32 cp) noexcept {
    if (cp == 0u) return;
    if (cp < 0x80u) {
        if (len + 1u < dst.size()) {
            dst[len++] = as<char>(cp);
        }
    } else if (cp < 0x800u) {
        if (len + 2u < dst.size()) {
            dst[len++] = as<char>(0xC0u | (cp >> 6));
            dst[len++] = as<char>(0x80u | (cp & 0x3Fu));
        }
    } else if (cp < 0x10000u) {
        if (len + 3u < dst.size()) {
            dst[len++] = as<char>(0xE0u | (cp >> 12));
            dst[len++] = as<char>(0x80u | ((cp >> 6) & 0x3Fu));
            dst[len++] = as<char>(0x80u | (cp & 0x3Fu));
        }
    }
}

[[nodiscard]] u32 score_interface_alt(const UsbInterfaceAltInfo& alt) noexcept {
    // Prefer standard class-compliant interfaces over RNDIS/vendor-specific.
    if (alt.class_code == 0x02u && alt.subclass == 0x06u) return 100u; // CDC-ECM Ethernet
    if (alt.class_code == 0x02u && alt.subclass == 0x0Du) return 95u;  // CDC-NCM Ethernet
    if (alt.class_code == 0x01u && alt.protocol == 0x20u) return 90u;  // UAC 2.0 Audio
    if (alt.class_code == 0x01u) return 85u;                           // UAC 1.0 Audio
    if (alt.class_code == 0x08u && alt.subclass == 0x06u && alt.protocol == 0x50u) return 80u; // MSC BOT
    if (alt.class_code == 0x09u) return 75u;                           // Hub
    if (alt.class_code == 0x03u) return 70u;                           // HID
    if (alt.class_code == 0x02u && alt.subclass == 0x02u && alt.protocol == 0xFFu) return 5u; // RNDIS
    if (alt.class_code == 0xFFu) return 1u;                            // Vendor-specific
    return 10u;
}

} // namespace

const UsbEndpointInfo* UsbInterfaceAltInfo::find_endpoint(UsbEndpointType type,
                                                          bool is_in,
                                                          Optional<UsbIsochUsageType> usage) const noexcept {
    for (usize i = 0u; i < endpoint_count; ++i) {
        const UsbEndpointInfo& ep = endpoints[i];
        if (ep.type != type || ep.is_in() != is_in) continue;
        if (usage.has_value() && ep.isoch_usage != *usage) continue;
        return &ep;
    }
    return nullptr;
}

const UsbInterfaceAltInfo* UsbParsedConfig::find_alt(u8 iface_num, u8 alt_setting) const noexcept {
    for (usize i = 0u; i < alt_count; ++i) {
        if (alts[i].iface_num == iface_num && alts[i].alt_setting == alt_setting) {
            return &alts[i];
        }
    }
    return nullptr;
}

const UsbInterfaceAltInfo* UsbParsedConfig::find_class_alt(u8 cls,
                                                           Optional<u8> sub,
                                                           Optional<u8> proto) const noexcept {
    for (usize i = 0u; i < alt_count; ++i) {
        const UsbInterfaceAltInfo& a = alts[i];
        if (a.class_code != cls) continue;
        if (sub.has_value() && a.subclass != *sub) continue;
        if (proto.has_value() && a.protocol != *proto) continue;
        return &a;
    }
    return nullptr;
}

Result<UsbDeviceDescriptor> parse_usb_device_descriptor(ByteRef raw18) noexcept {
    if (raw18.size() < 18u || !raw18.data() || raw18[0] < 18u || raw18[1] != 0x01u) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const u8* p = raw18.data();
    UsbDeviceDescriptor d{};
    d.bcd_usb = read_le16(p + 2u);
    d.dev_class = p[4];
    d.dev_subclass = p[5];
    d.dev_protocol = p[6];
    d.max_packet_size0 = p[7];
    d.vendor_id = read_le16(p + 8u);
    d.product_id = read_le16(p + 10u);
    d.bcd_device = read_le16(p + 12u);
    d.i_manufacturer = p[14];
    d.i_product = p[15];
    d.i_serial = p[16];
    d.num_configurations = p[17];
    return d;
}

Result<UsbParsedConfig> parse_usb_configuration(ByteRef raw_cfg) noexcept {
    if (raw_cfg.size() < 9u || !raw_cfg.data() || raw_cfg[0] < 9u || raw_cfg[1] != 0x02u) {
        return Error{ErrorCode::InvalidData, 0};
    }
    const u16 total_len = read_le16(raw_cfg.data() + 2u);
    if (total_len < 9u || as<usize>(total_len) > raw_cfg.size()) {
        return Error{ErrorCode::InvalidData, 0};
    }

    UsbParsedConfig cfg{};
    cfg.total_length = total_len;
    cfg.num_interfaces = raw_cfg[4];
    cfg.config_value = raw_cfg[5];
    cfg.attributes = raw_cfg[7];

    usize pos = as<usize>(raw_cfg[0]);
    bool in_iface = false;
    bool in_ep = false;
    usize cur_alt_idx = 0u;
    usize cur_ep_idx = 0u;

    while (pos + 2u <= as<usize>(total_len)) {
        const usize dlen = as<usize>(raw_cfg[pos]);
        const u8 dtype = raw_cfg[pos + 1u];
        if (dlen < 2u || dlen > as<usize>(total_len) - pos) {
            return Error{ErrorCode::InvalidData, 0};
        }
        const u8* p = raw_cfg.data() + pos;

        if (dtype == 0x0Bu && dlen >= 8u) {
            // Interface Association Descriptor (IAD)
            if (cfg.iad_count < UsbParsedConfig::kMaxIads) {
                cfg.iads[cfg.iad_count++] = UsbIadInfo{
                    p[2], p[3], p[4], p[5], p[6], p[7],
                };
            }
            in_ep = false;
        } else if (dtype == 0x04u && dlen >= 9u) {
            // Interface Descriptor
            if (cfg.alt_count < UsbParsedConfig::kMaxInterfaceAlts) {
                cur_alt_idx = cfg.alt_count++;
                UsbInterfaceAltInfo& a = cfg.alts[cur_alt_idx];
                a.iface_num = p[2];
                a.alt_setting = p[3];
                a.class_code = p[5];
                a.subclass = p[6];
                a.protocol = p[7];
                a.i_interface = p[8];
                a.hid_report_desc_len = 0u;
                a.cs_offset = 0u;
                a.cs_length = 0u;
                a.endpoint_count = 0u;
                in_iface = true;
                in_ep = false;
            } else {
                in_iface = false;
                in_ep = false;
            }
        } else if (dtype == 0x05u && dlen >= 7u && in_iface) {
            // Endpoint Descriptor
            UsbInterfaceAltInfo& a = cfg.alts[cur_alt_idx];
            if (a.endpoint_count < UsbInterfaceAltInfo::kMaxEndpoints) {
                cur_ep_idx = a.endpoint_count++;
                UsbEndpointInfo& ep = a.endpoints[cur_ep_idx];
                ep.addr = p[2];
                ep.dci = usb_ep_dci(ep.addr);
                const u8 attr = p[3];
                ep.type = static_cast<UsbEndpointType>(attr & 0x03u);
                ep.isoch_sync = static_cast<UsbIsochSyncType>((attr >> 2) & 0x03u);
                ep.isoch_usage = static_cast<UsbIsochUsageType>((attr >> 4) & 0x03u);
                const u16 wmps = read_le16(p + 4u);
                ep.max_packet_size = as<u16>(wmps & 0x07FFu);
                ep.extra_tx_per_uframe = as<u8>((wmps >> 11) & 0x03u);
                ep.interval = p[6];
                ep.synch_address = (dlen >= 9u) ? p[8] : u8{0u};
                in_ep = true;
            } else {
                in_ep = false;
            }
        } else if (dtype == 0x30u && dlen >= 6u && in_iface && in_ep) {
            // SuperSpeed Endpoint Companion Descriptor
            UsbEndpointInfo& ep = cfg.alts[cur_alt_idx].endpoints[cur_ep_idx];
            ep.max_burst = p[2];
            ep.ss_bytes_per_interval = as<u32>(read_le16(p + 4u));
        } else if (dtype == 0x21u && dlen >= 9u && in_iface) {
            // HID Class Descriptor (0x21): scan subordinate descriptor list for Report Descriptor (0x22)
            UsbInterfaceAltInfo& a = cfg.alts[cur_alt_idx];
            const usize num_descs = as<usize>(p[5]);
            for (usize i = 0u; i < num_descs; ++i) {
                const usize off = 6u + i * 3u;
                if (off + 3u > dlen) break;
                if (p[off] == 0x22u) {
                    a.hid_report_desc_len = read_le16(p + off + 1u);
                    break;
                }
            }
        } else if (dtype == 0x24u && in_iface) {
            // Class-specific Interface Descriptor (CDC, Audio AC/AS, etc.)
            UsbInterfaceAltInfo& a = cfg.alts[cur_alt_idx];
            if (a.cs_length == 0u) {
                a.cs_offset = as<u32>(pos);
                a.cs_length = as<u32>(dlen);
            } else if (a.cs_offset + a.cs_length == as<u32>(pos)) {
                a.cs_length += as<u32>(dlen);
            }
        } else if (dtype == 0x25u && in_iface && in_ep) {
            // Class-specific Endpoint Descriptor (e.g. UAC AS_GENERAL endpoint)
            UsbEndpointInfo& ep = cfg.alts[cur_alt_idx].endpoints[cur_ep_idx];
            if (ep.cs_length == 0u) {
                ep.cs_offset = as<u32>(pos);
                ep.cs_length = as<u32>(dlen);
            } else if (ep.cs_offset + ep.cs_length == as<u32>(pos)) {
                ep.cs_length += as<u32>(dlen);
            }
        }

        pos += dlen;
    }
    return cfg;
}

usize select_best_usb_configuration(ArrayRef<UsbParsedConfig> configs) noexcept {
    if (configs.empty()) return 0u;
    usize best_idx = 0u;
    u32 best_score = 0u;
    for (usize i = 0u; i < configs.size(); ++i) {
        u32 cfg_score = 0u;
        for (usize j = 0u; j < configs[i].alt_count; ++j) {
            const u32 s = score_interface_alt(configs[i].alts[j]);
            if (s > cfg_score) cfg_score = s;
        }
        if (i == 0u || cfg_score > best_score) {
            best_score = cfg_score;
            best_idx = i;
        }
    }
    return best_idx;
}

StringRef decode_usb_string_utf16le(ByteRef raw_str_desc, MutStringRef out_utf8) noexcept {
    if (out_utf8.empty()) return {};
    if (raw_str_desc.size() < 2u || !raw_str_desc.data() || raw_str_desc[1] != 0x03u) {
        out_utf8[0] = '\0';
        return StringRef(out_utf8.data(), 0u);
    }
    const usize total = (as<usize>(raw_str_desc[0]) <= raw_str_desc.size())
                            ? as<usize>(raw_str_desc[0])
                            : raw_str_desc.size();
    usize out_len = 0u;
    for (usize pos = 2u; pos + 1u < total; pos += 2u) {
        const u16 ch = read_le16(raw_str_desc.data() + pos);
        append_utf8_cp(out_utf8, out_len, as<u32>(ch));
    }
    out_utf8[out_len] = '\0';
    return StringRef(out_utf8.data(), out_len);
}

Optional<MacAddr> parse_usb_hex_mac(StringRef hex12) noexcept {
    if (hex12.size() < 12u) return kNullOpt;
    MacAddr mac{};
    for (usize i = 0u; i < 6u; ++i) {
        const i8 hi = hex_nibble(hex12[i * 2u]);
        const i8 lo = hex_nibble(hex12[i * 2u + 1u]);
        if (hi < 0 || lo < 0) return kNullOpt;
        mac[i] = as<u8>((as<u32>(hi) << 4) | as<u32>(lo));
    }
    return mac;
}

#if defined(KEEL_FREESTANDING)

Error UsbBus::get_string_descriptor(u8 slot_id, u8 str_index, MutStringRef out_utf8) noexcept {
    if (!m_xhci || slot_id == 0u || str_index == 0u || out_utf8.empty()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    u8 raw[256]{};
    // Query language ID 0x0409 (US English) directly; most USB devices accept it cleanly.
    const UsbSetupPacket req{
        0x80u, 0x06u, as<u16>((0x03u << 8) | as<u32>(str_index)), 0x0409u, 255u,
    };
    auto r = m_xhci->control_transfer(slot_id, req, MutByteRef(raw, sizeof(raw)), {}, 500u);
    if (r.is_err()) {
        // Fallback to LANGID 0.
        const UsbSetupPacket req0{
            0x80u, 0x06u, as<u16>((0x03u << 8) | as<u32>(str_index)), 0x0000u, 255u,
        };
        r = m_xhci->control_transfer(slot_id, req0, MutByteRef(raw, sizeof(raw)), {}, 500u);
        if (r.is_err()) {
            return r.error();
        }
    }
    const StringRef decoded = decode_usb_string_utf16le(ByteRef(raw, r.value()), out_utf8);
    keel::discard(decoded);
    return Error::ok();
}

Error UsbBus::set_interface(u8 slot_id, u8 iface_num, u8 alt_setting) noexcept {
    if (!m_xhci || slot_id == 0u) return Error{ErrorCode::InvalidArgument, 0};
    const UsbSetupPacket req{
        0x01u, 0x0Bu, as<u16>(alt_setting), as<u16>(iface_num), 0u,
    };
    auto r = m_xhci->control_transfer(slot_id, req, {}, {}, 1000u);
    return r.is_ok() ? Error::ok() : r.error();
}

Error UsbBus::clear_endpoint_halt(u8 slot_id, u8 ep_addr) noexcept {
    if (!m_xhci || slot_id == 0u) return Error{ErrorCode::InvalidArgument, 0};
    const UsbSetupPacket req{
        0x02u, 0x01u, 0u, as<u16>(ep_addr), 0u,
    };
    auto r = m_xhci->control_transfer(slot_id, req, {}, {}, 1000u);
    return r.is_ok() ? Error::ok() : r.error();
}

const UsbDeviceRecord* UsbBus::find_by_slot(u8 slot_id) const noexcept {
    for (usize i = 0u; i < m_devices.size(); ++i) {
        if (m_devices[i].slot_id == slot_id) {
            return &m_devices[i];
        }
    }
    return nullptr;
}

const UsbDeviceRecord* UsbBus::find_by_interface_class(u8 cls,
                                                       Optional<u8> sub,
                                                       Optional<u8> proto,
                                                       usize index) const noexcept {
    usize seen = 0u;
    for (usize i = 0u; i < m_devices.size(); ++i) {
        if (m_devices[i].active_config.find_class_alt(cls, sub, proto) != nullptr) {
            if (seen == index) {
                return &m_devices[i];
            }
            ++seen;
        }
    }
    return nullptr;
}

Result<usize> UsbBus::register_device(u8 parent_slot_id,
                                      u8 root_port,
                                      u8 hub_port,
                                      u8 tier,
                                      u32 route_string,
                                      UsbSpeed speed,
                                      u8 tt_hub_slot,
                                      u8 tt_port) {
    if (!m_xhci || m_devices.size() >= kMaxDevices) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    const u16 init_mps = (speed == UsbSpeed::Super || speed == UsbSpeed::SuperPlus) ? 512u
                       : (speed == UsbSpeed::High)                                   ? 64u
                       : (speed == UsbSpeed::Low)                                    ? 8u
                                                                                     : 64u;
    auto slot_r = m_xhci->open_device(root_port, route_string, speed, tt_hub_slot, tt_port, init_mps);
    if (slot_r.is_err()) {
        return slot_r.error();
    }
    const u8 slot_id = slot_r.value();

    // 1. Read first 8 bytes of Device Descriptor to learn exact EP0 MaxPacketSize.
    u8 dev_buf[18]{};
    const UsbSetupPacket req_dev8{0x80u, 0x06u, 0x0100u, 0u, 8u};
    auto r8 = m_xhci->control_transfer(slot_id, req_dev8, MutByteRef(dev_buf, 8u), {}, 1000u);
    if (r8.is_err()) {
        keel::discard(m_xhci->disable_slot(slot_id));
        return r8.error();
    }
    u16 real_mps = dev_buf[7];
    if (speed == UsbSpeed::Super || speed == UsbSpeed::SuperPlus) {
        real_mps = (real_mps <= 16u) ? as<u16>(1u << real_mps) : 512u;
    }
    if (real_mps != init_mps && real_mps >= 8u && speed != UsbSpeed::Super && speed != UsbSpeed::SuperPlus) {
        const Error ev_err = m_xhci->update_ep0_max_packet_size(slot_id, real_mps);
        if (ev_err.is_err()) {
            keel::discard(m_xhci->disable_slot(slot_id));
            return ev_err;
        }
    }

    // 2. Read full 18-byte Device Descriptor.
    const UsbSetupPacket req_dev18{0x80u, 0x06u, 0x0100u, 0u, 18u};
    auto r18 = m_xhci->control_transfer(slot_id, req_dev18, MutByteRef(dev_buf, 18u), {}, 1000u);
    if (r18.is_err()) {
        keel::discard(m_xhci->disable_slot(slot_id));
        return r18.error();
    }
    auto dd_r = parse_usb_device_descriptor(ByteRef(dev_buf, 18u));
    if (dd_r.is_err()) {
        keel::discard(m_xhci->disable_slot(slot_id));
        return dd_r.error();
    }

    // 3. Scan ALL configurations (critical for multi-config devices like QEMU usb-net RNDIS+CDC-ECM).
    const u8 num_cfgs = (dd_r.value().num_configurations == 0u) ? 1u
                      : (dd_r.value().num_configurations > 4u)  ? 4u
                                                                : dd_r.value().num_configurations;
    Array<UsbParsedConfig> parsed_cfgs;
    Array<Array<u8>> raw_cfgs;
    for (u8 c = 0u; c < num_cfgs; ++c) {
        u8 hdr9[9]{};
        const UsbSetupPacket req_hdr{0x80u, 0x06u, as<u16>(0x0200u | as<u32>(c)), 0u, 9u};
        auto rh = m_xhci->control_transfer(slot_id, req_hdr, MutByteRef(hdr9, 9u), {}, 1000u);
        if (rh.is_err() || rh.value() < 9u) continue;
        const u16 tot = read_le16(hdr9 + 2u);
        if (tot < 9u || tot > 4096u) continue;
        Array<u8> raw;
        raw.resize(as<usize>(tot), u8{0});
        const UsbSetupPacket req_full{0x80u, 0x06u, as<u16>(0x0200u | as<u32>(c)), 0u, tot};
        auto rf = m_xhci->control_transfer(slot_id, req_full, raw.as_mut_ref(), {}, 1000u);
        if (rf.is_err() || rf.value() < 9u) continue;
        auto pc = parse_usb_configuration(ByteRef(raw.data(), rf.value()));
        if (pc.is_ok()) {
            parsed_cfgs.push_back(pc.value());
            raw_cfgs.push_back(keel::move(raw));
        }
    }
    if (parsed_cfgs.empty()) {
        keel::discard(m_xhci->disable_slot(slot_id));
        return Error{ErrorCode::InvalidData, 0};
    }

    const usize best_cfg_idx = select_best_usb_configuration(parsed_cfgs.as_ref());
    const u8 chosen_cfg_val = parsed_cfgs[best_cfg_idx].config_value;

    const UsbSetupPacket set_cfg{0x00u, 0x09u, as<u16>(chosen_cfg_val), 0u, 0u};
    auto sc_r = m_xhci->control_transfer(slot_id, set_cfg, {}, {}, 1000u);
    if (sc_r.is_err()) {
        keel::discard(m_xhci->disable_slot(slot_id));
        return sc_r.error();
    }

    UsbDeviceRecord rec{};
    rec.slot_id = slot_id;
    rec.parent_slot_id = parent_slot_id;
    rec.root_port = root_port;
    rec.hub_port = hub_port;
    rec.tier = tier;
    rec.tt_hub_slot = tt_hub_slot;
    rec.tt_port = tt_port;
    rec.route_string = route_string;
    rec.speed = speed;
    rec.dev_desc = dd_r.value();
    rec.active_config = parsed_cfgs[best_cfg_idx];
    rec.raw_config_bytes = keel::move(raw_cfgs[best_cfg_idx]);

    char sbuf[128]{};
    if (rec.dev_desc.i_manufacturer != 0u &&
        get_string_descriptor(slot_id, rec.dev_desc.i_manufacturer, MutStringRef(sbuf, sizeof(sbuf))).is_ok()) {
        rec.manufacturer.assign(StringRef(sbuf));
    }
    if (rec.dev_desc.i_product != 0u &&
        get_string_descriptor(slot_id, rec.dev_desc.i_product, MutStringRef(sbuf, sizeof(sbuf))).is_ok()) {
        rec.product.assign(StringRef(sbuf));
    }
    if (rec.dev_desc.i_serial != 0u &&
        get_string_descriptor(slot_id, rec.dev_desc.i_serial, MutStringRef(sbuf, sizeof(sbuf))).is_ok()) {
        rec.serial.assign(StringRef(sbuf));
    }

    const usize idx = m_devices.size();
    m_devices.push_back(keel::move(rec));
    return idx;
}

usize UsbBus::disconnect_root_port(u8 root_port) noexcept {
    if (root_port == 0u) return 0u;
    if (root_port < m_port_fail_strikes.size()) {
        m_port_fail_strikes[root_port] = 0u;
    }

    // Disable xHCI slots in descending tier order (leaf devices first, then parent hubs).
    for (i32 tier = 8; tier >= 1; --tier) {
        for (usize i = 0u; i < m_devices.size(); ++i) {
            if (m_devices[i].root_port == root_port && as<i32>(m_devices[i].tier) == tier) {
                if (m_xhci && m_xhci->is_initialized() && m_devices[i].slot_id != 0u) {
                    keel::discard(m_xhci->disable_slot(m_devices[i].slot_id));
                }
            }
        }
    }

    usize write_idx = 0u;
    usize removed = 0u;
    for (usize i = 0u; i < m_devices.size(); ++i) {
        if (m_devices[i].root_port == root_port) {
            ++removed;
            continue;
        }
        if (write_idx != i) {
            m_devices[write_idx] = keel::move(m_devices[i]);
        }
        ++write_idx;
    }
    if (removed > 0u) {
        m_devices.resize(write_idx);
    }
    return removed;
}

UsbHotplugSummary UsbBus::poll_hotplug(PageBitmapAllocator& pages) {
    UsbHotplugSummary summary{};
    if (!m_xhci || !m_xhci->is_initialized()) {
        return summary;
    }

    const u8 ports = m_xhci->root_port_count();
    m_xhci->poll_events();
    if (!m_force_rescan && m_xhci->is_irq_enabled() && !m_xhci->has_port_change_pending()) {
        bool any_retry = false;
        for (u8 p = 1u; p <= ports; ++p) {
            if (p < m_port_fail_strikes.size() &&
                m_port_fail_strikes[p] > 0u &&
                m_port_fail_strikes[p] < 3u) {
                any_retry = true;
                break;
            }
        }
        if (!any_retry) {
            m_hotplug_idle_ticks = 0u;
            return summary;
        }
    } else {
        m_hotplug_idle_ticks = 0u;
    }

    const bool force_all = m_force_rescan;
    m_force_rescan = false;

    for (u8 p = 1u; p <= ports; ++p) {
        bool has_existing = false;
        for (usize i = 0u; i < m_devices.size(); ++i) {
            if (m_devices[i].root_port == p) {
                has_existing = true;
                break;
            }
        }

        bool connected = false;
        const bool changed = m_xhci->query_and_ack_port_change(p, connected);
        if (!changed) {
            connected = m_xhci->is_port_connected(p);
        }
        if ((!connected || changed) && p < m_port_fail_strikes.size()) {
            m_port_fail_strikes[p] = 0u;
        }

        if (has_existing && (!connected || changed)) {
            summary.removed += disconnect_root_port(p);
            has_existing = false;
        }

        const bool retry_pending = (p < m_port_fail_strikes.size()) &&
                                   (m_port_fail_strikes[p] > 0u) &&
                                   (m_port_fail_strikes[p] < 3u);
        if (!has_existing && connected && (changed || force_all || retry_pending)) {
            // 25 ms debounce for real USB-C / XMOS DSP hot-plug bounce before port reset.
            if (changed || retry_pending) {
                if (sched_is_active()) {
                    sched_sleep_ns(25000000ULL);
                } else {
                    sleep_us(25000u);
                }
                if (!m_xhci->is_port_connected(p)) {
                    continue;
                }
            }

            bool enum_ok = false;
            UsbSpeed speed = UsbSpeed::Unknown;
            if (m_xhci->reset_and_enable_root_port(p, speed).is_ok() && speed != UsbSpeed::Unknown) {
                const usize before = m_devices.size();
                auto idx_r = register_device(0u, p, 0u, 1u, 0u, speed, 0u, 0u);
                if (idx_r.is_ok()) {
                    enum_ok = true;
                    const usize dev_idx = idx_r.value();
                    if (m_devices[dev_idx].is_hub()) {
                        keel::discard(usb_enumerate_hub_children(pages, *m_xhci, *this, dev_idx));
                    }
                    summary.added += (m_devices.size() - before);
                }
            }
            if (p < m_port_fail_strikes.size()) {
                if (enum_ok) {
                    m_port_fail_strikes[p] = 0u;
                } else if (m_port_fail_strikes[p] < 3u) {
                    ++m_port_fail_strikes[p];
                }
            }
            // Clear any CSC raised by the port reset itself so the next poll stays quiet.
            bool ack_conn = false;
            keel::discard(m_xhci->query_and_ack_port_change(p, ack_conn));
        }
    }
    return summary;
}

Result<usize> UsbBus::enumerate(PageBitmapAllocator& pages, XhciController& xhci) {
    shutdown();
    if (!xhci.is_initialized()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    m_xhci = &xhci;
    m_hotplug_idle_ticks = 0u;

    const u8 ports = xhci.root_port_count();
    for (u8 p = 1u; p <= ports; ++p) {
        if (!xhci.is_port_connected(p)) {
            bool dummy = false;
            keel::discard(xhci.query_and_ack_port_change(p, dummy));
            continue;
        }
        UsbSpeed speed = UsbSpeed::Unknown;
        if (xhci.reset_and_enable_root_port(p, speed).is_err() || speed == UsbSpeed::Unknown) {
            bool dummy = false;
            keel::discard(xhci.query_and_ack_port_change(p, dummy));
            continue;
        }
        auto idx_r = register_device(0u, p, 0u, 1u, 0u, speed, 0u, 0u);
        if (idx_r.is_ok()) {
            const usize dev_idx = idx_r.value();
            if (m_devices[dev_idx].is_hub()) {
                keel::discard(usb_enumerate_hub_children(pages, xhci, *this, dev_idx));
            }
        }
        // Clear initial boot CSC / latched Port Status Change so the first poll_hotplug stays idle.
        bool dummy = false;
        keel::discard(xhci.query_and_ack_port_change(p, dummy));
    }
    return m_devices.size();
}

void UsbBus::shutdown() noexcept {
    if (m_xhci && m_xhci->is_initialized()) {
        for (usize i = 0u; i < m_devices.size(); ++i) {
            if (m_devices[i].slot_id != 0u) {
                keel::discard(m_xhci->disable_slot(m_devices[i].slot_id));
            }
        }
    }
    m_devices.clear();
    m_devices.shrink_to_fit();
    m_port_fail_strikes.fill(0u);
    m_force_rescan = false;
    m_hotplug_idle_ticks = 0u;
    m_xhci = nullptr;
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
