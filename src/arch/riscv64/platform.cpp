#include "keel/bare/arch.h"
#include "keel/bare/board.h"
#include "keel/bare/cpu.h"
#include "keel/bare/fdt.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/irq.h"
#include "keel/bare/kmod.h"
#include "keel/bare/mmu.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/process.h"
#include "keel/bare/ramfb.h"
#include "keel/bare/random.h"
#include "keel/bare/sched.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/syscall_abi.h"
#include "keel/bare/tls.h"
#include "keel/format.h"
#include "keel/number.h"

namespace keel::bare {
void freestanding_init_heap(void* base, usize size_bytes) noexcept;
void freestanding_bind_page_allocator(PageBitmapAllocator& pages) noexcept;
Error riscv64_init_mmu(PageBitmapAllocator& pages, ArrayRef<MemRange> ram_ranges, bool enable_svpbmt) noexcept;
Error riscv64_map_mmio_2m_range(u64 phys_addr, u64 size_bytes) noexcept;
bool riscv64_try_recover_fault_probe(u64 scause, u64 stval, u64& sepc) noexcept;
void riscv64_handle_interrupt(u64 cause_code) noexcept;
const FdtSummary& riscv64_fdt_summary() noexcept;
} // namespace keel::bare

extern "C" {
using InitFn = void (*)();
extern keel::u8 __image_start[];
extern keel::u8 __heap_start[];
extern InitFn __init_array_start[];
extern InitFn __init_array_end[];
keel::i32 bare_riscv64_user_copy(void* dst, const void* src, keel::usize len) noexcept;
keel::i32 bare_kernel_main(keel::bare::PageBitmapAllocator& phys_pages,
                           const keel::bare::FramebufferInfo* fb) noexcept;
}

