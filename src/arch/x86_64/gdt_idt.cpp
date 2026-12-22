#include "keel/bare/arch.h"
#include "keel/core.h"
#include "keel/number.h"

namespace keel::bare {

bool x86_64_try_recover_fault_probe(u64 vector, u64 fault_addr, u64& rip) noexcept;

namespace {

struct __attribute__((packed)) Gdtr {
    u16 limit;
    u64 base;
};

struct __attribute__((packed)) Idtr {
    u16 limit;
    u64 base;
};

struct __attribute__((packed)) IdtEntry {
    u16 offset_low;
    u16 selector;
    u8 ist;
    u8 type_attr;
    u16 offset_mid;
    u32 offset_high;
    u32 reserved;
};

struct __attribute__((packed)) Tss64 {
    u32 reserved0;
    u64 rsp0;
    u64 rsp1;
    u64 rsp2;
    u64 reserved1;
    u64 ist1;
    u64 ist2;
    u64 ist3;
    u64 ist4;
    u64 ist5;
    u64 ist6;
    u64 ist7;
    u64 reserved2;
    u16 reserved3;
    u16 iomap_base;
};

struct X86TrapFrame {
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rdi, rsi, rbp, rdx, rcx, rbx, rax;
    u64 vector;
    u64 error_code;
    u64 rip;
    u64 cs;
    u64 rflags;
    u64 rsp;
    u64 ss;
};

alignas(16) u64 g_gdt[7]{};
alignas(16) Tss64 g_tss{};
alignas(16) IdtEntry g_idt[256]{};
alignas(16) u8 g_ist1_stack[16384]{};

void set_idt_entry(usize vec, void (*handler)(), u8 ist, u8 type_attr) noexcept {
    const u64 addr = reinterpret_cast<u64>(handler);
    g_idt[vec].offset_low = as<u16>(addr & 0xFFFFu);
    g_idt[vec].selector = 0x08u; // Kernel code segment
    g_idt[vec].ist = ist;
    g_idt[vec].type_attr = type_attr;
    g_idt[vec].offset_mid = as<u16>((addr >> 16) & 0xFFFFu);
    g_idt[vec].offset_high = as<u32>((addr >> 32) & 0xFFFFFFFFu);
    g_idt[vec].reserved = 0u;
}

[[nodiscard]] u64 read_cr2() noexcept {
    u64 val = 0u;
    asm volatile("mov %%cr2, %0" : "=r"(val));
    return val;
}

void write_hex_u64(u64 val) noexcept {
    char buf[32]{};
    console_write("0x");
    console_write(format_u64_to(val, 16, false, MutStringRef(buf, sizeof(buf))));
}

} // namespace

extern "C" {
void bare_x86_isr_0();
void bare_x86_isr_1();
void bare_x86_isr_2();
void bare_x86_isr_3();
void bare_x86_isr_4();
void bare_x86_isr_5();
void bare_x86_isr_6();
void bare_x86_isr_7();
void bare_x86_isr_8();
void bare_x86_isr_9();
void bare_x86_isr_10();
void bare_x86_isr_11();
void bare_x86_isr_12();
void bare_x86_isr_13();
void bare_x86_isr_14();
void bare_x86_isr_15();
void bare_x86_isr_16();
void bare_x86_isr_17();
void bare_x86_isr_18();
void bare_x86_isr_19();
void bare_x86_isr_20();
void bare_x86_isr_21();
void bare_x86_isr_22();
void bare_x86_isr_23();
void bare_x86_isr_24();
void bare_x86_isr_25();
void bare_x86_isr_26();
void bare_x86_isr_27();
void bare_x86_isr_28();
void bare_x86_isr_29();
void bare_x86_isr_30();
void bare_x86_isr_31();

void bare_x86_64_handle_exception(X86TrapFrame* frame) noexcept {
    const u64 cr2 = (frame && frame->vector == 14u) ? read_cr2() : 0u;
    if (frame && x86_64_try_recover_fault_probe(frame->vector, cr2, frame->rip)) {
        return;
    }
    char num[32]{};
    console_write("\n[KEEL-BARE] PANIC: x86_64 exception vec=");
    if (frame) {
        console_write(format_u64_to(frame->vector, 10, false, MutStringRef(num, sizeof(num))));
        console_write(" err=");
        write_hex_u64(frame->error_code);
        console_write(" rip=");
        write_hex_u64(frame->rip);
        if (frame->vector == 14u) {
            console_write(" cr2=");
            write_hex_u64(cr2);
        }
    }
    console_write("\n");
    qemu_exit(false);
}
} // extern "C"

asm(
    ".text\n"
    ".macro KEEL_ISR_NOERR vec\n"
    ".global bare_x86_isr_\\vec\n"
    "bare_x86_isr_\\vec:\n"
    "    pushq $0\n"
    "    pushq $\\vec\n"
    "    jmp bare_x86_isr_common\n"
    ".endm\n"
    ".macro KEEL_ISR_ERR vec\n"
    ".global bare_x86_isr_\\vec\n"
    "bare_x86_isr_\\vec:\n"
    "    pushq $\\vec\n"
    "    jmp bare_x86_isr_common\n"
    ".endm\n"
    "KEEL_ISR_NOERR 0\n"
    "KEEL_ISR_NOERR 1\n"
    "KEEL_ISR_NOERR 2\n"
    "KEEL_ISR_NOERR 3\n"
    "KEEL_ISR_NOERR 4\n"
    "KEEL_ISR_NOERR 5\n"
    "KEEL_ISR_NOERR 6\n"
    "KEEL_ISR_NOERR 7\n"
    "KEEL_ISR_ERR   8\n"
    "KEEL_ISR_NOERR 9\n"
    "KEEL_ISR_ERR   10\n"
    "KEEL_ISR_ERR   11\n"
    "KEEL_ISR_ERR   12\n"
    "KEEL_ISR_ERR   13\n"
    "KEEL_ISR_ERR   14\n"
    "KEEL_ISR_NOERR 15\n"
    "KEEL_ISR_NOERR 16\n"
    "KEEL_ISR_ERR   17\n"
    "KEEL_ISR_NOERR 18\n"
    "KEEL_ISR_NOERR 19\n"
    "KEEL_ISR_NOERR 20\n"
    "KEEL_ISR_ERR   21\n"
    "KEEL_ISR_NOERR 22\n"
    "KEEL_ISR_NOERR 23\n"
    "KEEL_ISR_NOERR 24\n"
    "KEEL_ISR_NOERR 25\n"
    "KEEL_ISR_NOERR 26\n"
    "KEEL_ISR_NOERR 27\n"
    "KEEL_ISR_NOERR 28\n"
    "KEEL_ISR_ERR   29\n"
    "KEEL_ISR_ERR   30\n"
    "KEEL_ISR_NOERR 31\n"
    "bare_x86_isr_common:\n"
    "    pushq %rax\n"
    "    pushq %rbx\n"
    "    pushq %rcx\n"
    "    pushq %rdx\n"
    "    pushq %rbp\n"
    "    pushq %rsi\n"
    "    pushq %rdi\n"
    "    pushq %r8\n"
    "    pushq %r9\n"
    "    pushq %r10\n"
    "    pushq %r11\n"
    "    pushq %r12\n"
    "    pushq %r13\n"
    "    pushq %r14\n"
    "    pushq %r15\n"
    "    movq %rsp, %rcx\n"       // Microsoft x64 ABI (ms_abi): 1st arg in %rcx
    "    subq $40, %rsp\n"        // 32-byte shadow space + keep 16-byte alignment (22 qwords pushed = 176B -> +40 = 216B)
    "    andq $-16, %rsp\n"
    "    pushq %rcx\n"            // Save original TrapFrame RSP across call
    "    subq $40, %rsp\n"
    "    call bare_x86_64_handle_exception\n"
    "    addq $40, %rsp\n"
    "    popq %rsp\n"
    "    popq %r15\n"
    "    popq %r14\n"
    "    popq %r13\n"
    "    popq %r12\n"
    "    popq %r11\n"
    "    popq %r10\n"
    "    popq %r9\n"
    "    popq %r8\n"
    "    popq %rdi\n"
    "    popq %rsi\n"
    "    popq %rbp\n"
    "    popq %rdx\n"
    "    popq %rcx\n"
    "    popq %rbx\n"
    "    popq %rax\n"
    "    addq $16, %rsp\n"        // Pop vector and error_code
    "    iretq\n"
);

void x86_64_init_gdt_idt() noexcept {
    // Populate 64-bit GDT (Kernel CS=0x08, DS=0x10, User DS=0x18, CS=0x20, TSS=0x28..0x30).
    g_gdt[0] = 0x0000000000000000ULL;
    g_gdt[1] = 0x00AF9A000000FFFFULL;
    g_gdt[2] = 0x00CF92000000FFFFULL;
    g_gdt[3] = 0x00CFF2000000FFFFULL;
    g_gdt[4] = 0x00AFFA000000FFFFULL;

    g_tss.ist1 = reinterpret_cast<u64>(g_ist1_stack + sizeof(g_ist1_stack));
    g_tss.iomap_base = as<u16>(sizeof(Tss64));

    const u64 tss_base = reinterpret_cast<u64>(&g_tss);
    const u64 tss_limit = as<u64>(sizeof(Tss64) - 1u);
    g_gdt[5] = (tss_limit & 0xFFFFu) |
               ((tss_base & 0xFFFFFFu) << 16) |
               (u64{0x89} << 40) |
               (((tss_limit >> 16) & 0xFu) << 48) |
               (((tss_base >> 24) & 0xFFu) << 56);
    g_gdt[6] = (tss_base >> 32) & 0xFFFFFFFFULL;

    const Gdtr gdtr{as<u16>(sizeof(g_gdt) - 1u), reinterpret_cast<u64>(g_gdt)};
    asm volatile(
        "lgdt (%0)\n"
        "movw $0x10, %%ax\n"
        "movw %%ax, %%ds\n"
        "movw %%ax, %%es\n"
        "movw %%ax, %%fs\n"
        "movw %%ax, %%gs\n"
        "movw %%ax, %%ss\n"
        "pushq $0x08\n"
        "leaq 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        "movw $0x28, %%ax\n"
        "ltr %%ax\n"
        :
        : "r"(&gdtr)
        : "rax", "memory"
    );

    using IsrFn = void (*)();
    const IsrFn stubs[32] = {
        bare_x86_isr_0,  bare_x86_isr_1,  bare_x86_isr_2,  bare_x86_isr_3,
        bare_x86_isr_4,  bare_x86_isr_5,  bare_x86_isr_6,  bare_x86_isr_7,
        bare_x86_isr_8,  bare_x86_isr_9,  bare_x86_isr_10, bare_x86_isr_11,
        bare_x86_isr_12, bare_x86_isr_13, bare_x86_isr_14, bare_x86_isr_15,
        bare_x86_isr_16, bare_x86_isr_17, bare_x86_isr_18, bare_x86_isr_19,
        bare_x86_isr_20, bare_x86_isr_21, bare_x86_isr_22, bare_x86_isr_23,
        bare_x86_isr_24, bare_x86_isr_25, bare_x86_isr_26, bare_x86_isr_27,
        bare_x86_isr_28, bare_x86_isr_29, bare_x86_isr_30, bare_x86_isr_31,
    };
    for (usize i = 0u; i < 32u; ++i) {
        const u8 ist = (i == 8u || i == 14u) ? u8{1} : u8{0};
        set_idt_entry(i, stubs[i], ist, 0x8Eu);
    }

    const Idtr idtr{as<u16>(sizeof(g_idt) - 1u), reinterpret_cast<u64>(g_idt)};
    asm volatile("lidt (%0)" : : "r"(&idtr) : "memory");
}

} // namespace keel::bare
