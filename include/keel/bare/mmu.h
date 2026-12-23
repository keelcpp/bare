#pragma once

#include "keel/bare/arch.h"
#include "keel/bare/page_alloc.h"
#include "keel/core.h"
#include "keel/error.h"
#include "keel/optional.h"
#include "keel/ref.h"
#include "keel/result.h"

namespace keel::bare {

// Higher-Half Hybrid OS virtual address space layout (48-bit canonical addresses).
inline constexpr u64 kUserRegionBase = 0x0000008000000000ULL; // L0[1] / PML4[1] (512 GiB)
inline constexpr u64 kUserPieBase    = 0x0000010000000000ULL; // 1 TiB: .kapp PIE load base
inline constexpr u64 kUserAnonBase   = 0x0000100000000000ULL; // 16 TiB: user SysVmAlloc arena
inline constexpr u64 kUserShmBase    = 0x0000400000000000ULL; // 64 TiB: user ShmRegion mappings
inline constexpr u64 kUserStackTop   = 0x00007FFFF0000000ULL; // User stack top (with guard pages)
inline constexpr u64 kUserSpaceLimit = 0x0000800000000000ULL;
inline constexpr u64 kHhdmOffset     = 0xFFFF800000000000ULL;
inline constexpr u64 kHhdmLimit      = 0xFFFFC00000000000ULL;
inline constexpr u64 kKernelVmBase   = 0xFFFFC00000000000ULL;
inline constexpr u64 kKernelVmLimit  = 0xFFFFE00000000000ULL;

enum class CacheMode : u8 {
    WriteBack = 0,
    WriteCombining = 1,
    DeviceMmio = 2,
};

struct PagePerms {
    bool readable = true;
    bool writable = false;
    bool executable = false;
    bool user = false;
    bool global = false;
    CacheMode cache = CacheMode::WriteBack;

    // Enforce Write XOR Execute invariant.
    [[nodiscard]] constexpr bool is_wx_valid() const noexcept {
        return !(writable && executable);
    }

    [[nodiscard]] static constexpr PagePerms kernel_rw(CacheMode mode = CacheMode::WriteBack) noexcept {
        return PagePerms{true, true, false, false, true, mode};
    }

    [[nodiscard]] static constexpr PagePerms kernel_ro(CacheMode mode = CacheMode::WriteBack) noexcept {
        return PagePerms{true, false, false, false, true, mode};
    }

    [[nodiscard]] static constexpr PagePerms kernel_rx() noexcept {
        return PagePerms{true, false, true, false, true, CacheMode::WriteBack};
    }

    [[nodiscard]] static constexpr PagePerms user_rw(CacheMode mode = CacheMode::WriteBack) noexcept {
        return PagePerms{true, true, false, true, false, mode};
    }

    [[nodiscard]] static constexpr PagePerms user_ro(CacheMode mode = CacheMode::WriteBack) noexcept {
        return PagePerms{true, false, false, true, false, mode};
    }

    [[nodiscard]] static constexpr PagePerms user_rx() noexcept {
        return PagePerms{true, false, true, true, false, CacheMode::WriteBack};
    }
};

struct GuardedAllocation {
    u64 guard_head_va = 0u;
    u64 usable_va = 0u;
    usize usable_pages = 0u;
    u64 guard_tail_va = 0u;

    [[nodiscard]] MutByteRef as_mut_bytes() const noexcept {
        if (usable_va == 0u || usable_pages == 0u) return {};
        return MutByteRef(reinterpret_cast<u8*>(as<usize>(usable_va)), usable_pages * kPageSize);
    }
};

struct FaultProbeResult {
    bool faulted = false;
    u64 fault_addr = 0u;
    u8 value_read = 0u;
};

// Allocates/releases virtual slices from the KernelVM window [kKernelVmBase, kKernelVmLimit).
// Shared portable helper used by both arch MMU backends, kmod loader, and host unit tests.
[[nodiscard]] u64 vm_reserve_range(usize page_count) noexcept;
void vm_release_range(u64 va_base, usize page_count) noexcept;

#if defined(KEEL_FREESTANDING)
[[nodiscard]] bool mmu_is_active() noexcept;
[[nodiscard]] void* phys_to_virt(u64 phys_addr) noexcept;
[[nodiscard]] u64 virt_to_phys_hhdm(const void* virt_addr) noexcept;

[[nodiscard]] Error mmu_map_page(u64 virt_addr, u64 phys_addr, PagePerms perms) noexcept;
[[nodiscard]] Error mmu_unmap_page(u64 virt_addr) noexcept;
[[nodiscard]] Error mmu_protect_page(u64 virt_addr, PagePerms perms) noexcept;
[[nodiscard]] Optional<u64> mmu_translate(u64 virt_addr) noexcept;
[[nodiscard]] Optional<PagePerms> mmu_query_perms(u64 virt_addr) noexcept;

// Per-process isolated user lower-half page tables (L0[1..255] / PML4[1..255]).
[[nodiscard]] Result<u64> mmu_create_user_root(PageBitmapAllocator& pages) noexcept;
[[nodiscard]] Error mmu_destroy_user_root(PageBitmapAllocator& pages, u64 user_root_phys) noexcept;
[[nodiscard]] Error mmu_user_map_page(PageBitmapAllocator& pages,
                                      u64 user_root_phys,
                                      u64 user_va,
                                      u64 phys_addr,
                                      PagePerms perms) noexcept;
[[nodiscard]] Optional<u64> mmu_user_unmap_page(u64 user_root_phys, u64 user_va) noexcept;
[[nodiscard]] Error mmu_user_protect_page(u64 user_root_phys, u64 user_va, PagePerms perms) noexcept;
[[nodiscard]] Optional<u64> mmu_user_translate(u64 user_root_phys, u64 user_va) noexcept;
[[nodiscard]] Optional<PagePerms> mmu_user_query_perms(u64 user_root_phys, u64 user_va) noexcept;
void mmu_switch_user_root(u64 user_root_phys) noexcept;
[[nodiscard]] u64 mmu_active_user_root() noexcept;
void mmu_sync_icache_range(u64 virt_addr, usize size_bytes) noexcept;

// Maps a physical MMIO range as DeviceMmio RW+NX. Uses HHDM directly when already mapped DeviceMmio;
// otherwise allocates a KernelVM window and maps 4 KiB pages.
[[nodiscard]] Result<void*> mmu_map_mmio(u64 phys_addr, usize size_bytes) noexcept;
void mmu_unmap_mmio(void* virt_addr, usize size_bytes) noexcept;

// Maps a physical framebuffer range as WriteCombining RW+NX. Uses HHDM directly when already mapped
// WriteCombining; otherwise allocates a KernelVM window and maps 4 KiB pages.
[[nodiscard]] Result<void*> mmu_map_wc(u64 phys_addr, usize size_bytes) noexcept;
void mmu_unmap_wc(void* virt_addr, usize size_bytes) noexcept;

[[nodiscard]] Result<GuardedAllocation> mmu_alloc_guarded(PageBitmapAllocator& pages, usize page_count) noexcept;
[[nodiscard]] Error mmu_free_guarded(PageBitmapAllocator& pages, const GuardedAllocation& alloc) noexcept;

// Safe single-byte hardware fault probes for MMU/Guard/W^X verification in QEMU tests.
[[nodiscard]] FaultProbeResult mmu_probe_read_u8(u64 virt_addr) noexcept;
[[nodiscard]] FaultProbeResult mmu_probe_write_u8(u64 virt_addr, u8 val) noexcept;
#endif

} // namespace keel::bare
