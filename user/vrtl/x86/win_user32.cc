// vrtl: Win32 user32.dll, gdi32.dll, winmm.dll & wsock32.dll
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "win.h"

#include "GL/gl.h"
#include "libc/arpa/inet.h"
#include "libc/errno.h"
#include "libc/fcntl.h"
#include "libc/netinet/in.h"
#include "libc/poll.h"
#include "libc/stdio.h"
#include "libc/stdlib.h"
#include "libc/string.h"
#include "libc/sys/ioctl.h"
#include "libc/sys/socket.h"
#include "libc/unistd.h"

namespace vrtl {

namespace {

constexpr uint32_t kWmCreate      = 0x0001u;
constexpr uint32_t kWmPaint       = 0x000Fu;
constexpr uint32_t kWmClose       = 0x0010u;
constexpr uint32_t kWmQuit        = 0x0012u;
constexpr uint32_t kWmKeyDown     = 0x0100u;
constexpr uint32_t kWmKeyUp       = 0x0101u;
constexpr uint32_t kWmChar        = 0x0102u;
constexpr uint32_t kWmTimer       = 0x0113u;
constexpr uint32_t kWmMouseMove   = 0x0200u;
constexpr uint32_t kWmLButtonDown = 0x0201u;
constexpr uint32_t kWmLButtonUp   = 0x0202u;
constexpr uint32_t kWmRButtonDown = 0x0204u;
constexpr uint32_t kWmRButtonUp   = 0x0205u;

// Map krnl Set-1 / evdev keycode to Win32 Virtual Key (VK_*) and extended-key bit (bit 24 of lParam)
uint8_t evdev_to_vk(int32_t code, int32_t ascii, bool& extended) {
    extended = false;
    if ((code & 0xFF00) == 0xE000) {
        extended = true;
        code &= 0x7F;
        switch (code) {
        case 0x1C: return 0x0D; // KP Enter
        case 0x1D: return 0x11; // R-Ctrl
        case 0x35: return 0x6F; // KP /
        case 0x38: return 0x12; // R-Alt
        case 0x47: return 0x24; // Home
        case 0x48: return 0x26; // Up
        case 0x49: return 0x21; // PgUp
        case 0x4B: return 0x25; // Left
        case 0x4D: return 0x27; // Right
        case 0x4F: return 0x23; // End
        case 0x50: return 0x28; // Down
        case 0x51: return 0x22; // PgDn
        case 0x52: return 0x2D; // Insert
        case 0x53: return 0x2E; // Delete
        default: return 0;
        }
    }
    // krnl PS/2 driver emits raw Set-1 codes 0x47..0x53 for dedicated arrows/nav keys (with ascii==0)
    if (ascii == 0) {
        switch (code) {
        case 0x47: extended = true; return 0x24; // Home
        case 0x48: extended = true; return 0x26; // Up
        case 0x49: extended = true; return 0x21; // PgUp
        case 0x4B: extended = true; return 0x25; // Left
        case 0x4D: extended = true; return 0x27; // Right
        case 0x4F: extended = true; return 0x23; // End
        case 0x50: extended = true; return 0x28; // Down
        case 0x51: extended = true; return 0x22; // PgDn
        case 0x52: extended = true; return 0x2D; // Insert
        case 0x53: extended = true; return 0x2E; // Delete
        default: break;
        }
    }
    static constexpr uint8_t kMap[128] = {
        0, 0x1B, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', 0xBD, 0xBB, 0x08, 0x09,
        'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', 0xDB, 0xDD, 0x0D, 0x11, 'A', 'S',
        'D', 'F', 'G', 'H', 'J', 'K', 'L', 0xBA, 0xDE, 0xC0, 0x10, 0xDC, 'Z', 'X', 'C', 'V',
        'B', 'N', 'M', 0xBC, 0xBE, 0xBF, 0x10, 0x6A, 0x12, 0x20, 0x14, 0x70, 0x71, 0x72, 0x73, 0x74,
        0x75, 0x76, 0x77, 0x78, 0x79, 0x90, 0x91, 0x67, 0x68, 0x69, 0x6D, 0x64, 0x65, 0x66, 0x6B, 0x61,
        0x62, 0x63, 0x60, 0x6E, 0, 0, 0, 0x7A, 0x7B, 0, 0, 0, 0, 0, 0, 0,
        0x0D, 0x11, 0x6F, 0x2C, 0x12, 0, 0x24, 0x26, 0x21, 0x25, 0x27, 0x23, 0x28, 0x22, 0x2D, 0x2E,
    };
    if (code >= 0 && code < 128) {
        if (code >= 96) extended = true;
        return kMap[code];
    }
    return 0;
}

// US keyboard fallback when no character was supplied by the host.
uint32_t key_ascii(uint32_t vk, const uint8_t* state) {
    const bool shift = (state[0x10] & 0x80u) != 0;
    if (vk >= 'A' && vk <= 'Z') {
        if (state[0x11] & 0x80u) return vk - 'A' + 1u;
        const bool caps = (state[0x14] & 1u) != 0;
        return shift != caps ? vk : vk - 'A' + 'a';
    }
    if (vk >= '0' && vk <= '9') return shift ? ")!@#$%^&*("[vk - '0'] : vk;
    if (vk == 0x1Bu || vk == 0x0Du || vk == 0x08u || vk == 0x09u || vk == 0x20u) return vk;
    if (vk >= 0x60u && vk <= 0x69u && (state[0x90] & 1u)) return vk - 0x60u + '0';
    if (vk >= 0xBAu && vk <= 0xC0u) return (shift ? ":+<_>?~" : ";=,-./`")[vk - 0xBAu];
    if (vk >= 0xDBu && vk <= 0xDEu) return (shift ? "{|}\"" : "[\\]'")[vk - 0xDBu];
    return 0;
}

} // namespace

void Win::pump_window_events() {
    _last_pump_us = qpc_now();
    if (!_gl_active && !_window) return;
    auto on_event = [&](const abi::WmEvent& e) {
        const uint32_t now_ms = tick_ms();
        const uint32_t target_hwnd = !_dlg_stack.empty() ? _dlg_stack.back().hdlg : (_active_hwnd ? _active_hwnd : _main_hwnd);
        auto mouse_target = [&](int32_t sx, int32_t sy, int32_t& lx, int32_t& ly) -> uint32_t {
            if (_dlg_stack.empty()) {
                const uint32_t cap = _win16 ? static_cast<uint32_t>(_win16_capture_hwnd) : _capture_hwnd;
                if (cap && get_handle(cap, HandleKind::kWindow)) {
                    int32_t ox = 0, oy = 0;
                    wnd_screen_origin(cap, ox, oy);
                    lx = sx - ox;
                    ly = sy - oy;
                    return cap;
                }
            }
            uint32_t h = target_hwnd;
            if (h && _dlg_stack.empty()) {
                if (HandleObj* po = get_handle(h, HandleKind::kWindow); po && po->wnd) {
                    for (size_t i = po->wnd->children.size(); i-- > 0;) {
                        const uint32_t ch = po->wnd->children[i];
                        HandleObj* co = get_handle(ch, HandleKind::kWindow);
                        if (!co || !co->wnd || co->wnd->parent != h || !co->wnd->visible || !co->wnd->enabled) continue;
                        int32_t ox = 0, oy = 0;
                        wnd_screen_origin(ch, ox, oy);
                        if (sx >= ox && sx < ox + co->wnd->w && sy >= oy && sy < oy + co->wnd->h) {
                            lx = sx - ox;
                            ly = sy - oy;
                            return ch;
                        }
                    }
                }
            }
            int32_t ox = 0, oy = 0;
            if (h && _dlg_stack.empty()) wnd_screen_origin(h, ox, oy);
            lx = sx - ox;
            ly = sy - oy;
            return h;
        };
        if (e.type == static_cast<uint16_t>(abi::WmEvType::kClose)) {
            if (target_hwnd) push_msg({target_hwnd, kWmClose, 0, 0, now_ms, _cursor_x, _cursor_y, 0});
            _quit_posted = true;
            _quit_code = 0;
            return;
        }
        if (e.type == static_cast<uint16_t>(abi::WmEvType::kKey)) {
            bool extended = false;
            const uint8_t vk = evdev_to_vk(e.a, e.c, extended);
            const bool down = e.b != 0;
            // DirectInput offsets are Set-1 scan codes with bit 7 marking E0 keys.
            static constexpr uint8_t ext_dik[] = {
                0x9c, 0x9d, 0xb5, 0xb7, 0xb8, 0, 0xc7, 0xc8, 0xc9, 0xcb, 0xcd, 0xcf, 0xd0, 0xd1, 0xd2, 0xd3
            };
            uint32_t dik = 0;
            if (e.a >= 96 && e.a <= 111) dik = ext_dik[e.a - 96];
            else if (e.a == 119) dik = 0xc5u; // KEY_PAUSE -> DIK_PAUSE
            else if (e.a == 125) dik = 0xdbu; // KEY_LEFTMETA -> DIK_LWIN
            else if (e.a == 126) dik = 0xdcu; // KEY_RIGHTMETA -> DIK_RWIN
            else if (e.a == 127) dik = 0xddu; // KEY_COMPOSE -> DIK_APPS
            else if (e.a > 0 && e.a < 96) dik = (e.a & 0x7fu) | (extended ? 0x80u : 0u);
            if (dik) {
                const uint8_t val = down ? 0x80u : 0u;
                if (e.b != 2 && _dik_state[dik] != val) {
                    _dik_state[dik] = val;
                    _key_records[_key_sequence++ % kInputQueue] = {dik, val, now_ms};
                }
            }
            if (vk) _key_state[vk] = down ? 0x80u : 0x00u;
            const uint32_t key_hwnd = (_dlg_stack.empty() && _focus_hwnd && get_handle(_focus_hwnd, HandleKind::kWindow))
                                          ? _focus_hwnd : target_hwnd;
            if (key_hwnd && vk) {
                const uint32_t ascii = (down && e.c >= 0x20 && e.c < 0x7F) ? static_cast<uint32_t>(e.c) : 0u;
                uint32_t klp = 1u | (static_cast<uint32_t>(e.a & 0xFF) << 16);
                if (extended) klp |= (1u << 24);
                if (!down) klp |= (1u << 30) | (1u << 31); // key-up transition bits
                push_msg({key_hwnd, down ? kWmKeyDown : kWmKeyUp, vk, klp, now_ms, _cursor_x, _cursor_y, ascii});
            }
            return;
        }
        if (e.type == static_cast<uint16_t>(abi::WmEvType::kPointerMove)) {
            const bool delta = (e.pad & abi::kWmPointerDelta) && !_absolute_mouse;
            const int32_t dx = delta ? e.c : (_host_x < 0 ? 0 : e.a - _host_x);
            const int32_t dy = delta ? e.d : (_host_y < 0 ? 0 : e.b - _host_y);
            _host_x = e.a;
            _host_y = e.b;
            if (dx) _mouse_records[_mouse_sequence++ % kMouseQueue] = {0, static_cast<uint32_t>(dx), now_ms};
            if (dy) _mouse_records[_mouse_sequence++ % kMouseQueue] = {4, static_cast<uint32_t>(dy), now_ms};
            // SetCursorPos moves the guest pointer only. Keep the offset
            // across reports until the next warp or display mode change.
            if (_cursor_warped) {
                _cursor_x += dx;
                _cursor_y += dy;
            } else {
                _cursor_x = e.a;
                _cursor_y = e.b;
            }
            clamp_cursor();
            auto mk_flags = [&]() -> uint32_t {
                uint32_t f = 0u;
                if (_key_state[0x01] & 0x80u) f |= 0x0001u; // MK_LBUTTON
                if (_key_state[0x02] & 0x80u) f |= 0x0002u; // MK_RBUTTON
                if (_key_state[0x10] & 0x80u) f |= 0x0004u; // MK_SHIFT
                if (_key_state[0x11] & 0x80u) f |= 0x0008u; // MK_CONTROL
                if (_key_state[0x04] & 0x80u) f |= 0x0010u; // MK_MBUTTON
                return f;
            };
            int32_t lx = _cursor_x, ly = _cursor_y;
            const uint32_t mh = mouse_target(_cursor_x, _cursor_y, lx, ly);
            const uint32_t lp = (static_cast<uint32_t>(ly & 0xFFFF) << 16) | static_cast<uint32_t>(lx & 0xFFFF);
            if (mh) push_msg({mh, kWmMouseMove, mk_flags(), lp, now_ms, _cursor_x, _cursor_y, 0});
            return;
        }
        if (e.type == static_cast<uint16_t>(abi::WmEvType::kPointerBtn)) {
            if (!_cursor_warped) {
                _cursor_x = e.c;
                _cursor_y = e.d;
            }
            clamp_cursor();
            _host_x = e.c;
            _host_y = e.d;
            const bool down = e.b != 0;
            int32_t lx = _cursor_x, ly = _cursor_y;
            const uint32_t mh = mouse_target(_cursor_x, _cursor_y, lx, ly);
            const uint32_t lp = (static_cast<uint32_t>(ly & 0xFFFF) << 16) | static_cast<uint32_t>(lx & 0xFFFF);
            uint32_t msg = 0;
            if (e.a == 0) { msg = down ? kWmLButtonDown : kWmLButtonUp; _key_state[0x01] = down ? 0x80u : 0u; }
            else if (e.a == 1) { msg = down ? kWmRButtonDown : kWmRButtonUp; _key_state[0x02] = down ? 0x80u : 0u; }
            else if (e.a == 2) { _key_state[0x04] = down ? 0x80u : 0u; }
            if (msg) _mouse_records[_mouse_sequence++ % kMouseQueue] = {12u + static_cast<uint32_t>(e.a), down ? 128u : 0u, now_ms};
            uint32_t mk = 0u;
            if (_key_state[0x01] & 0x80u) mk |= 0x0001u;
            if (_key_state[0x02] & 0x80u) mk |= 0x0002u;
            if (_key_state[0x10] & 0x80u) mk |= 0x0004u;
            if (_key_state[0x11] & 0x80u) mk |= 0x0008u;
            if (_key_state[0x04] & 0x80u) mk |= 0x0010u;
            if (mh && msg) push_msg({mh, msg, mk, lp, now_ms, _cursor_x, _cursor_y, 0});
        }
    };
    if (_gl_active) {
        abi::WmEvent e{};
        while (glPollWmEvent(&e, sizeof(e)) > 0) on_event(e);
    } else if (_window) {
        _window->events(on_event, _win16);
    }
}

void Win::pump_window_events_throttled() {
    const uint64_t now = qpc_now();
    if (_last_pump_us != 0 && now >= _last_pump_us && now - _last_pump_us < 2000ull) return;
    pump_window_events();
}

void Win::pump_timers() {
    if (_timers.empty()) return;
    const uint32_t now = tick_ms();
    for (WinTimer& t : _timers) {
        if (static_cast<int32_t>(now - t.next_fire_ms) >= 0) {
            t.next_fire_ms = now + t.interval_ms;
            const uint32_t hwnd = t.hwnd ? t.hwnd : _main_hwnd;
            bool dup = false;
            for (const WinMsg& m : _msg_queue) {
                if (m.msg == kWmTimer && m.hwnd == hwnd && m.wparam == t.id) { dup = true; break; }
            }
            if (!dup) push_msg({hwnd, kWmTimer, t.id, t.timer_proc, now, _cursor_x, _cursor_y, 0});
        }
    }
}

uint32_t Win::def_wndproc_dispatch(abi::x86::VmRegs& regs, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (msg == 0x0081u /* WM_NCCREATE */) return 1u;
    if (msg == kWmClose) {
        _quit_posted = true;
        _quit_code = 0;
        return 0u;
    }
    HandleObj* o = get_handle(hwnd, HandleKind::kWindow);
    if (!o || !o->wnd) return 0u;
    WinWnd& w = *o->wnd;
    if (msg == 0x000Cu /* WM_SETTEXT */) { w.title = read_cstr(lp); queue_paint_tree(hwnd); return 1u; }
    if (msg == 0x000Du /* WM_GETTEXT */) return write_cstr(lp, wp, w.title);
    if (msg == 0x000Eu /* WM_GETTEXTLENGTH */) return static_cast<uint32_t>(w.title.size());
    if (w.class_name == "button" || w.class_name == "#128") {
        if (msg == 0x0007u /* WM_SETFOCUS */) {
            if (w.parent && (w.style & 0x4000u /* BS_NOTIFY */)) {
                push_msg({w.parent, 0x0111u /* WM_COMMAND */, (6u << 16) | (w.ctrl_id & 0xFFFFu), hwnd, tick_ms(), _cursor_x, _cursor_y, 0});
            }
            queue_paint_tree(hwnd);
            return 0u;
        }
        if (msg == 0x0008u /* WM_KILLFOCUS */) {
            if (w.parent && (w.style & 0x4000u /* BS_NOTIFY */)) {
                push_msg({w.parent, 0x0111u /* WM_COMMAND */, (7u << 16) | (w.ctrl_id & 0xFFFFu), hwnd, tick_ms(), _cursor_x, _cursor_y, 0});
            }
            queue_paint_tree(hwnd);
            return 0u;
        }
        if (msg == kWmLButtonDown) {
            const uint32_t old_f = _focus_hwnd;
            if (old_f != hwnd) {
                _focus_hwnd = hwnd;
                if (old_f) push_msg({old_f, 0x0008u /* WM_KILLFOCUS */, hwnd, 0u, tick_ms(), _cursor_x, _cursor_y, 0});
                push_msg({hwnd, 0x0007u /* WM_SETFOCUS */, old_f, 0u, tick_ms(), _cursor_x, _cursor_y, 0});
            }
            queue_paint_tree(hwnd);
            return 0u;
        }
        if (msg == 0x0203u /* WM_LBUTTONDBLCLK */) {
            if (w.parent && (w.style & 0x4000u /* BS_NOTIFY */)) {
                push_msg({w.parent, 0x0111u /* WM_COMMAND */, (5u << 16) | (w.ctrl_id & 0xFFFFu), hwnd, tick_ms(), _cursor_x, _cursor_y, 0});
            }
            return 0u;
        }
        if (msg == kWmLButtonUp) {
            if (w.parent) {
                push_msg({w.parent, 0x0111u /* WM_COMMAND */, w.ctrl_id & 0xFFFFu, hwnd, tick_ms(), _cursor_x, _cursor_y, 0});
            }
            return 0u;
        }
        if (msg == kWmKeyDown && (wp == 0x20u || wp == 0x0Du)) {
            if (w.parent) {
                push_msg({w.parent, 0x0111u /* WM_COMMAND */, w.ctrl_id & 0xFFFFu, hwnd, tick_ms(), _cursor_x, _cursor_y, 0});
            }
            return 0u;
        }
    }
    if (w.class_name == "edit" || w.class_name == "#129") {
        if (msg == 0x00B0u /* EM_GETSEL */) {
            const uint32_t pos = static_cast<uint32_t>(w.title.size());
            if (wp) wr32(wp, pos);
            if (lp) wr32(lp, pos);
            const uint32_t wpos = pos & 0xFFFFu;
            return wpos | (wpos << 16);
        }
        if (msg == kWmLButtonDown) { _focus_hwnd = hwnd; return 0u; }
        if (msg == kWmChar) {
            if (wp == 0x08u) {
                if (!w.title.empty()) w.title.pop_back();
            } else if (wp >= 0x20u && wp < 0x7Fu && w.title.size() < 255u) {
                w.title.push_back(static_cast<char>(wp));
            } else {
                return 0u;
            }
            queue_paint_tree(hwnd);
            if (w.parent) {
                push_msg({w.parent, 0x0111u /* WM_COMMAND */, (0x0300u << 16) | (w.ctrl_id & 0xFFFFu), hwnd, tick_ms(), _cursor_x, _cursor_y, 0});
            }
            return 0u;
        }
        if (msg == 0x00C5u /* EM_SETLIMITTEXT */) return 0u;
    }
    (void)regs;
    return 0u;
}

uint32_t Win::api_def_wndproc(Machine&, abi::x86::VmRegs& regs) {
    return def_wndproc_dispatch(regs, arg(regs, 0), arg(regs, 1), arg(regs, 2), arg(regs, 3));
}

void Win::queue_paint_tree(uint32_t hwnd) {
    HandleObj* o = get_handle(hwnd, HandleKind::kWindow);
    if (!o || !o->wnd || !o->wnd->visible) return;
    // Remove stale WM_PAINT for hwnd and its descendants so parent ALWAYS paints before children.
    std::vector<uint32_t> order;
    auto collect = [&](auto&& self, uint32_t h, int depth) -> void {
        if (depth > 8) return;
        HandleObj* ho = get_handle(h, HandleKind::kWindow);
        if (!ho || !ho->wnd || !ho->wnd->visible) return;
        order.push_back(h);
        for (uint32_t ch : ho->wnd->children) self(self, ch, depth + 1);
    };
    collect(collect, hwnd, 0);
    for (size_t i = 0; i < _msg_queue.size();) {
        bool rm = false;
        if (_msg_queue[i].msg == kWmPaint) {
            for (uint32_t h : order) if (_msg_queue[i].hwnd == h) { rm = true; break; }
        }
        if (rm) erase_msg_at(i);
        else ++i;
    }
    const uint32_t t = tick_ms();
    for (uint32_t h : order) push_msg({h, kWmPaint, 0, 0, t, _cursor_x, _cursor_y, 0});
}

uint32_t Win::u32_set_focus(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    const uint32_t prev = _focus_hwnd;
    if (hwnd && !get_handle(hwnd, HandleKind::kWindow)) return prev;
    _focus_hwnd = hwnd;
    if (prev == hwnd) return prev;

    uint32_t prev_proc = 0, new_proc = 0;
    if (prev) {
        if (HandleObj* po = get_handle(prev, HandleKind::kWindow); po && po->wnd) {
            if (po->wnd->wndproc && po->wnd->wndproc != _def_wndproc_va) prev_proc = po->wnd->wndproc;
            else (void)def_wndproc_dispatch(regs, prev, 0x0008u /* WM_KILLFOCUS */, hwnd, 0u);
        }
    }
    if (hwnd) {
        if (HandleObj* no = get_handle(hwnd, HandleKind::kWindow); no && no->wnd) {
            if (no->wnd->wndproc && no->wnd->wndproc != _def_wndproc_va) new_proc = no->wnd->wndproc;
            else (void)def_wndproc_dispatch(regs, hwnd, 0x0007u /* WM_SETFOCUS */, prev, 0u);
        }
    }
    regs.rax = prev;
    if (new_proc) {
        const uint32_t cb_set[4] = {hwnd, 0x0007u /* WM_SETFOCUS */, prev, 0u};
        invoke_callback(regs, new_proc, cb_set, 4u, true);
    }
    if (prev_proc) {
        const uint32_t cb_kill[4] = {prev, 0x0008u /* WM_KILLFOCUS */, hwnd, 0u};
        invoke_callback(regs, prev_proc, cb_kill, 4u, !new_proc);
    }
    return prev;
}

uint32_t Win::u32_dde_initialize(Machine&, abi::x86::VmRegs&) {
    return 0x400fu; // DMLERR_SYS_ERROR: no DDE service available
}

void Win::register_user32() {
    auto u = [&](const char* name, uint8_t n, ApiFn fn, bool is_cdecl = false) {
        return register_api("user32.dll", name, 0, n, fn, is_cdecl);
    };
    _def_wndproc_va = u("DefWindowProcA", 4, &Win::api_def_wndproc);
    u("DefWindowProcW",      4, &Win::api_def_wndproc);
    u("RegisterWindowMessageA", 1, &Win::k32_ret_zero);
    u("RegisterWindowMessageW", 1, &Win::k32_ret_zero);
    u("RegisterClassA",      1, &Win::u32_register_class_a);
    u("RegisterClassW",      1, &Win::u32_register_class_w);
    u("RegisterClassExA",    1, &Win::u32_register_class_ex_a);
    u("RegisterClassExW",    1, &Win::u32_register_class_ex_w);
    u("CreateWindowExA",    12, &Win::u32_create_window_ex_a);
    u("CreateWindowExW",    12, &Win::u32_create_window_ex_w);
    u("DestroyWindow",       1, &Win::u32_destroy_window);
    u("ShowWindow",          2, &Win::u32_show_window);
    u("UpdateWindow",        1, &Win::u32_update_window);
    u("PeekMessageA",        5, &Win::u32_peek_message_a);
    u("PeekMessageW",        5, &Win::u32_peek_message_a);
    u("GetMessageA",         4, &Win::u32_get_message_a);
    u("GetMessageW",         4, &Win::u32_get_message_a);
    u("ToAscii",             5, &Win::u32_to_ascii);
    u("TranslateMessage",    1, &Win::u32_translate_message);
    u("DispatchMessageA",    1, &Win::u32_dispatch_message_a);
    u("DispatchMessageW",    1, &Win::u32_dispatch_message_a);
    u("SendMessageA",        4, &Win::u32_send_message_a);
    u("SendMessageW",        4, &Win::u32_send_message_a);
    u("RegisterHotKey",      4, &Win::k32_ret_zero);
    u("UnregisterHotKey",    2, &Win::k32_ret_zero);
    u("PostMessageA",        4, &Win::u32_post_message_a);
    u("PostMessageW",        4, &Win::u32_post_message_a);
    u("PostThreadMessageA",  4, &Win::u32_post_thread_message_a);
    u("PostThreadMessageW",  4, &Win::u32_post_thread_message_a);
    u("PostQuitMessage",     1, &Win::u32_post_quit_message);
    u("GetClientRect",       2, &Win::u32_get_client_rect);
    u("GetWindowRect",       2, &Win::u32_get_window_rect);
    u("AdjustWindowRect",    3, &Win::u32_adjust_window_rect);
    u("GetSystemMetrics",    1, &Win::u32_get_system_metrics);
    u("GetKeyboardType",     1, &Win::u32_get_keyboard_type);
    u("GetAsyncKeyState",    1, &Win::u32_get_async_key_state);
    u("SetKeyboardState",    1, &Win::u32_set_keyboard_state);
    u("VkKeyScanA",          1, &Win::u32_vk_key_scan);
    u("GetKeyboardState",    1, &Win::u32_get_keyboard_state);
    u("GetKeyState",         1, &Win::u32_get_async_key_state);
    u("GetCursorPos",        1, &Win::u32_get_cursor_pos);
    u("SetCursorPos",        2, &Win::u32_set_cursor_pos);
    u("ShowCursor",          1, &Win::u32_show_cursor);
    u("MessageBoxA",         4, &Win::u32_message_box_a);
    u("MessageBoxW",         4, &Win::u32_message_box_w);
    // DDE is unavailable. Keep stdcall cleanup even for callers that
    // continue after DdeInitialize fails.
    u("DdeInitializeA",      4, &Win::u32_dde_initialize);
    u("DdeInitializeW",      4, &Win::u32_dde_initialize);
    u("DdeUninitialize",     1, &Win::k32_ret_zero);
    u("DdeCreateStringHandleA", 3, &Win::k32_ret_zero);
    u("DdeCreateStringHandleW", 3, &Win::k32_ret_zero);
    u("DdeFreeStringHandle", 2, &Win::k32_ret_zero);
    u("DdeQueryStringA",     5, &Win::k32_ret_zero);
    u("DdeQueryStringW",     5, &Win::k32_ret_zero);
    u("DdeConnect",          4, &Win::k32_ret_zero);
    u("DdeDisconnect",       1, &Win::k32_ret_zero);
    u("DdeNameService",      4, &Win::k32_ret_zero);
    u("DdeClientTransaction", 8, &Win::k32_ret_zero);
    u("DdeAccessData",       2, &Win::k32_ret_zero);
    u("DdeUnaccessData",     1, &Win::k32_ret_zero);
    u("GetDC",               1, &Win::u32_get_dc);
    u("GetWindowDC",         1, &Win::u32_get_dc);
    u("ReleaseDC",           2, &Win::u32_release_dc);
    u("BeginPaint",          2, &Win::u32_begin_paint);
    u("EndPaint",            2, &Win::u32_end_paint);
    u("ValidateRect",        2, &Win::k32_ret_one);
    u("GetActiveWindow",     0, &Win::u32_get_active_window);
    u("GetForegroundWindow", 0, &Win::u32_get_active_window);
    u("SetForegroundWindow", 1, &Win::k32_ret_one);
    u("SetFocus",            1, &Win::u32_set_focus);
    u("SetCapture",          1, &Win::u32_set_capture);
    u("ReleaseCapture",      0, &Win::u32_release_capture);
    u("LoadCursorA",         2, &Win::k32_ret_one);
    u("LoadCursorW",         2, &Win::k32_ret_one);
    u("LoadIconA",           2, &Win::k32_ret_one);
    u("LoadIconW",           2, &Win::k32_ret_one);
    u("LoadBitmapA",         2, &Win::u32_load_bitmap_a);
    u("LoadBitmapW",         2, &Win::u32_load_bitmap_a);
    u("SetCursor",           1, &Win::u32_set_cursor);
    u("SetWindowLongA",      3, &Win::u32_set_window_long_a);
    u("SetWindowLongW",      3, &Win::u32_set_window_long_a);
    u("GetWindowLongA",      2, &Win::u32_get_window_long_a);
    u("GetWindowLongW",      2, &Win::u32_get_window_long_a);
    u("wsprintfA",           0, &Win::u32_wsprintf_a, true);
}

void Win::register_gdi32() {
    auto g = [&](const char* name, uint8_t n, ApiFn fn) { register_api("gdi32.dll", name, 0, n, fn); };
    g("GetStockObject",      1, &Win::gdi_get_stock_object);
    g("CreateCompatibleDC",  1, &Win::gdi_create_compat_dc);
    g("DeleteDC",            1, &Win::gdi_delete_dc);
    g("CreateDIBSection",    6, &Win::gdi_create_dib_section);
    g("SelectObject",        2, &Win::gdi_select_object);
    g("DeleteObject",        1, &Win::gdi_delete_object);
    g("BitBlt",              9, &Win::gdi_bit_blt);
    g("GetDeviceCaps",       2, &Win::gdi_get_device_caps);
}

void Win::register_winmm() {
    auto m = [&](const char* name, uint8_t n, ApiFn fn) { register_api("winmm.dll", name, 0, n, fn); };
    m("timeGetTime",         0, &Win::mm_time_get_time);
    m("timeBeginPeriod",     1, &Win::k32_ret_zero);
    m("timeEndPeriod",       1, &Win::k32_ret_zero);
    m("mciSendCommandA",     4, &Win::mm_mci_send_command_a);
    m("auxGetNumDevs",       0, &Win::k32_ret_zero);
    m("waveOutGetNumDevs",   0, &Win::k32_ret_one);
    m("waveOutGetPosition",  3, &Win::mm_wave_out_get_position);
    m("waveOutGetDevCapsA",  3, &Win::mm_wave_out_get_dev_caps_a);
    m("joyGetPos",           2, &Win::mm_joy_get_pos);
    m("joyGetPosEx",         2, &Win::mm_joy_get_pos);
}

void Win::register_wsock32() {
    static constexpr uint8_t kHtonsCode[] = {
        0x0F, 0xB7, 0x44, 0x24, 0x04, // movzx eax, word ptr [esp+4]
        0x86, 0xC4,                   // xchg al, ah
        0xC2, 0x04, 0x00              // ret 4
    };
    static constexpr uint8_t kHtonlCode[] = {
        0x8B, 0x44, 0x24, 0x04,       // mov eax, [esp+4]
        0x0F, 0xC8,                   // bswap eax
        0xC2, 0x04, 0x00              // ret 4
    };
    auto reg = [&](const char* dll, const char* name, uint16_t ord, uint8_t n, ApiFn fn) {
        register_api(dll, name, ord, n, fn);
    };
    const char* offline = ::getenv("VRTL_WIN_OFFLINE_WSA2");
    if (offline && strcmp(offline, "1") == 0) {
        reg("iphlpapi.dll", "GetRTTAndHopCount", 0, 4, &Win::k32_ret_zero);
        // Games resolve the Winsock 2 exports even in single-player mode.
        reg("ws2_32.dll", "WSAConnect", 0, 7, &Win::ws_unsupported);
        reg("ws2_32.dll", "WSAEnumNetworkEvents", 0, 3, &Win::ws_unsupported);
        reg("ws2_32.dll", "WSAEnumProtocolsA", 0, 3, &Win::k32_ret_zero);
        reg("ws2_32.dll", "WSAEventSelect", 0, 3, &Win::ws_unsupported);
        reg("ws2_32.dll", "WSARecv", 0, 7, &Win::ws_unsupported);
        reg("ws2_32.dll", "WSARecvFrom", 0, 9, &Win::ws_unsupported);
        reg("ws2_32.dll", "WSASend", 0, 7, &Win::ws_unsupported);
        reg("ws2_32.dll", "WSASendTo", 0, 9, &Win::ws_unsupported);
        reg("ws2_32.dll", "WSASocketA", 0, 6, &Win::ws_unsupported);
    }
    for (const char* dll : {"wsock32.dll", "ws2_32.dll"}) {
        reg(dll, "WSAStartup",       115, 2, &Win::ws_startup);
        reg(dll, "WSACleanup",       116, 0, &Win::ws_cleanup);
        reg(dll, "WSAGetLastError",  111, 0, &Win::ws_get_last_error);
        reg(dll, "socket",            23, 3, &Win::ws_socket);
        reg(dll, "closesocket",        3, 1, &Win::ws_closesocket);
        reg(dll, "bind",               2, 3, &Win::ws_bind);
        reg(dll, "listen",            13, 2, &Win::ws_listen);
        reg(dll, "accept",             1, 3, &Win::ws_accept);
        reg(dll, "connect",            4, 3, &Win::ws_connect);
        reg(dll, "send",              19, 4, &Win::ws_send);
        reg(dll, "recv",              16, 4, &Win::ws_recv);
        reg(dll, "sendto",            20, 6, &Win::ws_sendto);
        reg(dll, "recvfrom",          17, 6, &Win::ws_recvfrom);
        reg(dll, "select",            18, 5, &Win::ws_select);
        reg(dll, "ioctlsocket",       12, 3, &Win::ws_ioctlsocket);
        reg(dll, "setsockopt",        21, 5, &Win::ws_setsockopt);
        reg(dll, "getsockopt",         7, 5, &Win::ws_getsockopt);
        if (!register_native_stub(dll, "htons", kHtonsCode, sizeof(kHtonsCode), 9)) reg(dll, "htons", 9, 1, &Win::ws_htons);
        if (!register_native_stub(dll, "ntohs", kHtonsCode, sizeof(kHtonsCode), 15)) reg(dll, "ntohs", 15, 1, &Win::ws_htons);
        if (!register_native_stub(dll, "htonl", kHtonlCode, sizeof(kHtonlCode), 8)) reg(dll, "htonl", 8, 1, &Win::ws_htonl);
        if (!register_native_stub(dll, "ntohl", kHtonlCode, sizeof(kHtonlCode), 14)) reg(dll, "ntohl", 14, 1, &Win::ws_htonl);
        reg(dll, "inet_addr",         11, 1, &Win::ws_inet_addr);
        reg(dll, "getpeername",        5, 3, &Win::ws_getpeername);
        reg(dll, "getsockname",        6, 3, &Win::ws_getsockname);
        reg(dll, "inet_ntoa",         10, 1, &Win::ws_inet_ntoa);
        reg(dll, "gethostbyname",     52, 1, &Win::ws_gethostbyname);
        reg(dll, "gethostname",       57, 2, &Win::ws_gethostname);
        reg(dll, "WSAAsyncSelect",   101, 4, &Win::ws_wsa_async_select);
        reg(dll, "WSAAsyncGetHostByName", 103, 5, &Win::ws_wsa_async_gethostbyname);
        reg(dll, "WSACancelAsyncRequest", 108, 1, &Win::k32_ret_zero);
        reg(dll, "WSASetLastError",  112, 1, &Win::ws_wsa_set_last_error);
    }
}

// --- user32 ---

std::string Win::resolve_class_name(uint32_t cls_arg, bool wide) const {
    if (!cls_arg) return {};
    if (cls_arg < 0x10000u) {
        auto ait = _class_atoms.find(static_cast<uint16_t>(cls_arg));
        return (ait != _class_atoms.end()) ? to_lower(ait->second) : ("#" + std::to_string(cls_arg));
    }
    return to_lower(wide ? read_wstr_ascii(cls_arg) : read_cstr(cls_arg));
}

uint32_t Win::u32_register_class_common(abi::x86::VmRegs& regs, bool ex, bool wide) {
    const uint32_t wc = arg(regs, 0);
    if (!wc) return 0;
    const uint32_t off = ex ? 4u : 0u;
    WinClass c;
    c.style = rd32(wc + off + 0u);
    c.wndproc = rd32(wc + off + 4u);
    c.hinstance = rd32(wc + off + 16u);
    c.hbrush = rd32(wc + off + 28u);
    c.name = resolve_class_name(rd32(wc + off + 36u), wide);
    if (c.name.empty()) c.name = "class";
    if (auto it = _classes.find(c.name); it != _classes.end() && it->second.atom) {
        c.atom = it->second.atom;
    } else {
        c.atom = _next_class_atom++;
        if (_next_class_atom < 0xC001u) _next_class_atom = 0xC001u;
    }
    _classes[c.name] = c;
    _class_atoms[c.atom] = c.name;
    return c.atom;
}

uint32_t Win::u32_register_class_a(Machine&, abi::x86::VmRegs& regs) { return u32_register_class_common(regs, false, false); }
uint32_t Win::u32_register_class_ex_a(Machine&, abi::x86::VmRegs& regs) { return u32_register_class_common(regs, true, false); }
uint32_t Win::u32_register_class_w(Machine&, abi::x86::VmRegs& regs) { return u32_register_class_common(regs, false, true); }
uint32_t Win::u32_register_class_ex_w(Machine&, abi::x86::VmRegs& regs) { return u32_register_class_common(regs, true, true); }

uint32_t Win::u32_create_window_ex_a(Machine&, abi::x86::VmRegs& regs) { return u32_create_window_common(regs, false); }
uint32_t Win::u32_create_window_ex_w(Machine&, abi::x86::VmRegs& regs) { return u32_create_window_common(regs, true); }

uint32_t Win::u32_create_window_common(abi::x86::VmRegs& regs, bool wide) {
    auto w = std::make_unique<WinWnd>();
    w->ex_style = arg(regs, 0);
    const uint32_t cls_arg = arg(regs, 1);
    const uint32_t title_arg = arg(regs, 2);
    w->class_name = resolve_class_name(cls_arg, wide);
    w->title = title_arg ? (wide ? read_wstr_ascii(title_arg) : read_cstr(title_arg)) : "";
    w->style = arg(regs, 3);
    const int32_t raw_x = static_cast<int32_t>(arg(regs, 4));
    const int32_t raw_y = static_cast<int32_t>(arg(regs, 5));
    const int32_t raw_w = static_cast<int32_t>(arg(regs, 6));
    const int32_t raw_h = static_cast<int32_t>(arg(regs, 7));
    w->x = (static_cast<uint32_t>(raw_x) == 0x80000000u) ? 0 : raw_x;
    w->y = (static_cast<uint32_t>(raw_y) == 0x80000000u) ? 0 : raw_y;
    w->w = (static_cast<uint32_t>(raw_w) == 0x80000000u) ? 640 : (raw_w >= 0 && raw_w <= 4096 ? raw_w : 640);
    w->h = (static_cast<uint32_t>(raw_h) == 0x80000000u) ? 480 : (raw_h >= 0 && raw_h <= 4096 ? raw_h : 480);
    w->parent = arg(regs, 8);
    w->ctrl_id = arg(regs, 9);
    w->hinstance = arg(regs, 10);
    w->visible = (w->style & 0x10000000u /* WS_VISIBLE */) != 0u;
    const uint32_t create_param = arg(regs, 11);
    const auto it = _classes.find(w->class_name);
    w->wndproc = (it != _classes.end() && it->second.wndproc) ? it->second.wndproc : _def_wndproc_va;
    const uint32_t wndproc = w->wndproc;
    const uint32_t parent_h = w->parent;
    const uint32_t ex_style = w->ex_style;
    const uint32_t style = w->style;
    const int32_t wx = w->x, wy = w->y, ww = w->w, wh = w->h;
    const uint32_t hmenu = w->ctrl_id, hinst = w->hinstance;

    HandleObj o;
    o.kind = HandleKind::kWindow;
    o.wnd = std::move(w);
    const uint32_t hwnd = alloc_handle(std::move(o));
    if (!hwnd) return 0u;
    if (!_main_hwnd && !(style & 0x40000000u /* WS_CHILD */)) {
        _main_hwnd = hwnd;
        if (style & 0x10000000u /* WS_VISIBLE */) _active_hwnd = hwnd;
    }
    if (parent_h) {
        if (HandleObj* po = get_handle(parent_h, HandleKind::kWindow); po && po->wnd) {
            po->wnd->children.push_back(hwnd);
        }
    }

    // Invoke WM_NCCREATE followed by WM_CREATE synchronously with a real CREATESTRUCTA,
    // preserving hwnd as CreateWindowExA's final return value.
    if (wndproc && wndproc != _def_wndproc_va) {
        if (!_createstruct_pool_va) _createstruct_pool_va = heap_alloc(16u * 48u, true);
        uint32_t cs_va = 0;
        if (_createstruct_pool_va) {
            cs_va = _createstruct_pool_va + ((_createstruct_slot++ & 15u) * 48u);
            wr32(cs_va +  0u, create_param);
            wr32(cs_va +  4u, hinst);
            wr32(cs_va +  8u, hmenu);
            wr32(cs_va + 12u, parent_h);
            wr32(cs_va + 16u, static_cast<uint32_t>(wh));
            wr32(cs_va + 20u, static_cast<uint32_t>(ww));
            wr32(cs_va + 24u, static_cast<uint32_t>(wy));
            wr32(cs_va + 28u, static_cast<uint32_t>(wx));
            wr32(cs_va + 32u, style);
            wr32(cs_va + 36u, title_arg);
            wr32(cs_va + 40u, cls_arg);
            wr32(cs_va + 44u, ex_style);
        }
        regs.rax = hwnd;
        // A visible top-level window may never receive a separate ShowWindow call.
        // Stack callbacks in reverse order so activation follows WM_CREATE and
        // completes before CreateWindowEx returns to the application.
        constexpr uint32_t visible = 0x10000000u, child = 0x40000000u, minimized = 0x20000000u;
        constexpr uint32_t no_activate = 0x08000000u; // WS_EX_NOACTIVATE
        if ((style & (visible | child | minimized)) == visible && !(ex_style & no_activate)) {
            const uint32_t focus[4] = {hwnd, 0x0007u /* WM_SETFOCUS */, _focus_hwnd, 0u};
            const uint32_t active[4] = {hwnd, 0x0006u /* WM_ACTIVATE */, 1u, _active_hwnd == hwnd ? 0u : _active_hwnd};
            const uint32_t app[4] = {hwnd, 0x001Cu /* WM_ACTIVATEAPP */, 1u, 0u};
            const uint32_t size[4] = {hwnd, 0x0005u /* WM_SIZE */, 0u,
                                      ((static_cast<uint32_t>(wh) & 0xFFFFu) << 16) | (static_cast<uint32_t>(ww) & 0xFFFFu)};
            _active_hwnd = _focus_hwnd = hwnd;
            invoke_callback(regs, wndproc, focus, 4u, true);
            invoke_callback(regs, wndproc, active, 4u, true);
            if (!active[3]) invoke_callback(regs, wndproc, app, 4u, true);
            invoke_callback(regs, wndproc, size, 4u, true);
        }
        const uint32_t cb_create[4]   = {hwnd, kWmCreate, 0u, cs_va};
        const uint32_t cb_nccreate[4] = {hwnd, 0x0081u /* WM_NCCREATE */, 0u, cs_va};
        invoke_callback(regs, wndproc, cb_create, 4u, true);
        invoke_callback(regs, wndproc, cb_nccreate, 4u, false);
    }
    return hwnd;
}

uint32_t Win::u32_destroy_window(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t root = arg(regs, 0);
    auto destroy_one = [&](auto&& self, uint32_t hwnd, int depth) -> void {
        if (depth > 16 || !hwnd) return;
        std::vector<uint32_t> kids;
        uint32_t parent_h = 0;
        if (HandleObj* o = get_handle(hwnd, HandleKind::kWindow); o && o->wnd) {
            kids = o->wnd->children;
            o->wnd->children.clear();
            parent_h = o->wnd->parent;
        }
        for (uint32_t ch : kids) self(self, ch, depth + 1);
        if (parent_h) {
            if (HandleObj* po = get_handle(parent_h, HandleKind::kWindow); po && po->wnd) {
                auto& ch = po->wnd->children;
                for (size_t i = 0; i < ch.size(); ++i) {
                    if (ch[i] == hwnd) { ch.erase(ch.begin() + static_cast<ptrdiff_t>(i)); break; }
                }
            }
            if (depth == 0) queue_paint_tree(parent_h);
        }
        if (hwnd == _capture_hwnd) _capture_hwnd = 0;
        if (hwnd == _desktop_hwnd) _desktop_hwnd = 0;
        if (hwnd == _focus_hwnd) _focus_hwnd = 0;
        if (hwnd == _active_hwnd) _active_hwnd = _main_hwnd;
        if (hwnd == _main_hwnd) { _main_hwnd = 0; if (_active_hwnd == hwnd) _active_hwnd = 0; }
        if (auto it = _wnd_props.find(hwnd); it != _wnd_props.end()) {
            _wnd_props_count -= it->second.size();
            _wnd_props.erase(it);
        }
        for (size_t i = 0; i < _timers.size();) {
            if (_timers[i].hwnd == hwnd) _timers.erase(_timers.begin() + static_cast<ptrdiff_t>(i));
            else ++i;
        }
        for (size_t i = 0; i < _msg_queue.size();) {
            if (_msg_queue[i].hwnd == hwnd) erase_msg_at(i);
            else ++i;
        }
        (void)close_handle_kind(hwnd, kind_bit(HandleKind::kWindow));
    };
    destroy_one(destroy_one, root, 0);
    return 1u;
}

uint32_t Win::u32_show_window(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    if (HandleObj* o = get_handle(hwnd, HandleKind::kWindow); o && o->wnd) {
        const bool was_vis = o->wnd->visible;
        o->wnd->visible = arg(regs, 1) != 0;
        if (o->wnd->visible) {
            if (!(o->wnd->style & 0x40000000u /* WS_CHILD */)) {
                _active_hwnd = hwnd;
                // If no child of this top-level window currently has focus, default focus to first WS_TABSTOP child (or hwnd)
                bool focus_inside = (_focus_hwnd == hwnd);
                for (uint32_t ch : o->wnd->children) if (ch == _focus_hwnd) { focus_inside = true; break; }
                if (!focus_inside) {
                    uint32_t first_tab = 0;
                    for (uint32_t ch : o->wnd->children) {
                        if (HandleObj* co = get_handle(ch, HandleKind::kWindow); co && co->wnd && co->wnd->visible && co->wnd->enabled && (co->wnd->style & 0x00010000u /* WS_TABSTOP */)) {
                            first_tab = ch;
                            break;
                        }
                    }
                    _focus_hwnd = first_tab ? first_tab : hwnd;
                }
            }
            const uint32_t t = tick_ms();
            if (!was_vis && !(o->wnd->style & 0x40000000u)) {
                const uint32_t sz_lp = (static_cast<uint32_t>(o->wnd->h & 0xFFFF) << 16) | static_cast<uint32_t>(o->wnd->w & 0xFFFF);
                push_msg({hwnd, 0x0005u /* WM_SIZE */,        0u, sz_lp, t, _cursor_x, _cursor_y, 0});
                push_msg({hwnd, 0x001Cu /* WM_ACTIVATEAPP */, 1u, 0u, t, _cursor_x, _cursor_y, 0});
                push_msg({hwnd, 0x0006u /* WM_ACTIVATE */,    1u, 0u, t, _cursor_x, _cursor_y, 0});
                push_msg({hwnd, 0x0007u /* WM_SETFOCUS */,    0u, 0u, t, _cursor_x, _cursor_y, 0});
                if (_focus_hwnd && _focus_hwnd != hwnd) {
                    push_msg({_focus_hwnd, 0x0007u /* WM_SETFOCUS */, 0u, 0u, t, _cursor_x, _cursor_y, 0});
                }
            }
            queue_paint_tree(hwnd);
        } else if (was_vis && o->wnd->parent) {
            queue_paint_tree(o->wnd->parent);
        }
        return 1u;
    }
    return 0;
}

uint32_t Win::u32_update_window(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0) ? arg(regs, 0) : _main_hwnd;
    if (HandleObj* o = get_handle(hwnd, HandleKind::kWindow); o && o->wnd) {
        queue_paint_tree(hwnd);
        return 1u;
    }
    return 0;
}

