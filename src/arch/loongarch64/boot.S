.section .text.boot, "ax", @progbits
.balign 4
.global _start
_start:
    /* Preserve QEMU direct ELF boot args: $a0, $a1, $a2 */
    move    $s0, $a0
    move    $s1, $a1
    move    $s2, $a2

    /* Disable interrupts (CRMD.IE = 0), clear ECFG, enable FPU (EUEN.FPE = 1). */
    li.w    $t0, 0x4
    csrxchg $zero, $t0, 0x0     /* CSR.CRMD: clear IE */
    csrwr   $zero, 0x4          /* CSR.ECFG = 0 */
    li.w    $t0, 0x1
    csrwr   $t0, 0x2            /* CSR.EUEN = FPE */
    csrwr   $zero, 0x30         /* CSR.SAVE0 = 0 */
    csrwr   $zero, 0x31         /* CSR.SAVE1 = 0 (CpuLocal*) */
    move    $tp, $zero

    /* Zero .bss */
    la.pcrel $t0, __bss_start
    la.pcrel $t1, __bss_end
.Lbss_zero:
    bgeu    $t0, $t1, .Lbss_done
    st.d    $zero, $t0, 0
    addi.d  $t0, $t0, 8
    b       .Lbss_zero
.Lbss_done:

    /* Install early exception entry (TLBRENTRY is installed during mmu_init). */
    la.pcrel $t0, bare_loongarch64_exc_entry
    csrwr   $t0, 0xc            /* CSR.EENTRY */

    la.pcrel $sp, __stack_top
    move    $a0, $s0
    move    $a1, $s1
    move    $a2, $s2
    bl      bare_loongarch64_entry

.Lhang:
    idle    0
    b       .Lhang

/* ============================================================================
 * 4-level 4 KiB TLB Refill Exception Handler (CSR.TLBRENTRY = 0x88)
 * ============================================================================ */
.section .text.vectors, "ax", @progbits
.balign 4096
.global bare_loongarch64_tlb_refill
bare_loongarch64_tlb_refill:
    csrwr   $t0, 0x8b           /* CSR.TLBRSAVE */
    csrrd   $t0, 0x1b           /* CSR.PGD (auto-selected from PGDL/PGDH by BADV[63]) */
    lddir   $t0, $t0, 3
    lddir   $t0, $t0, 2
    lddir   $t0, $t0, 1
    ldpte   $t0, 0
    ldpte   $t0, 1
    tlbfill
    csrrd   $t0, 0x8b
    ertn

/* ============================================================================
 * General Exception & Interrupt Handler (CSR.EENTRY = 0x0c)
 *   LoongArch64TrapFrame = 560 bytes (16B aligned):
 *     0..240  : $r1($ra)..$r31($s8)  ((reg - 1) * 8)
 *               ra=0, tp=8, sp=16, a0..a7=24..80, t0..t8=88..152, u0=160, fp=168, s0..s8=176..240
 *     248     : CSR.PRMD
 *     256     : CSR.ERA
 *     264     : CSR.ESTAT
 *     272     : CSR.BADV
 *     280     : FCSR0
 *     288     : FCC (packed $fcc0..$fcc7)
 *     296..544: $f0..$f31 (32 * 8 = 256 bytes)
 *     552     : pad
 * ============================================================================ */
.balign 4096
.global bare_loongarch64_exc_entry
bare_loongarch64_exc_entry:
    csrwr   $t0, 0x30           /* save $t0 into CSR.SAVE0 */
    csrrd   $t0, 0x1            /* CSR.PRMD */
    andi    $t0, $t0, 3         /* PPLV: 0 = PLV0 kernel, 3 = PLV3 user */
    bnez    $t0, .Ltrap_from_user

    /* Trap from PLV0 kernel: stay on current kernel stack. */
    addi.d  $sp, $sp, -560
    st.d    $t1, $sp, 96        /* save $t1 */
    addi.d  $t1, $sp, 560
    st.d    $t1, $sp, 16        /* pre-trap kernel $sp */
    st.d    $tp, $sp, 8         /* kernel $tp */
    csrrd   $t1, 0x30
    st.d    $t1, $sp, 88        /* original $t0 */
    b       .Lsave_rest

