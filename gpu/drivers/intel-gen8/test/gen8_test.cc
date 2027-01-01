// Host test of the Gen8 to Gen11 driver: IDs, fuses, ring context, PPGTT, and a modelled GT running blits and batches
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "model.h"
#include "drivers/intel-gen8/console_resume.h"
#include "drivers/intel-common/ddi.h"
#include "drivers/intel-common/render.h"
#include "drivers/intel-gen8/pll.h"
#include "drivers/intel-gen8/vcs.h"

#include <stdlib.h>

namespace usr {
void* malloc(size_t n) { return ::malloc(n); }
void free(void* p) { ::free(p); }
}
bool fb::xe::Sys::getenv_log() { return ::getenv("GEN8_LOG") != nullptr; }

// What render.cc and render_shadow.cc give the blitter, for a device without 3D state
namespace fb::gen8 {
bool engine_order(Device& d, Engine& next) {
    Engine* other = &next == d.rcs ? d.bcs : d.rcs;
    return !other || !other->ok || engine_idle(*other);
}
bool gpu_idle(Device& d) { return (!d.bcs || !d.bcs->ok || engine_idle(*d.bcs)) && (!d.rcs || !d.rcs->ok || engine_idle(*d.rcs)); }
static gpu::pipe::Mem read_range;
static bool reject_read;
bool before_gpu_read(Device&, const gpu::pipe::Mem& m, bool) {
    read_range = m;
    return !reject_read;
}
bool before_gpu_write(Device&, const gpu::pipe::Mem&) { return true; }
void shadows_gpu_wrote(Device&, const gpu::pipe::Mem&) {}
} // namespace fb::gen8

namespace {

using namespace gen8_test;

// PRM device ID tables first, ranges for the rest, nothing of the other drivers
void test_ids() {
    struct { uint16_t id; Platform p; bool listed; } const cases[] = {
        {0x1616, Platform::kBdw, true},  {0x1622, Platform::kBdw, false}, {0x1912, Platform::kSkl, true},
        {0x1932, Platform::kSkl, false}, {0x591c, Platform::kKbl, true},  {0x87c0, Platform::kKbl, true},
        {0x87ca, Platform::kCfl, true},  {0x5a85, Platform::kBxt, true},  {0x1a84, Platform::kBxt, true},
        {0x3ea0, Platform::kCfl, true},  {0x3e9f, Platform::kCfl, false}, {0x9bc5, Platform::kCfl, true},
        {0x8a52, Platform::kIcl, true},  {0x8a71, Platform::kIcl, false}, {0x22b1, Platform::kChv, false},
        {0x3185, Platform::kGlk, false}, {0x4571, Platform::kEhl, false}, {0x4e61, Platform::kEhl, false},
        // Gen6 to Gen7.5, Gen10, Gen12
        {0x0412, Platform::kNone, false}, {0x0a16, Platform::kNone, false}, {0x5a52, Platform::kNone, false},
        {0x9a49, Platform::kNone, false}, {0x4905, Platform::kNone, false}, {0x4c8a, Platform::kNone, false},
        {0x4680, Platform::kNone, false},
    };
    for (const auto& c : cases) {
        const Id id = id_for(c.id);
        if (id.platform != c.p || id.listed != c.listed) printf("id %04x\n", c.id);
        CHECK(id.platform == c.p && id.listed == c.listed);
    }
    // ranges overlap only where a listed ID precedes the range of its own platform
    for (size_t i = 0; i < sizeof(kIds) / sizeof(*kIds); ++i)
        for (size_t j = i + 1; j < sizeof(kIds) / sizeof(*kIds); ++j) {
            const auto &a = kIds[i], &b = kIds[j];
            if (a.lo > b.hi || b.lo > a.hi) continue;
            CHECK(a.value.listed && !b.value.listed && a.value.platform == b.value.platform && a.lo >= b.lo && a.hi <= b.hi);
        }
}

void test_topology() {
    // SKL GT2: slice 0, subslice 3 fused off, one EU off in subslice 1
    const uint32_t skl[4] = {1u << 25 | 8u << 20, 0x100, 0, 0};
    const Topology t = topology_decode(90, skl);
    CHECK(t.known && t.slice_mask == 1 && t.subslice_mask == 7 && t.subslices == 3 && t.eus == 23);
    // ICL GT2: one slice of eight subslices with eight EUs; then half the subslices and EU 7 off
    const uint32_t icl[4] = {0, 0, 1, 0};
    CHECK(topology_decode(110, icl).eus == 64 && topology_decode(110, icl).subslices == 8);
    const uint32_t icl2[4] = {0, 0x80, 1, 0xf0};
    CHECK(topology_decode(110, icl2).eus == 28 && topology_decode(110, icl2).subslice_mask == 0x0f);
    const uint32_t bdw[4] = {0, 1, 2, 3};
    CHECK(!topology_decode(80, bdw).known && topology_decode(80, bdw).raw[3] == 3);
}

// The ring context tables of BDW vol 7, SKL vol 3 (copy engine) and ICL vol 9
void test_lrc() {
    uint32_t r[kRingCtxDwords];
    const auto reg_at = [&](uint32_t dw) { return r[dw]; };
    ring_context(r, {reg::kRcsBase, true, false, false, 0x12345000, 64 * 1024, 0xab12345000});
    CHECK(r[0] == 0 && r[1] == 0x1100101b);
    const uint32_t rcs[] = {0x2244, 0x2034, 0x2030, 0x2038, 0x203c, 0x2168, 0x2140, 0x2110, 0x211c, 0x2114, 0x2118, 0x21c0, 0x21c4, 0x21c8};
    for (uint32_t i = 0; i < 14; ++i) CHECK(reg_at(2 + 2 * i) == rcs[i]);
    CHECK(r[0x1e] == 0 && r[0x20] == 0 && r[0x21] == 0x11001011 && r[0x22] == 0x23a8 && r[0x24] == 0x228c);
    CHECK(r[0x30] == 0x2274 && r[0x32] == 0x2270 && r[kCtxPdp0Udw] == 0xab && r[kCtxPdp0Ldw] == 0x12345000);
    CHECK(r[0x41] == 0x11000001 && r[0x42] == 0x20c8 && r[kCtxPwrClk] == 0);
    CHECK(r[kCtxStart] == 0x12345000 && r[kCtxCtl] == (0xf000 | 1) && r[kCtxControl] == 0x00010001);
    ring_context(r, {reg::kBcsBase, false, false, false, 0, 4096, 0});
    CHECK(r[1] == 0x11001015 && r[2] == 0x22244 && r[22] == 0x22118 && r[24] == 0 && r[0x21] == 0x11001011 && r[0x41] == 0);
    ring_context(r, {reg::kBcsBase, false, false, true, 0, 4096, 0}); // SKL: BB_PER_CTX_PTR and the indirect context too
    CHECK(r[1] == 0x1100101b && r[0x18] == 0x221c0 && r[0x1c] == 0x221c8 && r[0x22] == 0x223a8);
    ring_context(r, {reg::kRcsBase, true, true, true, 0, 4096, 0});
    CHECK(r[1] == 0x1100101d && r[0x1e] == 0x2180 && r[0x21] == 0x11001011);
}

// The two examples of SKL vol 12 HDMI and DVI DPLL Programming
void test_pll() {
    SklWrpll w;
    CHECK(skl_wrpll(113309, w) && w.central_mhz == 9000 && w.dco_khz == 9064720 && w.p0 * w.p1 * w.p2 == 16);
    CHECK(w.p0 == 2 && w.p1 == 4 && w.p2 == 2);
    CHECK(w.cfgcr1 == (1u << 31 | 0x592cu << 9 | 0x179) && w.cfgcr2 == (4u << 8 | 1u << 7 | 1u << 5 | 1u << 2 | 1));
    CHECK(skl_wrpll(296703, w) && w.central_mhz == 9000 && w.dco_khz == 8901090 && w.p0 * w.p1 * w.p2 == 6);
    CHECK(w.cfgcr1 == (1u << 31 | 0x707au << 9 | 0x172) && (w.cfgcr2 & 0x83) == 1); // Q off, 9000 MHz
    // the PRM's getMultiplier() gives P0 2, P2 3 for 6, its example registers P0 3, P2 2: the same divider
    CHECK(w.p0 == 2 && w.p1 == 1 && w.p2 == 3);
    for (uint32_t khz = 25000; khz <= 594000; khz += 1000)
        if (skl_wrpll(khz, w)) {
            const uint64_t mid = w.central_mhz * 1000ull;
            CHECK(w.dco_khz <= mid + mid / 100 && w.dco_khz >= mid - mid * 6 / 100);
            CHECK(w.dco_khz == uint64_t{khz} * 5 * w.p0 * w.p1 * w.p2 && (w.p2 == 2 || w.p1 == 1) && (w.p0 != 1 || w.p1 == 1));
        }
    CHECK(skl_wrpll(148500, w) && skl_wrpll(25175, w));
}

struct Pages {
    std::vector<std::pair<uint64_t, uint8_t*>> all;
    static bool get(void* ctx, PtPage& p) {
        uint64_t bus = 0;
        uint8_t* cpu = xe::Sys{}.dma_alloc(1, &bus);
        if (!cpu) return false;
        static_cast<Pages*>(ctx)->all.push_back({bus, cpu});
        p = {bus, cpu};
        return true;
    }
    static void flush(void*, const uint8_t*, size_t) {}
};

void test_ppgtt() {
    Pages pages;
    Ppgtt pt;
    const uint64_t scratch = 0x7000 | kPteP;
    CHECK(pt.init({&pages, Pages::get, Pages::flush}, scratch, kPteP | kPteRw) && pt.ready());
    const uint32_t empty = pt.pages();
    CHECK(empty == 3 + 1); // scratch tables of the levels below the root, and the root
    uint64_t target = 0;
    CHECK(xe::Sys{}.dma_alloc(1, &target) != nullptr);
    const uint64_t va = 0x123456789000ull, pte = target | kPteP | kPteRw;
    CHECK(pt.lookup(va) == scratch);
    CHECK(pt.map(va, pte) && pt.lookup(va) == pte && pt.pages() == empty + 3);
    CHECK(Model::ppgtt(pt.root_bus(), va + 8) == g_card.cpu(target) + 8); // the model walks the same tables
    CHECK(pt.map(va + 4096, pte + 4096) && pt.pages() == empty + 3);
    CHECK(pt.map(1ull << 46, pte) && pt.pages() == empty + 6);
    pt.unmap(va);
    CHECK(pt.lookup(va) == scratch && pt.lookup(va + 4096) == pte + 4096);
}

constexpr Dtd k1080 = {148500, 1920, 280, 88, 44, 1080, 45, 4, 5, true, true};
constexpr Dtd k720 = {74250, 1280, 370, 110, 40, 720, 30, 5, 5, true, true};
constexpr Dtd k1440 = {241500, 2560, 160, 48, 32, 1440, 41, 3, 5, true, false};

struct Gpu {
    static constexpr uint32_t kFb = 0, kW = 640, kH = 480, kPitch = kW * 4;
    static constexpr uint64_t kAperture = 32u << 20;
    Model model;
    Device d;
    uint32_t told = 0;
    static inline Gpu* self = nullptr;

    Gpu(Platform p, uint16_t device, bool video = false) : model(platform_info(p).verx10 >= 110) {
        model.gen9_wa = platform_info(p).verx10 == 90;
        self = this;
        g_card.regs.assign(g_card.regs.size(), 0);
        d.chip = {device, p, true, platform_info(p).name};
        d.info_hw = &platform_info(p);
        d.pte_base = Card::kPteBase;
        d.lrc_pages = d.info_hw->lrc_pages;
        d.video_requested = video;
        CHECK(forcewake_init(d));
        CHECK(gtt_init(d, p == Platform::kChv ? 3u << 8 : 3u << 6, 0x7b000001));
        CHECK(d.gtt_size == 4ull << 30);
        firmware_fb();
        CHECK(engines_stop(d));
        d.width = kW, d.height = kH, d.pitch = kPitch, d.fb_bytes = kPitch * kH;
        CHECK(pool_init(d, kFb, kPitch * kH, kAperture, 8ull << 30));
        aperture();
        pat_init(d);
        CHECK(ppgtt_init(d));
        if (p == Platform::kCfl) {
            for (uint64_t at = kFb; at < kFb + d.fb_bytes; at += kPage) {
                const uint64_t fw = d.mmio.rd64(d.pte_base + at / kPage * 8);
                CHECK(!(fw & kPteRw));
                CHECK(d.ppgtt.lookup(at) == pte(fw & kPteAddr, false));
            }
            // Every pool page is eligible for direct scanout, including tiled shadows.
            for (uint64_t at = kFb + d.fb_bytes; at < kFb + d.vram_bytes; at += kPage) {
                const uint64_t sys = d.mmio.rd64(d.pte_base + at / kPage * 8);
                CHECK(sys == pte(sys, false) && d.ppgtt.lookup(at) == sys);
            }
            CHECK(!(d.ppgtt.lookup(24u << 20) & kPteRw));
        }
        CHECK(blt_init(d));
        auto* rcs = gpu::make<Engine>();
        rcs->name = "rcs", rcs->cls = EngineClass::kRender, rcs->base = reg::kRcsBase, rcs->reset = reg::kGdrstRender;
        d.rcs = rcs;
        CHECK(engine_start(d, *rcs));
        fence_hooks(d), sys_hooks(d), display_hooks(d);
        d.sys_limit = 64u << 20;
        d.gpu_reset = [](FbDev*, const GpuReset&) { ++self->told; };
    }

    // The CPU's view of the pool behind the framebuffer: pool_init() takes these pages in one piece
    void aperture() {
        const uint64_t fb_end = (kPitch * kH + kPage - 1) & ~uint64_t{kPage - 1};
        uint8_t* first = Model::ggtt(d.pool + fb_end);
        CHECK(first != nullptr);
        d.aperture = reinterpret_cast<volatile uint8_t*>(reinterpret_cast<uintptr_t>(first) - fb_end);
        for (uint64_t off = fb_end; off < d.vram_bytes; off += kPage) CHECK(Model::ggtt(d.pool + off) == first + (off - fb_end));
    }

