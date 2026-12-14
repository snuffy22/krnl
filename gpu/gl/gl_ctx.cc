// OpenGL 1.3 client context, state machine, and DRM command submission
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gl/gl.h"
#include "abi/drm.h"
#include "abi/endian.h"
#include "common/math.h"
#include "common/ring_client.h"
#include "core/ir/ir.h"
#include "core/state.h"
#include "core/util/sw_tnl.h"

namespace {

using gpu::core::CullMode;
using gpu::core::ViewportState;
using gpu::core::util::ClipVertex;
using gpu::core::util::Mat4;
using gpu::core::util::ScreenTri;

uintptr_t gl_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001018240000ULL;
#elif defined(__i386__)
    return 0x13E00000U;
#else
    return 0x10240000U;
#endif
}

constexpr size_t kMatrixStackDepth = 8;
constexpr size_t kMaxGlTextures    = 512;
constexpr size_t kMaxTexUnits      = 4;
constexpr size_t kMaxGlBuffers     = 1024;
constexpr size_t kMaxGlShaders     = 4;
constexpr size_t kMaxGlPrograms    = 4;
constexpr size_t kMaxGlLights      = 4;
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
constexpr size_t kGlShmBytes       = 65536u;
constexpr size_t kMaxBatchTris     = 256;
constexpr size_t kVboArenaBytes    = 16u * 1024u * 1024u;
#elif defined(__i386__)
constexpr size_t kGlShmBytes       = 65536u;
constexpr size_t kMaxBatchTris     = 256;
constexpr size_t kVboArenaBytes    = 12u * 1024u * 1024u;
#else
constexpr size_t kGlShmBytes       = 4096u;
constexpr size_t kMaxBatchTris     = 30;
constexpr size_t kVboArenaBytes    = 512u * 1024u;
#endif
constexpr size_t kGlCsBytes        = kGlShmBytes - 128u;
constexpr size_t kMaxDisplayLists  = 8;
constexpr size_t kMaxDlOps         = 256;

struct GlBuffer {
    bool     allocated;
    uint8_t* ptr;
    size_t   size;
    GLenum   usage;
};

struct GlQuery {
    bool     allocated;
    bool     active;
    bool     ready;
    uint32_t samples;
};
constexpr size_t kMaxGlQueries = 16u;

struct GlShader {
    bool   allocated, compiled, uses_tex, invert_rgb;
    GLenum type;
    char   tgsi[512];
    size_t tgsi_len;
};

struct GlProgram {
    bool     allocated, linked;
    uint32_t vs_id, fs_id, gpu_fs_id;
};

struct GlTexture {
    bool     allocated;
    uint32_t gem_handle, width, height;
    GLenum   wrap_s, wrap_t, min_filter, mag_filter;
    uint8_t  tex_fmt; // 0=ARGB8888, 1=RGB565, 2=ARGB4444, 3=ARGB1555
    bool     has_mips;
};

struct GlLight {
    bool  enabled;
    float pos[4];
    float amb[4];
    float diff[4];
    float spec[4];
};

struct GlMaterial {
    float amb[4];
    float diff[4];
    float emis[4];
    float shininess;
};

struct GlImmVert {
    float   x, y, z, r, g, b, a, u, v, u1, v1;
    uint8_t fog_f;
};

struct GlTexUnit {
    bool        tex_2d;
    uint32_t    bound_tex;
    GLenum      env_mode, combine_rgb, combine_alpha;
    float       rgb_scale;
    float       env_color[4];
    Mat4        tex_stack[kMatrixStackDepth];
    size_t      tex_top;
    bool        tex_non_ident;
    float       cur_u, cur_v;
    bool        va_uv_en;
    const void* va_uv_ptr;
    uint32_t    va_uv_vbo;
    GLint       va_uv_sz;
    GLsizei     va_uv_stride;
};

enum class DlOpKind : uint8_t {
    kBegin = 1, kEnd, kVertex3f, kColor4f, kNormal3f, kTexCoord2f,
    kEnable, kDisable, kTranslate, kRotate, kScale, kPushMat, kPopMat,
    kBindTex, kShadeModel,
};

struct DlOp {
    DlOpKind kind;
    GLenum   e0;
    float    f[4];
};

struct DisplayList {
    bool   allocated;
    size_t count;
    DlOp   ops[kMaxDlOps];
};

struct XformVert {
    float    cx, cy, cz, cw;
    float    r, g, b, a;
    float    u0, v0, u1, v1;
    uint8_t  outcode;
    uint8_t  fog_f;
};

struct GlFbo {
    bool     allocated;
    uint32_t color_tex;
};
constexpr size_t kMaxGlFbos = 16u;

struct GlContext {
    bool      ready;
    abi::IoRing ring;
    int32_t   drm_fd, shm_id;
    char*     shm_buf;
    char      driver[16];
    uint32_t  width, height, caps;
    uint32_t  bo[2];
    uint32_t  z_bo, cur_buf;
    bool      double_buf;

    // Error & queries
    GLenum    last_error;

    // Pipeline state
    ViewportState vp;
    uint32_t  clear_rgb;
    uint16_t  clear_z16;
    bool      depth_test, depth_write, cull_en;
    bool      blend_en, blend_add, blend_mul, blend_mul2x, blend_srccol, blend_dsta, scissor_en, alpha_test;
    bool      color_sum_en;
    bool      lighting_en, color_mat_en, normalize_en, rescale_norm_en, fog_en, stencil_test;
    bool      multisample_en, sample_cov_en, sample_cov_inv, z_is_24s8;
    bool      front_ccw, color_mask_all;
    GLenum    depth_func, alpha_func, shade_model, poly_mode, blend_eq, color_ctrl;
    GLenum    stencil_func, stencil_sfail, stencil_zfail, stencil_zpass;
    uint8_t   stencil_ref, stencil_mask, stencil_writemask, clear_stencil;
    uint32_t  clear_z24;
    GLenum    blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a;
    GLenum    fog_coord_src;
    float     alpha_ref, point_size, point_size_min, point_size_max, point_fade_thresh, line_width, sample_cov_val;
    float     point_atten[3];
    float     blend_color[4];
    float     cur_sec_r, cur_sec_g, cur_sec_b;
    float     cur_fog_coord;
    GlQuery   queries[kMaxGlQueries];
    uint32_t  active_query;
    uint32_t  sc_x, sc_y, sc_w, sc_h;
    bool      scissor_dirty, state_dirty, alpha_dirty, fog_dirty, stencil_dirty;
    CullMode  cull_mode;
    uint32_t  active_tex_unit, client_tex_unit;
    uint32_t  bound_vbo, bound_ibo, active_prog, bound_fbo;
    GlFbo     fbos[kMaxGlFbos];
    GlTexUnit tex_units[kMaxTexUnits];

    // Lighting, material & fog
    GlLight    lights[kMaxGlLights];
    GlMaterial mat;
    float      light_model_amb[4];
    GLenum     fog_mode;
    float      fog_start, fog_end, fog_density;
    float      fog_color[4];

    // Matrix stacks
    GLenum    mat_mode;
    Mat4      mv_stack[kMatrixStackDepth];
    Mat4      proj_stack[kMatrixStackDepth];
    size_t    mv_top, proj_top;
    Mat4      mvp_cached;
    bool      mvp_dirty;

    // Textures, VBOs, GLSL
    GlTexture textures[kMaxGlTextures];
    GlBuffer  buffers[kMaxGlBuffers];
    GlShader  shaders[kMaxGlShaders];
    GlProgram programs[kMaxGlPrograms];
    uint32_t  next_gpu_shader_id;

    // Command stream builder
    uint8_t   cs[kGlCsBytes];
    size_t    cs_pos;

    // Batched screen-space triangles (pass 0 + multitexture pass 1 + float-native WARP)
    ScreenTri         tri_batch[kMaxBatchTris];
    size_t            tri_count;
    bool              batch_tex;
    uint32_t          batch_tex_gem;
    ScreenTri         tri_batch1[kMaxBatchTris];
    size_t            tri_count1;
    uint32_t          batch_tex1_gem;
    bool              in_pass1;
    abi::GpuWarpVtx2F warp_batch[kMaxBatchTris * 3u];
    size_t            warp_tri_count;
    bool              warp_batch_dual;
    uint32_t          warp_tex0_gem;
    uint32_t          warp_tex1_gem;

    // Immediate-mode state
    bool      in_begin;
    GLenum    begin_mode;
    float     cur_r, cur_g, cur_b, cur_a;
    float     cur_nx, cur_ny, cur_nz;
    GlImmVert imm_verts[4];
    GlImmVert first_vert;
    XformVert imm_xv[4];
    XformVert first_xv;
    size_t    imm_cnt, strip_idx;

    // Vertex array pointers
    bool        va_pos_en, va_col_en, va_norm_en;
    const void* va_pos_ptr;
    const void* va_col_ptr;
    const void* va_norm_ptr;
    uint32_t    va_pos_vbo, va_col_vbo, va_norm_vbo;
    GLint       va_pos_sz, va_col_sz;
    GLenum      va_pos_type, va_col_type, va_norm_type;
    GLsizei     va_pos_stride, va_col_stride, va_norm_stride;

    // Display list recording state
    uint32_t  rec_list_id;
    bool      rec_exec;
};

// Keep large pools in .bss so user ELF binaries stay compact.
alignas(GlContext) uint8_t g_gl_storage[sizeof(GlContext)];
inline GlContext& ctx() { return *reinterpret_cast<GlContext*>(g_gl_storage); }

uint8_t     g_vbo_arena[kVboArenaBytes];
size_t      g_vbo_arena_used = 0u;
DisplayList g_dlists[kMaxDisplayLists];

void set_err(GLenum e) {
    if (ctx().last_error == GL_NO_ERROR) ctx().last_error = e;
}

uint8_t clamp_u8(float f) {
    if (f <= 0.0f) return 0u;
    if (f >= 1.0f) return 255u;
    return static_cast<uint8_t>(f * 255.0f + 0.5f);
}

float clamp01(float f) {
    if (f < 0.0f) return 0.0f;
    if (f > 1.0f) return 1.0f;
    return f;
}

bool dl_record(const DlOp& op) {
    GlContext& g = ctx();
    if (g.rec_list_id == 0u || g.rec_list_id > kMaxDisplayLists) return false;
    DisplayList& dl = g_dlists[g.rec_list_id - 1u];
    if (dl.count < kMaxDlOps) dl.ops[dl.count++] = op;
    return !g.rec_exec;
}

bool drm_call(const abi::DrmReq& req, abi::DrmResp* resp_out) {
    GlContext& g = ctx();
    const auto* rb = reinterpret_cast<const uint8_t*>(&req);
    for (size_t i = 0; i < sizeof(req); ++i) g.shm_buf[i] = static_cast<char>(rb[i]);
    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(g.drm_fd), 0, sizeof(req), 0, 10);
    wr.flags = abi::kSqeFlagShm;
    wr.aux[0] = static_cast<uint32_t>(g.shm_id);
    int32_t wres = abi::kErrAgain;
    while (wres == abi::kErrAgain) wres = usr::ring_call(g.ring, wr);
    if (wres < 0) return false;
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(g.drm_fd), 0, sizeof(abi::DrmResp), 0, 11);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = static_cast<uint32_t>(g.shm_id);
    int32_t rres = abi::kErrAgain;
    while (rres == abi::kErrAgain) rres = usr::ring_call(g.ring, rd);
    if (rres < static_cast<int32_t>(sizeof(abi::DrmResp))) return false;
    if (resp_out) {
        auto* db = reinterpret_cast<uint8_t*>(resp_out);
        for (size_t i = 0; i < sizeof(abi::DrmResp); ++i) db[i] = static_cast<uint8_t>(g.shm_buf[i]);
        return resp_out->status == 0;
    }
    return true;
}

inline uint8_t* cs_buf() {
    GlContext& g = ctx();
    return g.shm_buf ? reinterpret_cast<uint8_t*>(g.shm_buf + sizeof(abi::DrmReq)) : g.cs;
}

bool drm_submit_cs(const uint8_t* cs, size_t cs_bytes) {
    GlContext& g = ctx();
    if (cs_bytes == 0u || sizeof(abi::DrmReq) + cs_bytes > kGlShmBytes) return false;
    abi::DrmReq req{};
    req.op = static_cast<uint32_t>(abi::DrmOp::kCsSubmit);
    req.cs_bytes = static_cast<uint32_t>(cs_bytes);
    const auto* rb = reinterpret_cast<const uint8_t*>(&req);
    for (size_t i = 0; i < sizeof(req); ++i) g.shm_buf[i] = static_cast<char>(rb[i]);
    if (cs != reinterpret_cast<const uint8_t*>(g.shm_buf + sizeof(req))) {
        const auto* src = reinterpret_cast<const uint32_t*>(cs);
        auto* dst = reinterpret_cast<uint32_t*>(g.shm_buf + sizeof(req));
        const size_t n32 = cs_bytes >> 2;
        for (size_t i = 0; i < n32; ++i) dst[i] = src[i];
        for (size_t i = n32 << 2; i < cs_bytes; ++i) g.shm_buf[sizeof(req) + i] = static_cast<char>(cs[i]);
    }
    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(g.drm_fd),
                                0, static_cast<uint32_t>(sizeof(req) + cs_bytes), 0, 12);
    wr.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
    wr.aux[0] = static_cast<uint32_t>(g.shm_id);
    int32_t r = abi::kErrAgain;
    while (r == abi::kErrAgain) r = usr::ring_call(g.ring, wr);
    return r >= 0;
}

void flush_cs() {
    GlContext& g = ctx();
    if (g.cs_pos == 0u) return;
    drm_submit_cs(cs_buf(), g.cs_pos);
    g.cs_pos = 0u;
}

void cs_reserve(size_t bytes) {
    if (ctx().cs_pos + bytes > kGlCsBytes) flush_cs();
}

void cs_push(uint32_t v) {
    GlContext& g = ctx();
    abi::wr_le32(cs_buf() + g.cs_pos, v);
    g.cs_pos += 4u;
}

void emit_state_if_dirty() {
    GlContext& g = ctx();
    if (g.scissor_dirty) {
        cs_reserve(20u);
        cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dSetScissor, 5u));
        cs_push(g.sc_x);
        cs_push(g.sc_y);
        cs_push(g.sc_w);
        cs_push(g.sc_h);
        g.scissor_dirty = false;
    }
    if (g.alpha_dirty) {
        cs_reserve(12u);
        uint32_t af = 4u; // GL_GREATER
        switch (g.alpha_func) {
            case GL_NEVER:    af = 0u; break;
            case GL_LESS:     af = 1u; break;
            case GL_EQUAL:    af = 2u; break;
            case GL_LEQUAL:   af = 3u; break;
            case GL_GREATER:  af = 4u; break;
            case GL_NOTEQUAL: af = 5u; break;
            case GL_GEQUAL:   af = 6u; break;
            case GL_ALWAYS:   af = 7u; break;
            default:          af = 4u; break;
        }
        cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dSetAlphaFunc, 3u));
        cs_push(af);
        cs_push(static_cast<uint32_t>(clamp_u8(g.alpha_ref)));
        g.alpha_dirty = false;
    }
    if (g.fog_dirty) {
        cs_reserve(12u);
        const uint32_t frgb = (static_cast<uint32_t>(clamp_u8(g.fog_color[0])) << 16) |
                              (static_cast<uint32_t>(clamp_u8(g.fog_color[1])) << 8) |
                              static_cast<uint32_t>(clamp_u8(g.fog_color[2]));
        cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dSetFog, 3u));
        cs_push(g.fog_en ? 1u : 0u);
        cs_push(frgb);
        g.fog_dirty = false;
    }
    if (g.stencil_dirty) {
        cs_reserve(32u);
        auto map_func = [](GLenum f) -> uint32_t {
            switch (f) {
                case GL_NEVER:    return 0u;
                case GL_LESS:     return 1u;
                case GL_EQUAL:    return 2u;
                case GL_LEQUAL:   return 3u;
                case GL_GREATER:  return 4u;
                case GL_NOTEQUAL: return 5u;
                case GL_GEQUAL:   return 6u;
                default:          return 7u; // GL_ALWAYS
            }
        };
        auto map_op = [](GLenum o) -> uint32_t {
            switch (o) {
                case GL_ZERO:    return 1u;
                case GL_REPLACE: return 2u;
                case GL_INCR:    return 3u;
                case GL_DECR:    return 4u;
                case GL_INVERT:  return 5u;
                default:         return 0u; // GL_KEEP
            }
        };
        cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dSetStencil, 8u));
        cs_push(map_func(g.stencil_func));
        cs_push(static_cast<uint32_t>(g.stencil_ref));
        cs_push(static_cast<uint32_t>(g.stencil_mask));
        cs_push(static_cast<uint32_t>(g.stencil_writemask));
        cs_push(map_op(g.stencil_sfail));
        cs_push(map_op(g.stencil_zfail));
        cs_push(map_op(g.stencil_zpass));
        g.stencil_dirty = false;
    }
    if (!g.state_dirty) return;
    cs_reserve(12u);
    uint32_t fl = 0u;
    if (g.depth_test && g.z_bo != 0u) fl |= abi::k3dStateDepthTest;
    if (g.depth_write && g.z_bo != 0u) fl |= abi::k3dStateDepthWrite;
    if (g.stencil_test && g.z_is_24s8 && g.z_bo != 0u) fl |= abi::k3dStateStencilTest;
    if (!g.color_mask_all) fl |= abi::k3dStateNoColorWrite;
    if (g.blend_en) fl |= abi::k3dStateBlend;
    if (g.blend_en && g.blend_add) fl |= abi::k3dStateBlendAdd;
    if (g.blend_en && g.blend_mul) fl |= abi::k3dStateBlendMul;
    if (g.blend_en && g.blend_mul2x) fl |= abi::k3dStateBlendMul2x;
    if (g.blend_en && g.blend_srccol) fl |= abi::k3dStateBlendSrcCol;
    if (g.blend_en && g.blend_dsta) fl |= abi::k3dStateBlendDstA;
    if (g.scissor_en) fl |= abi::k3dStateScissor;
    if (g.depth_func == GL_LEQUAL)   fl |= abi::k3dStateDepthLeq;
    else if (g.depth_func == GL_ALWAYS)   fl |= abi::k3dStateDepthAlways;
    else if (g.depth_func == GL_GEQUAL)   fl |= abi::k3dStateDepthGeq;
    else if (g.depth_func == GL_GREATER)  fl |= abi::k3dStateDepthGt;
    else if (g.depth_func == GL_EQUAL)    fl |= abi::k3dStateDepthEq;
    else if (g.depth_func == GL_NOTEQUAL) fl |= abi::k3dStateDepthNeq;
    if (g.alpha_test) fl |= abi::k3dStateAlphaTest;
    if (g.color_sum_en) fl |= abi::k3dStateColorSum;
    const GlTexUnit& tu = g.tex_units[g.in_pass1 ? 1u : 0u];
    if (tu.tex_2d && tu.bound_tex > 0u && tu.bound_tex <= kMaxGlTextures) {
        const GlTexture& tx = g.textures[tu.bound_tex - 1u];
        if (tx.mag_filter == GL_LINEAR || tx.min_filter == GL_LINEAR ||
            tx.min_filter == GL_LINEAR_MIPMAP_NEAREST || tx.min_filter == GL_LINEAR_MIPMAP_LINEAR) {
            fl |= abi::k3dStateTexFilterLin;
        }
        if (tx.wrap_s == GL_CLAMP_TO_EDGE || tx.wrap_s == GL_CLAMP) fl |= abi::k3dStateTexClampU;
        if (tx.wrap_t == GL_CLAMP_TO_EDGE || tx.wrap_t == GL_CLAMP) fl |= abi::k3dStateTexClampV;
        if (tx.wrap_s == GL_MIRRORED_REPEAT) fl |= abi::k3dStateTexMirrorU;
        if (tx.wrap_t == GL_MIRRORED_REPEAT) fl |= abi::k3dStateTexMirrorV;
        if (tu.env_mode == GL_ADD) fl |= abi::k3dStateTexAdd;
        if (tu.rgb_scale >= 1.9f) fl |= abi::k3dStateTexMod2x;
        if (tx.has_mips && (tx.min_filter == GL_NEAREST_MIPMAP_NEAREST || tx.min_filter == GL_LINEAR_MIPMAP_NEAREST ||
                            tx.min_filter == GL_NEAREST_MIPMAP_LINEAR  || tx.min_filter == GL_LINEAR_MIPMAP_LINEAR)) {
            fl |= abi::k3dStateTexMipmap;
        }
    }
    cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dSetState, 3u));
    cs_push(g.z_bo);
    cs_push(fl);
    g.state_dirty = false;
}

inline bool tex_hw_ok(size_t u) {
    const GlContext& g = ctx();
    const uint32_t tid = g.tex_units[u].bound_tex;
    if (tid == 0u || tid > kMaxGlTextures) return false;
    const GlTexture& tx = g.textures[tid - 1u];
    return tx.width >= 8u && tx.height >= 8u &&
           (tx.width & (tx.width - 1u)) == 0u && (tx.height & (tx.height - 1u)) == 0u &&
           tx.wrap_s != GL_MIRRORED_REPEAT && tx.wrap_t != GL_MIRRORED_REPEAT;
}

