.section .text.boot, "ax", @progbits
.balign 4
.global _start
_start:
    /* Preserve OpenSBI boot args: a0 = boot hartid, a1 = dtb_phys */
    mv    s0, a0
    mv    s1, a1

    /* Mask S-mode interrupts, enable FPU (FS=Dirty=3<<13), clear SUM (1<<18). */
    csrci sstatus, 2
    csrw  sie, zero
    li    t0, (3 << 13)
    csrs  sstatus, t0
    li    t0, (1 << 18)
    csrc  sstatus, t0
    csrw  sscratch, zero
    mv    gp, zero
    mv    tp, zero

    /* Zero .bss (includes bootstrap Sv48 page tables). */
    la    t0, __bss_start
    la    t1, __bss_end
.Lbss_zero:
    bgeu  t0, t1, .Lbss_done
    sd    zero, 0(t0)
    addi  t0, t0, 8
    j     .Lbss_zero
.Lbss_done:

    /* Populate early Sv48 bootstrap page tables:
     *   L3[0]   -> boot_pt_l2_low  (identity map [0 .. 16 GiB))
     *   L3[256] -> boot_pt_l2_hhdm (HHDM 0xFFFF800000000000 + [0 .. 16 GiB))
     */
    la    t0, boot_pt_l3
    la    t1, boot_pt_l2_low
    srli  t2, t1, 12
    slli  t2, t2, 10
    ori   t2, t2, 0x01          /* Valid non-leaf table pointer (R=W=X=0) */
    sd    t2, 0(t0)

    la    t3, boot_pt_l2_hhdm
    srli  t2, t3, 12
    slli  t2, t2, 10
    ori   t2, t2, 0x01
    li    t4, 256 * 8
    add   t4, t0, t4
    sd    t2, 0(t4)

    /* Fill 16 x 1 GiB leaf gigapages for early boot identity + HHDM. */
    li    t4, 0                 /* index 0..15 */
    li    t5, 16
.Lfill_1g:
    slli  t6, t4, 28            /* (pa >> 12) << 10 where pa = i * 1GiB => i << 28 */
    ori   a2, t6, 0xCF          /* V|R|W|X|A|D (low identity) */
    ori   a3, t6, 0xC7          /* V|R|W|A|D   (HHDM, NX) */
    slli  a4, t4, 3
    add   a5, t1, a4
    sd    a2, 0(a5)
    add   a5, t3, a4
    sd    a3, 0(a5)
    addi  t4, t4, 1
    bltu  t4, t5, .Lfill_1g

    /* Activate Sv48 (MODE = 9 << 60). */
    srli  t2, t0, 12
    li    t3, 9
    slli  t3, t3, 60
    or    t2, t2, t3
    sfence.vma zero, zero
    csrw  satp, t2
    sfence.vma zero, zero
    fence.i

    /* Install Direct-mode S-mode trap vector. */
    la    t0, bare_riscv64_trap_entry
    csrw  stvec, t0

    /* Set up boot stack and enter C++. */
    la    sp, __stack_top
    mv    a0, s0
    mv    a1, s1
    call  bare_riscv64_entry

.Lhang:
    wfi
    j     .Lhang

/* ============================================================================
 * Trap entry (S-mode & U-mode) — Riscv64TrapFrame = 544 bytes (16B aligned)
 *   Offsets:
 *     0..240 : x1(ra)..x31(t6)  ((reg - 1) * 8)
 *     248    : sstatus
 *     256    : sepc
 *     264    : scause
 *     272    : stval
 *     280    : fcsr
 *     288..536: f0..f31
 * ============================================================================ */
.section .text.vectors, "ax", @progbits
.balign 4
.global bare_riscv64_trap_entry
bare_riscv64_trap_entry:
    csrrw gp, sscratch, gp
    bnez  gp, .Ltrap_from_user

    /* Trap from S-mode: sscratch holds kernel CpuLocal*, gp is 0. */
    csrr  gp, sscratch
    csrw  sscratch, zero
    addi  sp, sp, -544
    sd    ra, 0(sp)
    addi  ra, sp, 544
    sd    ra, 8(sp)             /* pre-trap kernel sp */
    sd    gp, 16(sp)
    sd    tp, 24(sp)
    j     .Lsave_rest

.Ltrap_from_user:
    /* Trap from U-mode: gp = &CpuLocal, sscratch = user_gp. */
    sd    sp, 120(gp)           /* CpuLocal::syscall_user_sp_scratch = user_sp */
    ld    sp, 104(gp)           /* sp = CpuLocal::kernel_sp_top */
    addi  sp, sp, -544
    sd    ra, 0(sp)
    ld    ra, 120(gp)
    sd    ra, 8(sp)             /* user_sp */
    csrr  ra, sscratch
    sd    ra, 16(sp)            /* user_gp */
    csrw  sscratch, zero        /* now in S-mode */
    sd    tp, 24(sp)            /* user_tp */
    ld    tp, 112(gp)           /* kernel tp = CpuLocal::kernel_tls_tcb */