    // What the firmware left: pages in the GGTT and one plane showing them
    void firmware_fb() {
        const uint32_t n = (kPitch * kH + kPage - 1) / kPage;
        std::vector<uint64_t> bus(n);
        CHECK(d.sys.dma_alloc(n, bus.data()) != nullptr);
        // The Whiskey Lake firmware leaves bit 1 clear in its GGTT entries.
        auto fw_pte = [&](uint64_t addr) { return d.chip.platform == Platform::kCfl ? addr | kPteP : pte(addr, false); };
        for (uint32_t i = 0; i < n; ++i) d.mmio.wr64(d.pte_base + (kFb / kPage + i) * 8, fw_pte(bus[i]));
        const bool gen9 = d.gen9();
        Model::at(reg::kPlaneCtl) = reg::kPlaneEnable | (gen9 ? reg::kFmtXrgb8888Gen9 : reg::kFmtXrgb8888Gen8);
        Model::at(reg::kPlaneSurf) = kFb;
        Model::at(reg::kPlaneStride) = gen9 ? kPitch / 64 : kPitch;
        Model::at(reg::kPipeSrc) = (kW - 1) << 16 | (kH - 1);
        Model::at(reg::kHtotal) = (kW + 160 - 1) << 16 | (kW - 1), Model::at(reg::kVtotal) = (kH + 45 - 1) << 16 | (kH - 1);
        // BDW: an HDMI monitor with 720p and 1080p on DDI B, SKL: a DVI monitor on DDI C
        if (d.chip.platform == Platform::kBdw) {
            Model::at(reg::kDdiFuncCtl) = reg::kDdiFuncEnable | 1u << reg::kDdiSelectShift | reg::kDdiModeHdmi << reg::kDdiModeShift;
            model.sinks.ddc[5] = make_edid_modes({k720, k1080}, true);
        } else if (d.chip.platform == Platform::kSkl) {
            Model::at(reg::kDdiFuncCtl) = reg::kDdiFuncEnable | 2u << reg::kDdiSelectShift | reg::kDdiModeDvi << reg::kDdiModeShift;
            model.sinks.ddc[4] = make_edid(0, 0x20);
        }
        if (d.icl()) { // a panel on transcoder EDP at twice the size, the firmware scaling up
            Model::at(reg::kDdiFuncCtlEdp) = reg::kDdiFuncEnable;
            model.sinks.dp[0x64010] = dp_sink(0x14, 0x1e, 4, make_edid(0, 0x60));
            Model::at(reg::kHtotal + reg::kTransEdp) = 2 * kW - 1, Model::at(reg::kVtotal + reg::kTransEdp) = 2 * kH - 1;
        }
        Model::at(reg::kPlaneCtl + reg::kPipeStride) = reg::kPlaneEnable; // another pipe shows memory at 24 MiB
        Model::at(reg::kPlaneSurf + reg::kPipeStride) = 24u << 20;
        d.mmio.wr64(d.pte_base + (24u << 20) / kPage * 8, fw_pte(bus[0]));
        Model::at(reg::kPlaneStride + reg::kPipeStride) = gen9 ? kPitch / 64 : kPitch;
        Model::at(reg::kPipeSrc + reg::kPipeStride) = (kW - 1) << 16 | (kH - 1);
    }

