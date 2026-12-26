#include "keel/bare/storage_drivers.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr usize kHbaGhc = 0x04u;
constexpr usize kHbaPi = 0x0Cu;

constexpr usize kPortBase = 0x100u;
constexpr usize kPortStride = 0x80u;
constexpr usize kPxClb = 0x00u;
constexpr usize kPxClbu = 0x04u;
constexpr usize kPxFb = 0x08u;
constexpr usize kPxFbu = 0x0Cu;
constexpr usize kPxIs = 0x10u;
constexpr usize kPxCmd = 0x18u;
constexpr usize kPxTfd = 0x20u;
constexpr usize kPxSig = 0x24u;
constexpr usize kPxSsts = 0x28u;
constexpr usize kPxSerr = 0x30u;
constexpr usize kPxCi = 0x38u;

constexpr u32 kSataSigAta = 0x00000101u;
constexpr usize kDataBouncePages = 16u; // 64 KiB bounce buffer
constexpr usize kDataBounceBytes = kDataBouncePages * kPageSize;

// Layout inside 4 KiB m_ctrl_dma:
//   0x000: Command List (32 slots * 32B = 1024B)
//   0x400: Received FIS (256B)
//   0x800: Command Table 0 (CFIS 64B + ACMD 16B + rsv 48B + PRDT[1] 16B)
constexpr usize kOffClb = 0x000u;
constexpr usize kOffFb = 0x400u;
constexpr usize kOffCmdTbl = 0x800u;

struct AhciCmdHeader {
    u16 flags; // [4:0] CFL in dwords, bit 6 = Write
    u16 prdtl;
    u32 prdbc;
    u32 ctba;
    u32 ctbau;
    u32 rsv[4];
};
static_assert(sizeof(AhciCmdHeader) == 32u, "AhciCmdHeader must be 32 bytes");

struct AhciPrdtEntry {
    u32 dba;
    u32 dbau;
    u32 rsv;
    u32 dbc; // byte count - 1
};
static_assert(sizeof(AhciPrdtEntry) == 16u, "AhciPrdtEntry must be 16 bytes");

} // namespace

