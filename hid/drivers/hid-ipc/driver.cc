// IPC proxy HID driver delegating events to standalone HID driver servers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/hid_drv.h"

namespace hid {
namespace {

struct HidIpcDev {
    HidDev  base;
    HidDev* ps2_fallback = nullptr;
    int32_t ev_fd = -1;
    uint32_t shm_id = 0;
    char*   shm_buf = nullptr;
};

HidIpcDev g_hid_ipc{};

uintptr_t hid_ipc_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x00000010001C0000ULL;
#else
    return 0x101C0000U;
#endif
}

void hid_ipc_poll_hw(HidDev* self, abi::IoRing& ring, const EventSink& sink) {
    auto* d = reinterpret_cast<HidIpcDev*>(self);
    if (d->ev_fd < 0 || !d->shm_buf) return;
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(d->ev_fd), 0, 120, 0, 160);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = d->shm_id;
    int32_t n = abi::kErrAgain;
    while (n == abi::kErrAgain) n = usr::ring_call(ring, rd);
    if (n <= 0) return;
    const size_t cnt = static_cast<size_t>(n) / sizeof(abi::InputEvent);
    const auto* evs = reinterpret_cast<const abi::InputEvent*>(d->shm_buf);
    for (size_t i = 0; i < cnt; ++i) {
        if (evs[i].type == static_cast<uint16_t>(abi::InputEvType::kKey)) {
            if (sink.push_kbd) sink.push_kbd(sink.ctx, evs[i]);
        } else if (evs[i].type == static_cast<uint16_t>(abi::InputEvType::kRel) ||
                   evs[i].type == static_cast<uint16_t>(abi::InputEvType::kBtn)) {
            if (sink.push_mouse) sink.push_mouse(sink.ctx, evs[i]);
        }
    }
}

void hid_ipc_feed_scancode(HidDev* self, uint8_t sc, const EventSink& sink) {
    auto* d = reinterpret_cast<HidIpcDev*>(self);
    if (d->ps2_fallback && d->ps2_fallback->feed_scancode) {
        d->ps2_fallback->feed_scancode(d->ps2_fallback, sc, sink);
    }
}

void hid_ipc_feed_mouse_byte(HidDev* self, uint8_t b, const EventSink& sink) {
    auto* d = reinterpret_cast<HidIpcDev*>(self);
    if (d->ps2_fallback && d->ps2_fallback->feed_mouse_byte) {
        d->ps2_fallback->feed_mouse_byte(d->ps2_fallback, b, sink);
    }
}

} // namespace

HidDev* probe_hid_ipc(abi::IoRing& ring) {
    const char* name = "xhci-usb";
    int32_t ev_fd = usr::p9_open(ring, "/dev/xhci0/ev", abi::kOpenRead);
    if (ev_fd < 0) {
        ev_fd = usr::p9_open(ring, "/dev/vinput0/ev", abi::kOpenRead);
        name = "virtio-input";
    }
    if (ev_fd < 0) return nullptr;

    const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096, 0, 161));
    if (sid <= 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ev_fd), 0, 0, 0, 162));
        return nullptr;
    }
    const uintptr_t va = hid_ipc_shm_va();
    if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(sid), va, 4096, 0, 163)) != 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ev_fd), 0, 0, 0, 164));
        return nullptr;
    }

    auto& d = g_hid_ipc;
    d = HidIpcDev{};
    d.ev_fd = ev_fd;
    d.shm_id = static_cast<uint32_t>(sid);
    d.shm_buf = reinterpret_cast<char*>(va);
    d.ps2_fallback = probe_ps2(ring);
    d.base.name = name;
    d.base.hw_present = true;
    d.base.poll_hw = hid_ipc_poll_hw;
    d.base.feed_scancode = hid_ipc_feed_scancode;
    d.base.feed_mouse_byte = hid_ipc_feed_mouse_byte;
    return &d.base;
}

} // namespace hid
