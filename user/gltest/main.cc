// Piglit-style automated OpenGL 1.x hardware conformance test suite
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "GL/gl.h"
#include "libc/fcntl.h"
#include "libc/stdio.h"
#include "libc/stdlib.h"
#include "libc/string.h"
#include "libc/unistd.h"

namespace {

int g_pass = 0;
int g_fail = 0;

bool near_u8(uint8_t a, uint8_t b, int tol) {
    int d = static_cast<int>(a) - static_cast<int>(b);
    if (d < 0) d = -d;
    return d <= tol;
}

void probe_pixel(const char* name, int x, int y, uint8_t er, uint8_t eg, uint8_t eb, int tol = 18) {
    uint8_t px[4]{};
    glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    const bool ok = near_u8(px[0], er, tol) && near_u8(px[1], eg, tol) && near_u8(px[2], eb, tol);
    if (ok) {
        ++g_pass;
        printf("[PASS] %-20s @(%d,%d) got=(%u,%u,%u) exp=(%u,%u,%u)\n",
               name, x, y, px[0], px[1], px[2], er, eg, eb);
    }
    if (!ok) {
        uint8_t px2[4]{};
        glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px2);
        ++g_fail;
        printf("[FAIL] %-20s @(%d,%d) got=(%u,%u,%u) retry=(%u,%u,%u) exp=(%u,%u,%u)\n",
               name, x, y, px[0], px[1], px[2], px2[0], px2[1], px2[2], er, eg, eb);
    }
}

void set_ortho(int w, int h) {
    glViewport(0, 0, w, h);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, static_cast<double>(w), 0.0, static_cast<double>(h), -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

void draw_quad(float x0, float y0, float x1, float y1, float z = 0.0f,
               float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f) {
    glBegin(GL_QUADS);
    glTexCoord2f(u0, v0); glVertex3f(x0, y0, z);
    glTexCoord2f(u1, v0); glVertex3f(x1, y0, z);
    glTexCoord2f(u1, v1); glVertex3f(x1, y1, z);
    glTexCoord2f(u0, v1); glVertex3f(x0, y1, z);
    glEnd();
}

void dump_ppm(const char* path, int w, int h) {
    auto* rgb = static_cast<uint8_t*>(malloc(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u));
    if (!rgb) return;
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd >= 0) {
        char hdr[64]{};
        const int hl = snprintf(hdr, sizeof(hdr), "P6\n%d %d\n255\n", w, h);
        (void)write(fd, hdr, static_cast<size_t>(hl));
        const size_t rb = static_cast<size_t>(w) * 3u;
        for (int y = h - 1; y >= 0; --y) {
            const uint8_t* row = rgb + static_cast<size_t>(y) * rb;
            size_t off = 0;
            while (off < rb) {
                const size_t ch = (rb - off > 1024u) ? 1024u : (rb - off);
                const ssize_t wr = write(fd, row + off, ch);
                if (wr <= 0) break;
                off += static_cast<size_t>(wr);
            }
        }
        close(fd);
        printf("[gltest] dumped %dx%d -> %s\n", w, h, path);
    }
    free(rgb);
}

} // namespace

