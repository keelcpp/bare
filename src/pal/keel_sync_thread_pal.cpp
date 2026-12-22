#include "keel/atomic.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/irq.h"
#include "keel/bare/sched.h"
#include "keel/calendar.h"
#include "keel/memory.h"
#include "keel/small_array.h"
#include "keel/sync.h"
#include "keel/sysinfo.h"
#include "keel/thread.h"
#include "keel/thread_pool.h"
#include "keel/time.h"

namespace keel {

// ============================================================================
// <keel/time.h>
// ============================================================================

u64 monotonic_ns() noexcept {
    return bare::monotonic_ns();
}

i64 wall_clock_ns() noexcept {
    // Baseline Unix epoch offset until RTC/NTP driver is brought up in later milestones.
    return as<i64>(bare::monotonic_ns());
}

namespace {

[[nodiscard]] CalendarTime epoch_ns_to_calendar(i64 ns) noexcept {
    constexpr i64 kNsPerSec = 1000000000LL;
    constexpr i64 kSecPerDay = 86400LL;
    i64 sec = ns / kNsPerSec;
    i64 rem_ns = ns % kNsPerSec;
    if (rem_ns < 0) {
        --sec;
        rem_ns += kNsPerSec;
    }
    i64 days = sec / kSecPerDay;
    i64 day_sec = sec % kSecPerDay;
    if (day_sec < 0) {
        --days;
        day_sec += kSecPerDay;
    }
    i64 year = 1970;
    i32 month = 1;
    i32 day = 1;
    civil_from_days(days, year, month, day);
    return CalendarTime{
        .year = as<i32>(year),
        .month = month,
        .day = day,
        .hour = as<i32>(day_sec / 3600LL),
        .minute = as<i32>((day_sec % 3600LL) / 60LL),
        .second = as<i32>(day_sec % 60LL),
        .millisecond = as<i32>(rem_ns / 1000000LL),
        .day_of_week = day_of_week_sun0(days),
        .day_of_year = day_of_year(year, month, day),
    };
}

} // namespace

CalendarTime utc_time() noexcept {
    return epoch_ns_to_calendar(wall_clock_ns());
}

CalendarTime local_time() noexcept {
    return utc_time();
}

void sleep_ns(u64 ns) noexcept {
    if (ns == 0u) return;
    if (bare::sched_is_active() && bare::local_irqs_enabled() && !bare::in_irq_context()) {
        bare::sched_sleep_ns(ns);
    } else {
        bare::sleep_us((ns + 999ULL) / 1000ULL);
    }
}

// ============================================================================
// <keel/sync.h>
// ============================================================================

static_assert(sizeof(Atomic<u64>) <= detail::kMutexStorageSize &&
                  alignof(Atomic<u64>) <= detail::kSyncStorageAlign,
              "Mutex storage too small for Atomic<u64>");
static_assert(sizeof(Atomic<u64>) <= detail::kSharedMutexStorageSize &&
                  alignof(Atomic<u64>) <= detail::kSyncStorageAlign,
              "SharedMutex storage too small for Atomic<u64>");
static_assert(sizeof(u64) <= detail::kCondVarStorageSize &&
                  alignof(u64) <= detail::kSyncStorageAlign,
              "CondVar storage too small for u64");

namespace {

inline Atomic<u64>* as_mu(u8* buf) noexcept {
    return reinterpret_cast<Atomic<u64>*>(buf);
}

inline u64* as_cv(u8* buf) noexcept {
    return reinterpret_cast<u64*>(buf);
}

constexpr u64 kRwWriterBit = u64{1} << 63;
constexpr u64 kRwWriterWaitBit = u64{1} << 62;
constexpr u64 kRwReaderMask = 0xFFFFFFFFULL;

} // namespace

Mutex::Mutex() noexcept {
    ::new (static_cast<void*>(m_storage)) Atomic<u64>{0u};
}

Mutex::~Mutex() noexcept = default;

void Mutex::lock() noexcept {
    bare::detail::bare_mutex_lock(*as_mu(m_storage));
}

bool Mutex::try_lock() noexcept {
    return bare::detail::bare_mutex_try_lock(*as_mu(m_storage));
}

void Mutex::unlock() noexcept {
    bare::detail::bare_mutex_unlock(*as_mu(m_storage));
}

SharedMutex::SharedMutex() noexcept {
    ::new (static_cast<void*>(m_storage)) Atomic<u64>{0u};
}

SharedMutex::~SharedMutex() noexcept = default;

void SharedMutex::lock() noexcept {
    Atomic<u64>& st = *as_mu(m_storage);
    for (u32 spin = 0u; spin < 64u; ++spin) {
        u64 cur = st.load(MemoryOrder::Acquire);
        if ((cur & (kRwWriterBit | kRwReaderMask)) == 0u) {
            if (st.compare_exchange_strong(cur, (cur & ~kRwWriterWaitBit) | kRwWriterBit,
                                           MemoryOrder::AcqRel, MemoryOrder::Acquire)) {
                return;
            }
        }
        bare::cpu_relax();
    }

    for (;;) {
        u64 cur = st.load(MemoryOrder::Acquire);
        if ((cur & (kRwWriterBit | kRwReaderMask)) == 0u) {
            if (st.compare_exchange_strong(cur, (cur & ~kRwWriterWaitBit) | kRwWriterBit,
                                           MemoryOrder::AcqRel, MemoryOrder::Acquire)) {
                return;
            }
            continue;
        }
        if ((cur & kRwWriterWaitBit) == 0u) {
            if (!st.compare_exchange_strong(cur, cur | kRwWriterWaitBit,
                                            MemoryOrder::AcqRel, MemoryOrder::Acquire)) {
                continue;
            }
            cur |= kRwWriterWaitBit;
        }
        bare::detail::bare_futex_wait(st, cur);
    }
}

bool SharedMutex::try_lock() noexcept {
    Atomic<u64>& st = *as_mu(m_storage);
    u64 cur = st.load(MemoryOrder::Acquire);
    if ((cur & (kRwWriterBit | kRwReaderMask)) != 0u) {
        return false;
    }
    return st.compare_exchange_strong(cur, cur | kRwWriterBit, MemoryOrder::AcqRel, MemoryOrder::Acquire);
}

void SharedMutex::unlock() noexcept {
    Atomic<u64>& st = *as_mu(m_storage);
    keel::discard(st.fetch_and(~(kRwWriterBit | kRwWriterWaitBit), MemoryOrder::AcqRel));
    bare::detail::bare_futex_wake_all(st);
}

void SharedMutex::lock_shared() noexcept {
    Atomic<u64>& st = *as_mu(m_storage);
    for (;;) {
        u64 cur = st.load(MemoryOrder::Acquire);
        if ((cur & (kRwWriterBit | kRwWriterWaitBit)) == 0u && (cur & kRwReaderMask) < kRwReaderMask) {
            if (st.compare_exchange_strong(cur, cur + 1u, MemoryOrder::AcqRel, MemoryOrder::Acquire)) {
                return;
            }
            continue;
        }
        bare::detail::bare_futex_wait(st, cur);
    }
}

bool SharedMutex::try_lock_shared() noexcept {
    Atomic<u64>& st = *as_mu(m_storage);
    u64 cur = st.load(MemoryOrder::Acquire);
    if ((cur & (kRwWriterBit | kRwWriterWaitBit)) != 0u || (cur & kRwReaderMask) >= kRwReaderMask) {
        return false;
    }
    return st.compare_exchange_strong(cur, cur + 1u, MemoryOrder::AcqRel, MemoryOrder::Acquire);
}

void SharedMutex::unlock_shared() noexcept {
    Atomic<u64>& st = *as_mu(m_storage);
    const u64 prev = st.fetch_sub(1u, MemoryOrder::AcqRel);
    if ((prev & kRwReaderMask) == 1u && (prev & kRwWriterWaitBit) != 0u) {
        bare::detail::bare_futex_wake_all(st);
    }
}

CondVar::CondVar() noexcept {
    *as_cv(m_storage) = 0u;
}

CondVar::~CondVar() noexcept = default;

void CondVar::wait(Mutex& m) noexcept {
    keel::discard(bare::detail::bare_condvar_wait(*as_cv(m_storage), *as_mu(m.m_storage), 0u));
}

bool CondVar::wait_for_ms(Mutex& m, u64 timeout_ms) noexcept {
    if (timeout_ms == 0u) {
        return false;
    }
    const u64 start = bare::monotonic_ns();
    const u64 max_add_ms = (Limits<u64>::kMax - start) / 1000000ULL;
    const u64 deadline_ns = (timeout_ms >= max_add_ms) ? Limits<u64>::kMax : (start + timeout_ms * 1000000ULL);
    return bare::detail::bare_condvar_wait(*as_cv(m_storage), *as_mu(m.m_storage), deadline_ns);
}

void CondVar::notify_one() noexcept {
    bare::detail::bare_condvar_notify_one(*as_cv(m_storage));
}

void CondVar::notify_all() noexcept {
    bare::detail::bare_condvar_notify_all(*as_cv(m_storage));
}

namespace detail::sync_impl {

struct alignas(kCacheLineSize) OnceParkingSlot {
    Mutex mu{};
    CondVar cv{};
};

struct OnceParkingTable {
    static constexpr usize kStripeCount = 16u;
    OnceParkingSlot slots[kStripeCount]{};
};

[[nodiscard]] OnceParkingSlot& once_parking_slot(const void* addr) noexcept {
    alignas(OnceParkingTable) static u8 s_storage[sizeof(OnceParkingTable)];
    static OnceParkingTable* s_table = ::new (static_cast<void*>(s_storage)) OnceParkingTable();
    usize h = reinterpret_cast<usize>(addr);
    h ^= (h >> 4u);
    h ^= (h >> 9u);
    return s_table->slots[h & (OnceParkingTable::kStripeCount - 1u)];
}

} // namespace detail::sync_impl

namespace detail {

void once_flag_wait(Atomic<u32>& state) noexcept {
    static constexpr u32 kRunning = 1u;
    static constexpr u32 kWaiting = 2u;
    sync_impl::OnceParkingSlot& slot = sync_impl::once_parking_slot(&state);
    LockGuard<Mutex> lk(slot.mu);
    u32 cur = state.load(MemoryOrder::Acquire);
    if (cur == kRunning) {
        if (state.compare_exchange_strong(cur, kWaiting, MemoryOrder::AcqRel, MemoryOrder::Acquire)) {
            cur = kWaiting;
        }
    }
    if (cur == kWaiting) {
        slot.cv.wait(slot.mu);
    }
}

void once_flag_wake(Atomic<u32>& state) noexcept {
    sync_impl::OnceParkingSlot& slot = sync_impl::once_parking_slot(&state);
    LockGuard<Mutex> lk(slot.mu);
    slot.cv.notify_all();
}

} // namespace detail

// ============================================================================
// <keel/thread.h>
// ============================================================================

namespace detail::thread_impl {

struct LaunchState {
    Function<void()> fn;
    SmallString<64> name;
    Allocator* alloc = nullptr;
};

void bare_thread_entry(void* arg) noexcept {
    auto* state = static_cast<LaunchState*>(arg);
    if (!state) return;
    if (!state->name.empty()) {
        bare::set_current_thread_name(state->name.as_ref());
    }
    if (state->fn) {
        state->fn();
    }
    Allocator* alloc = state->alloc;
    state->~LaunchState();
    alloc->free_bytes(state, sizeof(LaunchState), alignof(LaunchState));
}

} // namespace detail::thread_impl

u64 thread_id() noexcept {
    return bare::current_thread_id();
}

void thread_yield() noexcept {
    bare::sched_yield();
}

void thread_set_name(StringRef name) noexcept {
    bare::set_current_thread_name(name);
}

Result<Thread> Thread::spawn(Function<void()> fn, StringRef name, Allocator* alloc) {
    if (!fn) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    Allocator* a = alloc ? alloc : default_allocator();
    void* mem = a->try_alloc_bytes(sizeof(detail::thread_impl::LaunchState),
                                   alignof(detail::thread_impl::LaunchState));
    if (!mem) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    auto* state = ::new (mem) detail::thread_impl::LaunchState{
        keel::move(fn),
        SmallString<64>(name),
        a,
    };

    const auto spawn_res = bare::sched_spawn_thread(&detail::thread_impl::bare_thread_entry, state, name);
    if (spawn_res.is_err()) {
        state->~LaunchState();
        a->free_bytes(state, sizeof(detail::thread_impl::LaunchState), alignof(detail::thread_impl::LaunchState));
        return spawn_res.error();
    }

    Thread out;
    out.m_handle = spawn_res.value();
    out.m_joinable = true;
    return out;
}

void Thread::join() noexcept {
    if (!m_joinable) return;
    m_joinable = false;
    keel::discard(bare::sched_join_thread(m_handle));
    m_handle = 0u;
}

void Thread::detach() noexcept {
    if (!m_joinable) return;
    m_joinable = false;
    keel::discard(bare::sched_detach_thread(m_handle));
    m_handle = 0u;
}

// ============================================================================
// <keel/sysinfo.h>
// ============================================================================

u32 sys_cpu_count() noexcept {
    const u32 n = bare::online_cpu_count();
    return (n == 0u) ? 1u : n;
}

u32 sys_physical_cpu_count() noexcept {
    return sys_cpu_count();
}

u32 sys_available_cpu_count() noexcept {
    return sys_cpu_count();
}

usize sys_page_size() noexcept {
    return bare::kPageSize;
}

// ============================================================================
// <keel/thread_pool.h>
// ============================================================================

namespace detail::tp {

thread_local bool t_in_parallel = false;

struct InParallelGuard {
    bool prev;
    InParallelGuard() noexcept : prev(t_in_parallel) { t_in_parallel = true; }
    ~InParallelGuard() noexcept { t_in_parallel = prev; }
};

class GlobalTeamPool {
public:
    static constexpr u32 kMaxTeamThreads = 64u;

