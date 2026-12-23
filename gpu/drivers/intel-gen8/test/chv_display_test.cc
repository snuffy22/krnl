// Host test of the CHV/BSW display: plane adoption, flips, the DPIO sideband and the display PLL, on a register model
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/intel-gen8/dpio_chv.h"
#include "drivers/intel-gen8/regs.h"
#include "sinks.h"
#include "drivers/intel-common/gmbus.h"
#include "drivers/intel-common/render.h"

#include <map>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

namespace usr {
void* malloc(size_t n) { return ::malloc(n); }
void free(void* p) { ::free(p); }
}
bool fb::xe::Sys::getenv_log() { return ::getenv("CHV_LOG") != nullptr; }

// CHV uses its own plane hooks and never enters the shared render path.
namespace fb::gen8 {
bool before_gpu_read(Device&, const gpu::pipe::Mem&) { abort(); }
bool gpu_idle(Device&) { abort(); }
} // namespace fb::gen8

namespace {

using namespace fb;
using namespace fb::gen8;
using xe::Card;
using xe::g_card;

unsigned errors;
#define CHECK(c) ((c) ? (void)0 : (void)(++errors, printf("%s:%d: %s\n", __FILE__, __LINE__, #c)))

constexpr uint32_t B = reg::kVlvBase;
uint32_t& at(uint32_t r) { return g_card.regs[r / 4]; }
uint32_t pipe_reg(uint32_t p, uint32_t r) { return B + reg::kChvPipeOff[p] + r; }
uint32_t trans_reg(uint32_t p, uint32_t r) { return B + reg::kChvTransOff[p] + r; }

// The display side of a CHV: forcewake acks, the IOSF doorbell in front of two DPIO PHYs, DPLL lock, the DPLL_MD
// path through CBR4, and vertical blanks on each tick that latch DSPSURF into DSPSURFLIVE
struct Model {
    static inline Model* self = nullptr;
    struct Msg { uint32_t phy, addr, val; bool write; };
    std::map<uint32_t, uint32_t> dpio[2];
    std::vector<Msg> msgs;
    uint32_t md[3]{};
    uint32_t bad = 0;       // malformed sideband messages or DPLL_MD writes
    bool stuck = false;     // the doorbell never finishes
    bool vco_before_dclkp = false;
    gen8_test::Sinks sinks;

    Model() {
        self = this;
        g_card.regs.assign(g_card.regs.size(), 0);
        g_card.written = [](uint32_t r, uint32_t v) { self->written(r, v); };
        g_card.tick = [] { self->vblank(); };
        g_card.read = [](uint32_t r, uint32_t& v) { return self->sinks.read(r, v); };
        sinks.gm0 = intel::kGmbusVlv;
    }
    ~Model() { g_card.written = nullptr, g_card.tick = nullptr, g_card.read = nullptr; }

    static uint32_t phy_of_port(uint32_t port) { return port == reg::kIosfPortDpio2 ? 0 : 1; }

    void doorbell(uint32_t v) {
        if (!(v & reg::kIosfBusy) || stuck) return;
        const uint32_t devfn = v >> 24, op = v >> 16 & 0xff, port = v >> 8 & 0xff, be = v >> 4 & 0xf;
        if (devfn || be != 0xf || (port != reg::kIosfPortDpio && port != reg::kIosfPortDpio2) || op > 1) ++bad;
        const uint32_t phy = phy_of_port(port), addr = at(B + reg::kIosfAddr);
        if (op == 1) dpio[phy][addr] = at(B + reg::kIosfData);
        else at(B + reg::kIosfData) = dpio[phy][addr];
        msgs.push_back({phy, addr, at(B + reg::kIosfData), op == 1});
        at(B + reg::kIosfDoorbell) &= ~reg::kIosfBusy;
    }

    // Locks with the 10-bit clock on and a VCO in range from the dividers in the PHY
    void dpll(uint32_t pipe, uint32_t v) {
        if (!(v & reg::kDpllVco)) return;
        std::map<uint32_t, uint32_t>& m = dpio[dpio::phy_of(pipe)];
        const uint32_t ch = dpio::ch_of(pipe);
        if (!(m[dpio::cmn_dw14(ch)] & dpio::kDclkpEn)) return void(vco_before_dclkp = true);
        ChvDpll c;
        c.n = m[dpio::pll_dw(ch, 1)] >> 8 & 0xf, c.m1 = (m[dpio::pll_dw(ch, 1)] & 7) == 0 ? 2 : 0;
        c.m2 = (m[dpio::pll_dw(ch, 0)] & 0xff) << 22 | (m[dpio::pll_dw(ch, 3)] & dpio::kFracEnable ? m[dpio::pll_dw(ch, 2)] & 0x3fffff : 0);
        c.p1 = m[dpio::cmn_dw13(ch)] >> 13 & 7, c.p2 = m[dpio::cmn_dw13(ch)] >> 8 & 0x1f;
        if (chv_dpll_clock(c) && c.vco_khz >= 4800000 && c.vco_khz <= 6480000) at(B + reg::kChvDpll[pipe]) |= reg::kDpllLock;
    }

