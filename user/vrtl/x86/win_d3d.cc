// vrtl: Direct3D 7 via libGL and Direct3D 1 execute buffers via DirectDraw
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "win.h"

#include "GL/gl.h"
#include "libc/stdio.h"
#include "libc/string.h"

#include <cmath>

namespace vrtl {

namespace {

constexpr uint32_t kD3dOk         = 0x00000000u;
constexpr uint32_t kD3dErrInvalid = 0x80070057u;
constexpr uint32_t kD3dErrOutOfMem= 0x8007000Eu;
constexpr uint32_t kD3dErrGeneric = 0x80004005u;

// IID_IDirect3DHALDevice {84E63DE0-46AA-11CF-816F-0000C020156E}
constexpr uint8_t kIidHalDevice[16] = {
    0xE0, 0x3D, 0xE6, 0x84, 0xAA, 0x46, 0xCF, 0x11, 0x81, 0x6F, 0x00, 0x00, 0xC0, 0x20, 0x15, 0x6E
};

// D3DPRIMITIVETYPE
constexpr uint32_t kD3dptPointList     = 1u;
constexpr uint32_t kD3dptLineList      = 2u;
constexpr uint32_t kD3dptLineStrip     = 3u;
constexpr uint32_t kD3dptTriangleList  = 4u;
constexpr uint32_t kD3dptTriangleStrip = 5u;
constexpr uint32_t kD3dptTriangleFan   = 6u;

// D3DFVF flags
constexpr uint32_t kFvfPositionMask = 0x000Eu;
constexpr uint32_t kFvfXyz          = 0x0002u;
constexpr uint32_t kFvfXyzRhw       = 0x0004u;
constexpr uint32_t kFvfNormal       = 0x0010u;
constexpr uint32_t kFvfDiffuse      = 0x0040u;
constexpr uint32_t kFvfSpecular     = 0x0080u;
constexpr uint32_t kFvfTexCountMask = 0x0F00u;
constexpr uint32_t kFvfTexCountShift= 8u;

// D3DRENDERSTATETYPE
constexpr uint32_t kRsZEnable         = 7u;
constexpr uint32_t kRsFillMode        = 8u;
constexpr uint32_t kRsShadeMode       = 9u;
constexpr uint32_t kRsZWriteEnable    = 14u;
constexpr uint32_t kRsAlphaTestEnable = 15u;
constexpr uint32_t kRsSrcBlend        = 19u;
constexpr uint32_t kRsDestBlend       = 20u;
constexpr uint32_t kRsCullMode        = 22u;
constexpr uint32_t kRsZFunc           = 23u;
constexpr uint32_t kRsAlphaRef        = 24u;
constexpr uint32_t kRsAlphaFunc       = 25u;
constexpr uint32_t kRsDitherEnable    = 26u;
constexpr uint32_t kRsAlphaBlendEnable= 27u;
constexpr uint32_t kRsFogEnable       = 28u;
constexpr uint32_t kRsFogColor        = 34u;
constexpr uint32_t kRsFogTableMode    = 35u;
constexpr uint32_t kRsFogStart        = 36u;
constexpr uint32_t kRsFogEnd          = 37u;
constexpr uint32_t kRsFogDensity      = 38u;
constexpr uint32_t kRsColorKeyEnable  = 41u;
constexpr uint32_t kRsLighting        = 137u;
constexpr uint32_t kRsAmbient         = 139u;

// D3DTEXTURESTAGESTATETYPE
constexpr uint32_t kTssColorOp   = 1u;
constexpr uint32_t kTssAlphaOp   = 4u;
constexpr uint32_t kTssAddressU  = 13u;
constexpr uint32_t kTssAddressV  = 14u;
constexpr uint32_t kTssMagFilter = 16u;
constexpr uint32_t kTssMinFilter = 17u;
constexpr uint32_t kTssMipFilter = 18u;

inline float u32_to_f32(uint32_t u) {
    float f = 0.0f;
    memcpy(&f, &u, 4u);
    return f;
}

inline uint32_t f32_to_u32(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, 4u);
    return u;
}

inline GLenum d3d_cmp_to_gl(uint32_t c) {
    switch (c) {
    case 1u: return GL_NEVER;
    case 2u: return GL_LESS;
    case 3u: return GL_EQUAL;
    case 4u: return GL_LEQUAL;
    case 5u: return GL_GREATER;
    case 6u: return GL_NOTEQUAL;
    case 7u: return GL_GEQUAL;
    case 8u: return GL_ALWAYS;
    default: return GL_LEQUAL;
    }
}

inline GLenum d3d_blend_to_gl(uint32_t b) {
    switch (b) {
    case 1u:  return GL_ZERO;
    case 2u:  return GL_ONE;
    case 3u:  return GL_SRC_COLOR;
    case 4u:  return GL_ONE_MINUS_SRC_COLOR;
    case 5u:  return GL_SRC_ALPHA;
    case 6u:  return GL_ONE_MINUS_SRC_ALPHA;
    case 7u:  return GL_DST_ALPHA;
    case 8u:  return GL_ONE_MINUS_DST_ALPHA;
    case 9u:  return GL_DST_COLOR;
    case 10u: return GL_ONE_MINUS_DST_COLOR;
    case 11u: return GL_SRC_ALPHA_SATURATE;
    default:  return GL_ONE;
    }
}

inline GLenum d3d_prim_to_gl(uint32_t pt) {
    switch (pt) {
    case kD3dptPointList:     return GL_POINTS;
    case kD3dptLineList:      return GL_LINES;
    case kD3dptLineStrip:     return GL_LINE_STRIP;
    case kD3dptTriangleList:  return GL_TRIANGLES;
    case kD3dptTriangleStrip: return GL_TRIANGLE_STRIP;
    case kD3dptTriangleFan:   return GL_TRIANGLE_FAN;
    default:                  return GL_TRIANGLES;
    }
}

void write_d3d_device_desc7(Win& w, uint32_t va) {
    uint8_t* p = w.gptr(va, 236u);
    if (!p) return;
    memset(p, 0, 236u);
    // dwDevCaps: FLOATTLVERTEX | EXECUTESYS/VID | TLVERTEXSYS/VID | TEXTURESYS/VID/NONLOCAL |
    //            DRAWPRIMTLVERTEX | CANRENDERAFTERFLIP | DRAWPRIMITIVES2 | DRAWPRIMITIVES2EX | HWRASTERIZATION
    w.wr32(va + 0u, 0x00083FFFu | 0x00040000u);
    auto fill_prim_caps = [&](uint32_t off) {
        w.wr32(off + 0u, 56u);           // dwSize
        w.wr32(off + 4u, 0x0000007Fu);   // dwMiscCaps (MASKZ | CULLNONE | CULLCW | CULLCCW)
        w.wr32(off + 8u, 0x00050193u);   // dwRasterCaps (DITHER | ZTEST | FOGVERTEX | FOGTABLE | ZBIAS | WFOG | ZFOG)
        w.wr32(off + 12u, 0x000000FFu);  // dwZCmpCaps (all)
        w.wr32(off + 16u, 0x000007FFu);  // dwSrcBlendCaps
        w.wr32(off + 20u, 0x000007FFu);  // dwDestBlendCaps
        w.wr32(off + 24u, 0x000000FFu);  // dwAlphaCmpCaps (all)
        w.wr32(off + 28u, 0x000AAAAA | 0x000000FFu); // dwShadeCaps (Gouraud/Alpha/Fog)
        w.wr32(off + 32u, 0x0000000Du);  // dwTextureCaps (PERSPECTIVE | ALPHA | TRANSPARENCY)
        w.wr32(off + 36u, 0x0000003Fu);  // dwTextureFilterCaps (NEAREST..LINEARMIPLINEAR)
        w.wr32(off + 40u, 0x000000FFu);  // dwTextureBlendCaps
        w.wr32(off + 44u, 0x0000001Fu);  // dwTextureAddressCaps (WRAP | MIRROR | CLAMP | INDEPENDENTUV)
    };
    fill_prim_caps(va + 4u);   // dpcLineCaps
    fill_prim_caps(va + 60u);  // dpcTriCaps
    w.wr32(va + 116u, 0x00000500u); // dwDeviceRenderBitDepth: DDBD_16 | DDBD_32
    w.wr32(va + 120u, 0x00000700u); // dwDeviceZBufferBitDepth: DDBD_16 | DDBD_24 | DDBD_32
    w.wr32(va + 124u, 1u);          // dwMinTextureWidth
    w.wr32(va + 128u, 1u);          // dwMinTextureHeight
    w.wr32(va + 132u, 2048u);       // dwMaxTextureWidth
    w.wr32(va + 136u, 2048u);       // dwMaxTextureHeight
    w.wr32(va + 140u, 2048u);       // dwMaxTextureRepeat
    w.wr32(va + 144u, 2048u);       // dwMaxTextureAspectRatio
    w.wr32(va + 148u, 1u);          // dwMaxAnisotropy
    w.wr32(va + 152u, f32_to_u32(-32768.0f));
    w.wr32(va + 156u, f32_to_u32(-32768.0f));
    w.wr32(va + 160u, f32_to_u32(32768.0f));
    w.wr32(va + 164u, f32_to_u32(32768.0f));
    w.wr32(va + 168u, 0u);
    w.wr32(va + 172u, 0x000000FFu); // dwStencilCaps
    w.wr32(va + 176u, 0x00000002u); // dwFVFCaps (2 texture coord sets)
    w.wr32(va + 180u, 0x00003FFFu); // dwTextureOpCaps
    w.wr16(va + 184u, 2u);          // wMaxTextureBlendStages
    w.wr16(va + 186u, 2u);          // wMaxSimultaneousTextures
    w.wr32(va + 188u, 8u);          // dwMaxActiveLights
    w.wr32(va + 192u, f32_to_u32(1.0e10f)); // dvMaxVertexW
    memcpy(p + 196u, kIidHalDevice, 16u);
    w.wr16(va + 212u, 6u);          // wMaxUserClipPlanes
    w.wr16(va + 214u, 2u);          // wMaxVertexBlendMatrices
    w.wr32(va + 216u, 0x0000003Bu); // dwVertexProcessingCaps
}

struct Mat4 {
    float m[16]{};
    static Mat4 identity() {
        Mat4 r{};
        r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
        return r;
    }
};

Mat4 mul_mat4_d3d(const Mat4& a, const Mat4& b) {
    // Row-major D3D matrix multiplication: out = a * b
    Mat4 o{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            o.m[r * 4 + c] = a.m[r * 4 + 0] * b.m[0 * 4 + c] +
                             a.m[r * 4 + 1] * b.m[1 * 4 + c] +
                             a.m[r * 4 + 2] * b.m[2 * 4 + c] +
                             a.m[r * 4 + 3] * b.m[3 * 4 + c];
        }
    }
    return o;
}

uint32_t fvf_vertex_stride(uint32_t fvf) {
    uint32_t sz = 0u;
    const uint32_t pos = fvf & kFvfPositionMask;
    if (pos == kFvfXyz) sz += 12u;
    else if (pos == kFvfXyzRhw) sz += 16u;
    else if (pos >= 0x0006u) sz += 12u + ((pos - 0x0004u) / 2u) * 4u;
    if (fvf & kFvfNormal)   sz += 12u;
    if (fvf & 0x0020u)      sz += 4u; // reserved1
    if (fvf & kFvfDiffuse)  sz += 4u;
    if (fvf & kFvfSpecular) sz += 4u;
    const uint32_t ntex = (fvf & kFvfTexCountMask) >> kFvfTexCountShift;
    for (uint32_t t = 0; t < ntex && t < 8u; ++t) {
        const uint32_t fmt = (fvf >> (16u + t * 2u)) & 3u;
        // 0=2 floats, 1=3 floats, 2=4 floats, 3=1 float
        const uint32_t nf = (fmt == 3u) ? 1u : (fmt + 2u);
        sz += nf * 4u;
    }
    return sz;
}

} // namespace

struct Win::D3dState {
    uint32_t d3d_com = 0;
    uint32_t vp_x = 0, vp_y = 0, vp_w = 640, vp_h = 480;
    float vp_minz = 0.0f, vp_maxz = 1.0f;
    uint32_t rs[256]{};
    uint32_t tss[8][32]{};
    uint32_t tex_handle[8]{};
    Mat4 world = Mat4::identity();
    Mat4 view  = Mat4::identity();
    Mat4 proj  = Mat4::identity();
    float material[17]{}; // D3DMATERIAL7 (68 bytes)
    uint8_t lights[8][104]{}; // D3DLIGHT7 (104 bytes each)
    bool light_enabled[8]{};
    float clip_planes[6][4]{};
    uint32_t next_sb = 1u;
    std::vector<float> depth;
    std::vector<float> va_pos;
    std::vector<float> va_norm;
    std::vector<float> va_uv;
    std::vector<uint32_t> va_col;
    std::vector<uint16_t> va_idx;

    D3dState() {
        rs[kRsZEnable] = 1u;
        rs[kRsFillMode] = 3u;  // D3DFILL_SOLID
        rs[kRsShadeMode] = 2u; // D3DSHADE_GOURAUD
        rs[kRsZWriteEnable] = 1u;
        rs[kRsSrcBlend] = 2u;  // D3DBLEND_ONE
        rs[kRsDestBlend] = 1u; // D3DBLEND_ZERO
        rs[kRsCullMode] = 3u;  // D3DCULL_CCW
        rs[kRsZFunc] = 4u;     // D3DCMP_LESSEQUAL
        rs[kRsAlphaFunc] = 8u; // D3DCMP_ALWAYS
        rs[kRsDitherEnable] = 1u;
        rs[kRsLighting] = 1u;
        rs[kRsFogDensity] = f32_to_u32(1.0f);
        rs[kRsFogEnd] = f32_to_u32(1.0f);
        for (int s = 0; s < 8; ++s) {
            tss[s][kTssColorOp] = (s == 0) ? 4u /* MODULATE */ : 1u /* DISABLE */;
            tss[s][kTssAlphaOp] = (s == 0) ? 2u /* SELECTARG1 */ : 1u /* DISABLE */;
            tss[s][kTssAddressU] = 1u; // WRAP
            tss[s][kTssAddressV] = 1u; // WRAP
            tss[s][kTssMagFilter] = 2u; // LINEAR
            tss[s][kTssMinFilter] = 2u; // LINEAR
            tss[s][kTssMipFilter] = 1u; // NONE
        }
    }
};

