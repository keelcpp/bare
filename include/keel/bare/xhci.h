#pragma once

#include "keel/array.h"
#include "keel/atomic.h"
#include "keel/bare/dma.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"
#include "keel/bare/sched.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/usb.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/static_array.h"
#include "keel/string.h"

namespace keel::bare {

struct XhciControllerProfile;

// xHCI TRB (Transfer Request Block) wire layout (16 bytes).
struct XhciTrb {
    u64 param = 0u;
    u32 status = 0u;
    u32 control = 0u;

    [[nodiscard]] constexpr u8 type() const noexcept {
        return as<u8>((control >> 10) & 0x3Fu);
    }
    [[nodiscard]] constexpr u8 completion_code() const noexcept {
        return as<u8>((status >> 24) & 0xFFu);
    }
    [[nodiscard]] constexpr u32 residual_bytes() const noexcept {
        return status & 0x00FFFFFFu;
    }
    [[nodiscard]] constexpr u8 slot_id() const noexcept {
        return as<u8>((control >> 24) & 0xFFu);
    }
    [[nodiscard]] constexpr u8 endpoint_id() const noexcept {
        return as<u8>((control >> 16) & 0x1Fu);
    }
};
static_assert(sizeof(XhciTrb) == 16u, "XhciTrb must be 16 bytes");

struct XhciErstEntry {
    u64 ring_segment_base = 0u;
    u32 ring_segment_size = 0u;
    u32 reserved = 0u;
};
static_assert(sizeof(XhciErstEntry) == 16u, "XhciErstEntry must be 16 bytes");

// TRB Type IDs (xHCI 1.2 Table 6-91).
inline constexpr u8 kTrbNormal = 1u;
inline constexpr u8 kTrbSetupStage = 2u;
inline constexpr u8 kTrbDataStage = 3u;
inline constexpr u8 kTrbStatusStage = 4u;
inline constexpr u8 kTrbIsoch = 5u;
inline constexpr u8 kTrbLink = 6u;
inline constexpr u8 kTrbNoOp = 8u;
inline constexpr u8 kTrbCmdEnableSlot = 9u;
inline constexpr u8 kTrbCmdDisableSlot = 10u;
inline constexpr u8 kTrbCmdAddressDevice = 11u;
inline constexpr u8 kTrbCmdConfigureEndpoint = 12u;
inline constexpr u8 kTrbCmdEvaluateContext = 13u;
inline constexpr u8 kTrbCmdResetEndpoint = 14u;
inline constexpr u8 kTrbCmdStopEndpoint = 15u;
inline constexpr u8 kTrbCmdSetTrDequeue = 16u;
inline constexpr u8 kTrbCmdNoop = 23u;
inline constexpr u8 kTrbEventTransfer = 32u;
inline constexpr u8 kTrbEventCmdComplete = 33u;
inline constexpr u8 kTrbEventPortStatus = 34u;

// xHCI Completion Codes (Table 6-90).
inline constexpr u8 kXhciCcSuccess = 1u;
inline constexpr u8 kXhciCcStall = 6u;
inline constexpr u8 kXhciCcShortPacket = 13u;
inline constexpr u8 kXhciCcRingUnderrun = 14u;
inline constexpr u8 kXhciCcRingOverrun = 15u;
inline constexpr u8 kXhciCcContextStateError = 19u;
inline constexpr u8 kXhciCcMissedService = 23u;

struct XhciDmaChunk {
    u64 phys_addr = 0u;
    u32 length = 0u;
};

// Portable producer ring state machine (reserves last slot for Link TRB with Toggle Cycle).
struct XhciRingState {
    XhciTrb* trbs = nullptr;
    u64 base_phys = 0u;
    usize capacity = 0u; // Includes trailing Link TRB slot
    usize enqueue_idx = 0u;
    u8 cycle = 1u;

