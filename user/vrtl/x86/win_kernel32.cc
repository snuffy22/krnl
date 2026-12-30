// vrtl: Win32 kernel32.dll & advapi32.dll (memory, files, mapping, sync, TLS, modules, registry)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "win.h"

#include "libc/dirent.h"
#include "libc/errno.h"
#include "libc/fcntl.h"
#include "libc/poll.h"
#include "libc/stdio.h"
#include "libc/string.h"
#include "libc/sys/stat.h"
#include "libc/time.h"
#include "libc/unistd.h"

namespace vrtl {

namespace {

constexpr uint32_t kInvalidHandle = 0xFFFFFFFFu;
constexpr uint32_t kErrFileNotFound = 2u;
constexpr uint32_t kErrNoMoreFiles = 18u;
constexpr uint32_t kErrInvalidParam = 87u;
constexpr uint32_t kErrProcNotFound = 127u;
constexpr uint32_t kErrModNotFound = 126u;

std::string reg_root_name(uint32_t hkey) {
    switch (hkey) {
    case 0x80000000u: return "HKCR";
    case 0x80000001u: return "HKCU";
    case 0x80000002u: return "HKLM";
    case 0x80000003u: return "HKU";
    default: return {};
    }
}

void fill_find_data_a(Win& w, uint32_t va, const Win::FindEntry& fe) {
    if (uint8_t* p = w.gptr(va, 320u)) memset(p, 0, 320u);
    w.wr32(va + 0u, fe.attrs);
    w.wr32(va + 28u, static_cast<uint32_t>(fe.size >> 32));
    w.wr32(va + 32u, static_cast<uint32_t>(fe.size & 0xFFFFFFFFu));
    w.write_cstr(va + 44u, 260u, fe.name);
}

void write_systime_from_tm(Win& w, uint32_t va, const tm& t, uint16_t ms) {
    w.wr16(va + 0u, static_cast<uint16_t>(t.tm_year + 1900));
    w.wr16(va + 2u, static_cast<uint16_t>(t.tm_mon + 1));
    w.wr16(va + 4u, static_cast<uint16_t>(t.tm_wday));
    w.wr16(va + 6u, static_cast<uint16_t>(t.tm_mday));
    w.wr16(va + 8u, static_cast<uint16_t>(t.tm_hour));
    w.wr16(va + 10u, static_cast<uint16_t>(t.tm_min));
    w.wr16(va + 12u, static_cast<uint16_t>(t.tm_sec));
    w.wr16(va + 14u, ms);
}

} // namespace

void Win::register_kernel32() {
    auto k = [&](const char* name, uint8_t n, ApiFn fn) { register_api("kernel32.dll", name, 0, n, fn); };

    // Fast native x86 stubs for hot lock-free / TEB-accessor Win32 APIs
    static constexpr uint8_t kGetLastErrorCode[] = {
        0x64, 0xA1, 0x34, 0x00, 0x00, 0x00, // mov eax, fs:[0x34] (TEB.LastErrorValue)
        0xC3                                // ret
    };
    static constexpr uint8_t kGetCurTidCode[] = {
        0x64, 0xA1, 0x24, 0x00, 0x00, 0x00, // mov eax, fs:[0x24] (TEB.ClientId.UniqueThread)
        0xC3                                // ret
    };
    static constexpr uint8_t kInterlockedIncCode[] = {
        0x8B, 0x4C, 0x24, 0x04,             // mov ecx, [esp+4]
        0xB8, 0x01, 0x00, 0x00, 0x00,       // mov eax, 1
        0xF0, 0x0F, 0xC1, 0x01,             // lock xadd [ecx], eax
        0x40,                               // inc eax
        0xC2, 0x04, 0x00                    // ret 4
    };
    static constexpr uint8_t kInterlockedDecCode[] = {
        0x8B, 0x4C, 0x24, 0x04,             // mov ecx, [esp+4]
        0xB8, 0xFF, 0xFF, 0xFF, 0xFF,       // mov eax, -1
        0xF0, 0x0F, 0xC1, 0x01,             // lock xadd [ecx], eax
        0x48,                               // dec eax
        0xC2, 0x04, 0x00                    // ret 4
    };
    static constexpr uint8_t kInterlockedXchgCode[] = {
        0x8B, 0x4C, 0x24, 0x04,             // mov ecx, [esp+4]
        0x8B, 0x44, 0x24, 0x08,             // mov eax, [esp+8]
        0x87, 0x01,                         // xchg [ecx], eax
        0xC2, 0x08, 0x00                    // ret 8
    };

    k("ExitProcess",                1, &Win::k32_exit_process);
    k("TerminateProcess",           2, &Win::k32_terminate_process);
    if (!register_native_stub("kernel32.dll", "GetLastError", kGetLastErrorCode, sizeof(kGetLastErrorCode))) {
        k("GetLastError",           0, &Win::k32_get_last_error);
    }
    k("SetLastError",               1, &Win::k32_set_last_error);

    k("VirtualAlloc",               4, &Win::k32_virtual_alloc);
    k("VirtualFree",                3, &Win::k32_virtual_free);
    k("VirtualProtect",             4, &Win::k32_virtual_protect);
    k("VirtualQuery",               3, &Win::k32_virtual_query);

    k("GetProcessHeap",             0, &Win::k32_get_process_heap);
    k("HeapCreate",                 3, &Win::k32_heap_create);
    k("HeapDestroy",                1, &Win::k32_heap_destroy);
    k("HeapAlloc",                  3, &Win::k32_heap_alloc);
    k("HeapReAlloc",                4, &Win::k32_heap_realloc);
    k("HeapFree",                   3, &Win::k32_heap_free);
    k("HeapSize",                   3, &Win::k32_heap_size);
    k("GlobalSize",                 1, &Win::k32_global_size);
    k("GlobalAlloc",                2, &Win::k32_global_alloc);
    k("GlobalReAlloc",              3, &Win::k32_global_realloc);
    k("GlobalFree",                 1, &Win::k32_global_free);
    k("GlobalLock",                 1, &Win::k32_global_lock);
    k("GlobalUnlock",               1, &Win::k32_global_unlock);
    k("LocalAlloc",                 2, &Win::k32_global_alloc);
    k("LocalReAlloc",               3, &Win::k32_global_realloc);
    k("LocalFree",                  1, &Win::k32_global_free);
    k("LocalLock",                  1, &Win::k32_global_lock);
    k("LocalUnlock",                1, &Win::k32_global_unlock);
    k("GlobalMemoryStatus",         1, &Win::k32_global_memory_status);

    k("OpenFile", 3, &Win::k32_open_file);
    k("OpenProcess", 3, &Win::k32_open_process);
    k("_lopen", 2, &Win::k32_lopen);
    k("_lcreat", 2, &Win::k32_lcreat);
    k("_lclose", 1, &Win::k32_lclose);
    k("_llseek", 3, &Win::k32_llseek);
    k("_hread", 3, &Win::k32_hread);
    k("_lread", 3, &Win::k32_hread);
    k("_hwrite", 3, &Win::k32_hwrite);
    k("CreateFileA",                7, &Win::k32_create_file_a);
    k("ReadFile",                   5, &Win::k32_read_file);
    k("WriteFile",                  5, &Win::k32_write_file);
    k("SetFilePointer",             4, &Win::k32_set_file_pointer);
    k("GetFileSize",                2, &Win::k32_get_file_size);
    k("GetFileType",                1, &Win::k32_get_file_type);
    k("FlushFileBuffers",           1, &Win::k32_flush_file_buffers);
    k("DeleteFileA",                1, &Win::k32_delete_file_a);
    k("CreateDirectoryA",           2, &Win::k32_create_directory_a);
    k("GetFileAttributesA",         1, &Win::k32_get_file_attributes_a);
    k("GetCurrentDirectoryA",       2, &Win::k32_get_current_directory_a);
    k("SetCurrentDirectoryA",       1, &Win::k32_set_current_directory_a);
    k("FindFirstFileA",             2, &Win::k32_find_first_file_a);
    k("FindNextFileA",              2, &Win::k32_find_next_file_a);
    k("FindClose",                  1, &Win::k32_find_close);
    k("CreateFileMappingA",         6, &Win::k32_create_file_mapping_a);
    k("MapViewOfFile",              5, &Win::k32_map_view_of_file);
    k("UnmapViewOfFile",            1, &Win::k32_unmap_view_of_file);
    k("CloseHandle",                1, &Win::k32_close_handle);
    k("GetStdHandle",               1, &Win::k32_get_std_handle);
    k("WriteConsoleA",              5, &Win::k32_write_console_a);

    k("GetModuleHandleA",           1, &Win::k32_get_module_handle_a);
    k("GetModuleFileNameA",         3, &Win::k32_get_module_filename_a);
    k("LoadLibraryA",               1, &Win::k32_load_library_a);
    k("LoadLibraryExA",             3, &Win::k32_load_library_a);
    k("FreeLibrary",                1, &Win::k32_free_library);
    k("GetProcAddress",             2, &Win::k32_get_proc_address);

    k("GetCommandLineW",            0, &Win::k32_get_command_line_w);
    k("GetCommandLineA",            0, &Win::k32_get_command_line_a);
    k("GetEnvironmentStrings",      0, &Win::k32_get_env_strings_a);
    k("GetEnvironmentStringsA",     0, &Win::k32_get_env_strings_a);
    k("FreeEnvironmentStringsA",    1, &Win::k32_free_env_strings_a);
    k("GetStartupInfoA",            1, &Win::k32_get_startup_info_a);
    k("GetProcessVersion",          1, &Win::k32_get_process_version);
    k("GetVersion",                 0, &Win::k32_get_version);
    k("GetVersionExA",              1, &Win::k32_get_version_ex_a);

    k("GetTickCount",               0, &Win::k32_get_tick_count);
    k("QueryPerformanceCounter",    1, &Win::k32_qpc);
    k("QueryPerformanceFrequency",  1, &Win::k32_qpf);
    k("SleepEx",                    2, &Win::k32_sleep);
    k("Sleep",                      1, &Win::k32_sleep);
    k("GetSystemTime",              1, &Win::k32_get_system_time);
    k("GetLocalTime",               1, &Win::k32_get_local_time);

    k("GetCurrentProcess",          0, &Win::k32_get_current_process);
    k("GetCurrentProcessId",        0, &Win::k32_get_current_process_id);
    k("GetCurrentThread",           0, &Win::k32_get_current_thread);
    if (!register_native_stub("kernel32.dll", "GetCurrentThreadId", kGetCurTidCode, sizeof(kGetCurTidCode))) {
        k("GetCurrentThreadId",     0, &Win::k32_get_current_thread_id);
    }
    k("TlsAlloc",                   0, &Win::k32_tls_alloc);
    k("TlsFree",                    1, &Win::k32_tls_free);
    k("TlsGetValue",                1, &Win::k32_tls_get_value);
    k("TlsSetValue",                2, &Win::k32_tls_set_value);
    k("InitializeCriticalSection",  1, &Win::k32_init_cs);
    k("EnterCriticalSection",       1, &Win::k32_enter_cs);
    k("LeaveCriticalSection",       1, &Win::k32_leave_cs);
    k("DeleteCriticalSection",      1, &Win::k32_noop_cs);
    k("CreateEventA",               4, &Win::k32_create_event_a);
    k("SetEvent",                   1, &Win::k32_set_event);
    k("ResetEvent",                 1, &Win::k32_reset_event);
    k("CreateMutexA",               3, &Win::k32_create_mutex_a);
    k("ReleaseMutex",               1, &Win::k32_release_mutex);
    k("WaitForSingleObject",        2, &Win::k32_wait_single);
    if (!register_native_stub("kernel32.dll", "InterlockedIncrement", kInterlockedIncCode, sizeof(kInterlockedIncCode))) {
        k("InterlockedIncrement",   1, &Win::k32_interlocked_inc);
    }
    if (!register_native_stub("kernel32.dll", "InterlockedDecrement", kInterlockedDecCode, sizeof(kInterlockedDecCode))) {
        k("InterlockedDecrement",   1, &Win::k32_interlocked_dec);
    }
    if (!register_native_stub("kernel32.dll", "InterlockedExchange", kInterlockedXchgCode, sizeof(kInterlockedXchgCode))) {
        k("InterlockedExchange",    2, &Win::k32_interlocked_xchg);
    }

    k("GetACP",                     0, &Win::k32_get_acp);
    k("GetOEMCP",                   0, &Win::k32_get_acp);
    k("MultiByteToWideChar",        6, &Win::k32_mb_to_wc);
    k("WideCharToMultiByte",        8, &Win::k32_wc_to_mb);
    k("GetDriveTypeA",              1, &Win::k32_get_drive_type_a);
    k("GetDiskFreeSpaceA",          5, &Win::k32_get_disk_free_space_a);
    k("GetVolumeInformationA",      8, &Win::k32_get_volume_info_a);
    k("GetSystemInfo",              1, &Win::k32_get_system_info);
    k("OutputDebugStringA",         1, &Win::k32_output_debug_string_a);
    k("lstrlenA",                   1, &Win::k32_lstrlen_a);
    k("lstrcpyA",                   2, &Win::k32_lstrcpy_a);
    k("lstrcatA",                   2, &Win::k32_lstrcat_a);
    k("lstrcmpiA",                  2, &Win::k32_lstrcmpi_a);
    k("IsBadReadPtr",               2, &Win::k32_is_bad_ptr);
    k("IsBadWritePtr",              2, &Win::k32_is_bad_ptr);
    k("IsBadCodePtr",               1, &Win::k32_ret_zero);
    k("SetErrorMode",               1, &Win::k32_ret_zero);
    k("SetUnhandledExceptionFilter",1, &Win::k32_ret_zero);
    k("SetThreadPriority",          2, &Win::k32_ret_one);
    k("GetThreadPriority",          1, &Win::k32_ret_zero);
    k("GetPriorityClass",           1, &Win::k32_get_priority_class);
    k("SetPriorityClass",           2, &Win::k32_set_priority_class);
    k("GetCPInfo",                  2, &Win::k32_ret_one);
}

void Win::register_advapi32() {
    auto a = [&](const char* name, uint8_t n, ApiFn fn) { register_api("advapi32.dll", name, 0, n, fn); };
    a("RegOpenKeyExA",    5, &Win::adv_reg_open_a);
    a("RegCreateKeyA",    3, &Win::adv_reg_create_legacy_a);
    a("RegCreateKeyExA",  9, &Win::adv_reg_create_a);
    a("RegCreateKeyExW",  9, &Win::adv_reg_create_w);
    a("RegQueryValueExA", 6, &Win::adv_reg_query_a);
    a("RegQueryValueExW", 6, &Win::adv_reg_query_w);
    a("RegSetValueExA",   6, &Win::adv_reg_set_a);
    a("RegSetValueExW",   6, &Win::adv_reg_set_w);
    a("RegCloseKey",      1, &Win::adv_reg_close);
}

// --- kernel32 implementations ---

uint32_t Win::k32_exit_process(Machine& machine, abi::x86::VmRegs& regs) {
    _exit_code = static_cast<int>(arg(regs, 0));
    machine.stop(Machine::Stop::kPowerOff);
    return 0;
}

uint32_t Win::k32_terminate_process(Machine& machine, abi::x86::VmRegs& regs) {
    const uint32_t hproc = arg(regs, 0);
    const uint32_t code = arg(regs, 1);
    if (hproc == 0xFFFFFFFFu || hproc == 0u) {
        _exit_code = static_cast<int>(code);
        machine.stop(Machine::Stop::kPowerOff);
    }
    return 1u;
}

uint32_t Win::k32_get_last_error(Machine&, abi::x86::VmRegs&) { return _last_error; }
uint32_t Win::k32_set_last_error(Machine&, abi::x86::VmRegs& regs) { set_last_error(arg(regs, 0)); return 0; }

uint32_t Win::k32_virtual_alloc(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t addr = arg(regs, 0), size = arg(regs, 1), alloc_type = arg(regs, 2);
    if (size > 0xFFFFF000u || static_cast<uint64_t>(size) > _arena_size) {
        set_last_error(8u /* ERROR_NOT_ENOUGH_MEMORY */);
        return 0;
    }
    if (addr != 0) {
        const uint32_t aligned = addr & ~4095u;
        const uint64_t need64 = size == 0 ? 4096ull : ((static_cast<uint64_t>(size) + 4095ull) & ~4095ull);
        if (need64 > 0xFFFFF000ull || static_cast<uint64_t>(aligned) + need64 > _arena_size) {
            set_last_error(8u);
            return 0;
        }
        for (const VmBlock& b : _vm_blocks) {
            if (!b.free && aligned >= b.va &&
                static_cast<uint64_t>(aligned) + need64 <= static_cast<uint64_t>(b.va) + b.size) {
                return aligned;
            }
        }
        // MEM_COMMIT without MEM_RESERVE on an already-mapped address (e.g. inside an image or stack)
        if ((alloc_type & 0x1000u) && !(alloc_type & 0x2000u) && gptr(aligned, static_cast<uint32_t>(need64))) {
            return aligned;
        }
    }
    const uint32_t align = (!addr || (alloc_type & 0x2000u)) ? 65536u : 4096u;
    const uint32_t va = vm_alloc(addr, size, align);
    if (!va) set_last_error(8u /* ERROR_NOT_ENOUGH_MEMORY */);
    return va;
}

uint32_t Win::k32_virtual_free(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t addr = arg(regs, 0), free_type = arg(regs, 2);
    if (free_type != 0x8000u && free_type != 0x4000u) {
        set_last_error(kErrInvalidParam);
        return 0;
    }
    if (free_type == 0x8000u /* MEM_RELEASE */) {
        if (!arg(regs, 1) && vm_free(addr)) return 1;
        set_last_error(kErrInvalidParam);
        return 0;
    }
    return 1u;
}

uint32_t Win::k32_virtual_protect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t old_p = arg(regs, 3);
    if (old_p) wr32(old_p, 0x40u /* PAGE_EXECUTE_READWRITE */);
    return 1u;
}

