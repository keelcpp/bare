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

const FdtSummary& loongarch64_fdt_summary() noexcept;
void smp_handle_resched_ipi() noexcept;
void smp_handle_call_ipi() noexcept;

namespace {

constexpr u32 kIocsrMiscFunc     = 0x420u;
constexpr u32 kIocsrIpiStatus    = 0x1000u;
constexpr u32 kIocsrIpiEnable    = 0x1004u;
constexpr u32 kIocsrIpiClear     = 0x100cu;
constexpr u32 kIocsrIpiSend      = 0x1040u;

constexpr u32 kIocsrExtioiNodeType0 = 0x14a0u;
constexpr u32 kIocsrExtioiIpmap     = 0x14c0u;
constexpr u32 kIocsrExtioiEnable0   = 0x1600u;
constexpr u32 kIocsrExtioiCoreIsr0  = 0x1800u;
constexpr u32 kIocsrExtioiCoreMap0  = 0x1c00u;

constexpr u32 kPchPicMask    = 0x20u;
constexpr u32 kPchPicHtmsiEn = 0x40u;
constexpr u32 kPchPicEdge    = 0x60u;
constexpr u32 kPchPicClr     = 0x80u;
constexpr u32 kPchPicHtvec   = 0x200u;

constexpr u32 kIpiBitResched = 1u << 0;
constexpr u32 kIpiBitCall    = 1u << 1;

constinit u32 g_timer_hz = 0u;
constinit u64 g_timer_cfg = 0u;
constinit u64 g_pch_pic_phys = 0u;
constinit u32 g_pch_pic_lines = 32u;
constinit IrqSpinLock g_eiointc_lock{};

[[nodiscard]] inline volatile u64* pic64(u32 off) noexcept {
    return reinterpret_cast<volatile u64*>(reinterpret_cast<usize>(phys_to_virt(g_pch_pic_phys + off)));
}

[[nodiscard]] inline volatile u32* pic32(u32 off) noexcept {
    return reinterpret_cast<volatile u32*>(reinterpret_cast<usize>(phys_to_virt(g_pch_pic_phys + off)));
}

[[nodiscard]] inline u64 iocsr_read64(u32 reg) noexcept {
    u64 val = 0u;
    asm volatile("iocsrrd.d %0, %1" : "=r"(val) : "r"(reg));
    return val;
}

inline void iocsr_write64(u32 reg, u64 val) noexcept {
    asm volatile("iocsrwr.d %0, %1" : : "r"(val), "r"(reg) : "memory");
}

[[nodiscard]] inline u32 iocsr_read32(u32 reg) noexcept {
    u32 val = 0u;
    asm volatile("iocsrrd.w %0, %1" : "=r"(val) : "r"(reg));
    return val;
}

inline void iocsr_write32(u32 reg, u32 val) noexcept {
    asm volatile("iocsrwr.w %0, %1" : : "r"(val), "r"(reg) : "memory");
}

void send_ipi_raw(u32 hw_id, u32 action_bit) noexcept {
    const u32 cmd = (u32{1} << 31) | ((hw_id & 0x3FFu) << 16) | action_bit;
    iocsr_write32(kIocsrIpiSend, cmd);
}

} // namespace

void loongarch64_init_local_irq() noexcept {
    iocsr_write32(kIocsrIpiEnable, 0xFFFFFFFFu);
    iocsr_write32(kIocsrIpiClear, 0xFFFFFFFFu);
    // Enable HWI0..HWI7 (bits 2..9), TI (bit 11), and IPI (bit 12) in CSR.ECFG.
    u64 ecfg = 0x1BFCULL;
    asm volatile("csrwr %0, 0x4" : "+r"(ecfg) :: "memory");
}

