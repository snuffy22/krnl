// Tiered GPU/2D desktop compositor (/wm/{status,session} + legacy /dev/wmctl)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/cursor.h"
#include "abi/input.h"
#include "abi/wm.h"
#include "common/drm2d.h"
#include "common/psf_font.h"
#include "common/ring_client.h"
#include "common/vec.h"
#include "region.h"

namespace {

constexpr uint32_t kTitleH = 22u;
constexpr uint32_t kBorder = 2u;
constexpr size_t   kMaxWins = 16u;
constexpr size_t   kMaxWinEvents = 32u;
constexpr uint32_t kBgRgb = 0x161B26u;
constexpr uint32_t kFocusTitleRgb = 0x2B5B84u;
constexpr uint32_t kIdleTitleRgb  = 0x283040u;
constexpr uint32_t kFocusBorderRgb = 0x5A8BC0u;
constexpr uint32_t kBorderRgb     = 0x465468u;
constexpr uint32_t kCloseBtnFocusRgb = 0xC04848u;
constexpr uint32_t kCloseBtnIdleRgb  = 0x623A3Au;
constexpr uint32_t kMaxBtnFocusRgb   = 0x3A7CA5u;
constexpr uint32_t kMaxBtnIdleRgb    = 0x3A4556u;
constexpr uint32_t kGripRgb          = 0x7A90ACu;
constexpr uint32_t kMinWinW          = 160u;
constexpr uint32_t kMinWinH          = 120u;
constexpr uint32_t kTitleTextFocusRgb = 0xFFFFFFu;
constexpr uint32_t kTitleTextIdleRgb  = 0xA8B4C4u;
constexpr uint32_t kClientBgRgb   = 0x10141Eu;

enum WmNode : uint32_t {
    kNodeRootDir = 1u,
    kNodeStatus  = 2u,
    kNodeSessionBase = 16u, // fid >= 16: per-client /wm/session open
};

bool eq_str(const char* s, size_t n, const char* lit) {
    size_t i = 0;
    while (lit[i] != '\0') {
        if (i >= n || s[i] != lit[i]) return false;
        ++i;
    }
    return i == n;
}

bool starts_with(const char* s, size_t len, const char* pfx) {
    size_t i = 0;
    while (pfx[i] != '\0') {
        if (i >= len || s[i] != pfx[i]) return false;
        ++i;
    }
    return true;
}

uint32_t parse_dec(const char* s, size_t len, size_t* pos) {
    while (*pos < len && (s[*pos] == ' ' || s[*pos] == '\t')) ++(*pos);
    uint32_t v = 0;
    while (*pos < len && s[*pos] >= '0' && s[*pos] <= '9') {
        v = v * 10u + static_cast<uint32_t>(s[(*pos)++] - '0');
    }
    return v;
}

bool read_file(usr::SharedPage& page, int32_t fd, usr::Vec<char>& out) {
    out.clear();
    int32_t n;
    while ((n = page.read(fd, out.size())) > 0)
        if (!out.append(page.data(), static_cast<size_t>(n))) return false;
    return n == 0 && !out.empty();
}

struct Window {
    bool     used = false;
    uint32_t id = 0;
    uint32_t session_fid = 0; // 0 for legacy /dev/wmctl windows
    uint32_t owner_pid = 0;
    uint32_t flags = abi::kWmFlagOpaque;
    int32_t  x = 24, y = 36;  // client content top-left
    uint32_t w = 320, h = 240;
    int32_t  saved_x = 24, saved_y = 36;
    uint32_t saved_w = 320, saved_h = 240;
    bool     saved_borderless = false;
    uint32_t bo[2]{0u, 0u};   // imported GEM handles (double-buffered)
    uint32_t bo_w[2]{0u, 0u};
    uint32_t bo_h[2]{0u, 0u};
    uint32_t bo_pitch[2]{0u, 0u};
    bool     bo_vram[2]{false, false};
    uint32_t active_slot = 0u;
    bool     has_buf = false;
    bool     hide_pointer = false;
    wm::Rect pointer_clip{};
    char     title[32]{};
    abi::WmEvent evq[kMaxWinEvents]{};
    uint32_t ev_head = 0u;
    uint32_t ev_tail = 0u;

    void push_event(const abi::WmEvent& ev) {
        // Coalesce consecutive resize or pointer-move events so live dragging never overflows the queue.
        if (ev_tail > ev_head &&
            (ev.type == static_cast<uint16_t>(abi::WmEvType::kResize) ||
             ev.type == static_cast<uint16_t>(abi::WmEvType::kPointerMove))) {
            abi::WmEvent& prev = evq[(ev_tail - 1u) % kMaxWinEvents];
            if (prev.type == ev.type && prev.win_id == ev.win_id) {
                if ((ev.pad & prev.pad & abi::kWmPointerDelta) != 0u) {
                    prev.a = ev.a;
                    prev.b = ev.b;
                    prev.c += ev.c;
                    prev.d += ev.d;
                    return;
                }
                prev = ev;
                return;
            }
        }
        if (ev_tail - ev_head >= kMaxWinEvents) ++ev_head; // drop oldest on overflow
        evq[ev_tail % kMaxWinEvents] = ev;
        ++ev_tail;
    }

    wm::Rect content_rect() const { return wm::Rect::xywh(x, y, static_cast<int32_t>(w), static_cast<int32_t>(h)); }

    wm::Rect frame_rect() const {
        if (flags & abi::kWmFlagBorderless) return content_rect();
        return wm::Rect{
            x - static_cast<int32_t>(kBorder),
            y - static_cast<int32_t>(kTitleH),
            x + static_cast<int32_t>(w) + static_cast<int32_t>(kBorder),
            y + static_cast<int32_t>(h) + static_cast<int32_t>(kBorder),
        };
    }

    wm::Rect title_rect() const {
        if (flags & abi::kWmFlagBorderless) return wm::Rect{};
        const wm::Rect fr = frame_rect();
        return wm::Rect{fr.x0, fr.y0, fr.x1, y};
    }

    wm::Rect close_btn_rect() const {
        if (flags & abi::kWmFlagBorderless) return wm::Rect{};
        const wm::Rect fr = frame_rect();
        return wm::Rect::xywh(fr.x1 - 18, fr.y0 + 4, 14, 14);
    }

    wm::Rect max_btn_rect() const {
        if (flags & abi::kWmFlagBorderless) return wm::Rect{};
        const wm::Rect fr = frame_rect();
        return wm::Rect::xywh(fr.x1 - 36, fr.y0 + 4, 14, 14);
    }

    wm::Rect resize_grip_rect() const {
        if (flags & abi::kWmFlagBorderless) return wm::Rect{};
        const wm::Rect fr = frame_rect();
        return wm::Rect{fr.x1 - 14, fr.y1 - 14, fr.x1, fr.y1};
    }
};

struct Compositor {
    abi::IoRing* ring = nullptr;
    usr::Drm2d*  drm = nullptr;
    usr::SharedPage* io_page = nullptr;
    bool         drm_ready = false;
    uint32_t     width = 640, height = 480;
    uint32_t     tier = 1u;
    uint32_t     scan_bo[2]{0u, 0u};
    uint32_t     back_idx = 0u;
    bool         double_buf = false;
    uint32_t     next_win_id = 1u;
    uint32_t     next_session_fid = kNodeSessionBase;
    uint32_t     frames = 0u;
    uint32_t     direct_flips = 0u;
    bool         direct_active = false;
    uint32_t     direct_scan_bo = 0u;
    int32_t      focused_id = 0;
    bool         hw_cursor = false;
    int32_t      fb_ctl_fd = -1;
    int32_t      mouse_fd = -1;
    int32_t      kbd_fd = -1;
    int32_t      cur_x = 320, cur_y = 240;
    uint32_t     drag_win_id = 0u;
    int32_t      drag_off_x = 0, drag_off_y = 0;
    uint32_t     resize_win_id = 0u;
    int32_t      resize_start_x = 0, resize_start_y = 0;
    uint32_t     resize_orig_w = 0u, resize_orig_h = 0u;
    uint32_t     input_retry_ticks = 0u;
    usr::PsfFont font;
    usr::Vec<char> cursor_file;

    Window       wins[kMaxWins]{};
    uint32_t     z_order[kMaxWins]{}; // indices into wins[], 0 = topmost
    size_t       z_count = 0;
    wm::Rect     dirty[2]{};