uint32_t Win::k32_virtual_query(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t addr = arg(regs, 0), buf = arg(regs, 1), len = arg(regs, 2);
    if (!buf || len < 28u) return 0;
    const uint32_t base = addr & ~4095u;
    wr32(buf + 0u, base);
    wr32(buf + 4u, base);
    wr32(buf + 8u, 0x40u);
    wr32(buf + 12u, base < _arena_size ? static_cast<uint32_t>(_arena_size - base) : 0u);
    wr32(buf + 16u, 0x1000u /* MEM_COMMIT */);
    wr32(buf + 20u, 0x40u);
    wr32(buf + 24u, 0x20000u /* MEM_PRIVATE */);
    return 28u;
}

uint32_t Win::k32_get_process_heap(Machine&, abi::x86::VmRegs&) { return 0x00010001u; }
uint32_t Win::k32_heap_create(Machine&, abi::x86::VmRegs&) { return 0x00010001u; }
uint32_t Win::k32_heap_destroy(Machine&, abi::x86::VmRegs&) { return 1u; }

uint32_t Win::k32_heap_alloc(Machine&, abi::x86::VmRegs& regs) {
    return heap_alloc(arg(regs, 2), (arg(regs, 1) & 8u /* HEAP_ZERO_MEMORY */) != 0);
}

uint32_t Win::k32_heap_realloc(Machine&, abi::x86::VmRegs& regs) {
    return heap_realloc(arg(regs, 2), arg(regs, 3), (arg(regs, 1) & 8u) != 0);
}

uint32_t Win::k32_heap_free(Machine&, abi::x86::VmRegs& regs) {
    return heap_free(arg(regs, 2)) ? 1u : 0u;
}

uint32_t Win::k32_heap_size(Machine&, abi::x86::VmRegs& regs) {
    return heap_size(arg(regs, 2));
}

uint32_t Win::k32_global_size(Machine&, abi::x86::VmRegs& regs) { return heap_size(arg(regs, 0)); }

uint32_t Win::k32_global_alloc(Machine&, abi::x86::VmRegs& regs) {
    return heap_alloc(arg(regs, 1), (arg(regs, 0) & 0x40u /* GMEM_ZEROINIT */) != 0);
}

uint32_t Win::k32_global_realloc(Machine&, abi::x86::VmRegs& regs) {
    return heap_realloc(arg(regs, 0), arg(regs, 1), (arg(regs, 2) & 0x40u) != 0);
}

uint32_t Win::k32_global_free(Machine&, abi::x86::VmRegs& regs) {
    (void)heap_free(arg(regs, 0));
    return 0; // GlobalFree returns NULL on success
}

uint32_t Win::k32_global_lock(Machine&, abi::x86::VmRegs& regs) { return arg(regs, 0); }
uint32_t Win::k32_global_unlock(Machine&, abi::x86::VmRegs&) { return 1u; }

