// Intel Gen8 to Gen11 display: keeps the firmware's timing, scales smaller sources and flips the primary plane
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gen8.h"
#include "core/mem.h"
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

void restore_watermarks(Device& d);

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
        if (d.live_tile) {
            restore_watermarks(d);
            wr(d, reg::kPlaneCtl, rd(d, reg::kPlaneCtl) & ~reg::kPlaneTilingGen9);
        }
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

void retire_tile(Device& d);

void restore_watermarks(Device& d) {
    for (unsigned l = 0; l < 8; ++l) wr(d, reg::kPlaneWm + l * 4, d.linear_wm[l]);
}

// Gen9 fetches Y tiles in groups of four lines, doubled for the memory
// bandwidth workaround. Keep the existing latency allowance and account
// for an extra group at low power levels (display WA 1126).
bool tile_watermarks(Device& d) {
    const uint32_t cfg = rd(d, reg::kPlaneBufCfg);
    const uint32_t start = cfg & 1023, end = (cfg >> 16) & 1023;
    const uint32_t bpl = (d.width * 4 + 511) / 512;
    uint32_t wm[8]{};
    bool lp_ok = true;
    for (unsigned l = 0; l < 8; ++l) {
        const uint32_t old = d.linear_wm[l] = rd(d, reg::kPlaneWm + l * 4);
        if (!lp_ok || !(old & reg::kSklWmEnable)) continue;
        const uint32_t lines = (old >> reg::kSklWmLinesShift) & 31;
        const uint32_t need = (lines < 8 ? 8 : lines) + (l ? 8 : 0);
        const uint32_t blocks = need * bpl + 1;
        if (need > 31 || start + blocks > end || blocks < (old & 1023)) {
            if (!l) return false;
            lp_ok = false;
            continue;
        }
        wm[l] = reg::kSklWmEnable | (need << reg::kSklWmLinesShift) | blocks;
    }
    if (!wm[0]) return false;
    for (unsigned l = 0; l < 8; ++l) wr(d, reg::kPlaneWm + l * 4, wm[l]);
    return true;
}

