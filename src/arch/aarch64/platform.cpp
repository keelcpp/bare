#include "keel/bare/arch.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/page_alloc.h"
#include "keel/number.h"

namespace keel::bare {
void freestanding_init_heap(void* base, usize size_bytes) noexcept;
} // namespace keel::bare

extern "C" {
using InitFn = void (*)();
extern keel::u8 __heap_start[];
extern InitFn __init_array_start[];
extern InitFn __init_array_end[];
keel::i32 bare_kernel_main(keel::bare::PageBitmapAllocator& phys_pages,
                           const keel::bare::FramebufferInfo* fb) noexcept;
}

namespace keel::bare {

namespace {

constexpr usize kPl011Base = 0x09000000u; // QEMU -M virt PL011 UART
constexpr usize kPl011Dr = kPl011Base + 0x00u;
constexpr usize kPl011Fr = kPl011Base + 0x18u;
constexpr u32 kPl011FrTxFull = 1u << 5;

constexpr usize kBootHeapBytes = 4u * 1024u * 1024u;   // 4 MiB early C++ heap
constexpr usize kBootPoolPages = 3072u;                 // 12 MiB physical page pool
constexpr usize kBootBitmapWords = PageBitmapAllocator::required_bitmap_words(kBootPoolPages);

alignas(64) u64 g_boot_bitmap[kBootBitmapWords]{};
constinit PageBitmapAllocator g_boot_pages{};

void uart_put_char(char c) noexcept {
    volatile u32* fr = reinterpret_cast<volatile u32*>(kPl011Fr);
    volatile u32* dr = reinterpret_cast<volatile u32*>(kPl011Dr);
    while ((*fr & kPl011FrTxFull) != 0u) {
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

} // namespace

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
    asm volatile("mrs %0, cntvct_el0" : "=r"(val));
    return val;
}

u64 monotonic_freq_hz() noexcept {
    u64 val = 0u;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(val));
    return val;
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

extern "C" [[noreturn]] void bare_aarch64_exception(keel::u64 vec_id,
                                                    keel::u64 esr,
                                                    keel::u64 elr,
                                                    keel::u64 far) noexcept {
    char num[32]{};
    keel::bare::console_write("\n[KEEL-BARE] PANIC: AArch64 exception vec=");
    keel::bare::console_write(keel::format_u64_to(vec_id, 10, false, keel::MutStringRef(num, sizeof(num))));
    keel::bare::console_write(" esr=");
    keel::bare::write_hex_u64(esr);
    keel::bare::console_write(" elr=");
    keel::bare::write_hex_u64(elr);
    keel::bare::console_write(" far=");
    keel::bare::write_hex_u64(far);
    keel::bare::console_write("\n");
    keel::bare::qemu_exit(false);
}

extern "C" void bare_aarch64_entry() noexcept {
    const keel::u64 heap_addr = keel::bare::align_up_page_u64(reinterpret_cast<keel::u64>(__heap_start));
    keel::bare::freestanding_init_heap(reinterpret_cast<void*>(keel::as<keel::usize>(heap_addr)),
                                       keel::bare::kBootHeapBytes);

    const keel::u64 pool_addr = heap_addr + keel::as<keel::u64>(keel::bare::kBootHeapBytes);
    const keel::Error err = keel::bare::g_boot_pages.init(
        pool_addr,
        keel::bare::kBootPoolPages,
        keel::MutArrayRef<keel::u64>(keel::bare::g_boot_bitmap, keel::bare::kBootBitmapWords)
    );
    if (err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize boot PageBitmapAllocator\n");
        keel::bare::qemu_exit(false);
    }

    // Run global C++ constructors after early heap and page pool are live.
    keel::bare::run_global_constructors();

    const keel::i32 rc = bare_kernel_main(keel::bare::g_boot_pages, nullptr);
    keel::bare::qemu_exit(rc == 0);
}
