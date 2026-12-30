// vrtl: pictures in a window of the desktop, or without one in the middle of the display
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#define MEDIA_ENABLE_DRM_PIPE 1
#include "abi/input.h"
#include "abi/wm.h"
#include "common/drm2d.h"
#include "common/shm_map.h"
#include "libc/string.h"
#include "media/filter_drm.h"
#include "sync.h"
#include "vga.h"

#include <vector>

namespace vrtl {

class Window {
public:
    Window(abi::IoRing& ring, const char* title) : _drm(_present_ring), _event_ring(ring), _page(ring), _filter_spec(default_filter()) {
        if (title) {
            size_t i = 0;
            for (; i + 1u < sizeof(_title) && title[i]; ++i) _title[i] = title[i];
            _title[i] = '\0';
        }
        usr::ring_init(_present_ring);
    }
    ~Window() { hide(); }
    static bool possible(abi::IoRing& ring); // the host has a display
    static void set_default_filter(const media::FilterSpec& spec);
    static const media::FilterSpec& default_filter();
    void set_filter(const media::FilterSpec& spec);

    // Queues a picture for asynchronous presentation (drops stale frames if gpu-srv is busy so CPU & audio never stall).
    // With consume=true, swaps p.pixels/p.pixels16 into the presenter without copying on the emulation thread.
    // Optional [dirty_y0, dirty_y1) or 64-bit dirty_bands skips full-screen _shown diffing when the caller knows changed bands.
    bool show(Picture& p, bool consume = false, uint32_t dirty_y0 = 0, uint32_t dirty_y1 = ~0u, uint64_t dirty_bands = 0ull);
    void hide();
    void set_pointer(abi::WmReq req);
    bool shown() const { return __atomic_load_n(&_shown_flag, __ATOMIC_ACQUIRE); }
    bool failed() const { return __atomic_load_n(&_failed, __ATOMIC_ACQUIRE); }
    static constexpr uint16_t kEvWheel = 0x8000; // bare GPU console wheel event (a = signed vertical delta)
    // What the desktop (or /dev/kbd + /dev/mouse on bare GPU console) tells the window: f(const abi::WmEvent&)
    template <class F> void events(F&& f, bool picture_coords = false) {
        if (__atomic_load_n(&_wm_window, __ATOMIC_ACQUIRE)) {
            Guard guard(_session_mutex);
            const int32_t session = _wm_session;
            if (!_wm_window || session < 0) return;
            if (_pointer_dirty) send_pointer();
            abi::WmEvent events[8];
            for (int32_t n = sizeof(events); n == sizeof(events);) {
                n = _page.read(session, 0, true, sizeof(events));
                if (n <= 0) return;
                memcpy(events, _page.data(), static_cast<size_t>(n));
                for (size_t i = 0; i < static_cast<size_t>(n) / sizeof(events[0]); ++i) {
                    auto& e = events[i];
                    // Desktop pointer coordinates are in client pixels. Bare console
                    // events below already use picture coordinates.
                    if (picture_coords) {
                        if (e.type == static_cast<uint16_t>(abi::WmEvType::kPointerMove)) {
                            e.a /= _wm_sx;
                            e.b /= _wm_sy;
                        } else if (e.type == static_cast<uint16_t>(abi::WmEvType::kPointerBtn)) {
                            e.c /= _wm_sx;
                            e.d /= _wm_sy;
                        }
                    }
                    f(e);
                }
            }
            return;
        }
        if (!__atomic_load_n(&_bare_console, __ATOMIC_ACQUIRE)) return;
        if (_kbd_fd < 0 && !_kbd_tried) {
            _kbd_tried = true;
            _kbd_fd = usr::p9_open(_event_ring, "/dev/kbd", abi::kOpenRead | abi::kOpenExclusive);
        }
        if (_kbd_fd >= 0) {
            abi::InputEvent in[16];
            for (int32_t n = sizeof(in); n == sizeof(in);) {
                n = _page.read(_kbd_fd, 0, true, sizeof(in));
                if (n < static_cast<int32_t>(sizeof(abi::InputEvent))) break;
                memcpy(in, _page.data(), static_cast<size_t>(n));
                const size_t count = static_cast<size_t>(n) / sizeof(abi::InputEvent);
                for (size_t i = 0; i < count; ++i) {
                    const abi::InputEvent& ev = in[i];
                    if (ev.type != static_cast<uint16_t>(abi::InputEvType::kKey)) continue;
                    // Ctrl+A followed by X exits cleanly on bare GPU console (matches Console::read()).
                    if (ev.value == 1) {
                        const bool is_mod = ev.code == 29 || ev.code == 42 || ev.code == 54 || ev.code == 56 || ev.code == 97 || ev.code == 100;
                        if (_kbd_escape && ev.code == 45) {
                            _kbd_escape = false;
                            abi::WmEvent quit{};
                            quit.type = static_cast<uint16_t>(abi::WmEvType::kClose);
                            f(quit);
                            return;
                        }
                        if (!is_mod) _kbd_escape = ev.code == 30 && (ev.mods & abi::kModCtrl) != 0;
                    }
                    abi::WmEvent w{};
                    w.type = static_cast<uint16_t>(abi::WmEvType::kKey);
                    w.a = static_cast<int32_t>(ev.code), w.b = ev.value, w.c = ev.ascii, w.d = ev.mods;
                    f(w);
                }
            }
        }
        if (_mouse_fd < 0 && !_mouse_tried) {
            _mouse_tried = true;
            _mouse_fd = usr::p9_open(_event_ring, "/dev/mouse", abi::kOpenRead | abi::kOpenExclusive);
            _mouse_has_pos = false;
        }
        if (_mouse_fd < 0) return;
        uint32_t mw = 0, mh = 0, sx = 1, sy = 1;
        {
            Guard guard(_mutex);
            mw = _pic_w, mh = _pic_h, sx = _last_sx ? _last_sx : 1u, sy = _last_sy ? _last_sy : 1u;
        }
        if (!mw || !mh) return;
        if (!_mouse_has_pos) _mouse_x = static_cast<int32_t>(mw / 2u), _mouse_y = static_cast<int32_t>(mh / 2u), _mouse_has_pos = true;
        abi::InputEvent in[16];
        for (int32_t n = sizeof(in); n == sizeof(in);) {
            n = _page.read(_mouse_fd, 0, true, sizeof(in));
            if (n < static_cast<int32_t>(sizeof(abi::InputEvent))) return;
            memcpy(in, _page.data(), static_cast<size_t>(n));
            const size_t count = static_cast<size_t>(n) / sizeof(abi::InputEvent);
            for (size_t i = 0; i < count; ++i) {
                const abi::InputEvent& ev = in[i];
                if (ev.type == static_cast<uint16_t>(abi::InputEvType::kBtn)) {
                    abi::WmEvent w{};
                    w.type = static_cast<uint16_t>(abi::WmEvType::kPointerBtn);
                    w.a = static_cast<int32_t>(ev.code), w.b = ev.value ? 1 : 0;
                    w.c = _mouse_x * static_cast<int32_t>(sx), w.d = _mouse_y * static_cast<int32_t>(sy);
                    f(w);
                } else if ((ev.type == static_cast<uint16_t>(abi::InputEvType::kRel) || ev.type == static_cast<uint16_t>(abi::InputEvType::kAbs)) && ev.code < 2) {
                    const int32_t lim = static_cast<int32_t>(ev.code ? mh : mw) - 1;
                    int32_t& pos = ev.code ? _mouse_y : _mouse_x;
                    const int32_t to = ev.type == static_cast<uint16_t>(abi::InputEvType::kAbs)
                                           ? static_cast<int32_t>((static_cast<int64_t>(ev.value) * lim) >> 16)
                                           : pos + ev.value;
                    pos = to < 0 ? 0 : to > lim ? lim : to;
                    abi::WmEvent w{};
                    w.type = static_cast<uint16_t>(abi::WmEvType::kPointerMove);
                    w.a = _mouse_x * static_cast<int32_t>(sx), w.b = _mouse_y * static_cast<int32_t>(sy);
                    f(w);
                } else if (ev.type == static_cast<uint16_t>(abi::InputEvType::kRel) && ev.code == 2 && ev.value != 0) {
                    abi::WmEvent w{};
                    w.type = kEvWheel;
                    w.a = ev.value;
                    f(w);
                }
            }
        }
    }

private:
    static constexpr uint32_t kMaxDirtyRows = 8192;
    static constexpr size_t kDirtyWords = kMaxDirtyRows / 64u;
    struct DirtyMask {
        bool active = false;
        uint32_t min_y = ~0u, max_y = 0;
        uint64_t words[kDirtyWords]{};
        void clear() {
            if (active && min_y < max_y) {
                const uint32_t w0 = min_y >> 6, w1 = (max_y - 1u) >> 6;
                for (uint32_t w = w0; w <= w1; ++w) words[w] = 0;
            }
            active = false, min_y = ~0u, max_y = 0;
        }
        void mark(uint32_t y0, uint32_t y1) {
            if (y1 > kMaxDirtyRows) y1 = kMaxDirtyRows;
            if (y0 >= y1) return;
            active = true;
            if (y0 < min_y) min_y = y0;
            if (y1 > max_y) max_y = y1;
            const uint32_t w0 = y0 >> 6, w1 = (y1 - 1u) >> 6;
            if (w0 == w1) {
                const uint32_t bits = y1 - y0;
                words[w0] |= bits >= 64u ? ~uint64_t{0} : (((uint64_t{1} << bits) - 1u) << (y0 & 63u));
                return;
            }
            words[w0] |= ~uint64_t{0} << (y0 & 63u);
            for (uint32_t w = w0 + 1u; w < w1; ++w) words[w] = ~uint64_t{0};
            const uint32_t tail = y1 & 63u;
            words[w1] |= tail ? ((uint64_t{1} << tail) - 1u) : ~uint64_t{0};
        }
        void mark_bands(uint64_t bands, uint32_t height) {
            if (!bands || !height) return;
            if (height > kMaxDirtyRows) height = kMaxDirtyRows;
            if (bands == ~0ull) return mark(0u, height);
            const uint32_t band_h = (height + 63u) >> 6;
            for (uint64_t rem = bands; rem;) {
                const uint32_t b0 = static_cast<uint32_t>(__builtin_ctzll(rem));
                const uint64_t shifted = rem >> b0;
                const uint32_t run = (shifted == ~0ull) ? (64u - b0) : static_cast<uint32_t>(__builtin_ctzll(~shifted));
                rem &= (b0 + run >= 64u) ? 0ull : ~(((uint64_t{1} << run) - 1u) << b0);
                const uint32_t y0 = b0 * band_h;
                if (y0 >= height) break;
                const uint32_t y1 = (b0 + run) * band_h < height ? (b0 + run) * band_h : height;
                mark(y0, y1);
            }
        }
        void move_to(DirtyMask& dst) {
            dst.clear();
            if (!active) return;
            dst.active = true, dst.min_y = min_y, dst.max_y = max_y;
            if (min_y < max_y) {
                const uint32_t w0 = min_y >> 6, w1 = (max_y - 1u) >> 6;
                for (uint32_t w = w0; w <= w1; ++w) dst.words[w] = words[w], words[w] = 0;
            }
            active = false, min_y = ~0u, max_y = 0;
        }
    };

