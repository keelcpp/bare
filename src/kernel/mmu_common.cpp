#include "keel/bare/mmu.h"
#include "keel/atomic.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

namespace {

constexpr usize kMaxVmFreeRanges = 64u;

struct VmFreeRange {
    u64 base = 0u;
    u64 pages = 0u;
};

constinit IrqSpinLock g_vm_lock{};
constinit u64 g_kernel_vm_cursor = kKernelVmBase;
constinit VmFreeRange g_vm_free[kMaxVmFreeRanges]{};
constinit usize g_vm_free_count = 0u;

void coalesce_vm_free_locked() noexcept {
    // Keep intervals sorted by base and merge adjacent spans.
    for (usize i = 0u; i < g_vm_free_count; ++i) {
        for (usize j = i + 1u; j < g_vm_free_count; ++j) {
            if (g_vm_free[j].base < g_vm_free[i].base) {
                const VmFreeRange tmp = g_vm_free[i];
                g_vm_free[i] = g_vm_free[j];
                g_vm_free[j] = tmp;
            }
        }
    }
    usize out = 0u;
    for (usize i = 0u; i < g_vm_free_count; ++i) {
        if (g_vm_free[i].pages == 0u) continue;
        if (out > 0u) {
            const u64 prev_end = g_vm_free[out - 1u].base + g_vm_free[out - 1u].pages * as<u64>(kPageSize);
            if (prev_end == g_vm_free[i].base) {
                g_vm_free[out - 1u].pages += g_vm_free[i].pages;
                continue;
            }
        }
        g_vm_free[out++] = g_vm_free[i];
    }
    g_vm_free_count = out;
    // Shrink bump cursor if the trailing free interval touches it.
    while (g_vm_free_count > 0u) {
        const VmFreeRange& last = g_vm_free[g_vm_free_count - 1u];
        const u64 end_va = last.base + last.pages * as<u64>(kPageSize);
        if (end_va == g_kernel_vm_cursor) {
            g_kernel_vm_cursor = last.base;
            --g_vm_free_count;
        } else {
            break;
        }
    }
}

} // namespace

u64 vm_reserve_range(usize page_count) noexcept {
    if (page_count == 0u) return 0u;
    const u64 need_pages = as<u64>(page_count);
    const u64 bytes = need_pages * as<u64>(kPageSize);
    if (bytes / as<u64>(kPageSize) != need_pages) return 0u;

    IrqSpinLockGuard guard(g_vm_lock);
    for (usize i = 0u; i < g_vm_free_count; ++i) {
        if (g_vm_free[i].pages >= need_pages) {
            const u64 base = g_vm_free[i].base;
            g_vm_free[i].base += bytes;
            g_vm_free[i].pages -= need_pages;
            if (g_vm_free[i].pages == 0u) {
                g_vm_free[i] = g_vm_free[--g_vm_free_count];
            }
            return base;
        }
    }
    if (g_kernel_vm_cursor >= kKernelVmLimit || bytes > kKernelVmLimit - g_kernel_vm_cursor) {
        return 0u;
    }
    const u64 base = g_kernel_vm_cursor;
    g_kernel_vm_cursor += bytes;
    return base;
}

void vm_release_range(u64 va_base, usize page_count) noexcept {
    if (va_base == 0u || page_count == 0u) return;
    if (va_base < kKernelVmBase || va_base >= kKernelVmLimit) return;
    if ((va_base & as<u64>(kPageMask)) != 0u) return;
    const u64 rel_pages = as<u64>(page_count);
    const u64 bytes = rel_pages * as<u64>(kPageSize);
    if (bytes / as<u64>(kPageSize) != rel_pages || bytes > kKernelVmLimit - va_base) return;

    IrqSpinLockGuard guard(g_vm_lock);
    if (va_base + bytes == g_kernel_vm_cursor) {
        g_kernel_vm_cursor = va_base;
        coalesce_vm_free_locked();
        return;
    }
    if (g_vm_free_count < kMaxVmFreeRanges) {
        g_vm_free[g_vm_free_count++] = VmFreeRange{va_base, rel_pages};
        coalesce_vm_free_locked();
    } else {
        coalesce_vm_free_locked();
        if (g_vm_free_count < kMaxVmFreeRanges) {
            g_vm_free[g_vm_free_count++] = VmFreeRange{va_base, rel_pages};
            coalesce_vm_free_locked();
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
            vm_release_range(va_base, page_count + 2u);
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
            vm_release_range(va_base, page_count + 2u);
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
    const u64 head_va = (alloc.guard_head_va != 0u)
                            ? alloc.guard_head_va
                            : (alloc.usable_va - as<u64>(kPageSize));
    vm_release_range(head_va, alloc.usable_pages + 2u);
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
            vm_release_range(va_base, pages);
            return e;
        }
    }
    return reinterpret_cast<void*>(as<usize>(va_base) + off);
}

