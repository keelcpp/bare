#include "keel/bare/acpi.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/sched.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"
#include "mmu_x86_64_init.h"

namespace keel::bare {

const AcpiInfo& x86_64_acpi_info() noexcept;
void smp_handle_resched_ipi() noexcept;
void smp_handle_call_ipi() noexcept;

namespace {

constexpr u32 kMsrApicBase = 0x1Bu;
constexpr u32 kMsrX2ApicBase = 0x800u;

constexpr u32 kLapicId       = 0x020u;
constexpr u32 kLapicTpr      = 0x080u;
constexpr u32 kLapicEoi      = 0x0B0u;
constexpr u32 kLapicSvr      = 0x0F0u;
constexpr u32 kLapicEsr       = 0x280u;
constexpr u32 kLapicIcrLow    = 0x300u;
constexpr u32 kLapicIcrHigh   = 0x310u;
constexpr u32 kLapicLvtTimer  = 0x320u;
constexpr u32 kLapicLvtLint0  = 0x350u;
constexpr u32 kLapicLvtLint1  = 0x360u;
constexpr u32 kLapicLvtError  = 0x370u;
constexpr u32 kLapicTimerInit = 0x380u;
constexpr u32 kLapicTimerCur  = 0x390u;
constexpr u32 kLapicTimerDiv  = 0x3E0u;

constexpr u32 kTimerVector = 32u;
constexpr u32 kGsiVectorBase = 33u;
constexpr u32 kGsiVectorEnd = 64u;
constexpr u32 kIpiRescheduleVector = 240u;
constexpr u32 kIpiCallVector = 241u;
constexpr u32 kSpuriousVector = 255u;

constinit bool g_x2apic = false;
constinit u64 g_lapic_phys = 0xFEE00000ULL;
constinit u64 g_ioapic_phys = 0u;
constinit u32 g_ioapic_max_redirs = 0u;
constinit u32 g_timer_hz = 0u;
constinit u32 g_timer_reload = 0u;
constinit bool g_timer_registered = false;
constinit bool g_ipis_registered = false;

[[nodiscard]] u32 ioapic_read(u32 reg) noexcept {
    if (g_ioapic_phys == 0u) return 0u;
    auto* base = static_cast<volatile u32*>(phys_to_virt(g_ioapic_phys));
    base[0] = reg;
    return base[4];
}

void ioapic_write(u32 reg, u32 val) noexcept {
    if (g_ioapic_phys == 0u) return;
    auto* base = static_cast<volatile u32*>(phys_to_virt(g_ioapic_phys));
    base[0] = reg;
    base[4] = val;
}

void ioapic_init_masked(u64 ioapic_phys) noexcept {
    if (ioapic_phys == 0u) return;
    if (x86_64_ensure_mmio_uc(ioapic_phys, kPageSize).is_err()) return;
    g_ioapic_phys = ioapic_phys;
    const u32 ver = ioapic_read(0x01u);
    g_ioapic_max_redirs = ((ver >> 16) & 0xFFu) + 1u;
    if (g_ioapic_max_redirs > 64u) g_ioapic_max_redirs = 64u;
    for (u32 gsi = 0u; gsi < g_ioapic_max_redirs; ++gsi) {
        const u32 reg_lo = 0x10u + gsi * 2u;
        ioapic_write(reg_lo, 1u << 16); // masked
        ioapic_write(reg_lo + 1u, 0u);
    }
}

void ipi_resched_isr(u32 /*irq_num*/, void* /*ctx*/) noexcept {
    smp_handle_resched_ipi();
}

void ipi_call_isr(u32 /*irq_num*/, void* /*ctx*/) noexcept {
    smp_handle_call_ipi();
}

inline void outb_pic(u16 port, u8 val) noexcept {
    asm volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

inline void io_wait() noexcept {
    outb_pic(0x80u, 0u);
}

[[nodiscard]] u64 rdmsr_lapic(u32 msr) noexcept {
    u32 lo = 0u;
    u32 hi = 0u;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return as<u64>(lo) | (as<u64>(hi) << 32);
}

void wrmsr_lapic(u32 msr, u64 val) noexcept {
    const u32 lo = as<u32>(val & 0xFFFFFFFFULL);
    const u32 hi = as<u32>(val >> 32);
    asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

[[nodiscard]] u32 lapic_read(u32 reg) noexcept {
    if (g_x2apic) {
        return as<u32>(rdmsr_lapic(kMsrX2ApicBase + (reg >> 4)) & 0xFFFFFFFFULL);
    }
    return *reinterpret_cast<const volatile u32*>(as<usize>(reinterpret_cast<usize>(phys_to_virt(g_lapic_phys + reg))));
}

void lapic_write(u32 reg, u32 val) noexcept {
    if (g_x2apic) {
        wrmsr_lapic(kMsrX2ApicBase + (reg >> 4), as<u64>(val));
        return;
    }
    *reinterpret_cast<volatile u32*>(as<usize>(reinterpret_cast<usize>(phys_to_virt(g_lapic_phys + reg)))) = val;
}

void lapic_send_icr(u32 target_apic_id, u32 icr_low) noexcept {
    IrqGuard guard;
    if (g_x2apic) {
        const u64 val = (as<u64>(target_apic_id) << 32) | as<u64>(icr_low);
        wrmsr_lapic(kMsrX2ApicBase + (kLapicIcrLow >> 4), val);
        return;
    }
    lapic_write(kLapicIcrHigh, target_apic_id << 24);
    lapic_write(kLapicIcrLow, icr_low);
    u32 spins = 0u;
    while ((lapic_read(kLapicIcrLow) & (u32{1} << 12)) != 0u && ++spins < 100000u) {
        cpu_relax();
    }
}

void disable_legacy_pic() noexcept {
    // Remap 8259A master/slave to vectors 0x20/0x28 so spurious PIC glitches never collide with CPU exceptions.
    outb_pic(0x20u, 0x11u); io_wait();
    outb_pic(0xA0u, 0x11u); io_wait();
    outb_pic(0x21u, 0x20u); io_wait();
    outb_pic(0xA1u, 0x28u); io_wait();
    outb_pic(0x21u, 0x04u); io_wait();
    outb_pic(0xA1u, 0x02u); io_wait();
    outb_pic(0x21u, 0x01u); io_wait();
    outb_pic(0xA1u, 0x01u); io_wait();
    // Mask all legacy PIC lines.
    outb_pic(0x21u, 0xFFu); io_wait();
    outb_pic(0xA1u, 0xFFu); io_wait();
}

void lapic_timer_isr(u32 /*irq_num*/, void* /*ctx*/) noexcept {
    current_cpu().timer_ticks.fetch_add(1u, MemoryOrder::Relaxed);
    sched_timer_tick();
}

} // namespace

void x86_64_init_local_lapic() noexcept {
    u64 apic_base = rdmsr_lapic(kMsrApicBase);
    if ((apic_base & (1ULL << 11)) == 0u) {
        apic_base |= (1ULL << 11); // Global APIC enable
        wrmsr_lapic(kMsrApicBase, apic_base);
    }

    // Clear task priority, mask LVTs, enable APIC via SVR with spurious vector 255.
    lapic_write(kLapicTpr, 0u);
    lapic_write(kLapicLvtTimer, 1u << 16);
    lapic_write(kLapicLvtLint0, 1u << 16);
    lapic_write(kLapicLvtLint1, 1u << 16);
    lapic_write(kLapicLvtError, 1u << 16);
    lapic_write(kLapicSvr, 0x100u | kSpuriousVector);
    lapic_write(kLapicEsr, 0u);
    lapic_write(kLapicEoi, 0u);

    const u32 hw_id = g_x2apic ? lapic_read(kLapicId) : (lapic_read(kLapicId) >> 24);
    current_cpu().hw_id = hw_id;
}

Error irq_init_controller() noexcept {
    disable_legacy_pic();

    u64 apic_base = rdmsr_lapic(kMsrApicBase);
    if ((apic_base & (1ULL << 11)) == 0u) {
        apic_base |= (1ULL << 11); // Global APIC enable
        wrmsr_lapic(kMsrApicBase, apic_base);
    }
    g_x2apic = (apic_base & (1ULL << 10)) != 0u;

    const AcpiInfo& acpi = x86_64_acpi_info();
    g_lapic_phys = (acpi.lapic_phys != 0u) ? acpi.lapic_phys : (apic_base & 0x000FFFFFFFFFF000ULL);
    if (!g_x2apic) {
        const Error e = x86_64_ensure_mmio_uc(g_lapic_phys, kPageSize);
        if (e.is_err()) {
            return e;
        }
    }

    if (!g_ipis_registered) {
        const Error e0 = irq_register(kIpiRescheduleVector, &ipi_resched_isr, nullptr);
        if (e0.is_err()) return e0;
        const Error e1 = irq_register(kIpiCallVector, &ipi_call_isr, nullptr);
        if (e1.is_err()) return e1;
        g_ipis_registered = true;
    }

    x86_64_init_local_lapic();
    ioapic_init_masked(acpi.ioapic_phys);
    return Error::ok();
}

void x86_64_lapic_send_init(u32 target_apic_id) noexcept {
    // INIT Assert (delivery mode 0b101 = 0x500, level assert = 0x4000).
    lapic_send_icr(target_apic_id, 0x00004500u);
}

void x86_64_lapic_send_sipi(u32 target_apic_id, u8 vector) noexcept {
    // Startup IPI (delivery mode 0b110 = 0x600, level assert = 0x4000).
    lapic_send_icr(target_apic_id, 0x00004600u | as<u32>(vector));
}

Error smp_send_ipi(u32 target_cpu_id, IpiKind kind) noexcept {
    if (target_cpu_id >= kMaxCpus || !cpu_by_id(target_cpu_id).online.load(MemoryOrder::Acquire)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u32 vector = (kind == IpiKind::CallFunction) ? kIpiCallVector : kIpiRescheduleVector;
    lapic_send_icr(cpu_by_id(target_cpu_id).hw_id, 0x00004000u | vector);
    return Error::ok();
}

void smp_broadcast_ipi_others(IpiKind kind) noexcept {
    const u32 vector = (kind == IpiKind::CallFunction) ? kIpiCallVector : kIpiRescheduleVector;
    // Shorthand 0b11 (all excluding self) = 0x000C0000.
    lapic_send_icr(0u, 0x000C4000u | vector);
}

void arch_smp_broadcast_call_ipi() noexcept {
    smp_broadcast_ipi_others(IpiKind::CallFunction);
}

void x86_64_handle_hw_irq(u32 vector) noexcept {
    if (vector == kSpuriousVector) {
        return; // Spurious APIC interrupts must not receive EOI.
    }
    keel::discard(irq_dispatch(vector));
    lapic_write(kLapicEoi, 0u);
}

Error irq_enable_line(u32 irq_num, u8 /*priority*/) noexcept {
    if (irq_num < kTimerVector || irq_num >= kMaxIrqVectors) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (irq_num == kTimerVector) {
        const u32 lvt = lapic_read(kLapicLvtTimer);
        lapic_write(kLapicLvtTimer, lvt & ~(u32{1} << 16));
        return Error::ok();
    }
    if (irq_num >= kGsiVectorBase && irq_num < kGsiVectorEnd && g_ioapic_phys != 0u) {
        const u32 gsi = irq_num - kGsiVectorBase;
        if (gsi < g_ioapic_max_redirs) {
            const u32 reg_lo = 0x10u + gsi * 2u;
            ioapic_write(reg_lo, ioapic_read(reg_lo) & ~(u32{1} << 16));
        }
    }
    return Error::ok();
}

Error irq_disable_line(u32 irq_num) noexcept {
    if (irq_num < kTimerVector || irq_num >= kMaxIrqVectors) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (irq_num == kTimerVector) {
        const u32 lvt = lapic_read(kLapicLvtTimer);
        lapic_write(kLapicLvtTimer, lvt | (u32{1} << 16));
        return Error::ok();
    }
    if (irq_num >= kGsiVectorBase && irq_num < kGsiVectorEnd && g_ioapic_phys != 0u) {
        const u32 gsi = irq_num - kGsiVectorBase;
        if (gsi < g_ioapic_max_redirs) {
            const u32 reg_lo = 0x10u + gsi * 2u;
            ioapic_write(reg_lo, ioapic_read(reg_lo) | (u32{1} << 16));
        }
    }
    return Error::ok();
}

void x86_64_ioapic_configure_gsi(u32 gsi, u8 vector, bool level_triggered, bool active_low, u32 target_cpu_id) noexcept {
    if (g_ioapic_phys == 0u || gsi >= g_ioapic_max_redirs) return;
    u32 lo = as<u32>(vector);
    if (active_low) lo |= (1u << 13);
    if (level_triggered) lo |= (1u << 15);
    lo |= (1u << 16); // start masked until caller calls irq_enable_line
    const u32 apic_id = (target_cpu_id < kMaxCpus) ? cpu_by_id(target_cpu_id).hw_id : 0u;
    const u32 reg_lo = 0x10u + gsi * 2u;
    ioapic_write(reg_lo + 1u, apic_id << 24);
    ioapic_write(reg_lo, lo);
}

Error irq_configure_spi(u32 irq_num, bool edge_triggered, u32 target_cpu_id) noexcept {
    if (irq_num >= kGsiVectorBase && irq_num < kGsiVectorEnd && g_ioapic_phys != 0u) {
        const u32 gsi = irq_num - kGsiVectorBase;
        x86_64_ioapic_configure_gsi(gsi, as<u8>(irq_num), !edge_triggered, !edge_triggered, target_cpu_id);
    }
    return Error::ok();
}

void x86_64_start_local_timer() noexcept {
    // Periodic mode (bit 17), unmasked, vector 32.
    lapic_write(kLapicLvtTimer, (u32{1} << 17) | kTimerVector);
    lapic_write(kLapicTimerDiv, 0x3u);
    lapic_write(kLapicTimerInit, g_timer_reload);

    local_irq_enable();
}

Error timer_init_periodic(u32 hz) noexcept {
    if (hz == 0u || hz > 100000u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 tsc_hz = monotonic_freq_hz();
    if (tsc_hz == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }

    // Calibrate LAPIC timer (divide-by-16) over 10 ms against calibrated TSC.
    lapic_write(kLapicTimerDiv, 0x3u); // Divide by 16
    lapic_write(kLapicLvtTimer, (u32{1} << 16) | kTimerVector); // Masked one-shot
    lapic_write(kLapicTimerInit, 0xFFFFFFFFu);

    const u64 target_tsc = tsc_hz / 100ULL;
    const u64 t0 = monotonic_ticks();
    while ((monotonic_ticks() - t0) < target_tsc) {
        cpu_relax();
    }
    const u32 cur = lapic_read(kLapicTimerCur);
    const u64 t1 = monotonic_ticks();

    const u64 elapsed_lapic = as<u64>(0xFFFFFFFFu - cur);
    u64 dt_tsc = (t1 > t0) ? (t1 - t0) : 1u;
    if (elapsed_lapic == 0u) {
        return Error{ErrorCode::IoError, 0};
    }

    // Overflow-safe computation of lapic_hz = elapsed_lapic * tsc_hz / dt_tsc.
    u64 scaled_lapic = elapsed_lapic;
    while (scaled_lapic > Limits<u64>::kMax / tsc_hz && dt_tsc > 1u) {
        scaled_lapic >>= 1u;
        dt_tsc >>= 1u;
    }
    const u64 lapic_hz = (scaled_lapic * tsc_hz) / dt_tsc;
    const u64 raw_reload = lapic_hz / as<u64>(hz);
    g_timer_reload = (raw_reload < 16u) ? 16u : as<u32>(raw_reload);
    g_timer_hz = hz;

    if (g_timer_registered) {
        keel::discard(irq_unregister(kTimerVector));
        g_timer_registered = false;
    }
    const Error reg_err = irq_register(kTimerVector, &lapic_timer_isr, nullptr);
    if (reg_err.is_err()) {
        return reg_err;
    }
    g_timer_registered = true;

    x86_64_start_local_timer();
    return Error::ok();
}

u32 timer_freq_hz() noexcept {
    return g_timer_hz;
}

} // namespace keel::bare