    struct WorkerSlot {
        GlobalTeamPool* pool = nullptr;
        u32 worker_id = 0u;
        u64 init_epoch = 0ULL;
        Atomic<u64> target_epoch{0ULL};
        Mutex mu{};
        CondVar cv{};
    };

    void shutdown_for_process_exit() noexcept {
        LockGuard<Mutex> submit_guard(m_submit_mu);
        if (m_shutdown.exchange(1u, MemoryOrder::SeqCst) == 0u) {
            for (u32 i = 0u; i < m_spawned; ++i) {
                LockGuard<Mutex> lk(m_slots[i].mu);
                m_slots[i].cv.notify_one();
            }
            for (u32 i = 0u; i < m_spawned; ++i) {
                m_threads[i].join();
            }
        }
    }

    void run(u32 num_threads, FunctionRef<void(u32, u32, TeamBarrier&)> fn) noexcept {
        if (!fn) return;
        const u32 target = (num_threads == 0u) ? sys_physical_cpu_count() : num_threads;
        if (target <= 1u || t_in_parallel || !bare::sched_is_active() || m_shutdown.load(MemoryOrder::Acquire) != 0u) {
            InParallelGuard guard;
            TeamBarrier single(1u);
            fn(0u, 1u, single);
            return;
        }
        UniqueLock<Mutex> submit_lock(m_submit_mu, kTryToLock);
        if (!submit_lock) {
            InParallelGuard guard;
            TeamBarrier single(1u);
            fn(0u, 1u, single);
            return;
        }
        if (m_shutdown.load(MemoryOrder::Acquire) != 0u) {
            submit_lock.unlock();
            InParallelGuard guard;
            TeamBarrier single(1u);
            fn(0u, 1u, single);
            return;
        }

        const u32 req = (target <= kMaxTeamThreads) ? target : kMaxTeamThreads;
        const u32 want_bg = req - 1u;
        const u64 cur_seq = m_seq;

        while (m_spawned < want_bg && (m_spawned + 1u) < kMaxTeamThreads) {
            const u32 idx = m_spawned;
            WorkerSlot* slot = &m_slots[idx];
            slot->pool = this;
            slot->worker_id = idx + 1u;
            slot->init_epoch = cur_seq;
            slot->target_epoch.store(cur_seq, MemoryOrder::Relaxed);
            auto res = Thread::spawn([slot]() { slot->pool->worker_loop(slot); }, "keel-team");
            if (res.is_err()) break;
            m_threads[idx] = keel::move(res.value());
            ++m_spawned;
        }

        const u32 actual_bg = (want_bg <= m_spawned) ? want_bg : m_spawned;
        const u32 actual_nt = actual_bg + 1u;
        if (actual_nt <= 1u) {
            submit_lock.unlock();
            InParallelGuard guard;
            TeamBarrier single(1u);
            fn(0u, 1u, single);
            return;
        }

        TeamBarrier barrier(actual_nt);
        m_task_fn = fn;
        m_task_barrier = &barrier;
        m_active_threads = actual_nt;
        m_remaining.store(actual_bg, MemoryOrder::Release);
        const u64 next_ep = cur_seq + 1ULL;
        m_seq = next_ep;

        for (u32 i = 0u; i < actual_bg; ++i) {
            LockGuard<Mutex> lk(m_slots[i].mu);
            m_slots[i].target_epoch.store(next_ep, MemoryOrder::Release);
            m_slots[i].cv.notify_one();
        }

        {
            InParallelGuard guard;
            fn(0u, actual_nt, barrier);
        }

        {
            LockGuard<Mutex> lk(m_done_mu);
            while (m_remaining.load(MemoryOrder::Acquire) != 0u) {
                m_cv_done.wait(m_done_mu);
            }
        }

        m_task_barrier = nullptr;
        m_task_fn = {};
    }

private:
    void worker_loop(WorkerSlot* slot) noexcept {
        const u32 id = slot->worker_id;
        u64 seen_epoch = slot->init_epoch;
        for (;;) {
            {
                LockGuard<Mutex> lk(slot->mu);
                while (m_shutdown.load(MemoryOrder::Acquire) == 0u &&
                       slot->target_epoch.load(MemoryOrder::Acquire) == seen_epoch) {
                    slot->cv.wait(slot->mu);
                }
                if (m_shutdown.load(MemoryOrder::Acquire) != 0u) {
                    return;
                }
                seen_epoch = slot->target_epoch.load(MemoryOrder::Relaxed);
            }
            const u32 active = m_active_threads;
            if (id < active) {
                InParallelGuard guard;
                m_task_fn(id, active, *m_task_barrier);
            }
            if (m_remaining.fetch_sub(1u, MemoryOrder::AcqRel) == 1u) {
                LockGuard<Mutex> lk(m_done_mu);
                m_cv_done.notify_one();
            }
        }
    }

