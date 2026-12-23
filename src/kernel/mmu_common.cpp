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

Result<void*> mmu_map_mmio(u64 phys_addr, usize size_bytes) noexcept {
    if (!mmu_is_active() || phys_addr == 0u || size_bytes == 0u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (as<u64>(size_bytes) > Limits<u64>::kMax - phys_addr) {
        return Error{ErrorCode::Overflow, 0};
    }
    const u64 s_pa = align_down_page_u64(phys_addr);
    const u64 e_pa = align_up_page_u64(phys_addr + as<u64>(size_bytes));
    if (e_pa <= s_pa) {
        return Error{ErrorCode::Overflow, 0};
    }
    const usize off = as<usize>(phys_addr - s_pa);
    const usize pages = as<usize>((e_pa - s_pa) / as<u64>(kPageSize));

    // Fast path: check if the range is already mapped in HHDM as writable DeviceMmio NX.
    constexpr u64 kHhdmSpan = kHhdmLimit - kHhdmOffset;
    if (e_pa <= kHhdmSpan) {
        constexpr u64 kBlock2M = 2ULL * 1024ULL * 1024ULL;
        const u64 step = (pages > 256u && (s_pa & (kBlock2M - 1u)) == 0u && ((e_pa - s_pa) & (kBlock2M - 1u)) == 0u)
                             ? kBlock2M
                             : as<u64>(kPageSize);
        bool all_mmio = true;
        for (u64 pa = s_pa; pa < e_pa; pa += step) {
            const auto perms = mmu_query_perms(kHhdmOffset + pa);
            if (!perms.has_value() || !perms->writable || perms->executable ||
                perms->cache != CacheMode::DeviceMmio) {
                all_mmio = false;
                break;
            }
        }
        if (all_mmio) {
            return phys_to_virt(phys_addr);
        }
    }

    // Slow path: allocate a KernelVM window and map 4 KiB DeviceMmio pages.
    const u64 va_base = vm_reserve_range(pages);
    if (va_base == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const PagePerms mmio_perms = PagePerms::kernel_rw(CacheMode::DeviceMmio);
    for (usize i = 0u; i < pages; ++i) {
        const u64 va = va_base + as<u64>(i) * as<u64>(kPageSize);
        const u64 pa = s_pa + as<u64>(i) * as<u64>(kPageSize);
        const Error e = mmu_map_page(va, pa, mmio_perms);
        if (e.is_err()) {
            for (usize j = 0u; j < i; ++j) {
                keel::discard(mmu_unmap_page(va_base + as<u64>(j) * as<u64>(kPageSize)));
            }
            return e;
        }
    }
    return reinterpret_cast<void*>(as<usize>(va_base) + off);
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