void mmu_unmap_mmio(void* virt_addr, usize size_bytes) noexcept {
    if (!mmu_is_active() || !virt_addr || size_bytes == 0u) {
        return;
    }
    const u64 va = as<u64>(reinterpret_cast<usize>(virt_addr));
    if (va < kKernelVmBase || va >= kKernelVmLimit) {
        return; // HHDM fast path: leave permanent HHDM mapping intact.
    }
    const u64 s_va = align_down_page_u64(va);
    if (as<u64>(size_bytes) > Limits<u64>::kMax - va) {
        return;
    }
    const u64 e_va = align_up_page_u64(va + as<u64>(size_bytes));
    if (e_va <= s_va || e_va > kKernelVmLimit) {
        return;
    }
    const usize pages = as<usize>((e_va - s_va) / as<u64>(kPageSize));
    for (usize i = 0u; i < pages; ++i) {
        keel::discard(mmu_unmap_page(s_va + as<u64>(i) * as<u64>(kPageSize)));
    }
    vm_release_range(s_va, pages);
}

Result<void*> mmu_map_wc(u64 phys_addr, usize size_bytes) noexcept {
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

    // Fast path: check if the range is already mapped in HHDM as writable WriteCombining NX.
    constexpr u64 kHhdmSpan = kHhdmLimit - kHhdmOffset;
    if (e_pa <= kHhdmSpan) {
        constexpr u64 kBlock2M = 2ULL * 1024ULL * 1024ULL;
        const u64 step = (pages > 256u && (s_pa & (kBlock2M - 1u)) == 0u && ((e_pa - s_pa) & (kBlock2M - 1u)) == 0u)
                             ? kBlock2M
                             : as<u64>(kPageSize);
        bool all_wc = true;
        for (u64 pa = s_pa; pa < e_pa; pa += step) {
            const auto perms = mmu_query_perms(kHhdmOffset + pa);
            if (!perms.has_value() || !perms->writable || perms->executable ||
                perms->cache != CacheMode::WriteCombining) {
                all_wc = false;
                break;
            }
        }
        if (all_wc) {
            return phys_to_virt(phys_addr);
        }
    }

    // Slow path: allocate a KernelVM window and map 4 KiB WriteCombining pages.
    const u64 va_base = vm_reserve_range(pages);
    if (va_base == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    const PagePerms wc_perms = PagePerms::kernel_rw(CacheMode::WriteCombining);
    for (usize i = 0u; i < pages; ++i) {
        const u64 va = va_base + as<u64>(i) * as<u64>(kPageSize);
        const u64 pa = s_pa + as<u64>(i) * as<u64>(kPageSize);
        const Error e = mmu_map_page(va, pa, wc_perms);
        if (e.is_err()) {
            for (usize j = 0u; j < i; ++j) {
                keel::discard(mmu_unmap_page(va_base + as<u64>(j) * as<u64>(kPageSize)));
            }
            vm_release_range(va_base, pages);
            return e;
        }
    }
    return reinterpret_cast<void*>(as<usize>(va_base) + off);
}

void mmu_unmap_wc(void* virt_addr, usize size_bytes) noexcept {
    if (!mmu_is_active() || !virt_addr || size_bytes == 0u) {
        return;
    }
    const u64 va = as<u64>(reinterpret_cast<usize>(virt_addr));
    if (va < kKernelVmBase || va >= kKernelVmLimit) {
        return; // HHDM fast path: leave permanent HHDM mapping intact.
    }
    const u64 s_va = align_down_page_u64(va);
    if (as<u64>(size_bytes) > Limits<u64>::kMax - va) {
        return;
    }
    const u64 e_va = align_up_page_u64(va + as<u64>(size_bytes));
    if (e_va <= s_va || e_va > kKernelVmLimit) {
        return;
    }
    const usize pages = as<usize>((e_va - s_va) / as<u64>(kPageSize));
    for (usize i = 0u; i < pages; ++i) {
        keel::discard(mmu_unmap_page(s_va + as<u64>(i) * as<u64>(kPageSize)));
    }
    vm_release_range(s_va, pages);
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
