#pragma once

#include "keel/array.h"
#include "keel/bare/block_device.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/sync.h"

namespace keel::bare {

struct BlockCacheStats {
    u64 hits = 0u;
    u64 misses = 0u;
    u64 evictions = 0u;
    u64 writebacks = 0u;
};

// Thread-safe LRU write-back block cache backed by a single contiguous slab and LBA-sorted flush coalescing.
class BlockCache final : public BlockDevice {
public:
    BlockCache() noexcept = default;
    ~BlockCache() noexcept override;

    BlockCache(const BlockCache&) = delete;
    BlockCache& operator=(const BlockCache&) = delete;
    BlockCache(BlockCache&&) = delete;
    BlockCache& operator=(BlockCache&&) = delete;

    [[nodiscard]] Error init(BlockDevice& backend,
                             usize max_cached_blocks = 256u,
                             Allocator* alloc = nullptr) noexcept;

    [[nodiscard]] u32 block_size() const noexcept override { return m_block_size; }
    [[nodiscard]] u64 block_count() const noexcept override { return m_block_count; }

    [[nodiscard]] Error read_blocks(u64 lba, MutByteRef dst) noexcept override;
    [[nodiscard]] Error write_blocks(u64 lba, ByteRef src) noexcept override;
    [[nodiscard]] Error flush() noexcept override;

    void invalidate_all() noexcept;
    void shutdown() noexcept;
    [[nodiscard]] BlockCacheStats stats() const noexcept;

private:
    static constexpr u32 kNil = 0xFFFFFFFFu;
    static constexpr usize kMaxCoalesce = 32u;

    struct Slot {
        u64 lba = 0u;
        u32 prev = kNil;
        u32 next = kNil;
        bool valid = false;
        bool dirty = false;
    };

    struct DirtyRef {
        u64 lba = 0u;
        u32 slot = 0u;
    };

    struct LookupBucket {
        u64 lba = 0u;
        u32 slot = kNil;
    };

    [[nodiscard]] u32 lookup_find_locked(u64 lba) const noexcept;
    void lookup_insert_locked(u64 lba, u32 slot_idx) noexcept;
    void lookup_remove_locked(u64 lba) noexcept;

    void detach_locked(u32 idx) noexcept;
    void attach_head_locked(u32 idx) noexcept;
    void touch_locked(u32 idx) noexcept;
    [[nodiscard]] u8* slot_data_locked(u32 idx) noexcept;
    [[nodiscard]] Error acquire_slot_locked(u64 lba, bool load_from_backend, u32& out_idx) noexcept;
    [[nodiscard]] Error flush_dirty_locked(bool flush_backend) noexcept;

    mutable Mutex m_mu{};
    BlockDevice* m_backend = nullptr;
    u32 m_block_size = 0u;
    u64 m_block_count = 0u;
    usize m_capacity = 0u;

    Array<u8> m_slab{};
    Array<Slot> m_slots{};
    Array<LookupBucket> m_buckets{};
    Array<DirtyRef> m_dirty_scratch{};
    Array<u8> m_coalesce_buf{};
    u32 m_head = kNil;
    u32 m_tail = kNil;
    u32 m_used = 0u;
    BlockCacheStats m_stats{};
};

// Byte-level unaligned read/write helpers over any BlockDevice (using scratch RMW buffers).
[[nodiscard]] Error block_read_bytes(BlockDevice& dev, u64 byte_offset, MutByteRef dst) noexcept;
[[nodiscard]] Error block_write_bytes(BlockDevice& dev, u64 byte_offset, ByteRef src) noexcept;

} // namespace keel::bare