.Ltrap_from_user:
    /* Trap from PLV3 usermode: switch to kernel stack & TLS via CSR.SAVE1 (&CpuLocal). */
    csrrd   $t0, 0x31           /* CpuLocal* */
    st.d    $sp, $t0, 120       /* CpuLocal::syscall_user_sp_scratch = user_sp */
    ld.d    $sp, $t0, 104       /* sp = CpuLocal::kernel_sp_top */
    addi.d  $sp, $sp, -560
    st.d    $t1, $sp, 96        /* save user $t1 */
    ld.d    $t1, $t0, 120
    st.d    $t1, $sp, 16        /* user $sp */
    st.d    $tp, $sp, 8         /* user $tp */
    ld.d    $tp, $t0, 112       /* kernel $tp = CpuLocal::kernel_tls_tcb */
    csrrd   $t1, 0x30
    st.d    $t1, $sp, 88        /* user $t0 */

.Lsave_rest:
    st.d    $ra, $sp,   0
    st.d    $a0, $sp,  24
    st.d    $a1, $sp,  32
    st.d    $a2, $sp,  40
    st.d    $a3, $sp,  48
    st.d    $a4, $sp,  56
    st.d    $a5, $sp,  64
    st.d    $a6, $sp,  72
    st.d    $a7, $sp,  80
    st.d    $t2, $sp, 104
    st.d    $t3, $sp, 112
    st.d    $t4, $sp, 120
    st.d    $t5, $sp, 128
    st.d    $t6, $sp, 136
    st.d    $t7, $sp, 144
    st.d    $t8, $sp, 152
    st.d    $r21, $sp, 160
    st.d    $fp, $sp, 168
    st.d    $s0, $sp, 176
    st.d    $s1, $sp, 184
    st.d    $s2, $sp, 192
    st.d    $s3, $sp, 200
    st.d    $s4, $sp, 208
    st.d    $s5, $sp, 216
    st.d    $s6, $sp, 224
    st.d    $s7, $sp, 232
    st.d    $s8, $sp, 240

    csrrd   $t0, 0x1            /* PRMD */
    csrrd   $t1, 0x6            /* ERA */
    csrrd   $t2, 0x5            /* ESTAT */
    csrrd   $t3, 0x7            /* BADV */
    st.d    $t0, $sp, 248
    st.d    $t1, $sp, 256
    st.d    $t2, $sp, 264
    st.d    $t3, $sp, 272

    movfcsr2gr $t0, $fcsr0
    st.d    $t0, $sp, 280

    li.d    $t0, 0
    movcf2gr $t1, $fcc0
    or      $t0, $t0, $t1
    movcf2gr $t1, $fcc1
    slli.d  $t1, $t1, 1
    or      $t0, $t0, $t1
    movcf2gr $t1, $fcc2
    slli.d  $t1, $t1, 2
    or      $t0, $t0, $t1
    movcf2gr $t1, $fcc3
    slli.d  $t1, $t1, 3
    or      $t0, $t0, $t1
    movcf2gr $t1, $fcc4
    slli.d  $t1, $t1, 4
    or      $t0, $t0, $t1
    movcf2gr $t1, $fcc5
    slli.d  $t1, $t1, 5
    or      $t0, $t0, $t1
    movcf2gr $t1, $fcc6
    slli.d  $t1, $t1, 6
    or      $t0, $t0, $t1
    movcf2gr $t1, $fcc7
    slli.d  $t1, $t1, 7
    or      $t0, $t0, $t1
    st.d    $t0, $sp, 288

    fst.d   $f0,  $sp, 296
    fst.d   $f1,  $sp, 304
    fst.d   $f2,  $sp, 312
    fst.d   $f3,  $sp, 320
    fst.d   $f4,  $sp, 328
    fst.d   $f5,  $sp, 336
    fst.d   $f6,  $sp, 344
    fst.d   $f7,  $sp, 352
    fst.d   $f8,  $sp, 360
    fst.d   $f9,  $sp, 368
    fst.d   $f10, $sp, 376
    fst.d   $f11, $sp, 384
    fst.d   $f12, $sp, 392
    fst.d   $f13, $sp, 400
    fst.d   $f14, $sp, 408
    fst.d   $f15, $sp, 416
    fst.d   $f16, $sp, 424
    fst.d   $f17, $sp, 432
    fst.d   $f18, $sp, 440
    fst.d   $f19, $sp, 448
    fst.d   $f20, $sp, 456
    fst.d   $f21, $sp, 464
    fst.d   $f22, $sp, 472
    fst.d   $f23, $sp, 480
    fst.d   $f24, $sp, 488
    fst.d   $f25, $sp, 496
    fst.d   $f26, $sp, 504
    fst.d   $f27, $sp, 512
    fst.d   $f28, $sp, 520
    fst.d   $f29, $sp, 528
    fst.d   $f30, $sp, 536
    fst.d   $f31, $sp, 544

    move    $a0, $sp
    bl      bare_loongarch64_handle_trap

    fld.d   $f0,  $sp, 296
    fld.d   $f1,  $sp, 304
    fld.d   $f2,  $sp, 312
    fld.d   $f3,  $sp, 320
    fld.d   $f4,  $sp, 328
    fld.d   $f5,  $sp, 336
    fld.d   $f6,  $sp, 344
    fld.d   $f7,  $sp, 352
    fld.d   $f8,  $sp, 360
    fld.d   $f9,  $sp, 368
    fld.d   $f10, $sp, 376
    fld.d   $f11, $sp, 384
    fld.d   $f12, $sp, 392
    fld.d   $f13, $sp, 400
    fld.d   $f14, $sp, 408
    fld.d   $f15, $sp, 416
    fld.d   $f16, $sp, 424
    fld.d   $f17, $sp, 432
    fld.d   $f18, $sp, 440
    fld.d   $f19, $sp, 448
    fld.d   $f20, $sp, 456
    fld.d   $f21, $sp, 464
    fld.d   $f22, $sp, 472
    fld.d   $f23, $sp, 480
    fld.d   $f24, $sp, 488
    fld.d   $f25, $sp, 496
    fld.d   $f26, $sp, 504
    fld.d   $f27, $sp, 512
    fld.d   $f28, $sp, 520
    fld.d   $f29, $sp, 528
    fld.d   $f30, $sp, 536
    fld.d   $f31, $sp, 544

    ld.d    $t0, $sp, 288
    movgr2cf $fcc0, $t0
    srli.d  $t0, $t0, 1
    movgr2cf $fcc1, $t0
    srli.d  $t0, $t0, 1
    movgr2cf $fcc2, $t0
    srli.d  $t0, $t0, 1
    movgr2cf $fcc3, $t0
    srli.d  $t0, $t0, 1
    movgr2cf $fcc4, $t0
    srli.d  $t0, $t0, 1
    movgr2cf $fcc5, $t0
    srli.d  $t0, $t0, 1
    movgr2cf $fcc6, $t0
    srli.d  $t0, $t0, 1
    movgr2cf $fcc7, $t0

    ld.d    $t0, $sp, 280
    movgr2fcsr $fcsr0, $t0

    ld.d    $t0, $sp, 248
    ld.d    $t1, $sp, 256
    csrwr   $t0, 0x1            /* PRMD */
    csrwr   $t1, 0x6            /* ERA */

    ld.d    $ra, $sp,   0
    ld.d    $tp, $sp,   8
    ld.d    $a0, $sp,  24
    ld.d    $a1, $sp,  32
    ld.d    $a2, $sp,  40
    ld.d    $a3, $sp,  48
    ld.d    $a4, $sp,  56
    ld.d    $a5, $sp,  64
    ld.d    $a6, $sp,  72
    ld.d    $a7, $sp,  80
    ld.d    $t2, $sp, 104
    ld.d    $t3, $sp, 112
    ld.d    $t4, $sp, 120
    ld.d    $t5, $sp, 128
    ld.d    $t6, $sp, 136
    ld.d    $t7, $sp, 144
    ld.d    $t8, $sp, 152
    ld.d    $r21, $sp, 160
    ld.d    $fp, $sp, 168
    ld.d    $s0, $sp, 176
    ld.d    $s1, $sp, 184
    ld.d    $s2, $sp, 192
    ld.d    $s3, $sp, 200
    ld.d    $s4, $sp, 208
    ld.d    $s5, $sp, 216
    ld.d    $s6, $sp, 224
    ld.d    $s7, $sp, 232
    ld.d    $s8, $sp, 240

    ld.d    $t0, $sp, 248
    andi    $t0, $t0, 3
    bnez    $t0, .Lret_to_user

    ld.d    $t0, $sp,  88
    ld.d    $t1, $sp,  96
    addi.d  $sp, $sp, 560
    ertn