.Lsave_rest:
    sd    t0,  32(sp)
    sd    t1,  40(sp)
    sd    t2,  48(sp)
    sd    s0,  56(sp)
    sd    s1,  64(sp)
    sd    a0,  72(sp)
    sd    a1,  80(sp)
    sd    a2,  88(sp)
    sd    a3,  96(sp)
    sd    a4,  104(sp)
    sd    a5,  112(sp)
    sd    a6,  120(sp)
    sd    a7,  128(sp)
    sd    s2,  136(sp)
    sd    s3,  144(sp)
    sd    s4,  152(sp)
    sd    s5,  160(sp)
    sd    s6,  168(sp)
    sd    s7,  176(sp)
    sd    s8,  184(sp)
    sd    s9,  192(sp)
    sd    s10, 200(sp)
    sd    s11, 208(sp)
    sd    t3,  216(sp)
    sd    t4,  224(sp)
    sd    t5,  232(sp)
    sd    t6,  240(sp)

    csrr  t0, sstatus
    csrr  t1, sepc
    csrr  t2, scause
    csrr  t3, stval
    sd    t0, 248(sp)
    sd    t1, 256(sp)
    sd    t2, 264(sp)
    sd    t3, 272(sp)

    /* Ensure S-mode trap handlers never run with SUM=1. */
    li    t4, (1 << 18)
    csrc  sstatus, t4

    frcsr t0
    sd    t0, 280(sp)
    fsd   f0,  288(sp)
    fsd   f1,  296(sp)
    fsd   f2,  304(sp)
    fsd   f3,  312(sp)
    fsd   f4,  320(sp)
    fsd   f5,  328(sp)
    fsd   f6,  336(sp)
    fsd   f7,  344(sp)
    fsd   f8,  352(sp)
    fsd   f9,  360(sp)
    fsd   f10, 368(sp)
    fsd   f11, 376(sp)
    fsd   f12, 384(sp)
    fsd   f13, 392(sp)
    fsd   f14, 400(sp)
    fsd   f15, 408(sp)
    fsd   f16, 416(sp)
    fsd   f17, 424(sp)
    fsd   f18, 432(sp)
    fsd   f19, 440(sp)
    fsd   f20, 448(sp)
    fsd   f21, 456(sp)
    fsd   f22, 464(sp)
    fsd   f23, 472(sp)
    fsd   f24, 480(sp)
    fsd   f25, 488(sp)
    fsd   f26, 496(sp)
    fsd   f27, 504(sp)
    fsd   f28, 512(sp)
    fsd   f29, 520(sp)
    fsd   f30, 528(sp)
    fsd   f31, 536(sp)

    mv    a0, sp
    call  bare_riscv64_handle_trap

    /* Restore FPU state. */
    fld   f0,  288(sp)
    fld   f1,  296(sp)
    fld   f2,  304(sp)
    fld   f3,  312(sp)
    fld   f4,  320(sp)
    fld   f5,  328(sp)
    fld   f6,  336(sp)
    fld   f7,  344(sp)
    fld   f8,  352(sp)
    fld   f9,  360(sp)
    fld   f10, 368(sp)
    fld   f11, 376(sp)
    fld   f12, 384(sp)
    fld   f13, 392(sp)
    fld   f14, 400(sp)
    fld   f15, 408(sp)
    fld   f16, 416(sp)
    fld   f17, 424(sp)
    fld   f18, 432(sp)
    fld   f19, 440(sp)
    fld   f20, 448(sp)
    fld   f21, 456(sp)
    fld   f22, 464(sp)
    fld   f23, 472(sp)
    fld   f24, 480(sp)
    fld   f25, 488(sp)
    fld   f26, 496(sp)
    fld   f27, 504(sp)
    fld   f28, 512(sp)
    fld   f29, 520(sp)
    fld   f30, 528(sp)
    fld   f31, 536(sp)
    ld    t0, 280(sp)
    fscsr t0

    /* Restore sstatus and sepc. */
    ld    t0, 248(sp)
    ld    t1, 256(sp)
    csrw  sstatus, t0
    csrw  sepc, t1

    /* Check SPP (bit 8): 0 = returning to U-mode, 1 = returning to S-mode. */
    andi  t0, t0, (1 << 8)
    bnez  t0, .Lret_to_supervisor

    /* Returning to U-mode: park current hart's CpuLocal* in sscratch. */
    csrw  sscratch, gp
    ld    ra,  0(sp)
    ld    gp,  16(sp)
    ld    tp,  24(sp)
    ld    t0,  32(sp)
    ld    t1,  40(sp)
    ld    t2,  48(sp)
    ld    s0,  56(sp)
    ld    s1,  64(sp)
    ld    a0,  72(sp)
    ld    a1,  80(sp)
    ld    a2,  88(sp)
    ld    a3,  96(sp)
    ld    a4,  104(sp)
    ld    a5,  112(sp)
    ld    a6,  120(sp)
    ld    a7,  128(sp)
    ld    s2,  136(sp)
    ld    s3,  144(sp)
    ld    s4,  152(sp)
    ld    s5,  160(sp)
    ld    s6,  168(sp)
    ld    s7,  176(sp)
    ld    s8,  184(sp)
    ld    s9,  192(sp)
    ld    s10, 200(sp)
    ld    s11, 208(sp)
    ld    t3,  216(sp)
    ld    t4,  224(sp)
    ld    t5,  232(sp)
    ld    t6,  240(sp)
    ld    sp,  8(sp)            /* user_sp */
    sret

