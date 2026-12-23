#include "keel/bare/sched.h"
#include "keel/atomic.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/tls.h"
#include "keel/memory.h"

#if defined(KEEL_FREESTANDING)

namespace keel::bare {

#if defined(__aarch64__)
struct alignas(16) ArchThreadContext {
    u64 regs[12]; // x19..x30 (0..95)
    u64 sp;       // 96
    u64 fpcr;     // 104
    u64 dregs[8]; // d8..d15 (112..175)
};
static_assert(sizeof(ArchThreadContext) == 176u, "AArch64 ArchThreadContext must match boot.S");

extern "C" {
void bare_aarch64_context_switch(ArchThreadContext* prev, const ArchThreadContext* next) noexcept;
void bare_aarch64_thread_start() noexcept;
}
#elif defined(__x86_64__)
struct alignas(16) ArchThreadContext {
    u64 rsp;       // 0x00
    u64 rbx;       // 0x08
    u64 rbp;       // 0x10
    u64 rdi;       // 0x18
    u64 rsi;       // 0x20
    u64 r12;       // 0x28
    u64 r13;       // 0x30
    u64 r14;       // 0x38
    u64 r15;       // 0x40
    u32 mxcsr;     // 0x48
    u32 pad;       // 0x4C
    u8 xmm[160];   // 0x50..0xEF (xmm6..xmm15)
};
static_assert(sizeof(ArchThreadContext) == 240u, "x86_64 ArchThreadContext must match gdt_idt.cpp");

extern "C" {
void bare_x86_64_context_switch(ArchThreadContext* prev, const ArchThreadContext* next) noexcept;
void bare_x86_64_thread_start() noexcept;
}
void x86_64_set_kernel_stack_top(u64 rsp0) noexcept;
#elif defined(__riscv)
struct alignas(16) ArchThreadContext {
    u64 ra;       // 0
    u64 sp;       // 8
    u64 s[12];    // 16..104 (s0..s11)
    u64 fs[12];   // 112..200 (fs0..fs11)
    u64 fcsr;     // 208
    u64 pad;      // 216
};
static_assert(sizeof(ArchThreadContext) == 224u, "RISC-V ArchThreadContext must match boot.S");

extern "C" {
void bare_riscv64_context_switch(ArchThreadContext* prev, const ArchThreadContext* next) noexcept;
void bare_riscv64_thread_start() noexcept;
}
#elif defined(__loongarch__)
struct alignas(16) ArchThreadContext {
    u64 ra;       // 0
    u64 sp;       // 8
    u64 fp;       // 16 ($r22)
    u64 s[9];     // 24..88 ($s0..$s8 = $r23..$r31)
    u64 fs[8];    // 96..152 ($fs0..$fs7 = $f24..$f31)
    u64 fcsr;     // 160
    u64 pad;      // 168
};
static_assert(sizeof(ArchThreadContext) == 176u, "LoongArch64 ArchThreadContext must match boot.S");

extern "C" {
void bare_loongarch64_context_switch(ArchThreadContext* prev, const ArchThreadContext* next) noexcept;
void bare_loongarch64_thread_start() noexcept;
}
#endif

namespace {

constexpr u32 kDefaultQuantumTicks = 4u;
constexpr usize kIdleStackPages = 8u;
constexpr usize kFutexWaitStripes = 16u;
constexpr u64 kMuLocked = 1ULL;
constexpr u64 kMuHeadMask = ~u64{7ULL};

enum class ThreadState : u8 {
    Ready = 0,
    Running = 1,
    Blocked = 2,
    Dying = 3,
    Exited = 4,
};

struct alignas(64) KThread {
    ArchThreadContext ctx{};
    u64 tid = 0u;
    FixedString<32> name{};
    ThreadState state = ThreadState::Ready;
    SchedPriority priority = SchedPriority::Normal;
    bool is_idle = false;
    bool owns_guarded_stack = false;
    bool detached = false;
    bool wake_timed_out = false;
    bool on_wait_queue = false;
    bool on_sleep_queue = false;
    u32 quantum_ticks_left = kDefaultQuantumTicks;
    u64 affinity_mask = Limits<u64>::kMax;
    u64 stack_top = 0u;
    GuardedAllocation stack{};
    TlsBlock tls{};
    ThreadStartFn entry_fn = nullptr;
    void* entry_arg = nullptr;
    Arena* scratch_arenas[2] = {nullptr, nullptr};

    // User process binding & safe user-copy exception fixup state.
    void* user_process = nullptr;
    u64 user_pt_root_phys = 0u;
    u64 user_copy_fixup_pc = 0u;
    bool user_copy_faulted = false;
    u64 x86_user_gs_base = 0u;

    // Ready queue / reap list link.
    KThread* rq_next = nullptr;

    // WaitQueue / CondVar intrusive doubly-linked list links.
    KThread* wq_prev = nullptr;
    KThread* wq_next = nullptr;
    KThread** wq_head_ptr = nullptr;
    KThread** wq_tail_ptr = nullptr;

    // Sorted sleep queue links.
    u64 sleep_deadline_ns = 0u;
    KThread* sleep_prev = nullptr;
    KThread* sleep_next = nullptr;

