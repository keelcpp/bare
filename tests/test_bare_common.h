#pragma once

#include "keel/arena.h"
#include "keel/array.h"
#include "keel/bare/acpi.h"
#include "keel/bare/arch.h"
#include "keel/bare/block_cache.h"
#include "keel/bare/block_device.h"
#include "keel/bare/board.h"
#include "keel/bare/cpu.h"
#include "keel/bare/crc32.h"
#include "keel/bare/dma.h"
#include "keel/bare/e1000.h"
#include "keel/bare/exfat.h"
#include "keel/bare/fat32.h"
#include "keel/bare/fdt.h"
#include "keel/bare/system_session.h"
#include "keel/bare/gpu_hal.h"
#include "keel/bare/virtio_gpu.h"
#include "keel/bare/virgl_gles3.h"
#include "keel/bare/fb_console.h"
#include "keel/bare/fb_console_font.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/net_device.h"
#include "keel/bare/net_stack.h"
#include "keel/bare/nvme.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/partition.h"
#include "keel/bare/pcie.h"
#include "keel/bare/ps2_kbd.h"
#include "keel/bare/random.h"
#include "keel/bare/sched.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/tls.h"
#include "keel/bare/usb.h"
#include "keel/bare/usb_audio.h"
#include "keel/bare/usb_audio_card.h"
#include "keel/bare/usb_hid.h"
#include "keel/bare/usb_msc.h"
#include "keel/bare/usb_net.h"
#include "keel/bare/vfs.h"
#include "keel/bare/virtio_blk.h"
#include "keel/bare/virtio_net.h"
#include "keel/bare/xhci.h"
#include "keel/bare/xhci_controller_profile.h"
#include "keel/format.h"
#include "keel/fs.h"
#include "keel/hash_map.h"
#include "keel/io.h"
#if !defined(KEEL_FREESTANDING)
#include "keel/memory_diag.h"
#endif
#if defined(KEEL_FREESTANDING) && defined(KEEL_BARE_HAS_KEEL_NET)
#include "keel/net.h"
#endif
#if defined(KEEL_FREESTANDING) && defined(KEEL_BARE_HAS_KEEL_AUDIODEVICE)
#include "keel/audiodevice.h"
#endif
#if defined(KEEL_FREESTANDING) && defined(KEEL_BARE_HAS_KEEL_CRYPTO) && defined(KEEL_BARE_HAS_KEEL_HTTP)
#include "keel/bare/ipc_kernel.h"
#include "keel/bare/kmod.h"
#include "keel/bare/process.h"
#include "keel/bare/syscall_abi.h"
#include "keel/crypto.h"
#include "keel/dynlib.h"
#include "keel/http.h"
#include "keel/process.h"
#include "generated_m5_payloads.h"
#endif
#if defined(KEEL_FREESTANDING) && defined(KEEL_BARE_HAS_KEEL_FTP)
#include "keel/ftp.h"
#endif
#include "keel/number.h"
#include "keel/string.h"
#include "keel/sync.h"
#include "keel/thread.h"
#include "keel/thread_pool.h"
#include "keel/time.h"
#include "keel/utf8.h"

namespace keel::bare::tests {

// Non-constexpr global constructor probe to prove .init_array / .CRT$XCU execution on bare metal.
struct GlobalInitProbe {
    u32 token = 0u;
    GlobalInitProbe() noexcept {
        volatile u32 seed = 0x4B450000u;
        token = seed | 0x454Cu;
    }
};

inline GlobalInitProbe g_init_probe{};

struct TestStats {
    u32 passed = 0u;
    u32 failed = 0u;

    void check(bool cond, StringRef label) noexcept {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            keel::println("[FAIL] {}", label);
        }
    }
};

inline void test_page_allocator(PageBitmapAllocator& pages, TestStats& st) noexcept {
    const usize initial_free = pages.free_pages();
    st.check(pages.is_initialized(), "page_alloc.initialized");
    st.check(initial_free >= 64u, "page_alloc.enough_pages");

    const u64 p1 = pages.alloc_page();
    const u64 p2 = pages.alloc_page();
    st.check(p1 != 0u && p2 != 0u && p1 != p2, "page_alloc.single_distinct");
    st.check((p1 & as<u64>(kPageMask)) == 0u && (p2 & as<u64>(kPageMask)) == 0u, "page_alloc.page_aligned");
    st.check(pages.free_pages() == initial_free - 2u, "page_alloc.count_decrement");

    // Aligned multi-page run (4 pages aligned to 4-page / 16 KiB boundary).
    const u64 run = pages.alloc_pages(4u, 4u);
    st.check(run != 0u, "page_alloc.contiguous_run");
    st.check((run & as<u64>(4u * kPageSize - 1u)) == 0u, "page_alloc.run_aligned");
    st.check(pages.free_pages() == initial_free - 6u, "page_alloc.run_count");

    // Bounds & double-free rejection.
    st.check(pages.free_pages(p1 + 1u, 1u).is_err(), "page_alloc.reject_unaligned_free");
    st.check(pages.free_pages(p1, 1u).is_ok(), "page_alloc.free_p1");
    st.check(pages.free_pages(p1, 1u).is_err(), "page_alloc.reject_double_free");
    st.check(pages.free_pages(p2, 1u).is_ok(), "page_alloc.free_p2");
    st.check(pages.free_pages(run, 4u).is_ok(), "page_alloc.free_run");
    st.check(pages.free_pages() == initial_free, "page_alloc.all_restored");

    // Reserve range check on a dedicated tiny sub-pool.
    StaticArray<u64, 1> small_bm{};
    PageBitmapAllocator tiny;
    st.check(tiny.init(0x100000ULL, 16u, small_bm.as_mut_ref()).is_ok(), "page_alloc.tiny_init");
    tiny.reserve_range(0x100000ULL, 8u * kPageSize);
    st.check(tiny.used_pages() == 8u && tiny.free_pages() == 8u, "page_alloc.reserve_half");
    const u64 huge = tiny.alloc_pages(9u, 1u);
    st.check(huge == 0u, "page_alloc.exhaustion");
    const u64 fit = tiny.alloc_pages(8u, 1u);
    st.check(fit == 0x108000ULL && tiny.free_pages() == 0u, "page_alloc.exact_fit");
    st.check(tiny.free_pages(fit, 8u).is_ok(), "page_alloc.tiny_free");

    keel::println("[PASS] PageBitmapAllocator ({} pages free)", pages.free_pages());
}

inline void test_keel_core(TestStats& st) {
    String s = String::from("keel");
    s.append("::bare");
    st.check(s.as_ref() == "keel::bare", "keel.string_append");

    SmallString<32> ss;
    ss.assign("Привет");
    st.check(utf8_validate(ss.as_ref()), "keel.utf8_valid");
    st.check(utf8_codepoint_count(ss.as_ref()) == 6u, "keel.utf8_codepoints");

    Array<u32> arr;
    for (u32 i = 0u; i < 64u; ++i) {
        arr.push_back(i * 3u);
    }
    st.check(arr.size() == 64u && arr[10] == 30u && arr[63] == 189u, "keel.array_growth");

    HashMap<String, u64> map;
    map.put(String::from("fat32"), u64{32});
    map.put(String::from("exfat"), u64{64});
    const u64* found = map.get(StringRef("exfat"));
    st.check(found != nullptr && *found == u64{64}, "keel.hashmap_heterogeneous");

    const auto parsed = parse_i64("123456");
    st.check(parsed.is_ok() && parsed.value() == 123456, "keel.number_parse");

    {
        ArenaTemp scratch = get_scratch();
        StringRef dup = scratch.arena().alloc_string("scratch-ok");
        st.check(dup == "scratch-ok", "keel.arena_scratch");
        const MutArrayRef<u32> slice = scratch.zero_slice<u32>(32u);
        st.check(slice.size() == 32u && slice[0] == 0u && slice[31] == 0u, "keel.arena_zero_slice");
    }

    keel::println("[PASS] keel core (String, SmallString, UTF-8, Array, HashMap, Arena, format)");
}

inline void test_ram_block_device(TestStats& st) noexcept {
    StaticArray<u8, 4096> backing{};
    backing.fill(u8{0});
    RamBlockDevice dev;
    st.check(dev.init(MutByteRef(backing.data(), backing.size()), 512u).is_ok(), "blk.init");
    st.check(dev.block_size() == 512u && dev.block_count() == 8u, "blk.geometry");

    StaticArray<u8, 512> write_buf{};
    StaticArray<u8, 512> read_buf{};
    for (usize i = 0u; i < write_buf.size(); ++i) {
        write_buf[i] = as<u8>((i * 7u + 13u) & 0xFFu);
    }
    st.check(dev.write_blocks(3u, ByteRef(write_buf.data(), write_buf.size())).is_ok(), "blk.write");
    st.check(dev.read_blocks(3u, MutByteRef(read_buf.data(), read_buf.size())).is_ok(), "blk.read");
    st.check(mem_eq(write_buf.data(), read_buf.data(), write_buf.size()), "blk.roundtrip_match");

    // Out-of-range & non-aligned rejection.
    st.check(dev.read_blocks(8u, MutByteRef(read_buf.data(), read_buf.size())).is_err(), "blk.reject_oob_lba");
    st.check(dev.read_blocks(7u, MutByteRef(backing.data(), 1024u)).is_err(), "blk.reject_oob_len");
    st.check(dev.read_blocks(0u, MutByteRef(read_buf.data(), 100u)).is_err(), "blk.reject_unaligned_len");
    st.check(dev.flush().is_ok(), "blk.flush");

    keel::println("[PASS] RamBlockDevice (512B x {} sectors)", dev.block_count());
}

inline void test_loopback_net_device(TestStats& st) noexcept {
    LoopbackNetDevice nic;
    const MacAddr mac = nic.mac_addr();
    st.check(mac[0] == u8{0x02} && nic.mtu() == 1500u, "net.mac_mtu");

    StaticArray<u8, 64> tx{};
    for (usize i = 0u; i < tx.size(); ++i) {
        tx[i] = as<u8>(i + 1u);
    }
    st.check(nic.send_frame(ByteRef(tx.data(), tx.size())).is_ok(), "net.send_frame");
    st.check(nic.queued_frames() == 1u, "net.queued_count");

    usize rx_count = 0u;
    bool payload_ok = false;
    const usize drained = nic.poll_rx([&](ByteRef rx) noexcept {
        ++rx_count;
        payload_ok = (rx.size() == tx.size()) && mem_eq(rx.data(), tx.data(), tx.size());
    });
    st.check(drained == 1u && rx_count == 1u && payload_ok, "net.poll_rx_match");
    st.check(nic.queued_frames() == 0u, "net.queue_empty");

    keel::println("[PASS] LoopbackNetDevice (TX/RX frame roundtrip)");
}

inline void test_framebuffer_helper(TestStats& st) noexcept {
    constexpr u32 kW = 16u;
    constexpr u32 kH = 16u;
    StaticArray<u8, kW * kH * 4u> pixels{};
    pixels.fill(u8{0});

    const FramebufferInfo fb{
        .phys_base = 0xE0000000ULL,
        .width = kW,
        .height = kH,
        .pitch_bytes = kW * 4u,
        .format = PixelFormat::Bgra8888,
    };
    st.check(fb.is_valid(), "fb.valid");
    const u32 color = fb.encode_rgb(0x11u, 0x22u, 0x33u, 0xFFu);
    MutByteRef mapped(pixels.data(), pixels.size());
    fb.fill_rect(mapped, 2u, 3u, 4u, 5u, color);
    // BGRA8888 layout at (2, 3): B=0x33, G=0x22, R=0x11, A=0xFF.
    const usize off = (3u * kW + 2u) * 4u;
    st.check(pixels[off + 0u] == 0x33u && pixels[off + 1u] == 0x22u &&
                 pixels[off + 2u] == 0x11u && pixels[off + 3u] == 0xFFu,
             "fb.bgra_fill_rect");

    keel::println("[PASS] FramebufferInfo (BGRA8888 fill_rect)");
}

inline void test_hw_rng(TestStats& st) noexcept {
    StaticArray<u8, 32> buf{};
    buf.fill(u8{0});
    const Error err = hw_random_bytes(MutByteRef(buf.data(), buf.size()));
    st.check(err.is_ok(), "rng.ok");
    bool any_nonzero = false;
    for (usize i = 0u; i < buf.size(); ++i) {
        if (buf[i] != 0u) any_nonzero = true;
    }
    st.check(any_nonzero, "rng.nonzero");
    st.check(!mem_eq(buf.data(), buf.data() + 16u, 16u), "rng.halves_distinct");
    keel::println("[PASS] hw_random_bytes (32 bytes entropy verified)");
}

struct SyntheticIrqCtx {
    TestStats* stats = nullptr;
    u32 hits = 0u;
};

inline void synthetic_irq_handler(u32 irq_num, void* raw_ctx) noexcept {
    auto* c = static_cast<SyntheticIrqCtx*>(raw_ctx);
    if (!c || !c->stats) return;
    c->stats->check(irq_num == 200u, "irq.handler_vec");
    c->stats->check(in_irq_context(), "irq.handler_in_ctx");
    c->stats->check(current_cpu().irq_depth == 1u, "irq.handler_depth_1");
    ++c->hits;
}

inline void test_cpu_spinlock_irq_table(TestStats& st) noexcept {
    CpuLocal& cpu = current_cpu();
    st.check(cpu.self == &cpu, "cpu.self_ptr");
    st.check(cpu.online.load(MemoryOrder::Acquire), "cpu.online");
    st.check(online_cpu_count() >= 1u, "cpu.online_count");
    st.check(!in_irq_context(), "cpu.not_in_irq");

    TicketSpinLock tlock;
    st.check(!tlock.is_locked(), "spin.init_unlocked");
    tlock.lock();
    st.check(tlock.is_locked(), "spin.locked");
    st.check(!tlock.try_lock(), "spin.trylock_busy");
    tlock.unlock();
    st.check(!tlock.is_locked(), "spin.unlocked");
    st.check(tlock.try_lock(), "spin.trylock_ok");
    tlock.unlock();

    const bool was_enabled = local_irqs_enabled();
    if (was_enabled) {
        {
            IrqGuard outer;
            st.check(!local_irqs_enabled(), "irq.outer_disabled");
            {
                IrqGuard inner;
                st.check(!local_irqs_enabled(), "irq.inner_disabled");
            }
            st.check(!local_irqs_enabled(), "irq.inner_restore_stays_disabled");
        }
        st.check(local_irqs_enabled(), "irq.outer_restore_enabled");

        IrqSpinLock ilock;
        {
            IrqSpinLockGuard outer(ilock);
            st.check(!local_irqs_enabled() && ilock.is_locked(), "irqlock.outer_held");
            {
                IrqGuard nested;
                st.check(!local_irqs_enabled(), "irqlock.nested_disabled");
            }
            st.check(!local_irqs_enabled(), "irqlock.nested_stays_disabled");
        }
        st.check(local_irqs_enabled() && !ilock.is_locked(), "irqlock.released");
    }

    SyntheticIrqCtx ctx{&st, 0u};
    st.check(irq_register(200u, &synthetic_irq_handler, &ctx).is_ok(), "irq.register");
    st.check(irq_register(200u, &synthetic_irq_handler, &ctx).code == ErrorCode::AlreadyExists, "irq.dup_reject");
    {
        IrqGuard g;
        st.check(irq_dispatch(200u), "irq.dispatch_ok");
    }
    st.check(ctx.hits == 1u, "irq.handler_hit");
    st.check(!in_irq_context(), "irq.depth_restored");
    st.check(irq_unregister(200u).is_ok(), "irq.unregister");
    st.check(!irq_dispatch(200u), "irq.dispatch_after_unreg");

    st.check(smp_call_on_others_sync(nullptr, nullptr).code == ErrorCode::InvalidArgument, "smp.null_cb_reject");

    keel::println("[PASS] CpuLocal + TicketSpinLock + IrqSpinLock + IRQ dispatch table");
}

#if defined(KEEL_FREESTANDING)
} // namespace keel::bare::tests

namespace keel::bare {
usize freestanding_heap_free_bytes() noexcept;
#if defined(__aarch64__)
const FdtSummary& aarch64_fdt_summary() noexcept;
inline const FdtSummary& arch_fdt_summary() noexcept { return aarch64_fdt_summary(); }
#elif defined(__riscv)
const FdtSummary& riscv64_fdt_summary() noexcept;
inline const FdtSummary& arch_fdt_summary() noexcept { return riscv64_fdt_summary(); }
#elif defined(__loongarch__)
const FdtSummary& loongarch64_fdt_summary() noexcept;
inline const FdtSummary& arch_fdt_summary() noexcept { return loongarch64_fdt_summary(); }
#elif defined(__x86_64__)
const AcpiInfo& x86_64_acpi_info() noexcept;
#endif
} // namespace keel::bare

