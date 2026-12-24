// Host checks of architectural performance event programming
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "hal/common/x86_pmu.h"
#include <cassert>
#include <cstdio>
#include <map>

using namespace hal;
using namespace hal::x86;

static CpuidRegs pmu{0x07300403, 0, 0, 0};
static CpuidRegs cpuid(void*, uint32_t leaf, uint32_t) {
    if (leaf == 0) return {0xD, 0x756e6547, 0x6c65746e, 0x49656e69};
    if (leaf == 1) return {0x206A7, 0, 0, 1u << 5};
    if (leaf == 0xA) return pmu;
    return {};
}

constexpr uint32_t sel = 0x186, pmc = 0xC1, fixed = 0x309, fc = 0x38D, global = 0x38F;
static std::map<uint32_t, uint64_t> msrs;
static uint32_t fault, writes, ignore;
static bool read_reg(void*, uint32_t r, uint64_t* value) {
    if (r == fault) return false;
    *value = msrs.at(r);
    return true;
}

static int write_reg(uint32_t r, uint64_t value) {
    assert((r >= sel && r < sel + 4) || r == fc || r == global);
    if (++writes == fault) return 1;
    if (r != ignore) msrs.at(r) = value;
    return 0;
}

int main() {
    PmuCounters c{};
    auto run = [&](PmuOp op) { return pmu_events(op, c, {nullptr, cpuid, read_reg}, write_reg); };
    const auto start = PmuOp::kStartLlc, stop = PmuOp::kStopLlc;
    constexpr uint64_t other = (1ULL << 32) | 5;
    const std::map<uint32_t, uint64_t> initial = {{sel, 0}, {sel + 1, 0}, {global, other},
                                                  {pmc, (1ULL << 48) - 8}, {pmc + 1, 7}};
    const auto supported = pmu;
    for (auto unsupported : {CpuidRegs{}, CpuidRegs{0x07300103, 0, 0, 0}, CpuidRegs{0x04300403, 0, 0, 0},
                             CpuidRegs{supported.a, 8, 0, 0}, CpuidRegs{supported.a, 16, 0, 0}}) {
        pmu = unsupported;
        assert(run(start) == kHwRegAbsent && !writes);
    }
    pmu = supported;
    msrs = initial;
    msrs[sel + 1] = 1;
    assert(run(start) == kHwRegBusy && !writes);
    msrs = initial;
    for (fault = 1; fault <= 3; ++fault) {
        writes = 0;
        assert(run(start) == kHwRegFault && !c.mask && msrs == initial);
    }
    fault = 0;
    assert(run(start) == kHwRegOk && run(start) == kHwRegBusy);
    assert(msrs[sel] == 0x414F2E && msrs[sel + 1] == 0x41412E && msrs[global] == (other | 3));
    msrs[pmc] = 12;
    msrs[pmc + 1] = 9;
    assert(run(PmuOp::kRead) == kHwRegOk && c.value[PmuCounters::kRefs] == 20 && c.value[PmuCounters::kMisses] == 2);
    fault = pmc;
    assert(run(PmuOp::kRead) == kHwRegFault);
    fault = 0;
    msrs[global] |= 8;
    assert(run(stop) == kHwRegOk && !c.mask && !msrs[sel] && !msrs[sel + 1] && msrs[global] == (other | 8));
    assert(run(start) == kHwRegOk && run(PmuOp::kRead) == kHwRegOk);
    assert(!c.value[PmuCounters::kRefs] && !c.value[PmuCounters::kMisses]);
    assert(run(stop) == kHwRegOk);

    // Four programmable and three fixed counters, with independent widths.
    const auto on = PmuOp::kStart, off = PmuOp::kStop;
    auto all = initial;
    all[sel + 2] = all[sel + 3] = 0;
    all[pmc + 2] = 51;
    all[pmc + 3] = 22;
    all[fc] = 0x2000;
    all[fixed] = (1ULL << 40) - 5;
    all[fixed + 1] = 4;
    all[fixed + 2] = 5;
    writes = 0;
    const CpuidRegs seven{supported.a, 0, 0, (40u << 5) | 3};
    for (auto unsupported : {supported, CpuidRegs{0x07300303, 0, 0, seven.d}, CpuidRegs{0x06300403, 0, 0, seven.d},
                             CpuidRegs{seven.a, 32, 0, seven.d}, CpuidRegs{seven.a, 64, 0, seven.d},
                             CpuidRegs{seven.a, 0, 0, seven.d - 1}, CpuidRegs{seven.a, 0, 0, 3},
                             CpuidRegs{seven.a, 0, 0, (65u << 5) | 3}}) {
        pmu = unsupported;
        assert(run(on) == kHwRegAbsent && !writes);
    }
    pmu = seven;
    for (auto busy : {sel + 2, sel + 3, fc}) {
        msrs = all;
        msrs[busy] |= 1;
        assert(run(on) == kHwRegBusy && !writes);
    }
    msrs = all;
    for (fault = 1; fault <= 6; ++fault) {
        writes = 0;
        assert(run(on) == kHwRegFault && !c.mask && msrs == all);
    }
    fault = 0;
    for (auto reg : {sel + 3, fc, global}) {
        ignore = reg;
        assert(run(on) == kHwRegFault && !c.mask && msrs == all);
    }
    ignore = 0;
    fault = fixed + 2;
    writes = 0;
    assert(run(on) == kHwRegFault && !c.mask && !writes);
    fault = 0;
    assert(run(on) == kHwRegOk && run(start) == kHwRegBusy && run(stop) == kHwRegBusy);
    assert(msrs[sel] == 0x414F2E && msrs[sel + 1] == 0x41412E && msrs[sel + 2] == 0x4100C4 &&
           msrs[sel + 3] == 0x4100C5 && msrs[fc] == 0x2222 && msrs[global] == (other | 0x70000000FULL));
    for (unsigned i = 0; i < 4; ++i) msrs[pmc + i] = (msrs[pmc + i] + 10 + i) & ((1ULL << 48) - 1);
    for (unsigned i = 0; i < 3; ++i) msrs[fixed + i] = (msrs[fixed + i] + 14 + i) & ((1ULL << 40) - 1);
    assert(run(PmuOp::kRead) == kHwRegOk);
    for (unsigned i = 0; i < PmuCounters::kCount; ++i) assert(c.value[i] == 10 + i);
    fault = fixed + 2;
    ++msrs[pmc];
    assert(run(PmuOp::kRead) == kHwRegFault && c.value[0] == 10);
    writes = 0;
    fault = 5;
    assert(run(off) == kHwRegFault && c.mask);
    fault = 0;
    msrs[global] |= 16;
    msrs[fc] |= 0x4000;
    assert(run(off) == kHwRegOk && !c.mask && msrs[fc] == 0x6000 && msrs[global] == (other | 16));
    for (unsigned i = 0; i < 4; ++i) assert(!msrs[sel + i]);
    assert(run(PmuOp::kRead) == kHwRegAbsent);
    puts("ok test-pmu");
}
