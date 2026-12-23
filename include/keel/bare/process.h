#pragma once

#include "keel/array.h"
#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/optional.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/string.h"

namespace keel::bare {

struct UserProcessSpawnOptions {
    StringRef cwd{};
    ByteRef stdin_data{};
    bool capture_stdout = true;
    bool capture_stderr = true;
    bool merge_stderr = false;
    usize max_output_bytes = 64u * 1024u * 1024u;
};

struct UserProcessOutput {
    i32 exit_code = -1;
    String stdout_text{};
    String stderr_text{};
};

#if defined(KEEL_FREESTANDING)
void process_subsystem_init(PageBitmapAllocator& pages) noexcept;

// Spawns an isolated EL0/Ring3 user process from an ELF64 PIE binary in memory or VFS path.
[[nodiscard]] Result<void*> process_spawn_elf(ByteRef elf_bytes,
                                              ArrayRef<StringRef> argv,
                                              const UserProcessSpawnOptions& opts = {}) noexcept;
[[nodiscard]] Result<void*> process_spawn_file(StringRef path,
                                               ArrayRef<StringRef> argv,
                                               const UserProcessSpawnOptions& opts = {}) noexcept;

[[nodiscard]] u64 process_handle_pid(const void* proc_handle) noexcept;
[[nodiscard]] Result<Optional<i32>> process_try_wait(void* proc_handle) noexcept;
[[nodiscard]] Result<i32> process_wait_for_ms(void* proc_handle, u64 timeout_ms) noexcept;
[[nodiscard]] Error process_kill_handle(void* proc_handle) noexcept;
[[nodiscard]] Result<UserProcessOutput> process_collect_output(void* proc_handle, Allocator* alloc = nullptr);
void process_close_handle(void* proc_handle) noexcept;
[[nodiscard]] usize process_active_count() noexcept;
#endif

} // namespace keel::bare
