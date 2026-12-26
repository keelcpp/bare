#include "keel/bare/storage_drivers.h"
#include "keel/bare/mmu.h"

namespace keel::bare {

bool is_intel_vmd_pci_id(u16 vendor_id, u16 device_id) noexcept {
    if (vendor_id != 0x8086u) return false;
    switch (device_id) {
    case 0x201Du: // Skylake-SP VMD
    case 0x28C0u: // Comet Lake / Xeon-W VMD
    case 0x467Fu: // Alder Lake VMD
    case 0x4C3Du: // Rocket Lake VMD
    case 0x7D0Bu: // Meteor Lake VMD
    case 0x9A0Bu: // Tiger Lake VMD
    case 0xA77Fu: // Raptor Lake VMD
    case 0xAD0Bu: // Arrow Lake VMD
        return true;
    default:
        return false;
    }
}

#if defined(KEEL_FREESTANDING)

Error VmdPciDomain::init_pci(PcieBus& root_bus, const PcieDeviceInfo& vmd_dev) noexcept {
    shutdown();
    if (!is_intel_vmd_pci_id(vmd_dev.vendor_id, vmd_dev.device_id) &&
        !(vmd_dev.class_code == 0x01u && vmd_dev.subclass == 0x04u)) {
        return Error{ErrorCode::NotFound, 0};
    }
    if (!vmd_dev.bars[0].is_mmio || vmd_dev.bars[0].phys_addr == 0u || vmd_dev.bars[0].size < 0x100000u) {
        return Error{ErrorCode::NotFound, 0};
    }
    root_bus.enable_bus_master_mmio(vmd_dev.bdf);

    // BAR0 = CFGBAR (up to 32 buses mapped, clamp to 16 MiB for fast bring-up).
    const u64 cfg_span_u64 = (vmd_dev.bars[0].size > 0x01000000ULL) ? 0x01000000ULL : vmd_dev.bars[0].size;
    const u8 bus_count = as<u8>(cfg_span_u64 >> 20);
    if (bus_count == 0u) return Error{ErrorCode::OutOfRange, 0};

    auto r = mmu_map_mmio(vmd_dev.bars[0].phys_addr, as<usize>(cfg_span_u64));
    if (r.is_err()) return r.error();
    m_cfg_virt = static_cast<u8*>(r.value());
    m_cfg_bytes = as<usize>(cfg_span_u64);

    // Determine bus start from VMD_VMCONFIG (PCI offset 0x44 bit 8-9 -> bus 0 / 128 / 224).
    const u32 vmcfg = root_bus.read_cfg32(vmd_dev.bdf, 0x44u);
    const u32 bus_sel = (vmcfg >> 8) & 0x3u;
    const u8 bus_start = (bus_sel == 0x01u) ? 128u : ((bus_sel == 0x02u) ? 224u : 0u);
    const u8 bus_end = as<u8>(bus_start + bus_count - 1u);

    PcieAperture mmio32{};
    if (vmd_dev.bars[2].is_mmio && vmd_dev.bars[2].phys_addr != 0u && vmd_dev.bars[2].size > 0u) {
        mmio32.pci_bus_base = vmd_dev.bars[2].pci_bus_addr;
        mmio32.cpu_phys_base = vmd_dev.bars[2].phys_addr;
        mmio32.size = vmd_dev.bars[2].size;
    }
    PcieAperture mmio64{};
    if (vmd_dev.bars[4].is_mmio && vmd_dev.bars[4].phys_addr != 0u && vmd_dev.bars[4].size > 0u) {
        mmio64.pci_bus_base = vmd_dev.bars[4].pci_bus_addr;
        mmio64.cpu_phys_base = vmd_dev.bars[4].phys_addr;
        mmio64.size = vmd_dev.bars[4].size;
    }

    const Error ie = m_bus.init(PcieConfigOps::from_ecam(m_cfg_virt, bus_start),
                                bus_start, bus_end, mmio32, mmio64);
    if (ie.is_err()) {
        shutdown();
        return ie;
    }
    const auto er = m_bus.enumerate();
    if (er.is_err()) {
        shutdown();
        return er.error();
    }
    return Error::ok();
}

#endif // KEEL_FREESTANDING

void VmdPciDomain::shutdown() noexcept {
    m_bus.reset();
#if defined(KEEL_FREESTANDING)
    if (m_cfg_virt && m_cfg_bytes > 0u) {
        mmu_unmap_mmio(m_cfg_virt, m_cfg_bytes);
    }
#endif
    m_cfg_virt = nullptr;
    m_cfg_bytes = 0u;
}

} // namespace keel::bare