    uint32_t px(uint64_t off) { uint8_t* p = Model::ggtt(d.pool + off); CHECK(p != nullptr); return p ? Model::rd32(p) : 0; }
    uint8_t byte(uint64_t off) { uint8_t* p = Model::ggtt(d.pool + off); return p ? *p : 0; }
    bool idle() {
        const uint64_t t = d.hw_fence(&d);
        for (int i = 0; i < 100000; ++i, d.sys.yield()) if (d.hw_fence_passed(&d, t)) return true; // the GT runs meanwhile
        return false;
    }
};

// Smaller sources through the pipe scaler, with the aspect kept and in one vertical blank
void test_modes(Gpu& g) {
    Device& d = g.d;
    const bool gen9 = d.gen9();
    CHECK(d.hw_set_mode != nullptr && d.hw_get_modes != nullptr);
    if (!d.hw_set_mode) return;
    g_card.step = 50;
    gpu::Vec<abi::DrmModeInfo> modes;
    d.hw_get_modes(&d, modes);
    const bool bdw = d.chip.platform == Platform::kBdw; // the EDID modes follow the firmware's
    CHECK(modes.size() == (bdw ? 3u : 1u) && modes[0].width == Gpu::kW && modes[0].height == Gpu::kH && modes[0].refresh_hz == 60);
    CHECK(!bdw || (modes[1].width == 1280 && modes[1].height == 720 && modes[1].refresh_hz == 60 && modes[2].width == 1920));
    for (const uint32_t step : {50u, 333u, 1000u, 2000u}) // at any clock rate and any point within a frame
        for (uint32_t phase = 0; phase < 16667; phase += 101) {
            g_card.step = step, g_card.now += phase, d.disp.refresh = 0;
            modes.clear();
            d.hw_get_modes(&d, modes);
            CHECK(modes.size() && modes[0].refresh_hz == 60);
        }
    g_card.step = 50;
    CHECK(!d.hw_set_mode(&d, Gpu::kW + 64, Gpu::kH, 32) && !d.hw_set_mode(&d, 320, 200, 16) && !d.hw_set_mode(&d, 32, 200, 32));
    CHECK(d.hw_set_mode(&d, 320, 200, 32));
    CHECK(d.width == 320 && d.height == 200 && d.pitch == 1280 && d.fb_bytes == 1280 * 200 && g.model.mixed == 0);
    CHECK(Model::at(reg::kPipeSrc) == (319u << 16 | 199) && Model::at(reg::kPlaneSurfLive) == d.pool);
    if (gen9) {
        // The CFL panel reports bit 5 set in PLANE_SURFLIVE on both buffers.
        g.model.live_flags = 0x20;
        static Render render{};
        d.r3d = &render;
        reject_read = true;
        CHECK(!d.hw_set_scanout(&d, d.scanout_align, true));
        CHECK(!d.shown && Model::at(reg::kPlaneSurf) == d.pool);
        reject_read = false;
        for (uint32_t off : {static_cast<uint32_t>(d.scanout_align), 0u}) {
            const auto start = g_card.now;
            const bool vsync = off != 0 || d.verx10() != 90;
            CHECK(d.hw_set_scanout(&d, off, vsync));
            CHECK(read_range.vram == off && read_range.size == d.fb_bytes);
            CHECK(Model::at(reg::kPlaneSurfLive) == ((d.pool + off) | g.model.live_flags));
            CHECK(g_card.now - start < 2 * Model::kFrameUs);
        }
        if (d.verx10() == 90) {
            const uint32_t off = d.scanout_align;
            CHECK(d.hw_queue_scanout && d.hw_scanout_pending);
            CHECK(!d.hw_scanout_pending(&d) && !d.hw_queue_scanout(&d, 1));
            CHECK(d.hw_queue_scanout(&d, off));
            CHECK(!d.shown && d.hw_scanout_pending(&d));
            CHECK(!d.hw_queue_scanout(&d, 0) && Model::at(reg::kPlaneSurf) == d.pool + off);
            g_card.now += Model::kFrameUs;
            g.model.frame();
            CHECK(!d.hw_scanout_pending(&d));
            reject_read = true; // retiring the queued flip must not resolve the image again
            CHECK(d.hw_set_scanout(&d, off, false) && d.shown == off);
            reject_read = false;
            CHECK(d.hw_queue_scanout(&d, 0) && d.hw_scanout_pending(&d));
            CHECK(d.hw_set_scanout(&d, 0, false) && !d.shown);
            CHECK(Model::at(reg::kPlaneSurfLive) == (d.pool | g.model.live_flags));
            Model::at(reg::kPlaneBufCfg) = 511u << 16;
            Model::at(reg::kPlaneWm) = reg::kSklWmEnable | 1;
            Shadow tile{};
            tile.kind = ShadowKind::kColor;
            tile.fmt = abi::PipeFmt::kB8G8R8A8Unorm;
            tile.src = {off, d.fb_bytes};
            tile.width = d.width, tile.height = d.height;
            tile.src_pitch = tile.pitch = d.pitch;
            tile.mem = pool_mem(d, 2u << 20, d.pitch * 224);
            tile.shadow_valid = true;
            CHECK(render.shadows.push(&tile));
            reject_read = true;
            CHECK(d.hw_queue_scanout(&d, off) && tile.scanout);
            CHECK(Model::at(reg::kPlaneSurf) == tile.mem.gtt && Model::at(reg::kPlaneStride) == d.pitch / 128);
            CHECK((Model::at(reg::kPlaneCtl) & reg::kPlaneTilingGen9) == reg::kPlaneYGen9);
            CHECK((Model::at(reg::kPlaneWm) & 1023) == 25);
            CHECK(d.hw_set_scanout(&d, off, false) && d.tiled_flips == 1 && tile.scanout);
            reject_read = false;
            CHECK(d.hw_queue_scanout(&d, 0) && tile.scanout);
            CHECK(d.hw_set_scanout(&d, 0, false) && !tile.scanout);
            CHECK(!(Model::at(reg::kPlaneCtl) & reg::kPlaneTilingGen9) && Model::at(reg::kPlaneStride) == d.pitch / 64);
            CHECK(Model::at(reg::kPlaneWm) == (reg::kSklWmEnable | 1));
            tile.mem.gtt += kPage; // unaligned tiles must resolve to linear
            CHECK(d.hw_queue_scanout(&d, off) && !tile.scanout && Model::at(reg::kPlaneSurf) == d.pool + off);
            CHECK(d.hw_set_scanout(&d, off, false) && d.tiled_flips == 1);
            CHECK(d.hw_set_scanout(&d, 0, false));
            tile.mem.gtt -= kPage;
            CHECK(d.hw_queue_scanout(&d, off) && tile.scanout);
            CHECK(d.hw_set_scanout(&d, 0, true) && !tile.scanout && !d.live_tile && !d.armed_tile);
            CHECK(Model::at(reg::kPlaneSurfLive) == (d.pool | g.model.live_flags));
            Model::at(reg::kPlaneBufCfg) = 10u << 16; // insufficient display buffer
            CHECK(d.hw_queue_scanout(&d, off) && !tile.scanout);
            CHECK(d.hw_set_scanout(&d, off, false) && d.hw_set_scanout(&d, 0, false));
            render.shadows.pop();
        }
        d.r3d = nullptr;
        g.model.live_flags = 0;
    }
    const uint32_t ctl = Model::at(gen9 ? reg::kPsCtrl : reg::kPfCtl), pos = Model::at(gen9 ? reg::kPsWinPos : reg::kPfWinPos);
    const uint32_t size = Model::at(gen9 ? reg::kPsWinSize : reg::kPfWinSize);
    const uint32_t k = d.icl() ? 2 : 1;
    CHECK(d.disp.trans == (d.icl() ? reg::kTransEdp : 0u) && d.disp.active_w == k * Gpu::kW);
    CHECK(ctl == reg::kScalerEnable && pos == 40 * k && size == (640u * k << 16 | 400 * k)); // 16:10 on 4:3
    CHECK(Model::at(reg::kPlaneStride) == (gen9 ? 1280u / 64 : 1280u));
    CHECK(!gen9 || Model::at(reg::kPlaneSize) == (199u << 16 | 319));
    CHECK(d.hw_fill_rect(&d, 0, d.width, 310, 190, 10, 10, 0x77) && g.idle() && g.px((199 * 320 + 319) * 4) == 0x77);
    CHECK(d.hw_set_mode(&d, Gpu::kW, Gpu::kH, 32));
    CHECK((Model::at(gen9 ? reg::kPsCtrl : reg::kPfCtl) == 0) == (k == 1)); // the panel still scales the firmware size
    CHECK(Model::at(gen9 ? reg::kPsWinSize : reg::kPfWinSize) == (k == 1 ? 0 : 1280u << 16 | 960));
    CHECK(d.pitch == Gpu::kPitch && g.px((10 * Gpu::kW + 10) * 4) == 0 && g.model.mixed == 0); // cleared
    if (bdw) { // BDW sets the sink's 720p timing, the plane comes back unscaled
        CHECK(d.hw_set_mode(&d, 1280, 720, 32) && d.width == 1280 && d.pitch == 5120 && d.disp.timing.clock == 74250);
        CHECK(Model::at(reg::kPipeSrc) == (1279u << 16 | 719) && Model::at(reg::kHtotal) == (1649u << 16 | 1279) && Model::at(reg::kPfCtl) == 0);
        CHECK(Model::at(reg::kPlaneCtl) == (reg::kPlaneEnable | reg::kFmtXrgb8888Gen8) && Model::at(reg::kPlaneSurfLive) == d.pool);
        CHECK(Model::at(reg::kPlaneStride) == 5120 && (Model::at(reg::kPipeConf) & reg::kTransEnable));
        CHECK(d.hw_set_mode(&d, Gpu::kW, Gpu::kH, 32) && Model::at(reg::kPfCtl) == reg::kScalerEnable && d.disp.timing.clock == 74250);
    }
    g_card.step = 0;
}

// The blitter between linear rows and Y tiles (BCS_SWCTRL), as the shared render code uses it
void test_blt_tiled(Gpu& g) {
    Device& d = g.d;
    CHECK(d.blt_tiled); // the self-test passed
    constexpr uint64_t kT = 4096 * 600, kL = 4096 * 620, kM = 4096 * 640, kS = 4096 * 700, kS2 = 4096 * 720;
    constexpr uint32_t kTp = 512, kTh = 64, kLp = 768, kMp = 836, kRows = 48;
    const auto set = [&](uint64_t off, uint8_t v) { uint8_t* p = Model::ggtt(d.pool + off); CHECK(p != nullptr); if (p) *p = v; };
    const auto pat = [](uint64_t i) { return static_cast<uint8_t>(i * 13 + i / 251 * 7 + 3); };
    const auto tbyte = [&](uint32_t x, uint32_t y) { return g.byte(kT + Model::tile_y(kTp, x, y)); };
    const auto snap = [&] {
        std::vector<uint8_t> s(kTp * kTh);
        for (uint32_t y = 0; y < kTh; ++y) for (uint32_t x = 0; x < kTp; ++x) s[y * kTp + x] = tbyte(x, y);
        return s;
    };
    const BltSurf t{d.pool + kT, kTp, true}, l{d.pool + kL, kLp}, m{d.pool + kM, kMp};
    for (uint32_t i = 0; i < kLp * kRows; ++i) set(kL + i, pat(i));

    // to the tiles and back at odd positions, across tile columns and rows; elements of 3 bytes go as bytes
    for (const uint32_t b : {16u, 1u, 3u, 8u, 2u}) {
        const uint32_t w = 336 / b;
        for (uint32_t i = 0; i < kTp * kTh; ++i) set(kT + i, 0x55);
        for (uint32_t i = 0; i < kMp * kRows; ++i) set(kM + i, 0x66);
        CHECK(blt_copy(d, b, t, 5, 7, l, 1, 2, w, 40) && blt_copy(d, b, m, 3, 1, t, 5, 7, w, 40) && g.idle());
        uint32_t bad = 0;
        for (uint32_t y = 0; y < kTh; ++y)
            for (uint32_t x = 0; x < kTp; ++x) {
                const bool in = x >= 5 * b && x < 5 * b + 336 && y >= 7 && y < 47;
                bad += tbyte(x, y) != (in ? pat((y - 5) * kLp + x - 4 * b) : 0x55);
            }
        for (uint32_t y = 0; y < kRows; ++y)
            for (uint32_t x = 0; x < kMp; ++x) {
                const bool in = x >= 3 * b && x < 3 * b + 336 && y >= 1 && y < 41;
                bad += g.byte(kM + y * kMp + x) != (in ? pat((y + 1) * kLp + x - 2 * b) : 0x66);
            }
        if (bad) printf("tiled copy, %u bytes: %u wrong\n", b, bad);
        CHECK(bad == 0);
    }
    // from the third tile column and second tile row on, where the base moves by whole tiles
    for (uint32_t i = 0; i < kMp * kRows; ++i) set(kM + i, 0x66);
    std::vector<uint8_t> before = snap();
    CHECK(blt_copy(d, 4, t, 70, 33, l, 1, 2, 40, 20) && blt_copy(d, 4, m, 3, 1, t, 70, 33, 40, 20) && g.idle());
    std::vector<uint8_t> after = snap();
    uint32_t bad = 0;
    for (uint32_t y = 0; y < kTh; ++y)
        for (uint32_t x = 0; x < kTp; ++x) {
            const bool in = x >= 280 && x < 440 && y >= 33 && y < 53;
            bad += after[y * kTp + x] != (in ? pat((y - 31) * kLp + x - 276) : before[y * kTp + x]);
        }
    for (uint32_t y = 0; y < kRows; ++y)
        for (uint32_t x = 0; x < kMp; ++x) {
            const bool in = x >= 12 && x < 172 && y >= 1 && y < 21;
            bad += g.byte(kM + y * kMp + x) != (in ? pat((y + 1) * kLp + x - 8) : 0x66);
        }
    CHECK(bad == 0);
    CHECK(g.model.eng[1].swctrl == 0); // linear blits find the Y tile bits off

    // a fill of tiles; 8-byte ones have no colour
    before = snap();
    CHECK(blt_fill(d, 2, t, 9, 30, 70, 5, 0x1234beef) && g.idle());
    CHECK(!blt_fill(d, 8, t, 0, 0, 1, 1, 0));
    after = snap();
    bad = 0;
    for (uint32_t y = 0; y < kTh; ++y)
        for (uint32_t x = 0; x < kTp; ++x) {
            const bool in = x >= 18 && x < 158 && y >= 30 && y < 35;
            bad += after[y * kTp + x] != (in ? (x % 2 ? 0xbe : 0xef) : before[y * kTp + x]);
        }
    CHECK(bad == 0);

    // overlaps: rows of tiles in bands down and up, refused within the same rows, between unlike surfaces, and for
    // linear pitches of partial cache lines
    struct Move { uint32_t b, sx, sy, dx, dy, w, h; };
    for (const Move& v : {Move{4, 4, 9, 6, 12, 20, 30}, Move{16, 2, 7, 1, 2, 10, 20}, Move{1, 100, 3, 3, 4, 300, 50}}) {
        before = snap();
        CHECK(blt_copy(d, v.b, t, v.dx, v.dy, t, v.sx, v.sy, v.w, v.h) && g.idle());
        after = snap();
        bad = 0;
        for (uint32_t y = 0; y < kTh; ++y)
            for (uint32_t x = 0; x < kTp; ++x) {
                const bool in = x >= v.dx * v.b && x < (v.dx + v.w) * v.b && y >= v.dy && y < v.dy + v.h;
                bad += after[y * kTp + x] != (in ? before[(y - v.dy + v.sy) * kTp + x - v.dx * v.b + v.sx * v.b] : before[y * kTp + x]);
            }
        if (bad) printf("overlapping tiled copy, %u bytes: %u wrong\n", v.b, bad);
        CHECK(bad == 0);
    }
    const uint32_t blits = g.model.eng[1].blits;
    CHECK(!blt_copy(d, 4, t, 10, 4, t, 12, 4, 8, 3));
    CHECK(!blt_copy(d, 4, m, 5, 2, m, 2, 1, 10, 4));
    CHECK(!blt_copy(d, 4, {t.addr, kTp}, 0, 0, t, 0, 0, 4, 4));
    CHECK(!blt_copy(d, 4, {t.addr + 64, kTp, true}, 0, 0, l, 0, 0, 4, 4)); // tiled bases are whole pages
    CHECK(g.model.eng[1].blits == blits);

    // linear copies of the pool: rows of the blitter, or the CPU for unaligned ones
    for (uint32_t i = 0; i < 70004; ++i) set(kS + i, pat(i)), set(kS2 + i, 0);
    CHECK(blt_copy_linear(d, kS2, kS, 70000) && g.idle() && g.model.eng[1].blits > blits);
    bad = 0;
    for (uint32_t i = 0; i < 70004; ++i) bad += g.byte(kS2 + i) != (i < 70000 ? pat(i) : 0);
    CHECK(bad == 0);
    CHECK(blt_copy_linear(d, kS2 + 1, kS + 2, 1001));
    bad = 0;
    for (uint32_t i = 0; i < 1001; ++i) bad += g.byte(kS2 + 1 + i) != pat(i + 2);
    CHECK(bad == 0 && !blt_copy_linear(d, d.vram_bytes - 8, kS, 16));

    // blits of 16-byte texels from linear rows into tiles; none scaled or from X tiles
    gpu::pipe::Surface ss, ds;
    ss.fmt = ds.fmt = abi::PipeFmt::kR32G32B32A32Float;
    ss.mem = {kL, uint64_t{kLp} * kRows}, ss.pitch = kLp, ss.width = kLp / 16, ss.height = kRows;
    ds.mem = {kT, uint64_t{kTp} * kTh}, ds.pitch = kTp, ds.width = kTp / 16, ds.height = kTh, ds.tiling = kTilesY;
    before = snap();
    CHECK(blt_blit(d, ds, {4, 30, 10, 12}, ss, {2, 3, 10, 12}) && g.idle());
    after = snap();
    bad = 0;
    for (uint32_t y = 0; y < kTh; ++y)
        for (uint32_t x = 0; x < kTp; ++x) {
            const bool in = x >= 64 && x < 224 && y >= 30 && y < 42;
            bad += after[y * kTp + x] != (in ? pat((y - 27) * kLp + x - 32) : before[y * kTp + x]);
        }
    CHECK(bad == 0);
    CHECK(!blt_blit(d, ds, {4, 30, 10, 12}, ss, {2, 3, 10, 11}));
    ds.tiling = kTilesX;
    CHECK(!blt_blit(d, ds, {4, 30, 10, 12}, ss, {2, 3, 10, 12}));
    ds.tiling = kTilesY, ds.mem.size = uint64_t{kTp} * 32; // the rectangle leaves the BO
    CHECK(!blt_blit(d, ds, {4, 30, 10, 12}, ss, {2, 3, 10, 12}));
    CHECK(g.model.eng[1].swctrl == 0);
}

void test_vcs() {
    Gpu g(Platform::kKbl, 0x5916, true);
    Device& d = g.d;
    CHECK(Model::at(0x0d88) & 1);
    CHECK(vcs_start(d));
    if (!d.vcs || !d.vcs->ok) return;
    Mem batch;
    CHECK(sysmem_alloc(d, batch, kPage));
    if (!batch) return;
    Model::wr32(batch.cpu, reg::kMiBatchEnd);
    d.sleep();
    CHECK(!(Model::at(0x0d88) & 1));
    uint32_t fence = 0;
    g.model.defer = true;
    // Decode without a render submission must raise the GT clock on its own.
    Model::at(reg::kRpStateCap) = 0x60617;
    Model::at(reg::kRpnswreq) = 6u << 23;
    CHECK(!vcs_submit(d, batch.gtt + 4, fence));
    CHECK(Model::at(reg::kRpnswreq) == (6u << 23));
    CHECK(vcs_submit(d, batch.gtt, fence));
    CHECK(Model::at(reg::kRpnswreq) == (69u << 23));
    CHECK((Model::at(0x0d88) & 1) && vcs_poll(d, fence) == abi::kErrAgain);
    g.model.run_queued();
    CHECK(vcs_poll(d, fence) == 0 && g.model.eng[2].submits == 2);

    d.sleep();
    CHECK(Model::at(reg::kRpnswreq) == (6u << 23));

    // A stalled decoder must not complete its outstanding fence or reset the copy and render queues.
    g.model.eng[2].hung = true;
    g_card.step = 2000;
    CHECK(vcs_submit(d, batch.gtt, fence));
    CHECK(!engine_idle(*d.vcs) && vcs_poll(d, fence) == abi::kErrIo);
    CHECK(!d.hw_lost && !g.told && d.rcs->ok && d.bcs->ok && d.vcs->resets == 1);
    g_card.step = 0;
    CHECK(engines_stop(d));
    d.sleep();
}

void test_gpu(Platform p, uint16_t device) {
    const uint32_t errors = g_card.errors;
    Gpu g(p, device);
    Device& d = g.d;
    const bool chv = p == Platform::kChv;
    CHECK(chv || (d.disp.pipe == 0 && d.disp.width == Gpu::kW && d.disp.stride == Gpu::kPitch));
    CHECK(d.vram_bytes > Gpu::kPitch * Gpu::kH && d.vram_bytes <= 24u << 20); // ends where the other plane reads
    CHECK(d.bcs->ok && d.rcs->ok);
    if (!d.bcs->ok || !d.rcs->ok) return;

    Model::at(reg::kRpStateCap) = 0x60617;
    Model::at(reg::kRpnswreq) = 6u << 23;
    d.request_render_clock();
    d.request_render_clock(); // a second submit must preserve the original request
    const bool core9 = p == Platform::kCfl || p == Platform::kSkl;
    CHECK(Model::at(reg::kRpnswreq) == ((core9 ? 69u : 6u) << 23));
    d.sleep();
    CHECK(Model::at(reg::kRpnswreq) == (6u << 23));
    Model::at(reg::kRpStateCap) = 0xffffffff;
    d.request_render_clock();
    CHECK(Model::at(reg::kRpnswreq) == (6u << 23));
    CHECK(d.wake());

    // the EDID of the sink on the transcoder's port; over AUX A for the ICL panel
    const auto& want = p == Platform::kBdw ? g.model.sinks.ddc[5] : g.model.sinks.ddc[4];
    if (p == Platform::kBdw || p == Platform::kSkl) {
        CHECK(d.disp.port == (p == Platform::kBdw ? 1u : 2u) && d.edid_len == want.size() && want.size() == (p == Platform::kBdw ? 256u : 128u));
        CHECK(d.edid_data && memcmp(d.edid_data, want.data(), want.size()) == 0 && g.model.sinks.reads == want.size() / 128);
    } else if (p == Platform::kIcl) {
        const auto& panel = g.model.sinks.dp[0x64010].edid;
        CHECK(d.disp.port == 0 && d.disp.aux.ctl == 0x64010 && d.disp.dpcd[0] == 0x14 && (d.disp.dpcd[2] & 0x1f) == 4);
        CHECK(g.model.sinks.aux_send == reg::kAuxSendGen9 && d.edid_len == 128 && memcmp(d.edid_data, panel.data(), 128) == 0);
    } else {
        CHECK(d.edid_len == 0 && d.edid_data == nullptr && g.model.sinks.reads == 0);
    }

    // fills and copies of the screen
    CHECK(d.hw_fill_rect(&d, 0, Gpu::kW, 10, 20, 30, 5, 0x123456));
    CHECK(g.idle());
    CHECK(g.px((20 * Gpu::kW + 10) * 4) == 0x123456 && g.px((24 * Gpu::kW + 39) * 4) == 0x123456);
    CHECK(g.px((25 * Gpu::kW + 10) * 4) == 0 && g.px((20 * Gpu::kW + 40) * 4) == 0);
    CHECK(d.hw_blit_2d(&d, 0, 0, Gpu::kW, 12, 22, 10, 20, 30, 5)); // overlapping, down and right
    CHECK(g.idle());
    CHECK(g.px((22 * Gpu::kW + 12) * 4) == 0x123456 && g.px((26 * Gpu::kW + 41) * 4) == 0x123456 && g.px((21 * Gpu::kW + 12) * 4) == 0x123456);
    CHECK(g.px((27 * Gpu::kW + 12) * 4) == 0);

    // 1-byte pixels at an offset that is no multiple of 64
    const Area a{4096 * 300 + 13, 1000, 3, 2};
    CHECK(d.hw_fill_area(&d, a, 7, 3, 1, 0xab));
    CHECK(g.idle());
    CHECK(g.byte(a.off + 2 * 1000 + 3) == 0xab && g.byte(a.off + 4 * 1000 + 9) == 0xab && g.byte(a.off + 2 * 1000 + 10) == 0);
    const Area b{4096 * 400 + 1, 1000, 0, 0};
    CHECK(d.hw_copy_area(&d, b, a, 12, 6, 1));
    CHECK(g.idle());
    CHECK(g.byte(b.off) == 0xab && g.byte(b.off + 2 * 1000 + 6) == 0xab && g.byte(b.off + 7) == 0);

    test_blt_tiled(g);

    // text
    const uint8_t glyph[] = {0x80, 0x01, 0xff, 0x3c, 0x00, 0x81}; // 10 pixels wide, 3 rows
    CHECK(d.hw_blit_mono1bpp(&d, 0, Gpu::kW, 100, 100, 10, 3, 0xffffff, 0x000001, glyph, sizeof(glyph)));
    CHECK(g.idle());
    const auto at = [&](uint32_t x, uint32_t y) { return g.px(((100 + y) * Gpu::kW + 100 + x) * 4); };
    CHECK(at(0, 0) == 0xffffff && at(1, 0) == 1 && at(9, 0) == 1 && at(7, 0) == 1);
    CHECK(at(0, 1) == 0xffffff && at(7, 1) == 0xffffff && at(8, 1) == 1 && at(9, 1) == 1);
    CHECK(at(8, 2) == 0xffffff && at(0, 2) == 1 && at(9, 2) == 1);

    // a batch on the render engine writes through the PPGTT
    Mem batch, out;
    CHECK(sysmem_alloc(d, batch, kPage) && sysmem_alloc(d, out, kPage));
    const uint32_t cmds[] = {reg::kPipeControl, reg::kPcCsStall | reg::kPcWriteImm, static_cast<uint32_t>(out.gtt) + 8, 0, 0xc0ffee, 0, kMiBatchEnd, 0};
    for (uint32_t i = 0; i < 8; ++i) Model::wr32(batch.cpu + 4 * i, cmds[i]);
    if (!d.info_hw->llc) cache_flush(batch.cpu, sizeof(cmds));
    CHECK(request_batch(*d.rcs, batch.gtt) && engine_idle(*d.rcs));
    if (!d.info_hw->llc) cache_flush(out.cpu, 64);
    CHECK(Model::rd32(out.cpu + 8) == 0xc0ffee);

    if (d.verx10() == 90) {
        // Queue two batches while the render context is active, then report idle.
        auto& rcs = g.model.eng[0];
        const auto before = rcs.submits;
        g.model.csb(rcs, reg::kCsIdleToActive, d.rcs->ctx_id);
        CHECK(request_batch(*d.rcs, batch.gtt) && request_batch(*d.rcs, batch.gtt));
        CHECK(rcs.submits == before && d.rcs->submitted != d.rcs->tail);
        g.model.csb(rcs, reg::kCsActiveToIdle | reg::kCsComplete, d.rcs->ctx_id);
        CHECK(engine_idle(*d.rcs) && rcs.submits == before + 1);
        CHECK(seqno_done(*d.rcs) == d.rcs->seqno);
    }

    // system memory for BOs, only in the PPGTT
    if (d.hw_sys_take) {
        uint64_t off = 0;
        uint8_t* cpu = nullptr;
        CHECK(d.hw_sys_take(&d, 3 * kPage, off, cpu) && off > d.vram_bytes && d.pool + off >= 1ull << 32);
        const Area s{off, 1024, 0, 0};
        CHECK(d.hw_fill_area(&d, s, 255, 12, 4, 0x77));
        CHECK(g.idle());
        CHECK(Model::rd32(cpu) == 0x77 && Model::rd32(cpu + 11 * 1024 + 254 * 4) == 0x77 && Model::rd32(cpu + 11 * 1024 + 255 * 4) == 0);
        d.hw_sys_give(&d, off);
        CHECK(d.sys_used == 0 && d.sys_maps.size() == 0);
    } else {
        CHECK(!d.info_hw->llc);
    }

    // submissions wait until the engine took the last one
    g.model.defer = true;
    for (uint32_t i = 0; i < 8; ++i) CHECK(d.hw_fill_rect(&d, 0, Gpu::kW, i, 200, 1, 1, 0x100 + i));
    CHECK(g.idle());
    CHECK(g.px((200 * Gpu::kW + 7) * 4) == 0x107);
    g.model.defer = false;

    // a lock-up of the copy engine, found by the hang check, and the engine back after a reset
    g_card.step = 2000;
    g.model.eng[1].hung = true;
    CHECK(d.hw_fill_rect(&d, 0, Gpu::kW, 0, 300, 4, 4, 0xdead));
    (void)engine_idle(*d.bcs);
    CHECK(d.bcs->resets == 1 && g.told == 1 && d.bcs->ok && g.model.resets >= 1);
    g_card.step = 0;
    CHECK(d.hw_fill_rect(&d, 0, Gpu::kW, 0, 310, 4, 4, 0xbeef));
    CHECK(g.idle() && g.px((310 * Gpu::kW) * 4) == 0xbeef);
    CHECK(g.model.eng[1].inhibited >= 2); // the first context and the one after the reset

    // flips within the pool
    g_card.step = 50; // the plane latches on the next frame even at interval zero
    if (chv) CHECK(!d.hw_set_scanout && !d.hw_set_mode);
    else CHECK(d.hw_set_scanout(&d, static_cast<uint32_t>(d.scanout_align), false) && Model::at(reg::kPlaneSurf) == d.pool + d.scanout_align);
    CHECK(chv || !d.hw_set_scanout(&d, 4096 * 3, false) || !d.gen9());

    if (!chv) test_modes(g);

    printf("%s: %u commands, %u submissions, %u errors\n", d.chip.name, g.model.eng[0].commands + g.model.eng[1].commands,
           g.model.eng[0].submits + g.model.eng[1].submits, g_card.errors - errors);
}

} // namespace