void Win::register_d3d() {
    auto m = [&](const char* label, uint8_t argc, ApiFn fn) {
        return register_com_method(label, argc, fn);
    };

    _vt_d3d1 = alloc_com_vtable({
        m("IDirect3D::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3D::AddRef", 1, &Win::dx_dd_addref),
        m("IDirect3D::Release", 1, &Win::dx_d3d7_release),
        m("IDirect3D::Initialize", 2, &Win::k32_ret_efail),
        m("IDirect3D::EnumDevices", 3, &Win::legacy_enum),
        m("IDirect3D::CreateLight", 3, &Win::k32_ret_efail),
        m("IDirect3D::CreateMaterial", 3, &Win::legacy_material),
        m("IDirect3D::CreateViewport", 3, &Win::legacy_viewport),
        m("IDirect3D::FindDevice", 3, &Win::k32_ret_efail),
    });
    _vt_dev1 = alloc_com_vtable({
        m("IDirect3DDevice::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3DDevice::AddRef", 1, &Win::dx_dd_addref),
        m("IDirect3DDevice::Release", 1, &Win::d3d_dev_release),
        m("IDirect3DDevice::Initialize", 4, &Win::k32_ret_efail),
        m("IDirect3DDevice::GetCaps", 3, &Win::legacy_caps),
        m("IDirect3DDevice::SwapTextureHandles", 3, &Win::k32_ret_efail),
        m("IDirect3DDevice::CreateExecuteBuffer", 4, &Win::legacy_buffer),
        m("IDirect3DDevice::GetStats", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice::Execute", 4, &Win::legacy_execute),
        m("IDirect3DDevice::AddViewport", 2, &Win::k32_ret_zero),
        m("IDirect3DDevice::DeleteViewport", 2, &Win::k32_ret_zero),
        m("IDirect3DDevice::NextViewport", 4, &Win::k32_ret_efail),
        m("IDirect3DDevice::Pick", 5, &Win::k32_ret_efail),
        m("IDirect3DDevice::GetPickRecords", 3, &Win::k32_ret_efail),
        m("IDirect3DDevice::EnumTextureFormats", 3, &Win::d3d_dev_enum_tex_formats),
        m("IDirect3DDevice::CreateMatrix", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice::SetMatrix", 3, &Win::k32_ret_efail),
        m("IDirect3DDevice::GetMatrix", 3, &Win::k32_ret_efail),
        m("IDirect3DDevice::DeleteMatrix", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice::BeginScene", 1, &Win::d3d_dev_begin_scene),
        m("IDirect3DDevice::EndScene", 1, &Win::d3d_dev_end_scene),
        m("IDirect3DDevice::GetDirect3D", 2, &Win::d3d_dev_get_d3d),
    });
    _vt_view1 = alloc_com_vtable({
        m("IDirect3DViewport::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3DViewport::AddRef", 1, &Win::dx_dd_addref),
        m("IDirect3DViewport::Release", 1, &Win::legacy_release),
        m("IDirect3DViewport::Initialize", 2, &Win::k32_ret_efail),
        m("IDirect3DViewport::GetViewport", 2, &Win::k32_ret_efail),
        m("IDirect3DViewport::SetViewport", 2, &Win::legacy_set_view),
        m("IDirect3DViewport::TransformVertices", 5, &Win::k32_ret_efail),
        m("IDirect3DViewport::LightElements", 3, &Win::k32_ret_efail),
        m("IDirect3DViewport::SetBackground", 2, &Win::k32_ret_zero),
        m("IDirect3DViewport::GetBackground", 3, &Win::k32_ret_efail),
        m("IDirect3DViewport::SetBackgroundDepth", 2, &Win::k32_ret_zero),
        m("IDirect3DViewport::GetBackgroundDepth", 3, &Win::k32_ret_efail),
        m("IDirect3DViewport::Clear", 4, &Win::legacy_view_clear),
        m("IDirect3DViewport::AddLight", 2, &Win::k32_ret_efail),
        m("IDirect3DViewport::DeleteLight", 2, &Win::k32_ret_efail),
        m("IDirect3DViewport::NextLight", 4, &Win::k32_ret_efail),
        m("IDirect3DViewport2::GetViewport2", 2, &Win::k32_ret_efail),
        m("IDirect3DViewport2::SetViewport2", 2, &Win::legacy_set_view),
        m("IDirect3DViewport3::SetBackgroundDepth2", 2, &Win::k32_ret_efail),
        m("IDirect3DViewport3::GetBackgroundDepth2", 3, &Win::k32_ret_efail),
        m("IDirect3DViewport3::Clear2", 7, &Win::d3d_dev_clear),
    });
    _vt_buf1 = alloc_com_vtable({
        m("IDirect3DExecuteBuffer::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3DExecuteBuffer::AddRef", 1, &Win::dx_dd_addref),
        m("IDirect3DExecuteBuffer::Release", 1, &Win::legacy_release),
        m("IDirect3DExecuteBuffer::Initialize", 3, &Win::k32_ret_efail),
        m("IDirect3DExecuteBuffer::Lock", 2, &Win::legacy_lock),
        m("IDirect3DExecuteBuffer::Unlock", 1, &Win::k32_ret_zero),
        m("IDirect3DExecuteBuffer::SetExecuteData", 2, &Win::legacy_set_data),
        m("IDirect3DExecuteBuffer::GetExecuteData", 2, &Win::legacy_get_data),
        m("IDirect3DExecuteBuffer::Validate", 5, &Win::k32_ret_efail),
        m("IDirect3DExecuteBuffer::Optimize", 2, &Win::k32_ret_efail),
    });
    _vt_tex1 = alloc_com_vtable({
        m("IDirect3DTexture::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3DTexture::AddRef", 1, &Win::dx_dds_addref),
        m("IDirect3DTexture::Release", 1, &Win::dx_dds_release),
        m("IDirect3DTexture::Initialize", 3, &Win::k32_ret_efail),
        m("IDirect3DTexture::GetHandle", 3, &Win::legacy_tex_handle),
        m("IDirect3DTexture::PaletteChanged", 3, &Win::k32_ret_zero),
        m("IDirect3DTexture::Load", 2, &Win::legacy_tex_load),
        m("IDirect3DTexture::Unload", 1, &Win::k32_ret_zero),
    });

    // IDirect3DDevice7 vtable (49 slots — exact DX7 SDK order!)
    _vt_d3ddev7 = alloc_com_vtable({
        m("IDirect3DDevice7::QueryInterface",               3, &Win::dx_dd_query_interface),
        m("IDirect3DDevice7::AddRef",                       1, &Win::dx_dd_addref),
        m("IDirect3DDevice7::Release",                      1, &Win::d3d_dev_release),
        m("IDirect3DDevice7::GetCaps",                      2, &Win::d3d_dev_get_caps),
        m("IDirect3DDevice7::EnumTextureFormats",           3, &Win::d3d_dev_enum_tex_formats),
        m("IDirect3DDevice7::BeginScene",                   1, &Win::d3d_dev_begin_scene),
        m("IDirect3DDevice7::EndScene",                     1, &Win::d3d_dev_end_scene),
        m("IDirect3DDevice7::GetDirect3D",                  2, &Win::d3d_dev_get_d3d),
        m("IDirect3DDevice7::SetRenderTarget",              3, &Win::d3d_dev_set_rt),
        m("IDirect3DDevice7::GetRenderTarget",              2, &Win::d3d_dev_get_rt),
        m("IDirect3DDevice7::Clear",                        7, &Win::d3d_dev_clear),
        m("IDirect3DDevice7::SetTransform",                 3, &Win::d3d_dev_set_transform),
        m("IDirect3DDevice7::GetTransform",                 3, &Win::d3d_dev_get_transform),
        m("IDirect3DDevice7::SetViewport",                  2, &Win::d3d_dev_set_viewport),
        m("IDirect3DDevice7::MultiplyTransform",            3, &Win::d3d_dev_mul_transform),
        m("IDirect3DDevice7::GetViewport",                  2, &Win::d3d_dev_get_viewport),
        m("IDirect3DDevice7::SetMaterial",                  2, &Win::d3d_dev_set_material),
        m("IDirect3DDevice7::GetMaterial",                  2, &Win::d3d_dev_get_material),
        m("IDirect3DDevice7::SetLight",                     3, &Win::d3d_dev_set_light),
        m("IDirect3DDevice7::GetLight",                     3, &Win::d3d_dev_get_light),
        m("IDirect3DDevice7::SetRenderState",               3, &Win::d3d_dev_set_rs),
        m("IDirect3DDevice7::GetRenderState",               3, &Win::d3d_dev_get_rs),
        m("IDirect3DDevice7::BeginStateBlock",              1, &Win::k32_ret_zero),
        m("IDirect3DDevice7::EndStateBlock",                2, &Win::d3d_dev_end_sb),
        m("IDirect3DDevice7::PreLoad",                      2, &Win::k32_ret_zero),
        m("IDirect3DDevice7::DrawPrimitive",                6, &Win::d3d_dev_draw_prim),
        m("IDirect3DDevice7::DrawIndexedPrimitive",         8, &Win::d3d_dev_draw_indexed_prim),
        m("IDirect3DDevice7::SetClipStatus",                2, &Win::k32_ret_zero),
        m("IDirect3DDevice7::GetClipStatus",                2, &Win::k32_ret_zero),
        m("IDirect3DDevice7::DrawPrimitiveStrided",         6, &Win::d3d_dev_draw_prim_strided),
        m("IDirect3DDevice7::DrawIndexedPrimitiveStrided",  8, &Win::d3d_dev_draw_indexed_prim_strided),
        m("IDirect3DDevice7::DrawPrimitiveVB",              6, &Win::d3d_dev_draw_prim_vb),
        m("IDirect3DDevice7::DrawIndexedPrimitiveVB",       8, &Win::d3d_dev_draw_indexed_prim_vb),
        m("IDirect3DDevice7::ComputeSphereVisibility",      6, &Win::k32_ret_zero),
        m("IDirect3DDevice7::GetTexture",                   3, &Win::d3d_dev_get_texture),
        m("IDirect3DDevice7::SetTexture",                   3, &Win::d3d_dev_set_texture),
        m("IDirect3DDevice7::GetTextureStageState",         4, &Win::d3d_dev_get_tss),
        m("IDirect3DDevice7::SetTextureStageState",         4, &Win::d3d_dev_set_tss),
        m("IDirect3DDevice7::ValidateDevice",               2, &Win::d3d_dev_validate),
        m("IDirect3DDevice7::ApplyStateBlock",              2, &Win::k32_ret_zero),
        m("IDirect3DDevice7::CaptureStateBlock",            2, &Win::k32_ret_zero),
        m("IDirect3DDevice7::DeleteStateBlock",             2, &Win::k32_ret_zero),
        m("IDirect3DDevice7::CreateStateBlock",             3, &Win::d3d_dev_create_sb),
        m("IDirect3DDevice7::Load",                         6, &Win::d3d_dev_load),
        m("IDirect3DDevice7::LightEnable",                  3, &Win::d3d_dev_light_enable),
        m("IDirect3DDevice7::GetLightEnable",               3, &Win::d3d_dev_get_light_enable),
        m("IDirect3DDevice7::SetClipPlane",                 3, &Win::d3d_dev_set_clip_plane),
        m("IDirect3DDevice7::GetClipPlane",                 3, &Win::d3d_dev_get_clip_plane),
        m("IDirect3DDevice7::GetInfo",                      4, &Win::k32_ret_efail),
    });

    // IDirect3DVertexBuffer7 vtable (9 slots)
    _vt_d3dvb7 = alloc_com_vtable({
        m("IDirect3DVertexBuffer7::QueryInterface",        3, &Win::dx_dd_query_interface),
        m("IDirect3DVertexBuffer7::AddRef",                1, &Win::dx_dd_addref),
        m("IDirect3DVertexBuffer7::Release",               1, &Win::d3d_vb_release),
        m("IDirect3DVertexBuffer7::Lock",                  4, &Win::d3d_vb_lock),
        m("IDirect3DVertexBuffer7::Unlock",                1, &Win::d3d_vb_unlock),
        m("IDirect3DVertexBuffer7::ProcessVertices",       8, &Win::d3d_vb_process_vertices),
        m("IDirect3DVertexBuffer7::GetVertexBufferDesc",   2, &Win::d3d_vb_get_desc),
        m("IDirect3DVertexBuffer7::Optimize",              3, &Win::k32_ret_zero),
        m("IDirect3DVertexBuffer7::ProcessVerticesStrided",8, &Win::k32_ret_zero),
    });

    _vt_mat2 = alloc_com_vtable({
        m("IDirect3DMaterial2::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3DMaterial2::AddRef", 1, &Win::dx_dd_addref),
        m("IDirect3DMaterial2::Release", 1, &Win::legacy_release),
        m("IDirect3DMaterial2::SetMaterial", 2, &Win::legacy_set_material),
        m("IDirect3DMaterial2::GetMaterial", 2, &Win::legacy_get_material),
        m("IDirect3DMaterial2::GetHandle", 3, &Win::legacy_tex_handle),
    });
    _vt_mat1 = alloc_com_vtable({
        m("IDirect3DMaterial::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3DMaterial::AddRef", 1, &Win::dx_dd_addref),
        m("IDirect3DMaterial::Release", 1, &Win::legacy_release),
        m("IDirect3DMaterial::Initialize", 2, &Win::k32_ret_efail),
        m("IDirect3DMaterial::SetMaterial", 2, &Win::legacy_set_material),
        m("IDirect3DMaterial::GetMaterial", 2, &Win::legacy_get_material),
        m("IDirect3DMaterial::GetHandle", 3, &Win::legacy_tex_handle),
        m("IDirect3DMaterial::Reserve", 1, &Win::k32_ret_zero),
        m("IDirect3DMaterial::Unreserve", 1, &Win::k32_ret_zero),
    });
    _vt_d3d2 = alloc_com_vtable({
        m("IDirect3D2::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3D2::AddRef", 1, &Win::dx_dd_addref),
        m("IDirect3D2::Release", 1, &Win::dx_d3d7_release),
        m("IDirect3D2::EnumDevices", 3, &Win::legacy_enum),
        m("IDirect3D2::CreateLight", 3, &Win::k32_ret_efail),
        m("IDirect3D2::CreateMaterial", 3, &Win::legacy_material),
        m("IDirect3D2::CreateViewport", 3, &Win::legacy_viewport),
        m("IDirect3D2::FindDevice", 3, &Win::k32_ret_efail),
        m("IDirect3D2::CreateDevice", 4, &Win::legacy_create2),
    });
    _vt_d3d3 = alloc_com_vtable({
        m("IDirect3D3::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3D3::AddRef", 1, &Win::dx_dd_addref),
        m("IDirect3D3::Release", 1, &Win::dx_d3d7_release),
        m("IDirect3D3::EnumDevices", 3, &Win::legacy_enum),
        m("IDirect3D3::CreateLight", 3, &Win::k32_ret_efail),
        m("IDirect3D3::CreateMaterial", 3, &Win::legacy_material),
        m("IDirect3D3::CreateViewport", 3, &Win::legacy_viewport),
        m("IDirect3D3::FindDevice", 3, &Win::k32_ret_efail),
        m("IDirect3D3::CreateDevice", 5, &Win::legacy_create2),
        m("IDirect3D3::CreateVertexBuffer", 5, &Win::dx_d3d7_create_vb),
        m("IDirect3D3::EnumZBufferFormats", 4, &Win::dx_d3d7_enum_zbuffer),
        m("IDirect3D3::EvictManagedTextures", 1, &Win::k32_ret_zero),
    });
    _vt_tex2 = alloc_com_vtable({
        m("IDirect3DTexture2::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3DTexture2::AddRef", 1, &Win::dx_dds_addref),
        m("IDirect3DTexture2::Release", 1, &Win::dx_dds_release),
        m("IDirect3DTexture2::GetHandle", 3, &Win::legacy_tex_handle),
        m("IDirect3DTexture2::PaletteChanged", 3, &Win::k32_ret_zero),
        m("IDirect3DTexture2::Load", 2, &Win::legacy_tex_load),
    });
    _vt_dev2 = alloc_com_vtable({
        m("IDirect3DDevice2::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3DDevice2::AddRef", 1, &Win::dx_dd_addref),
        m("IDirect3DDevice2::Release", 1, &Win::d3d_dev_release),
        m("IDirect3DDevice2::GetCaps", 3, &Win::legacy_caps),
        m("IDirect3DDevice2::SwapTextureHandles", 3, &Win::k32_ret_efail),
        m("IDirect3DDevice2::GetStats", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice2::AddViewport", 2, &Win::k32_ret_zero),
        m("IDirect3DDevice2::DeleteViewport", 2, &Win::k32_ret_zero),
        m("IDirect3DDevice2::NextViewport", 4, &Win::k32_ret_efail),
        m("IDirect3DDevice2::EnumTextureFormats", 3, &Win::d3d_dev_enum_tex_formats),
        m("IDirect3DDevice2::BeginScene", 1, &Win::d3d_dev_begin_scene),
        m("IDirect3DDevice2::EndScene", 1, &Win::d3d_dev_end_scene),
        m("IDirect3DDevice2::GetDirect3D", 2, &Win::d3d_dev_get_d3d),
        m("IDirect3DDevice2::SetCurrentViewport", 2, &Win::k32_ret_zero),
        m("IDirect3DDevice2::GetCurrentViewport", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice2::SetRenderTarget", 3, &Win::d3d_dev_set_rt),
        m("IDirect3DDevice2::GetRenderTarget", 2, &Win::d3d_dev_get_rt),
        m("IDirect3DDevice2::Begin", 4, &Win::k32_ret_efail),
        m("IDirect3DDevice2::BeginIndexed", 6, &Win::k32_ret_efail),
        m("IDirect3DDevice2::Vertex", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice2::Index", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice2::End", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice2::GetRenderState", 3, &Win::d3d_dev_get_rs),
        m("IDirect3DDevice2::SetRenderState", 3, &Win::d3d_dev_set_rs),
        m("IDirect3DDevice2::GetLightState", 3, &Win::k32_ret_efail),
        m("IDirect3DDevice2::SetLightState", 3, &Win::k32_ret_zero),
        m("IDirect3DDevice2::SetTransform", 3, &Win::d3d_dev_set_transform),
        m("IDirect3DDevice2::GetTransform", 3, &Win::d3d_dev_get_transform),
        m("IDirect3DDevice2::MultiplyTransform", 3, &Win::d3d_dev_mul_transform),
        m("IDirect3DDevice2::DrawPrimitive", 6, &Win::d3d_dev_draw_prim),
        m("IDirect3DDevice2::DrawIndexedPrimitive", 8, &Win::d3d_dev_draw_indexed_prim),
        m("IDirect3DDevice2::SetClipStatus", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice2::GetClipStatus", 2, &Win::k32_ret_efail),
    });
    _vt_dev3 = alloc_com_vtable({
        m("IDirect3DDevice3::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirect3DDevice3::AddRef", 1, &Win::dx_dd_addref),
        m("IDirect3DDevice3::Release", 1, &Win::d3d_dev_release),
        m("IDirect3DDevice3::GetCaps", 3, &Win::legacy_caps),
        m("IDirect3DDevice3::GetStats", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice3::AddViewport", 2, &Win::k32_ret_zero),
        m("IDirect3DDevice3::DeleteViewport", 2, &Win::k32_ret_zero),
        m("IDirect3DDevice3::NextViewport", 4, &Win::k32_ret_efail),
        m("IDirect3DDevice3::EnumTextureFormats", 3, &Win::d3d_dev_enum_tex_formats),
        m("IDirect3DDevice3::BeginScene", 1, &Win::d3d_dev_begin_scene),
        m("IDirect3DDevice3::EndScene", 1, &Win::d3d_dev_end_scene),
        m("IDirect3DDevice3::GetDirect3D", 2, &Win::d3d_dev_get_d3d),
        m("IDirect3DDevice3::SetCurrentViewport", 2, &Win::k32_ret_zero),
        m("IDirect3DDevice3::GetCurrentViewport", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice3::SetRenderTarget", 3, &Win::d3d_dev_set_rt),
        m("IDirect3DDevice3::GetRenderTarget", 2, &Win::d3d_dev_get_rt),
        m("IDirect3DDevice3::Begin", 4, &Win::k32_ret_efail),
        m("IDirect3DDevice3::BeginIndexed", 6, &Win::k32_ret_efail),
        m("IDirect3DDevice3::Vertex", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice3::Index", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice3::End", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice3::GetRenderState", 3, &Win::d3d_dev_get_rs),
        m("IDirect3DDevice3::SetRenderState", 3, &Win::d3d_dev_set_rs),
        m("IDirect3DDevice3::GetLightState", 3, &Win::k32_ret_efail),
        m("IDirect3DDevice3::SetLightState", 3, &Win::k32_ret_zero),
        m("IDirect3DDevice3::SetTransform", 3, &Win::d3d_dev_set_transform),
        m("IDirect3DDevice3::GetTransform", 3, &Win::d3d_dev_get_transform),
        m("IDirect3DDevice3::MultiplyTransform", 3, &Win::d3d_dev_mul_transform),
        m("IDirect3DDevice3::DrawPrimitive", 6, &Win::d3d_dev_draw_prim),
        m("IDirect3DDevice3::DrawIndexedPrimitive", 8, &Win::d3d_dev_draw_indexed_prim),
        m("IDirect3DDevice3::SetClipStatus", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice3::GetClipStatus", 2, &Win::k32_ret_efail),
        m("IDirect3DDevice3::DrawPrimitiveStrided", 6, &Win::k32_ret_efail),
        m("IDirect3DDevice3::DrawIndexedPrimitiveStrided", 8, &Win::k32_ret_efail),
        m("IDirect3DDevice3::DrawPrimitiveVB", 6, &Win::d3d_dev_draw_prim_vb),
        m("IDirect3DDevice3::DrawIndexedPrimitiveVB", 6, &Win::k32_ret_efail),
        m("IDirect3DDevice3::ComputeSphereVisibility", 6, &Win::k32_ret_efail),
        m("IDirect3DDevice3::GetTexture", 3, &Win::d3d_dev_get_texture),
        m("IDirect3DDevice3::SetTexture", 3, &Win::d3d_dev_set_texture),
        m("IDirect3DDevice3::GetTextureStageState", 4, &Win::d3d_dev_get_tss),
        m("IDirect3DDevice3::SetTextureStageState", 4, &Win::d3d_dev_set_tss),
        m("IDirect3DDevice3::ValidateDevice", 2, &Win::d3d_dev_validate),
    });
}

// ============================================================================
// DirectDraw surface -> GL texture conversion & 2D overlay compositing
// ============================================================================

void Win::d3d_on_surface_release(DDrawSurface& s) {
    if (_gl_active && s.gl_tex) {
        const GLuint t = s.gl_tex;
        glDeleteTextures(1, &t);
    }
    s.gl_tex = 0u;
    s.gl_tex_dirty = true;
}

void Win::d3d_upload_surface_tex(DDrawSurface& s) {
    if (!_gl_active || !s.pixel_va || !s.width || !s.height) return;
    if (!s.gl_tex) {
        GLuint t = 0;
        glGenTextures(1, &t);
        s.gl_tex = t;
        s.gl_tex_dirty = true;
    }
    if (!s.gl_tex_dirty) return;
    const uint64_t total = static_cast<uint64_t>(s.pitch) * s.height;
    if (total > _arena_size) return;
    const uint8_t* src = gptr(s.pixel_va, static_cast<uint32_t>(total));
    if (!src) return;

    const size_t npix = static_cast<size_t>(s.width) * s.height;
    _d3d_tex_scratch.resize(npix * 4u);
    uint8_t* const rgba_data = _d3d_tex_scratch.data();

    const DDrawPalette* pal = nullptr;
    if (s.bpp == 8u) {
        const uint32_t ph = s.palette_handle ? s.palette_handle : _dd_palette;
        if (HandleObj* po = ph ? get_handle(ph, HandleKind::kDPalette) : nullptr; po && po->ddp) pal = po->ddp.get();
    }

    const uint32_t rm = s.r_mask ? s.r_mask : (s.bpp == 16u ? 0xF800u : 0x00FF0000u);
    const uint32_t gm = s.g_mask ? s.g_mask : (s.bpp == 16u ? 0x07E0u : 0x0000FF00u);
    const uint32_t bm = s.b_mask ? s.b_mask : (s.bpp == 16u ? 0x001Fu : 0x000000FFu);
    const uint32_t am = s.a_mask;
    const bool has_alpha = (s.pf_flags & 0x00000001u /* DDPF_ALPHAPIXELS */) != 0u && am != 0u;
    const bool has_ck = s.has_src_ckey;
    const uint32_t ck = s.color_key_src;
    struct ChanMask {
        uint32_t mask, shift, maxv;
        static ChanMask make(uint32_t m) {
            if (!m) return {0u, 0u, 0u};
            const uint32_t sh = static_cast<uint32_t>(__builtin_ctz(m));
            return {m, sh, m >> sh};
        }
        uint8_t extract(uint32_t px) const {
            if (!mask) return 255u;
            const uint32_t v = (px & mask) >> shift;
            if (maxv == 255u) return static_cast<uint8_t>(v);
            if (maxv == 31u) return static_cast<uint8_t>((v << 3) | (v >> 2));
            if (maxv == 63u) return static_cast<uint8_t>((v << 2) | (v >> 4));
            if (maxv == 15u) return static_cast<uint8_t>((v << 4) | v);
            if (maxv == 1u) return v ? 255u : 0u;
            return static_cast<uint8_t>((v * 255u + (maxv >> 1)) / maxv);
        }
    };
    const ChanMask cr = ChanMask::make(rm), cg = ChanMask::make(gm), cb = ChanMask::make(bm), ca = ChanMask::make(am);

    for (uint32_t y = 0; y < s.height; ++y) {
        const uint8_t* row = src + static_cast<size_t>(y) * s.pitch;
        uint8_t* out = rgba_data + static_cast<size_t>(y) * s.width * 4u;
        for (uint32_t x = 0; x < s.width; ++x) {
            uint8_t r = 255u, g = 255u, b = 255u, a = 255u;
            if (s.bpp == 8u) {
                const uint8_t idx = row[x];
                if (pal) {
                    const uint32_t c = pal->entries[idx];
                    r = static_cast<uint8_t>((c >> 16) & 0xFFu);
                    g = static_cast<uint8_t>((c >> 8) & 0xFFu);
                    b = static_cast<uint8_t>(c & 0xFFu);
                } else {
                    r = g = b = idx;
                }
                if (has_ck && idx == (ck & 0xFFu)) a = 0u;
            } else if (s.bpp == 16u) {
                uint16_t px = 0;
                memcpy(&px, row + static_cast<size_t>(x) * 2u, 2u);
                r = cr.extract(px);
                g = cg.extract(px);
                b = cb.extract(px);
                a = has_alpha ? ca.extract(px) : 255u;
                if (has_ck && px == (ck & 0xFFFFu)) a = 0u;
            } else if (s.bpp == 24u) {
                b = row[static_cast<size_t>(x) * 3u + 0u];
                g = row[static_cast<size_t>(x) * 3u + 1u];
                r = row[static_cast<size_t>(x) * 3u + 2u];
                const uint32_t px = (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
                if (has_ck && px == (ck & 0x00FFFFFFu)) a = 0u;
            } else {
                uint32_t px = 0;
                memcpy(&px, row + static_cast<size_t>(x) * 4u, 4u);
                r = cr.extract(px);
                g = cg.extract(px);
                b = cb.extract(px);
                a = has_alpha ? ca.extract(px) : 255u;
                if (has_ck && px == ck) a = 0u;
            }
            out[x * 4u + 0u] = r;
            out[x * 4u + 1u] = g;
            out[x * 4u + 2u] = b;
            out[x * 4u + 3u] = a;
        }
    }

    glBindTexture(GL_TEXTURE_2D, s.gl_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(s.width), static_cast<GLsizei>(s.height),
                 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba_data);
    s.gl_tex_dirty = false;
}

void Win::d3d_on_ddraw_blt(uint32_t /*dst_h*/, uint32_t src_h, int32_t dx, int32_t dy, int32_t dw, int32_t dh,
                           int32_t sx, int32_t sy, int32_t sw, int32_t sh, bool use_ckey) {
    if (!_gl_active || !_d3d_scene_rendered || !src_h || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    if (_d3d_overlays.size() < 256u) {
        _d3d_overlays.push_back({src_h, dx, dy, dw, dh, sx, sy, sw, sh, use_ckey});
    }
}

bool Win::d3d_on_ddraw_flip() {
    if (!_gl_active || !_d3d_scene_rendered) return false;
    // Composite any 2D HUD/overlay blits that occurred after EndScene() on top of the 3D backbuffer
    if (!_d3d_overlays.empty()) {
        glPushAttrib(GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_TEXTURE_BIT | GL_VIEWPORT_BIT);
        glViewport(0, 0, static_cast<GLsizei>(_gl_width), static_cast<GLsizei>(_gl_height));
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_CULL_FACE);
        glDisable(GL_LIGHTING);
        glDisable(GL_FOG);
        glDisable(GL_SCISSOR_TEST);
        glEnable(GL_TEXTURE_2D);
        glMatrixMode(GL_PROJECTION);
        glPushMatrix();
        glLoadIdentity();
        glOrtho(0.0, static_cast<double>(_dd_width ? _dd_width : _gl_width),
                static_cast<double>(_dd_height ? _dd_height : _gl_height), 0.0, -1.0, 1.0);
        glMatrixMode(GL_MODELVIEW);
        glPushMatrix();
        glLoadIdentity();
        glColor4f(1.0f, 1.0f, 1.0f, 1.0f);

        for (const D3dOverlay& ov : _d3d_overlays) {
            HandleObj* sh = get_handle(ov.src_h, HandleKind::kDSurface);
            if (!sh || !sh->dds || !sh->dds->width || !sh->dds->height) continue;
            d3d_upload_surface_tex(*sh->dds);
            if (!sh->dds->gl_tex) continue;
            glBindTexture(GL_TEXTURE_2D, sh->dds->gl_tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
            if (ov.use_ckey) {
                glEnable(GL_ALPHA_TEST);
                glAlphaFunc(GL_GREATER, 0.5f);
            } else {
                glDisable(GL_ALPHA_TEST);
            }
            const float u0 = static_cast<float>(ov.sx) / static_cast<float>(sh->dds->width);
            const float v0 = static_cast<float>(ov.sy) / static_cast<float>(sh->dds->height);
            const float u1 = static_cast<float>(ov.sx + ov.sw) / static_cast<float>(sh->dds->width);
            const float v1 = static_cast<float>(ov.sy + ov.sh) / static_cast<float>(sh->dds->height);
            glBegin(GL_QUADS);
            glTexCoord2f(u0, v0); glVertex2f(static_cast<float>(ov.dx), static_cast<float>(ov.dy));
            glTexCoord2f(u1, v0); glVertex2f(static_cast<float>(ov.dx + ov.dw), static_cast<float>(ov.dy));
            glTexCoord2f(u1, v1); glVertex2f(static_cast<float>(ov.dx + ov.dw), static_cast<float>(ov.dy + ov.dh));
            glTexCoord2f(u0, v1); glVertex2f(static_cast<float>(ov.dx), static_cast<float>(ov.dy + ov.dh));
            glEnd();
        }
        glPopMatrix();
        glMatrixMode(GL_PROJECTION);
        glPopMatrix();
        glMatrixMode(GL_MODELVIEW);
        glPopAttrib();
        _d3d_overlays.clear();
    }
    glSwapBuffers(false);
    _d3d_scene_rendered = false;
    return true;
}

// ============================================================================
// IDirect3D7 methods
// ============================================================================

uint32_t Win::dx_d3d7_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    if (HandleObj* o = get_handle(h, HandleKind::kD3D7)) {
        if (o->aux0 > 1u) return --o->aux0;
        if (o->aux2) (void)heap_free(o->aux2);
        close_handle(h);
    }
    return 0u;
}

uint32_t Win::dx_d3d7_enum_devices(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t cb_va = arg(regs, 1);
    const uint32_t ctx   = arg(regs, 2);
    if (!cb_va) return kD3dErrInvalid;
    // Enumerate our libGL-backed Direct3D7 HAL device (on hardware GPUs and VirtIO/software pipe)
    if (!_d3d_enum_va) _d3d_enum_va = heap_alloc(512u, true);
    if (!_d3d_enum_va) return kD3dErrOutOfMem;
    const uint32_t desc_va = _d3d_enum_va + 0u;   // 236 bytes
    const uint32_t name_va = _d3d_enum_va + 256u; // 64 bytes
    const uint32_t dstr_va = _d3d_enum_va + 320u; // 128 bytes
    write_d3d_device_desc7(*this, desc_va);
    write_cstr(name_va, 64u, "Direct3D HAL");
    write_cstr(dstr_va, 128u, "krnl libGL Hardware Direct3D7 HAL");
    regs.rax = kD3dOk;
    // D3DENUMDEVICESCALLBACK7(LPSTR lpDeviceDescription, LPSTR lpDeviceName, LPD3DDEVICEDESC7, LPVOID lpContext)
    const uint32_t cb_args[4] = {dstr_va, name_va, desc_va, ctx};
    invoke_callback(regs, cb_va, cb_args, 4u, true);
    return kD3dOk;
}

uint32_t Win::dx_d3d7_enum_zbuffer(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t cb_va = arg(regs, 2);
    const uint32_t ctx   = arg(regs, 3);
    if (!cb_va) return kD3dErrInvalid;
    const uint32_t buf = heap_alloc(64u, true);
    if (!buf) return kD3dErrOutOfMem;
    // Format 0: 16-bit Z-buffer
    wr32(buf + 0u, 32u);
    wr32(buf + 4u, 0x00000400u /* DDPF_ZBUFFER */);
    wr32(buf + 12u, 16u);
    wr32(buf + 20u, 0x0000FFFFu);
    // Format 1: 24/32-bit Z-buffer
    wr32(buf + 32u + 0u, 32u);
    wr32(buf + 32u + 4u, 0x00000400u /* DDPF_ZBUFFER */);
    wr32(buf + 32u + 12u, 32u);
    wr32(buf + 32u + 20u, 0x00FFFFFFu);
    regs.rax = kD3dOk;
    const uint32_t a1[2] = {buf + 32u, ctx};
    const uint32_t a0[2] = {buf + 0u, ctx};
    invoke_callback(regs, cb_va, a1, 2u, true);
    invoke_callback(regs, cb_va, a0, 2u, true);
    return kD3dOk;
}

uint32_t Win::dx_d3d7_create_device(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t d3d_com = arg(regs, 0);
    const uint32_t rt_com  = arg(regs, 2);
    const uint32_t pp_dev  = arg(regs, 3);
    return create_d3d_device(d3d_com, rt_com, pp_dev, _vt_d3ddev7);
}

uint32_t Win::create_d3d_device(uint32_t d3d_com, uint32_t rt_com, uint32_t pp_dev, uint32_t vt) {
    if (!rt_com || !pp_dev) return kD3dErrInvalid;
    wr32(pp_dev, 0u);

    const uint32_t rt_h = com_object_handle(rt_com);
    HandleObj* rto = get_handle(rt_h, HandleKind::kDSurface);
    if (!rto || !rto->dds) return kD3dErrInvalid;

    const uint32_t w = rto->dds->width ? rto->dds->width : _dd_width;
    const uint32_t h = rto->dds->height ? rto->dds->height : _dd_height;
    if (vt != _vt_dev1 && !ensure_gl_context(w, h)) return kD3dErrGeneric;

    HandleObj obj;
    obj.kind = HandleKind::kD3DDevice7;
    obj.aux0 = 1u;
    obj.aux1 = rt_h;
    const uint32_t dh = alloc_handle(std::move(obj));
    if (!dh) return kD3dErrOutOfMem;
    const uint32_t com_va = dx_alloc_com(vt, dh);
    if (!com_va) { close_handle(dh); return kD3dErrOutOfMem; }
    if (HandleObj* o = get_handle(dh, HandleKind::kD3DDevice7)) o->aux2 = com_va;

    delete _d3d;
    _d3d = new D3dState();
    _d3d->d3d_com = d3d_com;
    _d3d->vp_x = 0u;
    _d3d->vp_y = 0u;
    _d3d->vp_w = w;
    _d3d->vp_h = h;
    _d3d_active_dev = dh;
    _d3d_rt_handle = rt_h;
    _d3d_in_scene = false;
    _d3d_scene_rendered = false;
    _d3d_overlays.clear();

    if (vt == _vt_dev1) {
        _d3d->depth.resize(w * h, 1.0f);
        wr32(pp_dev, com_va);
        return 0;
    }
    glViewport(0, 0, static_cast<GLsizei>(_gl_width), static_cast<GLsizei>(_gl_height));
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_TRUE);
    glClearDepth(1.0);
    glShadeModel(GL_SMOOTH);

    wr32(pp_dev, com_va);
    return kD3dOk;
}

uint32_t Win::dx_d3d7_create_vb(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t desc_va = arg(regs, 1);
    const uint32_t pp_vb   = arg(regs, 2);
    if (!desc_va || !pp_vb || !gptr(desc_va, 16u)) return kD3dErrInvalid;
    wr32(pp_vb, 0u);
    const uint32_t fvf = rd32(desc_va + 8u);
    const uint32_t num_verts = rd32(desc_va + 12u);
    const uint32_t stride = fvf_vertex_stride(fvf);
    const uint64_t bytes = static_cast<uint64_t>(stride ? stride : 32u) * (num_verts ? num_verts : 1u);
    if (bytes == 0 || bytes > 32u * 1024u * 1024u) return kD3dErrOutOfMem;
    const uint32_t mem = vm_alloc(0, static_cast<uint32_t>(bytes), 4096u);
    if (!mem) return kD3dErrOutOfMem;

    HandleObj obj;
    obj.kind = HandleKind::kD3DVertexBuf7;
    obj.aux0 = 1u;      // refcount
    obj.aux1 = fvf;
    obj.aux2 = mem;     // vertex buffer guest VA
    obj.temp_bmp = num_verts;
    obj.cur_x = static_cast<int32_t>(bytes);
    const uint32_t vh = alloc_handle(std::move(obj));
    if (!vh) { (void)vm_free(mem); return kD3dErrOutOfMem; }
    const uint32_t com_va = dx_alloc_com(_vt_d3dvb7, vh);
    if (!com_va) { (void)vm_free(mem); close_handle(vh); return kD3dErrOutOfMem; }
    if (HandleObj* o = get_handle(vh, HandleKind::kD3DVertexBuf7)) o->font_h = com_va;
    wr32(pp_vb, com_va);
    return kD3dOk;
}

// ============================================================================
// IDirect3DDevice7 methods -> krnl libGL
// ============================================================================

uint32_t Win::d3d_dev_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    if (HandleObj* o = get_handle(h, HandleKind::kD3DDevice7)) {
        if (o->aux0 > 1u) return --o->aux0;
        if (o->aux2) (void)heap_free(o->aux2);
        if (o->legacy_com) (void)heap_free(o->legacy_com);
        if (_d3d_active_dev == h) {
            _d3d_active_dev = 0u;
            _d3d_rt_handle = 0u;
            _d3d_in_scene = false;
            _d3d_scene_rendered = false;
            _d3d_overlays.clear();
            delete _d3d;
            _d3d = nullptr;
        }
        close_handle(h);
    }
    return 0u;
}

void Win::d3d_shutdown() {
    delete _d3d;
    _d3d = nullptr;
}

uint32_t Win::d3d_dev_get_caps(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 1);
    if (!va) return kD3dErrInvalid;
    write_d3d_device_desc7(*this, va);
    return kD3dOk;
}

uint32_t Win::legacy_create2(Machine&, abi::x86::VmRegs& r) {
    return create_d3d_device(arg(r, 0), arg(r, 2), arg(r, 3), rd32(arg(r, 0)) == _vt_d3d3 ? _vt_dev3 : _vt_dev2);
}

uint32_t Win::legacy_material(Machine&, abi::x86::VmRegs& r) {
    return legacy_object(rd32(arg(r, 0)) == _vt_d3d1 ? _vt_mat1 : _vt_mat2, arg(r, 1), 80);
}

uint32_t Win::legacy_set_material(Machine&, abi::x86::VmRegs& r) {
    auto* o = get_handle(com_object_handle(arg(r, 0)), HandleKind::kD3DLegacy);
    const uint32_t src = arg(r, 1);
    if (!o || o->aux1 < 80u || !o->aux2 || !src) return kD3dErrInvalid;
    uint8_t* dstp = gptr(o->aux2, 80);
    const uint8_t* srcp = gptr(src, 80);
    if (!dstp || !srcp || rd32(src) != 80) return kD3dErrInvalid;
    memmove(dstp, srcp, 80);
    return 0;
}

uint32_t Win::legacy_get_material(Machine&, abi::x86::VmRegs& r) {
    auto* o = get_handle(com_object_handle(arg(r, 0)), HandleKind::kD3DLegacy);
    const uint32_t dst = arg(r, 1);
    if (!o || o->aux1 < 80u || !o->aux2 || !dst) return kD3dErrInvalid;
    uint8_t* dstp = gptr(dst, 80);
    const uint8_t* srcp = gptr(o->aux2, 80);
    if (!dstp || !srcp || rd32(dst) != 80) return kD3dErrInvalid;
    memmove(dstp, srcp, 80);
    return 0;
}

uint32_t Win::legacy_view_clear(Machine& m, abi::x86::VmRegs& regs) {
    if (!_gl_active || !_d3d) return legacy_clear(m, regs);
    const uint32_t flags = arg(regs, 3);
    const bool restore_zwrite = (flags & 2u) && !_d3d->rs[kRsZWriteEnable];
    if (restore_zwrite) glDepthMask(GL_TRUE);
    glClear(((flags & 2u) ? GL_DEPTH_BUFFER_BIT : 0u) | ((flags & 1u) ? GL_COLOR_BUFFER_BIT : 0u));
    if (restore_zwrite) glDepthMask(GL_FALSE);
    return kD3dOk;
}

uint32_t Win::d3d_dev_enum_tex_formats(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t cb_va = arg(regs, 1);
    const uint32_t ctx   = arg(regs, 2);
    if (!cb_va) return kD3dErrInvalid;
    struct TexFmt { uint32_t flags, bpp, r, g, b, a; };
    static constexpr TexFmt kFmts[] = {
        {0x40u, 16u, 0xF800u, 0x07E0u, 0x001Fu, 0u},            // RGB565
        {0x41u, 16u, 0x7C00u, 0x03E0u, 0x001Fu, 0x8000u},       // ARGB1555
        {0x41u, 16u, 0x0F00u, 0x00F0u, 0x000Fu, 0xF000u},       // ARGB4444
        {0x40u, 32u, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0u},// XRGB8888
        {0x41u, 32u, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u}, // ARGB8888
        {0x60u, 8u,  0u, 0u, 0u, 0u},                           // PAL8
    };
    const uint32_t vt = rd32(arg(regs, 0));
    const bool legacy = (vt == _vt_dev1 || vt == _vt_dev2);
    const uint32_t stride = legacy ? 108u : 32u;
    const uint32_t formats = legacy ? 3u : 6u; // Legacy rasterizer accepts 16-bit textures.
    const uint32_t buf = heap_alloc(formats * stride, true);
    if (!buf) return kD3dErrOutOfMem;
    regs.rax = kD3dOk;
    for (size_t i = formats; i-- > 0;) {
        const uint32_t desc = buf + static_cast<uint32_t>(i) * stride;
        if (legacy) { wr32(desc, 108); wr32(desc + 4, 0x1000); }
        const uint32_t p = desc + (legacy ? 72u : 0u);
        wr32(p + 0u, 32u);
        wr32(p + 4u, kFmts[i].flags);
        wr32(p + 12u, kFmts[i].bpp);
        wr32(p + 16u, kFmts[i].r);
        wr32(p + 20u, kFmts[i].g);
        wr32(p + 24u, kFmts[i].b);
        wr32(p + 28u, kFmts[i].a);
        const uint32_t cb_args[2] = {desc, ctx};
        invoke_callback(regs, cb_va, cb_args, 2u, true);
    }
    return kD3dOk;
}

uint32_t Win::d3d_dev_begin_scene(Machine&, abi::x86::VmRegs&) {
    _d3d_in_scene = true;
    _d3d_overlays.clear();
    return kD3dOk;
}

uint32_t Win::d3d_dev_end_scene(Machine&, abi::x86::VmRegs&) {
    _d3d_in_scene = false;
    _d3d_scene_rendered = _gl_active;
    return kD3dOk;
}

uint32_t Win::d3d_dev_get_d3d(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t pp = arg(regs, 1);
    if (!pp || !_d3d || !_d3d->d3d_com) return kD3dErrInvalid;
    if (HandleObj* o = get_handle(com_object_handle(_d3d->d3d_com), HandleKind::kD3D7)) ++o->aux0;
    wr32(pp, _d3d->d3d_com);
    return kD3dOk;
}

uint32_t Win::d3d_dev_set_rt(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t rt_com = arg(regs, 1);
    if (!rt_com) return kD3dErrInvalid;
    const uint32_t rt_h = com_object_handle(rt_com);
    HandleObj* rto = get_handle(rt_h, HandleKind::kDSurface);
    if (!rto || !rto->dds) return kD3dErrInvalid;
    _d3d_rt_handle = rt_h;
    if (_d3d) {
        _d3d->vp_x = 0u; _d3d->vp_y = 0u;
        _d3d->vp_w = rto->dds->width;
        _d3d->vp_h = rto->dds->height;
        if (!_gl_active && rto->dds->width && rto->dds->height) {
            const uint64_t npix = static_cast<uint64_t>(rto->dds->width) * rto->dds->height;
            if (npix <= 4096ull * 4096ull) _d3d->depth.assign(static_cast<size_t>(npix), 1.0f);
        }
    }
    return kD3dOk;
}

uint32_t Win::d3d_dev_get_rt(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t pp = arg(regs, 1);
    if (!pp) return kD3dErrInvalid;
    HandleObj* rto = get_handle(_d3d_rt_handle, HandleKind::kDSurface);
    if (!rto || !rto->dds) return kD3dErrGeneric;
    ++rto->dds->ref_count;
    wr32(pp, rto->dds->com_va);
    return kD3dOk;
}

uint32_t Win::d3d_dev_clear(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active || !_d3d) return kD3dOk;
    const uint32_t count   = arg(regs, 1);
    const uint32_t rects   = arg(regs, 2);
    const uint32_t flags   = arg(regs, 3);
    const uint32_t color   = arg(regs, 4);
    const float    zval    = u32_to_f32(arg(regs, 5));
    const uint32_t stencil = arg(regs, 6);

    GLbitfield mask = 0u;
    if (flags & 1u /* D3DCLEAR_TARGET */) {
        mask |= GL_COLOR_BUFFER_BIT;
        const float a = static_cast<float>((color >> 24) & 0xFFu) / 255.0f;
        const float r = static_cast<float>((color >> 16) & 0xFFu) / 255.0f;
        const float g = static_cast<float>((color >> 8) & 0xFFu) / 255.0f;
        const float b = static_cast<float>(color & 0xFFu) / 255.0f;
        glClearColor(r, g, b, a);
    }
    if (flags & 2u /* D3DCLEAR_ZBUFFER */) {
        mask |= GL_DEPTH_BUFFER_BIT;
        glDepthMask(GL_TRUE);
        glClearDepth(static_cast<double>(zval));
    }
    if (flags & 4u /* D3DCLEAR_STENCIL */) {
        mask |= GL_STENCIL_BUFFER_BIT;
        glClearStencil(static_cast<GLint>(stencil));
    }
    if (!mask) return kD3dOk;

    if (count > 0 && rects) {
        glEnable(GL_SCISSOR_TEST);
        const uint32_t n = count < 64u ? count : 64u;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t rva = rects + i * 16u;
            if (!gptr(rva, 16u)) break;
            const int32_t x1 = static_cast<int32_t>(rd32(rva + 0u));
            const int32_t y1 = static_cast<int32_t>(rd32(rva + 4u));
            const int32_t x2 = static_cast<int32_t>(rd32(rva + 8u));
            const int32_t y2 = static_cast<int32_t>(rd32(rva + 12u));
            if (x2 > x1 && y2 > y1) {
                const int32_t gl_y = static_cast<int32_t>(_gl_height) - y2;
                glScissor(x1, gl_y < 0 ? 0 : gl_y, x2 - x1, y2 - y1);
                glClear(mask);
            }
        }
        glDisable(GL_SCISSOR_TEST);
    } else {
        glDisable(GL_SCISSOR_TEST);
        glClear(mask);
    }
    if (!_d3d->rs[kRsZWriteEnable]) glDepthMask(GL_FALSE);
    return kD3dOk;
}

uint32_t Win::d3d_dev_set_transform(Machine&, abi::x86::VmRegs& regs) {
    if (!_d3d) return kD3dOk;
    const uint32_t type = arg(regs, 1);
    const uint32_t mva = arg(regs, 2);
    if (!mva || !gptr(mva, 64u)) return kD3dErrInvalid;
    Mat4 m{};
    memcpy(m.m, gptr(mva, 64u), 64u);
    if (type == 1u /* WORLD */ || type == 256u) _d3d->world = m;
    else if (type == 2u /* VIEW */) _d3d->view = m;
    else if (type == 3u /* PROJECTION */) _d3d->proj = m;
    return kD3dOk;
}

uint32_t Win::d3d_dev_get_transform(Machine&, abi::x86::VmRegs& regs) {
    if (!_d3d) return kD3dOk;
    const uint32_t type = arg(regs, 1);
    const uint32_t mva = arg(regs, 2);
    if (!mva || !gptr(mva, 64u)) return kD3dErrInvalid;
    const Mat4* src = &_d3d->world;
    if (type == 2u) src = &_d3d->view;
    else if (type == 3u) src = &_d3d->proj;
    memcpy(gptr(mva, 64u), src->m, 64u);
    return kD3dOk;
}

uint32_t Win::d3d_dev_mul_transform(Machine&, abi::x86::VmRegs& regs) {
    if (!_d3d) return kD3dOk;
    const uint32_t type = arg(regs, 1);
    const uint32_t mva = arg(regs, 2);
    if (!mva || !gptr(mva, 64u)) return kD3dErrInvalid;
    Mat4 m{};
    memcpy(m.m, gptr(mva, 64u), 64u);
    if (type == 1u || type == 256u) _d3d->world = mul_mat4_d3d(m, _d3d->world);
    else if (type == 2u) _d3d->view = mul_mat4_d3d(m, _d3d->view);
    else if (type == 3u) _d3d->proj = mul_mat4_d3d(m, _d3d->proj);
    return kD3dOk;
}

uint32_t Win::d3d_dev_set_viewport(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 1);
    if (!_d3d || !va || !gptr(va, 24u)) return kD3dErrInvalid;
    _d3d->vp_x = rd32(va + 0u);
    _d3d->vp_y = rd32(va + 4u);
    _d3d->vp_w = rd32(va + 8u);
    _d3d->vp_h = rd32(va + 12u);
    _d3d->vp_minz = u32_to_f32(rd32(va + 16u));
    _d3d->vp_maxz = u32_to_f32(rd32(va + 20u));
    if (_gl_active && _d3d->vp_w > 0 && _d3d->vp_h > 0) {
        const int32_t gl_y = static_cast<int32_t>(_gl_height) - static_cast<int32_t>(_d3d->vp_y + _d3d->vp_h);
        glViewport(static_cast<GLint>(_d3d->vp_x), gl_y < 0 ? 0 : gl_y,
                   static_cast<GLsizei>(_d3d->vp_w), static_cast<GLsizei>(_d3d->vp_h));
        glDepthRange(static_cast<double>(_d3d->vp_minz), static_cast<double>(_d3d->vp_maxz));
    }
    return kD3dOk;
}

uint32_t Win::d3d_dev_get_viewport(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 1);
    if (!_d3d || !va || !gptr(va, 24u)) return kD3dErrInvalid;
    wr32(va + 0u, _d3d->vp_x);
    wr32(va + 4u, _d3d->vp_y);
    wr32(va + 8u, _d3d->vp_w);
    wr32(va + 12u, _d3d->vp_h);
    wr32(va + 16u, f32_to_u32(_d3d->vp_minz));
    wr32(va + 20u, f32_to_u32(_d3d->vp_maxz));
    return kD3dOk;
}

uint32_t Win::d3d_dev_set_material(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 1);
    if (!_d3d || !va || !gptr(va, 68u)) return kD3dErrInvalid;
    memcpy(_d3d->material, gptr(va, 68u), 68u);
    if (_gl_active) {
        glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE,  &_d3d->material[0]);
        glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT,  &_d3d->material[4]);
        glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, &_d3d->material[8]);
        glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, &_d3d->material[12]);
        glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, _d3d->material[16]);
    }
    return kD3dOk;
}

