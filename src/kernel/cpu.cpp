#include "keel/bare/cpu.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

namespace {

alignas(kCacheLineSize) constinit CpuLocal g_cpus[kMaxCpus]{};
constinit Atomic<u32> g_online_cpus{0u};

#if defined(KEEL_FREESTANDING) && defined(__x86_64__)
constinit Atomic<bool> g_gs_ready{false};

inline void wrmsr_cpu(u32 msr, u64 val) noexcept {
    const u32 lo = as<u32>(val & 0xFFFFFFFFULL);
    const u32 hi = as<u32>(val >> 32);
    asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}
#endif

#if !defined(KEEL_FREESTANDING)
thread_local bool g_host_irqs_enabled = true;
#endif

void init_cpu_slot(u32 cpu_id, u32 hw_id, bool mark_online) noexcept {
    if (cpu_id >= kMaxCpus) return;
    CpuLocal& slot = g_cpus[cpu_id];
    slot.self = &slot;
    slot.cpu_id = cpu_id;
    slot.hw_id = hw_id;
    slot.irq_depth = 0u;
    slot.preempt_disable_count = 0u;
    slot.resched_pending = false;
    if (mark_online) {
        const bool was_online = slot.online.exchange(true, MemoryOrder::AcqRel);
        if (!was_online) {
            g_online_cpus.fetch_add(1u, MemoryOrder::Release);
        }
    } else {
        slot.online.store(false, MemoryOrder::Release);
    }

#if defined(KEEL_FREESTANDING) && defined(__aarch64__)
    asm volatile("msr tpidr_el1, %0" : : "r"(&slot) : "memory");
#elif defined(KEEL_FREESTANDING) && defined(__x86_64__)
    const u64 base = reinterpret_cast<u64>(&slot);
    wrmsr_cpu(0xC0000101u, base); // IA32_GS_BASE (kernel CpuLocal*)
    wrmsr_cpu(0xC0000102u, 0u);   // IA32_KERNEL_GS_BASE (user GS_BASE = 0 while in Ring 0)
    if (cpu_id == 0u) {
        g_gs_ready.store(true, MemoryOrder::Release);
    }
#elif defined(KEEL_FREESTANDING) && defined(__riscv)
    if (cpu_id == 0u) {
        CpuLocal* p = &slot;
        asm volatile("mv gp, %0\ncsrw sscratch, zero" : : "r"(p) : "memory");
    }
#elif defined(KEEL_FREESTANDING) && defined(__loongarch__)
    if (cpu_id == 0u) {
        u64 p = reinterpret_cast<u64>(&slot);
        asm volatile("csrwr %0, 0x31" : "+r"(p) : : "memory");
    }
#endif
}

} // namespace

#if !defined(KEEL_FREESTANDING)
bool local_irqs_enabled() noexcept {
    return g_host_irqs_enabled;
}

void local_irq_enable() noexcept {
    g_host_irqs_enabled = true;
}

void local_irq_disable() noexcept {
    g_host_irqs_enabled = false;
}

IrqState local_irq_save() noexcept {
    const bool prev = g_host_irqs_enabled;
    g_host_irqs_enabled = false;
    return prev ? 1u : 0u;
}

void local_irq_restore(IrqState saved) noexcept {
    if (saved != 0u) {
        g_host_irqs_enabled = true;
    }
}
#endif

void cpu_init_bsp(u32 hw_id) noexcept {
    init_cpu_slot(0u, hw_id, true);
}

void cpu_init_ap(u32 cpu_id, u32 hw_id) noexcept {
    if (cpu_id == 0u || cpu_id >= kMaxCpus) return;
    init_cpu_slot(cpu_id, hw_id, false);
}

void cpu_mark_online() noexcept {
    CpuLocal& slot = current_cpu();
    const bool was_online = slot.online.exchange(true, MemoryOrder::AcqRel);
    if (!was_online) {
        g_online_cpus.fetch_add(1u, MemoryOrder::Release);
    }
}

CpuLocal& current_cpu() noexcept {
#if defined(KEEL_FREESTANDING) && defined(__aarch64__)
    CpuLocal* ptr = nullptr;
    asm volatile("mrs %0, tpidr_el1" : "=r"(ptr));
    return ptr ? *ptr : g_cpus[0];
#elif defined(KEEL_FREESTANDING) && defined(__x86_64__)
    if (!g_gs_ready.load(MemoryOrder::Acquire)) {
        return g_cpus[0];
    }
    CpuLocal* ptr = nullptr;
    asm volatile("movq %%gs:0, %0" : "=r"(ptr));
    return ptr ? *ptr : g_cpus[0];
#elif defined(KEEL_FREESTANDING) && defined(__riscv)
    CpuLocal* ptr = nullptr;
    asm volatile("mv %0, gp" : "=r"(ptr));
    return ptr ? *ptr : g_cpus[0];
#elif defined(KEEL_FREESTANDING) && defined(__loongarch__)
    CpuLocal* ptr = nullptr;
    asm volatile("csrrd %0, 0x31" : "=r"(ptr));
    return ptr ? *ptr : g_cpus[0];
#else
    if (!g_cpus[0].self) {
        g_cpus[0].self = &g_cpus[0];
        g_cpus[0].cpu_id = 0u;
        g_cpus[0].online.store(true, MemoryOrder::Release);
        u32 expected = 0u;
        keel::discard(g_online_cpus.compare_exchange_strong(expected, 1u, MemoryOrder::Release, MemoryOrder::Relaxed));
    }
    return g_cpus[0];
#endif
}

CpuLocal& cpu_by_id(u32 cpu_id) noexcept {
    if (cpu_id >= kMaxCpus) return g_cpus[0];
    return g_cpus[cpu_id];
}

u32 current_cpu_id() noexcept {
    return current_cpu().cpu_id;
}

u32 online_cpu_count() noexcept {
    const u32 count = g_online_cpus.load(MemoryOrder::Acquire);
#if !defined(KEEL_FREESTANDING)
    return (count == 0u) ? 1u : count;
#else
    return count;
#endif
}

bool in_irq_context() noexcept {
    return current_cpu().irq_depth > 0u;
}

} // namespace keel::bare
