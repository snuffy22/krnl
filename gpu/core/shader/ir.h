// Vendor-neutral GPU shader IR: vec4 registers, typed ops, structured control flow
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/vec.h"
#include <stddef.h>
#include <stdint.h>

// Registers hold four 32-bit lanes; each op defines how it interprets them (f32, i32, u32).
// Booleans are 0 / 0xffffffff. All ops are component-wise under the destination write mask
// except DP2/DP3/DP4 (replicated), the texture ops and the control flow ops.
// Control flow is structured: IF/ELSE/ENDIF, LOOP/ENDLOOP with BREAK/CONT, KILL, RET.
namespace gpu::shader {

enum class Stage : uint8_t { kVertex = 0, kFragment = 1 };

enum class File : uint8_t {
    kNone = 0,
    kTemp,   // r[index]
    kInput,  // in[index] = Module::inputs[index]
    kOutput, // out[index] = Module::outputs[index]
    kConst,  // c[buf][index]: vec4 slot of a bound constant buffer
    kImm,    // immediate vec4 Module::imm[index]
};

constexpr uint8_t swz(uint8_t x, uint8_t y, uint8_t z, uint8_t w) {
    return static_cast<uint8_t>(x | y << 2 | z << 4 | w << 6);
}
constexpr uint8_t swz_rep(uint8_t c) { return swz(c, c, c, c); }
constexpr uint8_t swz_comp(uint8_t s, uint8_t c) { return (s >> (2 * c)) & 3; }
constexpr uint8_t kSwzId = swz(0, 1, 2, 3);
constexpr uint8_t kMaskAll = 0xf;
constexpr uint32_t kNoRel = 0xffffffffu;

// Source operand. neg/abs apply to float ops only (abs first). rel adds the i32 in
// r[rel].rel_comp to index (kTemp inside a declared array, or kConst).
struct Src {
    File file = File::kNone;
    uint8_t swizzle = kSwzId;
    bool neg = false, abs = false;
    uint16_t buf = 0;
    uint8_t rel_comp = 0;
    uint32_t index = 0;
    uint32_t rel = kNoRel;
};

struct Dst {
    File file = File::kNone;
    uint8_t mask = kMaskAll;
    bool sat = false; // clamp float result to [0, 1]
    uint8_t rel_comp = 0;
    uint32_t index = 0;
    uint32_t rel = kNoRel;
};

#define GPU_SHADER_OPS(X)                                                                                              \
    /* name, sources, class */                                                                                         \
    X(Nop, 0, kCtl) X(Mov, 1, kAny) X(Sel, 3, kAny) /* dst = s0 != 0 ? s1 : s2 */                                      \
    X(Add, 2, kF) X(Mul, 2, kF) X(Mad, 3, kF) X(Div, 2, kF) X(Dp2, 2, kF) X(Dp3, 2, kF) X(Dp4, 2, kF)                  \
    X(Min, 2, kF) X(Max, 2, kF) X(Rcp, 1, kF) X(Rsq, 1, kF) X(Sqrt, 1, kF) X(Exp2, 1, kF) X(Log2, 1, kF)               \
    X(Pow, 2, kF) X(Sin, 1, kF) X(Cos, 1, kF) X(Floor, 1, kF) X(Ceil, 1, kF) X(Fract, 1, kF) X(Trunc, 1, kF)           \
    X(Round, 1, kF) /* half to even */ X(Sign, 1, kF) X(Ddx, 1, kF) X(Ddy, 1, kF)                                      \
    X(Slt, 2, kF) X(Sle, 2, kF) X(Seq, 2, kF) X(Sne, 2, kF) X(Sge, 2, kF) X(Sgt, 2, kF) /* -> bool */                  \
    X(IAdd, 2, kI) X(ISub, 2, kI) X(IMul, 2, kI) X(INeg, 1, kI) X(IAbs, 1, kI) X(IMin, 2, kI) X(IMax, 2, kI)           \
    X(UMin, 2, kI) X(UMax, 2, kI) X(IDiv, 2, kI) X(UDiv, 2, kI) X(IMod, 2, kI) X(UMod, 2, kI) /* x/0 = 0 */             \
    X(Shl, 2, kI) X(IShr, 2, kI) X(UShr, 2, kI) /* shift count & 31 */                                                 \
    X(And, 2, kI) X(Or, 2, kI) X(Xor, 2, kI) X(Not, 1, kI)                                                             \
    X(ILt, 2, kI) X(IGe, 2, kI) X(IEq, 2, kI) X(INe, 2, kI) X(ULt, 2, kI) X(UGe, 2, kI) /* -> bool */                  \
    X(I2F, 1, kI) X(U2F, 1, kI) X(F2I, 1, kI) X(F2U, 1, kI) /* saturating, NaN -> 0 */                                 \
    X(Tex, 1, kTex) X(Txb, 2, kTex) X(Txl, 2, kTex) X(Txp, 1, kTex) X(Txd, 3, kTex) X(Txf, 2, kTex) X(Txs, 1, kTex)   \
    X(If, 1, kCtl) X(Else, 0, kCtl) X(EndIf, 0, kCtl) X(Loop, 0, kCtl) X(EndLoop, 0, kCtl) X(Break, 0, kCtl)           \
    X(Cont, 0, kCtl) X(Kill, 1, kCtl) /* discard if s0.x != 0, or always when s0 is kNone */ X(Ret, 0, kCtl)

enum class Op : uint8_t {
#define GPU_SHADER_OP_ENUM(n, s, c) k##n,
    GPU_SHADER_OPS(GPU_SHADER_OP_ENUM)
#undef GPU_SHADER_OP_ENUM
        kCount
};

enum class OpClass : uint8_t { kAny, kF, kI, kTex, kCtl };

struct OpInfo {
    const char* name;
    uint8_t srcs;
    OpClass cls;
};
const OpInfo& op_info(Op op);

// Texture ops: s0 = coordinates (shadow reference in the component after the coordinates,
// array layer after the coordinates and before the reference); TXB s1.x = bias; TXL s1.x = lod;
// TXP divides s0 by s0.w; TXD s1 = d/dx, s2 = d/dy; TXF s0 = i32 texel coords, s1.x = i32 lod;
// TXS s0.x = i32 lod, result = i32 (width, height, depth/layers, levels).
enum class TexTarget : uint8_t {
    k1D, k2D, k3D, kCube, k1DArray, k2DArray, kCubeArray, kRect, kShadow1D, kShadow2D, kShadowCube, kShadow2DArray,
};
enum class TexRet : uint8_t { kFloat, kInt, kUint };

struct Inst {
    Op op = Op::kNop;
    uint8_t unit = 0;                      // sampler unit for texture ops
    TexTarget target = TexTarget::k2D;     // texture ops
    Dst dst;
    Src src[3];
};

enum class Sem : uint8_t {
    kGeneric,    // VS input: attribute location; VS output / FS input: user varying index
    kPosition,   // VS output: clip-space position
    kColor,      // VS output / FS input: front color (0 primary, 1 secondary); FS output: render target n
    kBackColor,  // VS output: back-face color for two-sided lighting
    kTexCoord,   // VS output / FS input: fixed-function texture coordinate set n
    kFog,        // VS output / FS input: fog coordinate in .x
    kPointSize,  // VS output: .x
    kClipDist,   // VS output: clip distances 4n..4n+3 (enabled ones selected by pipeline state)
    kFragCoord,  // FS input: window x, y, z, 1/w
    kFrontFace,  // FS input: bool in .x
    kPointCoord, // FS input: point sprite coordinate in .xy
    kDepth,      // FS output: depth in .x
    kVertexId,   // VS input: i32 in .x
    kInstanceId, // VS input: i32 in .x
};

enum class Interp : uint8_t { kSmooth, kFlat, kNoPerspective };

struct Io {
    Sem sem = Sem::kGeneric;
    uint8_t index = 0;
    Interp interp = Interp::kSmooth;
    bool centroid = false;
    uint8_t mask = kMaskAll; // components read (inputs) or written (outputs)
};

struct ConstBuf {
    uint16_t binding = 0; // 0 = default uniform block / push constants
    uint32_t vec4s = 0;   // declared size; constant indices must stay below it
};

struct Sampler {
    uint8_t unit = 0;
    TexTarget target = TexTarget::k2D;
    TexRet ret = TexRet::kFloat;
};

// Temps [first, first + len) addressed with a relative index; out-of-range access reads 0 / is dropped.
struct TempArray {
    uint32_t first = 0, len = 0;
};

struct Module {
    Stage stage = Stage::kVertex;
    bool early_depth = false; // FS without discard / depth write may run depth test first
    bool color0_all = false;  // FS kColor 0 is written to every bound render target (gl_FragColor)
    uint32_t temps = 0;
    Vec<Io> inputs, outputs;
    Vec<ConstBuf> cbufs;
    Vec<Sampler> samplers;
    Vec<TempArray> arrays;
    Vec<uint32_t> imm; // 4 lanes per immediate vec4
    Vec<Inst> code;

