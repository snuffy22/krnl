// Pixels of the OpenGL 4 extensions: each one is tested where the driver announces it
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "GL/gl.h"
#include "gl4.h"
#include "gltest.h"

using namespace gltest;

namespace {

void texture_view() {
    GLuint t[2];
    static GLuint texel[2][8][8];
    for (int i = 0; i < 128; ++i) texel[i / 64][i / 8 % 8][i % 8] = static_cast<GLuint>(i | (255 - i) << 8 | 0x40u << 16 | 0xff000000u);
    glGenTextures(2, t), glBindTexture(GL_TEXTURE_2D_ARRAY, t[0]);
    glTexStorage3D(GL_TEXTURE_2D_ARRAY, 2, GL_RGBA8, 16, 16, 4);
    glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 1, 0, 0, 1, 8, 8, 2, GL_RGBA, GL_UNSIGNED_BYTE, texel);
    // Layer 2 of level 1 as a two-dimensional texture of another format
    glTextureView(t[1], GL_TEXTURE_2D, t[0], GL_R32UI, 1, 1, 2, 1);
    glBindTexture(GL_TEXTURE_2D, t[1]), nearest(GL_TEXTURE_2D);
    const GLuint p = program(kVs, "#version 130\nuniform usampler2D t; out vec4 o; void main() { uint v = texelFetch(t, ivec2(gl_FragCoord.xy) / 4, 0).x;"
                                  " o = vec4(v & 255u, v >> 8 & 255u, v >> 16 & 255u, 0) / 255; }");
    glUseProgram(p), draw(), read();
    for (int y = 1; y < kN; y += 3)
        for (int x = 1; x < kN; x += 3) {
            const int v = 64 + y / 4 * 8 + x / 4;
            expect(x, y, static_cast<float>(v) / 255, static_cast<float>(255 - v) / 255, 64.0f / 255);
        }
    glDeleteTextures(2, t), glDeleteProgram(p);
}

// Halves that are NaN keep their bits from an integer texture through a float view to the client
void view_bits() {
    static const GLenum fmt[3][4] = {{GL_R16UI, GL_R16F, GL_RED_INTEGER, GL_RED}, {GL_RG16UI, GL_RG16F, GL_RG_INTEGER, GL_RG},
                                     {GL_RGBA16UI, GL_RGBA16F, GL_RGBA_INTEGER, GL_RGBA}};
    for (int k = 0; k < 3; ++k) {
        GLuint t[2];
        GLushort in[32], out[32] = {};
        for (int i = 0; i < 32; ++i) in[i] = static_cast<GLushort>(i % 3 ? 0x3c00 + i : (i & 1 ? 0xfe00 : 0x7e00) + i);
        glGenTextures(2, t), glBindTexture(GL_TEXTURE_2D, t[0]), glTexStorage2D(GL_TEXTURE_2D, 1, fmt[k][0], 8, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 8, 1, fmt[k][2], GL_UNSIGNED_SHORT, in);
        glTextureView(t[1], GL_TEXTURE_2D, t[0], fmt[k][1], 0, 1, 0, 1), glBindTexture(GL_TEXTURE_2D, t[1]);
        glGetTexImage(GL_TEXTURE_2D, 0, fmt[k][3], GL_HALF_FLOAT, out);
        for (int i = 0; i < 8 << k; ++i) {
            if (in[i] == out[i]) continue;
            printf("  format %d value %d: %x, not %x\n", k, i, out[i], in[i]);
            g_ok = false;
        }
        glDeleteTextures(2, t);
    }
}

void copy_clear() {
    GLuint t[2];
    static GLfloat texel[4][16][16][4];
    for (int z = 0; z < 4; ++z)
        for (int i = 0; i < 256; ++i)
            texel[z][i / 16][i % 16][0] = static_cast<float>(i % 16) / 16, texel[z][i / 16][i % 16][1] = static_cast<float>(i / 16) / 16, texel[z][i / 16][i % 16][2] = static_cast<float>(z) / 4;
    glGenTextures(2, t);
    for (int i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D_ARRAY, t[i]), nearest(GL_TEXTURE_2D_ARRAY);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA16F, 16, 16, 4, 0, GL_RGBA, GL_FLOAT, i ? nullptr : texel);
    }
    const GLfloat v[4] = {0.5f, 0.25f, 1, 1};
    glClearTexImage(t[1], 0, GL_RGBA, GL_FLOAT, v);
    glCopyImageSubData(t[0], GL_TEXTURE_2D_ARRAY, 0, 2, 3, 1, t[1], GL_TEXTURE_2D_ARRAY, 0, 5, 6, 2, 7, 5, 2);
    glClearTexSubImage(t[1], 0, 7, 8, 3, 2, 2, 1, GL_RGBA, GL_FLOAT, nullptr);
    const GLuint p = program(kVs, "#version 130\n#extension GL_EXT_texture_array : enable\nuniform sampler2DArray t; out vec4 o;"
                                  " void main() { ivec2 c = ivec2(gl_FragCoord.xy); o = texelFetch(t, ivec3(c % 16, c.x / 16 + 2 * (c.y / 16)), 0); }");
    glUseProgram(p), draw(), read();
    for (int y = 0; y < kN; ++y)
        for (int x = 0; x < kN; ++x) {
            const int cx = x % 16, cy = y % 16, z = x / 16 + 2 * (y / 16);
            if (z == 3 && cx >= 7 && cx < 9 && cy >= 8 && cy < 10) expect(x, y, 0, 0, 0);
            else if (z >= 2 && cx >= 5 && cx < 12 && cy >= 6 && cy < 11) expect(x, y, static_cast<float>(cx - 3) / 16, static_cast<float>(cy - 3) / 16, static_cast<float>(z - 1) / 4);
            else expect(x, y, 0.5f, 0.25f, 1);
        }
    glDeleteTextures(2, t), glDeleteProgram(p);
}

// Copies and clears of 16 byte texels, whose bits a view of the other format shows; the integers are NaN as floats
void wide_texels() {
    static GLuint texel[4][16][16][4];
    static const GLuint fill[4] = {0x3f000000u, 0xc0000000u, 0x41000000u, 0x3e800000u};
    const GLuint p = program(kVs, "#version 150\nuniform usampler2DArray t; uniform uint base; out vec4 o;\n"
                                  "void main() {\n  ivec2 c = ivec2(gl_FragCoord.xy);\n"
                                  "  ivec3 at = ivec3(c % 16, c.x / 16 + 2 * (c.y / 16)), s = at - ivec3(3, 3, 1);\n"
                                  "  uvec4 want = uvec4(0x3f000000u, 0xc0000000u, 0x41000000u, 0x3e800000u);\n"
                                  "  if (at.z >= 2 && at.x >= 5 && at.x < 12 && at.y >= 6 && at.y < 11)\n"
                                  "    want = base + uint(s.x + 16 * s.y + 256 * s.z) * 4096u + uvec4(0u, 64u, 128u, 192u);\n"
                                  "  if (at.z == 3 && at.x >= 7 && at.x < 9 && at.y >= 8 && at.y < 10) want = uvec4(0u);\n"
                                  "  o = vec4(all(equal(texelFetch(t, at, 0), want)));\n}");
    for (int k = 0; k < 4; ++k) { // source and target as floats or integers
        const bool ints = k & 1, to = k & 2;
        const GLuint base = ints ? 0x7f800001u : 0x3f800000u;
        for (GLuint i = 0; i < 4096; ++i)
            texel[i >> 10][i >> 6 & 15][i >> 2 & 15][i & 3] = base + (i >> 2) * 4096u + (i & 3) * 64u;
        GLuint t[3];
        glGenTextures(3, t);
        for (int i = 0; i < 2; ++i) {
            glBindTexture(GL_TEXTURE_2D_ARRAY, t[i]);
            glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1 + i, (i ? to : ints) ? GL_RGBA32UI : GL_RGBA32F, 16 << i, 16 << i, 4);
        }
        glBindTexture(GL_TEXTURE_2D_ARRAY, t[0]);
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 16, 16, 4, ints ? GL_RGBA_INTEGER : GL_RGBA,
                        ints ? GL_UNSIGNED_INT : GL_FLOAT, texel);
        const GLenum fmt = to ? GL_RGBA_INTEGER : GL_RGBA, type = to ? GL_UNSIGNED_INT : GL_FLOAT;
        glClearTexImage(t[1], 1, fmt, type, fill);
        glCopyImageSubData(t[0], GL_TEXTURE_2D_ARRAY, 0, 2, 3, 1, t[1], GL_TEXTURE_2D_ARRAY, 1, 5, 6, 2, 7, 5, 2);
        glClearTexSubImage(t[1], 1, 7, 8, 3, 2, 2, 1, fmt, type, nullptr);
        glTextureView(t[2], GL_TEXTURE_2D_ARRAY, t[1], GL_RGBA32UI, 1, 1, 0, 4);
        glBindTexture(GL_TEXTURE_2D_ARRAY, t[2]), nearest(GL_TEXTURE_2D_ARRAY);
        glUseProgram(p), glUniform1ui(glGetUniformLocation(p, "base"), base), clear(), draw(), read();
        for (int y = 0; y < kN; ++y)
            for (int x = 0; x < kN; ++x) expect(x, y, 1, 1, 1);
        glDeleteTextures(3, t);
    }
    glDeleteProgram(p);
}

void refused(const char* what, GLenum fmt) {
    const GLenum e = glGetError();
    if (e != GL_INVALID_OPERATION) printf("  %s of format %x with 4 samples: error %x\n", what, fmt, e), g_ok = false;
}

