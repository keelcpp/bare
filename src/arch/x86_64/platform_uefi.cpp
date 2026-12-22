#include "keel/bare/arch.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/page_alloc.h"
#include "keel/format.h"

namespace keel::bare {
void freestanding_init_heap(void* base, usize size_bytes) noexcept;
} // namespace keel::bare

extern "C" {
keel::i32 bare_kernel_main(keel::bare::PageBitmapAllocator& phys_pages,
                           const keel::bare::FramebufferInfo* fb) noexcept;
}

// PE/COFF C++ dynamic initializer section sentinels (.CRT$XCA < .CRT$XCU < .CRT$XCZ).
using KeelBareCtorFn = void (*)();
extern "C" {
__attribute__((section(".CRT$XCA"), used)) KeelBareCtorFn g_keel_xc_a[1] = {nullptr};
__attribute__((section(".CRT$XCZ"), used)) KeelBareCtorFn g_keel_xc_z[1] = {nullptr};
}

namespace keel::bare {

namespace {

// ============================================================================
// Minimal self-contained UEFI definitions (zero external SDK dependency)
// ============================================================================
using EfiStatus = usize;
using EfiHandle = void*;
using EfiPhysicalAddress = u64;

constexpr EfiStatus kEfiSuccess = 0u;
constexpr u32 kAllocateAnyPages = 0u;
constexpr u32 kEfiLoaderData = 2u;

// UEFI memory types representing usable system RAM.
[[nodiscard]] constexpr bool is_usable_ram_type(u32 type) noexcept {
    switch (type) {
    case 1u: // EfiLoaderCode
    case 2u: // EfiLoaderData
    case 3u: // EfiBootServicesCode
    case 4u: // EfiBootServicesData
    case 7u: // EfiConventionalMemory
    case 9u: // EfiACPIReclaimMemory
        return true;
    default:
        return false;
    }
}

struct EfiGuid {
    u32 data1;
    u16 data2;
    u16 data3;
    u8 data4[8];
};

struct EfiTableHeader {
    u64 signature;
    u32 revision;
    u32 header_size;
    u32 crc32;
    u32 reserved;
};

struct EfiMemoryDescriptor {
    u32 type;
    u32 pad;
    EfiPhysicalAddress physical_start;
    u64 virtual_start;
    u64 number_of_pages;
    u64 attribute;
};

struct EfiGraphicsOutputModeInformation {
    u32 version;
    u32 horizontal_resolution;
    u32 vertical_resolution;
    u32 pixel_format; // 0 = RGBR, 1 = BGRR, 2 = BitMask, 3 = BltOnly
    u32 pixel_bitmask[4];
    u32 pixels_per_scan_line;
};

struct EfiGraphicsOutputProtocolMode {
    u32 max_mode;
    u32 mode;
    EfiGraphicsOutputModeInformation* info;
    usize size_of_info;
    EfiPhysicalAddress frame_buffer_base;
    usize frame_buffer_size;
};

struct EfiGraphicsOutputProtocol {
    void* query_mode;
    void* set_mode;
    void* blt;
    EfiGraphicsOutputProtocolMode* mode;
};

#define EFIAPI __attribute__((ms_abi))

struct EfiBootServices {
    EfiTableHeader hdr;
    void* raise_tpl;
    void* restore_tpl;
    EfiStatus(EFIAPI* allocate_pages)(u32 type, u32 memory_type, usize pages, EfiPhysicalAddress* memory);
    void* free_pages;
    EfiStatus(EFIAPI* get_memory_map)(usize* memory_map_size, EfiMemoryDescriptor* memory_map,
                                      usize* map_key, usize* descriptor_size, u32* descriptor_version);
    void* allocate_pool;
    void* free_pool;
    void* create_event;
    void* set_timer;
    void* wait_for_event;
    void* signal_event;
    void* close_event;
    void* check_event;
    void* install_protocol_interface;
    void* reinstall_protocol_interface;
    void* uninstall_protocol_interface;
    void* handle_protocol;
    void* reserved;
    void* register_protocol_notify;
    void* locate_handle;
    void* locate_device_path;
    void* install_configuration_table;
    void* load_image;
    void* start_image;
    void* exit;
    void* unload_image;
    EfiStatus(EFIAPI* exit_boot_services)(EfiHandle image_handle, usize map_key);
    void* get_next_monotonic_count;
    void* stall;
    void* set_watchdog_timer;
    void* connect_controller;
    void* disconnect_controller;
    void* open_protocol;
    void* close_protocol;
    void* open_protocol_information;
    void* protocols_per_handle;
    void* locate_handle_buffer;
    EfiStatus(EFIAPI* locate_protocol)(const EfiGuid* protocol, void* registration, void** interface);
};

struct EfiSystemTable {
    EfiTableHeader hdr;
    u16* firmware_vendor;
    u32 firmware_revision;
    EfiHandle console_in_handle;
    void* con_in;
    EfiHandle console_out_handle;
    void* con_out;
    EfiHandle standard_error_handle;
    void* std_err;
    void* runtime_services;
    EfiBootServices* boot_services;
};

constexpr EfiGuid kGopGuid{
    0x9042A9DEu, 0x23DCu, 0x4A38u,
    {0x96u, 0xFBu, 0x7Au, 0xDEu, 0xD0u, 0x80u, 0x51u, 0x6Au}
};

// ============================================================================
// x86_64 Port I/O & COM1 Serial Console (0x3F8, 115200 8N1)
// ============================================================================
inline void outb(u16 port, u8 val) noexcept {
    asm volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

inline void outl(u16 port, u32 val) noexcept {
    asm volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

inline u8 inb(u16 port) noexcept {
    u8 ret = 0u;
    asm volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

constexpr u16 kCom1Port = 0x3F8u;
constexpr u16 kDebugExitPort = 0xF4u;

void serial_init() noexcept {
    outb(kCom1Port + 1u, 0x00u); // Disable interrupts
    outb(kCom1Port + 3u, 0x80u); // Enable DLAB
    outb(kCom1Port + 0u, 0x01u); // 115200 baud (divisor 1)
    outb(kCom1Port + 1u, 0x00u);
    outb(kCom1Port + 3u, 0x03u); // 8 bits, no parity, 1 stop bit
    outb(kCom1Port + 2u, 0xC7u); // Enable FIFO
    outb(kCom1Port + 4u, 0x0Bu); // IRQs enabled, RTS/DSR set
}

void serial_put_char(char c) noexcept {
    while ((inb(kCom1Port + 5u) & 0x20u) == 0u) {
        cpu_relax();
    }
    outb(kCom1Port, as<u8>(c));
}

void run_global_constructors() noexcept {
    for (KeelBareCtorFn* fn = g_keel_xc_a + 1; fn < g_keel_xc_z; ++fn) {
        if (*fn) {
            (*fn)();
        }
    }
}

constexpr usize kBootHeapBytes = 4u * 1024u * 1024u;  // 4 MiB early C++ heap
constexpr usize kBootPoolPages = 3072u;                // 12 MiB physical page pool
constexpr usize kTotalAllocPages = (kBootHeapBytes / kPageSize) + kBootPoolPages;
constexpr usize kBootBitmapWords = PageBitmapAllocator::required_bitmap_words(kBootPoolPages);

alignas(64) u64 g_boot_bitmap[kBootBitmapWords]{};
alignas(16) u8 g_mem_map_buf[32768]{};
constinit PageBitmapAllocator g_boot_pages{};

} // namespace

void console_write(StringRef text) noexcept {
    for (usize i = 0u; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\n') {
            serial_put_char('\r');
        }
        serial_put_char(c);
    }
}

u64 monotonic_ticks() noexcept {
    u32 lo = 0u;
    u32 hi = 0u;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return as<u64>(lo) | (as<u64>(hi) << 32);
}

u64 monotonic_freq_hz() noexcept {
    // TSC calibration via HPET/PIT lands in Milestone 1; return 0 to denote uncalibrated TSC ticks.
    return 0u;
}

[[noreturn]] void halt_forever() noexcept {
    asm volatile("cli");
    for (;;) {
        asm volatile("hlt");
    }
}

[[noreturn]] void qemu_exit(bool success) noexcept {
    // isa-debug-exit exits QEMU with `(val << 1) | 1`: 0x10 -> 33, 0x11 -> 35.
    outl(kDebugExitPort, success ? 0x10u : 0x11u);
    halt_forever();
}

} // namespace keel::bare

extern "C" keel::usize EFIAPI efi_main(void* image_handle, void* system_table_ptr) noexcept {
    keel::bare::serial_init();
    keel::bare::console_write("[KEEL-BARE] UEFI x86_64 entry reached\n");

    auto* st = static_cast<keel::bare::EfiSystemTable*>(system_table_ptr);
    if (!st || !st->boot_services) {
        keel::bare::console_write("[KEEL-BARE] FATAL: invalid UEFI SystemTable\n");
        keel::bare::qemu_exit(false);
    }
    auto* bs = st->boot_services;

    // 1. Query GOP framebuffer metadata (optional under -display none).
    keel::bare::FramebufferInfo fb_info{};
    bool has_gop = false;
    void* gop_raw = nullptr;
    if (bs->locate_protocol(&keel::bare::kGopGuid, nullptr, &gop_raw) == keel::bare::kEfiSuccess && gop_raw) {
        auto* gop = static_cast<keel::bare::EfiGraphicsOutputProtocol*>(gop_raw);
        if (gop->mode && gop->mode->info && gop->mode->frame_buffer_base != 0u) {
            fb_info.phys_base = gop->mode->frame_buffer_base;
            fb_info.width = gop->mode->info->horizontal_resolution;
            fb_info.height = gop->mode->info->vertical_resolution;
            fb_info.pitch_bytes = gop->mode->info->pixels_per_scan_line * 4u;
            fb_info.format = (gop->mode->info->pixel_format == 0u)
                                 ? keel::bare::PixelFormat::Rgba8888
                                 : keel::bare::PixelFormat::Bgra8888;
            has_gop = fb_info.is_valid();
        }
    }

    // 2. Allocate contiguous physical region for early heap + PageBitmapAllocator.
    keel::bare::EfiPhysicalAddress alloc_base = 0u;
    if (bs->allocate_pages(keel::bare::kAllocateAnyPages,
                           keel::bare::kEfiLoaderData,
                           keel::bare::kTotalAllocPages,
                           &alloc_base) != keel::bare::kEfiSuccess) {
        keel::bare::console_write("[KEEL-BARE] FATAL: UEFI AllocatePages failed\n");
        keel::bare::qemu_exit(false);
    }

    // 3. Get memory map and call ExitBootServices (retry if map key changed).
    keel::usize map_entries = 0u;
    keel::u64 usable_ram_bytes = 0u;
    bool exited = false;
    for (keel::u32 attempt = 0u; attempt < 4u; ++attempt) {
        keel::usize map_size = sizeof(keel::bare::g_mem_map_buf);
        keel::usize map_key = 0u;
        keel::usize desc_size = 0u;
        keel::u32 desc_ver = 0u;
        const auto mstatus = bs->get_memory_map(
            &map_size,
            reinterpret_cast<keel::bare::EfiMemoryDescriptor*>(keel::bare::g_mem_map_buf),
            &map_key,
            &desc_size,
            &desc_ver
        );
        if (mstatus != keel::bare::kEfiSuccess || desc_size == 0u) {
            break;
        }
        map_entries = map_size / desc_size;
        usable_ram_bytes = 0u;
        for (keel::usize i = 0u; i < map_entries; ++i) {
            auto* desc = reinterpret_cast<const keel::bare::EfiMemoryDescriptor*>(
                keel::bare::g_mem_map_buf + i * desc_size
            );
            if (keel::bare::is_usable_ram_type(desc->type)) {
                usable_ram_bytes += desc->number_of_pages * 4096ULL;
            }
        }
        if (bs->exit_boot_services(image_handle, map_key) == keel::bare::kEfiSuccess) {
            exited = true;
            break;
        }
    }

    if (!exited) {
        keel::bare::console_write("[KEEL-BARE] FATAL: ExitBootServices failed\n");
        keel::bare::qemu_exit(false);
    }

    // 4. Initialize early freestanding heap and physical page pool.
    keel::bare::freestanding_init_heap(reinterpret_cast<void*>(keel::as<keel::usize>(alloc_base)),
                                       keel::bare::kBootHeapBytes);
    const keel::u64 pool_base = alloc_base + keel::as<keel::u64>(keel::bare::kBootHeapBytes);
    const keel::Error err = keel::bare::g_boot_pages.init(
        pool_base,
        keel::bare::kBootPoolPages,
        keel::MutArrayRef<keel::u64>(keel::bare::g_boot_bitmap, keel::bare::kBootBitmapWords)
    );
    if (err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize boot PageBitmapAllocator\n");
        keel::bare::qemu_exit(false);
    }

    // 5. Run global C++ constructors in .CRT$XCU after early heap and page pool are live.
    keel::bare::run_global_constructors();

    keel::println("[KEEL-BARE] ExitBootServices ok: map_entries={} ram_mib={} gop={}",
                  map_entries,
                  usable_ram_bytes / (1024ULL * 1024ULL),
                  has_gop ? "yes" : "no");

    const keel::i32 rc = bare_kernel_main(keel::bare::g_boot_pages, has_gop ? &fb_info : nullptr);
    keel::bare::qemu_exit(rc == 0);
}
