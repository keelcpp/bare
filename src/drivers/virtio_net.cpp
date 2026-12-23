#include "keel/bare/virtio_net.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/bare/random.h"
#include "keel/memory.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING)

namespace {

constexpr u32 kVirtioMagic = 0x74726976u; // "virt"
constexpr u32 kVirtioNetDeviceId = 1u;
constexpr u16 kQueueSize = 16u;

constexpr u16 kDescFlagWrite = 2u;

constexpr u8 kStatusAcknowledge = 1u;
constexpr u8 kStatusDriver = 2u;
constexpr u8 kStatusDriverOk = 4u;
constexpr u8 kStatusFeaturesOk = 8u;

constexpr u32 kNetFeatureMac = 1u << 5;

constexpr usize kRxSlotBytes = 2048u;
constexpr usize kMaxEthFrame = 1536u;

// DMA Layout (13 pages = 52 KiB):
//   Page 0: RX desc + avail
//   Page 1: RX used
//   Page 2: TX desc + avail
//   Page 3: TX used
//   Pages 4..11: 16 x 2048 B RX slot buffers
//   Page 12: TX bounce buffer (12 B virtio_net_hdr + up to 1536 B Ethernet frame)
constexpr usize kDmaPages = 13u;
constexpr usize kRxDescOff = 0u * kPageSize;
constexpr usize kRxAvailOff = kRxDescOff + 16u * kQueueSize;
constexpr usize kRxUsedOff = 1u * kPageSize;
constexpr usize kTxDescOff = 2u * kPageSize;
constexpr usize kTxAvailOff = kTxDescOff + 16u * kQueueSize;
constexpr usize kTxUsedOff = 3u * kPageSize;
constexpr usize kRxBufsOff = 4u * kPageSize;
constexpr usize kTxBufOff = 12u * kPageSize;

struct VirtqDesc {
    u64 addr;
    u32 len;
    u16 flags;
    u16 next;
};

struct VirtqAvail {
    u16 flags;
    u16 idx;
    u16 ring[kQueueSize];
    u16 used_event;
};

struct VirtqUsedElem {
    u32 id;
    u32 len;
};

struct VirtqUsed {
    u16 flags;
    u16 idx;
    VirtqUsedElem ring[kQueueSize];
    u16 avail_event;
};

static_assert(sizeof(VirtqDesc) == 16u, "VirtqDesc must be 16 bytes");
static_assert(sizeof(VirtqDesc) * kQueueSize + sizeof(VirtqAvail) <= kPageSize, "desc+avail must fit in 1 page");
static_assert(sizeof(VirtqUsed) <= kPageSize, "used ring must fit in 1 page");
static_assert(kRxSlotBytes * kQueueSize == 8u * kPageSize, "RX slots must occupy pages 4..11");

[[nodiscard]] inline u32 mmio_read32(const u8* base, usize off) noexcept {
    return *reinterpret_cast<const volatile u32*>(base + off);
}

inline void mmio_write32(u8* base, usize off, u32 val) noexcept {
    *reinterpret_cast<volatile u32*>(base + off) = val;
}

[[nodiscard]] inline u16 mmio_read16(const u8* base, usize off) noexcept {
    return *reinterpret_cast<const volatile u16*>(base + off);
}

inline void mmio_write16(u8* base, usize off, u16 val) noexcept {
    *reinterpret_cast<volatile u16*>(base + off) = val;
}

[[nodiscard]] inline u8 mmio_read8(const u8* base, usize off) noexcept {
    return *reinterpret_cast<const volatile u8*>(base + off);
}

inline void mmio_write8(u8* base, usize off, u8 val) noexcept {
    *reinterpret_cast<volatile u8*>(base + off) = val;
}

void generate_fallback_mac(MacAddr& mac) noexcept {
    mac[0] = 0x02u;
    mac[1] = 0x4Bu;
    mac[2] = 0x45u;
    mac[3] = 0x45u;
    mac[4] = 0x4Cu;
    u8 rnd = 0x10u;
    keel::discard(hw_random_bytes(MutByteRef(&rnd, 1u)));
    mac[5] = rnd;
}

void populate_rx_ring(DmaBuffer& dma, u16 qsize) noexcept {
    u8* base = dma.virt();
    auto* rx_desc = reinterpret_cast<VirtqDesc*>(base + kRxDescOff);
    auto* rx_avail = reinterpret_cast<VirtqAvail*>(base + kRxAvailOff);
    const u64 base_pa = dma.phys();
    for (u16 i = 0u; i < qsize; ++i) {
        rx_desc[i] = VirtqDesc{
            base_pa + as<u64>(kRxBufsOff + as<usize>(i) * kRxSlotBytes),
            as<u32>(kRxSlotBytes),
            kDescFlagWrite,
            0u,
        };
        rx_avail->ring[i] = i;
    }
    dma_wmb();
    rx_avail->idx = qsize;
    dma_mb();
}

} // namespace

