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
Error aarch64_init_mmu(PageBitmapAllocator& pages, ArrayRef<MemRange> ram_ranges) noexcept;
Error aarch64_map_mmio_2m_range(u64 phys_addr, u64 size_bytes) noexcept;
bool aarch64_try_recover_fault_probe(u64 esr, u64 far, u64& elr) noexcept;
void aarch64_handle_irq() noexcept;
const FdtSummary& aarch64_fdt_summary() noexcept;
} // namespace keel::bare

extern "C" {
using InitFn = void (*)();
extern keel::u8 __image_start[];
extern keel::u8 __heap_start[];
extern InitFn __init_array_start[];
extern InitFn __init_array_end[];
keel::i32 bare_kernel_main(keel::bare::PageBitmapAllocator& phys_pages,
                           const keel::bare::FramebufferInfo* fb) noexcept;
}

namespace keel::bare {

namespace {

constexpr u64 kDefaultPl011Phys = 0x09000000ULL;
constinit u64 g_pl011_phys = kDefaultPl011Phys;

constexpr usize kBootHeapBytes = 8u * 1024u * 1024u;
constexpr usize kBootBitmapWords = 65536u; // 512 KiB .bss -> manages up to 16 GiB of 4 KiB pages

alignas(64) u64 g_boot_bitmap[kBootBitmapWords]{};
constinit PageBitmapAllocator g_boot_pages{};
constinit FdtSummary g_fdt_summary{};
constinit DmaBuffer g_ramfb_dma{};
constinit FramebufferInfo g_fb_info{};

struct AArch64TrapFrame {
    u64 regs[30]; // x0..x29
    u64 x30;
    u64 elr;
    u64 spsr;
    u64 esr;
    u64 far;
    u64 vec_id;
    u64 fpcr;
    u64 fpsr;
    u8 neon[512]; // q0..q31
    u64 sp_el0;
    u64 tpidr_el0;
};
static_assert(sizeof(AArch64TrapFrame) == 832u, "AArch64TrapFrame layout must match boot.S");

[[nodiscard]] volatile u32* mmio32(u64 phys_addr) noexcept {
    if (mmu_is_active()) {
        return reinterpret_cast<volatile u32*>(as<usize>(kHhdmOffset + phys_addr));
    }
    return reinterpret_cast<volatile u32*>(as<usize>(phys_addr));
}

void uart_put_char(char c) noexcept {
    volatile u32* fr = mmio32(g_pl011_phys + 0x18u);
    volatile u32* dr = mmio32(g_pl011_phys + 0x00u);
    while ((*fr & (1u << 5)) != 0u) {
        cpu_relax();
    }
    *dr = as<u32>(as<u8>(c));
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

// ============================================================================
// Hardware RNG: ARMv8.5-RNG (RNDR) with VirtIO-RNG MMIO fallback (v1 & v2)
// ============================================================================
bool try_arm_rndr(u64& out) noexcept {
    u64 isar0 = 0u;
    asm volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    if (((isar0 >> 60) & 0xFu) == 0u) {
        return false;
    }
    for (u32 i = 0u; i < 16u; ++i) {
        u64 val = 0u;
        u64 nzcv_ok = 0u;
        asm volatile(
            "mrs %0, s3_3_c2_c4_0\n"
            "cset %1, ne\n"
            : "=r"(val), "=r"(nzcv_ok)
            :
            : "cc"
        );
        if (nzcv_ok != 0u) {
            out = val;
            return true;
        }
    }
    return false;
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

constinit IrqSpinLock g_rng_lock{};
constinit u64 g_vrng_phys = 0u;
constinit u64 g_rng_state[4]{};
constinit bool g_rng_seeded = false;

// Called with g_rng_lock held when neither RNDR nor virtio-rng MMIO is available.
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

    // Lazily allocate 3 contiguous 4 KiB pages once: [desc+avail], [used (4K aligned)], [entropy buffer].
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

    // Reset & initialize device.
    *mmio32(dev_base + 0x070u) = 0u; // Status = 0
    *mmio32(dev_base + 0x070u) = 1u; // ACKNOWLEDGE
    *mmio32(dev_base + 0x070u) = 3u; // ACKNOWLEDGE | DRIVER

    if (version == 1u) {
        *mmio32(dev_base + 0x028u) = as<u32>(kPageSize); // GuestPageSize
        *mmio32(dev_base + 0x020u) = 0u;                 // GuestFeatures
    } else {
        *mmio32(dev_base + 0x024u) = 0u;
        *mmio32(dev_base + 0x020u) = 0u;
        *mmio32(dev_base + 0x070u) = 11u; // | FEATURES_OK
        const u32 st_after = *mmio32(dev_base + 0x070u);
        if ((st_after & 8u) == 0u) {
            *mmio32(dev_base + 0x070u) = 0u;
            return Error{ErrorCode::NotSupported, 0};
        }
    }

    *mmio32(dev_base + 0x030u) = 0u; // QueueSel = 0
    const u32 max_q = *mmio32(dev_base + 0x034u);
    if (max_q < kQueueSize) {
        *mmio32(dev_base + 0x070u) = 0u;
        return Error{ErrorCode::IoError, 0};
    }
    *mmio32(dev_base + 0x038u) = kQueueSize; // QueueNum

    if (version == 1u) {
        *mmio32(dev_base + 0x03Cu) = as<u32>(kPageSize); // QueueAlign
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
        *mmio32(dev_base + 0x044u) = 1u; // QueueReady
    }

    *mmio32(dev_base + 0x070u) = (version == 1u) ? 7u : 15u; // DRIVER_OK

    usize filled = 0u;
    u16 next_avail = 0u;
    while (filled < out.size()) {
        const usize want = ((out.size() - filled) < kPageSize) ? (out.size() - filled) : kPageSize;
        desc[0].addr = buf_phys;
        desc[0].len = as<u32>(want);
        desc[0].flags = 2u; // VRING_DESC_F_WRITE
        desc[0].next = 0u;

        avail->ring[next_avail % kQueueSize] = 0u;
        asm volatile("dmb ish" ::: "memory");
        ++next_avail;
        avail->idx = next_avail;
        asm volatile("dmb ish" ::: "memory");

        *mmio32(dev_base + 0x050u) = 0u; // QueueNotify

        u32 spins = 0u;
        while (*static_cast<const volatile u16*>(&used->idx) != next_avail) {
            cpu_relax();
            if (++spins > 10000000u) {
                *mmio32(dev_base + 0x070u) = 0u;
                return Error{ErrorCode::TimedOut, 0};
            }
        }
        asm volatile("dmb ish" ::: "memory");
        const usize got = as<usize>(used->ring[(next_avail - 1u) % kQueueSize].len);
        const usize copy_n = (got > 0u && got <= want) ? got : want;
        mem_copy(out.data() + filled, buf_virt, copy_n);
        filled += copy_n;
    }

    *mmio32(dev_base + 0x070u) = 0u; // Reset cleanly
    return Error::ok();
}

} // namespace

const FdtSummary& aarch64_fdt_summary() noexcept { return g_fdt_summary; }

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
    asm volatile(
        "isb\n"
        "mrs %0, cntvct_el0\n"
        : "=r"(val)
        :
        : "memory"
    );
    return val;
}

u64 monotonic_freq_hz() noexcept {
    u64 val = 0u;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(val));
    return val;
}

