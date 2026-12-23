#include "keel/atomic.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/fdt.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/sched.h"
#include "keel/bare/smp.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

const FdtSummary& riscv64_fdt_summary() noexcept;
void smp_handle_resched_ipi() noexcept;
void smp_handle_call_ipi() noexcept;

inline constexpr u32 kRiscvImsicIrqBase = 128u;

namespace {

// OpenSBI Extension IDs
constexpr u64 kSbiEidTimer = 0x54494D45ULL;
constexpr u64 kSbiEidIpi   = 0x735049ULL;

// Supervisor Interrupt Enable/Pending bits
constexpr u64 kSieSsie = u64{1} << 1;
constexpr u64 kSieStie = u64{1} << 5;
constexpr u64 kSieSeie = u64{1} << 9;

// RISC-V AIA Supervisor Indirect CSRs (Smaia/Ssaia)
constexpr u64 kImsicEidelivery  = 0x70ULL;
constexpr u64 kImsicEithreshold = 0x72ULL;
constexpr u64 kImsicEieBase     = 0xC0ULL;

constexpr u32 kIpiBitResched = 1u << 0;
constexpr u32 kIpiBitCall    = 1u << 1;

constinit bool g_use_imsic = false;
constinit u64 g_plic_phys = 0u;
constinit u32 g_timer_hz = 0u;
constinit u64 g_reload_ticks = 0u;
constinit u64 g_next_deadline[kMaxCpus]{};
constinit Atomic<u32> g_ipi_pending_mask[kMaxCpus]{};
constinit IrqSpinLock g_plic_lock{};

void sbi_set_timer(u64 stime_value) noexcept {
    register u64 a0 asm("a0") = stime_value;
    register u64 a6 asm("a6") = 0u;
    register u64 a7 asm("a7") = kSbiEidTimer;
    asm volatile("ecall" : "+r"(a0) : "r"(a6), "r"(a7) : "a1", "memory");
}

void sbi_send_ipi(u64 hart_mask, u64 hart_mask_base) noexcept {
    register u64 a0 asm("a0") = hart_mask;
    register u64 a1 asm("a1") = hart_mask_base;
    register u64 a6 asm("a6") = 0u;
    register u64 a7 asm("a7") = kSbiEidIpi;
    asm volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a6), "r"(a7) : "memory");
}

void imsic_csr_write(u64 reg, u64 val) noexcept {
    // 0x150 = siselect, 0x151 = sireg
    asm volatile("csrw 0x150, %0\ncsrw 0x151, %1\n" : : "r"(reg), "r"(val) : "memory");
}

void imsic_csr_set(u64 reg, u64 mask) noexcept {
    asm volatile("csrw 0x150, %0\ncsrs 0x151, %1\n" : : "r"(reg), "r"(mask) : "memory");
}

void imsic_csr_clear(u64 reg, u64 mask) noexcept {
    asm volatile("csrw 0x150, %0\ncsrc 0x151, %1\n" : : "r"(reg), "r"(mask) : "memory");
}

[[nodiscard]] volatile u32* plic32(u32 off) noexcept {
    return reinterpret_cast<volatile u32*>(as<usize>(reinterpret_cast<usize>(phys_to_virt(g_plic_phys + off))));
}

[[nodiscard]] u32 plic_s_ctx_for_cpu(u32 cpu_id) noexcept {
    return 2u * cpu_by_id(cpu_id).hw_id + 1u;
}

struct ImsicOpCtx {
    u32 eiid = 0u;
    bool enable = false;
};

void imsic_apply_eiid_local(u32 eiid, bool enable) noexcept {
    if (eiid == 0u || eiid >= 256u) return;
    // RV64: each eie[2*k] covers 64 interrupt identities.
    const u64 sel = kImsicEieBase + as<u64>((eiid / 64u) * 2u);
    const u64 bit = u64{1} << (eiid % 64u);
    if (enable) {
        imsic_csr_set(sel, bit);
    } else {
        imsic_csr_clear(sel, bit);
    }
}

void imsic_remote_op_cb(void* raw) noexcept {
    auto* ctx = static_cast<ImsicOpCtx*>(raw);
    if (ctx) {
        imsic_apply_eiid_local(ctx->eiid, ctx->enable);
    }
}

constinit Atomic<u32> g_imsic_op_target{Limits<u32>::kMax};
constinit ImsicOpCtx g_imsic_op_ctx{};

void imsic_targeted_cb(void* /*unused*/) noexcept {
    if (current_cpu_id() == g_imsic_op_target.load(MemoryOrder::Acquire)) {
        imsic_apply_eiid_local(g_imsic_op_ctx.eiid, g_imsic_op_ctx.enable);
    }
}

} // namespace