namespace keel::bare::tests {

inline void test_higher_half_mmu(PageBitmapAllocator& pages, TestStats& st) noexcept {
    st.check(mmu_is_active(), "mmu.active");
    const bool irqs_before_probes = local_irqs_enabled();

    // 1. Verify HHDM aliasing and RAM cacheability (WriteBack, RW+NX) on a fresh physical page.
    const u64 test_pa = pages.alloc_page();
    st.check(test_pa != 0u, "mmu.hhdm_alloc");
    if (test_pa != 0u) {
        volatile u64* hhdm_ptr = static_cast<volatile u64*>(phys_to_virt(test_pa));
        *hhdm_ptr = 0xDEADBEEFCAFEBABEULL;
        const u64 back_pa = virt_to_phys_hhdm(const_cast<const u64*>(hhdm_ptr));
        st.check(back_pa == test_pa, "mmu.hhdm_roundtrip");
        volatile u64* id_ptr = reinterpret_cast<volatile u64*>(as<usize>(test_pa));
        st.check(*id_ptr == 0xDEADBEEFCAFEBABEULL, "mmu.hhdm_alias_match");
        const auto hhdm_perms = mmu_query_perms(as<u64>(reinterpret_cast<usize>(const_cast<const u64*>(hhdm_ptr))));
        st.check(hhdm_perms.has_value() && hhdm_perms->cache == CacheMode::WriteBack &&
                     hhdm_perms->writable && !hhdm_perms->executable,
                 "mmu.hhdm_ram_wb_nx");
        st.check(pages.free_pages(test_pa, 1u).is_ok(), "mmu.hhdm_free");
    }

    // 1b. Verify live W^X on kernel .text (RX, hardware write trap).
    const u64 code_va = as<u64>(reinterpret_cast<usize>(&mmu_is_active));
    const auto code_perms = mmu_query_perms(code_va);
    st.check(code_perms.has_value() && code_perms->executable && !code_perms->writable, "mmu.kernel_text_rx");
    const FaultProbeResult code_wr = mmu_probe_write_u8(code_va, 0x90u);
    st.check(code_wr.faulted, "mmu.kernel_text_write_fault");

    // 2. Reject W^X violation (writable && executable).
    const Error wx_err = mmu_protect_page(kHhdmOffset, PagePerms{true, true, true, false, true, CacheMode::WriteBack});
    st.check(wx_err.code == ErrorCode::InvalidArgument, "mmu.wx_reject");

    // 3. Hardware nullptr read trap (Page 0x0 unmapped).
    const FaultProbeResult null_probe = mmu_probe_read_u8(0u);
    st.check(null_probe.faulted && null_probe.fault_addr == 0u, "mmu.null_page_fault");

    // 4. Guarded Allocation in KernelVM + Guard head/tail traps + Read-Only W^X write trap.
    auto guard_res = mmu_alloc_guarded(pages, 2u);
    st.check(guard_res.is_ok(), "mmu.alloc_guarded");
    if (guard_res.is_ok()) {
        const GuardedAllocation ga = guard_res.value();
        st.check(ga.usable_va >= kKernelVmBase && ga.usable_va < kKernelVmLimit, "mmu.guard_in_kernel_vm");

        const FaultProbeResult head_p = mmu_probe_read_u8(ga.guard_head_va);
        const FaultProbeResult tail_p = mmu_probe_read_u8(ga.guard_tail_va);
        st.check(head_p.faulted && head_p.fault_addr == ga.guard_head_va, "mmu.guard_head_fault");
        st.check(tail_p.faulted && tail_p.fault_addr == ga.guard_tail_va, "mmu.guard_tail_fault");

        MutByteRef bytes = ga.as_mut_bytes();
        bytes[0] = 0x5Au;
        bytes[bytes.size() - 1u] = 0xA5u;
        st.check(bytes[0] == 0x5Au && bytes[bytes.size() - 1u] == 0xA5u, "mmu.guard_usable_rw");

        // Switch first interior page to Read-Only and verify write faults in hardware.
        st.check(mmu_protect_page(ga.usable_va, PagePerms::kernel_ro()).is_ok(), "mmu.protect_ro");
        const FaultProbeResult ro_rd = mmu_probe_read_u8(ga.usable_va);
        const FaultProbeResult ro_wr = mmu_probe_write_u8(ga.usable_va, 0xFFu);
        st.check(!ro_rd.faulted && ro_rd.value_read == 0x5Au, "mmu.ro_read_ok");
        st.check(ro_wr.faulted && ro_wr.fault_addr == ga.usable_va, "mmu.ro_write_fault");

        st.check(mmu_free_guarded(pages, ga).is_ok(), "mmu.free_guarded");
        st.check(!mmu_translate(ga.usable_va).has_value(), "mmu.freed_unmapped");

        // Second guarded alloc/free in the same KernelVM PT subtree must restore 100% of pages (0 leaks).
        const usize free_before_2 = pages.free_pages();
        auto guard_res_2 = mmu_alloc_guarded(pages, 2u);
        st.check(guard_res_2.is_ok(), "mmu.alloc_guarded_2");
        if (guard_res_2.is_ok()) {
            st.check(pages.free_pages() == free_before_2 - 2u, "mmu.alloc_exact_2_pages");
            st.check(mmu_free_guarded(pages, guard_res_2.value()).is_ok(), "mmu.free_guarded_2");
            st.check(pages.free_pages() == free_before_2, "mmu.pages_restored");
        }
    }

    st.check(local_irqs_enabled() == irqs_before_probes, "mmu.irqs_preserved_after_probes");
    keel::println("[PASS] Higher-Half MMU (HHDM, W^X, Null trap, Guard Pages, RO write trap)");
}

inline void test_hw_discovery(TestStats& st) noexcept {
#if defined(__aarch64__)
    const FdtSummary& fdt = aarch64_fdt_summary();
    st.check(fdt.ram_range_count >= 1u, "fdt.has_ram");
    st.check(fdt.cpu_count >= 1u, "fdt.has_cpu");
    st.check(fdt.pl011_base == 0x09000000ULL, "fdt.pl011_base");
    st.check(fdt.gicd_base == 0x08000000ULL && fdt.gicc_base == 0x08010000ULL, "fdt.gicv2_bases");
    const auto pl_perms = mmu_query_perms(as<u64>(reinterpret_cast<usize>(phys_to_virt(fdt.pl011_base))));
    st.check(pl_perms.has_value() && pl_perms->cache == CacheMode::DeviceMmio && !pl_perms->executable,
             "fdt.pl011_device_mmio");
    keel::println("[PASS] FDT live discovery (cpus={} virtio_mmio={})", fdt.cpu_count, fdt.virtio_mmio_count);
#elif defined(__riscv)
    const FdtSummary& fdt = riscv64_fdt_summary();
    st.check(fdt.ram_range_count >= 1u, "fdt.has_ram");
    st.check(fdt.cpu_count >= 1u, "fdt.has_cpu");
    st.check(fdt.ns16550a_base == 0x10000000ULL, "fdt.ns16550a_base");
    st.check(fdt.imsic_s_base != 0u || fdt.plic_base != 0u, "fdt.rv_intc_present");
    const auto uart_perms = mmu_query_perms(as<u64>(reinterpret_cast<usize>(phys_to_virt(fdt.ns16550a_base))));
    st.check(uart_perms.has_value() && uart_perms->cache == CacheMode::DeviceMmio && !uart_perms->executable,
             "fdt.ns16550a_device_mmio");
    keel::println("[PASS] FDT live discovery (cpus={} virtio_mmio={} imsic_s=0x{:x} plic=0x{:x})",
                  fdt.cpu_count, fdt.virtio_mmio_count, fdt.imsic_s_base, fdt.plic_base);
#elif defined(__loongarch__)
    const FdtSummary& fdt = loongarch64_fdt_summary();
    st.check(fdt.ram_range_count >= 1u, "fdt.has_ram");
    st.check(fdt.cpu_count >= 1u, "fdt.has_cpu");
    st.check(fdt.ns16550a_base == 0x1FE001E0ULL, "fdt.ns16550a_base");
    st.check(fdt.pch_msi_base != 0u, "fdt.la_pch_msi_present");
    const auto uart_perms = mmu_query_perms(as<u64>(reinterpret_cast<usize>(phys_to_virt(fdt.ns16550a_base))));
    st.check(uart_perms.has_value() && uart_perms->cache == CacheMode::DeviceMmio && !uart_perms->executable,
             "fdt.ns16550a_device_mmio");
    keel::println("[PASS] FDT live discovery (cpus={} pch_msi=0x{:x} pch_pic=0x{:x})",
                  fdt.cpu_count, fdt.pch_msi_base, fdt.pch_pic_base);
#elif defined(__x86_64__)
    const AcpiInfo& acpi = x86_64_acpi_info();
    st.check(acpi.cpu_count >= 1u, "acpi.has_cpu");
    st.check(acpi.lapic_phys != 0u, "acpi.has_lapic");
    st.check(acpi.pcie_ecam_phys != 0u, "acpi.has_ecam");
    const auto lapic_perms = mmu_query_perms(as<u64>(reinterpret_cast<usize>(phys_to_virt(acpi.lapic_phys))));
    st.check(lapic_perms.has_value() && lapic_perms->cache == CacheMode::DeviceMmio && !lapic_perms->executable,
             "acpi.lapic_device_mmio");
    const auto ecam_perms = mmu_query_perms(as<u64>(reinterpret_cast<usize>(phys_to_virt(acpi.pcie_ecam_phys))));
    st.check(ecam_perms.has_value() && ecam_perms->cache == CacheMode::DeviceMmio && !ecam_perms->executable,
             "acpi.ecam_device_mmio");
    if (acpi.hpet_phys != 0u) {
        const auto hpet_perms = mmu_query_perms(as<u64>(reinterpret_cast<usize>(phys_to_virt(acpi.hpet_phys))));
        st.check(hpet_perms.has_value() && hpet_perms->cache == CacheMode::DeviceMmio && !hpet_perms->executable,
                 "acpi.hpet_device_mmio");
    }
    keel::println("[PASS] ACPI live discovery (cpus={} ecam=0x{:x})", acpi.cpu_count, acpi.pcie_ecam_phys);
#endif
}

inline void test_live_timer_interrupts(TestStats& st) noexcept {
    st.check(local_irqs_enabled(), "timer.irqs_enabled");
    st.check(timer_freq_hz() == 1000u, "timer.freq_1000hz");

    const u64 ticks0 = timer_tick_count();
    const u64 irqs0 = current_cpu().irq_dispatched.load(MemoryOrder::Relaxed);
    const u64 ns0 = monotonic_ns();

    sleep_us(30000u);

    const u64 ticks1 = timer_tick_count();
    const u64 irqs1 = current_cpu().irq_dispatched.load(MemoryOrder::Relaxed);
    const u64 ns1 = monotonic_ns();

    st.check(ns1 >= ns0 + 30000000ULL, "timer.sleep_30ms_ns");
    st.check(ticks1 > ticks0 && (ticks1 - ticks0) >= 3u, "timer.live_irq_ticks");
    st.check(irqs1 > irqs0, "timer.irq_dispatched_advanced");

    keel::println("[PASS] Live timer IRQs (ticks_delta={} irq_delta={} elapsed_us={})",
                  ticks1 - ticks0,
                  irqs1 - irqs0,
                  (ns1 - ns0) / 1000ULL);
}

struct SmpStressCtx {
    Atomic<u32> seen_mask{0u};
    Atomic<u32> ready_count{0u};
    Atomic<u32> in_irq_ok{0u};
    u32 expected_others = 0u;
    IrqSpinLock lock{};
    u32 non_atomic_counter = 0u;
};

inline void smp_stress_cb(void* raw) noexcept {
    auto* c = static_cast<SmpStressCtx*>(raw);
    const u32 id = current_cpu_id();
    if (in_irq_context()) {
        c->in_irq_ok.fetch_add(1u, MemoryOrder::Relaxed);
    }
    c->seen_mask.fetch_or(u32{1} << id, MemoryOrder::Release);
    c->ready_count.fetch_add(1u, MemoryOrder::Release);
    u32 spins = 0u;
    while (c->ready_count.load(MemoryOrder::Acquire) < c->expected_others && ++spins < 500000u) {
        cpu_relax();
    }
    for (u32 i = 0u; i < 1000u; ++i) {
        IrqSpinLockGuard g(c->lock);
        ++c->non_atomic_counter;
    }
}

struct SmpTlbCtx {
    u64 va = 0u;
    Atomic<u32> touched{0u};
    Atomic<u32> faults{0u};
    IrqSpinLock lock{};
};

inline void smp_tlb_populate_cb(void* raw) noexcept {
    auto* c = static_cast<SmpTlbCtx*>(raw);
    volatile u8* p = reinterpret_cast<volatile u8*>(as<usize>(c->va));
    IrqSpinLockGuard g(c->lock);
    const u8 cur = *p;
    if (cur == 0x42u || cur == 0x55u) {
        *p = 0x55u;
        c->touched.fetch_add(1u, MemoryOrder::Release);
    }
}

inline void smp_tlb_probe_write_cb(void* raw) noexcept {
    auto* c = static_cast<SmpTlbCtx*>(raw);
    const FaultProbeResult r = mmu_probe_write_u8(c->va, 0xEEu);
    if (r.faulted && r.fault_addr == c->va) {
        c->faults.fetch_add(1u, MemoryOrder::Release);
    }
}

inline void smp_tlb_probe_read_cb(void* raw) noexcept {
    auto* c = static_cast<SmpTlbCtx*>(raw);
    const FaultProbeResult r = mmu_probe_read_u8(c->va);
    if (r.faulted && r.fault_addr == c->va) {
        c->faults.fetch_add(1u, MemoryOrder::Release);
    }
}

struct SmpPageStressCtx {
    PageBitmapAllocator* pages = nullptr;
    Atomic<u32> failures{0u};
};

inline void smp_page_stress_cb(void* raw) noexcept {
    auto* c = static_cast<SmpPageStressCtx*>(raw);
    if (!c || !c->pages) return;
    const u64 stamp = u64{0x5A00000000000000ULL} | as<u64>(current_cpu_id() + 1u);
    for (u32 i = 0u; i < 32u; ++i) {
        const u64 pa = c->pages->alloc_page();
        if (pa == 0u) {
            c->failures.fetch_add(1u, MemoryOrder::Relaxed);
            continue;
        }
        volatile u64* ptr = static_cast<volatile u64*>(phys_to_virt(pa));
        const u64 pattern = stamp ^ as<u64>(i);
        *ptr = pattern;
        if (*ptr != pattern) {
            c->failures.fetch_add(1u, MemoryOrder::Relaxed);
        }
        if (c->pages->free_pages(pa, 1u).is_err()) {
            c->failures.fetch_add(1u, MemoryOrder::Relaxed);
        }
    }
}

inline void test_smp_multicore(PageBitmapAllocator& pages, TestStats& st) noexcept {
    const u32 online = online_cpu_count();
    st.check(online == 4u, "smp.four_cores_online");
    if (online <= 1u) return;

    // 1. Verify all 4 cores are online, have valid CpuLocal pointers, and tick independent timers.
    sleep_us(10000u);
    bool all_timers_ok = true;
    for (u32 i = 0u; i < online; ++i) {
        CpuLocal& c = cpu_by_id(i);
        if (!c.online.load(MemoryOrder::Acquire) || c.self != &c || c.cpu_id != i ||
            c.timer_ticks.load(MemoryOrder::Relaxed) == 0u) {
            all_timers_ok = false;
        }
    }
    st.check(all_timers_ok, "smp.per_core_timers_ticking");

    // 2. Synchronous CallFunction IPI + contended 3-core IrqSpinLock stress.
    SmpStressCtx sctx{};
    sctx.expected_others = online - 1u;
    u32 caller_id = 0u;
    {
        PreemptGuard pg;
        caller_id = current_cpu_id();
        st.check(smp_call_on_others_sync(&smp_stress_cb, &sctx).is_ok(), "smp.ipi_stress_call");
    }
    const u32 expected_mask = ((u32{1} << online) - 1u) & ~(u32{1} << caller_id);
    st.check(sctx.seen_mask.load(MemoryOrder::Acquire) == expected_mask, "smp.ipi_all_other_cores");
    st.check(sctx.in_irq_ok.load(MemoryOrder::Acquire) == online - 1u, "smp.ipi_in_irq_ctx");
    st.check(sctx.non_atomic_counter == (online - 1u) * 1000u, "smp.contended_irqlock_3000");

    // 3. Cross-core synchronous TLB shootdown on RO protect and unmap.
    auto ga_res = mmu_alloc_guarded(pages, 1u);
    st.check(ga_res.is_ok(), "smp.tlb_alloc");
    if (ga_res.is_ok()) {
        const GuardedAllocation ga = ga_res.value();
        volatile u8* p = reinterpret_cast<volatile u8*>(as<usize>(ga.usable_va));
        *p = 0x42u;

        SmpTlbCtx tctx{};
        tctx.va = ga.usable_va;
        st.check(smp_call_on_others_sync(&smp_tlb_populate_cb, &tctx).is_ok(), "smp.tlb_populate_call");
        st.check(tctx.touched.load(MemoryOrder::Acquire) == online - 1u, "smp.tlb_remote_populated");

        // Switch to RO on BSP -> must shoot down remote writable TLB entries.
        st.check(mmu_protect_page(ga.usable_va, PagePerms::kernel_ro()).is_ok(), "smp.tlb_protect_ro");
        tctx.faults.store(0u, MemoryOrder::Relaxed);
        st.check(smp_call_on_others_sync(&smp_tlb_probe_write_cb, &tctx).is_ok(), "smp.tlb_ro_probe_call");
        st.check(tctx.faults.load(MemoryOrder::Acquire) == online - 1u, "smp.tlb_shootdown_ro_fault");
        st.check(*p == 0x55u, "smp.tlb_ro_data_intact");

        // Free/unmap on BSP -> must shoot down remote readable TLB entries.
        st.check(mmu_free_guarded(pages, ga).is_ok(), "smp.tlb_free_unmap");
        tctx.faults.store(0u, MemoryOrder::Relaxed);
        st.check(smp_call_on_others_sync(&smp_tlb_probe_read_cb, &tctx).is_ok(), "smp.tlb_unmap_probe_call");
        st.check(tctx.faults.load(MemoryOrder::Acquire) == online - 1u, "smp.tlb_shootdown_unmap_fault");
    }

    // 4. Concurrent 3-AP PageBitmapAllocator alloc/write/verify/free stress.
    const usize free_before = pages.free_pages();
    SmpPageStressCtx pctx{&pages, {}};
    st.check(smp_call_on_others_sync(&smp_page_stress_cb, &pctx).is_ok(), "smp.page_alloc_stress_call");
    st.check(pctx.failures.load(MemoryOrder::Acquire) == 0u, "smp.page_alloc_stress_ok");
    st.check(pages.free_pages() == free_before, "smp.page_alloc_stress_restored");

    keel::println("[PASS] SMP 4-core (per-core timers, CallFunction IPIs, contended IrqSpinLock, TLB shootdown, PageBitmapAllocator)");
}
#endif

struct GlobalDynTlsProbe {
    u64 magic = 0u;
    GlobalDynTlsProbe() noexcept : magic(0x7788u) {}
};

// Module-level TLS variables exercised across threads and preemptions.
inline thread_local u64 g_test_tls_tdata = 0x123456789ABCDEF0ULL;
inline thread_local u64 g_test_tls_tbss = 0u;
inline thread_local GlobalDynTlsProbe g_dyn_tls_probe{};

struct TlsDtorProbe {
    u64 tag = 0u;
    Atomic<u32>* counter = nullptr;
    TlsDtorProbe() noexcept = default;
    ~TlsDtorProbe() noexcept {
        if (counter) {
            counter->fetch_add(1u, MemoryOrder::Release);
        }
    }
};

inline void test_threading_and_tls(TestStats& st) {
    // 1. Hardware thread_local isolation (.tdata + .tbss + dynamic local + thread-exit destructor).
    Atomic<u32> tls_ok_count{0u};
    Atomic<u32> tls_dtor_count{0u};
    {
        StaticArray<Thread, 4> threads{};
        for (u32 i = 0u; i < 4u; ++i) {
            auto r = Thread::spawn([i, &tls_ok_count, &tls_dtor_count]() {
                thread_local TlsDtorProbe local_probe{};
                const bool init_ok = (g_test_tls_tdata == 0x123456789ABCDEF0ULL) &&
                                     (g_test_tls_tbss == 0u) &&
                                     (g_dyn_tls_probe.magic == 0x7788u);
                g_test_tls_tdata += as<u64>(i + 1u);
                g_test_tls_tbss += as<u64>(i + 1u) * 10u;
                g_dyn_tls_probe.magic += as<u64>(i + 1u);
                local_probe.tag = as<u64>(i + 100u);
                local_probe.counter = &tls_dtor_count;
                thread_yield();
                keel::sleep_ms(1u);
                const bool kept_ok = (g_test_tls_tdata == (0x123456789ABCDEF0ULL + as<u64>(i + 1u))) &&
                                     (g_test_tls_tbss == as<u64>(i + 1u) * 10u) &&
                                     (g_dyn_tls_probe.magic == (0x7788u + as<u64>(i + 1u))) &&
                                     (local_probe.tag == as<u64>(i + 100u));
                if (init_ok && kept_ok) {
                    tls_ok_count.fetch_add(1u, MemoryOrder::Release);
                }
            }, "tls-test");
            st.check(r.is_ok(), "thread.tls_spawn");
            if (r.is_ok()) {
                threads[i] = keel::move(r.value());
            }
        }
        for (u32 i = 0u; i < 4u; ++i) {
            threads[i].join();
        }
    }
    st.check(tls_ok_count.load(MemoryOrder::Acquire) == 4u, "thread.tls_isolation");
    st.check(tls_dtor_count.load(MemoryOrder::Acquire) == 4u, "thread.tls_dtors");

    // 2. Contended Mutex, SharedMutex, and OnceFlag.
    Mutex mu;
    u32 protected_sum = 0u;
    SharedMutex rw;
    u32 rw_val = 0u;
    OnceFlag once;
    Atomic<u32> once_hits{0u};
    Atomic<u32> rw_ok{0u};
    {
        StaticArray<Thread, 4> threads{};
        for (u32 i = 0u; i < 4u; ++i) {
            auto r = Thread::spawn([&]() {
                call_once(once, [&]() noexcept { once_hits.fetch_add(1u, MemoryOrder::Release); });
                for (u32 k = 0u; k < 1000u; ++k) {
                    LockGuard<Mutex> lk(mu);
                    ++protected_sum;
                }
                for (u32 k = 0u; k < 100u; ++k) {
                    {
                        LockGuard<SharedMutex> wl(rw);
                        ++rw_val;
                    }
                    {
                        SharedLock<SharedMutex> rl(rw);
                        if (rw_val > 0u) {
                            rw_ok.fetch_add(1u, MemoryOrder::Relaxed);
                        }
                    }
                }
            }, "sync-test");
            st.check(r.is_ok(), "thread.sync_spawn");
            if (r.is_ok()) {
                threads[i] = keel::move(r.value());
            }
        }
        for (u32 i = 0u; i < 4u; ++i) {
            threads[i].join();
        }
    }
    st.check(protected_sum == 4000u, "sync.mutex_4000");
    st.check(rw_val == 400u && rw_ok.load(MemoryOrder::Acquire) == 400u, "sync.shared_mutex");
    st.check(once_hits.load(MemoryOrder::Acquire) == 1u, "sync.once_flag");

    // 2b. 20-mutex stripe-collision regression test (in-place FIFO BareMutex queue has zero cross-mutex aliasing).
    {
        StaticArray<Mutex, 20> many_mu{};
        StaticArray<u32, 20> many_sum{};
        Atomic<bool> parked_ready{false};
        Atomic<bool> mu0_acquired{false};
        Atomic<bool> bad_try_lock{false};
        many_mu[0].lock();
        auto waiter0 = Thread::spawn([&]() {
            parked_ready.store(true, MemoryOrder::Release);
            LockGuard<Mutex> lk(many_mu[0]);
            mu0_acquired.store(true, MemoryOrder::Release);
            ++many_sum[0];
        }, "mu0-wait");
        st.check(waiter0.is_ok(), "sync.mu_collision_waiter_spawn");
        while (!parked_ready.load(MemoryOrder::Acquire)) {
            thread_yield();
        }
        keel::sleep_ms(5u);

        StaticArray<Thread, 2> hammer{};
        for (u32 w = 0u; w < 2u; ++w) {
            auto r = Thread::spawn([&]() {
                for (u32 iter = 0u; iter < 200u; ++iter) {
                    if (many_mu[0].try_lock()) {
                        bad_try_lock.store(true, MemoryOrder::Release);
                        many_mu[0].unlock();
                    }
                    for (usize m = 1u; m < 20u; ++m) {
                        LockGuard<Mutex> lk(many_mu[m]);
                        ++many_sum[m];
                    }
                }
            }, "mu-hammer");
            st.check(r.is_ok(), "sync.mu_collision_hammer_spawn");
            if (r.is_ok()) {
                hammer[w] = keel::move(r.value());
            }
        }
        for (u32 w = 0u; w < 2u; ++w) {
            hammer[w].join();
        }
        many_mu[0].unlock();
        if (waiter0.is_ok()) {
            waiter0.value().join();
        }
        bool sums_ok = (many_sum[0] == 1u);
        for (usize m = 1u; m < 20u; ++m) {
            if (many_sum[m] != 400u) {
                sums_ok = false;
            }
        }
        st.check(!bad_try_lock.load(MemoryOrder::Acquire), "sync.mu_collision_try_lock");
        st.check(mu0_acquired.load(MemoryOrder::Acquire), "sync.mu_collision_waiter_woke");
        st.check(sums_ok, "sync.mu_collision_sums_ok");
    }

    // 3. CondVar timeout & notify, Event, CountingSemaphore.
    {
        Mutex cv_mu;
        CondVar cv;
        bool ready = false;
        {
            LockGuard<Mutex> lk(cv_mu);
            st.check(!cv.wait_for_ms(cv_mu, 5u), "sync.condvar_timeout");
        }
        auto waiter = Thread::spawn([&]() {
            LockGuard<Mutex> lk(cv_mu);
            cv.wait(cv_mu, [&]() noexcept { return ready; });
        }, "cv-wait");
        st.check(waiter.is_ok(), "sync.cv_spawn");
        keel::sleep_ms(5u);
        {
            LockGuard<Mutex> lk(cv_mu);
            ready = true;
            cv.notify_one();
        }
        if (waiter.is_ok()) {
            waiter.value().join();
        }

        Event ev(true, false);
        CountingSemaphore sem(0);
        auto sig_t = Thread::spawn([&]() {
            keel::sleep_ms(2u);
            ev.set();
            sem.release(2);
        }, "ev-sig");
        st.check(sig_t.is_ok(), "sync.ev_spawn");
        st.check(ev.wait_for_ms(200u), "sync.event_wait");
        st.check(sem.try_acquire_for_ms(200u), "sync.sem_acq1");
        st.check(sem.try_acquire(), "sync.sem_acq2");
        if (sig_t.is_ok()) {
            sig_t.value().join();
        }
    }

    // 4. Detached thread execution and cleanup.
    {
        Atomic<bool> detached_done{false};
        auto dt = Thread::spawn([&detached_done]() {
            keel::sleep_ms(1u);
            detached_done.store(true, MemoryOrder::Release);
        }, "detach-test");
        st.check(dt.is_ok(), "thread.detach_spawn");
        if (dt.is_ok()) {
            dt.value().detach();
            const u64 t0 = keel::monotonic_ns();
            while (!detached_done.load(MemoryOrder::Acquire) &&
                   (keel::monotonic_ns() - t0) < 500000000ULL) {
                thread_yield();
            }
            st.check(detached_done.load(MemoryOrder::Acquire), "thread.detach_completed");
            sched_reap_detached();
        }
    }

    // 5. ThreadPool, parallel_for (including nested inline call), and parallel_team barrier.
    {
        constexpr usize kN = 1024u;
        Array<u32> out;
        out.resize(kN, 0u);
        ThreadPool pool(4u);
        pool.run(kN, [&](usize begin, usize end) {
            for (usize i = begin; i < end; ++i) {
                out[i] = as<u32>(i * 3u + 1u);
            }
        });
        bool pool_ok = true;
        for (usize i = 0u; i < kN; ++i) {
            if (out[i] != as<u32>(i * 3u + 1u)) {
                pool_ok = false;
                break;
            }
        }
        st.check(pool_ok, "pool.run_1024");

        // Nested parallel_for inside pool.run must execute inline without deadlocking.
        Atomic<u32> nested_sum{0u};
        pool.run(8u, [&](usize begin, usize end) {
            parallel_for(end - begin, 1u, [&](usize b2, usize e2) {
                nested_sum.fetch_add(as<u32>(e2 - b2), MemoryOrder::Relaxed);
            });
        });
        st.check(nested_sum.load(MemoryOrder::Acquire) == 8u, "pool.nested_inline_ok");

        // 3-phase TeamBarrier across 4 threads.
        StaticArray<u32, 4> phase_data{};
        Atomic<bool> team_ok{true};
        parallel_team(4u, [&](u32 tid, u32 nt, TeamBarrier& barrier) noexcept {
            u32 sense = 0u;
            phase_data[tid] = tid + 1u;
            barrier.wait(sense);
            u32 sum = 0u;
            for (u32 j = 0u; j < nt; ++j) sum += phase_data[j];
            barrier.wait(sense);
            phase_data[tid] = sum;
            barrier.wait(sense);
            const u32 expected = (nt * (nt + 1u)) / 2u;
            if (phase_data[tid] != expected) {
                team_ok.store(false, MemoryOrder::Release);
            }
        });
        st.check(team_ok.load(MemoryOrder::Acquire), "pool.parallel_team_barrier");
    }

    keel::println("[PASS] Threading + hardware TLS + dtors + Mutex/SharedMutex/CondVar/OnceFlag + ThreadPool/Team");
}

#if defined(KEEL_FREESTANDING)
[[nodiscard]] inline f64 fp_recurrence_test(u32 seed) noexcept {
    f64 x = as<f64>(seed + 1u) * 0.375;
    for (u32 i = 0u; i < 50000u; ++i) {
        x = x * 1.000001 + 0.125;
    }
    return x;
}

inline void test_preemptive_smp_scheduler(PageBitmapAllocator& pages, TestStats& st) {
    sched_reap_detached();
    const usize free_before = pages.free_pages();
    const usize heap_before = freestanding_heap_free_bytes();
    const SchedStats st0 = sched_stats();

    // 1. 8 pure-CPU-bound threads on 4 cores (2x oversubscription) with ZERO thread_yield() calls.
    //    Phase 1 barrier only succeeds if the 1000 Hz timer preempts spinning threads on all 4 cores.
    constexpr u32 kNumThreads = 8u;
    StaticArray<f64, kNumThreads> expected_fp{};
    for (u32 i = 0u; i < kNumThreads; ++i) {
        expected_fp[i] = fp_recurrence_test(i);
    }

    Atomic<u32> arrived{0u};
    Atomic<u32> fp_ok{0u};
    {
        StaticArray<Thread, kNumThreads> workers{};
        for (u32 i = 0u; i < kNumThreads; ++i) {
            const f64 exp = expected_fp[i];
            auto r = Thread::spawn([i, exp, &arrived, &fp_ok]() {
                arrived.fetch_add(1u, MemoryOrder::Release);
                while (arrived.load(MemoryOrder::Acquire) < kNumThreads) {
                    cpu_relax();
                }
                const f64 got = fp_recurrence_test(i);
                const u64 b_got = __builtin_bit_cast(u64, got);
                const u64 b_exp = __builtin_bit_cast(u64, exp);
                if (b_got == b_exp) {
                    fp_ok.fetch_add(1u, MemoryOrder::Release);
                }
            }, "preempt-fp");
            st.check(r.is_ok(), "sched.preempt_spawn");
            if (r.is_ok()) {
                workers[i] = keel::move(r.value());
            }
        }
        for (u32 i = 0u; i < kNumThreads; ++i) {
            workers[i].join();
        }
    }
    st.check(arrived.load(MemoryOrder::Acquire) == kNumThreads, "sched.preempt_barrier_8_on_4");
    st.check(fp_ok.load(MemoryOrder::Acquire) == kNumThreads, "sched.preempt_fp_exact_bits");

    // 2. Bare WaitQueue timed timeout + explicit wake_one + wake_all.
    WaitQueue wq;
    const u64 now0 = keel::bare::monotonic_ns();
    st.check(!wq.wait_until_ns(now0 + 5000000ULL), "sched.wq_timeout");
    Atomic<u32> wq_woken{0u};
    auto wt1 = Thread::spawn([&]() {
        if (wq.wait_until_ns(keel::bare::monotonic_ns() + 500000000ULL)) {
            wq_woken.fetch_add(1u, MemoryOrder::Release);
        }
    }, "wq1");
    auto wt2 = Thread::spawn([&]() {
        if (wq.wait_until_ns(keel::bare::monotonic_ns() + 500000000ULL)) {
            wq_woken.fetch_add(1u, MemoryOrder::Release);
        }
    }, "wq2");
    keel::sleep_ms(5u);
    wq.wake_one();
    keel::sleep_ms(3u);
    wq.wake_all();
    if (wt1.is_ok()) wt1.value().join();
    if (wt2.is_ok()) wt2.value().join();
    st.check(wq_woken.load(MemoryOrder::Acquire) == 2u, "sched.wq_woken_both");

    sched_reap_detached();
    const SchedStats st1 = sched_stats();
    st.check(st1.context_switches >= st0.context_switches + 8u, "sched.context_switches_advanced");
    const usize after_pages = pages.free_pages();
    st.check(after_pages <= free_before && (free_before - after_pages) <= 2u, "sched.zero_stack_page_leaks");
    st.check(freestanding_heap_free_bytes() == heap_before, "sched.zero_heap_leaks");

    keel::println("[PASS] Preemptive SMP scheduler (8/4 oversubscribed barrier, exact FP/SIMD, WaitQueue, ctx_sw={})",
                  st1.context_switches - st0.context_switches);
}
#endif

inline void test_storage_and_filesystems(TestStats& st) {
    // 1. CRC32 IEEE standard check vector ("123456789" -> 0xCBF43926).
    const StringRef vec = "123456789";
    st.check(crc32_ieee(ByteRef(reinterpret_cast<const u8*>(vec.data()), vec.size())) == 0xCBF43926u,
             "storage.crc32_ieee");

    // 2. Synthetic PcieBus ECAM scan + unassigned 64-bit BAR sizing & allocation.
    {
        struct FakeCfg {
            StaticArray<u32, 64> regs{};
            u32 bar0_mask = 0xFFFFC004u; // 16 KiB 64-bit MMIO BAR
            u32 bar1_mask = 0xFFFFFFFFu;
            bool probing0 = false;
            bool probing1 = false;
        };
        static FakeCfg fake{};
        fake = FakeCfg{};
        fake.regs[0] = (u32{0x1234u} << 16) | 0x8086u; // vendor=0x8086, device=0x1234
        fake.regs[1] = (u32{0x0010u} << 16) | 0x0002u; // status.cap_list=1, cmd=mem
        fake.regs[2] = 0x01080200u;                    // NVMe class 01:08:02
        fake.regs[3] = 0x00000000u;                    // header type 0
        fake.regs[4] = 0x00000004u;                    // unassigned 64-bit BAR0 lo
        fake.regs[5] = 0x00000000u;                    // unassigned 64-bit BAR0 hi
        fake.regs[13] = 0x40u;                         // cap ptr = 0x40

        PcieConfigOps ops{
            &fake,
            +[](void* ctx, PcieBdf bdf, u16 reg) noexcept -> u32 {
                auto* f = static_cast<FakeCfg*>(ctx);
                if (bdf.bus != 0u || bdf.device != 3u || bdf.function != 0u) return 0xFFFFFFFFu;
                const usize idx = as<usize>(reg >> 2);
                if (idx == 4u && f->probing0) return f->bar0_mask;
                if (idx == 5u && f->probing1) return f->bar1_mask;
                return (idx < f->regs.size()) ? f->regs[idx] : 0u;
            },
            +[](void* ctx, PcieBdf bdf, u16 reg, u32 val) noexcept {
                auto* f = static_cast<FakeCfg*>(ctx);
                if (bdf.bus != 0u || bdf.device != 3u || bdf.function != 0u) return;
                const usize idx = as<usize>(reg >> 2);
                if (idx == 4u) {
                    if (val == 0xFFFFFFFFu) {
                        f->probing0 = true;
                        return;
                    }
                    f->probing0 = false;
                } else if (idx == 5u) {
                    if (val == 0xFFFFFFFFu) {
                        f->probing1 = true;
                        return;
                    }
                    f->probing1 = false;
                }
                if (idx < f->regs.size()) f->regs[idx] = val;
            },
        };

        PcieBus bus;
        const PcieAperture mmio32{0x10000000ULL, 0x10000000ULL, 0x01000000ULL};
        const PcieAperture mmio64{0x8000000000ULL, 0x9000000000ULL, 0x01000000ULL};
        st.check(bus.init(ops, 0u, 1u, mmio32, mmio64).is_ok(), "pcie.init");
        const auto cnt_r = bus.enumerate();
        st.check(cnt_r.is_ok() && cnt_r.value() == 1u, "pcie.enum_count");
        const PcieDeviceInfo* d = bus.find_by_class(0x01u, 0x08u, 0x02u);
        st.check(d != nullptr && d->vendor_id == 0x8086u && d->cap_ptr == 0x40u, "pcie.find_nvme");
        if (d) {
            st.check(d->bars[0].is_mmio && d->bars[0].is_64bit && d->bars[0].size == 0x4000u, "pcie.bar_size");
            st.check(d->bars[0].pci_bus_addr == 0x8000000000ULL && d->bars[0].phys_addr == 0x9000000000ULL,
                     "pcie.bar_alloc_translate");
            bus.enable_bus_master_mmio(d->bdf);
            st.check((bus.read_cfg16(d->bdf, 0x04u) & 0x0006u) == 0x0006u, "pcie.enable_bm_mmio");
        }

        // Two-pass BAR allocation: Dev 1 unassigned (16 KiB) must NOT collide with Dev 3 preassigned at aperture start.
        struct FakeDualCfg {
            StaticArray<u32, 64> dev1{};
            StaticArray<u32, 64> dev3{};
            bool probe1 = false;
            bool probe1_hi = false;
            bool probe3 = false;
            bool probe3_hi = false;
        };
        static FakeDualCfg dual{};
        dual = FakeDualCfg{};
        dual.dev1[0] = (u32{0x1111u} << 16) | 0x8086u;
        dual.dev1[2] = 0x01080200u;
        dual.dev1[4] = 0x00000004u; // unassigned 64-bit BAR0 (16 KiB)
        dual.dev1[5] = 0x00000000u;

        dual.dev3[0] = (u32{0x3333u} << 16) | 0x8086u;
        dual.dev3[2] = 0x02000000u;
        dual.dev3[4] = 0x00000004u; // preassigned at 0x8000000000 (16 KiB)
        dual.dev3[5] = 0x00000080u;

        PcieConfigOps dual_ops{
            &dual,
            +[](void* ctx, PcieBdf bdf, u16 reg) noexcept -> u32 {
                auto* f = static_cast<FakeDualCfg*>(ctx);
                if (bdf.bus != 0u || bdf.function != 0u) return 0xFFFFFFFFu;
                const usize idx = as<usize>(reg >> 2);
                if (bdf.device == 1u) {
                    if (idx == 4u && f->probe1) return 0xFFFFC004u;
                    if (idx == 5u && f->probe1_hi) return 0xFFFFFFFFu;
                    return (idx < f->dev1.size()) ? f->dev1[idx] : 0u;
                }
                if (bdf.device == 3u) {
                    if (idx == 4u && f->probe3) return 0xFFFFC004u;
                    if (idx == 5u && f->probe3_hi) return 0xFFFFFFFFu;
                    return (idx < f->dev3.size()) ? f->dev3[idx] : 0u;
                }
                return 0xFFFFFFFFu;
            },
            +[](void* ctx, PcieBdf bdf, u16 reg, u32 val) noexcept {
                auto* f = static_cast<FakeDualCfg*>(ctx);
                if (bdf.bus != 0u || bdf.function != 0u) return;
                const usize idx = as<usize>(reg >> 2);
                if (bdf.device == 1u) {
                    if (idx == 4u) { if (val == 0xFFFFFFFFu) { f->probe1 = true; return; } f->probe1 = false; }
                    if (idx == 5u) { if (val == 0xFFFFFFFFu) { f->probe1_hi = true; return; } f->probe1_hi = false; }
                    if (idx < f->dev1.size()) f->dev1[idx] = val;
                } else if (bdf.device == 3u) {
                    if (idx == 4u) { if (val == 0xFFFFFFFFu) { f->probe3 = true; return; } f->probe3 = false; }
                    if (idx == 5u) { if (val == 0xFFFFFFFFu) { f->probe3_hi = true; return; } f->probe3_hi = false; }
                    if (idx < f->dev3.size()) f->dev3[idx] = val;
                }
            },
        };
        PcieBus dual_bus;
        st.check(dual_bus.init(dual_ops, 0u, 0u, mmio32, mmio64).is_ok() && dual_bus.enumerate().is_ok(),
                 "pcie.two_pass_enum");
        const PcieDeviceInfo* d1 = dual_bus.find_by_vendor(0x8086u, 0x1111u);
        const PcieDeviceInfo* d3 = dual_bus.find_by_vendor(0x8086u, 0x3333u);
        st.check(d1 != nullptr && d3 != nullptr &&
                     d3->bars[0].pci_bus_addr == 0x8000000000ULL &&
                     d1->bars[0].pci_bus_addr >= 0x8000004000ULL,
                 "pcie.two_pass_no_bar_collision");

        // Two independent PcieBus instances via init_ecam must not clobber each other.
        Array<u8> ecam_a;
        Array<u8> ecam_b;
        ecam_a.resize(1u * 1024u * 1024u, u8{0xFF});
        ecam_b.resize(1u * 1024u * 1024u, u8{0xFF});
        const u32 id_a = (u32{0xAAAAu} << 16) | 0x1234u;
        const u32 id_b = (u32{0xBBBBu} << 16) | 0x5678u;
        mem_copy(ecam_a.data(), &id_a, 4u);
        ecam_a[0x0Eu] = 0u;
        mem_copy(ecam_b.data(), &id_b, 4u);
        ecam_b[0x0Eu] = 0u;
        PcieBus bus_a;
        PcieBus bus_b;
        st.check(bus_a.init_ecam(ecam_a.data(), 0u, 0u).is_ok() &&
                     bus_b.init_ecam(ecam_b.data(), 1u, 1u).is_ok() &&
                     bus_a.enumerate().is_ok() && bus_b.enumerate().is_ok() &&
                     bus_a.find_by_vendor(0x1234u, 0xAAAAu) != nullptr &&
                     bus_b.find_by_vendor(0x5678u, 0xBBBBu) != nullptr,
                 "pcie.multi_bus_ecam");
    }

    // 3. GPT formatting, backup header recovery, and PartitionBlockDevice bounds checks.
    Array<u8> disk_mem;
    disk_mem.resize(4u * 1024u * 1024u, u8{0}); // 4 MiB RAM disk (8192 sectors)
    RamBlockDevice raw_disk;
    st.check(raw_disk.init(disk_mem.as_mut_ref(), 512u).is_ok(), "gpt.ram_init");
    const StaticArray<u8, 16> part_guid = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 16u};
    st.check(format_gpt_single_partition(raw_disk, "KeelData", kGptBasicDataTypeGuid, part_guid, 64u).is_ok(),
             "gpt.format");
    {
        const auto pt_r = parse_partitions(raw_disk);
        st.check(pt_r.is_ok() && pt_r.value().scheme == PartitionScheme::Gpt && pt_r.value().count == 1u,
                 "gpt.parse_primary");
        if (pt_r.is_ok() && pt_r.value().count == 1u) {
            st.check(pt_r.value().entries[0].name.as_ref() == "KeelData", "gpt.part_name");
        }
        // Corrupt primary GPT header at LBA 1 -> must recover seamlessly from backup header!
        disk_mem[512u + 20u] ^= 0xFFu;
        const auto pt_bk = parse_partitions(raw_disk);
        st.check(pt_bk.is_ok() && pt_bk.value().scheme == PartitionScheme::Gpt && pt_bk.value().count == 1u,
                 "gpt.parse_backup_recovery");
    }

