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

struct AcpiInfo {
    static constexpr usize kMaxCpus = 64u;

    u8 revision = 0u;
    u64 lapic_phys = 0u;
    u64 ioapic_phys = 0u;
    u32 cpu_count = 0u;
    StaticArray<u32, kMaxCpus> apic_ids{};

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
};

// Validates RSDP, RSDT/XSDT, MADT, MCFG, and HPET checksums and populates `AcpiInfo` (zero allocations).
[[nodiscard]] Result<AcpiInfo> parse_acpi_tables(u64 rsdp_phys, AcpiTableReader read_phys) noexcept;

} // namespace keel::bare