// Copies, clears and views of images with 4 samples, or with the only one of formats that cannot have more
void sample_images(GLuint fb) {
    struct Format {
        GLenum fmt, view;
        const char *type, *vtype, *same; // samplers, whether texel w of the view has the bits of texel f
    };
    static const Format list[] = {
        {GL_RGBA8, GL_R32UI, "", "u", "w.x == (a.x | a.y << 8 | a.z << 16 | a.w << 24)"},
        {GL_RG32F, GL_RG32UI, "", "u", "w.xy == floatBitsToUint(f.xy)"},
        {GL_RGBA32F, GL_RGBA32UI, "", "u", "w == floatBitsToUint(f)"},
        {GL_RGBA32UI, GL_RGBA32F, "u", "", "f == floatBitsToUint(w)"},
    };
    static const GLubyte fill[4] = {17, 34, 51, 68};
    for (const Format& l : list) {
        const bool ints = l.fmt == GL_RGBA32UI;
        GLint most = 0;
        glGetInternalformativ(GL_TEXTURE_2D_MULTISAMPLE_ARRAY, l.fmt, GL_SAMPLES, 1, &most);
        GLuint t[3], rb, own;
        glGenTextures(3, t), glGenRenderbuffers(1, &rb), glBindRenderbuffer(GL_RENDERBUFFER, rb);
        if (most < 4) {
            printf("  format %x has %d sample(s) at most\n", l.fmt, most);
            while (glGetError()) {}
            glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, t[2]);
            glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, l.fmt, 16, 16, GL_TRUE), refused("texture", l.fmt);
            glTexStorage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, l.fmt, 16, 16, GL_TRUE), refused("storage", l.fmt);
            glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, l.fmt, 16, 16), refused("renderbuffer", l.fmt);
            glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, 0), glDeleteTextures(1, &t[2]), glGenTextures(1, &t[2]);
        }
        const GLint n = most < 4 ? 1 : 4;
        const GLenum ms = GL_TEXTURE_2D_MULTISAMPLE_ARRAY;
        for (int i = 0; i < 2; ++i) glBindTexture(ms, t[i]), glTexStorage3DMultisample(ms, n, l.fmt, 16, 16, 3, GL_TRUE);
        char src[1600];
        snprintf(src, sizeof src,
                 "#version 330\nuniform ivec2 at; out %s o;\nvoid main() {\n"
                 "  uvec4 v = uvec4(uvec2(gl_FragCoord.xy) * 4u, at.x * 16 + at.y * 64, 255);\n  o = %s;\n}",
                 ints ? "uvec4" : "vec4", ints ? "v" : "vec4(v) / 255.0");
        const GLuint fillp = program(kVs, src);
        snprintf(src, sizeof src,
                 "#version 330\nuniform %ssampler2DMSArray t; uniform %ssampler2DMSArray v;\n"
                 "uniform int z, n; out vec4 o;\nvoid main() {\n"
                 "  ivec2 c = ivec2(gl_FragCoord.xy);\n  ivec3 at = ivec3(c %% 16, z), s = at - ivec3(2, 2, -1);\n"
                 "  int i = (c.x / 16 + 2 * (c.y / 16)) %% n;\n"
                 "  %svec4 f = texelFetch(t, at, i); %svec4 w = texelFetch(v, at, i);\n"
                 "  uvec4 a = uvec4(%s), want = uvec4(17, 34, 51, 68);\n"
                 "  if (z < 2 && at.x >= 3 && at.x < 12 && at.y >= 4 && at.y < 11)\n"
                 "    want = uvec4(s.x * 4, s.y * 4, i * 16 + s.z * 64, 255);\n"
                 "  if (z == 1 && at.x >= 5 && at.x < 8 && at.y >= 6 && at.y < 8) want = uvec4(0);\n%s"
                 "  o = vec4(a == want, %s, textureSize(t) == ivec3(16, 16, 3) && textureSize(v) == ivec3(16, 16, 3), 1);\n}",
                 l.type, l.vtype, l.type, l.vtype, ints ? "f" : "round(f * 255.0)",
                 l.fmt == GL_RG32F ? "  a.zw = want.zw = uvec2(0);\n" : "", l.same);
        const GLuint show = program(kVs, src);
        // Each sample of each layer has a colour of its own
        glGenFramebuffers(1, &own), glBindFramebuffer(GL_FRAMEBUFFER, own), glViewport(0, 0, 16, 16);
        glUseProgram(fillp), glEnable(GL_SAMPLE_MASK);
        for (GLint z = 0; z < 3; ++z) {
            glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t[0], 0, z);
            for (GLint i = 0; i < n; ++i)
                glSampleMaski(0, 1u << i), glUniform2i(glGetUniformLocation(fillp, "at"), i, z), draw();
        }
        glSampleMaski(0, ~0u), glDisable(GL_SAMPLE_MASK);
        glBindFramebuffer(GL_FRAMEBUFFER, fb), glViewport(0, 0, kN, kN);
        const GLenum fmt = ints ? GL_RGBA_INTEGER : GL_RGBA;
        glClearTexImage(t[1], 0, fmt, GL_UNSIGNED_BYTE, fill);
        glCopyImageSubData(t[0], ms, 0, 1, 2, 1, t[1], ms, 0, 3, 4, 0, 9, 7, 2);
        glClearTexSubImage(t[1], 0, 5, 6, 1, 3, 2, 1, fmt, GL_UNSIGNED_BYTE, nullptr);
        glTextureView(t[2], ms, t[1], l.view, 0, 1, 0, 3);
        glUseProgram(show), glUniform1i(glGetUniformLocation(show, "v"), 1), glUniform1i(glGetUniformLocation(show, "n"), n);
        glActiveTexture(GL_TEXTURE1), glBindTexture(ms, t[2]), glActiveTexture(GL_TEXTURE0), glBindTexture(ms, t[1]);
        for (GLint z = 0; z < 3; ++z) {
            glUniform1i(glGetUniformLocation(show, "z"), z), clear(), draw(), read();
            for (int y = 0; y < kN; ++y)
                for (int x = 0; x < kN; ++x) expect(x, y, 1, 1, 1);
        }
        if (const GLenum e = glGetError()) printf("  format %x: error %x\n", l.fmt, e), g_ok = false;
        glActiveTexture(GL_TEXTURE1), glBindTexture(ms, 0), glActiveTexture(GL_TEXTURE0), glBindTexture(ms, 0);
        glBindRenderbuffer(GL_RENDERBUFFER, 0), glDeleteTextures(3, t), glDeleteRenderbuffers(1, &rb);
        glDeleteFramebuffers(1, &own), glDeleteProgram(fillp), glDeleteProgram(show);
    }
}

// The sampler against the decoder of libGL; texelFetch would convert sRGB texels in any case
void bptc() {
    static const GLenum fmt[4] = {GL_COMPRESSED_RGBA_BPTC_UNORM, GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM, GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT, GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT};
    static GLfloat img[4][kN][kN][4], cpu[4][kN][kN][4];
    static GLubyte blocks[4 * kN * kN];
    const GLuint flat = program(kVs, "#version 130\nuniform sampler2D t; out vec4 o; void main() { o = textureLod(t, gl_FragCoord.xy / 32, 0.0); }");
    const GLuint deep = program(kVs, "#version 130\nuniform sampler3D t; out vec4 o; void main() { o = textureLod(t, vec3(gl_FragCoord.xy / 32, 0.625), 0.0); }");
    for (int f = 0; f < 4; ++f)
        for (int dim = 2; dim <= 3; ++dim) {
            const GLenum target = dim == 2 ? GL_TEXTURE_2D : GL_TEXTURE_3D;
            for (int z = 0; z < 4; ++z)
                for (int y = 0; y < kN; ++y)
                    for (int x = 0; x < kN; ++x) {
                        const float s = f >= 2 ? 6.0f : 1.0f, u = static_cast<float>((x * 5 + y * 3 + z * 7) % 64) / 63;
                        GLfloat* p = img[z][y][x];
                        p[0] = u * s, p[1] = (1 - u) * s, p[2] = (f == 2 ? -1.0f : 1.0f) * s * static_cast<float>(x / 4) / 8, p[3] = static_cast<float>(y / 4) / 8;
                    }
            GLuint t;
            glGenTextures(1, &t), glBindTexture(target, t), nearest(target);
            glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, 0);
            if (dim == 2) glTexImage2D(target, 0, static_cast<GLint>(fmt[f]), kN, kN, 0, GL_RGBA, GL_FLOAT, img);
            else glTexImage3D(target, 0, static_cast<GLint>(fmt[f]), kN, kN, 4, 0, GL_RGBA, GL_FLOAT, img);
            if (f < 2) { // pseudo-random blocks, which use all modes; BC6H reserves some
                GLuint r = 12345;
                const int size = kN * kN * (dim == 2 ? 1 : 4);
                for (int i = 0; i < size; ++i) r = r * 1103515245u + 12345u, blocks[i] = static_cast<GLubyte>(i % 16 ? r >> 16 : 1u << (i / 16 % 8));
                if (dim == 2) glCompressedTexSubImage2D(target, 0, 0, 0, kN, kN, fmt[f], size, blocks);
                else glCompressedTexSubImage3D(target, 0, 0, 0, 0, kN, kN, 4, fmt[f], size, blocks);
            }
            glGetTexImage(target, 0, GL_RGBA, GL_FLOAT, cpu);
            if (f == 1) glTexParameteri(target, GL_TEXTURE_SRGB_DECODE_EXT, GL_SKIP_DECODE_EXT);
            glUseProgram(dim == 2 ? flat : deep), draw(), read();
            int bad = 0;
            for (int i = 0; i < kN * kN * 4; ++i) bad += !close(g_px[0][0][i], cpu[dim == 2 ? 0 : 2][0][0][i], f < 2 ? 0.003f : 0.02f);
            if (bad) printf("  format %x, %dD: %d values differ\n", fmt[f], dim, bad), g_ok = false;
            glDeleteTextures(1, &t);
        }
    glDeleteProgram(flat), glDeleteProgram(deep);
}

void separate() {
    const char* vs = "#version 150\n#extension GL_ARB_separate_shader_objects : require\n#extension GL_ARB_enhanced_layouts : require\n"
                     "out gl_PerVertex { vec4 gl_Position; };\nlayout(location = 2) out vec2 a; layout(location = 2, component = 2) out float b; uniform float s;\n"
                     "void main() { gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1, 0.5, 1); a = vec2(0.25, 0.5) * s; b = 0.75; }";
    const char* fs[2] = {"#version 150\n#extension GL_ARB_separate_shader_objects : require\n#extension GL_ARB_enhanced_layouts : require\n"
                         "layout(location = 2) in vec2 a; layout(location = 2, component = 2) in float b; uniform float s; out vec4 o; void main() { o = vec4(a, b, 1) * s; }",
                         "#version 150\n#extension GL_ARB_separate_shader_objects : require\nlayout(location = 2) in vec3 c; uniform float s; out vec4 o; void main() { o = vec4(c.zyx * s, 1); }"};
    GLuint pipe, p[3] = {glCreateShaderProgramv(GL_VERTEX_SHADER, 1, &vs), glCreateShaderProgramv(GL_FRAGMENT_SHADER, 1, &fs[0]), glCreateShaderProgramv(GL_FRAGMENT_SHADER, 1, &fs[1])};
    glGenProgramPipelines(1, &pipe);
    glUseProgramStages(pipe, GL_VERTEX_SHADER_BIT, p[0]), glProgramUniform1f(p[0], glGetUniformLocation(p[0], "s"), 0.5f);
    glUseProgram(0), glBindProgramPipeline(pipe);
    for (int i = 0; i < 2; ++i) {
        glUseProgramStages(pipe, GL_FRAGMENT_SHADER_BIT, p[1 + i]), glProgramUniform1f(p[1 + i], glGetUniformLocation(p[1 + i], "s"), i ? 1.0f : 0.5f);
        clear(), draw(), read();
        if (i) expect(9, 9, 0.75f, 0.25f, 0.125f);
        else expect(9, 9, 0.0625f, 0.125f, 0.375f);
    }
    glBindProgramPipeline(0), glDeleteProgramPipelines(1, &pipe);
    for (int i = 0; i < 3; ++i) glDeleteProgram(p[i]);
}