namespace keel::bare {

namespace {

constexpr u64 kDefaultNs16550Phys = 0x10000000ULL;
constexpr u64 kDefaultSifiveTestPhys = 0x00100000ULL;
constexpr u64 kDefaultTimebaseHz = 10000000ULL;
constexpr u64 kSbiEidSrst = 0x53525354ULL;

constinit u64 g_uart_phys = kDefaultNs16550Phys;
constinit u64 g_sifive_test_phys = kDefaultSifiveTestPhys;
constinit u64 g_timebase_hz = kDefaultTimebaseHz;

constexpr usize kBootHeapBytes = 8u * 1024u * 1024u;
constexpr usize kBootBitmapWords = 65536u; // 512 KiB .bss -> manages up to 16 GiB of 4 KiB pages

alignas(64) u64 g_boot_bitmap[kBootBitmapWords]{};
constinit PageBitmapAllocator g_boot_pages{};
constinit FdtSummary g_fdt_summary{};
constinit DmaBuffer g_ramfb_dma{};
constinit FramebufferInfo g_fb_info{};
constinit IrqSpinLock g_rng_lock{};
constinit u64 g_vrng_phys = 0u;
constinit u64 g_rng_state[4]{};
constinit bool g_rng_seeded = false;

struct Riscv64TrapFrame {
    u64 regs[31]; // x1(ra)..x31(t6) at indices 0..30 (offsets 0..240)
    u64 sstatus;  // 248
    u64 sepc;     // 256
    u64 scause;   // 264
    u64 stval;    // 272
    u64 fcsr;     // 280
    u64 fregs[32];// 288..536
};
static_assert(sizeof(Riscv64TrapFrame) == 544u, "Riscv64TrapFrame layout must match boot.S");

[[nodiscard]] volatile u8* mmio8(u64 phys_addr) noexcept {
    if (mmu_is_active()) {
        return reinterpret_cast<volatile u8*>(as<usize>(kHhdmOffset + phys_addr));
    }
    return reinterpret_cast<volatile u8*>(as<usize>(phys_addr));
}

[[nodiscard]] volatile u32* mmio32(u64 phys_addr) noexcept {
    if (mmu_is_active()) {
        return reinterpret_cast<volatile u32*>(as<usize>(kHhdmOffset + phys_addr));
    }
    return reinterpret_cast<volatile u32*>(as<usize>(phys_addr));
}

void uart_put_char(char c) noexcept {
    volatile u8* lsr = mmio8(g_uart_phys + 5u);
    volatile u8* thr = mmio8(g_uart_phys + 0u);
    while ((*lsr & 0x20u) == 0u) {
        cpu_relax();
    }
    *thr = as<u8>(c);
}

void write_hex_u64(u64 val) noexcept {
    char buf[32]{};
    console_write("0x");
    console_write(format_u64_to(val, 16, false, MutStringRef(buf, sizeof(buf))));
}

void run_global_constructors() noexcept {
    for (InitFn* fn = __init_array_start; fn < __init_array_end; ++fn) {
        if (*fn) {
            (*fn)();
        }
    }
}

struct VirtqDesc {
    u64 addr;
    u32 len;
    u16 flags;
    u16 next;
};

struct VirtqAvail {
    u16 flags;
    u16 idx;
    u16 ring[8];
};

struct VirtqUsedElem {
    u32 id;
    u32 len;
};

struct VirtqUsed {
    u16 flags;
    u16 idx;
    VirtqUsedElem ring[8];
};

[[nodiscard]] u64 splitmix64(u64& x) noexcept {
    x += 0x9E3779B97F4A7C15ULL;
    u64 z = x;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

// Called with g_rng_lock held when no virtio-rng MMIO device is present.
Error fallback_pool_random(MutByteRef out) noexcept {
    if (!g_rng_seeded) {
        g_rng_seeded = true;
        if (g_fdt_summary.has_rng_seed) {
            mem_copy(g_rng_state, g_fdt_summary.rng_seed.data(), sizeof(g_rng_state));
        }
        u64 t = monotonic_ticks() ^ 0xA5A55A5A3C3CC3C3ULL;
        for (usize i = 0u; i < 4u; ++i) {
            g_rng_state[i] ^= splitmix64(t);
        }
    }
    usize pos = 0u;
    while (pos < out.size()) {
        u64 mix = g_rng_state[pos & 3u] ^ monotonic_ticks();
        g_rng_state[pos & 3u] = splitmix64(mix);
        const u64 val = g_rng_state[pos & 3u] ^ splitmix64(g_rng_state[(pos + 1u) & 3u]);
        const usize take = ((out.size() - pos) < 8u) ? (out.size() - pos) : 8u;
        mem_copy(out.data() + pos, &val, take);
        pos += take;
    }
    return Error::ok();
}

// Called with g_rng_lock held.
Error virtio_rng_read(MutByteRef out) noexcept {
    constexpr u32 kVirtioMagic = 0x74726976u;
    constexpr u32 kVirtioRngDeviceId = 4u;
    constexpr u16 kQueueSize = 8u;

    u64 dev_base = 0u;
    u32 version = 0u;
    for (usize i = 0u; i < g_fdt_summary.virtio_mmio_count; ++i) {
        const u64 cand = g_fdt_summary.virtio_mmio_bases[i];
        if (*mmio32(cand + 0x000u) == kVirtioMagic && *mmio32(cand + 0x008u) == kVirtioRngDeviceId) {
            dev_base = cand;
            version = *mmio32(cand + 0x004u);
            break;
        }
    }
    if (dev_base == 0u || (version != 1u && version != 2u)) {
        return Error{ErrorCode::NotSupported, 0};
    }

    if (g_vrng_phys == 0u) {
        g_vrng_phys = g_boot_pages.alloc_pages(3u, 1u);
        if (g_vrng_phys == 0u) {
            return Error{ErrorCode::OutOfRange, 0};
        }
    }
    const u64 q_phys = g_vrng_phys;
    u8* q_virt = static_cast<u8*>(phys_to_virt(q_phys));
    mem_zero(q_virt, 3u * kPageSize);

    auto* desc = reinterpret_cast<VirtqDesc*>(q_virt);
    auto* avail = reinterpret_cast<VirtqAvail*>(q_virt + sizeof(VirtqDesc) * kQueueSize);
    auto* used = reinterpret_cast<VirtqUsed*>(q_virt + kPageSize);
    u8* buf_virt = q_virt + 2u * kPageSize;
    const u64 buf_phys = q_phys + 2u * kPageSize;

    *mmio32(dev_base + 0x070u) = 0u;
    *mmio32(dev_base + 0x070u) = 1u;
    *mmio32(dev_base + 0x070u) = 3u;

    if (version == 1u) {
        *mmio32(dev_base + 0x028u) = as<u32>(kPageSize);
        *mmio32(dev_base + 0x020u) = 0u;
    } else {
        *mmio32(dev_base + 0x024u) = 0u;
        *mmio32(dev_base + 0x020u) = 0u;
        *mmio32(dev_base + 0x070u) = 11u;
        if ((*mmio32(dev_base + 0x070u) & 8u) == 0u) {
            *mmio32(dev_base + 0x070u) = 0u;
            return Error{ErrorCode::NotSupported, 0};
        }
    }

    *mmio32(dev_base + 0x030u) = 0u;
    if (*mmio32(dev_base + 0x034u) < kQueueSize) {
        *mmio32(dev_base + 0x070u) = 0u;
        return Error{ErrorCode::IoError, 0};
    }
    *mmio32(dev_base + 0x038u) = kQueueSize;

    if (version == 1u) {
        *mmio32(dev_base + 0x03Cu) = as<u32>(kPageSize);
        *mmio32(dev_base + 0x040u) = as<u32>(q_phys >> 12);
    } else {
        const u64 desc_pa = q_phys;
        const u64 avail_pa = q_phys + sizeof(VirtqDesc) * kQueueSize;
        const u64 used_pa = q_phys + kPageSize;
        *mmio32(dev_base + 0x080u) = as<u32>(desc_pa & 0xFFFFFFFFULL);
        *mmio32(dev_base + 0x084u) = as<u32>(desc_pa >> 32);
        *mmio32(dev_base + 0x090u) = as<u32>(avail_pa & 0xFFFFFFFFULL);
        *mmio32(dev_base + 0x094u) = as<u32>(avail_pa >> 32);
        *mmio32(dev_base + 0x0A0u) = as<u32>(used_pa & 0xFFFFFFFFULL);
        *mmio32(dev_base + 0x0A4u) = as<u32>(used_pa >> 32);
        *mmio32(dev_base + 0x044u) = 1u;
    }

    *mmio32(dev_base + 0x070u) = (version == 1u) ? 7u : 15u;

    usize filled = 0u;
    u16 next_avail = 0u;
    while (filled < out.size()) {
        const usize want = ((out.size() - filled) < kPageSize) ? (out.size() - filled) : kPageSize;
        desc[0].addr = buf_phys;
        desc[0].len = as<u32>(want);
        desc[0].flags = 2u;
        desc[0].next = 0u;

        avail->ring[next_avail % kQueueSize] = 0u;
        asm volatile("fence ow, ow" ::: "memory");
        ++next_avail;
        avail->idx = next_avail;
        asm volatile("fence iorw, iorw" ::: "memory");

        *mmio32(dev_base + 0x050u) = 0u;

        u32 spins = 0u;
        while (*static_cast<const volatile u16*>(&used->idx) != next_avail) {
            cpu_relax();
            if (++spins > 10000000u) {
                *mmio32(dev_base + 0x070u) = 0u;
                return Error{ErrorCode::TimedOut, 0};
            }
        }
        asm volatile("fence ir, ir" ::: "memory");
        const usize got = as<usize>(used->ring[(next_avail - 1u) % kQueueSize].len);
        const usize copy_n = (got > 0u && got <= want) ? got : want;
        mem_copy(out.data() + filled, buf_virt, copy_n);
        filled += copy_n;
    }

    *mmio32(dev_base + 0x070u) = 0u;
    return Error::ok();
}

} // namespace

const FdtSummary& riscv64_fdt_summary() noexcept { return g_fdt_summary; }

StringRef boot_cmdline() noexcept { return g_fdt_summary.bootargs.as_ref(); }

void console_write(StringRef text) noexcept {
    for (usize i = 0u; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\n') {
            uart_put_char('\r');
        }
        uart_put_char(c);
    }
}

u64 monotonic_ticks() noexcept {
    u64 val = 0u;
    asm volatile("csrr %0, time" : "=r"(val));
    return val;
}

u64 monotonic_freq_hz() noexcept {
    return g_timebase_hz;
}

Error hw_random_bytes(MutByteRef out) noexcept {
    if (out.empty()) return Error::ok();
    IrqSpinLockGuard guard(g_rng_lock);
    const Error e = virtio_rng_read(out);
    if (e.code == ErrorCode::NotSupported) {
        return fallback_pool_random(out);
    }
    return e;
}

[[noreturn]] void halt_forever() noexcept {
    for (;;) {
        asm volatile("wfi");
    }
}

[[noreturn]] void qemu_exit(bool success) noexcept {
    if (g_sifive_test_phys != 0u) {
        // SiFive test finisher: 0x5555 = FINISHER_PASS (exit 0), 0x13333 = FINISHER_FAIL (exit 1).
        *mmio32(g_sifive_test_phys) = success ? 0x5555u : 0x13333u;
    }
    // Fallback: OpenSBI System Reset extension (SRST shutdown).
    register u64 a0 asm("a0") = 0u; // SBI_SRST_RESET_TYPE_SHUTDOWN
    register u64 a1 asm("a1") = success ? 0u : 1u;
    register u64 a6 asm("a6") = 0u;
    register u64 a7 asm("a7") = kSbiEidSrst;
    asm volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a6), "r"(a7) : "memory");
    halt_forever();
}

