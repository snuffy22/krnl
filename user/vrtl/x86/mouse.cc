// vrtl: the mouse driver of DOS programs (INT 33h), whose pointer is that of the window
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "mouse.h"
#include "libc/stdlib.h"

#include "bios_data.h"
#include "dos.h"

namespace vrtl {

namespace {

// In the ROM behind the other handlers: the code of the interrupt, the address it calls and a far return for no handler
constexpr uint32_t kCode = kHandlers + kMouseHandler * kHandler, kTarget = kCode + 2u * kHandler, kNothing = kTarget + 4u;

void set16(uint64_t& r, uint32_t v) { r = (r & ~0xFFFFull) | (v & 0xFFFFu); }
int16_t low(uint64_t r) { return static_cast<int16_t>(r); }

struct PixelOriginY {
    bool enabled = false;
    int32_t y = 0;
};

PixelOriginY parse_pixel_origin_y() {
    const char* const env = ::getenv("VRTL_DOS_PIXEL_ORIGIN_Y");
    if (!env || !env[0]) return {};
    char* end = nullptr;
    const long v = ::strtol(env, &end, 10);
    if (end == env || *end != '\0' || v < INT16_MIN || v > INT16_MAX) return {};
    return {true, static_cast<int32_t>(v)};
}

} // namespace

void Mouse::install() {
    const uint8_t code[] = {
        0x60, 0x1E, 0x06,                                           // PUSHA; PUSH DS; PUSH ES
        0xE6, kFirmwarePort,                                        // OUT: interrupt()
        0x2E, 0xFF, 0x1E, static_cast<uint8_t>(kTarget), kTarget >> 8, // CALL FAR [CS:kTarget]
        0x07, 0x1F, 0x61,                                           // POP ES; POP DS; POPA
        0x50, 0xB0, 0x20, 0xE6, 0xA0, 0xE6, 0x20, 0x58, 0xCF,       // the end of the interrupt for both controllers; IRET
    };
    _vm.put(linear(kRom, kCode), code);
    _vm.put(linear(kRom, kNothing), static_cast<uint8_t>(0xCB));
    const uint16_t vector[2] = {kCode, kRom};
    _vm.put(kIrqVector * 4u, vector);
}

// 640 wide for the modes of 320 and of 40 columns, as programs expect, and text in cells of 8
void Mouse::size(Machine& machine, uint32_t& width, uint32_t& height, uint32_t& cell) {
    const Vga& vga = machine.vga();
    uint32_t columns = 0, rows = 0;
    vga.text_size(columns, rows);
    cell = vga.graphics() ? 1 : 8;
    if (!vga.graphics()) width = 640, height = rows * 8u;
    else vga.picture_size(width, height), width = width <= 320u ? width * 2u : width;
    if (!width || !height) width = 640, height = 200; // nothing has been drawn yet
}

void Mouse::reset(Machine& machine) {
    uint32_t width = 0, height = 0, cell = 0;
    size(machine, width, height, cell);
    const State before = _s;
    _s = {};
    _s.buttons = before.buttons;
    _s.max_x = static_cast<int16_t>(width - 1u), _s.max_y = static_cast<int16_t>(height - 1u);
    _s.x = static_cast<int16_t>(width / 2u), _s.y = static_cast<int16_t>(height / 2u);
    _pending = 0;
    _last_host_x = _last_host_y = -1;
    _warped = false;
    machine.mouse_irq(false);
}

void Mouse::clamp() {
    _s.x = _s.x < _s.min_x ? _s.min_x : _s.x > _s.max_x ? _s.max_x : _s.x;
    _s.y = _s.y < _s.min_y ? _s.min_y : _s.y > _s.max_y ? _s.max_y : _s.y;
}

void Mouse::moved(Machine& machine, int32_t x, int32_t y, uint32_t picture_width, uint32_t picture_height, uint32_t buttons) {
    uint32_t width = 0, height = 0, cell = 0;
    size(machine, width, height, cell);
    if (!picture_width || !picture_height) return;
    const uint32_t range_x = _s.max_x >= static_cast<int32_t>(width) ? static_cast<uint32_t>(_s.max_x) + 1u : width;
    const uint32_t range_y = _s.max_y >= static_cast<int32_t>(height) ? static_cast<uint32_t>(_s.max_y) + 1u : height;
    const bool first = _last_host_y < 0;
    const int16_t old_x = _s.x, old_y = _s.y;
    const int32_t nx = x * static_cast<int32_t>(range_x) / static_cast<int32_t>(picture_width);
    const int32_t ny = y * static_cast<int32_t>(range_y) / static_cast<int32_t>(picture_height);
    int32_t raw_dx = 0, raw_dy = 0;
    if (_warped && _last_host_x >= 0) {
        // Relative mouse capture for FPS games that warp cursor back to center (INT 33h AX=04h).
        raw_dx = (x - _last_host_x) * static_cast<int32_t>(range_x) / static_cast<int32_t>(picture_width);
        raw_dy = (y - _last_host_y) * static_cast<int32_t>(range_y) / static_cast<int32_t>(picture_height);
        _s.x = static_cast<int16_t>(_s.x + raw_dx);
        _s.y = static_cast<int16_t>(_s.y + raw_dy);
        clamp();
    } else {
        _s.x = static_cast<int16_t>(nx);
        _s.y = static_cast<int16_t>(ny);
        clamp();
        raw_dx = _s.x - old_x;
        raw_dy = _s.y - old_y;
    }
    _last_host_x = x, _last_host_y = y;
    if (_s.exclude_on && _s.x >= _s.ex_x1 && _s.x <= _s.ex_x2 && _s.y >= _s.ex_y1 && _s.y <= _s.ex_y2) {
        _s.exclude_on = false;
        if (!_s.hidden) _s.hidden = -1;
    }
    static const PixelOriginY pixel_origin = parse_pixel_origin_y();
    const int32_t dx = pixel_origin.enabled ? raw_dx : raw_dx * _s.ratio_x / 8;
    // The first host event has no previous position, even after an INT 33h cursor warp.
    const int32_t dy = pixel_origin.enabled ? (first ? _s.y - pixel_origin.y : raw_dy) : raw_dy * _s.ratio_y / 8;
    _s.motion_x = static_cast<int16_t>(_s.motion_x + dx), _s.motion_y = static_cast<int16_t>(_s.motion_y + dy);
    _mickeys_x = static_cast<int16_t>(_mickeys_x + dx), _mickeys_y = static_cast<int16_t>(_mickeys_y + dy);
    uint16_t events = dx || dy ? uint16_t{kMoved} : uint16_t{0};
    for (uint32_t i = 0; i < kButtons; ++i) {
        const bool down = buttons >> i & 1u;
        if (down == ((_s.buttons >> i & 1u) != 0)) continue;
        Button& b = _s.button[i];
        if (down) ++b.presses, b.press_x = _s.x, b.press_y = _s.y;
        else ++b.releases, b.release_x = _s.x, b.release_y = _s.y;
        events |= static_cast<uint16_t>(1u << (1u + i * 2u + (down ? 0u : 1u)));
    }
    _s.buttons = static_cast<uint16_t>(buttons);
    _pending |= events;
    if (_pending & _s.mask) machine.mouse_irq(true);
}

void Mouse::interrupt(Machine& machine, abi::x86::VmRegs& g) {
    const uint16_t events = _pending & _s.mask;
    _pending = 0;
    machine.mouse_irq(false);
    const uint16_t nothing[2] = {kNothing, kRom};
    _vm.put(linear(kRom, kTarget), events && (_s.handler[0] || _s.handler[1]) ? _s.handler : nothing);
    set16(g.rax, events), set16(g.rbx, _s.buttons), set16(g.rcx, static_cast<uint16_t>(_s.x)), set16(g.rdx, static_cast<uint16_t>(_s.y));
    set16(g.rsi, static_cast<uint16_t>(_mickeys_x)), set16(g.rdi, static_cast<uint16_t>(_mickeys_y));
}

bool Mouse::pointer(Machine& machine, uint32_t picture_width, uint32_t picture_height, int32_t& x, int32_t& y) const {
    uint32_t width = 0, height = 0, cell = 0;
    size(machine, width, height, cell);
    if (_s.hidden || !width || !height) return false;
    const uint32_t range_x = _s.max_x >= static_cast<int32_t>(width) ? static_cast<uint32_t>(_s.max_x) + 1u : width;
    const uint32_t range_y = _s.max_y >= static_cast<int32_t>(height) ? static_cast<uint32_t>(_s.max_y) + 1u : height;
    x = _s.x * static_cast<int32_t>(picture_width) / static_cast<int32_t>(range_x), y = _s.y * static_cast<int32_t>(picture_height) / static_cast<int32_t>(range_y);
    return true;
}

bool Mouse::custom_cursor(int16_t& hot_x, int16_t& hot_y, uint16_t (&screen_mask)[16], uint16_t (&cursor_mask)[16]) const {
    if (!_s.custom_gfx) return false;
    hot_x = _s.hot_x, hot_y = _s.hot_y;
    for (uint32_t i = 0; i < 16; ++i) screen_mask[i] = _s.screen_mask[i], cursor_mask[i] = _s.cursor_mask[i];
    return true;
}

void Mouse::set_callback(uint16_t mask, uint16_t segment, uint16_t offset) {
    _s.mask = mask, _s.handler[0] = offset, _s.handler[1] = segment;
}

void Mouse::save_state(uint32_t linear_at) const { _vm.put(linear_at, _s); }

void Mouse::restore_state(uint32_t linear_at) {
    const uint8_t* const raw = _vm.at(linear_at, sizeof(State));
    if (!raw) return;
    // Normalize boolean fields in raw bytes before loading into State to prevent C++ bool UB from untrusted guest memory.
    uint8_t buf[sizeof(State)];
    __builtin_memcpy(buf, raw, sizeof(State));
    buf[offsetof(State, custom_gfx)] = buf[offsetof(State, custom_gfx)] != 0 ? 1u : 0u;
    buf[offsetof(State, exclude_on)] = buf[offsetof(State, exclude_on)] != 0 ? 1u : 0u;
    __builtin_memcpy(&_s, buf, sizeof(State));
    if (_s.min_x > _s.max_x) { const int16_t t = _s.min_x; _s.min_x = _s.max_x, _s.max_x = t; }
    if (_s.min_y > _s.max_y) { const int16_t t = _s.min_y; _s.min_y = _s.max_y, _s.max_y = t; }
    clamp();
}

void Mouse::call(Machine& machine, abi::x86::VmRegs& g) {
    constexpr uint16_t kInstalled = 0xFFFF, kVersion = 0x0800, kPs2 = 4;
    uint32_t width = 0, height = 0, cell = 1;
    size(machine, width, height, cell);
    const auto snap = [cell](int16_t v) { return static_cast<uint16_t>(v - v % static_cast<int16_t>(cell)); };
    const uint32_t button = static_cast<uint16_t>(g.rbx);
    const auto order = [](int16_t a, int16_t b, int16_t& low_end, int16_t& high_end) { low_end = a < b ? a : b, high_end = a < b ? b : a; };
    switch (static_cast<uint16_t>(g.rax)) {
    case 0x00:
    case 0x21:
        reset(machine);
        return set16(g.rax, kInstalled), set16(g.rbx, kButtons);
    case 0x01:
        _s.exclude_on = false;
        if (_s.hidden) ++_s.hidden, _s.hidden = _s.hidden > 0 ? 0 : _s.hidden; // counts up to shown
        return;
    case 0x02: --_s.hidden; return;
    case 0x03: return set16(g.rbx, _s.buttons), set16(g.rcx, snap(_s.x)), set16(g.rdx, snap(_s.y));
    case 0x04:
        _s.x = low(g.rcx), _s.y = low(g.rdx);
        _warped = true;
        return clamp();
    case 0x05:
    case 0x06: {
        const bool press = (g.rax & 0xFFFFu) == 0x05;
        set16(g.rax, _s.buttons);
        if (button >= kButtons) return set16(g.rbx, 0);
        Button& b = _s.button[button];
        set16(g.rbx, press ? b.presses : b.releases), set16(g.rcx, snap(press ? b.press_x : b.release_x)), set16(g.rdx, snap(press ? b.press_y : b.release_y));
        (press ? b.presses : b.releases) = 0;
        return;
    }
    case 0x07:
        order(low(g.rcx), low(g.rdx), _s.min_x, _s.max_x);
        return clamp();
    case 0x08:
        order(low(g.rcx), low(g.rdx), _s.min_y, _s.max_y);
        return clamp();
    case 0x09: { // Set graphics cursor block (16x16 AND + XOR masks)
        _s.hot_x = low(g.rbx), _s.hot_y = low(g.rcx);
        const uint32_t base = linear(g.es.selector, g.rdx);
        if (_vm.at(base, 64)) {
            for (uint32_t i = 0; i < 16; ++i) {
                _s.screen_mask[i] = _vm.get<uint16_t>(base + i * 2u);
                _s.cursor_mask[i] = _vm.get<uint16_t>(base + 32u + i * 2u);
            }
            _s.custom_gfx = true;
        }
        return;
    }
    case 0x0A: // Set text cursor
        _s.text_type = static_cast<uint16_t>(g.rbx);
        _s.text_and = static_cast<uint16_t>(g.rcx);
        _s.text_xor = static_cast<uint16_t>(g.rdx);
        return;
    case 0x0B:
        set16(g.rcx, static_cast<uint16_t>(_s.motion_x)), set16(g.rdx, static_cast<uint16_t>(_s.motion_y));
        _s.motion_x = _s.motion_y = 0;
        return;
    case 0x0C:
    case 0x14: { // 14h gives the old one back
        const State old = _s;
        _s.mask = static_cast<uint16_t>(g.rcx), _s.handler[0] = static_cast<uint16_t>(g.rdx), _s.handler[1] = g.es.selector;
        if ((g.rax & 0xFFFFu) == 0x14) set16(g.rcx, old.mask), set16(g.rdx, old.handler[0]), g.es = {old.handler[1], hw::kSegData16, 0xFFFF, uint64_t{old.handler[1]} << 4};
        return;
    }
    case 0x0F:
        if (low(g.rcx) > 0 && low(g.rdx) > 0) _s.ratio_x = static_cast<uint16_t>(g.rcx), _s.ratio_y = static_cast<uint16_t>(g.rdx);
        return;
    case 0x10: // Conditional off (exclusion rectangle)
        order(low(g.rcx), low(g.rsi), _s.ex_x1, _s.ex_x2);
        order(low(g.rdx), low(g.rdi), _s.ex_y1, _s.ex_y2);
        _s.exclude_on = true;
        return;
    case 0x13: _s.threshold = static_cast<uint16_t>(g.rdx); return;
    case 0x15: return set16(g.rbx, sizeof(State));
    case 0x16: return void(_vm.put(linear(g.es.selector, g.rdx), _s));
    case 0x17:
        restore_state(linear(g.es.selector, g.rdx));
        return;
    case 0x1A: return void(_s.threshold = static_cast<uint16_t>(g.rdx)); // the speeds are those of the host
    case 0x1B: return set16(g.rbx, 50), set16(g.rcx, 50), set16(g.rdx, _s.threshold);
    case 0x1D: _s.page = static_cast<uint16_t>(g.rbx); return;
    case 0x1E: return set16(g.rbx, _s.page);
    case 0x24: return set16(g.rbx, kVersion), set16(g.rcx, kPs2 << 8);
    default: return; // the shapes of the pointer and what else a host's pointer has no use for
    }
}

} // namespace vrtl
