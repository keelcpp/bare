#pragma once

#include "keel/arena.h"
#include "keel/atomic.h"
#include "keel/core.h"

namespace keel::bare {

inline constexpr u32 kMaxCpus = 64u;

struct alignas(kCacheLineSize) CpuLocal {
    // Must stay at offset 0 so x86_64 `movq %gs:0, reg` loads `self` in one instruction.
    CpuLocal* self = nullptr;
    u32 cpu_id = 0u;
    u32 hw_id = 0u;
    u32 irq_depth = 0u;
    u32 preempt_disable_count = 0u;
    Atomic<bool> online{false};
    bool resched_pending = false;
    u8 pad0[6] = {};
    Atomic<u64> timer_ticks{0u};
    Atomic<u64> irq_dispatched{0u};
    void* current_thread = nullptr;
    void* idle_thread = nullptr;
    Arena* scratch_arenas[2] = {nullptr, nullptr};
    u8 cache_pad[48] = {};
};
static_assert(sizeof(CpuLocal) == 128u, "CpuLocal must be exactly 128 bytes (cache-line multiple)");

void cpu_init_bsp(u32 hw_id) noexcept;
void cpu_init_ap(u32 cpu_id, u32 hw_id) noexcept;
void cpu_mark_online() noexcept;

[[nodiscard]] CpuLocal& current_cpu() noexcept;
[[nodiscard]] CpuLocal& cpu_by_id(u32 cpu_id) noexcept;
[[nodiscard]] u32 current_cpu_id() noexcept;
[[nodiscard]] u32 online_cpu_count() noexcept;
[[nodiscard]] bool in_irq_context() noexcept;

} // namespace keel::bare