VirtioNetDevice::~VirtioNetDevice() noexcept {
    shutdown();
}

void VirtioNetDevice::shutdown() noexcept {
    LockGuard<Mutex> tx_lk(m_tx_mu);
    LockGuard<Mutex> rx_lk(m_rx_mu);
    if (m_transport == Transport::MmioV1 || m_transport == Transport::MmioV2) {
        if (m_mmio_base) {
            mmio_write32(m_mmio_base, 0x070u, 0u);
        }
    } else if (m_transport == Transport::PciModern) {
        if (m_pci_common) {
            mmio_write8(m_pci_common, 0x14u, 0u);
        }
    }
    m_dma.reset();
    m_mmio_base = nullptr;
    m_pci_common = nullptr;
    m_pci_notify = nullptr;
    m_pci_isr = nullptr;
    m_pci_device = nullptr;
    m_pci_notify_len = 0u;
    m_pci_notify_mult = 0u;
    m_rx_notify_off = 0u;
    m_tx_notify_off = 0u;
    m_rx_qsize = kQueueSize;
    m_tx_qsize = kQueueSize;
    m_rx_avail_idx = 0u;
    m_rx_last_used = 0u;
    m_tx_avail_idx = 0u;
    m_tx_last_used = 0u;
    m_transport = Transport::None;
}

void VirtioNetDevice::notify_queue(u16 q_idx) noexcept {
    if (m_transport == Transport::MmioV1 || m_transport == Transport::MmioV2) {
        mmio_write32(m_mmio_base, 0x050u, q_idx);
    } else if (m_transport == Transport::PciModern) {
        const u16 q_off = (q_idx == 0u) ? m_rx_notify_off : m_tx_notify_off;
        const usize off = as<usize>(q_off) * as<usize>(m_pci_notify_mult);
        if (off + 2u <= m_pci_notify_len) {
            mmio_write16(m_pci_notify, off, q_idx);
        }
    }
}