uint32_t Win::d3d_dev_get_material(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 1);
    if (!_d3d || !va || !gptr(va, 68u)) return kD3dErrInvalid;
    memcpy(gptr(va, 68u), _d3d->material, 68u);
    return kD3dOk;
}

uint32_t Win::d3d_dev_set_light(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t idx = arg(regs, 1);
    const uint32_t va = arg(regs, 2);
    if (!_d3d || idx >= 8u || !va || !gptr(va, 104u)) return kD3dErrInvalid;
    memcpy(_d3d->lights[idx], gptr(va, 104u), 104u);
    if (_gl_active) {
        const GLenum lid = GL_LIGHT0 + idx;
        uint32_t type = 0;
        memcpy(&type, _d3d->lights[idx] + 0u, 4u);
        float diffuse[4], specular[4], ambient[4], pos[4]{0, 0, 1, 1};
        memcpy(diffuse,  _d3d->lights[idx] + 4u, 16u);
        memcpy(specular, _d3d->lights[idx] + 20u, 16u);
        memcpy(ambient,  _d3d->lights[idx] + 36u, 16u);
        glLightfv(lid, GL_DIFFUSE, diffuse);
        glLightfv(lid, GL_SPECULAR, specular);
        glLightfv(lid, GL_AMBIENT, ambient);
        if (type == 3u /* D3DLIGHT_DIRECTIONAL */) {
            float dir[3];
            memcpy(dir, _d3d->lights[idx] + 64u, 12u);
            pos[0] = -dir[0]; pos[1] = -dir[1]; pos[2] = -dir[2]; pos[3] = 0.0f;
        } else {
            memcpy(pos, _d3d->lights[idx] + 52u, 12u);
            pos[3] = 1.0f;
        }
        glLightfv(lid, GL_POSITION, pos);
    }
    return kD3dOk;
}

