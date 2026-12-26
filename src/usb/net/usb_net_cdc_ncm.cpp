#include "keel/bare/nic_drivers.h"
#include "keel/bare/usb_net.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr u32 kNth16Sig = 0x484D434Eu; // "NCMH"
constexpr u32 kNdp16Sig = 0x304D434Eu; // "NCM0"

inline void put_le16(u8* p, u16 v) noexcept {
    p[0] = as<u8>(v & 0xFFu);
    p[1] = as<u8>(v >> 8);
}

inline void put_le32(u8* p, u32 v) noexcept {
    p[0] = as<u8>(v & 0xFFu);
    p[1] = as<u8>((v >> 8) & 0xFFu);
    p[2] = as<u8>((v >> 16) & 0xFFu);
    p[3] = as<u8>((v >> 24) & 0xFFu);
}

[[nodiscard]] inline u16 get_le16(const u8* p) noexcept {
    return as<u16>(p[0]) | as<u16>(as<u16>(p[1]) << 8);
}

[[nodiscard]] inline u32 get_le32(const u8* p) noexcept {
    return as<u32>(p[0]) | (as<u32>(p[1]) << 8) | (as<u32>(p[2]) << 16) | (as<u32>(p[3]) << 24);
}

} // namespace

usize ncm_pack_ntb16(ByteRef eth_frame, u16 seq, MutByteRef out_ntb) noexcept {
    // Layout: NTH16 (12B) + NDP16 (16B: header 8B + datagram0 4B + terminator 4B) + eth_frame
    const usize hdr_bytes = 28u;
    if (eth_frame.empty() || out_ntb.size() < hdr_bytes + eth_frame.size()) {
        return 0u;
    }
    const usize total = hdr_bytes + eth_frame.size();
    mem_zero(out_ntb.data(), hdr_bytes);

    put_le32(out_ntb.data() + 0u, kNth16Sig);
    put_le16(out_ntb.data() + 4u, 12u);
    put_le16(out_ntb.data() + 6u, seq);
    put_le16(out_ntb.data() + 8u, as<u16>(total));
    put_le16(out_ntb.data() + 10u, 12u);

    put_le32(out_ntb.data() + 12u, kNdp16Sig);
    put_le16(out_ntb.data() + 16u, 16u);
    put_le16(out_ntb.data() + 18u, 0u);
    put_le16(out_ntb.data() + 20u, as<u16>(hdr_bytes));
    put_le16(out_ntb.data() + 22u, as<u16>(eth_frame.size()));

    mem_copy(out_ntb.data() + hdr_bytes, eth_frame.data(), eth_frame.size());
    return total;
}

usize ncm_unpack_ntb16(ByteRef ntb, FunctionRef<void(ByteRef)> on_frame) noexcept {
    if (ntb.size() < 28u || get_le32(ntb.data()) != kNth16Sig) {
        return 0u;
    }
    const usize block_len = as<usize>(get_le16(ntb.data() + 8u));
    const usize limit = (block_len > 0u && block_len <= ntb.size()) ? block_len : ntb.size();
    usize ndp_off = as<usize>(get_le16(ntb.data() + 10u));
    usize count = 0u;

    for (u32 chain = 0u; chain < 8u && ndp_off != 0u && ndp_off + 8u <= limit; ++chain) {
        const u8* ndp = ntb.data() + ndp_off;
        if (get_le32(ndp) != kNdp16Sig) break;
        const usize ndp_len = as<usize>(get_le16(ndp + 4u));
        const usize next_ndp = as<usize>(get_le16(ndp + 6u));
        if (ndp_len < 12u || ndp_off + ndp_len > limit) break;
        for (usize off = 8u; off + 4u <= ndp_len; off += 4u) {
            const usize dg_idx = as<usize>(get_le16(ndp + off));
            const usize dg_len = as<usize>(get_le16(ndp + off + 2u));
            if (dg_idx == 0u && dg_len == 0u) break;
            if (dg_len > 0u && dg_idx + dg_len <= limit) {
                on_frame(ByteRef(ntb.data() + dg_idx, dg_len));
                ++count;
            }
        }
        ndp_off = next_ndp;
    }
    return count;
}

#if defined(KEEL_FREESTANDING)