Error AhciDevice::exec_fis_locked(u8 cmd, u64 lba, u16 sector_count, bool is_write, usize dma_bytes) noexcept {
    if (!m_mmio || !m_ctrl_dma.is_valid() || !m_data_dma.is_valid()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    // Wait for BSY/DRQ clear
    for (u32 s = 0u; s < 5000u; ++s) {
        if ((m_mmio->read32(m_port_off + kPxTfd) & 0x88u) == 0u) break;
        m_mmio->udelay(10u);
    }

    u8* ctrl = m_ctrl_dma.virt();
    mem_zero(ctrl + kOffClb, sizeof(AhciCmdHeader));
    mem_zero(ctrl + kOffCmdTbl, 256u);

    auto* hdr = reinterpret_cast<AhciCmdHeader*>(ctrl + kOffClb);
    hdr->flags = as<u16>(5u | (is_write ? (1u << 6) : 0u)); // 5 dwords = 20B H2D FIS
    hdr->prdtl = (dma_bytes > 0u) ? 1u : 0u;
    const u64 tbl_pa = m_ctrl_dma.phys() + as<u64>(kOffCmdTbl);
    hdr->ctba = as<u32>(tbl_pa & 0xFFFFFFFFULL);
    hdr->ctbau = as<u32>(tbl_pa >> 32);

    u8* fis = ctrl + kOffCmdTbl;
    fis[0] = 0x27u; // Register H2D FIS
    fis[1] = 0x80u; // Command bit
    fis[2] = cmd;
    fis[4] = as<u8>(lba & 0xFFu);
    fis[5] = as<u8>((lba >> 8) & 0xFFu);
    fis[6] = as<u8>((lba >> 16) & 0xFFu);
    fis[7] = (cmd == 0xECu) ? 0u : 0x40u; // LBA mode
    fis[8] = as<u8>((lba >> 24) & 0xFFu);
    fis[9] = as<u8>((lba >> 32) & 0xFFu);
    fis[10] = as<u8>((lba >> 40) & 0xFFu);
    fis[12] = as<u8>(sector_count & 0xFFu);
    fis[13] = as<u8>((sector_count >> 8) & 0xFFu);

    if (dma_bytes > 0u) {
        auto* prdt = reinterpret_cast<AhciPrdtEntry*>(ctrl + kOffCmdTbl + 0x80u);
        prdt->dba = as<u32>(m_data_dma.phys() & 0xFFFFFFFFULL);
        prdt->dbau = as<u32>(m_data_dma.phys() >> 32);
        prdt->dbc = as<u32>(dma_bytes - 1u);
    }

    dma_wmb();
    m_mmio->write32(m_port_off + kPxIs, 0xFFFFFFFFu);
    m_mmio->write32(m_port_off + kPxCi, 1u);

    for (u32 s = 0u; s < 50000u; ++s) {
        const u32 ci = m_mmio->read32(m_port_off + kPxCi);
        const u32 is = m_mmio->read32(m_port_off + kPxIs);
        if ((is & (1u << 30)) != 0u) { // TFES
            return Error{ErrorCode::IoError, 0};
        }
        if ((ci & 1u) == 0u) {
            dma_rmb();
            return Error::ok();
        }
        m_mmio->udelay(20u);
    }
    return Error{ErrorCode::TimedOut, 0};
}

Error AhciDevice::init_mmio(PageBitmapAllocator& pages, GpuMmioIo& mmio, u32 min_port) noexcept {
    if (&mmio != &m_live_mmio) {
        shutdown();
    }
    m_mmio = &mmio;

    const u32 ghc = mmio.read32(kHbaGhc);
    if (ghc == 0xFFFFFFFFu) {
        shutdown();
        return Error{ErrorCode::NotFound, 0};
    }
    mmio.write32(kHbaGhc, ghc | (1u << 31)); // AHCI Enable (AE)

    const u32 pi = mmio.read32(kHbaPi);
    bool found = false;
    for (u32 p = min_port; p < 32u; ++p) {
        if ((pi & (1u << p)) == 0u) continue;
        const usize po = kPortBase + as<usize>(p) * kPortStride;
        const u32 ssts = mmio.read32(po + kPxSsts);
        if ((ssts & 0x0Fu) != 3u) continue; // Device present + PHY established
        const u32 sig = mmio.read32(po + kPxSig);
        if (sig == kSataSigAta || sig == 0u) {
            m_port = p;
            m_port_off = po;
            found = true;
            break;
        }
    }
    if (!found) {
        shutdown();
        return Error{ErrorCode::NotFound, 0};
    }

    auto ctrl_r = DmaBuffer::alloc(pages, 1u, 1u);
    auto data_r = DmaBuffer::alloc(pages, kDataBouncePages, 1u);
    if (ctrl_r.is_err() || data_r.is_err()) {
        shutdown();
        return Error{ErrorCode::OutOfRange, 0};
    }
    m_ctrl_dma = keel::move(ctrl_r.value());
    m_data_dma = keel::move(data_r.value());
    mem_zero(m_ctrl_dma.virt(), kPageSize);

    // Stop port command engine before reprogramming CLB/FB.
    u32 cmd = mmio.read32(m_port_off + kPxCmd);
    mmio.write32(m_port_off + kPxCmd, cmd & ~0x11u);
    for (u32 s = 0u; s < 500u && (mmio.read32(m_port_off + kPxCmd) & 0xC000u) != 0u; ++s) {
        mmio.udelay(50u);
    }

    const u64 clb_pa = m_ctrl_dma.phys() + as<u64>(kOffClb);
    const u64 fb_pa = m_ctrl_dma.phys() + as<u64>(kOffFb);
    mmio.write32(m_port_off + kPxClb, as<u32>(clb_pa & 0xFFFFFFFFULL));
    mmio.write32(m_port_off + kPxClbu, as<u32>(clb_pa >> 32));
    mmio.write32(m_port_off + kPxFb, as<u32>(fb_pa & 0xFFFFFFFFULL));
    mmio.write32(m_port_off + kPxFbu, as<u32>(fb_pa >> 32));
    // AHCI 1.3.1 §10.1.2: clear PxSERR/PxIS, enable FRE before ST.
    mmio.write32(m_port_off + kPxSerr, 0xFFFFFFFFu);
    mmio.write32(m_port_off + kPxIs, 0xFFFFFFFFu);
    mmio.write32(m_port_off + kPxCmd, 0x0010u); // FRE
    mmio.udelay(50u);
    mmio.write32(m_port_off + kPxCmd, 0x0011u); // FRE | ST

    // IDENTIFY DEVICE (0xEC)
    mem_zero(m_data_dma.virt(), 512u);
    const Error ie = exec_fis_locked(0xECu, 0u, 1u, false, 512u);
    if (ie.is_err()) {
        shutdown();
        return ie;
    }

    const auto* id = reinterpret_cast<const u16*>(m_data_dma.virt());
    u64 lba48 = as<u64>(id[100]) | (as<u64>(id[101]) << 16) |
                (as<u64>(id[102]) << 32) | (as<u64>(id[103]) << 48);
    if (lba48 == 0u) {
        lba48 = as<u64>(id[60]) | (as<u64>(id[61]) << 16);
    }
    if (lba48 == 0u) {
        shutdown();
        return Error{ErrorCode::InvalidData, 0};
    }
    m_block_count = lba48;
    m_initialized = true;
    return Error::ok();
}

#if defined(KEEL_FREESTANDING)
Error AhciDevice::init_pci(PageBitmapAllocator& pages, PcieBus& bus, const PcieDeviceInfo& dev, u32 min_port) noexcept {
    shutdown();
    if (dev.class_code != 0x01u || dev.subclass != 0x06u || dev.prog_if != 0x01u) {
        return Error{ErrorCode::NotFound, 0};
    }
    if (!dev.bars[5].is_mmio || dev.bars[5].phys_addr == 0u || dev.bars[5].size < 0x200u) {
        return Error{ErrorCode::NotFound, 0};
    }
    bus.enable_bus_master_mmio(dev.bdf);
    const usize span = as<usize>((dev.bars[5].size > 0x2000u) ? 0x2000u : dev.bars[5].size);
    auto r = mmu_map_mmio(dev.bars[5].phys_addr, span);
    if (r.is_err()) return r.error();
    m_mapped = static_cast<u8*>(r.value());
    m_mapped_bytes = span;
    m_live_mmio = LiveMmioIo(m_mapped, m_mapped_bytes);
    const Error e = init_mmio(pages, m_live_mmio, min_port);
    if (e.is_err()) shutdown();
    return e;
}
#endif

void AhciDevice::shutdown() noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (m_mmio && m_initialized) {
        m_mmio->write32(m_port_off + kPxCmd, 0u);
    }
    m_data_dma.reset();
    m_ctrl_dma.reset();
#if defined(KEEL_FREESTANDING)
    if (m_mapped && m_mapped_bytes > 0u) {
        mmu_unmap_mmio(m_mapped, m_mapped_bytes);
    }
#endif
    m_mapped = nullptr;
    m_mapped_bytes = 0u;
    m_live_mmio = {};
    m_mmio = nullptr;
    m_block_count = 0u;
    m_initialized = false;
}

