// OpenGL 4.3: storage buffers, compute shaders, images, stores of fragment and vertex shaders, clip control, texture reads
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "GL/gl.h"
#include "gl4.h"
#include "gltest.h"
#include "shaders.h"
#include "libc/stdlib.h"

using namespace gltest;

namespace {

const char* const kHead = "#version 150\n#extension GL_ARB_compute_shader : enable\n#extension GL_ARB_shader_storage_buffer_object : enable\n"
                          "#extension GL_ARB_shader_image_load_store : enable\n#extension GL_ARB_shader_image_size : enable\n"
                          "#extension GL_ARB_shader_atomic_counters : enable\n#extension GL_ARB_shader_atomic_counter_ops : enable\n"
                          "#extension GL_ARB_shading_language_420pack : enable\n#extension GL_ARB_explicit_attrib_location : enable\n"
                          "#extension GL_ARB_shader_bit_encoding : enable\n#extension GL_ARB_texture_cube_map_array : enable\n#line 1\n";

constexpr GLuint kAny = 0x5a5a5a5au; // an expected word that is not compared

struct Words {
    explicit Words(size_t count) : n(count), w(static_cast<GLuint*>(calloc(count ? count : 1, 4))) {
        if (!w) printf("  no memory for %u words\n", static_cast<unsigned>(count)), n = 0, g_ok = false, g_no_memory = true;
    }
    ~Words() { free(w); }
    Words(const Words&) = delete;
    Words& operator=(const Words&) = delete;
    void fill(GLuint v) {
        for (size_t i = 0; i < n; ++i) w[i] = v;
    }
    GLuint& operator[](size_t i) { return w[i]; }

    size_t  n;
    GLuint* w;
};

struct Buffer {
    explicit Buffer(size_t words, const void* data = nullptr) : n(words) {
        glGenBuffers(1, &id), glBindBuffer(GL_COPY_WRITE_BUFFER, id);
        glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(words * 4), data, GL_DYNAMIC_COPY);
        if (!data) fill(0);
    }
    explicit Buffer(const Words& w) : Buffer(w.n, w.w) {}
    ~Buffer() { glDeleteBuffers(1, &id); }
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    void fill(GLuint v) {
        Words w(n);
        w.fill(v), glBindBuffer(GL_COPY_WRITE_BUFFER, id), glBufferSubData(GL_COPY_WRITE_BUFFER, 0, static_cast<GLsizeiptr>(w.n * 4), w.w);
    }
    void bind(GLuint at, GLenum target = GL_SHADER_STORAGE_BUFFER) const { glBindBufferBase(target, at, id); }

    GLuint id = 0;
    size_t n;
};

bool same(const char* what, const GLuint* got, const GLuint* want, size_t n) {
    int bad = 0;
    for (size_t i = 0; i < n; ++i)
        if (got[i] != want[i] && want[i] != kAny && ++bad <= 4) printf("  %s %u: %x, not %x\n", what, static_cast<unsigned>(i), got[i], want[i]);
    if (bad > 4) printf("  %s: %d of %u differ\n", what, bad, static_cast<unsigned>(n));
    if (bad) g_ok = false;
    return !bad;
}

// Compares a buffer, read by a map or by a copy
bool holds(const char* what, const Buffer& b, const GLuint* want, size_t n, bool map = false) {
    if (has("GL_ARB_shader_image_load_store") || has("GL_ARB_shader_storage_buffer_object")) glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    glBindBuffer(GL_COPY_READ_BUFFER, b.id);
    if (map) {
        const void* p = glMapBufferRange(GL_COPY_READ_BUFFER, 0, static_cast<GLsizeiptr>(n * 4), GL_MAP_READ_BIT);
        if (!p) return printf("  %s: not mapped\n", what), g_ok = false;
        const bool ok = same(what, static_cast<const GLuint*>(p), want, n);
        glUnmapBuffer(GL_COPY_READ_BUFFER);
        return ok;
    }
    Words got(n);
    glGetBufferSubData(GL_COPY_READ_BUFFER, 0, static_cast<GLsizeiptr>(got.n * 4), got.w);
    return same(what, got.w, want, got.n);
}
bool holds(const char* what, const Buffer& b, const Words& want, bool map = false) { return holds(what, b, want.w, want.n, map); }

void that(bool ok, const char* what) {
    if (!ok) printf("  %s\n", what), g_ok = false;
}
void raises(GLenum want, const char* what) {
    const GLenum e = glGetError();
    if (e != want) printf("  %s: error %x, not %x\n", what, e, want), g_ok = false;
    while (glGetError()) {}
}

GLint limit(GLenum pname) {
    GLint v = 0;
    glGetIntegerv(pname, &v);
    return v;
}

GLuint bits(float f) {
    GLuint u;
    return memcpy(&u, &f, 4), u;
}

GLuint compute(const char* src) {
    const GLuint p = glCreateProgram();
    attach(p, GL_COMPUTE_SHADER, src, kHead);
    return link(p);
}
GLuint pipeline(const char* vs, const char* fs) { // no vertex shader: one triangle over the whole target
    const GLuint p = glCreateProgram();
    attach(p, GL_VERTEX_SHADER, vs ? vs : kVs, vs ? kHead : ""), attach(p, GL_FRAGMENT_SHADER, fs, kHead);
    return link(p);
}
void set(GLuint p, const char* name, GLint v) { glUniform1i(glGetUniformLocation(p, name), v); }

void dispatch(GLuint p, GLuint x, GLuint y = 1, GLuint z = 1) { glUseProgram(p), glDispatchCompute(x, y, z), glMemoryBarrier(GL_ALL_BARRIER_BITS); }

// ---- Storage buffers ----

void std430_layout() {
    const GLuint p = compute(
        "layout(local_size_x = 1) in;\nstruct S { vec3 a; float b; vec2 c; int d; mat3 m; };\n"
        "#define BODY float f; vec3 v; float w[3]; vec2 p[2]; vec3 q[2]; S s[2]; mat2x3 m; uint tail[];\n"
        "layout(std430, binding = 0) readonly buffer A { BODY } a;\nlayout(std430, binding = 1) writeonly buffer B { BODY } b;\n"
        "layout(std430, binding = 2) writeonly buffer L { float v[]; } l;\n"
        "layout(std140, binding = 3) readonly buffer P { float x[2]; vec3 y; float z; S t; layout(row_major) mat2x3 r; } c;\n"
        "int n = 0;\nvoid put(float v) { l.v[n++] = v; }\nvoid put3(vec3 v) { put(v.x); put(v.y); put(v.z); }\n"
        "void put_s(S s) { put3(s.a); put(s.b); put(s.c.x); put(s.c.y); put(float(s.d)); for (int i = 0; i < 3; ++i) put3(s.m[i]); }\n"
        "void main() {\n"
        "  put(a.f); put3(a.v); for (int i = 0; i < 3; ++i) put(a.w[i]);\n"
        "  for (int i = 0; i < 2; ++i) { put(a.p[i].x); put(a.p[i].y); }\n"
        "  for (int i = 0; i < 2; ++i) put3(a.q[i]);\n  for (int i = 0; i < 2; ++i) put_s(a.s[i]);\n"
        "  for (int i = 0; i < 2; ++i) put3(a.m[i]);\n  for (int i = 0; i < a.tail.length(); ++i) put(float(a.tail[i]));\n"
        "  put(c.x[0]); put(c.x[1]); put3(c.y); put(c.z); put_s(c.t); put3(c.r[0]); put3(c.r[1]);\n"
        "  b.f = a.f; b.v = a.v; b.w = a.w; b.p = a.p; b.q = a.q; b.s[1] = a.s[1]; b.m = a.m;\n"
        "  b.s[0].a = a.s[0].a; b.s[0].b = a.s[0].b; b.s[0].c = a.s[0].c; b.s[0].d = a.s[0].d;\n"
        "  for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) b.s[0].m[i][k] = a.s[0].m[i][k];\n"
        "  for (int i = 0; i < b.tail.length(); ++i) b.tail[i] = a.tail[i];\n}");
    // Word offsets of all scalars in the order of the list
    static const GLubyte kAt[] = {0, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 16, 17, 18, 20, 21, 22,
                                  24, 25, 26, 27, 28, 29, 30, 32, 33, 34, 36, 37, 38, 40, 41, 42,
                                  44, 45, 46, 47, 48, 49, 50, 52, 53, 54, 56, 57, 58, 60, 61, 62,
                                  64, 65, 66, 68, 69, 70, 72, 73, 74, 75};
    static const GLubyte kAt140[] = {0, 4, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 20, 21, 22, 24, 25, 26, 28, 29, 30, 32, 36, 40, 33, 37, 41};
    constexpr size_t n = sizeof kAt, n140 = sizeof kAt140;
    Words in(76), in140(44), list(n + n140), out(76);
    out.fill(kAny);
    for (GLuint i = 0; i < 76; ++i) in[i] = i == 30 || i == 50 || i >= 72 ? i : bits(static_cast<float>(i));
    for (GLuint i = 0; i < 44; ++i) in140[i] = i == 18 ? 1018u : bits(static_cast<float>(1000 + i));
    for (size_t i = 0; i < n; ++i) list[i] = bits(kAt[i]), out[kAt[i]] = in[kAt[i]];
    for (size_t i = 0; i < n140; ++i) list[n + i] = bits(1000.0f + kAt140[i]);
    Buffer a(in), b(76), l(n + n140), c(in140);
    a.bind(0), b.bind(1), l.bind(2), c.bind(3);
    dispatch(p, 1);
    holds("loaded", l, list), holds("stored, word", b, out, true);
    glDeleteProgram(p);
}

void ranges_length() {
    const GLuint p = compute("layout(local_size_x = 1) in;\nstruct T { uint a, b, c; };\n"
                             "layout(std430, binding = 1) buffer A { uint n; vec3 d[]; } a;\nlayout(std430, binding = 3) buffer B { uint n; vec3 d[]; } b;\n"
                             "layout(std430, binding = 4) buffer C { uint n; T d[]; } c;\nlayout(std430) buffer D { uint n; T d[]; } d;\n"
                             "void main() {\n  a.n = uint(a.d.length()); b.n = uint(b.d.length()); c.n = uint(c.d.length()); d.n = uint(d.d.length());\n"
                             "  for (int i = 0; i < a.d.length(); ++i) a.d[i] = vec3(i, i + 1, i + 2);\n  for (int i = 0; i < b.d.length(); ++i) b.d[i] = vec3(i, i + 2, i + 4);\n"
                             "  for (int i = 0; i < c.d.length(); ++i) c.d[i] = T(1u, 2u, uint(i));\n  for (int i = 0; i < d.d.length(); ++i) d.d[i] = T(3u, 4u, uint(i));\n}");
    glShaderStorageBlockBinding(p, glGetProgramResourceIndex(p, GL_SHADER_STORAGE_BLOCK, "D"), 6);
    const GLint align = limit(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT);
    that(align >= 1 && align <= 256, "offset alignment above 256");
    static const GLubyte kSize[4] = {64, 100, 128, 200}, kBinding[4] = {1, 3, 4, 6}; // bytes
    constexpr GLuint kStep = 64; // words, the second range is the first one in the buffer
    Words want(6 * kStep);
    want.fill(0xdeadbeefu);
    Buffer b(want);
    for (GLuint i = 0; i < 4; ++i) {
        const GLuint at = (i ^ 1u) + 1u, head = i < 2 ? 4u : 1u, stride = i < 2 ? 4u : 3u, len = (kSize[i] / 4u - head) / stride;
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, kBinding[i], b.id, static_cast<GLintptr>(at * kStep * 4u), kSize[i]);
        GLuint* w = want.w + at * kStep;
        w[0] = len;
        for (GLuint k = 0; k < len; ++k) {
            GLuint* e = w + head + k * stride;
            if (i < 2) e[0] = bits(static_cast<float>(k)), e[1] = bits(static_cast<float>(k + 1 + i)), e[2] = bits(static_cast<float>(k + 2 + 2 * i)), e[3] = kAny;
            else e[0] = i * 2 - 3, e[1] = i * 2 - 2, e[2] = k;
        }
    }
    GLint64 start = 0, size = 0;
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 3, &start), glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 3, &size);
    that(start == 256 && size == 100, "range of binding 3 not returned");
    dispatch(p, 1), holds("word", b, want);
    glDeleteProgram(p);
}

void atomics() {
    // One invocation: results and returned values
    GLuint p = compute("layout(local_size_x = 1) in;\nlayout(std430, binding = 0) coherent buffer B { uint u[9]; int i[9]; uint ru[9]; int ri[9]; };\nvoid main() {\n"
                       "  ru[0] = atomicAdd(u[0], 5u); ru[1] = atomicMin(u[1], 4000000000u); ru[2] = atomicMax(u[2], 4000000000u); ru[3] = atomicAnd(u[3], 0xff0u);\n"
                       "  ru[4] = atomicOr(u[4], 15u); ru[5] = atomicXor(u[5], 255u); ru[6] = atomicExchange(u[6], 77u);\n"
                       "  ru[7] = atomicCompSwap(u[7], 100u, 9u); ru[8] = atomicCompSwap(u[8], 1u, 9u);\n"
                       "  ri[0] = atomicAdd(i[0], -7); ri[1] = atomicMin(i[1], 5); ri[2] = atomicMax(i[2], 5); ri[3] = atomicAnd(i[3], 255);\n"
                       "  ri[4] = atomicOr(i[4], 1); ri[5] = atomicXor(i[5], -1); ri[6] = atomicExchange(i[6], -77);\n"
                       "  ri[7] = atomicCompSwap(i[7], -100, 9); ri[8] = atomicCompSwap(i[8], 1, 9);\n}");
    static const GLint kAfter[18] = {105, 100, static_cast<GLint>(4000000000u), 0x60, 0x6f, 0x9b, 77, 9, 100, -107, -100, 5, 0x9c, -99, 99, -77, 9, -100};
    Words in(36), want(36);
    for (int i = 0; i < 18; ++i) in[i] = want[18 + i] = static_cast<GLuint>(i < 9 ? 100 : -100), want[i] = static_cast<GLuint>(kAfter[i]);
    {
        Buffer b(in);
        b.bind(0), dispatch(p, 1), holds("operation", b, want);
    }
    glDeleteProgram(p);
    // 1024 invocations at the same words; increments and exchanges return each value once
    p = compute("layout(local_size_x = 64) in;\nlayout(std430, binding = 0) coherent buffer B { uint n, lo, hi, an, xo, ex, cs, pad; uint set[32]; };\n"
                "layout(std430, binding = 1) coherent buffer S { uint seen[1024]; uint old[1025]; };\nvoid main() {\n  uint id = gl_GlobalInvocationID.x;\n"
                "  atomicAdd(seen[atomicAdd(n, 1u)], 1u); atomicMin(lo, id + 10u); atomicMax(hi, id); atomicAnd(an, ~(1u << (id & 31u)));\n"
                "  atomicXor(xo, id * 0x9e3779b9u); atomicOr(set[id >> 5], 1u << (id & 31u)); atomicAdd(old[atomicExchange(ex, id + 1u)], 1u);\n"
                "  if (id < 128u) { uint e = 0u, r; while ((r = atomicCompSwap(cs, e, e + 3u)) != e) e = r; }\n}");
    Words b0(40), b1(40), one(1024 + 1025);
    b0[1] = b0[3] = ~0u;
    b1.fill(~0u), b1[0] = 1024, b1[1] = 10, b1[2] = 1023, b1[3] = b1[4] = b1[7] = 0, b1[5] = kAny, b1[6] = 384;
    for (GLuint i = 0; i < 1024; ++i) b1[4] ^= i * 0x9e3779b9u;
    one.fill(1);
    Buffer b(b0), s(2049);
    b.bind(0), s.bind(1), dispatch(p, 16);
    GLuint last = 0;
    glBindBuffer(GL_COPY_READ_BUFFER, b.id), glGetBufferSubData(GL_COPY_READ_BUFFER, 20, 4, &last);
    that(last >= 1 && last <= 1024, "value of the last exchange out of range");
    if (last <= 1024) one[1024 + last] = 0; // what the last exchange stored is still there
    holds("word", b, b1), holds("value returned", s, one);
    glDeleteProgram(p);
}

// Vertices, indices and draw parameters that a compute shader writes
void vertex_data() {
    const GLuint c = compute("layout(local_size_x = 4) in;\nstruct V { vec2 pos; vec3 col; };\nuniform int turn;\n"
                             "layout(std430, binding = 0) writeonly buffer A { float v[]; };\nlayout(std430, binding = 1) writeonly buffer B { uint e[]; };\n"
                             "layout(std430, binding = 2) writeonly buffer C { uint d[]; };\nvoid main() {\n"
                             "  uint k = gl_LocalInvocationIndex, q = gl_WorkGroupID.x, at = (q * 4u + k) * 5u;\n"
                             "  vec2 p = vec2(q & 1u, q >> 1) - 1.0 + vec2(k & 1u, k >> 1);\n  v[at] = p.x; v[at + 1u] = p.y;\n"
                             "  v[at + 2u] = float(q + 1u) / 4.0; v[at + 3u] = float(turn) / 2.0; v[at + 4u] = float(3u - q) / 4.0;\n"
                             "  if (k == 0u) { uint b = q * 4u, i = q * 6u; e[i] = b; e[i + 1u] = e[i + 5u] = b + 1u; e[i + 2u] = e[i + 4u] = b + 2u; e[i + 3u] = b + 3u; }\n"
                             "  if (gl_GlobalInvocationID.x == 0u) { d[0] = 24u; d[1] = 1u; d[2] = 0u; d[3] = 0u; d[4] = 0u; }\n}");
    const GLuint p = pipeline("layout(location = 0) in vec2 pos; layout(location = 1) in vec3 col; flat out vec3 f; void main() { gl_Position = vec4(pos, 0.5, 1); f = col; }",
                              "flat in vec3 f; out vec4 o; void main() { o = vec4(f, 1); }");
    const bool indirect = has("GL_ARB_draw_indirect");
    Buffer v(80), e(24), d(5);
    glBindBuffer(GL_ARRAY_BUFFER, v.id), glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e.id);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, nullptr), glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, reinterpret_cast<const GLvoid*>(8));
    glEnableVertexAttribArray(0), glEnableVertexAttribArray(1), clear();
    glEnable(GL_SCISSOR_TEST);
    // The second dispatch changes the buffers that the first draw used
    for (int k = 0; k < 2; ++k) {
        v.bind(0), e.bind(1), d.bind(2);
        glUseProgram(c), set(c, "turn", k + 1), glDispatchCompute(4, 1, 1);
        glMemoryBarrier(GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT | GL_ELEMENT_ARRAY_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
        glScissor(k * kN / 2, 0, kN / 2, kN), glUseProgram(p);
        if (indirect) glBindBuffer(GL_DRAW_INDIRECT_BUFFER, d.id), glDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr);
        else glDrawElements(GL_TRIANGLES, 24, GL_UNSIGNED_INT, nullptr);
    }
    glDisable(GL_SCISSOR_TEST), read();
    for (int y = 1; y < kN; y += 3)
        for (int x = 1; x < kN; x += 3) {
            const int q = x / 16 + y / 16 * 2;
            expect(x, y, static_cast<float>(q + 1) / 4, x < 16 ? 0.5f : 1.0f, static_cast<float>(3 - q) / 4);
        }
    if (indirect) glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    glDeleteProgram(c), glDeleteProgram(p);
}

// ---- Compute shaders ----

void compute_ids() {
    const GLuint p = compute("layout(local_size_x = 4, local_size_y = 3, local_size_z = 2) in;\nlayout(std430, binding = 0) writeonly buffer B { uvec4 o[]; };\n"
                             "uint pack(uvec3 v) { return v.x | v.y << 8 | v.z << 16; }\nvoid main() {\n"
                             "  uvec3 g = gl_GlobalInvocationID, n = gl_NumWorkGroups * gl_WorkGroupSize;\n"
                             "  o[g.x + n.x * (g.y + n.y * g.z)] = uvec4(pack(g), pack(gl_WorkGroupID), pack(gl_LocalInvocationID), gl_LocalInvocationIndex | pack(gl_NumWorkGroups) << 8);\n}");
    GLint size[3] = {};
    glGetProgramiv(p, GL_COMPUTE_WORK_GROUP_SIZE, size);
    that(size[0] == 4 && size[1] == 3 && size[2] == 2, "work group size of the program");
    constexpr GLuint kX = 5 * 4, kY = 4 * 3, kZ = 3 * 2;
    Words want(kX * kY * kZ * 4);
    for (GLuint z = 0, i = 0; z < kZ; ++z)
        for (GLuint y = 0; y < kY; ++y)
            for (GLuint x = 0; x < kX; ++x) {
                want[i++] = x | y << 8 | z << 16, want[i++] = x / 4 | y / 3 << 8 | z / 2 << 16, want[i++] = x % 4 | y % 3 << 8 | z % 2 << 16;
                want[i++] = (x % 4 + 4 * (y % 3) + 12 * (z % 2)) | 5u << 8 | 4u << 16 | 3u << 24;
            }
    Buffer b(want.n);
    b.bind(0), dispatch(p, 5, 4, 3), holds("word", b, want);
    glDeleteProgram(p);
}

// Two bindings of one buffer must see a single allocation. Each invocation
// writes disjoint words, including a partial final subgroup.
void compute_alias() {
    const GLuint p = compute("layout(local_size_x = 17) in;\n"
                             "layout(std430, binding = 0) buffer A { uint a[]; };\n"
                             "layout(std430, binding = 1) buffer B { uint b[]; };\n"
                             "void main() { uint i = gl_GlobalInvocationID.x;\n"
                             "  a[2u*i] = 3u*i+1u; b[2u*i+1u] = 5u*i+2u; }\n");
    Words want(17 * 3 * 2);
    for (GLuint i = 0; 2 * i < want.n; ++i) want[i * 2] = 3 * i + 1, want[i * 2 + 1] = 5 * i + 2;
    Buffer b(want.n);
    b.bind(0), b.bind(1), dispatch(p, 3), holds("aliased storage", b, want);
    glDeleteProgram(p);
}

void compute_shared() {
    GLuint p = compute("layout(local_size_x = 128) in;\nshared uint a[128], total;\nshared int low;\nlayout(std430, binding = 0) writeonly buffer B { uvec4 o[]; };\nvoid main() {\n"
                       "  uint l = gl_LocalInvocationIndex, g = gl_WorkGroupID.x;\n  if (l == 0u) { total = 0u; low = 1000000; }\n"
                       "  a[l] = l * l + g * 1000u;\n  memoryBarrierShared(); barrier();\n"
                       "  uint v = a[(l + 37u) & 127u];\n  atomicAdd(total, v); atomicMin(low, int(l) - 50);\n  memoryBarrierShared(); barrier();\n"
                       "  a[(l + 1u) & 127u] = v ^ total;\n  memoryBarrierShared(); barrier();\n  o[g * 128u + l] = uvec4(v, total, uint(low), a[l]);\n}");
    Words want(5 * 128 * 4);
    for (GLuint g = 0, i = 0; g < 5; ++g) {
        GLuint total = 0;
        for (GLuint l = 0; l < 128; ++l) total += l * l + g * 1000;
        auto v = [&](GLuint l) { return ((l + 37) & 127) * ((l + 37) & 127) + g * 1000; };
        for (GLuint l = 0; l < 128; ++l) want[i++] = v(l), want[i++] = total, want[i++] = static_cast<GLuint>(-50), want[i++] = v((l - 1) & 127) ^ total;
    }
    {
        Buffer b(want.n);
        b.bind(0), dispatch(p, 5), holds("word", b, want);
    }
    glDeleteProgram(p);
    // The largest group that every implementation has
    p = compute("layout(local_size_x = 32, local_size_y = 32) in;\nshared uint a[1024];\nlayout(std430, binding = 0) writeonly buffer B { uint o[]; };\nvoid main() {\n"
                "  uint l = gl_LocalInvocationIndex;\n  a[l] = l * 3u + gl_WorkGroupID.y;\n  memoryBarrierShared(); barrier();\n  o[gl_WorkGroupID.y * 1024u + l] = a[1023u - l];\n}");
    Words all(3 * 1024);
    for (GLuint i = 0; i < all.n; ++i) all[i] = (1023 - i % 1024) * 3 + i / 1024;
    Buffer b(all.n);
    b.bind(0), dispatch(p, 1, 3), holds("invocation of 1024", b, all);
    glDeleteProgram(p);
}

void compute_indirect() {
    const GLuint w = compute("layout(local_size_x = 1) in;\nlayout(std430, binding = 0) writeonly buffer A { uvec3 skip; uint a[]; };\n"
                             "void main() { a[0] = 3u; a[1] = 2u; a[2] = 2u; a[3] = 0u; a[4] = 5u; a[5] = 5u; a[6] = 7u; a[7] = 1u; a[8] = 1u; }");
    const GLuint p = compute("layout(local_size_x = 8) in;\nlayout(std430, binding = 1) coherent buffer B { uint n[4]; uint hit[96]; };\nvoid main() {\n"
                             "  uvec3 g = gl_WorkGroupID, s = gl_NumWorkGroups;\n  atomicAdd(n[0], 1u); atomicMax(n[1], s.x); atomicMax(n[2], s.y); atomicMax(n[3], s.z);\n"
                             "  atomicAdd(hit[gl_LocalInvocationID.x + 8u * (g.x + s.x * (g.y + s.y * g.z))], 1u);\n}");
    Buffer args(12);
    args.bind(0), dispatch(w, 1);
    glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, args.id);
    static const GLubyte kGroups[3][3] = {{3, 2, 2}, {0, 5, 5}, {7, 1, 1}};
    for (GLuint i = 0; i < 3; ++i) {
        Words want(100);
        const GLuint n = kGroups[i][0] * kGroups[i][1] * kGroups[i][2] * 8u;
        for (GLuint k = 0; n && k < 3; ++k) want[1 + k] = kGroups[i][k];
        want[0] = n;
        for (GLuint k = 0; k < n; ++k) want[4 + k] = 1;
        Buffer b(100);
        b.bind(1), glUseProgram(p), glDispatchComputeIndirect(static_cast<GLintptr>(12 + i * 12)), holds(i == 1 ? "no groups, word" : "word", b, want);
    }
    glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, 0), glDeleteProgram(w), glDeleteProgram(p);
}

