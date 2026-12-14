// GLSL 1.10/1.20 and GLSL ES 1.00 compiler front end and program linker producing shader IR
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/shader/ir.h"

// compile() preprocesses, parses and type checks one shader and keeps the checked AST.
// link() resolves a vertex and a fragment shader into two validated IR modules sharing one
// uniform layout (constant buffer binding 0), and produces the reflection data libGL needs.
//
// Uniform layout: every uniform leaf occupies whole vec4 slots: scalars and vectors use one slot
// (components 0..n-1), matrices one slot per column (rows in components 0..r-1), arrays one slot
// (matrices: one slot per column) per element. Structs are flattened member by member. Booleans
// are any non-zero 32-bit pattern (libGL should store 0 / 1), ints are i32, floats f32.
// Built-in uniform state uses the GLSL names, struct members flattened with GL syntax
// ("gl_LightSource[0].diffuse", "gl_DepthRange.near"); only statically used built-ins are
// allocated, arrays only up to the highest constant index used unless indexed dynamically.
//
// Samplers do not occupy slots: each sampler leaf gets a program-wide sampler index 0..N-1 that is
// the IR texture unit in both stages; libGL maps it to the GL texture unit set with glUniform1i.
//
// Attributes: built-ins alias the conventional NV locations gl_Vertex 0, gl_Normal 2, gl_Color 3,
// gl_SecondaryColor 4, gl_FogCoord 5, gl_MultiTexCoordN 8+N. User attributes use the caller's
// bindings (glBindAttribLocation) or are assigned to the lowest free locations; a matCxR takes C
// consecutive locations. In the IR they are Sem::kGeneric inputs with index = location.
//
// Varyings: user varyings become Sem::kGeneric with linker-assigned indices (VS out == FS in);
// gl_FrontColor/gl_Color kColor 0, gl_FrontSecondaryColor/gl_SecondaryColor kColor 1,
// gl_BackColor kBackColor 0, gl_BackSecondaryColor kBackColor 1, gl_TexCoord[n] kTexCoord n,
// gl_FogFragCoord kFog, gl_PointSize kPointSize, gl_Position kPosition, gl_FragCoord kFragCoord,
// gl_FrontFacing kFrontFace, gl_PointCoord kPointCoord, gl_FragColor / gl_FragData[n] FS output
// kColor 0 / n, gl_FragDepth kDepth. A written gl_ClipVertex becomes clip distances
// dot(gl_ClipVertex, gl_ClipPlane[i]) for i = 0..7 in kClipDist 0 (planes 0-3) and 1 (4-7).
namespace gpu::shader::glsl {

constexpr uint32_t kNoSlot = 0xffffffffu;

struct Options {
    bool es = false; // GLSL ES context: #version defaults to 100 and desktop versions are rejected
    uint32_t max_uniform_vec4s = 4096; // per program, also gl_Max*UniformComponents / 4
    // Built-in constants (gl_Max*)
    uint32_t max_lights = 8, max_clip_planes = 8, max_texture_units = 8, max_texture_coords = 8;
    uint32_t max_vertex_attribs = 16, max_varying_vec4s = 32, max_vertex_texture_units = 16;
    uint32_t max_combined_texture_units = 32, max_texture_image_units = 16, max_draw_buffers = 8;
};

// GL type enums as returned by glGetActiveUniform / glGetActiveAttrib
enum class GlType : uint32_t {
    kNone = 0,
    kInt = 0x1404, kFloat = 0x1406,
    kVec2 = 0x8B50, kVec3 = 0x8B51, kVec4 = 0x8B52, kIVec2 = 0x8B53, kIVec3 = 0x8B54, kIVec4 = 0x8B55,
    kBool = 0x8B56, kBVec2 = 0x8B57, kBVec3 = 0x8B58, kBVec4 = 0x8B59,
    kMat2 = 0x8B5A, kMat3 = 0x8B5B, kMat4 = 0x8B5C,
    kSampler1D = 0x8B5D, kSampler2D = 0x8B5E, kSampler3D = 0x8B5F, kSamplerCube = 0x8B60,
    kSampler1DShadow = 0x8B61, kSampler2DShadow = 0x8B62, kSampler2DRect = 0x8B63,
    kMat2x3 = 0x8B65, kMat2x4 = 0x8B66, kMat3x2 = 0x8B67, kMat3x4 = 0x8B68, kMat4x2 = 0x8B69, kMat4x3 = 0x8B6A,
};

// Interned identifier pool
struct Names {
    Vec<char> pool;
    Vec<uint32_t> off, hash;
    uint32_t intern(const char* s, size_t n); // kNoSlot on allocation failure
    uint32_t find(const char* s, size_t n) const;
    const char* str(uint32_t id) const { return pool.data() + off[id]; }
    size_t count() const { return off.size(); }
};

namespace detail {
struct Struct;
struct Member;
struct Symbol;
struct Node;
struct Function;
struct Edge;
} // namespace detail

// Shader flags
constexpr uint32_t kShDiscard = 1u << 0, kShFragDepth = 1u << 1, kShFragColor = 1u << 2, kShFragData = 1u << 3;

// A compiled shader: log plus the checked AST link() consumes. Move-only.
struct Shader {
    Stage stage = Stage::kVertex;
    bool ok = false;
    bool es = false;
    uint16_t version = 110;
    uint32_t flags = 0;
    Options opt;
    Vec<char> log; // NUL-terminated "0:LINE(COL): error: ..." lines