void riscv64_init_local_irq() noexcept {
    if (g_use_imsic) {
        // Enable Supervisor-mode IMSIC delivery with threshold 0 (all EIIDs 1..N unmasked when eie bit is set).
        imsic_csr_write(kImsicEithreshold, 0u);
        imsic_csr_write(kImsicEidelivery, 1u);
    }
    if (g_plic_phys != 0u) {
        const u32 ctx = plic_s_ctx_for_cpu(current_cpu_id());
        *plic32(0x200000u + ctx * 0x1000u) = 0u; // Priority threshold = 0
    }
    const u64 sie_mask = kSieSsie | kSieStie | kSieSeie;
    asm volatile("csrs sie, %0" : : "r"(sie_mask) : "memory");
}

Error riscv64_imsic_enable_eiid_on_cpu(u32 cpu_id, u32 eiid) noexcept {
    if (!g_use_imsic || eiid == 0u || eiid >= 256u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    if (cpu_id == current_cpu_id()) {
        imsic_apply_eiid_local(eiid, true);
        return Error::ok();
    }
    if (cpu_id >= kMaxCpus || !cpu_by_id(cpu_id).online.load(MemoryOrder::Acquire)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (!local_irqs_enabled() || in_irq_context()) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    g_imsic_op_ctx = ImsicOpCtx{eiid, true};
    g_imsic_op_target.store(cpu_id, MemoryOrder::Release);
    const Error e = smp_call_on_others_sync(&imsic_targeted_cb, nullptr);
    g_imsic_op_target.store(Limits<u32>::kMax, MemoryOrder::Release);
    return e;
}

void riscv64_imsic_disable_eiid_on_cpu(u32 cpu_id, u32 eiid) noexcept {
    if (!g_use_imsic || eiid == 0u || eiid >= 256u) {
        return;
    }
    if (cpu_id == current_cpu_id()) {
        imsic_apply_eiid_local(eiid, false);
        return;
    }
    if (online_cpu_count() > 1u && local_irqs_enabled() && !in_irq_context()) {
        ImsicOpCtx ctx{eiid, false};
        keel::discard(smp_call_on_others_sync(&imsic_remote_op_cb, &ctx));
    }
}

Error irq_init_controller() noexcept {
    const FdtSummary& fdt = riscv64_fdt_summary();
    g_use_imsic = (fdt.imsic_s_base != 0u);
    g_plic_phys = fdt.plic_base;

    if (g_plic_phys != 0u) {
        // Disable all PLIC sources (1..95) on context 1 initially.
        const u32 ctx = plic_s_ctx_for_cpu(current_cpu_id());
        for (u32 i = 0u; i < 3u; ++i) {
            *plic32(0x002000u + ctx * 0x80u + i * 4u) = 0u;
        }
    }

    riscv64_init_local_irq();
    return Error::ok();
}

Error smp_send_ipi(u32 target_cpu_id, IpiKind kind) noexcept {
    if (target_cpu_id >= kMaxCpus || !cpu_by_id(target_cpu_id).online.load(MemoryOrder::Acquire)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u32 bit = (kind == IpiKind::CallFunction) ? kIpiBitCall : kIpiBitResched;
    g_ipi_pending_mask[target_cpu_id].fetch_or(bit, MemoryOrder::AcqRel);
    const u32 target_hart = cpu_by_id(target_cpu_id).hw_id;
    const u64 base = as<u64>(target_hart & ~63u);
    const u64 mask = u64{1} << (target_hart & 63u);
    sbi_send_ipi(mask, base);
    return Error::ok();
}

void smp_broadcast_ipi_others(IpiKind kind) noexcept {
    const u32 me = current_cpu_id();
    const u32 bit = (kind == IpiKind::CallFunction) ? kIpiBitCall : kIpiBitResched;
    const u32 n = online_cpu_count();
    u64 mask0 = 0u;
    for (u32 i = 0u; i < n && i < kMaxCpus; ++i) {
        if (i == me || !cpu_by_id(i).online.load(MemoryOrder::Acquire)) {
            continue;
        }
        g_ipi_pending_mask[i].fetch_or(bit, MemoryOrder::AcqRel);
        const u32 hid = cpu_by_id(i).hw_id;
        if (hid < 64u) {
            mask0 |= (u64{1} << hid);
        } else {
            sbi_send_ipi(u64{1} << (hid & 63u), as<u64>(hid & ~63u));
        }
    }
    if (mask0 != 0u) {
        sbi_send_ipi(mask0, 0u);
    }
}

void arch_smp_broadcast_call_ipi() noexcept {
    smp_broadcast_ipi_others(IpiKind::CallFunction);
}

Error irq_enable_line(u32 irq_num, u8 /*priority*/) noexcept {
    if (irq_num >= kMaxIrqVectors) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (irq_num >= kRiscvImsicIrqBase) {
        const u32 eiid = irq_num - kRiscvImsicIrqBase;
        return g_use_imsic ? (eiid > 0u && eiid < 256u ? Error::ok() : Error{ErrorCode::InvalidArgument, 0})
                           : Error{ErrorCode::NotSupported, 0};
    }
    if (g_plic_phys == 0u || irq_num == 0u || irq_num >= 96u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    IrqSpinLockGuard guard(g_plic_lock);
    *plic32(irq_num * 4u) = 1u; // Priority = 1
    const u32 ctx = plic_s_ctx_for_cpu(0u);
    const u32 reg = 0x002000u + ctx * 0x80u + (irq_num / 32u) * 4u;
    *plic32(reg) = *plic32(reg) | (u32{1} << (irq_num & 31u));
    return Error::ok();
}

Error irq_disable_line(u32 irq_num) noexcept {
    if (irq_num >= kMaxIrqVectors) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    if (irq_num >= kRiscvImsicIrqBase) {
        return Error::ok(); // Handled by board free_msi_vector() -> riscv64_imsic_disable_eiid_on_cpu()
    }
    if (g_plic_phys == 0u || irq_num == 0u || irq_num >= 96u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    IrqSpinLockGuard guard(g_plic_lock);
    const u32 ctx = plic_s_ctx_for_cpu(0u);
    const u32 reg = 0x002000u + ctx * 0x80u + (irq_num / 32u) * 4u;
    *plic32(reg) = *plic32(reg) & ~(u32{1} << (irq_num & 31u));
    return Error::ok();
}

Error irq_configure_spi(u32 /*irq_num*/, bool /*edge_triggered*/, u32 /*target_cpu_id*/) noexcept {
    return Error::ok();
}

void riscv64_handle_interrupt(u64 cause_code) noexcept {
    CpuLocal& cpu = current_cpu();
    if (cause_code == 1u) {
        // Supervisor Software Interrupt (IPI)
        asm volatile("csrci sip, 2" ::: "memory");
        const u32 mask = g_ipi_pending_mask[cpu.cpu_id].exchange(0u, MemoryOrder::AcqRel);
        ++cpu.irq_depth;
        cpu.irq_dispatched.fetch_add(1u, MemoryOrder::Relaxed);
        if ((mask & kIpiBitCall) != 0u) {
            smp_handle_call_ipi();
        }
        if ((mask & kIpiBitResched) != 0u) {
            smp_handle_resched_ipi();
        }
        --cpu.irq_depth;
        return;
    }

    if (cause_code == 5u) {
        // Supervisor Timer Interrupt
        const u64 now = monotonic_ticks();
        u64 next = g_next_deadline[cpu.cpu_id] + g_reload_ticks;
        if (next <= now) {
            next = now + g_reload_ticks;
        }
        g_next_deadline[cpu.cpu_id] = next;
        sbi_set_timer(next);
        ++cpu.irq_depth;
        cpu.irq_dispatched.fetch_add(1u, MemoryOrder::Relaxed);
        cpu.timer_ticks.fetch_add(1u, MemoryOrder::Relaxed);
        sched_timer_tick();
        --cpu.irq_depth;
        return;
    }

    if (cause_code == 9u) {
        // Supervisor External Interrupt (IMSIC stopei and/or PLIC claim)
        if (g_use_imsic) {
            for (;;) {
                u64 topei = 0u;
                // 0x15C = stopei (atomic read-and-claim)
                asm volatile("csrrw %0, 0x15C, zero" : "=r"(topei) :: "memory");
                if (topei == 0u) {
                    break;
                }
                const u32 eiid = as<u32>((topei >> 16) & 0x7FFu);
                if (eiid > 0u && kRiscvImsicIrqBase + eiid < kMaxIrqVectors) {
                    keel::discard(irq_dispatch(kRiscvImsicIrqBase + eiid));
                }
            }
        }
        if (g_plic_phys != 0u) {
            const u32 ctx = plic_s_ctx_for_cpu(cpu.cpu_id);
            volatile u32* claim = plic32(0x200004u + ctx * 0x1000u);
            for (;;) {
                const u32 irq = *claim;
                if (irq == 0u) break;
                keel::discard(irq_dispatch(irq));
                *claim = irq;
            }
        }
    }
}

Error riscv64_start_local_timer() noexcept {
    if (g_reload_ticks == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    const u32 cid = current_cpu_id();
    const u64 next = monotonic_ticks() + g_reload_ticks;
    if (cid < kMaxCpus) {
        g_next_deadline[cid] = next;
    }
    sbi_set_timer(next);
    asm volatile("csrs sie, %0" : : "r"(kSieStie) : "memory");
    local_irq_enable();
    return Error::ok();
}

Error timer_init_periodic(u32 hz) noexcept {
    if (hz == 0u || hz > 100000u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u64 freq = monotonic_freq_hz();
    if (freq == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    const u64 raw_reload = freq / as<u64>(hz);
    g_reload_ticks = (raw_reload == 0u) ? 1u : raw_reload;
    g_timer_hz = hz;
    return riscv64_start_local_timer();
}

u32 timer_freq_hz() noexcept {
    return g_timer_hz;
}

} // namespace keel::bare
