// GLSL parser and semantic analysis: declarations, statements, expression typing, overload resolution
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/shader/glsl/internal.h"

namespace gpu::shader::glsl {
namespace {

enum EntKind : uint8_t { kEntVar, kEntStruct, kEntFn };

struct Ent {
    uint32_t name;
    EntKind kind;
    uint32_t id;
};

struct Quals {
    Qual q = Qual::kNone;
    bool invariant = false, centroid = false, prec = false, konst = false;
};

struct Parser {
    Parser(Shader& s, const Vec<Token>& t, const Vec<uint32_t>& e) : sh(s), tk(t), ext(e) {}
    Shader& sh;
    const Vec<Token>& tk;
    const Vec<uint32_t>& ext;
    size_t p = 0;
    bool builtin = false, dead = false, failed = false;
    uint32_t cur_fn = kNone;
    int loops = 0;
    Vec<Ent> ents;
    Vec<uint32_t> marks;
    Vec<uint8_t> precf; // default float precision set, per scope level

    // Token access
    const Token& cur() const { return tk[p]; }
    const Token& la(size_t k) const { return tk[p + k < tk.size() ? p + k : tk.size() - 1]; }
    bool is(T k) const { return tk[p].kind == k; }
    bool accept(T k) {
        if (!is(k) || dead) return false;
        ++p;
        return true;
    }
    void advance() {
        if (p + 1 < tk.size()) ++p;
    }

    // Diagnostics
    void error_at(uint32_t file, uint32_t line, uint32_t col, const char* m) {
        diag(sh.log, true, file, line, col, m);
        failed = true;
    }
    void error(const Token& t, const char* m) { error_at(t.file, t.line, t.col, m); }
    void error_n(uint32_t n, const char* m) { error_at(cur().file, sh.nodes[n].line, sh.nodes[n].col, m); }
    void warn(const Token& t, const char* m) { diag(sh.log, false, t.file, t.line, t.col, m); }
    void syntax(const char* what) {
        if (dead) return;
        Str s;
        if (is(T::kReserved)) {
            s << "reserved keyword '" << sh.names.str(cur().val) << "'";
            error(cur(), s.c_str());
            dead = true;
            return;
        }
        if (is(T::kIdent) && !sh.es && sh.version < 120) {
            const char* id = sh.names.str(cur().val);
            if (str_eq(id, "invariant") || str_eq(id, "centroid")) {
                s << "'" << id << "' requires GLSL 1.20";
                error(cur(), s.c_str());
                dead = true;
                return;
            }
        }
        s << "syntax error: " << what;
        if (is(T::kEof)) s << " at end of input";
        else if (is(T::kIdent)) s << " near '" << sh.names.str(cur().val) << "'";
        error(cur(), s.c_str());
        dead = true;
    }
    bool expect(T k, const char* what) {
        if (accept(k)) return true;
        syntax(what);
        return false;
    }
    const char* tname(const Type& t, Str& s) {
        type_str(sh, t, s);
        return s.c_str();
    }
    void type_error(uint32_t n, const char* pre, const Type& a, const char* mid = nullptr, const Type* b = nullptr) {
        Str s, ta, tb;
        s << pre << " '" << tname(a, ta) << "'";
        if (b) s << (mid ? mid : " and ") << "'" << tname(*b, tb) << "'";
        error_n(n, s.c_str());
    }

    // Scopes
    void push_scope() {
        marks.push(static_cast<uint32_t>(ents.size()));
        precf.push(precf.empty() ? 0 : precf.back());
    }
    void pop_scope() {
        ents.resize(marks.back());
        marks.pop();
        precf.pop();
    }
    bool global() const { return marks.size() <= 2; }
    const Ent* lookup(uint32_t name) const {
        for (size_t i = ents.size(); i-- > 0;)
            if (ents[i].name == name) return &ents[i];
        return nullptr;
    }
    const Ent* lookup_local(uint32_t name) const {
        for (size_t i = ents.size(); i-- > marks.back();)
            if (ents[i].name == name) return &ents[i];
        return nullptr;
    }
    void declare(uint32_t name, EntKind k, uint32_t id) { ents.push({name, k, id}); }

    // Nodes
    uint32_t node(NK k, const Type& t, const Token& at, uint32_t a = kNone, uint32_t b = kNone, uint32_t c = kNone,
                  uint32_t d = kNone, uint8_t op = 0) {
        Node n;
        n.kind = k, n.op = op, n.type = t, n.a = a, n.b = b, n.c = c, n.d = d;
        n.line = at.line, n.col = static_cast<uint16_t>(at.col);
        sh.nodes.push(n);
        return static_cast<uint32_t>(sh.nodes.size() - 1);
    }
    uint32_t node_at(NK k, const Type& t, uint32_t at, uint32_t a = kNone, uint32_t b = kNone, uint32_t c = kNone,
                     uint8_t op = 0) {
        Node n;
        n.kind = k, n.op = op, n.type = t, n.a = a, n.b = b, n.c = c;
        n.line = sh.nodes[at].line, n.col = sh.nodes[at].col;
        sh.nodes.push(n);
        return static_cast<uint32_t>(sh.nodes.size() - 1);
    }
    uint32_t err_node(const Token& at) { return node(NK::kConst, err_type(), at); }
    uint32_t list(const Vec<uint32_t>& v) {
        const uint32_t off = static_cast<uint32_t>(sh.lists.size());
        sh.lists.append(v.data(), v.size());
        return off;
    }
    uint32_t cnode(const Type& t, const uint32_t* v, uint32_t n, const Token& at) {
        const uint32_t off = static_cast<uint32_t>(sh.consts.size());
        sh.consts.append(v, n);
        return node(NK::kConst, t, at, off);
    }
    const Type& ty(uint32_t n) const { return sh.nodes[n].type; }
    bool is_const(uint32_t n) const { return sh.nodes[n].kind == NK::kConst && !ty(n).err(); }
    uint32_t cval(uint32_t n, uint32_t i = 0) const { return sh.consts[sh.nodes[n].a + i]; }
    bool erroneous(uint32_t n) const { return ty(n).err(); }

    bool allow_conv() const { return !sh.es && sh.version >= 120; }
    bool can_conv(const Type& from, const Type& to) const {
        return allow_conv() && from.base == Base::kInt && to.base == Base::kFloat && !from.arr() && !to.arr() &&
               from.cols == 1 && to.cols == 1 && from.rows == to.rows;
    }

    uint32_t fold(uint32_t n) {
        if (!failed) fold_node(sh, n);
        return n;
    }
    uint32_t conv(uint32_t n, const Type& to) {
        if (ty(n) == to || erroneous(n)) return n;
        Vec<uint32_t> a;
        a.push(n);
        return fold(node_at(NK::kCtor, to, n, kNone, list(a), 1));
    }

    // Expression typing
    uint32_t sym_ref(uint32_t sid, const Token& at);
    bool lvalue(uint32_t n, bool mark, const char* what);
    uint32_t unary(Uop op, uint32_t a, const Token& at);
    uint32_t binary(Bop op, uint32_t l, uint32_t r, const Token& at);
    Type arith(Bop op, uint32_t& l, uint32_t& r, const Token& at);
    uint32_t logical(T op, uint32_t l, uint32_t r, const Token& at);
    uint32_t assign(Bop op, uint32_t l, uint32_t r, const Token& at);
    uint32_t ternary(uint32_t c, uint32_t a, uint32_t b, const Token& at);
    uint32_t index(uint32_t base, uint32_t idx, const Token& at);
    uint32_t field(uint32_t base, const Token& name);
    uint32_t ctor(const Type& t, Vec<uint32_t>& args, const Token& at);
    uint32_t call(uint32_t name, Vec<uint32_t>& args, const Token& at);
    uint32_t user_call(uint32_t name, Vec<uint32_t>& args, const Token& at);
    void note_index(uint32_t base, uint32_t idx);

    // Grammar
    uint32_t expr();
    uint32_t assignment();
    uint32_t conditional();
    uint32_t binop(int min);
    uint32_t unary_expr();
    uint32_t postfix();
    uint32_t primary();
    void call_args(Vec<uint32_t>& args);
    int32_t const_int(const char* what);

    bool type_start(size_t k = 0) const;
    bool qual_start() const;
    bool parse_quals(Quals& q);
    Type parse_type(bool& prec, bool allow_array = true);
    Type struct_spec();
    Type array_suffix(Type t);
    bool check_prec(const Type& t, bool explicit_prec, const Token& at);