    void init(XhciTrb* trb_virt, u64 trb_phys, usize cap) noexcept;
    [[nodiscard]] u64 current_enqueue_phys() const noexcept;
    // Enqueues one TRB, wrapping through Link TRB if needed, and returns its physical address.
    [[nodiscard]] u64 enqueue(u64 param, u32 status, u32 control_no_cycle) noexcept;
};

// Splits a physical DMA span into chunks that never cross a 64 KiB boundary or exceed `max_chunk`.
[[nodiscard]] usize xhci_split_64k_chunks(u64 phys_addr,
                                          usize total_bytes,
                                          u32 max_chunk,
                                          MutArrayRef<XhciDmaChunk> out) noexcept;

// Computes xHCI Endpoint Context Interval (0..15, units of 125 us microframes) per xHCI §6.2.3.6.
[[nodiscard]] u8 xhci_compute_endpoint_interval(UsbSpeed speed,
                                                UsbEndpointType ep_type,
                                                u8 desc_binterval) noexcept;

// Computes xHCI 1.2 Isochronous TRB DW3 TBC (bits [8:7]) and TLBPC (bits [19:16]) per §4.11.2.5.1.
void xhci_compute_isoch_tbc_tlbpc(UsbSpeed speed,
                                  u16 max_packet_size,
                                  u8 max_burst,
                                  u32 byte_len,
                                  u8& out_tbc,
                                  u8& out_tlbpc) noexcept;

// Dynamic context offset helpers honoring HCCPARAMS1.CSZ (32-byte vs 64-byte contexts).
[[nodiscard]] inline u32* xhci_input_ctx_ptr(u8* base, usize ctx_size, u32 index) noexcept {
    return reinterpret_cast<u32*>(base + as<usize>(index) * ctx_size);
}

[[nodiscard]] inline u32* xhci_dev_ctx_ptr(u8* base, usize ctx_size, u32 index) noexcept {
    return reinterpret_cast<u32*>(base + as<usize>(index) * ctx_size);
}

struct XhciAsyncCompletion {
    u64 trb_phys = 0u;
    u32 actual_bytes = 0u;
    u32 residual_bytes = 0u;
    u8 cc = 0u;
    [[nodiscard]] constexpr bool ok() const noexcept {
        return cc == kXhciCcSuccess || cc == kXhciCcShortPacket;
    }
};

struct XhciEndpointConfig {
    u8 addr = 0u;
    UsbEndpointType type = UsbEndpointType::Bulk;
    u16 max_packet_size = 512u;
    u8 extra_tx_per_uframe = 0u;
    u8 max_burst = 0u;
    u8 interval = 0u;
    u32 max_esit_payload = 0u;
};

#if defined(KEEL_FREESTANDING)

// Production-grade xHCI 1.2 Host Controller supporting:
// - USBLEGSUP BIOS/UEFI -> OS handoff, Supported Protocol USB2/USB3 port table
// - Dynamic CSZ (32 vs 64 byte contexts) & HCSPARAMS2 Scratchpad Buffer Array
// - Control, Bulk (64 KiB boundary split), Interrupt, AND Isochronous (SIA/FrameID + actual_bytes)
class XhciController {
public:
    static constexpr usize kMaxSlots = 16u;
    static constexpr usize kMaxEndpointsPerSlot = 32u; // DCI 0..31
    static constexpr usize kRingTrbs = 256u;           // 1 x 4 KiB page per ring
    static constexpr usize kEventQueueCap = 256u;      // 32 ms @ 125 us HS microframes

    XhciController() noexcept = default;
    ~XhciController() noexcept;