uint32_t Win::d3d_dev_get_light(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t idx = arg(regs, 1);
    const uint32_t va = arg(regs, 2);
    if (!_d3d || idx >= 8u || !va || !gptr(va, 104u)) return kD3dErrInvalid;
    memcpy(gptr(va, 104u), _d3d->lights[idx], 104u);
    return kD3dOk;
}

uint32_t Win::d3d_dev_light_enable(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t idx = arg(regs, 1);
    const bool en = arg(regs, 2) != 0u;
    if (!_d3d || idx >= 8u) return kD3dErrInvalid;
    _d3d->light_enabled[idx] = en;
    if (_gl_active) {
        if (en) glEnable(GL_LIGHT0 + idx);
        else glDisable(GL_LIGHT0 + idx);
    }
    return kD3dOk;
}

uint32_t Win::d3d_dev_get_light_enable(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t idx = arg(regs, 1);
    const uint32_t out = arg(regs, 2);
    if (!_d3d || idx >= 8u || !out) return kD3dErrInvalid;
    wr32(out, _d3d->light_enabled[idx] ? 1u : 0u);
    return kD3dOk;
}

uint32_t Win::d3d_dev_set_rs(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t vt = rd32(arg(regs, 0));
    const uint32_t state = arg(regs, 1);
    const uint32_t val = arg(regs, 2);
    if (vt == _vt_dev2 && state == 1) return set_texture(0, val);
    return set_render_state(state, val);
}

