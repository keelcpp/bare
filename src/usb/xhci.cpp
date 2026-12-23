#include "keel/bare/xhci.h"
#include "keel/bare/arch.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/xhci_controller_profile.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr u32 kTrbCycleBit = 1u << 0;
constexpr u32 kTrbToggleCycleBit = 1u << 1;
constexpr u32 kTrbIspBit = 1u << 2;
constexpr u32 kTrbChainBit = 1u << 4;
constexpr u32 kTrbIocBit = 1u << 5;
constexpr u32 kTrbIdtBit = 1u << 6;
constexpr u32 kTrbDirInBit = 1u << 16;
constexpr u32 kTrbSiaBit = 1u << 31;

[[nodiscard]] constexpr u32 make_trb_type(u8 type) noexcept {
    return as<u32>(type) << 10;
}

[[nodiscard]] u8 log2_floor_u32(u32 v) noexcept {
    u8 shift = 0u;
    while (v > 1u) {
        v >>= 1u;
        ++shift;
    }
    return shift;
}

} // namespace

void XhciRingState::init(XhciTrb* trb_virt, u64 trb_phys, usize cap) noexcept {
    trbs = trb_virt;
    base_phys = trb_phys;
    capacity = cap;
    enqueue_idx = 0u;
    cycle = 1u;
    if (trbs && capacity >= 2u) {
        mem_zero(trbs, capacity * sizeof(XhciTrb));
    }
}

u64 XhciRingState::current_enqueue_phys() const noexcept {
    return base_phys + as<u64>(enqueue_idx) * as<u64>(sizeof(XhciTrb));
}

u64 XhciRingState::enqueue(u64 param, u32 status, u32 control_no_cycle) noexcept {
    if (!trbs || capacity < 2u) {
        return 0u;
    }
    if (enqueue_idx >= capacity - 1u) {
        XhciTrb& link = trbs[capacity - 1u];
        link.param = base_phys;
        link.status = 0u;
        link.control = make_trb_type(kTrbLink) | kTrbToggleCycleBit | as<u32>(cycle);
        dma_wmb();
        enqueue_idx = 0u;
        cycle ^= 1u;
    }
    const usize idx = enqueue_idx;
    const u64 phys = base_phys + as<u64>(idx) * as<u64>(sizeof(XhciTrb));
    XhciTrb& t = trbs[idx];
    t.param = param;
    t.status = status;
    t.control = (control_no_cycle & ~kTrbCycleBit) | as<u32>(cycle);
    dma_wmb();
    ++enqueue_idx;
    return phys;
}

usize xhci_split_64k_chunks(u64 phys_addr,
                           usize total_bytes,
                           u32 max_chunk,
                           MutArrayRef<XhciDmaChunk> out) noexcept {
    if (total_bytes == 0u || max_chunk == 0u || out.empty()) {
        return 0u;
    }
    const u32 eff_max = (max_chunk > 65536u) ? 65536u : max_chunk;
    usize produced = 0u;
    usize rem = total_bytes;
    u64 cur = phys_addr;
    while (rem > 0u && produced < out.size()) {
        const u64 to_64k = 65536ULL - (cur & 0xFFFFULL);
        usize take = (rem < as<usize>(eff_max)) ? rem : as<usize>(eff_max);
        if (take > as<usize>(to_64k)) {
            take = as<usize>(to_64k);
        }
        out[produced++] = XhciDmaChunk{cur, as<u32>(take)};
        cur += as<u64>(take);
        rem -= take;
    }
    return produced;
}

u8 xhci_compute_endpoint_interval(UsbSpeed speed,
                                  UsbEndpointType ep_type,
                                  u8 desc_binterval) noexcept {
    if (ep_type == UsbEndpointType::Bulk || ep_type == UsbEndpointType::Control) {
        return 0u;
    }
    if (speed == UsbSpeed::High || speed == UsbSpeed::Super || speed == UsbSpeed::SuperPlus) {
        if (desc_binterval == 0u) return 0u;
        const u8 v = as<u8>(desc_binterval - 1u);
        return (v > 15u) ? 15u : v;
    }
    // Full-Speed / Low-Speed: bInterval is in 1 ms frames.
    if (ep_type == UsbEndpointType::Isochronous) {
        if (desc_binterval == 0u) return 3u;
        const u8 raw = as<u8>(desc_binterval - 1u + 3u);
        return (raw > 18u) ? 15u : raw;
    }
    // LS/FS Interrupt: largest power of 2 <= bInterval, expressed in 125 us microframes.
    const u32 ms = (desc_binterval == 0u) ? 1u : as<u32>(desc_binterval);
    const u32 val = as<u32>(log2_floor_u32(ms)) + 3u;
    return as<u8>((val > 10u) ? 10u : val);
}

void xhci_compute_isoch_tbc_tlbpc(UsbSpeed speed,
                                  u16 max_packet_size,
                                  u8 max_burst,
                                  u32 byte_len,
                                  u8& out_tbc,
                                  u8& out_tlbpc) noexcept {
    const u32 mps = (max_packet_size > 0u) ? as<u32>(max_packet_size) : 1u;
    const u32 total_pkts = (byte_len == 0u) ? 1u : ((byte_len + mps - 1u) / mps);
    if (speed == UsbSpeed::Super || speed == UsbSpeed::SuperPlus) {
        const u32 burst_pkts = as<u32>(max_burst) + 1u;
        const u32 bursts = (total_pkts + burst_pkts - 1u) / burst_pkts;
        const u32 tbc_raw = (bursts > 0u) ? (bursts - 1u) : 0u;
        out_tbc = as<u8>((tbc_raw > 3u) ? 3u : tbc_raw);
        const u32 rem = total_pkts % burst_pkts;
        const u32 last_pkts = (rem == 0u) ? burst_pkts : rem;
        const u32 clamped = (last_pkts > 16u) ? 16u : last_pkts;
        out_tlbpc = as<u8>((clamped - 1u) & 0x0Fu);
    } else {
        out_tbc = 0u;
        const u32 clamped = (total_pkts > 16u) ? 16u : total_pkts;
        out_tlbpc = as<u8>((clamped - 1u) & 0x0Fu);
    }
}

#if defined(KEEL_FREESTANDING)

namespace {

// Operational register offsets (relative to m_op_off).
constexpr usize kOpUsbCmd = 0x00u;
constexpr usize kOpUsbSts = 0x04u;
constexpr usize kOpPageSize = 0x08u;
constexpr usize kOpCrcr = 0x18u;
constexpr usize kOpDcbaap = 0x30u;
constexpr usize kOpConfig = 0x38u;
constexpr usize kOpPortBase = 0x400u;

constexpr u32 kCmdRunStop = 1u << 0;
constexpr u32 kCmdHcReset = 1u << 1;
constexpr u32 kCmdIntEnable = 1u << 2;

constexpr u32 kStsHch = 1u << 0;
constexpr u32 kStsEint = 1u << 3;
constexpr u32 kStsCnr = 1u << 11;

// PORTSC bits.
constexpr u32 kPortScCcs = 1u << 0;
constexpr u32 kPortScPed = 1u << 1; // RW1C!
constexpr u32 kPortScPr = 1u << 4;
constexpr u32 kPortScPp = 1u << 9;
constexpr u32 kPortScWrc = 1u << 19;
constexpr u32 kPortScCsc = 1u << 17;
constexpr u32 kPortScPec = 1u << 18;
constexpr u32 kPortScOcc = 1u << 20;
constexpr u32 kPortScPrc = 1u << 21;
constexpr u32 kPortScPlc = 1u << 22;
constexpr u32 kPortScCec = 1u << 23;
constexpr u32 kPortScWpr = 1u << 31;
constexpr u32 kPortScRw1cMask =
    kPortScPed | kPortScCsc | kPortScPec | kPortScWrc | kPortScOcc | kPortScPrc | kPortScPlc | kPortScCec;

// Interrupter 0 register offsets (relative to m_rt_off).
constexpr usize kRtMfIndex = 0x00u;
constexpr usize kRtIr0Iman = 0x20u;
constexpr usize kRtIr0Imod = 0x24u;
constexpr usize kRtIr0Erstsz = 0x28u;
constexpr usize kRtIr0Erstba = 0x30u;
constexpr usize kRtIr0Erdp = 0x38u;

[[nodiscard]] u8 xhci_ep_type_field(UsbEndpointType type, bool is_in) noexcept {
    switch (type) {
    case UsbEndpointType::Isochronous:
        return is_in ? 5u : 1u;
    case UsbEndpointType::Bulk:
        return is_in ? 6u : 2u;
    case UsbEndpointType::Interrupt:
        return is_in ? 7u : 3u;
    case UsbEndpointType::Control:
        return 4u;
    }
    return 0u;
}

[[nodiscard]] u32 ep_avg_trb_len(UsbEndpointType type, u16 mps) noexcept {
    switch (type) {
    case UsbEndpointType::Control:
        return 8u;
    case UsbEndpointType::Bulk:
        return 3072u;
    case UsbEndpointType::Isochronous:
        return as<u32>(mps);
    case UsbEndpointType::Interrupt:
        return as<u32>(mps);
    }
    return 8u;
}

} // namespace

