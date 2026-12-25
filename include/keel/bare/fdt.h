#pragma once

#include "keel/core.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/static_array.h"
#include "keel/string.h"

namespace keel::bare {

struct MemRange {
    u64 base = 0u;
    u64 size = 0u;
};

struct PcieAperture {
    u64 pci_bus_base = 0u;
    u64 cpu_phys_base = 0u;
    u64 size = 0u;
};

enum class PsciMethod : u8 {
    None = 0,
    Hvc = 1,
    Smc = 2,
};

enum class CpuEnableMethod : u8 {
    Unknown = 0,
    Psci = 1,
    SpinTable = 2,
};

// Summary of hardware discovered from a Flattened Device Tree (FDT / DTB blob).
struct FdtSummary {
    static constexpr usize kMaxRamRanges = 8u;
    static constexpr usize kMaxReservedRanges = 16u;
    static constexpr usize kMaxVirtioMmio = 32u;
    static constexpr usize kMaxCpus = 64u;

    FixedString<64> root_compatible{};
    FixedString<256> bootargs{};

    StaticArray<MemRange, kMaxRamRanges> ram_ranges{};
    usize ram_range_count = 0u;

    StaticArray<MemRange, kMaxReservedRanges> reserved_ranges{};
    usize reserved_range_count = 0u;

    u32 cpu_count = 0u;
    u64 timebase_freq_hz = 0u;
    StaticArray<u64, kMaxCpus> cpu_mpidrs{};
    StaticArray<u32, kMaxCpus> cpu_intc_phandles{};
    StaticArray<CpuEnableMethod, kMaxCpus> cpu_enable_methods{};
    StaticArray<u64, kMaxCpus> cpu_release_addrs{};
    PsciMethod psci_method = PsciMethod::None;

    u64 pl011_base = 0u;
    u64 ns16550a_base = 0u;
    u64 sifive_test_base = 0u;
    u64 ged_poweroff_base = 0u;
    u64 fw_cfg_base = 0u;
    u64 pcie_ecam_base = 0u;
    u64 pcie_ecam_size = 0u;
    PcieAperture pcie_mmio32{};
    PcieAperture pcie_mmio64{};
    u64 gicd_base = 0u;
    u64 gicc_base = 0u;
    u64 gicv2m_base = 0u;
    u64 gicv2m_size = 0u;
    u64 plic_base = 0u;
    u64 plic_size = 0u;
    u64 imsic_s_base = 0u;
    u64 imsic_s_size = 0u;
    u32 imsic_s_num_ids = 0u;
    StaticArray<u32, kMaxCpus> imsic_s_intc_phandles{};
    usize imsic_s_hart_count = 0u;
    u64 pch_pic_base = 0u;
    u64 pch_msi_base = 0u;
    u32 pch_msi_base_vec = 0u;
    u32 pch_msi_num_vecs = 0u;
    StaticArray<u8, 32> rng_seed{};
    bool has_rng_seed = false;
    bool riscv_has_svpbmt = false;

    StaticArray<u64, kMaxVirtioMmio> virtio_mmio_bases{};
    usize virtio_mmio_count = 0u;

    // Raspberry Pi 4/5 (BCM2711 / BCM2712) display + V3D discovery
    u64 bcm_mbox_base = 0u;
    u64 bcm_hvs_base = 0u;
    u64 bcm_hvs_size = 0u;
    StaticArray<u64, 4> bcm_pv_bases{};
    usize bcm_pv_count = 0u;
    u64 bcm_v3d_hub_base = 0u;
    u64 bcm_v3d_core_base = 0u;
    bool bcm_is_2712 = false;

    // Rockchip RK356x / RK3588 VOP2 + ARM Mali Bifrost/Valhall discovery
    u64 rk_vop2_base = 0u;
    u64 rk_vop2_size = 0u;
    u64 rk_pmu_base = 0u;
    u64 rk_cru_base = 0u;
    u64 mali_gpu_base = 0u;
    u64 mali_gpu_size = 0u;
    bool mali_is_valhall_csf = false;
    bool rk_is_3588 = false;
};

// Validates the 40-byte big-endian FDT header and returns `totalsize`.
[[nodiscard]] Result<usize> fdt_total_size(const void* header_ptr) noexcept;

// Parses a bounds-checked Flattened Device Tree blob into `FdtSummary` with zero dynamic allocations.
[[nodiscard]] Result<FdtSummary> parse_fdt_summary(ByteRef dtb_blob) noexcept;

} // namespace keel::bare
