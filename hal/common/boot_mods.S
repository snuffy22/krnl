/* Embedded boot module ELF and asset binary table */
/* Copyright (C) 2026 René Rebe <rene@exactco.de> */
/* SPDX-License-Identifier: GPL-2.0-only */

#if defined(_WIN32)
.section .rdata, "dr"
#else
.section .rodata, "a"
#endif

.balign 16
.global g_mod_cons_srv_start
.global g_mod_cons_srv_end
g_mod_cons_srv_start:
    .incbin "cons-srv.elf"
g_mod_cons_srv_end:

.balign 16
.global g_mod_blk_srv_start
.global g_mod_blk_srv_end
g_mod_blk_srv_start:
    .incbin "blk-srv.elf"
g_mod_blk_srv_end:

.balign 16
.global g_mod_net_srv_start
.global g_mod_net_srv_end
g_mod_net_srv_start:
    .incbin "net-srv.elf"
g_mod_net_srv_end:

#if defined(__x86_64__)
#include "intel_7260_bt_files.h"
#define BT_FW_PATH(path) #path
#define BT_FW_FILE(name) BT_FW_PATH(lib/firmware/intel-7260-bt/name)
#define EMBED_BT_FILE(id, name) \
    .balign 16 ; .global g_mod_##id##_start ; .global g_mod_##id##_end ; \
    g_mod_##id##_start: ; .incbin BT_FW_FILE(name) ; g_mod_##id##_end: ;
KRNL_INTEL_7260_BT_FILES(EMBED_BT_FILE)
#undef EMBED_BT_FILE
#undef BT_FW_FILE
#undef BT_FW_PATH

.balign 16
.global g_mod_iwlwifi_7260_start
.global g_mod_iwlwifi_7260_end
g_mod_iwlwifi_7260_start:
    .incbin "lib/firmware/iwlwifi-7260-17.ucode"
g_mod_iwlwifi_7260_end:

.global g_mod_iwlwifi_licence_start
.global g_mod_iwlwifi_licence_end
g_mod_iwlwifi_licence_start:
    .incbin "lib/firmware/LICENCE.iwlwifi_firmware"
g_mod_iwlwifi_licence_end:
#endif

#ifdef KRNL_BOOT_TOOLS
#define TOOL_FILE(file) #file
#ifdef __hppa__
#define EMBED_TOOL(symbol, name) .balign 16 ! .global g_mod_##symbol##_start ! .global g_mod_##symbol##_end ! \
    g_mod_##symbol##_start: ! .incbin TOOL_FILE(ext2_##name.elf) ! g_mod_##symbol##_end: !
#else
#define EMBED_TOOL(symbol, name) .balign 16 ; .global g_mod_##symbol##_start ; .global g_mod_##symbol##_end ; \
    g_mod_##symbol##_start: ; .incbin TOOL_FILE(ext2_##name.elf) ; g_mod_##symbol##_end: ;
#endif
KRNL_BOOT_TOOLS(EMBED_TOOL)
EMBED_TOOL(sysinfo, sysinfo)
#undef EMBED_TOOL
#undef TOOL_FILE
#endif

.balign 16
.global g_mod_hello_start
.global g_mod_hello_end
g_mod_hello_start:
    .incbin "hello.elf"
g_mod_hello_end:

.balign 16
.global g_mod_sh_start
.global g_mod_sh_end
g_mod_sh_start:
    .incbin "sh.elf"
g_mod_sh_end:

#if defined(KRNL_POSIX_SHELL)
.balign 16
.global g_mod_ls_start
.global g_mod_ls_end
g_mod_ls_start:
    .incbin "ext2_ls.elf"
g_mod_ls_end:

.balign 16
.global g_mod_cat_start
.global g_mod_cat_end
g_mod_cat_start:
    .incbin "ext2_cat.elf"
g_mod_cat_end:
#endif

.balign 16
.global g_mod_tmpfs_srv_start
.global g_mod_tmpfs_srv_end
g_mod_tmpfs_srv_start:
    .incbin "tmpfs-srv.elf"
g_mod_tmpfs_srv_end:

.balign 16
.global g_mod_usb_srv_start
.global g_mod_usb_srv_end
g_mod_usb_srv_start:
    .incbin "usb-srv.elf"
g_mod_usb_srv_end:

.balign 16
.global g_mod_wc_start
.global g_mod_wc_end
g_mod_wc_start:
#ifdef KRNL_FULL_BOOT_TOOLS
    .incbin "ext2_wc.elf"
#else
    .incbin "wc.elf"
