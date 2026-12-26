#include "keel/bare/nic_drivers.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

bool is_intel_e1000e_pci_id(u16 vendor_id, u16 device_id) noexcept {
    if (vendor_id != 0x8086u) return false;
    switch (device_id) {
    case 0x10D3u: // 82574L (also QEMU -device e1000e)
    case 0x153Au: case 0x153Bu: // I217-LM/V
    case 0x1559u: case 0x155Au: // I218-V/LM
    case 0x15A0u: case 0x15A1u: case 0x15A2u: case 0x15A3u: // I218-LM/V (2/3)
    case 0x156Fu: case 0x1570u: // I219-LM/V (1)
    case 0x15B7u: case 0x15B8u: case 0x15B9u: case 0x15BBu: case 0x15BCu: case 0x15BDu: case 0x15BEu: // I219 (2-5)
    case 0x15D6u: case 0x15D7u: case 0x15D8u: case 0x15E3u: // I219 (3-6)
    case 0x0D4Cu: case 0x0D4Du: case 0x0D4Eu: case 0x0D4Fu: case 0x0D53u: case 0x0D55u: // I219 (10-14)
    case 0x1A1Cu: case 0x1A1Du: case 0x1A1Eu: case 0x1A1Fu: // I219 (16-17)
    case 0x550Au: case 0x550Bu: case 0x550Cu: case 0x550Du: case 0x550Eu: case 0x550Fu: // I219 (20-22)
    case 0x57A0u: case 0x57A1u: // I219 (23-24)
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
constexpr usize kRegIcr = 0x00C0u;
constexpr usize kRegImc = 0x00D8u;
constexpr usize kRegRctl = 0x0100u;
constexpr usize kRegTctl = 0x0400u;
constexpr usize kRegTipg = 0x0410u;
constexpr usize kRegExtcnfCtrl = 0x0F00u;
constexpr usize kRegRdbal = 0x2800u;
constexpr usize kRegRdbah = 0x2804u;
constexpr usize kRegRdlen = 0x2808u;
constexpr usize kRegRdh = 0x2810u;
constexpr usize kRegRdt = 0x2818u;
constexpr usize kRegTdbal = 0x3800u;
constexpr usize kRegTdbah = 0x3804u;
constexpr usize kRegTdlen = 0x3808u;
constexpr usize kRegTdh = 0x3810u;
constexpr usize kRegTdt = 0x3818u;
constexpr usize kRegRxcsum = 0x5000u;
constexpr usize kRegRfctl = 0x5008u;
constexpr usize kRegMta = 0x5200u;
constexpr usize kRegRal0 = 0x5400u;
constexpr usize kRegRah0 = 0x5404u;

struct E1000eRxDesc {
    u64 addr;
    u16 length;
    u16 checksum;
    u8 status;
    u8 errors;
    u16 special;
};
static_assert(sizeof(E1000eRxDesc) == 16u, "E1000eRxDesc must be 16 bytes");

struct E1000eTxDesc {
    u64 addr;
    u16 length;
    u8 cso;
    u8 cmd;
    u8 status;
    u8 css;
    u16 special;
};
static_assert(sizeof(E1000eTxDesc) == 16u, "E1000eTxDesc must be 16 bytes");

} // namespace

bool IntelE1000eDevice::acquire_swflag() noexcept {
    if (!m_mmio) return false;
    for (u32 i = 0u; i < 100u; ++i) {
        const u32 v = m_mmio->read32(kRegExtcnfCtrl);
        m_mmio->write32(kRegExtcnfCtrl, v | (1u << 5));
        if ((m_mmio->read32(kRegExtcnfCtrl) & (1u << 5)) != 0u) {
            return true;
        }
        m_mmio->udelay(100u);
    }
    return false;
}

void IntelE1000eDevice::release_swflag() noexcept {
    if (!m_mmio) return;
    const u32 v = m_mmio->read32(kRegExtcnfCtrl);
    m_mmio->write32(kRegExtcnfCtrl, v & ~(1u << 5));
}

bool IntelE1000eDevice::is_link_up() const noexcept {
    if (!m_initialized || !m_mmio) return false;
    return (m_mmio->read32(kRegStatus) & 0x02u) != 0u;
}

Error IntelE1000eDevice::init_mmio(PageBitmapAllocator& pages, GpuMmioIo& mmio, u16 /*device_id*/) noexcept {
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

    const bool got_sw = acquire_swflag();
    mmio.write32(kRegImc, 0xFFFFFFFFu);
    keel::discard(mmio.read32(kRegIcr));
    mmio.write32(kRegRctl, 0u);
    mmio.write32(kRegTctl, 0u);
    mmio.write32(kRegRxcsum, 0u);
    mmio.write32(kRegRfctl, 0u);

    // Read MAC from RAL0/RAH0 (preserved by UEFI/PXE/ME).
    const u32 ral = mmio.read32(kRegRal0);
    const u32 rah = mmio.read32(kRegRah0);
    m_mac[0] = as<u8>(ral & 0xFFu);
    m_mac[1] = as<u8>((ral >> 8) & 0xFFu);
    m_mac[2] = as<u8>((ral >> 16) & 0xFFu);
    m_mac[3] = as<u8>((ral >> 24) & 0xFFu);
    m_mac[4] = as<u8>(rah & 0xFFu);
    m_mac[5] = as<u8>((rah >> 8) & 0xFFu);

    // Fallback locally-administered MAC if RAL0 is empty in synthetic fixtures.
    if (m_mac[0] == 0u && m_mac[1] == 0u && m_mac[2] == 0u && m_mac[3] == 0u) {
        m_mac = MacAddr{0x02u, 0x4Bu, 0x45u, 0x45u, 0x10u, 0xD3u};
    }
    const u32 nral = as<u32>(m_mac[0]) | (as<u32>(m_mac[1]) << 8) | (as<u32>(m_mac[2]) << 16) | (as<u32>(m_mac[3]) << 24);
    const u32 nrah = as<u32>(m_mac[4]) | (as<u32>(m_mac[5]) << 8) | (1u << 31); // Address Valid
    mmio.write32(kRegRal0, nral);
    mmio.write32(kRegRah0, nrah);
    for (usize i = 0u; i < 128u; ++i) {
        mmio.write32(kRegMta + i * 4u, 0u);
    }

    auto* rx = reinterpret_cast<E1000eRxDesc*>(m_dma.virt() + kRxDescOff);
    auto* tx = reinterpret_cast<E1000eTxDesc*>(m_dma.virt() + kTxDescOff);
    for (usize i = 0u; i < kRxDescCount; ++i) {
        rx[i].addr = m_dma.phys() + as<u64>(kRxBufsOff + i * kSlotBytes);
        rx[i].status = 0u;
    }
    for (usize i = 0u; i < kTxDescCount; ++i) {
        tx[i].addr = m_dma.phys() + as<u64>(kTxBufsOff + i * kSlotBytes);
        tx[i].status = 0x01u; // DD
    }
    dma_wmb();

    const u64 rdb = m_dma.phys() + as<u64>(kRxDescOff);
    const u64 tdb = m_dma.phys() + as<u64>(kTxDescOff);
    mmio.write32(kRegRdbal, as<u32>(rdb & 0xFFFFFFFFULL));
    mmio.write32(kRegRdbah, as<u32>(rdb >> 32));
    mmio.write32(kRegRdlen, as<u32>(kRxDescCount * sizeof(E1000eRxDesc)));
    mmio.write32(kRegRdh, 0u);
    mmio.write32(kRegRdt, as<u32>(kRxDescCount - 1u));

    mmio.write32(kRegTdbal, as<u32>(tdb & 0xFFFFFFFFULL));
    mmio.write32(kRegTdbah, as<u32>(tdb >> 32));
    mmio.write32(kRegTdlen, as<u32>(kTxDescCount * sizeof(E1000eTxDesc)));
    mmio.write32(kRegTdh, 0u);
    mmio.write32(kRegTdt, 0u);
    mmio.write32(kRegTipg, 0x0060200Au);

    u32 ctrl = mmio.read32(kRegCtrl);
    ctrl |= (1u << 6) | (1u << 5); // SLU | ASDE
    ctrl &= ~((1u << 3) | (1u << 31)); // Clear LRST | PHY_RST
    mmio.write32(kRegCtrl, ctrl);
    mmio.write32(kRegRctl, (1u << 1) | (1u << 15) | (1u << 26)); // EN | BAM | SECRC
    mmio.write32(kRegTctl, (1u << 1) | (1u << 3) | (0x10u << 4) | (0x40u << 12)); // EN | PSP | CT | COLD

    if (got_sw) release_swflag();

    m_rx_cur = 0u;
    m_tx_tail = 0u;
    m_initialized = true;
    return Error::ok();
}

#if defined(KEEL_FREESTANDING)
Error IntelE1000eDevice::init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept {
    shutdown();
    if (!is_intel_e1000e_pci_id(dev.vendor_id, dev.device_id)) {
        return Error{ErrorCode::NotFound, 0};
    }
    if (!dev.bars[0].is_mmio || dev.bars[0].phys_addr == 0u || dev.bars[0].size < 0x8000u) {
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

void IntelE1000eDevice::shutdown() noexcept {
    LockGuard<Mutex> tlk(m_tx_mu);
    LockGuard<Mutex> rlk(m_rx_mu);
    if (m_mmio && m_initialized) {
        m_mmio->write32(kRegRctl, 0u);
        m_mmio->write32(kRegTctl, 0u);
        m_mmio->write32(kRegImc, 0xFFFFFFFFu);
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

Error IntelE1000eDevice::send_frame(ByteRef frame) noexcept {
    LockGuard<Mutex> lk(m_tx_mu);
    if (!m_initialized || !m_mmio || frame.empty() || frame.size() > 1536u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    auto* tx = reinterpret_cast<E1000eTxDesc*>(m_dma.virt() + kTxDescOff);
    const usize idx = as<usize>(m_tx_tail) % kTxDescCount;
    bool ready = false;
    for (u32 spin = 0u; spin < 200000u; ++spin) {
        if ((static_cast<const volatile u8*>(&tx[idx].status)[0] & 0x01u) != 0u) {
            ready = true;
            break;
        }
        cpu_relax();
    }
    if (!ready) {
        return Error{ErrorCode::WouldBlock, 0};
    }
    mem_copy(m_dma.virt() + kTxBufsOff + idx * kSlotBytes, frame.data(), frame.size());
    tx[idx].length = as<u16>(frame.size());
    tx[idx].cso = 0u;
    tx[idx].cmd = 0x0Bu; // EOP | IFCS | RS
    tx[idx].status = 0u;
    tx[idx].css = 0u;
    tx[idx].special = 0u;
    dma_wmb();
    m_tx_tail = as<u32>((idx + 1u) % kTxDescCount);
    m_mmio->write32(kRegTdt, m_tx_tail);
    return Error::ok();
}

usize IntelE1000eDevice::poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept {
    LockGuard<Mutex> lk(m_rx_mu);
    if (!m_initialized || !m_mmio) return 0u;
    auto* rx = reinterpret_cast<E1000eRxDesc*>(m_dma.virt() + kRxDescOff);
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
        m_mmio->write32(kRegRdt, as<u32>(idx));
        m_rx_cur = as<u32>((idx + 1u) % kRxDescCount);
    }
    return delivered;
}

} // namespace keel::bare