    WaitQueue join_wq{};
};
static_assert(alignof(KThread) >= 8u, "KThread must be >= 8-byte aligned for in-place BareMutex queue");

// Leaf scheduler lock: ALWAYS acquired with local IRQs disabled.
// Never allocate/free memory, print, or send synchronous IPIs while holding g_sched_lock.
constinit TicketSpinLock g_sched_lock{};
constinit Atomic<bool> g_sched_active{false};
constinit PageBitmapAllocator* g_sched_pages = nullptr;

constinit Atomic<u64> g_next_tid{2u};
constinit Atomic<u64> g_context_switches{0u};
constinit Atomic<u32> g_active_threads{0u};
constinit Atomic<u32> g_ready_count{0u};
constinit Atomic<u64> g_ready_cpu_mask{0u};

struct ReadyQueue {
    KThread* head = nullptr;
    KThread* tail = nullptr;
};
constinit ReadyQueue g_ready_queues[3]{}; // [0]=Idle, [1]=Normal, [2]=RealTime

constinit KThread* g_sleep_head = nullptr;
constinit Atomic<bool> g_has_sleepers{false};
constinit Atomic<u64> g_next_sleep_deadline_ns{0u};

constinit KThread* g_zombie_reap_list = nullptr;
constinit Atomic<bool> g_has_zombies{false};

struct alignas(kCacheLineSize) FutexWaitBucket {
    KThread* head = nullptr;
    KThread* tail = nullptr;
    u8 pad[kCacheLineSize - 2u * sizeof(void*)]{};
};
constinit FutexWaitBucket g_futex_buckets[kFutexWaitStripes]{};

[[nodiscard]] FutexWaitBucket& futex_bucket(const Atomic<u64>& state) noexcept {
    usize h = reinterpret_cast<usize>(&state);
    h ^= (h >> 4u);
    h ^= (h >> 9u);
    return g_futex_buckets[h & (kFutexWaitStripes - 1u)];
}

[[nodiscard]] u64 current_sp_page_top() noexcept {
    usize sp = 0u;
#if defined(__aarch64__)
    asm volatile("mov %0, sp" : "=r"(sp));
#elif defined(__x86_64__)
    asm volatile("mov %%rsp, %0" : "=r"(sp));
#elif defined(__riscv)
    asm volatile("mv %0, sp" : "=r"(sp));
#elif defined(__loongarch__)
    asm volatile("move %0, $sp" : "=r"(sp));
#endif
    return (as<u64>(sp) + as<u64>(kPageSize) - 1u) & ~(as<u64>(kPageSize) - 1u);
}

[[nodiscard]] KThread* current_kthread() noexcept {
    return static_cast<KThread*>(current_cpu().current_thread);
}

void arch_switch_ctx(ArchThreadContext* prev, const ArchThreadContext* next) noexcept {
#if defined(__aarch64__)
    bare_aarch64_context_switch(prev, next);
#elif defined(__x86_64__)
    bare_x86_64_context_switch(prev, next);
#elif defined(__riscv)
    bare_riscv64_context_switch(prev, next);
#elif defined(__loongarch__)
    bare_loongarch64_context_switch(prev, next);
#else
    keel::unused(prev);
    keel::unused(next);
#endif
}

void arch_init_thread_context(KThread* t, u64 stack_top) noexcept {
    t->ctx = ArchThreadContext{};
    t->stack_top = stack_top;
#if defined(__aarch64__)
    t->ctx.regs[0] = reinterpret_cast<u64>(t); // x19 = KThread*
    t->ctx.regs[11] = reinterpret_cast<u64>(&bare_aarch64_thread_start); // x30
    t->ctx.sp = stack_top;
    t->ctx.fpcr = 0u;
#elif defined(__x86_64__)
    const u64 ret_slot = stack_top - 8u;
    *reinterpret_cast<u64*>(as<usize>(ret_slot)) = reinterpret_cast<u64>(&bare_x86_64_thread_start);
    t->ctx.rsp = ret_slot;
    t->ctx.r12 = reinterpret_cast<u64>(t); // r12 = KThread*
    t->ctx.mxcsr = 0x1F80u;
#elif defined(__riscv)
    t->ctx.sp = stack_top & ~15ULL;
    t->ctx.s[0] = reinterpret_cast<u64>(t); // s0 = KThread*
    t->ctx.ra = reinterpret_cast<u64>(&bare_riscv64_thread_start);
    t->ctx.fcsr = 0u;
#elif defined(__loongarch__)
    t->ctx.sp = stack_top & ~15ULL;
    t->ctx.s[0] = reinterpret_cast<u64>(t); // $s0 = KThread*
    t->ctx.ra = reinterpret_cast<u64>(&bare_loongarch64_thread_start);
    t->ctx.fcsr = 0u;
#endif
}

[[nodiscard]] usize prio_index(SchedPriority p) noexcept {
    const usize v = as<usize>(to_underlying(p));
    return (v <= 2u) ? v : 1u;
}

[[nodiscard]] u64 normalize_affinity(u64 mask) noexcept {
    return (mask == 0u) ? Limits<u64>::kMax : mask;
}

void refresh_ready_cpu_mask_locked() noexcept {
    u64 mask = 0u;
    for (usize p = 0u; p < 3u; ++p) {
        const KThread* cur = g_ready_queues[p].head;
        while (cur) {
            mask |= cur->affinity_mask;
            cur = cur->rq_next;
        }
    }
    g_ready_cpu_mask.store(mask, MemoryOrder::Release);
}

void enqueue_ready_locked(KThread* t) noexcept {
    t->state = ThreadState::Ready;
    t->rq_next = nullptr;
    ReadyQueue& q = g_ready_queues[prio_index(t->priority)];
    if (q.tail) {
        q.tail->rq_next = t;
    } else {
        q.head = t;
    }
    q.tail = t;
    g_ready_count.fetch_add(1u, MemoryOrder::Release);
    g_ready_cpu_mask.fetch_or(t->affinity_mask, MemoryOrder::Release);
}

[[nodiscard]] KThread* dequeue_ready_for_cpu_locked(u32 cpu_id) noexcept {
    const u64 cpu_bit = (cpu_id < 64u) ? (u64{1} << cpu_id) : 0u;
    for (i32 p = 2; p >= 0; --p) {
        ReadyQueue& q = g_ready_queues[as<usize>(p)];
        KThread* prev = nullptr;
        KThread* cur = q.head;
        while (cur) {
            if ((cur->affinity_mask & cpu_bit) != 0u) {
                if (prev) {
                    prev->rq_next = cur->rq_next;
                } else {
                    q.head = cur->rq_next;
                }
                if (q.tail == cur) {
                    q.tail = prev;
                }
                cur->rq_next = nullptr;
                g_ready_count.fetch_sub(1u, MemoryOrder::Release);
                refresh_ready_cpu_mask_locked();
                return cur;
            }
            prev = cur;
            cur = cur->rq_next;
        }
    }
    return nullptr;
}

void remove_from_wq_locked(KThread* t) noexcept {
    if (!t->on_wait_queue) return;
    if (t->wq_prev) {
        t->wq_prev->wq_next = t->wq_next;
    } else if (t->wq_head_ptr) {
        *t->wq_head_ptr = t->wq_next;
    }
    if (t->wq_next) {
        t->wq_next->wq_prev = t->wq_prev;
    } else if (t->wq_tail_ptr) {
        *t->wq_tail_ptr = t->wq_prev;
    }
    t->wq_prev = nullptr;
    t->wq_next = nullptr;
    t->wq_head_ptr = nullptr;
    t->wq_tail_ptr = nullptr;
    t->on_wait_queue = false;
}

void enqueue_wq_tail_locked(KThread*& head, KThread*& tail, KThread* t) noexcept {
    t->wq_prev = tail;
    t->wq_next = nullptr;
    t->wq_head_ptr = &head;
    t->wq_tail_ptr = &tail;
    if (tail) {
        tail->wq_next = t;
    } else {
        head = t;
    }
    tail = t;
    t->on_wait_queue = true;
}

void enqueue_wq_head_only_locked(KThread*& head, KThread* t) noexcept {
    t->wq_prev = nullptr;
    t->wq_next = head;
    t->wq_head_ptr = &head;
    t->wq_tail_ptr = nullptr;
    if (head) {
        head->wq_prev = t;
    }
    head = t;
    t->on_wait_queue = true;
}

void remove_from_sleep_locked(KThread* t) noexcept {
    if (!t->on_sleep_queue) return;
    if (t->sleep_prev) {
        t->sleep_prev->sleep_next = t->sleep_next;
    } else {
        g_sleep_head = t->sleep_next;
    }
    if (t->sleep_next) {
        t->sleep_next->sleep_prev = t->sleep_prev;
    }
    t->sleep_prev = nullptr;
    t->sleep_next = nullptr;
    t->sleep_deadline_ns = 0u;
    t->on_sleep_queue = false;
    if (g_sleep_head) {
        g_next_sleep_deadline_ns.store(g_sleep_head->sleep_deadline_ns, MemoryOrder::Release);
        g_has_sleepers.store(true, MemoryOrder::Release);
    } else {
        g_next_sleep_deadline_ns.store(0u, MemoryOrder::Release);
        g_has_sleepers.store(false, MemoryOrder::Release);
    }
}

void insert_sleep_locked(KThread* t, u64 deadline_ns) noexcept {
    t->sleep_deadline_ns = deadline_ns;
    t->sleep_prev = nullptr;
    t->sleep_next = nullptr;
    KThread* prev = nullptr;
    KThread* cur = g_sleep_head;
    while (cur && cur->sleep_deadline_ns <= deadline_ns) {
        prev = cur;
        cur = cur->sleep_next;
    }
    t->sleep_prev = prev;
    t->sleep_next = cur;
    if (prev) {
        prev->sleep_next = t;
    } else {
        g_sleep_head = t;
    }
    if (cur) {
        cur->sleep_prev = t;
    }
    t->on_sleep_queue = true;
    g_next_sleep_deadline_ns.store(g_sleep_head->sleep_deadline_ns, MemoryOrder::Release);
    g_has_sleepers.store(true, MemoryOrder::Release);
}

[[nodiscard]] u64 pick_cpu_for_thread_locked(const KThread* t) noexcept {
    const u32 self_id = current_cpu_id();
    const u32 n = online_cpu_count();
    const u64 aff = normalize_affinity(t ? t->affinity_mask : Limits<u64>::kMax);
    const SchedPriority t_prio = t ? t->priority : SchedPriority::Normal;

    // 1. Prefer an idle online CPU matching affinity (local first for lowest latency).
    if (self_id < kMaxCpus && (aff & (u64{1} << self_id)) != 0u) {
        CpuLocal& self_c = cpu_by_id(self_id);
        if (self_c.online.load(MemoryOrder::Acquire) && self_c.current_thread == self_c.idle_thread) {
            self_c.resched_pending = true;
            return 0u;
        }
    }
    for (u32 i = 0u; i < n && i < kMaxCpus; ++i) {
        if (i == self_id || (aff & (u64{1} << i)) == 0u) continue;
        CpuLocal& c = cpu_by_id(i);
        if (c.online.load(MemoryOrder::Acquire) && c.current_thread == c.idle_thread && !c.resched_pending) {
            c.resched_pending = true;
            return u64{1} << i;
        }
    }

    // 2. If waking/spawning a RealTime thread, preempt a lower-priority CPU matching affinity immediately.
    if (t_prio == SchedPriority::RealTime) {
        if (self_id < kMaxCpus && (aff & (u64{1} << self_id)) != 0u) {
            CpuLocal& self_c = cpu_by_id(self_id);
            auto* cur = static_cast<KThread*>(self_c.current_thread);
            if (cur && cur->priority < SchedPriority::RealTime) {
                self_c.resched_pending = true;
                return 0u;
            }
        }
        for (u32 i = 0u; i < n && i < kMaxCpus; ++i) {
            if (i == self_id || (aff & (u64{1} << i)) == 0u) continue;
            CpuLocal& c = cpu_by_id(i);
            if (!c.online.load(MemoryOrder::Acquire) || c.resched_pending) continue;
            auto* cur = static_cast<KThread*>(c.current_thread);
            if (cur && cur->priority < SchedPriority::RealTime) {
                c.resched_pending = true;
                return u64{1} << i;
            }
        }
    }
    return 0u;
}

[[nodiscard]] u64 pick_idle_cpu_mask_locked(u32 max_wake) noexcept {
    if (max_wake == 0u) return 0u;
    const u32 self_id = current_cpu_id();
    const u32 n = online_cpu_count();
    u64 mask = 0u;
    u32 picked = 0u;
    for (u32 i = 0u; i < n && i < kMaxCpus && picked < max_wake; ++i) {
        if (i == self_id) continue;
        CpuLocal& c = cpu_by_id(i);
        if (c.online.load(MemoryOrder::Acquire) && c.current_thread == c.idle_thread && !c.resched_pending) {
            c.resched_pending = true;
            mask |= (u64{1} << i);
            ++picked;
        }
    }
    return mask;
}

void nudge_cpus(u64 cpu_mask) noexcept {
    if (cpu_mask == 0u) return;
    for (u32 i = 0u; i < kMaxCpus; ++i) {
        if ((cpu_mask & (u64{1} << i)) != 0u) {
            keel::discard(smp_send_ipi(i, IpiKind::Reschedule));
        }
    }
}

[[nodiscard]] u64 wake_thread_locked(KThread* t, bool timed_out) noexcept {
    remove_from_wq_locked(t);
    remove_from_sleep_locked(t);
    t->wake_timed_out = timed_out;
    if (t->state == ThreadState::Blocked) {
        enqueue_ready_locked(t);
        return pick_cpu_for_thread_locked(t);
    }
    return 0u;
}

[[nodiscard]] u64 wake_one_wq_locked(KThread*& head, KThread*& tail) noexcept {
    KThread* t = head;
    if (!t) return 0u;
    remove_from_wq_locked(t);
    remove_from_sleep_locked(t);
    t->wake_timed_out = false;
    if (t->state == ThreadState::Blocked) {
        enqueue_ready_locked(t);
        return pick_cpu_for_thread_locked(t);
    }
    keel::unused(tail);
    return 0u;
}

[[nodiscard]] u64 wake_all_wq_locked(KThread*& head) noexcept {
    u64 mask = 0u;
    u32 woke = 0u;
    while (head) {
        KThread* t = head;
        remove_from_wq_locked(t);
        remove_from_sleep_locked(t);
        t->wake_timed_out = false;
        if (t->state == ThreadState::Blocked) {
            enqueue_ready_locked(t);
            mask |= pick_cpu_for_thread_locked(t);
            ++woke;
        }
    }
    if (woke > 0u && mask == 0u) {
        mask |= pick_idle_cpu_mask_locked(woke);
    }
    return mask;
}

[[nodiscard]] u64 finish_switch_in_locked() noexcept {
    u64 nudge_mask = 0u;
    CpuLocal& cpu = current_cpu();
    if (auto* dying = static_cast<KThread*>(cpu.prev_exiting_thread)) {
        cpu.prev_exiting_thread = nullptr;
        dying->state = ThreadState::Exited;
        g_active_threads.fetch_sub(1u, MemoryOrder::Release);
        if (dying->detached) {
            dying->rq_next = g_zombie_reap_list;
            g_zombie_reap_list = dying;
            g_has_zombies.store(true, MemoryOrder::Release);
        } else {
            auto*& jhead = *reinterpret_cast<KThread**>(&dying->join_wq);
            nudge_mask |= wake_all_wq_locked(jhead);
            reinterpret_cast<void**>(&dying->join_wq)[1] = nullptr;
        }
    }
    nudge_mask |= cpu.pending_nudge_mask;
    cpu.pending_nudge_mask = 0u;
    g_sched_lock.unlock();
    return nudge_mask;
}

[[nodiscard]] u64 schedule_switch_locked(KThread* prev) noexcept {
    CpuLocal& cpu = current_cpu();
    const u64 self_bit = (cpu.cpu_id < 64u) ? (u64{1} << cpu.cpu_id) : 0u;
    bool prev_was_running = false;
    bool prev_migrating = false;
    if (prev->state == ThreadState::Running && !prev->is_idle) {
        prev_was_running = true;
        prev_migrating = ((prev->affinity_mask & self_bit) == 0u);
        enqueue_ready_locked(prev);
    }

    KThread* next = dequeue_ready_for_cpu_locked(cpu.cpu_id);
    if (!next) {
        next = static_cast<KThread*>(cpu.idle_thread);
    }
    if (prev_was_running && prev != next && (prev_migrating || (prev->affinity_mask & ~self_bit) != 0u)) {
        cpu.pending_nudge_mask |= pick_cpu_for_thread_locked(prev);
    }
    if (!next || next == prev) {
        prev->state = ThreadState::Running;
        prev->quantum_ticks_left = kDefaultQuantumTicks;
        cpu.resched_pending = false;
        const u64 pending_nudge = cpu.pending_nudge_mask;
        cpu.pending_nudge_mask = 0u;
        g_sched_lock.unlock();
        return pending_nudge;
    }

    next->state = ThreadState::Running;
    next->quantum_ticks_left = kDefaultQuantumTicks;
    cpu.current_thread = next;
    cpu.resched_pending = false;
    g_context_switches.fetch_add(1u, MemoryOrder::Relaxed);

    tls_activate(next->tls);
    cpu.kernel_sp_top = next->stack_top;
#if defined(__x86_64__)
    if (next->stack_top != 0u) {
        x86_64_set_kernel_stack_top(next->stack_top);
    }
    if (prev->user_process != nullptr) {
        u32 lo = 0u, hi = 0u;
        asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000102u));
        prev->x86_user_gs_base = as<u64>(lo) | (as<u64>(hi) << 32);
    }
    {
        const u64 next_ugs = (next->user_process != nullptr) ? next->x86_user_gs_base : 0u;
        const u32 lo = as<u32>(next_ugs & 0xFFFFFFFFULL);
        const u32 hi = as<u32>(next_ugs >> 32);
        asm volatile("wrmsr" : : "c"(0xC0000102u), "a"(lo), "d"(hi) : "memory");
    }
#endif
    mmu_switch_user_root(next->user_pt_root_phys);