#endif
g_mod_wc_end:

.balign 16
.global g_mod_vmtest_start
.global g_mod_vmtest_end
g_mod_vmtest_start:
    .incbin "vmtest.elf"
g_mod_vmtest_end:

.balign 16
.global g_mod_init_start
.global g_mod_init_end
g_mod_init_start:
    .incbin "init.elf"
g_mod_init_end:

#ifdef KRNL_POSIX_SHELL
.balign 16
.global g_mod_stat_start
.global g_mod_stat_end
g_mod_stat_start:
    .incbin "ext2_stat.elf"
g_mod_stat_end:
#endif

.balign 16
.global g_mod_grep_start
.global g_mod_grep_end
g_mod_grep_start:
#ifdef KRNL_FULL_BOOT_TOOLS
    .incbin "ext2_grep.elf"
#else
    .incbin "grep.elf"
#endif
g_mod_grep_end:

.balign 16
.global g_mod_head_start
.global g_mod_head_end
g_mod_head_start:
#ifdef KRNL_FULL_BOOT_TOOLS
    .incbin "ext2_head.elf"
#else
    .incbin "head.elf"
#endif
g_mod_head_end:

.balign 16
.global g_mod_hexdump_start
.global g_mod_hexdump_end
g_mod_hexdump_start:
#ifdef KRNL_FULL_BOOT_TOOLS
    .incbin "ext2_hexdump.elf"
#else
    .incbin "hexdump.elf"
#endif
g_mod_hexdump_end:

.balign 16
.global g_mod_hello_rivr_start
.global g_mod_hello_rivr_end
g_mod_hello_rivr_start:
    .incbin "hello_rivr.elf"
g_mod_hello_rivr_end:

.balign 16
.global g_mod_httpd_start
.global g_mod_httpd_end
g_mod_httpd_start:
    .incbin "httpd.elf"
g_mod_httpd_end:

.balign 8
.global g_mod_rshd_start
.global g_mod_rshd_end
g_mod_rshd_start:
    .incbin "rshd.elf"
g_mod_rshd_end:

.balign 8
.global g_mod_tail_start
.global g_mod_tail_end
g_mod_tail_start:
#if defined(KRNL_POSIX_SHELL)
    .incbin "ext2_tail.elf"
#else
    .incbin "tail.elf"
#endif
g_mod_tail_end:

.balign 8
.global g_mod_syslogd_start
.global g_mod_syslogd_end
g_mod_syslogd_start:
    .incbin "syslogd.elf"
g_mod_syslogd_end:

.balign 16
.global g_mod_nc_start
.global g_mod_nc_end
g_mod_nc_start:
#ifdef KRNL_FULL_BOOT_TOOLS
    .incbin "ext2_nc.elf"
#else
    .incbin "nc.elf"
#endif
g_mod_nc_end:

.balign 16
.global g_mod_pietest_start
.global g_mod_pietest_end
g_mod_pietest_start:
    .incbin "pietest.elf"
g_mod_pietest_end:

.balign 16
.global g_mod_ldso_start
.global g_mod_ldso_end
g_mod_ldso_start:
    .incbin "ld.so.elf"
g_mod_ldso_end:

.balign 16
.global g_mod_libctest_start
.global g_mod_libctest_end
g_mod_libctest_start:
    .incbin "libctest.elf"
g_mod_libctest_end:

.balign 16
.global g_mod_cxxtest_start
.global g_mod_cxxtest_end
g_mod_cxxtest_start:
    .incbin "cxxtest.elf"
g_mod_cxxtest_end:

.balign 16
.global g_mod_smttest_start
.global g_mod_smttest_end
g_mod_smttest_start:
    .incbin "smttest.elf"
g_mod_smttest_end:

.global g_mod_tasktest_start
.global g_mod_tasktest_end
g_mod_tasktest_start:
    .incbin "tasktest.elf"
g_mod_tasktest_end:

.global g_mod_filetest_start
.global g_mod_filetest_end
g_mod_filetest_start:
    .incbin "filetest.elf"
g_mod_filetest_end:

.balign 16
.global g_mod_threadtest_start
.global g_mod_threadtest_end
g_mod_threadtest_start:
    .incbin "threadtest.elf"
g_mod_threadtest_end:

.balign 16
.global g_mod_debugtest_start
.global g_mod_debugtest_end
g_mod_debugtest_start:
    .incbin "debugtest.elf"
g_mod_debugtest_end:

.balign 16
.global g_mod_polltest_start
.global g_mod_polltest_end
g_mod_polltest_start:
    .incbin "polltest.elf"
