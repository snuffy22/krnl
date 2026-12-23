// Embedded boot module descriptor declarations
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "hal/hal.h"

extern "C" {
#ifdef KRNL_LIVE_ROOT
extern const uint8_t g_mod_live_root_start[], g_mod_live_root_end[];
#endif
#ifdef KRNL_BOOT_TOOLS
#define DECLARE_TOOL(name) extern const uint8_t g_mod_##name##_start[], g_mod_##name##_end[];
KRNL_BOOT_TOOLS(DECLARE_TOOL)
DECLARE_TOOL(sysinfo)
#undef DECLARE_TOOL
#endif
extern const uint8_t g_mod_init_start[];
extern const uint8_t g_mod_init_end[];
extern const uint8_t g_mod_cons_srv_start[];
extern const uint8_t g_mod_cons_srv_end[];
extern const uint8_t g_mod_blk_srv_start[];
extern const uint8_t g_mod_blk_srv_end[];
extern const uint8_t g_mod_net_srv_start[];
extern const uint8_t g_mod_net_srv_end[];
extern const uint8_t g_mod_tmpfs_srv_start[];
extern const uint8_t g_mod_tmpfs_srv_end[];
extern const uint8_t g_mod_usb_srv_start[];
extern const uint8_t g_mod_usb_srv_end[];
extern const uint8_t g_mod_hello_start[];
extern const uint8_t g_mod_hello_end[];
extern const uint8_t g_mod_sh_start[];
extern const uint8_t g_mod_sh_end[];
#if defined(KRNL_POSIX_SHELL)
extern const uint8_t g_mod_ls_start[], g_mod_ls_end[];
extern const uint8_t g_mod_cat_start[], g_mod_cat_end[];
#endif
extern const uint8_t g_mod_wc_start[];
extern const uint8_t g_mod_wc_end[];
extern const uint8_t g_mod_vmtest_start[];
extern const uint8_t g_mod_vmtest_end[];
#ifdef KRNL_POSIX_SHELL
extern const uint8_t g_mod_stat_start[], g_mod_stat_end[];
#endif
extern const uint8_t g_mod_grep_start[];
extern const uint8_t g_mod_grep_end[];
extern const uint8_t g_mod_head_start[];
extern const uint8_t g_mod_head_end[];
extern const uint8_t g_mod_hexdump_start[];
extern const uint8_t g_mod_hexdump_end[];
extern const uint8_t g_mod_hello_rivr_start[];
extern const uint8_t g_mod_hello_rivr_end[];
extern const uint8_t g_mod_httpd_start[];
extern const uint8_t g_mod_httpd_end[];
extern const uint8_t g_mod_rshd_start[];
extern const uint8_t g_mod_rshd_end[];
extern const uint8_t g_mod_tail_start[];
extern const uint8_t g_mod_tail_end[];
extern const uint8_t g_mod_syslogd_start[];
extern const uint8_t g_mod_syslogd_end[];
extern const uint8_t g_mod_nc_start[];
extern const uint8_t g_mod_nc_end[];
extern const uint8_t g_mod_pietest_start[];
extern const uint8_t g_mod_pietest_end[];
extern const uint8_t g_mod_ldso_start[];
extern const uint8_t g_mod_ldso_end[];
extern const uint8_t g_mod_libctest_start[];
extern const uint8_t g_mod_libctest_end[];
extern const uint8_t g_mod_cxxtest_start[];
extern const uint8_t g_mod_cxxtest_end[];
extern const uint8_t g_mod_smttest_start[];
extern const uint8_t g_mod_tasktest_start[];
extern const uint8_t g_mod_smttest_end[];
extern const uint8_t g_mod_tasktest_end[];
extern const uint8_t g_mod_filetest_start[];
extern const uint8_t g_mod_filetest_end[];
extern const uint8_t g_mod_threadtest_start[];
extern const uint8_t g_mod_threadtest_end[];
extern const uint8_t g_mod_debugtest_start[];
extern const uint8_t g_mod_debugtest_end[];
extern const uint8_t g_mod_polltest_start[];
extern const uint8_t g_mod_polltest_end[];
extern const uint8_t g_mod_dbg_start[];
extern const uint8_t g_mod_dbg_end[];
extern const uint8_t g_mod_ext2_srv_start[];
extern const uint8_t g_mod_ext2_srv_end[];
extern const uint8_t g_mod_fat_srv_start[];
extern const uint8_t g_mod_fat_srv_end[];
extern const uint8_t g_mod_iso9660_srv_start[];
extern const uint8_t g_mod_iso9660_srv_end[];
extern const uint8_t g_mod_cdda_srv_start[];
extern const uint8_t g_mod_cdda_srv_end[];
extern const uint8_t g_mod_p9_srv_start[];
extern const uint8_t g_mod_p9_srv_end[];
extern const uint8_t g_mod_nfs_srv_start[];
extern const uint8_t g_mod_nfs_srv_end[];
extern const uint8_t g_mod_hfs_srv_start[];
extern const uint8_t g_mod_hfs_srv_end[];
extern const uint8_t g_mod_devmgr_start[];
extern const uint8_t g_mod_devmgr_end[];
extern const uint8_t g_mod_hid_srv_start[];
extern const uint8_t g_mod_hid_srv_end[];
extern const uint8_t g_mod_snd_srv_start[];
extern const uint8_t g_mod_snd_srv_end[];
extern const uint8_t g_mod_bt_srv_start[];
extern const uint8_t g_mod_bt_srv_end[];
extern const uint8_t g_mod_uvc_srv_start[];
extern const uint8_t g_mod_uvc_srv_end[];
extern const uint8_t g_mod_i2c_srv_start[];
extern const uint8_t g_mod_i2c_srv_end[];
extern const uint8_t g_mod_gpu_srv_start[];
extern const uint8_t g_mod_gpu_srv_end[];
extern const uint8_t g_mod_wm_srv_start[];
extern const uint8_t g_mod_wm_srv_end[];
extern const uint8_t g_mod_term_start[];
extern const uint8_t g_mod_term_end[];
extern const uint8_t g_mod_font8x16_start[];
extern const uint8_t g_mod_font8x16_end[];
extern const uint8_t g_mod_font8x8_start[];
extern const uint8_t g_mod_font8x8_end[];
extern const uint8_t g_mod_cursor_cur_start[];
extern const uint8_t g_mod_cursor_cur_end[];
extern const uint8_t g_mod_tri3d_start[];
extern const uint8_t g_mod_tri3d_end[];
extern const uint8_t g_mod_gldemo_start[];
extern const uint8_t g_mod_gldemo_end[];
extern const uint8_t g_mod_vkdemo_start[];
extern const uint8_t g_mod_vkdemo_end[];
extern const uint8_t g_mod_glgears_start[];
extern const uint8_t g_mod_glgears_end[];
#if defined(__riscv)
extern const uint8_t g_mod_bench_rt_start[];
extern const uint8_t g_mod_bench_rt_end[];
#endif
#if defined(__x86_64__) || defined(__i386__)
extern const uint8_t g_mod_intel_temp_drv_start[];
extern const uint8_t g_mod_intel_temp_drv_end[];
extern const uint8_t g_mod_intel_power_drv_start[];
extern const uint8_t g_mod_intel_power_drv_end[];
extern const uint8_t g_mod_amd_temp_drv_start[];
extern const uint8_t g_mod_amd_temp_drv_end[];
extern const uint8_t g_mod_acpi_srv_start[];
extern const uint8_t g_mod_acpi_srv_end[];
extern const uint8_t g_mod_acpi_button_drv_start[];
extern const uint8_t g_mod_acpi_button_drv_end[];
extern const uint8_t g_mod_acpi_battery_drv_start[];
extern const uint8_t g_mod_acpi_battery_drv_end[];
extern const uint8_t g_mod_cpu_power_drv_start[];
extern const uint8_t g_mod_cpu_power_drv_end[];
#endif
}