// Dispatches that read what the one before wrote
void compute_chain() {
    const GLuint p = compute("layout(local_size_x = 50) in;\nuniform uint k;\nlayout(std430, binding = 0) readonly buffer A { uint a[1000]; };\nlayout(std430, binding = 1) writeonly buffer B { uint b[1000]; };\n"
                             "void main() { uint i = gl_GlobalInvocationID.x; b[i] = a[i] * 3u + a[(i + 1u) % 1000u] + k; }");
    const GLuint q = compute("layout(local_size_x = 50) in;\nlayout(std430, binding = 0) buffer A { uint a[]; };\nvoid main() { a[gl_GlobalInvocationID.x] = a[gl_GlobalInvocationID.x] * 5u + gl_WorkGroupID.x; }");
    Words x(1000), y(1000);
    for (GLuint i = 0; i < 1000; ++i) x[i] = i * i;
    Buffer b[2] = {Buffer(x), Buffer(1000)};
    glUseProgram(p);
    for (GLuint r = 0; r < 24; ++r) {
        b[r & 1].bind(0), b[~r & 1].bind(1), glUniform1ui(glGetUniformLocation(p, "k"), r);
        glDispatchCompute(20, 1, 1), glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        for (GLuint i = 0; i < 1000; ++i) y[i] = x[i] * 3 + x[(i + 1) % 1000] + r;
        memcpy(x.w, y.w, 4000);
    }
    glUseProgram(q), b[0].bind(0);
    for (int r = 0; r < 8; ++r) {
        glDispatchCompute(20, 1, 1), glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        for (GLuint i = 0; i < 1000; ++i) x[i] = x[i] * 5 + i / 50;
    }
    holds("element", b[0], x);
    glDeleteProgram(p), glDeleteProgram(q);
}

void compute_grid() {
    static const struct { const char* size; GLuint x, y, z, lx, ly; } kGrid[2] = {{"layout(local_size_x = 8, local_size_y = 8) in;\n", 67, 33, 2, 8, 8},
                                                                                {"layout(local_size_x = 1) in;\n", 3, 1031, 1, 1, 1}};
    for (const auto& g : kGrid) {
        char src[512];
        snprintf(src, sizeof src, "%slayout(std430, binding = 0) coherent buffer B { uint o[]; };\nvoid main() { uvec3 g = gl_GlobalInvocationID;\n"
                                  " uint i = g.x + gl_NumWorkGroups.x * gl_WorkGroupSize.x * (g.y + gl_NumWorkGroups.y * gl_WorkGroupSize.y * g.z); atomicAdd(o[i], i * 7u + 1u); }", g.size);
        const GLuint p = compute(src);
        Words want(g.x * g.y * g.z * g.lx * g.ly);
        for (GLuint i = 0; i < want.n; ++i) want[i] = i * 7 + 1;
        Buffer b(want.n);
        b.bind(0), dispatch(p, g.x, g.y, g.z), holds("invocation", b, want, true);
        glDeleteProgram(p);
    }
}

void compute_inputs() {
    const GLuint p = compute("layout(local_size_x = 4, local_size_y = 4) in;\nuniform vec4 k; uniform int n[3]; layout(std140) uniform U { vec4 c[2]; }; uniform sampler2D t;\n"
                             "layout(std430, binding = 0) writeonly buffer B { vec4 o[16]; };\nvoid main() {\n  ivec2 g = ivec2(gl_LocalInvocationID.xy); uint i = gl_LocalInvocationIndex;\n"
                             "  o[i] = i < 4u ? k * float(n[i % 3u]) : i < 8u ? c[i & 1u] * float(i) : i < 12u ? texelFetch(t, ivec2(g.x & 1, g.x >> 1), 1) : textureLod(t, vec2((float(g.x) + 0.5) / 4.0, 0.125), 0.0);\n}");
    static const GLfloat kK[4] = {1, -2, 0.5f, 8}, kC[8] = {1, 2, 3, 4, -1, -2, -3, -4};
    static const GLint kM[3] = {3, 5, -7};
    GLfloat texel[16][4], want[16][4];
    for (int i = 0; i < 64; ++i) texel[i / 4][i % 4] = static_cast<float>(i) * 0.75f;
    GLuint t;
    glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), glTexStorage2D(GL_TEXTURE_2D, 2, GL_RGBA32F, 4, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA, GL_FLOAT, texel), glTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, 2, 2, GL_RGBA, GL_FLOAT, texel + 8);
    Buffer u(8, kC), b(64);
    b.bind(0), u.bind(2, GL_UNIFORM_BUFFER), glUniformBlockBinding(p, glGetUniformBlockIndex(p, "U"), 2);
    glUseProgram(p), glUniform4fv(glGetUniformLocation(p, "k"), 1, kK), glUniform1iv(glGetUniformLocation(p, "n"), 3, kM), set(p, "t", 0);
    dispatch(p, 1);
    for (int i = 0; i < 16; ++i)
        for (int k = 0; k < 4; ++k)
            want[i][k] = i < 4 ? kK[k] * static_cast<float>(kM[i % 3]) : i < 8 ? kC[(i & 1) * 4 + k] * static_cast<float>(i) : texel[i < 12 ? i : i - 12][k];
    Words w(64);
    memcpy(w.w, want, sizeof want), holds("word", b, w);
    glDeleteTextures(1, &t);
    glDeleteProgram(p);
}

// ---- Images ----

struct Format {
    GLenum      ifmt;
    const char* layout;
    char        kind; // U and I: 32 bits, B: 8 bits, N: unorm8, F: float
    int         comps;
};
constexpr Format kFormats[] = {{GL_R32UI, "r32ui", 'U', 1},     {GL_R32I, "r32i", 'I', 1},       {GL_RGBA8, "rgba8", 'N', 4},   {GL_RGBA16F, "rgba16f", 'F', 4},   {GL_RGBA32F, "rgba32f", 'F', 4},
                               {GL_RGBA8UI, "rgba8ui", 'B', 4}, {GL_RGBA32UI, "rgba32ui", 'U', 4}, {GL_R32F, "r32f", 'F', 1}, {GL_RG16F, "rg16f", 'F', 2}};

const char* prefix(char kind) { return kind == 'U' || kind == 'B' ? "u" : kind == 'I' ? "i" : ""; }

// Component c of texel k: in GLSL and here, as the bits that the shader loads
const char* value(char kind) {
    return kind == 'U' ? "uvec4(k * 2654435761u, k * 3u, ~k, k + 9u)" : kind == 'I' ? "ivec4(k * 2654435761u)" : kind == 'B' ? "uvec4(k, k * 3u, ~k, k + 9u) & 255u"
         : kind == 'N' ? "vec4(uvec4(k, k * 3u, ~k, k + 9u) & 255u) / 255.0" : "vec4(k, k * 2u, 0u, k + 9u) * 0.25 - vec4(0, 100, 7, 0)";
}
float value_float(char kind, GLuint k, int c) {
    const GLuint v[4] = {k, k * 3, ~k, k + 9}, f[4] = {k, k * 2, 0, k + 9};
    static const float kLess[4] = {0, 100, 7, 0};
    return kind == 'N' ? static_cast<float>(v[c] & 255) / 255 : static_cast<float>(f[c]) * 0.25f - kLess[c];
}
GLuint value_bits(const Format& f, GLuint k, int c) {
    const bool whole = f.kind != 'N' && f.kind != 'F';
    if (c >= f.comps) return c < 3 ? 0u : whole ? 1u : bits(1);
    const GLuint v[4] = {f.kind == 'B' ? k : k * 2654435761u, k * 3, ~k, k + 9};
    return whole ? (f.kind == 'B' ? v[c] & 255 : v[c]) : bits(value_float(f.kind, k, c));
}

// Compares texels: floats of unorm formats may be rounded
void texels(const Format& f, const char* what, const GLuint* got, size_t count, int comps) {
    int bad = 0;
    for (size_t i = 0; i < count * static_cast<size_t>(comps); ++i) {
        const GLuint k = static_cast<GLuint>(i) / static_cast<GLuint>(comps);
        const int c = static_cast<int>(i % static_cast<size_t>(comps));
        GLuint want = value_bits(f, k, c);
        if (got[i] == want) continue;
        GLfloat a, b;
        memcpy(&a, &got[i], 4), memcpy(&b, &want, 4);
        if (f.kind == 'N' && close(a, b, 1e-5f)) continue;
        if (++bad <= 3) printf("  %s %s: texel %u.%d is %x, not %x\n", f.layout, what, k, c, got[i], want);
    }
    if (bad) printf("  %s %s: %d values differ\n", f.layout, what, bad), g_ok = false;
}

void image_formats() {
    constexpr GLuint kW = 37, kH = 21;
    for (const Format& f : kFormats) {
        char src[1024];
        const char* u = prefix(f.kind);
        const bool whole = f.kind != 'N' && f.kind != 'F';
        snprintf(src, sizeof src, "layout(local_size_x = 8, local_size_y = 8) in;\nlayout(%s, binding = 1) writeonly uniform %simage2D im;\n"
                                  "void main() { uvec2 c = gl_GlobalInvocationID.xy; uint k = c.x + c.y * 37u; imageStore(im, ivec2(c), %s); }", f.layout, u, value(f.kind));
        const GLuint store = compute(src);
        snprintf(src, sizeof src, "layout(local_size_x = 8, local_size_y = 8) in;\nlayout(%s, binding = 2) readonly uniform %simage2D im;\nlayout(std430, binding = 0) writeonly buffer B { uvec4 o[]; };\n"
                                  "void main() { uvec2 c = gl_GlobalInvocationID.xy; if (c.x < 37u && c.y < 21u) o[c.x + c.y * 37u] = %s(imageLoad(im, ivec2(c))); }",
                 f.layout, u, whole ? "uvec4" : "floatBitsToUint");
        const GLuint load = compute(src);
        GLuint t;
        glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), glTexStorage2D(GL_TEXTURE_2D, 1, f.ifmt, kW, kH), nearest(GL_TEXTURE_2D);
        glBindImageTexture(1, t, 0, GL_FALSE, 0, GL_WRITE_ONLY, f.ifmt), glBindImageTexture(2, t, 0, GL_FALSE, 0, GL_READ_ONLY, f.ifmt);
        Buffer b(kW * kH * 4);
        b.bind(0), dispatch(store, 5, 3), dispatch(load, 5, 3);
        Words got(kW * kH * 4);
        glBindBuffer(GL_COPY_READ_BUFFER, b.id), glGetBufferSubData(GL_COPY_READ_BUFFER, 0, kW * kH * 16, got.w);
        texels(f, "loaded", got.w, kW * kH, 4);
        glGetTexImage(GL_TEXTURE_2D, 0, whole ? GL_RGBA_INTEGER : GL_RGBA, whole ? (f.kind == 'I' ? GL_INT : GL_UNSIGNED_INT) : GL_FLOAT, got.w);
        texels(f, "read", got.w, kW * kH, 4);
        glBindImageTexture(1, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8), glBindImageTexture(2, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8);
        glDeleteTextures(1, &t), glDeleteProgram(store), glDeleteProgram(load);
    }
}

// Image units of another format than the texture
void image_reinterpret() {
    static const struct {
        GLenum ifmt, unit, format, type;
        const char *layout, *value;
        int  words;
        bool by_size; // otherwise in the same class, which every implementation takes
    } kCase[] = {{GL_RGBA8, GL_RGBA8UI, GL_RGBA, GL_UNSIGNED_BYTE, "rgba8ui", "uvec4(k, k * 3u, 255u - k, 7u) & 255u", 1, false},
                 {GL_RGBA8, GL_R32UI, GL_RGBA, GL_UNSIGNED_BYTE, "r32ui", "uvec4((k & 255u) | (k * 3u & 255u) << 8 | (255u - k & 255u) << 16 | 7u << 24)", 1, true},
                 {GL_R32F, GL_R32UI, GL_RED, GL_FLOAT, "r32ui", "uvec4(floatBitsToUint(float(k) * 1.5))", 1, false},
                 {GL_RGBA16F, GL_RG32UI, GL_RGBA, GL_HALF_FLOAT, "rg32ui", "uvec4(0x3c00u + k | 0xc000u << 16, k | 0x4400u << 16, 0, 0)", 2, true}};
    constexpr GLuint kW = 12;
    int at = 0;
    for (const auto& c : kCase) {
        GLuint t;
        GLint compat = 0;
        glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), glTexStorage2D(GL_TEXTURE_2D, 1, c.ifmt, kW, kW), nearest(GL_TEXTURE_2D);
        glGetTexParameteriv(GL_TEXTURE_2D, GL_IMAGE_FORMAT_COMPATIBILITY_TYPE, &compat);
        that(compat == GL_IMAGE_FORMAT_COMPATIBILITY_BY_SIZE || compat == GL_IMAGE_FORMAT_COMPATIBILITY_BY_CLASS, "no image format compatibility type");
        if (!c.by_size || compat == GL_IMAGE_FORMAT_COMPATIBILITY_BY_SIZE) {
            char src[512];
            snprintf(src, sizeof src, "layout(local_size_x = 4, local_size_y = 4) in;\nlayout(%s, binding = 0) writeonly uniform uimage2D im;\n"
                                      "void main() { uvec2 g = gl_GlobalInvocationID.xy; uint k = g.x + g.y * 12u; imageStore(im, ivec2(g), %s); }", c.layout, c.value);
            const GLuint p = compute(src);
            glBindImageTexture(0, t, 0, GL_FALSE, 0, GL_WRITE_ONLY, c.unit), dispatch(p, 3, 3);
            Words got(kW * kW * 2), want(kW * kW * 2);
            glGetTexImage(GL_TEXTURE_2D, 0, c.format, c.type, got.w);
            for (GLuint k = 0; k < kW * kW; ++k) {
                if (at < 2) {
                    const GLubyte v[4] = {static_cast<GLubyte>(k), static_cast<GLubyte>(k * 3), static_cast<GLubyte>(255 - k), 7};
                    memcpy(&want[k], v, 4);
                } else if (at == 2) want[k] = bits(static_cast<float>(k) * 1.5f);
                else {
                    const GLushort v[4] = {static_cast<GLushort>(0x3c00 + k), 0xc000, static_cast<GLushort>(k), 0x4400};
                    memcpy(&want[k * 2], v, 8);
                }
            }
            same(c.layout, got.w, want.w, kW * kW * static_cast<size_t>(c.words));
            glDeleteProgram(p);
        }
        glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8), glDeleteTextures(1, &t);
        ++at;
    }
}

struct Shape {
    GLenum      target;
    const char *type, *coord, *size; // of uvec3 c; size as a uvec3
    GLuint      w, h, d;
    const char* need;
};
constexpr Shape kShapes[] = {{GL_TEXTURE_1D, "uimage1D", "int(c.x)", "uvec3(imageSize(im), 1, 1)", 24, 1, 1, nullptr},
                             {GL_TEXTURE_2D, "uimage2D", "ivec2(c.xy)", "uvec3(imageSize(im), 1)", 12, 10, 1, nullptr},
                             {GL_TEXTURE_3D, "uimage3D", "ivec3(c)", "uvec3(imageSize(im))", 12, 10, 8, nullptr},
                             {GL_TEXTURE_CUBE_MAP, "uimageCube", "ivec3(c)", "uvec3(imageSize(im), 6)", 12, 12, 6, nullptr},
                             {GL_TEXTURE_1D_ARRAY, "uimage1DArray", "ivec2(c.xy)", "uvec3(imageSize(im), 1)", 24, 5, 1, nullptr},
                             {GL_TEXTURE_2D_ARRAY, "uimage2DArray", "ivec3(c)", "uvec3(imageSize(im))", 12, 10, 5, nullptr},
                             {GL_TEXTURE_CUBE_MAP_ARRAY, "uimageCubeArray", "ivec3(c)", "uvec3(imageSize(im)) * uvec3(1, 1, 6)", 12, 12, 12, "GL_ARB_texture_cube_map_array"},
                             {GL_TEXTURE_BUFFER, "uimageBuffer", "int(c.x)", "uvec3(imageSize(im), 1, 1)", 300, 1, 1, nullptr}};

struct Texture { // of GL_R32UI and shape s
    explicit Texture(const Shape& s, GLsizei levels) : target(s.target) {
        const GLsizei w = static_cast<GLsizei>(s.w), h = static_cast<GLsizei>(s.h), d = static_cast<GLsizei>(s.d);
        glGenTextures(1, &id), glBindTexture(target, id);
        if (target == GL_TEXTURE_BUFFER) glGenBuffers(1, &buf), glBindBuffer(GL_TEXTURE_BUFFER, buf), glBufferData(GL_TEXTURE_BUFFER, w * 4, nullptr, GL_DYNAMIC_COPY), glTexBuffer(target, GL_R32UI, buf);
        else if (target == GL_TEXTURE_1D) glTexStorage1D(target, levels, GL_R32UI, w);
        else if (target == GL_TEXTURE_2D || target == GL_TEXTURE_CUBE_MAP || target == GL_TEXTURE_1D_ARRAY) glTexStorage2D(target, levels, GL_R32UI, w, h);
        else glTexStorage3D(target, levels, GL_R32UI, w, h, d);
        if (target != GL_TEXTURE_BUFFER) nearest(target), glTexParameteri(target, GL_TEXTURE_MIN_FILTER, levels > 1 ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
    }
    ~Texture() { glDeleteTextures(1, &id), glDeleteBuffers(1, &buf); }
    Texture(const Texture&) = delete;
    Texture& operator=(const Texture&) = delete;

    void write(GLint level, GLsizei w, GLsizei h, GLsizei d, const GLuint* in) const {
        glBindTexture(target, id);
        if (target == GL_TEXTURE_BUFFER) glBindBuffer(GL_TEXTURE_BUFFER, buf), glBufferSubData(GL_TEXTURE_BUFFER, 0, w * 4, in);
        else if (target == GL_TEXTURE_CUBE_MAP)
            for (GLuint f = 0; f < 6; ++f) glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, level, 0, 0, w, h, GL_RED_INTEGER, GL_UNSIGNED_INT, in + f * static_cast<GLuint>(w * h));
        else if (target == GL_TEXTURE_2D) glTexSubImage2D(target, level, 0, 0, w, h, GL_RED_INTEGER, GL_UNSIGNED_INT, in);
        else glTexSubImage3D(target, level, 0, 0, 0, w, h, d, GL_RED_INTEGER, GL_UNSIGNED_INT, in);
    }
    void read(GLint level, GLuint* out, size_t face) const {
        glBindTexture(target, id);
        if (target == GL_TEXTURE_BUFFER) {
            GLint n = 0;
            glBindBuffer(GL_TEXTURE_BUFFER, buf), glGetBufferParameteriv(GL_TEXTURE_BUFFER, GL_BUFFER_SIZE, &n), glGetBufferSubData(GL_TEXTURE_BUFFER, 0, n, out);
        } else if (target == GL_TEXTURE_CUBE_MAP) {
            for (GLuint f = 0; f < 6; ++f) glGetTexImage(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, level, GL_RED_INTEGER, GL_UNSIGNED_INT, out + f * face);
        } else glGetTexImage(target, level, GL_RED_INTEGER, GL_UNSIGNED_INT, out);
    }

    GLenum target;
    GLuint id = 0, buf = 0;
};

// Every texel of every kind of image, with all layers bound: stored, read by the client, loaded, and the size
void image_targets() {
    for (const Shape& s : kShapes) {
        if (s.need && !has(s.need)) continue;
        char src[1024];
        snprintf(src, sizeof src, "layout(local_size_x = 1) in;\nlayout(r32ui, binding = 0) writeonly uniform %s im;\n"
                                  "void main() { uvec3 c = gl_GlobalInvocationID; imageStore(im, %s, uvec4((c.x + c.y * 64u + c.z * 4096u) * 70001u + 3u)); }", s.type, s.coord);
        const GLuint store = compute(src);
        snprintf(src, sizeof src, "layout(local_size_x = 1) in;\nlayout(r32ui, binding = 0) readonly uniform %s im;\nlayout(std430, binding = 0) writeonly buffer B { uint size[3]; uint o[]; };\n"
                                  "void main() { uvec3 c = gl_GlobalInvocationID, n = gl_NumWorkGroups, s = %s; o[c.x + n.x * (c.y + n.y * c.z)] = imageLoad(im, %s).x;"
                                  " if (c == uvec3(0)) { size[0] = s.x; size[1] = s.y; size[2] = s.z; } }", s.type, s.size, s.coord);
        const GLuint load = compute(src);
        const size_t n = s.w * s.h * s.d;
        Texture t(s, 1);
        Buffer b(n + 3);
        Words want(n + 3), got(n);
        want[0] = s.w, want[1] = s.h, want[2] = s.d;
        for (GLuint i = 0; i < n; ++i) want[3 + i] = (i % s.w + i / s.w % s.h * 64 + i / (s.w * s.h) * 4096) * 70001 + 3;
        glBindImageTexture(0, t.id, 0, GL_TRUE, 0, GL_READ_WRITE, GL_R32UI), b.bind(0);
        dispatch(store, s.w, s.h, s.d), dispatch(load, s.w, s.h, s.d);
        t.read(0, got.w, s.w * s.h);
        bool ok = same("texel", got.w, want.w + 3, n);
        ok = holds("size or loaded word", b, want) && ok;
        if (!ok) printf("  of %s\n", s.type);
        glDeleteProgram(store), glDeleteProgram(load);
    }
}

// Level 1 bound as one layer and with its layers; nothing else of the texture changes
void image_levels() {
    const GLuint one = compute("layout(local_size_x = 4, local_size_y = 4) in;\nlayout(r32ui, binding = 0) uniform uimage2D im;\nlayout(std430, binding = 0) writeonly buffer B { ivec2 size; };\n"
                               "void main() { ivec2 c = ivec2(gl_GlobalInvocationID.xy); imageStore(im, c, uvec4(imageLoad(im, c).x * 2u + uint(c.x + c.y * 8))); if (c == ivec2(0)) size = imageSize(im); }");
    static const struct { Shape s; GLuint d1; } kCase[] = {{{GL_TEXTURE_2D_ARRAY, "uimage2DArray", "", "", 16, 16, 4, nullptr}, 4},
                                                          {{GL_TEXTURE_CUBE_MAP, "uimageCube", "", "", 16, 16, 6, nullptr}, 6},
                                                          {{GL_TEXTURE_3D, "uimage3D", "", "", 16, 16, 8, nullptr}, 4}};
    for (const auto& c : kCase) {
        char src[512];
        snprintf(src, sizeof src, "layout(local_size_x = 4, local_size_y = 4) in;\nlayout(r32ui, binding = 0) uniform %s im;\n"
                                  "void main() { ivec3 c = ivec3(gl_GlobalInvocationID); imageStore(im, c, uvec4(imageLoad(im, c).x + uint(c.z) * 1000u)); }", c.s.type);
        const GLuint all = compute(src);
        Texture t(c.s, 3);
        Words init(16 * 16 * 8), got(16 * 16 * 8);
        for (GLuint i = 0; i < init.n; ++i) init[i] = 100000 + i;
        for (GLint l = 0; l < 3; ++l) {
            const GLsizei w = 16 >> l, d = c.s.target == GL_TEXTURE_3D ? 8 >> l : static_cast<GLsizei>(c.s.d);
            t.write(l, w, w, d, init.w);
        }
        Buffer b(2);
        static const GLuint kSize[2] = {8, 8};
        b.bind(0), glBindImageTexture(0, t.id, 1, GL_FALSE, 3, GL_READ_WRITE, GL_R32UI), dispatch(one, 2, 2);
        bool ok = holds("size", b, kSize, 2);
        glBindImageTexture(0, t.id, 1, GL_TRUE, 2, GL_READ_WRITE, GL_R32UI), dispatch(all, 2, 2, c.d1);
        for (GLint l = 0; l < 3; ++l) {
            const GLuint w = 16u >> l, d = c.s.target == GL_TEXTURE_3D ? 8u >> l : c.s.d;
            Words want(w * w * d);
            for (GLuint i = 0; i < want.n; ++i) {
                const GLuint z = i / (w * w);
                want[i] = l == 1 ? init[i] * (z == 3 ? 2 : 1) + (z == 3 ? i % 64 : 0) + z * 1000 : init[i];
            }
            t.read(l, got.w, w * w), ok = same(l == 1 ? "texel of level 1" : "texel of another level", got.w, want.w, want.n) && ok;
        }
        if (!ok) printf("  of %s\n", c.s.type);
        glDeleteProgram(all);
    }
    glDeleteProgram(one);
}

