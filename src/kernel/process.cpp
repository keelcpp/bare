#include "keel/bare/process.h"
#include "keel/atomic.h"
#include "keel/bare/arch.h"
#include "keel/bare/elf.h"
#include "keel/bare/ipc_kernel.h"
#include "keel/bare/mmu.h"
#include "keel/bare/random.h"
#include "keel/bare/sched.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/syscall_abi.h"
#include "keel/bare/vfs.h"
#include "keel/fs.h"
#include "keel/memory.h"
#include "keel/time.h"

#if defined(KEEL_FREESTANDING)

namespace keel::bare {

namespace {

constexpr usize kUserStackPages = 16u;       // 64 KiB user stack with unmapped guard pages
constexpr usize kMaxUserHandles = 64u;
constexpr usize kMaxVmRegions = 64u;
constexpr usize kMaxArgvCount = 32u;
constexpr usize kMaxPathCopy = 256u;
constexpr usize kMaxNameCopy = 48u;
constexpr usize kMaxIoBounce = 4096u;
constexpr usize kMaxShmPagesPerMap = 4096u;

constexpr u32 kRightRead  = 1u << 0;
constexpr u32 kRightWrite = 1u << 1;
constexpr u32 kRightMap   = 1u << 2;

enum class HandleKind : u8 {
    Empty = 0,
    Stdin = 1,
    Stdout = 2,
    Stderr = 3,
    VfsFile = 4,
    Shm = 5,
    Channel = 6,
    ChildProc = 7,
};

struct HandleSlot {
    HandleKind kind = HandleKind::Empty;
    u32 rights = 0u;
    i64 vfs_handle = -1;
    ShmObject* shm = nullptr;
    IpcChannel* chan = nullptr;
    u8 chan_endpoint = 0u;
    void* child_proc = nullptr;
};

enum class VmRegionKind : u8 {
    Elf = 0,
    Stack = 1,
    Anon = 2,
    Shm = 3,
};

struct VmRegion {
    bool used = false;
    VmRegionKind kind = VmRegionKind::Anon;
    u64 base_va = 0u;
    usize page_count = 0u;
    ShmObject* shm = nullptr;
};

struct UserVmSpace {
    u64 root_pt_phys = 0u;
    u64 entry_va = 0u;
    u64 initial_user_sp = 0u;
    u64 initial_argv_va = 0u;
    u64 initial_argc = 0u;
    u64 anon_cursor = kUserAnonBase;
    u64 shm_cursor = kUserShmBase;
    VmRegion regions[kMaxVmRegions]{};
};

struct UserProcess {
    u64 pid = 0u;
    Atomic<u32> refs{1u};
    Atomic<u32> exit_seq{0u};
    Atomic<bool> exited{false};
    Atomic<bool> kill_requested{false};
    Atomic<bool> vm_torn_down{false};
    i32 exit_code = -1;
    u64 start_ns = 0u;
    u64 end_ns = 0u;

    IrqSpinLock lock{};
    WaitQueue exit_wq{};

    UserVmSpace vm{};
    HandleSlot handles[kMaxUserHandles]{};

    Array<u8> stdin_buf{};
    usize stdin_pos = 0u;
    Array<u8> stdout_buf{};
    Array<u8> stderr_buf{};
    bool capture_stdout = true;
    bool capture_stderr = true;
    bool merge_stderr = false;
    usize max_output_bytes = 64u * 1024u * 1024u;

    Array<String> args{};
    String cwd{};

    u64 last_fault_pc = 0u;
    u64 last_fault_addr = 0u;

