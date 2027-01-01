// Gen9 linear scanout watermarks shared by modesetting and the firmware console.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "regs.h"

namespace fb::gen8 {

// SKL watermarks of one universal plane (SKL vol 12 p.192-199)
struct SklWm {
    uint32_t level[8]{};    // PLANE_WM levels 0-7
    uint32_t linetime = 0;  // WM_LINETIME
    bool sagv = false;      // a level of at least the SAGV block time is enabled
};

namespace wm {

constexpr uint32_t kMaxLines = 31;            // p.194
constexpr uint32_t kSagvBlock10 = 300;        // p.200: 30 us
constexpr uint32_t kPcodeUs = 150, kSagvUs = 1000, kLatencyUs = 100; // p.198-199
inline uint64_t ceil_div(uint64_t a, uint64_t b) { return (a + b - 1) / b; }

// One GT driver mailbox command, data0 in and out; false on a timeout or an error code
template <class Io> bool pcode(Io& d, uint32_t cmd, uint32_t& data0, uint32_t timeout_us) {
    if (!d.wait(reg::kPcodeMailbox, reg::kPcodeBusy, 0, kPcodeUs)) return false;
    d.wr(reg::kPcodeData0, data0);
    d.wr(reg::kPcodeData1, 0);
    d.wr(reg::kPcodeMailbox, reg::kPcodeBusy | cmd);
    if (!d.wait(reg::kPcodeMailbox, reg::kPcodeBusy, 0, timeout_us) || d.rd(reg::kPcodeMailbox)) return false;
    data0 = d.rd(reg::kPcodeData0);
    return true;
}

// Vol 12 p.193-195 for one linear XRGB8888 plane of the mode's width: levels in 0.1 us, 0 invalid from level 1 up
inline bool linear(const uint16_t lat10[8], uint32_t clock, uint32_t htotal, uint32_t width,
                   uint32_t alloc, SklWm& out, bool kbl = false) {
    out = {};
    if (!clock || !htotal || !width) return false;
    out.linetime = static_cast<uint32_t>(ceil_div(uint64_t{htotal} * 8000, clock));
    if (out.linetime > 0x1ff) out.linetime = 0x1ff;
    // KBL display PRM vol 12 p.202 adds one block per linear scanline.
    const uint64_t bpl = ceil_div(uint64_t{width} * 4, 512) + (kbl ? 1 : 0);
    uint64_t blocks0 = 0, lines0 = 0;
    for (uint32_t l = 0; l < 8; ++l) {
        if (l && !lat10[l]) break;
        // method 1 = lat * rate * 4 / 512 as num1 / kDen1, method 2 = ceil(lat * rate / htotal) * blocks per line
        constexpr uint64_t kDen1 = 512 * 10000;
        const uint64_t num1 = uint64_t{lat10[l]} * clock * 4;
        const uint64_t m2 = ceil_div(uint64_t{lat10[l]} * clock, uint64_t{10000} * htotal) * bpl;
        uint64_t blocks, lines;
        if (alloc >= bpl && m2 * kDen1 < num1) blocks = m2 + 1, lines = ceil_div(m2, bpl);
        else blocks = ceil_div(num1, kDen1) + 1, lines = ceil_div(num1, kDen1 * bpl);
        if (l) {
            ++blocks;
            if (blocks < blocks0) blocks = blocks0;
            if (lines < lines0) lines = lines0;
        } else {
            blocks0 = blocks, lines0 = lines;
        }
        if (blocks >= alloc || lines > kMaxLines) break;
        out.level[l] = reg::kSklWmEnable | static_cast<uint32_t>(lines) << reg::kSklWmLinesShift | static_cast<uint32_t>(blocks);
        if (lat10[l] >= kSagvBlock10) out.sagv = true;
    }
    return out.level[0] != 0;
}

// Memory latencies from the mailbox (vol 12 p.199-200), with 2 us more on each valid level when level 0 reads 0
template <class Io> bool latencies(Io& d, uint16_t lat10[8]) {
    for (uint32_t set = 0; set < 2; ++set) {
        uint32_t v = set;
        if (!pcode(d, reg::kPcodeReadLatency, v, kLatencyUs)) return false;
        for (uint32_t i = 0; i < 4; ++i) lat10[set * 4 + i] = static_cast<uint16_t>((v >> i * 8 & 0xff) * 10);
    }
    uint32_t valid = 1; // a level of 0 from 1 up makes it and all above invalid
    while (valid < 8 && lat10[valid]) ++valid;
    const uint16_t add = lat10[0] ? 0 : 20;
    for (uint32_t l = 0; l < 8; ++l) lat10[l] = l < valid ? static_cast<uint16_t>(lat10[l] + add) : 0;
    return true;
}

// Firmware eDP on pipe A. Do not take over a modeset, a second plane, or a
// firmware policy that already uses low power levels. Keep WM0, DDB, IPC,
// SAGV and the surface address intact. Caller owns the display throughout.
constexpr bool supported(uint16_t device) { return device == 0x5916 || device == 0x3ea0; }

struct Firmware {
    uint32_t src, ht, vt, buf, surf, line, stride, scaler, window, pos;
    uint32_t width() const { return (src >> 16) + 1; }
    uint32_t height() const { return (src & 0xffff) + 1; }
    bool operator==(const Firmware&) const = default;

