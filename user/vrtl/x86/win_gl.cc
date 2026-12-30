// vrtl: Win32 opengl32.dll, wgl*, glu32.dll & gdi32 PixelFormat bridge to krnl libGL (hardware GPU 3D)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "win.h"

#include "GL/gl.h"
#include "common/math.h"
#include "libc/stdio.h"
#include "libc/string.h"

namespace vrtl {

namespace {

inline float u2f(uint32_t u) {
    float f = 0.0f;
    memcpy(&f, &u, 4u);
    return f;
}

inline uint32_t f2u(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, 4u);
    return u;
}

inline float farg(const Win& w, const abi::x86::VmRegs& regs, uint32_t slot) {
    return u2f(w.arg(regs, slot));
}

inline double darg(const Win& w, const abi::x86::VmRegs& regs, uint32_t slot) {
    const uint64_t lo = w.arg(regs, slot);
    const uint64_t hi = w.arg(regs, slot + 1u);
    const uint64_t u = lo | (hi << 32);
    double d = 0.0;
    memcpy(&d, &u, 8u);
    return d;
}

// 256 KiB batched immediate-mode OpenGL command ring.
// Buffers glBegin/glVertex*/glTexCoord*/glColor*/glNormal*/glRectf/glEnd in a compact flat
// 32-bit word buffer and replays them in one tight loop into libGL on flush.
struct GlCmdRing {
    static constexpr uint32_t kCapacityBytes = 256u * 1024u;
    static constexpr uint32_t kCapacityWords = kCapacityBytes / sizeof(uint32_t);

    enum Op : uint32_t {
        kBegin = 1u,
        kEnd,
        kVertex2f,
        kVertex3f,
        kVertex4f,
        kTexCoord1f,
        kTexCoord2f,
        kMultiTexCoord2f,
        kColor3ub,
        kColor4ub,
        kColor3f,
        kColor4f,
        kNormal3f,
        kRectf,
    };

    uint32_t words[kCapacityWords]{};
    uint32_t pos = 0u;

    inline void reserve(uint32_t need) {
        if (__builtin_expect(pos + need > kCapacityWords, 0)) flush();
    }

    inline void push1(uint32_t op) {
        reserve(1u);
        words[pos++] = op;
    }
    inline void push2(uint32_t op, uint32_t a) {
        reserve(2u);
        uint32_t* p = words + pos;
        p[0] = op;
        p[1] = a;
        pos += 2u;
    }
    inline void push3(uint32_t op, uint32_t a, uint32_t b) {
        reserve(3u);
        uint32_t* p = words + pos;
        p[0] = op;
        p[1] = a;
        p[2] = b;
        pos += 3u;
    }
    inline void push4(uint32_t op, uint32_t a, uint32_t b, uint32_t c) {
        reserve(4u);
        uint32_t* p = words + pos;
        p[0] = op;
        p[1] = a;
        p[2] = b;
        p[3] = c;
        pos += 4u;
    }
    inline void push5(uint32_t op, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        reserve(5u);
        uint32_t* p = words + pos;
        p[0] = op;
        p[1] = a;
        p[2] = b;
        p[3] = c;
        p[4] = d;
        pos += 5u;
    }

    void flush() {
        const uint32_t n = pos;
        if (!n) return;
        pos = 0u;
        const uint32_t* p = words;
        const uint32_t* const end = words + n;
        while (p < end) {
            switch (*p++) {
            case kBegin:
                glBegin(p[0]);
                p += 1u;
                break;
            case kEnd:
                glEnd();
                break;
            case kVertex2f:
                glVertex2f(u2f(p[0]), u2f(p[1]));
                p += 2u;
                break;
            case kVertex3f:
                glVertex3f(u2f(p[0]), u2f(p[1]), u2f(p[2]));
                p += 3u;
                break;
            case kVertex4f:
                glVertex4f(u2f(p[0]), u2f(p[1]), u2f(p[2]), u2f(p[3]));
                p += 4u;
                break;
            case kTexCoord1f:
                glTexCoord1f(u2f(p[0]));
                p += 1u;
                break;
            case kTexCoord2f:
                glTexCoord2f(u2f(p[0]), u2f(p[1]));
                p += 2u;
                break;
            case kMultiTexCoord2f:
                glMultiTexCoord2f(p[0], u2f(p[1]), u2f(p[2]));
                p += 3u;
                break;
            case kColor3ub: {
                const uint32_t c = p[0];
                glColor3ub(static_cast<GLubyte>(c), static_cast<GLubyte>(c >> 8), static_cast<GLubyte>(c >> 16));
                p += 1u;
                break;
            }
            case kColor4ub: {
                const uint32_t c = p[0];
                glColor4ub(static_cast<GLubyte>(c), static_cast<GLubyte>(c >> 8),
                           static_cast<GLubyte>(c >> 16), static_cast<GLubyte>(c >> 24));
                p += 1u;
                break;
            }
            case kColor3f:
                glColor3f(u2f(p[0]), u2f(p[1]), u2f(p[2]));
                p += 3u;
                break;
            case kColor4f:
                glColor4f(u2f(p[0]), u2f(p[1]), u2f(p[2]), u2f(p[3]));
                p += 4u;
                break;
            case kNormal3f:
                glNormal3f(u2f(p[0]), u2f(p[1]), u2f(p[2]));
                p += 3u;
                break;
            case kRectf:
                glRectf(u2f(p[0]), u2f(p[1]), u2f(p[2]), u2f(p[3]));
                p += 4u;
                break;
            default:
                return;
            }
        }
    }
};

struct GlState {
    GlCmdRing* ring = nullptr;
};

GlState g_gl_state;

inline GlCmdRing& gl_ring() {
    if (__builtin_expect(!g_gl_state.ring, 0)) g_gl_state.ring = new GlCmdRing();
    return *g_gl_state.ring;
}

inline void gl_ring_flush() {
    if (__builtin_expect(g_gl_state.ring && g_gl_state.ring->pos != 0u, 0)) g_gl_state.ring->flush();
}

inline void gl_ring_release() {
    delete g_gl_state.ring;
    g_gl_state.ring = nullptr;
}

inline uint32_t gl_get_count(GLenum pname) {
    switch (pname) {
    case GL_VIEWPORT:
    case GL_SCISSOR_BOX:
    case GL_COLOR_CLEAR_VALUE:
    case GL_COLOR_WRITEMASK:
    case GL_CURRENT_COLOR:
    case GL_FOG_COLOR:
    case GL_LIGHT_MODEL_AMBIENT:
    case 0x0B03 /* GL_CURRENT_TEXTURE_COORDS */:
    case 0x0B04 /* GL_CURRENT_RASTER_COLOR */:
    case 0x0B06 /* GL_CURRENT_RASTER_TEXTURE_COORDS */:
    case 0x0B07 /* GL_CURRENT_RASTER_POSITION */:
    case 0x0B80 /* GL_ACCUM_CLEAR_VALUE */:
    case 0x0DD2 /* GL_MAP2_GRID_DOMAIN */:
    case 0x8005 /* GL_BLEND_COLOR */:
        return 4u;
    case GL_CURRENT_NORMAL:
    case 0x8129 /* GL_POINT_DISTANCE_ATTENUATION */:
        return 3u;
    case GL_DEPTH_RANGE:
    case GL_MAX_VIEWPORT_DIMS:
    case GL_POLYGON_MODE:
    case GL_ALIASED_LINE_WIDTH_RANGE:
    case GL_ALIASED_POINT_SIZE_RANGE:
    case 0x0B12 /* GL_POINT_SIZE_RANGE / GL_SMOOTH_POINT_SIZE_RANGE */:
    case 0x0B22 /* GL_LINE_WIDTH_RANGE / GL_SMOOTH_LINE_WIDTH_RANGE */:
    case 0x0DD0 /* GL_MAP1_GRID_DOMAIN */:
    case 0x0DD3 /* GL_MAP2_GRID_SEGMENTS */:
        return 2u;
    case GL_MODELVIEW_MATRIX:
    case GL_PROJECTION_MATRIX:
    case GL_TEXTURE_MATRIX:
    case 0x80B1 /* GL_COLOR_MATRIX */:
    case 0x84E3 /* GL_TRANSPOSE_MODELVIEW_MATRIX */:
    case 0x84E4 /* GL_TRANSPOSE_PROJECTION_MATRIX */:
    case 0x84E5 /* GL_TRANSPOSE_TEXTURE_MATRIX */:
    case 0x84E6 /* GL_TRANSPOSE_COLOR_MATRIX */:
    case 0x8641 /* GL_CURRENT_MATRIX_ARB */:
        return 16u;
    default:
        return 1u;
    }
}

} // namespace

// ============================================================================
// Shared libGL context lifecycle & 2D DirectDraw presentation over GL
// ============================================================================

bool Win::ensure_gl_context(uint32_t w, uint32_t h) {
    if (!_allow_window) return false;
    if (w < 64u) w = 640u;
    if (h < 64u) h = 480u;
    if (w > 2048u) w = 2048u;
    if (h > 2048u) h = 2048u;

    if (_gl_active) {
        if (_gl_width == w && _gl_height == h) return true;
        destroy_gl_context();
    }
    if (_window) {
        _window->hide();
        _window.reset();
    }

    glWindowTitle(_gl_title.empty() ? "vrtl Win32" : _gl_title.c_str());
    if (!glCreateWindowContext(GL_TRUE, static_cast<GLsizei>(w), static_cast<GLsizei>(h))) {
        fprintf(stderr, "vrtl[win:gl]: glCreateWindowContext(%ux%u) failed\n", w, h);
        return false;
    }
    _gl_active = true;
    sync_pointer();
    _gl_width = glGetWidth();
    _gl_height = glGetHeight();
    _gl_has_hw3d = glHasHw3d();
    _gl_2d_tex = 0u;
    _gl_2d_tex_w = 0u;
    _gl_2d_tex_h = 0u;
    _gl_bound_vbo = 0u;
    _gl_bound_ibo = 0u;
    _gl_pack_align = 4u; _gl_pack_row_len = 0u; _gl_pack_skip_rows = 0u; _gl_pack_skip_pixels = 0u;
    _gl_unpack_align = 4u; _gl_unpack_row_len = 0u; _gl_unpack_skip_rows = 0u; _gl_unpack_skip_pixels = 0u;
    _gl_array_enabled = 0u;
    _gl_client_tex_unit = 0u;
    _gl_tex_array_enabled = 0u;
    for (auto& a : _gl_arrays) a = GlArrayState{};
    for (auto& a : _gl_tex_arrays) a = GlArrayState{};
    if (!g_gl_state.ring) g_gl_state.ring = new GlCmdRing();
    else g_gl_state.ring->pos = 0u;
    glViewport(0, 0, static_cast<GLsizei>(_gl_width), static_cast<GLsizei>(_gl_height));
    fprintf(stderr, "vrtl[win:gl]: driver=%s %ux%u hw3d=%u depth=%u\n",
            glGetDriverName(), _gl_width, _gl_height,
            static_cast<unsigned>(_gl_has_hw3d), static_cast<unsigned>(glHasDepthBuffer()));
    return true;
}