    arch_switch_ctx(&prev->ctx, &next->ctx);
    // NOTE: May resume on a DIFFERENT CPU than the one that called arch_switch_ctx!
    return finish_switch_in_locked();
}

void destroy_thread_resources(KThread* t) noexcept {
    if (!t) return;
    Allocator* sys = system_allocator();
    for (usize i = 0u; i < 2u; ++i) {
        if (t->scratch_arenas[i]) {
            t->scratch_arenas[i]->~Arena();
            sys->free_bytes(t->scratch_arenas[i], sizeof(Arena), alignof(Arena));
            t->scratch_arenas[i] = nullptr;
        }
    }
    tls_free_block(t->tls, sys);
    if (t->owns_guarded_stack && g_sched_pages) {
        keel::discard(mmu_free_guarded(*g_sched_pages, t->stack));
        t->owns_guarded_stack = false;
    }
    t->~KThread();
    sys->free_bytes(t, sizeof(KThread), alignof(KThread));
}

[[nodiscard]] Result<KThread*> alloc_kthread(StringRef name, bool is_idle, bool alloc_stack, usize stack_pages,
                                             bool alloc_tls) noexcept {
    Allocator* sys = system_allocator();
    void* mem = sys->try_alloc_bytes(sizeof(KThread), alignof(KThread));
    if (!mem) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    auto* t = ::new (mem) KThread{};
    t->is_idle = is_idle;
    t->name.assign(name);
    if (!is_idle) {
        t->tid = g_next_tid.fetch_add(1u, MemoryOrder::Relaxed);
    }

    if (alloc_tls) {
        auto tls_res = tls_alloc_block(sys);
        if (tls_res.is_err()) {
            t->~KThread();
            sys->free_bytes(t, sizeof(KThread), alignof(KThread));
            return tls_res.error();
        }
        t->tls = tls_res.value();
    }

    if (alloc_stack) {
        if (!g_sched_pages || stack_pages == 0u) {
            tls_free_block(t->tls, sys);
            t->~KThread();
            sys->free_bytes(t, sizeof(KThread), alignof(KThread));
            return Error{ErrorCode::InvalidArgument, 0};
        }
        auto ga_res = mmu_alloc_guarded(*g_sched_pages, stack_pages);
        if (ga_res.is_err()) {
            tls_free_block(t->tls, sys);
            t->~KThread();
            sys->free_bytes(t, sizeof(KThread), alignof(KThread));
            return ga_res.error();
        }
        t->stack = ga_res.value();
        t->owns_guarded_stack = true;
        const u64 top = t->stack.usable_va + as<u64>(stack_pages) * as<u64>(kPageSize);
        arch_init_thread_context(t, top);
    }

    return t;
}

} // namespace

