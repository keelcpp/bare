#include "keel/bare/ipc_kernel.h"
#include "keel/atomic.h"
#include "keel/bare/arch.h"
#include "keel/bare/mmu.h"
#include "keel/bare/sched.h"
#include "keel/bare/spinlock.h"
#include "keel/memory.h"
#include "keel/time.h"

namespace keel::bare {

struct ShmObject {
    FixedString<48> name{};
    bool registered = false;
    Atomic<u32> refs{1u};
    usize size_bytes = 0u;
    usize page_count = 0u;
#if defined(KEEL_FREESTANDING)
    u64* phys_pages = nullptr;
#else
    u8* host_buf = nullptr;
#endif
};

struct IpcPacket {
    u8* data = nullptr;
    usize len = 0u;
};

struct IpcQueue {
    IpcPacket ring[kMaxIpcQueueDepth]{};
    usize head = 0u;
    usize tail = 0u;
    usize count = 0u;
    WaitQueue not_empty{};
    WaitQueue not_full{};
};

struct IpcChannel {
    FixedString<48> name{};
    bool registered = false;
    Atomic<u32> refs{1u};
    Atomic<u32> wake_seq{0u};
    IrqSpinLock lock{};
    IpcQueue queues[2]{}; // queues[0]: 0 -> 1, queues[1]: 1 -> 0
    bool closed = false;
    bool ep_open[2]{false, false};
    bool ever_had_peer = false;
};

namespace {

constexpr usize kMaxNamedShm = 32u;
constexpr usize kMaxNamedChannels = 32u;

constinit IrqSpinLock g_shm_reg_lock{};
constinit ShmObject* g_named_shm[kMaxNamedShm]{};
constinit Atomic<usize> g_active_shm{0u};
constinit PageBitmapAllocator* g_ipc_pages = nullptr;

constinit IrqSpinLock g_chan_reg_lock{};
constinit IpcChannel* g_named_channels[kMaxNamedChannels]{};
constinit Atomic<usize> g_active_channels{0u};

void free_packet_queue(IpcQueue& q) noexcept {
    Allocator* sys = system_allocator();
    for (usize i = 0u; i < q.count; ++i) {
        const usize idx = (q.head + i) % kMaxIpcQueueDepth;
        if (q.ring[idx].data && q.ring[idx].len > 0u) {
            sys->free_bytes(q.ring[idx].data, q.ring[idx].len, 8u);
        }
        q.ring[idx] = IpcPacket{};
    }
    q.head = 0u;
    q.tail = 0u;
    q.count = 0u;
}

void free_shm_object(ShmObject* obj) noexcept {
    Allocator* sys = system_allocator();
#if defined(KEEL_FREESTANDING)
    if (obj->phys_pages) {
        if (g_ipc_pages) {
            for (usize i = 0u; i < obj->page_count; ++i) {
                if (obj->phys_pages[i] != 0u) {
                    keel::discard(g_ipc_pages->free_pages(obj->phys_pages[i], 1u));
                }
            }
        }
        sys->free_bytes(obj->phys_pages, obj->page_count * sizeof(u64), alignof(u64));
        obj->phys_pages = nullptr;
    }
#else
    if (obj->host_buf) {
        sys->free_bytes(obj->host_buf, obj->page_count * kPageSize, kPageSize);
        obj->host_buf = nullptr;
    }
#endif
    obj->~ShmObject();
    sys->free_bytes(obj, sizeof(ShmObject), alignof(ShmObject));
}

void wake_all_channel_queues(IpcChannel& ch) noexcept {
    ch.queues[0].not_empty.wake_all();
    ch.queues[0].not_full.wake_all();
    ch.queues[1].not_empty.wake_all();
    ch.queues[1].not_full.wake_all();
}

} // namespace

void ipc_kernel_init(PageBitmapAllocator* pages) noexcept {
    g_ipc_pages = pages;
}

Result<ShmObject*> shm_create_or_open(StringRef name, usize size_bytes, bool create_if_missing) noexcept {
    const bool is_named = !name.empty();
    if (is_named) {
        IrqSpinLockGuard guard(g_shm_reg_lock);
        for (usize i = 0u; i < kMaxNamedShm; ++i) {
            if (g_named_shm[i] && g_named_shm[i]->name.as_ref() == name) {
                if (size_bytes > g_named_shm[i]->size_bytes) {
                    return Error{ErrorCode::InvalidArgument, 0};
                }
                shm_retain(g_named_shm[i]);
                return g_named_shm[i];
            }
        }
        if (!create_if_missing) {
            return Error{ErrorCode::NotFound, 0};
        }
    }

    if (size_bytes == 0u || size_bytes > 16u * 1024u * 1024u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize pages_needed = align_up_page(size_bytes) / kPageSize;

    Allocator* sys = system_allocator();
    void* obj_mem = sys->try_alloc_bytes(sizeof(ShmObject), alignof(ShmObject));
    if (!obj_mem) return Error{ErrorCode::OutOfRange, 0};
    auto* obj = ::new (obj_mem) ShmObject{};
    obj->name.assign(name);
    obj->size_bytes = size_bytes;
    obj->page_count = pages_needed;

#if defined(KEEL_FREESTANDING)
    if (!g_ipc_pages) {
        obj->~ShmObject();
        sys->free_bytes(obj, sizeof(ShmObject), alignof(ShmObject));
        return Error{ErrorCode::NotSupported, 0};
    }
    void* arr_mem = sys->try_alloc_bytes(pages_needed * sizeof(u64), alignof(u64));
    if (!arr_mem) {
        obj->~ShmObject();
        sys->free_bytes(obj, sizeof(ShmObject), alignof(ShmObject));
        return Error{ErrorCode::OutOfRange, 0};
    }
    obj->phys_pages = static_cast<u64*>(arr_mem);
    mem_zero(obj->phys_pages, pages_needed * sizeof(u64));
    for (usize i = 0u; i < pages_needed; ++i) {
        const u64 pa = g_ipc_pages->alloc_page();
        if (pa == 0u) {
            for (usize j = 0u; j < i; ++j) {
                keel::discard(g_ipc_pages->free_pages(obj->phys_pages[j], 1u));
            }
            sys->free_bytes(obj->phys_pages, pages_needed * sizeof(u64), alignof(u64));
            obj->~ShmObject();
            sys->free_bytes(obj, sizeof(ShmObject), alignof(ShmObject));
            return Error{ErrorCode::OutOfRange, 0};
        }
        mem_zero(phys_to_virt(pa), kPageSize);
        obj->phys_pages[i] = pa;
    }
#else
    void* buf_mem = sys->try_alloc_bytes(pages_needed * kPageSize, kPageSize);
    if (!buf_mem) {
        obj->~ShmObject();
        sys->free_bytes(obj, sizeof(ShmObject), alignof(ShmObject));
        return Error{ErrorCode::OutOfRange, 0};
    }
    mem_zero(buf_mem, pages_needed * kPageSize);
    obj->host_buf = static_cast<u8*>(buf_mem);
#endif

    if (is_named) {
        IrqSpinLockGuard guard(g_shm_reg_lock);
        for (usize i = 0u; i < kMaxNamedShm; ++i) {
            if (g_named_shm[i] && g_named_shm[i]->name.as_ref() == name) {
                // Race lost: destroy our newly allocated copy and validate existing size.
                ShmObject* existing = g_named_shm[i];
                if (size_bytes > existing->size_bytes) {
                    free_shm_object(obj);
                    return Error{ErrorCode::InvalidArgument, 0};
                }
                shm_retain(existing);
                free_shm_object(obj);
                return existing;
            }
        }
        for (usize i = 0u; i < kMaxNamedShm; ++i) {
            if (!g_named_shm[i]) {
                g_named_shm[i] = obj;
                obj->registered = true;
                break;
            }
        }
        if (!obj->registered) {
            free_shm_object(obj);
            return Error{ErrorCode::Overflow, 0};
        }
    }

    g_active_shm.fetch_add(1u, MemoryOrder::Release);
    return obj;
}

void shm_retain(ShmObject* obj) noexcept {
    if (!obj) return;
    obj->refs.fetch_add(1u, MemoryOrder::Relaxed);
}

void shm_release(ShmObject* obj) noexcept {
    if (!obj) return;
    bool destroy = false;
    {
        IrqSpinLockGuard guard(g_shm_reg_lock);
        const u32 prev = obj->refs.fetch_sub(1u, MemoryOrder::AcqRel);
        if (prev == 1u) {
            if (obj->registered) {
                for (usize i = 0u; i < kMaxNamedShm; ++i) {
                    if (g_named_shm[i] == obj) {
                        g_named_shm[i] = nullptr;
                        break;
                    }
                }
                obj->registered = false;
            }
            destroy = true;
        }
    }
    if (!destroy) return;

    free_shm_object(obj);
    g_active_shm.fetch_sub(1u, MemoryOrder::Release);
}

usize shm_size_bytes(const ShmObject* obj) noexcept {
    return obj ? obj->size_bytes : 0u;
}

usize shm_page_count(const ShmObject* obj) noexcept {
    return obj ? obj->page_count : 0u;
}

u64 shm_page_phys(const ShmObject* obj, usize page_index) noexcept {
#if defined(KEEL_FREESTANDING)
    if (!obj || !obj->phys_pages || page_index >= obj->page_count) return 0u;
    return obj->phys_pages[page_index];
#else
    keel::discard(obj);
    keel::discard(page_index);
    return 0u;
#endif
}

Error shm_kernel_read(const ShmObject* obj, usize offset, MutByteRef dst) noexcept {
    if (!obj || offset > obj->size_bytes || dst.size() > obj->size_bytes - offset) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (dst.empty()) return Error::ok();
#if defined(KEEL_FREESTANDING)
    usize done = 0u;
    while (done < dst.size()) {
        const usize abs_off = offset + done;
        const usize pg_idx = abs_off / kPageSize;
        const usize pg_off = abs_off & kPageMask;
        const usize take = keel::min<usize>(dst.size() - done, kPageSize - pg_off);
        const auto* src = static_cast<const u8*>(phys_to_virt(obj->phys_pages[pg_idx])) + pg_off;
        mem_copy(dst.data() + done, src, take);
        done += take;
    }
#else
    mem_copy(dst.data(), obj->host_buf + offset, dst.size());
#endif
    return Error::ok();
}

Error shm_kernel_write(ShmObject* obj, usize offset, ByteRef src) noexcept {
    if (!obj || offset > obj->size_bytes || src.size() > obj->size_bytes - offset) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (src.empty()) return Error::ok();
#if defined(KEEL_FREESTANDING)
    usize done = 0u;
    while (done < src.size()) {
        const usize abs_off = offset + done;
        const usize pg_idx = abs_off / kPageSize;
        const usize pg_off = abs_off & kPageMask;
        const usize take = keel::min<usize>(src.size() - done, kPageSize - pg_off);
        auto* dst = static_cast<u8*>(phys_to_virt(obj->phys_pages[pg_idx])) + pg_off;
        mem_copy(dst, src.data() + done, take);
        done += take;
    }
#else
    mem_copy(obj->host_buf + offset, src.data(), src.size());
#endif
    return Error::ok();
}

usize shm_active_count() noexcept {
    return g_active_shm.load(MemoryOrder::Acquire);
}

Result<IpcChannel*> ipc_channel_create_or_open(StringRef name,
                                               bool create_if_missing,
                                               u8& out_endpoint) noexcept {
    const bool is_named = !name.empty();
    auto try_attach_peer = [&](IpcChannel* existing) noexcept -> Result<IpcChannel*> {
        IrqSpinLockGuard lk(existing->lock);
        if (existing->closed || existing->ep_open[1]) {
            return Error{ErrorCode::AlreadyExists, 0};
        }
        existing->ep_open[1] = true;
        existing->ever_had_peer = true;
        ipc_channel_retain(existing);
        out_endpoint = 1u;
        return existing;
    };

    if (is_named) {
        IrqSpinLockGuard guard(g_chan_reg_lock);
        for (usize i = 0u; i < kMaxNamedChannels; ++i) {
            if (g_named_channels[i] && g_named_channels[i]->name.as_ref() == name) {
                return try_attach_peer(g_named_channels[i]);
            }
        }
        if (!create_if_missing) {
            return Error{ErrorCode::NotFound, 0};
        }
    }

    Allocator* sys = system_allocator();
    void* mem = sys->try_alloc_bytes(sizeof(IpcChannel), alignof(IpcChannel));
    if (!mem) return Error{ErrorCode::OutOfRange, 0};
    auto* ch = ::new (mem) IpcChannel{};
    ch->name.assign(name);
    ch->ep_open[0] = true;

    if (is_named) {
        IrqSpinLockGuard guard(g_chan_reg_lock);
        for (usize i = 0u; i < kMaxNamedChannels; ++i) {
            if (g_named_channels[i] && g_named_channels[i]->name.as_ref() == name) {
                IpcChannel* existing = g_named_channels[i];
                ch->~IpcChannel();
                sys->free_bytes(ch, sizeof(IpcChannel), alignof(IpcChannel));
                return try_attach_peer(existing);
            }
        }
        for (usize i = 0u; i < kMaxNamedChannels; ++i) {
            if (!g_named_channels[i]) {
                g_named_channels[i] = ch;
                ch->registered = true;
                break;
            }
        }
        if (!ch->registered) {
            ch->~IpcChannel();
            sys->free_bytes(ch, sizeof(IpcChannel), alignof(IpcChannel));
            return Error{ErrorCode::Overflow, 0};
        }
    }

    out_endpoint = 0u; // Creator owns endpoint 0
    g_active_channels.fetch_add(1u, MemoryOrder::Release);
    return ch;
}

void ipc_channel_retain(IpcChannel* ch) noexcept {
    if (!ch) return;
    ch->refs.fetch_add(1u, MemoryOrder::Relaxed);
}

void ipc_channel_release(IpcChannel* ch) noexcept {
    if (!ch) return;
    bool destroy = false;
    {
        IrqSpinLockGuard guard(g_chan_reg_lock);
        const u32 prev = ch->refs.fetch_sub(1u, MemoryOrder::AcqRel);
        if (prev == 1u) {
            if (ch->registered) {
                for (usize i = 0u; i < kMaxNamedChannels; ++i) {
                    if (g_named_channels[i] == ch) {
                        g_named_channels[i] = nullptr;
                        break;
                    }
                }
                ch->registered = false;
            }
            destroy = true;
        }
    }
    if (!destroy) return;

    {
        IrqSpinLockGuard lk(ch->lock);
        ch->closed = true;
        ch->wake_seq.fetch_add(1u, MemoryOrder::AcqRel);
        free_packet_queue(ch->queues[0]);
        free_packet_queue(ch->queues[1]);
    }
    wake_all_channel_queues(*ch);
    Allocator* sys = system_allocator();
    ch->~IpcChannel();
    sys->free_bytes(ch, sizeof(IpcChannel), alignof(IpcChannel));
    g_active_channels.fetch_sub(1u, MemoryOrder::Release);
}

void ipc_channel_close_endpoint(IpcChannel* ch, u8 endpoint) noexcept {
    if (!ch) return;
    {
        IrqSpinLockGuard lk(ch->lock);
        if (endpoint <= 1u) {
            ch->ep_open[endpoint] = false;
        }
        if (endpoint == 0u) {
            ch->closed = true;
        }
        ch->wake_seq.fetch_add(1u, MemoryOrder::AcqRel);
    }
    wake_all_channel_queues(*ch);
    ipc_channel_release(ch);
}

Error ipc_channel_send(IpcChannel* ch, u8 endpoint, ByteRef msg, u64 timeout_ns) noexcept {
    if (!ch || endpoint > 1u || msg.size() > kMaxIpcMessageBytes) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    u8* copy_buf = nullptr;
    if (!msg.empty()) {
        copy_buf = static_cast<u8*>(system_allocator()->try_alloc_bytes(msg.size(), 8u));
        if (!copy_buf) return Error{ErrorCode::OutOfRange, 0};
        mem_copy(copy_buf, msg.data(), msg.size());
    }

    const u8 peer_ep = as<u8>(endpoint ^ 1u);
    const u64 deadline = (timeout_ns > 0u) ? (monotonic_ns() + timeout_ns) : 0u;
    for (;;) {
        const u32 snap_seq = ch->wake_seq.load(MemoryOrder::Acquire);
        bool pushed = false;
        bool peer_gone = false;
        {
            IrqSpinLockGuard lk(ch->lock);
            IpcQueue& q = ch->queues[endpoint];
            if (ch->closed || (peer_ep == 0u && !ch->ep_open[0]) ||
                (peer_ep == 1u && ch->ever_had_peer && !ch->ep_open[1])) {
                peer_gone = true;
            } else if (q.count < kMaxIpcQueueDepth) {
                q.ring[q.tail] = IpcPacket{copy_buf, msg.size()};
                q.tail = (q.tail + 1u) % kMaxIpcQueueDepth;
                ++q.count;
                ch->wake_seq.fetch_add(1u, MemoryOrder::AcqRel);
                pushed = true;
            }
        }
        if (peer_gone) {
            if (copy_buf) system_allocator()->free_bytes(copy_buf, msg.size(), 8u);
            return Error{ErrorCode::EndOfFile, 0};
        }
        if (pushed) {
            ch->queues[endpoint].not_empty.wake_one();
            return Error::ok();
        }
        if (timeout_ns == 0u) {
            if (copy_buf) system_allocator()->free_bytes(copy_buf, msg.size(), 8u);
            return Error{ErrorCode::WouldBlock, 0};
        }
        if (monotonic_ns() >= deadline) {
            if (copy_buf) system_allocator()->free_bytes(copy_buf, msg.size(), 8u);
            return Error{ErrorCode::TimedOut, 0};
        }
        if (sched_is_active()) {
            keel::discard(ch->queues[endpoint].not_full.wait_if_equal(ch->wake_seq, snap_seq, deadline));
        } else {
            cpu_relax();
        }
    }
}

Result<usize> ipc_channel_recv(IpcChannel* ch, u8 endpoint, MutByteRef dst, u64 timeout_ns) noexcept {
    if (!ch || endpoint > 1u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u8 rx_idx = as<u8>(endpoint ^ 1u);
    const u64 deadline = (timeout_ns > 0u) ? (monotonic_ns() + timeout_ns) : 0u;
    for (;;) {
        const u32 snap_seq = ch->wake_seq.load(MemoryOrder::Acquire);
        IpcPacket pkt{};
        bool got = false;
        bool too_small = false;
        bool peer_gone = false;
        usize needed = 0u;
        {
            IrqSpinLockGuard lk(ch->lock);
            IpcQueue& q = ch->queues[rx_idx];
            if (q.count > 0u) {
                needed = q.ring[q.head].len;
                if (needed > dst.size()) {
                    too_small = true;
                } else {
                    pkt = q.ring[q.head];
                    q.ring[q.head] = IpcPacket{};
                    q.head = (q.head + 1u) % kMaxIpcQueueDepth;
                    --q.count;
                    ch->wake_seq.fetch_add(1u, MemoryOrder::AcqRel);
                    got = true;
                }
            } else if (ch->closed || (rx_idx == 0u && !ch->ep_open[0]) ||
                       (rx_idx == 1u && ch->ever_had_peer && !ch->ep_open[1])) {
                peer_gone = true;
            }
        }
        if (too_small) {
            return Error{ErrorCode::Overflow, as<i32>(needed)};
        }
        if (peer_gone) {
            return Error{ErrorCode::EndOfFile, 0};
        }
        if (got) {
            ch->queues[rx_idx].not_full.wake_one();
            if (pkt.len > 0u && pkt.data) {
                mem_copy(dst.data(), pkt.data, pkt.len);
                system_allocator()->free_bytes(pkt.data, pkt.len, 8u);
            }
            return pkt.len;
        }
        if (timeout_ns == 0u) {
            return Error{ErrorCode::WouldBlock, 0};
        }
        if (monotonic_ns() >= deadline) {
            return Error{ErrorCode::TimedOut, 0};
        }
        if (sched_is_active()) {
            keel::discard(ch->queues[rx_idx].not_empty.wait_if_equal(ch->wake_seq, snap_seq, deadline));
        } else {
            cpu_relax();
        }
    }
}

usize ipc_channel_active_count() noexcept {
    return g_active_channels.load(MemoryOrder::Acquire);
}

void free_shm_object(ShmObject* obj) noexcept {
    Allocator* sys = system_allocator();
#if defined(KEEL_FREESTANDING)
    if (obj->phys_pages) {
        if (g_ipc_pages) {
            for (usize i = 0u; i < obj->page_count; ++i) {
                if (obj->phys_pages[i] != 0u) {
                    keel::discard(g_ipc_pages->free_pages(obj->phys_pages[i], 1u));
                }
            }
        }
        sys->free_bytes(obj->phys_pages, obj->page_count * sizeof(u64), alignof(u64));
        obj->phys_pages = nullptr;
    }
#else
    if (obj->host_buf) {
        sys->free_bytes(obj->host_buf, obj->page_count * kPageSize, kPageSize);
        obj->host_buf = nullptr;
    }
#endif
    obj->~ShmObject();
    sys->free_bytes(obj, sizeof(ShmObject), alignof(ShmObject));
}

void wake_all_channel_queues(IpcChannel& ch) noexcept {
    ch.queues[0].not_empty.wake_all();
    ch.queues[0].not_full.wake_all();
    ch.queues[1].not_empty.wake_all();
    ch.queues[1].not_full.wake_all();
}

} // namespace keel::bare
