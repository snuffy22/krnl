// vrtl: pictures in a window of the desktop, or without one in the middle of the display
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "window.h"

#include "libc/stdio.h"
#include "libc/string.h"

namespace vrtl {

namespace {

media::FilterSpec g_default_filter{};

constexpr abi::Fmt2d sanitize_fmt(abi::Fmt2d f) {
    return (f == abi::Fmt2d::kRgb565 || f == abi::Fmt2d::kXrgb1555) ? f : abi::Fmt2d::kXrgb8888;
}

constexpr media::FilterPixelFmt to_filter_fmt(abi::Fmt2d f) {
    if (f == abi::Fmt2d::kRgb565) return media::FilterPixelFmt::Rgb565;
    if (f == abi::Fmt2d::kXrgb1555) return media::FilterPixelFmt::Xrgb1555;
    return media::FilterPixelFmt::Bgra8;
}

void expand_16_to_xrgb8888(uint32_t* dst, const uint16_t* src, size_t n, abi::Fmt2d fmt) {
    if (fmt == abi::Fmt2d::kXrgb1555) {
        for (size_t i = 0; i < n; ++i) {
            const uint32_t p = src[i];
            const uint32_t r5 = (p >> 10) & 31u, g5 = (p >> 5) & 31u, b5 = p & 31u;
            dst[i] = (((r5 << 3) | (r5 >> 2)) << 16) | (((g5 << 3) | (g5 >> 2)) << 8) | ((b5 << 3) | (b5 >> 2));
        }
    } else {
        for (size_t i = 0; i < n; ++i) {
            const uint32_t p = src[i];
            const uint32_t r5 = (p >> 11) & 31u, g6 = (p >> 5) & 63u, b5 = p & 31u;
            dst[i] = (((r5 << 3) | (r5 >> 2)) << 16) | (((g6 << 2) | (g6 >> 4)) << 8) | ((b5 << 3) | (b5 >> 2));
        }
    }
}

} // namespace

bool Window::possible(abi::IoRing& ring) {
    usr::Drm2d drm(ring);
    return drm.open();
}

void Window::set_default_filter(const media::FilterSpec& spec) { g_default_filter = spec; }
const media::FilterSpec& Window::default_filter() { return g_default_filter; }
void Window::set_filter(const media::FilterSpec& spec) {
    Guard guard(_mutex);
    _filter_spec = spec;
    _pipe_filter_tried = false;
    _sw_filter_active = false;
}

int32_t Window::request(abi::WmOp op, int32_t pass_fd) {
    abi::WmReq q{};
    q.op = static_cast<uint32_t>(op), q.win_id = _window;
    q.width = _width, q.height = _height, q.flags = abi::kWmFlagOpaque | (_gpu_scale ? abi::kWmFlagScale : 0u);
    for (size_t i = 0; i + 1u < sizeof(q.title) && _title[i]; ++i) q.title[i] = _title[i];
    abi::Sqe s = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(_session), reinterpret_cast<uintptr_t>(&q), sizeof(q), 0, 1);
    s.flags = abi::kSqeFlagWaitReply;
    if (pass_fd >= 0) s.flags |= abi::kSqeFlagPassFd, s.aux[2] = static_cast<uint32_t>(pass_fd);
    int32_t r;
    do r = usr::ring_call(_present_ring, s);
    while (r == abi::kErrAgain);
    return r;
}

void Window::set_cursor(uint32_t mode, const uint32_t* rows, int x, int y) {
    Guard guard(_session_mutex);
    if (!_wm_window || _wm_session < 0 || (mode == 2 && !rows)) return;
    abi::WmReq q{};
    q.op = static_cast<uint32_t>(abi::WmOp::kSetCursor);
    q.win_id = _wm_window;
    q.flags = mode;
    q.x = x;
    q.y = y;
    for (q.slot = mode == 2 ? 0 : 8; q.slot <= 8; ++q.slot) {
        if (q.slot < 8) memcpy(q.title, rows + q.slot * 8, 32);
        auto sq = usr::make_sqe(abi::OpCode::kWrite, _wm_session, reinterpret_cast<uintptr_t>(&q), sizeof(q), 0, 1);
        sq.flags = abi::kSqeFlagWaitReply;
        int32_t r;
        do r = usr::ring_call(_event_ring, sq);
        while (r == abi::kErrAgain);
        if (r < 0) return; // older WM retains its pointer
    }
}

void Window::connect() {
    if (_session >= 0) return;
    int32_t sess = -1;
    do sess = usr::p9_open(_present_ring, "/wm/session", abi::kOpenRead | abi::kOpenWrite);
    while (sess == abi::kErrAgain);
    Guard guard(_session_mutex);
    _session = sess;
    _wm_session = sess;
}

