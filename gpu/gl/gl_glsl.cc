// OpenGL programmable pipeline: gl_glsl
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gl/gl_glsl_int.h"

namespace glint {

// Pipe shader of link stage s, 0 without one
uint32_t& stage_id(ProgObj& p, uint32_t s) {
    uint32_t* const ids[sl::kLinkStages] = {&p.vs_id, &p.fs_id, &p.gs_id, &p.tc_id, &p.te_id};
    return *ids[s];
}
// Binding stage of link stage s; a compute program has one stage
uint32_t bind_stage(const ProgObj& p, uint32_t s) { return p.prg.compute ? sl::kLinkStages : s; }


GlslState* S() { return ctx().glsl; }

// --- Command stream -----------------------------------------------------------------------------

// Largest payload per command for an upload of want bytes; large ones grow the shared window up to the longest command.
uint32_t payload_room(uint64_t want) {
    constexpr uint32_t kHead = 64u, kMaxCmd = (0xffffu * 4u - kHead) & ~15u, kFixed = kGlShmBytes - kGlCsBytes + kHead;
    GlContext& g = ctx();
    if (want > kMaxCmd) want = kMaxCmd;
    if (want + kFixed > g.shm_bytes) flush_cs(), (void)shm_reserve(static_cast<size_t>(want) + kFixed);
    const size_t room = (g.shm_bytes - kFixed) & ~size_t{15};
    return room < kMaxCmd ? static_cast<uint32_t>(room) : kMaxCmd;
}

#ifdef GL_STATE_VERIFY
// A cached state group whose commands differ from those of the current GL state: a setter misses its state_changed
[[noreturn]] void sg_verify_failed(const char* what, uint32_t key) {
    std::fprintf(stderr, "gl: cached %s state is stale (key 0x%x): a change was not tracked\n", what, key);
    std::abort();
}
#endif


void push_words(const uint32_t* w, uint32_t n) {
    cs_reserve(n * 4u);
    GlContext& g = ctx();
    uint8_t* d = cs_buf() + g.cs_pos;
    for (uint32_t i = 0; i < n; ++i) abi::wr_le32(d + i * 4u, w[i]);
    g.cs_pos += n * 4u;
}

#ifdef GL_STATE_VERIFY
void emit_verify(bool on) { S()->sg_verify = on; }
#endif

// Emits w unless it equals the last command sent under key.
void emit(uint32_t key, const uint32_t* w, uint32_t n) {
    GlslState* st = S();
    Vec<uint32_t>& c = st->cache[key];
    if (c.size() == n && !__builtin_memcmp(c.data(), w, n * 4u)) return;
#ifdef GL_STATE_VERIFY
    if (st->sg_verify) sg_verify_failed("pipe", key);
#endif
    if (ctx().imm_pending) glsl_imm_flush(); // drawn with the previous state
    c.clear();
    if (!c.append(w, n)) c.clear();
    push_words(w, n);
    if (key == key_of(GpuCmdOp::kPipeSetViewport) || key == key_of(GpuCmdOp::kPipeSetScissor)) st->cache[kKeyViews].clear(); // replaced
    if (const uint8_t gr = st->key_grp[key]) ++st->sg_push[gr - 1u];
}

// Drops the cached command of key, so the next one under it is sent
void drop_key(uint32_t key) {
    GlslState* st = S();
    st->cache[key].clear();
    if (const uint8_t gr = st->key_grp[key]) ++st->sg_push[gr - 1u];
}

// Whether the commands of group bit were sent for the current state and are still the last ones under their keys
bool sg_current(const GlslState::SgSent& s, uint32_t bit) {
    const uint32_t i = sg_index(bit);
    return s.valid && s.gen == ctx().sg_gen[i] && s.push == S()->sg_push[i];
}

// Command with nbytes of payload, at most payload_room(); it is written in place at the returned pointer
uint8_t* push_payload(GpuCmdOp op, const uint32_t* args, uint32_t nargs, uint32_t nbytes) {
    GlContext& g = ctx();
    const uint32_t pad = (nbytes + 3u) & ~3u, words = 1u + nargs + pad / 4u;
    cs_reserve(words * 4u);
    cs_push(abi::gpu_cmd_hdr(op, static_cast<uint16_t>(words)));
    for (uint32_t i = 0; i < nargs; ++i) cs_push(args[i]);
    uint8_t* d = cs_buf() + g.cs_pos;
    for (uint32_t i = nbytes; i < pad; ++i) d[i] = 0;
    g.cs_pos += pad;
    return d;
}

void push_data(GpuCmdOp op, const uint32_t* args, uint32_t nargs, const void* data, uint32_t nbytes) {
    __builtin_memcpy(push_payload(op, args, nargs, nbytes), data, nbytes);
}

bool buf_write(uint32_t handle, uint32_t off, const void* data, uint32_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    Bulk bk(n);
    const bool bulk = n > kCsPayload && bk.ready();
    const uint32_t room = bulk ? kMaxCmdPayload : payload_room(n);
    for (uint32_t o = 0; o < n;) {
        const uint32_t len = n - o < room ? n - o : room;
        const uint32_t a[3] = {handle, off + o, len};
        uint8_t* d = bulk ? bk.push(GpuCmdOp::kBufWrite, a, 3, len) : push_payload(GpuCmdOp::kBufWrite, a, 3, len);
        if (!d) return set_err(GL_OUT_OF_MEMORY), false;
        __builtin_memcpy(d, p + o, len);
        o += len;
    }
    return true;
}

uint32_t gem_create(abi::DrmReq& r, abi::DrmResp* out) {
    flush_cs();
    r.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
    abi::DrmResp resp{};
    if (!drm_call(r, &resp)) return 0u;
    if (out) *out = resp;
    return resp.handle;
}


void gem_close(uint32_t h) {
    if (!h) return;
    flush_cs();
    abi::DrmReq r{};
    r.op = static_cast<uint32_t>(abi::DrmOp::kGemClose);
    r.handle = h;
    abi::DrmResp resp{};
    drm_call(r, &resp);
}


uint32_t gem_buffer(uint32_t bytes) {
    abi::DrmReq r{};
    r.flags = abi::kGemFlagBuffer;
    r.width = bytes;
    const uint32_t h = gem_create(r);
    if (!h) set_err(GL_OUT_OF_MEMORY);
    return h;
}

// --- Object names -------------------------------------------------------------------------------

Obj* obj(GLuint name) {
    GlslState* st = S();
    return st && name && name <= st->objs.size() ? &st->objs[name - 1u] : nullptr;
}

ShaderObj* shader(GLuint name) {
    Obj* o = obj(name);
    if (!o || o->kind == kObjFree) { set_err(GL_INVALID_VALUE); return nullptr; }
    if (o->kind != kObjShader) { set_err(GL_INVALID_OPERATION); return nullptr; }
    return o->s;
}

ProgObj* program(GLuint name) {
    Obj* o = obj(name);
    if (!o || o->kind == kObjFree) { set_err(GL_INVALID_VALUE); return nullptr; }
    if (o->kind != kObjProgram) { set_err(GL_INVALID_OPERATION); return nullptr; }
    return o->p;
}

GLuint new_name(const Obj& o) {
    GlslState* st = S();
    for (size_t i = 0; i < st->objs.size(); ++i)
        if (st->objs[i].kind == kObjFree) { st->objs[i] = o; return static_cast<GLuint>(i + 1u); }
    return st->objs.push(o) ? static_cast<GLuint>(st->objs.size()) : 0u;
}

void free_shader(GLuint name) {
    Obj* o = obj(name);
    if (!o || o->kind != kObjShader) return;
    gpu::destroy(o->s);
    label_drop(GL_SHADER, name);
    *o = {};
}

void shader_unref(GLuint name) {
    Obj* o = obj(name);
    if (!o || o->kind != kObjShader) return;
    if (o->s->refs) --o->s->refs;
    if (!o->s->refs && o->s->del) free_shader(name);
}

void pipe_shader_destroy(uint32_t id) {
    if (!id || hw_fixed(ctx())) return;
    uint32_t w[2];
    hdr(w, GpuCmdOp::kPipeShaderDestroy, 2);
    w[1] = id;
    push_words(w, 2);
    S()->cache[key_of(GpuCmdOp::kPipeBindShaders)].clear();
}

void release_link(ProgObj& p) {
    flush_tris();
    // Cached commands may name the program's shaders and samplers; its address may be reused
    state_changed(kSgAll);
    p.sg_stale = kSgAll;
    if (GlslState* st = S()) {
        for (size_t i = 0; i < st->pix_var.size();) {
            PixVariant& v = st->pix_var[i];
            if (v.src != &p) {
                ++i;
                continue;
            }
            ProgObj* vp = v.prog;
            v = st->pix_var.back();
            st->pix_var.pop();
            release_link(*vp);
            gpu::destroy(vp);
        }
        for (size_t i = 0; i < st->mix_cache.size();) {
            MixEntry& e = st->mix_cache[i];
            if (e.glsl != &p) {
                ++i;
                continue;
            }
            ProgObj* mp = e.prog;
            e = st->mix_cache.back();
            st->mix_cache.pop();
            if (st->ff_cur == mp) st->ff_cur = nullptr;
            release_link(*mp);
            gpu::destroy(mp);
        }
        for (size_t i = 0; i < st->join_cache.size();) {
            JoinEntry& e = st->join_cache[i];
            bool uses = false;
            for (const ProgObj* q : e.src) uses |= q == &p;
            if (!uses) {
                ++i;
                continue;
            }
            ProgObj* jp = e.prog;
            e = st->join_cache.back();
            st->join_cache.pop();
            if (st->cur == jp) st->cur = nullptr, st->pipe_stale = true;
            release_link(*jp);
            gpu::destroy(jp);
        }
    }
    pipe_shader_destroy(p.vs_id);
    pipe_shader_destroy(p.fs_id);
    pipe_shader_destroy(p.gs_id), pipe_shader_destroy(p.tc_id), pipe_shader_destroy(p.te_id);
    pipe_shader_destroy(p.vs_raw_id);
    pipe_shader_destroy(p.cs_id);
    p.cs_id = 0;
    for (uint32_t& id : p.vs_clip_id) pipe_shader_destroy(id), id = 0;
    p.vs_id = p.fs_id = p.gs_id = p.tc_id = p.te_id = p.vs_raw_id = 0, p.fs_ddy = p.fs_mask = p.views = -1;
    for (const FsVariant& v : p.fs_variants) pipe_shader_destroy(v.id);
    p.fs_variants.clear();
    gpu::shader::interp::destroy(p.vs_cpu);
    p.vs_cpu = nullptr;
    for (uint32_t s = 0; s < sl::kLinkStages; ++s) {
        gem_close(p.cb_h[s]);
        p.cb_h[s] = p.cb_h_bytes[s] = 0;
    }
    for (const ProgObj*& o : S()->cb_owner)
        if (o == &p) o = nullptr;
}

void free_program(GLuint name) {
    Obj* o = obj(name);
    if (!o || o->kind != kObjProgram) return;
    ProgObj* p = o->p;
    release_link(*p);
    label_drop(GL_PROGRAM, name);
    *o = {};
    for (GLuint s : p->attached) shader_unref(s);
    gpu::destroy(p);
}

// --- Logs ---------------------------------------------------------------------------------------

void set_log(Vec<char>& log, const char* msg) {
    log.clear();
    for (; *msg; ++msg) log.push(*msg);
    log.push('\n');
    log.push('\0');
}

bool log_no_memory(Vec<char>& log) { return set_err(GL_OUT_OF_MEMORY), set_log(log, "error: out of memory"), false; }
void log_copy(Vec<char>& log, const Vec<char>& from) { log.clear(), log.append(from.data(), from.size()); }

GLint log_len(const Vec<char>& log) { return log.size() > 1 ? static_cast<GLint>(log.size()) : 0; }

void copy_str(const char* src, size_t n, GLsizei bufsize, GLsizei* length, GLchar* out) {
    GLsizei w = 0;
    if (out && bufsize > 0) {
        w = static_cast<GLsizei>(n < static_cast<size_t>(bufsize - 1) ? n : static_cast<size_t>(bufsize - 1));
        for (GLsizei i = 0; i < w; ++i) out[i] = src[i];
        out[w] = '\0';
    }
    if (length) *length = w;
}

size_t cstr_len(const char* s) {
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}

bool str_eq(const char* a, size_t n, const char* b) {
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i]) return false;
    return b[n] == '\0';
}

