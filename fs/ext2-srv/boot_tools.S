/* Writable ext2 image for the diskless x86 tools build. */
/* SPDX-License-Identifier: GPL-2.0-only */

.section .data, "aw"
.balign 4096
.global g_boot_tools_start, g_boot_tools_end
g_boot_tools_start:
    .incbin "boot-tools.ext2"
g_boot_tools_end:

.section .note.GNU-stack, "", @progbits
