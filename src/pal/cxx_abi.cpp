#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/sched.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/tls.h"
#include <cstddef>
#include <cstdint>

namespace keel::bare {
[[noreturn]] void halt_forever() noexcept;

namespace {
constinit IrqSpinLock g_cxa_guard_lock{};

void yield_or_relax_guard() noexcept {
    if (sched_is_active() && local_irqs_enabled() && !in_irq_context()) {
        sched_yield();
    } else {
        cpu_relax();
    }
}
} // namespace
} // namespace keel::bare

extern "C" {

#if defined(__x86_64__)
// Required by MSVC/UEFI PE-COFF codegen whenever floating-point registers or literals are referenced.
int _fltused = 0;
#endif

void* memcpy(void* dst, const void* src, size_t n) noexcept {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < n; ++i) {
        d[i] = s[i];
    }
    return dst;
}

void* memmove(void* dst, const void* src, size_t n) noexcept {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    if (d < s || d >= s + n) {
        for (size_t i = 0; i < n; ++i) {
            d[i] = s[i];
        }
    } else if (d > s) {
        for (size_t i = n; i > 0; --i) {
            d[i - 1] = s[i - 1];
        }
    }
    return dst;
}

void* memset(void* dst, int value, size_t n) noexcept {
    auto* d = static_cast<uint8_t*>(dst);
    const auto b = static_cast<uint8_t>(value);
    for (size_t i = 0; i < n; ++i) {
        d[i] = b;
    }
    return dst;
}

int memcmp(const void* a, const void* b, size_t n) noexcept {
    const auto* pa = static_cast<const uint8_t*>(a);
    const auto* pb = static_cast<const uint8_t*>(b);
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) {
            return (pa[i] < pb[i]) ? -1 : 1;
        }
    }
    return 0;
}

size_t strlen(const char* s) noexcept {
    if (!s) return 0;
    size_t len = 0;
    while (s[len] != '\0') {
        ++len;
    }
    return len;
}

void* memchr(const void* hay, int byte, size_t n) noexcept {
    const auto* p = static_cast<const uint8_t*>(hay);
    const auto target = static_cast<uint8_t>(byte);
    for (size_t i = 0; i < n; ++i) {
        if (p[i] == target) {
            return const_cast<uint8_t*>(p + i);
        }
    }
    return nullptr;
}

// Minimal C++ ABI stubs for freestanding -fno-exceptions -fno-rtti builds.
void __cxa_pure_virtual() noexcept {
    keel::bare::halt_forever();
}

int _purecall() noexcept {
    keel::bare::halt_forever();
}

int __cxa_atexit(void (*)(void*), void*, void*) noexcept {
    return 0;
}

int atexit(void (*)(void)) noexcept {
    return 0;
}

void* __dso_handle = nullptr;

// SMP-safe C++11 function-local static initialization guard (Itanium ABI).
int __cxa_guard_acquire(uint64_t* guard) noexcept {
    auto* bytes = reinterpret_cast<volatile uint8_t*>(guard);
    for (;;) {
        {
            keel::bare::IrqSpinLockGuard lk(keel::bare::g_cxa_guard_lock);
            if (bytes[0] != 0u) {
                return 0;
            }
            if (bytes[1] == 0u) {
                bytes[1] = 1u;
                return 1;
            }
        }
        keel::bare::yield_or_relax_guard();
    }
}

void __cxa_guard_release(uint64_t* guard) noexcept {
    auto* bytes = reinterpret_cast<volatile uint8_t*>(guard);
    keel::bare::IrqSpinLockGuard lk(keel::bare::g_cxa_guard_lock);
    bytes[0] = 1u;
    bytes[1] = 0u;
}

void __cxa_guard_abort(uint64_t* guard) noexcept {
    auto* bytes = reinterpret_cast<volatile uint8_t*>(guard);
    keel::bare::IrqSpinLockGuard lk(keel::bare::g_cxa_guard_lock);
    bytes[1] = 0u;
}

int __cxa_thread_atexit(void (*dtor)(void*), void* obj, void* /*dso_handle*/) noexcept {
    const keel::Error e = keel::bare::tls_register_dtor(
        reinterpret_cast<keel::bare::TlsDtorArgFn>(dtor), obj, nullptr);
    return e.is_ok() ? 0 : -1;
}

#if defined(__x86_64__)
// PE/COFF TLS directory sentinels, dynamic TLS init hooks, and MSVC magic-static ABI runtime.
uint32_t _tls_index = 0u;
__attribute__((section(".tls"), used, aligned(1))) uint8_t g_keel_tls_start = 0u;
__attribute__((section(".tls$ZZZ"), used, aligned(1))) uint8_t g_keel_tls_end = 0u;
__attribute__((section(".CRT$XDA"), used)) void (*g_keel_xda[1])() = {nullptr};
__attribute__((section(".CRT$XDZ"), used)) void (*g_keel_xdz[1])() = {nullptr};
thread_local uint8_t __tls_guard = 0u;

void __dyn_tls_on_demand_init() noexcept {
    if (__tls_guard != 0u) return;
    __tls_guard = 1u;
    for (void (**fn)() = g_keel_xda + 1; fn < g_keel_xdz; ++fn) {
        if (*fn) (*fn)();
    }
}

void __dyn_tls_init(void*, uint32_t, void*) noexcept {
    __dyn_tls_on_demand_init();
}

int __tlregdtor(void (*dtor)()) noexcept {
    const keel::Error e = keel::bare::tls_register_dtor(
        nullptr, nullptr, reinterpret_cast<keel::bare::TlsDtorNoArgFn>(dtor));
    return e.is_ok() ? 0 : -1;
}

int _Init_global_epoch = (-2147483647 - 1);
thread_local int _Init_thread_epoch = (-2147483647 - 1);

void _Init_thread_header(int* p_once) noexcept {
    for (;;) {
        {
            keel::bare::IrqSpinLockGuard lk(keel::bare::g_cxa_guard_lock);
            if (*p_once == 0) {
                *p_once = -1;
                return;
            }
            if (*p_once != -1) {
                _Init_thread_epoch = _Init_global_epoch;
                return;
            }
        }
        keel::bare::yield_or_relax_guard();
    }
}

void _Init_thread_footer(int* p_once) noexcept {
    keel::bare::IrqSpinLockGuard lk(keel::bare::g_cxa_guard_lock);
    ++_Init_global_epoch;
    *p_once = _Init_global_epoch;
    _Init_thread_epoch = _Init_global_epoch;
}

void _Init_thread_abort(int* p_once) noexcept {
    keel::bare::IrqSpinLockGuard lk(keel::bare::g_cxa_guard_lock);
    *p_once = 0;
}
#endif

[[noreturn]] void abort() noexcept {
    keel::bare::halt_forever();
}

} // extern "C"

// Deleting destructors on virtual classes (both Itanium and MSVC ABIs) reference global operator delete.
// Raw heap `delete` is forbidden in keel::bare; trap if ever reached.
void operator delete(void*) noexcept {
    keel::bare::halt_forever();
}

void operator delete(void*, size_t) noexcept {
    keel::bare::halt_forever();
}

void operator delete[](void*) noexcept {
    keel::bare::halt_forever();
}

void operator delete[](void*, size_t) noexcept {
    keel::bare::halt_forever();
}