Error VirtioNetDevice::init_mmio(PageBitmapAllocator& pages, u64 mmio_phys) noexcept {
    shutdown();
    LockGuard<Mutex> tx_lk(m_tx_mu);
    LockGuard<Mutex> rx_lk(m_rx_mu);

    auto map_res = mmu_map_mmio(mmio_phys, kPageSize);
    if (map_res.is_err()) {
        return map_res.error();
    }
    u8* base = static_cast<u8*>(map_res.value());
    if (mmio_read32(base, 0x000u) != kVirtioMagic) {
        return Error{ErrorCode::NotFound, 0};
    }
    const u32 ver = mmio_read32(base, 0x004u);
    const u32 dev_id = mmio_read32(base, 0x008u);
    if (dev_id != kVirtioNetDeviceId || (ver != 1u && ver != 2u)) {
        return Error{ErrorCode::NotFound, 0};
    }

    auto dma_res = DmaBuffer::alloc(pages, kDmaPages, 1u);
    if (dma_res.is_err()) {
        return dma_res.error();
    }
    DmaBuffer dma = keel::move(dma_res.value());

    mmio_write32(base, 0x070u, 0u);
    mmio_write32(base, 0x070u, kStatusAcknowledge);
    mmio_write32(base, 0x070u, kStatusAcknowledge | kStatusDriver);

    bool has_mac = false;
    usize net_hdr_len = 12u;
    if (ver == 1u) {
        net_hdr_len = 10u;
        mmio_write32(base, 0x028u, as<u32>(kPageSize)); // GuestPageSize
        mmio_write32(base, 0x014u, 0u);
        const u32 dev_feat0 = mmio_read32(base, 0x010u);
        u32 drv_feat0 = 0u;
        if ((dev_feat0 & kNetFeatureMac) != 0u) {
            drv_feat0 |= kNetFeatureMac;
            has_mac = true;
        }
        mmio_write32(base, 0x024u, 0u);
        mmio_write32(base, 0x020u, drv_feat0);
    } else {
        net_hdr_len = 12u;
        mmio_write32(base, 0x014u, 0u);
        const u32 dev_feat0 = mmio_read32(base, 0x010u);
        mmio_write32(base, 0x014u, 1u);
        const u32 dev_feat1 = mmio_read32(base, 0x010u);
        if ((dev_feat1 & 1u) == 0u) {
            mmio_write32(base, 0x070u, 0u);
            return Error{ErrorCode::NotSupported, 0};
        }
        u32 drv_feat0 = 0u;
        if ((dev_feat0 & kNetFeatureMac) != 0u) {
            drv_feat0 |= kNetFeatureMac;
            has_mac = true;
        }
        mmio_write32(base, 0x024u, 0u);
        mmio_write32(base, 0x020u, drv_feat0);
        mmio_write32(base, 0x024u, 1u);
        mmio_write32(base, 0x020u, 1u); // VIRTIO_F_VERSION_1

        mmio_write32(base, 0x070u, kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk);
        if ((mmio_read32(base, 0x070u) & kStatusFeaturesOk) == 0u) {
            mmio_write32(base, 0x070u, 0u);
            return Error{ErrorCode::NotSupported, 0};
        }
    }

    auto setup_queue = [&](u32 q_idx, usize desc_off, usize avail_off, usize used_off, u16& out_qsize) noexcept -> Error {
        mmio_write32(base, 0x030u, q_idx);
        const u32 max_q = mmio_read32(base, 0x034u);
        if (max_q == 0u) {
            return Error{ErrorCode::IoError, 0};
        }
        const u16 qsz = (max_q < as<u32>(kQueueSize)) ? as<u16>(max_q) : kQueueSize;
        mmio_write32(base, 0x038u, qsz);
        const u64 desc_pa = dma.phys() + as<u64>(desc_off);
        const u64 avail_pa = dma.phys() + as<u64>(avail_off);
        const u64 used_pa = dma.phys() + as<u64>(used_off);
        if (ver == 1u) {
            mmio_write32(base, 0x03Cu, as<u32>(kPageSize));
            mmio_write32(base, 0x040u, as<u32>(desc_pa >> 12));
        } else {
            mmio_write32(base, 0x080u, as<u32>(desc_pa & 0xFFFFFFFFULL));
            mmio_write32(base, 0x084u, as<u32>(desc_pa >> 32));
            mmio_write32(base, 0x090u, as<u32>(avail_pa & 0xFFFFFFFFULL));
            mmio_write32(base, 0x094u, as<u32>(avail_pa >> 32));
            mmio_write32(base, 0x0A0u, as<u32>(used_pa & 0xFFFFFFFFULL));
            mmio_write32(base, 0x0A4u, as<u32>(used_pa >> 32));
            mmio_write32(base, 0x044u, 1u);
        }
        out_qsize = qsz;
        return Error::ok();
    };

    u16 rx_qsz = 0u;
    u16 tx_qsz = 0u;
    Error err = setup_queue(0u, kRxDescOff, kRxAvailOff, kRxUsedOff, rx_qsz);
    if (err.is_err()) {
        mmio_write32(base, 0x070u, 0u);
        return err;
    }
    err = setup_queue(1u, kTxDescOff, kTxAvailOff, kTxUsedOff, tx_qsz);
    if (err.is_err()) {
        mmio_write32(base, 0x070u, 0u);
        return err;
    }

    MacAddr mac{};
    if (has_mac) {
        for (usize i = 0u; i < 6u; ++i) {
            mac[i] = mmio_read8(base, 0x100u + i);
        }
    } else {
        generate_fallback_mac(mac);
    }

    populate_rx_ring(dma, rx_qsz);

    const u32 ok_bits = (ver == 1u)
                            ? (kStatusAcknowledge | kStatusDriver | kStatusDriverOk)
                            : (kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk | kStatusDriverOk);
    mmio_write32(base, 0x070u, ok_bits);

    m_mmio_base = base;
    m_dma = keel::move(dma);
    m_mac = mac;
    m_net_hdr_len = net_hdr_len;
    m_rx_qsize = rx_qsz;
    m_tx_qsize = tx_qsz;
    m_rx_avail_idx = rx_qsz;
    m_rx_last_used = 0u;
    m_tx_avail_idx = 0u;
    m_tx_last_used = 0u;
    m_transport = (ver == 1u) ? Transport::MmioV1 : Transport::MmioV2;

    notify_queue(0u);
    return Error::ok();
}