void image_atomics() {
    static const struct { const char *u, *fmt, *lo; GLenum ifmt; } kType[2] = {{"u", "r32ui", "4000000000u", GL_R32UI}, {"i", "r32i", "-5", GL_R32I}};
    // Values before, per operation after; -5 and 4000000000 tell signed from unsigned comparisons
    static const GLuint kAfter[2][9] = {{105, 100, 4000000000u, 100 & 0xf0, 100 | 15, 100 ^ 255, 77, 9, 100}, {105, static_cast<GLuint>(-5), 100, 100 & 0xf0, 100 | 15, 100 ^ 255, 77, 9, 100}};
    for (int k = 0; k < 2; ++k) {
        char src[1400];
        snprintf(src, sizeof src, "#define T %s\nlayout(local_size_x = 1) in;\nlayout(%s, binding = 0) coherent uniform %simage2D im;\nlayout(std430, binding = 0) writeonly buffer B { T r[9]; };\n"
                                  "#define P(x) im, ivec2(x, 1)\nvoid main() {\n  r[0] = imageAtomicAdd(P(0), T(5)); r[1] = imageAtomicMin(P(1), %s); r[2] = imageAtomicMax(P(2), %s); r[3] = imageAtomicAnd(P(3), T(240));\n"
                                  "  r[4] = imageAtomicOr(P(4), T(15)); r[5] = imageAtomicXor(P(5), T(255)); r[6] = imageAtomicExchange(P(6), T(77));\n"
                                  "  r[7] = imageAtomicCompSwap(P(7), T(100), T(9)); r[8] = imageAtomicCompSwap(P(8), T(1), T(9));\n}",
                 k ? "int" : "uint", kType[k].fmt, kType[k].u, kType[k].lo, kType[k].lo);
        const GLuint p = compute(src);
        Words texel(32), want(32), hundred(9);
        texel.fill(100), want.fill(100), hundred.fill(100);
        memcpy(want.w + 16, kAfter[k], sizeof kAfter[k]);
        GLuint t;
        glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), glTexStorage2D(GL_TEXTURE_2D, 1, kType[k].ifmt, 16, 2), nearest(GL_TEXTURE_2D);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 16, 2, GL_RED_INTEGER, k ? GL_INT : GL_UNSIGNED_INT, texel.w);
        Buffer b(9);
        b.bind(0), glBindImageTexture(0, t, 0, GL_FALSE, 0, GL_READ_WRITE, kType[k].ifmt), dispatch(p, 1);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RED_INTEGER, k ? GL_INT : GL_UNSIGNED_INT, texel.w);
        same(kType[k].fmt, texel.w, want.w, 32), holds("value returned", b, hundred);
        glDeleteTextures(1, &t), glDeleteProgram(p);
    }
    // 1024 invocations at one texel of each kind of image
    static const struct { int shape; const char* at; GLuint texel; } kAt[] = {{1, "ivec2(5, 3)", 41}, {2, "ivec3(2, 1, 6)", 734}, {3, "ivec3(1, 2, 4)", 601}, {5, "ivec3(3, 4, 2)", 291}, {7, "133", 133}};
    for (const auto& a : kAt) {
        const Shape& s = kShapes[a.shape];
        char src[512];
        snprintf(src, sizeof src, "layout(local_size_x = 64) in;\nlayout(r32ui, binding = 0) coherent uniform %s im;\nlayout(std430, binding = 0) coherent buffer B { uint seen[1024]; };\n"
                                  "void main() { atomicAdd(seen[imageAtomicAdd(im, %s, 1u)], 1u); }", s.type, a.at);
        const GLuint p = compute(src);
        const size_t n = s.w * s.h * s.d;
        Texture t(s, 1);
        Words got(n), want(n), ones(1024);
        t.write(0, static_cast<GLsizei>(s.w), static_cast<GLsizei>(s.h), static_cast<GLsizei>(s.d), want.w);
        want[a.texel] = 1024, ones.fill(1);
        Buffer b(1024);
        b.bind(0), glBindImageTexture(0, t.id, 0, GL_TRUE, 0, GL_READ_WRITE, GL_R32UI), dispatch(p, 16);
        t.read(0, got.w, s.w * s.h);
        bool ok = same("texel", got.w, want.w, n);
        ok = holds("value returned", b, ones) && ok;
        if (!ok) printf("  of %s\n", s.type);
        glDeleteProgram(p);
    }
}

// Loads outside of the image give 0, also in alpha of formats with one (docs/gpu-3d-interface.md), stores and atomics
// do nothing. Level 0 and the other layers lie around it in memory.
void image_bounds() {
    const GLuint p = compute("layout(local_size_x = 1) in;\nlayout(rgba32ui, binding = 0) uniform uimage2D a;\nlayout(r32ui, binding = 1) uniform uimage2DArray b;\nlayout(r32ui, binding = 2) uniform uimageBuffer c;\n"
                             "layout(r32ui, binding = 3) uniform uimage2D none;\nlayout(std430, binding = 0) writeonly buffer B { uvec4 o[10]; uint r[12]; };\nvoid main() {\n"
                             "  ivec2 e[10] = ivec2[10](ivec2(-1, 0), ivec2(8, 0), ivec2(0, -1), ivec2(0, 8), ivec2(8, 8), ivec2(1000, 3), ivec2(3, 1000), ivec2(-100000, 5), ivec2(7, 7), ivec2(0, 0));\n"
                             "  for (int i = 0; i < 10; ++i) o[i] = imageLoad(a, e[i]);\n"
                             "  for (int i = 0; i < 8; ++i) imageStore(a, e[i], uvec4(99));\n"
                             "  ivec3 f[4] = ivec3[4](ivec3(0, 0, 3), ivec3(0, 0, -1), ivec3(8, 0, 1), ivec3(0, 8, 1));\n"
                             "  for (int i = 0; i < 4; ++i) { r[i] = imageLoad(b, f[i]).x; imageStore(b, f[i], uvec4(99)); imageAtomicAdd(b, f[i], 99u); }\n"
                             "  int g[4] = int[4](-1, 20, 24, 1 << 28);\n"
                             "  for (int i = 0; i < 4; ++i) { r[4 + i] = imageLoad(c, g[i]).x; imageStore(c, g[i], uvec4(99)); imageAtomicAdd(c, g[i], 99u); }\n"
                             "  r[8] = imageLoad(none, ivec2(0)).x; imageStore(none, ivec2(0), uvec4(99)); r[9] = 1u; r[10] = imageLoad(b, ivec3(7, 7, 2)).x; r[11] = imageLoad(c, 19).x;\n}");
    // 20 texels in the middle of the buffer
    const GLint align = limit(GL_TEXTURE_BUFFER_OFFSET_ALIGNMENT), start = align > 64 ? align : 64;
    Words init(16 * 16 * 4), want(52), got(16 * 16 * 4), buf(static_cast<size_t>(start) / 4 + 48);
    init.fill(5), buf.fill(6);
    for (int i = 32; i < 40; ++i) want[static_cast<size_t>(i)] = 5; // o[8] and o[9] are inside
    want[49] = 1, want[50] = 5, want[51] = 6;
    GLuint t[3];
    glGenTextures(3, t);
    glBindTexture(GL_TEXTURE_2D, t[0]), glTexStorage2D(GL_TEXTURE_2D, 2, GL_RGBA32UI, 16, 16), nearest(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D_ARRAY, t[1]), glTexStorage3D(GL_TEXTURE_2D_ARRAY, 2, GL_R32UI, 16, 16, 3), nearest(GL_TEXTURE_2D_ARRAY);
    for (GLint l = 0; l < 2; ++l) {
        glTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, 16 >> l, 16 >> l, GL_RGBA_INTEGER, GL_UNSIGNED_INT, init.w);
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, l, 0, 0, 0, 16 >> l, 16 >> l, 3, GL_RED_INTEGER, GL_UNSIGNED_INT, init.w);
    }
    Buffer texels(buf), b(52);
    glBindTexture(GL_TEXTURE_BUFFER, t[2]), glTexBufferRange(GL_TEXTURE_BUFFER, GL_R32UI, texels.id, start, 80);
    glBindImageTexture(0, t[0], 1, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA32UI), glBindImageTexture(1, t[1], 1, GL_TRUE, 0, GL_READ_WRITE, GL_R32UI);
    glBindImageTexture(2, t[2], 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32UI), glBindImageTexture(3, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8);
    b.bind(0), dispatch(p, 1);
    holds("word loaded", b, want), holds("word of the buffer", texels, buf);
    for (GLint l = 0; l < 2; ++l) {
        glGetTexImage(GL_TEXTURE_2D, l, GL_RGBA_INTEGER, GL_UNSIGNED_INT, got.w), same("word of the 2D texture", got.w, init.w, 1024u >> (2 * l));
        glGetTexImage(GL_TEXTURE_2D_ARRAY, l, GL_RED_INTEGER, GL_UNSIGNED_INT, got.w), same("texel of the array", got.w, init.w, 768u >> (2 * l));
    }
    glDeleteTextures(3, t), glDeleteProgram(p);
}

// Textures that shaders store to, sampled by later draws
void image_then_sample() {
    const GLuint c = compute("layout(local_size_x = 8, local_size_y = 8) in;\nlayout(rgba8, binding = 0) writeonly uniform image2D a;\nlayout(rgba16f, binding = 1) writeonly uniform image2DArray b;\n"
                             "layout(rgba32f, binding = 2) writeonly uniform image3D d;\nuniform int turn;\nvoid main() {\n  ivec3 g = ivec3(gl_GlobalInvocationID); float x = float(g.x) / 15.0, y = float(g.y) / 15.0;\n"
                             "  if (g.z == 0) imageStore(a, g.xy, turn == 0 ? vec4(x, y, 0, 1) : vec4(y, 0.2, x, 1));\n"
                             "  imageStore(b, g, vec4(x, float(g.z) / 4.0, turn, 1)); imageStore(d, g, vec4(float(g.z) / 4.0, y, turn, 1));\n}");
    const GLuint p = pipeline(nullptr, "uniform sampler2D a; uniform sampler2DArray b; uniform sampler3D d; uniform int kind; out vec4 o;\nvoid main() {\n  ivec2 c = ivec2(gl_FragCoord.xy); int z = c.x / 8 & 3;\n"
                                       "  o = kind == 0 ? texture(a, gl_FragCoord.xy / 32.0) : kind == 1 ? texelFetch(b, ivec3(c / 2, z), 0) : texelFetch(d, ivec3(c / 2, z), 0);\n}");
    GLuint t[3];
    glGenTextures(3, t);
    glBindTexture(GL_TEXTURE_2D, t[0]), glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 16, 16);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glActiveTexture(GL_TEXTURE1), glBindTexture(GL_TEXTURE_2D_ARRAY, t[1]), glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA16F, 16, 16, 4), nearest(GL_TEXTURE_2D_ARRAY);
    glActiveTexture(GL_TEXTURE2), glBindTexture(GL_TEXTURE_3D, t[2]), glTexStorage3D(GL_TEXTURE_3D, 1, GL_RGBA32F, 16, 16, 4), nearest(GL_TEXTURE_3D);
    glActiveTexture(GL_TEXTURE0);
    glBindImageTexture(0, t[0], 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8), glBindImageTexture(1, t[1], 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F), glBindImageTexture(2, t[2], 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA32F);
    glUseProgram(p), set(p, "a", 0), set(p, "b", 1), set(p, "d", 2);
    for (int kind = 0; kind < 3; ++kind) {
        // The upper half shows what the second dispatch stores
        glEnable(GL_SCISSOR_TEST);
        for (int turn = 0; turn < 2; ++turn) {
            glUseProgram(c), set(c, "turn", turn), glDispatchCompute(2, 2, 4), glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
            glUseProgram(p), set(p, "kind", kind), glScissor(0, turn * kN / 2, kN, kN / 2), draw();
        }
        glDisable(GL_SCISSOR_TEST), read();
        for (int y = 1; y < kN - 1; y += 2)
            for (int x = 1; x < kN - 1; x += 2) {
                const bool late = y >= 16;
                const float u = (static_cast<float>(x) / 2 - 0.25f) / 15, v = (static_cast<float>(y) / 2 - 0.25f) / 15, z = static_cast<float>(x / 8) / 4;
                if (kind == 0) late ? expect(x, y, v, 0.2f, u, 0.01f) : expect(x, y, u, v, 0, 0.01f);
                else if (kind == 1) expect(x, y, static_cast<float>(x / 2) / 15, z, late);
                else expect(x, y, z, static_cast<float>(y / 2) / 15, late);
            }
    }
    glDeleteTextures(3, t), glDeleteProgram(c), glDeleteProgram(p);
}

// Draw, load and store as an image, draw on it again
void render_then_image() {
    const GLuint p = pipeline(nullptr, "out vec4 o; void main() { o = vec4(floor(gl_FragCoord.xy) * 8.0 / 255.0, 0.2, 1); }");
    const GLuint add = pipeline(nullptr, "out vec4 o; void main() { o = vec4(0, 0, 0.4, 0); }");
    const GLuint c = compute("layout(local_size_x = 8, local_size_y = 8) in;\nlayout(rgba8, binding = 0) uniform image2D im;\nlayout(std430, binding = 0) writeonly buffer B { uint o[]; };\nvoid main() {\n"
                             "  ivec2 g = ivec2(gl_GlobalInvocationID.xy); vec4 v = imageLoad(im, g); uvec4 b = uvec4(v * 255.0 + 0.5);\n"
                             "  o[g.x + g.y * 32] = b.x | b.y << 8 | b.z << 16 | b.w << 24;\n  if (g.x < 16) imageStore(im, g, vec4(v.yx, 1.0 - v.z, 1));\n}");
    GLuint t, f;
    GLint old = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old);
    glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, kN, kN), nearest(GL_TEXTURE_2D);
    glGenFramebuffers(1, &f), glBindFramebuffer(GL_FRAMEBUFFER, f), glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
    clear(), glUseProgram(p), draw();
    Buffer b(kN * kN);
    b.bind(0), glBindImageTexture(0, t, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA8), dispatch(c, 4, 4);
    Words want(kN * kN);
    for (GLuint i = 0; i < want.n; ++i) want[i] = i % 32 * 8 | i / 32 * 8 << 8 | 51u << 16 | 255u << 24;
    glEnable(GL_BLEND), glBlendFunc(GL_ONE, GL_ONE), glUseProgram(add), draw(), glDisable(GL_BLEND), glBlendFunc(GL_ONE, GL_ZERO), read();
    for (int y = 0; y < kN; y += 3)
        for (int x = 0; x < kN; x += 3) {
            const float u = static_cast<float>(x * 8) / 255, v = static_cast<float>(y * 8) / 255;
            x < 16 ? expect(x, y, v, u, 1) : expect(x, y, u, v, 0.6f);
        }
    holds("texel loaded", b, want);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glDeleteFramebuffers(1, &f), glDeleteTextures(1, &t);
    glDeleteProgram(p), glDeleteProgram(add), glDeleteProgram(c);
}

// ---- Stores of fragment and vertex shaders ----

const char* const kStrip = "void main() { gl_Position = vec4(vec2(gl_VertexID & 1, gl_VertexID >> 1) * 2 - 1, 0.5, 1); }";

struct DepthStencil { // renderbuffer of the bound framebuffer
    explicit DepthStencil(GLenum format = GL_DEPTH24_STENCIL8) {
        glGenRenderbuffers(1, &rb), glBindRenderbuffer(GL_RENDERBUFFER, rb), glRenderbufferStorage(GL_RENDERBUFFER, format, kN, kN);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, format == GL_DEPTH24_STENCIL8 ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
        that(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "framebuffer incomplete");
    }
    ~DepthStencil() { glDeleteRenderbuffers(1, &rb); }
    DepthStencil(const DepthStencil&) = delete;
    DepthStencil& operator=(const DepthStencil&) = delete;
    GLuint rb = 0;
};

// Every pixel that is drawn stores once; lanes for derivatives and discarded pixels do not
void fs_storage() {
    const GLuint p = pipeline("uniform float s; void main() { gl_Position = vec4((vec2(gl_VertexID & 1, gl_VertexID >> 1) * 2 - 1) * vec2(1, s), 0.5, 1); }",
                              "layout(std430, binding = 0) coherent buffer B { uint n[]; };\nuniform int cut; out vec4 o;\nvoid main() {\n  ivec2 c = ivec2(gl_FragCoord.xy); if (cut != 0 && ((c.x ^ c.y) & 1) == 1) discard;\n"
                              "  atomicAdd(n[c.x + c.y * 32], 1u + uint(c.x) * 256u); o = vec4(dFdx(gl_FragCoord.x), 1, 1, 1);\n}");
    glUseProgram(p);
    for (int k = 0; k < 4; ++k) {
        Buffer b(kN * kN);
        b.bind(0), glUniform1f(glGetUniformLocation(p, "s"), k & 1 ? 0.37f : 1.0f), set(p, "cut", k >> 1);
        clear(), glDrawArrays(GL_TRIANGLE_STRIP, 0, k & 1 ? 3 : 4), read();
        Words want(kN * kN);
        int drawn = 0;
        for (GLuint i = 0; i < want.n; ++i) {
            const bool on = g_px[i / kN][i % kN][0] == 1.0f;
            want[i] = on ? 1 + i % kN * 256 : 0, drawn += on;
        }
        that(k & 1 ? drawn > 50 : drawn == kN * kN >> (k >> 1), "wrong number of pixels drawn");
        if (!holds("pixel", b, want)) printf("  in draw %d\n", k);
        if (k) continue;
        // The stores stay when nothing is written to the target
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4), glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        for (GLuint i = 0; i < want.n; ++i) want[i] *= 2;
        holds("pixel without colour writes", b, want);
    }
    glDeleteProgram(p);
}

// The left half fails the depth test, the lower half the stencil test
void fs_early_tests() {
    DepthStencil ds;
    GLuint q, passed = 0;
    glGenQueries(1, &q), glEnable(GL_DEPTH_TEST), glEnable(GL_STENCIL_TEST);
    for (int early = 0; early < 2; ++early)
        for (int cut = 0; cut < 2; ++cut) {
            char src[512];
            snprintf(src, sizeof src, "%slayout(std430, binding = 0) coherent buffer B { uint n; };\nout vec4 o; void main() { atomicAdd(n, 1u); %s o = vec4(1); }",
                     early ? "layout(early_fragment_tests) in;\n" : "", cut ? "if (gl_FragCoord.x > 0.0) discard;" : "");
            const GLuint p = pipeline(nullptr, src);
            Buffer b(1);
            b.bind(0), glUseProgram(p);
            glClearDepth(1), glClearStencil(0), clear(), glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            glEnable(GL_SCISSOR_TEST), glScissor(0, 0, kN / 2, kN), glClearDepth(0.25), glClear(GL_DEPTH_BUFFER_BIT);
            glScissor(0, kN / 2, kN, kN / 2), glClearStencil(3), glClear(GL_STENCIL_BUFFER_BIT), glDisable(GL_SCISSOR_TEST);
            glDepthFunc(GL_LESS), glStencilFunc(GL_EQUAL, 3, 255), glStencilOp(GL_KEEP, GL_KEEP, GL_INCR); // depth 0.75
            glBeginQuery(GL_SAMPLES_PASSED, q), draw(), glEndQuery(GL_SAMPLES_PASSED), glGetQueryObjectuiv(q, GL_QUERY_RESULT, &passed);
            const GLuint want = early ? kN * kN / 4 : kN * kN;
            bool ok = holds("invocations", b, &want, 1);
            if (passed != (early || !cut ? kN * kN / 4 : 0)) printf("  %u samples passed\n", passed), g_ok = ok = false;
            static GLfloat z[kN][kN];
            static GLubyte s[kN][kN];
            glReadPixels(0, 0, kN, kN, GL_DEPTH_COMPONENT, GL_FLOAT, z), glReadPixels(0, 0, kN, kN, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, s), read();
            int bad = 0;
            for (int y = 0; y < kN; ++y)
                for (int x = 0; x < kN; ++x) {
                    const bool in = x >= kN / 2 && y >= kN / 2, kept = in && (early || !cut); // early tests update depth of discarded pixels too
                    bad += !close(z[y][x], x < kN / 2 ? 0.25f : kept ? 0.75f : 1, 1e-4f) || s[y][x] != (y < kN / 2 ? 0 : kept ? 4 : 3) || (g_px[y][x][0] == 1.0f) != (in && !cut);
                }
            if (bad) printf("  %d pixels have the wrong depth, stencil or colour\n", bad), g_ok = ok = false;
            if (!ok) printf("  %s tests%s\n", early ? "early" : "late", cut ? ", discarded" : "");
            glDeleteProgram(p);
        }
    glDisable(GL_DEPTH_TEST), glDisable(GL_STENCIL_TEST), glClearDepth(1), glClearStencil(0), glStencilFunc(GL_ALWAYS, 0, ~0u), glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glDeleteQueries(1, &q);
}

// Pixels beside some that fail the early test: derivatives of what a loop has made, whose discard takes whole quads
void fs_early_helpers() {
    DepthStencil ds;
    for (int cut = 0; cut < 3; ++cut) {
        char src[700];
        snprintf(src, sizeof src, "layout(early_fragment_tests) in;\nlayout(std430, binding = 0) coherent buffer B { uint n; };\nuniform int turns; out vec4 o;\n"
                 "void main() { float v = 0.0; for (int i = 0; i < turns; ++i) { v += gl_FragCoord.x * 2.0 + gl_FragCoord.y * 5.0;%s }\n"
                 "  atomicAdd(n, 1u); o = vec4(dFdx(v), dFdy(v), 1, 1); }",
                 !cut ? "" : cut == 1 ? " if (gl_FragCoord.x < 0.0) discard;" : " if ((int(gl_FragCoord.x) & 6) == 2) discard;");
        const GLuint p = pipeline(nullptr, src);
        Buffer b(1);
        b.bind(0), glUseProgram(p), glUniform1i(glGetUniformLocation(p, "turns"), 3), glClearDepth(1), clear(), glClear(GL_DEPTH_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST), glClearDepth(0.25);
        for (int x = 0; x < kN; x += 4) glScissor(x, 0, 1, kN), glClear(GL_DEPTH_BUFFER_BIT), glScissor(x + 3, 0, 1, kN), glClear(GL_DEPTH_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST), glEnable(GL_DEPTH_TEST), glDepthFunc(GL_LESS), draw(), glDisable(GL_DEPTH_TEST), read();
        GLuint want = 0;
        for (int y = 0; y < kN; ++y)
            for (int x = 0; x < kN; ++x) {
                const bool in = x % 4 == 1 || x % 4 == 2, on = in && !(cut == 2 && (x & 6) == 2);
                want += on, on ? expect(x, y, 6, 15, 1) : expect(x, y, 0, 0, 0);
            }
        holds("invocations", b, &want, 1), glDeleteProgram(p);
    }
    glClearDepth(1);
}

// The counter gives each fragment a number of its own, as many as the occlusion query counts
void fs_counters() {
    const GLuint p = pipeline("uniform float s; void main() { gl_Position = vec4(vec2(gl_VertexID & 1, gl_VertexID >> 1) * s - 0.9, 0.5, 1); }",
                              "layout(binding = 2, offset = 4) uniform atomic_uint up; layout(binding = 2, offset = 12) uniform atomic_uint down;\n"
                              "layout(std430, binding = 0) coherent buffer S { uint low; uint seen[1024]; };\nout vec4 o;\n"
                              "void main() { atomicAdd(seen[atomicCounterIncrement(up)], 1u); atomicMin(low, atomicCounterDecrement(down)); o = vec4(1); }");
    GLuint q;
    glGenQueries(1, &q), glUseProgram(p);
    for (int k = 0; k < 2; ++k) {
        Words start(64 + 4), want(64 + 4), seen(1025);
        start.fill(77), start[65] = 0, start[67] = 5000, want.fill(77), seen[0] = ~0u;
        Buffer c(start), s(seen);
        glBindBufferRange(GL_ATOMIC_COUNTER_BUFFER, 2, c.id, 256, 16), s.bind(0);
        glUniform1f(glGetUniformLocation(p, "s"), k ? 1.1f : 1.85f);
        GLuint n = 0;
        glBeginQuery(GL_SAMPLES_PASSED, q), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4), glEndQuery(GL_SAMPLES_PASSED), glGetQueryObjectuiv(q, GL_QUERY_RESULT, &n);
        that(n > 200 && n <= 1024, "query result out of range");
        want[65] = n, want[67] = 5000 - n, seen.fill(0), seen[0] = 5000 - n;
        for (GLuint i = 0; i < n && i < 1024; ++i) seen[1 + i] = 1;
        holds("word of the counters", c, want), holds("number", s, seen);
    }
    glDeleteQueries(1, &q), glDeleteProgram(p);
}

void counter_ops() {
    const GLuint p = compute("layout(local_size_x = 1) in;\nlayout(binding = 0, offset = 0) uniform atomic_uint c[10];\nlayout(std430, binding = 0) writeonly buffer B { uint r[10]; };\nvoid main() {\n"
                             "  r[0] = atomicCounterAddARB(c[0], 5u); r[1] = atomicCounterSubtractARB(c[1], 7u); r[2] = atomicCounterMinARB(c[2], 9u); r[3] = atomicCounterMaxARB(c[3], 4000000000u);\n"
                             "  r[4] = atomicCounterAndARB(c[4], 240u); r[5] = atomicCounterOrARB(c[5], 15u); r[6] = atomicCounterXorARB(c[6], 255u); r[7] = atomicCounterExchangeARB(c[7], 77u);\n"
                             "  r[8] = atomicCounterCompSwapARB(c[8], 100u, 9u); r[9] = atomicCounter(c[9]);\n}");
    static const GLuint kAfter[10] = {105, 93, 9, 4000000000u, 100 & 240, 100 | 15, 100 ^ 255, 77, 9, 100};
    Words w(10);
    w.fill(100);
    Buffer c(w), r(10);
    c.bind(0, GL_ATOMIC_COUNTER_BUFFER), r.bind(0), dispatch(p, 1);
    holds("value returned", r, w), holds("counter", c, kAfter, 10);
    glDeleteProgram(p);
}

