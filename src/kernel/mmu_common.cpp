#include "keel/bare/mmu.h"
#include "keel/atomic.h"

namespace keel::bare {

namespace {
constinit Atomic<u64> g_kernel_vm_cursor{kKernelVmBase};
} // namespace

u64 vm_reserve_range(usize page_count) noexcept {
    if (page_count == 0u) return 0u;
    const u64 bytes = as<u64>(page_count) * as<u64>(kPageSize);
    if (bytes / as<u64>(kPageSize) != as<u64>(page_count)) return 0u;
    u64 cur = g_kernel_vm_cursor.load(MemoryOrder::Relaxed);
    for (;;) {
        if (cur >= kKernelVmLimit || bytes > kKernelVmLimit - cur) {
            return 0u;
        }
        if (g_kernel_vm_cursor.compare_exchange_weak(cur, cur + bytes,
                                                     MemoryOrder::AcqRel,
                                                     MemoryOrder::Relaxed)) {
            return cur;
        }
    }
}

#if defined(KEEL_FREESTANDING)

Result<GuardedAllocation> mmu_alloc_guarded(PageBitmapAllocator& pages, usize page_count) noexcept {
    if (page_count == 0u || !mmu_is_active()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (page_count > Limits<usize>::kMax - 2u) {
        return Error{ErrorCode::Overflow, 0};
    }
    const u64 va_base = vm_reserve_range(page_count + 2u);
    if (va_base == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    GuardedAllocation out{};
    out.guard_head_va = va_base;
    out.usable_va = va_base + as<u64>(kPageSize);
    out.usable_pages = page_count;
    out.guard_tail_va = out.usable_va + as<u64>(page_count) * as<u64>(kPageSize);

    // Guard pages remain explicitly unmapped; map only the interior usable pages.
    for (usize i = 0u; i < page_count; ++i) {
        const u64 pa = pages.alloc_page();
        if (pa == 0u) {
            for (usize j = 0u; j < i; ++j) {
                const u64 u_va = out.usable_va + as<u64>(j) * as<u64>(kPageSize);
                if (const auto mapped_pa = mmu_translate(u_va)) {
                    keel::discard(mmu_unmap_page(u_va));
                    keel::discard(pages.free_pages(*mapped_pa, 1u));
                }
            }
            return Error{ErrorCode::OutOfRange, 0};
        }
        const Error m_err = mmu_map_page(out.usable_va + as<u64>(i) * as<u64>(kPageSize),
                                         pa, PagePerms::kernel_rw(CacheMode::WriteBack));
        if (m_err.is_err()) {
            keel::discard(pages.free_pages(pa, 1u));
            for (usize j = 0u; j < i; ++j) {
                const u64 u_va = out.usable_va + as<u64>(j) * as<u64>(kPageSize);
                if (const auto mapped_pa = mmu_translate(u_va)) {
                    keel::discard(mmu_unmap_page(u_va));
                    keel::discard(pages.free_pages(*mapped_pa, 1u));
                }
            }
            return m_err;
        }
    }
    return out;
}

Error mmu_free_guarded(PageBitmapAllocator& pages, const GuardedAllocation& alloc) noexcept {
    if (alloc.usable_va == 0u || alloc.usable_pages == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    for (usize i = 0u; i < alloc.usable_pages; ++i) {
        const u64 va = alloc.usable_va + as<u64>(i) * as<u64>(kPageSize);
        if (const auto pa = mmu_translate(va)) {
            const Error u_err = mmu_unmap_page(va);
            if (u_err.is_err()) return u_err;
            const Error f_err = pages.free_pages(*pa, 1u);
            if (f_err.is_err()) return f_err;
        }
    }
    return Error::ok();
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
