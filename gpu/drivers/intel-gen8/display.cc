// Intel Gen8 to Gen11 display: keeps the firmware's timing, scales smaller sources and flips the primary plane
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gen8.h"
#include "regs.h"
#include "drivers/intel-common/render.h"
#include "drivers/intel-common/ddi.h"
#include "drivers/intel-common/gmbus.h"

namespace fb::gen8 {

namespace {

constexpr uint32_t kPipes = 3;
constexpr uint32_t kFrameUs = 50000;
constexpr uint32_t kSurfAlignGen9 = 256 * 1024; // SKL, ICL PLANE_SURF: linear and X tiles

uint32_t rd(const Device& d, uint32_t r) { return d.rd(r + d.disp.pipe); }
void wr(const Device& d, uint32_t r, uint32_t v) { d.wr(r + d.disp.pipe, v); }

void wait_surface(Device& d, uint32_t surf, uint32_t timeout_us) {
    // PLANE_SURFLIVE can report low bits (0x20 on CFL) outside the page address.
    (void)d.wait(reg::kPlaneSurfLive + d.disp.pipe, ~(kPage - 1), surf, timeout_us);
}

bool xrgb_linear(const Device& d, uint32_t ctl) {
    if (d.gen9()) return (ctl & (reg::kPlaneFormatGen9 | reg::kPlaneTilingGen9)) == reg::kFmtXrgb8888Gen9;
    return (ctl & (reg::kDspFormatGen8 | reg::kDspTiledGen8)) == reg::kFmtXrgb8888Gen8;
}

// PRI_STRIDE in bytes (BDW), PLANE_STRIDE in cache lines for linear surfaces (SKL)
uint32_t stride_bytes(const Device& d, uint32_t v) { return d.gen9() ? (v & 0x3ff) * 64 : v & 0xffc0; }

// Bytes the plane of pipe `at` reads, from its stride and the pipe's source height
uint64_t plane_bytes(const Device& d, uint32_t at) {
    const uint32_t src = d.rd(reg::kPipeSrc + at);
    return uint64_t{stride_bytes(d, d.rd(reg::kPlaneStride + at))} * ((src & 0xfff) + 1);
}

// Register offset of the BDW panel fitter or the first SKL/ICL scaler of the pipe
uint32_t scaler(const Device& d) {
    const uint32_t p = d.disp.pipe / reg::kPipeStride;
    return p * (d.gen9() ? reg::kPsPipeStride : reg::kPfPipeStride);
}

bool next_frame(const Device& d) {
    const uint32_t f = rd(d, reg::kFrameCount);
    return d.wait_for([&] { return rd(d, reg::kFrameCount) != f; }, kFrameUs);
}

// The frame period from the pipe's vertical blank timestamps, not the polling: the shortest of three, so a vertical
// blank the polling misses does not count
uint32_t measure_refresh(const Device& d) {
    uint32_t stamp = rd(d, reg::kFrameStamp), period = ~0u;
    for (int i = 0; i < 4; ++i) {
        const uint32_t was = stamp;
        if (!d.wait_for([&] { return (stamp = rd(d, reg::kFrameStamp)) != was; }, kFrameUs)) return 0;
        if (i && stamp - was < period) period = stamp - was; // the first change may follow a stale value
    }
    return period ? (1000000 + period / 2) / period : 0;
}

// The transcoder EDP when its input is this pipe (vol 2c TRANS_DDI_FUNC_CTL EDP Input Select), else the pipe's own
void find_transcoder(Device& d) {
    Display& s = d.disp;
    const uint32_t edp = d.rd(reg::kDdiFuncCtlEdp), in = edp >> 12 & 7, pipe = s.pipe / reg::kPipeStride;
    const bool ours = (edp & reg::kDdiFuncEnable) && (in == 0 ? pipe == 0 : in == 5 ? pipe == 1 : in == 6 && pipe == 2);
    s.trans = ours ? reg::kTransEdp : s.pipe;
    const uint32_t func = ours ? edp : d.rd(reg::kDdiFuncCtl + s.trans);
    s.port = ours ? 0 : func >> reg::kDdiSelectShift & 7, s.mode = ours ? reg::kDdiModeDpSst : func >> reg::kDdiModeShift & 7;
    s.active_w = (d.rd(reg::kHtotal + s.trans) & 0x3fff) + 1, s.active_h = (d.rd(reg::kVtotal + s.trans) & 0x3fff) + 1;
    d.log("display: transcoder ", s.trans, " active size ", uint64_t{s.active_w} << 16 | s.active_h);
}

// Pipe source w x h from offset 0 of the pool, scaled to the transcoder's active size with the aspect kept
void program(Device& d, uint32_t w, uint32_t h, uint32_t pitch) {
    const Display& s = d.disp;
    const bool scale = w != s.active_w || h != s.active_h;
    uint32_t fw = s.active_w, fh = s.active_h;
    if (uint64_t{w} * s.active_h > uint64_t{h} * s.active_w) fh = static_cast<uint32_t>(uint64_t{h} * s.active_w / w) & ~1u;
    else fw = static_cast<uint32_t>(uint64_t{w} * s.active_h / h) & ~1u;
    const uint32_t pos = scale ? (s.active_w - fw) / 2 << 16 | (s.active_h - fh) / 2 : 0, size = scale ? fw << 16 | fh : 0;
    const uint32_t sc = scaler(d);
    if (!(rd(d, reg::kPlaneCtl) & reg::kPlaneEnable)) wr(d, reg::kPlaneCtl, s.plane_ctl); // off since a mode set
    (void)next_frame(d); // all of it lands in one vertical blank
    wr(d, reg::kPipeSrc, (w - 1) << 16 | (h - 1));
    if (d.gen9()) {
        // the second scaler of pipes A and B must not scale the pipe or the primary plane too
        const uint32_t second = sc + reg::kPsStride;
        if (s.pipe < 2 * reg::kPipeStride && (d.rd(reg::kPsCtrl + second) & (reg::kScalerEnable | 6u << 25)) == reg::kScalerEnable)
            d.wr(reg::kPsCtrl + second, 0), d.wr(reg::kPsWinSize + second, 0);
        d.wr(reg::kPsCtrl + sc, scale ? reg::kScalerEnable : 0);
        d.wr(reg::kPsWinPos + sc, pos);
        d.wr(reg::kPsWinSize + sc, size); // arms the scaler
        wr(d, reg::kPlaneSize, (h - 1) << 16 | (w - 1));
        wr(d, reg::kPlanePos, 0);
        wr(d, reg::kPlaneStride, pitch / 64);
    } else {
        d.wr(reg::kPfCtl + sc, scale ? reg::kScalerEnable | s.pipe / reg::kPipeStride << 29 : 0);
        d.wr(reg::kPfWinPos + sc, pos);
        d.wr(reg::kPfWinSize + sc, size); // arms the fitter
        wr(d, reg::kPlaneStride, pitch);
    }
    wr(d, reg::kPlaneOffset, 0);
    wr(d, reg::kPlaneSurf, d.pool); // arms the plane
}

bool show_size(Device& d, uint32_t w, uint32_t h) {
    Display& s = d.disp;
    const uint32_t pitch = (w * 4 + 63) & ~63u;
    const bool scale = w != s.active_w || h != s.active_h;
    // vol 2c PS_CTRL, PF_CTRL: no scaling of sources wider than 4096; the firmware's watermarks cover its size
    if (w < 64 || h < 64 || w > s.max_w || h > s.max_h || (scale && w > 4096) || uint64_t{pitch} * h > d.vram_bytes) return false;
    // the copy engine clears the new screen, after all earlier work
    const bool blt = d.bcs && d.bcs->ok && d.hw_fill_rect && d.hw_fill_rect(&d, 0, pitch / 4, 0, 0, w, h, 0);
    Engine* const engines[] = {d.rcs, d.bcs};
    for (Engine* e : engines)
        if (e && e->ok && !engine_idle(*e)) return false;
    if (!blt) {
        for (uint64_t i = 0; i < uint64_t{pitch} / 4 * h; ++i) d.pixels[i] = 0;
        wmb();
    }
    program(d, w, h, pitch);
    d.width = w, d.height = h, d.pitch = pitch, d.fb_bytes = size_t{pitch} * h;
    s.width = w, s.height = h, s.stride = pitch, d.shown = 0;
    wait_surface(d, d.pool, 2 * kFrameUs);
    return true;
}

// GMBUS pin of a DDI port by the platform's PCH, 0 for none
uint32_t ddc_pin(const Device& d, uint32_t port) {
    if (port > 3 && d.chip.platform != Platform::kIcl) return 0;
    switch (d.chip.platform) {
    case Platform::kBdw: case Platform::kSkl: case Platform::kKbl: return reg::kGmbusPinLpt[port];
    case Platform::kCfl: return reg::kGmbusPinCnp[port];
    case Platform::kBxt: case Platform::kGlk: return reg::kGmbusPinBxt[port];
    case Platform::kIcl: return port < 2 ? reg::kGmbusPinCombo + port : port < 6 ? reg::kGmbusPinTc + port - 2 : 0; // TC C-F
    case Platform::kEhl: return port < 3 ? reg::kGmbusPinCombo + port : 0;                         // combo A-C
    default: return 0;
    }
}

// BDW, SKL, KBL and CFL set a timing of the EDID for w x h; else, and on the others, the plane scales to the transcoder
bool set_mode_hook(FbDev* self, uint32_t w, uint32_t h, uint32_t depth) {
    Device& d = dev(self);
    Display& s = d.disp;
    if (depth != 32) return false;
    const uint32_t max_clock = ddi_max_clock(d);
    modes::ModeTiming m;
    if (max_clock && (w != s.active_w || h != s.active_h) && modes::mode_pick(&s.info, w, h, max_clock, m) && m.hdisplay == w &&
        m.vdisplay == h) {
        if (uint64_t{(w * 4 + 63) & ~63u} * h > d.vram_bytes) return false;
        if (!ddi_modeset(d, m)) {
            modes::ModeTiming back;
            if ((s.timing.clock && ddi_modeset(d, s.timing)) || (modes::mode_preferred(s.info, max_clock, back) && ddi_modeset(d, back)))
                (void)show_size(d, s.active_w, s.active_h);
            return false;
        }
    }
    return show_size(d, w, h);
}

bool listed(const gpu::Vec<abi::DrmModeInfo>& out, uint32_t w, uint32_t h) {
    for (const abi::DrmModeInfo& m : out)
        if (m.width == w && m.height == h) return true;
    return false;
}

void get_modes_hook(FbDev* self, gpu::Vec<abi::DrmModeInfo>& out) {
    static constexpr uint16_t kSizes[][2] = {{3840, 2160}, {2560, 1600}, {2560, 1440}, {1920, 1200}, {1920, 1080},
                                             {1680, 1050}, {1600, 1200}, {1600, 900}, {1440, 900}, {1366, 768},
                                             {1280, 1024}, {1280, 800}, {1280, 720}, {1024, 768}, {800, 600}, {640, 480}};
    Device& d = dev(self);
    Display& s = d.disp;
    if (!s.refresh) s.refresh = measure_refresh(d);
    abi::DrmModeInfo m{};
    m.width = s.max_w, m.height = s.max_h, m.refresh_hz = s.refresh;
    m.flags = abi::kDrmModeFlagPreferred;
    (void)out.push(m);
    m.flags = 0;
    // DDI mode set: the EDID timings the port and cdclk carry, the first one wins per size
    if (const uint32_t max_clock = ddi_max_clock(d))
        for (const modes::ModeTiming& t : s.info.modes) {
            if (t.clock > max_clock || (t.flags & modes::kModeInterlace) || listed(out, t.hdisplay, t.vdisplay)) continue;
            if (uint64_t{(t.hdisplay * 4u + 63) & ~63u} * t.vdisplay > d.vram_bytes) continue;
            m.width = t.hdisplay, m.height = t.vdisplay, m.refresh_hz = modes::mode_refresh(t);
            (void)out.push(m);
        }
    m.refresh_hz = s.refresh;
    for (const auto& z : kSizes) {
        if (z[0] > s.max_w || z[1] > s.max_h || listed(out, z[0], z[1])) continue;
        if (z[0] > 4096 || uint64_t{(z[0] * 4u + 63) & ~63u} * z[1] > d.vram_bytes) continue;
        m.width = z[0], m.height = z[1];
        (void)out.push(m);
    }
}

bool arm_surface(Device& d, uint32_t vram_off) {
    if (vram_off % d.scanout_align || vram_off > d.vram_bytes || d.fb_bytes > d.vram_bytes - vram_off) return false;
    // The plane reads linear rows. Resolve just this buffer's tiled colour
    // shadow and finish the copy before arming the flip, as on Gen6.
    if (d.r3d && !before_gpu_read(d, {vram_off, d.fb_bytes})) return false;
    if (!gpu_idle(d)) return false;
    wr(d, reg::kPlaneSurf, d.pool + vram_off);
    return true;
}

// gpu-srv protects both buffers until retirement. The client can draw
// into a third buffer while the plane waits for the next vertical blank.
bool queue_scanout(FbDev* self, uint32_t off) {
    Device& d = dev(self);
    if (d.queued != ~0ull || !arm_surface(d, off)) return false;
    d.queued = off;
    return true;
}

bool scanout_pending(FbDev* self) {
    Device& d = dev(self);
    return d.queued != ~0ull && (rd(d, reg::kPlaneSurfLive) & ~(kPage - 1)) != d.pool + d.queued;
}

bool set_scanout_hook(FbDev* self, uint32_t vram_off, bool vsync) {
    Device& d = dev(self);
    // Retirement must not drain unrelated draws from the following frame.
    if (d.queued != vram_off && !arm_surface(d, vram_off)) return false;
    const uint32_t surf = d.pool + vram_off;
    d.queued = ~0ull;
    d.shown = vram_off;
    // Gen9 latches SURF at vblank even for interval zero. With only two
    // buffers the client can start drawing into the old front on return.
    if (vsync || d.verx10() == 90) wait_surface(d, surf, kFrameUs);
    return true;
}

} // namespace

// The plane that shows the firmware's framebuffer becomes ours; the GGTT ranges the others read stay.
bool display_take(Device& d, uint32_t fb, gpu::Vec<GttRange>& used) {
    bool found = false;
    for (uint32_t p = 0; p < kPipes; ++p) {
        const uint32_t at = p * reg::kPipeStride, ctl = d.rd(reg::kPlaneCtl + at);
        if (!(ctl & reg::kPlaneEnable)) continue;
        const uint32_t surf = d.rd(reg::kPlaneSurf + at) & ~(kPage - 1);
        d.log("display: plane ", ctl, " surface ", surf);
        if (surf == fb && !found && xrgb_linear(d, ctl) && !d.rd(reg::kPlaneOffset + at)) {
            d.disp.pipe = at, d.disp.index = p, found = true;
            continue;
        }
        if (!used.push({surf, surf + ((plane_bytes(d, at) + kPage - 1) & ~uint64_t{kPage - 1})}))
            return d.fail("display: out of memory");
    }
    if (!found) return d.fail("display: no linear XRGB8888 plane shows the firmware framebuffer");
    Display& s = d.disp;
    const uint32_t src = rd(d, reg::kPipeSrc);
    s.width = (src >> 16 & 0x1fff) + 1, s.height = (src & 0xfff) + 1;
    s.stride = stride_bytes(d, rd(d, reg::kPlaneStride));
    d.log("display: pipe ", s.pipe / reg::kPipeStride, " source size ", src);
    if (s.width != d.width || s.height != d.height || s.stride != d.pitch) return d.fail("display: plane differs from the firmware's mode");
    find_transcoder(d);
    s.max_w = s.width, s.max_h = s.height;
    return true;
}

void display_edid(Device& d, uint32_t gmbus0, uint32_t pin) {
    Display& s = d.disp;
    if (!pin || !intel::gmbus_edid(d, gmbus0, pin, s.edid)) {
        s.edid.clear();
        return d.log("display: no EDID, GMBUS pin ", pin);
    }
    d.edid_data = s.edid.data(), d.edid_len = s.edid.size();
    d.log("display: EDID bytes ", s.edid.size(), " GMBUS pin ", pin);
}

// AUX channel of a DDI port. BDW: DDI A in the CPU from cdclk, B-D in the PCH from the raw clock (the firmware's
// divider if RAWCLK_FREQ is unset); SKL+: all in the CPU with sync pulses, ICL keeps the IO select.
intel::AuxCh aux_ch(const Device& d, uint32_t port) {
    if (d.gen9()) {
        const uint32_t ctl = intel::dp_aux_ctl(port);
        return {ctl, reg::kAuxSendGen9 | (d.icl() ? d.rd(ctl) & reg::kAuxIoTbt : 0)};
    }
    const uint32_t ctl = intel::ddi::aux_ctl(port), raw_mhz = d.rd(reg::kRawclkFreq) & 0x3ff;
    if (!port) return {ctl, intel::ddi::aux_send(intel::ddi::bdw_cdclk_khz(d.rd(intel::ddi::kLcpllCtl)))};
    return {ctl, raw_mhz ? intel::ddi::aux_send(raw_mhz * 1000) : intel::ddi::aux_send_div(d.rd(ctl) & reg::kAuxDivMask)};
}

// Receiver capabilities and EDID of the DP sink on the transcoder's port
void display_dp(Device& d) {
    Display& s = d.disp;
    if (d.chip.platform == Platform::kIcl && s.port < 2 && !icl_aux_power_on(d, s.port)) return d.log("display: no AUX power on DDI ", s.port);
    intel::AuxCh ch = aux_ch(d, s.port);
    bool ok = intel::dpcd_read(d, ch, 0, s.dpcd, sizeof(s.dpcd));
    if (!ok && !d.gen9() && s.port && (ch.send & reg::kAuxDivMask) == (intel::ddi::aux_send(intel::ddi::kRawLptHKhz) & reg::kAuxDivMask)) {
        ch.send = intel::ddi::aux_send_div(intel::ddi::kAuxDivLptHRetry);
        ok = intel::dpcd_read(d, ch, 0, s.dpcd, sizeof(s.dpcd));
    }
    if (!ok || !s.dpcd[0]) {
        s.aux = {}, s.edid.clear();
        return d.log("display: no DP sink on DDI ", s.port);
    }
    s.aux = ch;
    d.log("display: DP sink on DDI ", s.port, " DPCD rev ", s.dpcd[0]);
    d.log("display: DP max rate ", s.dpcd[1], " lanes ", s.dpcd[2] & 0x1f);
    if (!intel::aux_edid(d, ch, s.edid)) {
        s.edid.clear();
        return d.log("display: no EDID over AUX");
    }
    d.edid_data = s.edid.data(), d.edid_len = s.edid.size();
    d.log("display: EDID bytes ", s.edid.size(), " over AUX");
}

void display_hooks(Device& d) {
    if (d.chip.platform == Platform::kChv) return chv_display_hooks(d);
    if (d.disp.mode == reg::kDdiModeHdmi || d.disp.mode == reg::kDdiModeDvi) display_edid(d, intel::kGmbusPch, ddc_pin(d, d.disp.port));
    else if (d.disp.mode == reg::kDdiModeDpSst) display_dp(d);
    if (!d.disp.edid.empty() && !modes::edid_parse(d.disp.edid.data(), d.disp.edid.size(), d.disp.info)) d.disp.info.valid = false;
    d.scanout_align = d.gen9() ? kSurfAlignGen9 : kPage;
    d.hw_set_scanout = set_scanout_hook;
    if (d.verx10() == 90) {
        d.hw_queue_scanout = queue_scanout;
        d.hw_scanout_pending = scanout_pending;
    }
    const Display& s = d.disp;
    if (s.active_w < s.width || s.active_h < s.height) return d.log("display: no scaling, active size ", uint64_t{s.active_w} << 16 | s.active_h);
    d.hw_set_mode = set_mode_hook;
    d.hw_get_modes = get_modes_hook;
}

} // namespace fb::gen8