extern "C" [[noreturn]] void bare_thread_bootstrap(KThread* self) noexcept {
    // Finish the switch-in handshake and release g_sched_lock held across arch_switch_ctx.
    const u64 nudge = finish_switch_in_locked();
    local_irq_enable();
    nudge_cpus(nudge);

    if (self->is_idle) {
        sched_ap_idle_loop();
    }

    tls_run_current_thread_inits();

    if (self->entry_fn) {
        self->entry_fn(self->entry_arg);
    }
    tls_run_current_thread_dtors();

    local_irq_disable();
    g_sched_lock.lock();
    self->state = ThreadState::Dying;
    current_cpu().prev_exiting_thread = self;
    keel::discard(schedule_switch_locked(self));
    halt_forever();
}

void preempt_disable() noexcept {
    IrqGuard g;
    ++current_cpu().preempt_disable_count;
}

void preempt_enable() noexcept {
    bool do_yield = false;
    {
        IrqGuard g;
        CpuLocal& cpu = current_cpu();
        if (cpu.preempt_disable_count > 0u) {
            --cpu.preempt_disable_count;
        }
        do_yield = (cpu.preempt_disable_count == 0u &&
                    cpu.resched_pending &&
                    cpu.irq_depth == 0u &&
                    g_sched_active.load(MemoryOrder::Acquire));
    }
    if (do_yield && local_irqs_enabled()) {
        sched_yield();
    }
}

Error sched_init(PageBitmapAllocator& pages) noexcept {
    if (g_sched_active.load(MemoryOrder::Acquire)) {
        return Error::ok();
    }
    g_sched_pages = &pages;

    // 1. Wrap the currently running BSP boot context as thread 1 ("main").
    auto main_res = alloc_kthread("main", false, false, 0u, false);
    if (main_res.is_err()) {
        return main_res.error();
    }
    KThread* main_t = main_res.value();
    main_t->tid = 1u;
    main_t->state = ThreadState::Running;
    main_t->tls = tls_bsp_block();
    main_t->stack_top = current_sp_page_top();
    current_cpu().kernel_sp_top = main_t->stack_top;
#if defined(__x86_64__)
    if (main_t->stack_top != 0u) {
        x86_64_set_kernel_stack_top(main_t->stack_top);
    }
#endif

    // 2. Allocate CPU 0's idle thread with a dedicated Guard-Paged stack.
    auto bsp_idle_res = alloc_kthread("idle0", true, true, kIdleStackPages, true);
    if (bsp_idle_res.is_err()) {
        destroy_thread_resources(main_t);
        return bsp_idle_res.error();
    }
    KThread* bsp_idle = bsp_idle_res.value();
    bsp_idle->state = ThreadState::Running;
    bsp_idle->priority = SchedPriority::Idle;
    bsp_idle->affinity_mask = u64{1} << 0u;
    cpu_by_id(0u).idle_thread = bsp_idle;
    cpu_by_id(0u).current_thread = main_t;

    // 3. Allocate idle thread control blocks for every online AP (they reuse their existing Guard-Paged AP stacks).
    const u32 n = online_cpu_count();
    for (u32 i = 1u; i < n && i < kMaxCpus; ++i) {
        if (!cpu_by_id(i).online.load(MemoryOrder::Acquire)) {
            continue;
        }
        auto ap_idle_res = alloc_kthread("idle-ap", true, false, 0u, true);
        if (ap_idle_res.is_err()) {
            return ap_idle_res.error();
        }
        KThread* ap_idle = ap_idle_res.value();
        ap_idle->state = ThreadState::Running;
        ap_idle->priority = SchedPriority::Idle;
        ap_idle->affinity_mask = u64{1} << i;
        cpu_by_id(i).idle_thread = ap_idle;
    }

    g_active_threads.store(1u, MemoryOrder::Release);
    g_sched_active.store(true, MemoryOrder::Release);

    if (n > 1u) {
        smp_broadcast_ipi_others(IpiKind::Reschedule);
    }
    return Error::ok();
}

