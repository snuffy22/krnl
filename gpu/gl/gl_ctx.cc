// OpenGL 1.3 client context, state machine, and DRM command submission
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gl/gl_ctx_int.h"
#include "common/gpu_card.h"

extern "C" [[gnu::weak]] char* getenv(const char* name);

namespace glint {

alignas(GlContext) uint8_t g_gl_storage[sizeof(GlContext)];

// Heap-owned so no exit-time destructor is needed; both outlive context re-creation.
gpu::Vec<DisplayList>* g_dlists = nullptr;
DlBlock* g_dl_free = nullptr;

void set_err(GLenum e, const char* where) {
    GlContext& g = ctx();
    if (g.lost) e = GL_CONTEXT_LOST;
    if (g.last_error == GL_NO_ERROR || (g.no_error && e == GL_OUT_OF_MEMORY)) g.last_error = e;
    if (g.debug_output) debug_error(e, where);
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

void release_list(DisplayList& dl) {
    for (DlBlock* b = dl.first; b; b = b->next) {
        for (size_t i = 0; i < b->count; ++i) {
            DlOp& op = b->ops[i];
            if (!op.blob) continue;
            if (op.kind == DlOpKind::kDrawList) release_list(*static_cast<DisplayList*>(op.blob));
            if (op.kind == DlOpKind::kBegin && ctx().ready) gem_close(static_cast<DlMesh*>(op.blob)->handle);
            usr::free(op.blob);
            op.blob = nullptr;
        }
    }
    if (dl.first) {
        dl.last->next = g_dl_free;
        g_dl_free = dl.first;
    }
    dl = {};
}

DisplayList* dlist(GLuint list) {
    return (g_dlists && list > 0u && list <= g_dlists->size()) ? &(*g_dlists)[list - 1u] : nullptr;
}

// Grows the name table to hold `count` names.
bool dlists_reserve(size_t count) {
    if (!g_dlists && !(g_dlists = gpu::make<gpu::Vec<DisplayList>>())) return false;
    return count <= g_dlists->size() || g_dlists->resize(count);
}

bool dl_record(const DlOp& op) {
    GlContext& g = ctx();
    if (!g.rec_list_id) return false;
    if (g.rec_failed) return !g.rec_exec;
    DisplayList& dl = g.recording;
    if (!dl.last || dl.last->count == kDlBlockOps) {
        DlBlock* block = g_dl_free;
        if (block) {
            g_dl_free = block->next;
        } else if (!(block = static_cast<DlBlock*>(usr::malloc(sizeof(DlBlock))))) {
            g.rec_failed = true;
            set_err(GL_OUT_OF_MEMORY);
            return !g.rec_exec;
        }
        block->count = 0;
        block->next = nullptr;
        if (dl.last) dl.last->next = block;
        else dl.first = block;
        dl.last = block;
    }
    dl.last->ops[dl.last->count++] = op;
    return !g.rec_exec;
}

bool dl_record_call(DlCall* call) {
    GlContext& g = ctx();
    if (!call && !g.rec_failed) {
        set_err(GL_OUT_OF_MEMORY);
        g.rec_failed = true;
    }
    if (!call || g.rec_failed) {
        if (call) usr::free(call);
        return !g.rec_exec;
    }
    const bool only = dl_record(DlOp{DlOpKind::kCall, 0u, {}, 0u, call});
    if (g.rec_failed) usr::free(call);
    return only;
}

// Vertex-array draws compile to Begin/ArrayElement/End in a nested list: the arrays are read now (GL 2.1
// section 5.4); the nested list runs as one command that is illegal inside Begin/End.
bool dl_compile_draw(GLenum mode, GLsizei count, const GLint* first, GLenum type, const uint8_t* indices) {
    GlContext& g = ctx();
    if (!g.rec_list_id) return false;
    if (g.rec_failed) return !g.rec_exec;
    auto* sub = static_cast<DisplayList*>(usr::malloc(sizeof(DisplayList)));
    if (!sub) {
        g.rec_failed = true;
        set_err(GL_OUT_OF_MEMORY);
        return !g.rec_exec;
    }
    const DisplayList outer = g.recording;
    const bool exec = g.rec_exec;
    g.recording = {true, nullptr, nullptr}, g.rec_exec = false;
    glBegin(mode);
    for (GLsizei i = 0; i < count; ++i) {
        GLint idx = first ? *first + i : 0;
        if (!first && type == GL_UNSIGNED_BYTE) idx = indices[i];
        else if (!first && type == GL_UNSIGNED_SHORT) { uint16_t v; __builtin_memcpy(&v, indices + 2 * i, 2); idx = v; }
        else if (!first) { uint32_t v; __builtin_memcpy(&v, indices + 4 * i, 4); idx = static_cast<GLint>(v); }
        array_element(idx + (first ? 0 : g.base_vertex));
    }
    glEnd();
    *sub = g.recording;
    g.recording = outer, g.rec_exec = exec;
    if (!dl_record(DlOp{DlOpKind::kDrawList, mode, {}, 0u, sub}) && (g.rec_failed || !exec)) {
        release_list(*sub);
        usr::free(sub);
    }
    return !exec;
}

// Texture matrices exist for the GL_MAX_TEXTURE_COORDS coordinate units only (GL 2.1 section 2.11.2)
bool tex_matrix_ok() {
    const GlContext& g = ctx();
    if (g.mat_mode != GL_TEXTURE || g.active_tex_unit < kMaxTexCoords) return true;
    set_err(GL_INVALID_OPERATION);
    return false;
}

// Program matrix index of a GL_MATRIXi_ARB mode, -1 for other modes
int prog_matrix(GLenum mode) {
    return mode >= GL_MATRIX0_ARB && mode < GL_MATRIX0_ARB + kMaxProgramMatrices ? static_cast<int>(mode - GL_MATRIX0_ARB)
                                                                               : -1;
}

// State group of the current matrix stack
uint32_t mat_group() {
    const GlContext& g = ctx();
    return g.mat_mode == GL_PROJECTION ? kSgMatProj : g.mat_mode == GL_TEXTURE ? kSgMatTex
         : prog_matrix(g.mat_mode) >= 0 ? kSgArb : kSgMatMv;
}

Mat4& cur_matrix() {
    state_changed(mat_group());
    GlContext& g = ctx();
    if (g.mat_mode == GL_PROJECTION) return g.proj_stack[g.proj_top];
    if (const int i = prog_matrix(g.mat_mode); i >= 0) return g.prog_stack[i][g.prog_top[i]];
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

// Evaluate GL 1.1 lighting and per-unit texture matrices on a model-space vertex; fog and colour sum are per fragment
// (GL 2.1 3.9, 3.10), so neither touches the colour here.
GlImmVert shade_vertex(float x, float y, float z, float r, float g_c, float b, float a,
                       float nx, float ny, float nz, float u0, float v0, float u1, float v1) {
    GlContext& g = ctx();
    if (g.lighting_en) {
        const Mat4& mv = g.mv_stack[g.mv_top];
        const float ex = mv.m[0] * x + mv.m[4] * y + mv.m[8]  * z + mv.m[12];
        const float ey = mv.m[1] * x + mv.m[5] * y + mv.m[9]  * z + mv.m[13];
        const float ez = mv.m[2] * x + mv.m[6] * y + mv.m[10] * z + mv.m[14];
        const float enx = mv.m[0] * nx + mv.m[4] * ny + mv.m[8]  * nz;
        const float eny = mv.m[1] * nx + mv.m[5] * ny + mv.m[9]  * nz;
        const float enz = mv.m[2] * nx + mv.m[6] * ny + mv.m[10] * nz;
        const float nlen = usr::sqrtf(enx * enx + eny * eny + enz * enz);
        const float invn = (nlen > 1e-5f) ? (1.0f / nlen) : 1.0f;
        const float nnx = enx * invn, nny = eny * invn, nnz = enz * invn;

        const bool cm_amb = g.color_mat_en &&
            (g.color_mat_mode == GL_AMBIENT || g.color_mat_mode == GL_AMBIENT_AND_DIFFUSE);
        const bool cm_diff = g.color_mat_en &&
            (g.color_mat_mode == GL_DIFFUSE || g.color_mat_mode == GL_AMBIENT_AND_DIFFUSE);
        const bool cm_emis = g.color_mat_en && (g.color_mat_mode == GL_EMISSION);
        const float ma[3] = {cm_amb ? r : g.mat.amb[0],
                             cm_amb ? g_c : g.mat.amb[1],
                             cm_amb ? b : g.mat.amb[2]};
        const float md[3] = {cm_diff ? r : g.mat.diff[0],
                             cm_diff ? g_c : g.mat.diff[1],
                             cm_diff ? b : g.mat.diff[2]};
        const float me[3] = {cm_emis ? r : g.mat.emis[0],
                             cm_emis ? g_c : g.mat.emis[1],
                             cm_emis ? b : g.mat.emis[2]};

        float lr = me[0] + ma[0] * g.light_model_amb[0];
        float lg = me[1] + ma[1] * g.light_model_amb[1];
        float lb = me[2] + ma[2] * g.light_model_amb[2];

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
    return GlImmVert{x, y, z, 1.0f, r, g_c, b, a, tu0, tv0, tu1, tv1};
}

const uint8_t* resolve_vbo_elem(const void* ptr, uint32_t vbo_id, size_t idx, size_t stride, size_t elem_bytes) {
    if (vbo_id != 0u) {
        const GlBuffer* bop = find_buf(ctx(), vbo_id);
        if (!bop || !bop->ptr) return nullptr;
        glsl_buffer_sync(vbo_id);
        const GlBuffer& bo = *bop;
        const size_t off = static_cast<size_t>(reinterpret_cast<uintptr_t>(ptr));
        if (off > bo.size || idx > (bo.size - off) / (stride ? stride : 1u)) return nullptr;
        const size_t pos = off + idx * stride;
        if (pos > bo.size || elem_bytes > bo.size - pos) return nullptr;
        return bo.ptr + pos;
    }
    if (!ptr) return nullptr;
    return reinterpret_cast<const uint8_t*>(ptr) + idx * stride;
}

} // namespace glint

using namespace glint;

float max_point_size() {
    const GlContext& g = ctx();
    return g.glsl && g.pipe_caps.max_point_size ? __builtin_bit_cast(float, g.pipe_caps.max_point_size) : 64.0f;
}

bool glCreateContext() {
    return glCreateWindowContext(GL_TRUE, 0, 0);
}

GLboolean glCreateContextWithBuffering(GLboolean double_buffer) { return glCreateWindowContext(double_buffer, 0, 0); }

namespace {
bool g_win_alpha = true;
int  g_win_color_bpp = 0; // 0 = default (32), 16 = RGB565
int  g_win_depth_bits = 0; // 0 = default (24/Z24S8), 16 = Z16
char g_win_title[32] = "OpenGL";
VersionRequest g_attribs{1, 0, false, false}; // of the next context
bool g_debug = false, g_robust = false, g_lose = false, g_no_error = false;
} // namespace

void glContextDebug(GLboolean on) { g_debug = on != GL_FALSE; }
void glContextNoError(GLboolean on) { g_no_error = on != GL_FALSE; }
void glContextRobustness(GLboolean access, GLboolean lose_on_reset) { g_robust = access != GL_FALSE, g_lose = lose_on_reset != GL_FALSE; }


void glContextAttribs(GLint major, GLint minor, GLboolean core, GLboolean forward) {
    g_attribs = {major ? major : 1, minor, core != GL_FALSE, forward != GL_FALSE};
}

void glWindowAlpha(GLboolean alpha) { g_win_alpha = alpha != GL_FALSE; }
void glWindowBits(GLint color_bpp, GLint depth_bits) {
    g_win_color_bpp = (color_bpp == 16 || color_bpp == 32) ? static_cast<int>(color_bpp) : 0;
    g_win_depth_bits = (depth_bits == 16 || depth_bits == 24) ? static_cast<int>(depth_bits) : 0;
}
void glWindowTitle(const char* title) {
    size_t i = 0;
    if (title) {
        while (i + 1u < sizeof(g_win_title) && title[i] != '\0') { g_win_title[i] = title[i]; ++i; }
    }
    g_win_title[i] = '\0';
}
static bool wm_attach_slot(GlContext& g, uint32_t slot, uint32_t bo_handle);

// kFmtCap* of one pipe format before glsl_init; 0 when the pipe does not report them
static uint32_t pipe_fmt_caps_of(GlContext& g, abi::PipeFmt f) {
    constexpr uint32_t kOff = 128u;
    const uint32_t end = 4u + (static_cast<uint32_t>(f) + 1u) * 4u;
    abi::DrmReq r{};
    r.op = static_cast<uint32_t>(abi::DrmOp::kFormatCaps);
    r.cs_shm_id = static_cast<uint32_t>(g.shm_id), r.cs_shm_off = kOff, r.cs_bytes = end;
    abi::DrmResp resp{};
    if (f == abi::PipeFmt::kNone || !drm_call(r, &resp) || resp.size < end) return 0u;
    return abi::rd_le32(reinterpret_cast<const uint8_t*>(g.shm_buf) + kOff + end - 4u);
}

namespace glint {
void window_color_req(abi::DrmReq& gc, abi::Fmt2d f) {
    gc.bpp = f == abi::Fmt2d::kNative ? 32u : gpu::fmt2d(f).bpp;
    gc.fmt = static_cast<uint32_t>(f);
}

// Like a GLX visual of the screen's depth the window has its format where the pipe renders it, so it flips or
// copies without conversion; other ones present from 32 bits
abi::Fmt2d window_format(GlContext& g, abi::Fmt2d screen, int want_bpp) {
    if (want_bpp == 16 && (g.caps & abi::kDrmCapPipeHw) != 0u)
        return screen == abi::Fmt2d::kXrgb1555 ? screen : abi::Fmt2d::kRgb565;
    if (!want_bpp && !gpu::fmt2d_same_layout(screen, abi::Fmt2d::kXrgb8888) && (g.caps & abi::kDrmCapPipe) &&
        (pipe_fmt_caps_of(g, gpu::fmt2d_color(screen)) & abi::kFmtCapRender))
        return screen;
    return abi::Fmt2d::kNative;
}
} // namespace glint

static void wm_resize_buffers(GlContext& g, uint32_t new_w, uint32_t new_h) {
    if (!g.wm_active || new_w < 32u || new_h < 32u) return;
    if (new_w == g.win_w && new_h == g.win_h) return;
    const uint32_t bw = (new_w + 63u) & ~63u;
    const uint32_t bh = new_h;
    abi::DrmReq gc{};
    gc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
    gc.flags = abi::kGemFlagVram;
    gc.width = bw; gc.height = bh; gc.x = abi::kTexUseTarget;
    window_color_req(gc, g.win_fmt);
    abi::DrmResp r0{}, r1{};
    if (!drm_call(gc, &r0) || r0.handle == 0u) return;
    uint32_t new_bo0 = r0.handle, new_bo1 = r0.handle;
    if (g.double_buf) {
        if (drm_call(gc, &r1) && r1.handle != 0u) new_bo1 = r1.handle;
        else {
            abi::DrmReq cl{}; cl.op = static_cast<uint32_t>(abi::DrmOp::kGemClose); cl.handle = new_bo0;
            abi::DrmResp clr{}; (void)drm_call(cl, &clr);
            return;
        }
    }
    uint32_t new_z = 0u;
    if (g.z_bo != 0u) {
        abi::DrmReq zgc{};
        zgc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
        zgc.flags = abi::kGemFlagVram | (g.z_is_24s8 ? abi::kGemFlagDepth24S8 : abi::kGemFlagDepth);
        zgc.width = bw; zgc.height = bh; zgc.bpp = g.z_is_24s8 ? 32u : 16u; zgc.x = abi::kTexUseDepth;
        abi::DrmResp zr{};
        if (drm_call(zgc, &zr) && zr.handle != 0u) new_z = zr.handle;
    }
    if (!wm_attach_slot(g, 0u, new_bo0) || (g.double_buf && !wm_attach_slot(g, 1u, new_bo1))) {
        auto close_h = [](uint32_t h) {
            if (!h) return;
            abi::DrmReq cl{}; cl.op = static_cast<uint32_t>(abi::DrmOp::kGemClose); cl.handle = h;
            abi::DrmResp clr{}; (void)drm_call(cl, &clr);
        };
        close_h(new_bo0);
        if (new_bo1 != new_bo0) close_h(new_bo1);
        close_h(new_z);
        return;
    }
    auto close_old = [](uint32_t h) {
        if (!h || h == abi::kDrmHandleScanout) return;
        abi::DrmReq cl{}; cl.op = static_cast<uint32_t>(abi::DrmOp::kGemClose); cl.handle = h;
        abi::DrmResp clr{}; (void)drm_call(cl, &clr);
    };
    const uint32_t old0 = g.bo[0], old1 = g.double_buf ? g.bo[1] : 0u, oldz = g.z_bo;
    g.bo[0] = new_bo0;
    g.bo[1] = new_bo1;
    if (new_z != 0u) g.z_bo = new_z;
    g.win_w = new_w;
    g.win_h = new_h;
    g.width = bw;
    g.height = bh;
    g.vp = ViewportState{0.0f, 0.0f, static_cast<float>(g.win_w), static_cast<float>(g.win_h), 0.0f, 1.0f};
    g.sc_gl[0] = 0; g.sc_gl[1] = 0;
    g.sc_gl[2] = static_cast<int32_t>(g.win_w);
    g.sc_gl[3] = static_cast<int32_t>(g.win_h);
    views_init(g);
    fb_apply_coords();
    close_old(old0);
    if (old1 && old1 != old0) close_old(old1);
    if (new_z != 0u && oldz) close_old(oldz);
}

static void wm_pump_events(GlContext& g) {
    if (!g.ready || !g.wm_active || g.wm_fd < 0) return;
    if (!g.wm_shm_buf) {
        if (g.wm_shm_id <= 0) {
            g.wm_shm_id = usr::ring_call(g.ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096u, 0, 18));
        }
        if (g.wm_shm_id <= 0) return;
        g.wm_shm_buf = reinterpret_cast<uint8_t*>(usr::shm_map(g.ring, static_cast<uint32_t>(g.wm_shm_id), 4096u));
        if (!g.wm_shm_buf) return;
    }
    abi::Sqe rq = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(g.wm_fd), 0,
                                sizeof(abi::WmEvent) * 8u, 0, 19);
    rq.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
    rq.aux[0] = static_cast<uint32_t>(g.wm_shm_id);
    rq.aux[1] = 0u;
    const int32_t n = usr::call_service(g.ring, rq);
    const size_t cnt = (n > 0) ? static_cast<size_t>(n) / sizeof(abi::WmEvent) : 0u;
    abi::WmEvent tmp[8]{};
    if (cnt > 0u) __builtin_memcpy(tmp, g.wm_shm_buf, (cnt < 8u ? cnt : 8u) * sizeof(abi::WmEvent));
    uint32_t pending_rw = 0u, pending_rh = 0u;
    for (size_t i = 0; i < cnt && i < 8u; ++i) {
        if (static_cast<abi::WmEvType>(tmp[i].type) == abi::WmEvType::kResize && tmp[i].a > 0 && tmp[i].b > 0) {
            pending_rw = static_cast<uint32_t>(tmp[i].a);
            pending_rh = static_cast<uint32_t>(tmp[i].b);
        }
        if (static_cast<uint8_t>(g.wm_ev_tail - g.wm_ev_head) >= 16u) ++g.wm_ev_head;
        g.wm_ev_buf[g.wm_ev_tail & 15u] = tmp[i];
        ++g.wm_ev_tail;
    }
    if (pending_rw && pending_rh) wm_resize_buffers(g, pending_rw, pending_rh);
}

int glPollWmEvent(void* ev_out, unsigned int max_bytes) {
    GlContext& g = ctx();
    if (!g.ready || !g.wm_active || g.wm_fd < 0 || !ev_out || max_bytes < sizeof(abi::WmEvent)) return 0;
    wm_pump_events(g);
    size_t written = 0u;
    auto* dst = static_cast<char*>(ev_out);
    while (g.wm_ev_head != g.wm_ev_tail && written + sizeof(abi::WmEvent) <= max_bytes) {
        __builtin_memcpy(dst + written, &g.wm_ev_buf[g.wm_ev_head & 15u], sizeof(abi::WmEvent));
        ++g.wm_ev_head;
        written += sizeof(abi::WmEvent);
    }
    return static_cast<int>(written);
}

static int32_t wm_call(GlContext& g, const abi::WmReq& req, int32_t pass_fd = -1) {
    if (g.wm_fd < 0) return abi::kErrBadFd;
    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(g.wm_fd),
                                reinterpret_cast<uint64_t>(&req), sizeof(req), 0, 16);
    wr.flags = abi::kSqeFlagWaitReply;
    if (pass_fd >= 0) {
        wr.flags |= abi::kSqeFlagPassFd;
        wr.aux[2] = static_cast<uint32_t>(pass_fd);
    }
    int32_t r = abi::kErrAgain;
    while (r == abi::kErrAgain) r = usr::ring_call(g.ring, wr);
    return r;
}

