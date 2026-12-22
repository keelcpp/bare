#include "keel/bare/arch.h"
#include "keel/bare/cpu.h"
#include "keel/bare/sched.h"
#include "keel/core.h"
#include "keel/number.h"

namespace keel::bare {

bool x86_64_try_recover_fault_probe(u64 vector, u64 fault_addr, u64& rip) noexcept;
void x86_64_handle_hw_irq(u32 vector) noexcept;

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

alignas(16) u64 g_percpu_gdt[kMaxCpus][7]{};
alignas(16) Tss64 g_percpu_tss[kMaxCpus]{};
alignas(16) IdtEntry g_idt[256]{};
alignas(16) u8 g_ist1_stack[16384]{}; // BSP #DF (vector 8)
alignas(16) u8 g_ist2_stack[16384]{}; // BSP #NMI (vector 2)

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
extern void (*const bare_x86_isr_table[256])();

void bare_x86_64_handle_exception(X86TrapFrame* frame) noexcept {
    if (frame && frame->vector >= 32u) {
        x86_64_handle_hw_irq(as<u32>(frame->vector));
        if ((frame->rflags & 0x200ULL) != 0u) {
            sched_preempt_from_irq();
        }
        return;
    }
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
    ".macro KEEL_ISR_8 a b c d e f g h\n"
    "KEEL_ISR_NOERR \\a\n"
    "KEEL_ISR_NOERR \\b\n"
    "KEEL_ISR_NOERR \\c\n"
    "KEEL_ISR_NOERR \\d\n"
    "KEEL_ISR_NOERR \\e\n"
    "KEEL_ISR_NOERR \\f\n"
    "KEEL_ISR_NOERR \\g\n"
    "KEEL_ISR_NOERR \\h\n"
    ".endm\n"
    ".macro KEEL_PTR_8 a b c d e f g h\n"
    ".quad bare_x86_isr_\\a, bare_x86_isr_\\b, bare_x86_isr_\\c, bare_x86_isr_\\d\n"
    ".quad bare_x86_isr_\\e, bare_x86_isr_\\f, bare_x86_isr_\\g, bare_x86_isr_\\h\n"
    ".endm\n"
    // Exceptions 0..31
    "KEEL_ISR_NOERR 0\n  KEEL_ISR_NOERR 1\n  KEEL_ISR_NOERR 2\n  KEEL_ISR_NOERR 3\n"
    "KEEL_ISR_NOERR 4\n  KEEL_ISR_NOERR 5\n  KEEL_ISR_NOERR 6\n  KEEL_ISR_NOERR 7\n"
    "KEEL_ISR_ERR   8\n  KEEL_ISR_NOERR 9\n  KEEL_ISR_ERR   10\n KEEL_ISR_ERR   11\n"
    "KEEL_ISR_ERR   12\n KEEL_ISR_ERR   13\n KEEL_ISR_ERR   14\n KEEL_ISR_NOERR 15\n"
    "KEEL_ISR_NOERR 16\n KEEL_ISR_ERR   17\n KEEL_ISR_NOERR 18\n KEEL_ISR_NOERR 19\n"
    "KEEL_ISR_NOERR 20\n KEEL_ISR_ERR   21\n KEEL_ISR_NOERR 22\n KEEL_ISR_NOERR 23\n"
    "KEEL_ISR_NOERR 24\n KEEL_ISR_NOERR 25\n KEEL_ISR_NOERR 26\n KEEL_ISR_NOERR 27\n"
    "KEEL_ISR_NOERR 28\n KEEL_ISR_ERR   29\n KEEL_ISR_ERR   30\n KEEL_ISR_NOERR 31\n"
    // Hardware / IPI / Spurious IRQs 32..255
    "KEEL_ISR_8 32  33  34  35  36  37  38  39\n"
    "KEEL_ISR_8 40  41  42  43  44  45  46  47\n"
    "KEEL_ISR_8 48  49  50  51  52  53  54  55\n"
    "KEEL_ISR_8 56  57  58  59  60  61  62  63\n"
    "KEEL_ISR_8 64  65  66  67  68  69  70  71\n"
    "KEEL_ISR_8 72  73  74  75  76  77  78  79\n"
    "KEEL_ISR_8 80  81  82  83  84  85  86  87\n"
    "KEEL_ISR_8 88  89  90  91  92  93  94  95\n"
    "KEEL_ISR_8 96  97  98  99  100 101 102 103\n"
    "KEEL_ISR_8 104 105 106 107 108 109 110 111\n"
    "KEEL_ISR_8 112 113 114 115 116 117 118 119\n"
    "KEEL_ISR_8 120 121 122 123 124 125 126 127\n"
    "KEEL_ISR_8 128 129 130 131 132 133 134 135\n"
    "KEEL_ISR_8 136 137 138 139 140 141 142 143\n"
    "KEEL_ISR_8 144 145 146 147 148 149 150 151\n"
    "KEEL_ISR_8 152 153 154 155 156 157 158 159\n"
    "KEEL_ISR_8 160 161 162 163 164 165 166 167\n"
    "KEEL_ISR_8 168 169 170 171 172 173 174 175\n"
    "KEEL_ISR_8 176 177 178 179 180 181 182 183\n"
    "KEEL_ISR_8 184 185 186 187 188 189 190 191\n"
    "KEEL_ISR_8 192 193 194 195 196 197 198 199\n"
    "KEEL_ISR_8 200 201 202 203 204 205 206 207\n"
    "KEEL_ISR_8 208 209 210 211 212 213 214 215\n"
    "KEEL_ISR_8 216 217 218 219 220 221 222 223\n"
    "KEEL_ISR_8 224 225 226 227 228 229 230 231\n"
    "KEEL_ISR_8 232 233 234 235 236 237 238 239\n"
    "KEEL_ISR_8 240 241 242 243 244 245 246 247\n"
    "KEEL_ISR_8 248 249 250 251 252 253 254 255\n"
    "bare_x86_isr_common:\n"
    "    cld\n"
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
    "    movq %rsp, %rbx\n"       // Save TrapFrame pointer (callee-saved in ms_abi)
    "    andq $-16, %rsp\n"       // Guarantee 16-byte alignment for fxsave64 & ms_abi call
    "    subq $512, %rsp\n"
    "    fxsave64 (%rsp)\n"
    "    subq $32, %rsp\n"        // ms_abi 32-byte shadow space (stays 16-byte aligned)
    "    movq %rbx, %rcx\n"       // 1st arg: X86TrapFrame*
    "    call bare_x86_64_handle_exception\n"
    "    addq $32, %rsp\n"
    "    fxrstor64 (%rsp)\n"
    "    movq %rbx, %rsp\n"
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
    // ms_abi callee-saved context switch: %rcx = prev, %rdx = next (240 bytes).
    ".global bare_x86_64_context_switch\n"
    ".balign 16\n"
    "bare_x86_64_context_switch:\n"
    "    movq %rsp, 0x00(%rcx)\n"
    "    movq %rbx, 0x08(%rcx)\n"
    "    movq %rbp, 0x10(%rcx)\n"
    "    movq %rdi, 0x18(%rcx)\n"
    "    movq %rsi, 0x20(%rcx)\n"
    "    movq %r12, 0x28(%rcx)\n"
    "    movq %r13, 0x30(%rcx)\n"
    "    movq %r14, 0x38(%rcx)\n"
    "    movq %r15, 0x40(%rcx)\n"
    "    stmxcsr 0x48(%rcx)\n"
    "    movups %xmm6,  0x50(%rcx)\n"
    "    movups %xmm7,  0x60(%rcx)\n"
    "    movups %xmm8,  0x70(%rcx)\n"
    "    movups %xmm9,  0x80(%rcx)\n"
    "    movups %xmm10, 0x90(%rcx)\n"
    "    movups %xmm11, 0xA0(%rcx)\n"
    "    movups %xmm12, 0xB0(%rcx)\n"
    "    movups %xmm13, 0xC0(%rcx)\n"
    "    movups %xmm14, 0xD0(%rcx)\n"
    "    movups %xmm15, 0xE0(%rcx)\n"
    "    movups 0x50(%rdx), %xmm6\n"
    "    movups 0x60(%rdx), %xmm7\n"
    "    movups 0x70(%rdx), %xmm8\n"
    "    movups 0x80(%rdx), %xmm9\n"
    "    movups 0x90(%rdx), %xmm10\n"
    "    movups 0xA0(%rdx), %xmm11\n"
    "    movups 0xB0(%rdx), %xmm12\n"
    "    movups 0xC0(%rdx), %xmm13\n"
    "    movups 0xD0(%rdx), %xmm14\n"
    "    movups 0xE0(%rdx), %xmm15\n"
    "    ldmxcsr 0x48(%rdx)\n"
    "    movq 0x08(%rdx), %rbx\n"
    "    movq 0x10(%rdx), %rbp\n"
    "    movq 0x18(%rdx), %rdi\n"
    "    movq 0x20(%rdx), %rsi\n"
    "    movq 0x28(%rdx), %r12\n"
    "    movq 0x30(%rdx), %r13\n"
    "    movq 0x38(%rdx), %r14\n"
    "    movq 0x40(%rdx), %r15\n"
    "    movq 0x00(%rdx), %rsp\n"
    "    retq\n"
    ".global bare_x86_64_thread_start\n"
    ".balign 16\n"
    "bare_x86_64_thread_start:\n"
    "    xorq %rbp, %rbp\n"
    "    movq %r12, %rcx\n"
    "    subq $32, %rsp\n"
    "    callq bare_thread_bootstrap\n"
    "1:\n"
    "    hlt\n"
    "    jmp 1b\n"
    ".section .rdata,\"dr\"\n"
    ".balign 8\n"
    ".global bare_x86_isr_table\n"
    "bare_x86_isr_table:\n"
    "KEEL_PTR_8 0   1   2   3   4   5   6   7\n"
    "KEEL_PTR_8 8   9   10  11  12  13  14  15\n"
    "KEEL_PTR_8 16  17  18  19  20  21  22  23\n"
    "KEEL_PTR_8 24  25  26  27  28  29  30  31\n"
    "KEEL_PTR_8 32  33  34  35  36  37  38  39\n"
    "KEEL_PTR_8 40  41  42  43  44  45  46  47\n"
    "KEEL_PTR_8 48  49  50  51  52  53  54  55\n"
    "KEEL_PTR_8 56  57  58  59  60  61  62  63\n"
    "KEEL_PTR_8 64  65  66  67  68  69  70  71\n"
    "KEEL_PTR_8 72  73  74  75  76  77  78  79\n"
    "KEEL_PTR_8 80  81  82  83  84  85  86  87\n"
    "KEEL_PTR_8 88  89  90  91  92  93  94  95\n"
    "KEEL_PTR_8 96  97  98  99  100 101 102 103\n"
    "KEEL_PTR_8 104 105 106 107 108 109 110 111\n"
    "KEEL_PTR_8 112 113 114 115 116 117 118 119\n"
    "KEEL_PTR_8 120 121 122 123 124 125 126 127\n"
    "KEEL_PTR_8 128 129 130 131 132 133 134 135\n"
    "KEEL_PTR_8 136 137 138 139 140 141 142 143\n"
    "KEEL_PTR_8 144 145 146 147 148 149 150 151\n"
    "KEEL_PTR_8 152 153 154 155 156 157 158 159\n"
    "KEEL_PTR_8 160 161 162 163 164 165 166 167\n"
    "KEEL_PTR_8 168 169 170 171 172 173 174 175\n"
    "KEEL_PTR_8 176 177 178 179 180 181 182 183\n"
    "KEEL_PTR_8 184 185 186 187 188 189 190 191\n"
    "KEEL_PTR_8 192 193 194 195 196 197 198 199\n"
    "KEEL_PTR_8 200 201 202 203 204 205 206 207\n"
    "KEEL_PTR_8 208 209 210 211 212 213 214 215\n"
    "KEEL_PTR_8 216 217 218 219 220 221 222 223\n"
    "KEEL_PTR_8 224 225 226 227 228 229 230 231\n"
    "KEEL_PTR_8 232 233 234 235 236 237 238 239\n"
    "KEEL_PTR_8 240 241 242 243 244 245 246 247\n"
    "KEEL_PTR_8 248 249 250 251 252 253 254 255\n"
    ".text\n"
);

void x86_64_init_cpu_gdt_tss(u32 cpu_id, u64 ist1_top, u64 ist2_top) noexcept {
    if (cpu_id >= kMaxCpus) return;
    // Enable CR4.OSFXSR (bit 9) and CR4.OSXMMEXCPT (bit 10) for fxsave64 / fxrstor64 in ISRs.
    u64 cr4 = 0u;
    asm volatile(
        "mov %%cr4, %0\n"
        "or $(3 << 9), %0\n"
        "mov %0, %%cr4\n"
        : "=&r"(cr4)
        :
        : "memory"
    );

    u64* gdt = g_percpu_gdt[cpu_id];
    Tss64& tss = g_percpu_tss[cpu_id];
    tss = Tss64{};

    // Populate 64-bit GDT (Kernel CS=0x08, DS=0x10, User DS=0x18, CS=0x20, TSS=0x28..0x30).
    gdt[0] = 0x0000000000000000ULL;
    gdt[1] = 0x00AF9A000000FFFFULL;
    gdt[2] = 0x00CF92000000FFFFULL;
    gdt[3] = 0x00CFF2000000FFFFULL;
    gdt[4] = 0x00AFFA000000FFFFULL;

    tss.ist1 = ist1_top;
    tss.ist2 = ist2_top;
    tss.iomap_base = as<u16>(sizeof(Tss64));

    const u64 tss_base = reinterpret_cast<u64>(&tss);
    const u64 tss_limit = as<u64>(sizeof(Tss64) - 1u);
    gdt[5] = (tss_limit & 0xFFFFu) |
             ((tss_base & 0xFFFFFFu) << 16) |
             (u64{0x89} << 40) |
             (((tss_limit >> 16) & 0xFu) << 48) |
             (((tss_base >> 24) & 0xFFu) << 56);
    gdt[6] = (tss_base >> 32) & 0xFFFFFFFFULL;

    const Gdtr gdtr{as<u16>(sizeof(g_percpu_gdt[0]) - 1u), reinterpret_cast<u64>(gdt)};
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
}

void x86_64_set_kernel_stack_top(u64 rsp0) noexcept {
    const u32 cid = current_cpu_id();
    if (cid < kMaxCpus) {
        g_percpu_tss[cid].rsp0 = rsp0;
    }
}

void x86_64_load_idt() noexcept {
    const Idtr idtr{as<u16>(sizeof(g_idt) - 1u), reinterpret_cast<u64>(g_idt)};
    asm volatile("lidt (%0)" : : "r"(&idtr) : "memory");
}

void x86_64_init_gdt_idt() noexcept {
    x86_64_init_cpu_gdt_tss(
        0u,
        reinterpret_cast<u64>(g_ist1_stack + sizeof(g_ist1_stack)),
        reinterpret_cast<u64>(g_ist2_stack + sizeof(g_ist2_stack))
    );

    for (usize i = 0u; i < 256u; ++i) {
        u8 ist = 0u;
        if (i == 8u) {
            ist = 1u; // #DF dedicated emergency stack (catches kernel stack guard-page overflow)
        } else if (i == 2u) {
            ist = 2u; // #NMI dedicated stack; #PF stays on ist=0 (re-entrant on current kernel stack)
        }
        set_idt_entry(i, bare_x86_isr_table[i], ist, 0x8Eu);
    }

    x86_64_load_idt();
}

} // namespace keel::bare