bool sched_is_active() noexcept {
    return g_sched_active.load(MemoryOrder::Acquire);
}

SchedStats sched_stats() noexcept {
    return SchedStats{
        g_context_switches.load(MemoryOrder::Relaxed),
        g_active_threads.load(MemoryOrder::Acquire),
        g_ready_count.load(MemoryOrder::Acquire),
    };
}

[[noreturn]] void sched_ap_idle_loop() noexcept {
    while (!g_sched_active.load(MemoryOrder::Acquire)) {
        local_irq_disable();
        if (!g_sched_active.load(MemoryOrder::Acquire)) {
#if defined(__aarch64__)
            asm volatile("dsb sy\nwfi\n" ::: "memory");
            local_irq_enable();
#elif defined(__x86_64__)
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
        }
    }

    CpuLocal& cpu = current_cpu();
    if (!cpu.current_thread && cpu.idle_thread) {
        auto* idle = static_cast<KThread*>(cpu.idle_thread);
        idle->stack_top = current_sp_page_top();
#if defined(__x86_64__)
        if (idle->stack_top != 0u) {
            x86_64_set_kernel_stack_top(idle->stack_top);
        }
#endif
        tls_activate(idle->tls);
        cpu.current_thread = idle;
    }

    for (;;) {
        if (g_has_zombies.load(MemoryOrder::Acquire)) {
            sched_reap_detached();
        }
        local_irq_disable();
        const u32 cid = current_cpu_id();
        const u64 self_bit = (cid < 64u) ? (u64{1} << cid) : 0u;
        if (current_cpu().resched_pending || (g_ready_cpu_mask.load(MemoryOrder::Acquire) & self_bit) != 0u) {
            local_irq_enable();
            sched_yield();
        } else {
#if defined(__aarch64__)
            asm volatile("dsb sy\nwfi\n" ::: "memory");
            local_irq_enable();
#elif defined(__x86_64__)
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
        }
    }
}

void sched_timer_tick() noexcept {
    if (!g_sched_active.load(MemoryOrder::Acquire)) {
        return;
    }

    // Wake any expired sleepers when the head deadline has elapsed.
    if (g_has_sleepers.load(MemoryOrder::Acquire)) {
        const u64 now = monotonic_ns();
        const u64 next_dl = g_next_sleep_deadline_ns.load(MemoryOrder::Acquire);
        if (next_dl != 0u && now >= next_dl) {
            u64 nudge = 0u;
            g_sched_lock.lock();
            while (g_sleep_head && g_sleep_head->sleep_deadline_ns <= now) {
                nudge |= wake_thread_locked(g_sleep_head, true);
            }
            g_sched_lock.unlock();
            nudge_cpus(nudge);
        }
    }

    const u32 cid = current_cpu_id();
    const u64 self_bit = (cid < 64u) ? (u64{1} << cid) : 0u;
    KThread* cur = current_kthread();
    if (!cur || cur->is_idle) {
        if ((g_ready_cpu_mask.load(MemoryOrder::Acquire) & self_bit) != 0u) {
            current_cpu().resched_pending = true;
        }
        return;
    }
    if (cur->quantum_ticks_left > 0u) {
        --cur->quantum_ticks_left;
    }
    if (cur->quantum_ticks_left == 0u) {
        cur->quantum_ticks_left = kDefaultQuantumTicks;
        if ((g_ready_cpu_mask.load(MemoryOrder::Acquire) & self_bit) != 0u) {
            current_cpu().resched_pending = true;
        }
    }
}

void sched_preempt_from_irq() noexcept {
    if (!g_sched_active.load(MemoryOrder::Acquire)) {
        return;
    }
    CpuLocal& cpu = current_cpu();
    if (!cpu.resched_pending || cpu.preempt_disable_count > 0u || !cpu.current_thread) {
        return;
    }
    KThread* cur = static_cast<KThread*>(cpu.current_thread);
    g_sched_lock.lock();
    const u64 nudge = schedule_switch_locked(cur);
    nudge_cpus(nudge);
}

void sched_yield() noexcept {
    if (!g_sched_active.load(MemoryOrder::Acquire) || in_irq_context()) {
        return;
    }
    const IrqState saved = local_irq_save();
    KThread* cur = current_kthread();
    if (!cur || current_cpu().preempt_disable_count > 0u) {
        local_irq_restore(saved);
        return;
    }
    g_sched_lock.lock();
    const u64 nudge = schedule_switch_locked(cur);
    local_irq_restore(saved);
    nudge_cpus(nudge);
}

void sched_sleep_ns(u64 duration_ns) noexcept {
    if (duration_ns == 0u) return;
    if (!g_sched_active.load(MemoryOrder::Acquire) || !local_irqs_enabled() || in_irq_context()) {
        sleep_us((duration_ns + 999ULL) / 1000ULL);
        return;
    }
    const u64 start = monotonic_ns();
    const u64 deadline = (duration_ns > Limits<u64>::kMax - start) ? Limits<u64>::kMax : (start + duration_ns);
    const IrqState saved = local_irq_save();
    KThread* cur = current_kthread();
    if (!cur || cur->is_idle || current_cpu().preempt_disable_count > 0u) {
        local_irq_restore(saved);
        sleep_us((duration_ns + 999ULL) / 1000ULL);
        return;
    }
    g_sched_lock.lock();
    cur->wake_timed_out = false;
    insert_sleep_locked(cur, deadline);
    cur->state = ThreadState::Blocked;
    const u64 nudge = schedule_switch_locked(cur);
    local_irq_restore(saved);
    nudge_cpus(nudge);
}

void sched_reap_detached() noexcept {
    if (!g_has_zombies.load(MemoryOrder::Acquire)) {
        return;
    }
    if (in_irq_context() || !local_irqs_enabled()) {
        return;
    }
    KThread* list = nullptr;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        list = g_zombie_reap_list;
        g_zombie_reap_list = nullptr;
        g_has_zombies.store(false, MemoryOrder::Release);
        g_sched_lock.unlock();
        local_irq_restore(saved);
    }
    while (list) {
        KThread* next = list->rq_next;
        list->rq_next = nullptr;
        destroy_thread_resources(list);
        list = next;
    }
}

u64 current_thread_id() noexcept {
    KThread* cur = current_kthread();
    return cur ? cur->tid : 1u;
}

void set_current_thread_name(StringRef name) noexcept {
    KThread* cur = current_kthread();
    if (cur) {
        cur->name.assign(name);
    }
}

StringRef current_thread_name() noexcept {
    KThread* cur = current_kthread();
    return cur ? cur->name.as_ref() : StringRef("boot");
}

Result<u64> sched_spawn_thread_ex(ThreadStartFn fn, void* arg, const SchedThreadOptions& opts) noexcept {
    if (!fn || !g_sched_active.load(MemoryOrder::Acquire)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    sched_reap_detached();

    auto t_res = alloc_kthread(opts.name, false, true, opts.stack_pages, true);
    if (t_res.is_err()) {
        return t_res.error();
    }
    KThread* t = t_res.value();
    t->entry_fn = fn;
    t->entry_arg = arg;
    t->priority = opts.priority;
    t->affinity_mask = normalize_affinity(opts.cpu_affinity_mask);

    u64 nudge = 0u;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        g_active_threads.fetch_add(1u, MemoryOrder::Release);
        enqueue_ready_locked(t);
        nudge = pick_cpu_for_thread_locked(t);
        g_sched_lock.unlock();
        local_irq_restore(saved);
    }
    nudge_cpus(nudge);
    return reinterpret_cast<u64>(t);
}