inline uint32_t build_tex1_flags() {
    const GlContext& g = ctx();
    uint32_t t1fl = 0u;
    const GlTexUnit& tu1 = g.tex_units[1];
    const GLenum op1 = (tu1.env_mode == GL_COMBINE) ? tu1.combine_rgb : tu1.env_mode;
    if (op1 == GL_DECAL) t1fl |= abi::kDualTex1Decal;
    else if (op1 == GL_ADD || op1 == GL_ADD_SIGNED) t1fl |= abi::kDualTex1Add;
    else if (tu1.rgb_scale >= 1.9f) t1fl |= abi::kDualTex1Mod2x;
    if (tu1.bound_tex > 0u && tu1.bound_tex <= kMaxGlTextures) {
        const GlTexture& tx1 = g.textures[tu1.bound_tex - 1u];
        if (tx1.mag_filter == GL_LINEAR || tx1.min_filter == GL_LINEAR ||
            tx1.min_filter == GL_LINEAR_MIPMAP_NEAREST || tx1.min_filter == GL_LINEAR_MIPMAP_LINEAR) {
            t1fl |= abi::kDualTex1FilterLin;
        }
        if (tx1.wrap_s == GL_CLAMP_TO_EDGE || tx1.wrap_s == GL_CLAMP) t1fl |= abi::kDualTex1ClampU;
        if (tx1.wrap_t == GL_CLAMP_TO_EDGE || tx1.wrap_t == GL_CLAMP) t1fl |= abi::kDualTex1ClampV;
        if (tx1.has_mips && (tx1.min_filter == GL_NEAREST_MIPMAP_NEAREST || tx1.min_filter == GL_LINEAR_MIPMAP_NEAREST ||
                             tx1.min_filter == GL_NEAREST_MIPMAP_LINEAR  || tx1.min_filter == GL_LINEAR_MIPMAP_LINEAR)) {
            t1fl |= abi::kDualTex1Mipmap;
        }
    }
    return t1fl;
}

inline uint32_t active_color_bo(const GlContext& g) {
    if (g.bound_fbo > 0u && g.bound_fbo <= kMaxGlFbos && g.fbos[g.bound_fbo - 1u].allocated) {
        const uint32_t t = g.fbos[g.bound_fbo - 1u].color_tex;
        if (t > 0u && t <= kMaxGlTextures && g.textures[t - 1u].gem_handle != 0u) {
            return g.textures[t - 1u].gem_handle;
        }
    }
    return g.bo[g.cur_buf];
}

inline uint32_t active_fb_width(const GlContext& g) {
    if (g.bound_fbo > 0u && g.bound_fbo <= kMaxGlFbos && g.fbos[g.bound_fbo - 1u].allocated) {
        const uint32_t t = g.fbos[g.bound_fbo - 1u].color_tex;
        if (t > 0u && t <= kMaxGlTextures && g.textures[t - 1u].width > 0u) {
            return g.textures[t - 1u].width;
        }
    }
    return g.width;
}

inline uint32_t active_fb_height(const GlContext& g) {
    if (g.bound_fbo > 0u && g.bound_fbo <= kMaxGlFbos && g.fbos[g.bound_fbo - 1u].allocated) {
        const uint32_t t = g.fbos[g.bound_fbo - 1u].color_tex;
        if (t > 0u && t <= kMaxGlTextures && g.textures[t - 1u].height > 0u) {
            return g.textures[t - 1u].height;
        }
    }
    return g.height;
}

void flush_tris() {
    GlContext& g = ctx();
    if (g.warp_tri_count > 0u) {
        emit_state_if_dirty();
        const uint32_t target = active_color_bo(g);
        if (g.warp_batch_dual) {
            const uint32_t t1fl = build_tex1_flags();
            const size_t words = 6u + g.warp_tri_count * 30u;
            cs_reserve(words * 4u);
            cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dDrawDualTexTrisF, static_cast<uint16_t>(words)));
            cs_push(target);
            cs_push(g.warp_tex0_gem);
            cs_push(g.warp_tex1_gem);
            cs_push(t1fl);
            cs_push(static_cast<uint32_t>(g.warp_tri_count));
            auto* dst = reinterpret_cast<uint32_t*>(cs_buf() + g.cs_pos);
            const auto* src = reinterpret_cast<const uint32_t*>(g.warp_batch);
            const size_t n32 = g.warp_tri_count * 30u;
            for (size_t i = 0; i < n32; ++i) dst[i] = src[i];
            g.cs_pos += n32 * 4u;
        } else {
            const size_t words = 4u + g.warp_tri_count * 24u;
            cs_reserve(words * 4u);
            cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dDrawTexTrisF, static_cast<uint16_t>(words)));
            cs_push(target);
            cs_push(g.warp_tex0_gem);
            cs_push(static_cast<uint32_t>(g.warp_tri_count));
            auto* dst = reinterpret_cast<abi::GpuWarpVtx1F*>(cs_buf() + g.cs_pos);
            const size_t nv = g.warp_tri_count * 3u;
            for (size_t i = 0; i < nv; ++i) {
                const auto& s = g.warp_batch[i];
                dst[i] = abi::GpuWarpVtx1F{s.x, s.y, s.z, s.rhw, s.color, s.specular, s.u0, s.v0};
            }
            g.cs_pos += nv * sizeof(abi::GpuWarpVtx1F);
        }
        g.warp_tri_count = 0u;
        g.warp_batch_dual = false;
        g.warp_tex0_gem = 0u;
        g.warp_tex1_gem = 0u;
    }
    if (g.tri_count == 0u) return;
    emit_state_if_dirty();
    const uint32_t target = active_color_bo(g);
    bool can_dual = g.batch_tex && g.batch_tex_gem != 0u &&
                    g.tri_count1 == g.tri_count && g.batch_tex1_gem != 0u &&
                    (g.caps & abi::kDrmCapDualTex) != 0u &&
                    tex_hw_ok(0u) && tex_hw_ok(1u);
    if (can_dual) {
        // Single-pass hardware Dual-TMU multitexture (Matrox G400/G450/G550 WARP T2GZA)
        const uint32_t t1fl = build_tex1_flags();
        const size_t words = 6u + g.tri_count * 27u;
        cs_reserve(words * 4u);
        cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dDrawDualTexTrisZ, static_cast<uint16_t>(words)));
        cs_push(target);
        cs_push(g.batch_tex_gem);
        cs_push(g.batch_tex1_gem);
        cs_push(t1fl);
        cs_push(static_cast<uint32_t>(g.tri_count));
        for (size_t i = 0; i < g.tri_count; ++i) {
            for (int k = 0; k < 3; ++k) {
                const auto& v0 = g.tri_batch[i].v[k];
                const auto& v1 = g.tri_batch1[i].v[k];
                cs_push(static_cast<uint32_t>(v0.x));
                cs_push(static_cast<uint32_t>(v0.y));
                cs_push(static_cast<uint32_t>(v0.z16));
                cs_push(v0.rgb);
                cs_push(static_cast<uint32_t>(v0.u16));
                cs_push(static_cast<uint32_t>(v0.v16));
                cs_push(static_cast<uint32_t>(v0.q16));
                cs_push(static_cast<uint32_t>(v1.u16));
                cs_push(static_cast<uint32_t>(v1.v16));
            }
        }
        g.tri_count = 0u;
        g.tri_count1 = 0u;
        g.batch_tex1_gem = 0u;
        return;
    }
    if (g.batch_tex && g.batch_tex_gem != 0u) {
        const size_t words = 4u + g.tri_count * 21u;
        cs_reserve(words * 4u);
        cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dDrawTexTrisZ, static_cast<uint16_t>(words)));
        cs_push(target);
        cs_push(g.batch_tex_gem);
        cs_push(static_cast<uint32_t>(g.tri_count));
        for (size_t i = 0; i < g.tri_count; ++i) {
            for (int k = 0; k < 3; ++k) {
                const auto& v = g.tri_batch[i].v[k];
                cs_push(static_cast<uint32_t>(v.x));
                cs_push(static_cast<uint32_t>(v.y));
                cs_push(static_cast<uint32_t>(v.z16));
                cs_push(v.rgb);
                cs_push(static_cast<uint32_t>(v.u16));
                cs_push(static_cast<uint32_t>(v.v16));
                cs_push(static_cast<uint32_t>(v.q16));
            }
        }
    } else {
        const size_t words = 3u + g.tri_count * 12u;
        cs_reserve(words * 4u);
        cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dDrawTrisZ, static_cast<uint16_t>(words)));
        cs_push(target);
        cs_push(static_cast<uint32_t>(g.tri_count));
        for (size_t i = 0; i < g.tri_count; ++i) {
            for (int k = 0; k < 3; ++k) {
                const auto& v = g.tri_batch[i].v[k];
                cs_push(static_cast<uint32_t>(v.x));
                cs_push(static_cast<uint32_t>(v.y));
                cs_push(static_cast<uint32_t>(v.z16));
                cs_push(v.rgb);
            }
        }
    }
    g.tri_count = 0u;

    // Flush batched GL 1.3 multitexture pass 1 (lightmap / detail) in one command.
    if (g.tri_count1 > 0u && g.batch_tex1_gem != 0u) {
        const bool saved_blend = g.blend_en, saved_add = g.blend_add, saved_mul = g.blend_mul;
        const bool saved_mul2x = g.blend_mul2x, saved_srccol = g.blend_srccol, saved_dsta = g.blend_dsta;
        const bool saved_zw = g.depth_write;
        const GLenum saved_df = g.depth_func;
        const GLenum op1 = (g.tex_units[1].env_mode == GL_COMBINE) ? g.tex_units[1].combine_rgb : g.tex_units[1].env_mode;
        g.blend_en = true;
        g.blend_add = (op1 == GL_ADD || op1 == GL_ADD_SIGNED);
        g.blend_mul2x = (!g.blend_add && op1 == GL_MODULATE && g.tex_units[1].rgb_scale >= 1.9f);
        g.blend_mul = (!g.blend_add && (op1 == GL_MODULATE || op1 == GL_DOT3_RGB || op1 == GL_DOT3_RGBA));
        g.blend_srccol = false;
        g.blend_dsta = false;
        g.depth_write = false;
        g.depth_func = GL_LEQUAL;
        g.in_pass1 = true;
        g.state_dirty = true;
        emit_state_if_dirty();

        const size_t words = 4u + g.tri_count1 * 21u;
        cs_reserve(words * 4u);
        cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dDrawTexTrisZ, static_cast<uint16_t>(words)));
        cs_push(target);
        cs_push(g.batch_tex1_gem);
        cs_push(static_cast<uint32_t>(g.tri_count1));
        for (size_t i = 0; i < g.tri_count1; ++i) {
            for (int k = 0; k < 3; ++k) {
                const auto& v = g.tri_batch1[i].v[k];
                cs_push(static_cast<uint32_t>(v.x));
                cs_push(static_cast<uint32_t>(v.y));
                cs_push(static_cast<uint32_t>(v.z16));
                cs_push(v.rgb);
                cs_push(static_cast<uint32_t>(v.u16));
                cs_push(static_cast<uint32_t>(v.v16));
                cs_push(static_cast<uint32_t>(v.q16));
            }
        }
        g.tri_count1 = 0u;
        g.batch_tex1_gem = 0u;

        g.blend_en = saved_blend; g.blend_add = saved_add; g.blend_mul = saved_mul;
        g.blend_mul2x = saved_mul2x; g.blend_srccol = saved_srccol; g.blend_dsta = saved_dsta;
        g.depth_write = saved_zw; g.depth_func = saved_df;
        g.in_pass1 = false;
        g.state_dirty = true;
    }
}

Mat4& cur_matrix() {
    GlContext& g = ctx();
    if (g.mat_mode == GL_PROJECTION) return g.proj_stack[g.proj_top];
    if (g.mat_mode == GL_TEXTURE) {
        GlTexUnit& tu = g.tex_units[g.active_tex_unit];
        tu.tex_non_ident = true;
        return tu.tex_stack[tu.tex_top];
    }
    return g.mv_stack[g.mv_top];
}

const Mat4& get_mvp() {
    GlContext& g = ctx();
    if (g.mvp_dirty) {
        g.mvp_cached = gpu::core::util::mat4_mul(g.proj_stack[g.proj_top], g.mv_stack[g.mv_top]);
        g.mvp_dirty = false;
    }
    return g.mvp_cached;
}

uint32_t unit_tex_gem(size_t unit) {
    GlContext& g = ctx();
    if (unit >= kMaxTexUnits) return 0u;
    const GlTexUnit& tu = g.tex_units[unit];
    if (!tu.tex_2d || tu.bound_tex == 0u || tu.bound_tex > kMaxGlTextures) return 0u;
    return g.textures[tu.bound_tex - 1u].gem_handle;
}

void push_screen_tri_raw(const ScreenTri& tri, bool use_tex, uint32_t tgem) {
    GlContext& g = ctx();
    if (g.active_query > 0u && g.active_query <= kMaxGlQueries) {
        const int64_t a2 = static_cast<int64_t>(tri.v[1].x - tri.v[0].x) * (tri.v[2].y - tri.v[0].y) -
                           static_cast<int64_t>(tri.v[2].x - tri.v[0].x) * (tri.v[1].y - tri.v[0].y);
        const uint64_t px = static_cast<uint64_t>(a2 < 0 ? -a2 : a2) / 2u;
        g.queries[g.active_query - 1u].samples += static_cast<uint32_t>(px);
    }
    if (g.tri_count > 0u && (g.batch_tex != use_tex || g.batch_tex_gem != tgem || g.tri_count >= kMaxBatchTris)) {
        flush_tris();
    }
    g.batch_tex = use_tex;
    g.batch_tex_gem = tgem;
    g.tri_batch[g.tri_count++] = tri;
}

// Evaluate GL 1.1/1.2/1.3 lighting, fog, and per-unit texture matrices on a model-space vertex.
GlImmVert shade_vertex(float x, float y, float z, float r, float g_c, float b, float a,
                       float nx, float ny, float nz, float u0, float v0, float u1, float v1) {
    GlContext& g = ctx();
    uint8_t fog_f = 255u;
    if (g.lighting_en || g.fog_en) {
        const Mat4& mv = g.mv_stack[g.mv_top];
        const float ex = mv.m[0] * x + mv.m[4] * y + mv.m[8]  * z + mv.m[12];
        const float ey = mv.m[1] * x + mv.m[5] * y + mv.m[9]  * z + mv.m[13];
        const float ez = mv.m[2] * x + mv.m[6] * y + mv.m[10] * z + mv.m[14];

        if (g.lighting_en) {
            const float enx = mv.m[0] * nx + mv.m[4] * ny + mv.m[8]  * nz;
            const float eny = mv.m[1] * nx + mv.m[5] * ny + mv.m[9]  * nz;
            const float enz = mv.m[2] * nx + mv.m[6] * ny + mv.m[10] * nz;
            const float nlen = usr::sqrtf(enx * enx + eny * eny + enz * enz);
            const float invn = (nlen > 1e-5f) ? (1.0f / nlen) : 1.0f;
            const float nnx = enx * invn, nny = eny * invn, nnz = enz * invn;

            const float ma[3] = {g.color_mat_en ? r : g.mat.amb[0],
                                 g.color_mat_en ? g_c : g.mat.amb[1],
                                 g.color_mat_en ? b : g.mat.amb[2]};
            const float md[3] = {g.color_mat_en ? r : g.mat.diff[0],
                                 g.color_mat_en ? g_c : g.mat.diff[1],
                                 g.color_mat_en ? b : g.mat.diff[2]};

            float lr = g.mat.emis[0] + ma[0] * g.light_model_amb[0];
            float lg = g.mat.emis[1] + ma[1] * g.light_model_amb[1];
            float lb = g.mat.emis[2] + ma[2] * g.light_model_amb[2];

            for (size_t i = 0u; i < kMaxGlLights; ++i) {
                if (!g.lights[i].enabled) continue;
                const GlLight& L = g.lights[i];
                float lx = L.pos[0], ly = L.pos[1], lz = L.pos[2];
                if (L.pos[3] != 0.0f) { lx -= ex; ly -= ey; lz -= ez; }
                const float llen = usr::sqrtf(lx * lx + ly * ly + lz * lz);
                float ndotl = 0.0f;
                if (llen > 1e-5f) {
                    ndotl = (nnx * lx + nny * ly + nnz * lz) / llen;
                    if (ndotl < 0.0f) ndotl = 0.0f;
                }
                lr += ma[0] * L.amb[0] + md[0] * L.diff[0] * ndotl;
                lg += ma[1] * L.amb[1] + md[1] * L.diff[1] * ndotl;
                lb += ma[2] * L.amb[2] + md[2] * L.diff[2] * ndotl;
            }
            r = clamp01(lr); g_c = clamp01(lg); b = clamp01(lb);
        }

        if (g.fog_en) {
            const float dist = (ez < 0.0f) ? -ez : ez;
            float f = 1.0f;
            if (g.fog_mode == GL_LINEAR) {
                const float denom = g.fog_end - g.fog_start;
                f = (denom > 1e-5f) ? ((g.fog_end - dist) / denom) : 0.0f;
            } else if (g.fog_mode == GL_EXP) {
                const float x_f = g.fog_density * dist;
                f = 1.0f / (1.0f + x_f + 0.5f * x_f * x_f);
            } else {
                const float x_f = g.fog_density * dist;
                f = 1.0f / (1.0f + x_f * x_f);
            }
            f = clamp01(f);
            fog_f = clamp_u8(f);
            // Use hardware per-pixel WARP fog (TGZAF/T2GZAF) when available; software fallback otherwise.
            if ((g.caps & abi::kDrmCapWarp1) == 0u) {
                r   = f * r   + (1.0f - f) * g.fog_color[0];
                g_c = f * g_c + (1.0f - f) * g.fog_color[1];
                b   = f * b   + (1.0f - f) * g.fog_color[2];
            }
        }
    }

    // GL 1.4 GL_COLOR_SUM: add secondary specular color post-lighting/fog.
    if (g.color_sum_en) {
        r   = clamp01(r   + g.cur_sec_r);
        g_c = clamp01(g_c + g.cur_sec_g);
        b   = clamp01(b   + g.cur_sec_b);
    }

    // Apply per-unit GL_TEXTURE matrices only when non-identity.
    float tu0 = u0, tv0 = v0, tu1 = u1, tv1 = v1;
    if (g.tex_units[0].tex_non_ident) {
        const Mat4& tm0 = g.tex_units[0].tex_stack[g.tex_units[0].tex_top];
        tu0 = tm0.m[0] * u0 + tm0.m[4] * v0 + tm0.m[12];
        tv0 = tm0.m[1] * u0 + tm0.m[5] * v0 + tm0.m[13];
    }
    if (g.tex_units[1].tex_non_ident) {
        const Mat4& tm1 = g.tex_units[1].tex_stack[g.tex_units[1].tex_top];
        tu1 = tm1.m[0] * u1 + tm1.m[4] * v1 + tm1.m[12];
        tv1 = tm1.m[1] * u1 + tm1.m[5] * v1 + tm1.m[13];
    }
    return GlImmVert{x, y, z, r, g_c, b, a, tu0, tv0, tu1, tv1, fog_f};
}

void emit_screen_line(const gpu::core::util::ScreenVertex& a, const gpu::core::util::ScreenVertex& b) {
    GlContext& g = ctx();
    const float dx = static_cast<float>(b.x - a.x), dy = static_cast<float>(b.y - a.y);
    const float len = usr::sqrtf(dx * dx + dy * dy);
    if (len < 0.5f) return;
    const float hw = (g.line_width > 1.0f ? g.line_width : 1.5f) * 0.5f;
    const int32_t ox = static_cast<int32_t>((-dy / len) * hw + (dy <= 0.0f ? 0.5f : -0.5f));
    const int32_t oy = static_cast<int32_t>(( dx / len) * hw + (dx >= 0.0f ? 0.5f : -0.5f));
    auto p0 = a; p0.x += ox; p0.y += oy;
    auto p1 = a; p1.x -= ox; p1.y -= oy;
    auto p2 = b; p2.x -= ox; p2.y -= oy;
    auto p3 = b; p3.x += ox; p3.y += oy;
    push_screen_tri_raw(ScreenTri{{p0, p1, p2}}, false, 0u);
    push_screen_tri_raw(ScreenTri{{p0, p2, p3}}, false, 0u);
}

void emit_screen_point(const gpu::core::util::ScreenVertex& p) {
    GlContext& g = ctx();
    const int32_t hs = static_cast<int32_t>((g.point_size > 1.0f ? g.point_size : 2.0f) * 0.5f);
    auto v0 = p; v0.x -= hs; v0.y -= hs;
    auto v1 = p; v1.x += hs + 1; v1.y -= hs;
    auto v2 = p; v2.x += hs + 1; v2.y += hs + 1;
    auto v3 = p; v3.x -= hs; v3.y += hs + 1;
    push_screen_tri_raw(ScreenTri{{v0, v1, v2}}, false, 0u);
    push_screen_tri_raw(ScreenTri{{v0, v2, v3}}, false, 0u);
}

inline uint8_t xform_outcode(float x, float y, float z, float w) {
    uint8_t oc = 0u;
    if (w <= 1e-4f || z + w < 0.0f) oc |= 0x01u;
    if (w - z < 0.0f)               oc |= 0x02u;
    if (x + w < 0.0f)               oc |= 0x04u;
    if (w - x < 0.0f)               oc |= 0x08u;
    if (y + w < 0.0f)               oc |= 0x10u;
    if (w - y < 0.0f)               oc |= 0x20u;
    return oc;
}