    void damage(wm::Rect r) {
        if (r.empty()) return;
        for (uint32_t i = 0; i < 2u; ++i) {
            if (dirty[i].empty()) {
                dirty[i] = r;
            } else {
                if (r.x0 < dirty[i].x0) dirty[i].x0 = r.x0;
                if (r.y0 < dirty[i].y0) dirty[i].y0 = r.y0;
                if (r.x1 > dirty[i].x1) dirty[i].x1 = r.x1;
                if (r.y1 > dirty[i].y1) dirty[i].y1 = r.y1;
            }
        }
    }

    void damage_all() {
        damage(wm::Rect{0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)});
    }

    uint32_t alloc_session_fid() {
        constexpr uint32_t kMaxSessionFid = 0x7FFFFFFFu;
        for (size_t tries = 0; tries <= kMaxWins; ++tries) {
            if (next_session_fid < kNodeSessionBase || next_session_fid > kMaxSessionFid)
                next_session_fid = kNodeSessionBase;
            const uint32_t fid = next_session_fid;
            next_session_fid = (fid == kMaxSessionFid) ? kNodeSessionBase : (fid + 1u);
            bool in_use = false;
            for (size_t i = 0; i < kMaxWins; ++i) {
                if (wins[i].used && wins[i].session_fid == fid) {
                    in_use = true;
                    break;
                }
            }
            if (!in_use) return fid;
        }
        return kNodeSessionBase;
    }

    bool pointer_released = false;
    bool consume_click = false, consume_escape = false;
    int32_t abs_x = -1, abs_y = -1;

    Window* pointer_owner() {
        if (pointer_released || drag_win_id || resize_win_id || !focused_id) return nullptr;
        const int i = find_win_idx(static_cast<uint32_t>(focused_id));
        return i < 0 ? nullptr : &wins[i];
    }

    bool pointer_hidden() {
        Window* w = pointer_owner();
        if (!w || !w->hide_pointer) return false;
        const auto r = w->content_rect();
        return cur_x >= r.x0 && cur_x < r.x1 && cur_y >= r.y0 && cur_y < r.y1;
    }