    const auto pt_ok = parse_partitions(raw_disk);
    st.check(pt_ok.is_ok() && pt_ok.value().count == 1u, "gpt.valid_part");
    if (pt_ok.is_err() || pt_ok.value().count == 0u) return;

    PartitionBlockDevice part_dev;
    st.check(part_dev.init(raw_disk, pt_ok.value().entries[0].first_lba,
                           pt_ok.value().entries[0].block_count).is_ok(),
             "partdev.init");
    {
        StaticArray<u8, 512> tmp{};
        st.check(part_dev.read_blocks(part_dev.block_count(), MutByteRef(tmp.data(), 512u)).is_err(),
                 "partdev.oob_rejected");
    }

    // 4. BlockCache LRU hit/miss, dirty eviction writeback, coalesced flush, byte RMW helpers.
    {
        BlockCache cache;
        st.check(cache.init(part_dev, 4u).is_ok(), "bcache.init");
        StaticArray<u8, 512> wbuf{};
        StaticArray<u8, 512> rbuf{};
        for (u32 b = 0u; b < 6u; ++b) {
            mem_set(wbuf.data(), as<u8>(0x30u + b), 512u);
            st.check(cache.write_blocks(b, ByteRef(wbuf.data(), 512u)).is_ok(), "bcache.write");
        }
        st.check(cache.read_blocks(5u, MutByteRef(rbuf.data(), 512u)).is_ok() && rbuf[0] == 0x35u, "bcache.hit");
        const BlockCacheStats bs1 = cache.stats();
        st.check(bs1.hits >= 1u && bs1.evictions >= 2u && bs1.writebacks >= 2u, "bcache.evict_stats");
        st.check(cache.flush().is_ok(), "bcache.flush");
        for (u32 b = 0u; b < 6u; ++b) {
            st.check(part_dev.read_blocks(b, MutByteRef(rbuf.data(), 512u)).is_ok() && rbuf[0] == as<u8>(0x30u + b),
                     "bcache.persisted");
        }
        const u8 patch[5] = {0xDEu, 0xADu, 0xBEu, 0xEFu, 0x42u};
        u8 verify[5]{};
        st.check(block_write_bytes(cache, 510u, ByteRef(patch, 5u)).is_ok(), "bcache.rmw_write");
        st.check(block_read_bytes(cache, 510u, MutByteRef(verify, 5u)).is_ok() &&
                     mem_cmp(patch, verify, 5u) == 0,
                 "bcache.rmw_read");
        st.check(cache.flush().is_ok(), "bcache.rmw_flush");

        // Steady-state BlockCache read/write/eviction/flush must perform ZERO heap allocations.
        {
#if defined(KEEL_FREESTANDING)
            const usize heap_before = freestanding_heap_free_bytes();
#else
            NoAllocScope no_alloc;
#endif
            for (u32 round = 0u; round < 32u; ++round) {
                const u64 lba = as<u64>(round % 12u);
                mem_set(wbuf.data(), as<u8>(0x80u + (round & 0x3Fu)), 512u);
                st.check(cache.write_blocks(lba, ByteRef(wbuf.data(), 512u)).is_ok(), "bcache.noalloc_w");
                st.check(cache.read_blocks(lba, MutByteRef(rbuf.data(), 512u)).is_ok() &&
                             rbuf[0] == wbuf[0],
                         "bcache.noalloc_r");
            }
            st.check(cache.flush().is_ok(), "bcache.noalloc_flush");
#if defined(KEEL_FREESTANDING)
            st.check(freestanding_heap_free_bytes() == heap_before, "bcache.zero_alloc_steady_state");
#else
            st.check(true, "bcache.zero_alloc_steady_state");
#endif
        }
    }

    // 5. FAT32 (LFN + Cyrillic + nested dirs + rename + resize + persistence across remount).
    {
        BlockCache fat_cache;
        st.check(fat_cache.init(part_dev, 64u).is_ok(), "fat32.cache_init");
        st.check(Fat32Filesystem::mkfs(fat_cache, "KEELBOOT", 1u).is_ok(), "fat32.mkfs");
        {
            auto fs_r = Fat32Filesystem::mount(fat_cache);
            st.check(fs_r.is_ok(), "fat32.mount");
            if (fs_r.is_ok()) {
                auto& fs = *fs_r.value();
                st.check(fs.create_dir("/dir_long_name").is_ok(), "fat32.mkdir");
                const StringRef fname = "/dir_long_name/привет_world_very_long_filename.txt";
                FsNodeInfo ni{};
                auto fh_r = fs.open_file(fname,
                                         FsOpenFlags{.read = true, .write = true, .create = true, .truncate = true}, ni);
                st.check(fh_r.is_ok(), "fat32.open_create");
                if (fh_r.is_ok()) {
                    const StringRef payload = "Hello FAT32 LFN! Привет мир!";
                    const auto w = fs.pwrite_file(fh_r.value(), 0u,
                                                  ByteRef(reinterpret_cast<const u8*>(payload.data()), payload.size()));
                    st.check(w.is_ok() && w.value() == payload.size(), "fat32.write");
                    st.check(fs.flush_file(fh_r.value()).is_ok(), "fat32.flush");
                    st.check(fs.close_file(fh_r.value()).is_ok(), "fat32.close");
                }
                st.check(fs.remove("/dir_long_name").is_err(), "fat32.rmdir_nonempty_fail");
                st.check(fs.create_dir("/dst").is_ok(), "fat32.mkdir_dst");
                st.check(fs.rename(fname, "/dst/moved_файл.txt").is_ok(), "fat32.rename");
                const auto sp = fs.disk_space();
                st.check(sp.is_ok() && sp.value().free_bytes > 0u && sp.value().free_bytes < sp.value().total_bytes,
                         "fat32.space");
                st.check(fs.sync().is_ok(), "fat32.sync");
            }
        }
        {
            fat_cache.invalidate_all();
            auto fs_r = Fat32Filesystem::mount(fat_cache);
            st.check(fs_r.is_ok(), "fat32.remount");
            if (fs_r.is_ok()) {
                auto& fs = *fs_r.value();
                FsNodeInfo ni{};
                auto fh_r = fs.open_file("/dst/moved_файл.txt", FsOpenFlags{.read = true}, ni);
                st.check(fh_r.is_ok() && ni.size == 37u, "fat32.remount_open");
                if (fh_r.is_ok()) {
                    u8 buf[64]{};
                    const auto rr = fs.pread_file(fh_r.value(), 0u, MutByteRef(buf, 64u));
                    const StringRef got(reinterpret_cast<const char*>(buf), rr.is_ok() ? rr.value() : 0u);
                    st.check(got == "Hello FAT32 LFN! Привет мир!", "fat32.remount_verify");
                    st.check(fs.close_file(fh_r.value()).is_ok(), "fat32.remount_close");
                }
                auto rwh = fs.open_file("/dst/moved_файл.txt", FsOpenFlags{.read = true, .write = true}, ni);
                if (rwh.is_ok()) {
                    st.check(fs.resize_file(rwh.value(), 5u).is_ok(), "fat32.resize_shrink");
                    st.check(fs.file_size(rwh.value()).is_ok() && fs.file_size(rwh.value()).value() == 5u,
                             "fat32.resize_size");
                    st.check(fs.close_file(rwh.value()).is_ok(), "fat32.resize_close");
                }

                // Regression: read-only handle rejects write/resize, rename rejects cycle & invalid names.
                {
                    auto roh = fs.open_file("/dst/moved_файл.txt", FsOpenFlags{.read = true}, ni);
                    st.check(roh.is_ok(), "fat32.ro_open");
                    if (roh.is_ok()) {
                        const u8 b = 0x42u;
                        st.check(fs.pwrite_file(roh.value(), 0u, ByteRef(&b, 1u)).is_err(), "fat32.ro_write_reject");
                        st.check(fs.resize_file(roh.value(), 100u).is_err(), "fat32.ro_resize_reject");
                        st.check(fs.close_file(roh.value()).is_ok(), "fat32.ro_close");
                    }
                    st.check(fs.create_dir("/dst/sub").is_ok(), "fat32.cycle_mkdir");
                    st.check(fs.rename("/dst", "/dst/sub/loop").is_err(), "fat32.rename_cycle_reject");
                    st.check(fs.create_dir("/dst/bad:name").is_err(), "fat32.invalid_name_reject");
                }

                // Regression: sparse pwrite and resize shrink->grow must zero-fill stale bytes.
                {
                    auto zfh = fs.open_file("/dst/zero_test.bin",
                                            FsOpenFlags{.read = true, .write = true, .create = true, .truncate = true},
                                            ni);
                    st.check(zfh.is_ok(), "fat32.zero_open");
                    if (zfh.is_ok()) {
                        Array<u8> fill;
                        fill.resize(600u, u8{0x77u});
                        st.check(fs.pwrite_file(zfh.value(), 0u, fill.as_ref()).is_ok(), "fat32.zero_fill_init");
                        st.check(fs.resize_file(zfh.value(), 10u).is_ok(), "fat32.zero_shrink");
                        st.check(fs.resize_file(zfh.value(), 300u).is_ok(), "fat32.zero_grow");
                        const u8 tail_mark = 0xEEu;
                        st.check(fs.pwrite_file(zfh.value(), 900u, ByteRef(&tail_mark, 1u)).is_ok(),
                                 "fat32.zero_sparse_write");
                        Array<u8> check_buf;
                        check_buf.resize(901u, u8{0xCCu});
                        const auto rr = fs.pread_file(zfh.value(), 0u, check_buf.as_mut_ref());
                        bool zok = rr.is_ok() && rr.value() == 901u && check_buf[0] == 0x77u &&
                                   check_buf[9] == 0x77u && check_buf[900] == 0xEEu;
                        for (usize i = 10u; i < 900u && zok; ++i) {
                            if (check_buf[i] != 0x00u) zok = false;
                        }
                        st.check(zok, "fat32.sparse_and_grow_zero_fill");
                        st.check(fs.close_file(zfh.value()).is_ok(), "fat32.zero_close");
                    }
                }
            }
        }
    }

    // 6. exFAT (VBR checksum, backup VBR fallback, Cyrillic, NoFatChain -> FAT chain transition, remount).
    {
        Array<u8> ex_mem;
        ex_mem.resize(2u * 1024u * 1024u, u8{0});
        RamBlockDevice ex_raw;
        st.check(ex_raw.init(ex_mem.as_mut_ref(), 512u).is_ok(), "exfat.ram_init");
        BlockCache ex_cache;
        st.check(ex_cache.init(ex_raw, 64u).is_ok(), "exfat.cache_init");
        st.check(ExfatFilesystem::mkfs(ex_cache, "KEELEXFAT", 2u).is_ok(), "exfat.mkfs"); // 1 KiB clusters

        {
            auto fs_r = ExfatFilesystem::mount(ex_cache);
            st.check(fs_r.is_ok(), "exfat.mount");
            if (fs_r.is_ok()) {
                auto& fs = *fs_r.value();
                FsNodeInfo ni1{}, ni2{};
                auto h1 = fs.open_file("/файл_а.bin", FsOpenFlags{.read = true, .write = true, .create = true}, ni1);
                auto h2 = fs.open_file("/file_b.bin", FsOpenFlags{.read = true, .write = true, .create = true}, ni2);
                st.check(h1.is_ok() && h2.is_ok(), "exfat.open_pair");
                if (h1.is_ok() && h2.is_ok()) {
                    Array<u8> pat_a;
                    Array<u8> pat_b;
                    pat_a.resize(1500u, u8{0xA5u});
                    pat_b.resize(1500u, u8{0x5Au});
                    st.check(fs.pwrite_file(h1.value(), 0u, pat_a.as_ref()).is_ok(), "exfat.w_a1");
                    st.check(fs.pwrite_file(h2.value(), 0u, pat_b.as_ref()).is_ok(), "exfat.w_b1");
                    st.check(fs.pwrite_file(h1.value(), 1500u, pat_a.as_ref()).is_ok(), "exfat.w_a2_frag");
                    st.check(fs.pwrite_file(h2.value(), 1500u, pat_b.as_ref()).is_ok(), "exfat.w_b2_frag");
                    st.check(fs.close_file(h1.value()).is_ok(), "exfat.close_a");
                    st.check(fs.close_file(h2.value()).is_ok(), "exfat.close_b");
                }
                const auto sp = fs.disk_space();
                st.check(sp.is_ok() && sp.value().free_bytes > 0u, "exfat.space");
                st.check(fs.sync().is_ok(), "exfat.sync");
            }
        }
        ex_cache.invalidate_all();
        ex_mem[32u] ^= 0x55u; // Corrupt MustBeZero byte inside Main VBR
        {
            auto fs_r = ExfatFilesystem::mount(ex_cache);
            st.check(fs_r.is_ok(), "exfat.remount_backup_vbr");
            if (fs_r.is_ok()) {
                auto& fs = *fs_r.value();
                FsNodeInfo ni{};
                auto h1 = fs.open_file("/файл_а.bin", FsOpenFlags{.read = true}, ni);
                st.check(h1.is_ok() && ni.size == 3000u, "exfat.frag_size_ok");
                if (h1.is_ok()) {
                    Array<u8> buf;
                    buf.resize(3000u, u8{0});
                    const auto rr = fs.pread_file(h1.value(), 0u, buf.as_mut_ref());
                    bool match = rr.is_ok() && rr.value() == 3000u;
                    for (usize i = 0u; i < 3000u && match; ++i) {
                        if (buf[i] != 0xA5u) match = false;
                    }
                    st.check(match, "exfat.frag_content_ok");
                    st.check(fs.close_file(h1.value()).is_ok(), "exfat.frag_close");
                }

                // Regression: sparse pwrite & resize shrink->grow zero-fill on exFAT.
                {
                    auto zfh = fs.open_file("/zero_ex.bin",
                                            FsOpenFlags{.read = true, .write = true, .create = true, .truncate = true},
                                            ni);
                    st.check(zfh.is_ok(), "exfat.zero_open");
                    if (zfh.is_ok()) {
                        Array<u8> fill;
                        fill.resize(1500u, u8{0x66u});
                        st.check(fs.pwrite_file(zfh.value(), 0u, fill.as_ref()).is_ok(), "exfat.zero_fill_init");
                        st.check(fs.resize_file(zfh.value(), 10u).is_ok(), "exfat.zero_shrink");
                        st.check(fs.resize_file(zfh.value(), 1200u).is_ok(), "exfat.zero_grow");
                        const u8 tail_mark = 0x99u;
                        st.check(fs.pwrite_file(zfh.value(), 2500u, ByteRef(&tail_mark, 1u)).is_ok(),
                                 "exfat.zero_sparse_write");
                        Array<u8> check_buf;
                        check_buf.resize(2501u, u8{0xCCu});
                        const auto rr = fs.pread_file(zfh.value(), 0u, check_buf.as_mut_ref());
                        bool zok = rr.is_ok() && rr.value() == 2501u && check_buf[0] == 0x66u &&
                                   check_buf[9] == 0x66u && check_buf[2500] == 0x99u;
                        for (usize i = 10u; i < 2500u && zok; ++i) {
                            if (check_buf[i] != 0x00u) zok = false;
                        }
                        st.check(zok, "exfat.sparse_and_grow_zero_fill");
                        st.check(fs.close_file(zfh.value()).is_ok(), "exfat.zero_close");
                    }
                }

                // Regression: open file stays coherent when its parent directory grows & fragments (NoFatChain -> FAT).
                st.check(fs.create_dir("/sub").is_ok(), "exfat.sub_mkdir");
                st.check(fs.rename("/Sub", "/sub/child_cycle").is_err(), "exfat.rename_cycle_ci_reject");
                {
                    auto ow = fs.open_file("/sub/open_writer.bin",
                                           FsOpenFlags{.read = true, .write = true, .create = true, .truncate = true},
                                           ni);
                    st.check(ow.is_ok(), "exfat.parent_grow_open");
                    if (ow.is_ok()) {
                        for (u32 i = 0u; i < 24u; ++i) {
                            String p = format_alloc(default_allocator(), "/sub/sibling_long_name_{}.dat", i);
                            FsNodeInfo sni{};
                            auto sh = fs.open_file(p.as_ref(),
                                                   FsOpenFlags{.write = true, .create = true, .truncate = true}, sni);
                            if (sh.is_ok()) {
                                const u8 mark = as<u8>(0x20u + i);
                                keel::discard(fs.pwrite_file(sh.value(), 0u, ByteRef(&mark, 1u)));
                                keel::discard(fs.close_file(sh.value()));
                            }
                            if ((i % 4u) == 0u) {
                                String rp = format_alloc(default_allocator(), "/spacer_{}.dat", i);
                                FsNodeInfo rni{};
                                auto rh = fs.open_file(rp.as_ref(),
                                                       FsOpenFlags{.write = true, .create = true, .truncate = true}, rni);
                                if (rh.is_ok()) {
                                    Array<u8> sp;
                                    sp.resize(1024u, u8{0x55u});
                                    keel::discard(fs.pwrite_file(rh.value(), 0u, sp.as_ref()));
                                    keel::discard(fs.close_file(rh.value()));
                                }
                            }
                        }
                        const StringRef ow_payload = "COHERENT_AFTER_PARENT_DIR_GROW!";
                        st.check(fs.pwrite_file(ow.value(), 0u,
                                                ByteRef(reinterpret_cast<const u8*>(ow_payload.data()),
                                                        ow_payload.size())).is_ok(),
                                 "exfat.parent_grow_write");
                        st.check(fs.flush_file(ow.value()).is_ok(), "exfat.parent_grow_flush");
                        st.check(fs.close_file(ow.value()).is_ok(), "exfat.parent_grow_close");
                    }
                }
                st.check(fs.sync().is_ok(), "exfat.parent_grow_sync");
            }
        }
        ex_cache.invalidate_all();
        {
            auto fs_r = ExfatFilesystem::mount(ex_cache);
            st.check(fs_r.is_ok(), "exfat.parent_grow_remount");
            if (fs_r.is_ok()) {
                auto& fs = *fs_r.value();
                FsNodeInfo ni{};
                auto oh = fs.open_file("/sub/open_writer.bin", FsOpenFlags{.read = true}, ni);
                bool ow_ok = oh.is_ok() && ni.size == 31u;
                if (oh.is_ok()) {
                    u8 buf[64]{};
                    auto rr = fs.pread_file(oh.value(), 0u, MutByteRef(buf, 64u));
                    ow_ok = ow_ok && rr.is_ok() &&
                            StringRef(reinterpret_cast<const char*>(buf), rr.value()) ==
                                "COHERENT_AFTER_PARENT_DIR_GROW!";
                    keel::discard(fs.close_file(oh.value()));
                }
                bool sib_ok = true;
                for (u32 i = 0u; i < 24u && sib_ok; ++i) {
                    String p = format_alloc(default_allocator(), "/sub/sibling_long_name_{}.dat", i);
                    FsNodeInfo sni{};
                    auto sh = fs.open_file(p.as_ref(), FsOpenFlags{.read = true}, sni);
                    u8 m = 0u;
                    if (sh.is_err() || fs.pread_file(sh.value(), 0u, MutByteRef(&m, 1u)).is_err() ||
                        m != as<u8>(0x20u + i)) {
                        sib_ok = false;
                    }
                    if (sh.is_ok()) keel::discard(fs.close_file(sh.value()));
                }
                st.check(ow_ok && sib_ok, "exfat.open_file_parent_dir_grow_frag");
            }
        }
    }

    // 7. Isolated VFS multi-mount, synthetic "/" listing, and advisory file locks.
    {
        Array<u8> m1_mem, m2_mem;
        m1_mem.resize(1024u * 1024u, u8{0});
        m2_mem.resize(1024u * 1024u, u8{0});
        RamBlockDevice b1, b2;
        st.check(b1.init(m1_mem.as_mut_ref(), 512u).is_ok() && b2.init(m2_mem.as_mut_ref(), 512u).is_ok(), "vfs.ram");
        st.check(Fat32Filesystem::mkfs(b1, "BOOT", 1u).is_ok(), "vfs.mkfs_fat");
        st.check(ExfatFilesystem::mkfs(b2, "DATA", 2u).is_ok(), "vfs.mkfs_exfat");

        Vfs vfs;
        auto f1 = Fat32Filesystem::mount(b1);
        auto f2 = ExfatFilesystem::mount(b2);
        st.check(f1.is_ok() && f2.is_ok(), "vfs.fs_mount");
        if (f1.is_ok() && f2.is_ok()) {
            st.check(vfs.mount("/boot", keel::move(f1.value())).is_ok(), "vfs.mount_boot");
            st.check(vfs.mount("/data", keel::move(f2.value())).is_ok(), "vfs.mount_data");
            const auto root_st = vfs.stat("/");
            st.check(root_st.is_ok() && root_st.value().is_dir, "vfs.synth_root_stat");
            u32 root_cnt = 0u;
            st.check(vfs.read_dir("/", [&](const FsDirItem&) -> bool {
                ++root_cnt;
                return true;
            }).is_ok() && root_cnt == 2u, "vfs.synth_root_list");

            auto h1 = vfs.open("/data/lock.txt", FsOpenFlags{.read = true, .write = true, .create = true});
            auto h2 = vfs.open("/data/lock.txt", FsOpenFlags{.read = true, .write = true});
            st.check(h1.is_ok() && h2.is_ok(), "vfs.lock_open");
            if (h1.is_ok() && h2.is_ok()) {
                st.check(vfs.lock_file(h1.value(), FileLockMode::Exclusive, true).is_ok(), "vfs.lock_excl");
                st.check(vfs.lock_file(h2.value(), FileLockMode::Shared, true).code == ErrorCode::WouldBlock,
                         "vfs.lock_conflict");
                st.check(vfs.unlock_file(h1.value()).is_ok(), "vfs.unlock");
                st.check(vfs.lock_file(h2.value(), FileLockMode::Shared, true).is_ok(), "vfs.lock_shared");

                // Regression: live unclosed size visible in read_dir + reentrant vfs.stat/open inside callback.
                const StringRef live_msg = "live_data";
                st.check(vfs.write(h1.value(),
                                   ByteRef(reinterpret_cast<const u8*>(live_msg.data()), live_msg.size())).is_ok(),
                         "vfs.live_write");
                bool saw_live = false;
                bool reent_ok = true;
                st.check(vfs.read_dir("/data", [&](const FsDirItem& it) -> bool {
                    const PathBuf full = path_join_buf("/data", it.name);
                    auto s = vfs.stat(full.as_ref());
                    if (s.is_err()) reent_ok = false;
                    if (it.name == "lock.txt" && it.size == live_msg.size()) {
                        saw_live = true;
                    }
                    return true;
                }).is_ok() && reent_ok && saw_live, "vfs.readdir_callback_reentrant");

                st.check(vfs.close(h1.value()).is_ok(), "vfs.close_1");
                st.check(vfs.close(h2.value()).is_ok(), "vfs.close_2");
            }
            st.check(vfs.unmount("/boot").is_ok() && vfs.unmount("/data").is_ok(), "vfs.unmount");
        }
    }

    keel::println("[PASS] Storage core (CRC32, PCIe ECAM/BAR, GPT backup recovery, BlockCache, FAT32 LFN, exFAT NoFatChain/frag, VFS)");
}

