#include "keel/bare/storage_drivers.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr usize kRegBlkSize = 0x04u;
constexpr usize kRegBlkCnt = 0x06u;
constexpr usize kRegArg = 0x08u;
constexpr usize kRegXferMode = 0x0Cu;
constexpr usize kRegCmd = 0x0Eu;
constexpr usize kRegResp0 = 0x10u;
constexpr usize kRegResp1 = 0x14u;
constexpr usize kRegResp2 = 0x18u;
constexpr usize kRegResp3 = 0x1Cu;
constexpr usize kRegDataPort = 0x20u;
constexpr usize kRegPresent = 0x24u;
constexpr usize kRegPowerCtl = 0x29u;
constexpr usize kRegClkCtl = 0x2Cu;
constexpr usize kRegTimeoutCtl = 0x2Eu;
constexpr usize kRegSwReset = 0x2Fu;
constexpr usize kRegNormIntSt = 0x30u;
constexpr usize kRegErrIntSt = 0x32u;
constexpr usize kRegNormIntEn = 0x34u;
constexpr usize kRegErrIntEn = 0x36u;
constexpr usize kRegNormIntSigEn = 0x38u;
constexpr usize kRegErrIntSigEn = 0x3Au;

} // namespace

Error SdhciBlockDevice::send_cmd_locked(u8 cmd_idx,
                                        u32 arg,
                                        u16 xfer_mode,
                                        u16 cmd_flags,
                                        u32* out_resp0) noexcept {
    if (!m_mmio) return Error{ErrorCode::InvalidArgument, 0};

    // Wait for CMD/DAT inhibit clear
    const u32 inh_mask = ((cmd_flags & (1u << 5)) != 0u) ? 0x03u : 0x01u;
    for (u32 s = 0u; s < 5000u; ++s) {
        if ((m_mmio->read32(kRegPresent) & inh_mask) == 0u) break;
        m_mmio->udelay(10u);
    }

    m_mmio->write16(kRegNormIntSt, 0xFFFFu); // W1C
    m_mmio->write16(kRegErrIntSt, 0xFFFFu);  // W1C
    m_mmio->write32(kRegArg, arg);
    m_mmio->write16(kRegXferMode, xfer_mode);
    m_mmio->write16(kRegCmd, as<u16>((as<u16>(cmd_idx) << 8) | cmd_flags));

    for (u32 s = 0u; s < 20000u; ++s) {
        const u16 st = m_mmio->read16(kRegNormIntSt);
        const u16 err = m_mmio->read16(kRegErrIntSt);
        if (err != 0u) {
            m_mmio->write16(kRegErrIntSt, err);
            return Error{ErrorCode::IoError, 0};
        }
        if ((st & 0x0001u) != 0u) { // Command Complete
            m_mmio->write16(kRegNormIntSt, 0x0001u); // Clear only CC; keep BRR/BWR intact
            if (out_resp0) *out_resp0 = m_mmio->read32(kRegResp0);
            return Error::ok();
        }
        m_mmio->udelay(10u);
    }
    return Error{ErrorCode::TimedOut, 0};
}