bool Win::msg_matches_filter(const WinMsg& m, uint32_t filter_hwnd, uint32_t filter_min, uint32_t filter_max) const {
    if (m.target_tid && (_cur_thread >= _threads.size() || _threads[_cur_thread].tid != m.target_tid)) return false;
    if (m.msg == kWmQuit) return true;
    if (filter_hwnd == 0xFFFFFFFFu && m.hwnd) return false;
    if (filter_hwnd && filter_hwnd != 0xFFFFFFFFu && m.hwnd != filter_hwnd) {
        bool is_desc = false;
        uint32_t cur = m.hwnd;
        for (int d = 0; d < 16 && cur; ++d) {
            const size_t idx = (cur >= 0x104u && (cur & 3u) == 0u) ? ((cur - 0x100u) >> 2) : 0u;
            if (idx == 0 || idx >= _handles.size() || _handles[idx].kind != HandleKind::kWindow || !_handles[idx].wnd) break;
            if (_handles[idx].wnd->parent == filter_hwnd) { is_desc = true; break; }
            cur = _handles[idx].wnd->parent;
        }
        if (!is_desc) return false;
    }
    if (filter_min || filter_max) {
        const uint32_t hi = filter_max ? filter_max : 0xFFFFFFFFu;
        if (m.msg < filter_min || m.msg > hi) return false;
    }
    return true;
}

