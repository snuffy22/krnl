// vrtl: Extended Win9x / StarCraft compatibility APIs (crtdll, PE .rsrc, kernel32, advapi32, user32, gdi32, winmm, shell32)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "win.h"

#include "libc/errno.h"
#include "libc/fcntl.h"
#include "libc/stdio.h"
#include "libc/stdlib.h"
#include "libc/string.h"
#include "libc/sys/stat.h"
#include "libc/time.h"
#include "libc/unistd.h"

namespace vrtl {

namespace {

int ci_cmp_char(char a, char b) {
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    return static_cast<unsigned char>(a) - static_cast<unsigned char>(b);
}

std::string format_guest_printf(const Win& w, const std::string& fmt, uint32_t va_list_ptr) {
    constexpr size_t kMaxOut = 4096u;
    constexpr int kMaxWidth = 256;
    std::string out;
    uint32_t ap = va_list_ptr;
    for (size_t i = 0; i < fmt.size() && out.size() < kMaxOut;) {
        if (fmt[i] != '%' || i + 1 >= fmt.size()) {
            out.push_back(fmt[i++]);
            continue;
        }
        ++i;
        if (fmt[i] == '%') { out.push_back('%'); ++i; continue; }
        bool left = false, zero = false;
        while (i < fmt.size() && (fmt[i] == '-' || fmt[i] == '0' || fmt[i] == '+' || fmt[i] == ' ')) {
            if (fmt[i] == '-') left = true;
            if (fmt[i] == '0') zero = true;
            ++i;
        }
        int width = 0;
        if (i < fmt.size() && fmt[i] == '*') {
            const int32_t rv = static_cast<int32_t>(w.rd32(ap));
            ap += 4u;
            ++i;
            if (rv < 0) {
                left = true;
                width = (rv < -kMaxWidth) ? kMaxWidth : static_cast<int>(-rv);
            } else {
                width = (rv > kMaxWidth) ? kMaxWidth : static_cast<int>(rv);
            }
        } else {
            while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') {
                if (width < kMaxWidth) width = width * 10 + (fmt[i] - '0');
                ++i;
            }
            if (width > kMaxWidth) width = kMaxWidth;
        }
        int prec = -1;
        if (i < fmt.size() && fmt[i] == '.') {
            ++i;
            prec = 0;
            if (i < fmt.size() && fmt[i] == '*') {
                const int32_t pv = static_cast<int32_t>(w.rd32(ap));
                ap += 4u;
                ++i;
                if (pv < 0) prec = -1;
                else prec = (pv > static_cast<int32_t>(kMaxOut)) ? static_cast<int>(kMaxOut) : static_cast<int>(pv);
            } else {
                while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') {
                    if (prec < static_cast<int>(kMaxOut)) prec = prec * 10 + (fmt[i] - '0');
                    ++i;
                }
                if (prec > static_cast<int>(kMaxOut)) prec = static_cast<int>(kMaxOut);
            }
        }
        bool is_i64 = false;
        bool is_long = false;
        while (i < fmt.size() && (fmt[i] == 'l' || fmt[i] == 'h' || fmt[i] == 'I')) {
            if (fmt[i] == 'I' && i + 2 < fmt.size() && fmt[i + 1] == '6' && fmt[i + 2] == '4') {
                is_i64 = true;
                i += 3;
            } else if (fmt[i] == 'I' && i + 2 < fmt.size() && fmt[i + 1] == '3' && fmt[i + 2] == '2') {
                i += 3;
            } else {
                if (fmt[i] == 'l') is_long = true;
                ++i;
            }
        }
        if (i >= fmt.size()) break;
        const char spec = fmt[i++];
        char tmp[128]{};
        std::string piece;
        bool is_int_spec = false;
        if (spec == 's' || spec == 'S') {
            const uint32_t sp = w.rd32(ap); ap += 4u;
            const size_t max_len = (prec >= 0) ? static_cast<size_t>(prec) : kMaxOut;
            const bool wide_str = (spec == 'S') || (spec == 's' && is_long);
            piece = sp ? (wide_str ? w.read_wstr_ascii(sp, max_len) : w.read_cstr(sp, max_len)) : "(null)";
            if (prec >= 0 && piece.size() > static_cast<size_t>(prec)) piece.resize(static_cast<size_t>(prec));
        } else if (spec == 'c') {
            piece.push_back(static_cast<char>(w.rd32(ap) & 0xFFu)); ap += 4u;
        } else if (spec == 'd' || spec == 'i') {
            is_int_spec = true;
            if (is_i64) {
                const int64_t sv = static_cast<int64_t>(static_cast<uint64_t>(w.rd32(ap)) | (static_cast<uint64_t>(w.rd32(ap + 4u)) << 32));
                ap += 8u;
                if (!(prec == 0 && sv == 0)) snprintf(tmp, sizeof(tmp), "%lld", static_cast<long long>(sv));
            } else {
                const int32_t sv = static_cast<int32_t>(w.rd32(ap)); ap += 4u;
                if (!(prec == 0 && sv == 0)) snprintf(tmp, sizeof(tmp), "%d", sv);
            }
            piece = tmp;
        } else if (spec == 'u') {
            is_int_spec = true;
            if (is_i64) {
                const uint64_t uv = static_cast<uint64_t>(w.rd32(ap)) | (static_cast<uint64_t>(w.rd32(ap + 4u)) << 32);
                ap += 8u;
                if (!(prec == 0 && uv == 0)) snprintf(tmp, sizeof(tmp), "%llu", static_cast<unsigned long long>(uv));
            } else {
                const uint32_t uv = w.rd32(ap); ap += 4u;
                if (!(prec == 0 && uv == 0)) snprintf(tmp, sizeof(tmp), "%u", uv);
            }
            piece = tmp;
        } else if (spec == 'x' || spec == 'p' || spec == 'X') {
            is_int_spec = true;
            const char* fmt_s = (spec == 'X') ? (is_i64 ? "%llX" : "%X") : (is_i64 ? "%llx" : "%x");
            if (is_i64) {
                const uint64_t uv = static_cast<uint64_t>(w.rd32(ap)) | (static_cast<uint64_t>(w.rd32(ap + 4u)) << 32);
                ap += 8u;
                if (!(prec == 0 && uv == 0)) snprintf(tmp, sizeof(tmp), fmt_s, static_cast<unsigned long long>(uv));
            } else {
                const uint32_t uv = w.rd32(ap); ap += 4u;
                if (!(prec == 0 && uv == 0)) snprintf(tmp, sizeof(tmp), fmt_s, uv);
            }
            piece = tmp;
        } else if (spec == 'f' || spec == 'g' || spec == 'e' || spec == 'G' || spec == 'E') {
            uint64_t raw = static_cast<uint64_t>(w.rd32(ap)) | (static_cast<uint64_t>(w.rd32(ap + 4u)) << 32);
            ap += 8u;
            double dv = 0;
            memcpy(&dv, &raw, 8u);
            char fspec[16]{};
            if (prec >= 0) snprintf(fspec, sizeof(fspec), "%%.%d%c", prec > 64 ? 64 : prec, spec);
            else snprintf(fspec, sizeof(fspec), "%%%c", spec);
            snprintf(tmp, sizeof(tmp), fspec, dv);
            piece = tmp;
        } else {
            piece.push_back(spec);
        }
        if (is_int_spec && prec > 0) {
            const bool neg = !piece.empty() && piece[0] == '-';
            const size_t digits = piece.size() - (neg ? 1u : 0u);
            const size_t want_prec = static_cast<size_t>(prec > kMaxWidth ? kMaxWidth : prec);
            if (want_prec > digits) {
                piece.insert(neg ? 1u : 0u, want_prec - digits, '0');
            }
        }
        auto append_capped = [&](const std::string& s) {
            const size_t avail = kMaxOut - out.size();
            if (!avail) return;
            out.append(s, 0, s.size() < avail ? s.size() : avail);
        };
        auto pad_capped = [&](size_t n, char ch) {
            const size_t avail = kMaxOut - out.size();
            if (!avail) return;
            out.append(n < avail ? n : avail, ch);
        };
        if (width > static_cast<int>(piece.size())) {
            const size_t pad = static_cast<size_t>(width) - piece.size();
            const bool zero_pad = zero && !left && !(is_int_spec && prec >= 0);
            const char pc = zero_pad ? '0' : ' ';
            if (left) {
                append_capped(piece);
                pad_capped(pad, ' ');
            } else if (zero_pad && !piece.empty() && (piece[0] == '-' || piece[0] == '+')) {
                pad_capped(1u, piece[0]);
                pad_capped(pad, '0');
                append_capped(piece.substr(1u));
            } else {
                pad_capped(pad, pc);
                append_capped(piece);
            }
        } else {
            append_capped(piece);
        }
    }
    return out;
}

} // namespace

std::string Win::format_printf(const std::string& fmt, uint32_t va_list_ptr) const {
    return format_guest_printf(*this, fmt, va_list_ptr);
}

uint32_t Win::register_native_stub(const char* dll, const char* name, const uint8_t* code, size_t len, uint16_t ordinal) {
    const uint32_t va = (_next_thunk_va + 15u) & ~15u;
    if (va + len > kThunkLimitVa) return 0u;
    memcpy(_base + va, code, len);
    _next_thunk_va = static_cast<uint32_t>((va + len + 15u) & ~15u);
    const std::string dl = to_lower(dll);
    if (name && *name) _api_by_name[dl + "!" + name] = va;
    if (ordinal != 0) _api_by_ord[dl + "#" + std::to_string(ordinal)] = va;
    return va;
}

uint32_t Win::find_pe_resource(uint32_t hmod, uint32_t type_id, const std::string& type_name,
                               uint32_t name_id, const std::string& res_name, uint32_t& out_size) const {
    out_size = 0;
    const Module* m = nullptr;
    const uint32_t target = hmod ? hmod : _main_hmodule;
    for (const Module& mod : _modules) {
        if (mod.base == target) { m = &mod; break; }
    }
    if (!m || !m->rsrc_rva || !m->rsrc_size) return 0u;
    if (m->rsrc_rva >= m->image_size || m->rsrc_size > m->image_size - m->rsrc_rva) return 0u;
    if (static_cast<uint64_t>(m->base) + m->rsrc_rva + m->rsrc_size > _arena_size) return 0u;
    const uint32_t rsrc_base = m->base + m->rsrc_rva;

    auto find_entry = [&](uint32_t dir_off, bool want_str, const std::string& want_name, uint32_t want_id,
                          bool first_any) -> uint32_t {
        if (dir_off > m->rsrc_size || m->rsrc_size - dir_off < 16u) return 0u;
        const uint32_t dir_va = rsrc_base + dir_off;
        const uint16_t n_named = rd16(dir_va + 12u);
        const uint16_t n_id    = rd16(dir_va + 14u);
        const uint32_t total = static_cast<uint32_t>(n_named) + n_id;
        for (uint32_t i = 0; i < total; ++i) {
            if (static_cast<uint64_t>(dir_off) + 16ull + uint64_t{i + 1u} * 8ull > m->rsrc_size) break;
            const uint32_t ent_va = dir_va + 16u + i * 8u;
            const uint32_t id_or_off = rd32(ent_va + 0u);
            const uint32_t data_off  = rd32(ent_va + 4u);
            if (first_any) return data_off;
            const bool is_str = (id_or_off & 0x80000000u) != 0u;
            if (want_str) {
                if (!is_str) continue;
                const uint32_t noff = id_or_off & 0x7FFFFFFFu;
                if (noff > m->rsrc_size || m->rsrc_size - noff < 2u) continue;
                const uint16_t slen = rd16(rsrc_base + noff);
                std::string s;
                for (uint16_t k = 0; k < slen && static_cast<uint64_t>(noff) + 2ull + uint64_t{k + 1u} * 2ull <= m->rsrc_size; ++k) {
                    s.push_back(static_cast<char>(rd16(rsrc_base + noff + 2u + k * 2u) & 0xFFu));
                }
                if (to_lower(s) == to_lower(want_name)) return data_off;
            } else {
                if (is_str) continue;
                if (id_or_off == want_id) return data_off;
            }
        }
        return 0u;
    };

    const uint32_t l1 = find_entry(0u, !type_name.empty(), type_name, type_id, false);
    if (!(l1 & 0x80000000u)) return 0u;
    const uint32_t l2 = find_entry(l1 & 0x7FFFFFFFu, !res_name.empty(), res_name, name_id, false);
    if (!(l2 & 0x80000000u)) return 0u;
    const uint32_t l3 = find_entry(l2 & 0x7FFFFFFFu, false, {}, 0u, true);
    if (!l3 || (l3 & 0x80000000u)) return 0u;
    if (l3 > m->rsrc_size || m->rsrc_size - l3 < 16u) return 0u;
    const uint32_t data_rva = rd32(rsrc_base + l3 + 0u);
    const uint32_t data_sz  = rd32(rsrc_base + l3 + 4u);
    if (!data_rva || data_rva >= m->image_size || data_sz > m->image_size - data_rva) return 0u;
    if (static_cast<uint64_t>(m->base) + data_rva + data_sz > _arena_size) return 0u;
    out_size = data_sz;
    return m->base + data_rva;
}

void Win::register_compat() {
    register_api("msvfw32.dll", "ICInfo", 0, 3, &Win::k32_ret_zero);
    register_api("dplayx.dll", "DirectPlayCreate", 1, 3, &Win::k32_ret_efail);
    register_api("dplayx.dll", "DirectPlayLobbyCreateA", 4, 5, &Win::k32_ret_efail);
    register_api("dplayx.dll", "DirectPlayEnumerateA", 2, 2, &Win::k32_ret_zero);

    // Without an input method there is no context. Preserve the stdcall stack cleanup.
    register_api("imm32.dll", "ImmAssociateContext", 0, 2, &Win::k32_ret_zero);
    register_api("imm32.dll", "ImmGetContext", 0, 1, &Win::k32_ret_zero);
    register_api("imm32.dll", "ImmNotifyIME", 0, 4, &Win::k32_ret_zero);
    register_api("imm32.dll", "ImmReleaseContext", 0, 2, &Win::k32_ret_zero);
    register_api("imm32.dll", "ImmSetOpenStatus", 0, 2, &Win::k32_ret_zero);

    // --- Native x86 x87 FPU stubs for crtdll/msvcrt ---
    // _ftol: pops ST(0), truncates toward zero, returns 64-bit int in EDX:EAX
    static constexpr uint8_t kFtolCode[] = {
        0x83, 0xEC, 0x0C,             // sub esp, 12
        0xD9, 0x7C, 0x24, 0x08,       // fnstcw [esp+8]
        0x66, 0x8B, 0x44, 0x24, 0x08, // mov ax, [esp+8]
        0x66, 0x0D, 0x00, 0x0C,       // or ax, 0x0C00 (round toward zero)
        0x66, 0x89, 0x44, 0x24, 0x0A, // mov [esp+10], ax
        0xD9, 0x6C, 0x24, 0x0A,       // fldcw [esp+10]
        0xDF, 0x3C, 0x24,             // fistp qword ptr [esp]
        0xD9, 0x6C, 0x24, 0x08,       // fldcw [esp+8]
        0x58,                         // pop eax
        0x5A,                         // pop edx
        0x83, 0xC4, 0x04,             // add esp, 4
        0xC3                          // ret
    };
    // _CIpow: ST(1)^ST(0) -> ST(0) via fyl2x, frndint, f2xm1, fscale
    static constexpr uint8_t kCiPowCode[] = {
        0xD9, 0xC9,                   // fxch st(1)  (st(0)=base, st(1)=exp)
        0xD9, 0xF1,                   // fyl2x       (st(0)=exp*log2(base))
        0xD9, 0xC0,                   // fld st(0)
        0xD9, 0xFC,                   // frndint     (st(0)=int, st(1)=val)
        0xDC, 0xE9,                   // fsub st(1), st(0) (st(1)=frac)
        0xD9, 0xC9,                   // fxch st(1)  (st(0)=frac, st(1)=int)
        0xD9, 0xF0,                   // f2xm1       (st(0)=2^frac - 1)
        0xD9, 0xE8,                   // fld1
        0xDE, 0xC1,                   // faddp       (st(0)=2^frac, st(1)=int)
        0xD9, 0xFD,                   // fscale      (st(0)=2^(int+frac))
        0xDD, 0xD9,                   // fstp st(1)
        0xC3                          // ret
    };

    // Native x86 _initterm(void (**first)(void), void (**last)(void))
    static constexpr uint8_t kInittermCode[] = {
        0x56,                         // push esi
        0x57,                         // push edi
        0x8B, 0x74, 0x24, 0x0C,       // mov esi, [esp+12]
        0x8B, 0x7C, 0x24, 0x10,       // mov edi, [esp+16]
        0x39, 0xFE,                   // loop: cmp esi, edi
        0x73, 0x0D,                   // jae done
        0x8B, 0x06,                   // mov eax, [esi]
        0x83, 0xC6, 0x04,             // add esi, 4
        0x85, 0xC0,                   // test eax, eax
        0x74, 0xF3,                   // jz loop
        0xFF, 0xD0,                   // call eax
        0xEB, 0xEF,                   // jmp loop
        0x5F,                         // done: pop edi
        0x5E,                         // pop esi
        0xC3                          // ret
    };

    if (!_crt_fmode_va) {
        _crt_fmode_va = kProcDataVa + 0x1800u;
        _crt_commode_va = kProcDataVa + 0x1804u;
        _crt_adjust_fdiv_va = kProcDataVa + 0x1808u;
        _crt_acmdln_va = kProcDataVa + 0x180Cu;
        wr32(_crt_fmode_va, 0u);
        wr32(_crt_commode_va, 0u);
        wr32(_crt_adjust_fdiv_va, 0u);
        wr32(_crt_acmdln_va, _cmdline_va);
    }

    for (const char* crt : {"crtdll.dll", "msvcrt.dll"}) {
        register_native_stub(crt, "_ftol",  kFtolCode,  sizeof(kFtolCode));
        register_native_stub(crt, "_CIpow", kCiPowCode, sizeof(kCiPowCode));
        register_native_stub(crt, "_initterm", kInittermCode, sizeof(kInittermCode));
        _api_by_name[std::string(crt) + "!_adjust_fdiv"] = _crt_adjust_fdiv_va;
        _api_by_name[std::string(crt) + "!_acmdln"] = _crt_acmdln_va;
        register_api(crt, "_except_handler3", 0, 4, &Win::k32_ret_one, true);
        register_api(crt, "_controlfp",       0, 2, &Win::crt_controlfp, true);
        register_api(crt, "__set_app_type",   0, 1, &Win::k32_ret_zero, true);
        register_api(crt, "__p__fmode",       0, 0, &Win::crt_p_fmode, true);
        register_api(crt, "__p__commode",     0, 0, &Win::crt_p_commode, true);
        register_api(crt, "__setusermatherr", 0, 1, &Win::k32_ret_zero, true);
        register_api(crt, "__getmainargs",    0, 5, &Win::crt_getmainargs, true);
        register_api(crt, "exit",             0, 1, &Win::crt_exit, true);
        register_api(crt, "_exit",            0, 1, &Win::crt_exit, true);
        register_api(crt, "_cexit",           0, 0, &Win::k32_ret_zero, true);
        register_api(crt, "_c_exit",          0, 0, &Win::k32_ret_zero, true);
        register_api(crt, "_XcptFilter",      0, 2, &Win::k32_ret_zero, true);
        register_api(crt, "srand",            0, 1, &Win::crt_srand, true);
        register_api(crt, "rand",             0, 0, &Win::crt_rand, true);
        register_api(crt, "time",             0, 1, &Win::crt_time, true);
        register_api(crt, "malloc",    0, 1, &Win::crt_malloc, true);
        register_api(crt, "calloc",    0, 2, &Win::crt_calloc, true);
        register_api(crt, "realloc",   0, 2, &Win::crt_realloc, true);
        register_api(crt, "free",      0, 1, &Win::k32_global_free, true);
        register_api(crt, "_strupr",   0, 1, &Win::crt_strupr,   true);
        register_api(crt, "_stricmp",  0, 2, &Win::crt_stricmp,  true);
        register_api(crt, "_strnicmp", 0, 3, &Win::crt_strnicmp, true);
        register_api(crt, "strncmp",   0, 3, &Win::crt_strncmp,  true);
        register_api(crt, "strpbrk",   0, 2, &Win::crt_strpbrk,  true);
        register_api(crt, "strstr",    0, 2, &Win::crt_strstr,   true);
        register_api(crt, "strtol",    0, 3, &Win::crt_strtol,   true);
        register_api(crt, "strtoul",   0, 3, &Win::crt_strtoul,  true);
        register_api(crt, "toupper",   0, 1, &Win::crt_toupper,  true);
        register_api(crt, "wcslen",    0, 1, &Win::crt_wcslen,   true);
        register_api(crt, "wcstombs",  0, 3, &Win::crt_wcstombs, true);
        register_api(crt, "_fullpath", 0, 3, &Win::crt_fullpath, true);
        register_api(crt, "vsprintf",  0, 3, &Win::crt_vsprintf, true);
        register_api(crt, "_purecall", 0, 0, &Win::k32_ret_zero, true);
        register_api(crt, "qsort",     0, 4, &Win::k32_ret_zero, true);
    }

    // --- Missing kernel32.dll APIs ---
    auto k = [&](const char* name, uint8_t n, ApiFn fn) { register_api("kernel32.dll", name, 0, n, fn); };
    k("SetHandleCount",            1, &Win::k32_set_handle_count);
    k("DisableThreadLibraryCalls", 1, &Win::k32_ret_one);
    k("lstrcpynA",                 3, &Win::k32_lstrcpyn_a);
    k("SetEndOfFile",              1, &Win::k32_set_end_of_file);
    k("SetFileAttributesA",        2, &Win::k32_ret_one);
    k("GetTempPathA",              2, &Win::k32_get_temp_path_a);
    k("GetTempFileNameA",          4, &Win::k32_get_temp_filename_a);
    k("GetLogicalDriveStringsA",   2, &Win::k32_get_logical_drives_str_a);
    k("MulDiv",                    3, &Win::k32_mul_div);
    k("SetStdHandle",              2, &Win::k32_ret_one);
    k("GetEnvironmentStringsW",    0, &Win::k32_get_env_strings_w);
    k("FreeEnvironmentStringsW",   1, &Win::k32_ret_one);
    k("FindResourceA",             3, &Win::k32_find_resource_a);
    k("LoadResource",              2, &Win::k32_load_resource);
    k("LockResource",              1, &Win::k32_lock_resource);
    k("SizeofResource",            2, &Win::k32_sizeof_resource);
    k("FreeResource",              1, &Win::k32_ret_zero);
    k("CompareStringA",            6, &Win::k32_compare_string_a);
    k("CompareStringW",            6, &Win::k32_compare_string_w);
    k("LCMapStringA",              6, &Win::k32_lcmap_string_a);
    k("LCMapStringW",              6, &Win::k32_lcmap_string_w);
    k("GetStringTypeA",            5, &Win::k32_get_string_type_a);
    k("GetStringTypeW",            4, &Win::k32_get_string_type_w);
    k("GetLocaleInfoA",            4, &Win::k32_get_locale_info_a);
    k("GetLocaleInfoW",            4, &Win::k32_get_locale_info_w);
    k("GetDateFormatA",            6, &Win::k32_ret_zero);
    k("GetTimeFormatA",            6, &Win::k32_ret_zero);
    k("GetTimeZoneInformation",    1, &Win::k32_get_tz_info);
    k("FileTimeToLocalFileTime",   2, &Win::k32_ft_to_local_ft);
    k("FileTimeToSystemTime",      2, &Win::k32_ft_to_systime);
    k("SystemTimeToFileTime",      2, &Win::k32_systime_to_ft);
    k("CompareFileTime",           2, &Win::k32_compare_ft);
    k("FormatMessageA",            7, &Win::k32_format_message_a);
    k("SetEnvironmentVariableA",   2, &Win::k32_ret_one);
    k("GetProfileStringA",         5, &Win::k32_get_profile_string_a);
    k("GetSystemDefaultLangID",    0, &Win::k32_system_lang_id);
    k("GetExitCodeThread",         2, &Win::k32_get_exit_code_thread);
    k("WaitForMultipleObjectsEx",  5, &Win::k32_wait_multiple);
    k("GetProfileIntA",            3, &Win::k32_get_profile_int_a);
    k("WriteProfileStringA",       3, &Win::k32_ret_one);
    k("VirtualLock",               2, &Win::k32_ret_one);
    k("VirtualUnlock",             2, &Win::k32_ret_one);
    k("UnhandledExceptionFilter",  1, &Win::k32_ret_zero);
    k("SetConsoleCtrlHandler",     2, &Win::k32_ret_one);
    k("CreateThread",              6, &Win::k32_create_thread);
    k("ExitThread",                1, &Win::k32_exit_thread);
    k("ResumeThread",              1, &Win::k32_resume_thread);
    k("SuspendThread",             1, &Win::k32_suspend_thread);
    k("OpenEventA",                3, &Win::k32_open_event_a);
    k("WaitForMultipleObjects",    4, &Win::k32_wait_multiple);
    k("GetFullPathNameA",          4, &Win::k32_get_full_path_name_a);
    k("GetShortPathNameA",         3, &Win::k32_get_short_path_name_a);
    k("GetWindowsDirectoryA",      2, &Win::k32_get_windows_dir_a);
    k("GetSystemDirectoryA",       2, &Win::k32_get_system_dir_a);
    k("MoveFileExA",               3, &Win::k32_move_file_ex_a);
    k("RemoveDirectoryA",          1, &Win::k32_remove_dir_a);
    k("SetVolumeLabelA",           2, &Win::k32_ret_one);
    k("GetPrivateProfileIntA",     4, &Win::k32_get_private_profile_int_a);
    k("GetPrivateProfileStringA",  6, &Win::k32_get_private_profile_str_a);
    k("GetPrivateProfileStructA",   5, &Win::k32_ret_zero);
    k("WritePrivateProfileStructA", 5, &Win::k32_ret_zero);
    k("WritePrivateProfileStringA",4, &Win::k32_ret_one);
    k("GetComputerNameA",          2, &Win::k32_get_computer_name_a);
    k("DuplicateHandle",           7, &Win::k32_duplicate_handle);
    k("TerminateThread",           2, &Win::k32_terminate_thread);
    k("GetCommState",              2, &Win::k32_ret_zero);
    k("SetCommState",              2, &Win::k32_ret_zero);
    k("SetCommTimeouts",           2, &Win::k32_ret_zero);
    k("GetOverlappedResult",       4, &Win::k32_ret_zero);
    k("lstrcmpA",                  2, &Win::k32_lstrcmp_a);
    k("lstrlenW",                  1, &Win::k32_lstrlen_w);
    k("CreateProcessA",           10, &Win::k32_create_process_a);
    k("GetExitCodeProcess",        2, &Win::k32_get_exit_code_process);
    k("LoadModule",                2, &Win::k32_ret_zero);
    k("RaiseException",            4, &Win::k32_ret_zero);
    k("RtlUnwind",                 4, &Win::k32_ret_zero);
    k("CreateSemaphoreA",          4, &Win::k32_create_semaphore_a);
    k("ReleaseSemaphore",          3, &Win::k32_release_semaphore);
    k("MoveFileA",                 2, &Win::k32_move_file_ex_a);
    k("GetEnvironmentVariableA",   3, &Win::k32_get_env_var_a);
    k("GlobalHandle",              1, &Win::k32_global_handle);
    k("DebugBreak",                0, &Win::k32_ret_zero);
    k("GetLogicalDrives",          0, &Win::k32_get_logical_drives);
    k("GetFileTime",               4, &Win::k32_get_file_time);
    k("FileTimeToDosDateTime",     3, &Win::k32_ft_to_dos_datetime);
    k("GetAtomNameA",              3, &Win::k32_get_atom_name_a);

    // --- Missing advapi32.dll APIs ---
    auto a = [&](const char* name, uint8_t n, ApiFn fn) { register_api("advapi32.dll", name, 0, n, fn); };
    a("GetUserNameA",          2, &Win::adv_get_user_name_a);
    a("RegOpenKeyA",           3, &Win::adv_reg_open_legacy_a);
    a("RegDeleteValueA",       2, &Win::adv_reg_delete_value_a);
    a("RegDeleteKeyA",         2, &Win::adv_reg_delete_key_a);
    a("RegEnumKeyA",           4, &Win::adv_reg_enum_key_a);
    a("RegEnumValueA",         8, &Win::adv_reg_enum_value_a);
    a("RegQueryInfoKeyA",     12, &Win::adv_reg_query_info_key_a);
    a("RegFlushKey",           1, &Win::adv_reg_flush);
    a("OpenProcessToken",      3, &Win::adv_open_process_token);
    a("LookupPrivilegeValueA", 3, &Win::k32_ret_one);
    a("AdjustTokenPrivileges", 6, &Win::k32_ret_one);

    // --- Missing user32.dll APIs (exact stdcall arg counts!) ---
    auto u = [&](const char* name, uint8_t n, ApiFn fn) { register_api("user32.dll", name, 0, n, fn); };
    u("LoadStringA",              4, &Win::u32_load_string_a);
    u("LoadStringW",              4, &Win::u32_load_string_w);
    u("CallWindowProcA",          5, &Win::u32_call_wndproc_a);
    u("SetPropA",                 3, &Win::u32_set_prop_a);
    u("GetPropA",                 2, &Win::u32_get_prop_a);
    u("RemovePropA",              2, &Win::u32_remove_prop_a);
    u("FindWindowA",              2, &Win::u32_find_window_a);
    u("FindWindowExA",            4, &Win::k32_ret_zero);
    u("GetWindowTextA",           3, &Win::u32_get_window_text_a);
    u("GetWindowTextLengthA",     1, &Win::u32_get_window_text_len_a);
    u("SetWindowTextA",           2, &Win::u32_set_window_text_a);
    u("IsWindow",                 1, &Win::u32_is_window);
    u("IsWindowVisible",          1, &Win::u32_is_window_visible);
    u("IsWindowEnabled",          1, &Win::u32_is_window_enabled);
    u("IsIconic",                 1, &Win::k32_ret_zero);
    u("IsChild",                  2, &Win::u32_is_child);
    u("EnableWindow",             2, &Win::u32_enable_window);
    u("GetClassInfoExA",          3, &Win::u32_get_class_info_ex_a);
    u("GetClassInfoA",            3, &Win::u32_get_class_info_a);
    u("GetClassLongA",            2, &Win::k32_ret_zero);
    u("SetClassLongA",            3, &Win::k32_ret_zero);
    u("GetClassNameA",            3, &Win::u32_get_class_name_a);
    u("UnregisterClassA",         2, &Win::k32_ret_one);
    u("GetWindowThreadProcessId", 2, &Win::u32_get_window_thread_pid);
    u("GetDesktopWindow",         0, &Win::u32_get_desktop_window);
    u("GetParent",                1, &Win::u32_get_parent);
    u("GetTopWindow",             1, &Win::u32_get_top_window);
    u("GetWindow",                2, &Win::u32_get_window);
    u("GetFocus",                 0, &Win::u32_get_focus);
    u("GetLastActivePopup",       1, &Win::u32_get_active_window);
    u("SetActiveWindow",          1, &Win::u32_set_active_window);
    u("SetWindowPos",             7, &Win::u32_set_window_pos);
    u("AdjustWindowRectEx",       4, &Win::k32_ret_one);
    u("MapWindowPoints",          4, &Win::u32_map_window_points);
    u("ClientToScreen",           2, &Win::u32_client_to_screen);
    u("ScreenToClient",           2, &Win::u32_screen_to_client);
    u("ClipCursor",               1, &Win::u32_clip_cursor);
    u("GetClipCursor",            1, &Win::u32_get_clip_cursor);
    u("CreateCursor",             7, &Win::k32_ret_one);
    u("DestroyCursor",            1, &Win::k32_ret_one);
    u("LoadMenuA",                2, &Win::k32_ret_zero);
    u("GetSubMenu",               2, &Win::k32_ret_zero);
    u("CheckMenuItem",            3, &Win::k32_ret_zero);
    u("SetScrollRange",           5, &Win::k32_ret_one);
    u("BringWindowToTop",         1, &Win::k32_ret_one);
    u("GetMenu",                   1, &Win::k32_ret_zero);
    u("GetMessageTime",            0, &Win::k32_get_tick_count);
    u("GetUpdateRect",             3, &Win::k32_ret_zero);
    u("SetRectEmpty",              1, &Win::u32_set_rect_empty);
    u("SetRect",                  5, &Win::u32_set_rect);
    u("InflateRect",              3, &Win::u32_inflate_rect);
    u("EqualRect",                2, &Win::u32_equal_rect);
    u("CopyRect",                 2, &Win::u32_copy_rect);
    u("OffsetRect",               3, &Win::u32_offset_rect);
    u("PtInRect",                 3, &Win::u32_pt_in_rect);
    u("IntersectRect",            3, &Win::u32_intersect_rect);
    u("InvalidateRect",           3, &Win::u32_update_window);
    u("GetUpdateRgn",             3, &Win::u32_get_update_rgn);
    u("GetSysColor",              1, &Win::u32_get_sys_color);
    u("GetSysColorBrush",         1, &Win::u32_get_sys_color_brush);
    u("SetTimer",                 4, &Win::u32_set_timer);
    u("KillTimer",                2, &Win::u32_kill_timer);
    u("SystemParametersInfoA",    4, &Win::k32_ret_one);
    u("WaitForInputIdle",         2, &Win::k32_ret_zero);
    u("EnumWindows",              2, &Win::k32_ret_one);
    u("LoadAcceleratorsA",        2, &Win::k32_ret_zero);
    u("LoadAcceleratorsW",        2, &Win::k32_ret_zero);
    u("DestroyAcceleratorTable",  1, &Win::k32_ret_one);
    u("TranslateAcceleratorA",    3, &Win::k32_ret_zero);
    u("TranslateAcceleratorW",    3, &Win::k32_ret_zero);
    u("EnableMenuItem",           3, &Win::k32_ret_zero);
    u("WinHelpA",                 4, &Win::k32_ret_one);
    u("WinHelpW",                 4, &Win::k32_ret_one);
    u("wvsprintfA",               3, &Win::u32_wvsprintf_a);
    u("WaitMessage",              0, &Win::u32_wait_message);
    u("LoadImageA",               6, &Win::u32_load_image_a);
    u("LoadImageW",               6, &Win::u32_load_image_w);
    u("MessageBeep",              1, &Win::k32_ret_one);
    u("ExitWindowsEx",            2, &Win::k32_ret_one);
    u("DrawEdge",                 4, &Win::k32_ret_one);
    u("DrawFocusRect",            2, &Win::k32_ret_one);
    u("DrawTextA",                5, &Win::u32_draw_text_a);
    u("DrawTextW",                5, &Win::u32_draw_text_w);
    u("InvertRect",               2, &Win::u32_invert_rect);
    u("FrameRect",                3, &Win::u32_frame_rect);
    u("ShowOwnedPopups",          2, &Win::k32_ret_one);
    u("SetSysColors",             3, &Win::k32_ret_one);
    u("GetCapture",               0, &Win::u32_get_capture);
    u("MsgWaitForMultipleObjects",5, &Win::u32_msg_wait_for_multiple);
    u("DrawFrameControl",         4, &Win::k32_ret_one);
    u("DrawIconEx",               9, &Win::k32_ret_one);
    u("FillRect",                 3, &Win::u32_fill_rect);
    u("HideCaret",                1, &Win::k32_ret_one);
    u("SetWindowsHookExA",        4, &Win::u32_set_windows_hook_ex_a);
    u("UnhookWindowsHookEx",      1, &Win::u32_unhook_windows_hook_ex);
    u("CallNextHookEx",           4, &Win::k32_ret_zero);
    u("CreateMenu",               0, &Win::u32_create_menu);
    u("DestroyMenu",              1, &Win::k32_ret_one);
    u("SetMenu",                  2, &Win::k32_ret_one);
    u("DrawMenuBar",              1, &Win::k32_ret_one);
    u("InsertMenuItemA",          4, &Win::k32_ret_one);
    u("DeleteMenu",               3, &Win::k32_ret_zero);
    u("RemoveMenu",               3, &Win::k32_ret_zero);
    u("RedrawWindow",             4, &Win::u32_redraw_window);
    u("LockWindowUpdate",         1, &Win::k32_ret_one);
    u("IsZoomed",                 1, &Win::k32_ret_zero);
    u("MoveWindow",               6, &Win::u32_move_window);
    u("ChangeDisplaySettingsA",   2, &Win::u32_change_display_settings_a);
    u("ReplyMessage",             1, &Win::k32_ret_one);
    u("GetKeyNameTextA",          3, &Win::u32_get_key_name_text_a);
    u("MapVirtualKeyA",           2, &Win::u32_map_virtual_key_a);
    u("MessageBoxExA",            5, &Win::u32_message_box_ex_a);
    u("CharLowerA",               1, &Win::u32_char_lower_a);
    u("CharUpperBuffA",           2, &Win::u32_char_upper_buff_a);
    u("CharUpperA",               1, &Win::u32_char_upper_a);

    // --- Missing gdi32.dll APIs ---
    auto g = [&](const char* name, uint8_t n, ApiFn fn) { register_api("gdi32.dll", name, 0, n, fn); };
    g("CreatePalette",            1, &Win::gdi_create_palette);
    g("AddFontResourceA",         1, &Win::k32_ret_one);
    g("RemoveFontResourceA",      1, &Win::k32_ret_one);
    g("SelectPalette",            3, &Win::gdi_select_palette);
    g("RealizePalette",           1, &Win::gdi_realize_palette);
    g("GetPaletteEntries",        4, &Win::gdi_get_palette_entries);
    g("SetPaletteEntries",        4, &Win::gdi_set_palette_entries);
    g("SetDIBColorTable",         4, &Win::gdi_set_dib_color_table);
    g("GetDIBColorTable",         4, &Win::gdi_get_dib_color_table);
    g("GetSystemPaletteEntries",  4, &Win::gdi_get_palette_entries);
    g("GetSystemPaletteUse",      1, &Win::k32_ret_one);
    g("SetSystemPaletteUse",      2, &Win::k32_ret_one);
    g("SaveDC",                   1, &Win::k32_ret_one);
    g("RestoreDC",                2, &Win::k32_ret_one);
    g("GetClipRgn",               2, &Win::k32_ret_zero);
    g("ExcludeClipRect",          5, &Win::k32_ret_two);
    g("OffsetClipRgn",            3, &Win::k32_ret_two);
    g("SelectClipRgn",            2, &Win::k32_ret_two);
    g("CreateRectRgnIndirect",    1, &Win::gdi_create_rect_rgn_indirect);
    g("CreateBitmap",             5, &Win::gdi_create_bitmap);
    g("CreatePatternBrush",       1, &Win::gdi_pattern_brush);
    g("CreateCompatibleBitmap",   3, &Win::gdi_create_compat_bitmap);
    g("CreateDIBitmap",           6, &Win::gdi_create_di_bitmap);
    g("GetDIBits",                7, &Win::k32_ret_zero);
    g("StretchBlt",              11, &Win::gdi_stretch_blt);
    g("StretchDIBits",           13, &Win::gdi_stretch_dibits);
    g("SetDIBitsToDevice",       12, &Win::gdi_set_dibits_to_device);
    g("GetNearestPaletteIndex",   2, &Win::gdi_get_nearest_palette_index);
    g("PatBlt",                   6, &Win::gdi_pat_blt);
    g("SetStretchBltMode",        2, &Win::k32_ret_one);
    g("CreateFontA",             14, &Win::gdi_create_font);
    g("CreateFontW",             14, &Win::gdi_create_font);
    g("CreateFontIndirectA",      1, &Win::gdi_create_font);
    g("CreateFontIndirectW",      1, &Win::gdi_create_font);
    g("TextOutA",                 5, &Win::gdi_text_out_a);
    g("TextOutW",                 5, &Win::gdi_text_out_w);
    g("ExtTextOutA",              8, &Win::gdi_ext_text_out_a);
    g("GetTextExtentPoint32A",    4, &Win::gdi_get_text_extent_a);
    g("GetTextExtentPoint32W",    4, &Win::gdi_get_text_extent_a);
    g("GetTextExtentExPointA",    7, &Win::k32_ret_one);
    g("GetTextMetricsA",          2, &Win::gdi_get_text_metrics_a);
    g("GetTextMetricsW",          2, &Win::gdi_get_text_metrics_w);
    g("GetCharABCWidthsA",        4, &Win::k32_ret_one);
    g("SetBkColor",               2, &Win::gdi_set_bk_color);
    g("SetBkMode",                2, &Win::gdi_set_bk_mode);
    g("SetTextColor",             2, &Win::gdi_set_text_color);
    g("SetTextAlign",             2, &Win::gdi_text_align);
    g("SetROP2",                  2, &Win::gdi_set_rop2);
    g("SetBrushOrgEx",            4, &Win::gdi_set_brush_org_ex);
    g("GetDCOrgEx",               2, &Win::gdi_get_dc_org_ex);
    g("PtVisible",                3, &Win::k32_ret_one);
    g("LineDDA",                  6, &Win::gdi_line_dda);
    g("GetPixel",                 3, &Win::gdi_get_pixel);
    g("SetPixel",                 4, &Win::gdi_set_pixel);
    g("MoveToEx",                 4, &Win::gdi_move_to_ex);
    g("LineTo",                   3, &Win::gdi_line_to);
    g("CreatePen",                3, &Win::gdi_create_pen);
    g("CreateDCA",                4, &Win::gdi_create_dc_a);
    g("CreateICA",                4, &Win::gdi_create_dc_a);
    g("SetMapMode",               2, &Win::gdi_set_map_mode);
    g("StartDocA",                2, &Win::k32_ret_one);
    g("EndDoc",                   1, &Win::k32_ret_one);
    g("StartPage",                1, &Win::k32_ret_one);
    g("EndPage",                  1, &Win::k32_ret_one);
    g("Rectangle",                5, &Win::gdi_rectangle);
    g("CreateSolidBrush",         1, &Win::gdi_create_brush);
    g("Ellipse",                  5, &Win::gdi_ellipse);
    g("CreateRectRgn",            4, &Win::gdi_create_rect_rgn);
    g("CombineRgn",               4, &Win::gdi_combine_rgn);
    g("RectInRegion",             2, &Win::gdi_rect_in_region);
    g("GetRegionData",            3, &Win::gdi_get_region_data);
    g("GetObjectA",               3, &Win::gdi_get_object_a);
    g("GetCurrentObject",         2, &Win::k32_ret_one);
    g("GdiFlush",                 0, &Win::k32_ret_one);
    g("GdiSetBatchLimit",         1, &Win::k32_ret_one);
    g("GetCurrentPositionEx",     2, &Win::gdi_get_current_pos_ex);

    // --- Missing winmm.dll / shell32.dll / comdlg32.dll APIs ---
    auto mm = [&](const char* name, uint8_t n, ApiFn fn) { register_api("winmm.dll", name, 0, n, fn); };
    mm("timeSetEvent",           5, &Win::mm_time_set_event);
    mm("timeKillEvent",          1, &Win::mm_time_kill_event);
    mm("timeGetDevCaps",         2, &Win::mm_time_get_dev_caps);
    mm("joySetCapture",          4, &Win::mm_joy_get_dev_caps_a);
    mm("joyReleaseCapture",      1, &Win::mm_joy_get_dev_caps_a);
    mm("mixerGetNumDevs",          0, &Win::k32_ret_zero);
    mm("mmioOpenA",              3, &Win::mm_open_source);
    mm("mmioClose",              2, &Win::mmio_close);
    mm("mmioSeek",               3, &Win::mmio_seek);
    mm("mmioRead",               3, &Win::mmio_read);
    mm("mmioGetInfo",            3, &Win::mmio_info);
    mm("mmioSetInfo",            3, &Win::mmio_set_info);
    mm("mmioDescend",            4, &Win::mmio_descend);
    mm("mmioAscend",             3, &Win::mmio_ascend);
    mm("midiOutGetNumDevs",        0, &Win::k32_ret_zero);
    mm("midiOutGetDevCapsA",       3, &Win::k32_ret_two); // MMSYSERR_BADDEVICEID
    mm("joyGetNumDevs",          0, &Win::k32_ret_zero);
    mm("joyGetDevCapsA",         3, &Win::mm_joy_get_dev_caps_a);
    mm("waveOutOpen", 6, &Win::mm_wave_open);
    mm("waveOutClose", 1, &Win::mm_wave_close);
    mm("waveOutPrepareHeader", 3, &Win::mm_wave_prepare);
    mm("waveOutUnprepareHeader", 3, &Win::mm_wave_unprepare);
    mm("waveOutWrite", 3, &Win::mm_wave_write);
    mm("waveOutReset", 1, &Win::mm_wave_reset);
    mm("waveOutPause", 1, &Win::mm_wave_pause);
    mm("waveOutRestart", 1, &Win::mm_wave_restart);
    mm("waveOutSetVolume",       2, &Win::k32_ret_zero);
    mm("waveOutGetVolume",       2, &Win::mm_wave_out_get_volume);
    mm("waveOutGetID",           2, &Win::k32_ret_zero);
    register_api("winmm.dll",    "PlaySoundA",                2, 3, &Win::k32_ret_one);
    register_api("comctl32.dll", "InitCommonControls",       17, 0, &Win::k32_ret_zero);
    register_api("comctl32.dll", "InitCommonControlsEx",      0, 1, &Win::k32_ret_one);

    register_api("shell32.dll",  "FindExecutableA",           3, 3, &Win::k32_ret_zero);
    register_api("shell32.dll",  "ShellAboutA",               0, 4, &Win::k32_ret_one);
    register_api("shell32.dll",  "ShellAboutW",               0, 4, &Win::k32_ret_one);
    register_api("shell32.dll",  "SHGetPathFromIDListA",      0, 2, &Win::k32_ret_zero);
    register_api("shell32.dll",  "SHGetSpecialFolderLocation",0, 3, &Win::k32_ret_efail);
    register_api("shell32.dll",  "SHGetDesktopFolder",        0, 1, &Win::sh_get_desktop_folder);
    register_api("shell32.dll",  "SHGetFileInfoA",            0, 5, &Win::k32_ret_zero);
    register_api("shell32.dll",  "SHGetMalloc",               0, 1, &Win::sh_get_malloc);
    register_api("comdlg32.dll", "GetSaveFileNameA",          0, 1, &Win::k32_ret_zero);

    auto sp = [&](const char* name, uint8_t n, ApiFn fn) { register_api("winspool.drv", name, 0, n, fn); };
    sp("OpenPrinterA",        3, &Win::ws_open_printer_a);
    sp("ClosePrinter",        1, &Win::k32_ret_one);
    sp("EnumPrintersA",       7, &Win::ws_enum_printers_a);
    sp("DocumentPropertiesA", 6, &Win::ws_doc_properties_a);
    sp("PrinterProperties",   2, &Win::k32_ret_zero);

    auto cm = [&](const char* lbl, uint8_t n, ApiFn fn) { return register_com_method(lbl, n, fn); };
    const uint32_t sh_qi  = cm("SH::QI", 3, &Win::k32_ret_efail);
    const uint32_t sh_add = cm("SH::AddRef", 1, &Win::k32_ret_one);
    const uint32_t sh_rel = cm("SH::Release", 1, &Win::k32_ret_zero);
    _vt_shfolder = alloc_com_vtable({
        sh_qi, sh_add, sh_rel,
        cm("IShellFolder::ParseDisplayName", 7, &Win::k32_ret_efail),
        cm("IShellFolder::EnumObjects",      4, &Win::sh_folder_enum),
        cm("IShellFolder::BindToObject",     5, &Win::k32_ret_efail),
        cm("IShellFolder::BindToStorage",    5, &Win::k32_ret_efail),
        cm("IShellFolder::CompareIDs",       4, &Win::k32_ret_zero),
        cm("IShellFolder::CreateViewObject", 4, &Win::k32_ret_efail),
        cm("IShellFolder::GetAttributesOf",  4, &Win::k32_ret_efail),
        cm("IShellFolder::GetUIObjectOf",    7, &Win::k32_ret_efail),
        cm("IShellFolder::GetDisplayNameOf", 4, &Win::k32_ret_efail),
        cm("IShellFolder::SetNameOf",        6, &Win::k32_ret_efail),
    });
    _vt_shmalloc = alloc_com_vtable({
        sh_qi, sh_add, sh_rel,
        cm("IMalloc::Alloc",        2, &Win::sh_malloc_alloc),
        cm("IMalloc::Realloc",      3, &Win::sh_malloc_realloc),
        cm("IMalloc::Free",         2, &Win::sh_malloc_free),
        cm("IMalloc::GetSize",      2, &Win::sh_malloc_get_size),
        cm("IMalloc::DidAlloc",     2, &Win::k32_ret_one),
        cm("IMalloc::HeapMinimize", 1, &Win::k32_ret_zero),
    });
    _vt_shenum = alloc_com_vtable({
        sh_qi, sh_add, sh_rel,
        cm("IEnumIDList::Next",  4, &Win::sh_enum_next),
        cm("IEnumIDList::Skip",  2, &Win::k32_ret_one),
        cm("IEnumIDList::Reset", 1, &Win::k32_ret_zero),
        cm("IEnumIDList::Clone", 2, &Win::k32_ret_efail),
    });
    const uint32_t sl_qi = cm("IShellLink::QI", 3, &Win::sh_link_qi);
    _vt_shlink = alloc_com_vtable({
        sl_qi, sh_add, sh_rel,
        cm("IShellLink::GetPath",             5, &Win::k32_ret_zero),
        cm("IShellLink::GetIDList",           2, &Win::k32_ret_zero),
        cm("IShellLink::SetIDList",           2, &Win::k32_ret_zero),
        cm("IShellLink::GetDescription",      3, &Win::k32_ret_zero),
        cm("IShellLink::SetDescription",      2, &Win::k32_ret_zero),
        cm("IShellLink::GetWorkingDirectory", 3, &Win::k32_ret_zero),
        cm("IShellLink::SetWorkingDirectory", 2, &Win::k32_ret_zero),
        cm("IShellLink::GetArguments",        3, &Win::k32_ret_zero),
        cm("IShellLink::SetArguments",        2, &Win::k32_ret_zero),
        cm("IShellLink::GetHotkey",           2, &Win::k32_ret_zero),
        cm("IShellLink::SetHotkey",           2, &Win::k32_ret_zero),
        cm("IShellLink::GetShowCmd",          2, &Win::k32_ret_zero),
        cm("IShellLink::SetShowCmd",          2, &Win::k32_ret_zero),
        cm("IShellLink::GetIconLocation",     4, &Win::k32_ret_zero),
        cm("IShellLink::SetIconLocation",     3, &Win::k32_ret_zero),
        cm("IShellLink::SetRelativePath",     3, &Win::k32_ret_zero),
        cm("IShellLink::Resolve",             3, &Win::k32_ret_zero),
        cm("IShellLink::SetPath",             2, &Win::k32_ret_zero),
    });
    _vt_shpersist = alloc_com_vtable({
        sl_qi, sh_add, sh_rel,
        cm("IPersistFile::GetClassID",    2, &Win::k32_ret_zero),
        cm("IPersistFile::IsDirty",       1, &Win::k32_ret_one),
        cm("IPersistFile::Load",          3, &Win::k32_ret_zero),
        cm("IPersistFile::Save",          3, &Win::sh_persist_save),
        cm("IPersistFile::SaveCompleted", 2, &Win::k32_ret_zero),
        cm("IPersistFile::GetCurFile",    2, &Win::k32_ret_efail),
    });
}

