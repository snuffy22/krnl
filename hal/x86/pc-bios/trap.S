/* x86 32-bit IDT stubs and ring-3 trap entry/exit */
/* Copyright (C) 2026 René Rebe <rene@exactco.de> */
/* SPDX-License-Identifier: GPL-2.0-only */

.section .text, "ax"
.code32

.global hal_gdt_flush
.global hal_enter_user_mode_asm
.global hal_resume_user_frame_asm
.global hal_irq0_entry
.global hal_irq1_entry
.global hal_irq2_entry
.global hal_irq3_entry
.global hal_irq4_entry
.global hal_irq5_entry
.global hal_irq6_entry
.global hal_irq7_entry
.global hal_irq8_entry
.global hal_irq9_entry
.global hal_irq10_entry
.global hal_irq11_entry
.global hal_irq12_entry
.global hal_irq13_entry
.global hal_irq14_entry
.global hal_irq15_entry
.global hal_irq16_entry
.global hal_irq17_entry
.global hal_irq18_entry
.global hal_irq19_entry
.global hal_irq20_entry
.global hal_irq21_entry
.global hal_irq22_entry
.global hal_irq23_entry
.global hal_syscall_entry
.global hal_ipi_entry
.global hal_lapic_timer_entry
.global hal_spurious_entry
.global hal_exc_gp_entry
.global hal_exc_pf_entry
.global hal_exc_err_entry
.global hal_exc_default_entry
.global hal_ap_trampoline_start
.global hal_ap_trampoline_end

/* void hal_gdt_flush(uint32_t gdt_ptr_addr) */
hal_gdt_flush:
    mov 4(%esp), %eax
    lgdt (%eax)
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs
    mov %ax, %gs
    mov %ax, %ss
    ljmp $0x08, $.Lgdt_done
.Lgdt_done:
    ret

/* void hal_enter_user_mode_asm(uint32_t entry, uint32_t user_sp) */
hal_enter_user_mode_asm:
    mov 4(%esp), %eax     /* entry */
    mov 8(%esp), %ecx     /* user_sp */

    mov $0x23, %dx        /* Ring 3 data selector (0x20 | 3) */
    mov %dx, %ds
    mov %dx, %es
    mov %dx, %fs
    mov %dx, %gs

    pushl $0x23           /* SS */
    pushl %ecx            /* ESP */
    pushl $0x00000202     /* EFLAGS: IF=1, IOPL=0, reserved bit 1=1 */
    pushl $0x1B           /* CS: Ring 3 code selector (0x18 | 3) */
    pushl %eax            /* EIP */
    xor %eax, %eax
    xor %ebx, %ebx
    xor %ecx, %ecx
    xor %edx, %edx
    xor %esi, %esi
    xor %edi, %edi
    xor %ebp, %ebp
    iret

/*
 * Resume any saved 32-bit TrapFrame onto kstack_top - 76 and iret to Ring 3.
 * cdecl: 4(%esp) = const TrapFrame* tf, 8(%esp) = uint32_t kstack_top.
 */
hal_resume_user_frame_asm:
    cli
    mov 4(%esp), %esi     /* src TrapFrame* */
    mov 8(%esp), %edx     /* kstack_top */
    sub $76, %edx         /* sizeof(TrapFrame) == 19 * 4 == 76 */
    mov %edx, %esp
    mov %esp, %edi
    mov $19, %ecx
    cld
    rep movsl
    pop %gs
    pop %fs
    pop %es
    pop %ds
    popa
    add $8, %esp          /* pop vector + error_code */
    iret

/*
 * Common trap frame (pushed onto Ring-0 stack):
 *   gs, fs, es, ds
 *   edi, esi, ebp, esp_dummy, ebx, edx, ecx, eax  (pusha)
 *   vector, error_code
 *   eip, cs, eflags, [user_esp, user_ss]          (pushed by CPU)
 */
.macro IRQ_STUB num vec
hal_irq\num\()_entry:
    pushl $0
    pushl $\vec
    jmp hal_trap_common
.endm