uint32_t Win::u32_peek_message_a(Machine& machine, abi::x86::VmRegs& regs) {
    pump_window_events_throttled();
    pump_timers();
    mix_dsound_audio();
    if (_dd_present_dirty) present_ddraw_primary();
    const uint32_t msg_va = arg(regs, 0);
    const uint32_t filter_hwnd = arg(regs, 1);
    const uint32_t filter_min = arg(regs, 2);
    const uint32_t filter_max = arg(regs, 3);
    const uint32_t remove = arg(regs, 4);

    size_t match_idx = _msg_queue.size();
    for (size_t i = 0; i < _msg_queue.size(); ++i) {
        if (msg_matches_filter(_msg_queue[i], filter_hwnd, filter_min, filter_max)) { match_idx = i; break; }
    }
    auto has_quit = [&]() -> bool {
        if (_cur_thread < _threads.size() && _threads[_cur_thread].quit_posted) return true;
        return _quit_posted && (_threads.size() <= 1u || _cur_thread == 0u);
    };
    if (match_idx == _msg_queue.size()) {
        if (has_quit() && (!filter_min && !filter_max) && !filter_hwnd) {
            uint32_t qcode = 0u;
            if (_cur_thread < _threads.size() && _threads[_cur_thread].quit_posted) {
                _threads[_cur_thread].quit_posted = false;
                qcode = _threads[_cur_thread].quit_code;
            } else {
                _quit_posted = false;
                qcode = _quit_code;
            }
            const uint32_t qtid = _cur_thread < _threads.size() ? _threads[_cur_thread].tid : 0u;
            const uint32_t qhwnd = (_cur_thread == 0u || _threads.empty()) ? _main_hwnd : 0u;
            push_msg({qhwnd, kWmQuit, qcode, 0, tick_ms(), _cursor_x, _cursor_y, 0, qtid});
            match_idx = _msg_queue.size() - 1u;
        } else {
            if (_threads.size() > 1u) {
                regs.rax = 0u;
                (void)yield_thread(machine, regs, false);
            } else if (++_empty_peeks >= 64u) {
                _empty_peeks = 0u;
                poll(nullptr, 0, 1);
            }
            return 0u;
        }
    }
    _empty_peeks = 0u;
    const WinMsg m = _msg_queue[match_idx];
    if (remove & 1u /* PM_REMOVE */) {
        erase_msg_at(match_idx);
        if (m.msg == kWmKeyDown) {
            _last_key_vk = m.wparam;
            _last_key_ch = m.ch;
        }
    }
    if (msg_va) {
        wr32(msg_va + 0u, m.hwnd);
        wr32(msg_va + 4u, m.msg);
        wr32(msg_va + 8u, m.wparam);
        wr32(msg_va + 12u, m.lparam);
        wr32(msg_va + 16u, m.time);
        wr32(msg_va + 20u, static_cast<uint32_t>(m.pt_x));
        wr32(msg_va + 24u, static_cast<uint32_t>(m.pt_y));
    }
    if ((remove & 1u) && _kbd_hook_va && (m.msg == kWmKeyDown || m.msg == kWmKeyUp)) {
        regs.rax = 1u;
        const uint32_t cb_args[3] = {0u /* HC_ACTION */, m.wparam, m.lparam};
        invoke_callback(regs, _kbd_hook_va, cb_args, 3u, true);
    }
    return 1u;
}

