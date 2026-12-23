#include "keel/bare/smp.h"
#include "keel/atomic.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/fdt.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/sched.h"

extern "C" {
void bare_riscv64_secondary_entry() noexcept;
}

namespace keel::bare {

const FdtSummary& riscv64_fdt_summary() noexcept;
u64 riscv64_kernel_satp() noexcept;
void riscv64_init_local_irq() noexcept;
Error riscv64_start_local_timer() noexcept;

namespace {

constexpr u64 kSbiEidHsm = 0x48534DULL;
constexpr u64 kSbiFidHartStart = 0u;
constexpr usize kApStackPages = 16u; // 64 KiB Guard-Paged kernel stack per AP

struct alignas(64) Riscv64ApBootSlot {
    u64 satp_val = 0u;       // offset 0
    u64 stack_top_va = 0u;   // offset 8
    u64 slot_hhdm_va = 0u;   // offset 16
    u64 cpu_local_va = 0u;   // offset 24
    u32 cpu_id = 0u;         // offset 32
    u32 hw_id = 0u;          // offset 36
    Atomic<u32> ready{0u};   // offset 40
    u8 pad[20]{};
};
static_assert(sizeof(Riscv64ApBootSlot) == 64u, "Riscv64ApBootSlot must be exactly 64 bytes");

[[nodiscard]] i64 sbi_hart_start(u64 hartid, u64 start_addr, u64 opaque) noexcept {
    register u64 a0 asm("a0") = hartid;
    register u64 a1 asm("a1") = start_addr;
    register u64 a2 asm("a2") = opaque;
    register u64 a6 asm("a6") = kSbiFidHartStart;
    register u64 a7 asm("a7") = kSbiEidHsm;
    asm volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a2), "r"(a6), "r"(a7) : "memory");
    return as<i64>(a0);
}

} // namespace

extern "C" [[noreturn]] void bare_riscv64_ap_main(Riscv64ApBootSlot* slot) noexcept {
    // gp (`CpuLocal*`) and sscratch (`0`) were already set on this hart in bare_riscv64_secondary_entry.
    riscv64_init_local_irq();
    keel::discard(riscv64_start_local_timer());
    cpu_mark_online();
    slot->ready.store(1u, MemoryOrder::Release);
    sched_ap_idle_loop();
}

Result<u32> smp_boot_secondary_cpus(PageBitmapAllocator& pages) noexcept {
    const FdtSummary& fdt = riscv64_fdt_summary();
    if (fdt.cpu_count <= 1u) {
        return online_cpu_count();
    }

    const u32 bsp_hart = cpu_by_id(0u).hw_id;
    const u64 slots_pa = pages.alloc_page();
    if (slots_pa == 0u) {
        return Error{ErrorCode::OutOfRange, 0};
    }
    auto* slots = static_cast<Riscv64ApBootSlot*>(phys_to_virt(slots_pa));
    const usize max_slots = kPageSize / sizeof(Riscv64ApBootSlot);
    const usize count = (fdt.cpu_count < kMaxCpus) ? as<usize>(fdt.cpu_count) : as<usize>(kMaxCpus);
    const u64 satp_val = riscv64_kernel_satp();
    const u64 entry_pa = reinterpret_cast<u64>(&bare_riscv64_secondary_entry);

    u32 next_cpu_id = 1u;
    for (usize i = 0u; i < count && next_cpu_id < max_slots; ++i) {
        const u32 hart_id = as<u32>(fdt.cpu_mpidrs[i] & 0xFFFFFFFFULL);
        if (hart_id == bsp_hart) {
            continue;
        }

        auto stack_res = mmu_alloc_guarded(pages, kApStackPages);
        if (stack_res.is_err()) {
            return stack_res.error();
        }
        const GuardedAllocation ga = stack_res.value();

        const u32 cid = next_cpu_id++;
        cpu_init_ap(cid, hart_id);

        Riscv64ApBootSlot* slot = ::new (&slots[cid]) Riscv64ApBootSlot{};
        slot->satp_val = satp_val;
        slot->stack_top_va = ga.usable_va + as<u64>(kApStackPages) * as<u64>(kPageSize);
        slot->slot_hhdm_va = reinterpret_cast<u64>(slot);
        slot->cpu_local_va = reinterpret_cast<u64>(&cpu_by_id(cid));
        slot->cpu_id = cid;
        slot->hw_id = hart_id;
        slot->ready.store(0u, MemoryOrder::Relaxed);
        asm volatile("fence rw, rw" ::: "memory");

        const u64 slot_pa = slots_pa + as<u64>(cid) * as<u64>(sizeof(Riscv64ApBootSlot));
        const i64 rc = sbi_hart_start(as<u64>(hart_id), entry_pa, slot_pa);
        if (rc != 0) {
            continue;
        }

        const u64 start_ns = monotonic_ns();
        while (slot->ready.load(MemoryOrder::Acquire) == 0u) {
            if (monotonic_ns() - start_ns > 500000000ULL) {
                break;
            }
            cpu_relax();
        }
    }

    return online_cpu_count();
}

} // namespace keel::bare