bool show_size(Device& d, uint32_t w, uint32_t h) {
    if (d.armed_tile) return false;
    Display& s = d.disp;
    const uint32_t pitch = (w * 4 + 63) & ~63u;
    const bool scale = w != s.active_w || h != s.active_h;
    // Vol 2c PS_CTRL, PF_CTRL: no scaling of sources wider than 4096.
    if (w < 64 || h < 64 || w > 8192 || h > 4096 || (scale && w > 4096) || uint64_t{pitch} * h > d.vram_bytes) return false;
    const bool expand = w > s.max_w || h > s.max_h;
    if (expand) {
        // Keep the running eDP link. The larger source uses pages in the
        // driver's GGTT pool, so restore the console before releasing them.
        if (scale || s.expanded || s.timing.clock || s.pipe || s.trans != reg::kTransEdp ||
            s.width != s.max_w || s.height != s.max_h ||
            !wm::supported(d.chip.device) || d.live_tile || d.queued != ~0ull || !s.console.prepare(d, true)) return false;
        const auto& old = s.console.mode;
        if (old.surf != d.pool || (old.ht & 0xffff) + 1 != w || (old.vt & 0xffff) + 1 != h ||
            !(old.scaler & reg::kScalerEnable)) return false;
    }
    // the copy engine clears the new screen, after all earlier work
    const bool blt = d.bcs && d.bcs->ok && d.hw_fill_rect && d.hw_fill_rect(&d, 0, pitch / 4, 0, 0, w, h, 0);
    Engine* const engines[] = {d.rcs, d.bcs};
    for (Engine* e : engines)
        if (e && e->ok && !engine_idle(*e)) return false;
    if (!blt) {
        for (uint64_t i = 0; i < uint64_t{pitch} / 4 * h; ++i) d.pixels[i] = 0;
        wmb();
    }
    if (expand) {
        const auto result = s.console.apply(d);
        if (result == wm::Plan::Result::RestoreFailed) d.hw_lost = true;
        if (result != wm::Plan::Result::Applied) return false;
        s.expanded = true;
    }
    program(d, w, h, pitch);
    if (expand) {
        wm::Firmware now{};
        if (!next_frame(d) || !next_frame(d) || !now.read(d) || now.width() != w || now.height() != h ||
            now.stride * 64 != pitch || now.surf != d.pool || (now.scaler & reg::kScalerEnable)) {
            if (!display_restore(d)) d.hw_lost = true;
            return false;
        }
        s.max_w = w, s.max_h = h;
        d.log("display: native eDP source ", w, " x ", h);
    }
    d.width = w, d.height = h, d.pitch = pitch, d.fb_bytes = size_t{pitch} * h;
    s.width = w, s.height = h, s.stride = pitch, d.shown = 0;
    wait_surface(d, d.pool, 2 * kFrameUs);
    if (d.live_tile) {
        if ((rd(d, reg::kPlaneSurfLive) & ~(kPage - 1)) != d.pool) return d.hw_lost = true, false;
        retire_tile(d);
    }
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
    if (!s.expanded && max_clock && (w != s.active_w || h != s.active_h) && modes::mode_pick(&s.info, w, h, max_clock, m) && m.hdisplay == w &&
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

// The service tracks the linear BO. The plane may instead latch its current
// Y-tiled render target. Keep both allocations pinned across the vblank.
Shadow* scanout_tile(Device& d, uint32_t off) {
    if (!d.scanout_y_align || !off || !d.r3d || d.bpp != 32 || d.fmt != abi::Fmt2d::kXrgb8888) return nullptr;
    for (Shadow* s : d.r3d->shadows) {
        if (s->kind != ShadowKind::kColor || s->src.vram != off || !s->shadow_valid || s->linear || s->scanout ||
            (s->fmt != abi::PipeFmt::kB8G8R8A8Unorm && s->fmt != abi::PipeFmt::kB8G8R8A8Srgb) ||
            s->layers != 1 || !s->mem.pooled || s->mem.gtt % d.scanout_y_align || s->width != d.width ||
            s->height != d.height || s->src_pitch != d.pitch || s->pitch != ((d.width * 4 + 127) & ~127u) ||
            s->mem.size < uint64_t{s->pitch} * ((d.height + 31) & ~31u)) continue;
        return s;
    }
    return nullptr;
}

void retire_tile(Device& d) {
    Shadow* old = d.live_tile;
    d.live_tile = d.armed_tile;
    d.armed_tile = nullptr;
    if (d.live_tile) ++d.tiled_flips;
    if (!old) return;
    old->scanout = false;
    if (old->detached) {
        mem_free(d, old->mem);
        gpu::destroy(old);
    }
}

uint32_t plane_address(const Device& d, uint32_t off) {
    return d.armed_tile ? d.armed_tile->mem.gtt : d.pool + off;
}

bool arm_surface(Device& d, uint32_t vram_off, bool buffered = false) {
    if (vram_off % d.scanout_align || vram_off > d.vram_bytes || d.fb_bytes > d.vram_bytes - vram_off) return false;
    Shadow* tile = buffered ? scanout_tile(d, vram_off) : nullptr;
    if (!tile && d.r3d && !before_gpu_read(d, {vram_off, d.fb_bytes}, d.scanout_mailbox)) return false;
    if (!gpu_idle(d)) return false;
    if (tile && !d.live_tile && !tile_watermarks(d)) return arm_surface(d, vram_off);
    if (!tile && d.live_tile) restore_watermarks(d);
    if (tile) tile->scanout = true;
    d.armed_tile = tile;
    if (tile || d.live_tile) {
        // Linear stride counts cache lines, Y stride counts 128-byte tiles.
        wr(d, reg::kPlaneStride, tile ? tile->pitch / 128 : d.pitch / 64);
        wr(d, reg::kPlaneCtl, (rd(d, reg::kPlaneCtl) & ~reg::kPlaneTilingGen9) | (tile ? reg::kPlaneYGen9 : 0));
    }
    wr(d, reg::kPlaneSurf, plane_address(d, vram_off));
    return true;
}

// gpu-srv protects both buffers until retirement. The client can draw
// into a third buffer while the plane waits for the next vertical blank.
bool queue_scanout(FbDev* self, uint32_t off) {
    Device& d = dev(self);
    if (d.queued != ~0ull || !arm_surface(d, off, true)) return false;
    d.queued = off;
    return true;
}

bool scanout_pending(FbDev* self) {
    Device& d = dev(self);
    return d.queued != ~0ull && (rd(d, reg::kPlaneSurfLive) & ~(kPage - 1)) != plane_address(d, d.queued);
}

bool set_scanout_hook(FbDev* self, uint32_t vram_off, bool vsync) {
    Device& d = dev(self);
    // A lost client or shutdown can request the boot surface before the
    // queued tile has latched. Retire it first so neither pin is lost.
    if (d.armed_tile && d.queued != vram_off) {
        if (d.queued == ~0ull || !set_scanout_hook(self, static_cast<uint32_t>(d.queued), false)) return false;
    }
    // Retirement must not drain unrelated draws from the following frame.
    if (d.queued != vram_off && !arm_surface(d, vram_off)) return false;
    const uint32_t surf = plane_address(d, vram_off);
    d.queued = ~0ull;
    d.shown = vram_off;
    // Gen9 latches SURF at vblank even for interval zero. With only two
    // buffers the client can start drawing into the old front on return.
    if (vsync || d.verx10() == 90) wait_surface(d, surf, kFrameUs);
    if (d.live_tile || d.armed_tile) {
        if ((rd(d, reg::kPlaneSurfLive) & ~(kPage - 1)) != surf) return d.hw_lost = true, false;
        retire_tile(d);
    }
    return true;
}

} // namespace

// Restore the original source and scaler before reducing the watermarks.
// The surface address alone is unchanged, so wait for the new frame.
bool display_restore(Device& d) {
    Display& s = d.disp;
    if (!s.expanded) return true;
    const auto& old = s.console.mode;
    if (!next_frame(d)) return false;
    d.wr(reg::kPipeSrc, old.src);
    d.wr(reg::kPsCtrl, old.scaler);
    d.wr(reg::kPsWinPos, old.pos);
    d.wr(reg::kPsWinSize, old.window);
    d.wr(reg::kPlaneSize, (old.src << 16) | (old.src >> 16));
    d.wr(reg::kPlaneStride, old.stride);
    d.wr(reg::kPlaneSurf, old.surf);
    if (!next_frame(d) || !next_frame(d) || !s.console.restore(d)) return false;
    s.expanded = false;
    return true;
}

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
    if (wm::supported(d.chip.device) && !d.disp.pipe) {
        wm::Plan plan;
        if (plan.prepare(d)) {
            const auto result = plan.apply(d);
            if (result == wm::Plan::Result::Applied) d.log("display: enabled low power watermarks");
            if (result == wm::Plan::Result::Restored) d.log("display: restored firmware watermarks after failed verification");
            if (result == wm::Plan::Result::RestoreFailed) d.log("display: watermark restore not verified");
        }
    }
    if (d.disp.mode == reg::kDdiModeHdmi || d.disp.mode == reg::kDdiModeDvi) display_edid(d, intel::kGmbusPch, ddc_pin(d, d.disp.port));
    else if (d.disp.mode == reg::kDdiModeDpSst) display_dp(d);
    if (!d.disp.edid.empty() && !modes::edid_parse(d.disp.edid.data(), d.disp.edid.size(), d.disp.info)) d.disp.info.valid = false;
    d.scanout_align = d.gen9() ? kSurfAlignGen9 : kPage;
    d.hw_set_scanout = set_scanout_hook;
    if (d.verx10() == 90) {
        d.hw_queue_scanout = queue_scanout;
        d.scanout_mailbox = true;
        if (d.info_hw->llc) d.scanout_y_align = 1u << 20;
        d.hw_scanout_pending = scanout_pending;
    }
    const Display& s = d.disp;
    if (s.active_w < s.width || s.active_h < s.height) return d.log("display: no scaling, active size ", uint64_t{s.active_w} << 16 | s.active_h);
    d.hw_set_mode = set_mode_hook;
    d.hw_get_modes = get_modes_hook;
}

} // namespace fb::gen8