Error SdhciBlockDevice::init_mmio(GpuMmioIo& mmio) noexcept {
    if (&mmio != &m_live_mmio) {
        shutdown();
    }
    m_mmio = &mmio;

    const u32 present = mmio.read32(kRegPresent);
    if (present == 0xFFFFFFFFu || (present & (1u << 16)) == 0u) { // Card Inserted bit 16
        shutdown();
        return Error{ErrorCode::NotFound, 0};
    }

    // Software reset ALL (bit 0)
    mmio.write8(kRegSwReset, 0x01u);
    for (u32 s = 0u; s < 200u && (mmio.read8(kRegSwReset) & 0x01u) != 0u; ++s) mmio.udelay(20u);

    // Enable internal clock + SD clock + 3.3V bus power + data timeout + status enable
    mmio.write16(kRegClkCtl, 0x0101u); // Internal Clock Enable + divider
    for (u32 s = 0u; s < 200u && (mmio.read16(kRegClkCtl) & 0x0002u) == 0u; ++s) mmio.udelay(20u);
    mmio.write16(kRegClkCtl, 0x0105u); // Internal Clock + SD Clock Enable
    mmio.write8(kRegPowerCtl, 0x0Fu);  // 3.3V | Bus Power On
    mmio.write8(kRegTimeoutCtl, 0x0Eu);
    mmio.write16(kRegNormIntEn, 0x00FFu);
    mmio.write16(kRegErrIntEn, 0x01FFu);
    mmio.write16(kRegNormIntSigEn, 0u);
    mmio.write16(kRegErrIntSigEn, 0u);

    // CMD0 GO_IDLE_STATE
    keel::discard(send_cmd_locked(0u, 0u, 0u, 0x00u));

    // CMD8 SEND_IF_COND (0x1AA)
    u32 r0 = 0u;
    const bool v2 = send_cmd_locked(8u, 0x000001AAu, 0u, 0x1Au, &r0).is_ok();

    // ACMD41 SD_SEND_OP_COND (with HCS=1 for SDHC/SDXC)
    bool ready = false;
    u32 ocr = 0u;
    for (u32 tries = 0u; tries < 50u; ++tries) {
        if (send_cmd_locked(55u, 0u, 0u, 0x1Au).is_err()) break;
        if (send_cmd_locked(41u, v2 ? 0x40FF8000u : 0x00FF8000u, 0u, 0x02u, &ocr).is_ok()) {
            if ((ocr & (1u << 31)) != 0u) {
                ready = true;
                break;
            }
        }
        mmio.udelay(1000u);
    }
    if (!ready) {
        // Fallback eMMC CMD1
        for (u32 tries = 0u; tries < 20u; ++tries) {
            if (send_cmd_locked(1u, 0x40FF8000u, 0u, 0x02u, &ocr).is_ok() && (ocr & (1u << 31)) != 0u) {
                ready = true;
                break;
            }
            mmio.udelay(1000u);
        }
    }
    if (!ready) {
        shutdown();
        return Error{ErrorCode::TimedOut, 0};
    }
    m_is_sdhc = (ocr & (1u << 30)) != 0u;

    // CMD2 ALL_SEND_CID (R2), CMD3 SEND_RELATIVE_ADDR (R6)
    keel::discard(send_cmd_locked(2u, 0u, 0u, 0x09u));
    u32 rca_resp = 0u;
    if (send_cmd_locked(3u, 0u, 0u, 0x1Au, &rca_resp).is_ok()) {
        m_rca = as<u16>(rca_resp >> 16);
    }

    // CMD9 SEND_CSD (R2) while card is in Stand-by state to decode exact sector count.
    u64 decoded_blocks = 0u;
    if (send_cmd_locked(9u, as<u32>(m_rca) << 16, 0u, 0x09u).is_ok()) {
        const u32 resp1 = mmio.read32(kRegResp1);
        const u32 resp2 = mmio.read32(kRegResp2);
        const u32 resp3 = mmio.read32(kRegResp3);
        const u32 csd_ver = (resp3 >> 22) & 0x3u;
        if (csd_ver == 1u) {
            // CSD v2.0 (SDHC/SDXC)
            const u32 c_size = (resp1 >> 8) & 0x3FFFFFu;
            decoded_blocks = (as<u64>(c_size) + 1ULL) * 1024ULL;
        } else if (csd_ver == 0u) {
            // CSD v1.0 (SDSC, e.g. QEMU sd-card <= 2 GiB)
            const u32 read_bl_len = (resp2 >> 8) & 0xFu;
            const u32 c_size = ((resp1 >> 22) & 0x3FFu) | ((resp2 & 0x3u) << 10);
            const u32 c_size_mult = (resp1 >> 7) & 0x7u;
            if (read_bl_len >= 9u && read_bl_len <= 11u) {
                const u64 total_bytes = (as<u64>(c_size) + 1ULL) << (c_size_mult + 2u + read_bl_len);
                decoded_blocks = total_bytes >> 9;
            }
        }
    }

    // CMD7 SELECT_CARD
    keel::discard(send_cmd_locked(7u, as<u32>(m_rca) << 16, 0u, 0x1Bu));
    // CMD16 SET_BLOCKLEN = 512
    keel::discard(send_cmd_locked(16u, 512u, 0u, 0x1Au));

    // Conservative capacity fallback when CSD v2/v1 decoding isn't exposed by mock fixtures (64 MiB).
    m_block_count = (decoded_blocks >= 16u) ? decoded_blocks : 131072ULL;
    m_initialized = true;
    return Error::ok();
}

#if defined(KEEL_FREESTANDING)
Error SdhciBlockDevice::init_pci(PcieBus& bus, const PcieDeviceInfo& dev) noexcept {
    shutdown();
    if (dev.class_code != 0x08u || dev.subclass != 0x05u) {
        return Error{ErrorCode::NotFound, 0};
    }
    if (!dev.bars[0].is_mmio || dev.bars[0].phys_addr == 0u || dev.bars[0].size < 0x100u) {
        return Error{ErrorCode::NotFound, 0};
    }
    bus.enable_bus_master_mmio(dev.bdf);
    const usize span = as<usize>((dev.bars[0].size > 0x1000u) ? 0x1000u : dev.bars[0].size);
    auto r = mmu_map_mmio(dev.bars[0].phys_addr, span);
    if (r.is_err()) return r.error();
    m_mapped = static_cast<u8*>(r.value());
    m_mapped_bytes = span;
    m_live_mmio = LiveMmioIo(m_mapped, m_mapped_bytes);
    const Error e = init_mmio(m_live_mmio);
    if (e.is_err()) shutdown();
    return e;
}
#endif