    bool open(uint32_t width, uint32_t height, uint32_t surf_w, uint32_t surf_h, abi::Fmt2d fmt);
    void close_drm();
    void close_input();
    void fit(Picture& p, uint32_t& out_w, uint32_t& out_h) const;
    void connect(); // to the desktop, if there is one
    bool fail();
    bool draw(const Picture& p, const DirtyMask& dirty);
    bool present_one(Picture& p, const DirtyMask& dirty);
    void present_loop();
    void recycle_buffer(std::vector<uint32_t>& buf);
    void take_buffer(std::vector<uint32_t>& dst);
    void recycle_buffer16(std::vector<uint16_t>& buf);
    void take_buffer16(std::vector<uint16_t>& dst);
    int32_t request(abi::WmOp op, int32_t pass_fd = -1);

    abi::IoRing _present_ring{};
    usr::Drm2d _drm;
    abi::IoRing& _event_ring;
    usr::SharedPage _page; // for events
    char _title[64]{};
    Mutex _mutex{}, _session_mutex{};
    bool _pointer_dirty = false;
    abi::WmReq _pointer{}; // protected by _session_mutex
    void send_pointer();
    Event _wake{};
    Thread _thread{};
    Picture _pending{};
    DirtyMask _pending_dirty{}, _cur_dirty{};
    std::vector<uint32_t> _free_pixels[2]{};
    std::vector<uint16_t> _free_pixels16[2]{};
    uint32_t _free_count = 0, _free_count16 = 0;
    bool _failed = false, _fresh = false, _gpu_scale = false, _shown_stale = false;
    bool _shown_flag = false, _bare_console = false, _has_pending = false, _quit = false, _started = false;
    bool _kbd_tried = false, _kbd_escape = false, _mouse_tried = false, _mouse_has_pos = false;
    int32_t _session = -1, _wm_session = -1, _kbd_fd = -1, _mouse_fd = -1, _mouse_x = 0, _mouse_y = 0;
    int32_t _wm_sx = 1, _wm_sy = 1; // protected by _session_mutex
    uint32_t _window = 0, _wm_window = 0, _surface = 0, _width = 0, _height = 0, _surf_w = 0, _surf_h = 0;
    abi::Fmt2d _surf_fmt = abi::Fmt2d::kXrgb8888, _req_fmt = abi::Fmt2d::kXrgb8888, _pic_fmt = abi::Fmt2d::kXrgb8888;
    uint32_t _pic_w = 0, _pic_h = 0, _pic_sx = 0, _pic_sy = 0, _last_sx = 0, _last_sy = 0;
    uint8_t _full_streak = 0;
    std::vector<uint8_t> _shown{};
    media::FilterSpec _filter_spec{};
    media::DrmPipeVideoFilter _pipe_filter{};
    media::SwVideoFilter _sw_filter{};
    bool _pipe_filter_tried = false, _sw_filter_active = false;
    uint32_t _filter_frame = 0;
    std::vector<uint32_t> _sw_filter_buf{};
};

} // namespace vrtl