void glWindowPointer(unsigned int flags, int x, int y, unsigned int width, unsigned int height) {
    GlContext& g = ctx();
    if (!g.ready || !g.wm_active || g.wm_fd < 0) return;
    abi::WmReq req{};
    req.op = static_cast<uint32_t>(abi::WmOp::kSetPointer);
    req.win_id = g.wm_win_id;
    req.flags = flags;
    req.x = x;
    req.y = y;
    req.width = width;
    req.height = height;
    (void)wm_call(g, req);
}

static bool wm_attach_slot(GlContext& g, uint32_t slot, uint32_t bo_handle) {
    const int32_t cap_fd = drm_export_bo(bo_handle);
    if (cap_fd < 0) return false;
    abi::WmReq areq{};
    areq.op = static_cast<uint32_t>(abi::WmOp::kAttachBuffer);
    areq.win_id = g.wm_win_id;
    areq.slot = slot;
    const int32_t r = wm_call(g, areq, cap_fd);
    usr::ring_call(g.ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cap_fd), 0, 0, 0, 17));
    return r == 0;
}

GLboolean glCreateWindowContext(GLboolean double_buffer, GLsizei win_w, GLsizei win_h) {
    for (size_t i = 0u; i < sizeof(GlContext); ++i) g_gl_storage[i] = 0u;
    if (g_dlists) {
        for (size_t i = 0; i < g_dlists->size(); ++i) release_list((*g_dlists)[i]);
        g_dlists->clear();
    }
    while (g_dl_free) {
        DlBlock* next = g_dl_free->next;
        usr::free(g_dl_free);
        g_dl_free = next;
    }

    GlContext& g = ctx();
    g.drm_fd = -1; g.shm_id = -1; g.wm_fd = -1; g.wm_shm_id = -1; g.wm_shm_buf = nullptr; g.wm_win_id = 0u; g.wm_active = false;
    g.up_id = 0, g.up_buf = nullptr, g.up_bytes = 0;
    g.bo[0] = g.bo[1] = abi::kDrmHandleScanout;
    g.clear_depth = 1.0f;
    g.depth_write = true;
    g.front_ccw = true;
    g.color_mask_all = true;
    g.cull_mode = CullMode::kBack;
    g.depth_func = GL_LESS;
    g.alpha_func = GL_ALWAYS;
    g.shade_model = GL_SMOOTH;
    g.poly_mode = GL_FILL;
    g.poly_mode_front = GL_FILL;
    g.poly_mode_back = GL_FILL;
    blend_init(g);
    g.provoking = GL_LAST_VERTEX_CONVENTION;
    g.patch_vertices = 3u;
    for (float& l : g.patch_levels) l = 1.0f;
    g.clamp_color[0] = GL_TRUE, g.clamp_color[1] = g.clamp_color[2] = GL_FIXED_ONLY;
    g.logic_op = GL_COPY;
    g.line_stipple_pattern = 0xffffu, g.line_stipple_factor = 1u;
    for (uint32_t& r : g.poly_stipple) r = 0xffffffffu;
    g.color_ctrl = GL_SINGLE_COLOR;
    g.color_mat_mode = GL_AMBIENT_AND_DIFFUSE;
    g.draw_bufs[0] = double_buffer ? GL_BACK : GL_FRONT;
    g.read_buffer = double_buffer ? GL_BACK : GL_FRONT;
    g.unpack_align = 4u;
    g.pack_align = 4u;
    g.point_size = 1.0f; g.line_width = 1.0f; g.sample_cov_val = 1.0f; g.sample_mask = ~0u; g.multisample_en = true;
    g.point_atten[0] = 1.0f, g.point_fade_thresh = 1.0f;
    g.mat_mode = GL_MODELVIEW;
    g.mvp_dirty = true;
    g.cull_face = GL_BACK;
    for (auto& a : g.attr_cur) a[3] = __builtin_bit_cast(uint32_t, 1.0f);
    attribs_init(g.attribs);
    g.cur_r = g.cur_g = g.cur_b = g.cur_a = 1.0f;
    g.cur_nz = 1.0f;
    g.edge_flag = true;
    g.cur_index = 1.0f, g.raster_index = 1.0f, g.index_mask = ~0u;
    for (float& s : g.px_scale) s = 1.0f;
    g.depth_scale = 1.0f;
    g.zoom_x = g.zoom_y = 1.0f;
    g.raster_pos[3] = 1.0f, g.raster_valid = true;
    for (auto& t : g.raster_tex) t[3] = 1.0f;
    for (float& c : g.raster_color) c = 1.0f;
    g.raster_color2[3] = 1.0f;
    // Initial array state (GL 2.1 tables 6.6 - 6.8)
    g.va_pos_sz = 4, g.va_col_sz = 4, g.va_sec_sz = 3;
    g.va_pos_type = g.va_col_type = g.va_norm_type = g.va_sec_type = g.va_fog_type = g.va_idx_type = GL_FLOAT;
    for (size_t u = 0u; u < kMaxTexUnits; ++u) {
        init_tex_unit(g.tex_units[u]);
        g.tex_units[u].tex_stack[0] = Mat4::identity();
        g.tex_units[u].va_uv_sz = 4, g.tex_units[u].va_uv_type = GL_FLOAT;
        for (uint32_t k = 0; k < kTgtCount; ++k) g.tex_units[u].bound[k] = kDefTex + k;
        for (uint32_t c = 0; c < 4; ++c) g.tex_units[u].gen_mode[c] = GL_EYE_LINEAR;
        g.tex_units[u].gen_obj[0][0] = g.tex_units[u].gen_eye[0][0] = 1.0f;
        g.tex_units[u].gen_obj[1][1] = g.tex_units[u].gen_eye[1][1] = 1.0f;
    }

    // Default GL 1.1 lighting, material, and fog state
    g.light_model_amb[0] = g.light_model_amb[1] = g.light_model_amb[2] = 0.2f; g.light_model_amb[3] = 1.0f;
    g.mat.amb[0] = g.mat.amb[1] = g.mat.amb[2] = 0.2f; g.mat.amb[3] = 1.0f;
    g.mat.diff[0] = g.mat.diff[1] = g.mat.diff[2] = 0.8f; g.mat.diff[3] = 1.0f;
    g.mat.spec[3] = g.mat.emis[3] = 1.0f;
    g.mat_back = g.mat;
    g.color_mat_face = GL_FRONT_AND_BACK;
    for (auto& l : g.lights) {
        l.pos[2] = l.eye_pos[2] = 1.0f;
        l.amb[3] = l.diff[3] = l.spec[3] = 1.0f;
        l.spot_dir[2] = -1.0f, l.spot_cutoff = 180.0f, l.att[0] = 1.0f;
    }
    g.lights[0].diff[0] = g.lights[0].diff[1] = g.lights[0].diff[2] = g.lights[0].diff[3] = 1.0f;
    g.lights[0].spec[0] = g.lights[0].spec[1] = g.lights[0].spec[2] = g.lights[0].spec[3] = 1.0f;
    g.fog_mode = GL_EXP; g.fog_density = 1.0f; g.fog_start = 0.0f; g.fog_end = 1.0f;
    g.fog_coord_src = GL_FRAGMENT_DEPTH;
    g.stencil_func = GL_ALWAYS; g.stencil_sfail = GL_KEEP; g.stencil_zfail = GL_KEEP; g.stencil_zpass = GL_KEEP;
    g.stencil_ref = 0u; g.stencil_mask = 0xFFu; g.stencil_writemask = 0xFFu; g.clear_stencil = 0u;
    g.stencil_back_func = GL_ALWAYS, g.stencil_back_sfail = g.stencil_back_zfail = g.stencil_back_zpass = GL_KEEP;
    g.stencil_back_ref = 0u, g.stencil_back_mask = g.stencil_back_writemask = 0xFFu;
    g.misc_caps = 1u; // GL_DITHER
    g.point_fade_thresh = g.point_atten[0] = 1.0f;
    g.grid1_n = g.grid2_n[0] = g.grid2_n[1] = 1u;
    g.grid1_u[1] = g.grid2_u[1] = g.grid2_v[1] = 1.0f;

    usr::ring_init(g.ring);
    // Display lists and GLSL objects live on the user heap; keep an application's own setup.
    usr::init_heap(&g.ring);
    if (!shm_reserve(kGlShmBytes)) return false;

    const uint32_t card = usr::gpu_card(g.ring);
    const usr::GpuPaths paths(card);
    int32_t fd = usr::p9_open(g.ring, paths.drm, abi::kOpenRead | abi::kOpenWrite);
    while (fd == abi::kErrAgain) fd = usr::p9_open(g.ring, paths.drm, abi::kOpenRead | abi::kOpenWrite);
    if (fd < 0) return false;
    g.drm_fd = fd;

    abi::DrmReq q{};
    q.op = static_cast<uint32_t>(abi::DrmOp::kGetResources);
    abi::DrmResp res{};
    if (!drm_call(q, &res)) return false;

    // Detect running desktop compositor (/wm/session) unless fullscreen override is requested. It composes on card 0.
    bool want_wm = card == 0;
    if (getenv) {
        if (const char* fs = getenv("KRNL_GL_FULLSCREEN"))
            if (fs[0] == '1' && fs[1] == '\0') want_wm = false;
    }
    if (want_wm) {
        int32_t wfd = usr::p9_open(g.ring, "/wm/session", abi::kOpenRead | abi::kOpenWrite);
        while (wfd == abi::kErrAgain) wfd = usr::p9_open(g.ring, "/wm/session", abi::kOpenRead | abi::kOpenWrite);
        if (wfd >= 0) {
            g.wm_fd = wfd;
            g.wm_active = true;
        }
    }

    // The window is the bottom left of buffers with the screen's pitch, so GL and buffer rows flip alike;
    // a window larger than the screen makes them larger, in width only with the pipe and in steps of 256 bytes
    bool wide = false, padded = false;
    if (g.wm_active) {
        uint32_t req_w = win_w > 0 ? static_cast<uint32_t>(win_w) : 0u;
        uint32_t req_h = win_h > 0 ? static_cast<uint32_t>(win_h) : 0u;
        if (req_w == 0u || req_h == 0u) {
            uint32_t def_w = (res.width > 96u) ? ((res.width - 64u) / 2u) : res.width;
            if (def_w > 512u) def_w = 512u;
            def_w = (def_w >= 64u) ? (def_w & ~63u) : 64u;
            uint32_t def_h = (res.height > 96u) ? (res.height - 80u) : res.height;
            if (def_h > 480u) def_h = 480u;
            if (def_h > def_w) def_h = def_w;
            if (req_w == 0u) req_w = def_w;
            if (req_h == 0u) req_h = def_h;
        }
        if (req_w > res.width) req_w = res.width;
        if (req_h > res.height) req_h = res.height;
        g.win_w = req_w;
        g.win_h = req_h;
        g.width = (req_w + 63u) & ~63u;
        g.height = req_h;
        abi::WmReq wreq{};
        wreq.op = static_cast<uint32_t>(abi::WmOp::kCreateWindow);
        wreq.width = g.win_w;
        wreq.height = g.win_h;
        wreq.flags = abi::kWmFlagOpaque;
        for (size_t i = 0; i + 1u < sizeof(wreq.title) && g_win_title[i] != '\0'; ++i) wreq.title[i] = g_win_title[i];
        const int32_t wid = wm_call(g, wreq);
        if (wid > 0) {
            g.wm_win_id = static_cast<uint32_t>(wid);
        } else {
            usr::ring_call(g.ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(g.wm_fd), 0, 0, 0, 21));
            g.wm_fd = -1;
            g.wm_active = false;
        }
    }
    if (!g.wm_active) {
        const uint32_t want_w = win_w > 0 ? static_cast<uint32_t>(win_w) : res.width;
        wide = want_w > res.width && want_w <= abi::kMaxTexDim && (res.caps & abi::kDrmCapPipe) != 0u;
        g.win_w = want_w < res.width || wide ? want_w : res.width;
        g.win_h = win_h > 0 ? static_cast<uint32_t>(win_h) : res.height;
        g.width = wide ? (want_w + 63u) & ~63u : res.width, g.height = g.win_h > res.height ? g.win_h : res.height;
        // Preserve the presentation origin. On Pineview a 4096-byte pitch
        // also stalls rendering to smaller windows even with ample VRAM.
        const bool pineview = !__builtin_memcmp(res.driver, "intel-pnv", sizeof("intel-pnv"));
        // RIVA uses local VRAM for textures as well as color and depth.
        // Keep the vertical origin, but avoid full-panel rows for a smaller window.
        const bool riva = !__builtin_memcmp(res.driver, "nv-riva", sizeof("nv-riva"));
        if (double_buffer && (res.caps & abi::kDrmCap3dAccel) && g.win_w < res.width &&
            (pineview || riva || res.size < uint64_t{res.pitch} * res.height * 4u)) {
            const uint32_t aligned = (g.win_w + 63u) & ~63u;
            if (aligned < res.width) g.width = aligned;
        }
    }
    g.caps   = res.caps;
    // Keep the 1024 visible pixels, but avoid a page-sized render pitch.
    // Only the private BO is wider. The window and the console stay packed.
    if (!g.wm_active && double_buffer && (res.caps & abi::kDrmCap3dAccel) &&
        !__builtin_memcmp(res.driver, "intel-pnv", sizeof("intel-pnv")) &&
        g.width == 1024 && res.width == 1024 && !wide) {
        g.width += 64;
        padded = true;
    }
    for (size_t i = 0; i < sizeof(g.driver); ++i) g.driver[i] = res.driver[i];
    g.vp = ViewportState{0.0f, static_cast<float>(g.height - g.win_h), static_cast<float>(g.win_w),
                         static_cast<float>(g.win_h), 0.0f, 1.0f};
    g.sc_gl[2] = static_cast<int32_t>(g.win_w), g.sc_gl[3] = static_cast<int32_t>(g.win_h);
    views_init(g);
    fb_apply_coords();
    g.mv_stack[0]   = Mat4::identity();
    for (uint32_t i = 0; i < kMaxProgramMatrices; ++i) g.prog_stack[i][0] = Mat4::identity(), g.prog_top[i] = 0;
    g.proj_stack[0] = Mat4::identity();

    int want_bpp = g_win_color_bpp;
    int want_depth = g_win_depth_bits;
    if (getenv) {
        if (const char* env = getenv("KRNL_GL_BPP")) {
            if (usr::str_eq(env, "16")) want_bpp = 16;
            else if (usr::str_eq(env, "32")) want_bpp = 32;
        }
        if (const char* env = getenv("KRNL_GL_DEPTH")) {
            if (usr::str_eq(env, "16")) want_depth = 16;
            else if (usr::str_eq(env, "24")) want_depth = 24;
        }
    }
    const auto screen = gpu::fmt2d_valid(static_cast<abi::Fmt2d>(res.shm_id)) ? static_cast<abi::Fmt2d>(res.shm_id) : abi::Fmt2d::kXrgb8888;
    const bool screen32 = gpu::fmt2d_same_layout(screen, abi::Fmt2d::kXrgb8888); // of the 32-bit default
    g.win_fmt = window_format(g, screen, want_bpp);
    const uint32_t color_bpp = g.win_fmt == abi::Fmt2d::kNative ? 32u : gpu::fmt2d(g.win_fmt).bpp;
    const bool screen_fmt = g.win_fmt == abi::Fmt2d::kNative ? screen32 : g.win_fmt == screen;

    abi::DrmReq gc{};
    gc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
    gc.width = g.width; gc.height = g.height;
    window_color_req(gc, g.win_fmt);
    // The BOs take turns as the back buffer. On a fixed scanout, drawing
    // into any of them must leave the displayed frame intact until kPresent.
    const bool accelerated = (g.caps & (abi::kDrmCap3dAccel | abi::kDrmCapPipeHw)) != 0u;
    // A window smaller than the screen is copied, as a flip would replace what is around it
    g.covers = !g.wm_active && g.win_w >= res.width && g.win_h >= res.height;
    // A partial window can have screen-sized backing buffers. Keep those
    // out of reserved scanout memory so the tile renderer can copy them.
    const bool scanout = !padded && !g.wm_active && screen_fmt && (g.covers || !(g.caps & abi::kDrmCapPrivateWindow));
    const bool direct = scanout && accelerated && !wide && (!double_buffer || (g.covers && (g.caps & abi::kDrmCapHwScanout)));
    // The framebuffer itself is linear: windows that flip leave it alone when others are faster
    const bool framebuffer = direct && !(double_buffer && (g.caps & abi::kDrmCapTileScanout));
    gc.flags = abi::kGemFlagVram | (framebuffer ? abi::kGemFlagScanout : 0u);
    gc.x = abi::kTexUseTarget | (scanout && (direct || (g.caps & abi::kDrmCapHwScanout)) ? abi::kTexUseScanout : 0u);
    abi::DrmResp r0{};
    bool allocated = drm_call(gc, &r0);
    // Another client may own the fixed scanout and the device may have no
    // spare VRAM. Present from a private color buffer in that case.
    if (!allocated && framebuffer && r0.status == abi::kErrNoMem) {
        gc.flags &= ~abi::kGemFlagScanout;
        gc.x = abi::kTexUseTarget;
        allocated = drm_call(gc, &r0);
    }
    if (allocated && r0.handle != 0u) {
        g.bo[0] = g.bo[1] = r0.handle;
        g.front_present = !g.wm_active && !(r0.caps & abi::kDrmCapBoScanout); // the screen may belong to another program
        gc.flags = abi::kGemFlagVram;
        abi::DrmResp r1{};
        if (double_buffer && drm_call(gc, &r1) && r1.handle != 0u) {
            g.bo[1] = r1.handle;
            g.double_buf = true;
        }
        if (g.wm_active) {
            const bool ok0 = wm_attach_slot(g, 0u, g.bo[0]);
            const bool ok1 = !g.double_buf || wm_attach_slot(g, 1u, g.bo[1]);
            if (!ok0 || !ok1) {
                abi::WmReq dreq{};
                dreq.op = static_cast<uint32_t>(abi::WmOp::kDestroyWindow);
                dreq.win_id = g.wm_win_id;
                (void)wm_call(g, dreq);
                usr::ring_call(g.ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(g.wm_fd), 0, 0, 0, 21));
                g.wm_fd = -1;
                g.wm_win_id = 0u;
                g.wm_active = false;
                g.front_present = !(r0.caps & abi::kDrmCapBoScanout);
            }
        }
    }
    // Z24S8 for hardware without 16-bit depth, and for the pipe, whose visual reports 24 depth and 8 stencil bits;
    // allow opting into 16-bit Z16 (halving depth bandwidth on retro GPUs) via glWindowBits() / KRNL_GL_DEPTH=16.
    constexpr uint32_t kPipeStencil = abi::kDrmCapPipe | abi::kDrmCapStencil;
    const bool z24 = (want_depth == 16 && !sw_display(g.caps))
        ? false
        : ((g.caps & abi::kDrmCapDepth24) != 0u || (g.caps & kPipeStencil) == kPipeStencil || sw_display(g.caps) ||
           ((g.caps & abi::kDrmCapPipe) && (pipe_fmt_caps_of(g, abi::PipeFmt::kZ24UnormS8Uint) & abi::kFmtCapRender)));
    abi::DrmReq zgc{};
    zgc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
    zgc.flags = abi::kGemFlagVram | (z24 ? abi::kGemFlagDepth24S8 : abi::kGemFlagDepth);
    zgc.width = g.width; zgc.height = g.height; zgc.bpp = z24 ? 32u : 16u; zgc.x = abi::kTexUseDepth;
    abi::DrmResp zr{};
    if (drm_call(zgc, &zr) && zr.handle != 0u) {
        g.z_bo = zr.handle;
        g.z_is_24s8 = z24;
    }

    // Allocate the optional third colour buffer last so a tight VRAM budget
    // never trades the depth buffer for queued presentation.
    // Another client may hold the fixed framebuffer. Private linear
    // scanout buffers can still flip, and glFlush still presents GL_FRONT.
    // The low-memory retry above drops the scanout hint.
    // Tiled mailbox drivers can flip private buffers. Keep the linear boot
    // framebuffer out of that rotation, including both deferred spares.
    const bool tiled_mailbox = direct && (g.caps & abi::kDrmCapTileScanout) && (g.caps & abi::kDrmCapMailbox);
    if (g.double_buf && (framebuffer || tiled_mailbox) && (gc.x & abi::kTexUseScanout) && (g.caps & abi::kDrmCapBufferedFlip)) {
        g.deferred_mailbox = (g.caps & abi::kDrmCapMailbox) != 0;
        abi::DrmResp spare{};
        if (!g.deferred_mailbox && drm_call(gc, &spare)) g.spare_bo = spare.handle;
    }
    g.padded_swap = padded && g.covers && g.double_buf && color_bpp == 32 && g.height == 600;
    g.cur_buf = g.double_buf ? 1u : 0u;
    g.ready = true;
    const VersionRequest want = g_attribs;
    g_attribs = {1, 0, false, false};
    g.core = want.major == 3 && want.minor == 1 ? want.forward : (want.major > 3 || (want.major == 3 && want.minor > 1)) && want.core;
    g.debug_ctx = g_debug, g_debug = false;
    if (g.debug_ctx) debug_enable(GL_DEBUG_OUTPUT, true);
    g.robust = g_robust, g.lose_on_reset = g_lose, g_robust = g_lose = false;
    g.no_error = g_no_error, g_no_error = false;
    // All rendering goes through the pipe
    if (!(g.caps & abi::kDrmCapPipe) || !glsl_init() || (g.no_error && (g.robust || g.debug_ctx)) ||
        (g.robust && !has_glsl(g)) || (g.lose_on_reset && !robust_init())) {
        glDestroyContext();
        return false;
    }
    if (!g.version) g.version = device_version();
    if (!choose_version(want)) {
        glDestroyContext();
        return false;
    }
    if (g.core) set_gl_cap(GL_POINT_SPRITE, true); // always on there
    // The pipe keeps alpha out of draws and blending; the fixed-function paths always have it
    g.win_rgb = window_rgb(g, g_win_alpha);
    g.point_size_max = max_point_size();
    return true;
}

