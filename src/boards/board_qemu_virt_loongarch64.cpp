#include "keel/bare/board.h"
#include "keel/bare/cpu.h"
#include "keel/bare/irq.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING) && defined(__loongarch__)
const FdtSummary& loongarch64_fdt_summary() noexcept;
Error loongarch64_eiointc_route_irq(u32 vec, u32 target_cpu_id) noexcept;
#endif

namespace {

#if defined(KEEL_FREESTANDING) && defined(__loongarch__)
constexpr usize kMaxPchMsiVecs = 256u;

constinit IrqSpinLock g_msi_lock{};
constinit u64 g_msi_bitmap[kMaxPchMsiVecs / 64u]{};
#endif

bool qemu_virt_loongarch64_match_fdt(const FdtSummary& fdt) noexcept {
    if (fdt.root_compatible.as_ref().find("loongson") != kInvalidIndex) {
        return true;
    }
    return fdt.pch_msi_base != 0u || fdt.pch_pic_base != 0u;
}

Error qemu_virt_loongarch64_alloc_msi(PcieBdf /*bdf*/, u32 target_cpu, PcieMsiMessage& out) noexcept {
#if defined(KEEL_FREESTANDING) && defined(__loongarch__)
    const FdtSummary& fdt = loongarch64_fdt_summary();
    if (fdt.pch_msi_base == 0u) {
        return Error{ErrorCode::NotSupported, 0};
    }

    const u32 base_vec = (fdt.pch_msi_base_vec != 0u) ? fdt.pch_msi_base_vec : 32u;
    const u32 num_vecs = (fdt.pch_msi_num_vecs != 0u) ? fdt.pch_msi_num_vecs : 224u;
    const u32 online = online_cpu_count();
    const u32 cpu_idx = (target_cpu < online && target_cpu < kMaxCpus) ? target_cpu : 0u;

    u32 chosen_vec = 0u;
    {
        IrqSpinLockGuard guard(g_msi_lock);
        for (u32 idx = 0u; idx < num_vecs; ++idx) {
            const u32 vec = base_vec + idx;
            if (vec >= as<u32>(kMaxPchMsiVecs) || vec >= kMaxIrqVectors) {
                break;
            }
            const usize w = as<usize>(vec / 64u);
            const u64 bit = u64{1} << (vec % 64u);
            if ((g_msi_bitmap[w] & bit) == 0u) {
                g_msi_bitmap[w] |= bit;
                chosen_vec = vec;
                break;
            }
        }
    }
    if (chosen_vec == 0u) {
        return Error{ErrorCode::Overflow, 0};
    }

    const Error rt_err = loongarch64_eiointc_route_irq(chosen_vec, cpu_idx);
    if (rt_err.is_err()) {
        IrqSpinLockGuard guard(g_msi_lock);
        g_msi_bitmap[as<usize>(chosen_vec / 64u)] &= ~(u64{1} << (chosen_vec % 64u));
        return rt_err;
    }

    out.address = fdt.pch_msi_base;
    out.data = chosen_vec;
    out.irq_num = chosen_vec;
    return Error::ok();
#else
    keel::unused(target_cpu);
    keel::unused(out);
    return Error{ErrorCode::NotSupported, 0};
#endif
}

void qemu_virt_loongarch64_free_msi(u32 irq_num) noexcept {
#if defined(KEEL_FREESTANDING) && defined(__loongarch__)
    if (irq_num >= as<u32>(kMaxPchMsiVecs)) {
        return;
    }
    keel::discard(irq_disable_line(irq_num));
    IrqSpinLockGuard guard(g_msi_lock);
    g_msi_bitmap[as<usize>(irq_num / 64u)] &= ~(u64{1} << (irq_num % 64u));
#else
    keel::unused(irq_num);
#endif
}

constinit BoardProfile g_qemu_virt_loongarch64_board{
    StringRef("loongarch64-qemu-virt"),
    Limits<u64>::kMax,
    100u,
    &qemu_virt_loongarch64_match_fdt,
    nullptr,
    nullptr,
    &qemu_virt_loongarch64_alloc_msi,
    &qemu_virt_loongarch64_free_msi,
};

} // namespace

const BoardProfile& board_profile_qemu_virt_loongarch64() noexcept {
    return g_qemu_virt_loongarch64_board;
}

} // namespace keel::bare
