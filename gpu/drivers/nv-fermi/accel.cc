// NVIDIA GF100 2D/3D acceleration: FbDev hooks on the 3D (0x9097), M2MF (0x9039) and 2D (0x902D) classes
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "accel.h"
#include "sm20.h"
#include "core/mem.h"

#include "usr/usr.h"

namespace fb::nvf {

namespace {

constexpr uint32_t kVtxSegShift = 18, kVtxSegs = 8; // 8 x 256 KiB

struct TexBind {
    uint64_t vram;
    uint32_t w, h;
    uint8_t fmt;
    bool linear, clamp_u, clamp_v, mirror_u, mirror_v;
};

using Shader = Accel::Prog;
using ZSurf = Accel::ZSurf;

// gpu-srv VRAM offsets are relative to the scanout base; the driver pool above them is off limits.
bool to_vram(const Device& d, uint32_t off, uint64_t bytes, uint64_t& vram) {
    vram = d.scanout_vram + off;
    return bytes && vram + bytes <= d.bar1_size - kCpuPoolSize;
}

constexpr uint32_t kMaxDim = 8192;

// Rect inside a pitch_px x kMaxDim surface, computed without 32-bit wrap.
bool rect_ok(uint32_t pitch_px, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    return pitch_px && pitch_px <= kMaxDim && w && h && uint64_t{x} + w <= pitch_px && uint64_t{y} + h <= kMaxDim;
}

// Hand the 3D object back from the pipe path before fixed-function use.
void take_3d(Device& d, Pb& pb) {
    if (d.accel->pipe_state) pipe_leave(d, pb);
}

// Build a fixed-function program once and keep it in the append-only code segment.
const Shader* shader(Device& d, uint32_t key, auto&& build) {
    Accel& a = *d.accel;
    for (uint32_t i = 0; i < a.prog_n; ++i)
        if (a.progs[i].key == key) return &a.progs[i];
    uint32_t words[kMaxProgramWords];
    const Built b = build(words, kMaxProgramWords);
    const uint64_t bytes = (b.words * 4 + kProgramAlign - 1) & ~uint64_t{kProgramAlign - 1};
    if (!b.words || a.code_put + bytes > kCodeAccel || !grow(a.progs, a.prog_cap, a.prog_n + 1)) return nullptr;
    for (size_t i = 0; i < b.words; ++i) d.vwr32(a.code.vram + a.code_put + i * 4, words[i]);
    a.progs[a.prog_n] = {key, static_cast<uint32_t>(a.code_put), b.gprs};
    a.code_put += bytes;
    a.code_dirty = true;
    return &a.progs[a.prog_n++];
}

void m2mf_upload(Device& d, uint64_t vram, const uint32_t* src, uint32_t words) {
    while (words) {
        const uint32_t n = words < kM2mfChunk ? words : kM2mfChunk;
        Pb pb(d, 8 + n);
        if (!pb.ok()) return;
        const uint64_t va = kVmBase + vram;
        pb.sq(kM2mf, 0x0238, hi(va), lo(va));
        pb.sq(kM2mf, 0x031c, n * 4, 1);
        pb.sq(kM2mf, 0x0300, 0x100111);
        pb.ni(kM2mf, 0x0304, n);
        for (uint32_t i = 0; i < n; ++i) pb.word(src[i]);
        src += n;
        vram += n * 4ull;
        words -= n;
    }
}

} // namespace

// Inline M2MF upload of arbitrary bytes, ordered with the channel; the last word may be partial.
void m2mf_push(Device& d, uint64_t vram, const void* src, uint32_t bytes) {
    const auto* p = static_cast<const uint8_t*>(src);
    while (bytes) {
        const uint32_t n = bytes < kM2mfChunk * 4 ? bytes : kM2mfChunk * 4, words = (n + 3) / 4;
        Pb pb(d, 8 + words);
        if (!pb.ok()) return;
        const uint64_t va = kVmBase + vram;
        pb.sq(kM2mf, 0x0238, hi(va), lo(va));
        pb.sq(kM2mf, 0x031c, n, 1);
        pb.sq(kM2mf, 0x0300, 0x100111);
        pb.ni(kM2mf, 0x0304, words);
        for (uint32_t i = 0; i < words; ++i) {
            uint32_t w = 0;
            __builtin_memcpy(&w, p + i * 4, i * 4 + 4 <= n ? 4 : n - i * 4);
            pb.word(abi::le32_to_cpu(w));
        }
        p += n;
        vram += n;
        bytes -= n;
    }
}

namespace {

void rt_pitch(Pb& pb, uint64_t vram, uint32_t pitch_bytes, uint32_t height) {
    const uint64_t va = kVmBase + vram;
    pb.sq(k3d, 0x0800, hi(va), lo(va), pitch_bytes, height, 0xcf, 0x1000, 1, 0, 0);
    pb.sq(k3d, 0x121c, 0x0fac6881);
}

uint32_t rows_avail(const Device& d, uint64_t vram, uint32_t pitch_bytes) {
    const uint64_t avail = d.bar1_size - kCpuPoolSize - vram;
    const uint64_t cap = uint64_t{kMaxDim} * pitch_bytes;
    return static_cast<uint32_t>(avail < cap ? avail : cap) / pitch_bytes;
}

bool zeta_fits(const Device& d, uint64_t vram, uint32_t pitch_px, uint32_t h, uint32_t bpp) {
    const uint64_t bl_pitch = (static_cast<uint64_t>(pitch_px) * bpp + 63) & ~63ull;
    // Block-linear (1 GOB high) must stay inside the pitch-sized BO gpu-srv allocated.
    return bl_pitch == static_cast<uint64_t>(pitch_px) * bpp && !(h & 7) &&
           vram + bl_pitch * h <= d.bar1_size - kCpuPoolSize;
}

void bind_zeta(Pb& pb, const ZSurf& z) {
    const uint64_t va = (z.z24 ? kVmZ24Base : kVmZ16Base) + z.vram;
    pb.sq(k3d, 0x0fe0, hi(va), lo(va), z.z24 ? 0x16 : 0x13, 0, 0);
    pb.imm(k3d, 0x1538, 1);
    pb.sq(k3d, 0x1228, z.pitch_px, z.height, 0x00010001);
    pb.imm(k3d, 0x179c, 0);
}

// ---- 2D ----

bool hw_fill_rect(FbDev* self, uint32_t dst, uint32_t pitch_px, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                  uint32_t rgb) {
    Device& d = dev(self);
    uint64_t vram;
    const uint32_t pitch = pitch_px * 4;
    if (!rect_ok(pitch_px, x, y, w, h) || !to_vram(d, dst, uint64_t{y + h} * pitch, vram)) return false;
    Pb pb(d, 40 + kPipeLeaveWords);
    if (!pb.ok()) return false;
    take_3d(d, pb);
    auto ch = [&](uint32_t s) { return fu(static_cast<float>((rgb >> s) & 0xff) / 255.0f); };
    pb.sq(k3d, 0x0d80, ch(16), ch(8), ch(0), ch(24));
    rt_pitch(pb, vram, pitch, y + h);
    pb.imm(k3d, 0x1538, 0);
    pb.sq(k3d, 0x0ff4, w << 16 | x, h << 16 | y);
    pb.sq(k3d, 0x19d0, 0x3c);
    return true;
}

void blit_once(Pb& pb, uint64_t dst, uint64_t src, uint32_t pitch, uint32_t rows, uint32_t pitch_px, uint32_t dx,
               uint32_t dy, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
    const uint64_t dva = kVmBase + dst, sva = kVmBase + src;
    pb.sq(k2d, 0x0200, 0xcf, 1);
    pb.sq(k2d, 0x0214, pitch, pitch_px, rows, hi(dva), lo(dva));
    pb.sq(k2d, 0x0230, 0xcf, 1);
    pb.sq(k2d, 0x0244, pitch, pitch_px, rows, hi(sva), lo(sva));
    pb.imm(k2d, 0x088c, 0);
    pb.sq(k2d, 0x08b0, dx, dy, w, h);
    pb.sq(k2d, 0x08c0, 0, 1, 0, 1);
    pb.sq(k2d, 0x08d0, 0, sx, 0, sy);
}

// Overlapping copies inside one surface are split into non-overlapping bands with an idle in between.
bool hw_blit_2d(FbDev* self, uint32_t dst, uint32_t src, uint32_t pitch_px, uint32_t dx, uint32_t dy, uint32_t sx,
                uint32_t sy, uint32_t w, uint32_t h) {
    Device& d = dev(self);
    if (!rect_ok(pitch_px, dx, dy, w, h) || !rect_ok(pitch_px, sx, sy, w, h)) return false;
    const uint32_t pitch = pitch_px * 4;
    const uint32_t rows = (dy > sy ? dy : sy) + h;
    uint64_t dv, sv;
    if (!to_vram(d, dst, uint64_t{rows} * pitch, dv) || !to_vram(d, src, uint64_t{rows} * pitch, sv)) return false;
    const bool same = dv == sv;
    const bool overlap = same && dx < sx + w && sx < dx + w && dy < sy + h && sy < dy + h && (dx != sx || dy != sy);
    if (!overlap) {
        Pb pb(d, 32);
        if (!pb.ok()) return false;
        blit_once(pb, dv, sv, pitch, rows, pitch_px, dx, dy, sx, sy, w, h);
        return true;
    }
    if (dy != sy) {
        const uint32_t band = dy > sy ? dy - sy : sy - dy;
        for (uint32_t done = 0; done < h; done += band) {
            const uint32_t n = h - done < band ? h - done : band;
            const uint32_t off = dy > sy ? h - done - n : done;
            Pb pb(d, 34);
            if (!pb.ok()) return false;
            blit_once(pb, dv, sv, pitch, rows, pitch_px, dx, dy + off, sx, sy + off, w, n);
            pb.imm(k2d, 0x0110, 0);
        }
    } else {
        const uint32_t band = dx > sx ? dx - sx : sx - dx;
        for (uint32_t done = 0; done < w; done += band) {
            const uint32_t n = w - done < band ? w - done : band;
            const uint32_t off = dx > sx ? w - done - n : done;
            Pb pb(d, 34);
            if (!pb.ok()) return false;
            blit_once(pb, dv, sv, pitch, rows, pitch_px, dx + off, dy, sx + off, sy, n, h);
            pb.imm(k2d, 0x0110, 0);
        }
    }
    return true;
}

// Expand MSB-first rows (byte padded) on the CPU and stream them through M2MF to keep stream order.
bool hw_blit_mono1bpp(FbDev* self, uint32_t dst, uint32_t pitch_px, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      uint32_t fg, uint32_t bg, const uint8_t* bits, size_t bits_len) {
    Device& d = dev(self);
    const uint32_t stride = (w + 7) / 8;
    uint64_t vram;
    if (!rect_ok(pitch_px, x, y, w, h) || uint64_t{stride} * h > bits_len ||
        !to_vram(d, dst, uint64_t{y + h} * pitch_px * 4, vram))
        return false;
    auto* row = static_cast<uint32_t*>(usr::malloc(w * 4));
    if (!row) return false;
    for (uint32_t r = 0; r < h; ++r) {
        const uint8_t* b = bits + static_cast<size_t>(r) * stride;
        for (uint32_t c = 0; c < w; ++c) row[c] = ((b[c >> 3] & (0x80 >> (c & 7))) ? fg : bg) & 0x00ffffff;
        m2mf_upload(d, vram + (static_cast<uint64_t>(y + r) * pitch_px + x) * 4, row, w);
    }
    usr::free(row);
    return true;
}

bool hw_upload_tex(FbDev* self, uint32_t tex, uint32_t tex_w, uint32_t tex_h, uint32_t x, uint32_t y, uint32_t w,
                   uint32_t h, const uint32_t* px) {
    Device& d = dev(self);
    uint64_t vram;
    if (!w || !h || uint64_t{x} + w > tex_w || uint64_t{y} + h > tex_h ||
        !to_vram(d, tex, uint64_t{tex_w} * tex_h * 4, vram))
        return false;
    for (uint32_t r = 0; r < h; ++r) m2mf_upload(d, vram + (uint64_t{y + r} * tex_w + x) * 4, px + uint64_t{r} * w, w);
    return true;
}

void hw_wait_idle(FbDev* self) {
    Device& d = dev(self);
    (void)fence_wait(d, fence_emit(d));
}

// ---- depth ----

bool clear_zs(Device& d, uint32_t off, uint32_t pitch_px, uint32_t w, uint32_t h, bool z24, uint32_t zbits,
              uint32_t stencil, uint32_t mode) {
    uint64_t vram;
    const uint32_t bpp = z24 ? 4 : 2;
    if (!rect_ok(pitch_px, 0, 0, w, h) || !to_vram(d, off, uint64_t{pitch_px} * h * bpp, vram) ||
        !zeta_fits(d, vram, pitch_px, h, bpp)) {
        if (d.accel->z.vram == d.scanout_vram + off) d.accel->z = {};
        return false;
    }
    ZSurf& z = d.accel->z;
    z = {vram, pitch_px, h, z24};
    const float depth = z24 ? static_cast<float>(zbits & 0xffffff) / 16777215.0f : static_cast<float>(zbits) / 65535.0f;
    Pb pb(d, 32 + kPipeLeaveWords);
    if (!pb.ok()) return false;
    take_3d(d, pb);
    pb.sq(k3d, 0x0d90, fu(depth));
    pb.sq(k3d, 0x0da0, stencil & 0xff);
    pb.sq(k3d, 0x0ff4, w << 16, h << 16);
    bind_zeta(pb, z);
    pb.imm(k3d, 0x15d0, 0);
    pb.sq(k3d, 0x19d0, mode);
    return true;
}

bool hw_clear_z16(FbDev* self, uint32_t off, uint32_t pitch_px, uint32_t w, uint32_t h, uint16_t z16) {
    return clear_zs(dev(self), off, pitch_px, w, h, false, z16, 0, 1);
}

bool hw_clear_z24s8(FbDev* self, uint32_t off, uint32_t pitch_px, uint32_t w, uint32_t h, uint32_t z24s8,
                    uint32_t mask) {
    const uint32_t mode = ((mask & 1) ? 1u : 0u) | ((mask & 2) ? 2u : 0u);
    if (!mode) return true;
    return clear_zs(dev(self), off, pitch_px, w, h, true, z24s8 & 0xffffff, z24s8 >> 24, mode);
}

// ---- 3D state hooks ----

void hw_set_3d_state(FbDev* self, uint32_t flags, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) {
    Accel& a = *dev(self).accel;
    a.flags = flags;
    a.sc_x = sx;
    a.sc_y = sy;
    a.sc_w = sw;
    a.sc_h = sh;
}

void hw_set_alpha_func(FbDev* self, uint32_t func, uint8_t ref) {
    Accel& a = *dev(self).accel;
    a.alpha_func = func;
    a.alpha_ref = ref;
}

void hw_set_fog(FbDev* self, bool enabled, uint32_t rgb) {
    Accel& a = *dev(self).accel;
    a.fog = enabled;
    a.fog_rgb = rgb;
}

void hw_set_stencil(FbDev* self, uint32_t func, uint8_t ref, uint8_t mask, uint8_t wmask, uint32_t sfail,
                    uint32_t zfail, uint32_t zpass) {
    Accel& a = *dev(self).accel;
    a.st_func = func;
    a.st_ref = ref;
    a.st_mask = mask;
    a.st_wmask = wmask;
    a.st_sfail = sfail;
    a.st_zfail = zfail;
    a.st_zpass = zpass;
}

void hw_set_z_format(FbDev* self, bool z24s8) { dev(self).accel->z24s8 = z24s8; }

// Pitch TICs carry a single level, so mip chains are sampled from level 0 only.
void hw_set_tex_meta(FbDev* self, uint32_t unit, uint8_t fmt, uint8_t, const uint32_t*) {
    if (unit < 2) dev(self).accel->tex_fmt[unit] = fmt;
}

// ---- 3D draws ----

struct Draw {
    uint32_t dst, pitch_px, z_off;
    bool z_write;
    TexBind tex[2];
    uint32_t ntex;
    uint32_t tex1_flags;
    const void* verts;
    uint32_t stride, tris;
};

uint32_t tex_bpp(uint8_t fmt) { return fmt ? 2 : 4; }

bool tex_bind(const Device& d, uint32_t off, uint32_t w, uint32_t h, uint8_t fmt, TexBind& t) {
    uint64_t vram;
    if (!w || !h || w > 0x10000 || h > 0x10000 || !to_vram(d, off, uint64_t{w} * h * tex_bpp(fmt), vram)) return false;
    t = {vram, w, h, fmt, false, false, false, false, false};
    return true;
}

// Write one TIC/TSC pair into a ring slot whose previous user has completed.
uint32_t tex_entry(Device& d, const TexBind& t) {
    Accel& a = *d.accel;
    const uint32_t idx = a.tex_next;
    a.tex_next = (a.tex_next + 1) % kTexAccel;
    wait_seq(d, a.tex_seq[idx]);
    a.tex_seq[idx] = next_seq(d);

    constexpr uint32_t kTicFmt[] = {0x2a712488, 0x3a712495, 0x2a712492, 0x2a712494};
    const uint64_t va = kVmBase + t.vram;
    const uint32_t tic[8] = {kTicFmt[t.fmt < 4 ? t.fmt : 0], lo(va), 0xc005d000 | hi(va), t.w * tex_bpp(t.fmt), t.w,
                             0x00010000 | t.h, 0, 0};
    auto wrap = [](bool clamp, bool mirror) { return clamp ? 2u : mirror ? 1u : 0u; };
    const uint32_t filt = t.linear ? 2 : 1;
    const uint32_t tsc[8] = {0x00026000 | wrap(t.clamp_u, t.mirror_u) | wrap(t.clamp_v, t.mirror_v) << 3 | 2u << 6,
                             filt | filt << 4 | 1u << 6, 0x00f00000, 0, 0, 0, 0, 0};
    for (uint32_t i = 0; i < 8; ++i) {
        d.vwr32(a.txc.vram + idx * 32ull + i * 4, tic[i]);
        d.vwr32(a.txc.vram + 0x10000 + idx * 32ull + i * 4, tsc[i]);
    }
    return idx;
}

void emit_blend_zsa(Device& d, Pb& pb, bool has_z, bool z_write) {
    const Accel& a = *d.accel;
    const uint32_t st = a.flags;
    pb.imm(k3d, 0x19c4, 0);
    pb.imm(k3d, 0x12e4, 0);
    const bool blend = st & abi::k3dStateBlend;
    uint32_t src = 0x4302, dst = 0x4303;
    if (st & abi::k3dStateBlendAdd) src = dst = 0x4001;
    else if (st & abi::k3dStateBlendMul2x) src = 0x4306, dst = 0x4300;
    else if (st & abi::k3dStateBlendMul) src = 0x4306, dst = 0x4000;
    else if (st & abi::k3dStateBlendSrcCol) src = 0x4307, dst = 0x4301;
    else if (st & abi::k3dStateBlendDstA) src = 0x4304, dst = 0x4305;
    if (blend) {
        pb.sq(k3d, 0x1340, 0x8006, src, dst, 0x8006, src);
        pb.sq(k3d, 0x1358, dst);
    }
    pb.sq(k3d, 0x1360, blend ? 1 : 0);
    pb.imm(k3d, 0x0f90, 1);
    pb.sq(k3d, 0x1a00, (st & abi::k3dStateNoColorWrite) ? 0 : 0x1111);

    const bool z_en = has_z && (st & abi::k3dStateDepthTest);
    const bool z_wr = has_z && (z_write || (st & abi::k3dStateDepthWrite));
    uint32_t zf = 0x201;
    if (st & abi::k3dStateDepthAlways) zf = 0x207;
    else if (st & abi::k3dStateDepthLeq) zf = 0x203;
    else if (st & abi::k3dStateDepthGeq) zf = 0x206;
    else if (st & abi::k3dStateDepthGt) zf = 0x204;
    else if (st & abi::k3dStateDepthEq) zf = 0x202;
    else if (st & abi::k3dStateDepthNeq) zf = 0x205;
    // GL writes depth only while the test is enabled; ALWAYS keeps z_write-only draws working.
    pb.imm(k3d, 0x12cc, (z_en || z_wr) ? 1 : 0);
    pb.imm(k3d, 0x12e8, z_wr ? 1 : 0);
    pb.sq(k3d, 0x130c, z_en ? zf : 0x207);
    pb.imm(k3d, 0x19bc, 0);

    const bool st_en = has_z && a.z.z24 && (st & abi::k3dStateStencilTest);
    if (st_en) {
        pb.sq(k3d, 0x1380, 1, nv_stencil_op(a.st_sfail), nv_stencil_op(a.st_zfail), nv_stencil_op(a.st_zpass),
              nv_cmp(a.st_func));
        pb.sq(k3d, 0x1394, a.st_ref, a.st_mask, a.st_wmask);
    } else {
        pb.imm(k3d, 0x1380, 0);
    }
    pb.imm(k3d, 0x1594, 0);

    const bool at = st & abi::k3dStateAlphaTest;
    pb.imm(k3d, 0x12ec, at ? 1 : 0);
    if (at) pb.sq(k3d, 0x1310, fu(static_cast<float>(a.alpha_ref) / 255.0f), nv_cmp(a.alpha_func));
}

bool draw(Device& d, const Draw& dr) {
    Accel& a = *d.accel;
    if (!dr.tris || !rect_ok(dr.pitch_px, 0, 0, 1, 1)) return false;
    const uint32_t pitch = dr.pitch_px * 4;
    uint64_t dst;
    if (!to_vram(d, dr.dst, pitch, dst)) return false;
    const uint32_t W = dr.pitch_px, H = rows_avail(d, dst, pitch);
    if (!W || !H) return false;
    const bool has_z = dr.z_off != 0xffffffffu;
    if (has_z && a.z.vram != d.scanout_vram + dr.z_off) return false;

    // Fixed-function program selection
    const bool dual = dr.ntex == 2;
    const uint32_t st = a.flags;
    const bool decal1 = dual && (dr.tex1_flags & abi::kDualTex1Decal);
    const bool add1 = dual && !decal1 && (dr.tex1_flags & abi::kDualTex1Add);
    const bool mod2x1 = dual && !decal1 && !add1 && (dr.tex1_flags & abi::kDualTex1Mod2x);
    FpDesc fd;
    fd.textures = static_cast<uint8_t>(dr.ntex);
    fd.env0 = (st & abi::k3dStateTexAdd) ? TexEnv::kAdd : (st & abi::k3dStateTexMod2x) ? TexEnv::kModulate2x : TexEnv::kModulate;
    fd.env1 = decal1 ? TexEnv::kDecal : add1 ? TexEnv::kAdd : mod2x1 ? TexEnv::kModulate2x : TexEnv::kModulate;
    fd.color_sum = st & abi::k3dStateColorSum;
    fd.fog = a.fog ? FogSrc::kSpecAlpha : FogSrc::kNone;
    VpDesc vd;
    vd.color1 = fd.color_sum || a.fog;
    vd.texcoords = static_cast<uint8_t>(dr.ntex);
    const uint32_t vkey = 0x80000000u | (vd.color1 ? 1u : 0u) | uint32_t{vd.texcoords} << 1;
    const uint32_t fkey = fd.textures | uint32_t(fd.env0) << 2 | uint32_t(fd.env1) << 5 | (fd.color_sum ? 1u << 8 : 0u) |
                          uint32_t(fd.fog) << 9;
    const Shader* vp = shader(d, vkey, [&](uint32_t* o, size_t n) { return nvf_build_vp(o, n, vd); });
    const Shader* fp = shader(d, fkey, [&](uint32_t* o, size_t n) { return nvf_build_fp(o, n, fd); });
    if (!vp || !fp) return false;

    const uint32_t per_seg = static_cast<uint32_t>(a.vtx.seg_bytes()) / (3 * dr.stride);
    const auto* src = static_cast<const uint8_t*>(dr.verts);
    for (uint32_t done = 0; done < dr.tris;) {
        const uint32_t tris = dr.tris - done < per_seg ? dr.tris - done : per_seg;
        const uint32_t bytes = tris * 3 * dr.stride; // <= one ring segment
        uint64_t vb;
        if (!a.vtx.alloc(d, bytes, 256, vb)) return false;
        // ABI vertex layout matches the shader input; only rhw = 0 needs patching.
        for (uint32_t i = 0; i < bytes; i += 4) {
            uint32_t v;
            __builtin_memcpy(&v, src + i, 4);
            if ((i % dr.stride) == 12 && (v & 0x7fffffff) == 0) v = fu(1.0f);
            d.vwr32(vb + i, v);
        }
        uint32_t tix[2]{};
        for (uint32_t t = 0; t < dr.ntex; ++t) tix[t] = tex_entry(d, dr.tex[t]);

        Pb pb(d, 300 + kPipeLeaveWords);
        if (!pb.ok()) return false;
        take_3d(d, pb);
        if (a.code_dirty) {
            pb.sq(k3d, 0x021c, 0x1011);
            a.code_dirty = false;
        }
        rt_pitch(pb, dst, pitch, H);
        pb.sq(k3d, 0x0ff4, W << 16, H << 16);
        if (has_z) bind_zeta(pb, a.z);
        else pb.imm(k3d, 0x1538, 0);

        pb.sq(k3d, 0x0a00, fu(W * 0.5f), fu(H * 0.5f), fu(1.0f), fu(W * 0.5f), fu(H * 0.5f), fu(0.0f));
        pb.sq(k3d, 0x0c00, W << 16, H << 16);
        if (st & abi::k3dStateScissor) {
            const uint32_t x1 = a.sc_x + a.sc_w > W ? W : a.sc_x + a.sc_w, y1 = a.sc_y + a.sc_h > H ? H : a.sc_y + a.sc_h;
            pb.sq(k3d, 0x0e04, x1 << 16 | a.sc_x, y1 << 16 | a.sc_y);
        } else {
            pb.sq(k3d, 0x0e04, 0xffff0000, 0xffff0000);
        }

        const uint64_t cbva = a.cb.va();
        auto ch = [&](uint32_t s) { return fu(static_cast<float>((a.fog_rgb >> s) & 0xff) / 255.0f); };
        pb.sq(k3d, 0x2380, cb::kSize, hi(cbva), lo(cbva));
        pb.one_inc(k3d, 0x238c, 1 + 16);
        pb.word(0);
        const uint32_t c0[16] = {fu(2.0f / W), fu(2.0f / H), fu(1.0f), 0, fu(-1.0f), fu(-1.0f), 0, 0,
                                 ch(16),       ch(8),        ch(0),    0, 0,         0,         0, 0};
        for (uint32_t v : c0) pb.word(v);

        emit_blend_zsa(d, pb, has_z, dr.z_write);

        if (dr.ntex) {
            pb.imm(k3d, 0x1334, 0);
            pb.imm(k3d, 0x1330, 0);
            pb.imm(k3d, 0x1338, 0);
            pb.ni(k3d, 0x2480, dr.ntex);
            for (uint32_t t = 0; t < dr.ntex; ++t) pb.word(tix[t] << 12 | t << 4 | 1);
            pb.ni(k3d, 0x2484, dr.ntex);
            for (uint32_t t = 0; t < dr.ntex; ++t) pb.word(tix[t] << 9 | t << 1 | 1);
        }

        pb.sq(k3d, 0x2040, 0x11, vp->off);
        pb.sq(k3d, 0x204c, vp->gprs);
        pb.sq(k3d, 0x2140, 0x51, fp->off);
        pb.sq(k3d, 0x214c, fp->gprs);
        pb.sq(k3d, 0x0360, 0x20164010, 0x20);
        pb.sq(k3d, 0x196c, 0);

        pb.sq(k3d, 0x1160, 0x38200000, 0x91400000 | 16u << 7, 0x91400000 | 20u << 7, 0x38800000 | 24u << 7,
              dual ? 0x38800000 | 32u << 7 : 0x3a400040);
        const uint64_t vva = kVmBase + vb;
        pb.sq(k3d, 0x1c00, 0x1000 | dr.stride, hi(vva), lo(vva));
        pb.sq(k3d, 0x1f00, hi(vva + bytes - 1), lo(vva + bytes - 1));
        pb.imm(k3d, 0x142c, 0);
        pb.imm(k3d, 0x1618, 4);
        pb.sq(k3d, 0x0d74, 0, tris * 3);
        pb.imm(k3d, 0x1614, 0);

        src += bytes;
        done += tris;
    }
    return true;
}

TexBind tex_state(TexBind t, bool lin, bool cu, bool cv, bool mu, bool mv) {
    t.linear = lin;
    t.clamp_u = cu;
    t.clamp_v = cv;
    t.mirror_u = mu;
    t.mirror_v = mv;
    return t;
}

bool hw_draw_tex_tris_f(FbDev* self, uint32_t dst, uint32_t pitch_px, uint32_t z_off, bool z_write, uint32_t tex,
                        uint32_t tw, uint32_t th, const abi::GpuWarpVtx1F* v, uint32_t tris) {
    Device& d = dev(self);
    const Accel& a = *d.accel;
    Draw dr{dst, pitch_px, z_off, z_write, {}, 1, 0, v, sizeof(abi::GpuWarpVtx1F), tris};
    TexBind t;
    if (!tex_bind(d, tex, tw, th, a.tex_fmt[0], t)) return false;
    const uint32_t st = a.flags;
    dr.tex[0] = tex_state(t, st & abi::k3dStateTexFilterLin, st & abi::k3dStateTexClampU, st & abi::k3dStateTexClampV,
                          st & abi::k3dStateTexMirrorU, st & abi::k3dStateTexMirrorV);
    return draw(d, dr);
}

bool hw_draw_dual_tex_tris_f(FbDev* self, uint32_t dst, uint32_t pitch_px, uint32_t z_off, bool z_write,
                             uint32_t tex0, uint32_t t0w, uint32_t t0h, uint32_t tex1, uint32_t t1w, uint32_t t1h,
                             uint32_t t1f, const abi::GpuWarpVtx2F* v, uint32_t tris) {
    Device& d = dev(self);
    const Accel& a = *d.accel;
    Draw dr{dst, pitch_px, z_off, z_write, {}, 2, t1f, v, sizeof(abi::GpuWarpVtx2F), tris};
    TexBind t0, t1;
    if (!tex_bind(d, tex0, t0w, t0h, a.tex_fmt[0], t0) || !tex_bind(d, tex1, t1w, t1h, a.tex_fmt[1], t1)) return false;
    const uint32_t st = a.flags;
    dr.tex[0] = tex_state(t0, st & abi::k3dStateTexFilterLin, st & abi::k3dStateTexClampU, st & abi::k3dStateTexClampV,
                          st & abi::k3dStateTexMirrorU, st & abi::k3dStateTexMirrorV);
    dr.tex[1] = tex_state(t1, t1f & abi::kDualTex1FilterLin, t1f & abi::kDualTex1ClampU, t1f & abi::kDualTex1ClampV,
                          false, false);
    return draw(d, dr);
}

// One-time object binding and 3D defaults (Mesa nvc0_screen_create order, macros replaced by direct methods).
bool init_classes(Device& d) {
    Accel& a = *d.accel;
    const uint64_t code = a.code.va(), runout = a.runout.va(), tls = a.tls.va(), vab = a.vab.va();
    const uint64_t tic = a.txc.va(), tsc = tic + 0x10000, cbva = a.cb.va();
    {
        Pb pb(d, 64);
        if (!pb.ok()) return false;
        pb.sq(k3d, 0x0000, 0x9097);
        pb.sq(kM2mf, 0x0000, 0x9039);
        pb.sq(k2d, 0x0000, 0x902d);
        pb.sq(k2d, 0x0260, 0);
        pb.sq(k2d, 0x02ac, 3);
        pb.sq(k2d, 0x0290, 0);
        pb.sq(k2d, 0x029c, 0);
        pb.sq(k2d, 0x0884, 0x3f);
        pb.sq(k2d, 0x0888, 1);
        pb.sq(k2d, 0x026c, 1);
        pb.sq(k2d, 0x02b8, 0);
    }
    {
        Pb pb(d, 400);
        if (!pb.ok()) return false;
        pb.sq(k3d, 0x1558, 1);
        pb.sq(k3d, 0x0de4, 0x17);
        pb.sq(k3d, 0x19cc, 0);
        pb.sq(k3d, 0x19e0, 0, 0, 0, 0, 0, 0, 0, 0);
        pb.sq(k3d, 0x121c, 1);
        pb.sq(k3d, 0x15b4, 0);
        pb.sq(k3d, 0x1534, 0);
        pb.sq(k3d, 0x15d0, 0);
        pb.sq(k3d, 0x153c, 0);
        pb.sq(k3d, 0x020c, 1);
        pb.sq(k3d, 0x0de8, 1);
        pb.sq(k3d, 0x133c, 1);
        pb.sq(k3d, 0x135c, 0);
        pb.sq(k3d, 0x12d4, 0x1d01);
        pb.sq(k3d, 0x1664, 0);
        pb.sq(k3d, 0x0d64, 8);
        pb.sq(k3d, 0x151c, 1);
        pb.sq(k3d, 0x10cc, 0xff);
        pb.sq(k3d, 0x10e0, 0xff, 0xff);
        pb.sq(k3d, 0x10ec, 0xff, 0xff);
        pb.sq(k3d, 0x074c, 0x3f);
        pb.sq(k3d, 0x16a8, 0x00030003);
        pb.sq(k3d, 0x1794, 0x00020002);
        pb.sq(k3d, 0x12ac, 0);
        pb.sq(k3d, 0x0218, 0x10);
        pb.sq(k3d, 0x10fc, 0x10);
        pb.sq(k3d, 0x1290, 0x10);
        pb.sq(k3d, 0x12d8, 0x10, 0x10);
        pb.sq(k3d, 0x1140, 0x10);
        pb.sq(k3d, 0x1610, 0x0e);
        pb.sq(k3d, 0x164c, 0x1000);
        pb.sq(k3d, 0x030c, 0);
        pb.sq(k3d, 0x0300, 3);
        pb.sq(k3d, 0x02d0, 0x3fffff);
        pb.sq(k3d, 0x0fdc, 1);
        pb.sq(k3d, 0x19c0, 1);
        pb.sq(k3d, 0x075c, 3);
        pb.sq(k3d, 0x1608, hi(code), lo(code));
        pb.sq(k3d, 0x0f84, hi(runout), lo(runout));
        pb.sq(k3d, 0x0790, hi(tls), lo(tls), static_cast<uint32_t>(a.tls.size >> 32), static_cast<uint32_t>(a.tls.size));
        pb.sq(k3d, 0x07a0, 0);
        pb.sq(k3d, 0x077c, 0xff000000);
        pb.sq(k3d, 0x17bc, hi(vab), lo(vab), 3);
        pb.sq(k3d, 0x1574, hi(tic), lo(tic), kTexEntries - 1);
        pb.sq(k3d, 0x155c, hi(tsc), lo(tsc), kTexEntries - 1);
        pb.sq(k3d, 0x13ac, 0);
        pb.sq(k3d, 0x0df8, 0, 0);
        pb.sq(k3d, 0x1590, 0x3f);
        pb.sq(k3d, 0x1950, 0);
        pb.sq(k3d, 0x0d00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        pb.sq(k3d, 0x194c, 0);
        pb.sq(k3d, 0x197c, 0);
        pb.sq(k3d, 0x10f8, 0);
        pb.sq(k3d, 0x192c, 1);
        for (uint32_t i = 0; i < 16; ++i) pb.sq(k3d, 0x0c08 + i * 16, fu(0.0f), fu(1.0f));
        pb.sq(k3d, 0x193c, 0x2);
        for (uint32_t i = 0; i < 16; ++i) pb.sq(k3d, 0x0e00 + i * 16, 1, 0x40000000, 0x40000000);
        pb.sq(k3d, 0x0dac, 0x1b02);
        pb.sq(k3d, 0x0db0, 0x1b02);
        pb.sq(k3d, 0x037c, 1);
        pb.sq(k3d, 0x0fac, 1);
        pb.sq(k3d, 0x2100, 0x40);
        pb.sq(k3d, 0x15cc, 0);
        pb.sq(k3d, 0x20c0, 0x30);
        pb.sq(k3d, 0x02ec, 0x60);
        pb.sq(k3d, 0x0dcc, 3);
        pb.sq(k3d, 0x2080, 0x20);
        pb.sq(k3d, 0x2000, 0x00);
        pb.sq(k3d, 0x1604, 0);
        pb.sq(k3d, 0x165c, 0);
        pb.imm(k3d, 0x15e4, 1);
        for (uint32_t s = 0; s < 5; ++s) pb.sq(k3d, 0x2200 + s * 0x10, 0x54);
        pb.sq(k3d, 0x1234, 0);
    }
    {
        Pb pb(d, 160);
        if (!pb.ok()) return false;
        emit_fixed_defaults(pb);
        pb.sq(k3d, 0x2380, cb::kSize, hi(cbva), lo(cbva));
        pb.imm(k3d, 0x2410, 1);
        pb.imm(k3d, 0x2490, 1);
        pb.imm(k3d, 0x0110, 0);
    }
    return fence_wait(d, fence_emit(d));
}

} // namespace

// Rasterizer, vertex fetch and clip state the fixed-function draws rely on (also restored by pipe_leave).
void emit_fixed_defaults(Pb& pb) {
        pb.sq(k3d, 0x1684, 1);
        pb.sq(k3d, 0x1688, 0);
        pb.sq(k3d, 0x2600, 0);
        pb.sq(k3d, 0x13a8, 0);
        pb.sq(k3d, 0x1570, 0);
        pb.sq(k3d, 0x13b4, fu(1.0f));
        pb.sq(k3d, 0x166c, 0);
        pb.sq(k3d, 0x1910, 0);
        pb.sq(k3d, 0x1520, 0);
        pb.sq(k3d, 0x1658, 0);
        pb.sq(k3d, 0x0db4, 0);
        pb.sq(k3d, 0x1918, 0, 0x0901, 0x0405);
        pb.sq(k3d, 0x168c, 0);
        pb.sq(k3d, 0x0dc0, 0, 0, 0);
        pb.sq(k3d, 0x0d7c, 0);
        pb.sq(k3d, 0x1924, 0);
        pb.sq(k3d, 0x0fbc, 0xffff, 0xffff, 0xffff, 0xffff);
        pb.sq(k3d, 0x0744, 0);
        pb.sq(k3d, 0x1644, 0);
        pb.sq(k3d, 0x1434, 0);
        pb.sq(k3d, 0x1118, 0);
        pb.sq(k3d, 0x1438, 0);
        pb.sq(k3d, 0x1880, 0, 0, 0, 0, 0);
        pb.sq(k3d, 0x1c00, 0, 0, 0, 0);
}

bool accel_init(Device& d) {
    auto* a = gpu::make<Accel>();
    if (!a) return d.fail("accel: no memory");
    d.accel = a;
    a->tex_seq = static_cast<uint32_t*>(usr::malloc(kTexAccel * sizeof(uint32_t)));
    if (!a->tex_seq) return d.fail("accel: no memory");
    for (uint32_t i = 0; i < kTexAccel; ++i) a->tex_seq[i] = 0;

    // TLS as Mesa sizes it: 2 KiB per thread, 48 warps per MP, one block per TPC
    const uint64_t per_mp = ((kTlsThreadBytes * 32ull + 0x200) * 48 + 0x7fff) & ~0x7fffull;
    const uint64_t tls = (per_mp * d.gr.topo.tpc_total + 0x1ffff) & ~0x1ffffull;
    a->code = d.alloc(d.cpu_heap, kCodeSize + kCodePad, 0x1000);
    a->txc = d.alloc(d.cpu_heap, 0x20000, 0x1000);
    a->cb = d.alloc(d.cpu_heap, cb::kSize, 0x100);
    a->runout = d.alloc(d.cpu_heap, 0x100, 0x100);
    a->tls = d.alloc(d.gpu_heap, tls, 0x20000);
    a->vab = d.alloc(d.gpu_heap, 1ull << 20, 0x20000);
    if (!a->code || !a->txc || !a->cb || !a->runout || !a->vtx.init(d, d.cpu_heap, kVtxSegShift, kVtxSegs) || !a->tls ||
        !a->vab)
        return d.fail("accel: no vram");
    d.vfill(a->txc);
    d.vfill(a->runout);
    d.vfill(a->cb);
    d.vwr32(a->txc.vram + 0x10000, 0x00002000); // TSC 0 stays valid for unlinked sampling
    if (!init_classes(d)) return d.fail("accel: 3d init failed");
    return pipe_init(d);
}

void accel_hook(Device& d) {
    FbDev& b = d.base;
    b.hw_2d_accel = true;
    b.hw_3d_accel = true;
    b.hw_dual_tex = true;
    b.hw_warp1 = true;
    b.hw_tex16 = true;
    b.hw_stencil = true;
    b.hw_fill_rect = hw_fill_rect;
    b.hw_blit_2d = hw_blit_2d;
    b.hw_blit_mono1bpp = hw_blit_mono1bpp;
    b.hw_wait_idle = hw_wait_idle;
    b.hw_upload_tex = hw_upload_tex;
    b.hw_clear_z16 = hw_clear_z16;
    b.hw_clear_z24s8 = hw_clear_z24s8;
    b.hw_draw_tex_tris_f = hw_draw_tex_tris_f;
    b.hw_draw_dual_tex_tris_f = hw_draw_dual_tex_tris_f;
    b.hw_set_3d_state = hw_set_3d_state;
    b.hw_set_alpha_func = hw_set_alpha_func;
    b.hw_set_fog = hw_set_fog;
    b.hw_set_stencil = hw_set_stencil;
    b.hw_set_z_format = hw_set_z_format;
    b.hw_set_tex_meta = hw_set_tex_meta;
    pipe_hook(d);
}

} // namespace fb::nvf
