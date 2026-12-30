// Window manager & compositor IPC protocol (/wm/session, /wm/status)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stdint.h>

namespace abi {

enum class WmOp : uint32_t {
    kCreateWindow  = 1, // width, height, flags, title -> returns win_id (>= 1)
    kDestroyWindow = 2, // win_id -> 0
    kAttachBuffer  = 3, // win_id, slot (0..1), width, height, flags + kSqeFlagPassFd(BO cap fd) -> 0
    kCommit        = 4, // win_id, slot (0..1), x, y, width, height (damage; 0 = full window) -> 0
    kMoveWindow    = 5, // win_id, x, y -> 0
    kRaiseWindow   = 6, // win_id -> 0
    kSetTitle      = 7, // win_id, title -> 0
    kResizeWindow  = 8, // win_id, width, height -> 0
    kSetFullscreen = 9, // win_id, flags (0=windowed, 1=fullscreen, 2=toggle) -> 0
    kSetPointer    = 10, // win_id, flags (kWmPointer*), optional client-space clip rectangle
};

constexpr uint32_t kWmPointerHidden = 1u;
constexpr uint32_t kWmPointerClip = 2u;
constexpr uint16_t kWmPointerDelta = 1u; // kPointerMove pad bit: c,d carry unclipped motion

constexpr uint32_t kWmFlagOpaque      = 1u << 0; // Window content is fully opaque (enables occlusion culling / kBlit2d)
constexpr uint32_t kWmFlagBorderless  = 1u << 1; // Omit server-side titlebar & border
constexpr uint32_t kWmFlagBottomUp    = 1u << 2; // Source buffer origin is bottom-left (e.g. OpenGL)
constexpr uint32_t kWmFlagMaximized   = 1u << 3; // Window is currently maximized to screen bounds
constexpr uint32_t kWmFlagFullscreen  = 1u << 4; // Borderless fullscreen (eligible for zero-copy direct scanout)
constexpr uint32_t kWmFlagScale       = 1u << 5; // Scale attached buffer to window content rect via gpu-srv kComposite

struct WmReq {
    uint32_t op;
    uint32_t win_id;
    uint32_t slot;      // Buffer slot (0 or 1 for double-buffered surfaces)
    uint32_t flags;     // kWmFlag*
    int32_t  x;
    int32_t  y;
    uint32_t width;
    uint32_t height;
    char     title[32];
};

static_assert(sizeof(WmReq) == 64, "WmReq must fit inline in IpcMsg::data");

enum class WmEvType : uint16_t {
    kNone        = 0,
    kKey         = 1, // a=code, b=value(1=down/0=up), c=ascii, d=mods
    kPointerMove = 2, // a=local_x, b=local_y
    kPointerBtn  = 3, // a=button(0=L,1=R,2=M), b=value(1=down/0=up), c=local_x, d=local_y
    kFocus       = 4, // a=1(gained)/0(lost)
    kClose       = 5, // user clicked titlebar close button
    kResize      = 6, // a=new_width, b=new_height (window maximized, restored, or drag-resized)
};

struct WmEvent {
    uint16_t type;
    uint16_t pad;
    uint32_t win_id;
    int32_t  a;
    int32_t  b;
    int32_t  c;
    int32_t  d;
};

static_assert(sizeof(WmEvent) == 24, "WmEvent ABI size");

} // namespace abi