Error AhciDevice::read_blocks(u64 lba, MutByteRef dst) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (!m_initialized || (dst.size() % 512u) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    usize done = 0u;
    while (done < dst.size()) {
        const usize rem = dst.size() - done;
        const usize chunk = (rem > kDataBounceBytes) ? kDataBounceBytes : rem;
        const u16 secs = as<u16>(chunk / 512u);
        const u64 cur_lba = lba + as<u64>(done / 512u);
        if (cur_lba + secs > m_block_count) return Error{ErrorCode::OutOfRange, 0};
        const Error e = exec_fis_locked(0x25u, cur_lba, secs, false, chunk); // READ DMA EXT
        if (e.is_err()) return e;
        mem_copy(dst.data() + done, m_data_dma.virt(), chunk);
        done += chunk;
    }
    return Error::ok();
}

Error AhciDevice::write_blocks(u64 lba, ByteRef src) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (!m_initialized || (src.size() % 512u) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    usize done = 0u;
    while (done < src.size()) {
        const usize rem = src.size() - done;
        const usize chunk = (rem > kDataBounceBytes) ? kDataBounceBytes : rem;
        const u16 secs = as<u16>(chunk / 512u);
        const u64 cur_lba = lba + as<u64>(done / 512u);
        if (cur_lba + secs > m_block_count) return Error{ErrorCode::OutOfRange, 0};
        mem_copy(m_data_dma.virt(), src.data() + done, chunk);
        const Error e = exec_fis_locked(0x35u, cur_lba, secs, true, chunk); // WRITE DMA EXT
        if (e.is_err()) return e;
        done += chunk;
    }
    return Error::ok();
}

Error AhciDevice::flush() noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (!m_initialized) return Error{ErrorCode::InvalidArgument, 0};
    return exec_fis_locked(0xEAu, 0u, 0u, false, 0u); // FLUSH CACHE EXT
}

} // namespace keel::bare