    template <class Io> bool read(Io& d) {
        using namespace reg;
        constexpr uint32_t kVgaCtl = 0x41000, kVgaDisable = 1u << 31;
        constexpr uint32_t kDispArbCtl2 = 0x45004, kIpcEnable = 1u << 13;
        constexpr uint32_t active = kTransEnable | kTransState;
        const uint32_t edp = d.rd(kDdiFuncCtlEdp);
        if (!(d.rd(kVgaCtl) & kVgaDisable) || (d.rd(kDispArbCtl2) & kIpcEnable) || !(edp & kDdiFuncEnable) ||
            ((edp >> 12) & 7) || ((edp >> kDdiModeShift) & 7) != kDdiModeDpSst ||
            (d.rd(kPipeConf + kTransEdp) & (active | kTransInterlaceMask)) != active) return false;
        for (unsigned i = 0; i < 3; ++i)
            if (d.rd(kDdiFuncCtl + i * kPipeStride) & kDdiFuncEnable) return false;
        if (d.rd(kPlaneCtl) != (kPlaneEnable | kFmtXrgb8888Gen9) || d.rd(kPlaneOffset) || d.rd(kPlanePos) ||
            (d.rd(kCurCntr) & kCurModeMask) || (d.rd(kPlaneCtl + 0x100) & kPlaneEnable) ||
            (d.rd(kPlaneCtl + 0x200) & kPlaneEnable) || (d.rd(kPlaneWmTrans) & kSklWmEnable)) return false;
        src = d.rd(kPipeSrc);
        ht = d.rd(kHtotal + kTransEdp);
        vt = d.rd(kVtotal + kTransEdp);
        buf = d.rd(kPlaneBufCfg);
        surf = d.rd(kPlaneSurf);
        line = d.rd(kWmLinetime) & 511;
        stride = d.rd(kPlaneStride);
        scaler = d.rd(kPsCtrl);
        pos = d.rd(kPsWinPos);
        // Pipe upscaling needs no rate adjustment. Exclude plane scaling and downscaling.
        window = (scaler & kScalerEnable) ? d.rd(kPsWinSize) : (width() << 16) | height();
        if (width() > (window >> 16) || height() > (window & 0xffff)) return false;
        return (d.rd(kPlaneSurfLive) & ~4095u) == surf && !(buf & ~0x03ff03ffu) &&
               (buf >> 16) < 892 && (buf >> 16) >= (buf & 1023) + 7 &&
               !(src & ~0x1fff0fffu) && d.rd(kPlaneSize) == ((src << 16) | (src >> 16)) &&
               (window >> 16) <= (ht & 0xffff) + 1 && (window & 0xffff) <= (vt & 0xffff) + 1 &&
               (ht & 0xffff) < (ht >> 16) && (vt & 0xffff) < (vt >> 16) &&
               (ht >> 16) < 16384 && (vt >> 16) < 8192 && stride <= 1023 && stride * 64 >= width() * 4 &&
               !(scaler & (7u << 25)) && !(d.rd(kPsCtrl + kPsStride) & kScalerEnable) && line > 1 && line < 511;
    }
};

struct Plan {
    Firmware mode{};
    uint32_t original[8]{}, target[8]{}, clock = 0;

