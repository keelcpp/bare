#include "keel/bare/user_sdk.h"
#include "keel/core.h"

namespace {

// Private per-process global variable at identical kUserPieBase-relative VA across concurrent processes.
keel::u64 g_private_counter = 100u;

[[nodiscard]] bool str_eq(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    keel::usize i = 0u;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) return false;
        ++i;
    }
    return a[i] == b[i];
}

[[nodiscard]] keel::usize cstr_len(const char* s) noexcept {
    keel::usize n = 0u;
    if (!s) return 0u;
    while (s[n] != '\0') ++n;
    return n;
}

void write_stdout(const char* s) noexcept {
    keel::discard(keel::user::sys_write(keel::bare::kSysHandleStdout, s, cstr_len(s)));
}

void write_le32(keel::u8* p, keel::u32 v) noexcept {
    p[0] = keel::as<keel::u8>(v & 0xFFu);
    p[1] = keel::as<keel::u8>((v >> 8u) & 0xFFu);
    p[2] = keel::as<keel::u8>((v >> 16u) & 0xFFu);
    p[3] = keel::as<keel::u8>((v >> 24u) & 0xFFu);
}

void write_le16(keel::u8* p, keel::u16 v) noexcept {
    p[0] = keel::as<keel::u8>(v & 0xFFu);
    p[1] = keel::as<keel::u8>((v >> 8u) & 0xFFu);
}

[[nodiscard]] keel::u32 read_le32(const keel::u8* p) noexcept {
    return keel::as<keel::u32>(p[0]) |
           (keel::as<keel::u32>(p[1]) << 8u) |
           (keel::as<keel::u32>(p[2]) << 16u) |
           (keel::as<keel::u32>(p[3]) << 24u);
}

keel::i32 run_full_test() noexcept {
    using namespace keel;
    using namespace keel::bare;
    using namespace keel::user;

    if (sys_getpid() == 0u || sys_monotonic_ns() == 0u) return 1;

    // 1. Read stdin and echo to stdout.
    char in_buf[64]{};
    const i64 n_in = sys_read(kSysHandleStdin, in_buf, sizeof(in_buf));
    if (n_in <= 0) return 2;
    write_stdout("USER_OK:");
    keel::discard(sys_write(kSysHandleStdout, in_buf, as<usize>(n_in)));
    write_stdout("\n");

    // 2. Write & verify file on NVMe exFAT via capability handle.
    static constexpr char kPath[] = "/data/user_out.txt";
    static constexpr char kPayload[] = "hello-from-ring3-el0";
    const i64 fh = sys_fs_open(kPath, sizeof(kPath) - 1u, kSysOpenWrite | kSysOpenCreate | kSysOpenTrunc);
    if (fh < 3) return 3;
    const i64 nw = sys_write(as<u64>(fh), kPayload, sizeof(kPayload) - 1u);
    keel::discard(sys_close(as<u64>(fh)));
    if (nw != as<i64>(sizeof(kPayload) - 1u)) return 4;

    const i64 fr = sys_fs_open(kPath, sizeof(kPath) - 1u, kSysOpenRead);
    if (fr < 3) return 5;
    char rb[32]{};
    const i64 nr = sys_read(as<u64>(fr), rb, sizeof(rb));
    keel::discard(sys_close(as<u64>(fr)));
    if (nr != as<i64>(sizeof(kPayload) - 1u)) return 6;
    for (usize i = 0u; i < sizeof(kPayload) - 1u; ++i) {
        if (rb[i] != kPayload[i]) return 7;
    }

    // 3. Anonymous VM alloc/free with W^X check (W+X must be rejected).
    if (sys_vm_alloc(1u, kSysProtRead | kSysProtWrite | kSysProtExec) >= 0) return 8;
    const i64 va_r = sys_vm_alloc(2u, kSysProtRead | kSysProtWrite);
    if (va_r <= 0) return 9;
    auto* vm_ptr = reinterpret_cast<volatile u32*>(as<usize>(va_r));
    vm_ptr[0] = 0x12345678u;
    vm_ptr[1024] = 0x87654321u;
    if (vm_ptr[0] != 0x12345678u || vm_ptr[1024] != 0x87654321u) return 10;
    if (sys_vm_free(reinterpret_cast<void*>(as<usize>(va_r)), 2u) != 0) return 11;

    // 4. Zero-copy named Shared Memory mapping ("m5_shm").
    static constexpr char kShmName[] = "m5_shm";
    const i64 sh = sys_shm_create_or_open(kShmName, sizeof(kShmName) - 1u, 4096u, false);
    if (sh < 3) return 12;
    const i64 shm_va = sys_shm_map(as<u64>(sh), true);
    if (shm_va <= 0) return 13;
    auto* shm_u32 = reinterpret_cast<volatile u32*>(as<usize>(shm_va));
    if (shm_u32[0] != 0xCAFEBABEu) return 14;
    shm_u32[1] = 0xB007C0DEu;
    if (sys_shm_unmap(reinterpret_cast<void*>(as<usize>(shm_va))) != 0) return 15;
    keel::discard(sys_close(as<u64>(sh)));

    // 5. Bidirectional framed IPC ('KIPC' header) over named channel ("m5_chan").
    static constexpr char kChanName[] = "m5_chan";
    const i64 ch = sys_chan_create_or_open(kChanName, sizeof(kChanName) - 1u, false);
    if (ch < 3) return 16;
    u8 rx_frame[64]{};
    const i64 rx_len = sys_chan_recv(as<u64>(ch), rx_frame, sizeof(rx_frame), 3000000000ULL);
    if (rx_len != 20 || read_le32(rx_frame) != 0x4350494Bu) return 17;
    u8 tx_frame[20]{};
    write_le32(tx_frame + 0u, 0x4350494Bu); // 'KIPC'
    write_le16(tx_frame + 4u, 1u);
    write_le16(tx_frame + 6u, 2u);
    write_le32(tx_frame + 8u, read_le32(rx_frame + 8u));
    write_le32(tx_frame + 12u, 4u);
    write_le32(tx_frame + 16u, read_le32(rx_frame + 16u) + 1u);
    if (sys_chan_send(as<u64>(ch), tx_frame, sizeof(tx_frame), 2000000000ULL) != 0) return 18;
    keel::discard(sys_close(as<u64>(ch)));

    // 6. Hardware RNG syscall.
    u8 rnd[16]{};
    if (sys_random_bytes(rnd, sizeof(rnd)) != 16) return 19;

    // 7. copy_from_user / copy_to_user exception-fixup hardening probes (MUST return < 0, never panic kernel).
    if (sys_write(kSysHandleStdout, nullptr, 4u) >= 0) return 20;
    if (sys_write(kSysHandleStdout, reinterpret_cast<const void*>(0x0000020000000000ULL), 4u) >= 0) return 21;
    if (sys_write(kSysHandleStdout, reinterpret_cast<const void*>(0xFFFF800040080000ULL), 4u) >= 0) return 22;
    if (sys_random_bytes(reinterpret_cast<void*>(&kapp_main), 4u) >= 0) return 23;

    return 42;
}

