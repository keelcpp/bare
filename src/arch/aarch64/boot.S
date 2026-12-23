.section .text.boot, "ax"
.global _start

/* Standard 64-byte ARM64 Linux/QEMU Image header so QEMU loads kernel8.img and passes DTB in x0. */
_start:
    b _start_code               /* 0x00: code0 */
    nop                         /* 0x04: code1 */
    .quad 0x80000               /* 0x08: text_offset */
    .quad __image_size          /* 0x10: image_size */
    .quad 0                     /* 0x18: flags (little-endian, 4 KiB pages) */
    .quad 0                     /* 0x20: res2 */
    .quad 0                     /* 0x28: res3 */
    .quad 0                     /* 0x30: res4 */
    .long 0x644D5241            /* 0x38: magic ("ARM\x64") */
    .long 0                     /* 0x3C: res5 */

_start_code:
    /* Preserve physical DTB pointer passed by firmware/QEMU in x0. */
    mov x21, x0

    /* Park secondary cores (check Aff0..Aff3, skip U/MT flags) until SMP bring-up in M2. */
    mrs x0, mpidr_el1
    ldr x1, =0xFF00FFFFFF
    and x0, x0, x1
    cbz x0, .Lprimary_core
.Lpark:
    adrp x1, g_aarch64_park_mailbox
    add x1, x1, :lo12:g_aarch64_park_mailbox