// "gl_LightSource[3].diffuse" -> kind of "LightSource.diffuse", index 3
bool parse_builtin(const char* name, uint16_t& kind, uint16_t& index) {
    if (name[0] != 'g' || name[1] != 'l' || name[2] != '_') return false;
    char key[64];
    size_t n = 0;
    index = 0;
    for (const char* s = name + 3; *s; ++s) {
        if (*s == '[') {
            uint32_t v = 0;
            for (++s; *s >= '0' && *s <= '9'; ++s) v = v * 10u + static_cast<uint32_t>(*s - '0');
            index = static_cast<uint16_t>(v);
            if (*s != ']') return false;
            continue;
        }
        if (n + 1 >= sizeof(key)) return false;
        key[n++] = *s;
    }
    key[n] = '\0';
    for (uint16_t k = 0; k < kBiCount; ++k)
        if (str_eq(key, n, kBuiltins[k])) { kind = k; return true; }
    return false;
}

Mat4 mat_transpose(const Mat4& a) {
    Mat4 r;
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) r.m[c * 4 + row] = a.m[row * 4 + c];
    return r;
}

// Cofactor inverse; singular matrices give zero.
Mat4 mat_inverse(const Mat4& a) {
    const float* m = a.m;
    float inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] +
             m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] -
             m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] +
             m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] -
              m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] -
             m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] +
             m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] -
             m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] +
              m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] +
             m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] -
             m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] +
              m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] -
              m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] -
             m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] +
             m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] -
              m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] +
              m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    Mat4 r;
    if (det == 0.0f) return r;
    const float d = 1.0f / det;
    for (int i = 0; i < 16; ++i) r.m[i] = inv[i] * d;
    return r;
}

float fsqrt(float x) { return gpu::fmath::sqrt(x); }

void set4(float* o, float a, float b, float c, float d) { o[0] = a, o[1] = b, o[2] = c, o[3] = d; }
void cpy4(float* o, const float* s) { set4(o, s[0], s[1], s[2], s[3]); }
float sat(float v) { return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f; }
// Colour state of fragment operations, clamped while fragment colours clamp
void frag_color(const GlContext& g, const float* s, float* o) {
    const bool c = fragment_clamp(g);
    for (int i = 0; i < 4; ++i) o[i] = c ? sat(s[i]) : s[i];
}

// Value of one built-in leaf element as vec4 columns; returns the column count.
uint32_t builtin_value(uint16_t kind, uint32_t index, float* out) {
    GlContext& g = ctx();
    for (int i = 0; i < 16; ++i) out[i] = 0.0f;
    if (kind < kBiNormalMatrix) {
        const uint32_t which = kind / 4u, variant = kind % 4u;
        Mat4 m = Mat4::identity();
        if (which == 0) m = g.mv_stack[g.mv_top];
        else if (which == 1) m = g.proj_stack[g.proj_top];
        else if (which == 2) m = get_mvp();
        else if (index < kMaxTexUnits) m = g.tex_units[index].tex_stack[g.tex_units[index].tex_top];
        if (variant & 1u) m = mat_inverse(m);
        if (variant & 2u) m = mat_transpose(m);
        for (int i = 0; i < 16; ++i) out[i] = m.m[i];
        return 4;
    }
    // Uniforms of a Begin/End primitive see the materials at glBegin
    const GlMaterial& front = g.in_begin ? g.mat_begin[0] : g.mat;
    const GlMaterial& back = g.in_begin ? g.mat_begin[1] : g.mat_back;
    auto material = [&](const GlMaterial& mt, uint32_t member) {
        if (member == 0) cpy4(out, mt.emis);
        else if (member == 1) cpy4(out, mt.amb);
        else if (member == 2) cpy4(out, mt.diff);
        else if (member == 3) cpy4(out, mt.spec);
        else out[0] = mt.shininess;
    };
    if (kind == kBiNormalMatrix || kind == kBiNormalScale) {
        const Mat4 it = mat_transpose(mat_inverse(g.mv_stack[g.mv_top]));
        if (kind == kBiNormalScale) {
            // Third row of the inverse modelview upper 3x3 = third column of its transpose
            const float x = it.m[8], y = it.m[9], z = it.m[10], l = fsqrt(x * x + y * y + z * z);
            out[0] = l > 0.0f ? 1.0f / l : 1.0f;
            return 1;
        }
        for (int c = 0; c < 3; ++c)
            for (int r = 0; r < 3; ++r) out[c * 4 + r] = it.m[c * 4 + r];
        return 3;
    }
    if (kind == kBiDepthNear) out[0] = g.vp.min_depth;
    else if (kind == kBiDepthFar) out[0] = g.vp.max_depth;
    else if (kind == kBiDepthDiff) out[0] = g.vp.max_depth - g.vp.min_depth;
    else if (kind == kBiClipPlane) {
        if (index < kMaxClipPlanes) cpy4(out, g.clip_planes[index]);
    } else if (kind >= kBiPoint && kind < kBiFrontMaterial) {
        const float v[7] = {g.point_size, g.point_size_min, g.point_size_max, g.point_fade_thresh,
                            g.point_atten[0], g.point_atten[1], g.point_atten[2]};
        out[0] = v[kind - kBiPoint];
    } else if (kind >= kBiFrontMaterial && kind < kBiLight) {
        material(kind < kBiBackMaterial ? front : back, (kind - kBiFrontMaterial) % 5u);
    } else if (kind >= kBiLight && kind < kBiLightModelAmbient) {
        const uint32_t member = kind - kBiLight;
        const bool have = index < kMaxGlLights;
        const GlLight* L = have ? &g.lights[index] : nullptr;
        switch (member) {
        case 0: if (have) cpy4(out, L->amb); else set4(out, 0, 0, 0, 1); break;
        case 1: if (have) cpy4(out, L->diff); else set4(out, 0, 0, 0, 1); break;
        case 2: if (have) cpy4(out, L->spec); else set4(out, 0, 0, 0, 1); break;
        case 3: if (have) cpy4(out, L->eye_pos); else set4(out, 0, 0, 1, 0); break;
        case 4: {
            float p[3] = {0.0f, 0.0f, 1.0f};
            if (have) {
                const float l = fsqrt(L->eye_pos[0] * L->eye_pos[0] + L->eye_pos[1] * L->eye_pos[1] +
                                      L->eye_pos[2] * L->eye_pos[2]);
                if (l > 0.0f) p[0] = L->eye_pos[0] / l, p[1] = L->eye_pos[1] / l, p[2] = L->eye_pos[2] / l;
            }
            p[2] += 1.0f;
            const float l = fsqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
            if (l > 0.0f) set4(out, p[0] / l, p[1] / l, p[2] / l, 0.0f);
            break;
        }
        case 5: if (have) set4(out, L->spot_dir[0], L->spot_dir[1], L->spot_dir[2], 0); else set4(out, 0, 0, -1, 0); break;
        case 6: out[0] = have ? L->spot_exp : 0.0f; break;
        case 7: out[0] = have ? L->spot_cutoff : 180.0f; break;
        case 8: out[0] = have && L->spot_cutoff != 180.0f ? gpu::fmath::cos(L->spot_cutoff * 0.0174532925f) : -1.0f; break;
        case 9: case 10: case 11: out[0] = have ? L->att[member - 9] : member == 9 ? 1.0f : 0.0f; break;
        default: break;
        }
    } else if (kind == kBiLightModelAmbient) {
        cpy4(out, g.light_model_amb);
    } else if (kind == kBiFrontScene || kind == kBiBackScene) {
        const GlMaterial& mt = kind == kBiFrontScene ? front : back;
        for (int c = 0; c < 3; ++c) out[c] = mt.emis[c] + g.light_model_amb[c] * mt.amb[c];
        out[3] = mt.diff[3];
    } else if (kind >= kBiFrontProduct && kind < kBiTexEnvColor) {
        const uint32_t member = (kind - kBiFrontProduct) % 3u;
        float lm[4] = {0, 0, 0, 1};
        if (index < kMaxGlLights) cpy4(lm, member == 0 ? g.lights[index].amb : member == 1 ? g.lights[index].diff
                                                                                           : g.lights[index].spec);
        const GlMaterial& mt = kind < kBiBackProduct ? front : back;
        const float* mm = member == 0 ? mt.amb : member == 1 ? mt.diff : mt.spec;
        for (int c = 0; c < 4; ++c) out[c] = mm[c] * lm[c];
        out[3] = mm[3];
    } else if (kind == kBiTexEnvColor) {
        if (index < kMaxTexUnits) frag_color(g, g.tex_units[index].env_color, out);
    } else if (kind >= kBiEyePlane && kind < kBiFog) {
        const uint32_t c = (kind - kBiEyePlane) % 4u;
        if (index < kMaxTexUnits) cpy4(out, kind < kBiObjectPlane ? g.tex_units[index].gen_eye[c]
                                                                    : g.tex_units[index].gen_obj[c]);
    } else if (kind == kBiFog) {
        frag_color(g, g.fog_color, out);
    } else if (kind > kBiFog) {
        const float span = g.fog_end - g.fog_start;
        // An empty range scales by the largest float: as infinity, but 0 times it is not a NaN
        const float v[4] = {g.fog_density, g.fog_start, g.fog_end, span != 0.0f ? 1.0f / span : __FLT_MAX__};
        out[0] = v[kind - kBiFog - 1];
    }
    return 1;
}

