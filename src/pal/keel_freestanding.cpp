#include "keel/arena.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/mmu.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/random.h"
#include "keel/bare/sched.h"
#include "keel/bare/spinlock.h"
#include "keel/bits.h"
#include "keel/core.h"
#include "keel/io.h"
#include "keel/memory.h"
#include "keel/memory_diag.h"
#include "keel/os_random.h"
#include "keel/sysinfo.h"

namespace keel::bare {

namespace {

constexpr u64 kSlabMagic = 0x4B45454C534C4142ULL;  // "KEELSLAB"
constexpr u64 kLargeMagic = 0x4B45454C4C415247ULL; // "KEELLARG"
constexpr usize kMinAllocAlign = alignof(std::max_align_t);
constexpr usize kSlabClassCount = 7u;
constexpr usize kSlabSizes[kSlabClassCount] = {16u, 32u, 64u, 128u, 256u, 512u, 1024u};
constexpr usize kMaxEarlyPages = 2048u; // 8 MiB bootstrap pool
constexpr usize kEarlyBitmapWords = kMaxEarlyPages / 64u;

struct FreeSlot {
    FreeSlot* next = nullptr;
};

struct SlabHeader {
    u64 magic = 0u;
    SlabHeader* prev = nullptr;
    SlabHeader* next = nullptr;
    FreeSlot* free_head = nullptr;
    u16 class_idx = 0u;
    u16 slot_size = 0u;
    u16 used_count = 0u;
    u16 capacity = 0u;
    u8 from_phys_pool = 0u;
    u8 pad[7]{};
};
static_assert(sizeof(SlabHeader) <= 64u, "SlabHeader must fit in 64 bytes");

struct LargeHeader {
    u64 magic = 0u;
    u64 alloc_base = 0u;
    usize page_count = 0u;
    usize user_size = 0u;
    u8 from_phys_pool = 0u;
    u8 pad[7]{};
};
static_assert(sizeof(LargeHeader) <= 64u, "LargeHeader must fit in 64 bytes");

u8* g_early_base = nullptr;
usize g_early_pages = 0u;
usize g_early_used_pages = 0u;
usize g_early_hint = 0u;
u64 g_early_bitmap[kEarlyBitmapWords]{};

PageBitmapAllocator* g_bound_phys_pages = nullptr;
usize g_heap_total_capacity_bytes = 0u;
usize g_heap_live_bytes = 0u;

SlabHeader* g_partial_slabs[kSlabClassCount]{};
SlabHeader* g_full_slabs[kSlabClassCount]{};

constinit IrqSpinLock g_heap_lock{};
constinit IrqSpinLock g_console_lock{};

[[nodiscard]] bool is_pow2(usize value) noexcept {
    return value > 0u && (value & (value - 1u)) == 0u;
}

[[nodiscard]] bool try_align_up(usize val, usize align, usize& out) noexcept {
    if (!is_pow2(align)) return false;
    const usize mask = align - 1u;
    if (val > Limits<usize>::kMax - mask) return false;
    out = (val + mask) & ~mask;
    return true;
}

[[nodiscard]] usize early_alloc_pages(usize count, usize align_pages) noexcept {
    if (!g_early_base || count == 0u || count > (g_early_pages - g_early_used_pages)) {
        return kInvalidIndex;
    }
    const usize base_page = reinterpret_cast<usize>(g_early_base) / kPageSize;
    const usize align_mask = align_pages - 1u;

    auto scan = [&](usize begin, usize end) noexcept -> usize {
        usize idx = begin;
        while (idx + count <= end) {
            const usize rem = (base_page + idx) & align_mask;
            if (rem != 0u) {
                idx += (align_pages - rem);
                continue;
            }
            bool ok = true;
            for (usize j = 0u; j < count; ++j) {
                const usize abs_i = idx + j;
                if (((g_early_bitmap[abs_i / 64u] >> (abs_i % 64u)) & u64{1}) != 0u) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                for (usize j = 0u; j < count; ++j) {
                    const usize abs_i = idx + j;
                    g_early_bitmap[abs_i / 64u] |= (u64{1} << (abs_i % 64u));
                }
                g_early_used_pages += count;
                g_early_hint = (idx + count < g_early_pages) ? (idx + count) : 0u;
                return idx;
            }
            idx += align_pages;
        }
        return kInvalidIndex;
    };

    const usize r1 = scan(g_early_hint, g_early_pages);
    if (r1 != kInvalidIndex) return r1;
    return scan(0u, g_early_hint);
}

void early_free_pages(u8* ptr, usize count) noexcept {
    if (!g_early_base || !ptr || count == 0u) return;
    const usize base_addr = reinterpret_cast<usize>(g_early_base);
    const usize addr = reinterpret_cast<usize>(ptr);
    if (addr < base_addr) return;
    const usize start_idx = (addr - base_addr) / kPageSize;
    if (start_idx >= g_early_pages || count > g_early_pages - start_idx) return;
    for (usize j = 0u; j < count; ++j) {
        const usize abs_i = start_idx + j;
        g_early_bitmap[abs_i / 64u] &= ~(u64{1} << (abs_i % 64u));
    }
    g_early_used_pages -= count;
    if (start_idx < g_early_hint) g_early_hint = start_idx;
}

[[nodiscard]] u8* alloc_backing_pages(usize count, usize align_pages, bool& out_from_phys) noexcept {
    // Use O(1)/compact early pool for single-page slabs; pull multi-page blocks from phys pool when bound.
    if (count == 1u && align_pages == 1u) {
        const usize ei = early_alloc_pages(1u, 1u);
        if (ei != kInvalidIndex) {
            out_from_phys = false;
            return g_early_base + ei * kPageSize;
        }
    }
    if (g_bound_phys_pages && mmu_is_active()) {
        const u64 pa = g_bound_phys_pages->alloc_pages(count, align_pages);
        if (pa != 0u) {
            out_from_phys = true;
            return static_cast<u8*>(phys_to_virt(pa));
        }
    }
    const usize ei = early_alloc_pages(count, align_pages);
    if (ei != kInvalidIndex) {
        out_from_phys = false;
        return g_early_base + ei * kPageSize;
    }
    return nullptr;
}

void free_backing_pages(u8* ptr, usize count, bool from_phys) noexcept {
    if (!ptr || count == 0u) return;
    if (from_phys) {
        if (g_bound_phys_pages && mmu_is_active()) {
            const u64 pa = virt_to_phys_hhdm(ptr);
            keel::discard(g_bound_phys_pages->free_pages(pa, count));
        }
    } else {
        early_free_pages(ptr, count);
    }
}

void slab_list_remove(SlabHeader*& head, SlabHeader* s) noexcept {
    if (s->prev) {
        s->prev->next = s->next;
    } else {
        head = s->next;
    }
    if (s->next) {
        s->next->prev = s->prev;
    }
    s->prev = nullptr;
    s->next = nullptr;
}

void slab_list_push(SlabHeader*& head, SlabHeader* s) noexcept {
    s->prev = nullptr;
    s->next = head;
    if (head) {
        head->prev = s;
    }
    head = s;
}

[[nodiscard]] usize select_slab_class(usize size, usize eff_align) noexcept {
    const usize need = (size > eff_align) ? size : eff_align;
    for (usize i = 0u; i < kSlabClassCount; ++i) {
        if (need <= kSlabSizes[i]) {
            return i;
        }
    }
    return kInvalidIndex;
}

[[nodiscard]] void* slab_alloc_locked(usize cls) noexcept {
    SlabHeader* slab = g_partial_slabs[cls];
    if (!slab) {
        bool from_phys = false;
        u8* page = alloc_backing_pages(1u, 1u, from_phys);
        if (!page) return nullptr;
        const usize slot_size = kSlabSizes[cls];
        const usize first_off = (slot_size > 64u) ? slot_size : 64u;
        const usize cap = (kPageSize - first_off) / slot_size;
        slab = ::new (page) SlabHeader{};
        slab->magic = kSlabMagic;
        slab->class_idx = as<u16>(cls);
        slab->slot_size = as<u16>(slot_size);
        slab->used_count = 0u;
        slab->capacity = as<u16>(cap);
        slab->from_phys_pool = from_phys ? 1u : 0u;
        slab->free_head = nullptr;
        // Build intrusive singly-linked free list in O(capacity) once per fresh page.
        for (usize i = cap; i > 0u; --i) {
            auto* slot = reinterpret_cast<FreeSlot*>(page + first_off + (i - 1u) * slot_size);
            slot->next = slab->free_head;
            slab->free_head = slot;
        }
        slab_list_push(g_partial_slabs[cls], slab);
    }

    FreeSlot* slot = slab->free_head;
    slab->free_head = slot->next;
    ++slab->used_count;
    if (slab->used_count == slab->capacity) {
        slab_list_remove(g_partial_slabs[cls], slab);
        slab_list_push(g_full_slabs[cls], slab);
    }
    g_heap_live_bytes += as<usize>(slab->slot_size);
    return slot;
}

[[nodiscard]] void* large_alloc_locked(usize size, usize eff_align) noexcept {
    if (eff_align >= kPageSize) {
        const usize align_pages = eff_align / kPageSize;
        const usize data_pages = (size + kPageSize - 1u) / kPageSize;
        if (align_pages > Limits<usize>::kMax - data_pages) return nullptr;
        const usize total_pages = align_pages + data_pages;
        bool from_phys = false;
        u8* base = alloc_backing_pages(total_pages, align_pages, from_phys);
        if (!base) return nullptr;
        u8* user = base + eff_align;
        auto* hdr = ::new (user - sizeof(LargeHeader)) LargeHeader{};
        hdr->magic = kLargeMagic;
        hdr->alloc_base = reinterpret_cast<u64>(base);
        hdr->page_count = total_pages;
        hdr->user_size = size;
        hdr->from_phys_pool = from_phys ? 1u : 0u;
        g_heap_live_bytes += total_pages * kPageSize;
        return user;
    }

    const usize user_off = (eff_align > 64u) ? eff_align : 64u;
    if (size > Limits<usize>::kMax - user_off - (kPageSize - 1u)) return nullptr;
    const usize total_pages = (user_off + size + kPageSize - 1u) / kPageSize;
    bool from_phys = false;
    u8* base = alloc_backing_pages(total_pages, 1u, from_phys);
    if (!base) return nullptr;
    auto* hdr = ::new (base) LargeHeader{};
    hdr->magic = kLargeMagic;
    hdr->alloc_base = reinterpret_cast<u64>(base);
    hdr->page_count = total_pages;
    hdr->user_size = size;
    hdr->from_phys_pool = from_phys ? 1u : 0u;
    g_heap_live_bytes += total_pages * kPageSize;
    return base + user_off;
}

void* heap_alloc_locked(usize size, usize align) noexcept {
    if (size == 0u || !g_early_base) return nullptr;
    if (align != 0u && !is_pow2(align)) return nullptr;
    const usize eff_align = (align < kMinAllocAlign) ? kMinAllocAlign : align;
    const usize cls = select_slab_class(size, eff_align);
    if (cls != kInvalidIndex) {
        return slab_alloc_locked(cls);
    }
    return large_alloc_locked(size, eff_align);
}

struct NoAllocSlot {
    usize owner = 0u;
    u32 depth = 0u;
    u32 violations = 0u;
};

constexpr usize kMaxNoAllocSlots = 64u;
constinit IrqSpinLock g_no_alloc_lock{};
constinit NoAllocSlot g_no_alloc_slots[kMaxNoAllocSlots]{};

[[nodiscard]] usize current_no_alloc_owner() noexcept {
    if (void* slot_key = bare::detail::sched_current_thread_scratch_slots()) {
        return reinterpret_cast<usize>(slot_key);
    }
    return as<usize>(current_cpu_id()) + 1u;
}

void record_no_alloc_violation() noexcept {
    IrqSpinLockGuard guard(g_no_alloc_lock);
    const usize owner = current_no_alloc_owner();
    for (usize i = 0u; i < kMaxNoAllocSlots; ++i) {
        if (g_no_alloc_slots[i].owner == owner && g_no_alloc_slots[i].depth > 0u) {
            ++g_no_alloc_slots[i].violations;
            return;
        }
    }
}

void* heap_alloc_impl(void*, usize size, usize align) noexcept {
    record_no_alloc_violation();
    IrqSpinLockGuard guard(g_heap_lock);
    return heap_alloc_locked(size, align);
}

void heap_free_locked(void* ptr) noexcept {
    if (!ptr) return;
    const usize user_addr = reinterpret_cast<usize>(ptr);
    if ((user_addr & kPageMask) == 0u) {
        auto* lhdr = reinterpret_cast<LargeHeader*>(user_addr - sizeof(LargeHeader));
        if (lhdr->magic != kLargeMagic) return;
        const u64 base = lhdr->alloc_base;
        const usize pages = lhdr->page_count;
        const bool from_phys = (lhdr->from_phys_pool != 0u);
        lhdr->magic = 0u;
        g_heap_live_bytes -= pages * kPageSize;
        free_backing_pages(reinterpret_cast<u8*>(as<usize>(base)), pages, from_phys);
        return;
    }

    u8* page_base = reinterpret_cast<u8*>(user_addr & ~kPageMask);
    const u64 magic = *reinterpret_cast<const u64*>(page_base);
    if (magic == kSlabMagic) {
        auto* slab = reinterpret_cast<SlabHeader*>(page_base);
        const usize cls = as<usize>(slab->class_idx);
        const bool was_full = (slab->used_count == slab->capacity);
        auto* slot = static_cast<FreeSlot*>(ptr);
        slot->next = slab->free_head;
        slab->free_head = slot;
        --slab->used_count;
        g_heap_live_bytes -= as<usize>(slab->slot_size);
        if (slab->used_count == 0u) {
            if (was_full) {
                slab_list_remove(g_full_slabs[cls], slab);
            } else {
                slab_list_remove(g_partial_slabs[cls], slab);
            }
            const bool from_phys = (slab->from_phys_pool != 0u);
            slab->magic = 0u;
            free_backing_pages(page_base, 1u, from_phys);
        } else if (was_full) {
            slab_list_remove(g_full_slabs[cls], slab);
            slab_list_push(g_partial_slabs[cls], slab);
        }
        return;
    }
    if (magic == kLargeMagic) {
        auto* lhdr = reinterpret_cast<LargeHeader*>(page_base);
        const u64 base = lhdr->alloc_base;
        const usize pages = lhdr->page_count;
        const bool from_phys = (lhdr->from_phys_pool != 0u);
        lhdr->magic = 0u;
        g_heap_live_bytes -= pages * kPageSize;
        free_backing_pages(reinterpret_cast<u8*>(as<usize>(base)), pages, from_phys);
    }
}

void heap_free_impl(void*, void* ptr, usize /*size*/, usize /*align*/) noexcept {
    if (!ptr) return;
    IrqSpinLockGuard guard(g_heap_lock);
    heap_free_locked(ptr);
}

[[nodiscard]] usize heap_usable_size_locked(void* ptr, usize& out_align) noexcept {
    out_align = 0u;
    if (!ptr) return 0u;
    const usize user_addr = reinterpret_cast<usize>(ptr);
    out_align = user_addr & (usize{0} - user_addr); // Largest power-of-two dividing user_addr
    if ((user_addr & kPageMask) == 0u) {
        auto* lhdr = reinterpret_cast<const LargeHeader*>(user_addr - sizeof(LargeHeader));
        if (lhdr->magic != kLargeMagic) return 0u;
        const usize alloc_end = as<usize>(lhdr->alloc_base) + lhdr->page_count * kPageSize;
        return (alloc_end >= user_addr) ? (alloc_end - user_addr) : 0u;
    }
    const u8* page_base = reinterpret_cast<const u8*>(user_addr & ~kPageMask);
    const u64 magic = *reinterpret_cast<const u64*>(page_base);
    if (magic == kSlabMagic) {
        const auto* slab = reinterpret_cast<const SlabHeader*>(page_base);
        out_align = as<usize>(slab->slot_size);
        return as<usize>(slab->slot_size);
    }
    if (magic == kLargeMagic) {
        const auto* lhdr = reinterpret_cast<const LargeHeader*>(page_base);
        const usize alloc_end = as<usize>(lhdr->alloc_base) + lhdr->page_count * kPageSize;
        return (alloc_end >= user_addr) ? (alloc_end - user_addr) : 0u;
    }
    return 0u;
}

void* heap_realloc_impl(void*, void* ptr, usize old_size, usize new_size, usize align) noexcept {
    if (!ptr) {
        return heap_alloc_impl(nullptr, new_size, align);
    }
    if (new_size > 0u && align != 0u && !is_pow2(align)) {
        return nullptr;
    }
    {
        IrqSpinLockGuard guard(g_heap_lock);
        if (new_size == 0u) {
            heap_free_locked(ptr);
            return nullptr;
        }
        const usize eff_align = (align < kMinAllocAlign) ? kMinAllocAlign : align;
        usize cur_align = 0u;
        const usize cap = heap_usable_size_locked(ptr, cur_align);
        if (cap > 0u && new_size <= cap && eff_align <= cur_align &&
            (new_size >= old_size || new_size * 2u >= cap)) {
            return ptr; // O(1) in-place resize without allocation or copy
        }
    }
    record_no_alloc_violation();
    IrqSpinLockGuard guard(g_heap_lock);
    usize cur_align = 0u;
    const usize cap = heap_usable_size_locked(ptr, cur_align);
    void* next = heap_alloc_locked(new_size, align);
    if (!next) return nullptr;
    usize copy_n = (old_size < new_size) ? old_size : new_size;
    if (cap > 0u && cap < copy_n) copy_n = cap;
    mem_copy(next, ptr, copy_n);
    heap_free_locked(ptr);
    return next;
}

constinit Allocator g_system_alloc{
    &heap_alloc_impl,
    &heap_realloc_impl,
    &heap_free_impl,
    nullptr,
};

constinit Allocator* g_default_alloc = &g_system_alloc;
constinit OomHandler g_oom_handler = nullptr;
constinit void* g_oom_user_data = nullptr;

// Ping-pong scratch arena slab size (lazily allocated per thread or per CPU in IRQ/early boot).
constexpr usize kScratchSlotBytes = 64u * 1024u;
constexpr usize kThreadScratchSlotBytes = 32u * 1024u;

} // namespace

void freestanding_init_heap(void* base, usize size_bytes) noexcept {
    IrqSpinLockGuard guard(g_heap_lock);
    const usize raw_start = reinterpret_cast<usize>(base);
    const usize aligned_start = align_up_page(raw_start);
    if (size_bytes <= (aligned_start - raw_start) + kPageSize) return;
    const usize avail = size_bytes - (aligned_start - raw_start);
    usize pages = avail / kPageSize;
    if (pages > kMaxEarlyPages) pages = kMaxEarlyPages;
    g_early_base = reinterpret_cast<u8*>(aligned_start);
    g_early_pages = pages;
    g_early_used_pages = 0u;
    g_early_hint = 0u;
    mem_zero(g_early_bitmap, sizeof(g_early_bitmap));
    mem_zero(g_partial_slabs, sizeof(g_partial_slabs));
    mem_zero(g_full_slabs, sizeof(g_full_slabs));
    g_bound_phys_pages = nullptr;
    g_heap_total_capacity_bytes = pages * kPageSize;
    g_heap_live_bytes = 0u;
}

void freestanding_bind_page_allocator(PageBitmapAllocator& pages) noexcept {
    IrqSpinLockGuard guard(g_heap_lock);
    // Move the untouched early slab pool into canonical Higher-Half HHDM so 100% of kernel heap
    // pointers reside above kHhdmOffset once the MMU is active.
    if (mmu_is_active() && g_early_base != nullptr && g_early_used_pages == 0u) {
        const u64 raw_va = reinterpret_cast<u64>(g_early_base);
        if (raw_va < kHhdmOffset) {
            g_early_base = static_cast<u8*>(phys_to_virt(raw_va));
        }
    }
    g_bound_phys_pages = &pages;
    g_heap_total_capacity_bytes = g_early_pages * kPageSize + pages.total_pages() * kPageSize;
}

usize freestanding_heap_free_bytes() noexcept {
    IrqSpinLockGuard guard(g_heap_lock);
    if (g_heap_total_capacity_bytes >= g_heap_live_bytes) {
        return g_heap_total_capacity_bytes - g_heap_live_bytes;
    }
    return 0u;
}

} // namespace keel::bare