void Win::destroy_gl_context() {
    if (!_gl_active) {
        gl_ring_release();
        return;
    }
    gl_ring_flush();
    gl_ring_release();
    // Invalidate cached GL texture handles on all DirectDraw surfaces before tearing down the GL context
    for (size_t i = 1; i < _handles.size(); ++i) {
        if (_handles[i].kind == HandleKind::kDSurface && _handles[i].dds) {
            _handles[i].dds->gl_tex = 0u;
            _handles[i].dds->gl_tex_dirty = true;
        }
    }
    if (_gl_2d_tex) {
        const GLuint t = _gl_2d_tex;
        glDeleteTextures(1, &t);
        _gl_2d_tex = 0u;
    }
    _gl_2d_tex_w = 0u;
    _gl_2d_tex_h = 0u;
    glDestroyContext();
    _gl_active = false;
    _gl_has_hw3d = false;
    _gl_width = 0u;
    _gl_height = 0u;
    _gl_current_hglrc = 0u;
    _gl_current_hdc = 0u;
    _gl_bound_vbo = 0u;
    _gl_bound_ibo = 0u;
    _gl_pack_align = 4u; _gl_pack_row_len = 0u; _gl_pack_skip_rows = 0u; _gl_pack_skip_pixels = 0u;
    _gl_unpack_align = 4u; _gl_unpack_row_len = 0u; _gl_unpack_skip_rows = 0u; _gl_unpack_skip_pixels = 0u;
    _gl_array_enabled = 0u;
    _gl_client_tex_unit = 0u;
    _gl_tex_array_enabled = 0u;
    for (auto& a : _gl_arrays) a = GlArrayState{};
    for (auto& a : _gl_tex_arrays) a = GlArrayState{};
    _d3d_scene_rendered = false;
    _d3d_overlays.clear();
}

void Win::present_ddraw_via_gl(const uint32_t* argb_pixels, uint32_t w, uint32_t h) {
    if (!_gl_active || !argb_pixels || !w || !h) return;
    gl_ring_flush();
    const size_t npix = static_cast<size_t>(w) * h;
    _gl_2d_rgba.resize(npix);
    uint32_t* const rgba = _gl_2d_rgba.data();
    for (size_t i = 0; i < npix; ++i) {
        const uint32_t p = argb_pixels[i]; // 0xAARRGGBB -> GL_RGBA (R,G,B,A in memory = 0xAABBGGRR)
        rgba[i] = 0xFF000000u | ((p & 0x00FF0000u) >> 16) | (p & 0x0000FF00u) | ((p & 0x000000FFu) << 16);
    }

    glPushAttrib(GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_TEXTURE_BIT | GL_VIEWPORT_BIT);
    glViewport(0, 0, static_cast<GLsizei>(_gl_width), static_cast<GLsizei>(_gl_height));
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_TEXTURE_2D);

    if (!_gl_2d_tex) {
        GLuint t = 0;
        glGenTextures(1, &t);
        _gl_2d_tex = t;
    }
    glBindTexture(GL_TEXTURE_2D, _gl_2d_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    if (_gl_2d_tex_w != w || _gl_2d_tex_h != h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                     0, GL_RGBA, GL_UNSIGNED_BYTE, _gl_2d_rgba.data());
        _gl_2d_tex_w = w;
        _gl_2d_tex_h = h;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                        GL_RGBA, GL_UNSIGNED_BYTE, _gl_2d_rgba.data());
    }

    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    glOrtho(0.0, 1.0, 1.0, 0.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();

    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f); glVertex2f(0.0f, 0.0f);
    glTexCoord2f(1.0f, 0.0f); glVertex2f(1.0f, 0.0f);
    glTexCoord2f(1.0f, 1.0f); glVertex2f(1.0f, 1.0f);
    glTexCoord2f(0.0f, 1.0f); glVertex2f(0.0f, 1.0f);
    glEnd();

    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);
    glPopAttrib();

    glSwapBuffers(false);
}

// ============================================================================
// Registration: gdi32 pixel format + opengl32.dll + glu32.dll
// ============================================================================

void Win::register_gl() {
    // GDI32 OpenGL pixel format & buffer swap APIs
    auto g = [&](const char* name, uint8_t n, ApiFn fn) { register_api("gdi32.dll", name, 0, n, fn); };
    g("ChoosePixelFormat",   2, &Win::gdi_choose_pixel_format);
    g("SetPixelFormat",      3, &Win::gdi_set_pixel_format);
    g("DescribePixelFormat", 4, &Win::gdi_describe_pixel_format);
    g("GetPixelFormat",      1, &Win::k32_ret_one);
    g("SwapBuffers",         1, &Win::gdi_swap_buffers);

    // opengl32.dll (WGL + OpenGL 1.1..1.5 + ARB extensions; arg_count = number of 32-bit stack slots!)
    auto o = [&](const char* name, uint8_t slots, ApiFn fn) { register_api("opengl32.dll", name, 0, slots, fn); };
    o("wglCreateContext",        1, &Win::wgl_create_context);
    o("wglDeleteContext",        1, &Win::wgl_delete_context);
    o("wglMakeCurrent",          2, &Win::wgl_make_current);
    o("wglGetCurrentContext",    0, &Win::wgl_get_current_context);
    o("wglGetCurrentDC",         0, &Win::wgl_get_current_dc);
    o("wglShareLists",           2, &Win::k32_ret_one);
    o("wglCopyContext",          3, &Win::k32_ret_one);
    o("wglSwapBuffers",          1, &Win::gdi_swap_buffers);
    o("wglSwapLayerBuffers",     2, &Win::gdi_swap_buffers);
    o("wglGetProcAddress",       1, &Win::wgl_get_proc_address);
    o("wglUseFontBitmapsA",      4, &Win::k32_ret_one);
    o("wglUseFontOutlinesA",     8, &Win::k32_ret_one);
    o("wglSwapIntervalEXT",      1, &Win::k32_ret_one);
    o("wglGetSwapIntervalEXT",   0, &Win::k32_ret_zero);
    o("wglGetExtensionsStringARB", 1, &Win::wgl_get_extensions_string);
    o("wglGetExtensionsStringEXT", 0, &Win::wgl_get_extensions_string);

    // State & queries
    o("glGetError",         0, &Win::gl_get_error);
    o("glGetString",        1, &Win::gl_get_string);
    o("glEnable",           1, &Win::gl_enable);
    o("glDisable",          1, &Win::gl_disable);
    o("glIsEnabled",        1, &Win::gl_is_enabled);
    o("glGetBooleanv",      2, &Win::gl_get_booleanv);
    o("glGetIntegerv",      2, &Win::gl_get_integerv);
    o("glGetFloatv",        2, &Win::gl_get_floatv);
    o("glGetDoublev",       2, &Win::gl_get_doublev);
    o("glPushAttrib",       1, &Win::gl_push_attrib);
    o("glPopAttrib",        0, &Win::gl_pop_attrib);
    o("glPushClientAttrib", 1, &Win::k32_ret_zero);
    o("glPopClientAttrib",  0, &Win::k32_ret_zero);
    o("glFinish",           0, &Win::gl_finish);
    o("glFlush",            0, &Win::gl_flush);
    o("glHint",             2, &Win::gl_hint);

    // Raster / viewport / depth / blend / alpha / stencil / fog
    o("glViewport",         4, &Win::gl_viewport);
    o("glDepthRange",       4, &Win::gl_depth_range); // 2 doubles = 4 slots
    o("glScissor",          4, &Win::gl_scissor);
    o("glClearColor",       4, &Win::gl_clear_color);
    o("glClearDepth",       2, &Win::gl_clear_depth); // 1 double = 2 slots
    o("glClearStencil",     1, &Win::gl_clear_stencil);
    o("glClear",            1, &Win::gl_clear);
    o("glDepthFunc",        1, &Win::gl_depth_func);
    o("glDepthMask",        1, &Win::gl_depth_mask);
    o("glColorMask",        4, &Win::gl_color_mask);
    o("glBlendFunc",        2, &Win::gl_blend_func);
    o("glAlphaFunc",        2, &Win::gl_alpha_func);
    o("glStencilFunc",      3, &Win::gl_stencil_func);
    o("glStencilOp",        3, &Win::gl_stencil_op);
    o("glStencilMask",      1, &Win::gl_stencil_mask);
    o("glCullFace",         1, &Win::gl_cull_face);
    o("glFrontFace",        1, &Win::gl_front_face);
    o("glPolygonMode",      2, &Win::gl_polygon_mode);
    o("glPolygonOffset",    2, &Win::gl_polygon_offset);
    o("glShadeModel",       1, &Win::gl_shade_model);
    o("glLineWidth",        1, &Win::gl_line_width);
    o("glPointSize",        1, &Win::gl_point_size);
    o("glDrawBuffer",       1, &Win::gl_draw_buffer);
    o("glReadBuffer",       1, &Win::gl_read_buffer);
    o("glClipPlane",        2, &Win::gl_clip_plane);
    o("glFogi",             2, &Win::gl_fogi);
    o("glFogf",             2, &Win::gl_fogf);
    o("glFogfv",            2, &Win::gl_fogfv);
    o("glFogiv",            2, &Win::gl_fogiv);

    // Matrix stack
    o("glMatrixMode",       1, &Win::gl_matrix_mode);
    o("glLoadIdentity",     0, &Win::gl_load_identity);
    o("glLoadMatrixf",      1, &Win::gl_load_matrixf);
    o("glLoadMatrixd",      1, &Win::gl_load_matrixd);
    o("glMultMatrixf",      1, &Win::gl_mult_matrixf);
    o("glMultMatrixd",      1, &Win::gl_mult_matrixd);
    o("glPushMatrix",       0, &Win::gl_push_matrix);
    o("glPopMatrix",        0, &Win::gl_pop_matrix);
    o("glTranslatef",       3, &Win::gl_translatef);
    o("glTranslated",       6, &Win::gl_translated);  // 3 doubles = 6 slots
    o("glRotatef",          4, &Win::gl_rotatef);
    o("glRotated",          8, &Win::gl_rotated);     // 4 doubles = 8 slots
    o("glScalef",           3, &Win::gl_scalef);
    o("glScaled",           6, &Win::gl_scaled);      // 3 doubles = 6 slots
    o("glOrtho",           12, &Win::gl_ortho);       // 6 doubles = 12 slots
    o("glFrustum",         12, &Win::gl_frustum);     // 6 doubles = 12 slots

    // Immediate mode
    o("glBegin",            1, &Win::gl_begin);
    o("glEnd",              0, &Win::gl_end);
    o("glVertex2f",         2, &Win::gl_vertex2f);
    o("glVertex2i",         2, &Win::gl_vertex2i);
    o("glVertex2d",         4, &Win::gl_vertex2d);    // 2 doubles = 4 slots
    o("glVertex2fv",        1, &Win::gl_vertex2fv);
    o("glVertex3f",         3, &Win::gl_vertex3f);
    o("glVertex3i",         3, &Win::gl_vertex3i);
    o("glVertex3d",         6, &Win::gl_vertex3d);    // 3 doubles = 6 slots
    o("glVertex3fv",        1, &Win::gl_vertex3fv);
    o("glVertex3dv",        1, &Win::gl_vertex3dv);
    o("glVertex4f",         4, &Win::gl_vertex4f);
    o("glVertex4fv",        1, &Win::gl_vertex4fv);
    o("glColor3f",          3, &Win::gl_color3f);
    o("glColor3ub",         3, &Win::gl_color3ub);
    o("glColor3fv",         1, &Win::gl_color3fv);
    o("glColor3ubv",        1, &Win::gl_color3ubv);
    o("glColor4f",          4, &Win::gl_color4f);
    o("glColor4ub",         4, &Win::gl_color4ub);
    o("glColor4fv",         1, &Win::gl_color4fv);
    o("glColor4ubv",        1, &Win::gl_color4ubv);
    o("glNormal3f",         3, &Win::gl_normal3f);
    o("glNormal3fv",        1, &Win::gl_normal3fv);
    o("glNormal3d",         6, &Win::gl_normal3d);    // 3 doubles = 6 slots
    o("glTexCoord1f",       1, &Win::gl_texcoord1f);
    o("glTexCoord2f",       2, &Win::gl_texcoord2f);
    o("glTexCoord2d",       4, &Win::gl_texcoord2d);  // 2 doubles = 4 slots
    o("glTexCoord2fv",      1, &Win::gl_texcoord2fv);
    o("glTexCoord2dv",      1, &Win::gl_texcoord2dv);
    o("glMultiTexCoord2f",    3, &Win::gl_multitexcoord2f);
    o("glMultiTexCoord2fARB", 3, &Win::gl_multitexcoord2f);
    o("glMultiTexCoord2fv",   2, &Win::gl_multitexcoord2fv);
    o("glMultiTexCoord2fvARB",2, &Win::gl_multitexcoord2fv);
    o("glRectf",            4, &Win::gl_rectf);

    // Vertex arrays & VBOs
    o("glEnableClientState",  1, &Win::gl_enable_client_state);
    o("glDisableClientState", 1, &Win::gl_disable_client_state);
    o("glVertexPointer",      4, &Win::gl_vertex_pointer);
    o("glColorPointer",       4, &Win::gl_color_pointer);
    o("glNormalPointer",      3, &Win::gl_normal_pointer);
    o("glTexCoordPointer",    4, &Win::gl_texcoord_pointer);
    o("glDrawArrays",         3, &Win::gl_draw_arrays);
    o("glDrawElements",       4, &Win::gl_draw_elements);
    o("glArrayElement",       1, &Win::gl_array_element);
    o("glLockArraysEXT",      2, &Win::gl_lock_arrays_ext);
    o("glUnlockArraysEXT",    0, &Win::gl_unlock_arrays_ext);
    o("glGenBuffers",         2, &Win::gl_gen_buffers);
    o("glGenBuffersARB",      2, &Win::gl_gen_buffers);
    o("glDeleteBuffers",      2, &Win::gl_delete_buffers);
    o("glDeleteBuffersARB",   2, &Win::gl_delete_buffers);
    o("glBindBuffer",         2, &Win::gl_bind_buffer);
    o("glBindBufferARB",      2, &Win::gl_bind_buffer);
    o("glBufferData",         4, &Win::gl_buffer_data);
    o("glBufferDataARB",      4, &Win::gl_buffer_data);
    o("glBufferSubData",      4, &Win::gl_buffer_sub_data);
    o("glBufferSubDataARB",   4, &Win::gl_buffer_sub_data);

    // Lighting & materials
    o("glLightf",           3, &Win::gl_lightf);
    o("glLighti",           3, &Win::gl_lighti);
    o("glLightfv",          3, &Win::gl_lightfv);
    o("glLightModelf",      2, &Win::gl_light_modelf);
    o("glLightModeli",      2, &Win::gl_light_modeli);
    o("glLightModelfv",     2, &Win::gl_light_modelfv);
    o("glMaterialf",        3, &Win::gl_materialf);
    o("glMateriali",        3, &Win::gl_materiali);
    o("glMaterialfv",       3, &Win::gl_materialfv);
    o("glColorMaterial",    2, &Win::gl_color_material);

    // Textures & pixels
    o("glGenTextures",          2, &Win::gl_gen_textures);
    o("glDeleteTextures",       2, &Win::gl_delete_textures);
    o("glBindTexture",          2, &Win::gl_bind_texture);
    o("glIsTexture",            1, &Win::gl_is_texture);
    o("glTexImage2D",           9, &Win::gl_tex_image_2d);
    o("glTexSubImage2D",        9, &Win::gl_tex_sub_image_2d);
    o("glCopyTexImage2D",       8, &Win::gl_copy_tex_image_2d);
    o("glCopyTexSubImage2D",    8, &Win::gl_copy_tex_sub_image_2d);
    o("glTexParameteri",        3, &Win::gl_tex_parameteri);
    o("glTexParameterf",        3, &Win::gl_tex_parameterf);
    o("glTexParameterfv",       3, &Win::gl_tex_parameterfv);
    o("glTexEnvi",              3, &Win::gl_tex_envi);
    o("glTexEnvf",              3, &Win::gl_tex_envf);
    o("glTexEnvfv",             3, &Win::gl_tex_envfv);
    o("glPixelStorei",          2, &Win::gl_pixel_storei);
    o("glActiveTexture",        1, &Win::gl_active_texture);
    o("glActiveTextureARB",     1, &Win::gl_active_texture);
    o("glClientActiveTexture",  1, &Win::gl_client_active_texture);
    o("glClientActiveTextureARB", 1, &Win::gl_client_active_texture);
    o("glReadPixels",           7, &Win::gl_read_pixels);
    o("glDrawPixels",           5, &Win::gl_draw_pixels);
    o("glRasterPos2i",          2, &Win::gl_raster_pos2i);
    o("glRasterPos2f",          2, &Win::gl_raster_pos2f);

    // Display lists
    o("glGenLists",    1, &Win::gl_gen_lists);
    o("glDeleteLists", 2, &Win::gl_delete_lists);
    o("glNewList",     2, &Win::gl_new_list);
    o("glEndList",     0, &Win::gl_end_list);
    o("glCallList",    1, &Win::gl_call_list);
    o("glCallLists",   3, &Win::gl_call_lists);
    o("glListBase",    1, &Win::gl_list_base);

    // glu32.dll helpers
    auto u = [&](const char* name, uint8_t slots, ApiFn fn) { register_api("glu32.dll", name, 0, slots, fn); };
    u("gluPerspective",    8, &Win::glu_perspective);    // 4 doubles = 8 slots
    u("gluLookAt",        18, &Win::glu_look_at);        // 9 doubles = 18 slots
    u("gluOrtho2D",        8, &Win::glu_ortho2d);        // 4 doubles = 8 slots
    u("gluBuild2DMipmaps", 7, &Win::glu_build_2d_mipmaps);
    u("gluErrorString",    1, &Win::glu_error_string);
}