Error loongarch64_eiointc_route_irq(u32 vec, u32 target_cpu_id) noexcept {
    if (vec >= 256u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u32 hw_id = (target_cpu_id < kMaxCpus) ? cpu_by_id(target_cpu_id).hw_id : 0u;
    const u8 node_id = as<u8>((hw_id >> 2u) & 0xFu);
    const u8 core_mask = as<u8>((node_id << 4u) | (u32{1} << (hw_id & 3u)));
    const u32 reg = kIocsrExtioiCoreMap0 + (vec & ~3u);
    const u32 shift = (vec & 3u) * 8u;
    IrqSpinLockGuard guard(g_eiointc_lock);
    u32 cur = iocsr_read32(reg);
    cur &= ~(u32{0xFFu} << shift);
    cur |= (as<u32>(core_mask) << shift);
    // Always write 32-bit aligned word (byte writes to 0x1c00+ are ignored by QEMU la464 eiointc).
    iocsr_write32(reg, cur);
    return Error::ok();
}

Error irq_init_controller() noexcept {
    // Enable LoongArch EXTIOI routing node 0 -> HWI1 (bit 1 = 0x02 across all 8 groups of 32 IRQs).
    iocsr_write32(kIocsrExtioiNodeType0, 0x1u);
    const u64 misc = iocsr_read64(kIocsrMiscFunc) | (u64{1} << 48);
    iocsr_write64(kIocsrMiscFunc, misc);
    iocsr_write64(kIocsrExtioiIpmap, 0x0202020202020202ULL);

    for (u32 i = 0u; i < 4u; ++i) {
        iocsr_write64(kIocsrExtioiEnable0 + i * 8u, 0u);
        iocsr_write64(kIocsrExtioiCoreIsr0 + i * 8u, ~u64{0});
    }

    const FdtSummary& fdt = loongarch64_fdt_summary();
    g_pch_pic_phys = fdt.pch_pic_base;
    g_pch_pic_lines = (fdt.pch_msi_base_vec != 0u && fdt.pch_msi_base_vec <= 64u) ? fdt.pch_msi_base_vec : 32u;
    if (g_pch_pic_phys != 0u) {
        *pic64(kPchPicMask) = ~u64{0};
        const u64 line_mask = (g_pch_pic_lines >= 64u) ? ~u64{0} : ((u64{1} << g_pch_pic_lines) - 1u);
        *pic64(kPchPicHtmsiEn) = line_mask;
        for (u32 w = 0u; w < g_pch_pic_lines; w += 4u) {
            *pic32(kPchPicHtvec + w) = w | ((w + 1u) << 8u) | ((w + 2u) << 16u) | ((w + 3u) << 24u);
        }
        *pic64(kPchPicClr) = ~u64{0};
        for (u32 i = 0u; i < g_pch_pic_lines; ++i) {
            keel::discard(loongarch64_eiointc_route_irq(i, 0u));
        }
    }

    loongarch64_init_local_irq();
    return Error::ok();
}

Error smp_send_ipi(u32 target_cpu_id, IpiKind kind) noexcept {
    if (target_cpu_id >= kMaxCpus || !cpu_by_id(target_cpu_id).online.load(MemoryOrder::Acquire)) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const u32 act = (kind == IpiKind::CallFunction) ? 1u : 0u;
    send_ipi_raw(cpu_by_id(target_cpu_id).hw_id, act);
    return Error::ok();
}

void smp_broadcast_ipi_others(IpiKind kind) noexcept {
    const u32 me = current_cpu_id();
    const u32 n = online_cpu_count();
    const u32 act = (kind == IpiKind::CallFunction) ? 1u : 0u;
    for (u32 i = 0u; i < n && i < kMaxCpus; ++i) {
        if (i == me || !cpu_by_id(i).online.load(MemoryOrder::Acquire)) {
            continue;
        }
        send_ipi_raw(cpu_by_id(i).hw_id, act);
    }
}

void arch_smp_broadcast_call_ipi() noexcept {
    smp_broadcast_ipi_others(IpiKind::CallFunction);
}

Error irq_enable_line(u32 irq_num, u8 /*priority*/) noexcept {
    if (irq_num >= 256u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(g_eiointc_lock);
    if (g_pch_pic_phys != 0u && irq_num < g_pch_pic_lines) {
        *pic64(kPchPicMask) = *pic64(kPchPicMask) & ~(u64{1} << irq_num);
    }
    const u32 reg = kIocsrExtioiEnable0 + (irq_num / 64u) * 8u;
    iocsr_write64(reg, iocsr_read64(reg) | (u64{1} << (irq_num & 63u)));
    return Error::ok();
}

Error irq_disable_line(u32 irq_num) noexcept {
    if (irq_num >= 256u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    IrqSpinLockGuard guard(g_eiointc_lock);
    if (g_pch_pic_phys != 0u && irq_num < g_pch_pic_lines) {
        *pic64(kPchPicMask) = *pic64(kPchPicMask) | (u64{1} << irq_num);
    }
    const u32 reg = kIocsrExtioiEnable0 + (irq_num / 64u) * 8u;
    iocsr_write64(reg, iocsr_read64(reg) & ~(u64{1} << (irq_num & 63u)));
    return Error::ok();
}

Error irq_configure_spi(u32 irq_num, bool edge_triggered, u32 target_cpu_id) noexcept {
    if (irq_num >= 256u) {
        return Error{ErrorCode::InvalidArgument, 0};
    }
    const Error rt_err = loongarch64_eiointc_route_irq(irq_num, target_cpu_id);
    if (rt_err.is_err()) {
        return rt_err;
    }
    if (g_pch_pic_phys != 0u && irq_num < g_pch_pic_lines) {
        IrqSpinLockGuard guard(g_eiointc_lock);
        const u64 bit = u64{1} << irq_num;
        u64 edge = *pic64(kPchPicEdge);
        if (edge_triggered) {
            edge |= bit;
        } else {
            edge &= ~bit;
        }
        *pic64(kPchPicEdge) = edge;
        *pic64(kPchPicClr) = bit;
    }
    return Error::ok();
}

void loongarch64_handle_interrupt(u64 estat) noexcept {
    CpuLocal& cpu = current_cpu();

    // IPI (ESTAT.IS bit 12)
    if ((estat & (u64{1} << 12)) != 0u) {
        const u32 st = iocsr_read32(kIocsrIpiStatus);
        if (st != 0u) {
            iocsr_write32(kIocsrIpiClear, st);
            ++cpu.irq_depth;
            cpu.irq_dispatched.fetch_add(1u, MemoryOrder::Relaxed);
            if ((st & kIpiBitCall) != 0u) {
                smp_handle_call_ipi();
            }
            if ((st & kIpiBitResched) != 0u) {
                smp_handle_resched_ipi();
            }
            --cpu.irq_depth;
        }
    }

    // Hardware Timer (ESTAT.IS bit 11)
    if ((estat & (u64{1} << 11)) != 0u) {
        u64 one = 1u;
        asm volatile("csrwr %0, 0x44" : "+r"(one) :: "memory"); // CSR.TICLR
        ++cpu.irq_depth;
        cpu.irq_dispatched.fetch_add(1u, MemoryOrder::Relaxed);
        cpu.timer_ticks.fetch_add(1u, MemoryOrder::Relaxed);
        sched_timer_tick();
        --cpu.irq_depth;
    }

    // EXTIOI external interrupts / MSI (ESTAT.IS bits [9:2])
    if ((estat & 0x3FCULL) != 0u) {
        for (u32 w = 0u; w < 4u; ++w) {
            const u32 isr_reg = kIocsrExtioiCoreIsr0 + w * 8u;
            u64 pending = iocsr_read64(isr_reg);
            while (pending != 0u) {
                const u32 bit = as<u32>(__builtin_ctzll(pending));
                const u64 mask = u64{1} << bit;
                iocsr_write64(isr_reg, mask);
                keel::discard(irq_dispatch(w * 64u + bit));
                pending &= ~mask;
            }
        }
    }
}

Error loongarch64_start_local_timer() noexcept {
    if (g_timer_cfg == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }
    u64 one = 1u;
    asm volatile("csrwr %0, 0x44" : "+r"(one) :: "memory");
    u64 cfg = g_timer_cfg;
    asm volatile("csrwr %0, 0x41" : "+r"(cfg) :: "memory"); // CSR.TCFG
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
    u64 reload = (freq / as<u64>(hz)) & ~u64{3};
    if (reload < 4u) reload = 4u;
    // CSR.TCFG: bits [n-1:2] = InitVal, bit 1 = Periodic (1), bit 0 = En (1)
    g_timer_cfg = reload | 0x3ULL;
    g_timer_hz = hz;
    return loongarch64_start_local_timer();
}

u32 timer_freq_hz() noexcept {
    return g_timer_hz;
}

} // namespace keel::bare