uint32_t Win::k32_global_memory_status(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if (!va) return 0;
    const uint32_t avail = _next_vm_va < _arena_size ? static_cast<uint32_t>(_arena_size - _next_vm_va) : 0u;
    wr32(va + 0u, 32u);
    wr32(va + 4u, 25u); // 25% load
    wr32(va + 8u, static_cast<uint32_t>(_arena_size));
    wr32(va + 12u, avail);
    wr32(va + 16u, static_cast<uint32_t>(_arena_size));
    wr32(va + 20u, avail);
    wr32(va + 24u, static_cast<uint32_t>(_arena_size));
    wr32(va + 28u, avail);
    return 0;
}

uint32_t Win::k32_create_file_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string wpath = read_cstr(arg(regs, 0));
    const uint32_t access = arg(regs, 1);
    const uint32_t disp   = arg(regs, 4);
    return open_file(wpath, access, disp);
}
uint32_t Win::k32_open_process(Machine& m, abi::x86::VmRegs& r) {
    return arg(r, 2) == k32_get_current_process_id(m, r) ? k32_get_current_process(m, r) : 0;
}

uint32_t Win::k32_open_file(Machine&, abi::x86::VmRegs& r) {
    const uint32_t info = arg(r, 1), style = arg(r, 2);
    if (!info || !gptr(info, 136) || (style & 0x200u)) return kInvalidHandle;
    const auto name = read_cstr((style & 0x8000u) ? info + 8 : arg(r, 0));
    if (name.empty() || name.size() >= 128) return kInvalidHandle;
    wr32(info, 136u | 0x100u);
    wr32(info + 4, 0);
    memcpy(gptr(info + 8, 128), name.c_str(), name.size() + 1);
    if (style & 0x100u) return 0;
    const uint32_t mode = style & 3u;
    const uint32_t access = mode == 0 ? 0x80000000u : mode == 1 ? 0x40000000u : 0xc0000000u;
    const uint32_t h = open_file(name, (style & 0x1000u) ? 0xc0000000u : access, (style & 0x1000u) ? 2 : 3);
    if (h == kInvalidHandle) wr16(info + 2, 2);
    else if (style & 0x4000u) close_handle(h);
    return h;
}


uint32_t Win::k32_lopen(Machine&, abi::x86::VmRegs& r) {
    const uint32_t mode = arg(r, 1) & 3u;
    return open_file(read_cstr(arg(r, 0)), mode == 0 ? 0x80000000u : mode == 1 ? 0x40000000u : 0xc0000000u, 3);
}
uint32_t Win::k32_lcreat(Machine&, abi::x86::VmRegs& r) {
    return open_file(read_cstr(arg(r, 0)), 0xc0000000u, 2);
}
uint32_t Win::k32_lclose(Machine&, abi::x86::VmRegs& r) {
    return close_handle(arg(r, 0)) ? 0u : kInvalidHandle;
}
uint32_t Win::k32_llseek(Machine&, abi::x86::VmRegs& r) {
    auto* h = get_handle(arg(r, 0), HandleKind::kFile);
    const uint32_t origin = arg(r, 2);
    if (!h || h->fd < 0 || origin > 2u) return kInvalidHandle;
    const int whence = origin == 0u ? SEEK_SET : (origin == 1u ? SEEK_CUR : SEEK_END);
    const off_t pos = ::lseek(h->fd, static_cast<int32_t>(arg(r, 1)), whence);
    return pos < 0 ? kInvalidHandle : static_cast<uint32_t>(pos);
}
// Synchronous Win32 disk reads run to EOF or the requested byte count.
// A host filesystem may return one transport chunk at a time.
static ssize_t read_disk(int fd, uint8_t* dst, uint32_t bytes) {
    uint32_t done = 0;
    while (done < bytes) {
        const ssize_t n = ::read(fd, dst + done, bytes - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (!n) break;
        done += static_cast<uint32_t>(n);
    }
    return done;
}

uint32_t Win::k32_hread(Machine&, abi::x86::VmRegs& r) {
    auto* h = get_handle(arg(r, 0), HandleKind::kFile);
    if (!h || h->fd < 0) return kInvalidHandle;
    const uint32_t n = arg(r, 2);
    if (!n) return 0u;
    auto* dst = gptr(arg(r, 1), n);
    return dst ? static_cast<uint32_t>(read_disk(h->fd, dst, n)) : kInvalidHandle;
}
uint32_t Win::k32_hwrite(Machine& m, abi::x86::VmRegs& r) {
    auto* h = get_handle(arg(r, 0), HandleKind::kFile);
    if (!h || h->fd < 0) return kInvalidHandle;
    const uint32_t n = arg(r, 2);
    if (!n) return k32_set_end_of_file(m, r) ? 0u : kInvalidHandle;
    auto* src = gptr(arg(r, 1), n);
    return src ? static_cast<uint32_t>(::write(h->fd, src, n)) : kInvalidHandle;
}

uint32_t Win::open_file(const std::string& wpath, uint32_t access, uint32_t disp) {
    int flags = O_RDONLY;
    const bool rd = (access & 0x80000000u) != 0 || (access & 0x10000000u) != 0;
    const bool wr = (access & 0x40000000u) != 0 || (access & 0x10000000u) != 0;
    if (rd && wr) flags = O_RDWR;
    else if (wr) flags = O_WRONLY;
    bool create_or_trunc = false;
    switch (disp) {
    case 1u: flags |= O_CREAT | O_EXCL; create_or_trunc = true; break; // CREATE_NEW
    case 2u: flags |= O_CREAT | O_TRUNC; create_or_trunc = true; break; // CREATE_ALWAYS
    case 3u: break; // OPEN_EXISTING
    case 4u: flags |= O_CREAT; create_or_trunc = true; break; // OPEN_ALWAYS
    case 5u: flags |= O_TRUNC; create_or_trunc = true; break; // TRUNCATE_EXISTING
    default: break;
    }
    const bool write_intent = wr || create_or_trunc;
    bool is_ro = false;
    bool is_dir = false;
    const int fd = win_open(wpath, flags, 0644, write_intent, &is_ro, &is_dir);
    if (fd < 0) {
        const int err = errno;
        if (is_dir || (write_intent && is_ro)) set_last_error(5u /* ERROR_ACCESS_DENIED */);
        else if (disp == 1u && err == EEXIST) set_last_error(80u /* ERROR_FILE_EXISTS */);
        else set_last_error(kErrFileNotFound);
        return kInvalidHandle;
    }
    HandleObj o;
    o.kind = HandleKind::kFile;
    o.fd = fd;
    o.flag1 = is_ro || !wr; // read-only handle flag
    o.str0 = wpath;
    const uint32_t h = alloc_handle(std::move(o));
    if (!h) {
        ::close(fd);
        set_last_error(4u /* ERROR_TOO_MANY_OPEN_FILES */);
        return kInvalidHandle;
    }
    set_last_error(0);
    return h;
}

uint32_t Win::k32_read_file(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = arg(regs, 0), buf_va = arg(regs, 1), want = arg(regs, 2), out_va = arg(regs, 3);
    if (out_va) wr32(out_va, 0);
    uint8_t* dst = want ? gptr(buf_va, want) : nullptr;
    if (want && !dst) return 0;
    int fd = -1;
    if (h == 0xFFFFFFF6u /* STD_INPUT_HANDLE */) fd = 0;
    else if (HandleObj* o = get_handle(h, HandleKind::kFile)) fd = o->fd;
    if (fd < 0) return 0;
    const ssize_t n = !want ? 0 : fd == 0 ? ::read(fd, dst, want) : read_disk(fd, dst, want);
    if (n < 0) return 0;
    if (out_va) wr32(out_va, static_cast<uint32_t>(n));
    return 1u;
}

uint32_t Win::k32_write_file(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = arg(regs, 0), buf_va = arg(regs, 1), want = arg(regs, 2), out_va = arg(regs, 3);
    if (out_va) wr32(out_va, 0);
    const uint8_t* src = want ? gptr(buf_va, want) : nullptr;
    if (want && !src) return 0;
    int fd = -1;
    if (h == 0xFFFFFFF5u /* STD_OUTPUT_HANDLE */) fd = 1;
    else if (h == 0xFFFFFFF4u /* STD_ERROR_HANDLE */) fd = 2;
    else if (HandleObj* o = get_handle(h, HandleKind::kFile)) fd = o->fd;
    if (fd < 0) return 0;
    const ssize_t n = want ? ::write(fd, src, want) : 0;
    if (n < 0) return 0;
    if (out_va) wr32(out_va, static_cast<uint32_t>(n));
    return 1u;
}

uint32_t Win::k32_set_file_pointer(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kFile);
    if (!o || o->fd < 0) {
        set_last_error(6u /* ERROR_INVALID_HANDLE */);
        return 0xFFFFFFFFu;
    }
    const uint32_t lo = arg(regs, 1);
    const uint32_t hi_va = arg(regs, 2);
    const uint32_t method = arg(regs, 3);
    int64_t dist = 0;
    if (hi_va && gptr(hi_va, 4u)) {
        const int32_t hi = static_cast<int32_t>(rd32(hi_va));
        dist = (static_cast<int64_t>(hi) << 32) | static_cast<uint64_t>(lo);
    } else {
        dist = static_cast<int64_t>(static_cast<int32_t>(lo));
    }
    const int whence = method == 1u ? SEEK_CUR : (method == 2u ? SEEK_END : SEEK_SET);
    const off_t pos = ::lseek(o->fd, static_cast<off_t>(dist), whence);
    if (pos < 0) {
        set_last_error(131u /* ERROR_NEGATIVE_SEEK */);
        return 0xFFFFFFFFu;
    }
    if (hi_va && gptr(hi_va, 4u)) wr32(hi_va, static_cast<uint32_t>(static_cast<uint64_t>(pos) >> 32));
    set_last_error(0u);
    return static_cast<uint32_t>(pos);
}

uint32_t Win::k32_get_file_size(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kFile);
    if (!o || o->fd < 0) return 0xFFFFFFFFu;
    struct stat st{};
    if (::fstat(o->fd, &st) != 0) return 0xFFFFFFFFu;
    if (const uint32_t hi = arg(regs, 1)) wr32(hi, static_cast<uint32_t>(static_cast<uint64_t>(st.st_size) >> 32));
    return static_cast<uint32_t>(st.st_size);
}

uint32_t Win::k32_get_file_type(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = arg(regs, 0);
    if (h == 0xFFFFFFF6u || h == 0xFFFFFFF5u || h == 0xFFFFFFF4u) return 2u; // FILE_TYPE_CHAR
    return get_handle(h, HandleKind::kFile) ? 1u : 0u; // FILE_TYPE_DISK
}

uint32_t Win::k32_flush_file_buffers(Machine&, abi::x86::VmRegs&) { return 1u; }

