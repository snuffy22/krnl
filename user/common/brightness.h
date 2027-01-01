// Framebuffer backlight controls for input and display servers.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/platform.h"
#include "read_all.h"

namespace usr {

inline int32_t console_panel(abi::IoRing& ring, uint32_t op) {
    auto q = make_sqe(abi::OpCode::kDevMap, 0, 0, 0, abi::kDevMapConsolePanel, 107);
    q.aux[0] = op;
    return ring_call(ring, q);
}

// Requests to the graphics server must complete before HID reports the change.
inline constexpr char kBlankPanel[] = "blank 1", kWakePanel[] = "blank 0";
inline constexpr uint32_t kPanelCmdLen = sizeof(kBlankPanel) - 1;
static_assert(sizeof(kBlankPanel) == sizeof(kWakePanel));

inline int32_t gpu_panel_request(abi::IoRing& ring, int32_t fd, bool dark) {
    const char* cmd = dark ? kBlankPanel : kWakePanel;
    auto q = make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd), reinterpret_cast<uintptr_t>(cmd), kPanelCmdLen, 0, 108);
    q.flags = abi::kSqeFlagWaitReply;
    const int32_t n = call_service(ring, q);
    return n < 0 ? n : static_cast<uint32_t>(n) == kPanelCmdLen ? abi::kErrOk : abi::kErrIo;
}

inline void step_brightness(abi::IoRing& ring, int direction) {
    constexpr char ctl[] = "/dev/fb0/ctl";
    constexpr char key[] = " brightness=";
    Vec<char> status;
    if (!read_all(ring, ctl, status)) return;
    for (size_t i = 0; i + sizeof(key) < status.size(); ++i) {
        if (__builtin_memcmp(status.data() + i, key, sizeof(key) - 1)) continue;
        const char* q = status.data() + i + sizeof(key) - 1;
        if (*q < '0' || *q > '9') return;
        int level = 0;
        while (*q >= '0' && *q <= '9') {
            level = level * 10 + *q++ - '0';
            if (level > 100) return;
        }
        if (*q > ' ' || level < 1) return;
        const int next = level + direction * 5;
        char cmd[32] = "set brightness ";
        const size_t n = append_uint(cmd, sizeof("set brightness ") - 1, next < 5 ? 5 : next > 100 ? 100 : next);
        const int32_t fd = p9_open(ring, ctl, abi::kOpenWrite);
        if (fd >= 0) {
            (void)write(ring, fd, cmd, n);
            (void)close(ring, fd);
        }
        return;
    }
}

} // namespace usr