inline XformVert xform_vert(const Mat4& mvp, const GlImmVert& v) {
    const float cx = mvp.m[0] * v.x + mvp.m[4] * v.y + mvp.m[8]  * v.z + mvp.m[12];
    const float cy = mvp.m[1] * v.x + mvp.m[5] * v.y + mvp.m[9]  * v.z + mvp.m[13];
    const float cz = mvp.m[2] * v.x + mvp.m[6] * v.y + mvp.m[10] * v.z + mvp.m[14];
    const float cw = mvp.m[3] * v.x + mvp.m[7] * v.y + mvp.m[11] * v.z + mvp.m[15];
    return XformVert{cx, cy, cz, cw, v.r, v.g, v.b, v.a, v.u, v.v, v.u1, v.v1, xform_outcode(cx, cy, cz, cw), v.fog_f};
}

inline uint32_t pack_rgba_f(float r, float g, float b, float a) {
    auto c8 = [](float f) -> uint32_t {
        if (f <= 0.0f) return 0u;
        if (f >= 1.0f) return 255u;
        return static_cast<uint32_t>(f * 255.0f);
    };
    return (c8(a) << 24) | (c8(r) << 16) | (c8(g) << 8) | c8(b);
}

void submit_xform_tri(XformVert a, XformVert b, XformVert c) {
    GlContext& g = ctx();
    // Trivial reject: all 3 vertices outside the same frustum plane.
    if ((a.outcode & b.outcode & c.outcode) != 0u) return;
    if (!g.color_mask_all && !g.depth_test && !g.stencil_test) return;
    if (g.depth_test && g.depth_func == GL_NEVER) return;
    if (g.cull_en && g.cull_mode == CullMode::kNone) return;

    const uint32_t tgem0 = unit_tex_gem(0u);
    const uint32_t tgem1 = unit_tex_gem(1u);
    const bool use_tex0 = (tgem0 != 0u);
    if (use_tex0 && g.tex_units[0].env_mode == GL_REPLACE) {
        a.r = a.g = a.b = a.a = 1.0f;
        b.r = b.g = b.b = b.a = 1.0f;
        c.r = c.g = c.b = c.a = 1.0f;
    } else if (g.shade_model == GL_FLAT) {
        a.r = c.r; a.g = c.g; a.b = c.b; a.a = c.a;
        b.r = c.r; b.g = c.g; b.b = c.b; b.a = c.a;
    }

    const CullMode cm = g.cull_en ? g.cull_mode : CullMode::kNone;
    const bool warp_ok = ((g.caps & abi::kDrmCapWarp1) != 0u) &&
                         g.poly_mode == GL_FILL && g.active_query == 0u &&
                         use_tex0 && tex_hw_ok(0u) &&
                         (tgem1 == 0u || (((g.caps & abi::kDrmCapDualTex) != 0u) && tex_hw_ok(1u)));

    // Fast trivial-accept float WARP path: zero clipping, zero 16.16 fixed-point round-trip!
    if (warp_ok && (a.outcode | b.outcode | c.outcode) == 0u) {
        const float hw = g.vp.width * 0.5f, hh = g.vp.height * 0.5f;
        const float vx = g.vp.x + hw, vy = g.vp.y + hh;
        const float zmin = g.vp.min_depth, zrng = g.vp.max_depth - g.vp.min_depth;
        constexpr float kZScale = 65535.0f / 65536.0f;

        const float iw0 = 1.0f / a.cw, iw1 = 1.0f / b.cw, iw2 = 1.0f / c.cw;
        const float sx0 = vx + a.cx * iw0 * hw, sy0 = vy - a.cy * iw0 * hh;
        const float sx1 = vx + b.cx * iw1 * hw, sy1 = vy - b.cy * iw1 * hh;
        const float sx2 = vx + c.cx * iw2 * hw, sy2 = vy - c.cy * iw2 * hh;
        if (cm != CullMode::kNone) {
            float cross = (sx1 - sx0) * (sy2 - sy0) - (sy1 - sy0) * (sx2 - sx0);
            if (!g.front_ccw) cross = -cross;
            if (cm == CullMode::kBack && cross >= 0.0f) return;
            if (cm == CullMode::kFront && cross <= 0.0f) return;
        }
        auto proj_z = [&](float cz, float iw) -> float {
            float zc = zmin + (cz * iw * 0.5f + 0.5f) * zrng;
            if (zc < 0.0f) zc = 0.0f;
            if (zc > 1.0f) zc = 1.0f;
            return zc * kZScale;
        };
        const bool is_dual = (tgem1 != 0u);
        if (g.tri_count > 0u) flush_tris();
        if (g.warp_tri_count > 0u &&
            (g.warp_batch_dual != is_dual || g.warp_tex0_gem != tgem0 ||
             g.warp_tex1_gem != tgem1 || g.warp_tri_count >= kMaxBatchTris)) {
            flush_tris();
        }
        g.warp_batch_dual = is_dual;
        g.warp_tex0_gem = tgem0;
        g.warp_tex1_gem = tgem1;
        abi::GpuWarpVtx2F* out = g.warp_batch + g.warp_tri_count * 3u;
        const uint32_t col0 = pack_rgba_f(a.r, a.g, a.b, a.a);
        const uint32_t col1 = pack_rgba_f(b.r, b.g, b.b, b.a);
        const uint32_t col2 = pack_rgba_f(c.r, c.g, c.b, c.a);
        const uint32_t sp0 = static_cast<uint32_t>(a.fog_f) << 24;
        const uint32_t sp1 = static_cast<uint32_t>(b.fog_f) << 24;
        const uint32_t sp2 = static_cast<uint32_t>(c.fog_f) << 24;
        out[0] = abi::GpuWarpVtx2F{sx0, sy0, proj_z(a.cz, iw0), iw0, col0, sp0, a.u0, a.v0, a.u1, a.v1};
        out[1] = abi::GpuWarpVtx2F{sx1, sy1, proj_z(b.cz, iw1), iw1, col1, sp1, b.u0, b.v0, b.u1, b.v1};
        out[2] = abi::GpuWarpVtx2F{sx2, sy2, proj_z(c.cz, iw2), iw2, col2, sp2, c.u0, c.v0, c.u1, c.v1};
        ++g.warp_tri_count;
        return;
    }

    if (g.warp_tri_count > 0u) flush_tris();

    const ClipVertex c0{a.cx, a.cy, a.cz, a.cw, a.r, a.g, a.b, a.a, a.u0, a.v0};
    const ClipVertex c1{b.cx, b.cy, b.cz, b.cw, b.r, b.g, b.b, b.a, b.u0, b.v0};
    const ClipVertex c2{c.cx, c.cy, c.cz, c.cw, c.r, c.g, c.b, c.a, c.u0, c.v0};

    ScreenTri out_tris[gpu::core::util::kMaxClippedTris]{};
    const size_t n = gpu::core::util::clip_and_project_tri(c0, c1, c2, g.vp, cm, out_tris, g.front_ccw);
    if (g.poly_mode == GL_FILL && n > 0u) {
        if (g.tri_count > 0u &&
            (g.batch_tex != use_tex0 || g.batch_tex_gem != tgem0 || g.batch_tex1_gem != tgem1 ||
             g.tri_count + n > kMaxBatchTris || (tgem1 != 0u && g.tri_count1 + n > kMaxBatchTris))) {
            flush_tris();
        }
        g.batch_tex1_gem = tgem1;
    }
    for (size_t i = 0; i < n; ++i) {
        if (g.poly_mode == GL_LINE) {
            emit_screen_line(out_tris[i].v[0], out_tris[i].v[1]);
            emit_screen_line(out_tris[i].v[1], out_tris[i].v[2]);
            emit_screen_line(out_tris[i].v[2], out_tris[i].v[0]);
        } else if (g.poly_mode == GL_POINT) {
            emit_screen_point(out_tris[i].v[0]);
            emit_screen_point(out_tris[i].v[1]);
            emit_screen_point(out_tris[i].v[2]);
        } else {
            push_screen_tri_raw(out_tris[i], use_tex0, tgem0);
        }
    }

    // GL 1.3 Multitexture Pass 1 (batched in tri_batch1 and flushed alongside pass 0)
    if (tgem1 != 0u && g.poly_mode == GL_FILL && n > 0u) {
        if ((a.outcode | b.outcode | c.outcode) == 0u && n == 1u && g.tri_count1 < kMaxBatchTris) {
            ScreenTri st = out_tris[0];
            st.v[0].rgb = 0xFFFFFFFFu; st.v[0].u16 = static_cast<int32_t>(a.u1 * 65536.0f); st.v[0].v16 = static_cast<int32_t>(a.v1 * 65536.0f);
            st.v[1].rgb = 0xFFFFFFFFu; st.v[1].u16 = static_cast<int32_t>(b.u1 * 65536.0f); st.v[1].v16 = static_cast<int32_t>(b.v1 * 65536.0f);
            st.v[2].rgb = 0xFFFFFFFFu; st.v[2].u16 = static_cast<int32_t>(c.u1 * 65536.0f); st.v[2].v16 = static_cast<int32_t>(c.v1 * 65536.0f);
            g.tri_batch1[g.tri_count1++] = st;
        } else {
            const ClipVertex m0{c0.x, c0.y, c0.z, c0.w, 1.0f, 1.0f, 1.0f, 1.0f, a.u1, a.v1};
            const ClipVertex m1{c1.x, c1.y, c1.z, c1.w, 1.0f, 1.0f, 1.0f, 1.0f, b.u1, b.v1};
            const ClipVertex m2{c2.x, c2.y, c2.z, c2.w, 1.0f, 1.0f, 1.0f, 1.0f, c.u1, c.v1};
            ScreenTri mt[gpu::core::util::kMaxClippedTris]{};
            const size_t mn = gpu::core::util::clip_and_project_tri(m0, m1, m2, g.vp, cm, mt, g.front_ccw);
            for (size_t i = 0; i < mn && g.tri_count1 < kMaxBatchTris; ++i) {
                g.tri_batch1[g.tri_count1++] = mt[i];
            }
        }
    }
}

void submit_model_line(const GlImmVert& a, const GlImmVert& b) {
    GlContext& g = ctx();
    const Mat4& mvp = get_mvp();
    const ClipVertex c0 = gpu::core::util::transform_vertex(mvp, a.x, a.y, a.z, a.r, a.g, a.b, a.u, a.v, a.a);
    const ClipVertex c1 = gpu::core::util::transform_vertex(mvp, b.x, b.y, b.z, b.r, b.g, b.b, b.u, b.v, b.a);
    if (c0.w <= 1e-4f || c1.w <= 1e-4f) return;
    ScreenTri tmp[gpu::core::util::kMaxClippedTris]{};
    if (gpu::core::util::clip_and_project_tri(c0, c1, c1, g.vp, CullMode::kNone, tmp) > 0u) {
        emit_screen_line(tmp[0].v[0], tmp[0].v[1]);
    }
}

void submit_model_point(const GlImmVert& a) {
    GlContext& g = ctx();
    const Mat4& mvp = get_mvp();
    const ClipVertex c0 = gpu::core::util::transform_vertex(mvp, a.x, a.y, a.z, a.r, a.g, a.b, a.u, a.v, a.a);
    if (c0.w <= 1e-4f || c0.z < 0.0f) return;
    ScreenTri tmp[gpu::core::util::kMaxClippedTris]{};
    if (gpu::core::util::clip_and_project_tri(c0, c0, c0, g.vp, CullMode::kNone, tmp) > 0u) {
        emit_screen_point(tmp[0].v[0]);
    }
}

const uint8_t* resolve_vbo_elem(const void* ptr, uint32_t vbo_id, size_t idx, size_t stride, size_t elem_bytes) {
    if (vbo_id != 0u) {
        if (vbo_id > kMaxGlBuffers) return nullptr;
        GlContext& g = ctx();
        const GlBuffer& bo = g.buffers[vbo_id - 1u];
        if (!bo.ptr) return nullptr;
        const size_t off = static_cast<size_t>(reinterpret_cast<uintptr_t>(ptr));
        if (off > bo.size || idx > (bo.size - off) / (stride ? stride : 1u)) return nullptr;
        const size_t pos = off + idx * stride;
        if (pos > bo.size || elem_bytes > bo.size - pos) return nullptr;
        return bo.ptr + pos;
    }
    if (!ptr) return nullptr;
    return reinterpret_cast<const uint8_t*>(ptr) + idx * stride;
}

GlImmVert fetch_va_vert(GLint idx) {
    if (idx < 0) return GlImmVert{};
    GlContext& g = ctx();
    const size_t uidx = static_cast<size_t>(idx);
    const size_t pos_comp_bytes = (g.va_pos_type == GL_SHORT) ? sizeof(int16_t)
                                : (g.va_pos_type == GL_INT)   ? sizeof(int32_t)
                                : (g.va_pos_type == GL_DOUBLE) ? sizeof(double) : sizeof(float);
    const size_t pos_sz = (g.va_pos_sz >= 2 && g.va_pos_sz <= 4) ? static_cast<size_t>(g.va_pos_sz) : 3u;
    const size_t ps = g.va_pos_stride ? static_cast<size_t>(g.va_pos_stride) : pos_sz * pos_comp_bytes;
    const uint8_t* pe = resolve_vbo_elem(g.va_pos_ptr, g.va_pos_vbo, uidx, ps, pos_sz * pos_comp_bytes);
    if (!pe) return GlImmVert{};
    float px = 0.0f, py = 0.0f, pz = 0.0f;
    if (g.va_pos_type == GL_SHORT) {
        const auto* pi = reinterpret_cast<const int16_t*>(pe);
        px = static_cast<float>(pi[0]); py = static_cast<float>(pi[1]);
        if (pos_sz >= 3u) pz = static_cast<float>(pi[2]);
    } else if (g.va_pos_type == GL_INT) {
        const auto* pi = reinterpret_cast<const int32_t*>(pe);
        px = static_cast<float>(pi[0]); py = static_cast<float>(pi[1]);
        if (pos_sz >= 3u) pz = static_cast<float>(pi[2]);
    } else if (g.va_pos_type == GL_DOUBLE) {
        const auto* pd = reinterpret_cast<const double*>(pe);
        px = static_cast<float>(pd[0]); py = static_cast<float>(pd[1]);
        if (pos_sz >= 3u) pz = static_cast<float>(pd[2]);
    } else {
        const auto* pf = reinterpret_cast<const float*>(pe);
        px = pf[0]; py = pf[1];
        if (pos_sz >= 3u) pz = pf[2];
    }

    float r = g.cur_r, gc = g.cur_g, b = g.cur_b, a = g.cur_a;
    float nx = g.cur_nx, ny = g.cur_ny, nz = g.cur_nz;

    if (g.va_col_en && (g.va_col_ptr || g.va_col_vbo != 0u)) {
        const size_t csz = (g.va_col_sz >= 3 && g.va_col_sz <= 4) ? static_cast<size_t>(g.va_col_sz) : 3u;
        const bool is_ub = (g.va_col_type == GL_UNSIGNED_BYTE);
        const size_t cbytes = csz * (is_ub ? 1u : sizeof(float));
        const size_t cs = g.va_col_stride ? static_cast<size_t>(g.va_col_stride) : cbytes;
        const uint8_t* ce = resolve_vbo_elem(g.va_col_ptr, g.va_col_vbo, uidx, cs, cbytes);
        if (ce) {
            if (is_ub) {
                r = static_cast<float>(ce[0]) / 255.0f;
                gc = static_cast<float>(ce[1]) / 255.0f;
                b = static_cast<float>(ce[2]) / 255.0f;
                if (csz >= 4u) a = static_cast<float>(ce[3]) / 255.0f;
            } else {
                const auto* cf = reinterpret_cast<const float*>(ce);
                r = cf[0]; gc = cf[1]; b = cf[2];
                if (csz >= 4u) a = cf[3];
            }
        }
    }
    if (g.va_norm_en && (g.va_norm_ptr || g.va_norm_vbo != 0u)) {
        const size_t ns = g.va_norm_stride ? static_cast<size_t>(g.va_norm_stride) : 3u * sizeof(float);
        const uint8_t* ne = resolve_vbo_elem(g.va_norm_ptr, g.va_norm_vbo, uidx, ns, 3u * sizeof(float));
        if (ne) {
            const auto* nf = reinterpret_cast<const float*>(ne);
            nx = nf[0]; ny = nf[1]; nz = nf[2];
        }
    }
    float u0 = g.tex_units[0].cur_u, v0 = g.tex_units[0].cur_v;
    float u1 = g.tex_units[1].cur_u, v1 = g.tex_units[1].cur_v;
    if (g.tex_units[0].va_uv_en && (g.tex_units[0].va_uv_ptr || g.tex_units[0].va_uv_vbo != 0u)) {
        const size_t usz = (g.tex_units[0].va_uv_sz >= 1 && g.tex_units[0].va_uv_sz <= 4)
                         ? static_cast<size_t>(g.tex_units[0].va_uv_sz) : 2u;
        const size_t us = g.tex_units[0].va_uv_stride ? static_cast<size_t>(g.tex_units[0].va_uv_stride) : usz * sizeof(float);
        const uint8_t* ue = resolve_vbo_elem(g.tex_units[0].va_uv_ptr, g.tex_units[0].va_uv_vbo, uidx, us, usz * sizeof(float));
        if (ue) {
            const auto* uf = reinterpret_cast<const float*>(ue);
            u0 = uf[0]; if (usz >= 2u) v0 = uf[1];
        }
    }
    if (g.tex_units[1].va_uv_en && (g.tex_units[1].va_uv_ptr || g.tex_units[1].va_uv_vbo != 0u)) {
        const size_t usz = (g.tex_units[1].va_uv_sz >= 1 && g.tex_units[1].va_uv_sz <= 4)
                         ? static_cast<size_t>(g.tex_units[1].va_uv_sz) : 2u;
        const size_t us = g.tex_units[1].va_uv_stride ? static_cast<size_t>(g.tex_units[1].va_uv_stride) : usz * sizeof(float);
        const uint8_t* ue = resolve_vbo_elem(g.tex_units[1].va_uv_ptr, g.tex_units[1].va_uv_vbo, uidx, us, usz * sizeof(float));
        if (ue) {
            const auto* uf = reinterpret_cast<const float*>(ue);
            u1 = uf[0]; if (usz >= 2u) v1 = uf[1];
        }
    }
    return shade_vertex(px, py, pz, r, gc, b, a, nx, ny, nz, u0, v0, u1, v1);
}

bool str_contains(const char* hay, const char* needle) {
    if (!hay || !needle) return false;
    for (size_t i = 0u; hay[i] != '\0'; ++i) {
        size_t j = 0u;
        while (needle[j] != '\0' && hay[i + j] == needle[j]) ++j;
        if (needle[j] == '\0') return true;
    }
    return false;
}

