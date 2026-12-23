#include "keel/bare/virtio_blk.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING)

namespace {

constexpr u32 kVirtioMagic = 0x74726976u; // "virt"
constexpr u32 kVirtioBlkDeviceId = 2u;
constexpr u16 kQueueSize = 16u;
constexpr usize kBouncePages = 8u;
constexpr usize kBounceBytes = kBouncePages * kPageSize; // 32 KiB (64 sectors)
constexpr usize kDmaPages = 3u + kBouncePages;           // Page 0: desc+avail, Page 1: used, Page 2: hdr+status, 3..10: data

constexpr u16 kDescFlagNext = 1u;
constexpr u16 kDescFlagWrite = 2u;

constexpr u8 kStatusAcknowledge = 1u;
constexpr u8 kStatusDriver = 2u;
constexpr u8 kStatusDriverOk = 4u;
constexpr u8 kStatusFeaturesOk = 8u;

constexpr u32 kBlkReqIn = 0u;
constexpr u32 kBlkReqOut = 1u;
constexpr u32 kBlkReqFlush = 4u;

constexpr u32 kBlkFeatureFlush = 1u << 9;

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

struct VirtioBlkReqHdr {
    u32 type;
    u32 reserved;
    u64 sector;
};

constexpr usize kVirtqAvailOffset = sizeof(VirtqDesc) * kQueueSize;
constexpr usize kVirtqUsedOffset = kPageSize;
constexpr usize kReqHdrOffset = 2u * kPageSize;
constexpr usize kReqStatusOffset = 2u * kPageSize + sizeof(VirtioBlkReqHdr);
constexpr usize kDataBufOffset = 3u * kPageSize;

static_assert(kVirtqAvailOffset + sizeof(VirtqAvail) <= kPageSize, "desc+avail must fit in page 0");
static_assert(sizeof(VirtqUsed) <= kPageSize, "used ring must fit in page 1");
static_assert(sizeof(VirtioBlkReqHdr) + 1u <= kPageSize, "req hdr+status must fit in page 2");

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

[[nodiscard]] inline u64 read_u64_pair(const u8* base, usize off) noexcept {
    const u32 lo = mmio_read32(base, off);
    const u32 hi = mmio_read32(base, off + 4u);
    return as<u64>(lo) | (as<u64>(hi) << 32);
}

} // namespace

VirtioBlkDevice::~VirtioBlkDevice() noexcept {
    shutdown();
}

void VirtioBlkDevice::shutdown() noexcept {
    LockGuard<Mutex> lk(m_mu);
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
    m_block_count = 0u;
    m_supports_flush = false;
    m_avail_idx = 0u;
    m_last_used_idx = 0u;
    m_transport = Transport::None;
}

