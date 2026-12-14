// GLSL lexer and preprocessor: macros, conditionals, #version/#extension/#line, keyword classification
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/shader/glsl/internal.h"

namespace gpu::shader::glsl {
namespace {

constexpr uint8_t kTokParam = 8;

bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_alnum(char c) { return is_alpha(c) || is_digit(c); }

struct Punct {
    const char* s;
    T t;
};
constexpr Punct kPuncts[] = {
    {"<<=", T::kShlAssign}, {">>=", T::kShrAssign}, {"<<", T::kShl},       {">>", T::kShr},
    {"<=", T::kLe},         {">=", T::kGe},         {"==", T::kEqEq},      {"!=", T::kNe},
    {"&&", T::kAndAnd},     {"||", T::kOrOr},       {"^^", T::kXorXor},    {"++", T::kInc},
    {"--", T::kDec},        {"+=", T::kAddAssign},  {"-=", T::kSubAssign}, {"*=", T::kMulAssign},
    {"/=", T::kDivAssign},  {"%=", T::kModAssign},  {"&=", T::kAndAssign}, {"|=", T::kOrAssign},
    {"^=", T::kXorAssign},  {"(", T::kLParen},      {")", T::kRParen},     {"[", T::kLBracket},
    {"]", T::kRBracket},    {"{", T::kLBrace},      {"}", T::kRBrace},     {".", T::kDot},
    {",", T::kComma},       {":", T::kColon},       {";", T::kSemi},       {"?", T::kQuestion},
    {"+", T::kPlus},        {"-", T::kMinus},       {"*", T::kStar},       {"/", T::kSlash},
    {"%", T::kPercent},     {"<", T::kLt},          {">", T::kGt},         {"!", T::kBang},
    {"~", T::kTilde},       {"&", T::kAmp},         {"|", T::kPipe},       {"^", T::kCaret},
    {"=", T::kAssign},      {"#", T::kHash},
};

struct Kw {
    const char* s;
    T t;
    uint8_t avail; // 0 = all; kAv* restrictions
};
constexpr uint8_t kKw120Es = 8; // 1.20 or ES
constexpr Kw kKws[] = {
    {"attribute", T::kAttribute, 0}, {"const", T::kConst, 0},       {"uniform", T::kUniform, 0},
    {"varying", T::kVarying, 0},     {"centroid", T::kCentroid, kAv120}, {"invariant", T::kInvariant, kKw120Es},
    {"break", T::kBreak, 0},         {"continue", T::kContinue, 0}, {"do", T::kDo, 0},
    {"for", T::kFor, 0},             {"while", T::kWhile, 0},       {"if", T::kIf, 0},
    {"else", T::kElse, 0},           {"in", T::kIn, 0},             {"out", T::kOut, 0},
    {"inout", T::kInout, 0},         {"true", T::kTrue, 0},         {"false", T::kFalse, 0},
    {"discard", T::kDiscard, 0},     {"return", T::kReturn, 0},     {"struct", T::kStruct, 0},
    {"void", T::kVoid, 0},           {"precision", T::kPrecision, 0}, {"lowp", T::kLowp, 0},
    {"mediump", T::kMediump, 0},     {"highp", T::kHighp, 0},
};
constexpr const char* kReservedWords[] = {
    "asm",    "class",  "union",  "enum",   "typedef", "template", "this",   "packed",    "goto",
    "switch", "default", "inline", "noinline", "volatile", "public", "static", "extern",  "external",
    "interface", "long", "short", "double", "half",   "fixed",  "unsigned", "input",   "output",
    "hvec2",  "hvec3",  "hvec4",  "dvec2",  "dvec3",  "dvec4",  "fvec2",  "fvec3",   "fvec4",
    "sampler3DRect", "sampler2DRectShadow", "sizeof", "cast", "namespace", "using",
};
constexpr const char* kExtNames[] = {"GL_ARB_texture_rectangle", "GL_OES_standard_derivatives"};

struct Lexer {
    Shader& sh;
    const char* s;
    size_t n, i = 0;
    uint32_t line = 1, col = 1;
    bool ok = true;

    void error(uint32_t l, uint32_t c, const char* m) {
        diag(sh.log, true, 0, l, c, m);
        ok = false;
    }
    void adv(size_t k = 1) { i += k, col += static_cast<uint32_t>(k); }
    bool nl_at(size_t k) const { return k < n && (s[k] == '\n' || s[k] == '\r'); }
    void newline() {
        if (s[i] == '\r' && i + 1 < n && s[i + 1] == '\n') ++i;
        ++i, ++line, col = 1;
    }