// Value of an ARB program state binding (ARB_vertex_program section 2.14.1.4)
void arb_state_value(const gpu::shader::arb::State& st, float* out) {
    namespace A = gpu::shader::arb;
    float v[16];
    set4(out, 0.0f, 0.0f, 0.0f, 0.0f);
    auto fetch = [&](uint16_t kind, uint32_t index) { builtin_value(kind, index, v); };
    switch (st.kind) {
    case A::StateKind::kMatrix: {
        if (st.a == A::kMatProgram) {
            const GlContext& g = ctx();
            Mat4 m = st.index < kMaxProgramMatrices ? g.prog_stack[st.index][g.prog_top[st.index]] : Mat4::identity();
            if (st.b & 1u) m = mat_inverse(m);
            if (st.b & 2u) m = mat_transpose(m);
            for (int i = 0; i < 16; ++i) v[i] = m.m[i];
        } else {
            fetch(static_cast<uint16_t>(st.a * 4u + st.b), st.index);
        }
        // Row c of the column-major matrix
        for (uint32_t c = 0; c < 4; ++c) out[c] = v[c * 4u + st.c];
        return;
    }
    case A::StateKind::kMaterial: {
        static constexpr uint8_t kMember[5] = {1, 2, 3, 0, 4};
        fetch(static_cast<uint16_t>((st.a ? kBiBackMaterial : kBiFrontMaterial) + kMember[st.b < 5 ? st.b : 0]), 0);
        cpy4(out, v);
        if (st.b == 4) out[3] = 1.0f;
        return;
    }
    case A::StateKind::kLight:
        if (st.b < 4) {
            fetch(static_cast<uint16_t>(kBiLight + st.b), st.index), cpy4(out, v);
        } else if (st.b == 4) {
            for (uint32_t c = 0; c < 3; ++c) fetch(static_cast<uint16_t>(kBiLight + 9 + c), st.index), out[c] = v[0];
            fetch(kBiLight + 6, st.index), out[3] = v[0];
        } else if (st.b == 5) {
            fetch(kBiLight + 5, st.index), cpy4(out, v);
            fetch(kBiLight + 8, st.index), out[3] = v[0];
        } else {
            fetch(kBiLight + 4, st.index), cpy4(out, v), out[3] = 1.0f;
        }
        return;
    case A::StateKind::kLightModelAmbient: fetch(kBiLightModelAmbient, 0), cpy4(out, v); return;
    case A::StateKind::kLightModelScene: fetch(st.a ? kBiBackScene : kBiFrontScene, 0), cpy4(out, v); return;
    case A::StateKind::kLightProd:
        fetch(static_cast<uint16_t>((st.a ? kBiBackProduct : kBiFrontProduct) + st.b), st.index), cpy4(out, v);
        return;
    case A::StateKind::kTexGen:
        fetch(static_cast<uint16_t>((st.a ? kBiObjectPlane : kBiEyePlane) + st.b), st.index), cpy4(out, v);
        return;
    case A::StateKind::kFogColor: fetch(kBiFog, 0), cpy4(out, v); return;
    case A::StateKind::kFogParams:
        for (uint32_t c = 0; c < 4; ++c) fetch(static_cast<uint16_t>(kBiFog + 1 + c), 0), out[c] = v[0];
        return;
    case A::StateKind::kClipPlane: fetch(kBiClipPlane, st.index), cpy4(out, v); return;
    case A::StateKind::kPointSize:
        for (uint32_t c = 0; c < 4; ++c) fetch(static_cast<uint16_t>(kBiPoint + c), 0), out[c] = v[0];
        return;
    case A::StateKind::kPointAtten:
        for (uint32_t c = 0; c < 3; ++c) fetch(static_cast<uint16_t>(kBiPoint + 4 + c), 0), out[c] = v[0];
        out[3] = 1.0f;
        return;
    case A::StateKind::kTexEnvColor: fetch(kBiTexEnvColor, st.index), cpy4(out, v); return;
    case A::StateKind::kDepthRange:
        fetch(kBiDepthNear, 0), out[0] = v[0];
        fetch(kBiDepthFar, 0), out[1] = v[0];
        out[2] = out[1] - out[0], out[3] = 1.0f;
        return;
    }
}

// State groups a built-in uniform kind reads
uint32_t builtin_groups(uint16_t kind) {
    if (kind < kBiNormalMatrix) {
        constexpr uint32_t kMat[4] = {kSgMatMv, kSgMatProj, kSgMatMv | kSgMatProj, kSgMatTex};
        return kMat[kind / 4u];
    }
    return kind == kBiNormalMatrix || kind == kBiNormalScale ? kSgMatMv : kSgBuiltin;
}

// State groups an ARB state binding reads
uint32_t arb_state_groups(const gpu::shader::arb::State& st) {
    namespace A = gpu::shader::arb;
    if (st.kind != A::StateKind::kMatrix) return kSgBuiltin;
    return st.a == A::kMatProgram ? kSgArb : builtin_groups(static_cast<uint16_t>(st.a * 4u + st.b));
}

// Stores the four words of a parameter slot; GL_STATE_VERIFY: check stores a skipped slot would have kept
bool store_slot(uint32_t* w, const float* src, bool check) {
    bool changed = false;
    for (uint32_t c = 0; c < 4; ++c) {
        const uint32_t nv = fbits(src[c]);
#ifdef GL_STATE_VERIFY
        if (check && w[c] != nv) sg_verify_failed("ARB parameter", c);
#else
        (void)check;
#endif
        changed |= w[c] != nv;
        w[c] = nv;
    }
    return changed;
}

// Parameter slots of the ARB programs of p that read the state groups changed: constants, program.env /
// program.local and state
void update_arb_params(ProgObj& p, uint32_t changed_groups) {
    namespace A = gpu::shader::arb;
    const ArbState* as = ctx().arb;
    bool changed = false;
    float v[4];
    for (uint32_t s = 0; s < 2; ++s) {
        const ArbProg* ap = p.arb[s];
        if (!ap) continue;
        const Vec<A::Param>& ps = ap->prg.params;
        for (uint32_t k = 0; k < ps.size(); ++k) {
            const A::Param& q = ps[k];
            const bool state = q.kind != A::ParamKind::kConst && q.kind != A::ParamKind::kEnv && q.kind != A::ParamKind::kLocal;
            const bool skip = !((state ? arb_state_groups(q.state) : kSgArb) & changed_groups);
#ifndef GL_STATE_VERIFY
            if (skip) continue;
#endif
            const float* src = v;
            const size_t at = size_t{q.index} * 4u;
            set4(v, 0.0f, 0.0f, 0.0f, 0.0f);
            if (q.kind == A::ParamKind::kConst) src = q.v;
            else if (q.kind == A::ParamKind::kEnv) src = at < as->env[s].size() ? as->env[s].data() + at : v;
            else if (q.kind == A::ParamKind::kLocal) src = at < ap->local.size() ? ap->local.data() + at : v;
            else arb_state_value(q.state, v);
            changed |= store_slot(p.cb[s].data() + size_t{p.arb_base[s] + k} * 4u, src, skip);
        }
        if (changed) ++p.cb_gen[s], changed = false;
    }
    // Colour-material state of the vertex program, after its parameters in the vertex stage buffer
    for (uint32_t k = 0; k < p.arb_extra.size(); ++k) {
        const bool skip = !(arb_state_groups(p.arb_extra[k]) & changed_groups);
#ifndef GL_STATE_VERIFY
        if (skip) continue;
#endif
        arb_state_value(p.arb_extra[k], v);
        changed |= store_slot(p.cb[0].data() + size_t{p.arb_extra_base + k} * 4u, v, skip);
    }
    if (changed) ++p.cb_gen[0];
}

// Word i of uniform u in every stage buffer holding it
void store_uniform(ProgObj& p, const sl::Uniform& u, uint32_t i, uint32_t w) {
    for (uint32_t s = 0; s < sl::kLinkStages; ++s) {
        if (u.offset[s] == sl::kNoSlot) continue;
        uint32_t& d = p.cb[s][u.offset[s] + i];
        if (d != w) d = w, ++p.cb_gen[s];
    }
}

uint32_t load_uniform(const ProgObj& p, const sl::Uniform& u, uint32_t i) {
    for (uint32_t s = 0; s < sl::kLinkStages; ++s)
        if (u.offset[s] != sl::kNoSlot) return p.cb[s][u.offset[s] + i];
    return 0u;
}

// Registers built-in uniform i of the program for its updates
bool add_builtin(ProgObj& p, uint32_t i) {
    const char* nm = p.prg.str(p.prg.uniforms[i].name);
    if (p.prg.uniforms[i].draw_param) {
        uint32_t(&at)[2] = p.draw_param[nm[3] == 'D' ? kDrawId : nm[7] == 'V' ? kBaseVertex : kBaseInstance]; // gl_DrawID, gl_BaseVertex, gl_BaseInstance
        at[at[0] != 0u] = i + 1u;
        return true;
    }
    if (str_eq("gl_NumSamples", 13, nm)) return p.num_samples = i + 1u, true;
    BuiltinRef b{i, 0, 0};
    return !parse_builtin(nm, b.kind, b.index) || p.builtins.push(b);
}