uint32_t Win::k32_delete_file_a(Machine&, abi::x86::VmRegs& regs) {
    bool is_ro = false;
    if (win_unlink(read_cstr(arg(regs, 0)), &is_ro)) {
        set_last_error(0u);
        return 1u;
    }
    set_last_error(is_ro ? 5u /* ERROR_ACCESS_DENIED */ : kErrFileNotFound);
    return 0u;
}

uint32_t Win::k32_create_directory_a(Machine&, abi::x86::VmRegs& regs) {
    uint32_t err = 3u;
    if (win_mkdir(read_cstr(arg(regs, 0)), &err)) {
        set_last_error(0u);
        return 1u;
    }
    set_last_error(err);
    return 0u;
}

uint32_t Win::k32_get_file_attributes_a(Machine&, abi::x86::VmRegs& regs) {
    struct stat st{};
    bool is_ro = false;
    if (!win_stat(read_cstr(arg(regs, 0)), st, &is_ro)) {
        set_last_error(kErrFileNotFound);
        return 0xFFFFFFFFu;
    }
    uint32_t attrs = S_ISDIR(st.st_mode) ? 0x10u : 0x20u;
    if (is_ro) attrs |= 0x01u; // FILE_ATTRIBUTE_READONLY
    return attrs;
}

uint32_t Win::k32_get_current_directory_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t cap = arg(regs, 0);
    const uint32_t buf = arg(regs, 1);
    const uint32_t need = static_cast<uint32_t>(_win_cwd.size() + 1u);
    if (!buf || cap < need) return need;
    return write_cstr(buf, cap, _win_cwd);
}

uint32_t Win::k32_set_current_directory_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string wpath = read_cstr(arg(regs, 0));
    const ResolvedPath rp = resolve_win_path(wpath);
    struct stat st{};
    if (!rp.valid || !win_stat(wpath, st) || !S_ISDIR(st.st_mode)) {
        set_last_error(3u /* ERROR_PATH_NOT_FOUND */);
        return 0u;
    }
    _cur_drive = rp.drive;
    _win_cwd.clear();
    _win_cwd.push_back(rp.drive);
    _win_cwd.push_back(':');
    _win_cwd.push_back('\\');
    for (size_t i = 0; i < rp.comps.size(); ++i) {
        if (i > 0) _win_cwd.push_back('\\');
        _win_cwd += rp.comps[i];
    }
    const std::string hp = translate_path(wpath);
    if (!hp.empty()) _cwd = hp;
    set_last_error(0u);
    return 1u;
}

uint32_t Win::k32_find_first_file_a(Machine&, abi::x86::VmRegs& regs) {
    std::string wp = read_cstr(arg(regs, 0));
    const uint32_t data_va = arg(regs, 1);
    for (char& c : wp) if (c == '\\') c = '/';
    const size_t sl = wp.find_last_of('/');
    std::string dir_win;
    std::string pat;
    if (sl == std::string::npos) {
        if (wp.size() >= 2 && wp[1] == ':') {
            dir_win = wp.substr(0, 2);
            pat = wp.substr(2);
        } else {
            dir_win = _win_cwd;
            pat = wp;
        }
    } else {
        dir_win = (sl == 0) ? "/" : wp.substr(0, sl);
        if (dir_win.size() == 2 && dir_win[1] == ':') dir_win.push_back('/');
        pat = wp.substr(sl + 1u);
    }
    auto fs = std::make_unique<FindState>();
    if (!win_find_entries(dir_win, pat, *fs)) {
        set_last_error(kErrFileNotFound);
        return kInvalidHandle;
    }
    fill_find_data_a(*this, data_va, fs->entries[0]);
    fs->pos = 1u;
    HandleObj o;
    o.kind = HandleKind::kFind;
    o.find = std::move(fs);
    const uint32_t h = alloc_handle(std::move(o));
    if (!h) {
        set_last_error(4u);
        return kInvalidHandle;
    }
    return h;
}

uint32_t Win::k32_find_next_file_a(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kFind);
    if (!o || !o->find || o->find->pos >= o->find->entries.size()) {
        set_last_error(kErrNoMoreFiles);
        return 0;
    }
    fill_find_data_a(*this, arg(regs, 1), o->find->entries[o->find->pos++]);
    return 1u;
}

uint32_t Win::k32_find_close(Machine&, abi::x86::VmRegs& regs) {
    return close_handle(arg(regs, 0)) ? 1u : 0u;
}

uint32_t Win::k32_create_file_mapping_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hfile = arg(regs, 0);
    const uint32_t prot = arg(regs, 2) & 0xFFu;
    const uint32_t max_lo = arg(regs, 4);
    HandleObj o;
    o.kind = HandleKind::kMapping;
    o.aux0 = hfile;
    o.aux1 = max_lo;
    o.flag0 = (prot == 0x04u /* PAGE_READWRITE */ || prot == 0x40u /* PAGE_EXECUTE_READWRITE */);
    int nfd = -1;
    if (hfile != kInvalidHandle) {
        HandleObj* f = get_handle(hfile, HandleKind::kFile);
        if (!f || f->fd < 0) {
            set_last_error(6u /* ERROR_INVALID_HANDLE */);
            return 0u;
        }
        nfd = ::dup(f->fd);
        if (nfd < 0) {
            set_last_error(4u /* ERROR_TOO_MANY_OPEN_FILES */);
            return 0u;
        }
        (void)::fcntl(nfd, F_SETFD, FD_CLOEXEC);
        o.fd = nfd;
        o.flag1 = f->flag1; // read-only flag
        if (f->flag1) o.flag0 = false; // read-only file cannot produce writable mapping
        struct stat st{};
        if (::fstat(nfd, &st) == 0 && o.aux1 == 0) o.aux1 = static_cast<uint32_t>(st.st_size);
    }
    if (o.aux1 == 0) o.aux1 = 4096u;
    const uint32_t h = alloc_handle(std::move(o));
    if (!h && nfd >= 0) ::close(nfd);
    return h;
}

uint32_t Win::k32_map_view_of_file(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* m = get_handle(arg(regs, 0), HandleKind::kMapping);
    if (!m) return 0;
    const uint32_t desired = arg(regs, 1);
    const uint64_t off = (static_cast<uint64_t>(arg(regs, 2)) << 32) | arg(regs, 3);
    uint64_t bytes64 = arg(regs, 4);
    if (bytes64 == 0) {
        bytes64 = (m->aux1 > off) ? (static_cast<uint64_t>(m->aux1) - off) : 4096ull;
    }
    if (bytes64 == 0 || bytes64 > _arena_size || bytes64 > 0xFFFFF000ull) {
        set_last_error(8u);
        return 0;
    }
    const uint32_t bytes = static_cast<uint32_t>(bytes64);
    const uint32_t va = vm_alloc(0, bytes, 4096u);
    if (!va) return 0;
    uint8_t* dst = gptr(va, bytes);
    if (!dst) {
        (void)vm_free(va);
        return 0;
    }
    bool writable = m->flag0 && !m->flag1 && ((desired & 0x0002u /* FILE_MAP_WRITE */) != 0 || desired == 0x000F001Fu);
    int view_fd = -1;
    if (m->fd >= 0) {
        view_fd = ::dup(m->fd);
        if (view_fd < 0) {
            (void)vm_free(va);
            set_last_error(4u);
            return 0;
        }
        (void)::fcntl(view_fd, F_SETFD, FD_CLOEXEC);
        const off_t saved = ::lseek(view_fd, 0, SEEK_CUR);
        if (::lseek(view_fd, static_cast<off_t>(off), SEEK_SET) >= 0) {
            size_t got = 0;
            while (got < bytes) {
                const ssize_t n = ::read(view_fd, dst + got, bytes - got);
                if (n <= 0) break;
                got += static_cast<size_t>(n);
            }
        }
        if (saved >= 0) (void)::lseek(view_fd, saved, SEEK_SET);
    }
    _mapped_views.push_back({va, bytes, view_fd, off, writable});
    return va;
}

uint32_t Win::k32_unmap_view_of_file(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    for (size_t i = 0; i < _mapped_views.size(); ++i) {
        if (_mapped_views[i].va == va) {
            const MappedView mv = _mapped_views[i];
            _mapped_views.erase(_mapped_views.begin() + static_cast<ptrdiff_t>(i));
            if (mv.writable && mv.fd >= 0) {
                if (const uint8_t* src = gptr(mv.va, mv.size)) {
                    const off_t saved = ::lseek(mv.fd, 0, SEEK_CUR);
                    if (::lseek(mv.fd, static_cast<off_t>(mv.offset), SEEK_SET) >= 0) {
                        size_t put = 0;
                        while (put < mv.size) {
                            const ssize_t n = ::write(mv.fd, src + put, mv.size - put);
                            if (n <= 0) break;
                            put += static_cast<size_t>(n);
                        }
                    }
                    if (saved >= 0) (void)::lseek(mv.fd, saved, SEEK_SET);
                }
            }
            if (mv.fd >= 0) ::close(mv.fd);
            break;
        }
    }
    (void)vm_free(va);
    return 1u;
}

uint32_t Win::k32_close_handle(Machine&, abi::x86::VmRegs& regs) {
    return close_handle(arg(regs, 0)) ? 1u : 0u;
}

uint32_t Win::k32_get_std_handle(Machine&, abi::x86::VmRegs& regs) { return arg(regs, 0); }

uint32_t Win::k32_write_console_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t buf_va = arg(regs, 1), count = arg(regs, 2), out_va = arg(regs, 3);
    const uint8_t* src = count ? gptr(buf_va, count) : nullptr;
    if (src) (void)::write(1, src, count);
    if (out_va) wr32(out_va, count);
    return 1u;
}

uint32_t Win::k32_get_module_handle_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t name_va = arg(regs, 0);
    if (!name_va) return _main_hmodule;
    Module* m = find_module_by_name(to_lower(read_cstr(name_va)));
    if (!m) { set_last_error(kErrModNotFound); return 0; }
    return m->base;
}

uint32_t Win::k32_get_module_filename_a(Machine&, abi::x86::VmRegs& regs) {
    Module* m = find_module_by_handle(arg(regs, 0));
    if (!m) return write_cstr(arg(regs, 1), arg(regs, 2), "C:\\app.exe");
    return write_cstr(arg(regs, 1), arg(regs, 2), module_path(m->host_path, m->name));
}

