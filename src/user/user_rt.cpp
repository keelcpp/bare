#include "keel/bare/user_sdk.h"

namespace keel::user {

i64 sys_call(SyscallId id, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) noexcept {
#if defined(__aarch64__)
    register u64 x8 asm("x8") = as<u64>(to_underlying(id));
    register u64 x0 asm("x0") = a0;
    register u64 x1 asm("x1") = a1;
    register u64 x2 asm("x2") = a2;
    register u64 x3 asm("x3") = a3;
    register u64 x4 asm("x4") = a4;
    register u64 x5 asm("x5") = a5;
    asm volatile("svc #0"
                 : "+r"(x0)
                 : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                 : "memory");
    return as<i64>(x0);
#elif defined(__x86_64__)
    register u64 rax asm("rax") = as<u64>(to_underlying(id));
    register u64 rdi asm("rdi") = a0;
    register u64 rsi asm("rsi") = a1;
    register u64 rdx asm("rdx") = a2;
    register u64 r10 asm("r10") = a3;
    register u64 r8  asm("r8")  = a4;
    register u64 r9  asm("r9")  = a5;
    asm volatile("syscall"
                 : "+a"(rax)
                 : "D"(rdi), "S"(rsi), "d"(rdx), "r"(r10), "r"(r8), "r"(r9)
                 : "rcx", "r11", "memory");
    return as<i64>(rax);
#elif defined(__riscv)
    register u64 r_a7 asm("a7") = as<u64>(to_underlying(id));
    register u64 r_a0 asm("a0") = a0;
    register u64 r_a1 asm("a1") = a1;
    register u64 r_a2 asm("a2") = a2;
    register u64 r_a3 asm("a3") = a3;
    register u64 r_a4 asm("a4") = a4;
    register u64 r_a5 asm("a5") = a5;
    asm volatile("ecall"
                 : "+r"(r_a0)
                 : "r"(r_a7), "r"(r_a1), "r"(r_a2), "r"(r_a3), "r"(r_a4), "r"(r_a5)
                 : "memory");
    return as<i64>(r_a0);
#elif defined(__loongarch__)
    register u64 r_a7 asm("$a7") = as<u64>(to_underlying(id));
    register u64 r_a0 asm("$a0") = a0;
    register u64 r_a1 asm("$a1") = a1;
    register u64 r_a2 asm("$a2") = a2;
    register u64 r_a3 asm("$a3") = a3;
    register u64 r_a4 asm("$a4") = a4;
    register u64 r_a5 asm("$a5") = a5;
    asm volatile("syscall 0"
                 : "+r"(r_a0)
                 : "r"(r_a7), "r"(r_a1), "r"(r_a2), "r"(r_a3), "r"(r_a4), "r"(r_a5)
                 : "$t0", "$t1", "$t2", "$t3", "$t4", "$t5", "$t6", "$t7", "$t8", "memory");
    return as<i64>(r_a0);
#else
    keel::discard(id);
    keel::discard(a0);
    keel::discard(a1);
    keel::discard(a2);
    keel::discard(a3);
    keel::discard(a4);
    keel::discard(a5);
    return -1;
#endif
}

} // namespace keel::user

extern "C" {

void* memcpy(void* dst, const void* src, keel::usize n) noexcept {
    auto* d = static_cast<keel::u8*>(dst);
    const auto* s = static_cast<const keel::u8*>(src);
    for (keel::usize i = 0u; i < n; ++i) d[i] = s[i];
    return dst;
}

void* memset(void* dst, keel::i32 val, keel::usize n) noexcept {
    auto* d = static_cast<keel::u8*>(dst);
    const keel::u8 b = keel::as<keel::u8>(val);
    for (keel::usize i = 0u; i < n; ++i) d[i] = b;
    return dst;
}

keel::usize strlen(const char* s) noexcept {
    if (!s) return 0u;
    keel::usize len = 0u;
    while (s[len] != '\0') ++len;
    return len;
}

[[noreturn]] void _start(keel::u64 argc, const char* const* argv) noexcept {
    const keel::i32 rc = kapp_main(argc, argv);
    keel::user::sys_exit(rc);
}

} // extern "C"