Error copy_from_user(void* kernel_dst, u64 user_src_va, usize len) noexcept {
    if (len == 0u) return Error::ok();
    if (!kernel_dst || user_src_va < kUserRegionBase || user_src_va >= kUserSpaceLimit) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (as<u64>(len) > kUserSpaceLimit - user_src_va) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const i32 rc = bare_riscv64_user_copy(kernel_dst,
                                          reinterpret_cast<const void*>(as<usize>(user_src_va)),
                                          len);
    return (rc == 0) ? Error::ok() : Error{ErrorCode::InvalidArgument, 0};
}

Error copy_to_user(u64 user_dst_va, const void* kernel_src, usize len) noexcept {
    if (len == 0u) return Error::ok();
    if (!kernel_src || user_dst_va < kUserRegionBase || user_dst_va >= kUserSpaceLimit) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (as<u64>(len) > kUserSpaceLimit - user_dst_va) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const i32 rc = bare_riscv64_user_copy(reinterpret_cast<void*>(as<usize>(user_dst_va)),
                                          kernel_src,
                                          len);
    return (rc == 0) ? Error::ok() : Error{ErrorCode::InvalidArgument, 0};
}

} // namespace keel::bare

extern "C" void bare_riscv64_handle_trap(keel::bare::Riscv64TrapFrame* frame) noexcept {
    if (!frame) {
        keel::bare::qemu_exit(false);
    }
    const bool from_user = (frame->sstatus & (keel::u64{1} << 8)) == 0u;
    const bool is_interrupt = (frame->scause >> 63) != 0u;
    const keel::u64 cause = frame->scause & 0x7FFFFFFFFFFFFFFFULL;

    if (is_interrupt) {
        keel::bare::riscv64_handle_interrupt(cause);
        // Hardware moves pre-trap SIE into SPIE (bit 5) and clears SIE (bit 1) on trap entry.
        if ((frame->sstatus & (keel::u64{1} << 5)) != 0u || from_user) {
            keel::bare::sched_preempt_from_irq();
        }
        if (from_user) {
            keel::bare::user_process_check_pending_kill_on_return();
        }
        return;
    }

    if (from_user) {
        if (cause == 8u) { // Environment call from U-mode
            frame->sepc += 4u;
            // TrapFrame regs[idx] = x(idx+1): a0=regs[9], a1=regs[10], ..., a7=regs[16]
            keel::bare::local_irq_enable();
            const keel::i64 ret = keel::bare::kernel_dispatch_syscall(
                frame->regs[16],
                frame->regs[9], frame->regs[10], frame->regs[11],
                frame->regs[12], frame->regs[13], frame->regs[14]
            );
            keel::bare::local_irq_disable();
            frame->regs[9] = keel::as<keel::u64>(ret);
            keel::bare::user_process_check_pending_kill_on_return();
            return;
        }
        keel::bare::user_process_terminate_from_trap(
            keel::bare::kUserFaultExitCode, frame->sepc, frame->stval
        );
    }

    if (keel::bare::riscv64_try_recover_fault_probe(cause, frame->stval, frame->sepc)) {
        return;
    }
    {
        keel::u64 fix_pc = 0u;
        if ((cause == 5u || cause == 7u || cause == 13u || cause == 15u) &&
            keel::bare::sched_try_recover_user_copy_fault(fix_pc)) {
            frame->sepc = fix_pc;
            return;
        }
    }

    char num[32]{};
    keel::bare::console_write("\n[KEEL-BARE] PANIC: RISC-V exception scause=");
    keel::bare::console_write(
        keel::format_u64_to(frame->scause, 10, false, keel::MutStringRef(num, sizeof(num)))
    );
    keel::bare::console_write(" sepc=");
    keel::bare::write_hex_u64(frame->sepc);
    keel::bare::console_write(" stval=");
    keel::bare::write_hex_u64(frame->stval);
    keel::bare::console_write(" cpu=");
    keel::bare::console_write(
        keel::format_u64_to(keel::bare::current_cpu_id(), 10, false, keel::MutStringRef(num, sizeof(num)))
    );
    keel::bare::console_write("\n");
    keel::bare::qemu_exit(false);
}