void XhciController::EpState::ensure_fifo() noexcept {
    if (ev_fifo.size() < kEventQueueCap) {
        ev_fifo.resize(kEventQueueCap);
    }
}

void XhciController::EpState::push_event(const CompletionEntry& e) noexcept {
    const usize cap = ev_fifo.size();
    if (cap == 0u) return;
    if (ev_count >= cap) {
        ev_head = (ev_head + 1u) % cap;
        --ev_count;
    }
    ev_fifo[ev_tail] = e;
    ev_tail = (ev_tail + 1u) % cap;
    ++ev_count;
}

bool XhciController::EpState::pop_event(CompletionEntry& out) noexcept {
    const usize cap = ev_fifo.size();
    if (ev_count == 0u || cap == 0u) return false;
    out = ev_fifo[ev_head];
    ev_head = (ev_head + 1u) % cap;
    --ev_count;
    return true;
}

void XhciController::EpState::clear_events() noexcept {
    ev_head = 0u;
    ev_tail = 0u;
    ev_count = 0u;
}

void XhciController::EpState::release_fifo() noexcept {
    clear_events();
    ev_fifo.clear();
    ev_fifo.shrink_to_fit();
}

XhciController::~XhciController() noexcept {
    shutdown();
}

u32 XhciController::cap_read32(usize off) const noexcept {
    return *reinterpret_cast<const volatile u32*>(m_bar0 + off);
}

u32 XhciController::op_read32(usize off) const noexcept {
    return *reinterpret_cast<const volatile u32*>(m_bar0 + m_op_off + off);
}

void XhciController::op_write32(usize off, u32 val) const noexcept {
    *reinterpret_cast<volatile u32*>(m_bar0 + m_op_off + off) = val;
}

void XhciController::op_write64(usize off, u64 val) const noexcept {
    op_write32(off, as<u32>(val & 0xFFFFFFFFULL));
    op_write32(off + 4u, as<u32>(val >> 32));
}

u32 XhciController::rt_read32(usize off) const noexcept {
    return *reinterpret_cast<const volatile u32*>(m_bar0 + m_rt_off + off);
}

void XhciController::rt_write32(usize off, u32 val) const noexcept {
    *reinterpret_cast<volatile u32*>(m_bar0 + m_rt_off + off) = val;
}

void XhciController::rt_write64(usize off, u64 val) const noexcept {
    rt_write32(off, as<u32>(val & 0xFFFFFFFFULL));
    rt_write32(off + 4u, as<u32>(val >> 32));
}

void XhciController::ring_doorbell(u8 slot_id, u8 target_dci) const noexcept {
    dma_wmb();
    *reinterpret_cast<volatile u32*>(m_bar0 + m_db_off + as<usize>(slot_id) * 4u) = as<u32>(target_dci);
}

usize XhciController::port_reg_off(u8 port_1based) const noexcept {
    return kOpPortBase + as<usize>(port_1based - 1u) * 0x10u;
}

StringRef XhciController::controller_profile_name() const noexcept {
    return m_profile ? m_profile->name : StringRef("generic-xhci");
}

bool XhciController::use_explicit_isoch_frame_id() const noexcept {
    return m_profile != nullptr && m_profile->use_explicit_isoch_frame_id;
}

bool XhciController::is_virtualized() const noexcept {
    return m_profile != nullptr && m_profile->is_virtualized;
}

void XhciController::msi_isr_thunk(u32 /*irq_num*/, void* ctx) noexcept {
    auto* self = static_cast<XhciController*>(ctx);
    if (!self) return;
    keel::discard(self->ack_pending_irq());
    self->m_irq_count.fetch_add(1u, MemoryOrder::Relaxed);
    self->m_irq_seq.fetch_add(1u, MemoryOrder::Release);
    self->m_irq_wq.wake_all();
}

Error XhciController::enable_irq(PcieBus& pci,
                                 const PcieDeviceInfo& dev,
                                 u32 target_cpu) noexcept {
    disable_irq();
    pci.enable_bus_master_mmio(dev.bdf);
    PcieMsiHandle handle{};
    const Error merr = pci.enable_msi_or_msix(dev, &XhciController::msi_isr_thunk, this, target_cpu, handle);
    if (merr.is_err()) {
        return merr;
    }
    m_irq_pci = &pci;
    m_msi_handle = handle;
    m_irq_target_cpu = target_cpu;
    m_irq_count.store(0u, MemoryOrder::Release);
    m_ehb_dirty.store(true, MemoryOrder::Release);

    if (m_initialized) {
        IrqSpinLockGuard guard(m_lock);
        if (m_bar0) {
            rt_write32(kRtIr0Imod, 400u); // 100 us moderation for sub-microframe RT audio
        }
        poll_events_locked();
        keel::discard(ack_pending_irq());
    }
    return Error::ok();
}

void XhciController::disable_irq() noexcept {
    if (m_msi_handle.active && m_irq_pci) {
        m_irq_pci->disable_msi_or_msix(m_msi_handle);
    }
    m_irq_pci = nullptr;
    m_msi_handle = PcieMsiHandle{};
    m_irq_target_cpu = 0u;
    wake_event_waiters();
}

void XhciController::wake_event_waiters() noexcept {
    m_irq_seq.fetch_add(1u, MemoryOrder::Release);
    m_irq_wq.wake_all();
}

void XhciController::flush_foreign_wakeup() noexcept {
    if (m_msi_handle.active && m_foreign_wake_pending.exchange(false, MemoryOrder::AcqRel)) {
        wake_event_waiters();
    }
}

void XhciController::wait_for_event(u32& io_seen_seq, u64 timeout_ns) noexcept {
    if (m_msi_handle.active && sched_is_active()) {
        const u32 cur = m_irq_seq.load(MemoryOrder::Acquire);
        if (cur != io_seen_seq) {
            io_seen_seq = cur;
            return;
        }
        keel::discard(m_irq_wq.wait_if_equal(m_irq_seq, io_seen_seq, monotonic_ns() + timeout_ns));
        io_seen_seq = m_irq_seq.load(MemoryOrder::Acquire);
        return;
    }
    if (sched_is_active()) {
        sched_sleep_ns(timeout_ns);
    } else {
        sleep_us(timeout_ns / 1000ULL);
    }
}

bool XhciController::has_port_change_pending() const noexcept {
    auto* self = const_cast<XhciController*>(this);
    bool drained = false;
    bool pending = false;
    {
        IrqSpinLockGuard guard(self->m_lock);
        if (!m_initialized) return false;
        if (!m_port_change_seen && m_port_change_mask == 0u && m_evt_ring_dma.is_valid()) {
            dma_rmb();
            const auto* evt = reinterpret_cast<const volatile XhciTrb*>(m_evt_ring_dma.virt());
            if ((evt[m_evt_deq_idx].control & kTrbCycleBit) == as<u32>(m_evt_ccs)) {
                self->poll_events_locked();
                drained = true;
            }
        }
        pending = m_port_change_seen || (m_port_change_mask != 0u);
    }
    if (drained) {
        self->flush_foreign_wakeup();
    }
    return pending;
}

bool XhciController::query_and_ack_port_change(u8 port_1based, bool& out_connected) noexcept {
    out_connected = false;
    bool changed = false;
    {
        IrqSpinLockGuard guard(m_lock);
        if (!m_initialized || port_1based == 0u || port_1based > m_max_ports) {
            return false;
        }
        poll_events_locked();
        const usize off = port_reg_off(port_1based);
        const u32 portsc = op_read32(off);
        out_connected = (portsc & kPortScCcs) != 0u;
        const u64 bit = (port_1based < 64u) ? (u64{1} << port_1based) : 0u;
        changed = ((m_port_change_mask & bit) != 0u) || ((portsc & kPortScCsc) != 0u);
        m_port_change_mask &= ~bit;
        if (m_port_change_mask == 0u) {
            m_port_change_seen = false;
        }
        if ((portsc & kPortScCsc) != 0u) {
            // Acknowledge CSC only without writing 1 to PED (RW1C) or other change bits.
            op_write32(off, (portsc & ~kPortScRw1cMask) | kPortScCsc);
        }
    }
    flush_foreign_wakeup();
    return changed;
}

void XhciController::flag_port_change(u8 port_1based) noexcept {
    if (port_1based == 0u || port_1based >= 64u) return;
    {
        IrqSpinLockGuard guard(m_lock);
        m_port_change_seen = true;
        m_port_change_mask |= (u64{1} << port_1based);
    }
    wake_event_waiters();
}

u16 XhciController::current_frame_index() const noexcept {
    if (!m_initialized) return 0u;
    return as<u16>(rt_read32(kRtMfIndex) & 0x3FFFu);
}

bool XhciController::is_usb3_port(u8 port_1based) const noexcept {
    if (port_1based == 0u || port_1based > m_max_ports || port_1based >= m_port_major_rev.size()) {
        return false;
    }
    return m_port_major_rev[port_1based] >= 3u;
}