    Mutex m_submit_mu{};
    Mutex m_done_mu{};
    CondVar m_cv_done{};
    Atomic<u32> m_remaining{0u};
    Atomic<u32> m_shutdown{0u};
    FunctionRef<void(u32, u32, TeamBarrier&)> m_task_fn{};
    TeamBarrier* m_task_barrier = nullptr;
    u64 m_seq = 0ULL;
    u32 m_active_threads = 1u;
    Thread m_threads[kMaxTeamThreads]{};
    WorkerSlot m_slots[kMaxTeamThreads]{};
    u32 m_spawned = 0u;
};

[[nodiscard]] GlobalTeamPool& global_team_pool() noexcept {
    alignas(GlobalTeamPool) static u8 s_storage[sizeof(GlobalTeamPool)];
    static GlobalTeamPool* s_pool = ::new (static_cast<void*>(s_storage)) GlobalTeamPool();
    return *s_pool;
}

} // namespace detail::tp

u32 hardware_concurrency() noexcept {
    return sys_cpu_count();
}

bool in_parallel_region() noexcept {
    return detail::tp::t_in_parallel;
}

void parallel_team(u32 num_threads, FunctionRef<void(u32 tid, u32 num_threads, TeamBarrier& barrier)> fn) noexcept {
    if (!fn) return;
    detail::tp::global_team_pool().run(num_threads, fn);
}

struct ThreadPool::Impl {
    Allocator* alloc = nullptr;
    Thread* threads = nullptr;
    u32 spawned_threads = 0u;
    u32 allocated_threads = 0u;

