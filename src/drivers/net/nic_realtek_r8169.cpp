#include "keel/bare/nic_drivers.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

bool is_realtek_r8169_pci_id(u16 vendor_id, u16 device_id) noexcept {
    if (vendor_id != 0x10ECu && vendor_id != 0x1186u) return false;
    switch (device_id) {
    case 0x8168u: // RTL8111/8168 1GbE
    case 0x8169u: // RTL8169
    case 0x8136u: // RTL810x Fast Ethernet
    case 0x2600u: // Killer E2600
    case 0x8125u: // RTL8125 2.5GbE
    case 0x8126u: // RTL8126 5GbE
        return true;
    default:
        return false;
    }
}

namespace {

constexpr usize kDmaPages = 25u;
constexpr usize kRxDescOff = 0u;
constexpr usize kTxDescOff = 1024u;
constexpr usize kRxBufsOff = 1u * kPageSize;
constexpr usize kTxBufsOff = 17u * kPageSize;

constexpr usize kRegMac0 = 0x00u;
constexpr usize kRegTnpdsLo = 0x20u;
constexpr usize kRegTnpdsHi = 0x24u;
constexpr usize kRegCmd = 0x37u;
constexpr usize kRegTpPoll8168 = 0x38u;
constexpr usize kRegTpPoll8125 = 0x90u;
constexpr usize kRegImr = 0x3Cu;
constexpr usize kRegIsr = 0x3Eu;
constexpr usize kRegTxConfig = 0x40u;
constexpr usize kRegRxConfig = 0x44u;
constexpr usize kRegCfg9346 = 0x50u;
constexpr usize kRegPhyStatus = 0x6Cu;
constexpr usize kRegRms = 0xDAu;
constexpr usize kRegRdsarLo = 0xE4u;
constexpr usize kRegRdsarHi = 0xE8u;

constexpr u32 kDescOwn = 1u << 31;
constexpr u32 kDescEor = 1u << 30;
constexpr u32 kDescFs = 1u << 29;
constexpr u32 kDescLs = 1u << 28;

struct R8169Desc {
    u32 opts1;
    u32 opts2;
    u64 addr;
};
static_assert(sizeof(R8169Desc) == 16u, "R8169Desc must be 16 bytes");

} // namespace

bool RealtekR8169Device::is_link_up() const noexcept {
    if (!m_initialized || !m_mmio) return false;
    return (m_mmio->read8(kRegPhyStatus) & 0x02u) != 0u;
}

Error RealtekR8169Device::init_mmio(PageBitmapAllocator& pages, GpuMmioIo& mmio, u16 device_id) noexcept {
    if (&mmio != &m_live_mmio) {
        shutdown();
    }
    m_mmio = &mmio;
    m_is_8125 = (device_id == 0x8125u || device_id == 0x8126u || device_id == 0x2600u);

    auto dma_r = DmaBuffer::alloc(pages, kDmaPages, 1u);
    if (dma_r.is_err()) {
        shutdown();
        return dma_r.error();
    }
    m_dma = keel::move(dma_r.value());
    mem_zero(m_dma.virt(), kPageSize);

    // Software reset (CR.RST = bit 4)
    mmio.write8(kRegCmd, 0x10u);
    for (u32 i = 0u; i < 200u && (mmio.read8(kRegCmd) & 0x10u) != 0u; ++i) {
        mmio.udelay(50u);
    }

    // Read factory MAC address
    for (usize i = 0u; i < 6u; ++i) {
        m_mac[i] = mmio.read8(kRegMac0 + i);
    }
    if (m_mac[0] == 0u && m_mac[1] == 0u && m_mac[2] == 0u && m_mac[3] == 0u) {
        m_mac = MacAddr{0x02u, 0x4Bu, 0x45u, 0x45u, 0x81u, 0x68u};
    }

    // Unlock config registers
    mmio.write8(kRegCfg9346, 0xC0u);
    if (m_is_8125) {
        // RTL8125/8126/Killer E2600 expose 32-bit IMR0 (0x38) and ISR0 (0x3C).
        mmio.write32(0x38u, 0u);
        mmio.write32(0x3Cu, 0xFFFFFFFFu);
    } else {
        // RTL8168/8169/8136 expose 16-bit IMR (0x3C) and ISR (0x3E).
        mmio.write16(kRegImr, 0u);
        mmio.write16(kRegIsr, 0xFFFFu);
    }

    auto* rx = reinterpret_cast<R8169Desc*>(m_dma.virt() + kRxDescOff);
    auto* tx = reinterpret_cast<R8169Desc*>(m_dma.virt() + kTxDescOff);
    for (usize i = 0u; i < kRxDescCount; ++i) {
        rx[i].addr = m_dma.phys() + as<u64>(kRxBufsOff + i * kSlotBytes);
        rx[i].opts2 = 0u;
        rx[i].opts1 = kDescOwn | as<u32>(kSlotBytes) | ((i + 1u == kRxDescCount) ? kDescEor : 0u);
    }
    for (usize i = 0u; i < kTxDescCount; ++i) {
        tx[i].addr = m_dma.phys() + as<u64>(kTxBufsOff + i * kSlotBytes);
        tx[i].opts2 = 0u;
        tx[i].opts1 = (i + 1u == kTxDescCount) ? kDescEor : 0u;
    }
    dma_wmb();

    const u64 rdb = m_dma.phys() + as<u64>(kRxDescOff);
    const u64 tdb = m_dma.phys() + as<u64>(kTxDescOff);
    mmio.write32(kRegRdsarLo, as<u32>(rdb & 0xFFFFFFFFULL));
    mmio.write32(kRegRdsarHi, as<u32>(rdb >> 32));
    mmio.write32(kRegTnpdsLo, as<u32>(tdb & 0xFFFFFFFFULL));
    mmio.write32(kRegTnpdsHi, as<u32>(tdb >> 32));
    mmio.write16(kRegRms, 0x0600u); // 1536B max RX frame (16-bit RMS avoids clobbering CPlusCmd 0xDC)

    // Enable RE | TE before programming RCR/TCR (RTL8168/8125 silicon ignores RCR/TCR writes while disabled).
    mmio.write8(kRegCmd, 0x0Cu); // RE | TE
    // Accept broadcast + physical match; unlimited DMA burst
    mmio.write32(kRegRxConfig, 0x0000000Eu | (7u << 8) | (7u << 13));
    mmio.write32(kRegTxConfig, (3u << 24) | (7u << 8));
    mmio.write8(kRegCfg9346, 0x00u); // Lock config registers

    m_rx_cur = 0u;
    m_tx_tail = 0u;
    m_initialized = true;
    return Error::ok();
}