g_mod_polltest_end:

.balign 16
.global g_mod_dbg_start
.global g_mod_dbg_end
g_mod_dbg_start:
    .incbin "dbg.elf"
g_mod_dbg_end:

.balign 16
.global g_mod_ext2_srv_start
.global g_mod_ext2_srv_end
g_mod_ext2_srv_start:
    .incbin "ext2-srv.elf"
g_mod_ext2_srv_end:

.balign 16
.global g_mod_fat_srv_start
.global g_mod_fat_srv_end
g_mod_fat_srv_start:
    .incbin "fat-srv.elf"
g_mod_fat_srv_end:

.balign 16
.global g_mod_iso9660_srv_start
.global g_mod_iso9660_srv_end
g_mod_iso9660_srv_start:
    .incbin "iso9660-srv.elf"
g_mod_iso9660_srv_end:

.balign 16
.global g_mod_cdda_srv_start
.global g_mod_cdda_srv_end
g_mod_cdda_srv_start:
    .incbin "cdda-srv.elf"
g_mod_cdda_srv_end:

.balign 16
.global g_mod_p9_srv_start
.global g_mod_p9_srv_end
g_mod_p9_srv_start:
    .incbin "p9-srv.elf"
g_mod_p9_srv_end:

.balign 16
.global g_mod_nfs_srv_start
.global g_mod_nfs_srv_end
g_mod_nfs_srv_start:
    .incbin "nfs-srv.elf"
g_mod_nfs_srv_end:

#if !(defined(__sparc__) && !defined(__arch64__)) && !defined(__m68k__) && !defined(__i860__) && !defined(KRNL_COMPACT_BOOT_MODS)
.balign 16
.global g_mod_btrfs_srv_start
.global g_mod_btrfs_srv_end
g_mod_btrfs_srv_start:
    .incbin "btrfs-srv.elf"
g_mod_btrfs_srv_end:

.balign 16
.global g_mod_squashfs_srv_start
.global g_mod_squashfs_srv_end
g_mod_squashfs_srv_start:
    .incbin "squashfs-srv.elf"
g_mod_squashfs_srv_end:

.balign 16
.global g_mod_udf_srv_start
.global g_mod_udf_srv_end
g_mod_udf_srv_start:
    .incbin "udf-srv.elf"
g_mod_udf_srv_end:

.balign 16
.global g_mod_smb_srv_start
.global g_mod_smb_srv_end
g_mod_smb_srv_start:
    .incbin "smb-srv.elf"
g_mod_smb_srv_end:
#endif

.balign 16
.global g_mod_wm_srv_start
.global g_mod_wm_srv_end
g_mod_wm_srv_start:
    .incbin "wm-srv.elf"
g_mod_wm_srv_end:

.balign 16
.global g_mod_hfs_srv_start
.global g_mod_hfs_srv_end
g_mod_hfs_srv_start:
    .incbin "hfs-srv.elf"
g_mod_hfs_srv_end:

.balign 16
.global g_mod_devmgr_start
.global g_mod_devmgr_end
g_mod_devmgr_start:
    .incbin "devmgr.elf"
g_mod_devmgr_end:

.balign 16
.global g_mod_hid_srv_start
.global g_mod_hid_srv_end
g_mod_hid_srv_start:
    .incbin "hid-srv.elf"
g_mod_hid_srv_end:

.balign 16
.global g_mod_snd_srv_start
.global g_mod_snd_srv_end
g_mod_snd_srv_start:
    .incbin "snd-srv.elf"
g_mod_snd_srv_end:

#ifdef KRNL_SOF_CNL
.balign 16
.global g_mod_sof_cnl_start
.global g_mod_sof_cnl_end
g_mod_sof_cnl_start:
    .incbin "sof-cnl.ri"
g_mod_sof_cnl_end:
#endif

.balign 16
.global g_mod_bt_srv_start
.global g_mod_bt_srv_end
g_mod_bt_srv_start:
    .incbin "bt-srv.elf"
g_mod_bt_srv_end:

.balign 16
.global g_mod_uvc_srv_start
.global g_mod_uvc_srv_end
g_mod_uvc_srv_start:
    .incbin "uvc-srv.elf"
g_mod_uvc_srv_end:

.balign 16
.global g_mod_i2c_srv_start
.global g_mod_i2c_srv_end
g_mod_i2c_srv_start:
    .incbin "i2c-srv.elf"
g_mod_i2c_srv_end:

#if !(defined(__sparc__) && !defined(__arch64__)) && !defined(__m68k__) && !defined(__i860__) && !defined(KRNL_COMPACT_BOOT_MODS)
.balign 16
.global g_mod_gpu_srv_start
.global g_mod_gpu_srv_end
g_mod_gpu_srv_start:
    .incbin "gpu-srv.elf"
g_mod_gpu_srv_end:
#endif

.balign 16
.global g_mod_term_start
.global g_mod_term_end
g_mod_term_start:
    .incbin "term.elf"
g_mod_term_end:

.balign 16
.global g_mod_console_font_start
.global g_mod_console_font_end
g_mod_console_font_start:
    .incbin "console8x16.psf"
g_mod_console_font_end:

.balign 16
.global g_mod_font8x8_start
.global g_mod_font8x8_end
g_mod_font8x8_start:
    .incbin "font8x8.psf"
g_mod_font8x8_end:

.balign 16
.global g_mod_cursor_cur_start
.global g_mod_cursor_cur_end
g_mod_cursor_cur_start:
    .incbin "cursor.cur"
g_mod_cursor_cur_end:

#if !(defined(__sparc__) && !defined(__arch64__)) && !defined(__m68k__) && !defined(__i860__) && !defined(KRNL_COMPACT_BOOT_MODS)
.balign 16
.global g_mod_tri3d_start
.global g_mod_tri3d_end
g_mod_tri3d_start:
    .incbin "tri3d.elf"
g_mod_tri3d_end:

.balign 16
.global g_mod_gldemo_start
.global g_mod_gldemo_end
g_mod_gldemo_start:
    .incbin "gldemo.elf"
g_mod_gldemo_end:

.balign 16
.global g_mod_vkdemo_start
.global g_mod_vkdemo_end
g_mod_vkdemo_start:
    .incbin "vkdemo.elf"
g_mod_vkdemo_end:

.balign 16
.global g_mod_glgears_start
.global g_mod_glgears_end
g_mod_glgears_start:
    .incbin "glgears.elf"
g_mod_glgears_end:
#endif

#if defined(__riscv) && __riscv_xlen == 64
.balign 16
.global g_mod_bench_rt_start
.global g_mod_bench_rt_end
g_mod_bench_rt_start:
    .incbin "bench_rt.elf"
g_mod_bench_rt_end:
#endif

#if defined(__x86_64__) || defined(__i386__)
.balign 16
.global g_mod_intel_temp_drv_start
.global g_mod_intel_temp_drv_end
g_mod_intel_temp_drv_start:
    .incbin "intel-temp-drv.elf"
g_mod_intel_temp_drv_end:

.balign 16
.global g_mod_intel_power_drv_start
.global g_mod_intel_power_drv_end
g_mod_intel_power_drv_start:
    .incbin "intel-power-drv.elf"
g_mod_intel_power_drv_end:

.balign 16
.global g_mod_amd_temp_drv_start
.global g_mod_amd_temp_drv_end
g_mod_amd_temp_drv_start:
    .incbin "amd-temp-drv.elf"
g_mod_amd_temp_drv_end:

.balign 16
.global g_mod_acpi_srv_start
.global g_mod_acpi_srv_end
g_mod_acpi_srv_start:
    .incbin "acpi-srv.elf"
g_mod_acpi_srv_end:

.balign 16
.global g_mod_acpi_button_drv_start
.global g_mod_acpi_button_drv_end
g_mod_acpi_button_drv_start:
    .incbin "acpi-button-drv.elf"
g_mod_acpi_button_drv_end:

.balign 16
.global g_mod_acpi_battery_drv_start
.global g_mod_acpi_battery_drv_end
g_mod_acpi_battery_drv_start:
    .incbin "acpi-battery-drv.elf"
g_mod_acpi_battery_drv_end:

.balign 16
.global g_mod_cpu_power_drv_start
.global g_mod_cpu_power_drv_end
g_mod_cpu_power_drv_start:
    .incbin "cpu-power-drv.elf"
g_mod_cpu_power_drv_end:

.balign 16
.global g_mod_parport_drv_start
.global g_mod_parport_drv_end
g_mod_parport_drv_start:
    .incbin "parport-drv.elf"
g_mod_parport_drv_end:
#endif
#ifdef KRNL_RASPI
.balign 16
.global g_mod_bcm_temp_drv_start
.global g_mod_bcm_temp_drv_end
g_mod_bcm_temp_drv_start:
    .incbin "bcm-temp-drv.elf"
g_mod_bcm_temp_drv_end:
#endif