// ============================================================================
// GDI32 PixelFormat & WGL handlers
// ============================================================================

uint32_t Win::gdi_choose_pixel_format(Machine&, abi::x86::VmRegs&) { return 1u; }
uint32_t Win::gdi_set_pixel_format(Machine&, abi::x86::VmRegs&) { return 1u; }

uint32_t Win::gdi_describe_pixel_format(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t nbytes = arg(regs, 2);
    const uint32_t pfd = arg(regs, 3);
    if (pfd && nbytes >= 40u && gptr(pfd, 40u)) {
        memset(gptr(pfd, 40u), 0, 40u);
        wr16(pfd + 0u, 40u);   // nSize
        wr16(pfd + 2u, 1u);    // nVersion
        wr32(pfd + 4u, 0x00000025u); // PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER
        wr8(pfd + 8u, 0u);     // PFD_TYPE_RGBA
        wr8(pfd + 9u, 32u);    // cColorBits
        wr8(pfd + 10u, 8u); wr8(pfd + 11u, 16u); // R
        wr8(pfd + 12u, 8u); wr8(pfd + 13u, 8u);  // G
        wr8(pfd + 14u, 8u); wr8(pfd + 15u, 0u);  // B
        wr8(pfd + 16u, 8u); wr8(pfd + 17u, 24u); // A
        wr8(pfd + 23u, 24u);   // cDepthBits
        wr8(pfd + 24u, 8u);    // cStencilBits
    }
    return 1u; // max pixel format index
}

uint32_t Win::gdi_swap_buffers(Machine&, abi::x86::VmRegs&) {
    if (_gl_active) {
        gl_ring_flush();
        glSwapBuffers(false);
    }
    pump_window_events();
    mix_dsound_audio();
    return 1u;
}

uint32_t Win::wgl_create_context(Machine&, abi::x86::VmRegs& regs) {
    HandleObj obj;
    obj.kind = HandleKind::kGlContext;
    obj.aux0 = arg(regs, 0); // hdc
    return alloc_handle(std::move(obj));
}

uint32_t Win::wgl_delete_context(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = arg(regs, 0);
    if (!get_handle(h, HandleKind::kGlContext)) return 0u;
    if (_gl_current_hglrc == h) {
        _gl_current_hglrc = 0u;
        _gl_current_hdc = 0u;
        destroy_gl_context();
    }
    close_handle(h);
    return 1u;
}

uint32_t Win::wgl_make_current(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hdc = arg(regs, 0);
    const uint32_t hglrc = arg(regs, 1);
    if (_gl_active) gl_ring_flush();
    if (!hglrc) {
        _gl_current_hglrc = 0u;
        _gl_current_hdc = 0u;
        return 1u;
    }
    if (!get_handle(hglrc, HandleKind::kGlContext)) return 0u;
    uint32_t w = _dd_width ? _dd_width : 640u;
    uint32_t h = _dd_height ? _dd_height : 480u;
    if (HandleObj* dc = get_handle(hdc, HandleKind::kDc); dc && dc->aux0) {
        if (HandleObj* wo = get_handle(dc->aux0, HandleKind::kWindow); wo && wo->wnd) {
            if (wo->wnd->w >= 64) w = static_cast<uint32_t>(wo->wnd->w);
            if (wo->wnd->h >= 64) h = static_cast<uint32_t>(wo->wnd->h);
            if (!wo->wnd->title.empty()) _gl_title = wo->wnd->title;
        }
    } else if (_main_hwnd) {
        if (HandleObj* wo = get_handle(_main_hwnd, HandleKind::kWindow); wo && wo->wnd) {
            if (wo->wnd->w >= 64) w = static_cast<uint32_t>(wo->wnd->w);
            if (wo->wnd->h >= 64) h = static_cast<uint32_t>(wo->wnd->h);
            if (!wo->wnd->title.empty()) _gl_title = wo->wnd->title;
        }
    }
    if (!ensure_gl_context(w, h)) return 0u;
    _gl_current_hglrc = hglrc;
    _gl_current_hdc = hdc;
    return 1u;
}

uint32_t Win::wgl_get_current_context(Machine&, abi::x86::VmRegs&) { return _gl_current_hglrc; }
uint32_t Win::wgl_get_current_dc(Machine&, abi::x86::VmRegs&) { return _gl_current_hdc; }

uint32_t Win::wgl_get_proc_address(Machine&, abi::x86::VmRegs& regs) {
    const std::string name = read_cstr(arg(regs, 0), 256u);
    if (name.empty()) return 0u;
    return resolve_api("opengl32.dll", name, 0, false);
}

uint32_t Win::wgl_get_extensions_string(Machine&, abi::x86::VmRegs&) {
    if (!_wgl_ext_va) {
        const std::string ext = "WGL_EXT_swap_control WGL_ARB_extensions_string";
        _wgl_ext_va = heap_alloc(static_cast<uint32_t>(ext.size() + 1u), true);
        if (_wgl_ext_va) write_cstr(_wgl_ext_va, static_cast<uint32_t>(ext.size() + 1u), ext);
    }
    return _wgl_ext_va;
}

// ============================================================================
// OpenGL 1.x/2.x forwarding to krnl libGL (with 256 KiB immediate-mode ring)
// ============================================================================

uint32_t Win::gl_get_error(Machine&, abi::x86::VmRegs&) {
    if (!_gl_active) return GL_NO_ERROR;
    gl_ring_flush();
    return glGetError();
}

