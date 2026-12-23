#include "keel/bare/board.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

namespace {

constexpr usize kMaxBoardProfiles = 16u;

Error generic_alloc_msi(PcieBdf /*bdf*/, u32 /*target_cpu*/, PcieMsiMessage& /*out*/) noexcept {
    return Error{ErrorCode::NotSupported, 0};
}

void generic_free_msi(u32 /*irq_num*/) noexcept {}

constinit BoardProfile g_generic_board{
    StringRef("generic"),
    Limits<u64>::kMax,
    0u,
    nullptr,
    nullptr,
    nullptr,
    &generic_alloc_msi,
    &generic_free_msi,
};

constinit IrqSpinLock g_board_lock{};
constinit const BoardProfile* g_profiles[kMaxBoardProfiles]{};
constinit usize g_profile_count = 0u;
constinit bool g_builtins_registered = false;
constinit const BoardProfile* g_active_board = &g_generic_board;

void ensure_builtins_locked() noexcept {
    if (g_builtins_registered) return;
    g_builtins_registered = true;
    if (g_profile_count < kMaxBoardProfiles) {
        g_profiles[g_profile_count++] = &board_profile_x86_64_uefi_pc();
    }
    if (g_profile_count < kMaxBoardProfiles) {
        g_profiles[g_profile_count++] = &board_profile_qemu_virt_aarch64();
    }
    if (g_profile_count < kMaxBoardProfiles) {
        g_profiles[g_profile_count++] = &board_profile_qemu_virt_riscv64();
    }
    if (g_profile_count < kMaxBoardProfiles) {
        g_profiles[g_profile_count++] = &board_profile_qemu_virt_loongarch64();
    }
}

} // namespace

void register_builtin_board_profiles() noexcept {
    IrqSpinLockGuard guard(g_board_lock);
    ensure_builtins_locked();
}

Error register_board_profile(const BoardProfile& profile) noexcept {
    if (profile.name.empty()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(g_board_lock);
    ensure_builtins_locked();
    for (usize i = 0u; i < g_profile_count; ++i) {
        if (g_profiles[i] == &profile || g_profiles[i]->name == profile.name) {
            return Error{ErrorCode::AlreadyExists, 0};
        }
    }
    if (g_profile_count >= kMaxBoardProfiles) {
        return Error{ErrorCode::Overflow, 0};
    }
    g_profiles[g_profile_count++] = &profile;
    return Error::ok();
}

usize registered_board_profile_count() noexcept {
    IrqSpinLockGuard guard(g_board_lock);
    ensure_builtins_locked();
    return g_profile_count;
}

const BoardProfile* board_profile_at(usize idx) noexcept {
    IrqSpinLockGuard guard(g_board_lock);
    ensure_builtins_locked();
    return (idx < g_profile_count) ? g_profiles[idx] : nullptr;
}

const BoardProfile& select_board_for_fdt(const FdtSummary& fdt) noexcept {
    const BoardProfile* chosen = &g_generic_board;
    {
        IrqSpinLockGuard guard(g_board_lock);
        ensure_builtins_locked();
        const BoardProfile* best = nullptr;
        for (usize i = 0u; i < g_profile_count; ++i) {
            const BoardProfile* p = g_profiles[i];
            if (p && p->match_fdt && p->match_fdt(fdt)) {
                if (!best || p->match_priority >= best->match_priority) {
                    best = p;
                }
            }
        }
        if (best) {
            chosen = best;
        }
        g_active_board = chosen;
    }
    if (chosen->init_early) {
        keel::discard(chosen->init_early());
    }
    return *chosen;
}

const BoardProfile& select_board_for_acpi(const AcpiInfo& acpi) noexcept {
    const BoardProfile* chosen = &g_generic_board;
    {
        IrqSpinLockGuard guard(g_board_lock);
        ensure_builtins_locked();
        const BoardProfile* best = nullptr;
        for (usize i = 0u; i < g_profile_count; ++i) {
            const BoardProfile* p = g_profiles[i];
            if (p && p->match_acpi && p->match_acpi(acpi)) {
                if (!best || p->match_priority >= best->match_priority) {
                    best = p;
                }
            }
        }
        if (best) {
            chosen = best;
        }
        g_active_board = chosen;
    }
    if (chosen->init_early) {
        keel::discard(chosen->init_early());
    }
    return *chosen;
}

const BoardProfile& active_board_profile() noexcept {
    IrqSpinLockGuard guard(g_board_lock);
    return g_active_board ? *g_active_board : g_generic_board;
}

} // namespace keel::bare
