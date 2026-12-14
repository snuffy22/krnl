// GLSL lowering to shader IR: expressions, inlined calls, structured control flow, built-in functions
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/shader/glsl/internal.h"

namespace gpu::shader::glsl {
namespace {

constexpr float kPi = 3.14159265358979323846f;

uint8_t mask_n(uint32_t n) { return static_cast<uint8_t>((1u << n) - 1); }

// A value or location: registers (file/index/rel/swizzle), a constant (cv into Shader::consts or an
// immediate index), sampler index, or a dynamically selected vector component.
struct Val {
    Type t;
    File file = File::kNone;
    uint16_t buf = 0;
    uint8_t rel_comp = 0, swz = kSwzId;
    uint32_t index = 0, rel = kNoRel;
    bool neg = false, abs = false, fresh = false;
    uint32_t cv = kNone;
    uint32_t samp = kNone;
    uint32_t dyn = kNone; // register holding a dynamic vector component index (.x)
    uint8_t dyn_n = 0;
};

struct FnCtx {
    Val ret;
    bool has_ret = false, wrapper = false;
    uint32_t flag = kNone;
    int depth = 0;
    uint32_t loop_returns = 0;
};

struct Shadow {
    Val tmp;
    uint32_t out;
    uint32_t slots;
    uint8_t mask;
};

struct Lower {
    const Shader& sh;
    Module& m;
    const SymLink* links = nullptr;
    Vec<char>* log = nullptr;
    bool ok = true;
    Vec<Val> vars;
    Vec<uint8_t> bound;
    Vec<uint32_t> alloc_first, alloc_len, declared;
    Vec<FnCtx> fns;
    Vec<Shadow> shadows;
    Vec<Use> uses;
    int loop_depth = 0;
    uint32_t cbuf_vec4s = 0;

    Lower(const Shader& s, Module& mod) : sh(s), m(mod) {}

    void fail(const char* msg) {
        if (log && ok) {
            log_str(*log, "error: ");
            log_str(*log, msg);
            log_str(*log, "\n");
        }
        ok = false;
    }

    // ---- operand helpers ----
    Val tmp(const Type& t) {
        Val v;
        v.t = t, v.file = File::kTemp, v.fresh = true;
        const uint32_t n = slots(sh, t) ? slots(sh, t) : 1;
        v.index = m.temp(n);
        if (t.arr() || t.matrix() || t.base == Base::kStruct) alloc_first.push(v.index), alloc_len.push(n);
        return v;
    }
    Val fimm(float x) { return uimm(f2u(x), mk(Base::kFloat)); }
    Val iimm(int32_t x) { return uimm(static_cast<uint32_t>(x), mk(Base::kInt)); }
    Val uimm(uint32_t x, const Type& t) {
        Val v;
        v.t = t, v.file = File::kImm, v.index = m.imm_u(x, x, x, x);
        return v;
    }
    Val vimm(const uint32_t* x, uint8_t n, Base b) {
        Val v;
        v.t = mk(b, n), v.file = File::kImm;
        uint32_t l[4] = {0, 0, 0, 0};
        for (uint8_t i = 0; i < 4; ++i) l[i] = x[i < n ? i : n - 1];
        v.index = m.imm_u(l[0], l[1], l[2], l[3]);
        return v;
    }
    static Val comp(Val v, uint8_t c) {
        v.swz = swz_rep(swz_comp(v.swz, c));
        v.t = mk(v.t.base);
        return v;
    }
    static Val bcast(Val v, uint8_t n) {
        if (n > 1 && v.t.rows == 1 && v.t.cols == 1 && !v.t.arr()) v.swz = swz_rep(swz_comp(v.swz, 0));
        return v;
    }
    static Val with_type(Val v, const Type& t) {
        v.t = t;
        return v;
    }
    static bool basic(const Type& t) { return t.basic() && !t.arr() && t.cols == 1; }

    // Source operand for slot k of v
    Src src(const Val& v, uint32_t k = 0) {
        Src s;
        if (v.file == File::kImm) {
            s.file = File::kImm, s.swizzle = v.swz;
            if (v.cv == kNone) {
                s.index = v.index;
            } else {
                uint32_t off = 0, n = v.t.rows;
                if (!basic(v.t)) {
                    Vec<SlotDesc> sl;
                    slot_list(sh, v.t, sl);
                    if (k < sl.size()) off = sl[k].comp, n = sl[k].n;
                    s.swizzle = kSwzId;
                } else {
                    off = k * v.t.rows;
                }
                // Swizzle refers to the underlying constant vector, resolve it into the lanes
                uint32_t l[4];
                for (uint32_t i = 0; i < 4; ++i) l[i] = sh.consts[v.cv + off + swz_comp(s.swizzle, i < n ? i : n - 1)];
                s.swizzle = kSwzId;
                s.index = m.imm_u(l[0], l[1], l[2], l[3]);
            }
        } else {
            s.file = v.file, s.swizzle = v.swz, s.buf = v.buf, s.index = v.index + k, s.rel = v.rel,
            s.rel_comp = v.rel_comp;
        }
        s.neg = v.neg, s.abs = v.abs;
        return s;
    }
    static Dst dst(const Val& v, uint32_t k, uint8_t mask) {
        Dst d;
        d.file = v.file, d.mask = mask, d.index = v.index + k, d.rel = v.rel, d.rel_comp = v.rel_comp;
        return d;
    }
    Inst& emit(Op op, const Dst& d, const Src& a = {}, const Src& b = {}, const Src& c = {}) {
        return m.emit(op, d, a, b, c);
    }
    // Move that honours float source modifiers
    void mov(const Dst& d, const Val& v) {
        if (v.neg || v.abs) emit(Op::kMul, d, src(v), src(fimm(1.0f)));
        else emit(Op::kMov, d, src(v));
    }

    // Removes neg/abs modifiers so the value can feed non-float ops
    Val plain(const Val& v) {
        if (!v.neg && !v.abs) return v;
        Val r = tmp(v.t);
        const uint32_t n = basic(v.t) ? 1 : v.t.cols;
        for (uint32_t k = 0; k < n; ++k) emit(Op::kMul, dst(r, k, mask_n(v.t.rows)), src(v, k), src(fimm(1.0f)));
        return r;
    }
    // Scalar register usable as a relative index
    Val reg(const Val& v) {
        if (v.file == File::kTemp && !v.neg && !v.abs && v.rel == kNoRel) return v;
        Val r = tmp(mk(v.t.base));
        emit(Op::kMov, dst(r, 0, 1), src(plain(v)));
        return r;
    }

    // Component-wise op over scalars / vectors / matrix columns with scalar broadcast
    Val alu(Op op, const Type& rt, Val a, Val b = {}, Val c = {}) {
        const bool fl = op_info(op).cls == OpClass::kF;
        Val* ops[3] = {&a, &b, &c};
        for (Val* o : ops)
            if (o->file != File::kNone && !fl) *o = plain(*o);
        Val r = tmp(rt);
        for (uint32_t k = 0; k < rt.cols; ++k) {
            Src s[3];
            for (int i = 0; i < 3; ++i) {
                if (ops[i]->file == File::kNone) continue;
                const Val o = bcast(*ops[i], rt.rows);
                s[i] = src(o, o.t.cols > 1 ? k : 0);
            }
            emit(op, dst(r, k, mask_n(rt.rows)), s[0], s[1], s[2]);
        }
        return r;
    }
    Val f1(Op op, const Val& a) { return alu(op, a.t, a); }
    Val f2(Op op, const Val& a, const Val& b) { return alu(op, a.t.rows >= b.t.rows ? a.t : b.t, a, b); }
    Val f3(Op op, const Val& a, const Val& b, const Val& c) {
        Type t = a.t;
        if (b.t.rows > t.rows) t = b.t;
        if (c.t.rows > t.rows) t = c.t;
        return alu(op, t, a, b, c);
    }
    static Val neg(Val v) {
        v.neg = !v.neg;
        return v;
    }
    Val boolv(Op op, const Val& a, const Val& b) {
        const uint8_t n = a.t.rows > b.t.rows ? a.t.rows : b.t.rows;
        return alu(op, mk(Base::kBool, n), a, b);
    }
    Val sel(const Val& c, const Val& a, const Val& b) {
        Val r = tmp(a.t);
        Vec<SlotDesc> sl;
        slot_list(sh, a.t, sl);
        const Val pa = plain(a), pb = plain(b), pc = plain(c);
        for (uint32_t k = 0; k < sl.size(); ++k)
            emit(Op::kSel, dst(r, k, mask_n(sl[k].n)), src(bcast(pc, 4), 0), src(pa, k), src(pb, k));
        return r;
    }
    Val dot(const Val& a, const Val& b) {
        const uint8_t n = a.t.rows;
        if (n == 1) return f2(Op::kMul, a, b);
        const Op op = n == 2 ? Op::kDp2 : n == 3 ? Op::kDp3 : Op::kDp4;
        Val r = tmp(mk(Base::kFloat));
        emit(op, dst(r, 0, 1), src(a), src(b));
        return r;
    }
    // AND / OR of all components of a bool slot into .x
    Val reduce(Val v, Op op) {
        const uint8_t n = v.t.rows;
        if (n == 1) return v;
        Val r = tmp(mk(Base::kBool));
        v = plain(v);
        emit(op, dst(r, 0, 1), src(comp(v, 0)), src(comp(v, 1)));
        for (uint8_t c = 2; c < n; ++c) emit(op, dst(r, 0, 1), src(r), src(comp(v, c)));
        return r;
    }

