// vrtl: the screen of a VGA in a window
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "vga_screen.h"

#include "machine.h"
#include "mouse.h"

namespace vrtl {

// Key codes up to 88 are those of scan code set 1; the others have a prefix there.
void VgaScreen::keys(Machine& machine) {
    constexpr struct { uint8_t code, scan; } kExtended[] = {{96, 0x1C}, {97, 0x1D}, {98, 0x35}, {100, 0x38}, {102, 0x47}, {103, 0x48}, {104, 0x49}, {105, 0x4B},
                                                            {106, 0x4D}, {107, 0x4F}, {108, 0x50}, {109, 0x51}, {110, 0x52}, {111, 0x53}};
    constexpr uint8_t kPrefix = 0xE0, kRelease = 0x80, kPlainKeys = 88;
    _window.events([&](const abi::WmEvent& e) {
        if (e.type == static_cast<uint16_t>(abi::WmEvType::kClose)) machine.stop(Machine::Stop::kQuit);
        Mouse* const mouse = machine.firmware()->mouse();
        const bool moved = e.type == static_cast<uint16_t>(abi::WmEvType::kPointerMove), button = e.type == static_cast<uint16_t>(abi::WmEvType::kPointerBtn);
        if (button && e.a >= 0 && e.a < static_cast<int32_t>(Mouse::kButtons)) _buttons = e.b ? _buttons | 1u << e.a : _buttons & ~(1u << e.a);
        if (e.type == static_cast<uint16_t>(abi::WmEvType::kCapture)) {
            _captured = e.a != 0;
            if (mouse && _buttons) mouse->moved(machine, 0, 0, _picture.width, _picture.height, 0, true);
            _buttons = 0;
            return;
        }
        if (mouse && e.type == static_cast<uint16_t>(abi::WmEvType::kPointerDelta)) {
            const auto scale = [this](int32_t delta) {
                const int64_t v = static_cast<int64_t>(delta) * _mouse_scale;
                return static_cast<int32_t>(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
            };
            return mouse->moved(machine, scale(e.a), scale(e.b), _picture.width, _picture.height, _buttons, true);
        }
        if (mouse && _captured && button) return mouse->moved(machine, 0, 0, _picture.width, _picture.height, _buttons, true);
        // The window has the picture with each pixel sx by sy large.
        if (mouse && (moved || button) && _picture.sx && _picture.sy)
            mouse->moved(machine, (moved ? e.a : e.c) / static_cast<int32_t>(_picture.sx), (moved ? e.b : e.d) / static_cast<int32_t>(_picture.sy), _picture.width, _picture.height, _buttons);
        if (e.type != static_cast<uint16_t>(abi::WmEvType::kKey)) return;
        const uint8_t up = e.b ? 0 : kRelease;
        if (e.a > 0 && e.a <= kPlainKeys) machine.ps2().key(static_cast<uint8_t>(e.a | up));
        for (const auto& k : kExtended)
            if (e.a == k.code) machine.ps2().key(kPrefix), machine.ps2().key(k.scan | up);
    });
}

void VgaScreen::frame(Machine& machine, uint64_t now) {
    if (!shows(machine.vga())) return hide();
    // Restore any previous cursor patch before render_if_changed() so partial VRAM updates
    // are never overwritten by a stale pre-render cursor patch.
    const bool had_patch = _has_patch && !_consumed;
    const uint32_t old_py0 = _patch_y, old_py1 = _patch_y + _patch_h;
    if (had_patch) restore_patch();
    const bool changed = machine.vga().render_if_changed(machine.vm(), now, _picture, !_window.shown());
    if (changed) {
        _consumed = false;
        if (had_patch) _patch_y = old_py0, _patch_h = old_py1 - old_py0, _has_patch = true;
    } else if (had_patch) {
        _patch_y = old_py0, _patch_h = old_py1 - old_py0;
    }
    if (!show(machine, now, changed, had_patch && !changed)) return;
    keys(machine);
}

void VgaScreen::save_patch(int32_t x0, int32_t y0, uint32_t w, uint32_t h) {
    const int32_t rx0 = x0 < 0 ? 0 : x0;
    const int32_t ry0 = y0 < 0 ? 0 : y0;
    const int32_t rx1 = x0 + static_cast<int32_t>(w) > static_cast<int32_t>(_picture.width) ? static_cast<int32_t>(_picture.width) : x0 + static_cast<int32_t>(w);
    const int32_t ry1 = y0 + static_cast<int32_t>(h) > static_cast<int32_t>(_picture.height) ? static_cast<int32_t>(_picture.height) : y0 + static_cast<int32_t>(h);
    if (rx0 >= rx1 || ry0 >= ry1) {
        _has_patch = false;
        return;
    }
    _patch_x = static_cast<uint32_t>(rx0), _patch_y = static_cast<uint32_t>(ry0);
    _patch_w = static_cast<uint32_t>(rx1 - rx0), _patch_h = static_cast<uint32_t>(ry1 - ry0);
    if (_picture.is16()) {
        auto* dst16 = reinterpret_cast<uint16_t*>(_saved_patch);
        for (uint32_t r = 0; r < _patch_h; ++r)
            memcpy(&dst16[size_t{r} * _patch_w], &_picture.pixels16[size_t{_patch_y + r} * _picture.width + _patch_x], size_t{_patch_w} * sizeof(uint16_t));
    } else {
        for (uint32_t r = 0; r < _patch_h; ++r)
            memcpy(&_saved_patch[size_t{r} * _patch_w], &_picture.pixels[size_t{_patch_y + r} * _picture.width + _patch_x], size_t{_patch_w} * sizeof(uint32_t));
    }
    _has_patch = true;
}

void VgaScreen::restore_patch() {
    if (!_has_patch) return;
    if (_patch_y + _patch_h <= _picture.height && _patch_x + _patch_w <= _picture.width &&
        _picture.count() == size_t{_picture.width} * _picture.height) {
        if (_picture.is16()) {
            const auto* src16 = reinterpret_cast<const uint16_t*>(_saved_patch);
            for (uint32_t r = 0; r < _patch_h; ++r)
                memcpy(&_picture.pixels16[size_t{_patch_y + r} * _picture.width + _patch_x], &src16[size_t{r} * _patch_w], size_t{_patch_w} * sizeof(uint16_t));
        } else {
            for (uint32_t r = 0; r < _patch_h; ++r)
                memcpy(&_picture.pixels[size_t{_patch_y + r} * _picture.width + _patch_x], &_saved_patch[size_t{r} * _patch_w], size_t{_patch_w} * sizeof(uint32_t));
        }
    }
    _has_patch = false;
}

// The picture, with the pointer of the mouse driver over it where a program shows that
bool VgaScreen::show(Machine& machine, uint64_t now, bool changed, bool patch_restored) {
    constexpr uint32_t kRows = 12;
    constexpr uint16_t kShape[kRows] = {0x800, 0xC00, 0xE00, 0xF00, 0xF80, 0xFC0, 0xFE0, 0xFF0, 0xF80, 0xD80, 0x8C0, 0x0C0}; // an arrow
    int32_t at[2] = {-1, -1};
    Mouse* const mouse = machine.firmware()->mouse();
    if (!mouse || !mouse->pointer(machine, _picture.width, _picture.height, at[0], at[1])) at[0] = at[1] = -1;
    const bool cursor_moved = at[0] != _pointer[0] || at[1] != _pointer[1];
    if (!changed && !cursor_moved && !patch_restored) return true;
    const bool skip_present = !changed && !cursor_moved && patch_restored;
    _pointer[0] = at[0], _pointer[1] = at[1];

    uint32_t dirty_y0 = _picture.height, dirty_y1 = 0;
    uint64_t dirty_bands = changed ? machine.vga().last_dirty_bands() : 0ull;
    bool cursor_only = false;
    if (changed) {
        if (dirty_bands != ~0ull && _has_patch) {
            // Partial VRAM update: mark old cursor rows dirty (patch was already restored before render_if_changed).
            dirty_bands |= dirty_band_bits(_patch_y, _patch_y + _patch_h, _picture.height);
        }
        _has_patch = false;
    } else if (!_consumed && _picture.count() == size_t{_picture.width} * _picture.height) {
        // Cursor-only move (or hide) on an unchanged screen: restore old 16x16 patch instead of re-rendering VGA/VBE.
        cursor_only = true;
        if (patch_restored) {
            if (_patch_y < dirty_y0) dirty_y0 = _patch_y;
            if (_patch_y + _patch_h > dirty_y1) dirty_y1 = _patch_y + _patch_h;
        } else if (_has_patch) {
            if (_patch_y < dirty_y0) dirty_y0 = _patch_y;
            if (_patch_y + _patch_h > dirty_y1) dirty_y1 = _patch_y + _patch_h;
            restore_patch();
        }
    } else {
        // Buffer was previously consumed without a cursor; render once so subsequent cursor moves can patch in place.
        machine.vga().render(machine.vm(), now, _picture);
        _consumed = false;
        _has_patch = false;
        dirty_bands = ~0ull;
    }

    const bool is16 = _picture.is16();
    const uint16_t white16 = _picture.format == abi::Fmt2d::kXrgb1555 ? 0x7FFFu : 0xFFFFu;
    if (at[0] >= 0) {
        int16_t hot_x = 0, hot_y = 0;
        uint16_t smask[16]{}, cmask[16]{};
        if (mouse && mouse->custom_cursor(hot_x, hot_y, smask, cmask)) {
            save_patch(at[0] - hot_x, at[1] - hot_y, 16u, 16u);
            for (uint32_t row = 0; row < 16u; ++row)
                for (uint32_t col = 0; col < 16u; ++col) {
                    const int32_t px = at[0] - hot_x + static_cast<int32_t>(col), py = at[1] - hot_y + static_cast<int32_t>(row);
                    if (px < 0 || py < 0 || static_cast<uint32_t>(px) >= _picture.width || static_cast<uint32_t>(py) >= _picture.height) continue;
                    const bool sbit = (smask[row] >> (15u - col)) & 1u, cbit = (cmask[row] >> (15u - col)) & 1u;
                    const size_t idx = static_cast<size_t>(py) * _picture.width + static_cast<uint32_t>(px);
                    if (is16) {
                        uint16_t& dst = _picture.pixels16[idx];
                        if (!sbit && !cbit) dst = 0u;
                        else if (!sbit && cbit) dst = white16;
                        else if (sbit && cbit) dst ^= white16;
                    } else {
                        uint32_t& dst = _picture.pixels[idx];
                        if (!sbit && !cbit) dst = 0x000000u;
                        else if (!sbit && cbit) dst = 0xFFFFFFu;
                        else if (sbit && cbit) dst ^= 0xFFFFFFu;
                    }
                }
        } else {
            save_patch(at[0], at[1], kRows, kRows);
            for (uint32_t row = 0; row < kRows; ++row)
                for (uint32_t column = 0; column < kRows; ++column) {
                    const int32_t px = at[0] + static_cast<int32_t>(column), py = at[1] + static_cast<int32_t>(row);
                    if (px < 0 || py < 0 || static_cast<uint32_t>(px) >= _picture.width || static_cast<uint32_t>(py) >= _picture.height || !(kShape[row] << column & 0x800u)) continue;
                    const bool edge = column == 0 || !(kShape[row] << (column - 1u) & 0x800u) || !(kShape[row] << (column + 1u) & 0x800u) || row + 1u == kRows || !(kShape[row + 1u] << column & 0x800u);
                    const size_t idx = static_cast<size_t>(py) * _picture.width + static_cast<uint32_t>(px);
                    if (is16) _picture.pixels16[idx] = edge ? 0u : white16;
                    else _picture.pixels[idx] = edge ? 0x000000u : 0xFFFFFFu;
                }
        }
        if (_has_patch) {
            if (_patch_y < dirty_y0) dirty_y0 = _patch_y;
            if (_patch_y + _patch_h > dirty_y1) dirty_y1 = _patch_y + _patch_h;
            dirty_bands |= dirty_band_bits(_patch_y, _patch_y + _patch_h, _picture.height);
        }
    }
    if (skip_present) return true;
    if (cursor_only) {
        if (dirty_y0 >= dirty_y1) return true;
        return _window.show(_picture, false, dirty_y0, dirty_y1);
    }
    if (at[0] >= 0) {
        // Keep _picture intact so future cursor-only moves can patch without re-rendering.
        _consumed = false;
        return _window.show(_picture, false, 0u, ~0u, dirty_bands == ~0ull ? 0ull : dirty_bands);
    }
    if (dirty_bands != ~0ull && dirty_bands != 0ull) {
        // Partial VRAM band update: keep _picture intact for subsequent partial updates and upload only dirty bands!
        _consumed = false;
        return _window.show(_picture, false, 0u, ~0u, dirty_bands);
    }
    _consumed = true;
    return _window.show(_picture, true);
}

void Screens::frame(Machine& machine, uint64_t now) {
    if (!_screens[0] || !_screens[0]->shows(machine.vga())) return _screens[1]->frame(machine, now);
    _screens[1]->hide();
    _screens[0]->frame(machine, now);
}

} // namespace vrtl
