#pragma once

#include "keel/bare/dma.h"
#include "keel/bare/net_device.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/usb.h"
#include "keel/bare/xhci.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/static_array.h"

namespace keel::bare {

struct CdcEcmDescInfo {
    bool has_union = false;
    u8 control_iface = 0u;
    u8 data_iface = 0u;
    bool has_ethernet = false;
    u8 i_mac_address = 0u;
    u16 max_segment_size = 1514u;
};

// Parses class-specific CDC functional descriptors (0x24): Union (0x06) and Ethernet (0x0F).
[[nodiscard]] Error parse_cdc_ecm_functional_descriptors(ByteRef cs_bytes,
                                                         CdcEcmDescInfo& out) noexcept;

#if defined(KEEL_FREESTANDING)

// USB CDC-ECM Ethernet (Class 0x02/0x06 + Data Class 0x0A AltSetting 1) NetDevice driver.
class UsbCdcEcmDevice final : public NetDevice {
public:
    static constexpr usize kRxSlots = 8u;
    static constexpr usize kSlotStride = 2048u; // 4 pages for 8 RX slots

    UsbCdcEcmDevice() noexcept = default;
    ~UsbCdcEcmDevice() noexcept override { shutdown(); }

    UsbCdcEcmDevice(const UsbCdcEcmDevice&) = delete;
    UsbCdcEcmDevice& operator=(const UsbCdcEcmDevice&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages,
                             UsbBus& bus,
                             const UsbDeviceRecord& dev) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] MacAddr mac_addr() const noexcept override { return m_mac; }
    [[nodiscard]] u32 mtu() const noexcept override { return m_mtu; }

    [[nodiscard]] Error send_frame(ByteRef frame) noexcept override;
    [[nodiscard]] usize poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept override;

private:
    struct RxSlot {
        u64 phys = 0u;
        u8* virt = nullptr;
        u64 trb_phys = 0u;
        bool in_flight = false;
    };

    UsbBus* m_bus = nullptr;
    XhciController* m_xhci = nullptr;
    u8 m_slot_id = 0u;
    u8 m_ep_in = 0u;
    u8 m_ep_out = 0u;
    u16 m_out_mps = 512u;
    u32 m_mtu = 1500u;
    MacAddr m_mac{};
    bool m_initialized = false;
    DmaBuffer m_rx_dma{};
    StaticArray<RxSlot, kRxSlots> m_rx_slots{};
    IrqSpinLock m_tx_lock{};
};

#endif // KEEL_FREESTANDING

} // namespace keel::bare