Error VirtioNetDevice::init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept {
    shutdown();
    LockGuard<Mutex> tx_lk(m_tx_mu);
    LockGuard<Mutex> rx_lk(m_rx_mu);

    if (dev.vendor_id != 0x1AF4u || (dev.device_id != 0x1041u && dev.device_id != 0x1000u)) {
        return Error{ErrorCode::NotFound, 0};
    }
    if (dev.cap_ptr == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }

    struct CapLoc {
        bool found = false;
        u8 bar_idx = 0u;
        u32 offset = 0u;
        u32 length = 0u;
    };
    CapLoc common_cap{};
    CapLoc notify_cap{};
    CapLoc isr_cap{};
    CapLoc device_cap{};
    u32 notify_mult = 0u;

    u8 ptr = dev.cap_ptr;
    u32 guard = 0u;
    while (ptr >= 0x40u && guard++ < 64u) {
        const u8 cap_id = bus.read_cfg8(dev.bdf, ptr);
        const u8 next = as<u8>(bus.read_cfg8(dev.bdf, as<u16>(ptr + 1u)) & 0xFCu);
        if (cap_id == 0x09u) {
            const u8 cfg_type = bus.read_cfg8(dev.bdf, as<u16>(ptr + 3u));
            const u8 bar_idx = bus.read_cfg8(dev.bdf, as<u16>(ptr + 4u));
            const u32 off = bus.read_cfg32(dev.bdf, as<u16>(ptr + 8u));
            const u32 len = bus.read_cfg32(dev.bdf, as<u16>(ptr + 12u));
            if (bar_idx < 6u) {
                if (cfg_type == 1u && !common_cap.found) {
                    common_cap = CapLoc{true, bar_idx, off, len};
                } else if (cfg_type == 2u && !notify_cap.found) {
                    notify_cap = CapLoc{true, bar_idx, off, len};
                    notify_mult = bus.read_cfg32(dev.bdf, as<u16>(ptr + 16u));
                } else if (cfg_type == 3u && !isr_cap.found) {
                    isr_cap = CapLoc{true, bar_idx, off, len};
                } else if (cfg_type == 4u && !device_cap.found) {
                    device_cap = CapLoc{true, bar_idx, off, len};
                }
            }
        }
        ptr = next;
    }

    if (!common_cap.found || !notify_cap.found || !device_cap.found) {
        return Error{ErrorCode::NotSupported, 0};
    }

    bus.enable_bus_master_mmio(dev.bdf);

    auto map_cap = [&](const CapLoc& c, u32 min_bytes, usize* out_len) -> Result<u8*> {
        const auto& b = dev.bars[c.bar_idx];
        if (!b.is_mmio || b.phys_addr == 0u || b.size == 0u) {
            return Error{ErrorCode::IoError, 0};
        }
        if (as<u64>(c.offset) >= b.size) {
            return Error{ErrorCode::OutOfRange, 0};
        }
        const u64 avail = b.size - as<u64>(c.offset);
        const u64 raw_len = (c.length != 0u) ? as<u64>(c.length) : as<u64>(min_bytes);
        if (raw_len < as<u64>(min_bytes) || avail < as<u64>(min_bytes)) {
            return Error{ErrorCode::OutOfRange, 0};
        }
        const u64 clamped = (raw_len > avail) ? avail : raw_len;
        const usize map_span = as<usize>((clamped > 0x100000ULL) ? 0x100000ULL : clamped);
        auto r = mmu_map_mmio(b.phys_addr + as<u64>(c.offset), map_span);
        if (r.is_err()) return r.error();
        if (out_len) *out_len = map_span;
        return static_cast<u8*>(r.value());
    };

    usize notify_mapped_len = 0u;
    auto com_r = map_cap(common_cap, 0x38u, nullptr);
    if (com_r.is_err()) return com_r.error();
    auto not_r = map_cap(notify_cap, 4u, &notify_mapped_len);
    if (not_r.is_err()) return not_r.error();
    auto dev_r = map_cap(device_cap, 6u, nullptr);
    if (dev_r.is_err()) return dev_r.error();
    u8* isr_ptr = nullptr;
    if (isr_cap.found) {
        auto isr_r = map_cap(isr_cap, 1u, nullptr);
        if (isr_r.is_ok()) isr_ptr = isr_r.value();
    }

    u8* common = com_r.value();
    u8* notify = not_r.value();
    u8* device_cfg = dev_r.value();

    mmio_write8(common, 0x14u, 0u);
    for (u32 s = 0u; s < 100000u && mmio_read8(common, 0x14u) != 0u; ++s) {
        cpu_relax();
    }
    mmio_write8(common, 0x14u, kStatusAcknowledge);
    mmio_write8(common, 0x14u, kStatusAcknowledge | kStatusDriver);

    mmio_write32(common, 0x00u, 0u);
    const u32 dev_feat0 = mmio_read32(common, 0x04u);
    mmio_write32(common, 0x00u, 1u);
    const u32 dev_feat1 = mmio_read32(common, 0x04u);
    if ((dev_feat1 & 1u) == 0u) {
        mmio_write8(common, 0x14u, 0u);
        return Error{ErrorCode::NotSupported, 0};
    }

    bool has_mac = false;
    u32 drv_feat0 = 0u;
    if ((dev_feat0 & kNetFeatureMac) != 0u) {
        drv_feat0 |= kNetFeatureMac;
        has_mac = true;
    }
    mmio_write32(common, 0x08u, 0u);
    mmio_write32(common, 0x0Cu, drv_feat0);
    mmio_write32(common, 0x08u, 1u);
    mmio_write32(common, 0x0Cu, 1u); // VIRTIO_F_VERSION_1

    mmio_write8(common, 0x14u, kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk);
    if ((mmio_read8(common, 0x14u) & kStatusFeaturesOk) == 0u) {
        mmio_write8(common, 0x14u, 0u);
        return Error{ErrorCode::NotSupported, 0};
    }

    auto dma_res = DmaBuffer::alloc(pages, kDmaPages, 1u);
    if (dma_res.is_err()) {
        mmio_write8(common, 0x14u, 0u);
        return dma_res.error();
    }
    DmaBuffer dma = keel::move(dma_res.value());

    auto setup_pci_q = [&](u16 q_idx, usize desc_off, usize avail_off, usize used_off,
                           u16& out_qsize, u16& out_notify_off) noexcept -> Error {
        mmio_write16(common, 0x16u, q_idx);
        const u16 max_q = mmio_read16(common, 0x18u);
        if (max_q == 0u) return Error{ErrorCode::IoError, 0};
        const u16 qsz = (max_q < kQueueSize) ? max_q : kQueueSize;
        mmio_write16(common, 0x18u, qsz);
        mmio_write16(common, 0x1Au, 0xFFFFu); // polling mode
        const u16 q_notify_off = mmio_read16(common, 0x1Eu);
        const u64 notify_byte_off = as<u64>(q_notify_off) * as<u64>(notify_mult);
        if (notify_byte_off + 2ULL > as<u64>(notify_mapped_len)) {
            return Error{ErrorCode::OutOfRange, 0};
        }
        const u64 desc_pa = dma.phys() + as<u64>(desc_off);
        const u64 avail_pa = dma.phys() + as<u64>(avail_off);
        const u64 used_pa = dma.phys() + as<u64>(used_off);
        mmio_write32(common, 0x20u, as<u32>(desc_pa & 0xFFFFFFFFULL));
        mmio_write32(common, 0x24u, as<u32>(desc_pa >> 32));
        mmio_write32(common, 0x28u, as<u32>(avail_pa & 0xFFFFFFFFULL));
        mmio_write32(common, 0x2Cu, as<u32>(avail_pa >> 32));
        mmio_write32(common, 0x30u, as<u32>(used_pa & 0xFFFFFFFFULL));
        mmio_write32(common, 0x34u, as<u32>(used_pa >> 32));
        mmio_write16(common, 0x1Cu, 1u);
        out_qsize = qsz;
        out_notify_off = q_notify_off;
        return Error::ok();
    };

    u16 rx_qsz = 0u;
    u16 tx_qsz = 0u;
    u16 rx_noff = 0u;
    u16 tx_noff = 0u;
    Error err = setup_pci_q(0u, kRxDescOff, kRxAvailOff, kRxUsedOff, rx_qsz, rx_noff);
    if (err.is_err()) {
        mmio_write8(common, 0x14u, 0u);
        return err;
    }
    err = setup_pci_q(1u, kTxDescOff, kTxAvailOff, kTxUsedOff, tx_qsz, tx_noff);
    if (err.is_err()) {
        mmio_write8(common, 0x14u, 0u);
        return err;
    }

    MacAddr mac{};
    if (has_mac) {
        for (usize i = 0u; i < 6u; ++i) {
            mac[i] = mmio_read8(device_cfg, i);
        }
    } else {
        generate_fallback_mac(mac);
    }

    populate_rx_ring(dma, rx_qsz);

    mmio_write8(common, 0x14u, kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk | kStatusDriverOk);

    m_pci_common = common;
    m_pci_notify = notify;
    m_pci_isr = isr_ptr;
    m_pci_device = device_cfg;
    m_pci_notify_len = notify_mapped_len;
    m_pci_notify_mult = notify_mult;
    m_rx_notify_off = rx_noff;
    m_tx_notify_off = tx_noff;
    m_dma = keel::move(dma);
    m_mac = mac;
    m_net_hdr_len = 12u;
    m_rx_qsize = rx_qsz;
    m_tx_qsize = tx_qsz;
    m_rx_avail_idx = rx_qsz;
    m_rx_last_used = 0u;
    m_tx_avail_idx = 0u;
    m_tx_last_used = 0u;
    m_transport = Transport::PciModern;

    notify_queue(0u);
    return Error::ok();
}