// Overdraw counted in an image, and the last of the triangles stored in another one
void fs_images() {
    const GLuint p = pipeline("flat out int tri; void main() { int v = gl_VertexID % 3; tri = gl_VertexID / 3; gl_Position = vec4(v == 1 ? 3 : -1, v == 2 ? 3 - tri : -1, 0.5, 1); }",
                              "flat in int tri; layout(r32ui, binding = 0) coherent uniform uimage2D n; layout(rgba8, binding = 1) writeonly uniform image2DArray last; out vec4 o;\n"
                              "void main() { ivec2 c = ivec2(gl_FragCoord.xy); imageAtomicAdd(n, c, 1u); imageStore(last, ivec3(c, tri), vec4(float(tri + 1) * 0.2, 0, 1, 1)); o = vec4(0.125); }");
    GLuint t[2];
    glGenTextures(2, t);
    Words n(kN * kN), px(kN * kN * 4);
    glBindTexture(GL_TEXTURE_2D_ARRAY, t[1]), glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, kN, kN, 4), nearest(GL_TEXTURE_2D_ARRAY);
    glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, kN, kN, 4, GL_RGBA, GL_UNSIGNED_BYTE, px.w);
    glBindTexture(GL_TEXTURE_2D, t[0]), glTexStorage2D(GL_TEXTURE_2D, 1, GL_R32UI, kN, kN), nearest(GL_TEXTURE_2D);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kN, kN, GL_RED_INTEGER, GL_UNSIGNED_INT, n.w);
    glBindImageTexture(0, t[0], 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32UI), glBindImageTexture(1, t[1], 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA8);
    // Additive blending counts the same in the target
    glEnable(GL_BLEND), glBlendFunc(GL_ONE, GL_ONE), clear(), glUseProgram(p), glDrawArrays(GL_TRIANGLES, 0, 9), glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
    glDisable(GL_BLEND), glBlendFunc(GL_ONE, GL_ZERO), read();
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, n.w), glGetTexImage(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.w);
    Words want(kN * kN);
    GLuint layers = 0, marked = 0;
    for (GLuint i = 0; i < want.n; ++i) {
        want[i] = static_cast<GLuint>(g_px[i / kN][i % kN][0] * 8 + 0.5f), layers += want[i];
        for (GLuint z = 0; z < 4; ++z) {
            const GLuint v = px[z * kN * kN + i];
            marked += v != 0;
            that(!v || v == ((z + 1) * 51 | 0xffff0000u), "wrong colour in the array");
        }
    }
    that(want[0] == 3 && marked == layers, "layers stored do not match the pixels drawn");
    same("pixel", n.w, want.w, want.n);
    glDeleteTextures(2, t), glDeleteProgram(p);
}

void vs_storage() {
    const GLuint w = pipeline("layout(std430, binding = 0) coherent buffer B { vec4 v[4]; uint hit[16]; };\nvoid main() {\n  int i = gl_VertexID; if (i < 4) v[i] = vec4(i & 1, i >> 1, 0.25 * float(i), 1);\n"
                              "  atomicOr(hit[i], 1u << gl_InstanceID); gl_Position = vec4(2, 2, 2, 1);\n}", "out vec4 o; void main() { o = vec4(1); }");
    const GLuint r = pipeline("layout(std430, binding = 0) readonly buffer B { vec4 v[4]; uint hit[16]; };\nflat out float c; void main() { vec4 p = v[gl_VertexID]; gl_Position = vec4(p.xy - 1.0, 0.5, 1); c = v[3].z; }",
                              "flat in float c; out vec4 o; void main() { o = vec4(c, 1, 0.5, 1); }");
    static const GLubyte kIndex[5] = {7, 9, 12, 15, 9};
    Buffer b(32);
    b.bind(0), clear(), glUseProgram(w), glDrawArrays(GL_POINTS, 0, 4);
    GLuint e;
    glGenBuffers(1, &e), glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e), glBufferData(GL_ELEMENT_ARRAY_BUFFER, 5, kIndex, GL_STATIC_DRAW);
    glDrawElementsInstanced(GL_POINTS, 5, GL_UNSIGNED_BYTE, nullptr, 3), glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    glUseProgram(r), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4), read();
    expect(3, 3, 0.75f, 1, 0.5f), expect(15, 15, 0.75f, 1, 0.5f), expect(16, 3, 0, 0, 0), expect(3, 16, 0, 0, 0);
    Words want(32);
    for (GLuint i = 0; i < 4; ++i) want[i * 4] = bits(static_cast<float>(i & 1)), want[i * 4 + 1] = bits(static_cast<float>(i >> 1)), want[i * 4 + 2] = bits(0.25f * static_cast<float>(i)), want[i * 4 + 3] = bits(1), want[16 + i] = 1;
    want[23] = want[25] = want[28] = want[31] = 7;
    holds("word", b, want);
    glDeleteBuffers(1, &e), glDeleteProgram(w), glDeleteProgram(r);
}

void vs_images() {
    const GLuint p = pipeline("layout(r32ui, binding = 3) writeonly uniform uimage2D im;\nvoid main() { int i = gl_VertexID; imageStore(im, ivec2(i % 16, i / 16), uvec4(i * 3 + 5)); gl_Position = vec4(2, 2, 2, 1); }",
                              "out vec4 o; void main() { o = vec4(1); }");
    Shape s = kShapes[1];
    s.w = 16, s.h = 8;
    Texture t(s, 1);
    Words w(128);
    w.fill(1), t.write(0, 16, 8, 1, w.w);
    glBindImageTexture(3, t.id, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32UI), glUseProgram(p), glDrawArrays(GL_POINTS, 10, 90), glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
    Words want(128);
    for (GLuint i = 0; i < 128; ++i) want[i] = i >= 10 && i < 100 ? i * 3 + 5 : 1;
    t.read(0, w.w, 0), same("texel", w.w, want.w, 128);
    glDeleteProgram(p);
}

void vs_counters() {
    const GLuint p = pipeline("layout(binding = 1, offset = 8) uniform atomic_uint n;\nvoid main() { atomicCounterIncrement(n); gl_Position = vec4(2, 2, 2, 1); }", "out vec4 o; void main() { o = vec4(1); }");
    Buffer c(4);
    GLuint got[4] = {};
    c.bind(1, GL_ATOMIC_COUNTER_BUFFER), glUseProgram(p), glDrawArrays(GL_POINTS, 0, 100), glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    glBindBuffer(GL_COPY_READ_BUFFER, c.id), glGetBufferSubData(GL_COPY_READ_BUFFER, 0, 16, got);
    // GL lets an implementation run the shader more than once for a vertex
    if (got[0] || got[1] || got[3] || got[2] < 100) printf("  counters %u %u %u %u\n", got[0], got[1], got[2], got[3]), g_ok = false;
    glDeleteProgram(p);
}

// Every primitive and invocation counts itself once and gets a number of its own. Points pair up in threads of some GPUs, primitives
// with many inputs do not.
void gs_storage() {
    static const struct { const char *in, *block; int verts, runs; } kKind[3] = {{"points", "vec4 v[1];", 1, 1}, {"points", "vec4 v[1];", 1, 3}, {"triangles_adjacency", "vec4 v[15];", 6, 1}};
    constexpr int kPrims = 31;
    for (const auto& k : kKind) {
        if (k.runs > 1 && !has("GL_ARB_gpu_shader5")) continue;
        char vs[512], gs[1024];
        const int last = k.verts == 1 ? 0 : 14;
        snprintf(vs, sizeof vs, "out V { %s } o;\nvoid main() { for (int i = 0; i <= %d; ++i) o.v[i] = vec4(gl_VertexID / %d); gl_Position = vec4(2, 2, 2, 1); }", k.block, last, k.verts);
        snprintf(gs, sizeof gs, "%slayout(%s) in;\n%slayout(points, max_vertices = 1) out;\nin V { %s } g[];\n"
                                "layout(std430, binding = 0) coherent buffer B { uint total; uint seen[127]; uint hit[128]; };\nvoid main() {\n"
                                "  uint n = atomicAdd(total, 1u); atomicAdd(seen[n], 1u);\n"
                                "  atomicAdd(hit[int(g[%d].v[%d].x) * %d + %s], 1u); gl_Position = gl_in[0].gl_Position; EmitVertex();\n}",
                 k.runs > 1 ? "#extension GL_ARB_gpu_shader5 : enable\n" : "", k.in, k.runs > 1 ? "layout(invocations = 3) in;\n" : "", k.block, k.verts - 1, last, k.runs,
                 k.runs > 1 ? "gl_InvocationID" : "0");
        const GLuint p = glCreateProgram();
        attach(p, GL_VERTEX_SHADER, vs, kHead), attach(p, GL_GEOMETRY_SHADER, gs, kHead), attach(p, GL_FRAGMENT_SHADER, "out vec4 o; void main() { o = vec4(1); }", kHead);
        glUseProgram(link(p));
        Buffer b(256);
        b.bind(0), glDrawArrays(k.verts == 1 ? GL_POINTS : GL_TRIANGLES_ADJACENCY, 0, kPrims * k.verts), glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        Words want(256);
        const int n = kPrims * k.runs;
        want[0] = static_cast<GLuint>(n);
        for (int i = 0; i < n; ++i) want[1 + i] = want[128 + i] = 1;
        if (!holds("word", b, want)) printf("  with %s, %d invocations\n", k.in, k.runs);
        glDeleteProgram(p);
    }
}

// ---- Clip control and texture reads ----

void clip_control() {
    DepthStencil ds(GL_DEPTH_COMPONENT32F);
    const GLuint p = pipeline("uniform float z; void main() { gl_Position = vec4((gl_VertexID & 1) * 2 - 1, (gl_VertexID >> 1) - 1, z, 1); }",
                              "out vec4 o; void main() { o = vec4(gl_FrontFacing ? 1.0 : 0.5, gl_FragCoord.y / 32.0, gl_FragCoord.z, 1); }");
    static const struct { GLenum origin, depth; float z, near, far, want; } kCase[] = { // want < 0: clipped
        {GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE, 0.5f, 0, 1, 0.75f}, {GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE, -0.5f, 0, 1, 0.25f}, {GL_LOWER_LEFT, GL_ZERO_TO_ONE, 0.5f, 0, 1, 0.5f},
        {GL_LOWER_LEFT, GL_ZERO_TO_ONE, -0.5f, 0, 1, -1},           {GL_UPPER_LEFT, GL_NEGATIVE_ONE_TO_ONE, -0.5f, 0, 1, 0.25f}, {GL_UPPER_LEFT, GL_ZERO_TO_ONE, 0.125f, 0, 1, 0.125f},
        {GL_UPPER_LEFT, GL_ZERO_TO_ONE, 0.25f, 1, 0.5f, 0.875f},    {GL_UPPER_LEFT, GL_ZERO_TO_ONE, -0.125f, 0, 1, -1}};
    glUseProgram(p), glEnable(GL_DEPTH_TEST), glDepthFunc(GL_ALWAYS), glEnable(GL_CULL_FACE), glCullFace(GL_BACK), glFrontFace(GL_CCW), glViewport(0, 8, kN, kN / 2);
    for (const auto& c : kCase) {
        glClipControl(c.origin, c.depth), glDepthRange(c.near, c.far);
        that(limit(GL_CLIP_ORIGIN) == static_cast<GLint>(c.origin) && limit(GL_CLIP_DEPTH_MODE) == static_cast<GLint>(c.depth), "clip control not returned");
        glClearDepth(0.9375), clear(), glClear(GL_DEPTH_BUFFER_BIT), glUniform1f(glGetUniformLocation(p, "z"), c.z), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4), read();
        GLfloat z[kN];
        glReadPixels(13, 0, 1, kN, GL_DEPTH_COMPONENT, GL_FLOAT, z);
        const bool before = g_ok;
        g_ok = true;
        const int first = c.origin == GL_LOWER_LEFT ? 8 : 16;
        for (int y = 0; y < kN && g_ok; ++y) { // the first wrong row tells enough
            const bool in = c.want >= 0 && y >= first && y < first + 8;
            in ? expect(13, y, 1, (static_cast<float>(y) + 0.5f) / 32, c.want, 1e-5f) : expect(13, y, 0, 0, 0);
            if (!close(z[y], in ? c.want : 0.9375f, 1e-6f)) printf("  depth of row %d: %d (1/1000)\n", y, static_cast<int>(z[y] * 1000)), g_ok = false;
        }
        if (!g_ok) printf("  origin %x, depth %x, z %d (1/1000)\n", c.origin, c.depth, static_cast<int>(c.z * 1000));
        g_ok = g_ok && before;
    }
    glClipControl(GL_LOWER_LEFT, GL_LINEAR), raises(GL_INVALID_ENUM, "unknown depth mode");
    glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE), glDepthRange(0, 1), glClearDepth(1), glDepthFunc(GL_LESS), glDisable(GL_DEPTH_TEST), glDisable(GL_CULL_FACE), glViewport(0, 0, kN, kN);
    glDeleteProgram(p);
}

// Depth clamping limits the tested and stored depth to the depth range, also one that the shader writes, but not gl_FragCoord.z
void clamped_depth() {
    DepthStencil ds(GL_DEPTH_COMPONENT32F);
    const char* const vs = "uniform float z; void main() { gl_Position = vec4((gl_VertexID & 1) * 4 - 2, (gl_VertexID >> 1) * 4 - 2, z, 1); }";
    const GLuint p[2] = {pipeline(vs, "out vec4 o; void main() { o = vec4(gl_FragCoord.z, 0, 0, 1); }"),
                         pipeline(vs, "uniform float d; out vec4 o; void main() { gl_FragDepth = d; o = vec4(gl_FragCoord.z, 0, 0, 1); }")};
    static const struct { bool clamp; float z, write, coord, depth; } kCase[] = { // range 0.25 to 0.75; write < -1: no depth from the shader
        {true, 3, -2, 1.25f, 0.75f},  {true, -3, -2, -0.25f, 0.25f}, {true, 0.5f, -2, 0.625f, 0.625f}, {true, 0, 0.875f, 0.5f, 0.75f},
        {true, 3, 0.125f, 1.25f, 0.25f}, {true, -3, 0.5f, -0.25f, 0.5f}, {false, 0.5f, -2, 0.625f, 0.625f}, {false, 0, 0.875f, 0.5f, 0.875f}};
    glEnable(GL_DEPTH_TEST), glDepthFunc(GL_ALWAYS), glDepthRange(0.25, 0.75);
    for (const auto& c : kCase) {
        const GLuint prog = p[c.write > -1];
        glUseProgram(prog), c.clamp ? glEnable(GL_DEPTH_CLAMP) : glDisable(GL_DEPTH_CLAMP);
        glUniform1f(glGetUniformLocation(prog, "z"), c.z), glUniform1f(glGetUniformLocation(prog, "d"), c.write);
        clear(), glClear(GL_DEPTH_BUFFER_BIT), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4), read(), expect(13, 9, c.coord, 0, 0, 1e-5f);
        GLfloat z = -1;
        glReadPixels(13, 9, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &z);
        if (!close(z, c.depth, 1e-6f))
            printf("  depth %d instead of %d, z %d, written %d (1/1000)\n", static_cast<int>(z * 1000), static_cast<int>(c.depth * 1000),
                   static_cast<int>(c.z * 1000), static_cast<int>(c.write * 1000)), g_ok = false;
    }
    glDisable(GL_DEPTH_CLAMP), glDepthRange(0, 1), glDepthFunc(GL_LESS), glDisable(GL_DEPTH_TEST);
    for (const GLuint x : p) glDeleteProgram(x);
}

void texture_sub_image() {
    static const Shape kCase[] = {{GL_TEXTURE_2D_ARRAY, "", "", "", 16, 16, 5, nullptr}, {GL_TEXTURE_3D, "", "", "", 16, 16, 10, nullptr}, {GL_TEXTURE_CUBE_MAP, "", "", "", 16, 16, 6, nullptr}};
    for (const Shape& s : kCase) {
        Texture t(s, 2);
        Words all(16 * 16 * 10), got(3 * 4 * 2 + 1), want(3 * 4 * 2 + 1);
        for (GLuint i = 0; i < all.n; ++i) all[i] = i * 2654435761u;
        for (GLint l = 0; l < 2; ++l) t.write(l, 16 >> l, 16 >> l, static_cast<GLsizei>(s.target == GL_TEXTURE_3D ? s.d >> l : s.d), all.w);
        got.fill(7), want.fill(7);
        for (GLuint i = 0; i < 24; ++i) want[i] = all[(2 + i % 3) + 8 * (3 + i / 3 % 4) + 64 * (3 + i / 12)];
        glGetTextureSubImage(t.id, 1, 2, 3, 3, 3, 4, 2, GL_RED_INTEGER, GL_UNSIGNED_INT, 96, got.w);
        if (!same("texel", got.w, want.w, 25)) printf("  of target %x\n", s.target);
        raises(GL_NO_ERROR, "region of level 1");
        glGetTextureSubImage(t.id, 1, 6, 0, 0, 3, 1, 1, GL_RED_INTEGER, GL_UNSIGNED_INT, 100, got.w), raises(GL_INVALID_VALUE, "region across the edge");
        glGetTextureSubImage(t.id, 1, 0, 0, 0, 3, 1, 1, GL_RED_INTEGER, GL_UNSIGNED_INT, 11, got.w), raises(GL_INVALID_OPERATION, "buffer too small");
        same("texel after the errors", got.w, want.w, 25);
    }
}

void compressed_levels() {
    // One colour per block
    static const GLushort kColor[5] = {0xf800, 0x07e0, 0x001f, 0xffff, 0xffe0};
    GLushort blocks[3][16][4];
    GLuint t;
    glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 2);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    for (int l = 0; l < 3; ++l) {
        for (int i = 0; i < 16; ++i) blocks[l][i][0] = blocks[l][i][1] = kColor[(i + l * 2) % 5], blocks[l][i][2] = blocks[l][i][3] = 0;
        glCompressedTexImage2D(GL_TEXTURE_2D, l, GL_COMPRESSED_RGB_S3TC_DXT1_EXT, 16 >> l, 16 >> l, 0, 128 >> (2 * l), blocks[l]);
    }
    const GLuint p = pipeline(nullptr, "uniform sampler2D t; uniform int level; out vec4 o; void main() { o = textureLod(t, gl_FragCoord.xy / 32.0, float(level)); }");
    glUseProgram(p);
    for (int l = 0; l < 3; ++l) {
        set(p, "level", l), clear(), draw(), read();
        const int n = 4 >> l;
        for (int y = 2; y < kN; y += 4)
            for (int x = 2; x < kN; x += 4) {
                const GLushort c = kColor[(y * n / kN * n + x * n / kN + l * 2) % 5];
                expect(x, y, c >> 11 ? 1 : 0, c >> 5 & 63 ? 1 : 0, c & 31 ? 1 : 0);
            }
    }
    if (has("GL_ARB_get_texture_sub_image")) {
        GLushort got[2][4] = {};
        glGetCompressedTextureSubImage(t, 1, 4, 0, 0, 4, 8, 1, 16, got);
        that(!memcmp(got[0], blocks[1][1], 8) && !memcmp(got[1], blocks[1][3], 8), "blocks read differ");
    }
    glDeleteTextures(1, &t), glDeleteProgram(p);
}

// Draws to level 1 of a depth texture and samples both levels
void depth_levels() {
    GLuint t, f;
    GLint old = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old);
    glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), glTexStorage2D(GL_TEXTURE_2D, 2, GL_DEPTH_COMPONENT24, kN, kN);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    const GLuint p = pipeline(nullptr, "out vec4 o; void main() { o = vec4(1); gl_FragDepth = (floor(gl_FragCoord.x) + 16.0 * floor(gl_FragCoord.y)) / 256.0; }");
    const GLuint s = pipeline(nullptr, "uniform sampler2D t; out vec4 o; void main() { ivec2 c = ivec2(gl_FragCoord.xy); o = vec4(texelFetch(t, c, 0).x, texelFetch(t, c / 2, 1).x, 0, 1); }");
    glGenFramebuffers(1, &f), glBindFramebuffer(GL_FRAMEBUFFER, f), glDrawBuffer(GL_NONE), glReadBuffer(GL_NONE);
    glEnable(GL_DEPTH_TEST), glDepthFunc(GL_ALWAYS), glUseProgram(p);
    for (int l = 0; l < 2; ++l) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, t, l);
        that(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "framebuffer incomplete");
        if (l) glViewport(0, 0, kN / 2, kN / 2), draw();
        else glClearDepth(0.375), glClear(GL_DEPTH_BUFFER_BIT);
    }
    glDisable(GL_DEPTH_TEST), glDepthFunc(GL_LESS), glClearDepth(1), glViewport(0, 0, kN, kN);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glUseProgram(s), draw(), read();
    for (int y = 0; y < kN; y += 3)
        for (int x = 0; x < kN; x += 3) expect(x, y, 0.375f, static_cast<float>(x / 2 + 16 * (y / 2)) / 256, 0, 1e-5f);
    glDeleteFramebuffers(1, &f), glDeleteTextures(1, &t), glDeleteProgram(p), glDeleteProgram(s);
}

// Draws, clears, copies and reads of parts in any order, without a clear of a whole image after the first, against a model
void color_turns() {
    static const struct { GLenum fmt; GLuint keeps, sets; } kFormat[] = { // channels stored, and what reads find in the others
        {GL_R8, 0xff, 0xff000000}, {GL_RG8, 0xffff, 0xff000000}, {GL_RGBA8, ~0u, 0}, {GL_SRGB8_ALPHA8, ~0u, 0}, {GL_RGB10_A2, ~0u, 0}, {GL_RGBA16F, ~0u, 0}, {GL_RGBA32F, ~0u, 0}};
    static const GLint kSize[][2] = {{301, 203}, {128, 33}, {17, 5}};
    constexpr GLint kMax = 301 * 203, kOps = 160;
    static GLuint model[3][kMax], got[kMax];
    GLuint f[3], rb[2], tex, seed = 1;
    const auto rnd = [&](GLint n) { return static_cast<GLint>((seed = seed * 1664525u + 1013904223u) >> 16) % n; };
    const GLuint p = pipeline(nullptr, "uniform vec4 c; out vec4 o; void main() { o = c; }");
    const GLint at = glGetUniformLocation(p, "c");
    GLint old = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old), glUseProgram(p), glEnable(GL_SCISSOR_TEST);
    glPixelStorei(GL_PACK_ALIGNMENT, 1), glPixelStorei(GL_UNPACK_ALIGNMENT, 1), glGenFramebuffers(3, f);
    for (const auto& c : kFormat)
        for (const auto& size : kSize) {
            const GLint w = size[0], h = size[1];
            glGenRenderbuffers(2, rb), glGenTextures(1, &tex), glBindTexture(GL_TEXTURE_2D, tex), nearest(GL_TEXTURE_2D);
            glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(c.fmt), w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            for (GLint i = 0; i < 3; ++i) { // two renderbuffers and a texture
                glBindFramebuffer(GL_FRAMEBUFFER, f[i]);
                if (i < 2) glBindRenderbuffer(GL_RENDERBUFFER, rb[i]), glRenderbufferStorage(GL_RENDERBUFFER, c.fmt, w, h), glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[i]);
                else glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
            }
            glViewport(0, 0, w, h);
            for (GLint op = 0; op < kOps && g_ok; ++op) {
                const bool first = op < 3;
                const GLint to = first ? op : rnd(3), from = (to + 1 + rnd(2)) % 3, kind = first ? 0 : rnd(5), rw = first ? w : 1 + rnd(w), rh = first ? h : 1 + rnd(h);
                const GLint x = rnd(w - rw + 1), y = rnd(h - rh + 1), sx = rnd(w - rw + 1), sy = rnd(h - rh + 1);
                const GLuint v = (static_cast<GLuint>(rnd(65536)) << 8 | static_cast<GLuint>(rnd(256)) | static_cast<GLuint>(rnd(2)) * 0xff000000u);
                const GLfloat b[4] = {static_cast<GLfloat>(v & 255) / 255, static_cast<GLfloat>(v >> 8 & 255) / 255, static_cast<GLfloat>(v >> 16 & 255) / 255, static_cast<GLfloat>(v >> 24) / 255};
                glBindFramebuffer(GL_FRAMEBUFFER, f[to]), glScissor(x, y, rw, rh);
                if (kind == 0) glClearColor(b[0], b[1], b[2], b[3]), glClear(GL_COLOR_BUFFER_BIT);
                else if (kind == 1) glUniform4fv(at, 1, b), draw();
                else if (kind == 2) glBindFramebuffer(GL_READ_FRAMEBUFFER, f[from]), glBlitFramebuffer(sx, sy, sx + rw, sy + rh, x, y, x + rw, y + rh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                else if (kind == 3 && to == 2) glBindFramebuffer(GL_READ_FRAMEBUFFER, f[from]), glCopyTexSubImage2D(GL_TEXTURE_2D, 0, x, y, sx, sy, rw, rh);
                for (GLint j = 0; j < rh && kind < 4; ++j)
                    for (GLint i = 0; i < rw; ++i) {
                        GLuint& m = model[to][(y + j) * w + x + i];
                        if (kind < 2) m = (v & c.keeps) | c.sets;
                        else if (kind == 2 || to == 2) m = model[from][(sy + j) * w + sx + i];
                    }
                const bool get = kind == 4 && to == 2 && rnd(2);
                const GLint gx = get ? 0 : x, gy = get ? 0 : y, gw = get ? w : rw, gh = get ? h : rh;
                if (get) glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
                else if (rnd(2)) glBindFramebuffer(GL_READ_FRAMEBUFFER, f[to]), glReadPixels(x, y, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE, got);
                else continue;
                GLint bad = 0;
                for (GLint j = 0; j < gh; ++j)
                    for (GLint i = 0; i < gw; ++i)
                        if (const GLuint g = got[j * gw + i], m = model[to][(gy + j) * w + gx + i]; g != m && !bad++)
                            printf("  format %x, %dx%d, step %d of kind %d, image %d: pixel %d, %d is %08x, not %08x\n", c.fmt, w, h, op, kind, to, gx + i, gy + j, g, m);
                if (bad) printf("  %d pixels differ\n", bad), g_ok = false;
            }
            glDeleteRenderbuffers(2, rb), glDeleteTextures(1, &tex);
        }
    glDisable(GL_SCISSOR_TEST), glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glDeleteFramebuffers(3, f), glDeleteProgram(p);
}