bool Window::open(uint32_t width, uint32_t height, uint32_t surf_w, uint32_t surf_h, abi::Fmt2d fmt) {
    auto close_fd = [this](int32_t fd) { usr::ring_call(_present_ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 1)); };
    close_drm();
    connect();
    _width = width, _height = height;
    _req_fmt = sanitize_fmt(fmt);
    _pipe_filter_tried = false;
    _sw_filter_active = false;
    if (_filter_spec.active()) {
        // Use the GPU programmable shader/compute path on hardware 3D GPUs (zero CPU readback),
        // for custom GLSL/SPIR-V shaders, or when the user explicitly requests +fragment/+compute.
        // On software framebuffers (no kDrmCapPipeHw), built-in filters use the row-cached LUT SwVideoFilter (5x-16x faster).
        const bool has_hw_pipe = (_drm.caps & abi::kDrmCapPipeHw) != 0;
        const bool force_pipe = (_filter_spec.stage != media::FilterStage::Auto) ||
                                !media::filter_is_builtin_shader(_filter_spec.kind);
        if ((_drm.caps & abi::kDrmCapPipe) != 0 && _filter_spec.kind != media::FilterKind::Callback &&
            (has_hw_pipe || force_pipe)) {
            _pipe_filter_tried = true;
            if (!_pipe_filter.init(_drm, _filter_spec)) {
                fprintf(stderr, "vrtl: post-processing filter '%s' GPU/JIT shader fallback: %s\n",
                        _filter_spec.name.c_str(), _pipe_filter.last_error().c_str());
            }
        }
        if (!_pipe_filter.ready()) _sw_filter_active = _sw_filter.init(_filter_spec);
    }
    const bool filter_active = _pipe_filter.ready() || _sw_filter_active;
    // Always let gpu-srv / wm-srv scale directly from the native VGA surface (no SW double-scan, 4x-9x less SHM upload).
    // When a client-side post-processing filter is active, output directly at display/window size (no double-scaling).
    _gpu_scale = !filter_active && (_drm.caps & abi::kDrmCapComposite) != 0 && (surf_w != width || surf_h != height);
    _surf_w = _gpu_scale ? surf_w : width;
    _surf_h = _gpu_scale ? surf_h : height;
    _surf_fmt = filter_active ? abi::Fmt2d::kXrgb8888 : _req_fmt;
    // On a tile renderer, flipping a scanout buffer can force the entire
    // color attachment back through host memory. Present a private aligned
    // target instead, leaving the margins of the display untouched.
    if (_session < 0 && _pipe_filter.ready() && (_drm.caps & abi::kDrmCapPrivateWindow) &&
        _filter_spec.kind == media::FilterKind::Nearest && _filter_spec.stage == media::FilterStage::Fragment &&
        width >= 64u && width <= 2048u && height >= 16u && height <= 1280u &&
        width <= _drm.width && height <= _drm.height && ((width & ~63u) * height / width >= 16u))
        _surface = _drm.create(abi::Fmt2d::kXrgb8888, _drm.width, _drm.height);
    const bool need_surface = _session >= 0 || !_pipe_filter.ready();
    if (need_surface) {
        const uint32_t surf_flags = (_pipe_filter.ready() && _session >= 0 && (_drm.caps & abi::kDrmCapPipeHw) != 0)
                                        ? abi::kGemFlagVram : 0u;
        _surface = _drm.create(_surf_fmt, _surf_w, _surf_h, 0, surf_flags);
        if (!_surface && surf_flags != 0u) _surface = _drm.create(_surf_fmt, _surf_w, _surf_h);
        if (!_surface && _surf_fmt != abi::Fmt2d::kXrgb8888) {
            _surf_fmt = abi::Fmt2d::kXrgb8888;
            _surface = _drm.create(_surf_fmt, _surf_w, _surf_h, 0, surf_flags);
            if (!_surface && surf_flags != 0u) _surface = _drm.create(_surf_fmt, _surf_w, _surf_h);
        }
        if (!_surface) return false;
    }
    _fresh = true, _shown_stale = false, _full_streak = 0;
    if (_session < 0) { // no desktop
        // Allocate double/triple-buffered full-screen VRAM scanout BOs for zero-copy hardware page flips
        // (avoids single-buffered front-buffer tearing, synchronous 3D flush stalls, and CPU vblank busy-spins).
        _flip_count = _flip_idx = 0;
        if ((!_pipe_filter.ready() || !_surface) && (_drm.caps & abi::kDrmCapPageFlip) != 0 && _drm.width && _drm.height) {
            for (uint32_t i = 0; i < 3u; ++i) {
                abi::DrmReq q{};
                q.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
                q.width = _drm.width;
                q.height = _drm.height;
                q.flags = abi::kGemFlagVram;
                q.x = abi::kTexUseTarget | abi::kTexUseScanout;
                abi::DrmResp r{};
                if (_drm.call(q, r) == 0 && r.handle && r.pitch == _drm.pitch && r.vram_off != 0u) {
                    _flip_bo[_flip_count++] = r.handle;
                } else {
                    if (r.handle) _drm.destroy(r.handle);
                    break;
                }
            }
            if (_flip_count < 2u) {
                for (uint32_t i = 0; i < _flip_count; ++i) _drm.destroy(_flip_bo[i]), _flip_bo[i] = 0;
                _flip_count = 0;
            }
        }
        _drm.begin(abi::GpuCmdOp::kFillRect);
        _drm.put(abi::kDrmHandleScanout, 0u, 0u, _drm.width, _drm.height, 0u);
        _drm.end();
        const bool ok = _drm.submit() == 0;
        if (ok) __atomic_store_n(&_bare_console, true, __ATOMIC_RELEASE);
        return ok;
    }
    const int32_t id = request(abi::WmOp::kCreateWindow), buffer = _drm.export_bo(_surface);
    if (id > 0) _window = static_cast<uint32_t>(id);
    const bool ok = id > 0 && buffer >= 0 && request(abi::WmOp::kAttachBuffer, buffer) == 0;
    if (buffer >= 0) close_fd(buffer);
    if (ok) {
        Guard guard(_session_mutex);
        _wm_session = _session;
        _wm_sx = surf_w && width >= surf_w ? static_cast<int32_t>(width / surf_w) : 1;
        _wm_sy = surf_h && height >= surf_h ? static_cast<int32_t>(height / surf_h) : 1;
        __atomic_store_n(&_wm_window, _window, __ATOMIC_RELEASE);
    }
    return ok;
}