uint32_t Win::gl_get_string(Machine&, abi::x86::VmRegs& regs) {
    const GLenum name = arg(regs, 0);
    const auto it = _gl_string_cache.find(name);
    if (it != _gl_string_cache.end()) return it->second;
    if (_gl_active) gl_ring_flush();
    const char* s = _gl_active ? reinterpret_cast<const char*>(glGetString(name)) : nullptr;
    std::string str = s ? std::string(s) : "";
    if (name == GL_EXTENSIONS) {
        if (str.find("GL_ARB_multitexture") == std::string::npos) str += " GL_ARB_multitexture";
        if (str.find("GL_EXT_compiled_vertex_array") == std::string::npos) str += " GL_EXT_compiled_vertex_array";
    } else if (str.empty()) {
        if (name == GL_VENDOR) str = "krnl";
        else if (name == GL_RENDERER) str = _gl_active ? glGetDriverName() : "krnl libGL";
        else if (name == GL_VERSION) str = "1.5 krnl";
    }
    const uint32_t va = heap_alloc(static_cast<uint32_t>(str.size() + 1u), true);
    if (!va) return 0u;
    write_cstr(va, static_cast<uint32_t>(str.size() + 1u), str);
    _gl_string_cache[name] = va;
    return va;
}

uint32_t Win::gl_enable(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glEnable(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_disable(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glDisable(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_is_enabled(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    gl_ring_flush();
    return glIsEnabled(arg(regs, 0));
}

uint32_t Win::gl_get_booleanv(Machine&, abi::x86::VmRegs& regs) {
    const GLenum pname = arg(regs, 0);
    const uint32_t dst = arg(regs, 1);
    const uint32_t n = gl_get_count(pname);
    if (_gl_active && dst && n <= 64u) {
        if (uint8_t* p = gptr(dst, n)) {
            gl_ring_flush();
            GLboolean tmp[64]{};
            glGetBooleanv(pname, tmp);
            memcpy(p, tmp, n);
        }
    }
    return 0u;
}
uint32_t Win::gl_get_integerv(Machine&, abi::x86::VmRegs& regs) {
    const GLenum pname = arg(regs, 0);
    const uint32_t dst = arg(regs, 1);
    const uint32_t n = gl_get_count(pname);
    if (_gl_active && dst && n <= 64u && gptr(dst, n * 4u)) {
        gl_ring_flush();
        GLint tmp[64]{};
        glGetIntegerv(pname, tmp);
        memcpy(gptr(dst, n * 4u), tmp, n * 4u);
    }
    return 0u;
}
uint32_t Win::gl_get_floatv(Machine&, abi::x86::VmRegs& regs) {
    const GLenum pname = arg(regs, 0);
    const uint32_t dst = arg(regs, 1);
    const uint32_t n = gl_get_count(pname);
    if (_gl_active && dst && n <= 64u && gptr(dst, n * 4u)) {
        gl_ring_flush();
        GLfloat tmp[64]{};
        glGetFloatv(pname, tmp);
        memcpy(gptr(dst, n * 4u), tmp, n * 4u);
    }
    return 0u;
}
uint32_t Win::gl_get_doublev(Machine&, abi::x86::VmRegs& regs) {
    const GLenum pname = arg(regs, 0);
    const uint32_t dst = arg(regs, 1);
    const uint32_t n = gl_get_count(pname);
    if (_gl_active && dst && n <= 64u && gptr(dst, n * 8u)) {
        gl_ring_flush();
        GLdouble tmp[64]{};
        glGetDoublev(pname, tmp);
        memcpy(gptr(dst, n * 8u), tmp, n * 8u);
    }
    return 0u;
}

uint32_t Win::gl_push_attrib(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glPushAttrib(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_pop_attrib(Machine&, abi::x86::VmRegs&) { if (_gl_active) { gl_ring_flush(); glPopAttrib(); } return 0u; }
uint32_t Win::gl_finish(Machine&, abi::x86::VmRegs&) { if (_gl_active) { gl_ring_flush(); glFinish(); } return 0u; }
uint32_t Win::gl_flush(Machine&, abi::x86::VmRegs&) { if (_gl_active) { gl_ring_flush(); glFlush(); } return 0u; }
uint32_t Win::gl_hint(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glHint(arg(regs, 0), arg(regs, 1)); } return 0u; }

uint32_t Win::gl_viewport(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) {
        gl_ring_flush();
        glViewport(static_cast<GLint>(arg(regs, 0)), static_cast<GLint>(arg(regs, 1)),
                   static_cast<GLsizei>(arg(regs, 2)), static_cast<GLsizei>(arg(regs, 3)));
    }
    return 0u;
}
uint32_t Win::gl_depth_range(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glDepthRange(darg(*this, regs, 0), darg(*this, regs, 2)); }
    return 0u;
}
uint32_t Win::gl_scissor(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) {
        gl_ring_flush();
        glScissor(static_cast<GLint>(arg(regs, 0)), static_cast<GLint>(arg(regs, 1)),
                  static_cast<GLsizei>(arg(regs, 2)), static_cast<GLsizei>(arg(regs, 3)));
    }
    return 0u;
}
uint32_t Win::gl_clear_color(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glClearColor(farg(*this, regs, 0), farg(*this, regs, 1), farg(*this, regs, 2), farg(*this, regs, 3)); }
    return 0u;
}
uint32_t Win::gl_clear_depth(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glClearDepth(darg(*this, regs, 0)); }
    return 0u;
}
uint32_t Win::gl_clear_stencil(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glClearStencil(static_cast<GLint>(arg(regs, 0))); }
    return 0u;
}
uint32_t Win::gl_clear(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glClear(arg(regs, 0)); }
    return 0u;
}
uint32_t Win::gl_depth_func(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glDepthFunc(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_depth_mask(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glDepthMask(static_cast<GLboolean>(arg(regs, 0))); } return 0u; }
uint32_t Win::gl_color_mask(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) {
        gl_ring_flush();
        glColorMask(static_cast<GLboolean>(arg(regs, 0)), static_cast<GLboolean>(arg(regs, 1)),
                    static_cast<GLboolean>(arg(regs, 2)), static_cast<GLboolean>(arg(regs, 3)));
    }
    return 0u;
}
uint32_t Win::gl_blend_func(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glBlendFunc(arg(regs, 0), arg(regs, 1)); } return 0u; }
uint32_t Win::gl_alpha_func(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glAlphaFunc(arg(regs, 0), farg(*this, regs, 1)); } return 0u; }
uint32_t Win::gl_stencil_func(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glStencilFunc(arg(regs, 0), static_cast<GLint>(arg(regs, 1)), arg(regs, 2)); }
    return 0u;
}
uint32_t Win::gl_stencil_op(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glStencilOp(arg(regs, 0), arg(regs, 1), arg(regs, 2)); }
    return 0u;
}
uint32_t Win::gl_stencil_mask(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glStencilMask(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_cull_face(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glCullFace(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_front_face(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glFrontFace(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_polygon_mode(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glPolygonMode(arg(regs, 0), arg(regs, 1)); } return 0u; }
uint32_t Win::gl_polygon_offset(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glPolygonOffset(farg(*this, regs, 0), farg(*this, regs, 1)); }
    return 0u;
}
uint32_t Win::gl_shade_model(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glShadeModel(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_line_width(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glLineWidth(farg(*this, regs, 0)); } return 0u; }
uint32_t Win::gl_point_size(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glPointSize(farg(*this, regs, 0)); } return 0u; }
uint32_t Win::gl_draw_buffer(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glDrawBuffer(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_read_buffer(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glReadBuffer(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_clip_plane(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 1), 32u)) {
        gl_ring_flush();
        GLdouble eq[4]; memcpy(eq, p, 32u); glClipPlane(arg(regs, 0), eq);
    }
    return 0u;
}
uint32_t Win::gl_fogi(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glFogi(arg(regs, 0), static_cast<GLint>(arg(regs, 1))); } return 0u; }
uint32_t Win::gl_fogf(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glFogf(arg(regs, 0), farg(*this, regs, 1)); } return 0u; }
uint32_t Win::gl_fogfv(Machine&, abi::x86::VmRegs& regs) {
    const GLenum p = arg(regs, 0);
    const uint32_t n = (p == GL_FOG_COLOR) ? 4u : 1u;
    if (_gl_active) if (const uint8_t* ptr = gptr(arg(regs, 1), n * 4u)) {
        gl_ring_flush();
        GLfloat v[4]{}; memcpy(v, ptr, n * 4u); glFogfv(p, v);
    }
    return 0u;
}
uint32_t Win::gl_fogiv(Machine&, abi::x86::VmRegs& regs) {
    const GLenum p = arg(regs, 0);
    const uint32_t n = (p == GL_FOG_COLOR) ? 4u : 1u;
    if (_gl_active) if (const uint8_t* ptr = gptr(arg(regs, 1), n * 4u)) {
        gl_ring_flush();
        GLint v[4]{}; memcpy(v, ptr, n * 4u); glFogiv(p, v);
    }
    return 0u;
}

uint32_t Win::gl_matrix_mode(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glMatrixMode(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_load_identity(Machine&, abi::x86::VmRegs&) { if (_gl_active) { gl_ring_flush(); glLoadIdentity(); } return 0u; }
uint32_t Win::gl_load_matrixf(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 64u)) {
        gl_ring_flush();
        GLfloat m[16]; memcpy(m, p, 64u); glLoadMatrixf(m);
    }
    return 0u;
}
uint32_t Win::gl_load_matrixd(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 128u)) {
        gl_ring_flush();
        GLdouble m[16]; memcpy(m, p, 128u); glLoadMatrixd(m);
    }
    return 0u;
}
uint32_t Win::gl_mult_matrixf(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 64u)) {
        gl_ring_flush();
        GLfloat m[16]; memcpy(m, p, 64u); glMultMatrixf(m);
    }
    return 0u;
}
uint32_t Win::gl_mult_matrixd(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 128u)) {
        gl_ring_flush();
        GLdouble m[16]; memcpy(m, p, 128u); glMultMatrixd(m);
    }
    return 0u;
}
uint32_t Win::gl_push_matrix(Machine&, abi::x86::VmRegs&) { if (_gl_active) { gl_ring_flush(); glPushMatrix(); } return 0u; }
uint32_t Win::gl_pop_matrix(Machine&, abi::x86::VmRegs&) { if (_gl_active) { gl_ring_flush(); glPopMatrix(); } return 0u; }
uint32_t Win::gl_translatef(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glTranslatef(farg(*this, regs, 0), farg(*this, regs, 1), farg(*this, regs, 2)); }
    return 0u;
}
uint32_t Win::gl_translated(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glTranslated(darg(*this, regs, 0), darg(*this, regs, 2), darg(*this, regs, 4)); }
    return 0u;
}
uint32_t Win::gl_rotatef(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glRotatef(farg(*this, regs, 0), farg(*this, regs, 1), farg(*this, regs, 2), farg(*this, regs, 3)); }
    return 0u;
}
uint32_t Win::gl_rotated(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glRotated(darg(*this, regs, 0), darg(*this, regs, 2), darg(*this, regs, 4), darg(*this, regs, 6)); }
    return 0u;
}
uint32_t Win::gl_scalef(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glScalef(farg(*this, regs, 0), farg(*this, regs, 1), farg(*this, regs, 2)); }
    return 0u;
}
uint32_t Win::gl_scaled(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glScaled(darg(*this, regs, 0), darg(*this, regs, 2), darg(*this, regs, 4)); }
    return 0u;
}
uint32_t Win::gl_ortho(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) {
        gl_ring_flush();
        glOrtho(darg(*this, regs, 0), darg(*this, regs, 2), darg(*this, regs, 4),
                darg(*this, regs, 6), darg(*this, regs, 8), darg(*this, regs, 10));
    }
    return 0u;
}
uint32_t Win::gl_frustum(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) {
        gl_ring_flush();
        glFrustum(darg(*this, regs, 0), darg(*this, regs, 2), darg(*this, regs, 4),
                  darg(*this, regs, 6), darg(*this, regs, 8), darg(*this, regs, 10));
    }
    return 0u;
}