    void external();
    uint32_t declaration(const Quals& q, const Type& t, bool prec, const Token& at);
    uint32_t declarator(const Quals& q, Type t, const Token& name, bool local);
    void function(const Type& ret, const Token& name);
    uint32_t statement(bool new_scope = true);
    uint32_t compound(bool new_scope);
    uint32_t simple_or_decl();
    uint32_t condition();
    bool stmt_is_decl() const;
    void precision_stmt();
    void invariant_stmt();

    void run(bool prelude);
    void finish();
};

// ---- Expression typing ----

uint32_t Parser::sym_ref(uint32_t sid, const Token& at) {
    const Symbol& s = sh.syms[sid];
    if (s.qual == Qual::kConst && s.value != kNone) {
        const uint32_t n = node(NK::kConst, s.type, at, s.value);
        return n;
    }
    return node(NK::kVar, s.type, at, sid);
}

// Validates an l-value and marks written symbols
bool Parser::lvalue(uint32_t n, bool mark, const char* what) {
    const Node nd = sh.nodes[n];
    switch (nd.kind) {
    case NK::kVar: {
        Symbol& s = sh.syms[nd.a];
        const char* why = nullptr;
        if (s.qual == Qual::kConst) why = "constant";
        else if (s.qual == Qual::kUniform) why = "uniform";
        else if (s.qual == Qual::kAttribute) why = "attribute";
        else if (s.qual == Qual::kVarying && sh.stage == Stage::kFragment) why = "fragment shader varying";
        else if (s.flags & kSymReadOnly) why = (s.flags & kSymParam) ? "read-only parameter" : "read-only built-in variable";
        else if (s.type.base == Base::kSampler || has_sampler(sh, s.type)) why = "sampler";
        if (why) {
            Str m;
            m << what << " to " << why << " '" << sh.names.str(s.name) << "'";
            error_n(n, m.c_str());
            return false;
        }
        if (mark) {
            s.flags |= kSymWritten;
            if ((s.flags & kSymGlobal) && cur_fn != kNone) sh.fns[cur_fn].flags |= kFnWritesGlobals;
        }
        return true;
    }
    case NK::kIndex:
    case NK::kField: return lvalue(nd.a, mark, what);
    case NK::kSwizzle: {
        for (uint8_t i = 0; i < nd.op; ++i)
            for (uint8_t j = 0; j < i; ++j)
                if (swz_comp(static_cast<uint8_t>(nd.b), i) == swz_comp(static_cast<uint8_t>(nd.b), j)) {
                    error_n(n, "l-value swizzle contains duplicate components");
                    return false;
                }
        return lvalue(nd.a, mark, what);
    }
    default:
        if (!erroneous(n)) {
            Str m;
            m << what << " requires an l-value";
            error_n(n, m.c_str());
        }
        return false;
    }
}

uint32_t Parser::unary(Uop op, uint32_t a, const Token& at) {
    if (erroneous(a)) return a;
    const Type t = ty(a);
    if (op == kNot) {
        if (t != mk(Base::kBool)) {
            type_error(a, "'!' requires a boolean scalar, found", t);
            return err_node(at);
        }
        return fold(node(NK::kUnary, t, at, a, kNone, kNone, kNone, op));
    }
    if (!t.numeric() || t.arr()) {
        type_error(a, "arithmetic unary operator on", t);
        return err_node(at);
    }
    if (op == kNeg) return fold(node(NK::kUnary, t, at, a, kNone, kNone, kNone, op));
    if (!lvalue(a, true, op == kPreInc || op == kPostInc ? "increment" : "decrement")) return err_node(at);
    return node(NK::kUnary, t, at, a, kNone, kNone, kNone, op);
}

// Result type of + - * / after implicit conversion; converts l/r in place
Type Parser::arith(Bop op, uint32_t& l, uint32_t& r, const Token& at) {
    Type a = ty(l), b = ty(r);
    if (!a.numeric() || !b.numeric() || a.arr() || b.arr()) {
        type_error(l, "invalid operands to arithmetic operator:", a, " and ", &b);
        return err_type();
    }
    (void)at;
    if (a.base != b.base) {
        if (a.base == Base::kInt && allow_conv()) l = conv(l, a = a.with(Base::kFloat));
        else if (b.base == Base::kInt && allow_conv()) r = conv(r, b = b.with(Base::kFloat));
        else {
            type_error(l, "operand types do not match:", a, " and ", &b);
            return err_type();
        }
    }
    if (a.scalar()) return b;
    if (b.scalar()) return a;
    if (op == kMul && (a.matrix() || b.matrix())) {
        if (a.matrix() && b.matrix() && a.cols == b.rows) return mk(Base::kFloat, a.rows, b.cols);
        if (a.vector() && b.matrix() && a.rows == b.rows) return mk(Base::kFloat, b.cols);
        if (a.matrix() && b.vector() && a.cols == b.rows) return mk(Base::kFloat, a.rows);
    } else if (a == b) {
        return a;
    }
    type_error(l, "incompatible operand shapes:", a, " and ", &b);
    return err_type();
}

uint32_t Parser::binary(Bop op, uint32_t l, uint32_t r, const Token& at) {
    if (erroneous(l) || erroneous(r)) return err_node(at);
    Type a = ty(l), b = ty(r);
    if (op == kXor) {
        if (a != mk(Base::kBool) || b != mk(Base::kBool)) {
            type_error(l, "'^^' requires boolean scalars, found", a, " and ", &b);
            return err_node(at);
        }
        return fold(node(NK::kBinary, a, at, l, r, kNone, kNone, op));
    }
    if (op == kEq || op == kNe) {
        if (a.basic() && b.basic() && a.base != b.base && !a.arr() && !b.arr()) {
            if (can_conv(a, b)) l = conv(l, a = b);
            else if (can_conv(b, a)) r = conv(r, b = a);
        }
        if (a != b && !(a.base == Base::kStruct && b.base == Base::kStruct && a == b)) {
            type_error(l, "cannot compare", a, " with ", &b);
            return err_node(at);
        }
        if (a.base == Base::kSampler || has_sampler(sh, a) || a.base == Base::kVoid) {
            type_error(l, "cannot compare values of type", a);
            return err_node(at);
        }
        if (a.arr() && (sh.es || sh.version < 120)) {
            error_n(l, "array comparison requires GLSL 1.20");
            return err_node(at);
        }
        return fold(node(NK::kBinary, mk(Base::kBool), at, l, r, kNone, kNone, op));
    }
    if (op == kLt || op == kGt || op == kLe || op == kGe) {
        if (a.scalar() && b.scalar() && a.numeric() && b.numeric() && a.base != b.base) {
            if (can_conv(a, b)) l = conv(l, a = b);
            else if (can_conv(b, a)) r = conv(r, b = a);
        }
        if (!a.scalar() || !a.numeric() || a != b) {
            type_error(l, "relational operator requires matching int or float scalars, found", a, " and ", &b);
            return err_node(at);
        }
        return fold(node(NK::kBinary, mk(Base::kBool), at, l, r, kNone, kNone, op));
    }
    const Type rt = arith(op, l, r, at);
    if (rt.err()) return err_node(at);
    return fold(node(NK::kBinary, rt, at, l, r, kNone, kNone, op));
}

uint32_t Parser::logical(T op, uint32_t l, uint32_t r, const Token& at) {
    if (erroneous(l) || erroneous(r)) return err_node(at);
    if (ty(l) != mk(Base::kBool) || ty(r) != mk(Base::kBool)) {
        type_error(l, "logical operator requires boolean scalars, found", ty(l), " and ", &ty(r));
        return err_node(at);
    }
    if (is_const(l)) {
        const bool v = cval(l) != 0;
        if (op == T::kAndAnd) return v ? r : l;
        return v ? l : r;
    }
    return node(op == T::kAndAnd ? NK::kAnd : NK::kOr, mk(Base::kBool), at, l, r);
}

uint32_t Parser::assign(Bop op, uint32_t l, uint32_t r, const Token& at) {
    if (erroneous(l) || erroneous(r)) return err_node(at);
    if (!lvalue(l, true, "assignment")) return err_node(at);
    const Type lt = ty(l);
    if (lt.array < 0) {
        error_n(l, "implicitly sized array cannot be assigned");
        return err_node(at);
    }
    if (op != kAssignOp) {
        uint32_t l2 = l;
        const Type rt = arith(op, l2, r, at);
        if (rt.err()) return err_node(at);
        if (rt != lt || l2 != l) {
            type_error(l, "compound assignment result type", rt, " does not match ", &lt);
            return err_node(at);
        }
        return node(NK::kAssign, lt, at, l, r, kNone, kNone, op);
    }
    if (lt.arr() && (sh.es || sh.version < 120)) {
        error_n(l, "array assignment requires GLSL 1.20");
        return err_node(at);
    }
    if (can_conv(ty(r), lt)) r = conv(r, lt);
    if (ty(r) != lt) {
        type_error(r, "cannot assign", ty(r), " to ", &lt);
        return err_node(at);
    }
    return node(NK::kAssign, lt, at, l, r, kNone, kNone, kAssignOp);
}

uint32_t Parser::ternary(uint32_t c, uint32_t a, uint32_t b, const Token& at) {
    if (erroneous(c) || erroneous(a) || erroneous(b)) return err_node(at);
    if (ty(c) != mk(Base::kBool)) {
        type_error(c, "condition of '?:' must be a boolean scalar, found", ty(c));
        return err_node(at);
    }
    if (can_conv(ty(a), ty(b))) a = conv(a, ty(b));
    else if (can_conv(ty(b), ty(a))) b = conv(b, ty(a));
    if (ty(a) != ty(b)) {
        type_error(a, "'?:' branches have different types", ty(a), " and ", &ty(b));
        return err_node(at);
    }
    if (ty(a).base == Base::kSampler || ty(a).base == Base::kVoid ||
        (ty(a).arr() && (sh.es || sh.version < 120))) {
        type_error(a, "invalid '?:' operand type", ty(a));
        return err_node(at);
    }
    if (is_const(c)) return cval(c) ? a : b;
    return node(NK::kCond, ty(a), at, c, a, b);
}

// Tracks constant / dynamic indexing of a variable for array sizing and link-time I/O allocation
void Parser::note_index(uint32_t base, uint32_t idx) {
    uint32_t n = base;
    while (sh.nodes[n].kind == NK::kIndex || sh.nodes[n].kind == NK::kField || sh.nodes[n].kind == NK::kSwizzle)
        n = sh.nodes[n].a;
    if (sh.nodes[n].kind != NK::kVar) return;
    Symbol& s = sh.syms[sh.nodes[n].a];
    if (!is_const(idx)) s.flags |= kSymDynIndex;
    else if (n == base && static_cast<int32_t>(cval(idx)) > s.max_index) s.max_index = static_cast<int32_t>(cval(idx));
}

uint32_t Parser::index(uint32_t base, uint32_t idx, const Token& at) {
    if (erroneous(base) || erroneous(idx)) return err_node(at);
    const Type bt = ty(base);
    if (ty(idx) != mk(Base::kInt)) {
        type_error(idx, "array index must be an int scalar, found", ty(idx));
        return err_node(at);
    }
    Type rt;
    uint32_t size;
    if (bt.arr()) rt = bt.elem(), size = bt.array > 0 ? static_cast<uint32_t>(bt.array) : 0;
    else if (bt.matrix()) rt = bt.col(), size = bt.cols;
    else if (bt.vector()) rt = mk(bt.base), size = bt.rows;
    else {
        type_error(base, "subscripted value is not an array, matrix or vector:", bt);
        return err_node(at);
    }
    if (is_const(idx)) {
        const int32_t v = static_cast<int32_t>(cval(idx));
        if (v < 0 || (size && static_cast<uint32_t>(v) >= size)) {
            Str m;
            m << "index " << v << " out of range";
            error_n(idx, m.c_str());
            return err_node(at);
        }
    } else {
        const Node& b = sh.nodes[base];
        if (bt.array < 0 && !(b.kind == NK::kVar && sh.syms[b.a].bi == Bi::kTexCoord)) {
            error_n(idx, "implicitly sized array indexed with a non-constant expression");
            return err_node(at);
        }
        if (has_sampler(sh, rt)) {
            error_n(idx, "sampler arrays must be indexed with constant expressions");
            return err_node(at);
        }
    }
    note_index(base, idx);
    return fold(node(NK::kIndex, rt, at, base, idx));
}

uint32_t Parser::field(uint32_t base, const Token& nm) {
    if (erroneous(base)) return base;
    const Type bt = ty(base);
    const char* s = sh.names.str(nm.val);
    if (bt.base == Base::kStruct && !bt.arr()) {
        const Struct& st = sh.structs[bt.strct];
        for (uint32_t i = 0; i < st.count; ++i)
            if (sh.members[st.first + i].name == nm.val)
                return fold(node(NK::kField, sh.members[st.first + i].type, nm, base, i));
        Str m;
        m << "no member named '" << s << "' in struct";
        error(nm, m.c_str());
        return err_node(nm);
    }
    if (!bt.vector()) {
        Str m, tn;
        m << "cannot select '" << s << "' from '" << tname(bt, tn) << "'";
        error(nm, m.c_str());
        return err_node(nm);
    }
    constexpr const char* kSets[] = {"xyzw", "rgba", "stpq"};
    int set = -1;
    uint8_t c[4] = {0, 0, 0, 0}, n = 0;
    bool bad = false;
    for (const char* q = s; *q; ++q) {
        int found = -1, fs = -1;
        for (int k = 0; k < 3 && found < 0; ++k)
            for (int j = 0; j < 4; ++j)
                if (kSets[k][j] == *q) found = j, fs = k;
        if (found < 0 || (set >= 0 && fs != set) || n >= 4 || found >= bt.rows) {
            bad = true;
            break;
        }
        set = fs;
        c[n++] = static_cast<uint8_t>(found);
    }
    if (bad || !n) {
        Str m;
        m << "invalid swizzle '" << s << "'";
        error(nm, m.c_str());
        return err_node(nm);
    }
    for (uint8_t k = n; k < 4; ++k) c[k] = c[n - 1];
    return fold(node(NK::kSwizzle, mk(bt.base, n), nm, base, swz(c[0], c[1], c[2], c[3]), kNone, kNone, n));
}

uint32_t Parser::ctor(const Type& t, Vec<uint32_t>& args, const Token& at) {
    for (uint32_t a : args)
        if (erroneous(a)) return err_node(at);
    Str tn;
    if (t.base == Base::kSampler || t.base == Base::kVoid) {
        Str m;
        m << "cannot construct '" << tname(t, tn) << "'";
        error(at, m.c_str());
        return err_node(at);
    }
    if (args.empty()) {
        error(at, "constructor requires arguments");
        return err_node(at);
    }
    Type rt = t;
    if (t.arr()) {
        if (sh.es || sh.version < 120) {
            error(at, "array constructors require GLSL 1.20");
            return err_node(at);
        }
        if (rt.array < 0) rt.array = static_cast<int32_t>(args.size());
        if (static_cast<uint32_t>(rt.array) != args.size()) {
            error(at, "wrong number of arguments to array constructor");
            return err_node(at);
        }
        for (uint32_t& a : args) {
            if (can_conv(ty(a), t.elem())) a = conv(a, t.elem());
            if (ty(a) != t.elem()) {
                type_error(a, "array constructor argument type", ty(a), " does not match ", &rt);
                return err_node(at);
            }
        }
    } else if (t.base == Base::kStruct) {
        const Struct& st = sh.structs[t.strct];
        if (args.size() != st.count) {
            error(at, "wrong number of arguments to structure constructor");
            return err_node(at);
        }
        for (uint32_t i = 0; i < st.count; ++i) {
            const Type mt = sh.members[st.first + i].type;
            if (can_conv(ty(args[i]), mt)) args[i] = conv(args[i], mt);
            if (ty(args[i]) != mt) {
                type_error(args[i], "structure constructor argument", ty(args[i]), " does not match member type ", &mt);
                return err_node(at);
            }
        }
    } else {
        const uint32_t need = t.rows * t.cols;
        uint32_t have = 0;
        for (size_t i = 0; i < args.size(); ++i) {
            const Type a = ty(args[i]);
            if (!a.basic() || a.arr()) {
                type_error(args[i], "invalid constructor argument of type", a);
                return err_node(at);
            }
            if (have >= need && !(t.scalar() && i == 0)) {
                error_n(args[i], "too many arguments to constructor");
                return err_node(at);
            }
            if (t.matrix() && a.matrix() && args.size() > 1) {
                error_n(args[i], "matrix constructor argument cannot be a matrix unless it is the only argument");
                return err_node(at);
            }
            have += a.rows * a.cols;
        }
        const Type a0 = ty(args[0]);
        const bool single = args.size() == 1 && (a0.scalar() || (t.matrix() && a0.matrix()));
        if (t.matrix() && a0.matrix() && args.size() == 1 && !sh.es && sh.version < 120) {
            error(at, "constructing a matrix from a matrix requires GLSL 1.20");
            return err_node(at);
        }
        if (!single && !t.scalar() && have < need) {
            error(at, "not enough data provided for constructor");
            return err_node(at);
        }
    }
    const uint32_t n = node(NK::kCtor, rt, at, kNone, list(args), static_cast<uint32_t>(args.size()));
    return fold(n);
}

uint32_t Parser::user_call(uint32_t name, Vec<uint32_t>& args, const Token& at) {
    uint32_t best = kNone;
    int matches = 0;
    for (int pass = 0; pass < 2 && !matches; ++pass) {
        if (pass && !allow_conv()) break;
        for (uint32_t f = 0; f < sh.fns.size(); ++f) {
            const Function& fn = sh.fns[f];
            if (fn.name != name || fn.nparams != args.size()) continue;
            bool ok = true;
            for (uint32_t i = 0; i < fn.nparams && ok; ++i) {
                const Symbol& ps = sh.syms[sh.lists[fn.params + i]];
                const Type& a = ty(args[i]);
                if (ps.type == a) continue;
                if (!pass) ok = false;
                else if (ps.qual == Qual::kOut) ok = can_conv(ps.type, a);
                else if (ps.qual == Qual::kInout) ok = false;
                else ok = can_conv(a, ps.type);
            }
            if (ok) best = f, ++matches;
        }
    }
    if (!matches) {
        Str m;
        m << "no matching overload for call to '" << sh.names.str(name) << "'";
        error(at, m.c_str());
        return err_node(at);
    }
    if (matches > 1) {
        Str m;
        m << "ambiguous call to overloaded function '" << sh.names.str(name) << "'";
        error(at, m.c_str());
        return err_node(at);
    }
    const Function fn = sh.fns[best];
    for (uint32_t i = 0; i < fn.nparams; ++i) {
        const Symbol& ps = sh.syms[sh.lists[fn.params + i]];
        if (ps.qual == Qual::kOut || ps.qual == Qual::kInout) {
            if (!lvalue(args[i], true, "out parameter")) return err_node(at);
        } else {
            args[i] = conv(args[i], ps.type);
        }
    }
    if (cur_fn != kNone) sh.edges.push({cur_fn, best});
    return node(NK::kCall, fn.ret, at, best, list(args), static_cast<uint32_t>(args.size()));
}

uint32_t Parser::call(uint32_t name, Vec<uint32_t>& args, const Token& at) {
    for (uint32_t a : args)
        if (erroneous(a)) return err_node(at);
    for (const Function& f : sh.fns)
        if (f.name == name) return user_call(name, args, at);
    const char* nm = sh.names.str(name);
    Type at_[4];
    if (args.size() <= 4)
        for (size_t i = 0; i < args.size(); ++i) at_[i] = ty(args[i]);
    BuiltinMatch bm;
    const char* msg = nullptr;
    const int r = args.size() <= 4 ? resolve_builtin(sh, nm, at_, static_cast<uint32_t>(args.size()), allow_conv(),
                                                     ext.data(), bm, &msg)
                                   : (is_builtin_fn(nm) ? -1 : 0);
    if (r == 1) {
        for (uint32_t i = 0; i < bm.n; ++i)
            if (bm.conv_mask & (1u << i)) args[i] = conv(args[i], bm.params[i]);
        const uint32_t n = node(NK::kIntrin, bm.ret, at, kNone, list(args), bm.n, kNone, static_cast<uint8_t>(bm.in));
        bool all_const = intrin_const_foldable(bm.in);
        for (uint32_t a : args) all_const = all_const && is_const(a);
        return all_const ? fold(n) : n;
    }
    Str m;
    if (r == 0) m << "undeclared function '" << nm << "'";
    else if (r == -2) m << "ambiguous call to built-in function '" << nm << "'";
    else if (r == -3) m << "built-in function '" << nm << "' " << (msg ? msg : "is not available");
    else m << "no matching overload for call to built-in function '" << nm << "'";
    error(at, m.c_str());
    return err_node(at);
}

// ---- Expressions ----

uint32_t Parser::expr() {
    uint32_t l = assignment();
    while (is(T::kComma) && !dead) {
        const Token at = cur();
        advance();
        const uint32_t r = assignment();
        if (erroneous(l) || erroneous(r)) l = err_node(at);
        else l = node(NK::kComma, ty(r), at, l, r);
    }
    return l;
}

uint32_t Parser::assignment() {
    const uint32_t l = conditional();
    Bop op;
    switch (cur().kind) {
    case T::kAssign: op = kAssignOp; break;
    case T::kAddAssign: op = kAdd; break;
    case T::kSubAssign: op = kSub; break;
    case T::kMulAssign: op = kMul; break;
    case T::kDivAssign: op = kDiv; break;
    case T::kModAssign: case T::kShlAssign: case T::kShrAssign: case T::kAndAssign: case T::kOrAssign:
    case T::kXorAssign:
        error(cur(), "reserved assignment operator");
        advance();
        assignment();
        return err_node(cur());
    default: return l;
    }
    const Token at = cur();
    advance();
    const uint32_t r = assignment();
    return assign(op, l, r, at);
}

uint32_t Parser::conditional() {
    const uint32_t c = binop(1);
    if (!is(T::kQuestion) || dead) return c;
    const Token at = cur();
    advance();
    const uint32_t a = expr();
    if (!expect(T::kColon, "expected ':' in conditional expression")) return err_node(at);
    const uint32_t b = assignment();
    return ternary(c, a, b, at);
}

int bin_prec(T k) {
    switch (k) {
    case T::kOrOr: return 1;
    case T::kXorXor: return 2;
    case T::kAndAnd: return 3;
    case T::kPipe: return 4;
    case T::kCaret: return 5;
    case T::kAmp: return 6;
    case T::kEqEq: case T::kNe: return 7;
    case T::kLt: case T::kGt: case T::kLe: case T::kGe: return 8;
    case T::kShl: case T::kShr: return 9;
    case T::kPlus: case T::kMinus: return 10;
    case T::kStar: case T::kSlash: case T::kPercent: return 11;
    default: return 0;
    }
}

uint32_t Parser::binop(int min) {
    uint32_t l = unary_expr();
    for (;;) {
        const T k = cur().kind;
        const int pr = bin_prec(k);
        if (!pr || pr < min || dead) return l;
        const Token at = cur();
        advance();
        const uint32_t r = binop(pr + 1);
        switch (k) {
        case T::kOrOr: case T::kAndAnd: l = logical(k, l, r, at); break;
        case T::kXorXor: l = binary(kXor, l, r, at); break;
        case T::kEqEq: l = binary(kEq, l, r, at); break;
        case T::kNe: l = binary(kNe, l, r, at); break;
        case T::kLt: l = binary(kLt, l, r, at); break;
        case T::kGt: l = binary(kGt, l, r, at); break;
        case T::kLe: l = binary(kLe, l, r, at); break;
        case T::kGe: l = binary(kGe, l, r, at); break;
        case T::kPlus: l = binary(kAdd, l, r, at); break;
        case T::kMinus: l = binary(kSub, l, r, at); break;
        case T::kStar: l = binary(kMul, l, r, at); break;
        case T::kSlash: l = binary(kDiv, l, r, at); break;
        default:
            error(at, "reserved operator");
            l = err_node(at);
        }
    }
}

uint32_t Parser::unary_expr() {
    const Token at = cur();
    switch (at.kind) {
    case T::kInc: advance(); return unary(kPreInc, unary_expr(), at);
    case T::kDec: advance(); return unary(kPreDec, unary_expr(), at);
    case T::kMinus: advance(); return unary(kNeg, unary_expr(), at);
    case T::kBang: advance(); return unary(kNot, unary_expr(), at);
    case T::kPlus: {
        advance();
        const uint32_t a = unary_expr();
        if (!erroneous(a) && (!ty(a).numeric() || ty(a).arr())) {
            type_error(a, "unary '+' on", ty(a));
            return err_node(at);
        }
        return a;
    }
    case T::kTilde:
        advance();
        unary_expr();
        error(at, "reserved operator '~'");
        return err_node(at);
    default: return postfix();
    }
}

void Parser::call_args(Vec<uint32_t>& args) {
    if (accept(T::kRParen)) return;
    if (is(T::kVoid) && la(1).kind == T::kRParen) {
        advance(), advance();
        return;
    }
    for (;;) {
        args.push(assignment());
        if (accept(T::kComma)) continue;
        expect(T::kRParen, "expected ')' after arguments");
        return;
    }
}

uint32_t Parser::postfix() {
    uint32_t n = primary();
    for (;;) {
        if (dead) return n;
        const Token at = cur();
        if (accept(T::kLBracket)) {
            const uint32_t i = expr();
            if (!expect(T::kRBracket, "expected ']'")) return err_node(at);
            n = index(n, i, at);
        } else if (accept(T::kDot)) {
            const Token nm = cur();
            if (!expect(T::kIdent, "expected field name after '.'")) return err_node(at);
            if (str_eq(sh.names.str(nm.val), "length") && is(T::kLParen) && !erroneous(n) && ty(n).arr()) {
                advance();
                expect(T::kRParen, "expected ')' after length(");
                if (sh.es || sh.version < 120) error(nm, "array length() requires GLSL 1.20");
                if (ty(n).array < 0) {
                    error(nm, "length() of an implicitly sized array");
                    n = err_node(at);
                    continue;
                }
                const uint32_t v = static_cast<uint32_t>(ty(n).array);
                n = cnode(mk(Base::kInt), &v, 1, at);
                continue;
            }
            n = field(n, nm);
        } else if (accept(T::kInc)) {
            n = unary(kPostInc, n, at);
        } else if (accept(T::kDec)) {
            n = unary(kPostDec, n, at);
        } else {
            return n;
        }
    }
}

uint32_t Parser::primary() {
    const Token t = cur();
    switch (t.kind) {
    case T::kIntLit: advance(); return cnode(mk(Base::kInt), &t.val, 1, t);
    case T::kFloatLit: advance(); return cnode(mk(Base::kFloat), &t.val, 1, t);
    case T::kTrue:
    case T::kFalse: {
        advance();
        const uint32_t v = t.kind == T::kTrue ? 0xffffffffu : 0;
        return cnode(mk(Base::kBool), &v, 1, t);
    }
    case T::kLParen: {
        advance();
        const uint32_t e = expr();
        expect(T::kRParen, "expected ')'");
        return e;
    }
    case T::kTypeName:
    case T::kStruct:
    case T::kLowp:
    case T::kMediump:
    case T::kHighp: {
        bool prec = false;
        const Type ct = parse_type(prec);
        if (!expect(T::kLParen, "expected '(' after type name in constructor")) return err_node(t);
        Vec<uint32_t> args;
        call_args(args);
        return ctor(ct, args, t);
    }
    case T::kIdent: {
        const Ent* e = lookup(t.val);
        if (e && e->kind == kEntStruct) {
            bool prec = false;
            const Type ct = parse_type(prec);
            if (!expect(T::kLParen, "expected '(' after structure name in constructor")) return err_node(t);
            Vec<uint32_t> args;
            call_args(args);
            return ctor(ct, args, t);
        }
        advance();
        if (is(T::kLParen) && (!e || e->kind == kEntFn)) {
            advance();
            Vec<uint32_t> args;
            call_args(args);
            if (dead) return err_node(t);
            return call(t.val, args, t);
        }
        if (!e || e->kind != kEntVar) {
            Str m;
            m << (e ? "function '" : "undeclared identifier '") << sh.names.str(t.val) << (e ? "' used as a variable" : "'");
            error(t, m.c_str());
            return err_node(t);
        }
        return sym_ref(e->id, t);
    }
    default:
        syntax("expected expression");
        return err_node(t);
    }
}

int32_t Parser::const_int(const char* what) {
    const Token at = cur();
    const uint32_t n = conditional();
    if (erroneous(n)) return -1;
    if (!is_const(n) || ty(n) != mk(Base::kInt)) {
        Str m;
        m << what << " must be a constant integer expression";
        error(at, m.c_str());
        return -1;
    }
    return static_cast<int32_t>(cval(n));
}

// ---- Types and declarations ----

bool Parser::type_start(size_t k) const {
    const Token& t = la(k);
    if (t.kind == T::kTypeName || t.kind == T::kVoid || t.kind == T::kStruct || t.kind == T::kLowp ||
        t.kind == T::kMediump || t.kind == T::kHighp)
        return true;
    if (t.kind != T::kIdent) return false;
    const Ent* e = lookup(t.val);
    return e && e->kind == kEntStruct;
}

bool Parser::qual_start() const {
    switch (cur().kind) {
    case T::kConst: case T::kAttribute: case T::kUniform: case T::kVarying: case T::kCentroid: case T::kInvariant:
        return true;
    default: return false;
    }
}

bool Parser::parse_quals(Quals& q) {
    if (accept(T::kInvariant)) q.invariant = true;
    if (accept(T::kCentroid)) q.centroid = true;
    const Token t = cur();
    if (accept(T::kConst)) q.q = Qual::kConst;
    else if (accept(T::kAttribute)) q.q = Qual::kAttribute;
    else if (accept(T::kUniform)) q.q = Qual::kUniform;
    else if (accept(T::kVarying)) q.q = Qual::kVarying;
    if ((q.invariant || q.centroid) && q.q != Qual::kVarying) {
        error(t, q.centroid ? "'centroid' requires 'varying'" : "'invariant' requires 'varying'");
        return false;
    }
    return true;
}

Type Parser::array_suffix(Type t) {
    if (!is(T::kLBracket)) return t;
    const Token at = cur();
    advance();
    if (t.arr()) {
        error(at, "arrays of arrays are not supported");
        return err_type();
    }
    if (accept(T::kRBracket)) {
        t.array = -1;
        return t;
    }
    const int32_t n = const_int("array size");
    expect(T::kRBracket, "expected ']'");
    if (is(T::kLBracket)) {
        error(cur(), "arrays of arrays are not supported");
        while (accept(T::kLBracket)) {
            while (!is(T::kRBracket) && !is(T::kEof)) advance();
            accept(T::kRBracket);
        }
        return err_type();
    }
    if (n <= 0) {
        if (n == 0) error(at, "array size must be greater than zero");
        return err_type();
    }
    t.array = n;
    return t;
}

Type Parser::struct_spec() {
    const Token at = cur();
    advance();
    uint32_t name = kNone;
    if (is(T::kIdent)) name = cur().val, advance();
    if (!expect(T::kLBrace, "expected '{' in structure definition")) return err_type();
    if (!global() && !builtin && name != kNone && lookup_local(name)) {
        error(at, "structure name redefined in this scope");
    }
    Vec<Member> mem;
    while (!is(T::kRBrace) && !dead && !is(T::kEof)) {
        bool prec = false;
        if (qual_start()) error(cur(), "qualifiers are not allowed on structure members");
        const Token mt = cur();
        const Type base = parse_type(prec, true);
        if (base.base == Base::kVoid) error(mt, "structure member cannot be void");
        do {
            const Token nm = cur();
            if (!expect(T::kIdent, "expected member name")) return err_type();
            const Type t = array_suffix(base);
            if (t.array < 0) error(nm, "structure member arrays must be sized");
            for (const Member& m : mem)
                if (m.name == nm.val) error(nm, "duplicate structure member name");
            mem.push({nm.val, t});
        } while (accept(T::kComma));
        expect(T::kSemi, "expected ';' after structure member");
    }
    expect(T::kRBrace, "expected '}'");
    if (mem.empty()) error(at, "structure must have at least one member");
    Struct s;
    s.name = name != kNone ? name : sh.names.intern("<anonymous>", 11);
    s.first = static_cast<uint32_t>(sh.members.size()), s.count = static_cast<uint32_t>(mem.size());
    sh.members.append(mem.data(), mem.size());
    sh.structs.push(s);
    const uint32_t id = static_cast<uint32_t>(sh.structs.size() - 1);
    if (name != kNone) {
        if (const Ent* e = lookup_local(name); e && !builtin) {
            Str m;
            m << "redefinition of '" << sh.names.str(name) << "'";
            error(at, m.c_str());
        }
        declare(name, kEntStruct, id);
    }
    return mk_struct(id);
}

Type Parser::parse_type(bool& prec, bool allow_array) {
    prec = false;
    while (is(T::kLowp) || is(T::kMediump) || is(T::kHighp)) prec = true, advance();
    const Token t = cur();
    Type ty_;
    if (t.kind == T::kTypeName) ty_ = kTypeKws[t.val].type, advance();
    else if (t.kind == T::kVoid) ty_ = mk(Base::kVoid), advance();
    else if (t.kind == T::kStruct) ty_ = struct_spec();
    else if (t.kind == T::kIdent && lookup(t.val) && lookup(t.val)->kind == kEntStruct)
        ty_ = mk_struct(lookup(t.val)->id), advance();
    else {
        syntax("expected type name");
        return err_type();
    }
    if (allow_array && is(T::kLBracket)) {
        ty_ = array_suffix(ty_);
        if (!ty_.err() && (sh.es || sh.version < 120)) error(t, "array types require GLSL 1.20");
    }
    return ty_;
}

bool Parser::check_prec(const Type& t, bool explicit_prec, const Token& at) {
    if (!sh.es || builtin || explicit_prec || sh.stage != Stage::kFragment) return true;
    if (t.elem().base != Base::kFloat || precf.back()) return true;
    error(at, "no precision specified for float (missing default precision statement)");
    return false;
}

void Parser::precision_stmt() {
    const Token at = cur();
    advance();
    const bool has = is(T::kLowp) || is(T::kMediump) || is(T::kHighp);
    if (!has) {
        syntax("expected precision qualifier");
        return;
    }
    advance();
    const Token tt = cur();
    if (!is(T::kTypeName)) {
        syntax("expected type in precision statement");
        return;
    }
    const Type t = kTypeKws[tt.val].type;
    advance();
    if (t == mk(Base::kFloat)) precf.back() = 1;
    else if (t != mk(Base::kInt) && t.base != Base::kSampler) error(tt, "precision statement requires float, int or a sampler type");
    (void)at;
    expect(T::kSemi, "expected ';' after precision statement");
}

void Parser::invariant_stmt() {
    advance();
    do {
        const Token nm = cur();
        if (!expect(T::kIdent, "expected identifier after 'invariant'")) return;
        const Ent* e = lookup(nm.val);
        if (!e || e->kind != kEntVar) {
            error(nm, "undeclared identifier in invariant declaration");
            continue;
        }
        Symbol& s = sh.syms[e->id];
        const bool out = s.qual == Qual::kVarying;
        if (!out && (s.bi == Bi::kNone || s.bi == Bi::kState || s.bi == Bi::kAttrib))
            error(nm, "only varyings and built-in special variables can be declared invariant");
        s.flags |= kSymInvariant;
    } while (accept(T::kComma));
    expect(T::kSemi, "expected ';'");
}

uint32_t Parser::declarator(const Quals& q, Type t, const Token& nm, bool local) {
    const char* name = sh.names.str(nm.val);
    t = array_suffix(t);
    if (t.err()) {
        if (accept(T::kAssign)) assignment();
        return kNone;
    }
    uint32_t init = kNone;
    Token eq = cur();
    if (accept(T::kAssign)) init = assignment();
    // Redeclaration of built-in gl_TexCoord with an explicit size
    if (!builtin && starts_with(name, "gl_")) {
        const Ent* e = lookup(nm.val);
        if (e && e->kind == kEntVar && sh.syms[e->id].bi == Bi::kTexCoord && q.q == Qual::kVarying && t.arr() &&
            init == kNone && global()) {
            if (t.array > 0 && static_cast<uint32_t>(t.array) > sh.opt.max_texture_coords)
                error(nm, "gl_TexCoord size exceeds gl_MaxTextureCoords");
            else if (sh.syms[e->id].max_index >= t.array && t.array > 0)
                error(nm, "gl_TexCoord redeclared smaller than an index already used");
            else sh.syms[e->id].type.array = t.array;
            return kNone;
        }
        error(nm, "identifiers starting with 'gl_' are reserved"); // declared anyway to avoid follow-on errors
    }
    if (lookup_local(nm.val)) {
        Str m;
        m << "redefinition of '" << name << "'";
        error(nm, m.c_str());
        return kNone;
    }
    if (t.base == Base::kVoid) {
        error(nm, "variables cannot be declared void");
        return kNone;
    }
    if (init != kNone && erroneous(init)) init = kNone;
    if (init != kNone && t.array < 0 && ty(init).array > 0 && ty(init).elem() == t.elem()) t = ty(init);
    if (t.array < 0 && (local || q.q == Qual::kConst || init != kNone)) {
        error(nm, "array must be sized");
        t.array = 1; // keep declaring to avoid follow-on errors
    }
    const Qual qq = q.q;
    const bool st_io = qq == Qual::kAttribute || qq == Qual::kUniform || qq == Qual::kVarying;
    if (local && st_io) {
        error(nm, "storage qualifier not allowed for local variables");
        return kNone;
    }
    if (qq == Qual::kAttribute) {
        if (sh.stage != Stage::kVertex) error(nm, "attributes are only allowed in vertex shaders");
        if (t.base != Base::kFloat || t.arr()) error(nm, "attributes must be float, vector or matrix types");
    }
    if (qq == Qual::kVarying && (t.elem().base != Base::kFloat)) error(nm, "varyings must be float, vector or matrix types or arrays of these");
    if ((t.base == Base::kSampler || has_sampler(sh, t)) && qq != Qual::kUniform && !builtin)
        error(nm, "samplers must be uniforms or function parameters");
    if (qq == Qual::kConst && init == kNone) {
        error(nm, "const variable requires an initializer");
        return kNone;
    }
    if (init != kNone && (qq == Qual::kAttribute || qq == Qual::kVarying)) {
        error(eq, "attributes and varyings cannot be initialized");
        init = kNone;
    }
    if (init != kNone && qq == Qual::kUniform && (sh.es || sh.version < 120)) {
        error(eq, "uniform initializers require GLSL 1.20");
        init = kNone;
    }
    if (init != kNone) {
        if (can_conv(ty(init), t)) init = conv(init, t);
        if (ty(init) != t) {
            type_error(init, "cannot initialize variable of type", t, " with ", &ty(init));
            init = kNone;
        } else if ((qq == Qual::kConst || qq == Qual::kUniform) && !is_const(init)) {
            error(eq, "initializer must be a constant expression");
            init = kNone;
        } else if (!local && qq == Qual::kNone && !is_const(init) && !builtin) {
            if (sh.es) error(eq, "global initializers must be constant expressions in GLSL ES");
            else warn(eq, "non-constant global initializer evaluated at the start of main()");
        }
    }
    Symbol s;
    s.name = nm.val, s.type = t, s.qual = qq, s.line = nm.line;
    if (q.invariant) s.flags |= kSymInvariant;
    if (q.centroid) s.flags |= kSymCentroid;
    if (!local) s.flags |= kSymGlobal;
    if (init != kNone && (qq == Qual::kConst || qq == Qual::kUniform)) s.value = sh.nodes[init].a;
    sh.syms.push(s);
    const uint32_t sid = static_cast<uint32_t>(sh.syms.size() - 1);
    declare(nm.val, kEntVar, sid);
    if (!local) sh.globals.push(sid);
    if (qq == Qual::kConst || qq == Qual::kUniform) return kNone;
    if (local) return node(NK::kDecl, t, nm, sid, init);
    if (init != kNone) sh.inits.push(node(NK::kDecl, t, nm, sid, init));
    return kNone;
}

uint32_t Parser::declaration(const Quals& q, const Type& t, bool prec, const Token& at) {
    Vec<uint32_t> stmts;
    if (accept(T::kSemi)) {
        if (t.base != Base::kStruct) warn(at, "empty declaration");
        return kNone;
    }
    check_prec(t, prec, at);
    do {
        const Token nm = cur();
        if (!expect(T::kIdent, "expected identifier in declaration")) return kNone;
        const uint32_t d = declarator(q, t, nm, !global());
        if (d != kNone) stmts.push(d);
    } while (accept(T::kComma));
    expect(T::kSemi, "expected ';' after declaration");
    if (stmts.empty()) return kNone;
    if (stmts.size() == 1) return stmts[0];
    return node(NK::kBlock, mk(Base::kVoid), at, kNone, list(stmts), static_cast<uint32_t>(stmts.size()));
}

void Parser::function(const Type& ret, const Token& name) {
    advance(); // '('
    const char* nm = sh.names.str(name.val);
    if (!builtin && starts_with(nm, "gl_")) error(name, "identifiers starting with 'gl_' are reserved");
    if (sh.es && is_builtin_fn(nm)) error(name, "built-in functions cannot be redefined in GLSL ES");
    if (const Ent* e = lookup(name.val); e && e->kind != kEntFn) {
        Str m;
        m << "'" << nm << "' redeclared as a function";
        error(name, m.c_str());
    }
    if (ret.arr() && (sh.es || sh.version < 120)) error(name, "array return types require GLSL 1.20");
    if (ret.array < 0) error(name, "function return arrays must be sized");
    if (ret.base == Base::kSampler || has_sampler(sh, ret)) error(name, "functions cannot return samplers");
    bool declared = false;
    for (uint32_t i = marks.size() > 1 ? marks[1] : 0; i < ents.size(); ++i)
        if (ents[i].name == name.val && ents[i].kind == kEntFn) declared = true;
    if (!declared) declare(name.val, kEntFn, kNone);
    push_scope();
    Vec<uint32_t> params;
    if (is(T::kVoid) && la(1).kind == T::kRParen) advance();
    while (!is(T::kRParen) && !dead) {
        Quals q;
        if (accept(T::kConst)) q.konst = true;
        const Token qt = cur();
        if (accept(T::kIn)) q.q = Qual::kIn;
        else if (accept(T::kOut)) q.q = Qual::kOut;
        else if (accept(T::kInout)) q.q = Qual::kInout;
        else q.q = Qual::kIn;
        if (q.konst && q.q != Qual::kIn) error(qt, "const parameters must be 'in'");
        bool prec = false;
        const Token tt = cur();
        Type t = parse_type(prec);
        if (t.err()) break;
        if (t.base == Base::kVoid) error(tt, "parameters cannot be void");
        Token pn = cur();
        uint32_t pname = kNone;
        if (is(T::kIdent)) pname = cur().val, advance();
        t = array_suffix(t);
        if (t.array < 0) error(tt, "array parameters must be sized");
        if ((t.base == Base::kSampler || has_sampler(sh, t)) && q.q != Qual::kIn) error(qt, "sampler parameters must be 'in'");
        check_prec(t, prec, tt);
        Symbol s;
        s.name = pname != kNone ? pname : sh.names.intern("", 0);
        s.type = t, s.qual = q.q, s.flags = kSymParam, s.line = pn.line;
        if (q.konst) s.flags |= kSymReadOnly;
        sh.syms.push(s);
        const uint32_t sid = static_cast<uint32_t>(sh.syms.size() - 1);
        params.push(sid);
        if (pname != kNone) {
            if (lookup_local(pname)) error(pn, "duplicate parameter name");
            declare(pname, kEntVar, sid);
        }
        if (!accept(T::kComma)) break;
    }
    if (!expect(T::kRParen, "expected ')' after parameters")) {
        pop_scope();
        return;
    }
    // Match an earlier declaration with the same parameter types
    uint32_t fid = kNone;
    for (uint32_t f = 0; f < sh.fns.size(); ++f) {
        const Function& fn = sh.fns[f];
        if (fn.name != name.val || fn.nparams != params.size()) continue;
        bool same = true;
        for (uint32_t i = 0; i < fn.nparams && same; ++i) same = sh.syms[sh.lists[fn.params + i]].type == sh.syms[params[i]].type;
        if (!same) continue;
        fid = f;
        if (fn.ret != ret) error(name, "function redeclared with a different return type");
        for (uint32_t i = 0; i < fn.nparams; ++i)
            if (sh.syms[sh.lists[fn.params + i]].qual != sh.syms[params[i]].qual)
                error(name, "function redeclared with different parameter qualifiers");
        break;
    }
    const bool body = is(T::kLBrace);
    if (fid == kNone) {
        Function fn;
        fn.name = name.val, fn.ret = ret, fn.line = name.line;
        fn.params = list(params), fn.nparams = static_cast<uint32_t>(params.size());
        sh.fns.push(fn);
        fid = static_cast<uint32_t>(sh.fns.size() - 1);
    }
    if (str_eq(nm, "main") && !builtin) {
        if (ret.base != Base::kVoid || ret.arr() || !params.empty()) error(name, "main() must be 'void main()'");
        sh.main = fid;
    }
    if (!body) {
        expect(T::kSemi, "expected ';' or function body");
        pop_scope();
        return;
    }
    if (sh.fns[fid].flags & kFnDefined) {
        Str m;
        m << "redefinition of function '" << nm << "'";
        error(name, m.c_str());
    }
    for (uint32_t sid : params)
        if (sh.syms[sid].name == sh.names.intern("", 0)) error(name, "function definition parameters must be named");
    sh.fns[fid].params = list(params);
    sh.fns[fid].flags |= kFnDefined;
    const uint32_t saved = cur_fn;
    cur_fn = fid;
    const uint32_t b = compound(false);
    cur_fn = saved;
    sh.fns[fid].body = b;
    pop_scope();
}

// Global declaration or function
void Parser::external() {
    const Token at = cur();
    if (is(T::kSemi)) {
        advance();
        return;
    }
    if (is(T::kPrecision)) {
        precision_stmt();
        return;
    }
    if (is(T::kInvariant) && la(1).kind == T::kIdent) {
        invariant_stmt();
        return;
    }
    Quals q;
    if (!parse_quals(q)) {
        while (!is(T::kSemi) && !is(T::kEof)) advance();
        advance();
        return;
    }
    bool prec = false;
    const Type t = parse_type(prec);
    if (dead || t.err()) {
        if (!dead) {
            while (!is(T::kSemi) && !is(T::kEof)) advance();
            advance();
        }
        return;
    }
    if (is(T::kIdent) && la(1).kind == T::kLParen) {
        if (q.q != Qual::kNone || q.invariant) error(at, "qualifiers are not allowed on functions");
        const Token name = cur();
        advance();
        check_prec(t, prec, at);
        function(t, name);
        return;
    }
    declaration(q, t, prec, at);
}

bool Parser::stmt_is_decl() const {
    switch (cur().kind) {
    case T::kConst: case T::kAttribute: case T::kUniform: case T::kVarying: case T::kInvariant: case T::kCentroid:
    case T::kStruct: case T::kLowp: case T::kMediump: case T::kHighp:
        return true;
    case T::kTypeName:
    case T::kIdent: {
        if (!type_start()) return false;
        size_t k = 1;
        if (la(k).kind == T::kLBracket) {
            int depth = 0;
            for (;; ++k) {
                const T kk = la(k).kind;
                if (kk == T::kEof) return false;
                if (kk == T::kLBracket) ++depth;
                if (kk == T::kRBracket && --depth == 0) break;
            }
            ++k;
        }
        return la(k).kind == T::kIdent;
    }
    default: return false;
    }
}

uint32_t Parser::simple_or_decl() {
    const Token at = cur();
    if (stmt_is_decl()) {
        Quals q;
        if (!parse_quals(q)) return kNone;
        if (q.q != Qual::kNone && q.q != Qual::kConst) {
            error(at, "storage qualifier not allowed for local variables");
            q.q = Qual::kNone;
        }
        bool prec = false;
        const Type t = parse_type(prec);
        if (t.err()) return kNone;
        return declaration(q, t, prec, at);
    }
    const uint32_t e = expr();
    expect(T::kSemi, "expected ';' after expression");
    return node(NK::kExpr, mk(Base::kVoid), at, e);
}

// Loop / if condition: expression or "type name = initializer"
uint32_t Parser::condition() {
    const Token at = cur();
    if (type_start() && !(la(1).kind == T::kLParen) && !(la(1).kind == T::kLBracket)) {
        bool prec = false;
        const Type t = parse_type(prec, false);
        const Token nm = cur();
        if (!expect(T::kIdent, "expected identifier in condition declaration")) return err_node(at);
        if (!is(T::kAssign)) {
            syntax("expected '=' in condition declaration");
            return err_node(at);
        }
        Quals q;
        const uint32_t d = declarator(q, t, nm, true);
        if (d == kNone) return err_node(at);
        if (t != mk(Base::kBool)) error(nm, "condition must be a boolean scalar");
        return d;
    }
    const uint32_t e = expr();
    if (!erroneous(e) && ty(e) != mk(Base::kBool)) type_error(e, "condition must be a boolean scalar, found", ty(e));
    return e;
}

uint32_t Parser::compound(bool new_scope) {
    const Token at = cur();
    if (!expect(T::kLBrace, "expected '{'")) return kNone;
    if (new_scope) push_scope();
    Vec<uint32_t> stmts;
    while (!is(T::kRBrace) && !is(T::kEof) && !dead) {
        const uint32_t s = statement();
        if (s != kNone) stmts.push(s);
    }
    expect(T::kRBrace, "expected '}'");
    if (new_scope) pop_scope();
    return node(NK::kBlock, mk(Base::kVoid), at, kNone, list(stmts), static_cast<uint32_t>(stmts.size()));
}

uint32_t Parser::statement(bool new_scope) {
    const Token at = cur();
    switch (at.kind) {
    case T::kLBrace: return compound(new_scope);
    case T::kSemi: advance(); return kNone;
    case T::kPrecision: precision_stmt(); return kNone;
    case T::kIf: {
        advance();
        if (!expect(T::kLParen, "expected '(' after 'if'")) return kNone;
        const uint32_t c = expr();
        if (!erroneous(c) && ty(c) != mk(Base::kBool)) type_error(c, "if condition must be a boolean scalar, found", ty(c));
        expect(T::kRParen, "expected ')'");
        push_scope();
        const uint32_t th = statement(false);
        pop_scope();
        uint32_t el = kNone;
        if (accept(T::kElse)) {
            push_scope();
            el = statement(false);
            pop_scope();
        }
        return node(NK::kIf, mk(Base::kVoid), at, c, th, el);
    }
    case T::kWhile: {
        advance();
        if (!expect(T::kLParen, "expected '(' after 'while'")) return kNone;
        push_scope();
        const uint32_t c = condition();
        expect(T::kRParen, "expected ')'");
        ++loops;
        const uint32_t body = statement(false);
        --loops;
        pop_scope();
        return node(NK::kFor, mk(Base::kVoid), at, kNone, c, kNone, body);
    }
    case T::kDo: {
        advance();
        ++loops;
        push_scope();
        const uint32_t body = statement(false);
        pop_scope();
        --loops;
        if (!expect(T::kWhile, "expected 'while' after do body") || !expect(T::kLParen, "expected '('")) return kNone;
        const uint32_t c = expr();
        if (!erroneous(c) && ty(c) != mk(Base::kBool)) type_error(c, "loop condition must be a boolean scalar, found", ty(c));
        expect(T::kRParen, "expected ')'");
        expect(T::kSemi, "expected ';' after do-while");
        return node(NK::kDo, mk(Base::kVoid), at, body, c);
    }
    case T::kFor: {
        advance();
        if (!expect(T::kLParen, "expected '(' after 'for'")) return kNone;
        push_scope();
        uint32_t init = kNone, c = kNone, step = kNone;
        if (!accept(T::kSemi)) init = simple_or_decl();
        if (!is(T::kSemi)) c = condition();
        expect(T::kSemi, "expected ';' in for statement");
        if (!is(T::kRParen)) step = expr();
        expect(T::kRParen, "expected ')' after for statement header");
        ++loops;
        const uint32_t body = is(T::kLBrace) ? compound(false) : statement(false);
        --loops;
        pop_scope();
        return node(NK::kFor, mk(Base::kVoid), at, init, c, step, body);
    }
    case T::kBreak:
    case T::kContinue:
        advance();
        if (!loops) error(at, at.kind == T::kBreak ? "'break' outside of a loop" : "'continue' outside of a loop");
        expect(T::kSemi, "expected ';'");
        return node(at.kind == T::kBreak ? NK::kBreak : NK::kCont, mk(Base::kVoid), at);
    case T::kDiscard:
        advance();
        if (sh.stage != Stage::kFragment) error(at, "'discard' is only allowed in fragment shaders");
        sh.flags |= kShDiscard;
        expect(T::kSemi, "expected ';'");
        return node(NK::kDiscard, mk(Base::kVoid), at);
    case T::kReturn: {
        advance();
        uint32_t v = kNone;
        const Type rt = cur_fn != kNone ? sh.fns[cur_fn].ret : mk(Base::kVoid);
        if (!is(T::kSemi)) {
            v = expr();
            if (!erroneous(v)) {
                if (rt.base == Base::kVoid) error(at, "void function cannot return a value");
                else {
                    if (can_conv(ty(v), rt)) v = conv(v, rt);
                    if (ty(v) != rt) type_error(v, "return type", ty(v), " does not match function return type ", &rt);
                }
            }
        } else if (rt.base != Base::kVoid) {
            error(at, "non-void function must return a value");
        }
        expect(T::kSemi, "expected ';' after return");
        return node(NK::kReturn, mk(Base::kVoid), at, v);
    }
    case T::kReserved:
        syntax("reserved keyword");
        return kNone;
    default: break;
    }
    return simple_or_decl();
}

void Parser::run(bool prelude) {
    builtin = prelude;
    p = 0;
    dead = false;
    while (!is(T::kEof) && !dead) {
        if (is(T::kReserved)) {
            syntax("reserved keyword");
            break;
        }
        external();
    }
}

// Recursion detection and transitive global-write flags
void Parser::finish() {
    const uint32_t nf = static_cast<uint32_t>(sh.fns.size());
    Vec<uint8_t> state;
    state.resize(nf);
    Vec<uint32_t> stack, iter;
    for (uint32_t root = 0; root < nf; ++root) {
        if (state[root]) continue;
        stack.push(root), iter.push(0), state[root] = 1;
        while (!stack.empty()) {
            const uint32_t f = stack.back();
            uint32_t& it = iter.back();
            bool pushed = false;
            while (it < sh.edges.size()) {
                const Edge e = sh.edges[it++];
                if (e.from != f) continue;
                if (state[e.to] == 1) {
                    Str m;
                    m << "recursive call to function '" << sh.names.str(sh.fns[e.to].name) << "'";
                    error_at(0, sh.fns[e.to].line, 1, m.c_str());
                    continue;
                }
                if (!state[e.to]) {
                    state[e.to] = 1;
                    stack.push(e.to), iter.push(0);
                    pushed = true;
                    break;
                }
            }
            if (pushed) continue;
            state[f] = 2;
            stack.pop(), iter.pop();
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (const Edge& e : sh.edges)
            if ((sh.fns[e.to].flags & kFnWritesGlobals) && !(sh.fns[e.from].flags & kFnWritesGlobals))
                sh.fns[e.from].flags |= kFnWritesGlobals, changed = true;
    }
}

} // namespace

bool compile(Stage stage, const char* src, size_t len, const Options& opt, Shader& out) {
    // Field-wise reset avoids a memset of a large temporary in freestanding builds
    out.ok = false, out.flags = 0, out.main = kNoSlot, out.prelude_syms = 0;
    out.log.reset(), out.names.pool.reset(), out.names.off.reset(), out.names.hash.reset();
    out.structs.reset(), out.members.reset(), out.syms.reset(), out.nodes.reset(), out.fns.reset();
    out.edges.reset(), out.lists.reset(), out.consts.reset(), out.globals.reset(), out.inits.reset();
    out.stage = stage, out.opt = opt, out.es = opt.es, out.version = opt.es ? 100 : 110;
    Vec<Token> toks;
    Vec<uint32_t> ext;
    bool ok = preprocess(out, src, len, toks, ext);
    if (!ok) {
        log_str(out.log, "");
        return false;
    }
    Str pre;
    prelude_text(out, pre);
    Vec<Token> ptoks;
    if (!tokenize_plain(out, pre.v.data(), pre.v.size(), ptoks)) {
        log_str(out.log, "internal error: built-in declarations failed to tokenize\n");
        return false;
    }
    Parser bp(out, ptoks, ext);
    bp.push_scope();
    bp.precf.back() = 1;
    bp.run(true);
    if (bp.failed) {
        log_str(out.log, "internal error: built-in declarations failed to parse\n");
        return false;
    }
    out.prelude_syms = static_cast<uint32_t>(out.syms.size());
    for (uint32_t i = 0; i < out.prelude_syms; ++i) {
        Symbol& s = out.syms[i];
        bool ro = false;
        uint32_t loc = kNone;
        s.bi = builtin_var(out, out.names.str(s.name), loc, ro);
        s.loc = loc;
        s.flags |= kSymBuiltin;
        if (ro) s.flags |= kSymReadOnly;
    }
    Parser up(out, toks, ext);
    up.ents.copy_from(bp.ents);
    up.marks.copy_from(bp.marks);
    up.precf.push(0);
    up.push_scope();
    up.precf.back() = !(out.es && stage == Stage::kFragment);
    up.run(false);
    up.finish();
    ok = !up.failed && !out.nodes.failed() && !out.syms.failed() && !out.consts.failed() && !out.lists.failed() &&
         !out.fns.failed() && !out.names.pool.failed();
    if (!ok && !up.failed) log_str(out.log, "error: out of memory\n");
    for (uint32_t g : out.globals) {
        const Symbol& s = out.syms[g];
        if (s.bi == Bi::kFragColor && (s.flags & kSymWritten)) out.flags |= kShFragColor;
        if (s.bi == Bi::kFragData && (s.flags & kSymWritten)) out.flags |= kShFragData;
        if (s.bi == Bi::kFragDepth && (s.flags & kSymWritten)) out.flags |= kShFragDepth;
    }
    for (uint32_t i = 0; i < out.prelude_syms; ++i) {
        const Symbol& s = out.syms[i];
        if (s.bi == Bi::kFragColor && (s.flags & kSymWritten)) out.flags |= kShFragColor;
        if (s.bi == Bi::kFragData && (s.flags & kSymWritten)) out.flags |= kShFragData;
        if (s.bi == Bi::kFragDepth && (s.flags & kSymWritten)) out.flags |= kShFragDepth;
    }
    if (ok && (out.flags & kShFragColor) && (out.flags & kShFragData)) {
        log_str(out.log, "error: gl_FragColor and gl_FragData cannot both be written\n");
        ok = false;
    }
    log_str(out.log, "");
    out.ok = ok;
    return ok;
}

} // namespace gpu::shader::glsl