inline uint16_t argb8888_to_tex16(uint32_t px, uint8_t fmt) {
    const uint32_t a = (px >> 24) & 0xFFu, r = (px >> 16) & 0xFFu,
                   g = (px >> 8) & 0xFFu, b = px & 0xFFu;
    if (fmt == 1u) { // RGB565
        return static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }
    if (fmt == 2u) { // ARGB4444
        return static_cast<uint16_t>(((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4));
    }
    // ARGB1555
    return static_cast<uint16_t>(((a >= 128u ? 1u : 0u) << 15) | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
}

void upload_tex_subrect(uint32_t gem_handle, uint32_t level, uint8_t tex_fmt,
                        uint32_t xoff, uint32_t yoff,
                        uint32_t w, uint32_t h, GLenum format, GLenum type, const void* pixels) {
    flush_cs();
    const auto* src8 = reinterpret_cast<const uint8_t*>(pixels);
    const auto* src16 = reinterpret_cast<const uint16_t*>(pixels);
    const auto* src32 = reinterpret_cast<const uint32_t*>(pixels);
    const bool is16 = (tex_fmt != 0u);
    const uint32_t max_px = is16 ? static_cast<uint32_t>((kGlCsBytes / 4u - 7u) * 2u)
                                 : static_cast<uint32_t>(kGlCsBytes / 4u - 7u);
    const uint32_t tile_w = (w <= max_px) ? w : max_px;
    const uint32_t max_rows = (tile_w > 0u) ? (max_px / tile_w) : 1u;
    const uint32_t strip_rows = (max_rows > 0u) ? max_rows : 1u;
    uint8_t* tcs = cs_buf();
    for (uint32_t y = 0; y < h; y += strip_rows) {
        const uint32_t rh = (y + strip_rows <= h) ? strip_rows : (h - y);
        for (uint32_t x = 0; x < w; x += tile_w) {
            const uint32_t rw = (x + tile_w <= w) ? tile_w : (w - x);
            const uint32_t count = rw * rh;
            if (count == 0u || count > max_px) continue;
            auto fetch_argb = [&](uint32_t rrow, uint32_t rcol) -> uint32_t {
                const size_t pidx = static_cast<size_t>(y + rrow) * w + (x + rcol);
                if (type == GL_UNSIGNED_SHORT_5_6_5) {
                    const uint16_t v = src16[pidx];
                    const uint32_t r = ((v >> 11) & 0x1Fu) * 255u / 31u;
                    const uint32_t gg = ((v >> 5) & 0x3Fu) * 255u / 63u;
                    const uint32_t b = (v & 0x1Fu) * 255u / 31u;
                    return 0xFF000000u | (r << 16) | (gg << 8) | b;
                }
                if (type == GL_UNSIGNED_SHORT_4_4_4_4) {
                    const uint16_t v = src16[pidx];
                    const uint32_t r = ((v >> 12) & 0xFu) * 17u, gg = ((v >> 8) & 0xFu) * 17u,
                                   b = ((v >> 4) & 0xFu) * 17u, a = (v & 0xFu) * 17u;
                    return (a << 24) | (r << 16) | (gg << 8) | b;
                }
                if (type == GL_UNSIGNED_SHORT_5_5_5_1) {
                    const uint16_t v = src16[pidx];
                    const uint32_t r = ((v >> 11) & 0x1Fu) * 255u / 31u, gg = ((v >> 6) & 0x1Fu) * 255u / 31u,
                                   b = ((v >> 1) & 0x1Fu) * 255u / 31u, a = (v & 1u) ? 255u : 0u;
                    return (a << 24) | (r << 16) | (gg << 8) | b;
                }
                if (format == GL_LUMINANCE || format == GL_RED) {
                    const uint32_t l = src8[pidx];
                    return 0xFF000000u | (l << 16) | (l << 8) | l;
                }
                if (format == GL_ALPHA) {
                    const uint32_t a = src8[pidx];
                    return (a << 24) | 0x00FFFFFFu;
                }
                if (format == GL_INTENSITY) {
                    const uint32_t l = src8[pidx];
                    return (l << 24) | (l << 16) | (l << 8) | l;
                }
                if (format == GL_LUMINANCE_ALPHA) {
                    const uint32_t l = src8[pidx * 2u], a = src8[pidx * 2u + 1u];
                    return (a << 24) | (l << 16) | (l << 8) | l;
                }
                if (format == GL_RGB || format == GL_BGR) {
                    const size_t idx = pidx * 3u;
                    const uint32_t c0 = src8[idx], c1 = src8[idx + 1u], c2 = src8[idx + 2u];
                    return (format == GL_BGR) ? (0xFF000000u | (c2 << 16) | (c1 << 8) | c0)
                                              : (0xFF000000u | (c0 << 16) | (c1 << 8) | c2);
                }
                uint32_t px = src32[pidx];
                if (format == GL_RGBA) {
                    const uint32_t r = px & 0xFFu, gg = (px >> 8) & 0xFFu,
                                   b = (px >> 16) & 0xFFu, a = (px >> 24) & 0xFFu;
                    px = (a << 24) | (r << 16) | (gg << 8) | b;
                }
                return px;
            };
            if (is16) {
                const uint32_t pwords = (count + 1u) / 2u;
                abi::wr_le32(tcs + 0u,  abi::gpu_cmd_hdr(abi::GpuCmdOp::kTexUpload16, static_cast<uint16_t>(7u + pwords)));
                abi::wr_le32(tcs + 4u,  gem_handle);
                abi::wr_le32(tcs + 8u,  level);
                abi::wr_le32(tcs + 12u, xoff + x);
                abi::wr_le32(tcs + 16u, yoff + y);
                abi::wr_le32(tcs + 20u, rw);
                abi::wr_le32(tcs + 24u, rh);
                auto* dst16 = reinterpret_cast<uint16_t*>(tcs + 28u);
                for (uint32_t rrow = 0u; rrow < rh; ++rrow) {
                    for (uint32_t rcol = 0u; rcol < rw; ++rcol) {
                        dst16[rrow * rw + rcol] = argb8888_to_tex16(fetch_argb(rrow, rcol), tex_fmt);
                    }
                }
                if ((count & 1u) != 0u) dst16[count] = 0u;
                drm_submit_cs(tcs, (7u + pwords) * 4u);
            } else {
                uint8_t* dst32 = nullptr;
                uint32_t hdr_words = 0u;
                if (level > 0u) {
                    abi::wr_le32(tcs + 0u,  abi::gpu_cmd_hdr(abi::GpuCmdOp::kTexUploadLevel, static_cast<uint16_t>(7u + count)));
                    abi::wr_le32(tcs + 4u,  gem_handle);
                    abi::wr_le32(tcs + 8u,  level);
                    abi::wr_le32(tcs + 12u, xoff + x);
                    abi::wr_le32(tcs + 16u, yoff + y);
                    abi::wr_le32(tcs + 20u, rw);
                    abi::wr_le32(tcs + 24u, rh);
                    dst32 = tcs + 28u;
                    hdr_words = 7u;
                } else {
                    abi::wr_le32(tcs + 0u,  abi::gpu_cmd_hdr(abi::GpuCmdOp::kTexUpload, static_cast<uint16_t>(6u + count)));
                    abi::wr_le32(tcs + 4u,  gem_handle);
                    abi::wr_le32(tcs + 8u,  xoff + x);
                    abi::wr_le32(tcs + 12u, yoff + y);
                    abi::wr_le32(tcs + 16u, rw);
                    abi::wr_le32(tcs + 20u, rh);
                    dst32 = tcs + 24u;
                    hdr_words = 6u;
                }
                if (type == GL_UNSIGNED_BYTE && format == GL_RGBA) {
                    for (uint32_t rrow = 0u; rrow < rh; ++rrow) {
                        const uint8_t* srow = src8 + (static_cast<size_t>(y + rrow) * w + x) * 4u;
                        uint8_t* drow = dst32 + static_cast<size_t>(rrow) * rw * 4u;
                        for (uint32_t rcol = 0u; rcol < rw; ++rcol) {
                            const uint32_t r  = srow[rcol * 4u + 0u];
                            const uint32_t gg = srow[rcol * 4u + 1u];
                            const uint32_t b  = srow[rcol * 4u + 2u];
                            const uint32_t a  = srow[rcol * 4u + 3u];
                            abi::wr_le32(drow + rcol * 4u, (a << 24) | (r << 16) | (gg << 8) | b);
                        }
                    }
                } else if (type == GL_UNSIGNED_BYTE && format == GL_RGB) {
                    for (uint32_t rrow = 0u; rrow < rh; ++rrow) {
                        const uint8_t* srow = src8 + (static_cast<size_t>(y + rrow) * w + x) * 3u;
                        uint8_t* drow = dst32 + static_cast<size_t>(rrow) * rw * 4u;
                        for (uint32_t rcol = 0u; rcol < rw; ++rcol) {
                            const uint32_t r  = srow[rcol * 3u + 0u];
                            const uint32_t gg = srow[rcol * 3u + 1u];
                            const uint32_t b  = srow[rcol * 3u + 2u];
                            abi::wr_le32(drow + rcol * 4u, 0xFF000000u | (r << 16) | (gg << 8) | b);
                        }
                    }
                } else {
                    for (uint32_t rrow = 0u; rrow < rh; ++rrow) {
                        for (uint32_t rcol = 0u; rcol < rw; ++rcol) {
                            abi::wr_le32(dst32 + (rrow * rw + rcol) * 4u, fetch_argb(rrow, rcol));
                        }
                    }
                }
                drm_submit_cs(tcs, (hdr_words + count) * 4u);
            }
        }
    }
}

} // namespace

bool glCreateContext() {
    for (size_t i = 0u; i < sizeof(GlContext); ++i) g_gl_storage[i] = 0u;
    g_vbo_arena_used = 0u;
    for (size_t i = 0u; i < kMaxDisplayLists; ++i) g_dlists[i].allocated = false;

    GlContext& g = ctx();
    g.drm_fd = -1; g.shm_id = -1;
    g.bo[0] = g.bo[1] = abi::kDrmHandleScanout;
    g.clear_z16 = 0xFFFFu;
    g.depth_write = true;
    g.front_ccw = true;
    g.color_mask_all = true;
    g.cull_mode = CullMode::kBack;
    g.depth_func = GL_LESS;
    g.alpha_func = GL_ALWAYS;
    g.shade_model = GL_SMOOTH;
    g.poly_mode = GL_FILL;
    g.blend_eq = GL_FUNC_ADD;
    g.color_ctrl = GL_SINGLE_COLOR;
    g.point_size = 1.0f; g.line_width = 1.0f; g.sample_cov_val = 1.0f;
    g.mat_mode = GL_MODELVIEW;
    g.state_dirty = true;
    g.mvp_dirty = true;
    g.next_gpu_shader_id = 1u;
    g.cur_r = g.cur_g = g.cur_b = g.cur_a = 1.0f;
    g.cur_nz = 1.0f;
    g.va_pos_sz = 3; g.va_col_sz = 3;
    for (size_t u = 0u; u < kMaxTexUnits; ++u) {
        g.tex_units[u].env_mode = GL_MODULATE;
        g.tex_units[u].combine_rgb = GL_MODULATE;
        g.tex_units[u].combine_alpha = GL_MODULATE;
        g.tex_units[u].rgb_scale = 1.0f;
        g.tex_units[u].tex_stack[0] = Mat4::identity();
        g.tex_units[u].va_uv_sz = 2;
    }

    // Default GL 1.1 lighting, material, and fog state
    g.light_model_amb[0] = g.light_model_amb[1] = g.light_model_amb[2] = 0.2f; g.light_model_amb[3] = 1.0f;
    g.mat.amb[0] = g.mat.amb[1] = g.mat.amb[2] = 0.2f; g.mat.amb[3] = 1.0f;
    g.mat.diff[0] = g.mat.diff[1] = g.mat.diff[2] = 0.8f; g.mat.diff[3] = 1.0f;
    g.lights[0].pos[2] = 1.0f;
    g.lights[0].diff[0] = g.lights[0].diff[1] = g.lights[0].diff[2] = g.lights[0].diff[3] = 1.0f;
    g.lights[0].spec[0] = g.lights[0].spec[1] = g.lights[0].spec[2] = g.lights[0].spec[3] = 1.0f;
    g.fog_mode = GL_EXP; g.fog_density = 1.0f; g.fog_start = 0.0f; g.fog_end = 1.0f;
    g.stencil_func = GL_ALWAYS; g.stencil_sfail = GL_KEEP; g.stencil_zfail = GL_KEEP; g.stencil_zpass = GL_KEEP;
    g.stencil_ref = 0u; g.stencil_mask = 0xFFu; g.stencil_writemask = 0xFFu; g.clear_stencil = 0u;
    g.clear_z24 = 0x00FFFFFFu;

    usr::ring_init(g.ring);
    const int32_t shm_id = usr::ring_call(g.ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, static_cast<uint32_t>(kGlShmBytes), 0, 1));
    if (shm_id <= 0 ||
        usr::ring_call(g.ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(shm_id),
                                             gl_shm_va(), static_cast<uint32_t>(kGlShmBytes), 0, 2)) != 0) {
        return false;
    }
    g.shm_id = shm_id;
    g.shm_buf = reinterpret_cast<char*>(gl_shm_va());

    int32_t fd = usr::p9_open(g.ring, "/dev/dri/card0", abi::kOpenRead | abi::kOpenWrite);
    while (fd == abi::kErrAgain) fd = usr::p9_open(g.ring, "/dev/dri/card0", abi::kOpenRead | abi::kOpenWrite);
    if (fd < 0) return false;
    g.drm_fd = fd;

    abi::DrmReq q{};
    q.op = static_cast<uint32_t>(abi::DrmOp::kGetResources);
    abi::DrmResp res{};
    if (!drm_call(q, &res)) return false;

    g.width  = res.width;
    g.height = res.height;
    g.caps   = res.caps;
    for (size_t i = 0; i < sizeof(g.driver); ++i) g.driver[i] = res.driver[i];
    g.vp = ViewportState{0.0f, 0.0f, static_cast<float>(res.width), static_cast<float>(res.height), 0.0f, 1.0f};
    g.mv_stack[0]   = Mat4::identity();
    g.proj_stack[0] = Mat4::identity();

    abi::DrmReq gc{};
    gc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
    gc.width = res.width; gc.height = res.height; gc.bpp = 32u;
    if ((g.caps & abi::kDrmCap3dAccel) != 0u) {
        gc.flags = abi::kGemFlagScanout | abi::kGemFlagVram;
        abi::DrmResp r0{};
        if (drm_call(gc, &r0) && r0.handle != 0u) {
            g.bo[0] = r0.handle;
            g.bo[1] = r0.handle;
            gc.flags = abi::kGemFlagVram;
            abi::DrmResp r1{};
            if (drm_call(gc, &r1) && r1.handle != 0u) {
                g.bo[1] = r1.handle;
                g.double_buf = true;
            }
        }
    } else {
        // Software rasterizer: render into an offscreen cached-RAM backbuffer
        // instead of directly into uncacheable MMIO scanout, then blit on kPresent.
        gc.flags = abi::kGemFlagVram;
        abi::DrmResp r0{};
        if (drm_call(gc, &r0) && r0.handle != 0u) {
            g.bo[0] = r0.handle;
            g.bo[1] = r0.handle;
            g.double_buf = false;
        }
    }
    abi::DrmReq zgc{};
    zgc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
    zgc.flags = abi::kGemFlagVram | abi::kGemFlagDepth;
    zgc.width = res.width; zgc.height = res.height; zgc.bpp = 16u;
    abi::DrmResp zr{};
    if (drm_call(zgc, &zr) && zr.handle != 0u) g.z_bo = zr.handle;

    g.cur_buf = g.double_buf ? 1u : 0u;
    g.ready = true;
    return true;
}

void glDestroyContext() {
    GlContext& g = ctx();
    if (!g.ready) return;
    flush_tris();
    flush_cs();

    abi::DrmReq pf{};
    pf.op = static_cast<uint32_t>(abi::DrmOp::kPageFlip);
    pf.handle = abi::kDrmHandleScanout;
    abi::DrmResp pfr{};
    drm_call(pf, &pfr);

    auto close_bo = [](uint32_t h) {
        if (h == 0u || h == abi::kDrmHandleScanout) return;
        abi::DrmReq cl{};
        cl.op = static_cast<uint32_t>(abi::DrmOp::kGemClose);
        cl.handle = h;
        abi::DrmResp clr{};
        drm_call(cl, &clr);
    };
    for (size_t i = 0; i < kMaxGlTextures; ++i) close_bo(g.textures[i].gem_handle);
    close_bo(g.z_bo);
    if (g.double_buf) close_bo(g.bo[1]);
    close_bo(g.bo[0]);

    usr::ring_call(g.ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(g.drm_fd), 0, 0, 0, 20));
    g.ready = false;
}

void glSwapBuffers(bool vsync) {
    GlContext& g = ctx();
    if (!g.ready) return;
    flush_tris();
    cs_reserve(28u);
    cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::kPresent, 7u));
    cs_push(g.bo[g.cur_buf]);
    cs_push(0u); cs_push(0u); cs_push(0u); cs_push(0u);
    cs_push(vsync ? abi::kPageFlipFlagVsync : 0u);
    flush_cs();
    if (g.double_buf) g.cur_buf ^= 1u;
}

const char* glGetDriverName()   { return ctx().driver; }
uint32_t    glGetWidth()        { return ctx().width; }
uint32_t    glGetHeight()       { return ctx().height; }
bool        glHasHw3d()         { return (ctx().caps & abi::kDrmCap3dAccel) != 0u; }
bool        glHasDoubleBuffer() { return ctx().double_buf; }
bool        glHasDepthBuffer()  { return ctx().z_bo != 0u; }

void glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (width < 0 || height < 0) { set_err(GL_INVALID_VALUE); return; }
    flush_tris();
    GlContext& g = ctx();
    g.vp.x = static_cast<float>(x);
    g.vp.y = static_cast<float>(static_cast<int32_t>(active_fb_height(g)) - (y + height));
    g.vp.width = static_cast<float>(width);
    g.vp.height = static_cast<float>(height);
}

void glDepthRange(GLclampd znear, GLclampd zfar) {
    flush_tris();
    ctx().vp.min_depth = clamp01(static_cast<float>(znear));
    ctx().vp.max_depth = clamp01(static_cast<float>(zfar));
}

void glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (width < 0 || height < 0) { set_err(GL_INVALID_VALUE); return; }
    flush_tris();
    GlContext& g = ctx();
    g.sc_x = x > 0 ? static_cast<uint32_t>(x) : 0u;
    const int32_t top_y = static_cast<int32_t>(g.height) - (y + height);
    g.sc_y = top_y > 0 ? static_cast<uint32_t>(top_y) : 0u;
    g.sc_w = static_cast<uint32_t>(width);
    g.sc_h = static_cast<uint32_t>(height);
    g.scissor_dirty = true;
}

void glBlendFunc(GLenum sfactor, GLenum dfactor) {
    glBlendFuncSeparate(sfactor, dfactor, sfactor, dfactor);
}

void glBlendFuncSeparate(GLenum sfactorRGB, GLenum dfactorRGB, GLenum sfactorAlpha, GLenum dfactorAlpha) {
    flush_tris();
    GlContext& g = ctx();
    g.blend_src_rgb = sfactorRGB;
    g.blend_dst_rgb = dfactorRGB;
    g.blend_src_a   = sfactorAlpha;
    g.blend_dst_a   = dfactorAlpha;
    g.blend_add     = (sfactorRGB == GL_ONE && dfactorRGB == GL_ONE);
    g.blend_mul2x   = (sfactorRGB == GL_DST_COLOR && dfactorRGB == GL_SRC_COLOR);
    g.blend_mul     = (g.blend_mul2x ||
                       (sfactorRGB == GL_DST_COLOR && dfactorRGB == GL_ZERO) ||
                       (sfactorRGB == GL_ZERO && dfactorRGB == GL_SRC_COLOR));
    g.blend_srccol  = (sfactorRGB == GL_ONE_MINUS_DST_COLOR || dfactorRGB == GL_ONE_MINUS_SRC_COLOR);
    g.blend_dsta    = (sfactorRGB == GL_DST_ALPHA || dfactorRGB == GL_ONE_MINUS_DST_ALPHA);
    g.state_dirty   = true;
}

void glBlendColor(GLclampf r, GLclampf g_c, GLclampf b, GLclampf a) {
    ctx().blend_color[0] = clamp01(r); ctx().blend_color[1] = clamp01(g_c);
    ctx().blend_color[2] = clamp01(b); ctx().blend_color[3] = clamp01(a);
}

void glBlendEquation(GLenum mode) {
    ctx().blend_eq = mode;
}

void glSampleCoverage(GLclampf value, GLboolean invert) {
    ctx().sample_cov_val = clamp01(value);
    ctx().sample_cov_inv = (invert != GL_FALSE);
}

void glAlphaFunc(GLenum func, GLclampf ref) {
    GlContext& g = ctx();
    const float r = clamp01(ref);
    if (g.alpha_func == func && g.alpha_ref == r) return;
    flush_tris();
    g.alpha_func = func;
    g.alpha_ref = r;
    g.alpha_dirty = true;
    g.state_dirty = true;
}

void glDepthFunc(GLenum func) {
    GlContext& g = ctx();
    if (g.depth_func == func) return;
    flush_tris();
    g.depth_func = func;
    g.state_dirty = true;
}

void glClearColor(GLclampf r, GLclampf g_c, GLclampf b, GLclampf /*a*/) {
    ctx().clear_rgb = (static_cast<uint32_t>(clamp_u8(r)) << 16) |
                      (static_cast<uint32_t>(clamp_u8(g_c)) << 8) |
                      static_cast<uint32_t>(clamp_u8(b));
}

void glClearDepth(GLclampd depth) {
    const float d = clamp01(static_cast<float>(depth));
    ctx().clear_z16 = static_cast<uint16_t>(d * 65535.0f);
    ctx().clear_z24 = static_cast<uint32_t>(d * 16777215.0f) & 0x00FFFFFFu;
}

static void ensure_z24s8() {
    GlContext& g = ctx();
    if (g.z_is_24s8 || !g.ready || (g.caps & abi::kDrmCapStencil) == 0u) return;
    flush_tris();
    flush_cs();
    abi::DrmReq zgc{};
    zgc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
    zgc.flags = abi::kGemFlagVram | abi::kGemFlagDepth24S8;
    zgc.width = g.width; zgc.height = g.height; zgc.bpp = 32u;
    abi::DrmResp zr{};
    if (drm_call(zgc, &zr) && zr.handle != 0u) {
        if (g.z_bo != 0u) {
            abi::DrmReq cl{};
            cl.op = static_cast<uint32_t>(abi::DrmOp::kGemClose);
            cl.handle = g.z_bo;
            abi::DrmResp clr{};
            drm_call(cl, &clr);
        }
        g.z_bo = zr.handle;
        g.z_is_24s8 = true;
        g.state_dirty = true;
        g.stencil_dirty = true;
        cs_reserve(16u);
        const uint32_t z24_s8 = (static_cast<uint32_t>(g.clear_stencil) << 24) | (g.clear_z24 & 0x00FFFFFFu);
        cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dClearDepthStencil, 4u));
        cs_push(g.z_bo);
        cs_push(z24_s8);
        cs_push(3u);
    }
}

void glClearStencil(GLint s) {
    ctx().clear_stencil = static_cast<uint8_t>(s & 0xFF);
}

void glStencilFunc(GLenum func, GLint ref, GLuint mask) {
    flush_tris();
    ensure_z24s8();
    GlContext& g = ctx();
    g.stencil_func = func;
    g.stencil_ref  = static_cast<uint8_t>(ref < 0 ? 0 : (ref > 255 ? 255 : ref));
    g.stencil_mask = static_cast<uint8_t>(mask & 0xFFu);
    g.stencil_dirty = true;
}

void glStencilOp(GLenum sfail, GLenum dpfail, GLenum dppass) {
    flush_tris();
    ensure_z24s8();
    GlContext& g = ctx();
    g.stencil_sfail = sfail;
    g.stencil_zfail = dpfail;
    g.stencil_zpass = dppass;
    g.stencil_dirty = true;
}

