#include "keel/bare/tls.h"
#include "keel/bare/cpu.h"
#include "keel/memory.h"

#if defined(KEEL_FREESTANDING)

#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
extern "C" {
extern keel::u8 __tdata_start[];
extern keel::u8 __tdata_end[];
extern keel::u8 __tbss_end[];
}
#elif defined(__x86_64__)
extern "C" {
extern keel::u8 g_keel_tls_start;
extern keel::u8 g_keel_tls_end;
void __dyn_tls_on_demand_init() noexcept;
}
#endif

namespace keel::bare {

namespace {

constexpr usize kTcbHeaderBytes = 64u;
constexpr usize kTlsAlign = 64u;
constexpr usize kEarlyBspTlsBytes = 4096u;
constexpr usize kInlineTlsDtors = 8u;

// Non-zero TLS anchor guarantees non-empty 64-byte-aligned .tdata/.tls$ section across linkers.
alignas(kTlsAlign) thread_local u64 g_tls_anchor = 0x4B45454C544C5331ULL;

struct TlsDtorEntry {
    TlsDtorArgFn fn_arg = nullptr;
    void* obj = nullptr;
    TlsDtorNoArgFn fn_noarg = nullptr;
};

struct TlsDtorOverflowNode {
    TlsDtorEntry entry{};
    TlsDtorOverflowNode* prev = nullptr;
};

// Strictly POD/trivially-destructible so touching it never recurses into __cxa_thread_atexit/__tlregdtor.
struct TlsDtorList {
    TlsDtorEntry inline_entries[kInlineTlsDtors]{};
    usize inline_count = 0u;
    TlsDtorOverflowNode* overflow_head = nullptr;
};

thread_local TlsDtorList g_tls_dtors{};

alignas(kTlsAlign) u8 g_early_bsp_tls_buf[kEarlyBspTlsBytes]{};
constinit TlsBlock g_bsp_tls_block{};

#if defined(__x86_64__)
void wrmsr_fs_base(u64 val) noexcept {
    const u32 lo = as<u32>(val & 0xFFFFFFFFULL);
    const u32 hi = as<u32>(val >> 32);
    asm volatile("wrmsr" : : "c"(0xC0000100u), "a"(lo), "d"(hi) : "memory");
}
#endif

void query_tls_template(const u8*& out_src, usize& out_copy_bytes, usize& out_total_bytes) noexcept {
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
    out_src = __tdata_start;
    out_copy_bytes = as<usize>(__tdata_end - __tdata_start);
    const usize span = as<usize>(__tbss_end - __tdata_start);
    const usize aligned_span = (span + (kTlsAlign - 1u)) & ~(kTlsAlign - 1u);
    out_total_bytes = kTcbHeaderBytes + aligned_span;
#elif defined(__x86_64__)
    out_src = &g_keel_tls_start;
    const usize raw_span = as<usize>(&g_keel_tls_end - &g_keel_tls_start) + 1u;
    out_copy_bytes = raw_span;
    const usize aligned_span = (raw_span + (kTlsAlign - 1u)) & ~(kTlsAlign - 1u);
    out_total_bytes = kTcbHeaderBytes + aligned_span;
#else
    out_src = nullptr;
    out_copy_bytes = 0u;
    out_total_bytes = kTcbHeaderBytes;
#endif
}

void init_tls_memory(u8* mem, const u8* tmpl, usize copy_bytes, usize total_bytes, TlsBlock& out) noexcept {
    mem_zero(mem, total_bytes);
    u8* data_base = mem + kTcbHeaderBytes;
    if (tmpl && copy_bytes > 0u) {
        mem_copy(data_base, tmpl, copy_bytes);
    }
#if defined(__x86_64__)
    auto** tls_array = reinterpret_cast<void**>(mem);
    tls_array[0] = data_base;
    tls_array[1] = data_base;
#endif
    out.alloc_bytes = total_bytes;
    out.alloc_align = kTlsAlign;
#if defined(__riscv) || defined(__loongarch__)
    // RISC-V and LoongArch ELF TLS Variant I address `%tprel`/`%le_*` directly from `tp = data_base`.
    out.arch_tcb = data_base;
#else
    out.arch_tcb = mem;
#endif
}

} // namespace

Error tls_init_early_bsp() noexcept {
    const u8* tmpl = nullptr;
    usize copy_bytes = 0u;
    usize total_bytes = 0u;
    query_tls_template(tmpl, copy_bytes, total_bytes);

    TlsBlock blk{};
    if (total_bytes <= kEarlyBspTlsBytes) {
        blk.raw_mem = nullptr; // Static early buffer; never freed.
        init_tls_memory(g_early_bsp_tls_buf, tmpl, copy_bytes, total_bytes, blk);
    } else {
        auto res = tls_alloc_block(system_allocator());
        if (res.is_err()) {
            return res.error();
        }
        blk = res.value();
    }

    g_bsp_tls_block = blk;
    tls_activate(g_bsp_tls_block);
    // Sanity check keeps g_tls_anchor referenced so linkers always preserve TLS sections.
    if (g_tls_anchor != 0x4B45454C544C5331ULL) {
        return Error{ErrorCode::InvalidData, 0};
    }
    return Error::ok();
}

TlsBlock tls_bsp_block() noexcept {
    return g_bsp_tls_block;
}

Result<TlsBlock> tls_alloc_block(Allocator* alloc) noexcept {
    Allocator* a = alloc ? alloc : system_allocator();
    const u8* tmpl = nullptr;
    usize copy_bytes = 0u;
    usize total_bytes = 0u;
    query_tls_template(tmpl, copy_bytes, total_bytes);

    void* mem = a->try_alloc_bytes(total_bytes, kTlsAlign);
    if (!mem) {
        return Error{ErrorCode::OutOfRange, 0};
    }

    TlsBlock blk{};
    blk.raw_mem = mem;
    init_tls_memory(static_cast<u8*>(mem), tmpl, copy_bytes, total_bytes, blk);
    return blk;
}

void tls_free_block(TlsBlock& blk, Allocator* alloc) noexcept {
    if (blk.raw_mem) {
        Allocator* a = alloc ? alloc : system_allocator();
        a->free_bytes(blk.raw_mem, blk.alloc_bytes, blk.alloc_align);
    }
    blk = TlsBlock{};
}

void tls_activate(const TlsBlock& blk) noexcept {
    if (!blk.arch_tcb) return;
    current_cpu().kernel_tls_tcb = reinterpret_cast<u64>(blk.arch_tcb);
#if defined(__aarch64__)
    asm volatile("msr tpidr_el0, %0" : : "r"(blk.arch_tcb) : "memory");
#elif defined(__x86_64__)
    current_cpu().x86_tls_array = static_cast<void**>(blk.arch_tcb);
    wrmsr_fs_base(reinterpret_cast<u64>(blk.arch_tcb));
#elif defined(__riscv)
    asm volatile("mv tp, %0" : : "r"(blk.arch_tcb) : "memory");
#elif defined(__loongarch__)
    asm volatile("move $tp, %0" : : "r"(blk.arch_tcb) : "memory");
#endif
}

Error tls_register_dtor(TlsDtorArgFn fn_arg, void* obj, TlsDtorNoArgFn fn_noarg) noexcept {
    if (!fn_arg && !fn_noarg) {
        return Error::ok();
    }
    TlsDtorList& list = g_tls_dtors;
    if (list.inline_count < kInlineTlsDtors) {
        list.inline_entries[list.inline_count++] = TlsDtorEntry{fn_arg, obj, fn_noarg};
        return Error::ok();
    }
    Allocator* a = system_allocator();
    void* mem = a->try_alloc_bytes(sizeof(TlsDtorOverflowNode), alignof(TlsDtorOverflowNode));
    if (!mem) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    auto* node = ::new (mem) TlsDtorOverflowNode{TlsDtorEntry{fn_arg, obj, fn_noarg}, list.overflow_head};
    list.overflow_head = node;
    return Error::ok();
}

void tls_run_current_thread_inits() noexcept {
#if defined(__x86_64__)
    __dyn_tls_on_demand_init();
#endif
}

void tls_run_current_thread_dtors() noexcept {
    TlsDtorList& list = g_tls_dtors;
    // Loop in case a destructor registers additional TLS destructors during teardown.
    while (list.overflow_head != nullptr || list.inline_count > 0u) {
        while (list.overflow_head != nullptr) {
            TlsDtorOverflowNode* node = list.overflow_head;
            list.overflow_head = node->prev;
            const TlsDtorEntry e = node->entry;
            system_allocator()->free_bytes(node, sizeof(TlsDtorOverflowNode), alignof(TlsDtorOverflowNode));
            if (e.fn_arg) {
                e.fn_arg(e.obj);
            } else if (e.fn_noarg) {
                e.fn_noarg();
            }
        }
        while (list.inline_count > 0u) {
            const TlsDtorEntry e = list.inline_entries[--list.inline_count];
            if (e.fn_arg) {
                e.fn_arg(e.obj);
            } else if (e.fn_noarg) {
                e.fn_noarg();
            }
        }
    }
}

} // namespace keel::bare

#else // !KEEL_FREESTANDING

namespace keel::bare {

Error tls_init_early_bsp() noexcept { return Error::ok(); }
TlsBlock tls_bsp_block() noexcept { return TlsBlock{}; }
Result<TlsBlock> tls_alloc_block(Allocator*) noexcept { return TlsBlock{}; }
void tls_free_block(TlsBlock& blk, Allocator*) noexcept { blk = TlsBlock{}; }
void tls_activate(const TlsBlock&) noexcept {}
Error tls_register_dtor(TlsDtorArgFn, void*, TlsDtorNoArgFn) noexcept { return Error::ok(); }
void tls_run_current_thread_inits() noexcept {}
void tls_run_current_thread_dtors() noexcept {}

} // namespace keel::bare

#endif // KEEL_FREESTANDING
