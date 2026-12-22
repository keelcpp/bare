.section .text.boot, "ax"
.global _start

_start:
    /* Park secondary cores (check Aff0..Aff3, skip U/MT flags) until SMP bring-up in Milestone 2. */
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

    /* Install early EL1 exception vector table so faults panic cleanly instead of hanging. */
    adrp x0, bare_aarch64_vectors
    add x0, x0, :lo12:bare_aarch64_vectors
    msr vbar_el1, x0
    isb

    /* Zero .bss section. */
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

    /* Jump into C++ entry (which initializes heap/page-pool before running .init_array). */
    bl bare_aarch64_entry

.Lhang:
    wfe
    b .Lhang

/* Macro for one 128-byte architectural AArch64 exception vector slot. */
.macro VEC_ENTRY id
    .balign 128
    mov x0, #\id
    mrs x1, esr_el1
    mrs x2, elr_el1
    mrs x3, far_el1
    b bare_aarch64_exception
.endm

.section .text.vectors, "ax"
.global bare_aarch64_vectors
.balign 2048
bare_aarch64_vectors:
    /* Current EL with SP_EL0 */
    VEC_ENTRY 0
    VEC_ENTRY 1
    VEC_ENTRY 2
    VEC_ENTRY 3
    /* Current EL with SP_ELx */
    VEC_ENTRY 4
    VEC_ENTRY 5
    VEC_ENTRY 6
    VEC_ENTRY 7
    /* Lower EL using AArch64 */
    VEC_ENTRY 8
    VEC_ENTRY 9
    VEC_ENTRY 10
    VEC_ENTRY 11
    /* Lower EL using AArch32 */
    VEC_ENTRY 12
    VEC_ENTRY 13
    VEC_ENTRY 14
    VEC_ENTRY 15