void glStencilMask(GLuint mask) {
    flush_tris();
    ensure_z24s8();
    GlContext& g = ctx();
    g.stencil_writemask = static_cast<uint8_t>(mask & 0xFFu);
    g.stencil_dirty = true;
}

void glClear(GLbitfield mask) {
    GlContext& g = ctx();
    if (!g.ready) return;
    flush_tris();
    if ((mask & GL_STENCIL_BUFFER_BIT) != 0u) ensure_z24s8();
    if ((mask & GL_COLOR_BUFFER_BIT) != 0u) {
        cs_reserve(12u);
        cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dClear, 3u));
        cs_push(active_color_bo(g));
        cs_push(g.clear_rgb);
    }
    const bool clr_d = (mask & GL_DEPTH_BUFFER_BIT) != 0u;
    const bool clr_s = (mask & GL_STENCIL_BUFFER_BIT) != 0u;
    if ((clr_d || clr_s) && g.z_bo != 0u) {
        if (g.z_is_24s8) {
            cs_reserve(16u);
            const uint32_t z24_s8 = (static_cast<uint32_t>(g.clear_stencil) << 24) | (g.clear_z24 & 0x00FFFFFFu);
            const uint32_t cmask  = (clr_d ? 1u : 0u) | (clr_s ? 2u : 0u);
            cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dClearDepthStencil, 4u));
            cs_push(g.z_bo);
            cs_push(z24_s8);
            cs_push(cmask);
        } else if (clr_d) {
            cs_reserve(12u);
            cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dClearDepth, 3u));
            cs_push(g.z_bo);
            cs_push(static_cast<uint32_t>(g.clear_z16));
        }
    }
}

static void set_gl_cap(GLenum cap, bool en) {
    GlContext& g = ctx();
    auto apply = [&](bool& field, bool mark_state, bool mark_fog = false) {
        if (field == en) return;
        flush_tris();
        field = en;
        if (mark_state) g.state_dirty = true;
        if (mark_fog) g.fog_dirty = true;
    };
    if (cap == GL_DEPTH_TEST)                 apply(g.depth_test, true);
    else if (cap == GL_STENCIL_TEST) {
        if (en) ensure_z24s8();
        if (g.stencil_test == en) return;
        flush_tris();
        g.stencil_test = en;
        g.state_dirty = true;
        if (en) g.stencil_dirty = true;
    }
    else if (cap == GL_TEXTURE_2D)            apply(g.tex_units[g.active_tex_unit].tex_2d, true);
    else if (cap == GL_CULL_FACE)             apply(g.cull_en, false);
    else if (cap == GL_BLEND)                 apply(g.blend_en, true);
    else if (cap == GL_SCISSOR_TEST)          apply(g.scissor_en, true);
    else if (cap == GL_COLOR_SUM)             apply(g.color_sum_en, true);
    else if (cap == GL_ALPHA_TEST)            apply(g.alpha_test, true);
    else if (cap == GL_LIGHTING)              apply(g.lighting_en, false);
    else if (cap == GL_COLOR_MATERIAL)        apply(g.color_mat_en, false);
    else if (cap == GL_NORMALIZE)             apply(g.normalize_en, false);
    else if (cap == GL_RESCALE_NORMAL)        apply(g.rescale_norm_en, false);
    else if (cap == GL_FOG)                   apply(g.fog_en, false, true);
    else if (cap == GL_MULTISAMPLE)           apply(g.multisample_en, false);
    else if (cap == GL_SAMPLE_ALPHA_TO_COVERAGE) apply(g.sample_cov_en, false);
    else if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + kMaxGlLights) {
        apply(g.lights[cap - GL_LIGHT0].enabled, false);
    }
}

void glEnable(GLenum cap) {
    if (dl_record(DlOp{DlOpKind::kEnable, cap, {}})) return;
    set_gl_cap(cap, true);
}

void glDisable(GLenum cap) {
    if (dl_record(DlOp{DlOpKind::kDisable, cap, {}})) return;
    set_gl_cap(cap, false);
}

GLboolean glIsEnabled(GLenum cap) {
    const GlContext& g = ctx();
    if (cap == GL_DEPTH_TEST)                 return g.depth_test ? GL_TRUE : GL_FALSE;
    if (cap == GL_STENCIL_TEST)               return g.stencil_test ? GL_TRUE : GL_FALSE;
    if (cap == GL_TEXTURE_2D)                 return g.tex_units[g.active_tex_unit].tex_2d ? GL_TRUE : GL_FALSE;
    if (cap == GL_CULL_FACE)                  return g.cull_en ? GL_TRUE : GL_FALSE;
    if (cap == GL_BLEND)                      return g.blend_en ? GL_TRUE : GL_FALSE;
    if (cap == GL_SCISSOR_TEST)               return g.scissor_en ? GL_TRUE : GL_FALSE;
    if (cap == GL_ALPHA_TEST)                 return g.alpha_test ? GL_TRUE : GL_FALSE;
    if (cap == GL_LIGHTING)                   return g.lighting_en ? GL_TRUE : GL_FALSE;
    if (cap == GL_COLOR_MATERIAL)             return g.color_mat_en ? GL_TRUE : GL_FALSE;
    if (cap == GL_NORMALIZE)                  return g.normalize_en ? GL_TRUE : GL_FALSE;
    if (cap == GL_RESCALE_NORMAL)             return g.rescale_norm_en ? GL_TRUE : GL_FALSE;
    if (cap == GL_FOG)                        return g.fog_en ? GL_TRUE : GL_FALSE;
    if (cap == GL_MULTISAMPLE)                return g.multisample_en ? GL_TRUE : GL_FALSE;
    if (cap == GL_SAMPLE_ALPHA_TO_COVERAGE)   return g.sample_cov_en ? GL_TRUE : GL_FALSE;
    if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + kMaxGlLights) return g.lights[cap - GL_LIGHT0].enabled ? GL_TRUE : GL_FALSE;
    return GL_FALSE;
}

void glFrontFace(GLenum mode) {
    if (mode != GL_CW && mode != GL_CCW) { set_err(GL_INVALID_ENUM); return; }
    ctx().front_ccw = (mode == GL_CCW);
}

void glCullFace(GLenum mode) {
    if (mode == GL_FRONT) ctx().cull_mode = CullMode::kFront;
    else if (mode == GL_BACK) ctx().cull_mode = CullMode::kBack;
    else if (mode == GL_FRONT_AND_BACK) ctx().cull_mode = CullMode::kNone;
    else set_err(GL_INVALID_ENUM);
}

void glDepthMask(GLboolean flag) {
    GlContext& g = ctx();
    const bool dw = (flag != GL_FALSE);
    if (g.depth_write == dw) return;
    flush_tris();
    g.depth_write = dw;
    g.state_dirty = true;
}

void glColorMask(GLboolean r, GLboolean g_c, GLboolean b, GLboolean a) {
    GlContext& g = ctx();
    const bool en = (r || g_c || b || a);
    if (g.color_mask_all == en) return;
    flush_tris();
    g.color_mask_all = en;
    g.state_dirty = true;
}

void glShadeModel(GLenum mode) {
    if (dl_record(DlOp{DlOpKind::kShadeModel, mode, {}})) return;
    if (mode != GL_FLAT && mode != GL_SMOOTH) { set_err(GL_INVALID_ENUM); return; }
    ctx().shade_model = mode;
}

void glPolygonMode(GLenum /*face*/, GLenum mode) {
    if (mode != GL_POINT && mode != GL_LINE && mode != GL_FILL) { set_err(GL_INVALID_ENUM); return; }
    ctx().poly_mode = mode;
}

void glPointSize(GLfloat size) {
    if (size <= 0.0f) { set_err(GL_INVALID_VALUE); return; }
    ctx().point_size = size;
}

void glLineWidth(GLfloat width) {
    if (width <= 0.0f) { set_err(GL_INVALID_VALUE); return; }
    ctx().line_width = width;
}

void glHint(GLenum /*target*/, GLenum /*mode*/) {}
void glPixelStorei(GLenum /*pname*/, GLint /*param*/) {}

void glFlush()  { flush_tris(); flush_cs(); }
void glFinish() { flush_tris(); flush_cs(); }

GLenum glGetError() {
    const GLenum e = ctx().last_error;
    ctx().last_error = GL_NO_ERROR;
    return e;
}

const GLubyte* glGetString(GLenum name) {
    if (name == GL_VENDOR)     return reinterpret_cast<const GLubyte*>("krnl");
    if (name == GL_RENDERER)   return reinterpret_cast<const GLubyte*>(ctx().driver[0] ? ctx().driver : "krnl-sw");
    if (name == GL_VERSION)    return reinterpret_cast<const GLubyte*>("1.5 krnl-gl");
    if (name == GL_EXTENSIONS) {
        return reinterpret_cast<const GLubyte*>(
            "GL_ARB_multitexture GL_ARB_texture_env_combine GL_ARB_texture_env_crossbar "
            "GL_ARB_texture_mirrored_repeat GL_EXT_blend_func_separate GL_EXT_secondary_color "
            "GL_ARB_vertex_buffer_object GL_ARB_occlusion_query "
            "GL_EXT_framebuffer_object");
    }
    set_err(GL_INVALID_ENUM);
    return nullptr;
}

void glGetIntegerv(GLenum pname, GLint* params) {
    if (!params) return;
    const GlContext& g = ctx();
    if (pname == GL_VIEWPORT) {
        params[0] = static_cast<GLint>(g.vp.x);
        params[1] = static_cast<GLint>(g.height) - static_cast<GLint>(g.vp.y + g.vp.height);
        params[2] = static_cast<GLint>(g.vp.width);
        params[3] = static_cast<GLint>(g.vp.height);
    } else if (pname == GL_MAX_TEXTURE_SIZE) {
        params[0] = 1024;
    } else if (pname == GL_MAX_TEXTURE_UNITS) {
        params[0] = 2; // Units 0 + 1 are rendered (matches Matrox G400 Dual-TMU); avoids dropped unit-2 passes
    } else if (pname == GL_ACTIVE_TEXTURE) {
        params[0] = static_cast<GLint>(GL_TEXTURE0 + g.active_tex_unit);
    } else if (pname == GL_CLIENT_ACTIVE_TEXTURE) {
        params[0] = static_cast<GLint>(GL_TEXTURE0 + g.client_tex_unit);
    } else if (pname == GL_RED_BITS || pname == GL_GREEN_BITS ||
               pname == GL_BLUE_BITS || pname == GL_ALPHA_BITS) {
        params[0] = 8;
    } else if (pname == GL_DEPTH_BITS) {
        params[0] = g.z_is_24s8 ? 24 : 16;
    } else if (pname == GL_STENCIL_BITS) {
        params[0] = g.z_is_24s8 ? 8 : 0;
    } else if (pname == GL_SUBPIXEL_BITS) {
        params[0] = 4;
    } else if (pname == GL_DOUBLEBUFFER) {
        params[0] = 1;
    } else if (pname == GL_MAX_ELEMENTS_VERTICES || pname == GL_MAX_ELEMENTS_INDICES) {
        params[0] = 65536;
    } else if (pname == GL_NUM_COMPRESSED_TEXTURE_FORMATS) {
        params[0] = 0;
    } else {
        set_err(GL_INVALID_ENUM);
    }
}

void glGetFloatv(GLenum pname, GLfloat* params) {
    if (!params) return;
    const GlContext& g = ctx();
    if (pname == GL_MODELVIEW_MATRIX)       for (int i = 0; i < 16; ++i) params[i] = g.mv_stack[g.mv_top].m[i];
    else if (pname == GL_PROJECTION_MATRIX) for (int i = 0; i < 16; ++i) params[i] = g.proj_stack[g.proj_top].m[i];
    else if (pname == GL_TEXTURE_MATRIX) {
        const GlTexUnit& tu = g.tex_units[g.active_tex_unit];
        for (int i = 0; i < 16; ++i) params[i] = tu.tex_stack[tu.tex_top].m[i];
    } else if (pname == GL_VIEWPORT) {
        params[0] = g.vp.x;
        params[1] = static_cast<GLfloat>(g.height) - (g.vp.y + g.vp.height);
        params[2] = g.vp.width;
        params[3] = g.vp.height;
    } else set_err(GL_INVALID_ENUM);
}

void glGetBooleanv(GLenum pname, GLboolean* params) {
    if (!params) return;
    *params = glIsEnabled(pname);
}

void glMatrixMode(GLenum mode) {
    if (mode != GL_MODELVIEW && mode != GL_PROJECTION && mode != GL_TEXTURE) { set_err(GL_INVALID_ENUM); return; }
    ctx().mat_mode = mode;
}

void glLoadIdentity() {
    cur_matrix() = Mat4::identity();
    GlContext& g = ctx();
    if (g.mat_mode == GL_TEXTURE) g.tex_units[g.active_tex_unit].tex_non_ident = false;
    else g.mvp_dirty = true;
}

namespace {
void mark_matrix_dirty() {
    GlContext& g = ctx();
    if (g.mat_mode == GL_TEXTURE) g.tex_units[g.active_tex_unit].tex_non_ident = true;
    else g.mvp_dirty = true;
}
} // namespace

void glLoadMatrixf(const GLfloat* m16) {
    if (!m16) return;
    Mat4& dst = cur_matrix();
    for (int i = 0; i < 16; ++i) dst.m[i] = m16[i];
    mark_matrix_dirty();
}

void glLoadTransposeMatrixf(const GLfloat* m16) {
    if (!m16) return;
    Mat4& dst = cur_matrix();
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) dst.m[c * 4 + r] = m16[r * 4 + c];
    }
    mark_matrix_dirty();
}

void glPushMatrix() {
    if (dl_record(DlOp{DlOpKind::kPushMat, 0u, {}})) return;
    GlContext& g = ctx();
    if (g.mat_mode == GL_PROJECTION) {
        if (g.proj_top + 1u < kMatrixStackDepth) { g.proj_stack[g.proj_top + 1u] = g.proj_stack[g.proj_top]; ++g.proj_top; }
        else set_err(GL_STACK_OVERFLOW);
    } else if (g.mat_mode == GL_TEXTURE) {
        GlTexUnit& tu = g.tex_units[g.active_tex_unit];
        if (tu.tex_top + 1u < kMatrixStackDepth) { tu.tex_stack[tu.tex_top + 1u] = tu.tex_stack[tu.tex_top]; ++tu.tex_top; }
        else set_err(GL_STACK_OVERFLOW);
    } else {
        if (g.mv_top + 1u < kMatrixStackDepth) { g.mv_stack[g.mv_top + 1u] = g.mv_stack[g.mv_top]; ++g.mv_top; }
        else set_err(GL_STACK_OVERFLOW);
    }
}

void glPopMatrix() {
    if (dl_record(DlOp{DlOpKind::kPopMat, 0u, {}})) return;
    GlContext& g = ctx();
    if (g.mat_mode == GL_PROJECTION) {
        if (g.proj_top > 0u) --g.proj_top; else set_err(GL_STACK_UNDERFLOW);
    } else if (g.mat_mode == GL_TEXTURE) {
        GlTexUnit& tu = g.tex_units[g.active_tex_unit];
        if (tu.tex_top > 0u) --tu.tex_top; else set_err(GL_STACK_UNDERFLOW);
    } else {
        if (g.mv_top > 0u) --g.mv_top; else set_err(GL_STACK_UNDERFLOW);
    }
    mark_matrix_dirty();
}

void glMultMatrixf(const GLfloat* m16) {
    if (!m16) return;
    Mat4 rhs{};
    for (int i = 0; i < 16; ++i) rhs.m[i] = m16[i];
    cur_matrix() = gpu::core::util::mat4_mul(cur_matrix(), rhs);
    mark_matrix_dirty();
}

void glMultTransposeMatrixf(const GLfloat* m16) {
    if (!m16) return;
    Mat4 rhs{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) rhs.m[c * 4 + r] = m16[r * 4 + c];
    }
    cur_matrix() = gpu::core::util::mat4_mul(cur_matrix(), rhs);
    mark_matrix_dirty();
}

void glTranslatef(GLfloat x, GLfloat y, GLfloat z) {
    if (dl_record(DlOp{DlOpKind::kTranslate, 0u, {x, y, z, 0.0f}})) return;
    Mat4 t = Mat4::identity();
    t.m[12] = x; t.m[13] = y; t.m[14] = z;
    cur_matrix() = gpu::core::util::mat4_mul(cur_matrix(), t);
    mark_matrix_dirty();
}

void glScalef(GLfloat x, GLfloat y, GLfloat z) {
    if (dl_record(DlOp{DlOpKind::kScale, 0u, {x, y, z, 0.0f}})) return;
    Mat4 s = Mat4::identity();
    s.m[0] = x; s.m[5] = y; s.m[10] = z;
    cur_matrix() = gpu::core::util::mat4_mul(cur_matrix(), s);
    mark_matrix_dirty();
}

void glRotatef(GLfloat angle_deg, GLfloat x, GLfloat y, GLfloat z) {
    if (dl_record(DlOp{DlOpKind::kRotate, 0u, {angle_deg, x, y, z}})) return;
    const float len = usr::sqrtf(x * x + y * y + z * z);
    if (len < 1e-6f) return;
    const float ux = x / len, uy = y / len, uz = z / len;
    const float rad = angle_deg * (usr::kPi / 180.0f);
    const float c = usr::cosf(rad), s = usr::sinf(rad), ic = 1.0f - c;
    Mat4 r = Mat4::identity();
    r.m[0]  = ux * ux * ic + c;      r.m[4] = ux * uy * ic - uz * s; r.m[8]  = ux * uz * ic + uy * s;
    r.m[1]  = uy * ux * ic + uz * s; r.m[5] = uy * uy * ic + c;      r.m[9]  = uy * uz * ic - ux * s;
    r.m[2]  = uz * ux * ic - uy * s; r.m[6] = uz * uy * ic + ux * s; r.m[10] = uz * uz * ic + c;
    cur_matrix() = gpu::core::util::mat4_mul(cur_matrix(), r);
    mark_matrix_dirty();
}

void glOrtho(GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble znear, GLdouble zfar) {
    const float rl = static_cast<float>(right - left);
    const float tb = static_cast<float>(top - bottom);
    const float fn = static_cast<float>(zfar - znear);
    if (rl == 0.0f || tb == 0.0f || fn == 0.0f) { set_err(GL_INVALID_VALUE); return; }
    Mat4 o{};
    o.m[0]  = 2.0f / rl;
    o.m[5]  = 2.0f / tb;
    o.m[10] = -2.0f / fn;
    o.m[12] = -static_cast<float>(right + left) / rl;
    o.m[13] = -static_cast<float>(top + bottom) / tb;
    o.m[14] = -static_cast<float>(zfar + znear) / fn;
    o.m[15] = 1.0f;
    cur_matrix() = gpu::core::util::mat4_mul(cur_matrix(), o);
    mark_matrix_dirty();
}

void glFrustum(GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble znear, GLdouble zfar) {
    const float l = static_cast<float>(left), r = static_cast<float>(right),
                b = static_cast<float>(bottom), t = static_cast<float>(top),
                zn = static_cast<float>(znear), zf = static_cast<float>(zfar);
    const float rl = r - l, tb = t - b, fn = zf - zn;
    if (rl == 0.0f || tb == 0.0f || fn == 0.0f || zn <= 0.0f) { set_err(GL_INVALID_VALUE); return; }
    Mat4 p{};
    p.m[0]  = (2.0f * zn) / rl;
    p.m[5]  = (2.0f * zn) / tb;
    p.m[8]  = (r + l) / rl;
    p.m[9]  = (t + b) / tb;
    p.m[10] = -(zf + zn) / fn;
    p.m[11] = -1.0f;
    p.m[14] = -(2.0f * zf * zn) / fn;
    cur_matrix() = gpu::core::util::mat4_mul(cur_matrix(), p);
    mark_matrix_dirty();
}

void glPerspective(GLfloat fovy_deg, GLfloat aspect, GLfloat znear, GLfloat zfar) {
    const float half_rad = (fovy_deg * 0.5f) * (usr::kPi / 180.0f);
    const float top = znear * (usr::sinf(half_rad) / usr::cosf(half_rad));
    const float right = top * aspect;
    glFrustum(-right, right, -top, top, znear, zfar);
}

void glNormal3f(GLfloat nx, GLfloat ny, GLfloat nz) {
    if (dl_record(DlOp{DlOpKind::kNormal3f, 0u, {nx, ny, nz, 0.0f}})) return;
    ctx().cur_nx = nx; ctx().cur_ny = ny; ctx().cur_nz = nz;
}

void glNormal3fv(const GLfloat* v) { if (v) glNormal3f(v[0], v[1], v[2]); }

void glLightfv(GLenum light, GLenum pname, const GLfloat* params) {
    if (light < GL_LIGHT0 || light >= GL_LIGHT0 + kMaxGlLights || !params) { set_err(GL_INVALID_ENUM); return; }
    GlLight& L = ctx().lights[light - GL_LIGHT0];
    if (pname == GL_POSITION)      for (int i = 0; i < 4; ++i) L.pos[i]  = params[i];
    else if (pname == GL_AMBIENT)  for (int i = 0; i < 4; ++i) L.amb[i]  = params[i];
    else if (pname == GL_DIFFUSE)  for (int i = 0; i < 4; ++i) L.diff[i] = params[i];
    else if (pname == GL_SPECULAR) for (int i = 0; i < 4; ++i) L.spec[i] = params[i];
    else set_err(GL_INVALID_ENUM);
}