void Window::close_drm() {
    {
        Guard guard(_session_mutex);
        __atomic_store_n(&_wm_window, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&_bare_console, false, __ATOMIC_RELEASE);
        _wm_session = -1;
        if (_window) request(abi::WmOp::kDestroyWindow);
        if (_session >= 0) usr::ring_call(_present_ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(_session), 0, 0, 0, 1));
        _session = -1, _window = 0;
    }
    _pipe_filter.destroy(_drm);
    _pipe_filter_tried = false, _sw_filter_active = false;
    for (uint32_t i = 0; i < _flip_count; ++i) _drm.destroy(_flip_bo[i]), _flip_bo[i] = 0;
    _flip_count = _flip_idx = 0;
    _drm.destroy(_surface);
    _surface = _width = _height = _surf_w = _surf_h = 0, _gpu_scale = false;
}

void Window::close_input() {
    if (_kbd_fd >= 0) {
        usr::ring_call(_event_ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(_kbd_fd), 0, 0, 0, 1));
        _kbd_fd = -1;
    }
    if (_mouse_fd >= 0) {
        usr::ring_call(_event_ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(_mouse_fd), 0, 0, 0, 1));
        _mouse_fd = -1;
    }
    _kbd_tried = _kbd_escape = _mouse_tried = _mouse_has_pos = false;
}

void Window::hide() {
    close_input();
    bool join = false;
    {
        Guard guard(_mutex);
        __atomic_store_n(&_shown_flag, false, __ATOMIC_RELEASE);
        _has_pending = false;
        _pending_dirty.clear();
        if (_started) _quit = true, join = true;
    }
    if (join) {
        _wake.signal();
        _thread.join();
    } else {
        close_drm();
    }
    Guard guard(_mutex);
    _quit = false;
}

// A window has the usual size of the mode; without a desktop and with kComposite, scales aspect-preserving to fullscreen.
void Window::fit(Picture& p, uint32_t& out_w, uint32_t& out_h) const {
    if (!_drm.width || !p.width || !p.height || !p.sx || !p.sy) {
        out_w = p.width * p.sx, out_h = p.height * p.sy;
        return;
    }
    if (_session < 0 && (_drm.caps & abi::kDrmCapComposite)) {
        const uint32_t nom_w = p.width * p.sx, nom_h = p.height * p.sy;
        // Classic VGA modes (320x200, 640x350, 640x400, 720x400) were displayed at 4:3 on CRTs.
        const bool crt43 = (nom_w == 640u && (nom_h == 350u || nom_h == 400u)) || (nom_w == 720u && nom_h == 400u);
        const uint32_t aw = crt43 ? 4u : nom_w, ah = crt43 ? 3u : nom_h;
        if (uint64_t{_drm.width} * ah > uint64_t{_drm.height} * aw) {
            out_h = _drm.height;
            out_w = static_cast<uint32_t>(uint64_t{_drm.height} * aw / ah);
        } else {
            out_w = _drm.width;
            out_h = static_cast<uint32_t>(uint64_t{_drm.width} * ah / aw);
        }
        return;
    }
    while ((p.width * p.sx > _drm.width || p.height * p.sy > _drm.height) && (p.sx > 1 || p.sy > 1)) p.sx = (p.sx + 1u) / 2u, p.sy = (p.sy + 1u) / 2u;
    const uint32_t x = _drm.width / (p.width * p.sx), y = _drm.height / (p.height * p.sy), n = x < y ? x : y;
    if (_session < 0 && n > 1) p.sx *= n, p.sy *= n;
    out_w = p.width * p.sx, out_h = p.height * p.sy;
}