uint32_t Win::u32_get_message_a(Machine& machine, abi::x86::VmRegs& regs) {
    pump_window_events_throttled();
    pump_timers();
    mix_dsound_audio();
    if (_dd_present_dirty) present_ddraw_primary();
    const uint32_t msg_va = arg(regs, 0);
    const uint32_t filter_hwnd = arg(regs, 1);
    const uint32_t filter_min = arg(regs, 2);
    const uint32_t filter_max = arg(regs, 3);
    auto find_match = [&]() -> size_t {
        for (size_t i = 0; i < _msg_queue.size(); ++i) {
            if (msg_matches_filter(_msg_queue[i], filter_hwnd, filter_min, filter_max)) return i;
        }
        return _msg_queue.size();
    };
    auto has_quit = [&]() -> bool {
        if (_cur_thread < _threads.size() && _threads[_cur_thread].quit_posted) return true;
        return _quit_posted && (_threads.size() <= 1u || _cur_thread == 0u);
    };
    size_t idx = find_match();
    while (idx == _msg_queue.size() && !has_quit()) {
        pump_window_events();
        pump_timers();
        mix_dsound_audio();
        if (_dd_present_dirty) present_ddraw_primary();
        idx = find_match();
        if (idx == _msg_queue.size() && !has_quit() && !_mm_timers.empty() && !_in_mm_timer && _cur_thread == 0u) {
            const uint32_t now = tick_ms();
            for (const MmTimer& mt : _mm_timers) {
                if (static_cast<int32_t>(now - mt.next_fire_ms) >= 0) {
                    if (msg_va) {
                        wr32(msg_va + 0u, _main_hwnd);
                        wr32(msg_va + 4u, 0u /* WM_NULL */);
                        wr32(msg_va + 8u, 0u);
                        wr32(msg_va + 12u, 0u);
                        wr32(msg_va + 16u, now);
                        wr32(msg_va + 20u, static_cast<uint32_t>(_cursor_x));
                        wr32(msg_va + 24u, static_cast<uint32_t>(_cursor_y));
                    }
                    return 1u;
                }
            }
        }
        if (idx == _msg_queue.size() && !has_quit() && _threads.size() > 1u) {
            regs.rax = 1u;
            if (yield_thread(machine, regs, false)) {
                if (msg_va) {
                    wr32(msg_va + 0u, _main_hwnd);
                    wr32(msg_va + 4u, 0u /* WM_NULL */);
                    wr32(msg_va + 8u, 0u);
                    wr32(msg_va + 12u, 0u);
                    wr32(msg_va + 16u, tick_ms());
                    wr32(msg_va + 20u, static_cast<uint32_t>(_cursor_x));
                    wr32(msg_va + 24u, static_cast<uint32_t>(_cursor_y));
                }
                return 1u;
            }
        }
        if (idx == _msg_queue.size() && !has_quit()) poll(nullptr, 0, 5);
    }
    if (idx == _msg_queue.size() && has_quit()) {
        uint32_t qcode = 0u;
        if (_cur_thread < _threads.size() && _threads[_cur_thread].quit_posted) {
            _threads[_cur_thread].quit_posted = false;
            qcode = _threads[_cur_thread].quit_code;
        } else {
            _quit_posted = false;
            qcode = _quit_code;
        }
        const uint32_t qtid = _cur_thread < _threads.size() ? _threads[_cur_thread].tid : 0u;
        const uint32_t qhwnd = (_cur_thread == 0u || _threads.empty()) ? _main_hwnd : 0u;
        push_msg({qhwnd, kWmQuit, qcode, 0, tick_ms(), _cursor_x, _cursor_y, 0, qtid});
        idx = _msg_queue.size() - 1u;
    }
    const WinMsg m = _msg_queue[idx];
    erase_msg_at(idx);
    if (m.msg == kWmKeyDown) {
        _last_key_vk = m.wparam;
        _last_key_ch = m.ch;
    }
    if (msg_va) {
        wr32(msg_va + 0u, m.hwnd);
        wr32(msg_va + 4u, m.msg);
        wr32(msg_va + 8u, m.wparam);
        wr32(msg_va + 12u, m.lparam);
        wr32(msg_va + 16u, m.time);
        wr32(msg_va + 20u, static_cast<uint32_t>(m.pt_x));
        wr32(msg_va + 24u, static_cast<uint32_t>(m.pt_y));
    }
    const uint32_t ret = m.msg == kWmQuit ? 0u : 1u;
    if (_kbd_hook_va && (m.msg == kWmKeyDown || m.msg == kWmKeyUp)) {
        regs.rax = ret;
        const uint32_t cb_args[3] = {0u /* HC_ACTION */, m.wparam, m.lparam};
        invoke_callback(regs, _kbd_hook_va, cb_args, 3u, true);
    }
    return ret;
}

uint32_t Win::u32_to_ascii(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t state_va = arg(regs, 2), out = arg(regs, 3);
    const uint8_t* state = state_va ? gptr(state_va, 256u) : _key_state;
    if (!state || !out || !gptr(out, 2u) || (arg(regs, 1) & 0x8000u)) return 0;
    const uint32_t ch = key_ascii(arg(regs, 0), state);
    if (!ch) return 0;
    wr16(out, static_cast<uint16_t>(ch));
    return 1u;
}

uint32_t Win::u32_translate_message(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t msg_va = arg(regs, 0);
    if (msg_va && rd32(msg_va + 4u) == kWmKeyDown) {
        const uint32_t hwnd = rd32(msg_va + 0u);
        const uint32_t vk = rd32(msg_va + 8u);
        uint32_t ch = 0;
        if (vk == _last_key_vk && _last_key_ch != 0) {
            ch = _last_key_ch;
            _last_key_ch = 0;
        } else {
            ch = key_ascii(vk, _key_state);
        }
        if (ch && _msg_queue.size() < 4096u) {
            uint32_t target_tid = 0u;
            if (hwnd) {
                if (HandleObj* o = get_handle(hwnd, HandleKind::kWindow); o && o->wnd) target_tid = o->wnd->owner_tid;
            }
            if (!target_tid && _cur_thread < _threads.size()) target_tid = _threads[_cur_thread].tid;
            _msg_queue.push_front({hwnd, kWmChar, ch, rd32(msg_va + 12u), tick_ms(), _cursor_x, _cursor_y, 0, target_tid});
        }
    }
    return 1u;
}

uint32_t Win::u32_dispatch_message_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t msg_va = arg(regs, 0);
    if (!msg_va) return 0;
    const uint32_t hwnd = rd32(msg_va + 0u), msg = rd32(msg_va + 4u), wp = rd32(msg_va + 8u), lp = rd32(msg_va + 12u);
    if (msg == kWmTimer && lp != 0) {
        const uint32_t cb_args[4] = {hwnd, kWmTimer, wp, tick_ms()};
        invoke_callback(regs, lp, cb_args, 4u, false);
        return 0;
    }
    HandleObj* o = get_handle(hwnd, HandleKind::kWindow);
    if (!o || !o->wnd || !o->wnd->wndproc) return 0;
    if (o->wnd->wndproc == _def_wndproc_va) return def_wndproc_dispatch(regs, hwnd, msg, wp, lp);
    const uint32_t cb_args[4] = {hwnd, msg, wp, lp};
    invoke_callback(regs, o->wnd->wndproc, cb_args, 4u, false);
    return 0;
}

uint32_t Win::u32_send_message_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0), msg = arg(regs, 1), wp = arg(regs, 2), lp = arg(regs, 3);
    HandleObj* o = get_handle(hwnd, HandleKind::kWindow);
    if (!o || !o->wnd) return 0;
    if (!o->wnd->wndproc) {
        // Built-in control (dialog child EDIT/STATIC/BUTTON/PROGRESS)
        for (DialogState& d : _dlg_stack) {
            for (DlgCtrl& c : d.ctrls) {
                if (c.hwnd == hwnd) return handle_ctrl_msg(d, c, msg, wp, lp);
            }
        }
        if (msg == 0x000Cu /* WM_SETTEXT */) { o->wnd->title = read_cstr(lp); return 1u; }
        if (msg == 0x000Du /* WM_GETTEXT */) return write_cstr(lp, wp, o->wnd->title);
        if (msg == 0x000Eu /* WM_GETTEXTLENGTH */) return static_cast<uint32_t>(o->wnd->title.size());
        return 0u;
    }
    if (o->wnd->wndproc == _def_wndproc_va) return def_wndproc_dispatch(regs, hwnd, msg, wp, lp);
    const uint32_t cb_args[4] = {hwnd, msg, wp, lp};
    invoke_callback(regs, o->wnd->wndproc, cb_args, 4u, false);
    return 0;
}

uint32_t Win::u32_post_thread_message_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t tid = arg(regs, 0);
    for (const auto& thread : _threads) {
        if (thread.tid != tid || !thread.alive || thread.exited) continue;
        if (_msg_queue.size() >= 4096u) {
            set_last_error(1816u); // ERROR_NOT_ENOUGH_QUOTA
            return 0;
        }
        push_msg({0, arg(regs, 1), arg(regs, 2), arg(regs, 3), tick_ms(), _cursor_x, _cursor_y, 0, tid});
        return 1;
    }
    set_last_error(1444u); // ERROR_INVALID_THREAD_ID
    return 0;
}

uint32_t Win::u32_post_message_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    const uint32_t target_tid = (!hwnd && _cur_thread < _threads.size()) ? _threads[_cur_thread].tid : 0u;
    push_msg({hwnd, arg(regs, 1), arg(regs, 2), arg(regs, 3), tick_ms(), _cursor_x, _cursor_y, 0, target_tid});
    return 1u;
}

uint32_t Win::u32_post_quit_message(Machine&, abi::x86::VmRegs& regs) {
    if (_cur_thread < _threads.size()) {
        _threads[_cur_thread].quit_posted = true;
        _threads[_cur_thread].quit_code = arg(regs, 0);
    } else {
        _quit_posted = true;
        _quit_code = arg(regs, 0);
    }
    return 0;
}

uint32_t Win::u32_get_client_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t rva = arg(regs, 1);
    int32_t w = static_cast<int32_t>(_dd_width), h = static_cast<int32_t>(_dd_height);
    if (HandleObj* o = get_handle(arg(regs, 0), HandleKind::kWindow); o && o->wnd) { w = o->wnd->w; h = o->wnd->h; }
    if (rva) { wr32(rva, 0); wr32(rva + 4u, 0); wr32(rva + 8u, static_cast<uint32_t>(w)); wr32(rva + 12u, static_cast<uint32_t>(h)); }
    return 1u;
}

void Win::wnd_screen_origin(uint32_t hwnd, int32_t& ox, int32_t& oy) const {
    ox = 0; oy = 0;
    uint32_t cur = hwnd;
    for (int depth = 0; depth < 32 && cur; ++depth) {
        const size_t idx = (cur >= 0x100u && (cur & 3u) == 0u) ? ((cur - 0x100u) >> 2) : 0u;
        if (idx == 0 || idx >= _handles.size() || _handles[idx].kind != HandleKind::kWindow || !_handles[idx].wnd) break;
        const WinWnd& w = *_handles[idx].wnd;
        ox += w.x;
        oy += w.y;
        // Popup owners do not supply a coordinate origin. Only children are relative.
        if (_win16 && !(w.style & 0x40000000u)) break;
        cur = w.parent;
    }
}

uint32_t Win::u32_get_window_rect(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0), rva = arg(regs, 1);
    int32_t ox = 0, oy = 0, w = static_cast<int32_t>(_dd_width), h = static_cast<int32_t>(_dd_height);
    if (HandleObj* o = get_handle(hwnd, HandleKind::kWindow); o && o->wnd) {
        wnd_screen_origin(hwnd, ox, oy);
        w = o->wnd->w;
        h = o->wnd->h;
    }
    if (rva && gptr(rva, 16u)) {
        wr32(rva + 0u, static_cast<uint32_t>(ox));
        wr32(rva + 4u, static_cast<uint32_t>(oy));
        wr32(rva + 8u, static_cast<uint32_t>(ox + w));
        wr32(rva + 12u, static_cast<uint32_t>(oy + h));
    }
    return 1u;
}
uint32_t Win::u32_adjust_window_rect(Machine&, abi::x86::VmRegs&) { return 1u; }

uint32_t Win::u32_get_keyboard_type(Machine&, abi::x86::VmRegs& regs) {
    switch (arg(regs, 0)) {
        case 0: return 4; // Enhanced 101/102-key keyboard
        case 2: return 12; // Function keys
        default: return 0;
    }
}

uint32_t Win::u32_get_system_metrics(Machine&, abi::x86::VmRegs& regs) {
    switch (arg(regs, 0)) {
    case 2u: case 3u: return 16u; // scrollbars
    case 11u: case 12u: return 32u; // icons
    case 0u: return _dd_width;  // SM_CXSCREEN
    case 1u: return _dd_height; // SM_CYSCREEN
    case 19u: return 1u; // SM_MOUSEPRESENT
    case 43u: return 3u; // SM_CMOUSEBUTTONS
    default: return 0u;
    }
}

uint32_t Win::u32_set_keyboard_state(Machine&, abi::x86::VmRegs& r) {
    const uint32_t src = arg(r, 0);
    if (!src || !gptr(src, 256)) return 0;
    memcpy(_key_state, gptr(src, 256), 256);
    return 1;
}

uint32_t Win::u32_vk_key_scan(Machine&, abi::x86::VmRegs& r) {
    const uint32_t c = arg(r, 0) & 255u;
    if (c >= 'a' && c <= 'z') return c - 'a' + 'A';
    if (c >= 'A' && c <= 'Z') return c | 0x100;
    if ((c >= '0' && c <= '9') || c == 8 || c == 9 || c == 13 || c == 27 || c == 32) return c;
    return 0xffffffffu;
}

uint32_t Win::u32_get_keyboard_state(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst = arg(regs, 0);
    if (!dst || !gptr(dst, 256)) return 0;
    pump_window_events_throttled();
    for (uint32_t i = 0; i < 256; ++i) wr8(dst + i, _key_state[i]);
    return 1;
}

uint32_t Win::u32_get_async_key_state(Machine&, abi::x86::VmRegs& regs) {
    pump_window_events_throttled();
    const uint32_t vk = arg(regs, 0) & 0xFFu;
    return (_key_state[vk] & 0x80u) ? 0x8000u : 0u;
}

uint32_t Win::u32_get_cursor_pos(Machine&, abi::x86::VmRegs& regs) {
    pump_window_events_throttled();
    const uint32_t pva = arg(regs, 0);
    if (pva) { wr32(pva, static_cast<uint32_t>(_cursor_x)); wr32(pva + 4u, static_cast<uint32_t>(_cursor_y)); }
    return 1u;
}

uint32_t Win::u32_set_cursor_pos(Machine&, abi::x86::VmRegs& regs) {
    _cursor_warped = _host_x >= 0 && !_absolute_mouse;
    _cursor_x = static_cast<int32_t>(arg(regs, 0));
    _cursor_y = static_cast<int32_t>(arg(regs, 1));
    clamp_cursor();
    return 1u;
}

void Win::sync_pointer() {
    abi::WmReq req{};
    if (_cursor_count < 0 || !_cursor_handle) req.flags |= abi::kWmPointerHidden;
    if (_cursor_clipped) {
        req.flags |= abi::kWmPointerClip;
        req.x = _clip_left;
        req.y = _clip_top;
        req.width = _clip_right - _clip_left;
        req.height = _clip_bottom - _clip_top;
    }
    if (_gl_active) glWindowPointer(req.flags, req.x, req.y, req.width, req.height);
    else if (_window) _window->set_pointer(req);
}

void Win::clamp_cursor() {
    if (!_cursor_clipped) return;
    if (_cursor_x < _clip_left) _cursor_x = _clip_left;
    if (_cursor_y < _clip_top) _cursor_y = _clip_top;
    if (_cursor_x >= _clip_right) _cursor_x = _clip_right - 1;
    if (_cursor_y >= _clip_bottom) _cursor_y = _clip_bottom - 1;
}

uint32_t Win::u32_clip_cursor(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t p = arg(regs, 0);
    if (p) {
        if (!gptr(p, 16u)) return 0u;
        const int32_t left = rd32(p), top = rd32(p+4), right = rd32(p+8), bottom = rd32(p+12);
        if (right <= left || bottom <= top || left < -32768 || top < -32768 || right > 32768 || bottom > 32768) return 0u;
        _clip_left = left;
        _clip_top = top;
        _clip_right = right;
        _clip_bottom = bottom;
    }
    _cursor_clipped = p != 0;
    clamp_cursor();
    sync_pointer();
    return 1u;
}

uint32_t Win::u32_set_cursor(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t prev = _cursor_handle;
    _cursor_handle = arg(regs, 0);
    if ((!prev) != (!_cursor_handle)) sync_pointer();
    return prev;
}