.Lret_to_user:
    ld.d    $t0, $sp,  88
    ld.d    $t1, $sp,  96
    ld.d    $sp, $sp,  16       /* user $sp */
    ertn

/* ============================================================================
 * Secondary CPU entry woken via IOCSR_MBUF_SEND + IOCSR_IPI_SEND (DA=1, PG=0)
 *   LoongArch64ApBootSlot (64 bytes, indexed by CSR.CPUID & 0x3FF):
 *     0  = pgdl_phys
 *     8  = pgdh_phys
 *     16 = stack_top_va
 *     24 = slot_hhdm_va
 *     32 = cpu_local_va
 * ============================================================================ */
.section .text, "ax", @progbits
.balign 4
.global bare_loongarch64_secondary_entry
bare_loongarch64_secondary_entry:
    /* Clear incoming boot IPI */
    li.w    $t0, 0x1000
    iocsrrd.w $t1, $t0
    li.w    $t0, 0x100c
    iocsrwr.w $t1, $t0

    /* Mask IRQs, enable FPU, clear TP/SAVE0. */
    li.w    $t0, 0x4
    csrxchg $zero, $t0, 0x0
    csrwr   $zero, 0x4
    li.w    $t0, 0x1
    csrwr   $t0, 0x2
    csrwr   $zero, 0x30
    move    $tp, $zero

    csrrd   $t0, 0x20           /* CSR.CPUID */
    andi    $t0, $t0, 0x3ff
    slli.d  $t0, $t0, 6         /* * 64 */
    la.pcrel $t1, g_la64_ap_slots
    add.d   $t1, $t1, $t0

    ld.d    $t2, $t1, 0         /* pgdl_phys */
    ld.d    $t3, $t1, 8         /* pgdh_phys */
    ld.d    $sp, $t1, 16        /* stack_top_va */
    ld.d    $a0, $t1, 24        /* slot_hhdm_va */
    ld.d    $t4, $t1, 32        /* cpu_local_va */
    csrwr   $t4, 0x31           /* CSR.SAVE1 = CpuLocal* */

    /* Configure 4-level 4 KiB page walker (identical to BSP). */
    li.w    $t5, 12
    csrwr   $t5, 0x1e           /* CSR.STLBPS */
    li.w    $t5, 12
    csrwr   $t5, 0x8e           /* CSR.TLBREHI */
    li.d    $t5, ((9 << 25) | (30 << 20) | (9 << 15) | (21 << 10) | (9 << 5) | 12)
    csrwr   $t5, 0x1c           /* CSR.PWCL */
    li.d    $t5, ((9 << 6) | 39)
    csrwr   $t5, 0x1d           /* CSR.PWCH */
    csrwr   $t2, 0x19           /* CSR.PGDL */
    csrwr   $t3, 0x1a           /* CSR.PGDH */

    la.pcrel $t5, bare_loongarch64_tlb_refill
    csrwr   $t5, 0x88           /* CSR.TLBRENTRY */
    la.pcrel $t5, bare_loongarch64_exc_entry
    csrwr   $t5, 0xc            /* CSR.EENTRY */

    invtlb  0, $zero, $zero
    li.w    $t5, 0xb0           /* PLV=0, IE=0, DA=0, PG=1, DATF=CC, DATM=CC */
    csrwr   $t5, 0x0
    ibar    0

    bl      bare_loongarch64_ap_main
