#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/fdt.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

const FdtSummary& aarch64_fdt_summary() noexcept;

namespace {

constexpr u64 kDefaultGicdPhys = 0x08000000ULL;
constexpr u64 kDefaultGiccPhys = 0x08010000ULL;

constexpr u32 kGicdCtlr      = 0x000u;
constexpr u32 kGicdTyper     = 0x004u;
constexpr u32 kGicdIsEnabler = 0x100u;
constexpr u32 kGicdIcEnabler = 0x180u;
constexpr u32 kGicdIcPendr   = 0x280u;
constexpr u32 kGicdIPriority = 0x400u;
constexpr u32 kGicdITargets  = 0x800u;

constexpr u32 kGiccCtlr = 0x000u;
constexpr u32 kGiccPmr  = 0x004u;
constexpr u32 kGiccBpr  = 0x008u;
constexpr u32 kGiccIar  = 0x00Cu;
constexpr u32 kGiccEoir = 0x010u;

constexpr u32 kArmVirtTimerIrq = 27u; // PPI 11 (Virtual Timer CNTV)

constinit u64 g_gicd_phys = kDefaultGicdPhys;
constinit u64 g_gicc_phys = kDefaultGiccPhys;
constinit u32 g_max_irqs = 256u;
constinit u32 g_timer_hz = 0u;
constinit u64 g_reload_ticks = 0u;
constinit bool g_timer_registered = false;
constinit IrqSpinLock g_gicd_lock{};

[[nodiscard]] volatile u32* gicd32(u32 off) noexcept {
    return reinterpret_cast<volatile u32*>(as<usize>(reinterpret_cast<usize>(phys_to_virt(g_gicd_phys + off))));
}

[[nodiscard]] volatile u32* gicc32(u32 off) noexcept {
    return reinterpret_cast<volatile u32*>(as<usize>(reinterpret_cast<usize>(phys_to_virt(g_gicc_phys + off))));
}

void write_irq_priority(u32 irq_num, u8 priority) noexcept {
    const u32 reg_off = kGicdIPriority + (irq_num & ~3u);
    const u32 shift = (irq_num & 3u) * 8u;
    volatile u32* reg = gicd32(reg_off);
    u32 val = *reg;
    val &= ~(0xFFu << shift);
    val |= (as<u32>(priority) << shift);
    *reg = val;
}

void arm_timer_isr(u32 /*irq_num*/, void* /*ctx*/) noexcept {
    current_cpu().timer_ticks.fetch_add(1u, MemoryOrder::Relaxed);
    const u64 reload = g_reload_ticks;
    asm volatile(
        "msr cntv_tval_el0, %0\n"
        "isb\n"
        :
        : "r"(reload)
        : "memory"
    );
}

} // namespace

void aarch64_init_local_gic() noexcept;

Error irq_init_controller() noexcept {
    const FdtSummary& fdt = aarch64_fdt_summary();
    g_gicd_phys = (fdt.gicd_base != 0u) ? fdt.gicd_base : kDefaultGicdPhys;
    g_gicc_phys = (fdt.gicc_base != 0u) ? fdt.gicc_base : kDefaultGiccPhys;

    // 1. Disable distributor while configuring global SPI routing and priorities.
    *gicd32(kGicdCtlr) = 0u;
    const u32 typer = *gicd32(kGicdTyper);
    const u32 lines = 32u * ((typer & 0x1Fu) + 1u);
    g_max_irqs = (lines > kMaxIrqVectors) ? kMaxIrqVectors : lines;

    // Read boot CPU target bitmask from GICD_ITARGETSR0 (banked per CPU on GICv2).
    u32 self_target = *gicd32(kGicdITargets) & 0xFFu;
    if (self_target == 0u) {
        self_target = 0x01u;
    }
    const u32 target_word = self_target * 0x01010101u;

    // 2. Disable and clear pending SPIs (INTID 32..max).
    for (u32 i = 32u; i < g_max_irqs; i += 32u) {
        const u32 idx = (i / 32u) * 4u;
        *gicd32(kGicdIcEnabler + idx) = 0xFFFFFFFFu;
        *gicd32(kGicdIcPendr + idx) = 0xFFFFFFFFu;
    }

    // 3. Default all interrupt priorities to 0x80 and route all SPIs to boot CPU.
    for (u32 i = 0u; i < g_max_irqs; i += 4u) {
        *gicd32(kGicdIPriority + i) = 0x80808080u;
    }
    for (u32 i = 32u; i < g_max_irqs; i += 4u) {
        *gicd32(kGicdITargets + i) = target_word;
    }

    // 4. Enable Group 0 & Group 1 distributor forwarding.
    *gicd32(kGicdCtlr) = 0x3u;

    // 5. Initialize the boot CPU's banked PPI/SGI state and GICC interface.
    aarch64_init_local_gic();
    return Error::ok();
}

