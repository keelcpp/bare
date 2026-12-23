#pragma once

#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/string.h"

namespace keel::bare {

struct ShmObject;
struct IpcChannel;

inline constexpr usize kMaxIpcMessageBytes = 64u * 1024u;
inline constexpr usize kMaxIpcQueueDepth = 16u;

// Portable initialization (passes PageBitmapAllocator on freestanding; optional on Host).
void ipc_kernel_init(PageBitmapAllocator* pages = nullptr) noexcept;

// Refcounted shared-memory object (backed by 4 KiB physical pages on bare metal, heap on Host).
[[nodiscard]] Result<ShmObject*> shm_create_or_open(StringRef name,
                                                    usize size_bytes,
                                                    bool create_if_missing) noexcept;
void shm_retain(ShmObject* obj) noexcept;
void shm_release(ShmObject* obj) noexcept;
[[nodiscard]] usize shm_size_bytes(const ShmObject* obj) noexcept;
[[nodiscard]] usize shm_page_count(const ShmObject* obj) noexcept;
[[nodiscard]] u64 shm_page_phys(const ShmObject* obj, usize page_index) noexcept;
[[nodiscard]] Error shm_kernel_read(const ShmObject* obj, usize offset, MutByteRef dst) noexcept;
[[nodiscard]] Error shm_kernel_write(ShmObject* obj, usize offset, ByteRef src) noexcept;
[[nodiscard]] usize shm_active_count() noexcept;

// Refcounted bidirectional framed message channel (endpoint 0 = server/creator, endpoint 1 = client/peer).
[[nodiscard]] Result<IpcChannel*> ipc_channel_create_or_open(StringRef name,
                                                             bool create_if_missing,
                                                             u8& out_endpoint) noexcept;
void ipc_channel_retain(IpcChannel* ch) noexcept;
void ipc_channel_release(IpcChannel* ch) noexcept;
void ipc_channel_close_endpoint(IpcChannel* ch, u8 endpoint) noexcept;
[[nodiscard]] Error ipc_channel_send(IpcChannel* ch, u8 endpoint, ByteRef msg, u64 timeout_ns = 0u) noexcept;
[[nodiscard]] Result<usize> ipc_channel_recv(IpcChannel* ch,
                                             u8 endpoint,
                                             MutByteRef dst,
                                             u64 timeout_ns = 0u) noexcept;
[[nodiscard]] usize ipc_channel_active_count() noexcept;

} // namespace keel::bare
