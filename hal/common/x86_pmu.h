// Intel architectural performance events, Intel SDM vol. 3, Performance Monitoring
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "x86_hwreg.h"

namespace hal::x86 {

// Count user execution only. Never write the counters, measure deltas modulo each bank's width.
inline int32_t pmu_events(PmuOp op, PmuCounters& c, const CpuidSource& src, int (*write)(uint32_t, uint64_t)) {
    using P = PmuCounters;
    constexpr uint32_t sel = 0x186, pmc = 0xC1, fixed = 0x309, fixed_ctrl = 0x38D, global = 0x38F;
    constexpr uint64_t user = (1u << 22) | (1u << 16);
    constexpr uint64_t events[] = {user | 0x4F2E, user | 0x412E, user | 0xC4, user | 0xC5};
    static_assert(sizeof(events) / sizeof(*events) == P::kInstructions);
    const bool full = op == PmuOp::kStart || c.fixed_mask;
    const unsigned n = full ? P::kInstructions : P::kBranches;
    const unsigned total = full ? P::kCount : P::kBranches;
    auto read = [&](uint32_t reg, uint64_t& v) { return src.rdmsr(src.ctx, reg, &v); };
    auto sample = [&](uint64_t* values) {
        for (unsigned i = 0; i < total; ++i)
            if (!read(i < n ? pmc + i : fixed + i - n, values[i])) return false;
        return true;
    };
    auto release = [&]() {
        uint64_t ctrl;
        bool ok = true;
        for (unsigned i = 0; i < n; ++i)
            if (write(sel + i, 0)) ok = false;
        if (full && (!read(fixed_ctrl, ctrl) || write(fixed_ctrl, ctrl & ~0x222ULL))) ok = false;
        if (c.added && (!read(global, ctrl) || write(global, ctrl & ~c.added))) ok = false;
        if (ok) c = {};
        return ok;
    };
    if (op == PmuOp::kStart || op == PmuOp::kStartLlc) {
        if (c.mask) return kHwRegBusy;
        const CpuIdent id = identify(src);
        if (id.vendor != Vendor::kIntel || id.max_leaf < 0xA || !(id.leaf1_edx & (1u << 5))) return kHwRegAbsent;
        const CpuidRegs p = src.cpuid(src.ctx, 0xA, 0);
        const unsigned width = (p.a >> 16) & 255, fw = (p.d >> 5) & 255;
        if ((p.a & 255) < 2 || ((p.a >> 8) & 255) < n || !width || width > 64 ||
            (p.a >> 24) < (full ? 7u : 5u) || (p.b & (full ? 0x7F : 0x18))) return kHwRegAbsent;
        if (full && ((p.d & 31) < 3 || !fw || fw > 64)) return kHwRegAbsent;

        uint64_t v, ctrl, fc = 0;
        for (unsigned i = 0; i < n; ++i) {
            if (!read(sel + i, v)) return kHwRegFault;
            if (v) return kHwRegBusy;
        }
        if (full) {
            if (!read(fixed_ctrl, fc)) return kHwRegFault;
            if (fc & 0xFFF) return kHwRegBusy;
        }
        if (!read(global, ctrl) || !sample(c.base)) return kHwRegFault;
        const uint64_t enable = full ? 0x70000000FULL : 3;
        c.mask = ~uint64_t{0} >> (64 - width);
        c.fixed_mask = full ? ~uint64_t{0} >> (64 - fw) : 0;
        c.added = ~ctrl & enable;
        auto program = [&]() {
            for (unsigned i = 0; i < n; ++i)
                if (write(sel + i, events[i]) || !read(sel + i, v) || v != events[i]) return false;
            if (full && (write(fixed_ctrl, fc | 0x222) || !read(fixed_ctrl, v) || v != (fc | 0x222))) return false;
            if (c.added && write(global, ctrl | enable)) return false;
            return read(global, v) && (v & enable) == enable;
        };
        if (!program()) {
            release();
            return kHwRegFault;
        }
        return kHwRegOk;
    }
    if (!c.mask) return kHwRegAbsent;
    if (op == PmuOp::kStop || op == PmuOp::kStopLlc) {
        if (full != (op == PmuOp::kStop)) return kHwRegBusy;
        return release() ? kHwRegOk : kHwRegFault;
    }
    uint64_t now[P::kCount];
    if (!sample(now)) return kHwRegFault;
    for (unsigned i = 0; i < total; ++i)
        c.value[i] = (now[i] - c.base[i]) & (i < n ? c.mask : c.fixed_mask);
    return kHwRegOk;
}

inline int32_t pmu_op(PmuOp op, PmuCounters& c) {
    return pmu_events(op, c, native_source(), hal_wrmsr_safe);
}

} // namespace hal::x86