void draw_parameters() {
    // Four draws of one call, each fills a quarter
    const GLuint p = program("#version 150\n#extension GL_ARB_shader_draw_parameters : require\nflat out vec3 c;\n"
                             "void main() { int v = gl_VertexID - gl_BaseVertexARB, d = gl_DrawIDARB; vec2 q = vec2(d & 1, d >> 1) - 1;"
                             " gl_Position = vec4(q + vec2(v & 1, v >> 1), 0.5, 1); c = vec3(float(d) / 4, float(gl_BaseVertexARB) / 64, gl_BaseInstanceARB); }",
                             "#version 150\nflat in vec3 c; out vec4 o; void main() { o = vec4(c, 1); }");
    static const GLubyte idx[4] = {0, 1, 2, 3};
    static const GLsizei count[4] = {4, 4, 4, 4};
    static const GLint base[4] = {0, 16, 32, 48};
    GLuint eb;
    glGenBuffers(1, &eb), glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, eb), glBufferData(GL_ELEMENT_ARRAY_BUFFER, 4, idx, GL_STATIC_DRAW);
    const GLvoid* at[4] = {};
    glUseProgram(p), clear(), glMultiDrawElementsBaseVertex(GL_TRIANGLE_STRIP, count, GL_UNSIGNED_BYTE, at, 4, base), read();
    for (int d = 0; d < 4; ++d) expect(8 + 16 * (d & 1), 8 + 16 * (d >> 1), static_cast<float>(d) / 4, static_cast<float>(d) / 4, 0);
    glDeleteBuffers(1, &eb), glDeleteProgram(p);
}

void vertex_buffers() {
    // Persistent map: instances read the colours written since the last draw
    const GLuint p = program("#version 150\n#extension GL_ARB_explicit_attrib_location : require\nlayout(location = 0) in vec2 pos; layout(location = 3) in vec3 col; flat out vec3 c;\n"
                             "void main() { gl_Position = vec4(pos + vec2(gl_InstanceID & 1, gl_InstanceID >> 1), 0.5, 1); c = col; }",
                             "#version 150\nflat in vec3 c; out vec4 o; void main() { o = vec4(c, 1); }");
    static const GLfloat quad[8] = {-1, -1, 0, -1, -1, 0, 0, 0};
    GLuint b[2];
    glGenBuffers(2, b);
    glBindBuffer(GL_ARRAY_BUFFER, b[0]), glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glVertexAttribFormat(0, 2, GL_FLOAT, GL_FALSE, 0), glVertexAttribFormat(3, 3, GL_FLOAT, GL_FALSE, 4);
    glVertexAttribBinding(0, 5), glVertexAttribBinding(3, 6), glVertexBindingDivisor(6, 1);
    const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
    const bool storage = has("GL_ARB_buffer_storage");
    GLfloat* m = nullptr;
    glBindBuffer(GL_ARRAY_BUFFER, b[1]);
    if (storage) {
        glBufferStorage(GL_ARRAY_BUFFER, 256, nullptr, flags);
        m = static_cast<GLfloat*>(glMapBufferRange(GL_ARRAY_BUFFER, 0, 256, flags));
        g_ok = g_ok && m;
    } else glBufferData(GL_ARRAY_BUFFER, 256, nullptr, GL_DYNAMIC_DRAW);
    const GLintptr off[2] = {0, 16};
    const GLsizei stride[2] = {8, 16};
    glBindVertexBuffers(5, 2, b, off, stride), glBindVertexBuffer(5, b[0], 0, 8);
    glEnableVertexAttribArray(0), glEnableVertexAttribArray(3), glUseProgram(p);
    for (int round = 0; round < 3; ++round) {
        GLfloat v[4][4];
        for (int i = 0; i < 16; ++i) v[i / 4][i % 4] = static_cast<float>((i * 7 + round * 5) % 16) / 16;
        if (m) memcpy(m + 4, v, sizeof v);
        else glBufferSubData(GL_ARRAY_BUFFER, 16, sizeof v, v);
        clear(), glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 4), read();
        for (int d = 0; d < 4; ++d) expect(8 + 16 * (d & 1), 8 + 16 * (d >> 1), v[d][1], v[d][2], v[d][3]);
    }
    if (m) glUnmapBuffer(GL_ARRAY_BUFFER);
    glDeleteBuffers(2, b), glDeleteProgram(p);
}

// Every face of four cubes in two levels, with comparisons and from a view of the cubes in the middle
void cube_arrays() {
    constexpr int kCubes = 4, kSize = 8, kFaces = kCubes * 6;
    static GLfloat texel[2][kFaces][kSize * kSize][4], depth[kFaces][kSize * kSize];
    for (int f = 0; f < kFaces; ++f)
        for (int i = 0; i < kSize * kSize; ++i) {
            for (int l = 0; l < 2; ++l) texel[l][f][i][0] = static_cast<float>(f % 6) / 8, texel[l][f][i][1] = static_cast<float>(f / 6) / 8, texel[l][f][i][2] = static_cast<float>(l + 1) / 4;
            depth[f][i] = static_cast<float>(f + 1) / 32;
        }
    const GLenum target = GL_TEXTURE_CUBE_MAP_ARRAY;
    GLuint t[2];
    glGenTextures(2, t);
    for (GLuint k = 0; k < 2; ++k) glActiveTexture(GL_TEXTURE0 + k), glBindTexture(target, t[k]), nearest(target);
    glTexImage3D(target, 0, GL_DEPTH_COMPONENT32F, kSize, kSize, kFaces, 0, GL_DEPTH_COMPONENT, GL_FLOAT, depth), glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(target, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE), glTexParameteri(target, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
    glActiveTexture(GL_TEXTURE0);
    for (int l = 0; l < 2; ++l) {
        glTexImage3D(target, l, GL_RGBA16F, kSize >> l, kSize >> l, kFaces, 0, GL_RGBA, GL_FLOAT, nullptr);
        for (int f = 0; f < kFaces; ++f) glTexSubImage3D(target, l, 0, 0, f, kSize >> l, kSize >> l, 1, GL_RGBA, GL_FLOAT, texel[l][f]);
    }
    glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, 1), glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    // Faces from left to right, cubes from bottom to top, the directions are off the centres of the faces
    const GLuint p = program(kVs, "#version 150\n#extension GL_ARB_texture_cube_map_array : require\nuniform samplerCubeArray t; uniform samplerCubeArrayShadow s; uniform int mode; out vec4 o;\n"
                                  "void main() { ivec2 c = ivec2(gl_FragCoord.xy) / ivec2(5, 8); vec3 d = vec3(0.3, -0.2, 0.4); d[c.x / 2 % 3] = (c.x & 1) == 1 ? -2.0 : 2.0;\n"
                                  " vec4 at = vec4(d, c.y); float z = float(c.y * 6 + c.x + 1) / 32; vec3 no = vec3(0);\n"
                                  " if (mode < 2) o = textureLod(t, at, float(mode));\n"
                                  " else if (mode == 2) o = textureGrad(t, at, no, no);\n"
                                  " else if (mode == 3) o = vec4(texture(s, at, z - 0.01), texture(s, at, z + 0.01), 0.5, 1);\n"
                                  " else if (mode == 5) o = textureGrad(t, at, vec3(0, 0, 1), no);\n"
                                  " else o = vec4(textureSize(t, 1), 1) / 8; }");
    glUseProgram(p), glUniform1i(glGetUniformLocation(p, "s"), 1);
    const GLint mode = glGetUniformLocation(p, "mode");
    const auto face = [](int f) { return f % 6 * 5 + 2; };
    for (int m = 0; m < 6; ++m) {
        glUniform1i(mode, m), clear(), draw(), read();
        for (int f = 0; f < kFaces; ++f) {
            const int y = f / 6 * 8 + 3;
            if (m == 3) expect(face(f), y, 1, 0, 0.5f);
            else if (m == 4) expect(face(f), y, 0.5f, 0.5f, 0.5f);
            else expect(face(f), y, static_cast<float>(f % 6) / 8, static_cast<float>(f / 6) / 8, (m == 1 || (m == 5 && f % 6 < 4)) ? 0.5f : 0.25f);
        }
    }
    if (has("GL_ARB_texture_view")) { // cubes 1 and 2, the index is clamped to them
        GLuint v[2];
        glGenTextures(2, v), glBindTexture(target, v[0]), glTexStorage3D(target, 1, GL_RGBA16F, kSize, kSize, kFaces);
        glTexSubImage3D(target, 0, 0, 0, 0, kSize, kSize, kFaces, GL_RGBA, GL_FLOAT, texel[0]);
        glTextureView(v[1], target, v[0], GL_RGBA16F, 0, 1, 6, 12), glBindTexture(target, v[1]), nearest(target);
        glUniform1i(mode, 0), clear(), draw(), read();
        for (int f = 0; f < kFaces; ++f) expect(face(f), f / 6 * 8 + 3, static_cast<float>(f % 6) / 8, f < 6 ? 0.125f : 0.25f, 0.25f);
        glDeleteTextures(2, v);
    }
    glDeleteTextures(2, t), glDeleteProgram(p);
}

