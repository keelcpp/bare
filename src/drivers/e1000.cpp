#include "keel/bare/e1000.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING)

namespace {

constexpr usize kRxDescCount = 32u;
constexpr usize kTxDescCount = 16u;
constexpr usize kSlotBytes = 2048u;
constexpr usize kMaxEthFrame = 1536u;

// DMA Layout (25 pages = 100 KiB):
//   Page 0: 32 x 16B RX descriptors @ 0 (512B), 16 x 16B TX descriptors @ 1024 (256B)
//   Pages 1..16: 32 x 2048B RX buffers
//   Pages 17..24: 16 x 2048B TX buffers
constexpr usize kDmaPages = 25u;
constexpr usize kRxDescOff = 0u;
constexpr usize kTxDescOff = 1024u;
constexpr usize kRxBufsOff = 1u * kPageSize;
constexpr usize kTxBufsOff = 17u * kPageSize;

// Register offsets.
constexpr usize kRegCtrl = 0x0000u;
constexpr usize kRegEerd = 0x0014u;
constexpr usize kRegIcr = 0x00C0u;
constexpr usize kRegImc = 0x00D8u;
constexpr usize kRegRctl = 0x0100u;
constexpr usize kRegTctl = 0x0400u;
constexpr usize kRegTipg = 0x0410u;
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
constexpr usize kRegMta = 0x5200u;
constexpr usize kRegRal0 = 0x5400u;
constexpr usize kRegRah0 = 0x5404u;

struct E1000RxDesc {
    u64 addr;
    u16 length;
    u16 checksum;
    u8 status;
    u8 errors;
    u16 special;
};
static_assert(sizeof(E1000RxDesc) == 16u, "E1000RxDesc must be 16 bytes");

struct E1000TxDesc {
    u64 addr;
    u16 length;
    u8 cso;
    u8 cmd;
    u8 status;
    u8 css;
    u16 special;
};
static_assert(sizeof(E1000TxDesc) == 16u, "E1000TxDesc must be 16 bytes");

[[nodiscard]] bool is_valid_mac(const MacAddr& m) noexcept {
    bool all_zero = true;
    bool all_ff = true;
    for (usize i = 0u; i < 6u; ++i) {
        if (m[i] != 0x00u) all_zero = false;
        if (m[i] != 0xFFu) all_ff = false;
    }
    return !all_zero && !all_ff;
}

} // namespace

E1000Device::~E1000Device() noexcept {
    shutdown();
}

u32 E1000Device::reg32(usize off) const noexcept {
    return *reinterpret_cast<const volatile u32*>(m_mmio + off);
}

bool E1000Device::is_link_up() const noexcept {
    if (!m_mmio || !m_initialized) return false;
    return (reg32(0x0008u) & 0x02u) != 0u;
}

void E1000Device::write_reg32(usize off, u32 val) const noexcept {
    *reinterpret_cast<volatile u32*>(m_mmio + off) = val;
}

bool E1000Device::read_eeprom_word(u16 word_addr, bool is_e1000e, u16& out) const noexcept {
    auto try_eerd = [&](bool e1000e_fmt) noexcept -> bool {
        if (e1000e_fmt) {
            write_reg32(kRegEerd, (as<u32>(word_addr) << 2) | 1u);
            for (u32 i = 0u; i < 20000u; ++i) {
                const u32 v = reg32(kRegEerd);
                if ((v & (1u << 1)) != 0u) {
                    out = as<u16>(v >> 16);
                    return true;
                }
                cpu_relax();
            }
            return false;
        }
        write_reg32(kRegEerd, (as<u32>(word_addr) << 8) | 1u);
        for (u32 i = 0u; i < 20000u; ++i) {
            const u32 v = reg32(kRegEerd);
            if ((v & (1u << 4)) != 0u) {
                out = as<u16>(v >> 16);
                return true;
            }
            cpu_relax();
        }
        return false;
    };
    return try_eerd(is_e1000e) || try_eerd(!is_e1000e);
}

