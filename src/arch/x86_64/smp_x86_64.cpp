#include "keel/bare/smp.h"
#include "keel/atomic.h"
#include "keel/bare/acpi.h"
#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/irq.h"
#include "keel/bare/mmu.h"
#include "keel/bare/mtrr.h"
#include "keel/bare/sched.h"
#include "keel/memory.h"
#include "mmu_x86_64_init.h"

namespace keel::bare {

const AcpiInfo& x86_64_acpi_info() noexcept;
u64 x86_64_pml4_phys() noexcept;
void x86_64_init_ap_efer_pat() noexcept;
void x86_64_init_cpu_gdt_tss(u32 cpu_id, u64 ist1_top, u64 ist2_top) noexcept;
void x86_64_init_syscall_msrs() noexcept;
void x86_64_load_idt() noexcept;
void x86_64_init_local_lapic() noexcept;
void x86_64_start_local_timer() noexcept;
void x86_64_lapic_send_init(u32 target_apic_id) noexcept;
void x86_64_lapic_send_sipi(u32 target_apic_id, u8 vector) noexcept;

namespace {

constexpr usize kApStackPages = 16u; // 64 KiB Guard-Paged kernel stack per AP
constexpr usize kApIstPages = 4u;    // 16 KiB Guard-Paged IST1/IST2 stacks per AP

constexpr usize kTrampGdtrOff = 0x200u;
constexpr usize kTrampGdtOff = 0x210u;
constexpr usize kTrampMailboxOff = 0x300u;

struct __attribute__((packed)) TrampGdtr {
    u16 limit;
    u32 base;
};

struct X86ApMailbox {
    u64 pml4_phys = 0u;       // +0x00 (page offset 0x300)
    u64 stack_top = 0u;       // +0x08 (page offset 0x308)
    u64 entry_va = 0u;        // +0x10 (page offset 0x310)
    u64 mailbox_hhdm_va = 0u; // +0x18 (page offset 0x318)
    u64 ist1_top = 0u;        // +0x20 (page offset 0x320)
    u64 ist2_top = 0u;        // +0x28 (page offset 0x328)
    u32 cpu_id = 0u;          // +0x30 (page offset 0x330)
    u32 apic_id = 0u;         // +0x34 (page offset 0x334)
    Atomic<u32> started{0u};  // +0x38 (page offset 0x338)
    Atomic<u32> ready{0u};    // +0x3C (page offset 0x33C)
};
static_assert(sizeof(X86ApMailbox) == 64u, "X86ApMailbox layout must match AP trampoline");

constinit u64 g_tramp_phys = 0u;

} // namespace

void x86_64_set_ap_trampoline_phys(u64 phys_addr) noexcept {
    g_tramp_phys = phys_addr;
}

u64 x86_64_ap_trampoline_phys() noexcept {
    return g_tramp_phys;
}

extern "C" {
extern const u8 bare_x86_ap_tramp_start[];
extern const u8 bare_x86_ap_tramp_pm32[];
extern const u8 bare_x86_ap_tramp_patch_pm32[];
extern const u8 bare_x86_ap_tramp_lm64[];
extern const u8 bare_x86_ap_tramp_patch_lm64[];
extern const u8 bare_x86_ap_tramp_end[];

[[noreturn]] void bare_x86_64_ap_entry(X86ApMailbox* mbox) noexcept {
    mbox->started.store(1u, MemoryOrder::Release);
    x86_64_init_ap_efer_pat();
    x86_64_apply_mtrr_ap();
    x86_64_init_cpu_gdt_tss(mbox->cpu_id, mbox->ist1_top, mbox->ist2_top);
    x86_64_load_idt();
    x86_64_init_syscall_msrs();
    cpu_init_ap(mbox->cpu_id, mbox->apic_id);
    x86_64_init_local_lapic();
    x86_64_start_local_timer();
    cpu_mark_online();
    mbox->ready.store(1u, MemoryOrder::Release);
    sched_ap_idle_loop();
}
} // extern "C"

// Relocation-free 16-bit Real Mode -> 32-bit Protected Mode -> 64-bit Long Mode AP trampoline.
asm(
    ".section .rdata,\"dr\"\n"
    ".balign 16\n"
    ".global bare_x86_ap_tramp_start\n"
    "bare_x86_ap_tramp_start:\n"
    ".code16\n"
    "    cli\n"
    "    cld\n"
    "    xorw %ax, %ax\n"
    "    movw %ax, %es\n"
    "    movw %ax, %ss\n"
    "    movw %cs, %ax\n"
    "    movw %ax, %ds\n"
    "    movzwl %ax, %ebx\n"
    "    shll $4, %ebx\n"            // %ebx = trampoline physical base P
    "    lgdtl 0x200\n"              // %ds = %cs -> linear address P + 0x200
    "    movl %cr0, %eax\n"
    "    orl $1, %eax\n"
    "    movl %eax, %cr0\n"
    "    .byte 0x66, 0xEA\n"         // ljmpl $0x08, $(P + off_pm32)
    ".global bare_x86_ap_tramp_patch_pm32\n"
    "bare_x86_ap_tramp_patch_pm32:\n"
    "    .long 0\n"
    "    .word 0x08\n"
    ".code32\n"
    ".global bare_x86_ap_tramp_pm32\n"
    "bare_x86_ap_tramp_pm32:\n"
    "    movw $0x10, %ax\n"
    "    movw %ax, %ds\n"
    "    movw %ax, %es\n"
    "    movw %ax, %fs\n"
    "    movw %ax, %gs\n"
    "    movw %ax, %ss\n"
    "    movl %cr4, %eax\n"
    "    orl $0x620, %eax\n"         // CR4.PAE | CR4.OSFXSR | CR4.OSXMMEXCPT
    "    movl %eax, %cr4\n"
    "    movl 0x300(%ebx), %eax\n"   // PML4 physical address (< 4 GiB)
    "    movl %eax, %cr3\n"
    "    movl $0xC0000080, %ecx\n"   // IA32_EFER
    "    rdmsr\n"
    "    orl $((1 << 8) | (1 << 11)), %eax\n" // LME | NXE
    "    wrmsr\n"
    "    movl %cr0, %eax\n"
    "    andl $0xFFFFFFFB, %eax\n"   // clear CR0.EM
    "    orl $0x80010002, %eax\n"    // CR0.PG | CR0.WP | CR0.MP
    "    movl %eax, %cr0\n"
    "    .byte 0xEA\n"               // ljmp $0x18, $(P + off_lm64)
    ".global bare_x86_ap_tramp_patch_lm64\n"
    "bare_x86_ap_tramp_patch_lm64:\n"
    "    .long 0\n"
    "    .word 0x18\n"
    ".code64\n"
    ".global bare_x86_ap_tramp_lm64\n"
    "bare_x86_ap_tramp_lm64:\n"
    "    movl %ebx, %ebx\n"          // zero-extend P into %rbx
    "    movq 0x308(%rbx), %rsp\n"   // stack_top
    "    movq 0x318(%rbx), %rcx\n"   // ms_abi arg1: X86ApMailbox* (HHDM VA)
    "    movq 0x310(%rbx), %rax\n"   // &bare_x86_64_ap_entry
    "    subq $32, %rsp\n"           // ms_abi 32-byte shadow space (16-byte aligned)
    "    callq *%rax\n"
    "1:\n"
    "    hlt\n"
    "    jmp 1b\n"
    ".global bare_x86_ap_tramp_end\n"
    "bare_x86_ap_tramp_end:\n"
    ".text\n"
);

Result<u32> smp_boot_secondary_cpus(PageBitmapAllocator& pages) noexcept {
    const AcpiInfo& acpi = x86_64_acpi_info();
    if (acpi.cpu_count <= 1u || g_tramp_phys == 0u || g_tramp_phys >= 0x100000ULL) {
        return online_cpu_count();
    }
    const u64 pml4 = x86_64_pml4_phys();
    if (pml4 == 0u || pml4 >= 0x100000000ULL) {
        return online_cpu_count();
    }

    const usize tramp_size = as<usize>(bare_x86_ap_tramp_end - bare_x86_ap_tramp_start);
    if (tramp_size > kTrampGdtrOff) {
        return Error{ErrorCode::Overflow, 0};
    }

    u8* tramp_va = static_cast<u8*>(phys_to_virt(g_tramp_phys));
    mem_zero(tramp_va, kPageSize);
    mem_copy(tramp_va, bare_x86_ap_tramp_start, tramp_size);

    // Patch 32-bit far jump targets (P + offset_pm32 and P + offset_lm64).
    const u32 p32 = as<u32>(g_tramp_phys);
    const u32 pm32_off = as<u32>(bare_x86_ap_tramp_pm32 - bare_x86_ap_tramp_start);
    const u32 lm64_off = as<u32>(bare_x86_ap_tramp_lm64 - bare_x86_ap_tramp_start);
    const u32 patch_pm32_off = as<u32>(bare_x86_ap_tramp_patch_pm32 - bare_x86_ap_tramp_start);
    const u32 patch_lm64_off = as<u32>(bare_x86_ap_tramp_patch_lm64 - bare_x86_ap_tramp_start);
    const u32 pm32_target = p32 + pm32_off;
    const u32 lm64_target = p32 + lm64_off;
    mem_copy(tramp_va + patch_pm32_off, &pm32_target, sizeof(u32));
    mem_copy(tramp_va + patch_lm64_off, &lm64_target, sizeof(u32));

    // Populate temporary flat 4-entry GDT and 6-byte GDTR.
    auto* gdt = reinterpret_cast<u64*>(tramp_va + kTrampGdtOff);
    gdt[0] = 0x0000000000000000ULL;
    gdt[1] = 0x00CF9A000000FFFFULL; // 0x08: 32-bit flat code
    gdt[2] = 0x00CF92000000FFFFULL; // 0x10: 32-bit flat data
    gdt[3] = 0x00AF9A000000FFFFULL; // 0x18: 64-bit long-mode code
    const TrampGdtr gdtr{31u, p32 + as<u32>(kTrampGdtOff)};
    mem_copy(tramp_va + kTrampGdtrOff, &gdtr, sizeof(gdtr));

    // Map the lower-half trampoline page as strict W^X (RO+X) while booting APs.
    const Error rx_err = mmu_protect_page(g_tramp_phys, PagePerms::kernel_rx());
    if (rx_err.is_err()) {
        return rx_err;
    }

    auto* mbox = ::new (tramp_va + kTrampMailboxOff) X86ApMailbox{};
    const u8 sipi_vec = as<u8>(g_tramp_phys >> 12);
    const u32 bsp_apic_id = current_cpu().hw_id;
    const usize total_cpus = (acpi.cpu_count < kMaxCpus) ? as<usize>(acpi.cpu_count) : as<usize>(kMaxCpus);

    u32 next_cpu_id = 1u;
    for (usize i = 0u; i < total_cpus; ++i) {
        const u32 apic_id = acpi.apic_ids[i];
        if (apic_id == bsp_apic_id) {
            continue;
        }

        auto stack_res = mmu_alloc_guarded(pages, kApStackPages);
        if (stack_res.is_err()) break;
        auto ist1_res = mmu_alloc_guarded(pages, kApIstPages);
        if (ist1_res.is_err()) break;
        auto ist2_res = mmu_alloc_guarded(pages, kApIstPages);
        if (ist2_res.is_err()) break;

        const u32 cid = next_cpu_id++;
        mbox->pml4_phys = pml4;
        mbox->stack_top = stack_res.value().usable_va + as<u64>(kApStackPages) * as<u64>(kPageSize);
        mbox->entry_va = reinterpret_cast<u64>(&bare_x86_64_ap_entry);
        mbox->mailbox_hhdm_va = reinterpret_cast<u64>(mbox);
        mbox->ist1_top = ist1_res.value().usable_va + as<u64>(kApIstPages) * as<u64>(kPageSize);
        mbox->ist2_top = ist2_res.value().usable_va + as<u64>(kApIstPages) * as<u64>(kPageSize);
        mbox->cpu_id = cid;
        mbox->apic_id = apic_id;
        mbox->started.store(0u, MemoryOrder::Relaxed);
        mbox->ready.store(0u, MemoryOrder::Release);

        // Intel SDM INIT-SIPI-SIPI sequence.
        x86_64_lapic_send_init(apic_id);
        sleep_us(10000u);
        x86_64_lapic_send_sipi(apic_id, sipi_vec);
        sleep_us(1000u);
        if (mbox->started.load(MemoryOrder::Acquire) == 0u) {
            x86_64_lapic_send_sipi(apic_id, sipi_vec);
        }

        const u64 start_ns = monotonic_ns();
        while (mbox->ready.load(MemoryOrder::Acquire) == 0u) {
            if (monotonic_ns() - start_ns > 200000000ULL) {
                break;
            }
            cpu_relax();
        }
    }

    // Revoke execute permission on the lower-half trampoline page once AP bring-up completes.
    keel::discard(mmu_protect_page(g_tramp_phys, PagePerms::kernel_ro()));
    return online_cpu_count();
}

} // namespace keel::bare