void update_builtins(ProgObj& p) {
    for (uint32_t k = 0; k < 3; ++k)
        for (const uint32_t u : p.draw_param[k])
            if (u) store_uniform(p, p.prg.uniforms[u - 1u], 0, ctx().draw_param[k]);
    const GlContext& g = ctx();
    if (p.num_samples) store_uniform(p, p.prg.uniforms[p.num_samples - 1u], 0, draw_samples(g) ? draw_samples(g) : 1u);
    // Only uniforms reading a state group changed since the last update; generations are read first
    uint32_t changed = p.sg_stale;
    uint64_t gen[kSgCount];
    for (uint32_t i = 0; i < kSgCount; ++i) {
        gen[i] = g.sg_gen[i];
        if (gen[i] != p.sg_seen[i]) changed |= 1u << i;
    }
#ifndef GL_STATE_VERIFY
    if (!(changed & (kSgBuiltin | kSgMatMv | kSgMatProj | kSgMatTex | kSgArb))) return;
#endif
    if (p.arb[0] || p.arb[1]) update_arb_params(p, changed);
    float v[16];
    for (const BuiltinRef& b : p.builtins) {
        const bool current = !(builtin_groups(b.kind) & changed);
#ifndef GL_STATE_VERIFY
        if (current) continue;
#endif
        const sl::Uniform& u = p.prg.uniforms[b.uniform];
        for (uint32_t e = 0; e < u.array; ++e) {
            const uint32_t cols = builtin_value(b.kind, b.index + e, v);
            for (uint32_t c = 0; c < cols && c < u.cols; ++c)
                for (uint32_t r = 0; r < u.rows; ++r) {
                    const uint32_t i = (e * u.cols + c) * 4u + r;
#ifdef GL_STATE_VERIFY
                    if (current && load_uniform(p, u, i) != fbits(v[c * 4u + r])) sg_verify_failed("built-in", b.kind);
#endif
                    store_uniform(p, u, i, fbits(v[c * 4u + r]));
                }
        }
    }
    for (uint32_t i = 0; i < kSgCount; ++i) p.sg_seen[i] = gen[i];
    p.sg_stale = 0;
}

// --- Shader transport ---------------------------------------------------------------------------

uint32_t create_pipe_shader(const gpu::shader::Module& m) {
    Vec<uint8_t> wire;
    GlslState* st = S();
    if (hw_fixed(ctx())) return st->next_pipe_id++; // runs on the CPU only
    if (!gpu::shader::serialize(m, wire)) return 0;
    const uint32_t id = st->next_pipe_id++;
    const uint32_t n = static_cast<uint32_t>(wire.size());
    if (n <= payload_room(n)) {
        const uint32_t a[2] = {id, n};
        push_data(GpuCmdOp::kPipeShaderCreate, a, 2, wire.data(), n);
        return id;
    }
    // Large modules go through a temporary buffer
    const uint32_t h = gem_buffer(n);
    if (!h) return 0;
    buf_write(h, 0, wire.data(), n);
    uint32_t w[5];
    hdr(w, GpuCmdOp::kPipeShaderCreateBo, 5);
    w[1] = id, w[2] = h, w[3] = 0, w[4] = n;
    push_words(w, 5);
    gem_close(h);
    return id;
}

bool copy_module(const gpu::shader::Module& in, gpu::shader::Module& out) {
    Vec<uint8_t> wire;
    return gpu::shader::serialize(in, wire) && gpu::shader::deserialize(wire.data(), wire.size(), out);
}

// Clamps the colour outputs of any stage to [0, 1] (GL 3.0 sections 2.14.6 and 3.8): the module writes
// temporaries that are stored where the outputs are final. False when it writes no colour.
bool lower_color_clamp(gpu::shader::Module& m, uint32_t ints) {
    namespace S = gpu::shader;
    const uint32_t n = static_cast<uint32_t>(m.outputs.size());
    // Integer outputs (bit per index in ints) are never clamped
    auto colour = [&](uint32_t i) {
        return m.outputs[i].sem == S::Sem::kBackColor || (m.outputs[i].sem == S::Sem::kColor && !(ints >> m.outputs[i].index & 1u));
    };
    bool any = false, rel = false;
    for (uint32_t i = 0; i < n; ++i) any |= colour(i);
    if (!any) return false;
    for (const S::Inst& in : m.code) {
        rel |= in.dst.file == S::File::kOutput && in.dst.rel != S::kNoRel;
        for (const S::Src& s : in.src) rel |= s.file == S::File::kOutput && s.rel != S::kNoRel;
    }
    const uint32_t base = m.temp(n);
    if (rel) m.array(base, n); // indexed access needs all outputs side by side
    auto moved = [&](uint32_t i) { return i < n && (rel || colour(i)); };
    rewrite_outputs(m, [&](S::Inst& in) {
        if (in.dst.file == S::File::kOutput && moved(in.dst.index)) in.dst.file = S::File::kTemp, in.dst.index += base;
        for (S::Src& s : in.src)
            if (s.file == S::File::kOutput && moved(s.index)) s.file = S::File::kTemp, s.index += base;
    }, [&] {
        for (uint32_t i = 0; i < n; ++i)
            if (moved(i)) m.emit(S::Op::kMov, S::odst(i, m.outputs[i].mask), S::rsrc(base + i)).dst.sat = colour(i);
    });
    return !m.failed() && S::validate(m);
}

// Last vertex stage with clamped colour outputs, the default, or as written
uint32_t create_vertex_shader(const gpu::shader::Module& vs, bool clamp) {
    constexpr uint32_t kSame = ~0u;
    const uint32_t id = clamp ? create_edited_shader(vs, kSame, [](gpu::shader::Module& m) { return lower_color_clamp(m); }) : kSame;
    return id == kSame ? create_pipe_shader(vs) : id;
}

// User planes clip gl_Position unless the shader writes clip distances or a clip vertex (GLSL 1.30 section 7.1);
// c[0][slot..] holds the planes as glClipPlane stored them, which that section compares with gl_Position
bool lower_position_clip(gpu::shader::Module& m, uint32_t slot) {
    namespace S = gpu::shader;
    uint32_t o = 0;
    while (o < m.outputs.size() && m.outputs[o].sem != S::Sem::kPosition) ++o;
    if (o == m.outputs.size()) return false;
    for (const S::Inst& in : m.code)
        if (in.dst.file == S::File::kOutput && in.dst.rel != S::kNoRel) return false;
    m.cbuf(0, slot + kMaxClipPlanes);
    const uint32_t pos = m.temp(), d[2] = {m.output(S::Sem::kClipDist, 0), m.output(S::Sem::kClipDist, 1)};
    wrap_output(m, o, pos, [&] {
        m.emit(S::Op::kMov, S::odst(o, m.outputs[o].mask), S::rsrc(pos));
        for (uint32_t i = 0; i < kMaxClipPlanes; ++i)
            m.emit(S::Op::kDp4, S::odst(d[i / 4], static_cast<uint8_t>(1u << (i & 3u))), S::rsrc(pos), S::csrc(0, slot + i));
    });
    return !m.failed() && S::validate(m);
}

// Last vertex stage of program p for the current user clip planes and vertex colour clamping
uint32_t vs_variant_id(ProgObj& p) {
    const GlContext& g = ctx();
    const uint32_t s = p.prg.last(), base = stage_id(p, s);
    const gpu::shader::Module& last = p.prg.stage(s);
    const bool clamp = vertex_clamp(g);
    // Integer capable devices have the constants to spare; before GLSL 1.30 this clipping is undefined
    if (g.clip_plane_mask && p.own_vs && S()->opt.max_version >= 130 &&
        !(p.prg.flags & (sl::kPrgClipVertex | sl::kPrgClipDistance))) {
        const uint32_t slot = static_cast<uint32_t>(p.prg.defaults[s].size() / 4u); // after the stage's uniforms
        uint32_t& id = p.vs_clip_id[clamp];
        if (!id) id = create_edited_shader(last, base, [&](gpu::shader::Module& m) {
            return lower_position_clip(m, slot) && (!clamp || lower_color_clamp(m) || true); // it may write no colour
        });
        if (!id) return base;
        if (id != base) {
            const size_t words = (slot + kMaxClipPlanes) * 4u;
            Vec<uint32_t>& cb = p.cb[s];
            if (cb.size() < words && !cb.resize(words)) return set_err(GL_OUT_OF_MEMORY), base;
            for (uint32_t i = 0; i < kMaxClipPlanes * 4u; ++i) {
                uint32_t& w = cb[slot * 4u + i];
                const uint32_t v = fbits(g.clip_planes[i / 4u][i % 4u]);
                if (w != v) w = v, ++p.cb_gen[s];
            }
            return id;
        }
    }
    if (clamp) return base;
    if (!p.vs_raw_id) p.vs_raw_id = create_vertex_shader(last, false);
    return p.vs_raw_id ? p.vs_raw_id : base;
}

// Fragment program with the alpha test (GL 2.1 section 4.1.4) of alpha function code af (ff_alpha_code) on
// colour output 0 against word ref of constant buffer 0, like Mesa's nir_lower_alpha_test: the colour goes to a temporary
// that is tested and stored before every return and at the end. False when the program writes no testable colour.
bool lower_alpha_test(gpu::shader::Module& out, uint32_t af, uint32_t ref, bool clamp) {
    namespace S = gpu::shader;
    uint32_t o = 0;
    while (o < out.outputs.size() && !(out.outputs[o].sem == S::Sem::kColor && out.outputs[o].index == 0)) ++o;
    if (o == out.outputs.size()) return false;
    for (const S::Inst& in : out.code)
        if (in.dst.file == S::File::kOutput && in.dst.index == o && in.dst.rel != S::kNoRel) return false;
    const uint32_t slot = ref / 4u;
    out.cbuf(0, slot + 1);
    const uint32_t col = out.temp(), cmp = out.temp();
    // Fragments are discarded when the test fails: NEVER always, else the negated comparison
    constexpr S::Op kFail[8] = {S::Op::kNop, S::Op::kNop, S::Op::kSge, S::Op::kSne,
                                S::Op::kSgt, S::Op::kSle, S::Op::kSeq, S::Op::kSlt};
    wrap_output(out, o, col, [&] {
        if (af == 1u) {
            out.emit(S::Op::kKill);
        } else {
            // With fragment clamping the test sees the clamped colour (GL 3.0 section 3.8)
            out.emit(S::Op::kMov, S::rdst(cmp, 1), S::rsrc(col, S::swz_rep(3))).dst.sat = clamp;
            out.emit(kFail[af], S::rdst(cmp, 1), S::rsrc(cmp, S::swz_rep(0)), S::csrc(0, slot, S::swz_rep(static_cast<uint8_t>(ref % 4u))));
            out.emit(S::Op::kKill, {}, S::rsrc(cmp, S::swz_rep(0)));
        }
        out.emit(S::Op::kMov, S::odst(o, out.outputs[o].mask), S::rsrc(col));
    });
    out.early_depth = false;
    return !out.failed() && S::validate(out);
}

