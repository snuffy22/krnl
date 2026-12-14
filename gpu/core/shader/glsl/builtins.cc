// GLSL built-in function signatures, overload resolution and built-in variable declarations
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/shader/glsl/internal.h"

namespace gpu::shader::glsl {
namespace {

// Parameter / return patterns. N binds a generic vector size, (C, R) a matrix shape.
enum P : uint8_t {
    pVoid, pF, pB, pV2, pV3, pV4,
    pG,              // float genType, N = 1..4
    pVN, pIN, pBN,   // vecN / ivecN / bvecN, N = 2..4
    pM, pMT,         // matCxR / matRxC
    pMR, pMC,        // vecR / vecC (outerProduct)
    pS1, pS2, pS3, pSC, pS1S, pS2S, pS2R,
};

constexpr uint8_t fFrag = 1, fVert = 2, fDesk = 4, f120 = 8, fDeriv = 16;

struct Fn {
    const char* name;
    In in;
    P ret;
    uint8_t np;
    P p[3];
    uint8_t flags;
};

constexpr Fn kFns[] = {
    {"radians", In::kRadians, pG, 1, {pG}, 0},
    {"degrees", In::kDegrees, pG, 1, {pG}, 0},
    {"sin", In::kSin, pG, 1, {pG}, 0},
    {"cos", In::kCos, pG, 1, {pG}, 0},
    {"tan", In::kTan, pG, 1, {pG}, 0},
    {"asin", In::kAsin, pG, 1, {pG}, 0},
    {"acos", In::kAcos, pG, 1, {pG}, 0},
    {"atan", In::kAtan2, pG, 2, {pG, pG}, 0},
    {"atan", In::kAtan, pG, 1, {pG}, 0},
    {"pow", In::kPow, pG, 2, {pG, pG}, 0},
    {"exp", In::kExp, pG, 1, {pG}, 0},
    {"log", In::kLog, pG, 1, {pG}, 0},
    {"exp2", In::kExp2, pG, 1, {pG}, 0},
    {"log2", In::kLog2, pG, 1, {pG}, 0},
    {"sqrt", In::kSqrt, pG, 1, {pG}, 0},
    {"inversesqrt", In::kInvSqrt, pG, 1, {pG}, 0},
    {"abs", In::kAbs, pG, 1, {pG}, 0},
    {"sign", In::kSign, pG, 1, {pG}, 0},
    {"floor", In::kFloor, pG, 1, {pG}, 0},
    {"ceil", In::kCeil, pG, 1, {pG}, 0},
    {"fract", In::kFract, pG, 1, {pG}, 0},
    {"mod", In::kMod, pG, 2, {pG, pG}, 0},
    {"mod", In::kMod, pG, 2, {pG, pF}, 0},
    {"min", In::kMin, pG, 2, {pG, pG}, 0},
    {"min", In::kMin, pG, 2, {pG, pF}, 0},
    {"max", In::kMax, pG, 2, {pG, pG}, 0},
    {"max", In::kMax, pG, 2, {pG, pF}, 0},
    {"clamp", In::kClamp, pG, 3, {pG, pG, pG}, 0},
    {"clamp", In::kClamp, pG, 3, {pG, pF, pF}, 0},
    {"mix", In::kMix, pG, 3, {pG, pG, pG}, 0},
    {"mix", In::kMix, pG, 3, {pG, pG, pF}, 0},
    {"step", In::kStep, pG, 2, {pG, pG}, 0},
    {"step", In::kStep, pG, 2, {pF, pG}, 0},
    {"smoothstep", In::kSmoothstep, pG, 3, {pG, pG, pG}, 0},
    {"smoothstep", In::kSmoothstep, pG, 3, {pF, pF, pG}, 0},
    {"length", In::kLength, pF, 1, {pG}, 0},
    {"distance", In::kDistance, pF, 2, {pG, pG}, 0},
    {"dot", In::kDot, pF, 2, {pG, pG}, 0},
    {"cross", In::kCross, pV3, 2, {pV3, pV3}, 0},
    {"normalize", In::kNormalize, pG, 1, {pG}, 0},
    {"ftransform", In::kFtransform, pV4, 0, {}, fVert | fDesk},
    {"faceforward", In::kFaceforward, pG, 3, {pG, pG, pG}, 0},
    {"reflect", In::kReflect, pG, 2, {pG, pG}, 0},
    {"refract", In::kRefract, pG, 3, {pG, pG, pF}, 0},
    {"matrixCompMult", In::kMatrixCompMult, pM, 2, {pM, pM}, 0},
    {"outerProduct", In::kOuterProduct, pM, 2, {pMR, pMC}, fDesk | f120},
    {"transpose", In::kTranspose, pMT, 1, {pM}, fDesk | f120},
    {"lessThan", In::kLessThan, pBN, 2, {pVN, pVN}, 0},
    {"lessThan", In::kLessThan, pBN, 2, {pIN, pIN}, 0},
    {"lessThanEqual", In::kLessThanEqual, pBN, 2, {pVN, pVN}, 0},
    {"lessThanEqual", In::kLessThanEqual, pBN, 2, {pIN, pIN}, 0},
    {"greaterThan", In::kGreaterThan, pBN, 2, {pVN, pVN}, 0},
    {"greaterThan", In::kGreaterThan, pBN, 2, {pIN, pIN}, 0},
    {"greaterThanEqual", In::kGreaterThanEqual, pBN, 2, {pVN, pVN}, 0},
    {"greaterThanEqual", In::kGreaterThanEqual, pBN, 2, {pIN, pIN}, 0},
    {"equal", In::kEqual, pBN, 2, {pVN, pVN}, 0},
    {"equal", In::kEqual, pBN, 2, {pIN, pIN}, 0},
    {"equal", In::kEqual, pBN, 2, {pBN, pBN}, 0},
    {"notEqual", In::kNotEqual, pBN, 2, {pVN, pVN}, 0},
    {"notEqual", In::kNotEqual, pBN, 2, {pIN, pIN}, 0},
    {"notEqual", In::kNotEqual, pBN, 2, {pBN, pBN}, 0},
    {"any", In::kAny, pB, 1, {pBN}, 0},
    {"all", In::kAll, pB, 1, {pBN}, 0},
    {"not", In::kNot, pBN, 1, {pBN}, 0},
    {"texture1D", In::kTex, pV4, 2, {pS1, pF}, fDesk},
    {"texture1D", In::kTexBias, pV4, 3, {pS1, pF, pF}, fDesk | fFrag},
    {"texture1DProj", In::kTexProj, pV4, 2, {pS1, pV2}, fDesk},
    {"texture1DProj", In::kTexProj, pV4, 2, {pS1, pV4}, fDesk},
    {"texture1DProj", In::kTexProjBias, pV4, 3, {pS1, pV2, pF}, fDesk | fFrag},
    {"texture1DProj", In::kTexProjBias, pV4, 3, {pS1, pV4, pF}, fDesk | fFrag},
    {"texture1DLod", In::kTexLod, pV4, 3, {pS1, pF, pF}, fDesk | fVert},
    {"texture1DProjLod", In::kTexProjLod, pV4, 3, {pS1, pV2, pF}, fDesk | fVert},
    {"texture1DProjLod", In::kTexProjLod, pV4, 3, {pS1, pV4, pF}, fDesk | fVert},
    {"texture2D", In::kTex, pV4, 2, {pS2, pV2}, 0},
    {"texture2D", In::kTexBias, pV4, 3, {pS2, pV2, pF}, fFrag},
    {"texture2DProj", In::kTexProj, pV4, 2, {pS2, pV3}, 0},
    {"texture2DProj", In::kTexProj, pV4, 2, {pS2, pV4}, 0},
    {"texture2DProj", In::kTexProjBias, pV4, 3, {pS2, pV3, pF}, fFrag},
    {"texture2DProj", In::kTexProjBias, pV4, 3, {pS2, pV4, pF}, fFrag},
    {"texture2DLod", In::kTexLod, pV4, 3, {pS2, pV2, pF}, fVert},
    {"texture2DProjLod", In::kTexProjLod, pV4, 3, {pS2, pV3, pF}, fVert},
    {"texture2DProjLod", In::kTexProjLod, pV4, 3, {pS2, pV4, pF}, fVert},
    {"texture3D", In::kTex, pV4, 2, {pS3, pV3}, fDesk},
    {"texture3D", In::kTexBias, pV4, 3, {pS3, pV3, pF}, fDesk | fFrag},
    {"texture3DProj", In::kTexProj, pV4, 2, {pS3, pV4}, fDesk},
    {"texture3DProj", In::kTexProjBias, pV4, 3, {pS3, pV4, pF}, fDesk | fFrag},
    {"texture3DLod", In::kTexLod, pV4, 3, {pS3, pV3, pF}, fDesk | fVert},
    {"texture3DProjLod", In::kTexProjLod, pV4, 3, {pS3, pV4, pF}, fDesk | fVert},
    {"textureCube", In::kTex, pV4, 2, {pSC, pV3}, 0},
    {"textureCube", In::kTexBias, pV4, 3, {pSC, pV3, pF}, fFrag},
    {"textureCubeLod", In::kTexLod, pV4, 3, {pSC, pV3, pF}, fVert},
    {"shadow1D", In::kTex, pV4, 2, {pS1S, pV3}, fDesk},
    {"shadow1D", In::kTexBias, pV4, 3, {pS1S, pV3, pF}, fDesk | fFrag},
    {"shadow2D", In::kTex, pV4, 2, {pS2S, pV3}, fDesk},
    {"shadow2D", In::kTexBias, pV4, 3, {pS2S, pV3, pF}, fDesk | fFrag},
    {"shadow1DProj", In::kTexProj, pV4, 2, {pS1S, pV4}, fDesk},
    {"shadow1DProj", In::kTexProjBias, pV4, 3, {pS1S, pV4, pF}, fDesk | fFrag},
    {"shadow2DProj", In::kTexProj, pV4, 2, {pS2S, pV4}, fDesk},
    {"shadow2DProj", In::kTexProjBias, pV4, 3, {pS2S, pV4, pF}, fDesk | fFrag},
    {"shadow1DLod", In::kTexLod, pV4, 3, {pS1S, pV3, pF}, fDesk | fVert},
    {"shadow2DLod", In::kTexLod, pV4, 3, {pS2S, pV3, pF}, fDesk | fVert},
    {"shadow1DProjLod", In::kTexProjLod, pV4, 3, {pS1S, pV4, pF}, fDesk | fVert},
    {"shadow2DProjLod", In::kTexProjLod, pV4, 3, {pS2S, pV4, pF}, fDesk | fVert},
    {"texture2DRect", In::kTex, pV4, 2, {pS2R, pV2}, fDesk},
    {"texture2DRectProj", In::kTexProj, pV4, 2, {pS2R, pV3}, fDesk},
    {"texture2DRectProj", In::kTexProj, pV4, 2, {pS2R, pV4}, fDesk},
    {"dFdx", In::kDFdx, pG, 1, {pG}, fFrag | fDeriv},
    {"dFdy", In::kDFdy, pG, 1, {pG}, fFrag | fDeriv},
    {"fwidth", In::kFwidth, pG, 1, {pG}, fFrag | fDeriv},
    {"noise1", In::kNoise1, pF, 1, {pG}, fDesk},
    {"noise2", In::kNoise2, pV2, 1, {pG}, fDesk},
    {"noise3", In::kNoise3, pV3, 1, {pG}, fDesk},
    {"noise4", In::kNoise4, pV4, 1, {pG}, fDesk},
};

bool uses_n(P p) { return p == pG || p == pVN || p == pIN || p == pBN; }
bool uses_m(P p) { return p == pM || p == pMT || p == pMR || p == pMC; }

Type concrete(P p, uint8_t n, uint8_t c, uint8_t r) {
    switch (p) {
    case pVoid: return mk(Base::kVoid);
    case pF: return mk(Base::kFloat);
    case pB: return mk(Base::kBool);
    case pV2: return mk(Base::kFloat, 2);
    case pV3: return mk(Base::kFloat, 3);
    case pV4: return mk(Base::kFloat, 4);
    case pG: case pVN: return mk(Base::kFloat, n);
    case pIN: return mk(Base::kInt, n);
    case pBN: return mk(Base::kBool, n);
    case pM: return mk(Base::kFloat, r, c);
    case pMT: return mk(Base::kFloat, c, r);
    case pMR: return mk(Base::kFloat, r);
    case pMC: return mk(Base::kFloat, c);
    case pS1: return mk_samp(Samp::k1D);
    case pS2: return mk_samp(Samp::k2D);
    case pS3: return mk_samp(Samp::k3D);
    case pSC: return mk_samp(Samp::kCube);
    case pS1S: return mk_samp(Samp::k1DShadow);
    case pS2S: return mk_samp(Samp::k2DShadow);
    case pS2R: return mk_samp(Samp::k2DRect);
    }
    return mk(Base::kVoid);
}

const char* unavailable(const Shader& sh, const Fn& f, const uint32_t* exts) {
    if ((f.flags & fDesk) && sh.es) return "is not available in GLSL ES";
    if ((f.flags & f120) && (sh.es || sh.version < 120)) return "requires GLSL 1.20";
    if ((f.flags & fFrag) && sh.stage != Stage::kFragment) return "is only available in fragment shaders";
    if ((f.flags & fVert) && sh.stage != Stage::kVertex) return "is only available in vertex shaders";
    if ((f.flags & fDeriv) && sh.es && !exts[kExtDerivatives]) return "requires GL_OES_standard_derivatives";
    return nullptr;
}

bool conv_ok(const Type& from, const Type& to) {
    return from.base == Base::kInt && to.base == Base::kFloat && !from.arr() && from.cols == 1 && to.cols == 1 &&
           from.rows == to.rows;
}

// Built-in variable semantics
struct BiVar {
    const char* name;
    Bi bi;
    uint8_t stage; // 1 VS, 2 FS
    uint8_t loc;
    bool ro;
};
constexpr BiVar kBiVars[] = {
    {"gl_Position", Bi::kPosition, 1, 0, false},
    {"gl_PointSize", Bi::kPointSize, 1, 0, false},
    {"gl_ClipVertex", Bi::kClipVertex, 1, 0, false},
    {"gl_FrontColor", Bi::kFrontColor, 1, 0, false},
    {"gl_BackColor", Bi::kBackColor, 1, 0, false},
    {"gl_FrontSecondaryColor", Bi::kFrontSecondaryColor, 1, 0, false},
    {"gl_BackSecondaryColor", Bi::kBackSecondaryColor, 1, 0, false},
    {"gl_TexCoord", Bi::kTexCoord, 3, 0, false},
    {"gl_FogFragCoord", Bi::kFogFragCoord, 3, 0, false},
    {"gl_Vertex", Bi::kAttrib, 1, 0, true},
    {"gl_Normal", Bi::kAttrib, 1, 2, true},
    {"gl_Color", Bi::kAttrib, 1, 3, true},
    {"gl_SecondaryColor", Bi::kAttrib, 1, 4, true},
    {"gl_FogCoord", Bi::kAttrib, 1, 5, true},
    {"gl_MultiTexCoord0", Bi::kAttrib, 1, 8, true},
    {"gl_MultiTexCoord1", Bi::kAttrib, 1, 9, true},
    {"gl_MultiTexCoord2", Bi::kAttrib, 1, 10, true},
    {"gl_MultiTexCoord3", Bi::kAttrib, 1, 11, true},
    {"gl_MultiTexCoord4", Bi::kAttrib, 1, 12, true},
    {"gl_MultiTexCoord5", Bi::kAttrib, 1, 13, true},
    {"gl_MultiTexCoord6", Bi::kAttrib, 1, 14, true},
    {"gl_MultiTexCoord7", Bi::kAttrib, 1, 15, true},
    {"gl_FragCoord", Bi::kFragCoord, 2, 0, true},
    {"gl_FrontFacing", Bi::kFrontFacing, 2, 0, true},
    {"gl_PointCoord", Bi::kPointCoord, 2, 0, true},
    {"gl_FragColor", Bi::kFragColor, 2, 0, false},
    {"gl_FragData", Bi::kFragData, 2, 0, false},
    {"gl_FragDepth", Bi::kFragDepth, 2, 0, false},
    {"gl_Color", Bi::kColor, 2, 0, true},
    {"gl_SecondaryColor", Bi::kSecondaryColor, 2, 0, true},
};

void line(Str& s, const char* a, uint32_t v) { s << a << v << ";\n"; }

} // namespace

int resolve_builtin(const Shader& sh, const char* name, const Type* args, uint32_t n, bool allow_conv,
                    const uint32_t* exts, BuiltinMatch& out, const char** msg) {
    bool named = false;
    const char* why = nullptr;
    for (int pass = 0; pass < 2; ++pass) {
        if (pass && !allow_conv) break;
        int matches = 0;
        for (const Fn& f : kFns) {
            if (!str_eq(f.name, name)) continue;
            named = true;
            if (f.np != n) continue;
            bool gn = uses_n(f.ret), gm = uses_m(f.ret), g1 = f.ret == pG;
            for (uint8_t i = 0; i < f.np; ++i) gn |= uses_n(f.p[i]), gm |= uses_m(f.p[i]), g1 |= f.p[i] == pG;
            for (uint8_t nn = gn ? (g1 ? 1 : 2) : 1; nn <= (gn ? 4 : 1); ++nn)
                for (uint8_t c = gm ? 2 : 1; c <= (gm ? 4 : 1); ++c)
                    for (uint8_t r = gm ? 2 : 1; r <= (gm ? 4 : 1); ++r) {
                        uint8_t mask = 0;
                        bool ok = true;
                        for (uint8_t i = 0; i < f.np && ok; ++i) {
                            const Type pt = concrete(f.p[i], nn, c, r);
                            if (pt == args[i]) continue;
                            if (pass && conv_ok(args[i], pt)) mask |= static_cast<uint8_t>(1u << i);
                            else ok = false;
                        }
                        if (!ok) continue;
                        if (const char* u = unavailable(sh, f, exts)) {
                            why = u;
                            continue;
                        }
                        if (matches) {
                            // The same concrete signature from another pattern (e.g. mod(g, f) with N = 1)
                            bool same = out.in == f.in;
                            for (uint8_t i = 0; i < f.np && same; ++i) same = out.params[i] == concrete(f.p[i], nn, c, r);
                            if (!same) ++matches;
                            continue;
                        }
                        ++matches;
                        out.in = f.in, out.ret = concrete(f.ret, nn, c, r), out.n = f.np, out.conv_mask = mask;
                        for (uint8_t i = 0; i < f.np; ++i) out.params[i] = concrete(f.p[i], nn, c, r);
                    }
        }
        if (matches == 1) return 1;
        if (matches > 1) return -2;
    }
    if (why) {
        *msg = why;
        return -3;
    }
    return named ? -1 : 0;
}

bool is_builtin_fn(const char* name) {
    for (const Fn& f : kFns)
        if (str_eq(f.name, name)) return true;
    return false;
}

bool intrin_const_foldable(In in) {
    switch (in) {
    case In::kTex: case In::kTexBias: case In::kTexLod: case In::kTexProj: case In::kTexProjBias:
    case In::kTexProjLod: case In::kDFdx: case In::kDFdy: case In::kFwidth: case In::kFtransform:
    case In::kNoise1: case In::kNoise2: case In::kNoise3: case In::kNoise4:
        return false;
    default: return true;
    }
}

Bi builtin_var(const Shader& sh, const char* name, uint32_t& loc, bool& readonly) {
    const uint8_t st = sh.stage == Stage::kVertex ? 1 : 2;
    for (const BiVar& v : kBiVars)
        if ((v.stage & st) && str_eq(v.name, name)) {
            loc = v.loc, readonly = v.ro;
            return v.bi;
        }
    loc = kNone, readonly = false;
    return Bi::kState;
}

void prelude_text(const Shader& sh, Str& s) {
    const Options& o = sh.opt;
    const bool vs = sh.stage == Stage::kVertex;
    if (sh.es) {
        line(s, "const mediump int gl_MaxVertexAttribs = ", o.max_vertex_attribs);
        line(s, "const mediump int gl_MaxVertexUniformVectors = ", o.max_uniform_vec4s);
        line(s, "const mediump int gl_MaxVaryingVectors = ", o.max_varying_vec4s);
        line(s, "const mediump int gl_MaxVertexTextureImageUnits = ", o.max_vertex_texture_units);
        line(s, "const mediump int gl_MaxCombinedTextureImageUnits = ", o.max_combined_texture_units);
        line(s, "const mediump int gl_MaxTextureImageUnits = ", o.max_texture_image_units);
        line(s, "const mediump int gl_MaxFragmentUniformVectors = ", o.max_uniform_vec4s);
        line(s, "const mediump int gl_MaxDrawBuffers = ", o.max_draw_buffers);
        s << "struct gl_DepthRangeParameters { highp float near; highp float far; highp float diff; };\n"
             "uniform gl_DepthRangeParameters gl_DepthRange;\n";
        if (vs) s << "highp vec4 gl_Position;\nmediump float gl_PointSize;\n";
        else
            s << "mediump vec4 gl_FragCoord;\nbool gl_FrontFacing;\nmediump vec4 gl_FragColor;\n"
                 "mediump vec4 gl_FragData[gl_MaxDrawBuffers];\nmediump vec2 gl_PointCoord;\n";
        return;
    }
    line(s, "const int gl_MaxLights = ", o.max_lights);
    line(s, "const int gl_MaxClipPlanes = ", o.max_clip_planes);
    line(s, "const int gl_MaxTextureUnits = ", o.max_texture_units);
    line(s, "const int gl_MaxTextureCoords = ", o.max_texture_coords);
    line(s, "const int gl_MaxVertexAttribs = ", o.max_vertex_attribs);
    line(s, "const int gl_MaxVertexUniformComponents = ", o.max_uniform_vec4s * 4);
    line(s, "const int gl_MaxVaryingFloats = ", o.max_varying_vec4s * 4);
    line(s, "const int gl_MaxVertexTextureImageUnits = ", o.max_vertex_texture_units);
    line(s, "const int gl_MaxCombinedTextureImageUnits = ", o.max_combined_texture_units);
    line(s, "const int gl_MaxTextureImageUnits = ", o.max_texture_image_units);
    line(s, "const int gl_MaxFragmentUniformComponents = ", o.max_uniform_vec4s * 4);
    line(s, "const int gl_MaxDrawBuffers = ", o.max_draw_buffers);
    constexpr const char* kMats[] = {"ModelView", "Projection", "ModelViewProjection"};
    constexpr const char* kVariants[] = {"", "Inverse", "Transpose", "InverseTranspose"};
    for (const char* v : kVariants) {
        for (const char* m : kMats) s << "uniform mat4 gl_" << m << "Matrix" << v << ";\n";
        s << "uniform mat4 gl_TextureMatrix" << v << "[gl_MaxTextureCoords];\n";
    }
    s << "uniform mat3 gl_NormalMatrix;\nuniform float gl_NormalScale;\n"
         "struct gl_DepthRangeParameters { float near; float far; float diff; };\n"
         "uniform gl_DepthRangeParameters gl_DepthRange;\n"
         "uniform vec4 gl_ClipPlane[gl_MaxClipPlanes];\n"
         "struct gl_PointParameters { float size; float sizeMin; float sizeMax; float fadeThresholdSize;\n"
         "  float distanceConstantAttenuation; float distanceLinearAttenuation; float distanceQuadraticAttenuation; };\n"
         "uniform gl_PointParameters gl_Point;\n"
         "struct gl_MaterialParameters { vec4 emission; vec4 ambient; vec4 diffuse; vec4 specular; float shininess; };\n"
         "uniform gl_MaterialParameters gl_FrontMaterial;\nuniform gl_MaterialParameters gl_BackMaterial;\n"
         "struct gl_LightSourceParameters { vec4 ambient; vec4 diffuse; vec4 specular; vec4 position;\n"
         "  vec4 halfVector; vec3 spotDirection; float spotExponent; float spotCutoff; float spotCosCutoff;\n"
         "  float constantAttenuation; float linearAttenuation; float quadraticAttenuation; };\n"
         "uniform gl_LightSourceParameters gl_LightSource[gl_MaxLights];\n"
         "struct gl_LightModelParameters { vec4 ambient; };\n"
         "uniform gl_LightModelParameters gl_LightModel;\n"
         "struct gl_LightModelProducts { vec4 sceneColor; };\n"
         "uniform gl_LightModelProducts gl_FrontLightModelProduct;\n"
         "uniform gl_LightModelProducts gl_BackLightModelProduct;\n"
         "struct gl_LightProducts { vec4 ambient; vec4 diffuse; vec4 specular; };\n"
         "uniform gl_LightProducts gl_FrontLightProduct[gl_MaxLights];\n"
         "uniform gl_LightProducts gl_BackLightProduct[gl_MaxLights];\n"
         "uniform vec4 gl_TextureEnvColor[gl_MaxTextureUnits];\n";
    constexpr const char* kPlanes[] = {"Eye", "Object"};
    constexpr const char* kCoords[] = {"S", "T", "R", "Q"};
    for (const char* pl : kPlanes)
        for (const char* c : kCoords) s << "uniform vec4 gl_" << pl << "Plane" << c << "[gl_MaxTextureCoords];\n";
    s << "struct gl_FogParameters { vec4 color; float density; float start; float end; float scale; };\n"
         "uniform gl_FogParameters gl_Fog;\n";
    if (vs) {
        s << "attribute vec4 gl_Vertex;\nattribute vec3 gl_Normal;\nattribute vec4 gl_Color;\n"
             "attribute vec4 gl_SecondaryColor;\nattribute float gl_FogCoord;\n";
        for (uint32_t i = 0; i < 8; ++i) s << "attribute vec4 gl_MultiTexCoord" << i << ";\n";
        s << "vec4 gl_Position;\nfloat gl_PointSize;\nvec4 gl_ClipVertex;\n"
             "varying vec4 gl_FrontColor;\nvarying vec4 gl_BackColor;\nvarying vec4 gl_FrontSecondaryColor;\n"
             "varying vec4 gl_BackSecondaryColor;\nvarying vec4 gl_TexCoord[];\nvarying float gl_FogFragCoord;\n";
    } else {
        s << "vec4 gl_FragCoord;\nbool gl_FrontFacing;\nvec4 gl_FragColor;\nvec4 gl_FragData[gl_MaxDrawBuffers];\n"
             "float gl_FragDepth;\nvec2 gl_PointCoord;\nvarying vec4 gl_Color;\nvarying vec4 gl_SecondaryColor;\n"
             "varying vec4 gl_TexCoord[];\nvarying float gl_FogFragCoord;\n";
    }
}

} // namespace gpu::shader::glsl