uint32_t Win::u32_show_cursor(Machine&, abi::x86::VmRegs& regs) {
    const bool hidden = _cursor_count < 0;
    _cursor_count += arg(regs, 0) ? 1 : -1;
    if (hidden != (_cursor_count < 0)) sync_pointer();
    return static_cast<uint32_t>(_cursor_count);
}

uint32_t Win::u32_get_dc(Machine&, abi::x86::VmRegs& regs) {
    HandleObj o; o.kind = HandleKind::kDc; o.aux0 = arg(regs, 0);
    return alloc_handle(std::move(o));
}

uint32_t Win::u32_release_dc(Machine&, abi::x86::VmRegs& regs) {
    return close_handle_kind(arg(regs, 1), kind_bit(HandleKind::kDc)) ? 1u : 0u;
}

void Win::present_pic_band(uint32_t y0, uint32_t y1, bool full) {
    if (!_allow_window || !_pic.width || !_pic.height) return;
    if (_paint_depth > 0u) {
        if (full) {
            _paint_dirty_full = true;
        } else {
            if (y0 < _paint_dirty_y0) _paint_dirty_y0 = y0;
            if (y1 > _paint_dirty_y1) _paint_dirty_y1 = y1;
        }
        return;
    }
    if (!_window && Window::possible(_vm.ring())) {
        _window = std::make_unique<Window>(_vm.ring(), _gl_title.empty() ? "vrtl Win32" : _gl_title.c_str());
        full = true;
    }
    if (_window) {
        if (!_window->shown()) full = true;
        _window->show(_pic, false, full ? 0u : y0, full ? ~0u : y1);
    }
}

uint32_t Win::u32_begin_paint(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 0);
    int32_t w = 640, h = 480;
    int32_t ox = 0, oy = 0;
    uint32_t cls_brush = 0;
    if (HandleObj* wo = get_handle(hwnd, HandleKind::kWindow); wo && wo->wnd) {
        w = wo->wnd->w > 0 ? wo->wnd->w : 640;
        h = wo->wnd->h > 0 ? wo->wnd->h : 480;
        if (wo->wnd->parent) wnd_screen_origin(hwnd, ox, oy);
        if (auto cit = _classes.find(wo->wnd->class_name); cit != _classes.end()) cls_brush = cit->second.hbrush;
    }
    const uint32_t prev_w = _pic.width, prev_h = _pic.height;
    ensure_pic(static_cast<uint32_t>(ox + w > 160 ? ox + w : 160),
               static_cast<uint32_t>(oy + h > 120 ? oy + h : 120));
    ++_paint_depth;
    if (prev_w != _pic.width || prev_h != _pic.height) _paint_dirty_full = true;
    if (cls_brush && _pic.width && _pic.height) {
        bool is_null = false;
        const uint32_t cr = resolve_brush_colorref(cls_brush, is_null);
        if (!is_null) {
            const uint32_t argb = 0xFF000000u | ((cr & 0xFFu) << 16) | (cr & 0xFF00u) | ((cr >> 16) & 0xFFu);
            const int32_t x0 = ox < 0 ? 0 : ox;
            const int32_t y0 = oy < 0 ? 0 : oy;
            const int32_t x1 = (ox + w) < static_cast<int32_t>(_pic.width) ? (ox + w) : static_cast<int32_t>(_pic.width);
            const int32_t y1 = (oy + h) < static_cast<int32_t>(_pic.height) ? (oy + h) : static_cast<int32_t>(_pic.height);
            for (int32_t y = y0; y < y1; ++y) {
                uint32_t* row = _pic.pixels.data() + static_cast<size_t>(y) * _pic.width;
                for (int32_t x = x0; x < x1; ++x) row[x] = argb;
            }
            if (y0 < y1) present_pic_band(static_cast<uint32_t>(y0), static_cast<uint32_t>(y1), false);
        }
    }
    HandleObj o; o.kind = HandleKind::kDc; o.aux0 = hwnd;
    const uint32_t hdc = alloc_handle(std::move(o));
    if (const uint32_t ps = arg(regs, 1)) {
        if (uint8_t* p = gptr(ps, 64u)) memset(p, 0, 64u);
        wr32(ps + 0u, hdc);
        wr32(ps + 4u, 1u); // fErase
        wr32(ps + 8u, 0u); // rcPaint.left
        wr32(ps + 12u, 0u); // rcPaint.top
        wr32(ps + 16u, static_cast<uint32_t>(w)); // rcPaint.right
        wr32(ps + 20u, static_cast<uint32_t>(h)); // rcPaint.bottom
    }
    return hdc;
}

uint32_t Win::u32_end_paint(Machine&, abi::x86::VmRegs& regs) {
    if (const uint32_t ps = arg(regs, 1)) (void)close_handle_kind(rd32(ps), kind_bit(HandleKind::kDc));
    if (_paint_depth > 0u) --_paint_depth;
    if (_paint_depth == 0u && _allow_window && _pic.width && _pic.height) {
        const bool full = _paint_dirty_full || _paint_dirty_y0 >= _paint_dirty_y1;
        const uint32_t y0 = full ? 0u : _paint_dirty_y0;
        const uint32_t y1 = full ? ~0u : _paint_dirty_y1;
        _paint_dirty_y0 = ~0u;
        _paint_dirty_y1 = 0u;
        _paint_dirty_full = false;
        present_pic_band(y0, y1, full);
    }
    return 1u;
}

uint32_t Win::u32_set_capture(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t prev = _capture_hwnd;
    _capture_hwnd = arg(regs, 0);
    return prev;
}

uint32_t Win::u32_release_capture(Machine&, abi::x86::VmRegs&) {
    _capture_hwnd = 0u;
    return 1u;
}

uint32_t Win::u32_get_capture(Machine&, abi::x86::VmRegs&) {
    return _capture_hwnd;
}

uint32_t Win::u32_get_active_window(Machine&, abi::x86::VmRegs&) { return _active_hwnd ? _active_hwnd : _main_hwnd; }

uint32_t Win::u32_set_window_long_a(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kWindow);
    if (!o || !o->wnd) return 0;
    const int32_t idx = static_cast<int32_t>(arg(regs, 1));
    const uint32_t val = arg(regs, 2);
    if (idx == -4  /* GWL_WNDPROC */)    { const uint32_t old = o->wnd->wndproc;   o->wnd->wndproc = val;   return old; }
    if (idx == -6  /* GWL_HINSTANCE */)  { const uint32_t old = o->wnd->hinstance; o->wnd->hinstance = val; return old; }
    if (idx == -8  /* GWL_HWNDPARENT */) { const uint32_t old = o->wnd->parent;    o->wnd->parent = val;    return old; }
    if (idx == -12 /* GWL_ID */)         { const uint32_t old = o->wnd->ctrl_id;   o->wnd->ctrl_id = val;   return old; }
    if (idx == -16 /* GWL_STYLE */)      { const uint32_t old = o->wnd->style;     o->wnd->style = val;     return old; }
    if (idx == -20 /* GWL_EXSTYLE */)    { const uint32_t old = o->wnd->ex_style;  o->wnd->ex_style = val;  return old; }
    if (idx == -21 /* GWL_USERDATA */)   { const uint32_t old = o->wnd->user_data; o->wnd->user_data = val; return old; }
    if (idx >= 0 && idx <= 60) {
        uint32_t old = 0;
        memcpy(&old, o->wnd->extra + idx, 4u);
        memcpy(o->wnd->extra + idx, &val, 4u);
        return old;
    }
    return 0;
}

uint32_t Win::u32_get_window_long_a(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(arg(regs, 0), HandleKind::kWindow);
    if (!o || !o->wnd) return 0;
    const int32_t idx = static_cast<int32_t>(arg(regs, 1));
    if (idx == -4)  return o->wnd->wndproc;
    if (idx == -6)  return o->wnd->hinstance;
    if (idx == -8)  return o->wnd->parent;
    if (idx == -12) return o->wnd->ctrl_id;
    if (idx == -16) return o->wnd->style;
    if (idx == -20) return o->wnd->ex_style;
    if (idx == -21) return o->wnd->user_data;
    if (idx >= 0 && idx <= 60) {
        uint32_t v = 0;
        memcpy(&v, o->wnd->extra + idx, 4u);
        return v;
    }
    return 0;
}

uint32_t Win::u32_wsprintf_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst_va = arg(regs, 0), fmt_va = arg(regs, 1);
    const std::string fmt = read_cstr(fmt_va, 1024u);
    const uint32_t ap = static_cast<uint32_t>(regs.rsp) + 12u;
    return write_cstr(dst_va, 1024u, format_printf(fmt, ap));
}

// --- gdi32 ---

uint32_t Win::gdi_get_stock_object(Machine&, abi::x86::VmRegs& regs) { return 0x80000000u | (arg(regs, 0) & 0xFFu); }
uint32_t Win::gdi_create_compat_dc(Machine&, abi::x86::VmRegs&) {
    HandleObj o; o.kind = HandleKind::kDc;
    return alloc_handle(std::move(o));
}
uint32_t Win::gdi_delete_dc(Machine&, abi::x86::VmRegs& regs) { return close_handle_kind(arg(regs, 0), kind_bit(HandleKind::kDc)) ? 1u : 0u; }

uint32_t Win::gdi_create_dib_section(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t bmi = arg(regs, 1), ppv = arg(regs, 3);
    if (!bmi || !gptr(bmi, 40u)) return 0;
    const uint32_t hdr_sz = rd32(bmi + 0u);
    const int32_t w = static_cast<int32_t>(rd32(bmi + 4u));
    const int32_t raw_h = static_cast<int32_t>(rd32(bmi + 8u));
    const bool top_down = raw_h < 0;
    const int64_t h64 = top_down ? -static_cast<int64_t>(raw_h) : static_cast<int64_t>(raw_h);
    const uint16_t raw_bpp = rd16(bmi + 14u);
    const uint16_t bpp = raw_bpp ? raw_bpp : 8u;
    if (w <= 0 || w > 4096 || h64 <= 0 || h64 > 4096) return 0;
    if (bpp != 8u && bpp != 16u && bpp != 24u && bpp != 32u) return 0;
    const uint32_t h = static_cast<uint32_t>(h64);
    const uint32_t pitch = ((static_cast<uint32_t>(w) * bpp + 31u) / 32u) * 4u;
    const uint64_t total = static_cast<uint64_t>(pitch) * h;
    if (total == 0 || total > _arena_size || total > 0xFFFFF000ull) return 0;
    const uint32_t bits = vm_alloc(0, static_cast<uint32_t>(total), 4096u);
    if (!bits) return 0;
    if (ppv) wr32(ppv, bits);

    auto dib = std::make_unique<GdiBitmap>();
    dib->bits_va = bits;
    dib->width = static_cast<uint32_t>(w);
    dib->height = h;
    dib->bpp = bpp;
    dib->pitch = pitch;
    dib->top_down = top_down;
    const uint32_t usage = arg(regs, 2);
    const uint32_t pal_off = (hdr_sz >= 40u && hdr_sz <= 124u) ? hdr_sz : 40u;
    for (uint32_t i = 0; i < 256u; ++i) {
        if (bpp == 8u && usage == 0u /* DIB_RGB_COLORS */ && gptr(bmi + pal_off + i * 4u, 4u)) {
            const uint32_t b = rd8(bmi + pal_off + i * 4u + 0u);
            const uint32_t g = rd8(bmi + pal_off + i * 4u + 1u);
            const uint32_t r = rd8(bmi + pal_off + i * 4u + 2u);
            dib->palette[i] = (r << 16) | (g << 8) | b;
        } else {
            dib->palette[i] = _gdi_palette[i];
        }
    }

    HandleObj o;
    o.kind = HandleKind::kBitmap;
    o.aux0 = bits;
    o.aux1 = static_cast<uint32_t>(w);
    o.aux2 = h;
    o.dib = std::move(dib);
    const uint32_t bh = alloc_handle(std::move(o));
    if (!bh) {
        (void)vm_free(bits);
        return 0;
    }
    return bh;
}

uint32_t Win::gdi_select_object(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0), obj = arg(regs, 1);
    HandleObj* dc = get_handle(hdc, HandleKind::kDc);
    HandleObj* ho = get_handle(obj);
    if (dc && obj >= 0x80000000u && obj <= 0x80000008u) {
        auto& field = obj <= 0x80000005u ? dc->brush_h : dc->pen_h;
        const auto old = field;
        field = obj;
        return old ? old : obj;
    }
    if (dc && ho) {
        if (ho->kind == HandleKind::kBitmap) {
            const uint32_t prev = dc->aux1;
            dc->aux1 = obj;
            return prev ? prev : 1u;
        }
        if (ho->kind == HandleKind::kPalette) {
            const uint32_t prev = dc->aux2;
            dc->aux2 = obj;
            return prev ? prev : 1u;
        }
        if (ho->kind == HandleKind::kFont) {
            const uint32_t prev = dc->font_h;
            dc->font_h = obj;
            return prev ? prev : 1u;
        }
        if (ho->kind == HandleKind::kBrush) {
            const uint32_t prev = dc->brush_h;
            dc->brush_h = obj;
            return prev ? prev : 1u;
        }
        if (ho->kind == HandleKind::kPen) {
            const uint32_t prev = dc->pen_h;
            dc->pen_h = obj;
            return prev ? prev : 1u;
        }
    }
    return obj;
}

uint32_t Win::gdi_delete_object(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = arg(regs, 0);
    for (uint32_t brush : _system_brushes) if (h && h == brush) return 1;
    if (HandleObj* o = get_handle(h, HandleKind::kBitmap); o && o->dib && o->dib->bits_va && o->dib->owns_bits) {
        vm_free(o->dib->bits_va);
    }
    constexpr uint64_t kGdiKinds = kind_bit(HandleKind::kBitmap) | kind_bit(HandleKind::kFont) |
                                   kind_bit(HandleKind::kBrush) | kind_bit(HandleKind::kPen) |
                                   kind_bit(HandleKind::kRegion) | kind_bit(HandleKind::kPalette);
    (void)close_handle_kind(h, kGdiKinds);
    return 1u;
}

void Win::ensure_pic(uint32_t w, uint32_t h) {
    // Win16 windows share the desktop reported by GetSystemMetrics and GetDeviceCaps.
    if (_win16) {
        w = _win16_width;
        h = _win16_height;
        if (!_pic.width) {
            const char* scale = ::getenv("VRTL_WIN_SCALE");
            if (scale && strcmp(scale, "2") == 0) _pic.sx = _pic.sy = 2u;
        }
    }
    if (w < 160u) w = 160u;
    if (h < 120u) h = 120u;
    if (w > 4096u) w = 4096u;
    if (h > 4096u) h = 4096u;
    const uint32_t want_w = w > _pic.width ? w : _pic.width;
    const uint32_t want_h = h > _pic.height ? h : _pic.height;
    if (_pic.format != abi::Fmt2d::kXrgb8888 || _pic.width < want_w || _pic.height < want_h ||
        _pic.pixels.size() != static_cast<size_t>(_pic.width) * _pic.height) {
        std::vector<uint32_t> old = std::move(_pic.pixels);
        const uint32_t ow = _pic.width, oh = _pic.height;
        _pic.format = abi::Fmt2d::kXrgb8888;
        _pic.width = want_w;
        _pic.height = want_h;
        _pic.pixels.assign(static_cast<size_t>(want_w) * want_h, 0xFF000000u);
        if (ow && oh && old.size() == static_cast<size_t>(ow) * oh) {
            const uint32_t cw = ow < want_w ? ow : want_w;
            const uint32_t ch = oh < want_h ? oh : want_h;
            for (uint32_t y = 0; y < ch; ++y) {
                memcpy(_pic.pixels.data() + static_cast<size_t>(y) * want_w,
                       old.data() + static_cast<size_t>(y) * ow, cw * 4u);
            }
        }
    }
}

uint32_t Win::resolve_brush_colorref(uint32_t hbr, bool& is_null) {
    is_null = false;
    if ((hbr & 0xFFFFFF00u) == 0x80000000u) {
        switch (hbr & 0xFFu) {
        case 0u: return 0x00FFFFFFu; // WHITE_BRUSH
        case 1u: return 0x00C0C0C0u; // LTGRAY_BRUSH
        case 2u: return 0x00808080u; // GRAY_BRUSH
        case 3u: return 0x00404040u; // DKGRAY_BRUSH
        case 4u: return 0x00000000u; // BLACK_BRUSH
        case 5u: is_null = true; return 0u; // NULL_BRUSH
        default: return 0x00000000u;
        }
    }
    if (HandleObj* bo = get_handle(hbr, HandleKind::kBrush)) return bo->aux0;
    if (hbr >= 1u && hbr <= 31u) {
        switch (hbr - 1u) {
        case 1u:  return 0x00808000u; // COLOR_BACKGROUND
        case 5u:  return 0x00FFFFFFu; // COLOR_WINDOW
        case 6u:  return 0x00000000u; // COLOR_WINDOWFRAME
        case 7u:  return 0x00000000u; // COLOR_MENUTEXT
        case 8u:  return 0x00000000u; // COLOR_WINDOWTEXT
        case 12u: return 0x00808080u; // COLOR_APPWORKSPACE
        case 13u: return 0x00800000u; // COLOR_HIGHLIGHT
        case 15u: return 0x00C0C0C0u; // COLOR_BTNFACE
        case 16u: return 0x00808080u; // COLOR_BTNSHADOW
        default:  return 0x00C0C0C0u;
        }
    }
    return 0x00000000u;
}

