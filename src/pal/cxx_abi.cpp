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

double ldexp(double x, int exp) noexcept {
    if (x == 0.0 || exp == 0) return x;
    uint64_t bits = 0u;
    memcpy(&bits, &x, sizeof(bits));
    if (((bits >> 52u) & 0x7FFu) == 0x7FFu) return x; // NaN or +/-Inf

    // Clamp to max finite-to-subnormal span of IEEE-754 binary64 (1023 - (-1074) = 2097).
    if (exp > 2100) exp = 2100;
    if (exp < -2100) exp = -2100;

    auto make_pow2 = [](int e) noexcept -> double {
        const uint64_t fb = static_cast<uint64_t>(e + 1023) << 52u;
        double f = 0.0;
        memcpy(&f, &fb, sizeof(f));
        return f;
    };

    // O(1): at most 3 multiplications, preserving subnormal rounding, overflow, and underflow.
    if (exp > 1023) { x *= make_pow2(1023); exp -= 1023; }
    if (exp > 1023) { x *= make_pow2(1023); exp -= 1023; }
    if (exp < -1022) { x *= make_pow2(-1022); exp += 1022; }
    if (exp < -1022) { x *= make_pow2(-1022); exp += 1022; }
    return x * make_pow2(exp);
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

// IEEE-754 helper functions that Clang may lower __builtin_* math calls into when freestanding.
static inline bool bare_isnan_f64(double x) noexcept { return x != x; }
static inline bool bare_isnan_f32(float x) noexcept { return x != x; }

double trunc(double x) noexcept {
    const uint64_t bits = __builtin_bit_cast(uint64_t, x);
    const uint64_t abs_bits = bits & 0x7FFFFFFFFFFFFFFFULL;
    if (abs_bits >= 0x4330000000000000ULL) return x;
    const int64_t iv = static_cast<int64_t>(x);
    const double r = static_cast<double>(iv);
    if (r == 0.0) {
        return __builtin_bit_cast(double, bits & 0x8000000000000000ULL);
    }
    return r;
}

float truncf(float x) noexcept {
    const uint32_t bits = __builtin_bit_cast(uint32_t, x);
    const uint32_t abs_bits = bits & 0x7FFFFFFFu;
    if (abs_bits >= 0x4B000000u) return x;
    const int32_t iv = static_cast<int32_t>(x);
    const float r = static_cast<float>(iv);
    if (r == 0.0f) {
        return __builtin_bit_cast(float, bits & 0x80000000u);
    }
    return r;
}

double floor(double x) noexcept {
    const double t = trunc(x);
    return (t > x) ? (t - 1.0) : t;
}

float floorf(float x) noexcept {
    const float t = truncf(x);
    return (t > x) ? (t - 1.0f) : t;
}

double ceil(double x) noexcept {
    const double t = trunc(x);
    return (t < x) ? (t + 1.0) : t;
}

float ceilf(float x) noexcept {
    const float t = truncf(x);
    return (t < x) ? (t + 1.0f) : t;
}

double round(double x) noexcept {
    const double t = trunc(x);
    const double diff = x - t;
    if (diff >= 0.5) return t + 1.0;
    if (diff <= -0.5) return t - 1.0;
    return t;
}

float roundf(float x) noexcept {
    const float t = truncf(x);
    const float diff = x - t;
    if (diff >= 0.5f) return t + 1.0f;
    if (diff <= -0.5f) return t - 1.0f;
    return t;
}

double fmin(double a, double b) noexcept {
    if (bare_isnan_f64(a)) return b;
    if (bare_isnan_f64(b)) return a;
    if (a == 0.0 && b == 0.0) {
        const uint64_t ba = __builtin_bit_cast(uint64_t, a);
        return ((ba >> 63) != 0) ? a : b;
    }
    return (a < b) ? a : b;
}

float fminf(float a, float b) noexcept {
    if (bare_isnan_f32(a)) return b;
    if (bare_isnan_f32(b)) return a;
    if (a == 0.0f && b == 0.0f) {
        const uint32_t ba = __builtin_bit_cast(uint32_t, a);
        return ((ba >> 31) != 0) ? a : b;
    }
    return (a < b) ? a : b;
}

double fmax(double a, double b) noexcept {
    if (bare_isnan_f64(a)) return b;
    if (bare_isnan_f64(b)) return a;
    if (a == 0.0 && b == 0.0) {
        const uint64_t ba = __builtin_bit_cast(uint64_t, a);
        return ((ba >> 63) != 0) ? b : a;
    }
    return (a > b) ? a : b;
}

float fmaxf(float a, float b) noexcept {
    if (bare_isnan_f32(a)) return b;
    if (bare_isnan_f32(b)) return a;
    if (a == 0.0f && b == 0.0f) {
        const uint32_t ba = __builtin_bit_cast(uint32_t, a);
        return ((ba >> 31) != 0) ? b : a;
    }
    return (a > b) ? a : b;
}

double fabs(double x) noexcept {
    return __builtin_bit_cast(double, __builtin_bit_cast(uint64_t, x) & 0x7FFFFFFFFFFFFFFFULL);
}

float fabsf(float x) noexcept {
    return __builtin_bit_cast(float, __builtin_bit_cast(uint32_t, x) & 0x7FFFFFFFu);
}

double copysign(double x, double y) noexcept {
    const uint64_t mx = __builtin_bit_cast(uint64_t, x) & 0x7FFFFFFFFFFFFFFFULL;
    const uint64_t sy = __builtin_bit_cast(uint64_t, y) & 0x8000000000000000ULL;
    return __builtin_bit_cast(double, mx | sy);
}

float copysignf(float x, float y) noexcept {
    const uint32_t mx = __builtin_bit_cast(uint32_t, x) & 0x7FFFFFFFu;
    const uint32_t sy = __builtin_bit_cast(uint32_t, y) & 0x80000000u;
    return __builtin_bit_cast(float, mx | sy);
}

double nearbyint(double x) noexcept {
    const double t = trunc(x);
    const double diff = fabs(x - t);
    if (diff > 0.5) return (x >= 0.0) ? (t + 1.0) : (t - 1.0);
    if (diff < 0.5) return t;
    const int64_t iv = static_cast<int64_t>(t);
    if ((iv & 1) == 0) return t;
    return (x >= 0.0) ? (t + 1.0) : (t - 1.0);
}

float nearbyintf(float x) noexcept {
    const float t = truncf(x);
    const float diff = fabsf(x - t);
    if (diff > 0.5f) return (x >= 0.0f) ? (t + 1.0f) : (t - 1.0f);
    if (diff < 0.5f) return t;
    const int32_t iv = static_cast<int32_t>(t);
    if ((iv & 1) == 0) return t;
    return (x >= 0.0f) ? (t + 1.0f) : (t - 1.0f);
}

double rint(double x) noexcept { return nearbyint(x); }
float rintf(float x) noexcept { return nearbyintf(x); }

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