// DP detection over each kind of AUX channel; `setup` adds the sink and the clocks
struct DpCase {
    const char* name;
    Platform p;
    uint16_t device;
    uint32_t port, ctl, send; // expected channel and send bits, ctl 0 for no sink
    void (*setup)(Model&);
};

void test_dp() {
    static const DpCase kCases[] = {
        {"bdw DDI B, PCH AUX from the LPT-H raw clock", Platform::kBdw, 0x1616, 1, 0xe4110, 3u << 26 | 3u << 16 | 63,
         [](Model& m) { Model::at(reg::kRawclkFreq) = 125, m.sinks.dp[0xe4110] = dp_sink(0x12, 0x14, 4, make_edid(1, 0x40)); }},
        {"bdw DDI B, LPT-H retry at divider 72", Platform::kBdw, 0x1616, 1, 0xe4110, 3u << 26 | 3u << 16 | 72, [](Model& m) {
             Model::at(reg::kRawclkFreq) = 125, m.sinks.dp[0xe4110] = dp_sink(0x12, 0x14, 4, make_edid(0, 0x41));
             m.sinks.dp[0xe4110].need_div = 72;
         }},
        {"bdw DDI C, firmware divider without RAWCLK_FREQ", Platform::kBdw, 0x1616, 2, 0xe4210, 3u << 26 | 3u << 16 | 12, [](Model& m) {
             m.sinks.aux[0xe4210] = 0x3000c, m.sinks.dp[0xe4210] = dp_sink(0x11, 0x0a, 2, make_edid(0, 0x42));
         }},
        {"bdw DDI A, CPU AUX from the 540 MHz cdclk", Platform::kBdw, 0x1616, 0, 0x64010, 3u << 26 | 3u << 16 | 270,
         [](Model& m) { Model::at(intel::ddi::kLcpllCtl) = 1u << 26, m.sinks.dp[0x64010] = dp_sink(0x14, 0x14, 4, make_edid(0, 0x43)); }},
        {"skl DDI D, sync pulses", Platform::kSkl, 0x1912, 3, 0x64310, reg::kAuxSendGen9,
         [](Model& m) { m.sinks.dp[0x64310] = dp_sink(0x12, 0x14, 4, make_edid(2, 0x44)); }},
        {"icl DDI E over Thunderbolt IO", Platform::kIcl, 0x8a52, 4, 0x64410, reg::kAuxSendGen9 | reg::kAuxIoTbt, [](Model& m) {
             m.sinks.aux[0x64410] = reg::kAuxIoTbt, m.sinks.dp[0x64410] = dp_sink(0x12, 0x14, 2, make_edid(0, 0x45));
         }},
        {"bdw DDI D, nothing connected", Platform::kBdw, 0x1616, 3, 0, 0, [](Model&) { Model::at(reg::kRawclkFreq) = 24; }},
    };
    for (const DpCase& c : kCases) {
        const uint32_t errors = g_card.errors;
        g_card.regs.assign(g_card.regs.size(), 0);
        Model m(platform_info(c.p).verx10 >= 110);
        Device d;
        d.chip = {c.device, c.p, true, platform_info(c.p).name};
        d.info_hw = &platform_info(c.p);
        c.setup(m);
        d.disp.port = c.port, d.disp.mode = reg::kDdiModeDpSst;
        g_card.step = 10;
        display_dp(d);
        g_card.step = 0;
        if (!c.ctl) {
            CHECK(d.disp.aux.ctl == 0 && d.edid_len == 0 && m.sinks.aux_xfers > 0);
        } else {
            const DpSink& s = m.sinks.dp[c.ctl];
            CHECK(d.disp.aux.ctl == c.ctl && d.disp.aux.send == c.send && m.sinks.aux_send == c.send);
            CHECK(d.disp.dpcd[0] == s.dpcd.at(0) && d.disp.dpcd[1] == s.dpcd.at(1) && d.disp.dpcd[2] == s.dpcd.at(2));
            CHECK(d.edid_len == s.edid.size() && d.edid_data && memcmp(d.edid_data, s.edid.data(), s.edid.size()) == 0);
        }
        if (g_card.errors != errors) printf("dp: %s failed\n", c.name);
    }
}

// BDW DDI B training against a sink that asks for swing 3: the port drives swing 2 at most and reports it reached
void test_dp_train() {
    const uint32_t errors = g_card.errors;
    g_card.regs.assign(g_card.regs.size(), 0);
    Model m(false);
    Device d;
    d.chip = {0x1616, Platform::kBdw, true, platform_info(Platform::kBdw).name};
    d.info_hw = &platform_info(Platform::kBdw);
    DpSink& s = m.sinks.dp[0xe4110] = dp_sink(0x12, 0x14, 4, make_edid(0, 0x46));
    s.want_vs = 3;
    intel::DpLink l;
    l.rate = 270000, l.lanes = 4, l.enhanced = true;
    intel::ddi::DpPort<Device> port{d, 1};
    g_card.step = 10;
    const bool ok = intel::dp_link_train(d, intel::AuxCh{0xe4110, intel::ddi::aux_send(125000)}, l, port);
    g_card.step = 0;
    CHECK(ok && s.trained && s.lane_sets.size() >= 2 && s.lane_sets[0] == 0);
    for (size_t i = 1; i < s.lane_sets.size(); ++i) CHECK(s.lane_sets[i] == (2 | intel::dp::kMaxSwingReached));
    CHECK(l.vswing[0] == 2 && l.preemph[0] == 0 && port.entry == 7);
    CHECK((Model::at(intel::ddi::buf_ctl(1)) >> intel::ddi::kBufTransShift & 0xf) == 7);
    CHECK((Model::at(intel::ddi::dp_tp_ctl(1)) & intel::ddi::kTpPatMask) == intel::ddi::kTpNormal);
    if (g_card.errors != errors) printf("dp: training at the swing limit failed\n");
}

// BDW watermarks: the PRM's method examples (vol 11 p.184) at 108 MHz, htotal 1350 (12.5 us lines), 640 wide
void test_wm() {
    modes::ModeTiming m;
    m.clock = 108000, m.htotal = 1350, m.hdisplay = 640;
    const uint64_t lat = uint64_t{75} << 56 | 44u << 4 | 50u << 12 | 60u << 20; // 7.5, 22, 25, 30 us
    BdwWm w;
    CHECK(bdw_watermarks(lat | uint64_t{80} << 32, m, 450000, true, w) && w.pipe == 53u << 16 && w.linetime == (24u << 16 | 100));
    CHECK(w.lp[0] == (reg::kWmLpEnable | 2u << 24 | 82u << 8) && w.lp[1] == (reg::kWmLpEnable | 6u << 24 | 122u << 8));
    CHECK(w.lp[2] == (reg::kWmLpEnable | 8u << 24 | 162u << 8));
    // level 4 unusable: WM_LP2 and 3 take levels 2 and 3
    CHECK(bdw_watermarks(lat, m, 450000, true, w) && w.lp[1] == (reg::kWmLpEnable | 4u << 24 | 122u << 8));
    CHECK(w.lp[2] == (reg::kWmLpEnable | 6u << 24 | 122u << 8));
    CHECK(bdw_watermarks(lat, m, 450000, false, w) && w.pipe == 53u << 16 && !w.lp[0] && !w.lp[1] && !w.lp[2]);
    m.clock = 600000; // 7.5 us at 600 MHz exceeds the WM_PIPE maximum of 255
    CHECK(!bdw_watermarks(lat, m, 675000, true, w));
}


// What the firmware left on BDW: pipe A on DDI `port`, the transcoder and the port running
struct BdwFw {
    Model m{false};
    Device d;
    BdwFw(uint32_t port, uint32_t mode, std::vector<uint8_t> edid) {
        g_card.regs.assign(g_card.regs.size(), 0);
        d.chip = {0x1616, Platform::kBdw, true, platform_info(Platform::kBdw).name};
        d.info_hw = &platform_info(Platform::kBdw);
        Model::at(reg::kPlaneCtl) = reg::kPlaneEnable | reg::kFmtXrgb8888Gen8;
        Model::at(reg::kDdiFuncCtl) = reg::kDdiFuncEnable | port << reg::kDdiSelectShift | mode << reg::kDdiModeShift;
        Model::at(reg::kPipeConf) = reg::kTransEnable | reg::kTransState;
        Model::at(intel::ddi::port_clk_sel(port)) = mode == reg::kDdiModeDpSst ? intel::ddi::kClkLcpll1350 : intel::ddi::kClkWrpll1;
        if (mode != reg::kDdiModeDpSst) Model::at(intel::ddi::kWrpllCtl[0]) = 1u << 31;
        Model::at(intel::ddi::buf_ctl(port)) = intel::ddi::kBufEnable | 1u << 16; // port reversal
        Model::at(reg::kSskpd) = 20u << 4 | 40u << 12 | 60u << 20, Model::at(reg::kSskpd + 4) = 20u << 24 | 80;
        d.disp.port = port, d.disp.mode = mode, d.disp.edid.clear();
        for (uint8_t b : edid) (void)d.disp.edid.push(b);
        CHECK(modes::edid_parse(d.disp.edid.data(), d.disp.edid.size(), d.disp.info));
        m.logging = true;
    }
    // index of the first logged write of v & mask to r, or the log size
    size_t at(uint32_t r, uint32_t mask, uint32_t v, size_t from = 0) const {
        for (size_t i = from; i < m.log.size(); ++i)
            if (m.log[i].first == r && (m.log[i].second & mask) == v) return i;
        return m.log.size();
    }
};

modes::ModeTiming timing(const Dtd& t) {
    modes::ModeTiming m;
    m.clock = t.khz, m.hdisplay = t.ha, m.hsync_start = t.ha + t.hso, m.hsync_end = t.ha + t.hso + t.hsw, m.htotal = t.ha + t.hb;
    m.vdisplay = t.va, m.vsync_start = t.va + t.vso, m.vsync_end = t.va + t.vso + t.vsw, m.vtotal = t.va + t.vb;
    m.flags = (t.hpos ? modes::kModePHSync : modes::kModeNHSync) | (t.vpos ? modes::kModePVSync : modes::kModeNVSync);
    return m;
}

// Timings, watermarks and the PRM's disable and enable order (vol 11 p.102-107)
void check_pipe(BdwFw& f, const modes::ModeTiming& t) {
    namespace ddi = intel::ddi;
    CHECK(Model::at(reg::kPipeSrc) == (uint32_t(t.hdisplay - 1) << 16 | (t.vdisplay - 1)));
    CHECK(Model::at(reg::kHtotal) == (uint32_t(t.htotal - 1) << 16 | (t.hdisplay - 1)) && Model::at(reg::kHblank) == Model::at(reg::kHtotal));
    CHECK(Model::at(reg::kHsync) == (uint32_t(t.hsync_end - 1) << 16 | (t.hsync_start - 1)));
    CHECK(Model::at(reg::kVtotal) == (uint32_t(t.vtotal - 1) << 16 | (t.vdisplay - 1)) && Model::at(reg::kVblank) == Model::at(reg::kVtotal));
    CHECK(Model::at(reg::kVsync) == (uint32_t(t.vsync_end - 1) << 16 | (t.vsync_start - 1)));
    CHECK((Model::at(reg::kPipeConf) & (reg::kTransEnable | reg::kTransState)) == (reg::kTransEnable | reg::kTransState));
    CHECK(Model::at(ddi::trans_clk_sel(0)) == ddi::trans_clk(f.d.disp.port));
    BdwWm wm;
    CHECK(bdw_watermarks(Model::at(reg::kSskpd) | uint64_t{Model::at(reg::kSskpd + 4)} << 32, t, 450000, true, wm));
    CHECK(Model::at(reg::kWmPipe) == wm.pipe && Model::at(reg::kWmLinetime) == wm.linetime && wm.lp[0]);
    for (uint32_t i = 0; i < 3; ++i) CHECK(Model::at(reg::kWmLp1 + i * 4) == wm.lp[i]);
    const size_t lp_off = f.at(reg::kWmLp1, ~0u, 0), plane_off = f.at(reg::kPlaneCtl, ~0u, 0);
    CHECK(Model::at(reg::kPwrWellCtl2) & reg::kPwrWellState);
    const size_t trans_off = f.at(reg::kPipeConf, reg::kTransEnable, 0), func_off = f.at(reg::kDdiFuncCtl, ~0u, 0);
    const size_t buf_off = f.at(ddi::buf_ctl(f.d.disp.port), ddi::kBufEnable, 0);
    const size_t clk_off = f.at(ddi::port_clk_sel(f.d.disp.port), ~0u, ddi::kClkNone);
    CHECK(lp_off < plane_off && plane_off < trans_off && trans_off < func_off && func_off < buf_off && buf_off < clk_off);
    const size_t trans_on = f.at(reg::kPipeConf, reg::kTransEnable, reg::kTransEnable);
    CHECK(clk_off < trans_on && trans_on < f.m.log.size() && f.at(reg::kWmLp1, reg::kWmLpEnable, reg::kWmLpEnable) > trans_on);
    CHECK(f.at(reg::kWmLinetime, ~0u, wm.linetime) < f.at(reg::kWmLp1, reg::kWmLpEnable, reg::kWmLpEnable));
    CHECK(f.d.disp.timing.clock == t.clock && f.d.disp.active_w == t.hdisplay && f.d.disp.max_h == t.vdisplay);
}