.Lap_hang:
    idle    0
    b       .Lap_hang

/* ============================================================================
 * Context switch: ($a0 = prev ArchThreadContext*, $a1 = next const ArchThreadContext*)
 *   Offsets: 0=ra, 8=sp, 16=fp, 24..88=s0..s8, 96..152=fs0..fs7 ($f24..$f31), 160=fcsr
 * ============================================================================ */
.balign 4
.global bare_loongarch64_context_switch
bare_loongarch64_context_switch:
    st.d    $ra, $a0,   0
    st.d    $sp, $a0,   8
    st.d    $fp, $a0,  16
    st.d    $s0, $a0,  24
    st.d    $s1, $a0,  32
    st.d    $s2, $a0,  40
    st.d    $s3, $a0,  48
    st.d    $s4, $a0,  56
    st.d    $s5, $a0,  64
    st.d    $s6, $a0,  72
    st.d    $s7, $a0,  80
    st.d    $s8, $a0,  88
    fst.d   $f24, $a0,  96
    fst.d   $f25, $a0, 104
    fst.d   $f26, $a0, 112
    fst.d   $f27, $a0, 120
    fst.d   $f28, $a0, 128
    fst.d   $f29, $a0, 136
    fst.d   $f30, $a0, 144
    fst.d   $f31, $a0, 152
    movfcsr2gr $t0, $fcsr0
    st.d    $t0, $a0, 160

    ld.d    $t0, $a1, 160
    movgr2fcsr $fcsr0, $t0
    fld.d   $f24, $a1,  96
    fld.d   $f25, $a1, 104
    fld.d   $f26, $a1, 112
    fld.d   $f27, $a1, 120
    fld.d   $f28, $a1, 128
    fld.d   $f29, $a1, 136
    fld.d   $f30, $a1, 144
    fld.d   $f31, $a1, 152
    ld.d    $ra, $a1,   0
    ld.d    $sp, $a1,   8
    ld.d    $fp, $a1,  16
    ld.d    $s0, $a1,  24
    ld.d    $s1, $a1,  32
    ld.d    $s2, $a1,  40
    ld.d    $s3, $a1,  48
    ld.d    $s4, $a1,  56
    ld.d    $s5, $a1,  64
    ld.d    $s6, $a1,  72
    ld.d    $s7, $a1,  80
    ld.d    $s8, $a1,  88
    jr      $ra