    Val convert(const Val& v, Base to) {
        const Base from = v.t.base;
        if (from == to) return v;
        const Type rt = v.t.with(to);
        if (to == Base::kFloat) {
            if (from == Base::kInt) return alu(Op::kI2F, rt, v);
            return alu(Op::kAnd, rt, v, uimm(f2u(1.0f), mk(Base::kInt)));
        }
        if (to == Base::kInt) {
            if (from == Base::kFloat) return alu(Op::kF2I, rt, v);
            return alu(Op::kAnd, rt, v, iimm(1));
        }
        if (from == Base::kFloat) return alu(Op::kSne, rt, v, fimm(0.0f));
        return alu(Op::kINe, rt, v, iimm(0));
    }

    // Bool data read from the constant buffer is normalized to 0 / ~0
    Val norm(const Val& v) {
        if (v.file != File::kConst || v.t.base != Base::kBool || !basic(v.t)) return v;
        return alu(Op::kINe, v.t, v, iimm(0));
    }

    void declare_array(uint32_t idx) {
        size_t lo = 0, hi = alloc_first.size();
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2;
            if (alloc_first[mid] <= idx) lo = mid + 1;
            else hi = mid;
        }
        if (!lo) return;
        const uint32_t f = alloc_first[lo - 1];
        if (idx >= f + alloc_len[lo - 1]) return;
        for (uint32_t d : declared)
            if (d == f) return;
        declared.push(f);
        m.array(f, alloc_len[lo - 1]);
    }

    // Copies all slots of src into the location dst (same type)
    void copy(const Val& d, const Val& s) {
        if (basic(d.t)) {
            store(d, s);
            return;
        }
        Vec<SlotDesc> sl;
        slot_list(sh, d.t, sl);
        for (uint32_t k = 0; k < sl.size(); ++k) {
            const uint8_t mk_ = mask_n(sl[k].n);
            if (s.file == File::kConst && sl[k].base == Base::kBool) emit(Op::kINe, dst(d, k, mk_), src(s, k), src(iimm(0)));
            else if (s.neg || s.abs) emit(Op::kMul, dst(d, k, mk_), src(s, k), src(fimm(1.0f)));
            else emit(Op::kMov, dst(d, k, mk_), src(s, k));
        }
    }

    // Stores a scalar / vector / aggregate value through a location
    void store(const Val& d, Val s) {
        if (!basic(d.t)) {
            copy(d, s);
            return;
        }
        s = norm(s);
        if (d.dyn != kNone) {
            const Val ps = plain(s);
            for (uint8_t c = 0; c < d.dyn_n; ++c) {
                const uint8_t ph = swz_comp(d.swz, c);
                Val e = tmp(mk(Base::kBool));
                emit(Op::kIEq, dst(e, 0, 1), src(Val{.t = mk(Base::kInt), .file = File::kTemp, .swz = swz_rep(0), .index = d.dyn}),
                     src(iimm(c)));
                Val cur = d;
                cur.dyn = kNone, cur.swz = swz_rep(ph);
                emit(Op::kSel, dst(d, 0, static_cast<uint8_t>(1u << ph)), src(bcast(e, 4)), src(bcast(comp(ps, 0), 4)), src(cur));
            }
            return;
        }
        const uint8_t n = d.t.rows;
        s = bcast(s, n);
        uint8_t mask = 0, sw[4] = {0, 0, 0, 0};
        for (uint8_t j = 0; j < n; ++j) {
            const uint8_t ph = swz_comp(d.swz, j);
            mask |= static_cast<uint8_t>(1u << ph);
            sw[ph] = swz_comp(s.swz, j);
        }
        Val ss = s;
        ss.swz = swz(sw[0], sw[1], sw[2], sw[3]);
        if (s.neg || s.abs) emit(Op::kMul, dst(d, 0, mask), src(ss), src(fimm(1.0f)));
        else emit(Op::kMov, dst(d, 0, mask), src(ss));
    }

    // Reads a location as a value
    Val load(Val v) {
        if (v.dyn != kNone) {
            Val r = tmp(mk(v.t.base));
            Val base = v;
            base.dyn = kNone;
            const Val di{.t = mk(Base::kInt), .file = File::kTemp, .swz = swz_rep(0), .index = v.dyn};
            Val c0 = base;
            c0.swz = swz_rep(swz_comp(v.swz, 0));
            emit(Op::kMov, dst(r, 0, 1), src(c0));
            for (uint8_t c = 1; c < v.dyn_n; ++c) {
                Val e = tmp(mk(Base::kBool));
                emit(Op::kIEq, dst(e, 0, 1), src(di), src(iimm(c)));
                Val cc = base;
                cc.swz = swz_rep(swz_comp(v.swz, c));
                emit(Op::kSel, dst(r, 0, 1), src(e), src(cc), src(r));
            }
            return norm(with_type(r, v.t));
        }
        return norm(v);
    }

    Val materialize(const Val& v) {
        Val r = tmp(v.t);
        copy(r, v);
        return r;
    }

    // ---- variables ----
    Type eff_type(uint32_t sym) const {
        Type t = sh.syms[sym].type;
        // Linker-computed active size (trimmed uniforms, gl_TexCoord/gl_FragData, implicit sizes)
        if (t.arr() && links && links[sym].size) t.array = static_cast<int32_t>(links[sym].size);
        else if (t.array < 0) t.array = 1;
        return t;
    }
    void bind(uint32_t sym, const Val& v) {
        vars[sym] = v;
        bound[sym] = 1;
    }
    Val var(uint32_t sym) {
        if (!bound[sym]) {
            const Symbol& s = sh.syms[sym];
            Val v;
            v.t = eff_type(sym);
            if (s.qual == Qual::kUniform) {
                if (!links || (links[sym].slot == kNone && links[sym].samp == kNone)) {
                    fail("uniform not allocated");
                    return v;
                }
                v.file = links[sym].slot == kNone ? File::kNone : File::kConst;
                v.index = links[sym].slot == kNone ? 0 : links[sym].slot;
                v.samp = links[sym].samp;
            } else {
                v = tmp(v.t);
            }
            bind(sym, v);
        }
        Val v = vars[sym];
        v.fresh = false;
        return v;
    }

    // ---- references ----
    void static_index(Val& v, uint32_t k) {
        const Type t = v.t;
        if (t.arr()) {
            const Type e = t.elem();
            v.index += k * slots(sh, e);
            if (v.samp != kNone) v.samp += k * samplers(sh, e);
            if (v.cv != kNone) v.cv += k * comps(sh, e);
            v.t = e;
        } else if (t.matrix()) {
            v.index += k;
            if (v.cv != kNone) v.cv += k * t.rows;
            v.t = t.col();
        } else {
            v = comp(v, static_cast<uint8_t>(k));
        }
    }
    void dyn_index(Val& v, Val i) {
        const Type t = v.t;
        i = reg(i);
        if (!t.arr() && !t.matrix()) {
            if (swz_comp(i.swz, 0)) {
                Val r = tmp(mk(Base::kInt));
                emit(Op::kMov, dst(r, 0, 1), src(i));
                i = r;
            }
            if (v.neg || v.abs) v = materialize(v);
            v.dyn = i.index;
            v.dyn_n = t.rows;
            v.t = mk(t.base);
            return;
        }
        const Type e = t.arr() ? t.elem() : t.col();
        if (v.file == File::kImm || v.file == File::kInput || v.file == File::kOutput || v.neg || v.abs)
            v = materialize(v);
        if (v.file == File::kTemp) declare_array(v.index);
        const uint32_t stride = t.arr() ? slots(sh, e) : 1;
        Val r = i;
        if (stride != 1) r = alu(Op::kIMul, mk(Base::kInt), i, iimm(static_cast<int32_t>(stride)));
        if (v.rel != kNoRel) {
            Val prev{.t = mk(Base::kInt), .file = File::kTemp, .swz = swz_rep(v.rel_comp), .index = v.rel};
            r = alu(Op::kIAdd, mk(Base::kInt), r, prev);
        }
        v.rel = r.index, v.rel_comp = swz_comp(r.swz, 0);
        v.t = e;
    }
    void field_off(Val& v, uint32_t mi) {
        const Struct& st = sh.structs[v.t.strct];
        for (uint32_t i = 0; i < mi; ++i) {
            const Type& mt = sh.members[st.first + i].type;
            v.index += slots(sh, mt);
            if (v.samp != kNone) v.samp += samplers(sh, mt);
            if (v.cv != kNone) v.cv += comps(sh, mt);
        }
        v.t = sh.members[st.first + mi].type;
    }
    Val ref(uint32_t id) {
        const Node n = sh.nodes[id];
        switch (n.kind) {
        case NK::kVar: return var(n.a);
        case NK::kIndex: {
            Val b = ref(n.a);
            const Node& in = sh.nodes[n.b];
            if (in.kind == NK::kConst) static_index(b, sh.consts[in.a]);
            else dyn_index(b, expr(n.b));
            b.fresh = false;
            return b;
        }
        case NK::kField: {
            Val b = ref(n.a);
            field_off(b, n.b);
            b.fresh = false;
            return b;
        }
        case NK::kSwizzle: {
            Val b = ref(n.a);
            uint8_t c[4];
            for (uint8_t i = 0; i < 4; ++i) c[i] = swz_comp(b.swz, swz_comp(static_cast<uint8_t>(n.b), i));
            b.swz = swz(c[0], c[1], c[2], c[3]);
            b.t = n.type;
            return b;
        }
        default: return expr(id);
        }
    }