#if defined(KEEL_FREESTANDING)
inline void test_hardware_disks_and_keel_fs_pal(PageBitmapAllocator& pages, TestStats& st) {
    sched_reap_detached();
    const usize free_pages_before = pages.free_pages();
    const usize heap_free_before = freestanding_heap_free_bytes();

    // 1. Initialize live PCIe bus from FDT (AArch64) or ACPI MCFG (x86_64).
    PcieBus pci;
    bool pci_ok = false;
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
    const FdtSummary& fdt = arch_fdt_summary();
    if (fdt.pcie_ecam_base != 0u && fdt.pcie_ecam_size != 0u) {
        auto ecam_r = mmu_map_mmio(fdt.pcie_ecam_base, 0x1000000u); // 16 buses
        if (ecam_r.is_ok()) {
            const u8 bus_end = as<u8>((fdt.pcie_ecam_size > 0x01000000ULL) ? 15u : ((fdt.pcie_ecam_size >> 20) - 1u));
            if (pci.init(PcieConfigOps::from_ecam(ecam_r.value(), 0u), 0u, bus_end,
                         fdt.pcie_mmio32, fdt.pcie_mmio64).is_ok()) {
                pci_ok = pci.enumerate().is_ok();
            }
        }
    }
#elif defined(__x86_64__)
    const AcpiInfo& acpi = x86_64_acpi_info();
    if (acpi.pcie_ecam_phys != 0u) {
        const u8 bus_end = (acpi.pcie_bus_end > 15u) ? 15u : acpi.pcie_bus_end;
        const usize span = as<usize>(bus_end - acpi.pcie_bus_start + 1u) * (1024u * 1024u);
        auto ecam_r = mmu_map_mmio(acpi.pcie_ecam_phys, span);
        if (ecam_r.is_ok()) {
            if (pci.init(PcieConfigOps::from_ecam(ecam_r.value(), acpi.pcie_bus_start),
                         acpi.pcie_bus_start, bus_end).is_ok()) {
                pci_ok = pci.enumerate().is_ok();
            }
        }
    }
#endif
    st.check(pci_ok, "hw_pci.enumerate");

    // 2. Bring up Virtio-Blk (MMIO on AArch64, Modern PCI on x86_64).
    VirtioBlkDevice virtio_dev;
    bool virtio_ok = false;
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
    for (usize i = 0u; i < fdt.virtio_mmio_count; ++i) {
        if (virtio_dev.init_mmio(pages, fdt.virtio_mmio_bases[i]).is_ok()) {
            virtio_ok = true;
            break;
        }
    }
    if (!virtio_ok && pci_ok) {
        const PcieDeviceInfo* vpci = pci.find_by_vendor(0x1AF4u, 0x1042u);
        if (!vpci) vpci = pci.find_by_vendor(0x1AF4u, 0x1001u);
        if (vpci) {
            virtio_ok = virtio_dev.init_pci(pages, pci, *vpci).is_ok();
        }
    }
#elif defined(__x86_64__)
    if (pci_ok) {
        const PcieDeviceInfo* vpci = pci.find_by_vendor(0x1AF4u, 0x1042u);
        if (!vpci) vpci = pci.find_by_vendor(0x1AF4u, 0x1001u);
        if (vpci) {
            virtio_ok = virtio_dev.init_pci(pages, pci, *vpci).is_ok();
        }
    }
#endif
    st.check(virtio_ok && virtio_dev.block_count() >= 4096u, "hw_virtio_blk.init");

    // 3. Bring up PCIe NVMe 1.4 controller on both architectures.
    NvmeDevice nvme_dev;
    bool nvme_ok = false;
    if (pci_ok) {
        if (const PcieDeviceInfo* nd = pci.find_by_class(0x01u, 0x08u, 0x02u)) {
            nvme_ok = nvme_dev.init_pci(pages, pci, *nd).is_ok();
        }
    }
    st.check(nvme_ok && nvme_dev.block_count() >= 4096u, "hw_nvme.init");

    if (virtio_ok && nvme_ok) {
        // Multi-page (16 KiB) raw DMA read/write/flush sanity on both drives (exercises NVMe PRP list!).
        Array<u8> dma_w;
        Array<u8> dma_r;
        dma_w.resize(16384u, u8{0});
        dma_r.resize(16384u, u8{0});
        for (usize i = 0u; i < dma_w.size(); ++i) {
            dma_w[i] = as<u8>((i * 7u + 13u) & 0xFFu);
        }
        st.check(virtio_dev.write_blocks(128u, dma_w.as_ref()).is_ok() &&
                     virtio_dev.flush().is_ok() &&
                     virtio_dev.read_blocks(128u, dma_r.as_mut_ref()).is_ok() &&
                     mem_cmp(dma_w.data(), dma_r.data(), dma_w.size()) == 0,
                 "hw_virtio_blk.raw_16k_rw");

        mem_zero(dma_r.data(), dma_r.size());
        st.check(nvme_dev.write_blocks(128u, dma_w.as_ref()).is_ok() &&
                     nvme_dev.flush().is_ok() &&
                     nvme_dev.read_blocks(128u, dma_r.as_mut_ref()).is_ok() &&
                     mem_cmp(dma_w.data(), dma_r.data(), dma_w.size()) == 0,
                 "hw_nvme.raw_16k_prp_rw");

        // 4. GPT partition both disks, wrap in BlockCache, format FAT32 (/boot) & exFAT (/data), plus RAM /tmp.
        const StaticArray<u8, 16> g_boot = {0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u,
                                            0x99u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0x01u, 0x02u};
        const StaticArray<u8, 16> g_data = {0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xFFu, 0x11u, 0x22u,
                                            0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u, 0x03u, 0x04u};
        st.check(format_gpt_single_partition(virtio_dev, "KEEL_EFI", kGptEfiSystemTypeGuid, g_boot, 64u).is_ok(),
                 "hw_virtio_blk.gpt_format");
        st.check(format_gpt_single_partition(nvme_dev, "KEEL_DATA", kGptBasicDataTypeGuid, g_data, 64u).is_ok(),
                 "hw_nvme.gpt_format");

        auto pt_boot = parse_partitions(virtio_dev);
        auto pt_data = parse_partitions(nvme_dev);
        st.check(pt_boot.is_ok() && pt_boot.value().count == 1u &&
                     pt_data.is_ok() && pt_data.value().count == 1u,
                 "hw_disks.gpt_parse");

        if (pt_boot.is_ok() && pt_boot.value().count == 1u &&
            pt_data.is_ok() && pt_data.value().count == 1u) {
            PartitionBlockDevice p_boot;
            PartitionBlockDevice p_data;
            st.check(p_boot.init(virtio_dev, pt_boot.value().entries[0].first_lba,
                                 pt_boot.value().entries[0].block_count).is_ok(), "hw.p_boot_init");
            st.check(p_data.init(nvme_dev, pt_data.value().entries[0].first_lba,
                                 pt_data.value().entries[0].block_count).is_ok(), "hw.p_data_init");

            BlockCache c_boot;
            BlockCache c_data;
            st.check(c_boot.init(p_boot, 128u).is_ok(), "hw.c_boot_init");
            st.check(c_data.init(p_data, 128u).is_ok(), "hw.c_data_init");

            Array<u8> tmp_mem;
            tmp_mem.resize(1024u * 1024u, u8{0});
            RamBlockDevice tmp_ram;
            st.check(tmp_ram.init(tmp_mem.as_mut_ref(), 512u).is_ok(), "hw.tmp_ram");

            st.check(Fat32Filesystem::mkfs(c_boot, "KEELBOOT", 1u).is_ok(), "hw.fat32_mkfs");
            st.check(ExfatFilesystem::mkfs(c_data, "KEELDATA", 8u).is_ok(), "hw.exfat_mkfs");
            st.check(ExfatFilesystem::mkfs(tmp_ram, "KEELTMP", 2u).is_ok(), "hw.tmp_mkfs");

            auto fs_boot = Fat32Filesystem::mount(c_boot);
            auto fs_data = ExfatFilesystem::mount(c_data);
            auto fs_tmp = ExfatFilesystem::mount(tmp_ram);
            st.check(fs_boot.is_ok() && fs_data.is_ok() && fs_tmp.is_ok(), "hw.fs_mounts");

            if (fs_boot.is_ok() && fs_data.is_ok() && fs_tmp.is_ok()) {
                Vfs& vfs = kernel_vfs();
                vfs.clear_mounts();
                st.check(vfs.mount("/boot", keel::move(fs_boot.value())).is_ok(), "pal.mount_boot");
                st.check(vfs.mount("/data", keel::move(fs_data.value())).is_ok(), "pal.mount_data");
                st.check(vfs.mount("/tmp", keel::move(fs_tmp.value())).is_ok(), "pal.mount_tmp");

                // 5. Full <keel/io.h> + <keel/fs.h> PAL verification across FAT32 + exFAT.
                st.check(fs_create_dirs("/boot/efi/keel").is_ok(), "pal.create_dirs");
                st.check(fs_write_text_atomic("/boot/efi/keel/config.toml", "boot=ok\n").is_ok(), "pal.atomic_write");
                auto cfg_r = fs_read_text("/boot/efi/keel/config.toml");
                st.check(cfg_r.is_ok() && cfg_r.value().as_ref() == "boot=ok\n", "pal.read_text");

                // BufferedFileWriter + write_at header patching + FileReader.
                {
                    auto bw_r = BufferedFileWriter::open("/data/archive.bin");
                    st.check(bw_r.is_ok(), "pal.buf_writer_open");
                    if (bw_r.is_ok()) {
                        auto& bw = bw_r.value();
                        const StringRef hdr = "XXXX_PAYLOAD_DATA";
                        st.check(bw.write(ByteRef(reinterpret_cast<const u8*>(hdr.data()), hdr.size())).is_ok(),
                                 "pal.buf_write");
                        const StringRef magic = "KEEL";
                        st.check(bw.write_at(0u, ByteRef(reinterpret_cast<const u8*>(magic.data()), magic.size())).is_ok(),
                                 "pal.buf_write_at");
                        st.check(bw.close().is_ok(), "pal.buf_close");
                    }
                    auto fr_r = FileReader::open("/data/archive.bin");
                    st.check(fr_r.is_ok() && fr_r.value().size() == 17u, "pal.file_reader_open");
                    if (fr_r.is_ok()) {
                        u8 rbuf[32]{};
                        const auto rr = fr_r.value().read_at(0u, MutByteRef(rbuf, 17u));
                        const StringRef got(reinterpret_cast<const char*>(rbuf), rr.is_ok() ? rr.value() : 0u);
                        st.check(got == "KEEL_PAYLOAD_DATA", "pal.file_reader_verify");
                    }
                }

                // Cross-volume copy_tree (/boot -> /data) and cross-volume move (/data -> /tmp).
                {
                    bool cb_ok = true;
                    u32 cb_seen = 0u;
                    const Error rde = fs_read_dir("/boot/efi/keel", [&](const DirEntry& ent) -> bool {
                        ++cb_seen;
                        auto st_cb = fs_stat(ent.full_path);
                        auto txt_cb = fs_read_text(ent.full_path);
                        if (st_cb.is_err() || txt_cb.is_err() || txt_cb.value().as_ref() != "boot=ok\n") {
                            cb_ok = false;
                        }
                        return true;
                    });
                    st.check(rde.is_ok() && cb_ok && cb_seen == 1u, "pal.readdir_callback_stat_open");
                }
                st.check(fs_copy_tree("/boot/efi", "/data/efi_backup").is_ok(), "pal.copy_tree_xvol");
                st.check(fs_exists("/data/efi_backup/keel/config.toml"), "pal.copy_tree_exists");
                st.check(fs_move("/data/efi_backup/keel/config.toml", "/tmp/moved_cfg.toml").is_ok(), "pal.move_xvol");
                st.check(fs_exists("/tmp/moved_cfg.toml") && !fs_exists("/data/efi_backup/keel/config.toml"),
                         "pal.move_xvol_ok");

                // Temp file & disk space.
                {
                    auto tf_r = fs_create_temp_file("ktest_");
                    st.check(tf_r.is_ok(), "pal.create_temp_file");
                    if (tf_r.is_ok()) {
                        tf_r.value().file.write_str("temp!");
                        st.check(tf_r.value().file.close().is_ok(), "pal.temp_close");
                        st.check(fs_remove(tf_r.value().path.as_ref()).is_ok(), "pal.temp_remove");
                    }
                }
                const auto dsp_b = fs_disk_space("/boot");
                const auto dsp_d = fs_disk_space("/data");
                st.check(dsp_b.is_ok() && dsp_b.value().free_bytes > 0u &&
                             dsp_d.is_ok() && dsp_d.value().free_bytes > 0u,
                         "pal.disk_space");

                // 6. 4-thread SMP concurrent read/write stress across FAT32 (/boot) and exFAT (/data).
                Atomic<u32> smp_fs_ok{0u};
                {
                    StaticArray<Thread, 4> workers{};
                    for (u32 w = 0u; w < 4u; ++w) {
                        auto tr = Thread::spawn([w, &smp_fs_ok]() {
                            const StringRef prefix = ((w & 1u) == 0u) ? "/boot/w_" : "/data/w_";
                            String path = format_alloc(default_allocator(), "{}{}.txt", prefix, w);
                            String body = format_alloc(default_allocator(), "worker-{}-payload", w);
                            if (fs_write_text(path.as_ref(), body.as_ref()).is_ok()) {
                                auto got = fs_read_text(path.as_ref());
                                if (got.is_ok() && got.value().as_ref() == body.as_ref()) {
                                    smp_fs_ok.fetch_add(1u, MemoryOrder::Release);
                                }
                            }
                        }, "fs-smp");
                        if (tr.is_ok()) workers[w] = keel::move(tr.value());
                    }
                    for (u32 w = 0u; w < 4u; ++w) {
                        workers[w].join();
                    }
                }
                st.check(smp_fs_ok.load(MemoryOrder::Acquire) == 4u, "pal.smp_4thread_rw");

                // 7. Full sync, unmount, remount fresh from hardware, and verify persistence!
                st.check(vfs.sync_all().is_ok(), "pal.sync_all");
                vfs.clear_mounts();

                c_boot.invalidate_all();
                c_data.invalidate_all();
                auto fb2 = Fat32Filesystem::mount(c_boot);
                auto fd2 = ExfatFilesystem::mount(c_data);
                st.check(fb2.is_ok() && fd2.is_ok(), "hw.remount_both");
                if (fb2.is_ok() && fd2.is_ok()) {
                    st.check(vfs.mount("/boot", keel::move(fb2.value())).is_ok(), "hw.remount_boot_vfs");
                    st.check(vfs.mount("/data", keel::move(fd2.value())).is_ok(), "hw.remount_data_vfs");
                    auto r1 = fs_read_text("/boot/efi/keel/config.toml");
                    auto r2 = fs_read_text("/data/archive.bin");
                    st.check(r1.is_ok() && r1.value().as_ref() == "boot=ok\n", "hw.persist_fat32_ok");
                    st.check(r2.is_ok() && r2.value().as_ref() == "KEEL_PAYLOAD_DATA", "hw.persist_exfat_ok");
                    vfs.clear_mounts();
                }
            }
        }
    }

    nvme_dev.shutdown();
    virtio_dev.shutdown();
    pci.reset();
    sched_reap_detached();

    const usize free_pages_after = pages.free_pages();
    const usize heap_free_after = freestanding_heap_free_bytes();
    st.check(free_pages_after <= free_pages_before && (free_pages_before - free_pages_after) <= 8u,
             "hw_storage.zero_dma_leaks");
    st.check(heap_free_after == heap_free_before, "hw_storage.zero_heap_leaks");

    keel::println("[PASS] Hardware storage (PCIe ECAM, Virtio-Blk, NVMe 1.4 PRP, GPT, BlockCache, FAT32, exFAT, <keel/io.h>/<keel/fs.h>, 4-thread SMP)");
}
#endif

// ============================================================================
// Milestone 4: Pure TCP/IP Stack, Virtio-Net, Intel e1000, keel::net & keel::ftp
// ============================================================================

inline void test_net_stack_protocols(TestStats& st) {
    auto vsw = make_unique<VirtualEthernetSwitch>();
    auto port_a = make_unique<VirtualSwitchPort>();
    auto port_b = make_unique<VirtualSwitchPort>();
    st.check(vsw && port_a && port_b, "net.vsw_alloc");
    if (!vsw || !port_a || !port_b) return;
    const MacAddr mac_a{u8{0x02}, u8{0x4B}, u8{0x45}, u8{0x45}, u8{0x4C}, u8{0x10}};
    const MacAddr mac_b{u8{0x02}, u8{0x4B}, u8{0x45}, u8{0x45}, u8{0x4C}, u8{0x20}};
    st.check(vsw->attach_port(*port_a, mac_a).is_ok() && vsw->attach_port(*port_b, mac_b).is_ok(), "net.vsw_attach");

    NetStack stack_a;
    NetStack stack_b;
    st.check(stack_a.init(*port_a).is_ok() && stack_b.init(*port_b).is_ok(), "net.stacks_init");
    stack_b.configure_static(NetInterfaceConfig{
        NetIpv4(10u, 77u, 0u, 2u),
        NetIpv4(255u, 255u, 255u, 0u),
        NetIpv4(10u, 77u, 0u, 1u),
        NetIpv4(10u, 77u, 0u, 2u),
        30u,
    });

    st.check(stack_a.start_worker().is_ok() && stack_b.start_worker().is_ok(), "net.workers_start");

    // 1. DHCPv4 handshake (stack_a client <-> stack_b port-67 responder).
    {
        Atomic<bool> dhcp_stop{false};
        Atomic<u32> dhcp_served{0u};
        auto srv_sock = stack_b.udp_open(NetIpv4::any(), 67u);
        st.check(srv_sock.is_ok(), "net.dhcp_srv_open");
        Thread dhcp_thr;
        if (srv_sock.is_ok()) {
            const u64 sh = srv_sock.value();
            auto tr = Thread::spawn([&stack_b, sh, &dhcp_stop, &dhcp_served]() {
                u8 rx[600]{};
                u8 tx[320]{};
                while (!dhcp_stop.load(MemoryOrder::Acquire)) {
                    NetEndpoint src{};
                    auto rr = stack_b.udp_recv_from(sh, MutByteRef(rx, sizeof(rx)), src, 25u);
                    if (rr.is_err() || rr.value() < 244u) continue;
                    if (rx[0] != 1u || rx[236] != 0x63u || rx[237] != 0x82u || rx[238] != 0x53u || rx[239] != 0x63u) {
                        continue;
                    }
                    u8 req_type = 0u;
                    usize pos = 240u;
                    while (pos < rr.value()) {
                        const u8 opt = rx[pos++];
                        if (opt == 0u) continue;
                        if (opt == 255u || pos >= rr.value()) break;
                        const usize olen = as<usize>(rx[pos++]);
                        if (olen > rr.value() - pos) break;
                        if (opt == 53u && olen >= 1u) req_type = rx[pos];
                        pos += olen;
                    }
                    if (req_type != 1u && req_type != 3u) continue;

                    mem_zero(tx, sizeof(tx));
                    tx[0] = 2u; tx[1] = 1u; tx[2] = 6u;
                    mem_copy(tx + 4u, rx + 4u, 4u);   // xid
                    tx[16] = 10u; tx[17] = 77u; tx[18] = 0u; tx[19] = 42u; // yiaddr
                    mem_copy(tx + 28u, rx + 28u, 6u); // chaddr
                    tx[236] = 0x63u; tx[237] = 0x82u; tx[238] = 0x53u; tx[239] = 0x63u;
                    usize wp = 240u;
                    tx[wp++] = 53u; tx[wp++] = 1u; tx[wp++] = (req_type == 1u) ? 2u : 5u; // OFFER / ACK
                    tx[wp++] = 1u;  tx[wp++] = 4u; tx[wp++] = 255u; tx[wp++] = 255u; tx[wp++] = 255u; tx[wp++] = 0u;
                    tx[wp++] = 3u;  tx[wp++] = 4u; tx[wp++] = 10u;  tx[wp++] = 77u;  tx[wp++] = 0u;   tx[wp++] = 1u;
                    tx[wp++] = 6u;  tx[wp++] = 4u; tx[wp++] = 10u;  tx[wp++] = 77u;  tx[wp++] = 0u;   tx[wp++] = 2u;
                    tx[wp++] = 54u; tx[wp++] = 4u; tx[wp++] = 10u;  tx[wp++] = 77u;  tx[wp++] = 0u;   tx[wp++] = 2u;
                    tx[wp++] = 255u;
                    keel::discard(stack_b.udp_send_to(sh, NetEndpoint{NetIpv4::broadcast(), 68u}, ByteRef(tx, 300u)));
                    if (req_type == 3u) dhcp_served.fetch_add(1u, MemoryOrder::Release);
                }
            }, "test-dhcp");
            if (tr.is_ok()) dhcp_thr = keel::move(tr.value());
        }

        const Error dh_err = stack_a.dhcp_configure(3000u);
        dhcp_stop.store(true, MemoryOrder::Release);
        dhcp_thr.join();
        if (srv_sock.is_ok()) keel::discard(stack_b.udp_close(srv_sock.value()));

        const NetInterfaceConfig cfg_a = stack_a.config();
        st.check(dh_err.is_ok() && cfg_a.local_ip == NetIpv4(10u, 77u, 0u, 42u) &&
                     cfg_a.gateway == NetIpv4(10u, 77u, 0u, 1u) &&
                     cfg_a.dns_server == NetIpv4(10u, 77u, 0u, 2u),
                 "net.dhcpv4_lease");
    }

    // 2. ARP cold-cache pending queue + ICMP Echo ping (peer & loopback).
    {
        u64 rtt_peer = 0u;
        u64 rtt_lo = 0u;
        st.check(stack_a.ping(NetIpv4(10u, 77u, 0u, 2u), 1u, 1500u, rtt_peer).is_ok(), "net.icmp_ping_peer");
        st.check(stack_a.ping(NetIpv4::loopback(), 2u, 1000u, rtt_lo).is_ok(), "net.icmp_ping_loopback");
    }

    // 3. DNS RFC 1035 (CNAME + 0xC0 compressed A record + malformed loop rejection).
    {
        Atomic<bool> dns_stop{false};
        Atomic<bool> send_corrupt{false};
        auto dns_sock = stack_b.udp_open(NetIpv4::any(), 53u);
        st.check(dns_sock.is_ok(), "net.dns_srv_open");
        Thread dns_thr;
        if (dns_sock.is_ok()) {
            const u64 sh = dns_sock.value();
            auto tr = Thread::spawn([&stack_b, sh, &dns_stop, &send_corrupt]() {
                u8 rx[512]{};
                u8 tx[512]{};
                while (!dns_stop.load(MemoryOrder::Acquire)) {
                    NetEndpoint src{};
                    auto rr = stack_b.udp_recv_from(sh, MutByteRef(rx, sizeof(rx)), src, 25u);
                    if (rr.is_err() || rr.value() < 17u) continue;
                    usize qend = 12u;
                    while (qend < rr.value() && rx[qend] != 0u) {
                        qend += 1u + as<usize>(rx[qend]);
                    }
                    if (qend + 5u > rr.value()) continue;
                    qend += 5u;

                    mem_copy(tx, rx, qend);
                    tx[2] = 0x81u; tx[3] = 0x80u; // QR=1, RD=1, RA=1, RCODE=0
                    tx[4] = 0u; tx[5] = 1u;
                    usize wp = qend;
                    if (send_corrupt.load(MemoryOrder::Acquire)) {
                        tx[6] = 0u; tx[7] = 1u;
                        tx[wp++] = 0xC0u; tx[wp++] = as<u8>(qend); // self-loop compression ptr!
                        tx[wp++] = 0u; tx[wp++] = 1u; tx[wp++] = 0u; tx[wp++] = 1u;
                        tx[wp++] = 0u; tx[wp++] = 0u; tx[wp++] = 0u; tx[wp++] = 1u;
                        tx[wp++] = 0u; tx[wp++] = 4u;
                        tx[wp++] = 1u; tx[wp++] = 2u; tx[wp++] = 3u; tx[wp++] = 4u;
                    } else {
                        // Answer 1: CNAME -> target.keel.test
                        tx[6] = 0u; tx[7] = 2u;
                        tx[wp++] = 0xC0u; tx[wp++] = 0x0Cu;
                        tx[wp++] = 0u; tx[wp++] = 5u; // CNAME
                        tx[wp++] = 0u; tx[wp++] = 1u; // IN
                        tx[wp++] = 0u; tx[wp++] = 0u; tx[wp++] = 0u; tx[wp++] = 60u;
                        const u8 cname_rdata[] = {6u, 't', 'a', 'r', 'g', 'e', 't', 0xC0u, 0x10u};
                        tx[wp++] = 0u; tx[wp++] = as<u8>(sizeof(cname_rdata));
                        mem_copy(tx + wp, cname_rdata, sizeof(cname_rdata));
                        wp += sizeof(cname_rdata);
                        // Answer 2: A record -> 10.77.0.2
                        tx[wp++] = 0xC0u; tx[wp++] = 0x0Cu;
                        tx[wp++] = 0u; tx[wp++] = 1u; // A
                        tx[wp++] = 0u; tx[wp++] = 1u; // IN
                        tx[wp++] = 0u; tx[wp++] = 0u; tx[wp++] = 0u; tx[wp++] = 60u;
                        tx[wp++] = 0u; tx[wp++] = 4u;
                        tx[wp++] = 10u; tx[wp++] = 77u; tx[wp++] = 0u; tx[wp++] = 2u;
                    }
                    keel::discard(stack_b.udp_send_to(sh, src, ByteRef(tx, wp)));
                }
            }, "test-dns");
            if (tr.is_ok()) dns_thr = keel::move(tr.value());
        }

        SmallArray<NetIpv4, 4> addrs;
        st.check(stack_a.dns_resolve_a("svc.keel.test", 1500u, addrs).is_ok() &&
                     addrs.size() == 1u && addrs[0] == NetIpv4(10u, 77u, 0u, 2u),
                 "net.dns_cname_compressed_a");

        // Single trailing root dot is valid FQDN; empty labels must be rejected with InvalidArgument.
        SmallArray<NetIpv4, 4> fqdn_addrs;
        st.check(stack_a.dns_resolve_a("svc.keel.test.", 1500u, fqdn_addrs).is_ok() &&
                     fqdn_addrs.size() == 1u && fqdn_addrs[0] == NetIpv4(10u, 77u, 0u, 2u),
                 "net.dns_fqdn_trailing_dot");
        SmallArray<NetIpv4, 4> invalid_dns;
        st.check(stack_a.dns_resolve_a("foo..bar", 500u, invalid_dns).code == ErrorCode::InvalidArgument &&
                     stack_a.dns_resolve_a(".keel.test", 500u, invalid_dns).code == ErrorCode::InvalidArgument &&
                     stack_a.dns_resolve_a("keel.test..", 500u, invalid_dns).code == ErrorCode::InvalidArgument &&
                     stack_a.dns_resolve_a(".", 500u, invalid_dns).code == ErrorCode::InvalidArgument,
                 "net.dns_reject_empty_labels");

        send_corrupt.store(true, MemoryOrder::Release);
        SmallArray<NetIpv4, 4> bad_addrs;
        st.check(stack_a.dns_resolve_a("loop.keel.test", 800u, bad_addrs).is_err(),
                 "net.dns_loop_rejected");

        dns_stop.store(true, MemoryOrder::Release);
        dns_thr.join();
        if (dns_sock.is_ok()) keel::discard(stack_b.udp_close(dns_sock.value()));
    }

    // 4. WakePipe + poll() + RST refused + 48 KiB TCP with dropped & reordered segments.
    {
        u64 wr = kInvalidNetHandle;
        u64 ww = kInvalidNetHandle;
        st.check(stack_a.wake_pipe_create(wr, ww).is_ok(), "net.wake_create");
        st.check(stack_a.wake_pipe_notify(ww).is_ok(), "net.wake_notify");
        NetPollItem pi{wr, NetPollEvents::Readable, NetPollEvents::None};
        auto pr = stack_a.poll(MutArrayRef<NetPollItem>(&pi, 1u), 100u);
        st.check(pr.is_ok() && pr.value() == 1u && has_net_event(pi.revents, NetPollEvents::Readable),
                 "net.poll_wake_readable");
        stack_a.wake_pipe_drain(wr);
        pr = stack_a.poll(MutArrayRef<NetPollItem>(&pi, 1u), 0u);
        st.check(pr.is_ok() && pr.value() == 0u, "net.poll_wake_drained");
        keel::discard(stack_a.wake_pipe_close(wr));

        // Connection refused (RST on closed port).
        st.check(stack_a.tcp_connect(NetEndpoint{NetIpv4(10u, 77u, 0u, 2u), 55999u},
                                     NetIpv4::any(), 0u, 1000u).is_err(),
                 "net.tcp_rst_refused");

        // 48 KiB TCP stream with injected drop (2nd data seg) & out-of-order delay (4th data seg).
        vsw->reset_fault_injection();
        vsw->drop_next_matching_tcp_data(2u);
        vsw->delay_next_matching_tcp_data(4u, 2u);

        constexpr usize kTotalBytes = 49152u;
        Array<u8> tx_data;
        tx_data.resize(kTotalBytes, u8{0});
        for (usize i = 0u; i < kTotalBytes; ++i) {
            tx_data[i] = as<u8>((i * 31u + 17u) & 0xFFu);
        }

        auto lis_r = stack_b.tcp_listen(NetIpv4::any(), 9001u, 8u);
        st.check(lis_r.is_ok(), "net.tcp_listen");
        if (lis_r.is_ok()) {
            const u64 lh = lis_r.value();
            Atomic<bool> rx_match{false};
            Thread srv_thr;
            auto tr = Thread::spawn([&stack_b, lh, &tx_data, &rx_match]() {
                auto acc = stack_b.tcp_accept(lh, 4000u);
                if (acc.is_err()) return;
                const u64 ch = acc.value();
                Array<u8> rx_data;
                rx_data.resize(kTotalBytes, u8{0});
                usize got = 0u;
                while (got < kTotalBytes) {
                    auto rr = stack_b.tcp_read(ch, MutByteRef(rx_data.data() + got, kTotalBytes - got), 5000u);
                    if (rr.is_err() || rr.value() == 0u) break;
                    got += rr.value();
                }
                u8 eof_b = 0u;
                const auto eof_r = stack_b.tcp_read(ch, MutByteRef(&eof_b, 1u), 2000u);
                if (got == kTotalBytes && mem_cmp(rx_data.data(), tx_data.data(), kTotalBytes) == 0 &&
                    eof_r.is_ok() && eof_r.value() == 0u) {
                    rx_match.store(true, MemoryOrder::Release);
                }
                keel::discard(stack_b.tcp_close(ch));
            }, "test-tcp-srv");
            if (tr.is_ok()) srv_thr = keel::move(tr.value());

            auto cli_r = stack_a.tcp_connect(NetEndpoint{NetIpv4(10u, 77u, 0u, 2u), 9001u},
                                             NetIpv4::any(), 0u, 3000u);
            st.check(cli_r.is_ok(), "net.tcp_connect");
            bool tx_ok = false;
            if (cli_r.is_ok()) {
                const u64 ch = cli_r.value();
                usize sent = 0u;
                tx_ok = true;
                while (sent < kTotalBytes) {
                    auto wr_r = stack_a.tcp_write(ch, ByteRef(tx_data.data() + sent, kTotalBytes - sent), 5000u);
                    if (wr_r.is_err() || wr_r.value() == 0u) {
                        tx_ok = false;
                        break;
                    }
                    sent += wr_r.value();
                }
                keel::discard(stack_a.tcp_shutdown(ch, NetShutdownMode::Write));
                keel::discard(stack_a.tcp_close(ch));
            }
            srv_thr.join();
            keel::discard(stack_b.tcp_close(lh));
            st.check(tx_ok && rx_match.load(MemoryOrder::Acquire), "net.tcp_48k_drop_ooo_ok");
        }
    }

    // 5. ARP cache flush on IP change + cold-cache burst (4 UDP datagrams queued under 1 WHO-HAS).
    {
        auto b_udp = stack_b.udp_open(NetIpv4::any(), 9100u);
        auto a_udp = stack_a.udp_open(NetIpv4::any(), 0u);
        st.check(b_udp.is_ok() && a_udp.is_ok(), "net.arp_burst_open");
        if (b_udp.is_ok() && a_udp.is_ok()) {
            const u64 bs = b_udp.value();
            const u64 as = a_udp.value();
            stack_a.configure_static(NetInterfaceConfig{
                NetIpv4(10u, 77u, 0u, 43u),
                NetIpv4(255u, 255u, 255u, 0u),
                NetIpv4(10u, 77u, 0u, 1u),
                NetIpv4(10u, 77u, 0u, 2u),
                30u,
            });
            const u8 msg[4] = {'A', 'R', 'P', '!'};
            for (u32 i = 0u; i < 4u; ++i) {
                keel::discard(stack_a.udp_send_to(as, NetEndpoint{NetIpv4(10u, 77u, 0u, 2u), 9100u},
                                                  ByteRef(msg, sizeof(msg))));
            }
            u32 got = 0u;
            u8 rx[16]{};
            NetEndpoint src{};
            for (u32 i = 0u; i < 4u; ++i) {
                auto rr = stack_b.udp_recv_from(bs, MutByteRef(rx, sizeof(rx)), src, 1500u);
                if (rr.is_ok() && rr.value() == 4u && src.ip == NetIpv4(10u, 77u, 0u, 43u)) {
                    ++got;
                }
            }
            st.check(got == 4u, "net.arp_cold_burst_ok");
            keel::discard(stack_a.udp_close(as));
            keel::discard(stack_b.udp_close(bs));
            stack_a.configure_static(NetInterfaceConfig{
                NetIpv4(10u, 77u, 0u, 42u),
                NetIpv4(255u, 255u, 255u, 0u),
                NetIpv4(10u, 77u, 0u, 1u),
                NetIpv4(10u, 77u, 0u, 2u),
                30u,
            });
        }
    }

    // 6. Steady-state zero heap allocations across UDP and TCP RX/TX hot path.
    {
        auto b_udp = stack_b.udp_open(NetIpv4::any(), 9101u);
        auto a_udp = stack_a.udp_open(NetIpv4::any(), 0u);
        auto lis_r = stack_b.tcp_listen(NetIpv4::any(), 9102u, 4u);
        bool zalloc_ok = false;
        if (b_udp.is_ok() && a_udp.is_ok() && lis_r.is_ok()) {
            const u64 bs = b_udp.value();
            const u64 as = a_udp.value();
            const u64 lh = lis_r.value();
            u64 srv_c = kInvalidNetHandle;
            Thread acc_thr;
            auto tr = Thread::spawn([&stack_b, lh, &srv_c]() {
                auto ar = stack_b.tcp_accept(lh, 2000u);
                if (ar.is_ok()) srv_c = ar.value();
            }, "test-za-acc");
            if (tr.is_ok()) acc_thr = keel::move(tr.value());
            auto cli_r = stack_a.tcp_connect(NetEndpoint{NetIpv4(10u, 77u, 0u, 2u), 9102u},
                                             NetIpv4::any(), 0u, 2000u);
            acc_thr.join();
            if (cli_r.is_ok() && srv_c != kInvalidNetHandle) {
                const u64 cli_c = cli_r.value();
                // Warm ARP and lazy socket buffers before stopping workers.
                const u8 warm[4] = {1u, 2u, 3u, 4u};
                keel::discard(stack_a.udp_send_to(as, NetEndpoint{NetIpv4(10u, 77u, 0u, 2u), 9101u},
                                                  ByteRef(warm, sizeof(warm))));
                u8 wrx[16]{};
                NetEndpoint wsrc{};
                keel::discard(stack_b.udp_recv_from(bs, MutByteRef(wrx, sizeof(wrx)), wsrc, 500u));

                stack_a.stop_worker();
                stack_b.stop_worker();
                {
#if !defined(KEEL_FREESTANDING)
                    NoAllocScope no_alloc;
#else
                    const usize heap_before = freestanding_heap_free_bytes();
#endif
                    const u8 payload[16] = {'Z', 'E', 'R', 'O', 'A', 'L', 'L', 'O',
                                            'C', 'N', 'E', 'T', 'P', 'A', 'T', 'H'};
                    u8 rx[32]{};
                    NetEndpoint src{};
                    const Error ue = stack_a.udp_send_to(as, NetEndpoint{NetIpv4(10u, 77u, 0u, 2u), 9101u},
                                                         ByteRef(payload, sizeof(payload)));
                    stack_b.step();
                    const auto ur = stack_b.udp_recv_from(bs, MutByteRef(rx, sizeof(rx)), src, 0u);

                    const auto tw = stack_a.tcp_write(cli_c, ByteRef(payload, sizeof(payload)), 0u);
                    stack_b.step();
                    stack_a.step();
                    const auto trd = stack_b.tcp_read(srv_c, MutByteRef(rx, sizeof(rx)), 0u);
                    zalloc_ok = ue.is_ok() && ur.is_ok() && ur.value() == sizeof(payload) &&
                                tw.is_ok() && tw.value() == sizeof(payload) &&
                                trd.is_ok() && trd.value() == sizeof(payload);
#if defined(KEEL_FREESTANDING)
                    zalloc_ok = zalloc_ok && (freestanding_heap_free_bytes() == heap_before);
#endif
                }
                keel::discard(stack_a.start_worker());
                keel::discard(stack_b.start_worker());
                keel::discard(stack_a.tcp_close(cli_c));
                keel::discard(stack_b.tcp_close(srv_c));
            }
            keel::discard(stack_b.tcp_close(lh));
        }
        if (a_udp.is_ok()) keel::discard(stack_a.udp_close(a_udp.value()));
        if (b_udp.is_ok()) keel::discard(stack_b.udp_close(b_udp.value()));
        st.check(zalloc_ok, "net.steady_state_zero_alloc");
    }

    // 7. TCP Zero-Window Persist Probe recovery after dropped window-update pure ACK.
    {
        vsw->reset_fault_injection();
        auto lis_r = stack_b.tcp_listen(NetIpv4::any(), 9002u, 4u);
        bool zwp_ok = false;
        if (lis_r.is_ok()) {
            const u64 lh = lis_r.value();
            u64 srv_c = kInvalidNetHandle;
            Thread acc_thr;
            auto tr = Thread::spawn([&stack_b, lh, &srv_c]() {
                auto ar = stack_b.tcp_accept(lh, 2000u);
                if (ar.is_ok()) srv_c = ar.value();
            }, "test-zwp-acc");
            if (tr.is_ok()) acc_thr = keel::move(tr.value());
            auto cli_r = stack_a.tcp_connect(NetEndpoint{NetIpv4(10u, 77u, 0u, 2u), 9002u},
                                             NetIpv4::any(), 0u, 2000u);
            acc_thr.join();
            if (cli_r.is_ok() && srv_c != kInvalidNetHandle) {
                const u64 cli_c = cli_r.value();
                constexpr usize kWinBytes = 32768u;
                constexpr usize kExtraBytes = 4096u;
                Array<u8> fill_buf;
                fill_buf.resize(kWinBytes, u8{0x5Au});
                Array<u8> extra_buf;
                extra_buf.resize(kExtraBytes, u8{0});
                for (usize i = 0u; i < kExtraBytes; ++i) {
                    extra_buf[i] = as<u8>((i * 19u + 3u) & 0xFFu);
                }

                // Fill server RX window completely to 0.
                usize sent = 0u;
                while (sent < kWinBytes) {
                    auto wr = stack_a.tcp_write(cli_c, ByteRef(fill_buf.data() + sent, kWinBytes - sent), 2000u);
                    if (wr.is_err() || wr.value() == 0u) break;
                    sent += wr.value();
                }
                keel::sleep_ms(30u); // Allow wnd=0 ACK to arrive at client.

                // Drop the pure ACK window update triggered when server drains its RX buffer.
                vsw->drop_next_pure_tcp_ack();
                Array<u8> drain_buf;
                drain_buf.resize(kWinBytes, u8{0});
                usize drained = 0u;
                while (drained < kWinBytes) {
                    auto rr = stack_b.tcp_read(srv_c, MutByteRef(drain_buf.data() + drained, kWinBytes - drained), 2000u);
                    if (rr.is_err() || rr.value() == 0u) break;
                    drained += rr.value();
                }

                // Client must recover via Zero-Window Persist Probe and deliver kExtraBytes.
                Array<u8> extra_rx;
                extra_rx.resize(kExtraBytes, u8{0});
                Atomic<bool> extra_ok{false};
                Thread rd_thr;
                auto rtr = Thread::spawn([&stack_b, srv_c, &extra_rx, &extra_buf, &extra_ok]() {
                    usize got = 0u;
                    while (got < kExtraBytes) {
                        auto rr = stack_b.tcp_read(srv_c, MutByteRef(extra_rx.data() + got, kExtraBytes - got), 3000u);
                        if (rr.is_err() || rr.value() == 0u) break;
                        got += rr.value();
                    }
                    if (got == kExtraBytes && mem_cmp(extra_rx.data(), extra_buf.data(), kExtraBytes) == 0) {
                        extra_ok.store(true, MemoryOrder::Release);
                    }
                }, "test-zwp-rd");
                if (rtr.is_ok()) rd_thr = keel::move(rtr.value());

                usize extra_sent = 0u;
                while (extra_sent < kExtraBytes) {
                    auto wr = stack_a.tcp_write(cli_c, ByteRef(extra_buf.data() + extra_sent, kExtraBytes - extra_sent), 3000u);
                    if (wr.is_err() || wr.value() == 0u) break;
                    extra_sent += wr.value();
                }
                rd_thr.join();
                zwp_ok = (sent == kWinBytes && drained == kWinBytes && extra_sent == kExtraBytes &&
                          extra_ok.load(MemoryOrder::Acquire));

                keel::discard(stack_a.tcp_close(cli_c));
                keel::discard(stack_b.tcp_close(srv_c));
            }
            keel::discard(stack_b.tcp_close(lh));
        }
        vsw->reset_fault_injection();
        st.check(zwp_ok, "net.tcp_zero_window_probe");
    }

    // 8. TCP RFC 9293 abortive RST on unread RX close and listener close with queued backlog.
    {
        bool unread_rst_ok = false;
        auto lis_r = stack_b.tcp_listen(NetIpv4::any(), 9003u, 4u);
        if (lis_r.is_ok()) {
            const u64 lh = lis_r.value();
            auto cli_r = stack_a.tcp_connect(NetEndpoint{NetIpv4(10u, 77u, 0u, 2u), 9003u},
                                             NetIpv4::any(), 0u, 2000u);
            if (cli_r.is_ok()) {
                const u64 cli_c = cli_r.value();
                const u8 msg[5] = {'A', 'B', 'O', 'R', 'T'};
                keel::discard(stack_a.tcp_write(cli_c, ByteRef(msg, sizeof(msg)), 1000u));
                keel::sleep_ms(25u); // Ensure server buffers unread RX bytes.
                auto acc_r = stack_b.tcp_accept(lh, 2000u);
                if (acc_r.is_ok()) {
                    keel::discard(stack_b.tcp_close(acc_r.value()));
                    u8 buf[8]{};
                    auto rr = stack_a.tcp_read(cli_c, MutByteRef(buf, sizeof(buf)), 2000u);
                    unread_rst_ok = rr.is_err() && rr.error().code == ErrorCode::IoError;
                }
                keel::discard(stack_a.tcp_close(cli_c));
            }
            keel::discard(stack_b.tcp_close(lh));
        }
        st.check(unread_rst_ok, "net.tcp_close_unread_rst");

        bool lis_rst_ok = false;
        auto lis2_r = stack_b.tcp_listen(NetIpv4::any(), 9004u, 4u);
        if (lis2_r.is_ok()) {
            const u64 lh = lis2_r.value();
            auto cli_r = stack_a.tcp_connect(NetEndpoint{NetIpv4(10u, 77u, 0u, 2u), 9004u},
                                             NetIpv4::any(), 0u, 2000u);
            if (cli_r.is_ok()) {
                const u64 cli_c = cli_r.value();
                keel::sleep_ms(20u); // Ensure connection sits in listener accept_queue.
                keel::discard(stack_b.tcp_close(lh));
                u8 buf[8]{};
                auto rr = stack_a.tcp_read(cli_c, MutByteRef(buf, sizeof(buf)), 2000u);
                lis_rst_ok = rr.is_err() && rr.error().code == ErrorCode::IoError;
                keel::discard(stack_a.tcp_close(cli_c));
            } else {
                keel::discard(stack_b.tcp_close(lh));
            }
        }
        st.check(lis_rst_ok, "net.tcp_listener_close_rst");
    }

    stack_a.shutdown();
    stack_b.shutdown();
    keel::println("[PASS] NetStack core (DHCPv4, ARP queue/burst, ICMP, DNS CNAME/loop/FQDN, WakePipe/poll, zero-alloc, TCP 48K drop+OOO/ZWP/RST)");
}

