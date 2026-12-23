#pragma once

#include "keel/bare/acpi.h"
#include "keel/bare/fdt.h"
#include "keel/bare/pcie.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/string.h"

namespace keel::bare {

struct PcieMsiMessage {
    u64 address = 0u;
    u32 data = 0u;
    u32 irq_num = 0u;
};

// Hardware board abstraction ("one isolated file per specific board" under src/boards/board_*.cpp).
// Core subsystems (page_alloc, dma, pcie, sched) remain 100% board-agnostic.
struct BoardProfile {
    StringRef name{};
    u64 dma_phys_limit = Limits<u64>::kMax; // e.g. 0xFFFFFFFFULL for 32-bit DMA boards
    u32 match_priority = 100u;              // 0 = fallback, 10 = generic arch, 100+ = specific board
    bool (*match_fdt)(const FdtSummary& fdt) noexcept = nullptr;
    bool (*match_acpi)(const AcpiInfo& acpi) noexcept = nullptr;
    Error (*init_early)() noexcept = nullptr;
    Error (*alloc_msi_vector)(PcieBdf bdf, u32 target_cpu, PcieMsiMessage& out) noexcept = nullptr;
    void (*free_msi_vector)(u32 irq_num) noexcept = nullptr;
};

[[nodiscard]] Error register_board_profile(const BoardProfile& profile) noexcept;
[[nodiscard]] usize registered_board_profile_count() noexcept;
[[nodiscard]] const BoardProfile* board_profile_at(usize idx) noexcept;

void register_builtin_board_profiles() noexcept;
[[nodiscard]] const BoardProfile& select_board_for_fdt(const FdtSummary& fdt) noexcept;
[[nodiscard]] const BoardProfile& select_board_for_acpi(const AcpiInfo& acpi) noexcept;
[[nodiscard]] const BoardProfile& active_board_profile() noexcept;

// Built-in isolated board profiles (src/boards/board_*.cpp).
[[nodiscard]] const BoardProfile& board_profile_x86_64_uefi_pc() noexcept;
[[nodiscard]] const BoardProfile& board_profile_qemu_virt_aarch64() noexcept;
[[nodiscard]] const BoardProfile& board_profile_qemu_virt_riscv64() noexcept;
[[nodiscard]] const BoardProfile& board_profile_qemu_virt_loongarch64() noexcept;

} // namespace keel::bare