std::string Win::module_path(const std::string& path, const std::string& name) const {
    // Reverse-map host_path against mapped Windows drives (longest prefix, preferring non-C: on tie)
    if (!path.empty()) {
        int best_d = -1;
        size_t best_len = 0;
        for (int d = 0; d < 26; ++d) {
            const std::string& hd = _drives[d].host_dir;
            if (hd.empty()) continue;
            const bool match = (hd == "/")
                ? (path[0] == '/')
                : (path.size() >= hd.size() && path.compare(0, hd.size(), hd) == 0 &&
                   (path.size() == hd.size() || path[hd.size()] == '/'));
            if (!match) continue;
            if (best_d < 0 || hd.size() > best_len || (hd.size() == best_len && d != 'C' - 'A')) {
                best_d = d;
                best_len = hd.size();
            }
        }
        if (best_d >= 0) {
            const std::string& hd = _drives[best_d].host_dir;
            std::string rel = (hd == "/") ? path : path.substr(hd.size());
            for (char& c : rel) if (c == '/') c = '\\';
            if (rel.empty() || rel[0] != '\\') rel.insert(rel.begin(), '\\');
            std::string wp;
            wp.push_back(static_cast<char>('A' + best_d));
            wp.push_back(':');
            wp += rel;
            return wp;
        }
    }
    return "C:\\" + name;
}

uint32_t Win::k32_load_library_a(Machine&, abi::x86::VmRegs& regs) {
    std::string raw = read_cstr(arg(regs, 0));
    if (raw.empty()) return 0;
    std::string base = raw;
    for (char& c : base) if (c == '\\') c = '/';
    const size_t sl = base.find_last_of('/');
    std::string bname = to_lower(sl == std::string::npos ? base : base.substr(sl + 1u));
    if (bname.empty()) return 0;
    if (bname.find('.') == std::string::npos) {
        bname += ".dll";
        raw += ".dll";
    }
    if (Module* m = find_module_by_name(bname)) {
        ++m->ref_count;
        return m->base;
    }
    int dfd = -1;
    std::string hpath;
    if (sl == std::string::npos && _exe_dir_fd >= 0 && bname != "." && bname != "..") {
        // Windows LoadLibrary search order: application directory first (case-insensitive, no symlinks)
#if defined(__linux__)
        const int dupfd = ::dup(_exe_dir_fd);
        if (dupfd >= 0) (void)::fcntl(dupfd, F_SETFD, FD_CLOEXEC);
        DIR* d = dupfd >= 0 ? ::fdopendir(dupfd) : nullptr;
        if (!d && dupfd >= 0) ::close(dupfd);
#else
        DIR* d = ::opendir(_exe_dir.c_str());
#endif
        if (d) {
            while (dirent* e = ::readdir(d)) {
                if (to_lower(e->d_name) == bname) {
                    dfd = ::openat(_exe_dir_fd, e->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                    if (dfd >= 0) hpath = _exe_dir + "/" + e->d_name;
                    break;
                }
            }
            ::closedir(d);
        }
    }
    if (dfd < 0) {
        dfd = win_open(raw, O_RDONLY, 0, false);
        if (dfd >= 0) hpath = translate_path(raw);
    }
    if (dfd < 0) {
        set_last_error(kErrModNotFound);
        return 0;
    }
    std::vector<uint32_t> init_dlls;
    const uint32_t hmod = load_pe_module_fd(dfd, hpath, bname, false, &init_dlls);
    if (!hmod) {
        set_last_error(kErrModNotFound);
        return 0;
    }
    // Schedule DllMain(DLL_PROCESS_ATTACH) callbacks before returning hmod to caller!
    regs.rax = hmod;
    for (size_t i = init_dlls.size(); i-- > 0;) {
        Module* dm = find_module_by_handle(init_dlls[i]);
        if (dm && dm->entry_va && !dm->dll_main_done) {
            dm->dll_main_done = true;
            const uint32_t args[3] = {dm->base, 1u, 0u};
            invoke_callback(regs, dm->entry_va, args, 3u, true);
        }
    }
    return hmod;
}

uint32_t Win::k32_free_library(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = arg(regs, 0);
    Module* m = h ? find_module_by_handle(h) : nullptr;
    if (!m || !m->ref_count) {
        set_last_error(6u /* ERROR_INVALID_HANDLE */);
        return 0;
    }
    // Keep mapped images resident while callbacks or imported functions may still point into them.
    --m->ref_count;
    return 1;
}

uint32_t Win::k32_get_proc_address(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hmod = arg(regs, 0), proc = arg(regs, 1);
    uint32_t addr = 0;
    if (proc < 0x10000u) addr = get_proc_address(hmod, "", static_cast<uint16_t>(proc));
    else addr = get_proc_address(hmod, read_cstr(proc), 0);
    if (!addr) set_last_error(kErrProcNotFound);
    return addr;
}

uint32_t Win::k32_get_command_line_w(Machine&, abi::x86::VmRegs&) { return _cmdline_va + 2048u; }
uint32_t Win::k32_get_command_line_a(Machine&, abi::x86::VmRegs&) { return _cmdline_va; }
uint32_t Win::k32_get_env_strings_a(Machine&, abi::x86::VmRegs&) { return _env_va; }
uint32_t Win::k32_free_env_strings_a(Machine&, abi::x86::VmRegs&) { return 1u; }

uint32_t Win::k32_get_startup_info_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if (uint8_t* p = gptr(va, 68u)) {
        memset(p, 0, 68u);
        wr32(va + 0u, 68u);
        wr32(va + 44u, 1u /* STARTF_USESHOWWINDOW */);
        wr16(va + 48u, 1u /* SW_SHOWNORMAL */);
    }
    return 0;
}

uint32_t Win::k32_get_process_version(Machine& m, abi::x86::VmRegs& r) {
    if (arg(r, 0) && arg(r, 0) != k32_get_current_process_id(m, r)) return 0;
    const uint32_t opt = _main_hmodule + rd32(_main_hmodule + 60) + 24;
    return (static_cast<uint32_t>(rd16(opt + 48)) << 16) | rd16(opt + 50);
}

uint32_t Win::k32_get_version(Machine&, abi::x86::VmRegs&) {
    // Windows 98 SE (4.10 build 2222, high bit set = Win9x)
    return 0xC0000A04u;
}

uint32_t Win::k32_get_version_ex_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if (!va || !gptr(va, 148u)) return 0;
    wr32(va + 4u, 4u);     // dwMajorVersion = 4
    wr32(va + 8u, 10u);    // dwMinorVersion = 10 (Win98)
    wr32(va + 12u, 2222u); // dwBuildNumber
    wr32(va + 16u, 1u);    // VER_PLATFORM_WIN32_WINDOWS
    write_cstr(va + 20u, 128u, " A ");
    return 1u;
}

uint32_t Win::k32_get_tick_count(Machine&, abi::x86::VmRegs&) { return tick_ms(); }

uint32_t Win::k32_qpc(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    const uint64_t v = qpc_now();
    wr32(va, static_cast<uint32_t>(v));
    wr32(va + 4u, static_cast<uint32_t>(v >> 32));
    return 1u;
}

uint32_t Win::k32_qpf(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    wr32(va, 1'000'000u);
    wr32(va + 4u, 0u);
    return 1u;
}

void Win::sleep_pumped(uint32_t ms) {
    if (ms == 0u) return;
    const uint64_t end_us = qpc_now() + static_cast<uint64_t>(ms) * 1000ull;
    for (;;) {
        const uint64_t now_us = qpc_now();
        if (now_us >= end_us || _quit_posted) break;
        const uint64_t rem_ms = (end_us - now_us + 999ull) / 1000ull;
        const int slice = static_cast<int>(rem_ms > 25ull ? 25ull : rem_ms);
        poll(nullptr, 0, slice);
        pump_window_events();
        mix_dsound_audio();
        if (_dd_present_dirty) present_ddraw_primary();
    }
}

uint32_t Win::k32_sleep(Machine& machine, abi::x86::VmRegs& regs) {
    const uint32_t ms = arg(regs, 0);
    pump_window_events();
    mix_dsound_audio();
    if (_dd_present_dirty) present_ddraw_primary();
    if (_threads.size() > 1u) {
        regs.rax = 0;
        if (ms > 0) _threads[_cur_thread].sleep_until_ns = qpc_now() * 1000ull + static_cast<uint64_t>(ms) * 1'000'000ull;
        (void)yield_thread(machine, regs, ms > 0);
        return 0;
    }
    if (ms > 0) sleep_pumped(ms);
    return 0;
}

uint32_t Win::k32_get_system_time(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if (uint8_t* p = gptr(va, 16u)) {
        memset(p, 0, 16u);
        timespec ts{};
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
            tm t{};
            if (gmtime_r(&ts.tv_sec, &t)) {
                write_systime_from_tm(*this, va, t, static_cast<uint16_t>(ts.tv_nsec / 1'000'000L));
                return 0;
            }
        }
        wr16(va + 0u, 1998u); wr16(va + 2u, 3u); wr16(va + 6u, 31u);
    }
    return 0;
}

uint32_t Win::k32_get_local_time(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if (uint8_t* p = gptr(va, 16u)) {
        memset(p, 0, 16u);
        timespec ts{};
        if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
            tm t{};
            if (localtime_r(&ts.tv_sec, &t)) {
                write_systime_from_tm(*this, va, t, static_cast<uint16_t>(ts.tv_nsec / 1'000'000L));
                return 0;
            }
        }
        wr16(va + 0u, 1998u); wr16(va + 2u, 3u); wr16(va + 6u, 31u);
    }
    return 0;
}
uint32_t Win::k32_get_current_process(Machine&, abi::x86::VmRegs&) { return 0xFFFFFFFFu; }
uint32_t Win::k32_get_current_process_id(Machine&, abi::x86::VmRegs&) { return 1000u; }
uint32_t Win::k32_get_current_thread(Machine&, abi::x86::VmRegs&) { return 0xFFFFFFFEu; }
uint32_t Win::k32_get_current_thread_id(Machine&, abi::x86::VmRegs&) {
    return _cur_thread < _threads.size() ? _threads[_cur_thread].tid : 1001u;
}