// One mirrored copy at each side, then the edge; from texture parameters and from a sampler object
void mirror_clamp() {
    GLuint t, s;
    GLfloat texel[3][5][5][4];
    for (int i = 0; i < 75; ++i) {
        GLfloat* const v = texel[i / 25][i / 5 % 5][i % 5];
        v[0] = static_cast<GLfloat>(i % 5 + 1) / 8, v[1] = static_cast<GLfloat>(i / 5 % 5 + 1) / 8, v[2] = static_cast<GLfloat>(i / 25 + 1) / 8, v[3] = 1;
    }
    const auto at = [](int x) { return x < 8 ? 7 - x : x - 8; };
    const auto edge = [](int x, int n) { return static_cast<float>((x < n ? x : n - 1) + 1) / 8; };
    glGenTextures(1, &t), glBindTexture(GL_TEXTURE_3D, t), glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA16F, 5, 5, 3, 0, GL_RGBA, GL_FLOAT, texel), nearest(GL_TEXTURE_3D);
    glGenSamplers(1, &s), glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, GL_NEAREST), glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    // Two pixels for a texel, texels -8 to 7 of a row and of a column; the slice follows the row
    const GLuint p = program(kVs, "#version 130\nuniform sampler3D t; out vec4 o; void main() { vec2 c = floor(gl_FragCoord.xy / 2) - 7.5; o = texture(t, vec3(c / 5, c.x / 3)); }");
    static constexpr GLenum kWraps[3] = {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R};
    for (int k = 0; k < 2; ++k) {
        for (const GLenum w : kWraps) {
            GLint v = 0;
            if (k) glSamplerParameteri(s, w, GL_MIRROR_CLAMP_TO_EDGE), glGetSamplerParameteriv(s, w, &v);
            else glTexParameteri(GL_TEXTURE_3D, w, GL_MIRROR_CLAMP_TO_EDGE), glGetTexParameteriv(GL_TEXTURE_3D, w, &v);
            g_ok = g_ok && v == GL_MIRROR_CLAMP_TO_EDGE;
        }
        for (int i = 0; k && i < 3; ++i) glTexParameteri(GL_TEXTURE_3D, kWraps[i], GL_REPEAT);
        glBindSampler(0, k ? s : 0), glUseProgram(p), clear(), draw(), read();
        for (int y = 0; y < kN; y += 3)
            for (int x = 0; x < kN; x += 3) expect(x, y, edge(at(x / 2), 5), edge(at(y / 2), 5), edge(at(x / 2), 3));
    }
    glBindSampler(0, 0), glDeleteSamplers(1, &s), glDeleteTextures(1, &t), glDeleteProgram(p);
}

// Colours of vertices and of the current value in one word
void packed_floats() {
    const auto f11 = [](float v) { int e = 15; for (; v >= 2; v /= 2) ++e; for (; v < 1; v *= 2) --e; return static_cast<GLuint>(e << 6 | static_cast<int>((v - 1) * 64)); };
    const auto word = [&](float r, float g, float b) { return f11(r) | f11(g) << 11 | f11(b) >> 1 << 22; };
    struct Vertex { GLfloat at[2]; GLuint tint; } v[6];
    for (int i = 0; i < 6; ++i) v[i] = {{static_cast<GLfloat>((i % 3 & 1) * 4 - 1), static_cast<GLfloat>((i % 3 >> 1) * 4 - 1)}, i < 3 ? word(0.375f, 6.5f, 0.0625f) : word(0.25f, 1.5f, 40)};
    const GLuint p = program("#version 130\nin vec2 at; in vec4 tint; out vec4 c; void main() { gl_Position = vec4(at, 0, 1); c = tint; }",
                             "#version 130\nin vec4 c; out vec4 o; void main() { o = c * vec4(1, 0.125, c.w / 64, 1); }");
    GLuint b;
    glGenBuffers(1, &b), glBindBuffer(GL_ARRAY_BUFFER, b), glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
    const GLuint at = static_cast<GLuint>(glGetAttribLocation(p, "at")), tint = static_cast<GLuint>(glGetAttribLocation(p, "tint"));
    glVertexAttribPointer(at, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), nullptr), glEnableVertexAttribArray(at), glUseProgram(p);
    for (int k = 0; k < 4; ++k) {
        if (k < 2) glVertexAttribPointer(tint, 3, GL_UNSIGNED_INT_10F_11F_11F_REV, GL_FALSE, sizeof(Vertex), reinterpret_cast<const void*>(sizeof(v[0].at))), glEnableVertexAttribArray(tint);
        else glDisableVertexAttribArray(tint), glVertexAttribP3ui(tint, GL_UNSIGNED_INT_10F_11F_11F_REV, GL_FALSE, v[k & 1 ? 3 : 0].tint);
        clear(), glDrawArrays(GL_TRIANGLES, k & 1 ? 3 : 0, 3), read();
        if (k & 1) expect(9, 21, 0.25f, 1.5f / 8, 40.0f / 64);
        else expect(9, 21, 0.375f, 6.5f / 8, 0.0625f / 64);
    }
    glVertexAttribPointer(tint, 4, GL_UNSIGNED_INT_10F_11F_11F_REV, GL_FALSE, 0, nullptr), g_ok = g_ok && glGetError() == GL_INVALID_OPERATION;
    glDisableVertexAttribArray(at), glBindBuffer(GL_ARRAY_BUFFER, 0), glDeleteBuffers(1, &b), glDeleteProgram(p);
}

// Texels of three words from buffer ranges at several offsets, in both shaders
void buffer_rgb32() {
    static const struct { GLenum fmt; const char* type; int bias; } kKinds[] = {{GL_RGB32F, "", 0}, {GL_RGB32UI, "u", 0}, {GL_RGB32I, "i", -200}};
    GLint align = 0;
    glGetIntegerv(GL_TEXTURE_BUFFER_OFFSET_ALIGNMENT, &align);
    const int step = align / 4 < 1 ? 1 : align / 4;
    for (int n = 0; n < 9; ++n) { // three offsets have all remainders by 12 bytes
        const auto& k = kKinds[n % 3];
        const int lead = step * (1 + n / 3);
        GLuint b, t;
        static GLuint word[3 * 256 + 1024];
        if (lead + 3 * 64 > static_cast<int>(sizeof(word) / sizeof(word[0]))) return void(g_ok = false);
        for (int i = 0; i < 3 * 64; ++i) {
            const GLfloat f = static_cast<GLfloat>(i);
            if (k.fmt == GL_RGB32F) __builtin_memcpy(&word[lead + i], &f, 4);
            else word[lead + i] = static_cast<GLuint>(i + k.bias);
        }
        glGenBuffers(1, &b), glBindBuffer(GL_TEXTURE_BUFFER, b), glBufferData(GL_TEXTURE_BUFFER, sizeof(word), word, GL_STATIC_DRAW);
        glGenTextures(1, &t), glBindTexture(GL_TEXTURE_BUFFER, t), glTexBufferRange(GL_TEXTURE_BUFFER, k.fmt, b, lead * 4, 3 * 64 * 4);
        char fs[512];
        snprintf(fs, sizeof(fs), "#version 140\nuniform %ssamplerBuffer t; flat in vec4 c; out vec4 o; void main() { ivec2 p = ivec2(gl_FragCoord.xy) / 4;\n"
                                 " vec4 v = vec4(texelFetch(t, p.y * 8 + p.x)); bool ok = v.w == 1.0 && textureSize(t) == 64 && c == vec4(189, 190, 191, 1);\n"
                                 " o = vec4((v.xyz - %d.0) / 256, ok ? 1 : 0); }", k.type, k.bias);
        char vs[512];
        snprintf(vs, sizeof(vs), "#version 140\nuniform %ssamplerBuffer t; flat out vec4 c; void main() { c = vec4(texelFetch(t, 63)) - vec4(vec3(%d), 0);\n"
                                 " gl_Position = vec4(vec2(gl_VertexID & 1, gl_VertexID >> 1) * 4 - 1, 0, 1); }", k.type, k.bias);
        const GLuint p = program(vs, fs);
        glUseProgram(p), clear(), glDrawArrays(GL_TRIANGLES, 0, 3), read();
        for (int y = 1; y < kN; y += 4)
            for (int x = 1; x < kN; x += 4) {
                const float first = static_cast<float>(3 * (y / 4 * 8 + x / 4));
                expect(x, y, first / 256, (first + 1) / 256, (first + 2) / 256);
                g_ok = g_ok && g_px[y][x][3] == 1;
            }
        glDeleteTextures(1, &t), glDeleteBuffers(1, &b), glDeleteProgram(p);
    }
}

// A plane with a slope of 1/256 for each pixel, moved by 64 slopes or by the limit if that is less
void offset_clamp(GLuint fb) {
    GLuint t, df;
    glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D, t), glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, kN, kN, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr), nearest(GL_TEXTURE_2D);
    glGenFramebuffers(1, &df), glBindFramebuffer(GL_FRAMEBUFFER, df), glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, t, 0);
    glDrawBuffer(GL_NONE), glReadBuffer(GL_NONE);
    const GLuint p = program("#version 130\nvoid main() { vec2 c = vec2(gl_VertexID & 1, gl_VertexID >> 1) * 4 - 1; gl_Position = vec4(c, c.x * 0.125 - 0.125, 1); }",
                             "#version 130\nvoid main() {}");
    static constexpr struct { GLfloat factor, clamp, moved; } kCases[] = {{0, 0, 0}, {64, 0, 0.25f}, {64, 0.125f, 0.125f}, {64, 0.5f, 0.25f}, {-64, -0.0625f, -0.0625f}, {-64, 0.125f, -0.25f}};
    glEnable(GL_DEPTH_TEST), glDepthFunc(GL_ALWAYS), glEnable(GL_POLYGON_OFFSET_FILL), glUseProgram(p);
    for (const auto& c : kCases) {
        GLfloat v = 1, z[kN][kN];
        glPolygonOffsetClamp(c.factor, 0, c.clamp), glGetFloatv(GL_POLYGON_OFFSET_CLAMP, &v), g_ok = g_ok && v == c.clamp;
        glClear(GL_DEPTH_BUFFER_BIT), glDrawArrays(GL_TRIANGLES, 0, 3);
        glReadPixels(0, 0, kN, kN, GL_DEPTH_COMPONENT, GL_FLOAT, z);
        for (int x = 1; x < kN; x += 5) {
            const float flat = 0.375f + (static_cast<float>(x) + 0.5f) / 256, want = flat + c.moved;
            if (close(z[9][x], want, 0.001f)) continue;
            printf("  factor %d, limit %d/1000, pixel %d: %d, not %d (1/1000)\n", static_cast<int>(c.factor), static_cast<int>(c.clamp * 1000), x, static_cast<int>(z[9][x] * 1000), static_cast<int>(want * 1000));
            g_ok = false;
        }
    }
    glPolygonOffset(0, 0), glDisable(GL_POLYGON_OFFSET_FILL), glDisable(GL_DEPTH_TEST), glDepthFunc(GL_LESS);
    glBindFramebuffer(GL_FRAMEBUFFER, fb), glDeleteFramebuffers(1, &df), glDeleteTextures(1, &t), glDeleteProgram(p);
}

