// Shader IR builder, validator, wire format and listing
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/shader/ir.h"

namespace gpu::shader {
namespace {

constexpr OpInfo kOps[] = {
#define GPU_SHADER_OP_INFO(n, s, c) {#n, s, OpClass::c},
    GPU_SHADER_OPS(GPU_SHADER_OP_INFO)
#undef GPU_SHADER_OP_INFO
};
static_assert(sizeof(kOps) / sizeof(kOps[0]) == static_cast<size_t>(Op::kCount));

// Resource limits for untrusted modules
constexpr uint32_t kMaxIo = 32, kMaxTemps = 1u << 16, kMaxCode = 1u << 20, kMaxImm = 1u << 20;
constexpr uint32_t kMaxCbufVec4 = 1u << 16, kMaxCbufs = 16, kMaxUnits = 32;
constexpr uint32_t kMagic = 0x31524947; // "GIR1"
constexpr uint32_t kVersion = 1;

uint32_t f2u(float f) {
    uint32_t u;
    __builtin_memcpy(&u, &f, 4);
    return u;
}

bool sem_ok(Stage st, bool out, Sem s) {
    if (st == Stage::kVertex && !out) return s == Sem::kGeneric || s == Sem::kVertexId || s == Sem::kInstanceId;
    if (st == Stage::kVertex)
        return s == Sem::kGeneric || s == Sem::kPosition || s == Sem::kColor || s == Sem::kBackColor ||
               s == Sem::kTexCoord || s == Sem::kFog || s == Sem::kPointSize || s == Sem::kClipDist;
    if (!out)
        return s == Sem::kGeneric || s == Sem::kColor || s == Sem::kTexCoord || s == Sem::kFog ||
               s == Sem::kFragCoord || s == Sem::kFrontFace || s == Sem::kPointCoord;
    return s == Sem::kColor || s == Sem::kDepth;
}

bool io_ok(const Module& m, const Vec<Io>& v, bool out) {
    if (v.size() > kMaxIo) return false;
    for (size_t i = 0; i < v.size(); ++i) {
        const Io& a = v[i];
        if (a.sem > Sem::kInstanceId || a.interp > Interp::kNoPerspective || a.mask > kMaskAll ||
            !sem_ok(m.stage, out, a.sem))
            return false;
        for (size_t j = 0; j < i; ++j)
            if (v[j].sem == a.sem && v[j].index == a.index) return false;
    }
    return true;
}

bool in_array(const Module& m, uint32_t idx) {
    for (const TempArray& a : m.arrays)
        if (idx >= a.first && idx - a.first < a.len) return true;
    return false;
}

bool rel_ok(const Module& m, uint32_t rel, uint8_t comp) { return rel < m.temps && comp < 4; }

bool src_ok(const Module& m, const Src& s) {
    if (s.rel != kNoRel && !rel_ok(m, s.rel, s.rel_comp)) return false;
    switch (s.file) {
    case File::kTemp: return s.index < m.temps && (s.rel == kNoRel || in_array(m, s.index));
    case File::kInput: return s.rel == kNoRel && s.index < m.inputs.size();
    case File::kOutput: return s.rel == kNoRel && s.index < m.outputs.size();
    case File::kImm: return s.rel == kNoRel && s.index < m.imm.size() / 4;
    case File::kConst:
        for (const ConstBuf& c : m.cbufs)
            if (c.binding == s.buf) return s.index < c.vec4s;
        return false;
    default: return false;
    }
}

bool dst_ok(const Module& m, const Dst& d) {
    if (!d.mask || d.mask > kMaskAll) return false;
    if (d.rel != kNoRel && (!rel_ok(m, d.rel, d.rel_comp) || d.file != File::kTemp || !in_array(m, d.index)))
        return false;
    if (d.file == File::kTemp) return d.index < m.temps;
    return d.file == File::kOutput && d.index < m.outputs.size();
}

bool sampler_ok(const Module& m, const Inst& in) {
    for (const Sampler& s : m.samplers)
        if (s.unit == in.unit) return s.target == in.target;
    return false;
}

// Writer / reader for the wire format
struct Wr {
    Vec<uint8_t>& o;
    void u8(uint8_t v) { o.push(v); }
    void u16(uint16_t v) { o.append(reinterpret_cast<const uint8_t*>(&v), 2); }
    void u32(uint32_t v) { o.append(reinterpret_cast<const uint8_t*>(&v), 4); }
};

struct Rd {
    const uint8_t* p;
    size_t n, pos = 0;
    bool ok = true;
    bool need(size_t k) { return ok = ok && k <= n - pos; }
    uint8_t u8() { return need(1) ? p[pos++] : 0; }
    uint16_t u16() {
        uint16_t v = 0;
        if (need(2)) __builtin_memcpy(&v, p + pos, 2), pos += 2;
        return v;
    }
    uint32_t u32() {
        uint32_t v = 0;
        if (need(4)) __builtin_memcpy(&v, p + pos, 4), pos += 4;
        return v;
    }
};

void put_src(Wr& w, const Src& s) {
    w.u8(static_cast<uint8_t>(s.file)), w.u8(s.swizzle), w.u8(static_cast<uint8_t>(s.neg | s.abs << 1)), w.u8(s.rel_comp);
    w.u16(s.buf), w.u16(0), w.u32(s.index), w.u32(s.rel);
}

Src get_src(Rd& r) {
    Src s;
    s.file = static_cast<File>(r.u8()), s.swizzle = r.u8();
    const uint8_t f = r.u8();
    s.neg = f & 1, s.abs = f & 2, s.rel_comp = r.u8();
    s.buf = r.u16(), (void)r.u16(), s.index = r.u32(), s.rel = r.u32();
    return s;
}

// Bounded text output for dump()
struct Out {
    char* p;
    size_t cap, n = 0;
    void c(char ch) {
        if (n + 1 < cap) p[n] = ch;
        ++n;
    }
    void s(const char* t) { while (*t) c(*t++); }
    void u(uint32_t v) {
        char b[10];
        int k = 0;
        do b[k++] = static_cast<char>('0' + v % 10); while (v /= 10);
        while (k) c(b[--k]);
    }
};

void put_reg(Out& o, File f, uint16_t buf, uint32_t idx, uint32_t rel, uint8_t rel_comp) {
    static constexpr const char* kFile[] = {"_", "r", "in", "out", "c", "imm"};
    o.s(kFile[static_cast<uint8_t>(f) < 6 ? static_cast<uint8_t>(f) : 0]);
    if (f == File::kConst) o.u(buf), o.c(':');
    o.c('[');
    o.u(idx);
    if (rel != kNoRel) o.s("+r"), o.u(rel), o.c('.'), o.c("xyzw"[rel_comp & 3]);
    o.c(']');
}

} // namespace

const OpInfo& op_info(Op op) { return kOps[static_cast<uint8_t>(op) < static_cast<uint8_t>(Op::kCount) ? static_cast<uint8_t>(op) : 0]; }

uint32_t Module::input(Sem sem, uint8_t index, Interp in, uint8_t mask) {
    for (uint32_t i = 0; i < inputs.size(); ++i)
        if (inputs[i].sem == sem && inputs[i].index == index) return i;
    inputs.push({sem, index, in, false, mask});
    return static_cast<uint32_t>(inputs.size() - 1);
}

uint32_t Module::output(Sem sem, uint8_t index, uint8_t mask) {
    for (uint32_t i = 0; i < outputs.size(); ++i)
        if (outputs[i].sem == sem && outputs[i].index == index) return i;
    outputs.push({sem, index, Interp::kSmooth, false, mask});
    return static_cast<uint32_t>(outputs.size() - 1);
}

uint32_t Module::imm_u(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
    for (size_t i = 0; i + 3 < imm.size(); i += 4)
        if (imm[i] == x && imm[i + 1] == y && imm[i + 2] == z && imm[i + 3] == w) return static_cast<uint32_t>(i / 4);
    const uint32_t v[4] = {x, y, z, w};
    imm.append(v, 4);
    return static_cast<uint32_t>(imm.size() / 4 - 1);
}

uint32_t Module::imm_f(float x, float y, float z, float w) { return imm_u(f2u(x), f2u(y), f2u(z), f2u(w)); }

void Module::cbuf(uint16_t binding, uint32_t vec4s) {
    for (ConstBuf& c : cbufs)
        if (c.binding == binding) {
            if (vec4s > c.vec4s) c.vec4s = vec4s;
            return;
        }
    cbufs.push({binding, vec4s});
}

void Module::sampler(uint8_t unit, TexTarget target, TexRet ret) {
    for (Sampler& s : samplers)
        if (s.unit == unit) return;
    samplers.push({unit, target, ret});
}

Inst& Module::emit(Op op, const Dst& d, const Src& a, const Src& b, const Src& c) {
    static Inst sink; // target for writes after allocation failure
    Inst in;
    in.op = op, in.dst = d, in.src[0] = a, in.src[1] = b, in.src[2] = c;
    if (!code.push(in)) return sink = in;
    return code.back();
}

bool Module::failed() const {
    return inputs.failed() || outputs.failed() || cbufs.failed() || samplers.failed() || arrays.failed() ||
           imm.failed() || code.failed();
}

bool validate(const Module& m, const char** err) {
    auto fail = [&](const char* e) {
        if (err) *err = e;
        return false;
    };
    if (m.failed()) return fail("out of memory");
    if (m.stage > Stage::kFragment) return fail("bad stage");
    if (m.temps > kMaxTemps || m.code.size() > kMaxCode || m.imm.size() > kMaxImm || m.imm.size() % 4)
        return fail("size limit");
    if (!io_ok(m, m.inputs, false) || !io_ok(m, m.outputs, true)) return fail("bad io declaration");
    if (m.cbufs.size() > kMaxCbufs) return fail("too many constant buffers");
    for (size_t i = 0; i < m.cbufs.size(); ++i) {
        if (!m.cbufs[i].vec4s || m.cbufs[i].vec4s > kMaxCbufVec4) return fail("bad constant buffer size");
        for (size_t j = 0; j < i; ++j)
            if (m.cbufs[j].binding == m.cbufs[i].binding) return fail("duplicate constant buffer");
    }
    if (m.samplers.size() > kMaxUnits) return fail("too many samplers");
    for (size_t i = 0; i < m.samplers.size(); ++i) {
        const Sampler& s = m.samplers[i];
        if (s.unit >= kMaxUnits || s.target > TexTarget::kShadow2DArray || s.ret > TexRet::kUint)
            return fail("bad sampler");
        for (size_t j = 0; j < i; ++j)
            if (m.samplers[j].unit == s.unit) return fail("duplicate sampler unit");
    }
    for (const TempArray& a : m.arrays)
        if (!a.len || a.first >= m.temps || a.len > m.temps - a.first) return fail("bad temp array");

    // Control flow nesting: 1 = if, 2 = if after else, 3 = loop
    Vec<uint8_t> cf;
    uint32_t loops = 0;
    for (const Inst& in : m.code) {
        if (in.op >= Op::kCount) return fail("bad opcode");
        const OpInfo& oi = op_info(in.op);
        const bool opt_src = in.op == Op::kKill && in.src[0].file == File::kNone;
        for (uint8_t i = 0; i < 3; ++i) {
            if (i < oi.srcs && !opt_src) {
                if (!src_ok(m, in.src[i])) return fail("bad source operand");
            } else if (in.src[i].file != File::kNone && !(opt_src && i == 0)) {
                return fail("extra source operand");
            }
        }
        if (oi.cls == OpClass::kCtl) {
            if (in.dst.file != File::kNone) return fail("control op with destination");
        } else if (!dst_ok(m, in.dst)) {
            return fail("bad destination operand");
        }
        if (oi.cls == OpClass::kTex && !sampler_ok(m, in)) return fail("undeclared sampler or target mismatch");
        if ((in.op == Op::kDdx || in.op == Op::kDdy || in.op == Op::kKill) && m.stage != Stage::kFragment)
            return fail("fragment-only op");
        switch (in.op) {
        case Op::kIf: cf.push(1); break;
        case Op::kElse:
            if (cf.empty() || cf.back() != 1) return fail("else without if");
            cf.back() = 2;
            break;
        case Op::kEndIf:
            if (cf.empty() || (cf.back() != 1 && cf.back() != 2)) return fail("endif without if");
            cf.pop();
            break;
        case Op::kLoop: cf.push(3), ++loops; break;
        case Op::kEndLoop:
            if (cf.empty() || cf.back() != 3) return fail("endloop without loop");
            cf.pop(), --loops;
            break;
        case Op::kBreak:
        case Op::kCont:
            if (!loops) return fail("break outside loop");
            break;
        default: break;
        }
    }
    if (cf.failed()) return fail("out of memory");
    if (!cf.empty()) return fail("unterminated control flow");
    return true;
}

bool serialize(const Module& m, Vec<uint8_t>& out) {
    out.clear();
    Wr w{out};
    w.u32(kMagic), w.u32(kVersion);
    w.u8(static_cast<uint8_t>(m.stage)), w.u8(m.early_depth), w.u8(m.color0_all), w.u8(0), w.u32(m.temps);
    w.u32(static_cast<uint32_t>(m.inputs.size())), w.u32(static_cast<uint32_t>(m.outputs.size()));
    w.u32(static_cast<uint32_t>(m.cbufs.size())), w.u32(static_cast<uint32_t>(m.samplers.size()));
    w.u32(static_cast<uint32_t>(m.arrays.size())), w.u32(static_cast<uint32_t>(m.imm.size()));
    w.u32(static_cast<uint32_t>(m.code.size()));
    const Vec<Io>* io[] = {&m.inputs, &m.outputs};
    for (const Vec<Io>* v : io)
        for (const Io& a : *v)
            w.u8(static_cast<uint8_t>(a.sem)), w.u8(a.index), w.u8(static_cast<uint8_t>(a.interp)), w.u8(a.centroid),
                w.u8(a.mask), w.u8(0), w.u16(0);
    for (const ConstBuf& c : m.cbufs) w.u16(c.binding), w.u16(0), w.u32(c.vec4s);
    for (const Sampler& s : m.samplers) w.u8(s.unit), w.u8(static_cast<uint8_t>(s.target)), w.u8(static_cast<uint8_t>(s.ret)), w.u8(0);
    for (const TempArray& a : m.arrays) w.u32(a.first), w.u32(a.len);
    for (uint32_t v : m.imm) w.u32(v);
    for (const Inst& in : m.code) {
        w.u8(static_cast<uint8_t>(in.op)), w.u8(in.unit), w.u8(static_cast<uint8_t>(in.target)), w.u8(0);
        w.u8(static_cast<uint8_t>(in.dst.file)), w.u8(in.dst.mask), w.u8(in.dst.sat), w.u8(in.dst.rel_comp);
        w.u32(in.dst.index), w.u32(in.dst.rel);
        for (const Src& s : in.src) put_src(w, s);
    }
    return !out.failed();
}

bool deserialize(const uint8_t* p, size_t n, Module& m, const char** err) {
    Rd r{p, n};
    if (r.u32() != kMagic || r.u32() != kVersion) {
        if (err) *err = "bad header";
        return false;
    }
    m = Module{};
    m.stage = static_cast<Stage>(r.u8()), m.early_depth = r.u8() != 0, m.color0_all = r.u8() != 0, (void)r.u8(), m.temps = r.u32();
    const uint32_t ni = r.u32(), no = r.u32(), nc = r.u32(), ns = r.u32(), na = r.u32(), nm = r.u32(), nk = r.u32();
    // Reject counts the payload cannot hold before allocating anything
    const uint64_t need = (uint64_t{ni} + no) * 8 + uint64_t{nc} * 8 + uint64_t{ns} * 4 + uint64_t{na} * 8 +
                          uint64_t{nm} * 4 + uint64_t{nk} * 64;
    if (!r.ok || need != n - r.pos || ni > kMaxIo || no > kMaxIo || nm > kMaxImm || nk > kMaxCode) {
        if (err) *err = "bad size";
        return false;
    }
    for (uint32_t k = 0; k < ni + no; ++k) {
        Io a;
        a.sem = static_cast<Sem>(r.u8()), a.index = r.u8(), a.interp = static_cast<Interp>(r.u8());
        a.centroid = r.u8() != 0, a.mask = r.u8(), (void)r.u8(), (void)r.u16();
        (k < ni ? m.inputs : m.outputs).push(a);
    }
    for (uint32_t k = 0; k < nc; ++k) {
        ConstBuf c;
        c.binding = r.u16(), (void)r.u16(), c.vec4s = r.u32();
        m.cbufs.push(c);
    }
    for (uint32_t k = 0; k < ns; ++k) {
        Sampler s;
        s.unit = r.u8(), s.target = static_cast<TexTarget>(r.u8()), s.ret = static_cast<TexRet>(r.u8()), (void)r.u8();
        m.samplers.push(s);
    }
    for (uint32_t k = 0; k < na; ++k) {
        TempArray a;
        a.first = r.u32(), a.len = r.u32();
        m.arrays.push(a);
    }
    m.imm.reserve(nm);
    for (uint32_t k = 0; k < nm; ++k) m.imm.push(r.u32());
    m.code.reserve(nk);
    for (uint32_t k = 0; k < nk; ++k) {
        Inst in;
        in.op = static_cast<Op>(r.u8()), in.unit = r.u8(), in.target = static_cast<TexTarget>(r.u8()), (void)r.u8();
        in.dst.file = static_cast<File>(r.u8()), in.dst.mask = r.u8(), in.dst.sat = r.u8() != 0;
        in.dst.rel_comp = r.u8(), in.dst.index = r.u32(), in.dst.rel = r.u32();
        for (Src& s : in.src) s = get_src(r);
        m.code.push(in);
    }
    if (!r.ok) {
        if (err) *err = "truncated";
        return false;
    }
    return validate(m, err);
}

size_t dump(const Module& m, char* out, size_t cap) {
    Out o{out, cap};
    o.s(m.stage == Stage::kVertex ? "VERT" : "FRAG");
    o.s(" temps="), o.u(m.temps), o.c('\n');
    for (uint32_t i = 0; i < m.inputs.size(); ++i)
        o.s("DCL in["), o.u(i), o.s("] sem="), o.u(static_cast<uint8_t>(m.inputs[i].sem)), o.c('.'), o.u(m.inputs[i].index), o.c('\n');
    for (uint32_t i = 0; i < m.outputs.size(); ++i)
        o.s("DCL out["), o.u(i), o.s("] sem="), o.u(static_cast<uint8_t>(m.outputs[i].sem)), o.c('.'), o.u(m.outputs[i].index), o.c('\n');
    int depth = 0;
    for (const Inst& in : m.code) {
        if (in.op == Op::kElse || in.op == Op::kEndIf || in.op == Op::kEndLoop) --depth;
        for (int k = 0; k < depth; ++k) o.s("  ");
        o.s(op_info(in.op).name);
        if (in.dst.sat) o.s("_SAT");
        if (op_info(in.op).cls == OpClass::kTex) o.s(" u"), o.u(in.unit);
        if (in.dst.file != File::kNone) {
            o.c(' ');
            put_reg(o, in.dst.file, 0, in.dst.index, in.dst.rel, in.dst.rel_comp);
            if (in.dst.mask != kMaskAll) {
                o.c('.');
                for (uint8_t c = 0; c < 4; ++c)
                    if (in.dst.mask & (1u << c)) o.c("xyzw"[c]);
            }
        }
        for (const Src& s : in.src) {
            if (s.file == File::kNone) continue;
            o.s(", ");
            if (s.neg) o.c('-');
            if (s.abs) o.c('|');
            put_reg(o, s.file, s.buf, s.index, s.rel, s.rel_comp);
            if (s.abs) o.c('|');
            if (s.swizzle != kSwzId) {
                o.c('.');
                for (uint8_t c = 0; c < 4; ++c) o.c("xyzw"[swz_comp(s.swizzle, c)]);
            }
        }
        o.c('\n');
        if (in.op == Op::kIf || in.op == Op::kElse || in.op == Op::kLoop) ++depth;
    }
    if (cap) out[o.n < cap ? o.n : cap - 1] = 0;
    return o.n < cap ? o.n : cap - 1;
}

} // namespace gpu::shader