// Point sprites (GL 2.1 section 3.3): texture coordinate sets in `sets` read (s, t, 0, 1) of the point instead.
// faces: only polygons of this facing (1 front, 2 back) are points, 3 all primitives. False when nothing is read.
bool lower_point_coords(gpu::shader::Module& m, uint32_t sets, uint32_t faces) {
    namespace S = gpu::shader;
    const uint32_t n = static_cast<uint32_t>(m.inputs.size());
    auto replaced = [&](uint32_t i) {
        return m.inputs[i].sem == S::Sem::kTexCoord && m.inputs[i].index < 32u && (sets >> m.inputs[i].index & 1u);
    };
    bool any = false, rel = false;
    for (uint32_t i = 0; i < n; ++i) any |= replaced(i);
    if (!any) return false;
    for (const S::Inst& in : m.code)
        for (const S::Src& s : in.src) rel |= s.file == S::File::kInput && s.rel != S::kNoRel;
    const uint32_t base = m.temp(n), zw = m.imm_f(0.0f, 0.0f, 0.0f, 1.0f);
    const uint32_t pc = m.input(S::Sem::kPointCoord, 0, S::Interp::kSmooth, 3);
    const uint32_t face = faces == 3u ? 0u : m.input(S::Sem::kFrontFace, 0, S::Interp::kFlat, 1);
    if (rel) m.array(base, n); // indexed reads of gl_TexCoord need all inputs side by side
    Vec<S::Inst> code = static_cast<Vec<S::Inst>&&>(m.code);
    m.code = Vec<S::Inst>{};
    for (uint32_t i = 0; i < n; ++i) {
        if (replaced(i) && faces != 3u) {
            const S::Src f = S::isrc(face, S::swz_rep(0));
            auto pick = [&](uint32_t mask, S::Src point) {
                const S::Src in = S::isrc(i);
                m.emit(S::Op::kSel, S::rdst(base + i, static_cast<uint8_t>(mask)), f, faces == 1u ? point : in, faces == 1u ? in : point);
            };
            pick(3, S::isrc(pc)), pick(12, S::msrc(zw));
        } else if (replaced(i)) {
            m.emit(S::Op::kMov, S::rdst(base + i, 3), S::isrc(pc));
            m.emit(S::Op::kMov, S::rdst(base + i, 12), S::msrc(zw));
        } else if (rel) {
            m.emit(S::Op::kMov, S::rdst(base + i), S::isrc(i));
        }
    }
    for (S::Inst in : code) {
        for (S::Src& s : in.src)
            if (s.file == S::File::kInput && s.index < n && (s.rel != S::kNoRel || replaced(s.index)))
                s.file = S::File::kTemp, s.index += base;
        m.code.push(in);
    }
    return !m.failed() && S::validate(m);
}

bool compile_ff(gpu::shader::Stage stage, sl::Shader& out) {
    const char* src = stage == gpu::shader::Stage::kVertex ? kFfVertex : kFfFragment;
    sl::compile(stage, src, cstr_len(src), S()->opt, out);
    if (!built(out)) return false;
    out.flags |= sl::kShFixedFunction;
    return true;
}
// Index in there, kBindStages for other enums and types the context does not have
uint32_t stage_of(GLenum type) {
    uint32_t s = 0;
    while (s < kBindStages && kStageKinds[s].type != type) ++s;
    const bool have = s < sl::kLinkGeometry || (s == sl::kLinkGeometry ? gs_ok() : s < sl::kLinkStages ? tess_ok() : compute_ok());
    return have ? s : kBindStages;
}

// Pipe shaders of every stage of the program; the last one before rasterization clamps colours
bool create_stages(ProgObj& p) {
    if (p.prg.compute) return p.cs_id = create_pipe_shader(p.prg.vs);
    bool ok = true;
    for (uint32_t s = 0; s < sl::kLinkStages; ++s)
        if (p.prg.has(s)) ok &= (stage_id(p, s) = s == sl::kLinkFragment ? create_pipe_shader(p.prg.fs) : create_vertex_shader(p.prg.stage(s), s == p.prg.last())) != 0;
    return ok;
}

bool compile_combined_stage(const ProgObj& p, GLenum gl_stage, gpu::shader::Stage stage,
                            sl::Shader& out, Vec<char>& log) {
    Vec<const char*> srcs;
    Vec<size_t> lens;
    for (GLuint name : p.attached) {
        Obj* o = obj(name);
        if (!o || o->kind != kObjShader || o->s->type != gl_stage) continue;
        if (!srcs.push(o->s->src.data()) || !lens.push(o->s->src.size())) return log_no_memory(log);
    }
    sl::compile_units(stage, srcs.data(), lens.data(), static_cast<uint32_t>(srcs.size()), S()->opt, out);
    return built(out) || (log_copy(log, out.log), false);
}

// Components transform feedback records per vertex, and per varying in separate mode, within the pipe's limit
uint32_t max_cap_comps() {
    const uint32_t m = ctx().pipe_caps.max_xfb_components;
    return m && m < abi::kPipeMaxStreamDecls ? m : abi::kPipeMaxStreamDecls;
}
uint32_t max_cap_sep_comps() {
    const uint32_t m = ctx().pipe_caps.max_xfb_components;
    return m && m < 16u ? m : 16u;
}

// Before a link or a load; returns whether the executables stay until it succeeds
bool begin_link(ProgObj& p) {
    GlslState* st = S();
    state_changed(kSgAll);
    // A program in use keeps its executables until a relink succeeds (GL 2.1 section 2.15.3)
    const bool keep = (st->cur == &p || p.pipe_refs) && p.exec;
    if (p.pipe_refs) st->pipe_stale = true;
    if (!keep) {
        release_link(p);
        p.exec = false;
        p.prg = sl::Program{};
    }
    p.linked = p.validated = false;
    return keep;
}

// Program without shaders: fixed-function fallback
void install_empty(ProgObj& p, bool keep) {
    if (keep) release_link(p), p.exec = false, p.prg = sl::Program{};
    p.linked = true, p.linked_retrievable = p.retrievable;
}

void link_program(ProgObj& p) {
    const bool keep = begin_link(p);
    sl::Program np;
    const sl::Shader* shs[kBindStages] = {}; // compute at kLinkStages
    uint32_t num[kBindStages] = {};
    constexpr uint32_t kCs = sl::kLinkStages;
    for (GLuint name : p.attached) {
        Obj* o = obj(name);
        if (!o || o->kind != kObjShader) continue;
        const uint32_t s = stage_of(o->s->type);
        shs[s] = &o->s->sh, ++num[s];
        if (!o->s->compiled) return set_log(p.log, "error: attached shader is not compiled");
    }
    uint32_t others = 0;
    for (uint32_t s = 0; s < kCs; ++s) others += num[s];
    sl::Shader joined[kBindStages]; // of several shader objects, or the fixed-function stand-in
    for (uint32_t s = 0; s < kBindStages; ++s) {
        if (num[kCs] && others) return set_log(p.log, "error: compute shaders do not link with shaders of other types");
        if (num[s] < 2) continue;
        // The text has no rule for symbols two modules of one stage would share; Mesa refuses them too
        for (GLuint name : p.attached)
            if (const Obj* o = obj(name); o && o->kind == kObjShader && o->s->spirv && stage_of(o->s->type) == s)
                return set_log(p.log, "error: more than one shader of a type with a SPIR-V module among them");
        if (!compile_combined_stage(p, kStageKinds[s].type, kStageKinds[s].stage, joined[s], p.log)) return;
        shs[s] = &joined[s];
    }
    if (num[kCs]) {
        sl::link_compute(*shs[kCs], np, p.separable);
        if (!built(np)) return log_copy(p.log, np.log);
        return install_program(p, np, keep, false, false);
    }
    if (!num[0] && others > num[1] && !p.separable) return set_log(p.log, "error: geometry and tessellation shaders need a vertex shader");
    if (!others) {
        if (ctx().core) return set_log(p.log, "error: no shader objects are attached");
        // OpenGL 2.0 compatibility profile allows linking an empty program (fixed-function fallback).
        return install_empty(p, keep);
    }
    for (uint32_t s = 0; s < 2; ++s) {
        if (shs[s]) continue;
        if (!compile_ff(kStageKinds[s].stage, joined[s])) return log_copy(p.log, joined[s].log);
        shs[s] = &joined[s];
    }
    Vec<sl::AttribBinding> binds, frag;
    for (size_t i = 0; i < p.bind_off.size(); ++i) binds.push({p.bind_names.data() + p.bind_off[i], p.bind_loc[i]});
    for (size_t i = 0; i < p.frag_off.size(); ++i) frag.push({p.bind_names.data() + p.frag_off[i], p.frag_loc[i] & ~kFragIndex1, p.frag_loc[i] >> 31});
    Vec<const char*> names;
    for (uint32_t off : p.cap_off) names.push(p.cap_names.data() + off);
    if (binds.failed() || frag.failed() || names.failed()) return void(log_no_memory(p.log));
    const sl::Capture cap{names.data(), static_cast<uint32_t>(names.size()), p.cap_separate,
                          p.cap_separate ? max_cap_sep_comps() : max_cap_comps()};
    sl::link(*shs[0], *shs[1], binds.data(), binds.size(), np, frag.data(), frag.size(), cap, shs[sl::kLinkGeometry], p.separable,
             shs[sl::kLinkControl], shs[sl::kLinkEval]);
    if (!built(np)) return log_copy(p.log, np.log);
    install_program(p, np, keep, num[0] != 0, num[1] != 0);
}