// Immediate-mode calls batched into the 256 KiB flat GlCmdRing
uint32_t Win::gl_begin(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push2(GlCmdRing::kBegin, arg(regs, 0));
    return 0u;
}
uint32_t Win::gl_end(Machine&, abi::x86::VmRegs&) {
    if (_gl_active) gl_ring().push1(GlCmdRing::kEnd);
    return 0u;
}
uint32_t Win::gl_vertex2f(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push3(GlCmdRing::kVertex2f, arg(regs, 0), arg(regs, 1));
    return 0u;
}
uint32_t Win::gl_vertex2i(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push3(GlCmdRing::kVertex2f,
                                    f2u(static_cast<float>(static_cast<GLint>(arg(regs, 0)))),
                                    f2u(static_cast<float>(static_cast<GLint>(arg(regs, 1)))));
    return 0u;
}
uint32_t Win::gl_vertex2d(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push3(GlCmdRing::kVertex2f,
                                    f2u(static_cast<float>(darg(*this, regs, 0))),
                                    f2u(static_cast<float>(darg(*this, regs, 2))));
    return 0u;
}
uint32_t Win::gl_vertex2fv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 8u)) {
        uint32_t v[2]; memcpy(v, p, 8u);
        gl_ring().push3(GlCmdRing::kVertex2f, v[0], v[1]);
    }
    return 0u;
}
uint32_t Win::gl_vertex3f(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push4(GlCmdRing::kVertex3f, arg(regs, 0), arg(regs, 1), arg(regs, 2));
    return 0u;
}
uint32_t Win::gl_vertex3i(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push4(GlCmdRing::kVertex3f,
                                    f2u(static_cast<float>(static_cast<GLint>(arg(regs, 0)))),
                                    f2u(static_cast<float>(static_cast<GLint>(arg(regs, 1)))),
                                    f2u(static_cast<float>(static_cast<GLint>(arg(regs, 2)))));
    return 0u;
}
uint32_t Win::gl_vertex3d(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push4(GlCmdRing::kVertex3f,
                                    f2u(static_cast<float>(darg(*this, regs, 0))),
                                    f2u(static_cast<float>(darg(*this, regs, 2))),
                                    f2u(static_cast<float>(darg(*this, regs, 4))));
    return 0u;
}
uint32_t Win::gl_vertex3fv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 12u)) {
        uint32_t v[3]; memcpy(v, p, 12u);
        gl_ring().push4(GlCmdRing::kVertex3f, v[0], v[1], v[2]);
    }
    return 0u;
}
uint32_t Win::gl_vertex3dv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 24u)) {
        GLdouble v[3]; memcpy(v, p, 24u);
        gl_ring().push4(GlCmdRing::kVertex3f,
                        f2u(static_cast<float>(v[0])), f2u(static_cast<float>(v[1])), f2u(static_cast<float>(v[2])));
    }
    return 0u;
}
uint32_t Win::gl_vertex4f(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push5(GlCmdRing::kVertex4f, arg(regs, 0), arg(regs, 1), arg(regs, 2), arg(regs, 3));
    return 0u;
}
uint32_t Win::gl_vertex4fv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 16u)) {
        uint32_t v[4]; memcpy(v, p, 16u);
        gl_ring().push5(GlCmdRing::kVertex4f, v[0], v[1], v[2], v[3]);
    }
    return 0u;
}
uint32_t Win::gl_color3f(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push4(GlCmdRing::kColor3f, arg(regs, 0), arg(regs, 1), arg(regs, 2));
    return 0u;
}
uint32_t Win::gl_color3ub(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) {
        const uint32_t c = (arg(regs, 0) & 0xFFu) | ((arg(regs, 1) & 0xFFu) << 8) | ((arg(regs, 2) & 0xFFu) << 16);
        gl_ring().push2(GlCmdRing::kColor3ub, c);
    }
    return 0u;
}
uint32_t Win::gl_color3fv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 12u)) {
        uint32_t v[3]; memcpy(v, p, 12u);
        gl_ring().push4(GlCmdRing::kColor3f, v[0], v[1], v[2]);
    }
    return 0u;
}
uint32_t Win::gl_color3ubv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 3u)) {
        const uint32_t c = uint32_t{p[0]} | (uint32_t{p[1]} << 8) | (uint32_t{p[2]} << 16);
        gl_ring().push2(GlCmdRing::kColor3ub, c);
    }
    return 0u;
}
uint32_t Win::gl_color4f(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push5(GlCmdRing::kColor4f, arg(regs, 0), arg(regs, 1), arg(regs, 2), arg(regs, 3));
    return 0u;
}
uint32_t Win::gl_color4ub(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) {
        const uint32_t c = (arg(regs, 0) & 0xFFu) | ((arg(regs, 1) & 0xFFu) << 8) |
                           ((arg(regs, 2) & 0xFFu) << 16) | ((arg(regs, 3) & 0xFFu) << 24);
        gl_ring().push2(GlCmdRing::kColor4ub, c);
    }
    return 0u;
}
uint32_t Win::gl_color4fv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 16u)) {
        uint32_t v[4]; memcpy(v, p, 16u);
        gl_ring().push5(GlCmdRing::kColor4f, v[0], v[1], v[2], v[3]);
    }
    return 0u;
}
uint32_t Win::gl_color4ubv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 4u)) {
        uint32_t c = 0u; memcpy(&c, p, 4u);
        gl_ring().push2(GlCmdRing::kColor4ub, c);
    }
    return 0u;
}
uint32_t Win::gl_normal3f(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push4(GlCmdRing::kNormal3f, arg(regs, 0), arg(regs, 1), arg(regs, 2));
    return 0u;
}
uint32_t Win::gl_normal3fv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 12u)) {
        uint32_t v[3]; memcpy(v, p, 12u);
        gl_ring().push4(GlCmdRing::kNormal3f, v[0], v[1], v[2]);
    }
    return 0u;
}
uint32_t Win::gl_normal3d(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push4(GlCmdRing::kNormal3f,
                                    f2u(static_cast<float>(darg(*this, regs, 0))),
                                    f2u(static_cast<float>(darg(*this, regs, 2))),
                                    f2u(static_cast<float>(darg(*this, regs, 4))));
    return 0u;
}
uint32_t Win::gl_texcoord1f(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push2(GlCmdRing::kTexCoord1f, arg(regs, 0));
    return 0u;
}
uint32_t Win::gl_texcoord2f(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push3(GlCmdRing::kTexCoord2f, arg(regs, 0), arg(regs, 1));
    return 0u;
}
uint32_t Win::gl_texcoord2d(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push3(GlCmdRing::kTexCoord2f,
                                    f2u(static_cast<float>(darg(*this, regs, 0))),
                                    f2u(static_cast<float>(darg(*this, regs, 2))));
    return 0u;
}
uint32_t Win::gl_texcoord2fv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 8u)) {
        uint32_t v[2]; memcpy(v, p, 8u);
        gl_ring().push3(GlCmdRing::kTexCoord2f, v[0], v[1]);
    }
    return 0u;
}
uint32_t Win::gl_texcoord2dv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 0), 16u)) {
        GLdouble v[2]; memcpy(v, p, 16u);
        gl_ring().push3(GlCmdRing::kTexCoord2f, f2u(static_cast<float>(v[0])), f2u(static_cast<float>(v[1])));
    }
    return 0u;
}
uint32_t Win::gl_multitexcoord2f(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push4(GlCmdRing::kMultiTexCoord2f, arg(regs, 0), arg(regs, 1), arg(regs, 2));
    return 0u;
}
uint32_t Win::gl_multitexcoord2fv(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) if (const uint8_t* p = gptr(arg(regs, 1), 8u)) {
        uint32_t v[2]; memcpy(v, p, 8u);
        gl_ring().push4(GlCmdRing::kMultiTexCoord2f, arg(regs, 0), v[0], v[1]);
    }
    return 0u;
}
uint32_t Win::gl_rectf(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) gl_ring().push5(GlCmdRing::kRectf, arg(regs, 0), arg(regs, 1), arg(regs, 2), arg(regs, 3));
    return 0u;
}

namespace {

static uint32_t gl_type_bytes(GLenum type) {
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE: return 1u;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT: return 2u;
    case GL_INT:
    case GL_UNSIGNED_INT:
    case GL_FLOAT: return 4u;
    case GL_DOUBLE: return 8u;
    case 0x1407 /* GL_2_BYTES */: return 2u;
    case 0x1408 /* GL_3_BYTES */: return 3u;
    case 0x1409 /* GL_4_BYTES */: return 4u;
    default: return 0u;
    }
}

static uint64_t gl_image_bytes(GLsizei w, GLsizei h, GLenum format, GLenum type, uint32_t align,
                               uint32_t row_len, uint32_t skip_rows, uint32_t skip_pixels) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return 0u;
    if (skip_rows > 65536u || skip_pixels > 65536u) return 0u;
    uint32_t bpp = 0u;
    switch (type) {
    case 0x8032 /* GL_UNSIGNED_BYTE_3_3_2 */:
    case 0x8362 /* GL_UNSIGNED_BYTE_2_3_3_REV */: bpp = 1u; break;
    case 0x8363 /* GL_UNSIGNED_SHORT_5_6_5 */:
    case 0x8364 /* GL_UNSIGNED_SHORT_5_6_5_REV */:
    case 0x8033 /* GL_UNSIGNED_SHORT_4_4_4_4 */:
    case 0x8365 /* GL_UNSIGNED_SHORT_4_4_4_4_REV */:
    case 0x8034 /* GL_UNSIGNED_SHORT_5_5_5_1 */:
    case 0x8366 /* GL_UNSIGNED_SHORT_1_5_5_5_REV */: bpp = 2u; break;
    case 0x8035 /* GL_UNSIGNED_INT_8_8_8_8 */:
    case 0x8367 /* GL_UNSIGNED_INT_8_8_8_8_REV */:
    case 0x8036 /* GL_UNSIGNED_INT_10_10_10_2 */:
    case 0x8368 /* GL_UNSIGNED_INT_2_10_10_10_REV */: bpp = 4u; break;
    default: {
        uint32_t comps = 0u;
        switch (format) {
        case GL_RED: case GL_GREEN: case GL_BLUE: case GL_ALPHA:
        case GL_LUMINANCE: case GL_DEPTH_COMPONENT: case GL_STENCIL_INDEX:
        case 0x1900 /* GL_COLOR_INDEX */: comps = 1u; break;
        case GL_LUMINANCE_ALPHA: comps = 2u; break;
        case GL_RGB: case 0x80E0 /* GL_BGR */: comps = 3u; break;
        case GL_RGBA: case 0x80E1 /* GL_BGRA */: comps = 4u; break;
        default: return 0u;
        }
        const uint32_t tb = gl_type_bytes(type);
        if (!tb) return 0u;
        bpp = comps * tb;
        break;
    }
    }
    const uint32_t eff_align = (align == 1u || align == 2u || align == 4u || align == 8u) ? align : 4u;
    const uint64_t row_px = row_len > 0u ? row_len : static_cast<uint64_t>(w);
    if (row_px < static_cast<uint64_t>(w) || row_px > 65536ull) return 0u;
    const uint64_t raw_row = row_px * bpp;
    const uint64_t stride = (raw_row + eff_align - 1ull) & ~static_cast<uint64_t>(eff_align - 1u);
    const uint64_t total_rows = static_cast<uint64_t>(skip_rows) + static_cast<uint64_t>(h);
    const uint64_t skip_px_bytes = static_cast<uint64_t>(skip_pixels) * bpp;
    const uint64_t last_row = static_cast<uint64_t>(w) * bpp;
    const uint64_t tail = skip_px_bytes + last_row;
    const uint64_t body = (total_rows - 1ull) * stride;
    const uint64_t eff_tail = tail > stride ? tail : stride;
    return body + eff_tail;
}

