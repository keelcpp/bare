#pragma once

#include "keel/core.h"
#include "keel/function_ref.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/static_array.h"

namespace keel::bare {

// Reader callback mapping a physical ACPI table address + minimum byte count to a readable ByteRef.
// Allows host unit tests and bare-metal HHDM to share the exact same parser.
using AcpiTableReader = FunctionRef<ByteRef(u64 phys_addr, usize min_bytes)>;

struct AcpiIsoEntry {
    u8 bus_irq = 0u;
    u32 gsi = 0u;
    u16 flags = 0u;
};

struct AcpiI2cHidEntry {
    u16 slave_addr = 0u;
    u16 hid_desc_reg = 0x0001u;
    u32 irq_gsi = 0u;
    u64 controller_mmio_phys = 0u;
};

struct AcpiInfo {
    static constexpr usize kMaxCpus = 64u;
    static constexpr usize kMaxIsos = 16u;
    static constexpr usize kMaxI2cHid = 8u;

    u8 revision = 0u;
    u64 lapic_phys = 0u;
    u64 ioapic_phys = 0u;
    u32 cpu_count = 0u;
    StaticArray<u32, kMaxCpus> apic_ids{};

    u32 iso_count = 0u;
    StaticArray<AcpiIsoEntry, kMaxIsos> isos{};

    u64 pcie_ecam_phys = 0u;
    u16 pcie_segment = 0u;
    u8 pcie_bus_start = 0u;
    u8 pcie_bus_end = 0u;

    u64 hpet_phys = 0u;

    bool has_reset_reg = false;
    u8 reset_reg_space = 0u; // 0 = SystemMemory (MMIO), 1 = SystemIO
    u8 reset_reg_bit_width = 0u;
    u64 reset_reg_addr = 0u;
    u8 reset_value = 0u;

    // FADT Power Management + DSDT/SSDT \_S5_ sleep state
    u32 smi_cmd_port = 0u;
    u8 acpi_enable_val = 0u;
    u32 pm1a_cnt_blk = 0u;
    u32 pm1b_cnt_blk = 0u;
    u64 dsdt_phys = 0u;
    bool has_s5 = false;
    u8 s5_slp_typa = 0u;
    u8 s5_slp_typb = 0u;

    // Discovered ACPI HID-over-I2C touchpads/sensors
    u32 i2c_hid_count = 0u;
    StaticArray<AcpiI2cHidEntry, kMaxI2cHid> i2c_hid_entries{};

    void resolve_isa_irq(u8 isa_irq,
                         u32& out_gsi,
                         bool& out_level_triggered,
                         bool& out_active_low) const noexcept {
        out_gsi = as<u32>(isa_irq);
        out_level_triggered = false;
        out_active_low = false;
        for (u32 i = 0u; i < iso_count && i < kMaxIsos; ++i) {
            if (isos[i].bus_irq == isa_irq) {
                out_gsi = isos[i].gsi;
                const u16 pol = as<u16>(isos[i].flags & 0x03u);
                const u16 trg = as<u16>((isos[i].flags >> 2) & 0x03u);
                out_active_low = (pol == 0x03u);
                out_level_triggered = (trg == 0x03u);
                return;
            }
        }
    }
};

// Validates RSDP, RSDT/XSDT, MADT, MCFG, and HPET checksums and populates `AcpiInfo` (zero allocations).
[[nodiscard]] Result<AcpiInfo> parse_acpi_tables(u64 rsdp_phys, AcpiTableReader read_phys) noexcept;

} // namespace keel::bare