// HDMI on DDI B and DVI on DDI C: the WRPLL, then the transcoder, then the port with HDMI entry 9
void test_modeset_tmds(bool hdmi) {
    namespace ddi = intel::ddi;
    const uint32_t errors = g_card.errors, port = hdmi ? 1 : 2;
    BdwFw f(port, hdmi ? reg::kDdiModeHdmi : reg::kDdiModeDvi, make_edid_modes({k1080, k720, k1440}, hdmi));
    CHECK(f.d.disp.info.hdmi == hdmi && ddi_max_clock(f.d) == (hdmi ? 300000u : 165000u));
    g_card.step = 10;
    const bool big = ddi_modeset(f.d, timing(k1440)); // 241.5 MHz: HDMI only
    CHECK(big == hdmi);
    f.m.log.clear();
    const modes::ModeTiming t = timing(k1080);
    CHECK(ddi_modeset(f.d, t));
    g_card.step = 0;
    check_pipe(f, t);
    intel::Wrpll w;
    CHECK(intel::wrpll(148500000, w) && Model::at(ddi::kWrpllCtl[0]) == w.ctl && Model::at(ddi::port_clk_sel(port)) == ddi::kClkWrpll1);
    CHECK(Model::at(reg::kDdiFuncCtl) == (ddi::kFuncEnable | port << 28 | (hdmi ? ddi::kModeHdmi : ddi::kModeDvi) << 24 | 3u << 16));
    CHECK(Model::at(ddi::buf_trans(port, 9)) == ddi::kBdwHdmi[ddi::kBdwHdmiDefault].dw0);
    CHECK(Model::at(ddi::buf_trans(port, 9) + 4) == ddi::kBdwHdmi[ddi::kBdwHdmiDefault].dw1);
    CHECK((Model::at(ddi::buf_ctl(port)) & ~(1u << 7)) == (ddi::kBufEnable | 1u << 16));
    const size_t pll = f.at(ddi::kWrpllCtl[0], ~0u, w.ctl), clk = f.at(ddi::port_clk_sel(port), ~0u, ddi::kClkWrpll1);
    const size_t trans_on = f.at(reg::kPipeConf, reg::kTransEnable, reg::kTransEnable);
    const size_t buf_on = f.at(ddi::buf_ctl(port), ddi::kBufEnable, ddi::kBufEnable);
    CHECK(pll < clk && clk < f.at(ddi::trans_clk_sel(0), ~0u, ddi::trans_clk(port)) && trans_on < buf_on && buf_on < f.m.log.size());
    if (g_card.errors != errors) printf("modeset: %s failed\n", hdmi ? "HDMI" : "DVI");
}

// DP on DDI C: no EQ at 1.62 GHz, so 4 lanes there fail and 2 lanes at 2.7 GHz carry the 148.5 MHz mode
void test_modeset_dp() {
    namespace ddi = intel::ddi;
    const uint32_t errors = g_card.errors;
    BdwFw f(2, reg::kDdiModeDpSst, make_edid_modes({k1080, k720}, false));
    DpSink& s = f.m.sinks.dp[0xe4210] = dp_sink(0x12, 0x0a, 4, {});
    s.want_vs = 1, s.fail_rate = 162000;
    f.d.disp.aux = {0xe4210, ddi::aux_send(125000)};
    for (const auto& [a, v] : s.dpcd) f.d.disp.dpcd[a] = v;
    CHECK(ddi_max_clock(f.d) == 270000 * 4 / 3);
    const modes::ModeTiming t = timing(k1080);
    g_card.step = 10;
    CHECK(ddi_modeset(f.d, t));
    g_card.step = 0;
    check_pipe(f, t);
    CHECK(s.trained && s.dpcd[0x100] == 10 && (s.dpcd[0x101] & 0x1f) == 2 && f.d.disp.link.rate == 270000 && f.d.disp.link.lanes == 2);
    CHECK(Model::at(ddi::port_clk_sel(2)) == ddi::kClkLcpll1350 && f.at(ddi::port_clk_sel(2), ~0u, ddi::kClkLcpll810) < f.m.log.size());
    CHECK(Model::at(reg::kDdiFuncCtl) == (ddi::kFuncEnable | 2u << 28 | ddi::kModeDpSst << 24 | 3u << 16 | ddi::port_width(2)));
    intel::DpMn mn;
    intel::dp_m_n(t.clock, 24, 2, 270000, mn);
    CHECK(Model::at(reg::kDataM1) == ((mn.tu - 1) << 25 | mn.data_m) && Model::at(reg::kDataN1) == mn.data_n);
    CHECK(Model::at(reg::kLinkM1) == mn.link_m && Model::at(reg::kLinkN1) == mn.link_n);
    CHECK((Model::at(ddi::dp_tp_ctl(2)) & ddi::kTpPatMask) == ddi::kTpNormal && (Model::at(ddi::buf_ctl(2)) & (1u << 16 | ddi::kBufEnable)));
    CHECK(f.at(reg::kPwrWellCtl2, reg::kPwrWellReq, reg::kPwrWellReq) < f.at(reg::kWmLp1, ~0u, 0)); // the power well first
    // the port trains before TRANS_CLK_SEL and the transcoder (vol 11 p.102 step 4 before 5)
    const size_t buf_on = f.at(ddi::buf_ctl(2), ddi::kBufEnable, ddi::kBufEnable);
    CHECK(f.at(ddi::port_clk_sel(2), ~0u, ddi::kClkLcpll810) < buf_on && buf_on < f.at(ddi::trans_clk_sel(0), ~0u, ddi::trans_clk(2)));
    if (g_card.errors != errors) printf("modeset: DP failed\n");
}

// SKL watermarks: the PRM's example (vol 12 p.198, 7.5 us at 148.5 MHz, htotal 2200, 1920 wide: 10 blocks, 1 line)
// and the levels above it: 19, 30 and 100 us, level 4 invalid
void test_skl_wm() {
    modes::ModeTiming m;
    m.clock = 148500, m.htotal = 2200, m.hdisplay = 1920;
    const uint16_t lat[8] = {75, 190, 300, 1000, 0, 400, 400, 400};
    const auto wm = [](uint32_t lines, uint32_t blocks) { return reg::kSklWmEnable | lines << 14 | blocks; };
    SklWm w;
    CHECK(skl_watermarks(lat, m, 860, w) && w.linetime == 119 && w.sagv);
    CHECK(w.level[0] == wm(1, 10) && w.level[1] == wm(2, 25) && w.level[2] == wm(3, 37) && w.level[3] == wm(7, 107));
    CHECK(!w.level[4] && !w.level[5] && !w.level[7]);
    // 30 blocks end it at level 2, which takes SAGV's 30 us with it
    CHECK(skl_watermarks(lat, m, 30, w) && w.level[1] == wm(2, 25) && !w.level[2] && !w.level[3] && !w.sagv);
    const uint16_t deep[8] = {75, 5000, 0, 0, 0, 0, 0, 0}; // 34 lines
    CHECK(skl_watermarks(deep, m, 860, w) && w.level[0] && !w.level[1]);
    CHECK(!skl_watermarks(lat, m, 10, w)); // level 0 needs 10 blocks below the allocation
}

// Firmware linear scanout, both direct and upscaled. The model latches the surface at 60 Hz.
void test_firmware_wm(bool scaled) {
    g_card.regs.assign(g_card.regs.size(), 0);
    g_card.step = 100;
    Model m(false);
    Device d;
    auto at = Model::at;
    at(0x41000) = 1u << 31;
    at(reg::kDdiFuncCtlEdp) = 0x82000002;
    at(reg::kPipeConf + reg::kTransEdp) = 0xc0000000;
    at(reg::kHtotal + reg::kTransEdp) = scaled ? 0x8c9077f : 0x81f077f;
    at(reg::kVtotal + reg::kTransEdp) = scaled ? 0x46b0437 : 0x4750437;
    at(reg::kPlaneCtl) = reg::kPlaneEnable | reg::kFmtXrgb8888Gen9;
    at(reg::kPsCtrl) = 0x90800000;
    at(reg::kPsWinSize) = 1920u << 16 | 1080;
    at(reg::kPlaneStride) = scaled ? 64 : 120;
    at(reg::kPlaneSize) = scaled ? 0x2ff03ff : 0x437077f;
    at(reg::kPipeSrc) = scaled ? 0x3ff02ff : 0x77f0437;
    at(reg::kPlaneBufCfg) = 445u << 16;
    at(reg::kWmLinetime) = scaled ? 118 : 117;
    at(reg::kPlaneSurf) = at(reg::kPlaneSurfLive) = 0x40000;
    at(reg::kPlaneWm) = 0x80004004;
    for (unsigned i = 1; i < 8; ++i) at(reg::kPlaneWm + 4 * i) = 0x4007;
    m.live_flags = 32;
    m.lat_sets[0] = 0x1e1a1100;
    m.lat_sets[1] = 0x61514b3d;
    wm::Plan plan;
    using Result = wm::Plan::Result;
    CHECK(plan.prepare(d));
    CHECK(plan.target[0] == 0x80004004 && plan.target[1] == (scaled ? 0x80008014u : 0x80008018u));
    CHECK(plan.target[7] == (scaled ? 0x8001c041u : 0x8001c071u));
    m.logging = true;
    CHECK(plan.apply(d) == Result::Applied && plan.matches(d, plan.target));
    CHECK(m.log.size() == 8 && m.log.back().first == reg::kPlaneSurf && m.log.back().second == 0x40000);
    for (unsigned i = 0; i < 7 && i < m.log.size(); ++i) CHECK(m.log[i].first == reg::kPlaneWm + 4 * (i + 1));
    CHECK(!wm::Plan{}.prepare(d));
    CHECK(plan.restore(d) && plan.matches(d, plan.original));
    m.log.clear();
    at(reg::kPsWinSize) = 640u << 16 | 480;
    CHECK(!plan.prepare(d) && m.log.empty());
    at(reg::kPsWinSize) = 1920u << 16 | 1080;
    at(reg::kCurCntr) = 7;
    CHECK(plan.apply(d) == Result::Skipped && !plan.prepare(d) && m.log.empty());
    at(reg::kCurCntr) = 0;
    at(reg::kPlaneBufCfg) = 7u << 16;
    CHECK(!plan.prepare(d));
    at(reg::kPlaneBufCfg) = 445u << 16;
    at(reg::kPcodeMailbox) = reg::kPcodeBusy;
    CHECK(!plan.prepare(d));
    at(reg::kPcodeMailbox) = 0;
    at(reg::kWmLinetime) = 100;
    CHECK(!plan.prepare(d));
    at(reg::kWmLinetime) = scaled ? 118 : 117;
    at(0x45004) = 1u << 13; // DISP_ARB_CTL2 IPC enable
    CHECK(!plan.prepare(d));
    at(0x45004) = 0;
    CHECK(plan.prepare(d));
    // Drop one watermark write. Verification must put the original table back.
    g_card.written = [](uint32_t r, uint32_t v) {
        if (r == reg::kPlaneWm + 4 && (v & reg::kSklWmEnable)) Model::at(r) = 0;
        Model::self->written(r, v);
    };
    CHECK(plan.apply(d) == Result::Restored && plan.matches(d, plan.original));
    g_card.written = [](uint32_t r, uint32_t v) { Model::self->written(r, v); };
    d.chip.device = scaled ? 0x5916 : 0x3ea0;
    d.chip.platform = scaled ? Platform::kKbl : Platform::kCfl;
    d.info_hw = &platform_info(d.chip.platform);
    d.disp.mode = ~0u;
    display_hooks(d);
    CHECK(plan.matches(d, plan.target));
    if (scaled) {
        // The console enabled LP levels at 1024x768. Recheck those levels
        // before growing to the active eDP timing, and restore on stop.
        auto& s = d.disp;
        s.trans = reg::kTransEdp;
        s.max_w = s.width = d.width = 1024;
        s.max_h = s.height = d.height = 768;
        s.active_w = 1920, s.active_h = 1080;
        d.pool = at(reg::kPlaneSurf);
        d.vram_bytes = 1920 * 1080 * 4;
        std::vector<uint32_t> pixels(1920 * 1080);
        d.pixels = pixels.data();
        --d.vram_bytes;
        CHECK(!d.hw_set_mode(&d, 1920, 1080, 32));
        ++d.vram_bytes;
        at(reg::kPlaneWm) = 0x80004001;
        CHECK(!d.hw_set_mode(&d, 1920, 1080, 32));
        at(reg::kPlaneWm) = plan.original[0];
        CHECK(plan.matches(d, plan.target));
        // A failed native stride must put back the entire scaled console.
        g_card.written = [](uint32_t r, uint32_t v) {
            if (r == reg::kPlaneStride && v == 120) Model::at(r) = 64;
            Model::self->written(r, v);
        };
        CHECK(!d.hw_set_mode(&d, 1920, 1080, 32));
        CHECK(!s.expanded && !d.hw_lost && plan.matches(d, plan.target));
        g_card.written = [](uint32_t r, uint32_t v) { Model::self->written(r, v); };
        CHECK(d.hw_set_mode(&d, 1920, 1080, 32));
        CHECK(s.expanded && d.pitch == 7680 && d.width == 1920 && d.height == 1080);
        CHECK(at(reg::kPipeSrc) == 0x77f0437 && at(reg::kPlaneStride) == 120 && !at(reg::kPsCtrl));
        CHECK((at(reg::kPlaneWm + 28) & 1023) > (plan.target[7] & 1023));
        CHECK(display_restore(d) && plan.matches(d, plan.target));
    }
    g_card.step = 0;
}

// SKL memory latencies over the mailbox: level 5 reads 0, so 5-7 are invalid; level 0 reads 0, so 2 us more each
void test_skl_latency() {
    g_card.regs.assign(g_card.regs.size(), 0);
    Model m(false);
    Device d;
    d.chip = {0x1912, Platform::kSkl, true, platform_info(Platform::kSkl).name};
    d.info_hw = &platform_info(Platform::kSkl);
    m.lat_sets[0] = 10u << 24 | 5u << 16 | 4u << 8, m.lat_sets[1] = 40u << 24 | 30u << 16 | 20;
    uint16_t lat[8];
    CHECK(skl_latencies(d, lat) && lat[0] == 20 && lat[1] == 60 && lat[2] == 70 && lat[3] == 120 && lat[4] == 220);
    CHECK(!lat[5] && !lat[6] && !lat[7]);
    m.lat_sets[0] = 7u | 9u << 8 | 11u << 16 | 13u << 24, m.lat_sets[1] = 15u | 17u << 8 | 19u << 16 | 21u << 24;
    CHECK(skl_latencies(d, lat) && lat[0] == 70 && lat[7] == 210);
}