static bool gl_array_slot(GLenum cap, uint32_t& idx) {
    if (cap == GL_VERTEX_ARRAY) { idx = 0u; return true; }
    if (cap == GL_COLOR_ARRAY) { idx = 1u; return true; }
    if (cap == GL_NORMAL_ARRAY) { idx = 2u; return true; }
    return false;
}

static bool gl_valid_vtx_type(GLenum ty) {
    return ty == GL_SHORT || ty == GL_INT || ty == GL_FLOAT || ty == GL_DOUBLE;
}

static bool gl_valid_nrm_type(GLenum ty) {
    return ty == GL_BYTE || ty == GL_SHORT || ty == GL_INT || ty == GL_FLOAT || ty == GL_DOUBLE;
}

} // namespace

uint32_t Win::gl_enable_client_state(Machine&, abi::x86::VmRegs& regs) {
    const GLenum cap = arg(regs, 0);
    uint32_t slot = 0u;
    if (gl_array_slot(cap, slot)) _gl_array_enabled |= (1u << slot);
    else if (cap == GL_TEXTURE_COORD_ARRAY) _gl_tex_array_enabled |= (1u << _gl_client_tex_unit);
    if (_gl_active) { gl_ring_flush(); glEnableClientState(cap); }
    return 0u;
}
uint32_t Win::gl_disable_client_state(Machine&, abi::x86::VmRegs& regs) {
    const GLenum cap = arg(regs, 0);
    uint32_t slot = 0u;
    if (gl_array_slot(cap, slot)) _gl_array_enabled &= ~(1u << slot);
    else if (cap == GL_TEXTURE_COORD_ARRAY) _gl_tex_array_enabled &= ~(1u << _gl_client_tex_unit);
    if (_gl_active) { gl_ring_flush(); glDisableClientState(cap); }
    return 0u;
}
uint32_t Win::gl_vertex_pointer(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t sz = arg(regs, 0), ty = arg(regs, 1), st = arg(regs, 2), ptr_va = arg(regs, 3);
    if (sz < 2u || sz > 4u || !gl_valid_vtx_type(ty) || static_cast<int32_t>(st) < 0) return 0u;
    const void* ptr = _gl_bound_vbo ? reinterpret_cast<const void*>(static_cast<uintptr_t>(ptr_va)) : (ptr_va ? gptr(ptr_va, 1u) : nullptr);
    if (!_gl_bound_vbo && ptr_va && !ptr) return 0u;
    _gl_arrays[0] = {ptr_va, sz, ty, st, _gl_bound_vbo != 0};
    if (_gl_active) { gl_ring_flush(); glVertexPointer(static_cast<GLint>(sz), ty, static_cast<GLsizei>(st), ptr); }
    return 0u;
}
uint32_t Win::gl_color_pointer(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t sz = arg(regs, 0), ty = arg(regs, 1), st = arg(regs, 2), ptr_va = arg(regs, 3);
    if ((sz != 3u && sz != 4u) || !gl_type_bytes(ty) || static_cast<int32_t>(st) < 0) return 0u;
    const void* ptr = _gl_bound_vbo ? reinterpret_cast<const void*>(static_cast<uintptr_t>(ptr_va)) : (ptr_va ? gptr(ptr_va, 1u) : nullptr);
    if (!_gl_bound_vbo && ptr_va && !ptr) return 0u;
    _gl_arrays[1] = {ptr_va, sz, ty, st, _gl_bound_vbo != 0};
    if (_gl_active) { gl_ring_flush(); glColorPointer(static_cast<GLint>(sz), ty, static_cast<GLsizei>(st), ptr); }
    return 0u;
}
uint32_t Win::gl_normal_pointer(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t ty = arg(regs, 0), st = arg(regs, 1), ptr_va = arg(regs, 2);
    if (!gl_valid_nrm_type(ty) || static_cast<int32_t>(st) < 0) return 0u;
    const void* ptr = _gl_bound_vbo ? reinterpret_cast<const void*>(static_cast<uintptr_t>(ptr_va)) : (ptr_va ? gptr(ptr_va, 1u) : nullptr);
    if (!_gl_bound_vbo && ptr_va && !ptr) return 0u;
    _gl_arrays[2] = {ptr_va, 3u, ty, st, _gl_bound_vbo != 0};
    if (_gl_active) { gl_ring_flush(); glNormalPointer(ty, static_cast<GLsizei>(st), ptr); }
    return 0u;
}
uint32_t Win::gl_texcoord_pointer(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t sz = arg(regs, 0), ty = arg(regs, 1), st = arg(regs, 2), ptr_va = arg(regs, 3);
    if (sz < 1u || sz > 4u || !gl_valid_vtx_type(ty) || static_cast<int32_t>(st) < 0) return 0u;
    const void* ptr = _gl_bound_vbo ? reinterpret_cast<const void*>(static_cast<uintptr_t>(ptr_va)) : (ptr_va ? gptr(ptr_va, 1u) : nullptr);
    if (!_gl_bound_vbo && ptr_va && !ptr) return 0u;
    _gl_tex_arrays[_gl_client_tex_unit] = {ptr_va, sz, ty, st, _gl_bound_vbo != 0};
    if (_gl_active) { gl_ring_flush(); glTexCoordPointer(static_cast<GLint>(sz), ty, static_cast<GLsizei>(st), ptr); }
    return 0u;
}
uint32_t Win::gl_draw_arrays(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    const GLint first = static_cast<GLint>(arg(regs, 1));
    const GLsizei count = static_cast<GLsizei>(arg(regs, 2));
    if (first < 0 || count <= 0) return 0u;
    const uint64_t end_v = static_cast<uint64_t>(first) + static_cast<uint64_t>(count);
    auto check_arr = [&](const GlArrayState& a) -> bool {
        if (a.vbo) return true;
        const uint32_t tb = gl_type_bytes(a.type);
        if (!tb || a.size == 0 || a.size > 4u || !a.va) return false;
        const uint64_t elem = static_cast<uint64_t>(a.size) * tb;
        const uint64_t step = a.stride ? a.stride : elem;
        const uint64_t need = (end_v - 1ull) * step + elem;
        return need <= _arena_size && gptr(a.va, static_cast<uint32_t>(need)) != nullptr;
    };
    for (uint32_t i = 0; i < 3u; ++i) {
        if ((_gl_array_enabled & (1u << i)) && !check_arr(_gl_arrays[i])) return 0u;
    }
    for (uint32_t u = 0; u < 8u; ++u) {
        if ((_gl_tex_array_enabled & (1u << u)) && !check_arr(_gl_tex_arrays[u])) return 0u;
    }
    gl_ring_flush();
    glDrawArrays(arg(regs, 0), first, count);
    return 0u;
}
uint32_t Win::gl_draw_elements(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    const GLenum mode = arg(regs, 0);
    const GLsizei count = static_cast<GLsizei>(arg(regs, 1));
    const GLenum type = arg(regs, 2);
    const uint32_t idx_va = arg(regs, 3);
    if (count <= 0) return 0u;
    const uint32_t itb = (type == GL_UNSIGNED_BYTE) ? 1u : (type == GL_UNSIGNED_SHORT) ? 2u : (type == GL_UNSIGNED_INT) ? 4u : 0u;
    if (!itb) return 0u;
    const void* idx = nullptr;
    uint32_t max_idx = 0u;
    if (_gl_bound_ibo) {
        idx = reinterpret_cast<const void*>(static_cast<uintptr_t>(idx_va));
    } else {
        const uint64_t ibytes = static_cast<uint64_t>(count) * itb;
        if (ibytes > _arena_size) return 0u;
        const uint8_t* ip = gptr(idx_va, static_cast<uint32_t>(ibytes));
        if (!ip) return 0u;
        idx = ip;
        if (_gl_array_enabled || _gl_tex_array_enabled) {
            for (GLsizei i = 0; i < count; ++i) {
                uint32_t v = 0u;
                if (itb == 1u) v = ip[i];
                else if (itb == 2u) { uint16_t u = 0; memcpy(&u, ip + static_cast<size_t>(i) * 2u, 2u); v = u; }
                else memcpy(&v, ip + static_cast<size_t>(i) * 4u, 4u);
                if (v > max_idx) max_idx = v;
            }
        }
    }
    if (_gl_bound_ibo) {
        // Reject unvalidated client-side vertex arrays when indices live in a GPU IBO.
        for (uint32_t i = 0; i < 3u; ++i) {
            if ((_gl_array_enabled & (1u << i)) && !_gl_arrays[i].vbo) return 0u;
        }
        for (uint32_t u = 0; u < 8u; ++u) {
            if ((_gl_tex_array_enabled & (1u << u)) && !_gl_tex_arrays[u].vbo) return 0u;
        }
    } else {
        auto check_arr = [&](const GlArrayState& a) -> bool {
            if (a.vbo) return true;
            const uint32_t tb = gl_type_bytes(a.type);
            if (!tb || a.size == 0 || a.size > 4u || !a.va) return false;
            const uint64_t elem = static_cast<uint64_t>(a.size) * tb;
            const uint64_t step = a.stride ? a.stride : elem;
            const uint64_t need = static_cast<uint64_t>(max_idx) * step + elem;
            return need <= _arena_size && gptr(a.va, static_cast<uint32_t>(need)) != nullptr;
        };
        for (uint32_t i = 0; i < 3u; ++i) {
            if ((_gl_array_enabled & (1u << i)) && !check_arr(_gl_arrays[i])) return 0u;
        }
        for (uint32_t u = 0; u < 8u; ++u) {
            if ((_gl_tex_array_enabled & (1u << u)) && !check_arr(_gl_tex_arrays[u])) return 0u;
        }
    }
    gl_ring_flush();
    glDrawElements(mode, count, type, idx);
    return 0u;
}
uint32_t Win::gl_array_element(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    const GLint idx = static_cast<GLint>(arg(regs, 0));
    if (idx < 0) return 0u;
    auto check_arr = [&](const GlArrayState& a) -> bool {
        if (a.vbo) return true;
        const uint32_t tb = gl_type_bytes(a.type);
        if (!tb || a.size == 0 || a.size > 4u || !a.va) return false;
        const uint64_t elem = static_cast<uint64_t>(a.size) * tb;
        const uint64_t step = a.stride ? a.stride : elem;
        const uint64_t need = static_cast<uint64_t>(idx) * step + elem;
        return need <= _arena_size && gptr(a.va, static_cast<uint32_t>(need)) != nullptr;
    };
    for (uint32_t i = 0; i < 3u; ++i) {
        if ((_gl_array_enabled & (1u << i)) && !check_arr(_gl_arrays[i])) return 0u;
    }
    for (uint32_t u = 0; u < 8u; ++u) {
        if ((_gl_tex_array_enabled & (1u << u)) && !check_arr(_gl_tex_arrays[u])) return 0u;
    }
    gl_ring_flush();
    glArrayElement(idx);
    return 0u;
}
uint32_t Win::gl_lock_arrays_ext(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glLockArraysEXT(static_cast<GLint>(arg(regs, 0)), static_cast<GLsizei>(arg(regs, 1))); }
    return 0u;
}
uint32_t Win::gl_unlock_arrays_ext(Machine&, abi::x86::VmRegs&) { if (_gl_active) { gl_ring_flush(); glUnlockArraysEXT(); } return 0u; }