keel::i32 run_smp_worker(const char* tag) noexcept {
    using namespace keel;
    using namespace keel::user;

    const u64 id = (tag && tag[0] == 'B') ? 2u : 1u;
    g_private_counter += id * 1000u;
    for (u64 i = 0u; i < 50u; ++i) {
        g_private_counter += 1u;
        keel::discard(sys_sleep_ns(100000ULL));
    }
    const u64 expected = 100u + id * 1000u + 50u;
    if (g_private_counter != expected) return 31;

    static constexpr char kShmName[] = "m5_smp_shm";
    const i64 sh = sys_shm_create_or_open(kShmName, sizeof(kShmName) - 1u, 4096u, false);
    if (sh < 3) return 32;
    const i64 shm_va = sys_shm_map(as<u64>(sh), true);
    if (shm_va <= 0) return 33;
    auto* shm_u32 = reinterpret_cast<volatile u32*>(as<usize>(shm_va));
    shm_u32[id] = as<u32>(0xA000u + id);
    keel::discard(sys_shm_unmap(reinterpret_cast<void*>(as<usize>(shm_va))));
    keel::discard(sys_close(as<u64>(sh)));
    return as<i32>(10u + id);
}

} // namespace

extern "C" keel::i32 kapp_main(keel::u64 argc, const char* const* argv) noexcept {
    if (argc < 2u || !argv || !argv[1]) return 99;
    const char* mode = argv[1];
    if (str_eq(mode, "full_test")) {
        return run_full_test();
    }
    if (str_eq(mode, "smp_worker")) {
        return run_smp_worker((argc >= 3u && argv[2]) ? argv[2] : "A");
    }
    if (str_eq(mode, "crash_null")) {
        volatile keel::u8* p = nullptr;
        *p = 1u;
        return 0;
    }
    if (str_eq(mode, "crash_kernel")) {
        volatile keel::u8* p = reinterpret_cast<volatile keel::u8*>(0xFFFF800040080000ULL);
        return keel::as<keel::i32>(*p);
    }
    if (str_eq(mode, "crash_wx")) {
        auto* p = reinterpret_cast<volatile keel::u8*>(&kapp_main);
        *p = 0x90u;
        return 0;
    }
    if (str_eq(mode, "spin_forever")) {
        for (;;) {
            asm volatile("" ::: "memory");
        }
    }
    return 98;
}