extern "C" void bare_riscv64_entry(keel::u64 hart_id, keel::u64 dtb_phys) noexcept {
    // 1. Parse DTB before initializing fine-grained Sv48 MMU.
    keel::usize dtb_size = 0u;
    if (dtb_phys != 0u) {
        const auto sz_res = keel::bare::fdt_total_size(reinterpret_cast<const void*>(keel::as<keel::usize>(dtb_phys)));
        if (sz_res.is_ok()) {
            dtb_size = sz_res.value();
            const keel::ByteRef blob(reinterpret_cast<const keel::u8*>(keel::as<keel::usize>(dtb_phys)),
                                     dtb_size);
            const auto fdt_res = keel::bare::parse_fdt_summary(blob);
            if (fdt_res.is_ok()) {
                keel::bare::g_fdt_summary = fdt_res.value();
                if (keel::bare::g_fdt_summary.ns16550a_base != 0u) {
                    keel::bare::g_uart_phys = keel::bare::g_fdt_summary.ns16550a_base;
                }
                if (keel::bare::g_fdt_summary.sifive_test_base != 0u) {
                    keel::bare::g_sifive_test_phys = keel::bare::g_fdt_summary.sifive_test_base;
                }
                if (keel::bare::g_fdt_summary.timebase_freq_hz != 0u) {
                    keel::bare::g_timebase_hz = keel::bare::g_fdt_summary.timebase_freq_hz;
                }
            }
        }
    }

    const keel::bare::MemRange fallback_ram{0x80000000ULL, 256ULL * 1024ULL * 1024ULL};
    const keel::ArrayRef<keel::bare::MemRange> ram_slice =
        (keel::bare::g_fdt_summary.ram_range_count > 0u)
            ? keel::ArrayRef<keel::bare::MemRange>(keel::bare::g_fdt_summary.ram_ranges.data(),
                                                   keel::bare::g_fdt_summary.ram_range_count)
            : keel::ArrayRef<keel::bare::MemRange>(&fallback_ram, 1u);
    keel::u64 total_ram_bytes = 0u;
    for (keel::usize i = 0u; i < ram_slice.size(); ++i) {
        total_ram_bytes += ram_slice[i].size;
    }

    // 2. Initialize early heap and harvest all usable physical RAM spans from FDT.
    keel::u64 heap_addr = keel::bare::align_up_page_u64(reinterpret_cast<keel::u64>(__heap_start));
    if (dtb_phys != 0u && dtb_size > 0u) {
        const keel::u64 dtb_end = keel::bare::align_up_page_u64(dtb_phys + keel::as<keel::u64>(dtb_size));
        if (heap_addr < dtb_end && dtb_phys < heap_addr + keel::as<keel::u64>(keel::bare::kBootHeapBytes)) {
            heap_addr = dtb_end;
        }
    }
    keel::bare::freestanding_init_heap(reinterpret_cast<void*>(keel::as<keel::usize>(heap_addr)),
                                       keel::bare::kBootHeapBytes);

    keel::StaticArray<keel::bare::PhysRange, keel::bare::FdtSummary::kMaxRamRanges> phys_spans{};
    keel::usize span_n = 0u;
    for (keel::usize i = 0u; i < ram_slice.size() && span_n < phys_spans.size(); ++i) {
        if (ram_slice[i].size > 0u) {
            phys_spans[span_n++] = keel::bare::PhysRange{ram_slice[i].base, ram_slice[i].size};
        }
    }
    const keel::Error err = keel::bare::g_boot_pages.init_spans(
        keel::ArrayRef<keel::bare::PhysRange>(phys_spans.data(), span_n),
        keel::MutArrayRef<keel::u64>(keel::bare::g_boot_bitmap, keel::bare::kBootBitmapWords)
    );
    if (err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize boot PageBitmapAllocator\n");
        keel::bare::qemu_exit(false);
    }

    // Reserve OpenSBI [0x80000000 .. 0x80200000), kernel image, early stack, early heap, DTB, and FDT reserved ranges.
    const keel::u64 img_start = reinterpret_cast<keel::u64>(__image_start);
    const keel::u64 boot_end = heap_addr + keel::as<keel::u64>(keel::bare::kBootHeapBytes);
    if (img_start > 0x80000000ULL) {
        keel::bare::g_boot_pages.reserve_range(0x80000000ULL, img_start - 0x80000000ULL);
    }
    if (boot_end > img_start) {
        keel::bare::g_boot_pages.reserve_range(img_start, boot_end - img_start);
    }
    if (dtb_phys != 0u && dtb_size > 0u) {
        keel::bare::g_boot_pages.reserve_range(dtb_phys, keel::as<keel::u64>(dtb_size));
    }
    for (keel::usize i = 0u; i < keel::bare::g_fdt_summary.reserved_range_count; ++i) {
        const auto& rsv = keel::bare::g_fdt_summary.reserved_ranges[i];
        keel::bare::g_boot_pages.reserve_range(rsv.base, rsv.size);
    }

    // 3. Switch from bootstrap gigapages to fine-grained Higher-Half Sv48 4-level MMU (W^X + HHDM + Null trap).
    const keel::Error mmu_err = keel::bare::riscv64_init_mmu(
        keel::bare::g_boot_pages, ram_slice, keel::bare::g_fdt_summary.riscv_has_svpbmt
    );
    if (mmu_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize RISC-V Sv48 MMU\n");
        keel::bare::qemu_exit(false);
    }
    keel::bare::freestanding_bind_page_allocator(keel::bare::g_boot_pages);
    if (keel::bare::g_fdt_summary.pcie_ecam_base != 0u && keel::bare::g_fdt_summary.pcie_ecam_size != 0u) {
        keel::discard(keel::bare::riscv64_map_mmio_2m_range(
            keel::bare::g_fdt_summary.pcie_ecam_base,
            keel::bare::g_fdt_summary.pcie_ecam_size
        ));
    }

    // 4. Initialize BSP CpuLocal (`gp`) and hardware TLS (`tp`) before global constructors.
    keel::bare::cpu_init_bsp(keel::as<keel::u32>(hart_id & 0xFFFFFFFFULL));
    const keel::Error tls_err = keel::bare::tls_init_early_bsp();
    if (tls_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize BSP TLS\n");
        keel::bare::qemu_exit(false);
    }

    // 5. Run global C++ constructors after heap, page pool, MMU, CpuLocal, and TLS are live.
    keel::bare::run_global_constructors();

    // 6. Initialize AIA IMSIC / PLIC, select active BoardProfile, and start 1000 Hz periodic SBI timer.
    const keel::Error irq_err = keel::bare::irq_init_controller();
    if (irq_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize RISC-V IRQ controller\n");
        keel::bare::qemu_exit(false);
    }
    const keel::bare::BoardProfile& board = keel::bare::select_board_for_fdt(keel::bare::g_fdt_summary);
    const keel::Error tmr_err = keel::bare::timer_init_periodic(1000u);
    if (tmr_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to start RISC-V SBI timer\n");
        keel::bare::qemu_exit(false);
    }

    // 7. Bring up all secondary harts via OpenSBI HSM sbi_hart_start.
    const auto smp_res = keel::bare::smp_boot_secondary_cpus(keel::bare::g_boot_pages);
    const keel::u32 online_cpus = smp_res.is_ok() ? smp_res.value() : keel::bare::online_cpu_count();

    // 8. Initialize preemptive SMP scheduler across all online harts.
    const keel::Error sched_err = keel::bare::sched_init(keel::bare::g_boot_pages);
    if (sched_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize SMP scheduler\n");
        keel::bare::qemu_exit(false);
    }

    // 9. Initialize kernel module loader (.kmod) and isolated U-mode process subsystem (.kapp).
    keel::bare::kmod_init(keel::bare::g_boot_pages);
    keel::bare::process_subsystem_init(keel::bare::g_boot_pages);

    // 10. Optional QEMU fw_cfg + ramfb framebuffer bring-up.
#ifndef KEEL_BARE_RAMFB_WIDTH
#define KEEL_BARE_RAMFB_WIDTH 1280u
#endif
#ifndef KEEL_BARE_RAMFB_HEIGHT
#define KEEL_BARE_RAMFB_HEIGHT 800u
#endif
    bool has_ramfb = false;
    if (keel::bare::g_fdt_summary.fw_cfg_base != 0u) {
        const keel::Error fb_err = keel::bare::ramfb_init_from_fw_cfg(
            keel::bare::g_boot_pages,
            keel::bare::g_fdt_summary.fw_cfg_base,
            KEEL_BARE_RAMFB_WIDTH,
            KEEL_BARE_RAMFB_HEIGHT,
            keel::bare::g_ramfb_dma,
            keel::bare::g_fb_info
        );
        has_ramfb = fb_err.is_ok();
    }

    keel::println("[KEEL-BARE] FDT: board={} ram={}MiB pool_pages={} spans={} cpus={} online_cpus={} uart=0x{:x} fw_cfg=0x{:x} imsic_s=0x{:x} plic=0x{:x} pcie_ecam=0x{:x} tb={}Hz rsv={}",
                  board.name,
                  total_ram_bytes / (1024ULL * 1024ULL),
                  keel::bare::g_boot_pages.total_pages(),
                  keel::bare::g_boot_pages.span_count(),
                  keel::bare::g_fdt_summary.cpu_count,
                  online_cpus,
                  keel::bare::g_fdt_summary.ns16550a_base,
                  keel::bare::g_fdt_summary.fw_cfg_base,
                  keel::bare::g_fdt_summary.imsic_s_base,
                  keel::bare::g_fdt_summary.plic_base,
                  keel::bare::g_fdt_summary.pcie_ecam_base,
                  keel::bare::g_timebase_hz,
                  keel::bare::g_fdt_summary.reserved_range_count);

    const keel::i32 rc = bare_kernel_main(keel::bare::g_boot_pages, has_ramfb ? &keel::bare::g_fb_info : nullptr);
    keel::bare::qemu_exit(rc == 0);
}
