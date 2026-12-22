#pragma once

#include "keel/bare/spinlock.h"
#include "keel/core.h"
#include "keel/memory.h"
#include "keel/ref.h"
#include "keel/result.h"

namespace keel::bare {

// Manages a contiguous physical memory region in 4 KiB page granules using an external bitmap.
// Zero dynamic allocations; suitable for early boot, DMA pools, and MMU page-table allocation.
class PageBitmapAllocator {
public:
    static constexpr usize kPageSize = 4096u;
    static constexpr usize kBitsPerWord = 64u;

    constexpr PageBitmapAllocator() noexcept = default;
    PageBitmapAllocator(const PageBitmapAllocator&) = delete;
    PageBitmapAllocator& operator=(const PageBitmapAllocator&) = delete;
    PageBitmapAllocator(PageBitmapAllocator&&) = delete;
    PageBitmapAllocator& operator=(PageBitmapAllocator&&) = delete;

    // Initializes the allocator over [base_addr, base_addr + total_pages * kPageSize).
    // `bitmap` must hold at least `required_bitmap_words(total_pages)` entries.
    [[nodiscard]] Error init(u64 base_addr, usize total_pages, MutArrayRef<u64> bitmap) noexcept;

    [[nodiscard]] static constexpr usize required_bitmap_words(usize total_pages) noexcept {
        return (total_pages + (kBitsPerWord - 1u)) / kBitsPerWord;
    }

    [[nodiscard]] bool is_initialized() const noexcept { return m_total_pages > 0u && m_bitmap.data() != nullptr; }
    [[nodiscard]] u64 base_addr() const noexcept { return m_base_addr; }
    [[nodiscard]] usize total_pages() const noexcept { return m_total_pages; }
    [[nodiscard]] usize used_pages() const noexcept;
    [[nodiscard]] usize free_pages() const noexcept;

    // Allocates a single free 4 KiB page; returns 0 on exhaustion.
    [[nodiscard]] u64 alloc_page() noexcept;

    // Allocates `count` contiguous 4 KiB pages aligned to `align_pages` (power of two, >= 1).
    // Returns 0 if no matching contiguous run is available.
    [[nodiscard]] u64 alloc_pages(usize count, usize align_pages = 1u) noexcept;

    // Releases `count` contiguous pages previously allocated at `addr`.
    [[nodiscard]] Error free_pages(u64 addr, usize count = 1u) noexcept;

    // Marks a specific physical range as reserved (used) if it overlaps this pool.
    void reserve_range(u64 start_addr, u64 size_bytes) noexcept;

    // Exposes a `keel::Allocator` adapter backed by whole-page allocations from this pool.
    [[nodiscard]] Allocator as_allocator() noexcept;

private:
    [[nodiscard]] bool is_page_used(usize idx) const noexcept;
    void set_page_used(usize idx, bool used) noexcept;
    [[nodiscard]] bool range_is_free(usize start_idx, usize count) const noexcept;
    [[nodiscard]] u64 alloc_page_locked() noexcept;

    mutable IrqSpinLock m_lock{};
    u64 m_base_addr = 0u;
    usize m_total_pages = 0u;
    usize m_used_pages = 0u;
    usize m_next_hint = 0u;
    MutArrayRef<u64> m_bitmap{};
};

} // namespace keel::bare