// A quarter for each instance: in front of all planes, behind one, behind two in part only, and clipped in the middle
void cull_distances() {
    const char* vs = "#version 150\n#extension GL_ARB_cull_distance : require\nout gl_PerVertex { vec4 gl_Position; float gl_ClipDistance[1]; float gl_CullDistance[3]; }; out vec3 vc;\n"
                     "void main() { int q = gl_InstanceID; vec2 c = vec2(gl_VertexID & 1, gl_VertexID >> 1); gl_Position = vec4(vec2(q & 1, q >> 1) - 1 + c, 0.5, 1);\n"
                     " gl_ClipDistance[0] = q == 3 ? 0.5 - c.x : 1; gl_CullDistance[0] = q == 2 ? c.y - 0.5 : 1; gl_CullDistance[1] = q == 2 ? 0.5 - c.y : 1;\n"
                     " gl_CullDistance[2] = q == 1 ? -0.25 : c.x; vc = vec3(float(q + 1) / 4, 1, 0.5); }";
    const char* fs = "#version 150\n#extension GL_ARB_cull_distance : require\nin vec3 fc; in float gl_CullDistance[3]; out vec4 o; void main() { o = vec4(fc.xy, gl_CullDistance[2], 1); }";
    const char* gs = "#version 150\n#extension GL_ARB_cull_distance : require\nlayout(triangles) in; layout(triangle_strip, max_vertices = 3) out;\n"
                     "in gl_PerVertex { vec4 gl_Position; float gl_ClipDistance[1]; float gl_CullDistance[3]; } gl_in[]; in vec3 vc[]; out vec3 fc;\n"
                     "out gl_PerVertex { vec4 gl_Position; float gl_ClipDistance[1]; float gl_CullDistance[3]; };\n"
                     "void main() { for (int i = 0; i < 3; ++i) { gl_Position = gl_in[i].gl_Position; gl_ClipDistance[0] = gl_in[i].gl_ClipDistance[0];\n"
                     " for (int k = 0; k < 3; ++k) gl_CullDistance[k] = gl_in[i].gl_CullDistance[k]; fc = vc[i]; EmitVertex(); } }";
    const char* plain = "#version 150\n#extension GL_ARB_cull_distance : require\nin vec3 vc; in float gl_CullDistance[3]; out vec4 o; void main() { o = vec4(vc.xy, gl_CullDistance[2], 1); }";
    glEnable(GL_CLIP_DISTANCE0);
    for (int k = 0; k < 2; ++k) {
        const GLuint p = k ? program(vs, fs, gs) : program(vs, plain);
        glUseProgram(p), clear(), glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 4), read();
        for (int y = 2; y < 16; y += 11)
            for (int x = 2; x < 16; x += 11) {
                const float c = (static_cast<float>(x) + 0.5f) / 16;
                expect(x, y, 0.25f, 1, c), expect(x + 16, y, 0, 0, 0), expect(x, y + 16, 0.75f, 1, c);
                expect(x + 16, y + 16, x < 8 ? 1 : 0, x < 8 ? 1 : 0, x < 8 ? c : 0);
            }
        glDeleteProgram(p);
    }
    glDisable(GL_CLIP_DISTANCE0);
}

void feedback() {
    // Feedback objects: paused, resumed and drawn without a count
    const GLuint p = glCreateProgram();
    attach(p, GL_VERTEX_SHADER, "#version 150\nout vec2 at; void main() { at = vec2(gl_VertexID & 1, gl_VertexID >> 1) - 1; gl_Position = vec4(0); }");
    const char* names[1] = {"at"};
    glTransformFeedbackVaryings(p, 1, names, GL_INTERLEAVED_ATTRIBS), link(p);
    const GLuint q = program("#version 130\nin vec2 pos; void main() { gl_Position = vec4(pos, 0.5, 1); }", "#version 130\nout vec4 o; void main() { o = vec4(0.5, 1, 0.25, 1); }");
    GLuint b, fb;
    glGenBuffers(1, &b), glGenTransformFeedbacks(1, &fb), glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, fb);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, b), glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 1024, nullptr, GL_DYNAMIC_COPY);
    glEnable(GL_RASTERIZER_DISCARD);
    glUseProgram(p), glBeginTransformFeedback(GL_POINTS), glDrawArrays(GL_POINTS, 0, 3);
    glPauseTransformFeedback(), glDrawArrays(GL_POINTS, 5, 9), glResumeTransformFeedback();
    glDrawArrays(GL_POINTS, 1, 3), glEndTransformFeedback();
    glDisable(GL_RASTERIZER_DISCARD);
    glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0);
    const GLuint loc = static_cast<GLuint>(glGetAttribLocation(q, "pos"));
    glBindBuffer(GL_ARRAY_BUFFER, b), glVertexAttribPointer(loc, 2, GL_FLOAT, GL_FALSE, 0, nullptr), glEnableVertexAttribArray(loc);
    glUseProgram(q), clear(), glDrawTransformFeedback(GL_TRIANGLES, fb), read();
    expect(3, 3, 0.5f, 1, 0.25f), expect(12, 12, 0.5f, 1, 0.25f), expect(20, 5, 0, 0, 0), expect(5, 20, 0, 0, 0);
    // Two draws append into a range with room for two complete records
    // and half a third. The unused part and both guards must survive.
    glDisableVertexAttribArray(loc);
    GLfloat data[] = {7, 7, 7, 7, 7, 7, 7};
    glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, fb);
    glBufferData(GL_ARRAY_BUFFER, sizeof(data), data, GL_DYNAMIC_COPY);
    glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, b, 4, 20);
    GLuint query, written = 0;
    glGenQueries(1, &query);
    glEnable(GL_RASTERIZER_DISCARD), glUseProgram(p);
    glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, query);
    glBeginTransformFeedback(GL_POINTS);
    glDrawArrays(GL_POINTS, 0, 1), glDrawArrays(GL_POINTS, 1, 3);
    glEndTransformFeedback(), glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
    glGetQueryObjectuiv(query, GL_QUERY_RESULT, &written);
    glGetBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(data), data);
    g_ok = g_ok && written == 2 && data[0] == 7 && data[1] == -1 && data[2] == -1 &&
           data[3] == 0 && data[4] == -1 && data[5] == 7 && data[6] == 7;
    glDisable(GL_RASTERIZER_DISCARD), glDeleteQueries(1, &query);
    glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0);
    glDeleteTransformFeedbacks(1, &fb), glDeleteBuffers(1, &b), glDeleteProgram(p), glDeleteProgram(q);
}

void sample_shading(GLuint fb) {
    GLint max = 0;
    glGetIntegerv(GL_MAX_SAMPLES, &max);
    if (max < 2) return;
    GLuint ms, rb;
    glGenFramebuffers(1, &ms), glBindFramebuffer(GL_FRAMEBUFFER, ms);
    glGenRenderbuffers(1, &rb), glBindRenderbuffer(GL_RENDERBUFFER, rb), glRenderbufferStorageMultisample(GL_RENDERBUFFER, max < 4 ? max : 4, GL_RGBA16F, kN, kN);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    GLint n = 0;
    glGetIntegerv(GL_SAMPLES, &n);
    // Samples of different colours, and one left out by the mask
    const GLuint p = program(kVs, "#version 130\n#extension GL_ARB_sample_shading : require\nuniform int skip; out vec4 o;\n"
                                  "void main() { o = vec4(gl_SampleID, gl_SamplePosition.x, 1, 1); gl_SampleMask[0] = gl_SampleID == skip ? 0 : -1; }");
    float mean = 0, sum = 0;
    for (GLint i = 0; i < n; ++i) {
        GLfloat v[2];
        glGetMultisamplefv(GL_SAMPLE_POSITION, static_cast<GLuint>(i), v), mean += v[0] / static_cast<float>(n), sum += static_cast<float>(i) / static_cast<float>(n);
    }
    glUseProgram(p);
    for (int k = 0; k < 2; ++k) {
        glBindFramebuffer(GL_FRAMEBUFFER, ms), glUniform1i(glGetUniformLocation(p, "skip"), k ? n - 1 : -1);
        clear(), draw();
        glBindFramebuffer(GL_READ_FRAMEBUFFER, ms), glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb);
        glBlitFramebuffer(0, 0, kN, kN, 0, 0, kN, kN, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, fb), read();
        if (k) g_ok = g_ok && close(g_px[7][7][2], 1 - 1 / static_cast<float>(n), 0.01f) && close(g_px[7][7][0], sum - static_cast<float>(n - 1) / static_cast<float>(n), 0.01f);
        else expect(7, 7, sum, mean, 1, 0.01f);
    }
    glDeleteFramebuffers(1, &ms), glDeleteRenderbuffers(1, &rb), glDeleteProgram(p);
}

// Derivatives of a centroid input at the edges of slanted triangles, beside the same input without centroid. The input is the
// position in the window, so the latter is 1, and the former is off by the distance of two centroids, less than a pixel.
// The software pipe draws a pass at each sample, so there it is exact.
void centroid_inputs(GLuint fb) {
    GLint max = 0, n = 0;
    glGetIntegerv(GL_MAX_SAMPLES, &max);
    if (max < 4) return;
    GLuint ms, rb;
    glGenFramebuffers(1, &ms), glBindFramebuffer(GL_FRAMEBUFFER, ms);
    glGenRenderbuffers(1, &rb), glBindRenderbuffer(GL_RENDERBUFFER, rb), glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA16F, kN, kN);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    glGetIntegerv(GL_SAMPLES, &n);
    const GLuint p = program("#version 130\nuniform float turn; centroid out vec2 c; out vec2 v;\n"
                             "void main() { float a = turn + 2.0 * float(gl_VertexID); vec2 at = 0.9 * vec2(cos(a), sin(a)); c = v = (at + 1.0) * 16.0; gl_Position = vec4(at, 0, 1); }",
                             "#version 130\ncentroid in vec2 c; in vec2 v; out vec4 o;\n"
                             "void main() { o = vec4(dFdx(c.x), dFdy(c.y), dFdx(v.x) * dFdy(v.y), 1); }");
    glUseProgram(p);
    float worst = 0, plain = 0;
    int edges = 0;
    for (int k = 0; k < 16; ++k) {
        glBindFramebuffer(GL_FRAMEBUFFER, ms), glUniform1f(glGetUniformLocation(p, "turn"), 0.13f * static_cast<float>(k));
        clear(), glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, ms), glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb);
        glBlitFramebuffer(0, 0, kN, kN, 0, 0, kN, kN, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, fb), read();
        for (const auto& row : g_px)
            for (const auto& px : row) {
                if (px[3] < 0.2f) continue; // no sample covered
                edges += px[3] < 0.9f;
                for (int c = 0; c < 3; ++c) {
                    const float off = px[c] / px[3] - 1, d = off < 0 ? -off : off;
                    float& w = c < 2 ? worst : plain;
                    if (!(d <= w)) w = d < 1000 ? d : 1000; // also for NaN
                }
            }
    }
    g_ok = g_ok && n == 4 && edges > 500 && worst < 1 && plain < 0.01f;
    printf("  %d samples, %d edge pixels, centroid off by %d/1000, without by %d/1000\n", n, edges, static_cast<int>(worst * 1000), static_cast<int>(plain * 1000));
    glDeleteFramebuffers(1, &ms), glDeleteRenderbuffers(1, &rb), glDeleteProgram(p);
}

