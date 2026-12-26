#pragma once

#include "keel/bare/dma.h"
#include "keel/bare/gpu_hal.h"
#include "keel/bare/net_device.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/usb.h"
#include "keel/bare/xhci.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/smart_ptr.h"
#include "keel/static_array.h"
#include "keel/string.h"
#include "keel/sync.h"

namespace keel::bare {

// ============================================================================
// Portable NIC ID matchers
// ============================================================================
[[nodiscard]] bool is_intel_e1000e_pci_id(u16 vendor_id, u16 device_id) noexcept;
[[nodiscard]] bool is_intel_igc_pci_id(u16 vendor_id, u16 device_id) noexcept;
[[nodiscard]] bool is_realtek_r8169_pci_id(u16 vendor_id, u16 device_id) noexcept;
[[nodiscard]] bool is_usb_rtl8153_id(u16 vendor_id, u16 product_id) noexcept;

// ============================================================================
// Intel PCH LAN e1000e (82574L / I217 / I218 / I219)
// ============================================================================
class IntelE1000eDevice final : public NetDevice {
public:
    static constexpr usize kRxDescCount = 32u;
    static constexpr usize kTxDescCount = 16u;
    static constexpr usize kSlotBytes = 2048u;

    IntelE1000eDevice() noexcept = default;
    ~IntelE1000eDevice() noexcept override { shutdown(); }

    IntelE1000eDevice(const IntelE1000eDevice&) = delete;
    IntelE1000eDevice& operator=(const IntelE1000eDevice&) = delete;

    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages, GpuMmioIo& mmio, u16 device_id) noexcept;
#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept;
#endif
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] MacAddr mac_addr() const noexcept override { return m_mac; }
    [[nodiscard]] u32 mtu() const noexcept override { return 1500u; }
    [[nodiscard]] bool is_link_up() const noexcept override;
    [[nodiscard]] StringRef driver_name() const noexcept override { return "intel-e1000e"; }

    [[nodiscard]] Error send_frame(ByteRef frame) noexcept override;
    [[nodiscard]] usize poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept override;

private:
    bool acquire_swflag() noexcept;
    void release_swflag() noexcept;

    Mutex m_tx_mu{};
    Mutex m_rx_mu{};
    GpuMmioIo* m_mmio = nullptr;
    LiveMmioIo m_live_mmio{};
    u8* m_mapped = nullptr;
    usize m_mapped_bytes = 0u;
    DmaBuffer m_dma{};
    MacAddr m_mac{};
    u32 m_rx_cur = 0u;
    u32 m_tx_tail = 0u;
    bool m_initialized = false;
};

// ============================================================================
// Intel I225 / I226 2.5GbE (igc) & 82576 (igb)
// ============================================================================
class IntelIgcDevice final : public NetDevice {
public:
    static constexpr usize kRxDescCount = 32u;
    static constexpr usize kTxDescCount = 16u;
    static constexpr usize kSlotBytes = 2048u;

    IntelIgcDevice() noexcept = default;
    ~IntelIgcDevice() noexcept override { shutdown(); }

    IntelIgcDevice(const IntelIgcDevice&) = delete;
    IntelIgcDevice& operator=(const IntelIgcDevice&) = delete;

    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages, GpuMmioIo& mmio, u16 device_id) noexcept;
#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept;
#endif
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] MacAddr mac_addr() const noexcept override { return m_mac; }
    [[nodiscard]] u32 mtu() const noexcept override { return 1500u; }
    [[nodiscard]] bool is_link_up() const noexcept override;
    [[nodiscard]] StringRef driver_name() const noexcept override { return "intel-igc"; }

    [[nodiscard]] Error send_frame(ByteRef frame) noexcept override;
    [[nodiscard]] usize poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept override;

private:
    Mutex m_tx_mu{};
    Mutex m_rx_mu{};
    GpuMmioIo* m_mmio = nullptr;
    LiveMmioIo m_live_mmio{};
    u8* m_mapped = nullptr;
    usize m_mapped_bytes = 0u;
    DmaBuffer m_dma{};
    MacAddr m_mac{};
    u32 m_rx_cur = 0u;
    u32 m_tx_tail = 0u;
    bool m_initialized = false;
};

// ============================================================================
// Realtek RTL8111/8168 (1GbE), RTL810x, Killer E2600, RTL8125/8126 (2.5GbE)
// ============================================================================
class RealtekR8169Device final : public NetDevice {
public:
    static constexpr usize kRxDescCount = 32u;
    static constexpr usize kTxDescCount = 16u;
    static constexpr usize kSlotBytes = 2048u;

    RealtekR8169Device() noexcept = default;
    ~RealtekR8169Device() noexcept override { shutdown(); }

    RealtekR8169Device(const RealtekR8169Device&) = delete;
    RealtekR8169Device& operator=(const RealtekR8169Device&) = delete;

    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages, GpuMmioIo& mmio, u16 device_id) noexcept;
