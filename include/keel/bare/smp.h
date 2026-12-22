#pragma once

#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/result.h"

namespace keel::bare {

enum class IpiKind : u8 {
    Reschedule = 0,
    CallFunction = 1,
};

using SmpCallFn = void (*)(void* ctx) noexcept;

// Executes `fn(ctx)` synchronously on all online secondary CPUs (excluding the caller).
// On Host or single-core systems (`online_cpu_count() <= 1`), this is a safe no-op returning `Error::ok()`.
// Precondition on multi-core bare-metal: caller must have local IRQs enabled (`local_irqs_enabled() == true`)
// and must not be in IRQ context so cross-CPU CallFunction IPIs can never deadlock.
[[nodiscard]] Error smp_call_on_others_sync(SmpCallFn fn, void* ctx = nullptr) noexcept;

#if defined(KEEL_FREESTANDING)
// Boots all discovered secondary CPU cores (allocating Guard-Paged stacks from `pages`).
// Returns the total number of online CPUs (>= 1).
[[nodiscard]] Result<u32> smp_boot_secondary_cpus(PageBitmapAllocator& pages) noexcept;

[[nodiscard]] Error smp_send_ipi(u32 target_cpu_id, IpiKind kind) noexcept;
void smp_broadcast_ipi_others(IpiKind kind) noexcept;
#endif

} // namespace keel::bare