void glLightModelfv(GLenum pname, const GLfloat* params) {
    if (pname == GL_LIGHT_MODEL_AMBIENT && params) {
        for (int i = 0; i < 4; ++i) ctx().light_model_amb[i] = params[i];
    }
}

void glLightModeli(GLenum pname, GLint param) {
    if (pname == GL_LIGHT_MODEL_COLOR_CONTROL) ctx().color_ctrl = static_cast<GLenum>(param);
}

void glMaterialfv(GLenum /*face*/, GLenum pname, const GLfloat* params) {
    if (!params) return;
    GlMaterial& m = ctx().mat;
    if (pname == GL_AMBIENT || pname == GL_AMBIENT_AND_DIFFUSE) {
        for (int i = 0; i < 4; ++i) m.amb[i] = params[i];
    }
    if (pname == GL_DIFFUSE || pname == GL_AMBIENT_AND_DIFFUSE) {
        for (int i = 0; i < 4; ++i) m.diff[i] = params[i];
    }
    if (pname == GL_EMISSION) {
        for (int i = 0; i < 4; ++i) m.emis[i] = params[i];
    }
}

void glMaterialf(GLenum /*face*/, GLenum pname, GLfloat param) {
    if (pname == GL_SHININESS) ctx().mat.shininess = param;
}

void glColorMaterial(GLenum /*face*/, GLenum /*mode*/) {}

void glFogi(GLenum pname, GLint param) {
    if (pname == GL_FOG_MODE) ctx().fog_mode = static_cast<GLenum>(param);
}

void glFogf(GLenum pname, GLfloat param) {
    if (pname == GL_FOG_MODE)         ctx().fog_mode = static_cast<GLenum>(param);
    else if (pname == GL_FOG_START)   ctx().fog_start = param;
    else if (pname == GL_FOG_END)     ctx().fog_end = param;
    else if (pname == GL_FOG_DENSITY) ctx().fog_density = param;
}

void glFogfv(GLenum pname, const GLfloat* params) {
    if (pname == GL_FOG_COLOR && params) {
        for (int i = 0; i < 4; ++i) ctx().fog_color[i] = params[i];
        ctx().fog_dirty = true;
    }
}

void glActiveTexture(GLenum texture) {
    if (texture < GL_TEXTURE0 || texture >= GL_TEXTURE0 + kMaxTexUnits) { set_err(GL_INVALID_ENUM); return; }
    flush_tris();
    ctx().active_tex_unit = texture - GL_TEXTURE0;
}

void glClientActiveTexture(GLenum texture) {
    if (texture < GL_TEXTURE0 || texture >= GL_TEXTURE0 + kMaxTexUnits) { set_err(GL_INVALID_ENUM); return; }
    ctx().client_tex_unit = texture - GL_TEXTURE0;
}

void glMultiTexCoord2f(GLenum target, GLfloat s, GLfloat t) {
    if (target < GL_TEXTURE0 || target >= GL_TEXTURE0 + kMaxTexUnits) return;
    const uint32_t u = target - GL_TEXTURE0;
    if (u == 0u && dl_record(DlOp{DlOpKind::kTexCoord2f, 0u, {s, t, 0.0f, 0.0f}})) return;
    ctx().tex_units[u].cur_u = s;
    ctx().tex_units[u].cur_v = t;
}

void glMultiTexCoord2fv(GLenum target, const GLfloat* v) {
    if (v) glMultiTexCoord2f(target, v[0], v[1]);
}

void glGenTextures(GLsizei n, GLuint* textures) {
    if (!textures || n <= 0) return;
    GlContext& g = ctx();
    GLsizei out = 0;
    for (size_t i = 0; i < kMaxGlTextures && out < n; ++i) {
        if (!g.textures[i].allocated) {
            g.textures[i] = GlTexture{true, 0u, 0u, 0u, GL_REPEAT, GL_REPEAT, GL_NEAREST, GL_NEAREST, 0u, false};
            textures[out++] = static_cast<GLuint>(i + 1u);
        }
    }
}

void glDeleteTextures(GLsizei n, const GLuint* textures) {
    if (!textures || n <= 0) return;
    GlContext& g = ctx();
    flush_tris();
    flush_cs();
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = textures[i];
        if (id == 0u || id > kMaxGlTextures) continue;
        GlTexture& t = g.textures[id - 1u];
        if (t.gem_handle != 0u) {
            abi::DrmReq cl{};
            cl.op = static_cast<uint32_t>(abi::DrmOp::kGemClose);
            cl.handle = t.gem_handle;
            abi::DrmResp clr{};
            drm_call(cl, &clr);
        }
        t.allocated = false;
        t.gem_handle = 0u;
        for (size_t u = 0u; u < kMaxTexUnits; ++u) {
            if (g.tex_units[u].bound_tex == id) {
                g.tex_units[u].bound_tex = 0u;
                g.state_dirty = true;
            }
        }
    }
}

void glBindTexture(GLenum target, GLuint texture) {
    if (target != GL_TEXTURE_2D) return;
    if (dl_record(DlOp{DlOpKind::kBindTex, texture, {}})) return;
    GlContext& g = ctx();
    if (g.tex_units[g.active_tex_unit].bound_tex == texture) return;
    flush_tris();
    g.tex_units[g.active_tex_unit].bound_tex = texture;
    g.state_dirty = true;
}

void glTexParameteri(GLenum target, GLenum pname, GLint param) {
    GlContext& g = ctx();
    const uint32_t btex = g.tex_units[g.active_tex_unit].bound_tex;
    if (target != GL_TEXTURE_2D || btex == 0u || btex > kMaxGlTextures) return;
    flush_tris();
    GlTexture& t = g.textures[btex - 1u];
    if (pname == GL_TEXTURE_WRAP_S)          t.wrap_s = static_cast<GLenum>(param);
    else if (pname == GL_TEXTURE_WRAP_T)     t.wrap_t = static_cast<GLenum>(param);
    else if (pname == GL_TEXTURE_MIN_FILTER) t.min_filter = static_cast<GLenum>(param);
    else if (pname == GL_TEXTURE_MAG_FILTER) t.mag_filter = static_cast<GLenum>(param);
    g.state_dirty = true;
}

void glTexParameterf(GLenum target, GLenum pname, GLfloat param) {
    glTexParameteri(target, pname, static_cast<GLint>(param));
}

void glTexEnvi(GLenum target, GLenum pname, GLint param) {
    if (target != GL_TEXTURE_ENV) return;
    flush_tris();
    GlTexUnit& tu = ctx().tex_units[ctx().active_tex_unit];
    if (pname == GL_TEXTURE_ENV_MODE)   tu.env_mode = static_cast<GLenum>(param);
    else if (pname == GL_COMBINE_RGB)   tu.combine_rgb = static_cast<GLenum>(param);
    else if (pname == GL_COMBINE_ALPHA) tu.combine_alpha = static_cast<GLenum>(param);
    else if (pname == GL_RGB_SCALE)     tu.rgb_scale = static_cast<float>(param);
    ctx().state_dirty = true;
}

void glTexEnvf(GLenum target, GLenum pname, GLfloat param) {
    if (target == GL_TEXTURE_ENV && pname == GL_RGB_SCALE) {
        flush_tris();
        ctx().tex_units[ctx().active_tex_unit].rgb_scale = param;
        ctx().state_dirty = true;
        return;
    }
    glTexEnvi(target, pname, static_cast<GLint>(param));
}

void glTexEnvfv(GLenum target, GLenum pname, const GLfloat* params) {
    if (target == GL_TEXTURE_ENV && pname == GL_TEXTURE_ENV_COLOR && params) {
        GlTexUnit& tu = ctx().tex_units[ctx().active_tex_unit];
        for (int i = 0; i < 4; ++i) tu.env_color[i] = params[i];
    }
}

void glTexImage2D(GLenum target, GLint level, GLint internalformat,
                  GLsizei width, GLsizei height, GLint /*border*/,
                  GLenum format, GLenum type, const void* pixels) {
    if (level < 0 || level > 4) return;
    GlContext& g = ctx();
    const uint32_t btex = g.tex_units[g.active_tex_unit].bound_tex;
    if (!g.ready || target != GL_TEXTURE_2D || width <= 0 || height <= 0) return;
    if (btex == 0u || btex > kMaxGlTextures) return;
    flush_tris();
    flush_cs();

    GlTexture& tex = g.textures[btex - 1u];
    const uint32_t w = static_cast<uint32_t>(width), h = static_cast<uint32_t>(height);
    if (level > 0) {
        if (tex.gem_handle == 0u) return;
        if (pixels) {
            upload_tex_subrect(tex.gem_handle, static_cast<uint32_t>(level), tex.tex_fmt,
                               0u, 0u, w, h, format, type, pixels);
            tex.has_mips = true;
            g.state_dirty = true;
        }
        return;
    }

    // Choose 16-bit hardware texture format when supported (2x less PCI/VRAM bandwidth).
    uint8_t want_fmt = 0u;
    if ((g.caps & abi::kDrmCapTex16) != 0u && w >= 8u && h >= 8u &&
        (w & (w - 1u)) == 0u && (h & (h - 1u)) == 0u) {
        if (type == GL_UNSIGNED_SHORT_5_6_5 || format == GL_RGB || format == GL_BGR ||
            format == GL_LUMINANCE || internalformat == GL_RGB || internalformat == 3) {
            want_fmt = 1u; // RGB565
        } else if (type == GL_UNSIGNED_SHORT_4_4_4_4) {
            want_fmt = 2u; // ARGB4444
        } else if (type == GL_UNSIGNED_SHORT_5_5_5_1) {
            want_fmt = 3u; // ARGB1555
        }
    }

    if (tex.gem_handle == 0u || tex.width != w || tex.height != h || tex.tex_fmt != want_fmt) {
        if (tex.gem_handle != 0u) {
            abi::DrmReq cl{};
            cl.op = static_cast<uint32_t>(abi::DrmOp::kGemClose);
            cl.handle = tex.gem_handle;
            abi::DrmResp clr{};
            drm_call(cl, &clr);
            tex.gem_handle = 0u;
        }
        abi::DrmReq tgc{};
        tgc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
        tgc.flags = abi::kGemFlagVram;
        if (want_fmt == 1u)      tgc.flags |= abi::kGemFlagFmtRgb565;
        else if (want_fmt == 2u) tgc.flags |= abi::kGemFlagFmtArgb4444;
        else if (want_fmt == 3u) tgc.flags |= abi::kGemFlagFmtArgb1555;
        if ((g.caps & abi::kDrmCapTex16) != 0u && w >= 16u && h >= 16u &&
            (w & (w - 1u)) == 0u && (h & (h - 1u)) == 0u) {
            tgc.flags |= abi::kGemFlagMipmap;
        }
        tgc.width = w; tgc.height = h; tgc.bpp = (want_fmt != 0u) ? 16u : 32u;
        abi::DrmResp tr{};
        if (!drm_call(tgc, &tr) || tr.handle == 0u) return;
        tex.gem_handle = tr.handle;
        tex.width = w; tex.height = h;
        tex.tex_fmt = want_fmt;
        tex.has_mips = false;
    }
    if (pixels) upload_tex_subrect(tex.gem_handle, 0u, tex.tex_fmt, 0u, 0u, w, h, format, type, pixels);
}

void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                     GLsizei width, GLsizei height, GLenum format, GLenum type,
                     const void* pixels) {
    if (level < 0 || level > 4) return;
    GlContext& g = ctx();
    const uint32_t btex = g.tex_units[g.active_tex_unit].bound_tex;
    if (!g.ready || target != GL_TEXTURE_2D || !pixels || width <= 0 || height <= 0) return;
    if (btex == 0u || btex > kMaxGlTextures) return;
    GlTexture& tex = g.textures[btex - 1u];
    if (tex.gem_handle == 0u || xoffset < 0 || yoffset < 0) return;
    flush_tris();
    flush_cs();
    upload_tex_subrect(tex.gem_handle, static_cast<uint32_t>(level), tex.tex_fmt,
                       static_cast<uint32_t>(xoffset), static_cast<uint32_t>(yoffset),
                       static_cast<uint32_t>(width), static_cast<uint32_t>(height), format, type, pixels);
}

void glCompressedTexImage2D(GLenum /*target*/, GLint /*level*/, GLenum /*internalformat*/,
                            GLsizei /*width*/, GLsizei /*height*/, GLint /*border*/,
                            GLsizei /*imageSize*/, const void* /*data*/) {
    set_err(GL_INVALID_ENUM);
}

void glCompressedTexSubImage2D(GLenum /*target*/, GLint /*level*/, GLint /*xoffset*/, GLint /*yoffset*/,
                               GLsizei /*width*/, GLsizei /*height*/, GLenum /*format*/,
                               GLsizei /*imageSize*/, const void* /*data*/) {
    set_err(GL_INVALID_ENUM);
}

void glBegin(GLenum mode) {
    if (dl_record(DlOp{DlOpKind::kBegin, mode, {}})) return;
    GlContext& g = ctx();
    g.in_begin = true;
    g.begin_mode = mode;
    g.imm_cnt = 0u;
    g.strip_idx = 0u;
}

void glEnd() {
    if (dl_record(DlOp{DlOpKind::kEnd, 0u, {}})) return;
    GlContext& g = ctx();
    if (g.in_begin && g.begin_mode == GL_LINE_LOOP && g.imm_cnt >= 2u) {
        submit_model_line(g.imm_verts[0], g.first_vert);
    }
    g.in_begin = false;
    g.imm_cnt = 0u;
    g.strip_idx = 0u;
}

void glColor3f(GLfloat r, GLfloat g_c, GLfloat b) { glColor4f(r, g_c, b, 1.0f); }

void glColor4f(GLfloat r, GLfloat g_c, GLfloat b, GLfloat a) {
    if (dl_record(DlOp{DlOpKind::kColor4f, 0u, {r, g_c, b, a}})) return;
    GlContext& g = ctx();
    g.cur_r = r; g.cur_g = g_c; g.cur_b = b; g.cur_a = a;
}

void glColor3ub(GLubyte r, GLubyte g_c, GLubyte b) {
    glColor4f(static_cast<float>(r) / 255.0f, static_cast<float>(g_c) / 255.0f, static_cast<float>(b) / 255.0f, 1.0f);
}

void glColor4ub(GLubyte r, GLubyte g_c, GLubyte b, GLubyte a) {
    glColor4f(static_cast<float>(r) / 255.0f, static_cast<float>(g_c) / 255.0f,
              static_cast<float>(b) / 255.0f, static_cast<float>(a) / 255.0f);
}

void glColor4ubv(const GLubyte* v) { if (v) glColor4ub(v[0], v[1], v[2], v[3]); }

void glColor3fv(const GLfloat* v) { if (v) glColor3f(v[0], v[1], v[2]); }
void glColor4fv(const GLfloat* v) { if (v) glColor4f(v[0], v[1], v[2], v[3]); }

void glTexCoord2f(GLfloat u, GLfloat v) {
    glMultiTexCoord2f(GL_TEXTURE0, u, v);
}

void glTexCoord2fv(const GLfloat* v) { if (v) glTexCoord2f(v[0], v[1]); }
void glVertex2f(GLfloat x, GLfloat y) { glVertex3f(x, y, 0.0f); }
void glVertex2i(GLint x, GLint y) { glVertex3f(static_cast<float>(x), static_cast<float>(y), 0.0f); }
void glVertex3fv(const GLfloat* v) { if (v) glVertex3f(v[0], v[1], v[2]); }

void glRectf(GLfloat x1, GLfloat y1, GLfloat x2, GLfloat y2) {
    glBegin(GL_QUADS);
    glVertex2f(x1, y1); glVertex2f(x2, y1); glVertex2f(x2, y2); glVertex2f(x1, y2);
    glEnd();
}

void glVertex3f(GLfloat x, GLfloat y, GLfloat z) {
    if (dl_record(DlOp{DlOpKind::kVertex3f, 0u, {x, y, z, 0.0f}})) return;
    GlContext& g = ctx();
    if (!g.in_begin) return;
    const GlImmVert v = shade_vertex(x, y, z, g.cur_r, g.cur_g, g.cur_b, g.cur_a,
                                     g.cur_nx, g.cur_ny, g.cur_nz,
                                     g.tex_units[0].cur_u, g.tex_units[0].cur_v,
                                     g.tex_units[1].cur_u, g.tex_units[1].cur_v);
    switch (g.begin_mode) {
    case GL_POINTS:
        submit_model_point(v);
        break;
    case GL_LINES:
        g.imm_verts[g.imm_cnt++] = v;
        if (g.imm_cnt == 2u) {
            submit_model_line(g.imm_verts[0], g.imm_verts[1]);
            g.imm_cnt = 0u;
        }
        break;
    case GL_LINE_STRIP:
    case GL_LINE_LOOP:
        if (g.imm_cnt == 0u) {
            g.first_vert = v;
            g.imm_verts[0] = v;
            g.imm_cnt = 1u;
        } else {
            submit_model_line(g.imm_verts[0], v);
            g.imm_verts[0] = v;
            g.imm_cnt = 2u;
        }
        break;
    case GL_TRIANGLES:
        g.imm_xv[g.imm_cnt++] = xform_vert(get_mvp(), v);
        if (g.imm_cnt == 3u) {
            submit_xform_tri(g.imm_xv[0], g.imm_xv[1], g.imm_xv[2]);
            g.imm_cnt = 0u;
        }
        break;
    case GL_TRIANGLE_STRIP: {
        const XformVert xv = xform_vert(get_mvp(), v);
        if (g.imm_cnt < 2u) {
            g.imm_xv[g.imm_cnt++] = xv;
        } else {
            if ((g.strip_idx & 1u) == 0u) submit_xform_tri(g.imm_xv[0], g.imm_xv[1], xv);
            else                          submit_xform_tri(g.imm_xv[1], g.imm_xv[0], xv);
            g.imm_xv[0] = g.imm_xv[1];
            g.imm_xv[1] = xv;
            ++g.strip_idx;
        }
        break;
    }
    case GL_TRIANGLE_FAN:
    case GL_POLYGON: {
        const XformVert xv = xform_vert(get_mvp(), v);
        if (g.imm_cnt == 0u) {
            g.first_xv = xv;
            g.imm_cnt = 1u;
        } else if (g.imm_cnt == 1u) {
            g.imm_xv[0] = xv;
            g.imm_cnt = 2u;
        } else {
            submit_xform_tri(g.first_xv, g.imm_xv[0], xv);
            g.imm_xv[0] = xv;
        }
        break;
    }
    case GL_QUADS:
        g.imm_xv[g.imm_cnt++] = xform_vert(get_mvp(), v);
        if (g.imm_cnt == 4u) {
            submit_xform_tri(g.imm_xv[0], g.imm_xv[1], g.imm_xv[2]);
            submit_xform_tri(g.imm_xv[0], g.imm_xv[2], g.imm_xv[3]);
            g.imm_cnt = 0u;
        }
        break;
    case GL_QUAD_STRIP: {
        const XformVert xv = xform_vert(get_mvp(), v);
        if (g.imm_cnt < 3u) {
            g.imm_xv[g.imm_cnt++] = xv;
        } else {
            submit_xform_tri(g.imm_xv[0], g.imm_xv[1], xv);
            submit_xform_tri(g.imm_xv[0], xv, g.imm_xv[2]);
            g.imm_xv[0] = g.imm_xv[2];
            g.imm_xv[1] = xv;
            g.imm_cnt = 2u;
        }
        break;
    }
    default:
        break;
    }
}

GLuint glGenLists(GLsizei range) {
    if (range <= 0 || static_cast<size_t>(range) > kMaxDisplayLists) return 0u;
    for (size_t i = 0u; i + static_cast<size_t>(range) <= kMaxDisplayLists; ++i) {
        bool ok = true;
        for (size_t j = 0u; j < static_cast<size_t>(range); ++j) {
            if (g_dlists[i + j].allocated) { ok = false; break; }
        }
        if (ok) {
            for (size_t j = 0u; j < static_cast<size_t>(range); ++j) {
                g_dlists[i + j].allocated = true;
                g_dlists[i + j].count = 0u;
            }
            return static_cast<GLuint>(i + 1u);
        }
    }
    return 0u;
}

void glDeleteLists(GLuint list, GLsizei range) {
    if (list == 0u || range <= 0) return;
    for (GLsizei i = 0; i < range; ++i) {
        const size_t idx = static_cast<size_t>(list - 1u) + static_cast<size_t>(i);
        if (idx < kMaxDisplayLists) {
            g_dlists[idx].allocated = false;
            g_dlists[idx].count = 0u;
        }
    }
}

void glNewList(GLuint list, GLenum mode) {
    if (list == 0u || list > kMaxDisplayLists) { set_err(GL_INVALID_VALUE); return; }
    g_dlists[list - 1u].allocated = true;
    g_dlists[list - 1u].count = 0u;
    ctx().rec_list_id = list;
    ctx().rec_exec = (mode == GL_COMPILE_AND_EXECUTE);
}

void glEndList() {
    ctx().rec_list_id = 0u;
    ctx().rec_exec = false;
}