#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept;
#endif
    void shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool is_8125_family() const noexcept { return m_is_8125; }
    [[nodiscard]] MacAddr mac_addr() const noexcept override { return m_mac; }
    [[nodiscard]] u32 mtu() const noexcept override { return 1500u; }
    [[nodiscard]] bool is_link_up() const noexcept override;
    [[nodiscard]] StringRef driver_name() const noexcept override {
        return m_is_8125 ? "realtek-r8125" : "realtek-r8168";
    }

    [[nodiscard]] Error send_frame(ByteRef frame) noexcept override;
    [[nodiscard]] usize poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept override;

private:
    Mutex m_tx_mu{};
    Mutex m_rx_mu{};
    GpuMmioIo* m_mmio = nullptr;
    LiveMmioIo m_live_mmio{};
    u8* m_mapped = nullptr;
    usize m_mapped_bytes = 0u;
    DmaBuffer m_dma{};
    MacAddr m_mac{};
    u32 m_rx_cur = 0u;
    u32 m_tx_tail = 0u;
    bool m_is_8125 = false;
    bool m_initialized = false;
};

// ============================================================================
// Portable USB CDC-NCM NTB16 & Realtek RTL8153 framing codecs
// ============================================================================
[[nodiscard]] usize ncm_pack_ntb16(ByteRef eth_frame, u16 seq, MutByteRef out_ntb) noexcept;
[[nodiscard]] usize ncm_unpack_ntb16(ByteRef ntb, FunctionRef<void(ByteRef)> on_frame) noexcept;

[[nodiscard]] usize rtl8153_pack_tx(ByteRef eth_frame, MutByteRef out_pkt) noexcept;
[[nodiscard]] usize rtl8153_unpack_rx(ByteRef pkt, FunctionRef<void(ByteRef)> on_frame) noexcept;

#if defined(KEEL_FREESTANDING)

// USB CDC-NCM (class 0x02/0x0D) — smartphone USB tethering & USB-C Ethernet docks.
class UsbCdcNcmDevice final : public NetDevice {
public:
    static constexpr usize kRxSlots = 4u;
    static constexpr usize kSlotStride = 16384u; // 16 KiB avoids xHCI Babble on aggregated NTB16 bursts

    UsbCdcNcmDevice() noexcept = default;
    ~UsbCdcNcmDevice() noexcept override { shutdown(); }

    UsbCdcNcmDevice(const UsbCdcNcmDevice&) = delete;
    UsbCdcNcmDevice& operator=(const UsbCdcNcmDevice&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages, UsbBus& bus, const UsbDeviceRecord& dev) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] MacAddr mac_addr() const noexcept override { return m_mac; }
    [[nodiscard]] u32 mtu() const noexcept override { return 1500u; }
    [[nodiscard]] StringRef driver_name() const noexcept override { return "usb-cdc-ncm"; }
    [[nodiscard]] Error send_frame(ByteRef frame) noexcept override;
    [[nodiscard]] usize poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept override;

private:
    UsbBus* m_bus = nullptr;
    XhciController* m_xhci = nullptr;
    u8 m_slot_id = 0u;
    u8 m_ep_in = 0u;
    u8 m_ep_out = 0u;
    u16 m_seq = 0u;
    MacAddr m_mac{};
    bool m_initialized = false;
    DmaBuffer m_rx_dma{};
    StaticArray<u64, kRxSlots> m_rx_trb{};
    StaticArray<bool, kRxSlots> m_rx_inflight{};
    IrqSpinLock m_tx_lock{};
};

// USB Realtek RTL8152/RTL8153/RTL8156 Ethernet dongle driver.
class UsbRtl8153Device final : public NetDevice {
public:
    static constexpr usize kRxSlots = 4u;
    static constexpr usize kSlotStride = 4096u;

    UsbRtl8153Device() noexcept = default;
    ~UsbRtl8153Device() noexcept override { shutdown(); }

    UsbRtl8153Device(const UsbRtl8153Device&) = delete;
    UsbRtl8153Device& operator=(const UsbRtl8153Device&) = delete;

    [[nodiscard]] Error init(PageBitmapAllocator& pages, UsbBus& bus, const UsbDeviceRecord& dev) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] MacAddr mac_addr() const noexcept override { return m_mac; }
    [[nodiscard]] u32 mtu() const noexcept override { return 1500u; }
    [[nodiscard]] StringRef driver_name() const noexcept override { return "usb-rtl8153"; }
    [[nodiscard]] Error send_frame(ByteRef frame) noexcept override;
    [[nodiscard]] usize poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept override;

private:
    UsbBus* m_bus = nullptr;
    XhciController* m_xhci = nullptr;
    u8 m_slot_id = 0u;
    u8 m_ep_in = 0u;
    u8 m_ep_out = 0u;
    MacAddr m_mac{};
    bool m_initialized = false;
    DmaBuffer m_rx_dma{};
    StaticArray<u64, kRxSlots> m_rx_trb{};
    StaticArray<bool, kRxSlots> m_rx_inflight{};
    IrqSpinLock m_tx_lock{};
};

// Probes PCI and USB NICs, preferring any interface with an active physical link (`is_link_up()`).
[[nodiscard]] UniquePtr<NetDevice> probe_best_nic(PageBitmapAllocator& pages,
                                                  PcieBus* pci,
                                                  ArrayRef<UsbBus*> usb_buses,
                                                  const FdtSummary* fdt = nullptr) noexcept;

#endif // KEEL_FREESTANDING

} // namespace keel::bare
