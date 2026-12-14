// GLSL compiler internals: types, AST, symbols, diagnostics and shared helpers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/shader/glsl.h"

namespace gpu::shader::glsl {

constexpr uint32_t kNone = 0xffffffffu;

enum class Base : uint8_t { kError, kVoid, kBool, kInt, kFloat, kSampler, kStruct };
enum class Samp : uint8_t { k1D, k2D, k3D, kCube, k1DShadow, k2DShadow, k2DRect };

struct Type {
    Base base = Base::kVoid;
    uint8_t rows = 1, cols = 1; // vector size or matrix rows; matrix columns
    Samp samp = Samp::k2D;
    uint32_t strct = 0;
    int32_t array = 0; // 0 none, > 0 size, -1 unsized

    bool operator==(const Type&) const = default;
    bool err() const { return base == Base::kError; }
    bool arr() const { return array != 0; }
    bool basic() const { return base == Base::kBool || base == Base::kInt || base == Base::kFloat; }
    bool scalar() const { return !array && basic() && rows == 1 && cols == 1; }
    bool vector() const { return !array && basic() && rows > 1 && cols == 1; }
    bool matrix() const { return !array && cols > 1; }
    bool numeric() const { return base == Base::kInt || base == Base::kFloat; }
    Type elem() const {
        Type t = *this;
        t.array = 0;
        return t;
    }
    Type col() const {
        Type t = *this;
        t.cols = 1;
        return t;
    }
    Type with(Base b) const {
        Type t = *this;
        t.base = b;
        return t;
    }
};

inline Type mk(Base b, uint8_t rows = 1, uint8_t cols = 1) {
    Type t;
    t.base = b, t.rows = rows, t.cols = cols;
    return t;
}
inline Type mk_samp(Samp s) {
    Type t = mk(Base::kSampler);
    t.samp = s;
    return t;
}
inline Type mk_struct(uint32_t s) {
    Type t = mk(Base::kStruct);
    t.strct = s;
    return t;
}
inline Type err_type() { return mk(Base::kError); }

enum class Qual : uint8_t { kNone, kConst, kAttribute, kUniform, kVarying, kIn, kOut, kInout };

// Built-in variables with special IR semantics
enum class Bi : uint8_t {
    kNone, kState, // kState: built-in uniform or constant without special handling
    kPosition, kPointSize, kClipVertex, kFrontColor, kBackColor, kFrontSecondaryColor, kBackSecondaryColor,
    kTexCoord, kFogFragCoord, kFragCoord, kFrontFacing, kPointCoord, kFragColor, kFragData, kFragDepth,
    kColor, kSecondaryColor, // FS inputs
    kAttrib,                 // VS built-in attribute; location in Symbol::loc
};

namespace detail {

struct Member {
    uint32_t name;
    Type type;
};

struct Struct {
    uint32_t name;
    uint32_t first, count; // into Shader::members
};

// Symbol flags
constexpr uint16_t kSymInvariant = 1, kSymCentroid = 2, kSymWritten = 4, kSymGlobal = 8, kSymBuiltin = 16,
                   kSymParam = 32, kSymReadOnly = 64, kSymDynIndex = 128, kSymUsed = 256;

struct Symbol {
    uint32_t name;
    Type type;
    Qual qual = Qual::kNone;
    Bi bi = Bi::kNone;
    uint16_t flags = 0;
    uint32_t value = kNone; // const pool offset: const value or uniform initializer
    int32_t max_index = -1; // highest constant array index used
    uint32_t loc = kNone;   // built-in attribute location
    uint32_t line = 0;
};

enum class NK : uint8_t {
    // expressions
    kConst, kVar, kIndex, kSwizzle, kField, kUnary, kBinary, kAssign, kCond, kComma, kAnd, kOr, kCall, kIntrin, kCtor,
    // statements
    kBlock, kDecl, kExpr, kIf, kFor, kDo, kBreak, kCont, kReturn, kDiscard,
};

enum Uop : uint8_t { kNeg, kNot, kPreInc, kPreDec, kPostInc, kPostDec };
enum Bop : uint8_t { kAssignOp, kAdd, kSub, kMul, kDiv, kLt, kGt, kLe, kGe, kEq, kNe, kXor };

// kConst: a = const offset. kVar: a = symbol. kIndex: a base, b index. kSwizzle: a base, b packed swizzle, op count.
// kField: a base, b member. kUnary: op, a. kBinary/kAssign: op, a, b. kCond: a ? b : c. kComma/kAnd/kOr: a, b.
// kCall: a function, b list, c count. kIntrin: op intrinsic, b list, c count. kCtor: b list, c count.
// kBlock: b list, c count. kDecl: a symbol, b initializer. kExpr: a. kIf: a cond, b then, c else.
// kFor: a init, b cond, c step, d body. kDo: a body, b cond. kReturn: a value.
struct Node {
    NK kind;
    uint8_t op = 0;
    uint16_t col = 0;
    Type type;
    uint32_t a = kNone, b = kNone, c = kNone, d = kNone;
    uint32_t line = 0;
};

constexpr uint8_t kFnDefined = 1, kFnWritesGlobals = 2, kFnUsed = 4;

struct Function {
    uint32_t name;
    Type ret;
    uint32_t params, nparams; // symbol ids in Shader::lists
    uint32_t body = kNone;
    uint32_t line = 0;
    uint8_t flags = 0;
};

struct Edge {
    uint32_t from, to;
};

} // namespace detail

using namespace detail;

// Small string builder for diagnostics and names
struct Str {
    Vec<char> v;
    Str& operator<<(const char* s) {
        while (s && *s) v.push(*s++);
        return *this;
    }
    Str& operator<<(char c) {
        v.push(c);
        return *this;
    }
    Str& operator<<(uint32_t n);
    Str& operator<<(int32_t n);
    Str& put(const char* s, size_t n) {
        v.append(s, n);
        return *this;
    }
    const char* c_str() {
        v.push(0);
        v.pop();
        return v.data() ? v.data() : "";
    }
};

// Log line "FILE:LINE(COL): error: msg"
void diag(Vec<char>& log, bool error, uint32_t file, uint32_t line, uint32_t col, const char* msg);
void log_str(Vec<char>& log, const char* s);

// Type helpers
void type_str(const Shader& sh, const Type& t, Str& out);
uint32_t slots(const Shader& sh, const Type& t);    // vec4 slots (samplers take none)
uint32_t samplers(const Shader& sh, const Type& t); // sampler leaves
uint32_t comps(const Shader& sh, const Type& t);    // flattened scalar components
bool has_sampler(const Shader& sh, const Type& t);
bool same_struct_types(const Shader& a, const Type& ta, const Shader& b, const Type& tb);
const Member& member(const Shader& sh, const Type& t, uint32_t i);

// Per-slot description of a type (in slot order)
struct SlotDesc {
    uint32_t comp; // first flattened component
    uint8_t n;     // components in the slot
    Base base;
};
void slot_list(const Shader& sh, const Type& t, Vec<SlotDesc>& out);

inline float u2f(uint32_t u) {
    float f;
    __builtin_memcpy(&f, &u, 4);
    return f;
}
inline uint32_t f2u(float f) {
    uint32_t u;
    __builtin_memcpy(&u, &f, 4);
    return u;
}

inline bool str_eq(const char* a, const char* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}
inline bool str_eqn(const char* a, size_t n, const char* b) {
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i]) return false;
    return !b[n];
}
inline bool starts_with(const char* s, const char* p) {
    while (*p)
        if (*s++ != *p++) return false;
    return true;
}