    bool number(Token& t);
    bool run(Vec<Token>& out);
};

// Decimal mantissa * 10^exp rounded through double precision
float make_float(double mant, int32_t exp) {
    double p = 1.0, b = 10.0;
    uint32_t e = static_cast<uint32_t>(exp < 0 ? -exp : exp);
    if (e > 400) e = 400;
    while (e) {
        if (e & 1) p *= b;
        b *= b, e >>= 1;
    }
    return static_cast<float>(exp < 0 ? mant / p : mant * p);
}

bool Lexer::number(Token& t) {
    const uint32_t l = line, c = col;
    bool overflow = false;
    if (s[i] == '0' && i + 1 < n && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
        adv(2);
        uint64_t v = 0;
        size_t digits = 0;
        for (; i < n; adv(), ++digits) {
            const char ch = s[i];
            uint32_t d;
            if (is_digit(ch)) d = static_cast<uint32_t>(ch - '0');
            else if (ch >= 'a' && ch <= 'f') d = static_cast<uint32_t>(ch - 'a' + 10);
            else if (ch >= 'A' && ch <= 'F') d = static_cast<uint32_t>(ch - 'A' + 10);
            else break;
            v = v * 16 + d;
            if (v > 0xffffffffu) overflow = true, v = 0xffffffffu;
        }
        if (!digits) error(l, c, "invalid hexadecimal constant");
        t.kind = T::kIntLit, t.val = static_cast<uint32_t>(v);
    } else {
        const size_t start = i;
        while (i < n && is_digit(s[i])) adv();
        bool flt = false;
        if (i < n && s[i] == '.') flt = true;
        if (i < n && (s[i] == 'e' || s[i] == 'E')) {
            const size_t k = i + 1 + (i + 1 < n && (s[i + 1] == '+' || s[i + 1] == '-'));
            if (k < n && is_digit(s[k])) flt = true;
        }
        if (flt) {
            double mant = 0.0;
            int32_t exp = 0, sig = 0;
            auto digit = [&](char ch, bool frac) {
                if (sig < 18) {
                    mant = mant * 10.0 + (ch - '0');
                    if (mant > 0.0) ++sig;
                    if (frac) --exp;
                } else if (!frac) {
                    ++exp;
                }
            };
            for (size_t k = start; k < i; ++k) digit(s[k], false);
            if (i < n && s[i] == '.') {
                adv();
                while (i < n && is_digit(s[i])) digit(s[i], true), adv();
            }
            if (i < n && (s[i] == 'e' || s[i] == 'E')) {
                adv();
                bool neg = false;
                if (i < n && (s[i] == '+' || s[i] == '-')) neg = s[i] == '-', adv();
                if (i >= n || !is_digit(s[i])) error(l, c, "invalid exponent in floating-point constant");
                int32_t e = 0;
                while (i < n && is_digit(s[i])) {
                    if (e < 100000) e = e * 10 + (s[i] - '0');
                    adv();
                }
                exp += neg ? -e : e;
            }
            if (i < n && (s[i] == 'f' || s[i] == 'F')) adv();
            t.kind = T::kFloatLit, t.val = f2u(make_float(mant, exp));
        } else {
            uint64_t v = 0;
            const bool octal = s[start] == '0' && i - start > 1;
            for (size_t k = start; k < i; ++k) {
                if (octal && s[k] > '7') error(l, c, "invalid digit in octal constant");
                v = v * (octal ? 8 : 10) + static_cast<uint32_t>(s[k] - '0');
                if (v > 0xffffffffu) overflow = true, v = 0xffffffffu;
            }
            t.kind = T::kIntLit, t.val = static_cast<uint32_t>(v);
        }
    }
    if (overflow) error(l, c, "integer constant overflow");
    if (i < n && is_alnum(s[i])) {
        error(l, c, "invalid suffix on numeric constant");
        while (i < n && is_alnum(s[i])) adv();
    }
    return true;
}

bool Lexer::run(Vec<Token>& out) {
    uint8_t flags = kTokBol;
    while (i < n) {
        const char ch = s[i];
        if (ch == '\n' || ch == '\r') {
            Token t;
            t.kind = T::kNewline, t.line = line, t.col = col, t.off = static_cast<uint32_t>(i);
            out.push(t);
            newline();
            flags = kTokBol;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\f' || ch == '\v') {
            adv(), flags |= kTokSpace;
            continue;
        }
        if (ch == '\\' && nl_at(i + 1)) {
            ++i, newline(), flags |= kTokSpace;
            continue;
        }
        if (ch == '/' && i + 1 < n && s[i + 1] == '/') {
            while (i < n && !nl_at(i)) {
                if (s[i] == '\\' && nl_at(i + 1)) ++i, newline();
                else adv();
            }
            flags |= kTokSpace;
            continue;
        }
        if (ch == '/' && i + 1 < n && s[i + 1] == '*') {
            const uint32_t l = line, c = col;
            adv(2);
            while (i < n && !(s[i] == '*' && i + 1 < n && s[i + 1] == '/')) {
                if (nl_at(i)) newline();
                else adv();
            }
            if (i >= n) error(l, c, "unterminated comment");
            else adv(2);
            flags |= kTokSpace;
            continue;
        }
        Token t;
        t.line = line, t.col = col, t.flags = flags, t.off = static_cast<uint32_t>(i);
        flags = 0;
        if (is_alpha(ch)) {
            const size_t st = i;
            while (i < n && is_alnum(s[i])) adv();
            t.kind = T::kIdent;
            t.val = sh.names.intern(s + st, i - st);
            if (t.val == kNoSlot) return false;
        } else if (is_digit(ch) || (ch == '.' && i + 1 < n && is_digit(s[i + 1]))) {
            number(t);
        } else {
            t.kind = T::kOther;
            for (const Punct& p : kPuncts) {
                size_t k = 0;
                while (p.s[k] && i + k < n && s[i + k] == p.s[k]) ++k;
                if (!p.s[k]) {
                    t.kind = p.t;
                    adv(k);
                    break;
                }
            }
            if (t.kind == T::kOther) t.val = static_cast<uint8_t>(ch), adv();
        }
        out.push(t);
    }
    Token e;
    e.kind = T::kNewline, e.line = line, e.col = col, e.off = static_cast<uint32_t>(n);
    out.push(e);
    return ok && !out.failed();
}

struct Macro {
    uint32_t name = 0;
    bool func = false, defined = false, predef = false;
    uint8_t dynamic = 0; // 1 __LINE__, 2 __FILE__
    uint32_t nparams = 0, params = 0, body = 0, nbody = 0;
    int32_t disabled = 0;
};

struct Cond {
    bool active, taken, seen_else;
};

struct Pp;

// Macro expander over the raw line source (main) or a token list (argument pre-expansion)
struct Exp {
    explicit Exp(Pp& p) : pp(p) {}
    Pp& pp;
    const Token* src = nullptr;
    size_t n = 0, i = 0;
    bool main = false;
    Vec<Token> stack;
    bool fetch(Token& t);
    bool peek_lparen();
    bool next(Token& t);
};

struct Pp {
    Pp(Shader& s, const char* t, size_t n, Vec<uint32_t>& e) : sh(s), src(t), len(n), ext(e) {}
    Shader& sh;
    const char* src;
    size_t len;
    Vec<uint32_t>& ext;
    Vec<Token> raw;
    size_t pos = 0;
    Vec<Macro> macros;
    Vec<uint32_t> macro_of; // per name id
    Vec<Token> bodies;
    Vec<uint32_t> params;
    Vec<Cond> conds;
    Vec<uint16_t> kw_of; // per name id: T | type index << 8, 0 = identifier
    bool ok = true, any_token = false, version_set = false;
    int32_t line_off = 0;
    uint16_t file = 0;