    UserProcess() noexcept
        : stdin_buf(system_allocator()),
          stdout_buf(system_allocator()),
          stderr_buf(system_allocator()),
          args(system_allocator()),
          cwd(system_allocator()) {}
};

constinit PageBitmapAllocator* g_proc_pages = nullptr;
constinit Atomic<u64> g_next_pid{100u};
constinit Atomic<usize> g_active_procs{0u};

[[nodiscard]] bool page_covered_by_relro_user(const Elf64ParsedImage& img, u64 rel_va) noexcept {
    if (!img.has_relro) return false;
    const u64 r_start = align_down_page_u64(img.relro_vaddr);
    const u64 r_end = img.relro_vaddr + img.relro_memsz;
    if (rel_va < r_start || rel_va + as<u64>(kPageSize) > align_up_page_u64(r_end)) {
        return false;
    }
    const u64 pg_end = rel_va + as<u64>(kPageSize);
    if (r_end < pg_end) {
        for (usize i = 0u; i < img.segment_count; ++i) {
            const Elf64LoadSegment& seg = img.segments[i];
            if ((seg.flags & kPfW) == 0u) continue;
            if (seg.vaddr + seg.memsz > r_end && seg.vaddr < pg_end) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool track_vm_region(UserVmSpace& vm, VmRegionKind kind, u64 base_va, usize page_count,
                                   ShmObject* shm = nullptr) noexcept {
    for (usize i = 0u; i < kMaxVmRegions; ++i) {
        if (!vm.regions[i].used) {
            vm.regions[i] = VmRegion{true, kind, base_va, page_count, shm};
            return true;
        }
    }
    return false;
}

void untrack_vm_region_locked(UserVmSpace& vm, VmRegionKind kind, u64 base_va) noexcept {
    for (usize i = 0u; i < kMaxVmRegions; ++i) {
        VmRegion& r = vm.regions[i];
        if (r.used && r.kind == kind && r.base_va == base_va) {
            r = VmRegion{};
            return;
        }
    }
}

void destroy_vm_space(UserVmSpace& vm) noexcept {
    if (!g_proc_pages || vm.root_pt_phys == 0u) return;
    if (mmu_active_user_root() == vm.root_pt_phys) {
        mmu_switch_user_root(0u);
    }
    for (usize i = 0u; i < kMaxVmRegions; ++i) {
        VmRegion& r = vm.regions[i];
        if (!r.used) continue;
        for (usize p = 0u; p < r.page_count; ++p) {
            const u64 va = r.base_va + as<u64>(p) * as<u64>(kPageSize);
            const auto pa = mmu_user_unmap_page(vm.root_pt_phys, va);
            if (r.kind != VmRegionKind::Shm && pa.has_value()) {
                keel::discard(g_proc_pages->free_pages(*pa, 1u));
            }
        }
        if (r.kind == VmRegionKind::Shm && r.shm) {
            shm_release(r.shm);
        }
        r = VmRegion{};
    }
    keel::discard(mmu_destroy_user_root(*g_proc_pages, vm.root_pt_phys));
    vm.root_pt_phys = 0u;
}

void process_retain(UserProcess* p) noexcept {
    if (!p) return;
    p->refs.fetch_add(1u, MemoryOrder::Relaxed);
}

void process_release(UserProcess* p) noexcept {
    if (!p) return;
    if (p->refs.fetch_sub(1u, MemoryOrder::AcqRel) == 1u) {
        destroy_vm_space(p->vm);
        Allocator* sys = system_allocator();
        p->~UserProcess();
        sys->free_bytes(p, sizeof(UserProcess), alignof(UserProcess));
    }
}

void close_handle_slot(HandleSlot& h) noexcept {
    const HandleSlot copy = h;
    h = HandleSlot{};
    switch (copy.kind) {
    case HandleKind::VfsFile:
        if (copy.vfs_handle >= 0) {
            keel::discard(kernel_vfs().close(copy.vfs_handle));
        }
        break;
    case HandleKind::Shm:
        if (copy.shm) shm_release(copy.shm);
        break;
    case HandleKind::Channel:
        if (copy.chan) ipc_channel_close_endpoint(copy.chan, copy.chan_endpoint);
        break;
    case HandleKind::ChildProc:
        if (copy.child_proc) process_release(static_cast<UserProcess*>(copy.child_proc));
        break;
    default:
        break;
    }
}

void close_all_handles(UserProcess& p) noexcept {
    HandleSlot snap[kMaxUserHandles]{};
    {
        IrqSpinLockGuard lk(p.lock);
        for (usize i = 0u; i < kMaxUserHandles; ++i) {
            snap[i] = p.handles[i];
            p.handles[i] = HandleSlot{};
        }
    }
    for (usize i = 0u; i < kMaxUserHandles; ++i) {
        close_handle_slot(snap[i]);
    }
}

[[nodiscard]] i64 alloc_handle_slot(UserProcess& p, const HandleSlot& slot) noexcept {
    IrqSpinLockGuard lk(p.lock);
    for (usize i = 3u; i < kMaxUserHandles; ++i) {
        if (p.handles[i].kind == HandleKind::Empty) {
            p.handles[i] = slot;
            return as<i64>(i);
        }
    }
    return sys_err_code(ErrorCode::Overflow);
}

[[nodiscard]] bool write_user_bytes_hhdm(const UserVmSpace& vm, u64 user_va, const void* src, usize len) noexcept {
    const auto* s = static_cast<const u8*>(src);
    usize done = 0u;
    while (done < len) {
        const u64 cur_va = user_va + as<u64>(done);
        const auto pa = mmu_user_translate(vm.root_pt_phys, cur_va);
        if (!pa.has_value()) return false;
        const usize pg_off = as<usize>(cur_va & as<u64>(kPageMask));
        const usize take = keel::min<usize>(len - done, kPageSize - pg_off);
        // mmu_user_translate already includes the intra-page byte offset.
        mem_copy(phys_to_virt(*pa), s + done, take);
        done += take;
    }
    return true;
}

[[nodiscard]] Error load_elf_into_user_vm(UserVmSpace& vm, ByteRef elf_bytes) noexcept {
    const auto parsed_res = parse_elf64_image(elf_bytes, current_elf_machine());
    if (parsed_res.is_err()) return parsed_res.error();
    const Elf64ParsedImage& img = parsed_res.value();

    // Load PIE image at fixed base kUserPieBase (isolated per process via TTBR0 / CR3).
    const u64 load_base = (img.type == kElfTypeExec) ? img.vaddr_min_page : kUserPieBase;
    if (load_base < kUserRegionBase || load_base >= kUserSpaceLimit) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 span_bytes = as<u64>(img.span_pages) * as<u64>(kPageSize);
    if (span_bytes > kUserSpaceLimit - load_base) {
        return Error{ErrorCode::Overflow, 0};
    }
    const u64 load_bias = load_base - img.vaddr_min_page;
    const u64 entry_va = load_bias + img.entry_vaddr;
    if (entry_va < load_base || entry_va >= load_base + span_bytes) {
        return Error{ErrorCode::InvalidData, 0};
    }

    if (!track_vm_region(vm, VmRegionKind::Elf, load_base, img.span_pages)) {
        return Error{ErrorCode::Overflow, 0};
    }

    // Allocate & map all image pages initially RW+NX so segments & relocations can be written via HHDM.
    for (usize i = 0u; i < img.span_pages; ++i) {
        const u64 pa = g_proc_pages->alloc_page();
        if (pa == 0u) return Error{ErrorCode::OutOfRange, 0};
        mem_zero(phys_to_virt(pa), kPageSize);
        const u64 va = load_base + as<u64>(i) * as<u64>(kPageSize);
        const Error me = mmu_user_map_page(*g_proc_pages, vm.root_pt_phys, va, pa, PagePerms::user_rw());
        if (me.is_err()) {
            keel::discard(g_proc_pages->free_pages(pa, 1u));
            return me;
        }
    }

    // Copy PT_LOAD file contents into physical pages via HHDM.
    for (usize i = 0u; i < img.segment_count; ++i) {
        const Elf64LoadSegment& seg = img.segments[i];
        if (seg.filesz > 0u) {
            if (!write_user_bytes_hhdm(vm, load_bias + seg.vaddr,
                                       elf_bytes.data() + as<usize>(seg.file_offset),
                                       as<usize>(seg.filesz))) {
                return Error{ErrorCode::InvalidData, 0};
            }
        }
    }

    // Apply all RELA and JMPREL relocations (self-contained PIE: no external kernel symbols allowed).
    auto map_vaddr_hhdm = [&](u64 rel_va, usize len) -> u8* {
        if (rel_va < img.vaddr_min_page || rel_va >= img.vaddr_max_page) return nullptr;
        if (as<u64>(len) > img.vaddr_max_page - rel_va) return nullptr;
        const u64 u_va = load_bias + rel_va;
        const usize pg_off = as<usize>(u_va & as<u64>(kPageMask));
        if (pg_off + len > kPageSize) return nullptr; // ELF structs/relocs stay within one 4 KiB page
        const auto pa = mmu_user_translate(vm.root_pt_phys, u_va);
        if (!pa.has_value()) return nullptr;
        return static_cast<u8*>(phys_to_virt(*pa));
    };
    auto reject_external = [](StringRef) -> void* { return nullptr; };
    const Error rerr = apply_elf64_relocations(img, load_bias, map_vaddr_hhdm, reject_external);
    if (rerr.is_err()) return rerr;

    // Flush I-cache on executable pages via HHDM before switching permissions to user_rx.
    for (usize i = 0u; i < img.span_pages; ++i) {
        const u64 rel_va = img.vaddr_min_page + as<u64>(i) * as<u64>(kPageSize);
        const u64 va = load_base + as<u64>(i) * as<u64>(kPageSize);
        bool is_exec = false;
        bool is_write = false;
        for (usize s = 0u; s < img.segment_count; ++s) {
            const Elf64LoadSegment& seg = img.segments[s];
            const u64 ss = align_down_page_u64(seg.vaddr);
            const u64 se = align_up_page_u64(seg.vaddr + seg.memsz);
            if (rel_va >= ss && rel_va < se) {
                if ((seg.flags & kPfX) != 0u) is_exec = true;
                if ((seg.flags & kPfW) != 0u) is_write = true;
            }
        }
        PagePerms final_perms = PagePerms::user_ro();
        if (is_exec) {
            if (const auto pa = mmu_user_translate(vm.root_pt_phys, va)) {
                mmu_sync_icache_range(as<u64>(reinterpret_cast<usize>(phys_to_virt(*pa))), kPageSize);
            }
            final_perms = PagePerms::user_rx();
        } else if (is_write && !page_covered_by_relro_user(img, rel_va)) {
            final_perms = PagePerms::user_rw();
        }
        const Error pe = mmu_user_protect_page(vm.root_pt_phys, va, final_perms);
        if (pe.is_err()) return pe;
    }

    vm.entry_va = entry_va;
    return Error::ok();
}

[[nodiscard]] Error setup_user_stack(UserVmSpace& vm, const Array<String>& args) noexcept {
    const u64 stack_bytes = as<u64>(kUserStackPages) * as<u64>(kPageSize);
    const u64 stack_base = kUserStackTop - stack_bytes;
    if (!track_vm_region(vm, VmRegionKind::Stack, stack_base, kUserStackPages)) {
        return Error{ErrorCode::Overflow, 0};
    }
    for (usize i = 0u; i < kUserStackPages; ++i) {
        const u64 pa = g_proc_pages->alloc_page();
        if (pa == 0u) return Error{ErrorCode::OutOfRange, 0};
        mem_zero(phys_to_virt(pa), kPageSize);
        const u64 va = stack_base + as<u64>(i) * as<u64>(kPageSize);
        const Error me = mmu_user_map_page(*g_proc_pages, vm.root_pt_phys, va, pa, PagePerms::user_rw());
        if (me.is_err()) {
            keel::discard(g_proc_pages->free_pages(pa, 1u));
            return me;
        }
    }

    // Serialize argv strings and pointer array onto the top of the user stack.
    const usize argc = keel::min<usize>(args.size(), kMaxArgvCount);
    u64 arg_vas[kMaxArgvCount + 1u]{};
    u64 sp = kUserStackTop - 16u;
    for (usize i = argc; i > 0u; --i) {
        const StringRef s = args[i - 1u].as_ref();
        const usize bytes = s.size() + 1u;
        if (as<u64>(bytes) + 64u > sp - stack_base) {
            return Error{ErrorCode::Overflow, 0};
        }
        sp -= as<u64>(bytes);
        if (!write_user_bytes_hhdm(vm, sp, s.data(), s.size())) {
            return Error{ErrorCode::InvalidData, 0};
        }
        const u8 nul = 0u;
        if (!write_user_bytes_hhdm(vm, sp + as<u64>(s.size()), &nul, 1u)) {
            return Error{ErrorCode::InvalidData, 0};
        }
        arg_vas[i - 1u] = sp;
    }
    arg_vas[argc] = 0u;

    sp &= ~15ULL;
    const u64 ptrs_bytes = as<u64>(argc + 1u) * sizeof(u64);
    sp -= ptrs_bytes;
    sp &= ~15ULL;
    if (!write_user_bytes_hhdm(vm, sp, arg_vas, as<usize>(ptrs_bytes))) {
        return Error{ErrorCode::InvalidData, 0};
    }

    vm.initial_argc = as<u64>(argc);
    vm.initial_argv_va = sp;
#if defined(__x86_64__) || defined(_M_X64)
    // System V AMD64 ABI expects %rsp == 8 (mod 16) on function entry (simulating a pushed return address).
    vm.initial_user_sp = sp - 8u;
#else
    vm.initial_user_sp = sp;
#endif
    return Error::ok();
}

[[noreturn]] void finish_current_user_process(UserProcess* p, i32 exit_code, u64 fault_pc, u64 fault_addr) noexcept {
    // Detach user page tables & kernel TLS before touching kernel allocations or freeing VM.
    sched_bind_current_user_process(nullptr, 0u);
    local_irq_enable();

    p->last_fault_pc = fault_pc;
    p->last_fault_addr = fault_addr;

    close_all_handles(*p);

    bool expected = false;
    if (p->vm_torn_down.compare_exchange_strong(expected, true, MemoryOrder::AcqRel, MemoryOrder::Relaxed)) {
        destroy_vm_space(p->vm);
    }

    {
        IrqSpinLockGuard lk(p->lock);
        p->exit_code = exit_code;
        p->end_ns = monotonic_ns();
        p->exited.store(true, MemoryOrder::Release);
        p->exit_seq.fetch_add(1u, MemoryOrder::AcqRel);
    }
    p->exit_wq.wake_all();
    g_active_procs.fetch_sub(1u, MemoryOrder::Release);
    process_release(p);
    sched_exit_current_thread();
}

void user_thread_entry(void* arg) noexcept {
    auto* p = static_cast<UserProcess*>(arg);
    sched_bind_current_user_process(p, p->vm.root_pt_phys);
    arch_enter_usermode(p->vm.entry_va, p->vm.initial_user_sp, p->vm.initial_argc, p->vm.initial_argv_va);
}

[[nodiscard]] Error copy_user_str(u64 user_va, usize len, usize max_len, FixedString<kMaxPathCopy>& out) noexcept {
    if (len > max_len) return Error{ErrorCode::Overflow, 0};
    if (len == 0u) {
        out.clear();
        return Error::ok();
    }
    char buf[kMaxPathCopy]{};
    const Error e = copy_from_user(buf, user_va, len);
    if (e.is_err()) return e;
    out.assign(StringRef(buf, len));
    return Error::ok();
}

[[nodiscard]] Error copy_user_name(u64 user_va, usize len, FixedString<kMaxNameCopy>& out) noexcept {
    if (len > kMaxNameCopy - 1u) return Error{ErrorCode::Overflow, 0};
    if (len == 0u) {
        out.clear();
        return Error::ok();
    }
    char buf[kMaxNameCopy]{};
    const Error e = copy_from_user(buf, user_va, len);
    if (e.is_err()) return e;
    out.assign(StringRef(buf, len));
    return Error::ok();
}

[[nodiscard]] i64 sys_io_read_impl(UserProcess& p, u64 handle_idx, u64 user_dst_va, usize len) noexcept {
    if (handle_idx >= kMaxUserHandles) return sys_err_code(ErrorCode::InvalidArgument);
    HandleSlot slot{};
    {
        IrqSpinLockGuard lk(p.lock);
        slot = p.handles[as<usize>(handle_idx)];
    }
    if (slot.kind == HandleKind::Empty || (slot.rights & kRightRead) == 0u) {
        return sys_err_code(ErrorCode::InvalidArgument);
    }
    if (len == 0u) return 0;

    u8 bounce[kMaxIoBounce]{};
    const usize chunk_max = keel::min<usize>(len, sizeof(bounce));
    if (slot.kind == HandleKind::Stdin) {
        usize got = 0u;
        {
            IrqSpinLockGuard lk(p.lock);
            const usize avail = (p.stdin_pos < p.stdin_buf.size()) ? (p.stdin_buf.size() - p.stdin_pos) : 0u;
            got = keel::min<usize>(chunk_max, avail);
            if (got > 0u) {
                mem_copy(bounce, p.stdin_buf.data() + p.stdin_pos, got);
                p.stdin_pos += got;
            }
        }
        if (got > 0u) {
            const Error ce = copy_to_user(user_dst_va, bounce, got);
            if (ce.is_err()) return sys_err_code(ce.code);
        }
        return as<i64>(got);
    }
    if (slot.kind == HandleKind::VfsFile) {
        auto rr = kernel_vfs().read(slot.vfs_handle, MutByteRef(bounce, chunk_max));
        if (rr.is_err()) return sys_err_code(rr.error().code);
        const usize got = rr.value();
        if (got > 0u) {
            const Error ce = copy_to_user(user_dst_va, bounce, got);
            if (ce.is_err()) return sys_err_code(ce.code);
        }
        return as<i64>(got);
    }
    return sys_err_code(ErrorCode::NotSupported);
}

[[nodiscard]] i64 sys_io_write_impl(UserProcess& p, u64 handle_idx, u64 user_src_va, usize len) noexcept {
    if (handle_idx >= kMaxUserHandles) return sys_err_code(ErrorCode::InvalidArgument);
    HandleSlot slot{};
    {
        IrqSpinLockGuard lk(p.lock);
        slot = p.handles[as<usize>(handle_idx)];
    }
    if (slot.kind == HandleKind::Empty || (slot.rights & kRightWrite) == 0u) {
        return sys_err_code(ErrorCode::InvalidArgument);
    }
    if (len == 0u) return 0;

    u8 bounce[kMaxIoBounce]{};
    usize total = 0u;
    while (total < len) {
        const usize take = keel::min<usize>(len - total, sizeof(bounce));
        const Error ce = copy_from_user(bounce, user_src_va + as<u64>(total), take);
        if (ce.is_err()) {
            return (total > 0u) ? as<i64>(total) : sys_err_code(ce.code);
        }
        if (slot.kind == HandleKind::Stdout || slot.kind == HandleKind::Stderr) {
            const bool to_stdout = (slot.kind == HandleKind::Stdout) || p.merge_stderr;
            const bool do_capture = to_stdout ? p.capture_stdout : p.capture_stderr;
            if (do_capture) {
                IrqSpinLockGuard lk(p.lock);
                Array<u8>& target = to_stdout ? p.stdout_buf : p.stderr_buf;
                if (p.max_output_bytes == 0u || target.size() + take <= p.max_output_bytes) {
                    target.append(ByteRef(bounce, take));
                }
            } else {
                console_write(StringRef(reinterpret_cast<const char*>(bounce), take));
            }
            total += take;
        } else if (slot.kind == HandleKind::VfsFile) {
            auto wr = kernel_vfs().write(slot.vfs_handle, ByteRef(bounce, take));
            if (wr.is_err()) {
                return (total > 0u) ? as<i64>(total) : sys_err_code(wr.error().code);
            }
            total += wr.value();
            if (wr.value() < take) break;
        } else {
            return sys_err_code(ErrorCode::NotSupported);
        }
    }
    return as<i64>(total);
}

} // namespace

void process_subsystem_init(PageBitmapAllocator& pages) noexcept {
    g_proc_pages = &pages;
    ipc_kernel_init(&pages);
}

void user_process_check_pending_kill_on_return() noexcept {
    auto* p = static_cast<UserProcess*>(sched_current_user_process());
    if (p && p->kill_requested.load(MemoryOrder::Acquire)) {
        finish_current_user_process(p, kUserKilledExitCode, 0u, 0u);
    }
}

[[noreturn]] void user_process_terminate_from_trap(i32 exit_code, u64 fault_pc, u64 fault_addr) noexcept {
    auto* p = static_cast<UserProcess*>(sched_current_user_process());
    if (!p) {
        console_write("\n[KEEL-BARE] FATAL: user trap with no bound UserProcess\n");
        qemu_exit(false);
    }
    finish_current_user_process(p, exit_code, fault_pc, fault_addr);
}

i64 kernel_dispatch_syscall(u64 num, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) noexcept {
    keel::discard(a4);
    keel::discard(a5);
    auto* p = static_cast<UserProcess*>(sched_current_user_process());
    if (!p) return sys_err_code(ErrorCode::PermissionDenied);
    if (num > 0xFFFFULL) return sys_err_code(ErrorCode::NotSupported);

    switch (static_cast<SyscallId>(as<u32>(num))) {
    case SyscallId::Exit:
        finish_current_user_process(p, as<i32>(a0), 0u, 0u);

    case SyscallId::GetPid:
        return as<i64>(p->pid);

    case SyscallId::MonotonicNs:
        return as<i64>(monotonic_ns());

    case SyscallId::SleepNs:
        sched_sleep_ns(keel::min<u64>(a0, 60ULL * 1000000000ULL));
        return 0;

    case SyscallId::HandleClose: {
        if (a0 < 3u || a0 >= kMaxUserHandles) return sys_err_code(ErrorCode::InvalidArgument);
        HandleSlot slot{};
        {
            IrqSpinLockGuard lk(p->lock);
            slot = p->handles[as<usize>(a0)];
            p->handles[as<usize>(a0)] = HandleSlot{};
        }
        if (slot.kind == HandleKind::Empty) return sys_err_code(ErrorCode::NotFound);
        close_handle_slot(slot);
        return 0;
    }

    case SyscallId::IoRead:
        return sys_io_read_impl(*p, a0, a1, as<usize>(a2));

    case SyscallId::IoWrite:
        return sys_io_write_impl(*p, a0, a1, as<usize>(a2));

    case SyscallId::FsOpen: {
        FixedString<kMaxPathCopy> path{};
        const Error ce = copy_user_str(a0, as<usize>(a1), kMaxPathCopy - 1u, path);
        if (ce.is_err()) return sys_err_code(ce.code);
        const u32 flags = as<u32>(a2);
        FsOpenFlags f{};
        f.read = (flags & kSysOpenRead) != 0u;
        f.write = (flags & kSysOpenWrite) != 0u;
        f.create = (flags & kSysOpenCreate) != 0u;
        f.truncate = (flags & kSysOpenTrunc) != 0u;
        f.append = (flags & kSysOpenAppend) != 0u;
        auto oh = kernel_vfs().open(path.as_ref(), f);
        if (oh.is_err()) return sys_err_code(oh.error().code);
        HandleSlot slot{};
        slot.kind = HandleKind::VfsFile;
        slot.rights = (f.read ? kRightRead : 0u) | (f.write ? kRightWrite : 0u);
        slot.vfs_handle = oh.value();
        const i64 hid = alloc_handle_slot(*p, slot);
        if (hid < 0) keel::discard(kernel_vfs().close(oh.value()));
        return hid;
    }

    case SyscallId::FsRemove: {
        FixedString<kMaxPathCopy> path{};
        const Error ce = copy_user_str(a0, as<usize>(a1), kMaxPathCopy - 1u, path);
        if (ce.is_err()) return sys_err_code(ce.code);
        const Error re = kernel_vfs().remove(path.as_ref());
        return re.is_ok() ? 0 : sys_err_code(re.code);
    }

    case SyscallId::VmAlloc: {
        const usize pages = as<usize>(a0);
        const u32 prot = as<u32>(a1);
        if (pages == 0u || pages > 1024u) return sys_err_code(ErrorCode::InvalidArgument);
        if ((prot & kSysProtWrite) != 0u && (prot & kSysProtExec) != 0u) {
            return sys_err_code(ErrorCode::InvalidArgument);
        }
        PagePerms perms = PagePerms::user_ro();
        if ((prot & kSysProtWrite) != 0u) perms = PagePerms::user_rw();
        else if ((prot & kSysProtExec) != 0u) perms = PagePerms::user_rx();

        u64 va_base = 0u;
        {
            IrqSpinLockGuard lk(p->lock);
            const u64 bytes = as<u64>(pages) * as<u64>(kPageSize);
            if (bytes > kUserShmBase - p->vm.anon_cursor) return sys_err_code(ErrorCode::OutOfRange);
            va_base = p->vm.anon_cursor;
            if (!track_vm_region(p->vm, VmRegionKind::Anon, va_base, pages)) {
                return sys_err_code(ErrorCode::Overflow);
            }
            p->vm.anon_cursor += bytes + as<u64>(kPageSize); // Leave 1 guard page between allocations
        }
        for (usize i = 0u; i < pages; ++i) {
            const u64 pa = g_proc_pages->alloc_page();
            if (pa == 0u) {
                for (usize j = 0u; j < i; ++j) {
                    if (const auto prev_pa = mmu_user_unmap_page(p->vm.root_pt_phys,
                                                                 va_base + as<u64>(j) * as<u64>(kPageSize))) {
                        keel::discard(g_proc_pages->free_pages(*prev_pa, 1u));
                    }
                }
                IrqSpinLockGuard lk(p->lock);
                untrack_vm_region_locked(p->vm, VmRegionKind::Anon, va_base);
                return sys_err_code(ErrorCode::OutOfRange);
            }
            mem_zero(phys_to_virt(pa), kPageSize);
            const Error me = mmu_user_map_page(*g_proc_pages, p->vm.root_pt_phys,
                                               va_base + as<u64>(i) * as<u64>(kPageSize), pa, perms);
            if (me.is_err()) {
                keel::discard(g_proc_pages->free_pages(pa, 1u));
                for (usize j = 0u; j < i; ++j) {
                    if (const auto prev_pa = mmu_user_unmap_page(p->vm.root_pt_phys,
                                                                 va_base + as<u64>(j) * as<u64>(kPageSize))) {
                        keel::discard(g_proc_pages->free_pages(*prev_pa, 1u));
                    }
                }
                IrqSpinLockGuard lk(p->lock);
                untrack_vm_region_locked(p->vm, VmRegionKind::Anon, va_base);
                return sys_err_code(me.code);
            }
        }
        return as<i64>(va_base);
    }

    case SyscallId::VmFree: {
        const u64 va_base = a0;
        const usize pages = as<usize>(a1);
        IrqSpinLockGuard lk(p->lock);
        for (usize i = 0u; i < kMaxVmRegions; ++i) {
            VmRegion& r = p->vm.regions[i];
            if (r.used && r.kind == VmRegionKind::Anon && r.base_va == va_base && r.page_count == pages) {
                for (usize pg = 0u; pg < r.page_count; ++pg) {
                    const auto pa = mmu_user_unmap_page(p->vm.root_pt_phys,
                                                        r.base_va + as<u64>(pg) * as<u64>(kPageSize));
                    if (pa.has_value()) keel::discard(g_proc_pages->free_pages(*pa, 1u));
                }
                r = VmRegion{};
                return 0;
            }
        }
        return sys_err_code(ErrorCode::NotFound);
    }

    case SyscallId::ShmCreateOrOpen: {
        FixedString<kMaxNameCopy> name{};
        const Error ce = copy_user_name(a0, as<usize>(a1), name);
        if (ce.is_err()) return sys_err_code(ce.code);
        auto sr = shm_create_or_open(name.as_ref(), as<usize>(a2), a3 != 0u);
        if (sr.is_err()) return sys_err_code(sr.error().code);
        HandleSlot slot{};
        slot.kind = HandleKind::Shm;
        slot.rights = kRightRead | kRightWrite | kRightMap;
        slot.shm = sr.value();
        const i64 hid = alloc_handle_slot(*p, slot);
        if (hid < 0) shm_release(sr.value());
        return hid;
    }

    case SyscallId::ShmMap: {
        if (a0 >= kMaxUserHandles) return sys_err_code(ErrorCode::InvalidArgument);
        ShmObject* shm = nullptr;
        {
            IrqSpinLockGuard lk(p->lock);
            const HandleSlot& s = p->handles[as<usize>(a0)];
            if (s.kind != HandleKind::Shm || (s.rights & kRightMap) == 0u || !s.shm) {
                return sys_err_code(ErrorCode::InvalidArgument);
            }
            shm = s.shm;
            shm_retain(shm);
        }
        const usize pages = shm_page_count(shm);
        if (pages == 0u || pages > kMaxShmPagesPerMap) {
            shm_release(shm);
            return sys_err_code(ErrorCode::InvalidArgument);
        }
        const PagePerms perms = (a1 != 0u) ? PagePerms::user_rw() : PagePerms::user_ro();
        u64 va_base = 0u;
        {
            IrqSpinLockGuard lk(p->lock);
            const u64 bytes = as<u64>(pages) * as<u64>(kPageSize);
            const u64 shm_limit = kUserStackTop - 16ULL * 1024ULL * 1024ULL;
            if (bytes > shm_limit - p->vm.shm_cursor) {
                shm_release(shm);
                return sys_err_code(ErrorCode::OutOfRange);
            }
            va_base = p->vm.shm_cursor;
            if (!track_vm_region(p->vm, VmRegionKind::Shm, va_base, pages, shm)) {
                shm_release(shm);
                return sys_err_code(ErrorCode::Overflow);
            }
            p->vm.shm_cursor += bytes + as<u64>(kPageSize);
        }
        for (usize i = 0u; i < pages; ++i) {
            const u64 pa = shm_page_phys(shm, i);
            const Error me = mmu_user_map_page(*g_proc_pages, p->vm.root_pt_phys,
                                               va_base + as<u64>(i) * as<u64>(kPageSize), pa, perms);
            if (me.is_err()) {
                for (usize j = 0u; j < i; ++j) {
                    keel::discard(mmu_user_unmap_page(p->vm.root_pt_phys,
                                                      va_base + as<u64>(j) * as<u64>(kPageSize)));
                }
                {
                    IrqSpinLockGuard lk(p->lock);
                    untrack_vm_region_locked(p->vm, VmRegionKind::Shm, va_base);
                }
                shm_release(shm);
                return sys_err_code(me.code);
            }
        }
        return as<i64>(va_base);
    }

    case SyscallId::ShmUnmap: {
        const u64 va_base = a0;
        ShmObject* to_rel = nullptr;
        {
            IrqSpinLockGuard lk(p->lock);
            for (usize i = 0u; i < kMaxVmRegions; ++i) {
                VmRegion& r = p->vm.regions[i];
                if (r.used && r.kind == VmRegionKind::Shm && r.base_va == va_base) {
                    for (usize pg = 0u; pg < r.page_count; ++pg) {
                        keel::discard(mmu_user_unmap_page(p->vm.root_pt_phys,
                                                          r.base_va + as<u64>(pg) * as<u64>(kPageSize)));
                    }
                    to_rel = r.shm;
                    r = VmRegion{};
                    break;
                }
            }
        }
        if (!to_rel) return sys_err_code(ErrorCode::NotFound);
        shm_release(to_rel);
        return 0;
    }

    case SyscallId::ChannelCreateOrOpen: {
        FixedString<kMaxNameCopy> name{};
        const Error ce = copy_user_name(a0, as<usize>(a1), name);
        if (ce.is_err()) return sys_err_code(ce.code);
        u8 endpoint = 0u;
        auto cr = ipc_channel_create_or_open(name.as_ref(), a2 != 0u, endpoint);
        if (cr.is_err()) return sys_err_code(cr.error().code);
        HandleSlot slot{};
        slot.kind = HandleKind::Channel;
        slot.rights = kRightRead | kRightWrite;
        slot.chan = cr.value();
        slot.chan_endpoint = endpoint;
        const i64 hid = alloc_handle_slot(*p, slot);
        if (hid < 0) ipc_channel_release(cr.value());
        return hid;
    }

    case SyscallId::ChannelSend: {
        if (a0 >= kMaxUserHandles) return sys_err_code(ErrorCode::InvalidArgument);
        IpcChannel* ch = nullptr;
        u8 ep = 0u;
        {
            IrqSpinLockGuard lk(p->lock);
            const HandleSlot& s = p->handles[as<usize>(a0)];
            if (s.kind != HandleKind::Channel || (s.rights & kRightWrite) == 0u || !s.chan) {
                return sys_err_code(ErrorCode::InvalidArgument);
            }
            ch = s.chan;
            ep = s.chan_endpoint;
            ipc_channel_retain(ch);
        }
        const usize len = as<usize>(a2);
        if (len > kMaxIpcMessageBytes) {
            ipc_channel_release(ch);
            return sys_err_code(ErrorCode::Overflow);
        }
        Array<u8> buf(default_allocator());
        buf.resize(len);
        if (len > 0u) {
            const Error ce = copy_from_user(buf.data(), a1, len);
            if (ce.is_err()) {
                ipc_channel_release(ch);
                return sys_err_code(ce.code);
            }
        }
        const Error se = ipc_channel_send(ch, ep, buf.as_ref(), a3);
        ipc_channel_release(ch);
        return se.is_ok() ? 0 : sys_err_code(se.code);
    }

    case SyscallId::ChannelRecv: {
        if (a0 >= kMaxUserHandles) return sys_err_code(ErrorCode::InvalidArgument);
        IpcChannel* ch = nullptr;
        u8 ep = 0u;
        {
            IrqSpinLockGuard lk(p->lock);
            const HandleSlot& s = p->handles[as<usize>(a0)];
            if (s.kind != HandleKind::Channel || (s.rights & kRightRead) == 0u || !s.chan) {
                return sys_err_code(ErrorCode::InvalidArgument);
            }
            ch = s.chan;
            ep = s.chan_endpoint;
            ipc_channel_retain(ch);
        }
        const usize cap = keel::min<usize>(as<usize>(a2), kMaxIpcMessageBytes);
        Array<u8> buf(default_allocator());
        buf.resize(cap);
        auto rr = ipc_channel_recv(ch, ep, buf.as_mut_ref(), a3);
        ipc_channel_release(ch);
        if (rr.is_err()) return sys_err_code(rr.error().code);
        const usize got = rr.value();
        if (got > 0u) {
            const Error ce = copy_to_user(a1, buf.data(), got);
            if (ce.is_err()) return sys_err_code(ce.code);
        }
        return as<i64>(got);
    }

    case SyscallId::RandomBytes: {
        const usize len = as<usize>(a1);
        if (len > kMaxIoBounce) return sys_err_code(ErrorCode::Overflow);
        u8 tmp[kMaxIoBounce]{};
        const Error re = hw_random_bytes(MutByteRef(tmp, len));
        if (re.is_err()) return sys_err_code(re.code);
        const Error ce = copy_to_user(a0, tmp, len);
        return ce.is_ok() ? as<i64>(len) : sys_err_code(ce.code);
    }

    case SyscallId::TcpConnect:
    case SyscallId::ProcSpawn:
    case SyscallId::ProcWait:
        return sys_err_code(ErrorCode::NotSupported);
    }
    return sys_err_code(ErrorCode::NotSupported);
}

Result<void*> process_spawn_elf(ByteRef elf_bytes,
                                ArrayRef<StringRef> argv,
                                const UserProcessSpawnOptions& opts) noexcept {
    if (!g_proc_pages || !mmu_is_active() || !sched_is_active()) {
        return Error{ErrorCode::NotSupported, 0};
    }

    Allocator* sys = system_allocator();
    void* mem = sys->try_alloc_bytes(sizeof(UserProcess), alignof(UserProcess));
    if (!mem) return Error{ErrorCode::OutOfRange, 0};
    auto* p = ::new (mem) UserProcess{};
    p->pid = g_next_pid.fetch_add(1u, MemoryOrder::Relaxed);
    p->start_ns = monotonic_ns();
    p->capture_stdout = opts.capture_stdout;
    p->capture_stderr = opts.capture_stderr;
    p->merge_stderr = opts.merge_stderr;
    p->max_output_bytes = opts.max_output_bytes;
    if (!opts.stdin_data.empty()) {
        p->stdin_buf.append(opts.stdin_data);
    }
    p->cwd = String::from(opts.cwd, sys);
    for (usize i = 0u; i < argv.size() && i < kMaxArgvCount; ++i) {
        p->args.push_back(String::from(argv[i], sys));
    }

    // Standard capability handles 0, 1, 2.
    p->handles[0] = HandleSlot{HandleKind::Stdin, kRightRead};
    p->handles[1] = HandleSlot{HandleKind::Stdout, kRightWrite};
    p->handles[2] = HandleSlot{HandleKind::Stderr, kRightWrite};

    // Create isolated lower-half page table root.
    auto root_res = mmu_create_user_root(*g_proc_pages);
    if (root_res.is_err()) {
        process_release(p);
        return root_res.error();
    }
    p->vm.root_pt_phys = root_res.value();

    // Load ELF64 PIE segments with strict W^X + RELRO.
    const Error le = load_elf_into_user_vm(p->vm, elf_bytes);
    if (le.is_err()) {
        process_release(p);
        return le;
    }

    // Allocate Guard-Paged user stack and populate argc/argv.
    const Error se = setup_user_stack(p->vm, p->args);
    if (se.is_err()) {
        process_release(p);
        return se;
    }

    // Caller holds ref 1; spawned thread holds ref 2.
    process_retain(p);
    g_active_procs.fetch_add(1u, MemoryOrder::Release);
    const StringRef tname = (!argv.empty() && !argv[0].empty()) ? argv[0] : StringRef("kapp");
    auto tr = sched_spawn_thread(&user_thread_entry, p, tname, 32u);
    if (tr.is_err()) {
        g_active_procs.fetch_sub(1u, MemoryOrder::Release);
        process_release(p); // drop thread ref
        process_release(p); // drop caller ref
        return tr.error();
    }
    keel::discard(sched_detach_thread(tr.value()));
    return static_cast<void*>(p);
}

Result<void*> process_spawn_file(StringRef path,
                                 ArrayRef<StringRef> argv,
                                 const UserProcessSpawnOptions& opts) noexcept {
    auto data_res = fs_read_file(path);
    if (data_res.is_err()) return data_res.error();
    return process_spawn_elf(data_res.value().as_ref(), argv, opts);
}

u64 process_handle_pid(const void* proc_handle) noexcept {
    if (!proc_handle) return 0u;
    return static_cast<const UserProcess*>(proc_handle)->pid;
}

Result<Optional<i32>> process_try_wait(void* proc_handle) noexcept {
    if (!proc_handle) return Error{ErrorCode::InvalidArgument, 0};
    auto* p = static_cast<UserProcess*>(proc_handle);
    if (p->exited.load(MemoryOrder::Acquire)) {
        return Optional<i32>(p->exit_code);
    }
    return Optional<i32>(kNullOpt);
}

Result<i32> process_wait_for_ms(void* proc_handle, u64 timeout_ms) noexcept {
    if (!proc_handle) return Error{ErrorCode::InvalidArgument, 0};
    auto* p = static_cast<UserProcess*>(proc_handle);
    const u64 deadline = (timeout_ms > 0u) ? (monotonic_ns() + timeout_ms * 1000000ULL) : 0u;
    for (;;) {
        const u32 seq = p->exit_seq.load(MemoryOrder::Acquire);
        if (p->exited.load(MemoryOrder::Acquire)) {
            break;
        }
        if (timeout_ms > 0u && monotonic_ns() >= deadline) {
            return Error{ErrorCode::TimedOut, 0};
        }
        keel::discard(p->exit_wq.wait_if_equal(p->exit_seq, seq, deadline));
    }
    sched_reap_detached();
    return p->exit_code;
}

Error process_kill_handle(void* proc_handle) noexcept {
    if (!proc_handle) return Error{ErrorCode::InvalidArgument, 0};
    auto* p = static_cast<UserProcess*>(proc_handle);
    p->kill_requested.store(true, MemoryOrder::Release);
    return Error::ok();
}

Result<UserProcessOutput> process_collect_output(void* proc_handle, Allocator* alloc) {
    if (!proc_handle) return Error{ErrorCode::InvalidArgument, 0};
    auto* p = static_cast<UserProcess*>(proc_handle);
    Allocator* a = alloc ? alloc : default_allocator();
    UserProcessOutput out{};
    out.exit_code = p->exit_code;
    IrqSpinLockGuard lk(p->lock);
    out.stdout_text = String::from(
        StringRef(reinterpret_cast<const char*>(p->stdout_buf.data()), p->stdout_buf.size()), a);
    out.stderr_text = String::from(
        StringRef(reinterpret_cast<const char*>(p->stderr_buf.data()), p->stderr_buf.size()), a);
    return out;
}

void process_close_handle(void* proc_handle) noexcept {
    if (!proc_handle) return;
    process_release(static_cast<UserProcess*>(proc_handle));
}

usize process_active_count() noexcept {
    return g_active_procs.load(MemoryOrder::Acquire);
}

} // namespace keel::bare

#endif // KEEL_FREESTANDING
