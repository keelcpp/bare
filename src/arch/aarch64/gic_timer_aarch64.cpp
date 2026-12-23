#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/fdt.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/sched.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

const FdtSummary& aarch64_fdt_summary() noexcept;
void smp_handle_resched_ipi() noexcept;
void smp_handle_call_ipi() noexcept;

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
constexpr u32 kGicdICfgr     = 0xC00u;
constexpr u32 kGicdSgir      = 0xF00u;

constexpr u32 kGiccCtlr = 0x000u;
constexpr u32 kGiccPmr  = 0x004u;
constexpr u32 kGiccBpr  = 0x008u;
constexpr u32 kGiccIar  = 0x00Cu;
constexpr u32 kGiccEoir = 0x010u;

constexpr u32 kSgiReschedule   = 0u;
constexpr u32 kSgiCallFunction = 1u;
constexpr u32 kArmVirtTimerIrq = 27u; // PPI 11 (Virtual Timer CNTV)

constinit u64 g_gicd_phys = kDefaultGicdPhys;
constinit u64 g_gicc_phys = kDefaultGiccPhys;
constinit u32 g_max_irqs = 256u;
constinit u32 g_timer_hz = 0u;
constinit u64 g_reload_ticks = 0u;
constinit bool g_timer_registered = false;
constinit bool g_sgis_registered = false;
constinit u8 g_cpu_gic_mask[kMaxCpus]{};
constinit IrqSpinLock g_gicd_lock{};

void sgi_resched_isr(u32 /*irq_num*/, void* /*ctx*/) noexcept {
    smp_handle_resched_ipi();
}

void sgi_call_isr(u32 /*irq_num*/, void* /*ctx*/) noexcept {
    smp_handle_call_ipi();
}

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
    sched_timer_tick();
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

    // 4. Register SGI handlers (Reschedule=0, CallFunction=1).
    if (!g_sgis_registered) {
        const Error e0 = irq_register(kSgiReschedule, &sgi_resched_isr, nullptr);
        if (e0.is_err()) return e0;
        const Error e1 = irq_register(kSgiCallFunction, &sgi_call_isr, nullptr);
        if (e1.is_err()) return e1;
        g_sgis_registered = true;
    }

    // 5. Enable Group 0 & Group 1 distributor forwarding.
    *gicd32(kGicdCtlr) = 0x3u;

    // 6. Initialize the boot CPU's banked PPI/SGI state and GICC interface.
    aarch64_init_local_gic();
    return Error::ok();
}

void aarch64_init_local_gic() noexcept {
    // Record this CPU's banked GICv2 target bitmask (GICD_ITARGETSR0..3).
    u8 mask = as<u8>(*gicd32(kGicdITargets) & 0xFFu);
    if (mask == 0u && current_cpu_id() < 8u) {
        mask = as<u8>(u32{1} << current_cpu_id());
    }
    if (current_cpu_id() < kMaxCpus) {
        g_cpu_gic_mask[current_cpu_id()] = mask;
    }
    // Mask unused banked PPIs 16..31, enable SGIs 0..1, clear pending SGIs/PPIs, set default priorities.
    *gicd32(kGicdIcEnabler) = 0xFFFF0000u;
    *gicd32(kGicdIsEnabler) = 0x00000003u;
    *gicd32(kGicdIcPendr) = 0xFFFFFFFFu;
    for (u32 i = 0u; i < 32u; i += 4u) {
        *gicd32(kGicdIPriority + i) = 0x80808080u;
    }
    *gicc32(kGiccPmr) = 0xFFu;
    *gicc32(kGiccBpr) = 0u;
    *gicc32(kGiccCtlr) = 0x3u;
    asm volatile("dsb sy\nisb\n" ::: "memory");
}

Error smp_send_ipi(u32 target_cpu_id, IpiKind kind) noexcept {
    if (target_cpu_id >= kMaxCpus || !cpu_by_id(target_cpu_id).online.load(MemoryOrder::Acquire)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u8 mask = g_cpu_gic_mask[target_cpu_id];
    if (mask == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    const u32 sgi_id = (kind == IpiKind::CallFunction) ? kSgiCallFunction : kSgiReschedule;
    asm volatile("dsb ishst" ::: "memory");
    *gicd32(kGicdSgir) = (as<u32>(mask) << 16) | sgi_id;
    asm volatile("dsb ishst\nisb\n" ::: "memory");
    return Error::ok();
}

void smp_broadcast_ipi_others(IpiKind kind) noexcept {
    const u32 sgi_id = (kind == IpiKind::CallFunction) ? kSgiCallFunction : kSgiReschedule;
    asm volatile("dsb ishst" ::: "memory");
    // TargetListFilter = 0b01 -> forward to all PEs except the requesting PE.
    *gicd32(kGicdSgir) = (u32{1} << 24) | sgi_id;
    asm volatile("dsb ishst\nisb\n" ::: "memory");
}

void arch_smp_broadcast_call_ipi() noexcept {
    smp_broadcast_ipi_others(IpiKind::CallFunction);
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

Error irq_configure_spi(u32 irq_num, bool edge_triggered, u32 target_cpu_id) noexcept {
    if (irq_num < 32u || irq_num >= g_max_irqs) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(g_gicd_lock);

    // Configure trigger mode in GICD_ICFGR (2 bits per interrupt: 0b10 = edge, 0b00 = level).
    const u32 cfg_off = kGicdICfgr + (irq_num / 16u) * 4u;
    const u32 cfg_shift = (irq_num % 16u) * 2u;
    u32 cfg = *gicd32(cfg_off);
    cfg &= ~(u32{0x3u} << cfg_shift);
    if (edge_triggered) {
        cfg |= (u32{0x2u} << cfg_shift);
    }
    *gicd32(cfg_off) = cfg;

    // Route SPI to target CPU via GICD_ITARGETSR when known.
    if (target_cpu_id < kMaxCpus && g_cpu_gic_mask[target_cpu_id] != 0u) {
        const u32 tgt_off = kGicdITargets + (irq_num & ~3u);
        const u32 tgt_shift = (irq_num & 3u) * 8u;
        u32 tgt = *gicd32(tgt_off);
        tgt &= ~(u32{0xFFu} << tgt_shift);
        tgt |= (as<u32>(g_cpu_gic_mask[target_cpu_id]) << tgt_shift);
        *gicd32(tgt_off) = tgt;
    }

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