// Clears of the whole image and of parts, depth tested draws, blits and reads in any order, on levels and layers, against a model
void depth_clears() {
    struct Pix { GLfloat z; GLuint s; };
    struct Format { GLenum fmt; bool stencil; };
    static const Format kFormat[] = {{GL_DEPTH_COMPONENT16, false}, {GL_DEPTH_COMPONENT24, false}, {GL_DEPTH_COMPONENT32F, false}, {GL_DEPTH24_STENCIL8, true}, {GL_DEPTH32F_STENCIL8, true}};
    static const GLint kSize[][2] = {{80, 48}, {77, 45}};
    constexpr GLint kLevels = 3, kLayers = 3, kOps = 64, kMax = 80 * 48 * kLayers;
    static Pix model[kLevels][kMax], got[kMax];
    static GLfloat z[kMax];
    GLint old = 0;
    GLuint f[2], seed = 1;
    auto rnd = [&](GLint n) { return static_cast<GLint>((seed = seed * 1664525u + 1013904223u) >> 16) % n; };
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old);
    const GLuint p = pipeline(nullptr, "out vec4 o; void main() { o = vec4(1); }");
    glGenFramebuffers(2, f), glUseProgram(p), glEnable(GL_SCISSOR_TEST), glPixelStorei(GL_PACK_ALIGNMENT, 1);
    for (const Format& c : kFormat)
        for (const auto& size : kSize) {
            GLuint t;
            for (GLint i = 2; i-- > 0;) glBindFramebuffer(GL_FRAMEBUFFER, f[i]), glDrawBuffer(GL_NONE), glReadBuffer(GL_NONE);
            glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D_ARRAY, t), glTexStorage3D(GL_TEXTURE_2D_ARRAY, kLevels, c.fmt, size[0], size[1], kLayers);
            for (GLint op = 0; op < kOps && g_ok; ++op) {
                const bool first = op < kLevels * kLayers; // everything is defined after these
                const GLint l = first ? op / kLayers : rnd(kLevels), k = first ? op % kLayers : rnd(kLayers), w = size[0] >> l, h = size[1] >> l;
                const GLint kind = first ? 0 : rnd(5), v = rnd(256), st = rnd(256);
                GLint x = 0, y = 0, rw = w, rh = h;
                if (kind) x = rnd(w), y = rnd(h), rw = 1 + rnd(w - x), rh = 1 + rnd(h - y);
                if (kind == 1) x &= ~7, y &= ~3;
                const GLint l2 = rnd(kLevels), k2 = (k + 1 + rnd(kLayers - 1)) % kLayers, w2 = size[0] >> l2, h2 = size[1] >> l2; // source of a blit
                if (kind == 4) rw = rw < w2 ? rw : w2, rh = rh < h2 ? rh : h2;
                const GLint x2 = rnd(w2 - rw + 1), y2 = rnd(h2 - rh + 1);
                const bool draws = kind == 3, blits = kind == 4, both = c.stencil && !draws && rnd(2), less = rnd(2);
                const GLbitfield bits = GL_DEPTH_BUFFER_BIT | (both || (first && c.stencil) ? GL_STENCIL_BUFFER_BIT : 0);
                const GLenum attach = c.stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT;
                const GLfloat d = static_cast<GLfloat>(v) / 255; // exact in all formats
                glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, attach, t, l, k);
                if (!op) that(glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "framebuffer incomplete");
                glScissor(x, y, rw, rh), glViewport(0, 0, w, h);
                if (draws) {
                    glEnable(GL_DEPTH_TEST), glDepthFunc(less ? GL_LESS : GL_GREATER), glDepthRange(d, d), draw(), glDisable(GL_DEPTH_TEST);
                } else if (blits) {
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, f[1]), glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, attach, t, l2, k2);
                    glBlitFramebuffer(x2, y2, x2 + rw, y2 + rh, x, y, x + rw, y + rh, bits, GL_NEAREST);
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, f[0]);
                } else {
                    glClearDepth(d), glClearStencil(st), glClear(bits);
                }
                for (GLint j = y; j < y + rh; ++j)
                    for (GLint i = x; i < x + rw; ++i) {
                        Pix& m = model[l][(k * h + j) * w + i];
                        const Pix& from = model[l2][(k2 * h2 + y2 + j - y) * w2 + x2 + i - x];
                        if (!draws || (less ? d < m.z : d > m.z)) m.z = blits ? from.z : d;
                        if (both || first) m.s = blits ? from.s : static_cast<GLuint>(st);
                    }
                if (op + 1 != kOps && (first || rnd(8))) continue;
                for (GLint r = 0; r < kLevels; ++r) {
                    const GLint n = (size[0] >> r) * (size[1] >> r) * kLayers;
                    GLint bad = 0, at = 0;
                    if (c.stencil) glGetTexImage(GL_TEXTURE_2D_ARRAY, r, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, got);
                    else glGetTexImage(GL_TEXTURE_2D_ARRAY, r, GL_DEPTH_COMPONENT, GL_FLOAT, z);
                    for (GLint i = n; i-- > 0;)
                        if (!close(c.stencil ? got[i].z : z[i], model[r][i].z, 1e-6f) || (c.stencil && (got[i].s & 255) != model[r][i].s)) ++bad, at = i;
                    if (!bad) continue;
                    g_ok = false, at %= n;
                    printf("  format %x, %dx%d, operation %d (kind %d, level %d, layer %d, %d,%d %dx%d): level %d has %d wrong texels, the first is %d: depth %d, want %d (1/255), stencil %u, want %u\n", c.fmt, size[0], size[1],
                           op, kind, l, k, x, y, rw, rh, r, bad, at, static_cast<int>((c.stencil ? got[at].z : z[at]) * 255 + 0.5f), static_cast<int>(model[r][at].z * 255 + 0.5f),
                           c.stencil ? got[at].s & 255 : 0, c.stencil ? model[r][at].s : 0);
                }
            }
            glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glDeleteTextures(1, &t);
        }
    glDisable(GL_SCISSOR_TEST), glDepthRange(0, 1), glDepthFunc(GL_LESS), glClearDepth(1), glClearStencil(0), glViewport(0, 0, kN, kN), glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glDeleteFramebuffers(2, f), glDeleteProgram(p);
}

// Stencil tests of shaders that discard or compute depth between others and clears, in any order on layers, against a model
void stencil_discard() {
    struct Pix { GLfloat z; GLuint s; };
    static const GLenum kFormat[] = {GL_DEPTH24_STENCIL8, GL_DEPTH32F_STENCIL8};
    static const GLint kSize[][3] = {{80, 48, 3}, {77, 45, 1}};
    constexpr GLint kOps = 96, kMax = 80 * 48 * 3;
    static Pix model[kMax], got[kMax];
    GLint old = 0;
    GLuint f, p[3], seed = 1;
    auto rnd = [&](GLint n) { return static_cast<GLint>((seed = seed * 1664525u + 1013904223u) >> 16) % n; };
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old);
    p[0] = pipeline(nullptr, "out vec4 o; void main() { o = vec4(1); }");
    p[1] = pipeline(nullptr, "out vec4 o; void main() { ivec2 c = ivec2(gl_FragCoord.xy); if ((c.x * 3 + c.y * 5) % 7 < 3) discard; o = vec4(1); }");
    p[2] = pipeline(nullptr, "uniform float z; out vec4 o; void main() { gl_FragDepth = z, o = vec4(1); }");
    glGenFramebuffers(1, &f), glPixelStorei(GL_PACK_ALIGNMENT, 1);
    for (const GLenum fmt : kFormat)
        for (const auto& size : kSize) {
            const GLint w = size[0], h = size[1], layers = size[2];
            GLuint t;
            glBindFramebuffer(GL_FRAMEBUFFER, f), glDrawBuffer(GL_NONE), glReadBuffer(GL_NONE), glViewport(0, 0, w, h), glEnable(GL_SCISSOR_TEST);
            glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D_ARRAY, t), glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, fmt, w, h, layers);
            for (GLint op = 0; op < kOps && g_ok; ++op) {
                const GLint k = op < layers ? op : rnd(layers), kind = op < layers ? 0 : rnd(6), ref = rnd(256), v = rnd(256); // clears of all and of a part, programs
                const bool all = !kind, less = rnd(2), tests = kind < 2 || rnd(4), depth = kind > 1 || all || rnd(2);
                const GLint x = all ? 0 : rnd(w), y = all ? 0 : rnd(h), rw = all ? w : 1 + rnd(w - x), rh = all ? h : 1 + rnd(h - y);
                const GLfloat d = static_cast<GLfloat>(v) / 255;
                glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, t, 0, k), glScissor(x, y, rw, rh);
                if (kind < 2) {
                    glClearDepth(d), glClearStencil(ref), glClear((depth ? GL_DEPTH_BUFFER_BIT : 0) | GL_STENCIL_BUFFER_BIT);
                } else {
                    const GLuint q = p[kind % 3];
                    glUseProgram(q), glUniform1f(glGetUniformLocation(q, "z"), d), glDepthRange(d, d);
                    glEnable(GL_DEPTH_TEST), glDepthFunc(less ? GL_LESS : GL_GREATER), tests ? glEnable(GL_STENCIL_TEST) : glDisable(GL_STENCIL_TEST);
                    glStencilFunc(GL_GEQUAL, ref, 0x7f), glStencilOp(GL_INVERT, GL_INCR_WRAP, GL_REPLACE), draw(), glDisable(GL_DEPTH_TEST), glDisable(GL_STENCIL_TEST);
                }
                for (GLint j = y; j < y + rh; ++j)
                    for (GLint i = x; i < x + rw; ++i) {
                        Pix& m = model[(k * h + j) * w + i];
                        if (kind < 2) {
                            if (depth) m.z = d;
                            m.s = static_cast<GLuint>(ref);
                        } else if (kind % 3 != 1 || (i * 3 + j * 5) % 7 >= 3) {
                            const bool sten = !tests || (static_cast<GLuint>(ref) & 0x7f) >= (m.s & 0x7f), pass = less ? d < m.z : d > m.z;
                            if (tests) m.s = !sten ? ~m.s & 255 : pass ? static_cast<GLuint>(ref) : (m.s + 1) & 255;
                            if (sten && pass) m.z = d;
                        }
                    }
                if (op + 1 != kOps && (op < layers || rnd(8))) continue;
                glGetTexImage(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, got);
                GLint bad = 0, at = 0;
                for (GLint i = w * h * layers; i-- > 0;)
                    if (!close(got[i].z, model[i].z, 1e-6f) || (got[i].s & 255) != model[i].s) ++bad, at = i;
                g_ok = g_ok && !bad;
                if (bad) printf("  format %x, %dx%d, operation %d (kind %d, layer %d): %d wrong, the first is %d: depth %f, want %f, stencil %u, want %u\n", fmt, w, h, op, kind, k, bad, at,
                                static_cast<double>(got[at].z), static_cast<double>(model[at].z), got[at].s & 255, model[at].s);
            }
            glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glDeleteTextures(1, &t), glDisable(GL_SCISSOR_TEST);
        }
    glDepthRange(0, 1), glDepthFunc(GL_LESS), glClearDepth(1), glClearStencil(0), glStencilFunc(GL_ALWAYS, 0, ~0u), glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glViewport(0, 0, kN, kN), glPixelStorei(GL_PACK_ALIGNMENT, 4), glDeleteFramebuffers(1, &f);
    for (const GLuint q : p) glDeleteProgram(q);
}

// depth_clears() with samples: clears, draws to some of the samples and reads of each sample by a shader, in any order
void depth_samples() {
    constexpr GLint kLayers = 2, kMax = 8, kOps = 40, kW = kN + 5, kH = kN + 3; // no whole blocks
    static GLfloat model[kLayers][kMax][kH][kW];
    const GLuint flat = pipeline(nullptr, "out vec4 o; void main() { o = vec4(1); }");
    const GLuint show = pipeline(nullptr, "uniform sampler2DMSArray t; uniform ivec2 at; out vec4 o; void main() { o = vec4(texelFetch(t, ivec3(gl_FragCoord.xy, at.x), at.y).x, 0, 0, 1); }");
    GLint old = 0, most = 0;
    GLuint f, seed = 7;
    auto rnd = [&](GLint n) { return static_cast<GLint>((seed = seed * 1664525u + 1013904223u) >> 16) % n; };
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old), glGetIntegerv(GL_MAX_DEPTH_TEXTURE_SAMPLES, &most);
    glGenFramebuffers(1, &f);
    static const GLenum kFormat[] = {GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT32F, GL_DEPTH24_STENCIL8};
    for (GLint samples = 2; samples <= most && samples <= kMax; samples *= 2)
        for (GLenum format : kFormat) {
            GLuint t;
            glBindFramebuffer(GL_FRAMEBUFFER, f), glDrawBuffer(GL_NONE), glReadBuffer(GL_NONE);
            glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D_MULTISAMPLE_ARRAY, t), glTexImage3DMultisample(GL_TEXTURE_2D_MULTISAMPLE_ARRAY, samples, format, kW, kH, kLayers, GL_TRUE);
            GLint n = samples;
            glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE_ARRAY, 0, GL_TEXTURE_SAMPLES, &n);
            if (n > kMax) n = kMax;
            for (GLint op = 0; op < kOps && g_ok; ++op) {
                const bool first = op < kLayers;
                const GLint k = first ? op : rnd(kLayers), kind = first ? 0 : rnd(4), v = rnd(256);
                const GLint x = kind ? rnd(kW) : 0, y = kind ? rnd(kH) : 0, w = kind ? 1 + rnd(kW - x) : kW, h = kind ? 1 + rnd(kH - y) : kH;
                const GLfloat d = static_cast<GLfloat>(v) / 255;
                const bool draws = kind > 1, less = rnd(2);
                const GLuint mask = kind == 3 ? 1u + static_cast<GLuint>(rnd((1 << n) - 1)) : ~0u;
                glBindFramebuffer(GL_FRAMEBUFFER, f), glFramebufferTextureLayer(GL_FRAMEBUFFER, format == GL_DEPTH24_STENCIL8 ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT, t, 0, k);
                if (!op) that(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "framebuffer incomplete");
                glEnable(GL_SCISSOR_TEST), glScissor(x, y, w, h), glViewport(0, 0, kW, kH);
                if (draws) {
                    glEnable(GL_SAMPLE_MASK), glSampleMaski(0, mask), glUseProgram(flat);
                    glEnable(GL_DEPTH_TEST), glDepthFunc(less ? GL_LESS : GL_GREATER), glDepthRange(d, d), draw();
                    glDisable(GL_DEPTH_TEST), glDepthFunc(GL_LESS), glDepthRange(0, 1), glSampleMaski(0, ~0u), glDisable(GL_SAMPLE_MASK);
                } else {
                    glClearDepth(d), glClear(GL_DEPTH_BUFFER_BIT);
                }
                glDisable(GL_SCISSOR_TEST);
                for (GLint i = 0; i < n; ++i)
                    for (GLint b = y; b < y + h; ++b)
                        for (GLint a = x; a < x + w; ++a) {
                            GLfloat& m = model[k][i][b][a];
                            if (!draws || ((mask >> i & 1) && (less ? d < m : d > m))) m = d;
                        }
                if (op + 1 != kOps && (first || rnd(6))) continue;
                glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glViewport(0, 0, kN, kN), glUseProgram(show);
                for (GLint i = 0; i < n * kLayers && g_ok; ++i) {
                    glUniform2i(glGetUniformLocation(show, "at"), i / n, i % n), clear(), draw(), read();
                    for (GLint b = 0; b < kN; ++b)
                        for (GLint a = 0; a < kN && g_ok; ++a) expect(a, b, model[i / n][i % n][b][a], 0, 0, 2e-3f);
                    if (!g_ok) printf("  format %x, %d samples, operation %d (kind %d, layer %d, %d,%d %dx%d): layer %d, sample %d\n", format, n, op, kind, k, x, y, w, h, i / n, i % n);
                }
            }
            glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glDeleteTextures(1, &t);
        }
    glClearDepth(1), glViewport(0, 0, kN, kN), glDeleteFramebuffers(1, &f), glDeleteProgram(flat), glDeleteProgram(show);
}

void stencil_texturing() {
    const GLuint stencil = pipeline(nullptr, "uniform usampler2D t; out vec4 o; void main() { o = vec4(texelFetch(t, ivec2(gl_FragCoord.xy), 0).x, 0, 0, 255) / 255.0; }");
    const GLuint depth = pipeline(nullptr, "uniform sampler2D t; out vec4 o; void main() { o = vec4(texelFetch(t, ivec2(gl_FragCoord.xy), 0).x, 0, 0, 1); }");
    GLuint t[2], f;
    GLint old = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old);
    glGenTextures(2, t), glBindTexture(GL_TEXTURE_2D, t[0]), glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH24_STENCIL8, kN, kN), nearest(GL_TEXTURE_2D);
    glGenFramebuffers(1, &f), glBindFramebuffer(GL_FRAMEBUFFER, f), glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, t[0], 0), glDrawBuffer(GL_NONE), glReadBuffer(GL_NONE);
    that(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "framebuffer incomplete");
    glEnable(GL_SCISSOR_TEST);
    for (int i = 0; i < 16; ++i) glScissor(i % 4 * 8, i / 4 * 8, 8, 8), glClearStencil(i * 15 + 3), glClearDepth(i / 16.0), glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    // The right half is incremented by a draw
    glScissor(16, 0, 16, kN), glEnable(GL_STENCIL_TEST), glStencilFunc(GL_ALWAYS, 0, 255), glStencilOp(GL_INCR, GL_INCR, GL_INCR);
    glUseProgram(depth), glBindTexture(GL_TEXTURE_2D, 0), draw();
    glDisable(GL_STENCIL_TEST), glDisable(GL_SCISSOR_TEST), glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP), glClearStencil(0), glClearDepth(1);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glBindTexture(GL_TEXTURE_2D, t[0]);
    for (int k = 0; k < 3; ++k) { // stencil, depth and stencil again
        glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, k == 1 ? GL_DEPTH_COMPONENT : GL_STENCIL_INDEX);
        glUseProgram(k == 1 ? depth : stencil), clear(), draw(), read();
        for (int y = 1; y < kN; y += 3)
            for (int x = 1; x < kN; x += 3) {
                const int i = x / 8 + y / 8 * 4;
                expect(x, y, k == 1 ? static_cast<float>(i) / 16 : static_cast<float>(i * 15 + 3 + (x >= 16)) / 255, 0, 0, 1e-4f);
            }
    }
    if (has("GL_ARB_texture_stencil8")) {
        static GLubyte st[kN][kN], back[kN][kN];
        for (int i = 0; i < kN * kN; ++i) st[i / kN][i % kN] = static_cast<GLubyte>(i * 7 + i / 256);
        glBindTexture(GL_TEXTURE_2D, t[1]), nearest(GL_TEXTURE_2D);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_STENCIL_INDEX8, kN, kN, 0, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, st);
        glUseProgram(stencil), clear(), draw(), read();
        for (int y = 0; y < kN; ++y)
            for (int x = 0; x < kN; x += 3) expect(x, y, static_cast<float>(st[y][x]) / 255, 0, 0, 1e-4f);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, back);
        that(!memcmp(st, back, sizeof st), "stencil texture read back differs");
    }
    glDeleteFramebuffers(1, &f), glDeleteTextures(2, t), glDeleteProgram(stencil), glDeleteProgram(depth);
}

// Integer textures with a border colour: every texel up to the edge, and the colour outside
void integer_border() {
    GLuint p[2][2];
    for (int sign = 0; sign < 2; ++sign)
        for (int moved = 0; moved < 2; ++moved) {
            char src[220];
            snprintf(src, sizeof(src), "uniform %csampler2D t; uniform ivec4 base; out vec4 o; void main() { o = vec4(ivec4(textureOffset(t, gl_FragCoord.xy / 16.0 - 0.5, ivec2(%d, %d))) - base) / 255.0; }",
                     sign ? 'i' : 'u', moved * 2, -moved);
            p[sign][moved] = pipeline(nullptr, src);
        }
    static const struct {
        GLenum ifmt, fmt;
        bool sign;
    } formats[] = {{GL_R8UI, GL_RED_INTEGER, false}, {GL_RG8I, GL_RG_INTEGER, true}, {GL_RGBA8UI, GL_RGBA_INTEGER, false}, {GL_R16UI, GL_RED_INTEGER, false},
                   {GL_RGBA16I, GL_RGBA_INTEGER, true}, {GL_R32UI, GL_RED_INTEGER, false}, {GL_RG32I, GL_RG_INTEGER, true}, {GL_RGBA32UI, GL_RGBA_INTEGER, false}};
    // As floats all but the first set would not be finite
    static const GLint borders[][4] = {{90, 60, 30, 1}, {-1, -2, -3, -4}, {0x7f800001, 0x7fc00000, -0x7fffff, -0x800000}};
    GLuint t;
    glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), nearest(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
    for (const auto& f : formats) for (int set = 0; set < 3; ++set) {
        const bool wide = f.ifmt == GL_R32UI || f.ifmt == GL_RG32I || f.ifmt == GL_RGBA32UI;
        if (!wide && (set == 2 || (set && !f.sign))) continue; // not a value of the format
        const GLint* const border = borders[set];
        GLint base[4];
        for (int c = 0; c < 4; ++c) base[c] = set ? border[c] - 50 : 0;
        glTexParameterIiv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
        const int n = f.fmt == GL_RED_INTEGER ? 1 : f.fmt == GL_RG_INTEGER ? 2 : 4;
        static GLint texel[8 * 8 * 4];
        for (int i = 0; i < 64 * n; ++i) texel[i] = base[i % n] + i % 100 + 10;
        glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(f.ifmt), 8, 8, 0, f.fmt, f.sign ? GL_INT : GL_UNSIGNED_INT, texel);
        for (int moved = 0; moved < 2; ++moved) {
            glUseProgram(p[f.sign][moved]), glUniform4iv(glGetUniformLocation(p[f.sign][moved], "base"), 1, base), clear(), draw(), read();
            int in = 0, out = 0, x0 = 0, y0 = 0;
            for (int y = 0; y < kN; ++y)
                for (int x = 0; x < kN; ++x) {
                    const int tx = x / 2 - 4 + moved * 2, ty = y / 2 - 4 - moved;
                    const bool inside = tx >= 0 && tx < 8 && ty >= 0 && ty < 8;
                    for (int c = 0; c < n; ++c)
                        if (!close(g_px[y][x][c] * 255, static_cast<float>((inside ? texel[(ty * 8 + tx) * n + c] : border[c]) - base[c]), 0.01f)) ++(inside ? in : out), x0 = x, y0 = y;
                }
            if (in || out) printf("  format %x, border %d, offset %d: %d values inside and %d outside are wrong, %d at %d, %d\n", f.ifmt, set, moved, in, out, static_cast<int>(g_px[y0][x0][0] * 255), x0, y0), g_ok = false;
        }
    }
    glDeleteTextures(1, &t), glDeleteProgram(p[0][0]), glDeleteProgram(p[0][1]), glDeleteProgram(p[1][0]), glDeleteProgram(p[1][1]);
}

// Bytes of red, and of red and green, read from textures and framebuffers with more, as many or fewer components
void red_rows() {
    constexpr int kW = 37, kH = 11;
    static GLubyte src[kH][kW][4], got[kH * kW * 2 + 1];
    for (int i = 0; i < kH * kW * 4; ++i) src[0][0][i] = static_cast<GLubyte>(i * 59 + i / 7);
    GLuint t, f;
    GLint old = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old);
    glGenFramebuffers(1, &f), glBindFramebuffer(GL_FRAMEBUFFER, f), glPixelStorei(GL_PACK_ALIGNMENT, 1);
    static const GLenum formats[] = {GL_R8, GL_RG8, GL_RGB8, GL_RGBA8};
    for (int k = 0; k < 4; ++k) {
        glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), nearest(GL_TEXTURE_2D);
        glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(formats[k]), kW, kH, 0, GL_RGBA, GL_UNSIGNED_BYTE, src);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
        for (int way = 0; way < 4; ++way) {
            const int n = 1 + (way & 1), size = kW * kH * n;
            got[size] = 0xa5;
            if (way < 2) glGetTexImage(GL_TEXTURE_2D, 0, n == 1 ? GL_RED : GL_RG, GL_UNSIGNED_BYTE, got);
            else glReadPixels(0, 0, kW, kH, n == 1 ? GL_RED : GL_RG, GL_UNSIGNED_BYTE, got);
            int bad = got[size] != 0xa5;
            for (int i = 0; i < size; ++i) bad += got[i] != (i % n <= k ? src[0][i / n][i % n] : 0);
            if (bad) printf("  format %x, way %d: %d bytes are wrong\n", formats[k], way, bad), g_ok = false;
        }
        glDeleteTextures(1, &t);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glDeleteFramebuffers(1, &f), glPixelStorei(GL_PACK_ALIGNMENT, 4);
}