namespace hal {

inline uint32_t fill_boot_modules(BootModule* mods) {
    uint32_t n = 0;
    auto add = [&](const char* name, const uint8_t* start, const uint8_t* end) {
        if (n < kMaxBootModules) {
            mods[n++] = BootModule{name, start, static_cast<size_t>(end - start)};
        }
    };
#ifdef KRNL_LIVE_ROOT
    add("live-root.ext2", g_mod_live_root_start, g_mod_live_root_end);
#endif
    add("init",      g_mod_init_start,      g_mod_init_end);
    add("cons-srv",  g_mod_cons_srv_start,  g_mod_cons_srv_end);
    add("blk-srv",   g_mod_blk_srv_start,   g_mod_blk_srv_end);
    add("net-srv",   g_mod_net_srv_start,   g_mod_net_srv_end);
    add("tmpfs-srv", g_mod_tmpfs_srv_start, g_mod_tmpfs_srv_end);
    add("usb-srv", g_mod_usb_srv_start, g_mod_usb_srv_end);
    add("hello",     g_mod_hello_start,     g_mod_hello_end);
    add("sh",        g_mod_sh_start,        g_mod_sh_end);
#if defined(KRNL_POSIX_SHELL)
    add("ls",        g_mod_ls_start,        g_mod_ls_end);
    add("cat",       g_mod_cat_start,       g_mod_cat_end);
#endif
    add("wc",        g_mod_wc_start,        g_mod_wc_end);
    add("vmtest",    g_mod_vmtest_start,    g_mod_vmtest_end);
#ifdef KRNL_POSIX_SHELL
    add("stat", g_mod_stat_start, g_mod_stat_end);
#endif
    add("grep",      g_mod_grep_start,      g_mod_grep_end);
    add("head",      g_mod_head_start,      g_mod_head_end);
    add("hexdump",   g_mod_hexdump_start,   g_mod_hexdump_end);
    add("hello_rivr", g_mod_hello_rivr_start, g_mod_hello_rivr_end);
    add("httpd",     g_mod_httpd_start,     g_mod_httpd_end);
    add("rshd",      g_mod_rshd_start,      g_mod_rshd_end);
    add("tail",      g_mod_tail_start,      g_mod_tail_end);
    add("syslogd",   g_mod_syslogd_start,   g_mod_syslogd_end);
    add("nc",        g_mod_nc_start,        g_mod_nc_end);
    add("pietest",   g_mod_pietest_start,   g_mod_pietest_end);
    add("ld.so",     g_mod_ldso_start,      g_mod_ldso_end);
    add("libctest",  g_mod_libctest_start,  g_mod_libctest_end);
    add("cxxtest",   g_mod_cxxtest_start,   g_mod_cxxtest_end);
    add("smttest",   g_mod_smttest_start,   g_mod_smttest_end);
    add("tasktest",  g_mod_tasktest_start,  g_mod_tasktest_end);
    add("filetest",  g_mod_filetest_start,  g_mod_filetest_end);
    add("threadtest", g_mod_threadtest_start, g_mod_threadtest_end);
    add("debugtest", g_mod_debugtest_start, g_mod_debugtest_end);
    add("polltest",  g_mod_polltest_start,  g_mod_polltest_end);
    add("dbg", g_mod_dbg_start, g_mod_dbg_end);
    add("ext2-srv",  g_mod_ext2_srv_start,  g_mod_ext2_srv_end);
    add("fat-srv",   g_mod_fat_srv_start,   g_mod_fat_srv_end);
    add("iso9660-srv", g_mod_iso9660_srv_start, g_mod_iso9660_srv_end);
    add("cdda-srv",  g_mod_cdda_srv_start,  g_mod_cdda_srv_end);
    add("p9-srv",    g_mod_p9_srv_start,    g_mod_p9_srv_end);
    add("nfs-srv",   g_mod_nfs_srv_start,   g_mod_nfs_srv_end);
    add("hfs-srv",   g_mod_hfs_srv_start,   g_mod_hfs_srv_end);
    add("devmgr",    g_mod_devmgr_start,    g_mod_devmgr_end);
    add("hid-srv",   g_mod_hid_srv_start,   g_mod_hid_srv_end);
    add("snd-srv",   g_mod_snd_srv_start,   g_mod_snd_srv_end);
    add("bt-srv",    g_mod_bt_srv_start,    g_mod_bt_srv_end);
    add("uvc-srv",   g_mod_uvc_srv_start,   g_mod_uvc_srv_end);
    add("i2c-srv",   g_mod_i2c_srv_start,   g_mod_i2c_srv_end);
#if !(defined(__sparc__) && !defined(__arch64__))
    add("gpu-srv",   g_mod_gpu_srv_start,   g_mod_gpu_srv_end);
#endif
    add("wm-srv",    g_mod_wm_srv_start,    g_mod_wm_srv_end);
    add("term",         g_mod_term_start,     g_mod_term_end);
    add("font8x16.psf", g_mod_font8x16_start, g_mod_font8x16_end);
    add("font8x8.psf",  g_mod_font8x8_start,  g_mod_font8x8_end);
    add("cursor.cur",   g_mod_cursor_cur_start, g_mod_cursor_cur_end);
    add("tri3d",        g_mod_tri3d_start,    g_mod_tri3d_end);
#if !(defined(__sparc__) && !defined(__arch64__))
    add("gldemo",       g_mod_gldemo_start,   g_mod_gldemo_end);
    add("vkdemo",       g_mod_vkdemo_start,   g_mod_vkdemo_end);
    add("glgears",      g_mod_glgears_start,  g_mod_glgears_end);
#endif
#if defined(__riscv)
    add("bench_rt",     g_mod_bench_rt_start, g_mod_bench_rt_end);
#endif
#if defined(__x86_64__) || defined(__i386__)
    add("intel-temp-drv", g_mod_intel_temp_drv_start, g_mod_intel_temp_drv_end);
    add("intel-power-drv", g_mod_intel_power_drv_start, g_mod_intel_power_drv_end);
    add("amd-temp-drv", g_mod_amd_temp_drv_start, g_mod_amd_temp_drv_end);
    add("acpi-srv", g_mod_acpi_srv_start, g_mod_acpi_srv_end);
    add("acpi-button-drv", g_mod_acpi_button_drv_start, g_mod_acpi_button_drv_end);
    add("acpi-battery-drv", g_mod_acpi_battery_drv_start, g_mod_acpi_battery_drv_end);
    add("cpu-power-drv", g_mod_cpu_power_drv_start, g_mod_cpu_power_drv_end);
#endif
#ifdef KRNL_BOOT_TOOLS
#define ADD_TOOL(name) add(#name, g_mod_##name##_start, g_mod_##name##_end);
    KRNL_BOOT_TOOLS(ADD_TOOL)
#undef ADD_TOOL
#define ADD_SYSINFO(name) add(#name, g_mod_sysinfo_start, g_mod_sysinfo_end);
    KRNL_SYSINFO_TOOLS(ADD_SYSINFO)
#undef ADD_SYSINFO
    add("free", g_mod_sysinfo_start, g_mod_sysinfo_end);
    add("halt", g_mod_poweroff_start, g_mod_poweroff_end);
    add("shutdown", g_mod_poweroff_start, g_mod_poweroff_end);
#endif
    return n;
}

} // namespace hal