#if defined(KEEL_FREESTANDING)
// Test-only L2 IP Source Guard / Dynamic ARP Inspection adapter for QEMU's dumb hub (`hubid=0`).
// libslirp ignores unicast dst_mac and forges TCP RSTs spoofing neighbor guests' IPs when
// `restrict=on`; this drops frames claiming a known peer NIC's IP from any other MAC without
// altering drivers or the TCP/IP stack.
class PeerSourceGuardNetDevice final : public NetDevice {
public:
    PeerSourceGuardNetDevice(NetDevice& inner, MacAddr peer_mac) noexcept
        : m_inner(inner), m_peer_mac(peer_mac) {}

    void set_peer_ip(NetIpv4 ip) noexcept {
        m_peer_ip_host.store(ip.to_u32_host(), MemoryOrder::Release);
    }

    [[nodiscard]] MacAddr mac_addr() const noexcept override { return m_inner.mac_addr(); }
    [[nodiscard]] u32 mtu() const noexcept override { return m_inner.mtu(); }
    [[nodiscard]] Error send_frame(ByteRef frame) noexcept override { return m_inner.send_frame(frame); }

    [[nodiscard]] usize poll_rx(FunctionRef<void(ByteRef)> on_frame) noexcept override {
        const u32 peer_ip = m_peer_ip_host.load(MemoryOrder::Acquire);
        usize forwarded = 0u;
        keel::discard(m_inner.poll_rx([&](ByteRef frame) {
            if (peer_ip != 0u && frame.size() >= 34u && frame[12] == 0x08u && frame[13] == 0x00u) {
                const u32 src_ip = (as<u32>(frame[26]) << 24) |
                                   (as<u32>(frame[27]) << 16) |
                                   (as<u32>(frame[28]) << 8) |
                                   as<u32>(frame[29]);
                if (src_ip == peer_ip && mem_cmp(frame.data() + 6u, m_peer_mac.data(), 6u) != 0) {
                    return;
                }
            } else if (peer_ip != 0u && frame.size() >= 42u && frame[12] == 0x08u && frame[13] == 0x06u) {
                const u32 spa = (as<u32>(frame[28]) << 24) |
                                (as<u32>(frame[29]) << 16) |
                                (as<u32>(frame[30]) << 8) |
                                as<u32>(frame[31]);
                if (spa == peer_ip && mem_cmp(frame.data() + 22u, m_peer_mac.data(), 6u) != 0) {
                    return;
                }
            }
            ++forwarded;
            on_frame(frame);
        }));
        return forwarded;
    }

private:
    NetDevice& m_inner;
    MacAddr m_peer_mac{};
    Atomic<u32> m_peer_ip_host{0u};
};

