#pragma once

#include "keel/bare/dma.h"
#include "keel/bare/net_device.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/sync.h"

namespace keel::bare {

// VirtIO Network Device driver supporting both Virtio-MMIO (v1 & v2) and Modern Virtio-PCI.
class VirtioNetDevice final : public NetDevice {
public:
    VirtioNetDevice() noexcept = default;
    ~VirtioNetDevice() noexcept override;

    VirtioNetDevice(const VirtioNetDevice&) = delete;
    VirtioNetDevice& operator=(const VirtioNetDevice&) = delete;
    VirtioNetDevice(VirtioNetDevice&&) = delete;
    VirtioNetDevice& operator=(VirtioNetDevice&&) = delete;

#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_mmio(PageBitmapAllocator& pages, u64 mmio_phys) noexcept;
    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept;
#endif

    [[nodiscard]] MacAddr mac_addr() const noexcept override { return m_mac; }
    [[nodiscard]] u32 mtu() const noexcept override { return 1500u; }

    [[nodiscard]] Error send_frame(ByteRef frame) noexcept override;
    [[nodiscard]] usize poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept override;

    void shutdown() noexcept;

private:
#if defined(KEEL_FREESTANDING)
    enum class Transport : u8 {
        None = 0,
        MmioV1 = 1,
        MmioV2 = 2,
        PciModern = 3,
    };

    void notify_queue(u16 q_idx) noexcept;

    Mutex m_tx_mu{};
    Mutex m_rx_mu{};
    Transport m_transport = Transport::None;
    MacAddr m_mac{};
    usize m_net_hdr_len = 12u;
    u16 m_rx_qsize = 16u;
    u16 m_tx_qsize = 16u;
    u16 m_rx_avail_idx = 0u;
    u16 m_rx_last_used = 0u;
    u16 m_tx_avail_idx = 0u;
    u16 m_tx_last_used = 0u;

    u8* m_mmio_base = nullptr;
    u8* m_pci_common = nullptr;
    u8* m_pci_notify = nullptr;
    u8* m_pci_isr = nullptr;
    u8* m_pci_device = nullptr;
    usize m_pci_notify_len = 0u;
    u32 m_pci_notify_mult = 0u;
    u16 m_rx_notify_off = 0u;
    u16 m_tx_notify_off = 0u;

    DmaBuffer m_dma{};
#else
    MacAddr m_mac{};
#endif
};

} // namespace keel::bare