.Lret_to_supervisor:
    /* Keep sscratch=0 and DO NOT overwrite gp (thread may have migrated across harts). */
    csrw  sscratch, zero
    ld    ra,  0(sp)
    ld    tp,  24(sp)
    ld    t0,  32(sp)
    ld    t1,  40(sp)
    ld    t2,  48(sp)
    ld    s0,  56(sp)
    ld    s1,  64(sp)
    ld    a0,  72(sp)
    ld    a1,  80(sp)
    ld    a2,  88(sp)
    ld    a3,  96(sp)
    ld    a4,  104(sp)
    ld    a5,  112(sp)
    ld    a6,  120(sp)
    ld    a7,  128(sp)
    ld    s2,  136(sp)
    ld    s3,  144(sp)
    ld    s4,  152(sp)
    ld    s5,  160(sp)
    ld    s6,  168(sp)
    ld    s7,  176(sp)
    ld    s8,  184(sp)
    ld    s9,  192(sp)
    ld    s10, 200(sp)
    ld    s11, 208(sp)
    ld    t3,  216(sp)
    ld    t4,  224(sp)
    ld    t5,  232(sp)
    ld    t6,  240(sp)
    addi  sp, sp, 544
    sret

/* ============================================================================
 * Secondary hart entry from OpenSBI HSM sbi_hart_start(hartid, entry_pa, slot_pa)
 *   a0 = hartid, a1 = Riscv64ApBootSlot* (phys)
 *   Slot offsets: 0=satp_val, 8=stack_top_va, 16=slot_hhdm_va, 24=cpu_local_va
 * ============================================================================ */
.section .text, "ax", @progbits
.balign 4
.global bare_riscv64_secondary_entry
bare_riscv64_secondary_entry:
    csrci sstatus, 2
    csrw  sie, zero
    li    t0, (3 << 13)
    csrs  sstatus, t0
    li    t0, (1 << 18)
    csrc  sstatus, t0
    csrw  sscratch, zero

    ld    t0, 0(a1)             /* satp_val */
    ld    sp, 8(a1)             /* stack_top_va */
    ld    a0, 16(a1)            /* slot_hhdm_va */
    ld    gp, 24(a1)            /* cpu_local_va */
    mv    tp, zero

    sfence.vma zero, zero
    csrw  satp, t0
    sfence.vma zero, zero
    fence.i

    la    t1, bare_riscv64_trap_entry
    csrw  stvec, t1

    call  bare_riscv64_ap_main
.Lap_hang:
    wfi
    j     .Lap_hang

/* ============================================================================
 * Context switch: (a0 = prev ArchThreadContext*, a1 = next const ArchThreadContext*)
 *   Offsets: 0=ra, 8=sp, 16..104=s0..s11, 112..200=fs0..fs11, 208=fcsr
 * ============================================================================ */
