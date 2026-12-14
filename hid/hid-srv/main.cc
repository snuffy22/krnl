// HID input multiplexer server exposing /dev/kbd and /dev/mouse
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/input.h"
#include "common/ring_client.h"
#include "drivers/hid_drv.h"

namespace {

uintptr_t shm_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000120000ULL;
#else
    return 0x10120000U;
#endif
}

constexpr size_t kMaxMappedShm = 64;
uintptr_t g_shm_va[kMaxMappedShm];

char* map_client_shm(abi::IoRing& ring, uint32_t shm_id, uint32_t off, uint32_t len) {
    if (shm_id == 0 || shm_id >= kMaxMappedShm) return nullptr;
    if (off > 4096u || len > 4096u - off) return nullptr;
    if (g_shm_va[shm_id] == 0) {
        const uintptr_t va = shm_va_base() + static_cast<uintptr_t>(shm_id) * usr::kShmStride;
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, shm_id, va, 4096, 0, 200)) != 0) {
            return nullptr;
        }
        g_shm_va[shm_id] = va;
    }
    return reinterpret_cast<char*>(g_shm_va[shm_id]);
}

template <size_t N>
struct EventQueue {
    abi::InputEvent buf[N]{};
    size_t head = 0;
    size_t tail = 0;

    void push(const abi::InputEvent& ev) {
        const size_t next = (tail + 1) % N;
        if (next == head) return; // Drop on overflow
        buf[tail] = ev;
        tail = next;
    }

    size_t pop_bytes(char* dst, size_t max_bytes) {
        size_t written = 0;
        while (head != tail && written + sizeof(abi::InputEvent) <= max_bytes) {
            const auto* src = reinterpret_cast<const char*>(&buf[head]);
            for (size_t i = 0; i < sizeof(abi::InputEvent); ++i) dst[written + i] = src[i];
            written += sizeof(abi::InputEvent);
            head = (head + 1) % N;
        }
        return written;
    }

    size_t count() const { return (tail + N - head) % N; }
};

struct HidState {
    EventQueue<64> kbd;
    EventQueue<64> mouse;
};

void sink_push_kbd(void* ctx, const abi::InputEvent& ev) {
    static_cast<HidState*>(ctx)->kbd.push(ev);
}

void sink_push_mouse(void* ctx, const abi::InputEvent& ev) {
    static_cast<HidState*>(ctx)->mouse.push(ev);
}

bool parse_hex_byte(const char* s, size_t len, size_t* pos, uint8_t* out) {
    while (*pos < len && s[*pos] == ' ') ++(*pos);
    uint32_t v = 0;
    int digs = 0;
    while (*pos < len && digs < 2) {
        const char c = s[*pos];
        uint32_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + c - 'A');
        else break;
        v = (v << 4) | d;
        ++(*pos);
        ++digs;
    }
    if (digs == 0) return false;
    *out = static_cast<uint8_t>(v);
    return true;
}