Error hw_random_bytes(MutByteRef out) noexcept {
    if (out.empty()) return Error::ok();
    u64 probe = 0u;
    if (try_arm_rndr(probe)) {
        usize pos = 0u;
        while (pos < out.size()) {
            u64 val = 0u;
            if (!try_arm_rndr(val)) {
                return Error{ErrorCode::IoError, 0};
            }
            const usize take = ((out.size() - pos) < 8u) ? (out.size() - pos) : 8u;
            mem_copy(out.data() + pos, &val, take);
            pos += take;
        }
        return Error::ok();
    }
    IrqSpinLockGuard guard(g_rng_lock);
    const Error e = virtio_rng_read(out);
    if (e.code == ErrorCode::NotSupported) {
        return fallback_pool_random(out);
    }
    return e;
}

[[noreturn]] void halt_forever() noexcept {
    for (;;) {
        asm volatile("wfe");
    }
}

[[noreturn]] void qemu_exit(bool success) noexcept {
    struct ExitParams {
        u64 reason;
        u64 subcode;
    };
    ExitParams params{0x20026ULL /* ADP_Stopped_ApplicationExit */, success ? u64{0} : u64{1}};
    register u64 op asm("x0") = 0x20ULL; // SYS_EXIT_EXTENDED
    register u64 arg asm("x1") = reinterpret_cast<u64>(&params);
    asm volatile("hlt #0xf000" : : "r"(op), "r"(arg) : "memory");
    halt_forever();
}

} // namespace keel::bare