uint32_t Win::k32_tls_alloc(Machine&, abi::x86::VmRegs&) {
    constexpr size_t kMaxTls = 1088u;
    auto zero_slot_all = [&](size_t idx) {
        if (_tls_vals.size() <= idx) _tls_vals.resize(idx + 1u, 0u);
        _tls_vals[idx] = 0u;
        for (size_t t = 0; t < _threads.size(); ++t) {
            if (t == _cur_thread) continue;
            if (_threads[t].tls_vals.size() <= idx) _threads[t].tls_vals.resize(idx + 1u, 0u);
            _threads[t].tls_vals[idx] = 0u;
        }
    };
    for (size_t i = 0; i < _tls_used.size(); ++i) {
        if (!_tls_used[i]) {
            _tls_used[i] = true;
            zero_slot_all(i);
            return static_cast<uint32_t>(i);
        }
    }
    if (_tls_used.size() >= kMaxTls) {
        set_last_error(8u /* ERROR_NOT_ENOUGH_MEMORY */);
        return 0xFFFFFFFFu; // TLS_OUT_OF_INDEXES
    }
    const uint32_t idx = static_cast<uint32_t>(_tls_used.size());
    _tls_used.push_back(true);
    zero_slot_all(idx);
    return idx;
}

uint32_t Win::k32_tls_free(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t idx = arg(regs, 0);
    if (idx < _tls_used.size() && _tls_used[idx]) {
        _tls_used[idx] = false;
        if (idx < _tls_vals.size()) _tls_vals[idx] = 0u;
        for (size_t t = 0; t < _threads.size(); ++t) {
            if (t != _cur_thread && idx < _threads[t].tls_vals.size()) _threads[t].tls_vals[idx] = 0u;
        }
        return 1u;
    }
    set_last_error(kErrInvalidParam);
    return 0u;
}

uint32_t Win::k32_tls_get_value(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t idx = arg(regs, 0);
    if (idx >= _tls_used.size() || !_tls_used[idx]) {
        set_last_error(kErrInvalidParam);
        return 0u;
    }
    set_last_error(0u);
    return idx < _tls_vals.size() ? _tls_vals[idx] : 0u;
}

uint32_t Win::k32_tls_set_value(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t idx = arg(regs, 0);
    if (idx >= _tls_used.size() || !_tls_used[idx]) {
        set_last_error(kErrInvalidParam);
        return 0u;
    }
    if (idx >= _tls_vals.size()) _tls_vals.resize(idx + 1u, 0u);
    _tls_vals[idx] = arg(regs, 1);
    return 1u;
}

uint32_t Win::k32_init_cs(Machine&, abi::x86::VmRegs& regs) {
    if (uint8_t* p = gptr(arg(regs, 0), 24u)) memset(p, 0, 24u);
    return 0;
}
uint32_t Win::k32_enter_cs(Machine& machine, abi::x86::VmRegs& regs) {
    const uint32_t cs = arg(regs, 0);
    if (!cs || !gptr(cs, 24u) || _cur_thread >= _threads.size()) return 0;
    const uint32_t tid = _threads[_cur_thread].tid;
    const uint32_t owner = rd32(cs + 12u);
    if (owner == 0u || owner == tid) {
        wr32(cs + 12u, tid);
        wr32(cs + 8u, rd32(cs + 8u) + 1u);
        return 0;
    }
    regs.rax = 0u;
    _threads[_cur_thread].wait_cs = cs;
    (void)yield_thread(machine, regs, true);
    return 0;
}
uint32_t Win::k32_leave_cs(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t cs = arg(regs, 0);
    if (!cs || !gptr(cs, 24u)) return 0;
    const uint32_t cnt = rd32(cs + 8u);
    if (cnt > 1u) {
        wr32(cs + 8u, cnt - 1u);
    } else {
        wr32(cs + 8u, 0u);
        wr32(cs + 12u, 0u);
    }
    return 0;
}
uint32_t Win::k32_noop_cs(Machine&, abi::x86::VmRegs&) { return 0; }

uint32_t Win::k32_create_event_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t name_va = arg(regs, 3);
    const std::string name = name_va ? to_lower(read_cstr(name_va)) : "";
    if (!name.empty()) {
        for (size_t i = 1; i < _handles.size(); ++i) {
            if (_handles[i].kind == HandleKind::kEvent && _handles[i].str0 == name) {
                set_last_error(183u /* ERROR_ALREADY_EXISTS */);
                return static_cast<uint32_t>((i << 2) + 0x100u);
            }
        }
    }
    HandleObj o;
    o.kind = HandleKind::kEvent;
    o.flag0 = arg(regs, 1) != 0; // manual reset
    o.flag1 = arg(regs, 2) != 0; // initial state
    o.str0 = name;
    set_last_error(0u);
    return alloc_handle(std::move(o));
}
uint32_t Win::k32_set_event(Machine&, abi::x86::VmRegs& regs) {
    if (HandleObj* o = get_handle(arg(regs, 0), HandleKind::kEvent)) { o->flag1 = true; return 1u; }
    return 0;
}
uint32_t Win::k32_reset_event(Machine&, abi::x86::VmRegs& regs) {
    if (HandleObj* o = get_handle(arg(regs, 0), HandleKind::kEvent)) { o->flag1 = false; return 1u; }
    return 0;
}
uint32_t Win::k32_create_mutex_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t name_va = arg(regs, 2);
    const std::string name = name_va ? to_lower(read_cstr(name_va)) : "";
    if (!name.empty()) {
        for (size_t i = 1; i < _handles.size(); ++i) {
            if (_handles[i].kind == HandleKind::kMutex && _handles[i].str0 == name) {
                set_last_error(183u /* ERROR_ALREADY_EXISTS */);
                return static_cast<uint32_t>((i << 2) + 0x100u);
            }
        }
    }
    HandleObj o; o.kind = HandleKind::kMutex; o.flag0 = true; o.str0 = name;
    set_last_error(0u);
    return alloc_handle(std::move(o));
}
uint32_t Win::k32_release_mutex(Machine&, abi::x86::VmRegs&) { return 1u; }

uint32_t Win::k32_wait_single(Machine& machine, abi::x86::VmRegs& regs) {
    const uint32_t hval = arg(regs, 0);
    const uint32_t ms = arg(regs, 1);
    HandleObj* h = get_handle(hval);
    if (!h) return 0u;
    if (h->kind == HandleKind::kThread) {
        const size_t ti = h->aux0;
        if (ti < _threads.size() && !_threads[ti].exited) {
            if (ms == 0) return 0x00000102u; // WAIT_TIMEOUT
            regs.rax = 0u;
            _threads[_cur_thread].wait_handle = hval;
            _threads[_cur_thread].wait_deadline_ns = (ms == 0xFFFFFFFFu) ? 0ull : (qpc_now() * 1000ull + static_cast<uint64_t>(ms) * 1'000'000ull);
            if (yield_thread(machine, regs, true)) return 0u;
            return static_cast<uint32_t>(regs.rax);
        }
        return 0u;
    }
    if (h->kind == HandleKind::kSemaphore) {
        if (h->aux0 > 0u) {
            --h->aux0;
            return 0u;
        }
        if (ms == 0) return 0x00000102u; // WAIT_TIMEOUT
        if (_threads.size() > 1u) {
            regs.rax = 0u;
            _threads[_cur_thread].wait_handle = hval;
            _threads[_cur_thread].wait_deadline_ns = (ms == 0xFFFFFFFFu) ? 0ull : (qpc_now() * 1000ull + static_cast<uint64_t>(ms) * 1'000'000ull);
            if (yield_thread(machine, regs, true)) return 0u;
            return static_cast<uint32_t>(regs.rax);
        }
        if (ms != 0xFFFFFFFFu) {
            sleep_pumped(ms);
            return 0x00000102u;
        }
        return 0u;
    }
    if (h->kind == HandleKind::kEvent) {
        if (h->flag1) {
            if (!h->flag0) h->flag1 = false;
            return 0u;
        }
        if (ms == 0) return 0x00000102u; // WAIT_TIMEOUT
        if (_threads.size() > 1u) {
            regs.rax = 0u;
            _threads[_cur_thread].wait_handle = hval;
            _threads[_cur_thread].wait_deadline_ns = (ms == 0xFFFFFFFFu) ? 0ull : (qpc_now() * 1000ull + static_cast<uint64_t>(ms) * 1'000'000ull);
            if (yield_thread(machine, regs, true)) return 0u;
            return static_cast<uint32_t>(regs.rax);
        }
        if (ms != 0xFFFFFFFFu) {
            sleep_pumped(ms);
            return 0x00000102u; // WAIT_TIMEOUT
        }
    }
    return 0u; /* WAIT_OBJECT_0 */
}

uint32_t Win::k32_interlocked_inc(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    const uint32_t v = rd32(va) + 1u;
    wr32(va, v);
    return v;
}
uint32_t Win::k32_interlocked_dec(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    const uint32_t v = rd32(va) - 1u;
    wr32(va, v);
    return v;
}
uint32_t Win::k32_interlocked_xchg(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0), nv = arg(regs, 1), old = rd32(va);
    wr32(va, nv);
    return old;
}

uint32_t Win::k32_get_acp(Machine&, abi::x86::VmRegs&) { return 1252u; }

uint32_t Win::k32_mb_to_wc(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t src_va = arg(regs, 2), src_len_raw = arg(regs, 3), dst_va = arg(regs, 4), dst_cap = arg(regs, 5);
    std::string s;
    if (static_cast<int32_t>(src_len_raw) < 0) {
        if (!src_va) { set_last_error(kErrInvalidParam); return 0; }
        s = read_cstr(src_va, 65536u);
        s.push_back('\0');
    } else {
        const uint32_t slen = src_len_raw > 65536u ? 65536u : src_len_raw;
        if (slen > 0) {
            const uint8_t* sp = gptr(src_va, slen);
            if (!sp) { set_last_error(kErrInvalidParam); return 0; }
            s.assign(reinterpret_cast<const char*>(sp), slen);
        }
    }
    if (dst_cap == 0) return static_cast<uint32_t>(s.size());
    const uint32_t n = s.size() < dst_cap ? static_cast<uint32_t>(s.size()) : dst_cap;
    if (!gptr(dst_va, n * 2u)) { set_last_error(kErrInvalidParam); return 0; }
    for (uint32_t i = 0; i < n; ++i) wr16(dst_va + i * 2u, static_cast<uint8_t>(s[i]));
    return n;
}

uint32_t Win::k32_wc_to_mb(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t src_va = arg(regs, 2), src_len_raw = arg(regs, 3), dst_va = arg(regs, 4), dst_cap = arg(regs, 5);
    std::string s;
    if (static_cast<int32_t>(src_len_raw) < 0) {
        if (!src_va) { set_last_error(kErrInvalidParam); return 0; }
        s = read_wstr_ascii(src_va, 65536u);
        s.push_back('\0');
    } else {
        const uint32_t slen = src_len_raw > 65536u ? 65536u : src_len_raw;
        if (slen > 0 && !gptr(src_va, slen * 2u)) { set_last_error(kErrInvalidParam); return 0; }
        s = read_wstr_ascii(src_va, slen);
    }
    if (dst_cap == 0) return static_cast<uint32_t>(s.size());
    const uint32_t n = s.size() < dst_cap ? static_cast<uint32_t>(s.size()) : dst_cap;
    uint8_t* dst = n ? gptr(dst_va, n) : nullptr;
    if (n && !dst) { set_last_error(kErrInvalidParam); return 0; }
    if (n) memcpy(dst, s.data(), n);
    return n;
}

