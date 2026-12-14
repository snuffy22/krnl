// GLSL program linker: uniform/sampler layout, varying matching, attribute locations, reflection
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/shader/glsl/internal.h"

namespace gpu::shader::glsl {
namespace {

constexpr uint32_t kMaxAttribLocs = 16, kMaxIoSlots = 32;

struct UniSym {
    const Shader* sh[2] = {nullptr, nullptr};
    uint32_t sym[2] = {kNone, kNone};
    Type type;     // declared type (from the first stage)
    uint32_t size = 0; // active array size
    uint32_t slot = kNone, samp = kNone;
    uint8_t stages = 0;
};

struct Linker {
    const Shader& vs;
    const Shader& fs;
    Program& p;
    bool ok = true;
    Vec<Use> use[2];
    Vec<uint8_t> fused[2];
    Vec<SymLink> links[2];
    Vec<UniSym> unis;

    Linker(const Shader& v, const Shader& f, Program& out) : vs(v), fs(f), p(out) {}

    const Shader& st(int i) const { return i ? fs : vs; }
    void error(const char* a, const char* b = "", const char* c = "") {
        Str s;
        s << "error: " << a << b << c << '\n';
        log_str(p.log, s.c_str());
        ok = false;
    }
    uint32_t add_str(const char* s) {
        const uint32_t off = static_cast<uint32_t>(p.strings.size());
        while (*s) p.strings.push(*s++);
        p.strings.push(0);
        return off;
    }
    uint32_t find_sym(const Shader& sh, const char* name) const {
        for (uint32_t i = 0; i < sh.syms.size(); ++i)
            if ((sh.syms[i].flags & kSymGlobal) && str_eq(sh.names.str(sh.syms[i].name), name)) return i;
        return kNone;
    }

    uint32_t active_size(const Type& t, const Use& u, uint32_t dflt) const {
        if (!t.arr()) return 0;
        if ((u.flags & kSymDynIndex) || u.max_index < 0) return t.array > 0 ? static_cast<uint32_t>(t.array) : dflt;
        return static_cast<uint32_t>(u.max_index + 1);
    }