void glCallList(GLuint list) {
    if (list == 0u || list > kMaxDisplayLists || !g_dlists[list - 1u].allocated) return;
    const DisplayList& dl = g_dlists[list - 1u];
    const uint32_t saved = ctx().rec_list_id;
    ctx().rec_list_id = 0u;
    for (size_t i = 0u; i < dl.count; ++i) {
        const DlOp& op = dl.ops[i];
        switch (op.kind) {
        case DlOpKind::kBegin:      glBegin(op.e0); break;
        case DlOpKind::kEnd:        glEnd(); break;
        case DlOpKind::kVertex3f:   glVertex3f(op.f[0], op.f[1], op.f[2]); break;
        case DlOpKind::kColor4f:    glColor4f(op.f[0], op.f[1], op.f[2], op.f[3]); break;
        case DlOpKind::kNormal3f:   glNormal3f(op.f[0], op.f[1], op.f[2]); break;
        case DlOpKind::kTexCoord2f: glTexCoord2f(op.f[0], op.f[1]); break;
        case DlOpKind::kEnable:     glEnable(op.e0); break;
        case DlOpKind::kDisable:    glDisable(op.e0); break;
        case DlOpKind::kTranslate:  glTranslatef(op.f[0], op.f[1], op.f[2]); break;
        case DlOpKind::kRotate:     glRotatef(op.f[0], op.f[1], op.f[2], op.f[3]); break;
        case DlOpKind::kScale:      glScalef(op.f[0], op.f[1], op.f[2]); break;
        case DlOpKind::kPushMat:    glPushMatrix(); break;
        case DlOpKind::kPopMat:     glPopMatrix(); break;
        case DlOpKind::kBindTex:    glBindTexture(GL_TEXTURE_2D, op.e0); break;
        case DlOpKind::kShadeModel: glShadeModel(op.e0); break;
        }
    }
    ctx().rec_list_id = saved;
}

GLboolean glIsList(GLuint list) {
    return (list > 0u && list <= kMaxDisplayLists && g_dlists[list - 1u].allocated) ? GL_TRUE : GL_FALSE;
}

void glGenBuffers(GLsizei n, GLuint* buffers) {
    if (!buffers || n <= 0) return;
    GlContext& g = ctx();
    GLsizei out = 0;
    for (size_t i = 0u; i < kMaxGlBuffers && out < n; ++i) {
        if (!g.buffers[i].allocated) {
            g.buffers[i] = GlBuffer{true, nullptr, 0u, GL_STATIC_DRAW};
            buffers[out++] = static_cast<GLuint>(i + 1u);
        }
    }
}

void glDeleteBuffers(GLsizei n, const GLuint* buffers) {
    if (!buffers || n <= 0) return;
    GlContext& g = ctx();
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = buffers[i];
        if (id > 0u && id <= kMaxGlBuffers) {
            g.buffers[id - 1u].allocated = false;
            g.buffers[id - 1u].ptr = nullptr;
            g.buffers[id - 1u].size = 0u;
            if (g.bound_vbo == id) g.bound_vbo = 0u;
            if (g.bound_ibo == id) g.bound_ibo = 0u;
            if (g.va_pos_vbo == id)  { g.va_pos_vbo = 0u;  g.va_pos_ptr = nullptr; }
            if (g.va_col_vbo == id)  { g.va_col_vbo = 0u;  g.va_col_ptr = nullptr; }
            if (g.va_norm_vbo == id) { g.va_norm_vbo = 0u; g.va_norm_ptr = nullptr; }
            for (size_t u = 0u; u < kMaxTexUnits; ++u) {
                if (g.tex_units[u].va_uv_vbo == id) {
                    g.tex_units[u].va_uv_vbo = 0u;
                    g.tex_units[u].va_uv_ptr = nullptr;
                }
            }
        }
    }
    // Reclaim tail of the VBO arena (full reset when all map VBOs are deleted).
    size_t max_end = 0u;
    for (size_t i = 0u; i < kMaxGlBuffers; ++i) {
        if (g.buffers[i].allocated && g.buffers[i].ptr) {
            const size_t end = static_cast<size_t>(g.buffers[i].ptr - g_vbo_arena) + g.buffers[i].size;
            if (end > max_end) max_end = end;
        }
    }
    g_vbo_arena_used = max_end;
}

void glBindBuffer(GLenum target, GLuint buffer) {
    if (target == GL_ARRAY_BUFFER) ctx().bound_vbo = buffer;
    else if (target == GL_ELEMENT_ARRAY_BUFFER) ctx().bound_ibo = buffer;
}

void glBufferData(GLenum target, ptrdiff_t size, const void* data, GLenum usage) {
    if (size <= 0) return;
    GlContext& g = ctx();
    const uint32_t bid = (target == GL_ARRAY_BUFFER) ? g.bound_vbo : g.bound_ibo;
    if (bid == 0u || bid > kMaxGlBuffers) return;
    GlBuffer& bo = g.buffers[bid - 1u];
    bo.allocated = true;
    bo.usage = usage;
    const size_t sz = (static_cast<size_t>(size) + 15u) & ~size_t{15u};
    if (!bo.ptr || bo.size < sz) {
        if (g_vbo_arena_used + sz > kVboArenaBytes) { set_err(GL_OUT_OF_MEMORY); return; }
        bo.ptr = g_vbo_arena + g_vbo_arena_used;
        bo.size = sz;
        g_vbo_arena_used += sz;
    }
    if (data) {
        const auto* src = static_cast<const uint8_t*>(data);
        for (size_t i = 0u; i < static_cast<size_t>(size); ++i) bo.ptr[i] = src[i];
    }
}

void glBufferSubData(GLenum target, ptrdiff_t offset, ptrdiff_t size, const void* data) {
    if (offset < 0 || size <= 0 || !data) return;
    GlContext& g = ctx();
    const uint32_t bid = (target == GL_ARRAY_BUFFER) ? g.bound_vbo : g.bound_ibo;
    if (bid == 0u || bid > kMaxGlBuffers) return;
    GlBuffer& bo = g.buffers[bid - 1u];
    if (!bo.ptr || static_cast<size_t>(offset) > bo.size ||
        static_cast<size_t>(size) > bo.size - static_cast<size_t>(offset)) return;
    const auto* src = static_cast<const uint8_t*>(data);
    for (size_t i = 0u; i < static_cast<size_t>(size); ++i) bo.ptr[static_cast<size_t>(offset) + i] = src[i];
}

void glEnableClientState(GLenum array) {
    GlContext& g = ctx();
    if (array == GL_VERTEX_ARRAY)             g.va_pos_en = true;
    else if (array == GL_COLOR_ARRAY)         g.va_col_en = true;
    else if (array == GL_NORMAL_ARRAY)        g.va_norm_en = true;
    else if (array == GL_TEXTURE_COORD_ARRAY) g.tex_units[g.client_tex_unit].va_uv_en = true;
}

void glDisableClientState(GLenum array) {
    GlContext& g = ctx();
    if (array == GL_VERTEX_ARRAY)             g.va_pos_en = false;
    else if (array == GL_COLOR_ARRAY)         g.va_col_en = false;
    else if (array == GL_NORMAL_ARRAY)        g.va_norm_en = false;
    else if (array == GL_TEXTURE_COORD_ARRAY) g.tex_units[g.client_tex_unit].va_uv_en = false;
}

void glVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* ptr) {
    ctx().va_pos_sz = size; ctx().va_pos_type = type; ctx().va_pos_stride = stride;
    ctx().va_pos_ptr = ptr; ctx().va_pos_vbo = ctx().bound_vbo;
}

void glColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* ptr) {
    ctx().va_col_sz = size; ctx().va_col_type = type; ctx().va_col_stride = stride;
    ctx().va_col_ptr = ptr; ctx().va_col_vbo = ctx().bound_vbo;
}

void glNormalPointer(GLenum type, GLsizei stride, const GLvoid* ptr) {
    ctx().va_norm_type = type; ctx().va_norm_stride = stride;
    ctx().va_norm_ptr = ptr; ctx().va_norm_vbo = ctx().bound_vbo;
}

void glTexCoordPointer(GLint size, GLenum /*type*/, GLsizei stride, const GLvoid* ptr) {
    GlTexUnit& tu = ctx().tex_units[ctx().client_tex_unit];
    tu.va_uv_sz = size; tu.va_uv_stride = stride; tu.va_uv_ptr = ptr; tu.va_uv_vbo = ctx().bound_vbo;
}

void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    GlContext& g = ctx();
    if (!g.ready || !g.va_pos_en || (!g.va_pos_ptr && g.va_pos_vbo == 0u) || count <= 0) return;
    if (mode == GL_POINTS) {
        for (GLint i = 0; i < count; ++i) submit_model_point(fetch_va_vert(first + i));
    } else if (mode == GL_LINES) {
        for (GLint i = 0; i + 1 < count; i += 2) submit_model_line(fetch_va_vert(first + i), fetch_va_vert(first + i + 1));
    } else if (mode == GL_LINE_STRIP || mode == GL_LINE_LOOP) {
        for (GLint i = 0; i + 1 < count; ++i) submit_model_line(fetch_va_vert(first + i), fetch_va_vert(first + i + 1));
        if (mode == GL_LINE_LOOP && count >= 2) submit_model_line(fetch_va_vert(first + count - 1), fetch_va_vert(first));
    } else if (mode == GL_TRIANGLES) {
        const Mat4& mvp = get_mvp();
        for (GLint i = 0; i + 2 < count; i += 3) {
            submit_xform_tri(xform_vert(mvp, fetch_va_vert(first + i)),
                             xform_vert(mvp, fetch_va_vert(first + i + 1)),
                             xform_vert(mvp, fetch_va_vert(first + i + 2)));
        }
    } else if (mode == GL_TRIANGLE_STRIP) {
        if (count >= 3) {
            const Mat4& mvp = get_mvp();
            XformVert v0 = xform_vert(mvp, fetch_va_vert(first));
            XformVert v1 = xform_vert(mvp, fetch_va_vert(first + 1));
            for (GLint i = 2; i < count; ++i) {
                const XformVert v2 = xform_vert(mvp, fetch_va_vert(first + i));
                if ((i & 1) == 0) submit_xform_tri(v0, v1, v2);
                else              submit_xform_tri(v1, v0, v2);
                v0 = v1; v1 = v2;
            }
        }
    } else if (mode == GL_TRIANGLE_FAN || mode == GL_POLYGON) {
        if (count >= 3) {
            const Mat4& mvp = get_mvp();
            const XformVert v0 = xform_vert(mvp, fetch_va_vert(first));
            XformVert prev = xform_vert(mvp, fetch_va_vert(first + 1));
            for (GLint i = 2; i < count; ++i) {
                const XformVert cur = xform_vert(mvp, fetch_va_vert(first + i));
                submit_xform_tri(v0, prev, cur);
                prev = cur;
            }
        }
    } else if (mode == GL_QUADS) {
        const Mat4& mvp = get_mvp();
        for (GLint i = 0; i + 3 < count; i += 4) {
            const XformVert v0 = xform_vert(mvp, fetch_va_vert(first + i));
            const XformVert v1 = xform_vert(mvp, fetch_va_vert(first + i + 1));
            const XformVert v2 = xform_vert(mvp, fetch_va_vert(first + i + 2));
            const XformVert v3 = xform_vert(mvp, fetch_va_vert(first + i + 3));
            submit_xform_tri(v0, v1, v2);
            submit_xform_tri(v0, v2, v3);
        }
    }
}

void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    GlContext& g = ctx();
    if (!g.ready || !g.va_pos_en || (!g.va_pos_ptr && g.va_pos_vbo == 0u) || count <= 0) return;
    const size_t idx_bytes = (type == GL_UNSIGNED_BYTE) ? 1u : ((type == GL_UNSIGNED_INT) ? 4u : 2u);
    const uint8_t* ibase = resolve_vbo_elem(indices, g.bound_ibo, 0u, idx_bytes, static_cast<size_t>(count) * idx_bytes);
    if (!ibase) return;
    auto get_idx = [&](GLsizei i) -> GLint {
        if (type == GL_UNSIGNED_BYTE) return static_cast<GLint>(ibase[i]);
        if (type == GL_UNSIGNED_INT)  return static_cast<GLint>(reinterpret_cast<const uint32_t*>(ibase)[i]);
        return static_cast<GLint>(reinterpret_cast<const uint16_t*>(ibase)[i]);
    };
    if (mode == GL_POINTS) {
        for (GLsizei i = 0; i < count; ++i) submit_model_point(fetch_va_vert(get_idx(i)));
    } else if (mode == GL_LINES) {
        for (GLsizei i = 0; i + 1 < count; i += 2) submit_model_line(fetch_va_vert(get_idx(i)), fetch_va_vert(get_idx(i + 1)));
    } else if (mode == GL_LINE_STRIP || mode == GL_LINE_LOOP) {
        for (GLsizei i = 0; i + 1 < count; ++i) submit_model_line(fetch_va_vert(get_idx(i)), fetch_va_vert(get_idx(i + 1)));
        if (mode == GL_LINE_LOOP && count >= 2) submit_model_line(fetch_va_vert(get_idx(count - 1)), fetch_va_vert(get_idx(0)));
    } else if (mode == GL_TRIANGLES) {
        const Mat4& mvp = get_mvp();
        for (GLsizei i = 0; i + 2 < count; i += 3) {
            submit_xform_tri(xform_vert(mvp, fetch_va_vert(get_idx(i))),
                             xform_vert(mvp, fetch_va_vert(get_idx(i + 1))),
                             xform_vert(mvp, fetch_va_vert(get_idx(i + 2))));
        }
    } else if (mode == GL_TRIANGLE_STRIP) {
        if (count >= 3) {
            const Mat4& mvp = get_mvp();
            XformVert v0 = xform_vert(mvp, fetch_va_vert(get_idx(0)));
            XformVert v1 = xform_vert(mvp, fetch_va_vert(get_idx(1)));
            for (GLsizei i = 2; i < count; ++i) {
                const XformVert v2 = xform_vert(mvp, fetch_va_vert(get_idx(i)));
                if ((i & 1) == 0) submit_xform_tri(v0, v1, v2);
                else              submit_xform_tri(v1, v0, v2);
                v0 = v1; v1 = v2;
            }
        }
    } else if (mode == GL_TRIANGLE_FAN || mode == GL_POLYGON) {
        if (count >= 3) {
            const Mat4& mvp = get_mvp();
            const XformVert v0 = xform_vert(mvp, fetch_va_vert(get_idx(0)));
            XformVert prev = xform_vert(mvp, fetch_va_vert(get_idx(1)));
            for (GLsizei i = 2; i < count; ++i) {
                const XformVert cur = xform_vert(mvp, fetch_va_vert(get_idx(i)));
                submit_xform_tri(v0, prev, cur);
                prev = cur;
            }
        }
    } else if (mode == GL_QUADS) {
        const Mat4& mvp = get_mvp();
        for (GLsizei i = 0; i + 3 < count; i += 4) {
            const XformVert v0 = xform_vert(mvp, fetch_va_vert(get_idx(i)));
            const XformVert v1 = xform_vert(mvp, fetch_va_vert(get_idx(i + 1)));
            const XformVert v2 = xform_vert(mvp, fetch_va_vert(get_idx(i + 2)));
            const XformVert v3 = xform_vert(mvp, fetch_va_vert(get_idx(i + 3)));
            submit_xform_tri(v0, v1, v2);
            submit_xform_tri(v0, v2, v3);
        }
    }
}

void glDrawRangeElements(GLenum mode, GLuint /*start*/, GLuint /*end*/, GLsizei count, GLenum type, const void* indices) {
    glDrawElements(mode, count, type, indices);
}

GLuint glCreateShader(GLenum type) {
    GlContext& g = ctx();
    for (size_t i = 0u; i < kMaxGlShaders; ++i) {
        if (!g.shaders[i].allocated) {
            g.shaders[i] = GlShader{};
            g.shaders[i].allocated = true;
            g.shaders[i].type = type;
            return static_cast<GLuint>(i + 1u);
        }
    }
    return 0u;
}

void glShaderSource(GLuint shader, GLsizei count, const char* const* strings, const GLint* /*lengths*/) {
    if (shader == 0u || shader > kMaxGlShaders || !strings || count <= 0) return;
    GlShader& sh = ctx().shaders[shader - 1u];
    sh.uses_tex = false;
    sh.invert_rgb = false;
    for (GLsizei i = 0; i < count; ++i) {
        if (str_contains(strings[i], "texture2D") || str_contains(strings[i], "sampler2D")) sh.uses_tex = true;
        if (str_contains(strings[i], "1.0 -")) sh.invert_rgb = true;
    }
}

void glCompileShader(GLuint shader) {
    if (shader == 0u || shader > kMaxGlShaders) return;
    GlShader& sh = ctx().shaders[shader - 1u];
    gpu::core::ir::IrModule mod{};
    const gpu::core::FixedFuncKey key{true, sh.uses_tex, true, true};
    if (sh.type == GL_VERTEX_SHADER) {
        gpu::core::ir::lower_fixed_func_vs(key, mod);
    } else {
        gpu::core::ir::lower_fixed_func_fs(key, mod);
        if (sh.invert_rgb && mod.inst_count > 0u) {
            const uint16_t last = static_cast<uint16_t>(mod.inst_count - 1u);
            if (mod.insts[last].op == gpu::core::ir::IrOp::kStoreOut) {
                const uint16_t orig = mod.insts[last].src[0];
                const uint8_t slot = mod.insts[last].slot;
                mod.inst_count = last;
                const uint16_t one = mod.emit_const(1.0f, 1.0f, 1.0f, 1.0f);
                const uint16_t inv = mod.emit_binop(gpu::core::ir::IrOp::kSub, one, orig);
                mod.emit_store_out(slot, inv);
            }
        }
    }
    gpu::core::ir::optimize(mod);
    sh.tgsi_len = gpu::core::ir::emit_tgsi(mod, sh.tgsi, sizeof(sh.tgsi));
    sh.compiled = (sh.tgsi_len > 0u);
}

GLuint glCreateProgram() {
    GlContext& g = ctx();
    for (size_t i = 0u; i < kMaxGlPrograms; ++i) {
        if (!g.programs[i].allocated) {
            g.programs[i] = GlProgram{true, false, 0u, 0u, 0u};
            return static_cast<GLuint>(i + 1u);
        }
    }
    return 0u;
}

void glAttachShader(GLuint program, GLuint shader) {
    if (program == 0u || program > kMaxGlPrograms || shader == 0u || shader > kMaxGlShaders) return;
    GlProgram& pr = ctx().programs[program - 1u];
    if (ctx().shaders[shader - 1u].type == GL_VERTEX_SHADER) pr.vs_id = shader;
    else pr.fs_id = shader;
}

void glLinkProgram(GLuint program) {
    GlContext& g = ctx();
    if (program == 0u || program > kMaxGlPrograms) return;
    GlProgram& pr = g.programs[program - 1u];
    if (pr.fs_id > 0u && pr.fs_id <= kMaxGlShaders && g.shaders[pr.fs_id - 1u].compiled) {
        const GlShader& fs = g.shaders[pr.fs_id - 1u];
        const uint32_t gpu_id = g.next_gpu_shader_id++;
        const uint32_t twords = static_cast<uint32_t>((fs.tgsi_len + 3u) / 4u);
        flush_tris();
        cs_reserve((4u + twords) * 4u);
        cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dCreateShader, static_cast<uint16_t>(4u + twords)));
        cs_push(gpu_id);
        cs_push(1u);
        cs_push(static_cast<uint32_t>(fs.tgsi_len));
        for (uint32_t w = 0u; w < twords; ++w) {
            uint32_t v = 0u;
            for (uint32_t b = 0u; b < 4u; ++b) {
                const size_t idx = static_cast<size_t>(w) * 4u + b;
                if (idx < fs.tgsi_len) v |= static_cast<uint32_t>(static_cast<uint8_t>(fs.tgsi[idx])) << (b * 8u);
            }
            cs_push(v);
        }
        flush_cs();
        pr.gpu_fs_id = gpu_id;
        pr.linked = true;
    }
}

void glUseProgram(GLuint program) {
    GlContext& g = ctx();
    flush_tris();
    g.active_prog = program;
    uint32_t gpu_id = 0u;
    if (program > 0u && program <= kMaxGlPrograms && g.programs[program - 1u].linked) {
        gpu_id = g.programs[program - 1u].gpu_fs_id;
    }
    cs_reserve(12u);
    cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::k3dBindShader, 3u));
    cs_push(1u);
    cs_push(gpu_id);
}

void glDeleteShader(GLuint shader) {
    if (shader == 0u || shader > kMaxGlShaders) return;
    ctx().shaders[shader - 1u] = GlShader{};
}

void glGetShaderiv(GLuint shader, GLenum pname, GLint* params) {
    if (!params || shader == 0u || shader > kMaxGlShaders) return;
    const GlShader& sh = ctx().shaders[shader - 1u];
    if (pname == GL_COMPILE_STATUS) *params = sh.compiled ? GL_TRUE : GL_FALSE;
    else *params = 0;
}

void glDeleteProgram(GLuint program) {
    GlContext& g = ctx();
    if (program == 0u || program > kMaxGlPrograms) return;
    if (g.active_prog == program) glUseProgram(0u);
    g.programs[program - 1u] = GlProgram{};
}

void glGetProgramiv(GLuint program, GLenum pname, GLint* params) {
    if (!params || program == 0u || program > kMaxGlPrograms) return;
    const GlProgram& pr = ctx().programs[program - 1u];
    if (pname == GL_LINK_STATUS) *params = pr.linked ? GL_TRUE : GL_FALSE;
    else *params = 0;
}

// --- Framebuffer Objects (GL_EXT_framebuffer_object) ---