    uint32_t lline(const Token& t) const { return static_cast<uint32_t>(static_cast<int32_t>(t.line) + line_off); }
    void error(const Token& t, const char* m) {
        diag(sh.log, true, file, lline(t), t.col, m);
        ok = false;
    }
    void warn(const Token& t, const char* m) { diag(sh.log, false, file, lline(t), t.col, m); }
    uint32_t name(const char* s) {
        size_t k = 0;
        while (s[k]) ++k;
        return sh.names.intern(s, k);
    }
    Macro* find(uint32_t nm) {
        if (nm >= macro_of.size() || macro_of[nm] == kNone) return nullptr;
        Macro& m = macros[macro_of[nm]];
        return m.defined ? &m : nullptr;
    }
    Macro* add(uint32_t nm) {
        if (nm >= macro_of.size()) {
            const size_t old = macro_of.size();
            if (!macro_of.resize(nm + 1)) return nullptr;
            for (size_t k = old; k <= nm; ++k) macro_of[k] = kNone;
        }
        if (macro_of[nm] == kNone) {
            Macro m;
            m.name = nm;
            if (!macros.push(m)) return nullptr;
            macro_of[nm] = static_cast<uint32_t>(macros.size() - 1);
        }
        return &macros[macro_of[nm]];
    }
    void predefine(const char* nm, uint32_t value, uint8_t dynamic = 0) {
        Macro* m = add(name(nm));
        if (!m) return;
        m->defined = m->predef = true, m->dynamic = dynamic;
        m->body = static_cast<uint32_t>(bodies.size()), m->nbody = dynamic ? 0 : 1;
        if (!dynamic) {
            Token t;
            t.kind = T::kIntLit, t.val = value;
            bodies.push(t);
        }
    }

