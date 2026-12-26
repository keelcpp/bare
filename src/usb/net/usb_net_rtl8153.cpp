#include "keel/bare/nic_drivers.h"
#include "keel/memory.h"

namespace keel::bare {

bool is_usb_rtl8153_id(u16 vendor_id, u16 product_id) noexcept {
    if (vendor_id != 0x0BDAu) return false;
    return product_id == 0x8152u || product_id == 0x8153u || product_id == 0x8156u;
}

namespace {

inline void put_le32(u8* p, u32 v) noexcept {
    p[0] = as<u8>(v & 0xFFu);
    p[1] = as<u8>((v >> 8) & 0xFFu);
    p[2] = as<u8>((v >> 16) & 0xFFu);
    p[3] = as<u8>((v >> 24) & 0xFFu);
}

[[nodiscard]] inline u32 get_le32(const u8* p) noexcept {
    return as<u32>(p[0]) | (as<u32>(p[1]) << 8) | (as<u32>(p[2]) << 16) | (as<u32>(p[3]) << 24);
}

} // namespace

usize rtl8153_pack_tx(ByteRef eth_frame, MutByteRef out_pkt) noexcept {
    if (eth_frame.empty() || out_pkt.size() < 8u + eth_frame.size()) return 0u;
    const u32 opts1 = (1u << 31) | (1u << 30) | as<u32>(eth_frame.size() & 0x7FFFu);
    put_le32(out_pkt.data() + 0u, opts1);
    put_le32(out_pkt.data() + 4u, 0u);
    mem_copy(out_pkt.data() + 8u, eth_frame.data(), eth_frame.size());
    return 8u + eth_frame.size();
}

usize rtl8153_unpack_rx(ByteRef pkt, FunctionRef<void(ByteRef)> on_frame) noexcept {
    usize pos = 0u;
    usize count = 0u;
    while (pos + 24u <= pkt.size()) {
        const u32 opts1 = get_le32(pkt.data() + pos);
        const usize raw_len = as<usize>(opts1 & 0x7FFFu);
        if (raw_len <= 4u || pos + 24u + raw_len > pkt.size()) break;
        on_frame(ByteRef(pkt.data() + pos + 24u, raw_len - 4u));
        ++count;
        pos = (pos + 24u + raw_len + 7u) & ~usize{7};
    }
    return count;
}

#if defined(KEEL_FREESTANDING)

Error UsbRtl8153Device::init(PageBitmapAllocator& pages, UsbBus& bus, const UsbDeviceRecord& dev) noexcept {
    shutdown();
    if (!is_usb_rtl8153_id(dev.dev_desc.vendor_id, dev.dev_desc.product_id)) {
        return Error{ErrorCode::NotFound, 0};
    }
    XhciController* xhci = bus.controller();
    if (!xhci) return Error{ErrorCode::InvalidArgument, 0};

    const UsbEndpointInfo* ep_in = nullptr;
    const UsbEndpointInfo* ep_out = nullptr;
    for (usize i = 0u; i < dev.active_config.alt_count; ++i) {
        const auto& a = dev.active_config.alts[i];
        const UsbEndpointInfo* in = a.find_endpoint(UsbEndpointType::Bulk, true);
        const UsbEndpointInfo* out = a.find_endpoint(UsbEndpointType::Bulk, false);
        if (in && out) {
            ep_in = in;
            ep_out = out;
            break;
        }
    }
    if (!ep_in || !ep_out) return Error{ErrorCode::NotFound, 0};

    auto dma_r = DmaBuffer::alloc(pages, (kRxSlots * kSlotStride) / kPageSize, 1u);
    if (dma_r.is_err()) return dma_r.error();

    const XhciEndpointConfig eps[2] = {
        {ep_in->addr, UsbEndpointType::Bulk, ep_in->max_packet_size, 0u, ep_in->max_burst, 0u, 0u},
        {ep_out->addr, UsbEndpointType::Bulk, ep_out->max_packet_size, 0u, ep_out->max_burst, 0u, 0u},
    };
    const Error cfg_err = xhci->configure_endpoints(dev.slot_id, ArrayRef<XhciEndpointConfig>(eps, 2u));
    if (cfg_err.is_err()) return cfg_err;

    m_bus = &bus;
    m_xhci = xhci;
    m_slot_id = dev.slot_id;
    m_ep_in = ep_in->addr;
    m_ep_out = ep_out->addr;
    m_mac = MacAddr{0x02u, 0x81u, 0x53u, 0x00u, 0x00u, m_slot_id};
    // Read 6-byte MAC from PLA_IDR (0xC000) with MCU_TYPE_PLA (0x0100) | BYTE_EN_SIX_BYTES (0x3F).
    u8 idr[8]{};
    const UsbSetupPacket get_mac{0xC0u, 0x05u, 0xC000u, 0x013Fu, 8u};
    if (m_xhci->control_transfer(m_slot_id, get_mac, MutByteRef(idr, sizeof(idr)), {}, 500u).is_ok()) {
        const bool all_zero = (idr[0] == 0u && idr[1] == 0u && idr[2] == 0u && idr[3] == 0u && idr[4] == 0u && idr[5] == 0u);
        const bool all_ff = (idr[0] == 0xFFu && idr[1] == 0xFFu && idr[2] == 0xFFu && idr[3] == 0xFFu && idr[4] == 0xFFu && idr[5] == 0xFFu);
        if (!all_zero && !all_ff) {
            mem_copy(m_mac.data(), idr, 6u);
        }
    }
    // Enable RTL8152/8153/8156 PLA_RCR (0xC010: accept physical/multicast/broadcast) and PLA_CR (0xE813: RE|TE).
    u8 rcr[4]{};
    put_le32(rcr, 0x0000000Eu);
    const UsbSetupPacket set_rcr{0x40u, 0x05u, 0xC010u, 0x010Fu, 4u};
    keel::discard(m_xhci->control_transfer(m_slot_id, set_rcr, {}, ByteRef(rcr, sizeof(rcr)), 500u));
    const u8 cr_en[4] = {0u, 0u, 0u, 0x0Cu};
    const UsbSetupPacket set_cr{0x40u, 0x05u, 0xE810u, 0x0108u, 4u};
    keel::discard(m_xhci->control_transfer(m_slot_id, set_cr, {}, ByteRef(cr_en, sizeof(cr_en)), 500u));

    m_rx_dma = keel::move(dma_r.value());
    mem_zero(m_rx_dma.virt(), kRxSlots * kSlotStride);
    m_initialized = true;

    for (usize i = 0u; i < kRxSlots; ++i) {
        const u64 pa = m_rx_dma.phys() + as<u64>(i * kSlotStride);
        const auto sr = m_xhci->submit_async_transfer(m_slot_id, m_ep_in, pa, as<u32>(kSlotStride), false);
        m_rx_trb[i] = sr.is_ok() ? sr.value() : 0u;
        m_rx_inflight[i] = sr.is_ok();
    }
    return Error::ok();
}

void UsbRtl8153Device::shutdown() noexcept {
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

Error UsbRtl8153Device::send_frame(ByteRef frame) noexcept {
    if (!m_initialized || !m_xhci || frame.empty() || frame.size() > 1536u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(m_tx_lock);
    StaticArray<u8, 1600> pkt{};
    const usize n = rtl8153_pack_tx(frame, pkt.as_mut_ref());
    if (n == 0u) return Error{ErrorCode::OutOfRange, 0};
    auto r = m_xhci->bulk_transfer(m_slot_id, m_ep_out, {}, ByteRef(pkt.data(), n), 1000u);
    return r.is_ok() ? Error::ok() : r.error();
}

usize UsbRtl8153Device::poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept {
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
        if (comp.ok() && comp.actual_bytes > 28u && comp.actual_bytes <= kSlotStride) {
            dma_rmb();
            delivered += rtl8153_unpack_rx(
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