// Makes a linked program the executables of p
void install_program(ProgObj& p, sl::Program& np, bool keep, bool own_vs, bool own_fs) {
    GlslState* st = S();
    if (keep) release_link(p);
    p.exec = false;
    p.prg = static_cast<sl::Program&&>(np);
    log_copy(p.log, p.prg.log);
    bool cb_ok = true; // reset() also forgets a failure of the link before
    for (uint32_t s = 0; s < sl::kLinkStages; ++s) {
        p.cb[s].reset();
        p.cb[s].append(p.prg.defaults[s].data(), p.prg.defaults[s].size());
        cb_ok &= !p.cb[s].failed();
    }
    p.sg_stale = kSgAll;
    p.units.reset();
    p.units.resize(p.prg.samplers.size());
    p.block_bind.reset();
    p.block_bind.resize(p.prg.blocks.size());
    p.storage_bind.clear(), p.image_unit.clear();
    cb_ok &= p.storage_bind.resize(p.prg.storage.size()) && p.image_unit.resize(p.prg.images.size());
    p.builtins.clear();
    for (auto& d : p.draw_param) d[0] = d[1] = 0u;
    p.num_samples = 0u;
    for (uint32_t i = 0; i < p.prg.uniforms.size(); ++i) {
        const sl::Uniform& u = p.prg.uniforms[i];
        if (u.builtin) cb_ok &= add_builtin(p, i);
        for (uint32_t k = 0; u.binding != sl::kNoSlot && k < u.array && u.sampler + k < p.units.size(); ++k)
            p.units[u.sampler + k] = static_cast<uint8_t>(u.binding + k);
        for (uint32_t k = 0; u.binding != sl::kNoSlot && u.image != sl::kNoSlot && k < u.array && u.image + k < p.image_unit.size(); ++k)
            p.image_unit[u.image + k] = static_cast<uint8_t>(u.binding + k);
    }
    for (uint32_t i = 0; i < p.storage_bind.size(); ++i)
        if (p.prg.storage[i].binding != sl::kNoSlot) p.storage_bind[i] = p.prg.storage[i].binding;
    for (uint32_t i = 0; i < p.block_bind.size(); ++i)
        if (p.prg.blocks[i].binding != sl::kNoSlot) p.block_bind[i] = p.prg.blocks[i].binding;
    p.clash = -1;
    flush_tris();
    if (!create_stages(p) || !cb_ok || p.units.failed() || p.block_bind.failed()) {
        release_link(p);
        return void(log_no_memory(p.log));
    }
    p.linked = p.exec = p.user_fs = true, p.linked_retrievable = p.retrievable;
    p.own_vs = own_vs && !p.prg.compute, p.own_fs = own_fs && !p.prg.compute;
    for (uint32_t& gen : p.cb_gen) ++gen;
    for (const ProgObj*& o : st->cb_owner)
        if (o == &p) o = nullptr;
}

// --- Uniform access -----------------------------------------------------------------------------

bool is_float_type(sl::GlType t) {
    return t == sl::GlType::kFloat || t == sl::GlType::kVec2 || t == sl::GlType::kVec3 || t == sl::GlType::kVec4;
}
bool is_int_type(sl::GlType t) {
    return t == sl::GlType::kInt || t == sl::GlType::kIVec2 || t == sl::GlType::kIVec3 || t == sl::GlType::kIVec4;
}
bool is_uint_type(sl::GlType t) { return t == sl::GlType::kUint || (t >= sl::GlType::kUVec2 && t <= sl::GlType::kUVec4); }
bool is_bool_type(sl::GlType t) {
    return t == sl::GlType::kBool || t == sl::GlType::kBVec2 || t == sl::GlType::kBVec3 || t == sl::GlType::kBVec4;
}
bool is_sampler_type(sl::GlType t) {
    return (t >= sl::GlType::kSampler1D && t <= sl::GlType::kSampler2DRectShadow) ||
           (t >= sl::GlType::kSampler1DArray && t <= sl::GlType::kSamplerCubeShadow) ||
           (t >= sl::GlType::kISampler1D && t <= sl::GlType::kUSamplerBuffer) ||
           (t >= sl::GlType::kSamplerCubeArray && t <= sl::GlType::kUSamplerCubeArray) ||
           (t >= sl::GlType::kSampler2DMS && t <= sl::GlType::kUSampler2DMSArray);
}
bool is_mat_type(sl::GlType t) {
    return (t >= sl::GlType::kMat2 && t <= sl::GlType::kMat4) || (t >= sl::GlType::kMat2x3 && t <= sl::GlType::kMat4x3) ||
           (t >= sl::GlType::kDMat2 && t <= sl::GlType::kDMat4x3);
}

void store_double(ProgObj& p, const sl::Uniform& u, uint32_t i, double v) {
    const uint64_t w = __builtin_bit_cast(uint64_t, v);
    store_uniform(p, u, i, static_cast<uint32_t>(w)), store_uniform(p, u, i + 1u, static_cast<uint32_t>(w >> 32));
}

// Resolves a location of the current program; nullptr (with error) when invalid, or for location -1.
// glUniform* without a program in use change the active program of the bound pipeline object
ProgObj* pipeline_active_prog() {
    Obj* o = obj(pipeline_active());
    return o && o->kind == kObjProgram ? o->p : nullptr;
}

const sl::Uniform* uniform_at(GLint loc, ProgObj*& p, uint32_t& elem) {
    GlslState* st = S();
    p = !st ? nullptr : st->uni_prog ? st->uni_prog : st->cur_name ? st->cur : pipeline_active_prog();
    if (!p || !p->exec) { set_err(GL_INVALID_OPERATION); return nullptr; }
    if (loc == -1) return nullptr;
    const sl::UniformLoc at = loc >= 0 && static_cast<uint32_t>(loc) < p->prg.locations.size() ? p->prg.locations[static_cast<uint32_t>(loc)]
                                                                                                : sl::UniformLoc{};
    if (at.uniform == sl::kInactiveUniform) return nullptr; // ignored without an error
    if (at.uniform == sl::kNoSlot) return set_err(GL_INVALID_OPERATION), nullptr;
    elem = at.element;
    return &p->prg.uniforms[at.uniform];
}

// glUniform{n}{f,i,ui,d}[v]: values as f32, i32, u32 or f64 bits per component
void set_uniform(GLint loc, uint32_t n, GLsizei count, const void* vals, GLenum src) {
    const bool is_float = src == GL_FLOAT;
    const size_t bytes = (count > 0 ? static_cast<size_t>(count) : 0u) * n * (src == GL_DOUBLE ? 8u : 4u);
    if (gl_compile_data(vals, bytes, [=](const void* d) { set_uniform(loc, n, count, d, src); })) return;
    ProgObj* p;
    uint32_t elem;
    if (count < 0) return set_err(GL_INVALID_VALUE);
    const sl::Uniform* u = uniform_at(loc, p, elem);
    if (!u || !count) return;
    if (is_mat_type(u->type) || (count > 1 && !u->is_array) || u->rows != n || sl::is_double(u->type) != (src == GL_DOUBLE))
        return set_err(GL_INVALID_OPERATION);
    const bool samp = is_sampler_type(u->type), bl = is_bool_type(u->type), dbl = src == GL_DOUBLE;
    if (u->image == sl::kNoSlot && !bl && !dbl && (samp || is_int_type(u->type) ? src != GL_INT : is_uint_type(u->type) ? src != GL_UNSIGNED_INT : !is_float))
        return set_err(GL_INVALID_OPERATION);
    const uint32_t cnt = static_cast<uint32_t>(count) < u->array - elem ? static_cast<uint32_t>(count) : u->array - elem;
    const auto* f = static_cast<const float*>(vals);
    const auto* iv = static_cast<const int32_t*>(vals);
    if (samp) {
        for (uint32_t k = 0; k < cnt; ++k)
            if (iv[k] < 0 || static_cast<uint32_t>(iv[k]) >= image_units()) return set_err(GL_INVALID_VALUE);
        for (uint32_t k = 0; k < cnt; ++k)
            if (u->sampler + elem + k < p->units.size()) p->units[u->sampler + elem + k] = static_cast<uint8_t>(iv[k]);
        p->clash = -1;
        state_changed(kSgTex);
        return;
    }
    if (u->image != sl::kNoSlot) {
        if (src != GL_INT || n != 1) return set_err(GL_INVALID_OPERATION);
        for (uint32_t k = 0; k < cnt; ++k)
            if (iv[k] < 0 || static_cast<uint32_t>(iv[k]) >= kMaxImageUnits) return set_err(GL_INVALID_VALUE);
        for (uint32_t k = 0; k < cnt; ++k)
            if (u->image + elem + k < p->image_unit.size()) p->image_unit[u->image + elem + k] = static_cast<uint8_t>(iv[k]);
        return;
    }
    for (uint32_t i = 0; dbl && i < cnt * n; ++i)
        store_double(*p, *u, (elem + i / n) * u->col_slots() * 4u + i % n * 2u, static_cast<const double*>(vals)[i]);
    for (uint32_t k = 0; !dbl && k < cnt; ++k)
        for (uint32_t c = 0; c < n; ++c) {
            const uint32_t i = k * n + c;
            uint32_t w = is_float ? fbits(f[i]) : static_cast<uint32_t>(iv[i]);
            if (bl) w = (is_float ? f[i] != 0.0f : iv[i] != 0) ? 1u : 0u;
            store_uniform(*p, *u, (elem + k) * 4u + c, w);
        }
}

uint32_t type_bytes(GLenum t) {
    switch (t) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: return 1;
    case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_HALF_FLOAT: return 2;
    case GL_DOUBLE: return 8;
    default: return 4;
    }
}

uint32_t elem_bytes(GLint size, GLenum type) { return attr_word(type) ? 4u : static_cast<uint32_t>(size) * type_bytes(type); }