bool XhciController::is_port_connected(u8 port_1based) const noexcept {
    if (!m_initialized || port_1based == 0u || port_1based > m_max_ports) {
        return false;
    }
    return (op_read32(port_reg_off(port_1based)) & kPortScCcs) != 0u;
}

void XhciController::handle_bios_handoff_and_protocols() noexcept {
    m_port_major_rev.fill(2u);
    usize off = as<usize>((m_hccparams1 >> 16) & 0xFFFFu) << 2;
    for (u32 iter = 0u; off != 0u && off + 16u <= m_bar0_map_len && iter < 64u; ++iter) {
        const u32 dw0 = cap_read32(off);
        const u8 cap_id = as<u8>(dw0 & 0xFFu);
        const u8 next = as<u8>((dw0 >> 8) & 0xFFu);

        if (cap_id == 1u) {
            // USB Legacy Support (USBLEGSUP): request OS ownership and wait for BIOS release.
            auto* legsup = reinterpret_cast<volatile u32*>(const_cast<u8*>(m_bar0) + off);
            *legsup = dw0 | (1u << 24); // OS Owned Semaphore
            for (u32 tries = 0u; tries < 200u; ++tries) {
                if ((*legsup & (1u << 16)) == 0u) break;
                sleep_us(500u);
            }
            // Preserve RO status bits [20:16], clear SMI enables, and RW1C status bits [31:29].
            auto* legctl = reinterpret_cast<volatile u32*>(const_cast<u8*>(m_bar0) + off + 4u);
            *legctl = (*legctl & 0x001F0000u) | 0xE0000000u;
        } else if (cap_id == 2u) {
            // Supported Protocol Capability.
            const u8 major_rev = as<u8>((dw0 >> 24) & 0xFFu);
            const u32 dw2 = cap_read32(off + 8u);
            const u8 port_off = as<u8>(dw2 & 0xFFu);
            const u8 port_cnt = as<u8>((dw2 >> 8) & 0xFFu);
            for (u32 i = 0u; i < as<u32>(port_cnt); ++i) {
                const usize p = as<usize>(port_off) + as<usize>(i);
                if (p >= 1u && p < m_port_major_rev.size()) {
                    m_port_major_rev[p] = major_rev;
                }
            }
        }

        if (next == 0u) break;
        off += as<usize>(next) << 2;
    }
}