    // Checked representation (see glsl/internal.h)
    Names names;
    Vec<detail::Struct> structs;
    Vec<detail::Member> members;
    Vec<detail::Symbol> syms;
    Vec<detail::Node> nodes;
    Vec<detail::Function> fns;
    Vec<detail::Edge> edges;
    Vec<uint32_t> lists;   // child lists of nodes and function parameters
    Vec<uint32_t> consts;  // flattened 32-bit constant components
    Vec<uint32_t> globals; // global symbols in declaration order
    Vec<uint32_t> inits;   // global declarations with initializers, run at the start of main
    uint32_t main = kNoSlot;
    uint32_t prelude_syms = 0; // symbols [0, prelude_syms) are built-in
};

// Compiles one shader; returns out.ok. The source need not be NUL-terminated.
bool compile(Stage stage, const char* src, size_t len, const Options& opt, Shader& out);

struct AttribBinding {
    const char* name;
    uint32_t location;
};

struct Uniform {
    uint32_t name = 0;         // offset into Program::strings
    GlType type = GlType::kNone;
    uint32_t array = 1;        // active element count (1 for non-arrays)
    bool is_array = false;
    uint32_t offset = kNoSlot; // first vec4 slot; element k at offset + k * cols; kNoSlot for samplers
    uint8_t cols = 1, rows = 1; // matrix columns (slots per element) and components per slot
    uint32_t sampler = kNoSlot; // first sampler index (element k uses sampler + k)
    bool builtin = false;       // gl_* state, filled by libGL from fixed-function state
    bool has_init = false;      // 1.20 initializer stored in Program::defaults
    uint8_t stages = 0;         // bit 0 vertex, bit 1 fragment
};

struct Attribute {
    uint32_t name = 0;
    GlType type = GlType::kNone;
    uint8_t location = 0, locs = 1; // locs consecutive locations (matrix columns)
    bool builtin = false;
};

struct SamplerUnit {
    uint32_t uniform = 0; // index into Program::uniforms
    uint32_t element = 0; // array element
    TexTarget target = TexTarget::k2D;
    uint8_t stages = 0;
};

// Program flags
constexpr uint32_t kPrgPointSize = 1u << 0, kPrgClipVertex = 1u << 1, kPrgDiscard = 1u << 2,
                   kPrgFragDepth = 1u << 3, kPrgFragData = 1u << 4;

struct Program {
    bool ok = false;
    Module vs, fs;               // validated IR
    Vec<char> strings;           // NUL-terminated names referenced by offset
    Vec<Uniform> uniforms;       // one entry per uniform leaf (struct members flattened)
    Vec<SamplerUnit> samplers;   // indexed by sampler index
    Vec<Attribute> attribs;
    Vec<uint32_t> defaults;      // initial constant buffer image, 4 lanes per vec4 slot
    uint32_t uniform_vec4s = 0;  // constant buffer size in vec4 slots
    uint32_t uniform_bytes = 0;  // = uniform_vec4s * 16
    uint32_t varying_vec4s = 0;  // user varying slots
    uint32_t color_outputs = 0;  // bit n: FS writes color output n
    uint32_t flags = 0;
    Vec<char> log;               // NUL-terminated link log
    const char* str(uint32_t off) const { return strings.data() + off; }
};

// Links one vertex and one fragment shader; returns out.ok. binds are glBindAttribLocation pairs.
bool link(const Shader& vs, const Shader& fs, const AttribBinding* binds, size_t nbinds, Program& out);

// Resolves a glGetUniformLocation name ("a", "a[3]", "s[1].m", "arr[0]") to a uniform entry and
// array element; returns false if not active.
bool find_uniform(const Program& p, const char* name, size_t len, uint32_t& uniform, uint32_t& element);

// Resolves a glGetAttribLocation name; returns -1 if not active.
int32_t find_attrib(const Program& p, const char* name, size_t len);

} // namespace gpu::shader::glsl