uint32_t Win::k32_get_drive_type_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string p = to_lower(read_cstr(arg(regs, 0)));
    if (!p.empty() && p[0] >= 'a' && p[0] <= 'z') {
        const DriveMap& d = _drives[p[0] - 'a'];
        if (!d.host_dir.empty()) return d.cdrom ? 5u : 3u;
        if (p[0] == 'd') return 5u; // DRIVE_CDROM
        if (p[0] == 'c') return 3u; // DRIVE_FIXED
        return 1u; // DRIVE_NO_ROOT_DIR
    }
    return 3u; // DRIVE_FIXED
}

uint32_t Win::k32_get_disk_free_space_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string p = to_lower(read_cstr(arg(regs, 0)));
    bool is_cd = false;
    if (!p.empty() && p[0] >= 'a' && p[0] <= 'z') {
        const DriveMap& d = _drives[p[0] - 'a'];
        is_cd = !d.host_dir.empty() ? d.cdrom : (p[0] == 'd');
    }
    if (is_cd) {
        if (const uint32_t a = arg(regs, 1)) wr32(a, 1u);      // SectorsPerCluster
        if (const uint32_t a = arg(regs, 2)) wr32(a, 2048u);   // BytesPerSector (ISO-9660)
        if (const uint32_t a = arg(regs, 3)) wr32(a, 0u);      // FreeClusters (read-only CD)
        if (const uint32_t a = arg(regs, 4)) wr32(a, 327680u); // TotalClusters (~640 MiB)
    } else {
        // Keep the same 512 MiB volume with cluster counts that fit DOS diskfree_t.
        if (const uint32_t a = arg(regs, 1)) wr32(a, 32u);
        if (const uint32_t a = arg(regs, 2)) wr32(a, 512u);
        if (const uint32_t a = arg(regs, 3)) wr32(a, 16384u);
        if (const uint32_t a = arg(regs, 4)) wr32(a, 32768u);
    }
    return 1u;
}

uint32_t Win::k32_get_volume_info_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string p = to_lower(read_cstr(arg(regs, 0)));
    bool is_cd = false;
    if (!p.empty() && p[0] >= 'a' && p[0] <= 'z') {
        const DriveMap& d = _drives[p[0] - 'a'];
        is_cd = !d.host_dir.empty() ? d.cdrom : (p[0] == 'd');
    }
    write_cstr(arg(regs, 1), arg(regs, 2), is_cd ? "STARCRAFT" : "LOCALDISK");
    if (const uint32_t ser = arg(regs, 3)) wr32(ser, 0x19980331u);
    if (const uint32_t mcl = arg(regs, 4)) wr32(mcl, 255u);
    if (const uint32_t flg = arg(regs, 5)) wr32(flg, 0u);
    write_cstr(arg(regs, 6), arg(regs, 7), is_cd ? "CDFS" : "FAT32");
    return 1u;
}

uint32_t Win::k32_get_system_info(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if (uint8_t* p = gptr(va, 36u)) {
        memset(p, 0, 36u);
        wr32(va + 4u, 4096u);           // dwPageSize
        wr32(va + 8u, 0x00010000u);     // lpMinimumApplicationAddress
        wr32(va + 12u, static_cast<uint32_t>(_arena_size - 4096u));
        wr32(va + 16u, 1u);             // dwActiveProcessorMask
        wr32(va + 20u, 1u);             // dwNumberOfProcessors
        wr32(va + 24u, 586u);           // PROCESSOR_INTEL_PENTIUM
        wr32(va + 28u, 65536u);         // dwAllocationGranularity
    }
    return 0;
}

uint32_t Win::k32_output_debug_string_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string s = read_cstr(arg(regs, 0));
    fprintf(stderr, "vrtl[win:dbg]: %s%s", s.c_str(), (!s.empty() && s.back() == '\n') ? "" : "\n");
    return 0;
}

uint32_t Win::k32_lstrlen_a(Machine&, abi::x86::VmRegs& regs) {
    return static_cast<uint32_t>(read_cstr(arg(regs, 0)).size());
}
uint32_t Win::k32_lstrcpy_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 0);
    const std::string s = read_cstr(arg(regs, 1));
    write_cstr(dst, static_cast<uint32_t>(s.size() + 1u), s);
    return dst;
}
uint32_t Win::k32_lstrcat_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 0);
    const std::string a = read_cstr(dst), b = read_cstr(arg(regs, 1));
    const std::string c = a + b;
    write_cstr(dst, static_cast<uint32_t>(c.size() + 1u), c);
    return dst;
}
uint32_t Win::k32_lstrcmpi_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string a = to_lower(read_cstr(arg(regs, 0))), b = to_lower(read_cstr(arg(regs, 1)));
    return a < b ? 0xFFFFFFFFu : (a > b ? 1u : 0u);
}
uint32_t Win::k32_is_bad_ptr(Machine&, abi::x86::VmRegs& regs) {
    return gptr(arg(regs, 0), arg(regs, 1)) ? 0u : 1u;
}
uint32_t Win::k32_ret_zero(Machine&, abi::x86::VmRegs&) { return 0u; }
uint32_t Win::k32_ret_one(Machine&, abi::x86::VmRegs&) { return 1u; }
uint32_t Win::k32_ret_two(Machine&, abi::x86::VmRegs&) { return 2u; }

// --- advapi32 (in-memory registry) ---

bool Win::resolve_reg_key(uint32_t hkey, std::string& out_base) const {
    const std::string root = reg_root_name(hkey);
    if (!root.empty()) {
        out_base = to_lower(root);
        return true;
    }
    if (hkey < 0x104u || (hkey & 3u) != 0) return false;
    const size_t idx = (hkey - 0x100u) >> 2;
    if (idx == 0 || idx >= _handles.size() || _handles[idx].kind != HandleKind::kRegKey) return false;
    out_base = _handles[idx].str0;
    return true;
}

uint32_t Win::adv_reg_open_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hkey = arg(regs, 0), sub_va = arg(regs, 1), out_va = arg(regs, 4);
    std::string prefix;
    if (!resolve_reg_key(hkey, prefix)) return kErrInvalidParam;
    std::string sub = read_cstr(sub_va);
    while (!sub.empty() && sub.front() == '\\') sub.erase(sub.begin());
    while (!sub.empty() && sub.back() == '\\') sub.pop_back();
    const std::string full = to_lower(sub.empty() ? prefix : (prefix + "\\" + sub));
    bool found = (_registry.find(full) != _registry.end()) || sub.empty();
    if (!found) {
        const std::string pfx = full + "\\";
        for (const auto& kv : _registry) {
            if (kv.first.size() > pfx.size() && kv.first.compare(0, pfx.size(), pfx) == 0) {
                found = true;
                break;
            }
        }
    }
    if (!found) return kErrFileNotFound;
    HandleObj o;
    o.kind = HandleKind::kRegKey;
    o.str0 = full;
    const uint32_t h = alloc_handle(std::move(o));
    if (!h) return 8u;
    if (out_va) wr32(out_va, h);
    return 0u;
}

uint32_t Win::adv_reg_create_legacy_a(Machine&, abi::x86::VmRegs& regs) {
    return reg_create(arg(regs, 0), arg(regs, 1), arg(regs, 2), 0);
}

uint32_t Win::adv_reg_create_a(Machine&, abi::x86::VmRegs& regs) {
    return reg_create(arg(regs, 0), arg(regs, 1), arg(regs, 7), arg(regs, 8));
}

uint32_t Win::adv_reg_create_w(Machine&, abi::x86::VmRegs& regs) {
    constexpr size_t kMaxRegKeys = 4096u;
    std::string prefix;
    if (!resolve_reg_key(arg(regs, 0), prefix)) return kErrInvalidParam;
    std::string sub = read_wstr_ascii(arg(regs, 1));
    while (!sub.empty() && sub.front() == '\\') sub.erase(sub.begin());
    while (!sub.empty() && sub.back() == '\\') sub.pop_back();
    const std::string full = to_lower(sub.empty() ? prefix : (prefix + "\\" + sub));
    const bool existed = _registry.find(full) != _registry.end();
    if (!existed && _registry.size() >= kMaxRegKeys) return 8u;
    for (size_t pos = full.find('\\'); pos != std::string::npos; pos = full.find('\\', pos + 1u)) {
        const std::string anc = full.substr(0, pos);
        if (_registry.find(anc) == _registry.end() && _registry.size() < kMaxRegKeys) (void)_registry[anc];
    }
    if (!existed && _registry.size() >= kMaxRegKeys) return 8u;
    (void)_registry[full];
    HandleObj o;
    o.kind = HandleKind::kRegKey;
    o.str0 = full;
    const uint32_t h = alloc_handle(std::move(o));
    if (!h) return 8u;
    if (const uint32_t out_va = arg(regs, 7)) wr32(out_va, h);
    if (const uint32_t disp_va = arg(regs, 8)) wr32(disp_va, existed ? 2u : 1u);
    return 0u;
}

uint32_t Win::adv_reg_query_w(Machine&, abi::x86::VmRegs& regs) {
    std::string key_path;
    if (!resolve_reg_key(arg(regs, 0), key_path)) return kErrInvalidParam;
    const std::string vname = to_lower(read_wstr_ascii(arg(regs, 1)));
    const auto kit = _registry.find(key_path);
    if (kit == _registry.end()) return kErrFileNotFound;
    const auto vit = kit->second.find(vname);
    if (vit == kit->second.end()) return kErrFileNotFound;
    const RegValue& rv = vit->second;
    if (const uint32_t tva = arg(regs, 3)) wr32(tva, rv.type);
    const uint32_t dva = arg(regs, 4), sva = arg(regs, 5);
    const uint32_t cap = sva ? rd32(sva) : 0u;
    if (rv.type == 1u || rv.type == 2u) {
        std::string s(reinterpret_cast<const char*>(rv.data.data()), rv.data.size());
        while (!s.empty() && s.back() == '\0') s.pop_back();
        const uint32_t need = static_cast<uint32_t>(s.size() + 1u) * 2u;
        if (sva) wr32(sva, need);
        if (dva) {
            if (cap < need) return 234u;
            write_wstr_ascii(dva, cap / 2u, s);
        }
        return 0u;
    }
    if (sva) wr32(sva, static_cast<uint32_t>(rv.data.size()));
    if (dva && !rv.data.empty()) {
        if (cap < rv.data.size()) return 234u;
        if (uint8_t* dst = gptr(dva, static_cast<uint32_t>(rv.data.size()))) memcpy(dst, rv.data.data(), rv.data.size());
    }
    return 0u;
}