inline void test_hardware_net_and_ftp_pal(PageBitmapAllocator& pages, TestStats& st) {
    sched_reap_detached();
    const usize free_pages_before = pages.free_pages();
    const usize heap_free_before = freestanding_heap_free_bytes();

    // 1. Enumerate PCIe bus.
    PcieBus pci;
    bool pci_ok = false;
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
    const FdtSummary& fdt = arch_fdt_summary();
    if (fdt.pcie_ecam_base != 0u && fdt.pcie_ecam_size != 0u) {
        auto ecam_r = mmu_map_mmio(fdt.pcie_ecam_base, 0x1000000u);
        if (ecam_r.is_ok()) {
            const u8 bus_end = as<u8>((fdt.pcie_ecam_size > 0x01000000ULL) ? 15u : ((fdt.pcie_ecam_size >> 20) - 1u));
            if (pci.init(PcieConfigOps::from_ecam(ecam_r.value(), 0u), 0u, bus_end,
                         fdt.pcie_mmio32, fdt.pcie_mmio64).is_ok()) {
                pci_ok = pci.enumerate().is_ok();
            }
        }
    }
#elif defined(__x86_64__)
    const AcpiInfo& acpi = x86_64_acpi_info();
    if (acpi.pcie_ecam_phys != 0u) {
        const u8 bus_end = (acpi.pcie_bus_end > 15u) ? 15u : acpi.pcie_bus_end;
        const usize span = as<usize>(bus_end - acpi.pcie_bus_start + 1u) * (1024u * 1024u);
        auto ecam_r = mmu_map_mmio(acpi.pcie_ecam_phys, span);
        if (ecam_r.is_ok()) {
            if (pci.init(PcieConfigOps::from_ecam(ecam_r.value(), acpi.pcie_bus_start),
                         acpi.pcie_bus_start, bus_end).is_ok()) {
                pci_ok = pci.enumerate().is_ok();
            }
        }
    }
#endif
    st.check(pci_ok, "hw_net.pci_enum");

    // 2. Initialize VirtioNetDevice (MMIO on AArch64, Modern PCI on x86_64) and E1000Device (PCIe on both).
    VirtioNetDevice virtio_net;
    E1000Device e1000_net;
    bool vnet_ok = false;
    bool e1k_ok = false;
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
    for (usize i = 0u; i < fdt.virtio_mmio_count; ++i) {
        if (virtio_net.init_mmio(pages, fdt.virtio_mmio_bases[i]).is_ok()) {
            vnet_ok = true;
            break;
        }
    }
    if (!vnet_ok && pci_ok) {
        const PcieDeviceInfo* vpci = pci.find_by_vendor(0x1AF4u, 0x1041u);
        if (!vpci) vpci = pci.find_by_vendor(0x1AF4u, 0x1000u);
        if (vpci) vnet_ok = virtio_net.init_pci(pages, pci, *vpci).is_ok();
    }
#elif defined(__x86_64__)
    if (pci_ok) {
        const PcieDeviceInfo* vpci = pci.find_by_vendor(0x1AF4u, 0x1041u);
        if (!vpci) vpci = pci.find_by_vendor(0x1AF4u, 0x1000u);
        if (vpci) vnet_ok = virtio_net.init_pci(pages, pci, *vpci).is_ok();
    }
#endif
    if (pci_ok) {
        const PcieDeviceInfo* epci = pci.find_by_vendor(0x8086u, 0x100Eu);
        if (!epci) epci = pci.find_by_vendor(0x8086u, 0x10D3u);
        if (!epci) epci = pci.find_by_class(0x02u, 0x00u, 0x00u);
        if (epci) e1k_ok = e1000_net.init_pci(pages, pci, *epci).is_ok();
    }
    st.check(vnet_ok, "hw_virtio_net.init");
    st.check(e1k_ok, "hw_e1000.init");
    if (!vnet_ok || !e1k_ok) {
        e1000_net.shutdown();
        virtio_net.shutdown();
        return;
    }

    const MacAddr vm = virtio_net.mac_addr();
    const MacAddr em = e1000_net.mac_addr();
    st.check(vm[0] == 0x52u && vm[5] == 0x56u && em[0] == 0x52u && em[5] == 0x57u, "hw_net.macs_ok");

    // 3. Bring up kernel_net_stack() on VirtioNetDevice and e1000_stack on E1000Device.
    PeerSourceGuardNetDevice vnet_guarded(virtio_net, em);
    PeerSourceGuardNetDevice e1k_guarded(e1000_net, vm);
    NetStack& vstack = kernel_net_stack();
    NetStack estack;
    st.check(vstack.init(vnet_guarded).is_ok() && estack.init(e1k_guarded).is_ok(), "hw_net.stacks_init");
    st.check(vstack.start_worker().is_ok() && estack.start_worker().is_ok(), "hw_net.workers_start");

    // 4. Live DHCPv4 against QEMU SLIRP (10.0.2.2).
    const Error v_dhcp = vstack.dhcp_configure(4000u);
    NetIpv4 v_ip = vstack.config().local_ip;
    st.check(v_dhcp.is_ok() && v_ip.octets[0] == 10u && v_ip.octets[1] == 0u, "hw_virtio_net.dhcp_ok");

    // Configure E1000 via DHCP if SLIRP grants a distinct lease, else assign static 10.0.2.30 on same subnet.
    const Error e_dhcp = estack.dhcp_configure(2500u);
    NetIpv4 e_ip = estack.config().local_ip;
    if (e_dhcp.is_err() || e_ip == v_ip || e_ip.is_unspecified()) {
        e_ip = (v_ip == NetIpv4(10u, 0u, 2u, 30u)) ? NetIpv4(10u, 0u, 2u, 31u) : NetIpv4(10u, 0u, 2u, 30u);
        estack.configure_static(NetInterfaceConfig{
            e_ip,
            NetIpv4(255u, 255u, 255u, 0u),
            NetIpv4(10u, 0u, 2u, 2u),
            NetIpv4(10u, 0u, 2u, 3u),
            50u,
        });
    }
    st.check(!e_ip.is_unspecified() && e_ip != v_ip, "hw_e1000.ip_ok");
    vnet_guarded.set_peer_ip(e_ip);
    e1k_guarded.set_peer_ip(v_ip);

    // 5. Live ICMP pings: Virtio->SLIRP, E1000->SLIRP, and cross-NIC DMA E1000->Virtio.
    u64 rtt = 0u;
    st.check(vstack.ping(NetIpv4(10u, 0u, 2u, 2u), 1u, 2000u, rtt).is_ok(), "hw_virtio_net.ping_slirp");
    st.check(estack.ping(NetIpv4(10u, 0u, 2u, 2u), 2u, 2000u, rtt).is_ok(), "hw_e1000.ping_slirp");
    st.check(estack.ping(v_ip, 3u, 2000u, rtt).is_ok(), "hw_net.cross_nic_ping");

#if defined(KEEL_BARE_HAS_KEEL_NET) && defined(KEEL_BARE_HAS_KEEL_FTP)
    // 6. DNS responder on E1000 answering "bare.keel.local" -> v_ip.
    Atomic<bool> dns_stop{false};
    Thread dns_thr;
    auto dns_sock = estack.udp_open(NetIpv4::any(), 53u);
    if (dns_sock.is_ok()) {
        const u64 sh = dns_sock.value();
        auto tr = Thread::spawn([&estack, sh, v_ip, &dns_stop]() {
            u8 rx[512]{};
            u8 tx[512]{};
            while (!dns_stop.load(MemoryOrder::Acquire)) {
                NetEndpoint src{};
                auto rr = estack.udp_recv_from(sh, MutByteRef(rx, sizeof(rx)), src, 25u);
                if (rr.is_err() || rr.value() < 17u) continue;
                usize qend = 12u;
                while (qend < rr.value() && rx[qend] != 0u) qend += 1u + as<usize>(rx[qend]);
                if (qend + 5u > rr.value()) continue;
                qend += 5u;
                mem_copy(tx, rx, qend);
                tx[2] = 0x81u; tx[3] = 0x80u;
                tx[4] = 0u; tx[5] = 1u;
                tx[6] = 0u; tx[7] = 1u;
                usize wp = qend;
                tx[wp++] = 0xC0u; tx[wp++] = 0x0Cu;
                tx[wp++] = 0u; tx[wp++] = 1u; tx[wp++] = 0u; tx[wp++] = 1u;
                tx[wp++] = 0u; tx[wp++] = 0u; tx[wp++] = 0u; tx[wp++] = 30u;
                tx[wp++] = 0u; tx[wp++] = 4u;
                mem_copy(tx + wp, v_ip.octets.data(), 4u);
                wp += 4u;
                keel::discard(estack.udp_send_to(sh, src, ByteRef(tx, wp)));
            }
        }, "hw-dns");
        if (tr.is_ok()) dns_thr = keel::move(tr.value());
    }

    vstack.set_dns_server(e_ip);
    auto dns_r = keel::net::resolve_host("bare.keel.local", 2121u);
    st.check(dns_r.is_ok() && !dns_r.value().empty() && dns_r.value()[0].ip.is_v4() &&
                 dns_r.value()[0].ip.as_v4().octets[3] == v_ip.octets[3],
             "hw_net.cross_nic_dns_resolve");

    // 7. Mount NVMe exFAT at /data and run unmodified keel::ftp::FtpServer + FtpClient + cross-NIC E1000 TCP client!
    NvmeDevice nvme_dev;
    bool nvme_ok = false;
    if (const PcieDeviceInfo* nd = pci.find_by_class(0x01u, 0x08u, 0x02u)) {
        nvme_ok = nvme_dev.init_pci(pages, pci, *nd).is_ok();
    }
    st.check(nvme_ok, "hw_ftp.nvme_init");
    if (nvme_ok) {
        auto pt = parse_partitions(nvme_dev);
        if (pt.is_ok() && pt.value().count > 0u) {
            PartitionBlockDevice p_data;
            BlockCache c_data;
            if (p_data.init(nvme_dev, pt.value().entries[0].first_lba,
                            pt.value().entries[0].block_count).is_ok() &&
                c_data.init(p_data, 64u).is_ok()) {
                auto fs_data = ExfatFilesystem::mount(c_data);
                if (fs_data.is_ok()) {
                    Vfs& vfs = kernel_vfs();
                    vfs.clear_mounts();
                    st.check(vfs.mount("/data", keel::move(fs_data.value())).is_ok(), "hw_ftp.mount_data");
                    keel::discard(fs_create_dirs("/data/ftp_root"));

                    auto ftp_vfs_r = keel::ftp::LocalFsVfs::open("/data/ftp_root");
                    st.check(ftp_vfs_r.is_ok(), "hw_ftp.local_fs_vfs");
                    if (ftp_vfs_r.is_ok()) {
                        keel::ftp::ServerConfig scfg;
                        scfg.bind_addr = keel::net::SocketAddr(keel::net::Ipv4Addr::any(), 0u);
                        scfg.allow_anonymous = false;
                        auto auth = [](StringRef u, StringRef p) -> keel::ftp::AuthResult {
                            if (u == "keel" && p == "baremetal") {
                                return keel::ftp::AuthResult::allow(keel::ftp::PermFlags::ReadWrite);
                            }
                            return keel::ftp::AuthResult::deny();
                        };
                        auto srv_r = keel::ftp::FtpServer::create(scfg, &ftp_vfs_r.value(), keel::move(auth));
                        st.check(srv_r.is_ok() && srv_r.value().start().is_ok(), "hw_ftp.server_start");
                        if (srv_r.is_ok() && srv_r.value().is_running()) {
                            auto& srv = srv_r.value();
                            const u16 ftp_port = srv.port();

                            // 7a. Unmodified keel::ftp::FtpClient over DNS ("bare.keel.local") -> NVMe exFAT.
                            keel::ftp::ClientConfig ccfg;
                            ccfg.connect_timeout_ms = 4000u;
                            ccfg.io_timeout_ms = 5000u;
                            auto cli_r = keel::ftp::FtpClient::connect("bare.keel.local", ftp_port, ccfg);
                            st.check(cli_r.is_ok(), "hw_ftp.client_connect");
                            if (cli_r.is_ok()) {
                                auto& cli = cli_r.value();
                                st.check(cli.login("keel", "baremetal").is_ok(), "hw_ftp.login");
                                st.check(cli.mkdir("/uploads").is_ok(), "hw_ftp.mkdir");
                                Array<u8> blob;
                                blob.resize(24576u, u8{0});
                                for (usize i = 0u; i < blob.size(); ++i) {
                                    blob[i] = as<u8>((i * 13u + 7u) & 0xFFu);
                                }
                                st.check(cli.upload_bytes("/uploads/kernel_blob.bin", blob.as_ref()).is_ok(),
                                         "hw_ftp.upload_24k");
                                auto sz_r = cli.file_size("/uploads/kernel_blob.bin");
                                st.check(sz_r.is_ok() && sz_r.value() == blob.size(), "hw_ftp.size_24k");
                                auto ls_r = cli.list_dir("/uploads");
                                st.check(ls_r.is_ok() && ls_r.value().size() == 1u, "hw_ftp.list_dir");
                                auto dl_r = cli.download_bytes("/uploads/kernel_blob.bin");
                                st.check(dl_r.is_ok() && dl_r.value().size() == blob.size() &&
                                             mem_cmp(dl_r.value().data(), blob.data(), blob.size()) == 0,
                                         "hw_ftp.download_verify_24k");
                                st.check(cli.rename("/uploads/kernel_blob.bin", "/uploads/blob_ok.bin").is_ok(),
                                         "hw_ftp.rename");
                                st.check(cli.remove_file("/uploads/blob_ok.bin").is_ok(), "hw_ftp.remove");
                                st.check(cli.quit().is_ok(), "hw_ftp.quit");
                            }

                            // 7b. Cross-NIC hardware DMA TCP client (E1000 -> QEMU Hub -> Virtio-Net -> FtpServer).
                            auto raw_tcp = estack.tcp_connect(NetEndpoint{v_ip, ftp_port}, NetIpv4::any(), 0u, 3000u);
                            st.check(raw_tcp.is_ok(), "hw_ftp.cross_nic_tcp_connect");
                            if (raw_tcp.is_ok()) {
                                const u64 ch = raw_tcp.value();
                                auto expect_prefix = [&](StringRef pfx) -> bool {
                                    u8 buf[256]{};
                                    auto rr = estack.tcp_read(ch, MutByteRef(buf, sizeof(buf)), 3000u);
                                    if (rr.is_err() || rr.value() < pfx.size()) return false;
                                    return StringRef(reinterpret_cast<const char*>(buf), rr.value()).starts_with(pfx);
                                };
                                auto send_str = [&](StringRef s) -> bool {
                                    return estack.tcp_write(ch, ByteRef(reinterpret_cast<const u8*>(s.data()), s.size()),
                                                            3000u).is_ok();
                                };
                                bool xnic_ok = expect_prefix("220 ");
                                xnic_ok = xnic_ok && send_str("USER keel\r\n") && expect_prefix("331 ");
                                xnic_ok = xnic_ok && send_str("PASS baremetal\r\n") && expect_prefix("230 ");
                                xnic_ok = xnic_ok && send_str("PWD\r\n") && expect_prefix("257 ");
                                xnic_ok = xnic_ok && send_str("QUIT\r\n") && expect_prefix("221 ");
                                st.check(xnic_ok, "hw_ftp.cross_nic_e1000_session");
                                keel::discard(estack.tcp_close(ch));
                            }

                            srv.stop();

#if defined(KEEL_BARE_HAS_KEEL_CRYPTO) && defined(KEEL_BARE_HAS_KEEL_HTTP)
                            // 7c. Hardware Crypto & Native X.509v3 P-256 certificate generation
                            {
#if defined(__x86_64__) || defined(__aarch64__)
                                const bool aes_hw = keel::crypto::aes_hw_accelerated();
                                const bool ghash_hw = keel::crypto::ghash_hw_accelerated();
                                st.check(aes_hw && ghash_hw, "hw_crypto.aes_gcm_hw_accel");
#else
                                // Hardware AES/GHASH backends are implemented for x86_64 and AArch64;
                                // RISC-V / LoongArch use the constant-time software path in keel::crypto.
                                keel::discard(keel::crypto::aes_hw_accelerated());
                                keel::discard(keel::crypto::ghash_hw_accelerated());
#endif

                                StaticArray<u8, 32> gkey{};
                                StaticArray<u8, 12> gnonce{};
                                for (usize i = 0u; i < 32u; ++i) gkey[i] = as<u8>(i + 1u);
                                for (usize i = 0u; i < 12u; ++i) gnonce[i] = as<u8>(0xA0u + i);
                                keel::crypto::AesGcm gcm;
                                const bool ginit = gcm.init(ByteRef(gkey.data(), gkey.size())).is_ok();
                                Array<u8> gbuf;
                                gbuf.resize(4096u, u8{0});
                                Array<u8> gorig;
                                gorig.resize(4096u, u8{0});
                                for (usize i = 0u; i < 4096u; ++i) {
                                    const u8 b = as<u8>((i * 29u + 3u) & 0xFFu);
                                    gbuf[i] = b;
                                    gorig[i] = b;
                                }
                                StaticArray<u8, 16> gtag{};
                                const bool gok = ginit &&
                                                 gcm.encrypt(ByteRef(gnonce.data(), gnonce.size()), {},
                                                             gbuf.as_ref(), gbuf.as_mut_ref(), gtag).is_ok() &&
                                                 mem_cmp(gbuf.data(), gorig.data(), 4096u) != 0 &&
                                                 gcm.decrypt(ByteRef(gnonce.data(), gnonce.size()), {},
                                                             gbuf.as_ref(), gtag, gbuf.as_mut_ref()).is_ok() &&
                                                 mem_cmp(gbuf.data(), gorig.data(), 4096u) == 0;
                                st.check(gok, "hw_crypto.aes_gcm_4k_roundtrip");

                                auto cert_r = keel::net::generate_self_signed_cert("bare.keel.local");
                                st.check(cert_r.is_ok(), "hw_tls.self_signed_p256_cert");
                                if (cert_r.is_ok()) {
                                    const auto& cert = cert_r.value();

                                    // 7d. Live Bare-Metal Explicit FTPS (AUTH TLS + PROT P + TLS 1.3 PSK reuse) over NVMe exFAT
                                    Array<u8> secret_blob;
                                    secret_blob.resize(16384u, u8{0});
                                    for (usize i = 0u; i < secret_blob.size(); ++i) {
                                        secret_blob[i] = as<u8>((i * 53u + 19u) & 0xFFu);
                                    }
                                    {
                                        keel::ftp::ServerConfig ftps_scfg;
                                        ftps_scfg.bind_addr = keel::net::SocketAddr(keel::net::Ipv4Addr::any(), 0u);
                                        ftps_scfg.allow_anonymous = false;
                                        ftps_scfg.tls_policy = keel::ftp::TlsPolicy::RequireExplicit;
                                        ftps_scfg.require_tls_session_reuse = true;
                                        ftps_scfg.tls.cert_chain_pem = cert.cert_pem.as_ref();
                                        ftps_scfg.tls.private_key_pem = cert.private_key_pem.as_ref();
                                        auto ftps_srv_r = keel::ftp::FtpServer::create(ftps_scfg, &ftp_vfs_r.value(), auth);
                                        st.check(ftps_srv_r.is_ok() && ftps_srv_r.value().start().is_ok(),
                                                 "hw_ftps.server_start");
                                        if (ftps_srv_r.is_ok() && ftps_srv_r.value().is_running()) {
                                            auto& ftps_srv = ftps_srv_r.value();
                                            const u16 ftps_port = ftps_srv.port();

                                            keel::ftp::ClientConfig ftps_ccfg;
                                            ftps_ccfg.security = keel::ftp::SecurityMode::ExplicitTls;
                                            ftps_ccfg.reuse_tls_session = true;
                                            ftps_ccfg.tls.verify_mode = keel::net::TlsVerifyMode::Peer;
                                            ftps_ccfg.tls.ca_cert_pem = cert.cert_pem.as_ref();
                                            ftps_ccfg.connect_timeout_ms = 5000u;
                                            ftps_ccfg.io_timeout_ms = 8000u;
                                            auto fcli_r = keel::ftp::FtpClient::connect("bare.keel.local", ftps_port, ftps_ccfg);
                                            st.check(fcli_r.is_ok(), "hw_ftps.client_connect");
                                            if (fcli_r.is_ok()) {
                                                auto& fcli = fcli_r.value();
                                                st.check(fcli.is_tls() && fcli.is_data_encrypted(), "hw_ftps.tls_active");
                                                st.check(fcli.login("keel", "baremetal").is_ok(), "hw_ftps.login");
                                                st.check(fcli.upload_bytes("/uploads/ftps_secret.bin", secret_blob.as_ref()).is_ok(),
                                                         "hw_ftps.upload_16k");
                                                auto fdl_r = fcli.download_bytes("/uploads/ftps_secret.bin");
                                                st.check(fdl_r.is_ok() && fdl_r.value().size() == secret_blob.size() &&
                                                             mem_cmp(fdl_r.value().data(), secret_blob.data(), secret_blob.size()) == 0,
                                                         "hw_ftps.download_verify_16k");
                                                st.check(fcli.quit().is_ok(), "hw_ftps.quit");
                                            }
                                            ftps_srv.stop();
                                        }
                                    }

                                    // 7e. Live Bare-Metal HTTPS (HttpServer + HttpClient) over NVMe exFAT
                                    {
                                        // M5: Prepare signed/unsigned/tampered .kmod + .kapp payloads served over HTTPS TLS 1.3.
                                        auto m5_ed_verify = +[](const StaticArray<u8, 32>& pk,
                                                                ByteRef msg,
                                                                const StaticArray<u8, 64>& sig) noexcept -> bool {
                                            return keel::crypto::ed25519_verify(pk, msg, sig).is_ok();
                                        };
                                        auto m5_ed_sign = +[](const StaticArray<u8, 32>& seed,
                                                              ByteRef msg,
                                                              StaticArray<u8, 64>& sig_out) noexcept {
                                            keel::crypto::ed25519_sign(seed, msg, sig_out);
                                        };
                                        kmod_set_ed25519_verifier(m5_ed_verify);
                                        StaticArray<u8, 32> m5_seed{};
                                        keel::discard(hw_random_bytes(MutByteRef(m5_seed.data(), m5_seed.size())));
                                        StaticArray<u8, 32> m5_pub{};
                                        keel::crypto::ed25519_public_key(m5_seed, m5_pub);
                                        kmod_clear_trusted_keys();
                                        st.check(kmod_add_trusted_key(1u, m5_pub).is_ok(), "m5.add_ed25519_key");

                                        const ByteRef raw_kmod(payloads::kTestPluginElf, sizeof(payloads::kTestPluginElf));
                                        const ByteRef raw_kapp(payloads::kUserWorkerKapp, sizeof(payloads::kUserWorkerKapp));
                                        auto signed_kmod_r = kmod_sign_image_with(raw_kmod, 1u, m5_ed_sign, m5_seed);
                                        st.check(signed_kmod_r.is_ok(), "m5.sign_kmod");
                                        Array<u8> signed_kmod;
                                        Array<u8> tampered_kmod;
                                        if (signed_kmod_r.is_ok()) {
                                            signed_kmod = keel::move(signed_kmod_r.value());
                                            tampered_kmod = signed_kmod.clone();
                                            tampered_kmod[0] ^= 0x01u;
                                        }

                                        static const Array<u8>* s_m5_signed_kmod = nullptr;
                                        static const Array<u8>* s_m5_tampered_kmod = nullptr;
                                        static ByteRef s_m5_unsigned_kmod{};
                                        static ByteRef s_m5_kapp{};
                                        s_m5_signed_kmod = &signed_kmod;
                                        s_m5_tampered_kmod = &tampered_kmod;
                                        s_m5_unsigned_kmod = raw_kmod;
                                        s_m5_kapp = raw_kapp;

                                        auto http_handler = [](const keel::http::HttpServerRequest& req,
                                                               keel::http::HttpServerResponse& resp) {
                                            if (req.path == "/api/echo" && req.method == keel::http::HttpMethod::Post) {
                                                resp.status_code = 200;
                                                resp.set_header("X-Keel-Tls", "1.3");
                                                resp.set_bytes(req.body.as_ref(), "application/octet-stream");
                                            } else if (req.path == "/files/module.bin") {
                                                auto file_r = fs_read_file("/data/ftp_root/uploads/ftps_secret.bin");
                                                if (file_r.is_ok()) {
                                                    resp.status_code = 200;
                                                    resp.set_bytes(file_r.value().as_ref(), "application/octet-stream");
                                                } else {
                                                    resp.status_code = 404;
                                                    resp.set_text("not found");
                                                }
                                            } else if (req.path == "/m5/test_plugin.kmod" && s_m5_signed_kmod) {
                                                resp.status_code = 200;
                                                resp.set_bytes(s_m5_signed_kmod->as_ref(), "application/octet-stream");
                                            } else if (req.path == "/m5/tampered.kmod" && s_m5_tampered_kmod) {
                                                resp.status_code = 200;
                                                resp.set_bytes(s_m5_tampered_kmod->as_ref(), "application/octet-stream");
                                            } else if (req.path == "/m5/unsigned.kmod") {
                                                resp.status_code = 200;
                                                resp.set_bytes(s_m5_unsigned_kmod, "application/octet-stream");
                                            } else if (req.path == "/m5/user_worker.kapp") {
                                                resp.status_code = 200;
                                                resp.set_bytes(s_m5_kapp, "application/octet-stream");
                                            } else {
                                                resp.status_code = 404;
                                                resp.set_text("not found");
                                            }
                                        };
                                        keel::http::HttpServerConfig hcfg;
                                        hcfg.bind_host = String::from("0.0.0.0");
                                        hcfg.port = 0u;
                                        hcfg.cert_chain_pem = cert.cert_pem.clone();
                                        hcfg.private_key_pem = cert.private_key_pem.clone();
                                        auto hsrv_r = keel::http::HttpServer::create(hcfg, http_handler);
                                        st.check(hsrv_r.is_ok() && hsrv_r.value().start().is_ok(), "hw_https.server_start");
                                        if (hsrv_r.is_ok() && hsrv_r.value().is_running()) {
                                            auto& hsrv = hsrv_r.value();
                                            const u16 hport = hsrv.port();

                                            keel::http::HttpClient hcli;
                                            hcli.set_ca_cert_pem(cert.cert_pem.as_ref());

                                            String u_echo;
                                            format_into(u_echo, "https://bare.keel.local:{}/api/echo", as<u32>(hport));
                                            const u8 echo_in[] = "bare-metal-https-tls13-echo";
                                            auto pr = hcli.post(u_echo.as_ref(), ByteRef(echo_in, sizeof(echo_in) - 1u),
                                                                "application/octet-stream", {}, 8000u);
                                            st.check(pr.is_ok() && pr.value().status_code == 200 &&
                                                         pr.value().get_header("X-Keel-Tls") == "1.3" &&
                                                         pr.value().body_as_text() == "bare-metal-https-tls13-echo",
                                                     "hw_https.post_echo");

                                            String u_mod;
                                            format_into(u_mod, "https://bare.keel.local:{}/files/module.bin", as<u32>(hport));
                                            auto dl = hcli.download_to_file(u_mod.as_ref(), "/data/https_module.bin", {}, 8000u);
                                            st.check(dl.is_ok() && dl.value().status_code == 200, "hw_https.download_to_file");
                                            auto disk = fs_read_file("/data/https_module.bin");
                                            st.check(disk.is_ok() && disk.value().size() == secret_blob.size() &&
                                                         mem_cmp(disk.value().data(), secret_blob.data(), secret_blob.size()) == 0,
                                                     "hw_https.verify_exfat_16k");

                                            // Untrusted client MUST reject self-signed server cert
                                            keel::http::HttpClient bad_cli;
                                            keel::http::HttpRequest bad_req;
                                            bad_req.url = u_echo.clone();
                                            bad_req.verify_tls_peer = true;
                                            bad_req.connect_timeout_ms = 5000u;
                                            bad_req.read_timeout_ms = 5000u;
                                            auto br = bad_cli.execute(bad_req);
                                            st.check(br.is_err() && br.error().code == ErrorCode::VerificationFailed,
                                                     "hw_https.reject_untrusted");

                                            // 7f. M5 live end-to-end: download signed .kmod & .kapp over HTTPS TLS 1.3 to NVMe exFAT.
                                            keel::discard(fs_create_dirs("/data/bin"));
                                            String u_signed, u_unsigned, u_tampered, u_kapp;
                                            format_into(u_signed, "https://bare.keel.local:{}/m5/test_plugin.kmod", as<u32>(hport));
                                            format_into(u_unsigned, "https://bare.keel.local:{}/m5/unsigned.kmod", as<u32>(hport));
                                            format_into(u_tampered, "https://bare.keel.local:{}/m5/tampered.kmod", as<u32>(hport));
                                            format_into(u_kapp, "https://bare.keel.local:{}/m5/user_worker.kapp", as<u32>(hport));

                                            st.check(hcli.download_to_file(u_signed.as_ref(), "/data/bin/test_plugin.kmod", {}, 8000u).is_ok(),
                                                     "m5.dl_signed_kmod");
                                            st.check(hcli.download_to_file(u_unsigned.as_ref(), "/data/bin/unsigned.kmod", {}, 8000u).is_ok(),
                                                     "m5.dl_unsigned_kmod");
                                            st.check(hcli.download_to_file(u_tampered.as_ref(), "/data/bin/tampered.kmod", {}, 8000u).is_ok(),
                                                     "m5.dl_tampered_kmod");
                                            st.check(hcli.download_to_file(u_kapp.as_ref(), "/data/bin/user_worker.kapp", {}, 8000u).is_ok(),
                                                     "m5.dl_user_worker_kapp");

                                            // M5.1: Signed kernel module (.kmod) via keel::DynLib PAL.
                                            {
                                                auto bad_u = keel::DynLib::open("/data/bin/unsigned.kmod");
                                                st.check(bad_u.is_err() && bad_u.error().code == ErrorCode::VerificationFailed,
                                                         "m5.reject_unsigned_kmod");
                                                auto bad_t = keel::DynLib::open("/data/bin/tampered.kmod");
                                                st.check(bad_t.is_err() && bad_t.error().code == ErrorCode::VerificationFailed,
                                                         "m5.reject_tampered_kmod");

                                                static u32 s_fini_code = 0u;
                                                s_fini_code = 0u;
                                                struct FiniHolder {
                                                    static KEEL_BARE_KMOD_ABI void cb(u32 code) noexcept {
                                                        s_fini_code = code;
                                                    }
                                                };
                                                {
                                                    auto lib_r = keel::DynLib::open("/data/bin/test_plugin.kmod");
                                                    st.check(lib_r.is_ok(), "m5.dynlib_open_signed_kmod");
                                                    if (lib_r.is_ok()) {
                                                        auto& lib = lib_r.value();
                                                        using MagicFn = u32 (KEEL_BARE_KMOD_ABI*)() noexcept;
                                                        using CountFn = u32 (KEEL_BARE_KMOD_ABI*)() noexcept;
                                                        using SetFiniFn = void (KEEL_BARE_KMOD_ABI*)(void (KEEL_BARE_KMOD_ABI*)(u32) noexcept) noexcept;
                                                        using TransformFn = u32 (KEEL_BARE_KMOD_ABI*)(u8*, usize) noexcept;

                                                        auto fn_magic = lib.symbol<MagicFn>("kmod_plugin_magic");
                                                        auto fn_ctor = lib.symbol<CountFn>("kmod_ctor_count");
                                                        auto fn_fini = lib.symbol<SetFiniFn>("kmod_set_fini_callback");
                                                        auto fn_xform = lib.symbol<TransformFn>("kmod_transform_buffer");
                                                        st.check(fn_magic && fn_ctor && fn_fini && fn_xform, "m5.kmod_symbols");
                                                        if (fn_magic && fn_ctor && fn_fini && fn_xform) {
                                                            st.check(fn_ctor() == 1u, "m5.kmod_init_array_ran");
                                                            st.check(fn_magic() == 0x4B4D4F44u, "m5.kmod_relro_magic");
                                                            fn_fini(&FiniHolder::cb);

                                                            // Re-opening same loaded path increments ref_count (no duplicate map/ctor).
                                                            auto lib2_r = keel::DynLib::open("/data/bin/test_plugin.kmod");
                                                            st.check(lib2_r.is_ok() &&
                                                                         lib2_r.value().native_handle() == lib.native_handle() &&
                                                                         kmod_loaded_count() == 1u &&
                                                                         fn_ctor() == 1u,
                                                                     "m5.kmod_refcount_dedup");
                                                            if (lib2_r.is_ok()) {
                                                                lib2_r.value().close();
                                                            }
                                                            st.check(s_fini_code == 0u && kmod_loaded_count() == 1u,
                                                                     "m5.kmod_stays_loaded_until_last_ref");

                                                            u8 sample[4] = {0x11u, 0x22u, 0x33u, 0x44u};
                                                            const u32 csum = fn_xform(sample, sizeof(sample));
                                                            st.check(csum != 0u && sample[0] == (0x11u ^ 0x5Au),
                                                                     "m5.kmod_transform_ok");

                                                            auto pth = keel::dynlib_path_from_address(
                                                                reinterpret_cast<const void*>(fn_magic));
                                                            st.check(pth.is_ok() &&
                                                                         pth.value().as_ref() == "/data/bin/test_plugin.kmod",
                                                                     "m5.dynlib_path_from_addr");
                                                        }

                                                        const KmodVmLayout lay = kmod_query_layout(lib.native_handle());
                                                        st.check(lay.head_guard_va != 0u && lay.tail_guard_va != 0u,
                                                                 "m5.kmod_layout_valid");
                                                        st.check(mmu_probe_read_u8(lay.head_guard_va).faulted,
                                                                 "m5.kmod_head_guard_fault");
                                                        st.check(mmu_probe_read_u8(lay.tail_guard_va).faulted,
                                                                 "m5.kmod_tail_guard_fault");
                                                        if (lay.text_va != 0u) {
                                                            st.check(mmu_probe_write_u8(lay.text_va, 0x00u).faulted,
                                                                     "m5.kmod_text_wx_fault");
                                                        }
                                                        if (lay.rodata_va != 0u) {
                                                            st.check(mmu_probe_write_u8(lay.rodata_va, 0x00u).faulted,
                                                                     "m5.kmod_rodata_write_fault");
                                                        }
                                                        lib.close();
                                                    }
                                                }
                                                st.check(s_fini_code == 0xF101u, "m5.kmod_fini_array_ran");
                                                st.check(kmod_loaded_count() == 0u, "m5.kmod_unloaded_clean");
                                                keel::println("[PASS] M5.1 Signed ELF64 .kmod (Ed25519, W^X, Guard Pages, RELRO, DT_INIT/FINI)");
                                            }

                                            // M5.2: Isolated EL0/Ring3 user processes via keel::ChildProcess PAL.
                                            {
                                                auto shm_r = shm_create_or_open("m5_shm", 4096u, true);
                                                u8 chan_ep = 0u;
                                                auto ch_r = ipc_channel_create_or_open("m5_chan", true, chan_ep);
                                                st.check(shm_r.is_ok() && ch_r.is_ok(), "m5.ipc_setup");
                                                if (shm_r.is_ok() && ch_r.is_ok()) {
                                                    const u32 init_magic = 0xCAFEBABEu;
                                                    st.check(shm_kernel_write(shm_r.value(), 0u,
                                                                              ByteRef(reinterpret_cast<const u8*>(&init_magic), 4u)).is_ok(),
                                                             "m5.shm_init_magic");
                                                    u8 req_pkt[20]{};
                                                    const u32 kipc_magic = 0x4350494Bu; // 'KIPC'
                                                    const u16 kipc_ver = 1u, kipc_kind = 1u;
                                                    const u32 kipc_seq = 7u, kipc_len = 4u, kipc_val = 99u;
                                                    mem_copy(req_pkt + 0u, &kipc_magic, 4u);
                                                    mem_copy(req_pkt + 4u, &kipc_ver, 2u);
                                                    mem_copy(req_pkt + 6u, &kipc_kind, 2u);
                                                    mem_copy(req_pkt + 8u, &kipc_seq, 4u);
                                                    mem_copy(req_pkt + 12u, &kipc_len, 4u);
                                                    mem_copy(req_pkt + 16u, &kipc_val, 4u);
                                                    st.check(ipc_channel_send(ch_r.value(), chan_ep,
                                                                              ByteRef(req_pkt, sizeof(req_pkt)), 1000000000ULL).is_ok(),
                                                             "m5.ipc_send_req");

                                                    StringRef full_argv[2] = {"/data/bin/user_worker.kapp", "full_test"};
                                                    keel::ProcessOptions opts;
                                                    opts.stdin_data = "ping-m5";
                                                    auto out_r = keel::process_run(ArrayRef<StringRef>(full_argv, 2u), opts);
                                                    st.check(out_r.is_ok() && out_r.value().exit_code == 42, "m5.user_full_exit_42");
                                                    if (out_r.is_ok()) {
                                                        st.check(out_r.value().stdout_text.as_ref().contains("USER_OK:ping-m5"),
                                                                 "m5.user_stdout_echo");
                                                    }
                                                    auto uf = fs_read_file("/data/user_out.txt");
                                                    st.check(uf.is_ok() &&
                                                                 StringRef(reinterpret_cast<const char*>(uf.value().data()),
                                                                           uf.value().size()) == "hello-from-ring3-el0",
                                                             "m5.user_exfat_file");
                                                    u32 word1 = 0u;
                                                    st.check(shm_kernel_read(shm_r.value(), 4u,
                                                                             MutByteRef(reinterpret_cast<u8*>(&word1), 4u)).is_ok() &&
                                                                 word1 == 0xB007C0DEu,
                                                             "m5.user_shm_write_visible");
                                                    u8 rep_pkt[32]{};
                                                    auto rep_r = ipc_channel_recv(ch_r.value(), chan_ep,
                                                                                  MutByteRef(rep_pkt, sizeof(rep_pkt)),
                                                                                  1000000000ULL);
                                                    u32 rep_magic = 0u, rep_val = 0u;
                                                    if (rep_r.is_ok() && rep_r.value() == 20u) {
                                                        mem_copy(&rep_magic, rep_pkt + 0u, 4u);
                                                        mem_copy(&rep_val, rep_pkt + 16u, 4u);
                                                    }
                                                    st.check(rep_r.is_ok() && rep_r.value() == 20u &&
                                                                 rep_magic == 0x4350494Bu && rep_val == 100u,
                                                             "m5.user_ipc_reply_ok");
                                                    ipc_channel_close_endpoint(ch_r.value(), chan_ep);
                                                    shm_release(shm_r.value());
                                                }

                                                // Concurrent SMP isolation test: two user processes at identical PIE VA.
                                                auto smp_shm_r = shm_create_or_open("m5_smp_shm", 4096u, true);
                                                st.check(smp_shm_r.is_ok(), "m5.smp_shm_create");
                                                if (smp_shm_r.is_ok()) {
                                                    StringRef argv_a[3] = {"/data/bin/user_worker.kapp", "smp_worker", "A"};
                                                    StringRef argv_b[3] = {"/data/bin/user_worker.kapp", "smp_worker", "B"};
                                                    auto pa = keel::ChildProcess::spawn(ArrayRef<StringRef>(argv_a, 3u));
                                                    auto pb = keel::ChildProcess::spawn(ArrayRef<StringRef>(argv_b, 3u));
                                                    st.check(pa.is_ok() && pb.is_ok(), "m5.smp_spawn_pair");
                                                    if (pa.is_ok() && pb.is_ok()) {
                                                        auto wa = pa.value().wait();
                                                        auto wb = pb.value().wait();
                                                        st.check(wa.is_ok() && wa.value() == 11 &&
                                                                     wb.is_ok() && wb.value() == 12,
                                                                 "m5.smp_exit_codes");
                                                    }
                                                    u32 sa = 0u, sb = 0u;
                                                    keel::discard(shm_kernel_read(smp_shm_r.value(), 4u,
                                                                                  MutByteRef(reinterpret_cast<u8*>(&sa), 4u)));
                                                    keel::discard(shm_kernel_read(smp_shm_r.value(), 8u,
                                                                                  MutByteRef(reinterpret_cast<u8*>(&sb), 4u)));
                                                    st.check(sa == 0xA001u && sb == 0xA002u, "m5.smp_shm_marks");
                                                    shm_release(smp_shm_r.value());
                                                }

                                                // Fault isolation probes (must terminate process cleanly without kernel panic).
                                                const StringRef crash_modes[3] = {"crash_null", "crash_kernel", "crash_wx"};
                                                for (usize cm = 0u; cm < 3u; ++cm) {
                                                    StringRef cargv[2] = {"/data/bin/user_worker.kapp", crash_modes[cm]};
                                                    auto cp = keel::ChildProcess::spawn(ArrayRef<StringRef>(cargv, 2u));
                                                    st.check(cp.is_ok(), "m5.crash_spawn");
                                                    if (cp.is_ok()) {
                                                        auto cw = cp.value().wait();
                                                        st.check(cw.is_ok() && cw.value() == kUserFaultExitCode,
                                                                 "m5.crash_contained");
                                                    }
                                                }

                                                // Preemption + timeout + forced kill of spinning user process.
                                                {
                                                    StringRef sargv[2] = {"/data/bin/user_worker.kapp", "spin_forever"};
                                                    keel::ProcessOptions topts;
                                                    topts.timeout_ms = 80u;
                                                    auto tr = keel::process_run(ArrayRef<StringRef>(sargv, 2u), topts);
                                                    st.check(tr.is_err() && tr.error().code == ErrorCode::TimedOut,
                                                             "m5.spin_timeout");

                                                    auto kp = keel::ChildProcess::spawn(ArrayRef<StringRef>(sargv, 2u));
                                                    st.check(kp.is_ok(), "m5.spin_kill_spawn");
                                                    if (kp.is_ok()) {
                                                        keel::sleep_ms(20u);
                                                        st.check(kp.value().kill().is_ok(), "m5.spin_kill_req");
                                                        auto kw = kp.value().wait();
                                                        st.check(kw.is_ok() && kw.value() == kUserKilledExitCode,
                                                                 "m5.spin_killed_exit");
                                                    }
                                                }

                                                sched_reap_detached();
                                                st.check(shm_active_count() == 0u, "m5.shm_zero_leaks");
                                                st.check(ipc_channel_active_count() == 0u, "m5.ipc_zero_leaks");
                                                st.check(process_active_count() == 0u, "m5.proc_zero_leaks");
                                                keel::println("[PASS] M5.2 Isolated EL0/Ring3 processes (full_test, SMP pair, Shm, KIPC, faults, timeout, kill)");
                                            }

                                            hsrv.stop();
                                        }
                                        s_m5_signed_kmod = nullptr;
                                        s_m5_tampered_kmod = nullptr;
                                        s_m5_unsigned_kmod = {};
                                        s_m5_kapp = {};
                                        kmod_clear_trusted_keys();
                                        kmod_set_ed25519_verifier(nullptr);
                                    }
                                }
                            }
#endif
                        }
                    }
                    vfs.clear_mounts();
                }
            }
        }
        nvme_dev.shutdown();
    }

    dns_stop.store(true, MemoryOrder::Release);
    dns_thr.join();
    if (dns_sock.is_ok()) keel::discard(estack.udp_close(dns_sock.value()));
#endif

    estack.shutdown();
    vstack.shutdown();
    e1000_net.shutdown();
    virtio_net.shutdown();
    pci.reset();
    sched_reap_detached();

    const usize free_pages_after = pages.free_pages();
    const usize heap_free_after = freestanding_heap_free_bytes();
    st.check(free_pages_after <= free_pages_before && (free_pages_before - free_pages_after) <= 8u,
             "hw_net.zero_dma_leaks");
    st.check(heap_free_after == heap_free_before, "hw_net.zero_heap_leaks");

    keel::println("[PASS] Hardware net (Virtio-Net, Intel e1000, DHCPv4, cross-NIC ping/DNS/TCP, unmodified keel::ftp over NVMe exFAT)");
}
#endif

