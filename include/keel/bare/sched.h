#pragma once

#include "keel/arena.h"
#include "keel/atomic.h"
#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/result.h"
#include "keel/string.h"

namespace keel::bare {

void preempt_disable() noexcept;
void preempt_enable() noexcept;

class PreemptGuard {
public:
    PreemptGuard() noexcept { preempt_disable(); }
    ~PreemptGuard() noexcept { preempt_enable(); }

    PreemptGuard(const PreemptGuard&) = delete;
    PreemptGuard& operator=(const PreemptGuard&) = delete;
    PreemptGuard(PreemptGuard&&) = delete;
    PreemptGuard& operator=(PreemptGuard&&) = delete;
};

enum class SchedPriority : u8 {
    Idle = 0,
    Normal = 1,
    RealTime = 2,
};

struct SchedThreadOptions {
    StringRef name{};
    usize stack_pages = 32u;
    SchedPriority priority = SchedPriority::Normal;
    u64 cpu_affinity_mask = 0u; // 0 = any online CPU
};

struct SchedStats {
    u64 context_switches = 0u;
    u32 active_threads = 0u;
    u32 ready_threads = 0u;
};

using ThreadStartFn = void (*)(void* arg) noexcept;

// Initializes the preemptive SMP scheduler on top of the active MMU and online CPUs.
[[nodiscard]] Error sched_init(PageBitmapAllocator& pages) noexcept;
[[nodiscard]] bool sched_is_active() noexcept;
[[nodiscard]] SchedStats sched_stats() noexcept;

// Idle entry loop executed by APs after local GICC/LAPIC and timer startup.
[[noreturn]] void sched_ap_idle_loop() noexcept;

// Called from each CPU's periodic timer ISR and right after EOI on IRQ return.
void sched_timer_tick() noexcept;
void sched_preempt_from_irq() noexcept;

void sched_yield() noexcept;
void sched_sleep_ns(u64 duration_ns) noexcept;
void sched_reap_detached() noexcept;

[[nodiscard]] u64 current_thread_id() noexcept;
void set_current_thread_name(StringRef name) noexcept;
[[nodiscard]] StringRef current_thread_name() noexcept;

[[nodiscard]] Result<u64> sched_spawn_thread(ThreadStartFn fn,
                                             void* arg,
                                             StringRef name = {},
                                             usize stack_pages = 32u) noexcept;
[[nodiscard]] Result<u64> sched_spawn_thread_ex(ThreadStartFn fn,
                                                void* arg,
                                                const SchedThreadOptions& opts) noexcept;
void sched_set_current_priority(SchedPriority prio) noexcept;
[[nodiscard]] SchedPriority sched_current_priority() noexcept;
void sched_set_current_affinity(u64 cpu_affinity_mask) noexcept;
[[nodiscard]] u64 sched_current_affinity() noexcept;
[[nodiscard]] Error sched_join_thread(u64 handle) noexcept;
[[nodiscard]] Error sched_detach_thread(u64 handle) noexcept;

// Zero-allocation intrusive wait queue for blocking synchronization and timed waits.
class WaitQueue {
public:
    constexpr WaitQueue() noexcept = default;
    ~WaitQueue() noexcept = default;

    WaitQueue(const WaitQueue&) = delete;
    WaitQueue& operator=(const WaitQueue&) = delete;
    WaitQueue(WaitQueue&&) = delete;
    WaitQueue& operator=(WaitQueue&&) = delete;

    void wait() noexcept;
    // Returns true if woken explicitly, false if `deadline_ns` expired.
    [[nodiscard]] bool wait_until_ns(u64 deadline_ns) noexcept;
    // Atomically verifies `seq.load(Acquire) == expected_seq` under the scheduler lock before sleeping.
    // Returns true if `seq` already changed or woken explicitly; false if `deadline_ns` expired.
    [[nodiscard]] bool wait_if_equal(const Atomic<u32>& seq, u32 expected_seq, u64 deadline_ns = 0u) noexcept;
    void wake_one() noexcept;
    void wake_all() noexcept;

private:
    void* m_head = nullptr;
    void* m_tail = nullptr;
};

namespace detail {

// Internal bare-metal blocking primitives backing keel::Mutex, keel::CondVar, and per-thread scratch arenas.
void bare_mutex_lock(Atomic<u64>& state) noexcept;
[[nodiscard]] bool bare_mutex_try_lock(Atomic<u64>& state) noexcept;
void bare_mutex_unlock(Atomic<u64>& state) noexcept;

// Returns true if woken explicitly, false on deadline timeout (`deadline_ns == 0` waits indefinitely).
[[nodiscard]] bool bare_condvar_wait(u64& cv_slot, Atomic<u64>& mu_state, u64 deadline_ns) noexcept;
void bare_condvar_notify_one(u64& cv_slot) noexcept;
void bare_condvar_notify_all(u64& cv_slot) noexcept;

// Internal atomic wait/wake primitives backing SharedMutex with zero polling.
void bare_futex_wait(const Atomic<u64>& state, u64 expected_val) noexcept;
void bare_futex_wake_all(const Atomic<u64>& state) noexcept;

// Returns pointer to the calling non-idle thread's 2-slot scratch arena array, or nullptr in IRQ/early boot.
[[nodiscard]] Arena** sched_current_thread_scratch_slots() noexcept;

} // namespace detail

// Per-thread user process binding, safe user-copy fault fixup, and immediate self-exit hooks.
void sched_bind_current_user_process(void* proc, u64 user_pt_root_phys) noexcept;
[[nodiscard]] void* sched_current_user_process() noexcept;
[[nodiscard]] u64 sched_current_kernel_stack_top() noexcept;
void sched_arm_user_copy_fixup(u64 resume_pc) noexcept;
void sched_clear_user_copy_fixup() noexcept;
[[nodiscard]] bool sched_try_recover_user_copy_fault(u64& out_resume_pc) noexcept;
[[nodiscard]] bool sched_user_copy_faulted() noexcept;
[[noreturn]] void sched_exit_current_thread() noexcept;

} // namespace keel::bare