void glGenFramebuffers(GLsizei n, GLuint* framebuffers) {
    if (!framebuffers || n <= 0) return;
    GlContext& g = ctx();
    for (GLsizei i = 0; i < n; ++i) {
        GLuint id = 0u;
        for (size_t s = 0u; s < kMaxGlFbos; ++s) {
            if (!g.fbos[s].allocated) {
                g.fbos[s] = GlFbo{true, 0u};
                id = static_cast<GLuint>(s + 1u);
                break;
            }
        }
        framebuffers[i] = id;
    }
}

void glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers) {
    if (!framebuffers || n <= 0) return;
    GlContext& g = ctx();
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = framebuffers[i];
        if (id > 0u && id <= kMaxGlFbos) {
            if (g.bound_fbo == id) { flush_tris(); flush_cs(); g.bound_fbo = 0u; }
            g.fbos[id - 1u] = GlFbo{};
        }
    }
}

void glBindFramebuffer(GLenum target, GLuint framebuffer) {
    if (target != GL_FRAMEBUFFER) { set_err(GL_INVALID_ENUM); return; }
    GlContext& g = ctx();
    if (framebuffer > kMaxGlFbos || (framebuffer > 0u && !g.fbos[framebuffer - 1u].allocated)) {
        set_err(GL_INVALID_OPERATION);
        return;
    }
    if (g.bound_fbo == framebuffer) return;
    flush_tris();
    flush_cs();
    g.bound_fbo = framebuffer;
    g.state_dirty = true;
}

void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level) {
    if (target != GL_FRAMEBUFFER || attachment != GL_COLOR_ATTACHMENT0 || textarget != GL_TEXTURE_2D || level != 0) {
        set_err(GL_INVALID_ENUM);
        return;
    }
    GlContext& g = ctx();
    if (g.bound_fbo == 0u || g.bound_fbo > kMaxGlFbos || !g.fbos[g.bound_fbo - 1u].allocated) {
        set_err(GL_INVALID_OPERATION);
        return;
    }
    if (texture > kMaxGlTextures) { set_err(GL_INVALID_VALUE); return; }
    flush_tris();
    flush_cs();
    g.fbos[g.bound_fbo - 1u].color_tex = texture;
    g.state_dirty = true;
}

GLenum glCheckFramebufferStatus(GLenum target) {
    if (target != GL_FRAMEBUFFER) { set_err(GL_INVALID_ENUM); return 0u; }
    const GlContext& g = ctx();
    if (g.bound_fbo == 0u) return GL_FRAMEBUFFER_COMPLETE;
    if (g.bound_fbo > kMaxGlFbos || !g.fbos[g.bound_fbo - 1u].allocated) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
    const uint32_t t = g.fbos[g.bound_fbo - 1u].color_tex;
    if (t == 0u || t > kMaxGlTextures || g.textures[t - 1u].gem_handle == 0u) {
        return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
    }
    return GL_FRAMEBUFFER_COMPLETE;
}

// --- GL 1.4 & GL 1.5 Entry Points ---

void glSecondaryColor3f(GLfloat r, GLfloat g_c, GLfloat b) {
    GlContext& g = ctx();
    g.cur_sec_r = clamp01(r);
    g.cur_sec_g = clamp01(g_c);
    g.cur_sec_b = clamp01(b);
}

void glSecondaryColor3fv(const GLfloat* v) {
    if (v) glSecondaryColor3f(v[0], v[1], v[2]);
}

void glSecondaryColorPointer(GLint /*size*/, GLenum /*type*/, GLsizei /*stride*/, const void* /*ptr*/) {}

void glFogCoordf(GLfloat coord) { ctx().cur_fog_coord = coord; }
void glFogCoordfv(const GLfloat* coord) { if (coord) ctx().cur_fog_coord = *coord; }
void glFogCoordPointer(GLenum /*type*/, GLsizei /*stride*/, const void* /*ptr*/) {}

void glMultiDrawArrays(GLenum mode, const GLint* first, const GLsizei* count, GLsizei drawcount) {
    if (!first || !count || drawcount <= 0) return;
    for (GLsizei i = 0; i < drawcount; ++i) {
        if (count[i] > 0) glDrawArrays(mode, first[i], count[i]);
    }
}

void glMultiDrawElements(GLenum mode, const GLsizei* count, GLenum type, const void* const* indices, GLsizei drawcount) {
    if (!count || !indices || drawcount <= 0) return;
    for (GLsizei i = 0; i < drawcount; ++i) {
        if (count[i] > 0) glDrawElements(mode, count[i], type, indices[i]);
    }
}

void glPointParameterf(GLenum pname, GLfloat param) {
    GlContext& g = ctx();
    if (pname == GL_POINT_SIZE_MIN) g.point_size_min = param;
    else if (pname == GL_POINT_SIZE_MAX) g.point_size_max = param;
    else if (pname == GL_POINT_FADE_THRESHOLD_SIZE) g.point_fade_thresh = param;
}

void glPointParameterfv(GLenum pname, const GLfloat* params) {
    if (!params) return;
    if (pname == GL_POINT_DISTANCE_ATTENUATION) {
        ctx().point_atten[0] = params[0];
        ctx().point_atten[1] = params[1];
        ctx().point_atten[2] = params[2];
    } else {
        glPointParameterf(pname, params[0]);
    }
}

GLboolean glIsBuffer(GLuint buffer) {
    return (buffer > 0u && buffer <= kMaxGlBuffers && ctx().buffers[buffer - 1u].allocated) ? GL_TRUE : GL_FALSE;
}

void glGetBufferSubData(GLenum target, ptrdiff_t offset, ptrdiff_t size, void* data) {
    if (!data || offset < 0 || size <= 0) return;
    GlContext& g = ctx();
    const uint32_t bid = (target == GL_ARRAY_BUFFER) ? g.bound_vbo : g.bound_ibo;
    if (bid == 0u || bid > kMaxGlBuffers) return;
    const GlBuffer& b = g.buffers[bid - 1u];
    if (!b.allocated || !b.ptr || static_cast<size_t>(offset) >= b.size) return;
    size_t n = static_cast<size_t>(size);
    if (n > b.size - static_cast<size_t>(offset)) n = b.size - static_cast<size_t>(offset);
    auto* dst = static_cast<uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) dst[i] = b.ptr[static_cast<size_t>(offset) + i];
}

void glGetBufferParameteriv(GLenum target, GLenum pname, GLint* params) {
    if (!params) return;
    GlContext& g = ctx();
    const uint32_t bid = (target == GL_ARRAY_BUFFER) ? g.bound_vbo : g.bound_ibo;
    if (bid == 0u || bid > kMaxGlBuffers || !g.buffers[bid - 1u].allocated) { *params = 0; return; }
    if (pname == GL_BUFFER_SIZE) *params = static_cast<GLint>(g.buffers[bid - 1u].size);
    else if (pname == GL_BUFFER_USAGE) *params = static_cast<GLint>(g.buffers[bid - 1u].usage);
}

void glGenQueries(GLsizei n, GLuint* ids) {
    if (!ids || n <= 0) return;
    GlContext& g = ctx();
    GLsizei out = 0;
    for (size_t i = 0; i < kMaxGlQueries && out < n; ++i) {
        if (!g.queries[i].allocated) {
            g.queries[i] = GlQuery{true, false, false, 0u};
            ids[out++] = static_cast<GLuint>(i + 1u);
        }
    }
}

void glDeleteQueries(GLsizei n, const GLuint* ids) {
    if (!ids || n <= 0) return;
    GlContext& g = ctx();
    for (GLsizei i = 0; i < n; ++i) {
        if (ids[i] > 0u && ids[i] <= kMaxGlQueries) {
            g.queries[ids[i] - 1u] = GlQuery{};
            if (g.active_query == ids[i]) g.active_query = 0u;
        }
    }
}

GLboolean glIsQuery(GLuint id) {
    return (id > 0u && id <= kMaxGlQueries && ctx().queries[id - 1u].allocated) ? GL_TRUE : GL_FALSE;
}

void glBeginQuery(GLenum target, GLuint id) {
    if (target != GL_SAMPLES_PASSED || id == 0u || id > kMaxGlQueries) { set_err(GL_INVALID_OPERATION); return; }
    GlContext& g = ctx();
    g.queries[id - 1u].allocated = true;
    g.queries[id - 1u].active = true;
    g.queries[id - 1u].ready = false;
    g.queries[id - 1u].samples = 0u;
    g.active_query = id;
}

void glEndQuery(GLenum target) {
    if (target != GL_SAMPLES_PASSED) { set_err(GL_INVALID_ENUM); return; }
    GlContext& g = ctx();
    if (g.active_query > 0u && g.active_query <= kMaxGlQueries) {
        flush_tris();
        g.queries[g.active_query - 1u].active = false;
        g.queries[g.active_query - 1u].ready = true;
        g.active_query = 0u;
    }
}

void glGetQueryObjectiv(GLuint id, GLenum pname, GLint* params) {
    if (!params || id == 0u || id > kMaxGlQueries) return;
    const GlQuery& q = ctx().queries[id - 1u];
    if (pname == GL_QUERY_RESULT) *params = static_cast<GLint>(q.samples);
    else if (pname == GL_QUERY_RESULT_AVAILABLE) *params = q.ready ? GL_TRUE : GL_FALSE;
}

void glGetQueryObjectuiv(GLuint id, GLenum pname, GLuint* params) {
    if (!params || id == 0u || id > kMaxGlQueries) return;
    const GlQuery& q = ctx().queries[id - 1u];
    if (pname == GL_QUERY_RESULT) *params = q.samples;
    else if (pname == GL_QUERY_RESULT_AVAILABLE) *params = q.ready ? GL_TRUE : GL_FALSE;
}

void glPolygonOffset(GLfloat /*factor*/, GLfloat /*units*/) {}
void glDrawBuffer(GLenum /*mode*/) {}
void glReadBuffer(GLenum /*mode*/) {}
void glGenerateMipmap(GLenum /*target*/) {}
void glCopyTexSubImage2D(GLenum /*target*/, GLint /*level*/, GLint /*xoffset*/, GLint /*yoffset*/,
                         GLint /*x*/, GLint /*y*/, GLsizei /*width*/, GLsizei /*height*/) {}

void glGetTexParameterfv(GLenum target, GLenum pname, GLfloat* params) {
    if (!params || target != GL_TEXTURE_2D) return;
    const GlContext& g = ctx();
    const uint32_t btex = g.tex_units[g.active_tex_unit].bound_tex;
    if (btex == 0u || btex > kMaxGlTextures) { *params = 0.0f; return; }
    const GlTexture& t = g.textures[btex - 1u];
    if (pname == GL_TEXTURE_WRAP_S)          *params = static_cast<float>(t.wrap_s);
    else if (pname == GL_TEXTURE_WRAP_T)     *params = static_cast<float>(t.wrap_t);
    else if (pname == GL_TEXTURE_MIN_FILTER) *params = static_cast<float>(t.min_filter);
    else if (pname == GL_TEXTURE_MAG_FILTER) *params = static_cast<float>(t.mag_filter);
    else if (pname == GL_TEXTURE_MAX_ANISOTROPY_EXT) *params = 1.0f;
    else *params = 0.0f;
}

void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                  GLenum format, GLenum /*type*/, GLvoid* pixels) {
    if (!pixels || width <= 0 || height <= 0) return;
    GlContext& g = ctx();
    if (!g.ready || g.shm_buf == nullptr) return;
    flush_tris();
    flush_cs();

    const size_t bpp = (format == GL_RGB || format == GL_BGR) ? 3u : 4u;
    auto* dst = reinterpret_cast<uint8_t*>(pixels);
    const uint32_t max_tile_w = static_cast<uint32_t>((kGlShmBytes - 128u) / 4u);
    if (max_tile_w == 0u) return;
    const uint32_t tile_w = (static_cast<uint32_t>(width) <= max_tile_w)
        ? static_cast<uint32_t>(width) : max_tile_w;
    const size_t max_rows = (kGlShmBytes - 128u) / (static_cast<size_t>(tile_w) * 4u);
    const uint32_t strip_h = (max_rows > 0u) ? static_cast<uint32_t>(max_rows) : 1u;

    // OpenGL glReadPixels y=0 is bottom of framebuffer; VRAM y=0 is top.
    const uint32_t fb_w = active_fb_width(g);
    const uint32_t fb_h = active_fb_height(g);
    const uint32_t col_bo = active_color_bo(g);
    const uint32_t target = (col_bo != 0u) ? col_bo : abi::kDrmHandleScanout;
    for (GLsizei row0 = 0; row0 < height; row0 += static_cast<GLsizei>(strip_h)) {
        const uint32_t rh = (row0 + static_cast<GLsizei>(strip_h) <= height)
            ? strip_h : static_cast<uint32_t>(height - row0);
        // Bottom-up strip [row0 .. row0+rh) maps to top-down VRAM rows [vram_y .. vram_y+rh).
        const int32_t vram_y = static_cast<int32_t>(fb_h) - (y + row0 + static_cast<int32_t>(rh));
        if (vram_y < 0 || static_cast<uint32_t>(vram_y) >= fb_h) {
            continue;
        }
        for (GLsizei col0 = 0; col0 < width; col0 += static_cast<GLsizei>(tile_w)) {
            const uint32_t rw = (col0 + static_cast<GLsizei>(tile_w) <= width)
                ? tile_w : static_cast<uint32_t>(width - col0);
            const int32_t vram_x = x + col0;
            if (vram_x < 0 || static_cast<uint32_t>(vram_x) >= fb_w) {
                continue;
            }
            abi::DrmReq rp{};
            rp.op = static_cast<uint32_t>(abi::DrmOp::kReadPixels);
            rp.handle = target;
            rp.x = static_cast<uint32_t>(vram_x);
            rp.y = static_cast<uint32_t>(vram_y);
            rp.width = rw;
            rp.height = rh;
            rp.cs_shm_id = g.shm_id;
            rp.cs_shm_off = 128u;
            rp.cs_bytes = rw * rh * 4u;
            abi::DrmResp resp{};
            if (!drm_call(rp, &resp) || resp.status != 0) continue;

            const auto* src = reinterpret_cast<const uint32_t*>(g.shm_buf + 128u);
            const uint32_t copy_w = (resp.width <= rw) ? resp.width : rw;
            for (uint32_t r = 0; r < rh; ++r) {
                // VRAM row r corresponds to OpenGL row (row0 + (rh - 1 - r))
                const size_t gl_row = static_cast<size_t>(row0) + static_cast<size_t>(rh - 1u - r);
                uint8_t* drow = dst + (gl_row * static_cast<size_t>(width) + static_cast<size_t>(col0)) * bpp;
                const uint32_t* srow = src + static_cast<size_t>(r) * static_cast<size_t>(resp.width);
                for (uint32_t c = 0; c < copy_w; ++c) {
                    const uint32_t px = srow[c];
                    const uint8_t cr = static_cast<uint8_t>((px >> 16) & 0xFFu);
                    const uint8_t cg = static_cast<uint8_t>((px >> 8) & 0xFFu);
                    const uint8_t cb = static_cast<uint8_t>(px & 0xFFu);
                    if (format == GL_RGB) {
                        drow[c * 3u + 0u] = cr; drow[c * 3u + 1u] = cg; drow[c * 3u + 2u] = cb;
                    } else if (format == GL_BGR) {
                        drow[c * 3u + 0u] = cb; drow[c * 3u + 1u] = cg; drow[c * 3u + 2u] = cr;
                    } else if (format == GL_BGRA) {
                        drow[c * 4u + 0u] = cb; drow[c * 4u + 1u] = cg; drow[c * 4u + 2u] = cr; drow[c * 4u + 3u] = 255u;
                    } else { // GL_RGBA
                        drow[c * 4u + 0u] = cr; drow[c * 4u + 1u] = cg; drow[c * 4u + 2u] = cb; drow[c * 4u + 3u] = 255u;
                    }
                }
            }
        }
    }
}

GLvoid* glMapBuffer(GLenum target, GLenum /*access*/) {
    GlContext& g = ctx();
    const uint32_t bid = (target == GL_ELEMENT_ARRAY_BUFFER) ? g.bound_ibo : g.bound_vbo;
    if (bid == 0u || bid > kMaxGlBuffers || !g.buffers[bid - 1u].allocated) return nullptr;
    return g.buffers[bid - 1u].ptr;
}

GLboolean glUnmapBuffer(GLenum target) {
    const GlContext& g = ctx();
    const uint32_t bid = (target == GL_ELEMENT_ARRAY_BUFFER) ? g.bound_ibo : g.bound_vbo;
    return (bid > 0u && bid <= kMaxGlBuffers && g.buffers[bid - 1u].allocated) ? GL_TRUE : GL_FALSE;
}

static bool gl_streq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) { if (*a++ != *b++) return false; }
    return *a == *b;
}

void* krnl_gl_get_proc_address(const char* name) {
    if (!name) return nullptr;
    if (gl_streq(name, "glActiveTexture") || gl_streq(name, "glActiveTextureARB"))
        return reinterpret_cast<void*>(&glActiveTexture);
    if (gl_streq(name, "glClientActiveTexture") || gl_streq(name, "glClientActiveTextureARB"))
        return reinterpret_cast<void*>(&glClientActiveTexture);
    if (gl_streq(name, "glMultiTexCoord2f") || gl_streq(name, "glMultiTexCoord2fARB"))
        return reinterpret_cast<void*>(&glMultiTexCoord2f);
    if (gl_streq(name, "glMultiTexCoord2fv") || gl_streq(name, "glMultiTexCoord2fvARB"))
        return reinterpret_cast<void*>(&glMultiTexCoord2fv);
    if (gl_streq(name, "glDrawRangeElements") || gl_streq(name, "glDrawRangeElementsEXT"))
        return reinterpret_cast<void*>(&glDrawRangeElements);
    if (gl_streq(name, "glGenBuffers") || gl_streq(name, "glGenBuffersARB"))
        return reinterpret_cast<void*>(&glGenBuffers);
    if (gl_streq(name, "glDeleteBuffers") || gl_streq(name, "glDeleteBuffersARB"))
        return reinterpret_cast<void*>(&glDeleteBuffers);
    if (gl_streq(name, "glBindBuffer") || gl_streq(name, "glBindBufferARB"))
        return reinterpret_cast<void*>(&glBindBuffer);
    if (gl_streq(name, "glBufferData") || gl_streq(name, "glBufferDataARB"))
        return reinterpret_cast<void*>(&glBufferData);
    if (gl_streq(name, "glBufferSubData") || gl_streq(name, "glBufferSubDataARB"))
        return reinterpret_cast<void*>(&glBufferSubData);
    if (gl_streq(name, "glMapBuffer") || gl_streq(name, "glMapBufferARB"))
        return reinterpret_cast<void*>(&glMapBuffer);
    if (gl_streq(name, "glUnmapBuffer") || gl_streq(name, "glUnmapBufferARB"))
        return reinterpret_cast<void*>(&glUnmapBuffer);
    if (gl_streq(name, "glIsBuffer") || gl_streq(name, "glIsBufferARB"))
        return reinterpret_cast<void*>(&glIsBuffer);
    if (gl_streq(name, "glCompressedTexImage2D"))
        return reinterpret_cast<void*>(&glCompressedTexImage2D);
    if (gl_streq(name, "glGenerateMipmap"))
        return reinterpret_cast<void*>(&glGenerateMipmap);
    if (gl_streq(name, "glGenFramebuffers") || gl_streq(name, "glGenFramebuffersEXT"))
        return reinterpret_cast<void*>(&glGenFramebuffers);
    if (gl_streq(name, "glDeleteFramebuffers") || gl_streq(name, "glDeleteFramebuffersEXT"))
        return reinterpret_cast<void*>(&glDeleteFramebuffers);
    if (gl_streq(name, "glBindFramebuffer") || gl_streq(name, "glBindFramebufferEXT"))
        return reinterpret_cast<void*>(&glBindFramebuffer);
    if (gl_streq(name, "glFramebufferTexture2D") || gl_streq(name, "glFramebufferTexture2DEXT"))
        return reinterpret_cast<void*>(&glFramebufferTexture2D);
    if (gl_streq(name, "glCheckFramebufferStatus") || gl_streq(name, "glCheckFramebufferStatusEXT"))
        return reinterpret_cast<void*>(&glCheckFramebufferStatus);
    if (gl_streq(name, "glCreateShader"))  return reinterpret_cast<void*>(&glCreateShader);
    if (gl_streq(name, "glShaderSource"))  return reinterpret_cast<void*>(&glShaderSource);
    if (gl_streq(name, "glCompileShader")) return reinterpret_cast<void*>(&glCompileShader);
    if (gl_streq(name, "glDeleteShader"))  return reinterpret_cast<void*>(&glDeleteShader);
    if (gl_streq(name, "glGetShaderiv"))   return reinterpret_cast<void*>(&glGetShaderiv);
    if (gl_streq(name, "glCreateProgram")) return reinterpret_cast<void*>(&glCreateProgram);
    if (gl_streq(name, "glAttachShader"))  return reinterpret_cast<void*>(&glAttachShader);
    if (gl_streq(name, "glLinkProgram"))   return reinterpret_cast<void*>(&glLinkProgram);
    if (gl_streq(name, "glUseProgram"))    return reinterpret_cast<void*>(&glUseProgram);
    if (gl_streq(name, "glDeleteProgram")) return reinterpret_cast<void*>(&glDeleteProgram);
    if (gl_streq(name, "glGetProgramiv"))  return reinterpret_cast<void*>(&glGetProgramiv);
    return nullptr;
}
