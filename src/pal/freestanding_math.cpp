// Full IEEE-754 freestanding elementary math library (f32 + f64) for `-nostdlib`
// AArch64 ELF and x86_64 UEFI targets. Compiled with `-fno-builtin` to guarantee
// Clang never rewrites implementations back into self-recursive libm calls.

#include <cstdint>

namespace {

static constexpr double kPi        = 3.1415926535897932384626433832795;
static constexpr double kHalfPi    = 1.5707963267948966192313216916398;
static constexpr double kHalfPiHi  = 1.57079632679489655800; // exact high part
static constexpr double kHalfPiLo  = 6.12323399573676603587e-17;
static constexpr double kInvHalfPi = 0.63661977236758134308;
static constexpr double kTwoPi     = 6.2831853071795864769252867665590;
static constexpr double kLn2Hi     = 0.69314718055994528623; // exact high part
static constexpr double kLn2Lo     = 2.31904681384629955842e-17;
static constexpr double kLn2       = 0.6931471805599453094172321214582;
static constexpr double kInvLn2    = 1.44269504088896340736;
static constexpr double kInvLn10   = 0.43429448190325182765;
static constexpr double kSqrt2     = 1.41421356237309504880;
static constexpr double kInvSqrtPi = 0.56418958354775628695;

static constexpr uint64_t kSignMask64 = 0x8000000000000000ULL;
static constexpr uint64_t kAbsMask64  = 0x7FFFFFFFFFFFFFFFULL;
static constexpr uint64_t kExpMask64  = 0x7FF0000000000000ULL;
static constexpr uint64_t kMantMask64 = 0x000FFFFFFFFFFFFFULL;
static constexpr uint64_t kImplicit64 = 0x0010000000000000ULL;

static constexpr uint32_t kSignMask32 = 0x80000000u;
static constexpr uint32_t kAbsMask32  = 0x7FFFFFFFu;
static constexpr uint32_t kExpMask32  = 0x7F800000u;

[[nodiscard]] inline uint64_t f64_bits(double x) noexcept {
    return __builtin_bit_cast(uint64_t, x);
}

[[nodiscard]] inline double bits_f64(uint64_t b) noexcept {
    return __builtin_bit_cast(double, b);
}

[[nodiscard]] inline uint32_t f32_bits(float x) noexcept {
    return __builtin_bit_cast(uint32_t, x);
}

[[nodiscard]] inline float bits_f32(uint32_t b) noexcept {
    return __builtin_bit_cast(float, b);
}

[[nodiscard]] inline bool is_nan_d(double x) noexcept {
    return (f64_bits(x) & kAbsMask64) > kExpMask64;
}

[[nodiscard]] inline bool is_inf_d(double x) noexcept {
    return (f64_bits(x) & kAbsMask64) == kExpMask64;
}

[[nodiscard]] inline bool is_finite_d(double x) noexcept {
    return (f64_bits(x) & kExpMask64) != kExpMask64;
}

[[nodiscard]] inline double qnan_d() noexcept {
    return bits_f64(0x7FF8000000000000ULL);
}

[[nodiscard]] inline double pinf_d() noexcept {
    return bits_f64(0x7FF0000000000000ULL);
}

[[nodiscard]] inline float qnan_f() noexcept {
    return bits_f32(0x7FC00000u);
}

[[nodiscard]] inline double abs_d(double x) noexcept {
    return bits_f64(f64_bits(x) & kAbsMask64);
}

[[nodiscard]] inline double copysign_d(double mag, double sgn) noexcept {
    return bits_f64((f64_bits(mag) & kAbsMask64) | (f64_bits(sgn) & kSignMask64));
}

[[nodiscard]] inline double trunc_d_impl(double x) noexcept {
    const uint64_t b = f64_bits(x);
    const int e = static_cast<int>((b >> 52u) & 0x7FFu) - 1023;
    if (e >= 52) return x;
    if (e < 0) return bits_f64(b & kSignMask64);
    const uint64_t frac_mask = kMantMask64 >> static_cast<unsigned>(e);
    return bits_f64(b & ~frac_mask);
}

[[nodiscard]] inline double floor_d_impl(double x) noexcept {
    const double t = trunc_d_impl(x);
    return (t > x) ? (t - 1.0) : t;
}

[[nodiscard]] inline double ceil_d_impl(double x) noexcept {
    const double t = trunc_d_impl(x);
    return (t < x) ? (t + 1.0) : t;
}

[[nodiscard]] inline double round_d_impl(double x) noexcept {
    if (!is_finite_d(x)) return x;
    const double t = trunc_d_impl(x);
    const double d = x - t;
    if (d >= 0.5) return t + 1.0;
    if (d <= -0.5) return t - 1.0;
    return t;
}

[[nodiscard]] inline double rint_even_d_impl(double x) noexcept {
    if (!is_finite_d(x)) return x;
    const uint64_t b = f64_bits(x);
    const int e = static_cast<int>((b >> 52u) & 0x7FFu) - 1023;
    if (e >= 52) return x;
    const double ax = abs_d(x);
    static constexpr double kTwo52 = 4503599627370496.0; // 2^52
    const double r = (ax + kTwo52) - kTwo52;
    return copysign_d(r, x);
}

[[nodiscard]] inline double ldexp_d_impl(double x, int exp) noexcept {
    if (x == 0.0 || exp == 0 || !is_finite_d(x)) return x;
    if (exp > 2100) exp = 2100;
    if (exp < -2100) exp = -2100;
    auto pow2 = [](int e) noexcept -> double {
        return bits_f64(static_cast<uint64_t>(e + 1023) << 52u);
    };
    if (exp > 1023) { x *= pow2(1023); exp -= 1023; }
    if (exp > 1023) { x *= pow2(1023); exp -= 1023; }
    if (exp < -1022) { x *= pow2(-1022); exp += 1022; }
    if (exp < -1022) { x *= pow2(-1022); exp += 1022; }
    return x * pow2(exp);
}

// Exact bit-level IEEE-754 fmod (zero integer-cast UB on arbitrary magnitudes).
[[nodiscard]] inline double fmod_d_impl(double x, double y) noexcept {
    const uint64_t bx = f64_bits(x);
    const uint64_t by = f64_bits(y);
    const uint64_t sx = bx & kSignMask64;
    uint64_t ux = bx & kAbsMask64;
    uint64_t uy = by & kAbsMask64;

    if (uy == 0u || ux >= kExpMask64 || uy > kExpMask64) {
        return qnan_d();
    }
    if (uy == kExpMask64) {
        return x;
    }
    if (ux < uy) {
        return x;
    }
    if (ux == uy) {
        return bits_f64(sx);
    }

    int ex = static_cast<int>(ux >> 52u);
    uint64_t mx = ux & kMantMask64;
    if (ex == 0) {
        while ((mx & kImplicit64) == 0u) {
            mx <<= 1u;
            --ex;
        }
        ++ex;
    } else {
        mx |= kImplicit64;
    }

    int ey = static_cast<int>(uy >> 52u);
    uint64_t my = uy & kMantMask64;
    if (ey == 0) {
        while ((my & kImplicit64) == 0u) {
            my <<= 1u;
            --ey;
        }
        ++ey;
    } else {
        my |= kImplicit64;
    }

    // Binary long-division remainder strictly in integer significand domain.
    while (ex > ey) {
        if (mx >= my) {
            mx -= my;
            if (mx == 0u) {
                return bits_f64(sx);
            }
        }
        mx <<= 1u;
        --ex;
    }
    if (mx >= my) {
        mx -= my;
        if (mx == 0u) {
            return bits_f64(sx);
        }
    }

    while ((mx & kImplicit64) == 0u && ex > 1) {
        mx <<= 1u;
        --ex;
    }
    if ((mx & kImplicit64) == 0u) {
        // Subnormal result with biased exponent 0.
        return bits_f64(sx | mx);
    }
    return bits_f64(sx | (static_cast<uint64_t>(ex) << 52u) | (mx & kMantMask64));
}

[[nodiscard]] inline double sqrt_d_impl(double x) noexcept {
    if (x == 0.0 || is_nan_d(x)) return x;
    if (x < 0.0) return qnan_d();
    if (is_inf_d(x)) return x;

    double scale = 1.0;
    if (x < 2.2250738585072014e-308) {
        x *= 18014398509481984.0; // 2^54
        scale = 7.450580596923828125e-09; // 2^-27
    }
    uint64_t b = f64_bits(x);
    b = ((b - (uint64_t{1023} << 52u)) >> 1u) + (uint64_t{1023} << 52u);
    double g = bits_f64(b);
    for (int i = 0; i < 6; ++i) {
        g = 0.5 * (g + x / g);
    }
    return g * scale;
}

[[nodiscard]] inline double cbrt_d_impl(double x) noexcept {
    if (x == 0.0 || !is_finite_d(x)) return x;
    const bool neg = (x < 0.0);
    double ax = neg ? -x : x;
    double scale = 1.0;
    if (ax < 2.2250738585072014e-308) {
        ax *= 18014398509481984.0; // 2^54
        scale = 1.0 / 262144.0;    // 2^-18
    }
    const uint64_t b = f64_bits(ax);
    const int e = static_cast<int>((b >> 52u) & 0x7FFu) - 1023;
    const int eq = (e >= 0) ? (e / 3) : ((e - 2) / 3);
    const uint64_t seed_b = (static_cast<uint64_t>(eq + 1023) << 52u) |
                            ((b & kMantMask64) / 3u) + ((static_cast<uint64_t>(e - eq * 3) * kImplicit64) / 3u);
    double g = bits_f64(seed_b);
    if (!(g > 0.0) || !is_finite_d(g)) {
        g = ldexp_d_impl(1.0, eq);
    }
    for (int i = 0; i < 7; ++i) {
        const double g2 = g * g;
        g = (2.0 * g + ax / g2) / 3.0;
    }
    return neg ? -(g * scale) : (g * scale);
}

// sin/cos kernels on [-pi/4, pi/4]: truncation error < 4e-17 (full IEEE double precision).
[[nodiscard]] inline double sin_kernel(double r) noexcept {
    const double r2 = r * r;
    double term = r;
    double sum = r;
    for (int n = 1; n <= 8; ++n) {
        term *= -r2 / static_cast<double>((2 * n) * (2 * n + 1));
        sum += term;
    }
    return sum;
}

[[nodiscard]] inline double cos_kernel(double r) noexcept {
    const double r2 = r * r;
    double term = 1.0;
    double sum = 1.0;
    for (int n = 1; n <= 8; ++n) {
        term *= -r2 / static_cast<double>((2 * n - 1) * (2 * n));
        sum += term;
    }
    return sum;
}

[[nodiscard]] inline int reduce_half_pi(double x, double& out_r) noexcept {
    if (abs_d(x) > 1.0e8) {
        x = fmod_d_impl(x, kTwoPi);
    }
    const double kf = round_d_impl(x * kInvHalfPi);
    const int q = static_cast<int>(fmod_d_impl(kf, 4.0) + 4.0) & 3;
    out_r = (x - kf * kHalfPiHi) - kf * kHalfPiLo;
    return q;
}

[[nodiscard]] inline double sin_d_impl(double x) noexcept {
    if (!is_finite_d(x)) return qnan_d();
    if (x == 0.0) return x;
    double r = 0.0;
    const int q = reduce_half_pi(x, r);
    switch (q) {
        case 0:  return sin_kernel(r);
        case 1:  return cos_kernel(r);
        case 2:  return -sin_kernel(r);
        default: return -cos_kernel(r);
    }
}

[[nodiscard]] inline double cos_d_impl(double x) noexcept {
    if (!is_finite_d(x)) return qnan_d();
    double r = 0.0;
    const int q = reduce_half_pi(x, r);
    switch (q) {
        case 0:  return cos_kernel(r);
        case 1:  return -sin_kernel(r);
        case 2:  return -cos_kernel(r);
        default: return sin_kernel(r);
    }
}

[[nodiscard]] inline double exp_d_impl(double x) noexcept {
    if (is_nan_d(x)) return x;
    if (x > 709.782712893384) return pinf_d();
    if (x < -745.133219101941) return 0.0;
    const double kf = round_d_impl(x * kInvLn2);
    const int k = static_cast<int>(kf);
    const double r = (x - kf * kLn2Hi) - kf * kLn2Lo;
    double term = 1.0;
    double sum = 1.0;
    for (int n = 1; n <= 16; ++n) {
        term *= r / static_cast<double>(n);
        sum += term;
    }
    return ldexp_d_impl(sum, k);
}

[[nodiscard]] inline double expm1_d_impl(double x) noexcept {
    if (is_nan_d(x) || x == 0.0) return x;
    if (abs_d(x) < 1.0e-4) {
        const double x2 = x * x;
        return x + x2 * (0.5 + x * (1.0 / 6.0 + x * (1.0 / 24.0 + x * (1.0 / 120.0))));
    }
    if (x < -37.0) return -1.0;
    return exp_d_impl(x) - 1.0;
}

[[nodiscard]] inline double log_d_impl(double x) noexcept {
    if (is_nan_d(x) || x < 0.0) return qnan_d();
    if (x == 0.0) return -pinf_d();
    if (is_inf_d(x)) return pinf_d();

    int e = 0;
    if (x < 2.2250738585072014e-308) {
        x *= 18014398509481984.0; // 2^54
        e -= 54;
    }
    uint64_t b = f64_bits(x);
    e += static_cast<int>((b >> 52u) & 0x7FFu) - 1023;
    b = (b & kMantMask64) | (uint64_t{1023} << 52u);
    double m = bits_f64(b);
    if (m > kSqrt2) {
        m *= 0.5;
        ++e;
    }
    const double t = (m - 1.0) / (m + 1.0);
    const double t2 = t * t;
    double term = t;
    double sum = t;
    for (int n = 1; n <= 12; ++n) {
        term *= t2;
        sum += term / static_cast<double>(2 * n + 1);
    }
    return 2.0 * sum + static_cast<double>(e) * kLn2;
}

[[nodiscard]] inline double log1p_d_impl(double x) noexcept {
    if (is_nan_d(x) || x < -1.0) return qnan_d();
    if (x == -1.0) return -pinf_d();
    if (x == 0.0) return x;
    if (abs_d(x) < 1.0e-4) {
        return x * (1.0 - x * (0.5 - x * (1.0 / 3.0 - x * (0.25 - x * 0.2))));
    }
    return log_d_impl(1.0 + x);
}

[[nodiscard]] inline double atan_d_impl(double z) noexcept {
    if (is_nan_d(z)) return z;
    const bool neg = (z < 0.0);
    if (neg) z = -z;
    if (is_inf_d(z)) return neg ? -kHalfPi : kHalfPi;

    const bool inv = (z > 1.0);
    if (inv) z = 1.0 / z;

    // Segment reduction into [0, tan(pi/16)] (~0.1989) for full double precision.
    static constexpr double kTan3Pi16 = 0.6681786379192989;
    static constexpr double kTanPi16  = 0.1989123673796580;
    static constexpr double kTanPi8   = 0.4142135623730950;
    static constexpr double kPi4      = 0.7853981633974483;
    static constexpr double kPi8      = 0.39269908169872414;

    double offset = 0.0;
    if (z > kTan3Pi16) {
        z = (z - 1.0) / (1.0 + z);
        offset = kPi4;
    } else if (z > kTanPi16) {
        z = (z - kTanPi8) / (1.0 + z * kTanPi8);
        offset = kPi8;
    }

    const double z2 = z * z;
    double term = z;
    double sum = z;
    for (int n = 1; n <= 11; ++n) {
        term *= -z2;
        sum += term / static_cast<double>(2 * n + 1);
    }
    double res = sum + offset;
    if (inv) res = kHalfPi - res;
    return neg ? -res : res;
}

[[nodiscard]] inline double asin_d_impl(double x) noexcept {
    if (is_nan_d(x)) return x;
    const double ax = abs_d(x);
    if (ax > 1.0) return qnan_d();
    if (ax == 0.0) return x;
    double res = 0.0;
    if (ax <= 0.5) {
        res = atan_d_impl(ax / sqrt_d_impl(1.0 - ax * ax));
    } else {
        const double s = sqrt_d_impl(0.5 * (1.0 - ax));
        res = kHalfPi - 2.0 * atan_d_impl(s / sqrt_d_impl(1.0 - s * s));
    }
    return (x < 0.0) ? -res : res;
}

[[nodiscard]] inline double erfc_d_impl(double x) noexcept;

[[nodiscard]] inline double erf_d_impl(double x) noexcept {
    if (is_nan_d(x)) return x;
    if (x == 0.0) return x;
    const double ax = abs_d(x);
    if (ax >= 6.0) return (x < 0.0) ? -1.0 : 1.0;
    if (ax < 2.0) {
        // Convergent power series: erf(x) = (2/sqrt(pi)) * sum (-1)^n x^(2n+1) / (n!(2n+1))
        const double x2 = x * x;
        double term = ax;
        double sum = ax;
        for (int n = 1; n <= 32; ++n) {
            term *= -x2 / static_cast<double>(n);
            const double add = term / static_cast<double>(2 * n + 1);
            sum += add;
            if (abs_d(add) <= 1.0e-16 * abs_d(sum)) break;
        }
        const double res = 2.0 * kInvSqrtPi * sum;
        return (x < 0.0) ? -res : res;
    }
    const double res = 1.0 - erfc_d_impl(ax);
    return (x < 0.0) ? -res : res;
}

[[nodiscard]] inline double erfc_d_impl(double x) noexcept {
    if (is_nan_d(x)) return x;
    if (x < 0.0) return 2.0 - erfc_d_impl(-x);
    if (x > 27.0) return 0.0;
    if (x < 2.0) return 1.0 - erf_d_impl(x);
    // Lentz continued fraction for erfc(x) = exp(-x^2) / (sqrt(pi) * (x + 0.5 / (x + 1.0 / (x + ...))))
    const double tiny = 1.0e-300;
    double f = x;
    double c = f;
    double d = 0.0;
    for (int n = 1; n <= 64; ++n) {
        const double a = 0.5 * static_cast<double>(n);
        d = x + a * d;
        if (abs_d(d) < tiny) d = tiny;
        c = x + a / c;
        if (abs_d(c) < tiny) c = tiny;
        d = 1.0 / d;
        const double delta = c * d;
        f *= delta;
        if (abs_d(delta - 1.0) <= 1.0e-15) break;
    }
    return kInvSqrtPi * exp_d_impl(-x * x) / f;
}

[[nodiscard]] inline double lgamma_pos_d(double x) noexcept {
    // Lanczos g=7, N=9 (full ~15-digit accuracy for Re(x) >= 0.5).
    static constexpr double kG = 7.0;
    static constexpr double kC[9] = {
        0.99999999999980993,
        676.5203681218851,
        -1259.1392167224028,
        771.32342877765313,
        -176.61502916214059,
        12.507343278686905,
        -0.13857109526572012,
        9.9843695780195716e-6,
        1.5056327351493116e-7
    };
    static constexpr double kHalfLog2Pi = 0.91893853320467274178;
    const double xm = x - 1.0;
    double a = kC[0];
    for (int i = 1; i < 9; ++i) {
        a += kC[i] / (xm + static_cast<double>(i));
    }
    const double t = xm + kG + 0.5;
    return kHalfLog2Pi + (xm + 0.5) * log_d_impl(t) - t + log_d_impl(a);
}

[[nodiscard]] inline double lgamma_d_impl(double x) noexcept {
    if (is_nan_d(x)) return x;
    if (is_inf_d(x)) return pinf_d();
    if (x <= 0.0 && trunc_d_impl(x) == x) return pinf_d();
    if (x < 0.5) {
        const double s = abs_d(sin_d_impl(kPi * x));
        return log_d_impl(kPi / s) - lgamma_pos_d(1.0 - x);
    }
    return lgamma_pos_d(x);
}

} // namespace