// ============================================================================
// crtdll / msvcrt implementations
uint32_t Win::crt_malloc(Machine&, abi::x86::VmRegs& r) {
    return heap_alloc(arg(r, 0), false);
}

uint32_t Win::crt_calloc(Machine&, abi::x86::VmRegs& r) {
    const uint64_t size = uint64_t{arg(r, 0)} * arg(r, 1);
    return size > 0xffffffffu ? 0 : heap_alloc(static_cast<uint32_t>(size), true);
}

uint32_t Win::crt_realloc(Machine&, abi::x86::VmRegs& r) {
    const uint32_t ptr = arg(r, 0), size = arg(r, 1);
    if (!ptr) return heap_alloc(size, false);
    if (size) return heap_realloc(ptr, size, false);
    (void)heap_free(ptr);
    return 0;
}

uint32_t Win::crt_controlfp(Machine&, abi::x86::VmRegs&) { return 0x0009001Fu; }
uint32_t Win::crt_p_fmode(Machine&, abi::x86::VmRegs&) { return _crt_fmode_va; }
uint32_t Win::crt_p_commode(Machine&, abi::x86::VmRegs&) { return _crt_commode_va; }

uint32_t Win::crt_getmainargs(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t pargc = arg(regs, 0);
    const uint32_t pargv = arg(regs, 1);
    const uint32_t penvp = arg(regs, 2);
    const uint32_t argv_va = heap_alloc(16u, true);
    const uint32_t envp_va = heap_alloc(8u, true);
    if (argv_va) { wr32(argv_va, _cmdline_va); wr32(argv_va + 4u, 0u); }
    if (envp_va) wr32(envp_va, 0u);
    if (pargc) wr32(pargc, 1u);
    if (pargv) wr32(pargv, argv_va);
    if (penvp) wr32(penvp, envp_va);
    return 0u;
}

uint32_t Win::crt_srand(Machine&, abi::x86::VmRegs& regs) {
    _crt_rand_seed = arg(regs, 0);
    return 0u;
}

uint32_t Win::crt_rand(Machine&, abi::x86::VmRegs&) {
    _crt_rand_seed = _crt_rand_seed * 214013u + 2531011u;
    return (_crt_rand_seed >> 16) & 0x7FFFu;
}

uint32_t Win::crt_time(Machine&, abi::x86::VmRegs& regs) {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    const uint32_t t = static_cast<uint32_t>(ts.tv_sec ? ts.tv_sec : 1700000000u);
    if (const uint32_t out = arg(regs, 0)) wr32(out, t);
    return t;
}

uint32_t Win::crt_exit(Machine& m, abi::x86::VmRegs& regs) {
    _exit_code = static_cast<int>(arg(regs, 0));
    m.stop(Machine::Stop::kPowerOff);
    return 0u;
}

uint32_t Win::k32_lstrlen_w(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if (!va) return 0u;
    uint32_t n = 0;
    while (n < 65536u && gptr(va + n * 2u, 2u) && rd16(va + n * 2u) != 0u) ++n;
    return n;
}

// ============================================================================

uint32_t Win::crt_strupr(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if (!va || va >= _arena_size) return 0;
    for (uint32_t i = 0; i < 65536u && va + i < _arena_size; ++i) {
        const uint8_t c = rd8(va + i);
        if (!c) break;
        if (c >= 'a' && c <= 'z') wr8(va + i, static_cast<uint8_t>(c - 'a' + 'A'));
    }
    return va;
}

uint32_t Win::crt_stricmp(Machine&, abi::x86::VmRegs& regs) {
    const std::string a = read_cstr(arg(regs, 0));
    const std::string b = read_cstr(arg(regs, 1));
    size_t i = 0;
    for (; i < a.size() && i < b.size(); ++i) {
        const int d = ci_cmp_char(a[i], b[i]);
        if (d != 0) return static_cast<uint32_t>(d);
    }
    if (i < a.size()) return 1u;
    if (i < b.size()) return 0xFFFFFFFFu;
    return 0u;
}

uint32_t Win::crt_strnicmp(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t n = arg(regs, 2);
    const std::string a = read_cstr(arg(regs, 0), n);
    const std::string b = read_cstr(arg(regs, 1), n);
    for (size_t i = 0; i < n; ++i) {
        const char ca = i < a.size() ? a[i] : '\0';
        const char cb = i < b.size() ? b[i] : '\0';
        const int d = ci_cmp_char(ca, cb);
        if (d != 0) return static_cast<uint32_t>(d);
        if (ca == '\0') break;
    }
    return 0u;
}

uint32_t Win::crt_strncmp(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t n = arg(regs, 2);
    const std::string a = read_cstr(arg(regs, 0), n);
    const std::string b = read_cstr(arg(regs, 1), n);
    return static_cast<uint32_t>(strncmp(a.c_str(), b.c_str(), n));
}

uint32_t Win::crt_strpbrk(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t s_va = arg(regs, 0);
    const std::string accept = read_cstr(arg(regs, 1));
    if (!s_va || s_va >= _arena_size) return 0u;
    for (uint32_t i = 0; i < 65536u && s_va + i < _arena_size; ++i) {
        const char c = static_cast<char>(rd8(s_va + i));
        if (!c) return 0u;
        if (accept.find(c) != std::string::npos) return s_va + i;
    }
    return 0u;
}

uint32_t Win::crt_strstr(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hay_va = arg(regs, 0);
    const std::string hay = read_cstr(hay_va);
    const std::string ndl = read_cstr(arg(regs, 1));
    if (ndl.empty()) return hay_va;
    const size_t pos = hay.find(ndl);
    return pos == std::string::npos ? 0u : (hay_va + static_cast<uint32_t>(pos));
}

uint32_t Win::crt_strtol(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t s_va = arg(regs, 0);
    const uint32_t end_va = arg(regs, 1);
    const int base = static_cast<int>(arg(regs, 2));
    const std::string s = read_cstr(s_va);
    char* endp = nullptr;
    const long v = strtol(s.c_str(), &endp, base);
    if (end_va) wr32(end_va, s_va + static_cast<uint32_t>(endp - s.c_str()));
    return static_cast<uint32_t>(static_cast<int32_t>(v));
}

uint32_t Win::crt_strtoul(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t s_va = arg(regs, 0);
    const uint32_t end_va = arg(regs, 1);
    const int base = static_cast<int>(arg(regs, 2));
    const std::string s = read_cstr(s_va);
    char* endp = nullptr;
    const unsigned long v = strtoul(s.c_str(), &endp, base);
    if (end_va) wr32(end_va, s_va + static_cast<uint32_t>(endp - s.c_str()));
    return static_cast<uint32_t>(v);
}

uint32_t Win::crt_toupper(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t c = arg(regs, 0);
    return (c >= 'a' && c <= 'z') ? (c - 'a' + 'A') : c;
}

uint32_t Win::crt_wcslen(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if (!va) return 0u;
    uint32_t n = 0;
    while (rd16(va + n * 2u) != 0u && n < 65536u) ++n;
    return n;
}

uint32_t Win::crt_wcstombs(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 0);
    const std::string s = read_wstr_ascii(arg(regs, 1));
    const uint32_t cap = arg(regs, 2);
    if (!dst) return static_cast<uint32_t>(s.size());
    return write_cstr(dst, cap, s);
}

uint32_t Win::crt_fullpath(Machine&, abi::x86::VmRegs& regs) {
    uint32_t dst = arg(regs, 0);
    const std::string rel = read_cstr(arg(regs, 1));
    uint32_t cap = arg(regs, 2);
    std::string full;
    if (rel.size() >= 2 && rel[1] == ':') full = rel;
    else if (!rel.empty() && (rel[0] == '\\' || rel[0] == '/')) {
        full.push_back(_cur_drive);
        full.push_back(':');
        full += rel;
    } else {
        full = _win_cwd;
        if (!full.empty() && full.back() != '\\') full.push_back('\\');
        full += rel;
    }
    for (char& c : full) if (c == '/') c = '\\';
    if (!dst) {
        cap = static_cast<uint32_t>(full.size() + 1u);
        dst = heap_alloc(cap, false);
        if (!dst) return 0u;
    }
    write_cstr(dst, cap, full);
    return dst;
}

uint32_t Win::crt_vsprintf(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 0);
    const std::string fmt = read_cstr(arg(regs, 1));
    const uint32_t ap = arg(regs, 2);
    const std::string out = format_guest_printf(*this, fmt, ap);
    return write_cstr(dst, 4096u, out);
}

// ============================================================================
// Extended kernel32 & advapi32
// ============================================================================

uint32_t Win::k32_set_handle_count(Machine&, abi::x86::VmRegs& regs) { return arg(regs, 0); }

uint32_t Win::k32_lstrcpyn_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 0);
    const std::string src = read_cstr(arg(regs, 1));
    const uint32_t cap = arg(regs, 2);
    if (dst && cap) write_cstr(dst, cap, src);
    return dst;
}

uint32_t Win::k32_set_end_of_file(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 0), HandleKind::kFile);
    if (!h || h->fd < 0) return 0u;
    const off_t cur = ::lseek(h->fd, 0, SEEK_CUR);
    return (cur >= 0 && ::ftruncate(h->fd, cur) == 0) ? 1u : 0u;
}

uint32_t Win::k32_get_temp_path_a(Machine&, abi::x86::VmRegs& regs) {
    // A fresh guest drive has no Windows installation to provide this directory.
    (void)win_mkdir("C:\\TEMP");
    return write_cstr(arg(regs, 1), arg(regs, 0), "C:\\TEMP\\");
}

uint32_t Win::k32_get_temp_filename_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string dir = read_cstr(arg(regs, 0));
    const std::string pfx = read_cstr(arg(regs, 1));
    const uint32_t uniq = arg(regs, 2) ? arg(regs, 2) : _temp_seq++;
    const uint32_t out = arg(regs, 3);
    char buf[128]{};
    snprintf(buf, sizeof(buf), "%s%s%s%04X.TMP", dir.c_str(),
             (!dir.empty() && dir.back() != '\\') ? "\\" : "", pfx.substr(0, 3).c_str(), uniq & 0xFFFFu);
    write_cstr(out, 260u, buf);
    return uniq;
}

uint32_t Win::k32_get_logical_drives_str_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t cap = arg(regs, 0);
    const uint32_t buf = arg(regs, 1);
    static constexpr char kDrives[] = "C:\\\0D:\\\0";
    const uint32_t len = sizeof(kDrives) - 1u; // 8 bytes including final double NUL -> returns 8
    if (buf && cap >= len + 1u) {
        if (uint8_t* p = gptr(buf, len + 1u)) memcpy(p, kDrives, len + 1u);
    }
    return len;
}

uint32_t Win::k32_mul_div(Machine&, abi::x86::VmRegs& regs) {
    const int64_t a = static_cast<int32_t>(arg(regs, 0));
    const int64_t b = static_cast<int32_t>(arg(regs, 1));
    const int64_t c = static_cast<int32_t>(arg(regs, 2));
    if (c == 0) return 0xFFFFFFFFu;
    const int64_t prod = a * b;
    const int64_t half = (c >= 0 ? c : -c) / 2;
    const int64_t adj = (prod >= 0) ? half : -half;
    const int64_t res = (prod + adj) / c;
    if (res < -2147483648ll || res > 2147483647ll) return 0xFFFFFFFFu;
    return static_cast<uint32_t>(static_cast<int32_t>(res));
}

uint32_t Win::k32_get_env_strings_w(Machine&, abi::x86::VmRegs&) {
    if (!_env_w_va) {
        _env_w_va = heap_alloc(256u, true);
        if (_env_w_va) {
            static constexpr char kEnv[] = "PATH=C:\\\0WINDIR=C:\\WINDOWS\0";
            for (size_t i = 0; i < sizeof(kEnv); ++i) {
                wr16(_env_w_va + static_cast<uint32_t>(i) * 2u, static_cast<uint8_t>(kEnv[i]));
            }
        }
    }
    return _env_w_va;
}

uint32_t Win::k32_find_resource_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hmod = arg(regs, 0);
    const uint32_t name_arg = arg(regs, 1);
    const uint32_t type_arg = arg(regs, 2);
    std::string rname, tname;
    uint32_t nid = 0, tid = 0;
    if (name_arg < 0x10000u) nid = name_arg; else rname = read_cstr(name_arg);
    if (type_arg < 0x10000u) tid = type_arg; else tname = read_cstr(type_arg);
    uint32_t sz = 0;
    const uint32_t va = find_pe_resource(hmod, tid, tname, nid, rname, sz);
    if (!va) { set_last_error(1813u); return 0u; }
    HandleObj obj;
    obj.kind = HandleKind::kResource;
    obj.aux0 = va;
    obj.aux1 = sz;
    return alloc_handle(std::move(obj));
}

uint32_t Win::k32_load_resource(Machine&, abi::x86::VmRegs& regs) { return arg(regs, 1); }

uint32_t Win::k32_lock_resource(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 0), HandleKind::kResource);
    return h ? h->aux0 : 0u;
}

uint32_t Win::k32_sizeof_resource(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 1), HandleKind::kResource);
    return h ? h->aux1 : 0u;
}

uint32_t Win::k32_compare_string_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t flags = arg(regs, 1);
    const int32_t c1 = static_cast<int32_t>(arg(regs, 3));
    const int32_t c2 = static_cast<int32_t>(arg(regs, 5));
    const std::string s1 = read_cstr(arg(regs, 2), c1 >= 0 ? static_cast<size_t>(c1) : 4096u);
    const std::string s2 = read_cstr(arg(regs, 4), c2 >= 0 ? static_cast<size_t>(c2) : 4096u);
    const bool nocase = (flags & 1u) != 0u;
    const std::string a = nocase ? to_lower(s1) : s1;
    const std::string b = nocase ? to_lower(s2) : s2;
    return a < b ? 1u : (a > b ? 3u : 2u); // CSTR_LESS_THAN=1, EQUAL=2, GREATER_THAN=3
}

uint32_t Win::k32_compare_string_w(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t flags = arg(regs, 1);
    const int32_t c1 = static_cast<int32_t>(arg(regs, 3));
    const int32_t c2 = static_cast<int32_t>(arg(regs, 5));
    const std::string s1 = read_wstr_ascii(arg(regs, 2), c1 >= 0 ? static_cast<size_t>(c1) : 2048u);
    const std::string s2 = read_wstr_ascii(arg(regs, 4), c2 >= 0 ? static_cast<size_t>(c2) : 2048u);
    const bool nocase = (flags & 1u) != 0u;
    const std::string a = nocase ? to_lower(s1) : s1;
    const std::string b = nocase ? to_lower(s2) : s2;
    return a < b ? 1u : (a > b ? 3u : 2u);
}

uint32_t Win::k32_lcmap_string_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t flags = arg(regs, 1);
    const int32_t slen = static_cast<int32_t>(arg(regs, 3));
    std::string s = read_cstr(arg(regs, 2), slen >= 0 ? static_cast<size_t>(slen) : 4096u);
    const uint32_t dst = arg(regs, 4);
    const uint32_t dlen = arg(regs, 5);
    if (flags & 0x0100u) s = to_lower(s);
    else if (flags & 0x0200u) for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    const uint32_t need = static_cast<uint32_t>(s.size() + (slen < 0 ? 1u : 0u));
    if (!dst || !dlen) return need;
    write_cstr(dst, dlen, s);
    return need < dlen ? need : dlen;
}

uint32_t Win::k32_lcmap_string_w(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t flags = arg(regs, 1);
    const int32_t slen = static_cast<int32_t>(arg(regs, 3));
    std::string s = read_wstr_ascii(arg(regs, 2), slen >= 0 ? static_cast<size_t>(slen) : 2048u);
    const uint32_t dst = arg(regs, 4);
    const uint32_t dlen = arg(regs, 5);
    if (flags & 0x0100u) s = to_lower(s);
    else if (flags & 0x0200u) for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    const uint32_t need = static_cast<uint32_t>(s.size() + (slen < 0 ? 1u : 0u));
    if (!dst || !dlen) return need;
    write_wstr_ascii(dst, dlen, s);
    return need < dlen ? need : dlen;
}

static uint16_t ascii_ctype1(unsigned char c) {
    uint16_t t = 0;
    if (c >= 'A' && c <= 'Z') t |= 0x0001u | 0x0100u;
    if (c >= 'a' && c <= 'z') t |= 0x0002u | 0x0100u;
    if (c >= '0' && c <= '9') t |= 0x0004u | 0x0080u;
    if ((c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) t |= 0x0080u;
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') t |= 0x0008u;
    if (c == ' ' || c == '\t') t |= 0x0040u;
    if (c < 0x20 || c == 0x7F) t |= 0x0020u;
    if ((c >= 0x21 && c <= 0x2F) || (c >= 0x3A && c <= 0x40) || (c >= 0x5B && c <= 0x60) || (c >= 0x7B && c <= 0x7E)) t |= 0x0010u;
    return t;
}

uint32_t Win::k32_get_string_type_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t src = arg(regs, 2);
    int32_t len = static_cast<int32_t>(arg(regs, 3));
    const uint32_t out = arg(regs, 4);
    if (!src || !out) return 0u;
    const size_t req = len >= 0 ? (static_cast<size_t>(len) < 65536u ? static_cast<size_t>(len) : 65536u) : 4096u;
    const std::string s = read_cstr(src, req);
    const size_t n = len >= 0 ? req : (s.size() + 1u);
    if (n > 0 && !gptr(out, static_cast<uint32_t>(n * 2u))) return 0u;
    for (size_t i = 0; i < n; ++i) {
        wr16(out + static_cast<uint32_t>(i) * 2u, ascii_ctype1(i < s.size() ? static_cast<unsigned char>(s[i]) : 0u));
    }
    return 1u;
}

uint32_t Win::k32_get_string_type_w(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t src = arg(regs, 1);
    int32_t len = static_cast<int32_t>(arg(regs, 2));
    const uint32_t out = arg(regs, 3);
    if (!src || !out) return 0u;
    const size_t req = len >= 0 ? (static_cast<size_t>(len) < 65536u ? static_cast<size_t>(len) : 65536u) : 2048u;
    const std::string s = read_wstr_ascii(src, req);
    const size_t n = len >= 0 ? req : (s.size() + 1u);
    if (n > 0 && !gptr(out, static_cast<uint32_t>(n * 2u))) return 0u;
    for (size_t i = 0; i < n; ++i) {
        wr16(out + static_cast<uint32_t>(i) * 2u, ascii_ctype1(i < s.size() ? static_cast<unsigned char>(s[i]) : 0u));
    }
    return 1u;
}

uint32_t Win::k32_get_locale_info_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t lctype = arg(regs, 1) & 0xFFFFu;
    const uint32_t dst = arg(regs, 2);
    const uint32_t cap = arg(regs, 3);
    const char* val = "1252";
    if (lctype == 0x000Eu) val = ".";
    else if (lctype == 0x000Fu) val = ",";
    else if (lctype == 0x0002u) val = "English (United States)";
    const uint32_t need = static_cast<uint32_t>(strlen(val) + 1u);
    if (!dst || !cap) return need;
    write_cstr(dst, cap, val);
    return need;
}

uint32_t Win::k32_get_locale_info_w(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 2);
    const uint32_t cap = arg(regs, 3);
    const char* val = "1252";
    const uint32_t need = static_cast<uint32_t>(strlen(val) + 1u);
    if (!dst || !cap) return need;
    write_wstr_ascii(dst, cap, val);
    return need;
}

uint32_t Win::k32_get_tz_info(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if (uint8_t* p = gptr(va, 172u)) memset(p, 0, 172u);
    return 0u; // TIME_ZONE_ID_UNKNOWN
}

uint32_t Win::k32_ft_to_local_ft(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t in = arg(regs, 0), out = arg(regs, 1);
    if (!in || !out) return 0u;
    wr32(out + 0u, rd32(in + 0u));
    wr32(out + 4u, rd32(in + 4u));
    return 1u;
}

uint32_t Win::k32_ft_to_systime(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t in = arg(regs, 0), out = arg(regs, 1);
    if (!in || !out || !gptr(in, 8u) || !gptr(out, 16u)) return 0u;
    const uint64_t ft = static_cast<uint64_t>(rd32(in)) | (static_cast<uint64_t>(rd32(in + 4u)) << 32);
    const uint64_t total_sec = ft / 10'000'000ull;
    const uint16_t msec = static_cast<uint16_t>((ft % 10'000'000ull) / 10'000ull);
    const uint64_t days_1601 = total_sec / 86400ull;
    const uint32_t rem_sec = static_cast<uint32_t>(total_sec % 86400ull);
    const uint16_t dow = static_cast<uint16_t>((days_1601 + 1ull) % 7ull); // 1601-01-01 was Monday

    // Convert days since 1601-01-01 -> civil Gregorian date (Howard Hinnant algorithm)
    int64_t z = static_cast<int64_t>(days_1601) - 134774 + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const uint32_t doe = static_cast<uint32_t>(z - era * 146097);
    const uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint32_t mp = (5u * doy + 2u) / 153u;
    const uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
    const uint32_t m = mp < 10u ? mp + 3u : mp - 9u;
    y += (m <= 2u);

    wr16(out + 0u, static_cast<uint16_t>(y));
    wr16(out + 2u, static_cast<uint16_t>(m));
    wr16(out + 4u, dow);
    wr16(out + 6u, static_cast<uint16_t>(d));
    wr16(out + 8u, static_cast<uint16_t>(rem_sec / 3600u));
    wr16(out + 10u, static_cast<uint16_t>((rem_sec % 3600u) / 60u));
    wr16(out + 12u, static_cast<uint16_t>(rem_sec % 60u));
    wr16(out + 14u, msec);
    return 1u;
}

uint32_t Win::k32_systime_to_ft(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t in = arg(regs, 0), out = arg(regs, 1);
    if (!in || !out || !gptr(in, 16u) || !gptr(out, 8u)) return 0u;
    int64_t y = rd16(in + 0u);
    const uint32_t m = rd16(in + 2u);
    const uint32_t d = rd16(in + 6u);
    const uint32_t hr = rd16(in + 8u);
    const uint32_t mn = rd16(in + 10u);
    const uint32_t sc = rd16(in + 12u);
    const uint32_t ms = rd16(in + 14u);
    if (y < 1601 || m < 1u || m > 12u || d < 1u || d > 31u) return 0u;

    y -= (m <= 2u);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const uint32_t yoe = static_cast<uint32_t>(y - era * 400);
    const uint32_t doy = (153u * (m > 2u ? m - 3u : m + 9u) + 2u) / 5u + d - 1u;
    const uint32_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    const int64_t unix_days = era * 146097 + static_cast<int64_t>(doe) - 719468;
    const int64_t days_1601 = unix_days + 134774;
    if (days_1601 < 0) return 0u;
    const uint64_t total_sec = static_cast<uint64_t>(days_1601) * 86400ull +
                               static_cast<uint64_t>(hr) * 3600ull +
                               static_cast<uint64_t>(mn) * 60ull + sc;
    const uint64_t ft = total_sec * 10'000'000ull + static_cast<uint64_t>(ms) * 10'000ull;
    wr32(out + 0u, static_cast<uint32_t>(ft & 0xFFFFFFFFu));
    wr32(out + 4u, static_cast<uint32_t>(ft >> 32));
    return 1u;
}

uint32_t Win::k32_compare_ft(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t a = arg(regs, 0), b = arg(regs, 1);
    const uint64_t va = static_cast<uint64_t>(rd32(a)) | (static_cast<uint64_t>(rd32(a + 4u)) << 32);
    const uint64_t vb = static_cast<uint64_t>(rd32(b)) | (static_cast<uint64_t>(rd32(b + 4u)) << 32);
    return va < vb ? 0xFFFFFFFFu : (va > vb ? 1u : 0u);
}

uint32_t Win::k32_format_message_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 4);
    const uint32_t cap = arg(regs, 5);
    const uint32_t flags = arg(regs, 0);
    std::string msg = "Win32 error";
    if (flags & 0x800u /* FORMAT_MESSAGE_FROM_HMODULE */) {
        const uint32_t id = arg(regs, 2);
        uint32_t size = 0;
        const uint32_t va = find_pe_resource(arg(regs, 1), 11u /* RT_MESSAGETABLE */, {}, 1u, {}, size);
        std::string pattern;
        bool found = false;
        if (va && size >= 4u && gptr(va, size) && rd32(va) <= (size - 4u) / 12u) {
            const uint32_t nblocks = rd32(va);
            for (uint32_t i = 0; i < nblocks; ++i) {
                const uint32_t block = va + 4u + i * 12u;
                const uint32_t low = rd32(block);
                const uint32_t high = rd32(block + 4u);
                if (id < low || id > high) continue;
                uint32_t off = rd32(block + 8u);
                for (uint32_t n = low; off <= size - 4u; ++n) {
                    const uint32_t len = rd16(va + off);
                    if (len < 4u || len > size - off) break;
                    if (n == id) {
                        found = true;
                        const uint32_t step = (rd16(va + off + 2u) & 1u) ? 2u : 1u;
                        for (uint32_t j = 4; j + step <= len; j += step) {
                            const uint32_t pos = va + off + j;
                            const uint16_t ch = step == 2u ? rd16(pos) : rd8(pos);
                            const char c = ch <= 255u ? static_cast<char>(ch) : '?';
                            if (!c) break;
                            pattern += c;
                        }
                        break;
                    }
                    if (n == high) break;
                    off += len;
                }
                break;
            }
        }
        if (!found) {
            set_last_error(317u /* ERROR_MR_MID_NOT_FOUND */);
            return 0;
        }
        // On x86 the va_list points at consecutive 32-bit string arguments.
        const uint32_t list = arg(regs, 6);
        const uint32_t args = (flags & 0x2000u /* FORMAT_MESSAGE_ARGUMENT_ARRAY */) ? list : (list ? rd32(list) : 0u);
        msg.clear();
        for (size_t i = 0; i < pattern.size(); ++i) {
            if (pattern[i] != '%' || i + 1 == pattern.size() || (flags & 0x200u)) {
                msg += pattern[i];
                continue;
            }
            const char code = pattern[++i];
            if (code == '0') break;
            if (code >= '1' && code <= '9') {
                unsigned index = code - '1';
                if (i + 1 < pattern.size() && pattern[i + 1] >= '0' && pattern[i + 1] <= '9')
                    index = (index + 1) * 10 + (pattern[++i] - '0') - 1;
                if (!args || !gptr(args, (index + 1) * 4u)) return 0;
                msg += read_cstr(rd32(args + index * 4u), 65535u);
                if (msg.size() > 65535u) return 0;
            } else if (code == 'n') msg += "\r\n";
            else msg += code;
        }
    }
    if (flags & 0x100u /* FORMAT_MESSAGE_ALLOCATE_BUFFER */) {
        if (!dst || !gptr(dst, 4u) || cap > _arena_size) return 0;
        const uint32_t size = std::max(cap, static_cast<uint32_t>(msg.size() + 1u));
        const uint32_t text = heap_alloc(size, true);
        wr32(dst, text);
        return text ? write_cstr(text, size, msg) : 0u;
    }
    return write_cstr(dst, cap, msg);
}

uint32_t Win::k32_get_profile_int_a(Machine&, abi::x86::VmRegs& regs) { return arg(regs, 2); }

uint32_t Win::k32_create_thread(Machine&, abi::x86::VmRegs& regs) {
    constexpr size_t kMaxThreads = 256u;
    const uint32_t req_stack = arg(regs, 1);
    const uint32_t start_va  = arg(regs, 2);
    const uint32_t param     = arg(regs, 3);
    const uint32_t flags     = arg(regs, 4);
    const uint32_t tid_va    = arg(regs, 5);
    if (!start_va || _threads.size() >= kMaxThreads) return 0u;
    if (req_stack > 16u * 1024u * 1024u) return 0u;

    const uint32_t stack_sz = req_stack >= 262144u ? ((req_stack + 4095u) & ~4095u) : 262144u;
    const uint32_t stack_base = vm_alloc(0, stack_sz, 4096u);
    const uint32_t teb_va = vm_alloc(0, _hw_vmx_svm ? 8192u : 4096u, 4096u);
    if (!stack_base || !teb_va) {
        if (stack_base) (void)vm_free(stack_base);
        if (teb_va) (void)vm_free(teb_va);
        return 0u;
    }

    const uint32_t tid = _next_tid++;
    const uint32_t stack_top = stack_base + stack_sz - 16u;
    wr32(teb_va + 0x00u, 0xFFFFFFFFu);
    wr32(teb_va + 0x04u, stack_top);
    wr32(teb_va + 0x08u, stack_base);
    wr32(teb_va + 0x18u, teb_va);
    wr32(teb_va + 0x20u, 1000u);
    wr32(teb_va + 0x24u, tid);
    wr32(teb_va + 0x30u, kPebVa);

    // Push stdcall ThreadProc(param) frame returning to _thread_exit_stub_va
    uint32_t sp = stack_top;
    sp -= 4u; wr32(sp, param);
    sp -= 4u; wr32(sp, _thread_exit_stub_va);

    const size_t tidx = _threads.size();
    const uint16_t fs_sel = alloc_teb_selector(teb_va);
    if (!fs_sel) {
        (void)vm_free(stack_base);
        (void)vm_free(teb_va);
        return 0u;
    }

    GuestThread gt;
    gt.tid = tid;
    gt.stack_base = stack_base;
    gt.stack_size = stack_sz;
    gt.teb_va = teb_va;
    if (_hw_vmx_svm) {
        gt.fx_va = teb_va + 4096u;
        wr16(gt.fx_va, 0x37fu); // initial x87 control word
        wr32(gt.fx_va + 24u, 0x1f80u); // initial MXCSR
    }
    gt.fs_sel = fs_sel;
    gt.regs = regs;
    gt.regs.rip = start_va;
    gt.regs.rsp = sp;
    gt.regs.rax = gt.regs.rbx = gt.regs.rcx = gt.regs.rdx = 0;
    gt.regs.rsi = gt.regs.rdi = gt.regs.rbp = 0;
    gt.regs.fs = {fs_sel, _fs_attrib, 0x00000FFFu, teb_va};
    gt.tls_vals.assign(_tls_used.size(), 0u);
    gt.suspend_count = (flags & 0x4u /* CREATE_SUSPENDED */) ? 1u : 0u;
    gt.alive = true;

    HandleObj obj;
    obj.kind = HandleKind::kThread;
    obj.aux0 = static_cast<uint32_t>(tidx);
    obj.aux1 = tid;
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) {
        (void)vm_free(stack_base);
        (void)vm_free(teb_va);
        return 0u;
    }
    gt.handle = h;
    _threads.push_back(std::move(gt));
    if (tid_va) wr32(tid_va, tid);
    return h;
}

uint32_t Win::k32_exit_thread(Machine& machine, abi::x86::VmRegs& regs) {
    exit_current_thread(machine, regs, arg(regs, 0));
    return 0u;
}

uint32_t Win::k32_resume_thread(Machine& machine, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 0), HandleKind::kThread);
    if (!h || h->aux0 >= _threads.size()) return 0xFFFFFFFFu;
    GuestThread& gt = _threads[h->aux0];
    const uint32_t prev = gt.suspend_count;
    if (gt.suspend_count > 0u) --gt.suspend_count;
    if (prev == 1u) {
        regs.rax = prev;
        (void)yield_thread(machine, regs, false, h->aux0);
    }
    return prev;
}

uint32_t Win::k32_suspend_thread(Machine& machine, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 0), HandleKind::kThread);
    if (!h || h->aux0 >= _threads.size()) return 0xFFFFFFFFu;
    GuestThread& gt = _threads[h->aux0];
    const uint32_t prev = gt.suspend_count;
    ++gt.suspend_count;
    if (h->aux0 == _cur_thread) {
        regs.rax = prev;
        (void)yield_thread(machine, regs, true);
    }
    return prev;
}

uint32_t Win::k32_open_event_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string name = to_lower(read_cstr(arg(regs, 2)));
    if (!name.empty()) {
        for (size_t i = 1; i < _handles.size(); ++i) {
            if (_handles[i].kind == HandleKind::kEvent && _handles[i].str0 == name) {
                return static_cast<uint32_t>((i << 2) + 0x100u);
            }
        }
    }
    set_last_error(2u /* ERROR_FILE_NOT_FOUND */);
    return 0u;
}

uint32_t Win::k32_wait_multiple(Machine& machine, abi::x86::VmRegs& regs) {
    const uint32_t count = arg(regs, 0);
    const uint32_t arr = arg(regs, 1);
    const bool wait_all = arg(regs, 2) != 0u;
    const uint32_t ms = arg(regs, 3);
    pump_window_events();
    mix_dsound_audio();
    if (count > 0 && arr) {
        const uint32_t n = count < 64u ? count : 64u;
        auto is_signaled = [&](uint32_t hv) -> bool {
            HandleObj* h = get_handle(hv);
            if (!h) return true;
            if (h->kind == HandleKind::kThread) return !(h->aux0 < _threads.size() && !_threads[h->aux0].exited);
            if (h->kind == HandleKind::kEvent) return h->flag1;
            if (h->kind == HandleKind::kSemaphore) return h->aux0 > 0u;
            return true;
        };
        auto consume = [&](uint32_t hv) {
            if (HandleObj* h = get_handle(hv)) {
                if (h->kind == HandleKind::kEvent && !h->flag0) h->flag1 = false;
                else if (h->kind == HandleKind::kSemaphore && h->aux0 > 0u) --h->aux0;
            }
        };
        if (wait_all) {
            bool all_ok = true;
            for (uint32_t i = 0; i < n; ++i) {
                if (!is_signaled(rd32(arr + i * 4u))) { all_ok = false; break; }
            }
            if (all_ok) {
                for (uint32_t i = 0; i < n; ++i) consume(rd32(arr + i * 4u));
                return 0u;
            }
        } else {
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t hv = rd32(arr + i * 4u);
                if (is_signaled(hv)) {
                    consume(hv);
                    return i;
                }
            }
        }
        if (ms == 0) return 0x00000102u; // WAIT_TIMEOUT
        if (_threads.size() > 1u) {
            regs.rax = 0u;
            GuestThread& cur = _threads[_cur_thread];
            cur.wait_handle = 0u;
            cur.wait_handles.clear();
            cur.wait_handles.reserve(n);
            for (uint32_t i = 0; i < n; ++i) cur.wait_handles.push_back(rd32(arr + i * 4u));
            cur.wait_all = wait_all;
            cur.wait_deadline_ns = (ms == 0xFFFFFFFFu) ? 0ull : (qpc_now() * 1000ull + static_cast<uint64_t>(ms) * 1'000'000ull);
            if (yield_thread(machine, regs, true)) return 0u;
            return static_cast<uint32_t>(regs.rax);
        }
        if (ms != 0xFFFFFFFFu) {
            sleep_pumped(ms);
            return 0x00000102u;
        }
    }
    return 0u; // WAIT_OBJECT_0
}

uint32_t Win::k32_get_full_path_name_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string rel = read_cstr(arg(regs, 0));
    const uint32_t cap = arg(regs, 1);
    const uint32_t dst = arg(regs, 2);
    const uint32_t ppart = arg(regs, 3);
    std::string full;
    if (rel.size() >= 2 && rel[1] == ':') full = rel;
    else if (!rel.empty() && (rel[0] == '\\' || rel[0] == '/')) {
        full.push_back(_cur_drive);
        full.push_back(':');
        full += rel;
    } else {
        full = _win_cwd;
        if (!full.empty() && full.back() != '\\') full.push_back('\\');
        full += rel;
    }
    for (char& c : full) if (c == '/') c = '\\';
    const uint32_t n = write_cstr(dst, cap, full);
    if (ppart) {
        const size_t sl = full.find_last_of('\\');
        wr32(ppart, sl == std::string::npos ? dst : (dst + static_cast<uint32_t>(sl + 1u)));
    }
    return n;
}

uint32_t Win::k32_get_short_path_name_a(Machine&, abi::x86::VmRegs& regs) {
    return write_cstr(arg(regs, 1), arg(regs, 2), read_cstr(arg(regs, 0)));
}

uint32_t Win::k32_create_process_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t pi = arg(regs, 9);
    if (pi && gptr(pi, 16u)) {
        HandleObj pe; pe.kind = HandleKind::kEvent; pe.flag0 = true; pe.flag1 = true;
        HandleObj te; te.kind = HandleKind::kEvent; te.flag0 = true; te.flag1 = true;
        wr32(pi + 0u, alloc_handle(std::move(pe)));
        wr32(pi + 4u, alloc_handle(std::move(te)));
        wr32(pi + 8u, 1002u);
        wr32(pi + 12u, 1003u);
    }
    return 1u;
}

uint32_t Win::k32_get_exit_code_process(Machine&, abi::x86::VmRegs& regs) {
    if (const uint32_t p = arg(regs, 1)) wr32(p, 0u);
    return 1u;
}

uint32_t Win::k32_get_windows_dir_a(Machine&, abi::x86::VmRegs& regs) {
    return write_cstr(arg(regs, 0), arg(regs, 1), "C:\\WINDOWS");
}

uint32_t Win::k32_get_system_dir_a(Machine&, abi::x86::VmRegs& regs) {
    return write_cstr(arg(regs, 0), arg(regs, 1), "C:\\WINDOWS\\SYSTEM");
}

uint32_t Win::k32_move_file_ex_a(Machine&, abi::x86::VmRegs& regs) {
    bool is_ro = false;
    if (win_rename(read_cstr(arg(regs, 0)), read_cstr(arg(regs, 1)), &is_ro)) {
        set_last_error(0u);
        return 1u;
    }
    set_last_error(is_ro ? 5u /* ERROR_ACCESS_DENIED */ : 2u);
    return 0u;
}

uint32_t Win::k32_remove_dir_a(Machine&, abi::x86::VmRegs& regs) {
    bool is_ro = false;
    if (win_rmdir(read_cstr(arg(regs, 0)), &is_ro)) {
        set_last_error(0u);
        return 1u;
    }
    set_last_error(is_ro ? 5u /* ERROR_ACCESS_DENIED */ : 2u);
    return 0u;
}

uint32_t Win::k32_lstrcmp_a(Machine&, abi::x86::VmRegs& regs) {
    return static_cast<uint32_t>(strcmp(read_cstr(arg(regs, 0)).c_str(), read_cstr(arg(regs, 1)).c_str()));
}

uint32_t Win::k32_get_computer_name_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t buf = arg(regs, 0), psz = arg(regs, 1);
    if (!psz) return 0u;
    const uint32_t cap = rd32(psz);
    const uint32_t n = write_cstr(buf, cap, "KRNL-PC");
    wr32(psz, n);
    return 1u;
}

uint32_t Win::k32_get_profile_string_a(Machine&, abi::x86::VmRegs& regs) {
    return write_cstr(arg(regs, 3), arg(regs, 4), read_cstr(arg(regs, 2)));
}

uint32_t Win::k32_system_lang_id(Machine&, abi::x86::VmRegs&) {
    return 0x0409u; // English (United States)
}

uint32_t Win::k32_get_exit_code_thread(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 0), HandleKind::kThread);
    const uint32_t dst = arg(regs, 1);
    if (!h || h->aux0 >= _threads.size() || !dst || !gptr(dst, 4)) return 0;
    const GuestThread& gt = _threads[h->aux0];
    wr32(dst, gt.exited ? gt.exit_code : 259u /* STILL_ACTIVE */);
    return 1;
}

uint32_t Win::u32_get_clip_cursor(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 0);
    if (!dst || !gptr(dst, 16)) return 0;
    wr32(dst, _cursor_clipped ? _clip_left : 0);
    wr32(dst + 4, _cursor_clipped ? _clip_top : 0);
    wr32(dst + 8, _cursor_clipped ? _clip_right : _dd_width);
    wr32(dst + 12, _cursor_clipped ? _clip_bottom : _dd_height);
    return 1;
}

uint32_t Win::u32_set_rect_empty(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 0);
    if (!dst || !gptr(dst, 16)) return 0;
    memset(gptr(dst, 16), 0, 16);
    return 1;
}

uint32_t Win::k32_get_private_profile_int_a(Machine&, abi::x86::VmRegs& regs) {
    if (!arg(regs, 0) || !arg(regs, 1)) return arg(regs, 2);
    const auto value = profile_value(arg(regs, 0), arg(regs, 1), arg(regs, 3));
    return value.empty() ? arg(regs, 2) : static_cast<uint32_t>(strtoul(value.c_str(), nullptr, 0));
}

uint32_t Win::k32_get_private_profile_str_a(Machine&, abi::x86::VmRegs& regs) {
    // A null section enumerates sections, a null key enumerates keys.
    if (!arg(regs, 0) || !arg(regs, 1)) {
        const uint32_t cap = arg(regs, 4);
        uint8_t* dst = gptr(arg(regs, 3), cap);
        if (!arg(regs, 3) || !cap || !dst) return 0;
        dst[0] = 0;
        if (cap == 1) return 0;
        auto names = profile_value(arg(regs, 0), arg(regs, 1), arg(regs, 5), {});
        if (names.size() >= cap) {
            memcpy(dst, names.data(), cap - 2u);
            dst[cap - 2u] = dst[cap - 1u] = 0;
            return cap - 2u;
        }
        memcpy(dst, names.data(), names.size());
        dst[names.size()] = 0;
        if (names.empty()) dst[1] = 0;
        return static_cast<uint32_t>(names.size());
    }
    const auto value = profile_value(arg(regs, 0), arg(regs, 1), arg(regs, 5), read_cstr(arg(regs, 2)));
    return write_cstr(arg(regs, 3), arg(regs, 4), value);
}

std::string Win::profile_value(uint32_t section, uint32_t name, uint32_t file, std::string result) {
    const auto app = to_lower(read_cstr(section));
    const auto key = to_lower(read_cstr(name));
    const auto fname = read_cstr(file);
    if (!fname.empty() && (!section || (!app.empty() && (!name || !key.empty())))) {
        int fd = win_open(fname, O_RDONLY, 0, false);
        if (fd >= 0) {
            std::string content;
            char tmp[1024];
            ssize_t r = 0;
            while (content.size() < 65536u && (r = ::read(fd, tmp, sizeof(tmp))) > 0) {
                content.append(tmp, static_cast<size_t>(r));
            }
            ::close(fd);
            bool in_sec = false;
            size_t pos = 0;
            while (pos < content.size()) {
                size_t nl = content.find('\n', pos);
                if (nl == std::string::npos) nl = content.size();
                std::string line = content.substr(pos, nl - pos);
                pos = nl + 1u;
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
                size_t s0 = 0;
                while (s0 < line.size() && (line[s0] == ' ' || line[s0] == '\t')) ++s0;
                if (s0 >= line.size() || line[s0] == ';' || line[s0] == '#') continue;
                if (line[s0] == '[') {
                    size_t rb = line.find(']', s0 + 1u);
                    if (rb != std::string::npos) {
                        const auto label = line.substr(s0 + 1u, rb - s0 - 1u);
                        if (!section && !label.empty()) {
                            result += label;
                            result.push_back(0);
                        }
                        in_sec = section && to_lower(label) == app;
                    }
                } else if (in_sec) {
                    size_t eq = line.find('=', s0);
                    if (eq != std::string::npos) {
                        std::string k = line.substr(s0, eq - s0);
                        while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
                        if (!name && !k.empty()) {
                            result += k;
                            result.push_back(0);
                        } else if (to_lower(k) == key) {
                            size_t v0 = eq + 1u;
                            while (v0 < line.size() && (line[v0] == ' ' || line[v0] == '\t')) ++v0;
                            result = line.substr(v0);
                            break;
                        }
                    }
                }
            }
        }
    }
    return result;
}

uint32_t Win::k32_duplicate_handle(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t src_h = arg(regs, 1);
    const uint32_t out_va = arg(regs, 3);
    if (!out_va || !gptr(out_va, 4u)) return 0u;
    // DuplicateHandle resolves GetCurrentThread in the calling thread.
    // A worker using the result must still refer to that original thread.
    if (src_h == 0xfffffffeu && _cur_thread < _threads.size()) {
        HandleObj thread;
        thread.kind = HandleKind::kThread;
        thread.aux0 = static_cast<uint32_t>(_cur_thread);
        thread.aux1 = _threads[_cur_thread].tid;
        const uint32_t h = alloc_handle(std::move(thread));
        if (!h) return 0u;
        wr32(out_va, h);
        return 1u;
    }
    if (HandleObj* o = get_handle(src_h)) {
        if ((o->kind == HandleKind::kFile || o->kind == HandleKind::kMapping || o->kind == HandleKind::kSocket) && o->fd >= 0) {
            const int nfd = ::dup(o->fd);
            if (nfd >= 0) {
                (void)::fcntl(nfd, F_SETFD, FD_CLOEXEC);
                HandleObj nh;
                nh.kind = o->kind;
                nh.fd = nfd;
                nh.aux0 = o->aux0;
                nh.aux1 = o->aux1;
                nh.aux2 = o->aux2;
                nh.flag0 = o->flag0;
                nh.flag1 = o->flag1;
                nh.str0 = o->str0;
                const uint32_t h = alloc_handle(std::move(nh));
                if (h) { wr32(out_va, h); return 1u; }
                ::close(nfd);
                return 0u;
            }
            return 0u;
        }
    }
    wr32(out_va, src_h);
    return 1u;
}

uint32_t Win::k32_terminate_thread(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = arg(regs, 0);
    for (GuestThread& t : _threads) {
        if (t.handle == h) {
            purge_thread_msgs(t.tid);
            t.exited = true;
            t.exit_code = arg(regs, 1);
            if (HandleObj* ho = get_handle(h, HandleKind::kThread)) ho->flag0 = true;
            break;
        }
    }
    return 1u;
}

uint32_t Win::u32_msg_wait_for_multiple(Machine& machine, abi::x86::VmRegs& regs) {
    const uint32_t count = arg(regs, 0);
    const uint32_t handles = arg(regs, 1);
    const uint32_t ms = arg(regs, 3);
    pump_window_events();
    pump_timers();
    mix_dsound_audio();
    if (has_msg_for_cur_thread()) return count;
    if (count > 0 && handles) {
        for (uint32_t i = 0; i < count && i < 64u; ++i) {
            HandleObj* h = get_handle(rd32(handles + i * 4u));
            if (!h) continue;
            if (h->kind == HandleKind::kEvent && h->flag1) {
                if (!h->flag0) h->flag1 = false;
                return i;
            }
            if (h->kind == HandleKind::kThread && (h->aux0 >= _threads.size() || _threads[h->aux0].exited)) {
                return i;
            }
        }
    }
    if (ms > 0) {
        if (_threads.size() > 1u) {
            regs.rax = 0x00000102u;
            if (yield_thread(machine, regs, false)) return 0u;
        }
        timespec ts{0, static_cast<long>((ms > 20u ? 20u : ms) * 1'000'000u)};
        nanosleep(&ts, nullptr);
        pump_window_events();
        if (has_msg_for_cur_thread()) return count;
    }
    return 0x00000102u; // WAIT_TIMEOUT
}

uint32_t Win::gdi_get_current_pos_ex(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0), pt = arg(regs, 1);
    int32_t x = 0, y = 0;
    if (HandleObj* dc = get_handle(hdc, HandleKind::kDc)) { x = dc->cur_x; y = dc->cur_y; }
    if (pt && gptr(pt, 8u)) { wr32(pt + 0u, static_cast<uint32_t>(x)); wr32(pt + 4u, static_cast<uint32_t>(y)); }
    return 1u;
}

uint32_t Win::u32_change_display_settings_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dm = arg(regs, 0);
    const uint32_t flags = arg(regs, 1);
    if (dm && gptr(dm, 124u) && !(flags & 2u /* CDS_TEST */)) {
        const uint32_t fields = rd32(dm + 40u); // DEVMODEA.dmFields
        const uint32_t bpp = rd32(dm + 104u);   // dmBitsPerPel
        const uint32_t w   = rd32(dm + 108u);   // dmPelsWidth
        const uint32_t h   = rd32(dm + 112u);   // dmPelsHeight
        if ((fields & 0x00080000u /* DM_PELSWIDTH */) && w >= 320u && w <= 4096u) _dd_width = w;
        if ((fields & 0x00100000u /* DM_PELSHEIGHT */) && h >= 200u && h <= 4096u) _dd_height = h;
        if ((fields & 0x00040000u /* DM_BITSPERPEL */) && (bpp == 8u || bpp == 16u || bpp == 24u || bpp == 32u)) _dd_bpp = bpp;
    }
    return 0u; // DISP_CHANGE_SUCCESSFUL
}

uint32_t Win::gdi_create_dc_a(Machine&, abi::x86::VmRegs&) {
    HandleObj o;
    o.kind = HandleKind::kDc;
    return alloc_handle(std::move(o));
}

static uint8_t palette_index(const uint32_t* pal, uint32_t color) {
    if ((color >> 24) == 1) return static_cast<uint8_t>(color);
    int best = 200000;
    uint8_t index = 0;
    for (unsigned i = 0; i < 256; ++i) {
        const int r = int((pal[i] >> 16) & 255) - int(color & 255);
        const int g = int((pal[i] >> 8) & 255) - int((color >> 8) & 255);
        const int b = int(pal[i] & 255) - int((color >> 16) & 255);
        const int dist = r*r + g*g + b*b;
        if (dist < best) { best = dist; index = i; }
    }
    return index;
}

uint32_t Win::gdi_shape(abi::x86::VmRegs& r, bool ellipse) {
    auto* dc = get_handle(arg(r, 0), HandleKind::kDc);
    if (!dc) return 0;
    auto* bmp = get_handle(dc->aux1, HandleKind::kBitmap);
    if (!bmp || !bmp->dib || bmp->dib->bpp != 8) return 1;
    auto& d = *bmp->dib;
    const uint64_t dsz = static_cast<uint64_t>(d.pitch) * d.height;
    if (!d.width || !d.height || d.pitch < d.width || dsz > _arena_size || dsz > 0xFFFFF000ull) return 0;
    auto* p = gptr(d.bits_va, static_cast<uint32_t>(dsz));
    if (!p) return 0;
    const int x0 = static_cast<int>(arg(r, 1)), y0 = static_cast<int>(arg(r, 2));
    const int x1 = static_cast<int>(arg(r, 3)), y1 = static_cast<int>(arg(r, 4));
    const int64_t w = int64_t(x1) - x0, h = int64_t(y1) - y0;
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return 1;
    auto* br = get_handle(dc->brush_h, HandleKind::kBrush);
    auto* pen = get_handle(dc->pen_h, HandleKind::kPen);
    const bool null_pen = (dc->pen_h == 0x80000008u) || (pen && pen->aux1 == 5u /* PS_NULL */);
    const bool null_brush = (dc->brush_h == 0x80000005u);
    const auto fill = palette_index(d.palette, br ? br->aux0 : dc->brush_h == 0x80000004u ? 0u : 0xffffffu);
    const auto line = palette_index(d.palette, pen ? pen->aux0 : dc->pen_h == 0x80000006u ? 0xffffffu : 0u);
    const int64_t rhs = w * w * h * h;
    auto in_ellipse = [&](int64_t px, int64_t py) -> bool {
        if (px < x0 || px >= x1 || py < y0 || py >= y1) return false;
        const int64_t dx = (2 * px + 1 - int64_t(x0) - int64_t(x1)) * h;
        const int64_t dy = (2 * py + 1 - int64_t(y0) - int64_t(y1)) * w;
        return dx * dx + dy * dy <= rhs;
    };
    for (int y = y0 < 0 ? 0 : y0; y < y1 && y < int(d.height); ++y) {
        auto* row = p + static_cast<size_t>(d.top_down ? y : d.height - 1 - y) * d.pitch;
        for (int x = x0 < 0 ? 0 : x0; x < x1 && x < int(d.width); ++x) {
            bool on_border = false;
            if (ellipse) {
                if (!in_ellipse(x, y)) continue;
                on_border = !in_ellipse(x - 1, y) || !in_ellipse(x + 1, y) || !in_ellipse(x, y - 1) || !in_ellipse(x, y + 1);
            } else {
                on_border = (x == x0 || x == x1 - 1 || y == y0 || y == y1 - 1);
            }
            if (!null_pen && on_border) row[x] = line;
            else if (!null_brush) row[x] = fill;
        }
    }
    return 1;
}

uint32_t Win::gdi_rectangle(Machine&, abi::x86::VmRegs& r) { return gdi_shape(r, false); }
uint32_t Win::gdi_ellipse(Machine&, abi::x86::VmRegs& r) { return gdi_shape(r, true); }
uint32_t Win::gdi_text_align(Machine&, abi::x86::VmRegs& r) {
    auto* dc = get_handle(arg(r, 0), HandleKind::kDc);
    if (!dc) return 0xffffffff;
    const uint32_t prev = dc->text_align;
    dc->text_align = arg(r, 1);
    return prev;
}

uint32_t Win::gdi_create_brush(Machine&, abi::x86::VmRegs& regs) {
    HandleObj o;
    o.kind = HandleKind::kBrush;
    o.aux0 = arg(regs, 0);
    return alloc_handle(std::move(o));
}

uint32_t Win::gdi_create_pen(Machine&, abi::x86::VmRegs& regs) {
    HandleObj o;
    o.kind = HandleKind::kPen;
    o.aux0 = arg(regs, 2); // COLORREF (0x00BBGGRR)
    o.aux1 = arg(regs, 0); // iStyle
    o.aux2 = arg(regs, 1); // cWidth
    return alloc_handle(std::move(o));
}

uint32_t Win::gdi_move_to_ex(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const int32_t x = static_cast<int32_t>(arg(regs, 1));
    const int32_t y = static_cast<int32_t>(arg(regs, 2));
    const uint32_t prev_pt = arg(regs, 3);
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    if (prev_pt && gptr(prev_pt, 8u)) {
        wr32(prev_pt + 0u, static_cast<uint32_t>(dc ? dc->cur_x : 0));
        wr32(prev_pt + 4u, static_cast<uint32_t>(dc ? dc->cur_y : 0));
    }
    if (dc) { dc->cur_x = x; dc->cur_y = y; }
    return 1u;
}

uint32_t Win::gdi_line_to(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const int32_t x1 = static_cast<int32_t>(arg(regs, 1));
    const int32_t y1 = static_cast<int32_t>(arg(regs, 2));
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    if (!dc) return 0u;
    int32_t x0 = dc->cur_x, y0 = dc->cur_y;
    dc->cur_x = x1;
    dc->cur_y = y1;

    uint32_t cr = 0x00000000u;
    if (dc->pen_h) {
        if ((dc->pen_h & 0xFFFFFF00u) == 0x80000000u) {
            const uint32_t sid = dc->pen_h & 0xFFu;
            if (sid == 8u /* NULL_PEN */) return 1u;
            if (sid == 6u /* WHITE_PEN */) cr = 0x00FFFFFFu;
        } else if (HandleObj* po = get_handle(dc->pen_h, HandleKind::kPen)) {
            if (po->aux1 == 5u /* PS_NULL */) return 1u;
            cr = po->aux0;
        }
    }
    const uint32_t argb = 0xFF000000u | ((cr & 0xFFu) << 16) | (cr & 0xFF00u) | ((cr >> 16) & 0xFFu);
    HandleObj* dbmp = dc->aux1 ? get_handle(dc->aux1, HandleKind::kBitmap) : nullptr;
    uint8_t* dp = nullptr;
    GdiBitmap* dib = (dbmp && dbmp->dib && dbmp->dib->bits_va) ? dbmp->dib.get() : nullptr;
    if (dib) {
        const uint64_t dsz = static_cast<uint64_t>(dib->pitch) * dib->height;
        if (dsz <= _arena_size && dsz <= 0xFFFFF000ull) dp = gptr(dib->bits_va, static_cast<uint32_t>(dsz));
    }
    int32_t ox = 0, oy = 0;
    if (!dib && dc->aux0) {
        if (HandleObj* wo = get_handle(dc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) {
            wnd_screen_origin(dc->aux0, ox, oy);
        }
    }
    const uint8_t cr_r = static_cast<uint8_t>(cr & 0xFFu);
    const uint8_t cr_g = static_cast<uint8_t>((cr >> 8) & 0xFFu);
    const uint8_t cr_b = static_cast<uint8_t>((cr >> 16) & 0xFFu);
    const uint16_t c16 = static_cast<uint16_t>(((cr_r >> 3) << 10) | ((cr_g >> 3) << 5) | (cr_b >> 3));
    auto plot = [&](int32_t px, int32_t py) {
        if (dib && dp) {
            if (px < 0 || py < 0 || px >= static_cast<int32_t>(dib->width) || py >= static_cast<int32_t>(dib->height)) return;
            const uint32_t dr = dib->top_down ? static_cast<uint32_t>(py) : (dib->height - 1u - static_cast<uint32_t>(py));
            uint8_t* row = dp + static_cast<size_t>(dr) * dib->pitch;
            if (dib->bpp == 32u) memcpy(row + static_cast<size_t>(px) * 4u, &argb, 4u);
            else if (dib->bpp == 24u) { row[px * 3 + 0] = cr_b; row[px * 3 + 1] = cr_g; row[px * 3 + 2] = cr_r; }
            else if (dib->bpp == 16u) memcpy(row + static_cast<size_t>(px) * 2u, &c16, 2u);
        } else if (!dib && _pic.width && _pic.height && _pic.pixels.size() == size_t{_pic.width} * _pic.height) {
            const int32_t sx = px + ox, sy = py + oy;
            if (sx >= 0 && sy >= 0 && sx < static_cast<int32_t>(_pic.width) && sy < static_cast<int32_t>(_pic.height)) {
                _pic.pixels[static_cast<size_t>(sy) * _pic.width + static_cast<size_t>(sx)] = argb;
            }
        }
    };
    const int64_t dx = x1 > x0 ? (static_cast<int64_t>(x1) - x0) : (static_cast<int64_t>(x0) - x1);
    const int64_t dy = y1 > y0 ? (static_cast<int64_t>(y1) - y0) : (static_cast<int64_t>(y0) - y1);
    const int32_t sx = x0 < x1 ? 1 : -1;
    const int32_t sy = y0 < y1 ? 1 : -1;
    int64_t err = dx - dy;
    const int64_t max_steps = (dx + dy > 8192) ? 8192 : (dx + dy);
    for (int64_t s = 0; s < max_steps; ++s) {
        plot(x0, y0);
        if (x0 == x1 && y0 == y1) break;
        const int64_t e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx)  { err += dx; y0 += sy; }
    }
    return 1u;
}

uint32_t Win::gdi_set_map_mode(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* dc = get_handle(arg(regs, 0), HandleKind::kDc);
    if (!dc) return 1u;
    const uint32_t prev = dc->map_mode;
    const uint32_t mode = arg(regs, 1);
    if (mode >= 1u && mode <= 8u) dc->map_mode = mode;
    return prev;
}

uint32_t Win::k32_get_atom_name_a(Machine&, abi::x86::VmRegs& regs) {
    const uint16_t atom = static_cast<uint16_t>(arg(regs, 0));
    const uint32_t cap = arg(regs, 2);
    if (!atom || !cap || cap > 0x7fffffffu) return 0;
    if (atom < 0xc000u) return write_cstr(arg(regs, 1), cap, "#" + std::to_string(atom));
    auto it = _class_atoms.find(atom);
    if (it == _class_atoms.end()) return 0;
    return write_cstr(arg(regs, 1), cap, it->second);
}

uint32_t Win::mm_open_source(Machine& m, abi::x86::VmRegs& regs) {
    const uint32_t filename = arg(regs, 0), info = arg(regs, 1), flags = arg(regs, 2);
    if (info && !gptr(info, 72)) return 0;
    if (info && rd32(info + 4) == 0x204d454du /* FOURCC_MEM */) return mmio_open(m, regs);
    HandleObj o;
    o.kind = HandleKind::kMmio;
    // Read-only files use the same bounded RIFF reader as caller-owned buffers.
    if (!filename || (flags & (3u | 0x100u | 0x200u | 0x1000u)) || (info && rd32(info + 8))) return 0;
    const int fd = win_open(read_cstr(filename), O_RDONLY, 0, false);
    if (fd < 0) return 0;
    struct stat st{};
    if (::fstat(fd, &st) || st.st_size <= 0 || st.st_size > 0x7fffffff || static_cast<uint64_t>(st.st_size) > _arena_size) {
        ::close(fd);
        return 0;
    }
    const uint32_t size = static_cast<uint32_t>(st.st_size);
    const uint32_t va = vm_alloc(0, size);
    uint32_t done = 0;
    while (va && done < size) {
        const ssize_t n = ::read(fd, gptr(va + done, size - done), size - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        done += static_cast<uint32_t>(n);
    }
    ::close(fd);
    o.aux0 = va;
    o.aux1 = size;
    o.mmio_owned = true;
    const uint32_t h = done == size ? alloc_handle(std::move(o)) : 0;
    if (!h && va) vm_free(va);
    return h;
}

uint32_t Win::mm_time_get_dev_caps(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0), sz = arg(regs, 1);
    if (!va || sz < 8u || !gptr(va, 8u)) return 97u; // TIMERR_STRUCT
    wr32(va + 0u, 1u);         // wPeriodMin = 1 ms
    wr32(va + 4u, 1000000u);   // wPeriodMax = 1,000,000 ms
    return 0u;                 // TIMERR_NOERROR
}

// Read-only WinMM memory streams (FOURCC_MEM). Offsets are relative to
// pchBuffer. A sample header can be mapped without the whole data chunk.
uint32_t Win::mmio_open(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t info = arg(regs, 1);
    if (!gptr(info, 72) || rd32(info + 4) != 0x204d454du) return 0;
    HandleObj o;
    o.kind = HandleKind::kMmio;
    o.aux0 = rd32(info + 24);
    o.aux1 = rd32(info + 20);
    if (!gptr(o.aux0, o.aux1)) return 0;
    return alloc_handle(std::move(o));
}

uint32_t Win::mmio_close(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = arg(regs, 0);
    if (!get_handle(h, HandleKind::kMmio)) return 5;
    close_handle(h);
    return 0;
}

uint32_t Win::mmio_info(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = arg(regs, 0), info = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kMmio);
    if (!o || !gptr(info, 72)) return 5;
    memset(gptr(info, 72), 0, 72);
    wr32(info + 4, 0x204d454du);
    wr32(info + 20, o->aux1);
    wr32(info + 24, o->aux0);
    wr32(info + 28, o->aux0 + o->aux2);
    wr32(info + 32, o->aux0 + o->aux1);
    wr32(info + 36, o->aux0 + o->aux1);
    wr32(info + 68, h);
    return 0;
}

uint32_t Win::mmio_set_info(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kMmio);
    const uint32_t info = arg(regs, 1);
    if (!o) return 5; // MMSYSERR_INVALHANDLE
    if (!info || !gptr(info, 72)) return 11; // MMSYSERR_INVALPARAM
    // Read-only streams expose the whole buffer. Commit the caller's pchNext
    // without allowing it to replace or extend the backing storage.
    const uint32_t next = rd32(info + 28);
    if (next < o->aux0 || next - o->aux0 > o->aux1) return 11; // MMSYSERR_INVALPARAM
    o->aux2 = next - o->aux0;
    return 0;
}

uint32_t Win::mmio_seek(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kMmio);
    const uint32_t origin = arg(regs, 2);
    if (!o || origin > 2) return 0xffffffffu;
    int64_t pos = origin == 2 ? o->aux1 : (origin == 1 ? o->aux2 : 0);
    pos += static_cast<int32_t>(arg(regs, 1));
    if (pos < 0 || pos > o->aux1) return 0xffffffffu;
    o->aux2 = static_cast<uint32_t>(pos);
    return o->aux2;
}

uint32_t Win::mmio_read(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kMmio);
    if (!o) return 0xffffffffu;
    uint32_t n = arg(regs, 2);
    if (n > o->aux1 - o->aux2) n = o->aux1 - o->aux2;
    uint8_t* dst = gptr(arg(regs, 1), n);
    if (!dst) return 0xffffffffu;
    memmove(dst, gptr(o->aux0 + o->aux2, n), n);
    o->aux2 += n;
    return n;
}

uint32_t Win::mmio_ascend(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kMmio);
    const uint32_t ck = arg(regs, 1);
    if (!o || !gptr(ck, 20)) return 5;
    const uint32_t size = rd32(ck + 4);
    const uint64_t end = static_cast<uint64_t>(rd32(ck + 12)) + size + (size & 1u);
    if (end > o->aux1) return 263;
    o->aux2 = static_cast<uint32_t>(end);
    return 0;
}

uint32_t Win::mmio_descend(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kMmio);
    const uint32_t ck = arg(regs, 1), parent = arg(regs, 2), flags = arg(regs, 3);
    if (!o || !gptr(ck, 20) || (parent && !gptr(parent, 20))) return 5;
    uint32_t end = o->aux1;
    if (parent) {
        const uint64_t limit = static_cast<uint64_t>(rd32(parent + 12)) + rd32(parent + 4);
        if (limit < end) end = static_cast<uint32_t>(limit);
    }
    constexpr uint32_t riff = 0x46464952, list = 0x5453494c;
    const uint32_t wanted = (flags & 0x20) ? riff : (flags & 0x40) ? list : rd32(ck);
    uint32_t pos = o->aux2;
    while (pos <= end && end - pos >= 8) {
        const uint32_t p = o->aux0 + pos, id = rd32(p), size = rd32(p + 4);
        const bool group = id == riff || id == list;
        if (group && (size < 4 || end - pos < 12)) break;
        const uint32_t type = group ? rd32(p + 8) : 0;
        if (!(flags & 0x70) || (wanted == id && (!(flags & 0x60) || type == rd32(ck + 8)))) {
            wr32(ck, id); wr32(ck + 4, size); wr32(ck + 8, type);
            wr32(ck + 12, pos + 8); wr32(ck + 16, 0);
            o->aux2 = pos + (group ? 12 : 8);
            return 0;
        }
        if (size > end - pos - 8) break;
        pos += 8 + size + (size & 1u);
    }
    return 265; // MMIOERR_CHUNKNOTFOUND
}

uint32_t Win::mm_joy_get_dev_caps_a(Machine&, abi::x86::VmRegs&) { return 165u; /* JOYERR_UNPLUGGED */ }

uint32_t Win::ws_open_printer_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t ph = arg(regs, 1);
    if (ph && gptr(ph, 4u)) wr32(ph, 0u);
    return 0u;
}

uint32_t Win::ws_enum_printers_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t pneeded = arg(regs, 5), pret = arg(regs, 6);
    if (pneeded && gptr(pneeded, 4u)) wr32(pneeded, 0u);
    if (pret && gptr(pret, 4u)) wr32(pret, 0u);
    return 1u;
}

uint32_t Win::ws_doc_properties_a(Machine&, abi::x86::VmRegs&) { return 0xFFFFFFFFu; }

uint32_t Win::adv_get_user_name_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t buf = arg(regs, 0), psz = arg(regs, 1);
    if (!psz) return 0u;
    const uint32_t cap = rd32(psz);
    const uint32_t n = write_cstr(buf, cap, "Player");
    wr32(psz, n + 1u);
    return 1u;
}

uint32_t Win::adv_reg_open_legacy_a(Machine&, abi::x86::VmRegs& regs) {
    // RegOpenKeyA(hKey, lpSubKey, phkResult) -> resolve root/handle identically to RegOpenKeyExA
    const uint32_t hkey = arg(regs, 0);
    const uint32_t out = arg(regs, 2);
    std::string prefix;
    if (!resolve_reg_key(hkey, prefix)) return 87u; // ERROR_INVALID_PARAMETER
    std::string sub = read_cstr(arg(regs, 1));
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
    if (!found) return 2u; // ERROR_FILE_NOT_FOUND
    HandleObj obj;
    obj.kind = HandleKind::kRegKey;
    obj.str0 = full;
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) return 8u;
    if (out) wr32(out, h);
    return 0u;
}

uint32_t Win::adv_reg_delete_value_a(Machine&, abi::x86::VmRegs& regs) {
    std::string base;
    if (!resolve_reg_key(arg(regs, 0), base)) return 6u;
    const std::string name = to_lower(read_cstr(arg(regs, 1), 1024u));
    auto it = _registry.find(base);
    if (it != _registry.end()) {
        if (auto vit = it->second.find(name); vit != it->second.end()) {
            const size_t sub_bytes = vit->first.size() + vit->second.data.size();
            _registry_bytes = _registry_bytes > sub_bytes ? (_registry_bytes - sub_bytes) : 0u;
            it->second.erase(vit);
            _registry_dirty = true;
        }
    }
    return 0u;
}

uint32_t Win::adv_reg_delete_key_a(Machine&, abi::x86::VmRegs& regs) {
    std::string base;
    if (!resolve_reg_key(arg(regs, 0), base)) return 6u;
    std::string sub = read_cstr(arg(regs, 1), 1024u);
    while (!sub.empty() && sub.front() == '\\') sub.erase(sub.begin());
    while (!sub.empty() && sub.back() == '\\') sub.pop_back();
    const std::string full = to_lower(sub.empty() ? base : (base + "\\" + sub));
    if (auto it = _registry.find(full); it != _registry.end()) {
        size_t sub_bytes = it->first.size();
        for (const auto& kv : it->second) sub_bytes += kv.first.size() + kv.second.data.size();
        _registry_bytes = _registry_bytes > sub_bytes ? (_registry_bytes - sub_bytes) : 0u;
        _registry.erase(it);
        _registry_dirty = true;
    }
    return 0u;
}

uint32_t Win::adv_reg_enum_key_a(Machine&, abi::x86::VmRegs& regs) {
    std::string base;
    if (!resolve_reg_key(arg(regs, 0), base)) return 6u;
    const std::string pfx = base + "\\";
    const uint32_t want = arg(regs, 1);
    uint32_t idx = 0;
    for (const auto& kv : _registry) {
        if (kv.first.size() > pfx.size() && kv.first.compare(0, pfx.size(), pfx) == 0) {
            const std::string rest = kv.first.substr(pfx.size());
            if (rest.find('\\') == std::string::npos) {
                if (idx == want) {
                    write_cstr(arg(regs, 2), arg(regs, 3), rest);
                    return 0u;
                }
                ++idx;
            }
        }
    }
    return 259u; // ERROR_NO_MORE_ITEMS
}

uint32_t Win::adv_reg_enum_value_a(Machine&, abi::x86::VmRegs& regs) {
    std::string base;
    if (!resolve_reg_key(arg(regs, 0), base)) return 259u;
    auto it = _registry.find(base);
    if (it == _registry.end()) return 259u;
    const uint32_t want = arg(regs, 1);
    uint32_t idx = 0;
    for (const auto& kv : it->second) {
        if (idx++ == want) {
            const uint32_t pnc = arg(regs, 3);
            const uint32_t ncap = pnc ? rd32(pnc) : 0u;
            const uint32_t nw = write_cstr(arg(regs, 2), ncap, kv.first);
            if (pnc) wr32(pnc, nw);
            if (const uint32_t pt = arg(regs, 5)) wr32(pt, kv.second.type);
            if (const uint32_t pds = arg(regs, 7)) {
                const uint32_t dcap = rd32(pds);
                const uint32_t cpy = kv.second.data.size() < dcap ? static_cast<uint32_t>(kv.second.data.size()) : dcap;
                if (const uint32_t pd = arg(regs, 6); pd && cpy) {
                    if (uint8_t* p = gptr(pd, cpy)) memcpy(p, kv.second.data.data(), cpy);
                }
                wr32(pds, static_cast<uint32_t>(kv.second.data.size()));
            }
            return 0u;
        }
    }
    return 259u;
}

uint32_t Win::adv_reg_query_info_key_a(Machine&, abi::x86::VmRegs& regs) {
    std::string base;
    uint32_t nvals = 0;
    if (resolve_reg_key(arg(regs, 0), base)) {
        if (auto it = _registry.find(base); it != _registry.end()) nvals = static_cast<uint32_t>(it->second.size());
    }
    if (const uint32_t p = arg(regs, 4)) wr32(p, 0u);
    if (const uint32_t p = arg(regs, 5)) wr32(p, 64u);
    if (const uint32_t p = arg(regs, 7)) wr32(p, nvals);
    if (const uint32_t p = arg(regs, 8)) wr32(p, 64u);
    if (const uint32_t p = arg(regs, 9)) wr32(p, 256u);
    return 0u;
}

uint32_t Win::adv_open_process_token(Machine&, abi::x86::VmRegs& regs) {
    if (const uint32_t out = arg(regs, 2)) wr32(out, 0x0000BEEFu);
    return 1u;
}

uint32_t Win::u32_wvsprintf_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 0);
    const std::string fmt = read_cstr(arg(regs, 1));
    const uint32_t ap = arg(regs, 2);
    return write_cstr(dst, 1024u, format_guest_printf(*this, fmt, ap));
}

uint32_t Win::u32_wait_message(Machine& machine, abi::x86::VmRegs& regs) {
    pump_window_events();
    mix_dsound_audio();
    if (_threads.size() > 1u) {
        regs.rax = 1u;
        if (yield_thread(machine, regs, false)) return 1u;
    }
    if (!has_msg_for_cur_thread()) {
        timespec ts{0, 2'000'000};
        nanosleep(&ts, nullptr);
        pump_window_events();
    }
    return 1u;
}

uint32_t Win::gdi_set_dib_color_table(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0), start = arg(regs, 1), count = arg(regs, 2), tbl = arg(regs, 3);
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    HandleObj* bmp = (dc && dc->aux1) ? get_handle(dc->aux1, HandleKind::kBitmap) : nullptr;
    if (!tbl || start >= 256u) return 0u;
    uint32_t set_n = 0;
    for (uint32_t i = 0; i < count && start + i < 256u; ++i) {
        const uint32_t b = rd8(tbl + i * 4u + 0u);
        const uint32_t g = rd8(tbl + i * 4u + 1u);
        const uint32_t r = rd8(tbl + i * 4u + 2u);
        const uint32_t rgb = (r << 16) | (g << 8) | b;
        _gdi_palette[start + i] = rgb;
        if (bmp && bmp->dib) bmp->dib->palette[start + i] = rgb;
        ++set_n;
    }
    return set_n;
}

uint32_t Win::gdi_get_dib_color_table(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0), start = arg(regs, 1), count = arg(regs, 2), out = arg(regs, 3);
    if (!out || start >= 256u) return 0u;
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    HandleObj* bmp = (dc && dc->aux1) ? get_handle(dc->aux1, HandleKind::kBitmap) : nullptr;
    const uint32_t* pal = (bmp && bmp->dib) ? bmp->dib->palette : _gdi_palette;
    uint32_t written = 0;
    for (uint32_t i = 0; i < count && start + i < 256u; ++i) {
        if (!gptr(out + i * 4u, 4u)) break;
        const uint32_t rgb = pal[start + i];
        wr8(out + i * 4u + 0u, static_cast<uint8_t>(rgb & 0xFFu));
        wr8(out + i * 4u + 1u, static_cast<uint8_t>((rgb >> 8) & 0xFFu));
        wr8(out + i * 4u + 2u, static_cast<uint8_t>((rgb >> 16) & 0xFFu));
        wr8(out + i * 4u + 3u, 0u);
        ++written;
    }
    return written;
}

uint32_t Win::gdi_get_palette_entries(Machine&, abi::x86::VmRegs& r) {
    HandleObj* obj = get_handle(arg(r, 0), HandleKind::kPalette);
    uint32_t* entries = obj && obj->ddp ? obj->ddp->entries : _gdi_palette;
    const uint32_t start = arg(r, 1), count = arg(r, 2), dst = arg(r, 3);
    if (!dst) return (obj && obj->aux2) ? obj->aux2 : 256u;
    if (start >= 256) return 0;
    const uint32_t n = count < 256 - start ? count : 256 - start;
    if (!gptr(dst, n * 4)) return 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t rgb = entries[start + i];
        wr32(dst + 4*i, ((rgb & 255) << 16) | (rgb & 0xff00) | (rgb >> 16));
    }
    return n;
}

uint32_t Win::gdi_set_palette_entries(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* obj = get_handle(arg(regs, 0), HandleKind::kPalette);
    uint32_t* entries = obj && obj->ddp ? obj->ddp->entries : _gdi_palette;
    const uint32_t start = arg(regs, 1), count = arg(regs, 2), tbl = arg(regs, 3);
    if (!tbl || start >= 256u) return 0u;
    const uint32_t n = count < 256u - start ? count : 256u - start;
    if (!gptr(tbl, n * 4u)) return 0u;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t r = rd8(tbl + i * 4u + 0u);
        const uint32_t g = rd8(tbl + i * 4u + 1u);
        const uint32_t b = rd8(tbl + i * 4u + 2u);
        entries[start + i] = (r << 16) | (g << 8) | b;
    }
    return n;
}

uint32_t Win::gdi_stretch_blt(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst_dc_h = arg(regs, 0);
    const int32_t  dx       = static_cast<int32_t>(arg(regs, 1));
    const int32_t  dy       = static_cast<int32_t>(arg(regs, 2));
    const int32_t  dw       = static_cast<int32_t>(arg(regs, 3));
    const int32_t  dh       = static_cast<int32_t>(arg(regs, 4));
    const uint32_t src_dc_h = arg(regs, 5);
    const int32_t  sx       = static_cast<int32_t>(arg(regs, 6));
    const int32_t  sy       = static_cast<int32_t>(arg(regs, 7));
    const int32_t  sw       = static_cast<int32_t>(arg(regs, 8));
    const int32_t  sh       = static_cast<int32_t>(arg(regs, 9));

    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return 1u;
    HandleObj* sdc = get_handle(src_dc_h, HandleKind::kDc);
    HandleObj* sbmp = (sdc && sdc->aux1) ? get_handle(sdc->aux1, HandleKind::kBitmap) : nullptr;
    if (!sbmp || !sbmp->dib) return 1u;

    HandleObj* ddc = get_handle(dst_dc_h, HandleKind::kDc);
    HandleObj* dbmp = (ddc && ddc->aux1) ? get_handle(ddc->aux1, HandleKind::kBitmap) : nullptr;
    if (dbmp && dbmp->dib) {
        const GdiBitmap& s = *sbmp->dib;
        GdiBitmap& d = *dbmp->dib;
        const uint64_t s_total = static_cast<uint64_t>(s.pitch) * s.height;
        const uint64_t d_total = static_cast<uint64_t>(d.pitch) * d.height;
        if (s_total > _arena_size || d_total > _arena_size || s_total > 0xFFFFF000ull || d_total > 0xFFFFF000ull) return 1u;
        const uint8_t* sp = gptr(s.bits_va, static_cast<uint32_t>(s_total));
        uint8_t* dp = gptr(d.bits_va, static_cast<uint32_t>(d_total));
        if (sp && dp) {
            const size_t by = s.bpp / 8u;
            const uint64_t step_x = (static_cast<uint64_t>(static_cast<uint32_t>(sw)) << 16) / static_cast<uint32_t>(dw);
            const uint64_t step_y = (static_cast<uint64_t>(static_cast<uint32_t>(sh)) << 16) / static_cast<uint32_t>(dh);
            const int64_t y_start = dy < 0 ? -static_cast<int64_t>(dy) : 0;
            const int64_t y_end = (static_cast<int64_t>(dy) + dh > static_cast<int64_t>(d.height))
                                      ? (static_cast<int64_t>(d.height) - dy) : static_cast<int64_t>(dh);
            const int64_t x_start = dx < 0 ? -static_cast<int64_t>(dx) : 0;
            const int64_t x_end = (static_cast<int64_t>(dx) + dw > static_cast<int64_t>(d.width))
                                      ? (static_cast<int64_t>(d.width) - dx) : static_cast<int64_t>(dw);
            if (x_start < x_end && y_start < y_end) {
                if (dw == sw && dh == sh && d.bpp == s.bpp && by > 0u) {
                    const int64_t cx_lo = (sx + x_start < 0) ? -static_cast<int64_t>(sx) : x_start;
                    const int64_t cx_hi = (sx + x_end > static_cast<int64_t>(s.width)) ? (static_cast<int64_t>(s.width) - sx) : x_end;
                    if (cx_lo < cx_hi) {
                        const size_t span = static_cast<size_t>(cx_hi - cx_lo) * by;
                        const size_t s_xoff = static_cast<size_t>(sx + cx_lo) * by;
                        const size_t d_xoff = static_cast<size_t>(dx + cx_lo) * by;
                        for (int64_t y = y_start; y < y_end; ++y) {
                            const int64_t ry = static_cast<int64_t>(sy) + y;
                            if (ry < 0 || ry >= static_cast<int64_t>(s.height)) continue;
                            const uint32_t sr = s.top_down ? static_cast<uint32_t>(ry) : (s.height - 1u - static_cast<uint32_t>(ry));
                            const uint32_t ty = static_cast<uint32_t>(static_cast<int64_t>(dy) + y);
                            const uint32_t dr = d.top_down ? ty : (d.height - 1u - ty);
                            memmove(dp + static_cast<size_t>(dr) * d.pitch + d_xoff,
                                    sp + static_cast<size_t>(sr) * s.pitch + s_xoff, span);
                        }
                    }
                    return 1u;
                }
                uint64_t acc_y = static_cast<uint64_t>(y_start) * step_y;
                for (int64_t y = y_start; y < y_end; ++y, acc_y += step_y) {
                    const int64_t ry = static_cast<int64_t>(sy) + static_cast<int64_t>(acc_y >> 16);
                    if (ry < 0 || ry >= static_cast<int64_t>(s.height)) continue;
                    const uint32_t sr = s.top_down ? static_cast<uint32_t>(ry) : (s.height - 1u - static_cast<uint32_t>(ry));
                    const uint32_t ty = static_cast<uint32_t>(static_cast<int64_t>(dy) + y);
                    const uint32_t dr = d.top_down ? ty : (d.height - 1u - ty);
                    const uint8_t* srow = sp + static_cast<size_t>(sr) * s.pitch;
                    uint8_t* drow = dp + static_cast<size_t>(dr) * d.pitch;
                    uint64_t acc_x = static_cast<uint64_t>(x_start) * step_x;
                    for (int64_t x = x_start; x < x_end; ++x, acc_x += step_x) {
                        const int64_t rx = static_cast<int64_t>(sx) + static_cast<int64_t>(acc_x >> 16);
                        if (rx < 0 || rx >= static_cast<int64_t>(s.width)) continue;
                        const size_t dxp = static_cast<size_t>(static_cast<int64_t>(dx) + x);
                        if (d.bpp == s.bpp) {
                            memcpy(drow + dxp * by, srow + static_cast<size_t>(rx) * by, by);
                        } else if (d.bpp == 32u) {
                            uint32_t rgb = 0;
                            if (s.bpp == 8u) rgb = s.palette[srow[rx]];
                            else if (s.bpp == 24u) rgb = (static_cast<uint32_t>(srow[rx * 3 + 2]) << 16) | (static_cast<uint32_t>(srow[rx * 3 + 1]) << 8) | srow[rx * 3];
                            else if (s.bpp == 16u) {
                                uint16_t p16 = 0; memcpy(&p16, srow + rx * 2, 2);
                                const uint32_t r5 = (p16 >> 10) & 31u, g5 = (p16 >> 5) & 31u, b5 = p16 & 31u;
                                rgb = (((r5 << 3) | (r5 >> 2)) << 16) | (((g5 << 3) | (g5 >> 2)) << 8) | ((b5 << 3) | (b5 >> 2));
                            }
                            const uint32_t px = 0xFF000000u | rgb;
                            memcpy(drow + dxp * 4u, &px, 4u);
                        }
                    }
                }
            }
        }
        return 1u;
    }

    int32_t ox = 0, oy = 0;
    if (ddc && ddc->aux0) {
        if (HandleObj* wo = get_handle(ddc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) {
            wnd_screen_origin(ddc->aux0, ox, oy);
        }
    }
    present_gdi_bitmap_stretch(*sbmp->dib, dx + ox, dy + oy, dw, dh, sx, sy, sw, sh);
    return 1u;
}

uint32_t Win::gdi_stretch_dibits(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc_h = arg(regs, 0);
    const int32_t dx = static_cast<int32_t>(arg(regs, 1));
    const int32_t dy = static_cast<int32_t>(arg(regs, 2));
    const int32_t dw_raw = static_cast<int32_t>(arg(regs, 3));
    const int32_t dh_raw = static_cast<int32_t>(arg(regs, 4));
    const int32_t sx = static_cast<int32_t>(arg(regs, 5));
    const int32_t sy = static_cast<int32_t>(arg(regs, 6));
    const int32_t sw_raw = static_cast<int32_t>(arg(regs, 7));
    const int32_t sh_raw = static_cast<int32_t>(arg(regs, 8));
    const uint32_t bits = arg(regs, 9), bmi = arg(regs, 10);
    if (!bits || !bmi || !gptr(bmi, 40u)) return 0u;
    const uint32_t hdr_sz = rd32(bmi + 0u);
    const int32_t w = static_cast<int32_t>(rd32(bmi + 4u));
    const int32_t raw_h = static_cast<int32_t>(rd32(bmi + 8u));
    const bool top_down = raw_h < 0;
    const int64_t h64 = top_down ? -static_cast<int64_t>(raw_h) : static_cast<int64_t>(raw_h);
    const uint16_t raw_bpp = rd16(bmi + 14u);
    const uint16_t bpp = raw_bpp ? raw_bpp : 8u;
    if (w <= 0 || w > 4096 || h64 <= 0 || h64 > 4096) return 0u;
    if (bpp != 8u && bpp != 16u && bpp != 24u && bpp != 32u) return 0u;
    const uint32_t h = static_cast<uint32_t>(h64);
    const uint32_t pitch = ((static_cast<uint32_t>(w) * bpp + 31u) / 32u) * 4u;
    const uint64_t total = static_cast<uint64_t>(pitch) * h;
    if (total == 0 || total > _arena_size || total > 0xFFFFF000ull || !gptr(bits, static_cast<uint32_t>(total))) return 0u;

    GdiBitmap tmp{};
    tmp.bits_va = bits;
    tmp.width = static_cast<uint32_t>(w);
    tmp.height = h;
    tmp.bpp = bpp;
    tmp.pitch = pitch;
    tmp.top_down = top_down;
    const uint32_t color_use = arg(regs, 11);
    const uint32_t clr_used = rd32(bmi + 32u);
    const uint32_t n_colors = (clr_used > 0 && clr_used < 256u) ? clr_used : 256u;
    const uint32_t pal_off = (hdr_sz >= 40u && hdr_sz <= 124u) ? hdr_sz : 40u;
    for (uint32_t i = 0; i < 256u; ++i) {
        if (bpp == 8u && i < n_colors && color_use == 1u /* DIB_PAL_COLORS */ && gptr(bmi + pal_off + i * 2u, 2u)) {
            tmp.palette[i] = _gdi_palette[rd16(bmi + pal_off + i * 2u) & 0xFFu];
        } else if (bpp == 8u && i < n_colors && color_use == 0u && gptr(bmi + pal_off + i * 4u, 4u)) {
            tmp.palette[i] = (static_cast<uint32_t>(rd8(bmi + pal_off + i * 4u + 2u)) << 16) |
                             (static_cast<uint32_t>(rd8(bmi + pal_off + i * 4u + 1u)) << 8) |
                             rd8(bmi + pal_off + i * 4u + 0u);
        } else {
            tmp.palette[i] = _gdi_palette[i];
        }
    }

    const int32_t dw = dw_raw > 0 ? dw_raw : w;
    const int32_t dh = dh_raw > 0 ? dh_raw : static_cast<int32_t>(h);
    const int32_t sw = sw_raw > 0 ? sw_raw : w;
    const int32_t sh = sh_raw > 0 ? sh_raw : static_cast<int32_t>(h);

    HandleObj* ddc = get_handle(hdc_h, HandleKind::kDc);
    HandleObj* dbmp = (ddc && ddc->aux1) ? get_handle(ddc->aux1, HandleKind::kBitmap) : nullptr;
    if (dbmp && dbmp->dib && dbmp->dib->bits_va) {
        GdiBitmap& d = *dbmp->dib;
        if (d.bpp == 8u && bpp == 8u) memcpy(d.palette, tmp.palette, sizeof(d.palette));
        const uint64_t d_total = static_cast<uint64_t>(d.pitch) * d.height;
        const uint8_t* sp = gptr(tmp.bits_va, static_cast<uint32_t>(total));
        uint8_t* dp = (d_total <= _arena_size && d_total <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(d_total)) : nullptr;
        if (sp && dp && dw > 0 && dh > 0 && sw > 0 && sh > 0) {
            const size_t by = tmp.bpp / 8u;
            const uint64_t step_x = (static_cast<uint64_t>(static_cast<uint32_t>(sw)) << 16) / static_cast<uint32_t>(dw);
            const uint64_t step_y = (static_cast<uint64_t>(static_cast<uint32_t>(sh)) << 16) / static_cast<uint32_t>(dh);
            const int64_t y_start = dy < 0 ? -static_cast<int64_t>(dy) : 0;
            const int64_t y_end = (static_cast<int64_t>(dy) + dh > static_cast<int64_t>(d.height))
                                      ? (static_cast<int64_t>(d.height) - dy) : static_cast<int64_t>(dh);
            const int64_t x_start = dx < 0 ? -static_cast<int64_t>(dx) : 0;
            const int64_t x_end = (static_cast<int64_t>(dx) + dw > static_cast<int64_t>(d.width))
                                      ? (static_cast<int64_t>(d.width) - dx) : static_cast<int64_t>(dw);
            if (x_start < x_end && y_start < y_end) {
                if (dw == sw && dh == sh && d.bpp == tmp.bpp && by > 0u) {
                    const int64_t cx_lo = (sx + x_start < 0) ? -static_cast<int64_t>(sx) : x_start;
                    const int64_t cx_hi = (sx + x_end > static_cast<int64_t>(tmp.width)) ? (static_cast<int64_t>(tmp.width) - sx) : x_end;
                    if (cx_lo < cx_hi) {
                        const size_t span = static_cast<size_t>(cx_hi - cx_lo) * by;
                        const size_t s_xoff = static_cast<size_t>(sx + cx_lo) * by;
                        const size_t d_xoff = static_cast<size_t>(dx + cx_lo) * by;
                        for (int64_t y = y_start; y < y_end; ++y) {
                            const int64_t ry = static_cast<int64_t>(sy) + y;
                            if (ry < 0 || ry >= static_cast<int64_t>(tmp.height)) continue;
                            const uint32_t sr = tmp.top_down ? static_cast<uint32_t>(ry) : (tmp.height - 1u - static_cast<uint32_t>(ry));
                            const uint32_t ty = static_cast<uint32_t>(static_cast<int64_t>(dy) + y);
                            const uint32_t dr = d.top_down ? ty : (d.height - 1u - ty);
                            memmove(dp + static_cast<size_t>(dr) * d.pitch + d_xoff,
                                    sp + static_cast<size_t>(sr) * tmp.pitch + s_xoff, span);
                        }
                    }
                    return h;
                }
                uint64_t acc_y = static_cast<uint64_t>(y_start) * step_y;
                for (int64_t y = y_start; y < y_end; ++y, acc_y += step_y) {
                    const int64_t ry = static_cast<int64_t>(sy) + static_cast<int64_t>(acc_y >> 16);
                    if (ry < 0 || ry >= static_cast<int64_t>(tmp.height)) continue;
                    const uint32_t sr = tmp.top_down ? static_cast<uint32_t>(ry) : (tmp.height - 1u - static_cast<uint32_t>(ry));
                    const uint32_t ty = static_cast<uint32_t>(static_cast<int64_t>(dy) + y);
                    const uint32_t dr = d.top_down ? ty : (d.height - 1u - ty);
                    const uint8_t* srow = sp + static_cast<size_t>(sr) * tmp.pitch;
                    uint8_t* drow = dp + static_cast<size_t>(dr) * d.pitch;
                    uint64_t acc_x = static_cast<uint64_t>(x_start) * step_x;
                    for (int64_t x = x_start; x < x_end; ++x, acc_x += step_x) {
                        const int64_t rx = static_cast<int64_t>(sx) + static_cast<int64_t>(acc_x >> 16);
                        if (rx < 0 || rx >= static_cast<int64_t>(tmp.width)) continue;
                        const size_t dxp = static_cast<size_t>(static_cast<int64_t>(dx) + x);
                        if (d.bpp == tmp.bpp) {
                            memcpy(drow + dxp * by, srow + static_cast<size_t>(rx) * by, by);
                        } else if (d.bpp == 32u) {
                            uint32_t rgb = 0;
                            if (tmp.bpp == 8u) rgb = tmp.palette[srow[rx]];
                            else if (tmp.bpp == 24u) rgb = (static_cast<uint32_t>(srow[rx * 3 + 2]) << 16) | (static_cast<uint32_t>(srow[rx * 3 + 1]) << 8) | srow[rx * 3];
                            else if (tmp.bpp == 16u) {
                                uint16_t p16 = 0; memcpy(&p16, srow + rx * 2, 2);
                                const uint32_t r5 = (p16 >> 10) & 31u, g5 = (p16 >> 5) & 31u, b5 = p16 & 31u;
                                rgb = (((r5 << 3) | (r5 >> 2)) << 16) | (((g5 << 3) | (g5 >> 2)) << 8) | ((b5 << 3) | (b5 >> 2));
                            }
                            const uint32_t px = 0xFF000000u | rgb;
                            memcpy(drow + dxp * 4u, &px, 4u);
                        }
                    }
                }
            }
        }
        return h;
    }

    int32_t ox = 0, oy = 0;
    if (ddc && ddc->aux0) {
        if (HandleObj* wo = get_handle(ddc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) {
            wnd_screen_origin(ddc->aux0, ox, oy);
        }
    }
    present_gdi_bitmap_stretch(tmp, dx + ox, dy + oy, dw, dh, sx, sy, sw, sh);
    return h;
}

uint32_t Win::gdi_set_dibits_to_device(Machine&, abi::x86::VmRegs& regs) {
    // int SetDIBitsToDevice(hdc, xDest, yDest, w, h, xSrc, ySrc, StartScan, cLines, lpvBits, lpbmi, ColorUse)
    const uint32_t hdc_h      = arg(regs, 0);
    const int32_t dx          = static_cast<int32_t>(arg(regs, 1));
    const int32_t dy          = static_cast<int32_t>(arg(regs, 2));
    const int32_t dw          = static_cast<int32_t>(arg(regs, 3));
    const int32_t dh          = static_cast<int32_t>(arg(regs, 4));
    const int32_t sx          = static_cast<int32_t>(arg(regs, 5));
    const int32_t sy          = static_cast<int32_t>(arg(regs, 6));
    const uint32_t uStartScan = arg(regs, 7);
    const uint32_t cLines     = arg(regs, 8);
    const uint32_t bits       = arg(regs, 9);
    const uint32_t bmi        = arg(regs, 10);
    if (!bits || !bmi || !gptr(bmi, 40u) || dw <= 0 || dh <= 0) return 0u;
    const uint32_t hdr_sz = rd32(bmi + 0u);
    const int32_t w = static_cast<int32_t>(rd32(bmi + 4u));
    const int32_t raw_h = static_cast<int32_t>(rd32(bmi + 8u));
    const bool top_down = raw_h < 0;
    const int64_t h64 = top_down ? -static_cast<int64_t>(raw_h) : static_cast<int64_t>(raw_h);
    const uint16_t raw_bpp = rd16(bmi + 14u);
    const uint16_t bpp = raw_bpp ? raw_bpp : 8u;
    if (w <= 0 || w > 4096 || h64 <= 0 || h64 > 4096) return 0u;
    if (bpp != 8u && bpp != 16u && bpp != 24u && bpp != 32u) return 0u;
    const uint32_t h = static_cast<uint32_t>(h64);
    const uint32_t pitch = ((static_cast<uint32_t>(w) * bpp + 31u) / 32u) * 4u;
    const uint32_t scan_h = (cLines > 0 && cLines < h) ? cLines : h;
    const uint64_t total = static_cast<uint64_t>(pitch) * scan_h;
    if (total == 0 || total > _arena_size || total > 0xFFFFF000ull || !gptr(bits, static_cast<uint32_t>(total))) return 0u;

    // Intersect source scanline range [sy, sy + dh) with provided band [uStartScan, uStartScan + scan_h)
    const int64_t s_lo = static_cast<int64_t>(sy) > static_cast<int64_t>(uStartScan)
                             ? static_cast<int64_t>(sy) : static_cast<int64_t>(uStartScan);
    const int64_t s_hi = (static_cast<int64_t>(sy) + dh) < (static_cast<int64_t>(uStartScan) + scan_h)
                             ? (static_cast<int64_t>(sy) + dh) : (static_cast<int64_t>(uStartScan) + scan_h);
    if (s_lo >= s_hi) return 0u;
    const int32_t band_h = static_cast<int32_t>(s_hi - s_lo);
    const int32_t tmp_sy = top_down
                               ? static_cast<int32_t>(s_lo - static_cast<int64_t>(uStartScan))
                               : static_cast<int32_t>(static_cast<int64_t>(uStartScan) + scan_h - s_hi);
    const int32_t dest_y = top_down
                               ? static_cast<int32_t>(static_cast<int64_t>(dy) + (s_lo - static_cast<int64_t>(sy)))
                               : static_cast<int32_t>(static_cast<int64_t>(dy) + (static_cast<int64_t>(sy) + dh - s_hi));

    GdiBitmap tmp{};
    tmp.bits_va = bits;
    tmp.width = static_cast<uint32_t>(w);
    tmp.height = scan_h;
    tmp.bpp = bpp;
    tmp.pitch = pitch;
    tmp.top_down = top_down;
    const uint32_t color_use = arg(regs, 11);
    const uint32_t clr_used = rd32(bmi + 32u);
    const uint32_t n_colors = (clr_used > 0 && clr_used < 256u) ? clr_used : 256u;
    const uint32_t pal_off = (hdr_sz >= 40u && hdr_sz <= 124u) ? hdr_sz : 40u;
    for (uint32_t i = 0; i < 256u; ++i) {
        if (bpp == 8u && i < n_colors && color_use == 1u /* DIB_PAL_COLORS */ && gptr(bmi + pal_off + i * 2u, 2u)) {
            tmp.palette[i] = _gdi_palette[rd16(bmi + pal_off + i * 2u) & 0xFFu];
        } else if (bpp == 8u && i < n_colors && color_use == 0u && gptr(bmi + pal_off + i * 4u, 4u)) {
            tmp.palette[i] = (static_cast<uint32_t>(rd8(bmi + pal_off + i * 4u + 2u)) << 16) |
                             (static_cast<uint32_t>(rd8(bmi + pal_off + i * 4u + 1u)) << 8) |
                             rd8(bmi + pal_off + i * 4u + 0u);
        } else {
            tmp.palette[i] = _gdi_palette[i];
        }
    }

    HandleObj* ddc = get_handle(hdc_h, HandleKind::kDc);
    HandleObj* dbmp = (ddc && ddc->aux1) ? get_handle(ddc->aux1, HandleKind::kBitmap) : nullptr;
    if (dbmp && dbmp->dib && dbmp->dib->bits_va) {
        GdiBitmap& d = *dbmp->dib;
        const uint32_t dbpp = d.bpp;
        if (dbpp == 8u && bpp == 8u) memcpy(d.palette, tmp.palette, sizeof(d.palette));
        const uint64_t dsz = static_cast<uint64_t>(d.pitch) * d.height;
        uint8_t* dp = (dsz <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(dsz)) : nullptr;
        const uint8_t* sp = gptr(tmp.bits_va, static_cast<uint32_t>(total));
        if (dp && sp) {
            int64_t x_lo = 0, x_hi = dw;
            if (dx < 0) x_lo = -static_cast<int64_t>(dx);
            if (sx + x_lo < 0) x_lo = -static_cast<int64_t>(sx);
            if (static_cast<int64_t>(dx) + x_hi > static_cast<int64_t>(d.width)) x_hi = static_cast<int64_t>(d.width) - dx;
            if (static_cast<int64_t>(sx) + x_hi > static_cast<int64_t>(tmp.width)) x_hi = static_cast<int64_t>(tmp.width) - sx;
            if (x_lo < x_hi) {
                const uint32_t by = bpp / 8u;
                const size_t span = static_cast<size_t>(x_hi - x_lo) * by;
                for (int32_t y = 0; y < band_h; ++y) {
                    const int64_t ty = static_cast<int64_t>(dest_y) + y;
                    const int64_t ry = static_cast<int64_t>(tmp_sy) + y;
                    if (ty < 0 || ty >= static_cast<int64_t>(d.height) || ry < 0 || ry >= static_cast<int64_t>(tmp.height)) continue;
                    const uint32_t sr = tmp.top_down ? static_cast<uint32_t>(ry) : (tmp.height - 1u - static_cast<uint32_t>(ry));
                    const uint32_t dr = d.top_down ? static_cast<uint32_t>(ty) : (d.height - 1u - static_cast<uint32_t>(ty));
                    const uint8_t* srow = sp + static_cast<size_t>(sr) * tmp.pitch;
                    uint8_t* drow = dp + static_cast<size_t>(dr) * d.pitch;
                    if (dbpp == bpp) {
                        memcpy(drow + static_cast<size_t>(dx + x_lo) * by,
                               srow + static_cast<size_t>(sx + x_lo) * by, span);
                    } else if (dbpp == 32u) {
                        for (int64_t x = x_lo; x < x_hi; ++x) {
                            const int64_t tx = static_cast<int64_t>(dx) + x;
                            const int64_t rx = static_cast<int64_t>(sx) + x;
                            uint32_t rgb = 0;
                            if (bpp == 8u) rgb = tmp.palette[srow[rx]];
                            else if (bpp == 24u) rgb = (static_cast<uint32_t>(srow[rx * 3 + 2]) << 16) | (static_cast<uint32_t>(srow[rx * 3 + 1]) << 8) | srow[rx * 3];
                            else if (bpp == 16u) {
                                uint16_t p16 = 0; memcpy(&p16, srow + rx * 2, 2);
                                const uint32_t r5 = (p16 >> 10) & 31u, g5 = (p16 >> 5) & 31u, b5 = p16 & 31u;
                                rgb = (((r5 << 3) | (r5 >> 2)) << 16) | (((g5 << 3) | (g5 >> 2)) << 8) | ((b5 << 3) | (b5 >> 2));
                            }
                            const uint32_t px = 0xFF000000u | rgb;
                            memcpy(drow + static_cast<size_t>(tx) * 4u, &px, 4u);
                        }
                    }
                }
            }
        }
        return static_cast<uint32_t>(band_h);
    }

    int32_t ox = 0, oy = 0;
    if (ddc && ddc->aux0) {
        if (HandleObj* wo = get_handle(ddc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) {
            wnd_screen_origin(ddc->aux0, ox, oy);
        }
    }
    present_gdi_bitmap(tmp, dx + ox, dest_y + oy, dw, band_h, sx, tmp_sy);
    return static_cast<uint32_t>(band_h);
}

uint32_t Win::gdi_get_nearest_palette_index(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* obj = get_handle(arg(regs, 0), HandleKind::kPalette);
    uint32_t* entries = obj && obj->ddp ? obj->ddp->entries : _gdi_palette;
    const uint32_t cr = arg(regs, 1);
    const int32_t tr = static_cast<int32_t>(cr & 0xFFu);
    const int32_t tg = static_cast<int32_t>((cr >> 8) & 0xFFu);
    const int32_t tb = static_cast<int32_t>((cr >> 16) & 0xFFu);
    uint32_t best = 0u;
    int32_t best_dist = 0x7FFFFFFF;
    for (uint32_t i = 0; i < 256u; ++i) {
        const int32_t r = static_cast<int32_t>((entries[i] >> 16) & 0xFFu);
        const int32_t g = static_cast<int32_t>((entries[i] >> 8) & 0xFFu);
        const int32_t b = static_cast<int32_t>(entries[i] & 0xFFu);
        const int32_t d = (r - tr) * (r - tr) + (g - tg) * (g - tg) + (b - tb) * (b - tb);
        if (d < best_dist) {
            best_dist = d;
            best = i;
            if (d == 0) break;
        }
    }
    return best;
}

namespace {

// Compact 5x7 ASCII font (0x20..0x7E) for GDI TextOutA / ExtTextOutA / DrawTextA
constexpr uint8_t kGdiFont5x7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00}, {0x14,0x7F,0x14,0x7F,0x14},
    {0x24,0x2A,0x7F,0x2A,0x12}, {0x23,0x13,0x08,0x64,0x62}, {0x36,0x49,0x55,0x22,0x50}, {0x00,0x05,0x03,0x00,0x00},
    {0x00,0x1C,0x22,0x41,0x00}, {0x00,0x41,0x22,0x1C,0x00}, {0x14,0x08,0x3E,0x08,0x14}, {0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00}, {0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00}, {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4B,0x31},
    {0x18,0x14,0x12,0x7F,0x10}, {0x27,0x45,0x45,0x45,0x39}, {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x36,0x36,0x00,0x00}, {0x00,0x56,0x36,0x00,0x00},
    {0x08,0x14,0x22,0x41,0x00}, {0x14,0x14,0x14,0x14,0x14}, {0x00,0x41,0x22,0x14,0x08}, {0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3E}, {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x09,0x01}, {0x3E,0x41,0x49,0x49,0x7A},
    {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00}, {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41},
    {0x7F,0x40,0x40,0x40,0x40}, {0x7F,0x02,0x0C,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46}, {0x46,0x49,0x49,0x49,0x31},
    {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F}, {0x1F,0x20,0x40,0x20,0x1F}, {0x3F,0x40,0x38,0x40,0x3F},
    {0x63,0x14,0x08,0x14,0x63}, {0x07,0x08,0x70,0x08,0x07}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20}, {0x00,0x41,0x41,0x7F,0x00}, {0x04,0x02,0x01,0x02,0x04}, {0x40,0x40,0x40,0x40,0x40},
    {0x00,0x01,0x02,0x04,0x00}, {0x20,0x54,0x54,0x54,0x78}, {0x7F,0x48,0x44,0x44,0x38}, {0x38,0x44,0x44,0x44,0x20},
    {0x38,0x44,0x44,0x48,0x7F}, {0x38,0x54,0x54,0x54,0x18}, {0x08,0x7E,0x09,0x01,0x02}, {0x0C,0x52,0x52,0x52,0x3E},
    {0x7F,0x08,0x04,0x04,0x78}, {0x00,0x44,0x7D,0x40,0x00}, {0x20,0x40,0x44,0x3D,0x00}, {0x7F,0x10,0x28,0x44,0x00},
    {0x00,0x41,0x7F,0x40,0x00}, {0x7C,0x04,0x18,0x04,0x78}, {0x7C,0x08,0x04,0x04,0x78}, {0x38,0x44,0x44,0x44,0x38},
    {0x7C,0x14,0x14,0x14,0x08}, {0x08,0x14,0x14,0x18,0x7C}, {0x7C,0x08,0x04,0x04,0x08}, {0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20}, {0x3C,0x40,0x40,0x20,0x7C}, {0x1C,0x20,0x40,0x20,0x1C}, {0x3C,0x40,0x30,0x40,0x3C},
    {0x44,0x28,0x10,0x28,0x44}, {0x0C,0x50,0x50,0x50,0x3C}, {0x44,0x64,0x54,0x4C,0x44}, {0x00,0x08,0x36,0x41,0x00},
    {0x00,0x00,0x7F,0x00,0x00}, {0x00,0x41,0x36,0x08,0x00}, {0x08,0x04,0x08,0x10,0x08},
};

inline uint32_t gdi_colorref_to_argb(uint32_t cr) {
    return 0xFF000000u | ((cr & 0xFFu) << 16) | (cr & 0x0000FF00u) | ((cr >> 16) & 0xFFu);
}

} // namespace
void gdi_draw_text_pixels(uint8_t* dp, uint32_t bw, uint32_t bh, uint32_t pitch, uint32_t bpp, bool top_down,
                          int32_t x, int32_t y, int32_t clip_l, int32_t clip_t, int32_t clip_r, int32_t clip_b,
                          const std::string& text, uint32_t fg_argb, uint32_t bg_argb, bool opaque, int32_t scale) {
    if (!dp || (bpp != 32u && bpp != 8u)) return;
    if (scale < 1) scale = 1;
    if (scale > 3) scale = 3;
    const int32_t adv_x = 6 * scale;
    const int32_t cell_h = 7 * scale;
    int32_t cx = x;
    for (char ch : text) {
        if (ch == '\r') continue;
        if (ch == '\n') { cx = x; y += cell_h + scale; continue; }
        const uint8_t* g = (ch >= 0x20 && ch <= 0x7E) ? kGdiFont5x7[ch - 0x20] : kGdiFont5x7[0];
        for (int32_t row = 0; row < 7; ++row) {
            const uint8_t mask = static_cast<uint8_t>(1u << row);
            for (int32_t sy = 0; sy < scale; ++sy) {
                const int32_t py = y + row * scale + sy;
                if (py < clip_t || py >= clip_b || py < 0 || py >= static_cast<int32_t>(bh)) continue;
                const uint32_t dr = top_down ? static_cast<uint32_t>(py) : (bh - 1u - static_cast<uint32_t>(py));
                uint8_t* drow = dp + static_cast<size_t>(dr) * pitch;
                for (int32_t col = 0; col < 6; ++col) {
                    const bool on = (col < 5) && ((g[col] & mask) != 0u);
                    if (!on && !opaque) continue;
                    const uint32_t px_col = on ? fg_argb : bg_argb;
                    for (int32_t sx = 0; sx < scale; ++sx) {
                        const int32_t px = cx + col * scale + sx;
                        if (px < clip_l || px >= clip_r || px < 0 || px >= static_cast<int32_t>(bw)) continue;
                        if (bpp == 8) drow[px] = static_cast<uint8_t>(px_col);
                        else memcpy(drow + static_cast<size_t>(px) * 4u, &px_col, 4u);
                    }
                }
            }
        }
        cx += adv_x;
    }
}


uint32_t Win::gdi_pat_blt(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const int32_t dx = static_cast<int32_t>(arg(regs, 1));
    const int32_t dy = static_cast<int32_t>(arg(regs, 2));
    const int32_t w  = static_cast<int32_t>(arg(regs, 3));
    const int32_t h  = static_cast<int32_t>(arg(regs, 4));
    const uint32_t rop = arg(regs, 5);
    if (w <= 0 || h <= 0) return 1u;
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    if (!dc) return 1u;
    bool is_null = false;
    const uint32_t pat_cr = resolve_brush_colorref(dc->brush_h, is_null);
    if (is_null && (rop == 0x00F00021u || rop == 0x005A0049u)) return 1u;
    const uint32_t pat_argb = gdi_colorref_to_argb(pat_cr);
    const uint32_t fill32 = (rop == 0x00FF0062u) ? 0xFFFFFFFFu :
                            (rop == 0x00000042u ? 0xFF000000u : pat_argb);
    const bool is_inv = (rop == 0x00550009u /* DSTINVERT */);
    const bool is_patinv = (rop == 0x005A0049u /* PATINVERT */);
    if (rop != 0x00000042u && rop != 0x00FF0062u && rop != 0x00F00021u && !is_inv && !is_patinv) return 1u;

    HandleObj* bmp = dc->aux1 ? get_handle(dc->aux1, HandleKind::kBitmap) : nullptr;
    if (bmp && bmp->dib) {
        GdiBitmap& d = *bmp->dib;
        const uint64_t dsz = static_cast<uint64_t>(d.pitch) * d.height;
        uint8_t* dp = (dsz <= _arena_size && dsz <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(dsz)) : nullptr;
        if (!dp) return 1u;
        const int64_t x0 = dx < 0 ? 0 : dx;
        const int64_t y0 = dy < 0 ? 0 : dy;
        int64_t x1 = static_cast<int64_t>(dx) + w; if (x1 > static_cast<int64_t>(d.width)) x1 = d.width;
        int64_t y1 = static_cast<int64_t>(dy) + h; if (y1 > static_cast<int64_t>(d.height)) y1 = d.height;
        for (int64_t y = y0; y < y1; ++y) {
            const uint32_t dr = d.top_down ? static_cast<uint32_t>(y) : (d.height - 1u - static_cast<uint32_t>(y));
            uint8_t* row = dp + static_cast<size_t>(dr) * d.pitch;
            if (d.bpp == 32u) {
                for (int64_t x = x0; x < x1; ++x) {
                    uint32_t px = fill32;
                    if (is_inv || is_patinv) {
                        uint32_t cur = 0; memcpy(&cur, row + static_cast<size_t>(x) * 4u, 4u);
                        px = is_inv ? (0xFF000000u | (~cur & 0x00FFFFFFu))
                                    : (0xFF000000u | ((cur ^ pat_argb) & 0x00FFFFFFu));
                    }
                    memcpy(row + static_cast<size_t>(x) * 4u, &px, 4u);
                }
            }
        }
        return 1u;
    }

    int32_t ox = 0, oy = 0;
    if (dc->aux0) {
        if (HandleObj* wo = get_handle(dc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) {
            wnd_screen_origin(dc->aux0, ox, oy);
        }
    }
    ensure_pic(static_cast<uint32_t>(dx + ox + w > 640 ? dx + ox + w : 640),
               static_cast<uint32_t>(dy + oy + h > 480 ? dy + oy + h : 480));
    const int64_t x0 = (static_cast<int64_t>(dx) + ox) < 0 ? 0 : (static_cast<int64_t>(dx) + ox);
    const int64_t y0 = (static_cast<int64_t>(dy) + oy) < 0 ? 0 : (static_cast<int64_t>(dy) + oy);
    int64_t x1 = static_cast<int64_t>(dx) + ox + w; if (x1 > static_cast<int64_t>(_pic.width)) x1 = _pic.width;
    int64_t y1 = static_cast<int64_t>(dy) + oy + h; if (y1 > static_cast<int64_t>(_pic.height)) y1 = _pic.height;
    if (x0 < x1 && y0 < y1) {
        for (int64_t y = y0; y < y1; ++y) {
            uint32_t* row = _pic.pixels.data() + static_cast<size_t>(y) * _pic.width;
            for (int64_t x = x0; x < x1; ++x) {
                if (is_inv) row[x] = 0xFF000000u | (~row[x] & 0x00FFFFFFu);
                else if (is_patinv) row[x] = 0xFF000000u | ((row[x] ^ pat_argb) & 0x00FFFFFFu);
                else row[x] = fill32;
            }
        }
        if (_allow_window && _window) _window->show(_pic, false, static_cast<uint32_t>(y0), static_cast<uint32_t>(y1));
    }
    return 1u;
}

uint32_t Win::gdi_set_text_color(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* dc = get_handle(arg(regs, 0), HandleKind::kDc);
    if (!dc) return 0u;
    const uint32_t prev = dc->text_color;
    dc->text_color = arg(regs, 1);
    return prev;
}

uint32_t Win::gdi_set_bk_color(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* dc = get_handle(arg(regs, 0), HandleKind::kDc);
    if (!dc) return 0x00FFFFFFu;
    const uint32_t prev = dc->bk_color;
    dc->bk_color = arg(regs, 1);
    return prev;
}

uint32_t Win::gdi_set_bk_mode(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* dc = get_handle(arg(regs, 0), HandleKind::kDc);
    if (!dc) return 2u;
    const uint32_t prev = dc->bk_mode;
    dc->bk_mode = arg(regs, 1);
    return prev;
}

uint32_t Win::gdi_text_out_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    int32_t x = static_cast<int32_t>(arg(regs, 1));
    int32_t y = static_cast<int32_t>(arg(regs, 2));
    const uint32_t str_va = arg(regs, 3);
    const int32_t count = static_cast<int32_t>(arg(regs, 4));
    if (!str_va || count <= 0) return 1u;
    const std::string text = read_cstr(str_va, static_cast<size_t>(count > 1024 ? 1024 : count));
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    HandleObj* bmp = (dc && dc->aux1) ? get_handle(dc->aux1, HandleKind::kBitmap) : nullptr;
    int32_t scale = 1;
    if (dc && dc->font_h) {
        if (HandleObj* fo = get_handle(dc->font_h, HandleKind::kFont); fo && fo->aux0 >= 18u) scale = 2;
    }
    uint32_t fg = gdi_colorref_to_argb(dc ? dc->text_color : 0u);
    uint32_t bg = gdi_colorref_to_argb(dc ? dc->bk_color : 0x00FFFFFFu);
    const bool opaque = !dc || dc->bk_mode != 1u;
    if (bmp && bmp->dib && (bmp->dib->bpp == 32u || bmp->dib->bpp == 8u)) {
        GdiBitmap& d = *bmp->dib;
        if (d.bpp == 8u) {
            fg = palette_index(d.palette, dc->text_color);
            bg = palette_index(d.palette, dc->bk_color);
            const int width = 6 * scale * static_cast<int>(text.size());
            if (dc->text_align & 1) {
                x = dc->cur_x;
                y = dc->cur_y;
                dc->cur_x = static_cast<int32_t>(static_cast<uint32_t>(x) + width);
            }
            if ((dc->text_align & 6) == 6) x -= width / 2;
            else if (dc->text_align & 2) x -= width;
            if (dc->text_align & 8) y -= 7 * scale;
        }
        const uint64_t dsz = static_cast<uint64_t>(d.pitch) * d.height;
        if (uint8_t* dp = (dsz <= _arena_size && dsz <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(dsz)) : nullptr) {
            gdi_draw_text_pixels(dp, d.width, d.height, d.pitch, d.bpp, d.top_down,
                                 x, y, 0, 0, static_cast<int32_t>(d.width), static_cast<int32_t>(d.height),
                                 text, fg, bg, opaque, scale);
        }
    } else if (!bmp && _pic.width && _pic.height && _pic.pixels.size() == size_t{_pic.width} * _pic.height) {
        int32_t ox = 0, oy = 0;
        if (dc && dc->aux0) {
            if (HandleObj* wo = get_handle(dc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) wnd_screen_origin(dc->aux0, ox, oy);
        }
        gdi_draw_text_pixels(reinterpret_cast<uint8_t*>(_pic.pixels.data()), _pic.width, _pic.height, _pic.width * 4u, 32u, true,
                             x + ox, y + oy, 0, 0, static_cast<int32_t>(_pic.width), static_cast<int32_t>(_pic.height),
                             text, fg, bg, opaque, scale);
        if (_allow_window && _window) _window->show(_pic, false, 0u, ~0u);
    }
    return 1u;
}

uint32_t Win::gdi_text_out_w(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const int32_t x = static_cast<int32_t>(arg(regs, 1));
    const int32_t y = static_cast<int32_t>(arg(regs, 2));
    const uint32_t str_va = arg(regs, 3);
    const int32_t count = static_cast<int32_t>(arg(regs, 4));
    if (!str_va || count <= 0) return 1u;
    const std::string text = read_wstr_ascii(str_va, static_cast<size_t>(count > 1024 ? 1024 : count));
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    HandleObj* bmp = (dc && dc->aux1) ? get_handle(dc->aux1, HandleKind::kBitmap) : nullptr;
    int32_t scale = 1;
    if (dc && dc->font_h) {
        if (HandleObj* fo = get_handle(dc->font_h, HandleKind::kFont); fo && fo->aux0 >= 18u) scale = 2;
    }
    const uint32_t fg = gdi_colorref_to_argb(dc ? dc->text_color : 0u);
    const uint32_t bg = gdi_colorref_to_argb(dc ? dc->bk_color : 0x00FFFFFFu);
    const bool opaque = !dc || dc->bk_mode != 1u;
    if (bmp && bmp->dib && bmp->dib->bpp == 32u) {
        GdiBitmap& d = *bmp->dib;
        const uint64_t dsz = static_cast<uint64_t>(d.pitch) * d.height;
        if (uint8_t* dp = (dsz <= _arena_size && dsz <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(dsz)) : nullptr) {
            gdi_draw_text_pixels(dp, d.width, d.height, d.pitch, d.bpp, d.top_down,
                                 x, y, 0, 0, static_cast<int32_t>(d.width), static_cast<int32_t>(d.height),
                                 text, fg, bg, opaque, scale);
        }
    } else if (!bmp && _pic.width && _pic.height && _pic.pixels.size() == size_t{_pic.width} * _pic.height) {
        int32_t ox = 0, oy = 0;
        if (dc && dc->aux0) {
            if (HandleObj* wo = get_handle(dc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) wnd_screen_origin(dc->aux0, ox, oy);
        }
        gdi_draw_text_pixels(reinterpret_cast<uint8_t*>(_pic.pixels.data()), _pic.width, _pic.height, _pic.width * 4u, 32u, true,
                             x + ox, y + oy, 0, 0, static_cast<int32_t>(_pic.width), static_cast<int32_t>(_pic.height),
                             text, fg, bg, opaque, scale);
        if (_allow_window && _window) _window->show(_pic, false, 0u, ~0u);
    }
    return 1u;
}

uint32_t Win::gdi_ext_text_out_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const int32_t x = static_cast<int32_t>(arg(regs, 1));
    const int32_t y = static_cast<int32_t>(arg(regs, 2));
    const uint32_t opts = arg(regs, 3);
    const uint32_t rva = arg(regs, 4);
    const uint32_t str_va = arg(regs, 5);
    const uint32_t count = arg(regs, 6);
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    HandleObj* bmp = (dc && dc->aux1) ? get_handle(dc->aux1, HandleKind::kBitmap) : nullptr;
    if (!bmp || !bmp->dib || bmp->dib->bpp != 32u) return 1u;
    GdiBitmap& d = *bmp->dib;
    const uint64_t dsz = static_cast<uint64_t>(d.pitch) * d.height;
    uint8_t* dp = (dsz <= _arena_size && dsz <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(dsz)) : nullptr;
    if (!dp) return 1u;
    int32_t cl = 0, ct = 0, cr = static_cast<int32_t>(d.width), cb = static_cast<int32_t>(d.height);
    if (rva && gptr(rva, 16u)) {
        const int32_t rl = static_cast<int32_t>(rd32(rva + 0u));
        const int32_t rt = static_cast<int32_t>(rd32(rva + 4u));
        const int32_t rr = static_cast<int32_t>(rd32(rva + 8u));
        const int32_t rb = static_cast<int32_t>(rd32(rva + 12u));
        if (opts & 2u /* ETO_OPAQUE */) {
            const uint32_t bg = gdi_colorref_to_argb(dc->bk_color);
            for (int32_t yy = rt < 0 ? 0 : rt; yy < rb && yy < static_cast<int32_t>(d.height); ++yy) {
                const uint32_t dr = d.top_down ? static_cast<uint32_t>(yy) : (d.height - 1u - static_cast<uint32_t>(yy));
                uint8_t* row = dp + static_cast<size_t>(dr) * d.pitch;
                for (int32_t xx = rl < 0 ? 0 : rl; xx < rr && xx < static_cast<int32_t>(d.width); ++xx) {
                    memcpy(row + static_cast<size_t>(xx) * 4u, &bg, 4u);
                }
            }
        }
        if (opts & 4u /* ETO_CLIPPED */) { cl = rl; ct = rt; cr = rr; cb = rb; }
    }
    if (str_va && count > 0) {
        const std::string text = read_cstr(str_va, count > 1024u ? 1024u : count);
        int32_t scale = 1;
        if (dc->font_h) {
            if (HandleObj* fo = get_handle(dc->font_h, HandleKind::kFont); fo && fo->aux0 >= 18u) scale = 2;
        }
        gdi_draw_text_pixels(dp, d.width, d.height, d.pitch, d.bpp, d.top_down,
                             x, y, cl, ct, cr, cb, text,
                             gdi_colorref_to_argb(dc->text_color), gdi_colorref_to_argb(dc->bk_color),
                             dc->bk_mode != 1u, scale);
    }
    return 1u;
}

uint32_t Win::u32_draw_text_a(Machine&, abi::x86::VmRegs& regs) { return u32_draw_text_common(regs, false); }
uint32_t Win::u32_draw_text_w(Machine&, abi::x86::VmRegs& regs) { return u32_draw_text_common(regs, true); }

uint32_t Win::u32_draw_text_common(abi::x86::VmRegs& regs, bool wide) {
    const uint32_t hdc = arg(regs, 0);
    const uint32_t str_va = arg(regs, 1);
    const int32_t count = static_cast<int32_t>(arg(regs, 2));
    const uint32_t rva = arg(regs, 3);
    const uint32_t fmt = arg(regs, 4);
    if (!str_va || !rva || !gptr(rva, 16u)) return 0u;
    const size_t maxc = (count < 0) ? 1024u : static_cast<size_t>(count > 1024 ? 1024 : count);
    const std::string raw = wide ? read_wstr_ascii(str_va, maxc) : read_cstr(str_va, maxc);
    std::string text;
    text.reserve(raw.size());
    for (char ch : raw) if (ch != '&' || (fmt & 0x0800u /* DT_NOPREFIX */)) text.push_back(ch);

    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    int32_t scale = 1;
    if (dc && dc->font_h) {
        if (HandleObj* fo = get_handle(dc->font_h, HandleKind::kFont); fo && fo->aux0 >= 18u) scale = 2;
    }
    const int32_t tw = static_cast<int32_t>(text.size()) * 6 * scale;
    const int32_t th = 7 * scale;
    const int32_t rl = static_cast<int32_t>(rd32(rva + 0u));
    const int32_t rt = static_cast<int32_t>(rd32(rva + 4u));
    const int32_t rr = static_cast<int32_t>(rd32(rva + 8u));
    const int32_t rb = static_cast<int32_t>(rd32(rva + 12u));
    if (fmt & 0x0400u /* DT_CALCRECT */) {
        wr32(rva + 8u, static_cast<uint32_t>(rl + tw));
        wr32(rva + 12u, static_cast<uint32_t>(rt + th));
        return static_cast<uint32_t>(th);
    }
    int32_t dx = rl, dy = rt;
    if (fmt & 0x0001u /* DT_CENTER */) dx = rl + ((rr - rl) - tw) / 2;
    else if (fmt & 0x0002u /* DT_RIGHT */) dx = rr - tw;
    if (fmt & 0x0004u /* DT_VCENTER */) dy = rt + ((rb - rt) - th) / 2;
    else if (fmt & 0x0008u /* DT_BOTTOM */) dy = rb - th;

    HandleObj* bmp = (dc && dc->aux1) ? get_handle(dc->aux1, HandleKind::kBitmap) : nullptr;
    const bool noclip = (fmt & 0x0100u /* DT_NOCLIP */) != 0u;
    if (bmp && bmp->dib && bmp->dib->bpp == 32u) {
        GdiBitmap& d = *bmp->dib;
        const uint64_t dsz = static_cast<uint64_t>(d.pitch) * d.height;
        if (uint8_t* dp = (dsz <= _arena_size && dsz <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(dsz)) : nullptr) {
            gdi_draw_text_pixels(dp, d.width, d.height, d.pitch, d.bpp, d.top_down,
                                 dx, dy,
                                 noclip ? 0 : rl, noclip ? 0 : rt,
                                 noclip ? static_cast<int32_t>(d.width) : rr,
                                 noclip ? static_cast<int32_t>(d.height) : rb,
                                 text,
                                 gdi_colorref_to_argb(dc->text_color), gdi_colorref_to_argb(dc->bk_color),
                                 dc->bk_mode != 1u, scale);
        }
    } else if (!bmp && _pic.width && _pic.height && _pic.pixels.size() == size_t{_pic.width} * _pic.height) {
        int32_t ox = 0, oy = 0;
        if (dc && dc->aux0) {
            if (HandleObj* wo = get_handle(dc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) wnd_screen_origin(dc->aux0, ox, oy);
        }
        gdi_draw_text_pixels(reinterpret_cast<uint8_t*>(_pic.pixels.data()), _pic.width, _pic.height, _pic.width * 4u, 32u, true,
                             dx + ox, dy + oy,
                             noclip ? 0 : rl + ox, noclip ? 0 : rt + oy,
                             noclip ? static_cast<int32_t>(_pic.width) : rr + ox,
                             noclip ? static_cast<int32_t>(_pic.height) : rb + oy,
                             text,
                             gdi_colorref_to_argb(dc ? dc->text_color : 0u), gdi_colorref_to_argb(dc ? dc->bk_color : 0x00FFFFFFu),
                             !dc || dc->bk_mode != 1u, scale);
        if (_allow_window && _window) _window->show(_pic, false, 0u, ~0u);
    }
    return static_cast<uint32_t>(th);
}

uint32_t Win::sh_shell_execute_a(Machine&, abi::x86::VmRegs&) {
    return 33u; // HINSTANCE > 32 indicates success
}

// ============================================================================
// Extended user32 & gdi32
// ============================================================================

uint32_t Win::u32_load_string_w(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hinst = arg(regs, 0);
    const uint32_t uid   = arg(regs, 1);
    const uint32_t buf   = arg(regs, 2);
    const uint32_t cap   = arg(regs, 3);
    const uint32_t block_id = (uid >> 4) + 1u;
    const uint32_t index = uid & 15u;
    uint32_t rsz = 0;
    const uint32_t va = find_pe_resource(hinst, 6u /* RT_STRING */, {}, block_id, {}, rsz);
    if (!va || !rsz) return 0u;
    uint32_t off = 0;
    for (uint32_t i = 0; i <= index && off + 2u <= rsz; ++i) {
        const uint16_t slen = rd16(va + off);
        off += 2u;
        if (i == index) {
            if (!buf || !cap) return slen;
            const uint32_t n = slen < (cap - 1u) ? slen : (cap - 1u);
            for (uint32_t k = 0; k < n && off + (k + 1u) * 2u <= rsz; ++k) {
                wr16(buf + k * 2u, rd16(va + off + k * 2u));
            }
            wr16(buf + n * 2u, 0u);
            return n;
        }
        const uint32_t bytes = static_cast<uint32_t>(slen) * 2u;
        if (bytes > rsz - off) break;
        off += bytes;
    }
    return 0u;
}

uint32_t Win::u32_load_string_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hinst = arg(regs, 0);
    const uint32_t uid   = arg(regs, 1);
    const uint32_t buf   = arg(regs, 2);
    const uint32_t cap   = arg(regs, 3);
    const uint32_t block_id = (uid >> 4) + 1u;
    const uint32_t index = uid & 15u;
    uint32_t rsz = 0;
    const uint32_t va = find_pe_resource(hinst, 6u /* RT_STRING */, {}, block_id, {}, rsz);
    if (!va || !rsz) return 0u;
    uint32_t off = 0;
    for (uint32_t i = 0; i <= index && off + 2u <= rsz; ++i) {
        const uint16_t slen = rd16(va + off);
        off += 2u;
        if (i == index) {
            std::string s;
            for (uint16_t k = 0; k < slen && off + (k + 1u) * 2u <= rsz; ++k) {
                s.push_back(static_cast<char>(rd16(va + off + k * 2u) & 0xFFu));
            }
            if (!buf || !cap) return static_cast<uint32_t>(s.size());
            return write_cstr(buf, cap, s);
        }
        const uint32_t bytes = static_cast<uint32_t>(slen) * 2u;
        if (bytes > rsz - off) break;
        off += bytes;
    }
    return 0u;
}

uint32_t Win::u32_call_wndproc_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t proc = arg(regs, 0);
    const uint32_t args[4] = {arg(regs, 1), arg(regs, 2), arg(regs, 3), arg(regs, 4)};
    if (proc == _def_wndproc_va) {
        return def_wndproc_dispatch(regs, args[0], args[1], args[2], args[3]);
    }
    if (proc) {
        invoke_callback(regs, proc, args, 4u);
        return 0u;
    }
    return 0u;
}