uint32_t Win::set_render_state(uint32_t state, uint32_t val) {
    if (!_d3d || state >= 256u) return kD3dOk;
    _d3d->rs[state] = val;
    if (!_gl_active) return kD3dOk;

    switch (state) {
    case kRsZEnable:
        if (val) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
        break;
    case kRsFillMode:
        glPolygonMode(GL_FRONT_AND_BACK, val == 1u ? GL_POINT : (val == 2u ? GL_LINE : GL_FILL));
        break;
    case kRsShadeMode:
        glShadeModel(val == 1u ? GL_FLAT : GL_SMOOTH);
        break;
    case kRsZWriteEnable:
        glDepthMask(val ? GL_TRUE : GL_FALSE);
        break;
    case kRsAlphaTestEnable:
        if (val) glEnable(GL_ALPHA_TEST); else glDisable(GL_ALPHA_TEST);
        break;
    case kRsSrcBlend:
    case kRsDestBlend:
        glBlendFunc(d3d_blend_to_gl(_d3d->rs[kRsSrcBlend]), d3d_blend_to_gl(_d3d->rs[kRsDestBlend]));
        break;
    case kRsCullMode:
        if (val == 1u /* NONE */) {
            glDisable(GL_CULL_FACE);
        } else if (val == 2u /* CW */) {
            glEnable(GL_CULL_FACE);
            glFrontFace(GL_CCW);
            glCullFace(GL_BACK);
        } else { /* CCW (D3D default) */
            glEnable(GL_CULL_FACE);
            glFrontFace(GL_CW);
            glCullFace(GL_BACK);
        }
        break;
    case kRsZFunc:
        glDepthFunc(d3d_cmp_to_gl(val));
        break;
    case kRsAlphaRef:
    case kRsAlphaFunc:
        glAlphaFunc(d3d_cmp_to_gl(_d3d->rs[kRsAlphaFunc]), static_cast<float>(_d3d->rs[kRsAlphaRef] & 0xFFu) / 255.0f);
        break;
    case kRsDitherEnable:
        if (val) glEnable(GL_DITHER); else glDisable(GL_DITHER);
        break;
    case kRsAlphaBlendEnable:
        if (val) glEnable(GL_BLEND); else glDisable(GL_BLEND);
        break;
    case kRsFogEnable:
        if (val) glEnable(GL_FOG); else glDisable(GL_FOG);
        break;
    case kRsFogColor: {
        const GLfloat c[4] = {
            static_cast<float>((val >> 16) & 0xFFu) / 255.0f,
            static_cast<float>((val >> 8) & 0xFFu) / 255.0f,
            static_cast<float>(val & 0xFFu) / 255.0f,
            static_cast<float>((val >> 24) & 0xFFu) / 255.0f,
        };
        glFogfv(GL_FOG_COLOR, c);
        break;
    }
    case kRsFogTableMode:
        glFogi(GL_FOG_MODE, val == 1u ? GL_EXP : (val == 2u ? GL_EXP2 : GL_LINEAR));
        break;
    case kRsFogStart:
        glFogf(GL_FOG_START, u32_to_f32(val));
        break;
    case kRsFogEnd:
        glFogf(GL_FOG_END, u32_to_f32(val));
        break;
    case kRsFogDensity:
        glFogf(GL_FOG_DENSITY, u32_to_f32(val));
        break;
    case kRsAmbient: {
        const GLfloat c[4] = {
            static_cast<float>((val >> 16) & 0xFFu) / 255.0f,
            static_cast<float>((val >> 8) & 0xFFu) / 255.0f,
            static_cast<float>(val & 0xFFu) / 255.0f,
            1.0f,
        };
        glLightModelfv(GL_LIGHT_MODEL_AMBIENT, c);
        break;
    }
    default:
        break;
    }
    return kD3dOk;
}

uint32_t Win::d3d_dev_get_rs(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t state = arg(regs, 1);
    const uint32_t out = arg(regs, 2);
    if (!_d3d || !out) return kD3dErrInvalid;
    wr32(out, state < 256u ? _d3d->rs[state] : 0u);
    return kD3dOk;
}

uint32_t Win::d3d_dev_set_texture(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t stage = arg(regs, 1);
    const uint32_t tex_com = arg(regs, 2);
    if (!_d3d || stage >= 8u) return kD3dErrInvalid;
    const uint32_t th = tex_com ? com_object_handle(tex_com) : 0u;
    return set_texture(stage, th);
}

uint32_t Win::set_texture(uint32_t stage, uint32_t th) {
    if (!_d3d || stage >= 8u) return kD3dErrInvalid;
    _d3d->tex_handle[stage] = th;
    if (_gl_active && stage == 0u) {
        if (th) {
            if (HandleObj* o = get_handle(th, HandleKind::kDSurface); o && o->dds) {
                d3d_upload_surface_tex(*o->dds);
                glBindTexture(GL_TEXTURE_2D, o->dds->gl_tex);
                glEnable(GL_TEXTURE_2D);
            }
        } else {
            glBindTexture(GL_TEXTURE_2D, 0u);
            glDisable(GL_TEXTURE_2D);
        }
    }
    return kD3dOk;
}

uint32_t Win::d3d_dev_get_texture(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t stage = arg(regs, 1);
    const uint32_t out = arg(regs, 2);
    if (!_d3d || stage >= 8u || !out) return kD3dErrInvalid;
    const uint32_t th = _d3d->tex_handle[stage];
    if (HandleObj* o = th ? get_handle(th, HandleKind::kDSurface) : nullptr; o && o->dds) {
        if (rd32(arg(regs, 0)) == _vt_dev3) {
            if (!o->legacy_com) o->legacy_com = dx_alloc_com(_vt_tex2, th);
            if (!o->legacy_com) return kD3dErrOutOfMem;
            ++o->dds->ref_count;
            wr32(out, o->legacy_com);
        } else {
            ++o->dds->ref_count;
            wr32(out, o->dds->com_va);
        }
    } else {
        wr32(out, 0u);
    }
    return kD3dOk;
}

uint32_t Win::d3d_dev_set_tss(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t stage = arg(regs, 1);
    const uint32_t type = arg(regs, 2);
    const uint32_t val = arg(regs, 3);
    if (!_d3d || stage >= 8u || type >= 32u) return kD3dOk;
    _d3d->tss[stage][type] = val;
    if (!_gl_active || stage != 0u) return kD3dOk;
    if (type == kTssAddressU) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, val == 3u ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    else if (type == kTssAddressV) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, val == 3u ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    else if (type == kTssMagFilter) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, val == 1u ? GL_NEAREST : GL_LINEAR);
    else if (type == kTssMinFilter) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, val == 1u ? GL_NEAREST : GL_LINEAR);
    else if (type == kTssColorOp) {
        if (val == 1u /* DISABLE */) glDisable(GL_TEXTURE_2D);
        else if (_d3d->tex_handle[0]) {
            glEnable(GL_TEXTURE_2D);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, val == 2u /* SELECTARG1 */ ? GL_REPLACE : GL_MODULATE);
        }
    }
    return kD3dOk;
}

uint32_t Win::d3d_dev_get_tss(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t stage = arg(regs, 1);
    const uint32_t type = arg(regs, 2);
    const uint32_t out = arg(regs, 3);
    if (!_d3d || stage >= 8u || !out) return kD3dErrInvalid;
    wr32(out, type < 32u ? _d3d->tss[stage][type] : 0u);
    return kD3dOk;
}

uint32_t Win::d3d_dev_validate(Machine&, abi::x86::VmRegs& regs) {
    if (const uint32_t p = arg(regs, 1)) wr32(p, 1u);
    return kD3dOk;
}

uint32_t Win::d3d_dev_load(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst_com = arg(regs, 1);
    const uint32_t src_com = arg(regs, 3);
    HandleObj* dh = dst_com ? get_handle(com_object_handle(dst_com), HandleKind::kDSurface) : nullptr;
    HandleObj* sh = src_com ? get_handle(com_object_handle(src_com), HandleKind::kDSurface) : nullptr;
    if (!dh || !dh->dds || !sh || !sh->dds) return kD3dErrInvalid;
    DDrawSurface& d = *dh->dds;
    const DDrawSurface& s = *sh->dds;
    if (d.width == s.width && d.height == s.height && d.bpp == s.bpp && d.pixel_va && s.pixel_va) {
        const uint32_t row_bytes = d.width * (d.bpp / 8u);
        for (uint32_t y = 0; y < d.height; ++y) {
            const uint8_t* sp = gptr(s.pixel_va + y * s.pitch, row_bytes);
            uint8_t* dp = gptr(d.pixel_va + y * d.pitch, row_bytes);
            if (sp && dp) memcpy(dp, sp, row_bytes);
        }
        d.gl_tex_dirty = true;
    }
    return kD3dOk;
}

// ============================================================================
// Core FVF vertex submission -> libGL (supports XYZRHW & XYZ, indexed & non-indexed)
// ============================================================================