    template <class Io> bool matches(Io& d, const uint32_t* values) const {
        Firmware current{};
        if (!current.read(d) || !(mode == current)) return false;
        for (unsigned i = 0; i < 8; ++i)
            if (d.rd(reg::kPlaneWm + i * 4) != values[i]) return false;
        return true;
    }

    // For a larger source preserve the enabled levels and only raise their
    // allowances. The console path enables low-power levels from WM0.
    template <class Io> bool prepare(Io& d, bool native = false) {
        if (!mode.read(d)) return false;
        for (unsigned i = 0; i < 8; ++i) {
            original[i] = target[i] = d.rd(reg::kPlaneWm + i * 4);
            const bool enabled = original[i] & reg::kSklWmEnable;
            if (i == 0 ? !enabled : enabled && !native) return false;
        }
        // WM_LINETIME is rounded up to eighths of a microsecond. Use the
        // upper clock bound and cross-check it against consecutive vblanks.
        const uint32_t ht = (mode.ht >> 16) + 1, vt = (mode.vt >> 16) + 1;
        clock = static_cast<uint32_t>(ceil_div(uint64_t{ht} * 8000, mode.line - 1));
        uint32_t stamp = d.rd(reg::kFrameStamp);
        for (unsigned i = 0; i < 3; ++i) {
            const uint32_t prev = stamp;
            if (!d.wait_for([&] { return (stamp = d.rd(reg::kFrameStamp)) != prev; }, 50000)) return false;
            const uint32_t us = stamp - prev;
            if (i && (us < 2 || us > 50000 || (us - 1) * 8 > mode.line * vt || (us + 1) * 8 < (mode.line - 1) * vt))
                return false;
        }
        const uint32_t alloc = (mode.buf >> 16) - (mode.buf & 1023) + 1;
        uint16_t latency[8];
        SklWm w;
        const uint32_t width = native ? (mode.ht & 0xffff) + 1 : mode.width();
        if (!latencies(d, latency) || !linear(latency, clock, ht, width, alloc, w, true) || !w.level[1]) return false;
        const uint32_t blocks = original[0] & 1023, lines = original[0] >> 14 & 31;
        if (!blocks || blocks >= alloc) return false;
        if (native && (blocks < (w.level[0] & 1023) || lines < (w.level[0] >> 14 & 31))) return false;
        for (unsigned i = 1; i < 8; ++i) {
            if (native && !(original[i] & reg::kSklWmEnable)) continue;
            if (!w.level[i]) {
                if (native) return false;
                break;
            }
            if (latency[i] < latency[i - 1]) return false;
            uint32_t b = w.level[i] & 1023, l = w.level[i] >> 14 & 31;
            if (native) {
                const uint32_t old_b = original[i] & 1023, old_l = original[i] >> 14 & 31;
                if (old_b >= alloc) return false;
                if (b < old_b) b = old_b;
                if (l < old_l) l = old_l;
            }
            target[i] = reg::kSklWmEnable | ((l < lines ? lines : l) << 14) | (b < blocks ? blocks : b);
        }
        return matches(d, original);
    }

    template <class Io> bool write(Io& d, const uint32_t* values) const {
        for (unsigned i = 1; i < 8; ++i)
            if (target[i] != original[i]) d.wr(reg::kPlaneWm + 4 * i, values[i]);
        d.wr(reg::kPlaneSurf, mode.surf); // arms PLANE_WM for the next vblank
        (void)d.rd(reg::kPlaneSurf);
        for (unsigned i = 0; i < 2; ++i) {
            const uint32_t frame = d.rd(reg::kFrameCount);
            if (!d.wait_for([&] { return d.rd(reg::kFrameCount) != frame; }, 50000)) return false;
        }
        return matches(d, values);
    }

    enum class Result { Applied, Skipped, Restored, RestoreFailed };
    template <class Io> Result apply(Io& d) const {
        if (!matches(d, original)) return Result::Skipped;
        if (write(d, target)) return Result::Applied;
        return restore(d) ? Result::Restored : Result::RestoreFailed;
    }

    template <class Io> bool restore(Io& d) const {
        Firmware current{};
        if (!current.read(d) || !(mode == current) || d.rd(reg::kPlaneWm) != original[0]) return false;
        return write(d, original);
    }
};

} // namespace wm
} // namespace fb::gen8