Error XhciController::init_pci(PageBitmapAllocator& pages,
                               PcieBus& pci,
                               const PcieDeviceInfo& dev) noexcept {
    {
        IrqSpinLockGuard guard(m_lock);
        cleanup_hardware_locked();
    }
    if (dev.bars[0].phys_addr == 0u || !dev.bars[0].is_mmio || dev.bars[0].size < 0x1000u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    pci.enable_bus_master_mmio(dev.bdf);
    // Map up to 1 MiB (0x100000) so AMD Ryzen and USB4/Thunderbolt xHCI BAR0 registers above 64 KiB never fault.
    const usize map_len = (dev.bars[0].size < 0x100000ULL) ? as<usize>(dev.bars[0].size) : 0x100000u;
    auto bar_r = mmu_map_mmio(dev.bars[0].phys_addr, map_len);
    if (bar_r.is_err()) {
        return bar_r.error();
    }

    m_pages = &pages;
    m_profile = find_xhci_controller_profile(dev.vendor_id, dev.device_id);
    m_bar0 = static_cast<volatile u8*>(bar_r.value());
    m_bar0_map_len = map_len;

    const u32 cap_len_ver = cap_read32(0x00u);
    m_op_off = as<usize>(cap_len_ver & 0xFFu);
    const u32 hcsparams1 = cap_read32(0x04u);
    const u32 hcsparams2 = cap_read32(0x08u);
    m_hccparams1 = cap_read32(0x10u);
    m_db_off = as<usize>(cap_read32(0x14u) & ~0x3u);
    m_rt_off = as<usize>(cap_read32(0x18u) & ~0x1Fu);

    m_max_slots_hw = as<u8>(hcsparams1 & 0xFFu);
    m_max_ports = as<u8>((hcsparams1 >> 24) & 0xFFu);
    m_max_slots_en = (m_max_slots_hw < kMaxSlots) ? m_max_slots_hw : as<u8>(kMaxSlots);
    m_ctx_size = ((m_hccparams1 & (1u << 2)) != 0u) ? 64u : 32u;

    const bool op_ok = m_op_off < m_bar0_map_len &&
                       (0x400u + as<usize>(m_max_ports) * 0x10u) <= (m_bar0_map_len - m_op_off);
    const bool db_ok = m_db_off < m_bar0_map_len &&
                       ((as<usize>(m_max_slots_en) + 1u) * 4u) <= (m_bar0_map_len - m_db_off);
    const bool rt_ok = m_rt_off < m_bar0_map_len && 0x40u <= (m_bar0_map_len - m_rt_off);
    if (!op_ok || !db_ok || !rt_ok) {
        IrqSpinLockGuard guard(m_lock);
        cleanup_hardware_locked();
        return Error{ErrorCode::OutOfRange, 1};
    }

    const u32 sp_hi = (hcsparams2 >> 21) & 0x1Fu;
    const u32 sp_lo = (hcsparams2 >> 27) & 0x1Fu;
    m_scratchpad_count = (sp_hi << 5) | sp_lo;

    handle_bios_handoff_and_protocols();
    if (m_profile && m_profile->pre_reset) {
        m_profile->pre_reset(pci, dev, m_bar0, m_bar0_map_len, m_op_off, m_hccparams1);
    }

    // Halt controller.
    op_write32(kOpUsbCmd, op_read32(kOpUsbCmd) & ~kCmdRunStop);
    bool halted = false;
    for (u32 i = 0u; i < 1000u; ++i) {
        if ((op_read32(kOpUsbSts) & kStsHch) != 0u) {
            halted = true;
            break;
        }
        sleep_us(200u);
    }
    if (!halted) {
        IrqSpinLockGuard guard(m_lock);
        cleanup_hardware_locked();
        return Error{ErrorCode::TimedOut, 1};
    }

    // Host Controller Reset (HCRST) and wait for CNR == 0.
    op_write32(kOpUsbCmd, kCmdHcReset);
    bool reset_done = false;
    for (u32 i = 0u; i < 2000u; ++i) {
        const u32 cmd = op_read32(kOpUsbCmd);
        const u32 sts = op_read32(kOpUsbSts);
        if ((cmd & kCmdHcReset) == 0u && (sts & kStsCnr) == 0u) {
            reset_done = true;
            break;
        }
        sleep_us(500u);
    }
    if (!reset_done) {
        IrqSpinLockGuard guard(m_lock);
        cleanup_hardware_locked();
        return Error{ErrorCode::TimedOut, 2};
    }

    if (m_profile && m_profile->post_reset) {
        m_profile->post_reset(pci, dev, m_bar0, m_bar0_map_len, m_op_off, m_hccparams1);
    }

    // Verify 4 KiB page size support (bit 0).
    if ((op_read32(kOpPageSize) & 1u) == 0u) {
        shutdown();
        return Error{ErrorCode::NotSupported, 0};
    }

    // Allocate DCBAA, Scratchpad Buffer Array + pages, Command Ring, Event Ring 0, ERST.
    auto dcbaa_r = DmaBuffer::alloc(pages, 1u);
    auto cmd_r = DmaBuffer::alloc(pages, 1u);
    auto evt_r = DmaBuffer::alloc(pages, 1u);
    auto erst_r = DmaBuffer::alloc(pages, 1u);
    if (dcbaa_r.is_err() || cmd_r.is_err() || evt_r.is_err() || erst_r.is_err()) {
        shutdown();
        return Error{ErrorCode::OutOfRange, 0};
    }
    m_dcbaa_dma = keel::move(dcbaa_r.value());
    m_cmd_ring_dma = keel::move(cmd_r.value());
    m_evt_ring_dma = keel::move(evt_r.value());
    m_erst_dma = keel::move(erst_r.value());

    if (m_scratchpad_count > 0u) {
        const usize arr_bytes = as<usize>(m_scratchpad_count) * sizeof(u64);
        const usize arr_pages = align_up_page(arr_bytes) / kPageSize;
        auto arr_r = DmaBuffer::alloc(pages, arr_pages);
        if (arr_r.is_err()) {
            shutdown();
            return arr_r.error();
        }
        m_scratch_arr_dma = keel::move(arr_r.value());
        auto* sp_ptrs = reinterpret_cast<u64*>(m_scratch_arr_dma.virt());
        m_scratch_pages.clear();
        m_scratch_pages.reserve(as<usize>(m_scratchpad_count));
        for (u32 i = 0u; i < m_scratchpad_count; ++i) {
            auto sp_r = DmaBuffer::alloc(pages, 1u);
            if (sp_r.is_err()) {
                shutdown();
                return sp_r.error();
            }
            sp_ptrs[i] = sp_r.value().phys();
            m_scratch_pages.push_back(keel::move(sp_r.value()));
        }
        reinterpret_cast<u64*>(m_dcbaa_dma.virt())[0] = m_scratch_arr_dma.phys();
    }

    m_cmd_ring.init(reinterpret_cast<XhciTrb*>(m_cmd_ring_dma.virt()),
                    m_cmd_ring_dma.phys(),
                    kRingTrbs);

    m_evt_deq_idx = 0u;
    m_evt_ccs = 1u;
    m_ehb_dirty.store(true, MemoryOrder::Release);
    auto* erst = reinterpret_cast<XhciErstEntry*>(m_erst_dma.virt());
    erst[0].ring_segment_base = m_evt_ring_dma.phys();
    erst[0].ring_segment_size = as<u32>(kRingTrbs);
    erst[0].reserved = 0u;

    // Program operational and interrupter 0 registers.
    op_write32(kOpConfig, as<u32>(m_max_slots_en));
    op_write64(kOpDcbaap, m_dcbaa_dma.phys());
    op_write64(kOpCrcr, m_cmd_ring_dma.phys() | 1ULL); // RCS = 1

    rt_write32(kRtIr0Erstsz, 1u);
    rt_write64(kRtIr0Erdp, m_evt_ring_dma.phys());
    rt_write64(kRtIr0Erstba, m_erst_dma.phys());
    rt_write32(kRtIr0Imod, m_msi_handle.active ? 400u : 4000u); // 100 us under MSI/MSI-X, 1 ms polling
    rt_write32(kRtIr0Iman, 2u);    // IE = 1

    dma_mb();
    op_write32(kOpUsbCmd, kCmdRunStop | kCmdIntEnable);

    bool running = false;
    for (u32 i = 0u; i < 1000u; ++i) {
        if ((op_read32(kOpUsbSts) & kStsHch) == 0u) {
            running = true;
            break;
        }
        sleep_us(200u);
    }
    if (!running) {
        shutdown();
        return Error{ErrorCode::TimedOut, 3};
    }

    m_slots.clear();
    m_slots.resize(kMaxSlots + 1u);

    m_initialized = true;
    return Error::ok();
}

void XhciController::cleanup_slot_locked(u8 slot_id) noexcept {
    if (slot_id == 0u || slot_id > kMaxSlots || slot_id >= m_slots.size()) return;
    SlotState& s = m_slots[slot_id];
    for (usize d = 0u; d < kMaxEndpointsPerSlot; ++d) {
        s.eps[d].ring_dma.reset();
        s.eps[d].configured = false;
        s.eps[d].release_fifo();
    }
    s.dev_ctx_dma.reset();
    s.in_ctx_dma.reset();
    s.bounce_dma.reset();
    s.bulk_dma.reset();
    if (m_dcbaa_dma.is_valid()) {
        reinterpret_cast<u64*>(m_dcbaa_dma.virt())[slot_id] = 0u;
    }
    s.active = false;
    s.root_port = 0u;
    s.tt_hub_slot = 0u;
    s.tt_port = 0u;
    s.route_string = 0u;
    s.speed = UsbSpeed::Unknown;
}

void XhciController::cleanup_hardware_locked() noexcept {
    if (m_bar0) {
        op_write32(kOpUsbCmd, op_read32(kOpUsbCmd) & ~(kCmdRunStop | kCmdIntEnable));
        for (u32 i = 0u; i < 200u; ++i) {
            if ((op_read32(kOpUsbSts) & kStsHch) != 0u) break;
            sleep_us(100u);
        }
    }
    for (u8 s = 1u; s <= kMaxSlots; ++s) {
        cleanup_slot_locked(s);
    }
    m_slots.clear();
    m_slots.shrink_to_fit();
    m_cmd_ring_dma.reset();
    m_evt_ring_dma.reset();
    m_erst_dma.reset();
    for (usize i = 0u; i < m_scratch_pages.size(); ++i) {
        m_scratch_pages[i].reset();
    }
    m_scratch_pages.clear();
    m_scratch_pages.shrink_to_fit();
    m_scratch_arr_dma.reset();
    m_dcbaa_dma.reset();
    m_cmd_ring = XhciRingState{};
    if (m_bar0 && m_bar0_map_len > 0u) {
        mmu_unmap_mmio(const_cast<u8*>(m_bar0), m_bar0_map_len);
    }
    m_bar0 = nullptr;
    m_bar0_map_len = 0u;
    m_pages = nullptr;
    m_profile = nullptr;
    m_initialized = false;
    m_port_change_seen = false;
    m_port_change_mask = 0u;
    m_scratchpad_count = 0u;
}

void XhciController::shutdown() noexcept {
    disable_irq();
    IrqSpinLockGuard guard(m_lock);
    cleanup_hardware_locked();
}

void XhciController::poll_events_locked(u8 caller_slot, u8 caller_dci) noexcept {
    if (!m_evt_ring_dma.is_valid()) return;
    // Consume m_ehb_dirty BEFORE scanning evt[] so any concurrent MSI arriving
    // during or after the loop preserves dirty=true for the next poll.
    const bool ehb_was_dirty = m_msi_handle.active
        ? m_ehb_dirty.exchange(false, MemoryOrder::AcqRel)
        : false;
    auto* evt = reinterpret_cast<volatile XhciTrb*>(m_evt_ring_dma.virt());
    bool progressed = false;

    for (u32 budget = 0u; budget < 512u; ++budget) {
        dma_rmb();
        const u32 ctrl = evt[m_evt_deq_idx].control;
        if ((ctrl & kTrbCycleBit) != as<u32>(m_evt_ccs)) {
            break;
        }
        const u64 param = evt[m_evt_deq_idx].param;
        const u32 status = evt[m_evt_deq_idx].status;
        const u8 type = as<u8>((ctrl >> 10) & 0x3Fu);
        const u8 cc = as<u8>((status >> 24) & 0xFFu);

        if (type == kTrbEventCmdComplete) {
            if (m_cmd_expected_phys == 0u || param == m_cmd_expected_phys) {
                m_cmd_cc = cc;
                m_cmd_slot_id = as<u8>((ctrl >> 24) & 0xFFu);
                m_cmd_done = true;
            }
        } else if (type == kTrbEventTransfer) {
            const u8 slot_id = as<u8>((ctrl >> 24) & 0xFFu);
            const u8 dci = as<u8>((ctrl >> 16) & 0x1Fu);
            if (slot_id >= 1u && slot_id <= kMaxSlots && slot_id < m_slots.size() &&
                dci < kMaxEndpointsPerSlot) {
                m_slots[slot_id].eps[dci].push_event(CompletionEntry{
                    param,
                    status & 0x00FFFFFFu,
                    cc,
                });
                if (caller_slot == 0u || slot_id != caller_slot || dci != caller_dci) {
                    m_foreign_wake_pending.store(true, MemoryOrder::Release);
                }
            }
        } else if (type == kTrbEventPortStatus) {
            m_port_change_seen = true;
            const u8 port_id = as<u8>((param >> 24) & 0xFFu);
            if (port_id >= 1u && port_id < 64u) {
                m_port_change_mask |= (u64{1} << port_id);
            }
            if (caller_slot != 0u) {
                m_foreign_wake_pending.store(true, MemoryOrder::Release);
            }
        }

        ++m_evt_deq_idx;
        if (m_evt_deq_idx >= kRingTrbs) {
            m_evt_deq_idx = 0u;
            m_evt_ccs ^= 1u;
        }
        progressed = true;
    }

    const bool need_ehb_clear = m_msi_handle.active
        ? ehb_was_dirty
        : ((rt_read32(kRtIr0Erdp) & (1u << 3)) != 0u);
    if (progressed || need_ehb_clear) {
        // xHCI 1.2 §4.17.2 Figure 4-22: clear EINT and IMAN.IP BEFORE clearing ERDP.EHB
        // so any Event TRB posted concurrently immediately re-asserts IMAN.IP.
        op_write32(kOpUsbSts, kStsEint);
        rt_write32(kRtIr0Iman, (rt_read32(kRtIr0Iman) & ~1u) | 0x3u);
        const u64 deq_phys = m_evt_ring_dma.phys() +
                             as<u64>(m_evt_deq_idx) * as<u64>(sizeof(XhciTrb));
        rt_write64(kRtIr0Erdp, deq_phys | (1ULL << 3)); // Clear EHB last
    }
}

void XhciController::poll_events() noexcept {
    {
        IrqSpinLockGuard guard(m_lock);
        if (!m_initialized) return;
        poll_events_locked();
    }
    flush_foreign_wakeup();
}

bool XhciController::ack_pending_irq() noexcept {
    if (!m_bar0) return false;
    const u32 sts = op_read32(kOpUsbSts);
    const u32 iman = rt_read32(kRtIr0Iman);
    const bool pending = ((sts & kStsEint) != 0u) || ((iman & 1u) != 0u);
    if (pending) {
        m_ehb_dirty.store(true, MemoryOrder::Release);
    }
    if ((sts & kStsEint) != 0u) {
        op_write32(kOpUsbSts, kStsEint);
    }
    if ((iman & 1u) != 0u) {
        rt_write32(kRtIr0Iman, (iman & ~1u) | 0x3u); // RW1C IP while keeping IE=1
    }
    return pending;
}

Result<u64> XhciController::submit_noop_command() noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (!m_initialized) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    m_cmd_done = false;
    m_cmd_cc = 0u;
    m_cmd_slot_id = 0u;
    const u64 trb_phys = m_cmd_ring.enqueue(0u, 0u, as<u32>(kTrbCmdNoop) << 10);
    m_cmd_expected_phys = trb_phys;
    ring_doorbell(0u, 0u);
    return trb_phys;
}

Error XhciController::send_command_locked(u64 param,
                                          u32 status,
                                          u32 control_no_cycle,
                                          u32 timeout_ms,
                                          u8& out_slot_id,
                                          u8& out_cc) noexcept {
    m_cmd_done = false;
    m_cmd_cc = 0u;
    m_cmd_slot_id = 0u;
    m_cmd_expected_phys = m_cmd_ring.enqueue(param, status, control_no_cycle);
    ring_doorbell(0u, 0u);

    const u64 start_ns = monotonic_ns();
    const u64 limit_ns = as<u64>(timeout_ms) * 1000000ULL;
    while (!m_cmd_done) {
        poll_events_locked();
        if (m_cmd_done) break;
        if (monotonic_ns() - start_ns >= limit_ns) {
            return Error{ErrorCode::TimedOut, 0};
        }
        cpu_relax();
    }
    out_slot_id = m_cmd_slot_id;
    out_cc = m_cmd_cc;
    if (m_cmd_cc != kXhciCcSuccess) {
        return Error{ErrorCode::IoError, as<i32>(m_cmd_cc)};
    }
    return Error::ok();
}

Error XhciController::wait_ep_completion_locked(u8 slot_id,
                                                u8 dci,
                                                u32 timeout_ms,
                                                CompletionEntry& out) noexcept {
    EpState& ep = m_slots[slot_id].eps[dci];
    const u64 start_ns = monotonic_ns();
    const u64 limit_ns = as<u64>(timeout_ms) * 1000000ULL;
    for (;;) {
        poll_events_locked(slot_id, dci);
        if (ep.pop_event(out)) {
            return Error::ok();
        }
        if (monotonic_ns() - start_ns >= limit_ns) {
            return Error{ErrorCode::TimedOut, 0};
        }
        cpu_relax();
    }
}

Error XhciController::reset_and_enable_root_port(u8 port_1based, UsbSpeed& out_speed) noexcept {
    out_speed = UsbSpeed::Unknown;
    if (!m_initialized || port_1based == 0u || port_1based > m_max_ports) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize p_off = port_reg_off(port_1based);
    u32 sc = op_read32(p_off);
    if ((sc & kPortScCcs) == 0u) {
        return Error{ErrorCode::NotFound, 0};
    }

    // Ensure Port Power is on.
    if ((sc & kPortScPp) == 0u) {
        op_write32(p_off, (sc & ~kPortScRw1cMask) | kPortScPp);
        sleep_us(20000u);
        sc = op_read32(p_off);
    }

    // Clear stale RW1C status bits first (preserving PED).
    op_write32(p_off, (sc & ~kPortScRw1cMask) | kPortScCsc | kPortScPrc | kPortScWrc);

    const bool usb3 = is_usb3_port(port_1based);
    if (!(usb3 && (sc & kPortScPed) != 0u)) {
        const u32 reset_bit = usb3 ? kPortScWpr : kPortScPr;
        sc = op_read32(p_off);
        op_write32(p_off, (sc & ~kPortScRw1cMask) | reset_bit);

        bool enabled = false;
        for (u32 i = 0u; i < 400u; ++i) {
            sc = op_read32(p_off);
            if ((sc & kPortScPed) != 0u && (sc & (kPortScPr | kPortScWpr)) == 0u) {
                enabled = true;
                break;
            }
            sleep_us(500u);
        }
        if (!enabled) {
            return Error{ErrorCode::TimedOut, 0};
        }
        // Clear PRC/WRC after reset without clearing PED.
        op_write32(p_off, (sc & ~kPortScRw1cMask) | kPortScPrc | kPortScWrc | kPortScCsc);
        sleep_us(10000u);
    }

    sc = op_read32(p_off);
    const u8 psiv = as<u8>((sc >> 10) & 0x0Fu);
    switch (psiv) {
    case 1u: out_speed = UsbSpeed::Full; break;
    case 2u: out_speed = UsbSpeed::Low; break;
    case 3u: out_speed = UsbSpeed::High; break;
    case 4u: out_speed = UsbSpeed::Super; break;
    case 5u: out_speed = UsbSpeed::SuperPlus; break;
    default: out_speed = UsbSpeed::Unknown; break;
    }
    return (out_speed != UsbSpeed::Unknown) ? Error::ok() : Error{ErrorCode::IoError, as<i32>(psiv)};
}

Result<u8> XhciController::open_device(u8 root_port,
                                       u32 route_string,
                                       UsbSpeed speed,
                                       u8 tt_hub_slot,
                                       u8 tt_port,
                                       u16 initial_ep0_mps) noexcept {
    if (!m_initialized || !m_pages) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(m_lock);

    u8 slot_id = 0u;
    u8 cc = 0u;
    const Error en_err = send_command_locked(0u, 0u, make_trb_type(kTrbCmdEnableSlot), 1000u, slot_id, cc);
    if (en_err.is_err()) {
        return en_err;
    }
    if (slot_id == 0u || slot_id > kMaxSlots) {
        return Error{ErrorCode::OutOfRange, as<i32>(slot_id)};
    }

    SlotState& s = m_slots[slot_id];
    cleanup_slot_locked(slot_id);

    auto dev_r = DmaBuffer::alloc(*m_pages, 1u);
    auto in_r = DmaBuffer::alloc(*m_pages, 1u);
    auto ep0_r = DmaBuffer::alloc(*m_pages, 1u);
    auto bnc_r = DmaBuffer::alloc(*m_pages, 1u);
    auto blk_r = DmaBuffer::alloc(*m_pages, 4u); // 16 KiB bulk bounce
    if (dev_r.is_err() || in_r.is_err() || ep0_r.is_err() || bnc_r.is_err() || blk_r.is_err()) {
        keel::discard(send_command_locked(0u, 0u,
                                          make_trb_type(kTrbCmdDisableSlot) | (as<u32>(slot_id) << 24),
                                          500u, slot_id, cc));
        return Error{ErrorCode::OutOfRange, 0};
    }

    s.dev_ctx_dma = keel::move(dev_r.value());
    s.in_ctx_dma = keel::move(in_r.value());
    s.bounce_dma = keel::move(bnc_r.value());
    s.bulk_dma = keel::move(blk_r.value());
    s.eps[1].ring_dma = keel::move(ep0_r.value());
    s.eps[1].ring.init(reinterpret_cast<XhciTrb*>(s.eps[1].ring_dma.virt()),
                       s.eps[1].ring_dma.phys(),
                       kRingTrbs);
    s.eps[1].ensure_fifo();
    s.eps[1].type = UsbEndpointType::Control;
    s.eps[1].max_packet_size = initial_ep0_mps;
    s.eps[1].configured = true;
    s.active = true;
    s.root_port = root_port;
    s.tt_hub_slot = tt_hub_slot;
    s.tt_port = tt_port;
    s.route_string = route_string & 0x000FFFFFu;
    s.speed = speed;

    reinterpret_cast<u64*>(m_dcbaa_dma.virt())[slot_id] = s.dev_ctx_dma.phys();

    // Populate Input Control Context (Add Slot=bit0, Add EP0=bit1).
    u8* in_base = s.in_ctx_dma.virt();
    mem_zero(in_base, kPageSize);
    u32* icc = xhci_input_ctx_ptr(in_base, m_ctx_size, 0u);
    icc[1] = (1u << 0) | (1u << 1);

    // Slot Context (index 1).
    u32* sc = xhci_input_ctx_ptr(in_base, m_ctx_size, 1u);
    sc[0] = (s.route_string & 0x000FFFFFu) |
            (as<u32>(speed) << 20) |
            (1u << 27); // Context Entries = 1 (EP0)
    sc[1] = as<u32>(root_port) << 16;
    if ((speed == UsbSpeed::Full || speed == UsbSpeed::Low) && tt_hub_slot != 0u) {
        sc[2] = as<u32>(tt_hub_slot) | (as<u32>(tt_port) << 8);
    }

    // EP0 Context (index 2 = dci 1 + 1).
    u32* ep0 = xhci_input_ctx_ptr(in_base, m_ctx_size, 2u);
    ep0[1] = (3u << 1) |                      // CErr = 3
             (4u << 3) |                      // EP Type = Control Bidir
             (as<u32>(initial_ep0_mps) << 16);
    const u64 deq = s.eps[1].ring_dma.phys() | 1ULL; // DCS = 1
    ep0[2] = as<u32>(deq & 0xFFFFFFFFULL);
    ep0[3] = as<u32>(deq >> 32);
    ep0[4] = 8u; // Average TRB Length = 8

    dma_wmb();
    u8 out_slot = 0u;
    const Error addr_err = send_command_locked(
        s.in_ctx_dma.phys(),
        0u,
        make_trb_type(kTrbCmdAddressDevice) | (as<u32>(slot_id) << 24),
        1000u,
        out_slot,
        cc
    );
    if (addr_err.is_err()) {
        u8 dslot = 0u;
        u8 dcc = 0u;
        keel::discard(send_command_locked(0u, 0u,
                                          make_trb_type(kTrbCmdDisableSlot) | (as<u32>(slot_id) << 24),
                                          500u, dslot, dcc));
        cleanup_slot_locked(slot_id);
        return addr_err;
    }
    return slot_id;
}