void viewports(GLuint fb) {
    // One triangle of the geometry shader per viewport, the last one cut by its own scissor
    const GLuint p = program(kVs, "#version 150\nflat in vec3 c; out vec4 o; void main() { o = vec4(c, 1); }",
                             "#version 150\n#extension GL_ARB_viewport_array : require\nlayout(triangles) in; layout(triangle_strip, max_vertices = 12) out; flat out vec3 c;\n"
                             "void main() { for (int v = 0; v < 4; ++v) { for (int i = 0; i < 3; ++i) { gl_ViewportIndex = v; c = vec3(float(v + 1) / 4, 0.5, gl_in[i].gl_Position.z); gl_Position = gl_in[i].gl_Position; EmitVertex(); } EndPrimitive(); } }");
    for (int v = 0; v < 4; ++v)
        glViewportIndexedf(static_cast<GLuint>(v), static_cast<float>(16 * (v & 1)), static_cast<float>(16 * (v >> 1)), 16, 16);
    glScissorIndexed(3, 16, 16, 8, 16), glEnableIndexedEXT(GL_SCISSOR_TEST, 3);
    glUseProgram(p), clear(), draw(), read();
    expect(8, 8, 0.25f, 0.5f, 0.5f), expect(24, 8, 0.5f, 0.5f, 0.5f), expect(8, 24, 0.75f, 0.5f, 0.5f), expect(20, 24, 1, 0.5f, 0.5f), expect(28, 24, 0, 0, 0);
    glDisableIndexedEXT(GL_SCISSOR_TEST, 3), glViewport(0, 0, kN, kN), glDeleteProgram(p);
    if (!has("GL_ARB_fragment_layer_viewport")) return;
    // The fragment shader reads the layer that it draws to
    GLuint t, lf;
    glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D_ARRAY, t), glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA16F, kN, kN, 3, 0, GL_RGBA, GL_FLOAT, nullptr), nearest(GL_TEXTURE_2D_ARRAY);
    glGenFramebuffers(1, &lf), glBindFramebuffer(GL_FRAMEBUFFER, lf), glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t, 0);
    const GLuint l = program(kVs, "#version 150\n#extension GL_ARB_fragment_layer_viewport : require\nout vec4 o; void main() { o = vec4(float(gl_Layer) / 4, float(gl_ViewportIndex) / 4, 1, 1); }",
                             "#version 150\n#extension GL_ARB_viewport_array : require\nlayout(triangles) in; layout(triangle_strip, max_vertices = 9) out;\n"
                             "void main() { for (int v = 0; v < 3; ++v) { for (int i = 0; i < 3; ++i) { gl_Layer = v; gl_ViewportIndex = 2 - v; gl_Position = gl_in[i].gl_Position; EmitVertex(); } EndPrimitive(); } }");
    glUseProgram(l), clear(), draw();
    for (int i = 0; i < 3; ++i) {
        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t, 0, i), read();
        expect(13, 21, static_cast<float>(i) / 4, static_cast<float>(2 - i) / 4, 1);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fb), glDeleteFramebuffers(1, &lf), glDeleteTextures(1, &t), glDeleteProgram(l);
}

// The vertex shader picks one of 16 viewports for each instance, each with its scissor, and the layer
void vertex_layers(GLuint fb) {
    const GLuint p = program("#version 150\n#extension GL_AMD_vertex_shader_viewport_index : require\n#extension GL_AMD_vertex_shader_layer : require\nflat out vec3 c;\n"
                             "void main() { int v = gl_InstanceID; gl_ViewportIndex = v; gl_Layer = v % 3; c = vec3(float(v + 1) / 16, float(v % 3 + 1) / 4, 1);\n"
                             " gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1, 0, 1); }",
                             "#version 150\nflat in vec3 c; out vec4 o; void main() { o = vec4(c, 1); }");
    GLuint t, lf;
    glGenTextures(1, &t), glBindTexture(GL_TEXTURE_2D_ARRAY, t), glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA16F, kN, kN, 3, 0, GL_RGBA, GL_FLOAT, nullptr), nearest(GL_TEXTURE_2D_ARRAY);
    glGenFramebuffers(1, &lf), glBindFramebuffer(GL_FRAMEBUFFER, lf), glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t, 0);
    for (int v = 0; v < 16; ++v) {
        const int x = 8 * (v & 3), y = 8 * (v >> 2);
        glViewportIndexedf(static_cast<GLuint>(v), static_cast<float>(x), static_cast<float>(y), 8, 8);
        glScissorIndexed(static_cast<GLuint>(v), x, y, v & 1 ? 4 : 8, 8);
    }
    glUseProgram(p), clear(), glEnable(GL_SCISSOR_TEST);
    glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 16), glDisable(GL_SCISSOR_TEST);
    for (int l = 0; l < 3; ++l) {
        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t, 0, l), read();
        for (int v = 0; v < 16; ++v)
            for (int k = 0; k < 2; ++k) {
                const bool hit = v % 3 == l && !(k && v & 1);
                expect(8 * (v & 3) + 2 + 4 * k, 8 * (v >> 2) + 5, hit ? static_cast<float>(v + 1) / 16 : 0, hit ? static_cast<float>(l + 1) / 4 : 0, hit);
            }
    }
    glViewport(0, 0, kN, kN), glScissor(0, 0, kN, kN);
    glBindFramebuffer(GL_FRAMEBUFFER, fb), glDeleteFramebuffers(1, &lf), glDeleteTextures(1, &t), glDeleteProgram(p);
}

// A quad, triangles and lines of evaluation shaders with and without a control shader, and what they count
void tessellation() {
#define TESS_HEAD "#version 150\n#extension GL_ARB_tessellation_shader : require\n"
    const char* const fs = "#version 150\nin vec3 c; out vec4 o; void main() { o = vec4(c, 1); }";
    const char* const vs = "#version 150\nvoid main() { gl_Position = vec4(gl_VertexID & 1, gl_VertexID >> 1 & 1, 0.25, 1) * vec4(2, 2, 1, 1) - vec4(1, 1, 0, 0); }";
    auto build = [&](const char* tc, const char* te, const char* gs = nullptr, const char* record = nullptr) {
        const GLuint p = glCreateProgram();
        attach(p, GL_VERTEX_SHADER, vs), attach(p, GL_TESS_EVALUATION_SHADER, te), attach(p, GL_FRAGMENT_SHADER, fs);
        if (tc) attach(p, GL_TESS_CONTROL_SHADER, tc);
        if (gs) attach(p, GL_GEOMETRY_SHADER, gs);
        if (record) glTransformFeedbackVaryings(p, 1, &record, GL_INTERLEAVED_ATTRIBS);
        return link(p);
    };
    const GLuint quad = build(TESS_HEAD "layout(vertices = 4) out; uniform float level; out vec2 at[]; patch out float tint;\n"
                                        "void main() { gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position; at[gl_InvocationID] = gl_in[gl_InvocationID].gl_Position.xy * 0.5 + 0.5;\n"
                                        "  barrier(); if (gl_InvocationID == 0) { tint = at[3].x * 0.5 + gl_PrimitiveID; gl_TessLevelOuter = float[4](level, level + 1, level + 2, level + 3); gl_TessLevelInner = float[2](level, level + 4); } }",
                              TESS_HEAD "layout(quads, fractional_odd_spacing, ccw) in; in vec2 at[]; patch in float tint; out vec3 c;\n"
                                        "vec4 mid(vec4 a, vec4 b, vec4 d, vec4 e) { return mix(mix(a, b, gl_TessCoord.x), mix(d, e, gl_TessCoord.x), gl_TessCoord.y); }\n"
                                        "void main() { gl_Position = mid(gl_in[0].gl_Position, gl_in[1].gl_Position, gl_in[2].gl_Position, gl_in[3].gl_Position);\n"
                                        "  c = vec3(mid(at[0].xyxy, at[1].xyxy, at[2].xyxy, at[3].xyxy).xy, tint); }");
    glPatchParameteri(GL_PATCH_VERTICES, 4), glUseProgram(quad), glEnable(GL_CULL_FACE);
    for (float level = 1; level < 12; level += 2.6f) { // every pixel once whatever the levels are, also at the edges
        glUniform1f(glGetUniformLocation(quad, "level"), level), glEnable(GL_BLEND), glBlendFunc(GL_ONE, GL_ONE);
        clear(), glDrawArrays(GL_PATCHES, 0, 4), glDisable(GL_BLEND), read();
        for (int y = 0; y < kN; y += 3)
            for (int x = 0; x < kN; x += 3) expect(x, y, (static_cast<float>(x) + 0.5f) / kN, (static_cast<float>(y) + 0.5f) / kN, 0.5f, 0.01f);
    }
    // Default levels, the other winding, and the counts of every domain
    const char* const tri = TESS_HEAD "layout(triangles, cw) in; out vec3 c; void main() { c = gl_TessCoord; gl_Position = gl_TessCoord.x * gl_in[0].gl_Position + gl_TessCoord.y * gl_in[1].gl_Position + gl_TessCoord.z * gl_in[2].gl_Position; }";
    const GLuint flat = build(nullptr, tri), lines = build(nullptr, TESS_HEAD "layout(isolines) in; out vec3 c; void main() { c = gl_Position.xyz = gl_TessCoord; }"),
                 points = build(nullptr, TESS_HEAD "layout(quads, point_mode) in; out vec3 c; void main() { c = gl_Position.xyz = gl_TessCoord; }"),
                 behind = build(nullptr, tri, "#version 150\nlayout(triangles) in; layout(points, max_vertices = 2) out; out vec3 c;\n"
                                              "void main() { gl_Position = vec4(0); c = gl_in[0].gl_Position.xyz; EmitVertex(); c = vec3(gl_PrimitiveIDIn); EmitVertex(); }", "c");
    const GLfloat outer[4] = {2, 3, 2, 2}, inner[2] = {2, 2};
    glPatchParameterfv(GL_PATCH_DEFAULT_OUTER_LEVEL, outer), glPatchParameterfv(GL_PATCH_DEFAULT_INNER_LEVEL, inner);
    GLuint b, q;
    glGenBuffers(1, &b), glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, b), glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 4096, nullptr, GL_DYNAMIC_COPY);
    glGenQueries(1, &q);
    auto count = [&](GLuint p, GLsizei n, GLuint want) {
        GLuint got = 0;
        if (p) glUseProgram(p);
        glBeginQuery(GL_PRIMITIVES_GENERATED, q), glDrawArrays(GL_PATCHES, 0, n), glEndQuery(GL_PRIMITIVES_GENERATED);
        glGetQueryObjectuiv(q, GL_QUERY_RESULT, &got);
        if (got != want) printf("  %u primitives, not %u\n", got, want), g_ok = false;
    };
    count(lines, 4, 6), count(points, 4, 8 + 2); // 2 lines of 3 parts; 9 edge points as one edge has 3 parts, and the centre
    glPatchParameteri(GL_PATCH_VERTICES, 3), clear(), glFrontFace(GL_CW), count(flat, 5, 7), glFrontFace(GL_CCW), read();
    expect(2, 2, 1 - 5.0f / kN, 2.5f / kN, 2.5f / kN, 0.01f), expect(kN - 2, kN - 2, 0, 0, 0);
    glUseProgram(behind), glBeginTransformFeedback(GL_POINTS), count(0, 6, 28), glEndTransformFeedback();
    GLfloat id[6] = {};
    glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 27 * 12, 12, id);
    if (id[0] != 1) printf("  patch %d, not 1\n", static_cast<int>(id[0])), g_ok = false;
    const GLfloat one[4] = {1, 1, 1, 1};
    glPatchParameterfv(GL_PATCH_DEFAULT_OUTER_LEVEL, one), glPatchParameterfv(GL_PATCH_DEFAULT_INNER_LEVEL, one), glDisable(GL_CULL_FACE);
    glDeleteBuffers(1, &b), glDeleteQueries(1, &q), glDeleteProgram(quad), glDeleteProgram(flat), glDeleteProgram(lines), glDeleteProgram(points), glDeleteProgram(behind);
}

