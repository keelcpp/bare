#include "keel/bare/xhci_controller_profile.h"
#include "keel/bare/spinlock.h"
#include "keel/static_array.h"

namespace keel::bare {

namespace {

constexpr usize kMaxXhciProfiles = 16u;

constinit IrqSpinLock g_xhci_prof_lock{};
constinit StaticArray<const XhciControllerProfile*, kMaxXhciProfiles> g_xhci_profiles{};
constinit usize g_xhci_profile_count = 0u;
constinit bool g_xhci_builtins_registered = false;

void register_profile_locked(const XhciControllerProfile& profile) noexcept {
    if (profile.name.empty()) return;
    for (usize i = 0u; i < g_xhci_profile_count; ++i) {
        if (g_xhci_profiles[i] == &profile || g_xhci_profiles[i]->name == profile.name) {
            return;
        }
    }
    if (g_xhci_profile_count < kMaxXhciProfiles) {
        g_xhci_profiles[g_xhci_profile_count++] = &profile;
    }
}

void ensure_builtins_locked() noexcept {
    if (g_xhci_builtins_registered) return;
    g_xhci_builtins_registered = true;
    register_profile_locked(xhci_profile_intel_pch());
    register_profile_locked(xhci_profile_amd_fch());
    register_profile_locked(xhci_profile_qemu());
}

} // namespace

Error register_xhci_controller_profile(const XhciControllerProfile& profile) noexcept {
    if (profile.name.empty() || profile.matches.empty()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(g_xhci_prof_lock);
    ensure_builtins_locked();
    for (usize i = 0u; i < g_xhci_profile_count; ++i) {
        if (g_xhci_profiles[i] == &profile || g_xhci_profiles[i]->name == profile.name) {
            return Error::ok();
        }
    }
    if (g_xhci_profile_count >= kMaxXhciProfiles) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    g_xhci_profiles[g_xhci_profile_count++] = &profile;
    return Error::ok();
}

void register_builtin_xhci_controller_profiles() noexcept {
    IrqSpinLockGuard guard(g_xhci_prof_lock);
    ensure_builtins_locked();
}

const XhciControllerProfile* find_xhci_controller_profile(u16 vendor_id, u16 device_id) noexcept {
    IrqSpinLockGuard guard(g_xhci_prof_lock);
    ensure_builtins_locked();

    const XhciControllerProfile* best = nullptr;
    u32 best_score = 0u;
    for (usize i = 0u; i < g_xhci_profile_count; ++i) {
        const XhciControllerProfile* prof = g_xhci_profiles[i];
        if (!prof) continue;
        for (usize m = 0u; m < prof->matches.size(); ++m) {
            const XhciControllerMatch& match = prof->matches[m];
            if (match.vendor_id != vendor_id) continue;
            const bool exact = (match.device_id == device_id);
            const bool wild = (match.device_id == 0xFFFFu);
            if (!exact && !wild) continue;
            const u32 score = prof->match_priority + (exact ? 1000u : 0u);
            if (!best || score > best_score) {
                best = prof;
                best_score = score;
            }
        }
    }
    return best;
}

} // namespace keel::bare
