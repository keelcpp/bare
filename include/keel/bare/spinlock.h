#pragma once

#include "keel/atomic.h"
#include "keel/bare/arch.h"
#include "keel/core.h"

namespace keel::bare {

using IrqState = u64;

#if defined(KEEL_FREESTANDING) && defined(__aarch64__)

[[nodiscard]] inline bool local_irqs_enabled() noexcept {
    u64 daif = 0u;
    asm volatile("mrs %0, daif" : "=r"(daif));
    return (daif & 0x80ULL) == 0u;
}

inline void local_irq_enable() noexcept {
    asm volatile("msr daifclr, #2" ::: "memory");
}

inline void local_irq_disable() noexcept {
    asm volatile("msr daifset, #2" ::: "memory");
}

[[nodiscard]] inline IrqState local_irq_save() noexcept {
    u64 daif = 0u;
    asm volatile(
        "mrs %0, daif\n"
        "msr daifset, #2\n"
        : "=r"(daif)
        :
        : "memory"
    );
    return daif;
}

inline void local_irq_restore(IrqState saved) noexcept {
    if ((saved & 0x80ULL) == 0u) {
        local_irq_enable();
    }
}

#elif defined(KEEL_FREESTANDING) && defined(__x86_64__)

[[nodiscard]] inline bool local_irqs_enabled() noexcept {
    u64 flags = 0u;
    asm volatile(
        "pushfq\n"
        "popq %0\n"
        : "=r"(flags)
    );
    return (flags & 0x200ULL) != 0u;
}

inline void local_irq_enable() noexcept {
    asm volatile("sti" ::: "memory");
}

inline void local_irq_disable() noexcept {
    asm volatile("cli" ::: "memory");
}

[[nodiscard]] inline IrqState local_irq_save() noexcept {
    u64 flags = 0u;
    asm volatile(
        "pushfq\n"
        "popq %0\n"
        "cli\n"
        : "=r"(flags)
        :
        : "memory"
    );
    return flags;
}

inline void local_irq_restore(IrqState saved) noexcept {
    if ((saved & 0x200ULL) != 0u) {
        local_irq_enable();
    }
}

#elif defined(KEEL_FREESTANDING) && defined(__riscv)

[[nodiscard]] inline bool local_irqs_enabled() noexcept {
    u64 sstatus = 0u;
    asm volatile("csrr %0, sstatus" : "=r"(sstatus));
    return (sstatus & 0x2ULL) != 0u;
}

inline void local_irq_enable() noexcept {
    asm volatile("csrsi sstatus, 2" ::: "memory");
}

inline void local_irq_disable() noexcept {
    asm volatile("csrci sstatus, 2" ::: "memory");
}

[[nodiscard]] inline IrqState local_irq_save() noexcept {
    u64 prev = 0u;
    asm volatile("csrrci %0, sstatus, 2" : "=r"(prev) :: "memory");
    return prev & 0x2ULL;
}

inline void local_irq_restore(IrqState saved) noexcept {
    if ((saved & 0x2ULL) != 0u) {
        local_irq_enable();
    }
}

#elif defined(KEEL_FREESTANDING) && defined(__loongarch__)

[[nodiscard]] inline bool local_irqs_enabled() noexcept {
    u64 crmd = 0u;
    asm volatile("csrrd %0, 0x0" : "=r"(crmd));
    return (crmd & 0x4ULL) != 0u;
}

// On LoongArch64 `csrxchg rd, rj, csr` requires `rj` != $r0/$r1 (otherwise it encodes csrrd/csrwr).
inline void local_irq_enable() noexcept {
    register u64 mask asm("$t0") = 0x4ULL;
    register u64 val asm("$t1") = 0x4ULL;
    asm volatile("csrxchg %0, %1, 0x0" : "+r"(val) : "r"(mask) : "memory");
}

inline void local_irq_disable() noexcept {
    register u64 mask asm("$t0") = 0x4ULL;
    register u64 val asm("$t1") = 0u;
    asm volatile("csrxchg %0, %1, 0x0" : "+r"(val) : "r"(mask) : "memory");
}

[[nodiscard]] inline IrqState local_irq_save() noexcept {
    register u64 mask asm("$t0") = 0x4ULL;
    register u64 val asm("$t1") = 0u;
    asm volatile("csrxchg %0, %1, 0x0" : "+r"(val) : "r"(mask) : "memory");
    return val & 0x4ULL;
}

inline void local_irq_restore(IrqState saved) noexcept {
    if ((saved & 0x4ULL) != 0u) {
        local_irq_enable();
    }
}

#else

// Host-mode simulated per-thread IRQ mask implemented in src/kernel/cpu.cpp.
[[nodiscard]] bool local_irqs_enabled() noexcept;
void local_irq_enable() noexcept;
void local_irq_disable() noexcept;
[[nodiscard]] IrqState local_irq_save() noexcept;
void local_irq_restore(IrqState saved) noexcept;

#endif

class IrqGuard {
public:
    IrqGuard() noexcept : m_saved(local_irq_save()) {}
    ~IrqGuard() noexcept { local_irq_restore(m_saved); }