// Vertex streams, interpolation at an offset and units picked by a uniform
void gpu_shader5() {
#define GS5_HEAD "#version 150\n#extension GL_ARB_gpu_shader5 : require\n"
    const GLuint p = glCreateProgram();
    attach(p, GL_VERTEX_SHADER, "#version 150\nflat out int id; void main() { id = gl_VertexID; gl_Position = vec4(0); }");
    attach(p, GL_GEOMETRY_SHADER, GS5_HEAD "layout(points, invocations = 2) in; layout(points, max_vertices = 4) out;\n"
                                           "flat in int id[]; layout(stream = 0) out float a; layout(stream = 1) out float b; layout(stream = 2) out float c;\n"
                                           "void main() { a = id[0] * 2 + gl_InvocationID; EmitStreamVertex(0); EndStreamPrimitive(0);\n"
                                           "  for (int i = 0; i < 2; ++i) { b = 100 + id[0] * 4 + gl_InvocationID * 2 + i; EmitStreamVertex(1); EndStreamPrimitive(1); }\n"
                                           "  if (id[0] > 0) { c = 1; EmitStreamVertex(2); EndStreamPrimitive(2); } }");
    const char* names[3] = {"a", "gl_NextBuffer", "b"};
    glTransformFeedbackVaryings(p, 3, names, GL_INTERLEAVED_ATTRIBS), link(p);
    GLuint b[2], q[3], made[3] = {0, 0, 0};
    glGenBuffers(2, b), glGenQueries(3, q);
    for (GLuint i = 0; i < 2; ++i) glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, i, b[i]), glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 64, nullptr, GL_DYNAMIC_COPY);
    for (GLuint i = 0; i < 2; ++i) glBeginQueryIndexed(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, i, q[i]);
    glBeginQueryIndexed(GL_PRIMITIVES_GENERATED, 2, q[2]); // nothing of stream 2 is captured
    glEnable(GL_RASTERIZER_DISCARD);
    glUseProgram(p), glBeginTransformFeedback(GL_POINTS), glDrawArrays(GL_POINTS, 0, 3), glEndTransformFeedback();
    glDisable(GL_RASTERIZER_DISCARD);
    glEndQueryIndexed(GL_PRIMITIVES_GENERATED, 2), glGetQueryObjectuiv(q[2], GL_QUERY_RESULT, &made[2]);
    if (made[2] != 4) printf("  stream 2: %u primitives, not 4\n", made[2]), g_ok = false;
    for (GLuint i = 0; i < 2; ++i) {
        GLfloat v[12] = {};
        const GLuint n = i ? 12 : 6;
        glEndQueryIndexed(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, i), glGetQueryObjectuiv(q[i], GL_QUERY_RESULT, &made[i]);
        glBindBuffer(GL_COPY_READ_BUFFER, b[i]), glGetBufferSubData(GL_COPY_READ_BUFFER, 0, n * 4, v);
        bool ok = made[i] == n;
        for (GLuint k = 0; k < n; ++k) ok = ok && v[k] == static_cast<GLfloat>(i * 100 + k);
        if (!ok) printf("  stream %u: %u primitives, first %g %g\n", i, made[i], static_cast<double>(v[0]), static_cast<double>(v[1])), g_ok = false;
    }
    const GLuint f = program("#version 150\nout float x; void main() { gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1, 0.5, 1); x = gl_Position.x * 16; }",
                             GS5_HEAD "in float x; struct S { sampler2D t; float k; }; uniform S s[2]; uniform int n; out vec4 o;\n"
                                      "void main() { o = vec4(interpolateAtOffset(x, vec2(0.25, 0)) - x, texture(s[n].t, vec2(0.5)).r * s[n].k, ldexp(0.75, n) / 2, 1); }");
    GLuint t[2];
    glGenTextures(2, t), glUseProgram(f);
    for (GLuint i = 0; i < 2; ++i) {
        const GLfloat c[4] = {i ? 0.5f : 1.0f, 0, 0, 1};
        glActiveTexture(GL_TEXTURE0 + i), glBindTexture(GL_TEXTURE_2D, t[i]), glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 1, 0, GL_RGBA, GL_FLOAT, c), nearest(GL_TEXTURE_2D);
        glUniform1i(glGetUniformLocation(f, i ? "s[1].t" : "s[0].t"), static_cast<GLint>(i)), glUniform1f(glGetUniformLocation(f, i ? "s[1].k" : "s[0].k"), i ? 0.5f : 1.0f);
    }
    for (int n = 0; n < 2; ++n) {
        glUniform1i(glGetUniformLocation(f, "n"), n), clear(), draw(), read();
        expect(9, 20, 0.25f, n ? 0.25f : 1, n ? 0.75f : 0.375f);
    }
    glActiveTexture(GL_TEXTURE0), glDeleteTextures(2, t), glDeleteBuffers(2, b), glDeleteQueries(3, q), glDeleteProgram(p), glDeleteProgram(f);
}

// Functions that uniforms select per stage, with arguments, results and an array
void subroutines() {
#define SUB_HEAD "#version 150\n#extension GL_ARB_shader_subroutine : require\n"
    const GLuint p = program(SUB_HEAD "subroutine vec2 P(vec2 p); subroutine(P) vec2 keep(vec2 p) { return p; } subroutine(P) vec2 left(vec2 p) { return vec2(min(p.x, 0.0), p.y); }\n"
                                      "subroutine uniform P place; void main() { gl_Position = vec4(place(vec2(gl_VertexID & 1, gl_VertexID >> 1) * 2 - 1), 0.5, 1); }",
                             SUB_HEAD "subroutine void F(inout vec4 c, float k);\n"
                                      "subroutine(F) void red(inout vec4 c, float k) { c.r += k; }\nsubroutine(F) void green(inout vec4 c, float k) { c.g += k; }\n"
                                      "subroutine(F) void swap(inout vec4 c, float k) { c = c.gbra * k; }\n"
                                      "subroutine uniform F f[3]; out vec4 o; void main() { o = vec4(0, 0, 0, 1); for (int i = 0; i < 3; ++i) f[i](o, 0.25 * (i + 1)); }");
    GLuint id[3];
    const char* names[3] = {"red", "green", "swap"};
    for (int i = 0; i < 3; ++i) id[i] = glGetSubroutineIndex(p, GL_FRAGMENT_SHADER, names[i]);
    glUseProgram(p);
    static const int pick[4][3] = {{0, 0, 0}, {0, 1, 1}, {1, 0, 2}, {2, 1, 0}};
    static const GLfloat want[4][3] = {{1.5f, 0, 0}, {0.25f, 1.25f, 0}, {0.1875f, 0, 0.375f}, {0.75f, 0.5f, 0}};
    for (int k = 0; k < 4; ++k) {
        const GLuint sel[3] = {id[pick[k][0]], id[pick[k][1]], id[pick[k][2]]}, half = glGetSubroutineIndex(p, GL_VERTEX_SHADER, k & 1 ? "left" : "keep");
        glUniformSubroutinesuiv(GL_FRAGMENT_SHADER, 3, sel), glUniformSubroutinesuiv(GL_VERTEX_SHADER, 1, &half);
        clear(), glDrawArrays(GL_TRIANGLE_STRIP, 0, 4), read();
        expect(9, 20, want[k][0], want[k][1], want[k][2]);
        if (k & 1) expect(25, 20, 0, 0, 0);
        else expect(25, 20, want[k][0], want[k][1], want[k][2]);
    }
    glDeleteProgram(p);
}

