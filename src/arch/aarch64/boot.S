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
    wfe
    b .Lpark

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
    /* Enable FP/NEON instructions before entering any compiled C++ code. */
    mov x0, #(3 << 20)
    msr cpacr_el1, x0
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

/* Exception vector entry: saves TrapFrame on stack so fault probes can safely recover via eret. */
.macro VEC_ENTRY id
    .balign 128
    stp x0, x1, [sp, #-208]!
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
    /* TrapFrame layout (208 bytes):
     *   [0..15]:   orig x0, x1
     *   [16..143]: x2..x17
     *   [144..159]: x18, x29
     *   [160..175]: x30, elr_el1
     *   [176..191]: spsr_el1, esr_el1
     *   [192..207]: far_el1, vec_id
     */
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x29, [sp, #144]
    mrs x2, elr_el1
    stp x30, x2, [sp, #160]
    mrs x3, spsr_el1
    mrs x4, esr_el1
    stp x3, x4, [sp, #176]
    mrs x5, far_el1
    stp x5, x0, [sp, #192]

    mov x0, sp
    bl bare_aarch64_handle_exception

    /* Restore updated ELR_EL1 / SPSR_EL1 and volatile registers on probe recovery. */
    ldp x30, x2, [sp, #160]
    msr elr_el1, x2
    ldr x3, [sp, #176]
    msr spsr_el1, x3
    ldp x18, x29, [sp, #144]
    ldp x16, x17, [sp, #128]
    ldp x14, x15, [sp, #112]
    ldp x12, x13, [sp, #96]
    ldp x10, x11, [sp, #80]
    ldp x8, x9, [sp, #64]
    ldp x6, x7, [sp, #48]
    ldp x4, x5, [sp, #32]
    ldp x2, x3, [sp, #16]
    ldp x0, x1, [sp], #208
    eret
