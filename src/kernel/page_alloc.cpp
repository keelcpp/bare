#include "keel/bare/page_alloc.h"
#include "keel/bare/arch.h"
#include "keel/bits.h"

namespace keel::bare {

namespace {

[[nodiscard]] bool is_pow2(usize value) noexcept {
    return value > 0u && (value & (value - 1u)) == 0u;
}

void* page_alloc_adapter_alloc(void* ctx, usize size, usize align) noexcept {
    auto* self = static_cast<PageBitmapAllocator*>(ctx);
    if (!self || size == 0u) return nullptr;
    const usize pages = (size + (PageBitmapAllocator::kPageSize - 1u)) / PageBitmapAllocator::kPageSize;
    usize align_pages = 1u;
    if (align > PageBitmapAllocator::kPageSize) {
        align_pages = (align + (PageBitmapAllocator::kPageSize - 1u)) / PageBitmapAllocator::kPageSize;
    }
    const u64 addr = self->alloc_pages(pages, align_pages);
    if (addr == 0u) return nullptr;
    return reinterpret_cast<void*>(as<usize>(addr));
}

void page_alloc_adapter_free(void* ctx, void* ptr, usize size, usize /*align*/) noexcept {
    auto* self = static_cast<PageBitmapAllocator*>(ctx);
    if (!self || !ptr || size == 0u) return;
    const usize pages = (size + (PageBitmapAllocator::kPageSize - 1u)) / PageBitmapAllocator::kPageSize;
    keel::discard(self->free_pages(as<u64>(reinterpret_cast<usize>(ptr)), pages));
}

void* page_alloc_adapter_realloc(void* ctx, void* ptr, usize old_size, usize new_size, usize align) noexcept {
    if (!ptr) return page_alloc_adapter_alloc(ctx, new_size, align);
    if (new_size == 0u) {
        page_alloc_adapter_free(ctx, ptr, old_size, align);
        return nullptr;
    }
    const usize old_pages = (old_size + (PageBitmapAllocator::kPageSize - 1u)) / PageBitmapAllocator::kPageSize;
    const usize new_pages = (new_size + (PageBitmapAllocator::kPageSize - 1u)) / PageBitmapAllocator::kPageSize;
    if (new_pages <= old_pages) {
        return ptr;
    }
    void* next = page_alloc_adapter_alloc(ctx, new_size, align);
    if (!next) return nullptr;
    mem_copy(next, ptr, old_size);
    page_alloc_adapter_free(ctx, ptr, old_size, align);
    return next;
}

} // namespace

Error PageBitmapAllocator::init(u64 base_addr, usize total_pages, MutArrayRef<u64> bitmap) noexcept {
    if (total_pages == 0u || (base_addr & as<u64>(kPageSize - 1u)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const usize needed = required_bitmap_words(total_pages);
    if (bitmap.data() == nullptr || bitmap.size() < needed) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const PhysRange single{base_addr, as<u64>(total_pages) * as<u64>(kPageSize)};
    return init_spans(ArrayRef<PhysRange>(&single, 1u), MutArrayRef<u64>(bitmap.data(), needed));
}

Error PageBitmapAllocator::init_spans(ArrayRef<PhysRange> ranges, MutArrayRef<u64> bitmap) noexcept {
    if (ranges.empty() || bitmap.data() == nullptr || bitmap.empty()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    // Collect up to kMaxRawRanges page-aligned non-empty ranges BEFORE merging so fragmented
    // UEFI BootServices descriptors coalesce into contiguous banks without dropping DMA32 RAM.
    StaticArray<PhysRange, kMaxRawRanges> buf{};
    usize count = 0u;
    for (usize i = 0u; i < ranges.size(); ++i) {
        const PhysRange r = ranges[i];
        if (r.size == 0u) continue;
        const u64 raw_end = (r.size > Limits<u64>::kMax - r.base) ? Limits<u64>::kMax : (r.base + r.size);
        const u64 a_start = align_up_page_u64(r.base);
        const u64 a_end = align_down_page_u64(raw_end);
        if (a_end <= a_start) continue;
        const u64 a_size = a_end - a_start;
        if (count < kMaxRawRanges) {
            buf[count++] = PhysRange{a_start, a_size};
        } else {
            usize min_idx = 0u;
            for (usize j = 1u; j < kMaxRawRanges; ++j) {
                if (buf[j].size < buf[min_idx].size) min_idx = j;
            }
            if (a_size > buf[min_idx].size) {
                buf[min_idx] = PhysRange{a_start, a_size};
            }
        }
    }
    if (count == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    // Insertion sort by base address ascending.
    for (usize i = 1u; i < count; ++i) {
        const PhysRange key = buf[i];
        usize j = i;
        while (j > 0u && buf[j - 1u].base > key.base) {
            buf[j] = buf[j - 1u];
            --j;
        }
        buf[j] = key;
    }

    // Coalesce overlapping / adjacent spans in-place.
    usize merged_count = 1u;
    for (usize i = 1u; i < count; ++i) {
        const PhysRange cur = buf[i];
        PhysRange& prev = buf[merged_count - 1u];
        const u64 prev_end = prev.base + prev.size;
        if (cur.base <= prev_end) {
            const u64 cur_end = cur.base + cur.size;
            if (cur_end > prev_end) {
                prev.size = cur_end - prev.base;
            }
            continue;
        }
        buf[merged_count++] = cur;
    }

    // If still above kMaxSpans after coalescing, drop the smallest spans while protecting the
    // last DMA32 (< 4 GiB) span so 32-bit DMA allocations stay viable.
    constexpr u64 kDma32Limit = 0x100000000ULL;
    while (merged_count > kMaxSpans) {
        usize dma32_spans = 0u;
        for (usize i = 0u; i < merged_count; ++i) {
            if (buf[i].base < kDma32Limit) ++dma32_spans;
        }
        usize drop_idx = kInvalidIndex;
        for (usize i = 0u; i < merged_count; ++i) {
            if (buf[i].base < kDma32Limit && dma32_spans <= 1u) {
                continue; // Never evict the last < 4 GiB span
            }
            if (drop_idx == kInvalidIndex || buf[i].size < buf[drop_idx].size) {
                drop_idx = i;
            }
        }
        if (drop_idx == kInvalidIndex) {
            drop_idx = 0u;
        }
        for (usize i = drop_idx + 1u; i < merged_count; ++i) {
            buf[i - 1u] = buf[i];
        }
        --merged_count;
    }

    const usize max_bits = bitmap.size() * kBitsPerWord;

    IrqSpinLockGuard guard(m_lock);
    m_span_count = 0u;
    m_total_pages = 0u;
    m_used_pages = 0u;
    m_next_hint = 0u;

    usize bit_cursor = 0u;
    for (usize i = 0u; i < merged_count && bit_cursor < max_bits; ++i) {
        const u64 pages_u64 = buf[i].size / as<u64>(kPageSize);
        if (pages_u64 == 0u) continue;
        const usize rem_bits = max_bits - bit_cursor;
        const usize take_pages = (pages_u64 > as<u64>(rem_bits)) ? rem_bits : as<usize>(pages_u64);
        m_spans[m_span_count++] = PhysMemSpan{buf[i].base, take_pages, bit_cursor};
        bit_cursor += take_pages;
    }
    if (m_span_count == 0u || bit_cursor == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    m_total_pages = bit_cursor;
    const usize used_words = required_bitmap_words(m_total_pages);
    m_bitmap = MutArrayRef<u64>(bitmap.data(), used_words);
    for (usize w = 0u; w < used_words; ++w) {
        m_bitmap[w] = 0u;
    }
    return Error::ok();
}

Optional<PhysRange> PageBitmapAllocator::span_at(usize idx) const noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (idx >= m_span_count) return kNullOpt;
    return PhysRange{m_spans[idx].base_addr, as<u64>(m_spans[idx].page_count) * as<u64>(kPageSize)};
}

usize PageBitmapAllocator::used_pages() const noexcept {
    IrqSpinLockGuard guard(m_lock);
    return m_used_pages;
}

usize PageBitmapAllocator::free_pages() const noexcept {
    IrqSpinLockGuard guard(m_lock);
    return m_total_pages - m_used_pages;
}

bool PageBitmapAllocator::is_page_used(usize idx) const noexcept {
    const usize word = idx / kBitsPerWord;
    const u32 bit = as<u32>(idx % kBitsPerWord);
    return ((m_bitmap[word] >> bit) & u64{1}) != 0u;
}

void PageBitmapAllocator::set_page_used(usize idx, bool used) noexcept {
    const usize word = idx / kBitsPerWord;
    const u64 mask = u64{1} << as<u32>(idx % kBitsPerWord);
    if (used) {
        m_bitmap[word] |= mask;
    } else {
        m_bitmap[word] &= ~mask;
    }
}

bool PageBitmapAllocator::range_is_free(usize start_idx, usize count) const noexcept {
    for (usize i = 0u; i < count; ++i) {
        if (is_page_used(start_idx + i)) return false;
    }
    return true;
}

u64 PageBitmapAllocator::span_max_end_idx(const PhysMemSpan& sp,
                                          usize count,
                                          u64 max_phys_addr) const noexcept {
    if (count > sp.page_count) return 0u;
    if (max_phys_addr == Limits<u64>::kMax) {
        return as<u64>(sp.page_count);
    }
    if (sp.base_addr > max_phys_addr) {
        return 0u;
    }
    const u64 avail_bytes = (max_phys_addr - sp.base_addr);
    // Inclusive upper bound: last byte = base + (end_page * kPageSize) - 1 <= max_phys_addr.
    if (avail_bytes < as<u64>(kPageSize - 1u)) {
        return 0u;
    }
    const u64 max_pages_u64 = (avail_bytes == Limits<u64>::kMax)
                                  ? as<u64>(sp.page_count)
                                  : ((avail_bytes + 1ULL) / as<u64>(kPageSize));
    const u64 sp_pages_u64 = as<u64>(sp.page_count);
    return (max_pages_u64 < sp_pages_u64) ? max_pages_u64 : sp_pages_u64;
}

u64 PageBitmapAllocator::alloc_page_locked(u64 max_phys_addr) noexcept {
    if (!is_initialized() || m_used_pages >= m_total_pages) return 0u;

    auto scan_span = [&](const PhysMemSpan& sp, usize local_begin, usize local_end) noexcept -> u64 {
        if (local_begin >= local_end) return 0u;
        const usize abs_begin = sp.bit_offset + local_begin;
        const usize abs_end = sp.bit_offset + local_end;
        usize idx = abs_begin;
        while (idx < abs_end) {
            const usize w = idx / kBitsPerWord;
            const u32 bit_off = as<u32>(idx % kBitsPerWord);
            const u64 inv = (~m_bitmap[w]) >> bit_off;
            if (inv == 0u) {
                idx = (w + 1u) * kBitsPerWord;
                continue;
            }
            const usize rel_bit = as<usize>(countr_zero(inv));
            const usize cand = idx + rel_bit;
            if (cand >= abs_end) {
                return 0u;
            }
            set_page_used(cand, true);
            ++m_used_pages;
            m_next_hint = (cand + 1u < m_total_pages) ? (cand + 1u) : 0u;
            return sp.base_addr + as<u64>(cand - sp.bit_offset) * as<u64>(kPageSize);
        }
        return 0u;
    };

    // Pass 1: search starting from m_next_hint across eligible spans.
    for (usize s = 0u; s < m_span_count; ++s) {
        const PhysMemSpan& sp = m_spans[s];
        const usize sp_end = sp.bit_offset + sp.page_count;
        if (sp_end <= m_next_hint) continue;
        const usize limit = as<usize>(span_max_end_idx(sp, 1u, max_phys_addr));
        if (limit == 0u) continue;
        const usize local_begin = (m_next_hint > sp.bit_offset) ? (m_next_hint - sp.bit_offset) : 0u;
        const u64 pa = scan_span(sp, local_begin, limit);
        if (pa != 0u) return pa;
    }

    // Pass 2: wrap around from beginning up to m_next_hint.
    for (usize s = 0u; s < m_span_count; ++s) {
        const PhysMemSpan& sp = m_spans[s];
        if (sp.bit_offset >= m_next_hint) break;
        usize limit = as<usize>(span_max_end_idx(sp, 1u, max_phys_addr));
        if (limit == 0u) continue;
        const usize hint_local = m_next_hint - sp.bit_offset;
        if (hint_local < limit) limit = hint_local;
        const u64 pa = scan_span(sp, 0u, limit);
        if (pa != 0u) return pa;
    }
    return 0u;
}

u64 PageBitmapAllocator::alloc_page(u64 max_phys_addr) noexcept {
    IrqSpinLockGuard guard(m_lock);
    return alloc_page_locked(max_phys_addr);
}

u64 PageBitmapAllocator::alloc_pages(usize count, usize align_pages, u64 max_phys_addr) noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (!is_initialized() || count == 0u || count > (m_total_pages - m_used_pages) || !is_pow2(align_pages)) {
        return 0u;
    }
    if (count == 1u && align_pages == 1u) {
        return alloc_page_locked(max_phys_addr);
    }

    const u64 align_mask = as<u64>(align_pages - 1u);

    auto scan_span = [&](const PhysMemSpan& sp, usize local_begin, usize local_end) noexcept -> u64 {
        if (count > local_end || local_begin + count > local_end) return 0u;
        const u64 base_page = sp.base_addr / as<u64>(kPageSize);
        usize local_idx = local_begin;
        while (local_idx + count <= local_end) {
            const u64 rem = (base_page + as<u64>(local_idx)) & align_mask;
            if (rem != 0u) {
                local_idx += as<usize>(align_pages - as<usize>(rem));
                continue;
            }
            const usize abs_idx = sp.bit_offset + local_idx;
            if (range_is_free(abs_idx, count)) {
                for (usize j = 0u; j < count; ++j) {
                    set_page_used(abs_idx + j, true);
                }
                m_used_pages += count;
                m_next_hint = (abs_idx + count < m_total_pages) ? (abs_idx + count) : 0u;
                return sp.base_addr + as<u64>(local_idx) * as<u64>(kPageSize);
            }
            local_idx += align_pages;
        }
        return 0u;
    };

    // Pass 1: from m_next_hint onward.
    for (usize s = 0u; s < m_span_count; ++s) {
        const PhysMemSpan& sp = m_spans[s];
        const usize sp_end = sp.bit_offset + sp.page_count;
        if (sp_end <= m_next_hint) continue;
        const usize limit = as<usize>(span_max_end_idx(sp, count, max_phys_addr));
        if (limit < count) continue;
        const usize local_begin = (m_next_hint > sp.bit_offset) ? (m_next_hint - sp.bit_offset) : 0u;
        const u64 pa = scan_span(sp, local_begin, limit);
        if (pa != 0u) return pa;
    }

    // Pass 2: wrap around from beginning.
    for (usize s = 0u; s < m_span_count; ++s) {
        const PhysMemSpan& sp = m_spans[s];
        const usize limit = as<usize>(span_max_end_idx(sp, count, max_phys_addr));
        if (limit < count) continue;
        const u64 pa = scan_span(sp, 0u, limit);
        if (pa != 0u) return pa;
    }
    return 0u;
}

Error PageBitmapAllocator::free_pages(u64 addr, usize count) noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (!is_initialized() || count == 0u || (addr & as<u64>(kPageSize - 1u)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }

    for (usize s = 0u; s < m_span_count; ++s) {
        const PhysMemSpan& sp = m_spans[s];
        const u64 sp_bytes = as<u64>(sp.page_count) * as<u64>(kPageSize);
        if (addr < sp.base_addr || addr - sp.base_addr >= sp_bytes) {
            continue;
        }
        const usize local_idx = as<usize>((addr - sp.base_addr) / as<u64>(kPageSize));
        if (count > sp.page_count - local_idx) {
            return Error{ErrorCode::OutOfRange, 0};
        }
        const usize abs_idx = sp.bit_offset + local_idx;
        for (usize i = 0u; i < count; ++i) {
            if (!is_page_used(abs_idx + i)) {
                return Error{ErrorCode::InvalidArgument, 0};
            }
        }
        for (usize i = 0u; i < count; ++i) {
            set_page_used(abs_idx + i, false);
        }
        m_used_pages -= count;
        if (abs_idx < m_next_hint) {
            m_next_hint = abs_idx;
        }
        return Error::ok();
    }

    return Error{ErrorCode::OutOfRange, 0};
}

void PageBitmapAllocator::reserve_range(u64 start_addr, u64 size_bytes) noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (!is_initialized() || size_bytes == 0u) return;
    const u64 req_end = (size_bytes > (Limits<u64>::kMax - start_addr)) ? Limits<u64>::kMax : (start_addr + size_bytes);
    if (req_end <= start_addr) return;

    for (usize s = 0u; s < m_span_count; ++s) {
        const PhysMemSpan& sp = m_spans[s];
        const u64 sp_end = sp.base_addr + as<u64>(sp.page_count) * as<u64>(kPageSize);
        if (start_addr >= sp_end || req_end <= sp.base_addr) {
            continue;
        }
        const u64 clamp_start = align_down_page_u64((start_addr < sp.base_addr) ? sp.base_addr : start_addr);
        const u64 clamp_end = align_up_page_u64((req_end > sp_end) ? sp_end : req_end);
        const usize first_local = as<usize>((clamp_start - sp.base_addr) / as<u64>(kPageSize));
        const usize last_local = as<usize>((clamp_end - sp.base_addr) / as<u64>(kPageSize));
        for (usize li = first_local; li < last_local && li < sp.page_count; ++li) {
            const usize abs_idx = sp.bit_offset + li;
            if (!is_page_used(abs_idx)) {
                set_page_used(abs_idx, true);
                ++m_used_pages;
            }
        }
    }
}

Allocator PageBitmapAllocator::as_allocator() noexcept {
    Allocator out{};
    out.alloc = &page_alloc_adapter_alloc;
    out.realloc = &page_alloc_adapter_realloc;
    out.free = &page_alloc_adapter_free;
    out.ctx = this;
    return out;
}

} // namespace keel::bare