void glDestroyContext() {
    GlContext& g = ctx();
    if (!g.ready) return;
    g.lost = false;
    if (g_dlists) {
        for (auto& dl : *g_dlists) release_list(dl);
        g_dlists->clear();
    }
    glsl_shutdown();
    flush_cs(true);

    if (g.wm_active) {
        abi::WmReq dreq{};
        dreq.op = static_cast<uint32_t>(abi::WmOp::kDestroyWindow);
        dreq.win_id = g.wm_win_id;
        (void)wm_call(g, dreq);
        usr::ring_call(g.ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(g.wm_fd), 0, 0, 0, 21));
        g.wm_fd = -1;
        g.wm_win_id = 0u;
        g.wm_active = false;
    } else {
        abi::DrmReq pf{};
        pf.op = static_cast<uint32_t>(abi::DrmOp::kPageFlip);
        pf.handle = abi::kDrmHandleScanout;
        abi::DrmResp pfr{};
        drm_call(pf, &pfr);
    }

    auto close_bo = [](uint32_t h) {
        if (h == 0u || h == abi::kDrmHandleScanout) return;
        abi::DrmReq cl{};
        cl.op = static_cast<uint32_t>(abi::DrmOp::kGemClose);
        cl.handle = h;
        abi::DrmResp clr{};
        drm_call(cl, &clr);
    };
    fb_release_all();
    for (GlTexture& t : g.def_tex) t = {};
    g.buffers.each([](uint32_t, GlBuffer& b) { buffer_release(b.ptr), usr::free(b.seen); });
    g.textures.release();
    g.buffers.release();
    g.buf_names.release();
    g.queries.release();
    g.syncs.release(), g.pipelines.release(), xfb_release();
    for (size_t i = 0; i < g.attrib_stack.count; ++i)
        for (DynArray<float>& pm : g.attrib_stack[i].pixel_maps) pm.release();
    g.attrib_stack.release();
    g.client_attrib_stack.release();
    vao_release();
    g.extensions.release();
    for (auto& m : g.pixel_maps) m.release();
    comp_release();
    for (uint32_t i = 0; i < kEvalMaps; ++i) g.eval1[i].pts.release(), g.eval2[i].pts.release();
    g.accum.release();
    g.names.release(), g.fb_verts.release();
    debug_release();
    close_bo(g.z_bo);
    close_bo(g.render_spare);
    close_bo(g.mailbox_bo);
    close_bo(g.spare_bo);
    if (g.double_buf) close_bo(g.bo[1]);
    close_bo(g.bo[0]);
    drm_release_cs();

    if (g.wm_shm_id > 0) {
        (void)usr::shm_unmap(g.ring, static_cast<uint32_t>(g.wm_shm_id));
        g.wm_shm_id = -1;
        g.wm_shm_buf = nullptr;
    }
    if (g.wm_fd >= 0) {
        usr::ring_call(g.ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(g.wm_fd), 0, 0, 0, 21));
        g.wm_fd = -1;
    }
    usr::ring_call(g.ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(g.drm_fd), 0, 0, 0, 20));
    g.ready = false;
}