Error XhciController::update_ep0_max_packet_size(u8 slot_id, u16 mps) noexcept {
    if (!m_initialized || slot_id == 0u || slot_id > kMaxSlots || !m_slots[slot_id].active) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(m_lock);
    SlotState& s = m_slots[slot_id];
    u8* in_base = s.in_ctx_dma.virt();
    mem_zero(in_base, kPageSize);
    xhci_input_ctx_ptr(in_base, m_ctx_size, 0u)[1] = (1u << 1); // Evaluate EP0
    u32* ep0 = xhci_input_ctx_ptr(in_base, m_ctx_size, 2u);
    ep0[1] = (3u << 1) | (4u << 3) | (as<u32>(mps) << 16);
    dma_wmb();
    u8 out_slot = 0u;
    u8 cc = 0u;
    const Error err = send_command_locked(
        s.in_ctx_dma.phys(),
        0u,
        make_trb_type(kTrbCmdEvaluateContext) | (as<u32>(slot_id) << 24),
        1000u,
        out_slot,
        cc
    );
    if (err.is_ok()) {
        s.eps[1].max_packet_size = mps;
    }
    return err;
}

Error XhciController::configure_as_hub(u8 slot_id, u8 num_ports, u8 tt_think_time) noexcept {
    if (!m_initialized || slot_id == 0u || slot_id > kMaxSlots || !m_slots[slot_id].active) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(m_lock);
    SlotState& s = m_slots[slot_id];
    u8* in_base = s.in_ctx_dma.virt();
    mem_zero(in_base, kPageSize);
    xhci_input_ctx_ptr(in_base, m_ctx_size, 0u)[1] = (1u << 0); // Slot Context
    u32* out_sc = xhci_dev_ctx_ptr(s.dev_ctx_dma.virt(), m_ctx_size, 0u);
    u32* in_sc = xhci_input_ctx_ptr(in_base, m_ctx_size, 1u);
    mem_copy(in_sc, out_sc, 8u * sizeof(u32));
    in_sc[0] |= (1u << 26); // Hub = 1
    in_sc[1] = (in_sc[1] & ~0xFF000000u) | (as<u32>(num_ports) << 24);
    if (s.speed == UsbSpeed::High) {
        in_sc[2] = (in_sc[2] & ~(0x03u << 16)) | (as<u32>(tt_think_time & 0x03u) << 16);
    }
    dma_wmb();
    u8 out_slot = 0u;
    u8 cc = 0u;
    return send_command_locked(
        s.in_ctx_dma.phys(),
        0u,
        make_trb_type(kTrbCmdConfigureEndpoint) | (as<u32>(slot_id) << 24),
        1000u,
        out_slot,
        cc
    );
}

Error XhciController::stop_endpoint_locked(u8 slot_id, u8 dci) noexcept {
    if (slot_id == 0u || slot_id > kMaxSlots || slot_id >= m_slots.size() ||
        dci < 1u || dci >= kMaxEndpointsPerSlot) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    SlotState& s = m_slots[slot_id];
    if (!s.active || !s.eps[dci].configured || !s.dev_ctx_dma.is_valid()) {
        return Error::ok();
    }
    dma_rmb();
    const u32 ep_state = xhci_dev_ctx_ptr(s.dev_ctx_dma.virt(), m_ctx_size, dci)[0] & 0x7u;
    if (ep_state == 1u) { // Running
        u8 out_slot = 0u;
        u8 cc = 0u;
        const Error err = send_command_locked(
            0u,
            0u,
            make_trb_type(kTrbCmdStopEndpoint) | (as<u32>(slot_id) << 24) | (as<u32>(dci) << 16),
            500u,
            out_slot,
            cc
        );
        if (err.is_err() && cc != kXhciCcContextStateError) {
            return err;
        }
    }
    poll_events_locked();
    s.eps[dci].clear_events();
    return Error::ok();
}

