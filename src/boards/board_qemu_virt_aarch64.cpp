#include "keel/bare/board.h"
#include "keel/bare/cpu.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/spinlock.h"

namespace keel::bare {

#if defined(KEEL_FREESTANDING) && defined(__aarch64__)
const FdtSummary& aarch64_fdt_summary() noexcept;
#endif

namespace {

#if defined(KEEL_FREESTANDING) && defined(__aarch64__)
constexpr u64 kGicv2mMsiTyperOff = 0x008u;
constexpr u64 kGicv2mSetSpiNsOff = 0x040u;
constinit bool g_v2m_probed = false;
#endif
constexpr usize kMaxV2mSpis = 512u;

constinit IrqSpinLock g_v2m_lock{};
constinit u64 g_v2m_base = 0u;
constinit u32 g_v2m_base_spi = 0u;
constinit u32 g_v2m_num_spis = 0u;
constinit u64 g_v2m_bitmap[kMaxV2mSpis / 64u]{};

bool qemu_virt_match_fdt(const FdtSummary& fdt) noexcept {
    if (fdt.root_compatible.as_ref().find("virt") != kInvalidIndex) {
        return true;
    }
    if (fdt.gicv2m_base != 0u) {
        return true;
    }
    return fdt.gicd_base != 0u && fdt.pcie_ecam_base != 0u;
}

Error qemu_virt_alloc_msi(PcieBdf /*bdf*/, u32 target_cpu, PcieMsiMessage& out) noexcept {
#if defined(KEEL_FREESTANDING) && defined(__aarch64__)
    u64 v2m_base = 0u;
    u32 chosen_spi = 0u;
    {
        IrqSpinLockGuard guard(g_v2m_lock);
        if (!g_v2m_probed) {
            g_v2m_probed = true;
            const FdtSummary& fdt = aarch64_fdt_summary();
            if (fdt.gicv2m_base != 0u) {
                auto map_r = mmu_map_mmio(fdt.gicv2m_base, kPageSize);
                if (map_r.is_ok()) {
                    const volatile u32* typer_ptr = reinterpret_cast<const volatile u32*>(
                        static_cast<const u8*>(map_r.value()) + kGicv2mMsiTyperOff
                    );
                    const u32 typer = *typer_ptr;
                    mmu_unmap_mmio(map_r.value(), kPageSize);
                    const u32 base_spi = (typer >> 16) & 0x3FFu;
                    const u32 num_spis = typer & 0x3FFu;
                    if (base_spi >= 32u && num_spis > 0u) {
                        g_v2m_base = fdt.gicv2m_base;
                        g_v2m_base_spi = base_spi;
                        g_v2m_num_spis = (num_spis > as<u32>(kMaxV2mSpis)) ? as<u32>(kMaxV2mSpis) : num_spis;
                    }
                }
            }
        }
        if (g_v2m_base == 0u || g_v2m_num_spis == 0u) {
            return Error{ErrorCode::NotSupported, 0};
        }
        bool found = false;
        for (u32 idx = 0u; idx < g_v2m_num_spis; ++idx) {
            const u32 spi = g_v2m_base_spi + idx;
            if (spi >= kMaxIrqVectors) {
                break;
            }
            const usize w = as<usize>(idx / 64u);
            const u64 bit = u64{1} << (idx % 64u);
            if ((g_v2m_bitmap[w] & bit) == 0u) {
                g_v2m_bitmap[w] |= bit;
                chosen_spi = spi;
                found = true;
                break;
            }
        }
        if (!found) {
            return Error{ErrorCode::Overflow, 0};
        }
        v2m_base = g_v2m_base;
    }

    const u32 online = online_cpu_count();
    const u32 cpu_idx = (target_cpu < online && target_cpu < kMaxCpus) ? target_cpu : 0u;
    const Error cfg_err = irq_configure_spi(chosen_spi, true, cpu_idx);
    if (cfg_err.is_err()) {
        IrqSpinLockGuard guard(g_v2m_lock);
        const u32 idx = chosen_spi - g_v2m_base_spi;
        g_v2m_bitmap[as<usize>(idx / 64u)] &= ~(u64{1} << (idx % 64u));
        return cfg_err;
    }

    out.address = v2m_base + kGicv2mSetSpiNsOff;
    out.data = chosen_spi;
    out.irq_num = chosen_spi;
    return Error::ok();
#else
    keel::unused(target_cpu);
    keel::unused(out);
    return Error{ErrorCode::NotSupported, 0};
#endif
}

void qemu_virt_free_msi(u32 irq_num) noexcept {
    IrqSpinLockGuard guard(g_v2m_lock);
    if (g_v2m_base == 0u || irq_num < g_v2m_base_spi) {
        return;
    }
    const u32 idx = irq_num - g_v2m_base_spi;
    if (idx >= g_v2m_num_spis || idx >= as<u32>(kMaxV2mSpis)) {
        return;
    }
    g_v2m_bitmap[as<usize>(idx / 64u)] &= ~(u64{1} << (idx % 64u));
}

constinit BoardProfile g_qemu_virt_aarch64_board{
    StringRef("aarch64-qemu-virt"),
    Limits<u64>::kMax,
    10u, // Generic QEMU virt fallback; specific board profiles use 100+
    &qemu_virt_match_fdt,
    nullptr,
    nullptr,
    &qemu_virt_alloc_msi,
    &qemu_virt_free_msi,
};

} // namespace

const BoardProfile& board_profile_qemu_virt_aarch64() noexcept {
    return g_qemu_virt_aarch64_board;
}

} // namespace keel::bare
