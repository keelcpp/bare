#pragma once

#include "keel/core.h"
#include "keel/error.h"
#include "keel/memory.h"
#include "keel/result.h"

namespace keel::bare {

// Allocated per-thread TLS block backed by hardware TPIDR_EL0 (AArch64) or %gs:0x58 + IA32_FS_BASE (x86_64).
struct TlsBlock {
    void* raw_mem = nullptr;
    usize alloc_bytes = 0u;
    usize alloc_align = 64u;
    void* arch_tcb = nullptr;
};

using TlsDtorArgFn = void (*)(void*) noexcept;
using TlsDtorNoArgFn = void (*)() noexcept;

// Initializes the BSP's early TLS block using static storage before global constructors run.
[[nodiscard]] Error tls_init_early_bsp() noexcept;

// Returns a copy of the BSP TLS block descriptor (raw_mem is nullptr when backed by static storage).
[[nodiscard]] TlsBlock tls_bsp_block() noexcept;

// Allocates and initializes a fresh TLS block from `alloc` (defaults to `system_allocator()`).
[[nodiscard]] Result<TlsBlock> tls_alloc_block(Allocator* alloc = nullptr) noexcept;

// Frees a dynamically allocated TLS block (`raw_mem == nullptr` is a safe no-op).
void tls_free_block(TlsBlock& blk, Allocator* alloc = nullptr) noexcept;

// Installs `blk` as the active TLS block on the calling CPU.
void tls_activate(const TlsBlock& blk) noexcept;

// Registers a thread-exit destructor for the calling thread (inline SBO for <= 8 entries, zero heap allocs).
[[nodiscard]] Error tls_register_dtor(TlsDtorArgFn fn_arg, void* obj, TlsDtorNoArgFn fn_noarg) noexcept;

// Runs dynamic thread_local initializers for the calling thread (eager on x86_64 PE/COFF, no-op elsewhere).
void tls_run_current_thread_inits() noexcept;

// Runs all registered thread-exit destructors for the calling thread in LIFO order.
void tls_run_current_thread_dtors() noexcept;

} // namespace keel::bare