    XhciController(const XhciController&) = delete;
    XhciController& operator=(const XhciController&) = delete;

    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages,
                                 PcieBus& pci,
                                 const PcieDeviceInfo& dev) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] StringRef controller_profile_name() const noexcept;
    [[nodiscard]] bool use_explicit_isoch_frame_id() const noexcept;
    [[nodiscard]] bool is_virtualized() const noexcept;
    [[nodiscard]] u8 root_port_count() const noexcept { return m_max_ports; }
    [[nodiscard]] usize context_size() const noexcept { return m_ctx_size; }
    [[nodiscard]] u32 scratchpad_count() const noexcept { return m_scratchpad_count; }
    [[nodiscard]] bool is_usb3_port(u8 port_1based) const noexcept;
    [[nodiscard]] bool is_port_connected(u8 port_1based) const noexcept;

    // Hardware MSI/MSI-X IRQ binding and WaitQueue wakeup for RT audio/USB workers.
    [[nodiscard]] Error enable_irq(PcieBus& pci,
                                   const PcieDeviceInfo& dev,
                                   u32 target_cpu) noexcept;
    void disable_irq() noexcept;
    [[nodiscard]] bool is_irq_enabled() const noexcept { return m_msi_handle.active; }
    [[nodiscard]] u32 irq_vector() const noexcept { return m_msi_handle.irq_num; }
    [[nodiscard]] u32 irq_target_cpu() const noexcept { return m_irq_target_cpu; }
    [[nodiscard]] u64 irq_count() const noexcept { return m_irq_count.load(MemoryOrder::Acquire); }
    [[nodiscard]] u32 current_irq_seq() const noexcept { return m_irq_seq.load(MemoryOrder::Acquire); }
    void wait_for_event(u32& io_seen_seq, u64 timeout_ns) noexcept;
    void wake_event_waiters() noexcept;

    // Per-port status change tracking for live USB hot-plug / unplug.
    [[nodiscard]] bool has_port_change_pending() const noexcept;
    [[nodiscard]] bool query_and_ack_port_change(u8 port_1based, bool& out_connected) noexcept;
    void flag_port_change(u8 port_1based) noexcept;

    [[nodiscard]] Error reset_and_enable_root_port(u8 port_1based, UsbSpeed& out_speed) noexcept;

    // Allocates an xHCI slot, initializes Slot + EP0 contexts (including Route String & HS TT),
    // and issues Enable Slot + Address Device.
    [[nodiscard]] Result<u8> open_device(u8 root_port,
                                         u32 route_string,
                                         UsbSpeed speed,
                                         u8 tt_hub_slot,
                                         u8 tt_port,
                                         u16 initial_ep0_mps) noexcept;

    [[nodiscard]] Error update_ep0_max_packet_size(u8 slot_id, u16 mps) noexcept;
    [[nodiscard]] Error configure_as_hub(u8 slot_id, u8 num_ports, u8 tt_think_time = 0u) noexcept;
    [[nodiscard]] Error configure_endpoints(u8 slot_id, ArrayRef<XhciEndpointConfig> eps) noexcept;
    [[nodiscard]] Error deconfigure_endpoints(u8 slot_id, ArrayRef<u8> ep_addrs) noexcept;
    [[nodiscard]] Error stop_endpoint(u8 slot_id, u8 ep_addr) noexcept;
    [[nodiscard]] Error reset_halted_endpoint(u8 slot_id, u8 ep_addr) noexcept;
    [[nodiscard]] Error disable_slot(u8 slot_id) noexcept;

    // Synchronous Control & Bulk transfers.
    [[nodiscard]] Result<usize> control_transfer(u8 slot_id,
                                                 const UsbSetupPacket& setup,
                                                 MutByteRef data_in,
                                                 ByteRef data_out,
                                                 u32 timeout_ms = 1000u) noexcept;

    [[nodiscard]] Result<usize> bulk_transfer(u8 slot_id,
                                              u8 ep_addr,
                                              MutByteRef data_in,
                                              ByteRef data_out,
                                              u32 timeout_ms = 2000u) noexcept;

    [[nodiscard]] Error send_bulk_zlp(u8 slot_id,
                                      u8 ep_addr,
                                      u32 timeout_ms = 1000u) noexcept;

    // Asynchronous submission for Interrupt, Bulk RX/TX rings, and Isochronous audio streams.
    // Returns the enqueued TRB physical address so callers can correlate completions if needed.
    [[nodiscard]] Result<u64> submit_async_transfer(u8 slot_id,
                                                    u8 ep_addr,
                                                    u64 dma_phys,
                                                    u32 byte_len,
                                                    bool is_isoch = false,
                                                    bool sia = true,
                                                    u16 frame_id = 0u) noexcept;

    [[nodiscard]] bool poll_endpoint_completion(u8 slot_id,
                                                u8 ep_addr,
                                                u32 requested_len,
                                                XhciAsyncCompletion& out) noexcept;

    void poll_events() noexcept;

    // Clears pending xHCI EINT/IMAN.IP bits (safe to call from hardware MSI/MSI-X ISR).
    // Returns true if an interrupt was pending.
    [[nodiscard]] bool ack_pending_irq() noexcept;

    // Submits a Command Ring No-Op TRB (type 23) and rings doorbell 0 without busy-polling,
    // allowing interrupt-driven WaitQueue verification on real MSI/MSI-X hardware.
    [[nodiscard]] Result<u64> submit_noop_command() noexcept;

    [[nodiscard]] u16 current_frame_index() const noexcept;