bool make_src(const void* ptr, uint32_t vbo, GLint size, GLenum type, bool norm, GLsizei stride, Src& s) {
    GlContext& g = ctx();
    const bool bgra = size == GL_BGRA;
    if (bgra) size = 4;
    s = {nullptr, 0, 0, size, type, norm, stride ? static_cast<uint32_t>(stride) : elem_bytes(size, type)};
    s.bgra = bgra;
    if (vbo) {
        const GlBuffer* buf = find_buf(g, vbo);
        if (!buf || !buf->ptr) return false;
        const uintptr_t off = reinterpret_cast<uintptr_t>(ptr);
        if (off >= buf->size) return false;
        s.vbo = vbo, s.off = static_cast<uint32_t>(off), s.cpu = buf->ptr + off;
        return true;
    }
    s.cpu = static_cast<const uint8_t*>(ptr);
    return s.cpu != nullptr;
}

bool attrib_src(const GlContext& g, uint32_t i, Src& s) {
    const GlVertexAttrib& a = g.attribs[i];
    const GlVertexBinding& b = g.attribs[a.binding].bind;
    if (!make_src(reinterpret_cast<const void*>(b.off + a.rel), b.buf, a.size, a.type, a.normalized, 0, s)) return false;
    s.stride = b.stride, s.divisor = b.divisor, s.integer = a.integer, s.dbl = a.dbl;
    return true;
}

// Doubles 0 and 1 of an element, or with half the ones after them
bool attr_half(Src& s, bool half) {
    if (!s.dbl || s.size <= 2) return !half;
    if (half) s.cpu += 16, s.off += 16u, s.size -= 2;
    else s.size = 2;
    return true;
}

AttrIn input_at(const sl::Program& p, uint32_t input) {
    AttrIn r{input, input, false, false};
    each_input(p, [&](const AttrIn& in) { in.input == input ? void(r = in) : void(); });
    return r;
}

// Array source of an input, else its current value in cur (always with arrays false).
bool attr_source(const AttrIn& in, Src& s, float* cur, bool arrays) {
    GlContext& g = ctx();
    const uint32_t loc = in.loc;
    const bool builtin = in.builtin;
    set4(cur, 0.0f, 0.0f, 0.0f, 1.0f);
    if (builtin) {
        // Generic attribute 0 aliases gl_Vertex and takes precedence over the vertex array (GL 2.1 section 2.7)
        if (loc == 0 && arrays && g.attribs[0].enabled) return attrib_src(g, 0, s) && attr_half(s, false);
        if (loc == 0 && arrays && g.va_pos_en)
            return make_src(g.va_pos_ptr, g.va_pos_vbo, g.va_pos_sz, g.va_pos_type, false, g.va_pos_stride, s);
        if (loc == 2) {
            if (arrays && g.va_norm_en) return make_src(g.va_norm_ptr, g.va_norm_vbo, 3, g.va_norm_type, true, g.va_norm_stride, s);
            set4(cur, g.cur_nx, g.cur_ny, g.cur_nz, 1.0f);
        } else if (loc == 3) {
            if (arrays && g.va_col_en) return make_src(g.va_col_ptr, g.va_col_vbo, g.va_col_sz, g.va_col_type, true, g.va_col_stride, s);
            set4(cur, g.cur_r, g.cur_g, g.cur_b, g.cur_a);
        } else if (loc == 4) {
            if (arrays && g.va_sec_en) return make_src(g.va_sec_ptr, g.va_sec_vbo, g.va_sec_sz, g.va_sec_type, true, g.va_sec_stride, s);
            set4(cur, g.cur_sec_r, g.cur_sec_g, g.cur_sec_b, 1.0f);
        } else if (loc == 5) {
            if (arrays && g.va_fog_en) return make_src(g.va_fog_ptr, g.va_fog_vbo, 1, g.va_fog_type, false, g.va_fog_stride, s);
            cur[0] = g.cur_fog_coord;
        } else if (loc >= 8 && loc - 8u < kMaxTexUnits) {
            const GlTexUnit& tu = g.tex_units[loc - 8u];
            if (arrays && tu.va_uv_en) return make_src(tu.va_uv_ptr, tu.va_uv_vbo, tu.va_uv_sz, tu.va_uv_type, false, tu.va_uv_stride, s);
            set4(cur, tu.cur_u, tu.cur_v, tu.cur_r, tu.cur_q);
        }
        if (loc == 0 || !arrays || !g.attribs[loc].enabled) return false; // generic arrays alias the built-ins
    }
    if (arrays && g.attribs[loc].enabled) return attrib_src(g, loc, s) && attr_half(s, in.half);
    // Generic attribute 0 is the vertex: without its own array it takes the vertex array (GL 2.1 section 2.8)
    if (loc == 0 && arrays && g.va_pos_en && !in.half)
        return make_src(g.va_pos_ptr, g.va_pos_vbo, g.va_pos_sz, g.va_pos_type, false, g.va_pos_stride, s);
    if (!builtin) __builtin_memcpy(cur, g.attr_cur[loc] + (in.half ? 4 : 0), 16);
    return false;
}

float read_comp(const uint8_t* p, GLenum type, bool norm) {
    switch (type) {
    case GL_BYTE: { int8_t v; __builtin_memcpy(&v, p, 1); return norm ? static_cast<float>(from_snorm(v, 8)) : v; }
    case GL_UNSIGNED_BYTE: return norm ? *p / 255.0f : *p;
    case GL_SHORT: { int16_t v; __builtin_memcpy(&v, p, 2); return norm ? static_cast<float>(from_snorm(v, 16)) : v; }
    case GL_UNSIGNED_SHORT: { uint16_t v; __builtin_memcpy(&v, p, 2); return norm ? v / 65535.0f : v; }
    case GL_INT: {
        int32_t v; __builtin_memcpy(&v, p, 4);
        return norm ? static_cast<float>(from_snorm(v, 32)) : static_cast<float>(v);
    }
    case GL_UNSIGNED_INT: {
        uint32_t v; __builtin_memcpy(&v, p, 4);
        return norm ? static_cast<float>(v / 4294967295.0) : static_cast<float>(v);
    }
    case GL_DOUBLE: { double v; __builtin_memcpy(&v, p, 8); return static_cast<float>(v); }
    case GL_HALF_FLOAT: { uint16_t v; __builtin_memcpy(&v, p, 2); return gpu::sw::h2f(v); }
    case GL_FIXED: { int32_t v; __builtin_memcpy(&v, p, 4); return static_cast<float>(v) / 65536.0f; } // s15.16, never normalized
    default: { float v; __builtin_memcpy(&v, p, 4); return v; }
    }
}

// Components of the element at p
uint32_t read_int(const uint8_t* p, GLenum type) {
    uint32_t v = 0;
    __builtin_memcpy(&v, p, type_bytes(type));
    if (type == GL_BYTE || type == GL_SHORT) {
        const uint32_t sh = type == GL_BYTE ? 24u : 16u;
        v = static_cast<uint32_t>(static_cast<int32_t>(v << sh) >> sh);
    }
    return v;
}

void read_elem(const Src& s, const uint8_t* p, float* out) {
    const uint32_t n = static_cast<uint32_t>(s.size), tb = type_bytes(s.type);
    for (uint32_t c = 0; s.dbl && c < n; ++c) {
        uint64_t v;
        __builtin_memcpy(&v, p + c * 8u, 8);
        const uint32_t w[2] = {static_cast<uint32_t>(v), static_cast<uint32_t>(v >> 32)};
        __builtin_memcpy(out + c * 2u, w, 8);
    }
    if (s.dbl) return;
    for (uint32_t c = 0; s.integer && c < n; ++c) {
        const uint32_t v = read_int(p + c * tb, s.type);
        __builtin_memcpy(out + c, &v, 4);
    }
    if (s.integer) return;
    if (attr_word(s.type)) {
        uint32_t v;
        __builtin_memcpy(&v, p, 4);
        for (uint32_t c = 0; c < n; ++c) out[c] = packed_comp(v, s.type, s.bgra && c < 3u ? 2u - c : c, s.norm);
        return;
    }
    for (uint32_t c = 0; c < n; ++c) out[c] = read_comp(p + (s.bgra && c < 3u ? 2u - c : c) * tb, s.type, s.norm);
}

abi::PipeFmt uint_fmt(uint32_t n) {
    constexpr abi::PipeFmt f[] = {abi::PipeFmt::kR32Uint, abi::PipeFmt::kR32G32Uint, abi::PipeFmt::kR32G32B32Uint,
                                  abi::PipeFmt::kR32G32B32A32Uint};
    return n - 1u < 4u ? f[n - 1u] : abi::PipeFmt::kNone;
}

// Input of the linked program read as words: int, uint, double and their vectors
bool attr_int(const ProgObj& p, uint32_t loc) {
    for (const sl::AttribHalf& h : p.prg.attrib_halves)
        if (loc == h.input) return true;
    for (const sl::Attribute& a : p.prg.attribs) {
        const uint32_t t = static_cast<uint32_t>(a.type);
        if (loc >= a.location && loc < a.location + a.locs)
            return sl::is_double(a.type) || t == GL_INT || t == GL_UNSIGNED_INT || (t >= GL_INT_VEC2 && t <= GL_INT_VEC4) || (t >= 0x8DC6u && t <= 0x8DC8u);
    }
    return false;
}

// Pipe format the GPU fetches directly; kNone when the data must be converted.
abi::PipeFmt direct_fmt(const Src& s) {
    using F = abi::PipeFmt;
    if (s.size < 1 || s.size > 4 || s.bgra) return F::kNone;
    const uint32_t n = static_cast<uint32_t>(s.size);
    if (s.dbl) return n <= 2u && !abi::is_big_endian() ? uint_fmt(s.words()) : F::kNone;
    if (s.integer) {
        switch (s.type) {
        case GL_INT: case GL_UNSIGNED_INT: return uint_fmt(n);
        case GL_UNSIGNED_BYTE: return n == 4 ? F::kR8G8B8A8Uint : F::kNone;
        case GL_BYTE: return n == 4 ? F::kR8G8B8A8Sint : F::kNone;
        case GL_SHORT: return n == 2 ? F::kR16G16Sint : n == 4 ? F::kR16G16B16A16Sint : F::kNone;
        default: return F::kNone;
        }
    }
    switch (s.type) {
    case GL_FLOAT: { constexpr F f[] = {F::kR32Float, F::kR32G32Float, F::kR32G32B32Float, F::kR32G32B32A32Float}; return f[n - 1]; }
    case GL_UNSIGNED_BYTE: return n == 4 ? (s.norm ? F::kR8G8B8A8Unorm : F::kR8G8B8A8Uscaled) : F::kNone;
    case GL_BYTE: return n == 4 && s.norm ? F::kR8G8B8A8Snorm : F::kNone;
    case GL_SHORT:
        if (n == 2) return s.norm ? F::kR16G16Snorm : F::kR16G16Sscaled;
        return n == 4 ? (s.norm ? F::kR16G16B16A16Snorm : F::kR16G16B16A16Sscaled) : F::kNone;
    case GL_UNSIGNED_SHORT:
        return !s.norm ? F::kNone : n == 2 ? F::kR16G16Unorm : n == 4 ? F::kR16G16B16A16Unorm : F::kNone;
    case GL_UNSIGNED_INT_10F_11F_11F_REV:
        return glsl_fmt_caps(F::kR11G11B10Float, 0u) & abi::kFmtCapVertex ? F::kR11G11B10Float : F::kNone;
    default: return F::kNone;
    }
}