    // Builder helpers; on allocation failure Module::failed() is set.
    uint32_t temp(uint32_t n = 1) {
        const uint32_t t = temps;
        temps += n;
        return t;
    }
    uint32_t input(Sem sem, uint8_t index = 0, Interp in = Interp::kSmooth, uint8_t mask = kMaskAll);
    uint32_t output(Sem sem, uint8_t index = 0, uint8_t mask = kMaskAll);
    uint32_t imm_u(uint32_t x, uint32_t y, uint32_t z, uint32_t w);
    uint32_t imm_f(float x, float y, float z, float w);
    void cbuf(uint16_t binding, uint32_t vec4s);
    void sampler(uint8_t unit, TexTarget target, TexRet ret = TexRet::kFloat);
    void array(uint32_t first, uint32_t len) { arrays.push({first, len}); }
    Inst& emit(Op op, const Dst& d = {}, const Src& a = {}, const Src& b = {}, const Src& c = {});
    bool failed() const;
};

// Operand helpers
inline Src rsrc(uint32_t r, uint8_t s = kSwzId) { return {File::kTemp, s, false, false, 0, 0, r, kNoRel}; }
inline Src isrc(uint32_t i, uint8_t s = kSwzId) { return {File::kInput, s, false, false, 0, 0, i, kNoRel}; }
inline Src csrc(uint16_t buf, uint32_t i, uint8_t s = kSwzId) { return {File::kConst, s, false, false, buf, 0, i, kNoRel}; }
inline Src msrc(uint32_t i, uint8_t s = kSwzId) { return {File::kImm, s, false, false, 0, 0, i, kNoRel}; }
inline Src neg(Src s) { s.neg = !s.neg; return s; }
inline Src abs(Src s) { s.abs = true, s.neg = false; return s; }
inline Src swizzled(Src s, uint8_t sw) {
    s.swizzle = swz(swz_comp(s.swizzle, swz_comp(sw, 0)), swz_comp(s.swizzle, swz_comp(sw, 1)),
                    swz_comp(s.swizzle, swz_comp(sw, 2)), swz_comp(s.swizzle, swz_comp(sw, 3)));
    return s;
}
inline Dst rdst(uint32_t r, uint8_t m = kMaskAll) { return {File::kTemp, m, false, 0, r, kNoRel}; }
inline Dst odst(uint32_t o, uint8_t m = kMaskAll) { return {File::kOutput, m, false, 0, o, kNoRel}; }

// Structural validation (operand files, indices, sizes, control flow nesting, stage rules).
// Required for any module received from an untrusted client before compiling or running it.
bool validate(const Module& m, const char** err = nullptr);

// Native-endian wire format for the same-host client/server IPC; deserialize() validates.
bool serialize(const Module& m, Vec<uint8_t>& out);
bool deserialize(const uint8_t* p, size_t n, Module& m, const char** err = nullptr);

// Human-readable listing for debugging; returns bytes written excluding NUL (truncates).
size_t dump(const Module& m, char* out, size_t cap);

} // namespace gpu::shader