// The rectangle of kPresent
void glint::push_window(const GlContext& g) {
    cs_push(0u), cs_push(g.covers ? 0u : g.height - g.win_h);
    cs_push(g.covers ? 0u : g.win_w), cs_push(g.covers ? 0u : g.win_h);
}

void glSwapBuffers(bool vsync) {
    state_changed(kSgFrag);
    GlContext& g = ctx();
    if (!g.ready) return;
    if (g.wm_active) {
        flush_cs(true);
        abi::WmReq creq{};
        creq.op = static_cast<uint32_t>(abi::WmOp::kCommit);
        creq.win_id = g.wm_win_id;
        creq.slot = g.cur_buf;
        (void)wm_call(g, creq);
        ++g.swaps;
        if (g.double_buf) g.cur_buf ^= 1u;
        wm_pump_events(g);
        return;
    }
    // Defer the extra private target until a synchronized swap is requested.
    if (vsync && g.padded_swap && !g.spare_bo) {
        abi::DrmReq gc{};
        gc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
        gc.width = g.width; gc.height = g.height; gc.bpp = 32;
        gc.flags = abi::kGemFlagVram;
        gc.x = abi::kTexUseTarget;
        abi::DrmResp spare{};
        if (drm_call(gc, &spare) && spare.handle) g.spare_bo = spare.handle;
        else g.padded_swap = false;
    }
    if (!vsync && g.deferred_mailbox) {
        // Require real scanout storage. A private fallback cannot be flipped.
        g.deferred_mailbox = false;
        abi::DrmReq gc{};
        gc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
        gc.width = g.width; gc.height = g.height; gc.bpp = 32;
        gc.flags = abi::kGemFlagVram | ((g.caps & abi::kDrmCapTileScanout) ? 0u : abi::kGemFlagScanout);
        gc.x = abi::kTexUseTarget | abi::kTexUseScanout;
        abi::DrmResp spare{}, extra{};
        if (drm_call(gc, &spare) && (g.spare_bo = spare.handle) && drm_call(gc, &extra))
            g.mailbox_bo = extra.handle;
        // Keep one more render target free while the server decides which
        // mailbox buffer to release. Limit the extra allocation to Renoir.
        if (g.mailbox_bo && has_glsl(g) &&
            !__builtin_memcmp(g.driver, "amd-renoir", sizeof("amd-renoir")) && drm_call(gc, &extra))
            g.render_spare = extra.handle;
    }
    cs_reserve(28u);
    cs_push(abi::gpu_cmd_hdr(abi::GpuCmdOp::kPresent, 7u));
    cs_push(g.bo[g.cur_buf]);
    push_window(g);
    const bool buffered = g.spare_bo && (g.padded_swap ? vsync : !vsync);
    uint32_t flags = vsync ? abi::kPageFlipFlagVsync : 0u;
    if (buffered) flags |= abi::kPageFlipFlagBuffered;
    const bool mailbox = buffered && g.mailbox_bo;
    if (mailbox) flags |= abi::kPageFlipFlagMailbox;
    cs_push(flags);
    uint32_t dropped = 0;
    const bool pipeline = mailbox && (g.render_spare || g.pending_front);
    if (!flush_cs(!pipeline, mailbox ? &dropped : nullptr)) return;
    if (pipeline && g.cs_pending) {
        ++g.swaps;
        g.cur_buf ^= 1u;
        g.pending_front = g.bo[g.cur_buf];
        g.bo[g.cur_buf] = g.render_spare;
        g.render_spare = 0;
        return;
    }
    ++g.swaps;
    if (g.double_buf) g.cur_buf ^= 1u;
    if (buffered) {
        // GL_FRONT now names the submitted frame. Keep its predecessor out
        // of GL_BACK until the server has retired the previous flip.
        const uint32_t old_front = g.bo[g.cur_buf];
        // A superseded frame never reached the mixer. Reuse it immediately
        // without advancing the queue of protected display buffers.
        if (dropped == old_front) return;
        g.bo[g.cur_buf] = g.spare_bo;
        if (mailbox) {
            g.spare_bo = g.mailbox_bo;
            g.mailbox_bo = old_front;
        } else {
            g.spare_bo = old_front;
        }
    }
}