void aarch64_init_local_gic() noexcept {
    // Mask unused banked PPIs 16..31, clear pending SGIs/PPIs, set default priorities.
    *gicd32(kGicdIcEnabler) = 0xFFFF0000u;
    *gicd32(kGicdIcPendr) = 0xFFFFFFFFu;
    for (u32 i = 0u; i < 32u; i += 4u) {
        *gicd32(kGicdIPriority + i) = 0x80808080u;
    }
    *gicc32(kGiccPmr) = 0xFFu;
    *gicc32(kGiccBpr) = 0u;
    *gicc32(kGiccCtlr) = 0x3u;
    asm volatile("dsb sy\nisb\n" ::: "memory");
}

Error irq_enable_line(u32 irq_num, u8 priority) noexcept {
    if (irq_num >= g_max_irqs) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(g_gicd_lock);
    write_irq_priority(irq_num, priority);
    *gicd32(kGicdIsEnabler + (irq_num / 32u) * 4u) = u32{1} << (irq_num & 31u);
    asm volatile("dsb sy\nisb\n" ::: "memory");
    return Error::ok();
}

Error irq_disable_line(u32 irq_num) noexcept {
    if (irq_num >= g_max_irqs) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(g_gicd_lock);
    *gicd32(kGicdIcEnabler + (irq_num / 32u) * 4u) = u32{1} << (irq_num & 31u);
    asm volatile("dsb sy\nisb\n" ::: "memory");
    return Error::ok();
}

void aarch64_handle_irq() noexcept {
    const u32 iar = *gicc32(kGiccIar);
    const u32 int_id = iar & 0x3FFu;
    if (int_id >= 1020u) {
        return; // Spurious interrupt
    }
    keel::discard(irq_dispatch(int_id));
    *gicc32(kGiccEoir) = iar;
    asm volatile("dsb sy\n" ::: "memory");
}

Error aarch64_start_local_timer() noexcept {
    const Error en_err = irq_enable_line(kArmVirtTimerIrq, 0x80u);
    if (en_err.is_err()) {
        return en_err;
    }

    const u64 reload = g_reload_ticks;
    const u64 ctl = 1ULL; // ENABLE=1, IMASK=0
    asm volatile(
        "msr cntv_tval_el0, %0\n"
        "msr cntv_ctl_el0, %1\n"
        "isb\n"
        :
        : "r"(reload), "r"(ctl)
        : "memory"
    );

    local_irq_enable();
    return Error::ok();
}

Error timer_init_periodic(u32 hz) noexcept {
    if (hz == 0u || hz > 100000u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 cntfrq = monotonic_freq_hz();
    if (cntfrq == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    const u64 raw_reload = cntfrq / as<u64>(hz);
    g_reload_ticks = (raw_reload == 0u) ? 1u : raw_reload;
    g_timer_hz = hz;

    if (g_timer_registered) {
        keel::discard(irq_unregister(kArmVirtTimerIrq));
        g_timer_registered = false;
    }
    const Error reg_err = irq_register(kArmVirtTimerIrq, &arm_timer_isr, nullptr);
    if (reg_err.is_err()) {
        return reg_err;
    }
    g_timer_registered = true;

    return aarch64_start_local_timer();
}

u32 timer_freq_hz() noexcept {
    return g_timer_hz;
}

} // namespace keel::bare