// What the firmware left on SKL/KBL: pipe A on DDI `port` from DPLL2, DDI D on DPLL1 in HDMI mode
struct SklFw {
    Model m{false};
    Device d;
    SklFw(Platform p, uint16_t device, uint32_t port, uint32_t mode, std::vector<uint8_t> edid, uint32_t cdclk_mhz2) {
        namespace ddi = intel::ddi;
        g_card.regs.assign(g_card.regs.size(), 0);
        d.chip = {device, p, true, platform_info(p).name};
        d.info_hw = &platform_info(p);
        Model::at(reg::kPlaneCtl) = reg::kPlaneEnable | reg::kFmtXrgb8888Gen9;
        Model::at(reg::kDdiFuncCtl) = reg::kDdiFuncEnable | port << reg::kDdiSelectShift | mode << reg::kDdiModeShift;
        Model::at(reg::kPipeConf) = reg::kTransEnable | reg::kTransState;
        Model::at(ddi::kDpllCtrl1) = (ddi::kCtrl1Override | 2u << 1) << ddi::ctrl1_shift(2) | (ddi::kCtrl1Override | ddi::kCtrl1Hdmi) << ddi::ctrl1_shift(1);
        Model::at(ddi::kDpllCtrl2) = ddi::ctrl2_map(port, 2) | ddi::ctrl2_map(3, 1);
        Model::at(ddi::kSklPllCtl[1]) = Model::at(ddi::kSklPllCtl[2]) = ddi::kSklPllEnable;
        Model::at(ddi::kDpllStatus) = ddi::dpll_lock(0) | ddi::dpll_lock(1) | ddi::dpll_lock(2);
        Model::at(ddi::buf_ctl(port)) = ddi::kBufEnable | 1u << 16; // port reversal
        Model::at(reg::kFuseStatus) = reg::kFusePg2Done;
        Model::at(reg::kCdclkCtl) = cdclk_mhz2 - 2; // CD Frequency Decimal: MHz less 1 in U10.1
        m.lat_sets[0] = 19u << 8 | 30u << 16 | 100u << 24, m.lat_sets[1] = 0;
        d.disp.port = port, d.disp.mode = mode, d.disp.edid.clear();
        for (uint8_t b : edid) (void)d.disp.edid.push(b);
        CHECK(modes::edid_parse(d.disp.edid.data(), d.disp.edid.size(), d.disp.info));
        m.logging = true;
    }
    size_t at(uint32_t r, uint32_t mask, uint32_t v, size_t from = 0) const {
        for (size_t i = from; i < m.log.size(); ++i)
            if (m.log[i].first == r && (m.log[i].second & mask) == v) return i;
        return m.log.size();
    }
};

// SKL transcoder, watermarks, power and the order shared by DP and HDMI (vol 12 p.111-115)
void check_skl_pipe(SklFw& f, const modes::ModeTiming& t, uint32_t dpll) {
    namespace ddi = intel::ddi;
    const uint32_t port = f.d.disp.port;
    CHECK(Model::at(reg::kPipeSrc) == (uint32_t(t.hdisplay - 1) << 16 | (t.vdisplay - 1)));
    CHECK(Model::at(reg::kHtotal) == (uint32_t(t.htotal - 1) << 16 | (t.hdisplay - 1)));
    CHECK((Model::at(reg::kPipeConf) & (reg::kTransEnable | reg::kTransState)) == (reg::kTransEnable | reg::kTransState));
    CHECK(Model::at(ddi::trans_clk_sel(0)) == ddi::trans_clk(port));
    // 19 us at level 0 (the mailbox's 0 us level reads 2 us more), 21, 32 and 102 us above it
    const uint16_t lat[8] = {20, 210, 320, 1020, 0, 0, 0, 0};
    SklWm wm;
    CHECK(skl_watermarks(lat, t, 860, wm) && f.d.disp.lat_read);
    for (uint32_t l = 0; l < 8; ++l) CHECK(Model::at(reg::kPlaneWm + l * 4) == wm.level[l]);
    CHECK(Model::at(reg::kWmLinetime) == wm.linetime && !Model::at(reg::kPlaneWmTrans) && f.m.sagv == (wm.sagv ? 3 : 0));
    CHECK(Model::at(reg::kPlaneBufCfg) == 859u << 16 && Model::at(reg::kCurBufCfg) == (891u << 16 | 860));
    const uint32_t ctrl2 = Model::at(ddi::kDpllCtrl2);
    CHECK((ctrl2 >> port * 3 & 7) == (1 | dpll << 1) && !(ctrl2 & ddi::ctrl2_off(port)) && (Model::at(ddi::kSklPllCtl[dpll]) >> 31));
    CHECK((ctrl2 >> 9 & 7) == 3 && Model::at(ddi::kSklPllCtl[1]) >> 31); // DDI D keeps DPLL1
    CHECK(!(Model::at(ddi::kSklPllCtl[2]) >> 31) || dpll == 2);           // the firmware's DPLL2 went off
    const uint32_t io = reg::io_power_req(port);
    CHECK((Model::at(reg::kPwrWellCtl2) & (reg::kPw2Req | reg::kPw2State | io | io >> 1)) == (reg::kPw2Req | reg::kPw2State | io | io >> 1));
    const size_t pw2 = f.at(reg::kPwrWellCtl2, reg::kPw2Req, reg::kPw2Req), plane_off = f.at(reg::kPlaneCtl, ~0u, 0);
    const size_t clk_off = f.at(ddi::kDpllCtrl2, ddi::ctrl2_off(port), ddi::ctrl2_off(port));
    const size_t pll_on = f.at(ddi::kSklPllCtl[dpll], ddi::kSklPllEnable, ddi::kSklPllEnable);
    const size_t map = f.at(ddi::kDpllCtrl2, ddi::ctrl2_mask(port) | ddi::ctrl2_off(port), ddi::ctrl2_map(port, dpll));
    const size_t io_on = f.at(reg::kPwrWellCtl2, io, io), tclk = f.at(ddi::trans_clk_sel(0), ~0u, ddi::trans_clk(port));
    const size_t wm0 = f.at(reg::kPlaneWm, ~0u, wm.level[0]), func = f.at(reg::kDdiFuncCtl, ddi::kFuncEnable, ddi::kFuncEnable);
    const size_t trans_on = f.at(reg::kPipeConf, reg::kTransEnable, reg::kTransEnable);
    CHECK(f.m.sagv >= 0 && pw2 < plane_off && plane_off < clk_off && clk_off < map && map < io_on && io_on < tclk);
    CHECK((pll_on == f.m.log.size() || (clk_off < pll_on && pll_on < map)) && tclk < wm0 && wm0 < func && func < trans_on);
    CHECK(trans_on < f.m.log.size() && f.d.disp.timing.clock == t.clock && f.d.disp.max_w == t.hdisplay);
}

// SKL DT HDMI on DDI B: DPLL1 shared with DDI D when it already runs the 148.5 MHz dividers, else DPLL3; entry 9 the
// 800/1000 mV value with I_boost 1
void test_skl_tmds(bool share) {
    namespace ddi = intel::ddi;
    const uint32_t errors = g_card.errors;
    SklFw f(Platform::kSkl, 0x1912, 1, reg::kDdiModeHdmi, make_edid_modes({k1080, k720, k1440}, true), 675 * 2);
    SklWrpll w;
    CHECK(skl_wrpll(148500, w));
    Model::at(ddi::dpll_cfgcr1(1)) = share ? w.cfgcr1 : w.cfgcr1 ^ 1, Model::at(ddi::dpll_cfgcr2(1)) = w.cfgcr2;
    CHECK(ddi_max_clock(f.d) == 300000);
    const modes::ModeTiming t = timing(k1080);
    g_card.step = 10;
    CHECK(ddi_modeset(f.d, t));
    g_card.step = 0;
    check_skl_pipe(f, t, share ? 1 : 3);
    const uint32_t n = share ? 1 : 3;
    CHECK(Model::at(ddi::dpll_cfgcr1(n)) == w.cfgcr1 && Model::at(ddi::dpll_cfgcr2(n)) == w.cfgcr2);
    CHECK((Model::at(ddi::kDpllCtrl1) >> ddi::ctrl1_shift(n) & 0x3f) == (ddi::kCtrl1Override | ddi::kCtrl1Hdmi));
    CHECK(f.at(ddi::dpll_cfgcr1(1), 0, 0) == f.m.log.size()); // DDI D's DPLL1 keeps its setup
    CHECK(share == (f.at(ddi::dpll_cfgcr1(3), 0, 0) == f.m.log.size()));
    CHECK(Model::at(ddi::buf_trans(1, 9)) == 0x80003015 && Model::at(ddi::buf_trans(1, 9) + 4) == 0xcd);
    CHECK((Model::at(ddi::kDispioCrTxBmuCr0) & (ddi::kBalanceLegDisable | 7u << 11)) == 1u << 11);
    CHECK(Model::at(reg::kDdiFuncCtl) == (ddi::kFuncEnable | 1u << 28 | ddi::kModeHdmi << 24 | 3u << 16));
    const size_t trans_on = f.at(reg::kPipeConf, reg::kTransEnable, reg::kTransEnable);
    const size_t trans9 = f.at(ddi::buf_trans(1, 9), ~0u, 0x80003015), buf_on = f.at(ddi::buf_ctl(1), ddi::kBufEnable, ddi::kBufEnable);
    CHECK(trans_on < trans9 && trans9 < buf_on && buf_on < f.m.log.size() && (Model::at(ddi::buf_ctl(1)) & 1u << 16));
    if (g_card.errors != errors) printf("modeset: SKL HDMI %s failed\n", share ? "shared DPLL" : "own DPLL");
}

// KBL U DP on DDI C: no EQ at 1.62 GHz, so 2 lanes at 2.7 GHz from DPLL3 (DPLL1 runs DDI D); the KBL U DP values
// with I_boost 3; cdclk 337.5 MHz caps the pixel clock
void test_skl_dp() {
    namespace ddi = intel::ddi;
    const uint32_t errors = g_card.errors;
    SklFw f(Platform::kKbl, 0x5916, 2, reg::kDdiModeDpSst, make_edid_modes({k1080, k720}, false), 675);
    DpSink& s = f.m.sinks.dp[0x64210] = dp_sink(0x12, 0x0a, 4, {});
    s.want_vs = 1, s.fail_rate = 162000;
    f.d.disp.aux = {0x64210, reg::kAuxSendGen9};
    for (const auto& [a, v] : s.dpcd) f.d.disp.dpcd[a] = v;
    CHECK(ddi_max_clock(f.d) == 337500);
    const modes::ModeTiming t = timing(k1080);
    g_card.step = 10;
    CHECK(ddi_modeset(f.d, t));
    g_card.step = 0;
    check_skl_pipe(f, t, 3);
    CHECK(s.trained && f.d.disp.link.rate == 270000 && f.d.disp.link.lanes == 2);
    CHECK((Model::at(ddi::kDpllCtrl1) >> ddi::ctrl1_shift(3) & 0x3f) == (ddi::kCtrl1Override | 1u << 1));
    CHECK(f.at(ddi::kDpllCtrl1, 0x3fu << ddi::ctrl1_shift(3), (ddi::kCtrl1Override | 2u << 1) << ddi::ctrl1_shift(3)) < f.m.log.size());
    for (uint32_t e = 0; e < 9; ++e)
        CHECK(Model::at(ddi::buf_trans(2, e)) == ddi::kKblDpU.e[e].dw0 && Model::at(ddi::buf_trans(2, e) + 4) == ddi::kKblDpU.e[e].dw1);
    CHECK((Model::at(ddi::kDispioCrTxBmuCr0) & (ddi::kBalanceLegDisable | 7u << 14)) == 3u << 14);
    CHECK(Model::at(reg::kDdiFuncCtl) == (ddi::kFuncEnable | 2u << 28 | ddi::kModeDpSst << 24 | 3u << 16 | ddi::port_width(2)));
    // trained and in normal before TRANS_CLK_SEL (vol 12 p.112 step 5g before 6b)
    const size_t normal = f.at(ddi::dp_tp_ctl(2), ddi::kTpPatMask, ddi::kTpNormal);
    CHECK(normal < f.at(ddi::trans_clk_sel(0), ~0u, ddi::trans_clk(2)) && (Model::at(ddi::dp_tp_ctl(2)) & ddi::kTpPatMask) == ddi::kTpNormal);
    if (g_card.errors != errors) printf("modeset: KBL DP failed\n");
}

// The firmware's eDP panel: on with the backlight, its delays T3 21 ms, T8 and T9 5 ms, T10 50 ms, T12 500 ms
void edp_panel() {
    Model::at(reg::kPpControl) = reg::kPpOn | 1u << 1 | reg::kPpBacklight, Model::at(reg::kPpStatus) = reg::kPpStatusOn;
    Model::at(reg::kPpOnDelays) = 210u << 16 | 50, Model::at(reg::kPpOffDelays) = 500u << 16 | 50;
    Model::at(reg::kPpDivisor) = 0x4af00u << 8 | 6;
}

// Firmware console on pipe A, scaled to an eDP panel on DDI A.
void test_console_snapshot() {
    namespace ddi = fb::intel::ddi;
    SklFw f(Platform::kKbl, 0x5916, 0, reg::kDdiModeDpSst, make_edid_modes({k1080}, false), 675);
    edp_panel();
    using namespace reg;
    Model::at(0x41000) = 1u << 31;
    Model::at(kDdiFuncCtl) = 0;
    Model::at(kDdiFuncCtlEdp) = 0x82210002;
    Model::at(kPipeConf + kTransEdp) = kTransEnable | kTransState;
    Model::at(kHtotal + kTransEdp) = 0x08c9077f;
    Model::at(kVtotal + kTransEdp) = 0x046b0437;
    Model::at(kPipeSrc) = 0x03ff02ff;
    Model::at(kPsCtrl) = 0x90800000;
    Model::at(kPsWinSize) = 0x07800438;
    Model::at(kPlaneCtl) = kPlaneEnable | kFmtXrgb8888Gen9;
    Model::at(kPlaneSize) = 0x02ff03ff;
    Model::at(kPlaneStride) = 64;
    Model::at(kPlaneBufCfg) = 445u << 16;
    Model::at(kWmLinetime) = 120;
    Model::at(kPwmCtl) = kPwmEnable;
    Model::at(kPwmPeriodDuty) = 7500u << 16 | 2250;
    Model::at(ddi::kDpllCtrl1) = 3;
    Model::at(ddi::kDpllCtrl2) = 1;
    Model::at(ddi::buf_ctl(0)) = 0x80000003;
    Model::at(ddi::dp_tp_ctl(0)) = 0x80040300;
    ConsoleResume saved;
    CHECK(saved.save(f.d, 0x5916));
    CHECK(saved.duty == 2250 && saved.pll == 3);
    CHECK(!saved.save(f.d, 0x1912));
    Model::at(ddi::kDpllCtrl1) = 9;
    Model::at(kPwmPeriodDuty) = 24000;
    Model::at(kPwmPeriodDuty + 4) = 7200;
    CHECK(saved.save(f.d, 0x3ea0) && saved.pll == 9 && saved.duty == 7200);
    Model::at(ddi::kDpllCtrl1) = 3;
    Model::at(kPwmPeriodDuty) = 7500u << 16 | 2250;
    Model::at(ddi::kDpllCtrl2) = 3;
    CHECK(!saved.save(f.d, 0x5916));
    Model::at(ddi::kDpllCtrl2) = 1;
    Model::at(kPwmPeriodDuty) = 7500u << 16 | 7501;
    CHECK(!saved.save(f.d, 0x5916));
}

