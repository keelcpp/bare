#include "keel/bare/block_cache.h"
#include "keel/algo.h"
#include "keel/memory.h"
#include "keel/small_array.h"

namespace keel::bare {

namespace {

[[nodiscard]] constexpr usize hash_lba(u64 x) noexcept {
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return as<usize>(x);
}

} // namespace

BlockCache::~BlockCache() noexcept {
    shutdown();
}

Error BlockCache::init(BlockDevice& backend, usize max_cached_blocks, Allocator* alloc) noexcept {
    LockGuard<Mutex> lk(m_mu);
    const u32 bs = backend.block_size();
    if (bs == 0u || max_cached_blocks == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (max_cached_blocks > Limits<usize>::kMax / as<usize>(bs)) {
        return Error{ErrorCode::Overflow, 0};
    }

    if (max_cached_blocks > Limits<usize>::kMax / 2u) {
        return Error{ErrorCode::Overflow, 0};
    }
    usize bucket_cap = 8u;
    while (bucket_cap < max_cached_blocks * 2u) {
        if (bucket_cap > Limits<usize>::kMax / 2u) {
            return Error{ErrorCode::Overflow, 0};
        }
        bucket_cap *= 2u;
    }

    Allocator* a = alloc ? alloc : default_allocator();
    m_slab = Array<u8>(a);
    m_slots = Array<Slot>(a);
    m_buckets = Array<LookupBucket>(a);
    m_dirty_scratch = Array<DirtyRef>(a);
    m_coalesce_buf = Array<u8>(a);

    m_slab.resize(max_cached_blocks * as<usize>(bs), u8{0});
    m_slots.resize(max_cached_blocks, Slot{});
    m_buckets.resize(bucket_cap, LookupBucket{});
    m_dirty_scratch.reserve(max_cached_blocks);
    m_coalesce_buf.resize(kMaxCoalesce * as<usize>(bs), u8{0});

    m_backend = &backend;
    m_block_size = bs;
    m_block_count = backend.block_count();
    m_capacity = max_cached_blocks;
    m_head = kNil;
    m_tail = kNil;
    m_used = 0u;
    m_stats = BlockCacheStats{};
    return Error::ok();
}

void BlockCache::detach_locked(u32 idx) noexcept {
    Slot& s = m_slots[idx];
    if (s.prev != kNil) {
        m_slots[s.prev].next = s.next;
    } else {
        m_head = s.next;
    }
    if (s.next != kNil) {
        m_slots[s.next].prev = s.prev;
    } else {
        m_tail = s.prev;
    }
    s.prev = kNil;
    s.next = kNil;
}

void BlockCache::attach_head_locked(u32 idx) noexcept {
    Slot& s = m_slots[idx];
    s.prev = kNil;
    s.next = m_head;
    if (m_head != kNil) {
        m_slots[m_head].prev = idx;
    } else {
        m_tail = idx;
    }
    m_head = idx;
}

void BlockCache::touch_locked(u32 idx) noexcept {
    if (m_head == idx) return;
    detach_locked(idx);
    attach_head_locked(idx);
}

u8* BlockCache::slot_data_locked(u32 idx) noexcept {
    return m_slab.data() + as<usize>(idx) * as<usize>(m_block_size);
}

u32 BlockCache::lookup_find_locked(u64 lba) const noexcept {
    if (m_buckets.empty()) return kNil;
    const usize mask = m_buckets.size() - 1u;
    usize idx = hash_lba(lba) & mask;
    for (;;) {
        const LookupBucket& b = m_buckets[idx];
        if (b.slot == kNil) return kNil;
        if (b.lba == lba) return b.slot;
        idx = (idx + 1u) & mask;
    }
}

void BlockCache::lookup_insert_locked(u64 lba, u32 slot_idx) noexcept {
    const usize mask = m_buckets.size() - 1u;
    usize idx = hash_lba(lba) & mask;
    for (;;) {
        LookupBucket& b = m_buckets[idx];
        if (b.slot == kNil || b.lba == lba) {
            b.lba = lba;
            b.slot = slot_idx;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

void BlockCache::lookup_remove_locked(u64 lba) noexcept {
    if (m_buckets.empty()) return;
    const usize mask = m_buckets.size() - 1u;
    usize idx = hash_lba(lba) & mask;
    for (;;) {
        if (m_buckets[idx].slot == kNil) return;
        if (m_buckets[idx].lba == lba) break;
        idx = (idx + 1u) & mask;
    }
    usize hole = idx;
    m_buckets[hole] = LookupBucket{};
    usize cur = (hole + 1u) & mask;
    while (m_buckets[cur].slot != kNil) {
        const usize nat = hash_lba(m_buckets[cur].lba) & mask;
        if (((cur - hole) & mask) <= ((cur - nat) & mask)) {
            m_buckets[hole] = m_buckets[cur];
            m_buckets[cur] = LookupBucket{};
            hole = cur;
        }
        cur = (cur + 1u) & mask;
    }
}

Error BlockCache::acquire_slot_locked(u64 lba, bool load_from_backend, u32& out_idx) noexcept {
    const u32 found = lookup_find_locked(lba);
    if (found != kNil) {
        touch_locked(found);
        ++m_stats.hits;
        out_idx = found;
        return Error::ok();
    }

    ++m_stats.misses;
    u32 idx = kNil;
    if (as<usize>(m_used) < m_capacity) {
        idx = m_used++;
    } else {
        idx = m_tail;
        Slot& victim = m_slots[idx];
        if (victim.valid) {
            if (victim.dirty) {
                const Error w_err = m_backend->write_blocks(
                    victim.lba, ByteRef(slot_data_locked(idx), m_block_size));
                if (w_err.is_err()) return w_err;
                victim.dirty = false;
                ++m_stats.writebacks;
            }
            lookup_remove_locked(victim.lba);
            ++m_stats.evictions;
        }
        detach_locked(idx);
    }

    u8* data = slot_data_locked(idx);
    if (load_from_backend) {
        const Error r_err = m_backend->read_blocks(lba, MutByteRef(data, m_block_size));
        if (r_err.is_err()) {
            m_slots[idx].valid = false;
            m_slots[idx].dirty = false;
            attach_head_locked(idx);
            detach_locked(idx);
            // Put invalid slot at tail so future acquisitions reuse it immediately.
            m_slots[idx].prev = m_tail;
            m_slots[idx].next = kNil;
            if (m_tail != kNil) {
                m_slots[m_tail].next = idx;
            } else {
                m_head = idx;
            }
            m_tail = idx;
            return r_err;
        }
    }

    m_slots[idx].lba = lba;
    m_slots[idx].valid = true;
    m_slots[idx].dirty = false;
    attach_head_locked(idx);
    lookup_insert_locked(lba, idx);
    out_idx = idx;
    return Error::ok();
}

Error BlockCache::read_blocks(u64 lba, MutByteRef dst) noexcept {
    if (dst.empty()) return Error::ok();
    LockGuard<Mutex> lk(m_mu);
    if (!m_backend || (dst.size() % m_block_size) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 blocks = as<u64>(dst.size() / m_block_size);
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    for (u64 i = 0u; i < blocks; ++i) {
        u32 idx = kNil;
        const Error err = acquire_slot_locked(lba + i, true, idx);
        if (err.is_err()) return err;
        mem_copy(dst.data() + as<usize>(i) * as<usize>(m_block_size),
                 slot_data_locked(idx), m_block_size);
    }
    return Error::ok();
}

Error BlockCache::write_blocks(u64 lba, ByteRef src) noexcept {
    if (src.empty()) return Error::ok();
    LockGuard<Mutex> lk(m_mu);
    if (!m_backend || (src.size() % m_block_size) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 blocks = as<u64>(src.size() / m_block_size);
    if (lba >= m_block_count || blocks > m_block_count - lba) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    for (u64 i = 0u; i < blocks; ++i) {
        u32 idx = kNil;
        const Error err = acquire_slot_locked(lba + i, false, idx);
        if (err.is_err()) return err;
        mem_copy(slot_data_locked(idx),
                 src.data() + as<usize>(i) * as<usize>(m_block_size), m_block_size);
        m_slots[idx].dirty = true;
    }
    return Error::ok();
}

Error BlockCache::flush_dirty_locked(bool flush_backend) noexcept {
    if (!m_backend) return Error::ok();

    m_dirty_scratch.clear();
    for (u32 i = 0u; i < m_used; ++i) {
        if (m_slots[i].valid && m_slots[i].dirty) {
            m_dirty_scratch.push_back(DirtyRef{m_slots[i].lba, i});
        }
    }

    if (!m_dirty_scratch.empty()) {
        // Sort by LBA to coalesce adjacent dirty blocks into multi-block writes.
        keel::sort(m_dirty_scratch.begin(), m_dirty_scratch.end(),
                   [](const DirtyRef& a_ref, const DirtyRef& b_ref) noexcept {
                       return a_ref.lba < b_ref.lba;
                   });

        u8* coalesce_buf = m_coalesce_buf.data();
        usize i = 0u;
        while (i < m_dirty_scratch.size()) {
            const u64 run_lba = m_dirty_scratch[i].lba;
            usize run_len = 1u;
            if (coalesce_buf) {
                while (i + run_len < m_dirty_scratch.size() && run_len < kMaxCoalesce &&
                       m_dirty_scratch[i + run_len].lba == run_lba + as<u64>(run_len)) {
                    ++run_len;
                }
            }
            if (run_len == 1u || !coalesce_buf) {
                const u32 sidx = m_dirty_scratch[i].slot;
                const Error w_err = m_backend->write_blocks(
                    run_lba, ByteRef(slot_data_locked(sidx), m_block_size));
                if (w_err.is_err()) return w_err;
                m_slots[sidx].dirty = false;
                ++m_stats.writebacks;
                ++i;
            } else {
                for (usize k = 0u; k < run_len; ++k) {
                    mem_copy(coalesce_buf + k * as<usize>(m_block_size),
                             slot_data_locked(m_dirty_scratch[i + k].slot), m_block_size);
                }
                const Error w_err = m_backend->write_blocks(
                    run_lba, ByteRef(coalesce_buf, run_len * as<usize>(m_block_size)));
                if (w_err.is_err()) return w_err;
                for (usize k = 0u; k < run_len; ++k) {
                    m_slots[m_dirty_scratch[i + k].slot].dirty = false;
                }
                m_stats.writebacks += as<u64>(run_len);
                i += run_len;
            }
        }
    }

    return flush_backend ? m_backend->flush() : Error::ok();
}

Error BlockCache::flush() noexcept {
    LockGuard<Mutex> lk(m_mu);
    return flush_dirty_locked(true);
}

void BlockCache::invalidate_all() noexcept {
    LockGuard<Mutex> lk(m_mu);
    for (usize i = 0u; i < m_buckets.size(); ++i) {
        m_buckets[i] = LookupBucket{};
    }
    for (usize i = 0u; i < m_slots.size(); ++i) {
        m_slots[i] = Slot{};
    }
    m_head = kNil;
    m_tail = kNil;
    m_used = 0u;
}

void BlockCache::shutdown() noexcept {
    LockGuard<Mutex> lk(m_mu);
    if (m_backend != nullptr) {
        keel::discard(flush_dirty_locked(true));
        m_backend = nullptr;
    }
    m_block_size = 0u;
    m_block_count = 0u;
    m_capacity = 0u;
    m_head = kNil;
    m_tail = kNil;
    m_used = 0u;
    m_stats = BlockCacheStats{};
    m_slab.clear();
    m_slots.clear();
    m_buckets.clear();
    m_dirty_scratch.clear();
    m_coalesce_buf.clear();
}

BlockCacheStats BlockCache::stats() const noexcept {
    LockGuard<Mutex> lk(m_mu);
    return m_stats;
}

Error block_read_bytes(BlockDevice& dev, u64 byte_offset, MutByteRef dst) noexcept {
    if (dst.empty()) return Error::ok();
    const u32 bs = dev.block_size();
    if (bs == 0u) return Error{ErrorCode::InvalidArgument, 0};

    SmallArray<u8, 512> sec_buf;
    sec_buf.resize(bs, u8{0});
    u8* sec = sec_buf.data();

    usize done = 0u;
    while (done < dst.size()) {
        const u64 cur_off = byte_offset + as<u64>(done);
        const u64 lba = cur_off / as<u64>(bs);
        const usize in_sec = as<usize>(cur_off % as<u64>(bs));
        const usize rem = dst.size() - done;
        const usize avail = as<usize>(bs) - in_sec;
        const usize take = (rem < avail) ? rem : avail;

        if (in_sec == 0u && take == as<usize>(bs)) {
            const usize aligned_blocks = rem / as<usize>(bs);
            const usize chunk = aligned_blocks * as<usize>(bs);
            const Error e = dev.read_blocks(lba, MutByteRef(dst.data() + done, chunk));
            if (e.is_err()) return e;
            done += chunk;
            continue;
        }

        const Error e = dev.read_blocks(lba, MutByteRef(sec, bs));
        if (e.is_err()) return e;
        mem_copy(dst.data() + done, sec + in_sec, take);
        done += take;
    }
    return Error::ok();
}

Error block_write_bytes(BlockDevice& dev, u64 byte_offset, ByteRef src) noexcept {
    if (src.empty()) return Error::ok();
    const u32 bs = dev.block_size();
    if (bs == 0u) return Error{ErrorCode::InvalidArgument, 0};

    SmallArray<u8, 512> sec_buf;
    sec_buf.resize(bs, u8{0});
    u8* sec = sec_buf.data();

    usize done = 0u;
    while (done < src.size()) {
        const u64 cur_off = byte_offset + as<u64>(done);
        const u64 lba = cur_off / as<u64>(bs);
        const usize in_sec = as<usize>(cur_off % as<u64>(bs));
        const usize rem = src.size() - done;
        const usize avail = as<usize>(bs) - in_sec;
        const usize take = (rem < avail) ? rem : avail;

        if (in_sec == 0u && take == as<usize>(bs)) {
            const usize aligned_blocks = rem / as<usize>(bs);
            const usize chunk = aligned_blocks * as<usize>(bs);
            const Error e = dev.write_blocks(lba, ByteRef(src.data() + done, chunk));
            if (e.is_err()) return e;
            done += chunk;
            continue;
        }

        const Error re = dev.read_blocks(lba, MutByteRef(sec, bs));
        if (re.is_err()) return re;
        mem_copy(sec + in_sec, src.data() + done, take);
        const Error we = dev.write_blocks(lba, ByteRef(sec, bs));
        if (we.is_err()) return we;
        done += take;
    }
    return Error::ok();
}

} // namespace keel::bare