// Uploads native VGA/VBE/DDraw rows directly into bulk SHM (including native 16-bit RGB565/XRGB1555 -> 2x less SHM traffic).
// During sustained full-screen animation/scrolling, skips _shown diff/copy to cut RAM traffic by ~60%.
bool Window::draw(const Picture& p, const DirtyMask& dirty) {
    const size_t px_bytes = p.pixel_bytes();
    const size_t row_bytes = size_t{p.width} * px_bytes;
    const size_t total_bytes = row_bytes * p.height;
    const auto* src_bytes = static_cast<const uint8_t*>(p.data());
    if (!src_bytes || !total_bytes) return true;

    // Client-side post-processing upscaling filter path (lib/media):
    //  1. GPU hardware or gpu-srv Rivr-JIT shader/compute path via DrmPipeVideoFilter (zero CPU readback).
    //  2. Software / custom JIT callback fallback via SwVideoFilter.
    if (_pipe_filter.ready()) {
        const bool private_target = !_window && _surface;
        // DOS often rewrites identical pixels between visible changes.
        if (private_target && !dirty.active) {
            if (!_fresh && !_shown_stale && _shown.size() == total_bytes && !memcmp(_shown.data(), src_bytes, total_bytes))
                return true;
            _shown.resize(total_bytes);
            memcpy(_shown.data(), src_bytes, total_bytes);
            _shown_stale = false;
        } else if (private_target) {
            _shown_stale = true;
        }
        bool src_created = false;
        const uint32_t src_tex = _pipe_filter.ensure_source(_drm, p.width, p.height, p.format, &src_created);
        if (!src_tex) return false;
        const bool double_buf = (!_window && _flip_count >= 2u);
        const bool need_full = _fresh || src_created || _filter_spec.full_frame || !dirty.active;
        const uint32_t sy0 = (!need_full && dirty.min_y < dirty.max_y) ? dirty.min_y : 0u;
        const uint32_t sy1 = (!need_full && dirty.min_y < dirty.max_y && dirty.max_y < p.height) ? dirty.max_y : p.height;
        _fresh = false;
        if (sy0 >= sy1) return true;
        for (uint32_t cur = sy0; cur < sy1;) {
            uint32_t out_h = sy1 - cur;
            uint8_t* const raw = _drm.begin_tex_write(src_tex, p.format, 0, cur, p.width, out_h, 1u);
            if (!raw) return false;
            memcpy(raw, src_bytes + size_t{cur} * row_bytes, size_t{out_h} * row_bytes);
            cur += out_h;
        }
        uint32_t w = _window ? _width : (_width < _drm.width ? _width : _drm.width);
        uint32_t h = _window ? _height : (_height < _drm.height ? _height : _drm.height);
        uint32_t x = _window ? 0u : (_drm.width - w) / 2u;
        uint32_t y0 = _window ? 0u : (_drm.height - h) / 2u;
        // Keep bare-console HW-pipe active rect 16-px tile-aligned so tile GPUs accept scissored kPipeClear
        // without CPU clear fallback or background loadback.
        if (private_target) {
            // A 64-pixel pitch and 16-row tiles allow one linear Mali pass.
            // Fit the guest aspect ratio to the closest tile row, including
            // nonstandard VGA timings that do not produce a 4:3 picture.
            w &= ~63u;
            const uint32_t rows = (w * h + 8u * _width) / (16u * _width);
            h = rows * 16u <= h ? rows * 16u : h & ~15u;
            x = ((_drm.width - w) / 2u) & ~15u;
            y0 = (_drm.height - h) / 2u;
        } else if (!_window && (_drm.caps & abi::kDrmCapPipeHw) != 0) {
            if ((x & 15u) != 0u) x &= ~15u;
            if ((y0 & 15u) != 0u) y0 &= ~15u;
            if ((w & 15u) != 0u) {
                const uint32_t aw = (w + 15u) & ~15u;
                w = (x + aw <= _drm.width) ? aw : (w & ~15u);
            }
            if ((h & 15u) != 0u) {
                const uint32_t ah = (h + 15u) & ~15u;
                h = (y0 + ah <= _drm.height) ? ah : (h & ~15u);
            }
        }
        // Double/triple-buffered flip BOs hold an older frame, so always draw the full active rect with clear_dst=true.
        const bool draw_full = double_buf || need_full || private_target;
        const uint32_t pad_sy0 = draw_full ? 0u : (sy0 > 2u ? sy0 - 2u : 0u);
        const uint32_t pad_sy1 = draw_full ? p.height : (sy1 + 2u < p.height ? sy1 + 2u : p.height);
        const uint32_t dy0 = draw_full ? 0u : static_cast<uint32_t>(uint64_t{pad_sy0} * h / p.height);
        const uint32_t dy1_raw = draw_full ? h : static_cast<uint32_t>((uint64_t{pad_sy1} * h + p.height - 1u) / p.height);
        const uint32_t dy = dy0 < h ? dy0 : h, dy1 = dy1_raw < h ? dy1_raw : h, dh = dy1 > dy ? dy1 - dy : 0u;
        if (!dh) return true;
        const uint32_t dst_handle = _surface ? _surface : (double_buf ? _flip_bo[_flip_idx] : abi::kDrmHandleScanout);
        if (double_buf) _flip_idx = (_flip_idx + 1u) % _flip_count;
        const bool clear_dst = (dy == 0u && dh == h);
        if (!_pipe_filter.emit(_drm, dst_handle, src_tex, p.width, p.height,
                               x, y0, w, h, x, y0 + dy, w, dh, _filter_frame++, clear_dst))
            return false;
        if (_window) return _drm.submit() == 0 && request(abi::WmOp::kCommit) == 0;
        if (double_buf) {
            const uint32_t flip_flags = (_drm.caps & abi::kDrmCapBufferedFlip)
                                            ? (abi::kPageFlipFlagBuffered | abi::kPageFlipFlagMailbox)
                                            : 0u;
            _drm.begin(abi::GpuCmdOp::kPresent);
            _drm.put(dst_handle, 0u, 0u, _drm.width, _drm.height, flip_flags);
            _drm.end();
        } else {
            _drm.begin(abi::GpuCmdOp::kPresent);
            _drm.put(dst_handle, x, y0 + dy, w, dh, 0u);
            _drm.end();
        }
        return _drm.submit() == 0;
    }
    if (_sw_filter_active) {
        const uint32_t w = _window ? _width : (_width < _drm.width ? _width : _drm.width);
        const uint32_t h = _window ? _height : (_height < _drm.height ? _height : _drm.height);
        media::FilterSurface s{const_cast<uint8_t*>(src_bytes), p.width, p.height, static_cast<uint32_t>(row_bytes), to_filter_fmt(p.format)};
        uint32_t direct_h = h;
        uint8_t* direct_raw = (h > 0u && size_t{w} * h * 4u <= _drm.max_tex_write_bytes())
                                  ? _drm.begin_tex_write(_surface, _surf_fmt, 0, 0, w, direct_h, 1u)
                                  : nullptr;
        if (direct_raw && direct_h == h) {
            media::FilterSurface d{direct_raw, w, h, w * 4u, media::FilterPixelFmt::Bgra8};
            if (!_sw_filter.apply(d, s, _filter_frame++)) return false;
        } else {
            _sw_filter_buf.resize(size_t{w} * h);
            media::FilterSurface d{reinterpret_cast<uint8_t*>(_sw_filter_buf.data()), w, h, w * 4u, media::FilterPixelFmt::Bgra8};
            if (!_sw_filter.apply(d, s, _filter_frame++)) return false;
            const auto* out_bytes = reinterpret_cast<const uint8_t*>(_sw_filter_buf.data());
            for (uint32_t cur = 0; cur < h;) {
                uint32_t out_h = h - cur;
                uint8_t* const raw = _drm.begin_tex_write(_surface, _surf_fmt, 0, cur, w, out_h, 1u);
                if (!raw) return false;
                memcpy(raw, out_bytes + size_t{cur} * w * 4u, size_t{out_h} * w * 4u);
                cur += out_h;
            }
        }
        _fresh = false;
        if (_window) return _drm.submit() == 0 && request(abi::WmOp::kCommit) == 0;
        const uint32_t x = (_drm.width - w) / 2u, y0 = (_drm.height - h) / 2u;
        if (_flip_count >= 2u) {
            const uint32_t dst_bo = _flip_bo[_flip_idx];
            _flip_idx = (_flip_idx + 1u) % _flip_count;
            _drm.begin(abi::GpuCmdOp::kBlit2d);
            _drm.put(dst_bo, _surface, x, y0, 0u, 0u, w, h);
            _drm.end();
            const uint32_t flip_flags = (_drm.caps & abi::kDrmCapBufferedFlip)
                                            ? (abi::kPageFlipFlagBuffered | abi::kPageFlipFlagMailbox)
                                            : 0u;
            _drm.begin(abi::GpuCmdOp::kPresent);
            _drm.put(dst_bo, 0u, 0u, _drm.width, _drm.height, flip_flags);
            _drm.end();
        } else {
            _drm.begin(abi::GpuCmdOp::kBlit2d);
            _drm.put(abi::kDrmHandleScanout, _surface, x, y0, 0u, 0u, w, h);
            _drm.end();
            _drm.begin(abi::GpuCmdOp::kPresent);
            _drm.put(abi::kDrmHandleScanout, x, y0, w, h, 0u);
            _drm.end();
        }
        return _drm.submit() == 0;
    }

    const bool direct_fmt = (p.format == _surf_fmt);

    auto upload_band = [&](uint32_t y, uint32_t end) -> bool {
        if (direct_fmt) {
            for (uint32_t cur = y; cur < end;) {
                uint32_t out_h = end - cur;
                uint8_t* const raw = _drm.begin_tex_write(_surface, _surf_fmt, 0, cur, _surf_w, out_h, 1u);
                if (!raw) return _drm.write(_surface, _surf_fmt, 0, cur, _surf_w, end - cur, src_bytes + size_t{cur} * row_bytes, static_cast<uint32_t>(row_bytes));
                memcpy(raw, src_bytes + size_t{cur} * row_bytes, size_t{out_h} * row_bytes);
                cur += out_h;
            }
            return true;
        }
        // Fallback if gpu-srv rejected 16-bit 2D BO and fell back to 32-bit XRGB8888
        for (uint32_t cur = y; cur < end;) {
            uint32_t out_h = end - cur;
            uint8_t* const raw = _drm.begin_tex_write(_surface, _surf_fmt, 0, cur, _surf_w, out_h, 1u);
            if (!raw) return false;
            expand_16_to_xrgb8888(reinterpret_cast<uint32_t*>(raw), &p.pixels16[size_t{cur} * p.width], size_t{out_h} * p.width, p.format);
            cur += out_h;
        }
        return true;
    };

    bool any = false;
    uint32_t dirty_y0 = p.height, dirty_y1 = 0;
    const bool size_mismatch = _fresh || _shown.size() != total_bytes;
    if (dirty.active) {
        if (_fresh) {
            _fresh = false, _shown_stale = true, _full_streak = 0;
            if (p.height && !upload_band(0, p.height)) return false;
            any = p.height != 0, dirty_y0 = 0, dirty_y1 = p.height;
        } else if (dirty.min_y < dirty.max_y) {
            const uint32_t lim = dirty.max_y < p.height ? dirty.max_y : p.height;
            const bool keep_shown = !_shown_stale && _shown.size() == total_bytes;
            for (uint32_t y = dirty.min_y; y < lim;) {
                if (!(dirty.words[y >> 6] & (uint64_t{1} << (y & 63u)))) {
                    if ((y & 63u) == 0u && dirty.words[y >> 6] == 0u) {
                        y += 64u;
                        continue;
                    }
                    ++y;
                    continue;
                }
                uint32_t end = y + 1u;
                while (end < lim && (dirty.words[end >> 6] & (uint64_t{1} << (end & 63u)))) {
                    if ((end & 63u) == 0u && end + 64u <= lim && dirty.words[end >> 6] == ~uint64_t{0}) {
                        end += 64u;
                        continue;
                    }
                    ++end;
                }
                if (keep_shown) {
                    const size_t from_b = size_t{y} * row_bytes, len_b = size_t{end - y} * row_bytes;
                    memcpy(&_shown[from_b], src_bytes + from_b, len_b);
                }
                if (y < dirty_y0) dirty_y0 = y;
                if (end > dirty_y1) dirty_y1 = end;
                if (!upload_band(y, end)) return false;
                any = true;
                y = end;
            }
            if (!keep_shown) _shown_stale = true;
            _full_streak = 0;
        }
    } else if (size_mismatch) {
        _shown.resize(total_bytes);
        memcpy(_shown.data(), src_bytes, total_bytes);
        _fresh = false, _shown_stale = false, _full_streak = 1u;
        if (!upload_band(0, p.height)) return false;
        any = true, dirty_y0 = 0, dirty_y1 = p.height;
    } else if (_full_streak >= 2u && (_full_streak & 15u) != 0u) {
        // Active full-screen animation/scroll: stream straight to SHM without touching _shown.
        if (!upload_band(0, p.height)) return false;
        any = true, dirty_y0 = 0, dirty_y1 = p.height;
        _shown_stale = true;
        _full_streak = _full_streak < 254u ? static_cast<uint8_t>(_full_streak + 1u) : 2u;
    } else if (_shown_stale) {
        // Refresh _shown on probe frame so the next frame can detect if animation stopped.
        memcpy(_shown.data(), src_bytes, total_bytes);
        if (!upload_band(0, p.height)) return false;
        any = true, dirty_y0 = 0, dirty_y1 = p.height;
        _shown_stale = false, _full_streak = 1u;
    } else {
        auto same = [&](uint32_t y) { return !memcmp(&_shown[size_t{y} * row_bytes], src_bytes + size_t{y} * row_bytes, row_bytes); };
        uint32_t changed_rows = 0;
        for (uint32_t y = 0; y < p.height; ++y) {
            if (same(y)) continue;
            uint32_t end = y + 1u;
            while (end < p.height && !same(end)) ++end;
            const size_t from_b = size_t{y} * row_bytes, len_b = size_t{end - y} * row_bytes;
            memcpy(&_shown[from_b], src_bytes + from_b, len_b);
            if (y < dirty_y0) dirty_y0 = y;
            if (end > dirty_y1) dirty_y1 = end;
            if (!upload_band(y, end)) return false;
            changed_rows += end - y;
            any = true;
            y = end;
        }
        if (changed_rows * 4u >= p.height * 3u) _full_streak = static_cast<uint8_t>(_full_streak + 1u);
        else _full_streak = 0;
    }
    if (!any) return true;
    if (_window) return _drm.submit() == 0 && request(abi::WmOp::kCommit) == 0;
    const uint32_t w = _width < _drm.width ? _width : _drm.width, h = _height < _drm.height ? _height : _drm.height;
    const uint32_t x = (_drm.width - w) / 2u, y0 = (_drm.height - h) / 2u;
    const uint32_t dy0 = _gpu_scale ? static_cast<uint32_t>(uint64_t{dirty_y0} * h / p.height) : dirty_y0;
    const uint32_t dy1_raw = _gpu_scale ? static_cast<uint32_t>((uint64_t{dirty_y1} * h + p.height - 1u) / p.height) : dirty_y1;
    const uint32_t dy = dy0 < h ? dy0 : h, dy1 = dy1_raw < h ? dy1_raw : h, dh = dy1 > dy ? dy1 - dy : 0u;
    if (dh) {
        if (_gpu_scale && _flip_count >= 2u) {
            const uint32_t dst_bo = _flip_bo[_flip_idx];
            _flip_idx = (_flip_idx + 1u) % _flip_count;
            const bool hw_linear = (_drm.caps & abi::kDrmCapCompositeHw) != 0 && ((w % p.width) != 0 || (h % p.height) != 0);
            const uint32_t flags = hw_linear ? abi::kCompLinear : 0u;
            _drm.begin(abi::GpuCmdOp::kComposite);
            _drm.put(dst_bo, _surface, abi::kPipeNone, static_cast<uint32_t>(abi::CompOp::kSrc), flags, 0u, 0xffffffffu,
                     x, y0, w, h);
            _drm.put(x, y0, w, h, 0u, 0u, p.width, p.height);
            _drm.end();
            const uint32_t flip_flags = (_drm.caps & abi::kDrmCapBufferedFlip)
                                            ? (abi::kPageFlipFlagBuffered | abi::kPageFlipFlagMailbox)
                                            : 0u;
            _drm.begin(abi::GpuCmdOp::kPresent);
            _drm.put(dst_bo, 0u, 0u, _drm.width, _drm.height, flip_flags);
            _drm.end();
            return _drm.submit() == 0;
        }
        if (_gpu_scale) {
            const bool hw_linear = (_drm.caps & abi::kDrmCapCompositeHw) != 0 && ((w % p.width) != 0 || (h % p.height) != 0);
            const uint32_t flags = hw_linear ? abi::kCompLinear : 0u;
            // Clip to the dirty band while passing the full quad so sub-pixel sampling stays exact across partial updates.
            _drm.begin(abi::GpuCmdOp::kComposite);
            _drm.put(abi::kDrmHandleScanout, _surface, abi::kPipeNone, static_cast<uint32_t>(abi::CompOp::kSrc), flags, 0u, 0xffffffffu,
                     x, y0 + dy, w, dh);
            _drm.put(x, y0, w, h, 0u, 0u, p.width, p.height);
            _drm.end();
        } else {
            _drm.begin(abi::GpuCmdOp::kBlit2d);
            _drm.put(abi::kDrmHandleScanout, _surface, x, y0 + dy, 0u, dy, w, dh);
            _drm.end();
        }
        _drm.begin(abi::GpuCmdOp::kPresent);
        _drm.put(abi::kDrmHandleScanout, x, y0 + dy, w, dh, 0u);
        _drm.end();
    }
    return _drm.submit() == 0;
}