.Lpark_wait:
    ldr x2, [x1, #0]
    cmp x2, x0
    b.eq .Lpark_wake
    wfe
    b .Lpark_wait
.Lpark_wake:
    ldr x0, [x1, #8]
    b bare_aarch64_secondary_entry

.Lprimary_core:
    /* Drop from EL2 to EL1 if launched in EL2 (QEMU virt / Raspberry Pi 4). */
    mrs x0, CurrentEL
    and x0, x0, #0xC
    cmp x0, #0x8
    b.ne .Lin_el1

    /* Allow EL1 access to physical/virtual timers without trapping. */
    mrs x0, cnthctl_el2
    orr x0, x0, #0x3
    msr cnthctl_el2, x0
    msr cntvoff_el2, xzr

    /* Configure EL1 as AArch64. */
    mov x0, #(1 << 31)
    msr hcr_el2, x0

    /* Mask DAIF and return into EL1h. */
    mov x0, #0x3C5
    msr spsr_el2, x0
    adr x0, .Lin_el1
    msr elr_el2, x0
    eret

.Lin_el1:
    /* Enable FP/NEON instructions and clear TPIDR_EL1 before entering any compiled C++ code. */
    mov x0, #(3 << 20)
    msr cpacr_el1, x0
    msr tpidr_el1, xzr
    isb

    /* Set up 64 KiB boot stack. */
    adrp x0, __stack_top
    add x0, x0, :lo12:__stack_top
    mov sp, x0

    /* Install early EL1 exception vector table. */
    adrp x0, bare_aarch64_vectors
    add x0, x0, :lo12:bare_aarch64_vectors
    msr vbar_el1, x0
    isb

    /* Zero .bss section (includes __boot_pt_l0 and __boot_pt_l1). */
    adrp x0, __bss_start
    add x0, x0, :lo12:__bss_start
    adrp x1, __bss_end
    add x1, x1, :lo12:__bss_end
.Lbss_loop:
    cmp x0, x1
    b.hs .Lbss_done
    str xzr, [x0], #8
    b .Lbss_loop
.Lbss_done:

    /* Build early 1 GiB-block bootstrap page tables covering 0..4 GiB in both TTBR0 and TTBR1 (HHDM). */
    adrp x0, __boot_pt_l0
    add x0, x0, :lo12:__boot_pt_l0
    adrp x1, __boot_pt_l1
    add x1, x1, :lo12:__boot_pt_l1

    /* L0[0] (TTBR0 identity 0..512 GiB) and L0[256] (TTBR1 HHDM 0xFFFF8000_00000000..) -> L1 table */
    orr x2, x1, #0x3
    str x2, [x0, #0]
    str x2, [x0, #(256 * 8)]

    /* L1[0]: 0x00000000..0x3FFFFFFF (Device-nGnRnE, Attr1, AF, UXN|PXN) */
    ldr x2, =0x0060000000000405
    str x2, [x1, #0]

    /* L1[1..63]: 0x40000000..0xFFFFFFFFF (1..64 GiB Normal WB Inner-Shareable, Attr0, AF, SH=3) */
    ldr x2, =0x0000000040000701
    mov x4, #1
    lsl x4, x4, #30
    mov x3, #1
.Lboot_l1_loop:
    str x2, [x1, x3, lsl #3]
    add x2, x2, x4
    add x3, x3, #1
    cmp x3, #64
    b.lo .Lboot_l1_loop

    /* MAIR_EL1: Attr0 = 0xFF (Normal WB), Attr1 = 0x00 (Device-nGnRnE), Attr2 = 0x44 (Normal NC/WC) */
    ldr x2, =0x00000000004400FF
    msr mair_el1, x2

    /* TCR_EL1: 48-bit VA (T0SZ=T1SZ=16), 4 KiB granule (TG0=0b00, TG1=0b10), WB ISH, IPS from HW */
    mrs x3, id_aa64mmfr0_el1
    and x3, x3, #0xF
    cmp x3, #5
    b.ls .Lips_ok
    mov x3, #5
.Lips_ok:
    ldr x2, =0x00000000B5103510
    orr x2, x2, x3, lsl #32
    msr tcr_el1, x2

    /* Install TTBR0_EL1 (boot identity) and TTBR1_EL1 (higher-half HHDM). */
    msr ttbr0_el1, x0
    msr ttbr1_el1, x0
    dsb ish
    tlbi vmalle1
    dsb ish
    isb

    /* Enable MMU (M=bit 0), Data cache (C=bit 2), and Instruction cache (I=bit 12). */
    mrs x2, sctlr_el1
    orr x2, x2, #(1 << 0)
    orr x2, x2, #(1 << 2)
    orr x2, x2, #(1 << 12)
    msr sctlr_el1, x2
    isb

    /* Enter C++ with preserved DTB physical address in x0. */
    mov x0, x21
    bl bare_aarch64_entry

.Lhang:
    wfe
    b .Lhang

/* Secondary core entry point invoked by spin-table firmware (e.g. Raspberry Pi 4 armstub8). */
.global bare_aarch64_spintable_entry
bare_aarch64_spintable_entry:
    adrp x1, g_aarch64_park_mailbox
    add x1, x1, :lo12:g_aarch64_park_mailbox
    ldr x0, [x1, #8]
    b bare_aarch64_secondary_entry

/* Secondary core entry point invoked by PSCI_0_2_FN64_CPU_ON with x0 = phys(&AArch64ApBootSlot).
 * Slot layout:
 *   [0]:  u64 ttbr0_phys
 *   [8]:  u64 ttbr1_phys
 *   [16]: u64 stack_top (KernelVM Guard-Paged virtual stack)
 *   [24]: u64 slot_hhdm_va
 */
.global bare_aarch64_secondary_entry
bare_aarch64_secondary_entry:
    mov x19, x0

    mrs x0, CurrentEL
    and x0, x0, #0xC
    cmp x0, #0x8
    b.ne .Lap_el1

    mrs x0, cnthctl_el2
    orr x0, x0, #0x3
    msr cnthctl_el2, x0
    msr cntvoff_el2, xzr

    mov x0, #(1 << 31)
    msr hcr_el2, x0

    mov x0, #0x3C5
    msr spsr_el2, x0
    adr x0, .Lap_el1
    msr elr_el2, x0
    eret

.Lap_el1:
    mov x0, #(3 << 20)
    msr cpacr_el1, x0
    msr tpidr_el1, xzr
    isb

    adrp x0, bare_aarch64_vectors
    add x0, x0, :lo12:bare_aarch64_vectors
    msr vbar_el1, x0
    isb

    ldr x2, =0x00000000004400FF
    msr mair_el1, x2

    mrs x3, id_aa64mmfr0_el1
    and x3, x3, #0xF
    cmp x3, #5
    b.ls .Lap_ips_ok
    mov x3, #5
.Lap_ips_ok:
    ldr x2, =0x00000000B5103510
    orr x2, x2, x3, lsl #32
    msr tcr_el1, x2

    ldr x0, [x19, #0]
    ldr x1, [x19, #8]
    msr ttbr0_el1, x0
    msr ttbr1_el1, x1
    dsb ish
    tlbi vmalle1
    ic iallu
    dsb ish
    isb

    mrs x2, sctlr_el1
    orr x2, x2, #(1 << 0)
    orr x2, x2, #(1 << 2)
    orr x2, x2, #(1 << 12)
    msr sctlr_el1, x2
    isb

    ldr x0, [x19, #16]
    mov sp, x0
    ldr x0, [x19, #24]
    bl bare_aarch64_ap_main

.Lap_park:
    wfe
    b .Lap_park

/* Exception vector entry: allocates 832-byte TrapFrame (GPRs + sysregs + FPCR/FPSR + Q0..Q31 + SP_EL0/TPIDR_EL0). */
.macro VEC_ENTRY id
    .balign 128
    sub sp, sp, #832
    stp x0, x1, [sp, #0]
    mov x0, #\id
    b .Lvec_common
.endm

.section .text.vectors, "ax"
.global bare_aarch64_vectors
.balign 2048
bare_aarch64_vectors:
    VEC_ENTRY 0
    VEC_ENTRY 1
    VEC_ENTRY 2
    VEC_ENTRY 3
    VEC_ENTRY 4
    VEC_ENTRY 5
    VEC_ENTRY 6
    VEC_ENTRY 7
    VEC_ENTRY 8
    VEC_ENTRY 9
    VEC_ENTRY 10
    VEC_ENTRY 11
    VEC_ENTRY 12
    VEC_ENTRY 13
    VEC_ENTRY 14
    VEC_ENTRY 15

.Lvec_common:
    /* TrapFrame layout (832 bytes, 16-byte aligned):
     *   [0..239]:   x0..x29
     *   [240..255]: x30, elr_el1
     *   [256..271]: spsr_el1, esr_el1
     *   [272..287]: far_el1, vec_id
     *   [288..303]: fpcr, fpsr
     *   [304..815]: q0..q31 (32 * 16 = 512 bytes)
     *   [816..831]: sp_el0, tpidr_el0
     */
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    mrs x2, elr_el1
    stp x30, x2, [sp, #240]
    mrs x3, spsr_el1
    mrs x4, esr_el1
    stp x3, x4, [sp, #256]
    mrs x5, far_el1
    stp x5, x0, [sp, #272]
    mrs x2, fpcr
    mrs x3, fpsr
    stp x2, x3, [sp, #288]
    mrs x2, sp_el0
    mrs x4, tpidr_el0
    str x2, [sp, #816]
    str x4, [sp, #824]
    ldr x3, [sp, #256]
    tst x3, #0xF
    b.ne .Lskip_ktls_restore
    mrs x4, tpidr_el1
    cbz x4, .Lskip_ktls_restore
    ldr x5, [x4, #112]
    msr tpidr_el0, x5
    isb
.Lskip_ktls_restore:

    stp q0,  q1,  [sp, #304]
    stp q2,  q3,  [sp, #336]
    stp q4,  q5,  [sp, #368]
    stp q6,  q7,  [sp, #400]
    stp q8,  q9,  [sp, #432]
    stp q10, q11, [sp, #464]
    stp q12, q13, [sp, #496]
    stp q14, q15, [sp, #528]
    stp q16, q17, [sp, #560]
    stp q18, q19, [sp, #592]
    stp q20, q21, [sp, #624]
    stp q22, q23, [sp, #656]
    stp q24, q25, [sp, #688]
    stp q26, q27, [sp, #720]
    stp q28, q29, [sp, #752]
    stp q30, q31, [sp, #784]

    mov x0, sp
    bl bare_aarch64_handle_exception

    ldp q0,  q1,  [sp, #304]
    ldp q2,  q3,  [sp, #336]
    ldp q4,  q5,  [sp, #368]
    ldp q6,  q7,  [sp, #400]
    ldp q8,  q9,  [sp, #432]
    ldp q10, q11, [sp, #464]
    ldp q12, q13, [sp, #496]
    ldp q14, q15, [sp, #528]
    ldp q16, q17, [sp, #560]
    ldp q18, q19, [sp, #592]
    ldp q20, q21, [sp, #624]
    ldp q22, q23, [sp, #656]
    ldp q24, q25, [sp, #688]
    ldp q26, q27, [sp, #720]
    ldp q28, q29, [sp, #752]
    ldp q30, q31, [sp, #784]

    ldp x2, x3, [sp, #288]
    msr fpcr, x2
    msr fpsr, x3
    ldr x3, [sp, #256]
    tst x3, #0xF
    b.ne .Lskip_utls_restore
    ldr x4, [sp, #816]
    ldr x5, [sp, #824]
    msr sp_el0, x4
    msr tpidr_el0, x5
    isb
.Lskip_utls_restore:
    ldp x30, x2, [sp, #240]
    msr elr_el1, x2
    ldr x3, [sp, #256]
    msr spsr_el1, x3
    ldp x28, x29, [sp, #224]
    ldp x26, x27, [sp, #208]
    ldp x24, x25, [sp, #192]
    ldp x22, x23, [sp, #176]
    ldp x20, x21, [sp, #160]
    ldp x18, x19, [sp, #144]
    ldp x16, x17, [sp, #128]
    ldp x14, x15, [sp, #112]
    ldp x12, x13, [sp, #96]
    ldp x10, x11, [sp, #80]
    ldp x8, x9, [sp, #64]
    ldp x6, x7, [sp, #48]
    ldp x4, x5, [sp, #32]
    ldp x2, x3, [sp, #16]
    ldp x0, x1, [sp, #0]
    add sp, sp, #832
    eret

/* Callee-saved context switch: x0 = ArchThreadContext* prev, x1 = const ArchThreadContext* next.
 * Layout (176 bytes):
 *   [0..95]:   x19..x30
 *   [96]:      sp
 *   [104]:     fpcr
 *   [112..175]: d8..d15
 */
.text
.global bare_aarch64_context_switch
.balign 16
bare_aarch64_context_switch:
    stp x19, x20, [x0, #0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x2, sp
    mrs x3, fpcr
    stp x2, x3, [x0, #96]
    stp d8,  d9,  [x0, #112]
    stp d10, d11, [x0, #128]
    stp d12, d13, [x0, #144]
    stp d14, d15, [x0, #160]

    ldp d8,  d9,  [x1, #112]
    ldp d10, d11, [x1, #128]
    ldp d12, d13, [x1, #144]
    ldp d14, d15, [x1, #160]
    ldp x2, x3, [x1, #96]
    mov sp, x2
    msr fpcr, x3
    ldp x19, x20, [x1, #0]
    ldp x21, x22, [x1, #16]
    ldp x23, x24, [x1, #32]
    ldp x25, x26, [x1, #48]
    ldp x27, x28, [x1, #64]
    ldp x29, x30, [x1, #80]
    ret

.global bare_aarch64_thread_start
.balign 16
bare_aarch64_thread_start:
    mov x29, #0
    mov x30, #0
    mov x0, x19
    bl bare_thread_bootstrap
1:
    wfe
    b 1b

/* Enter EL0t user mode: x0=entry_pc, x1=user_sp, x2=argc, x3=argv_va. */
.global arch_enter_usermode
.balign 16
arch_enter_usermode:
    msr daifset, #0xF
    mrs x4, tpidr_el1
    cbz x4, 1f
    ldr x5, [x4, #104]      /* CpuLocal::kernel_sp_top */
    cbz x5, 1f
    mov sp, x5
1:
    msr sp_el0, x1
    msr tpidr_el0, xzr
    msr elr_el1, x0
    msr spsr_el1, xzr       /* EL0t with IRQs enabled */
    mov x0, x2              /* argc */
    mov x1, x3              /* argv */
    mov x2, #0
    mov x3, #0
    mov x4, #0
    mov x5, #0
    mov x6, #0
    mov x7, #0
    mov x8, #0
    mov x9, #0
    mov x10, #0
    mov x11, #0
    mov x12, #0
    mov x13, #0
    mov x14, #0
    mov x15, #0
    mov x16, #0
    mov x17, #0
    mov x18, #0
    mov x19, #0
    mov x20, #0
    mov x21, #0
    mov x22, #0
    mov x23, #0
    mov x24, #0
    mov x25, #0
    mov x26, #0
    mov x27, #0
    mov x28, #0
    mov x29, #0
    mov x30, #0
    isb
    eret

/* Fault-recoverable byte copy for copy_from_user / copy_to_user.
 * x0=dst, x1=src, x2=len. Returns x0=0 on success or 1 on recovered Data Abort. */
.global bare_aarch64_user_copy
.balign 16
bare_aarch64_user_copy:
    cbz x2, .Luc_ok
    stp x19, x20, [sp, #-32]!
    stp x21, x30, [sp, #16]
    mov x19, x0
    mov x20, x1
    mov x21, x2
    adr x0, .Luc_fault
    bl bare_sched_arm_user_copy_fixup
.Luc_loop:
    ldrb w3, [x20], #1
    strb w3, [x19], #1
    subs x21, x21, #1
    b.ne .Luc_loop
    bl bare_sched_clear_user_copy_fixup
    ldp x21, x30, [sp, #16]
    ldp x19, x20, [sp], #32
.Luc_ok:
    mov x0, #0
    ret
.Luc_fault:
    ldp x21, x30, [sp, #16]
    ldp x19, x20, [sp], #32
    mov x0, #1
    ret