abi::PipeFmt float_fmt(uint32_t n) {
    constexpr abi::PipeFmt f[] = {abi::PipeFmt::kR32Float, abi::PipeFmt::kR32G32Float, abi::PipeFmt::kR32G32B32Float,
                                  abi::PipeFmt::kR32G32B32A32Float};
    return f[n - 1];
}

uint32_t mirror_pages(const Mirror& m) {
    return (m.bytes + 4095u) / 4096u;
}

void release_spares(Mirror& m) {
    if (auto* r = m.spares) {
        for (uint32_t i = 0; i < r->count; ++i) gem_close(r->handles[i]);
        S()->spare_count -= r->count;
        S()->spare_pages -= r->count * mirror_pages(m);
        gpu::destroy(r);
        m.spares = nullptr;
    }
}

void release_mirror(Mirror& m) {
    release_spares(m);
    gem_close(m.handle);
}

// A whole replacement need not overwrite a buffer the last draw is reading.
// Keep up to 96 generations of a frequently replaced store. Even after wrap,
// kBufWrite still orders any genuine conflicts against the GPU. Allocation
// of a spare is optional, bounded in both handles and pages per context.
void rename_mirror(Mirror& m) {
    GlslState* st = S();
    if (st->no_spares) return;
    const uint32_t pages = mirror_pages(m);
    const bool room = st->spare_count < 512 && st->spare_pages + pages <= 2048; // 8 MiB
    if (!m.spares && room) m.spares = gpu::make<MirrorRing>();
    auto* r = m.spares;
    if (!r) return;
    // Allow three frames of this buffer's observed replacement rate.
    // A once-per-frame update should not grow to the per-buffer limit.
    if (r->frame != ctx().swaps) {
        r->frame = ctx().swaps;
        r->replacements = 0;
    }
    ++r->replacements;
    if (room && r->count < sizeof(r->handles) / sizeof(r->handles[0]) &&
        r->count + 1 < 3 * r->replacements) {
        abi::DrmReq req{};
        req.flags = abi::kGemFlagBuffer;
        req.width = m.bytes;
        st->trying_spare = true;
        const uint32_t h = gem_create(req);
        st->trying_spare = false;
        if (h) {
            ++st->spare_count;
            st->spare_pages += pages;
            r->handles[r->count++] = m.handle;
            m.handle = h;
            return;
        }
    }
    if (r->count) {
        const uint32_t h = r->handles[r->next];
        r->handles[r->next] = m.handle;
        if (++r->next == r->count) r->next = 0;
        m.handle = h;
    }
}

// GPU copy of a GL buffer object, refreshed when the CPU copy changed. The next command reads bytes [at, at + n).
uint32_t mirror(uint32_t id, size_t at, size_t n) {
    GlContext& g = ctx();
    GlslState* st = S();
    const GlBuffer* gb = find_buf(g, id);
    if (!gb || !gb->ptr) return 0;
    Mirror* mp = st->mirrors.ensure(id);
    if (!mp) return set_err(GL_OUT_OF_MEMORY), 0u;
    Mirror& m = *mp;
    if (gb->seen) glsl_buffer_refresh(id, at, n);
    if (m.gpu) return m.handle;
    const uint32_t bytes = static_cast<uint32_t>(gb->size);
    if (!m.handle || m.bytes < bytes) {
        release_mirror(m);
        m.handle = gem_buffer(bytes), m.bytes = bytes, m.dirty = true;
        if (!m.handle) return 0;
    } else if (m.dirty && (g.caps & abi::kDrmCapBufferedFlip) && m.bytes <= 65536u &&
               !gb->immutable && !gb->texels && (gb->usage == GL_STREAM_DRAW || gb->usage == GL_DYNAMIC_DRAW)) {
        rename_mirror(m);
    }
    auto upload = [&](size_t lo, size_t hi) {
        if (gb->seen) __builtin_memcpy(gb->seen + lo, gb->ptr + lo, hi - lo);
        buf_write(m.handle, static_cast<uint32_t>(lo), (gb->seen ? gb->seen : gb->ptr) + lo, static_cast<uint32_t>(hi - lo));
    };
    if (m.dirty) upload(0, bytes);
    for (size_t i = 0; !m.dirty && i < m.parts.v.count; ++i) upload(m.parts.v[i].lo, m.parts.v[i].hi);
    m.parts.clear();
    m.dirty = m.gpu = false;
    return m.handle;
}


// Space for one draw's streamed data; the buffer holds at least two draws so wrapping never overwrites
// data of the draw being assembled.
bool stream_reserve(uint32_t bytes) {
    GlslState* st = S();
    if (2u * bytes > st->stream_bytes) {
        uint32_t sz = st->stream_bytes ? st->stream_bytes : 1u << 20;
        while (sz < 2u * bytes) sz *= 2u;
        uint32_t h = 0, shm_id = 0;
        uint8_t* cpu = nullptr;
        if (ctx().caps & abi::kDrmCapShmBuffer) {
            abi::DrmReq r{};
            r.flags = abi::kGemFlagBuffer | abi::kGemFlagShm;
            r.width = sz;
            abi::DrmResp resp{};
            h = gem_create(r, &resp);
            if (h && resp.shm_id) {
                cpu = shm_buf_map(resp.shm_id, sz);
                if (cpu) shm_id = resp.shm_id;
            }
        }
        if (!h) h = gem_buffer(sz);
        if (!h) return false;
        if (st->stream_shm_id) {
            flush_cs();
            if (!hw_fixed(ctx())) sync_finish();
            shm_buf_unmap(st->stream_shm_id);
        }
        gem_close(st->stream_h);
        st->stream_h = h, st->stream_bytes = sz, st->stream_pos = 0, st->stream_slice = 0;
        for (bool& f : st->stream_fenced) f = false;
        st->stream_shm_id = shm_id, st->stream_cpu = cpu;
    }
    const bool sliced = st->stream_cpu != nullptr && !hw_fixed(ctx()) && st->stream_bytes >= kStreamSlices * 4096u;
    const uint32_t slice_sz = sliced ? (st->stream_bytes / kStreamSlices) : 0u;
    auto fence_slice = [&](uint32_t s) {
        if (!sliced || s >= kStreamSlices || st->stream_fenced[s]) return;
        query_cmd(abi::GpuCmdOp::kPipeQueryBegin, kStreamFenceBase + s, static_cast<uint32_t>(abi::PipeQueryType::kFence));
        query_cmd(abi::GpuCmdOp::kPipeQueryEnd, kStreamFenceBase + s);
        st->stream_fenced[s] = true;
    };
    auto wait_slice = [&](uint32_t s) {
        if (!sliced || s >= kStreamSlices || !st->stream_fenced[s]) return;
        uint64_t v = 0;
        (void)query_poll(kStreamFenceBase + s, true, v);
        st->stream_fenced[s] = false;
    };
    if (st->stream_pos + bytes > st->stream_bytes) {
        if (sliced) {
            // The final draw may extend across several slices.
            for (uint32_t s = st->stream_slice; s < kStreamSlices; ++s) fence_slice(s);
            flush_cs();
            st->stream_pos = 0;
            st->stream_slice = 0;
        } else {
            if (st->stream_cpu) {
                flush_cs();
                if (!hw_fixed(ctx())) sync_finish();
            }
            st->stream_pos = 0;
        }
    }
    if (sliced && bytes > 0u) {
        const uint32_t first_s = st->stream_pos / slice_sz;
        const uint32_t last_s = (st->stream_pos + bytes - 1u) / slice_sz;
        if (first_s > st->stream_slice) {
            for (uint32_t s = st->stream_slice; s < first_s && s < kStreamSlices; ++s) fence_slice(s);
        }
        for (uint32_t s = first_s; s <= last_s && s < kStreamSlices; ++s) wait_slice(s);
        // Remember the first slice still in use. The draw is submitted
        // after this reservation, so none of its slices can be fenced yet.
        st->stream_slice = first_s;
    }
    return true;
}

uint32_t stream_put(const void* data, uint32_t n) {
    GlslState* st = S();
    const uint32_t off = st->stream_pos;
    if (st->stream_cpu) {
        if (n) __builtin_memcpy(st->stream_cpu + off, data, n);
    } else {
        buf_write(st->stream_h, off, data, n);
    }
    st->stream_pos = (off + n + 15u) & ~15u;
    return off;
}

bool stream_alloc_direct(uint32_t n, uint32_t& off, uint8_t*& dst) {
    GlslState* st = S();
    if (st->stream_cpu) {
        off = st->stream_pos;
        dst = st->stream_cpu + off;
        st->stream_pos = (off + n + 15u) & ~15u;
        return true;
    }
    if (n > kCsPayload || n > payload_room(n)) return false;
    off = st->stream_pos;
    const uint32_t a[3] = {st->stream_h, off, n};
    dst = push_payload(GpuCmdOp::kBufWrite, a, 3, n);
    if (!dst) return false;
    st->stream_pos = (off + n + 15u) & ~15u;
    return true;
}

uint32_t stream_handle() { return S()->stream_h; }

// --- Pipeline state -----------------------------------------------------------------------------

uint32_t compare(GLenum f) { return f >= GL_NEVER && f <= GL_ALWAYS ? f - GL_NEVER : 7u; }

} // namespace glint