IRQ_STUB 0, 0x20
IRQ_STUB 1, 0x21
IRQ_STUB 2, 0x22
IRQ_STUB 3, 0x23
IRQ_STUB 4, 0x24
IRQ_STUB 5, 0x25
IRQ_STUB 6, 0x26
IRQ_STUB 7, 0x27
IRQ_STUB 8, 0x28
IRQ_STUB 9, 0x29
IRQ_STUB 10, 0x2A
IRQ_STUB 11, 0x2B
IRQ_STUB 12, 0x2C
IRQ_STUB 13, 0x2D
IRQ_STUB 14, 0x2E
IRQ_STUB 15, 0x2F
IRQ_STUB 16, 0x30
IRQ_STUB 17, 0x31
IRQ_STUB 18, 0x32
IRQ_STUB 19, 0x33
IRQ_STUB 20, 0x34
IRQ_STUB 21, 0x35
IRQ_STUB 22, 0x36
IRQ_STUB 23, 0x37

hal_syscall_entry:
    pushl $0              /* dummy error code */
    pushl $0x80           /* vector 0x80 = syscall */
    jmp hal_trap_common

hal_ipi_entry:
    pushl $0
    pushl $0xF0           /* vector 0xF0 = cross-core IPI */
    jmp hal_trap_common

hal_lapic_timer_entry:
    pushl $0
    pushl $0xF1           /* vector 0xF1 = per-CPU LAPIC timer */
    jmp hal_trap_common

hal_spurious_entry:
    iret

hal_exc_gp_entry:
    /* CPU already pushed error code */
    pushl $13             /* #GP */
    jmp hal_trap_common

hal_exc_pf_entry:
    /* CPU already pushed error code */
    pushl $14             /* #PF */
    jmp hal_trap_common

hal_exc_err_entry:
    /* CPU already pushed error code (vectors 8, 10, 11, 12, 17, 21) */
    pushl $0xFE
    jmp hal_trap_common

hal_exc_default_entry:
    pushl $0              /* dummy error code */
    pushl $0xFF           /* generic exception */
    jmp hal_trap_common

hal_trap_common:
    cld
    pusha
    push %ds
    push %es
    push %fs
    push %gs

    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs
    mov %ax, %gs

    push %esp
    call hal_trap_handler
    add $4, %esp

    pop %gs
    pop %fs
    pop %es
    pop %ds
    popa
    add $8, %esp          /* pop vector + error_code */
    iret

/*
 * 16-bit -> 32-bit AP startup trampoline, copied to physical 0x8000 by cpu_start().
 * Boot parameters placed by BSP at 0x8F00..0x8F13:
 *   0x8F00: kernel CR3 (g_kern_pd)
 *   0x8F04: CR4 bits (PSE | optional PGE/SMEP/SMAP)
 *   0x8F08: AP boot ESP
 *   0x8F0C: hal_secondary_main
 *   0x8F10: entry (secondary_kernel_main)
 */
.align 16
hal_ap_trampoline_start:
.code16
    cli
    cld
    xor %ax, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    lgdt (0x8000 + (.Lap_gdtr - hal_ap_trampoline_start))
    mov %cr0, %eax
    or $1, %eax
    mov %eax, %cr0
    ljmpl $0x08, $(0x8000 + (.Lap_pm32 - hal_ap_trampoline_start))

.code32
.Lap_pm32:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs
    mov %ax, %gs
    mov %ax, %ss

    mov 0x8F00, %eax      /* kernel CR3 */
    mov %eax, %cr3
    mov %cr4, %eax
    or 0x8F04, %eax       /* PSE | optional PGE/SMEP/SMAP */
    mov %eax, %cr4
    mov %cr0, %eax
    and $0xFFFFFFF3, %eax
    or $0x80010022, %eax  /* PG | WP | NE | MP */
    mov %eax, %cr0
    fninit

    mov 0x8F08, %esp      /* AP boot stack */
    pushl 0x8F10          /* arg0: entry */
    mov 0x8F0C, %eax      /* hal_secondary_main */
    call *%eax
.Lap_halt:
    cli
    hlt
    jmp .Lap_halt

.align 8
.Lap_gdt:
    .quad 0x0000000000000000
    .quad 0x00CF9A000000FFFF /* 0x08: 32-bit flat code */
    .quad 0x00CF92000000FFFF /* 0x10: 32-bit flat data */
.Lap_gdt_end:
.Lap_gdtr:
    .word (.Lap_gdt_end - .Lap_gdt - 1)
    .long (0x8000 + (.Lap_gdt - hal_ap_trampoline_start))
hal_ap_trampoline_end:
