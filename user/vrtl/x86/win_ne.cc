// vrtl: Win16 NE (New Executable) loader, 16-bit LDT selector manager, and Pascal API thunk bridge
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "win.h"

#include "hw/x86_regs.h"
#include "libc/fcntl.h"
#include "libc/stdio.h"
#include "libc/stdlib.h"
#include "libc/string.h"
#include "libc/sys/stat.h"
#include "libc/time.h"
#include "libc/unistd.h"

#include <algorithm>

namespace vrtl {

namespace {

uint16_t u16le(const uint8_t* p) {
    uint16_t v = 0;
    memcpy(&v, p, 2u);
    return v;
}

uint32_t u32le(const uint8_t* p) {
    uint32_t v = 0;
    memcpy(&v, p, 4u);
    return v;
}

uint64_t make_desc16(uint32_t base, uint32_t limit, uint16_t attrib) {
    const uint32_t lim = limit & 0xFFFFu;
    return static_cast<uint64_t>(lim) |
           (static_cast<uint64_t>(base & 0xFFFFFFu) << 16) |
           (static_cast<uint64_t>(attrib & 0xFFu) << 40) |
           (static_cast<uint64_t>((attrib >> 8) & 0xFu) << 52) |
           (static_cast<uint64_t>((base >> 24) & 0xFFu) << 56);
}

// Pascal left-to-right argument reader for 16-bit far calls.
struct W16Args {
    const Win& w;
    uint32_t cur;
    uint16_t u16() { cur -= 2u; return w.rd16(cur); }
    int16_t  s16() { return static_cast<int16_t>(u16()); }
    uint32_t u32() { cur -= 4u; return w.rd32(cur); }
    void far_raw(uint16_t& sel, uint16_t& off) {
        cur -= 4u;
        off = w.rd16(cur);
        sel = w.rd16(cur + 2u);
    }
    uint32_t far_va() {
        uint16_t sel = 0, off = 0;
        far_raw(sel, off);
        return sel ? w.win16_far_to_va(sel, off) : 0u;
    }
};

uint32_t w16_stock_to_w32(uint16_t h) {
    if ((h & 0xFF00u) == 0x8000u) return 0x80000000u | (h & 0xFFu);
    return h;
}

uint16_t w32_stock_to_w16(uint32_t h) {
    if ((h & 0xFFFFFF00u) == 0x80000000u) return static_cast<uint16_t>(0x8000u | (h & 0xFFu));
    return static_cast<uint16_t>(h & 0xFFFFu);
}

// Return Pascal arg byte count (and cdecl flag) for known Win16 module/ordinal pairs.
void win16_ordinal_abi(const std::string& mod, uint16_t ord, uint16_t& arg_bytes, bool& is_cdecl) {
    arg_bytes = 0;
    is_cdecl = false;
    if (mod == "kernel") {
        switch (ord) {
        case 19:  arg_bytes = 2;  break; // GlobalUnlock(h)
        case 30:  arg_bytes = 2;  break; // WaitEvent(hTask)
        case 60:  arg_bytes = 10; break; // FindResource(hInst, lpName, lpType)
        case 61:  arg_bytes = 4;  break; // LoadResource(hInst, hRsrc)
        case 62:  arg_bytes = 2;  break; // LockResource(hRes)
        case 88:  arg_bytes = 8;  break; // lstrcpy(dst, src)
        case 91:  arg_bytes = 0;  break; // InitTask()
        case 102: arg_bytes = 0;  break; // DOS3Call()
        case 127: arg_bytes = 14; break; // GetPrivateProfileInt(app, key, def, file)
        case 128: arg_bytes = 22; break; // GetPrivateProfileString(app, key, def, buf, sz, file)
        case 129: arg_bytes = 16; break; // WritePrivateProfileString(app, key, str, file)
        default:  arg_bytes = 0;  break;
        }
    } else if (mod == "user") {
        switch (ord) {
        case 1:   arg_bytes = 12; break; // MessageBox(hwnd, txt, cap, type)
        case 5:   arg_bytes = 2;  break; // InitApp(hInst)
        case 6:   arg_bytes = 2;  break; // PostQuitMessage(code)
        case 10:  arg_bytes = 10; break; // SetTimer(hwnd, id, elapse, proc)
        case 12:  arg_bytes = 4;  break; // KillTimer(hwnd, id)
        case 15:  arg_bytes = 0;  break; // GetTickCount()
        case 18:  arg_bytes = 2;  break; // SetCapture(hwnd)
        case 19:  arg_bytes = 0;  break; // ReleaseCapture()
        case 28:  arg_bytes = 6;  break; // ClientToScreen(hwnd, lppt)
        case 31:  arg_bytes = 2;  break; // IsIconic(hwnd)
        case 39:  arg_bytes = 6;  break; // BeginPaint(hwnd, lpps)
        case 40:  arg_bytes = 6;  break; // EndPaint(hwnd, lpps)
        case 41:  arg_bytes = 30; break; // CreateWindow(...)
        case 42:  arg_bytes = 4;  break; // ShowWindow(hwnd, cmd)
        case 45:  arg_bytes = 2;  break; // BringWindowToTop(hwnd)
        case 50:  arg_bytes = 8;  break; // FindWindow(cls, title)
        case 53:  arg_bytes = 2;  break; // DestroyWindow(hwnd)
        case 56:  arg_bytes = 12; break; // MoveWindow(hwnd, x, y, w, h, repaint)
        case 57:  arg_bytes = 4;  break; // RegisterClass(lpwc)
        case 66:  arg_bytes = 2;  break; // GetDC(hwnd)
        case 68:  arg_bytes = 4;  break; // ReleaseDC(hwnd, hdc)
        case 72:  arg_bytes = 12; break; // SetRect(lprc, l, t, r, b)
        case 76:  arg_bytes = 8;  break; // PtInRect(lprc, pt)
        case 87:  arg_bytes = 12; break; // DialogBox(hInst, tmpl, hwndParent, dlgProc)
        case 88:  arg_bytes = 4;  break; // EndDialog(hdlg, res)
        case 92:  arg_bytes = 8;  break; // SetDlgItemText(hdlg, id, str)
        case 93:  arg_bytes = 10; break; // GetDlgItemText(hdlg, id, buf, max)
        case 94:  arg_bytes = 8;  break; // SetDlgItemInt(hdlg, id, val, signed)
        case 95:  arg_bytes = 10; break; // GetDlgItemInt(hdlg, id, lpTrans, signed)
        case 107: arg_bytes = 10; break; // DefWindowProc(hwnd, msg, wp, lp)
        case 108: arg_bytes = 10; break; // GetMessage(lpmsg, hwnd, min, max)
        case 109: arg_bytes = 12; break; // PeekMessage(lpmsg, hwnd, min, max, rem)
        case 110: arg_bytes = 10; break; // PostMessage(hwnd, msg, wp, lp)
        case 111: arg_bytes = 10; break; // SendMessage(hwnd, msg, wp, lp)
        case 113: arg_bytes = 4;  break; // TranslateMessage(lpmsg)
        case 114: arg_bytes = 4;  break; // DispatchMessage(lpmsg)
        case 124: arg_bytes = 2;  break; // UpdateWindow(hwnd)
        case 125: arg_bytes = 8;  break; // InvalidateRect(hwnd, lprc, erase)
        case 150: arg_bytes = 6;  break; // LoadMenu(hInst, lpName)
        case 154: arg_bytes = 6;  break; // CheckMenuItem(hMenu, id, flags)
        case 155: arg_bytes = 6;  break; // EnableMenuItem(hMenu, id, flags)
        case 158: arg_bytes = 4;  break; // SetMenu(hwnd, hMenu)
        case 171: arg_bytes = 12; break; // WinHelp(hwnd, file, cmd, data)
        case 173: arg_bytes = 6;  break; // LoadCursor(hInst, lpName)
        case 174: arg_bytes = 6;  break; // LoadIcon(hInst, lpName)
        case 176: arg_bytes = 10; break; // LoadString(hInst, id, buf, max)
        case 177: arg_bytes = 6;  break; // LoadAccelerators(hInst, lpName)
        case 178: arg_bytes = 8;  break; // TranslateAccelerator(hwnd, haccel, lpmsg)
        case 179: arg_bytes = 2;  break; // GetSystemMetrics(idx)
        case 286: arg_bytes = 0;  break; // GetDesktopWindow()
        case 287: arg_bytes = 2;  break; // GetLastActivePopup(hwnd)
        case 420: arg_bytes = 0; is_cdecl = true; break; // wsprintf(buf, fmt, ...)
        default:  arg_bytes = 0;  break;
        }
    } else if (mod == "gdi") {
        switch (ord) {
        case 4:   arg_bytes = 4;  break; // SetROP2(hdc, mode)
        case 19:  arg_bytes = 6;  break; // LineTo(hdc, x, y)
        case 20:  arg_bytes = 6;  break; // MoveTo(hdc, x, y)
        case 31:  arg_bytes = 10; break; // SetPixel(hdc, x, y, cr)
        case 34:  arg_bytes = 20; break; // BitBlt(dst, dx, dy, w, h, src, sx, sy, rop)
        case 45:  arg_bytes = 4;  break; // SelectObject(hdc, h)
        case 52:  arg_bytes = 2;  break; // CreateCompatibleDC(hdc)
        case 61:  arg_bytes = 8;  break; // CreatePen(style, width, cr)
        case 66:  arg_bytes = 4;  break; // CreateSolidBrush(cr)
        case 68:  arg_bytes = 2;  break; // DeleteDC(hdc)
        case 69:  arg_bytes = 2;  break; // DeleteObject(h)
        case 80:  arg_bytes = 4;  break; // GetDeviceCaps(hdc, idx)
        case 87:  arg_bytes = 2;  break; // GetStockObject(idx)
        case 442: arg_bytes = 20; break; // CreateDIBitmap
        case 443: arg_bytes = 28; break; // SetDIBitsToDevice
        default:  arg_bytes = 0;  break;
        }
    } else if (mod == "sound") {
        switch (ord) {
        case 1: case 2: case 9: case 10: arg_bytes = 0; break;
        case 4: arg_bytes = 8; break;  // SetVoiceNote
        case 5: arg_bytes = 10; break; // SetVoiceAccent
        default: arg_bytes = 0; break;
        }
    } else if (mod == "shell") {
        if (ord == 22) arg_bytes = 12; // ShellAbout(hwnd, app, other, icon)
    }
}

} // namespace

bool Win::is_ne16(const char* path) {
    if (!path || !*path) return false;
    const int fd = ::open(path, O_RDONLY);
    if (fd < 0) return false;
    uint8_t dos[64]{};
    const ssize_t n = ::read(fd, dos, sizeof(dos));
    if (n < 64 || dos[0] != 'M' || dos[1] != 'Z') {
        ::close(fd);
        return false;
    }
    const uint32_t ne_off = u32le(dos + 0x3Cu);
    if (ne_off < 64 || ne_off > (1u << 24)) {
        ::close(fd);
        return false;
    }
    uint8_t sig[2]{};
    if (::lseek(fd, static_cast<off_t>(ne_off), SEEK_SET) != static_cast<off_t>(ne_off) ||
        ::read(fd, sig, 2) != 2) {
        ::close(fd);
        return false;
    }
    ::close(fd);
    return sig[0] == 'N' && sig[1] == 'E';
}

uint16_t Win::win16_alloc_seg(uint32_t base, uint32_t limit, bool code) {
    // Win16 uses the full GDT page. Keep the user32 LDT limit.
    if (_win16_next_slot >= (_hw_user32 ? 127u : 512u)) return 0;
    const uint16_t slot = _win16_next_slot;
    const uint16_t dpl = _hw_user32 ? 0x60u : 0u;
    const uint16_t attrib = static_cast<uint16_t>((code ? hw::kSegCode16 : hw::kSegData16) | dpl);
    const uint16_t sel = _hw_vmx_svm ? static_cast<uint16_t>(slot << 3)
                                     : static_cast<uint16_t>((slot << 3) | 7u);
    const uint32_t lim = limit > 0xFFFFu ? 0xFFFFu : limit;
    const uint64_t desc = make_desc16(base, lim, attrib);
    if (_hw_vmx_svm) {
        memcpy(_base + kGdtVa + slot * 8u, &desc, 8u);
    } else if (_hw_user32) {
        if (!_vm.set_ldt(slot, 1u, &desc)) return 0;
    }
    ++_win16_next_slot;
    _win16_segs.push_back({sel, base, lim, attrib});
    return sel;
}

bool Win::win16_lookup_seg(uint16_t sel, abi::x86::VmSeg& out) const {
    const uint16_t masked = sel & 0xFFF8u;
    for (const Win16Seg& s : _win16_segs) {
        if ((s.sel & 0xFFF8u) == masked) {
            out = abi::x86::VmSeg{sel, s.attrib, s.limit, s.base};
            return true;
        }
    }
    return false;
}

uint32_t Win::win16_far_to_va(uint16_t sel, uint16_t off) const {
    const uint16_t masked = sel & 0xFFF8u;
    for (const Win16Seg& s : _win16_segs) {
        if ((s.sel & 0xFFF8u) == masked) return off <= s.limit ? (s.base + off) : 0u;
    }
    return 0;
}

uint16_t Win::win16_emit_thunk(const std::string& mod, uint16_t ord, uint16_t arg_bytes, bool is_cdecl) {
    const std::string key = mod + "#" + std::to_string(ord);
    if (auto it = _win16_thunk_off.find(key); it != _win16_thunk_off.end()) return it->second;
    const uint32_t w16_id = static_cast<uint32_t>(_win16_thunks.size());
    const uint16_t off = static_cast<uint16_t>((w16_id + 1u) * 16u);
    if (off + 16u > 65536u) return 0;
    _win16_thunks.push_back({mod, ord, arg_bytes, is_cdecl});
    _win16_thunk_off[key] = off;

    uint8_t* p = _base + _win16_thunk_va + off;
    memset(p, 0x90, 16u);
    const uint32_t api_id = kApiWin16Base + w16_id;
    // 66 B8 <api_id:u32>   mov eax, api_id (32-bit operand override in 16-bit CS)
    p[0] = 0x66u;
    p[1] = 0xB8u;
    memcpy(p + 2, &api_id, 4u);
    uint8_t pos = 6u;
    pos = static_cast<uint8_t>(pos + emit_trap_bytes(p + pos));
    if (!is_cdecl && arg_bytes > 0) {
        p[pos++] = 0xCAu; // retf imm16
        memcpy(p + pos, &arg_bytes, 2u);
    } else {
        p[pos++] = 0xCBu; // retf
    }
    return off;
}

void Win::win16_invoke_wndproc(abi::x86::VmRegs& regs, uint32_t farproc, uint16_t hwnd, uint16_t msg, uint16_t wp, uint32_t lp, bool preserve_ret) {
    if (_win16_cb_frames.size() >= 64u) return;
    const uint16_t proc_off = static_cast<uint16_t>(farproc & 0xFFFFu);
    const uint16_t proc_sel = static_cast<uint16_t>((farproc >> 16) & 0xFFFFu);
    abi::x86::VmSeg cs_seg{};
    if (!proc_sel || !win16_lookup_seg(proc_sel, cs_seg)) return;
    uint16_t sp = static_cast<uint16_t>(regs.rsp & 0xFFFFu);
    if (sp < 14u) return;

    Win16CbFrame f;
    f.saved_cs = regs.cs;
    f.saved_ss = regs.ss;
    f.saved_ds = regs.ds;
    f.saved_es = regs.es;
    f.saved_rip = static_cast<uint32_t>(regs.rip);
    f.saved_rsp = static_cast<uint32_t>(regs.rsp);
    f.saved_rax = static_cast<uint32_t>(regs.rax);
    f.saved_rdx = static_cast<uint32_t>(regs.rdx);
    f.preserve_ret = preserve_ret;
    _win16_cb_frames.push_back(f);

    const uint32_t ss_base = static_cast<uint32_t>(regs.ss.base);
    auto push16 = [&](uint16_t v) {
        sp = static_cast<uint16_t>(sp - 2u);
        wr16(ss_base + sp, v);
    };
    // Pascal order: hwnd, msg, wParam, lParam(hi, lo), then far return address (cs, ip)
    push16(hwnd);
    push16(msg);
    push16(wp);
    push16(static_cast<uint16_t>((lp >> 16) & 0xFFFFu));
    push16(static_cast<uint16_t>(lp & 0xFFFFu));
    push16(_win16_thunk_sel);
    push16(0x0000u); // callback-return stub at offset 0

    regs.rsp = (regs.rsp & ~0xFFFFull) | sp;
    regs.cs = cs_seg;
    regs.rip = proc_off;
    regs.rflags &= ~hw::kEflagsDf;
    abi::x86::VmSeg ds_seg{};
    if (win16_lookup_seg(_win16_dgroup_sel, ds_seg)) regs.ds = ds_seg;
    regs.rax = (regs.rax & ~0xFFFFull) | _win16_dgroup_sel;
}

bool Win::win16_callback_return(Machine& machine, abi::x86::VmRegs& regs) {
    if (_win16_cb_frames.empty()) {
        machine.stop(Machine::Stop::kPowerOff);
        return false;
    }
    const Win16CbFrame f = _win16_cb_frames.back();
    _win16_cb_frames.pop_back();
    const uint16_t ret_ax = static_cast<uint16_t>(regs.rcx & 0xFFFFu);
    const uint16_t ret_dx = static_cast<uint16_t>(regs.rdx & 0xFFFFu);
    regs.cs = f.saved_cs;
    regs.ss = f.saved_ss;
    regs.ds = f.saved_ds;
    regs.es = f.saved_es;
    regs.rip = f.saved_rip;
    regs.rsp = f.saved_rsp;
    if (f.preserve_ret) {
        regs.rax = f.saved_rax;
        regs.rdx = f.saved_rdx;
    } else {
        regs.rax = (regs.rax & ~0xFFFFull) | ret_ax;
        regs.rdx = (regs.rdx & ~0xFFFFull) | ret_dx;
    }
    return true;
}

bool Win::start_win16(Machine& machine, const char* path, int argc, char* const* argv) {
    _win16 = true;
    const int fd = ::open(_exe_path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < 128 || st.st_size > 16 * 1024 * 1024) {
        ::close(fd);
        return false;
    }
    std::vector<uint8_t> img(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < img.size()) {
        const ssize_t n = ::read(fd, img.data() + got, img.size() - got);
        if (n <= 0) break;
        got += static_cast<size_t>(n);
    }
    ::close(fd);
    img.resize(got);
    if (img.size() < 128u || img[0] != 'M' || img[1] != 'Z') return false;
    const uint32_t ne = u32le(img.data() + 0x3Cu);
    if (ne > img.size() || img.size() - ne < 64u || img[ne] != 'N' || img[ne + 1u] != 'E') return false;

    const uint16_t auto_ds = u16le(img.data() + ne + 0x0Eu);
    const uint16_t stack_sz = u16le(img.data() + ne + 0x12u);
    const uint16_t init_ip = u16le(img.data() + ne + 0x14u);
    const uint16_t init_cs = u16le(img.data() + ne + 0x16u);
    const uint16_t init_sp = u16le(img.data() + ne + 0x18u);
    const uint16_t init_ss = u16le(img.data() + ne + 0x1Au);
    const uint16_t seg_cnt = u16le(img.data() + ne + 0x1Cu);
    const uint16_t mod_cnt = u16le(img.data() + ne + 0x1Eu);
    const uint32_t seg_off = ne + u16le(img.data() + ne + 0x22u);
    const uint32_t res_off = ne + u16le(img.data() + ne + 0x24u);
    const uint32_t mod_off = ne + u16le(img.data() + ne + 0x28u);
    const uint32_t imp_off = ne + u16le(img.data() + ne + 0x2Au);
    const uint16_t shift   = u16le(img.data() + ne + 0x32u);

    if (shift >= 16u || seg_cnt == 0 || seg_off > img.size() || static_cast<uint64_t>(seg_cnt) * 8u > img.size() - seg_off) return false;
    _win16_stack_sz = stack_sz ? stack_sz : 0x2000u;

    // Set up GDT/PD for hardware VT-x/SVM if active
    if (_hw_vmx_svm) {
        auto* gdt = reinterpret_cast<uint64_t*>(_base + kGdtVa);
        gdt[0] = 0;
        gdt[1] = 0x00CF9B000000FFFFull;
        gdt[2] = 0x00CF93000000FFFFull;
        gdt[3] = 0x00008B0000000067ull;
        for (uint32_t i = 0; i < 1024u; ++i) wr32(kPdVa + i * 4u, (i << 22) | 0x87u);
    }

    // Allocate 64 KiB 16-bit thunk code segment and emit callback-return stub at offset 0
    _win16_thunk_va = vm_alloc(0, 65536u, 4096u);
    if (!_win16_thunk_va) return false;
    _win16_thunk_sel = win16_alloc_seg(_win16_thunk_va, 0xFFFFu, true);
    if (!_win16_thunk_sel) return false;
    {
        uint8_t* p = _base + _win16_thunk_va;
        memset(p, 0x90, 16u);
        // 66 89 C1  mov ecx, eax  (preserve AX across trap id load)
        // 66 B8 <kApiWin16CbReturn:u32>
        // <trap>
        p[0] = 0x66u; p[1] = 0x89u; p[2] = 0xC1u;
        p[3] = 0x66u; p[4] = 0xB8u;
        const uint32_t cb_id = kApiWin16CbReturn;
        memcpy(p + 5, &cb_id, 4u);
        (void)emit_trap_bytes(p + 9);
    }
    const uint16_t def_off = win16_emit_thunk("user", 107u, 10u, false);
    _win16_def_wndproc = (static_cast<uint32_t>(_win16_thunk_sel) << 16) | def_off;

    // Parse imported module names
    std::vector<std::string> mod_names;
    mod_names.reserve(mod_cnt);
    for (uint16_t i = 0; i < mod_cnt; ++i) {
        if (mod_off + i * 2u + 2u > img.size()) { mod_names.emplace_back(); continue; }
        const uint16_t no = u16le(img.data() + mod_off + i * 2u);
        if (imp_off + no >= img.size()) { mod_names.emplace_back(); continue; }
        const uint8_t ln = img[imp_off + no];
        if (imp_off + no + 1u + ln > img.size()) { mod_names.emplace_back(); continue; }
        mod_names.push_back(to_lower(std::string(reinterpret_cast<const char*>(img.data() + imp_off + no + 1u), ln)));
    }

    // Allocate & load every NE segment (1-based)
    std::vector<uint16_t> seg_sels(seg_cnt + 1u, 0);
    std::vector<uint32_t> seg_vas(seg_cnt + 1u, 0);
    std::vector<uint32_t> seg_alloc_szs(seg_cnt + 1u, 0);
    std::vector<uint32_t> seg_data_end(seg_cnt + 1u, 0);
    for (uint16_t s = 1; s <= seg_cnt; ++s) {
        const uint8_t* se = img.data() + seg_off + (s - 1u) * 8u;
        const uint16_t sec = u16le(se + 0u);
        const uint32_t fsz = (sec != 0) ? (u16le(se + 2u) ? u16le(se + 2u) : 0x10000u) : 0u;
        const uint16_t sfl = u16le(se + 4u);
        uint32_t msz = u16le(se + 6u);
        if (msz == 0 && (sec != 0 || fsz != 0)) msz = 0x10000u;
        if (msz < fsz) msz = fsz;
        const bool is_data = (sfl & 1u) != 0u;
        uint32_t alloc_sz = (s == auto_ds || s == init_ss) ? 65536u : ((msz + 4095u) & ~4095u);
        if (alloc_sz < 4096u) alloc_sz = 4096u;
        if (alloc_sz > 65536u) alloc_sz = 65536u;
        const uint32_t va = vm_alloc(0, alloc_sz, 4096u);
        if (!va) return false;
        memset(_base + va, 0, alloc_sz);
        const uint64_t foff = static_cast<uint64_t>(sec) << shift;
        if (sec != 0 && fsz > 0 && foff <= img.size() && fsz <= img.size() - foff) {
            memcpy(_base + va, img.data() + foff, fsz);
        }
        const uint16_t sel = win16_alloc_seg(va, alloc_sz - 1u, !is_data);
        if (!sel) return false;
        seg_sels[s] = sel;
        seg_vas[s] = va;
        seg_alloc_szs[s] = alloc_sz;
        seg_data_end[s] = msz;
    }

    // Apply NE per-segment relocations
    for (uint16_t s = 1; s <= seg_cnt; ++s) {
        const uint8_t* se = img.data() + seg_off + (s - 1u) * 8u;
        const uint16_t sec = u16le(se + 0u);
        const uint32_t fsz = (sec != 0) ? (u16le(se + 2u) ? u16le(se + 2u) : 0x10000u) : 0u;
        const uint16_t sfl = u16le(se + 4u);
        if (!(sfl & 0x0100u) || sec == 0) continue;
        const uint64_t ro = (static_cast<uint64_t>(sec) << shift) + fsz;
        if (ro > img.size() || img.size() - ro < 2u) continue;
        const uint16_t rc = u16le(img.data() + ro);
        for (uint16_t r = 0; r < rc; ++r) {
            const uint64_t re = ro + 2u + static_cast<uint64_t>(r) * 8u;
            if (re > img.size() || img.size() - re < 8u) break;
            const uint8_t addr_t = img[re + 0u];
            const uint8_t rel_t  = img[re + 1u];
            const uint16_t off   = u16le(img.data() + re + 2u);
            const uint16_t a     = u16le(img.data() + re + 4u);
            const uint16_t b     = u16le(img.data() + re + 6u);
            const bool additive  = (rel_t & 4u) != 0u;
            const uint8_t rkind  = rel_t & 3u;

            uint16_t tgt_sel = 0, tgt_off = 0;
            if (rkind == 0u) { // INTERNALREF
                if (a >= 1u && a <= seg_cnt) { tgt_sel = seg_sels[a]; tgt_off = b; }
            } else if (rkind == 1u) { // IMPORTORDINAL
                const std::string mname = (a >= 1u && a <= mod_names.size()) ? mod_names[a - 1u] : "";
                if (mname == "kernel" && b == 178u) { // __WINFLAGS constant
                    tgt_sel = 0;
                    tgt_off = 0x0415u; // WF_PMODE | WF_CPU386 | WF_ENHANCED | WF_80x87
                } else {
                    uint16_t ab = 0; bool cd = false;
                    win16_ordinal_abi(mname, b, ab, cd);
                    tgt_sel = _win16_thunk_sel;
                    tgt_off = win16_emit_thunk(mname, b, ab, cd);
                }
            } else if (rkind == 2u) { // IMPORTNAME
                const std::string mname = (a >= 1u && a <= mod_names.size()) ? mod_names[a - 1u] : "";
                tgt_sel = _win16_thunk_sel;
                tgt_off = win16_emit_thunk(mname, b, 0u, false);
            }

            const uint32_t patch_sz = (addr_t == 3u) ? 4u : 2u;
            uint16_t cur = off;
            for (uint32_t guard = 0; guard < 4096u && cur != 0xFFFFu; ++guard) {
                if (static_cast<uint32_t>(cur) + patch_sz > seg_alloc_szs[s]) break;
                const uint32_t patch_va = seg_vas[s] + cur;
                const uint16_t nxt = additive ? 0xFFFFu : rd16(patch_va);
                if (addr_t == 2u) { // SELECTOR
                    wr16(patch_va, additive ? static_cast<uint16_t>(rd16(patch_va) + tgt_sel) : tgt_sel);
                } else if (addr_t == 3u) { // POINTER32 (16:16)
                    wr16(patch_va, additive ? static_cast<uint16_t>(rd16(patch_va) + tgt_off) : tgt_off);
                    wr16(patch_va + 2u, tgt_sel);
                } else if (addr_t == 5u) { // OFFSET16
                    wr16(patch_va, additive ? static_cast<uint16_t>(rd16(patch_va) + tgt_off) : tgt_off);
                }
                if (nxt == cur) break;
                cur = nxt;
            }
        }
    }

    // Build minimal DOS PSP segment for InitTask() BEFORE resources so PSP always gets a selector
    const uint32_t psp_va = vm_alloc(0, 4096u, 4096u);
    if (!psp_va) return false;
    memset(_base + psp_va, 0, 4096u);
    std::string cmd_tail;
    for (int i = 1; i < argc; ++i) {
        if (i > 1) cmd_tail.push_back(' ');
        if (argv[i]) cmd_tail += argv[i];
    }
    if (cmd_tail.size() > 125u) cmd_tail.resize(125u);
    wr8(psp_va + 0x80u, static_cast<uint8_t>(cmd_tail.size()));
    if (!cmd_tail.empty()) memcpy(_base + psp_va + 0x81u, cmd_tail.data(), cmd_tail.size());
    wr8(psp_va + 0x81u + static_cast<uint32_t>(cmd_tail.size()), '\r');
    _win16_psp_sel = win16_alloc_seg(psp_va, 0x0FFFu, false);
    if (!_win16_psp_sel) return false;

    // Parse NE resource table into guest memory (16-bit selectors allocated lazily on LockResource)
    if (res_off + 2u <= img.size() && res_off < ne + u16le(img.data() + ne + 0x26u)) {
        const uint16_t rshift = u16le(img.data() + res_off);
        uint32_t p = res_off + 2u;
        while (rshift < 16u && p + 2u <= img.size()) {
            const uint16_t rt = u16le(img.data() + p);
            if (rt == 0) break;
            if (p + 8u > img.size()) break;
            const uint16_t cnt = u16le(img.data() + p + 2u);
            p += 8u;
            for (uint16_t i = 0; i < cnt && p + 12u <= img.size(); ++i, p += 12u) {
                const uint64_t roff = static_cast<uint64_t>(u16le(img.data() + p + 0u)) << rshift;
                const uint64_t rlen = static_cast<uint64_t>(u16le(img.data() + p + 2u)) << rshift;
                const uint16_t rid  = u16le(img.data() + p + 6u);
                if (rlen == 0 || rlen > (16u << 20) || roff > img.size() || rlen > img.size() - roff) continue;
                const uint32_t alloc_sz = (static_cast<uint32_t>(rlen) + 4095u) & ~4095u;
                const uint32_t rva = vm_alloc(0, alloc_sz, 4096u);
                if (!rva) continue;
                memcpy(_base + rva, img.data() + roff, static_cast<size_t>(rlen));
                Win16Rsrc res;
                res.type_id = (rt & 0x8000u) ? static_cast<uint16_t>(rt & 0x7FFFu) : 0u;
                if (rid & 0x8000u) {
                    res.name_id = static_cast<uint16_t>(rid & 0x7FFFu);
                } else if (res_off + rid < img.size()) {
                    const uint8_t ln = img[res_off + rid];
                    if (res_off + rid + 1u + ln <= img.size())
                        res.name_str = to_lower(std::string(reinterpret_cast<const char*>(img.data() + res_off + rid + 1u), ln));
                }
                res.va = rva;
                res.size = static_cast<uint32_t>(rlen);
                res.sel = 0; // allocated lazily on LockResource
                _win16_rsrcs.push_back(std::move(res));
            }
        }
    }

    if (init_cs < 1u || init_cs > seg_cnt) return false;
    const uint16_t dgroup_idx = (auto_ds >= 1u && auto_ds <= seg_cnt) ? auto_ds : ((init_ss >= 1u && init_ss <= seg_cnt) ? init_ss : 1u);
    _win16_dgroup_sel = seg_sels[dgroup_idx];
    _win16_dgroup_va = seg_vas[dgroup_idx];
    const uint16_t ss_idx = (init_ss >= 1u && init_ss <= seg_cnt) ? init_ss : dgroup_idx;
    const uint16_t start_sp = init_sp ? init_sp : static_cast<uint16_t>((seg_data_end[ss_idx] + _win16_stack_sz + 1u) & ~1u);
    // Win16 DGROUP header (pLocalHeap at +6, pAtomTable at +8, pStackTop at +10, pStackMin at +12, pStackBot at +14)
    wr16(_win16_dgroup_va + 10u, static_cast<uint16_t>(seg_data_end[ss_idx]));
    wr16(_win16_dgroup_va + 12u, start_sp);
    wr16(_win16_dgroup_va + 14u, start_sp);

    const size_t slash = _exe_path.find_last_of('/');
    const std::string exe_base = slash == std::string::npos ? _exe_path : _exe_path.substr(slash + 1u);
    _gl_title = exe_base;

    // Initial 16-bit protected-mode CPU state
    abi::x86::VmRegs r{};
    r.rip = init_ip;
    r.rsp = start_sp;
    r.rdi = _win16_dgroup_sel; // hInstance
    r.rsi = 0u;                // hPrevInstance
    r.rcx = _win16_stack_sz;
    r.rdx = 1u;                // SW_SHOWNORMAL
    r.rflags = _hw_vmx_svm ? hw::kEflagsFixed : (hw::kEflagsFixed | hw::kEflagsIf);
    r.cr0 = hw::kCr0Pe | hw::kCr0Et | hw::kCr0Ne;
    if (_hw_vmx_svm) {
        r.cr0 |= hw::kCr0Pg;
        r.cr3 = kPdVa;
        r.cr4 = hw::kCr4Pse | hw::kCr4Osfxsr | hw::kCr4Osxmmexcpt;
        r.tr = {0x18u, hw::kSegTss32, 0x0067u, 0};
        r.ldtr = {0, hw::kSegLdt, 0xFFFFu, 0};
        r.gdtr = {0, 0, 0x0FFFu, kGdtVa};
    } else if (!_hw_user32) {
        r.cr4 = hw::kCr4Osfxsr | hw::kCr4Osxmmexcpt;
    }
    (void)win16_lookup_seg(seg_sels[init_cs], r.cs);
    (void)win16_lookup_seg(seg_sels[ss_idx], r.ss);
    (void)win16_lookup_seg(_win16_dgroup_sel, r.ds);
    (void)win16_lookup_seg(_win16_psp_sel, r.es);
    r.fs = r.ds;
    r.gs = r.ds;

    _threads.clear();
    GuestThread main_t;
    main_t.tid = 1001u;
    main_t.regs = r;
    main_t.alive = true;
    _threads.push_back(std::move(main_t));
    _cur_thread = 0;

    if (_allow_window && Window::possible(_vm.ring())) {
        _window = std::make_unique<Window>(_vm.ring(), exe_base.c_str());
    }
    if (_trace) {
        fprintf(stderr, "vrtl[win16]: loaded %s CS:IP=%04x:%04x SS:SP=%04x:%04x DS=%04x segs=%u rsrcs=%zu\n",
                path, r.cs.selector, init_ip, r.ss.selector, start_sp, r.ds.selector, seg_cnt, _win16_rsrcs.size());
    }
    return machine.cpu(0).set_regs(r);
}

bool Win::win16_dispatch(Machine& machine, abi::x86::VmRegs& regs, uint32_t w16_id) {
    if (w16_id >= _win16_thunks.size()) {
        fprintf(stderr, "vrtl[win16]: invalid thunk id %u\n", w16_id);
        machine.stop(Machine::Stop::kError);
        return false;
    }
    const Win16Thunk& tk = _win16_thunks[w16_id];
    const uint32_t sp_va = static_cast<uint32_t>(regs.ss.base) + (static_cast<uint32_t>(regs.rsp) & 0xFFFFu) + 4u;
    W16Args a{*this, sp_va + tk.arg_bytes};

    if (_trace >= 2u) {
        fprintf(stderr, "vrtl[win16]: %s#%u (args=%uB) SP=%04x\n",
                tk.mod.c_str(), tk.ord, tk.arg_bytes, static_cast<uint32_t>(regs.rsp & 0xFFFFu));
    }

    bool custom_regs = false;
    uint32_t ret = 0;
    const size_t cb_before = _win16_cb_frames.size();

    auto set_ret = [&](uint32_t v) {
        regs.rax = (regs.rax & ~0xFFFFull) | (v & 0xFFFFu);
        regs.rdx = (regs.rdx & ~0xFFFFull) | ((v >> 16) & 0xFFFFu);
    };

    if (tk.mod == "kernel") {
        switch (tk.ord) {
        case 19: ret = 0u; break; // GlobalUnlock
        case 30: ret = 0u; break; // WaitEvent
        case 60: { // FindResource(hInst, lpName, lpType)
            (void)a.u16();
            uint16_t nsel = 0, noff = 0, tsel = 0, toff = 0;
            a.far_raw(nsel, noff);
            a.far_raw(tsel, toff);
            const uint16_t tid = tsel ? 0u : toff;
            const uint16_t nid = nsel ? 0u : noff;
            const std::string nstr = nsel ? to_lower(read_cstr(win16_far_to_va(nsel, noff), 128u)) : "";
            for (size_t i = 0; i < _win16_rsrcs.size(); ++i) {
                const Win16Rsrc& r = _win16_rsrcs[i];
                if (tid && r.type_id != tid) continue;
                if (nid ? (r.name_id == nid) : (!nstr.empty() && r.name_str == nstr)) {
                    ret = static_cast<uint32_t>(i + 1u);
                    break;
                }
            }
            break;
        }
        case 61: { // LoadResource(hInst, hRsrc)
            (void)a.u16();
            ret = a.u16();
            break;
        }
        case 62: { // LockResource(hRes) -> FAR* (sel:0)
            const uint16_t hr = a.u16();
            if (hr >= 1u && hr <= _win16_rsrcs.size()) {
                Win16Rsrc& res = _win16_rsrcs[hr - 1u];
                if (!res.sel && res.size)
                    res.sel = win16_alloc_seg(res.va, res.size > 0xFFFFu ? 0xFFFFu : (res.size - 1u), false);
                ret = static_cast<uint32_t>(res.sel) << 16;
            }
            break;
        }
        case 88: { // lstrcpy(dst, src)
            uint16_t dsel = 0, doff = 0;
            a.far_raw(dsel, doff);
            const uint32_t dst_va = win16_far_to_va(dsel, doff);
            const uint32_t src_va = a.far_va();
            if (dst_va && src_va) {
                const std::string s = read_cstr(src_va, 4096u);
                write_cstr(dst_va, static_cast<uint32_t>(s.size() + 1u), s);
            }
            ret = (static_cast<uint32_t>(dsel) << 16) | doff;
            break;
        }
        case 91: { // InitTask()
            custom_regs = true;
            regs.rax = (regs.rax & ~0xFFFFull) | 1u;
            regs.rcx = (regs.rcx & ~0xFFFFull) | _win16_stack_sz;
            regs.rdx = (regs.rdx & ~0xFFFFull) | 1u; // SW_SHOWNORMAL
            regs.rbx = (regs.rbx & ~0xFFFFull) | 0x81u; // command tail in PSP
            regs.rsi = 0u; // hPrevInstance
            regs.rdi = (regs.rdi & ~0xFFFFull) | _win16_dgroup_sel; // hInstance
            (void)win16_lookup_seg(_win16_psp_sel, regs.es);
            break;
        }
        case 102: { // DOS3Call()
            custom_regs = true;
            const uint8_t ah = static_cast<uint8_t>((regs.rax >> 8) & 0xFFu);
            if (ah == 0x30u) { // Get DOS version -> 6.22
                regs.rax = (regs.rax & ~0xFFFFull) | 0x1606u;
                regs.rbx = 0;
                regs.rcx = 0;
            } else if (ah == 0x4Cu) { // Exit process
                _exit_code = static_cast<int>(regs.rax & 0xFFu);
                machine.stop(Machine::Stop::kPowerOff);
                return false;
            } else if (ah == 0x2Cu) { // Get system time
                const uint32_t ms = tick_ms();
                regs.rcx = ((ms / 3600000u % 24u) << 8) | (ms / 60000u % 60u);
                regs.rdx = ((ms / 1000u % 60u) << 8) | (ms / 10u % 100u);
            } else {
                regs.rflags &= ~1ull; // CF=0
            }
            break;
        }
        case 127: { // GetPrivateProfileInt(app, key, def, file)
            const std::string app = to_lower(read_cstr(a.far_va(), 128u));
            const std::string key = to_lower(read_cstr(a.far_va(), 128u));
            const int16_t def_val = a.s16();
            const std::string fn  = to_lower(read_cstr(a.far_va(), 128u));
            auto it = _win16_ini.find(fn + "|" + app + "|" + key);
            ret = (it != _win16_ini.end()) ? static_cast<uint16_t>(strtol(it->second.c_str(), nullptr, 10))
                                           : static_cast<uint16_t>(def_val);
            break;
        }
        case 128: { // GetPrivateProfileString(app, key, def, buf, sz, file)
            const std::string app = to_lower(read_cstr(a.far_va(), 128u));
            const std::string key = to_lower(read_cstr(a.far_va(), 128u));
            const std::string def_s = read_cstr(a.far_va(), 256u);
            const uint32_t buf_va = a.far_va();
            const uint16_t cap = a.u16();
            const std::string fn = to_lower(read_cstr(a.far_va(), 128u));
            auto it = _win16_ini.find(fn + "|" + app + "|" + key);
            const std::string& val = (it != _win16_ini.end()) ? it->second : def_s;
            ret = (buf_va && cap) ? write_cstr(buf_va, cap, val) : 0u;
            break;
        }
        case 129: { // WritePrivateProfileString(app, key, str, file)
            const std::string app = to_lower(read_cstr(a.far_va(), 128u));
            const std::string key = to_lower(read_cstr(a.far_va(), 128u));
            const uint32_t str_va = a.far_va();
            const std::string fn  = to_lower(read_cstr(a.far_va(), 128u));
            if (str_va) _win16_ini[fn + "|" + app + "|" + key] = read_cstr(str_va, 256u);
            ret = 1u;
            break;
        }
        default: break;
        }
    } else if (tk.mod == "gdi") {
        switch (tk.ord) {
        case 4: { // SetROP2(hdc, mode)
            HandleObj* dc = get_handle(a.u16(), HandleKind::kDc);
            const uint16_t mode = a.u16();
            ret = dc ? dc->rop2 : 13u;
            if (dc) dc->rop2 = mode;
            break;
        }
        case 19: { // LineTo(hdc, x, y)
            HandleObj* dc = get_handle(a.u16(), HandleKind::kDc);
            const int32_t x1 = a.s16(), y1 = a.s16();
            if (dc) {
                int32_t x0 = dc->cur_x, y0 = dc->cur_y;
                dc->cur_x = x1; dc->cur_y = y1;
                uint32_t cr = 0u;
                const uint32_t ph = w16_stock_to_w32(static_cast<uint16_t>(dc->pen_h));
                if ((ph & 0xFFFFFF00u) == 0x80000000u) {
                    if ((ph & 0xFFu) == 8u) { ret = 1u; break; }
                    if ((ph & 0xFFu) == 6u) cr = 0x00FFFFFFu;
                } else if (HandleObj* po = get_handle(ph, HandleKind::kPen)) {
                    cr = po->aux0;
                }
                uint32_t argb = 0xFF000000u | ((cr & 0xFFu) << 16) | (cr & 0xFF00u) | ((cr >> 16) & 0xFFu);
                if (dc->rop2 == 1u /* R2_BLACK */) argb = 0xFF000000u;
                else if (dc->rop2 == 16u /* R2_WHITE */) argb = 0xFFFFFFFFu;
                const int32_t dx = x1 > x0 ? (x1 - x0) : (x0 - x1);
                const int32_t dy = y1 > y0 ? (y1 - y0) : (y0 - y1);
                const int32_t sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
                int32_t err = dx - dy;
                for (int32_t s = 0; s < dx + dy && s < 4096; ++s) {
                    if (x0 >= 0 && y0 >= 0 && x0 < static_cast<int32_t>(_pic.width) && y0 < static_cast<int32_t>(_pic.height)) {
                        uint32_t& dst_px = _pic.pixels[static_cast<size_t>(y0) * _pic.width + static_cast<size_t>(x0)];
                        if (dc->rop2 == 6u /* R2_NOT */) dst_px = 0xFF000000u | (~dst_px & 0x00FFFFFFu);
                        else if (dc->rop2 == 7u /* R2_XORPEN */) dst_px = 0xFF000000u | ((dst_px ^ argb) & 0x00FFFFFFu);
                        else dst_px = argb;
                    }
                    if (x0 == x1 && y0 == y1) break;
                    const int32_t e2 = 2 * err;
                    if (e2 > -dy) { err -= dy; x0 += sx; }
                    if (e2 < dx)  { err += dx; y0 += sy; }
                }
            }
            ret = 1u;
            break;
        }
        case 20: { // MoveTo(hdc, x, y) -> DWORD (y<<16 | x)
            HandleObj* dc = get_handle(a.u16(), HandleKind::kDc);
            const int16_t nx = a.s16(), ny = a.s16();
            if (dc) {
                ret = (static_cast<uint32_t>(static_cast<uint16_t>(dc->cur_y)) << 16) | static_cast<uint16_t>(dc->cur_x);
                dc->cur_x = nx; dc->cur_y = ny;
            }
            break;
        }
        case 31: { // SetPixel(hdc, x, y, cr)
            (void)a.u16();
            const int32_t x = a.s16(), y = a.s16();
            const uint32_t cr = a.u32();
            if (x >= 0 && y >= 0 && x < static_cast<int32_t>(_pic.width) && y < static_cast<int32_t>(_pic.height)) {
                _pic.pixels[static_cast<size_t>(y) * _pic.width + static_cast<size_t>(x)] =
                    0xFF000000u | ((cr & 0xFFu) << 16) | (cr & 0xFF00u) | ((cr >> 16) & 0xFFu);
            }
            ret = cr;
            break;
        }
        case 34: { // BitBlt(dst, dx, dy, w, h, src, sx, sy, rop)
            const uint32_t ddc_h = a.u16();
            const int32_t dx = a.s16(), dy = a.s16(), w = a.s16(), h = a.s16();
            const uint32_t sdc_h = a.u16();
            const int32_t sx = a.s16(), sy = a.s16();
            const uint32_t rop = a.u32();
            HandleObj* ddc = get_handle(ddc_h, HandleKind::kDc);
            HandleObj* sdc = get_handle(sdc_h, HandleKind::kDc);
            HandleObj* sbmp = (sdc && sdc->aux1) ? get_handle(sdc->aux1, HandleKind::kBitmap) : nullptr;
            HandleObj* dbmp = (ddc && ddc->aux1) ? get_handle(ddc->aux1, HandleKind::kBitmap) : nullptr;
            if (sbmp && sbmp->dib && !dbmp && w > 0 && h > 0) {
                present_gdi_bitmap(*sbmp->dib, dx, dy, w, h, sx, sy, rop,
                                   ddc ? ddc->text_color : 0u, ddc ? ddc->bk_color : 0x00FFFFFFu);
            } else if (sbmp && sbmp->dib && dbmp && dbmp->dib && w > 0 && h > 0) {
                const GdiBitmap& s = *sbmp->dib;
                GdiBitmap& d = *dbmp->dib;
                const uint8_t* sp = gptr(s.bits_va, s.pitch * s.height);
                uint8_t* dp = gptr(d.bits_va, d.pitch * d.height);
                if (sp && dp && d.bpp == 32u) {
                    for (int32_t y = 0; y < h; ++y) {
                        const int32_t syy = sy + y, dyy = dy + y;
                        if (syy < 0 || syy >= static_cast<int32_t>(s.height) || dyy < 0 || dyy >= static_cast<int32_t>(d.height)) continue;
                        const uint32_t sr = s.top_down ? static_cast<uint32_t>(syy) : (s.height - 1u - static_cast<uint32_t>(syy));
                        const uint32_t dr = d.top_down ? static_cast<uint32_t>(dyy) : (d.height - 1u - static_cast<uint32_t>(dyy));
                        const uint8_t* srow = sp + sr * s.pitch;
                        uint8_t* drow = dp + dr * d.pitch;
                        for (int32_t x = 0; x < w; ++x) {
                            const int32_t sxx = sx + x, dxx = dx + x;
                            if (sxx < 0 || sxx >= static_cast<int32_t>(s.width) || dxx < 0 || dxx >= static_cast<int32_t>(d.width)) continue;
                            const uint32_t rgb = (s.bpp == 8u) ? s.palette[srow[sxx]] : 0u;
                            const uint32_t px = 0xFF000000u | rgb;
                            memcpy(drow + dxx * 4u, &px, 4u);
                        }
                    }
                }
            }
            ret = 1u;
            break;
        }
        case 45: { // SelectObject(hdc, hobj)
            HandleObj* dc = get_handle(a.u16(), HandleKind::kDc);
            const uint16_t raw_h = a.u16();
            const uint32_t h = w16_stock_to_w32(raw_h);
            if (!dc) { ret = 0; break; }
            if ((h & 0xFFFFFF00u) == 0x80000000u) {
                const uint32_t sid = h & 0xFFu;
                if (sid <= 5u) { ret = w32_stock_to_w16(dc->brush_h); dc->brush_h = h; }
                else if (sid >= 6u && sid <= 8u) { ret = w32_stock_to_w16(dc->pen_h); dc->pen_h = h; }
                else { ret = w32_stock_to_w16(dc->font_h); dc->font_h = h; }
            } else if (HandleObj* obj = get_handle(h)) {
                if (obj->kind == HandleKind::kBitmap) { ret = static_cast<uint16_t>(dc->aux1); dc->aux1 = h; }
                else if (obj->kind == HandleKind::kBrush) { ret = w32_stock_to_w16(dc->brush_h); dc->brush_h = h; }
                else if (obj->kind == HandleKind::kPen) { ret = w32_stock_to_w16(dc->pen_h); dc->pen_h = h; }
                else if (obj->kind == HandleKind::kFont) { ret = w32_stock_to_w16(dc->font_h); dc->font_h = h; }
            }
            break;
        }
        case 52: { // CreateCompatibleDC(hdc)
            (void)a.u16();
            HandleObj o; o.kind = HandleKind::kDc;
            ret = alloc_handle(std::move(o));
            break;
        }
        case 61: { // CreatePen(style, width, cr)
            const uint16_t style = a.u16(), width = a.u16();
            const uint32_t cr = a.u32();
            HandleObj o; o.kind = HandleKind::kPen; o.aux0 = cr; o.aux1 = style; o.aux2 = width;
            ret = alloc_handle(std::move(o));
            break;
        }
        case 66: { // CreateSolidBrush(cr)
            HandleObj o; o.kind = HandleKind::kBrush; o.aux0 = a.u32();
            ret = alloc_handle(std::move(o));
            break;
        }
        case 68: ret = close_handle(a.u16()) ? 1u : 0u; break; // DeleteDC
        case 69: { // DeleteObject
            const uint16_t h = a.u16();
            ret = ((h & 0xFF00u) == 0x8000u) ? 1u : (close_handle(h) ? 1u : 0u);
            break;
        }
        case 80: { // GetDeviceCaps(hdc, idx)
            (void)a.u16();
            switch (a.u16()) {
            case 2:  ret = 2u; break;      // DT_RASDISPLAY
            case 8:  ret = 640u; break;    // HORZRES
            case 10: ret = 480u; break;    // VERTRES
            case 12: ret = 32u; break;     // BITSPIXEL
            case 14: ret = 1u; break;      // PLANES
            case 24: ret = 256u; break;    // NUMCOLORS (>2 -> color bitmaps!)
            case 88: case 90: ret = 96u; break;
            default: ret = 0u; break;
            }
            break;
        }
        case 87: { // GetStockObject(idx)
            ret = 0x8000u | (a.u16() & 0xFFu);
            break;
        }
        case 442: { // CreateDIBitmap(hdc, lpbmih, fdwInit, lpbInit, lpbmi, fuUsage)
            (void)a.u16();
            const uint32_t bmih_va = a.far_va();
            const uint32_t fdw_init = a.u32();
            const uint32_t bits_va = a.far_va();
            const uint32_t bmi_va = a.far_va();
            (void)a.u16();
            const uint32_t hdr_va = bmi_va ? bmi_va : bmih_va;
            if (hdr_va && gptr(hdr_va, 40u)) {
                const uint32_t bih_sz = rd32(hdr_va);
                const int32_t bw = static_cast<int32_t>(rd32(hdr_va + 4u));
                const int32_t bh = static_cast<int32_t>(rd32(hdr_va + 8u));
                const uint16_t bpp = rd16(hdr_va + 14u);
                const uint32_t clr_used = rd32(hdr_va + 32u);
                const int64_t ah64 = bh < 0 ? -static_cast<int64_t>(bh) : static_cast<int64_t>(bh);
                if (bih_sz >= 40u && bih_sz <= 124u && bw > 0 && bw <= 4096 && ah64 > 0 && ah64 <= 4096 &&
                    (bpp == 1u || bpp == 4u || bpp == 8u || bpp == 16u || bpp == 24u || bpp == 32u)) {
                    const uint32_t ah = static_cast<uint32_t>(ah64);
                    const uint64_t spitch = ((static_cast<uint64_t>(bw) * bpp + 31u) / 32u) * 4u;
                    const uint32_t max_pal = (bpp <= 8u) ? (1u << bpp) : 0u;
                    const uint32_t n_pal = (bpp <= 8u) ? (clr_used ? (clr_used < max_pal ? clr_used : max_pal) : max_pal)
                                                       : (clr_used < 256u ? clr_used : 256u);
                    const uint64_t hdr_total = static_cast<uint64_t>(bih_sz) + static_cast<uint64_t>(n_pal) * 4u;
                    const uint64_t bits_total = spitch * ah;
                    if (hdr_total <= 65536u && bits_total <= (16u << 20)) {
                        std::vector<uint8_t> tmp(static_cast<size_t>(hdr_total + bits_total), 0u);
                        if (const uint8_t* hp = gptr(hdr_va, static_cast<uint32_t>(hdr_total))) memcpy(tmp.data(), hp, static_cast<size_t>(hdr_total));
                        if ((fdw_init & 4u /* CBM_INIT */) && bits_va && bits_va < _arena_size) {
                            const uint64_t avail = _arena_size - bits_va;
                            const uint32_t cn = static_cast<uint32_t>(bits_total < avail ? bits_total : avail);
                            if (const uint8_t* bp = gptr(bits_va, cn)) memcpy(tmp.data() + hdr_total, bp, cn);
                        }
                        ret = create_bitmap_from_dib(tmp.data(), tmp.size(), 0u, static_cast<uint32_t>(hdr_total));
                    }
                }
            }
            break;
        }
        case 443: { // SetDIBitsToDevice(hdc, dx, dy, w, h, sx, sy, uStart, cScans, lpvBits, lpbmi, fuUsage)
            (void)a.u16();
            const int32_t dx = a.s16(), dy = a.s16(), w = a.s16(), h = a.s16();
            const int32_t sx = a.s16(), sy = a.s16();
            (void)a.u16(); // uStart
            const uint16_t cscans = a.u16();
            const uint32_t bits_va = a.far_va();
            const uint32_t bmi_va = a.far_va();
            (void)a.u16();
            if (w > 0 && h > 0 && bits_va && bmi_va && gptr(bmi_va, 40u)) {
                const uint32_t bih_sz = rd32(bmi_va);
                const int32_t bw = static_cast<int32_t>(rd32(bmi_va + 4u));
                const uint16_t bpp = rd16(bmi_va + 14u);
                const uint32_t clr_used = rd32(bmi_va + 32u);
                if (bih_sz >= 40u && bih_sz <= 124u && bw > 0 && bw <= 4096 &&
                    (bpp == 1u || bpp == 4u || bpp == 8u || bpp == 24u)) {
                    const uint32_t max_pal = (bpp <= 8u) ? (1u << bpp) : 0u;
                    const uint32_t n_pal = (bpp <= 8u) ? (clr_used ? (clr_used < max_pal ? clr_used : max_pal) : max_pal) : 0u;
                    const uint64_t pal_off = static_cast<uint64_t>(bmi_va) + bih_sz;
                    uint32_t pal32[256]{};
                    for (uint32_t i = 0; i < n_pal && i < 256u; ++i) {
                        const uint64_t pe_va = pal_off + static_cast<uint64_t>(i) * 4u;
                        if (pe_va <= 0xFFFFFFFBu) {
                            if (const uint8_t* pe = gptr(static_cast<uint32_t>(pe_va), 4u)) {
                                pal32[i] = 0xFF000000u | (uint32_t{pe[2]} << 16) | (uint32_t{pe[1]} << 8) | pe[0];
                            }
                        }
                    }
                    const uint64_t spitch = ((static_cast<uint64_t>(bw) * bpp + 31u) / 32u) * 4u;
                    const uint32_t rows = cscans ? cscans : static_cast<uint32_t>(h);
                    const uint64_t total_bits = spitch * rows;
                    ensure_pic(static_cast<uint32_t>(dx + w > 200 ? dx + w : 200),
                               static_cast<uint32_t>(dy + h > 200 ? dy + h : 200));
                    if (total_bits <= _arena_size && total_bits <= 0xFFFFF000ull) {
                        if (const uint8_t* bp = gptr(bits_va, static_cast<uint32_t>(total_bits))) {
                            for (int32_t y = 0; y < h; ++y) {
                                const int32_t dyy = dy + y;
                                const int32_t srow_idx = static_cast<int32_t>(rows) - 1 - (sy + y);
                                if (dyy < 0 || dyy >= static_cast<int32_t>(_pic.height) || srow_idx < 0 || srow_idx >= static_cast<int32_t>(rows)) continue;
                                const uint8_t* srow = bp + static_cast<size_t>(srow_idx) * static_cast<size_t>(spitch);
                                uint32_t* drow = _pic.pixels.data() + static_cast<size_t>(dyy) * _pic.width;
                                for (int32_t x = 0; x < w; ++x) {
                                    const int32_t dxx = dx + x, sxx = sx + x;
                                    if (dxx < 0 || dxx >= static_cast<int32_t>(_pic.width) || sxx < 0 || sxx >= bw) continue;
                                    uint32_t px = 0xFF000000u;
                                    if (bpp == 4u) {
                                        const uint8_t bv = srow[sxx >> 1];
                                        px = pal32[(sxx & 1) ? (bv & 0x0Fu) : (bv >> 4)];
                                    } else if (bpp == 1u) {
                                        const uint8_t bit = (srow[sxx >> 3] >> (7 - (sxx & 7))) & 1u;
                                        px = pal32[bit];
                                    } else if (bpp == 8u) {
                                        px = pal32[srow[sxx]];
                                    } else if (bpp == 24u) {
                                        px = 0xFF000000u | (uint32_t{srow[sxx * 3 + 2]} << 16) | (uint32_t{srow[sxx * 3 + 1]} << 8) | srow[sxx * 3];
                                    }
                                    drow[dxx] = px;
                                }
                            }
                            if (_allow_window && _window && dy + h > 0 && _paint_depth == 0u)
                                _window->show(_pic, false, static_cast<uint32_t>(dy < 0 ? 0 : dy), static_cast<uint32_t>(dy + h));
                        }
                    }
                }
            }
            ret = cscans;
            break;
        }
        default: break;
        }
    } else if (tk.mod == "user") {
        switch (tk.ord) {
        case 1: { // MessageBox(hwnd, txt, cap, type)
            (void)a.u16();
            const std::string txt = read_cstr(a.far_va(), 512u);
            const std::string cap = read_cstr(a.far_va(), 128u);
            const uint16_t type = a.u16();
            fprintf(stderr, "vrtl[win16:MsgBox] [%s]: %s\n", cap.c_str(), txt.c_str());
            ret = ((type & 0x0Fu) == 3u || (type & 0x0Fu) == 4u) ? 6u : 1u;
            break;
        }
        case 5:  ret = 1u; break; // InitApp(hInst)
        case 6:  { // PostQuitMessage(code)
            _exit_code = a.s16();
            _quit_posted = true;
            WinMsg m; m.msg = 0x0012u; m.wparam = static_cast<uint32_t>(_exit_code);
            push_msg(m);
            break;
        }
        case 10: { // SetTimer(hwnd, id, elapse, proc)
            const uint16_t hwnd = a.u16(), id = a.u16(), ms = a.u16();
            const uint32_t proc = a.u32();
            const uint32_t interval = ms < 10u ? 10u : ms;
            const uint32_t now = tick_ms();
            for (WinTimer& t : _timers) {
                if (t.hwnd == hwnd && t.id == id) {
                    t.interval_ms = interval; t.next_fire_ms = now + interval; t.timer_proc = proc;
                    ret = id ? id : 1u;
                    goto done_dispatch;
                }
            }
            _timers.push_back({hwnd, id ? id : 1u, interval, now + interval, proc});
            ret = id ? id : 1u;
            break;
        }
        case 12: { // KillTimer(hwnd, id)
            const uint16_t hwnd = a.u16(), id = a.u16();
            for (size_t i = 0; i < _timers.size(); ++i) {
                if (_timers[i].hwnd == hwnd && _timers[i].id == id) { _timers.erase(_timers.begin() + static_cast<ptrdiff_t>(i)); break; }
            }
            ret = 1u;
            break;
        }
        case 15: ret = tick_ms(); break; // GetTickCount()
        case 18: { const uint16_t prev = _win16_capture_hwnd; _win16_capture_hwnd = a.u16(); ret = prev; break; }
        case 19: _win16_capture_hwnd = 0; ret = 1u; break;
        case 28: ret = 1u; break; // ClientToScreen(hwnd, lppt) -> client == screen (0,0)
        case 31: ret = 0u; break; // IsIconic(hwnd)
        case 39: { // BeginPaint(hwnd, lpps)
            ++_paint_depth;
            const uint16_t hwnd = a.u16();
            const uint32_t ps_va = a.far_va();
            int32_t w = 200, h = 200;
            uint32_t cls_brush = 0;
            if (HandleObj* wo = get_handle(hwnd, HandleKind::kWindow); wo && wo->wnd) {
                w = wo->wnd->w > 0 ? wo->wnd->w : 200;
                h = wo->wnd->h > 0 ? wo->wnd->h : 200;
                if (auto cit = _classes.find(wo->wnd->class_name); cit != _classes.end()) cls_brush = cit->second.hbrush;
            }
            ensure_pic(static_cast<uint32_t>(w), static_cast<uint32_t>(h));
            if (cls_brush && _pic.width && _pic.height) {
                bool is_null = false;
                const uint32_t cr = resolve_brush_colorref(w16_stock_to_w32(static_cast<uint16_t>(cls_brush)), is_null);
                if (!is_null) {
                    const uint32_t argb = 0xFF000000u | ((cr & 0xFFu) << 16) | (cr & 0xFF00u) | ((cr >> 16) & 0xFFu);
                    const int32_t fw = w < static_cast<int32_t>(_pic.width) ? w : static_cast<int32_t>(_pic.width);
                    const int32_t fh = h < static_cast<int32_t>(_pic.height) ? h : static_cast<int32_t>(_pic.height);
                    for (int32_t y = 0; y < fh; ++y) {
                        uint32_t* row = _pic.pixels.data() + static_cast<size_t>(y) * _pic.width;
                        for (int32_t x = 0; x < fw; ++x) row[x] = argb;
                    }
                }
            }
            HandleObj o; o.kind = HandleKind::kDc; o.aux0 = hwnd;
            const uint16_t hdc = static_cast<uint16_t>(alloc_handle(std::move(o)));
            if (ps_va && gptr(ps_va, 32u)) {
                memset(gptr(ps_va, 32u), 0, 32u);
                wr16(ps_va + 0u, hdc);
                wr16(ps_va + 2u, 1u); // fErase
                wr16(ps_va + 4u, 0u);
                wr16(ps_va + 6u, 0u);
                wr16(ps_va + 8u, static_cast<uint16_t>(w));
                wr16(ps_va + 10u, static_cast<uint16_t>(h));
            }
            ret = hdc;
            break;
        }
        case 40: { // EndPaint(hwnd, lpps)
            if (_paint_depth > 0u) --_paint_depth;
            (void)a.u16();
            const uint32_t ps_va = a.far_va();
            if (ps_va && gptr(ps_va, 2u)) (void)close_handle(rd16(ps_va));
            if (_allow_window && _pic.width && _pic.height) {
                if (!_window && Window::possible(_vm.ring()))
                    _window = std::make_unique<Window>(_vm.ring(), _gl_title.empty() ? "Win16" : _gl_title.c_str());
                if (_window) _window->show(_pic, false, 0u, ~0u);
            }
            ret = 1u;
            break;
        }
        case 41: { // CreateWindow(cls, title, style, x, y, w, h, parent, menu, inst, param)
            const std::string cls = to_lower(read_cstr(a.far_va(), 128u));
            const std::string title = read_cstr(a.far_va(), 256u);
            const uint32_t style = a.u32();
            const int16_t rx = a.s16(), ry = a.s16(), rw = a.s16(), rh = a.s16();
            const uint16_t parent = a.u16(), menu = a.u16(), hinst = a.u16();
            (void)a.u32(); // param
            auto w = std::make_unique<WinWnd>();
            w->class_name = cls;
            w->title = title;
            w->style = style;
            w->x = (rx == static_cast<int16_t>(0x8000)) ? 0 : rx;
            w->y = (ry == static_cast<int16_t>(0x8000)) ? 0 : ry;
            w->w = (rw == static_cast<int16_t>(0x8000) || rw <= 0) ? 240 : rw;
            w->h = (rh == static_cast<int16_t>(0x8000) || rh <= 0) ? 260 : rh;
            w->parent = parent;
            w->ctrl_id = menu;
            w->hinstance = hinst;
            w->visible = (style & 0x10000000u) != 0u;
            auto cit = _classes.find(cls);
            w->wndproc = (cit != _classes.end() && cit->second.wndproc) ? cit->second.wndproc : _win16_def_wndproc;
            const uint32_t wp = w->wndproc;
            ensure_pic(static_cast<uint32_t>(w->w), static_cast<uint32_t>(w->h));
            HandleObj ho; ho.kind = HandleKind::kWindow; ho.wnd = std::move(w);
            const uint16_t hwnd = static_cast<uint16_t>(alloc_handle(std::move(ho)));
            if (!_main_hwnd) { _main_hwnd = hwnd; _active_hwnd = hwnd; }
            ret = hwnd;
            if (wp && wp != _win16_def_wndproc) {
                set_ret(hwnd);
                win16_invoke_wndproc(regs, wp, hwnd, 0x0001u /* WM_CREATE */, 0u, 0u, true);
            }
            break;
        }
        case 42: { // ShowWindow(hwnd, cmd)
            const uint16_t hwnd = a.u16(), cmd = a.u16();
            if (HandleObj* wo = get_handle(hwnd, HandleKind::kWindow); wo && wo->wnd) {
                wo->wnd->visible = (cmd != 0u);
                if (wo->wnd->visible) {
                    WinMsg pm; pm.hwnd = hwnd; pm.msg = 0x000Fu /* WM_PAINT */;
                    push_msg(pm);
                }
            }
            ret = 1u;
            break;
        }
        case 45: ret = 1u; break; // BringWindowToTop
        case 50: ret = 0u; break; // FindWindow -> 0 (not already running!)
        case 53: { // DestroyWindow
            const uint16_t hwnd = a.u16();
            if (HandleObj* wo = get_handle(hwnd, HandleKind::kWindow); wo && wo->wnd && wo->wnd->wndproc) {
                set_ret(1u);
                win16_invoke_wndproc(regs, wo->wnd->wndproc, hwnd, 0x0002u /* WM_DESTROY */, 0u, 0u, true);
            }
            ret = 1u;
            break;
        }
        case 56: { // MoveWindow(hwnd, x, y, w, h, repaint)
            const uint16_t hwnd = a.u16();
            const int16_t x = a.s16(), y = a.s16(), w = a.s16(), h = a.s16();
            const uint16_t repaint = a.u16();
            if (HandleObj* wo = get_handle(hwnd, HandleKind::kWindow); wo && wo->wnd) {
                wo->wnd->x = x; wo->wnd->y = y;
                if (w > 0) wo->wnd->w = w;
                if (h > 0) wo->wnd->h = h;
                if (w > 0 && h > 0 && !wo->wnd->parent) {
                    _pic.width = 0; _pic.height = 0; _pic.pixels.clear();
                    ensure_pic(static_cast<uint32_t>(w), static_cast<uint32_t>(h));
                }
                if (repaint) {
                    WinMsg pm; pm.hwnd = hwnd; pm.msg = 0x000Fu;
                    push_msg(pm);
                }
            }
            ret = 1u;
            break;
        }
        case 57: { // RegisterClass(lpwc)
            const uint32_t wc = a.far_va();
            if (!wc || !gptr(wc, 26u)) { ret = 0; break; }
            WinClass c;
            c.style = rd16(wc + 0u);
            c.wndproc = rd32(wc + 2u); // off16 | (sel16 << 16)
            c.hinstance = rd16(wc + 10u);
            c.hbrush = rd16(wc + 16u);
            const uint16_t cname_off = rd16(wc + 22u), cname_sel = rd16(wc + 24u);
            c.name = to_lower(read_cstr(win16_far_to_va(cname_sel, cname_off), 128u));
            if (c.name.empty()) c.name = "win16cls";
            c.atom = _next_class_atom++;
            _classes[c.name] = c;
            _class_atoms[c.atom] = c.name;
            ret = c.atom;
            break;
        }
        case 66: { // GetDC(hwnd)
            HandleObj o; o.kind = HandleKind::kDc; o.aux0 = a.u16();
            ret = alloc_handle(std::move(o));
            break;
        }
        case 68: { // ReleaseDC(hwnd, hdc)
            (void)a.u16();
            ret = close_handle(a.u16()) ? 1u : 0u;
            break;
        }
        case 72: { // SetRect(lprc, l, t, r, b)
            const uint32_t rva = a.far_va();
            const int16_t l = a.s16(), t = a.s16(), r = a.s16(), b = a.s16();
            if (rva && gptr(rva, 8u)) {
                wr16(rva + 0u, static_cast<uint16_t>(l));
                wr16(rva + 2u, static_cast<uint16_t>(t));
                wr16(rva + 4u, static_cast<uint16_t>(r));
                wr16(rva + 6u, static_cast<uint16_t>(b));
            }
            ret = 1u;
            break;
        }
        case 76: { // PtInRect(lprc, pt)
            const uint32_t rva = a.far_va();
            const uint32_t pt = a.u32();
            const int16_t px = static_cast<int16_t>(pt & 0xFFFFu);
            const int16_t py = static_cast<int16_t>((pt >> 16) & 0xFFFFu);
            if (rva && gptr(rva, 8u)) {
                const int16_t l = static_cast<int16_t>(rd16(rva + 0u));
                const int16_t t = static_cast<int16_t>(rd16(rva + 2u));
                const int16_t r = static_cast<int16_t>(rd16(rva + 4u));
                const int16_t b = static_cast<int16_t>(rd16(rva + 6u));
                ret = (px >= l && px < r && py >= t && py < b) ? 1u : 0u;
            }
            break;
        }
        case 87: ret = 2u; break; // DialogBox -> IDCANCEL (headless/stub)
        case 88: ret = 1u; break; // EndDialog
        case 92: ret = 1u; break; // SetDlgItemText
        case 93: ret = 0u; break; // GetDlgItemText
        case 94: ret = 1u; break; // SetDlgItemInt
        case 95: ret = 0u; break; // GetDlgItemInt
        case 107: { // DefWindowProc(hwnd, msg, wp, lp)
            const uint16_t hwnd = a.u16(), msg = a.u16(), wp = a.u16();
            (void)a.u32();
            if (msg == 0x0010u /* WM_CLOSE */) {
                if (HandleObj* wo = get_handle(hwnd, HandleKind::kWindow); wo && wo->wnd && wo->wnd->wndproc) {
                    set_ret(0u);
                    win16_invoke_wndproc(regs, wo->wnd->wndproc, hwnd, 0x0002u /* WM_DESTROY */, 0u, 0u, true);
                }
            } else if (msg == 0x0002u /* WM_DESTROY */) {
                _quit_posted = true;
                WinMsg qm; qm.msg = 0x0012u;
                push_msg(qm);
            } else if (msg == 0x0014u /* WM_ERASEBKGND */) {
                ret = 1u;
            }
            (void)wp;
            break;
        }
        case 108: { // GetMessage(lpmsg, hwnd, min, max)
            const uint32_t mva = a.far_va();
            (void)a.u16(); (void)a.u16(); (void)a.u16();
            while (_msg_queue.empty() && !machine.stopped() && !_quit_posted) {
                pump_window_events();
                pump_timers();
                if (!_msg_queue.empty()) break;
                timespec ts{0, 5'000'000L};
                nanosleep(&ts, nullptr);
            }
            if (_msg_queue.empty()) {
                ret = 0u;
                break;
            }
            const WinMsg m = _msg_queue.front();
            _msg_queue.erase(_msg_queue.begin());
            if (mva && gptr(mva, 18u)) {
                wr16(mva + 0u, static_cast<uint16_t>(m.hwnd ? m.hwnd : _main_hwnd));
                wr16(mva + 2u, static_cast<uint16_t>(m.msg));
                wr16(mva + 4u, static_cast<uint16_t>(m.wparam));
                wr32(mva + 6u, m.lparam);
                wr32(mva + 10u, m.time ? m.time : tick_ms());
                wr16(mva + 14u, static_cast<uint16_t>(m.pt_x));
                wr16(mva + 16u, static_cast<uint16_t>(m.pt_y));
            }
            ret = (m.msg == 0x0012u) ? 0u : 1u;
            break;
        }
        case 109: { // PeekMessage(lpmsg, hwnd, min, max, rem)
            const uint32_t mva = a.far_va();
            (void)a.u16(); (void)a.u16(); (void)a.u16();
            const uint16_t rem = a.u16();
            pump_window_events();
            pump_timers();
            if (_msg_queue.empty()) { ret = 0u; break; }
            const WinMsg m = _msg_queue.front();
            if (rem & 1u) _msg_queue.erase(_msg_queue.begin());
            if (mva && gptr(mva, 18u)) {
                wr16(mva + 0u, static_cast<uint16_t>(m.hwnd ? m.hwnd : _main_hwnd));
                wr16(mva + 2u, static_cast<uint16_t>(m.msg));
                wr16(mva + 4u, static_cast<uint16_t>(m.wparam));
                wr32(mva + 6u, m.lparam);
                wr32(mva + 10u, m.time ? m.time : tick_ms());
                wr16(mva + 14u, static_cast<uint16_t>(m.pt_x));
                wr16(mva + 16u, static_cast<uint16_t>(m.pt_y));
            }
            ret = 1u;
            break;
        }
        case 110: { // PostMessage(hwnd, msg, wp, lp)
            WinMsg m;
            m.hwnd = a.u16(); m.msg = a.u16(); m.wparam = a.u16(); m.lparam = a.u32();
            push_msg(m);
            ret = 1u;
            break;
        }
        case 111: { // SendMessage(hwnd, msg, wp, lp)
            const uint16_t hwnd = a.u16(), msg = a.u16(), wp = a.u16();
            const uint32_t lp = a.u32();
            if (HandleObj* wo = get_handle(hwnd, HandleKind::kWindow); wo && wo->wnd && wo->wnd->wndproc &&
                wo->wnd->wndproc != _win16_def_wndproc) {
                win16_invoke_wndproc(regs, wo->wnd->wndproc, hwnd, msg, wp, lp, false);
            }
            break;
        }
        case 113: { // TranslateMessage(lpmsg)
            const uint32_t mva = a.far_va();
            if (mva && gptr(mva, 18u) && rd16(mva + 2u) == 0x0100u /* WM_KEYDOWN */) {
                const uint16_t hwnd = rd16(mva + 0u);
                const uint16_t vk = rd16(mva + 4u);
                const uint32_t lp = rd32(mva + 6u);
                uint32_t ch = 0;
                if (vk >= 'A' && vk <= 'Z') ch = (_key_state[0x10] & 0x80u) ? vk : (vk + 32u);
                else if (vk >= '0' && vk <= '9') ch = vk;
                else if (vk == 0x20u || vk == 0x0Du || vk == 0x08u || vk == 0x09u || vk == 0x1Bu) ch = vk;
                if (ch && _msg_queue.size() < 4096u) {
                    _msg_queue.insert(_msg_queue.begin(), {hwnd, 0x0102u /* WM_CHAR */, ch, lp, tick_ms(), _cursor_x, _cursor_y, 0});
                    ret = 1u;
                }
            }
            break;
        }
        case 114: { // DispatchMessage(lpmsg)
            const uint32_t mva = a.far_va();
            if (mva && gptr(mva, 18u)) {
                const uint16_t hwnd = rd16(mva + 0u);
                const uint16_t msg  = rd16(mva + 2u);
                const uint16_t wp   = rd16(mva + 4u);
                const uint32_t lp   = rd32(mva + 6u);
                if (msg == 0x0113u /* WM_TIMER */ && lp != 0u) {
                    win16_invoke_wndproc(regs, lp, hwnd, msg, wp, tick_ms(), false);
                } else if (HandleObj* wo = get_handle(hwnd, HandleKind::kWindow); wo && wo->wnd && wo->wnd->wndproc &&
                    wo->wnd->wndproc != _win16_def_wndproc) {
                    win16_invoke_wndproc(regs, wo->wnd->wndproc, hwnd, msg, wp, lp, false);
                }
            }
            break;
        }
        case 124: { // UpdateWindow(hwnd)
            const uint16_t hwnd = a.u16();
            if (HandleObj* wo = get_handle(hwnd, HandleKind::kWindow); wo && wo->wnd && wo->wnd->wndproc &&
                wo->wnd->wndproc != _win16_def_wndproc) {
                set_ret(1u);
                win16_invoke_wndproc(regs, wo->wnd->wndproc, hwnd, 0x000Fu /* WM_PAINT */, 0u, 0u, true);
            }
            ret = 1u;
            break;
        }
        case 125: { // InvalidateRect(hwnd, lprc, erase)
            const uint16_t hwnd = a.u16();
            (void)a.far_va(); (void)a.u16();
            WinMsg pm; pm.hwnd = hwnd ? hwnd : _main_hwnd; pm.msg = 0x000Fu;
            push_msg(pm);
            ret = 1u;
            break;
        }
        case 150: ret = 1u; break; // LoadMenu
        case 154: ret = 0u; break; // CheckMenuItem
        case 155: ret = 0u; break; // EnableMenuItem
        case 158: ret = 1u; break; // SetMenu
        case 171: ret = 1u; break; // WinHelp
        case 173: ret = 1u; break; // LoadCursor
        case 174: ret = 1u; break; // LoadIcon
        case 176: { // LoadString(hInst, id, buf, max) — NE RT_STRING is 1-byte length-prefixed ASCII!
            (void)a.u16();
            const uint16_t uid = a.u16();
            const uint32_t buf_va = a.far_va();
            const uint16_t cap = a.u16();
            const uint16_t block_id = static_cast<uint16_t>((uid >> 4) + 1u);
            const uint16_t index = uid & 15u;
            for (const Win16Rsrc& r : _win16_rsrcs) {
                if (r.type_id != 6u || r.name_id != block_id) continue;
                uint32_t off = 0;
                for (uint16_t i = 0; i <= index && off < r.size; ++i) {
                    const uint8_t slen = rd8(r.va + off);
                    ++off;
                    if (i == index) {
                        std::string s;
                        for (uint8_t k = 0; k < slen && off + k < r.size; ++k)
                            s.push_back(static_cast<char>(rd8(r.va + off + k)));
                        ret = (buf_va && cap) ? write_cstr(buf_va, cap, s) : static_cast<uint32_t>(s.size());
                        break;
                    }
                    off += slen;
                }
                break;
            }
            break;
        }
        case 177: ret = 0u; break; // LoadAccelerators
        case 178: ret = 0u; break; // TranslateAccelerator
        case 179: { // GetSystemMetrics(idx)
            switch (a.u16()) {
            case 0: ret = 640u; break; // SM_CXSCREEN
            case 1: ret = 480u; break; // SM_CYSCREEN
            default: ret = 0u; break;  // Zero non-client frame/menu so client maps cleanly at (0,0)
            }
            break;
        }
        case 286: ret = static_cast<uint16_t>(_main_hwnd); break; // GetDesktopWindow
        case 287: ret = a.u16(); break; // GetLastActivePopup
        case 420: { // wsprintf(LPSTR buf, LPCSTR fmt, ...) — CDECL!
            // On stack right above far ret addr: [sp+0]=buf_off, [sp+2]=buf_sel, [sp+4]=fmt_off, [sp+6]=fmt_sel, [sp+8..]=varargs
            const uint32_t buf_va = win16_far_to_va(rd16(sp_va + 2u), rd16(sp_va + 0u));
            const uint32_t fmt_va = win16_far_to_va(rd16(sp_va + 6u), rd16(sp_va + 4u));
            const std::string fmt = read_cstr(fmt_va, 512u);
            std::string out;
            uint32_t vp = sp_va + 8u;
            for (size_t i = 0; i < fmt.size(); ++i) {
                if (fmt[i] != '%' || i + 1u >= fmt.size()) { out.push_back(fmt[i]); continue; }
                ++i;
                bool is_long = false;
                while (i < fmt.size() && (fmt[i] == '-' || fmt[i] == '0' || (fmt[i] >= '1' && fmt[i] <= '9'))) ++i;
                if (i < fmt.size() && fmt[i] == 'l') { is_long = true; ++i; }
                if (i >= fmt.size()) break;
                char tmp[64]{};
                if (fmt[i] == 'd' || fmt[i] == 'i') {
                    const int32_t v = is_long ? static_cast<int32_t>(rd32(vp)) : static_cast<int16_t>(rd16(vp));
                    vp += is_long ? 4u : 2u;
                    snprintf(tmp, sizeof(tmp), "%d", v);
                    out += tmp;
                } else if (fmt[i] == 'u') {
                    const uint32_t v = is_long ? rd32(vp) : rd16(vp);
                    vp += is_long ? 4u : 2u;
                    snprintf(tmp, sizeof(tmp), "%u", v);
                    out += tmp;
                } else if (fmt[i] == 'x' || fmt[i] == 'X') {
                    const uint32_t v = is_long ? rd32(vp) : rd16(vp);
                    vp += is_long ? 4u : 2u;
                    snprintf(tmp, sizeof(tmp), fmt[i] == 'X' ? "%X" : "%x", v);
                    out += tmp;
                } else if (fmt[i] == 's') {
                    const uint32_t sva = win16_far_to_va(rd16(vp + 2u), rd16(vp));
                    vp += 4u;
                    out += read_cstr(sva, 512u);
                } else if (fmt[i] == 'c') {
                    out.push_back(static_cast<char>(rd16(vp) & 0xFFu));
                    vp += 2u;
                } else {
                    out.push_back(fmt[i]);
                }
            }
            ret = buf_va ? write_cstr(buf_va, 512u, out) : 0u;
            break;
        }
        default: break;
        }
    } else if (tk.mod == "sound") {
        ret = (tk.ord == 1u) ? 1u : 0u;
    } else if (tk.mod == "shell") {
        ret = 1u;
    }

done_dispatch:
    if (!custom_regs && _win16_cb_frames.size() == cb_before) {
        set_ret(ret);
    }
    return !machine.stopped();
}

} // namespace vrtl