bool Window::present_one(Picture& p, const DirtyMask& dirty) {
    if (__atomic_load_n(&_failed, __ATOMIC_ACQUIRE) || !_drm.open(2u << 20)) return fail();
    if (!_width) connect();
    uint32_t width = 0, height = 0;
    fit(p, width, height);
    if (!width || !height) return true;
    const bool has_comp = (_drm.caps & abi::kDrmCapComposite) != 0;
    if (!has_comp) width = p.width, height = p.height;
    const bool filter_active = _filter_spec.active();
    const bool want_gpu_scale = !filter_active && has_comp && (p.width != width || p.height != height);
    const uint32_t want_sw = want_gpu_scale ? p.width : width;
    const uint32_t want_sh = want_gpu_scale ? p.height : height;
    const abi::Fmt2d want_fmt = sanitize_fmt(p.format);
    return (((_width && width == _width && height == _height && want_sw == _surf_w && want_sh == _surf_h && want_fmt == _req_fmt) ||
             open(width, height, p.width, p.height, want_fmt)) &&
            draw(p, dirty)) ||
           fail();
}

void Window::recycle_buffer(std::vector<uint32_t>& buf) {
    if (!buf.capacity()) return;
    if (_free_count < 2u) {
        _free_pixels[_free_count++].swap(buf);
    } else {
        const uint32_t slot = _free_pixels[0].capacity() <= _free_pixels[1].capacity() ? 0u : 1u;
        if (_free_pixels[slot].capacity() < buf.capacity()) _free_pixels[slot].swap(buf);
    }
}