Error VirtioBlkDevice::init_mmio(PageBitmapAllocator& pages, u64 mmio_phys) noexcept {
    shutdown();
    LockGuard<Mutex> lk(m_mu);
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
    if (dev_id != kVirtioBlkDeviceId || (ver != 1u && ver != 2u)) {
        return Error{ErrorCode::NotFound, 0};
    }

    auto dma_res = DmaBuffer::alloc(pages, kDmaPages, 1u);
    if (dma_res.is_err()) {
        return dma_res.error();
    }
    DmaBuffer dma = keel::move(dma_res.value());

    // Reset & acknowledge.
    mmio_write32(base, 0x070u, 0u);
    mmio_write32(base, 0x070u, kStatusAcknowledge);
    mmio_write32(base, 0x070u, kStatusAcknowledge | kStatusDriver);

    bool supports_flush = false;
    if (ver == 1u) {
        mmio_write32(base, 0x028u, as<u32>(kPageSize)); // GuestPageSize
        mmio_write32(base, 0x014u, 0u);
        const u32 dev_feat0 = mmio_read32(base, 0x010u);
        u32 drv_feat0 = 0u;
        if ((dev_feat0 & kBlkFeatureFlush) != 0u) {
            drv_feat0 |= kBlkFeatureFlush;
            supports_flush = true;
        }
        mmio_write32(base, 0x024u, 0u);
        mmio_write32(base, 0x020u, drv_feat0);
    } else {
        mmio_write32(base, 0x014u, 0u);
        const u32 dev_feat0 = mmio_read32(base, 0x010u);
        mmio_write32(base, 0x014u, 1u);
        const u32 dev_feat1 = mmio_read32(base, 0x010u);
        if ((dev_feat1 & 1u) == 0u) {
            mmio_write32(base, 0x070u, 0u);
            return Error{ErrorCode::NotSupported, 0};
        }
        u32 drv_feat0 = 0u;
        if ((dev_feat0 & kBlkFeatureFlush) != 0u) {
            drv_feat0 |= kBlkFeatureFlush;
            supports_flush = true;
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

    mmio_write32(base, 0x030u, 0u); // QueueSel = 0
    const u32 max_q = mmio_read32(base, 0x034u);
    if (max_q < kQueueSize) {
        mmio_write32(base, 0x070u, 0u);
        return Error{ErrorCode::IoError, 0};
    }
    mmio_write32(base, 0x038u, kQueueSize);

    const u64 desc_pa = dma.phys();
    const u64 avail_pa = dma.phys() + as<u64>(kVirtqAvailOffset);
    const u64 used_pa = dma.phys() + as<u64>(kVirtqUsedOffset);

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

    const u32 ok_bits = (ver == 1u)
                            ? (kStatusAcknowledge | kStatusDriver | kStatusDriverOk)
                            : (kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk | kStatusDriverOk);
    mmio_write32(base, 0x070u, ok_bits);

    const u64 cap = read_u64_pair(base, 0x100u);
    if (cap == 0u) {
        mmio_write32(base, 0x070u, 0u);
        return Error{ErrorCode::IoError, 0};
    }

    m_mmio_base = base;
    m_dma = keel::move(dma);
    m_block_count = cap;
    m_supports_flush = supports_flush;
    m_queue_size = kQueueSize;
    m_avail_idx = 0u;
    m_last_used_idx = 0u;
    m_transport = (ver == 1u) ? Transport::MmioV1 : Transport::MmioV2;
    return Error::ok();
}

Error VirtioBlkDevice::init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev) noexcept {
    shutdown();
    LockGuard<Mutex> lk(m_mu);
    if (dev.vendor_id != 0x1AF4u || (dev.device_id != 0x1042u && dev.device_id != 0x1001u)) {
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
    auto not_r = map_cap(notify_cap, 2u, &notify_mapped_len);
    if (not_r.is_err()) return not_r.error();
    auto dev_r = map_cap(device_cap, 8u, nullptr);
    if (dev_r.is_err()) return dev_r.error();
    u8* isr_ptr = nullptr;
    if (isr_cap.found) {
        auto isr_r = map_cap(isr_cap, 1u, nullptr);
        if (isr_r.is_ok()) isr_ptr = isr_r.value();
    }

    u8* common = com_r.value();
    u8* notify = not_r.value();
    u8* device_cfg = dev_r.value();

    // Reset device.
    mmio_write8(common, 0x14u, 0u);
    for (u32 s = 0u; s < 100000u && mmio_read8(common, 0x14u) != 0u; ++s) {
        cpu_relax();
    }
    mmio_write8(common, 0x14u, kStatusAcknowledge);
    mmio_write8(common, 0x14u, kStatusAcknowledge | kStatusDriver);

    // Feature negotiation: require VIRTIO_F_VERSION_1 (word 1, bit 0), enable FLUSH if offered.
    mmio_write32(common, 0x00u, 0u);
    const u32 dev_feat0 = mmio_read32(common, 0x04u);
    mmio_write32(common, 0x00u, 1u);
    const u32 dev_feat1 = mmio_read32(common, 0x04u);
    if ((dev_feat1 & 1u) == 0u) {
        mmio_write8(common, 0x14u, 0u);
        return Error{ErrorCode::NotSupported, 0};
    }
    bool supports_flush = false;
    u32 drv_feat0 = 0u;
    if ((dev_feat0 & kBlkFeatureFlush) != 0u) {
        drv_feat0 |= kBlkFeatureFlush;
        supports_flush = true;
    }
    mmio_write32(common, 0x08u, 0u);
    mmio_write32(common, 0x0Cu, drv_feat0);
    mmio_write32(common, 0x08u, 1u);
    mmio_write32(common, 0x0Cu, 1u);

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

    mmio_write16(common, 0x16u, 0u); // queue_select = 0
    const u16 max_q = mmio_read16(common, 0x18u);
    if (max_q < kQueueSize) {
        mmio_write8(common, 0x14u, 0u);
        return Error{ErrorCode::IoError, 0};
    }
    mmio_write16(common, 0x18u, kQueueSize);
    mmio_write16(common, 0x1Au, 0xFFFFu); // no MSI-X vector (polling)
    const u16 q_notify_off = mmio_read16(common, 0x1Eu);
    const u64 notify_byte_off = as<u64>(q_notify_off) * as<u64>(notify_mult);
    if (notify_byte_off + 2ULL > as<u64>(notify_mapped_len)) {
        mmio_write8(common, 0x14u, 0u);
        return Error{ErrorCode::OutOfRange, 0};
    }

    const u64 desc_pa = dma.phys();
    const u64 avail_pa = dma.phys() + as<u64>(kVirtqAvailOffset);
    const u64 used_pa = dma.phys() + as<u64>(kVirtqUsedOffset);
    mmio_write32(common, 0x20u, as<u32>(desc_pa & 0xFFFFFFFFULL));
    mmio_write32(common, 0x24u, as<u32>(desc_pa >> 32));
    mmio_write32(common, 0x28u, as<u32>(avail_pa & 0xFFFFFFFFULL));
    mmio_write32(common, 0x2Cu, as<u32>(avail_pa >> 32));
    mmio_write32(common, 0x30u, as<u32>(used_pa & 0xFFFFFFFFULL));
    mmio_write32(common, 0x34u, as<u32>(used_pa >> 32));
    mmio_write16(common, 0x1Cu, 1u); // queue_enable = 1

    mmio_write8(common, 0x14u, kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk | kStatusDriverOk);

    const u64 cap = read_u64_pair(device_cfg, 0x00u);
    if (cap == 0u) {
        mmio_write8(common, 0x14u, 0u);
        return Error{ErrorCode::IoError, 0};
    }

    m_pci_common = common;
    m_pci_notify = notify;
    m_pci_isr = isr_ptr;
    m_pci_device = device_cfg;
    m_pci_notify_len = notify_mapped_len;
    m_pci_notify_mult = notify_mult;
    m_pci_queue_notify_off = q_notify_off;
    m_dma = keel::move(dma);
    m_block_count = cap;
    m_supports_flush = supports_flush;
    m_queue_size = kQueueSize;
    m_avail_idx = 0u;
    m_last_used_idx = 0u;
    m_transport = Transport::PciModern;
    return Error::ok();
}

void VirtioBlkDevice::notify_queue_locked() noexcept {
    if (m_transport == Transport::MmioV1 || m_transport == Transport::MmioV2) {
        mmio_write32(m_mmio_base, 0x050u, 0u);
    } else if (m_transport == Transport::PciModern) {
        const usize off = as<usize>(m_pci_queue_notify_off) * as<usize>(m_pci_notify_mult);
        mmio_write16(m_pci_notify, off, 0u);
    }
}

Error VirtioBlkDevice::submit_req_locked(u32 req_type, u64 sector, u8* data_buf, usize data_len) noexcept {
    if (m_transport == Transport::None || !m_dma.is_valid()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    u8* base = m_dma.virt();
    auto* desc = reinterpret_cast<VirtqDesc*>(base);
    auto* avail = reinterpret_cast<VirtqAvail*>(base + kVirtqAvailOffset);
    auto* used = reinterpret_cast<VirtqUsed*>(base + kVirtqUsedOffset);
    auto* hdr = reinterpret_cast<VirtioBlkReqHdr*>(base + kReqHdrOffset);
    volatile u8* status = base + kReqStatusOffset;
    u8* bounce = base + kDataBufOffset;

    hdr->type = req_type;
    hdr->reserved = 0u;
    hdr->sector = sector;
    *status = 0xFFu;

    if (req_type == kBlkReqOut && data_len > 0u) {
        mem_copy(bounce, data_buf, data_len);
    }

    const u64 hdr_pa = m_dma.phys() + as<u64>(kReqHdrOffset);
    const u64 status_pa = m_dma.phys() + as<u64>(kReqStatusOffset);
    const u64 data_pa = m_dma.phys() + as<u64>(kDataBufOffset);

    if (data_len > 0u) {
        desc[0] = VirtqDesc{hdr_pa, as<u32>(sizeof(VirtioBlkReqHdr)), kDescFlagNext, 1u};
        const u16 dflags = (req_type == kBlkReqIn) ? as<u16>(kDescFlagWrite | kDescFlagNext) : kDescFlagNext;
        desc[1] = VirtqDesc{data_pa, as<u32>(data_len), dflags, 2u};
        desc[2] = VirtqDesc{status_pa, 1u, kDescFlagWrite, 0u};
    } else {
        desc[0] = VirtqDesc{hdr_pa, as<u32>(sizeof(VirtioBlkReqHdr)), kDescFlagNext, 1u};
        desc[1] = VirtqDesc{status_pa, 1u, kDescFlagWrite, 0u};
    }

    dma_wmb();
    avail->ring[m_avail_idx % m_queue_size] = 0u;
    dma_wmb();
    ++m_avail_idx;
    avail->idx = m_avail_idx;
    dma_mb();

    notify_queue_locked();

    const u16 target_used = as<u16>(m_last_used_idx + 1u);
    u64 spins = 0u;
    while (*static_cast<const volatile u16*>(&used->idx) != target_used) {
        cpu_relax();
        if (++spins > 50000000ULL) {
            return Error{ErrorCode::TimedOut, 0};
        }
    }
    dma_rmb();
    m_last_used_idx = target_used;
    if (m_pci_isr) {
        keel::discard(mmio_read8(m_pci_isr, 0u));
    }

    const u8 st = *status;
    if (st != 0u) {
        return Error{ErrorCode::IoError, as<i32>(st)};
    }
    if (req_type == kBlkReqIn && data_len > 0u) {
        mem_copy(data_buf, bounce, data_len);
    }
    return Error::ok();
}

Error VirtioBlkDevice::read_blocks(u64 lba, MutByteRef dst) noexcept {
    if (dst.empty()) return Error::ok();
    if ((dst.size() % 512u) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    const u64 blocks = as<u64>(dst.size() / 512u);
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    LockGuard<Mutex> lk(m_mu);
    usize off = 0u;
    u64 cur_lba = lba;
    while (off < dst.size()) {
        const usize rem = dst.size() - off;
        const usize chunk = (rem < kBounceBytes) ? rem : kBounceBytes;
        const Error e = submit_req_locked(kBlkReqIn, cur_lba, dst.data() + off, chunk);
        if (e.is_err()) return e;
        off += chunk;
        cur_lba += as<u64>(chunk / 512u);
    }
    return Error::ok();
}

Error VirtioBlkDevice::write_blocks(u64 lba, ByteRef src) noexcept {
    if (src.empty()) return Error::ok();
    if ((src.size() % 512u) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    const u64 blocks = as<u64>(src.size() / 512u);
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    LockGuard<Mutex> lk(m_mu);
    usize off = 0u;
    u64 cur_lba = lba;
    while (off < src.size()) {
        const usize rem = src.size() - off;
        const usize chunk = (rem < kBounceBytes) ? rem : kBounceBytes;
        const Error e = submit_req_locked(kBlkReqOut, cur_lba, const_cast<u8*>(src.data() + off), chunk);
        if (e.is_err()) return e;
        off += chunk;
        cur_lba += as<u64>(chunk / 512u);
    }
    return Error::ok();
}

Error VirtioBlkDevice::flush() noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (m_transport == Transport::None) return Error{ErrorCode::InvalidArgument, 0};
    if (!m_supports_flush) return Error::ok();
    return submit_req_locked(kBlkReqFlush, 0u, nullptr, 0u);
}

#else // !KEEL_FREESTANDING

VirtioBlkDevice::~VirtioBlkDevice() noexcept = default;
void VirtioBlkDevice::shutdown() noexcept { m_block_count = 0u; }
Error VirtioBlkDevice::read_blocks(u64, MutByteRef) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioBlkDevice::write_blocks(u64, ByteRef) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error VirtioBlkDevice::flush() noexcept { return Error{ErrorCode::NotSupported, 0}; }

#endif // KEEL_FREESTANDING

} // namespace keel::bare
