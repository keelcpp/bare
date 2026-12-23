#include "keel/bare/usb_net.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

[[nodiscard]] u16 read_le16(const u8* p) noexcept {
    return as<u16>(as<u32>(p[0]) | (as<u32>(p[1]) << 8));
}

} // namespace

Error parse_cdc_ecm_functional_descriptors(ByteRef cs_bytes, CdcEcmDescInfo& out) noexcept {
    out = CdcEcmDescInfo{};
    if (cs_bytes.empty() || !cs_bytes.data()) {
        return Error{ErrorCode::InvalidData, 0};
    }
    usize pos = 0u;
    while (pos + 3u <= cs_bytes.size()) {
        const usize dlen = as<usize>(cs_bytes[pos]);
        const u8 dtype = cs_bytes[pos + 1u];
        const u8 subtype = cs_bytes[pos + 2u];
        if (dlen < 3u || dlen > cs_bytes.size() - pos) {
            break;
        }
        if (dtype == 0x24u) {
            if (subtype == 0x06u && dlen >= 5u) {
                // CDC Union Functional Descriptor
                out.has_union = true;
                out.control_iface = cs_bytes[pos + 3u];
                out.data_iface = cs_bytes[pos + 4u];
            } else if (subtype == 0x0Fu && dlen >= 13u) {
                // CDC Ethernet Networking Functional Descriptor
                out.has_ethernet = true;
                out.i_mac_address = cs_bytes[pos + 3u];
                const u16 seg = read_le16(cs_bytes.data() + pos + 8u);
                if (seg >= 60u && seg <= 9000u) {
                    out.max_segment_size = seg;
                }
            }
        }
        pos += dlen;
    }
    return (out.has_ethernet || out.has_union) ? Error::ok() : Error{ErrorCode::NotFound, 0};
}

#if defined(KEEL_FREESTANDING)

Error UsbCdcEcmDevice::init(PageBitmapAllocator& pages,
                            UsbBus& bus,
                            const UsbDeviceRecord& dev) noexcept {
    shutdown();
    XhciController* xhci = bus.controller();
    if (!xhci) return Error{ErrorCode::InvalidArgument, 0};

    const UsbInterfaceAltInfo* comm = dev.active_config.find_class_alt(0x02u, 0x06u);
    if (!comm) {
        return Error{ErrorCode::NotFound, 0};
    }

    CdcEcmDescInfo info{};
    const ByteRef cs = dev.slice_raw_config(comm->cs_offset, comm->cs_length);
    if (parse_cdc_ecm_functional_descriptors(cs, info).is_err() || !info.has_ethernet) {
        return Error{ErrorCode::InvalidData, 0};
    }

    // Read MAC address string descriptor (12 hex digits).
    char mac_str[64]{};
    const Error str_err = bus.get_string_descriptor(dev.slot_id, info.i_mac_address,
                                                    MutStringRef(mac_str, sizeof(mac_str)));
    if (str_err.is_err()) {
        return str_err;
    }
    const Optional<MacAddr> mac = parse_usb_hex_mac(StringRef(mac_str));
    if (!mac.has_value()) {
        return Error{ErrorCode::InvalidData, 0};
    }

    // Locate Data Interface (Class 0x0A) alternate setting with Bulk IN + Bulk OUT endpoints.
    const UsbInterfaceAltInfo* data_alt = nullptr;
    const UsbEndpointInfo* ep_in = nullptr;
    const UsbEndpointInfo* ep_out = nullptr;
    for (usize i = 0u; i < dev.active_config.alt_count; ++i) {
        const UsbInterfaceAltInfo& a = dev.active_config.alts[i];
        if (a.class_code != 0x0Au) continue;
        if (info.has_union && a.iface_num != info.data_iface) continue;
        const UsbEndpointInfo* in = a.find_endpoint(UsbEndpointType::Bulk, true);
        const UsbEndpointInfo* out = a.find_endpoint(UsbEndpointType::Bulk, false);
        if (in && out) {
            data_alt = &a;
            ep_in = in;
            ep_out = out;
            break;
        }
    }
    if (!data_alt || !ep_in || !ep_out) {
        return Error{ErrorCode::NotFound, 0};
    }

    auto rx_dma_r = DmaBuffer::alloc(pages, (kRxSlots * kSlotStride) / kPageSize);
    if (rx_dma_r.is_err()) {
        return rx_dma_r.error();
    }

    const XhciEndpointConfig eps[2] = {
        {ep_in->addr, UsbEndpointType::Bulk, ep_in->max_packet_size, 0u, ep_in->max_burst, 0u, 0u},
        {ep_out->addr, UsbEndpointType::Bulk, ep_out->max_packet_size, 0u, ep_out->max_burst, 0u, 0u},
    };
    const Error cfg_err = xhci->configure_endpoints(dev.slot_id, ArrayRef<XhciEndpointConfig>(eps, 2u));
    if (cfg_err.is_err()) {
        return cfg_err;
    }

    // Activate Data Interface alternate setting (e.g. AltSetting 1).
    const Error alt_err = bus.set_interface(dev.slot_id, data_alt->iface_num, data_alt->alt_setting);
    if (alt_err.is_err()) {
        return alt_err;
    }

    // SET_ETHERNET_PACKET_FILTER: Promiscuous=0 | AllMulticast=1 | Directed=2 | Broadcast=3 -> 0x000E.
    const UsbSetupPacket pkt_filter{0x21u, 0x43u, 0x000Eu, as<u16>(comm->iface_num), 0u};
    keel::discard(xhci->control_transfer(dev.slot_id, pkt_filter, {}, {}, 500u));

    m_bus = &bus;
    m_xhci = xhci;
    m_slot_id = dev.slot_id;
    m_ep_in = ep_in->addr;
    m_ep_out = ep_out->addr;
    m_out_mps = (ep_out->max_packet_size > 0u) ? ep_out->max_packet_size : 512u;
    m_mac = *mac;
    m_mtu = (info.max_segment_size > 14u) ? as<u32>(info.max_segment_size - 14u) : 1500u;
    if (m_mtu > 1500u) m_mtu = 1500u;
    m_rx_dma = keel::move(rx_dma_r.value());
    m_initialized = true;

    for (usize i = 0u; i < kRxSlots; ++i) {
        RxSlot& rs = m_rx_slots[i];
        rs.phys = m_rx_dma.phys() + as<u64>(i * kSlotStride);
        rs.virt = m_rx_dma.virt() + i * kSlotStride;
        const auto sr = m_xhci->submit_async_transfer(
            m_slot_id, m_ep_in, rs.phys, as<u32>(kSlotStride), false
        );
        rs.trb_phys = sr.is_ok() ? sr.value() : 0u;
        rs.in_flight = sr.is_ok();
    }
    return Error::ok();
}

