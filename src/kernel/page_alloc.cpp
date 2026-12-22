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
    IrqSpinLockGuard guard(m_lock);
    m_base_addr = base_addr;
    m_total_pages = total_pages;
    m_used_pages = 0u;
    m_next_hint = 0u;
    m_bitmap = MutArrayRef<u64>(bitmap.data(), needed);
    for (usize i = 0u; i < needed; ++i) {
        m_bitmap[i] = 0u;
    }
    return Error::ok();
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

u64 PageBitmapAllocator::alloc_page_locked() noexcept {
    if (!is_initialized() || m_used_pages >= m_total_pages) return 0u;
    const usize words = m_bitmap.size();
    const usize start_word = m_next_hint / kBitsPerWord;
    for (usize step = 0u; step < words; ++step) {
        const usize w = (start_word + step) % words;
        const u64 inv = ~m_bitmap[w];
        if (inv == 0u) continue;
        const usize bit = as<usize>(countr_zero(inv));
        const usize idx = w * kBitsPerWord + bit;
        if (idx >= m_total_pages) continue;
        set_page_used(idx, true);
        ++m_used_pages;
        m_next_hint = (idx + 1u < m_total_pages) ? (idx + 1u) : 0u;
        return m_base_addr + as<u64>(idx) * as<u64>(kPageSize);
    }
    return 0u;
}

u64 PageBitmapAllocator::alloc_page() noexcept {
    IrqSpinLockGuard guard(m_lock);
    return alloc_page_locked();
}

u64 PageBitmapAllocator::alloc_pages(usize count, usize align_pages) noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (!is_initialized() || count == 0u || count > (m_total_pages - m_used_pages) || !is_pow2(align_pages)) {
        return 0u;
    }
    if (count == 1u && align_pages == 1u) {
        return alloc_page_locked();
    }

    const u64 base_page = m_base_addr / as<u64>(kPageSize);
    const u64 align_mask = as<u64>(align_pages - 1u);

    auto scan_range = [&](usize begin, usize end) noexcept -> u64 {
        usize idx = begin;
        while (idx + count <= end) {
            const u64 rem = (base_page + as<u64>(idx)) & align_mask;
            if (rem != 0u) {
                idx += as<usize>(align_pages - as<usize>(rem));
                continue;
            }
            if (range_is_free(idx, count)) {
                for (usize j = 0u; j < count; ++j) {
                    set_page_used(idx + j, true);
                }
                m_used_pages += count;
                m_next_hint = (idx + count < m_total_pages) ? (idx + count) : 0u;
                return m_base_addr + as<u64>(idx) * as<u64>(kPageSize);
            }
            idx += align_pages;
        }
        return 0u;
    };

    const u64 first = scan_range(m_next_hint, m_total_pages);
    if (first != 0u) return first;
    return scan_range(0u, m_next_hint);
}

Error PageBitmapAllocator::free_pages(u64 addr, usize count) noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (!is_initialized() || count == 0u || (addr & as<u64>(kPageSize - 1u)) != 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (addr < m_base_addr) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const u64 rel_bytes = addr - m_base_addr;
    const usize start_idx = as<usize>(rel_bytes / as<u64>(kPageSize));
    if (start_idx >= m_total_pages || count > m_total_pages - start_idx) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    for (usize i = 0u; i < count; ++i) {
        if (!is_page_used(start_idx + i)) {
            return Error{ErrorCode::InvalidArgument, 0};
        }
    }
    for (usize i = 0u; i < count; ++i) {
        set_page_used(start_idx + i, false);
    }
    m_used_pages -= count;
    if (start_idx < m_next_hint) {
        m_next_hint = start_idx;
    }
    return Error::ok();
}

void PageBitmapAllocator::reserve_range(u64 start_addr, u64 size_bytes) noexcept {
    IrqSpinLockGuard guard(m_lock);
    if (!is_initialized() || size_bytes == 0u) return;
    const u64 pool_end = m_base_addr + as<u64>(m_total_pages) * as<u64>(kPageSize);
    if (start_addr >= pool_end) return;
    const u64 req_end = (size_bytes > (Limits<u64>::kMax - start_addr)) ? pool_end : (start_addr + size_bytes);
    if (req_end <= m_base_addr) return;
    const u64 clamp_start = align_down_page_u64((start_addr < m_base_addr) ? m_base_addr : start_addr);
    const u64 clamp_end = align_up_page_u64((req_end > pool_end) ? pool_end : req_end);
    const usize first_idx = as<usize>((clamp_start - m_base_addr) / as<u64>(kPageSize));
    const usize last_idx = as<usize>((clamp_end - m_base_addr) / as<u64>(kPageSize));
    for (usize idx = first_idx; idx < last_idx && idx < m_total_pages; ++idx) {
        if (!is_page_used(idx)) {
            set_page_used(idx, true);
            ++m_used_pages;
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
