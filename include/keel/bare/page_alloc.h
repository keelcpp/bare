#pragma once

#include "keel/bare/spinlock.h"
#include "keel/core.h"
#include "keel/memory.h"
#include "keel/optional.h"
#include "keel/ref.h"
#include "keel/result.h"
#include "keel/static_array.h"

namespace keel::bare {

struct PhysRange {
    u64 base = 0u;
    u64 size = 0u;
};

// Manages one or more disjoint physical memory spans in 4 KiB page granules using an external bitmap.
// Zero dynamic allocations; suitable for full-RAM harvesting, DMA32 constraints, and MMU page tables.
class PageBitmapAllocator {
public:
    static constexpr usize kPageSize = 4096u;
    static constexpr usize kBitsPerWord = 64u;
    static constexpr usize kMaxSpans = 32u;
    static constexpr usize kMaxRawRanges = 256u;

    constexpr PageBitmapAllocator() noexcept = default;
    PageBitmapAllocator(const PageBitmapAllocator&) = delete;
    PageBitmapAllocator& operator=(const PageBitmapAllocator&) = delete;
    PageBitmapAllocator(PageBitmapAllocator&&) = delete;
    PageBitmapAllocator& operator=(PageBitmapAllocator&&) = delete;

    // Initializes the allocator over a single contiguous span [base_addr, base_addr + total_pages * kPageSize).
    // `bitmap` must hold at least `required_bitmap_words(total_pages)` entries.
    [[nodiscard]] Error init(u64 base_addr, usize total_pages, MutArrayRef<u64> bitmap) noexcept;

    // Initializes the allocator over multiple physical RAM ranges (sorts, merges adjacent/overlapping
    // spans, aligns inward to 4 KiB pages, and caps total pages to bitmap capacity).
    [[nodiscard]] Error init_spans(ArrayRef<PhysRange> ranges, MutArrayRef<u64> bitmap) noexcept;

    [[nodiscard]] static constexpr usize required_bitmap_words(usize total_pages) noexcept {
        return (total_pages + (kBitsPerWord - 1u)) / kBitsPerWord;
    }

    [[nodiscard]] bool is_initialized() const noexcept {
        return m_span_count > 0u && m_total_pages > 0u && m_bitmap.data() != nullptr;
    }
    [[nodiscard]] u64 base_addr() const noexcept {
        return (m_span_count > 0u) ? m_spans[0].base_addr : 0u;
    }
    [[nodiscard]] usize span_count() const noexcept { return m_span_count; }
    [[nodiscard]] Optional<PhysRange> span_at(usize idx) const noexcept;
    [[nodiscard]] usize total_pages() const noexcept { return m_total_pages; }
    [[nodiscard]] usize used_pages() const noexcept;
    [[nodiscard]] usize free_pages() const noexcept;

    // Allocates a single free 4 KiB page whose last byte <= `max_phys_addr`; returns 0 on exhaustion.
    [[nodiscard]] u64 alloc_page(u64 max_phys_addr = Limits<u64>::kMax) noexcept;

    // Allocates `count` contiguous 4 KiB pages strictly within a single span, aligned to `align_pages`
    // (power of two, >= 1), and ending at or below `max_phys_addr`. Returns 0 on failure.
    [[nodiscard]] u64 alloc_pages(usize count,
                                  usize align_pages = 1u,
                                  u64 max_phys_addr = Limits<u64>::kMax) noexcept;

    // Releases `count` contiguous pages previously allocated at `addr`.
    [[nodiscard]] Error free_pages(u64 addr, usize count = 1u) noexcept;

    // Marks a specific physical range as reserved (used) across all overlapping spans.
    void reserve_range(u64 start_addr, u64 size_bytes) noexcept;

    // Exposes a `keel::Allocator` adapter backed by whole-page allocations from this pool.
    [[nodiscard]] Allocator as_allocator() noexcept;

private:
    struct PhysMemSpan {
        u64 base_addr = 0u;
        usize page_count = 0u;
        usize bit_offset = 0u;
    };

    [[nodiscard]] bool is_page_used(usize idx) const noexcept;
    void set_page_used(usize idx, bool used) noexcept;
    [[nodiscard]] bool range_is_free(usize start_idx, usize count) const noexcept;
    [[nodiscard]] u64 alloc_page_locked(u64 max_phys_addr) noexcept;
    [[nodiscard]] u64 span_max_end_idx(const PhysMemSpan& sp, usize count, u64 max_phys_addr) const noexcept;

    mutable IrqSpinLock m_lock{};
    StaticArray<PhysMemSpan, kMaxSpans> m_spans{};
    usize m_span_count = 0u;
    usize m_total_pages = 0u;
    usize m_used_pages = 0u;
    usize m_next_hint = 0u;
    MutArrayRef<u64> m_bitmap{};
};

} // namespace keel::bare