uint32_t Win::u32_set_prop_a(Machine&, abi::x86::VmRegs& regs) {
    constexpr size_t kMaxWndProps = 4096u;
    const uint32_t hwnd = arg(regs, 0);
    const uint32_t key_arg = arg(regs, 1);
    const uint32_t val = arg(regs, 2);
    const std::string key = key_arg < 0x10000u ? ("#" + std::to_string(key_arg)) : to_lower(read_cstr(key_arg));
    auto& pmap = _wnd_props[hwnd];
    const bool existed = pmap.find(key) != pmap.end();
    if (!existed && _wnd_props_count >= kMaxWndProps) return 0u;
    pmap[key] = val;
    if (!existed) ++_wnd_props_count;
    return 1u;
}

uint32_t Win::u32_get_prop_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    const uint32_t key_arg = arg(regs, 1);
    const std::string key = key_arg < 0x10000u ? ("#" + std::to_string(key_arg)) : to_lower(read_cstr(key_arg));
    auto it = _wnd_props.find(hwnd);
    if (it == _wnd_props.end()) return 0u;
    auto vit = it->second.find(key);
    return vit != it->second.end() ? vit->second : 0u;
}

uint32_t Win::u32_remove_prop_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    const uint32_t key_arg = arg(regs, 1);
    const std::string key = key_arg < 0x10000u ? ("#" + std::to_string(key_arg)) : to_lower(read_cstr(key_arg));
    auto it = _wnd_props.find(hwnd);
    if (it == _wnd_props.end()) return 0u;
    auto vit = it->second.find(key);
    if (vit == it->second.end()) return 0u;
    const uint32_t prev = vit->second;
    it->second.erase(vit);
    if (_wnd_props_count > 0) --_wnd_props_count;
    return prev;
}

uint32_t Win::u32_find_window_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t cls_va = arg(regs, 0), title_va = arg(regs, 1);
    const std::string want_cls = resolve_class_name(cls_va, false);
    const std::string want_title = title_va ? to_lower(read_cstr(title_va)) : "";
    for (size_t i = 1; i < _handles.size(); ++i) {
        if (_handles[i].kind != HandleKind::kWindow || !_handles[i].wnd) continue;
        if (!want_cls.empty() && to_lower(_handles[i].wnd->class_name) != want_cls) continue;
        if (!want_title.empty() && to_lower(_handles[i].wnd->title) != want_title) continue;
        return static_cast<uint32_t>((i << 2) + 0x100u);
    }
    return 0u;
}

uint32_t Win::k32_ret_efail(Machine&, abi::x86::VmRegs&) {
    return 0x80004005u; // E_FAIL
}

uint32_t Win::sh_get_desktop_folder(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t out = arg(regs, 0);
    if (!out) return 0x80070057u;
    if (!_sh_folder_obj) {
        _sh_folder_obj = heap_alloc(8u, true);
        if (_sh_folder_obj) wr32(_sh_folder_obj, _vt_shfolder);
    }
    wr32(out, _sh_folder_obj);
    return _sh_folder_obj ? 0u : 0x8007000Eu;
}

uint32_t Win::sh_get_malloc(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t out = arg(regs, 0);
    if (!out) return 0x80070057u;
    if (!_sh_malloc_obj) {
        _sh_malloc_obj = heap_alloc(8u, true);
        if (_sh_malloc_obj) wr32(_sh_malloc_obj, _vt_shmalloc);
    }
    wr32(out, _sh_malloc_obj);
    return _sh_malloc_obj ? 0u : 0x8007000Eu;
}

uint32_t Win::sh_malloc_alloc(Machine&, abi::x86::VmRegs& regs) { return heap_alloc(arg(regs, 1), true); }
uint32_t Win::sh_malloc_realloc(Machine&, abi::x86::VmRegs& regs) { return heap_realloc(arg(regs, 1), arg(regs, 2), true); }
uint32_t Win::sh_malloc_free(Machine&, abi::x86::VmRegs& regs) { (void)heap_free(arg(regs, 1)); return 0u; }
uint32_t Win::sh_malloc_get_size(Machine&, abi::x86::VmRegs& regs) { return heap_size(arg(regs, 1)); }
uint32_t Win::sh_folder_enum(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t out = arg(regs, 3);
    if (!out) return 0x80070057u;
    if (!_sh_enum_obj) {
        _sh_enum_obj = heap_alloc(8u, true);
        if (_sh_enum_obj) wr32(_sh_enum_obj, _vt_shenum);
    }
    wr32(out, _sh_enum_obj);
    return _sh_enum_obj ? 0u : 0x8007000Eu;
}
uint32_t Win::sh_enum_next(Machine&, abi::x86::VmRegs& regs) {
    if (const uint32_t pf = arg(regs, 3)) wr32(pf, 0u);
    return 1u; // S_FALSE (end of enumeration)
}

uint32_t Win::ole_co_create_instance(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t rclsid = arg(regs, 0);
    const uint32_t riid   = arg(regs, 3);
    const uint32_t ppv    = arg(regs, 4);
    if (!ppv) return 0x80070057u;
    wr32(ppv, 0u);

    const uint8_t* clsid = rclsid ? gptr(rclsid, 16u) : nullptr;
    const uint8_t* iid   = riid ? gptr(riid, 16u) : nullptr;

    static constexpr uint8_t kClsidDSound[16] = {
        0x46, 0xD9, 0xD4, 0x47, 0xE8, 0x62, 0xCF, 0x11, 0x93, 0xBC, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00
    };
    static constexpr uint8_t kIidDSound[16] = {
        0x83, 0xFA, 0x9A, 0x27, 0x81, 0x49, 0xCE, 0x11, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60
    };
    static constexpr uint8_t kClsidDDraw[16] = {
        0xE0, 0x0E, 0xB7, 0xD7, 0x40, 0x43, 0xCF, 0x11, 0xB0, 0x63, 0x00, 0x20, 0xAF, 0xC2, 0xCD, 0x35
    };
    static constexpr uint8_t kClsidShellLink[16] = {
        0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46
    };

    if ((clsid && memcmp(clsid, kClsidDSound, 16u) == 0) || (iid && memcmp(iid, kIidDSound, 16u) == 0)) {
        HandleObj obj;
        obj.kind = HandleKind::kDSound;
        obj.aux0 = 1u;
        const uint32_t h = alloc_handle(std::move(obj));
        if (!h) return 0x8007000Eu;
        const uint32_t com_va = heap_alloc(8u, true);
        if (!com_va) { close_handle(h); return 0x8007000Eu; }
        wr32(com_va + 0u, _vt_dsound);
        wr32(com_va + 4u, h);
        if (HandleObj* o = get_handle(h, HandleKind::kDSound)) o->aux2 = com_va;
        wr32(ppv, com_va);
        return 0u;
    }
    if (clsid && memcmp(clsid, kClsidDDraw, 16u) == 0) {
        HandleObj obj;
        obj.kind = HandleKind::kDDraw;
        obj.aux0 = 1u;
        const uint32_t h = alloc_handle(std::move(obj));
        if (!h) return 0x8007000Eu;
        const uint32_t com_va = heap_alloc(8u, true);
        if (!com_va) { close_handle(h); return 0x8007000Eu; }
        wr32(com_va + 0u, _vt_ddraw);
        wr32(com_va + 4u, h);
        if (HandleObj* o = get_handle(h, HandleKind::kDDraw)) o->aux2 = com_va;
        wr32(ppv, com_va);
        return 0u;
    }
    if (!clsid || memcmp(clsid, kClsidShellLink, 16u) == 0) {
        if (!_sh_link_obj) {
            _sh_link_obj = heap_alloc(8u, true);
            if (_sh_link_obj) wr32(_sh_link_obj, _vt_shlink);
        }
        wr32(ppv, _sh_link_obj);
        return _sh_link_obj ? 0u : 0x8007000Eu;
    }
    return 0x80040154u; // REGDB_E_CLASSNOTREG
}

uint32_t Win::sh_link_qi(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t ppv = arg(regs, 2);
    if (!ppv) return 0x80070057u;
    if (!_sh_persist_obj) {
        _sh_persist_obj = heap_alloc(8u, true);
        if (_sh_persist_obj) wr32(_sh_persist_obj, _vt_shpersist);
    }
    wr32(ppv, _sh_persist_obj);
    return _sh_persist_obj ? 0u : 0x8007000Eu;
}

uint32_t Win::sh_persist_save(Machine&, abi::x86::VmRegs& regs) {
    const std::string wpath = read_wstr_ascii(arg(regs, 1));
    if (!wpath.empty()) {
        bool is_ro = false;
        const int fd = win_open(wpath, O_WRONLY | O_CREAT | O_TRUNC, 0644, true, &is_ro);
        if (fd < 0) {
            return is_ro ? 0x80070005u /* E_ACCESSDENIED */ : 0x80004005u /* E_FAIL */;
        }
        const char hdr[4] = {'L', 0, 0, 0};
        (void)::write(fd, hdr, sizeof(hdr));
        ::close(fd);
    }
    return 0u; // S_OK
}

uint32_t Win::u32_get_window_text_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    for (const DialogState& d : _dlg_stack) {
        if (d.hdlg == hwnd) return write_cstr(arg(regs, 1), arg(regs, 2), d.title);
        for (const DlgCtrl& c : d.ctrls) {
            if (c.hwnd == hwnd) return write_cstr(arg(regs, 1), arg(regs, 2), c.text);
        }
    }
    HandleObj* h = get_handle(hwnd, HandleKind::kWindow);
    if (!h || !h->wnd) return 0u;
    return write_cstr(arg(regs, 1), arg(regs, 2), h->wnd->title);
}

uint32_t Win::u32_set_window_text_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    const std::string txt = read_cstr(arg(regs, 1));
    bool hit_dlg = false;
    for (DialogState& d : _dlg_stack) {
        if (d.hdlg == hwnd) { d.title = txt; d.dirty = true; hit_dlg = true; }
        for (DlgCtrl& c : d.ctrls) {
            if (c.hwnd == hwnd) { c.text = txt; d.dirty = true; hit_dlg = true; }
        }
    }
    if (hit_dlg) maybe_render_active_dialog(false);
    HandleObj* h = get_handle(hwnd, HandleKind::kWindow);
    if (!h || !h->wnd) return 0u;
    h->wnd->title = txt;
    return 1u;
}

uint32_t Win::u32_is_window(Machine&, abi::x86::VmRegs& regs) {
    return get_handle(arg(regs, 0), HandleKind::kWindow) ? 1u : 0u;
}

uint32_t Win::u32_get_window_text_len_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    for (const DialogState& d : _dlg_stack) {
        if (d.hdlg == hwnd) return static_cast<uint32_t>(d.title.size());
        for (const DlgCtrl& c : d.ctrls) if (c.hwnd == hwnd) return static_cast<uint32_t>(c.text.size());
    }
    HandleObj* h = get_handle(hwnd, HandleKind::kWindow);
    return (h && h->wnd) ? static_cast<uint32_t>(h->wnd->title.size()) : 0u;
}

uint32_t Win::u32_is_window_visible(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 0), HandleKind::kWindow);
    return (h && h->wnd && h->wnd->visible) ? 1u : 0u;
}

uint32_t Win::u32_is_window_enabled(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 0), HandleKind::kWindow);
    return (h && h->wnd && h->wnd->enabled) ? 1u : 0u;
}

uint32_t Win::u32_enable_window(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 0), HandleKind::kWindow);
    if (!h || !h->wnd) return 0u;
    const bool was_disabled = !h->wnd->enabled;
    h->wnd->enabled = arg(regs, 1) != 0u;
    return was_disabled ? 1u : 0u;
}

uint32_t Win::u32_is_child(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t parent = arg(regs, 0);
    uint32_t cur = arg(regs, 1);
    for (int d = 0; d < 32 && cur; ++d) {
        HandleObj* h = get_handle(cur, HandleKind::kWindow);
        if (!h || !h->wnd) return 0u;
        if (h->wnd->parent == parent && parent != 0u) return 1u;
        cur = h->wnd->parent;
    }
    return 0u;
}

uint32_t Win::u32_get_parent(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 0), HandleKind::kWindow);
    return (h && h->wnd) ? h->wnd->parent : 0u;
}

uint32_t Win::u32_get_desktop_window(Machine&, abi::x86::VmRegs&) {
    if (!_desktop_hwnd) {
        auto w = std::make_unique<WinWnd>();
        w->class_name = "#32769";
        w->x = 0; w->y = 0;
        w->w = static_cast<int32_t>(_dd_width);
        w->h = static_cast<int32_t>(_dd_height);
        w->visible = true;
        w->wndproc = _def_wndproc_va;
        HandleObj o;
        o.kind = HandleKind::kWindow;
        o.wnd = std::move(w);
        _desktop_hwnd = alloc_handle(std::move(o));
    }
    return _desktop_hwnd;
}

uint32_t Win::u32_get_top_window(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    if (!hwnd) return _active_hwnd ? _active_hwnd : _main_hwnd;
    HandleObj* h = get_handle(hwnd, HandleKind::kWindow);
    if (!h || !h->wnd || h->wnd->children.empty()) return 0u;
    return h->wnd->children.front();
}

uint32_t Win::u32_get_window(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    const uint32_t cmd = arg(regs, 1);
    HandleObj* h = get_handle(hwnd, HandleKind::kWindow);
    if (!h || !h->wnd) return 0u;
    if (cmd == 4u /* GW_OWNER */) return h->wnd->parent;
    if (cmd == 5u /* GW_CHILD */) return h->wnd->children.empty() ? 0u : h->wnd->children.front();
    if (h->wnd->parent) {
        HandleObj* po = get_handle(h->wnd->parent, HandleKind::kWindow);
        if (po && po->wnd && !po->wnd->children.empty()) {
            const auto& ch = po->wnd->children;
            if (cmd == 0u /* GW_HWNDFIRST */) return ch.front();
            if (cmd == 1u /* GW_HWNDLAST */)  return ch.back();
            for (size_t i = 0; i < ch.size(); ++i) {
                if (ch[i] == hwnd) {
                    if (cmd == 2u /* GW_HWNDNEXT */) return (i + 1u < ch.size()) ? ch[i + 1u] : 0u;
                    if (cmd == 3u /* GW_HWNDPREV */) return (i > 0u) ? ch[i - 1u] : 0u;
                }
            }
        }
    }
    return 0u;
}

uint32_t Win::u32_set_window_pos(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 0), HandleKind::kWindow);
    if (!h || !h->wnd) return 0u;
    const uint32_t flags = arg(regs, 6);
    if (!(flags & 0x0002u /* SWP_NOMOVE */)) {
        h->wnd->x = static_cast<int32_t>(arg(regs, 2));
        h->wnd->y = static_cast<int32_t>(arg(regs, 3));
    }
    if (!(flags & 0x0001u /* SWP_NOSIZE */)) {
        const int32_t cx = static_cast<int32_t>(arg(regs, 4));
        const int32_t cy = static_cast<int32_t>(arg(regs, 5));
        if (cx >= 0 && cx <= 4096) h->wnd->w = cx;
        if (cy >= 0 && cy <= 4096) h->wnd->h = cy;
    }
    if (flags & 0x0040u /* SWP_SHOWWINDOW */) h->wnd->visible = true;
    if (flags & 0x0080u /* SWP_HIDEWINDOW */) h->wnd->visible = false;
    if (!(flags & 1u) && h->wnd->wndproc && h->wnd->wndproc != _def_wndproc_va) {
        const uint32_t lp = (static_cast<uint32_t>(h->wnd->w) & 0xFFFFu) | ((static_cast<uint32_t>(h->wnd->h) & 0xFFFFu) << 16);
        const uint32_t args[] = {arg(regs, 0), 5u, 0u, lp};
        regs.rax = 1;
        invoke_callback(regs, h->wnd->wndproc, args, 4, true);
    }
    return 1u;
}

uint32_t Win::u32_map_window_points(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t points = arg(regs, 2), count = arg(regs, 3);
    if (!points || !count || count > 0xffffffffu / 8u || !gptr(points, count * 8u)) return 0u;
    int32_t fx = 0, fy = 0, tx = 0, ty = 0;
    if (arg(regs, 0)) wnd_screen_origin(arg(regs, 0), fx, fy);
    if (arg(regs, 1)) wnd_screen_origin(arg(regs, 1), tx, ty);
    const uint32_t dx = static_cast<uint32_t>(fx) - tx, dy = static_cast<uint32_t>(fy) - ty;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t p = points + 8u * i;
        wr32(p, rd32(p) + dx);
        wr32(p + 4u, rd32(p + 4u) + dy);
    }
    return (dx & 0xffffu) | (dy << 16);
}

uint32_t Win::u32_client_to_screen(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0), pva = arg(regs, 1);
    if (!pva || !gptr(pva, 8u)) return 0u;
    int32_t ox = 0, oy = 0;
    wnd_screen_origin(hwnd, ox, oy);
    wr32(pva + 0u, static_cast<uint32_t>(static_cast<int32_t>(rd32(pva + 0u)) + ox));
    wr32(pva + 4u, static_cast<uint32_t>(static_cast<int32_t>(rd32(pva + 4u)) + oy));
    return 1u;
}

uint32_t Win::u32_screen_to_client(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0), pva = arg(regs, 1);
    if (!pva || !gptr(pva, 8u)) return 0u;
    int32_t ox = 0, oy = 0;
    wnd_screen_origin(hwnd, ox, oy);
    wr32(pva + 0u, static_cast<uint32_t>(static_cast<int32_t>(rd32(pva + 0u)) - ox));
    wr32(pva + 4u, static_cast<uint32_t>(static_cast<int32_t>(rd32(pva + 4u)) - oy));
    return 1u;
}

uint32_t Win::u32_set_active_window(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t prev = _active_hwnd ? _active_hwnd : _main_hwnd;
    const uint32_t hwnd = arg(regs, 0);
    if (get_handle(hwnd, HandleKind::kWindow)) _active_hwnd = hwnd;
    return prev;
}

uint32_t Win::u32_get_class_info_ex_a(Machine&, abi::x86::VmRegs& regs) {
    const auto name = resolve_class_name(arg(regs, 1), false);
    const uint32_t out = arg(regs, 2);
    auto* dst = out ? gptr(out, 48u) : nullptr;
    if (!dst) return 0;
    auto it = _classes.find(name);
    if (it == _classes.end() && name != "button" && name != "edit" && name != "static" && name != "listbox" &&
        name != "combobox" && name != "scrollbar" && name != "systreeview32" && name != "systabcontrol32" &&
        name != "syslistview32" && name != "msctls_trackbar32" && name != "msctls_progress32" &&
        name != "toolbarwindow32" && name != "tooltips_class32" && name != "msctls_statusbar32") return 0;
    memset(dst, 0, 48u);
    wr32(out, 48u);
    wr32(out + 8, it == _classes.end() ? _def_wndproc_va : it->second.wndproc);
    wr32(out + 40, arg(regs, 1));
    if (it != _classes.end()) {
        wr32(out + 4, it->second.style);
        wr32(out + 20, it->second.hinstance);
        wr32(out + 32, it->second.hbrush);
    }
    return (it != _classes.end() && it->second.atom) ? it->second.atom : 1u;
}

uint32_t Win::u32_get_class_info_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string name = resolve_class_name(arg(regs, 1), false);
    const uint32_t out = arg(regs, 2);
    auto it = _classes.find(name);
    if (it == _classes.end()) return 0u;
    if (out) {
        if (uint8_t* p = gptr(out, 40u)) memset(p, 0, 40u);
        wr32(out + 0u, it->second.style);
        wr32(out + 4u, it->second.wndproc);
        wr32(out + 16u, it->second.hinstance);
        wr32(out + 28u, it->second.hbrush);
    }
    return it->second.atom ? it->second.atom : 1u;
}

uint32_t Win::u32_get_class_name_a(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* h = get_handle(arg(regs, 0), HandleKind::kWindow);
    if (!h || !h->wnd) return 0u;
    return write_cstr(arg(regs, 1), arg(regs, 2), h->wnd->class_name);
}

uint32_t Win::u32_get_window_thread_pid(Machine&, abi::x86::VmRegs& regs) {
    const auto* o = get_handle(arg(regs, 0), HandleKind::kWindow);
    if (!o || !o->wnd) return 0;
    const uint32_t ppid = arg(regs, 1);
    if (ppid) wr32(ppid, 1000u);
    return o->wnd->owner_tid ? o->wnd->owner_tid : 1001u;
}

uint32_t Win::u32_inflate_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t rc = arg(regs, 0), dx = arg(regs, 1), dy = arg(regs, 2);
    if (!rc || !gptr(rc, 16)) return 0;
    wr32(rc, rd32(rc) - dx);
    wr32(rc + 4, rd32(rc + 4) - dy);
    wr32(rc + 8, rd32(rc + 8) + dx);
    wr32(rc + 12, rd32(rc + 12) + dy);
    return 1;
}

uint32_t Win::u32_equal_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t a = arg(regs, 0), b = arg(regs, 1);
    return a && b && gptr(a, 16) && gptr(b, 16) && !memcmp(gptr(a, 16), gptr(b, 16), 16);
}

uint32_t Win::u32_copy_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 0), src = arg(regs, 1);
    if (!dst || !src || !gptr(dst, 16) || !gptr(src, 16)) return 0;
    memmove(gptr(dst, 16), gptr(src, 16), 16);
    return 1;
}

uint32_t Win::u32_set_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t rc = arg(regs, 0);
    if (!rc) return 0u;
    wr32(rc + 0u, arg(regs, 1));
    wr32(rc + 4u, arg(regs, 2));
    wr32(rc + 8u, arg(regs, 3));
    wr32(rc + 12u, arg(regs, 4));
    return 1u;
}

uint32_t Win::u32_offset_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t rc = arg(regs, 0);
    const int32_t dx = static_cast<int32_t>(arg(regs, 1));
    const int32_t dy = static_cast<int32_t>(arg(regs, 2));
    if (!rc) return 0u;
    wr32(rc + 0u, static_cast<uint32_t>(static_cast<int32_t>(rd32(rc + 0u)) + dx));
    wr32(rc + 4u, static_cast<uint32_t>(static_cast<int32_t>(rd32(rc + 4u)) + dy));
    wr32(rc + 8u, static_cast<uint32_t>(static_cast<int32_t>(rd32(rc + 8u)) + dx));
    wr32(rc + 12u, static_cast<uint32_t>(static_cast<int32_t>(rd32(rc + 12u)) + dy));
    return 1u;
}

uint32_t Win::u32_pt_in_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t rc = arg(regs, 0);
    const int32_t x = static_cast<int32_t>(arg(regs, 1));
    const int32_t y = static_cast<int32_t>(arg(regs, 2));
    if (!rc) return 0u;
    const int32_t l = static_cast<int32_t>(rd32(rc + 0u));
    const int32_t t = static_cast<int32_t>(rd32(rc + 4u));
    const int32_t r = static_cast<int32_t>(rd32(rc + 8u));
    const int32_t b = static_cast<int32_t>(rd32(rc + 12u));
    return (x >= l && x < r && y >= t && y < b) ? 1u : 0u;
}

uint32_t Win::u32_intersect_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 0), r1 = arg(regs, 1), r2 = arg(regs, 2);
    if (!dst || !r1 || !r2) return 0u;
    const int32_t l = static_cast<int32_t>(rd32(r1 + 0u)) > static_cast<int32_t>(rd32(r2 + 0u)) ? static_cast<int32_t>(rd32(r1 + 0u)) : static_cast<int32_t>(rd32(r2 + 0u));
    const int32_t t = static_cast<int32_t>(rd32(r1 + 4u)) > static_cast<int32_t>(rd32(r2 + 4u)) ? static_cast<int32_t>(rd32(r1 + 4u)) : static_cast<int32_t>(rd32(r2 + 4u));
    const int32_t r = static_cast<int32_t>(rd32(r1 + 8u)) < static_cast<int32_t>(rd32(r2 + 8u)) ? static_cast<int32_t>(rd32(r1 + 8u)) : static_cast<int32_t>(rd32(r2 + 8u));
    const int32_t b = static_cast<int32_t>(rd32(r1 + 12u)) < static_cast<int32_t>(rd32(r2 + 12u)) ? static_cast<int32_t>(rd32(r1 + 12u)) : static_cast<int32_t>(rd32(r2 + 12u));
    if (l >= r || t >= b) {
        wr32(dst + 0u, 0); wr32(dst + 4u, 0); wr32(dst + 8u, 0); wr32(dst + 12u, 0);
        return 0u;
    }
    wr32(dst + 0u, static_cast<uint32_t>(l)); wr32(dst + 4u, static_cast<uint32_t>(t));
    wr32(dst + 8u, static_cast<uint32_t>(r)); wr32(dst + 12u, static_cast<uint32_t>(b));
    return 1u;
}

uint32_t Win::u32_client_screen(Machine&, abi::x86::VmRegs&) { return 1u; }
uint32_t Win::u32_get_sys_color_brush(Machine& m, abi::x86::VmRegs& r) {
    const uint32_t index = arg(r, 0);
    if (index >= 32) return 0;
    if (!_system_brushes[index]) {
        HandleObj brush;
        brush.kind = HandleKind::kBrush;
        brush.aux0 = u32_get_sys_color(m, r);
        _system_brushes[index] = alloc_handle(std::move(brush));
    }
    return _system_brushes[index];
}

uint32_t Win::u32_get_sys_color(Machine&, abi::x86::VmRegs&) { return 0x00C0C0C0u; }
uint32_t Win::u32_set_timer(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    uint32_t id = arg(regs, 1);
    uint32_t elapse = arg(regs, 2);
    const uint32_t proc = arg(regs, 3);
    if (elapse < 10u) elapse = 10u;
    if (id == 0) id = _next_timer_id++;
    const uint32_t now = tick_ms();
    for (WinTimer& t : _timers) {
        if (t.hwnd == hwnd && t.id == id) {
            t.interval_ms = elapse;
            t.next_fire_ms = now + elapse;
            t.timer_proc = proc;
            return id;
        }
    }
    if (_timers.size() >= 256u) return 0u;
    _timers.push_back({hwnd, id, elapse, now + elapse, proc});
    return id;
}
uint32_t Win::u32_kill_timer(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0), id = arg(regs, 1);
    for (size_t i = 0; i < _timers.size(); ++i) {
        if (_timers[i].hwnd == hwnd && _timers[i].id == id) {
            _timers.erase(_timers.begin() + static_cast<ptrdiff_t>(i));
            return 1u;
        }
    }
    return 0u;
}
uint32_t Win::u32_get_focus(Machine&, abi::x86::VmRegs&) {
    if (_focus_hwnd && get_handle(_focus_hwnd, HandleKind::kWindow)) return _focus_hwnd;
    return _active_hwnd ? _active_hwnd : _main_hwnd;
}

uint32_t Win::gdi_create_palette(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t lp = arg(regs, 0);
    HandleObj obj;
    obj.kind = HandleKind::kPalette;
    obj.ddp = std::make_unique<DDrawPalette>();
    uint32_t n = 0u;
    if (lp && gptr(lp, 4u)) {
        const uint16_t count = rd16(lp + 2u);
        n = count > 256u ? 256u : count;
        if (n && !gptr(lp + 4u, n * 4u)) n = 0u;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t r = rd8(lp + 4u + i * 4u + 0u);
            const uint32_t g = rd8(lp + 4u + i * 4u + 1u);
            const uint32_t b = rd8(lp + 4u + i * 4u + 2u);
            const uint32_t rgb = (r << 16) | (g << 8) | b;
            obj.ddp->entries[i] = rgb;
            if (!_gdi_palette_realized) _gdi_palette[i] = rgb;
        }
    }
    obj.aux2 = n;
    return alloc_handle(std::move(obj));
}

uint32_t Win::gdi_select_palette(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0), hpal = arg(regs, 1);
    if (HandleObj* dc = get_handle(hdc, HandleKind::kDc)) {
        const uint32_t prev = dc->aux2;
        dc->aux2 = hpal;
        return prev ? prev : 1u;
    }
    return 0u;
}

uint32_t Win::gdi_realize_palette(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* dc = get_handle(arg(regs, 0), HandleKind::kDc);
    HandleObj* pal = (dc && dc->aux2) ? get_handle(dc->aux2, HandleKind::kPalette) : nullptr;
    if (!pal || !pal->ddp) return 0u;
    memcpy(_gdi_palette, pal->ddp->entries, sizeof(_gdi_palette));
    _gdi_palette_realized = true;
    return pal->aux2 ? pal->aux2 : 256u;
}

uint32_t Win::gdi_create_rect_rgn(Machine&, abi::x86::VmRegs& regs) {
    HandleObj obj;
    obj.kind = HandleKind::kRegion;
    obj.rgn_l = static_cast<int32_t>(arg(regs, 0));
    obj.rgn_t = static_cast<int32_t>(arg(regs, 1));
    obj.rgn_r = static_cast<int32_t>(arg(regs, 2));
    obj.rgn_b = static_cast<int32_t>(arg(regs, 3));
    return alloc_handle(std::move(obj));
}

uint32_t Win::gdi_create_rect_rgn_indirect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t rva = arg(regs, 0);
    if (!rva || !gptr(rva, 16u)) return 0u;
    HandleObj obj;
    obj.kind = HandleKind::kRegion;
    obj.rgn_l = static_cast<int32_t>(rd32(rva + 0u));
    obj.rgn_t = static_cast<int32_t>(rd32(rva + 4u));
    obj.rgn_r = static_cast<int32_t>(rd32(rva + 8u));
    obj.rgn_b = static_cast<int32_t>(rd32(rva + 12u));
    return alloc_handle(std::move(obj));
}