Result<u64> sched_spawn_thread(ThreadStartFn fn, void* arg, StringRef name, usize stack_pages) noexcept {
    SchedThreadOptions opts{};
    opts.name = name;
    opts.stack_pages = stack_pages;
    return sched_spawn_thread_ex(fn, arg, opts);
}

void sched_set_current_priority(SchedPriority prio) noexcept {
    bool need_yield = false;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        KThread* cur = current_kthread();
        if (cur && !cur->is_idle) {
            const usize old_p = prio_index(cur->priority);
            const usize new_p = prio_index(prio);
            cur->priority = prio;
            if (new_p < old_p) {
                const u32 cid = current_cpu_id();
                const u64 self_bit = (cid < 64u) ? (u64{1} << cid) : 0u;
                for (usize p = 2u; p > new_p; --p) {
                    const KThread* qcur = g_ready_queues[p].head;
                    while (qcur) {
                        if ((qcur->affinity_mask & self_bit) != 0u) {
                            current_cpu().resched_pending = true;
                            need_yield = true;
                            break;
                        }
                        qcur = qcur->rq_next;
                    }
                    if (need_yield) break;
                }
            }
        }
        g_sched_lock.unlock();
        local_irq_restore(saved);
    }
    if (need_yield && !in_irq_context()) {
        sched_yield();
    }
}

SchedPriority sched_current_priority() noexcept {
    KThread* cur = current_kthread();
    return cur ? cur->priority : SchedPriority::Normal;
}

void sched_set_current_affinity(u64 cpu_affinity_mask) noexcept {
    const u64 norm = normalize_affinity(cpu_affinity_mask);
    bool need_migrate = false;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        KThread* cur = current_kthread();
        if (cur && !cur->is_idle) {
            cur->affinity_mask = norm;
            const u64 self_bit = (current_cpu_id() < 64u) ? (u64{1} << current_cpu_id()) : 0u;
            need_migrate = ((norm & self_bit) == 0u);
        }
        g_sched_lock.unlock();
        local_irq_restore(saved);
    }
    if (need_migrate && !in_irq_context()) {
        sched_yield();
    }
}

u64 sched_current_affinity() noexcept {
    KThread* cur = current_kthread();
    return cur ? cur->affinity_mask : Limits<u64>::kMax;
}

Error sched_join_thread(u64 handle) noexcept {
    if (handle == 0u || !g_sched_active.load(MemoryOrder::Acquire) || in_irq_context()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    auto* target = reinterpret_cast<KThread*>(as<usize>(handle));
    if (target == current_kthread()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    for (;;) {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        if (target->detached) {
            g_sched_lock.unlock();
            local_irq_restore(saved);
            return Error{ErrorCode::InvalidArgument, 0};
        }
        if (target->state == ThreadState::Exited) {
            g_sched_lock.unlock();
            local_irq_restore(saved);
            break;
        }
        KThread* cur = current_kthread();
        auto*& jhead = *reinterpret_cast<KThread**>(&target->join_wq);
        auto*& jtail = reinterpret_cast<KThread**>(&target->join_wq)[1];
        enqueue_wq_tail_locked(jhead, jtail, cur);
        cur->state = ThreadState::Blocked;
        const u64 nudge = schedule_switch_locked(cur);
        local_irq_restore(saved);
        nudge_cpus(nudge);
    }

    destroy_thread_resources(target);
    return Error::ok();
}

Error sched_detach_thread(u64 handle) noexcept {
    if (handle == 0u || !g_sched_active.load(MemoryOrder::Acquire)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    auto* target = reinterpret_cast<KThread*>(as<usize>(handle));
    bool reap_now = false;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        if (target->detached) {
            g_sched_lock.unlock();
            local_irq_restore(saved);
            return Error{ErrorCode::InvalidArgument, 0};
        }
        target->detached = true;
        if (target->state == ThreadState::Exited) {
            target->rq_next = g_zombie_reap_list;
            g_zombie_reap_list = target;
            g_has_zombies.store(true, MemoryOrder::Release);
            reap_now = true;
        }
        g_sched_lock.unlock();
        local_irq_restore(saved);
    }
    if (reap_now) {
        sched_reap_detached();
    }
    return Error::ok();
}

// ============================================================================
// WaitQueue
// ============================================================================

void WaitQueue::wait() noexcept {
    keel::discard(wait_until_ns(0u));
}

bool WaitQueue::wait_until_ns(u64 deadline_ns) noexcept {
    if (!g_sched_active.load(MemoryOrder::Acquire) || in_irq_context()) {
        return false;
    }
    const IrqState saved = local_irq_save();
    g_sched_lock.lock();
    KThread* cur = current_kthread();
    if (!cur || cur->is_idle) {
        g_sched_lock.unlock();
        local_irq_restore(saved);
        return false;
    }
    auto*& head = reinterpret_cast<KThread*&>(m_head);
    auto*& tail = reinterpret_cast<KThread*&>(m_tail);
    cur->wake_timed_out = false;
    enqueue_wq_tail_locked(head, tail, cur);
    if (deadline_ns > 0u) {
        insert_sleep_locked(cur, deadline_ns);
    }
    cur->state = ThreadState::Blocked;
    const u64 nudge = schedule_switch_locked(cur);
    const bool woken = !cur->wake_timed_out;
    local_irq_restore(saved);
    nudge_cpus(nudge);
    return woken;
}

bool WaitQueue::wait_if_equal(const Atomic<u32>& seq, u32 expected_seq, u64 deadline_ns) noexcept {
    if (!g_sched_active.load(MemoryOrder::Acquire) || in_irq_context()) {
        return false;
    }
    if (deadline_ns > 0u && monotonic_ns() >= deadline_ns) {
        return false;
    }
    const IrqState saved = local_irq_save();
    g_sched_lock.lock();
    if (seq.load(MemoryOrder::Acquire) != expected_seq) {
        g_sched_lock.unlock();
        local_irq_restore(saved);
        return true;
    }
    KThread* cur = current_kthread();
    if (!cur || cur->is_idle) {
        g_sched_lock.unlock();
        local_irq_restore(saved);
        return false;
    }
    auto*& head = reinterpret_cast<KThread*&>(m_head);
    auto*& tail = reinterpret_cast<KThread*&>(m_tail);
    cur->wake_timed_out = false;
    enqueue_wq_tail_locked(head, tail, cur);
    if (deadline_ns > 0u) {
        insert_sleep_locked(cur, deadline_ns);
    }
    cur->state = ThreadState::Blocked;
    const u64 nudge = schedule_switch_locked(cur);
    const bool woken = !cur->wake_timed_out;
    local_irq_restore(saved);
    nudge_cpus(nudge);
    return woken;
}

void WaitQueue::wake_one() noexcept {
    u64 nudge = 0u;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        auto*& head = reinterpret_cast<KThread*&>(m_head);
        auto*& tail = reinterpret_cast<KThread*&>(m_tail);
        nudge = wake_one_wq_locked(head, tail);
        g_sched_lock.unlock();
        local_irq_restore(saved);
    }
    nudge_cpus(nudge);
}

void WaitQueue::wake_all() noexcept {
    u64 nudge = 0u;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        auto*& head = reinterpret_cast<KThread*&>(m_head);
        nudge = wake_all_wq_locked(head);
        m_tail = nullptr;
        g_sched_lock.unlock();
        local_irq_restore(saved);
    }
    nudge_cpus(nudge);
}