.balign 4
.global bare_riscv64_context_switch
bare_riscv64_context_switch:
    sd    ra,   0(a0)
    sd    sp,   8(a0)
    sd    s0,  16(a0)
    sd    s1,  24(a0)
    sd    s2,  32(a0)
    sd    s3,  40(a0)
    sd    s4,  48(a0)
    sd    s5,  56(a0)
    sd    s6,  64(a0)
    sd    s7,  72(a0)
    sd    s8,  80(a0)
    sd    s9,  88(a0)
    sd    s10, 96(a0)
    sd    s11, 104(a0)
    fsd   fs0,  112(a0)
    fsd   fs1,  120(a0)
    fsd   fs2,  128(a0)
    fsd   fs3,  136(a0)
    fsd   fs4,  144(a0)
    fsd   fs5,  152(a0)
    fsd   fs6,  160(a0)
    fsd   fs7,  168(a0)
    fsd   fs8,  176(a0)
    fsd   fs9,  184(a0)
    fsd   fs10, 192(a0)
    fsd   fs11, 200(a0)
    frcsr t0
    sd    t0, 208(a0)

    ld    t0, 208(a1)
    fscsr t0
    fld   fs0,  112(a1)
    fld   fs1,  120(a1)
    fld   fs2,  128(a1)
    fld   fs3,  136(a1)
    fld   fs4,  144(a1)
    fld   fs5,  152(a1)
    fld   fs6,  160(a1)
    fld   fs7,  168(a1)
    fld   fs8,  176(a1)
    fld   fs9,  184(a1)
    fld   fs10, 192(a1)
    fld   fs11, 200(a1)
    ld    ra,   0(a1)
    ld    sp,   8(a1)
    ld    s0,  16(a1)
    ld    s1,  24(a1)
    ld    s2,  32(a1)
    ld    s3,  40(a1)
    ld    s4,  48(a1)
    ld    s5,  56(a1)
    ld    s6,  64(a1)
    ld    s7,  72(a1)
    ld    s8,  80(a1)
    ld    s9,  88(a1)
    ld    s10, 96(a1)
    ld    s11, 104(a1)
    ret

.balign 4
.global bare_riscv64_thread_start
bare_riscv64_thread_start:
    mv    a0, s0
    mv    s0, zero
    mv    ra, zero
    tail  bare_thread_bootstrap

/* ============================================================================
 * Enter U-mode: (a0 = entry_va, a1 = user_sp, a2 = argc, a3 = argv_va)
 * ============================================================================ */
.balign 4
.global arch_enter_usermode
arch_enter_usermode:
    csrci sstatus, 2            /* disable S-mode IRQ while transitioning */
    csrw  sepc, a0
    csrr  t0, sstatus
    li    t1, (1 << 8) | (1 << 18) /* clear SPP (U-mode) and SUM */
    not   t1, t1
    and   t0, t0, t1
    li    t1, (1 << 5) | (3 << 13) /* set SPIE=1 and FS=Dirty */
    or    t0, t0, t1
    csrw  sstatus, t0

    /* Park kernel CpuLocal* in sscratch for next trap from U-mode. */
    csrw  sscratch, gp

    mv    sp, a1
    mv    a0, a2                /* argc */
    mv    a1, a3                /* argv */
    mv    a2, zero
    mv    a3, zero
    mv    a4, zero
    mv    a5, zero
    mv    a6, zero
    mv    a7, zero
    mv    gp, zero
    mv    tp, zero
    mv    ra, zero
    mv    s0, zero
    mv    s1, zero
    mv    s2, zero
    mv    s3, zero
    mv    s4, zero
    mv    s5, zero
    mv    s6, zero
    mv    s7, zero
    mv    s8, zero
    mv    s9, zero
    mv    s10, zero
    mv    s11, zero
    mv    t0, zero
    mv    t1, zero
    mv    t2, zero
    mv    t3, zero
    mv    t4, zero
    mv    t5, zero
    mv    t6, zero
    sret

/* ============================================================================
 * Safe user-memory copy with temporary sstatus.SUM=1 and fault-recovery fixup
 *   i32 bare_riscv64_user_copy(void* dst, const void* src, usize len)
 * ============================================================================ */
.balign 4
.global bare_riscv64_user_copy
bare_riscv64_user_copy:
    beqz  a2, .Luc_ok_fast
    addi  sp, sp, -32
    sd    ra, 0(sp)
    sd    s0, 8(sp)
    sd    s1, 16(sp)
    sd    s2, 24(sp)
    mv    s0, a0
    mv    s1, a1
    mv    s2, a2

    la    a0, .Luc_fault
    call  bare_sched_arm_user_copy_fixup

    li    t0, (1 << 18)         /* sstatus.SUM = 1 */
    csrs  sstatus, t0

    mv    t1, s0
    mv    t2, s1
    mv    t3, s2
.Luc_loop:
    lbu   t4, 0(t2)
    sb    t4, 0(t1)
    addi  t1, t1, 1
    addi  t2, t2, 1
    addi  t3, t3, -1
    bnez  t3, .Luc_loop

    li    t0, (1 << 18)
    csrc  sstatus, t0
    call  bare_sched_clear_user_copy_fixup
    li    a0, 0
    j     .Luc_out

.Luc_fault:
    li    t0, (1 << 18)
    csrc  sstatus, t0
    call  bare_sched_clear_user_copy_fixup
    li    a0, -1

.Luc_out:
    ld    ra, 0(sp)
    ld    s0, 8(sp)
    ld    s1, 16(sp)
    ld    s2, 24(sp)
    addi  sp, sp, 32
    ret

.Luc_ok_fast:
    li    a0, 0
    ret