    void written(uint32_t r, uint32_t v) {
        sinks.written(r, v);
        if (r == reg::kFwChvRender || r == reg::kFwChvMedia) {
            const uint32_t mask = v >> 16;
            at(r + 4) = (at(r + 4) & ~mask) | (v & mask);
        } else if (r == B + reg::kIosfDoorbell) {
            doorbell(v);
        } else if (r == B + reg::kChvDpllMd[0]) {
            md[0] = v;
        } else if (r == B + reg::kChvDpllMd[1]) {
            const uint32_t cbr = at(B + reg::kCbr4);
            if (cbr == reg::cbr_dpllbmd(1)) md[1] = v;
            else if (cbr == reg::cbr_dpllbmd(2)) md[2] = v;
            else ++bad;
        }
        for (uint32_t p = 0; p < 3; ++p)
            if (r == B + reg::kChvDpll[p]) dpll(p, v);
    }

    void vblank() {
        for (uint32_t p = 0; p < 3; ++p) {
            at(pipe_reg(p, reg::kPlaneSurfLive)) = at(pipe_reg(p, reg::kPlaneSurf));
            ++at(pipe_reg(p, reg::kFrameCount));
        }
    }

    size_t writes_to(uint32_t phy, uint32_t addr) const {
        size_t n = 0;
        for (const Msg& m : msgs) n += m.write && m.phy == phy && m.addr == addr;
        return n;
    }
};

Device* new_device() {
    auto* d = new Device;
    d->chip = {0x22b0, Platform::kChv, true, platform_info(Platform::kChv).name};
    d->info_hw = &platform_info(Platform::kChv);
    d->pte_base = Card::kPteBase;
    CHECK(forcewake_init(*d));
    CHECK(gtt_init(*d, 3u << 8, 0x7b000001));
    return d;
}

void map_pages(Device& d, uint64_t gtt, uint32_t pages) {
    std::vector<uint64_t> bus(pages);
    CHECK(d.sys.dma_alloc(pages, bus.data()) != nullptr);
    for (uint32_t i = 0; i < pages; ++i) d.mmio.wr64(d.pte_base + static_cast<uint32_t>((gtt / kPage + i) * 8), pte(bus[i], false));
}

// The firmware's linear XRGB8888 screen on pipe p, with the transcoder running
void firmware_plane(uint32_t p, uint32_t surf, uint32_t w, uint32_t h, uint32_t pitch) {
    at(pipe_reg(p, reg::kPlaneCtl)) = reg::kPlaneEnable | reg::kDspFmtXrgb8888;
    at(pipe_reg(p, reg::kPlaneSurf)) = at(pipe_reg(p, reg::kPlaneSurfLive)) = surf;
    at(pipe_reg(p, reg::kPlaneStride)) = pitch;
    at(pipe_reg(p, reg::kPipeConf)) = reg::kTransEnable | reg::kTransState;
    at(trans_reg(p, reg::kPipeSrc)) = (w - 1) << 16 | (h - 1);
    at(trans_reg(p, reg::kHtotal)) = (w + 160 - 1) << 16 | (w - 1);
    at(trans_reg(p, reg::kVtotal)) = (h + 45 - 1) << 16 | (h - 1);
}

constexpr uint32_t kW = 1024, kH = 768, kPitch = kW * 4, kMiB = 1u << 20;

// Pipe C shows the firmware screen; pipe A an X-tiled plane at 24 MiB and a cursor at 16 MiB, pipe B a sprite at 20 MiB
void other_planes(Device& d) {
    at(pipe_reg(0, reg::kPlaneCtl)) = reg::kPlaneEnable | reg::kDspFmtXrgb8888 | reg::kDspTiledGen8;
    at(pipe_reg(0, reg::kPlaneSurf)) = 24 * kMiB;
    at(pipe_reg(0, reg::kPlaneStride)) = 8192;
    at(pipe_reg(0, reg::kDspTileOff)) = 3u << 16;
    at(trans_reg(0, reg::kPipeSrc)) = (1919u << 16) | 1079;
    const uint32_t sp = B + (2 * 1 + 0) * reg::kSpStep;
    at(sp + reg::kSpCntr) = reg::kSpEnable;
    at(sp + reg::kSpSurf) = 20 * kMiB;
    at(sp + reg::kSpStride) = 1280 * 4;
    at(sp + reg::kSpLinOff) = 4096;
    at(sp + reg::kSpSize) = 99u << 16 | 1279;
    at(B + reg::kChvCursorOff[0] + reg::kCurCntr) = 0x27; // 64 x 64 ARGB
    at(B + reg::kChvCursorOff[0] + reg::kCurBase) = 16 * kMiB;
    map_pages(d, 16 * kMiB, 4), map_pages(d, 20 * kMiB, 4), map_pages(d, 24 * kMiB, 4);
}

void test_take() {
    Model m;
    Device& d = *new_device();
    d.width = kW, d.height = kH, d.pitch = kPitch, d.fb_bytes = kPitch * kH;
    firmware_plane(2, 0, kW, kH, kPitch);
    other_planes(d);
    // the firmware's 148.5 MHz PLL of pipe C in PHY1, read back for the log
    at(B + reg::kChvDpll[2]) = reg::kDpllVco | reg::kDpllLock;
    m.dpio[1][dpio::cmn_dw13(0)] = 4u << 13 | 2u << 8, m.dpio[1][dpio::pll_dw(0, 0)] = 29, m.dpio[1][dpio::pll_dw(0, 1)] = 1u << 8;
    m.dpio[1][dpio::pll_dw(0, 2)] = 0x76ccccd & 0x3fffff, m.dpio[1][dpio::pll_dw(0, 3)] = dpio::kFracEnable;
    gpu::Vec<GttRange> used;
    bool found = false;
    CHECK(chv_display_take(d, 0, used, found) && found);
    CHECK(m.msgs.size() == 5 && m.bad == 0);
    for (const Model::Msg& msg : m.msgs) CHECK(!msg.write && msg.phy == 1);
    CHECK(d.disp.pipe == B + 0x4000 && d.disp.trans == B + 0x3000);
    CHECK(d.disp.width == kW && d.disp.height == kH && d.disp.stride == kPitch && d.disp.active_w == kW && d.disp.active_h == kH);
    CHECK(used.size() == 3);
    if (used.size() == 3) {
        CHECK(used[0].at == 16 * kMiB && used[0].end == 16 * kMiB + 16384);                                  // cursor
        CHECK(used[1].at == 24 * kMiB && used[1].end == 24 * kMiB + ((8192ull * 1088 + 4095) & ~4095ull)); // 3 + 1080 rows in tile rows
        CHECK(used[2].at == 20 * kMiB && used[2].end == 20 * kMiB + ((4096 + 1280 * 4ull * 100 + 4095) & ~4095ull));
    }
}

void test_fallback() {
    // a tiled firmware plane, then a linear one whose stride differs from the boot framebuffer: the GGTT runs stay
    for (int c = 0; c < 2; ++c) {
        Model m;
        Device& d = *new_device();
        map_pages(d, 0, (kPitch * kH + kPage - 1) / kPage);
        firmware_plane(1, 0, kW, kH, c ? kPitch + 64 : kPitch);
        if (!c) at(pipe_reg(1, reg::kPlaneCtl)) |= reg::kDspTiledGen8;
        map_pages(d, 12 * kMiB, 1);
        d.width = kW, d.height = kH, d.pitch = kPitch, d.fb_bytes = kPitch * kH;
        gpu::Vec<GttRange> used;
        bool found = true;
        CHECK(chv_display_take(d, 0, used, found) && !found && used.size() == 0 && d.disp.max_w == 0);
        CHECK(pool_init(d, 0, kPitch * kH, 32 * kMiB, 8ull << 30));
        CHECK(d.vram_bytes == 12 * kMiB); // ends at the first firmware run behind the screen
        display_hooks(d);
        CHECK(!d.hw_set_scanout && !d.hw_set_mode && !d.hw_get_modes);
    }
}

void test_pool_and_flips() {
    Model m;
    Device& d = *new_device();
    map_pages(d, 0, (kPitch * kH + kPage - 1) / kPage);
    firmware_plane(2, 0, kW, kH, kPitch);
    other_planes(d);
    map_pages(d, 12 * kMiB, 1); // mapped, read by no plane: becomes pool
    // HDMI D feeds pipe C, HDMI B pipe A: the EDID of pipe C's monitor, with a segment pointer for block 2
    at(B + reg::kChvHdmi[2]) = reg::kChvPortEnable | 2u << reg::kChvPipeSelShift;
    at(B + reg::kChvHdmi[0]) = reg::kChvPortEnable;
    m.sinks.ddc[3] = gen8_test::make_edid(2, 0x30), m.sinks.ddc[5] = gen8_test::make_edid(0, 0x50);
    d.width = kW, d.height = kH, d.pitch = kPitch, d.fb_bytes = kPitch * kH;
    CHECK(pool_init(d, 0, kPitch * kH, 32 * kMiB, 8ull << 30));
    CHECK(d.vram_bytes == 16 * kMiB && d.disp.max_w == kW);
    g_card.step = 10; // GMBUS timeouts run out
    display_hooks(d);
    g_card.step = 0;
    CHECK(d.hw_set_scanout && !d.hw_set_mode && !d.hw_get_modes && d.scanout_align == 256 * 1024);
    CHECK(d.edid_len == 384 && d.edid_data && memcmp(d.edid_data, m.sinks.ddc[3].data(), 384) == 0 && m.sinks.reads == 3);
    if (!d.hw_set_scanout) return;
    CHECK(d.hw_set_scanout(&d, 256 * 1024, false) && at(pipe_reg(2, reg::kPlaneSurf)) == 256 * 1024 && d.shown == 256 * 1024);
    CHECK(at(pipe_reg(0, reg::kPlaneSurf)) == 24 * kMiB); // other pipes untouched
    CHECK(!d.hw_set_scanout(&d, 128 * 1024, false) && !d.hw_set_scanout(&d, 4096 * 3, false));
    CHECK(!d.hw_set_scanout(&d, static_cast<uint32_t>(d.vram_bytes - 256 * 1024), false)); // the screen leaves the pool
    CHECK(d.hw_set_scanout(&d, 512 * 1024, true) && at(pipe_reg(2, reg::kPlaneSurfLive)) == 512 * 1024);
    CHECK(d.hw_set_scanout(&d, 0, true) && at(pipe_reg(2, reg::kPlaneSurfLive)) == 0);
}

void test_sideband() {
    Model m;
    Device& d = *new_device();
    CHECK(dpio_write(d, 0, 0x8004, 0x12345678) && dpio_write(d, 1, 0x8004, 0x9abc));
    uint32_t v = 0;
    CHECK(dpio_read(d, 0, 0x8004, v) && v == 0x12345678 && dpio_read(d, 1, 0x8004, v) && v == 0x9abc);
    CHECK(m.dpio[0][0x8004] == 0x12345678 && m.dpio[1][0x8004] == 0x9abc && m.bad == 0);
    m.stuck = true;
    g_card.step = 1000;
    CHECK(!dpio_write(d, 0, 0x8008, 1) && !dpio_read(d, 0, 0x8008, v)); // the doorbell stays busy
    g_card.step = 0;
}

void test_pll() {
    using namespace dpio;
    g_card.step = 1; // the delay before the VCO enable needs a running clock
    for (uint32_t pipe = 0; pipe < 3; ++pipe) {
        Model m;
        Device& d = *new_device();
        const uint32_t phy = phy_of(pipe), ch = ch_of(pipe);
        m.dpio[phy][pll_dw(ch, 3)] = 0xf0f0f000u | kFracEnable | 7; // bits the sequence keeps
        m.dpio[phy][pll_dw(ch, 9)] = 0xabcd0000u | kLockThreshMask | kLockCoarse;
        m.dpio[phy][pll_dw(ch, 8)] = 0x5a5a5c00u | 0x3ff;
        ChvDpll c;
        CHECK(chv_dpll(148500, c));
        at(pipe_reg(pipe, reg::kPipeConf)) = reg::kTransEnable;
        CHECK(!chv_pll_enable(d, pipe, c, 1) && m.msgs.empty()); // the transcoder still runs
        at(pipe_reg(pipe, reg::kPipeConf)) = 0;
        CHECK(chv_pll_enable(d, pipe, c, 2));
        CHECK(!m.vco_before_dclkp && m.bad == 0);
        const uint32_t dpll = at(B + reg::kChvDpll[pipe]);
        CHECK((dpll & ~reg::kDpllLock) == (reg::kDpllVco | reg::kDpllSscRefChv | reg::kDpllRefClk | reg::kDpllVgaDis | (pipe ? reg::kDpllCriClk : 0u)));
        CHECK(dpll & reg::kDpllLock);
        CHECK(m.md[pipe] == 1u << 8 && at(B + reg::kCbr4) == 0);
        std::map<uint32_t, uint32_t>& r = m.dpio[phy];
        CHECK(r[cmn_dw13(ch)] == (5u << 21 | 4u << 13 | 2u << 8 | 1u << 4));
        CHECK(r[pll_dw(ch, 0)] == 29 && r[pll_dw(ch, 1)] == 1u << 8 && r[pll_dw(ch, 2)] == (0x76ccccd & 0x3fffff));
        CHECK(r[pll_dw(ch, 3)] == (0xf0f0f000u | kFracEnable | 2));
        CHECK(r[pll_dw(ch, 9)] == (0xabcd0000u | 5u << 1));
        CHECK(r[pll_dw(ch, 6)] == loop_filter(5, 11, 3) && r[pll_dw(ch, 8)] == (0x5a5a5c00u | 9));
        CHECK((r[cmn_dw14(ch)] & (kAfcRecal | kDclkpEn)) == (kAfcRecal | kDclkpEn));
        CHECK(m.writes_to(phy ^ 1, cmn_dw13(ch)) == 0); // only the PHY of the pipe
        ChvDpll back;
        CHECK(chv_pll_read(d, pipe, back) && back.m2 == c.m2 && back.p1 == 4 && back.p2 == 2 && back.n == 1 && back.m1 == 2);
        CHECK(back.port_khz == 148500 && back.vco_khz == 5940000);
        CHECK(chv_pll_disable(d, pipe));
        CHECK(!(at(B + reg::kChvDpll[pipe]) & reg::kDpllVco) && (at(B + reg::kChvDpll[pipe]) & reg::kDpllRefClk));
        CHECK(!(r[cmn_dw14(ch)] & kDclkpEn) && !chv_pll_read(d, pipe, back));
    }
    // an integer m2 at the 5.4 GHz VCO: coarse lock threshold, fraction off, its own loop filter
    Model m;
    Device& d = *new_device();
    ChvDpll c;
    CHECK(chv_dpll(270000, c) && c.vco_khz == 5400000);
    CHECK(chv_pll_enable(d, 0, c, 1));
    CHECK(!(m.dpio[0][pll_dw(0, 3)] & kFracEnable) && (m.dpio[0][pll_dw(0, 9)] & kLockCoarse));
    CHECK(m.dpio[0][pll_dw(0, 6)] == loop_filter(3, 8, 1) && m.dpio[0][pll_dw(0, 0)] == 27);
    ChvDpll bad = c;
    bad.m1 = 3;
    CHECK(!chv_pll_enable(d, 0, bad, 1));
    g_card.step = 0;
}

// Reference dividers of Linux 7.3 chv_find_best_dpll(): port kHz, p1, p2, m2, VCO kHz
void test_dividers() {
    static constexpr uint32_t kRef[][5] = {
        {25175, 4, 12, 0x78d70a4, 6042000}, {65000, 3, 6, 0x7500000, 5850000},  {74250, 4, 4, 0x76ccccd, 5940000},
        {108000, 4, 3, 0x819999a, 6480000}, {148500, 4, 2, 0x76ccccd, 5940000}, {162000, 4, 2, 0x819999a, 6480000},
        {241500, 4, 1, 0x609999a, 4830000}, {270000, 4, 1, 0x6c00000, 5400000}, {340000, 3, 1, 0x6600000, 5100000},
        {533250, 2, 1, 0x6aa6666, 5332500}, {540000, 2, 1, 0x6c00000, 5400000}};
    for (const auto& r : kRef) {
        ChvDpll c;
        CHECK(chv_dpll(r[0], c) && c.n == 1 && c.m1 == 2 && c.p1 == r[1] && c.p2 == r[2] && c.m2 == r[3]);
        CHECK(c.vco_khz == r[4] && c.port_khz == r[0]);
    }
    ChvDpll c;
    CHECK(!chv_dpll(24999, c) && !chv_dpll(540001, c) && !chv_dpll(0, c));
    // every result in the limits of intel_limits_chv and on its target
    for (uint32_t khz = 25000; khz <= 540000; khz += 7) {
        if (!chv_dpll(khz, c)) continue;
        CHECK(c.vco_khz >= 4800000 && c.vco_khz <= 6480000 && c.m2 >= 24u << 22 && c.m2 <= 175u << 22);
        CHECK(c.p1 >= 2 && c.p1 <= 4 && c.p2 >= 1 && c.p2 <= 14 && c.port_khz == khz);
    }
}

} // namespace

int main() {
    test_dividers();
    test_sideband();
    test_pll();
    test_take();
    test_fallback();
    test_pool_and_flips();
    printf("chv display: %s, %u errors\n", errors ? "FAIL" : "ok", errors);
    return errors != 0;
}