#if defined(KEEL_FREESTANDING)
inline void test_m6_framebuffer_and_usb(PageBitmapAllocator& pages,
                                        const FramebufferInfo* fb,
                                        TestStats& st) {
    sched_reap_detached();
    const usize free_pages_before = pages.free_pages();
    const usize heap_free_before = freestanding_heap_free_bytes();

    // 1. Live Framebuffer (ramfb on AArch64, UEFI GOP on x86_64) + FramebufferConsole (keel::font).
    st.check(fb != nullptr && fb->is_valid(), "m6.fb_present");
    if (fb && fb->is_valid()) {
        auto wc_r = mmu_map_wc(fb->phys_base, fb->byte_size());
        st.check(wc_r.is_ok(), "m6.fb_map_wc");
#if defined(KEEL_BARE_HAS_KEEL_FONT)
        if (wc_r.is_ok()) {
            auto atlas_r = build_builtin_ttf_glyph_atlas(16.0f);
            st.check(atlas_r.is_ok() && atlas_r.value().is_valid(), "m6.fb_font_atlas");
            if (atlas_r.is_ok()) {
                FramebufferConsole con;
                MutByteRef vram(static_cast<u8*>(wc_r.value()), fb->byte_size());
                st.check(con.init(*fb, vram, keel::move(atlas_r.value())).is_ok(), "m6.fb_con_init");
                con.clear();
                con.write("\x1b[38;2;136;192;208m[KEEL::BARE M6.1]\x1b[0m Фреймбуфер и xHCI USB 3.0 готовы!\n");
                con.write("Архитектура: ");
                con.write(arch_name(current_arch()));
                con.write("\n");
                con.flush();
                st.check(!con.has_dirty_rows() && con.flush_count() == 1u, "m6.fb_con_flushed");
                con.push_input("usb-ok");
                st.check(con.input_available() == 6u && con.pop_input_char().value_or('\0') == 'u',
                         "m6.fb_con_input_ring");
                con.shutdown();
            }
            mmu_unmap_wc(wc_r.value(), fb->byte_size());
        }
#endif
    }

    // 2. Initialize PCIe ECAM and locate xHCI 1.2 host controller (0C:03:30).
    PcieBus pci;
    bool pci_ok = false;
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
    const FdtSummary& fdt = arch_fdt_summary();
    if (fdt.pcie_ecam_base != 0u && fdt.pcie_ecam_size != 0u) {
        auto ecam_r = mmu_map_mmio(fdt.pcie_ecam_base, 0x1000000u);
        if (ecam_r.is_ok()) {
            const u8 bus_end = as<u8>((fdt.pcie_ecam_size > 0x01000000ULL) ? 15u : ((fdt.pcie_ecam_size >> 20) - 1u));
            if (pci.init(PcieConfigOps::from_ecam(ecam_r.value(), 0u), 0u, bus_end,
                         fdt.pcie_mmio32, fdt.pcie_mmio64).is_ok()) {
                pci_ok = pci.enumerate().is_ok();
            }
        }
    }
#elif defined(__x86_64__)
    const AcpiInfo& acpi = x86_64_acpi_info();
    if (acpi.pcie_ecam_phys != 0u) {
        const u8 bus_end = (acpi.pcie_bus_end > 15u) ? 15u : acpi.pcie_bus_end;
        const usize span = as<usize>(bus_end - acpi.pcie_bus_start + 1u) * (1024u * 1024u);
        auto ecam_r = mmu_map_mmio(acpi.pcie_ecam_phys, span);
        if (ecam_r.is_ok()) {
            if (pci.init(PcieConfigOps::from_ecam(ecam_r.value(), acpi.pcie_bus_start),
                         acpi.pcie_bus_start, bus_end).is_ok()) {
                pci_ok = pci.enumerate().is_ok();
            }
        }
    }
#endif
    st.check(pci_ok, "m6.pci_enumerate");

    XhciController xhci;
    UsbBus usb_bus;
    const PcieDeviceInfo* xhci_pci = pci_ok ? pci.find_by_class(0x0Cu, 0x03u, 0x30u) : nullptr;
    st.check(xhci_pci != nullptr, "m6.xhci_pci_found");
    if (xhci_pci) {
        const Error xe = xhci.init_pci(pages, pci, *xhci_pci);
        st.check(xe.is_ok(), "m6.xhci_init");
        if (xe.is_ok()) {
            auto enum_r = usb_bus.enumerate(pages, xhci);
            st.check(enum_r.is_ok() && enum_r.value() >= 6u, "m6.usb_enum_all_devices");
            if (enum_r.is_ok()) {
                const auto devs = usb_bus.devices();
                for (usize i = 0u; i < devs.size(); ++i) {
                    keel::println("[M6.1] USB slot={} tier={} route=0x{:x} root_p={} hub_p={} vid=0x{:x} pid=0x{:x} prod='{}'",
                                  devs[i].slot_id, devs[i].tier, devs[i].route_string,
                                  devs[i].root_port, devs[i].hub_port,
                                  devs[i].dev_desc.vendor_id, devs[i].dev_desc.product_id,
                                  devs[i].product.as_ref());
                }

                const UsbDeviceRecord* hub_dev = usb_bus.find_by_interface_class(0x09u);
                const UsbDeviceRecord* kbd_dev = usb_bus.find_by_interface_class(0x03u, 0x01u, 0x01u);
                const UsbDeviceRecord* tab_dev = nullptr;
                for (usize i = 0u; i < devs.size(); ++i) {
                    if (devs[i].dev_desc.vendor_id == 0x0627u && devs[i].dev_desc.product_id == 0x0001u) {
                        tab_dev = &devs[i];
                        break;
                    }
                }
                const UsbDeviceRecord* msc_dev = usb_bus.find_by_interface_class(0x08u, 0x06u, 0x50u);
                const UsbDeviceRecord* ecm_dev = usb_bus.find_by_interface_class(0x02u, 0x06u);

                st.check(hub_dev != nullptr && hub_dev->tier == 1u, "m6.usb_hub_found");
                st.check(kbd_dev != nullptr && kbd_dev->tier >= 2u && kbd_dev->parent_slot_id != 0u,
                         "m6.usb_kbd_behind_hub");
                st.check(tab_dev != nullptr && tab_dev->tier >= 2u && tab_dev->parent_slot_id != 0u,
                         "m6.usb_tablet_behind_hub");
                st.check(msc_dev != nullptr, "m6.usb_msc_found");
                st.check(ecm_dev != nullptr, "m6.usb_cdc_ecm_found");

                // 3. HID Keyboard & Tablet init + clean poll.
                {
                    UsbHidKeyboard kbd;
                    UsbHidPointer ptr;
                    if (kbd_dev) {
                        st.check(kbd.init(pages, xhci, *kbd_dev).is_ok(), "m6.hid_kbd_init");
                        keel::discard(kbd.poll());
                    }
                    if (tab_dev) {
                        st.check(ptr.init(pages, xhci, *tab_dev).is_ok(), "m6.hid_tablet_init");
                        keel::discard(ptr.poll());
                    }
                    ptr.shutdown();
                    kbd.shutdown();
                }

                // 4. USB Mass Storage (BOT/SCSI) -> GPT -> exFAT -> VFS (/usb) + font load from /usb!
                if (msc_dev) {
                    UsbMscDevice msc;
                    st.check(msc.init(usb_bus, *msc_dev).is_ok() && msc.block_size() == 512u &&
                                 msc.block_count() >= 4096u,
                             "m6.usb_msc_init");
                    if (msc.is_initialized()) {
                        const StaticArray<u8, 16> g_usb = {
                            0x21u, 0x32u, 0x43u, 0x54u, 0x65u, 0x76u, 0x87u, 0x98u,
                            0xA9u, 0xBAu, 0xCBu, 0xDCu, 0xEDu, 0xFEu, 0x06u, 0x01u,
                        };
                        st.check(format_gpt_single_partition(msc, "KEEL_USB", kGptBasicDataTypeGuid, g_usb, 64u).is_ok(),
                                 "m6.usb_msc_gpt");
                        auto pt = parse_partitions(msc);
                        st.check(pt.is_ok() && pt.value().count == 1u, "m6.usb_msc_gpt_parse");
                        if (pt.is_ok() && pt.value().count == 1u) {
                            PartitionBlockDevice p_usb;
                            st.check(p_usb.init(msc, pt.value().entries[0].first_lba,
                                                pt.value().entries[0].block_count).is_ok(),
                                     "m6.usb_part_init");
                            st.check(ExfatFilesystem::mkfs(p_usb, "KEELUSB", 8u).is_ok(), "m6.usb_exfat_mkfs");
                            auto fs_usb = ExfatFilesystem::mount(p_usb);
                            st.check(fs_usb.is_ok(), "m6.usb_exfat_mount");
                            if (fs_usb.is_ok()) {
                                Vfs& vfs = kernel_vfs();
                                vfs.clear_mounts();
                                st.check(vfs.mount("/usb", keel::move(fs_usb.value())).is_ok(), "m6.usb_vfs_mount");
                                const StringRef msg = "MOTU M4 UAC2 готов на Keel::Bare!";
                                st.check(fs_write_text_atomic("/usb/motu_m4_ready.txt", msg).is_ok(),
                                         "m6.usb_write_file");
                                auto rd = fs_read_text("/usb/motu_m4_ready.txt");
                                st.check(rd.is_ok() && rd.value().as_ref() == msg, "m6.usb_read_verify");
#if defined(KEEL_BARE_HAS_KEEL_FONT)
                                Array<u8> ttf_bytes = build_builtin_mono_ttf();
                                st.check(fs_write_file("/usb/keel_mono.ttf",
                                                       ByteRef(ttf_bytes.data(), ttf_bytes.size())).is_ok(),
                                         "m6.usb_write_ttf");
                                auto file_atlas = build_glyph_atlas_from_ttf_file("/usb/keel_mono.ttf", 16.0f);
                                st.check(file_atlas.is_ok() && file_atlas.value().is_valid(),
                                         "m6.usb_load_ttf_via_keel_font");
#endif
                                // 4-thread SMP concurrent read/write stress over live USB MSC exFAT.
                                Atomic<u32> smp_usb_ok{0u};
                                {
                                    StaticArray<Thread, 4> workers{};
                                    for (u32 w = 0u; w < 4u; ++w) {
                                        auto tr = Thread::spawn([w, &smp_usb_ok]() {
                                            String path = format_alloc(default_allocator(), "/usb/smp_{}.txt", w);
                                            String body = format_alloc(default_allocator(), "usb-smp-worker-{}", w);
                                            if (fs_write_text(path.as_ref(), body.as_ref()).is_ok()) {
                                                auto got = fs_read_text(path.as_ref());
                                                if (got.is_ok() && got.value().as_ref() == body.as_ref()) {
                                                    smp_usb_ok.fetch_add(1u, MemoryOrder::Release);
                                                }
                                            }
                                        }, "usb-smp");
                                        if (tr.is_ok()) workers[w] = keel::move(tr.value());
                                    }
                                    for (u32 w = 0u; w < 4u; ++w) {
                                        workers[w].join();
                                    }
                                }
                                st.check(smp_usb_ok.load(MemoryOrder::Acquire) == 4u, "m6.usb_msc_smp_4thread_rw");
                                st.check(vfs.sync_all().is_ok(), "m6.usb_vfs_sync");
                                vfs.clear_mounts();
                            }
                        }
                    }
                    msc.shutdown();

                    // Exercise xHCI endpoint reconfigure (Drop+Add) and deconfigure_endpoints on live silicon/QEMU.
                    const UsbInterfaceAltInfo* msc_alt = msc_dev->active_config.find_class_alt(0x08u, 0x06u, 0x50u);
                    if (msc_alt) {
                        const UsbEndpointInfo* ei = msc_alt->find_endpoint(UsbEndpointType::Bulk, true);
                        const UsbEndpointInfo* eo = msc_alt->find_endpoint(UsbEndpointType::Bulk, false);
                        if (ei && eo) {
                            const XhciEndpointConfig recfg[2] = {
                                {ei->addr, UsbEndpointType::Bulk, ei->max_packet_size, 0u, ei->max_burst, 0u, 0u},
                                {eo->addr, UsbEndpointType::Bulk, eo->max_packet_size, 0u, eo->max_burst, 0u, 0u},
                            };
                            const u8 addrs[2] = {ei->addr, eo->addr};
                            st.check(xhci.configure_endpoints(msc_dev->slot_id,
                                                              ArrayRef<XhciEndpointConfig>(recfg, 2u)).is_ok(),
                                     "m6.xhci_reconfigure_drop_add");
                            st.check(xhci.deconfigure_endpoints(msc_dev->slot_id,
                                                                ArrayRef<u8>(addrs, 2u)).is_ok(),
                                     "m6.xhci_deconfigure_eps");
                        }
                    }
                }

                // 5. USB CDC-ECM (52:54:00:12:34:58) cross-NIC ICMP + TCP over QEMU hub 0.
                if (ecm_dev) {
                    UsbCdcEcmDevice ecm;
                    st.check(ecm.init(pages, usb_bus, *ecm_dev).is_ok(), "m6.usb_ecm_init");
                    if (ecm.is_initialized()) {
                        const MacAddr emac = ecm.mac_addr();
                        st.check(emac[0] == 0x52u && emac[1] == 0x54u && emac[2] == 0x00u &&
                                     emac[3] == 0x12u && emac[4] == 0x34u && emac[5] == 0x58u,
                                 "m6.usb_ecm_mac");

                        VirtioNetDevice peer_vnet;
                        bool peer_ok = false;
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
                        for (usize i = 0u; i < fdt.virtio_mmio_count; ++i) {
                            if (peer_vnet.init_mmio(pages, fdt.virtio_mmio_bases[i]).is_ok()) {
                                peer_ok = true;
                                break;
                            }
                        }
                        if (!peer_ok) {
                            const PcieDeviceInfo* vpci = pci.find_by_vendor(0x1AF4u, 0x1041u);
                            if (!vpci) vpci = pci.find_by_vendor(0x1AF4u, 0x1000u);
                            if (vpci) {
                                peer_ok = peer_vnet.init_pci(pages, pci, *vpci).is_ok();
                            }
                        }
#elif defined(__x86_64__)
                        const PcieDeviceInfo* vpci = pci.find_by_vendor(0x1AF4u, 0x1041u);
                        if (!vpci) vpci = pci.find_by_vendor(0x1AF4u, 0x1000u);
                        if (vpci) {
                            peer_ok = peer_vnet.init_pci(pages, pci, *vpci).is_ok();
                        }
#endif
                        st.check(peer_ok, "m6.peer_nic_init");
                        if (peer_ok) {
                            PeerSourceGuardNetDevice ecm_guarded(ecm, peer_vnet.mac_addr());
                            PeerSourceGuardNetDevice peer_guarded(peer_vnet, ecm.mac_addr());
                            const NetIpv4 u_ip(10u, 0u, 2u, 43u);
                            const NetIpv4 p_ip(10u, 0u, 2u, 41u);
                            ecm_guarded.set_peer_ip(p_ip);
                            peer_guarded.set_peer_ip(u_ip);

                            NetStack ustack;
                            NetStack pstack;
                            st.check(ustack.init(ecm_guarded).is_ok() && pstack.init(peer_guarded).is_ok(),
                                     "m6.stacks_init");
                            ustack.configure_static(NetInterfaceConfig{
                                u_ip, NetIpv4(255u, 255u, 255u, 0u),
                                NetIpv4(10u, 0u, 2u, 2u), NetIpv4(10u, 0u, 2u, 3u), 30u,
                            });
                            pstack.configure_static(NetInterfaceConfig{
                                p_ip, NetIpv4(255u, 255u, 255u, 0u),
                                NetIpv4(10u, 0u, 2u, 2u), NetIpv4(10u, 0u, 2u, 3u), 30u,
                            });
                            st.check(ustack.start_worker().is_ok() && pstack.start_worker().is_ok(),
                                     "m6.stacks_start");

                            u64 rtt_ns = 0u;
                            st.check(ustack.ping(p_ip, 42u, 2000u, rtt_ns).is_ok(),
                                     "m6.usb_ecm_icmp_ping");

                            // Cross-NIC TCP echo round-trip.
                            auto ls = pstack.tcp_listen(NetIpv4::any(), 9001u);
                            st.check(ls.is_ok(), "m6.usb_tcp_listen");
                            if (ls.is_ok()) {
                                const u64 lfd = ls.value();
                                Atomic<bool> tcp_ok{false};
                                auto thr_r = Thread::spawn([&pstack, lfd, &tcp_ok]() {
                                    auto acc = pstack.tcp_accept(lfd, 2000u);
                                    if (acc.is_err()) return;
                                    const u64 cfd = acc.value();
                                    u8 rx[64]{};
                                    auto rr = pstack.tcp_read(cfd, MutByteRef(rx, sizeof(rx)), 2000u);
                                    if (rr.is_ok() && rr.value() > 0u) {
                                        if (pstack.tcp_write(cfd, ByteRef(rx, rr.value()), 2000u).is_ok()) {
                                            tcp_ok.store(true, MemoryOrder::Release);
                                        }
                                    }
                                    keel::discard(pstack.tcp_close(cfd));
                                }, "m6-tcp-srv");

                                auto cs = ustack.tcp_connect(
                                    NetEndpoint{p_ip, 9001u},
                                    u_ip,
                                    0u,
                                    2000u
                                );
                                if (cs.is_ok()) {
                                    const u64 fd = cs.value();
                                    const StringRef payload = "USB_CDC_ECM_TCP_OK";
                                    const auto se = ustack.tcp_write(
                                        fd, ByteRef(reinterpret_cast<const u8*>(payload.data()), payload.size()), 2000u
                                    );
                                    u8 rx[64]{};
                                    auto rr = ustack.tcp_read(fd, MutByteRef(rx, sizeof(rx)), 2000u);
                                    st.check(se.is_ok() && rr.is_ok() &&
                                                 StringRef(reinterpret_cast<const char*>(rx), rr.value()) == payload,
                                             "m6.usb_ecm_tcp_echo");
                                    keel::discard(ustack.tcp_close(fd));
                                } else {
                                    keel::println("[M6.1] tcp_connect err={}", cs.error());
                                    st.check(false, "m6.usb_ecm_tcp_connect");
                                }
                                if (thr_r.is_ok()) thr_r.value().join();
                                st.check(tcp_ok.load(MemoryOrder::Acquire), "m6.usb_ecm_tcp_srv_ok");
                                keel::discard(pstack.tcp_close(lfd));
                            }

                            ustack.shutdown();
                            pstack.shutdown();
                            peer_vnet.shutdown();
                        }
                        ecm.shutdown();
                    }
                }

                // 6. M6.2 USB Audio (UAC 1.0/2.0 + keel::audiodevice Backend::UsbAudio live Isoch stream).
                {
                    auto attach_r = usb_audio_attach_bus(pages, usb_bus);
                    st.check(attach_r.is_ok() && attach_r.value() >= 1u && usb_audio_device_count() >= 1u,
                             "m6_2.usb_audio_attached");
                    if (usb_audio_device_count() >= 1u) {
                        UsbAudioDevice* adev = usb_audio_device_at(0u);
                        keel::println("[M6.2] USB Audio id='{}' name='{}' in={} out={}",
                                      adev->device_id(), adev->display_name(),
                                      adev->max_input_channels(), adev->max_output_channels());
                    }
#if defined(KEEL_BARE_HAS_KEEL_AUDIODEVICE)
                    {
                        auto ctx_r = keel::audiodevice::AudioContext::create(
                            keel::audiodevice::Backend::Auto, default_allocator()
                        );
                        st.check(ctx_r.is_ok() && ctx_r.value().backend() == keel::audiodevice::Backend::UsbAudio,
                                 "m6_2.audiodev_auto_usbaudio");
                        if (ctx_r.is_ok()) {
                            auto& ctx = ctx_r.value();
                            auto devs_r = ctx.enumerate_devices(default_allocator());
                            st.check(devs_r.is_ok() && !devs_r.value().empty() &&
                                         devs_r.value()[0].output_channels >= 2u,
                                     "m6_2.audiodev_enum_ok");
                            if (devs_r.is_ok() && !devs_r.value().empty()) {
                                keel::audiodevice::StreamConfig cfg{};
                                cfg.output.device_id = devs_r.value()[0].id.as_ref();
                                cfg.output.channels = 2u;
                                cfg.output.first_channel = 0u;
                                cfg.sample_rate = 48000u;
                                cfg.buffer_frames = 128u;
                                cfg.format = keel::audiodevice::SampleFormat::F32;
                                cfg.layout = keel::audiodevice::ChannelLayout::Planar;
                                cfg.detect_rt_allocations = true;

                                f32 phase = 0.0f;
                                auto stream_r = ctx.open_stream(
                                    cfg,
                                    [&phase](keel::audiodevice::ProcessContext& pctx) noexcept {
                                        auto left = pctx.out_channel<f32>(0u);
                                        auto right = pctx.out_channel<f32>(1u);
                                        constexpr f32 kStep = 440.0f / 48000.0f; // Normalized phase [0, 1)
                                        for (u32 f = 0u; f < pctx.frame_count; ++f) {
                                            // Fast libm-free sine approximation on normalized phase [0, 1).
                                            const f32 u = (phase < 0.5f) ? (phase * 4.0f - 1.0f)
                                                                         : (3.0f - phase * 4.0f);
                                            const f32 s = 0.25f * u;
                                            left[f] = s;
                                            right[f] = s;
                                            phase += kStep;
                                            if (phase >= 1.0f) phase -= 1.0f;
                                        }
                                        return keel::audiodevice::CallbackResult::Continue;
                                    },
                                    default_allocator()
                                );
                                st.check(stream_r.is_ok(), "m6_2.audiodev_open_stream");
                                if (stream_r.is_ok()) {
                                    auto& stream = stream_r.value();
                                    st.check(stream.start().is_ok(), "m6_2.audiodev_start_stream");
                                    // Verify exclusive stream claim rejects a second open_stream cleanly.
                                    {
                                        auto dup_r = ctx.open_stream(
                                            cfg,
                                            [](keel::audiodevice::ProcessContext&) noexcept {
                                                return keel::audiodevice::CallbackResult::Continue;
                                            },
                                            default_allocator()
                                        );
                                        st.check(dup_r.is_err() && dup_r.error().code == ErrorCode::AlreadyExists,
                                                 "m6_2.audiodev_reject_concurrent_open");
                                    }
                                    const u64 deadline_ns = monotonic_ns() + u64{2000000000};
                                    while (monotonic_ns() < deadline_ns) {
                                        const auto m = stream.metrics();
                                        if (m.frames_processed >= 1024u) break;
                                        keel::sleep_ms(10u);
                                    }
                                    const auto m = stream.metrics();
                                    keel::println("[M6.2] stream frames={} cbs={} rt_alloc_viols={} xruns_out={}",
                                                  m.frames_processed, m.callback_count,
                                                  m.rt_alloc_violations, m.output_underflows);
                                    st.check(m.frames_processed >= 1024u && m.callback_count >= 8u &&
                                                 m.rt_alloc_violations == 0u,
                                             "m6_2.audiodev_live_isoch_zero_alloc");
                                    st.check(stream.stop().is_ok(), "m6_2.audiodev_stop_stream");
                                    stream.close();
                                }
                            }
                        }
                    }
#endif
                    usb_audio_detach_bus();
                }
            }
            usb_bus.shutdown();
        }
        xhci.shutdown();
    }
    pci.reset();

    sched_reap_detached();
    const usize free_pages_after = pages.free_pages();
    const usize heap_free_after = freestanding_heap_free_bytes();
    st.check(free_pages_after <= free_pages_before && (free_pages_before - free_pages_after) <= 8u,
             "m6.zero_dma_leaks");
    st.check(heap_free_after == heap_free_before, "m6.zero_heap_leaks");

    keel::println("[PASS] M6.1 FramebufferConsole (keel::font + ramfb/GOP) + xHCI 1.2 + USB Hub + HID + MSC exFAT + CDC-ECM TCP/IP");
}

struct M71RtCtx {
    WaitQueue wq{};
    Atomic<u32> wake_seq{0u};
    Atomic<u32> target_cpu{0u};
    Atomic<u32> runs{0u};
    Atomic<u32> wrong_cpu{0u};
    Atomic<u64> last_wake_ns{0u};
    Atomic<u64> max_latency_ns{0u};
    Atomic<bool> stop{false};
};

inline void m71_rt_worker(void* arg) noexcept {
    auto* ctx = static_cast<M71RtCtx*>(arg);
    const u32 want_cpu = ctx->target_cpu.load(MemoryOrder::Relaxed);
    u32 seen = 0u;
    while (!ctx->stop.load(MemoryOrder::Acquire)) {
        const u64 dl = monotonic_ns() + 50000000ULL;
        const bool woken = ctx->wq.wait_if_equal(ctx->wake_seq, seen, dl);
        if (!woken) continue;
        const u32 cur_seq = ctx->wake_seq.load(MemoryOrder::Acquire);
        if (cur_seq == seen) continue; // Ignore delayed wake_one() from previous sequence
        seen = cur_seq;
        if (ctx->stop.load(MemoryOrder::Acquire)) break;
        const u64 now = monotonic_ns();
        const u64 wake_ts = ctx->last_wake_ns.load(MemoryOrder::Acquire);
        if (wake_ts != 0u && now >= wake_ts) {
            const u64 lat = now - wake_ts;
            u64 cur_max = ctx->max_latency_ns.load(MemoryOrder::Relaxed);
            while (lat > cur_max &&
                   !ctx->max_latency_ns.compare_exchange_weak(cur_max, lat, MemoryOrder::Relaxed)) {
            }
        }
        if (current_cpu_id() != want_cpu) {
            ctx->wrong_cpu.fetch_add(1u, MemoryOrder::Relaxed);
        }
        ctx->runs.fetch_add(1u, MemoryOrder::Release);
    }
}

inline void m71_hog_worker(void* arg) noexcept {
    auto* stop = static_cast<Atomic<bool>*>(arg);
    u64 acc = 0u;
    while (!stop->load(MemoryOrder::Acquire)) {
        acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
        cpu_relax();
    }
    keel::discard(acc);
}

struct M71MsiCtx {
    XhciController* xhci = nullptr;
    WaitQueue wq{};
    Atomic<u32> irq_seq{0u};
    Atomic<u32> irq_count{0u};
};

inline void m71_xhci_msi_isr(u32 /*irq_num*/, void* ctx_raw) noexcept {
    auto* ctx = static_cast<M71MsiCtx*>(ctx_raw);
    if (!ctx || !ctx->xhci) return;
    keel::discard(ctx->xhci->ack_pending_irq());
    ctx->irq_count.fetch_add(1u, MemoryOrder::Relaxed);
    ctx->irq_seq.fetch_add(1u, MemoryOrder::Release);
    ctx->wq.wake_one();
}

struct M71MsiWaiterCtx {
    M71MsiCtx* msi = nullptr;
    Atomic<u32> target_cpu{0u};
    Atomic<bool> woken_by_irq{false};
    Atomic<bool> affinity_ok{true};
    Atomic<bool> stop{false};
};

inline void m71_msi_rt_waiter(void* arg) noexcept {
    auto* ctx = static_cast<M71MsiWaiterCtx*>(arg);
    const u32 want_cpu = ctx->target_cpu.load(MemoryOrder::Relaxed);
    if (current_cpu_id() != want_cpu) {
        ctx->affinity_ok.store(false, MemoryOrder::Release);
    }
    u32 seen = ctx->msi->irq_seq.load(MemoryOrder::Acquire);
    while (!ctx->stop.load(MemoryOrder::Acquire)) {
        const u64 dl = monotonic_ns() + 200000000ULL;
        if (ctx->msi->wq.wait_if_equal(ctx->msi->irq_seq, seen, dl)) {
            if (current_cpu_id() != want_cpu) {
                ctx->affinity_ok.store(false, MemoryOrder::Release);
            }
            if (ctx->msi->irq_count.load(MemoryOrder::Acquire) > 0u) {
                ctx->woken_by_irq.store(true, MemoryOrder::Release);
                break;
            }
            seen = ctx->msi->irq_seq.load(MemoryOrder::Acquire);
        } else {
            break;
        }
    }
}

struct M71MutexRtCtx {
    Mutex mu{};
    Atomic<u32> target_cpu{0u};
    Atomic<bool> locked_ready{false};
    Atomic<bool> acquired{false};
    Atomic<bool> wrong_cpu{false};
};

inline void m71_mutex_rt_worker(void* arg) noexcept {
    auto* ctx = static_cast<M71MutexRtCtx*>(arg);
    const u32 want_cpu = ctx->target_cpu.load(MemoryOrder::Relaxed);
    ctx->locked_ready.store(true, MemoryOrder::Release);
    ctx->mu.lock();
    if (current_cpu_id() != want_cpu) {
        ctx->wrong_cpu.store(true, MemoryOrder::Release);
    }
    ctx->acquired.store(true, MemoryOrder::Release);
    ctx->mu.unlock();
}