Error UsbCdcNcmDevice::init(PageBitmapAllocator& pages, UsbBus& bus, const UsbDeviceRecord& dev) noexcept {
    shutdown();
    XhciController* xhci = bus.controller();
    if (!xhci) return Error{ErrorCode::InvalidArgument, 0};

    const UsbInterfaceAltInfo* ctrl = nullptr;
    const UsbInterfaceAltInfo* data = nullptr;
    const UsbEndpointInfo* ep_in = nullptr;
    const UsbEndpointInfo* ep_out = nullptr;
    for (usize i = 0u; i < dev.active_config.alt_count; ++i) {
        const auto& a = dev.active_config.alts[i];
        if (a.class_code == 0x02u && a.subclass == 0x0Du && !ctrl) {
            ctrl = &a;
            break;
        }
    }
    if (!ctrl) return Error{ErrorCode::NotFound, 0};

    CdcEcmDescInfo info{};
    const ByteRef cs = dev.slice_raw_config(ctrl->cs_offset, ctrl->cs_length);
    keel::discard(parse_cdc_ecm_functional_descriptors(cs, info));

    for (usize i = 0u; i < dev.active_config.alt_count; ++i) {
        const auto& a = dev.active_config.alts[i];
        if (a.class_code != 0x0Au) continue;
        if (info.has_union && a.iface_num != info.data_iface) continue;
        const UsbEndpointInfo* in = a.find_endpoint(UsbEndpointType::Bulk, true);
        const UsbEndpointInfo* out = a.find_endpoint(UsbEndpointType::Bulk, false);
        if (in && out) {
            data = &a;
            ep_in = in;
            ep_out = out;
            break;
        }
    }
    if (!data || !ep_in || !ep_out) return Error{ErrorCode::NotFound, 0};

    auto dma_r = DmaBuffer::alloc(pages, (kRxSlots * kSlotStride) / kPageSize, 1u);
    if (dma_r.is_err()) return dma_r.error();

    // Reset data interface to alt 0 before negotiating NTB input size.
    keel::discard(bus.set_interface(dev.slot_id, data->iface_num, 0u));

    // Query GET_NTB_PARAMETERS and program SET_NTB_INPUT_SIZE <= kSlotStride to prevent xHCI Babble.
    u8 ntb_params[28]{};
    const UsbSetupPacket get_ntb_params{0xA1u, 0x80u, 0u, as<u16>(ctrl->iface_num), 28u};
    u32 max_in = as<u32>(kSlotStride);
    if (xhci->control_transfer(dev.slot_id, get_ntb_params, MutByteRef(ntb_params, sizeof(ntb_params)), {}, 500u).is_ok()) {
        const u32 dev_in_max = get_le32(ntb_params + 4u);
        if (dev_in_max >= 2048u && dev_in_max < max_in) {
            max_in = dev_in_max;
        }
    }
    u8 max_in_le[4]{};
    put_le32(max_in_le, max_in);
    const UsbSetupPacket set_ntb_in_sz{0x21u, 0x86u, 0u, as<u16>(ctrl->iface_num), 4u};
    keel::discard(xhci->control_transfer(dev.slot_id, set_ntb_in_sz, {}, ByteRef(max_in_le, sizeof(max_in_le)), 500u));

    const XhciEndpointConfig eps[2] = {
        {ep_in->addr, UsbEndpointType::Bulk, ep_in->max_packet_size, 0u, ep_in->max_burst, 0u, 0u},
        {ep_out->addr, UsbEndpointType::Bulk, ep_out->max_packet_size, 0u, ep_out->max_burst, 0u, 0u},
    };
    const Error cfg_err = xhci->configure_endpoints(dev.slot_id, ArrayRef<XhciEndpointConfig>(eps, 2u));
    if (cfg_err.is_err()) return cfg_err;
    keel::discard(bus.set_interface(dev.slot_id, data->iface_num, data->alt_setting));

    // SET_ETHERNET_PACKET_FILTER: AllMulticast | Directed | Broadcast (0x000E)
    const UsbSetupPacket pkt_filter{0x21u, 0x43u, 0x000Eu, as<u16>(ctrl->iface_num), 0u};
    keel::discard(xhci->control_transfer(dev.slot_id, pkt_filter, {}, {}, 500u));

    m_mac = MacAddr{0x02u, 0x4Eu, 0x43u, 0x4Du, 0x00u, dev.slot_id};
    if (info.has_ethernet && info.i_mac_address != 0u) {
        char mac_str[64]{};
        if (bus.get_string_descriptor(dev.slot_id, info.i_mac_address, MutStringRef(mac_str, sizeof(mac_str))).is_ok()) {
            if (const auto parsed = parse_usb_hex_mac(StringRef(mac_str))) {
                m_mac = *parsed;
            }
        }
    }

    m_bus = &bus;
    m_xhci = xhci;
    m_slot_id = dev.slot_id;
    m_ep_in = ep_in->addr;
    m_ep_out = ep_out->addr;
    m_rx_dma = keel::move(dma_r.value());
    mem_zero(m_rx_dma.virt(), kRxSlots * kSlotStride);
    m_seq = 0u;
    m_initialized = true;

    for (usize i = 0u; i < kRxSlots; ++i) {
        const u64 pa = m_rx_dma.phys() + as<u64>(i * kSlotStride);
        const auto sr = m_xhci->submit_async_transfer(m_slot_id, m_ep_in, pa, as<u32>(kSlotStride), false);
        m_rx_trb[i] = sr.is_ok() ? sr.value() : 0u;
        m_rx_inflight[i] = sr.is_ok();
    }
    return Error::ok();
}

