#pragma once

#include "keel/arena.h"
#include "keel/array.h"
#include "keel/bare/arch.h"
#include "keel/bare/block_device.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/net_device.h"
#include "keel/bare/page_alloc.h"
#include "keel/format.h"
#include "keel/hash_map.h"
#include "keel/number.h"
#include "keel/string.h"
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

#if defined(KEEL_FREESTANDING)
    const u64 t1 = monotonic_ticks();
    st.check(t1 >= t0, "clock.monotonic");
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
