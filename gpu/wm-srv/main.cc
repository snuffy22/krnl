// Windowed framebuffer compositor server (/dev/wmctl)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/cursor.h"
#include "common/ring_client.h"

namespace {

uintptr_t shm_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000140000ULL;
#else
    return 0x10140000U;
#endif
}

constexpr size_t kMaxMappedShm = 32;
uintptr_t g_shm_va[kMaxMappedShm];

char* map_client_shm(abi::IoRing& ring, uint32_t shm_id, uint32_t off, uint32_t len) {
    if (shm_id == 0 || shm_id >= kMaxMappedShm) return nullptr;
    if (off > 4096u || len > 4096u - off) return nullptr;
    if (g_shm_va[shm_id] == 0) {
        const uintptr_t va = shm_va_base() + static_cast<uintptr_t>(shm_id) * usr::kShmStride;
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, shm_id, va, 4096u, 0, 200)) != 0) {
            return nullptr;
        }
        g_shm_va[shm_id] = va;
    }
    return reinterpret_cast<char*>(g_shm_va[shm_id]);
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

bool contains_str(const char* s, size_t len, const char* needle) {
    size_t nlen = 0;
    while (needle[nlen] != '\0') ++nlen;
    if (nlen == 0 || nlen > len) return false;
    for (size_t i = 0; i + nlen <= len; ++i) {
        bool ok = true;
        for (size_t j = 0; j < nlen; ++j) {
            if (s[i + j] != needle[j]) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

size_t append_hex6(char* out, size_t pos, uint32_t rgb) {
    static constexpr char kH[] = "0123456789abcdef";
    for (int shift = 20; shift >= 0; shift -= 4) {
        out[pos++] = kH[(rgb >> shift) & 0xFu];
    }
    return pos;
}

struct Window {
    bool     used = false;
    uint32_t owner_pid = 0;
    uint16_t owner_uid = 0;
    uint32_t x = 40, y = 40, w = 320, h = 200;
    uint32_t title_rgb = 0x2B4C7Eu;
    uint32_t bg_rgb = 0x10141Eu;
    char     title[32]{};
    char     text[256]{};
    size_t   text_len = 0;
};

constexpr size_t kMaxWins = 4;

struct WmState {
    int32_t  fbctl_fd = -1;
    uint32_t width = 640;
    uint32_t height = 480;
    bool     hw_cursor = false;
    int32_t  cur_x = 320;
    int32_t  cur_y = 240;
    Window   wins[kMaxWins]{};
    uint32_t win_count = 0;
    int32_t  focused = -1;
    uint32_t redraws = 0;
    uint8_t  cur_asset[1280]{};
    size_t   cur_asset_len = 0;

    void fb_cmd(abi::IoRing& ring, const char* cmd, size_t len) {
        if (fbctl_fd < 0 || len == 0) return;
        (void)usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fbctl_fd),
                                                 reinterpret_cast<uintptr_t>(cmd),
                                                 static_cast<uint32_t>(len), 0, 105));
    }

    void draw_rect(abi::IoRing& ring, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
        char buf[64]{};
        size_t p = usr::append_str(buf, 0, "rect ");
        p = usr::append_uint(buf, p, x); buf[p++] = ' ';
        p = usr::append_uint(buf, p, y); buf[p++] = ' ';
        p = usr::append_uint(buf, p, w); buf[p++] = ' ';
        p = usr::append_uint(buf, p, h); buf[p++] = ' ';
        p = append_hex6(buf, p, rgb);
        fb_cmd(ring, buf, p);
    }

    void update_cursor(abi::IoRing& ring) {
        if (cur_x < 0) cur_x = 0;
        if (cur_y < 0) cur_y = 0;
        if (static_cast<uint32_t>(cur_x) >= width) cur_x = static_cast<int32_t>(width - 1);
        if (static_cast<uint32_t>(cur_y) >= height) cur_y = static_cast<int32_t>(height - 1);
        if (hw_cursor) {
            char buf[48]{};
            size_t p = usr::append_str(buf, 0, "cursor ");
            p = usr::append_uint(buf, p, static_cast<uint32_t>(cur_x)); buf[p++] = ' ';
            p = usr::append_uint(buf, p, static_cast<uint32_t>(cur_y));
            p = usr::append_str(buf, p, " 1");
            fb_cmd(ring, buf, p);
        } else if (cur_asset_len > 0) {
            // Software fallback cursor rendered from /boot/cursor.cur asset
            uint8_t cnt = 0, dim = 0;
            if (abi::cursor::valid_asset(cur_asset, cur_asset_len, &cnt, &dim)) {
                for (uint32_t gy = 0; gy < dim; ++gy) {
                    for (uint32_t gx = 0; gx < dim; ++gx) {
                        const uint8_t s = abi::cursor::sample_asset(cur_asset, cur_asset_len,
                                                                    abi::cursor::Shape::kArrow, gx, gy);
                        if (s != 0u) {
                            draw_rect(ring, static_cast<uint32_t>(cur_x) + gx,
                                      static_cast<uint32_t>(cur_y) + gy, 1u, 1u,
                                      (s == 2u) ? 0xFFFFFFu : 0x000000u);
                        }
                    }
                }
            }
        }
    }

    void draw_window(abi::IoRing& ring, size_t idx) {
        if (idx >= kMaxWins || !wins[idx].used) return;
        const Window& w = wins[idx];
        const bool is_foc = (static_cast<int32_t>(idx) == focused);
        const uint32_t border = is_foc ? 0x56B6C2u : 0x3E4451u;
        const uint32_t tbar   = is_foc ? w.title_rgb : 0x282C34u;
        // Frame + titlebar + close button + client area
        draw_rect(ring, w.x, w.y, w.w, w.h, border);
        draw_rect(ring, w.x + 2, w.y + 2, w.w - 4, 20, tbar);
        draw_rect(ring, w.x + w.w - 18, w.y + 5, 12, 12, 0xE06C75u);
        draw_rect(ring, w.x + 2, w.y + 22, w.w - 4, w.h - 24, w.bg_rgb);
        // Terminal text activity bars (1 row per line in text buffer)
        uint32_t row = 0;
        uint32_t col = 0;
        for (size_t i = 0; i < w.text_len && (28u + row * 12u + 8u) < w.h; ++i) {
            if (w.text[i] == '\n') {
                ++row;
                col = 0;
            } else {
                if (w.text[i] != ' ' && (8u + col * 7u + 6u) < w.w) {
                    draw_rect(ring, w.x + 8u + col * 7u, w.y + 28u + row * 12u, 5u, 8u, 0xABB2BFu);
                }
                ++col;
            }
        }
    }

    void composite(abi::IoRing& ring) {
        if (fbctl_fd < 0) return;
        // Desktop background + top taskbar
        draw_rect(ring, 0, 0, width, height, 0x1A2230u);
        draw_rect(ring, 0, 0, width, 24, 0x0F131Au);
        draw_rect(ring, 8, 6, 12, 12, 0x61AFEFu);
        // Draw unfocused windows first, then focused window on top
        for (size_t i = 0; i < kMaxWins; ++i) {
            if (wins[i].used && static_cast<int32_t>(i) != focused) draw_window(ring, i);
        }
        if (focused >= 0 && focused < static_cast<int32_t>(kMaxWins) && wins[focused].used) {
            draw_window(ring, static_cast<size_t>(focused));
        }
        update_cursor(ring);
        ++redraws;
    }

    bool can_control(uint32_t id, uint32_t client_pid, uint16_t client_uid) const {
        if (id >= kMaxWins || !wins[id].used) return false;
        if (client_uid == 0u) return true;
        return wins[id].owner_pid != 0u && wins[id].owner_pid == client_pid &&
               wins[id].owner_uid == client_uid;
    }

    int32_t create_window(abi::IoRing& ring, const char* title, size_t tlen,
                          uint32_t owner_pid, uint16_t owner_uid) {
        for (size_t i = 0; i < kMaxWins; ++i) {
            if (!wins[i].used) {
                wins[i] = Window{};
                wins[i].used = true;
                wins[i].owner_pid = owner_pid;
                wins[i].owner_uid = owner_uid;
                wins[i].x = 24u + static_cast<uint32_t>(i) * 44u;
                wins[i].y = 36u + static_cast<uint32_t>(i) * 32u;
                wins[i].w = (width > 360u) ? 320u : (width - 48u);
                wins[i].h = (height > 260u) ? 200u : (height - 64u);
                size_t cp = (tlen < sizeof(wins[i].title) - 1) ? tlen : (sizeof(wins[i].title) - 1);
                for (size_t k = 0; k < cp; ++k) wins[i].title[k] = title[k];
                wins[i].title[cp] = '\0';
                ++win_count;
                focused = static_cast<int32_t>(i);
                composite(ring);
                return static_cast<int32_t>(i);
            }
        }
        return -1;
    }
};

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    static WmState wm{};
    wm.fbctl_fd = usr::p9_open(ring, "/dev/fb0/ctl", abi::kOpenRead | abi::kOpenWrite);
    if (wm.fbctl_fd >= 0) {
        const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096u, 0, 103));
        const uintptr_t sva = shm_va_base() + kMaxMappedShm * usr::kShmStride;
        if (sid > 0 && usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(sid),
                                                          sva, 4096u, 0, 104)) == 0) {
            abi::Sqe rsq = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(wm.fbctl_fd), 0, 255u, 0, 106);
            rsq.flags = abi::kSqeFlagShm;
            rsq.offset = 0;
            rsq.aux[0] = static_cast<uint32_t>(sid);
            const int32_t n = usr::ring_call(ring, rsq);
            if (n > 0) {
                char* info = reinterpret_cast<char*>(sva);
                info[n] = '\0';
                size_t pos = 0;
                const uint32_t w = parse_dec(info, static_cast<size_t>(n), &pos);
                if (pos < static_cast<size_t>(n) && info[pos] == 'x') {
                    ++pos;
                    const uint32_t h = parse_dec(info, static_cast<size_t>(n), &pos);
                    if (w >= 320u && w <= 3840u && h >= 200u && h <= 2160u) {
                        wm.width = w;
                        wm.height = h;
                        wm.cur_x = static_cast<int32_t>(w / 2u);
                        wm.cur_y = static_cast<int32_t>(h / 2u);
                    }
                }
                wm.hw_cursor = contains_str(info, static_cast<size_t>(n), "hw_cursor=1");
            }
        }
    }

    // Load cursor asset from /boot/cursor.cur (or /ext2/etc/cursor.cur)
    {
        static constexpr const char* kCurPaths[3] = {
            "/ext2/etc/cursor.cur", "/fs/etc/cursor.cur", "/boot/cursor.cur",
        };
        for (size_t i = 0; i < 3; ++i) {
            const int32_t cfd = usr::p9_open(ring, kCurPaths[i], abi::kOpenRead);
            if (cfd >= 0) {
                const int32_t cn = usr::p9_read(ring, cfd, reinterpret_cast<char*>(wm.cur_asset), sizeof(wm.cur_asset));
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cfd), 0, 0, 0, 108));
                if (cn > 0 && abi::cursor::valid_asset(wm.cur_asset, static_cast<size_t>(cn))) {
                    wm.cur_asset_len = static_cast<size_t>(cn);
                    break;
                }
            }
        }
    }

    // Create default terminal window and render initial desktop
    wm.create_window(ring, "krnl-term", 9, 0u, 0u);

    static constexpr char kWmPath[] = "/dev/wmctl";
    const int32_t ep_wm = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                             reinterpret_cast<uintptr_t>(kWmPath),
                                                             sizeof(kWmPath) - 1, 0, 101));

    abi::IpcMsg msg{};
    bool has_reply = false;
    uint32_t reply_req_id = 0;
    uint32_t reply_status = 0;

    for (;;) {
        const int32_t r = usr::ipc_reply_and_recv(ring, ep_wm, &msg, has_reply, reply_req_id, reply_status);
        has_reply = false;
        if (r <= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 102));
            continue;
        }
        int32_t code = abi::kErrOk;
        char* shm = nullptr;
        if (msg.shm_id != 0) {
            shm = map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len);
            if (!shm) {
                has_reply = true;
                reply_req_id = msg.req_id;
                reply_status = static_cast<uint32_t>(abi::kErrInval);
                continue;
            }
        } else if (msg.len > sizeof(msg.data)) {
            msg.len = sizeof(msg.data);
        }
        char* buf = shm ? (shm + msg.shm_offset) : msg.data;

        if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            if (!shm) {
                code = abi::kErrInval;
            } else {
                char out[160]{};
                size_t p = usr::append_str(out, 0, "wm=ready res=");
                p = usr::append_uint(out, p, wm.width); out[p++] = 'x';
                p = usr::append_uint(out, p, wm.height);
                p = usr::append_str(out, p, " wins=");
                p = usr::append_uint(out, p, wm.win_count);
                p = usr::append_str(out, p, " focused=");
                p = usr::append_uint(out, p, wm.focused >= 0 ? static_cast<uint32_t>(wm.focused) : 0u);
                p = usr::append_str(out, p, " cursor=");
                p = usr::append_str(out, p, wm.hw_cursor ? "hw" : "sw");
                p = usr::append_str(out, p, " pos=");
                p = usr::append_uint(out, p, static_cast<uint32_t>(wm.cur_x)); out[p++] = ',';
                p = usr::append_uint(out, p, static_cast<uint32_t>(wm.cur_y));
                p = usr::append_str(out, p, " redraws=");
                p = usr::append_uint(out, p, wm.redraws);
                out[p++] = '\n';
                const size_t n = (p < msg.len) ? p : msg.len;
                for (size_t i = 0; i < n; ++i) buf[i] = out[i];
                if (n < msg.len) buf[n] = '\0';
                code = static_cast<int32_t>(n);
            }
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite) && buf && msg.len > 0) {
            size_t len = msg.len;
            while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) --len;
            if (starts_with(buf, len, "new ")) {
                wm.create_window(ring, buf + 4, len - 4, msg.client_id, msg.client_uid);
                code = static_cast<int32_t>(msg.len);
            } else if (starts_with(buf, len, "move ")) {
                size_t pos = 5;
                const uint32_t id = parse_dec(buf, len, &pos);
                const uint32_t x  = parse_dec(buf, len, &pos);
                const uint32_t y  = parse_dec(buf, len, &pos);
                if (id >= kMaxWins || !wm.wins[id].used) {
                    code = abi::kErrInval;
                } else if (!wm.can_control(id, msg.client_id, msg.client_uid)) {
                    code = abi::kErrPerm;
                } else {
                    wm.wins[id].x = x;
                    wm.wins[id].y = y;
                    wm.composite(ring);
                    code = static_cast<int32_t>(msg.len);
                }
            } else if (starts_with(buf, len, "focus ")) {
                size_t pos = 6;
                const uint32_t id = parse_dec(buf, len, &pos);
                if (id >= kMaxWins || !wm.wins[id].used) {
                    code = abi::kErrInval;
                } else if (!wm.can_control(id, msg.client_id, msg.client_uid)) {
                    code = abi::kErrPerm;
                } else {
                    wm.focused = static_cast<int32_t>(id);
                    wm.composite(ring);
                    code = static_cast<int32_t>(msg.len);
                }
            } else if (starts_with(buf, len, "print ")) {
                size_t pos = 6;
                const uint32_t id = parse_dec(buf, len, &pos);
                if (pos < len && buf[pos] == ' ') ++pos;
                if (id >= kMaxWins || !wm.wins[id].used) {
                    code = abi::kErrInval;
                } else if (!wm.can_control(id, msg.client_id, msg.client_uid)) {
                    code = abi::kErrPerm;
                } else {
                    Window& w = wm.wins[id];
                    for (size_t i = pos; i < len && w.text_len + 2 < sizeof(w.text); ++i) {
                        w.text[w.text_len++] = buf[i];
                    }
                    if (w.text_len + 1 < sizeof(w.text)) w.text[w.text_len++] = '\n';
                    w.text[w.text_len] = '\0';
                    wm.composite(ring);
                    code = static_cast<int32_t>(msg.len);
                }
            } else if (starts_with(buf, len, "cursor ")) {
                size_t pos = 7;
                wm.cur_x = static_cast<int32_t>(parse_dec(buf, len, &pos));
                wm.cur_y = static_cast<int32_t>(parse_dec(buf, len, &pos));
                wm.update_cursor(ring);
                code = static_cast<int32_t>(msg.len);
            } else if (starts_with(buf, len, "redraw")) {
                wm.composite(ring);
                code = static_cast<int32_t>(msg.len);
            } else {
                code = abi::kErrInval;
            }
        }
        has_reply = true;
        reply_req_id = msg.req_id;
        reply_status = static_cast<uint32_t>(code);
    }
}