const char* glGetDriverName()   { return ctx().driver; }
uint32_t    glGetSubmissionCount() { return ctx().submissions; }
uint32_t    glGetWidth()        { return ctx().win_w ? ctx().win_w : ctx().width; }
uint32_t    glGetHeight()       { return ctx().win_h ? ctx().win_h : ctx().height; }
bool        glHasHw3d()         { return (ctx().caps & abi::kDrmCap3dAccel) != 0u; }
bool        glHasDoubleBuffer() { return ctx().double_buf; }
bool        glHasDepthBuffer()  { return ctx().z_bo != 0u; }

void glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (gl_compile([=] { glViewport(x, y, width, height); })) return;
    if (width < 0 || height < 0) { set_err(GL_INVALID_VALUE); return; }
    viewport_set(0, kMaxViewports, static_cast<float>(x), static_cast<float>(y), static_cast<float>(width), static_cast<float>(height));
}

void glDepthRange(GLclampd znear, GLclampd zfar) {
    if (gl_compile([=] { glDepthRange(znear, zfar); })) return;
    depth_range_set(0, kMaxViewports, znear, zfar);
}

void glDepthRangef(GLfloat n, GLfloat f) { glDepthRange(n, f); }

void glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (gl_compile([=] { glScissor(x, y, width, height); })) return;
    if (width < 0 || height < 0) { set_err(GL_INVALID_VALUE); return; }
    const int32_t box[4] = {x, y, width, height};
    scissor_set(0, kMaxViewports, box);
}