private:
    struct CompletionEntry {
        u64 trb_phys = 0u;
        u32 residual = 0u;
        u8 cc = 0u;
    };

    struct EpState {
        bool configured = false;
        UsbEndpointType type = UsbEndpointType::Control;
        u16 max_packet_size = 0u;
        u8 max_burst = 0u;
        DmaBuffer ring_dma{};
        XhciRingState ring{};
        Array<CompletionEntry> ev_fifo{}; // Lazily sized to kEventQueueCap when configured
        usize ev_head = 0u;
        usize ev_tail = 0u;
        usize ev_count = 0u;

        void ensure_fifo() noexcept;
        void push_event(const CompletionEntry& e) noexcept;
        [[nodiscard]] bool pop_event(CompletionEntry& out) noexcept;
        void clear_events() noexcept;
        void release_fifo() noexcept;
    };

    struct SlotState {
        bool active = false;
        u8 root_port = 0u;
        u8 tt_hub_slot = 0u;
        u8 tt_port = 0u;
        u32 route_string = 0u;
        UsbSpeed speed = UsbSpeed::Unknown;
        DmaBuffer dev_ctx_dma{};
        DmaBuffer in_ctx_dma{};
        DmaBuffer bounce_dma{}; // 4 KiB control bounce
        DmaBuffer bulk_dma{};   // 16 KiB bulk bounce (4 pages)
        StaticArray<EpState, kMaxEndpointsPerSlot> eps{};
    };

    [[nodiscard]] u32 cap_read32(usize off) const noexcept;
    [[nodiscard]] u32 op_read32(usize off) const noexcept;
    void op_write32(usize off, u32 val) const noexcept;
    void op_write64(usize off, u64 val) const noexcept;
    [[nodiscard]] u32 rt_read32(usize off) const noexcept;
    void rt_write32(usize off, u32 val) const noexcept;
    void rt_write64(usize off, u64 val) const noexcept;
    void ring_doorbell(u8 slot_id, u8 target_dci) const noexcept;
    [[nodiscard]] usize port_reg_off(u8 port_1based) const noexcept;

    void handle_bios_handoff_and_protocols() noexcept;
    void poll_events_locked(u8 caller_slot = 0u, u8 caller_dci = 0u) noexcept;
    void flush_foreign_wakeup() noexcept;
    [[nodiscard]] Error send_command_locked(u64 param,
                                            u32 status,
                                            u32 control_no_cycle,
                                            u32 timeout_ms,
                                            u8& out_slot_id,
                                            u8& out_cc) noexcept;
    [[nodiscard]] Error wait_ep_completion_locked(u8 slot_id,
                                                  u8 dci,
                                                  u32 timeout_ms,
                                                  CompletionEntry& out) noexcept;
    [[nodiscard]] Error stop_endpoint_locked(u8 slot_id, u8 dci) noexcept;
    void recover_halted_ep0_locked(u8 slot_id) noexcept;
    void cleanup_slot_locked(u8 slot_id) noexcept;
    void cleanup_hardware_locked() noexcept;
    static void msi_isr_thunk(u32 irq_num, void* ctx) noexcept;

    PageBitmapAllocator* m_pages = nullptr;
    const XhciControllerProfile* m_profile = nullptr;
    volatile u8* m_bar0 = nullptr;
    usize m_bar0_map_len = 0u;
    usize m_op_off = 0u;
    usize m_db_off = 0u;
    usize m_rt_off = 0u;
    u32 m_hccparams1 = 0u;
    u8 m_max_slots_hw = 0u;
    u8 m_max_slots_en = 0u;
    u8 m_max_ports = 0u;
    usize m_ctx_size = 32u;
    u32 m_scratchpad_count = 0u;
    bool m_initialized = false;
    bool m_port_change_seen = false;
    u64 m_port_change_mask = 0u;

    PcieBus* m_irq_pci = nullptr;
    PcieMsiHandle m_msi_handle{};
    u32 m_irq_target_cpu = 0u;
    WaitQueue m_irq_wq{};
    Atomic<u32> m_irq_seq{0u};
    Atomic<u64> m_irq_count{0u};
    Atomic<bool> m_foreign_wake_pending{false};
    Atomic<bool> m_ehb_dirty{true};

    StaticArray<u8, 64> m_port_major_rev{}; // 1-based index -> 2 or 3

    DmaBuffer m_dcbaa_dma{};
    DmaBuffer m_scratch_arr_dma{};
    Array<DmaBuffer> m_scratch_pages{};

    DmaBuffer m_cmd_ring_dma{};
    XhciRingState m_cmd_ring{};

    DmaBuffer m_evt_ring_dma{};
    DmaBuffer m_erst_dma{};
    usize m_evt_deq_idx = 0u;
    u8 m_evt_ccs = 1u;

    bool m_cmd_done = false;
    u8 m_cmd_cc = 0u;
    u8 m_cmd_slot_id = 0u;
    u64 m_cmd_expected_phys = 0u;

    Array<SlotState> m_slots{}; // 1-based slot_id, heap-allocated on init_pci so sizeof(XhciController) stays small
    mutable IrqSpinLock m_lock{};
};

#endif // KEEL_FREESTANDING

} // namespace keel::bare