Error VirtioNetDevice::send_frame(ByteRef frame) noexcept {
    if (frame.size() < 14u || frame.size() > 1522u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    LockGuard<Mutex> tx_lk(m_tx_mu);
    if (m_transport == Transport::None || !m_dma.is_valid()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    u8* base = m_dma.virt();
    auto* tx_desc = reinterpret_cast<VirtqDesc*>(base + kTxDescOff);
    auto* tx_avail = reinterpret_cast<VirtqAvail*>(base + kTxAvailOff);
    auto* tx_used = reinterpret_cast<VirtqUsed*>(base + kTxUsedOff);
    u8* tx_buf = base + kTxBufOff;

    mem_zero(tx_buf, m_net_hdr_len);
    mem_copy(tx_buf + m_net_hdr_len, frame.data(), frame.size());

    const u64 tx_pa = m_dma.phys() + as<u64>(kTxBufOff);
    tx_desc[0] = VirtqDesc{tx_pa, as<u32>(m_net_hdr_len + frame.size()), 0u, 0u};

    dma_wmb();
    tx_avail->ring[m_tx_avail_idx % m_tx_qsize] = 0u;
    dma_wmb();
    ++m_tx_avail_idx;
    tx_avail->idx = m_tx_avail_idx;
    dma_mb();

    notify_queue(1u);

    const u16 target_used = as<u16>(m_tx_last_used + 1u);
    u64 spins = 0u;
    while (*static_cast<const volatile u16*>(&tx_used->idx) != target_used) {
        cpu_relax();
        if (++spins > 50000000ULL) {
            return Error{ErrorCode::TimedOut, 0};
        }
    }
    dma_rmb();
    m_tx_last_used = target_used;
    if (m_pci_isr) {
        keel::discard(mmio_read8(m_pci_isr, 0u));
    }
    return Error::ok();
}

usize VirtioNetDevice::poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept {
    usize delivered = 0u;
    u16 budget = 0u;
    {
        LockGuard<Mutex> rx_lk(m_rx_mu);
        if (m_transport == Transport::None || !m_dma.is_valid()) {
            return 0u;
        }
        budget = m_rx_qsize;
    }

    u8 pkt[kMaxEthFrame]{};
    for (u16 step = 0u; step < budget; ++step) {
        usize pkt_len = 0u;
        bool got_frame = false;
        {
            LockGuard<Mutex> rx_lk(m_rx_mu);
            if (m_transport == Transport::None || !m_dma.is_valid()) {
                break;
            }
            u8* base = m_dma.virt();
            auto* rx_avail = reinterpret_cast<VirtqAvail*>(base + kRxAvailOff);
            auto* rx_used = reinterpret_cast<VirtqUsed*>(base + kRxUsedOff);
            const u16 cur_used = *static_cast<const volatile u16*>(&rx_used->idx);
            if (cur_used == m_rx_last_used) {
                break;
            }
            dma_rmb();
            const VirtqUsedElem elem = rx_used->ring[m_rx_last_used % m_rx_qsize];
            ++m_rx_last_used;
            if (elem.id < as<u32>(m_rx_qsize)) {
                const u8* slot = base + kRxBufsOff + as<usize>(elem.id) * kRxSlotBytes;
                if (elem.len > as<u32>(m_net_hdr_len)) {
                    const usize raw_len = as<usize>(elem.len - as<u32>(m_net_hdr_len));
                    pkt_len = (raw_len > kMaxEthFrame) ? kMaxEthFrame : raw_len;
                    mem_copy(pkt, slot + m_net_hdr_len, pkt_len);
                    got_frame = true;
                }
                rx_avail->ring[m_rx_avail_idx % m_rx_qsize] = as<u16>(elem.id);
                dma_wmb();
                ++m_rx_avail_idx;
                rx_avail->idx = m_rx_avail_idx;
                dma_mb();
                notify_queue(0u);
            }
            if (m_pci_isr) {
                keel::discard(mmio_read8(m_pci_isr, 0u));
            }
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

VirtioNetDevice::~VirtioNetDevice() noexcept = default;
void VirtioNetDevice::shutdown() noexcept {}
Error VirtioNetDevice::send_frame(ByteRef) noexcept { return Error{ErrorCode::NotSupported, 0}; }
usize VirtioNetDevice::poll_rx(FunctionRef<void(ByteRef)>) noexcept { return 0u; }

#endif // KEEL_FREESTANDING

} // namespace keel::bare