namespace {

void emit_d3d_vertices(Win& win, Win::D3dState& st, uint32_t gl_w, uint32_t gl_h,
                       uint32_t pt, uint32_t fvf, const uint8_t* vbase, uint32_t stride,
                       uint32_t vcount, const uint16_t* indices, uint32_t icount) {
    if (!vbase || !stride) return;
    const uint32_t pos_type = fvf & kFvfPositionMask;
    const bool is_rhw = (pos_type == kFvfXyzRhw);
    const bool has_norm = !is_rhw && ((fvf & kFvfNormal) != 0u);
    const bool has_diff = (fvf & kFvfDiffuse) != 0u;
    const uint32_t ntex = (fvf & kFvfTexCountMask) >> kFvfTexCountShift;

    uint32_t off_norm = 0, off_diff = 0, off_tex0 = 0;
    uint32_t off = is_rhw ? 16u : 12u;
    if (!is_rhw && pos_type >= 0x0006u) off = 12u + ((pos_type - 0x0004u) / 2u) * 4u;
    if (fvf & kFvfNormal)   { off_norm = off; off += 12u; }
    if (fvf & 0x0020u)      { off += 4u; }
    if (fvf & kFvfDiffuse)  { off_diff = off; off += 4u; }
    if (fvf & kFvfSpecular) { off += 4u; }
    if (ntex > 0u)          { off_tex0 = off; }

    // Bind active stage-0 texture and filter/wrap parameters
    const bool tex_on = st.tex_handle[0] != 0u && st.tss[0][kTssColorOp] != 1u && ntex > 0u;
    bool ck_alpha = false;
    if (tex_on) {
        if (Win::HandleObj* o = win.get_handle(st.tex_handle[0], Win::HandleKind::kDSurface); o && o->dds) {
            win.d3d_upload_surface_tex(*o->dds);
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, o->dds->gl_tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, st.tss[0][kTssAddressU] == 3u ? GL_CLAMP_TO_EDGE : GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, st.tss[0][kTssAddressV] == 3u ? GL_CLAMP_TO_EDGE : GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, st.tss[0][kTssMagFilter] == 1u ? GL_NEAREST : GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, st.tss[0][kTssMinFilter] == 1u ? GL_NEAREST : GL_LINEAR);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, st.tss[0][kTssColorOp] == 2u ? GL_REPLACE : GL_MODULATE);
            if (st.rs[kRsColorKeyEnable] && o->dds->has_src_ckey && !st.rs[kRsAlphaTestEnable]) {
                ck_alpha = true;
                glEnable(GL_ALPHA_TEST);
                glAlphaFunc(GL_GREATER, 0.5f);
            }
        }
    } else {
        glDisable(GL_TEXTURE_2D);
    }

    // Set up projection / modelview matrices for either pre-transformed (XYZRHW) or 3D T&L (XYZ)
    if (is_rhw) {
        glDisable(GL_LIGHTING);
        // Screen-space vertices supply fog in specular alpha, not GL eye-space depth.
        if (!st.rs[kRsFogTableMode]) glDisable(GL_FOG);
        else if (st.rs[kRsFogEnable]) glEnable(GL_FOG);
        const float vw = static_cast<float>(st.vp_w ? st.vp_w : gl_w);
        const float vh = static_cast<float>(st.vp_h ? st.vp_h : gl_h);
        const float vx = static_cast<float>(st.vp_x);
        const float vy = static_cast<float>(st.vp_y);
        // Maps (sx*w, sy*w, sz*w, w) -> exact NDC (x in [-1,1], y top-down, z in [-1,1], w_clip=w)
        const GLfloat proj[16] = {
            2.0f / vw,  0.0f,       0.0f, 0.0f,
            0.0f,      -2.0f / vh,  0.0f, 0.0f,
            0.0f,       0.0f,       2.0f, 0.0f,
            -1.0f - 2.0f * vx / vw, 1.0f + 2.0f * vy / vh, -1.0f, 1.0f,
        };
        glMatrixMode(GL_PROJECTION);
        glLoadMatrixf(proj);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
    } else {
        if (has_norm && st.rs[kRsLighting]) glEnable(GL_LIGHTING); else glDisable(GL_LIGHTING);
        if (st.rs[kRsFogEnable]) glEnable(GL_FOG); else glDisable(GL_FOG);
        // D3D row-vector v * M == GL column-vector M^T * v; row-major storage IS already M^T in GL column-major!
        // Remap D3D Z [0,1] -> GL Z [-1,1] via z_gl = 2*z_d3d - w_d3d
        Mat4 zremap = Mat4::identity();
        zremap.m[10] = 2.0f;
        zremap.m[14] = -1.0f;
        const Mat4 p_gl = mul_mat4_d3d(st.proj, zremap);
        const Mat4 mv   = mul_mat4_d3d(st.world, st.view);
        glMatrixMode(GL_PROJECTION);
        glLoadMatrixf(p_gl.m);
        glMatrixMode(GL_MODELVIEW);
        glLoadMatrixf(mv.m);
    }

    const uint32_t count = indices ? icount : vcount;
    if (!count || !vcount) {
        if (ck_alpha) glDisable(GL_ALPHA_TEST);
        return;
    }

    const GLenum gl_pt = d3d_prim_to_gl(pt);
    const uint32_t tex0_fmt = (fvf >> 16u) & 3u;
    const uint32_t tex0_comps = (tex0_fmt == 3u) ? 1u : 2u;
    glBindBuffer(GL_ARRAY_BUFFER, 0u);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0u);
    glClientActiveTexture(GL_TEXTURE0);
    glDisableClientState(GL_NORMAL_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glEnableClientState(GL_VERTEX_ARRAY);

    if (!has_diff) glColor4f(1.0f, 1.0f, 1.0f, 1.0f);

    auto pack_bgra_to_rgba = [](const uint8_t* vp, uint32_t off_d) -> uint32_t {
        uint32_t argb = 0xFFFFFFFFu;
        memcpy(&argb, vp + off_d, 4u);
        return (argb & 0xFF00FF00u) | ((argb & 0x00FF0000u) >> 16) | ((argb & 0x000000FFu) << 16);
    };

    if (!indices) {
        if (is_rhw) {
            st.va_pos.resize(static_cast<size_t>(vcount) * 4u);
            float* dst = st.va_pos.data();
            for (uint32_t i = 0; i < vcount; ++i) {
                float p[4];
                memcpy(p, vbase + static_cast<size_t>(i) * stride, 16u);
                const float rhw = p[3];
                const float w = (rhw > 1.0e-6f && rhw < 1.0e6f) ? (1.0f / rhw) : 1.0f;
                dst[0] = p[0] * w; dst[1] = p[1] * w; dst[2] = p[2] * w; dst[3] = w;
                dst += 4;
            }
            glVertexPointer(4, GL_FLOAT, 0, st.va_pos.data());
        } else {
            glVertexPointer(3, GL_FLOAT, static_cast<GLsizei>(stride), vbase);
        }
        if (has_norm) {
            glEnableClientState(GL_NORMAL_ARRAY);
            glNormalPointer(GL_FLOAT, static_cast<GLsizei>(stride), vbase + off_norm);
        }
        if (has_diff) {
            st.va_col.resize(vcount);
            for (uint32_t i = 0; i < vcount; ++i) {
                st.va_col[i] = pack_bgra_to_rgba(vbase + static_cast<size_t>(i) * stride, off_diff);
            }
            glEnableClientState(GL_COLOR_ARRAY);
            glColorPointer(4, GL_UNSIGNED_BYTE, 0, st.va_col.data());
        }
        if (tex_on) {
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glTexCoordPointer(static_cast<GLint>(tex0_comps), GL_FLOAT, static_cast<GLsizei>(stride), vbase + off_tex0);
        }
        glDrawArrays(gl_pt, 0, static_cast<GLsizei>(vcount));
    } else {
        uint32_t min_vi = vcount, max_vi = 0, valid_cnt = 0;
        bool all_valid = true;
        for (uint32_t i = 0; i < icount; ++i) {
            const uint32_t vi = indices[i];
            if (vi >= vcount) {
                all_valid = false;
                continue;
            }
            if (vi < min_vi) min_vi = vi;
            if (vi > max_vi) max_vi = vi;
            ++valid_cnt;
        }
        if (valid_cnt > 0u) {
            const uint32_t span = max_vi - min_vi + 1u;
            const bool sparse_convert = (is_rhw || has_diff) && span > valid_cnt * 2u;
            if (sparse_convert) {
                // Gather only referenced vertices for small draws from large shared vertex buffers
                const uint32_t pos_comp = is_rhw ? 4u : 3u;
                st.va_pos.resize(static_cast<size_t>(valid_cnt) * pos_comp);
                if (has_norm) st.va_norm.resize(static_cast<size_t>(valid_cnt) * 3u);
                if (has_diff) st.va_col.resize(valid_cnt);
                if (tex_on)   st.va_uv.resize(static_cast<size_t>(valid_cnt) * 2u);
                uint32_t k = 0;
                for (uint32_t i = 0; i < icount; ++i) {
                    const uint32_t vi = indices[i];
                    if (vi >= vcount) continue;
                    const uint8_t* vp = vbase + static_cast<size_t>(vi) * stride;
                    if (is_rhw) {
                        float p[4];
                        memcpy(p, vp, 16u);
                        const float rhw = p[3];
                        const float w = (rhw > 1.0e-6f && rhw < 1.0e6f) ? (1.0f / rhw) : 1.0f;
                        float* dp = &st.va_pos[static_cast<size_t>(k) * 4u];
                        dp[0] = p[0] * w; dp[1] = p[1] * w; dp[2] = p[2] * w; dp[3] = w;
                    } else {
                        memcpy(&st.va_pos[static_cast<size_t>(k) * 3u], vp, 12u);
                    }
                    if (has_norm) memcpy(&st.va_norm[static_cast<size_t>(k) * 3u], vp + off_norm, 12u);
                    if (has_diff) st.va_col[k] = pack_bgra_to_rgba(vp, off_diff);
                    if (tex_on) {
                        if (tex0_comps == 1u) {
                            memcpy(&st.va_uv[static_cast<size_t>(k) * 2u], vp + off_tex0, 4u);
                            st.va_uv[static_cast<size_t>(k) * 2u + 1u] = 0.0f;
                        } else {
                            memcpy(&st.va_uv[static_cast<size_t>(k) * 2u], vp + off_tex0, 8u);
                        }
                    }
                    ++k;
                }
                glVertexPointer(static_cast<GLint>(pos_comp), GL_FLOAT, 0, st.va_pos.data());
                if (has_norm) { glEnableClientState(GL_NORMAL_ARRAY); glNormalPointer(GL_FLOAT, 0, st.va_norm.data()); }
                if (has_diff) { glEnableClientState(GL_COLOR_ARRAY); glColorPointer(4, GL_UNSIGNED_BYTE, 0, st.va_col.data()); }
                if (tex_on)   { glEnableClientState(GL_TEXTURE_COORD_ARRAY); glTexCoordPointer(2, GL_FLOAT, 0, st.va_uv.data()); }
                glDrawArrays(gl_pt, 0, static_cast<GLsizei>(valid_cnt));
            } else {
                const uint32_t base_vi = (is_rhw || has_diff) ? min_vi : 0u;
                const uint32_t conv_cnt = (is_rhw || has_diff) ? span : vcount;
                const uint8_t* vptr = vbase + static_cast<size_t>(base_vi) * stride;
                if (is_rhw) {
                    st.va_pos.resize(static_cast<size_t>(conv_cnt) * 4u);
                    float* dst = st.va_pos.data();
                    for (uint32_t i = 0; i < conv_cnt; ++i) {
                        float p[4];
                        memcpy(p, vptr + static_cast<size_t>(i) * stride, 16u);
                        const float rhw = p[3];
                        const float w = (rhw > 1.0e-6f && rhw < 1.0e6f) ? (1.0f / rhw) : 1.0f;
                        dst[0] = p[0] * w; dst[1] = p[1] * w; dst[2] = p[2] * w; dst[3] = w;
                        dst += 4;
                    }
                    glVertexPointer(4, GL_FLOAT, 0, st.va_pos.data());
                } else {
                    glVertexPointer(3, GL_FLOAT, static_cast<GLsizei>(stride), vptr);
                }
                if (has_norm) {
                    glEnableClientState(GL_NORMAL_ARRAY);
                    glNormalPointer(GL_FLOAT, static_cast<GLsizei>(stride), vptr + off_norm);
                }
                if (has_diff) {
                    st.va_col.resize(conv_cnt);
                    for (uint32_t i = 0; i < conv_cnt; ++i) {
                        st.va_col[i] = pack_bgra_to_rgba(vptr + static_cast<size_t>(i) * stride, off_diff);
                    }
                    glEnableClientState(GL_COLOR_ARRAY);
                    glColorPointer(4, GL_UNSIGNED_BYTE, 0, st.va_col.data());
                }
                if (tex_on) {
                    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
                    glTexCoordPointer(static_cast<GLint>(tex0_comps), GL_FLOAT, static_cast<GLsizei>(stride), vptr + off_tex0);
                }
                const uint16_t* idx_ptr = indices;
                if (!all_valid || base_vi != 0u) {
                    st.va_idx.resize(valid_cnt);
                    uint32_t k = 0;
                    for (uint32_t i = 0; i < icount; ++i) {
                        const uint32_t vi = indices[i];
                        if (vi < vcount) st.va_idx[k++] = static_cast<uint16_t>(vi - base_vi);
                    }
                    idx_ptr = st.va_idx.data();
                }
                glDrawElements(gl_pt, static_cast<GLsizei>(valid_cnt), GL_UNSIGNED_SHORT, idx_ptr);
            }
        }
    }

    glDisableClientState(GL_VERTEX_ARRAY);
    glDisableClientState(GL_NORMAL_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    if (ck_alpha) glDisable(GL_ALPHA_TEST);
}

} // namespace

// D3D2 passes a D3DVERTEXTYPE in the slot later used for FVF flags.
static uint32_t legacy_fvf(uint32_t type) {
    switch (type) {
    case 1: return 0x112; // VERTEX
    case 2: return 0x1e2; // LVERTEX
    case 3: return 0x1c4; // TLVERTEX
    default: return 0;
    }
}

uint32_t Win::d3d_dev_draw_prim(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active || !_d3d) return kD3dOk;
    const uint32_t pt     = arg(regs, 1);
    const uint32_t fvf    = rd32(arg(regs, 0)) == _vt_dev2 ? legacy_fvf(arg(regs, 2)) : arg(regs, 2);
    const uint32_t vva    = arg(regs, 3);
    const uint32_t vcount = arg(regs, 4);
    const uint32_t stride = fvf_vertex_stride(fvf);
    if (!vva || !vcount || !stride) return kD3dOk;
    const uint64_t bytes = static_cast<uint64_t>(vcount) * stride;
    if (bytes > _arena_size) return kD3dErrInvalid;
    const uint8_t* vp = gptr(vva, static_cast<uint32_t>(bytes));
    if (!vp) return kD3dErrInvalid;
    emit_d3d_vertices(*this, *_d3d, _gl_width, _gl_height, pt, fvf, vp, stride, vcount, nullptr, 0u);
    return kD3dOk;
}

uint32_t Win::d3d_dev_draw_indexed_prim(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active || !_d3d) return kD3dOk;
    const uint32_t pt     = arg(regs, 1);
    const uint32_t fvf    = rd32(arg(regs, 0)) == _vt_dev2 ? legacy_fvf(arg(regs, 2)) : arg(regs, 2);
    const uint32_t vva    = arg(regs, 3);
    const uint32_t vcount = arg(regs, 4);
    const uint32_t iva    = arg(regs, 5);
    const uint32_t icount = arg(regs, 6);
    const uint32_t stride = fvf_vertex_stride(fvf);
    if (!vva || !vcount || !iva || !icount || !stride) return kD3dOk;
    const uint64_t vbytes = static_cast<uint64_t>(vcount) * stride;
    const uint64_t ibytes = static_cast<uint64_t>(icount) * 2u;
    if (vbytes > _arena_size || ibytes > _arena_size) return kD3dErrInvalid;
    const uint8_t* vp = gptr(vva, static_cast<uint32_t>(vbytes));
    const uint8_t* ip = gptr(iva, static_cast<uint32_t>(ibytes));
    if (!vp || !ip) return kD3dErrInvalid;
    emit_d3d_vertices(*this, *_d3d, _gl_width, _gl_height, pt, fvf, vp, stride, vcount,
                      reinterpret_cast<const uint16_t*>(ip), icount);
    return kD3dOk;
}

