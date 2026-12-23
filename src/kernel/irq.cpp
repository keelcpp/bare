#include "keel/bare/irq.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

namespace {

struct IrqSlot {
    Atomic<IrqHandlerFn> handler{nullptr};
    Atomic<void*> ctx{nullptr};
};

constinit IrqSlot g_irq_table[kMaxIrqVectors]{};
constinit IrqSpinLock g_irq_table_lock{};

} // namespace

Error irq_register(u32 irq_num, IrqHandlerFn handler, void* ctx) noexcept {
    if (irq_num >= kMaxIrqVectors || !handler) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(g_irq_table_lock);
    IrqSlot& slot = g_irq_table[irq_num];
    if (slot.handler.load(MemoryOrder::Relaxed) != nullptr) {
        return Error{ErrorCode::AlreadyExists, 0};
    }
    slot.ctx.store(ctx, MemoryOrder::Relaxed);
    slot.handler.store(handler, MemoryOrder::Release);
    return Error::ok();
}

Error irq_unregister(u32 irq_num) noexcept {
    if (irq_num >= kMaxIrqVectors) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(g_irq_table_lock);
    IrqSlot& slot = g_irq_table[irq_num];
    slot.handler.store(nullptr, MemoryOrder::Release);
    slot.ctx.store(nullptr, MemoryOrder::Relaxed);
    return Error::ok();
}

bool irq_dispatch(u32 irq_num) noexcept {
    if (irq_num >= kMaxIrqVectors) {
        return false;
    }
    CpuLocal& cpu = current_cpu();
    ++cpu.irq_depth;
    cpu.irq_dispatched.fetch_add(1u, MemoryOrder::Relaxed);

    IrqSlot& slot = g_irq_table[irq_num];
    const IrqHandlerFn fn = slot.handler.load(MemoryOrder::Acquire);
    if (fn) {
        void* ctx = slot.ctx.load(MemoryOrder::Relaxed);
        fn(irq_num, ctx);
    }

    --cpu.irq_depth;
    return fn != nullptr;
}

#if defined(KEEL_FREESTANDING)

u64 timer_tick_count() noexcept {
    return current_cpu().timer_ticks.load(MemoryOrder::Relaxed);
}

u64 monotonic_ns() noexcept {
    const u64 freq = monotonic_freq_hz();
    if (freq == 0u) return 0u;
    const u64 ticks = monotonic_ticks();
    const u64 sec = ticks / freq;
    const u64 rem = ticks % freq;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / freq;
}

void sleep_us(u64 microseconds) noexcept {
    if (microseconds == 0u) return;
    const u64 start_ns = monotonic_ns();
    const u64 target_delta_ns = microseconds * 1000ULL;
    const u32 hz = timer_freq_hz();
    const u64 tick_ns = (hz > 0u) ? (1000000000ULL / as<u64>(hz)) : 0u;

    for (;;) {
        const u64 now_ns = monotonic_ns();
        const u64 elapsed_ns = (now_ns >= start_ns) ? (now_ns - start_ns) : 0u;
        if (elapsed_ns >= target_delta_ns) {
            break;
        }
        const u64 rem_ns = target_delta_ns - elapsed_ns;
        if (tick_ns > 0u && rem_ns > tick_ns && local_irqs_enabled() && !in_irq_context()) {
            local_irq_disable();
            const u64 chk_ns = monotonic_ns();
            const u64 chk_elapsed = (chk_ns >= start_ns) ? (chk_ns - start_ns) : 0u;
            if (chk_elapsed >= target_delta_ns) {
                local_irq_enable();
                break;
            }
            if (target_delta_ns - chk_elapsed > tick_ns) {
#if defined(__aarch64__)
                // ARMv8 WFI wakes on pending IRQ even with PSTATE.I=1; unmask immediately on wake.
                asm volatile("dsb sy\nwfi\n" ::: "memory");
                local_irq_enable();
#elif defined(__x86_64__)
                // Architectural STI shadow: interrupts become active strictly after HLT enters sleep.
                asm volatile("sti\nhlt\n" ::: "memory");
#elif defined(__riscv)
                asm volatile("fence iorw, iorw\nwfi\n" ::: "memory");
                local_irq_enable();
#elif defined(__loongarch__)
                asm volatile("dbar 0\nidle 0\n" ::: "memory");
                local_irq_enable();
#else
                local_irq_enable();
                cpu_relax();
#endif
            } else {
                local_irq_enable();
                cpu_relax();
            }
        } else {
            cpu_relax();
        }
    }
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
