#pragma once

#include "keel/core.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/static_array.h"

namespace keel::bare {

struct MemRange {
    u64 base = 0u;
    u64 size = 0u;
};

// Summary of hardware discovered from a Flattened Device Tree (FDT / DTB blob).
struct FdtSummary {
    static constexpr usize kMaxRamRanges = 8u;
    static constexpr usize kMaxVirtioMmio = 32u;

    StaticArray<MemRange, kMaxRamRanges> ram_ranges{};
    usize ram_range_count = 0u;

    u32 cpu_count = 0u;
    u64 pl011_base = 0u;
    u64 pcie_ecam_base = 0u;
    u64 gicd_base = 0u;
    u64 gicc_base = 0u;

    StaticArray<u64, kMaxVirtioMmio> virtio_mmio_bases{};
    usize virtio_mmio_count = 0u;
};

// Validates the 40-byte big-endian FDT header and returns `totalsize`.
[[nodiscard]] Result<usize> fdt_total_size(const void* header_ptr) noexcept;

// Parses a bounds-checked Flattened Device Tree blob into `FdtSummary` with zero dynamic allocations.
[[nodiscard]] Result<FdtSummary> parse_fdt_summary(ByteRef dtb_blob) noexcept;

} // namespace keel::bare
