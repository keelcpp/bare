#include "keel/bare/kmod.h"
#include "keel/bare/arch.h"
#include "keel/bare/elf.h"
#include "keel/bare/mmu.h"
#include "keel/bare/sched.h"
#include "keel/bare/spinlock.h"
#include "keel/fs.h"
#include "keel/time.h"

namespace keel::bare {

namespace {

constexpr u8 kKmodSigMagic[8] = {'K', 'M', 'O', 'D', 'S', 'I', 'G', '1'};
constexpr usize kMaxKernelSymbols = 64u;

struct TrustedKeySlot {
    bool used = false;
    u32 key_id = 0u;
    StaticArray<u8, 32> pub_key{};
};

struct KernelSymEntry {
    bool used = false;
    FixedString<48> name{};
    void* addr = nullptr;
};

constinit IrqSpinLock g_keyring_lock{};
constinit KmodEd25519VerifyFn g_verify_fn = nullptr;
constinit TrustedKeySlot g_trusted_keys[kKmodMaxTrustedKeys]{};

constinit IrqSpinLock g_ksym_lock{};
constinit KernelSymEntry g_kernel_syms[kMaxKernelSymbols]{};

[[nodiscard]] u32 read_le32_k(const u8* p) noexcept {
    return as<u32>(p[0]) | (as<u32>(p[1]) << 8u) | (as<u32>(p[2]) << 16u) | (as<u32>(p[3]) << 24u);
}

[[nodiscard]] u64 read_le64_k(const u8* p) noexcept {
    return as<u64>(read_le32_k(p)) | (as<u64>(read_le32_k(p + 4u)) << 32u);
}

void write_le32_k(u8* p, u32 v) noexcept {
    p[0] = as<u8>(v & 0xFFu);
    p[1] = as<u8>((v >> 8u) & 0xFFu);
    p[2] = as<u8>((v >> 16u) & 0xFFu);
    p[3] = as<u8>((v >> 24u) & 0xFFu);
}

void write_le64_k(u8* p, u64 v) noexcept {
    write_le32_k(p, as<u32>(v & 0xFFFFFFFFULL));
    write_le32_k(p + 4u, as<u32>(v >> 32u));
}

} // namespace

void kmod_set_ed25519_verifier(KmodEd25519VerifyFn verify_fn) noexcept {
    IrqSpinLockGuard guard(g_keyring_lock);
    g_verify_fn = verify_fn;
}

Error kmod_add_trusted_key(u32 key_id, const StaticArray<u8, 32>& pub_key) noexcept {
    IrqSpinLockGuard guard(g_keyring_lock);
    for (usize i = 0u; i < kKmodMaxTrustedKeys; ++i) {
        if (g_trusted_keys[i].used && g_trusted_keys[i].key_id == key_id) {
            g_trusted_keys[i].pub_key = pub_key;
            return Error::ok();
        }
    }
    for (usize i = 0u; i < kKmodMaxTrustedKeys; ++i) {
        if (!g_trusted_keys[i].used) {
            g_trusted_keys[i].used = true;
            g_trusted_keys[i].key_id = key_id;
            g_trusted_keys[i].pub_key = pub_key;
            return Error::ok();
        }
    }
    return Error{ErrorCode::Overflow, 0};
}

void kmod_clear_trusted_keys() noexcept {
    IrqSpinLockGuard guard(g_keyring_lock);
    for (usize i = 0u; i < kKmodMaxTrustedKeys; ++i) {
        g_trusted_keys[i].used = false;
        g_trusted_keys[i].key_id = 0u;
        g_trusted_keys[i].pub_key.fill(0u);
    }
}

Result<ByteRef> kmod_verify_signed_image(ByteRef signed_blob) noexcept {
    if (signed_blob.size() < kKmodSigTrailerBytes) {
        return Error{ErrorCode::VerificationFailed, 0};
    }
    const usize payload_len = signed_blob.size() - kKmodSigTrailerBytes;
    const u8* trailer = signed_blob.data() + payload_len;
    if (mem_cmp(trailer + 80u, kKmodSigMagic, sizeof(kKmodSigMagic)) != 0) {
        return Error{ErrorCode::VerificationFailed, 0};
    }
    const u64 elf_size = read_le64_k(trailer + 0u);
    const u32 key_id = read_le32_k(trailer + 8u);
    const u32 alg = read_le32_k(trailer + 12u);
    if (elf_size != as<u64>(payload_len) || alg != kKmodSigAlgEd25519 || payload_len < sizeof(Elf64Ehdr)) {
        return Error{ErrorCode::VerificationFailed, 0};
    }

    StaticArray<u8, 64> sig{};
    mem_copy(sig.data(), trailer + 16u, 64u);

    KmodEd25519VerifyFn vfn = nullptr;
    StaticArray<u8, 32> pub{};
    bool key_found = false;
    {
        IrqSpinLockGuard guard(g_keyring_lock);
        vfn = g_verify_fn;
        for (usize i = 0u; i < kKmodMaxTrustedKeys; ++i) {
            if (g_trusted_keys[i].used && g_trusted_keys[i].key_id == key_id) {
                pub = g_trusted_keys[i].pub_key;
                key_found = true;
                break;
            }
        }
    }
    if (!vfn || !key_found) {
        return Error{ErrorCode::VerificationFailed, 0};
    }
    // Signature covers the raw ELF payload bytes (`payload_len`).
    if (!vfn(pub, ByteRef(signed_blob.data(), payload_len), sig)) {
        return Error{ErrorCode::VerificationFailed, 0};
    }
    return ByteRef(signed_blob.data(), payload_len);
}

Result<Array<u8>> kmod_sign_image_with(ByteRef raw_elf,
                                       u32 key_id,
                                       KmodEd25519SignFn sign_fn,
                                       const StaticArray<u8, 32>& secret_seed,
                                       Allocator* alloc) {
    if (!sign_fn || raw_elf.size() < sizeof(Elf64Ehdr)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    StaticArray<u8, 64> sig{};
    sign_fn(secret_seed, raw_elf, sig);

    Allocator* a = alloc ? alloc : default_allocator();
    Array<u8> out(a);
    out.resize(raw_elf.size() + kKmodSigTrailerBytes);
    mem_copy(out.data(), raw_elf.data(), raw_elf.size());
    u8* trailer = out.data() + raw_elf.size();
    write_le64_k(trailer + 0u, as<u64>(raw_elf.size()));
    write_le32_k(trailer + 8u, key_id);
    write_le32_k(trailer + 12u, kKmodSigAlgEd25519);
    mem_copy(trailer + 16u, sig.data(), 64u);
    mem_copy(trailer + 80u, kKmodSigMagic, sizeof(kKmodSigMagic));
    return out;
}

Error kmod_register_symbol(StringRef name, void* addr) noexcept {
    if (name.empty() || !addr) return Error{ErrorCode::InvalidArgument, 0};
    IrqSpinLockGuard guard(g_ksym_lock);
    for (usize i = 0u; i < kMaxKernelSymbols; ++i) {
        if (g_kernel_syms[i].used && g_kernel_syms[i].name.as_ref() == name) {
            g_kernel_syms[i].addr = addr;
            return Error::ok();
        }
    }
    for (usize i = 0u; i < kMaxKernelSymbols; ++i) {
        if (!g_kernel_syms[i].used) {
            g_kernel_syms[i].used = true;
            g_kernel_syms[i].name.assign(name);
            g_kernel_syms[i].addr = addr;
            return Error::ok();
        }
    }
    return Error{ErrorCode::Overflow, 0};
}

void* kmod_find_kernel_symbol(StringRef name) noexcept {
    IrqSpinLockGuard guard(g_ksym_lock);
    for (usize i = 0u; i < kMaxKernelSymbols; ++i) {
        if (g_kernel_syms[i].used && g_kernel_syms[i].name.as_ref() == name) {
            return g_kernel_syms[i].addr;
        }
    }
    return nullptr;
}

#if defined(KEEL_FREESTANDING)

namespace {

using KmodInitFiniFn = void (KEEL_BARE_KMOD_ABI*)();
using KmodDtorFn = void (KEEL_BARE_KMOD_ABI*)(void*);

struct KmodAtexitEntry {
    KmodDtorFn fn = nullptr;
    void* arg = nullptr;
};

struct LoadedModule {
    bool used = false;
    bool is_global = false;
    FixedString<96> path{};
    u64 vm_base = 0u;
    usize vm_total_pages = 0u;
    KmodVmLayout layout{};
    Elf64ParsedImage img{};
    u64 load_bias = 0u;
    u32 ref_count = 1u;
    u64* mapped_phys_pages = nullptr;
    usize mapped_page_count = 0u;
    StaticArray<KmodAtexitEntry, 16> atexit_entries{};
    usize atexit_count = 0u;
};

constexpr usize kMaxLoadedModules = 16u;
constinit PageBitmapAllocator* g_kmod_pages = nullptr;
constinit Atomic<u64> g_kmod_lifecycle_mu{0u};
constinit IrqSpinLock g_kmod_list_lock{};
constinit LoadedModule g_modules[kMaxLoadedModules]{};
constinit LoadedModule* g_initializing_mod = nullptr;

struct KmodLifecycleGuard {
    KmodLifecycleGuard() noexcept { detail::bare_mutex_lock(g_kmod_lifecycle_mu); }
    ~KmodLifecycleGuard() noexcept { detail::bare_mutex_unlock(g_kmod_lifecycle_mu); }
    KmodLifecycleGuard(const KmodLifecycleGuard&) = delete;
    KmodLifecycleGuard& operator=(const KmodLifecycleGuard&) = delete;
};

// Built-in kernel export wrappers using KEEL_BARE_KMOD_ABI (sysv_abi on x86_64).
KEEL_BARE_KMOD_ABI void kmod_exp_console_write(const char* ptr, usize len) noexcept {
    if (ptr && len > 0u) {
        console_write(StringRef(ptr, len));
    }
}

KEEL_BARE_KMOD_ABI void* kmod_exp_alloc(usize size, usize align) noexcept {
    return default_allocator()->try_alloc_bytes(size, align);
}

KEEL_BARE_KMOD_ABI void kmod_exp_free(void* ptr, usize size, usize align) noexcept {
    if (ptr && size > 0u) {
        default_allocator()->free_bytes(ptr, size, align);
    }
}

KEEL_BARE_KMOD_ABI u64 kmod_exp_monotonic_ns() noexcept {
    return monotonic_ns();
}

KEEL_BARE_KMOD_ABI void* kmod_exp_memcpy(void* dst, const void* src, usize n) noexcept {
    mem_copy(dst, src, n);
    return dst;
}

KEEL_BARE_KMOD_ABI void* kmod_exp_memmove(void* dst, const void* src, usize n) noexcept {
    mem_move(dst, src, n);
    return dst;
}

KEEL_BARE_KMOD_ABI void* kmod_exp_memset(void* dst, i32 val, usize n) noexcept {
    mem_set(dst, val, n);
    return dst;
}

KEEL_BARE_KMOD_ABI i32 kmod_exp_memcmp(const void* a, const void* b, usize n) noexcept {
    return mem_cmp(a, b, n);
}

KEEL_BARE_KMOD_ABI usize kmod_exp_strlen(const char* s) noexcept {
    if (!s) return 0u;
    usize len = 0u;
    while (s[len] != '\0') ++len;
    return len;
}

template <typename Fn>
[[nodiscard]] void* fn_to_void(Fn fn) noexcept {
    void* out = nullptr;
    mem_copy(&out, &fn, sizeof(out));
    return out;
}

KEEL_BARE_KMOD_ABI i32 kmod_exp_cxa_atexit(KmodDtorFn dtor, void* arg, void* dso_handle) noexcept {
    if (!dtor) return -1;
    const u64 dso_va = as<u64>(reinterpret_cast<usize>(dso_handle));
    const u64 dtor_va = as<u64>(reinterpret_cast<usize>(fn_to_void(dtor)));
    IrqSpinLockGuard guard(g_kmod_list_lock);
    LoadedModule* target = nullptr;
    for (usize i = 0u; i < kMaxLoadedModules; ++i) {
        if (!g_modules[i].used) continue;
        const u64 lo = g_modules[i].layout.load_base_va;
        const u64 hi = g_modules[i].layout.tail_guard_va;
        if ((dso_va >= lo && dso_va < hi) || (dtor_va >= lo && dtor_va < hi)) {
            target = &g_modules[i];
            break;
        }
    }
    if (!target) {
        target = g_initializing_mod;
    }
    if (!target || target->atexit_count >= target->atexit_entries.size()) {
        return -1;
    }
    target->atexit_entries[target->atexit_count++] = KmodAtexitEntry{dtor, arg};
    return 0;
}

[[nodiscard]] void* lookup_global_module_symbol(StringRef name) noexcept {
    for (usize i = 0u; i < kMaxLoadedModules; ++i) {
        if (!g_modules[i].used || !g_modules[i].is_global) continue;
        const LoadedModule& mod = g_modules[i];
        auto map_fn = [&](u64 vaddr, usize len) -> u8* {
            if (vaddr < mod.img.vaddr_min_page || vaddr >= mod.img.vaddr_max_page) return nullptr;
            if (as<u64>(len) > mod.img.vaddr_max_page - vaddr) return nullptr;
            return reinterpret_cast<u8*>(as<usize>(mod.load_bias + vaddr));
        };
        void* p = lookup_elf64_export_symbol(mod.img, mod.load_bias, name, map_fn);
        if (p) return p;
    }
    return nullptr;
}

void unmap_and_free_module(LoadedModule& mod) noexcept {
    if (g_kmod_pages && mod.layout.load_base_va != 0u) {
        for (usize i = 0u; i < mod.mapped_page_count; ++i) {
            const u64 va = mod.layout.load_base_va + as<u64>(i) * as<u64>(kPageSize);
            keel::discard(mmu_unmap_page(va));
            if (mod.mapped_phys_pages && mod.mapped_phys_pages[i] != 0u) {
                keel::discard(g_kmod_pages->free_pages(mod.mapped_phys_pages[i], 1u));
            }
        }
    }
    if (mod.mapped_phys_pages) {
        system_allocator()->free_bytes(mod.mapped_phys_pages,
                                       mod.mapped_page_count * sizeof(u64),
                                       alignof(u64));
        mod.mapped_phys_pages = nullptr;
    }
    if (mod.vm_base != 0u && mod.vm_total_pages > 0u) {
        vm_release_range(mod.vm_base, mod.vm_total_pages);
        mod.vm_base = 0u;
        mod.vm_total_pages = 0u;
    }
    mod.used = false;
    mod.is_global = false;
    mod.path.clear();
    mod.layout = KmodVmLayout{};
    mod.mapped_page_count = 0u;
    mod.ref_count = 0u;
    mod.atexit_count = 0u;
}

[[nodiscard]] bool page_covered_by_relro(const Elf64ParsedImage& img, u64 rel_va) noexcept {
    if (!img.has_relro) return false;
    const u64 r_start = align_down_page_u64(img.relro_vaddr);
    const u64 r_end = img.relro_vaddr + img.relro_memsz;
    if (rel_va < r_start || rel_va + as<u64>(kPageSize) > align_up_page_u64(r_end)) {
        return false;
    }
    // Check if any writable segment byte beyond relro_end shares this exact 4 KiB page.
    const u64 pg_end = rel_va + as<u64>(kPageSize);
    if (r_end < pg_end) {
        for (usize i = 0u; i < img.segment_count; ++i) {
            const Elf64LoadSegment& seg = img.segments[i];
            if ((seg.flags & kPfW) == 0u) continue;
            const u64 seg_end = seg.vaddr + seg.memsz;
            if (seg_end > r_end && seg.vaddr < pg_end) {
                return false;
            }
        }
    }
    return true;
}

} // namespace

void kmod_init(PageBitmapAllocator& pages) noexcept {
    g_kmod_pages = &pages;
    keel::discard(kmod_register_symbol("kmod_console_write", fn_to_void(&kmod_exp_console_write)));
    keel::discard(kmod_register_symbol("kmod_alloc", fn_to_void(&kmod_exp_alloc)));
    keel::discard(kmod_register_symbol("kmod_free", fn_to_void(&kmod_exp_free)));
    keel::discard(kmod_register_symbol("kmod_monotonic_ns", fn_to_void(&kmod_exp_monotonic_ns)));
    keel::discard(kmod_register_symbol("memcpy", fn_to_void(&kmod_exp_memcpy)));
    keel::discard(kmod_register_symbol("memmove", fn_to_void(&kmod_exp_memmove)));
    keel::discard(kmod_register_symbol("memset", fn_to_void(&kmod_exp_memset)));
    keel::discard(kmod_register_symbol("memcmp", fn_to_void(&kmod_exp_memcmp)));
    keel::discard(kmod_register_symbol("strlen", fn_to_void(&kmod_exp_strlen)));
    keel::discard(kmod_register_symbol("__cxa_atexit", fn_to_void(&kmod_exp_cxa_atexit)));
}

Result<void*> kmod_load_from_bytes(ByteRef signed_blob, StringRef logical_path, u32 flags) noexcept {
    if (!g_kmod_pages || !mmu_is_active()) {
        return Error{ErrorCode::NotSupported, 0};
    }

    KmodLifecycleGuard lifecycle_lk{};

    // 1. Fail-closed Ed25519 signature verification BEFORE parsing or deduplicating untrusted ELF bytes.
    const auto ver = kmod_verify_signed_image(signed_blob);
    if (ver.is_err()) {
        return ver.error();
    }
    const ByteRef elf_bytes = ver.value();

    // Reuse already-loaded module by logical path with ref_count increment (dlopen semantics).
    if (!logical_path.empty()) {
        IrqSpinLockGuard guard(g_kmod_list_lock);
        for (usize i = 0u; i < kMaxLoadedModules; ++i) {
            if (g_modules[i].used && g_modules[i].path.as_ref() == logical_path) {
                ++g_modules[i].ref_count;
                if ((flags & kKmodFlagGlobal) != 0u) {
                    g_modules[i].is_global = true;
                }
                return static_cast<void*>(&g_modules[i]);
            }
        }
    }

    // 2. Strict ELF64 parse & W^X validation.
    const auto parsed_res = parse_elf64_image(elf_bytes, current_elf_machine());
    if (parsed_res.is_err()) {
        return parsed_res.error();
    }
    const Elf64ParsedImage& img = parsed_res.value();

    // 3. Allocate module slot and reserve KernelVM range with unmapped head & tail guard pages.
    LoadedModule* mod = nullptr;
    {
        IrqSpinLockGuard guard(g_kmod_list_lock);
        for (usize i = 0u; i < kMaxLoadedModules; ++i) {
            if (!g_modules[i].used) {
                mod = &g_modules[i];
                mod->used = true;
                break;
            }
        }
    }
    if (!mod) return Error{ErrorCode::Overflow, 0};

    const usize total_vm_pages = img.span_pages + 2u;
    const u64 vm_base = vm_reserve_range(total_vm_pages);
    if (vm_base == 0u) {
        mod->used = false;
        return Error{ErrorCode::OutOfRange, 0};
    }

    void* phys_arr_mem = system_allocator()->try_alloc_bytes(img.span_pages * sizeof(u64), alignof(u64));
    if (!phys_arr_mem) {
        vm_release_range(vm_base, total_vm_pages);
        mod->used = false;
        return Error{ErrorCode::OutOfRange, 0};
    }

    mod->is_global = (flags & kKmodFlagGlobal) != 0u;
    mod->path.assign(logical_path);
    mod->vm_base = vm_base;
    mod->vm_total_pages = total_vm_pages;
    mod->img = img;
    mod->mapped_phys_pages = static_cast<u64*>(phys_arr_mem);
    mod->mapped_page_count = img.span_pages;
    mem_zero(mod->mapped_phys_pages, img.span_pages * sizeof(u64));

    const u64 load_base = vm_base + as<u64>(kPageSize);
    mod->load_bias = load_base - img.vaddr_min_page;
    mod->layout.head_guard_va = vm_base;
    mod->layout.load_base_va = load_base;
    mod->layout.tail_guard_va = load_base + as<u64>(img.span_pages) * as<u64>(kPageSize);
    mod->layout.mapped_pages = img.span_pages;
    mod->ref_count = 1u;

    // 4. Allocate & map interior pages as RW+NX while copying & relocating.
    for (usize i = 0u; i < img.span_pages; ++i) {
        const u64 pa = g_kmod_pages->alloc_page();
        if (pa == 0u) {
            unmap_and_free_module(*mod);
            return Error{ErrorCode::OutOfRange, 0};
        }
        mod->mapped_phys_pages[i] = pa;
        const u64 va = load_base + as<u64>(i) * as<u64>(kPageSize);
        const Error me = mmu_map_page(va, pa, PagePerms::kernel_rw(CacheMode::WriteBack));
        if (me.is_err()) {
            unmap_and_free_module(*mod);
            return me;
        }
        mem_zero(reinterpret_cast<void*>(as<usize>(va)), kPageSize);
    }

    // 5. Copy PT_LOAD segments into mapped pages.
    for (usize i = 0u; i < img.segment_count; ++i) {
        const Elf64LoadSegment& seg = img.segments[i];
        const u64 dst_va = mod->load_bias + seg.vaddr;
        if (seg.filesz > 0u) {
            mem_copy(reinterpret_cast<void*>(as<usize>(dst_va)),
                     elf_bytes.data() + as<usize>(seg.file_offset),
                     as<usize>(seg.filesz));
        }
        const u64 seg_pg_va = mod->load_bias + align_down_page_u64(seg.vaddr);
        if ((seg.flags & kPfX) != 0u && mod->layout.text_va == 0u) {
            mod->layout.text_va = seg_pg_va;
        } else if ((seg.flags & kPfW) != 0u && mod->layout.data_va == 0u) {
            mod->layout.data_va = seg_pg_va;
        } else if ((seg.flags & kPfW) == 0u && (seg.flags & kPfX) == 0u && mod->layout.rodata_va == 0u) {
            mod->layout.rodata_va = seg_pg_va;
        }
    }

    // 6. Apply all RELA and JMPREL relocations.
    auto map_vaddr = [&](u64 rel_va, usize len) -> u8* {
        if (rel_va < img.vaddr_min_page || rel_va >= img.vaddr_max_page) return nullptr;
        if (as<u64>(len) > img.vaddr_max_page - rel_va) return nullptr;
        return reinterpret_cast<u8*>(as<usize>(mod->load_bias + rel_va));
    };
    auto resolve_ext = [&](StringRef sym_name) -> void* {
        if (void* k = kmod_find_kernel_symbol(sym_name)) return k;
        return lookup_global_module_symbol(sym_name);
    };
    const Error rerr = apply_elf64_relocations(img, mod->load_bias, map_vaddr, resolve_ext);
    if (rerr.is_err()) {
        unmap_and_free_module(*mod);
        return rerr;
    }

    // 7. Synchronize instruction cache on executable segments (mandatory on AArch64).
    for (usize i = 0u; i < img.segment_count; ++i) {
        const Elf64LoadSegment& seg = img.segments[i];
        if ((seg.flags & kPfX) != 0u) {
            mmu_sync_icache_range(mod->load_bias + seg.vaddr, as<usize>(seg.memsz));
        }
    }

    // 8. Enforce strict final per-page W^X + PT_GNU_RELRO (kernel_ro).
    for (usize i = 0u; i < img.span_pages; ++i) {
        const u64 rel_va = img.vaddr_min_page + as<u64>(i) * as<u64>(kPageSize);
        const u64 va = load_base + as<u64>(i) * as<u64>(kPageSize);
        bool is_exec = false;
        bool is_write = false;
        bool is_mapped_seg = false;
        for (usize s = 0u; s < img.segment_count; ++s) {
            const Elf64LoadSegment& seg = img.segments[s];
            const u64 ss = align_down_page_u64(seg.vaddr);
            const u64 se = align_up_page_u64(seg.vaddr + seg.memsz);
            if (rel_va >= ss && rel_va < se) {
                is_mapped_seg = true;
                if ((seg.flags & kPfX) != 0u) is_exec = true;
                if ((seg.flags & kPfW) != 0u) is_write = true;
            }
        }
        PagePerms final_perms = PagePerms::kernel_ro();
        if (!is_mapped_seg) {
            final_perms = PagePerms::kernel_ro();
        } else if (is_exec) {
            final_perms = PagePerms::kernel_rx();
        } else if (is_write && !page_covered_by_relro(img, rel_va)) {
            final_perms = PagePerms::kernel_rw(CacheMode::WriteBack);
        } else {
            final_perms = PagePerms::kernel_ro();
        }
        const Error pe = mmu_protect_page(va, final_perms);
        if (pe.is_err()) {
            unmap_and_free_module(*mod);
            return pe;
        }
    }

    // 9. Run DT_INIT_ARRAY constructors.
    if (img.init_array_vaddr != 0u && img.init_array_size >= sizeof(u64)) {
        g_initializing_mod = mod;
        const usize count = as<usize>(img.init_array_size / sizeof(u64));
        const auto* fns = reinterpret_cast<const u64*>(as<usize>(mod->load_bias + img.init_array_vaddr));
        for (usize i = 0u; i < count; ++i) {
            if (fns[i] != 0u) {
                KmodInitFiniFn fn = nullptr;
                const u64 raw_fn = fns[i];
                mem_copy(&fn, &raw_fn, sizeof(fn));
                if (fn) fn();
            }
        }
        g_initializing_mod = nullptr;
    }

    return static_cast<void*>(mod);
}

Result<void*> kmod_load_file(StringRef path, u32 flags) noexcept {
    auto data_res = fs_read_file(path);
    if (data_res.is_err()) {
        return data_res.error();
    }
    return kmod_load_from_bytes(data_res.value().as_ref(), path, flags);
}

void* kmod_lookup_symbol(void* handle, StringRef name) noexcept {
    if (!handle || name.empty()) return nullptr;
    const auto* mod = static_cast<const LoadedModule*>(handle);
    if (!mod->used) return nullptr;
    auto map_vaddr = [&](u64 rel_va, usize len) -> u8* {
        if (rel_va < mod->img.vaddr_min_page || rel_va >= mod->img.vaddr_max_page) return nullptr;
        if (as<u64>(len) > mod->img.vaddr_max_page - rel_va) return nullptr;
        return reinterpret_cast<u8*>(as<usize>(mod->load_bias + rel_va));
    };
    return lookup_elf64_export_symbol(mod->img, mod->load_bias, name, map_vaddr);
}

Result<String> kmod_path_from_address(const void* addr, Allocator* alloc) {
    if (!addr) return Error{ErrorCode::NotFound, 0};
    const u64 va = as<u64>(reinterpret_cast<usize>(addr));
    IrqSpinLockGuard guard(g_kmod_list_lock);
    for (usize i = 0u; i < kMaxLoadedModules; ++i) {
        if (!g_modules[i].used) continue;
        const u64 lo = g_modules[i].layout.load_base_va;
        const u64 hi = g_modules[i].layout.tail_guard_va;
        if (va >= lo && va < hi) {
            return String::from(g_modules[i].path.as_ref(), alloc);
        }
    }
    return Error{ErrorCode::NotFound, 0};
}

KmodVmLayout kmod_query_layout(const void* handle) noexcept {
    if (!handle) return KmodVmLayout{};
    const auto* mod = static_cast<const LoadedModule*>(handle);
    if (!mod->used) return KmodVmLayout{};
    return mod->layout;
}

void kmod_unload(void* handle) noexcept {
    if (!handle) return;
    KmodLifecycleGuard lifecycle_lk{};

    LoadedModule* mod = nullptr;
    {
        IrqSpinLockGuard guard(g_kmod_list_lock);
        for (usize i = 0u; i < kMaxLoadedModules; ++i) {
            if (g_modules[i].used && static_cast<void*>(&g_modules[i]) == handle) {
                mod = &g_modules[i];
                break;
            }
        }
        if (!mod || mod->ref_count == 0u) {
            return;
        }
        if (mod->ref_count > 1u) {
            --mod->ref_count;
            return;
        }
    }

    // Run __cxa_atexit destructors in reverse (LIFO) order first.
    for (usize i = mod->atexit_count; i > 0u; --i) {
        const KmodAtexitEntry entry = mod->atexit_entries[i - 1u];
        if (entry.fn) {
            entry.fn(entry.arg);
        }
    }
    mod->atexit_count = 0u;

    // Run DT_FINI_ARRAY destructors in reverse order before unmapping pages.
    if (mod->img.fini_array_vaddr != 0u && mod->img.fini_array_size >= sizeof(u64)) {
        const usize count = as<usize>(mod->img.fini_array_size / sizeof(u64));
        const auto* fns = reinterpret_cast<const u64*>(as<usize>(mod->load_bias + mod->img.fini_array_vaddr));
        for (usize i = count; i > 0u; --i) {
            if (fns[i - 1u] != 0u) {
                KmodInitFiniFn fn = nullptr;
                const u64 raw_fn = fns[i - 1u];
                mem_copy(&fn, &raw_fn, sizeof(fn));
                if (fn) fn();
            }
        }
    }

    IrqSpinLockGuard guard(g_kmod_list_lock);
    unmap_and_free_module(*mod);
}

usize kmod_loaded_count() noexcept {
    IrqSpinLockGuard guard(g_kmod_list_lock);
    usize cnt = 0u;
    for (usize i = 0u; i < kMaxLoadedModules; ++i) {
        if (g_modules[i].used) ++cnt;
    }
    return cnt;
}

#endif // KEEL_FREESTANDING

} // namespace keel::bare
