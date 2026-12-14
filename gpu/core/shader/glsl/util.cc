// GLSL compiler shared helpers: identifier pool, diagnostics, type layout queries
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/shader/glsl/internal.h"

namespace gpu::shader::glsl {
namespace {

uint32_t hash_str(const char* s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) h = (h ^ static_cast<uint8_t>(s[i])) * 16777619u;
    return h;
}

constexpr uint8_t kAvAll = kAvDesktop | kAvEs;

constexpr Type tk(Base b, uint8_t r = 1, uint8_t c = 1) {
    Type t;
    t.base = b, t.rows = r, t.cols = c;
    return t;
}
constexpr Type ts(Samp s) {
    Type t;
    t.base = Base::kSampler, t.samp = s;
    return t;
}

} // namespace

const TypeKw kTypeKws[] = {
    {"bool", tk(Base::kBool), kAvAll},           {"int", tk(Base::kInt), kAvAll},
    {"float", tk(Base::kFloat), kAvAll},         {"vec2", tk(Base::kFloat, 2), kAvAll},
    {"vec3", tk(Base::kFloat, 3), kAvAll},       {"vec4", tk(Base::kFloat, 4), kAvAll},
    {"ivec2", tk(Base::kInt, 2), kAvAll},        {"ivec3", tk(Base::kInt, 3), kAvAll},
    {"ivec4", tk(Base::kInt, 4), kAvAll},        {"bvec2", tk(Base::kBool, 2), kAvAll},
    {"bvec3", tk(Base::kBool, 3), kAvAll},       {"bvec4", tk(Base::kBool, 4), kAvAll},
    {"mat2", tk(Base::kFloat, 2, 2), kAvAll},    {"mat3", tk(Base::kFloat, 3, 3), kAvAll},
    {"mat4", tk(Base::kFloat, 4, 4), kAvAll},    {"mat2x2", tk(Base::kFloat, 2, 2), kAvDesktop | kAv120},
    {"mat2x3", tk(Base::kFloat, 3, 2), kAvDesktop | kAv120}, {"mat2x4", tk(Base::kFloat, 4, 2), kAvDesktop | kAv120},
    {"mat3x2", tk(Base::kFloat, 2, 3), kAvDesktop | kAv120}, {"mat3x3", tk(Base::kFloat, 3, 3), kAvDesktop | kAv120},
    {"mat3x4", tk(Base::kFloat, 4, 3), kAvDesktop | kAv120}, {"mat4x2", tk(Base::kFloat, 2, 4), kAvDesktop | kAv120},
    {"mat4x3", tk(Base::kFloat, 3, 4), kAvDesktop | kAv120}, {"mat4x4", tk(Base::kFloat, 4, 4), kAvDesktop | kAv120},
    {"sampler1D", ts(Samp::k1D), kAvDesktop},    {"sampler2D", ts(Samp::k2D), kAvAll},
    {"sampler3D", ts(Samp::k3D), kAvDesktop},    {"samplerCube", ts(Samp::kCube), kAvAll},
    {"sampler1DShadow", ts(Samp::k1DShadow), kAvDesktop}, {"sampler2DShadow", ts(Samp::k2DShadow), kAvDesktop},
    {"sampler2DRect", ts(Samp::k2DRect), kAvDesktop},
};
const uint32_t kNumTypeKws = sizeof(kTypeKws) / sizeof(kTypeKws[0]);

uint32_t Names::intern(const char* s, size_t n) {
    const uint32_t f = find(s, n);
    if (f != kNoSlot) return f;
    if (off.size() * 2 >= hash.size()) {
        const size_t cap = hash.size() ? hash.size() * 2 : 256;
        if (!hash.resize(cap)) return kNoSlot;
        for (uint32_t& h : hash) h = kNoSlot;
        for (uint32_t id = 0; id < off.size(); ++id) {
            const char* p = pool.data() + off[id];
            size_t len = 0;
            while (p[len]) ++len;
            uint32_t b = hash_str(p, len) & (cap - 1);
            while (hash[b] != kNoSlot) b = (b + 1) & (cap - 1);
            hash[b] = id;
        }
    }
    const uint32_t id = static_cast<uint32_t>(off.size());
    if (!off.push(static_cast<uint32_t>(pool.size())) || !pool.append(s, n) || !pool.push(0)) return kNoSlot;
    uint32_t b = hash_str(s, n) & (hash.size() - 1);
    while (hash[b] != kNoSlot) b = (b + 1) & (hash.size() - 1);
    hash[b] = id;
    return id;
}