void Window::take_buffer(std::vector<uint32_t>& dst) {
    if (!_free_count) return;
    const uint32_t best = (_free_count == 2u && _free_pixels[1].capacity() > _free_pixels[0].capacity()) ? 1u : 0u;
    if (_free_pixels[best].capacity() <= dst.capacity() && (!dst.empty() || _free_pixels[best].empty())) return;
    dst.swap(_free_pixels[best]);
    if (!_free_pixels[best].capacity()) {
        if (best == 0u && _free_count == 2u) _free_pixels[0].swap(_free_pixels[1]);
        --_free_count;
    }
}

void Window::recycle_buffer16(std::vector<uint16_t>& buf) {
    if (!buf.capacity()) return;
    if (_free_count16 < 2u) {
        _free_pixels16[_free_count16++].swap(buf);
    } else {
        const uint32_t slot = _free_pixels16[0].capacity() <= _free_pixels16[1].capacity() ? 0u : 1u;
        if (_free_pixels16[slot].capacity() < buf.capacity()) _free_pixels16[slot].swap(buf);
    }
}

void Window::take_buffer16(std::vector<uint16_t>& dst) {
    if (!_free_count16) return;
    const uint32_t best = (_free_count16 == 2u && _free_pixels16[1].capacity() > _free_pixels16[0].capacity()) ? 1u : 0u;
    if (_free_pixels16[best].capacity() <= dst.capacity() && (!dst.empty() || _free_pixels16[best].empty())) return;
    dst.swap(_free_pixels16[best]);
    if (!_free_pixels16[best].capacity()) {
        if (best == 0u && _free_count16 == 2u) _free_pixels16[0].swap(_free_pixels16[1]);
        --_free_count16;
    }
}