void test_panel_pwm() {
    SklFw f(Platform::kKbl, 0x5916, 0, reg::kDdiModeDpSst, make_edid_modes({k1080}, false), 675);
    edp_panel();
    status_hooks(f.d);
    Model::at(reg::kDdiFuncCtlEdp) = reg::kDdiFuncEnable;
    Model::at(reg::kPwmCtl) = reg::kPwmEnable;
    constexpr uint32_t period = 7500u << 16;
    Model::at(reg::kPwmPeriodDuty) = period | 7500;
    auto set = [&](uint32_t level) { return f.d.hw_set(&f.d, "brightness", 10, level); };
    CHECK(set(30) && Model::at(reg::kPwmPeriodDuty) == (period | 2250));
    CHECK(set(70) && Model::at(reg::kPwmPeriodDuty) == (period | 5250));
    CHECK(!set(0) && !set(101) && !f.d.hw_set(&f.d, "other", 5, 50));
    CHECK(Model::at(reg::kPwmPeriodDuty) == (period | 5250));
    CHECK(set(100) && Model::at(reg::kPwmPeriodDuty) == (period | 7500));
    Model::at(reg::kPwmCtl) = 0;
    CHECK(!set(50));
    Model::at(reg::kPwmCtl) = reg::kPwmEnable;
    Model::at(reg::kDdiFuncCtlEdp) = 0;
    CHECK(!set(50));
    Model::at(reg::kDdiFuncCtlEdp) = reg::kDdiFuncEnable;
    Model::at(reg::kPwmPeriodDuty) = 0;
    CHECK(!set(50));
    Model::at(reg::kPwmPeriodDuty) = period | 7501;
    CHECK(!set(50));
    Model::at(reg::kPwmPeriodDuty) = period | 7500;
    f.d.chip.device = 0x5912;
    CHECK(!set(50) && Model::at(reg::kPwmPeriodDuty) == (period | 7500));
}

// Panel power and backlight around the mode set (BDW vol 11 p.102-105, SKL vol 12 p.111-113), given the log
template <class F> void check_edp_panel(F& f) {
    const size_t bl_off = f.at(reg::kPpControl, reg::kPpBacklight, 0), plane_off = f.at(reg::kPlaneCtl, ~0u, 0);
    const size_t buf_off = f.at(intel::ddi::buf_ctl(0), intel::ddi::kBufEnable, 0), pp_off = f.at(reg::kPpControl, reg::kPpOn, 0);
    const size_t pp_on = f.at(reg::kPpControl, reg::kPpOn, reg::kPpOn, pp_off), buf_on = f.at(intel::ddi::buf_ctl(0), intel::ddi::kBufEnable, intel::ddi::kBufEnable);
    const size_t trans_on = f.at(reg::kPipeConf + reg::kTransEdp, reg::kTransEnable, reg::kTransEnable);
    const size_t bl_on = f.at(reg::kPpControl, reg::kPpBacklight, reg::kPpBacklight, pp_on);
    CHECK(bl_off < plane_off && plane_off < buf_off && buf_off < pp_off && pp_off < pp_on && pp_on < buf_on);
    CHECK(buf_on < trans_on && trans_on < bl_on && bl_on < f.m.log.size());
    CHECK((Model::at(reg::kPpControl) & (reg::kPpOn | 1u << 1 | reg::kPpBacklight)) == (reg::kPpOn | 1u << 1 | reg::kPpBacklight));
    for (uint32_t t = 0; t < 16; ++t) CHECK(f.at(intel::ddi::trans_clk_sel(t), 0, 0) == f.m.log.size()); // EDP takes DDI A
    CHECK((Model::at(reg::kPipeConf + reg::kTransEdp) & reg::kTransState) && f.d.disp.timing.clock);
}

// BDW eDP on DDI A, transcoder EDP from pipe A: x2 without the lane capability, no EQ at 1.62 GHz, so 2 lanes at
// 2.7 GHz; DP_TP_CTL stays in pattern 1 until TRANS_CONF (vol 11 p.103 step 5k)
void test_bdw_edp() {
    namespace ddi = intel::ddi;
    const uint32_t errors = g_card.errors;
    BdwFw f(0, reg::kDdiModeDpSst, make_edid_modes({k1080, k720}, false));
    Model::at(reg::kDdiFuncCtl) = 0, Model::at(reg::kPipeConf) = 0;
    Model::at(reg::kDdiFuncCtlEdp) = reg::kDdiFuncEnable | reg::kDdiModeDpSst << reg::kDdiModeShift | ddi::port_width(4);
    Model::at(reg::kPipeConf + reg::kTransEdp) = reg::kTransEnable | reg::kTransState;
    Model::at(ddi::buf_ctl(0)) = ddi::kBufEnable;
    edp_panel();
    DpSink& s = f.m.sinks.dp[0x64010] = dp_sink(0x12, 0x0a, 4, {});
    s.want_vs = 1, s.fail_rate = 162000;
    f.d.disp.trans = reg::kTransEdp, f.d.disp.aux = {0x64010, ddi::aux_send(450000)};
    for (const auto& [a, v] : s.dpcd) f.d.disp.dpcd[a] = v;
    CHECK(ddi_max_clock(f.d) == 270000 * 2 / 3);
    const modes::ModeTiming t = timing(k1080);
    g_card.step = 10;
    CHECK(ddi_modeset(f.d, t));
    g_card.step = 0;
    check_edp_panel(f);
    CHECK(s.trained && f.d.disp.link.rate == 270000 && f.d.disp.link.lanes == 2 && Model::at(ddi::port_clk_sel(0)) == ddi::kClkLcpll1350);
    CHECK(Model::at(reg::kDdiFuncCtlEdp) == (ddi::kFuncEnable | ddi::kModeDpSst << 24 | 3u << 16 | ddi::port_width(2)));
    CHECK(Model::at(reg::kHtotal + reg::kTransEdp) == (uint32_t(t.htotal - 1) << 16 | (t.hdisplay - 1)));
    const size_t trans_on = f.at(reg::kPipeConf + reg::kTransEdp, reg::kTransEnable, reg::kTransEnable);
    CHECK(trans_on < f.at(ddi::dp_tp_ctl(0), ddi::kTpPatMask, ddi::kTpNormal) && (Model::at(ddi::dp_tp_ctl(0)) & ddi::kTpPatMask) == ddi::kTpNormal);
    if (g_card.errors != errors) printf("modeset: BDW eDP failed\n");
}

// SKL eDP on DDI A from pipe A: power well 1 only; 1.62 GHz fails on DPLL3 (DPLL1 runs DDI D), then DPLL0 at its
// 2.7 GHz link rate, unchanged
void test_skl_edp() {
    namespace ddi = intel::ddi;
    const uint32_t errors = g_card.errors;
    SklFw f(Platform::kSkl, 0x1916, 0, reg::kDdiModeDpSst, make_edid_modes({k1080, k720}, false), 675 * 2);
    Model::at(reg::kDdiFuncCtl) = 0, Model::at(reg::kPipeConf) = 0;
    Model::at(reg::kDdiFuncCtlEdp) = reg::kDdiFuncEnable | reg::kDdiModeDpSst << reg::kDdiModeShift | ddi::port_width(4);
    Model::at(reg::kPipeConf + reg::kTransEdp) = reg::kTransEnable | reg::kTransState;
    Model::at(ddi::kDpllCtrl1) |= (ddi::kCtrl1Override | 1u << 1) << ddi::ctrl1_shift(0);
    Model::at(ddi::kDpllCtrl2) = (Model::at(ddi::kDpllCtrl2) & ~ddi::ctrl2_mask(0)) | ddi::ctrl2_map(0, 0);
    Model::at(ddi::kSklPllCtl[0]) = ddi::kSklPllEnable;
    Model::at(ddi::kSklPllCtl[2]) = 0; // the fixture's DPLL2 belongs to no port here
    Model::at(ddi::buf_ctl(0)) = ddi::kBufEnable | ddi::kBufLaneCapA;
    edp_panel();
    DpSink& s = f.m.sinks.dp[0x64010] = dp_sink(0x12, 0x0a, 4, {});
    s.want_vs = 1, s.fail_rate = 162000;
    f.d.disp.trans = reg::kTransEdp, f.d.disp.aux = {0x64010, reg::kAuxSendGen9};
    for (const auto& [a, v] : s.dpcd) f.d.disp.dpcd[a] = v;
    CHECK(ddi_max_clock(f.d) == 360000);
    const modes::ModeTiming t = timing(k1080);
    g_card.step = 10;
    CHECK(ddi_modeset(f.d, t));
    g_card.step = 0;
    check_edp_panel(f);
    CHECK(s.trained && f.d.disp.link.rate == 270000 && f.d.disp.link.lanes == 2);
    CHECK((Model::at(ddi::kDpllCtrl2) & (ddi::ctrl2_mask(0) | ddi::ctrl2_off(0))) == ddi::ctrl2_map(0, 0));
    CHECK(f.at(ddi::kSklPllCtl[0], 0, 0) == f.m.log.size() && (Model::at(ddi::kSklPllCtl[0]) >> 31)); // DPLL0 untouched
    CHECK(f.at(ddi::kSklPllCtl[3], ddi::kSklPllEnable, ddi::kSklPllEnable) < f.m.log.size() && !(Model::at(ddi::kSklPllCtl[3]) >> 31));
    CHECK(f.at(reg::kPwrWellCtl2, reg::kPw2Req, reg::kPw2Req) == f.m.log.size() && (Model::at(reg::kPwrWellCtl2) & reg::io_power_req(0)));
    CHECK((Model::at(ddi::buf_ctl(0)) & ddi::kBufLaneCapA) && Model::at(reg::kDdiFuncCtlEdp) == (ddi::kFuncEnable | ddi::kModeDpSst << 24 | 3u << 16 | ddi::port_width(2)));
    // SKL: normal before the transcoder (vol 12 p.112 step 5g)
    CHECK(f.at(ddi::dp_tp_ctl(0), ddi::kTpPatMask, ddi::kTpNormal) < f.at(reg::kPipeConf + reg::kTransEdp, reg::kTransEnable, reg::kTransEnable));
    CHECK(Model::at(ddi::buf_trans(0, 0)) == ddi::kSklDpU.e[0].dw0); // SKL U
    if (g_card.errors != errors) printf("modeset: SKL eDP failed\n");
}

// ICL watermarks (vol 12 p.366-368), linear 1920 wide at 148.5 MHz, htotal 2200: 16 blocks per line; method 2 while
// the allocation holds a line, else method 1 with its +1 block; 2, 6, 12 and 32 us, level 4 invalid
void test_icl_wm() {
    modes::ModeTiming m;
    m.clock = 148500, m.htotal = 2200, m.hdisplay = 1920;
    const uint16_t lat[8] = {20, 60, 120, 320, 0, 400, 400, 400};
    const auto wm = [](uint32_t lines, uint32_t blocks) { return reg::kSklWmEnable | lines << 14 | blocks; };
    SklWm w;
    CHECK(icl_watermarks(lat, m, 992, w) && w.linetime == 119 && w.sagv);
    CHECK(w.level[0] == wm(1, 17) && w.level[1] == wm(1, 17) && w.level[2] == wm(1, 17) && w.level[3] == wm(3, 49));
    CHECK(!w.level[4] && !w.level[5] && !w.level[7]);
    // 54 blocks with the 10 % margin exceed 50: level 3 ends, 12 us still cover SAGV's 10 us
    CHECK(icl_watermarks(lat, m, 50, w) && w.level[2] == wm(1, 17) && !w.level[3] && w.sagv);
    CHECK(!icl_watermarks(lat, m, 18, w)); // 17 blocks need 19 with the margin
    // below one line: method 1, 2 us = 3.32 + 1 blocks, 5 with the extra block; 6 us needs 10
    CHECK(icl_watermarks(lat, m, 10, w) && w.level[0] == wm(1, 5) && !w.level[1] && !w.sagv);
}

// What the firmware left on ICL: PG1-3 on, pipe A on DDI `port` from DPLL0, DDI A off; 652.8 MHz cdclk, 38.4 MHz
// reference; memory latencies 0 (2 us), 4, 10 and 30 us
struct IclFw {
    Model m{true};
    Device d;
    IclFw(uint32_t port, uint32_t mode, std::vector<uint8_t> edid) {
        namespace ddi = intel::ddi;
        namespace combo = intel::combo;
        g_card.regs.assign(g_card.regs.size(), 0);
        d.chip = {0x8a52, Platform::kIcl, true, platform_info(Platform::kIcl).name};
        d.info_hw = &platform_info(Platform::kIcl);
        Model::at(reg::kPlaneCtl) = reg::kPlaneEnable | reg::kFmtXrgb8888Gen9;
        Model::at(reg::kDdiFuncCtl) = reg::kDdiFuncEnable | port << reg::kDdiSelectShift | mode << reg::kDdiModeShift;
        Model::at(reg::kPipeConf) = reg::kTransEnable | reg::kTransState;
        Model::at(reg::kPwrWellCtl2) = 0x3f, Model::at(reg::kFuseStatus) = reg::icl_fuse_pg(1) | reg::icl_fuse_pg(2) | reg::icl_fuse_pg(3);
        Model::at(reg::kPwrWellCtlDdi2) = 3u << 2 * port;
        Model::at(reg::kDpclkaCfgcr0) = reg::dpclka_off(port ? 0 : 1);
        Model::at(reg::icl_dpll_enable(0)) = combo::kPllEnable | combo::kPllLock | combo::kPllPowerEnable | combo::kPllPowerState;
        Model::at(ddi::buf_ctl(port)) = ddi::kBufEnable | 1u << 16; // port reversal
        for (uint32_t phy = 0; phy < 2; ++phy) Model::at(combo::phy_misc(phy)) = combo::kDeIoCompPwrDown;
        Model::at(reg::kCdclkCtl) = 1304; // 652.8 MHz rounded to 653, less 1, in U10.1
        Model::at(reg::kDssm) = 2u << 29;
        m.lat_sets[0] = 4u << 8 | 10u << 16 | 30u << 24, m.lat_sets[1] = 0;
        d.disp.port = port, d.disp.mode = mode, d.disp.edid.clear();
        for (uint8_t b : edid) (void)d.disp.edid.push(b);
        CHECK(modes::edid_parse(d.disp.edid.data(), d.disp.edid.size(), d.disp.info));
        m.logging = true;
    }
    size_t at(uint32_t r, uint32_t mask, uint32_t v, size_t from = 0) const {
        for (size_t i = from; i < m.log.size(); ++i)
            if (m.log[i].first == r && (m.log[i].second & mask) == v) return i;
        return m.log.size();
    }
};

