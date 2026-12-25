#include "hwy/abort.h"
#include "hwy/base.h"
#include "hwy/detect_targets.h"
#include "hwy/targets.h"

#include "keel/bare/arch.h"

namespace hwy {
namespace {

AbortFunc g_abort_func = nullptr;
int64_t g_supported_targets_for_test = 0;
int64_t g_supported_mask = LimitsMax<int64_t>();

#if HWY_ARCH_X86
inline void cpuid_count_x86(uint32_t leaf, uint32_t subleaf, uint32_t* abcd) noexcept {
    uint32_t a = 0u, b = 0u, c = 0u, d = 0u;
    asm volatile("cpuid"
                 : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                 : "a"(leaf), "c"(subleaf));
    abcd[0] = a;
    abcd[1] = b;
    abcd[2] = c;
    abcd[3] = d;
}

inline bool bit_set(uint32_t reg, uint32_t idx) noexcept {
    return (reg & (1u << idx)) != 0u;
}

inline uint32_t read_xcr0_x86() noexcept {
    uint32_t lo = 0u, hi = 0u;
    asm volatile(".byte 0x0F, 0x01, 0xD0" : "=a"(lo), "=d"(hi) : "c"(0u));
    return lo;
}

int64_t detect_x86_targets() noexcept {
    int64_t bits = HWY_SCALAR | HWY_EMU128;
#if HWY_ARCH_X86_64
    bits |= HWY_SSE2;
#endif
    uint32_t abcd[4]{};
    cpuid_count_x86(0u, 0u, abcd);
    const uint32_t max_level = abcd[0];

    cpuid_count_x86(1u, 0u, abcd);
    const bool has_sse = bit_set(abcd[3], 25u);
    const bool has_sse2 = bit_set(abcd[3], 26u);
    const bool has_sse3 = bit_set(abcd[2], 0u);
    const bool has_clmul = bit_set(abcd[2], 1u);
    const bool has_ssse3 = bit_set(abcd[2], 9u);
    const bool has_fma = bit_set(abcd[2], 12u);
    const bool has_sse41 = bit_set(abcd[2], 19u);
    const bool has_sse42 = bit_set(abcd[2], 20u);
    const bool has_aes = bit_set(abcd[2], 25u);
    const bool has_xsave = bit_set(abcd[2], 26u);
    const bool has_osxsave = bit_set(abcd[2], 27u);
    const bool has_avx = bit_set(abcd[2], 28u);
    const bool has_f16c = bit_set(abcd[2], 29u);

    cpuid_count_x86(0x80000001u, 0u, abcd);
    const bool has_lzcnt = bit_set(abcd[2], 5u);

    bool has_bmi = false;
    bool has_avx2 = false;
    bool has_bmi2 = false;
    if (max_level >= 7u) {
        cpuid_count_x86(7u, 0u, abcd);
        has_bmi = bit_set(abcd[1], 3u);
        has_avx2 = bit_set(abcd[1], 5u);
        has_bmi2 = bit_set(abcd[1], 8u);
    }

    const bool ok_sse2 = has_sse && has_sse2;
    const bool ok_ssse3 = ok_sse2 && has_sse3 && has_ssse3;
    const bool ok_sse4 = ok_ssse3 && has_sse41 && has_sse42 && has_clmul && has_aes;
    if (ok_sse2) bits |= HWY_SSE2;
    if (ok_ssse3) bits |= HWY_SSSE3;
    if (ok_sse4) bits |= HWY_SSE4;

    bool ok_bmi2_fma = true;
#ifndef HWY_DISABLE_BMI2_FMA
    ok_bmi2_fma = has_bmi && has_bmi2 && has_fma;
#endif
    bool ok_f16c = true;
#ifndef HWY_DISABLE_F16C
    ok_f16c = has_f16c;
#endif

    if (ok_sse4 && has_avx && has_avx2 && has_lzcnt && ok_bmi2_fma && ok_f16c) {
        if (has_xsave && has_osxsave) {
            const uint32_t xcr0 = read_xcr0_x86();
            if (bit_set(xcr0, 1u) && bit_set(xcr0, 2u)) {
                bits |= HWY_AVX2;
            }
        }
    }
    return bits;
}
#endif // HWY_ARCH_X86

int64_t detect_targets() noexcept {
#if HWY_ARCH_X86
    return detect_x86_targets();
#else
    return HWY_SCALAR | HWY_EMU128 | HWY_STATIC_TARGET;
#endif
}

ChosenTarget g_chosen_target{};

struct EagerChosenTargetInit {
    EagerChosenTargetInit() noexcept {
        // Initialize ChosenTarget once on BSP before SMP tile worker threads start so the
        // non-atomic mask_ under HWY_NO_LIBCXX=1 is strictly read-only during dispatch.
        g_chosen_target.Update(SupportedTargets());
    }
};

EagerChosenTargetInit g_eager_chosen_target_init{};

} // namespace

HWY_DLLEXPORT AbortFunc& GetAbortFunc() {
    return g_abort_func;
}

HWY_DLLEXPORT AbortFunc SetAbortFunc(AbortFunc func) {
    AbortFunc prev = g_abort_func;
    g_abort_func = func;
    return prev;
}

HWY_DLLEXPORT HWY_NORETURN void Abort(const char* file, int line, const char* /*format*/, ...) {
    if (g_abort_func) {
        g_abort_func(file, line, "Highway SIMD abort");
    }
    keel::bare::console_write("[KEEL-BARE] FATAL: Highway SIMD abort\n");
    keel::bare::halt_forever();
}

HWY_DLLEXPORT void DisableTargets(int64_t disabled_targets) {
    g_supported_mask = static_cast<int64_t>(~disabled_targets);
    GetChosenTarget().DeInit();
}

HWY_DLLEXPORT void SetSupportedTargetsForTest(int64_t targets) {
    g_supported_targets_for_test = targets;
    GetChosenTarget().DeInit();
}

HWY_DLLEXPORT int64_t SupportedTargets() {
    int64_t targets = g_supported_targets_for_test;
    if (HWY_LIKELY(targets == 0)) {
        targets = detect_targets();
        GetChosenTarget().Update(targets);
    }
    targets &= g_supported_mask;
    return targets == 0 ? HWY_STATIC_TARGET : targets;
}

HWY_DLLEXPORT ChosenTarget& GetChosenTarget() {
    return g_chosen_target;
}

} // namespace hwy
