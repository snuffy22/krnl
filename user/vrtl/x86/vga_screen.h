// vrtl: the screen of a VGA in a window
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "screen.h"
#include "window.h"

namespace vrtl {

class VgaScreen : public Screen {
public:
    // With text all text modes are shown; with auto_text full-screen TUI/menus show automatically.
    VgaScreen(abi::IoRing& ring, const char* title, bool text, bool auto_text = false, bool capture_mouse = false, int32_t mouse_scale = 1)
        : _window(ring, title, capture_mouse), _text(text), _auto_text(auto_text), _mouse_scale(mouse_scale) {}

    bool shows(const Vga& vga) const override {
        return !_window.failed() && (_text || vga.graphics() || (_auto_text && vga.text_active()));
    }
    void frame(Machine& machine, uint64_t now) override;
    void hide() override {
        _captured = false;
        _buttons = 0;
        _has_patch = false;
        _consumed = false;
        _pointer[0] = _pointer[1] = -1;
        if (_window.shown()) _window.hide();
    }

private:
    void keys(Machine& machine);
    bool show(Machine& machine, uint64_t now, bool changed, bool patch_restored = false);
    void save_patch(int32_t x0, int32_t y0, uint32_t w, uint32_t h);
    void restore_patch();

    Window _window;
    bool _text, _auto_text, _consumed = false, _has_patch = false;
    Picture _picture{};
    int32_t _pointer[2] = {-1, -1}; // where it is drawn
    const int32_t _mouse_scale;
    bool _captured = false;
    uint32_t _buttons = 0;
    uint32_t _saved_patch[16 * 16]{};
    uint32_t _patch_x = 0, _patch_y = 0, _patch_w = 0, _patch_h = 0;
};

} // namespace vrtl