// ============================================================================
// detail:: BareMutex, BareCondVar, and Per-Thread Scratch Arena Hooks
// ============================================================================

namespace {

// Zero-collision in-place 8-byte FIFO mutex queue packed directly in `Atomic<u64> state`:
// - bit 0 (`kMuLocked`): lock held
// - bits 3..63 (`kMuHeadMask`): pointer to head `KThread` waiter (always >= 8 B aligned)
// - `head->wq_prev`: tail pointer when `head != nullptr`; `wq_next`: forward FIFO link
// Invariant: whenever `head != nullptr`, `state` is mutated ONLY under `g_sched_lock`.
[[nodiscard]] u64 unlock_mutex_locked(Atomic<u64>& state) noexcept {
    for (;;) {
        u64 cur = state.load(MemoryOrder::Acquire);
        auto* head = reinterpret_cast<KThread*>(as<usize>(cur & kMuHeadMask));
        if (!head) {
            if (state.compare_exchange_strong(cur, cur & ~kMuLocked,
                                              MemoryOrder::Release, MemoryOrder::Acquire)) {
                return 0u;
            }
            continue;
        }
        KThread* next_head = head->wq_next;
        if (next_head) {
            next_head->wq_prev = head->wq_prev;
        }
        const u64 desired = as<u64>(reinterpret_cast<usize>(next_head));
        if (!state.compare_exchange_strong(cur, desired,
                                          MemoryOrder::AcqRel, MemoryOrder::Acquire)) {
            continue;
        }
        head->wq_next = nullptr;
        head->wq_prev = nullptr;
        head->on_wait_queue = false;
        remove_from_sleep_locked(head);
        head->wake_timed_out = false;
        if (head->state == ThreadState::Blocked) {
            enqueue_ready_locked(head);
            return pick_cpu_for_thread_locked(head);
        }
        return 0u;
    }
}

} // namespace

namespace detail {

void bare_mutex_lock(Atomic<u64>& state) noexcept {
    u64 expected = 0u;
    if (state.compare_exchange_strong(expected, kMuLocked, MemoryOrder::AcqRel, MemoryOrder::Acquire)) {
        return;
    }
    for (u32 spin = 0u; spin < 64u; ++spin) {
        expected = 0u;
        if (state.compare_exchange_strong(expected, kMuLocked, MemoryOrder::AcqRel, MemoryOrder::Acquire)) {
            return;
        }
        cpu_relax();
    }

    for (;;) {
        u64 cur = state.load(MemoryOrder::Acquire);
        if (cur == 0u) {
            if (state.compare_exchange_strong(cur, kMuLocked, MemoryOrder::AcqRel, MemoryOrder::Acquire)) {
                return;
            }
            continue;
        }

        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        cur = state.load(MemoryOrder::Acquire);
        if ((cur & kMuLocked) == 0u) {
            if (state.compare_exchange_strong(cur, cur | kMuLocked, MemoryOrder::AcqRel, MemoryOrder::Acquire)) {
                g_sched_lock.unlock();
                local_irq_restore(saved);
                return;
            }
            g_sched_lock.unlock();
            local_irq_restore(saved);
            continue;
        }
        KThread* self = current_kthread();
        if (!self || self->is_idle || !g_sched_active.load(MemoryOrder::Acquire) || in_irq_context()) {
            g_sched_lock.unlock();
            local_irq_restore(saved);
            cpu_relax();
            continue;
        }
        auto* head = reinterpret_cast<KThread*>(as<usize>(cur & kMuHeadMask));
        if (!head) {
            self->wq_next = nullptr;
            self->wq_prev = self;
            self->on_wait_queue = true;
            const u64 desired = (cur & kMuLocked) | as<u64>(reinterpret_cast<usize>(self));
            if (!state.compare_exchange_strong(cur, desired, MemoryOrder::AcqRel, MemoryOrder::Acquire)) {
                self->wq_prev = nullptr;
                self->on_wait_queue = false;
                g_sched_lock.unlock();
                local_irq_restore(saved);
                continue;
            }
        } else {
            KThread* tail = head->wq_prev;
            self->wq_next = nullptr;
            self->wq_prev = nullptr;
            self->on_wait_queue = true;
            tail->wq_next = self;
            head->wq_prev = self;
        }
        self->state = ThreadState::Blocked;
        const u64 nudge = schedule_switch_locked(self);
        local_irq_restore(saved);
        nudge_cpus(nudge);
    }
}

bool bare_mutex_try_lock(Atomic<u64>& state) noexcept {
    u64 expected = 0u;
    return state.compare_exchange_strong(expected, kMuLocked, MemoryOrder::AcqRel, MemoryOrder::Acquire);
}

void bare_mutex_unlock(Atomic<u64>& state) noexcept {
    u64 expected = kMuLocked;
    if (state.compare_exchange_strong(expected, 0u, MemoryOrder::Release, MemoryOrder::Acquire)) {
        return;
    }
    u64 nudge = 0u;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        nudge = unlock_mutex_locked(state);
        g_sched_lock.unlock();
        local_irq_restore(saved);
    }
    nudge_cpus(nudge);
}

bool bare_condvar_wait(u64& cv_slot, Atomic<u64>& mu_state, u64 deadline_ns) noexcept {
    if (!g_sched_active.load(MemoryOrder::Acquire) || in_irq_context()) {
        bare_mutex_unlock(mu_state);
        bare_mutex_lock(mu_state);
        return false;
    }

    bool woken = false;
    u64 switch_nudge = 0u;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        KThread* self = current_kthread();
        if (!self || self->is_idle) {
            g_sched_lock.unlock();
            local_irq_restore(saved);
            return false;
        }
        auto*& head = reinterpret_cast<KThread*&>(cv_slot);
        self->wake_timed_out = false;
        enqueue_wq_head_only_locked(head, self);
        if (deadline_ns > 0u) {
            insert_sleep_locked(self, deadline_ns);
        }
        // Release the mutex strictly AFTER enqueuing onto cv_slot under g_sched_lock (zero lost wakeup).
        // Defer the unlock IPI to the incoming thread on this CPU (or next==prev exit) so it fires immediately.
        current_cpu().pending_nudge_mask |= unlock_mutex_locked(mu_state);
        self->state = ThreadState::Blocked;
        switch_nudge = schedule_switch_locked(self);
        woken = !self->wake_timed_out;
        local_irq_restore(saved);
    }
    nudge_cpus(switch_nudge);
    bare_mutex_lock(mu_state);
    return woken;
}

void bare_condvar_notify_one(u64& cv_slot) noexcept {
    u64 nudge = 0u;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        auto*& head = reinterpret_cast<KThread*&>(cv_slot);
        KThread* null_tail = nullptr;
        nudge = wake_one_wq_locked(head, null_tail);
        g_sched_lock.unlock();
        local_irq_restore(saved);
    }
    nudge_cpus(nudge);
}

void bare_condvar_notify_all(u64& cv_slot) noexcept {
    u64 nudge = 0u;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        auto*& head = reinterpret_cast<KThread*&>(cv_slot);
        nudge = wake_all_wq_locked(head);
        g_sched_lock.unlock();
        local_irq_restore(saved);
    }
    nudge_cpus(nudge);
}