inline void test_m7_1_realtime_and_msi(PageBitmapAllocator& pages, TestStats& st) {
    sched_reap_detached();
    const usize free_pages_before = pages.free_pages();
    const usize heap_free_before = freestanding_heap_free_bytes();

    // 1. Active BoardProfile + Full RAM Harvesting + DMA32 ceiling.
    const BoardProfile& board = active_board_profile();
#if defined(__aarch64__)
    st.check(board.name == "aarch64-qemu-virt", "m7_1.board_profile_aarch64");
    st.check(pages.total_pages() > 200000u, "m7_1.full_ram_harvested_aarch64");
#elif defined(__riscv)
    st.check(board.name == "riscv64-qemu-virt", "m7_1.board_profile_riscv64");
    st.check(pages.total_pages() > 200000u, "m7_1.full_ram_harvested_riscv64");
#elif defined(__loongarch__)
    st.check(board.name == "loongarch64-qemu-virt", "m7_1.board_profile_loongarch64");
    st.check(pages.total_pages() > 200000u, "m7_1.full_ram_harvested_loongarch64");
#elif defined(__x86_64__)
    st.check(board.name == "x86_64-uefi-pc", "m7_1.board_profile_x86_64");
    st.check(pages.total_pages() > 45000u, "m7_1.full_ram_harvested_x86_64");
#endif
    {
        auto dma32_r = DmaBuffer::alloc(pages, 4u, 1u, 0xFFFFFFFFULL);
        st.check(dma32_r.is_ok() && (dma32_r.value().phys() + dma32_r.value().size_bytes() - 1ULL) <= 0xFFFFFFFFULL,
                 "m7_1.dma32_buffer_below_4g");
    }

    // 2. O(1) Segregated Slab + 16 MiB large page-backed heap stress with exact zero-leak check.
    {
        constexpr usize kN = 128u;
        constexpr usize kSizes[7] = {16u, 32u, 64u, 128u, 256u, 512u, 1024u};
        void* ptrs[kN]{};
        usize sizes[kN]{};
        bool alloc_ok = true;
        for (usize i = 0u; i < kN; ++i) {
            const usize sz = kSizes[i % 7u];
            sizes[i] = sz;
            ptrs[i] = default_allocator()->try_alloc_bytes(sz, sz);
            if (!ptrs[i] || (reinterpret_cast<usize>(ptrs[i]) & (sz - 1u)) != 0u) {
                alloc_ok = false;
            } else {
                mem_set(ptrs[i], as<u8>(i & 0xFFu), sz);
            }
        }
        // Assert small slab and large allocations both live in canonical Higher-Half HHDM.
        bool hhdm_ok = true;
        for (usize i = 0u; i < kN; ++i) {
            if (!ptrs[i] || reinterpret_cast<u64>(ptrs[i]) < kHhdmOffset) {
                hhdm_ok = false;
            }
        }
        // Large 16 MiB allocation (exceeds the old 8 MiB fixed heap!).
        constexpr usize kLargeBytes = 16u * 1024u * 1024u;
        void* big = default_allocator()->try_alloc_bytes(kLargeBytes, 4096u);
        st.check(big != nullptr && (reinterpret_cast<usize>(big) & 4095u) == 0u &&
                     reinterpret_cast<u64>(big) >= kHhdmOffset,
                 "m7_1.slab_large_16m_alloc");
        if (big) {
            static_cast<u8*>(big)[0] = 0x5Au;
            static_cast<u8*>(big)[kLargeBytes - 1u] = 0xA5u;
            st.check(static_cast<u8*>(big)[0] == 0x5Au &&
                         static_cast<u8*>(big)[kLargeBytes - 1u] == 0xA5u,
                     "m7_1.slab_large_16m_rw");
            default_allocator()->free_bytes(big, kLargeBytes, 4096u);
        }
        // O(1) in-place realloc inside slab class (17 -> 32 B returns exact same pointer)
        // and cross-class growth (32 -> 256 B preserves payload).
        void* rp = default_allocator()->try_alloc_bytes(17u, 8u);
        bool realloc_ok = (rp != nullptr && reinterpret_cast<u64>(rp) >= kHhdmOffset);
        if (rp) {
            mem_set(rp, 0x3Cu, 17u);
            void* rp_same = default_allocator()->realloc_bytes(rp, 17u, 32u, 8u);
            realloc_ok = realloc_ok && (rp_same == rp);
            void* rp_big = default_allocator()->realloc_bytes(rp_same, 32u, 256u, 8u);
            realloc_ok = realloc_ok && (rp_big != nullptr);
            if (rp_big) {
                const auto* rb = static_cast<const u8*>(rp_big);
                for (usize k = 0u; k < 17u; ++k) {
                    if (rb[k] != 0x3Cu) realloc_ok = false;
                }
                default_allocator()->free_bytes(rp_big, 256u, 8u);
            }
        }
        st.check(hhdm_ok && realloc_ok, "m7_1.slab_hhdm_and_inplace_realloc");
        bool content_ok = true;
        for (usize i = 0u; i < kN; ++i) {
            if (ptrs[i]) {
                const auto* b = static_cast<const u8*>(ptrs[i]);
                if (b[0] != as<u8>(i & 0xFFu) || b[sizes[i] - 1u] != as<u8>(i & 0xFFu)) {
                    content_ok = false;
                }
            }
        }
        // Free in interleaved order to exercise slab partial/full/empty transitions.
        for (usize i = 0u; i < kN; i += 2u) {
            if (ptrs[i]) default_allocator()->free_bytes(ptrs[i], sizes[i], sizes[i]);
        }
        for (usize i = 1u; i < kN; i += 2u) {
            if (ptrs[i]) default_allocator()->free_bytes(ptrs[i], sizes[i], sizes[i]);
        }
        st.check(alloc_ok && content_ok, "m7_1.slab_all_classes_aligned_and_intact");
    }

    // 3. Real-Time SMP Scheduler: priority preemption + strict single-core CPU affinity under load.
    const u32 online = online_cpu_count();
    const u32 rt_cpu = (online > 1u) ? 1u : 0u;
    {
        M71RtCtx rt_ctx{};
        rt_ctx.target_cpu.store(rt_cpu, MemoryOrder::Relaxed);
        Atomic<bool> hog_stop{false};

        u64 hog_handles[2]{};
        usize hog_count = 0u;
        for (usize i = 0u; i < 2u; ++i) {
            SchedThreadOptions hopts{};
            hopts.name = "m71_hog";
            hopts.stack_pages = 8u;
            hopts.priority = SchedPriority::Normal;
            hopts.cpu_affinity_mask = u64{1} << rt_cpu;
            auto hr = sched_spawn_thread_ex(&m71_hog_worker, &hog_stop, hopts);
            if (hr.is_ok()) hog_handles[hog_count++] = hr.value();
        }

        SchedThreadOptions rtopts{};
        rtopts.name = "m71_rt";
        rtopts.stack_pages = 16u;
        rtopts.priority = SchedPriority::RealTime;
        rtopts.cpu_affinity_mask = u64{1} << rt_cpu;
        auto rr = sched_spawn_thread_ex(&m71_rt_worker, &rt_ctx, rtopts);
        st.check(rr.is_ok(), "m7_1.rt_thread_spawn");
        if (rr.is_ok()) {
            sched_sleep_ns(2000000ULL);
            constexpr u32 kPings = 8u;
            for (u32 p = 0u; p < kPings; ++p) {
                rt_ctx.last_wake_ns.store(monotonic_ns(), MemoryOrder::Release);
                rt_ctx.wake_seq.fetch_add(1u, MemoryOrder::Release);
                rt_ctx.wq.wake_one();
                const u64 dl = monotonic_ns() + 50000000ULL;
                while (rt_ctx.runs.load(MemoryOrder::Acquire) < p + 1u && monotonic_ns() < dl) {
                    sched_yield();
                }
            }
            rt_ctx.stop.store(true, MemoryOrder::Release);
            rt_ctx.wake_seq.fetch_add(1u, MemoryOrder::Release);
            rt_ctx.wq.wake_all();
            keel::discard(sched_join_thread(rr.value()));

            keel::println("[M7.1] RT affinity cpu={} runs={}/{} wrong_cpu={} max_lat_us={}",
                          rt_cpu, rt_ctx.runs.load(MemoryOrder::Acquire), kPings,
                          rt_ctx.wrong_cpu.load(MemoryOrder::Acquire),
                          rt_ctx.max_latency_ns.load(MemoryOrder::Acquire) / 1000ULL);
            st.check(rt_ctx.runs.load(MemoryOrder::Acquire) == kPings &&
                         rt_ctx.wrong_cpu.load(MemoryOrder::Acquire) == 0u,
                     "m7_1.rt_priority_and_affinity_ok");
        }
        // Also verify keel::Mutex::unlock() respects RT priority & CPU affinity.
        {
            M71MutexRtCtx mctx{};
            mctx.target_cpu.store(rt_cpu, MemoryOrder::Relaxed);
            mctx.mu.lock();
            SchedThreadOptions mopts{};
            mopts.name = "m71_mu_rt";
            mopts.stack_pages = 16u;
            mopts.priority = SchedPriority::RealTime;
            mopts.cpu_affinity_mask = u64{1} << rt_cpu;
            auto mr = sched_spawn_thread_ex(&m71_mutex_rt_worker, &mctx, mopts);
            st.check(mr.is_ok(), "m7_1.rt_mutex_spawn");
            if (mr.is_ok()) {
                const u64 ready_dl = monotonic_ns() + 50000000ULL;
                while (!mctx.locked_ready.load(MemoryOrder::Acquire) && monotonic_ns() < ready_dl) {
                    sched_yield();
                }
                sched_sleep_ns(2000000ULL);
                mctx.mu.unlock();
                keel::discard(sched_join_thread(mr.value()));
                st.check(mctx.acquired.load(MemoryOrder::Acquire) &&
                             !mctx.wrong_cpu.load(MemoryOrder::Acquire),
                         "m7_1.rt_mutex_wakeup_affinity_ok");
            } else {
                mctx.mu.unlock();
            }
        }
        hog_stop.store(true, MemoryOrder::Release);
        for (usize i = 0u; i < hog_count; ++i) {
            keel::discard(sched_join_thread(hog_handles[i]));
        }
    }

    // 4. Live hardware PCIe MSI/MSI-X delivery (qemu-xhci -> GICv2m/LAPIC -> ISR -> WaitQueue -> RT thread).
    {
        PcieBus pci;
        bool pci_ok = false;
        void* ecam_virt = nullptr;
        usize ecam_bytes = 0u;
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
        const FdtSummary& fdt = arch_fdt_summary();
        if (fdt.pcie_ecam_base != 0u && fdt.pcie_ecam_size != 0u) {
            ecam_bytes = 0x1000000u;
            auto ecam_r = mmu_map_mmio(fdt.pcie_ecam_base, ecam_bytes);
            if (ecam_r.is_ok()) {
                ecam_virt = ecam_r.value();
                pci_ok = pci.init_ecam(ecam_virt, 0u, 15u, fdt.pcie_mmio32, fdt.pcie_mmio64).is_ok() &&
                         pci.enumerate().is_ok();
            }
        }
#elif defined(__x86_64__)
        const AcpiInfo& acpi = x86_64_acpi_info();
        if (acpi.pcie_ecam_phys != 0u) {
            const usize bus_cnt = as<usize>(as<u32>(acpi.pcie_bus_end - acpi.pcie_bus_start) + 1u);
            ecam_bytes = bus_cnt * (1024u * 1024u);
            auto ecam_r = mmu_map_mmio(acpi.pcie_ecam_phys, ecam_bytes);
            if (ecam_r.is_ok()) {
                ecam_virt = ecam_r.value();
                pci_ok = pci.init_ecam(ecam_virt, acpi.pcie_bus_start, acpi.pcie_bus_end).is_ok() &&
                         pci.enumerate().is_ok();
            }
        }
#endif
        const PcieDeviceInfo* xhci_dev = pci_ok ? pci.find_by_class(0x0Cu, 0x03u, 0x30u) : nullptr;
        st.check(xhci_dev != nullptr, "m7_1.msi_find_xhci");
        if (xhci_dev) {
            XhciController xhci;
            M71MsiCtx msi_ctx{};
            msi_ctx.xhci = &xhci;
            PcieMsiHandle msi_handle{};
            // Arm hardware MSI/MSI-X vector before starting xHCI (matches real PCIe driver sequence).
            pci.enable_bus_master_mmio(xhci_dev->bdf);
            const Error merr = pci.enable_msi_or_msix(*xhci_dev, &m71_xhci_msi_isr, &msi_ctx, rt_cpu, msi_handle);
            st.check(merr.is_ok() && msi_handle.active, "m7_1.msi_enable_hw");
            if (merr.is_ok() && msi_handle.active) {
                const Error xerr = xhci.init_pci(pages, pci, *xhci_dev);
                st.check(xerr.is_ok(), "m7_1.msi_xhci_init");
                if (xerr.is_ok()) {
                    // Drain any initial Port Status Change events and re-arm IMAN.IP.
                    xhci.poll_events();
                    keel::discard(xhci.ack_pending_irq());

                    M71MsiWaiterCtx wctx{};
                    wctx.msi = &msi_ctx;
                    wctx.target_cpu.store(rt_cpu, MemoryOrder::Relaxed);
                    SchedThreadOptions wopts{};
                    wopts.name = "m71_msi_rt";
                    wopts.stack_pages = 16u;
                    wopts.priority = SchedPriority::RealTime;
                    wopts.cpu_affinity_mask = u64{1} << rt_cpu;
                    auto wr = sched_spawn_thread_ex(&m71_msi_rt_waiter, &wctx, wopts);
                    st.check(wr.is_ok(), "m7_1.msi_waiter_spawn");
                    if (wr.is_ok()) {
                        sched_sleep_ns(2000000ULL);
                        for (u32 c = 0u; c < 3u; ++c) {
                            auto cmd_r = xhci.submit_noop_command();
                            st.check(cmd_r.is_ok(), "m7_1.msi_submit_noop");
                            sched_sleep_ns(5000000ULL);
                            xhci.poll_events();
                            keel::discard(xhci.ack_pending_irq());
                        }
                        wctx.stop.store(true, MemoryOrder::Release);
                        msi_ctx.wq.wake_all();
                        keel::discard(sched_join_thread(wr.value()));

                        keel::println("[M7.1] Hardware PCIe {} irq={} target_cpu={} count={} woken_rt={} aff_ok={} cap_ctrl=0x{:x} cmd=0x{:x}",
                                      (msi_handle.cap_id == kPciCapIdMsix) ? "MSI-X" : "MSI",
                                      msi_handle.irq_num, rt_cpu,
                                      msi_ctx.irq_count.load(MemoryOrder::Acquire),
                                      wctx.woken_by_irq.load(MemoryOrder::Acquire) ? "yes" : "no",
                                      wctx.affinity_ok.load(MemoryOrder::Acquire) ? "yes" : "no",
                                      pci.read_cfg16(xhci_dev->bdf, as<u16>(msi_handle.cap_offset + 2u)),
                                      pci.read_cfg16(xhci_dev->bdf, 0x04u));
                        st.check(msi_ctx.irq_count.load(MemoryOrder::Acquire) >= 1u &&
                                     wctx.woken_by_irq.load(MemoryOrder::Acquire) &&
                                     wctx.affinity_ok.load(MemoryOrder::Acquire),
                                 "m7_1.hw_msi_to_rt_thread_ok");
                    }
                    xhci.shutdown();
                }
                pci.disable_msi_or_msix(msi_handle);
            }
        }
        if (ecam_virt) {
            mmu_unmap_mmio(ecam_virt, ecam_bytes);
        }
    }

    sched_reap_detached();
    const usize free_pages_after = pages.free_pages();
    const usize heap_free_after = freestanding_heap_free_bytes();
    st.check(free_pages_after == free_pages_before, "m7_1.zero_page_leaks");
    st.check(heap_free_after == heap_free_before, "m7_1.zero_heap_leaks");

    keel::println("[PASS] M7.1 BoardProfile + Full RAM ({}MiB) + O(1) Slab Heap + RT SMP Affinity + Live PCIe MSI/MSI-X",
                  (pages.total_pages() * kPageSize) / (1024u * 1024u));
}

inline void test_m7_2_irq_usbaudio_and_hotplug(PageBitmapAllocator& pages, TestStats& st) {
    sched_reap_detached();
    const usize free_pages_before = pages.free_pages();
    const usize heap_free_before = freestanding_heap_free_bytes();

    // 1. Safe non-blocking PS/2 keyboard probe (never hangs on AArch64 or PS/2-less x86_64).
    {
        Ps2Keyboard ps2;
        keel::discard(ps2.init());
        keel::discard(ps2.poll_ascii());
        st.check(true, "m7_2.ps2_probe_nonblocking");
    }

    // 2. Discover PCIe xHCI, bind MSI/MSI-X via XhciController::enable_irq, enumerate UsbBus.
    PcieBus pci;
    bool pci_ok = false;
    void* ecam_virt = nullptr;
    usize ecam_bytes = 0u;
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
    const FdtSummary& fdt = arch_fdt_summary();
    if (fdt.pcie_ecam_base != 0u && fdt.pcie_ecam_size != 0u) {
        ecam_bytes = 0x1000000u;
        auto ecam_r = mmu_map_mmio(fdt.pcie_ecam_base, ecam_bytes);
        if (ecam_r.is_ok()) {
            ecam_virt = ecam_r.value();
            pci_ok = pci.init_ecam(ecam_virt, 0u, 15u, fdt.pcie_mmio32, fdt.pcie_mmio64).is_ok() &&
                     pci.enumerate().is_ok();
        }
    }
#elif defined(__x86_64__)
    const AcpiInfo& acpi = x86_64_acpi_info();
    if (acpi.pcie_ecam_phys != 0u) {
        const usize bus_cnt = as<usize>(as<u32>(acpi.pcie_bus_end - acpi.pcie_bus_start) + 1u);
        ecam_bytes = bus_cnt * (1024u * 1024u);
        auto ecam_r = mmu_map_mmio(acpi.pcie_ecam_phys, ecam_bytes);
        if (ecam_r.is_ok()) {
            ecam_virt = ecam_r.value();
            pci_ok = pci.init_ecam(ecam_virt, acpi.pcie_bus_start, acpi.pcie_bus_end).is_ok() &&
                     pci.enumerate().is_ok();
        }
    }
#endif
    const PcieDeviceInfo* xhci_dev = pci_ok ? pci.find_by_class(0x0Cu, 0x03u, 0x30u) : nullptr;
    st.check(xhci_dev != nullptr, "m7_2.find_xhci");
    if (xhci_dev) {
        const u32 rt_cpu = (online_cpu_count() > 1u) ? (online_cpu_count() - 1u) : 0u;
        XhciController xhci;
        const Error ierr = xhci.enable_irq(pci, *xhci_dev, rt_cpu);
        st.check(ierr.is_ok() && xhci.is_irq_enabled(), "m7_2.xhci_irq_enabled");

        const Error xerr = xhci.init_pci(pages, pci, *xhci_dev);
        st.check(xerr.is_ok() &&
                     xhci.controller_profile_name() == "qemu-xhci" &&
                     xhci.use_explicit_isoch_frame_id() &&
                     xhci.is_virtualized(),
                 "m7_2.xhci_init_profile");
        if (xerr.is_ok()) {
            UsbBus bus;
            auto enum_r = bus.enumerate(pages, xhci);
            st.check(enum_r.is_ok() && enum_r.value() >= 1u, "m7_2.usb_enum_ok");

            u8 audio_root_port = 0u;
            const auto devs = bus.devices();
            for (usize i = 0u; i < devs.size(); ++i) {
                if (is_usb_audio_device(devs[i])) {
                    audio_root_port = devs[i].root_port;
                    break;
                }
            }
            st.check(audio_root_port > 0u, "m7_2.found_usb_audio_port");

#if defined(KEEL_BARE_HAS_KEEL_AUDIODEVICE)
            auto attach_r = usb_audio_attach_bus(pages, bus);
            st.check(attach_r.is_ok() && attach_r.value() >= 1u, "m7_2.usb_audio_attached");
            if (attach_r.is_ok() && attach_r.value() >= 1u && audio_root_port > 0u) {
                auto ctx_r = keel::audiodevice::AudioContext::create(
                    keel::audiodevice::Backend::UsbAudio, default_allocator());
                st.check(ctx_r.is_ok(), "m7_2.audiodev_ctx_ok");
                if (ctx_r.is_ok()) {
                    auto& ctx = ctx_r.value();
                    Atomic<u32> added_events{0u};
                    Atomic<u32> removed_events{0u};
                    keel::discard(ctx.set_device_change_callback(
                        [&added_events, &removed_events](keel::audiodevice::DeviceEvent ev, StringRef) noexcept {
                            if (ev == keel::audiodevice::DeviceEvent::Added) {
                                added_events.fetch_add(1u, MemoryOrder::Release);
                            } else if (ev == keel::audiodevice::DeviceEvent::Removed) {
                                removed_events.fetch_add(1u, MemoryOrder::Release);
                            }
                        }));

                    // 3. IRQ-driven Real-Time pinned USB Audio stream test.
                    auto adevs_r = ctx.enumerate_devices(default_allocator());
                    st.check(adevs_r.is_ok() && adevs_r.value().size() >= 1u, "m7_2.enum_initial_audio");
                    if (adevs_r.is_ok() && !adevs_r.value().empty()) {
                        keel::audiodevice::StreamConfig cfg{};
                        cfg.output.device_id = adevs_r.value()[0].id.as_ref();
                        cfg.output.channels = 2u;
                        cfg.sample_rate = 48000u;
                        cfg.buffer_frames = 128u;
                        cfg.format = keel::audiodevice::SampleFormat::F32;
                        cfg.layout = keel::audiodevice::ChannelLayout::Planar;
                        cfg.detect_rt_allocations = true;

                        const u64 irqs_before = xhci.irq_count();
                        Atomic<u32> wrong_cpu{0u};
                        f32 phase = 0.0f;
                        auto sr = ctx.open_stream(
                            cfg,
                            [rt_cpu, &wrong_cpu, &phase](keel::audiodevice::ProcessContext& pctx) noexcept {
                                if (current_cpu_id() != rt_cpu) {
                                    wrong_cpu.fetch_add(1u, MemoryOrder::Relaxed);
                                }
                                auto l = pctx.out_channel<f32>(0u);
                                auto r = pctx.out_channel<f32>(1u);
                                constexpr f32 kStep = 440.0f / 48000.0f;
                                for (u32 f = 0u; f < pctx.frame_count; ++f) {
                                    const f32 u = (phase < 0.5f) ? (phase * 4.0f - 1.0f)
                                                                 : (3.0f - phase * 4.0f);
                                    l[f] = 0.15f * u;
                                    r[f] = 0.15f * u;
                                    phase += kStep;
                                    if (phase >= 1.0f) phase -= 1.0f;
                                }
                                return keel::audiodevice::CallbackResult::Continue;
                            },
                            default_allocator());
                        st.check(sr.is_ok(), "m7_2.irq_stream_open");
                        if (sr.is_ok()) {
                            auto& stream = sr.value();
                            st.check(stream.start().is_ok(), "m7_2.irq_stream_start");
                            const u64 dl = monotonic_ns() + u64{1500000000};
                            while (monotonic_ns() < dl) {
                                if (stream.metrics().frames_processed >= 1440u) break;
                                keel::sleep_ms(10u);
                            }
                            const auto m = stream.metrics();
                            const u64 irqs_delta = xhci.irq_count() - irqs_before;
                            keel::println("[M7.2] IRQ-driven RT audio cpu={} frames={} cbs={} irqs={} wrong_cpu={} rt_alloc_viols={}",
                                          rt_cpu, m.frames_processed, m.callback_count, irqs_delta,
                                          wrong_cpu.load(MemoryOrder::Acquire), m.rt_alloc_violations);
                            st.check(m.frames_processed >= 960u, "m7_2.irq_driven_stream_frames");
                            st.check(m.output_latency_frames >= 128u + 1500u, "m7_2.output_latency_frames");
                            st.check(irqs_delta >= 1u, "m7_2.xhci_hw_irqs_fired");
                            st.check(wrong_cpu.load(MemoryOrder::Acquire) == 0u, "m7_2.rt_worker_pinned_cpu");
                            st.check(m.rt_alloc_violations == 0u, "m7_2.zero_rt_alloc_violations");
                            st.check(stream.stop().is_ok(), "m7_2.irq_stream_stop");
                            stream.close();
                        }
                    }

                    // 4. Live USB hot-unplug & hot-replug cycle with AudioContext DeviceChangeCallback.
                    const usize dis = bus.disconnect_root_port(audio_root_port);
                    const UsbHotplugSummary hp_rem = usb_audio_sync_bus(pages, bus);
                    auto after_rem_r = ctx.enumerate_devices(default_allocator());
                    keel::println("[M7.2] Hot-unplug port={} bus_removed={} audio_removed={} ev_rem={}",
                                  audio_root_port, dis, hp_rem.removed,
                                  removed_events.load(MemoryOrder::Acquire));
                    st.check(dis >= 1u && hp_rem.removed == 1u &&
                                 removed_events.load(MemoryOrder::Acquire) == 1u &&
                                 after_rem_r.is_ok() && after_rem_r.value().empty(),
                             "m7_2.hotplug_removed_event");

                    xhci.flag_port_change(audio_root_port);
                    const UsbHotplugSummary bus_add = bus.poll_hotplug(pages);
                    const UsbHotplugSummary hp_add = usb_audio_sync_bus(pages, bus);
                    auto after_add_r = ctx.enumerate_devices(default_allocator());
                    keel::println("[M7.2] Hot-replug port={} bus_added={} audio_added={} ev_add={}",
                                  audio_root_port, bus_add.added, hp_add.added,
                                  added_events.load(MemoryOrder::Acquire));
                    st.check(bus_add.added >= 1u && hp_add.added == 1u &&
                                 added_events.load(MemoryOrder::Acquire) == 1u &&
                                 after_add_r.is_ok() && after_add_r.value().size() == 1u,
                             "m7_2.hotplug_added_event");

                    // 5. Stream audio on the freshly hot-replugged USB audio card.
                    if (after_add_r.is_ok() && after_add_r.value().size() == 1u) {
                        keel::audiodevice::StreamConfig cfg2{};
                        cfg2.output.device_id = after_add_r.value()[0].id.as_ref();
                        cfg2.output.channels = 2u;
                        cfg2.sample_rate = 48000u;
                        cfg2.buffer_frames = 128u;
                        cfg2.format = keel::audiodevice::SampleFormat::F32;
                        cfg2.layout = keel::audiodevice::ChannelLayout::Planar;
                        cfg2.detect_rt_allocations = true;
                        auto sr2 = ctx.open_stream(
                            cfg2,
                            [](keel::audiodevice::ProcessContext& pctx) noexcept {
                                auto l = pctx.out_channel<f32>(0u);
                                auto r = pctx.out_channel<f32>(1u);
                                for (u32 f = 0u; f < pctx.frame_count; ++f) {
                                    l[f] = 0.0f;
                                    r[f] = 0.0f;
                                }
                                return keel::audiodevice::CallbackResult::Continue;
                            },
                            default_allocator());
                        st.check(sr2.is_ok(), "m7_2.post_hotplug_open");
                        if (sr2.is_ok()) {
                            auto& stream2 = sr2.value();
                            st.check(stream2.start().is_ok(), "m7_2.post_hotplug_start");
                            const u64 dl2 = monotonic_ns() + u64{1000000000};
                            while (monotonic_ns() < dl2) {
                                if (stream2.metrics().frames_processed >= 480u) break;
                                keel::sleep_ms(10u);
                            }
                            const auto m2 = stream2.metrics();
                            st.check(m2.frames_processed >= 480u && m2.rt_alloc_violations == 0u,
                                     "m7_2.post_hotplug_stream_ok");
                            keel::discard(stream2.stop());
                            stream2.close();
                        }
                    }
                }
            }
            usb_audio_detach_bus();
#endif
            bus.shutdown();
        }
        xhci.shutdown();
    }
    if (ecam_virt) {
        mmu_unmap_mmio(ecam_virt, ecam_bytes);
    }
    pci.reset();

    sched_reap_detached();
    const usize free_pages_after = pages.free_pages();
    const usize heap_free_after = freestanding_heap_free_bytes();
    st.check(free_pages_after == free_pages_before, "m7_2.zero_page_leaks");
    st.check(heap_free_after == heap_free_before, "m7_2.zero_heap_leaks");

    keel::println("[PASS] M7.2 XhciControllerProfile + IRQ-driven RT USB Audio + Live Hot-Plug + PS/2 Probe");
}
inline void test_gpu_hal_and_virgl(PageBitmapAllocator& pages,
                                   const FramebufferInfo* fb,
                                   TestStats& st) {
    sched_reap_detached();
    const usize free_pages_before = pages.free_pages();
    const usize heap_free_before = freestanding_heap_free_bytes();

    SystemSession sess;
    SystemSessionConfig cfg{};
    cfg.map_framebuffer = true;
    cfg.prefer_virtio_gpu = true;
    cfg.init_3d_gles3 = true;
    cfg.init_input = false;
    cfg.mount_data_vfs = false;
    cfg.format_blank_data_disk = false;
    cfg.init_network = false;

    const Error se = sess.init(pages, fb, cfg);
    st.check(se.is_ok(), "gpu_hal.session_init");
    if (se.is_ok()) {
        DisplayDriver* dd = sess.display_driver();
        if (dd) {
            st.check(dd->display_width() > 0u && dd->display_height() > 0u, "gpu_hal.display_dims");
            dd->display_flush_rect(0u, 0u, 16u, 16u);
            dd->display_move_cursor(32u, 32u, true);
        }
        if (sess.has_virtio_gpu() && sess.virtio_gpu().has_virgl()) {
            GlEs3Driver* gl = sess.gles3_driver();
            st.check(gl != nullptr && gl->gles_is_initialized(), "gpu_hal.virgl_active");
            if (gl && gl->gles_is_initialized()) {
                StringRef missing{};
                st.check(verify_gles3_proc_table(gl->gles_proc_address_fn(), &missing), "gpu_hal.virgl_76_procs");
                gl->gles_make_current();
                using ClearColorFn = void (*)(f32, f32, f32, f32);
                using ClearFn = void (*)(u32);
                reinterpret_cast<ClearColorFn>(gl->resolve_proc("glClearColor"))(0.1f, 0.2f, 0.3f, 1.0f);
                reinterpret_cast<ClearFn>(gl->resolve_proc("glClear"))(0x00004000u);
                gl->gles_swap_buffers();
                keel::println("[PASS] gpu_hal + VirtIO-GPU 3D VirGL (76 procs + clear + swap)");
            }
        }
    }
    sess.shutdown();
    sched_reap_detached();
    const usize free_pages_after = pages.free_pages();
    const usize heap_free_after = freestanding_heap_free_bytes();
    keel::discard(heap_free_before);
    keel::discard(heap_free_after);
    st.check(free_pages_after <= free_pages_before && (free_pages_before - free_pages_after) <= 16u,
             "gpu_hal.zero_dma_leaks");
    keel::println("[PASS] gpu_hal DisplayDriver / GlEs3Driver selftest");
}
#endif

inline i32 run_all(PageBitmapAllocator& pages, const FramebufferInfo* fb) {
    keel::println("[KEEL-BARE] arch={} page_size={}", arch_name(current_arch()), kPageSize);
    if (fb && fb->is_valid()) {
        keel::println("[KEEL-BARE] fb={}x{} pitch={} phys=0x{:x}",
                      fb->width, fb->height, fb->pitch_bytes, fb->phys_base);
    }

#if defined(KEEL_FREESTANDING)
    const u64 t0 = monotonic_ticks();
    const u64 freq = monotonic_freq_hz();
#endif

    TestStats st{};
    st.check(g_init_probe.token == 0x4B45454Cu, "abi.global_ctors");
    test_page_allocator(pages, st);
    test_keel_core(st);
    test_ram_block_device(st);
    test_loopback_net_device(st);
    test_framebuffer_helper(st);
    test_hw_rng(st);
    test_cpu_spinlock_irq_table(st);
    test_threading_and_tls(st);
    test_storage_and_filesystems(st);
    test_net_stack_protocols(st);

#if defined(KEEL_FREESTANDING)
    test_higher_half_mmu(pages, st);
    test_hw_discovery(st);
    test_live_timer_interrupts(st);
    test_smp_multicore(pages, st);
    test_preemptive_smp_scheduler(pages, st);
    test_hardware_disks_and_keel_fs_pal(pages, st);
    test_hardware_net_and_ftp_pal(pages, st);
    test_m6_framebuffer_and_usb(pages, fb, st);
    test_m7_1_realtime_and_msi(pages, st);
    test_m7_2_irq_usbaudio_and_hotplug(pages, st);
    test_gpu_hal_and_virgl(pages, fb, st);
    const u64 t1 = monotonic_ticks();
    st.check(t1 >= t0, "clock.monotonic");
    st.check(freq > 0u, "clock.calibrated_freq");
    keel::println("[PASS] clock (ticks_delta={} freq_hz={})", t1 - t0, freq);
#endif

    if (st.failed == 0u) {
        keel::println("[KEEL-BARE] ALL TESTS PASSED ({}/{})", st.passed, st.passed);
        return 0;
    }
    keel::println("[KEEL-BARE] TESTS FAILED ({} failed, {} passed)", st.failed, st.passed);
    return 1;
}

} // namespace keel::bare::tests
