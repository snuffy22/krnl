; Test of vrtl's software JIT with self-modifying code
; Copyright (C) 2026 René Rebe <rene@exactco.de>
; SPDX-License-Identifier: GPL-2.0-only
; nasm -f bin -o SMCTEST.COM smctest.asm

cpu 386
org 0x100

        mov si, 400
outer:
        ; Patch the shift count and alternate between two memory operands.
        mov bx, si
        and bx, 7
        inc bx
        mov [after_shift - 1], bl
        mov cx, bx
        mov dx, 0x8000
        shr dx, cl
        and bx, 1
        shl bx, 1
        add bx, values
        mov [after_shift - 3], bx

        ; Get the loop hot enough to translate the patched instruction.
        mov di, 120
inner:
        mov word [bx], 0x8000
        shr word [values], 2
after_shift:
        cmp [bx], dx
        jne fail
        dec di
        jnz inner
        dec si
        jnz outer
        mov ax, 0x4C00
        int 0x21
fail:
        mov ax, 0x4C01
        int 0x21

values  dw 0, 0
