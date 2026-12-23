#pragma once

#include "keel/core.h"
#include "keel/error.h"

namespace keel::bare {

inline constexpr u32 kMaxIrqVectors = 256u;

using IrqHandlerFn = void (*)(u32 irq_num, void* ctx) noexcept;

// Portable IRQ dispatch table API (shared across Host and bare-metal targets).
[[nodiscard]] Error irq_register(u32 irq_num, IrqHandlerFn handler, void* ctx = nullptr) noexcept;
[[nodiscard]] Error irq_unregister(u32 irq_num) noexcept;
bool irq_dispatch(u32 irq_num) noexcept;

#if defined(KEEL_FREESTANDING)
// Bare-metal interrupt controller and periodic timer hooks implemented per architecture.
[[nodiscard]] Error irq_init_controller() noexcept;
[[nodiscard]] Error irq_enable_line(u32 irq_num, u8 priority = 0x80u) noexcept;
[[nodiscard]] Error irq_disable_line(u32 irq_num) noexcept;
[[nodiscard]] Error irq_configure_spi(u32 irq_num, bool edge_triggered, u32 target_cpu_id) noexcept;

[[nodiscard]] Error timer_init_periodic(u32 hz) noexcept;
[[nodiscard]] u64 timer_tick_count() noexcept;
[[nodiscard]] u32 timer_freq_hz() noexcept;
[[nodiscard]] u64 monotonic_ns() noexcept;
void sleep_us(u64 microseconds) noexcept;
#endif

} // namespace keel::bare
