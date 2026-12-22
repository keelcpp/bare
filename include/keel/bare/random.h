#pragma once

#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"

namespace keel::bare {

// Fills `out` with hardware entropy bytes:
// - Host: delegates to keel::os_random_bytes
// - x86_64: RDSEED / RDRAND
// - AArch64: RNDR (ARMv8.5-RNG) or VirtIO-RNG MMIO fallback discovered via DTB
[[nodiscard]] Error hw_random_bytes(MutByteRef out) noexcept;

} // namespace keel::bare