uint32_t Names::find(const char* s, size_t n) const {
    if (hash.empty()) return kNoSlot;
    uint32_t b = hash_str(s, n) & (hash.size() - 1);
    while (hash[b] != kNoSlot) {
        if (str_eqn(s, n, pool.data() + off[hash[b]])) return hash[b];
        b = (b + 1) & (hash.size() - 1);
    }
    return kNoSlot;
}

Str& Str::operator<<(uint32_t n) {
    char b[10];
    int k = 0;
    do b[k++] = static_cast<char>('0' + n % 10); while (n /= 10);
    while (k) v.push(b[--k]);
    return *this;
}

Str& Str::operator<<(int32_t n) {
    if (n < 0) v.push('-');
    return *this << (n < 0 ? 0u - static_cast<uint32_t>(n) : static_cast<uint32_t>(n));
}

void log_str(Vec<char>& log, const char* s) {
    if (!log.empty() && !log.back()) log.pop();
    while (*s) log.push(*s++);
    log.push(0);
}

void diag(Vec<char>& log, bool error, uint32_t file, uint32_t line, uint32_t col, const char* msg) {
    Str s;
    s << file << ':' << line << '(' << col << "): " << (error ? "error: " : "warning: ") << msg << '\n';
    log_str(log, s.c_str());
}

const Member& member(const Shader& sh, const Type& t, uint32_t i) { return sh.members[sh.structs[t.strct].first + i]; }

void type_str(const Shader& sh, const Type& t, Str& out) {
    const Type e = t.elem();
    if (e.base == Base::kError) out << "<error>";
    else if (e.base == Base::kVoid) out << "void";
    else if (e.base == Base::kStruct) out << sh.names.str(sh.structs[e.strct].name);
    else
        for (uint32_t i = 0; i < kNumTypeKws; ++i)
            if (kTypeKws[i].type == e) {
                out << kTypeKws[i].name;
                break;
            }
    if (t.array > 0) out << '[' << static_cast<uint32_t>(t.array) << ']';
    else if (t.array < 0) out << "[]";
}

uint32_t slots(const Shader& sh, const Type& t) {
    uint32_t n = 0;
    if (t.base == Base::kStruct) {
        const Struct& s = sh.structs[t.strct];
        for (uint32_t i = 0; i < s.count; ++i) n += slots(sh, sh.members[s.first + i].type);
    } else if (t.basic()) {
        n = t.cols;
    }
    return n * (t.array > 0 ? static_cast<uint32_t>(t.array) : 1);
}

uint32_t samplers(const Shader& sh, const Type& t) {
    uint32_t n = 0;
    if (t.base == Base::kStruct) {
        const Struct& s = sh.structs[t.strct];
        for (uint32_t i = 0; i < s.count; ++i) n += samplers(sh, sh.members[s.first + i].type);
    } else if (t.base == Base::kSampler) {
        n = 1;
    }
    return n * (t.array > 0 ? static_cast<uint32_t>(t.array) : 1);
}

uint32_t comps(const Shader& sh, const Type& t) {
    uint32_t n = 0;
    if (t.base == Base::kStruct) {
        const Struct& s = sh.structs[t.strct];
        for (uint32_t i = 0; i < s.count; ++i) n += comps(sh, sh.members[s.first + i].type);
    } else if (t.basic()) {
        n = t.rows * t.cols;
    }
    return n * (t.array > 0 ? static_cast<uint32_t>(t.array) : 1);
}