.balign 4
.global bare_loongarch64_thread_start
bare_loongarch64_thread_start:
    move    $a0, $s0
    move    $s0, $zero
    move    $ra, $zero
    b       bare_thread_bootstrap

/* ============================================================================
 * Enter PLV3 usermode: ($a0 = entry_va, $a1 = user_sp, $a2 = argc, $a3 = argv_va)
 * ============================================================================ */
.balign 4
.global arch_enter_usermode
arch_enter_usermode:
    li.w    $t0, 0x4
    csrxchg $zero, $t0, 0x0     /* disable PLV0 IRQ during transition */
    csrwr   $a0, 0x6            /* CSR.ERA = entry_va */
    li.w    $t0, 0x7            /* PRMD: PPLV=3 (PLV3), PIE=1 */
    csrwr   $t0, 0x1            /* CSR.PRMD */

    move    $sp, $a1
    move    $a0, $a2            /* argc */
    move    $a1, $a3            /* argv */
    move    $a2, $zero
    move    $a3, $zero
    move    $a4, $zero
    move    $a5, $zero
    move    $a6, $zero
    move    $a7, $zero
    move    $tp, $zero
    move    $ra, $zero
    move    $fp, $zero
    move    $r21, $zero
    move    $s0, $zero
    move    $s1, $zero
    move    $s2, $zero
    move    $s3, $zero
    move    $s4, $zero
    move    $s5, $zero
    move    $s6, $zero
    move    $s7, $zero
    move    $s8, $zero
    move    $t0, $zero
    move    $t1, $zero
    move    $t2, $zero
    move    $t3, $zero
    move    $t4, $zero
    move    $t5, $zero
    move    $t6, $zero
    move    $t7, $zero
    move    $t8, $zero
    ertn

/* ============================================================================
 * Safe user-memory copy with fault-recovery fixup
 *   i32 bare_loongarch64_user_copy(void* dst, const void* src, usize len)
 * ============================================================================ */
.balign 4
.global bare_loongarch64_user_copy
bare_loongarch64_user_copy:
    beqz    $a2, .Luc_ok_fast
    addi.d  $sp, $sp, -32
    st.d    $ra, $sp, 0
    st.d    $s0, $sp, 8
    st.d    $s1, $sp, 16
    st.d    $s2, $sp, 24
    move    $s0, $a0
    move    $s1, $a1
    move    $s2, $a2

    la.pcrel $a0, .Luc_fault
    bl      bare_sched_arm_user_copy_fixup

    move    $t1, $s0
    move    $t2, $s1
    move    $t3, $s2
.Luc_loop:
    ld.bu   $t4, $t2, 0
    st.b    $t4, $t1, 0
    addi.d  $t1, $t1, 1
    addi.d  $t2, $t2, 1
    addi.d  $t3, $t3, -1
    bnez    $t3, .Luc_loop

    bl      bare_sched_clear_user_copy_fixup
    li.w    $a0, 0
    b       .Luc_out

.Luc_fault:
    bl      bare_sched_clear_user_copy_fixup
    li.w    $a0, -1

.Luc_out:
    ld.d    $ra, $sp, 0
    ld.d    $s0, $sp, 8
    ld.d    $s1, $sp, 16
    ld.d    $s2, $sp, 24
    addi.d  $sp, $sp, 32
    jr      $ra

.Luc_ok_fast:
    li.w    $a0, 0
    jr      $ra