static inline uint32_t eval_rop3(uint32_t rop, uint32_t D, uint32_t S, uint32_t P) {
    const uint8_t r = static_cast<uint8_t>((rop >> 16) & 0xFFu);
    uint32_t out = 0;
    if (r & 0x80u) out |= (P & S & D);
    if (r & 0x40u) out |= (P & S & ~D);
    if (r & 0x20u) out |= (P & ~S & D);
    if (r & 0x10u) out |= (P & ~S & ~D);
    if (r & 0x08u) out |= (~P & S & D);
    if (r & 0x04u) out |= (~P & S & ~D);
    if (r & 0x02u) out |= (~P & ~S & D);
    if (r & 0x01u) out |= (~P & ~S & ~D);
    return 0xFF000000u | (out & 0x00FFFFFFu);
}

void Win::present_gdi_bitmap(const GdiBitmap& src, int32_t dx, int32_t dy, int32_t w, int32_t h, int32_t sx, int32_t sy,
                             uint32_t rop, uint32_t fg_colorref, uint32_t bg_colorref, uint32_t pat_colorref) {
    if (!src.bits_va || w <= 0 || h <= 0) return;
    if (src.width == 0 || src.width > 4096u || src.height == 0 || src.height > 4096u) return;
    if (src.bpp != 8u && src.bpp != 16u && src.bpp != 24u && src.bpp != 32u) return;
    const uint64_t total = static_cast<uint64_t>(src.pitch) * src.height;
    if (total == 0 || total > _arena_size || total > 0xFFFFF000ull) return;
    const uint8_t* sp = gptr(src.bits_va, static_cast<uint32_t>(total));
    if (!sp) return;

    int64_t end_x = static_cast<int64_t>(dx) + w;
    int64_t end_y = static_cast<int64_t>(dy) + h;
    if (!_pic.width && end_x < 640) end_x = 640;
    if (end_x > 4096) end_x = 4096;
    if (!_pic.height && end_y < 480) end_y = 480;
    if (end_y > 4096) end_y = 4096;
    const uint32_t prev_w = _pic.width, prev_h = _pic.height;
    _dd_pic_valid = false;
    ensure_pic(static_cast<uint32_t>(end_x), static_cast<uint32_t>(end_y));
    bool full_dirty = (prev_w != _pic.width || prev_h != _pic.height);

    // Pre-clip source & destination rects
    int64_t cx0 = dx, cy0 = dy, csx = sx, csy = sy, cw = w, ch = h;
    if (csx < 0) { cx0 -= csx; cw += csx; csx = 0; }
    if (csy < 0) { cy0 -= csy; ch += csy; csy = 0; }
    if (cx0 < 0) { csx -= cx0; cw += cx0; cx0 = 0; }
    if (cy0 < 0) { csy -= cy0; ch += cy0; cy0 = 0; }
    if (csx + cw > static_cast<int64_t>(src.width))  cw = static_cast<int64_t>(src.width) - csx;
    if (csy + ch > static_cast<int64_t>(src.height)) ch = static_cast<int64_t>(src.height) - csy;
    if (cx0 + cw > static_cast<int64_t>(_pic.width))  cw = static_cast<int64_t>(_pic.width) - cx0;
    if (cy0 + ch > static_cast<int64_t>(_pic.height)) ch = static_cast<int64_t>(_pic.height) - cy0;
    if (cw <= 0 || ch <= 0) return;

    const int32_t iw = static_cast<int32_t>(cw);
    const int32_t ih = static_cast<int32_t>(ch);
    const uint32_t ux0 = static_cast<uint32_t>(cx0);
    const uint32_t usx = static_cast<uint32_t>(csx);
    const bool is_srccopy = (rop == 0u || rop == 0x00CC0020u);
    const uint32_t pat_rgb = ((pat_colorref & 0xFFu) << 16) | (pat_colorref & 0xFF00u) | ((pat_colorref >> 16) & 0xFFu);
    auto apply_rop = [&](uint32_t dst_px, uint32_t src_px) -> uint32_t {
        return eval_rop3(rop, dst_px & 0x00FFFFFFu, src_px & 0x00FFFFFFu, pat_rgb);
    };

    if (src.bpp == 8u) {
        uint32_t pal32[256];
        if (src.mono) {
            const uint32_t fg = 0xFF000000u | ((fg_colorref & 0xFFu) << 16) | (fg_colorref & 0xFF00u) | ((fg_colorref >> 16) & 0xFFu);
            const uint32_t bg = 0xFF000000u | ((bg_colorref & 0xFFu) << 16) | (bg_colorref & 0xFF00u) | ((bg_colorref >> 16) & 0xFFu);
            pal32[0] = fg;
            for (uint32_t i = 1u; i < 256u; ++i) pal32[i] = bg;
        } else {
            for (uint32_t i = 0; i < 256u; ++i) pal32[i] = 0xFF000000u | src.palette[i];
        }
        for (int32_t y = 0; y < ih; ++y) {
            const uint32_t ry = static_cast<uint32_t>(csy + y);
            const uint32_t src_row = src.top_down ? ry : (src.height - 1u - ry);
            const uint8_t* row = sp + static_cast<size_t>(src_row) * src.pitch + usx;
            uint32_t* dst = _pic.pixels.data() + static_cast<size_t>(cy0 + y) * _pic.width + ux0;
            if (is_srccopy) {
                int32_t x = 0;
                for (; x + 4 <= iw; x += 4) {
                    dst[x + 0] = pal32[row[x + 0]];
                    dst[x + 1] = pal32[row[x + 1]];
                    dst[x + 2] = pal32[row[x + 2]];
                    dst[x + 3] = pal32[row[x + 3]];
                }
                for (; x < iw; ++x) dst[x] = pal32[row[x]];
            } else {
                for (int32_t x = 0; x < iw; ++x) dst[x] = apply_rop(dst[x], pal32[row[x]]);
            }
        }
    } else if (src.bpp == 16u) {
        if (_dd_lut555.empty()) {
            _dd_lut555.resize(32768u);
            for (uint32_t i = 0; i < 32768u; ++i) {
                const uint32_t r5 = (i >> 10) & 0x1Fu, g5 = (i >> 5) & 0x1Fu, b5 = i & 0x1Fu;
                _dd_lut555[i] = 0xFF000000u | (((r5 << 3) | (r5 >> 2)) << 16) | (((g5 << 3) | (g5 >> 2)) << 8) | ((b5 << 3) | (b5 >> 2));
            }
        }
        const uint32_t* const lut = _dd_lut555.data();
        for (int32_t y = 0; y < ih; ++y) {
            const uint32_t ry = static_cast<uint32_t>(csy + y);
            const uint32_t src_row = src.top_down ? ry : (src.height - 1u - ry);
            const uint8_t* row = sp + static_cast<size_t>(src_row) * src.pitch + static_cast<size_t>(usx) * 2u;
            uint32_t* dst = _pic.pixels.data() + static_cast<size_t>(cy0 + y) * _pic.width + ux0;
            if (is_srccopy) {
                for (int32_t x = 0; x < iw; ++x) {
                    uint16_t p = 0;
                    memcpy(&p, row + static_cast<size_t>(x) * 2u, 2u);
                    dst[x] = lut[p & 0x7FFFu];
                }
            } else {
                for (int32_t x = 0; x < iw; ++x) {
                    uint16_t p = 0;
                    memcpy(&p, row + static_cast<size_t>(x) * 2u, 2u);
                    dst[x] = apply_rop(dst[x], lut[p & 0x7FFFu]);
                }
            }
        }
    } else if (src.bpp == 24u) {
        for (int32_t y = 0; y < ih; ++y) {
            const uint32_t ry = static_cast<uint32_t>(csy + y);
            const uint32_t src_row = src.top_down ? ry : (src.height - 1u - ry);
            const uint8_t* row = sp + static_cast<size_t>(src_row) * src.pitch + static_cast<size_t>(usx) * 3u;
            uint32_t* dst = _pic.pixels.data() + static_cast<size_t>(cy0 + y) * _pic.width + ux0;
            for (int32_t x = 0; x < iw; ++x) {
                const uint32_t b = row[static_cast<size_t>(x) * 3u + 0u];
                const uint32_t g = row[static_cast<size_t>(x) * 3u + 1u];
                const uint32_t r = row[static_cast<size_t>(x) * 3u + 2u];
                const uint32_t px = 0xFF000000u | (r << 16) | (g << 8) | b;
                dst[x] = is_srccopy ? px : apply_rop(dst[x], px);
            }
        }
    } else {
        for (int32_t y = 0; y < ih; ++y) {
            const uint32_t ry = static_cast<uint32_t>(csy + y);
            const uint32_t src_row = src.top_down ? ry : (src.height - 1u - ry);
            const uint8_t* row = sp + static_cast<size_t>(src_row) * src.pitch + static_cast<size_t>(usx) * 4u;
            uint32_t* dst = _pic.pixels.data() + static_cast<size_t>(cy0 + y) * _pic.width + ux0;
            for (int32_t x = 0; x < iw; ++x) {
                uint32_t p = 0;
                memcpy(&p, row + static_cast<size_t>(x) * 4u, 4u);
                const uint32_t px = 0xFF000000u | p;
                dst[x] = is_srccopy ? px : apply_rop(dst[x], px);
            }
        }
    }
    present_pic_band(static_cast<uint32_t>(cy0), static_cast<uint32_t>(cy0 + ch), full_dirty);
}

void Win::present_gdi_bitmap_stretch(const GdiBitmap& src, int32_t dx, int32_t dy, int32_t dw, int32_t dh,
                                     int32_t sx, int32_t sy, int32_t sw, int32_t sh) {
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    if (dw == sw && dh == sh) {
        present_gdi_bitmap(src, dx, dy, dw, dh, sx, sy);
        return;
    }
    if (!src.bits_va || src.width == 0 || src.width > 4096u || src.height == 0 || src.height > 4096u) return;
    if (src.bpp != 8u && src.bpp != 16u && src.bpp != 24u && src.bpp != 32u) return;
    const uint64_t total = static_cast<uint64_t>(src.pitch) * src.height;
    if (total == 0 || total > _arena_size || total > 0xFFFFF000ull) return;
    const uint8_t* sp = gptr(src.bits_va, static_cast<uint32_t>(total));
    if (!sp) return;

    int64_t end_x = static_cast<int64_t>(dx) + dw;
    int64_t end_y = static_cast<int64_t>(dy) + dh;
    if (!_pic.width && end_x < 640) end_x = 640;
    if (end_x < 0) end_x = 0;
    if (end_x > 4096) end_x = 4096;
    if (!_pic.height && end_y < 480) end_y = 480;
    if (end_y < 0) end_y = 0;
    if (end_y > 4096) end_y = 4096;
    const uint32_t prev_w = _pic.width, prev_h = _pic.height;
    _dd_pic_valid = false;
    ensure_pic(static_cast<uint32_t>(end_x), static_cast<uint32_t>(end_y));
    const bool full_dirty = (prev_w != _pic.width || prev_h != _pic.height);

    const uint64_t step_x = (static_cast<uint64_t>(static_cast<uint32_t>(sw)) << 16) / static_cast<uint32_t>(dw);
    const uint64_t step_y = (static_cast<uint64_t>(static_cast<uint32_t>(sh)) << 16) / static_cast<uint32_t>(dh);
    const int64_t y_start = dy < 0 ? -static_cast<int64_t>(dy) : 0;
    const int64_t y_end = (static_cast<int64_t>(dy) + dh > static_cast<int64_t>(_pic.height))
                              ? (static_cast<int64_t>(_pic.height) - dy)
                              : static_cast<int64_t>(dh);
    const int64_t x_start = dx < 0 ? -static_cast<int64_t>(dx) : 0;
    const int64_t x_end = (static_cast<int64_t>(dx) + dw > static_cast<int64_t>(_pic.width))
                              ? (static_cast<int64_t>(_pic.width) - dx)
                              : static_cast<int64_t>(dw);
    if (x_start >= x_end || y_start >= y_end) return;

    uint64_t acc_y = static_cast<uint64_t>(y_start) * step_y;
    for (int64_t y = y_start; y < y_end; ++y, acc_y += step_y) {
        const int64_t ry = static_cast<int64_t>(sy) + static_cast<int64_t>(acc_y >> 16);
        if (ry < 0 || ry >= static_cast<int64_t>(src.height)) continue;
        const uint32_t src_row = src.top_down ? static_cast<uint32_t>(ry) : (src.height - 1u - static_cast<uint32_t>(ry));
        const uint8_t* row = sp + static_cast<size_t>(src_row) * src.pitch;
        uint32_t* dst = _pic.pixels.data() + static_cast<size_t>(static_cast<int64_t>(dy) + y) * _pic.width;
        uint64_t acc_x = static_cast<uint64_t>(x_start) * step_x;
        if (src.bpp == 8u) {
            for (int64_t x = x_start; x < x_end; ++x, acc_x += step_x) {
                const int64_t rx = static_cast<int64_t>(sx) + static_cast<int64_t>(acc_x >> 16);
                if (rx >= 0 && rx < static_cast<int64_t>(src.width)) dst[static_cast<size_t>(static_cast<int64_t>(dx) + x)] = 0xFF000000u | src.palette[row[rx]];
            }
        } else if (src.bpp == 16u) {
            for (int64_t x = x_start; x < x_end; ++x, acc_x += step_x) {
                const int64_t rx = static_cast<int64_t>(sx) + static_cast<int64_t>(acc_x >> 16);
                if (rx >= 0 && rx < static_cast<int64_t>(src.width)) {
                    uint16_t p = 0;
                    memcpy(&p, row + static_cast<size_t>(rx) * 2u, 2u);
                    const uint32_t r5 = (p >> 10) & 0x1Fu, g5 = (p >> 5) & 0x1Fu, b5 = p & 0x1Fu;
                    dst[static_cast<size_t>(static_cast<int64_t>(dx) + x)] = 0xFF000000u | (((r5 << 3) | (r5 >> 2)) << 16) | (((g5 << 3) | (g5 >> 2)) << 8) | ((b5 << 3) | (b5 >> 2));
                }
            }
        } else if (src.bpp == 24u) {
            for (int64_t x = x_start; x < x_end; ++x, acc_x += step_x) {
                const int64_t rx = static_cast<int64_t>(sx) + static_cast<int64_t>(acc_x >> 16);
                if (rx >= 0 && rx < static_cast<int64_t>(src.width)) {
                    const uint32_t b = row[static_cast<size_t>(rx) * 3u + 0u];
                    const uint32_t g = row[static_cast<size_t>(rx) * 3u + 1u];
                    const uint32_t r = row[static_cast<size_t>(rx) * 3u + 2u];
                    dst[static_cast<size_t>(static_cast<int64_t>(dx) + x)] = 0xFF000000u | (r << 16) | (g << 8) | b;
                }
            }
        } else {
            for (int64_t x = x_start; x < x_end; ++x, acc_x += step_x) {
                const int64_t rx = static_cast<int64_t>(sx) + static_cast<int64_t>(acc_x >> 16);
                if (rx >= 0 && rx < static_cast<int64_t>(src.width)) {
                    uint32_t p = 0;
                    memcpy(&p, row + static_cast<size_t>(rx) * 4u, 4u);
                    dst[static_cast<size_t>(static_cast<int64_t>(dx) + x)] = 0xFF000000u | (p & 0x00FFFFFFu);
                }
            }
        }
    }
    present_pic_band(static_cast<uint32_t>(static_cast<int64_t>(dy) + y_start),
                     static_cast<uint32_t>(static_cast<int64_t>(dy) + y_end), full_dirty);
}