// Every primitive with restart indices against a draw for each run: pixels, then what a geometry shader gets
void primitive_restart() {
    static const GLuint index[] = {3, 9, 14, 6, 1, 99, 12, 2, 99, 99, 8, 15, 4, 10, 7, 0, 13, 5, 99, 11, 3, 6, 9, 14, 2, 8, 12, 1, 4, 99, 7, 5, 10, 0, 15, 13, 11};
    constexpr GLsizei n = sizeof index / sizeof *index;
    const GLuint flat = program("#version 130\nflat out vec4 c; void main() { int i = gl_VertexID; c = vec4(i & 3, i >> 2 & 3, i >> 1 & 3, 3) / 3 * 0.9 + 0.1;\n"
                                "  gl_Position = vec4(vec2(i * 7 % 16, i * 11 % 17) / 8 - 1, 0, 1); }",
                                "#version 130\nflat in vec4 c; out vec4 o; void main() { o = c; }");
    GLuint ib, to, q;
    glGenBuffers(1, &ib), glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib), glGenBuffers(1, &to), glGenQueries(1, &q);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, to), glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 4096, nullptr, GL_DYNAMIC_COPY);
    static const GLenum type[] = {GL_UNSIGNED_BYTE, GL_UNSIGNED_SHORT, GL_UNSIGNED_INT};
    // The indices with one of two restart indices, from the second one on
    auto fill = [&](int size, GLuint cut) {
        static GLubyte raw[(n + 1) * 4];
        for (GLsizei i = 0; i < n; ++i) {
            const GLuint v = index[i] == 99 ? cut : index[i];
            const GLushort s = static_cast<GLushort>(v);
            if (size == 1) raw[i + 1] = static_cast<GLubyte>(v);
            else if (size == 2) memcpy(raw + (i + 1) * 2, &s, 2);
            else memcpy(raw + (i + 1) * 4, &v, 4);
        }
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (n + 1) * size, raw, GL_DYNAMIC_DRAW), glPrimitiveRestartIndex(cut);
    };
    auto whole = [&](GLenum mode, int t) {
        glEnable(GL_PRIMITIVE_RESTART), glDrawElements(mode, n, type[t], reinterpret_cast<const void*>(size_t{1} << t)), glDisable(GL_PRIMITIVE_RESTART);
    };
    auto runs = [&](GLenum mode, int t) {
        for (GLsizei i = 0, at = 0; i <= n; ++i)
            if (i == n || index[i] == 99) {
                if (i > at) glDrawElements(mode, i - at, type[t], reinterpret_cast<const void*>(static_cast<size_t>(at + 1) << t));
                at = i + 1;
            }
    };
    auto each = [&](auto&& test) { // types, restart indices and provoking vertices
        for (int k = 0; k < 12; ++k) {
            const int t = k % 3, size = 1 << t;
            fill(size, k / 3 & 1 ? 77 : size == 4 ? ~0u : (1u << 8 * size) - 1);
            glProvokingVertexEXT(k / 6 ? GL_FIRST_VERTEX_CONVENTION : GL_LAST_VERTEX_CONVENTION);
            test(t, k);
        }
    };
    static Image want;
    static const GLenum drawn[] = {GL_POINTS, GL_LINES, GL_LINE_LOOP, GL_LINE_STRIP, GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN, GL_QUADS, GL_QUAD_STRIP, GL_POLYGON};
    for (const GLenum mode : drawn)
        each([&](int t, int k) {
            glUseProgram(flat), clear(), runs(mode, t), read(), memcpy(want, g_px, sizeof want);
            clear(), whole(mode, t), read();
            int bad = 0, lit = 0;
            for (int i = 0; i < kN * kN * 4; ++i) bad += want[0][0][i] != g_px[0][0][i], lit += want[0][0][i] > 0;
            if (bad || !lit) printf("  mode %x, case %d: %d of %d values differ\n", mode, k, bad, lit), g_ok = false;
        });
    static const struct {
        const char* in;
        GLenum mode[3];
    } geometry[] = {{"points", {GL_POINTS}}, {"lines", {GL_LINES, GL_LINE_LOOP, GL_LINE_STRIP}}, {"triangles", {GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN}},
                    {"lines_adjacency", {GL_LINES_ADJACENCY, GL_LINE_STRIP_ADJACENCY}}, {"triangles_adjacency", {GL_TRIANGLES_ADJACENCY, GL_TRIANGLE_STRIP_ADJACENCY}}};
    glEnable(GL_RASTERIZER_DISCARD);
    for (const auto& g : geometry) {
        char src[512];
        snprintf(src, sizeof src, "#version 150\nlayout(%s) in; layout(points, max_vertices = 1) out; flat in int v[]; flat out ivec4 a, b;\n"
                 "void main() { a = b = ivec4(-1); for (int i = 0; i < v.length(); ++i) if (i < 4) a[i] = v[i]; else b[i - 4] = v[i];\n"
                 "  b.w = gl_PrimitiveIDIn; gl_Position = vec4(0); EmitVertex(); }", g.in);
        const GLuint p = glCreateProgram();
        attach(p, GL_VERTEX_SHADER, "#version 150\nflat out int v; void main() { v = gl_VertexID; gl_Position = vec4(0); }"), attach(p, GL_GEOMETRY_SHADER, src);
        const char* names[2] = {"a", "b"};
        glTransformFeedbackVaryings(p, 2, names, GL_INTERLEAVED_ATTRIBS), link(p), glUseProgram(p);
        for (size_t m = 0; m < 3 && (!m || g.mode[m]); ++m)
            each([&](int t, int k) {
                static GLint out[2][64][8];
                GLuint made[2] = {};
                for (int pass = 0; pass < 2; ++pass) {
                    glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, q), glBeginTransformFeedback(GL_POINTS);
                    pass ? whole(g.mode[m], t) : runs(g.mode[m], t);
                    glEndTransformFeedback(), glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN), glGetQueryObjectuiv(q, GL_QUERY_RESULT, &made[pass]);
                    glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sizeof out[0], out[pass]);
                }
                int bad = made[0] != made[1];
                for (GLuint i = 0; i < made[0] && i < 64; ++i) out[0][i][7] = static_cast<GLint>(i), bad += memcmp(out[0][i], out[1][i], sizeof out[0][i]) != 0;
                if (bad || !made[0]) printf("  %s from mode %x, case %d: %d differ, %u of %u primitives\n", g.in, g.mode[m], k, bad, made[1], made[0]), g_ok = false;
            });
        glDeleteProgram(p);
    }
    glDisable(GL_RASTERIZER_DISCARD), glProvokingVertexEXT(GL_LAST_VERTEX_CONVENTION), glPrimitiveRestartIndex(0);
    glDeleteBuffers(1, &ib), glDeleteBuffers(1, &to), glDeleteQueries(1, &q), glDeleteProgram(flat);
}

// State created, filled and read without a binding
void direct_state() {
    static GLfloat texel[8][8][4];
    for (int i = 0; i < 64; ++i) texel[i / 8][i % 8][0] = static_cast<float>(i) / 64, texel[i / 8][i % 8][1] = 1, texel[i / 8][i % 8][2] = 0.5f;
    GLuint t, f, u;
    glCreateTextures(GL_TEXTURE_2D, 1, &t), glTextureStorage2D(t, 1, GL_RGBA16F, 8, 8), glTextureSubImage2D(t, 0, 0, 0, 8, 8, GL_RGBA, GL_FLOAT, texel);
    glCreateFramebuffers(1, &f), glNamedFramebufferTexture(f, GL_COLOR_ATTACHMENT0, t, 0);
    const GLfloat v[4] = {0.25f, 0.5f, 0.75f, 1};
    glCreateBuffers(1, &u), glNamedBufferData(u, 16, v, GL_STATIC_DRAW), glBindBuffersBase(GL_UNIFORM_BUFFER, 0, 1, &u);
    const GLuint p = program(kVs, "#version 150\nlayout(std140) uniform B { vec4 v; }; uniform sampler2D t; out vec4 o;\n"
                                  "void main() { ivec2 c = ivec2(gl_FragCoord.xy); o = c.y < 16 ? texelFetch(t, c / 4, 0) : v; }");
    glBindTextureUnit(0, t), glUseProgram(p), clear(), draw(), read();
    for (int x = 1; x < kN; x += 4) expect(x, 9, static_cast<float>(16 + x / 4) / 64, 1, 0.5f);
    expect(9, 20, 0.25f, 0.5f, 0.75f);
    glDeleteTextures(1, &t), glDeleteFramebuffers(1, &f), glDeleteBuffers(1, &u), glDeleteProgram(p);
}

} // namespace

void gl4_tests(void (*check)(const char* name, bool ok), bool (*skip)(const char* name, const char* why)) {
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major), glGetIntegerv(GL_MINOR_VERSION, &minor);
    const bool gl32 = major * 10 + minor >= 32;
    GLint vp[4];
    glGetIntegerv(GL_VIEWPORT, vp);
    GLuint vao, fb, tex;
    auto run = [&](const char* name, auto&& test, const char* ext = nullptr) {
        if (skip(name, !gl32 ? "no OpenGL 3.2" : !has(ext ? ext : name) ? "no such extension" : nullptr)) return;
        g_ok = true;
        glGenVertexArrays(1, &vao), glBindVertexArray(vao);
        glGenTextures(1, &tex), glBindTexture(GL_TEXTURE_2D, tex), glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, kN, kN, 0, GL_RGBA, GL_FLOAT, nullptr);
        glGenFramebuffers(1, &fb), glBindFramebuffer(GL_FRAMEBUFFER, fb), glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        glViewport(0, 0, kN, kN);
        test();
        if (const GLenum e = glGetError()) printf("  error %x\n", e), g_ok = false;
        glUseProgram(0), glBindFramebuffer(GL_FRAMEBUFFER, 0), glBindVertexArray(0);
        glDeleteFramebuffers(1, &fb), glDeleteTextures(1, &tex), glDeleteVertexArrays(1, &vao);
        check(name, g_ok);
    };
    glPushAttrib(GL_ALL_ATTRIB_BITS);
    glDisable(GL_DEPTH_TEST), glDisable(GL_SCISSOR_TEST), glDisable(GL_BLEND), glDisable(GL_CULL_FACE), glDisable(GL_STENCIL_TEST);
    while (glGetError()) {}
    run("GL_ARB_texture_view", [] { texture_view(), view_bits(); });
    run("GL_ARB_copy_image", copy_clear);
    const char* need = "GL_ARB_texture_view"; // the first missing one of all that the next two tests use
    static const char* const also[] = {"GL_ARB_copy_image", "GL_ARB_clear_texture", "GL_ARB_texture_storage_multisample",
                                       "GL_ARB_internalformat_query"};
    for (int i = 0; i < 2; ++i)
        if (has(need)) need = also[i];
    run("texels of 16 bytes", wide_texels, need);
    for (int i = 2; i < 4; ++i)
        if (has(need)) need = also[i];
    run("images with samples", [&] { sample_images(fb); }, need);
    run("GL_ARB_texture_compression_bptc", bptc);
    run("GL_ARB_enhanced_layouts", separate);
    run("GL_ARB_shader_draw_parameters", draw_parameters);
    run("GL_ARB_vertex_attrib_binding", vertex_buffers);
    run("GL_ARB_transform_feedback2", feedback);
    run("GL_ARB_texture_cube_map_array", cube_arrays);
    run("GL_ARB_cull_distance", cull_distances);
    run("GL_ARB_texture_mirror_clamp_to_edge", mirror_clamp);
    run("GL_ARB_polygon_offset_clamp", [&] { offset_clamp(fb); });
    run("GL_ARB_vertex_type_10f_11f_11f_rev", packed_floats);
    run("GL_ARB_texture_buffer_object_rgb32", buffer_rgb32);
    run("centroid inputs", [&] { centroid_inputs(fb); }, "GL_ARB_framebuffer_object");
    run("GL_ARB_sample_shading", [&] { sample_shading(fb); });
    run("GL_ARB_viewport_array", [&] { viewports(fb); });
    run("GL_AMD_vertex_shader_viewport_index", [&] { vertex_layers(fb); });
    run("GL_ARB_tessellation_shader", tessellation);
    run("GL_ARB_gpu_shader5", gpu_shader5);
    run("GL_ARB_shader_subroutine", subroutines);
    run("GL_ARB_direct_state_access", direct_state);
    run("primitive restart", primitive_restart, "GL_ARB_framebuffer_object");
    glPopAttrib();
    glViewport(vp[0], vp[1], vp[2], vp[3]);
}
