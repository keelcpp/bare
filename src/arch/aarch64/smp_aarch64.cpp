#include "keel/bare/smp.h"
#include "keel/atomic.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/fdt.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"

extern "C" {
void bare_aarch64_secondary_entry() noexcept;
void bare_aarch64_spintable_entry() noexcept;
// Kept in .data (non-zero initializer) so BSP .bss clearing never wipes it while APs spin in .Lpark.
alignas(64) keel::u64 g_aarch64_park_mailbox[2] = {~keel::u64{0}, 0u};
}

namespace keel::bare {

const FdtSummary& aarch64_fdt_summary() noexcept;
u64 aarch64_ttbr0_phys() noexcept;
u64 aarch64_ttbr1_phys() noexcept;
void aarch64_init_local_gic() noexcept;
Error aarch64_start_local_timer() noexcept;

namespace {

constexpr u64 kPsciCpuOn64 = 0xC4000003ULL;
constexpr usize kApStackPages = 16u; // 64 KiB Guard-Paged kernel stack per AP

struct alignas(64) AArch64ApBootSlot {
    u64 ttbr0_phys = 0u;
    u64 ttbr1_phys = 0u;
    u64 stack_top = 0u;
    u64 slot_hhdm_va = 0u;
    u32 cpu_id = 0u;
    u32 hw_id = 0u;
    Atomic<u32> ready{0u};
    u8 pad[20]{};
};
static_assert(sizeof(AArch64ApBootSlot) == 64u, "AArch64ApBootSlot must be exactly 64 bytes");

[[nodiscard]] i64 psci_call(PsciMethod method, u64 fn_id, u64 arg1, u64 arg2, u64 arg3) noexcept {
    register u64 x0 asm("x0") = fn_id;
    register u64 x1 asm("x1") = arg1;
    register u64 x2 asm("x2") = arg2;
    register u64 x3 asm("x3") = arg3;
    if (method == PsciMethod::Smc) {
        asm volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    } else {
        asm volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    }
    return as<i64>(x0);
}

void clean_dcache_line(const void* ptr) noexcept {
    asm volatile(
        "dc cvac, %0\n"
        "dsb sy\n"
        "isb\n"
        :
        : "r"(ptr)
        : "memory"
    );
}

} // namespace

extern "C" [[noreturn]] void bare_aarch64_ap_main(AArch64ApBootSlot* slot) noexcept {
    cpu_init_ap(slot->cpu_id, slot->hw_id);
    aarch64_init_local_gic();
    keel::discard(aarch64_start_local_timer());
    cpu_mark_online();
    slot->ready.store(1u, MemoryOrder::Release);
    for (;;) {
        asm volatile("wfi" ::: "memory");
    }
}

Result<u32> smp_boot_secondary_cpus(PageBitmapAllocator& pages) noexcept {
    const FdtSummary& fdt = aarch64_fdt_summary();
    if (fdt.cpu_count <= 1u) {
        return online_cpu_count();
    }

    u64 bsp_mpidr = 0u;
    asm volatile("mrs %0, mpidr_el1" : "=r"(bsp_mpidr));
    bsp_mpidr &= 0xFF00FFFFFFULL;

    const u64 slots_pa = pages.alloc_page();
    if (slots_pa == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    auto* slots = static_cast<AArch64ApBootSlot*>(phys_to_virt(slots_pa));
    const usize max_slots = kPageSize / sizeof(AArch64ApBootSlot);
    const usize count = (fdt.cpu_count < kMaxCpus) ? as<usize>(fdt.cpu_count) : as<usize>(kMaxCpus);
    const u64 ttbr0 = aarch64_ttbr0_phys();
    const u64 ttbr1 = aarch64_ttbr1_phys();
    const u64 entry_pa = reinterpret_cast<u64>(&bare_aarch64_secondary_entry);
    const u64 spintable_entry_pa = reinterpret_cast<u64>(&bare_aarch64_spintable_entry);

    u32 next_cpu_id = 1u;
    for (usize i = 0u; i < count && next_cpu_id < max_slots; ++i) {
        const u64 mpidr = fdt.cpu_mpidrs[i] & 0xFF00FFFFFFULL;
        if (mpidr == bsp_mpidr) {
            continue;
        }

        const CpuEnableMethod method = fdt.cpu_enable_methods[i];
        const bool use_psci = (method == CpuEnableMethod::Psci || method == CpuEnableMethod::Unknown) &&
                              fdt.psci_method != PsciMethod::None;
        const bool use_spintable = !use_psci && method == CpuEnableMethod::SpinTable;
        if (!use_psci && !use_spintable) {
            continue;
        }

        auto stack_res = mmu_alloc_guarded(pages, kApStackPages);
        if (stack_res.is_err()) {
            return stack_res.error();
        }
        const GuardedAllocation ga = stack_res.value();

        const u32 cid = next_cpu_id++;
        AArch64ApBootSlot* slot = ::new (&slots[cid]) AArch64ApBootSlot{};
        slot->ttbr0_phys = ttbr0;
        slot->ttbr1_phys = ttbr1;
        slot->stack_top = ga.usable_va + as<u64>(kApStackPages) * as<u64>(kPageSize);
        slot->slot_hhdm_va = reinterpret_cast<u64>(slot);
        slot->cpu_id = cid;
        slot->hw_id = as<u32>(mpidr & 0xFFFFFFFFULL);
        slot->ready.store(0u, MemoryOrder::Relaxed);
        clean_dcache_line(slot);

        const u64 slot_pa = slots_pa + as<u64>(cid) * as<u64>(sizeof(AArch64ApBootSlot));
        if (use_psci) {
            const i64 rc = psci_call(fdt.psci_method, kPsciCpuOn64, mpidr, entry_pa, slot_pa);
            if (rc != 0) {
                continue;
            }
        } else {
            g_aarch64_park_mailbox[1] = slot_pa;
            clean_dcache_line(&g_aarch64_park_mailbox[0]);
            g_aarch64_park_mailbox[0] = mpidr;
            clean_dcache_line(&g_aarch64_park_mailbox[0]);

            const u64 rel_pa = fdt.cpu_release_addrs[i];
            if (rel_pa != 0u) {
                auto* rel_ptr = static_cast<volatile u64*>(phys_to_virt(rel_pa));
                *rel_ptr = spintable_entry_pa;
                clean_dcache_line(const_cast<const u64*>(rel_ptr));
            }
            asm volatile("dsb sy\nsev\n" ::: "memory");
        }

        const u64 start_ns = monotonic_ns();
        while (slot->ready.load(MemoryOrder::Acquire) == 0u) {
            if (monotonic_ns() - start_ns > 200000000ULL) {
                break;
            }
            cpu_relax();
        }
        if (use_spintable) {
            g_aarch64_park_mailbox[0] = ~u64{0};
            g_aarch64_park_mailbox[1] = 0u;
            clean_dcache_line(&g_aarch64_park_mailbox[0]);
        }
    }

    return online_cpu_count();
}

} // namespace keel::bare