    IrqGuard(const IrqGuard&) = delete;
    IrqGuard& operator=(const IrqGuard&) = delete;
    IrqGuard(IrqGuard&&) = delete;
    IrqGuard& operator=(IrqGuard&&) = delete;

private:
    IrqState m_saved = 0u;
};

// Fair FIFO SMP ticket spinlock.
class TicketSpinLock {
public:
    constexpr TicketSpinLock() noexcept = default;
    ~TicketSpinLock() noexcept = default;

    TicketSpinLock(const TicketSpinLock&) = delete;
    TicketSpinLock& operator=(const TicketSpinLock&) = delete;
    TicketSpinLock(TicketSpinLock&&) = delete;
    TicketSpinLock& operator=(TicketSpinLock&&) = delete;

    void lock() noexcept {
        const u32 ticket = m_next.fetch_add(1u, MemoryOrder::Relaxed);
        while (m_serving.load(MemoryOrder::Acquire) != ticket) {
            cpu_relax();
        }
    }

    [[nodiscard]] bool try_lock() noexcept {
        u32 cur = m_serving.load(MemoryOrder::Relaxed);
        return m_next.compare_exchange_strong(cur, cur + 1u, MemoryOrder::Acquire, MemoryOrder::Relaxed);
    }

    void unlock() noexcept {
        const u32 cur = m_serving.load(MemoryOrder::Relaxed);
        m_serving.store(cur + 1u, MemoryOrder::Release);
    }

    [[nodiscard]] bool is_locked() const noexcept {
        return m_next.load(MemoryOrder::Relaxed) != m_serving.load(MemoryOrder::Relaxed);
    }

private:
    Atomic<u32> m_next{0u};
    Atomic<u32> m_serving{0u};
};

class SpinLockGuard {
public:
    explicit SpinLockGuard(TicketSpinLock& lock) noexcept : m_lock(lock) { m_lock.lock(); }
    ~SpinLockGuard() noexcept { m_lock.unlock(); }

    SpinLockGuard(const SpinLockGuard&) = delete;
    SpinLockGuard& operator=(const SpinLockGuard&) = delete;
    SpinLockGuard(SpinLockGuard&&) = delete;
    SpinLockGuard& operator=(SpinLockGuard&&) = delete;

private:
    TicketSpinLock& m_lock;
};

// IRQ-safe fair FIFO SMP spinlock with nested interrupt state save/restore.
class IrqSpinLock {
public:
    constexpr IrqSpinLock() noexcept = default;
    ~IrqSpinLock() noexcept = default;

    IrqSpinLock(const IrqSpinLock&) = delete;
    IrqSpinLock& operator=(const IrqSpinLock&) = delete;
    IrqSpinLock(IrqSpinLock&&) = delete;
    IrqSpinLock& operator=(IrqSpinLock&&) = delete;

    [[nodiscard]] IrqState lock_irqsave() noexcept {
        const IrqState saved = local_irq_save();
        m_lock.lock();
        return saved;
    }

    void unlock_irqrestore(IrqState saved) noexcept {
        m_lock.unlock();
        local_irq_restore(saved);
    }

    [[nodiscard]] bool is_locked() const noexcept { return m_lock.is_locked(); }

private:
    TicketSpinLock m_lock{};
};

class IrqSpinLockGuard {
public:
    explicit IrqSpinLockGuard(IrqSpinLock& lock) noexcept
        : m_lock(lock), m_saved(m_lock.lock_irqsave()) {}
    ~IrqSpinLockGuard() noexcept { m_lock.unlock_irqrestore(m_saved); }

    IrqSpinLockGuard(const IrqSpinLockGuard&) = delete;
    IrqSpinLockGuard& operator=(const IrqSpinLockGuard&) = delete;
    IrqSpinLockGuard(IrqSpinLockGuard&&) = delete;
    IrqSpinLockGuard& operator=(IrqSpinLockGuard&&) = delete;

private:
    IrqSpinLock& m_lock;
    IrqState m_saved = 0u;
};

} // namespace keel::bare