    void confine_pointer() {
        Window* w = pointer_owner();
        if (!w || w->pointer_clip.empty()) return;
        const auto c = w->pointer_clip;
        auto r = wm::intersect(w->content_rect(), {w->x + c.x0, w->y + c.y0, w->x + c.x1, w->y + c.y1});
        r = wm::intersect(r, {0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)});
        if (r.empty()) return;
        if (cur_x < r.x0) cur_x = r.x0;
        if (cur_y < r.y0) cur_y = r.y0;
        if (cur_x >= r.x1) cur_x = r.x1 - 1;
        if (cur_y >= r.y1) cur_y = r.y1 - 1;
    }

    void refresh_pointer() {
        if (!hw_cursor) damage(wm::Rect::xywh(cur_x, cur_y, 10, 12));
        confine_pointer();
        if (hw_cursor) update_hw_cursor();
        else damage(wm::Rect::xywh(cur_x, cur_y, 10, 12));
    }

    void update_hw_cursor() {
        if (fb_ctl_fd < 0 || !ring) return;
        char cmd[48];
        const size_t p = usr::fmt_buf(cmd, "cursor %u %u %u",
                                      static_cast<unsigned>(cur_x < 0 ? 0 : cur_x),
                                      static_cast<unsigned>(cur_y < 0 ? 0 : cur_y), pointer_hidden() ? 0u : 1u);
        (void)usr::ring_call(*ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fb_ctl_fd),
                                                  reinterpret_cast<uintptr_t>(cmd), static_cast<uint32_t>(p), 0, 130));
    }

    void init_input() {
        if (!ring || !io_page) return;
        if (fb_ctl_fd < 0) {
            fb_ctl_fd = usr::p9_open(*ring, "/dev/fb0/ctl", abi::kOpenRead | abi::kOpenWrite);
            if (fb_ctl_fd >= 0) {
                const int32_t n = io_page->read(fb_ctl_fd, 0, true, 512u);
                const char* ctl = io_page->data();
                if (n > 0 && ctl) {
                    for (int32_t i = 0; i + 11 <= n; ++i) {
                        if (starts_with(ctl + i, static_cast<size_t>(n - i), "hw_cursor=1")) {
                            hw_cursor = true;
                            break;
                        }
                    }
                }
                if (hw_cursor) update_hw_cursor();
            }
        }
        // HID reads consume events. Reserve both queues while a window has
        // focus so the console terminal cannot take a key or button release.
        if (!focused_id) return;
        constexpr uint32_t flags = abi::kOpenRead | abi::kOpenExclusive;
        if (mouse_fd < 0) mouse_fd = usr::p9_open(*ring, "/dev/mouse", flags);
        if (kbd_fd < 0) kbd_fd = usr::p9_open(*ring, "/dev/kbd", flags);
    }

    void close_input_fd(int32_t& fd) {
        if (fd < 0) return;
        usr::ring_call(*ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 1));
        fd = -1;
    }

    void release_input() {
        close_input_fd(kbd_fd);
        close_input_fd(mouse_fd);
        input_retry_ticks = 0u;
    }

    void init_gpu() {
        if (!drm || !drm->open()) return;
        drm_ready = true;
        if (drm->width > 0 && drm->height > 0) {
            width = drm->width;
            height = drm->height;
        }
        cur_x = static_cast<int32_t>(width / 2u);
        cur_y = static_cast<int32_t>(height / 2u);
        tier = (drm->caps & (abi::kDrmCapCompositeHw | abi::kDrmCapPipeHw)) ? 2u : 1u;
        // Double-buffered VRAM scanout BOs for tear-free Tier 2 compositing.
        if (drm->caps & abi::kDrmCapHwScanout) {
            const uint32_t flags = abi::kGemFlagVram | abi::kGemFlagScanout;
            scan_bo[0] = drm->create(drm->fmt, width, height, 0, flags); // in the screen's format, so they flip
            scan_bo[1] = drm->create(drm->fmt, width, height, 0, flags);
            if (scan_bo[0] && scan_bo[1]) {
                double_buf = true;
            } else {
                if (scan_bo[0]) drm->destroy(scan_bo[0]);
                if (scan_bo[1]) drm->destroy(scan_bo[1]);
                scan_bo[0] = scan_bo[1] = 0u;
            }
        }
        damage_all();
    }

    int find_win_idx(uint32_t win_id) const {
        for (size_t i = 0; i < kMaxWins; ++i)
            if (wins[i].used && wins[i].id == win_id) return static_cast<int>(i);
        return -1;
    }

    void set_focus(int32_t new_focus_id) {
        if (focused_id == new_focus_id) return;
        const int old_idx = focused_id > 0 ? find_win_idx(static_cast<uint32_t>(focused_id)) : -1;
        if (old_idx >= 0) {
            damage(wins[old_idx].frame_rect());
            wins[old_idx].push_event(abi::WmEvent{static_cast<uint16_t>(abi::WmEvType::kFocus), 0, wins[old_idx].id, 0, 0, 0, 0});
        }
        const bool had_focus = focused_id != 0;
        focused_id = new_focus_id;
        pointer_released = consume_click = consume_escape = false;
        abs_x = abs_y = -1;
        refresh_pointer();
        if (!focused_id) {
            release_input();
        } else if (!had_focus) {
            input_retry_ticks = 0u;
            init_input();
        }
        const int new_idx = focused_id > 0 ? find_win_idx(static_cast<uint32_t>(focused_id)) : -1;
        if (new_idx >= 0) {
            damage(wins[new_idx].frame_rect());
            wins[new_idx].push_event(abi::WmEvent{static_cast<uint16_t>(abi::WmEvType::kFocus), 0, wins[new_idx].id, 1, 0, 0, 0});
        }
    }

    void raise_idx(uint32_t idx) {
        size_t pos = z_count;
        for (size_t i = 0; i < z_count; ++i)
            if (z_order[i] == idx) { pos = i; break; }
        if (pos == z_count) {
            for (size_t i = z_count; i > 0; --i) z_order[i] = z_order[i - 1u];
            z_order[0] = idx;
            ++z_count;
        } else {
            for (size_t i = pos; i > 0; --i) z_order[i] = z_order[i - 1u];
            z_order[0] = idx;
        }
        damage(wins[idx].frame_rect());
        set_focus(static_cast<int32_t>(wins[idx].id));
    }

    void remove_from_z(uint32_t idx) {
        damage(wins[idx].frame_rect());
        if (drag_win_id == wins[idx].id) drag_win_id = 0u;
        if (resize_win_id == wins[idx].id) resize_win_id = 0u;
        for (size_t i = 0; i < z_count; ++i) {
            if (z_order[i] == idx) {
                for (size_t j = i + 1u; j < z_count; ++j) z_order[j - 1u] = z_order[j];
                --z_count;
                break;
            }
        }
        set_focus((z_count > 0) ? static_cast<int32_t>(wins[z_order[0]].id) : 0);
    }

    void leave_direct_scanout_if_using(uint32_t bo_handle) {
        if (!direct_active || direct_scan_bo == 0u || (bo_handle != 0u && direct_scan_bo != bo_handle)) return;
        if (drm_ready && drm && double_buf) {
            (void)drm->page_flip(scan_bo[back_idx ^ 1u]);
        }
        direct_active = false;
        direct_scan_bo = 0u;
    }

    void release_win_bos(Window& w) {
        if (!drm_ready || !drm) return;
        for (uint32_t s = 0; s < 2u; ++s) {
            if (w.bo[s]) {
                leave_direct_scanout_if_using(w.bo[s]);
                drm->destroy(w.bo[s]);
                w.bo[s] = 0u;
                w.bo_w[s] = w.bo_h[s] = w.bo_pitch[s] = 0u;
                w.bo_vram[s] = false;
            }
        }
        w.has_buf = false;
    }

    // Place windows side-by-side automatically so 2+ 3D clients are immediately visible next to each other.
    void choose_placement(uint32_t w, uint32_t h, int32_t* out_x, int32_t* out_y) const {
        if (z_count == 0) {
            *out_x = 24;
            *out_y = 40;
            return;
        }
        // Try placing immediately to the right of the rightmost window on the top row.
        int32_t right_edge = 24;
        for (size_t i = 0; i < z_count; ++i) {
            const Window& other = wins[z_order[i]];
            if (other.y < 120) {
                const int32_t re = other.x + static_cast<int32_t>(other.w) + 24;
                if (re > right_edge) right_edge = re;
            }
        }
        if (right_edge + static_cast<int32_t>(w) + 16 <= static_cast<int32_t>(width)) {
            *out_x = right_edge;
            *out_y = 40;
            return;
        }
        const int32_t step = static_cast<int32_t>((z_count % 6u) * 32u);
        *out_x = 32 + step;
        *out_y = 48 + step;
        if (*out_x + static_cast<int32_t>(w) > static_cast<int32_t>(width)) *out_x = 16;
        if (*out_y + static_cast<int32_t>(h) > static_cast<int32_t>(height)) *out_y = 32;
    }

    int32_t create_window(uint32_t session_fid, uint32_t pid, uint32_t w, uint32_t h,
                          uint32_t flags, const char* title) {
        size_t owned = 0;
        size_t slot = kMaxWins;
        for (size_t i = 0; i < kMaxWins; ++i) {
            if (!wins[i].used && slot == kMaxWins) slot = i;
            if (wins[i].used && wins[i].owner_pid == pid) ++owned;
        }
        if (slot == kMaxWins || owned >= 16u) return abi::kErrNoMem;

        Window& win = wins[slot];
        win = Window{};
        win.used = true;
        win.id = next_win_id++;
        win.session_fid = session_fid;
        win.owner_pid = pid;
        win.flags = flags;
        if (flags & abi::kWmFlagFullscreen) {
            win.flags |= abi::kWmFlagBorderless;
            win.w = width;
            win.h = height;
            win.x = 0;
            win.y = 0;
        } else {
            win.w = (w >= 32u && w <= width) ? w : 320u;
            win.h = (h >= 32u && h <= height) ? h : 240u;
            choose_placement(win.w, win.h, &win.x, &win.y);
        }
        if (title) {
            for (size_t i = 0; i < sizeof(win.title) - 1u && title[i]; ++i) win.title[i] = title[i];
        }
        raise_idx(static_cast<uint32_t>(slot));
        composite();
        return static_cast<int32_t>(win.id);
    }

    int32_t destroy_window(uint32_t win_id, uint32_t session_fid) {
        const int idx = find_win_idx(win_id);
        if (idx < 0) return abi::kErrNoEnt;
        if (session_fid != 0u && wins[idx].session_fid != session_fid) return abi::kErrPerm;
        release_win_bos(wins[idx]);
        remove_from_z(static_cast<uint32_t>(idx));
        wins[idx] = Window{};
        composite();
        return 0;
    }

    void close_session(uint32_t session_fid) {
        bool changed = false;
        for (size_t i = 0; i < kMaxWins; ++i) {
            if (wins[i].used && wins[i].session_fid == session_fid) {
                release_win_bos(wins[i]);
                remove_from_z(static_cast<uint32_t>(i));
                wins[i] = Window{};
                changed = true;
            }
        }
        if (changed) composite();
    }

    void emit_fill(uint32_t dst_bo, wm::Rect r, uint32_t rgb) {
        if (r.empty() || !drm_ready || !drm) return;
        if (drm->room() < 16u) (void)drm->submit();
        drm->begin(abi::GpuCmdOp::kFillRect);
        drm->put(dst_bo, static_cast<uint32_t>(r.x0), static_cast<uint32_t>(r.y0),
                 static_cast<uint32_t>(r.width()), static_cast<uint32_t>(r.height()), rgb);
        drm->end();
    }

    void emit_blit(uint32_t dst_bo, uint32_t src_bo, int32_t dx, int32_t dy,
                   int32_t sx, int32_t sy, int32_t w, int32_t h) {
        if (w <= 0 || h <= 0 || !drm_ready || !drm) return;
        if (drm->room() < 16u) (void)drm->submit();
        drm->begin(abi::GpuCmdOp::kBlit2d);
        drm->put(dst_bo, src_bo,
                 static_cast<uint32_t>(dx), static_cast<uint32_t>(dy),
                 static_cast<uint32_t>(sx), static_cast<uint32_t>(sy),
                 static_cast<uint32_t>(w), static_cast<uint32_t>(h));
        drm->end();
    }

    void emit_composite(uint32_t dst_bo, uint32_t src_bo, const wm::Rect& clip,
                        const wm::Rect& dst, uint32_t sw, uint32_t sh) {
        if (clip.empty() || dst.empty() || !sw || !sh || !drm_ready || !drm) return;
        if (drm->room() < 24u) (void)drm->submit();
        const bool hw_linear = (drm->caps & abi::kDrmCapCompositeHw) != 0 &&
                               ((static_cast<uint32_t>(dst.width()) % sw) != 0 ||
                                (static_cast<uint32_t>(dst.height()) % sh) != 0);
        const uint32_t flags = hw_linear ? abi::kCompLinear : 0u;
        drm->begin(abi::GpuCmdOp::kComposite);
        drm->put(dst_bo, src_bo, abi::kPipeNone, static_cast<uint32_t>(abi::CompOp::kSrc), flags, 0u, 0xffffffffu,
                 static_cast<uint32_t>(clip.x0), static_cast<uint32_t>(clip.y0),
                 static_cast<uint32_t>(clip.width()), static_cast<uint32_t>(clip.height()));
        drm->put(static_cast<uint32_t>(dst.x0), static_cast<uint32_t>(dst.y0),
                 static_cast<uint32_t>(dst.width()), static_cast<uint32_t>(dst.height()),
                 0u, 0u, sw, sh);
        drm->end();
    }

    void emit_fill_clipped(uint32_t dst_bo, const wm::Region<64>& vis, wm::Rect r, uint32_t rgb) {
        if (r.empty()) return;
        for (size_t i = 0; i < vis.count; ++i) {
            const wm::Rect sub = wm::intersect(vis.rects[i], r);
            if (!sub.empty()) emit_fill(dst_bo, sub, rgb);
        }
    }

    void emit_text_clipped(uint32_t dst_bo, const wm::Region<64>& vis, wm::Rect clip,
                           int32_t x, int32_t y, const char* text, uint32_t rgb) {
        if (!font.count() || !text) return;
        utf8::decode(text, usr::cstr_len(text), [&](uint32_t c) {
            const uint32_t cells = utf8::width(c);
            if (cells == 0) return;
            const uint8_t* rows = font.rows(font.glyph(c));
            for (uint32_t row = 0; row < font.height(); ++row) {
                const uint8_t bits = rows[row];
                if (!bits) continue;
                int32_t col = 0;
                while (col < 8) {
                    while (col < 8 && (bits & (0x80u >> col)) == 0u) ++col;
                    const int32_t start = col;
                    while (col < 8 && (bits & (0x80u >> col)) != 0u) ++col;
                    if (col > start) {
                        const wm::Rect run = wm::intersect(wm::Rect::xywh(x + start, y + static_cast<int32_t>(row), col - start, 1), clip);
                        if (!run.empty()) emit_fill_clipped(dst_bo, vis, run, rgb);
                    }
                }
            }
            x += static_cast<int32_t>(cells * 8u);
        });
    }

    void emit_sw_cursor(uint32_t dst_bo) {
        static constexpr uint16_t kOut[12] = {
            0x8000, 0xC000, 0xE000, 0xF000, 0xF800, 0xFC00, 0xFE00, 0xFF00, 0xF800, 0xD800, 0x8C00, 0x0C00
        };
        static constexpr uint16_t kIn[12] = {
            0x0000, 0x4000, 0x6000, 0x7000, 0x7800, 0x7C00, 0x7E00, 0x7000, 0x5000, 0x0800, 0x0400, 0x0000
        };
        const wm::Rect scr{0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)};
        for (int32_t r = 0; r < 12; ++r) {
            auto draw_mask = [&](uint16_t m, uint32_t rgb) {
                int32_t c = 0;
                while (c < 10) {
                    while (c < 10 && (m & (0x8000u >> c)) == 0u) ++c;
                    const int32_t s = c;
                    while (c < 10 && (m & (0x8000u >> c)) != 0u) ++c;
                    if (c > s) emit_fill(dst_bo, wm::intersect(wm::Rect::xywh(cur_x + s, cur_y + r, c - s, 1), scr), rgb);
                }
            };
            draw_mask(kOut[r], 0x000000u);
            draw_mask(kIn[r], 0xFFFFFFu);
        }
    }

    int hit_test(int32_t px, int32_t py) const {
        for (size_t zi = 0; zi < z_count; ++zi) {
            const uint32_t idx = z_order[zi];
            const wm::Rect fr = wins[idx].frame_rect();
            if (px >= fr.x0 && px < fr.x1 && py >= fr.y0 && py < fr.y1) return static_cast<int>(idx);
        }
        return -1;
    }

    void clamp_size(uint32_t& rw, uint32_t& rh, bool borderless = false) const {
        const uint32_t max_w = borderless ? width : ((width > 2u * kBorder) ? (width - 2u * kBorder) : width);
        const uint32_t max_h = borderless ? height : ((height > kTitleH + kBorder) ? (height - kTitleH - kBorder) : height);
        if (rw < kMinWinW) rw = kMinWinW;
        if (rh < kMinWinH) rh = kMinWinH;
        if (rw > max_w) rw = max_w;
        if (rh > max_h) rh = max_h;
    }

    void resize_window_idx(uint32_t idx, uint32_t new_w, uint32_t new_h) {
        Window& w = wins[idx];
        clamp_size(new_w, new_h, (w.flags & abi::kWmFlagBorderless) != 0u);
        if (w.w == new_w && w.h == new_h) return;
        damage(w.frame_rect());
        w.w = new_w;
        w.h = new_h;
        damage(w.frame_rect());
        w.push_event(abi::WmEvent{static_cast<uint16_t>(abi::WmEvType::kResize), 0, w.id,
                                  static_cast<int32_t>(w.w), static_cast<int32_t>(w.h), 0, 0});
    }

    void set_fullscreen(uint32_t idx, bool enable) {
        Window& w = wins[idx];
        const bool is_fs = (w.flags & abi::kWmFlagFullscreen) != 0u;
        if (enable == is_fs) return;
        damage(w.frame_rect());
        if (enable) {
            if ((w.flags & abi::kWmFlagMaximized) == 0u) {
                w.saved_x = w.x;
                w.saved_y = w.y;
                w.saved_w = w.w;
                w.saved_h = w.h;
            }
            w.saved_borderless = (w.flags & abi::kWmFlagBorderless) != 0u;
            w.flags &= ~abi::kWmFlagMaximized;
            w.flags |= abi::kWmFlagFullscreen | abi::kWmFlagBorderless;
            w.x = 0;
            w.y = 0;
            resize_window_idx(idx, width, height);
        } else {
            w.flags &= ~abi::kWmFlagFullscreen;
            if (!w.saved_borderless) w.flags &= ~abi::kWmFlagBorderless;
            w.x = w.saved_x;
            w.y = w.saved_y;
            resize_window_idx(idx, w.saved_w, w.saved_h);
        }
        damage(w.frame_rect());
    }

    void toggle_fullscreen(uint32_t idx) {
        set_fullscreen(idx, (wins[idx].flags & abi::kWmFlagFullscreen) == 0u);
    }

    void toggle_maximize(uint32_t idx) {
        Window& w = wins[idx];
        if (w.flags & abi::kWmFlagFullscreen) {
            set_fullscreen(idx, false);
            return;
        }
        damage(w.frame_rect());
        if (w.flags & abi::kWmFlagMaximized) {
            w.flags &= ~abi::kWmFlagMaximized;
            w.x = w.saved_x;
            w.y = w.saved_y;
            resize_window_idx(idx, w.saved_w, w.saved_h);
        } else {
            w.saved_x = w.x;
            w.saved_y = w.y;
            w.saved_w = w.w;
            w.saved_h = w.h;
            w.flags |= abi::kWmFlagMaximized;
            const bool bl = (w.flags & abi::kWmFlagBorderless) != 0u;
            w.x = bl ? 0 : static_cast<int32_t>(kBorder);
            w.y = bl ? 0 : static_cast<int32_t>(kTitleH);
            const uint32_t mw = bl ? width : (width > 2u * kBorder ? width - 2u * kBorder : width);
            const uint32_t mh = bl ? height : (height > kTitleH + kBorder ? height - kTitleH - kBorder : height);
            resize_window_idx(idx, mw, mh);
        }
        damage(w.frame_rect());
    }

    void composite() {
        if (!drm_ready || !drm) return;

        // Zero-copy fullscreen direct scanout fast path:
        // When the topmost window is fullscreen, opaque, matches the display scanout geometry
        // and pitch in VRAM, and the hardware cursor is active, flip directly to the client's BO.
        if (double_buf && hw_cursor && z_count > 0) {
            const Window& top = wins[z_order[0]];
            const uint32_t src_bo = top.has_buf ? top.bo[top.active_slot] : 0u;
            const uint32_t bw = top.has_buf ? top.bo_w[top.active_slot] : 0u;
            const uint32_t bh = top.has_buf ? top.bo_h[top.active_slot] : 0u;
            const uint32_t bp = top.has_buf ? top.bo_pitch[top.active_slot] : 0u;
            const bool b_vram = top.has_buf && top.bo_vram[top.active_slot];
            const bool pitch_ok = (drm->pitch == 0u) ? (bp == usr::fmt2d_row(drm->fmt, width)) : (bp == drm->pitch);
            if ((top.flags & abi::kWmFlagFullscreen) != 0u &&
                (top.flags & abi::kWmFlagOpaque) != 0u &&
                top.x == 0 && top.y == 0 &&
                top.w == width && top.h == height &&
                src_bo != 0u && bw == width && bh >= height &&
                b_vram && pitch_ok) {
                if (drm->page_flip(src_bo) == 0) {
                    damage_all();
                    direct_active = true;
                    direct_scan_bo = src_bo;
                    ++direct_flips;
                    ++frames;
                    return;
                }
            }
        }
        direct_active = false;
        direct_scan_bo = 0u;

        const uint32_t buf_idx = double_buf ? back_idx : 0u;
        const uint32_t dst_bo = double_buf ? scan_bo[buf_idx] : abi::kDrmHandleScanout;
        const wm::Rect screen{0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)};
        const wm::Rect clip = wm::intersect(dirty[buf_idx], screen);
        if (clip.empty()) return;
        dirty[buf_idx] = wm::Rect{};

        // 1. Compute exact visible regions front-to-back clipped to this buffer's damage rect.
        wm::Region<64> bg_vis{};
        bg_vis.set(clip);
        wm::Region<64> win_vis[kMaxWins]{};
        for (size_t zi = 0; zi < z_count; ++zi) {
            const Window& w = wins[z_order[zi]];
            const wm::Rect fr = wm::intersect(w.frame_rect(), clip);
            win_vis[zi].set(fr);
            for (size_t above = 0; above < zi; ++above) {
                const Window& aw = wins[z_order[above]];
                if (aw.flags & abi::kWmFlagOpaque) win_vis[zi].subtract(aw.frame_rect());
            }
            if (w.flags & abi::kWmFlagOpaque) bg_vis.subtract(fr);
        }

        // 2. Fill visible desktop background rects (zero overdraw under opaque windows).
        for (size_t i = 0; i < bg_vis.count; ++i) emit_fill(dst_bo, bg_vis.rects[i], kBgRgb);

        // 3. Draw windows back-to-front clipped to their visible regions.
        for (size_t rev = z_count; rev > 0; --rev) {
            const size_t zi = rev - 1u;
            const Window& w = wins[z_order[zi]];
            const wm::Region<64>& vis = win_vis[zi];
            if (vis.empty()) continue;

            const wm::Rect cr = w.content_rect();
            const bool focused = (static_cast<int32_t>(w.id) == focused_id);

            // Decorations (titlebar + title text + close button + border) clipped to visible region
            if ((w.flags & abi::kWmFlagBorderless) == 0u) {
                const wm::Rect fr = w.frame_rect();
                const wm::Rect title_r{fr.x0, fr.y0, fr.x1, cr.y0};
                const wm::Rect left_r{fr.x0, cr.y0, cr.x0, fr.y1};
                const wm::Rect right_r{cr.x1, cr.y0, fr.x1, fr.y1};
                const wm::Rect bot_r{cr.x0, cr.y1, cr.x1, fr.y1};
                const wm::Rect close_r = w.close_btn_rect();
                const wm::Rect max_r = w.max_btn_rect();
                const uint32_t trgb = focused ? kFocusTitleRgb : kIdleTitleRgb;
                const uint32_t brgb = focused ? kFocusBorderRgb : kBorderRgb;
                const uint32_t crgb = focused ? kCloseBtnFocusRgb : kCloseBtnIdleRgb;
                const uint32_t mrgb = focused ? kMaxBtnFocusRgb : kMaxBtnIdleRgb;
                const uint32_t txtrgb = focused ? kTitleTextFocusRgb : kTitleTextIdleRgb;
                emit_fill_clipped(dst_bo, vis, title_r, trgb);
                emit_fill_clipped(dst_bo, vis, left_r, brgb);
                emit_fill_clipped(dst_bo, vis, right_r, brgb);
                emit_fill_clipped(dst_bo, vis, bot_r, brgb);
                emit_fill_clipped(dst_bo, vis, max_r, mrgb);
                emit_fill_clipped(dst_bo, vis, close_r, crgb);
                if (w.title[0] != '\0') {
                    const wm::Rect text_clip{fr.x0 + 6, fr.y0 + 2, max_r.x0 - 4, cr.y0 - 2};
                    emit_text_clipped(dst_bo, vis, text_clip, fr.x0 + 8, fr.y0 + 3, w.title, txtrgb);
                }
                const char* max_glyph = (w.flags & abi::kWmFlagMaximized) ? "-" : "+";
                emit_text_clipped(dst_bo, vis, max_r, max_r.x0 + 3, max_r.y0 - 1, max_glyph, 0xFFFFFFu);
                emit_text_clipped(dst_bo, vis, close_r, close_r.x0 + 3, close_r.y0 - 1, "x", 0xFFFFFFu);
                if ((w.flags & abi::kWmFlagMaximized) == 0u) {
                    emit_fill_clipped(dst_bo, vis, wm::Rect{fr.x1 - 10, fr.y1 - 3, fr.x1, fr.y1}, kGripRgb);
                    emit_fill_clipped(dst_bo, vis, wm::Rect{fr.x1 - 3, fr.y1 - 10, fr.x1, fr.y1}, kGripRgb);
                }
            }

            // Client content: zero-copy GPU blit/composite from imported BO (or solid placeholder if no buffer yet)
            const uint32_t src_bo = w.has_buf ? w.bo[w.active_slot] : 0u;
            const uint32_t bw = w.has_buf ? w.bo_w[w.active_slot] : 0u;
            const uint32_t bh = w.has_buf ? w.bo_h[w.active_slot] : 0u;
            const bool scaled = src_bo != 0u && bw > 0u && bh > 0u &&
                                (w.flags & abi::kWmFlagScale) != 0u &&
                                (drm->caps & abi::kDrmCapComposite) != 0u &&
                                (bw != static_cast<uint32_t>(cr.width()) || bh != static_cast<uint32_t>(cr.height()));
            for (size_t i = 0; i < vis.count; ++i) {
                const wm::Rect sub = wm::intersect(vis.rects[i], cr);
                if (sub.empty()) continue;
                if (scaled) {
                    emit_composite(dst_bo, src_bo, sub, cr, bw, bh);
                } else if (src_bo != 0u && bw > 0u && bh > 0u) {
                    const int32_t sx = sub.x0 - cr.x0;
                    const int32_t sy = sub.y0 - cr.y0;
                    const int32_t max_w = static_cast<int32_t>(bw) - sx;
                    const int32_t max_h = static_cast<int32_t>(bh) - sy;
                    const int32_t cw = sub.width() < max_w ? sub.width() : max_w;
                    const int32_t ch = sub.height() < max_h ? sub.height() : max_h;
                    if (cw > 0 && ch > 0) emit_blit(dst_bo, src_bo, sub.x0, sub.y0, sx, sy, cw, ch);
                    if (cw < sub.width()) {
                        const int32_t rx0 = sub.x0 + (cw > 0 ? cw : 0);
                        emit_fill(dst_bo, wm::Rect{rx0, sub.y0, sub.x1, sub.y1}, kClientBgRgb);
                    }
                    if (ch < sub.height() && cw > 0) {
                        const int32_t by0 = sub.y0 + (ch > 0 ? ch : 0);
                        emit_fill(dst_bo, wm::Rect{sub.x0, by0, sub.x0 + cw, sub.y1}, kClientBgRgb);
                    }
                } else {
                    emit_fill(dst_bo, sub, kClientBgRgb);
                }
            }
        }

        if (!hw_cursor && !pointer_hidden()) emit_sw_cursor(dst_bo);

        (void)drm->submit();
        if (double_buf) {
            (void)drm->page_flip(dst_bo);
            back_idx ^= 1u;
        }
        ++frames;
    }

    void poll_input() {
        if (!ring || !focused_id) return;
        if ((mouse_fd < 0 || kbd_fd < 0) && (++input_retry_ticks % 60u) == 1u) init_input();

        bool need_composite = false;
        bool cursor_moved = false;
        int32_t dx = 0, dy = 0;
        const int32_t old_cur_x = cur_x, old_cur_y = cur_y;

        if (mouse_fd >= 0 && io_page) {
            abi::InputEvent evs[16]{};
            const int32_t n = io_page->read(mouse_fd, 0, true, sizeof(evs));
            if (n < 0 && n != abi::kErrAgain) {
                close_input_fd(mouse_fd);
                input_retry_ticks = 0u;
            }
            const size_t count = (n > 0 && io_page->data()) ? static_cast<size_t>(n) / sizeof(abi::InputEvent) : 0u;
            if (count > 0u) __builtin_memcpy(evs, io_page->data(), count * sizeof(abi::InputEvent));
            for (size_t i = 0; i < count; ++i) {
                const auto& ev = evs[i];
                const auto t = static_cast<abi::InputEvType>(ev.type);
                if (t == abi::InputEvType::kRel) {
                    if (ev.code == 0) { dx += ev.value; cur_x += ev.value; cursor_moved = true; }
                    else if (ev.code == 1) { dy += ev.value; cur_y += ev.value; cursor_moved = true; }
                } else if (t == abi::InputEvType::kAbs) {
                    if (ev.code == 0) {
                        const int32_t v = static_cast<int32_t>((static_cast<uint64_t>(ev.value) * width) / 65536u);
                        if (abs_x >= 0) dx += v - abs_x;
                        abs_x = cur_x = v;
                        cursor_moved = true;
                    } else if (ev.code == 1) {
                        const int32_t v = static_cast<int32_t>((static_cast<uint64_t>(ev.value) * height) / 65536u);
                        if (abs_y >= 0) dy += v - abs_y;
                        abs_y = cur_y = v;
                        cursor_moved = true;
                    }
                } else if (t == abi::InputEvType::kBtn) {
                    confine_pointer();
                    if (cur_x < 0) cur_x = 0;
                    if (cur_y < 0) cur_y = 0;
                    if (cur_x >= static_cast<int32_t>(width)) cur_x = static_cast<int32_t>(width) - 1;
                    if (cur_y >= static_cast<int32_t>(height)) cur_y = static_cast<int32_t>(height) - 1;
                    if (ev.code == 0 && ev.value == 0 && consume_click) {
                        consume_click = false;
                        continue;
                    }
                    if (ev.code == 0 && ev.value == 1) {
                        const int hit = hit_test(cur_x, cur_y);
                        if (hit >= 0) {
                            raise_idx(static_cast<uint32_t>(hit));
                            need_composite = true;
                            Window& w = wins[hit];
                            const wm::Rect cb = w.close_btn_rect();
                            const wm::Rect mb = w.max_btn_rect();
                            const wm::Rect rg = w.resize_grip_rect();
                            const wm::Rect tb = w.title_rect();
                            const wm::Rect cr = w.content_rect();
                            if (cur_x >= cr.x0 && cur_x < cr.x1 && cur_y >= cr.y0 && cur_y < cr.y1 &&
                                pointer_released) {
                                pointer_released = false;
                                consume_click = true;
                                refresh_pointer();
                                dx = dy = 0;
                            } else if (!cb.empty() && cur_x >= cb.x0 && cur_x < cb.x1 && cur_y >= cb.y0 && cur_y < cb.y1) {
                                w.push_event(abi::WmEvent{static_cast<uint16_t>(abi::WmEvType::kClose), 0, w.id, 0, 0, 0, 0});
                            } else if (!mb.empty() && cur_x >= mb.x0 && cur_x < mb.x1 && cur_y >= mb.y0 && cur_y < mb.y1) {
                                toggle_maximize(static_cast<uint32_t>(hit));
                            } else if (w.pointer_clip.empty() && !rg.empty() && (w.flags & abi::kWmFlagMaximized) == 0u &&
                                       cur_x >= rg.x0 && cur_x < rg.x1 && cur_y >= rg.y0 && cur_y < rg.y1) {
                                resize_win_id = w.id;
                                resize_start_x = cur_x;
                                resize_start_y = cur_y;
                                resize_orig_w = w.w;
                                resize_orig_h = w.h;
                            } else if (!tb.empty() && cur_x >= tb.x0 && cur_x < tb.x1 && cur_y >= tb.y0 && cur_y < tb.y1) {
                                if (w.flags & abi::kWmFlagMaximized) {
                                    toggle_maximize(static_cast<uint32_t>(hit));
                                    damage(w.frame_rect());
                                    w.x = cur_x - static_cast<int32_t>(w.w / 2u);
                                    w.y = static_cast<int32_t>(kTitleH);
                                    damage(w.frame_rect());
                                }
                                drag_win_id = w.id;
                                drag_off_x = cur_x - w.x;
                                drag_off_y = cur_y - w.y;
                            } else if (cur_x >= cr.x0 && cur_x < cr.x1 && cur_y >= cr.y0 && cur_y < cr.y1) {
                                w.push_event(abi::WmEvent{static_cast<uint16_t>(abi::WmEvType::kPointerBtn), 0, w.id,
                                                          0, 1, cur_x - cr.x0, cur_y - cr.y0});
                            }
                        }
                    } else if (ev.code == 0 && ev.value == 0) {
                        if (resize_win_id != 0u) {
                            resize_win_id = 0u;
                        } else if (drag_win_id != 0u) {
                            drag_win_id = 0u;
                        } else if (!pointer_released && focused_id > 0) {
                            const int idx = find_win_idx(static_cast<uint32_t>(focused_id));
                            if (idx >= 0) {
                                const wm::Rect cr = wins[idx].content_rect();
                                wins[idx].push_event(abi::WmEvent{static_cast<uint16_t>(abi::WmEvType::kPointerBtn), 0,
                                                                  wins[idx].id, 0, 0, cur_x - cr.x0, cur_y - cr.y0});
                            }
                        }
                    } else if (!pointer_released && focused_id > 0) {
                        const int idx = find_win_idx(static_cast<uint32_t>(focused_id));
                        if (idx >= 0) {
                            const wm::Rect cr = wins[idx].content_rect();
                            wins[idx].push_event(abi::WmEvent{static_cast<uint16_t>(abi::WmEvType::kPointerBtn), 0,
                                                              wins[idx].id, ev.code, ev.value, cur_x - cr.x0, cur_y - cr.y0});
                        }
                    }
                }
            }
        }

        if (cursor_moved) {
            confine_pointer();
            if (cur_x < 0) cur_x = 0;
            if (cur_y < 0) cur_y = 0;
            if (cur_x >= static_cast<int32_t>(width)) cur_x = static_cast<int32_t>(width) - 1;
            if (cur_y >= static_cast<int32_t>(height)) cur_y = static_cast<int32_t>(height) - 1;
            if (hw_cursor) update_hw_cursor();
            else {
                if (cur_x != old_cur_x || cur_y != old_cur_y) {
                    damage(wm::Rect::xywh(old_cur_x, old_cur_y, 10, 12));
                    damage(wm::Rect::xywh(cur_x, cur_y, 10, 12));
                }
                need_composite = true;
            }

            if (resize_win_id != 0u) {
                const int idx = find_win_idx(resize_win_id);
                if (idx >= 0) {
                    const int32_t dw = cur_x - resize_start_x;
                    const int32_t dh = cur_y - resize_start_y;
                    const int32_t nw = static_cast<int32_t>(resize_orig_w) + dw;
                    const int32_t nh = static_cast<int32_t>(resize_orig_h) + dh;
                    resize_window_idx(static_cast<uint32_t>(idx),
                                      nw > 0 ? static_cast<uint32_t>(nw) : kMinWinW,
                                      nh > 0 ? static_cast<uint32_t>(nh) : kMinWinH);
                    need_composite = true;
                } else {
                    resize_win_id = 0u;
                }
            } else if (drag_win_id != 0u) {
                const int idx = find_win_idx(drag_win_id);
                if (idx >= 0) {
                    int32_t nx = cur_x - drag_off_x;
                    int32_t ny = cur_y - drag_off_y;
                    if (ny < static_cast<int32_t>(kTitleH)) ny = static_cast<int32_t>(kTitleH);
                    if (ny > static_cast<int32_t>(height) - 16) ny = static_cast<int32_t>(height) - 16;
                    damage(wins[idx].frame_rect());
                    wins[idx].x = nx;
                    wins[idx].y = ny;
                    damage(wins[idx].frame_rect());
                    need_composite = true;
                } else {
                    drag_win_id = 0u;
                }
            } else if (!pointer_released && focused_id > 0) {
                const int idx = find_win_idx(static_cast<uint32_t>(focused_id));
                if (idx >= 0) {
                    const wm::Rect cr = wins[idx].content_rect();
                    if (cur_x >= cr.x0 && cur_x < cr.x1 && cur_y >= cr.y0 && cur_y < cr.y1) {
                        const bool clipped = !wins[idx].pointer_clip.empty();
                        const uint16_t flags = clipped ? abi::kWmPointerDelta : 0;
                        wins[idx].push_event(abi::WmEvent{static_cast<uint16_t>(abi::WmEvType::kPointerMove), flags,
                                                          wins[idx].id, cur_x - cr.x0, cur_y - cr.y0, clipped ? dx : 0, clipped ? dy : 0});
                    }
                }
            }
        }

        if (kbd_fd >= 0 && io_page) {
            abi::InputEvent evs[16]{};
            const int32_t n = io_page->read(kbd_fd, 0, true, sizeof(evs));
            if (n < 0 && n != abi::kErrAgain) {
                close_input_fd(kbd_fd);
                input_retry_ticks = 0u;
            }
            const size_t count = (n > 0 && io_page->data()) ? static_cast<size_t>(n) / sizeof(abi::InputEvent) : 0u;
            if (count > 0u) __builtin_memcpy(evs, io_page->data(), count * sizeof(abi::InputEvent));
            for (size_t i = 0; i < count; ++i) {
                const auto& ev = evs[i];
                if (static_cast<abi::InputEvType>(ev.type) != abi::InputEvType::kKey) continue;
                if (ev.code == 1 && consume_escape) {
                    if (ev.value == 0) consume_escape = false;
                    continue;
                }
                // Ctrl+Alt+Esc releases a captured pointer until the next click in the client.
                if (ev.value == 1 && ev.code == 1 && (ev.mods & abi::kModCtrl) && (ev.mods & abi::kModAlt)) {
                    Window* w = pointer_owner();
                    if (w && (w->hide_pointer || !w->pointer_clip.empty())) {
                        pointer_released = consume_escape = true;
                        refresh_pointer();
                        need_composite = true;
                        continue;
                    }
                }
                if (ev.value == 1 && (ev.mods & abi::kModAlt) != 0u && ev.ascii == '\t' && z_count > 1u) {
                    raise_idx(z_order[z_count - 1u]);
                    need_composite = true;
                    continue;
                }
                if (ev.value == 1 && (ev.mods & abi::kModAlt) != 0u && (ev.ascii == '\r' || ev.ascii == '\n') && focused_id > 0) {
                    const int idx = find_win_idx(static_cast<uint32_t>(focused_id));
                    if (idx >= 0) {
                        toggle_maximize(static_cast<uint32_t>(idx));
                        need_composite = true;
                    }
                    continue;
                }
                if (ev.value == 1 && ev.code == 87 && focused_id > 0) { // F11 toggles fullscreen direct scanout
                    const int idx = find_win_idx(static_cast<uint32_t>(focused_id));
                    if (idx >= 0) {
                        toggle_fullscreen(static_cast<uint32_t>(idx));
                        need_composite = true;
                    }
                    continue;
                }
                if (focused_id > 0) {
                    const int idx = find_win_idx(static_cast<uint32_t>(focused_id));
                    if (idx >= 0) {
                        wins[idx].push_event(abi::WmEvent{static_cast<uint16_t>(abi::WmEvType::kKey), 0,
                                                          wins[idx].id, ev.code, ev.value, ev.ascii, ev.mods});
                    }
                }
            }
        }

        if (need_composite) composite();
    }

    size_t pop_session_events(uint32_t session_fid, char* out, size_t max_bytes) {
        size_t written = 0u;
        for (size_t i = 0; i < kMaxWins && written + sizeof(abi::WmEvent) <= max_bytes; ++i) {
            Window& w = wins[i];
            if (!w.used || w.session_fid != session_fid) continue;
            while (w.ev_head != w.ev_tail && written + sizeof(abi::WmEvent) <= max_bytes) {
                __builtin_memcpy(out + written, &w.evq[w.ev_head % kMaxWinEvents], sizeof(abi::WmEvent));
                ++w.ev_head;
                written += sizeof(abi::WmEvent);
            }
        }
        return written;
    }

    int32_t handle_wm_req(uint32_t session_fid, uint32_t pid, const abi::WmReq& req, int32_t pass_fd) {
        const auto op = static_cast<abi::WmOp>(req.op);
        if (op == abi::WmOp::kCreateWindow) {
            return create_window(session_fid, pid, req.width, req.height, req.flags, req.title);
        }
        if (op == abi::WmOp::kDestroyWindow) {
            return destroy_window(req.win_id, session_fid);
        }
        if (op == abi::WmOp::kAttachBuffer) {
            if (pass_fd < 0 || req.slot > 1u || !drm_ready || !drm) return abi::kErrInval;
            const int idx = find_win_idx(req.win_id);
            if (idx < 0 || wins[idx].session_fid != session_fid) return idx < 0 ? abi::kErrNoEnt : abi::kErrPerm;
            abi::DrmResp dr{};
            dr.status = -91;
            const uint32_t h = drm->import_bo(pass_fd, &dr);
            if (h == 0u) return dr.status ? dr.status : -92;
            Window& w = wins[idx];
            if (w.bo[req.slot]) {
                if (w.bo[req.slot] != h) leave_direct_scanout_if_using(w.bo[req.slot]);
                drm->destroy(w.bo[req.slot]);
            }
            w.bo[req.slot] = h;
            w.bo_w[req.slot] = dr.width ? dr.width : req.width;
            w.bo_h[req.slot] = dr.height ? dr.height : req.height;
            w.bo_pitch[req.slot] = dr.pitch;
            w.bo_vram[req.slot] = (dr.shm_id == 0u);
            return 0;
        }
        if (op == abi::WmOp::kCommit) {
            if (req.slot > 1u) return abi::kErrInval;
            const int idx = find_win_idx(req.win_id);
            if (idx < 0 || wins[idx].session_fid != session_fid) return idx < 0 ? abi::kErrNoEnt : abi::kErrPerm;
            Window& w = wins[idx];
            if (w.bo[req.slot] == 0u) return abi::kErrInval;
            w.active_slot = req.slot;
            w.has_buf = true;
            damage(w.content_rect());
            composite();
            return 0;
        }
        if (op == abi::WmOp::kMoveWindow) {
            const int idx = find_win_idx(req.win_id);
            if (idx < 0 || wins[idx].session_fid != session_fid) return idx < 0 ? abi::kErrNoEnt : abi::kErrPerm;
            const int32_t max_x = static_cast<int32_t>(width);
            const int32_t max_y = static_cast<int32_t>(height);
            int32_t nx = req.x;
            int32_t ny = req.y;
            if (nx < -max_x) nx = -max_x;
            else if (nx > max_x) nx = max_x;
            if (ny < -max_y) ny = -max_y;
            else if (ny > max_y) ny = max_y;
            damage(wins[idx].frame_rect());
            wins[idx].x = nx;
            wins[idx].y = ny;
            damage(wins[idx].frame_rect());
            composite();
            return 0;
        }
        if (op == abi::WmOp::kRaiseWindow) {
            const int idx = find_win_idx(req.win_id);
            if (idx < 0) return abi::kErrNoEnt;
            if (wins[idx].session_fid != session_fid) return abi::kErrPerm;
            raise_idx(static_cast<uint32_t>(idx));
            composite();
            return 0;
        }
        if (op == abi::WmOp::kResizeWindow) {
            const int idx = find_win_idx(req.win_id);
            if (idx < 0 || wins[idx].session_fid != session_fid) return idx < 0 ? abi::kErrNoEnt : abi::kErrPerm;
            damage(wins[idx].frame_rect());
            wins[idx].flags &= ~abi::kWmFlagMaximized;
            resize_window_idx(static_cast<uint32_t>(idx), req.width, req.height);
            composite();
            return 0;
        }
        if (op == abi::WmOp::kSetPointer) {
            const int idx = find_win_idx(req.win_id);
            if (idx < 0 || wins[idx].session_fid != session_fid) return idx < 0 ? abi::kErrNoEnt : abi::kErrPerm;
            Window& w = wins[idx];
            wm::Rect clip{};
            if (req.flags & abi::kWmPointerClip) {
                if (req.x < -65536 || req.x > 65536 || req.y < -65536 || req.y > 65536 ||
                    !req.width || req.width > 65536 || !req.height || req.height > 65536) return abi::kErrInval;
                clip = wm::Rect::xywh(req.x, req.y, req.width, req.height);
            }
            w.hide_pointer = (req.flags & abi::kWmPointerHidden) != 0u;
            w.pointer_clip = clip;
            if (focused_id == static_cast<int32_t>(w.id)) {
                if (!w.hide_pointer && clip.empty()) pointer_released = false;
                refresh_pointer();
                if (!hw_cursor) composite();
            }
            return 0;
        }
        if (op == abi::WmOp::kSetFullscreen) {
            const int idx = find_win_idx(req.win_id);
            if (idx < 0 || wins[idx].session_fid != session_fid) return idx < 0 ? abi::kErrNoEnt : abi::kErrPerm;
            if (req.flags == 2u) toggle_fullscreen(static_cast<uint32_t>(idx));
            else set_fullscreen(static_cast<uint32_t>(idx), req.flags != 0u);
            composite();
            return 0;
        }
        return abi::kErrInval;
    }

    size_t format_status(char* out, size_t cap) const {
        size_t p = usr::fmt_buf(out, cap, "wm-srv tier=%u screen=%ux%u dbuf=%u hwcur=%u wins=%u frames=%u direct=%u\n",
                                tier, width, height, double_buf ? 1u : 0u, hw_cursor ? 1u : 0u,
                                static_cast<unsigned>(z_count), frames, direct_flips);
        for (size_t zi = 0; zi < z_count; ++zi) {
            const Window& w = wins[z_order[zi]];
            p = usr::fmt_append(out, cap, p, "  win=%u pid=%u rect=%u,%u %ux%u bo=%u%s%s\n",
                                w.id, w.owner_pid,
                                static_cast<unsigned>(w.x > 0 ? w.x : 0),
                                static_cast<unsigned>(w.y > 0 ? w.y : 0),
                                w.w, w.h, w.has_buf ? w.bo[w.active_slot] : 0u,
                                w.title[0] ? " title=" : "", w.title[0] ? w.title : "");
        }
        return p;
    }
};

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    usr::Drm2d drm(ring);
    usr::SharedPage page(ring);
    Compositor wm{};
    wm.ring = &ring;
    wm.drm = &drm;
    wm.io_page = &page;
    wm.init_gpu();
    (void)wm.font.load(ring);
    wm.init_input();
    wm.composite();

    // Load cursor asset if available
    const int32_t cfd = usr::p9_open(ring, "/boot/cursor.cur", abi::kOpenRead);
    if (cfd >= 0) {
        (void)read_file(page, cfd, wm.cursor_file);
        (void)usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cfd), 0, 0, 0, 102));
    }

    static constexpr char kWmPrefix[] = "/wm";
    static constexpr char kLegacyPath[] = "/dev/wmctl";
    const int32_t ep_wm = usr::ring_call(ring, usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kWmPrefix), sizeof(kWmPrefix) - 1,
        abi::kServePrefix, 100));
    const int32_t ep_legacy = usr::ring_call(ring, usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kLegacyPath), sizeof(kLegacyPath) - 1,
        0, 101));

    usr::ClientShmWindow shm_win{};
    char status_buf[2048]{};
    abi::IpcMsg msg{};

    for (;;) {
        wm.poll_input();
        abi::Sqe recv = usr::make_sqe(abi::OpCode::kIpcRecv, abi::kIpcRecvAny,
                                      reinterpret_cast<uintptr_t>(&msg), sizeof(msg),
                                      abi::kIpcRecvTimeout, 103);
        recv.aux[1] = 16u;
        if (usr::ipc_recv(ring, recv) <= 0) continue;

        const int32_t ep = static_cast<int32_t>(msg.reserved & 0xFFFFu);
        const auto op = static_cast<abi::OpCode>(msg.op);
        struct PassFdGuard {
            abi::IoRing& ring;
            int32_t fd;
            void close() {
                if (fd >= 0) {
                    (void)usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 109));
                    fd = -1;
                }
            }
            ~PassFdGuard() { close(); }
        } pass_fd{ring, ((msg.reserved & abi::kIpcFlagPassFd) != 0 && msg.file_offset != 0xFFFFFFFFull)
                            ? static_cast<int32_t>(msg.file_offset)
                            : -1};
        int32_t reply_code = abi::kErrNotImpl;

        if (ep == ep_wm) {
            if (op == abi::OpCode::kOpen || op == abi::OpCode::kStat) {
                const usr::IpcPathView path(ring, msg);
                const char* p = path.data();
                size_t n = path.len();
                while (n > 0u && *p == '/') { ++p; --n; }
                while (n > 0u && p[n - 1u] == '/') --n;
                if (n == 0u || eq_str(p, n, ".")) {
                    reply_code = (op == abi::OpCode::kStat) ? static_cast<int32_t>(2u << 28) : static_cast<int32_t>(kNodeRootDir);
                } else if (eq_str(p, n, "status")) {
                    reply_code = (op == abi::OpCode::kStat) ? static_cast<int32_t>(4u << 28) : static_cast<int32_t>(kNodeStatus);
                } else if (eq_str(p, n, "session")) {
                    reply_code = (op == abi::OpCode::kStat) ? static_cast<int32_t>(4u << 28)
                                                            : static_cast<int32_t>(wm.alloc_session_fid());
                } else {
                    reply_code = abi::kErrNoEnt;
                }
            } else if (op == abi::OpCode::kClose) {
                if (msg.fid >= kNodeSessionBase) wm.close_session(msg.fid);
                reply_code = 0;
            } else if (op == abi::OpCode::kRead) {
                char* buf = msg.shm_id ? shm_win.map(ring, msg.shm_id, msg.shm_offset, msg.len) : nullptr;
                if (!buf) {
                    reply_code = abi::kErrInval;
                } else if (msg.fid == kNodeRootDir) {
                    static constexpr char kList[] = "session\0status";
                    reply_code = static_cast<int32_t>(usr::read_slice(kList, sizeof(kList) - 1, msg.file_offset, buf + msg.shm_offset, msg.len));
                } else if (msg.fid == kNodeStatus) {
                    const size_t n = wm.format_status(status_buf, sizeof(status_buf));
                    reply_code = static_cast<int32_t>(usr::read_slice(status_buf, n, msg.file_offset, buf + msg.shm_offset, msg.len));
                } else if (msg.fid >= kNodeSessionBase) {
                    reply_code = static_cast<int32_t>(wm.pop_session_events(msg.fid, buf + msg.shm_offset, msg.len));
                } else {
                    reply_code = 0;
                }
            } else if (op == abi::OpCode::kWrite && msg.fid >= kNodeSessionBase) {
                const char* src = nullptr;
                if (msg.shm_id != 0) {
                    char* base = shm_win.map(ring, msg.shm_id, msg.shm_offset, msg.len);
                    if (base) src = base + msg.shm_offset;
                } else if (msg.len <= sizeof(msg.data)) {
                    src = msg.data;
                }
                if (!src || msg.len < sizeof(abi::WmReq)) {
                    reply_code = abi::kErrInval;
                } else {
                    abi::WmReq req{};
                    __builtin_memcpy(&req, src, sizeof(req));
                    reply_code = wm.handle_wm_req(msg.fid, msg.client_id, req, pass_fd.fd);
                }
            }
        } else if (ep == ep_legacy) {
            if (op == abi::OpCode::kRead) {
                char* buf = msg.shm_id ? shm_win.map(ring, msg.shm_id, msg.shm_offset, msg.len) : nullptr;
                if (!buf) {
                    reply_code = abi::kErrInval;
                } else {
                    const size_t n = wm.format_status(status_buf, sizeof(status_buf));
                    reply_code = static_cast<int32_t>(usr::read_slice(status_buf, n, msg.file_offset, buf + msg.shm_offset, msg.len));
                }
            } else if (op == abi::OpCode::kWrite) {
                if (!abi::client_root(msg)) {
                    reply_code = abi::kErrPerm;
                } else {
                const char* src = msg.shm_id ? shm_win.map(ring, msg.shm_id, msg.shm_offset, msg.len) : msg.data;
                if (src && msg.shm_id) src += msg.shm_offset;
                const size_t n = msg.shm_id ? msg.len : (msg.len <= sizeof(msg.data) ? msg.len : sizeof(msg.data));
                if (src && starts_with(src, n, "open ")) {
                    size_t pos = 5u;
                    const uint32_t w = parse_dec(src, n, &pos);
                    const uint32_t h = parse_dec(src, n, &pos);
                    reply_code = wm.create_window(0u, msg.client_id, w ? w : 320u, h ? h : 240u, abi::kWmFlagOpaque, "win") > 0
                                     ? static_cast<int32_t>(n) : abi::kErrNoMem;
                } else if (src && starts_with(src, n, "close ")) {
                    size_t pos = 6u;
                    const uint32_t id = parse_dec(src, n, &pos);
                    reply_code = wm.destroy_window(id, 0u) == 0 ? static_cast<int32_t>(n) : abi::kErrNoEnt;
                } else if (src && starts_with(src, n, "max ")) {
                    size_t pos = 4u;
                    const uint32_t id = parse_dec(src, n, &pos);
                    const int idx = wm.find_win_idx(id);
                    if (idx >= 0) {
                        wm.raise_idx(static_cast<uint32_t>(idx));
                        wm.toggle_maximize(static_cast<uint32_t>(idx));
                        wm.composite();
                        reply_code = static_cast<int32_t>(n);
                    } else {
                        reply_code = abi::kErrNoEnt;
                    }
                } else if (src && starts_with(src, n, "full ")) {
                    size_t pos = 5u;
                    const uint32_t id = parse_dec(src, n, &pos);
                    const int idx = wm.find_win_idx(id);
                    if (idx >= 0) {
                        wm.raise_idx(static_cast<uint32_t>(idx));
                        wm.toggle_fullscreen(static_cast<uint32_t>(idx));
                        wm.composite();
                        reply_code = static_cast<int32_t>(n);
                    } else {
                        reply_code = abi::kErrNoEnt;
                    }
                } else if (src && starts_with(src, n, "resize ")) {
                    size_t pos = 7u;
                    const uint32_t id = parse_dec(src, n, &pos);
                    const uint32_t rw = parse_dec(src, n, &pos);
                    const uint32_t rh = parse_dec(src, n, &pos);
                    const int idx = wm.find_win_idx(id);
                    if (idx >= 0) {
                        wm.damage(wm.wins[idx].frame_rect());
                        wm.wins[idx].flags &= ~abi::kWmFlagMaximized;
                        wm.resize_window_idx(static_cast<uint32_t>(idx), rw, rh);
                        wm.composite();
                        reply_code = static_cast<int32_t>(n);
                    } else {
                        reply_code = abi::kErrNoEnt;
                    }
                } else {
                    reply_code = static_cast<int32_t>(n);
                }
                }
            }
        }

        pass_fd.close();
        (void)usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id, 0, 0,
                                                 static_cast<uint32_t>(reply_code), 104));
    }
}
