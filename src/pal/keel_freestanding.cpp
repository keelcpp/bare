#include "keel/arena.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/random.h"
#include "keel/bare/sched.h"
#include "keel/bare/spinlock.h"
#include "keel/core.h"
#include "keel/io.h"
#include "keel/memory.h"
#include "keel/memory_diag.h"
#include "keel/os_random.h"

namespace keel::bare {

namespace {

constexpr usize kHeapMagic = 0x4B45454C42415245ULL; // "KEELBARE"
constexpr usize kMinAllocAlign = alignof(std::max_align_t);

struct FreeBlock {
    usize size = 0u;
    FreeBlock* next = nullptr;
};

struct AllocHeader {
    usize magic = 0u;
    usize raw_offset = 0u; // Byte offset from `raw_addr` to this header
    usize raw_size = 0u;
    usize user_size = 0u;
};

u8* g_heap_base = nullptr;
usize g_heap_size = 0u;
FreeBlock* g_free_list = nullptr;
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

void insert_free_block(u8* raw_ptr, usize raw_size) noexcept {
    if (!raw_ptr || raw_size < sizeof(FreeBlock)) return;
    auto* blk = ::new (raw_ptr) FreeBlock{raw_size, nullptr};
    FreeBlock* prev = nullptr;
    FreeBlock* cur = g_free_list;
    while (cur && reinterpret_cast<usize>(cur) < reinterpret_cast<usize>(blk)) {
        prev = cur;
        cur = cur->next;
    }
    blk->next = cur;
    if (prev) {
        prev->next = blk;
    } else {
        g_free_list = blk;
    }
    // Coalesce with next block if adjacent.
    if (blk->next && (reinterpret_cast<u8*>(blk) + blk->size == reinterpret_cast<u8*>(blk->next))) {
        blk->size += blk->next->size;
        blk->next = blk->next->next;
    }
    // Coalesce with previous block if adjacent.
    if (prev && (reinterpret_cast<u8*>(prev) + prev->size == reinterpret_cast<u8*>(blk))) {
        prev->size += blk->size;
        prev->next = blk->next;
    }
}

void* heap_alloc_locked(usize size, usize align) noexcept {
    if (!g_free_list || size == 0u) return nullptr;
    if (align != 0u && !is_pow2(align)) return nullptr;
    const usize eff_align = (align < kMinAllocAlign) ? kMinAllocAlign : align;
    usize hdr_space = 0u;
    if (!try_align_up(sizeof(AllocHeader), alignof(AllocHeader), hdr_space)) {
        return nullptr;
    }

    FreeBlock* prev = nullptr;
    FreeBlock* cur = g_free_list;
    while (cur) {
        const usize blk_start = reinterpret_cast<usize>(cur);
        if (cur->size > Limits<usize>::kMax - blk_start) {
            break;
        }
        const usize blk_end = blk_start + cur->size;
        if (hdr_space > cur->size) {
            prev = cur;
            cur = cur->next;
            continue;
        }
        usize user_addr = 0u;
        if (!try_align_up(blk_start + hdr_space, eff_align, user_addr) || user_addr > blk_end) {
            prev = cur;
            cur = cur->next;
            continue;
        }
        if (size <= blk_end - user_addr) {
            const usize hdr_addr = user_addr - sizeof(AllocHeader);
            usize used_end = blk_end;
            if (!try_align_up(user_addr + size, alignof(FreeBlock), used_end) || used_end > blk_end) {
                used_end = blk_end;
            }
            const usize tail_size = blk_end - used_end;
            FreeBlock* next = cur->next;
            if (prev) {
                prev->next = next;
            } else {
                g_free_list = next;
            }
            if (tail_size >= sizeof(FreeBlock)) {
                insert_free_block(reinterpret_cast<u8*>(used_end), tail_size);
            }
            const usize raw_size = (tail_size >= sizeof(FreeBlock)) ? (used_end - blk_start) : cur->size;
            auto* hdr = ::new (reinterpret_cast<void*>(hdr_addr)) AllocHeader{
                kHeapMagic,
                hdr_addr - blk_start,
                raw_size,
                size,
            };
            keel::discard(hdr);
            return reinterpret_cast<void*>(user_addr);
        }
        prev = cur;
        cur = cur->next;
    }
    return nullptr;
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
    auto* hdr = reinterpret_cast<AllocHeader*>(user_addr - sizeof(AllocHeader));
    if (hdr->magic != kHeapMagic) return;
    hdr->magic = 0u;
    u8* raw_ptr = reinterpret_cast<u8*>(reinterpret_cast<usize>(hdr) - hdr->raw_offset);
    insert_free_block(raw_ptr, hdr->raw_size);
}

void heap_free_impl(void*, void* ptr, usize /*size*/, usize /*align*/) noexcept {
    if (!ptr) return;
    IrqSpinLockGuard guard(g_heap_lock);
    heap_free_locked(ptr);
}

void* heap_realloc_impl(void*, void* ptr, usize old_size, usize new_size, usize align) noexcept {
    if (new_size > 0u) {
        record_no_alloc_violation();
    }
    IrqSpinLockGuard guard(g_heap_lock);
    if (!ptr) return heap_alloc_locked(new_size, align);
    if (new_size == 0u) {
        heap_free_locked(ptr);
        return nullptr;
    }
    void* next = heap_alloc_locked(new_size, align);
    if (!next) return nullptr;
    const usize copy_n = (old_size < new_size) ? old_size : new_size;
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
    usize aligned_start = 0u;
    if (!try_align_up(raw_start, alignof(FreeBlock), aligned_start)) return;
    if (size_bytes <= (aligned_start - raw_start) + sizeof(FreeBlock)) return;
    g_heap_base = reinterpret_cast<u8*>(aligned_start);
    g_heap_size = size_bytes - (aligned_start - raw_start);
    g_free_list = nullptr;
    insert_free_block(g_heap_base, g_heap_size);
}

usize freestanding_heap_free_bytes() noexcept {
    IrqSpinLockGuard guard(g_heap_lock);
    usize total = 0u;
    FreeBlock* cur = g_free_list;
    while (cur) {
        total += cur->size;
        cur = cur->next;
    }
    return total;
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

} // namespace keel