void glSampleCoverage(GLclampf value, GLboolean invert) {
    if (gl_compile([=] { glSampleCoverage(value, invert); })) return;
    state_changed(kSgFrag);
    ctx().sample_cov_val = clamp01(value);
    ctx().sample_cov_inv = (invert != GL_FALSE);
}

void glAlphaFunc(GLenum func, GLclampf ref) {
    if (core_rejects()) return;
    state_changed(kSgFf);
    if (gl_compile([=] { glAlphaFunc(func, ref); })) return;
    if (func < GL_NEVER || func > GL_ALWAYS) return set_err(GL_INVALID_ENUM);
    GlContext& g = ctx();
    if (g.alpha_func == func && g.alpha_ref == ref) return;
    g.alpha_func = func;
    g.alpha_ref = ref;
}

void glDepthFunc(GLenum func) {
    state_changed(kSgFrag);
    if (gl_compile([=] { glDepthFunc(func); })) return;
    if (func < GL_NEVER || func > GL_ALWAYS) return set_err(GL_INVALID_ENUM);
    GlContext& g = ctx();
    if (g.depth_func == func) return;
    g.depth_func = func;
}

void glClearColor(GLclampf r, GLclampf g_c, GLclampf b, GLclampf a) {
    if (dl_record(DlOp{DlOpKind::kClearColor, 0, {r, g_c, b, a}})) return;
    if (begin_reject()) return;
    float* cc = ctx().clear_color;
    cc[0] = r, cc[1] = g_c, cc[2] = b, cc[3] = a;
    for (int i = 0; i < 4; ++i) ctx().clear_int[i] = int_bits(cc[i]);
}

