#include "keel/bare/acpi.h"
#include "keel/bare/arch.h"
#include "keel/bare/board.h"
#include "keel/bare/cpu.h"
#include "keel/bare/framebuffer.h"
#include "keel/bare/irq.h"
#include "keel/bare/kmod.h"
#include "keel/bare/mmu.h"
#include "keel/bare/page_alloc.h"
#include "keel/bare/process.h"
#include "keel/bare/random.h"
#include "keel/bare/sched.h"
#include "keel/bare/smp.h"
#include "keel/bare/tls.h"
#include "keel/format.h"
#include "keel/memory.h"
#include "mmu_x86_64_init.h"

namespace keel::bare {
void freestanding_init_heap(void* base, usize size_bytes) noexcept;
void freestanding_bind_page_allocator(PageBitmapAllocator& pages) noexcept;
void x86_64_init_gdt_idt() noexcept;
const AcpiInfo& x86_64_acpi_info() noexcept;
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
constexpr u32 kAllocateMaxAddress = 1u;
constexpr u32 kEfiLoaderData = 2u;

[[nodiscard]] constexpr bool is_harvestable_ram_type(u32 type) noexcept {
    // Strictly harvest free conventional RAM and reclaimed UEFI Boot Services memory.
    // NEVER harvest EfiLoaderCode/Data, EfiACPIReclaimMemory, EfiACPIMemoryNVS, or RuntimeServices*.
    return type == 3u /* EfiBootServicesCode */ ||
           type == 4u /* EfiBootServicesData */ ||
           type == 7u /* EfiConventionalMemory */;
}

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

    [[nodiscard]] constexpr bool equals(const EfiGuid& o) const noexcept {
        if (data1 != o.data1 || data2 != o.data2 || data3 != o.data3) return false;
        for (usize i = 0u; i < 8u; ++i) {
            if (data4[i] != o.data4[i]) return false;
        }
        return true;
    }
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
    u32 pixel_format;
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

#define EFIAPI __attribute__((ms_abi))

struct EfiGraphicsOutputProtocol {
    EfiStatus(EFIAPI* query_mode)(EfiGraphicsOutputProtocol* self,
                                  u32 mode_number,
                                  usize* size_of_info,
                                  EfiGraphicsOutputModeInformation** info);
    EfiStatus(EFIAPI* set_mode)(EfiGraphicsOutputProtocol* self, u32 mode_number);
    void* blt;
    EfiGraphicsOutputProtocolMode* mode;
};

struct EfiConfigurationTable {
    EfiGuid vendor_guid;
    void* vendor_table;
};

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
    EfiStatus(EFIAPI* handle_protocol)(EfiHandle handle, const EfiGuid* protocol, void** interface);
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
    usize number_of_table_entries;
    EfiConfigurationTable* configuration_table;
};

constexpr EfiGuid kGopGuid{
    0x9042A9DEu, 0x23DCu, 0x4A38u,
    {0x96u, 0xFBu, 0x7Au, 0xDEu, 0xD0u, 0x80u, 0x51u, 0x6Au}
};
constexpr EfiGuid kAcpi20Guid{
    0x8868E871u, 0xE4F1u, 0x11D3u,
    {0xBCu, 0x22u, 0x00u, 0x80u, 0xC7u, 0x3Cu, 0x88u, 0x81u}
};
constexpr EfiGuid kAcpi10Guid{
    0xEB9D2D30u, 0x2D88u, 0x11D3u,
    {0x9Au, 0x16u, 0x00u, 0x90u, 0x27u, 0x3Fu, 0xC1u, 0x4Du}
};
constexpr EfiGuid kLoadedImageGuid{
    0x5B1B31A1u, 0x9562u, 0x11D2u,
    {0x8Eu, 0x3Fu, 0x00u, 0xA0u, 0xC9u, 0x69u, 0x72u, 0x3Bu}
};

struct EfiLoadedImageProtocol {
    u32 revision;
    EfiHandle parent_handle;
    EfiSystemTable* system_table;
    EfiHandle device_handle;
    void* file_path;
    void* reserved;
    u32 load_options_size;
    void* load_options;
    void* image_base;
    u64 image_size;
    u32 image_code_type;
    u32 image_data_type;
    void* unload;
};

// ============================================================================
// Port I/O, COM1 Serial, CPUID, RDRAND/RDSEED, HPET TSC Calibration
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