// Depth and stencil from two images: cleared, drawn, read, blitted, copied, exchanged and deleted
void depth_stencil_apart() {
    const GLuint at = pipeline(nullptr, "uniform float z; out vec4 o; void main() { gl_FragDepth = z; o = vec4(1); }");
    const GLint z = glGetUniformLocation(at, "z");
    constexpr int kW = 64;
    GLint old = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old);
    static struct { GLfloat z; GLuint s; } ds[kW * kW];
    static GLfloat dz[kW * kW];
    static GLubyte ss[kW * kW];
    glUseProgram(at), glPixelStorei(GL_PACK_ALIGNMENT, 1);
    for (int way = 0; way < 6 && g_ok; ++way) {
        const bool textures = way & 1;
        const GLsizei samples = way >= 4 ? 4 : 0;
        const GLenum zf = way & 2 ? GL_DEPTH_COMPONENT32F : GL_DEPTH_COMPONENT24;
        if (textures && samples) continue;
        // Framebuffers 0 and 1 have three images each, 2 is for the images of 1
        GLuint f[3], rb[7] = {}, t[4] = {};
        glGenFramebuffers(3, f), glGenRenderbuffers(7, rb), glGenTextures(4, t);
        const auto look = [&](const char* how, const auto& wz, const auto& ws) {
            for (int packed = 0; packed < 2; ++packed) {
                if (packed) glReadPixels(0, 0, kW, kW, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, ds);
                else glReadPixels(0, 0, kW, kW, GL_DEPTH_COMPONENT, GL_FLOAT, dz), glReadPixels(0, 0, kW, kW, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, ss);
                int bad_z = 0, bad_s = 0;
                for (int i = 0; i < kW * kW; ++i)
                    bad_z += !close(packed ? ds[i].z : dz[i], wz(i % kW, i / kW), 1e-6f), bad_s += (packed ? ds[i].s & 0xff : ss[i]) != static_cast<GLuint>(ws(i % kW, i / kW));
                if (bad_z || bad_s) printf("  way %d, %s%s: %d depths and %d stencils are wrong\n", way, how, packed ? ", together" : "", bad_z, bad_s), g_ok = false;
            }
        };
        const auto drawn_z = [](int x, int y) { return x >= kW - 8 && y < 8 ? 0.5f : x >= kW / 2 ? 0.75f : y < kW / 2 ? 0.125f : 0.25f; };
        const auto drawn_s = [](int x, int y) { return x < 8 && y < 8 ? 0x11 : x >= kW / 2 ? 0x35 : y < kW / 2 ? 0x7e : 0x80; };
        for (int k = 0; k < 2; ++k) {
            const GLsizei n = k ? 0 : samples;
            glBindFramebuffer(GL_FRAMEBUFFER, f[k]);
            for (int i = 0; i < 3; ++i) {
                const GLenum ifmt = i == 0 ? GL_RGBA8 : i == 1 ? zf : GL_DEPTH24_STENCIL8, where = i == 0 ? GL_COLOR_ATTACHMENT0 : i == 1 ? GL_DEPTH_ATTACHMENT : GL_STENCIL_ATTACHMENT;
                if (textures && i) {
                    glBindTexture(GL_TEXTURE_2D, t[2 * k + i - 1]), nearest(GL_TEXTURE_2D);
                    if (i == 1) glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(ifmt), kW, kW, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
                    else glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, kW, kW, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, nullptr);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, where, GL_TEXTURE_2D, t[2 * k + i - 1], 0);
                } else {
                    glBindRenderbuffer(GL_RENDERBUFFER, rb[3 * k + i]), glRenderbufferStorageMultisample(GL_RENDERBUFFER, n, ifmt, kW, kW);
                    glFramebufferRenderbuffer(GL_FRAMEBUFFER, where, GL_RENDERBUFFER, rb[3 * k + i]);
                }
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, f[0]);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_UNSUPPORTED) snprintf(g_lacks, sizeof g_lacks, "depth and stencil from two images");
        else {
            glViewport(0, 0, kW, kW), glClearDepth(0.75), glClearStencil(0x35), glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            // The left half passes, then its lower part passes again while its upper part fails the test of depth
            glEnable(GL_DEPTH_TEST), glDepthFunc(GL_LESS), glEnable(GL_STENCIL_TEST), glEnable(GL_SCISSOR_TEST);
            glStencilFunc(GL_ALWAYS, 0x7f, 0xff), glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE), glScissor(0, 0, kW / 2, kW), glUniform1f(z, 0.25f), draw();
            glStencilFunc(GL_EQUAL, 0x7f, 0xff), glStencilOp(GL_KEEP, GL_INCR, GL_DECR), glScissor(0, 0, kW, kW / 2), glUniform1f(z, 0.125f), draw();
            glScissor(0, kW / 2, kW, kW / 2), glUniform1f(z, 0.875f), draw();
            glScissor(0, 0, 8, 8), glClearStencil(0x11), glClear(GL_STENCIL_BUFFER_BIT);
            glScissor(kW - 8, 0, 8, 8), glClearDepth(0.5), glClear(GL_DEPTH_BUFFER_BIT), glDisable(GL_SCISSOR_TEST);
            if (!samples) look("drawn", drawn_z, drawn_s);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, f[1]), glClearStencil(0), glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            glBlitFramebuffer(0, 0, kW, kW, 0, 0, kW, kW, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, f[1]), look("blit of depth", drawn_z, [](int, int) { return 0; });
            glClear(GL_DEPTH_BUFFER_BIT), glBindFramebuffer(GL_READ_FRAMEBUFFER, f[0]);
            glBlitFramebuffer(0, 0, kW, kW, 0, 0, kW, kW, GL_STENCIL_BUFFER_BIT, GL_NEAREST);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, f[1]), look("blit of stencil", [](int, int) { return 0.5f; }, drawn_s);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, f[0]), glBlitFramebuffer(0, 0, kW, kW, 0, 0, kW, kW, GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
            glBindFramebuffer(GL_FRAMEBUFFER, f[1]), look("blit of both", drawn_z, drawn_s);
            GLuint whole;
            glGenTextures(1, &whole), glBindTexture(GL_TEXTURE_2D, whole), nearest(GL_TEXTURE_2D), glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, 0, 0, kW, kW, 0);
            glBindFramebuffer(GL_FRAMEBUFFER, f[2]), glDrawBuffer(GL_NONE), glReadBuffer(GL_NONE);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, whole, 0), look("copy to a texture", drawn_z, drawn_s);
            // The depth buffer of 1 with a second stencil buffer in turn: draws of one must not reach the stencil of the other
            glBindRenderbuffer(GL_RENDERBUFFER, rb[6]), glRenderbufferStorage(GL_RENDERBUFFER, GL_STENCIL_INDEX8, kW, kW);
            if (!textures) {
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb[4]);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb[6]);
                glClearStencil(0), glClear(GL_STENCIL_BUFFER_BIT), glStencilFunc(GL_ALWAYS, 0, 0xff), glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
                for (int i = 0; i < 3; ++i) // nearer each time: every draw passes
                    for (int k = 1; k < 3; ++k) glBindFramebuffer(GL_FRAMEBUFFER, f[k]), glUniform1f(z, 0.1f - 0.01f * static_cast<float>(2 * i + k)), draw();
                look("second stencil buffer", [](int, int) { return 0.04f; }, [](int, int) { return 3; });
                glBindFramebuffer(GL_FRAMEBUFFER, f[1]), look("first stencil buffer", [](int, int) { return 0.04f; }, [&](int x, int y) { return drawn_s(x, y) + 3; });
                // Deleted from the bound framebuffer, the other image stays in use
                glDeleteRenderbuffers(1, &rb[5]), glUniform1f(z, 0.02f), draw();
                glReadPixels(0, 0, kW, kW, GL_DEPTH_COMPONENT, GL_FLOAT, dz);
                glBindFramebuffer(GL_FRAMEBUFFER, f[2]), glDeleteRenderbuffers(1, &rb[4]), glUniform1f(z, 0.9f), draw();
                glReadPixels(0, 0, kW, kW, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, ss);
                int bad = 0;
                for (int i = 0; i < kW * kW; ++i) bad += !close(dz[i], 0.02f, 1e-6f) || ss[i] != 4;
                if (bad) printf("  way %d, one of the two deleted: %d pixels are wrong\n", way, bad), g_ok = false;
            }
            glDeleteTextures(1, &whole);
        }
        glDisable(GL_DEPTH_TEST), glDisable(GL_STENCIL_TEST);
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glDeleteFramebuffers(3, f), glDeleteRenderbuffers(7, rb), glDeleteTextures(4, t);
    }
    glClearDepth(1), glClearStencil(0), glDepthFunc(GL_LESS), glStencilFunc(GL_ALWAYS, 0, ~0u), glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glPixelStorei(GL_PACK_ALIGNMENT, 4), glViewport(0, 0, kN, kN), glDeleteProgram(at);
}

// Layers with the stencil attached alone, cleared, drawn and cleared together
void stencil_layers() {
    const GLuint show = pipeline(nullptr, "uniform usampler2DArray t; uniform int at; out vec4 o; void main() { o = vec4(float(texture(t, vec3(gl_FragCoord.xy / 32.0, at)))) / 255.0; }");
    const GLuint flat = pipeline(nullptr, "out vec4 o; void main() { o = vec4(1); }");
    constexpr int kLayers = 6;
    GLuint t, f;
    GLint old = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old);
    for (int k = 0; k < 6; ++k) {
        const int way = k % 3;
        glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D_ARRAY, t);
        if (k < 3) nearest(GL_TEXTURE_2D_ARRAY); // else with room for the other levels
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH24_STENCIL8, kN, kN, kLayers, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, nullptr);
        glGenFramebuffers(1, &f), glBindFramebuffer(GL_FRAMEBUFFER, f), glDrawBuffer(GL_NONE), glReadBuffer(GL_NONE);
        for (int i = 0; i < (way == 2 ? 1 : kLayers); ++i) {
            if (way == 2) glFramebufferTexture(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, t, 0);
            else glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, t, 0, i);
            that(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "framebuffer incomplete");
            if (way != 1) glClearStencil(40 + i * 30), glClear(GL_STENCIL_BUFFER_BIT);
            else glEnable(GL_STENCIL_TEST), glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE), glStencilFunc(GL_ALWAYS, 40 + i * 30, 255), glUseProgram(flat), draw();
            glDisable(GL_STENCIL_TEST);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glUseProgram(show), nearest(GL_TEXTURE_2D_ARRAY);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
        for (int i = 0; i < 2 * kLayers; ++i) {
            static const GLenum axes[] = {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R};
            for (const GLenum axis : axes)
                glTexParameteri(GL_TEXTURE_2D_ARRAY, axis, i < kLayers ? GL_CLAMP_TO_EDGE : GL_CLAMP_TO_BORDER);
            glUniform1i(glGetUniformLocation(show, "at"), i % kLayers), clear(), draw(), read();
            for (int c = 0; c < 4; ++c) expect(c % 2 * 24 + 3, c / 2 * 24 + 5, static_cast<float>(40 + (way == 2 ? 0 : i % kLayers * 30)) / 255, static_cast<float>(40 + (way == 2 ? 0 : i % kLayers * 30)) / 255, static_cast<float>(40 + (way == 2 ? 0 : i % kLayers * 30)) / 255, 1e-4f);
        }
        glDeleteFramebuffers(1, &f), glDeleteTextures(1, &t);
    }
    glClearStencil(0), glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP), glDeleteProgram(show), glDeleteProgram(flat);
}

// A stencil view shows what clears, draws, blits and uploads wrote since it was last sampled, on levels, layers and samples
void stencil_updates() {
    const GLuint show = pipeline(nullptr, "uniform usampler2DArray t; uniform ivec2 at; out vec4 o; void main() { o = vec4(texelFetch(t, ivec3(gl_FragCoord.xy, at.x), at.y).x, 0, 0, 255) / 255.0; }");
    const GLuint show_ms = pipeline(nullptr, "uniform usampler2DMS t; uniform ivec2 at; out vec4 o; void main() { o = vec4(texelFetch(t, ivec2(gl_FragCoord.xy), at.y).x, 0, 0, 255) / 255.0; }");
    const GLuint flat = pipeline(nullptr, "out vec4 o; void main() { o = vec4(1); }");
    GLuint t[2], f[2];
    GLint old = 0, samples = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old);
    glGenTextures(2, t), glGenFramebuffers(2, f);
    glBindTexture(GL_TEXTURE_2D_ARRAY, t[0]), glTexStorage3D(GL_TEXTURE_2D_ARRAY, 2, GL_DEPTH24_STENCIL8, 2 * kN, 2 * kN, 3), nearest(GL_TEXTURE_2D_ARRAY);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
    for (GLuint i : f) glBindFramebuffer(GL_FRAMEBUFFER, i), glDrawBuffer(GL_NONE), glReadBuffer(GL_NONE);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, f[0]);
    auto target = [&](GLenum which, GLint level, GLint layer) { glFramebufferTextureLayer(which, GL_DEPTH_STENCIL_ATTACHMENT, t[0], level, layer); };
    auto looks = [&](const char* what, GLuint p, GLint layer, GLint level, GLint left, GLint right) { // of column 16
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glViewport(0, 0, kN, kN), glUseProgram(p);
        glUniform2i(glGetUniformLocation(p, "at"), layer, level), clear(), draw(), read();
        const bool before = g_ok;
        g_ok = true;
        for (int y = 1; y < kN; y += 5)
            for (int x = 1; x < kN; x += 5) expect(x, y, static_cast<float>(x < 16 ? left : right) / 255, 0, 0, 1e-4f);
        if (!g_ok) printf("  after %s: layer %d, level or sample %d\n", what, layer, level);
        g_ok = g_ok && before;
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, f[0]), glBindFramebuffer(GL_READ_FRAMEBUFFER, f[1]);
    };
    for (GLint i = 0; i < 6; ++i) target(GL_DRAW_FRAMEBUFFER, i / 3, i % 3), glClearStencil(10 + i), glClearDepth(0.5), glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    for (GLint i = 0; i < 6; ++i) looks("clears", show, i % 3, i / 3, 10 + i, 10 + i);
    target(GL_DRAW_FRAMEBUFFER, 1, 2), glEnable(GL_SCISSOR_TEST), glScissor(16, 0, 16, kN), glClearStencil(77), glClear(GL_STENCIL_BUFFER_BIT), glDisable(GL_SCISSOR_TEST);
    looks("a clear of a part", show, 2, 1, 15, 77);
    target(GL_DRAW_FRAMEBUFFER, 1, 1), glEnable(GL_STENCIL_TEST), glStencilFunc(GL_ALWAYS, 99, 255), glStencilOp(GL_REPLACE, GL_REPLACE, GL_REPLACE);
    glUseProgram(flat), glViewport(0, 0, 16, kN), draw(), glDisable(GL_STENCIL_TEST), glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    looks("a draw", show, 1, 1, 99, 14);
    target(GL_READ_FRAMEBUFFER, 1, 2), target(GL_DRAW_FRAMEBUFFER, 0, 1), glBlitFramebuffer(0, 0, kN, kN, 0, 0, kN, kN, GL_STENCIL_BUFFER_BIT, GL_NEAREST);
    looks("a blit", show, 1, 0, 15, 77);
    static GLuint px[kN * kN];
    for (GLint i = 0; i < kN * kN; ++i) px[i] = i % kN < 16 ? 201 : 202;
    glBindTexture(GL_TEXTURE_2D_ARRAY, t[0]), glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 1, 0, 0, 0, kN, kN, 1, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, px);
    looks("an upload", show, 0, 1, 201, 202);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0), glGetIntegerv(GL_MAX_DEPTH_TEXTURE_SAMPLES, &samples);
    if (samples >= 4) {
        glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, t[1]), glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_DEPTH24_STENCIL8, kN, kN, GL_TRUE);
        glTexParameteri(GL_TEXTURE_2D_MULTISAMPLE, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D_MULTISAMPLE, t[1], 0);
        that(glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "multisampled framebuffer incomplete");
        glViewport(0, 0, kN, kN), glClearStencil(33), glClear(GL_STENCIL_BUFFER_BIT);
        for (GLint i = 0; i < 4; ++i) looks("a multisampled clear", show_ms, 0, i, 33, 33);
        glEnable(GL_STENCIL_TEST), glEnable(GL_SAMPLE_MASK), glStencilFunc(GL_ALWAYS, 0, 255), glStencilOp(GL_REPLACE, GL_REPLACE, GL_REPLACE);
        glUseProgram(flat), glViewport(16, 0, 16, kN);
        for (GLint i = 0; i < 4; ++i) glSampleMaski(0, 1u << i), glStencilFunc(GL_ALWAYS, 50 + i, 255), draw();
        glSampleMaski(0, ~0u), glDisable(GL_SAMPLE_MASK), glDisable(GL_STENCIL_TEST), glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP), glStencilFunc(GL_ALWAYS, 0, 255);
        for (GLint i = 0; i < 4; ++i) looks("draws to single samples", show_ms, 0, i, 33, 50 + i);
        glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glViewport(0, 0, kN, kN), glClearStencil(0), glClearDepth(1);
    glDeleteFramebuffers(2, f), glDeleteTextures(2, t), glDeleteProgram(show), glDeleteProgram(show_ms), glDeleteProgram(flat);
}

// The sample mask also counts for textures with one sample; formats that have no such target get more. Others ignore it.
void one_sample() {
    const GLuint show = pipeline(nullptr, "uniform sampler2DMS t; uniform int n; out vec4 o; void main() { o = vec4(0); for (int i = 0; i < n; ++i) o += texelFetch(t, ivec2(gl_FragCoord.xy), i) / float(n); }");
    const GLuint flat = pipeline(nullptr, "out vec4 o; void main() { o = vec4(0, 1, 0, 1); }");
    GLint old = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old);
    const GLenum formats[] = {GL_RGBA32F, GL_RGBA8};
    for (GLenum format : formats) {
        GLuint t, f, q;
        GLint n = 0;
        glGenTextures(1, &t), glGenFramebuffers(1, &f), glGenQueries(1, &q);
        glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, t), glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 1, format, kN, kN, GL_TRUE);
        glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE, 0, GL_TEXTURE_SAMPLES, &n);
        const GLuint all = (1u << n) - 1, masks[] = {0u, ~all, all, ~0u};
        for (GLuint mask : masks) {
            GLuint passed = 0;
            glBindFramebuffer(GL_FRAMEBUFFER, f), glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, t, 0);
            that(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "framebuffer incomplete");
            clear(1), glEnable(GL_SAMPLE_MASK), glSampleMaski(0, mask), glUseProgram(flat);
            glBeginQuery(GL_SAMPLES_PASSED, q), draw(), glEndQuery(GL_SAMPLES_PASSED), glGetQueryObjectuiv(q, GL_QUERY_RESULT, &passed);
            glDisable(GL_SAMPLE_MASK), glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old));
            glUseProgram(show), glUniform1i(glGetUniformLocation(show, "n"), n), clear(), draw(), read();
            const bool drawn = mask & all, before = g_ok;
            g_ok = true;
            for (int y = 1; y < kN; y += 5)
                for (int x = 1; x < kN; x += 5) expect(x, y, !drawn, drawn, 0);
            that((passed != 0) == drawn, "samples passed");
            if (!g_ok) printf("  format %x, %d sample(s), mask %x, %u passed\n", format, n, mask, passed);
            g_ok = g_ok && before;
        }
        glDeleteFramebuffers(1, &f), glDeleteTextures(1, &t), glDeleteQueries(1, &q);
    }
    glEnable(GL_SAMPLE_MASK), glSampleMaski(0, 0), glUseProgram(flat), clear(1), draw(), glSampleMaski(0, ~0u), glDisable(GL_SAMPLE_MASK), read();
    for (int y = 1; y < kN; y += 5)
        for (int x = 1; x < kN; x += 5) expect(x, y, 0, 1, 0);
    glDeleteProgram(show), glDeleteProgram(flat);
}

// ---- Depth and stencil beyond one surface of a copy ----

// Textures of depth and stencil v / 256 and v, with samples or layers (never both)
struct WideZs {
    WideZs(GLint width, GLint height, GLint layers, GLint count) : w(width), h(height), samples(count), target(count ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D_ARRAY) {
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old);
        glGenTextures(3, t), glGenFramebuffers(2, f);
        ok = w <= limit(GL_MAX_TEXTURE_SIZE) && h <= limit(GL_MAX_TEXTURE_SIZE) && layers <= limit(GL_MAX_ARRAY_TEXTURE_LAYERS) && samples <= limit(GL_MAX_DEPTH_TEXTURE_SAMPLES);
        const char* const what = ok ? "memory for " : "";
        for (GLint i = 0; i < 2 && ok; ++i) {
            glBindTexture(target, t[i]);
            if (samples) glTexImage2DMultisample(target, samples, GL_DEPTH24_STENCIL8, w, h, GL_TRUE);
            else glTexStorage3D(target, 1, GL_DEPTH24_STENCIL8, w, h, i ? 1 : layers), nearest(target);
            ok = alloc();
        }
        if (samples && ok) glBindTexture(GL_TEXTURE_2D, t[2]), glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH24_STENCIL8, w, h), ok = alloc();
        if (ok) ok = (px = static_cast<GLuint*>(malloc(size() * 4))) != nullptr;
        if (!ok) {
            snprintf(g_lacks, sizeof g_lacks, "%s%d x %d with %d %s", what, w, h, samples ? samples : layers, samples ? "samples" : "layers");
            return;
        }
        if (samples) glBindTexture(target, t[0]), glGetTexLevelParameteriv(target, 0, GL_TEXTURE_SAMPLES, &samples); // can be more
        flat = pipeline(nullptr, "out vec4 o; void main() { o = vec4(1); }");
        static const char* const kShow[2][2] = {
            {"uniform sampler2DArray t; uniform ivec3 at; out vec4 o; void main() { o = vec4(texelFetch(t, ivec3(ivec2(gl_FragCoord.xy) + at.xy, at.z), 0).x, 0, 0, 1); }",
             "uniform usampler2DArray t; uniform ivec3 at; out vec4 o; void main() { o = vec4(float(texelFetch(t, ivec3(ivec2(gl_FragCoord.xy) + at.xy, at.z), 0).x) / 256.0, 0, 0, 1); }"},
            {"uniform sampler2DMS t; uniform ivec3 at; out vec4 o; void main() { o = vec4(texelFetch(t, ivec2(gl_FragCoord.xy) + at.xy, at.z).x, 0, 0, 1); }",
             "uniform usampler2DMS t; uniform ivec3 at; out vec4 o; void main() { o = vec4(float(texelFetch(t, ivec2(gl_FragCoord.xy) + at.xy, at.z).x) / 256.0, 0, 0, 1); }"}};
        for (int i = 0; i < 2; ++i) show[i] = !i || has("GL_ARB_stencil_texturing") ? pipeline(nullptr, kShow[samples > 0][i]) : 0;
        for (GLuint i : f) glBindFramebuffer(GL_FRAMEBUFFER, i), glDrawBuffer(GL_NONE), glReadBuffer(GL_NONE);
    }
    ~WideZs() {
        free(px);
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glViewport(0, 0, kN, kN), glClearStencil(0), glClearDepth(1);
        glDeleteFramebuffers(2, f), glDeleteTextures(3, t), glDeleteProgram(flat), glDeleteProgram(show[0]), glDeleteProgram(show[1]);
    }
    WideZs(const WideZs&) = delete;
    WideZs& operator=(const WideZs&) = delete;

    size_t size() const { return static_cast<size_t>(w) * static_cast<size_t>(h); }
    static bool alloc() {
        const GLenum e = glGetError();
        if (e && e != GL_OUT_OF_MEMORY) printf("  allocation: error %x\n", e), g_ok = false;
        return !e;
    }
    // Draws go to texture d, reads come from texture s
    void bind(GLint d, GLint dk, GLint s, GLint sk) {
        for (int i = 0; i < 2; ++i) {
            const GLenum which = i ? GL_READ_FRAMEBUFFER : GL_DRAW_FRAMEBUFFER;
            glBindFramebuffer(which, f[i]);
            if (samples) glFramebufferTexture2D(which, GL_DEPTH_STENCIL_ATTACHMENT, (i ? s : d) == 2 ? GL_TEXTURE_2D : target, t[i ? s : d], 0);
            else glFramebufferTextureLayer(which, GL_DEPTH_STENCIL_ATTACHMENT, t[i ? s : d], 0, i ? sk : dk);
            that(glCheckFramebufferStatus(which) == GL_FRAMEBUFFER_COMPLETE, "framebuffer incomplete");
        }
    }
    void fill(GLint x, GLint y, GLint width, GLint height, GLint v, bool draws) {
        glEnable(GL_SCISSOR_TEST), glScissor(x, y, width, height);
        if (draws) {
            glEnable(GL_DEPTH_TEST), glDepthFunc(GL_ALWAYS), glDepthRange(v / 256.0, v / 256.0), glUseProgram(flat), glViewport(0, 0, w, h);
            glEnable(GL_STENCIL_TEST), glStencilFunc(GL_ALWAYS, v, 255), glStencilOp(GL_REPLACE, GL_REPLACE, GL_REPLACE), draw();
            glDisable(GL_STENCIL_TEST), glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP), glDisable(GL_DEPTH_TEST), glDepthFunc(GL_LESS), glDepthRange(0, 1);
        } else {
            glClearDepth(v / 256.0), glClearStencil(v), glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        }
        glDisable(GL_SCISSOR_TEST);
    }
    void blit(GLint x0, GLint y0, GLint x1, GLint y1, bool turned = false) {
        const GLint dx0 = turned ? w - x0 : x0, dy0 = turned ? h - y0 : y0, dx1 = turned ? w - x1 : x1, dy1 = turned ? h - y1 : y1;
        for (int i = 0; i < 2; ++i) // one after the other, so that whole texels are not copied
            glBlitFramebuffer(x0, y0, x1, y1, dx0, dy0, dx1, dy1, static_cast<GLbitfield>(i ? GL_DEPTH_BUFFER_BIT : GL_STENCIL_BUFFER_BIT), GL_NEAREST);
    }
    // The whole read framebuffer, want(x, y)
    template <class F> void holds(const char* what, GLint k, F&& want) {
        int bad = 0;
        glReadPixels(0, 0, w, h, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, px);
        for (GLint y = 0; y < h; ++y)
            for (GLint x = 0; x < w; ++x) {
                const GLuint p = px[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)], v = static_cast<GLuint>(want(x, y));
                if (((p & 255) != v || (p >> 8) + 2 - (v << 16) > 4) && ++bad <= 4) printf("  %s, layer %d: pixel %d, %d: depth %x, stencil %u, not %u\n", what, k, x, y, p >> 8, p & 255, v);
            }
        if (bad) printf("  %s, layer %d: %d pixels differ\n", what, k, bad), g_ok = false;
    }
    // Layer or sample k of texture i as shaders see it, at both ends and in the middle
    template <class F> void looks(const char* what, GLint i, GLint k, F&& want) {
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(old)), glBindTexture(target, t[i]);
        const GLint nx = w < kN ? w : kN, ny = h < kN ? h : kN;
        glViewport(0, 0, nx, ny);
        for (int a = 0; a < 2; ++a) {
            if (!show[a]) continue;
            if (show[1]) glTexParameteri(target, GL_DEPTH_STENCIL_TEXTURE_MODE, a ? GL_STENCIL_INDEX : GL_DEPTH_COMPONENT);
            glUseProgram(show[a]);
            for (GLint e = 0; e < 3 && g_ok; ++e) {
                const GLint x0 = (w - nx) * e / 2, y0 = (h - ny) * e / 2;
                glUniform3i(glGetUniformLocation(show[a], "at"), x0, y0, k), clear(), draw(), read();
                for (GLint y = 0; y < ny; ++y)
                    for (GLint x = 0; x < nx && g_ok; ++x) expect(x, y, static_cast<float>(want(x0 + x, y0 + y)) / 256, 0, 0, 1e-4f);
                if (!g_ok) printf("  %s: %s at %d, %d, layer or sample %d\n", what, a ? "stencil" : "depth", x0, y0, k);
            }
        }
    }

    GLint  w, h, samples, old = 0;
    GLenum target;
    GLuint t[3] = {}, f[2] = {}, flat = 0, show[2] = {}, *px = nullptr;
    bool   ok = false;
};