void glClearDepthf(GLfloat d) { glClearDepth(d); }

void glClearDepth(GLclampd depth) {
    if (gl_compile([=] { glClearDepth(depth); })) return;
    ctx().clear_depth = clamp01(static_cast<float>(depth));
}

void glint::ensure_z24s8() {
    state_changed(kSgFrag);
    GlContext& g = ctx();
    if (g.z_is_24s8 || !g.ready || (g.caps & abi::kDrmCapStencil) == 0u) return;
    flush_cs();
    abi::DrmReq zgc{};
    zgc.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
    zgc.flags = abi::kGemFlagVram | abi::kGemFlagDepth24S8;
    zgc.width = g.width; zgc.height = g.height; zgc.bpp = 32u; zgc.x = abi::kTexUseDepth;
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
        glsl_init_image(g.z_bo, true, 0u, g.clear_depth, g.clear_stencil);
    }
}

void glClearStencil(GLint s) {
    if (gl_compile([=] { glClearStencil(s); })) return;
    ctx().clear_stencil = static_cast<uint8_t>(s & 0xFF);
}

void glStencilFunc(GLenum func, GLint ref, GLuint mask) { glStencilFuncSeparate(GL_FRONT_AND_BACK, func, ref, mask); }
void glStencilOp(GLenum sfail, GLenum dpfail, GLenum dppass) {
    glStencilOpSeparate(GL_FRONT_AND_BACK, sfail, dpfail, dppass);
}
void glStencilMask(GLuint mask) { glStencilMaskSeparate(GL_FRONT_AND_BACK, mask); }