inline void cpuid(u32 leaf, u32 subleaf, u32& eax, u32& ebx, u32& ecx, u32& edx) noexcept {
    asm volatile("cpuid"
                 : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                 : "a"(leaf), "c"(subleaf));
}

constexpr u16 kCom1Port = 0x3F8u;
constexpr u16 kDebugExitPort = 0xF4u;

void serial_init() noexcept {
    outb(kCom1Port + 1u, 0x00u);
    outb(kCom1Port + 3u, 0x80u);
    outb(kCom1Port + 0u, 0x01u);
    outb(kCom1Port + 1u, 0x00u);
    outb(kCom1Port + 3u, 0x03u);
    outb(kCom1Port + 2u, 0xC7u);
    outb(kCom1Port + 4u, 0x0Bu);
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

constinit u64 g_tsc_freq_hz = 0u;
constinit AcpiInfo g_acpi_info{};

void calibrate_tsc_freq() noexcept {
    // 1. Fast path: CPUID leaf 0x15 (TSC / core crystal clock ratio).
    u32 max_leaf = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    cpuid(0u, 0u, max_leaf, ebx, ecx, edx);
    if (max_leaf >= 0x15u) {
        u32 denom = 0u, numer = 0u, crystal_hz = 0u, unused_edx = 0u;
        cpuid(0x15u, 0u, denom, numer, crystal_hz, unused_edx);
        if (denom != 0u && numer != 0u && crystal_hz != 0u) {
            g_tsc_freq_hz = (as<u64>(crystal_hz) * as<u64>(numer)) / as<u64>(denom);
            return;
        }
    }

    // 2. Fallback: measure 10 ms against ACPI HPET main counter via HHDM.
    if (g_acpi_info.hpet_phys != 0u) {
        volatile u64* hpet_cap = reinterpret_cast<volatile u64*>(as<usize>(kHhdmOffset + g_acpi_info.hpet_phys + 0x00u));
        volatile u64* hpet_cfg = reinterpret_cast<volatile u64*>(as<usize>(kHhdmOffset + g_acpi_info.hpet_phys + 0x10u));
        volatile u64* hpet_cnt = reinterpret_cast<volatile u64*>(as<usize>(kHhdmOffset + g_acpi_info.hpet_phys + 0xF0u));

        const u64 period_fs = (*hpet_cap) >> 32; // femtoseconds per tick
        if (period_fs > 0u && period_fs < 100000000000ULL) {
            *hpet_cfg |= 1ULL; // Enable main counter
            const u64 target_ticks = 10000000000000ULL / period_fs; // 10 ms in HPET ticks
            const u64 h0 = *hpet_cnt;
            const u64 t0 = monotonic_ticks();
            while ((*hpet_cnt - h0) < target_ticks) {
                cpu_relax();
            }
            const u64 t1 = monotonic_ticks();
            const u64 h1 = *hpet_cnt;
            const u64 dt_hpet = h1 - h0;
            if (dt_hpet > 0u && t1 > t0) {
                const u64 dt_tsc = t1 - t0;
                // Overflow-safe 64-bit computation (avoids __udivti3 128-bit runtime libcalls).
                const u64 q_h = dt_hpet / 1000000ULL;
                const u64 r_h = dt_hpet % 1000000ULL;
                u64 elapsed_ns = q_h * period_fs + (r_h * period_fs) / 1000000ULL;
                u64 scaled_tsc = dt_tsc;
                while (scaled_tsc > Limits<u64>::kMax / 1000000000ULL && elapsed_ns > 1u) {
                    scaled_tsc >>= 1u;
                    elapsed_ns >>= 1u;
                }
                if (elapsed_ns > 0u) {
                    g_tsc_freq_hz = (scaled_tsc * 1000000000ULL) / elapsed_ns;
                    return;
                }
            }
        }
    }
}

bool try_rdrand64(u64& out) noexcept {
    for (u32 i = 0u; i < 16u; ++i) {
        u64 val = 0u;
        u8 ok = 0u;
        asm volatile(
            "rdrand %0\n"
            "setc %1\n"
            : "=r"(val), "=qm"(ok)
            :
            : "cc"
        );
        if (ok != 0u) {
            out = val;
            return true;
        }
    }
    return false;
}

constexpr usize kBootHeapBytes = 8u * 1024u * 1024u;
constexpr usize kBootHeapPages = kBootHeapBytes / kPageSize;
constexpr usize kBootBitmapWords = 65536u; // 512 KiB .bss -> manages up to 16 GiB of 4 KiB pages

alignas(64) u64 g_boot_bitmap[kBootBitmapWords]{};
alignas(64) PhysRange g_harvested_ranges[PageBitmapAllocator::kMaxRawRanges]{};
alignas(16) u8 g_mem_map_buf[32768]{};
constinit PageBitmapAllocator g_boot_pages{};

} // namespace