#if defined(KEEL_FREESTANDING)
Error RealtekR8169Device::init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept {
    shutdown();
    if (!is_realtek_r8169_pci_id(dev.vendor_id, dev.device_id)) {
        return Error{ErrorCode::NotFound, 0};
    }
    // Prefer MMIO BAR2 (standard on RTL8168/8125), fall back to BAR0.
    const PcieBar* bar = nullptr;
    if (dev.bars[2].is_mmio && dev.bars[2].phys_addr != 0u && dev.bars[2].size >= 0x100u) {
        bar = &dev.bars[2];
    } else if (dev.bars[0].is_mmio && dev.bars[0].phys_addr != 0u && dev.bars[0].size >= 0x100u) {
        bar = &dev.bars[0];
    }
    if (!bar) {
        return Error{ErrorCode::NotFound, 0};
    }
    bus.enable_bus_master_mmio(dev.bdf);
    const usize span = as<usize>((bar->size > 0x4000u) ? 0x4000u : bar->size);
    auto r = mmu_map_mmio(bar->phys_addr, span);
    if (r.is_err()) return r.error();
    m_mapped = static_cast<u8*>(r.value());
    m_mapped_bytes = span;
    m_live_mmio = LiveMmioIo(m_mapped, m_mapped_bytes);
    const Error e = init_mmio(pages, m_live_mmio, dev.device_id);
    if (e.is_err()) shutdown();
    return e;
}
#endif

void RealtekR8169Device::shutdown() noexcept {
    LockGuard<Mutex> tlk(m_tx_mu);
    LockGuard<Mutex> rlk(m_rx_mu);
    if (m_mmio && m_initialized) {
        m_mmio->write8(kRegCmd, 0x00u);
    }
    m_dma.reset();
#if defined(KEEL_FREESTANDING)
    if (m_mapped && m_mapped_bytes > 0u) {
        mmu_unmap_mmio(m_mapped, m_mapped_bytes);
    }
#endif
    m_mapped = nullptr;
    m_mapped_bytes = 0u;
    m_live_mmio = {};
    m_mmio = nullptr;
    m_is_8125 = false;
    m_initialized = false;
}

Error RealtekR8169Device::send_frame(ByteRef frame) noexcept {
    LockGuard<Mutex> lk(m_tx_mu);
    if (!m_initialized || !m_mmio || frame.empty() || frame.size() > 1536u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    auto* tx = reinterpret_cast<R8169Desc*>(m_dma.virt() + kTxDescOff);
    const usize idx = as<usize>(m_tx_tail) % kTxDescCount;
    if ((tx[idx].opts1 & kDescOwn) != 0u) {
        return Error{ErrorCode::WouldBlock, 0};
    }
    mem_copy(m_dma.virt() + kTxBufsOff + idx * kSlotBytes, frame.data(), frame.size());
    const u32 eor = (idx + 1u == kTxDescCount) ? kDescEor : 0u;
    tx[idx].opts2 = 0u;
    dma_wmb();
    tx[idx].opts1 = kDescOwn | kDescFs | kDescLs | eor | as<u32>(frame.size());
    dma_wmb();
    m_tx_tail = as<u32>((idx + 1u) % kTxDescCount);
    m_mmio->write8(m_is_8125 ? kRegTpPoll8125 : kRegTpPoll8168, m_is_8125 ? 0x01u : 0x40u);
    return Error::ok();
}

usize RealtekR8169Device::poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept {
    LockGuard<Mutex> lk(m_rx_mu);
    if (!m_initialized || !m_mmio) return 0u;
    auto* rx = reinterpret_cast<R8169Desc*>(m_dma.virt() + kRxDescOff);
    usize delivered = 0u;
    for (usize i = 0u; i < kRxDescCount; ++i) {
        const usize idx = as<usize>(m_rx_cur);
        if ((rx[idx].opts1 & kDescOwn) != 0u) break;
        dma_rmb();
        const u32 flags = rx[idx].opts1;
        const usize len = as<usize>(flags & 0x3FFFu);
        if ((flags & (kDescFs | kDescLs)) == (kDescFs | kDescLs) && len > 4u && len <= kSlotBytes) {
            on_frame(ByteRef(m_dma.virt() + kRxBufsOff + idx * kSlotBytes, len - 4u)); // strip FCS
            ++delivered;
        }
        const u32 eor = (idx + 1u == kRxDescCount) ? kDescEor : 0u;
        rx[idx].opts2 = 0u;
        rx[idx].opts1 = kDescOwn | eor | as<u32>(kSlotBytes);
        dma_wmb();
        m_rx_cur = as<u32>((idx + 1u) % kRxDescCount);
    }
    return delivered;
}

} // namespace keel::bare