Error XhciController::stop_endpoint(u8 slot_id, u8 ep_addr) noexcept {
    if (!m_initialized || slot_id == 0u || slot_id > kMaxSlots || slot_id >= m_slots.size()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u8 dci = usb_ep_dci(ep_addr);
    if (dci < 1u || dci >= kMaxEndpointsPerSlot) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(m_lock);
    return stop_endpoint_locked(slot_id, dci);
}

void XhciController::recover_halted_ep0_locked(u8 slot_id) noexcept {
    if (slot_id == 0u || slot_id > kMaxSlots || slot_id >= m_slots.size()) return;
    SlotState& s = m_slots[slot_id];
    if (!s.active || !s.dev_ctx_dma.is_valid()) return;
    dma_rmb();
    const u32 ep_state = xhci_dev_ctx_ptr(s.dev_ctx_dma.virt(), m_ctx_size, 1u)[0] & 0x7u;
    if (ep_state == 2u) { // Halted
        u8 out_slot = 0u;
        u8 cc = 0u;
        keel::discard(send_command_locked(
            0u,
            0u,
            make_trb_type(kTrbCmdResetEndpoint) | (as<u32>(slot_id) << 24) | (1u << 16),
            500u,
            out_slot,
            cc
        ));
        EpState& ep0 = s.eps[1];
        ep0.clear_events();
        const u64 deq = ep0.ring.current_enqueue_phys() | as<u64>(ep0.ring.cycle);
        keel::discard(send_command_locked(
            deq,
            0u,
            make_trb_type(kTrbCmdSetTrDequeue) | (as<u32>(slot_id) << 24) | (1u << 16),
            500u,
            out_slot,
            cc
        ));
    }
}

Error XhciController::configure_endpoints(u8 slot_id, ArrayRef<XhciEndpointConfig> eps) noexcept {
    if (!m_initialized || !m_pages || slot_id == 0u || slot_id > kMaxSlots ||
        slot_id >= m_slots.size() || !m_slots[slot_id].active) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (eps.empty()) {
        return Error::ok();
    }
    IrqSpinLockGuard guard(m_lock);
    SlotState& s = m_slots[slot_id];

    // Stop any endpoint being reconfigured before reprogramming its transfer ring and Drop+Add flags.
    u32 drop_flags = 0u;
    for (usize i = 0u; i < eps.size(); ++i) {
        const u8 dci = usb_ep_dci(eps[i].addr);
        if (dci < 2u || dci >= kMaxEndpointsPerSlot) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
        if (s.eps[dci].configured) {
            keel::discard(stop_endpoint_locked(slot_id, dci));
            drop_flags |= (1u << dci);
        }
    }

    u8* in_base = s.in_ctx_dma.virt();
    mem_zero(in_base, kPageSize);
    u32* icc = xhci_input_ctx_ptr(in_base, m_ctx_size, 0u);
    u32* out_sc = xhci_dev_ctx_ptr(s.dev_ctx_dma.virt(), m_ctx_size, 0u);
    u32* in_sc = xhci_input_ctx_ptr(in_base, m_ctx_size, 1u);
    mem_copy(in_sc, out_sc, 8u * sizeof(u32));

    u32 max_dci = 1u;
    for (u32 d = 2u; d < kMaxEndpointsPerSlot; ++d) {
        if (s.eps[d].configured && d > max_dci) {
            max_dci = d;
        }
    }
    u32 add_flags = (1u << 0);

    for (usize i = 0u; i < eps.size(); ++i) {
        const XhciEndpointConfig& ec = eps[i];
        const u8 dci = usb_ep_dci(ec.addr);
        EpState& ep = s.eps[dci];
        if (!ep.ring_dma.is_valid()) {
            auto r = DmaBuffer::alloc(*m_pages, 1u);
            if (r.is_err()) return r.error();
            ep.ring_dma = keel::move(r.value());
        }
        ep.ring.init(reinterpret_cast<XhciTrb*>(ep.ring_dma.virt()),
                     ep.ring_dma.phys(),
                     kRingTrbs);
        ep.ensure_fifo();
        ep.clear_events();
        ep.type = ec.type;
        ep.max_packet_size = ec.max_packet_size;

        const bool is_in = (ec.addr & 0x80u) != 0u;
        const u8 ep_type_val = xhci_ep_type_field(ec.type, is_in);
        const u8 interval = xhci_compute_endpoint_interval(s.speed, ec.type, ec.interval);
        const u32 cerr = (ec.type == UsbEndpointType::Isochronous) ? 0u : 3u;
        const u32 max_burst = (s.speed == UsbSpeed::Super || s.speed == UsbSpeed::SuperPlus)
                                  ? as<u32>(ec.max_burst)
                                  : as<u32>(ec.extra_tx_per_uframe & 0x03u);
        ep.max_burst = as<u8>(max_burst);
        const u32 esit = (ec.max_esit_payload > 0u)
                             ? ec.max_esit_payload
                             : as<u32>(ec.max_packet_size) * (max_burst + 1u);

        u32* ep_ctx = xhci_input_ctx_ptr(in_base, m_ctx_size, as<u32>(dci) + 1u);
        ep_ctx[0] = as<u32>(interval) << 16;
        ep_ctx[1] = (cerr << 1) |
                    (as<u32>(ep_type_val) << 3) |
                    (max_burst << 8) |
                    (as<u32>(ec.max_packet_size) << 16);
        const u64 deq = ep.ring_dma.phys() | 1ULL; // DCS = 1
        ep_ctx[2] = as<u32>(deq & 0xFFFFFFFFULL);
        ep_ctx[3] = as<u32>(deq >> 32);
        ep_ctx[4] = ep_avg_trb_len(ec.type, ec.max_packet_size) |
                    ((ec.type == UsbEndpointType::Isochronous || ec.type == UsbEndpointType::Interrupt)
                         ? ((esit & 0xFFFFu) << 16)
                         : 0u);
        // xHCI 1.2 high word of Max ESIT Payload lives in DW0[31:24].
        if (ec.type == UsbEndpointType::Isochronous || ec.type == UsbEndpointType::Interrupt) {
            ep_ctx[0] |= ((esit >> 16) & 0xFFu) << 24;
        }

        add_flags |= (1u << dci);
        if (dci > max_dci) max_dci = dci;
    }

    icc[0] = drop_flags;
    icc[1] = add_flags;
    in_sc[0] = (in_sc[0] & ~(0x1Fu << 27)) | (max_dci << 27);
    dma_wmb();

    u8 out_slot = 0u;
    u8 cc = 0u;
    const Error err = send_command_locked(
        s.in_ctx_dma.phys(),
        0u,
        make_trb_type(kTrbCmdConfigureEndpoint) | (as<u32>(slot_id) << 24),
        1000u,
        out_slot,
        cc
    );
    if (err.is_ok()) {
        for (usize i = 0u; i < eps.size(); ++i) {
            s.eps[usb_ep_dci(eps[i].addr)].configured = true;
        }
    }
    return err;
}

Error XhciController::deconfigure_endpoints(u8 slot_id, ArrayRef<u8> ep_addrs) noexcept {
    if (!m_initialized || slot_id == 0u || slot_id > kMaxSlots ||
        slot_id >= m_slots.size() || !m_slots[slot_id].active) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (ep_addrs.empty()) {
        return Error::ok();
    }
    IrqSpinLockGuard guard(m_lock);
    SlotState& s = m_slots[slot_id];

    u32 drop_flags = 0u;
    for (usize i = 0u; i < ep_addrs.size(); ++i) {
        const u8 dci = usb_ep_dci(ep_addrs[i]);
        if (dci < 2u || dci >= kMaxEndpointsPerSlot) {
            continue;
        }
        if (s.eps[dci].configured) {
            keel::discard(stop_endpoint_locked(slot_id, dci));
            drop_flags |= (1u << dci);
        }
    }
    if (drop_flags == 0u) {
        return Error::ok();
    }

    u32 max_dci = 1u;
    for (u32 d = 2u; d < kMaxEndpointsPerSlot; ++d) {
        if (s.eps[d].configured && (drop_flags & (1u << d)) == 0u && d > max_dci) {
            max_dci = d;
        }
    }

    u8* in_base = s.in_ctx_dma.virt();
    mem_zero(in_base, kPageSize);
    u32* icc = xhci_input_ctx_ptr(in_base, m_ctx_size, 0u);
    icc[0] = drop_flags;
    icc[1] = (1u << 0); // Add Slot Context
    u32* out_sc = xhci_dev_ctx_ptr(s.dev_ctx_dma.virt(), m_ctx_size, 0u);
    u32* in_sc = xhci_input_ctx_ptr(in_base, m_ctx_size, 1u);
    mem_copy(in_sc, out_sc, 8u * sizeof(u32));
    in_sc[0] = (in_sc[0] & ~(0x1Fu << 27)) | (max_dci << 27);
    dma_wmb();

    u8 out_slot = 0u;
    u8 cc = 0u;
    const Error err = send_command_locked(
        s.in_ctx_dma.phys(),
        0u,
        make_trb_type(kTrbCmdConfigureEndpoint) | (as<u32>(slot_id) << 24),
        1000u,
        out_slot,
        cc
    );
    if (err.is_ok()) {
        for (u32 d = 2u; d < kMaxEndpointsPerSlot; ++d) {
            if ((drop_flags & (1u << d)) != 0u) {
                s.eps[d].configured = false;
                s.eps[d].clear_events();
            }
        }
    }
    return err;
}

Error XhciController::reset_halted_endpoint(u8 slot_id, u8 ep_addr) noexcept {
    if (!m_initialized || slot_id == 0u || slot_id > kMaxSlots || !m_slots[slot_id].active) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u8 dci = usb_ep_dci(ep_addr);
    if (dci < 1u || dci >= kMaxEndpointsPerSlot) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    struct ForeignWakeGuard {
        XhciController* self = nullptr;
        ~ForeignWakeGuard() noexcept {
            if (self) self->flush_foreign_wakeup();
        }
    } wake_guard{this};
    IrqSpinLockGuard guard(m_lock);
    EpState& ep = m_slots[slot_id].eps[dci];
    if (!ep.configured) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    u8 out_slot = 0u;
    u8 cc = 0u;
    const Error rst_err = send_command_locked(
        0u,
        0u,
        make_trb_type(kTrbCmdResetEndpoint) | (as<u32>(slot_id) << 24) | (as<u32>(dci) << 16),
        1000u,
        out_slot,
        cc
    );
    if (rst_err.is_err()) {
        return rst_err;
    }
    ep.clear_events();
    const u64 deq = ep.ring.current_enqueue_phys() | as<u64>(ep.ring.cycle);
    return send_command_locked(
        deq,
        0u,
        make_trb_type(kTrbCmdSetTrDequeue) | (as<u32>(slot_id) << 24) | (as<u32>(dci) << 16),
        1000u,
        out_slot,
        cc
    );
}

Error XhciController::disable_slot(u8 slot_id) noexcept {
    if (!m_initialized || slot_id == 0u || slot_id > kMaxSlots || !m_slots[slot_id].active) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(m_lock);
    u8 out_slot = 0u;
    u8 cc = 0u;
    const Error err = send_command_locked(
        0u,
        0u,
        make_trb_type(kTrbCmdDisableSlot) | (as<u32>(slot_id) << 24),
        1000u,
        out_slot,
        cc
    );
    cleanup_slot_locked(slot_id);
    return err;
}

Result<usize> XhciController::control_transfer(u8 slot_id,
                                               const UsbSetupPacket& setup,
                                               MutByteRef data_in,
                                               ByteRef data_out,
                                               u32 timeout_ms) noexcept {
    if (!m_initialized || slot_id == 0u || slot_id > kMaxSlots || !m_slots[slot_id].active) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const bool has_in = !data_in.empty();
    const bool has_out = !data_out.empty();
    if (has_in && has_out) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize data_len = has_in ? data_in.size() : data_out.size();
    if (data_len > kPageSize) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    struct ForeignWakeGuard {
        XhciController* self = nullptr;
        ~ForeignWakeGuard() noexcept {
            if (self) self->flush_foreign_wakeup();
        }
    } wake_guard{this};
    IrqSpinLockGuard guard(m_lock);
    SlotState& s = m_slots[slot_id];
    EpState& ep0 = s.eps[1];
    ep0.clear_events();

    if (has_out) {
        mem_copy(s.bounce_dma.virt(), data_out.data(), data_len);
        dma_wmb();
    } else if (has_in) {
        mem_zero(s.bounce_dma.virt(), data_len);
        dma_wmb();
    }

    u64 setup_param = 0u;
    mem_copy(&setup_param, &setup, sizeof(setup));
    const u32 trt = (data_len == 0u) ? 0u : (has_in ? 3u : 2u);
    keel::discard(ep0.ring.enqueue(
        setup_param,
        8u,
        make_trb_type(kTrbSetupStage) | kTrbIdtBit | (trt << 16)
    ));

    u64 data_trb_phys = 0u;
    if (data_len > 0u) {
        data_trb_phys = ep0.ring.enqueue(
            s.bounce_dma.phys(),
            as<u32>(data_len),
            make_trb_type(kTrbDataStage) | (has_in ? (kTrbDirInBit | kTrbIspBit) : 0u)
        );
    }

    // Status stage direction is opposite Data stage (or IN when no Data stage).
    const bool status_in = (data_len == 0u) || has_out;
    const u64 status_trb_phys = ep0.ring.enqueue(
        0u,
        0u,
        make_trb_type(kTrbStatusStage) | kTrbIocBit | (status_in ? kTrbDirInBit : 0u)
    );
    ring_doorbell(slot_id, 1u);

    bool got_data_short = false;
    usize short_actual = data_len;
    CompletionEntry ce{};
    for (u32 ev_idx = 0u; ev_idx < 4u; ++ev_idx) {
        const Error wait_err = wait_ep_completion_locked(slot_id, 1u, timeout_ms, ce);
        if (wait_err.is_err()) {
            return wait_err;
        }
        if (ce.cc == kXhciCcStall) {
            recover_halted_ep0_locked(slot_id);
            return Error{ErrorCode::IoError, as<i32>(kXhciCcStall)};
        }
        if (ce.cc != kXhciCcSuccess && ce.cc != kXhciCcShortPacket) {
            return Error{ErrorCode::IoError, as<i32>(ce.cc)};
        }
        if (has_in && data_trb_phys != 0u && ce.trb_phys == data_trb_phys) {
            got_data_short = true;
            short_actual = (ce.residual <= data_len) ? (data_len - as<usize>(ce.residual)) : data_len;
            continue; // Wait for Status Stage TRB completion event.
        }
        if (status_trb_phys == 0u || ce.trb_phys == status_trb_phys) {
            break;
        }
    }
    if (has_in) {
        dma_rmb();
        const usize actual = got_data_short
                                 ? short_actual
                                 : ((ce.residual <= data_len) ? (data_len - as<usize>(ce.residual)) : data_len);
        mem_copy(data_in.data(), s.bounce_dma.virt(), actual);
        return actual;
    }
    return data_len;
}

Result<usize> XhciController::bulk_transfer(u8 slot_id,
                                            u8 ep_addr,
                                            MutByteRef data_in,
                                            ByteRef data_out,
                                            u32 timeout_ms) noexcept {
    if (!m_initialized || slot_id == 0u || slot_id > kMaxSlots || !m_slots[slot_id].active) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const bool is_in = (ep_addr & 0x80u) != 0u;
    const u8 dci = usb_ep_dci(ep_addr);
    if (dci < 2u || dci >= kMaxEndpointsPerSlot) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize total = is_in ? data_in.size() : data_out.size();
    if (total == 0u) {
        return usize{0u};
    }

    struct ForeignWakeGuard {
        XhciController* self = nullptr;
        ~ForeignWakeGuard() noexcept {
            if (self) self->flush_foreign_wakeup();
        }
    } wake_guard{this};
    IrqSpinLockGuard guard(m_lock);
    SlotState& s = m_slots[slot_id];
    EpState& ep = s.eps[dci];
    if (!ep.configured) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    const usize max_batch = s.bulk_dma.size_bytes(); // 16 KiB
    usize done = 0u;
    while (done < total) {
        const usize batch = ((total - done) < max_batch) ? (total - done) : max_batch;
        if (!is_in) {
            mem_copy(s.bulk_dma.virt(), data_out.data() + done, batch);
            dma_wmb();
        }
        ep.clear_events();

        StaticArray<XhciDmaChunk, 4> chunks{};
        const usize nchunks = xhci_split_64k_chunks(
            s.bulk_dma.phys(), batch, 65536u, chunks.as_mut_ref()
        );
        for (usize i = 0u; i < nchunks; ++i) {
            const bool last = (i + 1u == nchunks);
            u32 ctrl = make_trb_type(kTrbNormal);
            if (!last) {
                ctrl |= kTrbChainBit;
            } else {
                ctrl |= kTrbIocBit | (is_in ? kTrbIspBit : 0u);
            }
            keel::discard(ep.ring.enqueue(chunks[i].phys_addr, chunks[i].length, ctrl));
        }
        ring_doorbell(slot_id, dci);

        CompletionEntry ce{};
        const Error werr = wait_ep_completion_locked(slot_id, dci, timeout_ms, ce);
        if (werr.is_err()) {
            return werr;
        }
        if (ce.cc != kXhciCcSuccess && ce.cc != kXhciCcShortPacket) {
            return Error{ErrorCode::IoError, as<i32>(ce.cc)};
        }
        const usize actual = (ce.residual <= batch) ? (batch - as<usize>(ce.residual)) : 0u;
        if (is_in && actual > 0u) {
            dma_rmb();
            mem_copy(data_in.data() + done, s.bulk_dma.virt(), actual);
        }
        done += actual;
        if (actual < batch) {
            break; // Short packet ends the bulk transfer.
        }
    }
    return done;
}

Error XhciController::send_bulk_zlp(u8 slot_id, u8 ep_addr, u32 timeout_ms) noexcept {
    if (!m_initialized || slot_id == 0u || slot_id > kMaxSlots || slot_id >= m_slots.size() ||
        !m_slots[slot_id].active || (ep_addr & 0x80u) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u8 dci = usb_ep_dci(ep_addr);
    if (dci < 2u || dci >= kMaxEndpointsPerSlot) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    struct ForeignWakeGuard {
        XhciController* self = nullptr;
        ~ForeignWakeGuard() noexcept {
            if (self) self->flush_foreign_wakeup();
        }
    } wake_guard{this};
    IrqSpinLockGuard guard(m_lock);
    EpState& ep = m_slots[slot_id].eps[dci];
    if (!ep.configured) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    ep.clear_events();
    keel::discard(ep.ring.enqueue(0u, 0u, make_trb_type(kTrbNormal) | kTrbIocBit));
    ring_doorbell(slot_id, dci);
    CompletionEntry ce{};
    const Error werr = wait_ep_completion_locked(slot_id, dci, timeout_ms, ce);
    if (werr.is_err()) {
        return werr;
    }
    if (ce.cc != kXhciCcSuccess && ce.cc != kXhciCcShortPacket) {
        return Error{ErrorCode::IoError, as<i32>(ce.cc)};
    }
    return Error::ok();
}

Result<u64> XhciController::submit_async_transfer(u8 slot_id,
                                                  u8 ep_addr,
                                                  u64 dma_phys,
                                                  u32 byte_len,
                                                  bool is_isoch,
                                                  bool sia,
                                                  u16 frame_id) noexcept {
    if (!m_initialized || slot_id == 0u || slot_id > kMaxSlots || !m_slots[slot_id].active) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u8 dci = usb_ep_dci(ep_addr);
    if (dci < 2u || dci >= kMaxEndpointsPerSlot) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    struct ForeignWakeGuard {
        XhciController* self = nullptr;
        ~ForeignWakeGuard() noexcept {
            if (self) self->flush_foreign_wakeup();
        }
    } wake_guard{this};
    IrqSpinLockGuard guard(m_lock);
    EpState& ep = m_slots[slot_id].eps[dci];
    if (!ep.configured) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const bool is_in = (ep_addr & 0x80u) != 0u;
    u32 ctrl = 0u;
    if (is_isoch) {
        u8 tbc = 0u;
        u8 tlbpc = 0u;
        xhci_compute_isoch_tbc_tlbpc(m_slots[slot_id].speed,
                                     ep.max_packet_size,
                                     ep.max_burst,
                                     byte_len,
                                     tbc,
                                     tlbpc);
        ctrl = make_trb_type(kTrbIsoch) |
               kTrbIocBit |
               (is_in ? kTrbIspBit : 0u) |
               (as<u32>(tbc & 0x03u) << 7) |
               (as<u32>(tlbpc & 0x0Fu) << 16);
        if (sia) {
            ctrl |= kTrbSiaBit;
        } else {
            ctrl |= (as<u32>(frame_id & 0x07FFu) << 20);
        }
    } else {
        ctrl = make_trb_type(kTrbNormal) | kTrbIocBit | (is_in ? kTrbIspBit : 0u);
    }
    const u64 trb_phys = ep.ring.enqueue(dma_phys, byte_len, ctrl);
    ring_doorbell(slot_id, dci);
    return trb_phys;
}

bool XhciController::poll_endpoint_completion(u8 slot_id,
                                              u8 ep_addr,
                                              u32 requested_len,
                                              XhciAsyncCompletion& out) noexcept {
    if (!m_initialized || slot_id == 0u || slot_id > kMaxSlots || !m_slots[slot_id].active) {
        return false;
    }
    const u8 dci = usb_ep_dci(ep_addr);
    if (dci < 2u || dci >= kMaxEndpointsPerSlot) {
        return false;
    }
    bool found = false;
    {
        IrqSpinLockGuard guard(m_lock);
        poll_events_locked(slot_id, dci);
        CompletionEntry ce{};
        if (m_slots[slot_id].eps[dci].pop_event(ce)) {
            out.trb_phys = ce.trb_phys;
            out.residual_bytes = ce.residual;
            out.cc = ce.cc;
            out.actual_bytes = (ce.residual <= requested_len) ? (requested_len - ce.residual) : 0u;
            found = true;
        }
    }
    flush_foreign_wakeup();
    return found;
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