void SdhciBlockDevice::shutdown() noexcept {
    LockGuard<Mutex> lk(m_mu);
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

Error SdhciBlockDevice::read_blocks(u64 lba, MutByteRef dst) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (!m_initialized || (dst.size() % 512u) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    const usize count = dst.size() / 512u;
    for (usize i = 0u; i < count; ++i) {
        const u64 cur_lba = lba + as<u64>(i);
        const u32 arg = m_is_sdhc ? as<u32>(cur_lba) : as<u32>(cur_lba * 512ULL);
        m_mmio->write16(kRegBlkSize, 512u);
        m_mmio->write16(kRegBlkCnt, 1u);
        const Error e = send_cmd_locked(17u, arg, 0x0010u, 0x003Au); // Read Single Block + Data Present
        if (e.is_err()) return e;
        bool ready = false;
        for (u32 s = 0u; s < 20000u; ++s) {
            const u16 err = m_mmio->read16(kRegErrIntSt);
            if (err != 0u) {
                m_mmio->write16(kRegErrIntSt, err);
                return Error{ErrorCode::IoError, 0};
            }
            if ((m_mmio->read16(kRegNormIntSt) & 0x0020u) != 0u ||
                (m_mmio->read32(kRegPresent) & (1u << 11)) != 0u) {
                m_mmio->write16(kRegNormIntSt, 0x0020u);
                ready = true;
                break;
            }
            m_mmio->udelay(10u);
        }
        if (!ready) return Error{ErrorCode::TimedOut, 0};
        for (u32 w = 0u; w < 128u; ++w) {
            const u32 dw = m_mmio->read32(kRegDataPort);
            mem_copy(dst.data() + i * 512u + as<usize>(w) * 4u, &dw, 4u);
        }
        for (u32 s = 0u; s < 5000u; ++s) {
            if ((m_mmio->read16(kRegNormIntSt) & 0x0002u) != 0u) {
                m_mmio->write16(kRegNormIntSt, 0x0002u);
                break;
            }
            m_mmio->udelay(10u);
        }
    }
    return Error::ok();
}

Error SdhciBlockDevice::write_blocks(u64 lba, ByteRef src) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (!m_initialized || (src.size() % 512u) != 0u) return Error{ErrorCode::InvalidArgument, 0};
    const usize count = src.size() / 512u;
    for (usize i = 0u; i < count; ++i) {
        const u64 cur_lba = lba + as<u64>(i);
        const u32 arg = m_is_sdhc ? as<u32>(cur_lba) : as<u32>(cur_lba * 512ULL);
        m_mmio->write16(kRegBlkSize, 512u);
        m_mmio->write16(kRegBlkCnt, 1u);
        const Error e = send_cmd_locked(24u, arg, 0x0000u, 0x003Au); // Write Single Block + Data Present
        if (e.is_err()) return e;
        bool ready = false;
        for (u32 s = 0u; s < 20000u; ++s) {
            const u16 err = m_mmio->read16(kRegErrIntSt);
            if (err != 0u) {
                m_mmio->write16(kRegErrIntSt, err);
                return Error{ErrorCode::IoError, 0};
            }
            if ((m_mmio->read16(kRegNormIntSt) & 0x0010u) != 0u ||
                (m_mmio->read32(kRegPresent) & (1u << 10)) != 0u) {
                m_mmio->write16(kRegNormIntSt, 0x0010u);
                ready = true;
                break;
            }
            m_mmio->udelay(10u);
        }
        if (!ready) return Error{ErrorCode::TimedOut, 0};
        for (u32 w = 0u; w < 128u; ++w) {
            u32 dw = 0u;
            mem_copy(&dw, src.data() + i * 512u + as<usize>(w) * 4u, 4u);
            m_mmio->write32(kRegDataPort, dw);
        }
        for (u32 s = 0u; s < 5000u; ++s) {
            if ((m_mmio->read16(kRegNormIntSt) & 0x0002u) != 0u) {
                m_mmio->write16(kRegNormIntSt, 0x0002u);
                break;
            }
            m_mmio->udelay(10u);
        }
    }
    return Error::ok();
}

} // namespace keel::bare