// ICL pipe A: the transcoder, data buffer, watermarks, combo PHY init and the port clock (vol 12 p.144-152)
void check_icl_pipe(IclFw& f, const modes::ModeTiming& t, uint32_t trans, uint32_t dpll, const intel::combo::PllState& st) {
    namespace ddi = intel::ddi;
    namespace combo = intel::combo;
    const uint32_t port = f.d.disp.port;
    CHECK(Model::at(reg::kPipeSrc) == (uint32_t(t.hdisplay - 1) << 16 | (t.vdisplay - 1)));
    CHECK(Model::at(reg::kHtotal + trans) == (uint32_t(t.htotal - 1) << 16 | (t.hdisplay - 1)));
    CHECK((Model::at(reg::kPipeConf + trans) & (reg::kTransEnable | reg::kTransState)) == (reg::kTransEnable | reg::kTransState));
    const uint16_t lat[8] = {20, 60, 120, 320, 0, 0, 0, 0};
    SklWm wm;
    CHECK(icl_watermarks(lat, t, 992, wm) && f.d.disp.lat_read && wm.level[3]);
    for (uint32_t l = 0; l < 8; ++l) CHECK(Model::at(reg::kPlaneWm + l * 4) == wm.level[l]);
    CHECK(Model::at(reg::kWmLinetime) == wm.linetime && !Model::at(reg::kPlaneWmTrans) && f.m.sagv == -1);
    CHECK(Model::at(reg::kPlaneBufCfg) == 991u << 16 && Model::at(reg::kCurBufCfg) == (1023u << 16 | 992));
    CHECK(f.at(reg::kDbufCtlS2, 0, 0) == f.m.log.size());
    // PHY A, the comp master, then the port's PHY
    for (uint32_t phy = 0; phy <= port; ++phy)
        CHECK((Model::at(combo::base(phy) + combo::kCompDw0) & combo::kCompInit) && !(Model::at(combo::phy_misc(phy)) & combo::kDeIoCompPwrDown));
    CHECK((Model::at(combo::base(0) + combo::kCompDw8) & combo::kIrefgen) && !(Model::at(combo::base(1) + combo::kCompDw8) & combo::kIrefgen));
    CHECK(Model::at(reg::icl_dpll_cfgcr0(dpll)) == st.cfgcr0 && Model::at(reg::icl_dpll_cfgcr1(dpll)) == (st.cfgcr1 | combo::kCfgcr1Central8400));
    CHECK((Model::at(reg::icl_dpll_enable(dpll)) & (combo::kPllEnable | combo::kPllPowerEnable)) == (combo::kPllEnable | combo::kPllPowerEnable));
    const uint32_t clka = Model::at(reg::kDpclkaCfgcr0);
    CHECK((clka >> 2 * port & 3) == dpll && !(clka & reg::dpclka_off(port)));
    CHECK(Model::at(reg::kPwrWellCtlDdi2) >> 2 * port & 3);
    // the clock select and the clock on in two writes, then IO power, before the transcoder
    const size_t map = f.at(reg::kDpclkaCfgcr0, 3u << 2 * port | reg::dpclka_off(port), dpll << 2 * port | reg::dpclka_off(port));
    const size_t clk_on = f.at(reg::kDpclkaCfgcr0, reg::dpclka_off(port), 0, map), io = f.at(reg::kPwrWellCtlDdi2, 2u << 2 * port, 2u << 2 * port);
    const size_t func = f.at(ddi::kFuncCtl + trans, ddi::kFuncEnable, ddi::kFuncEnable);
    CHECK(map < clk_on && clk_on < io && io < func && func < f.at(reg::kPipeConf + trans, reg::kTransEnable, reg::kTransEnable));
    CHECK(f.d.disp.timing.clock == t.clock && f.d.disp.max_w == t.hdisplay);
}

// The levels of each lane of PHY `phy` from table row `e` (vol 12 p.335-339); 3 Tap Disable clear as in the tables
void check_icl_levels(uint32_t phy, const intel::combo::BufTrans& e, uint32_t lanes_off) {
    namespace combo = intel::combo;
    const uint32_t b = combo::base(phy);
    for (uint32_t ln = 0; ln < 4; ++ln) {
        const uint32_t dw2 = Model::at(b + combo::tx_ln(ln) + 2 * 4), dw4 = Model::at(b + combo::tx_ln(ln) + 4 * 4);
        CHECK((dw2 & (combo::kTxSwingUpper | 7u << combo::kTxSwingLowerShift | 0xff)) ==
              ((e.dw2_swing_sel >> 3 ? combo::kTxSwingUpper : 0) | (e.dw2_swing_sel & 7u) << combo::kTxSwingLowerShift | 0x98));
        CHECK((dw4 & 0x3ffff) == (uint32_t{e.dw4_post_cursor_1} << 12 | uint32_t{e.dw4_post_cursor_2} << 6 | e.dw4_cursor_coeff));
        CHECK((Model::at(b + combo::tx_ln(ln) + 7 * 4) & combo::kTxNScalarMask) == uint32_t{e.dw7_n_scalar} << 24);
    }
    const uint32_t dw5 = Model::at(b + combo::kTxGrp + 5 * 4);
    CHECK((dw5 & (combo::kTxTrainingEn | combo::kTxTap3Dis | 7u << combo::kTxScalingModeShift | 7u << combo::kTxRtermShift)) ==
          (combo::kTxTrainingEn | 2u << combo::kTxScalingModeShift | 6u << combo::kTxRtermShift));
    CHECK((Model::at(b + combo::kClDw10) >> 4 & 0xf) == lanes_off);
}

// ICL HDMI on DDI B: DPLL1 shared with DDI A when it runs the 148.5 MHz dividers, else the firmware's DPLL0 again,
// reprogrammed; HDMI entry 6 (no VBT); then the buffer
void test_icl_tmds(bool share) {
    namespace ddi = intel::ddi;
    namespace combo = intel::combo;
    const uint32_t errors = g_card.errors;
    IclFw f(1, reg::kDdiModeHdmi, make_edid_modes({k1080, k720, k1440}, true));
    combo::PllState st;
    CHECK(combo::wrpll(148500, 38400, false, st));
    Model::at(reg::kDpclkaCfgcr0) = 1u << 0; // DDI A on DPLL1
    Model::at(reg::icl_dpll_enable(1)) = Model::at(reg::icl_dpll_enable(0));
    Model::at(reg::icl_dpll_cfgcr0(1)) = share ? st.cfgcr0 : st.cfgcr0 ^ 1, Model::at(reg::icl_dpll_cfgcr1(1)) = st.cfgcr1 | combo::kCfgcr1Central8400;
    CHECK(ddi_max_clock(f.d) == 340000);
    const modes::ModeTiming t = timing(k1080);
    g_card.step = 10;
    CHECK(ddi_modeset(f.d, t));
    g_card.step = 0;
    const uint32_t n = share ? 1 : 0;
    check_icl_pipe(f, t, 0, n, st);
    CHECK(f.at(reg::icl_dpll_cfgcr0(1), 0, 0) == f.m.log.size() && (Model::at(reg::icl_dpll_enable(1)) >> 31)); // DDI A's
    CHECK(share == !(Model::at(reg::icl_dpll_enable(0)) & combo::kPllPowerEnable));                           // DPLL0 off
    CHECK(f.at(reg::kPwrWellCtl2, 0, 0) == f.m.log.size()); // the wells were on
    check_icl_levels(1, combo::kHdmi[combo::kHdmiDefault], 0);
    CHECK(Model::at(ddi::kFuncCtl) == (ddi::kFuncEnable | 1u << 28 | ddi::kModeHdmi << 24 | 3u << 16));
    const size_t trans_on = f.at(reg::kPipeConf, reg::kTransEnable, reg::kTransEnable);
    const size_t swing = f.at(combo::base(1) + combo::tx_ln(0) + 2 * 4, 0, 0), lanes = f.at(combo::base(1) + combo::kClDw10, 0, 0);
    const size_t buf_on = f.at(ddi::buf_ctl(1), ddi::kBufEnable, ddi::kBufEnable);
    CHECK(trans_on < swing && swing < lanes && lanes < buf_on && buf_on < f.m.log.size());
    CHECK((Model::at(ddi::buf_ctl(1)) & ~(1u << 7)) == (ddi::kBufEnable | 1u << 16));
    if (g_card.errors != errors) printf("modeset: ICL HDMI %s failed\n", share ? "shared DPLL" : "own DPLL");
}

// ICL DP on DDI B: no EQ at 1.62 GHz, so 2 lanes at 2.7 GHz; the DP table by the sink's levels, lanes 2 and 3 down
void test_icl_dp() {
    namespace ddi = intel::ddi;
    namespace combo = intel::combo;
    const uint32_t errors = g_card.errors;
    IclFw f(1, reg::kDdiModeDpSst, make_edid_modes({k1080, k720}, false));
    DpSink& s = f.m.sinks.dp[0x64110] = dp_sink(0x12, 0x0a, 4, {});
    s.want_vs = 1, s.fail_rate = 162000;
    f.d.disp.aux = {0x64110, reg::kAuxSendGen9};
    for (const auto& [a, v] : s.dpcd) f.d.disp.dpcd[a] = v;
    CHECK(ddi_max_clock(f.d) == 270000 * 4 / 3);
    const modes::ModeTiming t = timing(k1080);
    g_card.step = 10;
    CHECK(ddi_modeset(f.d, t));
    g_card.step = 0;
    combo::PllState st, low;
    CHECK(combo::dp_pll(270000, 38400, false, st) && combo::dp_pll(162000, 38400, false, low));
    check_icl_pipe(f, t, 0, 0, st);
    CHECK(low.cfgcr1 != st.cfgcr1 && f.at(reg::icl_dpll_cfgcr1(0), 0x3fffc, low.cfgcr1) < f.at(reg::icl_dpll_cfgcr1(0), 0x3fffc, st.cfgcr1));
    CHECK(s.trained && f.d.disp.link.rate == 270000 && f.d.disp.link.lanes == 2);
    check_icl_levels(1, combo::kIclDp[combo::dp_level(1, 0)], 0xc);
    CHECK(Model::at(ddi::kFuncCtl) == (ddi::kFuncEnable | 1u << 28 | ddi::kModeDpSst << 24 | 3u << 16 | ddi::port_width(2)));
    CHECK((Model::at(ddi::buf_ctl(1)) & (ddi::kBufEnable | 1u << 16 | 7u << 1)) == (ddi::kBufEnable | 1u << 16 | ddi::port_width(2)));
    // pattern 1, the levels and lanes, the buffer; normal before TRANS_CLK_SEL (vol 12 p.145-146 steps 7a-7k)
    const size_t tp = f.at(ddi::dp_tp_ctl(1), ddi::kTpEnable | ddi::kTpPatMask, ddi::kTpEnable | ddi::kTpPat1);
    const size_t swing = f.at(combo::base(1) + combo::tx_ln(0) + 2 * 4, 0, 0, tp), buf_on = f.at(ddi::buf_ctl(1), ddi::kBufEnable, ddi::kBufEnable, tp);
    const size_t normal = f.at(ddi::dp_tp_ctl(1), ddi::kTpPatMask, ddi::kTpNormal);
    CHECK(tp < swing && swing < buf_on && buf_on < normal && normal < f.at(ddi::trans_clk_sel(0), ~0u, ddi::trans_clk(1)));
    CHECK((Model::at(ddi::dp_tp_ctl(1)) & ddi::kTpPatMask) == ddi::kTpNormal);
    // AUX IO power with the PHY's AUX lane (vol 12 p.361)
    CHECK(icl_aux_power_on(f.d, 1) && (Model::at(reg::kPwrWellCtlAux2) & 0xc) == 0xc && (Model::at(combo::base(1) + combo::kClDw12) & 1));
    if (g_card.errors != errors) printf("modeset: ICL DP failed\n");
}

// ICL eDP on DDI A from pipe A and transcoder EDP: PG1 only, x4 without a lane capability bit (and none kept),
// 1.62 GHz fails, so 2 lanes at 2.7 GHz from DPLL0; T12 from PP_CONTROL
void test_icl_edp() {
    namespace ddi = intel::ddi;
    namespace combo = intel::combo;
    const uint32_t errors = g_card.errors;
    IclFw f(0, reg::kDdiModeDpSst, make_edid_modes({k1080, k720}, false));
    Model::at(reg::kDdiFuncCtl) = 0, Model::at(reg::kPipeConf) = 0;
    Model::at(reg::kDdiFuncCtlEdp) = reg::kDdiFuncEnable | reg::kDdiModeDpSst << reg::kDdiModeShift | ddi::port_width(4);
    Model::at(reg::kPipeConf + reg::kTransEdp) = reg::kTransEnable | reg::kTransState;
    Model::at(reg::kPwrWellCtl2) = 3, Model::at(reg::kFuseStatus) = reg::icl_fuse_pg(1);
    Model::at(ddi::buf_ctl(0)) = ddi::kBufEnable | ddi::kBufLaneCapA;
    edp_panel();
    Model::at(reg::kPpDivisor) = 0, Model::at(reg::kPpControl) |= 6u << reg::kPpCycleShift;
    DpSink& s = f.m.sinks.dp[0x64010] = dp_sink(0x12, 0x0a, 4, {});
    s.want_vs = 1, s.fail_rate = 162000;
    f.d.disp.trans = reg::kTransEdp, f.d.disp.aux = {0x64010, reg::kAuxSendGen9};
    for (const auto& [a, v] : s.dpcd) f.d.disp.dpcd[a] = v;
    CHECK(ddi_max_clock(f.d) == 270000 * 4 / 3);
    const modes::ModeTiming t = timing(k1080);
    g_card.step = 10;
    CHECK(ddi_modeset(f.d, t));
    g_card.step = 0;
    combo::PllState st;
    CHECK(combo::dp_pll(270000, 38400, false, st));
    check_icl_pipe(f, t, reg::kTransEdp, 0, st);
    check_edp_panel(f);
    CHECK(s.trained && f.d.disp.link.rate == 270000 && f.d.disp.link.lanes == 2);
    CHECK((Model::at(reg::kPwrWellCtl2) & (reg::icl_pw_req(2) | reg::icl_pw_req(3) | reg::icl_pw_req(4))) == 0);
    CHECK(!(Model::at(ddi::buf_ctl(0)) & ddi::kBufLaneCapA) && (Model::at(reg::kPpControl) >> reg::kPpCycleShift & 0x1f) == 6);
    CHECK(Model::at(reg::kDdiFuncCtlEdp) == (ddi::kFuncEnable | ddi::kModeDpSst << 24 | 3u << 16 | ddi::port_width(2)));
    check_icl_levels(0, combo::kIclDp[combo::dp_level(1, 0)], 0xc);
    CHECK(f.at(ddi::dp_tp_ctl(0), ddi::kTpPatMask, ddi::kTpNormal) < f.at(reg::kPipeConf + reg::kTransEdp, reg::kTransEnable, reg::kTransEnable));
    if (g_card.errors != errors) printf("modeset: ICL eDP failed\n");
}

// ICL pipe C: PG4 and DBUF_S2, its plane in the second slice (vol 12 p.215-217, p.270-271)
void test_icl_pipe_c() {
    const uint32_t errors = g_card.errors;
    IclFw f(1, reg::kDdiModeHdmi, make_edid_modes({k1080}, true));
    f.d.disp.index = 2, f.d.disp.pipe = 2 * reg::kPipeStride;
    uint32_t buf = 0, cur = 0, alloc = 0;
    CHECK(icl_power_on(f.d) && (Model::at(reg::kPwrWellCtl2) & 0xc0) == 0xc0 && (Model::at(reg::kDbufCtlS2) & reg::kDbufState));
    CHECK(icl_ddb(f.d, true, buf, cur, alloc) && alloc == 992 && buf == (2015u << 16 | 1024) && cur == (2047u << 16 | 2016));
    if (g_card.errors != errors) printf("modeset: ICL pipe C failed\n");
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    test_ids();
    test_topology();
    test_lrc();
    test_ppgtt();
    test_pll();
    test_dp();
    test_dp_train();
    test_wm();
    test_modeset_tmds(true);
    test_modeset_tmds(false);
    test_modeset_dp();
    test_skl_wm();
    test_firmware_wm(false);
    test_firmware_wm(true);
    test_skl_latency();
    test_panel_pwm();
    test_console_snapshot();
    test_skl_tmds(true);
    test_skl_tmds(false);
    test_skl_dp();
    test_bdw_edp();
    test_skl_edp();
    test_icl_wm();
    test_icl_tmds(true);
    test_icl_tmds(false);
    test_icl_dp();
    test_icl_edp();
    test_icl_pipe_c();
    test_vcs();
    test_gpu(Platform::kBdw, 0x1616);
    test_gpu(Platform::kChv, 0x22b0);
    test_gpu(Platform::kSkl, 0x1912);
    test_gpu(Platform::kCfl, 0x3ea0);
    test_gpu(Platform::kIcl, 0x8a52);
    printf("%s: %u errors\n", g_card.errors ? "FAIL" : "ok", g_card.errors);
    return g_card.errors != 0;
}