uint32_t Win::u32_fill_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const uint32_t rva = arg(regs, 1);
    const uint32_t hbr = arg(regs, 2);
    if (!rva || !gptr(rva, 16u)) return 1u;
    const int32_t l = static_cast<int32_t>(rd32(rva + 0u));
    const int32_t t = static_cast<int32_t>(rd32(rva + 4u));
    const int32_t r = static_cast<int32_t>(rd32(rva + 8u));
    const int32_t b = static_cast<int32_t>(rd32(rva + 12u));
    if (l >= r || t >= b) return 1u;

    uint32_t cr = 0x00000000u; // COLORREF (0x00BBGGRR)
    if ((hbr & 0xFFFFFF00u) == 0x80000000u) {
        switch (hbr & 0xFFu) {
        case 0u: cr = 0x00FFFFFFu; break; // WHITE_BRUSH
        case 1u: cr = 0x00C0C0C0u; break; // LTGRAY_BRUSH
        case 2u: cr = 0x00808080u; break; // GRAY_BRUSH
        case 3u: cr = 0x00404040u; break; // DKGRAY_BRUSH
        case 4u: cr = 0x00000000u; break; // BLACK_BRUSH
        case 5u: return 1u;               // NULL_BRUSH / HOLLOW_BRUSH
        default: cr = 0x00000000u; break;
        }
    } else if (HandleObj* bo = get_handle(hbr, HandleKind::kBrush)) {
        cr = bo->aux0;
    } else if (hbr >= 1u && hbr <= 30u) {
        cr = (hbr == 6u) ? 0x00FFFFFFu : (hbr == 7u ? 0x00000000u : 0x00C0C0C0u);
    }
    const uint32_t argb = gdi_colorref_to_argb(cr);

    HandleObj* ddc = get_handle(hdc, HandleKind::kDc);
    HandleObj* dbmp = (ddc && ddc->aux1) ? get_handle(ddc->aux1, HandleKind::kBitmap) : nullptr;
    if (dbmp && dbmp->dib && dbmp->dib->bits_va) {
        GdiBitmap& d = *dbmp->dib;
        const uint64_t dsz = static_cast<uint64_t>(d.pitch) * d.height;
        uint8_t* dp = (dsz <= _arena_size && dsz <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(dsz)) : nullptr;
        if (!dp) return 1u;
        const int64_t x0 = l < 0 ? 0 : l;
        const int64_t y0 = t < 0 ? 0 : t;
        const int64_t x1 = r > static_cast<int32_t>(d.width) ? static_cast<int64_t>(d.width) : r;
        const int64_t y1 = b > static_cast<int32_t>(d.height) ? static_cast<int64_t>(d.height) : b;
        if (x0 >= x1 || y0 >= y1) return 1u;
        const uint8_t cr_r = static_cast<uint8_t>(cr & 0xFFu);
        const uint8_t cr_g = static_cast<uint8_t>((cr >> 8) & 0xFFu);
        const uint8_t cr_b = static_cast<uint8_t>((cr >> 16) & 0xFFu);
        const uint16_t c16 = static_cast<uint16_t>(((cr_r >> 3) << 10) | ((cr_g >> 3) << 5) | (cr_b >> 3));
        uint8_t c8 = 0;
        if (d.bpp == 8u) {
            int32_t best_d = 0x7FFFFFFF;
            for (uint32_t i = 0; i < 256u; ++i) {
                const int32_t pr = static_cast<int32_t>((d.palette[i] >> 16) & 0xFFu);
                const int32_t pg = static_cast<int32_t>((d.palette[i] >> 8) & 0xFFu);
                const int32_t pb = static_cast<int32_t>(d.palette[i] & 0xFFu);
                const int32_t dist = (pr - cr_r) * (pr - cr_r) + (pg - cr_g) * (pg - cr_g) + (pb - cr_b) * (pb - cr_b);
                if (dist < best_d) { best_d = dist; c8 = static_cast<uint8_t>(i); if (dist == 0) break; }
            }
        }
        const uint64_t argb64 = static_cast<uint64_t>(argb) | (static_cast<uint64_t>(argb) << 32);
        for (int64_t y = y0; y < y1; ++y) {
            const uint32_t dr = d.top_down ? static_cast<uint32_t>(y) : (d.height - 1u - static_cast<uint32_t>(y));
            uint8_t* row = dp + static_cast<size_t>(dr) * d.pitch;
            if (d.bpp == 32u) {
                int64_t x = x0;
                for (; x + 2 <= x1; x += 2) memcpy(row + static_cast<size_t>(x) * 4u, &argb64, 8u);
                if (x < x1) memcpy(row + static_cast<size_t>(x) * 4u, &argb, 4u);
            } else if (d.bpp == 24u) {
                for (int64_t x = x0; x < x1; ++x) {
                    row[static_cast<size_t>(x) * 3u + 0u] = cr_b;
                    row[static_cast<size_t>(x) * 3u + 1u] = cr_g;
                    row[static_cast<size_t>(x) * 3u + 2u] = cr_r;
                }
            } else if (d.bpp == 16u) {
                for (int64_t x = x0; x < x1; ++x) memcpy(row + static_cast<size_t>(x) * 2u, &c16, 2u);
            } else if (d.bpp == 8u) {
                memset(row + static_cast<size_t>(x0), c8, static_cast<size_t>(x1 - x0));
            }
        }
        return 1u;
    }

    int32_t ox = 0, oy = 0;
    if (ddc && ddc->aux0) {
        if (HandleObj* wo = get_handle(ddc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) {
            wnd_screen_origin(ddc->aux0, ox, oy);
        }
    }
    if (_pic.width && _pic.height && _pic.pixels.size() == size_t{_pic.width} * _pic.height) {
        const int64_t x0 = (static_cast<int64_t>(l) + ox) < 0 ? 0 : (static_cast<int64_t>(l) + ox);
        const int64_t y0 = (static_cast<int64_t>(t) + oy) < 0 ? 0 : (static_cast<int64_t>(t) + oy);
        const int64_t x1 = (static_cast<int64_t>(r) + ox) > static_cast<int64_t>(_pic.width) ? static_cast<int64_t>(_pic.width) : (static_cast<int64_t>(r) + ox);
        const int64_t y1 = (static_cast<int64_t>(b) + oy) > static_cast<int64_t>(_pic.height) ? static_cast<int64_t>(_pic.height) : (static_cast<int64_t>(b) + oy);
        if (x0 < x1 && y0 < y1) {
            const uint64_t argb64 = static_cast<uint64_t>(argb) | (static_cast<uint64_t>(argb) << 32);
            for (int64_t y = y0; y < y1; ++y) {
                uint32_t* row = _pic.pixels.data() + static_cast<size_t>(y) * _pic.width;
                int64_t x = x0;
                for (; x + 2 <= x1; x += 2) memcpy(row + static_cast<size_t>(x), &argb64, 8u);
                if (x < x1) row[static_cast<size_t>(x)] = argb;
            }
            present_pic_band(static_cast<uint32_t>(y0), static_cast<uint32_t>(y1), false);
        }
    }
    return 1u;
}

uint32_t Win::u32_set_windows_hook_ex_a(Machine&, abi::x86::VmRegs& regs) {
    const int32_t id_hook = static_cast<int32_t>(arg(regs, 0));
    const uint32_t lpfn = arg(regs, 1);
    if (id_hook == 2 /* WH_KEYBOARD */ && lpfn) {
        _kbd_hook_va = lpfn;
        return 0x4002u;
    }
    return 0x4001u;
}
uint32_t Win::u32_unhook_windows_hook_ex(Machine&, abi::x86::VmRegs& regs) {
    if (arg(regs, 0) == 0x4002u) _kbd_hook_va = 0u;
    return 1u;
}
uint32_t Win::u32_create_menu(Machine&, abi::x86::VmRegs&) { return 0x5001u; }

uint32_t Win::u32_redraw_window(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    if (hwnd) queue_paint_tree(hwnd);
    return 1u;
}

uint32_t Win::u32_move_window(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    HandleObj* h = get_handle(hwnd, HandleKind::kWindow);
    if (!h || !h->wnd) return 0u;
    h->wnd->x = static_cast<int32_t>(arg(regs, 1));
    h->wnd->y = static_cast<int32_t>(arg(regs, 2));
    const int32_t nw = static_cast<int32_t>(arg(regs, 3));
    const int32_t nh = static_cast<int32_t>(arg(regs, 4));
    if (nw >= 0 && nw <= 4096) h->wnd->w = nw;
    if (nh >= 0 && nh <= 4096) h->wnd->h = nh;
    if (arg(regs, 5) != 0u) queue_paint_tree(hwnd);
    return 1u;
}

uint32_t Win::u32_get_update_rgn(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0), hrgn = arg(regs, 1);
    HandleObj* r = get_handle(hrgn, HandleKind::kRegion);
    if (!r) return 0u;
    int32_t w = static_cast<int32_t>(_dd_width), h = static_cast<int32_t>(_dd_height);
    if (HandleObj* o = get_handle(hwnd, HandleKind::kWindow); o && o->wnd) { w = o->wnd->w; h = o->wnd->h; }
    r->rgn_l = 0; r->rgn_t = 0; r->rgn_r = w; r->rgn_b = h;
    return (w > 0 && h > 0) ? 2u /* SIMPLEREGION */ : 1u /* NULLREGION */;
}

uint32_t Win::gdi_combine_rgn(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* dst = get_handle(arg(regs, 0), HandleKind::kRegion);
    HandleObj* s1  = get_handle(arg(regs, 1), HandleKind::kRegion);
    HandleObj* s2  = get_handle(arg(regs, 2), HandleKind::kRegion);
    const uint32_t mode = arg(regs, 3);
    if (!dst || !s1) return 0u;
    int32_t l = s1->rgn_l, t = s1->rgn_t, r = s1->rgn_r, b = s1->rgn_b;
    const bool e1 = (l >= r || t >= b);
    if (mode == 5u /* RGN_COPY */) {
        // already s1
    } else if (s2) {
        const bool e2 = (s2->rgn_l >= s2->rgn_r || s2->rgn_t >= s2->rgn_b);
        if (mode == 1u /* RGN_AND */) {
            if (e1 || e2) { l = t = r = b = 0; }
            else {
                if (s2->rgn_l > l) l = s2->rgn_l;
                if (s2->rgn_t > t) t = s2->rgn_t;
                if (s2->rgn_r < r) r = s2->rgn_r;
                if (s2->rgn_b < b) b = s2->rgn_b;
                if (l >= r || t >= b) l = t = r = b = 0;
            }
        } else if (mode == 2u /* RGN_OR */) {
            if (e1) { l = s2->rgn_l; t = s2->rgn_t; r = s2->rgn_r; b = s2->rgn_b; }
            else if (!e2) {
                if (s2->rgn_l < l) l = s2->rgn_l;
                if (s2->rgn_t < t) t = s2->rgn_t;
                if (s2->rgn_r > r) r = s2->rgn_r;
                if (s2->rgn_b > b) b = s2->rgn_b;
            }
        } else if (mode == 4u /* RGN_DIFF */) {
            if (!e1 && !e2 && s2->rgn_l <= l && s2->rgn_t <= t && s2->rgn_r >= r && s2->rgn_b >= b) {
                l = t = r = b = 0;
            }
        }
    }
    dst->rgn_l = l; dst->rgn_t = t; dst->rgn_r = r; dst->rgn_b = b;
    return (l < r && t < b) ? 2u /* SIMPLEREGION */ : 1u /* NULLREGION */;
}

uint32_t Win::gdi_rect_in_region(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* r = get_handle(arg(regs, 0), HandleKind::kRegion);
    const uint32_t rva = arg(regs, 1);
    if (!r || !rva || !gptr(rva, 16u) || r->rgn_l >= r->rgn_r || r->rgn_t >= r->rgn_b) return 0u;
    const int32_t l = static_cast<int32_t>(rd32(rva + 0u));
    const int32_t t = static_cast<int32_t>(rd32(rva + 4u));
    const int32_t rr = static_cast<int32_t>(rd32(rva + 8u));
    const int32_t b = static_cast<int32_t>(rd32(rva + 12u));
    return (l < r->rgn_r && rr > r->rgn_l && t < r->rgn_b && b > r->rgn_t) ? 1u : 0u;
}

uint32_t Win::gdi_get_region_data(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* r = get_handle(arg(regs, 0), HandleKind::kRegion);
    const uint32_t cap = arg(regs, 1);
    const uint32_t out = arg(regs, 2);
    if (!r) return 0u;
    const bool has_rect = (r->rgn_l < r->rgn_r && r->rgn_t < r->rgn_b);
    const uint32_t need = has_rect ? 48u : 32u;
    if (!out || cap == 0u) return need;
    if (cap < need || !gptr(out, need)) return 0u;
    wr32(out +  0u, 32u); // dwSize
    wr32(out +  4u, 1u);  // RDH_RECTANGLES
    wr32(out +  8u, has_rect ? 1u : 0u);
    wr32(out + 12u, has_rect ? 16u : 0u);
    wr32(out + 16u, static_cast<uint32_t>(has_rect ? r->rgn_l : 0));
    wr32(out + 20u, static_cast<uint32_t>(has_rect ? r->rgn_t : 0));
    wr32(out + 24u, static_cast<uint32_t>(has_rect ? r->rgn_r : 0));
    wr32(out + 28u, static_cast<uint32_t>(has_rect ? r->rgn_b : 0));
    if (has_rect) {
        wr32(out + 32u, static_cast<uint32_t>(r->rgn_l));
        wr32(out + 36u, static_cast<uint32_t>(r->rgn_t));
        wr32(out + 40u, static_cast<uint32_t>(r->rgn_r));
        wr32(out + 44u, static_cast<uint32_t>(r->rgn_b));
    }
    return need;
}

uint32_t Win::gdi_get_text_extent_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const uint32_t len = arg(regs, 2);
    const uint32_t out = arg(regs, 3);
    uint32_t th = 16u, aw = 8u;
    if (HandleObj* dc = get_handle(hdc, HandleKind::kDc); dc && dc->font_h) {
        if (HandleObj* fo = get_handle(dc->font_h, HandleKind::kFont)) {
            if (fo->aux0) th = fo->aux0;
            if (fo->aux1) aw = fo->aux1;
        }
    }
    if (out) { wr32(out + 0u, len * aw); wr32(out + 4u, th); }
    return 1u;
}

uint32_t Win::gdi_get_text_metrics_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const uint32_t out = arg(regs, 1);
    uint32_t th = 16u, aw = 8u;
    if (HandleObj* dc = get_handle(hdc, HandleKind::kDc); dc && dc->font_h) {
        if (HandleObj* fo = get_handle(dc->font_h, HandleKind::kFont)) {
            if (fo->aux0) th = fo->aux0;
            if (fo->aux1) aw = fo->aux1;
        }
    }
    if (uint8_t* p = gptr(out, 56u)) memset(p, 0, 56u);
    if (out) {
        const uint32_t desc = th / 5u;
        wr32(out + 0u, th);          // tmHeight
        wr32(out + 4u, th - desc);   // tmAscent
        wr32(out + 8u, desc);        // tmDescent
        wr32(out + 12u, 2u);         // tmInternalLeading
        wr32(out + 20u, aw);         // tmAveCharWidth
        wr32(out + 24u, aw + aw / 2u); // tmMaxCharWidth
    }
    return 1u;
}

uint32_t Win::gdi_get_text_metrics_w(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const uint32_t out = arg(regs, 1);
    uint32_t th = 16u, aw = 8u;
    if (HandleObj* dc = get_handle(hdc, HandleKind::kDc); dc && dc->font_h) {
        if (HandleObj* fo = get_handle(dc->font_h, HandleKind::kFont)) {
            if (fo->aux0) th = fo->aux0;
            if (fo->aux1) aw = fo->aux1;
        }
    }
    if (uint8_t* p = gptr(out, 60u)) memset(p, 0, 60u);
    if (out) {
        const uint32_t desc = th / 5u;
        wr32(out + 0u, th);
        wr32(out + 4u, th - desc);
        wr32(out + 8u, desc);
        wr32(out + 12u, 2u);
        wr32(out + 20u, aw);
        wr32(out + 24u, aw + aw / 2u);
    }
    return 1u;
}

uint32_t Win::gdi_set_rop2(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* dc = get_handle(arg(regs, 0), HandleKind::kDc);
    if (!dc) return 13u;
    const uint32_t prev = dc->rop2;
    dc->rop2 = arg(regs, 1);
    return prev;
}

uint32_t Win::gdi_set_brush_org_ex(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* dc = get_handle(arg(regs, 0), HandleKind::kDc);
    const int32_t x = static_cast<int32_t>(arg(regs, 1));
    const int32_t y = static_cast<int32_t>(arg(regs, 2));
    const uint32_t prev = arg(regs, 3);
    if (prev && gptr(prev, 8u)) {
        wr32(prev + 0u, static_cast<uint32_t>(dc ? dc->brush_org_x : 0));
        wr32(prev + 4u, static_cast<uint32_t>(dc ? dc->brush_org_y : 0));
    }
    if (dc) { dc->brush_org_x = x; dc->brush_org_y = y; }
    return 1u;
}

uint32_t Win::gdi_get_dc_org_ex(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t out = arg(regs, 1);
    if (out && gptr(out, 8u)) { wr32(out + 0u, 0u); wr32(out + 4u, 0u); }
    return 1u;
}

uint32_t Win::gdi_line_dda(Machine&, abi::x86::VmRegs&) { return 1u; }

uint32_t Win::gdi_get_pixel(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const int32_t x = static_cast<int32_t>(arg(regs, 1));
    const int32_t y = static_cast<int32_t>(arg(regs, 2));
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    HandleObj* bmp = (dc && dc->aux1) ? get_handle(dc->aux1, HandleKind::kBitmap) : nullptr;
    if (bmp && bmp->dib && bmp->dib->bits_va) {
        const GdiBitmap& d = *bmp->dib;
        if (x < 0 || y < 0 || x >= static_cast<int32_t>(d.width) || y >= static_cast<int32_t>(d.height)) return 0xFFFFFFFFu;
        const uint64_t dsz = static_cast<uint64_t>(d.pitch) * d.height;
        const uint8_t* dp = (dsz <= _arena_size && dsz <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(dsz)) : nullptr;
        if (!dp) return 0u;
        const uint32_t dr = d.top_down ? static_cast<uint32_t>(y) : (d.height - 1u - static_cast<uint32_t>(y));
        const uint8_t* row = dp + static_cast<size_t>(dr) * d.pitch;
        uint32_t rgb = 0;
        if (d.bpp == 32u) { uint32_t p = 0; memcpy(&p, row + static_cast<size_t>(x) * 4u, 4u); rgb = p & 0x00FFFFFFu; }
        else if (d.bpp == 24u) rgb = (uint32_t{row[x * 3 + 2]} << 16) | (uint32_t{row[x * 3 + 1]} << 8) | row[x * 3 + 0];
        else if (d.bpp == 8u) rgb = d.palette[row[x]];
        return ((rgb & 0xFFu) << 16) | (rgb & 0xFF00u) | ((rgb >> 16) & 0xFFu); // COLORREF 0x00BBGGRR
    }
    int32_t ox = 0, oy = 0;
    if (dc && dc->aux0) {
        if (HandleObj* wo = get_handle(dc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) wnd_screen_origin(dc->aux0, ox, oy);
    }
    const int32_t sx = x + ox, sy = y + oy;
    if (_pic.width && _pic.height && sx >= 0 && sy >= 0 && sx < static_cast<int32_t>(_pic.width) && sy < static_cast<int32_t>(_pic.height)) {
        const uint32_t px = _pic.pixels[static_cast<size_t>(sy) * _pic.width + static_cast<size_t>(sx)];
        return ((px & 0xFFu) << 16) | (px & 0xFF00u) | ((px >> 16) & 0xFFu);
    }
    return 0u;
}

uint32_t Win::gdi_set_pixel(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const int32_t x = static_cast<int32_t>(arg(regs, 1));
    const int32_t y = static_cast<int32_t>(arg(regs, 2));
    const uint32_t cr = arg(regs, 3);
    const uint32_t argb = gdi_colorref_to_argb(cr);
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    HandleObj* bmp = (dc && dc->aux1) ? get_handle(dc->aux1, HandleKind::kBitmap) : nullptr;
    if (bmp && bmp->dib && bmp->dib->bits_va) {
        GdiBitmap& d = *bmp->dib;
        if (x < 0 || y < 0 || x >= static_cast<int32_t>(d.width) || y >= static_cast<int32_t>(d.height)) return 0xFFFFFFFFu;
        const uint64_t dsz = static_cast<uint64_t>(d.pitch) * d.height;
        uint8_t* dp = (dsz <= _arena_size && dsz <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(dsz)) : nullptr;
        if (!dp) return cr;
        const uint32_t dr = d.top_down ? static_cast<uint32_t>(y) : (d.height - 1u - static_cast<uint32_t>(y));
        uint8_t* row = dp + static_cast<size_t>(dr) * d.pitch;
        if (d.bpp == 32u) memcpy(row + static_cast<size_t>(x) * 4u, &argb, 4u);
        else if (d.bpp == 24u) { row[x * 3 + 0] = static_cast<uint8_t>((cr >> 16) & 0xFFu); row[x * 3 + 1] = static_cast<uint8_t>((cr >> 8) & 0xFFu); row[x * 3 + 2] = static_cast<uint8_t>(cr & 0xFFu); }
        else if (d.bpp == 8u) row[x] = palette_index(d.palette, cr);
        return cr;
    }
    int32_t ox = 0, oy = 0;
    if (dc && dc->aux0) {
        if (HandleObj* wo = get_handle(dc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) wnd_screen_origin(dc->aux0, ox, oy);
    }
    const int32_t sx = x + ox, sy = y + oy;
    if (_pic.width && _pic.height && sx >= 0 && sy >= 0 && sx < static_cast<int32_t>(_pic.width) && sy < static_cast<int32_t>(_pic.height)) {
        _pic.pixels[static_cast<size_t>(sy) * _pic.width + static_cast<size_t>(sx)] = argb;
    }
    return cr;
}

uint32_t Win::u32_invert_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0), rva = arg(regs, 1);
    if (!rva || !gptr(rva, 16u)) return 0u;
    const int32_t l = static_cast<int32_t>(rd32(rva + 0u));
    const int32_t t = static_cast<int32_t>(rd32(rva + 4u));
    const int32_t r = static_cast<int32_t>(rd32(rva + 8u));
    const int32_t b = static_cast<int32_t>(rd32(rva + 12u));
    if (l >= r || t >= b) return 1u;
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    HandleObj* bmp = (dc && dc->aux1) ? get_handle(dc->aux1, HandleKind::kBitmap) : nullptr;
    if (bmp && bmp->dib && bmp->dib->bpp == 32u) {
        GdiBitmap& d = *bmp->dib;
        const uint64_t dsz = static_cast<uint64_t>(d.pitch) * d.height;
        uint8_t* dp = (dsz <= _arena_size && dsz <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(dsz)) : nullptr;
        if (!dp) return 1u;
        const int64_t x0 = l < 0 ? 0 : l, y0 = t < 0 ? 0 : t;
        const int64_t x1 = r > static_cast<int32_t>(d.width) ? d.width : r;
        const int64_t y1 = b > static_cast<int32_t>(d.height) ? d.height : b;
        for (int64_t y = y0; y < y1; ++y) {
            const uint32_t dr = d.top_down ? static_cast<uint32_t>(y) : (d.height - 1u - static_cast<uint32_t>(y));
            uint8_t* row = dp + static_cast<size_t>(dr) * d.pitch;
            for (int64_t x = x0; x < x1; ++x) {
                uint32_t px = 0; memcpy(&px, row + static_cast<size_t>(x) * 4u, 4u);
                px = 0xFF000000u | (~px & 0x00FFFFFFu);
                memcpy(row + static_cast<size_t>(x) * 4u, &px, 4u);
            }
        }
        return 1u;
    }
    int32_t ox = 0, oy = 0;
    if (dc && dc->aux0) {
        if (HandleObj* wo = get_handle(dc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) wnd_screen_origin(dc->aux0, ox, oy);
    }
    if (_pic.width && _pic.height) {
        const int64_t x0 = (static_cast<int64_t>(l) + ox) < 0 ? 0 : (static_cast<int64_t>(l) + ox);
        const int64_t y0 = (static_cast<int64_t>(t) + oy) < 0 ? 0 : (static_cast<int64_t>(t) + oy);
        const int64_t x1 = (static_cast<int64_t>(r) + ox) > static_cast<int64_t>(_pic.width) ? static_cast<int64_t>(_pic.width) : (static_cast<int64_t>(r) + ox);
        const int64_t y1 = (static_cast<int64_t>(b) + oy) > static_cast<int64_t>(_pic.height) ? static_cast<int64_t>(_pic.height) : (static_cast<int64_t>(b) + oy);
        for (int64_t y = y0; y < y1; ++y) {
            uint32_t* row = _pic.pixels.data() + static_cast<size_t>(y) * _pic.width;
            for (int64_t x = x0; x < x1; ++x) row[x] = 0xFF000000u | (~row[x] & 0x00FFFFFFu);
        }
        if (_allow_window && _window && x0 < x1 && y0 < y1) _window->show(_pic, false, static_cast<uint32_t>(y0), static_cast<uint32_t>(y1));
    }
    return 1u;
}

uint32_t Win::u32_frame_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0), rva = arg(regs, 1), hbr = arg(regs, 2);
    if (!rva || !gptr(rva, 16u)) return 0u;
    const int32_t l = static_cast<int32_t>(rd32(rva + 0u));
    const int32_t t = static_cast<int32_t>(rd32(rva + 4u));
    const int32_t r = static_cast<int32_t>(rd32(rva + 8u));
    const int32_t b = static_cast<int32_t>(rd32(rva + 12u));
    if (l >= r || t >= b) return 1u;
    bool is_null = false;
    const uint32_t argb = gdi_colorref_to_argb(resolve_brush_colorref(hbr, is_null));
    if (is_null) return 1u;
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    int32_t ox = 0, oy = 0;
    if (dc && dc->aux0) {
        if (HandleObj* wo = get_handle(dc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) wnd_screen_origin(dc->aux0, ox, oy);
    }
    auto plot = [&](int32_t px, int32_t py) {
        const int32_t sx = px + ox, sy = py + oy;
        if (_pic.width && _pic.height && sx >= 0 && sy >= 0 && sx < static_cast<int32_t>(_pic.width) && sy < static_cast<int32_t>(_pic.height))
            _pic.pixels[static_cast<size_t>(sy) * _pic.width + static_cast<size_t>(sx)] = argb;
    };
    if (_pic.width && _pic.height) {
        const int32_t pw = static_cast<int32_t>(_pic.width), ph = static_cast<int32_t>(_pic.height);
        const int64_t x0 = std::max<int64_t>(l, -static_cast<int64_t>(ox));
        const int64_t x1 = std::min<int64_t>(r, static_cast<int64_t>(pw) - ox);
        const int64_t y0 = std::max<int64_t>(t, -static_cast<int64_t>(oy));
        const int64_t y1 = std::min<int64_t>(b, static_cast<int64_t>(ph) - oy);
        for (int64_t x = x0; x < x1; ++x) { plot(static_cast<int32_t>(x), t); plot(static_cast<int32_t>(x), b - 1); }
        for (int64_t y = y0; y < y1; ++y) { plot(l, static_cast<int32_t>(y)); plot(r - 1, static_cast<int32_t>(y)); }
        if (_allow_window && _window) _window->show(_pic, false, 0u, ~0u);
    }
    return 1u;
}

uint32_t Win::gdi_get_object_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = arg(regs, 0);
    const uint32_t n = arg(regs, 1);
    const uint32_t buf = arg(regs, 2);
    if (HandleObj* o = get_handle(h, HandleKind::kBitmap); o && o->dib) {
        if (!buf || !n) return 24u;
        const GdiBitmap& b = *o->dib;
        const uint32_t to_clear = n < 84u ? n : 84u;
        if (uint8_t* p = gptr(buf, to_clear)) memset(p, 0, to_clear);
        if (n >= 24u && gptr(buf, 24u)) {
            wr32(buf + 0u, 0u);
            wr32(buf + 4u, b.width);
            wr32(buf + 8u, b.height);
            wr32(buf + 12u, b.pitch);
            wr16(buf + 16u, 1u);
            wr16(buf + 18u, static_cast<uint16_t>(b.bpp));
            wr32(buf + 20u, b.bits_va);
        }
        if (n >= 84u && gptr(buf, 84u)) {
            wr32(buf + 24u + 0u, 40u);
            wr32(buf + 24u + 4u, b.width);
            wr32(buf + 24u + 8u, b.top_down ? static_cast<uint32_t>(-static_cast<int32_t>(b.height)) : b.height);
            wr16(buf + 24u + 12u, 1u);
            wr16(buf + 24u + 14u, static_cast<uint16_t>(b.bpp));
            wr32(buf + 24u + 20u, b.pitch * b.height);
        }
        return n >= 84u ? 84u : (n >= 24u ? 24u : n);
    }
    if (buf && n) if (uint8_t* p = gptr(buf, n)) memset(p, 0, n);
    return n;
}

uint32_t Win::gdi_create_font(Machine&, abi::x86::VmRegs& regs) {
    uint32_t raw = arg(regs, 0);
    // CreateFontIndirectA passes a guest pointer to LOGFONTA (lfHeight at +0, lfWeight at +16),
    // whereas CreateFontA passes cHeight as arg 0 and cWeight as arg 4.
    int32_t raw_h = 0;
    int32_t weight = 400;
    if (raw >= 0x10000u && gptr(raw, 20u)) {
        raw_h = static_cast<int32_t>(rd32(raw + 0u));
        weight = static_cast<int32_t>(rd32(raw + 16u));
    } else {
        raw_h = static_cast<int32_t>(raw);
        weight = static_cast<int32_t>(arg(regs, 4));
    }
    const bool neg = raw_h < 0;
    int32_t h = neg ? -raw_h : raw_h;
    if (h == 0 || h > 256) h = 14;
    const uint32_t tm_h = static_cast<uint32_t>(neg ? (h + (h >= 12 ? 2 : 1)) : h);
    const uint32_t pct = (weight >= 600) ? 58u : 50u;
    uint32_t ave_w = (static_cast<uint32_t>(h) * pct + 50u) / 100u;
    if (ave_w < 5u) ave_w = 5u;
    HandleObj obj;
    obj.kind = HandleKind::kFont;
    obj.aux0 = tm_h;
    obj.aux1 = ave_w;
    return alloc_handle(std::move(obj));
}

uint32_t Win::gdi_create_bitmap(Machine&, abi::x86::VmRegs& r) {
    const uint32_t w = arg(r, 0), h = arg(r, 1), src = arg(r, 4);
    if (!w || !h || w > 4096 || h > 4096 || arg(r, 2) != 1 || arg(r, 3) != 1) return 0;
    const uint32_t stride = ((w + 15) / 16) * 2;
    if (src && !gptr(src, stride*h)) return 0;
    const uint32_t bits = vm_alloc(0, w*h);
    if (!bits) return 0;
    HandleObj obj;
    obj.kind = HandleKind::kBitmap;
    obj.aux0 = bits; obj.aux1 = w; obj.aux2 = h;
    obj.dib = std::make_unique<GdiBitmap>();
    auto& b = *obj.dib;
    b.width = b.pitch = w; b.height = h; b.bits_va = bits;
    b.top_down = b.mono = true;
    b.palette[1] = 0xffffff;
    for (uint32_t y = 0; src && y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            wr8(bits+y*w+x, (rd8(src+y*stride+x/8) >> (7-x%8)) & 1);
    const auto handle = alloc_handle(std::move(obj));
    if (!handle) vm_free(bits);
    return handle;
}

uint32_t Win::gdi_pattern_brush(Machine&, abi::x86::VmRegs& r) {
    auto* src = get_handle(arg(r, 0), HandleKind::kBitmap);
    if (!src || !src->dib || !src->dib->mono) return 0;
    const auto& b = *src->dib;
    if (!b.bits_va || !b.width || !b.height) return 0;
    HandleObj obj;
    obj.kind = HandleKind::kBrush;
    // Approximate monochrome stipple density on solid-color drawing paths.
    uint64_t sum = 0;
    for (uint32_t y = 0; y < b.height; ++y) {
        for (uint32_t x = 0; x < b.width; ++x) {
            sum += rd8(b.bits_va + y * b.pitch + x) != 0;
        }
    }
    const uint32_t gray = static_cast<uint32_t>((sum * 255ull) / (static_cast<uint64_t>(b.width) * b.height));
    obj.aux0 = gray * 0x010101u;
    return alloc_handle(std::move(obj));
}

uint32_t Win::gdi_create_compat_bitmap(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const int32_t w = static_cast<int32_t>(arg(regs, 1));
    const int32_t h = static_cast<int32_t>(arg(regs, 2));
    if (w <= 0 || w > 4096 || h <= 0 || h > 4096) return 0u;

    uint32_t bpp = 32u; // Screen DC is 32bpp xRGB8888; memory DCs inherit their selected bitmap's bpp.
    const uint32_t* pal_src = _gdi_palette;
    if (HandleObj* dc = get_handle(hdc, HandleKind::kDc); dc && dc->aux1) {
        if (HandleObj* bh = get_handle(dc->aux1, HandleKind::kBitmap); bh && bh->dib) {
            bpp = bh->dib->bpp;
            pal_src = bh->dib->palette;
        }
    }
    if (bpp != 8u && bpp != 16u && bpp != 24u && bpp != 32u) bpp = 32u;
    const uint32_t pitch = ((static_cast<uint32_t>(w) * bpp + 31u) / 32u) * 4u;
    const uint64_t total = static_cast<uint64_t>(pitch) * static_cast<uint32_t>(h);
    if (total == 0 || total > _arena_size || total > 0xFFFFF000ull) return 0u;
    const uint32_t bits = vm_alloc(0, static_cast<uint32_t>(total), 4096u);
    if (!bits) return 0u;

    auto dib = std::make_unique<GdiBitmap>();
    dib->bits_va = bits;
    dib->width = static_cast<uint32_t>(w);
    dib->height = static_cast<uint32_t>(h);
    dib->bpp = bpp;
    dib->pitch = pitch;
    dib->top_down = true;
    memcpy(dib->palette, pal_src, sizeof(dib->palette));

    HandleObj obj;
    obj.kind = HandleKind::kBitmap;
    obj.aux0 = bits;
    obj.aux1 = static_cast<uint32_t>(w);
    obj.aux2 = static_cast<uint32_t>(h);
    obj.dib = std::move(dib);
    const uint32_t bh = alloc_handle(std::move(obj));
    if (!bh) {
        (void)vm_free(bits);
        return 0u;
    }
    return bh;
}

uint32_t Win::gdi_create_di_bitmap(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t bmih = arg(regs, 1);
    const uint32_t fdw_init = arg(regs, 2);
    const uint32_t init_bits = arg(regs, 3);
    const uint32_t bmi = arg(regs, 4);
    if (!bmih || !gptr(bmih, 40u)) return 0u;
    const int32_t w = static_cast<int32_t>(rd32(bmih + 4u));
    const int32_t raw_h = static_cast<int32_t>(rd32(bmih + 8u));
    const bool top_down = raw_h < 0;
    const int64_t h64 = top_down ? -static_cast<int64_t>(raw_h) : static_cast<int64_t>(raw_h);
    const uint16_t raw_bpp = rd16(bmih + 14u);
    const uint16_t bpp = raw_bpp ? raw_bpp : 8u;
    if (w <= 0 || w > 4096 || h64 <= 0 || h64 > 4096) return 0u;
    if (bpp != 8u && bpp != 16u && bpp != 24u && bpp != 32u) return 0u;
    const uint32_t h = static_cast<uint32_t>(h64);
    const uint32_t pitch = ((static_cast<uint32_t>(w) * bpp + 31u) / 32u) * 4u;
    const uint64_t total = static_cast<uint64_t>(pitch) * h;
    if (total == 0 || total > _arena_size || total > 0xFFFFF000ull) return 0u;
    const uint32_t bits = vm_alloc(0, static_cast<uint32_t>(total), 4096u);
    if (!bits) return 0u;

    if ((fdw_init & 4u /* CBM_INIT */) && init_bits) {
        const uint8_t* src = gptr(init_bits, static_cast<uint32_t>(total));
        uint8_t* dst = gptr(bits, static_cast<uint32_t>(total));
        if (src && dst) memcpy(dst, src, static_cast<size_t>(total));
    }

    auto dib = std::make_unique<GdiBitmap>();
    dib->bits_va = bits;
    dib->width = static_cast<uint32_t>(w);
    dib->height = h;
    dib->bpp = bpp;
    dib->pitch = pitch;
    dib->top_down = top_down;
    const uint32_t usage = arg(regs, 5);
    const uint32_t pal_bmi = bmi ? bmi : bmih;
    const uint32_t hdr_sz = rd32(pal_bmi + 0u);
    const uint32_t clr_used = rd32(pal_bmi + 32u);
    const uint32_t n_colors = (clr_used > 0 && clr_used < 256u) ? clr_used : 256u;
    const uint32_t pal_off = (hdr_sz >= 40u && hdr_sz <= 124u) ? hdr_sz : 40u;
    for (uint32_t i = 0; i < 256u; ++i) {
        if (bpp == 8u && i < n_colors && usage == 1u /* DIB_PAL_COLORS */ && gptr(pal_bmi + pal_off + i * 2u, 2u)) {
            dib->palette[i] = _gdi_palette[rd16(pal_bmi + pal_off + i * 2u) & 0xFFu];
        } else if (bpp == 8u && i < n_colors && usage == 0u && gptr(pal_bmi + pal_off + i * 4u, 4u)) {
            dib->palette[i] = (static_cast<uint32_t>(rd8(pal_bmi + pal_off + i * 4u + 2u)) << 16) |
                              (static_cast<uint32_t>(rd8(pal_bmi + pal_off + i * 4u + 1u)) << 8) |
                              rd8(pal_bmi + pal_off + i * 4u + 0u);
        } else {
            dib->palette[i] = _gdi_palette[i];
        }
    }

    HandleObj obj;
    obj.kind = HandleKind::kBitmap;
    obj.aux0 = bits;
    obj.aux1 = static_cast<uint32_t>(w);
    obj.aux2 = h;
    obj.dib = std::move(dib);
    const uint32_t bh = alloc_handle(std::move(obj));
    if (!bh) {
        (void)vm_free(bits);
        return 0u;
    }
    return bh;
}

uint32_t Win::k32_create_semaphore_a(Machine&, abi::x86::VmRegs& regs) {
    const int32_t init_cnt = static_cast<int32_t>(arg(regs, 1));
    const int32_t max_cnt  = static_cast<int32_t>(arg(regs, 2));
    if (max_cnt <= 0 || init_cnt < 0 || init_cnt > max_cnt) {
        set_last_error(87u /* ERROR_INVALID_PARAMETER */);
        return 0u;
    }
    const uint32_t name_va = arg(regs, 3);
    const std::string name = name_va ? to_lower(read_cstr(name_va)) : "";
    if (!name.empty()) {
        for (size_t i = 1; i < _handles.size(); ++i) {
            if (_handles[i].kind == HandleKind::kSemaphore && _handles[i].str0 == name) {
                set_last_error(183u /* ERROR_ALREADY_EXISTS */);
                return static_cast<uint32_t>((i << 2) + 0x100u);
            }
        }
    }
    HandleObj o;
    o.kind = HandleKind::kSemaphore;
    o.aux0 = static_cast<uint32_t>(init_cnt);
    o.aux1 = static_cast<uint32_t>(max_cnt);
    o.str0 = name;
    set_last_error(0u);
    return alloc_handle(std::move(o));
}

uint32_t Win::k32_release_semaphore(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kSemaphore);
    const int32_t rel = static_cast<int32_t>(arg(regs, 1));
    const uint32_t prev_va = arg(regs, 2);
    if (!o || rel <= 0) {
        set_last_error(87u);
        return 0u;
    }
    const uint32_t prev = o->aux0;
    const uint64_t next = static_cast<uint64_t>(prev) + static_cast<uint64_t>(rel);
    if (next > o->aux1) {
        set_last_error(298u /* ERROR_TOO_MANY_POSTS */);
        return 0u;
    }
    if (prev_va && gptr(prev_va, 4u)) wr32(prev_va, prev);
    o->aux0 = static_cast<uint32_t>(next);
    // Satisfy existing single-object waits before another caller can take
    // the same permit, even if the waiter has not been scheduled yet.
    const uint32_t handle = arg(regs, 0);
    while (o->aux0) {
        GuestThread* oldest = nullptr;
        for (auto& t : _threads) {
            if (!t.alive || t.exited || t.wait_handle != handle) continue;
            if (!oldest || t.semaphore_order < oldest->semaphore_order) oldest = &t;
        }
        if (!oldest) break;
        --o->aux0;
        oldest->wait_handle = 0;
        oldest->wait_deadline_ns = 0;
        oldest->regs.rax = 0;
    }
    set_last_error(0u);
    return 1u;
}