uint32_t Win::gdi_bit_blt(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst_dc_h = arg(regs, 0);
    int32_t dx              = static_cast<int32_t>(arg(regs, 1));
    int32_t dy              = static_cast<int32_t>(arg(regs, 2));
    int32_t w               = static_cast<int32_t>(arg(regs, 3));
    int32_t h               = static_cast<int32_t>(arg(regs, 4));
    const uint32_t src_dc_h = arg(regs, 5);
    int32_t sx              = static_cast<int32_t>(arg(regs, 6));
    int32_t sy              = static_cast<int32_t>(arg(regs, 7));
    const uint32_t rop      = arg(regs, 8);

    if (w <= 0 || h <= 0) return 1u;

    HandleObj* ddc = get_handle(dst_dc_h, HandleKind::kDc);
    HandleObj* dbmp = (ddc && ddc->aux1) ? get_handle(ddc->aux1, HandleKind::kBitmap) : nullptr;

    // Handle destination-only ROPs (BLACKNESS / WHITENESS / DSTINVERT / PATCOPY / PATINVERT)
    if (rop == 0x00000042u /* BLACKNESS */ || rop == 0x00FF0062u /* WHITENESS */ ||
        rop == 0x00550009u /* DSTINVERT */ || rop == 0x00F00021u /* PATCOPY */ || rop == 0x005A0049u /* PATINVERT */) {
        bool is_null = false;
        const uint32_t pat_cr = ddc ? resolve_brush_colorref(ddc->brush_h, is_null) : 0u;
        const uint32_t pat_argb = 0xFF000000u | ((pat_cr & 0xFFu) << 16) | (pat_cr & 0xFF00u) | ((pat_cr >> 16) & 0xFFu);
        const uint32_t fill32 = (rop == 0x00FF0062u) ? 0xFFFFFFFFu :
                                (rop == 0x00000042u ? 0xFF000000u : pat_argb);
        if (dbmp && dbmp->dib) {
            GdiBitmap& d = *dbmp->dib;
            const uint64_t d_total = static_cast<uint64_t>(d.pitch) * d.height;
            uint8_t* dp = (d_total <= _arena_size && d_total <= 0xFFFFF000ull) ? gptr(d.bits_va, static_cast<uint32_t>(d_total)) : nullptr;
            if (dp) {
                int64_t x0 = dx < 0 ? 0 : dx;
                int64_t y0 = dy < 0 ? 0 : dy;
                int64_t x1 = static_cast<int64_t>(dx) + w; if (x1 > static_cast<int64_t>(d.width)) x1 = d.width;
                int64_t y1 = static_cast<int64_t>(dy) + h; if (y1 > static_cast<int64_t>(d.height)) y1 = d.height;
                for (int64_t y = y0; y < y1; ++y) {
                    const uint32_t dr = d.top_down ? static_cast<uint32_t>(y) : (d.height - 1u - static_cast<uint32_t>(y));
                    uint8_t* row = dp + static_cast<size_t>(dr) * d.pitch;
                    if (d.bpp == 32u) {
                        for (int64_t x = x0; x < x1; ++x) {
                            uint32_t px = fill32;
                            if (rop == 0x00550009u || rop == 0x005A0049u) {
                                uint32_t cur = 0; memcpy(&cur, row + static_cast<size_t>(x) * 4u, 4u);
                                px = (rop == 0x00550009u) ? (0xFF000000u | (~cur & 0x00FFFFFFu))
                                                          : (0xFF000000u | ((cur ^ pat_argb) & 0x00FFFFFFu));
                            }
                            memcpy(row + static_cast<size_t>(x) * 4u, &px, 4u);
                        }
                    } else if (x1 > x0) {
                        const uint8_t fill8 = (rop == 0x00FF0062u) ? 0xFFu : 0x00u;
                        const size_t by = d.bpp / 8u;
                        if (by > 0) memset(row + static_cast<size_t>(x0) * by, fill8, static_cast<size_t>(x1 - x0) * by);
                    }
                }
            }
        } else {
            int32_t ox = 0, oy = 0;
            if (ddc && ddc->aux0) {
                if (HandleObj* wo = get_handle(ddc->aux0, HandleKind::kWindow); wo && wo->wnd && wo->wnd->parent) wnd_screen_origin(ddc->aux0, ox, oy);
            }
            ensure_pic(static_cast<uint32_t>(dx + ox + w > 640 ? dx + ox + w : 640), static_cast<uint32_t>(dy + oy + h > 480 ? dy + oy + h : 480));
            const int64_t x0 = (static_cast<int64_t>(dx) + ox) < 0 ? 0 : (static_cast<int64_t>(dx) + ox);
            const int64_t y0 = (static_cast<int64_t>(dy) + oy) < 0 ? 0 : (static_cast<int64_t>(dy) + oy);
            int64_t x1 = static_cast<int64_t>(dx) + ox + w; if (x1 > static_cast<int64_t>(_pic.width)) x1 = _pic.width;
            int64_t y1 = static_cast<int64_t>(dy) + oy + h; if (y1 > static_cast<int64_t>(_pic.height)) y1 = _pic.height;
            for (int64_t y = y0; y < y1; ++y) {
                uint32_t* row = _pic.pixels.data() + static_cast<size_t>(y) * _pic.width;
                for (int64_t x = x0; x < x1; ++x) {
                    if (rop == 0x00550009u) row[x] = 0xFF000000u | (~row[x] & 0x00FFFFFFu);
                    else if (rop == 0x005A0049u) row[x] = 0xFF000000u | ((row[x] ^ pat_argb) & 0x00FFFFFFu);
                    else row[x] = fill32;
                }
            }
            if (_allow_window && _window && x0 < x1 && y0 < y1) _window->show(_pic, false, static_cast<uint32_t>(y0), static_cast<uint32_t>(y1));
        }
        return 1u;
    }

    HandleObj* sdc = get_handle(src_dc_h, HandleKind::kDc);
    HandleObj* sbmp = (sdc && sdc->aux1) ? get_handle(sdc->aux1, HandleKind::kBitmap) : nullptr;
    if (!sbmp || !sbmp->dib) return 1u;

    if (dbmp && dbmp->dib) {
        // Memory DC -> Memory DC copy (same-bpp fast path + cross-bpp + ROPs)
        const GdiBitmap& s = *sbmp->dib;
        GdiBitmap& d = *dbmp->dib;
        const uint64_t s_total = static_cast<uint64_t>(s.pitch) * s.height;
        const uint64_t d_total = static_cast<uint64_t>(d.pitch) * d.height;
        if (s_total > _arena_size || d_total > _arena_size || s_total > 0xFFFFF000ull || d_total > 0xFFFFF000ull) return 1u;
        const uint8_t* sp = gptr(s.bits_va, static_cast<uint32_t>(s_total));
        uint8_t* dp = gptr(d.bits_va, static_cast<uint32_t>(d_total));
        if (sp && dp) {
            int64_t cx0 = dx, cy0 = dy, csx = sx, csy = sy, cw = w, ch = h;
            if (csx < 0) { cx0 -= csx; cw += csx; csx = 0; }
            if (csy < 0) { cy0 -= csy; ch += csy; csy = 0; }
            if (cx0 < 0) { csx -= cx0; cw += cx0; cx0 = 0; }
            if (cy0 < 0) { csy -= cy0; ch += cy0; cy0 = 0; }
            if (csx + cw > static_cast<int64_t>(s.width))  cw = static_cast<int64_t>(s.width) - csx;
            if (csy + ch > static_cast<int64_t>(s.height)) ch = static_cast<int64_t>(s.height) - csy;
            if (cx0 + cw > static_cast<int64_t>(d.width))  cw = static_cast<int64_t>(d.width) - cx0;
            if (cy0 + ch > static_cast<int64_t>(d.height)) ch = static_cast<int64_t>(d.height) - cy0;
            if (cw > 0 && ch > 0) {
                const bool is_srccopy = (rop == 0u || rop == 0x00CC0020u);
                const bool rev_y = (s.bits_va == d.bits_va && s.top_down == d.top_down && cy0 > csy);
                const int64_t y_beg = rev_y ? (ch - 1) : 0;
                const int64_t y_end = rev_y ? -1 : ch;
                const int64_t y_step = rev_y ? -1 : 1;
                if (d.bpp == s.bpp && is_srccopy) {
                    const size_t by = s.bpp / 8u;
                    const size_t row_bytes = static_cast<size_t>(cw) * by;
                    for (int64_t y = y_beg; y != y_end; y += y_step) {
                        const uint32_t ry = static_cast<uint32_t>(csy + y);
                        const uint32_t ty = static_cast<uint32_t>(cy0 + y);
                        const uint32_t sr = s.top_down ? ry : (s.height - 1u - ry);
                        const uint32_t dr = d.top_down ? ty : (d.height - 1u - ty);
                        memmove(dp + static_cast<size_t>(dr) * d.pitch + static_cast<size_t>(cx0) * by,
                                sp + static_cast<size_t>(sr) * s.pitch + static_cast<size_t>(csx) * by,
                                row_bytes);
                    }
                } else if (d.bpp == 32u) {
                    bool pat_null = false;
                    const uint32_t pat_cr = ddc ? resolve_brush_colorref(ddc->brush_h, pat_null) : 0u;
                    const uint32_t pat_rgb = ((pat_cr & 0xFFu) << 16) | (pat_cr & 0xFF00u) | ((pat_cr >> 16) & 0xFFu);
                    auto apply_rop = [&](uint32_t dst_rgb, uint32_t src_rgb) -> uint32_t {
                        return eval_rop3(rop, dst_rgb & 0x00FFFFFFu, src_rgb & 0x00FFFFFFu, pat_rgb);
                    };
                    for (int64_t y = y_beg; y != y_end; y += y_step) {
                        const uint32_t ry = static_cast<uint32_t>(csy + y);
                        const uint32_t ty = static_cast<uint32_t>(cy0 + y);
                        const uint32_t sr = s.top_down ? ry : (s.height - 1u - ry);
                        const uint32_t dr = d.top_down ? ty : (d.height - 1u - ty);
                        const uint8_t* srow = sp + static_cast<size_t>(sr) * s.pitch;
                        uint8_t* drow = dp + static_cast<size_t>(dr) * d.pitch;
                        const bool rev_x = (s.bits_va == d.bits_va && sr == dr && cx0 > csx);
                        const int64_t x_beg = rev_x ? (cw - 1) : 0;
                        const int64_t x_end = rev_x ? -1 : cw;
                        const int64_t x_step = rev_x ? -1 : 1;
                        for (int64_t x = x_beg; x != x_end; x += x_step) {
                            const size_t sxp = static_cast<size_t>(csx + x);
                            const size_t dxp = static_cast<size_t>(cx0 + x);
                            uint32_t src_rgb = 0;
                            if (s.bpp == 8u) {
                                if (s.mono) {
                                    const uint32_t cr = srow[sxp] ? (ddc ? ddc->bk_color : 0x00FFFFFFu) : (ddc ? ddc->text_color : 0u);
                                    src_rgb = ((cr & 0xFFu) << 16) | (cr & 0xFF00u) | ((cr >> 16) & 0xFFu);
                                } else {
                                    src_rgb = s.palette[srow[sxp]];
                                }
                            } else if (s.bpp == 16u) {
                                uint16_t p16 = 0; memcpy(&p16, srow + sxp * 2u, 2u);
                                const uint32_t r5 = (p16 >> 10) & 31u, g5 = (p16 >> 5) & 31u, b5 = p16 & 31u;
                                src_rgb = (((r5 << 3) | (r5 >> 2)) << 16) | (((g5 << 3) | (g5 >> 2)) << 8) | ((b5 << 3) | (b5 >> 2));
                            } else if (s.bpp == 24u) {
                                src_rgb = (static_cast<uint32_t>(srow[sxp * 3u + 2u]) << 16) |
                                          (static_cast<uint32_t>(srow[sxp * 3u + 1u]) << 8) |
                                          srow[sxp * 3u + 0u];
                            } else {
                                memcpy(&src_rgb, srow + sxp * 4u, 4u);
                            }
                            uint32_t out_px = 0;
                            if (is_srccopy) {
                                out_px = 0xFF000000u | (src_rgb & 0x00FFFFFFu);
                            } else {
                                uint32_t dst_px = 0; memcpy(&dst_px, drow + dxp * 4u, 4u);
                                out_px = apply_rop(dst_px, src_rgb);
                            }
                            memcpy(drow + dxp * 4u, &out_px, 4u);
                        }
                    }
                } else if (d.bpp == s.bpp && d.bpp == 8u) {
                    for (int64_t y = y_beg; y != y_end; y += y_step) {
                        const uint32_t ry = static_cast<uint32_t>(csy + y);
                        const uint32_t ty = static_cast<uint32_t>(cy0 + y);
                        const uint32_t sr = s.top_down ? ry : (s.height - 1u - ry);
                        const uint32_t dr = d.top_down ? ty : (d.height - 1u - ty);
                        const uint8_t* srow = sp + static_cast<size_t>(sr) * s.pitch + static_cast<size_t>(csx);
                        uint8_t* drow = dp + static_cast<size_t>(dr) * d.pitch + static_cast<size_t>(cx0);
                        const bool rev_x = (s.bits_va == d.bits_va && sr == dr && cx0 > csx);
                        const int64_t x_beg = rev_x ? (cw - 1) : 0;
                        const int64_t x_end = rev_x ? -1 : cw;
                        const int64_t x_step = rev_x ? -1 : 1;
                        for (int64_t x = x_beg; x != x_end; x += x_step) {
                            if (rop == 0x008800C6u) drow[x] &= srow[x];
                            else if (rop == 0x00EE0086u) drow[x] |= srow[x];
                            else if (rop == 0x00660046u) drow[x] ^= srow[x];
                            else drow[x] = srow[x];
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
    bool pat_null = false;
    const uint32_t pat_cr = ddc ? resolve_brush_colorref(ddc->brush_h, pat_null) : 0u;
    present_gdi_bitmap(*sbmp->dib, dx + ox, dy + oy, w, h, sx, sy, rop,
                       ddc ? ddc->text_color : 0u, ddc ? ddc->bk_color : 0x00FFFFFFu, pat_cr);
    return 1u;
}
uint32_t Win::gdi_get_device_caps(Machine&, abi::x86::VmRegs& regs) {
    switch (arg(regs, 1)) {
    case 2u:  return 2u;         // DT_RASDISPLAY
    case 8u:  return _dd_width;  // HORZRES
    case 10u: return _dd_height; // VERTRES
    case 12u: return _dd_bpp;    // BITSPIXEL
    case 14u: return 1u;         // PLANES
    case 24u: return 256u;       // NUMCOLORS
    case 88u: case 90u: return 96u; // LOGPIXELSX, LOGPIXELSY
    default:  return 0u;
    }
}

// --- winmm ---

uint32_t Win::mm_time_get_time(Machine&, abi::x86::VmRegs&) { return tick_ms(); }
uint32_t Win::mm_mci_send_command_a(Machine&, abi::x86::VmRegs&) { return 0u; }

uint32_t Win::mm_wave_out_get_position(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t mmt = arg(regs, 1);
    uint32_t cb = arg(regs, 2);
    if (cb > 64u) cb = 64u;
    if (mmt && cb) {
        if (uint8_t* p = gptr(mmt, cb)) memset(p, 0, cb);
    }
    return 0u;
}

uint32_t Win::mm_wave_out_get_dev_caps_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t caps = arg(regs, 1);
    uint32_t cb = arg(regs, 2);
    if (cb > 64u) cb = 64u;
    if (caps && cb) {
        if (uint8_t* p = gptr(caps, cb)) memset(p, 0, cb);
        if (cb >= 40u) write_cstr(caps + 8u, 32u, "vrtl WaveOut");
        if (cb >= 44u) wr32(caps + 40u, 0x0FFFu); // dwFormats
        if (cb >= 46u) wr16(caps + 44u, 2u);      // wChannels
    }
    return 0u;
}

uint32_t Win::mm_joy_get_pos(Machine&, abi::x86::VmRegs&) {
    return 165u; // JOYERR_UNPLUGGED
}

// --- wsock32 / ws2_32 ---

uint32_t Win::ws_startup(Machine&, abi::x86::VmRegs& regs) {
    const char* offline = ::getenv("VRTL_WIN_OFFLINE_WSA2");
    const uint16_t req = static_cast<uint16_t>(arg(regs, 0));
    const bool wsa2 = offline && strcmp(offline, "1") == 0 && (req & 0xFFu) >= 2u;
    const uint16_t ver = wsa2 ? (req <= 0x0202u ? req : 0x0202u) : 0x0101u;
    const uint32_t data = arg(regs, 1);
    if (data && gptr(data, 400u)) {
        memset(gptr(data, 400u), 0, 400u);
        wr16(data + 0u, ver);
        wr16(data + 2u, wsa2 ? 0x0202u : 0x0101u);
        write_cstr(data + 4u, 257u, wsa2 ? "krnl vrtl WinSock 2.2 (offline)" : "krnl vrtl WinSock 1.1");
        write_cstr(data + 261u, 129u, "Running");
    } else if (data && gptr(data, 16u)) {
        wr16(data + 0u, ver);
        wr16(data + 2u, wsa2 ? 0x0202u : 0x0101u);
        write_cstr(data + 4u, 12u, wsa2 ? "WinSock 2.2" : "WinSock 1.1");
    }
    return 0u;
}
uint32_t Win::ws_unsupported(Machine&, abi::x86::VmRegs&) {
    _wsa_error = 10013u; // WSAEACCES (offline)
    return 0xFFFFFFFFu;
}
uint32_t Win::ws_cleanup(Machine&, abi::x86::VmRegs&) { return 0u; }
uint32_t Win::ws_get_last_error(Machine&, abi::x86::VmRegs&) { return _wsa_error; }

int Win::get_socket_fd(uint32_t h) {
    HandleObj* o = get_handle(h, HandleKind::kSocket);
    if (!o || o->fd < 0) {
        _wsa_error = 10038u; // WSAENOTSOCK
        return -1;
    }
    return o->fd;
}

namespace {

uint32_t errno_to_wsa(int e) {
    switch (e) {
    case 0:             return 0u;
    case EINTR:         return 10004u; // WSAEINTR
    case EBADF:         return 10009u; // WSAEBADF
    case EACCES:        return 10013u; // WSAEACCES
    case EFAULT:        return 10014u; // WSAEFAULT
    case EINVAL:        return 10022u; // WSAEINVAL
    case EMFILE:
    case ENFILE:        return 10024u; // WSAEMFILE
    case EAGAIN:        return 10035u; // WSAEWOULDBLOCK
    case EINPROGRESS:   return 10036u; // WSAEINPROGRESS
    case EMSGSIZE:      return 10040u; // WSAEMSGSIZE
    case EOPNOTSUPP:    return 10045u; // WSAEOPNOTSUPP
    case EAFNOSUPPORT:  return 10047u; // WSAEAFNOSUPPORT
    case EADDRINUSE:    return 10048u; // WSAEADDRINUSE
    case EADDRNOTAVAIL: return 10049u; // WSAEADDRNOTAVAIL
    case ENETDOWN:      return 10050u; // WSAENETDOWN
    case ENETUNREACH:   return 10051u; // WSAENETUNREACH
    case ECONNRESET:    return 10054u; // WSAECONNRESET
    case ENOBUFS:       return 10055u; // WSAENOBUFS
    case EISCONN:       return 10056u; // WSAEISCONN
    case ENOTCONN:      return 10057u; // WSAENOTCONN
    case ETIMEDOUT:     return 10060u; // WSAETIMEDOUT
    case ECONNREFUSED:  return 10061u; // WSAECONNREFUSED
    case EHOSTUNREACH:  return 10065u; // WSAEHOSTUNREACH
    default:            return 10022u; // WSAEINVAL
    }
}

bool parse_guest_sockaddr_in(const Win& w, uint32_t sa_va, uint32_t len, sockaddr_in& out) {
    if (len < sizeof(sockaddr_in) || len > sizeof(sockaddr_storage)) return false;
    const uint8_t* p = w.gptr(sa_va, len);
    if (!p) return false;
    memset(&out, 0, sizeof(out));
    memcpy(&out, p, sizeof(sockaddr_in));
    return out.sin_family == AF_INET;
}

} // namespace

uint32_t Win::ws_socket(Machine&, abi::x86::VmRegs& regs) {
    const int af    = static_cast<int>(arg(regs, 0));
    const int type  = static_cast<int>(arg(regs, 1));
    const int proto = static_cast<int>(arg(regs, 2));
    if (af != AF_INET || (type != SOCK_STREAM && type != SOCK_DGRAM)) {
        _wsa_error = 10047u; // WSAEAFNOSUPPORT
        return 0xFFFFFFFFu;
    }
    if (proto != 0 &&
        !((type == SOCK_STREAM && proto == IPPROTO_TCP) || (type == SOCK_DGRAM && proto == IPPROTO_UDP))) {
        _wsa_error = 10043u; // WSAEPROTONOSUPPORT
        return 0xFFFFFFFFu;
    }
    int fd = ::socket(AF_INET, type | SOCK_CLOEXEC, proto);
    if (fd < 0 && errno == EINVAL) {
        fd = ::socket(AF_INET, type, proto);
        if (fd >= 0) (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    if (fd < 0) {
        _wsa_error = errno_to_wsa(errno);
        return 0xFFFFFFFFu;
    }
    HandleObj o;
    o.kind = HandleKind::kSocket;
    o.fd = fd;
    const uint32_t h = alloc_handle(std::move(o));
    if (!h) {
        ::close(fd);
        _wsa_error = 10024u; // WSAEMFILE
        return 0xFFFFFFFFu;
    }
    _wsa_error = 0u;
    return h;
}
uint32_t Win::ws_closesocket(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = arg(regs, 0);
    if (!get_handle(h, HandleKind::kSocket)) {
        _wsa_error = 10038u; // WSAENOTSOCK
        return 0xFFFFFFFFu;
    }
    return close_handle(h) ? 0u : 0xFFFFFFFFu;
}
uint32_t Win::ws_bind(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    sockaddr_in sin{};
    if (!parse_guest_sockaddr_in(*this, arg(regs, 1), arg(regs, 2), sin)) {
        _wsa_error = 10022u; // WSAEINVAL
        return 0xFFFFFFFFu;
    }
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0) {
        _wsa_error = errno_to_wsa(errno);
        return 0xFFFFFFFFu;
    }
    return 0u;
}
uint32_t Win::ws_listen(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    if (::listen(fd, static_cast<int>(arg(regs, 1))) != 0) {
        _wsa_error = errno_to_wsa(errno);
        return 0xFFFFFFFFu;
    }
    return 0u;
}
uint32_t Win::ws_accept(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    sockaddr_storage ss{};
    socklen_t sl = sizeof(ss);
    int cfd = ::accept4(fd, reinterpret_cast<sockaddr*>(&ss), &sl, SOCK_CLOEXEC);
    if (cfd < 0 && errno == ENOSYS) {
        cfd = ::accept(fd, reinterpret_cast<sockaddr*>(&ss), &sl);
        if (cfd >= 0) (void)::fcntl(cfd, F_SETFD, FD_CLOEXEC);
    }
    if (cfd < 0) {
        _wsa_error = errno_to_wsa(errno);
        return 0xFFFFFFFFu;
    }
    HandleObj o;
    o.kind = HandleKind::kSocket;
    o.fd = cfd;
    const uint32_t ch = alloc_handle(std::move(o));
    if (!ch) {
        ::close(cfd);
        _wsa_error = 10024u;
        return 0xFFFFFFFFu;
    }
    if (const uint32_t ava = arg(regs, 1), lva = arg(regs, 2); ava && lva) {
        const uint32_t cap = rd32(lva);
        const uint32_t n = sl < cap ? sl : cap;
        if (uint8_t* dst = gptr(ava, n)) memcpy(dst, &ss, n);
        wr32(lva, n);
    }
    return ch;
}
uint32_t Win::ws_connect(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    sockaddr_in sin{};
    if (!parse_guest_sockaddr_in(*this, arg(regs, 1), arg(regs, 2), sin)) {
        _wsa_error = 10022u;
        return 0xFFFFFFFFu;
    }
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0) {
        _wsa_error = errno_to_wsa(errno);
        return 0xFFFFFFFFu;
    }
    return 0u;
}
uint32_t Win::ws_send(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    const uint32_t len = arg(regs, 2);
    const uint8_t* p = len ? gptr(arg(regs, 1), len) : nullptr;
    if (len && !p) return 0xFFFFFFFFu;
    const ssize_t n = len ? ::send(fd, p, len, 0) : 0;
    if (n < 0) { _wsa_error = errno_to_wsa(errno); return 0xFFFFFFFFu; }
    return static_cast<uint32_t>(n);
}
uint32_t Win::ws_recv(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    const uint32_t len = arg(regs, 2);
    uint8_t* p = len ? gptr(arg(regs, 1), len) : nullptr;
    if (len && !p) return 0xFFFFFFFFu;
    const int flags = (arg(regs, 3) & 0x2u /* MSG_PEEK */) ? MSG_PEEK : 0;
    const ssize_t n = len ? ::recv(fd, p, len, flags) : 0;
    if (n < 0) { _wsa_error = errno_to_wsa(errno); return 0xFFFFFFFFu; }
    return static_cast<uint32_t>(n);
}
uint32_t Win::ws_sendto(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    const uint32_t len = arg(regs, 2);
    const uint8_t* p = len ? gptr(arg(regs, 1), len) : nullptr;
    if (len && !p) return 0xFFFFFFFFu;
    sockaddr_in sin{};
    if (!parse_guest_sockaddr_in(*this, arg(regs, 4), arg(regs, 5), sin)) {
        _wsa_error = 10022u;
        return 0xFFFFFFFFu;
    }
    const ssize_t n = ::sendto(fd, p, len, 0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
    if (n < 0) { _wsa_error = errno_to_wsa(errno); return 0xFFFFFFFFu; }
    return static_cast<uint32_t>(n);
}
uint32_t Win::ws_recvfrom(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    const uint32_t len = arg(regs, 2);
    uint8_t* p = len ? gptr(arg(regs, 1), len) : nullptr;
    if (len && !p) return 0xFFFFFFFFu;
    const int flags = (arg(regs, 3) & 0x2u /* MSG_PEEK */) ? MSG_PEEK : 0;
    sockaddr_storage ss{};
    socklen_t sl = sizeof(ss);
    const ssize_t n = ::recvfrom(fd, p, len, flags, reinterpret_cast<sockaddr*>(&ss), &sl);
    if (n < 0) { _wsa_error = errno_to_wsa(errno); return 0xFFFFFFFFu; }
    if (const uint32_t fva = arg(regs, 4), lva = arg(regs, 5); fva && lva) {
        const uint32_t cap = rd32(lva), cpy = sl < cap ? sl : cap;
        if (uint8_t* dst = gptr(fva, cpy)) memcpy(dst, &ss, cpy);
        wr32(lva, cpy);
    }
    return static_cast<uint32_t>(n);
}
uint32_t Win::ws_select(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t rd_va = arg(regs, 1);
    const uint32_t wr_va = arg(regs, 2);
    const uint32_t ex_va = arg(regs, 3);
    const uint32_t tv_va = arg(regs, 4);

    struct SelItem { uint32_t h; int fd; short ev; };
    std::vector<SelItem> items;
    auto add_set = [&](uint32_t set_va, short ev) {
        if (!set_va || !gptr(set_va, 4u)) return;
        uint32_t cnt = rd32(set_va);
        if (cnt > 64u) cnt = 64u;
        for (uint32_t i = 0; i < cnt; ++i) {
            const uint32_t h = rd32(set_va + 4u + i * 4u);
            const int fd = get_socket_fd(h);
            if (fd < 0) continue;
            bool found = false;
            for (SelItem& it : items) {
                if (it.h == h) { it.ev = static_cast<short>(it.ev | ev); found = true; break; }
            }
            if (!found) items.push_back({h, fd, ev});
        }
    };
    add_set(rd_va, POLLIN);
    add_set(wr_va, POLLOUT);
    add_set(ex_va, 0);

    int timeout_ms = 0;
    if (tv_va && gptr(tv_va, 8u)) {
        const int32_t sec = static_cast<int32_t>(rd32(tv_va + 0u));
        const int32_t usec = static_cast<int32_t>(rd32(tv_va + 4u));
        if (sec < 0 || usec < 0) { _wsa_error = 10022u; return 0xFFFFFFFFu; }
        const int64_t ms = static_cast<int64_t>(sec) * 1000 + (usec + 999) / 1000;
        timeout_ms = ms > 50 ? 50 : static_cast<int>(ms);
    } else {
        timeout_ms = 20;
    }

    std::vector<pollfd> pfds(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        pfds[i].fd = items[i].fd;
        pfds[i].events = items[i].ev;
        pfds[i].revents = 0;
    }
    const int rc = pfds.empty() ? 0 : ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), timeout_ms);
    if (rc < 0) {
        _wsa_error = errno_to_wsa(errno);
        return 0xFFFFFFFFu;
    }

    uint32_t total = 0;
    auto write_set = [&](uint32_t set_va, short mask) {
        if (!set_va || !gptr(set_va, 4u)) return;
        uint32_t out_cnt = 0;
        for (size_t i = 0; i < items.size() && out_cnt < 64u; ++i) {
            if ((items[i].ev & mask) && (pfds[i].revents & mask)) {
                wr32(set_va + 4u + out_cnt * 4u, items[i].h);
                ++out_cnt;
                ++total;
            }
        }
        wr32(set_va, out_cnt);
    };
    write_set(rd_va, POLLIN);
    write_set(wr_va, POLLOUT);
    if (ex_va && gptr(ex_va, 4u)) wr32(ex_va, 0u);
    return total;
}
uint32_t Win::ws_ioctlsocket(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    const uint32_t cmd = arg(regs, 1);
    const uint32_t argp = arg(regs, 2);
    if (!argp || !gptr(argp, 4u)) { _wsa_error = 10014u; return 0xFFFFFFFFu; }
    constexpr uint32_t kWinFionbio  = 0x8004667Eu;
    constexpr uint32_t kWinFionread = 0x4004667Fu;
    if (cmd == kWinFionbio) {
        const uint32_t nb = rd32(argp);
        const int fl = ::fcntl(fd, F_GETFL);
        if (fl < 0 || ::fcntl(fd, F_SETFL, nb ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK)) < 0) {
            _wsa_error = errno_to_wsa(errno);
            return 0xFFFFFFFFu;
        }
        return 0u;
    }
    if (cmd == kWinFionread) {
        int avail = 0;
        if (::ioctl(fd, FIONREAD, &avail) != 0) avail = 0;
        wr32(argp, avail > 0 ? static_cast<uint32_t>(avail) : 0u);
        return 0u;
    }
    _wsa_error = 10022u;
    return 0xFFFFFFFFu;
}
uint32_t Win::ws_setsockopt(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    const uint32_t wlevel = arg(regs, 1);
    const uint32_t wopt   = arg(regs, 2);
    const uint32_t val_va = arg(regs, 3);
    const uint32_t vlen   = arg(regs, 4);
    if (vlen > 64u || (vlen && !gptr(val_va, vlen))) { _wsa_error = 10014u; return 0xFFFFFFFFu; }
    if (wlevel == 0xFFFFu /* Win32 SOL_SOCKET */) {
        int hopt = -1;
        switch (wopt) {
        case 0x0004u: hopt = SO_REUSEADDR; break;
        case 0x0020u: hopt = SO_BROADCAST; break;
        case 0x1001u: hopt = SO_SNDBUF;    break;
        case 0x1002u: hopt = SO_RCVBUF;    break;
        default: return 0u; // silently accept benign WinSock options
        }
        if (::setsockopt(fd, SOL_SOCKET, hopt, vlen ? gptr(val_va, vlen) : nullptr, vlen) != 0) {
            _wsa_error = errno_to_wsa(errno);
            return 0xFFFFFFFFu;
        }
        return 0u;
    }
    return 0u;
}
uint32_t Win::ws_getsockopt(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    const uint32_t wlevel = arg(regs, 1);
    const uint32_t wopt   = arg(regs, 2);
    const uint32_t val_va = arg(regs, 3);
    const uint32_t len_va = arg(regs, 4);
    if (!val_va || !len_va || !gptr(len_va, 4u)) { _wsa_error = 10014u; return 0xFFFFFFFFu; }
    uint32_t cap = rd32(len_va);
    if (cap > 64u) cap = 64u;
    uint8_t* dst = cap ? gptr(val_va, cap) : nullptr;
    if (cap && !dst) { _wsa_error = 10014u; return 0xFFFFFFFFu; }
    if (wlevel == 0xFFFFu) {
        int hopt = -1;
        switch (wopt) {
        case 0x0004u: hopt = SO_REUSEADDR; break;
        case 0x0020u: hopt = SO_BROADCAST; break;
        case 0x1001u: hopt = SO_SNDBUF;    break;
        case 0x1002u: hopt = SO_RCVBUF;    break;
        case 0x1007u: hopt = SO_ERROR;     break;
        default:
            if (cap >= 4u) wr32(val_va, 0u);
            wr32(len_va, cap >= 4u ? 4u : cap);
            return 0u;
        }
        socklen_t sl = cap;
        if (::getsockopt(fd, SOL_SOCKET, hopt, dst, &sl) != 0) {
            _wsa_error = errno_to_wsa(errno);
            return 0xFFFFFFFFu;
        }
        if (hopt == SO_ERROR && sl >= 4u) {
            int err = 0;
            memcpy(&err, dst, 4u);
            const uint32_t wsa = errno_to_wsa(err);
            memcpy(dst, &wsa, 4u);
        }
        wr32(len_va, sl);
        return 0u;
    }
    if (cap >= 4u) wr32(val_va, 0u);
    return 0u;
}
uint32_t Win::ws_htons(Machine&, abi::x86::VmRegs& regs) {
    const uint16_t v = static_cast<uint16_t>(arg(regs, 0));
    return static_cast<uint16_t>((v >> 8) | (v << 8));
}
uint32_t Win::ws_htonl(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t v = arg(regs, 0);
    return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | ((v >> 24) & 0xFFu);
}
uint32_t Win::ws_inet_addr(Machine&, abi::x86::VmRegs& regs) {
    return static_cast<uint32_t>(::inet_addr(read_cstr(arg(regs, 0)).c_str()));
}
uint32_t Win::ws_getpeername(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    const uint32_t ava = arg(regs, 1), lva = arg(regs, 2);
    if (!ava || !lva || !gptr(lva, 4u)) { _wsa_error = 10014u; return 0xFFFFFFFFu; }
    sockaddr_storage ss{};
    socklen_t sl = sizeof(ss);
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &sl) != 0) {
        _wsa_error = errno_to_wsa(errno);
        return 0xFFFFFFFFu;
    }
    const uint32_t cap = rd32(lva), cpy = sl < cap ? sl : cap;
    if (uint8_t* dst = gptr(ava, cpy)) memcpy(dst, &ss, cpy);
    wr32(lva, cpy);
    return 0u;
}
uint32_t Win::ws_getsockname(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    const uint32_t ava = arg(regs, 1), lva = arg(regs, 2);
    if (!ava || !lva || !gptr(lva, 4u)) { _wsa_error = 10014u; return 0xFFFFFFFFu; }
    sockaddr_storage ss{};
    socklen_t sl = sizeof(ss);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &sl) != 0) {
        _wsa_error = errno_to_wsa(errno);
        return 0xFFFFFFFFu;
    }
    const uint32_t cap = rd32(lva), cpy = sl < cap ? sl : cap;
    if (uint8_t* dst = gptr(ava, cpy)) memcpy(dst, &ss, cpy);
    wr32(lva, cpy);
    return 0u;
}
uint32_t Win::ws_gethostname(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t buf = arg(regs, 0), cap = arg(regs, 1);
    if (!buf || cap < 5u || !gptr(buf, 5u)) { _wsa_error = 10014u; return 0xFFFFFFFFu; }
    write_cstr(buf, cap, "krnl");
    return 0u;
}
uint32_t Win::ws_wsa_async_select(Machine&, abi::x86::VmRegs& regs) {
    const int fd = get_socket_fd(arg(regs, 0));
    if (fd < 0) return 0xFFFFFFFFu;
    const uint32_t levent = arg(regs, 3);
    if (levent != 0u) {
        const int fl = ::fcntl(fd, F_GETFL);
        if (fl >= 0) (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    return 0u;
}
uint32_t Win::ws_wsa_async_gethostbyname(Machine&, abi::x86::VmRegs&) {
    _wsa_error = 11001u; // WSAHOST_NOT_FOUND
    return 0u;
}
uint32_t Win::ws_wsa_set_last_error(Machine&, abi::x86::VmRegs& regs) {
    _wsa_error = arg(regs, 0);
    return 0u;
}
uint32_t Win::ws_inet_ntoa(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t ip = arg(regs, 0);
    char buf[32]{};
    snprintf(buf, sizeof(buf), "%u.%u.%u.%u", ip & 0xFFu, (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
    if (!_inet_ntoa_va) _inet_ntoa_va = heap_alloc(32u, true);
    if (_inet_ntoa_va) write_cstr(_inet_ntoa_va, 32u, buf);
    return _inet_ntoa_va;
}
uint32_t Win::ws_gethostbyname(Machine&, abi::x86::VmRegs&) {
    _wsa_error = 11001u; // WSAHOST_NOT_FOUND
    return 0u;
}

} // namespace vrtl
