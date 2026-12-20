// Rasterizer-discard transform feedback on GFX10.3.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/pipe.h"

namespace fb::rdna::stream {

// Assemble one restart-free run in GS input order. Each row is consumed by
// one compute invocation. Restart resets strip parity but not primitive ID.
inline bool assemble(gpu::Vec<uint32_t>& ids, const uint32_t* v, uint32_t n, abi::PipePrim mode, bool first) {
    using M = abi::PipePrim;
    auto put = [&](auto... values) { return (ids.push(abi::cpu_to_le32(values)) && ...); };
    switch (mode) {
    case M::kPoints: case M::kLines: case M::kTriangles: case M::kLinesAdj: case M::kTrianglesAdj: {
        const uint32_t width = mode == M::kPoints ? 1 : mode == M::kLines ? 2 : mode == M::kTriangles ? 3 :
                               mode == M::kLinesAdj ? 4 : 6;
        for (uint32_t i = 0; i < n - n % width; ++i)
            if (!put(v[i])) return false;
        break;
    }
    case M::kLineStrip: case M::kLineLoop:
        for (uint32_t i = 1; i < n; ++i)
            if (!put(v[i - 1], v[i])) return false;
        if (mode == M::kLineLoop && n >= 2 && !put(v[n - 1], v[0])) return false;
        break;
    case M::kLineStripAdj:
        for (uint32_t i = 3; i < n; ++i)
            if (!put(v[i - 3], v[i - 2], v[i - 1], v[i])) return false;
        break;
    case M::kTriangleFan:
        for (uint32_t i = 2; i < n; ++i)
            if (!(first ? put(v[i - 1], v[i], v[0]) : put(v[0], v[i - 1], v[i]))) return false;
        break;
    case M::kTriangleStrip:
        for (uint32_t i = 2; i < n; ++i) {
            const uint32_t a = v[i - 2], b = v[i - 1], c = v[i];
            if (!(i & 1 ? (first ? put(a, c, b) : put(b, a, c)) : put(a, b, c))) return false;
        }
        break;
    case M::kTriangleStripAdj:
        for (uint32_t i = 0; i + 5 < n; i += 2) {
            const uint32_t before = v[i ? i - 2 : 1], after = v[i + 7 < n ? i + 6 : i + 5];
            if (!(i & 2 ? put(v[i + 2], before, v[i], v[i + 3], v[i + 4], after)
                        : put(v[i], before, v[i + 2], after, v[i + 4], v[i + 3]))) return false;
        }
        break;
    default: return false;
    }
    return true;
}

namespace S = gpu::shader;
namespace P = gpu::pipe;

inline uint32_t find(const S::Module& m, S::Sem sem, uint32_t index) {
    for (uint32_t i = 0; i < m.outputs.size(); ++i)
        if (m.outputs[i].sem == sem && m.outputs[i].index == index) return i;
    return S::kNoRel;
}

// One invocation per assembled primitive. A fixed, unconditional point
// emission count gives every invocation an ordered, disjoint output range.
inline bool lower(const P::State& st, S::Module& m, uint32_t& emits, bool serial = false,
                  const uint8_t* params = nullptr, uint32_t nparams = 0) {
    using namespace gpu::shader;
    const Module& vs = *st.vs_ir;
    const Module* tes = st.tes_ir;
    if (tes && (serial || !st.gs_ir || !st.fs_ir || st.nattrib)) return false;
    const Module* gs = st.gs_ir;
    Module single;
    if (serial) {
        if (!gs || st.nattrib || gs->gs_in != GsPrim::kPoints) return false;
        if (gs->gs_invocations > 1) {
            if (lower_gs_invocations(*gs, single)) return false;
            gs = &single;
        }
    }
    const auto& so = st.so;
    const uint32_t nv = gs ? gs_prim_vertices(gs->gs_in) : 1;
    if (vs.stage != Stage::kVertex || (gs && (gs->stage != Stage::kGeometry || !nv ||
        gs->gs_out != GsPrim::kPoints || gs->gs_invocations != 1))) return false;
    m.stage = Stage::kCompute;
    m.local_size[0] = serial ? 1 : 64;
    if (serial) for (uint32_t i = 0; i < so.nbuf; ++i) m.sbuf(2 + i, true);
    if (tes) m.sbuf(2, true);
    m.sbuf(0, true);
    m.sbuf(1, false);
    m.cbuf(0, 1);
    const auto pid = isrc(m.input(Sem::kGlobalId), swz_rep(0));
    const auto imm = [&](uint32_t n) { return msrc(m.imm_u(n, 0, 0, 0), swz_rep(0)); };
    const auto scalar = [](uint32_t r) { return rdst(r, 1); };
    const auto addr = m.temp(), index = m.temp(), vid = m.temp(), out = m.temp(), tmp = m.temp();
    const auto coords = tes ? m.temp() : 0, patch = tes ? m.temp() : 0, raster = tes ? m.temp() : 0;
    const auto evaluated = tes ? m.temp(tes->outputs.size() * nv) : 0;
    const auto vary = m.temp(vs.outputs.size() * nv);
    if (gs) for (uint32_t i = 0; i < vs.outputs.size(); ++i) m.array(vary + i * nv, nv);
    // Variable emission needs a prefix count. A single lane walks short
    // point lists in order, keeping one output cursor per stream.
    const auto counts = serial ? m.temp() : 0, limit = serial ? m.temp() : 0;
    if (serial) {
        m.emit(Op::kMov, rdst(counts), imm(0));
        m.emit(Op::kMov, scalar(index), imm(0));
        m.emit(Op::kLoop);
        m.emit(Op::kIEq, scalar(tmp), rsrc(index), csrc(0, 0, swz_rep(0)));
        m.emit(Op::kIf, {}, rsrc(tmp));
        m.emit(Op::kBreak);
        m.emit(Op::kEndIf);
        m.emit(Op::kMov, scalar(limit), imm(0));
    } else {
        m.emit(Op::kULt, scalar(tmp), pid, csrc(0, 0, swz_rep(0)));
        m.emit(Op::kIf, {}, rsrc(tmp));
        m.emit(Op::kIMul, scalar(index), pid, imm(tes ? 64 : nv * 4));
        m.emit(Op::kIMul, scalar(out), pid, csrc(0, 0, swz_rep(1)));
        if (tes) {
            m.emit(Op::kIAdd, scalar(addr), rsrc(index), imm(12));
            m.emit(Op::kLdG, scalar(patch), rsrc(addr)).unit = 1;
            m.emit(Op::kIMul, scalar(raster), pid, csrc(0, 0, swz_rep(2)));
        }
    }
    for (uint32_t slot = 0; slot < P::kMaxVertexBuffers; ++slot)
        for (uint32_t k = 0; k < st.nattrib; ++k)
            if (st.attrib[k].slot == slot) {
                m.sbuf(2 + slot, false);
                break;
            }
    emits = 0;
    auto capture = [&](const Module& stage, uint32_t base, uint32_t stream = 0) {
        const auto cursor = rsrc(counts, swz_rep(stream));
        if (serial) {
            m.emit(Op::kULt, scalar(tmp), rsrc(limit), imm(gs->gs_max_vertices));
            m.emit(Op::kIf, {}, rsrc(tmp));
        }
        for (uint32_t i = 0; i < so.ndecl; ++i) {
            const auto& c = so.decl[i];
            if (serial && c.stream != stream) continue;
            if (c.buffer >= so.nbuf) return false;
            const auto& b = so.buf[c.buffer];
            const uint32_t o = find(stage, c.sem, c.index);
            if (o == kNoRel || (!serial && (c.buffer || c.stream)) || b.stream != c.stream || !c.count || c.first + c.count > 4 ||
                c.offset + 4u * c.count > b.stride) return false;
            if (serial) m.emit(Op::kIMul, scalar(out), cursor, imm(b.stride));
            m.emit(Op::kIAdd, scalar(addr), rsrc(out), imm((serial ? 0 : emits * b.stride) + c.offset));
            Dst store{};
            store.mask = (1u << c.count) - 1u;
            m.emit(Op::kStG, store, rsrc(addr), rsrc(base + o, swz(c.first, (c.first + 1) & 3,
                                                                  (c.first + 2) & 3, (c.first + 3) & 3))).unit = serial ? 2 + c.buffer : 0;
        }
        if (serial) {
            m.emit(Op::kIAdd, rdst(counts, 1u << stream), cursor, imm(1));
            m.emit(Op::kIAdd, scalar(limit), rsrc(limit), imm(1));
            m.emit(Op::kEndIf);
        }
        if (tes) {
            // Emit clip position and the linked pixel inputs alongside feedback.
            for (uint32_t i = 0; i <= nparams; ++i) {
                const auto o = i ? find(stage, st.fs_ir->inputs[params[i - 1]].sem, st.fs_ir->inputs[params[i - 1]].index)
                                 : find(stage, Sem::kPosition, 0);
                if (o == kNoRel) return false;
                m.emit(Op::kIAdd, scalar(addr), rsrc(raster), imm(16 * (emits * (nparams + 1) + i)));
                Dst dst{};
                dst.mask = 15;
                m.emit(Op::kStG, dst, rsrc(addr), rsrc(base + o)).unit = 2;
            }
        }
        ++emits;
        return true;
    };
    uint32_t attrib[kMaxIo]{};
    auto stage = [&](const Module& src, bool geom) {
        const bool eval = &src == tes;
        if (!src.sbufs.empty() || !src.images.empty() || !src.samplers.empty() || !src.arrays.empty() ||
            src.temps > 48 || src.code.size() > 512) return false;
        for (const auto& cb : src.cbufs) {
            if (tes || cb.binding != 0) return false;
            m.cbuf(geom ? 2 : 1, cb.vec4s);
        }
        const uint32_t temps = m.temp(src.temps), outputs = geom ? m.temp(src.outputs.size()) : eval ? evaluated : vary;
        const uint32_t constants = m.imm.size() / 4;
        for (auto word : src.imm) if (!m.imm.push(word)) return false;
        for (uint32_t v = 0; v < (geom ? 1 : nv); ++v) {
            if (eval) {
                m.emit(Op::kIAdd, scalar(addr), rsrc(index), imm(16 + v * 16));
                m.emit(Op::kLdG, rdst(coords), rsrc(addr)).unit = 1;
            } else if (!geom) {
                m.emit(Op::kIAdd, scalar(addr), rsrc(index), imm(v * 4));
                m.emit(Op::kLdG, scalar(vid), rsrc(addr)).unit = 1;
                for (uint32_t j = 0; j < vs.inputs.size(); ++j) {
                    const auto& in = vs.inputs[j];
                    if (in.sem != Sem::kGeneric) continue;
                    const P::Attrib* a = nullptr;
                    for (uint32_t k = 0; k < st.nattrib; ++k)
                        if (st.attrib[k].location == in.index) a = &st.attrib[k];
                    if (!a || a->slot >= P::kMaxVertexBuffers || gs) return false;
                    const auto& vb = st.vb[a->slot];
                    using F = abi::PipeFmt;
                    switch (a->fmt) {
                    case F::kR32Float: case F::kR32G32Float: case F::kR32G32B32Float: case F::kR32G32B32A32Float:
                    case F::kR32Uint: case F::kR32G32Uint: case F::kR32G32B32Uint: case F::kR32G32B32A32Uint:
                    case F::kR32Sint: case F::kR32G32Sint: case F::kR32G32B32Sint: case F::kR32G32B32A32Sint: break;
                    default: return false;
                    }
                    const uint32_t mask = (1u << P::fmt_info(a->fmt).comps) - 1;
                    if (vb.divisor || ((vb.stride | a->offset) & 3u)) return false;
                    attrib[j] = m.temp();
                    m.emit(Op::kIMul, scalar(addr), rsrc(vid), imm(vb.stride));
                    m.emit(Op::kIAdd, scalar(addr), rsrc(addr), imm(a->offset));
                    m.emit(Op::kMov, rdst(attrib[j]), msrc(m.imm_u(0, 0, 0, P::fmt_is_integer(a->fmt) ? 1 : 0x3f800000u)));
                    m.emit(Op::kLdG, rdst(attrib[j], mask), rsrc(addr)).unit = 2 + a->slot;
                }
            }
            uint32_t nesting = 0;
            for (Inst i : src.code) {
                if (i.op == Op::kEmit) {
                    if (!geom || (!serial && (nesting || i.unit || emits >= src.gs_max_vertices)) || !capture(src, outputs, i.unit)) return false;
                    continue;
                }
                if (i.op == Op::kEndPrim) continue;
                if (i.op == Op::kRet || i.op == Op::kKill) return false;
                if (i.op == Op::kIf || i.op == Op::kLoop) ++nesting;
                if (i.op == Op::kEndIf || i.op == Op::kEndLoop) --nesting;
                if (i.dst.rel != kNoRel) return false;
                if (i.dst.file == File::kTemp) i.dst.index += temps;
                else if (i.dst.file == File::kOutput) {
                    i.dst.file = File::kTemp;
                    i.dst.index = outputs + (geom ? i.dst.index : i.dst.index * nv + v);
                }
                for (auto& a : i.src) {
                    if (a.rel != kNoRel) a.rel += temps;
                    switch (a.file) {
                    case File::kNone: break;
                    case File::kConst:
                        if (a.buf) return false;
                        a.buf = geom ? 2 : 1;
                        break;
                    case File::kTemp: a.index += temps; break;
                    case File::kImm: a.index += constants; break;
                    case File::kInput: {
                        const auto& in = src.inputs[a.index];
                        if (tes && (eval || geom) && in.sem == Sem::kPrimitiveId) {
                            a.file = File::kTemp, a.index = patch, a.swizzle = swz_rep(0);
                        } else if (eval && in.sem == Sem::kTessCoord) {
                            a.file = File::kTemp, a.index = coords;
                        } else if (!geom && !eval && in.sem == Sem::kVertexId) {
                            a.file = File::kTemp, a.index = vid, a.swizzle = swz_rep(0);
                        } else if (!geom && !eval && in.sem == Sem::kGeneric) {
                            a.file = File::kTemp, a.index = attrib[a.index];
                        } else if (geom && in.sem == Sem::kPrimitiveId) {
                            if (serial) m.emit(Op::kUShr, scalar(tmp), rsrc(index), imm(2));
                            a.file = serial ? File::kTemp : File::kInput;
                            a.index = serial ? tmp : pid.index, a.swizzle = swz_rep(0);
                        } else if (geom || eval) {
                            const auto o = find(geom && tes ? *tes : vs, in.sem, in.index);
                            if (o == kNoRel || a.buf >= nv || (a.rel != kNoRel && a.buf)) return false;
                            a.file = File::kTemp, a.index = (geom && tes ? evaluated : vary) + o * nv + a.buf, a.buf = 0;
                        } else return false;
                        break;
                    }
                    default: return false;
                    }
                }
                if (!m.code.push(i)) return false;
            }
        }
        return true;
    };
    if (!stage(vs, false) || (tes && !stage(*tes, false)) || !(gs ? stage(*gs, true) : capture(vs, vary))) return false;
    if (serial) {
        m.emit(Op::kIAdd, scalar(index), rsrc(index), imm(4));
        m.emit(Op::kEndLoop);
        Dst dst{};
        dst.mask = 15;
        m.emit(Op::kStG, dst, imm(0), rsrc(counts));
    } else m.emit(Op::kEndIf);
    return emits && !m.failed();
}

} // namespace fb::rdna::stream