uint32_t Win::d3d_dev_draw_prim_strided(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active || !_d3d) return kD3dOk;
    const uint32_t pt     = arg(regs, 1);
    const uint32_t fvf    = arg(regs, 2);
    const uint32_t sva    = arg(regs, 3);
    const uint32_t vcount = arg(regs, 4);
    if (!sva || !vcount || !gptr(sva, 32u)) return kD3dOk;
    const uint32_t pos_va = rd32(sva + 0u), pos_st = rd32(sva + 4u);
    if (!pos_va || !pos_st) return kD3dOk;
    const uint32_t stride = fvf_vertex_stride(fvf);
    if (!stride || static_cast<uint64_t>(vcount) * stride > 16u * 1024u * 1024u) return kD3dOk;
    std::vector<uint8_t> packed(static_cast<size_t>(vcount) * stride, 0u);
    const bool is_rhw = ((fvf & kFvfPositionMask) == kFvfXyzRhw);
    const uint32_t pos_sz = is_rhw ? 16u : 12u;
    const uint32_t nrm_va = rd32(sva + 8u),  nrm_st = rd32(sva + 12u);
    const uint32_t dif_va = rd32(sva + 16u), dif_st = rd32(sva + 20u);
    const uint32_t t0_va  = gptr(sva, 40u) ? rd32(sva + 32u) : 0u;
    const uint32_t t0_st  = gptr(sva, 40u) ? rd32(sva + 36u) : 0u;
    for (uint32_t i = 0; i < vcount; ++i) {
        uint8_t* dst = packed.data() + static_cast<size_t>(i) * stride;
        uint32_t o = 0u;
        if (const uint8_t* p = gptr(pos_va + i * pos_st, pos_sz)) memcpy(dst + o, p, pos_sz);
        o += pos_sz;
        if (fvf & kFvfNormal) {
            if (nrm_va) if (const uint8_t* p = gptr(nrm_va + i * nrm_st, 12u)) memcpy(dst + o, p, 12u);
            o += 12u;
        }
        if (fvf & kFvfDiffuse) {
            if (dif_va) if (const uint8_t* p = gptr(dif_va + i * dif_st, 4u)) memcpy(dst + o, p, 4u);
            o += 4u;
        }
        if (fvf & kFvfSpecular) o += 4u;
        if (((fvf & kFvfTexCountMask) >> kFvfTexCountShift) > 0u && t0_va) {
            if (const uint8_t* p = gptr(t0_va + i * t0_st, 8u)) memcpy(dst + o, p, 8u);
        }
    }
    emit_d3d_vertices(*this, *_d3d, _gl_width, _gl_height, pt, fvf, packed.data(), stride, vcount, nullptr, 0u);
    return kD3dOk;
}

uint32_t Win::d3d_dev_draw_indexed_prim_strided(Machine& m, abi::x86::VmRegs& regs) {
    if (!_gl_active || !_d3d) return kD3dOk;
    const uint32_t pt     = arg(regs, 1);
    const uint32_t fvf    = arg(regs, 2);
    const uint32_t sva    = arg(regs, 3);
    const uint32_t vcount = arg(regs, 4);
    const uint32_t iva    = arg(regs, 5);
    const uint32_t icount = arg(regs, 6);
    if (!sva || !vcount || !iva || !icount || !gptr(sva, 32u)) return kD3dOk;
    const uint64_t ibytes = static_cast<uint64_t>(icount) * 2ull;
    if (ibytes > _arena_size) return kD3dErrInvalid;
    const uint8_t* ip = gptr(iva, static_cast<uint32_t>(ibytes));
    if (!ip) return kD3dErrInvalid;
    const uint32_t pos_va = rd32(sva + 0u), pos_st = rd32(sva + 4u);
    if (!pos_va || !pos_st) return kD3dOk;
    const uint32_t stride = fvf_vertex_stride(fvf);
    if (!stride || static_cast<uint64_t>(vcount) * stride > 16u * 1024u * 1024u) return kD3dOk;
    std::vector<uint8_t> packed(static_cast<size_t>(vcount) * stride, 0u);
    const bool is_rhw = ((fvf & kFvfPositionMask) == kFvfXyzRhw);
    const uint32_t pos_sz = is_rhw ? 16u : 12u;
    const uint32_t nrm_va = rd32(sva + 8u),  nrm_st = rd32(sva + 12u);
    const uint32_t dif_va = rd32(sva + 16u), dif_st = rd32(sva + 20u);
    const uint32_t t0_va  = gptr(sva, 40u) ? rd32(sva + 32u) : 0u;
    const uint32_t t0_st  = gptr(sva, 40u) ? rd32(sva + 36u) : 0u;
    for (uint32_t i = 0; i < vcount; ++i) {
        uint8_t* dst = packed.data() + static_cast<size_t>(i) * stride;
        uint32_t o = 0u;
        if (const uint8_t* p = gptr(pos_va + i * pos_st, pos_sz)) memcpy(dst + o, p, pos_sz);
        o += pos_sz;
        if (fvf & kFvfNormal) {
            if (nrm_va) if (const uint8_t* p = gptr(nrm_va + i * nrm_st, 12u)) memcpy(dst + o, p, 12u);
            o += 12u;
        }
        if (fvf & kFvfDiffuse) {
            if (dif_va) if (const uint8_t* p = gptr(dif_va + i * dif_st, 4u)) memcpy(dst + o, p, 4u);
            o += 4u;
        }
        if (fvf & kFvfSpecular) o += 4u;
        if (((fvf & kFvfTexCountMask) >> kFvfTexCountShift) > 0u && t0_va) {
            if (const uint8_t* p = gptr(t0_va + i * t0_st, 8u)) memcpy(dst + o, p, 8u);
        }
    }
    (void)m;
    emit_d3d_vertices(*this, *_d3d, _gl_width, _gl_height, pt, fvf, packed.data(), stride, vcount,
                      reinterpret_cast<const uint16_t*>(ip), icount);
    return kD3dOk;
}

uint32_t Win::d3d_dev_draw_prim_vb(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active || !_d3d) return kD3dOk;
    const uint32_t pt     = arg(regs, 1);
    const uint32_t vb_com = arg(regs, 2);
    const uint32_t start  = arg(regs, 3);
    const uint32_t count  = arg(regs, 4);
    HandleObj* vo = vb_com ? get_handle(com_object_handle(vb_com), HandleKind::kD3DVertexBuf7) : nullptr;
    if (!vo || !vo->aux2 || !count) return kD3dErrInvalid;
    const uint32_t stride = fvf_vertex_stride(vo->aux1);
    const uint64_t end_v = static_cast<uint64_t>(start) + count;
    const uint64_t voff = static_cast<uint64_t>(start) * stride;
    const uint64_t vbytes = static_cast<uint64_t>(count) * stride;
    if (!stride || end_v > vo->temp_bmp || voff > 0xFFFFFFFFull || vo->aux2 > 0xFFFFFFFFull - voff || vbytes > _arena_size) return kD3dErrInvalid;
    const uint8_t* vp = gptr(static_cast<uint32_t>(vo->aux2 + voff), static_cast<uint32_t>(vbytes));
    if (!vp) return kD3dErrInvalid;
    emit_d3d_vertices(*this, *_d3d, _gl_width, _gl_height, pt, vo->aux1, vp, stride, count, nullptr, 0u);
    return kD3dOk;
}

uint32_t Win::d3d_dev_draw_indexed_prim_vb(Machine&, abi::x86::VmRegs& regs) {
    if (!_gl_active || !_d3d) return kD3dOk;
    const uint32_t pt     = arg(regs, 1);
    const uint32_t vb_com = arg(regs, 2);
    const uint32_t start  = arg(regs, 3);
    const uint32_t vcount = arg(regs, 4);
    const uint32_t iva    = arg(regs, 5);
    const uint32_t icount = arg(regs, 6);
    HandleObj* vo = vb_com ? get_handle(com_object_handle(vb_com), HandleKind::kD3DVertexBuf7) : nullptr;
    if (!vo || !vo->aux2 || !vcount || !iva || !icount) return kD3dErrInvalid;
    const uint32_t stride = fvf_vertex_stride(vo->aux1);
    const uint64_t end_v = static_cast<uint64_t>(start) + vcount;
    const uint64_t voff = static_cast<uint64_t>(start) * stride;
    const uint64_t vbytes = static_cast<uint64_t>(vcount) * stride;
    const uint64_t ibytes = static_cast<uint64_t>(icount) * 2ull;
    if (!stride || end_v > vo->temp_bmp || voff > 0xFFFFFFFFull || vo->aux2 > 0xFFFFFFFFull - voff || vbytes > _arena_size || ibytes > _arena_size) return kD3dErrInvalid;
    const uint8_t* vp = gptr(static_cast<uint32_t>(vo->aux2 + voff), static_cast<uint32_t>(vbytes));
    const uint8_t* ip = gptr(iva, static_cast<uint32_t>(ibytes));
    if (!vp || !ip) return kD3dErrInvalid;
    emit_d3d_vertices(*this, *_d3d, _gl_width, _gl_height, pt, vo->aux1, vp, stride, vcount,
                      reinterpret_cast<const uint16_t*>(ip), icount);
    return kD3dOk;
}

uint32_t Win::d3d_dev_set_clip_plane(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t idx = arg(regs, 1);
    const uint32_t va = arg(regs, 2);
    if (!_d3d || idx >= 6u || !va || !gptr(va, 16u)) return kD3dErrInvalid;
    memcpy(_d3d->clip_planes[idx], gptr(va, 16u), 16u);
    if (_gl_active) {
        const GLdouble eq[4] = {_d3d->clip_planes[idx][0], _d3d->clip_planes[idx][1],
                                _d3d->clip_planes[idx][2], _d3d->clip_planes[idx][3]};
        glClipPlane(GL_CLIP_PLANE0 + idx, eq);
    }
    return kD3dOk;
}

uint32_t Win::d3d_dev_get_clip_plane(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t idx = arg(regs, 1);
    const uint32_t va = arg(regs, 2);
    if (!_d3d || idx >= 6u || !va || !gptr(va, 16u)) return kD3dErrInvalid;
    memcpy(gptr(va, 16u), _d3d->clip_planes[idx], 16u);
    return kD3dOk;
}

uint32_t Win::d3d_dev_create_sb(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t out = arg(regs, 2);
    if (out && _d3d) wr32(out, _d3d->next_sb++);
    return kD3dOk;
}

uint32_t Win::d3d_dev_end_sb(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t out = arg(regs, 1);
    if (out && _d3d) wr32(out, _d3d->next_sb++);
    return kD3dOk;
}

// ============================================================================
// IDirect3DVertexBuffer7 methods
// ============================================================================

uint32_t Win::d3d_vb_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    if (HandleObj* o = get_handle(h, HandleKind::kD3DVertexBuf7)) {
        if (o->aux0 > 1u) return --o->aux0;
        if (o->aux2) (void)vm_free(o->aux2);
        if (o->font_h) (void)heap_free(o->font_h);
        close_handle(h);
    }
    return 0u;
}

uint32_t Win::d3d_vb_lock(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    const uint32_t pp = arg(regs, 2);
    const uint32_t psz = arg(regs, 3);
    HandleObj* o = get_handle(h, HandleKind::kD3DVertexBuf7);
    if (!o || !o->aux2 || !pp) return kD3dErrInvalid;
    wr32(pp, o->aux2);
    if (psz) wr32(psz, static_cast<uint32_t>(o->cur_x));
    return kD3dOk;
}

uint32_t Win::d3d_vb_unlock(Machine&, abi::x86::VmRegs&) { return kD3dOk; }

uint32_t Win::d3d_vb_process_vertices(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst_h   = com_object_handle(arg(regs, 0));
    const uint32_t dst_idx = arg(regs, 2);
    const uint32_t count   = arg(regs, 3);
    const uint32_t src_com = arg(regs, 4);
    const uint32_t src_idx = arg(regs, 5);
    HandleObj* dst = get_handle(dst_h, HandleKind::kD3DVertexBuf7);
    HandleObj* src = src_com ? get_handle(com_object_handle(src_com), HandleKind::kD3DVertexBuf7) : nullptr;
    if (!dst || !src || !dst->aux2 || !src->aux2 || !count) return kD3dErrInvalid;
    const uint32_t s_st = fvf_vertex_stride(src->aux1);
    const uint32_t d_st = fvf_vertex_stride(dst->aux1);
    if (!s_st || !d_st) return kD3dErrInvalid;
    if (static_cast<uint64_t>(src_idx) + count > src->temp_bmp || static_cast<uint64_t>(dst_idx) + count > dst->temp_bmp) return kD3dErrInvalid;
    if (src->aux1 == dst->aux1) {
        const uint64_t soff = static_cast<uint64_t>(src_idx) * s_st;
        const uint64_t doff = static_cast<uint64_t>(dst_idx) * d_st;
        const uint64_t bytes = static_cast<uint64_t>(count) * s_st;
        if (soff > 0xFFFFFFFFull || doff > 0xFFFFFFFFull || src->aux2 > 0xFFFFFFFFull - soff || dst->aux2 > 0xFFFFFFFFull - doff || bytes > _arena_size)
            return kD3dErrInvalid;
        const uint8_t* sp = gptr(static_cast<uint32_t>(src->aux2 + soff), static_cast<uint32_t>(bytes));
        uint8_t* dp = gptr(static_cast<uint32_t>(dst->aux2 + doff), static_cast<uint32_t>(bytes));
        if (sp && dp) memmove(dp, sp, static_cast<size_t>(bytes));
    }
    return kD3dOk;
}

uint32_t Win::d3d_vb_get_desc(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    const uint32_t va = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kD3DVertexBuf7);
    if (!o || !va || !gptr(va, 16u)) return kD3dErrInvalid;
    wr32(va + 0u, 16u);
    wr32(va + 4u, 0u);
    wr32(va + 8u, o->aux1);
    wr32(va + 12u, o->temp_bmp);
    return kD3dOk;
}

uint32_t Win::ensure_legacy_desc() {
    if (_legacy_desc) return _legacy_desc;
    const uint32_t p = heap_alloc(1024, true);
    if (!p) return 0;
    _legacy_desc = p;
    write_d3d_device_desc7(*this, p + 640);
    wr32(p, 172); wr32(p + 4, 0x7ff); wr32(p + 8, 2);
    wr32(p + 12, rd32(p + 640));
    wr32(p + 16, 8); wr32(p + 28, 16);
    memcpy(gptr(p + 44, 112), gptr(p + 644, 112), 112);
    wr32(p + 156, 0x500); wr32(p + 160, 0x400);
    wr32(p + 164, 0x100000); wr32(p + 168, 65535);
    wr32(p + 256, 172);
    memcpy(gptr(p + 512, 16), kIidHalDevice, 16);
    write_cstr(p + 528, 64, "krnl DirectDraw RGB rasterizer");
    write_cstr(p + 592, 48, "Direct3D HAL");
    return p;
}

// Direct3D 1 uses a six-argument enumeration callback and two D3DDEVICEDESCs.
uint32_t Win::legacy_enum(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t cb = arg(regs, 1);
    if (!cb) return kD3dErrInvalid;
    const uint32_t p = ensure_legacy_desc();
    if (!p) return kD3dErrOutOfMem;
    const uint32_t args[] = {p + 512, p + 528, p + 592, p, p + 256, arg(regs, 2)};
    regs.rax = 0;
    invoke_callback(regs, cb, args, 6, true);
    return 0;
}

uint32_t Win::legacy_device(uint32_t surface, uint32_t dst) {
    return create_d3d_device(0, surface, dst, _vt_dev1);
}