    Mutex submit_mu{};
    Mutex mu{};
    CondVar cv_start{};
    CondVar cv_done{};

    FunctionRef<void(usize, usize)> task_fn{};
    usize task_count = 0u;
    u32 active = 0u;
    Atomic<u32> remaining{0u};
    Atomic<u64> epoch{0ULL};
    Atomic<u32> shutdown{0u};

    void worker_loop(u32 id) noexcept {
        u64 seen_epoch = 0ULL;
        for (;;) {
            FunctionRef<void(usize, usize)> fn{};
            usize n = 0u;
            u32 k = 0u;
            {
                LockGuard<Mutex> lk(mu);
                while (shutdown.load(MemoryOrder::Acquire) == 0u &&
                       epoch.load(MemoryOrder::Acquire) == seen_epoch) {
                    cv_start.wait(mu);
                }
                if (shutdown.load(MemoryOrder::Acquire) != 0u) {
                    return;
                }
                seen_epoch = epoch.load(MemoryOrder::Relaxed);
                if (id >= active) {
                    continue;
                }
                fn = task_fn;
                n = task_count;
                k = active;
            }

            const usize chunk = (n + as<usize>(k) - 1u) / as<usize>(k);
            const usize start = as<usize>(id) * chunk;
            const usize end = (start + chunk < n) ? (start + chunk) : n;
            if (start < end) {
                detail::tp::InParallelGuard in_pool_guard;
                fn(start, end);
            }

            if (remaining.fetch_sub(1u, MemoryOrder::AcqRel) == 1u) {
                LockGuard<Mutex> lk(mu);
                cv_done.notify_one();
            }
        }
    }
};

void ThreadPool::shutdown_for_process_exit() noexcept {
    if (!m_impl) return;
    LockGuard<Mutex> submit_guard(m_impl->submit_mu);
    if (m_impl->shutdown.exchange(1u, MemoryOrder::SeqCst) == 0u) {
        {
            LockGuard<Mutex> lk(m_impl->mu);
            m_impl->epoch.fetch_add(1ULL, MemoryOrder::Release);
        }
        m_impl->cv_start.notify_all();
        for (u32 i = 0u; i < m_impl->spawned_threads; ++i) {
            m_impl->threads[i].join();
        }
    }
}

ThreadPool& ThreadPool::global() {
    alignas(ThreadPool) static u8 s_storage[sizeof(ThreadPool)];
    static ThreadPool* s_pool = ::new (static_cast<void*>(s_storage)) ThreadPool(0u, system_allocator());
    return *s_pool;
}

ThreadPool::ThreadPool(u32 num_workers, Allocator* alloc)
    : m_alloc(alloc ? alloc : default_allocator()) {
    const u32 target = (num_workers == 0u) ? sys_available_cpu_count() : num_workers;
    if (target <= 1u || !bare::sched_is_active()) {
        m_num_workers = 1u;
        return;
    }

    const u32 bg_count = target - 1u;
    void* mem = m_alloc->try_alloc_bytes(sizeof(Impl), alignof(Impl));
    if (!mem) {
        m_num_workers = 1u;
        return;
    }
    m_impl = ::new (mem) Impl{};
    m_impl->alloc = m_alloc;
    m_impl->threads = static_cast<Thread*>(
        m_alloc->try_alloc_bytes(sizeof(Thread) * bg_count, alignof(Thread)));
    if (!m_impl->threads) {
        m_impl->~Impl();
        m_alloc->free_bytes(m_impl, sizeof(Impl), alignof(Impl));
        m_impl = nullptr;
        m_num_workers = 1u;
        return;
    }
    for (u32 i = 0u; i < bg_count; ++i) {
        ::new (&m_impl->threads[i]) Thread{};
    }

    u32 spawned = 0u;
    for (u32 i = 0u; i < bg_count; ++i) {
        Impl* impl = m_impl;
        const u32 wid = i + 1u;
        auto res = Thread::spawn([impl, wid]() { impl->worker_loop(wid); }, "keel-pool");
        if (res.is_err()) break;
        m_impl->threads[i] = keel::move(res.value());
        ++spawned;
    }

    m_impl->spawned_threads = spawned;
    m_impl->allocated_threads = bg_count;
    if (spawned == 0u) {
        for (u32 i = 0u; i < bg_count; ++i) {
            m_impl->threads[i].~Thread();
        }
        m_alloc->free_bytes(m_impl->threads, sizeof(Thread) * bg_count, alignof(Thread));
        m_impl->~Impl();
        m_alloc->free_bytes(m_impl, sizeof(Impl), alignof(Impl));
        m_impl = nullptr;
        m_num_workers = 1u;
        return;
    }
    m_num_workers = spawned + 1u;
}

ThreadPool::~ThreadPool() noexcept {
    if (!m_impl) return;
    if (m_impl->shutdown.exchange(1u, MemoryOrder::SeqCst) == 0u) {
        {
            LockGuard<Mutex> lk(m_impl->mu);
            m_impl->epoch.fetch_add(1ULL, MemoryOrder::Release);
        }
        m_impl->cv_start.notify_all();
        for (u32 i = 0u; i < m_impl->spawned_threads; ++i) {
            m_impl->threads[i].join();
        }
    }
    const u32 alloc_slots = m_impl->allocated_threads;
    for (u32 i = 0u; i < alloc_slots; ++i) {
        m_impl->threads[i].~Thread();
    }
    m_alloc->free_bytes(m_impl->threads, sizeof(Thread) * alloc_slots, alignof(Thread));
    m_impl->~Impl();
    m_alloc->free_bytes(m_impl, sizeof(Impl), alignof(Impl));
    m_impl = nullptr;
}

void ThreadPool::run(usize count, FunctionRef<void(usize begin, usize end)> fn, u32 max_workers) {
    if (count == 0u || !fn) return;
    if (detail::tp::t_in_parallel || !m_impl || m_impl->shutdown.load(MemoryOrder::Acquire) != 0u) {
        detail::tp::InParallelGuard in_pool_guard;
        fn(0u, count);
        return;
    }

    u32 k = m_num_workers;
    if (max_workers > 0u && max_workers < k) {
        k = max_workers;
    }
    if (as<usize>(k) > count) {
        k = as<u32>(count);
    }
    if (k <= 1u) {
        detail::tp::InParallelGuard in_pool_guard;
        fn(0u, count);
        return;
    }

    UniqueLock<Mutex> submit_lock(m_impl->submit_mu);
    if (m_impl->shutdown.load(MemoryOrder::Acquire) != 0u) {
        submit_lock.unlock();
        detail::tp::InParallelGuard in_pool_guard;
        fn(0u, count);
        return;
    }

    {
        LockGuard<Mutex> lk(m_impl->mu);
        m_impl->task_fn = fn;
        m_impl->task_count = count;
        m_impl->active = k;
        m_impl->remaining.store(k - 1u, MemoryOrder::Release);
        m_impl->epoch.fetch_add(1ULL, MemoryOrder::Release);
    }
    m_impl->cv_start.notify_all();

    const usize chunk = (count + as<usize>(k) - 1u) / as<usize>(k);
    const usize end0 = (chunk < count) ? chunk : count;
    if (end0 > 0u) {
        detail::tp::InParallelGuard in_pool_guard;
        fn(0u, end0);
    }

    for (u32 spin = 0u; spin < 2000u; ++spin) {
        if (m_impl->remaining.load(MemoryOrder::Acquire) == 0u) break;
        bare::cpu_relax();
    }

    {
        LockGuard<Mutex> lk(m_impl->mu);
        while (m_impl->remaining.load(MemoryOrder::Acquire) != 0u) {
            m_impl->cv_done.wait(m_impl->mu);
        }
        m_impl->active = 0u;
        m_impl->task_fn = nullptr;
        m_impl->task_count = 0u;
    }
}

} // namespace keel
