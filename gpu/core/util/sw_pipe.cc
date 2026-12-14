// Software execution of the programmable pipeline: vertex fetch, assembly, clipping, rasterization, fragment ops
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/util/sw_pipe.h"
#include "core/mem.h"
#include "core/shader/fmath.h"
#include "core/shader/interp.h"
#include "core/util/sw_fmt.h"
#include "core/util/sw_tex.h"

namespace gpu::sw {

struct Shader {
    shader::interp::Program* prog;
};

namespace {

namespace fm = gpu::fmath;
namespace ip = gpu::shader::interp;
using abi::PipeBlendEq;
using abi::PipeBlendFactor;
using abi::PipeCompare;
using abi::PipePolyMode;
using abi::PipePrim;
using abi::PipeStencilOp;
using shader::Interp;
using shader::Sem;

// Window coordinates are snapped to 1/256 pixel; the guard band keeps x/y clipping rare and
// all edge function products below 2^53.
constexpr int32_t kSubBits = 8, kSub = 1 << kSubBits, kHalf = kSub / 2;
constexpr float kGuard = 65536.0f, kCoordClamp = 131072.0f, kMaxWide = 4096.0f;
constexpr float kWMin = 1e-30f;
constexpr int32_t kMaxDim = 16384;
constexpr uint32_t kBatch = 1024, kCarry = 3, kHashBits = 11;
constexpr uint32_t kNone = 0xffffffffu;
constexpr uint64_t kCodeKilled = 1ull << 63;
constexpr uint32_t kPlaneW = 6, kPlaneUser = 8;

inline float f(uint32_t u) { return fm::from_bits(u); }
inline uint32_t u(float v) { return fm::bits(v); }

struct Vtx {
    float clip[4];
    float win[4]; // window x, y, z and 1/w (valid when w > 0)
    uint64_t code;
    float psize;
    uint32_t pad;
};
static_assert(sizeof(Vtx) == 48);
constexpr uint32_t kHdr = sizeof(Vtx) / 4;
inline float* attr(Vtx* v) { return reinterpret_cast<float*>(v + 1); }
inline const float* attr(const Vtx* v) { return reinterpret_cast<const float*>(v + 1); }

struct Rect32 {
    int32_t x0, y0, x1, y1; // exclusive x1 / y1
};

enum : uint8_t { kInFetch, kInConst, kInVertexId, kInInstanceId };
struct VsIn {
    uint32_t reg;
    uint8_t kind;
    PipeFmt fmt;
    const uint8_t* base;
    uint64_t size;
    uint32_t offset, stride, divisor;
    uint32_t value[4];
};

enum : uint8_t { kOutPos, kOutPsize, kOutAttr };
struct VsOut {
    uint32_t reg;
    uint8_t kind;
    uint32_t dst[4]; // attribute offsets per component (kNone = unused)
};

enum : uint8_t { kFsVary, kFsFlat, kFsFragCoord, kFsFrontFace, kFsPointCoord, kFsConst };
struct FsIn {
    uint32_t reg;
    uint8_t kind;
    bool np;      // noperspective
    uint32_t off, off_back;
};

enum : uint8_t { kPrimTri, kPrimLine, kPrimPoint };
struct Tri {
    int32_t X[3], Y[3];
    float z[3], q[3];
    const float* a[3];
    const float* flat;
    bool front;
    uint8_t kind;
    float offset;
    float px, py, psize;
    const Rect32* rect;
};

struct Rt;
using RtFn = void (*)(const Rt& rt, uint8_t* const px[4], const ip::Reg& col, uint32_t mask);
struct Rt {
    uint8_t* base;
    uint32_t pitch, bpp, out;
    RtFn quad;
    pipe::Blend blend;
    float bc[4];
    bool full;
    uint8_t wmask[16];
};

struct Ds;
using DsFn = uint32_t (*)(const Ds& ds, uint8_t* const px[4], const float z[4], uint32_t mask, bool front);
struct Ds {
    uint8_t* base;
    uint32_t pitch, bpp;
    PipeFmt fmt;
    bool test, write, stencil;
    PipeCompare zfunc;
    pipe::Stencil face[2]; // front, back
    DsFn quad;
};

// ---------------------------------------------------------------------------------------------
// Fragment operations

template <class T> inline bool cmp(PipeCompare fn, T a, T b) {
    switch (fn) {
    case PipeCompare::kNever: return false;
    case PipeCompare::kLess: return a < b;
    case PipeCompare::kEqual: return a == b;
    case PipeCompare::kLessEqual: return a <= b;
    case PipeCompare::kGreater: return a > b;
    case PipeCompare::kNotEqual: return a != b;
    case PipeCompare::kGreaterEqual: return a >= b;
    default: return true;
    }
}

inline uint32_t stencil_op(PipeStencilOp op, uint32_t s, uint32_t ref) {
    switch (op) {
    case PipeStencilOp::kZero: return 0;
    case PipeStencilOp::kReplace: return ref;
    case PipeStencilOp::kIncrSat: return s < 255 ? s + 1 : 255;
    case PipeStencilOp::kDecrSat: return s ? s - 1 : 0;
    case PipeStencilOp::kInvert: return ~s & 255;
    case PipeStencilOp::kIncrWrap: return (s + 1) & 255;
    case PipeStencilOp::kDecrWrap: return (s - 1) & 255;
    default: return s;
    }
}

template <PipeFmt Z> uint32_t ds_quad(const Ds& ds, uint8_t* const px[4], const float z[4], uint32_t mask, bool front) {
    const pipe::Stencil& sf = ds.face[front ? 0 : 1];
    uint32_t pass = 0;
    for (uint32_t l = 0; l < 4; ++l) {
        if (!(mask >> l & 1)) continue;
        uint8_t* p = px[l];
        uint32_t zi = 0, zs = 0, sv = 0, word = 0;
        float zf = 0.0f, zsf = 0.0f;
        if constexpr (Z == PipeFmt::kZ16Unorm) {
            zi = unorm(z[l], 65535), zs = ld16(p);
        } else if constexpr (Z == PipeFmt::kZ24UnormS8Uint) {
            word = ld32(p);
            zi = unorm24(z[l]), zs = word & 0xffffffu, sv = word >> 24;
        } else {
            zf = z[l], zsf = ldf(p);
        }
        bool ok = true;
        uint32_t nsv = sv;
        if (ds.stencil && !cmp(sf.func, uint32_t{sf.ref} & sf.mask, sv & sf.mask)) {
            nsv = stencil_op(sf.fail, sv, sf.ref), ok = false;
        }
        if (ok && ds.test) {
            bool zp;
            if constexpr (Z == PipeFmt::kZ32Float) zp = cmp(ds.zfunc, zf, zsf);
            else zp = cmp(ds.zfunc, zi, zs);
            if (!zp) {
                if (ds.stencil) nsv = stencil_op(sf.zfail, sv, sf.ref);
                ok = false;
            }
        }
        if (ok && ds.stencil) nsv = stencil_op(sf.zpass, sv, sf.ref);
        const bool wz = ok && ds.test && ds.write;
        if constexpr (Z == PipeFmt::kZ16Unorm) {
            if (wz) st16(p, static_cast<uint16_t>(zi));
        } else if constexpr (Z == PipeFmt::kZ24UnormS8Uint) {
            const uint32_t s2 = (sv & ~uint32_t{sf.writemask}) | (nsv & sf.writemask);
            const uint32_t nw = (wz ? zi : zs) | (s2 & 255) << 24;
            if (nw != word) st32(p, nw);
        } else {
            if (wz) stf(p, zf);
        }
        if (ok) pass |= 1u << l;
    }
    return pass;
}

inline float blend_factor(PipeBlendFactor bf, int c, const float s[4], const float d[4], const float k[4]) {
    switch (bf) {
    case PipeBlendFactor::kZero: return 0.0f;
    case PipeBlendFactor::kOne: return 1.0f;
    case PipeBlendFactor::kSrcColor: return s[c];
    case PipeBlendFactor::kOneMinusSrcColor: return 1.0f - s[c];
    case PipeBlendFactor::kDstColor: return d[c];
    case PipeBlendFactor::kOneMinusDstColor: return 1.0f - d[c];
    case PipeBlendFactor::kSrcAlpha: return s[3];
    case PipeBlendFactor::kOneMinusSrcAlpha: return 1.0f - s[3];
    case PipeBlendFactor::kDstAlpha: return d[3];
    case PipeBlendFactor::kOneMinusDstAlpha: return 1.0f - d[3];
    case PipeBlendFactor::kConstColor: return k[c];
    case PipeBlendFactor::kOneMinusConstColor: return 1.0f - k[c];
    case PipeBlendFactor::kConstAlpha: return k[3];
    case PipeBlendFactor::kOneMinusConstAlpha: return 1.0f - k[3];
    case PipeBlendFactor::kSrcAlphaSaturate: return c == 3 ? 1.0f : fm::min(s[3], 1.0f - d[3]);
    }
    return 0.0f;
}

inline float blend_eq(PipeBlendEq e, float s, float sf, float d, float df) {
    switch (e) {
    case PipeBlendEq::kSubtract: return s * sf - d * df;
    case PipeBlendEq::kReverseSubtract: return d * df - s * sf;
    case PipeBlendEq::kMin: return fm::min(s, d);
    case PipeBlendEq::kMax: return fm::max(s, d);
    default: return s * sf + d * df;
    }
}

template <PipeFmt F, bool Blend> void rt_quad(const Rt& rt, uint8_t* const px[4], const ip::Reg& col, uint32_t mask) {
    using P = Px<F>;
    for (uint32_t l = 0; l < 4; ++l) {
        if (!(mask >> l & 1)) continue;
        if constexpr (!Blend && (F == PipeFmt::kR32G32B32A32Float || F == PipeFmt::kR32Float)) {
            // Raw bits: no float register round trip (x87 would quiet signalling NaN payloads)
            uint8_t t[16];
            for (uint32_t c = 0; c < P::kBytes / 4; ++c) st32(t + 4 * c, col.v[c][l]);
            for (uint32_t i = 0; i < P::kBytes; ++i)
                px[l][i] = static_cast<uint8_t>((px[l][i] & ~rt.wmask[i]) | (t[i] & rt.wmask[i]));
            continue;
        }
        float s[4], o[4];
        for (int c = 0; c < 4; ++c) s[c] = P::kUnorm ? fm::clamp(f(col.v[c][l]), 0.0f, 1.0f) : f(col.v[c][l]);
        if constexpr (Blend) {
            float d[4];
            P::unpack(px[l], d);
            const pipe::Blend& b = rt.blend;
            for (int c = 0; c < 4; ++c) {
                const bool a = c == 3;
                const float sf = blend_factor(a ? b.src_a : b.src_rgb, c, s, d, rt.bc);
                const float df = blend_factor(a ? b.dst_a : b.dst_rgb, c, s, d, rt.bc);
                o[c] = blend_eq(a ? b.eq_a : b.eq_rgb, s[c], sf, d[c], df);
            }
        } else {
            for (int c = 0; c < 4; ++c) o[c] = s[c];
        }
        if (rt.full) {
            P::pack(o, px[l]);
        } else {
            uint8_t t[16];
            P::pack(o, t);
            for (uint32_t i = 0; i < P::kBytes; ++i)
                px[l][i] = static_cast<uint8_t>((px[l][i] & ~rt.wmask[i]) | (t[i] & rt.wmask[i]));
        }
    }
}

bool select_rt(PipeFmt fmt, bool blend, RtFn& fn, bool& unorm) {
    switch (fmt) {
#define SW_RT_FMT(x)                                                                                                   \
    case PipeFmt::x: fn = blend ? rt_quad<PipeFmt::x, true> : rt_quad<PipeFmt::x, false>, unorm = Px<PipeFmt::x>::kUnorm; return true;
        SW_RT_FMT(kB8G8R8A8Unorm) SW_RT_FMT(kR8G8B8A8Unorm) SW_RT_FMT(kB5G6R5Unorm) SW_RT_FMT(kB4G4R4A4Unorm)
        SW_RT_FMT(kB5G5R5A1Unorm) SW_RT_FMT(kR8Unorm) SW_RT_FMT(kR8G8Unorm) SW_RT_FMT(kR16G16B16A16Float)
        SW_RT_FMT(kR32G32B32A32Float) SW_RT_FMT(kR32Float) SW_RT_FMT(kR16Float) SW_RT_FMT(kR10G10B10A2Unorm)
#undef SW_RT_FMT
    default: return false;
    }
}

DsFn select_ds(PipeFmt fmt) {
    switch (fmt) {
    case PipeFmt::kZ16Unorm: return ds_quad<PipeFmt::kZ16Unorm>;
    case PipeFmt::kZ24UnormS8Uint: return ds_quad<PipeFmt::kZ24UnormS8Uint>;
    case PipeFmt::kZ32Float: return ds_quad<PipeFmt::kZ32Float>;
    default: return nullptr;
    }
}

// Usable extent of a surface: clipped to kMaxDim and to the rows that fit its Mem range.
bool surface_extent(const pipe::Surface& s, uint64_t vram_size, uint32_t bpp, int32_t& w, int32_t& h) {
    if (!s.valid() || !s.width || !s.height || s.mem.vram >= vram_size || !bpp) return false;
    const uint64_t size = s.mem.size < vram_size - s.mem.vram ? s.mem.size : vram_size - s.mem.vram;
    uint64_t ww = s.width < uint32_t{kMaxDim} ? s.width : kMaxDim;
    if (uint64_t{s.pitch} < ww * bpp) ww = s.pitch / bpp;
    if (!ww || size < ww * bpp) return false;
    uint64_t rows = 1, hh = s.height < uint32_t{kMaxDim} ? s.height : kMaxDim;
    while (rows < hh && rows * s.pitch + ww * bpp <= size) ++rows; // bounded by kMaxDim
    w = static_cast<int32_t>(ww), h = static_cast<int32_t>(rows);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Vertex attribute decoding (all fmt_is_vertex formats); out-of-range reads return 0.

void fetch_attr(PipeFmt fmt, const uint8_t* p, uint32_t o[4]) {
    const pipe::FmtInfo& fi = pipe::fmt_info(fmt);
    const bool ints = fi.kind == pipe::kUint || fi.kind == pipe::kSint;
    o[0] = o[1] = o[2] = 0, o[3] = ints ? 1u : u(1.0f);
    if (!p) return;
    if (fmt == PipeFmt::kR10G10B10A2Unorm) {
        const uint32_t v = ld32(p);
        o[0] = u(unorm_f(v & 1023, 1023)), o[1] = u(unorm_f((v >> 10) & 1023, 1023));
        o[2] = u(unorm_f((v >> 20) & 1023, 1023)), o[3] = u(unorm_f(v >> 30, 3));
        return;
    }
    const uint32_t sz = fi.bytes / fi.comps;
    for (uint32_t c = 0; c < fi.comps; ++c) {
        const uint8_t* q = p + c * sz;
        uint32_t raw = sz == 1 ? q[0] : sz == 2 ? ld16(q) : ld32(q);
        int32_t sraw = sz == 1 ? static_cast<int8_t>(raw) : sz == 2 ? static_cast<int16_t>(raw) : static_cast<int32_t>(raw);
        const float smax = sz == 1 ? 127.0f : sz == 2 ? 32767.0f : 2147483647.0f;
        uint32_t v;
        switch (fi.kind) {
        case pipe::kUnorm: v = u(sz == 1 ? un8(raw) : sz == 2 ? unorm_f(raw, 65535) : static_cast<float>(raw / 4294967295.0)); break;
        case pipe::kSnorm: v = u(fm::max(static_cast<float>(sraw) / smax, -1.0f)); break;
        case pipe::kUint: v = raw; break;
        case pipe::kSint: v = static_cast<uint32_t>(sraw); break;
        case pipe::kFloat: v = sz == 2 ? u(h2f(static_cast<uint16_t>(raw))) : raw; break;
        case pipe::kUscaled: v = u(static_cast<float>(raw)); break;
        case pipe::kSscaled: v = u(static_cast<float>(sraw)); break;
        default: v = 0; break;
        }
        o[c] = v;
    }
    if (fi.bgra) {
        const uint32_t t = o[0];
        o[0] = o[2], o[2] = t;
    }
}

// ---------------------------------------------------------------------------------------------

struct HashEnt {
    uint32_t key, slot, gen;
};

struct Setup {
    float z0, dz1, dz2, q0, q1, q2;
};

struct Ctx {
    uint8_t* vram = nullptr;
    uint64_t vram_size = 0;
    const pipe::State* st = nullptr;
    pipe::Draw draw;

    ip::Program *vsp = nullptr, *fsp = nullptr, *own_vs = nullptr, *own_fs = nullptr;
    ip::Machine vm, fsm;
    TexStage* tex[pipe::kStages] = {};

    Vec<VsIn> vins;
    Vec<VsOut> vouts;
    Vec<FsIn> fins;
    uint32_t nattr = 0, n_lin = 0, n_np = 0, n_flat = 0, cd_off = 0, ncd = 0, vstride = 0, nplanes_fs = 0;
    uint32_t depth_out = kNone;
    bool fs_derivs = false;

    Vec<float> vbuf, scratch, planes;
    uint32_t scratch_used = 0, scratch_cap = 0;
    Vec<int32_t> eslot;
    Vec<HashEnt> hash;
    uint32_t gen = 0;
    Vec<Vtx*> poly[2];
    Vec<uint8_t> pflag[2];
    Vec<int32_t> snap;

    Rt rt[pipe::kMaxTargets];
    uint32_t nrt = 0;
    Ds ds{};
    bool ds_on = false, early = false;
    int32_t fbw = 0, fbh = 0;
    float zres = 0.0f;
    Rect32 r_tri{}, r_line{}, r_point{};
    float sx = 0, cx = 0, sy = 0, cy = 0, sz = 0, cz = 0, gxlo = 0, gxhi = 0, gylo = 0, gyhi = 0;
    float zlo = 0, zhi = 1, line_w = 1, point_size = 1;
    uint64_t plane_mask = 0;
    bool flat_first = false, front_ccw = true, half_z = false, depth_clamp = false, fc_lower = false, pc_lower = false;

    uint32_t an = 0, instance = 0;
    int32_t aa = -1, ab = -1, af = -1;

    ~Ctx() {
        ip::destroy(own_vs);
        ip::destroy(own_fs);
        for (TexStage* t : tex) usr::free(t);
    }

    Vtx* vtx(int32_t slot) { return reinterpret_cast<Vtx*>(vbuf.data() + size_t(slot) * vstride); }

    bool setup(uint8_t* vr, uint64_t vsize, const pipe::State& s, const pipe::Draw& d);
    bool setup_targets();
    bool setup_link();
    bool setup_vertex();
    bool setup_stage(ip::Machine& m, const ip::Program* p, uint32_t stage);
    void run();

    float dist(const Vtx* v, uint32_t p) const;
    uint64_t outcode(const Vtx* v) const;
    void to_window(Vtx* v) const;
    void shade(const int32_t* slots, const uint32_t* vids, uint32_t n);

    void put(int32_t s);
    void restart();
    void carry();

    void tri(int32_t i0, int32_t i1, int32_t i2);
    void line_prim(int32_t i0, int32_t i1);
    void point_prim(int32_t i0);
    Vtx* new_vtx();
    Vtx* lerp_vtx(const Vtx* a, const Vtx* b, float t);
    void polygon(Vtx* const* pv, const uint8_t* fl, uint32_t n, const Vtx* prov);
    void line(const Vtx* a, const Vtx* b, bool front, float offset, const float* flat);
    void point(const Vtx* v, bool front, float offset);
    float poly_offset(const float* x, const float* y, const float* z, float zmax) const;

    void raster(Tri& t);
    void prim_setup(const Tri& t);
    void quad(const Tri& t, const Setup& s, int32_t qx, int32_t qy, uint32_t cov, const float* b1, const float* b2);
};

// ---------------------------------------------------------------------------------------------
// Setup

bool cbuf_bytes(const pipe::CBuf& cb, const uint8_t* vram, uint64_t vram_size, const uint8_t*& p, uint64_t& n) {
    if (cb.cpu) {
        p = cb.cpu, n = cb.bytes;
        return true;
    }
    if (cb.mem.vram >= vram_size || (!cb.bytes && !cb.mem.size)) return false;
    n = cb.bytes ? (cb.bytes < cb.mem.size ? cb.bytes : cb.mem.size) : cb.mem.size;
    if (n > vram_size - cb.mem.vram) n = vram_size - cb.mem.vram;
    p = mem_at(vram, cb.mem.vram);
    return true;
}

bool Ctx::setup_stage(ip::Machine& m, const ip::Program* p, uint32_t stage) {
    if (!m.bind(p)) return false;
    for (uint32_t b = 0; b < pipe::kMaxCbufs; ++b) {
        const uint8_t* bytes = nullptr;
        uint64_t n = 0;
        if (cbuf_bytes(st->cb[stage][b], vram, vram_size, bytes, n)) m.set_cbuf(static_cast<uint16_t>(b), bytes, n);
    }
    tex[stage] = static_cast<TexStage*>(usr::malloc(sizeof(TexStage)));
    if (!tex[stage]) return false;
    tex_stage_init(*tex[stage], vram, vram_size, st->tex[stage]);
    m.set_tex(tex_sample, tex[stage]);
    return true;
}

bool Ctx::setup_targets() {
    const pipe::State& s = *st;
    fbw = fbh = kMaxDim;
    bool any = false;
    nrt = 0;
    const ip::Info* fi = fsp ? &ip::info(fsp) : nullptr;
    for (uint32_t i = 0; i < s.ncolor && i < pipe::kMaxTargets; ++i) {
        const pipe::Surface& sf = s.color[i];
        ChanLayout cl;
        int32_t w, h;
        if (!sf.valid() || !chan_layout(sf.fmt, cl)) continue;
        const uint32_t bpp = pipe::fmt_info(sf.fmt).bytes;
        if (!surface_extent(sf, vram_size, bpp, w, h)) continue;
        any = true;
        fbw = w < fbw ? w : fbw, fbh = h < fbh ? h : fbh;
        uint32_t out = kNone;
        for (uint32_t o = 0; fi && o < fi->outputs; ++o)
            if (ip::output(fsp, o).sem == Sem::kColor && ip::output(fsp, o).index == (fi->color0_all ? 0u : i)) out = o;
        const pipe::Blend& b = s.blend[i];
        uint8_t all[16];
        Rt& r = rt[nrt];
        chan_mask(cl, 0xf, all);
        chan_mask(cl, b.color_mask & 0xf, r.wmask);
        bool used = false, full = true;
        for (int k = 0; k < 16; ++k) used |= r.wmask[k] != 0, full &= r.wmask[k] == all[k];
        bool unorm = false;
        if (out == kNone || !used || !select_rt(sf.fmt, b.enable, r.quad, unorm)) continue;
        r.base = mem_at(vram, sf.mem.vram), r.pitch = sf.pitch, r.bpp = bpp, r.out = out, r.blend = b, r.full = full;
        for (int k = 0; k < 4; ++k) r.bc[k] = unorm ? fm::clamp(s.blend_color[k], 0.0f, 1.0f) : s.blend_color[k];
        ++nrt;
    }
    ds_on = false;
    if (s.zs.valid() && select_ds(s.zs.fmt)) {
        int32_t w, h;
        const uint32_t bpp = pipe::fmt_info(s.zs.fmt).bytes;
        if (surface_extent(s.zs, vram_size, bpp, w, h)) {
            any = true;
            fbw = w < fbw ? w : fbw, fbh = h < fbh ? h : fbh;
            ds.base = mem_at(vram, s.zs.mem.vram), ds.pitch = s.zs.pitch, ds.bpp = bpp, ds.fmt = s.zs.fmt;
            ds.test = s.ds.depth_test, ds.write = s.ds.depth_write, ds.zfunc = s.ds.depth_func;
            ds.stencil = s.ds.stencil && s.zs.fmt == PipeFmt::kZ24UnormS8Uint;
            ds.face[0] = s.ds.front, ds.face[1] = s.ds.back;
            ds.quad = select_ds(s.zs.fmt);
            ds_on = ds.test || ds.stencil;
            zres = s.zs.fmt == PipeFmt::kZ16Unorm ? 1.0f / 65536.0f : s.zs.fmt == PipeFmt::kZ24UnormS8Uint ? 1.0f / 16777216.0f : 0.0f;
        }
    }
    if (!ds_on && s.zs.fmt != PipeFmt::kZ32Float) zres = zres ? zres : 1.0f / 16777216.0f;
    return any && (nrt || ds_on);
}

bool Ctx::setup_link() {
    const pipe::State& s = *st;
    const ip::Info& vi = ip::info(vsp);
    auto vs_find = [&](Sem sem, uint8_t idx) -> uint32_t {
        for (uint32_t o = 0; o < vi.outputs; ++o)
            if (ip::output(vsp, o).sem == sem && ip::output(vsp, o).index == idx) return o;
        return kNone;
    };
    // FS inputs: linked varyings grouped smooth | noperspective | flat, then clip distances.
    fins.clear();
    uint32_t cnt[3] = {0, 0, 0};
    const uint32_t nin = fsp ? ip::info(fsp).inputs : 0;
    for (int pass = 0; pass < 2; ++pass) {
        uint32_t next[3] = {0, cnt[0], cnt[0] + cnt[1]};
        for (uint32_t i = 0; i < nin; ++i) {
            const shader::Io& io = ip::input(fsp, i);
            FsIn in{i, kFsConst, io.interp == Interp::kNoPerspective, kNone, kNone};
            if (io.sem == Sem::kFragCoord) in.kind = kFsFragCoord;
            else if (io.sem == Sem::kFrontFace) in.kind = kFsFrontFace;
            else if (io.sem == Sem::kPointCoord) in.kind = kFsPointCoord;
            else if (vs_find(io.sem, io.index) != kNone) {
                const uint32_t g = io.interp == Interp::kFlat ? 2 : io.interp == Interp::kNoPerspective ? 1 : 0;
                const bool two = io.sem == Sem::kColor && vs_find(Sem::kBackColor, io.index) != kNone;
                in.kind = g == 2 ? kFsFlat : kFsVary;
                if (pass == 0) {
                    cnt[g] += two ? 8 : 4;
                } else {
                    in.off = next[g], in.off_back = two ? next[g] + 4 : next[g];
                    next[g] += two ? 8 : 4;
                }
            }
            if (pass == 1 && !fins.push(in)) return false;
        }
    }
    n_lin = cnt[0], n_np = cnt[0] + cnt[1], n_flat = n_np + cnt[2], cd_off = n_flat, nattr = cd_off + ncd;
    vstride = kHdr + ((nattr + 3) & ~3u);
    nplanes_fs = 0;
    for (const FsIn& in : fins) nplanes_fs += in.kind == kFsVary ? 12 : 0;

    // VS outputs: position, point size, linked varyings (front and back colors), clip distances.
    vouts.clear();
    for (uint32_t o = 0; o < vi.outputs; ++o) {
        const shader::Io& io = ip::output(vsp, o);
        VsOut vo{o, kOutAttr, {kNone, kNone, kNone, kNone}};
        if (io.sem == Sem::kPosition) {
            vo.kind = kOutPos;
        } else if (io.sem == Sem::kPointSize) {
            if (!(s.rs.flags & abi::kPipeRsProgPointSize)) continue;
            vo.kind = kOutPsize;
        } else if (io.sem == Sem::kClipDist) {
            for (uint32_t c = 0; c < 4; ++c) {
                const uint32_t g = 4u * io.index + c;
                if (g < 32 && (s.rs.clip_mask >> g & 1))
                    vo.dst[c] = cd_off + static_cast<uint32_t>(__builtin_popcount(s.rs.clip_mask & ((1u << g) - 1)));
            }
        } else {
            const bool back = io.sem == Sem::kBackColor;
            for (const FsIn& in : fins) {
                if (in.kind != kFsVary && in.kind != kFsFlat) continue;
                const shader::Io& fio = ip::input(fsp, in.reg);
                if (fio.index != io.index || (back ? fio.sem != Sem::kColor : fio.sem != io.sem)) continue;
                const uint32_t base = back ? in.off_back : in.off;
                for (uint32_t c = 0; c < 4; ++c) vo.dst[c] = base + c;
            }
            if (vo.dst[0] == kNone) continue;
        }
        if (!vouts.push(vo)) return false;
    }
    return true;
}

bool Ctx::setup_vertex() {
    const pipe::State& s = *st;
    const ip::Info& vi = ip::info(vsp);
    vins.clear();
    for (uint32_t i = 0; i < vi.inputs; ++i) {
        const shader::Io& io = ip::input(vsp, i);
        VsIn in{};
        in.reg = i, in.kind = kInConst;
        if (io.sem == Sem::kVertexId) {
            in.kind = kInVertexId;
        } else if (io.sem == Sem::kInstanceId) {
            in.kind = kInInstanceId;
        } else {
            const uint32_t loc = io.index;
            in.value[3] = u(1.0f);
            if (loc < pipe::kMaxAttribs)
                for (int c = 0; c < 4; ++c) in.value[c] = s.attrib_value[loc][c];
            for (uint32_t a = 0; a < s.nattrib && a < pipe::kMaxAttribs; ++a) {
                const pipe::Attrib& at = s.attrib[a];
                if (at.location != loc || at.slot >= pipe::kMaxVertexBuffers || !pipe::fmt_is_vertex(at.fmt)) continue;
                const pipe::VertexBuffer& vb = s.vb[at.slot];
                in.kind = kInFetch, in.fmt = at.fmt, in.offset = at.offset, in.stride = vb.stride, in.divisor = vb.divisor;
                in.base = nullptr, in.size = 0;
                if (vb.mem.vram < vram_size) {
                    in.base = mem_at(vram, vb.mem.vram);
                    in.size = vb.mem.size < vram_size - vb.mem.vram ? vb.mem.size : vram_size - vb.mem.vram;
                }
            }
        }
        if (!vins.push(in)) return false;
    }
    return true;
}

bool Ctx::setup(uint8_t* vr, uint64_t vsize, const pipe::State& s, const pipe::Draw& d) {
    vram = vr, vram_size = vsize, st = &s, draw = d;
    if (s.vs) vsp = reinterpret_cast<const Shader*>(s.vs)->prog;
    else if (s.vs_ir) vsp = own_vs = ip::create(*s.vs_ir);
    if (s.fs) fsp = reinterpret_cast<const Shader*>(s.fs)->prog;
    else if (s.fs_ir) fsp = own_fs = ip::create(*s.fs_ir);
    if (!vsp || ip::info(vsp).stage != shader::Stage::kVertex) return false;
    if (fsp && ip::info(fsp).stage != shader::Stage::kFragment) return false;
    if (!setup_targets()) return true; // nothing observable to draw

    const pipe::Raster& rs = s.rs;
    ncd = static_cast<uint32_t>(__builtin_popcount(rs.clip_mask));
    flat_first = rs.flags & abi::kPipeRsFlatFirst, front_ccw = rs.flags & abi::kPipeRsFrontCcw;
    half_z = rs.flags & abi::kPipeRsClipHalfZ, depth_clamp = rs.flags & abi::kPipeRsDepthClamp;
    fc_lower = rs.flags & abi::kPipeRsFragCoordLowerLeft, pc_lower = rs.flags & abi::kPipeRsPointSpriteLowerLeft;
    line_w = fm::clamp(fm::round_even(rs.line_width), 1.0f, kMaxWide);
    point_size = fm::clamp(rs.point_size, 1.0f, kMaxWide);

    // Viewport (clamped to a sane range) and guard band planes in NDC.
    const pipe::Viewport& v = s.vp;
    const float lim = 2.0f * kMaxDim;
    const float vx = fm::clamp(v.x, -lim, lim), vy = fm::clamp(v.y, -lim, lim);
    const float vw = fm::clamp(v.w, 0.0f, lim), vh = fm::clamp(v.h, -lim, lim);
    if (!(vw > 0.0f) || vh == 0.0f || fm::isnan(vh)) return true;
    sx = vw * 0.5f, cx = vx + sx, sy = vh * 0.5f, cy = vy + sy;
    const float zn = fm::clamp(v.znear, 0.0f, 1.0f), zf = fm::clamp(v.zfar, 0.0f, 1.0f);
    sz = half_z ? zf - zn : (zf - zn) * 0.5f, cz = half_z ? zn : zn + sz;
    zlo = depth_clamp ? fm::min(zn, zf) : 0.0f, zhi = depth_clamp ? fm::max(zn, zf) : 1.0f;
    gxlo = (-kGuard - cx) / sx, gxhi = (kGuard - cx) / sx;
    const float ya = (-kGuard - cy) / sy, yb = (kGuard - cy) / sy;
    gylo = fm::min(ya, yb), gyhi = fm::max(ya, yb);
    plane_mask = 0x4f | (depth_clamp ? 0 : 0x30);
    for (uint32_t k = 0; k < ncd; ++k) plane_mask |= 1ull << (kPlaneUser + k);

    // Render areas: framebuffer and scissor; triangles and lines are also bound to the viewport.
    r_point = {0, 0, fbw, fbh};
    if (s.scissor_en) {
        const int64_t x1 = int64_t{s.scissor.x} + s.scissor.w, y1 = int64_t{s.scissor.y} + s.scissor.h;
        r_point.x0 = s.scissor.x < uint32_t(fbw) ? int32_t(s.scissor.x) : fbw;
        r_point.y0 = s.scissor.y < uint32_t(fbh) ? int32_t(s.scissor.y) : fbh;
        r_point.x1 = x1 < fbw ? int32_t(x1) : fbw;
        r_point.y1 = y1 < fbh ? int32_t(y1) : fbh;
    }
    auto vp_rect = [&](float grow) {
        const float x0 = fm::ceil(vx - grow - 0.5f), x1 = fm::ceil(vx + vw + grow - 0.5f);
        const float y0 = fm::ceil(fm::min(vy, vy + vh) - grow - 0.5f), y1 = fm::ceil(fm::max(vy, vy + vh) + grow - 0.5f);
        Rect32 r = r_point;
        r.x0 = fm::max(float(r.x0), x0) > float(r.x0) ? int32_t(x0) : r.x0;
        r.y0 = fm::max(float(r.y0), y0) > float(r.y0) ? int32_t(y0) : r.y0;
        r.x1 = x1 < float(r.x1) ? int32_t(x1) : r.x1;
        r.y1 = y1 < float(r.y1) ? int32_t(y1) : r.y1;
        return r;
    };
    r_tri = vp_rect(0.0f);
    r_line = vp_rect(fm::ceil(line_w * 0.5f) + 1.0f);

    if (!setup_link() || !setup_vertex() || !setup_stage(vm, vsp, 0)) return false;
    if (fsp) {
        const ip::Info& fi = ip::info(fsp);
        if (!setup_stage(fsm, fsp, 1)) return false;
        fs_derivs = fi.derivs;
        for (uint32_t o = 0; o < fi.outputs; ++o)
            if (ip::output(fsp, o).sem == Sem::kDepth) depth_out = o;
        early = ds_on && depth_out == kNone && (!fi.kills || fi.early_depth);
        for (const FsIn& in : fins) {
            ip::Reg* r = fsm.in(in.reg);
            if (in.kind != kFsConst) continue;
            for (uint32_t l = 0; l < ip::kLanes; ++l) r->v[0][l] = r->v[1][l] = r->v[2][l] = 0, r->v[3][l] = u(1.0f);
        }
    } else {
        early = ds_on;
    }

    const uint32_t nplanes = kPlaneUser + ncd, maxpoly = 3 + nplanes;
    scratch_cap = 2 * nplanes + 4;
    if (!vbuf.resize(size_t(kCarry * 2 + kBatch) * vstride) || !scratch.resize(size_t(scratch_cap) * vstride) ||
        !planes.resize(nplanes_fs + 4) || !eslot.resize(kBatch) || !hash.resize(1u << kHashBits) ||
        !poly[0].resize(maxpoly) || !poly[1].resize(maxpoly) || !pflag[0].resize(maxpoly) || !pflag[1].resize(maxpoly) ||
        !snap.resize(2 * maxpoly))
        return false;
    for (HashEnt& h : hash) h = {0, 0, 0};
    run();
    return true;
}

// ---------------------------------------------------------------------------------------------
// Vertex processing

float Ctx::dist(const Vtx* v, uint32_t p) const {
    const float x = v->clip[0], y = v->clip[1], z = v->clip[2], w = v->clip[3];
    switch (p) {
    case 0: return x - gxlo * w;
    case 1: return gxhi * w - x;
    case 2: return y - gylo * w;
    case 3: return gyhi * w - y;
    case 4: return half_z ? z : z + w;
    case 5: return w - z;
    case 6: return w - kWMin;
    default: return attr(v)[cd_off + p - kPlaneUser];
    }
}

uint64_t Ctx::outcode(const Vtx* v) const {
    for (int c = 0; c < 4; ++c)
        if (!fm::isfinite(v->clip[c])) return kCodeKilled;
    uint64_t code = 0;
    for (uint32_t p = 0; p < kPlaneUser + ncd; ++p)
        if ((plane_mask >> p & 1) && !(dist(v, p) >= 0.0f)) code |= 1ull << p;
    return code;
}

void Ctx::to_window(Vtx* v) const {
    const float iw = 1.0f / v->clip[3];
    v->win[0] = fm::clamp(cx + v->clip[0] * iw * sx, -kCoordClamp, kCoordClamp);
    v->win[1] = fm::clamp(cy + v->clip[1] * iw * sy, -kCoordClamp, kCoordClamp);
    v->win[2] = cz + v->clip[2] * iw * sz;
    v->win[3] = iw;
}

void Ctx::shade(const int32_t* slots, const uint32_t* vids, uint32_t n) {
    for (const VsIn& in : vins) {
        ip::Reg& r = *vm.in(in.reg);
        for (uint32_t l = 0; l < n; ++l) {
            uint32_t v[4];
            switch (in.kind) {
            case kInFetch: {
                const uint32_t elem = in.divisor ? draw.base_instance + instance / in.divisor : vids[l];
                const uint64_t off = in.offset + uint64_t{elem} * in.stride, bytes = pipe::fmt_info(in.fmt).bytes;
                fetch_attr(in.fmt, in.base && off <= in.size && bytes <= in.size - off ? in.base + off : nullptr, v);
                break;
            }
            case kInVertexId: v[0] = v[1] = v[2] = v[3] = vids[l]; break;
            case kInInstanceId: v[0] = v[1] = v[2] = v[3] = instance; break;
            default: v[0] = in.value[0], v[1] = in.value[1], v[2] = in.value[2], v[3] = in.value[3]; break;
            }
            for (int c = 0; c < 4; ++c) r.v[c][l] = v[c];
        }
    }
    const uint32_t alive = vm.run((1u << n) - 1, false);
    for (uint32_t l = 0; l < n; ++l) {
        Vtx* v = vtx(slots[l]);
        float* at = attr(v);
        for (uint32_t k = 0; k < ncd; ++k) at[cd_off + k] = 0.0f;
        v->clip[0] = v->clip[1] = v->clip[2] = v->clip[3] = 0.0f;
        v->psize = point_size;
        for (const VsOut& o : vouts) {
            const ip::Reg& r = *vm.out(o.reg);
            if (o.kind == kOutPos) {
                for (int c = 0; c < 4; ++c) v->clip[c] = f(r.v[c][l]);
            } else if (o.kind == kOutPsize) {
                v->psize = fm::clamp(f(r.v[0][l]), 1.0f, kMaxWide);
            } else {
                for (int c = 0; c < 4; ++c)
                    if (o.dst[c] != kNone) __builtin_memcpy(at + o.dst[c], &r.v[c][l], 4); // raw bits: flat integers
            }
        }
        v->code = (alive >> l & 1) ? outcode(v) : kCodeKilled;
        if (!(v->code & (kCodeKilled | 1ull << kPlaneW))) to_window(v);
    }
}

// ---------------------------------------------------------------------------------------------
// Primitive assembly across vertex batches

void Ctx::restart() {
    if (draw.prim == PipePrim::kLineLoop && an >= 2) line_prim(ab, af);
    an = 0, aa = ab = af = -1;
}

void Ctx::put(int32_t s) {
    switch (draw.prim) {
    case PipePrim::kPoints: point_prim(s); break;
    case PipePrim::kLines:
        if (an & 1) line_prim(ab, s);
        break;
    case PipePrim::kLineStrip:
        if (an) line_prim(ab, s);
        break;
    case PipePrim::kLineLoop:
        if (!an) af = s;
        else line_prim(ab, s);
        break;
    case PipePrim::kTriangles:
        if (an % 3 == 0) aa = s;
        else if (an % 3 == 2) tri(aa, ab, s);
        break;
    case PipePrim::kTriangleStrip:
        if (an >= 2) {
            if (!((an - 2) & 1)) tri(aa, ab, s);
            else if (flat_first) tri(aa, s, ab);
            else tri(ab, aa, s);
        }
        aa = ab;
        break;
    case PipePrim::kTriangleFan:
        if (!an) af = s;
        else if (an >= 2) flat_first ? tri(ab, s, af) : tri(af, ab, s);
        break;
    }
    ab = s;
    ++an;
}

// Moves vertices still referenced by the assembler into the carry slots of the next batch.
void Ctx::carry() {
    int32_t* refs[3] = {&af, &aa, &ab};
    const int32_t stage = kCarry + kBatch;
    for (int32_t i = 0; i < 3; ++i)
        if (*refs[i] >= 0) __builtin_memcpy(vtx(stage + i), vtx(*refs[i]), size_t(vstride) * 4);
    for (int32_t i = 0; i < 3; ++i)
        if (*refs[i] >= 0) {
            __builtin_memcpy(vtx(i), vtx(stage + i), size_t(vstride) * 4);
            *refs[i] = i;
        }
}

void Ctx::run() {
    const pipe::IndexBuffer& ib = st->ib;
    const uint32_t ibytes = ib.index_bytes;
    const bool indexed = draw.indexed && (ibytes == 1 || ibytes == 2 || ibytes == 4);
    if (draw.indexed && !indexed) return;
    const uint8_t* ip = nullptr;
    uint64_t isize = 0;
    if (indexed && ib.mem.vram < vram_size) {
        ip = mem_at(vram, ib.mem.vram);
        isize = ib.mem.size < vram_size - ib.mem.vram ? ib.mem.size : vram_size - ib.mem.vram;
    }
    const uint32_t imask = ibytes == 4 ? 0xffffffffu : (1u << (8 * ibytes)) - 1;
    const uint32_t restart_idx = ib.restart_index & imask;
    for (instance = 0; instance < draw.instances; ++instance) {
        an = 0, aa = ab = af = -1;
        for (uint32_t pos = 0; pos < draw.count;) {
            carry();
            const uint32_t nb = draw.count - pos < kBatch ? draw.count - pos : kBatch;
            ++gen;
            int32_t next = kCarry, pslot[4];
            uint32_t pvid[4], np = 0;
            for (uint32_t e = 0; e < nb; ++e) {
                uint32_t vid;
                if (indexed) {
                    const uint64_t off = (uint64_t{draw.first} + pos + e) * ibytes;
                    uint32_t raw = 0;
                    if (ip && off + ibytes <= isize) raw = ibytes == 1 ? ip[off] : ibytes == 2 ? ld16(ip + off) : ld32(ip + off);
                    if (ib.restart && raw == restart_idx) {
                        eslot[e] = -1;
                        continue;
                    }
                    vid = raw + static_cast<uint32_t>(draw.base_vertex);
                    HashEnt* h = hash.data();
                    uint32_t k = (vid * 0x9e3779b1u) >> (32 - kHashBits);
                    while (h[k].gen == gen && h[k].key != vid) k = (k + 1) & ((1u << kHashBits) - 1);
                    if (h[k].gen == gen) {
                        eslot[e] = static_cast<int32_t>(h[k].slot);
                        continue;
                    }
                    h[k] = {vid, static_cast<uint32_t>(next), gen};
                } else {
                    vid = draw.first + pos + e;
                }
                eslot[e] = next;
                pslot[np] = next++, pvid[np] = vid;
                if (++np == 4) shade(pslot, pvid, 4), np = 0;
            }
            if (np) shade(pslot, pvid, np);
            for (uint32_t e = 0; e < nb; ++e) eslot[e] < 0 ? restart() : put(eslot[e]);
            pos += nb;
        }
        restart();
    }
}

// ---------------------------------------------------------------------------------------------
// Clipping

Vtx* Ctx::new_vtx() {
    if (scratch_used >= scratch_cap) return nullptr;
    return reinterpret_cast<Vtx*>(scratch.data() + size_t(scratch_used++) * vstride);
}

// Point on segment a (inside) -> b at clip-space parameter t; noperspective attributes use the
// matching screen-space parameter.
Vtx* Ctx::lerp_vtx(const Vtx* a, const Vtx* b, float t) {
    Vtx* n = new_vtx();
    if (!n) return nullptr;
    for (int c = 0; c < 4; ++c) n->clip[c] = a->clip[c] + (b->clip[c] - a->clip[c]) * t;
    const float* aa_ = attr(a);
    const float* ba = attr(b);
    float* na = attr(n);
    for (uint32_t k = 0; k < n_lin; ++k) na[k] = aa_[k] + (ba[k] - aa_[k]) * t;
    if (n_np > n_lin) {
        const float wd = (1.0f - t) * a->clip[3] + t * b->clip[3];
        const float us = wd != 0.0f ? t * b->clip[3] / wd : t;
        for (uint32_t k = n_lin; k < n_np; ++k) na[k] = aa_[k] + (ba[k] - aa_[k]) * us;
    }
    __builtin_memcpy(na + n_np, aa_ + n_np, size_t(n_flat - n_np) * 4);
    for (uint32_t k = cd_off; k < nattr; ++k) na[k] = aa_[k] + (ba[k] - aa_[k]) * t;
    n->psize = a->psize, n->code = 0;
    return n;
}

void Ctx::tri(int32_t i0, int32_t i1, int32_t i2) {
    Vtx* v[3] = {vtx(i0), vtx(i1), vtx(i2)};
    const uint64_t co = v[0]->code | v[1]->code | v[2]->code, ca = v[0]->code & v[1]->code & v[2]->code;
    if ((co & kCodeKilled) || ca) return;
    const Vtx* prov = flat_first ? v[0] : v[2];
    uint8_t fl[3] = {3, 3, 3}; // bit 0: edge to the next vertex is original, bit 1: original vertex
    if (!co) return polygon(v, fl, 3, prov);

    // Sutherland-Hodgman; w-related planes first, each edge interpolated from its inside end.
    scratch_used = 0;
    Vtx** in = poly[0].data();
    uint8_t* fin = pflag[0].data();
    uint32_t n = 3;
    for (uint32_t i = 0; i < 3; ++i) in[i] = v[i], fin[i] = 3;
    constexpr uint8_t kOrder[] = {6, 4, 5, 0, 1, 2, 3};
    for (uint32_t pi = 0; pi < 7 + ncd && n >= 3; ++pi) {
        const uint32_t p = pi < 7 ? kOrder[pi] : pi + 1;
        if (!(co >> p & 1)) continue;
        Vtx** out = in == poly[0].data() ? poly[1].data() : poly[0].data();
        uint8_t* fout = fin == pflag[0].data() ? pflag[1].data() : pflag[0].data();
        uint32_t m = 0;
        for (uint32_t i = 0; i < n; ++i) {
            Vtx* a = in[i];
            Vtx* b = in[(i + 1) % n];
            const float da = dist(a, p), db = dist(b, p);
            const bool ia = da >= 0.0f, ib_ = db >= 0.0f;
            if (ia) out[m] = a, fout[m++] = fin[i];
            if (ia != ib_) {
                Vtx* x = ia ? lerp_vtx(a, b, da / (da - db)) : lerp_vtx(b, a, db / (db - da));
                if (!x) return;
                out[m] = x, fout[m++] = ia ? 0 : (fin[i] & 1);
            }
        }
        in = out, fin = fout, n = m;
    }
    if (n < 3) return;
    for (uint32_t i = 0; i < n; ++i)
        if (!(fin[i] & 2)) to_window(in[i]);
    polygon(in, fin, n, prov);
}

void Ctx::line_prim(int32_t i0, int32_t i1) {
    Vtx* a = vtx(i0);
    Vtx* b = vtx(i1);
    const uint64_t co = a->code | b->code;
    if ((co & kCodeKilled) || (a->code & b->code)) return;
    const float* flat = attr(flat_first ? a : b);
    if (!co) return line(a, b, true, 0.0f, flat);
    float t0 = 0.0f, t1 = 1.0f;
    for (uint32_t p = 0; p < kPlaneUser + ncd; ++p) {
        if (!(co >> p & 1)) continue;
        const float da = dist(a, p), db = dist(b, p);
        if (da < 0.0f && db < 0.0f) return;
        if (da < 0.0f) t0 = fm::max(t0, da / (da - db));
        else if (db < 0.0f) t1 = fm::min(t1, da / (da - db));
    }
    if (!(t0 < t1)) return;
    scratch_used = 0;
    Vtx* na = t0 > 0.0f ? lerp_vtx(a, b, t0) : a;
    Vtx* nb = t1 < 1.0f ? lerp_vtx(a, b, t1) : b;
    if (!na || !nb) return;
    if (na != a) to_window(na);
    if (nb != b) to_window(nb);
    line(na, nb, true, 0.0f, flat);
}

void Ctx::point_prim(int32_t i0) {
    Vtx* v = vtx(i0);
    const float x = v->clip[0], y = v->clip[1], w = v->clip[3];
    if (v->code & (kCodeKilled | 0x70 | ~0xffull)) return; // near, far, w and user planes
    if (!(x >= -w && x <= w && y >= -w && y <= w)) return;  // points are clipped by their center
    point(v, true, 0.0f);
}

// ---------------------------------------------------------------------------------------------
// Polygons, lines and points to triangles

float Ctx::poly_offset(const float* x, const float* y, const float* z, float zmax) const {
    const float ax = x[1] - x[0], ay = y[1] - y[0], bx = x[2] - x[0], by = y[2] - y[0];
    const float area = ax * by - bx * ay;
    float m = 0.0f;
    if (area != 0.0f) {
        const float dzdx = ((z[1] - z[0]) * by - (z[2] - z[0]) * ay) / area;
        const float dzdy = ((z[2] - z[0]) * ax - (z[1] - z[0]) * bx) / area;
        m = fm::max(fm::fabs(dzdx), fm::fabs(dzdy));
    }
    float r = zres;
    if (!r) { // float depth: 2^(e - 23) for the largest depth exponent of the primitive
        const int32_t e = static_cast<int32_t>((fm::bits(zmax) >> 23) & 0xff) - 23;
        r = fm::from_bits(static_cast<uint32_t>(e > 1 ? e : 1) << 23);
    }
    float o = m * st->rs.offset_factor + r * st->rs.offset_units;
    const float c = st->rs.offset_clamp;
    if (c > 0.0f) o = fm::min(o, c);
    else if (c < 0.0f) o = fm::max(o, c);
    return fm::isnan(o) ? 0.0f : o;
}

void Ctx::polygon(Vtx* const* pv, const uint8_t* fl, uint32_t n, const Vtx* prov) {
    int32_t* X = snap.data();
    int32_t* Y = X + n;
    for (uint32_t i = 0; i < n; ++i) X[i] = fm::iround(pv[i]->win[0] * kSub), Y[i] = fm::iround(pv[i]->win[1] * kSub);
    int64_t area = 0, best = 0;
    uint32_t bi = 1;
    for (uint32_t i = 1; i + 1 < n; ++i) {
        const int64_t a = int64_t{X[i] - X[0]} * (Y[i + 1] - Y[0]) - int64_t{X[i + 1] - X[0]} * (Y[i] - Y[0]);
        area += a;
        if ((a < 0 ? -a : a) > best) best = a < 0 ? -a : a, bi = i;
    }
    if (!area) return;
    const bool front = (area < 0) == front_ccw; // negative area is counter-clockwise with y down
    const abi::PipeCull cull = st->rs.cull;
    if (cull == abi::PipeCull::kFrontAndBack || (cull == abi::PipeCull::kFront && front) ||
        (cull == abi::PipeCull::kBack && !front))
        return;
    const PipePolyMode mode = front ? st->rs.poly_front : st->rs.poly_back;
    const uint32_t oflag = mode == PipePolyMode::kFill   ? abi::kPipeRsOffsetFill
                           : mode == PipePolyMode::kLine ? abi::kPipeRsOffsetLine
                                                         : abi::kPipeRsOffsetPoint;
    float offset = 0.0f;
    if (st->rs.flags & oflag) {
        const float x[3] = {pv[0]->win[0], pv[bi]->win[0], pv[bi + 1]->win[0]};
        const float y[3] = {pv[0]->win[1], pv[bi]->win[1], pv[bi + 1]->win[1]};
        const float z[3] = {pv[0]->win[2], pv[bi]->win[2], pv[bi + 1]->win[2]};
        float zmax = 0.0f;
        for (uint32_t i = 0; i < n; ++i) zmax = fm::max(zmax, fm::fabs(pv[i]->win[2]));
        offset = poly_offset(x, y, z, zmax);
    }
    const float* flat = attr(prov);
    if (mode == PipePolyMode::kFill) {
        Tri t;
        t.flat = flat, t.front = front, t.kind = kPrimTri, t.offset = offset, t.rect = &r_tri;
        t.px = t.py = t.psize = 0.0f;
        for (uint32_t i = 1; i + 1 < n; ++i) {
            const uint32_t idx[3] = {0, i, i + 1};
            const int64_t a = int64_t{X[i] - X[0]} * (Y[i + 1] - Y[0]) - int64_t{X[i + 1] - X[0]} * (Y[i] - Y[0]);
            if (!a || (a < 0) != (area < 0)) continue; // slivers from clipping round-off
            for (int k = 0; k < 3; ++k) {
                const Vtx* v = pv[idx[k]];
                t.X[k] = X[idx[k]], t.Y[k] = Y[idx[k]], t.z[k] = v->win[2], t.q[k] = v->win[3], t.a[k] = attr(v);
            }
            raster(t);
        }
    } else if (mode == PipePolyMode::kLine) {
        for (uint32_t i = 0; i < n; ++i)
            if (fl[i] & 1) line(pv[i], pv[(i + 1) % n], front, offset, flat);
    } else {
        for (uint32_t i = 0; i < n; ++i)
            if (fl[i] & 2) point(pv[i], front, offset);
    }
}

// Lines are parallelograms extended along the minor axis (GL aliased / Vulkan non-strict lines):
// one pixel per major-axis column for width 1, half-open at the end point.
void Ctx::line(const Vtx* a, const Vtx* b, bool front, float offset, const float* flat) {
    const float dx = b->win[0] - a->win[0], dy = b->win[1] - a->win[1];
    if (dx == 0.0f && dy == 0.0f) return;
    const float h = line_w * 0.5f;
    const float ox = fm::fabs(dx) >= fm::fabs(dy) ? 0.0f : h, oy = ox == 0.0f ? h : 0.0f;
    const Vtx* ends[4] = {a, b, b, a};
    const float sgn[4] = {-1.0f, -1.0f, 1.0f, 1.0f};
    int32_t X[4], Y[4];
    for (int k = 0; k < 4; ++k) {
        X[k] = fm::iround(fm::clamp(ends[k]->win[0] + sgn[k] * ox, -kCoordClamp, kCoordClamp) * kSub);
        Y[k] = fm::iround(fm::clamp(ends[k]->win[1] + sgn[k] * oy, -kCoordClamp, kCoordClamp) * kSub);
    }
    Tri t;
    t.flat = flat, t.front = front, t.kind = kPrimLine, t.offset = offset, t.rect = &r_line;
    t.px = t.py = t.psize = 0.0f;
    constexpr int kIdx[2][3] = {{0, 1, 2}, {0, 2, 3}};
    for (const auto& tri : kIdx) {
        for (int k = 0; k < 3; ++k) {
            const Vtx* v = ends[tri[k]];
            t.X[k] = X[tri[k]], t.Y[k] = Y[tri[k]], t.z[k] = v->win[2], t.q[k] = v->win[3], t.a[k] = attr(v);
        }
        raster(t);
    }
}

void Ctx::point(const Vtx* v, bool front, float offset) {
    const float s = v->psize, h = s * 0.5f, x = v->win[0], y = v->win[1];
    const float cxs[4] = {x - h, x + h, x + h, x - h}, cys[4] = {y - h, y - h, y + h, y + h};
    Tri t;
    t.flat = attr(v), t.front = front, t.kind = kPrimPoint, t.offset = offset, t.rect = &r_point;
    t.px = x, t.py = y, t.psize = s;
    constexpr int kIdx[2][3] = {{0, 1, 2}, {0, 2, 3}};
    for (const auto& tri : kIdx) {
        for (int k = 0; k < 3; ++k) {
            t.X[k] = fm::iround(fm::clamp(cxs[tri[k]], -kCoordClamp, kCoordClamp) * kSub);
            t.Y[k] = fm::iround(fm::clamp(cys[tri[k]], -kCoordClamp, kCoordClamp) * kSub);
            t.z[k] = v->win[2], t.q[k] = v->win[3], t.a[k] = attr(v);
        }
        raster(t);
    }
}

// ---------------------------------------------------------------------------------------------
// Rasterization: 8x8 blocks with trivial reject, 2x2 quads, integer edge functions, top-left rule

void Ctx::prim_setup(const Tri& t) {
    float* pl = planes.data();
    for (const FsIn& in : fins) {
        ip::Reg& r = *fsm.in(in.reg);
        if (in.kind == kFsVary) {
            const uint32_t off = t.front ? in.off : in.off_back;
            for (uint32_t c = 0; c < 4; ++c, pl += 3) {
                const float a0 = t.a[0][off + c];
                pl[0] = a0, pl[1] = t.a[1][off + c] - a0, pl[2] = t.a[2][off + c] - a0;
            }
        } else if (in.kind == kFsFlat) {
            const uint32_t off = t.front ? in.off : in.off_back;
            for (uint32_t c = 0; c < 4; ++c) {
                uint32_t v;
                __builtin_memcpy(&v, t.flat + off + c, 4);
                r.v[c][0] = r.v[c][1] = r.v[c][2] = r.v[c][3] = v;
            }
        } else if (in.kind == kFsFrontFace) {
            const uint32_t v = t.front ? ~0u : 0u;
            for (uint32_t c = 0; c < 4; ++c) r.v[c][0] = r.v[c][1] = r.v[c][2] = r.v[c][3] = v;
        }
    }
}

void Ctx::raster(Tri& t) {
    int64_t area = int64_t{t.X[1] - t.X[0]} * (t.Y[2] - t.Y[0]) - int64_t{t.X[2] - t.X[0]} * (t.Y[1] - t.Y[0]);
    if (!area) return;
    if (area < 0) {
        auto sw = [](auto& x, auto& y) {
            const auto tmp = x;
            x = y, y = tmp;
        };
        sw(t.X[1], t.X[2]), sw(t.Y[1], t.Y[2]), sw(t.z[1], t.z[2]), sw(t.q[1], t.q[2]), sw(t.a[1], t.a[2]);
        area = -area;
    }
    const Rect32& rc = *t.rect;
    int32_t minx = t.X[0], maxx = t.X[0], miny = t.Y[0], maxy = t.Y[0];
    for (int k = 1; k < 3; ++k) {
        minx = t.X[k] < minx ? t.X[k] : minx, maxx = t.X[k] > maxx ? t.X[k] : maxx;
        miny = t.Y[k] < miny ? t.Y[k] : miny, maxy = t.Y[k] > maxy ? t.Y[k] : maxy;
    }
    int32_t px0 = (minx - kHalf + kSub - 1) >> kSubBits, px1 = (maxx - kHalf) >> kSubBits;
    int32_t py0 = (miny - kHalf + kSub - 1) >> kSubBits, py1 = (maxy - kHalf) >> kSubBits;
    px0 = px0 > rc.x0 ? px0 : rc.x0, py0 = py0 > rc.y0 ? py0 : rc.y0;
    px1 = px1 < rc.x1 - 1 ? px1 : rc.x1 - 1, py1 = py1 < rc.y1 - 1 ? py1 : rc.y1 - 1;
    if (px0 > px1 || py0 > py1) return;

    int64_t sxs[3], sys[3], e0[3], thr[3];
    const int32_t ox = px0 & ~7, oy = py0 & ~7;
    for (int k = 0; k < 3; ++k) {
        const int a = k, b = (k + 1) % 3;
        const int32_t dx = t.X[b] - t.X[a], dy = t.Y[b] - t.Y[a];
        thr[k] = (dy < 0 || (dy == 0 && dx > 0)) ? 0 : 1;
        sxs[k] = -int64_t{dy} * kSub, sys[k] = int64_t{dx} * kSub;
        e0[k] = int64_t{dx} * ((oy << kSubBits) + kHalf - t.Y[a]) - int64_t{dy} * ((ox << kSubBits) + kHalf - t.X[a]);
    }
    prim_setup(t);
    Setup s;
    s.z0 = t.z[0] + t.offset, s.dz1 = t.z[1] - t.z[0], s.dz2 = t.z[2] - t.z[0];
    s.q0 = t.q[0], s.q1 = t.q[1], s.q2 = t.q[2];
    const float inv = 1.0f / static_cast<float>(area);

    for (int32_t by = oy; by <= py1; by += 8) {
        for (int32_t bx = ox; bx <= px1; bx += 8) {
            int64_t eb[3];
            bool reject = false;
            for (int k = 0; k < 3; ++k) {
                eb[k] = e0[k] + (bx - ox) * sxs[k] + (by - oy) * sys[k];
                const int64_t emax = eb[k] + (sxs[k] > 0 ? 7 * sxs[k] : 0) + (sys[k] > 0 ? 7 * sys[k] : 0);
                reject |= emax < thr[k];
            }
            if (reject) continue;
            const int32_t qy0 = by > (py0 & ~1) ? by : (py0 & ~1), qy1 = by + 7 < py1 ? by + 7 : py1;
            const int32_t qx0 = bx > (px0 & ~1) ? bx : (px0 & ~1), qx1 = bx + 7 < px1 ? bx + 7 : px1;
            for (int32_t qy = qy0; qy <= qy1; qy += 2) {
                const uint32_t ym = (qy >= py0 ? 0x3u : 0u) | (qy + 1 <= py1 ? 0xcu : 0u);
                for (int32_t qx = qx0; qx <= qx1; qx += 2) {
                    const uint32_t xm = (qx >= px0 ? 0x5u : 0u) | (qx + 1 <= px1 ? 0xau : 0u);
                    uint32_t cov = xm & ym;
                    int64_t e[3][4];
                    for (int k = 0; k < 3; ++k) {
                        const int64_t q = eb[k] + (qx - bx) * sxs[k] + (qy - by) * sys[k];
                        e[k][0] = q, e[k][1] = q + sxs[k], e[k][2] = q + sys[k], e[k][3] = q + sxs[k] + sys[k];
                        for (uint32_t l = 0; l < 4; ++l)
                            if (e[k][l] < thr[k]) cov &= ~(1u << l);
                    }
                    if (!cov) continue;
                    float b1[4], b2[4];
                    for (uint32_t l = 0; l < 4; ++l)
                        b1[l] = static_cast<float>(e[2][l]) * inv, b2[l] = static_cast<float>(e[0][l]) * inv;
                    quad(t, s, qx, qy, cov, b1, b2);
                }
            }
        }
    }
}

void Ctx::quad(const Tri& t, const Setup& s, int32_t qx, int32_t qy, uint32_t cov, const float* b1, const float* b2) {
    float z[4];
    for (uint32_t l = 0; l < 4; ++l) z[l] = fm::clamp(s.z0 + b1[l] * s.dz1 + b2[l] * s.dz2, zlo, zhi);
    uint8_t* zp[4] = {};
    uint32_t mask = cov;
    if (ds_on) {
        for (uint32_t l = 0; l < 4; ++l)
            if (cov >> l & 1) zp[l] = ds.base + uint64_t(qy + int32_t(l >> 1)) * ds.pitch + uint64_t(qx + int32_t(l & 1)) * ds.bpp;
        if (early && !(mask = ds.quad(ds, zp, z, mask, t.front))) return;
    }
    if (!fsp) return;

    float p1[4], p2[4], wi[4];
    for (uint32_t l = 0; l < 4; ++l) {
        const float l1 = b1[l] * s.q1, l2 = b2[l] * s.q2, sum = (1.0f - b1[l] - b2[l]) * s.q0 + l1 + l2;
        const float is = 1.0f / sum;
        p1[l] = l1 * is, p2[l] = l2 * is, wi[l] = sum;
    }
    const float* pl = planes.data();
    for (const FsIn& in : fins) {
        ip::Reg& r = *fsm.in(in.reg);
        switch (in.kind) {
        case kFsVary: {
            const float* w1 = in.np ? b1 : p1;
            const float* w2 = in.np ? b2 : p2;
            for (uint32_t c = 0; c < 4; ++c, pl += 3)
                for (uint32_t l = 0; l < 4; ++l) r.v[c][l] = u(pl[0] + w1[l] * pl[1] + w2[l] * pl[2]);
            break;
        }
        case kFsFragCoord:
            for (uint32_t l = 0; l < 4; ++l) {
                const float y = static_cast<float>(qy + int32_t(l >> 1)) + 0.5f;
                r.v[0][l] = u(static_cast<float>(qx + int32_t(l & 1)) + 0.5f);
                r.v[1][l] = u(fc_lower ? static_cast<float>(fbh) - y : y);
                r.v[2][l] = u(z[l]), r.v[3][l] = u(wi[l]);
            }
            break;
        case kFsPointCoord:
            for (uint32_t l = 0; l < 4; ++l) {
                float ps = 0.0f, pt = 0.0f;
                if (t.kind == kPrimPoint) {
                    ps = 0.5f + (static_cast<float>(qx + int32_t(l & 1)) + 0.5f - t.px) / t.psize;
                    pt = 0.5f + (static_cast<float>(qy + int32_t(l >> 1)) + 0.5f - t.py) / t.psize;
                    if (pc_lower) pt = 1.0f - pt;
                }
                r.v[0][l] = u(ps), r.v[1][l] = u(pt), r.v[2][l] = 0, r.v[3][l] = u(1.0f);
            }
            break;
        default: break;
        }
    }
    mask &= fsm.run(fs_derivs ? ip::kAllLanes : mask, true);
    if (!mask) return;
    if (depth_out != kNone) {
        const ip::Reg& d = *fsm.out(depth_out);
        for (uint32_t l = 0; l < 4; ++l) z[l] = fm::clamp(f(d.v[0][l]), 0.0f, 1.0f);
    }
    if (ds_on && !early && !(mask = ds.quad(ds, zp, z, mask, t.front))) return;
    for (uint32_t i = 0; i < nrt; ++i) {
        const Rt& r = rt[i];
        uint8_t* px[4] = {};
        for (uint32_t l = 0; l < 4; ++l)
            if (mask >> l & 1) px[l] = r.base + uint64_t(qy + int32_t(l >> 1)) * r.pitch + uint64_t(qx + int32_t(l & 1)) * r.bpp;
        r.quad(r, px, *fsm.out(r.out), mask);
    }
}

// ---------------------------------------------------------------------------------------------
// Clear

void fill_rows(uint8_t* base, uint32_t pitch, const Rect32& r, uint32_t bpp, const uint8_t* px, const uint8_t* wm, bool full) {
    for (int32_t y = r.y0; y < r.y1; ++y) {
        uint8_t* row = base + uint64_t(y) * pitch + uint64_t(r.x0) * bpp;
        const uint32_t n = uint32_t(r.x1 - r.x0) * bpp;
        if (full && bpp == 4) {
            uint32_t v;
            __builtin_memcpy(&v, px, 4);
            for (uint32_t i = 0; i < n; i += 4) __builtin_memcpy(row + i, &v, 4);
        } else if (full) {
            for (uint32_t i = 0; i < n; ++i) row[i] = px[i % bpp];
        } else {
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t k = i % bpp;
                row[i] = static_cast<uint8_t>((row[i] & ~wm[k]) | (px[k] & wm[k]));
            }
        }
    }
}

Rect32 clear_rect(const pipe::State& s, int32_t w, int32_t h) {
    Rect32 r{0, 0, w, h};
    if (s.scissor_en) {
        const int64_t x1 = int64_t{s.scissor.x} + s.scissor.w, y1 = int64_t{s.scissor.y} + s.scissor.h;
        r.x0 = s.scissor.x < uint32_t(w) ? int32_t(s.scissor.x) : w;
        r.y0 = s.scissor.y < uint32_t(h) ? int32_t(s.scissor.y) : h;
        r.x1 = x1 < w ? int32_t(x1) : w;
        r.y1 = y1 < h ? int32_t(y1) : h;
    }
    return r;
}

template <PipeFmt F> void pack_color(const float c[4], uint8_t* out) {
    float v[4];
    for (int k = 0; k < 4; ++k) v[k] = Px<F>::kUnorm ? fm::clamp(c[k], 0.0f, 1.0f) : c[k];
    Px<F>::pack(v, out);
}

bool pack_any(PipeFmt fmt, const float c[4], uint8_t* out) {
    switch (fmt) {
#define SW_PACK_FMT(x)                                                                                                 \
    case PipeFmt::x: pack_color<PipeFmt::x>(c, out); return true;
        SW_PACK_FMT(kB8G8R8A8Unorm) SW_PACK_FMT(kR8G8B8A8Unorm) SW_PACK_FMT(kB5G6R5Unorm) SW_PACK_FMT(kB4G4R4A4Unorm)
        SW_PACK_FMT(kB5G5R5A1Unorm) SW_PACK_FMT(kR8Unorm) SW_PACK_FMT(kR8G8Unorm) SW_PACK_FMT(kR16G16B16A16Float)
        SW_PACK_FMT(kR32G32B32A32Float) SW_PACK_FMT(kR32Float) SW_PACK_FMT(kR16Float) SW_PACK_FMT(kR10G10B10A2Unorm)
#undef SW_PACK_FMT
    default: return false;
    }
}

using UnpackFn = void (*)(const uint8_t*, float[4]);
UnpackFn unpack_fn(PipeFmt fmt) {
    switch (fmt) {
#define SW_UNPACK_FMT(x)                                                                                               \
    case PipeFmt::x: return Px<PipeFmt::x>::unpack;
        SW_UNPACK_FMT(kB8G8R8A8Unorm) SW_UNPACK_FMT(kR8G8B8A8Unorm) SW_UNPACK_FMT(kB5G6R5Unorm)
        SW_UNPACK_FMT(kB4G4R4A4Unorm) SW_UNPACK_FMT(kB5G5R5A1Unorm) SW_UNPACK_FMT(kR8Unorm) SW_UNPACK_FMT(kR8G8Unorm)
        SW_UNPACK_FMT(kR16G16B16A16Float) SW_UNPACK_FMT(kR32G32B32A32Float) SW_UNPACK_FMT(kR32Float)
        SW_UNPACK_FMT(kR16Float) SW_UNPACK_FMT(kR10G10B10A2Unorm)
#undef SW_UNPACK_FMT
    default: return nullptr;
    }
}

} // namespace

pipe::Shader* sw_shader_create(const shader::Module& ir) {
    Shader* s = static_cast<Shader*>(usr::malloc(sizeof(Shader)));
    if (!s) return nullptr;
    s->prog = ip::create(ir);
    if (!s->prog) {
        usr::free(s);
        return nullptr;
    }
    return reinterpret_cast<pipe::Shader*>(s);
}

void sw_shader_destroy(pipe::Shader* sh) {
    Shader* s = reinterpret_cast<Shader*>(sh);
    if (!s) return;
    ip::destroy(s->prog);
    usr::free(s);
}

bool sw_pipe_draw(uint8_t* vram, uint64_t vram_size, const pipe::State& st, const pipe::Draw& draw) {
    if (!draw.count || !draw.instances) return true;
    Ctx* c = gpu::make<Ctx>();
    if (!c) return false;
    const bool ok = c->setup(vram, vram_size, st, draw);
    gpu::destroy(c);
    return ok;
}

bool sw_pipe_blit(uint8_t* vram, uint64_t vram_size, const pipe::Surface& dst, const pipe::Rect& dr,
                  const pipe::Surface& src, const pipe::Rect& sr, abi::PipeFilter filter) {
    const uint32_t dbpp = pipe::fmt_info(dst.fmt).bytes, sbpp = pipe::fmt_info(src.fmt).bytes;
    int32_t dw, dh, sw, sh;
    if (!surface_extent(dst, vram_size, dbpp, dw, dh) || !surface_extent(src, vram_size, sbpp, sw, sh)) return false;
    if (!dr.w || !dr.h || !sr.w || !sr.h || uint64_t{dr.x} + dr.w > uint64_t(dw) || uint64_t{dr.y} + dr.h > uint64_t(dh) ||
        uint64_t{sr.x} + sr.w > uint64_t(sw) || uint64_t{sr.y} + sr.h > uint64_t(sh))
        return false;
    uint8_t* const db = mem_at(vram, dst.mem.vram);
    const uint8_t* const sb = mem_at(static_cast<const uint8_t*>(vram), src.mem.vram);
    const bool scaled = dr.w != sr.w || dr.h != sr.h;
    // Same format and no scaling: exact bit copy (also the only path for depth/stencil formats).
    if (dst.fmt == src.fmt && !scaled) {
        for (uint32_t y = 0; y < dr.h; ++y)
            __builtin_memmove(db + uint64_t{dr.y + y} * dst.pitch + uint64_t{dr.x} * dbpp,
                              sb + uint64_t{sr.y + y} * src.pitch + uint64_t{sr.x} * sbpp, uint64_t{dr.w} * dbpp);
        return true;
    }
    const UnpackFn unpack = unpack_fn(src.fmt);
    float probe[4] = {};
    uint8_t tmp[16];
    if (!unpack || !pack_any(dst.fmt, probe, tmp)) return false;
    // Sample at destination pixel centres mapped into the source rectangle; linear clamps to the source surface.
    const float kx = static_cast<float>(sr.w) / static_cast<float>(dr.w), ky = static_cast<float>(sr.h) / static_cast<float>(dr.h);
    const bool linear = scaled && filter == abi::PipeFilter::kLinear;
    auto texel = [&](int32_t x, int32_t y, float o[4]) {
        x = x < 0 ? 0 : (x >= sw ? sw - 1 : x), y = y < 0 ? 0 : (y >= sh ? sh - 1 : y);
        unpack(sb + uint64_t(y) * src.pitch + uint64_t(x) * sbpp, o);
    };
    for (uint32_t y = 0; y < dr.h; ++y) {
        const float fy = static_cast<float>(sr.y) + (static_cast<float>(y) + 0.5f) * ky;
        uint8_t* row = db + uint64_t{dr.y + y} * dst.pitch;
        for (uint32_t x = 0; x < dr.w; ++x) {
            const float fx = static_cast<float>(sr.x) + (static_cast<float>(x) + 0.5f) * kx;
            float c[4];
            if (linear) {
                const float ux = fx - 0.5f, uy = fy - 0.5f;
                const int32_t x0 = static_cast<int32_t>(fm::floor(ux)), y0 = static_cast<int32_t>(fm::floor(uy));
                const float ax = ux - static_cast<float>(x0), ay = uy - static_cast<float>(y0);
                float t00[4], t10[4], t01[4], t11[4];
                texel(x0, y0, t00), texel(x0 + 1, y0, t10), texel(x0, y0 + 1, t01), texel(x0 + 1, y0 + 1, t11);
                for (int k = 0; k < 4; ++k) {
                    const float top = t00[k] + (t10[k] - t00[k]) * ax, bot = t01[k] + (t11[k] - t01[k]) * ax;
                    c[k] = top + (bot - top) * ay;
                }
            } else {
                int32_t sx = static_cast<int32_t>(fx), sy = static_cast<int32_t>(fy);
                const int32_t xmax = static_cast<int32_t>(sr.x + sr.w) - 1, ymax = static_cast<int32_t>(sr.y + sr.h) - 1;
                texel(sx < xmax ? sx : xmax, sy < ymax ? sy : ymax, c);
            }
            pack_any(dst.fmt, c, row + uint64_t{dr.x + x} * dbpp);
        }
    }
    return true;
}

bool sw_pipe_clear(uint8_t* vram, uint64_t vram_size, const pipe::State& st, const pipe::Clear& clear) {
    const bool nomask = clear.mask & abi::kPipeClearNoMasks;
    if (clear.mask & abi::kPipeClearColor) {
        for (uint32_t i = 0; i < st.ncolor && i < pipe::kMaxTargets; ++i) {
            const pipe::Surface& s = st.color[i];
            ChanLayout cl;
            int32_t w, h;
            if (!s.valid() || !chan_layout(s.fmt, cl)) continue;
            const uint32_t bpp = pipe::fmt_info(s.fmt).bytes;
            if (!surface_extent(s, vram_size, bpp, w, h)) continue;
            uint8_t px[16], wm[16], all[16];
            chan_mask(cl, nomask ? 0xf : st.blend[i].color_mask & 0xf, wm);
            chan_mask(cl, 0xf, all);
            bool full = true, any = false;
            for (int k = 0; k < 16; ++k) full &= wm[k] == all[k], any |= wm[k] != 0;
            if (!any || !pack_any(s.fmt, clear.color, px)) continue;
            fill_rows(mem_at(vram, s.mem.vram), s.pitch, clear_rect(st, w, h), bpp, px, wm, full);
        }
    }
    const pipe::Surface& z = st.zs;
    int32_t w, h;
    const uint32_t zb = pipe::fmt_info(z.fmt).bytes;
    if ((clear.mask & (abi::kPipeClearDepth | abi::kPipeClearStencil)) && select_ds(z.fmt) && surface_extent(z, vram_size, zb, w, h)) {
        const bool cd = (clear.mask & abi::kPipeClearDepth) && (nomask || st.ds.depth_write);
        const uint8_t smask = (clear.mask & abi::kPipeClearStencil) ? (nomask ? 0xff : st.ds.front.writemask) : 0;
        uint8_t px[4] = {}, wm[4] = {};
        const float d = fm::clamp(clear.depth, 0.0f, 1.0f);
        if (z.fmt == PipeFmt::kZ16Unorm) {
            st16(px, static_cast<uint16_t>(unorm(d, 65535)));
            wm[0] = wm[1] = cd ? 0xff : 0;
        } else if (z.fmt == PipeFmt::kZ32Float) {
            stf(px, d);
            wm[0] = wm[1] = wm[2] = wm[3] = cd ? 0xff : 0;
        } else {
            st32(px, unorm24(d) | uint32_t{clear.stencil} << 24);
            wm[0] = wm[1] = wm[2] = cd ? 0xff : 0, wm[3] = smask;
        }
        bool full = true, any = false;
        for (uint32_t k = 0; k < zb; ++k) full &= wm[k] == 0xff, any |= wm[k] != 0;
        if (any) fill_rows(mem_at(vram, z.mem.vram), z.pitch, clear_rect(st, w, h), zb, px, wm, full);
    }
    return true;
}

} // namespace gpu::sw