uint32_t Win::legacy_caps(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t desc = ensure_legacy_desc();
    if (!desc) return kD3dErrOutOfMem;
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t dst = arg(regs, i + 1);
        if (!dst) continue;
        if (!gptr(dst, 4)) return kD3dErrInvalid;
        const uint32_t want = rd32(dst);
        if (want < 4u) return kD3dErrInvalid;
        const uint32_t n = want < 172u ? want : 172u;
        if (!gptr(dst, n)) return kD3dErrInvalid;
        memmove(gptr(dst, n), gptr(desc + 256 * i, n), n);
        wr32(dst, n);
    }
    return 0;
}

uint32_t Win::legacy_object(uint32_t vt, uint32_t dst, uint32_t size) {
    if (!dst || !gptr(dst, 4)) return kD3dErrInvalid;
    HandleObj obj;
    obj.kind = HandleKind::kD3DLegacy;
    obj.aux0 = 1;
    obj.aux1 = size;
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) return kD3dErrOutOfMem;
    HandleObj* o = get_handle(h);
    o->aux2 = vm_alloc(0, size + 64);
    if (!o->aux2) { close_handle(h); return kD3dErrOutOfMem; }
    const uint32_t com = dx_alloc_com(vt, h);
    if (!com) { vm_free(o->aux2); close_handle(h); return kD3dErrOutOfMem; }
    wr32(dst, com);
    return 0;
}

uint32_t Win::legacy_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t com = arg(regs, 0), h = com_object_handle(com);
    HandleObj* o = get_handle(h, HandleKind::kD3DLegacy);
    if (!o) return 0;
    if (o->aux0 > 1) return --o->aux0;
    vm_free(o->aux2);
    heap_free(com);
    close_handle(h);
    return 0;
}

uint32_t Win::legacy_viewport(Machine&, abi::x86::VmRegs& regs) {
    return legacy_object(_vt_view1, arg(regs, 1), 0);
}

uint32_t Win::legacy_set_view(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t p = arg(regs, 1);
    if (!_d3d || !gptr(p, 44)) return kD3dErrInvalid;
    _d3d->vp_x = rd32(p+4); _d3d->vp_y = rd32(p+8);
    _d3d->vp_w = rd32(p+12); _d3d->vp_h = rd32(p+16);
    if (_gl_active && _d3d->vp_w > 0 && _d3d->vp_h > 0) {
        const int32_t gl_y = static_cast<int32_t>(_gl_height) - static_cast<int32_t>(_d3d->vp_y + _d3d->vp_h);
        glViewport(static_cast<GLint>(_d3d->vp_x), gl_y < 0 ? 0 : gl_y,
                   static_cast<GLsizei>(_d3d->vp_w), static_cast<GLsizei>(_d3d->vp_h));
    }
    return 0;
}

void Win::legacy_clear_depth() {
    if (_d3d) for (float& z : _d3d->depth) z = 1.0f;
}

uint32_t Win::legacy_clear(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t flags = arg(regs, 3);
    if (!_d3d) return kD3dErrInvalid;
    if (flags & 2) legacy_clear_depth();
    if (flags & 1) {
        auto* rt = get_handle(_d3d_rt_handle, HandleKind::kDSurface);
        if (!rt || !rt->dds) return kD3dErrInvalid;
        const uint32_t len = rt->dds->height * rt->dds->pitch;
        if (auto* data = gptr(rt->dds->pixel_va, len)) memset(data, 0, len);
    }
    return 0;
}

uint32_t Win::legacy_buffer(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t p = arg(regs, 1);
    if (!gptr(p, 20)) return kD3dErrInvalid;
    const uint32_t size = rd32(p + 12);
    if (!size || size > _arena_size - 64) return kD3dErrInvalid;
    return legacy_object(_vt_buf1, arg(regs, 2), size);
}

uint32_t Win::legacy_lock(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kD3DLegacy);
    const uint32_t dst = arg(regs, 1);
    if (!o || !gptr(dst, 20)) return kD3dErrInvalid;
    wr32(dst, 20); wr32(dst + 4, 7); wr32(dst + 8, 1);
    wr32(dst + 12, o->aux1); wr32(dst + 16, o->aux2 + 64);
    return 0;
}

uint32_t Win::legacy_set_data(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kD3DLegacy);
    const uint32_t src = arg(regs, 1);
    if (!o || !gptr(src, 48)) return kD3dErrInvalid;
    memmove(gptr(o->aux2, 48), gptr(src, 48), 48);
    return 0;
}

uint32_t Win::legacy_get_data(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kD3DLegacy);
    const uint32_t dst = arg(regs, 1);
    if (!o || !gptr(dst, 48)) return kD3dErrInvalid;
    memmove(gptr(dst, 48), gptr(o->aux2, 48), 48);
    return 0;
}

uint32_t Win::legacy_tex_handle(Machine&, abi::x86::VmRegs& regs) {
    wr32(arg(regs, 2), com_object_handle(arg(regs, 0)));
    return 0;
}

uint32_t Win::legacy_tex_load(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* d = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDSurface);
    HandleObj* s = get_handle(com_object_handle(arg(regs, 1)), HandleKind::kDSurface);
    if (!d || !s || !d->dds || !s->dds) return kD3dErrInvalid;
    auto& dst = *d->dds;
    auto& src = *s->dds;
    if (src.pitch != dst.pitch || src.height != dst.height) return kD3dErrInvalid;
    const uint32_t bytes = src.pitch * src.height;
    if (!gptr(src.pixel_va, bytes) || !gptr(dst.pixel_va, bytes)) return kD3dErrInvalid;
    memmove(gptr(dst.pixel_va, bytes), gptr(src.pixel_va, bytes), bytes);
    dst.has_src_ckey = src.has_src_ckey;
    dst.color_key_src = src.color_key_src;
    dst.gl_tex_dirty = true;
    return 0;
}

// D3DTLVERTEX contains screen coordinates, reciprocal W and packed ARGB.
// Execute buffers target the DirectDraw back buffer, which may be locked
// for CPU drawing between scenes. Keep it coherent without a GL readback.
void Win::legacy_triangle(uint32_t a, uint32_t b, uint32_t c) {
    HandleObj* rt = get_handle(_d3d_rt_handle, HandleKind::kDSurface);
    if (!rt || !rt->dds || rt->dds->bpp != 16) return;
    auto& dst = *rt->dds;
    if (!dst.width || !dst.height || dst.pitch < dst.width * 2u) return;
    const uint64_t dst_bytes = static_cast<uint64_t>(dst.height) * dst.pitch;
    const uint64_t dst_pixels = static_cast<uint64_t>(dst.width) * dst.height;
    if (dst_bytes > _arena_size || dst_bytes > 0xFFFFF000ull) return;
    auto* pixels = gptr(dst.pixel_va, static_cast<uint32_t>(dst_bytes));
    if (!pixels || _d3d->depth.size() != dst_pixels) return;
    struct Vertex {
        float x, y, z, rw;
        uint32_t color, spec;
        float u, v;
    };
    Vertex verts[3];
    unsigned i = 0;
    for (uint32_t va : {a, b, c}) {
        const uint8_t* vp = gptr(va, 32);
        if (!vp) return;
        auto& p = verts[i++];
        memcpy(&p, vp, 32);
        if (!(p.x >= -65536 && p.x <= 65536 && p.y >= -65536 && p.y <= 65536)) return;
    }
    const auto& p = verts[0];
    const auto& q = verts[1];
    const auto& r = verts[2];
    const float area = (q.x-p.x)*(r.y-p.y) - (q.y-p.y)*(r.x-p.x);
    if (area > -0.0001f && area < 0.0001f) return;
    int left = static_cast<int>(dst.width), top = static_cast<int>(dst.height), right = 0, bottom = 0;
    for (const auto& t : verts) {
        const int x = static_cast<int>(t.x), y = static_cast<int>(t.y);
        if (x < left) left = x;
        if (x > right) right = x;
        if (y < top) top = y;
        if (y > bottom) bottom = y;
    }
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right >= static_cast<int>(dst.width)) right = static_cast<int>(dst.width) - 1;
    if (bottom >= static_cast<int>(dst.height)) bottom = static_cast<int>(dst.height) - 1;
    auto* h = get_handle(_d3d->tex_handle[0], HandleKind::kDSurface);
    const auto* tex = h && h->dds ? h->dds.get() : nullptr;
    const uint8_t* image = nullptr;
    if (tex && tex->width > 0 && tex->height > 0 && (tex->bpp == 16 || tex->bpp == 32)) {
        const uint32_t tbytes = tex->bpp / 8u;
        const uint64_t tsz = static_cast<uint64_t>(tex->pitch) * tex->height;
        if (tex->pitch >= static_cast<uint64_t>(tex->width) * tbytes && tsz <= _arena_size && tsz <= 0xFFFFF000ull) {
            image = gptr(tex->pixel_va, static_cast<uint32_t>(tsz));
        }
    }
    const auto& rs = _d3d->rs;
    const float inv = 1.0f / area;
    const float dw1_dx = (r.y - p.y) * inv, dw1_dy = -(r.x - p.x) * inv;
    const float dw2_dx = -(q.y - p.y) * inv, dw2_dy = (q.x - p.x) * inv;
    const uint32_t t_rsh = tex && tex->r_mask ? static_cast<uint32_t>(__builtin_ctz(tex->r_mask)) : 0u;
    const uint32_t t_gsh = tex && tex->g_mask ? static_cast<uint32_t>(__builtin_ctz(tex->g_mask)) : 0u;
    const uint32_t t_bsh = tex && tex->b_mask ? static_cast<uint32_t>(__builtin_ctz(tex->b_mask)) : 0u;
    const uint32_t t_ash = tex && tex->a_mask ? static_cast<uint32_t>(__builtin_ctz(tex->a_mask)) : 0u;
    const uint32_t t_rmax = tex && tex->r_mask ? (tex->r_mask >> t_rsh) : 0u;
    const uint32_t t_gmax = tex && tex->g_mask ? (tex->g_mask >> t_gsh) : 0u;
    const uint32_t t_bmax = tex && tex->b_mask ? (tex->b_mask >> t_bsh) : 0u;
    const uint32_t t_amax = tex && tex->a_mask ? (tex->a_mask >> t_ash) : 0u;
    auto fast_ch = [](uint32_t px, uint32_t mask, uint32_t sh, uint32_t maxv) -> unsigned {
        if (!mask) return 255u;
        const uint32_t v = (px & mask) >> sh;
        if (maxv == 255u) return v;
        if (maxv == 31u) return (v << 3) | (v >> 2);
        if (maxv == 63u) return (v << 2) | (v >> 4);
        if (maxv == 15u) return (v << 4) | v;
        if (maxv == 1u) return v ? 255u : 0u;
        return (v * 255u + (maxv >> 1)) / maxv;
    };
    const float x0_off = static_cast<float>(left) - p.x;
    float w1_row = x0_off * dw1_dx + (static_cast<float>(top) - p.y) * dw1_dy;
    float w2_row = x0_off * dw2_dx + (static_cast<float>(top) - p.y) * dw2_dy;
    for (int y = top; y <= bottom; ++y, w1_row += dw1_dy, w2_row += dw2_dy) {
        auto* row = reinterpret_cast<uint16_t*>(pixels + static_cast<size_t>(y) * dst.pitch);
        float w1 = w1_row, w2 = w2_row;
        for (int x = left; x <= right; ++x, w1 += dw1_dx, w2 += dw2_dx) {
            const float w0 = 1.0f - w1 - w2;
            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;
            const float z = p.z*w0 + q.z*w1 + r.z*w2;
            float& depth = _d3d->depth[static_cast<size_t>(y) * dst.width + static_cast<size_t>(x)];
            if (rs[kRsZEnable] && rs[kRsZFunc] != 8 && !(z <= depth)) continue;
            auto channel = [&](unsigned shift) -> unsigned {
                const float v = ((p.color >> shift) & 255) * w0 +
                                ((q.color >> shift) & 255) * w1 +
                                ((r.color >> shift) & 255) * w2 + 0.5f;
                if (!(v > 0.0f)) return 0u;
                return v >= 255.0f ? 255u : static_cast<unsigned>(v);
            };
            unsigned red = channel(16), green = channel(8), blue = channel(0), alpha = channel(24);
            if (image) {
                const float f0 = p.rw*w0, f1 = q.rw*w1, f2 = r.rw*w2;
                const float recip = 1.0f / (f0 + f1 + f2);
                auto coord = [](float t, unsigned size) -> unsigned {
                    if (!(t >= -10000 && t <= 10000)) return 0;
                    float frac = t - static_cast<int>(t);
                    if (frac < 0) frac += 1;
                    return static_cast<unsigned>(frac * size) % size;
                };
                const unsigned tx = coord((p.u*f0 + q.u*f1 + r.u*f2)*recip, tex->width);
                const unsigned ty = coord((p.v*f0 + q.v*f1 + r.v*f2)*recip, tex->height);
                const unsigned bytes = tex->bpp / 8;
                uint32_t sample = 0;
                memcpy(&sample, image + static_cast<size_t>(ty) * tex->pitch + static_cast<size_t>(tx) * bytes, bytes);
                if (rs[kRsColorKeyEnable] && tex->has_src_ckey && sample == tex->color_key_src) continue;
                red = red * fast_ch(sample, tex->r_mask, t_rsh, t_rmax) / 255u;
                green = green * fast_ch(sample, tex->g_mask, t_gsh, t_gmax) / 255u;
                blue = blue * fast_ch(sample, tex->b_mask, t_bsh, t_bmax) / 255u;
                if (tex->a_mask) alpha = alpha * fast_ch(sample, tex->a_mask, t_ash, t_amax) / 255u;
            }
            if (rs[kRsAlphaTestEnable] && alpha <= rs[kRsAlphaRef]) continue;
            if (rs[kRsZEnable] && rs[kRsZWriteEnable]) depth = z;
            if (rs[kRsAlphaBlendEnable]) {
                auto blend = [&](unsigned src, unsigned old) {
                    const unsigned sf = rs[kRsSrcBlend] == 5 ? alpha : 255;
                    const unsigned df = rs[kRsDestBlend] == 6 ? 255 - alpha : (rs[kRsDestBlend] == 2 ? 255 : 0);
                    const unsigned val = (src * sf + old * df) / 255;
                    return val > 255 ? 255u : val;
                };
                red = blend(red, (row[x] >> 8) & 248);
                green = blend(green, (row[x] >> 3) & 252);
                blue = blend(blue, (row[x] << 3) & 248);
            }
            row[x] = static_cast<uint16_t>(((red & 248) << 8) | ((green & 252) << 3) | (blue >> 3));
        }
    }
}

uint32_t Win::legacy_execute(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(com_object_handle(arg(regs, 1)), HandleKind::kD3DLegacy);
    if (!o || !_d3d) return kD3dErrInvalid;
    const uint32_t data = o->aux2, base = data + 64, size = o->aux1;
    const uint32_t vo = rd32(data + 4), count = rd32(data + 8);
    uint32_t off = rd32(data + 12);
    const uint32_t len = rd32(data + 16);
    if (vo > size || count > (size - vo) / 32 || off > size || len > size - off) return kD3dErrInvalid;
    const uint32_t end = off + len;
    while (end - off >= 4) {
        const uint32_t op = rd8(base + off), stride = rd8(base + off + 1), n = rd16(base + off + 2);
        off += 4;
        if (op == 11) break; // D3DOP_EXIT
        if (stride * n > end - off) return kD3dErrInvalid;
        if (op == 8 && stride == 8) { // D3DOP_STATERENDER
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t p = base + off + i * 8;
                const uint32_t state = rd32(p), val = rd32(p + 4);
                if (state == 1) set_texture(0, val);
                else set_render_state(state, val);
            }
        } else if (op == 3 && stride == 8 && n && count) { // D3DOP_TRIANGLE
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t tri = base + off + i * 8;
                const uint32_t a = rd16(tri), b = rd16(tri + 2), c = rd16(tri + 4);
                if (a >= count || b >= count || c >= count) return kD3dErrInvalid;
                legacy_triangle(base + vo + a * 32, base + vo + b * 32, base + vo + c * 32);
            }
        }
        off += stride * n;
    }
    return 0;
}

} // namespace vrtl
