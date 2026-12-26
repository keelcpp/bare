#include "keel/bare/laptop_power.h"

#if defined(KEEL_FREESTANDING)
#include "keel/bare/arch.h"
#endif
#if defined(KEEL_FREESTANDING) && defined(__x86_64__)
#include "keel/bare/acpi.h"
#include "keel/bare/mmu.h"
#include "keel/bare/spinlock.h"
#include "keel/time.h"
#endif

namespace keel::bare {

#if defined(KEEL_FREESTANDING) && defined(__x86_64__)

const AcpiInfo& x86_64_acpi_info() noexcept;

namespace {

[[nodiscard]] inline u8 lp_inb(u16 port) noexcept {
    u8 v = 0u;
    asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

inline void lp_outb(u16 port, u8 v) noexcept {
    asm volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

[[nodiscard]] inline u16 lp_inw(u16 port) noexcept {
    u16 v = 0u;
    asm volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

inline void lp_outw(u16 port, u16 v) noexcept {
    asm volatile("outw %0, %1" : : "a"(v), "Nd"(port));
}

inline void lp_outl(u16 port, u32 v) noexcept {
    asm volatile("outl %0, %1" : : "a"(v), "Nd"(port));
}

[[nodiscard]] inline u32 lp_inl(u16 port) noexcept {
    u32 v = 0u;
    asm volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

inline void lp_cpuid(u32 leaf, u32 subleaf, u32& eax, u32& ebx, u32& ecx, u32& edx) noexcept {
    asm volatile("cpuid"
                 : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                 : "a"(leaf), "c"(subleaf));
}

[[nodiscard]] inline u64 lp_rdmsr(u32 msr) noexcept {
    u32 lo = 0u;
    u32 hi = 0u;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return as<u64>(lo) | (as<u64>(hi) << 32);
}

[[nodiscard]] bool lp_is_hypervisor() noexcept {
    u32 eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    lp_cpuid(1u, 0u, eax, ebx, ecx, edx);
    return (ecx & (u32{1} << 31)) != 0u;
}

[[nodiscard]] i32 read_intel_cpu_temp_c() noexcept {
    u32 eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    lp_cpuid(0u, 0u, eax, ebx, ecx, edx);
    if (eax < 6u) return -1;
    lp_cpuid(6u, 0u, eax, ebx, ecx, edx);
    if ((eax & 1u) == 0u) return -1; // No Digital Thermal Sensor

    // IA32_TEMPERATURE_TARGET (0x1A2) bits [23:16] = TjMax; default 100 C.
    const u64 target = lp_rdmsr(0x1A2u);
    const i32 tj_max_raw = as<i32>((target >> 16) & 0xFFu);
    const i32 tj_max = (tj_max_raw >= 60 && tj_max_raw <= 125) ? tj_max_raw : 100;

    // IA32_THERM_STATUS (0x19C): bit 31 = Reading Valid, bits [22:16] = Digital Readout delta.
    const u64 st = lp_rdmsr(0x19Cu);
    if ((st & (1ULL << 31)) == 0u) return -1;
    const i32 delta = as<i32>((st >> 16) & 0x7Fu);
    const i32 temp = tj_max - delta;
    return (temp >= 0 && temp <= 130) ? temp : -1;
}

[[nodiscard]] i32 read_amd_zen_temp_c() noexcept {
    // AMD Ryzen SMN thermal register 0x00059800 via root complex CF8/CFC indirect config pair 0xB8/0xBC.
    lp_outl(0xCF8u, 0x800000B8u);
    lp_outl(0xCFCu, 0x00059800u);
    lp_outl(0xCF8u, 0x800000BCu);
    const u32 thm = lp_inl(0xCFCu);
    if (thm == 0u || thm == 0xFFFFFFFFu) return -1;
    u32 cur_tmp = (thm >> 21) & 0x7FFu;
    i32 temp_c = as<i32>(cur_tmp / 8u);
    if ((thm & (1u << 19)) != 0u) {
        temp_c -= 49; // kTctl range adjustment bit
    }
    return (temp_c >= 0 && temp_c <= 130) ? temp_c : -1;
}

void probe_acpi_ec_power(LaptopTelemetrySnapshot& out) noexcept {
    // Non-blocking ACPI Embedded Controller status port check (0x66).
    const u8 st = lp_inb(0x66u);
    if (st == 0xFFu) {
        return;
    }
    // Wait briefly if EC is idle so we never block UI threads.
    if ((st & 0x02u) != 0u) {
        return;
    }
    out.ac_online = true;
}

constinit IrqSpinLock g_thermal_lock{};
constinit u64 g_last_thermal_ns = 0u;
constinit i32 g_cached_temp_c = -1;
constinit bool g_thermal_sampled = false;

} // namespace

LaptopTelemetrySnapshot sample_laptop_telemetry(u8 current_backlight_pct) noexcept {
    LaptopTelemetrySnapshot snap{};
    snap.backlight_percent = (current_backlight_pct <= 100u) ? current_backlight_pct : 100u;

    const u64 freq_hz = monotonic_freq_hz();
    if (freq_hz >= 1000000ULL) {
        snap.cpu_freq_mhz = as<u32>(freq_hz / 1000000ULL);
    }

    if (!lp_is_hypervisor()) {
        IrqSpinLockGuard guard(g_thermal_lock);
        const u64 now_ns = monotonic_ns();
        if (!g_thermal_sampled || now_ns == 0u || (now_ns - g_last_thermal_ns) >= 500000000ULL) {
            u32 eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
            lp_cpuid(0u, 0u, eax, ebx, ecx, edx);
            const bool is_intel = (ebx == 0x756E6547u && edx == 0x49656E69u && ecx == 0x6C65746Eu); // "GenuineIntel"
            const bool is_amd = (ebx == 0x68747541u && edx == 0x69746E65u && ecx == 0x444D4163u);   // "AuthenticAMD"
            if (is_intel) {
                g_cached_temp_c = read_intel_cpu_temp_c();
            } else if (is_amd) {
                g_cached_temp_c = read_amd_zen_temp_c();
            }
            probe_acpi_ec_power(snap);
            g_last_thermal_ns = now_ns;
            g_thermal_sampled = true;
        }
        snap.cpu_temp_c = g_cached_temp_c;
    }
    return snap;
}

void system_power_off() noexcept {
    const AcpiInfo& acpi = x86_64_acpi_info();
    if (acpi.pm1a_cnt_blk != 0u) {
        if (acpi.smi_cmd_port != 0u && acpi.acpi_enable_val != 0u &&
            (lp_inw(as<u16>(acpi.pm1a_cnt_blk)) & 1u) == 0u) {
            lp_outb(as<u16>(acpi.smi_cmd_port), acpi.acpi_enable_val);
            for (u32 i = 0u; i < 10000u; ++i) {
                if ((lp_inw(as<u16>(acpi.pm1a_cnt_blk)) & 1u) != 0u) break;
                cpu_relax();
            }
        }
        if (acpi.has_s5) {
            const u16 val_a = encode_acpi_pm1_s5_control(acpi.s5_slp_typa);
            lp_outw(as<u16>(acpi.pm1a_cnt_blk), val_a);
            if (acpi.pm1b_cnt_blk != 0u) {
                const u16 val_b = encode_acpi_pm1_s5_control(acpi.s5_slp_typb);
                lp_outw(as<u16>(acpi.pm1b_cnt_blk), val_b);
            }
        }
    }
    if (lp_is_hypervisor()) {
        lp_outw(0x604u, 0x2000u);  // QEMU PIIX4/ICH9 ACPI S5
        lp_outw(0xB004u, 0x2000u); // Bochs/older QEMU
    }
    halt_forever();
}

void system_reboot() noexcept {
    const AcpiInfo& acpi = x86_64_acpi_info();
    if (acpi.has_reset_reg && acpi.reset_reg_addr != 0u) {
        if (acpi.reset_reg_space == 1u) {
            lp_outb(as<u16>(acpi.reset_reg_addr), acpi.reset_value);
        } else if (acpi.reset_reg_space == 0u) {
            auto mr = mmu_map_mmio(acpi.reset_reg_addr, 16u);
            if (mr.is_ok()) {
                *static_cast<volatile u8*>(mr.value()) = acpi.reset_value;
            }
        }
        for (u32 i = 0u; i < 100000u; ++i) {
            cpu_relax();
        }
    }
    lp_outb(0xCF9u, 0x06u);
    for (u32 i = 0u; i < 100000u; ++i) {
        cpu_relax();
    }
    lp_outb(0x64u, 0xFEu); // Legacy i8042 CPU reset line
    halt_forever();
}

#else

LaptopTelemetrySnapshot sample_laptop_telemetry(u8 current_backlight_pct) noexcept {
    LaptopTelemetrySnapshot snap{};
    snap.backlight_percent = (current_backlight_pct <= 100u) ? current_backlight_pct : 100u;
    return snap;
}

void system_power_off() noexcept {
#if defined(KEEL_FREESTANDING)
    halt_forever();
#endif
}

void system_reboot() noexcept {
#if defined(KEEL_FREESTANDING)
    halt_forever();
#endif
}

#endif // KEEL_FREESTANDING && __x86_64__

} // namespace keel::bare