uint32_t Win::gl_gen_buffers(Machine&, abi::x86::VmRegs& regs) {
    const GLsizei n = static_cast<GLsizei>(arg(regs, 0));
    const uint32_t dst = arg(regs, 1);
    if (_gl_active && n > 0 && n <= 4096 && dst && gptr(dst, static_cast<uint32_t>(n) * 4u)) {
        gl_ring_flush();
        std::vector<GLuint> ids(static_cast<size_t>(n));
        glGenBuffers(n, ids.data());
        memcpy(gptr(dst, static_cast<uint32_t>(n) * 4u), ids.data(), static_cast<size_t>(n) * 4u);
    }
    return 0u;
}
uint32_t Win::gl_delete_buffers(Machine&, abi::x86::VmRegs& regs) {
    const GLsizei n = static_cast<GLsizei>(arg(regs, 0));
    const uint32_t src = arg(regs, 1);
    if (_gl_active && n > 0 && n <= 4096 && src && gptr(src, static_cast<uint32_t>(n) * 4u)) {
        gl_ring_flush();
        std::vector<GLuint> ids(static_cast<size_t>(n));
        memcpy(ids.data(), gptr(src, static_cast<uint32_t>(n) * 4u), static_cast<size_t>(n) * 4u);
        glDeleteBuffers(n, ids.data());
    }
    return 0u;
}
uint32_t Win::gl_bind_buffer(Machine&, abi::x86::VmRegs& regs) {
    const GLenum target = arg(regs, 0);
    const GLuint id = arg(regs, 1);
    if (target == GL_ARRAY_BUFFER) _gl_bound_vbo = id;
    else if (target == GL_ELEMENT_ARRAY_BUFFER) _gl_bound_ibo = id;
    if (_gl_active) { gl_ring_flush(); glBindBuffer(target, id); }
    return 0u;
}
uint32_t Win::gl_buffer_data(Machine&, abi::x86::VmRegs& regs) {
    const int32_t sz32 = static_cast<int32_t>(arg(regs, 1));
    if (sz32 < 0 || static_cast<uint32_t>(sz32) > _arena_size) return 0u;
    const GLsizeiptr sz = static_cast<GLsizeiptr>(sz32);
    const uint32_t data_va = arg(regs, 2);
    const void* p = nullptr;
    if (data_va && sz > 0) {
        p = gptr(data_va, static_cast<uint32_t>(sz));
        if (!p) return 0u;
    }
    if (_gl_active) { gl_ring_flush(); glBufferData(arg(regs, 0), sz, p, arg(regs, 3)); }
    return 0u;
}
uint32_t Win::gl_buffer_sub_data(Machine&, abi::x86::VmRegs& regs) {
    const int32_t off32 = static_cast<int32_t>(arg(regs, 1));
    const int32_t sz32 = static_cast<int32_t>(arg(regs, 2));
    if (off32 < 0 || sz32 <= 0 || static_cast<uint32_t>(sz32) > _arena_size) return 0u;
    const uint32_t data_va = arg(regs, 3);
    const void* p = data_va ? gptr(data_va, static_cast<uint32_t>(sz32)) : nullptr;
    if (_gl_active && p) { gl_ring_flush(); glBufferSubData(arg(regs, 0), static_cast<GLintptr>(off32), static_cast<GLsizeiptr>(sz32), p); }
    return 0u;
}

uint32_t Win::gl_lightf(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glLightf(arg(regs, 0), arg(regs, 1), farg(*this, regs, 2)); } return 0u; }
uint32_t Win::gl_lighti(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glLightf(arg(regs, 0), arg(regs, 1), static_cast<GLfloat>(static_cast<int32_t>(arg(regs, 2)))); } return 0u; }
uint32_t Win::gl_lightfv(Machine&, abi::x86::VmRegs& regs) {
    const GLenum p = arg(regs, 1);
    const uint32_t n = (p == GL_SPOT_DIRECTION) ? 3u : ((p == GL_AMBIENT || p == GL_DIFFUSE || p == GL_SPECULAR || p == GL_POSITION) ? 4u : 1u);
    if (_gl_active) if (const uint8_t* ptr = gptr(arg(regs, 2), n * 4u)) { gl_ring_flush(); GLfloat v[4]{}; memcpy(v, ptr, n * 4u); glLightfv(arg(regs, 0), p, v); }
    return 0u;
}
uint32_t Win::gl_light_modelf(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glLightModelf(arg(regs, 0), farg(*this, regs, 1)); } return 0u; }
uint32_t Win::gl_light_modeli(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glLightModeli(arg(regs, 0), static_cast<GLint>(arg(regs, 1))); } return 0u; }
uint32_t Win::gl_light_modelfv(Machine&, abi::x86::VmRegs& regs) {
    const GLenum p = arg(regs, 0);
    const uint32_t n = (p == GL_LIGHT_MODEL_AMBIENT) ? 4u : 1u;
    if (_gl_active) if (const uint8_t* ptr = gptr(arg(regs, 1), n * 4u)) { gl_ring_flush(); GLfloat v[4]{}; memcpy(v, ptr, n * 4u); glLightModelfv(p, v); }
    return 0u;
}
uint32_t Win::gl_materialf(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glMaterialf(arg(regs, 0), arg(regs, 1), farg(*this, regs, 2)); } return 0u; }
uint32_t Win::gl_materiali(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glMateriali(arg(regs, 0), arg(regs, 1), static_cast<GLint>(arg(regs, 2))); } return 0u; }
uint32_t Win::gl_materialfv(Machine&, abi::x86::VmRegs& regs) {
    const GLenum p = arg(regs, 1);
    const uint32_t n = (p == GL_SHININESS) ? 1u : 4u;
    if (_gl_active) if (const uint8_t* ptr = gptr(arg(regs, 2), n * 4u)) { gl_ring_flush(); GLfloat v[4]{}; memcpy(v, ptr, n * 4u); glMaterialfv(arg(regs, 0), p, v); }
    return 0u;
}
uint32_t Win::gl_color_material(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glColorMaterial(arg(regs, 0), arg(regs, 1)); } return 0u; }