    // ---- expressions ----
    Val constant(const Node& n) {
        Val v;
        v.t = n.type, v.file = File::kImm, v.cv = n.a;
        return v;
    }
    bool pure(uint32_t id) const;
    bool reads_writable_global(uint32_t id) const;
    Val expr(uint32_t id);
    void expr_void(uint32_t id);
    Val binary(uint8_t op, const Val& a, const Val& b, const Type& rt);
    Val compare(const Val& a, const Val& b, bool eq);
    Val assign(const Node& n, bool want);
    Val incdec(const Node& n, bool want);
    Val ctor(const Node& n);
    Val call(const Node& n);
    Val intrin(const Node& n);
    Val texture(In in, const Val& s, const Val& c, const Val* extra);
    Val atan01(const Val& t);
    Val acos_(const Val& x);
    Val sym_by_name(const char* name);

    // ---- statements ----
    void stmt(uint32_t id, bool tail);
    void loop(const Node& n);
    void do_loop(const Node& n);
    void ret(const Node& n, bool tail);
    void inline_body(uint32_t body, const Val* retv);

    bool run(const LowerIn& in);
    void prologue();
    void epilogue();
};

uint32_t list_at(const Shader& sh, const Node& n, uint32_t i) { return sh.lists[n.b + i]; }

bool Lower::pure(uint32_t id) const {
    if (id == kNone) return true;
    const Node& n = sh.nodes[id];
    switch (n.kind) {
    case NK::kConst: case NK::kVar: return true;
    case NK::kAssign: case NK::kCall: return false;
    case NK::kUnary: return n.op != kPreInc && n.op != kPreDec && n.op != kPostInc && n.op != kPostDec && pure(n.a);
    case NK::kIndex: return pure(n.a) && pure(n.b);
    case NK::kField: case NK::kSwizzle: return pure(n.a);
    case NK::kIntrin: case NK::kCtor:
        for (uint32_t i = 0; i < n.c; ++i)
            if (!pure(list_at(sh, n, i))) return false;
        return true;
    default: return pure(n.a) && pure(n.b) && pure(n.c);
    }
}

bool Lower::reads_writable_global(uint32_t id) const {
    if (id == kNone) return false;
    const Node& n = sh.nodes[id];
    switch (n.kind) {
    case NK::kConst: return false;
    case NK::kVar: {
        const Symbol& s = sh.syms[n.a];
        return (s.flags & kSymGlobal) && s.qual != Qual::kUniform && s.qual != Qual::kAttribute &&
               !(s.flags & kSymReadOnly) && !(s.qual == Qual::kVarying && sh.stage == Stage::kFragment);
    }
    case NK::kField: case NK::kSwizzle: return reads_writable_global(n.a);
    case NK::kCall: case NK::kIntrin: case NK::kCtor:
        for (uint32_t i = 0; i < n.c; ++i)
            if (reads_writable_global(list_at(sh, n, i))) return true;
        return false;
    default: return reads_writable_global(n.a) || reads_writable_global(n.b) || reads_writable_global(n.c);
    }
}

Val Lower::compare(const Val& a0, const Val& b0, bool eq) {
    Vec<SlotDesc> sl;
    slot_list(sh, a0.t, sl);
    Val acc;
    for (uint32_t k = 0; k < sl.size(); ++k) {
        Val a = a0, b = b0;
        const uint8_t n = sl[k].n;
        const Op op = sl[k].base == Base::kFloat ? Op::kSeq : Op::kIEq;
        Val e = tmp(mk(Base::kBool, n));
        if (op == Op::kIEq) a = plain(a), b = plain(b);
        Src sa = src(a, k), sb = src(b, k);
        Val na, nb;
        if (sl[k].base == Base::kBool && a.file == File::kConst) {
            na = tmp(mk(Base::kBool, n));
            emit(Op::kINe, dst(na, 0, mask_n(n)), sa, src(iimm(0)));
            sa = src(na);
        }
        if (sl[k].base == Base::kBool && b.file == File::kConst) {
            nb = tmp(mk(Base::kBool, n));
            emit(Op::kINe, dst(nb, 0, mask_n(n)), sb, src(iimm(0)));
            sb = src(nb);
        }
        emit(op, dst(e, 0, mask_n(n)), sa, sb);
        Val r = reduce(e, Op::kAnd);
        if (!k) acc = r;
        else acc = alu(Op::kAnd, mk(Base::kBool), acc, r);
    }
    if (!eq) acc = alu(Op::kNot, mk(Base::kBool), acc);
    return acc;
}

Val Lower::binary(uint8_t op, const Val& a, const Val& b, const Type& rt) {
    const bool fl = a.t.base == Base::kFloat;
    switch (op) {
    case kAdd: return alu(fl ? Op::kAdd : Op::kIAdd, rt, a, b);
    case kSub: return fl ? alu(Op::kAdd, rt, a, neg(b)) : alu(Op::kISub, rt, a, b);
    case kDiv: return alu(fl ? Op::kDiv : Op::kIDiv, rt, a, b);
    case kMul:
        if (!fl) return alu(Op::kIMul, rt, a, b);
        if (a.t.matrix() && b.t.matrix()) {
            Val r = tmp(rt);
            for (uint8_t j = 0; j < b.t.cols; ++j) {
                Val bj = b;
                static_index(bj, j);
                for (uint8_t k = 0; k < a.t.cols; ++k) {
                    Val ak = a;
                    static_index(ak, k);
                    if (!k) emit(Op::kMul, dst(r, j, mask_n(rt.rows)), src(ak), src(bcast(comp(bj, 0), 4)));
                    else emit(Op::kMad, dst(r, j, mask_n(rt.rows)), src(ak), src(bcast(comp(bj, k), 4)), src(with_type(r, rt), j));
                }
            }
            return r;
        }
        if (a.t.matrix() && b.t.vector()) {
            Val r = tmp(rt);
            for (uint8_t k = 0; k < a.t.cols; ++k) {
                Val ak = a;
                static_index(ak, k);
                if (!k) emit(Op::kMul, dst(r, 0, mask_n(rt.rows)), src(ak), src(comp(b, 0)));
                else emit(Op::kMad, dst(r, 0, mask_n(rt.rows)), src(ak), src(comp(b, k)), src(r));
            }
            return r;
        }
        if (a.t.vector() && b.t.matrix()) {
            Val r = tmp(rt);
            const Op dp = a.t.rows == 2 ? Op::kDp2 : a.t.rows == 3 ? Op::kDp3 : Op::kDp4;
            for (uint8_t j = 0; j < b.t.cols; ++j) {
                Val bj = b;
                static_index(bj, j);
                emit(dp, dst(r, 0, static_cast<uint8_t>(1u << j)), src(a), src(bj));
            }
            return r;
        }
        return alu(Op::kMul, rt, a, b);
    case kLt: return alu(fl ? Op::kSlt : Op::kILt, rt, a, b);
    case kGt: return fl ? alu(Op::kSgt, rt, a, b) : alu(Op::kILt, rt, b, a);
    case kLe: return fl ? alu(Op::kSle, rt, a, b) : alu(Op::kIGe, rt, b, a);
    case kGe: return alu(fl ? Op::kSge : Op::kIGe, rt, a, b);
    case kEq: return compare(a, b, true);
    case kNe: return compare(a, b, false);
    case kXor: return alu(Op::kXor, rt, a, b);
    default: fail("internal error: bad binary operator"); return a;
    }
}

Val Lower::assign(const Node& n, bool want) {
    const Val d = ref(n.a);
    Val v = expr(n.b);
    if (n.op != kAssignOp) v = binary(n.op, load(d), v, n.type);
    store(d, v);
    (void)want;
    return v;
}

Val Lower::incdec(const Node& n, bool want) {
    const Val d = ref(n.a);
    Val cur = load(d);
    const bool post = (n.op == kPostInc || n.op == kPostDec) && want;
    if (post) cur = materialize(cur);
    const bool inc = n.op == kPreInc || n.op == kPostInc;
    const Val one = n.type.base == Base::kFloat ? fimm(inc ? 1.0f : -1.0f) : iimm(inc ? 1 : -1);
    const Val v = alu(n.type.base == Base::kFloat ? Op::kAdd : Op::kIAdd, n.type, cur, one);
    store(d, v);
    return post ? cur : v;
}

Val Lower::ctor(const Node& n) {
    const Type t = n.type;
    if (!basic(t) && !t.matrix()) {
        Val r = tmp(t);
        uint32_t off = 0;
        for (uint32_t i = 0; i < n.c; ++i) {
            const Val a = expr(list_at(sh, n, i));
            Val d = r;
            d.index += off, d.t = a.t, d.fresh = false;
            copy(d, a);
            off += slots(sh, a.t);
        }
        return r;
    }
    // Convert each argument to the target base type, then gather components
    Vec<Val> args;
    for (uint32_t i = 0; i < n.c; ++i) args.push(convert(load(expr(list_at(sh, n, i))), t.base));
    const Val a0 = args[0];
    if (t.scalar()) return with_type(comp(a0, 0), t);
    if (args.size() == 1 && a0.t.scalar()) {
        if (!t.matrix()) return with_type(bcast(a0, t.rows), t);
        Val r = tmp(t);
        for (uint8_t j = 0; j < t.cols; ++j) {
            uint32_t e[4] = {0, 0, 0, 0};
            e[j < 4 ? j : 0] = j < t.rows ? f2u(1.0f) : 0;
            emit(Op::kMul, dst(r, j, mask_n(t.rows)), src(bcast(a0, 4)), src(vimm(e, 4, Base::kFloat)));
        }
        return r;
    }
    if (args.size() == 1 && a0.t.matrix() && t.matrix()) {
        Val r = tmp(t);
        for (uint8_t j = 0; j < t.cols; ++j) {
            uint32_t e[4] = {0, 0, 0, 0};
            if (j < 4) e[j] = f2u(1.0f);
            const uint8_t rows = a0.t.rows < t.rows ? a0.t.rows : t.rows;
            if (j >= a0.t.cols || rows < t.rows) emit(Op::kMov, dst(r, j, mask_n(t.rows)), src(vimm(e, 4, Base::kFloat)));
            if (j < a0.t.cols) {
                Val c = a0;
                static_index(c, j);
                mov(dst(r, j, mask_n(rows)), c);
            }
        }
        return r;
    }
    // General gather: (argument, slot, component) for every scalar in order
    struct Piece {
        uint32_t arg, slot;
        uint8_t comp;
    };
    Vec<Piece> pieces;
    for (uint32_t i = 0; i < args.size(); ++i) {
        const Type& at = args[i].t;
        for (uint8_t c = 0; c < at.cols; ++c)
            for (uint8_t r = 0; r < at.rows; ++r) pieces.push({i, c, r});
    }
    const uint32_t need = t.rows * t.cols;
    // Single destination slot fed from one source slot: just a swizzle
    if (t.cols == 1) {
        bool one = true;
        for (uint32_t p = 1; p < need; ++p)
            one = one && pieces[p].arg == pieces[0].arg && pieces[p].slot == pieces[0].slot;
        if (one) {
            Val v = args[pieces[0].arg];
            if (v.t.matrix()) static_index(v, pieces[0].slot);
            uint8_t c[4];
            for (uint8_t i = 0; i < 4; ++i) c[i] = swz_comp(v.swz, pieces[i < need ? i : need - 1].comp);
            v.swz = swz(c[0], c[1], c[2], c[3]);
            v.t = t;
            return v;
        }
    }
    Val r = tmp(t);
    for (uint32_t p = 0; p < need;) {
        const uint32_t col = p / t.rows;
        uint32_t q = p;
        uint8_t mask = 0, sw[4] = {0, 0, 0, 0};
        Val sv = args[pieces[p].arg];
        if (sv.t.matrix()) static_index(sv, pieces[p].slot);
        while (q < need && q / t.rows == col && pieces[q].arg == pieces[p].arg && pieces[q].slot == pieces[p].slot) {
            const uint8_t dc = static_cast<uint8_t>(q % t.rows);
            mask |= static_cast<uint8_t>(1u << dc);
            sw[dc] = swz_comp(sv.swz, pieces[q].comp);
            ++q;
        }
        sv.swz = swz(sw[0], sw[1], sw[2], sw[3]);
        mov(dst(r, col, mask), sv);
        p = q;
    }
    return r;
}

Val Lower::sym_by_name(const char* name) {
    for (uint32_t i = 0; i < sh.prelude_syms; ++i)
        if (str_eq(sh.names.str(sh.syms[i].name), name)) return load(var(i));
    fail("internal error: missing built-in");
    return {};
}

// atan(t) for t in [0, 1]: reduction around tan(pi/6), odd series to t^11
Val Lower::atan01(const Val& t) {
    const Type ft = t.t;
    const Val big = alu(Op::kSgt, ft.with(Base::kBool), t, fimm(0.26794919f));
    const Val num = f2(Op::kAdd, t, fimm(-0.57735027f));
    const Val den = alu(Op::kMad, ft, t, fimm(0.57735027f), fimm(1.0f));
    const Val red = f2(Op::kDiv, num, den);
    const Val x = sel(big, red, t);
    const Val z = f2(Op::kMul, x, x);
    constexpr float kC[] = {-1.0f / 11, 1.0f / 9, -1.0f / 7, 1.0f / 5, -1.0f / 3, 1.0f};
    Val p = alu(Op::kMad, ft, z, fimm(kC[0]), fimm(kC[1]));
    for (int i = 2; i < 6; ++i) p = alu(Op::kMad, ft, p, z, fimm(kC[i]));
    p = f2(Op::kMul, p, x);
    const Val off = sel(big, with_type(bcast(fimm(kPi / 6), ft.rows), ft), with_type(bcast(fimm(0.0f), ft.rows), ft));
    return f2(Op::kAdd, p, off);
}

// acos via Abramowitz-Stegun 4.4.46 (|err| < 2e-8)
Val Lower::acos_(const Val& x) {
    const Type ft = x.t;
    Val a = x;
    a.abs = true, a.neg = false;
    constexpr float kC[] = {-0.0012624911f, 0.0066700901f, -0.0170881256f, 0.0308918810f,
                            -0.0501743046f, 0.0889789874f, -0.2145988016f, 1.5707963050f};
    Val p = alu(Op::kMad, ft, a, fimm(kC[0]), fimm(kC[1]));
    for (int i = 2; i < 8; ++i) p = alu(Op::kMad, ft, p, a, fimm(kC[i]));
    const Val s = f1(Op::kSqrt, f2(Op::kAdd, neg(a), fimm(1.0f)));
    const Val r = f2(Op::kMul, s, p);
    const Val ltz = alu(Op::kSlt, ft.with(Base::kBool), x, fimm(0.0f));
    return sel(ltz, f2(Op::kAdd, neg(r), fimm(kPi)), r);
}

Val Lower::texture(In in, const Val& sv, const Val& c0, const Val* extra) {
    if (sv.samp == kNone) {
        fail("sampler not bound");
        return c0;
    }
    const Samp sk = sv.t.samp;
    const TexTarget tt = samp_target(sk);
    const uint8_t unit = static_cast<uint8_t>(sv.samp);
    m.sampler(unit, tt);
    const bool vs = sh.stage == Stage::kVertex;
    bool proj = in == In::kTexProj || in == In::kTexProjBias || in == In::kTexProjLod;
    const bool bias = in == In::kTexBias || in == In::kTexProjBias;
    bool lod = in == In::kTexLod || in == In::kTexProjLod || (vs && !bias);
    Val c = plain(c0);
    const uint8_t n = c.t.rows;
    // Coordinates of the non-projective form: layout per target, shadow reference after the coordinates
    auto layout = [&](Val v, bool projected_vec4_1d) {
        uint8_t s[4] = {0, 1, 2, 3};
        if (sk == Samp::k1DShadow) s[1] = 2;
        if (projected_vec4_1d) s[3] = 3;
        Val r = v;
        r.swz = swz(swz_comp(v.swz, s[0]), swz_comp(v.swz, s[1]), swz_comp(v.swz, s[2]), swz_comp(v.swz, s[3]));
        return r;
    };
    Op op = Op::kTex;
    Val coord;
    if (proj && !bias && !lod) {
        op = Op::kTxp;
        uint8_t s[4] = {0, 1, 2, 3};
        if (n == 2) s[1] = s[2] = s[3] = 1;                // 1D: (s, q)
        else if (n == 3) s[3] = 2;                         // 2D / rect: (s, t, q)
        if (sk == Samp::k1DShadow) s[1] = 2;               // (s, _, r, q)
        coord = c;
        coord.swz = swz(swz_comp(c.swz, s[0]), swz_comp(c.swz, s[1]), swz_comp(c.swz, s[2]), swz_comp(c.swz, s[3]));
    } else if (proj) {
        const Val q = comp(c, static_cast<uint8_t>(n - 1));
        const Val rq = f1(Op::kRcp, q);
        Val d = alu(Op::kMul, c.t, c, rq);
        coord = layout(d, false);
    } else {
        coord = layout(c, false);
    }
    Val r = tmp(mk(Base::kFloat, 4));
    Src extra_src;
    if (bias) op = Op::kTxb, extra_src = src(bcast(plain(*extra), 4));
    else if (lod) op = Op::kTxl, extra_src = src(in == In::kTexLod || in == In::kTexProjLod ? bcast(plain(*extra), 4) : fimm(0.0f));
    Inst& ins = emit(op, dst(r, 0, kMaskAll), src(coord), extra_src);
    ins.unit = unit, ins.target = tt;
    return r;
}

Val Lower::intrin(const Node& n) {
    const In in = static_cast<In>(n.op);
    Val a[3];
    const bool tex = in >= In::kTex && in <= In::kTexProjLod;
    for (uint32_t i = 0; i < n.c && i < 3; ++i) a[i] = tex && i == 0 ? ref(list_at(sh, n, i)) : load(expr(list_at(sh, n, i)));
    const Type rt = n.type;
    const Type bt = rt.with(Base::kBool);
    switch (in) {
    case In::kRadians: return f2(Op::kMul, a[0], fimm(kPi / 180.0f));
    case In::kDegrees: return f2(Op::kMul, a[0], fimm(180.0f / kPi));
    case In::kSin: return f1(Op::kSin, a[0]);
    case In::kCos: return f1(Op::kCos, a[0]);
    case In::kTan: return f2(Op::kDiv, f1(Op::kSin, a[0]), f1(Op::kCos, a[0]));
    case In::kAcos: return acos_(a[0]);
    case In::kAsin: return f2(Op::kAdd, neg(acos_(a[0])), fimm(kPi / 2));
    case In::kAtan: {
        Val ax = a[0];
        ax.abs = true, ax.neg = false;
        const Val t = f2(Op::kDiv, f2(Op::kMin, ax, fimm(1.0f)), f2(Op::kMax, ax, fimm(1.0f)));
        Val p = atan01(t);
        const Val gt = alu(Op::kSgt, bt, ax, fimm(1.0f));
        p = sel(gt, f2(Op::kAdd, neg(p), fimm(kPi / 2)), p);
        return f2(Op::kMul, p, f1(Op::kSign, a[0]));
    }
    case In::kAtan2: {
        Val ay = a[0], ax = a[1];
        ay.abs = ax.abs = true, ay.neg = ax.neg = false;
        const Val t = f2(Op::kDiv, f2(Op::kMin, ax, ay), f2(Op::kMax, ax, ay));
        Val p = atan01(t);
        p = sel(alu(Op::kSgt, bt, ay, ax), f2(Op::kAdd, neg(p), fimm(kPi / 2)), p);
        p = sel(alu(Op::kSlt, bt, a[1], fimm(0.0f)), f2(Op::kAdd, neg(p), fimm(kPi)), p);
        return sel(alu(Op::kSlt, bt, a[0], fimm(0.0f)), f2(Op::kMul, p, fimm(-1.0f)), p);
    }
    case In::kPow: return f2(Op::kPow, a[0], a[1]);
    case In::kExp: return f1(Op::kExp2, f2(Op::kMul, a[0], fimm(1.44269504f)));
    case In::kLog: return f2(Op::kMul, f1(Op::kLog2, a[0]), fimm(0.69314718f));
    case In::kExp2: return f1(Op::kExp2, a[0]);
    case In::kLog2: return f1(Op::kLog2, a[0]);
    case In::kSqrt: return f1(Op::kSqrt, a[0]);
    case In::kInvSqrt: return f1(Op::kRsq, a[0]);
    case In::kAbs: {
        Val v = a[0];
        v.abs = true, v.neg = false, v.fresh = false;
        return v;
    }
    case In::kSign: return f1(Op::kSign, a[0]);
    case In::kFloor: return f1(Op::kFloor, a[0]);
    case In::kCeil: return f1(Op::kCeil, a[0]);
    case In::kFract: return f1(Op::kFract, a[0]);
    case In::kMod: {
        const Val f = f1(Op::kFloor, f2(Op::kDiv, a[0], a[1]));
        return alu(Op::kMad, rt, neg(a[1]), f, a[0]);
    }
    case In::kMin: return alu(Op::kMin, rt, a[0], a[1]);
    case In::kMax: return alu(Op::kMax, rt, a[0], a[1]);
    case In::kClamp: return alu(Op::kMin, rt, alu(Op::kMax, rt, a[0], a[1]), a[2]);
    case In::kMix: return alu(Op::kMad, rt, alu(Op::kAdd, rt, a[1], neg(a[0])), a[2], a[0]);
    case In::kStep: return alu(Op::kAnd, rt, alu(Op::kSge, bt, a[1], a[0]), uimm(f2u(1.0f), mk(Base::kInt)));
    case In::kSmoothstep: {
        const Val num = alu(Op::kAdd, rt, a[2], neg(a[0]));
        const Val den = alu(Op::kAdd, rt, a[1], neg(a[0]));
        Val t = tmp(rt);
        emit(Op::kDiv, dst(t, 0, mask_n(rt.rows)), src(num), src(bcast(den, rt.rows))).dst.sat = true;
        const Val u = alu(Op::kMad, rt, t, fimm(-2.0f), fimm(3.0f));
        return alu(Op::kMul, rt, alu(Op::kMul, rt, t, t), u);
    }
    case In::kLength:
        if (a[0].t.rows == 1) {
            Val v = a[0];
            v.abs = true, v.neg = false;
            return v;
        }
        return f1(Op::kSqrt, dot(a[0], a[0]));
    case In::kDistance: {
        const Val d = f2(Op::kAdd, a[0], neg(a[1]));
        if (d.t.rows == 1) {
            Val v = d;
            v.abs = true;
            return v;
        }
        return f1(Op::kSqrt, dot(d, d));
    }
    case In::kDot: return dot(a[0], a[1]);
    case In::kCross: {
        Val ax = a[0], bx = a[1];
        auto sw = [](Val v, uint8_t x, uint8_t y, uint8_t z) {
            v.swz = swz(swz_comp(v.swz, x), swz_comp(v.swz, y), swz_comp(v.swz, z), swz_comp(v.swz, z));
            return v;
        };
        const Val t = alu(Op::kMul, rt, sw(ax, 2, 0, 1), sw(bx, 1, 2, 0));
        return alu(Op::kMad, rt, sw(ax, 1, 2, 0), sw(bx, 2, 0, 1), neg(t));
    }
    case In::kNormalize:
        if (a[0].t.rows == 1) return f1(Op::kSign, a[0]);
        return f2(Op::kMul, a[0], f1(Op::kRsq, dot(a[0], a[0])));
    case In::kFtransform:
        return binary(kMul, sym_by_name("gl_ModelViewProjectionMatrix"), sym_by_name("gl_Vertex"), rt);
    case In::kFaceforward: {
        const Val d = dot(a[2], a[1]);
        const Val s = sel(alu(Op::kSlt, mk(Base::kBool), d, fimm(0.0f)), fimm(1.0f), fimm(-1.0f));
        return alu(Op::kMul, rt, a[0], s);
    }
    case In::kReflect: {
        const Val d = dot(a[1], a[0]);
        const Val d2 = f2(Op::kAdd, d, d);
        return alu(Op::kMad, rt, neg(d2), a[1], a[0]);
    }
    case In::kRefract: {
        const Val d = dot(a[1], a[0]);
        const Val t1 = alu(Op::kMad, mk(Base::kFloat), neg(d), d, fimm(1.0f));
        const Val k = f2(Op::kAdd, neg(f2(Op::kMul, f2(Op::kMul, a[2], a[2]), t1)), fimm(1.0f));
        const Val f = alu(Op::kMad, mk(Base::kFloat), a[2], d, f1(Op::kSqrt, k));
        Val r = alu(Op::kMul, rt, a[0], a[2]);
        r = alu(Op::kMad, rt, neg(f), a[1], r);
        return sel(alu(Op::kSlt, mk(Base::kBool), k, fimm(0.0f)), with_type(bcast(fimm(0.0f), rt.rows), rt), r);
    }
    case In::kMatrixCompMult: return alu(Op::kMul, rt, a[0], a[1]);
    case In::kOuterProduct: {
        Val r = tmp(rt);
        for (uint8_t j = 0; j < rt.cols; ++j) emit(Op::kMul, dst(r, j, mask_n(rt.rows)), src(a[0]), src(comp(a[1], j)));
        return r;
    }
    case In::kTranspose: {
        Val r = tmp(rt);
        const Val mt = plain(a[0]);
        for (uint8_t i = 0; i < rt.cols; ++i)
            for (uint8_t j = 0; j < rt.rows; ++j) {
                Val c = mt;
                static_index(c, j);
                emit(Op::kMov, dst(r, i, static_cast<uint8_t>(1u << j)), src(bcast(comp(c, i), 4)));
            }
        return r;
    }
    case In::kLessThan: return binary(kLt, a[0], a[1], rt);
    case In::kLessThanEqual: return binary(kLe, a[0], a[1], rt);
    case In::kGreaterThan: return binary(kGt, a[0], a[1], rt);
    case In::kGreaterThanEqual: return binary(kGe, a[0], a[1], rt);
    case In::kEqual:
    case In::kNotEqual: {
        const bool eq = in == In::kEqual;
        if (a[0].t.base == Base::kFloat) return alu(eq ? Op::kSeq : Op::kSne, rt, a[0], a[1]);
        return alu(eq ? Op::kIEq : Op::kINe, rt, a[0], a[1]);
    }
    case In::kAny: return reduce(a[0], Op::kOr);
    case In::kAll: return reduce(a[0], Op::kAnd);
    case In::kNot: return alu(Op::kNot, rt, a[0]);
    case In::kDFdx: return f1(Op::kDdx, a[0]);
    case In::kDFdy: return f1(Op::kDdy, a[0]);
    case In::kFwidth: {
        Val x = f1(Op::kDdx, a[0]), y = f1(Op::kDdy, a[0]);
        x.abs = y.abs = true;
        return f2(Op::kAdd, x, y);
    }
    case In::kNoise1: case In::kNoise2: case In::kNoise3: case In::kNoise4:
        return with_type(bcast(fimm(0.0f), rt.rows), rt);
    default: return texture(in, a[0], a[1], n.c > 2 ? &a[2] : nullptr);
    }
}

Val Lower::call(const Node& n) {
    const Function& fn = sh.fns[n.a];
    if (fn.body == kNone) {
        Str s;
        s << "function '" << sh.names.str(fn.name) << "' is declared but not defined";
        fail(s.c_str());
        return {};
    }
    Vec<Val> av;
    Vec<Val> outs;
    for (uint32_t i = 0; i < n.c; ++i) {
        const uint32_t ps = sh.lists[fn.params + i];
        const Qual q = sh.syms[ps].qual;
        const uint32_t an = list_at(sh, n, i);
        av.push(q == Qual::kOut || q == Qual::kInout ? ref(an) : expr(an));
    }
    for (uint32_t i = 0; i < n.c; ++i) {
        const uint32_t ps = sh.lists[fn.params + i];
        const Symbol& p = sh.syms[ps];
        const Val v = av[i];
        if (p.qual == Qual::kOut || p.qual == Qual::kInout) {
            Val t = tmp(p.type);
            if (p.qual == Qual::kInout) copy(t, load(v));
            bind(ps, t);
            continue;
        }
        const bool direct = !(p.flags & kSymWritten) && v.dyn == kNone &&
                            !((fn.flags & kFnWritesGlobals) && reads_writable_global(list_at(sh, n, i)));
        if (direct || p.type.base == Base::kSampler || has_sampler(sh, p.type)) {
            bind(ps, v);
        } else {
            Val t = tmp(p.type);
            copy(t, load(v));
            bind(ps, t);
        }
    }
    Val r;
    const bool has = fn.ret.base != Base::kVoid;
    if (has) r = tmp(fn.ret);
    inline_body(fn.body, has ? &r : nullptr);
    for (uint32_t i = 0; i < n.c; ++i) {
        const uint32_t ps = sh.lists[fn.params + i];
        const Symbol& p = sh.syms[ps];
        if (p.qual != Qual::kOut && p.qual != Qual::kInout) continue;
        Val v = vars[ps];
        v.fresh = false;
        if (v.t.base != av[i].t.base && basic(v.t)) v = convert(v, av[i].t.base);
        store(av[i], v);
    }
    r.fresh = true;
    return r;
}

Val Lower::expr(uint32_t id) {
    const Node n = sh.nodes[id];
    switch (n.kind) {
    case NK::kConst: return constant(n);
    case NK::kVar: case NK::kIndex: case NK::kField: case NK::kSwizzle: return load(ref(id));
    case NK::kUnary:
        if (n.op == kNeg) {
            Val v = load(expr(n.a));
            if (n.type.base == Base::kFloat) {
                v.neg = !v.neg;
                v.fresh = false;
                return v;
            }
            return alu(Op::kINeg, n.type, v);
        }
        if (n.op == kNot) return alu(Op::kNot, n.type, load(expr(n.a)));
        return incdec(n, true);
    case NK::kBinary: return binary(n.op, load(expr(n.a)), load(expr(n.b)), n.type);
    case NK::kAssign: return assign(n, true);
    case NK::kComma: expr_void(n.a); return expr(n.b);
    case NK::kAnd:
    case NK::kOr: {
        const bool is_and = n.kind == NK::kAnd;
        const Val a = load(expr(n.a));
        if (pure(n.b)) return alu(is_and ? Op::kAnd : Op::kOr, n.type, a, load(expr(n.b)));
        Val r = tmp(mk(Base::kBool));
        emit(Op::kMov, dst(r, 0, 1), src(plain(a)));
        emit(Op::kIf, {}, src(bcast(r, 4)));
        if (!is_and) emit(Op::kElse, {});
        const Val b = load(expr(n.b));
        emit(Op::kMov, dst(r, 0, 1), src(plain(b)));
        emit(Op::kEndIf, {});
        return r;
    }
    case NK::kCond: {
        const Val c = load(expr(n.a));
        if (c.file == File::kImm) {
            const uint32_t cv = c.cv != kNone ? sh.consts[c.cv] : m.imm[c.index * 4];
            return expr(cv ? n.b : n.c);
        }
        if (pure(n.b) && pure(n.c)) return sel(c, load(expr(n.b)), load(expr(n.c)));
        Val r = tmp(n.type);
        emit(Op::kIf, {}, src(bcast(plain(c), 4)));
        copy(r, load(expr(n.b)));
        emit(Op::kElse, {});
        copy(r, load(expr(n.c)));
        emit(Op::kEndIf, {});
        return r;
    }
    case NK::kCall: return call(n);
    case NK::kIntrin: return intrin(n);
    case NK::kCtor: return ctor(n);
    default: fail("internal error: unexpected node in expression"); return {};
    }
}

void Lower::expr_void(uint32_t id) {
    const Node n = sh.nodes[id];
    if (n.kind == NK::kUnary && n.op != kNeg && n.op != kNot) incdec(n, false);
    else if (n.kind == NK::kAssign) assign(n, false);
    else if (n.kind == NK::kComma) expr_void(n.a), expr_void(n.b);
    else if (!pure(id)) expr(id);
}

// Returns outside tail position need a wrapper loop to jump out of an inlined body
void scan_returns(const Shader& sh, uint32_t id, bool tail, bool& nontail) {
    if (id == kNone) return;
    const Node& n = sh.nodes[id];
    switch (n.kind) {
    case NK::kReturn:
        if (!tail) nontail = true;
        break;
    case NK::kBlock:
        for (uint32_t i = 0; i < n.c; ++i) scan_returns(sh, list_at(sh, n, i), tail && i + 1 == n.c, nontail);
        break;
    case NK::kIf:
        scan_returns(sh, n.b, tail, nontail);
        scan_returns(sh, n.c, tail, nontail);
        break;
    case NK::kFor: scan_returns(sh, n.d, false, nontail); break;
    case NK::kDo: scan_returns(sh, n.a, false, nontail); break;
    default: break;
    }
}

bool has_continue(const Shader& sh, uint32_t id) {
    if (id == kNone) return false;
    const Node& n = sh.nodes[id];
    switch (n.kind) {
    case NK::kCont: return true;
    case NK::kBlock:
        for (uint32_t i = 0; i < n.c; ++i)
            if (has_continue(sh, list_at(sh, n, i))) return true;
        return false;
    case NK::kIf: return has_continue(sh, n.b) || has_continue(sh, n.c);
    default: return false;
    }
}

void Lower::inline_body(uint32_t body, const Val* retv) {
    FnCtx c;
    if (retv) c.ret = *retv, c.has_ret = true;
    bool nontail = false;
    scan_returns(sh, body, true, nontail);
    c.wrapper = nontail;
    c.depth = loop_depth;
    if (c.wrapper) {
        Val f = tmp(mk(Base::kBool));
        emit(Op::kMov, dst(f, 0, 1), src(iimm(0)));
        c.flag = f.index;
        emit(Op::kLoop, {});
    }
    fns.push(c);
    stmt(body, true);
    fns.pop();
    if (c.wrapper) {
        emit(Op::kBreak, {});
        emit(Op::kEndLoop, {});
    }
}

void Lower::ret(const Node& n, bool tail) {
    FnCtx& c = fns.back();
    if (n.a != kNone && c.has_ret) store(c.ret, load(expr(n.a)));
    if (tail) return;
    if (loop_depth > c.depth) {
        emit(Op::kMov, dst(Val{.t = mk(Base::kBool), .file = File::kTemp, .index = c.flag}, 0, 1), src(iimm(-1)));
        ++c.loop_returns;
    }
    emit(Op::kBreak, {});
}

// for / while: init; LOOP { [step unless first]; if (!cond) break; body; [step] } with continue-safe stepping
void Lower::loop(const Node& n) {
    if (n.a != kNone) stmt(n.a, false);
    const bool cont = has_continue(sh, n.d);
    const bool step_first = cont && n.c != kNone;
    Val first;
    if (step_first) {
        first = tmp(mk(Base::kBool));
        emit(Op::kMov, dst(first, 0, 1), src(iimm(-1)));
    }
    const uint32_t returns = fns.empty() ? 0 : fns.back().loop_returns;
    emit(Op::kLoop, {});
    ++loop_depth;
    if (step_first) {
        emit(Op::kIf, {}, src(bcast(first, 4)));
        emit(Op::kElse, {});
        expr_void(n.c);
        emit(Op::kEndIf, {});
        emit(Op::kMov, dst(first, 0, 1), src(iimm(0)));
    }
    if (n.b != kNone) {
        Val c;
        if (sh.nodes[n.b].kind == NK::kDecl) {
            stmt(n.b, false);
            c = load(var(sh.nodes[n.b].a));
        } else {
            c = load(expr(n.b));
        }
        if (!(c.file == File::kImm && (c.cv != kNone ? sh.consts[c.cv] : m.imm[c.index * 4]))) {
            emit(Op::kIf, {}, src(bcast(plain(c), 4)));
            emit(Op::kElse, {});
            emit(Op::kBreak, {});
            emit(Op::kEndIf, {});
        }
    }
    stmt(n.d, false);
    if (!step_first && n.c != kNone) expr_void(n.c);
    --loop_depth;
    emit(Op::kEndLoop, {});
    if (!fns.empty() && fns.back().loop_returns != returns && loop_depth >= fns.back().depth) {
        emit(Op::kIf, {}, src(Val{.t = mk(Base::kBool), .file = File::kTemp, .swz = swz_rep(0), .index = fns.back().flag}));
        emit(Op::kBreak, {});
        emit(Op::kEndIf, {});
    }
}

void Lower::do_loop(const Node& n) {
    const bool cont = has_continue(sh, n.a);
    Val first;
    if (cont) {
        first = tmp(mk(Base::kBool));
        emit(Op::kMov, dst(first, 0, 1), src(iimm(-1)));
    }
    const uint32_t returns = fns.empty() ? 0 : fns.back().loop_returns;
    emit(Op::kLoop, {});
    ++loop_depth;
    auto test = [&]() {
        const Val c = load(expr(n.b));
        emit(Op::kIf, {}, src(bcast(plain(c), 4)));
        emit(Op::kElse, {});
        emit(Op::kBreak, {});
        emit(Op::kEndIf, {});
    };
    if (cont) {
        emit(Op::kIf, {}, src(bcast(first, 4)));
        emit(Op::kElse, {});
        test();
        emit(Op::kEndIf, {});
        emit(Op::kMov, dst(first, 0, 1), src(iimm(0)));
    }
    stmt(n.a, false);
    if (!cont) test();
    --loop_depth;
    emit(Op::kEndLoop, {});
    if (!fns.empty() && fns.back().loop_returns != returns && loop_depth >= fns.back().depth) {
        emit(Op::kIf, {}, src(Val{.t = mk(Base::kBool), .file = File::kTemp, .swz = swz_rep(0), .index = fns.back().flag}));
        emit(Op::kBreak, {});
        emit(Op::kEndIf, {});
    }
}

void Lower::stmt(uint32_t id, bool tail) {
    if (id == kNone || !ok) return;
    const Node n = sh.nodes[id];
    switch (n.kind) {
    case NK::kBlock:
        for (uint32_t i = 0; i < n.c; ++i) stmt(list_at(sh, n, i), tail && i + 1 == n.c);
        break;
    case NK::kDecl: {
        const Type t = sh.syms[n.a].type;
        if (n.b == kNone) {
            bind(n.a, tmp(t));
            break;
        }
        Val v = load(expr(n.b));
        bool ident = true;
        if (basic(t))
            for (uint8_t c = 0; c < t.rows; ++c) ident = ident && swz_comp(v.swz, c) == c;
        if (v.fresh && v.file == File::kTemp && !v.neg && !v.abs && v.rel == kNoRel && v.dyn == kNone && ident &&
            v.t == t) {
            bind(n.a, v);
        } else {
            Val d = tmp(t);
            copy(d, v);
            bind(n.a, d);
        }
        break;
    }
    case NK::kExpr: expr_void(n.a); break;
    case NK::kIf: {
        const Val c = load(expr(n.a));
        if (c.file == File::kImm) {
            const uint32_t cv = c.cv != kNone ? sh.consts[c.cv] : m.imm[c.index * 4];
            stmt(cv ? n.b : n.c, tail);
            break;
        }
        emit(Op::kIf, {}, src(bcast(plain(c), 4)));
        stmt(n.b, tail);
        if (n.c != kNone) {
            emit(Op::kElse, {});
            stmt(n.c, tail);
        }
        emit(Op::kEndIf, {});
        break;
    }
    case NK::kFor: loop(n); break;
    case NK::kDo: do_loop(n); break;
    case NK::kBreak: emit(Op::kBreak, {}); break;
    case NK::kCont: emit(Op::kCont, {}); break;
    case NK::kReturn: ret(n, tail); break;
    case NK::kDiscard: emit(Op::kKill, {}); break;
    default: fail("internal error: unexpected statement"); break;
    }
}

// ---- I/O allocation for linked shaders ----

Sem out_sem(Bi bi, uint8_t& idx) {
    idx = 0;
    switch (bi) {
    case Bi::kPosition: return Sem::kPosition;
    case Bi::kPointSize: return Sem::kPointSize;
    case Bi::kFrontColor: return Sem::kColor;
    case Bi::kFrontSecondaryColor: idx = 1; return Sem::kColor;
    case Bi::kBackColor: return Sem::kBackColor;
    case Bi::kBackSecondaryColor: idx = 1; return Sem::kBackColor;
    case Bi::kTexCoord: return Sem::kTexCoord;
    case Bi::kFogFragCoord: return Sem::kFog;
    case Bi::kFragCoord: return Sem::kFragCoord;
    case Bi::kFrontFacing: return Sem::kFrontFace;
    case Bi::kPointCoord: return Sem::kPointCoord;
    case Bi::kFragColor: case Bi::kFragData: return Sem::kColor;
    case Bi::kFragDepth: return Sem::kDepth;
    case Bi::kColor: return Sem::kColor;
    case Bi::kSecondaryColor: idx = 1; return Sem::kColor;
    default: return Sem::kGeneric;
    }
}

void Lower::prologue() {
    const bool vs = sh.stage == Stage::kVertex;
    const uint32_t ns = static_cast<uint32_t>(sh.syms.size());
    for (uint32_t i = 0; i < ns && ok; ++i) {
        const Symbol& s = sh.syms[i];
        if (!(uses[i].flags & kSymUsed) || !(s.flags & kSymGlobal || s.flags & kSymBuiltin)) continue;
        const Type t = eff_type(i);
        const uint32_t nslots = slots(sh, t);
        const uint8_t rmask = mask_n(t.rows);
        const bool dyn = uses[i].flags & kSymDynIndex;
        Val v;
        v.t = t;
        if (vs && (s.qual == Qual::kAttribute || s.bi == Bi::kAttrib)) {
            const uint32_t loc = links[i].slot;
            v.file = File::kInput;
            for (uint32_t k = 0; k < nslots; ++k) {
                const uint32_t idx = m.input(Sem::kGeneric, static_cast<uint8_t>(loc + k), Interp::kSmooth, rmask);
                if (!k) v.index = idx;
                else if (idx != v.index + k) fail("internal error: attribute inputs not contiguous");
            }
            bind(i, v);
            continue;
        }
        const bool user_var = s.qual == Qual::kVarying && s.bi == Bi::kNone;
        const bool special = s.bi != Bi::kNone && s.bi != Bi::kState && s.bi != Bi::kAttrib && s.bi != Bi::kClipVertex;
        if (!user_var && !special) continue;
        if (user_var && links[i].slot == kNone) {
            if (!vs) fail("internal error: unlinked varying");
            continue;
        }
        uint8_t sidx = 0;
        const Sem sem = user_var ? Sem::kGeneric : out_sem(s.bi, sidx);
        const uint32_t base = user_var ? links[i].slot : sidx;
        const bool output = vs || s.bi == Bi::kFragColor || s.bi == Bi::kFragData || s.bi == Bi::kFragDepth;
        uint32_t first = 0;
        for (uint32_t k = 0; k < nslots; ++k) {
            uint32_t idx;
            if (output) {
                idx = m.output(sem, static_cast<uint8_t>(base + k), rmask);
            } else {
                idx = m.input(sem, static_cast<uint8_t>(base + k), Interp::kSmooth, rmask);
                if (s.flags & kSymCentroid) m.inputs[idx].centroid = true;
            }
            if (!k) first = idx;
            else if (idx != first + k) fail("internal error: varying slots not contiguous");
        }
        v.file = output ? File::kOutput : File::kInput, v.index = first;
        if (dyn) {
            Val t2 = tmp(t);
            declare_array(t2.index);
            if (output) shadows.push({t2, first, nslots, rmask});
            else copy(t2, v);
            v = t2;
        }
        bind(i, v);
    }
}

void Lower::epilogue() {
    for (const Shadow& s : shadows)
        for (uint32_t k = 0; k < s.slots; ++k) emit(Op::kMov, odst(s.out + k, s.mask), src(s.tmp, k));
    if (sh.stage != Stage::kVertex) return;
    for (uint32_t i = 0; i < sh.prelude_syms; ++i) {
        if (sh.syms[i].bi != Bi::kClipVertex || !(uses[i].flags & kSymWritten)) continue;
        const Val cv = var(i);
        Val planes = sym_by_name("gl_ClipPlane");
        const uint32_t np = planes.t.array > 8 ? 8 : static_cast<uint32_t>(planes.t.array);
        const uint32_t o0 = m.output(Sem::kClipDist, 0), o1 = np > 4 ? m.output(Sem::kClipDist, 1) : 0;
        for (uint32_t p = 0; p < np; ++p) {
            Val pl = planes;
            static_index(pl, p);
            emit(Op::kDp4, odst(p < 4 ? o0 : o1, static_cast<uint8_t>(1u << (p & 3))), src(cv), src(pl));
        }
    }
}

bool Lower::run(const LowerIn& in) {
    links = in.links;
    log = in.log;
    cbuf_vec4s = in.cbuf_vec4s;
    m.stage = sh.stage;
    vars.resize(sh.syms.size());
    bound.resize(sh.syms.size());
    Vec<uint8_t> fu;
    collect_uses(sh, uses, fu);
    if (cbuf_vec4s) m.cbuf(0, cbuf_vec4s);
    prologue();
    for (uint32_t d : sh.inits) stmt(d, false);
    if (sh.main == kNone || sh.fns[sh.main].body == kNone) {
        fail("missing main() function");
        return false;
    }
    inline_body(sh.fns[sh.main].body, nullptr);
    epilogue();
    if (m.stage == Stage::kFragment) {
        bool kill = false, depth = false;
        for (const Inst& i : m.code) kill |= i.op == Op::kKill;
        for (const Io& o : m.outputs) depth |= o.sem == Sem::kDepth;
        m.early_depth = !kill && !depth;
        m.color0_all = (sh.flags & kShFragColor) != 0;
    }
    if (m.failed()) fail("out of memory");
    return ok;
}

// ---- static use analysis ----

struct UseWalk {
    const Shader& sh;
    Vec<Use>& u;
    Vec<uint8_t>& fv;

