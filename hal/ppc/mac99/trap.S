/* PowerPC 32-bit exception vectors and user-mode trap entry/exit */
/* Copyright (C) 2026 René Rebe <rene@exactco.de> */
/* SPDX-License-Identifier: GPL-2.0-only */

.section .text, "ax"

.global hal_vec_dsi
.global hal_vec_isi
.global hal_vec_prog
.global hal_vec_dec
.global hal_vec_sc
.global hal_enter_user_mode_asm

/*
 * TrapFrame layout (40 * 4 = 160 bytes, 16-byte aligned):
 *   0..124:  r0..r31
 *   128:     lr
 *   132:     ctr
 *   136:     cr
 *   140:     xer
 *   144:     srr0
 *   148:     srr1
 *   152:     vector
 *
 * Vector trampoline at 0x00000X00 saves r0 -> SPRG0, ctr -> SPRG1, then jumps here
 * with MMU disabled (real mode).
 */
hal_vec_dsi:
    mtsprg 3, %r3
    li %r3, 0x300
    b hal_trap_common

hal_vec_isi:
    mtsprg 3, %r3
    li %r3, 0x400
    b hal_trap_common

hal_vec_prog:
    mtsprg 3, %r3
    li %r3, 0x700
    b hal_trap_common

hal_vec_dec:
    mtsprg 3, %r3
    li %r3, 0x900
    b hal_trap_common

hal_vec_sc:
    mtsprg 3, %r3
    li %r3, 0xC00
    b hal_trap_common

hal_trap_common:
    /* Preserve original CR in ctr (original ctr is already in SPRG1), then test
     * SRR1.PR (0x4000): switch to kernel trap stack (SPRG2) only for user traps. */
    mfcr %r0
    mtctr %r0
    mfsrr1 %r0
    andi. %r0, %r0, 0x4000
    mr %r0, %r1
    beq .Lfrom_super
    mfsprg %r1, 2
.Lfrom_super:
    subi %r1, %r1, 160

    /* Store r1 (old sp), CR (from ctr), r0 (from SPRG0), r2, r3 (from SPRG3) */
    stw %r0, 4(%r1)
    mfctr %r0
    stw %r0, 136(%r1)
    mfsprg %r0, 0
    stw %r0, 0(%r1)
    stw %r2, 8(%r1)
    mfsprg %r0, 3
    stw %r0, 12(%r1)
    stw %r3, 152(%r1)  /* vector */

    /* Store r4..r31 */
    stw %r4,  16(%r1)
    stw %r5,  20(%r1)
    stw %r6,  24(%r1)
    stw %r7,  28(%r1)
    stw %r8,  32(%r1)
    stw %r9,  36(%r1)
    stw %r10, 40(%r1)
    stw %r11, 44(%r1)
    stw %r12, 48(%r1)
    stw %r13, 52(%r1)
    stw %r14, 56(%r1)
    stw %r15, 60(%r1)
    stw %r16, 64(%r1)
    stw %r17, 68(%r1)
    stw %r18, 72(%r1)
    stw %r19, 76(%r1)
    stw %r20, 80(%r1)
    stw %r21, 84(%r1)
    stw %r22, 88(%r1)
    stw %r23, 92(%r1)
    stw %r24, 96(%r1)
    stw %r25, 100(%r1)
    stw %r26, 104(%r1)
    stw %r27, 108(%r1)
    stw %r28, 112(%r1)
    stw %r29, 116(%r1)
    stw %r30, 120(%r1)
    stw %r31, 124(%r1)

    /* Save special registers (CR already saved above) */
    mflr %r0
    stw %r0, 128(%r1)
    mfsprg %r0, 1      /* original ctr */
    stw %r0, 132(%r1)
    mfxer %r0
    stw %r0, 140(%r1)
    mfsrr0 %r0
    stw %r0, 144(%r1)
    mfsrr1 %r0
    stw %r0, 148(%r1)

    /* Re-enable IR | DR (supervisor MMU) before calling C++ hal_trap_handler(frame) */
    mr %r3, %r1
    mfmsr %r4
    ori %r4, %r4, 0x0030         /* IR (0x20) | DR (0x10) */
    mtsrr1 %r4
    lis %r5, .Lcall_c@ha
    addi %r5, %r5, .Lcall_c@l
    mtsrr0 %r5
    rfi

.Lcall_c:
    /* Allocate 16-byte SysV PPC call frame linkage area below TrapFrame */
    mr %r31, %r3
    subi %r1, %r31, 16
    li %r0, 0
    stw %r0, 0(%r1)
    bl hal_trap_handler
    mr %r1, %r31

    /* Restore special registers + srr0/srr1 */
    lwz %r0, 128(%r1)
    mtlr %r0
    lwz %r0, 132(%r1)
    mtctr %r0
    lwz %r0, 136(%r1)
    mtcr %r0
    lwz %r0, 140(%r1)
    mtxer %r0
    lwz %r0, 144(%r1)
    mtsrr0 %r0
    lwz %r0, 148(%r1)
    mtsrr1 %r0

    /* Restore r2..r31, then r0 and r1 last */
    lwz %r2,   8(%r1)
    lwz %r3,  12(%r1)
    lwz %r4,  16(%r1)
    lwz %r5,  20(%r1)
    lwz %r6,  24(%r1)
    lwz %r7,  28(%r1)
    lwz %r8,  32(%r1)
    lwz %r9,  36(%r1)
    lwz %r10, 40(%r1)
    lwz %r11, 44(%r1)
    lwz %r12, 48(%r1)
    lwz %r13, 52(%r1)
    lwz %r14, 56(%r1)
    lwz %r15, 60(%r1)
    lwz %r16, 64(%r1)
    lwz %r17, 68(%r1)
    lwz %r18, 72(%r1)
    lwz %r19, 76(%r1)
    lwz %r20, 80(%r1)
    lwz %r21, 84(%r1)
    lwz %r22, 88(%r1)
    lwz %r23, 92(%r1)
    lwz %r24, 96(%r1)
    lwz %r25, 100(%r1)
    lwz %r26, 104(%r1)
    lwz %r27, 108(%r1)
    lwz %r28, 112(%r1)
    lwz %r29, 116(%r1)
    lwz %r30, 120(%r1)
    lwz %r31, 124(%r1)
    lwz %r0,   0(%r1)
    lwz %r1,   4(%r1)
    rfi

/*
 * void hal_enter_user_mode_asm(uint32_t entry, uint32_t user_sp, uint32_t arg0)
 *   r3 = entry
 *   r4 = user_sp
 *   r5 = arg0
 */
hal_enter_user_mode_asm:
    mtsrr0 %r3
    /* MSR: EE (0x8000) | PR (0x4000) | FP (0x2000) | ME (0x1000) | IR (0x0020) | DR (0x0010) = 0xF030 */
    li %r6, 0
    ori %r6, %r6, 0xF030
    mtsrr1 %r6
    mr %r1, %r4
    mr %r3, %r5
    rfi