void UsbCdcNcmDevice::shutdown() noexcept {
    if (m_initialized && m_xhci && m_xhci->is_initialized() && m_slot_id != 0u) {
        if (m_ep_in != 0u) keel::discard(m_xhci->stop_endpoint(m_slot_id, m_ep_in));
        if (m_ep_out != 0u) keel::discard(m_xhci->stop_endpoint(m_slot_id, m_ep_out));
    }
    m_rx_dma.reset();
    for (usize i = 0u; i < kRxSlots; ++i) {
        m_rx_inflight[i] = false;
        m_rx_trb[i] = 0u;
    }
    m_xhci = nullptr;
    m_bus = nullptr;
    m_initialized = false;
}

Error UsbCdcNcmDevice::send_frame(ByteRef frame) noexcept {
    if (!m_initialized || !m_xhci || frame.empty() || frame.size() > 1536u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(m_tx_lock);
    StaticArray<u8, 1600> ntb{};
    const usize n = ncm_pack_ntb16(frame, m_seq++, ntb.as_mut_ref());
    if (n == 0u) return Error{ErrorCode::OutOfRange, 0};
    auto r = m_xhci->bulk_transfer(m_slot_id, m_ep_out, {}, ByteRef(ntb.data(), n), 1000u);
    return r.is_ok() ? Error::ok() : r.error();
}

usize UsbCdcNcmDevice::poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept {
    if (!m_initialized || !m_xhci) return 0u;
    usize delivered = 0u;
    for (usize n = 0u; n < kRxSlots; ++n) {
        XhciAsyncCompletion comp{};
        if (!m_xhci->poll_endpoint_completion(m_slot_id, m_ep_in, as<u32>(kSlotStride), comp)) {
            break;
        }
        usize slot_idx = kRxSlots;
        for (usize i = 0u; i < kRxSlots; ++i) {
            if (m_rx_inflight[i] && m_rx_trb[i] == comp.trb_phys) {
                slot_idx = i;
                break;
            }
        }
        if (slot_idx >= kRxSlots) continue;
        m_rx_inflight[slot_idx] = false;
        if (comp.ok() && comp.actual_bytes >= 28u && comp.actual_bytes <= kSlotStride) {
            dma_rmb();
            delivered += ncm_unpack_ntb16(
                ByteRef(m_rx_dma.virt() + slot_idx * kSlotStride, as<usize>(comp.actual_bytes)),
                on_frame
            );
        }
        const u64 pa = m_rx_dma.phys() + as<u64>(slot_idx * kSlotStride);
        const auto resub = m_xhci->submit_async_transfer(m_slot_id, m_ep_in, pa, as<u32>(kSlotStride), false);
        m_rx_trb[slot_idx] = resub.is_ok() ? resub.value() : 0u;
        m_rx_inflight[slot_idx] = resub.is_ok();
    }
    return delivered;
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