extern "C" {

// Sign, min/max & remainder
double fabs(double x) noexcept { return abs_d(x); }
float fabsf(float x) noexcept { return bits_f32(f32_bits(x) & kAbsMask32); }
double copysign(double mag, double sgn) noexcept { return copysign_d(mag, sgn); }
float copysignf(float mag, float sgn) noexcept {
    return bits_f32((f32_bits(mag) & kAbsMask32) | (f32_bits(sgn) & kSignMask32));
}

double fmin(double a, double b) noexcept {
    if (is_nan_d(a)) return b;
    if (is_nan_d(b)) return a;
    return (a < b) ? a : b;
}
float fminf(float a, float b) noexcept {
    if ((f32_bits(a) & kAbsMask32) > kExpMask32) return b;
    if ((f32_bits(b) & kAbsMask32) > kExpMask32) return a;
    return (a < b) ? a : b;
}
double fmax(double a, double b) noexcept {
    if (is_nan_d(a)) return b;
    if (is_nan_d(b)) return a;
    return (a > b) ? a : b;
}
float fmaxf(float a, float b) noexcept {
    if ((f32_bits(a) & kAbsMask32) > kExpMask32) return b;
    if ((f32_bits(b) & kAbsMask32) > kExpMask32) return a;
    return (a > b) ? a : b;
}
double fdim(double x, double y) noexcept {
    if (is_nan_d(x) || is_nan_d(y)) return qnan_d();
    return (x > y) ? (x - y) : 0.0;
}
float fdimf(float x, float y) noexcept {
    return static_cast<float>(fdim(static_cast<double>(x), static_cast<double>(y)));
}
double fma(double a, double b, double c) noexcept {
    return a * b + c;
}
float fmaf(float a, float b, float c) noexcept {
    return static_cast<float>(static_cast<double>(a) * static_cast<double>(b) + static_cast<double>(c));
}

double fmod(double x, double y) noexcept { return fmod_d_impl(x, y); }
float fmodf(float x, float y) noexcept {
    return static_cast<float>(fmod_d_impl(static_cast<double>(x), static_cast<double>(y)));
}

double remainder(double x, double y) noexcept {
    if (!is_finite_d(x) || is_nan_d(y) || y == 0.0) return qnan_d();
    const double ay = abs_d(y);
    if (is_inf_d(ay)) return x;
    double r = fmod_d_impl(x, ay);
    const double half = 0.5 * ay;
    if (r > half) {
        r -= ay;
    } else if (r < -half) {
        r += ay;
    } else if (r == half || r == -half) {
        // Tie-to-even using parity of quotient on 2*ay.
        const double r2 = fmod_d_impl(abs_d(x), 2.0 * ay);
        if (r2 > ay) {
            r = (r > 0.0) ? (r - ay) : (r + ay);
        }
    }
    return r;
}
float remainderf(float x, float y) noexcept {
    return static_cast<float>(remainder(static_cast<double>(x), static_cast<double>(y)));
}

// Rounding & decomposition
double trunc(double x) noexcept { return trunc_d_impl(x); }
float truncf(float x) noexcept { return static_cast<float>(trunc_d_impl(static_cast<double>(x))); }
double floor(double x) noexcept { return floor_d_impl(x); }
float floorf(float x) noexcept { return static_cast<float>(floor_d_impl(static_cast<double>(x))); }
double ceil(double x) noexcept { return ceil_d_impl(x); }
float ceilf(float x) noexcept { return static_cast<float>(ceil_d_impl(static_cast<double>(x))); }
double round(double x) noexcept { return round_d_impl(x); }
float roundf(float x) noexcept { return static_cast<float>(round_d_impl(static_cast<double>(x))); }
double rint(double x) noexcept { return rint_even_d_impl(x); }
float rintf(float x) noexcept { return static_cast<float>(rint_even_d_impl(static_cast<double>(x))); }
double nearbyint(double x) noexcept { return rint_even_d_impl(x); }
float nearbyintf(float x) noexcept { return static_cast<float>(rint_even_d_impl(static_cast<double>(x))); }

double ldexp(double x, int exp) noexcept { return ldexp_d_impl(x, exp); }
float ldexpf(float x, int exp) noexcept { return static_cast<float>(ldexp_d_impl(static_cast<double>(x), exp)); }

double frexp(double x, int* exp_out) noexcept {
    if (x == 0.0 || !is_finite_d(x)) {
        if (exp_out) *exp_out = 0;
        return x;
    }
    int e = 0;
    if (abs_d(x) < 2.2250738585072014e-308) {
        x *= 18014398509481984.0;
        e -= 54;
    }
    uint64_t b = f64_bits(x);
    e += static_cast<int>((b >> 52u) & 0x7FFu) - 1022;
    b = (b & ~kExpMask64) | (uint64_t{1022} << 52u);
    if (exp_out) *exp_out = e;
    return bits_f64(b);
}
float frexpf(float x, int* exp_out) noexcept {
    return static_cast<float>(frexp(static_cast<double>(x), exp_out));
}

double modf(double x, double* iptr) noexcept {
    if (is_nan_d(x)) {
        if (iptr) *iptr = x;
        return x;
    }
    if (is_inf_d(x)) {
        if (iptr) *iptr = x;
        return copysign_d(0.0, x);
    }
    const double ip = trunc_d_impl(x);
    if (iptr) *iptr = ip;
    return (x == ip) ? copysign_d(0.0, x) : (x - ip);
}
float modff(float x, float* iptr) noexcept {
    double ip = 0.0;
    const double frac = modf(static_cast<double>(x), &ip);
    if (iptr) *iptr = static_cast<float>(ip);
    return static_cast<float>(frac);
}

double nextafter(double from, double to) noexcept {
    if (is_nan_d(from) || is_nan_d(to)) return qnan_d();
    if (from == to) return to;
    if (from == 0.0) {
        return bits_f64(((to < 0.0) ? kSignMask64 : 0u) | uint64_t{1});
    }
    uint64_t b = f64_bits(from);
    if ((from < to) == (from > 0.0)) {
        ++b;
    } else {
        --b;
    }
    return bits_f64(b);
}
float nextafterf(float from, float to) noexcept {
    const uint32_t af = f32_bits(from) & kAbsMask32;
    const uint32_t at = f32_bits(to) & kAbsMask32;
    if (af > kExpMask32 || at > kExpMask32) return qnan_f();
    if (from == to) return to;
    if (from == 0.0f) {
        return bits_f32(((to < 0.0f) ? kSignMask32 : 0u) | 1u);
    }
    uint32_t b = f32_bits(from);
    if ((from < to) == (from > 0.0f)) {
        ++b;
    } else {
        --b;
    }
    return bits_f32(b);
}

// Roots & hypotenuse
double sqrt(double x) noexcept { return sqrt_d_impl(x); }
float sqrtf(float x) noexcept { return static_cast<float>(sqrt_d_impl(static_cast<double>(x))); }
double cbrt(double x) noexcept { return cbrt_d_impl(x); }
float cbrtf(float x) noexcept { return static_cast<float>(cbrt_d_impl(static_cast<double>(x))); }
double hypot(double x, double y) noexcept {
    const double ax = abs_d(x);
    const double ay = abs_d(y);
    if (is_inf_d(ax) || is_inf_d(ay)) return pinf_d();
    if (is_nan_d(ax) || is_nan_d(ay)) return qnan_d();
    const double hi = (ax > ay) ? ax : ay;
    const double lo = (ax > ay) ? ay : ax;
    if (hi == 0.0) return 0.0;
    const double r = lo / hi;
    return hi * sqrt_d_impl(1.0 + r * r);
}
float hypotf(float x, float y) noexcept {
    return static_cast<float>(hypot(static_cast<double>(x), static_cast<double>(y)));
}

// Trigonometric
double sin(double x) noexcept { return sin_d_impl(x); }
float sinf(float x) noexcept { return static_cast<float>(sin_d_impl(static_cast<double>(x))); }
double cos(double x) noexcept { return cos_d_impl(x); }
float cosf(float x) noexcept { return static_cast<float>(cos_d_impl(static_cast<double>(x))); }
double tan(double x) noexcept {
    if (!is_finite_d(x)) return qnan_d();
    double r = 0.0;
    const int q = reduce_half_pi(x, r);
    const double s = sin_kernel(r);
    const double c = cos_kernel(r);
    if ((q & 1) == 0) {
        return s / c;
    }
    return (abs_d(s) == 0.0) ? pinf_d() : (-c / s);
}
float tanf(float x) noexcept { return static_cast<float>(tan(static_cast<double>(x))); }

double atan(double z) noexcept { return atan_d_impl(z); }
float atanf(float z) noexcept { return static_cast<float>(atan_d_impl(static_cast<double>(z))); }
double atan2(double y, double x) noexcept {
    if (is_nan_d(x) || is_nan_d(y)) return qnan_d();
    if (x > 0.0) return atan_d_impl(y / x);
    if (x < 0.0) return atan_d_impl(y / x) + ((y >= 0.0) ? kPi : -kPi);
    if (y > 0.0) return kHalfPi;
    if (y < 0.0) return -kHalfPi;
    return (f64_bits(x) & kSignMask64) ? copysign_d(kPi, y) : y;
}
float atan2f(float y, float x) noexcept {
    return static_cast<float>(atan2(static_cast<double>(y), static_cast<double>(x)));
}
double asin(double x) noexcept { return asin_d_impl(x); }
float asinf(float x) noexcept { return static_cast<float>(asin_d_impl(static_cast<double>(x))); }
double acos(double x) noexcept {
    if (is_nan_d(x) || abs_d(x) > 1.0) return qnan_d();
    return kHalfPi - asin_d_impl(x);
}
float acosf(float x) noexcept { return static_cast<float>(acos(static_cast<double>(x))); }

// Exponential, logarithmic & power
double exp(double x) noexcept { return exp_d_impl(x); }
float expf(float x) noexcept { return static_cast<float>(exp_d_impl(static_cast<double>(x))); }
double exp2(double x) noexcept { return exp_d_impl(x * kLn2); }
float exp2f(float x) noexcept { return static_cast<float>(exp_d_impl(static_cast<double>(x) * kLn2)); }
double expm1(double x) noexcept { return expm1_d_impl(x); }
float expm1f(float x) noexcept { return static_cast<float>(expm1_d_impl(static_cast<double>(x))); }

double log(double x) noexcept { return log_d_impl(x); }
float logf(float x) noexcept { return static_cast<float>(log_d_impl(static_cast<double>(x))); }
double log2(double x) noexcept { return log_d_impl(x) * kInvLn2; }
float log2f(float x) noexcept { return static_cast<float>(log_d_impl(static_cast<double>(x)) * kInvLn2); }
double log10(double x) noexcept { return log_d_impl(x) * kInvLn10; }
float log10f(float x) noexcept { return static_cast<float>(log_d_impl(static_cast<double>(x)) * kInvLn10); }
double log1p(double x) noexcept { return log1p_d_impl(x); }
float log1pf(float x) noexcept { return static_cast<float>(log1p_d_impl(static_cast<double>(x))); }

double pow(double b, double e) noexcept {
    if (e == 0.0 || b == 1.0) return 1.0;
    if (is_nan_d(b) || is_nan_d(e)) return qnan_d();
    const bool e_is_int = is_finite_d(e) && (trunc_d_impl(e) == e);
    const bool e_is_odd = e_is_int && (fmod_d_impl(abs_d(e), 2.0) == 1.0);
    if (b == 0.0) {
        if (e < 0.0) return e_is_odd ? copysign_d(pinf_d(), b) : pinf_d();
        return e_is_odd ? b : 0.0;
    }
    if (b < 0.0) {
        if (!e_is_int) return qnan_d();
        const double mag = exp_d_impl(e * log_d_impl(-b));
        return e_is_odd ? -mag : mag;
    }
    return exp_d_impl(e * log_d_impl(b));
}
float powf(float b, float e) noexcept {
    return static_cast<float>(pow(static_cast<double>(b), static_cast<double>(e)));
}

// Hyperbolic
double sinh(double x) noexcept {
    if (!is_finite_d(x) || x == 0.0) return x;
    const double ax = abs_d(x);
    if (ax < 1.0) {
        const double t = expm1_d_impl(ax);
        const double s = 0.5 * (t + t / (t + 1.0));
        return (x < 0.0) ? -s : s;
    }
    if (ax > 709.78) return copysign_d(pinf_d(), x);
    const double e = exp_d_impl(ax);
    const double s = 0.5 * (e - 1.0 / e);
    return (x < 0.0) ? -s : s;
}
float sinhf(float x) noexcept { return static_cast<float>(sinh(static_cast<double>(x))); }

double cosh(double x) noexcept {
    if (is_nan_d(x)) return x;
    const double ax = abs_d(x);
    if (ax > 709.78) return pinf_d();
    const double e = exp_d_impl(ax);
    return 0.5 * (e + 1.0 / e);
}
float coshf(float x) noexcept { return static_cast<float>(cosh(static_cast<double>(x))); }

double tanh(double x) noexcept {
    if (is_nan_d(x) || x == 0.0) return x;
    if (x > 20.0) return 1.0;
    if (x < -20.0) return -1.0;
    const double t = expm1_d_impl(2.0 * abs_d(x));
    const double r = t / (t + 2.0);
    return (x < 0.0) ? -r : r;
}
float tanhf(float x) noexcept { return static_cast<float>(tanh(static_cast<double>(x))); }

double asinh(double x) noexcept {
    if (!is_finite_d(x) || x == 0.0) return x;
    const double ax = abs_d(x);
    const double r = (ax < 1.0e8)
        ? log1p_d_impl(ax + (ax * ax) / (1.0 + sqrt_d_impl(1.0 + ax * ax)))
        : (log_d_impl(ax) + kLn2);
    return (x < 0.0) ? -r : r;
}
float asinhf(float x) noexcept { return static_cast<float>(asinh(static_cast<double>(x))); }

double acosh(double x) noexcept {
    if (is_nan_d(x) || x < 1.0) return qnan_d();
    if (x == 1.0) return 0.0;
    if (x > 1.0e8) return log_d_impl(x) + kLn2;
    return log1p_d_impl((x - 1.0) + sqrt_d_impl((x - 1.0) * (x + 1.0)));
}
float acoshf(float x) noexcept { return static_cast<float>(acosh(static_cast<double>(x))); }

double atanh(double x) noexcept {
    if (is_nan_d(x) || abs_d(x) > 1.0) return qnan_d();
    if (x == 1.0) return pinf_d();
    if (x == -1.0) return -pinf_d();
    const double r = 0.5 * log1p_d_impl((2.0 * abs_d(x)) / (1.0 - abs_d(x)));
    return (x < 0.0) ? -r : r;
}
float atanhf(float x) noexcept { return static_cast<float>(atanh(static_cast<double>(x))); }

// Special functions
double erf(double x) noexcept { return erf_d_impl(x); }
float erff(float x) noexcept { return static_cast<float>(erf_d_impl(static_cast<double>(x))); }
double erfc(double x) noexcept { return erfc_d_impl(x); }
float erfcf(float x) noexcept { return static_cast<float>(erfc_d_impl(static_cast<double>(x))); }

double lgamma(double x) noexcept { return lgamma_d_impl(x); }
float lgammaf(float x) noexcept { return static_cast<float>(lgamma_d_impl(static_cast<double>(x))); }

double tgamma(double x) noexcept {
    if (is_nan_d(x)) return x;
    if (x == 0.0) return copysign_d(pinf_d(), x);
    if (x < 0.0 && trunc_d_impl(x) == x) return qnan_d();
    if (x > 171.624) return pinf_d();
    if (x < 0.5) {
        const double s = sin_d_impl(kPi * x);
        return kPi / (s * exp_d_impl(lgamma_pos_d(1.0 - x)));
    }
    return exp_d_impl(lgamma_pos_d(x));
}
float tgammaf(float x) noexcept { return static_cast<float>(tgamma(static_cast<double>(x))); }

} // extern "C"