void UsbCdcEcmDevice::shutdown() noexcept {
    if (m_initialized && m_xhci && m_xhci->is_initialized() && m_slot_id != 0u) {
        if (m_ep_in != 0u) {
            keel::discard(m_xhci->stop_endpoint(m_slot_id, m_ep_in));
        }
        if (m_ep_out != 0u) {
            keel::discard(m_xhci->stop_endpoint(m_slot_id, m_ep_out));
        }
    }
    m_rx_dma.reset();
    for (usize i = 0u; i < kRxSlots; ++i) {
        m_rx_slots[i] = RxSlot{};
    }
    m_bus = nullptr;
    m_xhci = nullptr;
    m_slot_id = 0u;
    m_ep_in = 0u;
    m_ep_out = 0u;
    m_initialized = false;
}

Error UsbCdcEcmDevice::send_frame(ByteRef frame) noexcept {
    if (!m_initialized || !m_xhci || frame.size() < 14u || frame.size() > 1514u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(m_tx_lock);
    auto r = m_xhci->bulk_transfer(m_slot_id, m_ep_out, {}, frame, 1000u);
    if (r.is_err()) {
        if (r.error().os_error == as<i32>(kXhciCcStall)) {
            keel::discard(m_bus->clear_endpoint_halt(m_slot_id, m_ep_out));
            keel::discard(m_xhci->reset_halted_endpoint(m_slot_id, m_ep_out));
        }
        return r.error();
    }
    // CDC-ECM 1.2 §3.3.1: terminate frames whose length is an exact multiple of wMaxPacketSize with a ZLP.
    if (m_out_mps > 0u && (frame.size() % as<usize>(m_out_mps)) == 0u) {
        keel::discard(m_xhci->send_bulk_zlp(m_slot_id, m_ep_out, 500u));
    }
    return Error::ok();
}

usize UsbCdcEcmDevice::poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept {
    if (!m_initialized || !m_xhci) return 0u;
    usize delivered = 0u;
    for (usize n = 0u; n < kRxSlots; ++n) {
        XhciAsyncCompletion comp{};
        if (!m_xhci->poll_endpoint_completion(m_slot_id, m_ep_in, as<u32>(kSlotStride), comp)) {
            break;
        }
        usize slot_idx = kRxSlots;
        for (usize i = 0u; i < kRxSlots; ++i) {
            if (m_rx_slots[i].in_flight && m_rx_slots[i].trb_phys == comp.trb_phys) {
                slot_idx = i;
                break;
            }
        }
        if (slot_idx >= kRxSlots) {
            continue;
        }
        RxSlot& rs = m_rx_slots[slot_idx];
        rs.in_flight = false;
        if (comp.ok() && comp.actual_bytes >= 14u && comp.actual_bytes <= kSlotStride) {
            dma_rmb();
            on_frame(ByteRef(rs.virt, as<usize>(comp.actual_bytes)));
            ++delivered;
        }
        const auto resub = m_xhci->submit_async_transfer(
            m_slot_id, m_ep_in, rs.phys, as<u32>(kSlotStride), false
        );
        rs.trb_phys = resub.is_ok() ? resub.value() : 0u;
        rs.in_flight = resub.is_ok();
    }
    return delivered;
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