    bool run(Vec<Token>& out);
    void directive(Vec<Token>& out);
    void line_tokens(Vec<Token>& line);
    void do_define(const Token* t, size_t n);
    void do_if(const Token* t, size_t n);
    void do_version(const Token* t, size_t n);
    void do_extension(const Token* t, size_t n);
    void do_line(const Token* t, size_t n);
    bool eval_expr(const Token* t, size_t n, int32_t& v);
    void expand(const Token* t, size_t n, Vec<Token>& out);
    void emit(const Token& t, Vec<Token>& out);
    void init_keywords();
};

bool Exp::fetch(Token& t) {
    if (!stack.empty()) {
        t = stack.back();
        stack.pop();
        return true;
    }
    if (main) {
        if (pp.pos >= pp.raw.size()) return false;
        t = pp.raw[pp.pos++];
        return true;
    }
    if (i >= n) return false;
    t = src[i++];
    return true;
}

// True if the next significant token is '(' (crossing newlines unless a directive follows)
bool Exp::peek_lparen() {
    for (size_t k = stack.size(); k-- > 0;) {
        if (stack[k].kind == T::kEndMacro) continue;
        return stack[k].kind == T::kLParen;
    }
    if (!main) {
        for (size_t k = i; k < n; ++k)
            if (src[k].kind != T::kEndMacro) return src[k].kind == T::kLParen;
        return false;
    }
    for (size_t k = pp.pos; k < pp.raw.size(); ++k) {
        if (pp.raw[k].kind == T::kNewline) {
            if (k + 1 < pp.raw.size() && pp.raw[k + 1].kind == T::kHash) return false;
            continue;
        }
        return pp.raw[k].kind == T::kLParen;
    }
    return false;
}

bool Exp::next(Token& t) {
    for (;;) {
        if (!fetch(t)) return false;
        if (t.kind == T::kEndMacro) {
            --pp.macros[t.val].disabled;
            continue;
        }
        if (t.kind != T::kIdent || (t.flags & kTokPainted)) return true;
        Macro* mp = pp.find(t.val);
        if (!mp) return true;
        if (mp->disabled > 0) {
            t.flags |= kTokPainted;
            return true;
        }
        if (mp->dynamic) {
            const uint32_t v = mp->dynamic == 1 ? pp.lline(t) : pp.file;
            t.kind = T::kIntLit, t.val = v;
            return true;
        }
        const uint32_t mid = pp.macro_of[t.val];
        Vec<Token> args;      // expanded arguments, concatenated
        Vec<uint32_t> bounds; // start of each argument in args
        if (pp.macros[mid].func) {
            if (!peek_lparen()) return true;
            Token u;
            while (fetch(u) && u.kind != T::kLParen) {
                if (u.kind == T::kEndMacro) --pp.macros[u.val].disabled;
            }
            Vec<Token> cur;
            int depth = 0;
            bool closed = false;
            auto finish_arg = [&]() {
                bounds.push(static_cast<uint32_t>(args.size()));
                Exp sub(pp);
                sub.src = cur.data(), sub.n = cur.size();
                Token e;
                while (sub.next(e)) args.push(e);
                cur.clear();
            };
            while (fetch(u)) {
                if (u.kind == T::kEndMacro) {
                    --pp.macros[u.val].disabled;
                    continue;
                }
                if (u.kind == T::kNewline) {
                    if (main && pp.pos < pp.raw.size() && pp.raw[pp.pos].kind == T::kHash) break;
                    continue;
                }
                if (u.kind == T::kLParen) ++depth;
                if (u.kind == T::kRParen && depth-- == 0) {
                    closed = true;
                    break;
                }
                if (u.kind == T::kComma && depth == 0) {
                    finish_arg();
                    continue;
                }
                cur.push(u);
            }
            if (!closed) {
                pp.error(t, "unterminated macro invocation");
                return false;
            }
            finish_arg();
            const Macro& m = pp.macros[mid];
            const uint32_t nargs = static_cast<uint32_t>(bounds.size());
            const bool empty_ok = m.nparams == 0 && nargs == 1 && args.empty();
            if (nargs != m.nparams && !empty_ok) {
                pp.error(t, "wrong number of macro arguments");
                return false;
            }
        }
        const Macro& m = pp.macros[mid];
        Token end;
        end.kind = T::kEndMacro, end.val = mid;
        stack.push(end);
        for (uint32_t k = m.nbody; k-- > 0;) {
            Token b = pp.bodies[m.body + k];
            if (b.flags & kTokParam) {
                const uint32_t a = b.val;
                const uint32_t st = bounds[a], en = a + 1 < bounds.size() ? bounds[a + 1] : static_cast<uint32_t>(args.size());
                for (uint32_t j = en; j-- > st;) {
                    Token x = args[j];
                    x.line = t.line, x.col = t.col;
                    stack.push(x);
                }
                continue;
            }
            b.line = t.line, b.col = t.col;
            stack.push(b);
        }
        ++pp.macros[mid].disabled;
    }
}

void Pp::init_keywords() {
    auto set = [&](const char* s, uint16_t v) {
        const uint32_t id = name(s);
        if (id == kNoSlot) return;
        if (id >= kw_of.size()) kw_of.resize(id + 1);
        if (id < kw_of.size()) kw_of[id] = v;
    };
    const bool es = sh.es, v120 = !es && sh.version >= 120;
    for (const Kw& k : kKws) {
        if (k.avail == kAv120 && !v120) continue;
        if (k.avail == kKw120Es && !v120 && !es) continue;
        set(k.s, static_cast<uint16_t>(k.t));
    }
    for (const char* r : kReservedWords) set(r, static_cast<uint16_t>(T::kReserved));
    for (uint32_t k = 0; k < kNumTypeKws; ++k) {
        const uint8_t av = kTypeKws[k].avail;
        const bool ok_ = es ? (av & kAvEs) : ((av & kAvDesktop) && (!(av & kAv120) || v120));
        if (ok_) set(kTypeKws[k].name, static_cast<uint16_t>(static_cast<uint16_t>(T::kTypeName) | k << 8));
        else if (es) set(kTypeKws[k].name, static_cast<uint16_t>(T::kReserved));
    }
}

void Pp::emit(const Token& in, Vec<Token>& out) {
    Token t = in;
    t.line = lline(in), t.file = file;
    if (t.kind == T::kIdent && t.val < kw_of.size() && kw_of[t.val]) {
        const uint16_t k = kw_of[t.val];
        t.kind = static_cast<T>(k & 0xff);
        if (t.kind == T::kTypeName) t.val = k >> 8;
    }
    if (t.kind == T::kHash) {
        error(t, "unexpected '#'");
        return;
    }
    if (t.kind == T::kOther) {
        error(t, "invalid character");
        return;
    }
    out.push(t);
}

void Pp::expand(const Token* t, size_t n, Vec<Token>& out) {
    Exp e(*this);
    e.src = t, e.n = n;
    Token x;
    while (e.next(x)) out.push(x);
}

// Integer constant expression of #if / #elif (C precedence, short-circuit aware)
struct Eval {
    Pp& pp;
    const Token* t;
    size_t n, i = 0;
    bool ok = true;

