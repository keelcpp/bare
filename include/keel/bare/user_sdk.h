#pragma once

#include "keel/bare/syscall_abi.h"
#include "keel/core.h"

namespace keel::user {

using bare::SyscallId;

// Raw architecture syscall trampoline implemented in src/user/user_rt.cpp.
[[nodiscard]] i64 sys_call(SyscallId id,
                           u64 a0 = 0u,
                           u64 a1 = 0u,
                           u64 a2 = 0u,
                           u64 a3 = 0u,
                           u64 a4 = 0u,
                           u64 a5 = 0u) noexcept;

[[noreturn]] inline void sys_exit(i32 code) noexcept {
    keel::discard(sys_call(SyscallId::Exit, as<u64>(as<i64>(code))));
    for (;;) {}
}

[[nodiscard]] inline u64 sys_getpid() noexcept {
    return as<u64>(sys_call(SyscallId::GetPid));
}

[[nodiscard]] inline u64 sys_monotonic_ns() noexcept {
    return as<u64>(sys_call(SyscallId::MonotonicNs));
}

[[nodiscard]] inline i64 sys_sleep_ns(u64 ns) noexcept {
    return sys_call(SyscallId::SleepNs, ns);
}

[[nodiscard]] inline i64 sys_close(u64 handle) noexcept {
    return sys_call(SyscallId::HandleClose, handle);
}

[[nodiscard]] inline i64 sys_read(u64 handle, void* buf, usize len) noexcept {
    return sys_call(SyscallId::IoRead, handle, as<u64>(reinterpret_cast<usize>(buf)), as<u64>(len));
}

[[nodiscard]] inline i64 sys_write(u64 handle, const void* buf, usize len) noexcept {
    return sys_call(SyscallId::IoWrite, handle, as<u64>(reinterpret_cast<usize>(buf)), as<u64>(len));
}

[[nodiscard]] inline i64 sys_fs_open(const char* path, usize path_len, u32 flags) noexcept {
    return sys_call(SyscallId::FsOpen, as<u64>(reinterpret_cast<usize>(path)), as<u64>(path_len), as<u64>(flags));
}

[[nodiscard]] inline i64 sys_fs_remove(const char* path, usize path_len) noexcept {
    return sys_call(SyscallId::FsRemove, as<u64>(reinterpret_cast<usize>(path)), as<u64>(path_len));
}

[[nodiscard]] inline i64 sys_vm_alloc(usize pages, u32 prot) noexcept {
    return sys_call(SyscallId::VmAlloc, as<u64>(pages), as<u64>(prot));
}

[[nodiscard]] inline i64 sys_vm_free(void* addr, usize pages) noexcept {
    return sys_call(SyscallId::VmFree, as<u64>(reinterpret_cast<usize>(addr)), as<u64>(pages));
}

[[nodiscard]] inline i64 sys_shm_create_or_open(const char* name,
                                                usize name_len,
                                                usize size_bytes,
                                                bool create_if_missing) noexcept {
    return sys_call(SyscallId::ShmCreateOrOpen,
                    as<u64>(reinterpret_cast<usize>(name)),
                    as<u64>(name_len),
                    as<u64>(size_bytes),
                    create_if_missing ? u64{1} : u64{0});
}

[[nodiscard]] inline i64 sys_shm_map(u64 shm_handle, bool writable) noexcept {
    return sys_call(SyscallId::ShmMap, shm_handle, writable ? u64{1} : u64{0});
}

[[nodiscard]] inline i64 sys_shm_unmap(void* addr) noexcept {
    return sys_call(SyscallId::ShmUnmap, as<u64>(reinterpret_cast<usize>(addr)));
}

[[nodiscard]] inline i64 sys_chan_create_or_open(const char* name,
                                                 usize name_len,
                                                 bool create_if_missing) noexcept {
    return sys_call(SyscallId::ChannelCreateOrOpen,
                    as<u64>(reinterpret_cast<usize>(name)),
                    as<u64>(name_len),
                    create_if_missing ? u64{1} : u64{0});
}

[[nodiscard]] inline i64 sys_chan_send(u64 ch_handle, const void* buf, usize len, u64 timeout_ns = 0u) noexcept {
    return sys_call(SyscallId::ChannelSend,
                    ch_handle,
                    as<u64>(reinterpret_cast<usize>(buf)),
                    as<u64>(len),
                    timeout_ns);
}

[[nodiscard]] inline i64 sys_chan_recv(u64 ch_handle, void* buf, usize cap, u64 timeout_ns = 0u) noexcept {
    return sys_call(SyscallId::ChannelRecv,
                    ch_handle,
                    as<u64>(reinterpret_cast<usize>(buf)),
                    as<u64>(cap),
                    timeout_ns);
}

[[nodiscard]] inline i64 sys_random_bytes(void* buf, usize len) noexcept {
    return sys_call(SyscallId::RandomBytes, as<u64>(reinterpret_cast<usize>(buf)), as<u64>(len));
}

} // namespace keel::user

// Entry point implemented by every .kapp user-space program.
extern "C" keel::i32 kapp_main(keel::u64 argc, const char* const* argv) noexcept;