void Window::present_loop() {
    Picture cur{};
    for (;;) {
        const uint32_t seen = _wake.count();
        {
            Guard guard(_mutex);
            if (_quit) break;
            if (!_has_pending) {
                // Unlock before waiting on futex.
            } else {
                cur.width = _pending.width, cur.height = _pending.height, cur.sx = _pending.sx, cur.sy = _pending.sy;
                cur.format = _pending.format;
                if (cur.is16()) cur.pixels16.swap(_pending.pixels16);
                else cur.pixels.swap(_pending.pixels);
                _pending_dirty.move_to(_cur_dirty);
                _has_pending = false;
                goto have_frame;
            }
        }
        _wake.wait(seen);
        continue;
    have_frame:
        const bool ok = present_one(cur, _cur_dirty);
        Guard guard(_mutex);
        if (!_has_pending) _pic_w = cur.width, _pic_h = cur.height, _pic_fmt = cur.format;
        _last_sx = cur.sx, _last_sy = cur.sy;
        if (cur.is16()) recycle_buffer16(cur.pixels16);
        else recycle_buffer(cur.pixels);
        if (!ok) __atomic_store_n(&_shown_flag, false, __ATOMIC_RELEASE);
    }
    close_drm();
    Guard guard(_mutex);
    _cur_dirty.clear();
    _started = false;
}