// The texels of all samples, side by side, are 16400 wide
void wide_samples(GLint w, GLint samples) {
    constexpr GLint kH = 64, kStrip = 64; // one begins at the limit
    WideZs z(w, kH, 1, samples);
    if (!z.ok) return;
    const GLint x1 = w / 2 - 10, x2 = w - 20;
    z.bind(0, 0, 0, 0);
    for (GLint x = 0; x < w; x += kStrip) z.fill(x, 0, kStrip, kH, 1 + x / kStrip, false);
    z.fill(x1, kH / 2, w - x1, 9, 150, true), z.fill(x2, 3, w - x2, 9, 151, true);
    auto drawn = [&](GLint x, GLint y) { return x >= x1 && y >= kH / 2 && y < kH / 2 + 9 ? 150 : x >= x2 && y >= 3 && y < 12 ? 151 : 1 + x / kStrip; };
    z.bind(2, 0, 0, 0), z.blit(0, 0, w, kH), z.bind(2, 0, 2, 0), z.holds("resolve", 0, drawn);

    z.bind(0, 0, 0, 0), glEnable(GL_SAMPLE_MASK);
    for (GLint i = 0; i < z.samples; ++i) glSampleMaski(0, 1u << i), z.fill(x1, 20, w - x1, 7, 200 + i, true);
    glSampleMaski(0, ~0u), glDisable(GL_SAMPLE_MASK);
    z.bind(1, 0, 0, 0), z.blit(0, 0, w, kH);
    auto sample = [&](GLint i, GLint x, GLint y) { return x >= x1 && y >= 20 && y < 27 ? 200 + i : drawn(x, y); };
    for (GLint i = 0; i < z.samples; ++i) z.looks("copy of samples", 1, i, [&](GLint x, GLint y) { return sample(i, x, y); });

    const GLint px = w / 2 - 5, py = 5, ph = kH - 2 * py; // a part up to the last but one column
    z.bind(0, 0, 1, 0), z.fill(0, 0, w, kH, 99, false), z.blit(px, py, w - 1, py + ph);
    for (GLint i = 0; i < z.samples; ++i)
        z.looks("copy of a part", 0, i, [&](GLint x, GLint y) { return x >= px && x < w - 1 && y >= py && y < py + ph ? sample(i, x, y) : 99; });
}
void wide_samples_4() { wide_samples(8200, 4); }
void wide_samples_8() { wide_samples(4100, 8); }

// Stencil in W tiles is copied as a surface of twice the width and half the height, with all layers below each other
void wide_layers(GLint w, GLint h, GLint layers) {
    const GLint kX = w > 64 ? 64 : 16, kY = 128;
    WideZs z(w, h, layers, 0);
    if (!z.ok) return;
    const GLint last = layers - 1;
    bool turned = false;
    auto filled = [&](GLint k, GLint x, GLint y) { return 1 + (x / kX + y / kY + k * 10) % 250; };
    auto first = [&](GLint k, GLint x, GLint y) { return k == last && x >= w / 2 && y >= h / 2 ? 251 : filled(k, x, y); };
    auto want = [&](GLint k, GLint x, GLint y) { return turned && k == last - 1 ? first(last, w - 1 - x, h - 1 - y) : first(k, x, y); };
    auto same_layers = [&](const char* what) {
        for (GLint k = 0; k < layers && g_ok; ++k) {
            auto at = [&](GLint x, GLint y) { return want(k, x, y); };
            z.looks(what, 0, k, at), z.bind(1, 0, 0, k), z.holds(what, k, at);
        }
    };
    for (GLint k = 0; k < layers; ++k)
        if (k % 2) { // uploads and clears in turn
            for (size_t i = 0; i < z.size(); ++i) {
                const GLuint v = static_cast<GLuint>(filled(k, static_cast<GLint>(i) % w, static_cast<GLint>(i) / w));
                z.px[i] = ((v << 16) - (v > 128)) << 8 | v;
            }
            glBindTexture(z.target, z.t[0]);
            glTexSubImage3D(z.target, 0, 0, 0, k, w, h, 1, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, z.px);
        } else {
            z.bind(0, k, 1, 0);
            for (GLint y = 0; y < h; y += kY)
                for (GLint x = 0; x < w; x += kX) z.fill(x, y, kX, kY, filled(k, x, y), false);
        }
    z.bind(0, last, 1, 0), z.fill(w / 2, h / 2, w, h, 251, true);
    same_layers("clears, uploads and a draw");
    z.bind(1, 0, 0, last), z.blit(0, 0, w, h), z.bind(0, 0, 1, 0), z.holds("copy from the last layer", 0, [&](GLint x, GLint y) { return first(last, x, y); });
    z.bind(0, last - 1, 1, 0), z.blit(0, 0, w, h, true), turned = true;
    same_layers("a turned copy to the last layer but one");
}
void wide_stencil() { wide_layers(16384, 16, 2); }
void tall_stencil() { wide_layers(64, 1024, 24); } // the rows count, not the width

// ---- Refusal ----

struct Text {
    Text() = default;
    ~Text() { free(s); }
    Text(const Text&) = delete;
    Text& operator=(const Text&) = delete;
    void add(const char* fmt, GLuint v = 0) { // up to three uses of v
        const int k = snprintf(nullptr, 0, fmt, v, v, v);
        char* to = static_cast<char*>(realloc(s, n + static_cast<size_t>(k) + 1));
        if (!to) return static_cast<void>(g_ok = false);
        s = to, snprintf(s + n, static_cast<size_t>(k) + 1, fmt, v, v, v), n += static_cast<size_t>(k);
    }
    char*  s = nullptr;
    size_t n = 0;
};

// Whether a program builds; vs, fs or cs may be null
bool builds(const char* vs, const char* fs, const char* cs, const char* head = kHead) {
    const GLuint p = glCreateProgram();
    const char* src[3] = {vs, fs, cs};
    static const GLenum kStage[3] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER, GL_COMPUTE_SHADER};
    GLint ok = 1;
    for (int i = 0; i < 3 && ok; ++i) {
        if (!src[i]) continue;
        const GLuint s = glCreateShader(kStage[i]);
        const GLchar* text[2] = {head, src[i]};
        glShaderSource(s, 2, text, nullptr), glCompileShader(s), glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        glAttachShader(p, s), glDeleteShader(s);
    }
    if (ok) glLinkProgram(p), glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { // must not be usable, and drawing after the refusal must not do harm
        raises(GL_NO_ERROR, "refused program"), glUseProgram(p), raises(GL_INVALID_OPERATION, "use of a program that is not linked");
    }
    glUseProgram(0), glDeleteProgram(p);
    return ok;
}

// int() and uint() round toward zero, saturate and make 0 of NaN (gpu/core/shader/ir.h), in both stages
void conversions() {
    static const struct { GLuint bits; GLint i; GLuint u; } kValue[16] = {
        {0x7fc00000u, 0, 0}, {0xffc00000u, 0, 0}, {0x7f800000u, 0x7fffffff, ~0u}, {0xff800000u, -0x7fffffff - 1, 0},
        {0x4f000000u, 0x7fffffff, 0x80000000u}, {0xcf000000u, -0x7fffffff - 1, 0}, {0x4f800000u, 0x7fffffff, ~0u},
        {0x4f7fffffu, 0x7fffffff, 0xffffff00u}, {0x4effffffu, 0x7fffff80, 0x7fffff80u}, {0x60ad78ecu, 0x7fffffff, ~0u},
        {0xe0ad78ecu, -0x7fffffff - 1, 0}, {0xbf7d70a4u, 0, 0},
        {0xc0200000u, -2, 0}, {0x4b000001u, 8388609, 8388609}, {0x80000001u, 0, 0}, {0x47800040u, 65536, 65536}};
    GLfloat v[16];
    GLint i[16];
    GLuint u[16];
    for (int k = 0; k < 16; ++k) memcpy(&v[k], &kValue[k].bits, 4), i[k] = kValue[k].i, u[k] = kValue[k].u;
    const char* const head = "#version 330\nuniform float v[16]; uniform int i[16]; uniform uint u[16];\n"
                             "ivec2 same(int k) { return ivec2(int(v[k]) == i[k], uint(v[k]) == u[k]); }\n";
    const GLuint p = glCreateProgram();
    attach(p, GL_VERTEX_SHADER, "flat out ivec2 vs;\n"
                                "void main() { vs = ivec2(0); for (int k = 0; k < 16; ++k) vs += same(k) << k;\n"
                                "  gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1, 0.5, 1); }", head);
    attach(p, GL_FRAGMENT_SHADER, "flat in ivec2 vs; out vec4 o;\n"
                                  "void main() { int k = int(gl_FragCoord.x) & 15; o = vec4(same(k), vs >> k & 1); }", head);
    glUseProgram(link(p));
    glUniform1fv(glGetUniformLocation(p, "v"), 16, v), glUniform1iv(glGetUniformLocation(p, "i"), 16, i);
    glUniform1uiv(glGetUniformLocation(p, "u"), 16, u);
    draw(), read();
    for (int k = 0; k < 16; ++k) {
        const GLfloat* r = g_px[0][k];
        if (r[0] == 1 && r[1] == 1 && r[2] == 1 && r[3] == 1) continue;
        printf("  %x: fragment int %d uint %d, vertex int %d uint %d\n", kValue[k].bits, r[0] == 1, r[1] == 1,
               r[2] == 1, r[3] == 1);
        g_ok = false;
    }
    glDeleteProgram(p);
}

// Draws add to what the ones before them wrote to the same level and layer, also after a clear and beside other levels
void texture_barrier() {
    constexpr GLsizei kSize = 256; // enough for tiles
    static const struct { GLenum target; GLsizei levels, layers; bool depth; } kCase[] = {
        {GL_TEXTURE_2D, 1, 1, false}, {GL_TEXTURE_2D, 3, 1, false}, {GL_TEXTURE_2D_ARRAY, 1, 3, false},
        {GL_TEXTURE_2D, 1, 1, true}, {GL_TEXTURE_2D, 3, 1, true}, {GL_TEXTURE_2D_ARRAY, 1, 3, true}};
    static GLfloat out[kSize][kSize];
    GLuint fb;
    glGenFramebuffers(1, &fb);
    for (const auto& c : kCase) {
        const bool array = c.target == GL_TEXTURE_2D_ARRAY;
        GLuint t;
        glGenTextures(1, &t), glBindTexture(c.target, t), nearest(c.target);
        if (array) glTexStorage3D(c.target, c.levels, c.depth ? GL_DEPTH_COMPONENT32F : GL_R32F, kSize, kSize, c.layers);
        else glTexStorage2D(c.target, c.levels, c.depth ? GL_DEPTH_COMPONENT32F : GL_R32F, kSize, kSize);
        glBindFramebuffer(GL_FRAMEBUFFER, fb), glViewport(0, 0, kSize, kSize);
        const GLenum at = c.depth ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0;
        if (array) glFramebufferTextureLayer(GL_FRAMEBUFFER, at, t, 0, c.layers - 1);
        else glFramebufferTexture2D(GL_FRAMEBUFFER, at, c.target, t, 0);
        glDrawBuffer(c.depth ? GL_NONE : GL_COLOR_ATTACHMENT0), glReadBuffer(c.depth ? GL_NONE : GL_COLOR_ATTACHMENT0);
        glClearDepth(0.125), glClearColor(0.125f, 0, 0, 0), glClear(c.depth ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT);
        glClearDepth(1);
        char fs[512];
        snprintf(fs, sizeof fs, "#version 330\nuniform %s t; %svoid main() { ivec2 c = ivec2(gl_FragCoord.xy);\n"
                                "  %s = texelFetch(t, %s, 0).x + (c.x + c.y) %% 2 * 0.125 + 0.0625; }",
                 array ? "sampler2DArray" : "sampler2D", c.depth ? "" : "out float o; ", c.depth ? "gl_FragDepth" : "o",
                 array ? "ivec3(c, 2)" : "c");
        const GLuint p = program(kVs, fs);
        glUseProgram(p), glDepthFunc(GL_ALWAYS);
        if (c.depth) glEnable(GL_DEPTH_TEST);
        for (int k = 0; k < 4; ++k) draw(), glTextureBarrier();
        glDisable(GL_DEPTH_TEST);
        glReadPixels(0, 0, kSize, kSize, c.depth ? GL_DEPTH_COMPONENT : GL_RED, GL_FLOAT, out);
        int bad = 0;
        for (int y = 0; y < kSize; ++y)
            for (int x = 0; x < kSize; ++x) bad += out[y][x] != 0.375f + static_cast<float>((x + y) % 2) * 0.5f;
        if (bad) {
            printf("  %s of %d levels, %d layers: %d pixels, the first is %d/10000\n", c.depth ? "depth" : "colour",
                   c.levels, c.layers, bad, static_cast<int>(out[0][0] * 10000));
            g_ok = false;
        }
        glDeleteProgram(p), glDeleteTextures(1, &t);
    }
    glDeleteFramebuffers(1, &fb);
}

// The product of the coordinates grows by y along the pixel's own row and by x along its column
void fine_derivatives() {
    const GLuint p = program(kVs, "#version 330\n#extension GL_ARB_derivative_control : enable\nout vec4 o;\n"
                                  "void main() { vec2 c = floor(gl_FragCoord.xy); float f = c.x * c.y;\n"
                                  "  o = vec4(dFdxFine(f), dFdyFine(f), fwidthFine(f), 1); }");
    glUseProgram(p), draw(), read();
    for (int y = 0; y < kN; ++y)
        for (int x = 0; x < kN; ++x) expect(x, y, static_cast<float>(y), static_cast<float>(x), static_cast<float>(x + y), 0);
    glDeleteProgram(p);
}

// A point lights one pixel, the others of its quad only serve the derivatives
void helper_invocations() {
    const GLuint p = program("#version 330\nvoid main() { ivec2 c = ivec2(gl_VertexID % 8, gl_VertexID / 8) * 3;\n"
                             "  gl_Position = vec4((vec2(c) + 0.5) / 16 - 1, 0, 1); }",
                             "#version 330\n#extension GL_ARB_ES3_1_compatibility : enable\nout vec4 o;\n"
                             "void main() { float h = gl_HelperInvocation ? 1.0 : 0.25;\n"
                             "  o = vec4(h, abs(dFdx(h)), abs(dFdy(h)), 1); }");
    clear(), glPointSize(1), glUseProgram(p), glDrawArrays(GL_POINTS, 0, 64), read();
    for (int y = 0; y < 24; ++y)
        for (int x = 0; x < 24; ++x)
            if (x % 3 || y % 3) expect(x, y, 0, 0, 0, 0);
            else expect(x, y, 0.25f, 0.75f, 0.75f, 0);
    glDeleteProgram(p);
}

// Groups are up to the driver: what holds for any of them, for conditions that all, some and no invocations meet
void votes() {
    const char* const head = "#version 330\n#extension GL_ARB_shader_group_vote : enable\n"
                             "float vote(bool b) { bool any = anyInvocationARB(b), all = allInvocationsARB(b);\n"
                             "  bool eq = allInvocationsEqualARB(b);\n"
                             "  return float((any || !b) && (b || !all) && (any || !all) && eq == (any == all)); }\n";
    const GLuint p = glCreateProgram();
    attach(p, GL_VERTEX_SHADER, "flat out float v;\n"
                                "void main() { v = vote(gl_VertexID == 1) * vote(gl_VertexID % 2 == 0) * vote(gl_VertexID < 3);\n"
                                "  v *= float(anyInvocationARB(gl_VertexID < 3));\n"
                                "  gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1, 0.5, 1); }", head);
    attach(p, GL_FRAGMENT_SHADER, "flat in float v; out vec4 o; void main() { ivec2 c = ivec2(gl_FragCoord.xy);\n"
                                  "  float r = vote(c.x % 3 == 0) * vote(c.y > 15);\n"
                                  "  if ((c.x & 1) == 0) r *= vote(c.x % 4 == 0);\n"
                                  "  else r *= vote(c.y % 5 < 2) * float(!anyInvocationARB((c.x & 1) == 0));\n"
                                  "  bool ends = allInvocationsARB(c.x >= 0) && !anyInvocationARB(c.x < 0);\n"
                                  "  o = vec4(r, v, float(ends), 1); }", head);
    glUseProgram(link(p)), draw(), read();
    for (int y = 0; y < kN; ++y)
        for (int x = 0; x < kN; ++x) expect(x, y, 1, 1, 1, 0);
    glDeleteProgram(p);
}

// The same for work items: work group 0 sets no condition, 1 sets all, the others some; also after a barrier and a return
void compute_votes() {
    const GLuint p = compute(
        "#extension GL_ARB_shader_group_vote : enable\nlayout(local_size_x = 13, local_size_y = 5) in;\n"
        "layout(std430, binding = 0) writeonly buffer B { uint o[]; };\n"
        "bool vote(bool b) { bool any = anyInvocationARB(b), all = allInvocationsARB(b);\n"
        "  return (any || !b) && (b || !all) && (any || !all) && allInvocationsEqualARB(b) == (any == all); }\n"
        "void main() { uint i = gl_LocalInvocationIndex, g = gl_WorkGroupID.x, r = 0u, n = 0u;\n"
        "  bool b = g > 0u && i % max(g, 1u) == 0u;\n"
        "  if (vote(b) && (g > 0u || !anyInvocationARB(b)) && (g != 1u || allInvocationsARB(b))) r |= 1u;\n"
        "  if ((i & 1u) == 0u) { if (vote(i % 4u == 0u) && allInvocationsARB((i & 1u) == 0u)) r |= 2u; }\n"
        "  else if (vote(i % 5u < 2u) && !anyInvocationARB((i & 1u) == 0u)) r |= 2u;\n"
        "  do ++n; while (!anyInvocationARB(n > i % 7u));\n  if (n <= i % 7u + 1u) r |= 4u;\n"
        "  barrier();\n  if (vote(i < g * 4u)) r |= 8u;\n  o[g * 65u + i] = r;\n"
        "  if (b) return;\n  if (!anyInvocationARB(b) && vote(i % 3u == 0u)) o[g * 65u + i] = r | 16u;\n}");
    constexpr GLuint kGroups = 20;
    Words want(kGroups * 65);
    for (GLuint g = 0; g < kGroups; ++g)
        for (GLuint i = 0; i < 65; ++i) want[g * 65 + i] = g && i % g == 0 ? 15 : 31;
    Buffer b(want.n);
    b.bind(0), dispatch(p, kGroups), holds("word", b, want);
    glDeleteProgram(p);

    // A 4.6 context must also accept the core names without an extension directive.
    if (limit(GL_MAJOR_VERSION) * 10 + limit(GL_MINOR_VERSION) >= 46) {
        GLuint core = glCreateProgram();
        attach(core, GL_COMPUTE_SHADER,
               "layout(local_size_x = 4) in;\n"
               "layout(std430, binding = 0) buffer B { uint result; };\n"
               "void main() { bool first = gl_LocalInvocationIndex == 0u;\n"
               "  bool ok = anyInvocation(first) && !allInvocations(first) && !allInvocationsEqual(first);\n"
               "  if (first) result = ok ? 460u : 0u; }", "#version 460 core\n");
        core = link(core);
        const GLuint expected = 460;
        b.bind(0), dispatch(core, 1), holds("GLSL 4.60 group vote", b, &expected, 1);
        glDeleteProgram(core);
    }
}

// Texels of floats change places with values of two draws, then the same texture is sampled
void float_exchange() {
    GLuint t;
    static GLfloat in[kN][kN];
    for (int y = 0; y < kN; ++y)
        for (int x = 0; x < kN; ++x) in[y][x] = static_cast<float>(x - y) * 0.75f;
    glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), glTexStorage2D(GL_TEXTURE_2D, 1, GL_R32F, kN, kN);
    nearest(GL_TEXTURE_2D), glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kN, kN, GL_RED, GL_FLOAT, in);
    glBindImageTexture(0, t, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32F);
    const GLuint swap = program(kVs, "#version 330\n#extension GL_ARB_shader_image_load_store : enable\n"
                                     "#extension GL_ARB_ES3_1_compatibility : enable\n"
                                     "layout(r32f) coherent uniform image2D im; out vec4 o;\n"
                                     "void main() { ivec2 c = ivec2(gl_FragCoord.xy); float n = -2.5 * c.x - 100 * c.y;\n"
                                     "  float a = imageAtomicExchange(im, c, n), b = imageAtomicExchange(im, c, n - 0.125);\n"
                                     "  o = vec4(a, b - n, imageLoad(im, c).x - n, 1); }");
    const GLuint look = program(kVs, "#version 330\nuniform sampler2D t; out vec4 o;\n"
                                     "void main() { ivec2 c = ivec2(gl_FragCoord.xy);\n"
                                     "  o = vec4(texture(t, gl_FragCoord.xy / 32).x, texelFetch(t, c, 0).x, 0, 1); }");
    glUseProgram(swap), draw(), glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT), read();
    for (int y = 0; y < kN; ++y)
        for (int x = 0; x < kN; ++x) expect(x, y, in[y][x], 0, -0.125f, 0);
    glUseProgram(look), draw(), read();
    for (int y = 0; y < kN; ++y)
        for (int x = 0; x < kN; ++x) {
            const float n = -2.5f * static_cast<float>(x) - 100.0f * static_cast<float>(y) - 0.125f;
            expect(x, y, n, n, 0, 0);
        }
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32F);
    glDeleteProgram(swap), glDeleteProgram(look), glDeleteTextures(1, &t);
}

