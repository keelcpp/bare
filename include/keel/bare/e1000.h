#pragma once

#include "keel/bare/dma.h"
#include "keel/bare/net_device.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/pcie.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/sync.h"

namespace keel::bare {

// PCIe Intel Gigabit Ethernet driver (82540EM / 82544GC / 82545EM / 82574L e1000/e1000e).
class E1000Device final : public NetDevice {
public:
    E1000Device() noexcept = default;
    ~E1000Device() noexcept override;

    E1000Device(const E1000Device&) = delete;
    E1000Device& operator=(const E1000Device&) = delete;
    E1000Device(E1000Device&&) = delete;
    E1000Device& operator=(E1000Device&&) = delete;

#if defined(KEEL_FREESTANDING)
    [[nodiscard]] Error init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept;
#endif

    [[nodiscard]] MacAddr mac_addr() const noexcept override { return m_mac; }
    [[nodiscard]] u32 mtu() const noexcept override { return 1500u; }
    [[nodiscard]] bool is_link_up() const noexcept override;
    [[nodiscard]] StringRef driver_name() const noexcept override { return "intel-e1000"; }

    [[nodiscard]] Error send_frame(ByteRef frame) noexcept override;
    [[nodiscard]] usize poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept override;

    void shutdown() noexcept;

private:
#if defined(KEEL_FREESTANDING)
    [[nodiscard]] u32 reg32(usize off) const noexcept;
    void write_reg32(usize off, u32 val) const noexcept;
    [[nodiscard]] bool read_eeprom_word(u16 word_addr, bool is_e1000e, u16& out) const noexcept;

    Mutex m_tx_mu{};
    Mutex m_rx_mu{};
    u8* m_mmio = nullptr;
    MacAddr m_mac{};
    u32 m_rx_cur = 0u;
    u32 m_tx_tail = 0u;
    bool m_rx_discard_until_eop = false;
    bool m_initialized = false;
    DmaBuffer m_dma{};
#else
    MacAddr m_mac{};
#endif
};

} // namespace keel::bare