bool Window::show(Picture& p, bool consume, uint32_t dirty_y0, uint32_t dirty_y1, uint64_t dirty_bands) {
    if (__atomic_load_n(&_failed, __ATOMIC_ACQUIRE)) return false;
    const size_t npix = size_t{p.width} * p.height;
    if (!p.width || !p.height || p.count() < npix) return false;
    const abi::Fmt2d fmt = sanitize_fmt(p.format);
    const bool is16 = (fmt == abi::Fmt2d::kRgb565 || fmt == abi::Fmt2d::kXrgb1555);
    const bool req_bands = dirty_bands != 0ull && dirty_bands != ~0ull && p.height <= kMaxDirtyRows;
    const bool req_range = !req_bands && dirty_y1 != ~0u && p.height <= kMaxDirtyRows;
    const bool req_dirty = req_bands || req_range;
    bool run_sync = false;
    {
        Guard guard(_mutex);
        if (__atomic_load_n(&_failed, __ATOMIC_ACQUIRE)) return false;
        const bool same_dims = _started && __atomic_load_n(&_shown_flag, __ATOMIC_RELAXED) &&
                               p.width == _pic_w && p.height == _pic_h &&
                               p.sx == _pic_sx && p.sy == _pic_sy && fmt == _pic_fmt;
        uint32_t cy0 = 0, cy1 = p.height;
        if (req_range && same_dims) {
            cy1 = dirty_y1 < p.height ? dirty_y1 : p.height;
            cy0 = dirty_y0 < cy1 ? dirty_y0 : cy1;
            if (cy0 == cy1) return true;
        }
        const bool partial = same_dims && ((req_bands) || (req_range && (cy0 > 0 || cy1 < p.height)));
        _pending.width = p.width, _pending.height = p.height, _pending.sx = p.sx, _pending.sy = p.sy;
        _pending.format = fmt;
        _pic_w = p.width, _pic_h = p.height, _pic_sx = p.sx, _pic_sy = p.sy, _pic_fmt = fmt;
        if (!same_dims) _pending_dirty.clear();

        const size_t pend_count = is16 ? _pending.pixels16.size() : _pending.pixels.size();
        const bool merge_partial = partial && _has_pending && pend_count == npix;
        if (consume && !merge_partial) {
            if (is16) {
                _pending.pixels16.swap(p.pixels16);
                take_buffer16(p.pixels16);
            } else {
                _pending.pixels.swap(p.pixels);
                take_buffer(p.pixels);
            }
            if (req_dirty) {
                if (!_has_pending || !_pending_dirty.active) _pending_dirty.clear();
                if (req_bands && same_dims) _pending_dirty.mark_bands(dirty_bands, p.height);
                else if (partial) _pending_dirty.mark(cy0, cy1);
                else _pending_dirty.mark(0, p.height);
            } else {
                _pending_dirty.clear();
            }
        } else {
            if (is16) {
                if (_pending.pixels16.size() != npix) {
                    take_buffer16(_pending.pixels16);
                    _pending.pixels16.resize(npix);
                }
            } else {
                if (_pending.pixels.size() != npix) {
                    take_buffer(_pending.pixels);
                    _pending.pixels.resize(npix);
                }
            }
            const size_t row_bytes = size_t{p.width} * (is16 ? 2u : 4u);
            auto* dst_base = static_cast<uint8_t*>(_pending.data());
            const auto* src_base = static_cast<const uint8_t*>(p.data());
            const bool need_full_copy = !same_dims || (_filter_spec.active() && !_has_pending);
            if (!need_full_copy && (merge_partial || (partial && (!_has_pending || _pending_dirty.active)))) {
                if (req_bands) {
                    const uint32_t band_h = (p.height + 63u) >> 6;
                    for (uint64_t rem = dirty_bands; rem;) {
                        const uint32_t b0 = static_cast<uint32_t>(__builtin_ctzll(rem));
                        const uint64_t shifted = rem >> b0;
                        const uint32_t run = (shifted == ~0ull) ? (64u - b0) : static_cast<uint32_t>(__builtin_ctzll(~shifted));
                        rem &= (b0 + run >= 64u) ? 0ull : ~(((uint64_t{1} << run) - 1u) << b0);
                        const uint32_t y0 = b0 * band_h;
                        if (y0 >= p.height) break;
                        const uint32_t y1 = (b0 + run) * band_h < p.height ? (b0 + run) * band_h : p.height;
                        memcpy(dst_base + size_t{y0} * row_bytes, src_base + size_t{y0} * row_bytes, size_t{y1 - y0} * row_bytes);
                    }
                    if (!merge_partial || _pending_dirty.active) _pending_dirty.mark_bands(dirty_bands, p.height);
                } else {
                    if (row_bytes && cy1 > cy0)
                        memcpy(dst_base + size_t{cy0} * row_bytes, src_base + size_t{cy0} * row_bytes, size_t{cy1 - cy0} * row_bytes);
                    if (!merge_partial || _pending_dirty.active) _pending_dirty.mark(cy0, cy1);
                }
            } else {
                memcpy(dst_base, src_base, size_t{p.height} * row_bytes);
                _pending_dirty.clear();
                if (req_bands && same_dims) _pending_dirty.mark_bands(dirty_bands, p.height);
                else if (req_dirty) _pending_dirty.mark(0, p.height);
            }
        }
        _has_pending = true;
        __atomic_store_n(&_shown_flag, true, __ATOMIC_RELEASE);
        if (_last_sx && _last_sy) p.sx = _last_sx, p.sy = _last_sy;
        if (!_started) {
            _quit = false;
            _started = _thread.start<Window, &Window::present_loop>(*this);
            if (!_started) {
                run_sync = true, _has_pending = false;
                _pending_dirty.move_to(_cur_dirty);
            }
        }
    }
    if (run_sync) {
        const bool ok = present_one(_pending, _cur_dirty);
        if (consume) {
            if (is16) _pending.pixels16.swap(p.pixels16);
            else _pending.pixels.swap(p.pixels);
            p.sx = _pending.sx, p.sy = _pending.sy;
        }
        return ok;
    }
    _wake.signal(1);
    return true;
}

bool Window::fail() {
    close_drm();
    if (!__atomic_exchange_n(&_failed, true, __ATOMIC_ACQ_REL)) fputs("\r\nvrtl: cannot show the screen: is gpu-srv running?\r\n", stderr);
    __atomic_store_n(&_shown_flag, false, __ATOMIC_RELEASE);
    return false;
}

} // namespace vrtl
