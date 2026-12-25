#pragma once

#include "keel/core.h"
#include "keel/ref.h"
#include "keel/result.h"

namespace keel::bare {

inline constexpr u8 kMtrrTypeUc = 0x00u;
inline constexpr u8 kMtrrTypeWc = 0x01u;
inline constexpr u8 kMtrrTypeWt = 0x04u;
inline constexpr u8 kMtrrTypeWp = 0x05u;
inline constexpr u8 kMtrrTypeWb = 0x06u;

inline constexpr usize kMaxMtrrVarRanges = 32u;

struct MtrrVarRange {
    u64 phys_base_msr = 0u;
    u64 phys_mask_msr = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return (phys_mask_msr & (1ULL << 11)) != 0u;
    }
    [[nodiscard]] constexpr u8 type() const noexcept {
        return as<u8>(phys_base_msr & 0xFFULL);
    }
    [[nodiscard]] constexpr u64 base_addr(u64 addr_mask = 0x000FFFFFFFFFF000ULL) const noexcept {
        return phys_base_msr & addr_mask;
    }
    [[nodiscard]] constexpr u64 size_bytes(u64 addr_mask = 0x000FFFFFFFFFF000ULL) const noexcept {
        const u64 m = phys_mask_msr & addr_mask;
        if (!valid() || m == 0u) return 0u;
        const u64 inv = (~m) & addr_mask;
        return inv + 0x1000ULL;
    }
    [[nodiscard]] constexpr bool matches(u64 phys_addr, u64 addr_mask = 0x000FFFFFFFFFF000ULL) const noexcept {
        if (!valid()) return false;
        const u64 m = phys_mask_msr & addr_mask;
        return (phys_addr & m) == (phys_base_msr & m);
    }
};

struct MtrrWcPlan {
    MtrrVarRange ranges[kMaxMtrrVarRanges]{};
    usize count = 0u;
    usize added_wc_ranges = 0u;
    u64 covered_bytes = 0u;
};

/// Evaluates the effective variable-range MTRR memory type at `phys_addr`
/// following Intel SDM Vol. 3A §12.11.4.1 precedence rules (UC > WT > WB;
/// WC overrides when no UC/WT/WB conflict exists).
[[nodiscard]] u8 eval_mtrr_effective_type(ArrayRef<MtrrVarRange> ranges,
                                          u8 default_type,
                                          u64 phys_addr,
                                          u8 phys_addr_bits = 48u) noexcept;

/// Plans variable MTRR updates to mark `[target_base, target_base + target_size)` as
/// Write-Combining (`kMtrrTypeWc`) using minimal power-of-two aligned regions.
/// Carves out overlapping UC ranges without touching disjoint ranges.
[[nodiscard]] Result<MtrrWcPlan> plan_mtrr_wc_ranges(ArrayRef<MtrrVarRange> current_ranges,
                                                     u8 default_type,
                                                     usize hw_var_count,
                                                     u8 phys_addr_bits,
                                                     u64 target_base,
                                                     u64 target_size) noexcept;

#if defined(KEEL_FREESTANDING) && (defined(__x86_64__) || defined(_M_X64))
void x86_64_init_mtrr_wc_bsp(u64 fb_phys, u64 fb_size) noexcept;
void x86_64_apply_mtrr_ap() noexcept;
#endif

} // namespace keel::bare