extern "C" {
keel::i32 bare_aarch64_user_copy(void* dst, const void* src, keel::usize len) noexcept;
}

namespace keel::bare {

Error copy_from_user(void* kernel_dst, u64 user_src_va, usize len) noexcept {
    if (len == 0u) return Error::ok();
    if (!kernel_dst || user_src_va < kUserRegionBase || user_src_va >= kUserSpaceLimit) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (as<u64>(len) > kUserSpaceLimit - user_src_va) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const i32 rc = bare_aarch64_user_copy(kernel_dst,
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
    const i32 rc = bare_aarch64_user_copy(reinterpret_cast<void*>(as<usize>(user_dst_va)),
                                          kernel_src,
                                          len);
    return (rc == 0) ? Error::ok() : Error{ErrorCode::InvalidArgument, 0};
}

} // namespace keel::bare

extern "C" void bare_aarch64_handle_exception(keel::bare::AArch64TrapFrame* frame) noexcept {
    if (!frame) {
        keel::bare::qemu_exit(false);
    }
    const bool from_el0 = (frame->spsr & 0xFu) == 0u;
    if (frame->vec_id == 5u || frame->vec_id == 9u) {
        keel::bare::aarch64_handle_irq();
        if ((frame->spsr & 0x80ULL) == 0u) {
            keel::bare::sched_preempt_from_irq();
        }
        if (from_el0) {
            keel::bare::user_process_check_pending_kill_on_return();
        }
        return;
    }
    if (frame->vec_id == 8u && from_el0) {
        const keel::u64 ec = (frame->esr >> 26) & 0x3Fu;
        if (ec == 0x15u) { // SVC from AArch64 EL0
            keel::bare::local_irq_enable();
            const keel::i64 ret = keel::bare::kernel_dispatch_syscall(
                frame->regs[8],
                frame->regs[0], frame->regs[1], frame->regs[2],
                frame->regs[3], frame->regs[4], frame->regs[5]
            );
            keel::bare::local_irq_disable();
            frame->regs[0] = keel::as<keel::u64>(ret);
            keel::bare::user_process_check_pending_kill_on_return();
            return;
        }
        keel::bare::user_process_terminate_from_trap(
            keel::bare::kUserFaultExitCode, frame->elr, frame->far
        );
    }
    if (from_el0 || frame->vec_id >= 8u) {
        keel::bare::user_process_terminate_from_trap(
            keel::bare::kUserFaultExitCode, frame->elr, frame->far
        );
    }
    if (keel::bare::aarch64_try_recover_fault_probe(frame->esr, frame->far, frame->elr)) {
        return;
    }
    {
        const keel::u64 ec = (frame->esr >> 26) & 0x3Fu;
        keel::u64 fix_pc = 0u;
        if (ec == 0x25u && keel::bare::sched_try_recover_user_copy_fault(fix_pc)) {
            frame->elr = fix_pc;
            return;
        }
    }
    char num[32]{};
    keel::bare::console_write("\n[KEEL-BARE] PANIC: AArch64 exception vec=");
    keel::bare::console_write(
        keel::format_u64_to(frame->vec_id, 10, false, keel::MutStringRef(num, sizeof(num)))
    );
    keel::bare::console_write(" esr=");
    keel::bare::write_hex_u64(frame->esr);
    keel::bare::console_write(" elr=");
    keel::bare::write_hex_u64(frame->elr);
    keel::bare::console_write(" far=");
    keel::bare::write_hex_u64(frame->far);
    keel::bare::console_write("\n");
    keel::bare::qemu_exit(false);
}

extern "C" void bare_aarch64_entry(keel::u64 dtb_phys) noexcept {
    // 1. Parse DTB before initializing fine-grained MMU.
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
                if (keel::bare::g_fdt_summary.pl011_base != 0u) {
                    keel::bare::g_pl011_phys = keel::bare::g_fdt_summary.pl011_base;
                }
            }
        }
    }

    const keel::bare::MemRange fallback_ram{0x40000000ULL, 128ULL * 1024ULL * 1024ULL};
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

    // Reserve kernel image, .bss, early stack, early heap, DTB blob, and FDT reserved ranges.
    const keel::u64 img_start = reinterpret_cast<keel::u64>(__image_start);
    const keel::u64 boot_end = heap_addr + keel::as<keel::u64>(keel::bare::kBootHeapBytes);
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

    // 3. Switch from bootstrap block tables to fine-grained Higher-Half 4-level MMU (W^X + HHDM + Null trap).
    const keel::Error mmu_err = keel::bare::aarch64_init_mmu(keel::bare::g_boot_pages, ram_slice);
    if (mmu_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize AArch64 4-level MMU\n");
        keel::bare::qemu_exit(false);
    }
    keel::bare::freestanding_bind_page_allocator(keel::bare::g_boot_pages);
    if (keel::bare::g_fdt_summary.pcie_ecam_base != 0u && keel::bare::g_fdt_summary.pcie_ecam_size != 0u) {
        keel::discard(keel::bare::aarch64_map_mmio_2m_range(
            keel::bare::g_fdt_summary.pcie_ecam_base,
            keel::bare::g_fdt_summary.pcie_ecam_size
        ));
    }

    // 4. Initialize BSP CpuLocal (TPIDR_EL1) and hardware TLS (TPIDR_EL0) before global constructors.
    keel::u64 mpidr = 0u;
    asm volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    keel::bare::cpu_init_bsp(keel::as<keel::u32>(mpidr & 0xFFFFFFULL));
    const keel::Error tls_err = keel::bare::tls_init_early_bsp();
    if (tls_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize BSP TLS\n");
        keel::bare::qemu_exit(false);
    }

    // 5. Run global C++ constructors after heap, page pool, MMU, CpuLocal, and TLS are live.
    keel::bare::run_global_constructors();

    // 6. Initialize GICv2, select active BoardProfile, and start 1000 Hz periodic virtual timer interrupts.
    const keel::Error irq_err = keel::bare::irq_init_controller();
    if (irq_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize GICv2\n");
        keel::bare::qemu_exit(false);
    }
    const keel::bare::BoardProfile& board = keel::bare::select_board_for_fdt(keel::bare::g_fdt_summary);
    const keel::Error tmr_err = keel::bare::timer_init_periodic(1000u);
    if (tmr_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to start ARM Generic Timer\n");
        keel::bare::qemu_exit(false);
    }

    // 7. Bring up all secondary CPU cores via PSCI CPU_ON / spin-table.
    const auto smp_res = keel::bare::smp_boot_secondary_cpus(keel::bare::g_boot_pages);
    const keel::u32 online_cpus = smp_res.is_ok() ? smp_res.value() : keel::bare::online_cpu_count();

    // 8. Initialize preemptive SMP scheduler across all online cores.
    const keel::Error sched_err = keel::bare::sched_init(keel::bare::g_boot_pages);
    if (sched_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize SMP scheduler\n");
        keel::bare::qemu_exit(false);
    }

    // 9. Initialize kernel module loader (.kmod) and isolated user process subsystem (.kapp).
    keel::bare::kmod_init(keel::bare::g_boot_pages);
    keel::bare::process_subsystem_init(keel::bare::g_boot_pages);

    // 10. Optional QEMU fw_cfg + ramfb framebuffer bring-up (AArch64 -device ramfb).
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

    keel::println("[KEEL-BARE] FDT: board={} ram={}MiB pool_pages={} spans={} cpus={} online_cpus={} pl011=0x{:x} fw_cfg=0x{:x} gicd=0x{:x} gicv2m=0x{:x} pcie_ecam=0x{:x} rsv={}",
                  board.name,
                  total_ram_bytes / (1024ULL * 1024ULL),
                  keel::bare::g_boot_pages.total_pages(),
                  keel::bare::g_boot_pages.span_count(),
                  keel::bare::g_fdt_summary.cpu_count,
                  online_cpus,
                  keel::bare::g_fdt_summary.pl011_base,
                  keel::bare::g_fdt_summary.fw_cfg_base,
                  keel::bare::g_fdt_summary.gicd_base,
                  keel::bare::g_fdt_summary.gicv2m_base,
                  keel::bare::g_fdt_summary.pcie_ecam_base,
                  keel::bare::g_fdt_summary.reserved_range_count);

    const keel::i32 rc = bare_kernel_main(keel::bare::g_boot_pages, has_ramfb ? &keel::bare::g_fb_info : nullptr);
    keel::bare::qemu_exit(rc == 0);
}