bool starts_with(const char* s, size_t len, const char* pre) {
    size_t i = 0;
    while (pre[i] != '\0') {
        if (i >= len || s[i] != pre[i]) return false;
        ++i;
    }
    return true;
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    hid::HidDev* drv = hid::probe_hid(ring);
    HidState state{};
    const hid::EventSink sink{sink_push_kbd, sink_push_mouse, &state};

    static constexpr char kKbdPath[]   = "/dev/kbd";
    static constexpr char kMousePath[] = "/dev/mouse";
    static constexpr char kCtlPath[]   = "/dev/hidctl";

    const int32_t ep_ctl = usr::ring_call(ring, usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kCtlPath), sizeof(kCtlPath) - 1, 0, 100));
    const int32_t ep_kbd = usr::ring_call(ring, usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kKbdPath), sizeof(kKbdPath) - 1, 0, 101));
    const int32_t ep_mouse = usr::ring_call(ring, usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kMousePath), sizeof(kMousePath) - 1, 0, 102));

    abi::IpcMsg msg{};
    const bool hw_poll = (drv && drv->hw_present && drv->poll_hw);
    for (;;) {
        const int32_t r = usr::ring_call(ring, usr::make_sqe(
            abi::OpCode::kIpcRecv, abi::kIpcRecvAny,
            reinterpret_cast<uintptr_t>(&msg), sizeof(msg), hw_poll ? 1u : 0u, 104));
        if (r <= 0) {
            if (hw_poll) {
                drv->poll_hw(drv, ring, sink);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 2u, 106));
            }
            continue;
        }

        if (drv && drv->poll_hw) drv->poll_hw(drv, ring, sink);

        const int32_t ep = static_cast<int32_t>(msg.reserved);
        int32_t reply_code = 0;
        char* shm = nullptr;
        char* buf = nullptr;
        if (msg.shm_id != 0) {
            shm = map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len);
            if (!shm) {
                usr::ring_call(ring, usr::make_sqe(
                    abi::OpCode::kIpcReply, msg.req_id, 0, 0, static_cast<uint32_t>(abi::kErrInval), 105));
                continue;
            }
            buf = shm + msg.shm_offset;
        } else {
            if (msg.len > sizeof(msg.data)) msg.len = sizeof(msg.data);
            buf = msg.data;
        }

        if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            if (msg.shm_id == 0 || !shm) {
                reply_code = abi::kErrInval;
            } else if (ep == ep_kbd && buf) {
                const size_t n = state.kbd.pop_bytes(buf, msg.len);
                if (n == 0) {
                    for (size_t i = 0; i < msg.len; ++i) buf[i] = 0;
                }
                reply_code = static_cast<int32_t>(n);
            } else if (ep == ep_mouse && buf) {
                const size_t n = state.mouse.pop_bytes(buf, msg.len);
                if (n == 0) {
                    for (size_t i = 0; i < msg.len; ++i) buf[i] = 0;
                }
                reply_code = static_cast<int32_t>(n);
            } else if (ep == ep_ctl && buf) {
                char out[128]{};
                size_t p = usr::append_str(out, 0, "drv=");
                p = usr::append_str(out, p, (drv && drv->name) ? drv->name : "none");
                p = usr::append_str(out, p, " hw=");
                p = usr::append_uint(out, p, (drv && drv->hw_present) ? 1u : 0u);
                p = usr::append_str(out, p, " kbd_q=");
                p = usr::append_uint(out, p, static_cast<uint32_t>(state.kbd.count()));
                p = usr::append_str(out, p, " mouse_q=");
                p = usr::append_uint(out, p, static_cast<uint32_t>(state.mouse.count()));
                const size_t n = (p < msg.len) ? p : msg.len;
                for (size_t i = 0; i < n; ++i) buf[i] = out[i];
                reply_code = static_cast<int32_t>(n);
            }
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
            if (ep == ep_ctl && buf && msg.len > 0) {
                // Commands: "sc <hex> ..." (inject PS/2 Set-1 scancodes)
                //           "ms <b0> <b1> <b2>" (inject 3-byte PS/2 mouse packet)
                if (starts_with(buf, msg.len, "sc ") && drv && drv->feed_scancode) {
                    size_t pos = 3;
                    while (pos < msg.len) {
                        while (pos < msg.len && buf[pos] == ' ') ++pos;
                        if (pos >= msg.len || buf[pos] == '\n') break;
                        uint8_t sc = 0;
                        if (!parse_hex_byte(buf, msg.len, &pos, &sc)) break;
                        drv->feed_scancode(drv, sc, sink);
                    }
                    reply_code = static_cast<int32_t>(msg.len);
                } else if (starts_with(buf, msg.len, "ms ") && drv && drv->feed_mouse_byte) {
                    size_t pos = 3;
                    for (int k = 0; k < 3 && pos < msg.len; ++k) {
                        uint8_t b = 0;
                        if (!parse_hex_byte(buf, msg.len, &pos, &b)) break;
                        drv->feed_mouse_byte(drv, b, sink);
                    }
                    reply_code = static_cast<int32_t>(msg.len);
                } else {
                    reply_code = abi::kErrInval;
                }
            } else {
                reply_code = abi::kErrInval;
            }
        }

        usr::ring_call(ring, usr::make_sqe(
            abi::OpCode::kIpcReply, msg.req_id, 0, 0, static_cast<uint32_t>(reply_code), 105));
    }
}