    void gather_uniforms();
    void layout_uniforms();
    void flatten(const UniSym& u, const Type& t, Str& name, uint32_t slot, uint32_t samp, uint32_t n, bool top);
    void defaults(const UniSym& u);
    void varyings();
    void attributes(const AttribBinding* binds, size_t nb);
    void io_sizes(int s);
    bool lower(int s, Module& m);
    bool run(const AttribBinding* binds, size_t nb);
};

void Linker::gather_uniforms() {
    for (int s = 0; s < 2; ++s) {
        const Shader& sh = st(s);
        for (uint32_t i = 0; i < sh.syms.size(); ++i) {
            const Symbol& sy = sh.syms[i];
            if (sy.qual != Qual::kUniform || !(use[s][i].flags & kSymUsed)) continue;
            const char* nm = sh.names.str(sy.name);
            UniSym* u = nullptr;
            for (UniSym& x : unis) {
                const int o = x.sh[0] ? 0 : 1;
                if (str_eq(x.sh[o]->names.str(x.sh[o]->syms[x.sym[o]].name), nm)) u = &x;
            }
            if (!u) {
                UniSym n;
                n.type = sy.type;
                unis.push(n);
                u = &unis.back();
            } else {
                const int o = u->sh[0] ? 0 : 1;
                const Symbol& other = u->sh[o]->syms[u->sym[o]];
                if (!same_struct_types(*u->sh[o], other.type, sh, sy.type)) {
                    error("uniform '", nm, "' declared with different types in the vertex and fragment shader");
                    continue;
                }
                const bool ia = other.value != kNone, ib = sy.value != kNone;
                if (ia != ib) {
                    error("uniform '", nm, "' initialized in only one shader");
                } else if (ia) {
                    const uint32_t n = comps(sh, sy.type);
                    for (uint32_t k = 0; k < n; ++k)
                        if (u->sh[o]->consts[other.value + k] != sh.consts[sy.value + k]) {
                            error("uniform '", nm, "' initialized differently in the vertex and fragment shader");
                            break;
                        }
                }
            }
            u->sh[s] = &sh, u->sym[s] = i, u->stages |= static_cast<uint8_t>(1u << s);
        }
    }
}

void Linker::layout_uniforms() {
    uint32_t next = 0, nsamp = 0, ssamp[2] = {0, 0};
    for (UniSym& u : unis) {
        uint32_t size = 0;
        for (int s = 0; s < 2; ++s) {
            if (u.sym[s] == kNone) continue;
            const uint32_t dflt = 1;
            const uint32_t a = active_size(u.type, use[s][u.sym[s]], dflt);
            if (a > size) size = a;
        }
        u.size = size;
        Type t = u.type;
        if (t.arr()) t.array = static_cast<int32_t>(size);
        const int o = u.sh[0] ? 0 : 1;
        const uint32_t ns = slots(*u.sh[o], t), nsm = samplers(*u.sh[o], t);
        if (ns) u.slot = next, next += ns;
        if (nsm) {
            u.samp = nsamp, nsamp += nsm;
            for (int s = 0; s < 2; ++s)
                if (u.stages & (1u << s)) ssamp[s] += nsm;
        }
        for (int s = 0; s < 2; ++s)
            if (u.sym[s] != kNone) links[s][u.sym[s]] = {u.slot, u.samp, size};
    }
    p.uniform_vec4s = next, p.uniform_bytes = next * 16;
    const Options& opt = vs.opt;
    if (next > opt.max_uniform_vec4s) {
        Str s;
        s << next << " uniform vec4 slots used, limit is " << opt.max_uniform_vec4s;
        error("too many uniforms: ", s.c_str());
    }
    if (ssamp[0] > opt.max_vertex_texture_units || ssamp[1] > opt.max_texture_image_units || nsamp > 32)
        error("too many samplers");
    p.defaults.resize(static_cast<size_t>(next) * 4);
    p.samplers.resize(nsamp);
    for (const UniSym& u : unis) {
        const int o = u.sh[0] ? 0 : 1;
        Str name;
        name << u.sh[o]->names.str(u.sh[o]->syms[u.sym[o]].name);
        Type t = u.type;
        if (t.arr()) t.array = static_cast<int32_t>(u.size);
        flatten(u, t, name, u.slot, u.samp, u.size, true);
        defaults(u);
    }
}

void Linker::flatten(const UniSym& u, const Type& t, Str& name, uint32_t slot, uint32_t samp, uint32_t n, bool top) {
    const int o = u.sh[0] ? 0 : 1;
    const Shader& sh = *u.sh[o];
    const Type e = t.elem();
    const uint32_t cnt = t.arr() ? (top ? n : static_cast<uint32_t>(t.array)) : 1;
    const size_t mark = name.v.size();
    if (e.base == Base::kStruct) {
        for (uint32_t i = 0; i < cnt; ++i) {
            if (t.arr()) name << '[' << i << ']';
            const size_t m2 = name.v.size();
            uint32_t ms = slot + i * slots(sh, e), mp = samp + i * samplers(sh, e);
            const Struct& s = sh.structs[e.strct];
            for (uint32_t k = 0; k < s.count; ++k) {
                const Member& mb = sh.members[s.first + k];
                name << '.' << sh.names.str(mb.name);
                flatten(u, mb.type, name, ms, mp, 0, false);
                ms += slots(sh, mb.type), mp += samplers(sh, mb.type);
                name.v.resize(m2);
            }
            name.v.resize(mark);
        }
        return;
    }
    Uniform un;
    un.name = add_str(name.c_str());
    un.type = gl_type(e);
    un.array = cnt, un.is_array = t.arr();
    un.cols = e.cols, un.rows = e.rows;
    un.stages = u.stages;
    un.builtin = (sh.syms[u.sym[o]].flags & kSymBuiltin) != 0;
    un.has_init = sh.syms[u.sym[o]].value != kNone;
    if (e.base == Base::kSampler) {
        un.sampler = samp;
        un.rows = un.cols = 1;
        for (uint32_t i = 0; i < cnt; ++i)
            if (samp + i < p.samplers.size())
                p.samplers[samp + i] = {static_cast<uint32_t>(p.uniforms.size()), i, samp_target(e.samp), u.stages};
    } else {
        un.offset = slot;
    }
    p.uniforms.push(un);
}

void Linker::defaults(const UniSym& u) {
    const int o = u.sh[0] ? 0 : 1;
    const Shader& sh = *u.sh[o];
    const Symbol& sy = sh.syms[u.sym[o]];
    if (sy.value == kNone || u.slot == kNone) return;
    Vec<SlotDesc> sl;
    slot_list(sh, sy.type, sl);
    Type t = u.type;
    if (t.arr()) t.array = static_cast<int32_t>(u.size);
    const uint32_t ns = slots(sh, t);
    for (uint32_t k = 0; k < sl.size() && k < ns; ++k)
        for (uint8_t c = 0; c < sl[k].n; ++c) p.defaults[(u.slot + k) * 4 + c] = sh.consts[sy.value + sl[k].comp + c];
}

void Linker::varyings() {
    uint32_t next = 0;
    for (uint32_t i = 0; i < fs.syms.size(); ++i) {
        const Symbol& f = fs.syms[i];
        if (f.qual != Qual::kVarying || f.bi != Bi::kNone || !(use[1][i].flags & kSymUsed)) continue;
        const char* nm = fs.names.str(f.name);
        const uint32_t v = find_sym(vs, nm);
        if (v == kNone || vs.syms[v].qual != Qual::kVarying) {
            error("fragment shader varying '", nm, "' is not declared in the vertex shader");
            continue;
        }
        if (vs.syms[v].type != f.type) {
            error("varying '", nm, "' has different types in the vertex and fragment shader");
            continue;
        }
        if (!vs.es && vs.version >= 120 && ((vs.syms[v].flags ^ f.flags) & kSymInvariant))
            error("varying '", nm, "' has mismatched invariant qualifiers");
        const uint32_t n = slots(fs, f.type);
        links[1][i].slot = links[0][v].slot = next;
        links[1][i].size = links[0][v].size = f.type.arr() ? static_cast<uint32_t>(f.type.array) : 0;
        next += n;
    }
    p.varying_vec4s = next;
    uint32_t tc = 0;
    for (int s = 0; s < 2; ++s)
        for (uint32_t i = 0; i < st(s).prelude_syms; ++i)
            if (st(s).syms[i].bi == Bi::kTexCoord && links[s][i].size > tc) tc = links[s][i].size;
    if (next + tc > vs.opt.max_varying_vec4s) error("too many varyings");
}

void Linker::io_sizes(int s) {
    const Shader& sh = st(s);
    for (uint32_t i = 0; i < sh.syms.size(); ++i) {
        const Symbol& sy = sh.syms[i];
        if (!sy.type.arr() || !(use[s][i].flags & kSymUsed)) continue;
        if (sy.bi == Bi::kTexCoord) links[s][i].size = active_size(sy.type, use[s][i], sh.opt.max_texture_coords);
        else if (sy.bi == Bi::kFragData) links[s][i].size = active_size(sy.type, use[s][i], sh.opt.max_draw_buffers);
        else if (sy.type.array < 0 && sy.qual != Qual::kUniform) links[s][i].size = active_size(sy.type, use[s][i], 1);
    }
}

void Linker::attributes(const AttribBinding* binds, size_t nb) {
    uint32_t used = 0;
    struct Pending {
        uint32_t sym, locs;
    };
    Vec<Pending> autos;
    auto take = [&](uint32_t sym, uint32_t loc, uint32_t locs) {
        const char* nm = vs.names.str(vs.syms[sym].name);
        if (loc + locs > kMaxAttribLocs || loc + locs > vs.opt.max_vertex_attribs) {
            error("attribute '", nm, "' location out of range");
            return;
        }
        const uint32_t bits = ((1u << locs) - 1) << loc;
        if (used & bits) error("attribute '", nm, "' overlaps another active attribute location");
        used |= bits;
        links[0][sym].slot = loc;
        Attribute a;
        a.name = add_str(nm), a.type = gl_type(vs.syms[sym].type), a.location = static_cast<uint8_t>(loc);
        a.locs = static_cast<uint8_t>(locs), a.builtin = vs.syms[sym].bi == Bi::kAttrib;
        p.attribs.push(a);
    };
    for (uint32_t i = 0; i < vs.syms.size(); ++i) {
        const Symbol& s = vs.syms[i];
        if (!(use[0][i].flags & kSymUsed)) continue;
        if (s.bi == Bi::kAttrib) take(i, s.loc, 1);
    }
    for (uint32_t i = 0; i < vs.syms.size(); ++i) {
        const Symbol& s = vs.syms[i];
        if (s.qual != Qual::kAttribute || s.bi == Bi::kAttrib || !(use[0][i].flags & kSymUsed)) continue;
        const char* nm = vs.names.str(s.name);
        uint32_t loc = kNone;
        for (size_t b = 0; b < nb; ++b)
            if (binds[b].name && str_eq(binds[b].name, nm)) loc = binds[b].location;
        if (loc != kNone) take(i, loc, s.type.cols);
        else autos.push({i, s.type.cols});
    }
    for (const Pending& a : autos) {
        uint32_t loc = 0;
        const uint32_t bits = (1u << a.locs) - 1;
        while (loc + a.locs <= kMaxAttribLocs && (used & (bits << loc))) ++loc;
        if (loc + a.locs > kMaxAttribLocs) {
            error("too many vertex attributes");
            return;
        }
        take(a.sym, loc, a.locs);
    }
}

bool Linker::lower(int s, Module& m) {
    Vec<uint8_t> targets;
    for (const SamplerUnit& u : p.samplers) targets.push(static_cast<uint8_t>(u.target));
    LowerIn in{&st(s), links[s].data(), p.uniform_vec4s, targets.data(), static_cast<uint32_t>(targets.size()), &p.log};
    if (!lower_shader(in, m)) return false;
    optimize(m);
    if (m.outputs.size() > kMaxIoSlots || m.inputs.size() > kMaxIoSlots) {
        error(s ? "fragment" : "vertex", " shader exceeds the 32 input/output slot limit");
        return false;
    }
    const char* err = nullptr;
    if (!validate(m, &err)) {
        error("internal error: generated IR does not validate: ", err ? err : "?");
        return false;
    }
    return true;
}

bool Linker::run(const AttribBinding* binds, size_t nb) {
    if (!vs.ok || !fs.ok) {
        error("cannot link shaders that failed to compile");
        return false;
    }
    if (vs.stage != Stage::kVertex || fs.stage != Stage::kFragment) {
        error("link requires one vertex and one fragment shader");
        return false;
    }
    if (vs.es != fs.es) {
        error("cannot link GLSL ES and desktop GLSL shaders");
        return false;
    }
    for (int s = 0; s < 2; ++s) {
        if (st(s).main == kNone || st(s).fns[st(s).main].body == kNone) {
            error(s ? "fragment" : "vertex", " shader has no main() function");
            return false;
        }
        collect_uses(st(s), use[s], fused[s]);
        links[s].resize(st(s).syms.size());
    }
    // gl_ClipVertex needs all clip planes
    const uint32_t cv = find_sym(vs, "gl_ClipVertex");
    if (cv != kNone && (use[0][cv].flags & kSymWritten)) {
        p.flags |= kPrgClipVertex;
        const uint32_t cp = find_sym(vs, "gl_ClipPlane");
        if (cp != kNone) use[0][cp].flags |= kSymUsed | kSymDynIndex;
    }
    const uint32_t ps = find_sym(vs, "gl_PointSize");
    if (ps != kNone && (use[0][ps].flags & kSymWritten)) p.flags |= kPrgPointSize;
    if (fs.flags & kShDiscard) p.flags |= kPrgDiscard;
    if (fs.flags & kShFragDepth) p.flags |= kPrgFragDepth;
    if (fs.flags & kShFragData) p.flags |= kPrgFragData;
    gather_uniforms();
    layout_uniforms();
    io_sizes(0), io_sizes(1);
    varyings();
    attributes(binds, nb);
    if (!ok) return false;
    if (!lower(0, p.vs) || !lower(1, p.fs)) {
        ok = false;
        return false;
    }
    for (const Io& o : p.fs.outputs)
        if (o.sem == Sem::kColor) p.color_outputs |= 1u << o.index;
    return ok && !p.strings.failed() && !p.uniforms.failed() && !p.attribs.failed();
}

} // namespace

bool link(const Shader& vs, const Shader& fs, const AttribBinding* binds, size_t nbinds, Program& out) {
    // Field-wise reset avoids a memset of a large temporary in freestanding builds
    Module* mods[2] = {&out.vs, &out.fs};
    for (Module* m : mods) {
        m->stage = Stage::kVertex, m->early_depth = false, m->temps = 0;
        m->inputs.reset(), m->outputs.reset(), m->cbufs.reset(), m->samplers.reset(), m->arrays.reset();
        m->imm.reset(), m->code.reset();
    }
    out.ok = false, out.uniform_vec4s = out.uniform_bytes = out.varying_vec4s = out.color_outputs = out.flags = 0;
    out.strings.reset(), out.uniforms.reset(), out.samplers.reset(), out.attribs.reset(), out.defaults.reset();
    out.log.reset();
    Linker l(vs, fs, out);
    out.ok = l.run(binds, nbinds);
    if (out.strings.empty()) out.strings.push(0);
    log_str(out.log, "");
    return out.ok;
}

bool find_uniform(const Program& p, const char* name, size_t len, uint32_t& uniform, uint32_t& element) {
    for (uint32_t i = 0; i < p.uniforms.size(); ++i)
        if (str_eqn(name, len, p.str(p.uniforms[i].name))) {
            uniform = i, element = 0;
            return true;
        }
    if (!len || name[len - 1] != ']') return false;
    size_t lb = len - 1;
    while (lb > 0 && name[lb] != '[') --lb;
    if (name[lb] != '[' || lb + 2 > len - 1) return false;
    uint32_t idx = 0;
    for (size_t k = lb + 1; k < len - 1; ++k) {
        if (name[k] < '0' || name[k] > '9' || idx > 100000000u) return false;
        idx = idx * 10 + static_cast<uint32_t>(name[k] - '0');
    }
    for (uint32_t i = 0; i < p.uniforms.size(); ++i) {
        const Uniform& u = p.uniforms[i];
        if (u.is_array && idx < u.array && str_eqn(name, lb, p.str(u.name))) {
            uniform = i, element = idx;
            return true;
        }
    }
    return false;
}

int32_t find_attrib(const Program& p, const char* name, size_t len) {
    for (const Attribute& a : p.attribs)
        if (str_eqn(name, len, p.str(a.name))) return a.location;
    return -1;
}

} // namespace gpu::shader::glsl