// Doubles in storage buffers and uniforms. The factors have 26 bits, so squares and products are exact
void compute_doubles() {
    constexpr GLuint kItems = 64, kRes = 12;
    const GLuint p = compute(
        "#extension GL_ARB_gpu_shader_fp64 : enable\nlayout(local_size_x = 8) in;\nuniform dvec2 k;\n"
        "layout(std430, binding = 0) readonly buffer A { dvec2 v[]; };\nlayout(std430, binding = 1) writeonly buffer B { double o[]; };\n"
        "void main() { uint n = gl_GlobalInvocationID.x * 12u; double a = v[gl_GlobalInvocationID.x].x, b = v[gl_GlobalInvocationID.x].y;\n"
        "  o[n] = a + b; o[n + 1u] = a - b; o[n + 2u] = a * b; o[n + 3u] = a / b; o[n + 4u] = 1.0LF / b; o[n + 5u] = sqrt(a * a);\n"
        "  o[n + 6u] = inversesqrt(b * b); o[n + 7u] = min(a, b); o[n + 8u] = floor(a); o[n + 9u] = double(float(a));\n"
        "  o[n + 10u] = dot(dvec2(a, b), k); o[n + 11u] = (dmat2(a, 0.0LF, 0.0LF, b) * k).y;\n}");
    static const GLdouble kK[2] = {3, 0.5};
    static constexpr int64_t kUlps[kRes] = {0, 0, 0, 3, 3, 3, 3, 0, 0, 0, 0, 0};
    Words in(kItems * 4), got(kItems * kRes * 2);
    static GLdouble a[kItems], b[kItems];
    GLuint seed = 1;
    const auto factor = [&] {
        const GLuint m = (seed = seed * 1664525u + 1013904223u) >> 6 | 1u << 25; // an odd last bit in half of them
        return static_cast<double>(m) * (seed & 32 ? -0x1p-20 : 0x1p-24);
    };
    for (GLuint i = 0; i < kItems && in.n; ++i) a[i] = factor(), b[i] = factor(), memcpy(&in[i * 4], &a[i], 8), memcpy(&in[i * 4 + 2], &b[i], 8);
    Buffer src(in), dst(kItems * kRes * 2);
    src.bind(0), dst.bind(1), glUseProgram(p), glUniform2dv(glGetUniformLocation(p, "k"), 1, kK), dispatch(p, kItems / 8);
    glBindBuffer(GL_COPY_READ_BUFFER, dst.id), glGetBufferSubData(GL_COPY_READ_BUFFER, 0, static_cast<GLsizeiptr>(got.n * 4), got.w);
    int bad = 0;
    for (GLuint i = 0; i < kItems && got.n; ++i) {
        const double x = a[i], y = b[i], whole = static_cast<double>(static_cast<int64_t>(x));
        const double want[kRes] = {x + y, x - y, x * y, x / y, 1 / y, __builtin_fabs(x), 1 / __builtin_fabs(y), x < y ? x : y, whole > x ? whole - 1 : whole,
                                   static_cast<double>(static_cast<float>(x)), x * 3 + y * 0.5, y * 0.5};
        for (GLuint k = 0; k < kRes; ++k) {
            int64_t g, w;
            memcpy(&g, &got[(i * kRes + k) * 2], 8), memcpy(&w, &want[k], 8);
            if ((g > w ? g - w : w - g) > kUlps[k] && bad++ < 8) printf("  item %u, result %u: %08x %08x, not %08x %08x\n", i, k, static_cast<GLuint>(g >> 32), static_cast<GLuint>(g), static_cast<GLuint>(w >> 32), static_cast<GLuint>(w));
        }
    }
    that(!bad, "doubles differ");
    glDeleteProgram(p);
}

// Doubles as attributes, uniforms and varyings: one in a 2^-40 more than a float holds
void attrib_doubles() {
    const char* const head = "#version 150\n#extension GL_ARB_gpu_shader_fp64 : enable\n#extension GL_ARB_vertex_attrib_64bit : enable\n"
                             "#extension GL_ARB_explicit_attrib_location : enable\n";
    const GLuint p = glCreateProgram();
    attach(p, GL_VERTEX_SHADER, "layout(location = 0) in vec2 pos; layout(location = 1) in dvec3 a; uniform dvec3 k; flat out dvec3 v;\n"
                                "void main() { v = a * k; gl_Position = vec4(pos, 0.5, 1); }", head);
    attach(p, GL_FRAGMENT_SHADER, "flat in dvec3 v; uniform dvec3 want; out vec4 o;\nvoid main() { o = vec4(equal(v, want), 1); }", head);
    struct Vertex {
        GLfloat  pos[2];
        GLdouble a[3];
    };
    static const GLdouble kA[3] = {1 + 0x1p-40, -3, 1e300}, kK[3] = {3, 0x1p-60, 1e-300}, kWant[3] = {kA[0] * 3, kA[1] * 0x1p-60, kA[2] * 1e-300};
    Vertex v[3];
    for (int i = 0; i < 3; ++i) v[i] = {{i == 1 ? 3.0f : -1.0f, i == 2 ? 3.0f : -1.0f}, {kA[0], kA[1], kA[2]}};
    GLuint b;
    glGenBuffers(1, &b), glBindBuffer(GL_ARRAY_BUFFER, b), glBufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_STATIC_DRAW);
    glUseProgram(link(p)), glUniform3dv(glGetUniformLocation(p, "k"), 1, kK), glUniform3dv(glGetUniformLocation(p, "want"), 1, kWant);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), nullptr), glEnableVertexAttribArray(0);
    glVertexAttribLPointer(1, 3, GL_DOUBLE, sizeof(Vertex), reinterpret_cast<const void*>(offsetof(Vertex, a))), glEnableVertexAttribArray(1);
    clear(), draw(), read();
    for (int y = 0; y < kN; ++y)
        for (int x = 0; x < kN; ++x) expect(x, y, 1, 1, 1);
    glDisableVertexAttribArray(0), glDisableVertexAttribArray(1), glBindBuffer(GL_ARRAY_BUFFER, 0), glDeleteBuffers(1, &b);
    glDeleteProgram(p);
}

void refusal() {
    const char* const kPlainFs = "out vec4 o; void main() { o = vec4(1); }";
    static const struct { const char *ext, *use; } kExt[] = {
        {"GL_ARB_shader_storage_buffer_object", "layout(std430) buffer B { uint n; }; out vec4 o; void main() { n = 1u; o = vec4(1); }"},
        {"GL_ARB_shader_atomic_counters", "layout(binding = 0) uniform atomic_uint n; out vec4 o; void main() { o = vec4(atomicCounterIncrement(n)); }"},
        {"GL_ARB_shader_image_load_store", "layout(r32ui) uniform uimage2D im; out vec4 o; void main() { imageStore(im, ivec2(0), uvec4(1)); o = vec4(1); }"}};
    for (const auto& e : kExt) {
        Text head;
        head.add("#version 150\n"), head.add("#extension "), head.add(e.ext), head.add(" : require\n");
        const bool offered = has(e.ext);
        if (builds(nullptr, e.use, nullptr, head.s) != offered) printf("  %s is %soffered, its shader %s\n", e.ext, offered ? "" : "not ", offered ? "is refused" : "builds"), g_ok = false;
    }
    const bool cs = has("GL_ARB_compute_shader"), ssbo = has("GL_ARB_shader_storage_buffer_object"), images = has("GL_ARB_shader_image_load_store"), counters = has("GL_ARB_shader_atomic_counters");
    if (!cs) {
        that(!glCreateShader(GL_COMPUTE_SHADER), "compute shader object created"), raises(GL_INVALID_ENUM, "glCreateShader(GL_COMPUTE_SHADER)");
        glDispatchCompute(1, 1, 1), raises(GL_INVALID_OPERATION, "glDispatchCompute");
    }
    // One more than the limit of a stage fails to build, also where the limit is 0
    static const GLenum kLimit[3][3] = {{GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS, GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS},
                                        {GL_MAX_VERTEX_IMAGE_UNIFORMS, GL_MAX_FRAGMENT_IMAGE_UNIFORMS, GL_MAX_COMPUTE_IMAGE_UNIFORMS},
                                        {GL_MAX_VERTEX_ATOMIC_COUNTER_BUFFERS, GL_MAX_FRAGMENT_ATOMIC_COUNTER_BUFFERS, GL_MAX_COMPUTE_ATOMIC_COUNTER_BUFFERS}};
    static const char* const kWhat[3] = {"storage blocks", "images", "counter buffers"};
    static const char* const kStageName[3] = {"vertex", "fragment", "compute"};
    for (int what = 0; what < 3; ++what)
        for (int stage = 0; stage < 3; ++stage) {
            if (!(what == 0 ? ssbo : what == 1 ? images : counters) || (stage == 2 && !cs)) continue;
            const GLint max = limit(kLimit[what][stage]);
            for (GLint n = max ? max : 1; n <= max + 1; ++n) {
                Text t;
                if (stage == 1) t.add("out vec4 o;\n");
                if (stage == 2) t.add("layout(local_size_x = 1) in;\n");
                for (GLuint i = 0; i < static_cast<GLuint>(n); ++i)
                    t.add(what == 0 ? "layout(std430, binding = 0) buffer B%u { uint v%u; };\n" : what == 1 ? "layout(r32ui, binding = 0) writeonly uniform uimage2D v%u;\n" : "layout(binding = %u) uniform atomic_uint v%u;\n", i);
                t.add("void main() {\n");
                for (GLuint i = 0; i < static_cast<GLuint>(n); ++i) t.add(what == 0 ? " v%u += 1u;" : what == 1 ? " imageStore(v%u, ivec2(0), uvec4(1));" : " atomicCounterIncrement(v%u);", i);
                t.add(stage == 0 ? " gl_Position = vec4(0);\n}" : stage == 1 ? " o = vec4(1);\n}" : "\n}");
                const bool ok = stage == 0 ? builds(t.s, kPlainFs, nullptr) : stage == 1 ? builds(kStrip, t.s, nullptr) : builds(nullptr, nullptr, t.s);
                if (ok != (n <= max)) printf("  %s shader with %d %s, limit %d: %s\n", kStageName[stage], n, kWhat[what], max, ok ? "builds" : "refused"), g_ok = false;
            }
        }
    glUseProgram(0);
    if (cs) {
        GLint most = 0;
        glGetIntegerIndexedvEXT(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 1, &most);
        that(most >= 65535 && limit(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS) >= 1024 && limit(GL_MAX_COMPUTE_SHARED_MEMORY_SIZE) >= 32768, "compute limits below the minimum");
        glDispatchCompute(1, 1, 1), raises(GL_INVALID_OPERATION, "dispatch without a program");
        const GLuint p = compute("layout(local_size_x = 1) in;\nvoid main() {}");
        glUseProgram(p), glDispatchCompute(1, static_cast<GLuint>(most) + 1, 1), raises(GL_INVALID_VALUE, "dispatch of too many groups");
        glDispatchComputeIndirect(0), raises(GL_INVALID_OPERATION, "indirect dispatch without a buffer");
        Buffer b(4);
        glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, b.id), glDispatchComputeIndirect(2), raises(GL_INVALID_VALUE, "indirect dispatch at offset 2");
        glDispatchComputeIndirect(8), raises(GL_INVALID_OPERATION, "indirect dispatch across the end of the buffer");
        glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, 0);
        glUseProgram(0), glDeleteProgram(p);
        GLint size = 0;
        glGetIntegerIndexedvEXT(GL_MAX_COMPUTE_WORK_GROUP_SIZE, 0, &size);
        Text t;
        t.add("layout(local_size_x = %u) in;\nvoid main() {}", static_cast<GLuint>(size) + 1);
        that(!builds(nullptr, nullptr, t.s), "work group above the limit builds");
    }
    if (ssbo && limit(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT) > 1) {
        Buffer b(1024);
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, b.id, 1, 16), raises(GL_INVALID_VALUE, "storage buffer at offset 1");
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(limit(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS)), b.id), raises(GL_INVALID_VALUE, "storage buffer binding above the limit");
    }
    if (images) {
        glBindImageTexture(static_cast<GLuint>(limit(GL_MAX_IMAGE_UNITS)), 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8), raises(GL_INVALID_VALUE, "image unit above the limit");
        glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGB8), raises(GL_INVALID_VALUE, "image unit of a format that has no layout qualifier");
        glMemoryBarrier(1u << 30), raises(GL_INVALID_VALUE, "unknown barrier");
    }
    // Drawing still works
    const GLuint p = pipeline(nullptr, kPlainFs);
    glUseProgram(p), clear(), draw(), read(), expect(9, 9, 1, 1, 1);
    glDeleteProgram(p);
}

// ---- SPIR-V ----

template <size_t N, size_t M = 1> void attach_module(GLuint p, GLenum stage, const uint32_t (&words)[N], const GLuint (&id)[M], const GLuint (&value)[M]) {
    const GLuint s = glCreateShader(stage);
    GLint ok = 0;
    char log[512] = "";
    glShaderBinary(1, &s, GL_SHADER_BINARY_FORMAT_SPIR_V, words, sizeof words);
    glSpecializeShader(s, "main", id[0] == kAny ? 0 : M, id, value), glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) glGetShaderInfoLog(s, sizeof log, nullptr, log), printf("  module: %s\n", log), g_ok = false;
    glAttachShader(p, s), glDeleteShader(s);
}

// Uniforms by location, blocks and samplers by binding, captures by offset; then the same program from its binary
void spirv_draw() {
    GLuint p = glCreateProgram(), t[2], q;
    attach_module(p, GL_VERTEX_SHADER, kSpv_plain_vert, {kAny}, {0}), attach_module(p, GL_FRAGMENT_SHADER, kSpv_bands_frag, {5}, {1});
    link(p);
    static const GLfloat kPos[] = {-1, -1, 3, -1, -1, 3}, kTexel[2][4] = {{9, 9, 9, 9}, {0.5f, 1, 0.25f, 1}}, kF[] = {9, 0.75f};
    Words u(36), want(15);
    for (int i = 0; i < 2; ++i) u[5 * i] = u[3 + 4 * i] = bits(0.5f);
    u[11] = bits(0.25f), u[32] = bits(0.5f);
    for (int i = 0; i < 3; ++i) {
        GLuint* w = want.w + 5 * i;
        w[0] = bits(i == 1 ? 2 : 0), w[1] = bits(i == 2 ? 2 : 0), w[2] = bits(0.25f), w[3] = bits(0.5f), w[4] = static_cast<GLuint>(i);
    }
    Buffer ub(u), vb(6, kPos);
    ub.bind(3, GL_UNIFORM_BUFFER);
    glBindBuffer(GL_ARRAY_BUFFER, vb.id), glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr), glEnableVertexAttribArray(0);
    glGenTextures(2, t);
    for (GLuint i = 0; i < 2; ++i)
        glActiveTexture(GL_TEXTURE5 + i), glBindTexture(GL_TEXTURE_2D, t[i]), glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 1, 0, GL_RGBA, GL_FLOAT, kTexel[i]), nearest(GL_TEXTURE_2D);
    for (int pass = 0; pass < 2; ++pass) {
        Buffer cap(15);
        cap.bind(0, GL_TRANSFORM_FEEDBACK_BUFFER);
        glUseProgram(p), glUniform4f(2, 9, 0.5f, 9, 9), glUniform1fv(3, 2, kF), clear();
        glBeginTransformFeedback(GL_TRIANGLES), draw(), glEndTransformFeedback(), read();
        holds("captured word", cap, want);
        for (int x = 1; x < kN; x += 5) {
            const float f = (static_cast<float>(x) + 0.5f) / kN;
            expect(x, 1, f, 1.5f / kN, 0.25f), expect(x, 6, f, 6.5f / kN, 0.25f);
            expect(x, 12, 0.25f, 0.5f, 0.125f), expect(x, 20, 0.75f, 0.5f, 0.25f), expect(x, 28, 0, 0.5f, 0.25f);
        }
        if (pass || !has("GL_ARB_get_program_binary")) break;
        GLint n = 0;
        GLenum format = 0;
        glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &n);
        Words bin((static_cast<size_t>(n) + 3) / 4);
        glGetProgramBinary(p, n, nullptr, &format, bin.w), glDeleteProgram(p);
        q = glCreateProgram(), glProgramBinary(q, format, bin.w, n), glGetProgramiv(q, GL_LINK_STATUS, &n), p = q;
        that(n, "program binary of modules not taken");
    }
    glBindBufferBase(GL_UNIFORM_BUFFER, 3, 0), glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0), glBindBuffer(GL_ARRAY_BUFFER, 0);
    glDisableVertexAttribArray(0), glActiveTexture(GL_TEXTURE0), glDeleteTextures(2, t), glDeleteProgram(p);
}

void spirv_compute() {
    const GLuint p = glCreateProgram();
    attach_module(p, GL_COMPUTE_SHADER, kSpv_group_comp, {1, 2}, {8, 100});
    link(p);
    GLint size[3] = {};
    glGetProgramiv(p, GL_COMPUTE_WORK_GROUP_SIZE, size);
    that(size[0] == 8 && size[1] == 2 && size[2] == 1, "specialized work group size");
    Words want(3 * 32), sum(3);
    for (GLuint i = 0; i < 48; ++i) want[2 * i] = (15 - i % 16) * 3 + i / 16 + 100, want[2 * i + 1] = i / 16 * 8 + i % 8;
    sum[2] = 48;
    Buffer b(want.n), n(3);
    b.bind(4), n.bind(0, GL_ATOMIC_COUNTER_BUFFER);
    glUseProgram(p), glUniform1ui(7, 3), dispatch(p, 3);
    holds("word", b, want), holds("counter", n, sum);
    glDeleteProgram(p);
}

struct Test {
    const char* name;
    void (*run)();
    const char* need[3]; // extensions
    GLenum limit = 0;    // which has to be above 0
};

#define SSBO "GL_ARB_shader_storage_buffer_object"
#define IMAGE "GL_ARB_shader_image_load_store"
#define COMPUTE "GL_ARB_compute_shader"
#define COUNTER "GL_ARB_shader_atomic_counters"
constexpr Test kTests[] = {
    {"ssbo_std430_layout", std430_layout, {COMPUTE, SSBO}},
    {"ssbo_ranges_length", ranges_length, {COMPUTE, SSBO, "GL_ARB_program_interface_query"}},
    {"ssbo_atomics", atomics, {COMPUTE, SSBO}},
    {"ssbo_vertex_data", vertex_data, {COMPUTE, SSBO}},
    {"compute_ids", compute_ids, {COMPUTE, SSBO}},
    {"compute_alias", compute_alias, {COMPUTE, SSBO}},
    {"compute_shared_barrier", compute_shared, {COMPUTE, SSBO}},
    {"compute_indirect", compute_indirect, {COMPUTE, SSBO}},
    {"compute_chain", compute_chain, {COMPUTE, SSBO}},
    {"compute_large_grid", compute_grid, {COMPUTE, SSBO}},
    {"compute_inputs", compute_inputs, {COMPUTE, SSBO}},
    {"image_formats", image_formats, {COMPUTE, IMAGE}},
    {"image_reinterpret", image_reinterpret, {COMPUTE, IMAGE}},
    {"image_targets_size", image_targets, {COMPUTE, IMAGE, "GL_ARB_shader_image_size"}},
    {"image_levels_layers", image_levels, {COMPUTE, IMAGE, "GL_ARB_shader_image_size"}},
    {"image_atomics", image_atomics, {COMPUTE, IMAGE}},
    {"image_bounds", image_bounds, {COMPUTE, IMAGE, "GL_ARB_texture_buffer_range"}},
    {"image_then_sample", image_then_sample, {COMPUTE, IMAGE}},
    {"render_then_image", render_then_image, {COMPUTE, IMAGE}},
    {"fs_storage", fs_storage, {SSBO}, GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS},
    {"fs_early_tests", fs_early_tests, {SSBO, IMAGE}, GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS},
    {"fs_early_helpers", fs_early_helpers, {SSBO, IMAGE}, GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS},
    {"fs_atomic_counters", fs_counters, {SSBO, COUNTER, "GL_ARB_occlusion_query2"}, GL_MAX_FRAGMENT_ATOMIC_COUNTERS},
    {"atomic_counter_ops", counter_ops, {COMPUTE, COUNTER, "GL_ARB_shader_atomic_counter_ops"}},
    {"fs_images", fs_images, {IMAGE}, GL_MAX_FRAGMENT_IMAGE_UNIFORMS},
    {"vs_storage", vs_storage, {SSBO}, GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS},
    {"vs_images", vs_images, {IMAGE}, GL_MAX_VERTEX_IMAGE_UNIFORMS},
    {"vs_atomic_counters", vs_counters, {COUNTER}, GL_MAX_VERTEX_ATOMIC_COUNTERS},
    {"gs_storage", gs_storage, {SSBO}, GL_MAX_GEOMETRY_SHADER_STORAGE_BLOCKS},
    {"clip_control", clip_control, {"GL_ARB_clip_control", "GL_ARB_depth_buffer_float"}},
    {"clamped_depth", clamped_depth, {"GL_ARB_depth_clamp", "GL_ARB_depth_buffer_float"}},
    {"texture_sub_image", texture_sub_image, {"GL_ARB_get_texture_sub_image", "GL_ARB_texture_storage"}},
    {"compressed_levels", compressed_levels, {"GL_EXT_texture_compression_s3tc"}},
    {"depth_levels", depth_levels, {"GL_ARB_texture_storage"}},
    {"color_turns", color_turns, {}},
    {"depth_clears", depth_clears, {"GL_ARB_texture_storage"}},
    {"stencil_discard", stencil_discard, {"GL_ARB_texture_storage"}},
    {"depth_samples", depth_samples, {"GL_ARB_texture_multisample"}},
    {"one_sample_mask", one_sample, {"GL_ARB_texture_multisample"}},
    {"stencil_texturing", stencil_texturing, {"GL_ARB_stencil_texturing", "GL_ARB_texture_storage"}},
    {"integer_border", integer_border, {"GL_EXT_texture_integer"}},
    {"red_rows", red_rows, {"GL_ARB_texture_rg"}},
    {"depth_stencil_apart", depth_stencil_apart, {"GL_ARB_depth_buffer_float"}},
    {"stencil_layers", stencil_layers, {"GL_ARB_stencil_texturing"}},
    {"stencil_updates", stencil_updates, {"GL_ARB_stencil_texturing"}},
    {"wide_samples_4", wide_samples_4, {"GL_ARB_texture_multisample", "GL_ARB_texture_storage"}},
    {"wide_samples_8", wide_samples_8, {"GL_ARB_texture_multisample", "GL_ARB_texture_storage"}},
    {"wide_stencil", wide_stencil, {"GL_ARB_texture_storage"}},
    {"tall_stencil", tall_stencil, {"GL_ARB_texture_storage"}},
    {"float_to_integer", conversions, {}},
    {"texture_barrier", texture_barrier, {"GL_ARB_texture_barrier", "GL_ARB_texture_storage", "GL_ARB_depth_buffer_float"}},
    {"derivative_control", fine_derivatives, {"GL_ARB_derivative_control"}},
    {"helper_invocation", helper_invocations, {"GL_ARB_ES3_1_compatibility"}},
    {"group_vote", votes, {"GL_ARB_shader_group_vote"}},
    {"compute_group_vote", compute_votes, {COMPUTE, SSBO, "GL_ARB_shader_group_vote"}},
    {"float_exchange", float_exchange, {IMAGE, "GL_ARB_ES3_1_compatibility"}, GL_MAX_FRAGMENT_IMAGE_UNIFORMS},
    {"compute_doubles", compute_doubles, {COMPUTE, SSBO, "GL_ARB_gpu_shader_fp64"}},
    {"attrib_doubles", attrib_doubles, {"GL_ARB_gpu_shader_fp64", "GL_ARB_vertex_attrib_64bit"}},
    {"spirv_draw", spirv_draw, {"GL_ARB_gl_spirv"}},
    {"spirv_compute", spirv_compute, {"GL_ARB_gl_spirv", COMPUTE, SSBO}},
    {"gl43_refusal", refusal, {}},
};

} // namespace

void gl43_tests(void (*check)(const char* name, bool ok), void (*skip)(const char* name, const char* why), const char* only) {
    GLint major = 0, minor = 0, vp[4];
    glGetIntegerv(GL_MAJOR_VERSION, &major), glGetIntegerv(GL_MINOR_VERSION, &minor), glGetIntegerv(GL_VIEWPORT, vp);
    while (glGetError()) {}
    const bool gl32 = major * 10 + minor >= 32;
    printf("[glsuite] OpenGL %s, GLSL %s\n", reinterpret_cast<const char*>(glGetString(GL_VERSION)), reinterpret_cast<const char*>(glGetString(GL_SHADING_LANGUAGE_VERSION)));
    if (gl32) glPushAttrib(GL_ALL_ATTRIB_BITS), glDisable(GL_DEPTH_TEST), glDisable(GL_SCISSOR_TEST), glDisable(GL_BLEND), glDisable(GL_CULL_FACE), glDisable(GL_STENCIL_TEST);
    for (const Test& t : kTests) {
        if (only && !strstr(t.name, only)) continue;
        const char* missing = gl32 ? nullptr : "OpenGL 3.2";
        for (const char* e : t.need)
            if (!missing && e && !has(e)) missing = e;
        if (!missing && t.limit && limit(t.limit) < 1) missing = t.limit == GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS || t.limit == GL_MAX_FRAGMENT_ATOMIC_COUNTERS || t.limit == GL_MAX_FRAGMENT_IMAGE_UNIFORMS ? "stores of fragment shaders" : "stores of vertex shaders";
        if (missing) {
            skip(t.name, missing);
            continue;
        }
        g_ok = true, g_no_memory = false, g_lacks[0] = 0;
        GLuint vao, fb, tex;
        glGenVertexArrays(1, &vao), glBindVertexArray(vao);
        glGenTextures(1, &tex), glBindTexture(GL_TEXTURE_2D, tex), glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, kN, kN, 0, GL_RGBA, GL_FLOAT, nullptr), glBindTexture(GL_TEXTURE_2D, 0);
        glGenFramebuffers(1, &fb), glBindFramebuffer(GL_FRAMEBUFFER, fb), glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        glViewport(0, 0, kN, kN);
        t.run();
        while (const GLenum e = glGetError()) printf("  error %x\n", e), g_ok = false, g_no_memory |= e == GL_OUT_OF_MEMORY;
        glUseProgram(0), glBindFramebuffer(GL_FRAMEBUFFER, 0), glBindVertexArray(0);
        glDeleteFramebuffers(1, &fb), glDeleteTextures(1, &tex), glDeleteVertexArrays(1, &vao);
        if (g_no_memory) printf("  no memory\n");
        if (g_ok && g_lacks[0]) skip(t.name, g_lacks);
        else check(t.name, g_ok);
    }
    if (gl32) glPopAttrib(), glViewport(vp[0], vp[1], vp[2], vp[3]);
}