const AcpiInfo& x86_64_acpi_info() noexcept { return g_acpi_info; }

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
    asm volatile(
        "lfence\n"
        "rdtsc\n"
        : "=a"(lo), "=d"(hi)
        :
        : "memory"
    );
    return as<u64>(lo) | (as<u64>(hi) << 32);
}

u64 monotonic_freq_hz() noexcept { return g_tsc_freq_hz; }

Error hw_random_bytes(MutByteRef out) noexcept {
    if (out.empty()) return Error::ok();
    u32 eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    cpuid(1u, 0u, eax, ebx, ecx, edx);
    if ((ecx & (1u << 30)) == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    usize pos = 0u;
    while (pos < out.size()) {
        u64 val = 0u;
        if (!try_rdrand64(val)) {
            return Error{ErrorCode::IoError, 0};
        }
        const usize take = ((out.size() - pos) < 8u) ? (out.size() - pos) : 8u;
        mem_copy(out.data() + pos, &val, take);
        pos += take;
    }
    return Error::ok();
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

    // 1. Discover ACPI RSDP from UEFI Configuration Table.
    keel::u64 rsdp_phys = 0u;
    if (st->configuration_table) {
        for (keel::usize i = 0u; i < st->number_of_table_entries; ++i) {
            const auto& entry = st->configuration_table[i];
            if (entry.vendor_guid.equals(keel::bare::kAcpi20Guid) && entry.vendor_table) {
                rsdp_phys = reinterpret_cast<keel::u64>(entry.vendor_table);
                break;
            }
            if (entry.vendor_guid.equals(keel::bare::kAcpi10Guid) && entry.vendor_table && rsdp_phys == 0u) {
                rsdp_phys = reinterpret_cast<keel::u64>(entry.vendor_table);
            }
        }
    }

    // 2. Query loaded PE image base/size for strict per-section W^X.
    keel::bare::X86PeImageRange kernel_pe{};
    void* loaded_raw = nullptr;
    if (bs->handle_protocol(image_handle, &keel::bare::kLoadedImageGuid, &loaded_raw) == keel::bare::kEfiSuccess &&
        loaded_raw) {
        auto* loaded = static_cast<keel::bare::EfiLoadedImageProtocol*>(loaded_raw);
        if (loaded->image_base && loaded->image_size >= keel::as<keel::u64>(keel::bare::kPageSize)) {
            kernel_pe.image_base = reinterpret_cast<keel::u64>(loaded->image_base);
            kernel_pe.image_size = loaded->image_size;
        }
    }

    // 3. Query GOP framebuffer metadata (optional under -display none), upgrading low-res modes to widescreen desktop.
    keel::bare::FramebufferInfo fb_info{};
    bool has_gop = false;
    void* gop_raw = nullptr;
    if (bs->locate_protocol(&keel::bare::kGopGuid, nullptr, &gop_raw) == keel::bare::kEfiSuccess && gop_raw) {
        auto* gop = static_cast<keel::bare::EfiGraphicsOutputProtocol*>(gop_raw);
        if (gop->mode && gop->mode->info && gop->mode->info->horizontal_resolution < 1024u &&
            gop->query_mode && gop->set_mode && gop->mode->max_mode > 0u) {
            auto score_mode = [](keel::u32 w, keel::u32 h) noexcept -> keel::u32 {
                if (w == 1280u && h == 800u) return 4u;
                if (w == 1280u && h == 720u) return 3u;
                if (w == 1024u && h == 768u) return 2u;
                if (w >= 1024u && h >= 600u && w <= 1920u && h <= 1200u) return 1u;
                return 0u;
            };
            keel::u32 best_score = 0u;
            keel::u32 best_mode = gop->mode->mode;
            for (keel::u32 m = 0u; m < gop->mode->max_mode; ++m) {
                keel::usize info_sz = 0u;
                keel::bare::EfiGraphicsOutputModeInformation* minfo = nullptr;
                if (gop->query_mode(gop, m, &info_sz, &minfo) != keel::bare::kEfiSuccess || !minfo) {
                    continue;
                }
                if (minfo->pixel_format > 2u) {
                    continue;
                }
                const keel::u32 sc = score_mode(minfo->horizontal_resolution, minfo->vertical_resolution);
                if (sc > best_score) {
                    best_score = sc;
                    best_mode = m;
                }
            }
            if (best_score > 0u && best_mode != gop->mode->mode) {
                keel::discard(gop->set_mode(gop, best_mode));
            }
        }
        if (gop->mode && gop->mode->info && gop->mode->frame_buffer_base != 0u) {
            const auto* info = gop->mode->info;
            fb_info.phys_base = gop->mode->frame_buffer_base;
            fb_info.width = info->horizontal_resolution;
            fb_info.height = info->vertical_resolution;
            fb_info.pitch_bytes = info->pixels_per_scan_line * 4u;
            if (info->pixel_format == 0u) {
                fb_info.format = keel::bare::PixelFormat::Rgba8888;
            } else if (info->pixel_format == 1u) {
                fb_info.format = keel::bare::PixelFormat::Bgra8888;
            } else if (info->pixel_format == 2u) {
                keel::discard(fb_info.configure_bitmasks(
                    info->pixel_bitmask[0], info->pixel_bitmask[1],
                    info->pixel_bitmask[2], info->pixel_bitmask[3]));
            } else {
                // PixelBltOnly (>= 3) has no linear framebuffer base.
                fb_info.format = keel::bare::PixelFormat::Unknown;
            }
            has_gop = fb_info.is_valid();
        }
    }

    // 4. Allocate contiguous physical region (< 4 GiB) for the 8 MiB early bootstrap slab pool,
    //    plus a 4 KiB AP trampoline page below 640 KiB.
    keel::bare::EfiPhysicalAddress alloc_base = 0xFFFFFFFFULL;
    if (bs->allocate_pages(keel::bare::kAllocateMaxAddress,
                           keel::bare::kEfiLoaderData,
                           keel::bare::kBootHeapPages,
                           &alloc_base) != keel::bare::kEfiSuccess) {
        alloc_base = 0u;
        if (bs->allocate_pages(keel::bare::kAllocateAnyPages,
                               keel::bare::kEfiLoaderData,
                               keel::bare::kBootHeapPages,
                               &alloc_base) != keel::bare::kEfiSuccess) {
            keel::bare::console_write("[KEEL-BARE] FATAL: UEFI AllocatePages failed\n");
            keel::bare::qemu_exit(false);
        }
    }

    keel::bare::EfiPhysicalAddress tramp_phys = 0x9FFFFULL;
    if (bs->allocate_pages(keel::bare::kAllocateMaxAddress,
                           keel::bare::kEfiLoaderData,
                           1u,
                           &tramp_phys) != keel::bare::kEfiSuccess) {
        tramp_phys = 0u;
    }
    keel::bare::x86_64_set_ap_trampoline_phys(tramp_phys);

    // 5. Get memory map and call ExitBootServices.
    keel::usize map_entries = 0u;
    keel::usize map_desc_size = 0u;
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
        map_desc_size = desc_size;
        usable_ram_bytes = 0u;
        for (keel::usize i = 0u; i < map_entries; ++i) {
            auto* desc = reinterpret_cast<const keel::bare::EfiMemoryDescriptor*>(
                keel::bare::g_mem_map_buf + i * desc_size
            );
            if (keel::bare::is_usable_ram_type(desc->type)) {
                const keel::u64 bytes = desc->number_of_pages * 4096ULL;
                usable_ram_bytes += bytes;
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

    // 5. Install 64-bit GDT, TSS (IST1/IST2), and 256-entry IDT before switching CR3.
    keel::bare::x86_64_init_gdt_idt();
    // Initialize BSP CpuLocal (IA32_GS_BASE / IA32_KERNEL_GS_BASE) right after segment reloads.
    keel::bare::cpu_init_bsp(0u);

    // 6. Initialize early freestanding heap and harvest all usable physical RAM spans >= 1 MiB.
    keel::bare::freestanding_init_heap(reinterpret_cast<void*>(keel::as<keel::usize>(alloc_base)),
                                       keel::bare::kBootHeapBytes);

    keel::usize harvest_count = 0u;
    constexpr keel::u64 kMinHarvestPhys = 0x100000ULL; // Keep low 1 MiB BIOS/AP trampoline untouched
    for (keel::usize i = 0u; i < map_entries; ++i) {
        auto* desc = reinterpret_cast<const keel::bare::EfiMemoryDescriptor*>(
            keel::bare::g_mem_map_buf + i * map_desc_size
        );
        if (!keel::bare::is_harvestable_ram_type(desc->type) || desc->number_of_pages == 0u) {
            continue;
        }
        keel::u64 d_start = desc->physical_start;
        const keel::u64 d_bytes = desc->number_of_pages * 4096ULL;
        const keel::u64 d_end = (d_bytes > keel::Limits<keel::u64>::kMax - d_start)
                                    ? keel::Limits<keel::u64>::kMax
                                    : (d_start + d_bytes);
        if (d_end <= kMinHarvestPhys) continue;
        if (d_start < kMinHarvestPhys) d_start = kMinHarvestPhys;
        const keel::u64 seg_size = d_end - d_start;
        if (seg_size == 0u) continue;
        if (harvest_count < keel::bare::PageBitmapAllocator::kMaxRawRanges) {
            keel::bare::g_harvested_ranges[harvest_count++] = keel::bare::PhysRange{d_start, seg_size};
        } else {
            keel::usize min_idx = 0u;
            for (keel::usize j = 1u; j < keel::bare::PageBitmapAllocator::kMaxRawRanges; ++j) {
                if (keel::bare::g_harvested_ranges[j].size < keel::bare::g_harvested_ranges[min_idx].size) min_idx = j;
            }
            if (seg_size > keel::bare::g_harvested_ranges[min_idx].size) {
                keel::bare::g_harvested_ranges[min_idx] = keel::bare::PhysRange{d_start, seg_size};
            }
        }
    }

    const keel::Error err = keel::bare::g_boot_pages.init_spans(
        keel::ArrayRef<keel::bare::PhysRange>(keel::bare::g_harvested_ranges, harvest_count),
        keel::MutArrayRef<keel::u64>(keel::bare::g_boot_bitmap, keel::bare::kBootBitmapWords)
    );
    if (err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize boot PageBitmapAllocator\n");
        keel::bare::qemu_exit(false);
    }

    // Defensively reserve low 1 MiB, early heap, PE image, AP trampoline, and live BSP UEFI stack.
    keel::bare::g_boot_pages.reserve_range(0u, kMinHarvestPhys);
    keel::bare::g_boot_pages.reserve_range(alloc_base, keel::as<keel::u64>(keel::bare::kBootHeapBytes));
    if (kernel_pe.image_base != 0u && kernel_pe.image_size > 0u) {
        keel::bare::g_boot_pages.reserve_range(kernel_pe.image_base, kernel_pe.image_size);
    }
    if (tramp_phys != 0u) {
        keel::bare::g_boot_pages.reserve_range(tramp_phys, keel::bare::kPageSize);
    }
    {
        keel::u64 cur_rsp = 0u;
        asm volatile("mov %%rsp, %0" : "=r"(cur_rsp));
        const keel::u64 stack_guard_lo = (cur_rsp > (256ULL * 1024ULL)) ? (cur_rsp - 256ULL * 1024ULL) : 0u;
        keel::bare::g_boot_pages.reserve_range(stack_guard_lo, 512ULL * 1024ULL);
    }

    // 7. Switch to 4-level Higher-Half MMU (UEFI-accurate MMIO UC + HHDM + PE W^X + Null trap + CR0.WP + PAT WC).
    const keel::bare::X86EfiMemMapView mem_map_view{
        keel::bare::g_mem_map_buf,
        map_entries,
        map_desc_size,
    };
    const keel::Error mmu_err = keel::bare::x86_64_init_mmu(
        keel::bare::g_boot_pages,
        mem_map_view,
        kernel_pe,
        has_gop ? &fb_info : nullptr
    );
    if (mmu_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize x86_64 4-level MMU\n");
        keel::bare::qemu_exit(false);
    }
    keel::bare::freestanding_bind_page_allocator(keel::bare::g_boot_pages);

    // 8. Initialize BSP hardware TLS (%gs:0x58 + IA32_FS_BASE) before global C++ constructors.
    const keel::Error tls_err = keel::bare::tls_init_early_bsp();
    if (tls_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize BSP TLS\n");
        keel::bare::qemu_exit(false);
    }

    // 9. Run global C++ constructors in .CRT$XCU after heap, page pool, MMU, and TLS are live.
    keel::bare::run_global_constructors();
    // Eagerly run .CRT$XDU dynamic thread_local initializers for the BSP thread.
    keel::bare::tls_run_current_thread_inits();

    // 9. Parse ACPI tables via HHDM, enforce UC MMIO on discovered ACPI regions, and calibrate TSC frequency.
    if (rsdp_phys != 0u) {
        const auto acpi_res = keel::bare::parse_acpi_tables(
            rsdp_phys,
            [](keel::u64 pa, keel::usize len) noexcept -> keel::ByteRef {
                return keel::ByteRef(static_cast<const keel::u8*>(keel::bare::phys_to_virt(pa)), len);
            }
        );
        if (acpi_res.is_ok()) {
            keel::bare::g_acpi_info = acpi_res.value();
            keel::discard(keel::bare::x86_64_ensure_mmio_uc(keel::bare::g_acpi_info.hpet_phys, keel::bare::kPageSize));
            keel::discard(keel::bare::x86_64_ensure_mmio_uc(keel::bare::g_acpi_info.lapic_phys, keel::bare::kPageSize));
            keel::discard(keel::bare::x86_64_ensure_mmio_uc(keel::bare::g_acpi_info.ioapic_phys, keel::bare::kPageSize));
            if (keel::bare::g_acpi_info.pcie_ecam_phys != 0u &&
                keel::bare::g_acpi_info.pcie_bus_end >= keel::bare::g_acpi_info.pcie_bus_start) {
                const keel::usize bus_count =
                    keel::as<keel::usize>(keel::as<keel::u32>(keel::bare::g_acpi_info.pcie_bus_end -
                                                              keel::bare::g_acpi_info.pcie_bus_start) + 1u);
                keel::discard(keel::bare::x86_64_ensure_mmio_uc(
                    keel::bare::g_acpi_info.pcie_ecam_phys,
                    bus_count * (1024u * 1024u)
                ));
            }
        }
    }
    keel::bare::calibrate_tsc_freq();

    // 10. Initialize Local APIC (disable legacy 8259 PIC), select BoardProfile, and start 1000 Hz periodic timer.
    const keel::Error irq_err = keel::bare::irq_init_controller();
    if (irq_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize Local APIC\n");
        keel::bare::qemu_exit(false);
    }
    const keel::bare::BoardProfile& board = keel::bare::select_board_for_acpi(keel::bare::g_acpi_info);
    const keel::Error tmr_err = keel::bare::timer_init_periodic(1000u);
    if (tmr_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to start LAPIC timer\n");
        keel::bare::qemu_exit(false);
    }

    // 11. Bring up all secondary AP cores via INIT-SIPI-SIPI.
    const auto smp_res = keel::bare::smp_boot_secondary_cpus(keel::bare::g_boot_pages);
    const keel::u32 online_cpus = smp_res.is_ok() ? smp_res.value() : keel::bare::online_cpu_count();

    // 12. Initialize preemptive SMP scheduler across all online cores.
    const keel::Error sched_err = keel::bare::sched_init(keel::bare::g_boot_pages);
    if (sched_err.is_err()) {
        keel::bare::console_write("[KEEL-BARE] FATAL: failed to initialize SMP scheduler\n");
        keel::bare::qemu_exit(false);
    }

    // 13. Initialize kernel module loader (.kmod) and isolated user process subsystem (.kapp).
    keel::bare::kmod_init(keel::bare::g_boot_pages);
    keel::bare::process_subsystem_init(keel::bare::g_boot_pages);

    keel::println("[KEEL-BARE] ExitBootServices ok: board={} map_entries={} ram_mib={} pool_pages={} spans={} gop={}",
                  board.name,
                  map_entries,
                  usable_ram_bytes / (1024ULL * 1024ULL),
                  keel::bare::g_boot_pages.total_pages(),
                  keel::bare::g_boot_pages.span_count(),
                  has_gop ? "yes" : "no");
    keel::println("[KEEL-BARE] ACPI: cpus={} online_cpus={} lapic=0x{:x} ecam=0x{:x} hpet=0x{:x} tsc_hz={}",
                  keel::bare::g_acpi_info.cpu_count,
                  online_cpus,
                  keel::bare::g_acpi_info.lapic_phys,
                  keel::bare::g_acpi_info.pcie_ecam_phys,
                  keel::bare::g_acpi_info.hpet_phys,
                  keel::bare::g_tsc_freq_hz);

    const keel::i32 rc = bare_kernel_main(keel::bare::g_boot_pages, has_gop ? &fb_info : nullptr);
    keel::bare::qemu_exit(rc == 0);
}