void E1000Device::shutdown() noexcept {
    LockGuard<Mutex> tx_lk(m_tx_mu);
    LockGuard<Mutex> rx_lk(m_rx_mu);
    if (m_mmio && m_initialized) {
        write_reg32(kRegRctl, 0u);
        write_reg32(kRegTctl, 0u);
        write_reg32(kRegImc, 0xFFFFFFFFu);
        keel::discard(reg32(kRegIcr));
    }
    m_dma.reset();
    m_mmio = nullptr;
    m_rx_cur = 0u;
    m_tx_tail = 0u;
    m_rx_discard_until_eop = false;
    m_initialized = false;
}

Error E1000Device::init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept {
    shutdown();
    LockGuard<Mutex> tx_lk(m_tx_mu);
    LockGuard<Mutex> rx_lk(m_rx_mu);

    const bool known_id = (dev.device_id == 0x100Eu || dev.device_id == 0x100Fu ||
                           dev.device_id == 0x1004u || dev.device_id == 0x100Cu ||
                           dev.device_id == 0x100Du || dev.device_id == 0x107Cu ||
                           dev.device_id == 0x10D3u);
    if (dev.vendor_id != 0x8086u || !known_id) {
        return Error{ErrorCode::NotFound, 0};
    }
    if (!dev.bars[0].is_mmio || dev.bars[0].phys_addr == 0u || dev.bars[0].size < 0x4000u) {
        return Error{ErrorCode::IoError, 0};
    }

    bus.enable_bus_master_mmio(dev.bdf);

    const usize map_len = (dev.bars[0].size > 0x20000ULL) ? 0x20000u : as<usize>(dev.bars[0].size);
    auto map_res = mmu_map_mmio(dev.bars[0].phys_addr, map_len);
    if (map_res.is_err()) {
        return map_res.error();
    }
    m_mmio = static_cast<u8*>(map_res.value());

    // Mask interrupts & perform software reset.
    write_reg32(kRegImc, 0xFFFFFFFFu);
    keel::discard(reg32(kRegIcr));
    write_reg32(kRegCtrl, reg32(kRegCtrl) | (1u << 26));
    // Per Intel SDM, allow EEPROM autoload and PCIe settle before polling registers.
    sleep_us(5000u);
    for (u32 i = 0u; i < 1000000u; ++i) {
        if ((reg32(kRegCtrl) & (1u << 26)) == 0u) break;
        cpu_relax();
    }
    write_reg32(kRegImc, 0xFFFFFFFFu);
    keel::discard(reg32(kRegIcr));

    // Set Link Up (SLU) | Auto-Speed Detection Enable (ASDE); clear LRST and PHY_RST.
    u32 ctrl = reg32(kRegCtrl);
    ctrl |= (1u << 6) | (1u << 5);
    ctrl &= ~((1u << 3) | (1u << 31));
    write_reg32(kRegCtrl, ctrl);

    // Read MAC from RAL0/RAH0 first, falling back to EEPROM.
    MacAddr mac{};
    const u32 ral0 = reg32(kRegRal0);
    const u32 rah0 = reg32(kRegRah0);
    mac[0] = as<u8>(ral0 & 0xFFu);
    mac[1] = as<u8>((ral0 >> 8) & 0xFFu);
    mac[2] = as<u8>((ral0 >> 16) & 0xFFu);
    mac[3] = as<u8>((ral0 >> 24) & 0xFFu);
    mac[4] = as<u8>(rah0 & 0xFFu);
    mac[5] = as<u8>((rah0 >> 8) & 0xFFu);

    if (!is_valid_mac(mac)) {
        const bool is_e1000e = (dev.device_id == 0x10D3u);
        u16 w0 = 0u, w1 = 0u, w2 = 0u;
        if (!read_eeprom_word(0u, is_e1000e, w0) ||
            !read_eeprom_word(1u, is_e1000e, w1) ||
            !read_eeprom_word(2u, is_e1000e, w2)) {
            m_mmio = nullptr;
            return Error{ErrorCode::IoError, 0};
        }
        mac[0] = as<u8>(w0 & 0xFFu);
        mac[1] = as<u8>(w0 >> 8);
        mac[2] = as<u8>(w1 & 0xFFu);
        mac[3] = as<u8>(w1 >> 8);
        mac[4] = as<u8>(w2 & 0xFFu);
        mac[5] = as<u8>(w2 >> 8);
    }

    const u32 new_ral = as<u32>(mac[0]) | (as<u32>(mac[1]) << 8) |
                        (as<u32>(mac[2]) << 16) | (as<u32>(mac[3]) << 24);
    const u32 new_rah = as<u32>(mac[4]) | (as<u32>(mac[5]) << 8) | (1u << 31); // Address Valid
    write_reg32(kRegRal0, new_ral);
    write_reg32(kRegRah0, new_rah);

    // Clear Multicast Table Array.
    for (usize i = 0u; i < 128u; ++i) {
        write_reg32(kRegMta + i * 4u, 0u);
    }

    auto dma_res = DmaBuffer::alloc(pages, kDmaPages, 1u);
    if (dma_res.is_err()) {
        m_mmio = nullptr;
        return dma_res.error();
    }
    m_dma = keel::move(dma_res.value());

    u8* base = m_dma.virt();
    const u64 base_pa = m_dma.phys();
    auto* rx_descs = reinterpret_cast<E1000RxDesc*>(base + kRxDescOff);
    auto* tx_descs = reinterpret_cast<E1000TxDesc*>(base + kTxDescOff);

    for (usize i = 0u; i < kRxDescCount; ++i) {
        rx_descs[i] = E1000RxDesc{};
        rx_descs[i].addr = base_pa + as<u64>(kRxBufsOff + i * kSlotBytes);
    }
    for (usize i = 0u; i < kTxDescCount; ++i) {
        tx_descs[i] = E1000TxDesc{};
        tx_descs[i].addr = base_pa + as<u64>(kTxBufsOff + i * kSlotBytes);
        tx_descs[i].status = 1u; // DD (Descriptor Done)
    }
    dma_wmb();

    // Configure RX ring.
    const u64 rx_pa = base_pa + as<u64>(kRxDescOff);
    write_reg32(kRegRdbal, as<u32>(rx_pa & 0xFFFFFFFFULL));
    write_reg32(kRegRdbah, as<u32>(rx_pa >> 32));
    write_reg32(kRegRdlen, as<u32>(kRxDescCount * sizeof(E1000RxDesc)));
    write_reg32(kRegRdh, 0u);
    write_reg32(kRegRdt, as<u32>(kRxDescCount - 1u));
    // RCTL: EN | BAM | SECRC (2048 B buffer size)
    write_reg32(kRegRctl, (1u << 1) | (1u << 15) | (1u << 26));

    // Configure TX ring.
    const u64 tx_pa = base_pa + as<u64>(kTxDescOff);
    write_reg32(kRegTdbal, as<u32>(tx_pa & 0xFFFFFFFFULL));
    write_reg32(kRegTdbah, as<u32>(tx_pa >> 32));
    write_reg32(kRegTdlen, as<u32>(kTxDescCount * sizeof(E1000TxDesc)));
    write_reg32(kRegTdh, 0u);
    write_reg32(kRegTdt, 0u);
    write_reg32(kRegTipg, 0x0060200Au);
    // TCTL: EN | PSP | CT(15) | COLD(64)
    write_reg32(kRegTctl, (1u << 1) | (1u << 3) | (15u << 4) | (64u << 12));

    m_mac = mac;
    m_rx_cur = 0u;
    m_tx_tail = 0u;
    m_rx_discard_until_eop = false;
    m_initialized = true;
    return Error::ok();
}