// Preprocessor tokens
enum class T : uint8_t {
    kEof, kIdent, kIntLit, kFloatLit, kNewline, kHash, kOther, kEndMacro,
    kLParen, kRParen, kLBracket, kRBracket, kLBrace, kRBrace, kDot, kComma, kColon, kSemi, kQuestion,
    kPlus, kMinus, kStar, kSlash, kPercent, kLt, kGt, kLe, kGe, kEqEq, kNe, kAndAnd, kOrOr, kXorXor,
    kBang, kTilde, kAmp, kPipe, kCaret, kShl, kShr, kInc, kDec,
    kAssign, kAddAssign, kSubAssign, kMulAssign, kDivAssign, kModAssign, kShlAssign, kShrAssign,
    kAndAssign, kOrAssign, kXorAssign,
    // keywords (classified after preprocessing)
    kAttribute, kConst, kUniform, kVarying, kCentroid, kInvariant, kBreak, kContinue, kDo, kFor, kWhile, kIf,
    kElse, kIn, kOut, kInout, kTrue, kFalse, kDiscard, kReturn, kStruct, kVoid, kPrecision, kLowp, kMediump,
    kHighp, kTypeName, kReserved,
};

constexpr uint8_t kTokSpace = 1, kTokBol = 2, kTokPainted = 4;

struct Token {
    T kind = T::kEof;
    uint8_t flags = 0;
    uint16_t file = 0;
    uint32_t line = 0, col = 0;
    uint32_t val = 0; // identifier name, literal bits, macro id, type keyword index
    uint32_t off = 0; // source offset (raw tokens)
};