static bool stencil_face_ok(GLenum face) { return face == GL_FRONT || face == GL_BACK || face == GL_FRONT_AND_BACK; }
static bool stencil_op_ok(GLenum op) {
    return op == GL_KEEP || op == GL_ZERO || op == GL_REPLACE || op == GL_INCR || op == GL_DECR || op == GL_INVERT ||
           op == GL_INCR_WRAP || op == GL_DECR_WRAP;
}

// GL 2.1 section 4.1.5: front state applies to front faces, points, lines and bitmaps; back state to back faces
void glStencilFuncSeparate(GLenum face, GLenum func, GLint ref, GLuint mask) {
    state_changed(kSgFrag);
    if (gl_compile([=] { glStencilFuncSeparate(face, func, ref, mask); })) return;
    if (!stencil_face_ok(face) || func < GL_NEVER || func > GL_ALWAYS) return set_err(GL_INVALID_ENUM);
    ensure_z24s8();
    GlContext& g = ctx();
    const GLint top = (1 << stencil_bits(g)) - 1;
    const uint8_t r = static_cast<uint8_t>(ref < 0 ? 0 : (ref > top ? top : ref)), m = static_cast<uint8_t>(mask & 0xFFu);
    if (face != GL_BACK) g.stencil_func = func, g.stencil_ref = r, g.stencil_mask = m;
    if (face != GL_FRONT) g.stencil_back_func = func, g.stencil_back_ref = r, g.stencil_back_mask = m;
}

void glStencilOpSeparate(GLenum face, GLenum sfail, GLenum dpfail, GLenum dppass) {
    state_changed(kSgFrag);
    if (gl_compile([=] { glStencilOpSeparate(face, sfail, dpfail, dppass); })) return;
    if (!stencil_face_ok(face) || !stencil_op_ok(sfail) || !stencil_op_ok(dpfail) || !stencil_op_ok(dppass))
        return set_err(GL_INVALID_ENUM);
    ensure_z24s8();
    GlContext& g = ctx();
    if (face != GL_BACK) g.stencil_sfail = sfail, g.stencil_zfail = dpfail, g.stencil_zpass = dppass;
    if (face != GL_FRONT) g.stencil_back_sfail = sfail, g.stencil_back_zfail = dpfail, g.stencil_back_zpass = dppass;
}

void glStencilMaskSeparate(GLenum face, GLuint mask) {
    state_changed(kSgFrag);
    if (gl_compile([=] { glStencilMaskSeparate(face, mask); })) return;
    if (!stencil_face_ok(face)) return set_err(GL_INVALID_ENUM);
    ensure_z24s8();
    GlContext& g = ctx();
    if (face != GL_BACK) g.stencil_writemask = static_cast<uint8_t>(mask & 0xFFu);
    if (face != GL_FRONT) g.stencil_back_writemask = static_cast<uint8_t>(mask & 0xFFu);
}

void glClear(GLbitfield mask) {
    GlContext& g = ctx();
    if (mask & ~(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT | GL_ACCUM_BUFFER_BIT))
        return set_err(GL_INVALID_VALUE);
    if (dl_record(DlOp{DlOpKind::kClear, mask, {}})) return;
    if (begin_reject()) return;
    if (!g.ready || !fb_raster_ok()) return;
    if (mask & GL_ACCUM_BUFFER_BIT) accum_clear();
    if ((mask & GL_STENCIL_BUFFER_BIT) != 0u && !g.bound_fbo) ensure_z24s8();
    glsl_clear(mask);
}

uint64_t glint::eval_cap_mask() {
    bool unit;
    uint64_t m = uint64_t{1} << misc_cap_bit(GL_AUTO_NORMAL, unit);
    for (GLenum c = GL_MAP1_COLOR_4; c <= GL_MAP1_VERTEX_4; ++c) m |= uint64_t{1} << misc_cap_bit(c, unit);
    for (GLenum c = GL_MAP2_COLOR_4; c <= GL_MAP2_VERTEX_4; ++c) m |= uint64_t{1} << misc_cap_bit(c, unit);
    return m;
}

// State groups an enable belongs to