Error E1000Device::send_frame(ByteRef frame) noexcept {
    if (frame.size() < 14u || frame.size() > 1522u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> tx_lk(m_tx_mu);
    if (!m_initialized || !m_mmio || !m_dma.is_valid()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    u8* base = m_dma.virt();
    auto* tx_descs = reinterpret_cast<E1000TxDesc*>(base + kTxDescOff);
    const u32 idx = m_tx_tail;
    E1000TxDesc& d = tx_descs[idx];

    u64 wait_spins = 0u;
    while ((*static_cast<const volatile u8*>(&d.status) & 1u) == 0u) {
        cpu_relax();
        if (++wait_spins > 50000000ULL) {
            return Error{ErrorCode::TimedOut, 0};
        }
    }

    u8* tx_buf = base + kTxBufsOff + as<usize>(idx) * kSlotBytes;
    mem_copy(tx_buf, frame.data(), frame.size());
    d.addr = m_dma.phys() + as<u64>(kTxBufsOff + as<usize>(idx) * kSlotBytes);
    d.length = as<u16>(frame.size());
    d.cso = 0u;
    d.cmd = 0x0Bu; // EOP | IFCS | RS
    d.status = 0u;
    d.css = 0u;
    d.special = 0u;
    dma_wmb();

    m_tx_tail = (idx + 1u) % as<u32>(kTxDescCount);
    write_reg32(kRegTdt, m_tx_tail);

    u64 spins = 0u;
    while ((*static_cast<const volatile u8*>(&d.status) & 1u) == 0u) {
        cpu_relax();
        if (++spins > 50000000ULL) {
            return Error{ErrorCode::TimedOut, 0};
        }
    }
    dma_rmb();
    return Error::ok();
}

usize E1000Device::poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept {
    usize delivered = 0u;
    u8 pkt[kMaxEthFrame]{};
    for (usize step = 0u; step < kRxDescCount; ++step) {
        usize pkt_len = 0u;
        bool got_frame = false;
        {
            LockGuard<Mutex> rx_lk(m_rx_mu);
            if (!m_initialized || !m_mmio || !m_dma.is_valid()) {
                break;
            }
            u8* base = m_dma.virt();
            auto* rx_descs = reinterpret_cast<E1000RxDesc*>(base + kRxDescOff);
            const u32 cur = m_rx_cur;
            E1000RxDesc& d = rx_descs[cur];
            const u8 status = *static_cast<const volatile u8*>(&d.status);
            if ((status & 1u) == 0u) {
                break;
            }
            dma_rmb();
            const u8 errors = d.errors;
            const u16 len = d.length;
            const bool is_eop = (status & 2u) != 0u;
            if (m_rx_discard_until_eop) {
                if (is_eop) {
                    m_rx_discard_until_eop = false;
                }
            } else if (!is_eop) {
                // Multi-descriptor jumbo frame (> 2048 B): discard head and tail chunks until EOP.
                m_rx_discard_until_eop = true;
            } else if (errors == 0u && len >= 14u && as<usize>(len) <= kMaxEthFrame) {
                pkt_len = as<usize>(len);
                const u8* rx_buf = base + kRxBufsOff + as<usize>(cur) * kSlotBytes;
                mem_copy(pkt, rx_buf, pkt_len);
                got_frame = true;
            }
            d.status = 0u;
            d.errors = 0u;
            d.length = 0u;
            dma_wmb();
            write_reg32(kRegRdt, cur);
            m_rx_cur = (cur + 1u) % as<u32>(kRxDescCount);
        }
        if (got_frame && pkt_len >= 14u) {
            if (on_frame) {
                on_frame(ByteRef(pkt, pkt_len));
            }
            ++delivered;
        }
    }
    return delivered;
}

#else // !KEEL_FREESTANDING

E1000Device::~E1000Device() noexcept = default;
void E1000Device::shutdown() noexcept {}
Error E1000Device::send_frame(ByteRef) noexcept { return Error{ErrorCode::NotSupported, 0}; }
usize E1000Device::poll_rx(FunctionRef<void(ByteRef)>) noexcept { return 0u; }

#endif // KEEL_FREESTANDING

} // namespace keel::bare
