// CPU interpreter for the shader IR: pre-decoded operands, SoA lanes, masked structured control flow
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/shader/interp.h"
#include "core/mem.h"
#include "core/shader/fmath.h"

namespace gpu::shader::interp {
namespace {

enum : uint8_t { kSNone, kSReg, kSUni, kSRegRel, kSUniRel };
enum : uint8_t { kDNone, kDReg, kDRegRel };
constexpr uint8_t kModAbs = 1, kModNeg = 2;
constexpr uint32_t kNone = 0xffffffffu;

struct DSrc {
    uint8_t kind = kSNone, mod = 0, rel_comp = 0;
    uint8_t swz[4] = {0, 1, 2, 3};
    uint32_t idx = 0, rel = 0, lo = 0, hi = 0;
};

struct DDst {
    uint8_t kind = kDNone, mask = 0, sat = 0, rel_comp = 0;
    uint32_t idx = 0, rel = 0, lo = 0, hi = 0;
};

struct DInst {
    Op op = Op::kNop;
    uint8_t unit = 0;
    TexTarget target = TexTarget::k2D;
    TexRet ret = TexRet::kFloat;
    uint8_t fm[3] = {};   // components fetched per source (destination slots)
    uint32_t jump = 0;    // If: Else or EndIf; Else: EndIf; EndLoop: Loop
    uint32_t close = 0;   // terminator of the innermost enclosing construct, or code size
    DDst d;
    DSrc s[3];
};

union V {
    Reg r;
    uint32_t u[4][kLanes];
    int32_t i[4][kLanes];
    float f[4][kLanes];
};

} // namespace

struct Program {
    Info info{};
    Vec<DInst> code;
    Vec<Io> ins, outs;
    Vec<uint32_t> imm;
    struct Cb {
        uint16_t binding;
        uint32_t base, vec4s;
    };
    Vec<Cb> cbs;
    uint32_t uni_vec4s = 0, depth = 0;
};

namespace {

bool float_mods(Op op) {
    const OpClass c = op_info(op).cls;
    if (c == OpClass::kTex) return op != Op::kTxf && op != Op::kTxs;
    return c == OpClass::kF || c == OpClass::kAny;
}

bool float_result(Op op) {
    if (op >= Op::kSlt && op <= Op::kSgt) return false;
    const OpClass c = op_info(op).cls;
    return c == OpClass::kF || c == OpClass::kAny || (c == OpClass::kTex && op != Op::kTxs);
}

bool array_of(const Module& m, uint32_t idx, uint32_t& lo, uint32_t& hi) {
    for (const TempArray& a : m.arrays)
        if (idx >= a.first && idx - a.first < a.len) {
            lo = a.first, hi = a.first + a.len;
            return true;
        }
    return false;
}

const Program::Cb* find_cb(const Program& p, uint16_t binding) {
    for (const Program::Cb& c : p.cbs)
        if (c.binding == binding) return &c;
    return nullptr;
}

bool decode_src(const Module& m, const Program& p, const Src& s, bool mods, DSrc& d) {
    for (uint8_t c = 0; c < 4; ++c) d.swz[c] = swz_comp(s.swizzle, c);
    d.mod = mods ? static_cast<uint8_t>((s.abs ? kModAbs : 0) | (s.neg ? kModNeg : 0)) : 0;
    d.rel_comp = s.rel_comp & 3;
    d.rel = s.rel;
    const uint32_t in_base = m.temps, out_base = m.temps + static_cast<uint32_t>(m.inputs.size());
    switch (s.file) {
    case File::kNone: d.kind = kSNone; return true;
    case File::kTemp:
        d.idx = s.index;
        if (s.rel == kNoRel) {
            d.kind = kSReg;
            return true;
        }
        d.kind = kSRegRel;
        return array_of(m, s.index, d.lo, d.hi);
    case File::kInput: d.kind = kSReg, d.idx = in_base + s.index; return s.rel == kNoRel;
    case File::kOutput: d.kind = kSReg, d.idx = out_base + s.index; return s.rel == kNoRel;
    case File::kImm: d.kind = kSUni, d.idx = s.index; return s.rel == kNoRel;
    case File::kConst: {
        const Program::Cb* cb = find_cb(p, s.buf);
        if (!cb) return false;
        d.idx = cb->base + s.index;
        d.lo = cb->base, d.hi = cb->base + cb->vec4s;
        d.kind = s.rel == kNoRel ? kSUni : kSUniRel;
        return true;
    }
    }
    return false;
}

bool decode_dst(const Module& m, const Dst& s, bool sat, DDst& d) {
    d.mask = s.mask & kMaskAll;
    d.sat = sat && s.sat;
    d.rel_comp = s.rel_comp & 3;
    d.rel = s.rel;
    switch (s.file) {
    case File::kNone: d.kind = kDNone; return true;
    case File::kTemp:
        d.idx = s.index;
        if (s.rel == kNoRel) {
            d.kind = kDReg;
            return true;
        }
        d.kind = kDRegRel;
        return array_of(m, s.index, d.lo, d.hi);
    case File::kOutput:
        d.kind = kDReg, d.idx = m.temps + static_cast<uint32_t>(m.inputs.size()) + s.index;
        return s.rel == kNoRel;
    default: return false;
    }
}

// Jump targets: owner = innermost enclosing If/Loop of each instruction.
bool link_cf(Program& p) {
    const uint32_t n = static_cast<uint32_t>(p.code.size());
    Vec<uint32_t> owner, else_pc, end_pc, match, stack;
    Vec<uint8_t> in_else;
    if (!owner.resize(n) || !else_pc.resize(n) || !end_pc.resize(n) || !in_else.resize(n) || !match.resize(n)) return false;
    for (uint32_t pc = 0; pc < n; ++pc) else_pc[pc] = end_pc[pc] = kNone;
    uint32_t depth = 0;
    for (uint32_t pc = 0; pc < n; ++pc) {
        const Op op = p.code[pc].op;
        const uint32_t top = stack.empty() ? kNone : stack.back();
        if (op == Op::kElse) {
            if (top == kNone || p.code[top].op != Op::kIf || else_pc[top] != kNone) return false;
            else_pc[top] = pc, owner[pc] = top;
            continue;
        }
        if (op == Op::kEndIf || op == Op::kEndLoop) {
            if (top == kNone || p.code[top].op != (op == Op::kEndIf ? Op::kIf : Op::kLoop)) return false;
            end_pc[top] = pc, match[pc] = top;
            stack.pop();
        }
        owner[pc] = stack.empty() ? kNone : stack.back();
        in_else[pc] = owner[pc] != kNone && else_pc[owner[pc]] != kNone;
        if (op == Op::kIf || op == Op::kLoop) {
            if (!stack.push(pc)) return false;
            if (stack.size() > depth) depth = static_cast<uint32_t>(stack.size());
        }
        if ((op == Op::kBreak || op == Op::kCont)) {
            bool in_loop = false;
            for (uint32_t s : stack) in_loop |= p.code[s].op == Op::kLoop;
            if (!in_loop) return false;
        }
    }
    if (!stack.empty()) return false;
    p.depth = depth;
    for (uint32_t pc = 0; pc < n; ++pc) {
        DInst& in = p.code[pc];
        const uint32_t o = owner[pc];
        if (o == kNone) in.close = n;
        else if (p.code[o].op == Op::kLoop || in_else[pc] || else_pc[o] == kNone) in.close = end_pc[o];
        else in.close = else_pc[o];
        if (in.op == Op::kIf) in.jump = else_pc[pc] != kNone ? else_pc[pc] : end_pc[pc];
        else if (in.op == Op::kElse) in.jump = end_pc[o];
        else if (in.op == Op::kLoop) in.jump = end_pc[pc];
        else if (in.op == Op::kEndLoop) in.jump = match[pc];
    }
    return true;
}

inline float sat(float x) { return x > 0.0f ? (x < 1.0f ? x : 1.0f) : 0.0f; }

__attribute__((always_inline)) inline void fetch(const DSrc& s, uint32_t fm, const Reg* R, const uint32_t* U, V& o) {
    switch (s.kind) {
    case kSReg: {
        const Reg& r = R[s.idx];
        for (uint32_t c = 0; c < 4; ++c)
            if (fm >> c & 1) {
                const uint32_t* q = r.v[s.swz[c]];
                o.u[c][0] = q[0], o.u[c][1] = q[1], o.u[c][2] = q[2], o.u[c][3] = q[3];
            }
        break;
    }
    case kSUni: {
        const uint32_t* q = U + s.idx * 4;
        for (uint32_t c = 0; c < 4; ++c)
            if (fm >> c & 1) {
                const uint32_t v = q[s.swz[c]];
                o.u[c][0] = o.u[c][1] = o.u[c][2] = o.u[c][3] = v;
            }
        break;
    }
    case kSRegRel:
    case kSUniRel:
        for (uint32_t l = 0; l < kLanes; ++l) {
            const uint32_t i = s.idx + R[s.rel].v[s.rel_comp][l];
            const bool ok = i - s.lo < s.hi - s.lo;
            for (uint32_t c = 0; c < 4; ++c)
                if (fm >> c & 1)
                    o.u[c][l] = !ok ? 0 : s.kind == kSRegRel ? R[i].v[s.swz[c]][l] : U[i * 4 + s.swz[c]];
        }
        break;
    default:
        for (uint32_t c = 0; c < 4; ++c) o.u[c][0] = o.u[c][1] = o.u[c][2] = o.u[c][3] = 0;
        return;
    }
    if (s.mod) {
        const uint32_t am = (s.mod & kModAbs) ? 0x7fffffffu : ~0u, xm = (s.mod & kModNeg) ? 0x80000000u : 0u;
        for (uint32_t c = 0; c < 4; ++c)
            if (fm >> c & 1)
                for (uint32_t l = 0; l < kLanes; ++l) o.u[c][l] = (o.u[c][l] & am) ^ xm;
    }
}

__attribute__((always_inline)) inline void store(const DDst& d, V& r, uint32_t exec, Reg* R) {
    const uint32_t dm = d.mask;
    if (d.sat)
        for (uint32_t c = 0; c < 4; ++c)
            if (dm >> c & 1)
                for (uint32_t l = 0; l < kLanes; ++l) r.f[c][l] = sat(r.f[c][l]);
    if (d.kind == kDReg) {
        Reg& t = R[d.idx];
        if (exec == kAllLanes) {
            for (uint32_t c = 0; c < 4; ++c)
                if (dm >> c & 1) t.v[c][0] = r.u[c][0], t.v[c][1] = r.u[c][1], t.v[c][2] = r.u[c][2], t.v[c][3] = r.u[c][3];
        } else {
            for (uint32_t c = 0; c < 4; ++c)
                if (dm >> c & 1)
                    for (uint32_t l = 0; l < kLanes; ++l)
                        if (exec >> l & 1) t.v[c][l] = r.u[c][l];
        }
    } else if (d.kind == kDRegRel) {
        for (uint32_t l = 0; l < kLanes; ++l) {
            if (!(exec >> l & 1)) continue;
            const uint32_t i = d.idx + R[d.rel].v[d.rel_comp][l];
            if (i - d.lo >= d.hi - d.lo) continue;
            for (uint32_t c = 0; c < 4; ++c)
                if (dm >> c & 1) R[i].v[c][l] = r.u[c][l];
        }
    }
}

int32_t f2i(float f) {
    if (fmath::isnan(f)) return 0;
    if (f >= 2147483648.0f) return 0x7fffffff;
    if (f <= -2147483648.0f) return static_cast<int32_t>(0x80000000u);
    return static_cast<int32_t>(f);
}

uint32_t f2u(float f) {
    if (!(f > 0.0f)) return 0;
    if (f >= 4294967296.0f) return 0xffffffffu;
    return static_cast<uint32_t>(f);
}

} // namespace

Program* create(const Module& m) {
    Program* p = gpu::make<Program>();
    if (!p) return nullptr;
    Info& inf = p->info;
    inf.stage = m.stage, inf.temps = m.temps, inf.early_depth = m.early_depth, inf.color0_all = m.color0_all;
    inf.inputs = static_cast<uint32_t>(m.inputs.size()), inf.outputs = static_cast<uint32_t>(m.outputs.size());
    p->ins.append(m.inputs.data(), m.inputs.size());
    p->outs.append(m.outputs.data(), m.outputs.size());
    p->imm.append(m.imm.data(), m.imm.size());
    uint32_t base = static_cast<uint32_t>(m.imm.size() / 4);
    for (const ConstBuf& c : m.cbufs) {
        p->cbs.push({c.binding, base, c.vec4s});
        base += c.vec4s;
    }
    p->uni_vec4s = base;
    for (const Io& o : m.outputs) inf.writes_depth |= o.sem == Sem::kDepth;
    bool ok = p->code.resize(m.code.size());
    for (size_t pc = 0; ok && pc < m.code.size(); ++pc) {
        const Inst& in = m.code[pc];
        DInst& d = p->code[pc];
        if (in.op >= Op::kCount) {
            ok = false;
            break;
        }
        const OpInfo& oi = op_info(in.op);
        d.op = in.op, d.unit = in.unit, d.target = in.target;
        for (const Sampler& s : m.samplers)
            if (s.unit == in.unit) d.ret = s.ret;
        const bool mods = float_mods(in.op);
        uint8_t fm = in.dst.mask & kMaskAll;
        if (in.op == Op::kDp2) fm = 0x3;
        else if (in.op == Op::kDp3) fm = 0x7;
        else if (in.op == Op::kDp4 || oi.cls == OpClass::kTex) fm = 0xf;
        else if (in.op == Op::kIf || in.op == Op::kKill) fm = 0x1;
        for (uint8_t i = 0; i < 3; ++i) {
            ok = ok && decode_src(m, *p, i < oi.srcs ? in.src[i] : Src{}, mods, d.s[i]);
            d.fm[i] = d.s[i].kind == kSNone ? 0 : fm;
        }
        if (oi.cls != OpClass::kCtl) ok = ok && decode_dst(m, in.dst, float_result(in.op), d.d) && d.d.kind != kDNone;
        inf.kills |= in.op == Op::kKill;
        inf.derivs |= in.op == Op::kDdx || in.op == Op::kDdy || in.op == Op::kTex || in.op == Op::kTxb || in.op == Op::kTxp;
    }
    if (m.stage != Stage::kFragment) inf.derivs = false;
    if (!ok || !link_cf(*p) || p->code.failed() || p->ins.failed() || p->outs.failed() || p->imm.failed() ||
        p->cbs.failed()) {
        gpu::destroy(p);
        return nullptr;
    }
    return p;
}

void destroy(Program* p) { gpu::destroy(p); }

const Info& info(const Program* p) { return p->info; }
const Io& input(const Program* p, uint32_t i) { return p->ins[i]; }
const Io& output(const Program* p, uint32_t i) { return p->outs[i]; }

bool Machine::bind(const Program* p) {
    p_ = p;
    const Info& inf = p->info;
    in_base_ = inf.temps, out_base_ = inf.temps + inf.inputs;
    if (!file_.resize(out_base_ + inf.outputs) || !uni_.resize(size_t{p->uni_vec4s} * 4) ||
        !stack_.resize(p->depth ? p->depth : 1))
        return false;
    for (Reg& r : file_) r = Reg{};
    for (size_t i = 0; i < uni_.size(); ++i) uni_[i] = i < p->imm.size() ? p->imm[i] : 0;
    return true;
}

void Machine::set_cbuf(uint16_t binding, const uint8_t* bytes, uint64_t n) {
    const Program::Cb* cb = find_cb(*p_, binding);
    if (!cb) return;
    uint8_t* dst = reinterpret_cast<uint8_t*>(uni_.data() + size_t{cb->base} * 4);
    const uint64_t cap = uint64_t{cb->vec4s} * 16, k = bytes ? (n < cap ? n : cap) : 0;
    for (uint64_t i = 0; i < k; ++i) dst[i] = bytes[i];
    for (uint64_t i = k; i < cap; ++i) dst[i] = 0;
}

uint32_t Machine::run(uint32_t lanes, bool quad) {
    const Program& P = *p_;
    Reg* const R = file_.data();
    const uint32_t* const U = uni_.data();
    for (uint32_t o = 0; o < P.info.outputs; ++o) R[out_base_ + o] = Reg{};
    uint32_t exec = lanes & kAllLanes, done = ~exec & kAllLanes, killed = 0;
    Frame* const st = stack_.data();
    uint32_t sp = 0, loop = 0, n = 0, pc = 0;
    const DInst* const code = P.code.data();
    const uint32_t len = static_cast<uint32_t>(P.code.size());
    if (!exec) pc = len;
    V a, b, c, r;

#define F1 fetch(in.s[0], in.fm[0], R, U, a)
#define F2 F1, fetch(in.s[1], in.fm[1], R, U, b)
#define F3 F2, fetch(in.s[2], in.fm[2], R, U, c)
#define EACH(expr)                                                                                                     \
    for (uint32_t k = 0; k < 4; ++k)                                                                                   \
        if (dm >> k & 1)                                                                                               \
            for (uint32_t l = 0; l < kLanes; ++l) { expr; }
#define OP1(name, expr) case Op::k##name: F1; EACH(expr) break;
#define OP2(name, expr) case Op::k##name: F2; EACH(expr) break;
#define AF a.f[k][l]
#define BF b.f[k][l]
#define AI a.i[k][l]
#define BI b.i[k][l]
#define AU a.u[k][l]
#define BU b.u[k][l]
#define B(x) ((x) ? ~0u : 0u)

    while (pc < len) {
        const DInst& in = code[pc];
        const uint32_t dm = in.d.mask;
        ++n;
        switch (in.op) {
        case Op::kNop: ++pc; continue;
        OP1(Mov, r.u[k][l] = AU)
        case Op::kSel: F3; EACH(r.u[k][l] = AU ? BU : c.u[k][l]) break;
        OP2(Add, r.f[k][l] = AF + BF)
        OP2(Mul, r.f[k][l] = AF * BF)
        case Op::kMad: F3; EACH(r.f[k][l] = AF * BF + c.f[k][l]) break;
        OP2(Div, r.f[k][l] = AF / BF)
        case Op::kDp2:
        case Op::kDp3:
        case Op::kDp4: {
            F2;
            const uint32_t nc = in.op == Op::kDp2 ? 2 : in.op == Op::kDp3 ? 3 : 4;
            for (uint32_t l = 0; l < kLanes; ++l) {
                float s = a.f[0][l] * b.f[0][l];
                for (uint32_t k = 1; k < nc; ++k) s += a.f[k][l] * b.f[k][l];
                for (uint32_t k = 0; k < 4; ++k) r.f[k][l] = s;
            }
            break;
        }
        OP2(Min, r.f[k][l] = fmath::min(AF, BF))
        OP2(Max, r.f[k][l] = fmath::max(AF, BF))
        OP1(Rcp, r.f[k][l] = 1.0f / AF)
        OP1(Rsq, r.f[k][l] = fmath::rsqrt(AF))
        OP1(Sqrt, r.f[k][l] = fmath::sqrt(AF))
        OP1(Exp2, r.f[k][l] = fmath::exp2(AF))
        OP1(Log2, r.f[k][l] = fmath::log2(AF))
        OP2(Pow, r.f[k][l] = fmath::pow(AF, BF))
        OP1(Sin, r.f[k][l] = fmath::sin(AF))
        OP1(Cos, r.f[k][l] = fmath::cos(AF))
        OP1(Floor, r.f[k][l] = fmath::floor(AF))
        OP1(Ceil, r.f[k][l] = fmath::ceil(AF))
        OP1(Fract, r.f[k][l] = fmath::fract(AF))
        OP1(Trunc, r.f[k][l] = fmath::trunc(AF))
        OP1(Round, r.f[k][l] = fmath::round_even(AF))
        OP1(Sign, r.f[k][l] = AF > 0.0f ? 1.0f : AF < 0.0f ? -1.0f : 0.0f)
        case Op::kDdx:
            F1;
            for (uint32_t k = 0; k < 4; ++k)
                if (dm >> k & 1) {
                    const float d0 = quad ? a.f[k][1] - a.f[k][0] : 0.0f, d1 = quad ? a.f[k][3] - a.f[k][2] : 0.0f;
                    r.f[k][0] = r.f[k][1] = d0, r.f[k][2] = r.f[k][3] = d1;
                }
            break;
        case Op::kDdy:
            F1;
            for (uint32_t k = 0; k < 4; ++k)
                if (dm >> k & 1) {
                    const float d0 = quad ? a.f[k][2] - a.f[k][0] : 0.0f, d1 = quad ? a.f[k][3] - a.f[k][1] : 0.0f;
                    r.f[k][0] = r.f[k][2] = d0, r.f[k][1] = r.f[k][3] = d1;
                }
            break;
        OP2(Slt, r.u[k][l] = B(AF < BF))
        OP2(Sle, r.u[k][l] = B(AF <= BF))
        OP2(Seq, r.u[k][l] = B(AF == BF))
        OP2(Sne, r.u[k][l] = B(AF != BF))
        OP2(Sge, r.u[k][l] = B(AF >= BF))
        OP2(Sgt, r.u[k][l] = B(AF > BF))
        OP2(IAdd, r.u[k][l] = AU + BU)
        OP2(ISub, r.u[k][l] = AU - BU)
        OP2(IMul, r.u[k][l] = AU * BU)
        OP1(INeg, r.u[k][l] = 0u - AU)
        OP1(IAbs, r.u[k][l] = AI < 0 ? 0u - AU : AU)
        OP2(IMin, r.i[k][l] = AI < BI ? AI : BI)
        OP2(IMax, r.i[k][l] = AI > BI ? AI : BI)
        OP2(UMin, r.u[k][l] = AU < BU ? AU : BU)
        OP2(UMax, r.u[k][l] = AU > BU ? AU : BU)
        OP2(IDiv, r.i[k][l] = !BI ? 0 : (BI == -1 ? static_cast<int32_t>(0u - AU) : AI / BI))
        OP2(UDiv, r.u[k][l] = BU ? AU / BU : 0u)
        OP2(IMod, r.i[k][l] = (!BI || BI == -1) ? 0 : AI % BI)
        OP2(UMod, r.u[k][l] = BU ? AU % BU : 0u)
        OP2(Shl, r.u[k][l] = AU << (BU & 31))
        OP2(IShr, r.i[k][l] = AI >> (BU & 31))
        OP2(UShr, r.u[k][l] = AU >> (BU & 31))
        OP2(And, r.u[k][l] = AU & BU)
        OP2(Or, r.u[k][l] = AU | BU)
        OP2(Xor, r.u[k][l] = AU ^ BU)
        OP1(Not, r.u[k][l] = ~AU)
        OP2(ILt, r.u[k][l] = B(AI < BI))
        OP2(IGe, r.u[k][l] = B(AI >= BI))
        OP2(IEq, r.u[k][l] = B(AU == BU))
        OP2(INe, r.u[k][l] = B(AU != BU))
        OP2(ULt, r.u[k][l] = B(AU < BU))
        OP2(UGe, r.u[k][l] = B(AU >= BU))
        OP1(I2F, r.f[k][l] = static_cast<float>(AI))
        OP1(U2F, r.f[k][l] = static_cast<float>(AU))
        OP1(F2I, r.i[k][l] = f2i(AF))
        OP1(F2U, r.u[k][l] = f2u(AF))
        case Op::kTex:
        case Op::kTxb:
        case Op::kTxl:
        case Op::kTxp:
        case Op::kTxd:
        case Op::kTxf:
        case Op::kTxs: {
            F3;
            if (tex_) {
                const TexReq q{in.op, in.unit, in.target, in.ret, exec, quad, {&a.r, &b.r, &c.r}, &r.r};
                tex_(tex_user_, q);
            } else {
                r.r = Reg{};
            }
            break;
        }
        case Op::kIf: {
            F1;
            uint32_t t = 0;
            for (uint32_t l = 0; l < kLanes; ++l) t |= (a.u[0][l] ? 1u : 0u) << l;
            st[sp++] = {exec, exec & ~t, 0, 0};
            exec &= t;
            if (!exec) {
                pc = in.jump;
                continue;
            }
            ++pc;
            continue;
        }
        case Op::kElse:
            exec = st[sp - 1].alt;
            if (!exec) {
                pc = in.jump;
                continue;
            }
            ++pc;
            continue;
        case Op::kEndIf:
            exec = st[--sp].saved & ~done;
            if (loop) exec &= ~(st[loop - 1].alt | st[loop - 1].cont);
            if (!exec) {
                pc = in.close;
                continue;
            }
            ++pc;
            continue;
        case Op::kLoop:
            st[sp++] = {exec, 0, 0, loop};
            loop = sp;
            ++pc;
            continue;
        case Op::kEndLoop: {
            Frame& f = st[sp - 1];
            exec = (exec | f.cont) & ~done;
            f.cont = 0;
            if (exec && n <= kBudget) {
                pc = in.jump + 1;
                continue;
            }
            // Over budget: lanes about to iterate are terminated; no instruction runs twice after this
            killed |= exec, done |= exec;
            exec = f.saved & ~done;
            loop = f.loop;
            --sp;
            if (!exec) {
                pc = in.close;
                continue;
            }
            ++pc;
            continue;
        }
        case Op::kBreak:
            st[loop - 1].alt |= exec;
            exec = 0;
            pc = in.close;
            continue;
        case Op::kCont:
            st[loop - 1].cont |= exec;
            exec = 0;
            pc = in.close;
            continue;
        case Op::kKill: {
            uint32_t t = exec;
            if (in.s[0].kind != kSNone) {
                F1;
                t = 0;
                for (uint32_t l = 0; l < kLanes; ++l) t |= (a.u[0][l] ? 1u : 0u) << l;
                t &= exec;
            }
            killed |= t, done |= t, exec &= ~t;
            pc = exec ? pc + 1 : in.close;
            continue;
        }
        case Op::kRet:
            done |= exec;
            exec = 0;
            pc = in.close;
            continue;
        default: ++pc; continue;
        }
        store(in.d, r, exec, R);
        ++pc;
    }
#undef F1
#undef F2
#undef F3
#undef EACH
#undef OP1
#undef OP2
#undef AF
#undef BF
#undef AI
#undef BI
#undef AU
#undef BU
#undef B
    executed_ = n;
    return lanes & kAllLanes & ~killed;
}

} // namespace gpu::shader::interp
