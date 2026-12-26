#include "keel/bare/nic_drivers.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

bool is_intel_igc_pci_id(u16 vendor_id, u16 device_id) noexcept {
    if (vendor_id != 0x8086u) return false;
    switch (device_id) {
    case 0x15F2u: case 0x15F3u: // I225-LM / I225-V
    case 0x125Bu: case 0x125Cu: case 0x125Du: // I226-LM / I226-V / I226-IT
    case 0x3100u: case 0x5502u: // I225-K / I226-K
    case 0x10C9u:               // 82576 (QEMU -device igb)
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

constexpr usize kRegCtrl = 0x0000u;
constexpr usize kRegStatus = 0x0008u;
constexpr usize kRegImc = 0x150Cu;
constexpr usize kRegRctl = 0x0100u;
constexpr usize kRegTctl = 0x0400u;
constexpr usize kRegRal0 = 0x5400u;
constexpr usize kRegRah0 = 0x5404u;

constexpr usize kRegRdbal0 = 0xC000u;
constexpr usize kRegRdbah0 = 0xC004u;
constexpr usize kRegRdlen0 = 0xC008u;
constexpr usize kRegSrrctl0 = 0xC00Cu;
constexpr usize kRegRdh0 = 0xC010u;
constexpr usize kRegRdt0 = 0xC018u;
constexpr usize kRegRxdctl0 = 0xC028u;

constexpr usize kRegTdbal0 = 0xE000u;
constexpr usize kRegTdbah0 = 0xE004u;
constexpr usize kRegTdlen0 = 0xE008u;
constexpr usize kRegTdh0 = 0xE010u;
constexpr usize kRegTdt0 = 0xE018u;
constexpr usize kRegTxdctl0 = 0xE028u;

struct IgcLegacyRxDesc {
    u64 addr;
    u16 length;
    u16 checksum;
    u8 status;
    u8 errors;
    u16 special;
};

struct IgcLegacyTxDesc {
    u64 addr;
    u16 length;
    u8 cso;
    u8 cmd;
    u8 status;
    u8 css;
    u16 special;
};

} // namespace

bool IntelIgcDevice::is_link_up() const noexcept {
    if (!m_initialized || !m_mmio) return false;
    return (m_mmio->read32(kRegStatus) & 0x02u) != 0u;
}

Error IntelIgcDevice::init_mmio(PageBitmapAllocator& pages, GpuMmioIo& mmio, u16 /*device_id*/) noexcept {
    if (&mmio != &m_live_mmio) {
        shutdown();
    }
    m_mmio = &mmio;

    auto dma_r = DmaBuffer::alloc(pages, kDmaPages, 1u);
    if (dma_r.is_err()) {
        shutdown();
        return dma_r.error();
    }
    m_dma = keel::move(dma_r.value());
    mem_zero(m_dma.virt(), kPageSize);

    mmio.write32(kRegImc, 0xFFFFFFFFu);
    mmio.write32(kRegRctl, 0u);
    mmio.write32(kRegTctl, 0u);

    const u32 ral = mmio.read32(kRegRal0);
    const u32 rah = mmio.read32(kRegRah0);
    m_mac[0] = as<u8>(ral & 0xFFu);
    m_mac[1] = as<u8>((ral >> 8) & 0xFFu);
    m_mac[2] = as<u8>((ral >> 16) & 0xFFu);
    m_mac[3] = as<u8>((ral >> 24) & 0xFFu);
    m_mac[4] = as<u8>(rah & 0xFFu);
    m_mac[5] = as<u8>((rah >> 8) & 0xFFu);
    if (m_mac[0] == 0u && m_mac[1] == 0u && m_mac[2] == 0u && m_mac[3] == 0u) {
        m_mac = MacAddr{0x02u, 0x4Bu, 0x45u, 0x45u, 0x12u, 0x5Bu};
    }

    auto* rx = reinterpret_cast<IgcLegacyRxDesc*>(m_dma.virt() + kRxDescOff);
    auto* tx = reinterpret_cast<IgcLegacyTxDesc*>(m_dma.virt() + kTxDescOff);
    for (usize i = 0u; i < kRxDescCount; ++i) {
        rx[i].addr = m_dma.phys() + as<u64>(kRxBufsOff + i * kSlotBytes);
        rx[i].status = 0u;
    }
    for (usize i = 0u; i < kTxDescCount; ++i) {
        tx[i].addr = m_dma.phys() + as<u64>(kTxBufsOff + i * kSlotBytes);
        tx[i].status = 0x01u;
    }
    dma_wmb();

    const u64 rdb = m_dma.phys() + as<u64>(kRxDescOff);
    const u64 tdb = m_dma.phys() + as<u64>(kTxDescOff);
    mmio.write32(kRegRdbal0, as<u32>(rdb & 0xFFFFFFFFULL));
    mmio.write32(kRegRdbah0, as<u32>(rdb >> 32));
    mmio.write32(kRegRdlen0, as<u32>(kRxDescCount * sizeof(IgcLegacyRxDesc)));
    mmio.write32(kRegSrrctl0, 2u); // 2 KiB packet buffers, legacy descriptor
    mmio.write32(kRegRdh0, 0u);
    mmio.write32(kRegRxdctl0, 1u << 25); // ENABLE
    mmio.write32(kRegRdt0, as<u32>(kRxDescCount - 1u));

    mmio.write32(kRegTdbal0, as<u32>(tdb & 0xFFFFFFFFULL));
    mmio.write32(kRegTdbah0, as<u32>(tdb >> 32));
    mmio.write32(kRegTdlen0, as<u32>(kTxDescCount * sizeof(IgcLegacyTxDesc)));
    mmio.write32(kRegTdh0, 0u);
    mmio.write32(kRegTdt0, 0u);
    mmio.write32(kRegTxdctl0, 1u << 25); // ENABLE

    mmio.write32(kRegCtrl, mmio.read32(kRegCtrl) | (1u << 6)); // SLU
    mmio.write32(kRegRctl, (1u << 1) | (1u << 15) | (1u << 26));
    mmio.write32(kRegTctl, (1u << 1) | (1u << 3) | (0x10u << 4) | (0x40u << 12));

    m_rx_cur = 0u;
    m_tx_tail = 0u;
    m_initialized = true;
    return Error::ok();
}

#if defined(KEEL_FREESTANDING)
Error IntelIgcDevice::init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept {
    shutdown();
    if (!is_intel_igc_pci_id(dev.vendor_id, dev.device_id)) {
        return Error{ErrorCode::NotFound, 0};
    }
    if (!dev.bars[0].is_mmio || dev.bars[0].phys_addr == 0u || dev.bars[0].size < 0x10000u) {
        return Error{ErrorCode::NotFound, 0};
    }
    bus.enable_bus_master_mmio(dev.bdf);
    const usize span = as<usize>((dev.bars[0].size > 0x20000u) ? 0x20000u : dev.bars[0].size);
    auto r = mmu_map_mmio(dev.bars[0].phys_addr, span);
    if (r.is_err()) return r.error();
    m_mapped = static_cast<u8*>(r.value());
    m_mapped_bytes = span;
    m_live_mmio = LiveMmioIo(m_mapped, m_mapped_bytes);
    const Error e = init_mmio(pages, m_live_mmio, dev.device_id);
    if (e.is_err()) shutdown();
    return e;
}
#endif

void IntelIgcDevice::shutdown() noexcept {
    LockGuard<Mutex> tlk(m_tx_mu);
    LockGuard<Mutex> rlk(m_rx_mu);
    if (m_mmio && m_initialized) {
        m_mmio->write32(kRegRxdctl0, 0u);
        m_mmio->write32(kRegTxdctl0, 0u);
        m_mmio->write32(kRegRctl, 0u);
        m_mmio->write32(kRegTctl, 0u);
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
    m_initialized = false;
}

Error IntelIgcDevice::send_frame(ByteRef frame) noexcept {
    LockGuard<Mutex> lk(m_tx_mu);
    if (!m_initialized || !m_mmio || frame.empty() || frame.size() > 1536u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    auto* tx = reinterpret_cast<IgcLegacyTxDesc*>(m_dma.virt() + kTxDescOff);
    const usize idx = as<usize>(m_tx_tail) % kTxDescCount;
    if ((tx[idx].status & 0x01u) == 0u) {
        return Error{ErrorCode::WouldBlock, 0};
    }
    mem_copy(m_dma.virt() + kTxBufsOff + idx * kSlotBytes, frame.data(), frame.size());
    tx[idx].length = as<u16>(frame.size());
    tx[idx].cmd = 0x0Bu; // EOP | IFCS | RS
    tx[idx].status = 0u;
    dma_wmb();
    m_tx_tail = as<u32>((idx + 1u) % kTxDescCount);
    m_mmio->write32(kRegTdt0, m_tx_tail);
    return Error::ok();
}

usize IntelIgcDevice::poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept {
    LockGuard<Mutex> lk(m_rx_mu);
    if (!m_initialized || !m_mmio) return 0u;
    auto* rx = reinterpret_cast<IgcLegacyRxDesc*>(m_dma.virt() + kRxDescOff);
    usize delivered = 0u;
    for (usize i = 0u; i < kRxDescCount; ++i) {
        const usize idx = as<usize>(m_rx_cur);
        if ((rx[idx].status & 0x01u) == 0u) break;
        dma_rmb();
        const usize len = as<usize>(rx[idx].length);
        if (len > 0u && len <= kSlotBytes && (rx[idx].status & 0x02u) != 0u && rx[idx].errors == 0u) {
            on_frame(ByteRef(m_dma.virt() + kRxBufsOff + idx * kSlotBytes, len));
            ++delivered;
        }
        rx[idx].status = 0u;
        dma_wmb();
        m_mmio->write32(kRegRdt0, as<u32>(idx));
        m_rx_cur = as<u32>((idx + 1u) % kRxDescCount);
    }
    return delivered;
}

} // namespace keel::bare
