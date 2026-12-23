#include "keel/bare/board.h"
#include "keel/bare/cpu.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

namespace {

constexpr u32 kMsiVectorBase = 48u;
constexpr u32 kMsiVectorEnd  = 223u; // Inclusive; 176 free IDT vectors (48..223)
constexpr u32 kMsiVectorCount = kMsiVectorEnd - kMsiVectorBase + 1u;
constexpr u64 kLapicMsiDoorbellBase = 0xFEE00000ULL;

constinit IrqSpinLock g_x86_msi_lock{};
constinit u64 g_x86_msi_bitmap[3]{}; // 3 * 64 = 192 bits (>= 176)

bool x86_match_acpi(const AcpiInfo& acpi) noexcept {
    return acpi.lapic_phys != 0u || acpi.cpu_count > 0u;
}

Error x86_alloc_msi_vector(PcieBdf /*bdf*/, u32 target_cpu, PcieMsiMessage& out) noexcept {
    IrqSpinLockGuard guard(g_x86_msi_lock);
    u32 chosen = 0u;
    bool found = false;
    for (u32 idx = 0u; idx < kMsiVectorCount; ++idx) {
        const usize w = as<usize>(idx / 64u);
        const u64 bit = u64{1} << (idx % 64u);
        if ((g_x86_msi_bitmap[w] & bit) == 0u) {
            g_x86_msi_bitmap[w] |= bit;
            chosen = kMsiVectorBase + idx;
            found = true;
            break;
        }
    }
    if (!found) {
        return Error{ErrorCode::Overflow, 0};
    }

    u32 dest_apic_id = 0u;
#if defined(KEEL_FREESTANDING) && defined(__x86_64__)
    const u32 online = online_cpu_count();
    const u32 cpu_idx = (target_cpu < online && target_cpu < kMaxCpus) ? target_cpu : 0u;
    u32 raw_id = cpu_by_id(cpu_idx).hw_id;
    if (raw_id >= 0xFFu) {
        raw_id = cpu_by_id(0u).hw_id; // Avoid xAPIC 0xFF broadcast ID
    }
    if (raw_id >= 0xFFu) {
        const u32 idx = chosen - kMsiVectorBase;
        IrqSpinLockGuard guard(g_x86_msi_lock);
        g_x86_msi_bitmap[as<usize>(idx / 64u)] &= ~(u64{1} << (idx % 64u));
        return Error{ErrorCode::NotSupported, 0};
    }
    dest_apic_id = raw_id;
#else
    dest_apic_id = (target_cpu < 0xFFu) ? target_cpu : 0u;
#endif

    // x86 Physical Destination Mode, Fixed delivery, Edge-triggered, Assert.
    out.address = kLapicMsiDoorbellBase | (as<u64>(dest_apic_id) << 12);
    out.data = chosen;
    out.irq_num = chosen;
    return Error::ok();
}

void x86_free_msi_vector(u32 irq_num) noexcept {
    if (irq_num < kMsiVectorBase || irq_num > kMsiVectorEnd) {
        return;
    }
    const u32 idx = irq_num - kMsiVectorBase;
    const usize w = as<usize>(idx / 64u);
    const u64 bit = u64{1} << (idx % 64u);
    IrqSpinLockGuard guard(g_x86_msi_lock);
    g_x86_msi_bitmap[w] &= ~bit;
}

constinit BoardProfile g_x86_uefi_pc_board{
    StringRef("x86_64-uefi-pc"),
    Limits<u64>::kMax,
    10u, // Generic architectural fallback; specific board profiles use 100+
    nullptr,
    &x86_match_acpi,
    nullptr,
    &x86_alloc_msi_vector,
    &x86_free_msi_vector,
};

} // namespace

const BoardProfile& board_profile_x86_64_uefi_pc() noexcept {
    return g_x86_uefi_pc_board;
}

} // namespace keel::bare
