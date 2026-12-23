#include "keel/bare/board.h"
#include "keel/bare/cpu.h"
#include "keel/bare/irq.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING) && defined(__riscv)
inline constexpr u32 kRiscvImsicIrqBase = 128u;
const FdtSummary& riscv64_fdt_summary() noexcept;
Error riscv64_imsic_enable_eiid_on_cpu(u32 cpu_id, u32 eiid) noexcept;
void riscv64_imsic_disable_eiid_on_cpu(u32 cpu_id, u32 eiid) noexcept;
#endif

namespace {

#if defined(KEEL_FREESTANDING) && defined(__riscv)
constexpr usize kMaxImsicEiids = 256u;

constinit IrqSpinLock g_imsic_lock{};
constinit u64 g_imsic_bitmap[kMaxImsicEiids / 64u]{};
constinit u32 g_imsic_owner_cpu[kMaxImsicEiids]{};
#endif

bool qemu_virt_riscv64_match_fdt(const FdtSummary& fdt) noexcept {
    if (fdt.root_compatible.as_ref().find("riscv-virtio") != kInvalidIndex) {
        return true;
    }
    return fdt.imsic_s_base != 0u || fdt.plic_base != 0u;
}

Error qemu_virt_riscv64_alloc_msi(PcieBdf /*bdf*/, u32 target_cpu, PcieMsiMessage& out) noexcept {
#if defined(KEEL_FREESTANDING) && defined(__riscv)
    const FdtSummary& fdt = riscv64_fdt_summary();
    if (fdt.imsic_s_base == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }

    const u32 max_ids = (fdt.imsic_s_num_ids > 0u && fdt.imsic_s_num_ids < as<u32>(kMaxImsicEiids))
                            ? fdt.imsic_s_num_ids
                            : as<u32>(kMaxImsicEiids - 1u);

    u32 chosen_eiid = 0u;
    const u32 online = online_cpu_count();
    const u32 cpu_idx = (target_cpu < online && target_cpu < kMaxCpus) ? target_cpu : 0u;
    {
        IrqSpinLockGuard guard(g_imsic_lock);
        for (u32 eiid = 1u; eiid <= max_ids; ++eiid) {
            if (kRiscvImsicIrqBase + eiid >= kMaxIrqVectors) {
                break;
            }
            const usize w = as<usize>(eiid / 64u);
            const u64 bit = u64{1} << (eiid % 64u);
            if ((g_imsic_bitmap[w] & bit) == 0u) {
                g_imsic_bitmap[w] |= bit;
                g_imsic_owner_cpu[eiid] = cpu_idx;
                chosen_eiid = eiid;
                break;
            }
        }
    }
    if (chosen_eiid == 0u) {
        return Error{ErrorCode::Overflow, 0};
    }

    const Error en_err = riscv64_imsic_enable_eiid_on_cpu(cpu_idx, chosen_eiid);
    if (en_err.is_err()) {
        IrqSpinLockGuard guard(g_imsic_lock);
        g_imsic_bitmap[as<usize>(chosen_eiid / 64u)] &= ~(u64{1} << (chosen_eiid % 64u));
        g_imsic_owner_cpu[chosen_eiid] = 0u;
        return en_err;
    }

    // Resolve target CPU's hartid -> CPU intc phandle -> S-mode IMSIC doorbell page index.
    const u32 target_hart = cpu_by_id(cpu_idx).hw_id;
    u32 page_idx = target_hart;
    u32 cpu_phandle = 0u;
    for (u32 i = 0u; i < fdt.cpu_count && i < FdtSummary::kMaxCpus; ++i) {
        if (as<u32>(fdt.cpu_mpidrs[i]) == target_hart) {
            cpu_phandle = fdt.cpu_intc_phandles[i];
            break;
        }
    }
    if (cpu_phandle != 0u) {
        for (usize i = 0u; i < fdt.imsic_s_hart_count && i < FdtSummary::kMaxCpus; ++i) {
            if (fdt.imsic_s_intc_phandles[i] == cpu_phandle) {
                page_idx = as<u32>(i);
                break;
            }
        }
    }

    out.address = fdt.imsic_s_base + as<u64>(page_idx) * 0x1000ULL;
    out.data = chosen_eiid;
    out.irq_num = kRiscvImsicIrqBase + chosen_eiid;
    return Error::ok();
#else
    keel::unused(target_cpu);
    keel::unused(out);
    return Error{ErrorCode::NotSupported, 0};
#endif
}

void qemu_virt_riscv64_free_msi(u32 irq_num) noexcept {
#if defined(KEEL_FREESTANDING) && defined(__riscv)
    if (irq_num <= kRiscvImsicIrqBase) {
        return;
    }
    const u32 eiid = irq_num - kRiscvImsicIrqBase;
    if (eiid >= as<u32>(kMaxImsicEiids)) {
        return;
    }
    u32 owner_cpu = 0u;
    {
        IrqSpinLockGuard guard(g_imsic_lock);
        owner_cpu = g_imsic_owner_cpu[eiid];
        g_imsic_owner_cpu[eiid] = 0u;
        g_imsic_bitmap[as<usize>(eiid / 64u)] &= ~(u64{1} << (eiid % 64u));
    }
    riscv64_imsic_disable_eiid_on_cpu(owner_cpu, eiid);
#else
    keel::unused(irq_num);
#endif
}

constinit BoardProfile g_qemu_virt_riscv64_board{
    StringRef("riscv64-qemu-virt"),
    Limits<u64>::kMax,
    100u,
    &qemu_virt_riscv64_match_fdt,
    nullptr,
    nullptr,
    &qemu_virt_riscv64_alloc_msi,
    &qemu_virt_riscv64_free_msi,
};

} // namespace

const BoardProfile& board_profile_qemu_virt_riscv64() noexcept {
    return g_qemu_virt_riscv64_board;
}

} // namespace keel::bare