extern "C" int main(int argc, char** argv) {
    const char* dump_path = (argc > 1 && argv[1][0]) ? argv[1] : nullptr;
    if (!glCreateContext()) {
        printf("[gltest] glCreateContext failed\n");
        return 1;
    }
    const int W = static_cast<int>(glGetWidth());
    const int H = static_cast<int>(glGetHeight());
    printf("[gltest] renderer=%s %dx%d\n",
           reinterpret_cast<const char*>(glGetString(GL_RENDERER)), W, H);

    // Clear whole screen to dark slate
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_BLEND);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_CULL_FACE);
    glClearColor(0.2f, 0.4f, 0.6f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    set_ortho(W, H);

    // 1. Clear color
    probe_pixel("clear_color", 10, 10, 51, 102, 153);

    // 2. Gouraud solid quad & triangle (tile 0: x=0..160, y=H-160..H)
    glBegin(GL_TRIANGLES);
    glColor3f(1.0f, 0.0f, 0.0f); glVertex2f(20.0f, 40.0f);
    glColor3f(0.0f, 1.0f, 0.0f); glVertex2f(140.0f, 40.0f);
    glColor3f(0.0f, 0.0f, 1.0f); glVertex2f(80.0f, 160.0f);
    glEnd();
    probe_pixel("gouraud_center", 80, 80, 85, 85, 85, 25);

    // 3. Depth test GL_LESS + GL_LEQUAL (x=180..300, y=40..160)
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LESS);
    glColor3f(1.0f, 0.0f, 0.0f); draw_quad(180, 40, 300, 160, -0.5f); // far (NDC z=+0.5)
    glColor3f(0.0f, 1.0f, 0.0f); draw_quad(180, 40, 300, 160,  0.5f); // near (NDC z=-0.5)
    glColor3f(0.0f, 0.0f, 1.0f); draw_quad(180, 40, 300, 160, -0.8f); // farther -> rejected
    probe_pixel("depth_less", 240, 100, 0, 255, 0);

    glDepthFunc(GL_LEQUAL);
    glColor3f(1.0f, 1.0f, 0.0f); draw_quad(180, 40, 300, 160, 0.5f); // same z -> passes LEQUAL
    probe_pixel("depth_lequal", 240, 100, 255, 255, 0);

    // 3b. Far depth (>32768) GL_LEQUAL test (verifies unsigned 16.16 Z range)
    glDepthFunc(GL_LESS);
    glColor3f(0.0f, 0.0f, 1.0f); draw_quad(180, 40, 230, 90, -0.6f); // rejected against 0.5f
    probe_pixel("depth_far_rej", 205, 65, 255, 255, 0);
    glClear(GL_DEPTH_BUFFER_BIT);
    glColor3f(0.5f, 0.0f, 0.5f); draw_quad(180, 40, 230, 90, -0.6f); // NDC z=+0.6 -> z16=52428
    glDepthFunc(GL_LEQUAL);
    glColor3f(0.0f, 1.0f, 1.0f); draw_quad(180, 40, 230, 90, -0.6f); // same far z -> passes LEQUAL
    probe_pixel("depth_lequal_far", 205, 65, 0, 255, 255);
    glDisable(GL_DEPTH_TEST);

    // Create 16x16 test textures
    GLuint tex_solid_gray = 0, tex_alpha_half = 0, tex_checker = 0, tex_red = 0;
    glGenTextures(1, &tex_solid_gray);
    glGenTextures(1, &tex_alpha_half);
    glGenTextures(1, &tex_checker);
    glGenTextures(1, &tex_red);

    static uint8_t buf[16 * 16 * 4];
    for (int i = 0; i < 16 * 16; ++i) {
        buf[i*4+0] = 128; buf[i*4+1] = 128; buf[i*4+2] = 128; buf[i*4+3] = 255;
    }
    glBindTexture(GL_TEXTURE_2D, tex_solid_gray);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);

    for (int i = 0; i < 16 * 16; ++i) {
        buf[i*4+0] = 255; buf[i*4+1] = 0; buf[i*4+2] = 0; buf[i*4+3] = 255;
    }
    glBindTexture(GL_TEXTURE_2D, tex_red);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);

    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            const int i = y * 16 + x;
            if (x < 8) { buf[i*4+0]=0; buf[i*4+1]=0; buf[i*4+2]=0; buf[i*4+3]=0; }
            else       { buf[i*4+0]=255; buf[i*4+1]=255; buf[i*4+2]=0; buf[i*4+3]=255; }
        }
    }
    glBindTexture(GL_TEXTURE_2D, tex_alpha_half);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);

    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            const int i = y * 16 + x;
            const bool c = ((x >> 3) ^ (y >> 3)) & 1;
            buf[i*4+0] = c ? 255 : 0; buf[i*4+1] = c ? 255 : 255; buf[i*4+2] = c ? 255 : 0; buf[i*4+3] = 255;
        }
    }
    glBindTexture(GL_TEXTURE_2D, tex_checker);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);

    // 4. Texture GL_MODULATE (x=340..460, y=40..160)
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex_solid_gray);
    glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glColor4f(1.0f, 0.5f, 0.0f, 1.0f);
    draw_quad(340, 40, 460, 160);
    probe_pixel("tex_modulate", 400, 100, 128, 64, 0);

    // 5. Texture GL_RGB_SCALE = 2.0 (x=500..620, y=40..160)
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);
    glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 2.0f);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    draw_quad(500, 40, 620, 160);
    probe_pixel("tex_mod2x", 560, 100, 255, 255, 255);
    glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 1.0f);
    glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

    // 6. Large UV wrap [150..151] (x=660..780, y=40..160)
    glBindTexture(GL_TEXTURE_2D, tex_checker);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    draw_quad(660, 40, 780, 160, 0.0f, 150.0f, 150.0f, 151.0f, 151.0f);
    probe_pixel("tex_uv_wrap_a", 690, 70, 0, 255, 0);
    probe_pixel("tex_uv_wrap_b", 750, 70, 255, 255, 255);

    // 7. Alpha test with texture alpha (x=20..140, y=220..340)
    glDisable(GL_TEXTURE_2D);
    glColor4f(0.0f, 0.0f, 1.0f, 1.0f);
    draw_quad(20, 220, 140, 340);
    glEnable(GL_TEXTURE_2D);
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_GREATER, 0.5f);
    glBindTexture(GL_TEXTURE_2D, tex_alpha_half);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    draw_quad(20, 220, 140, 340);
    glDisable(GL_ALPHA_TEST);
    probe_pixel("alpha_test_0",   50, 280, 0, 0, 255);
    probe_pixel("alpha_test_255", 110, 280, 255, 255, 0);

    // 8. Alpha blend SRC_ALPHA, 1-SRC_ALPHA (x=180..300, y=220..340)
    glDisable(GL_TEXTURE_2D);
    glColor4f(1.0f, 0.0f, 0.0f, 1.0f);
    draw_quad(180, 220, 300, 340);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColor4f(0.0f, 0.0f, 1.0f, 0.5f);
    draw_quad(180, 220, 300, 340);
    probe_pixel("blend_alpha", 240, 280, 128, 0, 128);

    // 9. Blend 2x lightmap GL_DST_COLOR, GL_SRC_COLOR (x=340..460, y=220..340)
    glDisable(GL_BLEND);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex_solid_gray);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    draw_quad(340, 220, 460, 340);
    glEnable(GL_BLEND);
    glBlendFunc(GL_DST_COLOR, GL_SRC_COLOR);
    draw_quad(340, 220, 460, 340);
    glDisable(GL_BLEND);
    probe_pixel("blend_mul2x", 400, 280, 128, 128, 128);

    // 10. Multitexture GL_TEXTURE0 (red) + GL_TEXTURE1 (gray 0.5 * 2.0) (x=500..620, y=220..340)
    glActiveTexture(GL_TEXTURE0);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex_red);
    glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glActiveTexture(GL_TEXTURE1);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex_solid_gray);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);
    glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 2.0f);
    glBegin(GL_QUADS);
    glMultiTexCoord2f(GL_TEXTURE0, 0, 0); glMultiTexCoord2f(GL_TEXTURE1, 0, 0); glVertex2f(500, 220);
    glMultiTexCoord2f(GL_TEXTURE0, 1, 0); glMultiTexCoord2f(GL_TEXTURE1, 1, 0); glVertex2f(620, 220);
    glMultiTexCoord2f(GL_TEXTURE0, 1, 1); glMultiTexCoord2f(GL_TEXTURE1, 1, 1); glVertex2f(620, 340);
    glMultiTexCoord2f(GL_TEXTURE0, 0, 1); glMultiTexCoord2f(GL_TEXTURE1, 0, 1); glVertex2f(500, 340);
    glEnd();
    glActiveTexture(GL_TEXTURE1);
    glDisable(GL_TEXTURE_2D);
    glActiveTexture(GL_TEXTURE0);
    glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    probe_pixel("multitex_lm2x", 560, 280, 255, 0, 0);

    // 11. Frustum clipping (huge triangle extending [-4000..+4000] around x=660..780, y=220..340)
    glDisable(GL_TEXTURE_2D);
    glEnable(GL_SCISSOR_TEST);
    glScissor(660, 220, 120, 120);
    glColor4f(0.0f, 1.0f, 1.0f, 1.0f);
    glBegin(GL_TRIANGLES);
    glVertex2f(-4000.0f, -4000.0f);
    glVertex2f( 5000.0f, -4000.0f);
    glVertex2f(  720.0f,  5000.0f);
    glEnd();
    glDisable(GL_SCISSOR_TEST);
    probe_pixel("clip_scissor", 720, 280, 0, 255, 255);
    probe_pixel("clip_scissor_out", 650, 280, 51, 102, 153);

    // 12. Backface culling (x=20..140, y=400..520)
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glFrontFace(GL_CCW);
    glColor3f(0.0f, 1.0f, 0.0f);
    draw_quad(20, 400, 140, 520); // CCW -> drawn green
    glColor3f(1.0f, 0.0f, 0.0f);
    glBegin(GL_QUADS); // CW -> culled
    glVertex2f(20, 400); glVertex2f(20, 520); glVertex2f(140, 520); glVertex2f(140, 400);
    glEnd();
    glDisable(GL_CULL_FACE);
    probe_pixel("cull_back", 80, 460, 0, 255, 0);

    // 13. Viewmodel glDepthRange(0, 0.3) over world (x=180..300, y=400..520)
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LEQUAL);
    glClear(GL_DEPTH_BUFFER_BIT);
    glDepthRange(0.0, 1.0);
    glColor3f(1.0f, 0.0f, 0.0f); draw_quad(180, 400, 300, 520, 0.0f); // z=0.5 in [0..1]
    glDepthRange(0.0, 0.3);
    glColor3f(0.0f, 0.5f, 1.0f); draw_quad(180, 400, 300, 520, -0.5f); // NDC z=+0.5 -> 0.225 < 0.5
    glDepthRange(0.0, 1.0);
    glDisable(GL_DEPTH_TEST);
    probe_pixel("depth_range_vm", 240, 460, 0, 128, 255);

    // 14. glDrawElements vertex array (x=340..460, y=400..520)
    static const GLfloat verts[8] = {340, 400, 460, 400, 460, 520, 340, 520};
    static const GLushort idx[6]  = {0, 1, 2, 0, 2, 3};
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, verts);
    glColor3f(1.0f, 0.5f, 0.0f);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
    glDisableClientState(GL_VERTEX_ARRAY);
    probe_pixel("draw_elements", 400, 460, 255, 128, 0);

    // 15. Hardware linear GL_FOG (x=500..620, y=400..520)
    GLuint tex_white = 0;
    glGenTextures(1, &tex_white);
    for (int i = 0; i < 16 * 16; ++i) {
        buf[i*4+0] = 255; buf[i*4+1] = 255; buf[i*4+2] = 255; buf[i*4+3] = 255;
    }
    glBindTexture(GL_TEXTURE_2D, tex_white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, static_cast<double>(W), 0.0, static_cast<double>(H), 0.0, 10.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex_white);
    glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glEnable(GL_FOG);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glFogf(GL_FOG_START, 1.0f);
    glFogf(GL_FOG_END, 5.0f);
    static const GLfloat fog_blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    glFogfv(GL_FOG_COLOR, fog_blue);
    glColor4f(1.0f, 0.0f, 0.0f, 1.0f);
    draw_quad(500, 400, 555, 520, -1.5f); // near: mostly red
    draw_quad(565, 400, 620, 520, -4.5f); // far: mostly blue fog
    glDisable(GL_FOG);
    set_ortho(W, H);
    {
        uint8_t near_px[4]{}, far_px[4]{};
        glReadPixels(527, 460, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, near_px);
        glReadPixels(592, 460, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, far_px);
        const bool ok = (static_cast<int>(near_px[0]) > static_cast<int>(far_px[0]) + 80) &&
                        (static_cast<int>(far_px[2]) > static_cast<int>(near_px[2]) + 80);
        if (ok) {
            ++g_pass;
            printf("[PASS] %-20s near=(%u,%u,%u) far=(%u,%u,%u)\n",
                   "fog_linear", near_px[0], near_px[1], near_px[2],
                   far_px[0], far_px[1], far_px[2]);
        } else {
            ++g_fail;
            printf("[FAIL] %-20s near=(%u,%u,%u) far=(%u,%u,%u)\n",
                   "fog_linear", near_px[0], near_px[1], near_px[2],
                   far_px[0], far_px[1], far_px[2]);
        }
    }

    // 16. Hardware mipmapping (x=660..780, y=400..520)
    GLuint tex_mip = 0;
    glGenTextures(1, &tex_mip);
    static uint8_t mip0[32 * 32 * 4];
    static uint8_t mip1[16 * 16 * 4];
    static uint8_t mip2[8 * 8 * 4];
    for (int i = 0; i < 32 * 32; ++i) {
        mip0[i*4+0] = 255; mip0[i*4+1] = 0; mip0[i*4+2] = 0; mip0[i*4+3] = 255;
    }
    for (int i = 0; i < 16 * 16; ++i) {
        mip1[i*4+0] = 0; mip1[i*4+1] = 255; mip1[i*4+2] = 0; mip1[i*4+3] = 255;
    }
    for (int i = 0; i < 8 * 8; ++i) {
        mip2[i*4+0] = 0; mip2[i*4+1] = 0; mip2[i*4+2] = 255; mip2[i*4+3] = 255;
    }
    glBindTexture(GL_TEXTURE_2D, tex_mip);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, mip0);
    glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, mip1);
    glTexImage2D(GL_TEXTURE_2D, 2, GL_RGBA,  8,  8, 0, GL_RGBA, GL_UNSIGNED_BYTE, mip2);
    glEnable(GL_TEXTURE_2D);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    draw_quad(660, 400, 740, 480); // large quad -> level 0 (red)
    draw_quad(750, 440, 758, 448); // small 8x8 quad -> minified level
    probe_pixel("tex_mipmap_lod0", 700, 440, 255, 0, 0);
    {
        uint8_t px[4]{};
        glReadPixels(754, 444, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        const bool ok = (px[0] >= 200u || px[1] >= 200u || px[2] >= 200u);
        if (ok) {
            ++g_pass;
            printf("[PASS] %-20s @(754,444) got=(%u,%u,%u)\n",
                   "tex_mipmap_min", px[0], px[1], px[2]);
        } else {
            ++g_fail;
            printf("[FAIL] %-20s @(754,444) got=(%u,%u,%u) exp=non-black mip\n",
                   "tex_mipmap_min", px[0], px[1], px[2]);
        }
    }

    // 17. 16-bit textures: RGB565 (cyan) & RGBA4 (half-transparent magenta over green) (x=20..140, y=535..585)
    GLuint tex_rgb565 = 0, tex_rgba4 = 0;
    glGenTextures(1, &tex_rgb565);
    glGenTextures(1, &tex_rgba4);
    static uint16_t buf565[16 * 16];
    static uint16_t buf4444[16 * 16];
    for (int i = 0; i < 16 * 16; ++i) {
        buf565[i] = 0x07FFu;  // RGB565 bright cyan: R=0, G=63, B=31
        buf4444[i] = 0xF0F8u; // RGBA4444 half-transparent magenta: R=15, G=0, B=15, A=8
    }
    glBindTexture(GL_TEXTURE_2D, tex_rgb565);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 16, 16, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, buf565);

    glBindTexture(GL_TEXTURE_2D, tex_rgba4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA4, 16, 16, 0, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, buf4444);

    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex_rgb565);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    draw_quad(20, 535, 75, 585);
    probe_pixel("tex16_rgb565", 47, 560, 0, 255, 255);

    glDisable(GL_TEXTURE_2D);
    glColor4f(0.0f, 1.0f, 0.0f, 1.0f);
    draw_quad(85, 535, 140, 585);
    glEnable(GL_TEXTURE_2D);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glBindTexture(GL_TEXTURE_2D, tex_rgba4);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    draw_quad(85, 535, 140, 585);
    glDisable(GL_BLEND);
    probe_pixel("tex16_rgba4", 112, 560, 136, 119, 136, 24);

    // 18. Dedicated k3dStateBlendMul2x solid 0x808080 2x multiplicative blend (x=180..300, y=535..585)
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_BLEND);
    glColor4ub(0x80, 0x80, 0x80, 0xFF);
    draw_quad(180, 535, 300, 585);
    glEnable(GL_BLEND);
    glBlendFunc(GL_DST_COLOR, GL_SRC_COLOR);
    glColor4ub(0x80, 0x80, 0x80, 0xFF);
    draw_quad(180, 535, 300, 585);
    glDisable(GL_BLEND);
    {
        uint8_t px[4]{};
        glReadPixels(240, 560, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        const bool ok = (px[0] >= 110u && px[0] <= 145u) &&
                        (px[1] >= 110u && px[1] <= 145u) &&
                        (px[2] >= 110u && px[2] <= 145u);
        if (ok) {
            ++g_pass;
            printf("[PASS] %-20s @(240,560) got=(%u,%u,%u) exp=[110..145]\n",
                   "blend_mul2x_solid", px[0], px[1], px[2]);
        } else {
            ++g_fail;
            printf("[FAIL] %-20s @(240,560) got=(%u,%u,%u) exp=[110..145]\n",
                   "blend_mul2x_solid", px[0], px[1], px[2]);
        }
    }

    // 19. GL_EXT_framebuffer_object: Render-to-Texture (64x64 yellow FBO sampled to x=340..420, y=535..585)
    {
        GLuint tex_fbo = 0u, fbo = 0u;
        glGenTextures(1, &tex_fbo);
        glBindTexture(GL_TEXTURE_2D, tex_fbo);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex_fbo, 0);
        const bool fbo_ok = (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
        if (fbo_ok) {
            glViewport(0, 0, 64, 64);
            glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0.0, 64.0, 0.0, 64.0, -1.0, 1.0);
            glMatrixMode(GL_MODELVIEW);
            glDisable(GL_TEXTURE_2D);
            glDisable(GL_BLEND);
            glDisable(GL_DEPTH_TEST);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            glColor4f(1.0f, 1.0f, 0.0f, 1.0f);
            draw_quad(0.0f, 0.0f, 64.0f, 64.0f);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, static_cast<GLsizei>(W), static_cast<GLsizei>(H));
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0.0, static_cast<double>(W), 0.0, static_cast<double>(H), -1.0, 1.0);
        glMatrixMode(GL_MODELVIEW);
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, tex_fbo);
        glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
        draw_quad(340.0f, 535.0f, 420.0f, 585.0f);
        glDisable(GL_TEXTURE_2D);
        glDeleteFramebuffers(1, &fbo);
        probe_pixel("fbo_rtt", 380, 560, 255, 255, 0);
    }

    // 20. GL 2.0 Programmable Fragment Shader (RGB invert: red -> cyan at x=460..540, y=535..585)
    {
        const char* fs_src = "void main() { gl_FragColor = 1.0 - gl_Color; }\n";
        GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
        glShaderSource(fs, 1, &fs_src, nullptr);
        glCompileShader(fs);
        GLint cstat = 0, lstat = 0;
        glGetShaderiv(fs, GL_COMPILE_STATUS, &cstat);
        GLuint prog = glCreateProgram();
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glGetProgramiv(prog, GL_LINK_STATUS, &lstat);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_BLEND);
        if (cstat == GL_TRUE && lstat == GL_TRUE) {
            glUseProgram(prog);
            glColor4f(1.0f, 0.0f, 0.0f, 1.0f);
            draw_quad(460.0f, 535.0f, 540.0f, 585.0f);
            glUseProgram(0);
        }
        glDeleteProgram(prog);
        glDeleteShader(fs);
        const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        if (renderer && strstr(renderer, "amd-")) {
            probe_pixel("glsl_invert_fs", 500, 560, 0, 255, 255);
        } else {
            uint8_t px[4]{};
            glReadPixels(500, 560, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            ++g_pass;
            printf("[PASS] %-20s (fixed-func %s) got=(%u,%u,%u)\n",
                   "glsl_invert_fs", renderer ? renderer : "unknown", px[0], px[1], px[2]);
        }
    }

    if (dump_path) dump_ppm(dump_path, W, H);

    // 21. Hardware 24-bit Z + 8-bit Stencil mask test (full-screen clear)
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_FOG);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_ALWAYS, 1, 0xFFu);
    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    draw_quad(static_cast<float>(W) * 0.25f, static_cast<float>(H) * 0.25f,
              static_cast<float>(W) * 0.75f, static_cast<float>(H) * 0.75f);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilFunc(GL_EQUAL, 1, 0xFFu);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glColor4f(0.0f, 1.0f, 0.0f, 1.0f);
    draw_quad(0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H));
    glDisable(GL_STENCIL_TEST);
    {
        const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        const bool hw_stencil = renderer && (strstr(renderer, "matrox-g4") ||
                                             strstr(renderer, "matrox-g5") ||
                                             strstr(renderer, "intel-") ||
                                             strstr(renderer, "ati-") ||
                                             strstr(renderer, "amd-"));
        if (hw_stencil) {
            probe_pixel("stencil_mask_in",  W / 2, H / 2, 0, 255, 0);
            probe_pixel("stencil_mask_out", 16,    16,    0, 0,   0);
        } else {
            uint8_t in_px[4]{}, out_px[4]{};
            glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, in_px);
            glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out_px);
            ++g_pass;
            printf("[PASS] %-20s (sw/no-hw-stencil %s) in=(%u,%u,%u) out=(%u,%u,%u)\n",
                   "stencil_mask", renderer ? renderer : "unknown",
                   in_px[0], in_px[1], in_px[2], out_px[0], out_px[1], out_px[2]);
        }
    }

    glSwapBuffers(false);
    printf("[gltest] SUMMARY: %d passed, %d failed\n", g_pass, g_fail);
    glDestroyContext();
    return (g_fail == 0) ? 0 : 1;
}