namespace keel {

void set_oom_handler(OomHandler handler, void* user_data) noexcept {
    bare::g_oom_handler = handler;
    bare::g_oom_user_data = user_data;
}

[[noreturn]] void handle_oom(usize size, usize align) {
    if (bare::g_oom_handler) {
        bare::g_oom_handler(size, align, bare::g_oom_user_data);
    }
    bare::console_write("[KEEL-BARE] FATAL: out of memory\n");
    bare::qemu_exit(false);
}

Allocator* system_allocator() noexcept { return &bare::g_system_alloc; }
Allocator* default_allocator() noexcept { return bare::g_default_alloc; }

void set_default_allocator(Allocator* alloc) noexcept {
    bare::g_default_alloc = alloc ? alloc : &bare::g_system_alloc;
}

void memory_trim() noexcept {}

const void* mem_rchr(const void* hay, u8 byte, usize bytes) noexcept {
    const auto* p = static_cast<const u8*>(hay);
    for (usize i = bytes; i > 0u; --i) {
        if (p[i - 1u] == byte) return p + (i - 1u);
    }
    return nullptr;
}

usize mem_find(const void* hay, usize hay_len, const void* needle, usize needle_len) noexcept {
    if (needle_len == 0u) return 0u;
    if (needle_len > hay_len) return kInvalidIndex;
    const auto* h = static_cast<const u8*>(hay);
    const auto* n = static_cast<const u8*>(needle);
    const usize limit = hay_len - needle_len;
    for (usize i = 0u; i <= limit; ++i) {
        if (h[i] == n[0] && mem_cmp(h + i, n, needle_len) == 0) {
            return i;
        }
    }
    return kInvalidIndex;
}

usize mem_rfind(const void* hay, usize hay_len, const void* needle, usize needle_len) noexcept {
    if (needle_len == 0u) return hay_len;
    if (needle_len > hay_len) return kInvalidIndex;
    const auto* h = static_cast<const u8*>(hay);
    const auto* n = static_cast<const u8*>(needle);
    for (usize i = hay_len - needle_len + 1u; i > 0u; --i) {
        const usize pos = i - 1u;
        if (h[pos] == n[0] && mem_cmp(h + pos, n, needle_len) == 0) {
            return pos;
        }
    }
    return kInvalidIndex;
}

// ============================================================================
// Arena & Scratch Arena (freestanding non-MMU slab backing for M0)
// ============================================================================

namespace {

constexpr usize kMaxEarlySlabBytes = 256u * 1024u;

void* arena_adapter_alloc(void* ctx, usize size, usize align) noexcept {
    return static_cast<Arena*>(ctx)->try_alloc(size, align);
}

void* arena_adapter_realloc(void* ctx, void* ptr, usize old_size, usize new_size, usize align) noexcept {
    return static_cast<Arena*>(ctx)->try_realloc(ptr, old_size, new_size, align);
}

void arena_adapter_free(void*, void*, usize, usize) noexcept {}

Arena** ensure_scratch_slots() noexcept {
    if (Arena** thread_slots = bare::detail::sched_current_thread_scratch_slots()) {
        for (usize i = 0u; i < 2u; ++i) {
            if (!thread_slots[i]) {
                void* mem = system_allocator()->try_alloc_bytes(sizeof(Arena), alignof(Arena));
                if (mem) {
                    thread_slots[i] = ::new (mem) Arena(bare::kThreadScratchSlotBytes, system_allocator());
                }
            }
        }
        return thread_slots;
    }
    bare::IrqGuard irq_guard;
    bare::CpuLocal& cpu = bare::current_cpu();
    for (usize i = 0u; i < 2u; ++i) {
        if (!cpu.scratch_arenas[i]) {
            void* mem = system_allocator()->try_alloc_bytes(sizeof(Arena), alignof(Arena));
            if (mem) {
                cpu.scratch_arenas[i] = ::new (mem) Arena(bare::kScratchSlotBytes, system_allocator());
            }
        }
    }
    return &cpu.scratch_arenas[0];
}

} // namespace

void Arena::init_allocator() noexcept {
    m_allocator.alloc = &arena_adapter_alloc;
    m_allocator.realloc = &arena_adapter_realloc;
    m_allocator.free = &arena_adapter_free;
    m_allocator.ctx = this;
}

Arena::Arena(usize reserve_size, Allocator* upstream) noexcept
    : m_upstream(upstream ? upstream : default_allocator()) {
    init_allocator();
    if (reserve_size > 0u) {
        const usize want = (reserve_size > kMaxEarlySlabBytes) ? kMaxEarlySlabBytes : reserve_size;
        m_base = static_cast<u8*>(m_upstream->try_alloc_bytes(want, kDefaultAlign));
        if (m_base) {
            m_reserved = want;
            m_os_reserved = want;
            m_committed = want;
        }
    }
}

Arena::~Arena() noexcept {
    release_memory();
}

Arena::Arena(Arena&& other) noexcept
    : m_base(other.m_base),
      m_offset(other.m_offset),
      m_committed(other.m_committed),
      m_reserved(other.m_reserved),
      m_os_reserved(other.m_os_reserved),
      m_slab_redzone_bytes(other.m_slab_redzone_bytes),
      m_poisoned_end(other.m_poisoned_end),
      m_last_alloc_end(other.m_last_alloc_end),
      m_overflow_used(other.m_overflow_used),
      m_guard_used(other.m_guard_used),
      m_high_water_used(other.m_high_water_used),
      m_reported_live(other.m_reported_live),
      m_dtor_head(other.m_dtor_head),
      m_overflow_head(other.m_overflow_head),
      m_diag_head(other.m_diag_head),
      m_guard_head(other.m_guard_head),
      m_upstream(other.m_upstream),
      m_has_bump_chunk(other.m_has_bump_chunk),
      m_registered_for_diag(other.m_registered_for_diag) {
    init_allocator();
    other.m_base = nullptr;
    other.m_offset = 0u;
    other.m_committed = 0u;
    other.m_reserved = 0u;
    other.m_os_reserved = 0u;
    other.m_slab_redzone_bytes = 0u;
    other.m_poisoned_end = 0u;
    other.m_last_alloc_end = 0u;
    other.m_overflow_used = 0u;
    other.m_guard_used = 0u;
    other.m_dtor_head = nullptr;
    other.m_overflow_head = nullptr;
    other.m_diag_head = nullptr;
    other.m_guard_head = nullptr;
}

Arena& Arena::operator=(Arena&& other) noexcept {
    if (this != &other) {
        release_memory();
        m_base = other.m_base;
        m_offset = other.m_offset;
        m_committed = other.m_committed;
        m_reserved = other.m_reserved;
        m_os_reserved = other.m_os_reserved;
        m_slab_redzone_bytes = other.m_slab_redzone_bytes;
        m_poisoned_end = other.m_poisoned_end;
        m_last_alloc_end = other.m_last_alloc_end;
        m_overflow_used = other.m_overflow_used;
        m_guard_used = other.m_guard_used;
        m_high_water_used = other.m_high_water_used;
        m_reported_live = other.m_reported_live;
        m_dtor_head = other.m_dtor_head;
        m_overflow_head = other.m_overflow_head;
        m_diag_head = other.m_diag_head;
        m_guard_head = other.m_guard_head;
        m_upstream = other.m_upstream;
        m_has_bump_chunk = other.m_has_bump_chunk;
        m_registered_for_diag = other.m_registered_for_diag;
        init_allocator();
        other.m_base = nullptr;
        other.m_offset = 0u;
        other.m_committed = 0u;
        other.m_reserved = 0u;
        other.m_os_reserved = 0u;
        other.m_overflow_used = 0u;
        other.m_dtor_head = nullptr;
        other.m_overflow_head = nullptr;
    }
    return *this;
}

void Arena::run_destructors_from(usize offset) noexcept {
    while (m_dtor_head && m_dtor_head->offset >= offset) {
        DtorNode* node = m_dtor_head;
        m_dtor_head = node->next;
        if (node->destroy) {
            node->destroy(node->obj);
        }
    }
}

void Arena::free_overflow_from(usize offset) noexcept {
    while (m_overflow_head && m_overflow_head->birth_mark() >= offset) {
        OverflowBlock* blk = m_overflow_head;
        m_overflow_head = blk->prev;
        m_overflow_used = blk->birth_overflow_used;
        if (m_upstream && blk->data) {
            m_upstream->free_bytes(blk->data, blk->alloc_bytes, blk->alloc_align);
        }
        if (m_upstream) {
            m_upstream->free_bytes(blk, sizeof(OverflowBlock), alignof(OverflowBlock));
        }
    }
}

void* Arena::alloc_overflow(usize size, usize align) noexcept {
    if (!m_upstream) return nullptr;
    const usize eff_align = (align < kDefaultAlign) ? kDefaultAlign : align;
    const usize chunk_bytes = (size > 16384u) ? size : 16384u;
    void* data = m_upstream->try_alloc_bytes(chunk_bytes, eff_align);
    if (!data) return nullptr;
    void* blk_mem = m_upstream->try_alloc_bytes(sizeof(OverflowBlock), alignof(OverflowBlock));
    if (!blk_mem) {
        m_upstream->free_bytes(data, chunk_bytes, eff_align);
        return nullptr;
    }
    auto* blk = ::new (blk_mem) OverflowBlock{};
    blk->prev = m_overflow_head;
    blk->data = static_cast<u8*>(data);
    blk->chunk_used = size;
    blk->chunk_cap = chunk_bytes;
    blk->birth_slab_logical = m_offset;
    blk->birth_overflow_used = m_overflow_used;
    blk->alloc_bytes = chunk_bytes;
    blk->alloc_align = eff_align;
    m_overflow_head = blk;
    m_overflow_used += size;
    return data;
}

void* Arena::try_alloc(usize size, usize align) noexcept {
    if (size == 0u) return nullptr;
    const usize eff_align = (align == 0u) ? 1u : align;
    // Fast path: bump inside slab.
    if (m_base && m_offset <= m_committed) {
        const usize base_addr = reinterpret_cast<usize>(m_base);
        usize aligned_addr = 0u;
        if (bare::try_align_up(base_addr + m_offset, eff_align, aligned_addr)) {
            const usize pad_off = aligned_addr - base_addr;
            if (pad_off <= m_committed && size <= m_committed - pad_off) {
                const usize new_off = pad_off + size;
                m_offset = new_off;
                m_last_alloc_end = new_off;
                return reinterpret_cast<void*>(aligned_addr);
            }
        }
    }
    return alloc_overflow(size, eff_align);
}

void* Arena::alloc(usize size, usize align) {
    void* p = try_alloc(size, align);
    if (!p && size > 0u) {
        handle_oom(size, align);
    }
    return p;
}

bool Arena::try_extend(void* ptr, usize old_size, usize new_size) noexcept {
    if (!m_base || !ptr || new_size < old_size) return false;
    const usize ptr_off = reinterpret_cast<usize>(ptr) - reinterpret_cast<usize>(m_base);
    if (ptr_off + old_size != m_last_alloc_end) return false;
    const usize new_end = ptr_off + new_size;
    if (new_end > m_committed) return false;
    m_offset = new_end;
    m_last_alloc_end = new_end;
    return true;
}

void* Arena::try_realloc(void* ptr, usize old_size, usize new_size, usize align) noexcept {
    if (!ptr) return try_alloc(new_size, align);
    if (new_size == 0u) return nullptr;
    if (new_size <= old_size) return ptr;
    if (try_extend(ptr, old_size, new_size)) return ptr;
    void* next = try_alloc(new_size, align);
    if (!next) return nullptr;
    mem_copy(next, ptr, old_size);
    return next;
}

void* Arena::realloc(void* ptr, usize old_size, usize new_size, usize align) {
    void* p = try_realloc(ptr, old_size, new_size, align);
    if (!p && new_size > 0u) {
        handle_oom(new_size, align);
    }
    return p;
}

void Arena::reset() noexcept {
    rewind_to(0u);
}

void Arena::rewind_to(usize offset) noexcept {
    run_destructors_from(offset);
    free_overflow_from(offset);
    if (offset <= m_offset) {
        m_offset = offset;
        m_last_alloc_end = offset;
    }
}

void Arena::release_memory() noexcept {
    run_destructors_from(0u);
    free_overflow_from(0u);
    if (m_base && m_upstream) {
        m_upstream->free_bytes(m_base, m_os_reserved, kDefaultAlign);
    }
    m_base = nullptr;
    m_offset = 0u;
    m_committed = 0u;
    m_reserved = 0u;
    m_os_reserved = 0u;
    m_last_alloc_end = 0u;
}

bool Arena::validate() const noexcept { return true; }

ArenaTemp get_scratch(Arena* const* conflicts, usize conflict_count) noexcept {
    Arena** slots = ensure_scratch_slots();
    if (!slots || !slots[0] || !slots[1]) {
        return ArenaTemp{};
    }
    auto check_conflict = [&](const Arena* candidate) noexcept {
        if (!conflicts) return false;
        for (usize i = 0u; i < conflict_count; ++i) {
            if (conflicts[i] == candidate) return true;
        }
        return false;
    };
    Arena* chosen = slots[0];
    if (check_conflict(chosen)) {
        chosen = slots[1];
    }
    return chosen->begin_temp();
}

ArenaTemp get_scratch(const Allocator* conflict_alloc) noexcept {
    Arena** slots = ensure_scratch_slots();
    if (!slots) {
        return ArenaTemp{};
    }
    Arena* chosen = slots[0];
    if (conflict_alloc && chosen && chosen->allocator() == conflict_alloc) {
        chosen = slots[1];
    }
    return chosen ? chosen->begin_temp() : ArenaTemp{};
}

// ============================================================================
// StackTrace & Console I/O (forwards straight to arch console_write)
// ============================================================================

u32 capture_stack_trace(MutArrayRef<void*>, u32) noexcept { return 0u; }
StackTrace capture_stack_trace(u32) noexcept { return StackTrace{}; }
void format_stack_trace(ArrayRef<void* const>, FunctionRef<void(StringRef)>) noexcept {}

NoAllocScope::NoAllocScope(bool enabled) noexcept : m_enabled(enabled) {
    if (!m_enabled) return;
    bare::IrqSpinLockGuard guard(bare::g_no_alloc_lock);
    const usize owner = bare::current_no_alloc_owner();
    usize free_idx = bare::kMaxNoAllocSlots;
    for (usize i = 0u; i < bare::kMaxNoAllocSlots; ++i) {
        if (bare::g_no_alloc_slots[i].owner == owner) {
            m_start_violations = bare::g_no_alloc_slots[i].violations;
            ++bare::g_no_alloc_slots[i].depth;
            return;
        }
        if (free_idx == bare::kMaxNoAllocSlots && bare::g_no_alloc_slots[i].depth == 0u) {
            free_idx = i;
        }
    }
    if (free_idx < bare::kMaxNoAllocSlots) {
        bare::g_no_alloc_slots[free_idx] = bare::NoAllocSlot{owner, 1u, 0u};
        m_start_violations = 0u;
    } else {
        m_enabled = false;
    }
}

NoAllocScope::~NoAllocScope() noexcept {
    if (!m_enabled) return;
    bare::IrqSpinLockGuard guard(bare::g_no_alloc_lock);
    const usize owner = bare::current_no_alloc_owner();
    for (usize i = 0u; i < bare::kMaxNoAllocSlots; ++i) {
        if (bare::g_no_alloc_slots[i].owner == owner && bare::g_no_alloc_slots[i].depth > 0u) {
            --bare::g_no_alloc_slots[i].depth;
            if (bare::g_no_alloc_slots[i].depth == 0u) {
                bare::g_no_alloc_slots[i].owner = 0u;
                bare::g_no_alloc_slots[i].violations = 0u;
            }
            return;
        }
    }
}

bool NoAllocScope::is_active() noexcept {
    bare::IrqSpinLockGuard guard(bare::g_no_alloc_lock);
    const usize owner = bare::current_no_alloc_owner();
    for (usize i = 0u; i < bare::kMaxNoAllocSlots; ++i) {
        if (bare::g_no_alloc_slots[i].owner == owner && bare::g_no_alloc_slots[i].depth > 0u) {
            return true;
        }
    }
    return false;
}

u32 NoAllocScope::violations() const noexcept {
    if (!m_enabled) return 0u;
    bare::IrqSpinLockGuard guard(bare::g_no_alloc_lock);
    const usize owner = bare::current_no_alloc_owner();
    for (usize i = 0u; i < bare::kMaxNoAllocSlots; ++i) {
        if (bare::g_no_alloc_slots[i].owner == owner && bare::g_no_alloc_slots[i].depth > 0u) {
            return bare::g_no_alloc_slots[i].violations - m_start_violations;
        }
    }
    return 0u;
}

Result<usize> stdin_read(MutByteRef) noexcept { return Error{ErrorCode::NotSupported, 0}; }
void stdout_write(StringRef str) noexcept {
    bare::IrqSpinLockGuard guard(bare::g_console_lock);
    bare::console_write(str);
}
void stderr_write(StringRef str) noexcept {
    bare::IrqSpinLockGuard guard(bare::g_console_lock);
    bare::console_write(str);
}
void stdout_flush() noexcept {}
void stderr_flush() noexcept {}
bool is_tty(StdStream) noexcept { return true; }
Optional<TerminalSize> terminal_size(StdStream) noexcept { return kNullOpt; }
bool terminal_enable_ansi() noexcept { return false; }

Error os_random_bytes(MutArrayRef<u8> out) noexcept {
    return bare::hw_random_bytes(MutByteRef(out.data(), out.size()));
}

Result<u64> os_random_u64() noexcept {
    u64 v = 0u;
    const Error err = bare::hw_random_bytes(MutByteRef(reinterpret_cast<u8*>(&v), sizeof(v)));
    if (err.is_err()) return err;
    return v;
}

Result<u32> os_random_u32() noexcept {
    u32 v = 0u;
    const Error err = bare::hw_random_bytes(MutByteRef(reinterpret_cast<u8*>(&v), sizeof(v)));
    if (err.is_err()) return err;
    return v;
}

Optional<FixedString<32>> sys_ui_locale_bcp47() noexcept {
    return kNullOpt;
}

} // namespace keel
