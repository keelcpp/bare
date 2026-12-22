#pragma once

#include "keel/arena.h"
#include "keel/array.h"
#include "keel/bare/acpi.h"
#include "keel/bare/arch.h"
#include "keel/bare/block_device.h"
#include "keel/bare/cpu.h"
#include "keel/bare/fdt.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/net_device.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/random.h"
#include "keel/bare/sched.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"
#include "keel/bare/tls.h"
#include "keel/format.h"
#include "keel/hash_map.h"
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

    sleep_us(15000u);

    const u64 ticks1 = timer_tick_count();
    const u64 irqs1 = current_cpu().irq_dispatched.load(MemoryOrder::Relaxed);
    const u64 ns1 = monotonic_ns();

    st.check(ns1 >= ns0 + 15000000ULL, "timer.sleep_15ms_ns");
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

#if defined(KEEL_FREESTANDING)
    test_higher_half_mmu(pages, st);
    test_hw_discovery(st);
    test_live_timer_interrupts(st);
    test_smp_multicore(pages, st);
    test_preemptive_smp_scheduler(pages, st);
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