// Built-in type keywords (T::kTypeName, Token::val indexes kTypeNames)
struct TypeKw {
    const char* name;
    Type type;
    uint8_t avail; // kAv* below
};
constexpr uint8_t kAvDesktop = 1, kAvEs = 2, kAv120 = 4;
extern const TypeKw kTypeKws[];
extern const uint32_t kNumTypeKws;

// Preprocesses src into parser tokens (keywords classified); sets sh.version/es. False on error.
bool preprocess(Shader& sh, const char* src, size_t len, Vec<Token>& out, Vec<uint32_t>& extensions);
// Tokenizes builtin prelude text without directives.
bool tokenize_plain(Shader& sh, const char* src, size_t len, Vec<Token>& out);
uint32_t ext_id(const char* name); // known extension index or kNone
constexpr uint32_t kExtTexRect = 0, kExtDerivatives = 1, kNumExt = 2;

// Built-in functions
enum class In : uint8_t {
    kRadians, kDegrees, kSin, kCos, kTan, kAsin, kAcos, kAtan, kAtan2, kPow, kExp, kLog, kExp2, kLog2, kSqrt,
    kInvSqrt, kAbs, kSign, kFloor, kCeil, kFract, kMod, kMin, kMax, kClamp, kMix, kStep, kSmoothstep, kLength,
    kDistance, kDot, kCross, kNormalize, kFtransform, kFaceforward, kReflect, kRefract, kMatrixCompMult,
    kOuterProduct, kTranspose, kLessThan, kLessThanEqual, kGreaterThan, kGreaterThanEqual, kEqual, kNotEqual,
    kAny, kAll, kNot, kTex, kTexBias, kTexLod, kTexProj, kTexProjBias, kTexProjLod, kDFdx, kDFdy, kFwidth,
    kNoise1, kNoise2, kNoise3, kNoise4,
};

struct BuiltinMatch {
    In in;
    Type ret;
    Type params[4];
    uint32_t n;
    uint8_t conv_mask; // params needing int->float conversion
};

// Resolves a built-in call by name; returns 0 no such function, 1 match, -1 no matching overload,
// -2 ambiguous, -3 not available in this stage/version (msg set).
int resolve_builtin(const Shader& sh, const char* name, const Type* args, uint32_t n, bool allow_conv,
                    const uint32_t* exts, BuiltinMatch& out, const char** msg);
bool is_builtin_fn(const char* name);
bool intrin_const_foldable(In in);
// Builtin declarations parsed before the user source
void prelude_text(const Shader& sh, Str& out);
Bi builtin_var(const Shader& sh, const char* name, uint32_t& loc, bool& readonly);

// Constant folding through lowering into a scratch module and evaluation; replaces node id with kConst.
bool fold_node(Shader& sh, uint32_t id);

// IR evaluation of straight-line ALU code (constant folding); false on unsupported ops.
bool eval_alu(const Inst& in, const uint32_t src[3][4], uint32_t out[4]);
// Freestanding math used by the folder
float fm_sin(float x);
float fm_cos(float x);
float fm_exp2(float x);
float fm_log2(float x);
float fm_pow(float x, float y);
float fm_sqrt(float x);
float fm_floor(float x);

// IR clean-up: constant folding, copy propagation, dead code elimination, temp compaction
void optimize(Module& m);

// Link-time binding of a symbol (per stage)
struct SymLink {
    uint32_t slot = kNone; // uniform vec4 slot, sampler index, attribute location or varying index
    uint32_t samp = kNone; // first sampler index for uniforms containing samplers
    uint32_t size = 0;     // active array size for I/O arrays
};

struct LowerIn {
    const Shader* sh;
    const SymLink* links; // per symbol
    uint32_t cbuf_vec4s;
    const uint8_t* samp_targets; // per sampler index: TexTarget
    uint32_t nsamplers;
    Vec<char>* log;
};

// Lowers main of a linked shader into m (unoptimized); false with log message on failure.
bool lower_shader(const LowerIn& in, Module& m);

// Static use analysis from main: sets kSymUsed / kSymWritten / kSymDynIndex / max_index on a copy.
struct Use {
    uint16_t flags = 0;
    int32_t max_index = -1;
};
void collect_uses(const Shader& sh, Vec<Use>& uses, Vec<uint8_t>& fn_used);

TexTarget samp_target(Samp s);
GlType gl_type(const Type& t);

} // namespace gpu::shader::glsl