uint32_t Win::adv_reg_set_w(Machine&, abi::x86::VmRegs& regs) {
    constexpr size_t kMaxRegKeys = 4096u;
    constexpr size_t kMaxValsPerKey = 1024u;
    std::string key_path;
    if (!resolve_reg_key(arg(regs, 0), key_path)) return kErrInvalidParam;
    const std::string vname = to_lower(read_wstr_ascii(arg(regs, 1)));
    const uint32_t type = arg(regs, 3), dva = arg(regs, 4), len = arg(regs, 5);
    auto kit = _registry.find(key_path);
    if (kit == _registry.end()) {
        if (_registry.size() >= kMaxRegKeys) return 8u;
        kit = _registry.emplace(key_path, std::unordered_map<std::string, RegValue>{}).first;
    }
    if (kit->second.find(vname) == kit->second.end() && kit->second.size() >= kMaxValsPerKey) return 8u;
    RegValue rv;
    rv.type = type;
    if ((type == 1u || type == 2u) && dva && len >= 2u && len <= 65536u) {
        const std::string s = read_wstr_ascii(dva, len / 2u);
        rv.data.assign(s.begin(), s.end());
        rv.data.push_back(0);
    } else if (len > 0 && len <= 65536u) {
        if (const uint8_t* src = gptr(dva, len)) rv.data.assign(src, src + len);
    }
    kit->second[vname] = std::move(rv);
    save_registry();
    return 0u;
}

uint32_t Win::reg_create(uint32_t hkey, uint32_t sub_va, uint32_t out_va, uint32_t disp_va) {
    constexpr size_t kMaxRegKeys = 4096u;
    std::string prefix;
    if (!resolve_reg_key(hkey, prefix)) return kErrInvalidParam;
    std::string sub = read_cstr(sub_va);
    while (!sub.empty() && sub.front() == '\\') sub.erase(sub.begin());
    while (!sub.empty() && sub.back() == '\\') sub.pop_back();
    const std::string full = to_lower(sub.empty() ? prefix : (prefix + "\\" + sub));
    const bool existed = _registry.find(full) != _registry.end();
    if (!existed && _registry.size() >= kMaxRegKeys) return 8u /* ERROR_NOT_ENOUGH_MEMORY */;
    // Ensure every ancestor key exists in the registry tree
    for (size_t pos = full.find('\\'); pos != std::string::npos; pos = full.find('\\', pos + 1u)) {
        const std::string anc = full.substr(0, pos);
        if (_registry.find(anc) == _registry.end() && _registry.size() < kMaxRegKeys) (void)_registry[anc];
    }
    if (!existed && _registry.size() >= kMaxRegKeys) return 8u;
    (void)_registry[full];
    HandleObj o;
    o.kind = HandleKind::kRegKey;
    o.str0 = full;
    const uint32_t h = alloc_handle(std::move(o));
    if (!h) return 8u;
    if (out_va) wr32(out_va, h);
    if (disp_va) wr32(disp_va, existed ? 2u : 1u);
    return 0u;
}

uint32_t Win::adv_reg_query_a(Machine&, abi::x86::VmRegs& regs) {
    std::string key_path;
    if (!resolve_reg_key(arg(regs, 0), key_path)) return kErrInvalidParam;
    const std::string vname = to_lower(read_cstr(arg(regs, 1)));
    const auto kit = _registry.find(key_path);
    if (kit == _registry.end()) return kErrFileNotFound;
    const auto vit = kit->second.find(vname);
    if (vit == kit->second.end()) return kErrFileNotFound;
    const RegValue& rv = vit->second;
    if (const uint32_t tva = arg(regs, 3)) wr32(tva, rv.type);
    const uint32_t dva = arg(regs, 4), sva = arg(regs, 5);
    const uint32_t cap = sva ? rd32(sva) : 0u;
    if (sva) wr32(sva, static_cast<uint32_t>(rv.data.size()));
    if (dva && !rv.data.empty()) {
        if (cap < rv.data.size()) return 234u; // ERROR_MORE_DATA
        if (uint8_t* dst = gptr(dva, static_cast<uint32_t>(rv.data.size()))) memcpy(dst, rv.data.data(), rv.data.size());
    }
    return 0u;
}

uint32_t Win::adv_reg_set_a(Machine&, abi::x86::VmRegs& regs) {
    constexpr size_t kMaxRegKeys = 4096u;
    constexpr size_t kMaxValsPerKey = 1024u;
    std::string key_path;
    if (!resolve_reg_key(arg(regs, 0), key_path)) return kErrInvalidParam;
    const std::string vname = to_lower(read_cstr(arg(regs, 1)));
    const uint32_t type = arg(regs, 3), dva = arg(regs, 4), len = arg(regs, 5);
    auto kit = _registry.find(key_path);
    if (kit == _registry.end()) {
        if (_registry.size() >= kMaxRegKeys) return 8u;
        kit = _registry.emplace(key_path, std::unordered_map<std::string, RegValue>{}).first;
    }
    if (kit->second.find(vname) == kit->second.end() && kit->second.size() >= kMaxValsPerKey) return 8u;
    RegValue rv;
    rv.type = type;
    if (len > 0 && len <= 65536u) {
        if (const uint8_t* src = gptr(dva, len)) rv.data.assign(src, src + len);
    }
    kit->second[vname] = std::move(rv);
    save_registry();
    return 0u;
}

uint32_t Win::adv_reg_close(Machine&, abi::x86::VmRegs& regs) {
    (void)close_handle(arg(regs, 0));
    return 0u;
}

void Win::load_registry() {
    const DriveMap& cdrv = _drives['c' - 'a'];
    if (cdrv.host_dir.empty() || cdrv.dir_fd < 0) return;
    const int wfd = ::openat(cdrv.dir_fd, "Windows", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (wfd < 0) return;
    const int fd = ::openat(wfd, "vrtl_reg.dat", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    ::close(wfd);
    if (fd < 0) return;
    auto rd_exact = [&](void* p, size_t n) -> bool {
        uint8_t* d = static_cast<uint8_t*>(p);
        while (n > 0) {
            const ssize_t r = ::read(fd, d, n);
            if (r <= 0) return false;
            d += r;
            n -= static_cast<size_t>(r);
        }
        return true;
    };
    uint32_t magic = 0, nkeys = 0;
    if (!rd_exact(&magic, 4u) || magic != 0x47455256u /* "VREG" */ || !rd_exact(&nkeys, 4u) || nkeys > 4096u) {
        ::close(fd);
        return;
    }
    constexpr size_t kMaxRegBytes = 16u << 20;
    size_t total_bytes = 0;
    for (uint32_t i = 0; i < nkeys; ++i) {
        uint32_t klen = 0, nvals = 0;
        if (!rd_exact(&klen, 4u) || klen > 1024u || klen > kMaxRegBytes - total_bytes) break;
        total_bytes += klen;
        std::string key(klen, '\0');
        if (klen && !rd_exact(key.data(), klen)) break;
        if (!rd_exact(&nvals, 4u) || nvals > 1024u) break;
        if (_registry.find(key) == _registry.end() && _registry.size() >= 4096u) break;
        auto& kmap = _registry[key];
        for (uint32_t j = 0; j < nvals; ++j) {
            uint32_t vlen = 0, vtype = 0, dlen = 0;
            if (!rd_exact(&vlen, 4u) || vlen > 1024u || vlen > kMaxRegBytes - total_bytes) { ::close(fd); return; }
            total_bytes += vlen;
            std::string vname(vlen, '\0');
            if (vlen && !rd_exact(vname.data(), vlen)) { ::close(fd); return; }
            if (!rd_exact(&vtype, 4u) || !rd_exact(&dlen, 4u) || dlen > 65536u || dlen > kMaxRegBytes - total_bytes) { ::close(fd); return; }
            total_bytes += dlen;
            RegValue rv;
            rv.type = vtype;
            rv.data.resize(dlen);
            if (dlen && !rd_exact(rv.data.data(), dlen)) { ::close(fd); return; }
            kmap[vname] = std::move(rv);
        }
    }
    ::close(fd);
}

void Win::save_registry() const {
    const DriveMap& cdrv = _drives['c' - 'a'];
    if (cdrv.host_dir.empty() || cdrv.dir_fd < 0 || cdrv.read_only || cdrv.cdrom) return;
#if defined(__linux__)
    (void)::mkdirat(cdrv.dir_fd, "Windows", 0755);
#else
    (void)::mkdir((cdrv.host_dir + "/Windows").c_str(), 0755);
#endif
    const int wfd = ::openat(cdrv.dir_fd, "Windows", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (wfd < 0) return;
    const int fd = ::openat(wfd, "vrtl_reg.dat", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    ::close(wfd);
    if (fd < 0) return;
    std::vector<uint8_t> buf;
    buf.reserve(4096u);
    auto append_bytes = [&](const void* p, size_t n) {
        if (!n) return;
        const auto* b = static_cast<const uint8_t*>(p);
        buf.insert(buf.end(), b, b + n);
    };
    const uint32_t magic = 0x47455256u;
    const uint32_t nkeys = static_cast<uint32_t>(_registry.size());
    append_bytes(&magic, 4u);
    append_bytes(&nkeys, 4u);
    for (const auto& kv : _registry) {
        const uint32_t klen = static_cast<uint32_t>(kv.first.size());
        const uint32_t nvals = static_cast<uint32_t>(kv.second.size());
        append_bytes(&klen, 4u);
        append_bytes(kv.first.data(), klen);
        append_bytes(&nvals, 4u);
        for (const auto& vv : kv.second) {
            const uint32_t vlen = static_cast<uint32_t>(vv.first.size());
            const uint32_t dlen = static_cast<uint32_t>(vv.second.data.size());
            append_bytes(&vlen, 4u);
            append_bytes(vv.first.data(), vlen);
            append_bytes(&vv.second.type, 4u);
            append_bytes(&dlen, 4u);
            append_bytes(vv.second.data.data(), dlen);
        }
    }
    size_t written = 0;
    while (written < buf.size()) {
        const ssize_t n = ::write(fd, buf.data() + written, buf.size() - written);
        if (n <= 0) break;
        written += static_cast<size_t>(n);
    }
    ::close(fd);
}

} // namespace vrtl