uint32_t Win::k32_get_env_var_a(Machine&, abi::x86::VmRegs& regs) {
    const std::string key = to_lower(read_cstr(arg(regs, 0), 256u));
    const uint32_t dst = arg(regs, 1);
    const uint32_t cap = arg(regs, 2);
    if (key.empty() || !_env_va) {
        set_last_error(203u /* ERROR_ENVVAR_NOT_FOUND */);
        return 0u;
    }
    uint32_t p = _env_va;
    for (uint32_t guard = 0; guard < 128u; ++guard) {
        if (!gptr(p, 1u) || rd8(p) == 0u) break;
        const std::string entry = read_cstr(p, 1024u);
        p += static_cast<uint32_t>(entry.size() + 1u);
        const size_t eq = entry.find('=');
        if (eq == std::string::npos) continue;
        if (to_lower(entry.substr(0, eq)) == key) {
            const std::string val = entry.substr(eq + 1u);
            set_last_error(0u);
            if (cap <= val.size()) return static_cast<uint32_t>(val.size() + 1u);
            if (dst) return write_cstr(dst, cap, val);
            return static_cast<uint32_t>(val.size());
        }
    }
    set_last_error(203u /* ERROR_ENVVAR_NOT_FOUND */);
    return 0u;
}

uint32_t Win::k32_global_handle(Machine&, abi::x86::VmRegs& regs) {
    return arg(regs, 0);
}

uint32_t Win::k32_get_logical_drives(Machine&, abi::x86::VmRegs&) {
    uint32_t mask = 0u;
    for (int i = 0; i < 26; ++i) {
        if (_drives[i].dir_fd >= 0) mask |= (1u << i);
    }
    return mask ? mask : (1u << 2); // At least C:
}

uint32_t Win::k32_get_file_time(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kFile);
    if (!o || o->fd < 0) {
        set_last_error(6u /* ERROR_INVALID_HANDLE */);
        return 0u;
    }
    struct stat st{};
    if (::fstat(o->fd, &st) != 0) {
        set_last_error(5u);
        return 0u;
    }
    auto write_ft = [&](uint32_t va, time_t sec) {
        if (!va || !gptr(va, 8u)) return;
        const uint64_t s = sec > 0 ? static_cast<uint64_t>(sec) : 946684800ull; // 2000-01-01 fallback
        const uint64_t ft = (s + 11644473600ull) * 10'000'000ull;
        wr32(va + 0u, static_cast<uint32_t>(ft & 0xFFFFFFFFu));
        wr32(va + 4u, static_cast<uint32_t>(ft >> 32));
    };
    write_ft(arg(regs, 1), st.st_ctime);
    write_ft(arg(regs, 2), st.st_atime);
    write_ft(arg(regs, 3), st.st_mtime);
    set_last_error(0u);
    return 1u;
}

uint32_t Win::k32_ft_to_dos_datetime(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t in = arg(regs, 0);
    const uint32_t pdate = arg(regs, 1);
    const uint32_t ptime = arg(regs, 2);
    if (!in || !gptr(in, 8u)) return 0u;
    const uint64_t ft = static_cast<uint64_t>(rd32(in)) | (static_cast<uint64_t>(rd32(in + 4u)) << 32);
    const uint64_t total_sec = ft / 10'000'000ull;
    const uint64_t days_1601 = total_sec / 86400ull;
    const uint32_t rem_sec = static_cast<uint32_t>(total_sec % 86400ull);

    int64_t z = static_cast<int64_t>(days_1601) - 134774 + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const uint32_t doe = static_cast<uint32_t>(z - era * 146097);
    const uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint32_t mp = (5u * doy + 2u) / 153u;
    const uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
    const uint32_t m = mp < 10u ? mp + 3u : mp - 9u;
    y += (m <= 2u);

    if (y < 1980) y = 1980;
    if (y > 2107) y = 2107;
    const uint16_t fat_date = static_cast<uint16_t>(((y - 1980) << 9) | (m << 5) | d);
    const uint32_t hr = rem_sec / 3600u;
    const uint32_t mn = (rem_sec % 3600u) / 60u;
    const uint32_t sc = rem_sec % 60u;
    const uint16_t fat_time = static_cast<uint16_t>((hr << 11) | (mn << 5) | (sc >> 1));
    if (pdate && gptr(pdate, 2u)) wr16(pdate, fat_date);
    if (ptime && gptr(ptime, 2u)) wr16(ptime, fat_time);
    return 1u;
}

uint32_t Win::u32_get_key_name_text_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t lparam = arg(regs, 0);
    const uint32_t dst = arg(regs, 1);
    const uint32_t cap = arg(regs, 2);
    if (!dst || !cap) return 0u;
    const uint32_t sc = (lparam >> 16) & 0x1FFu;
    const char* name = nullptr;
    switch (sc) {
    case 0x01: name = "Esc"; break;
    case 0x02: name = "1"; break; case 0x03: name = "2"; break; case 0x04: name = "3"; break;
    case 0x05: name = "4"; break; case 0x06: name = "5"; break; case 0x07: name = "6"; break;
    case 0x08: name = "7"; break; case 0x09: name = "8"; break; case 0x0A: name = "9"; break;
    case 0x0B: name = "0"; break; case 0x0C: name = "-"; break; case 0x0D: name = "="; break;
    case 0x0E: name = "Backspace"; break; case 0x0F: name = "Tab"; break;
    case 0x10: name = "Q"; break; case 0x11: name = "W"; break; case 0x12: name = "E"; break;
    case 0x13: name = "R"; break; case 0x14: name = "T"; break; case 0x15: name = "Y"; break;
    case 0x16: name = "U"; break; case 0x17: name = "I"; break; case 0x18: name = "O"; break;
    case 0x19: name = "P"; break; case 0x1A: name = "["; break; case 0x1B: name = "]"; break;
    case 0x1C: name = "Enter"; break; case 0x1D: name = "Ctrl"; break;
    case 0x1E: name = "A"; break; case 0x1F: name = "S"; break; case 0x20: name = "D"; break;
    case 0x21: name = "F"; break; case 0x22: name = "G"; break; case 0x23: name = "H"; break;
    case 0x24: name = "J"; break; case 0x25: name = "K"; break; case 0x26: name = "L"; break;
    case 0x27: name = ";"; break; case 0x28: name = "'"; break; case 0x29: name = "`"; break;
    case 0x2A: name = "Shift"; break; case 0x2B: name = "\\"; break;
    case 0x2C: name = "Z"; break; case 0x2D: name = "X"; break; case 0x2E: name = "C"; break;
    case 0x2F: name = "V"; break; case 0x30: name = "B"; break; case 0x31: name = "N"; break;
    case 0x32: name = "M"; break; case 0x33: name = ","; break; case 0x34: name = "."; break;
    case 0x35: name = "/"; break; case 0x36: name = "Right Shift"; break;
    case 0x37: name = "Num *"; break; case 0x38: name = "Alt"; break;
    case 0x39: name = "Space"; break; case 0x3A: name = "Caps Lock"; break;
    case 0x3B: name = "F1"; break; case 0x3C: name = "F2"; break; case 0x3D: name = "F3"; break;
    case 0x3E: name = "F4"; break; case 0x3F: name = "F5"; break; case 0x40: name = "F6"; break;
    case 0x41: name = "F7"; break; case 0x42: name = "F8"; break; case 0x43: name = "F9"; break;
    case 0x44: name = "F10"; break; case 0x57: name = "F11"; break; case 0x58: name = "F12"; break;
    case 0x11C: name = "Num Enter"; break; case 0x11D: name = "Right Ctrl"; break;
    case 0x138: name = "Right Alt"; break;
    case 0x147: name = "Home"; break; case 0x148: name = "Up"; break; case 0x149: name = "Page Up"; break;
    case 0x14B: name = "Left"; break; case 0x14D: name = "Right"; break;
    case 0x14F: name = "End"; break; case 0x150: name = "Down"; break; case 0x151: name = "Page Down"; break;
    case 0x152: name = "Insert"; break; case 0x153: name = "Delete"; break;
    default: break;
    }
    char buf[16];
    if (!name) {
        snprintf(buf, sizeof(buf), "Key %02X", sc & 0xFFu);
        name = buf;
    }
    return write_cstr(dst, cap, name);
}

uint32_t Win::u32_map_virtual_key_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t code = arg(regs, 0);
    const uint32_t type = arg(regs, 1);
    static constexpr struct { uint8_t vk, sc, ch; } kMap[] = {
        {0x1B, 0x01, 0}, {'1', 0x02, '1'}, {'2', 0x03, '2'}, {'3', 0x04, '3'}, {'4', 0x05, '4'},
        {'5', 0x06, '5'}, {'6', 0x07, '6'}, {'7', 0x08, '7'}, {'8', 0x09, '8'}, {'9', 0x0A, '9'},
        {'0', 0x0B, '0'}, {0xBD, 0x0C, '-'}, {0xBB, 0x0D, '='}, {0x08, 0x0E, '\b'}, {0x09, 0x0F, '\t'},
        {'Q', 0x10, 'Q'}, {'W', 0x11, 'W'}, {'E', 0x12, 'E'}, {'R', 0x13, 'R'}, {'T', 0x14, 'T'},
        {'Y', 0x15, 'Y'}, {'U', 0x16, 'U'}, {'I', 0x17, 'I'}, {'O', 0x18, 'O'}, {'P', 0x19, 'P'},
        {0xDB, 0x1A, '['}, {0xDD, 0x1B, ']'}, {0x0D, 0x1C, '\r'}, {0x11, 0x1D, 0},
        {'A', 0x1E, 'A'}, {'S', 0x1F, 'S'}, {'D', 0x20, 'D'}, {'F', 0x21, 'F'}, {'G', 0x22, 'G'},
        {'H', 0x23, 'H'}, {'J', 0x24, 'J'}, {'K', 0x25, 'K'}, {'L', 0x26, 'L'},
        {0xBA, 0x27, ';'}, {0xDE, 0x28, '\''}, {0xC0, 0x29, '`'}, {0x10, 0x2A, 0}, {0xDC, 0x2B, '\\'},
        {'Z', 0x2C, 'Z'}, {'X', 0x2D, 'X'}, {'C', 0x2E, 'C'}, {'V', 0x2F, 'V'}, {'B', 0x30, 'B'},
        {'N', 0x31, 'N'}, {'M', 0x32, 'M'}, {0xBC, 0x33, ','}, {0xBE, 0x34, '.'}, {0xBF, 0x35, '/'},
        {0x12, 0x38, 0}, {0x20, 0x39, ' '}, {0x14, 0x3A, 0},
        {0x70, 0x3B, 0}, {0x71, 0x3C, 0}, {0x72, 0x3D, 0}, {0x73, 0x3E, 0}, {0x74, 0x3F, 0},
        {0x75, 0x40, 0}, {0x76, 0x41, 0}, {0x77, 0x42, 0}, {0x78, 0x43, 0}, {0x79, 0x44, 0},
        {0x7A, 0x57, 0}, {0x7B, 0x58, 0},
        {0x24, 0x47, 0}, {0x26, 0x48, 0}, {0x21, 0x49, 0}, {0x25, 0x4B, 0}, {0x27, 0x4D, 0},
        {0x23, 0x4F, 0}, {0x28, 0x50, 0}, {0x22, 0x51, 0}, {0x2D, 0x52, 0}, {0x2E, 0x53, 0},
    };
    if (type == 0u /* MAPVK_VK_TO_VSC */) {
        for (const auto& m : kMap) if (m.vk == code) return m.sc;
    } else if (type == 1u || type == 3u /* MAPVK_VSC_TO_VK[_EX] */) {
        const uint8_t sc = static_cast<uint8_t>(code & 0x7Fu);
        for (const auto& m : kMap) if (m.sc == sc) return m.vk;
    } else if (type == 2u /* MAPVK_VK_TO_CHAR */) {
        for (const auto& m : kMap) if (m.vk == code) return m.ch;
    }
    return 0u;
}

uint32_t Win::u32_message_box_ex_a(Machine& machine, abi::x86::VmRegs& regs) {
    const size_t before = _dlg_stack.size();
    const uint32_t r = u32_message_box_a(machine, regs);
    // MessageBoxExA has 5 stdcall args (vs 4 for MessageBoxA), so pop the extra arg on modal return
    if (_dlg_stack.size() > before) _dlg_stack.back().saved_rsp += 4u;
    return r;
}

uint32_t Win::u32_char_lower_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if ((va & 0xFFFF0000u) == 0u) {
        const uint8_t c = static_cast<uint8_t>(va & 0xFFu);
        return (c >= 'A' && c <= 'Z') ? static_cast<uint32_t>(c + 32u) : static_cast<uint32_t>(c);
    }
    for (uint32_t i = 0; i < 65536u; ++i) {
        if (!gptr(va + i, 1u)) break;
        const uint8_t c = rd8(va + i);
        if (!c) break;
        if (c >= 'A' && c <= 'Z') wr8(va + i, static_cast<uint8_t>(c + 32u));
    }
    return va;
}

uint32_t Win::mm_wave_out_get_volume(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 1);
    if (!dst || !gptr(dst, 4)) return 11u;
    wr32(dst, 0xffffffffu);
    return 0;
}

uint32_t Win::u32_char_upper_buff_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t n = arg(regs, 1);
    uint8_t* p = gptr(arg(regs, 0), n);
    if (!p) return 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (p[i] >= 'a' && p[i] <= 'z') p[i] -= 32;
    }
    return n;
}

uint32_t Win::u32_char_upper_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 0);
    if ((va & 0xFFFF0000u) == 0u) {
        const uint8_t c = static_cast<uint8_t>(va & 0xFFu);
        return (c >= 'a' && c <= 'z') ? static_cast<uint32_t>(c - 32u) : static_cast<uint32_t>(c);
    }
    for (uint32_t i = 0; i < 65536u; ++i) {
        if (!gptr(va + i, 1u)) break;
        const uint8_t c = rd8(va + i);
        if (!c) break;
        if (c >= 'a' && c <= 'z') wr8(va + i, static_cast<uint8_t>(c - 32u));
    }
    return va;
}

uint32_t Win::mm_time_set_event(Machine&, abi::x86::VmRegs& regs) {
    uint32_t delay = arg(regs, 0);
    const uint32_t cb = arg(regs, 2);
    const uint32_t user = arg(regs, 3);
    const uint32_t flags = arg(regs, 4);
    if (!cb || _mm_timers.size() >= 32u) return 0u;
    if (delay == 0u) delay = 1u;
    const uint32_t id = _next_mm_timer_id++;
    if (_next_mm_timer_id == 0u) _next_mm_timer_id = 1u;
    _mm_timers.push_back({id, delay, tick_ms() + delay, cb, user, flags});
    return id;
}

uint32_t Win::mm_time_kill_event(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t id = arg(regs, 0);
    for (size_t i = 0; i < _mm_timers.size(); ++i) {
        if (_mm_timers[i].id == id) {
            _mm_timers.erase(_mm_timers.begin() + static_cast<ptrdiff_t>(i));
            return 0u; // TIMERR_NOERROR
        }
    }
    return 1u;
}

uint32_t Win::user_run_limit_us() const {
    if (_win16) return 0u;
    // Only arm a preemption slice when another alive thread is runnable now or has a bounded wakeup deadline.
    uint32_t slice = 0u;
    const uint64_t now_ns = (_threads.size() > 1u) ? (qpc_now() * 1000ull) : 0ull;
    for (size_t i = 0; i < _threads.size(); ++i) {
        if (i == _cur_thread) continue;
        const GuestThread& t = _threads[i];
        if (!t.alive || t.exited || t.suspend_count > 0u) continue;
        if (t.sleep_until_ns == 0u && t.wait_handle == 0u && t.wait_handles.empty() && t.wait_cs == 0u) {
            slice = 4000u;
            break;
        }
        uint64_t wake_ns = 0u;
        if (t.sleep_until_ns) wake_ns = t.sleep_until_ns;
        if (t.wait_deadline_ns && (!wake_ns || t.wait_deadline_ns < wake_ns)) wake_ns = t.wait_deadline_ns;
        if (wake_ns) {
            const uint64_t rem_us = (wake_ns > now_ns) ? ((wake_ns - now_ns + 999ull) / 1000ull) : 1ull;
            const uint32_t clamped = rem_us > 1'000'000ull ? 1'000'000u : static_cast<uint32_t>(rem_us);
            if (slice == 0u || clamped < slice) slice = clamped;
        }
    }
    if (_mm_timers.empty() || _in_mm_timer || _cur_thread || !_dlg_stack.empty()) return slice;
    const uint32_t now = tick_ms();
    uint32_t delay = 1000u;
    for (const MmTimer& mt : _mm_timers) {
        const int32_t remaining = static_cast<int32_t>(mt.next_fire_ms - now);
        if (remaining <= 0) return 1u;
        if (static_cast<uint32_t>(remaining) < delay) delay = remaining;
    }
    return slice && delay * 1000u > slice ? slice : delay * 1000u;
}

bool Win::user_timer(Machine& machine, abi::x86::VmRegs& regs) {
    if (_win16) return false;
    // Defer callbacks and switches while executing a guest exception gate or FXSAVE/FXRSTOR trampoline.
    if (_hw_vmx_svm && regs.cs.selector != _cs_sel) return false;
    if (in_fx_trampoline(regs)) return false;
    if (!_cur_thread && _dlg_stack.empty() && pump_mm_timers(machine, regs)) return true;
    return yield_thread(machine, regs, false);
}

bool Win::pump_mm_timers(Machine& machine, abi::x86::VmRegs& regs) {
    if (_mm_timers.empty() || _in_mm_timer) return false;
    const uint32_t now = tick_ms();
    for (size_t i = 0; i < _mm_timers.size(); ++i) {
        MmTimer mt = _mm_timers[i];
        if (static_cast<int32_t>(now - mt.next_fire_ms) < 0) continue;
        const uint32_t cb_type = mt.flags & 0x0030u;
        if (cb_type == 0u /* TIME_CALLBACK_FUNCTION */ && mt.callback_va) {
            // Some x86 routines temporarily use ESP as a general-purpose register.
            uint32_t base = kStackBaseVa, top = kStackTopVa;
            if (_cur_thread < _threads.size() && _threads[_cur_thread].stack_base && _threads[_cur_thread].stack_size) {
                base = _threads[_cur_thread].stack_base;
                top = base + _threads[_cur_thread].stack_size;
            }
            if (regs.rsp < base + 4096u || regs.rsp > top) continue;
        }
        const bool periodic = (mt.flags & 0x0001u) != 0u;
        if (periodic) {
            uint32_t next = mt.next_fire_ms + mt.interval_ms;
            if (static_cast<int32_t>(now - next) > 250) next = now;
            _mm_timers[i].next_fire_ms = next;
        } else {
            _mm_timers.erase(_mm_timers.begin() + static_cast<ptrdiff_t>(i));
        }
        if (cb_type == 0x0010u /* TIME_CALLBACK_EVENT_SET */ || cb_type == 0x0020u /* PULSE */) {
            if (HandleObj* o = get_handle(mt.callback_va, HandleKind::kEvent)) o->flag1 = true;
            return true;
        }
        if (cb_type == 0u /* TIME_CALLBACK_FUNCTION */ && mt.callback_va) {
            const uint32_t cb_args[5] = {mt.id, 0u, mt.user_data, 0u, 0u};
            const size_t before = _cb_frames.size();
            invoke_callback(regs, mt.callback_va, cb_args, 5u, true);
            if (_cb_frames.size() > before) {
                // A timer may interrupt ordinary code between instructions.
                // stdcall preserves the nonvolatile registers only.
                CallbackFrame& frame = _cb_frames.back();
                frame.is_mm_timer = true;
                // Timer callbacks interrupt live x87 and SIMD calculations.
                // Reserve separate state in the main thread's FXSAVE page.
                if (_hw_vmx_svm && !_threads.empty() && _threads[0].fx_va) {
                    const uint32_t state = _threads[0].fx_va + 1024u;
                    const uint32_t entry = state + 512u;
                    const uint32_t leave = entry + 16u;
                    const uint8_t code[] = {
                        0x0f, 0xae, 0x05, 0, 0, 0, 0, // fxsave
                        0xdb, 0xe3,                    // fninit
                        0xe9, 0, 0, 0, 0,             // jmp callback
                        0x90, 0x90,
                        0x0f, 0xae, 0x0d, 0, 0, 0, 0, // fxrstor
                        0xe9, 0, 0, 0, 0,             // jmp callback return
                    };
                    if (uint8_t* p = gptr(entry, sizeof(code))) {
                        memcpy(p, code, sizeof(code));
                        wr32(entry + 3u, state);
                        wr32(entry + 10u, mt.callback_va - entry - 14u);
                        wr32(leave + 3u, state);
                        wr32(leave + 8u, _cb_ret_stub_va - leave - 12u);
                        wr32(regs.rsp, leave);
                        regs.rip = entry;
                    }
                } else if (_vm.software() && machine.cpus() > 0u) {
                    JitState& js = machine.cpu(0).interpreter().state();
                    _mm_timer_saved_x87 = js.x87;
                    _mm_timer_saved_sse = js.sse;
                    js.x87.reset();
                    frame.saved_sw_fpu = true;
                }
                frame.saved_ecx = static_cast<uint32_t>(regs.rcx);
                frame.saved_edx = static_cast<uint32_t>(regs.rdx);
                frame.saved_flags = static_cast<uint32_t>(regs.rflags);
                regs.rflags &= ~0x400u; // enter the callback with DF clear
                _in_mm_timer = true;
                return true;
            }
        }
    }
    return false;
}

uint32_t Win::create_bitmap_from_dib(const uint8_t* raw, size_t sz, uint32_t hdr_off, uint32_t pix_off) {
    if (!raw || hdr_off + 12u > sz) return 0u;
    uint32_t bih_sz = 0, compression = 0, clr_used = 0;
    int32_t w = 0, raw_h = 0;
    uint16_t bpp = 0;
    bool core = false;
    memcpy(&bih_sz, raw + hdr_off, 4u);
    if (bih_sz == 12u) {
        core = true;
        uint16_t cw = 0, ch = 0;
        memcpy(&cw, raw + hdr_off + 4u, 2u);
        memcpy(&ch, raw + hdr_off + 6u, 2u);
        memcpy(&bpp, raw + hdr_off + 10u, 2u);
        w = cw;
        raw_h = ch;
    } else if (bih_sz >= 40u && bih_sz <= 4096u && bih_sz <= sz - hdr_off) {
        memcpy(&w, raw + hdr_off + 4u, 4u);
        memcpy(&raw_h, raw + hdr_off + 8u, 4u);
        memcpy(&bpp, raw + hdr_off + 14u, 2u);
        memcpy(&compression, raw + hdr_off + 16u, 4u);
        memcpy(&clr_used, raw + hdr_off + 32u, 4u);
    } else {
        return 0u;
    }
    const bool top_down = raw_h < 0;
    const int64_t h64 = top_down ? -static_cast<int64_t>(raw_h) : static_cast<int64_t>(raw_h);
    if (w <= 0 || w > 4096 || h64 <= 0 || h64 > 4096 || compression != 0u) return 0u;
    if (bpp != 1u && bpp != 4u && bpp != 8u && bpp != 16u && bpp != 24u && bpp != 32u) return 0u;
    const uint32_t uw = static_cast<uint32_t>(w);
    const uint32_t uh = static_cast<uint32_t>(h64);
    const uint32_t pal_entry_sz = core ? 3u : 4u;
    const uint64_t pal_off = static_cast<uint64_t>(hdr_off) + bih_sz;
    const uint32_t max_pal = (bpp <= 8u) ? (1u << bpp) : 0u;
    const uint32_t n_pal = (bpp <= 8u) ? (clr_used ? (clr_used < max_pal ? clr_used : max_pal) : max_pal)
                                       : (clr_used < 256u ? clr_used : 256u);
    const uint64_t calc_pix = pix_off ? static_cast<uint64_t>(pix_off) : (pal_off + static_cast<uint64_t>(n_pal) * pal_entry_sz);
    if (calc_pix >= sz) return 0u;
    pix_off = static_cast<uint32_t>(calc_pix);

    const uint32_t src_pitch = ((uw * bpp + 31u) / 32u) * 4u;
    const uint32_t dst_bpp = (bpp < 8u) ? 8u : bpp;
    const uint32_t dst_pitch = ((uw * dst_bpp + 31u) / 32u) * 4u;
    const uint64_t total = static_cast<uint64_t>(dst_pitch) * uh;
    if (total == 0 || total > _arena_size || total > 0xFFFFF000ull) return 0u;

    const uint32_t bits = vm_alloc(0, static_cast<uint32_t>(total), 4096u);
    if (!bits) return 0u;
    uint8_t* dst = gptr(bits, static_cast<uint32_t>(total));
    if (!dst) { (void)vm_free(bits); return 0u; }

    if (bpp == 1u) {
        for (uint32_t y = 0; y < uh; ++y) {
            const size_t soff = static_cast<size_t>(pix_off) + static_cast<size_t>(y) * src_pitch;
            uint8_t* drow = dst + static_cast<size_t>(y) * dst_pitch;
            for (uint32_t x = 0; x < uw; ++x) {
                const size_t boff = soff + (x >> 3);
                const uint8_t bit = (boff < sz) ? ((raw[boff] >> (7u - (x & 7u))) & 1u) : 0u;
                drow[x] = bit;
            }
        }
    } else if (bpp == 4u) {
        for (uint32_t y = 0; y < uh; ++y) {
            const size_t soff = static_cast<size_t>(pix_off) + static_cast<size_t>(y) * src_pitch;
            uint8_t* drow = dst + static_cast<size_t>(y) * dst_pitch;
            for (uint32_t x = 0; x < uw; ++x) {
                const size_t boff = soff + (x >> 1);
                const uint8_t bval = (boff < sz) ? raw[boff] : 0u;
                drow[x] = (x & 1u) ? (bval & 0x0Fu) : (bval >> 4);
            }
        }
    } else {
        const size_t avail = sz - pix_off;
        const size_t copy_n = avail < static_cast<size_t>(total) ? avail : static_cast<size_t>(total);
        memcpy(dst, raw + pix_off, copy_n);
    }

    auto dib = std::make_unique<GdiBitmap>();
    dib->bits_va = bits;
    dib->width = uw;
    dib->height = uh;
    dib->bpp = dst_bpp;
    dib->pitch = dst_pitch;
    dib->top_down = top_down;
    dib->mono = false;
    for (uint32_t i = 0; i < 256u; ++i) {
        if (bpp <= 8u && i < n_pal && pal_off + static_cast<uint64_t>(i) * pal_entry_sz + 3u <= sz) {
            const size_t po = static_cast<size_t>(pal_off + static_cast<uint64_t>(i) * pal_entry_sz);
            const uint8_t b = raw[po + 0u];
            const uint8_t g = raw[po + 1u];
            const uint8_t r = raw[po + 2u];
            dib->palette[i] = (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
        } else if (bpp == 1u && i <= 1u) {
            dib->palette[i] = i ? 0x00FFFFFFu : 0x00000000u;
        } else {
            dib->palette[i] = _gdi_palette[i];
        }
    }
    if (bpp == 1u && dib->palette[0] == 0x000000u && dib->palette[1] == 0x00FFFFFFu) dib->mono = true;

    HandleObj obj;
    obj.kind = HandleKind::kBitmap;
    obj.aux0 = bits;
    obj.aux1 = uw;
    obj.aux2 = uh;
    obj.dib = std::move(dib);
    const uint32_t bh = alloc_handle(std::move(obj));
    if (!bh) {
        (void)vm_free(bits);
        return 0u;
    }
    return bh;
}

uint32_t Win::load_bitmap_resource(uint32_t hinst, uint32_t name_id, const std::string& name_str) {
    uint32_t rsz = 0;
    const uint32_t rva = find_pe_resource(hinst ? hinst : _main_hmodule, 2u /* RT_BITMAP */, "", name_id, name_str, rsz);
    if (!rva || rsz < 12u || !gptr(rva, rsz)) return 0u;
    return create_bitmap_from_dib(gptr(rva, rsz), rsz, 0u, 0u);
}

uint32_t Win::u32_load_bitmap_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hinst = arg(regs, 0);
    const uint32_t name_va = arg(regs, 1);
    const uint32_t name_id = (name_va < 0x10000u) ? name_va : 0u;
    const std::string name_str = (name_va >= 0x10000u) ? read_cstr(name_va, 256u) : "";
    return load_bitmap_resource(hinst, name_id, name_str);
}

uint32_t Win::u32_load_image_w(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hinst = arg(regs, 0);
    const uint32_t name_va = arg(regs, 1);
    const uint32_t type = arg(regs, 2);
    const uint32_t fu_load = arg(regs, 5);
    if (type != 0u) return 1u;
    if (fu_load & 0x0010u /* LR_LOADFROMFILE */) {
        const std::string path = read_wstr_ascii(name_va, 512u);
        if (path.empty()) return 0u;
        const int fd = win_open(path, O_RDONLY, 0u, false);
        if (fd < 0) return 0u;
        struct stat st{};
        if (::fstat(fd, &st) != 0 || st.st_size < 26 || st.st_size > 16 * 1024 * 1024) { ::close(fd); return 0u; }
        std::vector<uint8_t> raw(static_cast<size_t>(st.st_size));
        size_t got = 0;
        while (got < raw.size()) {
            const ssize_t n = ::read(fd, raw.data() + got, raw.size() - got);
            if (n <= 0) break;
            got += static_cast<size_t>(n);
        }
        ::close(fd);
        if (got < 26u || raw[0] != 'B' || raw[1] != 'M') return 0u;
        uint32_t pix_off = 0; memcpy(&pix_off, raw.data() + 10u, 4u);
        return create_bitmap_from_dib(raw.data(), got, 14u, pix_off);
    }
    const uint32_t name_id = (name_va < 0x10000u) ? name_va : 0u;
    const std::string name_str = (name_va >= 0x10000u) ? read_wstr_ascii(name_va, 256u) : "";
    return load_bitmap_resource(hinst, name_id, name_str);
}

uint32_t Win::u32_load_image_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hinst = arg(regs, 0);
    const uint32_t name_va = arg(regs, 1);
    const uint32_t type = arg(regs, 2); // 0=IMAGE_BITMAP, 1=IMAGE_ICON, 2=IMAGE_CURSOR
    const uint32_t fu_load = arg(regs, 5);
    if (type != 0u) return 1u; // Icon/cursor placeholder handle

    if (fu_load & 0x0010u /* LR_LOADFROMFILE */) {
        const std::string path = read_cstr(name_va, 512u);
        if (path.empty()) return 0u;
        const int fd = win_open(path, O_RDONLY, 0u, false);
        if (fd < 0) return 0u;
        struct stat st{};
        if (::fstat(fd, &st) != 0 || st.st_size < 26 || st.st_size > 16 * 1024 * 1024) {
            ::close(fd);
            return 0u;
        }
        std::vector<uint8_t> raw(static_cast<size_t>(st.st_size));
        size_t got = 0;
        while (got < raw.size()) {
            const ssize_t n = ::read(fd, raw.data() + got, raw.size() - got);
            if (n <= 0) break;
            got += static_cast<size_t>(n);
        }
        ::close(fd);
        if (got < 26u || raw[0] != 'B' || raw[1] != 'M') return 0u;
        uint32_t pix_off = 0;
        memcpy(&pix_off, raw.data() + 10u, 4u);
        return create_bitmap_from_dib(raw.data(), got, 14u, pix_off);
    }
    const uint32_t name_id = (name_va < 0x10000u) ? name_va : 0u;
    const std::string name_str = (name_va >= 0x10000u) ? read_cstr(name_va, 256u) : "";
    return load_bitmap_resource(hinst, name_id, name_str);
}

} // namespace vrtl