bool has_sampler(const Shader& sh, const Type& t) {
    if (t.base == Base::kSampler) return true;
    if (t.base != Base::kStruct) return false;
    const Struct& s = sh.structs[t.strct];
    for (uint32_t i = 0; i < s.count; ++i)
        if (has_sampler(sh, sh.members[s.first + i].type)) return true;
    return false;
}

bool same_struct_types(const Shader& a, const Type& ta, const Shader& b, const Type& tb) {
    if (ta.base != tb.base || ta.array != tb.array) return false;
    if (ta.base != Base::kStruct) return ta == tb;
    const Struct& sa = a.structs[ta.strct];
    const Struct& sb = b.structs[tb.strct];
    if (sa.count != sb.count || !str_eq(a.names.str(sa.name), b.names.str(sb.name))) return false;
    for (uint32_t i = 0; i < sa.count; ++i) {
        const Member& ma = a.members[sa.first + i];
        const Member& mb = b.members[sb.first + i];
        if (!str_eq(a.names.str(ma.name), b.names.str(mb.name)) || !same_struct_types(a, ma.type, b, mb.type))
            return false;
    }
    return true;
}

namespace {
void slot_walk(const Shader& sh, const Type& t, uint32_t& comp, Vec<SlotDesc>& out) {
    const uint32_t n = t.array > 0 ? static_cast<uint32_t>(t.array) : 1;
    for (uint32_t e = 0; e < n; ++e) {
        if (t.base == Base::kStruct) {
            const Struct& s = sh.structs[t.strct];
            for (uint32_t i = 0; i < s.count; ++i) slot_walk(sh, sh.members[s.first + i].type, comp, out);
        } else if (t.basic()) {
            for (uint32_t c = 0; c < t.cols; ++c) {
                out.push({comp, t.rows, t.base});
                comp += t.rows;
            }
        }
    }
}
} // namespace

void slot_list(const Shader& sh, const Type& t, Vec<SlotDesc>& out) {
    out.clear();
    uint32_t comp = 0;
    slot_walk(sh, t, comp, out);
}

TexTarget samp_target(Samp s) {
    switch (s) {
    case Samp::k1D: return TexTarget::k1D;
    case Samp::k3D: return TexTarget::k3D;
    case Samp::kCube: return TexTarget::kCube;
    case Samp::k1DShadow: return TexTarget::kShadow1D;
    case Samp::k2DShadow: return TexTarget::kShadow2D;
    case Samp::k2DRect: return TexTarget::kRect;
    default: return TexTarget::k2D;
    }
}

GlType gl_type(const Type& t) {
    if (t.base == Base::kSampler) {
        constexpr GlType k[] = {GlType::kSampler1D,       GlType::kSampler2D,       GlType::kSampler3D,
                                GlType::kSamplerCube,     GlType::kSampler1DShadow, GlType::kSampler2DShadow,
                                GlType::kSampler2DRect};
        return k[static_cast<uint8_t>(t.samp)];
    }
    if (t.cols > 1) {
        constexpr GlType k[3][3] = {{GlType::kMat2, GlType::kMat2x3, GlType::kMat2x4},
                                    {GlType::kMat3x2, GlType::kMat3, GlType::kMat3x4},
                                    {GlType::kMat4x2, GlType::kMat4x3, GlType::kMat4}};
        return k[t.cols - 2][t.rows - 2];
    }
    constexpr GlType f[] = {GlType::kFloat, GlType::kVec2, GlType::kVec3, GlType::kVec4};
    constexpr GlType i[] = {GlType::kInt, GlType::kIVec2, GlType::kIVec3, GlType::kIVec4};
    constexpr GlType b[] = {GlType::kBool, GlType::kBVec2, GlType::kBVec3, GlType::kBVec4};
    if (t.base == Base::kFloat) return f[t.rows - 1];
    if (t.base == Base::kInt) return i[t.rows - 1];
    if (t.base == Base::kBool) return b[t.rows - 1];
    return GlType::kNone;
}

} // namespace gpu::shader::glsl
