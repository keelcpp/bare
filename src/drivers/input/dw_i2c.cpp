#include "keel/bare/i2c_hid.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/memory.h"

namespace keel::bare {

namespace {

constexpr usize kIcCon = 0x00u;
constexpr usize kIcTar = 0x04u;
constexpr usize kIcDataCmd = 0x10u;
constexpr usize kIcSsSclHcnt = 0x14u;
constexpr usize kIcSsSclLcnt = 0x18u;
constexpr usize kIcFsSclHcnt = 0x1Cu;
constexpr usize kIcFsSclLcnt = 0x20u;
constexpr usize kIcRawIntrStat = 0x34u;
constexpr usize kIcClrTxAbrt = 0x54u;
constexpr usize kIcEnable = 0x6Cu;
constexpr usize kIcStatus = 0x70u;
constexpr usize kIcEnableStatus = 0x9Cu;
constexpr usize kIcCompType = 0xFCu;

constexpr usize kLpssPrivResets = 0x204u;

constexpr u32 kConMasterMode = 1u << 0;
constexpr u32 kConSpeedFast = 2u << 1;
constexpr u32 kConRestartEn = 1u << 5;
constexpr u32 kConSlaveDisable = 1u << 6;

constexpr u32 kDataCmdRead = 1u << 8;
constexpr u32 kDataCmdStop = 1u << 9;
constexpr u32 kDataCmdRestart = 1u << 10;

constexpr u32 kStatusTfnf = 1u << 1;
constexpr u32 kStatusTfe = 1u << 2;
constexpr u32 kStatusRfne = 1u << 3;
constexpr u32 kRawIntrTxAbrt = 1u << 6;

} // namespace

Error DwI2cController::wait_disabled() noexcept {
    if (!m_mmio) return Error{ErrorCode::InvalidArgument, 0};
    m_mmio->write32(kIcEnable, 0u);
    for (u32 i = 0u; i < 200u; ++i) {
        if ((m_mmio->read32(kIcEnableStatus) & 1u) == 0u) {
            return Error::ok();
        }
        m_mmio->udelay(25u);
    }
    return Error{ErrorCode::TimedOut, 0};
}

Error DwI2cController::set_target(u16 addr7) noexcept {
    if (m_cur_target == addr7) {
        return Error::ok();
    }
    const Error e = wait_disabled();
    if (e.is_err()) return e;
    m_mmio->write32(kIcTar, as<u32>(addr7 & 0x7Fu));
    m_mmio->write32(kIcEnable, 1u);
    m_cur_target = addr7;
    return Error::ok();
}

Error DwI2cController::init_mmio(GpuMmioIo& mmio, bool is_intel_lpss) noexcept {
    if (&mmio != &m_live_mmio) {
        shutdown();
    }
    m_mmio = &mmio;
    m_is_lpss = is_intel_lpss;

    if (is_intel_lpss && mmio.window_size() >= kLpssPrivResets + 4u) {
        // Release Intel LPSS host/DMA/I2C resets out of UEFI reset state.
        const u32 rst = mmio.read32(kLpssPrivResets);
        if ((rst & 0x07u) != 0x07u) {
            mmio.write32(kLpssPrivResets, rst | 0x07u);
            mmio.udelay(100u);
        }
    }

    const u32 con_probe = mmio.read32(kIcCon);
    if (con_probe == 0xFFFFFFFFu) {
        shutdown();
        return Error{ErrorCode::NotFound, 0};
    }
    const u32 comp_type = mmio.read32(kIcCompType);
    if (comp_type != 0u && comp_type != 0x44570140u && comp_type != 0x44570141u && comp_type != 0xFFFFFFFFu) {
        // Accept known DesignWare magic or zero (minimal mock fixtures).
        shutdown();
        return Error{ErrorCode::NotSupported, 0};
    }

    if (wait_disabled().is_err()) {
        shutdown();
        return Error{ErrorCode::TimedOut, 0};
    }

    // Preserve BIOS-tuned Fast/Standard SCL counts when non-zero.
    if (mmio.read32(kIcSsSclHcnt) == 0u || mmio.read32(kIcSsSclLcnt) == 0u) {
        mmio.write32(kIcSsSclHcnt, 400u);
        mmio.write32(kIcSsSclLcnt, 470u);
    }
    if (mmio.read32(kIcFsSclHcnt) == 0u || mmio.read32(kIcFsSclLcnt) == 0u) {
        mmio.write32(kIcFsSclHcnt, 100u);
        mmio.write32(kIcFsSclLcnt, 170u);
    }

    mmio.write32(kIcCon, kConMasterMode | kConSpeedFast | kConRestartEn | kConSlaveDisable);
    keel::discard(mmio.read32(kIcClrTxAbrt));
    mmio.write32(kIcEnable, 1u);
    m_cur_target = 0xFFFFu;
    m_initialized = true;
    return Error::ok();
}

#if defined(KEEL_FREESTANDING)
Error DwI2cController::init_pci(PcieBus& bus, const PcieDeviceInfo& dev) noexcept {
    shutdown();
    if (!dev.bars[0].is_mmio || dev.bars[0].phys_addr == 0u || dev.bars[0].size < 0x100u) {
        return Error{ErrorCode::NotFound, 0};
    }
    // Force PCI Power Management state D0 if cap 0x01 is exposed.
    const u8 pm_cap = bus.find_capability(dev.bdf, 0x01u);
    if (pm_cap != 0u) {
        const u16 pmcsr = bus.read_cfg16(dev.bdf, as<u16>(pm_cap + 4u));
        if ((pmcsr & 0x03u) != 0u) {
            bus.write_cfg16(dev.bdf, as<u16>(pm_cap + 4u), as<u16>(pmcsr & ~0x03u));
        }
    }
    bus.enable_bus_master_mmio(dev.bdf);
    const usize span = as<usize>((dev.bars[0].size > 0x1000u) ? 0x1000u : dev.bars[0].size);
    auto r = mmu_map_mmio(dev.bars[0].phys_addr, span);
    if (r.is_err()) return r.error();
    m_mapped = static_cast<u8*>(r.value());
    m_mapped_bytes = span;
    m_live_mmio = LiveMmioIo(m_mapped, m_mapped_bytes);
    const bool is_intel_lpss = (dev.vendor_id == 0x8086u && span >= kLpssPrivResets + 4u);
    const Error e = init_mmio(m_live_mmio, is_intel_lpss);
    if (e.is_err()) shutdown();
    return e;
}

Error DwI2cController::init_phys(u64 mmio_phys, usize map_bytes) noexcept {
    shutdown();
    if (mmio_phys == 0u || map_bytes < 0x100u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    auto r = mmu_map_mmio(mmio_phys, map_bytes);
    if (r.is_err()) return r.error();
    m_mapped = static_cast<u8*>(r.value());
    m_mapped_bytes = map_bytes;
    m_live_mmio = LiveMmioIo(m_mapped, m_mapped_bytes);
    const Error e = init_mmio(m_live_mmio, false);
    if (e.is_err()) shutdown();
    return e;
}
#endif

void DwI2cController::shutdown() noexcept {
    if (m_initialized && m_mmio) {
        keel::discard(wait_disabled());
    }
#if defined(KEEL_FREESTANDING)
    if (m_mapped && m_mapped_bytes > 0u) {
        mmu_unmap_mmio(m_mapped, m_mapped_bytes);
    }
#endif
    m_mapped = nullptr;
    m_mapped_bytes = 0u;
    m_live_mmio = {};
    m_mmio = nullptr;
    m_cur_target = 0xFFFFu;
    m_is_lpss = false;
    m_initialized = false;
}

Error DwI2cController::write_read(u16 addr7, ByteRef tx, MutByteRef rx) noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (!m_initialized || !m_mmio || addr7 > 0x7Fu) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (tx.empty() && rx.empty()) {
        return Error::ok();
    }
    const Error te = set_target(addr7);
    if (te.is_err()) return te;

    keel::discard(m_mmio->read32(kIcClrTxAbrt));

    // Drain any stale RX bytes.
    for (u32 d = 0u; d < 64u && (m_mmio->read32(kIcStatus) & kStatusRfne) != 0u; ++d) {
        keel::discard(m_mmio->read32(kIcDataCmd));
    }

    for (usize i = 0u; i < tx.size(); ++i) {
        u32 spins = 0u;
        while ((m_mmio->read32(kIcStatus) & kStatusTfnf) == 0u) {
            if ((m_mmio->read32(kIcRawIntrStat) & kRawIntrTxAbrt) != 0u) {
                keel::discard(m_mmio->read32(kIcClrTxAbrt));
                return Error{ErrorCode::IoError, 0};
            }
            if (++spins > 2000u) return Error{ErrorCode::TimedOut, 0};
            m_mmio->udelay(10u);
        }
        u32 cmd = as<u32>(tx[i]);
        if (i + 1u == tx.size() && rx.empty()) {
            cmd |= kDataCmdStop;
        }
        m_mmio->write32(kIcDataCmd, cmd);
    }

    usize rx_sent = 0u;
    usize rx_got = 0u;
    u32 guard = 0u;
    while (rx_got < rx.size()) {
        if ((m_mmio->read32(kIcRawIntrStat) & kRawIntrTxAbrt) != 0u) {
            keel::discard(m_mmio->read32(kIcClrTxAbrt));
            return Error{ErrorCode::IoError, 0};
        }
        while (rx_sent < rx.size() && (m_mmio->read32(kIcStatus) & kStatusTfnf) != 0u) {
            u32 cmd = kDataCmdRead;
            if (rx_sent == 0u && !tx.empty()) cmd |= kDataCmdRestart;
            if (rx_sent + 1u == rx.size()) cmd |= kDataCmdStop;
            m_mmio->write32(kIcDataCmd, cmd);
            ++rx_sent;
        }
        if ((m_mmio->read32(kIcStatus) & kStatusRfne) != 0u) {
            rx[rx_got++] = as<u8>(m_mmio->read32(kIcDataCmd) & 0xFFu);
            guard = 0u;
            continue;
        }
        if (++guard > 4000u) {
            return Error{ErrorCode::TimedOut, 0};
        }
        m_mmio->udelay(10u);
    }

    if (rx.empty()) {
        for (u32 s = 0u; s < 2000u; ++s) {
            if ((m_mmio->read32(kIcRawIntrStat) & kRawIntrTxAbrt) != 0u) {
                keel::discard(m_mmio->read32(kIcClrTxAbrt));
                return Error{ErrorCode::IoError, 0};
            }
            if ((m_mmio->read32(kIcStatus) & kStatusTfe) != 0u) {
                break;
            }
            m_mmio->udelay(10u);
        }
    }
    return Error::ok();
}

} // namespace keel::bare