uint32_t Win::gl_gen_textures(Machine&, abi::x86::VmRegs& regs) {
    const GLsizei n = static_cast<GLsizei>(arg(regs, 0));
    const uint32_t dst = arg(regs, 1);
    if (_gl_active && n > 0 && n <= 8192 && dst && gptr(dst, static_cast<uint32_t>(n) * 4u)) {
        gl_ring_flush();
        std::vector<GLuint> ids(static_cast<size_t>(n));
        glGenTextures(n, ids.data());
        memcpy(gptr(dst, static_cast<uint32_t>(n) * 4u), ids.data(), static_cast<size_t>(n) * 4u);
    }
    return 0u;
}
uint32_t Win::gl_delete_textures(Machine&, abi::x86::VmRegs& regs) {
    const GLsizei n = static_cast<GLsizei>(arg(regs, 0));
    const uint32_t src = arg(regs, 1);
    if (_gl_active && n > 0 && n <= 8192 && src && gptr(src, static_cast<uint32_t>(n) * 4u)) {
        gl_ring_flush();
        std::vector<GLuint> ids(static_cast<size_t>(n));
        memcpy(ids.data(), gptr(src, static_cast<uint32_t>(n) * 4u), static_cast<size_t>(n) * 4u);
        glDeleteTextures(n, ids.data());
    }
    return 0u;
}
uint32_t Win::gl_bind_texture(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glBindTexture(arg(regs, 0), arg(regs, 1)); } return 0u; }
uint32_t Win::gl_is_texture(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    gl_ring_flush();
    return glIsTexture(arg(regs, 0));
}
uint32_t Win::gl_tex_image_2d(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    const GLsizei w = static_cast<GLsizei>(arg(regs, 3));
    const GLsizei h = static_cast<GLsizei>(arg(regs, 4));
    const GLint border = static_cast<GLint>(arg(regs, 5));
    const GLenum fmt = arg(regs, 6), type = arg(regs, 7);
    const uint32_t pva = arg(regs, 8);
    const void* p = nullptr;
    if (pva) {
        if (border < 0 || border > 1) return 0u;
        const uint64_t bytes = gl_image_bytes(w + border * 2, h + border * 2, fmt, type,
                                              _gl_unpack_align, _gl_unpack_row_len, _gl_unpack_skip_rows, _gl_unpack_skip_pixels);
        if (!bytes || bytes > _arena_size) return 0u;
        p = gptr(pva, static_cast<uint32_t>(bytes));
        if (!p) return 0u;
    }
    gl_ring_flush();
    glTexImage2D(arg(regs, 0), static_cast<GLint>(arg(regs, 1)), static_cast<GLint>(arg(regs, 2)),
                 w, h, border, fmt, type, p);
    return 0u;
}
uint32_t Win::gl_tex_sub_image_2d(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    const GLsizei w = static_cast<GLsizei>(arg(regs, 4));
    const GLsizei h = static_cast<GLsizei>(arg(regs, 5));
    const GLenum fmt = arg(regs, 6), type = arg(regs, 7);
    const uint32_t pva = arg(regs, 8);
    if (!pva) return 0u;
    const uint64_t bytes = gl_image_bytes(w, h, fmt, type, _gl_unpack_align, _gl_unpack_row_len, _gl_unpack_skip_rows, _gl_unpack_skip_pixels);
    if (!bytes || bytes > _arena_size) return 0u;
    const void* p = gptr(pva, static_cast<uint32_t>(bytes));
    if (!p) return 0u;
    gl_ring_flush();
    glTexSubImage2D(arg(regs, 0), static_cast<GLint>(arg(regs, 1)), static_cast<GLint>(arg(regs, 2)),
                    static_cast<GLint>(arg(regs, 3)), w, h, fmt, type, p);
    return 0u;
}
uint32_t Win::gl_copy_tex_image_2d(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) {
        gl_ring_flush();
        glCopyTexImage2D(arg(regs, 0), static_cast<GLint>(arg(regs, 1)), arg(regs, 2),
                         static_cast<GLint>(arg(regs, 3)), static_cast<GLint>(arg(regs, 4)),
                         static_cast<GLsizei>(arg(regs, 5)), static_cast<GLsizei>(arg(regs, 6)),
                         static_cast<GLint>(arg(regs, 7)));
    }
    return 0u;
}
uint32_t Win::gl_copy_tex_sub_image_2d(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) {
        gl_ring_flush();
        glCopyTexSubImage2D(arg(regs, 0), static_cast<GLint>(arg(regs, 1)), static_cast<GLint>(arg(regs, 2)),
                            static_cast<GLint>(arg(regs, 3)), static_cast<GLint>(arg(regs, 4)),
                            static_cast<GLint>(arg(regs, 5)), static_cast<GLsizei>(arg(regs, 6)),
                            static_cast<GLsizei>(arg(regs, 7)));
    }
    return 0u;
}
uint32_t Win::gl_tex_parameteri(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glTexParameteri(arg(regs, 0), arg(regs, 1), static_cast<GLint>(arg(regs, 2))); }
    return 0u;
}
uint32_t Win::gl_tex_parameterf(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glTexParameterf(arg(regs, 0), arg(regs, 1), farg(*this, regs, 2)); }
    return 0u;
}
uint32_t Win::gl_tex_parameterfv(Machine&, abi::x86::VmRegs& regs) {
    const GLenum p = arg(regs, 1);
    const uint32_t n = (p == GL_TEXTURE_BORDER_COLOR) ? 4u : 1u;
    if (_gl_active) if (const uint8_t* ptr = gptr(arg(regs, 2), n * 4u)) { gl_ring_flush(); GLfloat v[4]{}; memcpy(v, ptr, n * 4u); glTexParameterfv(arg(regs, 0), p, v); }
    return 0u;
}
uint32_t Win::gl_tex_envi(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glTexEnvi(arg(regs, 0), arg(regs, 1), static_cast<GLint>(arg(regs, 2))); }
    return 0u;
}
uint32_t Win::gl_tex_envf(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glTexEnvf(arg(regs, 0), arg(regs, 1), farg(*this, regs, 2)); }
    return 0u;
}
uint32_t Win::gl_tex_envfv(Machine&, abi::x86::VmRegs& regs) {
    const GLenum p = arg(regs, 1);
    const uint32_t n = (p == GL_TEXTURE_ENV_COLOR) ? 4u : 1u;
    if (_gl_active) if (const uint8_t* ptr = gptr(arg(regs, 2), n * 4u)) { gl_ring_flush(); GLfloat v[4]{}; memcpy(v, ptr, n * 4u); glTexEnvfv(arg(regs, 0), p, v); }
    return 0u;
}
uint32_t Win::gl_pixel_storei(Machine&, abi::x86::VmRegs& regs) {
    const GLenum pname = arg(regs, 0);
    const GLint param = static_cast<GLint>(arg(regs, 1));
    if (pname == 0x806Bu /* GL_PACK_SKIP_IMAGES */ || pname == 0x806Cu /* GL_PACK_IMAGE_HEIGHT */ ||
        pname == 0x806Du /* GL_UNPACK_SKIP_IMAGES */ || pname == 0x806Eu /* GL_UNPACK_IMAGE_HEIGHT */) {
        return 0u;
    }
    if (pname == GL_PACK_ALIGNMENT) {
        if (param != 1 && param != 2 && param != 4 && param != 8) return 0u;
        _gl_pack_align = static_cast<uint32_t>(param);
    } else if (pname == GL_UNPACK_ALIGNMENT) {
        if (param != 1 && param != 2 && param != 4 && param != 8) return 0u;
        _gl_unpack_align = static_cast<uint32_t>(param);
    } else if (pname == 0x0D02 /* GL_PACK_ROW_LENGTH */) {
        if (param < 0) return 0u;
        _gl_pack_row_len = static_cast<uint32_t>(param);
    } else if (pname == 0x0CF2 /* GL_UNPACK_ROW_LENGTH */) {
        if (param < 0) return 0u;
        _gl_unpack_row_len = static_cast<uint32_t>(param);
    } else if (pname == 0x0D03 /* GL_PACK_SKIP_ROWS */) {
        if (param < 0) return 0u;
        _gl_pack_skip_rows = static_cast<uint32_t>(param);
    } else if (pname == 0x0D04 /* GL_PACK_SKIP_PIXELS */) {
        if (param < 0) return 0u;
        _gl_pack_skip_pixels = static_cast<uint32_t>(param);
    } else if (pname == 0x0CF3 /* GL_UNPACK_SKIP_ROWS */) {
        if (param < 0) return 0u;
        _gl_unpack_skip_rows = static_cast<uint32_t>(param);
    } else if (pname == 0x0CF4 /* GL_UNPACK_SKIP_PIXELS */) {
        if (param < 0) return 0u;
        _gl_unpack_skip_pixels = static_cast<uint32_t>(param);
    }
    if (_gl_active) { gl_ring_flush(); glPixelStorei(pname, param); }
    return 0u;
}
uint32_t Win::gl_active_texture(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glActiveTexture(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_client_active_texture(Machine&, abi::x86::VmRegs& regs) {
    const GLenum tex = arg(regs, 0);
    if (tex < GL_TEXTURE0 || tex >= GL_TEXTURE0 + 8u) return 0u;
    _gl_client_tex_unit = tex - GL_TEXTURE0;
    if (_gl_active) { gl_ring_flush(); glClientActiveTexture(tex); }
    return 0u;
}
uint32_t Win::gl_read_pixels(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    const GLsizei w = static_cast<GLsizei>(arg(regs, 2)), h = static_cast<GLsizei>(arg(regs, 3));
    const GLenum fmt = arg(regs, 4), type = arg(regs, 5);
    const uint32_t dst = arg(regs, 6);
    if (!dst) return 0u;
    const uint64_t bytes = gl_image_bytes(w, h, fmt, type, _gl_pack_align, _gl_pack_row_len, _gl_pack_skip_rows, _gl_pack_skip_pixels);
    if (!bytes || bytes > _arena_size) return 0u;
    if (uint8_t* p = gptr(dst, static_cast<uint32_t>(bytes))) {
        gl_ring_flush();
        glReadPixels(static_cast<GLint>(arg(regs, 0)), static_cast<GLint>(arg(regs, 1)), w, h, fmt, type, p);
    }
    return 0u;
}
uint32_t Win::gl_draw_pixels(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    const GLsizei w = static_cast<GLsizei>(arg(regs, 0)), h = static_cast<GLsizei>(arg(regs, 1));
    const GLenum fmt = arg(regs, 2), type = arg(regs, 3);
    const uint32_t src = arg(regs, 4);
    if (!src) return 0u;
    const uint64_t bytes = gl_image_bytes(w, h, fmt, type, _gl_unpack_align, _gl_unpack_row_len, _gl_unpack_skip_rows, _gl_unpack_skip_pixels);
    if (!bytes || bytes > _arena_size) return 0u;
    if (const uint8_t* p = gptr(src, static_cast<uint32_t>(bytes))) {
        gl_ring_flush();
        glDrawPixels(w, h, fmt, type, p);
    }
    return 0u;
}
uint32_t Win::gl_raster_pos2i(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glRasterPos2i(static_cast<GLint>(arg(regs, 0)), static_cast<GLint>(arg(regs, 1))); }
    return 0u;
}
uint32_t Win::gl_raster_pos2f(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glRasterPos2f(farg(*this, regs, 0), farg(*this, regs, 1)); }
    return 0u;
}

uint32_t Win::gl_gen_lists(Machine&, abi::x86::VmRegs& regs) { if (!_gl_active) return 0u; gl_ring_flush(); return glGenLists(static_cast<GLsizei>(arg(regs, 0))); }
uint32_t Win::gl_delete_lists(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glDeleteLists(arg(regs, 0), static_cast<GLsizei>(arg(regs, 1))); } return 0u; }
uint32_t Win::gl_new_list(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glNewList(arg(regs, 0), arg(regs, 1)); } return 0u; }
uint32_t Win::gl_end_list(Machine&, abi::x86::VmRegs&) { if (_gl_active) { gl_ring_flush(); glEndList(); } return 0u; }
uint32_t Win::gl_call_list(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glCallList(arg(regs, 0)); } return 0u; }
uint32_t Win::gl_call_lists(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    const GLsizei n = static_cast<GLsizei>(arg(regs, 0));
    const GLenum type = arg(regs, 1);
    const uint32_t pva = arg(regs, 2);
    if (n <= 0 || !pva) return 0u;
    const uint32_t tb = gl_type_bytes(type);
    const uint64_t bytes = static_cast<uint64_t>(n) * tb;
    if (!tb || bytes > _arena_size) return 0u;
    if (const uint8_t* p = gptr(pva, static_cast<uint32_t>(bytes))) { gl_ring_flush(); glCallLists(n, type, p); }
    return 0u;
}
uint32_t Win::gl_list_base(Machine&, abi::x86::VmRegs& regs) { if (_gl_active) { gl_ring_flush(); glListBase(arg(regs, 0)); } return 0u; }

// ============================================================================
// GLU32 helpers (gluPerspective, gluLookAt, gluOrtho2D, gluBuild2DMipmaps)
// ============================================================================

uint32_t Win::glu_perspective(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    gl_ring_flush();
    const double fovy = darg(*this, regs, 0);
    const double aspect = darg(*this, regs, 2);
    const double znear = darg(*this, regs, 4);
    const double zfar = darg(*this, regs, 6);
    if (znear <= 0.0 || zfar <= znear || aspect <= 0.0) return 0u;
    const float rad = static_cast<float>(fovy * 0.5 * (3.14159265358979323846 / 180.0));
    const float s = usr::sinf(rad), c = usr::cosf(rad);
    if (c == 0.0f) return 0u;
    const double top = znear * static_cast<double>(s / c);
    const double right = top * aspect;
    glFrustum(-right, right, -top, top, znear, zfar);
    return 0u;
}

uint32_t Win::glu_look_at(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    gl_ring_flush();
    const float ex = static_cast<float>(darg(*this, regs, 0));
    const float ey = static_cast<float>(darg(*this, regs, 2));
    const float ez = static_cast<float>(darg(*this, regs, 4));
    const float cx = static_cast<float>(darg(*this, regs, 6));
    const float cy = static_cast<float>(darg(*this, regs, 8));
    const float cz = static_cast<float>(darg(*this, regs, 10));
    const float ux = static_cast<float>(darg(*this, regs, 12));
    const float uy = static_cast<float>(darg(*this, regs, 14));
    const float uz = static_cast<float>(darg(*this, regs, 16));
    float fx = cx - ex, fy = cy - ey, fz = cz - ez;
    const float fl = usr::sqrtf(fx * fx + fy * fy + fz * fz);
    if (fl > 0.0f) { fx /= fl; fy /= fl; fz /= fl; }
    float sx = fy * uz - fz * uy, sy = fz * ux - fx * uz, sz = fx * uy - fy * ux;
    const float sl = usr::sqrtf(sx * sx + sy * sy + sz * sz);
    if (sl > 0.0f) { sx /= sl; sy /= sl; sz /= sl; }
    const float vx = sy * fz - sz * fy, vy = sz * fx - sx * fz, vz = sx * fy - sy * fx;
    const GLfloat m[16] = {
        sx, vx, -fx, 0.0f,
        sy, vy, -fy, 0.0f,
        sz, vz, -fz, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    glMultMatrixf(m);
    glTranslatef(-ex, -ey, -ez);
    return 0u;
}

uint32_t Win::glu_ortho2d(Machine&, abi::x86::VmRegs& regs) {
    if (_gl_active) { gl_ring_flush(); glOrtho(darg(*this, regs, 0), darg(*this, regs, 2), darg(*this, regs, 4), darg(*this, regs, 6), -1.0, 1.0); }
    return 0u;
}

uint32_t Win::glu_build_2d_mipmaps(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active) return 0u;
    const GLsizei w = static_cast<GLsizei>(arg(regs, 2)), h = static_cast<GLsizei>(arg(regs, 3));
    const GLenum fmt = arg(regs, 4), type = arg(regs, 5);
    const uint32_t pva = arg(regs, 6);
    if (!pva) return 0u;
    const uint64_t bytes = gl_image_bytes(w, h, fmt, type, _gl_unpack_align, _gl_unpack_row_len, _gl_unpack_skip_rows, _gl_unpack_skip_pixels);
    if (!bytes || bytes > _arena_size) return 0u;
    if (const void* p = gptr(pva, static_cast<uint32_t>(bytes))) {
        gl_ring_flush();
        glTexImage2D(arg(regs, 0), 0, static_cast<GLint>(arg(regs, 1)), w, h, 0, fmt, type, p);
    }
    return 0u;
}

uint32_t Win::glu_error_string(Machine&, abi::x86::VmRegs&) {
    constexpr uint32_t kKey = 0xFFFF0001u;
    const auto it = _gl_string_cache.find(kKey);
    if (it != _gl_string_cache.end()) return it->second;
    const uint32_t va = heap_alloc(16u, true);
    if (va) {
        write_cstr(va, 16u, "no error");
        _gl_string_cache[kKey] = va;
    }
    return va;
}

} // namespace vrtl
