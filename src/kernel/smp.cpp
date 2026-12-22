#include "keel/bare/smp.h"
#include "keel/atomic.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/sched.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING)

void arch_smp_broadcast_call_ipi() noexcept;

namespace {

// Acquired WITH local IRQs enabled so two CPUs racing smp_call_on_others_sync() never deadlock.
constinit TicketSpinLock g_call_lock{};
constinit SmpCallFn g_call_fn = nullptr;
constinit void* g_call_ctx = nullptr;
constinit Atomic<u64> g_call_pending_mask{0u};
constinit Atomic<u64> g_call_generation{0u};

} // namespace

void smp_handle_resched_ipi() noexcept {
    current_cpu().resched_pending = true;
}

void smp_handle_call_ipi() noexcept {
    const u32 my_id = current_cpu_id();
    if (my_id >= kMaxCpus) {
        return;
    }
    const u64 my_bit = u64{1} << my_id;
    if ((g_call_pending_mask.load(MemoryOrder::Acquire) & my_bit) != 0u) {
        const SmpCallFn fn = g_call_fn;
        void* ctx = g_call_ctx;
        if (fn) {
            fn(ctx);
        }
        // Clear our ack bit strictly AFTER fn(ctx) completes (required for TLB shootdown safety).
        keel::discard(g_call_pending_mask.fetch_and(~my_bit, MemoryOrder::AcqRel));
    }
}

Error smp_call_on_others_sync(SmpCallFn fn, void* ctx) noexcept {
    if (!fn) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (online_cpu_count() <= 1u) {
        return Error::ok();
    }
    if (!local_irqs_enabled() || in_irq_context()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    // Hold TicketSpinLock with local IRQs ENABLED so competing senders still handle incoming IPIs.
    SpinLockGuard lock_guard(g_call_lock);
    PreemptGuard preempt_guard;

    const u32 caller_id = current_cpu_id();
    u64 target_mask = 0u;
    for (u32 i = 0u; i < kMaxCpus; ++i) {
        if (i != caller_id && cpu_by_id(i).online.load(MemoryOrder::Acquire)) {
            target_mask |= (u64{1} << i);
        }
    }
    if (target_mask == 0u) {
        return Error::ok();
    }

    g_call_fn = fn;
    g_call_ctx = ctx;
    g_call_generation.fetch_add(1u, MemoryOrder::Release);
    g_call_pending_mask.store(target_mask, MemoryOrder::Release);

    arch_smp_broadcast_call_ipi();

    while (g_call_pending_mask.load(MemoryOrder::Acquire) != 0u) {
        cpu_relax();
    }
    return Error::ok();
}

#else

Error smp_call_on_others_sync(SmpCallFn fn, void* /*ctx*/) noexcept {
    if (!fn) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    return Error::ok();
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
