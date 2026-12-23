#pragma once

#include "keel/core.h"
#include "keel/error.h"

namespace keel::bare {

enum class SyscallId : u32 {
    Exit                = 0u,
    GetPid              = 1u,
    MonotonicNs         = 2u,
    SleepNs             = 3u,
    HandleClose         = 4u,
    IoRead              = 5u,
    IoWrite             = 6u,
    FsOpen              = 7u,
    FsRemove            = 8u,
    VmAlloc             = 9u,
    VmFree              = 10u,
    ShmCreateOrOpen     = 11u,
    ShmMap              = 12u,
    ShmUnmap            = 13u,
    ChannelCreateOrOpen = 14u,
    ChannelSend         = 15u,
    ChannelRecv         = 16u,
    TcpConnect          = 17u,
    ProcSpawn           = 18u,
    ProcWait            = 19u,
    RandomBytes         = 20u,
};

inline constexpr u32 kSysOpenRead   = 1u << 0;
inline constexpr u32 kSysOpenWrite  = 1u << 1;
inline constexpr u32 kSysOpenCreate = 1u << 2;
inline constexpr u32 kSysOpenTrunc  = 1u << 3;
inline constexpr u32 kSysOpenAppend = 1u << 4;

inline constexpr u32 kSysProtRead   = 1u << 0;
inline constexpr u32 kSysProtWrite  = 1u << 1;
inline constexpr u32 kSysProtExec   = 1u << 2;

inline constexpr i32 kUserFaultExitCode  = -11;
inline constexpr i32 kUserKilledExitCode = -9;

inline constexpr u64 kSysHandleStdin  = 0u;
inline constexpr u64 kSysHandleStdout = 1u;
inline constexpr u64 kSysHandleStderr = 2u;

// Negative syscall error codes (encoded as -as<i64>(to_underlying(ErrorCode))).
[[nodiscard]] constexpr i64 sys_err_code(ErrorCode code) noexcept {
    const i64 raw = as<i64>(to_underlying(code));
    return (raw == 0) ? -1 : -raw;
}

#if defined(KEEL_FREESTANDING)
// Kernel-side syscall dispatcher and trap termination hooks (implemented in src/kernel/process.cpp).
[[nodiscard]] i64 kernel_dispatch_syscall(u64 num,
                                          u64 a0,
                                          u64 a1,
                                          u64 a2,
                                          u64 a3,
                                          u64 a4,
                                          u64 a5) noexcept;
void user_process_check_pending_kill_on_return() noexcept;
[[noreturn]] void user_process_terminate_from_trap(i32 exit_code, u64 fault_pc, u64 fault_addr) noexcept;

// Arch-side EL0/Ring3 entry and fault-safe user memory copy routines.
extern "C" [[noreturn]] void arch_enter_usermode(u64 entry_pc, u64 user_sp, u64 argc, u64 argv_va) noexcept;
[[nodiscard]] Error copy_from_user(void* kernel_dst, u64 user_src_va, usize len) noexcept;
[[nodiscard]] Error copy_to_user(u64 user_dst_va, const void* kernel_src, usize len) noexcept;
#endif

} // namespace keel::bare