    void mark_name(const char* nm, uint16_t f) {
        for (uint32_t i = 0; i < sh.prelude_syms; ++i)
            if (str_eq(sh.names.str(sh.syms[i].name), nm)) u[i].flags |= f;
    }
    void expr(uint32_t id, bool write) {
        if (id == kNone) return;
        const Node& n = sh.nodes[id];
        switch (n.kind) {
        case NK::kConst: return;
        case NK::kVar: u[n.a].flags |= static_cast<uint16_t>(kSymUsed | (write ? kSymWritten : 0)); return;
        case NK::kIndex: {
            uint32_t r = n.a;
            while (sh.nodes[r].kind == NK::kIndex || sh.nodes[r].kind == NK::kField || sh.nodes[r].kind == NK::kSwizzle)
                r = sh.nodes[r].a;
            if (sh.nodes[r].kind == NK::kVar) {
                Use& x = u[sh.nodes[r].a];
                const Node& in = sh.nodes[n.b];
                if (in.kind != NK::kConst) x.flags |= kSymDynIndex;
                else if (r == n.a && static_cast<int32_t>(sh.consts[in.a]) > x.max_index)
                    x.max_index = static_cast<int32_t>(sh.consts[in.a]);
            }
            expr(n.a, write);
            expr(n.b, false);
            return;
        }
        case NK::kField: case NK::kSwizzle: expr(n.a, write); return;
        case NK::kUnary: expr(n.a, n.op != kNeg && n.op != kNot); return;
        case NK::kAssign: expr(n.a, true), expr(n.b, false); return;
        case NK::kCall: {
            const Function& fn = sh.fns[n.a];
            for (uint32_t i = 0; i < n.c; ++i) {
                const Qual q = sh.syms[sh.lists[fn.params + i]].qual;
                expr(list_at(sh, n, i), q == Qual::kOut || q == Qual::kInout);
            }
            if (!fv[n.a]) {
                fv[n.a] = 1;
                stmt(fn.body);
            }
            return;
        }
        case NK::kIntrin:
            if (static_cast<In>(n.op) == In::kFtransform) {
                mark_name("gl_ModelViewProjectionMatrix", kSymUsed);
                mark_name("gl_Vertex", kSymUsed);
            }
            [[fallthrough]];
        case NK::kCtor:
            for (uint32_t i = 0; i < n.c; ++i) expr(list_at(sh, n, i), false);
            return;
        default: expr(n.a, false), expr(n.b, false), expr(n.c, false); return;
        }
    }
    void stmt(uint32_t id) {
        if (id == kNone) return;
        const Node& n = sh.nodes[id];
        switch (n.kind) {
        case NK::kBlock:
            for (uint32_t i = 0; i < n.c; ++i) stmt(list_at(sh, n, i));
            return;
        case NK::kDecl: expr(n.b, false); return;
        case NK::kExpr: case NK::kReturn: expr(n.a, false); return;
        case NK::kIf: expr(n.a, false), stmt(n.b), stmt(n.c); return;
        case NK::kFor:
            stmt(n.a);
            if (n.b != kNone && sh.nodes[n.b].kind == NK::kDecl) stmt(n.b);
            else expr(n.b, false);
            expr(n.c, false), stmt(n.d);
            return;
        case NK::kDo: stmt(n.a), expr(n.b, false); return;
        default: return;
        }
    }
};

} // namespace

