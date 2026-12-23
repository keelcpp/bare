#include "keel/bare/smp.h"
#include "keel/atomic.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/fdt.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/sched.h"

namespace keel::bare {
struct alignas(64) LoongArch64ApBootSlot {
    u64 pgdl_phys = 0u;      // offset 0
    u64 pgdh_phys = 0u;      // offset 8
    u64 stack_top_va = 0u;   // offset 16
    u64 slot_hhdm_va = 0u;   // offset 24
    u64 cpu_local_va = 0u;   // offset 32
    u32 cpu_id = 0u;         // offset 40
    u32 hw_id = 0u;          // offset 44
    Atomic<u32> ready{0u};   // offset 48
    u8 pad[12]{};
};
static_assert(sizeof(LoongArch64ApBootSlot) == 64u, "LoongArch64ApBootSlot must be exactly 64 bytes");
} // namespace keel::bare

extern "C" {
void bare_loongarch64_secondary_entry() noexcept;
alignas(64) keel::bare::LoongArch64ApBootSlot g_la64_ap_slots[keel::bare::kMaxCpus]{};
}

namespace keel::bare {

const FdtSummary& loongarch64_fdt_summary() noexcept;
u64 loongarch64_pgdl_phys() noexcept;
u64 loongarch64_pgdh_phys() noexcept;
void loongarch64_init_local_irq() noexcept;
Error loongarch64_start_local_timer() noexcept;

namespace {

constexpr u32 kIocsrIpiSend  = 0x1040u;
constexpr u32 kIocsrMbufSend = 0x1048u;
constexpr usize kApStackPages = 16u; // 64 KiB Guard-Paged kernel stack per AP

void wake_cpu_via_iocsr(u32 hw_id, u64 entry_pa) noexcept {
    const u64 lo_cmd = (u64{1} << 31) | (as<u64>(hw_id) << 16) | (u64{0} << 2) |
                       ((entry_pa & 0xFFFFFFFFULL) << 32);
    const u64 hi_cmd = (u64{1} << 31) | (as<u64>(hw_id) << 16) | (u64{1} << 2) |
                       ((entry_pa >> 32) << 32);
    asm volatile("iocsrwr.d %0, %1" : : "r"(lo_cmd), "r"(kIocsrMbufSend) : "memory");
    asm volatile("iocsrwr.d %0, %1" : : "r"(hi_cmd), "r"(kIocsrMbufSend) : "memory");
    const u32 ipi_cmd = (u32{1} << 31) | (hw_id << 16) | 1u;
    asm volatile("iocsrwr.w %0, %1" : : "r"(ipi_cmd), "r"(kIocsrIpiSend) : "memory");
}

} // namespace

extern "C" [[noreturn]] void bare_loongarch64_ap_main(LoongArch64ApBootSlot* slot) noexcept {
    // CSR.SAVE1 (`&CpuLocal`) was already installed in bare_loongarch64_secondary_entry.
    loongarch64_init_local_irq();
    keel::discard(loongarch64_start_local_timer());
    cpu_mark_online();
    slot->ready.store(1u, MemoryOrder::Release);
    sched_ap_idle_loop();
}

Result<u32> smp_boot_secondary_cpus(PageBitmapAllocator& pages) noexcept {
    const FdtSummary& fdt = loongarch64_fdt_summary();
    if (fdt.cpu_count <= 1u) {
        return online_cpu_count();
    }

    const u32 bsp_hw = cpu_by_id(0u).hw_id;
    const usize count = (fdt.cpu_count < kMaxCpus) ? as<usize>(fdt.cpu_count) : as<usize>(kMaxCpus);
    const u64 pgdl = loongarch64_pgdl_phys();
    const u64 pgdh = loongarch64_pgdh_phys();
    const u64 entry_pa = reinterpret_cast<u64>(&bare_loongarch64_secondary_entry);

    u32 next_cpu_id = 1u;
    for (usize i = 0u; i < count && next_cpu_id < kMaxCpus; ++i) {
        const u32 hw_id = as<u32>(fdt.cpu_mpidrs[i] & 0x3FFULL);
        if (hw_id == bsp_hw || hw_id >= kMaxCpus) {
            continue;
        }

        auto stack_res = mmu_alloc_guarded(pages, kApStackPages);
        if (stack_res.is_err()) {
            return stack_res.error();
        }
        const GuardedAllocation ga = stack_res.value();

        const u32 cid = next_cpu_id++;
        cpu_init_ap(cid, hw_id);

        LoongArch64ApBootSlot& slot = g_la64_ap_slots[hw_id];
        slot.pgdl_phys = pgdl;
        slot.pgdh_phys = pgdh;
        slot.stack_top_va = ga.usable_va + as<u64>(kApStackPages) * as<u64>(kPageSize);
        slot.slot_hhdm_va = reinterpret_cast<u64>(&slot);
        slot.cpu_local_va = reinterpret_cast<u64>(&cpu_by_id(cid));
        slot.cpu_id = cid;
        slot.hw_id = hw_id;
        slot.ready.store(0u, MemoryOrder::Relaxed);
        asm volatile("dbar 0" ::: "memory");

        wake_cpu_via_iocsr(hw_id, entry_pa);

        const u64 start_ns = monotonic_ns();
        while (slot.ready.load(MemoryOrder::Acquire) == 0u) {
            if (monotonic_ns() - start_ns > 500000000ULL) {
                break;
            }
            cpu_relax();
        }
    }

    return online_cpu_count();
}

} // namespace keel::bare