void bare_futex_wait(const Atomic<u64>& state, u64 expected_val) noexcept {
    if (!g_sched_active.load(MemoryOrder::Acquire) || in_irq_context()) {
        cpu_relax();
        return;
    }
    FutexWaitBucket& bucket = futex_bucket(state);
    const IrqState saved = local_irq_save();
    g_sched_lock.lock();
    if (state.load(MemoryOrder::Acquire) != expected_val) {
        g_sched_lock.unlock();
        local_irq_restore(saved);
        return;
    }
    KThread* self = current_kthread();
    if (!self || self->is_idle) {
        g_sched_lock.unlock();
        local_irq_restore(saved);
        cpu_relax();
        return;
    }
    enqueue_wq_tail_locked(bucket.head, bucket.tail, self);
    self->state = ThreadState::Blocked;
    const u64 nudge = schedule_switch_locked(self);
    local_irq_restore(saved);
    nudge_cpus(nudge);
}

void bare_futex_wake_all(const Atomic<u64>& state) noexcept {
    FutexWaitBucket& bucket = futex_bucket(state);
    u64 nudge = 0u;
    {
        const IrqState saved = local_irq_save();
        g_sched_lock.lock();
        nudge = wake_all_wq_locked(bucket.head);
        bucket.tail = nullptr;
        g_sched_lock.unlock();
        local_irq_restore(saved);
    }
    nudge_cpus(nudge);
}

Arena** sched_current_thread_scratch_slots() noexcept {
    if (!g_sched_active.load(MemoryOrder::Acquire) || in_irq_context()) {
        return nullptr;
    }
    KThread* cur = current_kthread();
    if (!cur || cur->is_idle) {
        return nullptr;
    }
    return &cur->scratch_arenas[0];
}

} // namespace detail

void sched_bind_current_user_process(void* proc, u64 user_pt_root_phys) noexcept {
    const IrqState saved = local_irq_save();
    KThread* cur = current_kthread();
    if (cur) {
        cur->user_process = proc;
        cur->user_pt_root_phys = user_pt_root_phys;
        cur->x86_user_gs_base = 0u;
    }
    mmu_switch_user_root(user_pt_root_phys);
    local_irq_restore(saved);
}

void* sched_current_user_process() noexcept {
    const IrqState saved = local_irq_save();
    KThread* cur = current_kthread();
    void* p = cur ? cur->user_process : nullptr;
    local_irq_restore(saved);
    return p;
}

u64 sched_current_kernel_stack_top() noexcept {
    const IrqState saved = local_irq_save();
    KThread* cur = current_kthread();
    const u64 top = cur ? cur->stack_top : 0u;
    local_irq_restore(saved);
    return top;
}

void sched_arm_user_copy_fixup(u64 resume_pc) noexcept {
    KThread* cur = current_kthread();
    if (!cur) return;
    cur->user_copy_faulted = false;
    cur->user_copy_fixup_pc = resume_pc;
}

void sched_clear_user_copy_fixup() noexcept {
    KThread* cur = current_kthread();
    if (!cur) return;
    cur->user_copy_fixup_pc = 0u;
}

bool sched_try_recover_user_copy_fault(u64& out_resume_pc) noexcept {
    KThread* cur = current_kthread();
    if (!cur || cur->user_copy_fixup_pc == 0u) return false;
    out_resume_pc = cur->user_copy_fixup_pc;
    cur->user_copy_fixup_pc = 0u;
    cur->user_copy_faulted = true;
    return true;
}

bool sched_user_copy_faulted() noexcept {
    KThread* cur = current_kthread();
    return cur ? cur->user_copy_faulted : false;
}

[[noreturn]] void sched_exit_current_thread() noexcept {
    KThread* self = current_kthread();
    if (!self) halt_forever();
    self->user_copy_fixup_pc = 0u;
    self->user_process = nullptr;
    self->user_pt_root_phys = 0u;
    local_irq_disable();
    mmu_switch_user_root(0u);
    tls_activate(self->tls);
    g_sched_lock.lock();
    self->state = ThreadState::Dying;
    current_cpu().prev_exiting_thread = self;
    keel::discard(schedule_switch_locked(self));
    halt_forever();
}

} // namespace keel::bare

extern "C" {
void bare_sched_arm_user_copy_fixup(keel::u64 resume_pc) noexcept {
    keel::bare::sched_arm_user_copy_fixup(resume_pc);
}

void bare_sched_clear_user_copy_fixup() noexcept {
    keel::bare::sched_clear_user_copy_fixup();
}
} // extern "C"

#else // !KEEL_FREESTANDING

namespace keel::bare {

void preempt_disable() noexcept {}
void preempt_enable() noexcept {}
Error sched_init(PageBitmapAllocator&) noexcept { return Error::ok(); }
bool sched_is_active() noexcept { return false; }
SchedStats sched_stats() noexcept { return SchedStats{}; }
[[noreturn]] void sched_ap_idle_loop() noexcept { for (;;) {} }
void sched_timer_tick() noexcept {}
void sched_preempt_from_irq() noexcept {}
void sched_yield() noexcept {}
void sched_sleep_ns(u64) noexcept {}
void sched_reap_detached() noexcept {}
u64 current_thread_id() noexcept { return 1u; }
void set_current_thread_name(StringRef) noexcept {}
StringRef current_thread_name() noexcept { return "host"; }
Result<u64> sched_spawn_thread(ThreadStartFn, void*, StringRef, usize) noexcept {
    return Error{ErrorCode::NotSupported, 0};
}
Result<u64> sched_spawn_thread_ex(ThreadStartFn, void*, const SchedThreadOptions&) noexcept {
    return Error{ErrorCode::NotSupported, 0};
}
void sched_set_current_priority(SchedPriority) noexcept {}
SchedPriority sched_current_priority() noexcept { return SchedPriority::Normal; }
void sched_set_current_affinity(u64) noexcept {}
u64 sched_current_affinity() noexcept { return Limits<u64>::kMax; }
Error sched_join_thread(u64) noexcept { return Error{ErrorCode::NotSupported, 0}; }
Error sched_detach_thread(u64) noexcept { return Error{ErrorCode::NotSupported, 0}; }
void WaitQueue::wait() noexcept {}
bool WaitQueue::wait_until_ns(u64) noexcept { return false; }
bool WaitQueue::wait_if_equal(const Atomic<u32>&, u32, u64) noexcept { return false; }
void WaitQueue::wake_one() noexcept {}
void WaitQueue::wake_all() noexcept {}

namespace detail {
void bare_mutex_lock(Atomic<u64>&) noexcept {}
bool bare_mutex_try_lock(Atomic<u64>&) noexcept { return true; }
void bare_mutex_unlock(Atomic<u64>&) noexcept {}
bool bare_condvar_wait(u64&, Atomic<u64>&, u64) noexcept { return false; }
void bare_condvar_notify_one(u64&) noexcept {}
void bare_condvar_notify_all(u64&) noexcept {}
void bare_futex_wait(const Atomic<u64>&, u64) noexcept {}
void bare_futex_wake_all(const Atomic<u64>&) noexcept {}
Arena** sched_current_thread_scratch_slots() noexcept { return nullptr; }
} // namespace detail

void sched_bind_current_user_process(void*, u64) noexcept {}
void* sched_current_user_process() noexcept { return nullptr; }
u64 sched_current_kernel_stack_top() noexcept { return 0u; }
void sched_arm_user_copy_fixup(u64) noexcept {}
void sched_clear_user_copy_fixup() noexcept {}
bool sched_try_recover_user_copy_fault(u64&) noexcept { return false; }
bool sched_user_copy_faulted() noexcept { return false; }
[[noreturn]] void sched_exit_current_thread() noexcept { for (;;) {} }

} // namespace keel::bare

#endif // KEEL_FREESTANDING