    T peek() const { return i < n ? t[i].kind : T::kEof; }
    void fail(const char* m) {
        if (ok) pp.error(i < n ? t[i] : t[n ? n - 1 : 0], m);
        ok = false;
    }
    int32_t primary(bool ev) {
        const T k = peek();
        if (k == T::kIntLit) return static_cast<int32_t>(t[i++].val);
        if (k == T::kLParen) {
            ++i;
            const int32_t v = cond(ev);
            if (peek() != T::kRParen) fail("expected ')' in preprocessor expression");
            else ++i;
            return v;
        }
        if (k == T::kPlus || k == T::kMinus || k == T::kTilde || k == T::kBang) {
            ++i;
            const uint32_t v = static_cast<uint32_t>(primary(ev));
            if (k == T::kMinus) return static_cast<int32_t>(0u - v);
            if (k == T::kTilde) return static_cast<int32_t>(~v);
            if (k == T::kBang) return v == 0;
            return static_cast<int32_t>(v);
        }
        if (k == T::kIdent) {
            Str s;
            s << "undefined macro '" << pp.sh.names.str(t[i].val) << "' in preprocessor expression";
            fail(s.c_str());
        } else {
            fail(k == T::kEof ? "missing operand in preprocessor expression" : "invalid token in preprocessor expression");
        }
        i = n;
        return 0;
    }
    static int prec(T k) {
        switch (k) {
        case T::kStar: case T::kSlash: case T::kPercent: return 10;
        case T::kPlus: case T::kMinus: return 9;
        case T::kShl: case T::kShr: return 8;
        case T::kLt: case T::kGt: case T::kLe: case T::kGe: return 7;
        case T::kEqEq: case T::kNe: return 6;
        case T::kAmp: return 5;
        case T::kCaret: return 4;
        case T::kPipe: return 3;
        case T::kAndAnd: return 2;
        case T::kOrOr: return 1;
        default: return 0;
        }
    }
    int32_t binary(int min, bool ev) {
        int32_t l = primary(ev);
        for (;;) {
            const T op = peek();
            const int p = prec(op);
            if (!p || p < min || !ok) return l;
            ++i;
            const bool rev = op == T::kAndAnd ? ev && l : op == T::kOrOr ? ev && !l : ev;
            const int32_t r = binary(p + 1, rev);
            const uint32_t a = static_cast<uint32_t>(l), b = static_cast<uint32_t>(r);
            switch (op) {
            case T::kStar: l = static_cast<int32_t>(a * b); break;
            case T::kSlash:
            case T::kPercent:
                if (!r) {
                    if (ev) fail("division by zero in preprocessor expression");
                    l = 0;
                } else if (l == INT32_MIN && r == -1) {
                    l = op == T::kSlash ? l : 0;
                } else {
                    l = op == T::kSlash ? l / r : l % r;
                }
                break;
            case T::kPlus: l = static_cast<int32_t>(a + b); break;
            case T::kMinus: l = static_cast<int32_t>(a - b); break;
            case T::kShl: l = static_cast<int32_t>(a << (b & 31)); break;
            case T::kShr: l = l >> (b & 31); break;
            case T::kLt: l = l < r; break;
            case T::kGt: l = l > r; break;
            case T::kLe: l = l <= r; break;
            case T::kGe: l = l >= r; break;
            case T::kEqEq: l = l == r; break;
            case T::kNe: l = l != r; break;
            case T::kAmp: l = static_cast<int32_t>(a & b); break;
            case T::kCaret: l = static_cast<int32_t>(a ^ b); break;
            case T::kPipe: l = static_cast<int32_t>(a | b); break;
            case T::kAndAnd: l = l && r; break;
            case T::kOrOr: l = l || r; break;
            default: break;
            }
        }
    }
    int32_t cond(bool ev) {
        const int32_t c = binary(1, ev);
        if (peek() != T::kQuestion) return c;
        ++i;
        const int32_t a = cond(ev && c);
        if (peek() != T::kColon) {
            fail("expected ':' in preprocessor expression");
            return 0;
        }
        ++i;
        const int32_t b = cond(ev && !c);
        return c ? a : b;
    }
};

bool Pp::eval_expr(const Token* t, size_t n, int32_t& v) {
    Vec<Token> pre;
    for (size_t k = 0; k < n; ++k) {
        if (t[k].kind == T::kIdent && t[k].val == name("defined")) {
            size_t j = k + 1;
            const bool paren = j < n && t[j].kind == T::kLParen;
            if (paren) ++j;
            if (j >= n || t[j].kind != T::kIdent || (paren && (j + 1 >= n || t[j + 1].kind != T::kRParen))) {
                error(t[k], "invalid use of 'defined'");
                return false;
            }
            Token r = t[k];
            r.kind = T::kIntLit, r.val = find(t[j].val) ? 1 : 0;
            pre.push(r);
            k = j + (paren ? 1 : 0);
            continue;
        }
        pre.push(t[k]);
    }
    Vec<Token> ex;
    expand(pre.data(), pre.size(), ex);
    if (!ex.size()) {
        error(n ? t[0] : raw[pos ? pos - 1 : 0], "empty preprocessor expression");
        return false;
    }
    Eval e{*this, ex.data(), ex.size()};
    v = e.cond(true);
    if (e.ok && e.i != e.n) e.fail("unexpected token in preprocessor expression");
    return e.ok;
}

void Pp::do_define(const Token* t, size_t n) {
    if (!n || t[0].kind != T::kIdent) {
        error(n ? t[0] : raw[pos - 1], "expected macro name");
        return;
    }
    const char* nm = sh.names.str(t[0].val);
    if (starts_with(nm, "GL_")) {
        error(t[0], "macro names beginning with 'GL_' are reserved");
        return;
    }
    if (Macro* old = find(t[0].val); old && old->predef) {
        error(t[0], "cannot redefine a predefined macro");
        return;
    }
    Macro m;
    m.name = t[0].val, m.defined = true;
    size_t k = 1;
    Vec<uint32_t> ps;
    if (k < n && t[k].kind == T::kLParen && !(t[k].flags & kTokSpace)) {
        m.func = true, ++k;
        if (k < n && t[k].kind == T::kRParen) {
            ++k;
        } else {
            for (;;) {
                if (k >= n || t[k].kind != T::kIdent) {
                    error(k < n ? t[k] : t[0], "expected macro parameter name");
                    return;
                }
                for (uint32_t p : ps)
                    if (p == t[k].val) {
                        error(t[k], "duplicate macro parameter name");
                        return;
                    }
                ps.push(t[k++].val);
                if (k < n && t[k].kind == T::kComma) {
                    ++k;
                    continue;
                }
                if (k < n && t[k].kind == T::kRParen) {
                    ++k;
                    break;
                }
                error(k < n ? t[k] : t[0], "expected ',' or ')' in macro parameter list");
                return;
            }
        }
    }
    m.nparams = static_cast<uint32_t>(ps.size());
    m.params = static_cast<uint32_t>(params.size());
    params.append(ps.data(), ps.size());
    m.body = static_cast<uint32_t>(bodies.size());
    for (; k < n; ++k) {
        Token b = t[k];
        b.flags &= static_cast<uint8_t>(~kTokBol);
        if (b.kind == T::kHash) {
            error(b, "'#' and '##' operators are not supported in GLSL");
            return;
        }
        if (b.kind == T::kIdent)
            for (uint32_t p = 0; p < ps.size(); ++p)
                if (ps[p] == b.val) b.flags |= kTokParam, b.val = p;
        bodies.push(b);
    }
    m.nbody = static_cast<uint32_t>(bodies.size()) - m.body;
    if (Macro* old = find(t[0].val)) {
        bool same = old->func == m.func && old->nparams == m.nparams && old->nbody == m.nbody;
        for (uint32_t p = 0; same && p < m.nparams; ++p) same = params[old->params + p] == params[m.params + p];
        for (uint32_t p = 0; same && p < m.nbody; ++p) {
            const Token& a = bodies[old->body + p];
            const Token& b = bodies[m.body + p];
            same = a.kind == b.kind && a.val == b.val && (a.flags & kTokParam) == (b.flags & kTokParam);
        }
        if (!same) {
            error(t[0], "macro redefined differently");
            return;
        }
    }
    Macro* slot = add(m.name);
    if (slot) *slot = m;
}

void Pp::do_version(const Token* t, size_t n) {
    if (!n || t[0].kind != T::kIntLit) {
        error(n ? t[0] : raw[pos - 1], "expected version number after #version");
        return;
    }
    if (any_token || version_set) {
        error(t[0], "#version must occur before anything else in the shader");
        return;
    }
    if (n > 1) {
        error(t[1], "unexpected tokens after #version");
        return;
    }
    const uint32_t v = t[0].val;
    if (v == 100) {
        sh.es = true;
    } else if ((v == 110 || v == 120) && !sh.opt.es) {
        sh.es = false;
    } else {
        Str s;
        s << "unsupported GLSL version " << v;
        error(t[0], s.c_str());
        return;
    }
    sh.version = static_cast<uint16_t>(v);
    version_set = true;
}

void Pp::do_extension(const Token* t, size_t n) {
    if (n != 3 || t[0].kind != T::kIdent || t[1].kind != T::kColon || t[2].kind != T::kIdent) {
        error(n ? t[0] : raw[pos - 1], "invalid #extension directive");
        return;
    }
    const char* nm = sh.names.str(t[0].val);
    const char* bh = sh.names.str(t[2].val);
    const bool req = str_eq(bh, "require"), en = str_eq(bh, "enable"), warn_ = str_eq(bh, "warn"), dis = str_eq(bh, "disable");
    if (!req && !en && !warn_ && !dis) {
        error(t[2], "unknown extension behavior");
        return;
    }
    if (str_eq(nm, "all")) {
        if (req || en) error(t[2], "extension 'all' only accepts 'warn' or 'disable'");
        else
            for (uint32_t& e : ext) e = warn_;
        return;
    }
    const uint32_t id = ext_id(nm);
    if (id == kNone || (id == kExtDerivatives && !sh.es) || (id == kExtTexRect && sh.es)) {
        Str s;
        s << "extension '" << nm << "' is not supported";
        if (req) error(t[0], s.c_str());
        else if (!dis) warn(t[0], s.c_str());
        return;
    }
    ext[id] = !dis;
}

void Pp::do_line(const Token* t, size_t n) {
    Vec<Token> ex;
    expand(t, n, ex);
    if (ex.empty() || ex.size() > 2 || ex[0].kind != T::kIntLit || (ex.size() == 2 && ex[1].kind != T::kIntLit)) {
        error(n ? t[0] : raw[pos - 1], "invalid #line directive");
        return;
    }
    const Token& at = n ? t[0] : raw[pos - 1];
    line_off = static_cast<int32_t>(ex[0].val) - static_cast<int32_t>(at.line + 1);
    if (ex.size() == 2) file = static_cast<uint16_t>(ex[1].val);
}

void Pp::do_if(const Token* t, size_t n) {
    int32_t v = 0;
    if (!eval_expr(t, n, v)) v = 0;
    Cond& c = conds.back();
    c.active = v != 0 && !c.taken;
    if (c.active) c.taken = true;
}

bool parent_active(const Vec<Cond>& c) {
    for (size_t k = 0; k + 1 < c.size(); ++k)
        if (!c[k].active) return false;
    return true;
}
bool all_active(const Vec<Cond>& c) {
    for (const Cond& x : c)
        if (!x.active) return false;
    return true;
}

void Pp::directive(Vec<Token>& /*out*/) {
    ++pos;
    Vec<Token> line;
    while (pos < raw.size() && raw[pos].kind != T::kNewline) line.push(raw[pos++]);
    ++pos;
    if (line.empty()) return;
    const Token& d = line[0];
    const Token* args = line.data() + 1;
    const size_t na = line.size() - 1;
    const char* dn = d.kind == T::kIdent ? sh.names.str(d.val) : "";
    const bool active = all_active(conds);
    auto is = [&](const char* s) { return str_eq(dn, s); };
    if (is("version")) {
        if (active) do_version(args, na);
        return;
    }
    any_token = true;
    if (is("if") || is("ifdef") || is("ifndef")) {
        Cond c{false, false, false};
        conds.push(c);
        if (!active) {
            conds.back().taken = true;
            return;
        }
        if (is("if")) {
            do_if(args, na);
        } else {
            if (na != 1 || args[0].kind != T::kIdent) {
                error(d, "expected a macro name");
                return;
            }
            const bool def = find(args[0].val) != nullptr;
            conds.back().active = conds.back().taken = is("ifdef") ? def : !def;
        }
        return;
    }
    if (is("elif") || is("else") || is("endif")) {
        if (conds.empty()) {
            error(d, "unmatched conditional directive");
            return;
        }
        if (is("endif")) {
            conds.pop();
            return;
        }
        Cond& c = conds.back();
        if (c.seen_else) {
            error(d, is("else") ? "duplicate #else" : "#elif after #else");
            return;
        }
        if (!parent_active(conds)) return;
        if (is("else")) {
            c.seen_else = true;
            c.active = !c.taken;
            c.taken = true;
        } else if (c.taken) {
            c.active = false;
        } else {
            do_if(args, na);
        }
        return;
    }
    if (!active) return;
    if (is("define")) do_define(args, na);
    else if (is("undef")) {
        if (na != 1 || args[0].kind != T::kIdent) error(d, "expected a macro name");
        else if (Macro* m = find(args[0].val)) {
            if (m->predef) error(args[0], "cannot undefine a predefined macro");
            else m->defined = false;
        }
    } else if (is("error")) {
        Str s;
        s << "#error";
        if (na) {
            const uint32_t st = args[0].off;
            uint32_t en = st;
            while (en < len && src[en] != '\n' && src[en] != '\r') ++en;
            s << ' ';
            s.put(src + st, en - st);
        }
        error(d, s.c_str());
    } else if (is("pragma")) {
    } else if (is("extension")) {
        do_extension(args, na);
    } else if (is("line")) {
        do_line(args, na);
    } else {
        error(d, "invalid preprocessor directive");
    }
}

bool Pp::run(Vec<Token>& out) {
    Lexer lx{sh, src, len};
    if (!lx.run(raw)) return false;
    // #version can only be the first directive; find it before classifying keywords
    for (size_t k = 0; k < raw.size(); ++k) {
        if (raw[k].kind == T::kNewline) continue;
        if (raw[k].kind == T::kHash && k + 2 < raw.size() && raw[k + 1].kind == T::kIdent &&
            str_eq(sh.names.str(raw[k + 1].val), "version")) {
            pos = k;
            directive(out);
            if (!ok) return false;
        }
        break;
    }
    init_keywords();
    predefine("__LINE__", 0, 1);
    predefine("__FILE__", 0, 2);
    predefine("__VERSION__", sh.version);
    if (sh.es) {
        predefine("GL_ES", 1);
        if (sh.stage == Stage::kFragment) predefine("GL_FRAGMENT_PRECISION_HIGH", 1);
        predefine("GL_OES_standard_derivatives", 1);
    } else {
        predefine("GL_ARB_texture_rectangle", 1);
    }
    while (pos < raw.size()) {
        const Token& t = raw[pos];
        if (t.kind == T::kNewline) {
            ++pos;
            continue;
        }
        if (t.kind == T::kHash && (t.flags & kTokBol)) {
            directive(out);
            continue;
        }
        if (!all_active(conds)) {
            while (pos < raw.size() && raw[pos].kind != T::kNewline) ++pos;
            continue;
        }
        any_token = true;
        Exp e(*this);
        e.main = true;
        Token x;
        while (e.next(x)) {
            if (x.kind == T::kNewline) break;
            emit(x, out);
        }
        if (!ok) break;
    }
    if (!conds.empty()) {
        Token last = raw.back();
        error(last, "unterminated #if/#ifdef/#ifndef");
    }
    Token eof = raw.back();
    eof.kind = T::kEof;
    eof.line = lline(eof), eof.file = file;
    out.push(eof);
    return ok && !out.failed() && !sh.names.pool.failed();
}

} // namespace

uint32_t ext_id(const char* name) {
    for (uint32_t i = 0; i < kNumExt; ++i)
        if (str_eq(name, kExtNames[i])) return i;
    return kNone;
}

bool preprocess(Shader& sh, const char* src, size_t len, Vec<Token>& out, Vec<uint32_t>& extensions) {
    extensions.resize(kNumExt);
    Pp pp(sh, src, len, extensions);
    return pp.run(out);
}

bool tokenize_plain(Shader& sh, const char* src, size_t len, Vec<Token>& out) {
    Vec<uint32_t> ext;
    ext.resize(kNumExt);
    Pp pp(sh, src, len, ext);
    Lexer lx{sh, src, len};
    if (!lx.run(pp.raw)) return false;
    pp.init_keywords();
    for (const Token& t : pp.raw)
        if (t.kind != T::kNewline) pp.emit(t, out);
    Token eof;
    eof.kind = T::kEof;
    out.push(eof);
    return pp.ok;
}

} // namespace gpu::shader::glsl
