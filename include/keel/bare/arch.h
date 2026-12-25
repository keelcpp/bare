#pragma once

#include "keel/core.h"
#include "keel/string.h"

namespace keel::bare {

enum class ArchKind : u8 {
    Host = 0,
    AArch64 = 1,
    X86_64 = 2,
    Riscv64 = 3,
    LoongArch64 = 4,
};

inline constexpr usize kPageShift = 12u;
inline constexpr usize kPageSize = usize{1} << kPageShift;
inline constexpr usize kPageMask = kPageSize - 1u;

[[nodiscard]] constexpr usize align_down_page(usize value) noexcept {
    return value & ~kPageMask;
}

[[nodiscard]] constexpr usize align_up_page(usize value) noexcept {
    return (value + kPageMask) & ~kPageMask;
}

[[nodiscard]] constexpr u64 align_down_page_u64(u64 value) noexcept {
    return value & ~as<u64>(kPageMask);
}

[[nodiscard]] constexpr u64 align_up_page_u64(u64 value) noexcept {
    return (value + as<u64>(kPageMask)) & ~as<u64>(kPageMask);
}

[[nodiscard]] constexpr bool is_page_aligned(usize value) noexcept {
    return (value & kPageMask) == 0u;
}

[[nodiscard]] constexpr ArchKind current_arch() noexcept {
#if defined(KEEL_FREESTANDING) && (defined(__aarch64__) || defined(_M_ARM64))
    return ArchKind::AArch64;
#elif defined(KEEL_FREESTANDING) && (defined(__x86_64__) || defined(_M_X64))
    return ArchKind::X86_64;
#elif defined(KEEL_FREESTANDING) && defined(__riscv) && (__riscv_xlen == 64)
    return ArchKind::Riscv64;
#elif defined(KEEL_FREESTANDING) && defined(__loongarch64)
    return ArchKind::LoongArch64;
#else
    return ArchKind::Host;
#endif
}

[[nodiscard]] constexpr StringRef arch_name(ArchKind kind) noexcept {
    switch (kind) {
    case ArchKind::Host:
        return "host";
    case ArchKind::AArch64:
        return "aarch64";
    case ArchKind::X86_64:
        return "x86_64";
    case ArchKind::Riscv64:
        return "riscv64";
    case ArchKind::LoongArch64:
        return "loongarch64";
    }
    return "unknown";
}

inline void cpu_relax() noexcept {
#if defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    asm volatile("pause" ::: "memory");
#elif defined(__riscv)
    asm volatile(".insn i 0x0F, 0, x0, x0, 0x010" ::: "memory");
#elif defined(__loongarch__)
    asm volatile("dbar 0" ::: "memory");
#endif
}

#if defined(KEEL_FREESTANDING)
// Platform hooks implemented by each bare-metal arch backend (src/arch/*).
void console_write(StringRef text) noexcept;
[[nodiscard]] StringRef boot_cmdline() noexcept;
[[nodiscard]] u64 monotonic_ticks() noexcept;
[[nodiscard]] u64 monotonic_freq_hz() noexcept;
[[noreturn]] void halt_forever() noexcept;
[[noreturn]] void qemu_exit(bool success) noexcept;
#endif

} // namespace keel::bare