void collect_uses(const Shader& sh, Vec<Use>& uses, Vec<uint8_t>& fn_used) {
    uses.clear();
    uses.resize(sh.syms.size());
    fn_used.clear();
    fn_used.resize(sh.fns.size());
    UseWalk w{sh, uses, fn_used};
    for (uint32_t d : sh.inits) w.stmt(d);
    if (sh.main != kNone) {
        fn_used[sh.main] = 1;
        w.stmt(sh.fns[sh.main].body);
    }
}

bool lower_shader(const LowerIn& in, Module& m) {
    Lower l(*in.sh, m);
    return l.run(in);
}

bool fold_node(Shader& sh, uint32_t id) {
    const Node n = sh.nodes[id];
    auto is_c = [&](uint32_t c) { return c != kNone && sh.nodes[c].kind == NK::kConst && !sh.nodes[c].type.err(); };
    switch (n.kind) {
    case NK::kUnary:
        if ((n.op != kNeg && n.op != kNot) || !is_c(n.a)) return false;
        break;
    case NK::kBinary: if (!is_c(n.a) || !is_c(n.b)) return false; break;
    case NK::kIndex: if (!is_c(n.a) || !is_c(n.b)) return false; break;
    case NK::kField: case NK::kSwizzle: if (!is_c(n.a)) return false; break;
    case NK::kCtor: case NK::kIntrin:
        if (n.kind == NK::kIntrin && !intrin_const_foldable(static_cast<In>(n.op))) return false;
        for (uint32_t i = 0; i < n.c; ++i)
            if (!is_c(sh.lists[n.b + i])) return false;
        break;
    default: return false;
    }
    if (n.type.base == Base::kSampler || has_sampler(sh, n.type)) return false;
    Module m;
    Lower l(sh, m);
    l.vars.resize(sh.syms.size());
    l.bound.resize(sh.syms.size());
    const Val v = l.expr(id);
    if (!l.ok || m.failed()) return false;
    Vec<uint32_t> regs;
    if (!regs.resize(static_cast<size_t>(m.temps) * 4)) return false;
    auto fetch = [&](const Src& s, uint32_t out[4]) {
        const uint32_t* base = s.file == File::kTemp ? &regs[s.index * 4] : &m.imm[s.index * 4];
        for (uint8_t c = 0; c < 4; ++c) {
            uint32_t x = base[swz_comp(s.swizzle, c)];
            if (s.abs) x &= 0x7fffffffu;
            if (s.neg) x ^= 0x80000000u;
            out[c] = x;
        }
    };
    for (const Inst& in : m.code) {
        const OpInfo& oi = op_info(in.op);
        if (in.dst.file != File::kTemp || in.dst.rel != kNoRel) return false;
        uint32_t s[3][4] = {}, r[4];
        for (uint8_t i = 0; i < oi.srcs; ++i) {
            if ((in.src[i].file != File::kTemp && in.src[i].file != File::kImm) || in.src[i].rel != kNoRel) return false;
            Src sm = in.src[i];
            if (oi.cls != OpClass::kF) sm.neg = sm.abs = false;
            fetch(sm, s[i]);
        }
        if (!eval_alu(in, s, r)) return false;
        for (uint8_t c = 0; c < 4; ++c)
            if (in.dst.mask & (1u << c)) regs[in.dst.index * 4 + c] = r[c];
    }
    Vec<SlotDesc> sl;
    slot_list(sh, n.type, sl);
    Vec<uint32_t> outv;
    for (uint32_t k = 0; k < sl.size(); ++k) {
        Src s = l.src(v, k);
        if (s.file != File::kTemp && s.file != File::kImm) return false;
        if (n.type.base != Base::kFloat && sl[k].base != Base::kFloat) s.neg = s.abs = false;
        uint32_t x[4];
        fetch(s, x);
        for (uint8_t c = 0; c < sl[k].n; ++c) outv.push(x[c]);
    }
    const uint32_t off = static_cast<uint32_t>(sh.consts.size());
    sh.consts.append(outv.data(), outv.size());
    Node& d = sh.nodes[id];
    d.kind = NK::kConst, d.a = off, d.b = d.c = d.d = kNone, d.op = 0;
    return !sh.consts.failed();
}

} // namespace gpu::shader::glsl
