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

// Allocates a virtual slice from the KernelVM bump window [kKernelVmBase, kKernelVmLimit).
// Shared portable helper used by both arch MMU backends and host unit tests.
[[nodiscard]] u64 vm_reserve_range(usize page_count) noexcept;

#if defined(KEEL_FREESTANDING)
[[nodiscard]] bool mmu_is_active() noexcept;
[[nodiscard]] void* phys_to_virt(u64 phys_addr) noexcept;
[[nodiscard]] u64 virt_to_phys_hhdm(const void* virt_addr) noexcept;

[[nodiscard]] Error mmu_map_page(u64 virt_addr, u64 phys_addr, PagePerms perms) noexcept;
[[nodiscard]] Error mmu_unmap_page(u64 virt_addr) noexcept;
[[nodiscard]] Error mmu_protect_page(u64 virt_addr, PagePerms perms) noexcept;
[[nodiscard]] Optional<u64> mmu_translate(u64 virt_addr) noexcept;
[[nodiscard]] Optional<PagePerms> mmu_query_perms(u64 virt_addr) noexcept;

// Maps a physical MMIO range as DeviceMmio RW+NX. Uses HHDM directly when already mapped DeviceMmio;
// otherwise allocates a KernelVM window and maps 4 KiB pages.
[[nodiscard]] Result<void*> mmu_map_mmio(u64 phys_addr, usize size_bytes) noexcept;

[[nodiscard]] Result<GuardedAllocation> mmu_alloc_guarded(PageBitmapAllocator& pages, usize page_count) noexcept;
[[nodiscard]] Error mmu_free_guarded(PageBitmapAllocator& pages, const GuardedAllocation& alloc) noexcept;

// Safe single-byte hardware fault probes for MMU/Guard/W^X verification in QEMU tests.
[[nodiscard]] FaultProbeResult mmu_probe_read_u8(u64 virt_addr) noexcept;
[[nodiscard]] FaultProbeResult mmu_probe_write_u8(u64 virt_addr, u8 val) noexcept;
#endif

} // namespace keel::bare
