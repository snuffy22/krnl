// AMD RDNA wave32 code generation for the shared shader IR
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/amd-rdna/rdna_isa.h"
#include "drivers/amd-rdna/rdna_vertex.h"

namespace fb::rdna {
namespace {

namespace S = gpu::shader;
using S::Op;
using namespace isa;

// v0..2 = local ID (VS: v0 = vertex record), v3..6 = a pending destination, v7..9 = sources, v10..15 =
// instruction temporaries. Commit the entire write mask after all source reads:
// r.xy = r.yx and loads indexed by their own destination must work in place.
constexpr uint32_t D = 3, A = 7, B = 8, C = 9, T = 10, Addr = 11, FirstTemp = 16;

// s11 is scratch, s12..15 hold the V#, s16 saves EXEC around single instructions.
// Each control construct has a reconvergence mask, loops also have an iteration mask.
// Pixel shaders keep image and sampler descriptors from s88 on.
constexpr uint32_t Save = 16, StackTop = 88;
struct Block {
    bool loop;
    size_t start;
    uint32_t saved;
};

struct Compiler : Encoder {
    const S::Module& ir;
    gpu::Vec<Block> stack;
    uint32_t uniform_binding = S::kNoRel;
    FragmentIo* io = nullptr;
    const TypedImage* images = nullptr;
    uint32_t live = 0;
    const char* why = nullptr;
    bool instance_id = false;
    bool wqm_mode = false;

    const TessLayout* tess_tl = nullptr;
    uint32_t tess_base = FirstTemp; // saved tess VGPRs: LS-HS [patch_id, rel_patch, inv_id, lane_id], TES [u, v, rel_patch, patch_id]
    gpu::shader::Domain tess_dom = gpu::shader::Domain::kTriangles;
    bool tess_ls = false;

    const GsLayout* gs_gl = nullptr;
    uint32_t gs_base = FirstTemp; // saved GS VGPRs: [vtx01, vtx23, prim_id, vtx45, lane_id, emit_cnt, lane_base, invocation_id]

    static constexpr uint32_t kTessOcOff = 64, kTessWave = 65, kTessTfOff = 66, kTessHsCb = 68, kTessRingTab = 70;
    static constexpr uint32_t kGsWave = 65, kGs2VsOff = 66, kGsWaveId = 67, kGsCb = 68, kGsRingTab = 70;

    void buf_load_off(uint32_t dst, uint32_t vaddr, uint32_t soff_sgpr) {
        word(0xe030d000u); // BUFFER_LOAD_DWORD OFFEN, GLC, DLC (GFX10.3)
        word((soff_sgpr << 24) | 0x00030000u | (dst << 8) | vaddr);
        wait_vm();
    }
    void buf_store_off(uint32_t val, uint32_t vaddr, uint32_t soff_sgpr) {
        word(0xe0705000u); // BUFFER_STORE_DWORD OFFEN, GLC (GFX10.3)
        word((soff_sgpr << 24) | 0x00030000u | (val << 8) | vaddr);
        word(0xbbfd0000u); // S_WAITCNT_VSCNT null, 0
    }
    void lane_mask10(uint32_t dst, uint32_t count, uint32_t tmp) {
        word(0x92008000u | (tmp << 16) | count); // S_BFM_B32 tmp, count, 0
        word(0xbf0d8500u | count);               // S_BITCMP1_B32 count, 5
        word(0x850000c1u | (dst << 16) | (tmp << 8)); // S_CSELECT_B32 dst, -1, tmp
    }
    void lds_read(uint32_t dst, uint32_t addr) { ds(Op::kLdS, {}, addr, dst, 0, 0); }
    void lds_write(uint32_t addr, uint32_t val) { ds(Op::kStS, {}, addr, 0, val, 0); }
    void tess_vtx_idx(uint32_t dst, const S::Src& s, uint32_t max_cp) {
        imm(dst, s.buf);
        if (s.rel != S::kNoRel) v2(IAdd, dst, v(dst), temp(s.rel, s.rel_comp));
        // Clamp out-of-range vertex index to 0 to stay within patch bounds.
        cmp_imm(UGt, max_cp, dst);
        v2(Select, dst, kZero, dst);
    }

    Compiler(Isa isa, const S::Module& m, gpu::Vec<uint32_t>& out) : Encoder{isa, out}, ir(m) {}

    uint32_t first_temp = FirstTemp;
    uint32_t temp(uint32_t reg, uint32_t lane) const { return first_temp + reg * 4 + lane; }
    uint32_t vs_input(uint32_t i) const { return temp(ir.temps + i, 0); }
    const uint32_t* output_offsets = nullptr;
    uint32_t vs_output(uint32_t i) const {
        return vs_input(ir.inputs.size()) + (output_offsets ? output_offsets[i] : i * 4);
    }
    uint32_t gs_output(uint32_t i) const { return temp(ir.temps + i, 0); }
    uint32_t tex_ops() const {
        return ir.stage == S::Stage::kCompute ? temp(ir.temps, 0) : vs_output(static_cast<uint32_t>(ir.outputs.size()));
    }

    // Record of an instance rate attribute: the instance index / divisor in Addr.
    uint32_t instance_record(uint32_t divisor) {
        instance_id = true;
        const uint32_t x = instance_vgpr(gfx11());
        if (divisor == 1) return x;
        uint32_t l = 0;
        while ((1ull << l) < divisor) ++l;
        if (!(divisor & (divisor - 1))) {
            v2_imm(UShr, Addr, l, x);
            return Addr;
        }
        // Round-up multiply: q = (t + ((x - t) >> 1)) >> (l - 1), t = mulhi(x, m)
        const auto m = static_cast<uint32_t>(((1ull << 32) * ((1ull << l) - divisor)) / divisor + 1);
        mul_hi_imm(T, m, x);
        v2(ISub, Addr, v(x), T);
        v2_imm(UShr, Addr, 1, Addr);
        v2(IAdd, Addr, v(T), Addr);
        if (l > 1) v2_imm(UShr, Addr, l - 1, Addr);
        return Addr;
    }

    // One typed V# per bound input (vertex_descriptor): the hardware converts the
    // format and supplies (0,0,0,1) for absent components. An unbound input is a
    // raw current value.
    bool fetch_inputs(const gpu::pipe::State& st) {
        for (uint32_t i = 0; i < ir.inputs.size(); ++i) {
            const auto& in = ir.inputs[i];
            const uint32_t dst = vs_input(i);
            if (in.sem == S::Sem::kVertexId) {
                // The record number plus the draw's base, a dword after the V# table.
                word(0xf4000300u); // S_LOAD_DWORD s12, s[0:1]
                word((gfx11() ? 0xf8000000u : 0xfa000000u) | static_cast<uint32_t>(ir.inputs.size()) * 16u);
                wait_lgkm();
                v2(IAdd, dst, 12, 0);
                for (uint32_t c = 1; c < 4; ++c) copy(dst + c, dst);
                continue;
            }
            if (in.sem == S::Sem::kInstanceId) {
                // Zero-based; the draw programs the VGPR count (DrawState::instance_id).
                instance_id = true;
                for (uint32_t c = 0; c < 4; ++c) copy(dst + c, instance_vgpr(gfx11()));
                continue;
            }
            if (in.sem != S::Sem::kGeneric || in.index >= gpu::pipe::kMaxAttribs) return fail("vertex input semantic");
            const gpu::pipe::Attrib* attr = nullptr;
            for (uint32_t a = 0; a < st.nattrib; ++a)
                if (st.attrib[a].location == in.index) attr = &st.attrib[a];
            if (attr && attr->slot >= gpu::pipe::kMaxVertexBuffers) return fail("vertex buffer");
            const uint32_t divisor = attr ? st.vb[attr->slot].divisor : 0;
            const uint32_t record = divisor ? instance_record(divisor) : 0;
            descriptor(false, i);
            if (attr) {
                // BUFFER_LOAD_FORMAT_XYZW IDXEN, GLC, DLC
                word(gfx11() ? 0xe00c6000u : 0xe00ce000u);
                word((gfx11() ? 0x80830000u : 0x80030000u) | dst << 8 | record); // s[12:15], SOFFSET = 0
            } else {
                imm(Addr, 0);
                // BUFFER_LOAD_DWORDX4 / B128 OFFEN, GLC, DLC
                word(gfx11() ? 0xe05c6000u : 0xe038d000u);
                word((gfx11() ? 0x80430000u : 0x80030000u) | dst << 8 | Addr);
            }
            wait_vm();
        }
        return ok;
    }

    uint32_t sbuf_sgpr() const {
        return ir.stage == S::Stage::kCompute ? 0u : ir.stage == S::Stage::kTessEval ? 4u
               : ir.stage == S::Stage::kVertex ? 8u : 6u;
    }

    // Exports the outputs listed in params as PARAM0.., kUnlinked as filler.
    static constexpr uint8_t kUnlinked = 0xff;
    bool vertex(const gpu::pipe::State& st, uint32_t pos, const uint8_t* params, uint32_t count,
                uint32_t pos1, uint32_t pos2, uint32_t pos3, const uint32_t packed[8]) {
        // Unlike a compute return, every VS return must reach the exports
        // with its accumulated outputs. Preserve the original live lanes.
        if (gfx11()) ngg_begin(!ir.sbufs.empty(), !ir.samplers.empty());
        else {
            if (st.so.nbuf || !ir.sbufs.empty()) word(0xbe800404u | 8u << 16); // S_MOV_B64 s[8:9], s[4:5]
            if (!ir.samplers.empty()) word(0xbe800406u | 10u << 16); // S_MOV_B64 s[10:11], s[6:7]
            smov(4, kExec);
        }
        if (!fetch_inputs(st)) return false;
        // Keep a single uniform V# live across control flow and loops when no SSBOs clobber s[12:15].
        if (ir.cbufs.size() == 1 && ir.sbufs.empty()) {
            uniform_binding = ir.cbufs[0].binding;
            if (uniform_binding >= gpu::pipe::kMaxCbufs) return false;
            descriptor(true, uniform_binding);
        }
        for (uint32_t r = vs_output(0); r < vs_output(ir.outputs.size()); ++r) imm(r, 0);
        if (!run()) return false;
        // Unlinked slots repeat the position, the PS reads DEFAULT_VAL there.
        uint32_t regs[32];
        const uint32_t filler = vs_output(pos);
        if (count > 32) return false;
        for (uint32_t n = 0; n < count; ++n) regs[n] = params[n] == kUnlinked ? filler : vs_output(params[n]);
        if (gfx11()) {
            ngg_end(vs_output(pos), regs, count, T, pos1, pos2);
            return ok;
        }
        smov(kExec, 4);
        if (st.so.nbuf) {
            descriptor_from(sbuf_sgpr(), 0);
            imm(A, st.so.buf[0].stride);
            mul_lo(A, v(A), 0);
            for (uint32_t i = 0; i < st.so.ndecl; ++i) {
                const auto& c = st.so.decl[i];
                uint32_t o = 0;
                while (o < ir.outputs.size() && (ir.outputs[o].sem != c.sem || ir.outputs[o].index != c.index)) ++o;
                if (o == ir.outputs.size()) return false;
                for (uint32_t j = 0; j < c.count; ++j) {
                    v2_imm(IAdd, Addr, c.offset + j * 4, A);
                    buffer(Op::kStG, {}, Addr, vs_output(o) + c.first + j);
                }
            }
        }
        // Clip and cull distances have separate IR indices but share the
        // position exports. Reuse ALU scratch after the final instruction.
        for (uint32_t i = 0; i < 8; ++i)
            if (packed[i]) copy(4 + i, packed[i]);
        export4(12, vs_output(pos), !pos1); // POS0
        if (pos1) export4(13, pos1, !pos2);
        if (pos2) export4(14, pos2, !pos3);
        if (pos3) export4(15, pos3, true);
        for (uint32_t n = 0; n < count; ++n) export4(32 + n, regs[n]);
        if (!count) export4(32, filler); // VS_EXPORT_COUNT covers at least one parameter
        end();
        return ok;
    }

    // Helper lanes run in whole quads. Discarded lanes leave the live mask and
    // every reconvergence mask, returned lanes only the latter.
    bool fragment(bool wqm, uint32_t bary) {
        // GFX11 parameter loads also need whole quads.
        wqm_mode = wqm;
        smov(live, kExec);
        if (wqm || gfx11()) word(gfx11() ? 0xbefe1c7eu : 0xbefe097eu); // S_WQM_B32 EXEC
        if (!io->inputs(*this, ir, vs_input(0), bary)) return false;
        if (ir.cbufs.size() == 1 && ir.sbufs.empty()) {
            uniform_binding = ir.cbufs[0].binding;
            if (uniform_binding >= gpu::pipe::kMaxCbufs) return false;
            descriptor(true, uniform_binding);
        }
        for (uint32_t r = vs_output(0); r < tex_ops(); ++r) imm(r, 0);
        if (!run()) return false;
        smov(kExec, live);
        if (!io->exports(*this, ir, vs_output(0))) return false;
        end();
        return ok;
    }

    void derivative(bool y, uint32_t dst) { quad_diff(dst, A, T, y); }

    void local_index(uint32_t dst) {
        imm(dst, ir.local_size[1]);
        mul_lo(dst, v(dst), 2);
        v2(IAdd, dst, v(dst), 1);
        imm(T, ir.local_size[0]);
        mul_lo(dst, v(T), dst);
        v2(IAdd, dst, v(dst), 0);
    }

    void prologue() {
        if (ir.stage == S::Stage::kCompute && !ir.samplers.empty()) smov(7, 12); // save TGID.z before V# uses s[12:15]
        if (gfx11() && ir.stage == S::Stage::kCompute) { // 10 bits per dimension, unpack before overwriting X
            for (uint32_t c = 2; c; --c) {
                v2(UShr, c, kZero + 10 * c, 0);
                v2_imm(And, c, 1023, c);
            }
            v2_imm(And, 0, 1023, 0);
        }
        // Match initially zeroed IR temps and workgroup memory in gpu::sw.
        for (uint32_t r = first_temp; r < temp(ir.temps, 0); ++r) imm(r, 0);
        if (!ir.shared_bytes) return;
        local_index(A);
        v2(Shl, A, kZero + 2, A);
        imm(B, 0);
        smov(Save, kExec);
        const size_t start = code.size();
        cmp_imm(UGt, ir.shared_bytes, A);
        narrow();
        ds(Op::kStS, {}, A, 0, B, 0);
        v2_imm(IAdd, A, ir.local_size[0] * ir.local_size[1] * ir.local_size[2] * 4, A);
        repeat(start);
        smov(kExec, Save);
        barrier();
    }

    uint32_t tgid_sgpr(uint32_t c) const {
        return ir.samplers.empty() ? 8u + c : (c == 2 ? 7u : 10u + c);
    }

    void input(uint32_t dst, S::Sem sem, uint32_t c) {
        if (c == 3 || (sem == S::Sem::kLocalIndex && c)) return imm(dst, 0);
        switch (sem) {
        case S::Sem::kLocalId: copy(dst, c); break;
        case S::Sem::kGroupId: v1(Mov, dst, tgid_sgpr(c)); break;
        case S::Sem::kNumGroups: v1(Mov, dst, 4 + c); break;
        case S::Sem::kGlobalId:
            imm(dst, ir.local_size[c]);
            mul_lo(dst, tgid_sgpr(c), dst);
            v2(IAdd, dst, v(dst), c);
            break;
        case S::Sem::kLocalIndex: local_index(dst); break;
        default: ok = false; break;
        }
    }

    void constant(uint32_t dst, const S::Src& s, uint32_t c) {
        if (s.buf >= gpu::pipe::kMaxCbufs) {
            ok = false;
            return;
        }
        if (s.buf != uniform_binding) descriptor(true, s.buf);
        if (s.rel == S::kNoRel) {
            imm(dst, s.index * 16 + 4 * c);
        } else {
            // Limit the index before scaling. A negative or oversized index
            // must never wrap back into the constant buffer.
            uint32_t count = 0;
            for (const auto& cb : ir.cbufs)
                if (cb.binding == s.buf) count = cb.vec4s;
            imm(dst, s.index);
            v2(IAdd, dst, v(dst), temp(s.rel, s.rel_comp));
            cmp_imm(UGt, count, dst);
            v2(Shl, dst, kZero + 4, dst);
            v2(IAdd, dst, kZero + 4 * c, dst);
            v2(Select, dst, 196, dst); // invalid -> -4, outside all pipe constant buffers
        }
        buffer(Op::kLdG, {}, dst, dst);
    }

    // Indexed private arrays fit in the same VGPR file as direct temporaries.
    // An out-of-array index selects no element, even if another array is adjacent.
    template <class Body> void indexed(uint32_t base, uint32_t rel, Body body) {
        for (const auto& a : ir.arrays) {
            if (base < a.first || base - a.first >= a.len) continue;
            for (uint32_t r = a.first; r < a.first + a.len; ++r) {
                cmp_imm(IEq, r - base, rel);
                body(r);
            }
            return;
        }
        ok = false;
    }

    void commit(const S::Dst& d) {
        if (d.file == S::File::kOutput) {
            if (tess_tl && ir.stage == S::Stage::kTessCtrl) {
                const auto& o = ir.outputs[d.index];
                const int8_t slot = tess_tl->hs_out[d.index];
                if (slot >= 0) {
                    const bool patch = S::patch_io(o.sem);
                    if (patch) {
                        imm(Addr, (tess_tl->hs_p_slots + 2u) * 16u);
                        mul_lo(Addr, v(Addr), tess_base + 1); // rel_patch
                        v2_imm(IAdd, Addr, tess_tl->lds_hs_p + static_cast<uint32_t>(slot) * 16u, Addr);
                    } else {
                        imm(Addr, tess_tl->out_cp);
                        mul_lo(Addr, v(Addr), tess_base + 1); // rel_patch * out_cp
                        v2(IAdd, Addr, v(Addr), tess_base + 2); // + inv_id
                        imm(T, tess_tl->hs_v_slots * 16u);
                        mul_lo(Addr, v(T), Addr);
                        v2_imm(IAdd, Addr, tess_tl->lds_hs_v + static_cast<uint32_t>(slot) * 16u, Addr);
                    }
                    for (uint32_t c = 0; c < 4; ++c) {
                        if (d.mask >> c & 1u) lds_write(Addr, D + c);
                        if (c < 3) v2_imm(IAdd, Addr, 4, Addr);
                    }
                }
                return;
            }
            const uint32_t base_reg = gs_gl ? gs_output(d.index) : vs_output(d.index);
            for (uint32_t c = 0; c < 4; ++c)
                if (d.mask >> c & 1u) copy(base_reg + c, D + c);
            return;
        }
        if (d.rel == S::kNoRel) {
            for (uint32_t c = 0; c < 4; ++c)
                if (d.mask >> c & 1u) copy(temp(d.index, c), D + c);
            return;
        }
        copy(A, temp(d.rel, d.rel_comp));
        indexed(d.index, A, [&](uint32_t r) {
            for (uint32_t c = 0; c < 4; ++c)
                if (d.mask >> c & 1u) v2(Select, temp(r, c), v(temp(r, c)), D + c);
        });
    }

    void src(uint32_t dst, const S::Src& s, uint8_t lane, bool mods = false) {
        const uint32_t c = S::swz_comp(s.swizzle, lane);
        switch (s.file) {
        case S::File::kInput:
            if (tess_tl && ir.stage == S::Stage::kTessCtrl) {
                const auto& in = ir.inputs[s.index];
                if (in.sem == S::Sem::kInvocationId) { if (c == 0) copy(dst, tess_base + 2); else imm(dst, 0); }
                else if (in.sem == S::Sem::kPrimitiveId) { if (c == 0) copy(dst, tess_base + 0); else imm(dst, 0); }
                else if (in.sem == S::Sem::kPatchVertices) { if (c == 0) imm(dst, tess_tl->in_cp); else imm(dst, 0); }
                else {
                    const int8_t slot = tess_tl->hs_in[s.index];
                    if (slot < 0) imm(dst, 0);
                    else {
                        tess_vtx_idx(Addr, s, tess_tl->in_cp);
                        imm(T, tess_tl->in_cp);
                        mul_lo(T, v(T), tess_base + 1); // rel_patch * in_cp
                        v2(IAdd, Addr, v(T), Addr);
                        imm(T, tess_tl->ls_slots * 16u);
                        mul_lo(Addr, v(T), Addr);
                        v2_imm(IAdd, Addr, static_cast<uint32_t>(slot) * 16u + 4u * c, Addr);
                        lds_read(dst, Addr);
                    }
                }
            } else if (tess_tl && ir.stage == S::Stage::kTessEval) {
                const auto& in = ir.inputs[s.index];
                if (in.sem == S::Sem::kTessCoord) {
                    if (c == 0) copy(dst, tess_base + 0);
                    else if (c == 1) copy(dst, tess_base + 1);
                    else if (c == 2 && tess_dom == S::Domain::kTriangles) {
                        v2(Add, T, v(tess_base + 0), tess_base + 1);
                        imm(dst, 0x3f800000u);
                        v2(Sub, dst, v(dst), T);
                    } else imm(dst, 0);
                } else if (in.sem == S::Sem::kPrimitiveId) { if (c == 0) copy(dst, tess_base + 3); else imm(dst, 0); }
                else if (in.sem == S::Sem::kPatchVertices) { if (c == 0) imm(dst, tess_tl->out_cp); else imm(dst, 0); }
                else {
                    const int8_t slot = tess_tl->tes_in[s.index];
                    if (slot < 0) imm(dst, 0);
                    else {
                        descriptor_from(0u, 0u); // offchip_buf V# at s[0:1] + 0
                        if (S::patch_io(in.sem)) {
                            imm(Addr, tess_tl->hs_p_slots * 16u);
                            mul_lo(Addr, v(Addr), tess_base + 2); // rel_patch
                            v2_imm(IAdd, Addr, tess_tl->oc_p_base + static_cast<uint32_t>(slot) * 16u + 4u * c, Addr);
                        } else {
                            tess_vtx_idx(Addr, s, tess_tl->out_cp);
                            imm(T, tess_tl->out_cp);
                            mul_lo(T, v(T), tess_base + 2); // rel_patch * out_cp
                            v2(IAdd, Addr, v(T), Addr);
                            imm(T, tess_tl->hs_v_slots * 16u);
                            mul_lo(Addr, v(T), Addr);
                            v2_imm(IAdd, Addr, static_cast<uint32_t>(slot) * 16u + 4u * c, Addr);
                        }
                        buf_load_off(dst, Addr, kTessOcOff);
                    }
                }
            } else if (gs_gl && ir.stage == S::Stage::kGeometry) {
                const auto& in = ir.inputs[s.index];
                if (in.sem == S::Sem::kPrimitiveId) {
                    if (c == 0) {
                        if (gs_gl->es_patch_id_slot >= 0) {
                            v2_imm(And, T, 0xffffu, gs_base + 0); // vtx0 ES dword offset
                            v2_imm(Shl, Addr, 2u, T); // ES offset in dwords
                            v2_imm(IAdd, Addr, static_cast<uint32_t>(gs_gl->es_patch_id_slot) * 16u, Addr);
                            lds_read(dst, Addr);
                        } else copy(dst, gs_base + 2);
                    } else imm(dst, 0);
                } else if (in.sem == S::Sem::kInvocationId) {
                    if (c == 0 && ir.gs_invocations > 1) copy(dst, gs_base + 7);
                    else imm(dst, 0);
                } else {
                    const int8_t slot = gs_gl->gs_in[s.index];
                    if (slot < 0) imm(dst, 0);
                    else {
                        if (s.rel == S::kNoRel) {
                            const uint32_t k = s.buf < gs_gl->in_verts ? s.buf : 0u;
                            const uint32_t src_reg = gs_base + (k < 2u ? 0u : k < 4u ? 1u : 3u);
                            if (k & 1u) v2_imm(UShr, T, 16u, src_reg);
                            else v2_imm(And, T, 0xffffu, src_reg);
                        } else {
                            tess_vtx_idx(Addr, s, gs_gl->in_verts);
                            v2_imm(And, T, 0xffffu, gs_base + 0);
                            for (uint32_t k = 1u; k < gs_gl->in_verts; ++k) {
                                const uint32_t src_reg = gs_base + (k < 2u ? 0u : k < 4u ? 1u : 3u);
                                if (k & 1u) v2_imm(UShr, dst, 16u, src_reg);
                                else v2_imm(And, dst, 0xffffu, src_reg);
                                cmp_imm(IEq, k, Addr);
                                v2(Select, T, v(T), dst);
                            }
                        }
                        v2_imm(Shl, Addr, 2u, T); // ES offset in dwords
                        v2_imm(IAdd, Addr, static_cast<uint32_t>(slot) * 16u + 4u * c, Addr);
                        lds_read(dst, Addr);
                    }
                }
            } else if (ir.stage == S::Stage::kVertex || ir.stage == S::Stage::kFragment) copy(dst, vs_input(s.index) + c);
            else input(dst, ir.inputs[s.index].sem, c);
            break;
        case S::File::kOutput:
            if (tess_tl && ir.stage == S::Stage::kTessCtrl) {
                const auto& o = ir.outputs[s.index];
                const int8_t slot = tess_tl->hs_out[s.index];
                if (slot < 0) imm(dst, 0);
                else if (S::patch_io(o.sem)) {
                    imm(Addr, (tess_tl->hs_p_slots + 2u) * 16u);
                    mul_lo(Addr, v(Addr), tess_base + 1); // rel_patch
                    v2_imm(IAdd, Addr, tess_tl->lds_hs_p + static_cast<uint32_t>(slot) * 16u + 4u * c, Addr);
                    lds_read(dst, Addr);
                } else {
                    tess_vtx_idx(Addr, s, tess_tl->out_cp);
                    imm(T, tess_tl->out_cp);
                    mul_lo(T, v(T), tess_base + 1); // rel_patch * out_cp
                    v2(IAdd, Addr, v(T), Addr);
                    imm(T, tess_tl->hs_v_slots * 16u);
                    mul_lo(Addr, v(T), Addr);
                    v2_imm(IAdd, Addr, tess_tl->lds_hs_v + static_cast<uint32_t>(slot) * 16u + 4u * c, Addr);
                    lds_read(dst, Addr);
                }
            } else copy(dst, (gs_gl ? gs_output(s.index) : vs_output(s.index)) + c);
            break;
        case S::File::kImm: imm(dst, ir.imm[4 * s.index + c]); break;
        case S::File::kTemp:
            if (s.rel == S::kNoRel) copy(dst, temp(s.index, c));
            else {
                imm(dst, 0);
                indexed(s.index, temp(s.rel, s.rel_comp), [&](uint32_t r) { v2(Select, dst, v(dst), temp(r, c)); });
            }
            break;
        case S::File::kConst: constant(dst, s, c); break;
        default: ok = false; break;
        }
        if (mods && s.abs) v2_imm(And, dst, 0x7fffffffu, dst);
        if (mods && s.neg) v2_imm(Xor, dst, 0x80000000u, dst);
    }

    void typed_image(const S::Inst& i) {
        if (!images || target != Isa::kGfx103 || i.unit >= gpu::pipe::kMaxImages || S::is_ms(i.target)) {
            ok = false;
            return;
        }
        const auto& im = images[i.unit];
        const bool store = i.op == Op::kStImg;
        for (unsigned c = 0; c < 4; ++c) {
            if (store) src(D + c, i.src[1], c);
            else imm(D + c, 0);
        }
        // Test signed coordinates as unsigned before flattening. Out-of-range
        // lanes skip stores and retain the zero load result, even on overflow.
        src(Addr, i.src[0], 0);
        cmp_imm(UGt, im.w, Addr);
        mask(Save);
        auto axis = [&](unsigned c, uint32_t limit, uint32_t stride) {
            src(A, i.src[0], c);
            cmp_imm(UGt, limit, A);
            narrow();
            imm(B, stride);
            mul_lo(A, v(B), A);
            v2(IAdd, Addr, v(A), Addr);
        };
        if (i.target == S::TexTarget::k1DArray) axis(1, im.d, im.slice);
        else if (!S::is_1d(i.target)) {
            axis(1, im.h, im.row);
            if (i.target != S::TexTarget::k2D && i.target != S::TexTarget::kRect) axis(2, im.d, im.slice);
        }
        descriptor(false, im.slot);
        // BUFFER_{STORE,LOAD}_FORMAT_XYZW IDXEN, V# s[12:15].
        word(store ? 0xe01c6000u : 0xe00ce000u);
        word(0x80030000u | D << 8 | Addr);
        if (store) word(0xbbfd0000u); // S_WAITCNT_VSCNT 0
        else wait_vm();
        smov(kExec, Save);
    }

    void memory(const S::Inst& i) {
        const bool global = i.op == Op::kLdG || i.op == Op::kStG || i.op == Op::kAtomG;
        const bool atom = i.op == Op::kAtomG || i.op == Op::kAtomS;
        const bool store = i.op == Op::kStG || i.op == Op::kStS;
        if ((global && i.unit >= gpu::pipe::kMaxStorageBufs) ||
            (!global && (ir.stage != S::Stage::kCompute || (!atom && !store && i.op != Op::kLdS))) ||
            (atom && i.dst.mask != 1)) {
            ok = false;
            return;
        }
        src(A, i.src[0], 0);
        for (uint8_t c = 0; c < 4; ++c) {
            if (!(i.dst.mask >> c & 1u)) continue;
            if (store || atom) src(B, i.src[1], c);
            const bool cas = atom && i.atom == S::AtomOp::kCmpXchg;
            if (cas) src(C, i.src[2], 0);
            if (global) descriptor_from(sbuf_sgpr(), i.unit);
            // Compute the address as a u32, as gpu::sw does. Restrict EXEC per
            // dword, including atomics. Invalid lanes retain their zero result.
            if (!store) imm(D + c, 0);
            v2(IAdd, Addr, kZero + 4 * c, A);
            v2(And, T, kZero + 3, Addr);
            cmp(IEq, kZero, T);
            mask(Save);
            if (global) cmp(UGt, 14, Addr); // V#.NUM_RECORDS
            else cmp_imm(UGt, ir.shared_bytes, Addr);
            narrow();
            if (ir.stage == S::Stage::kFragment && (store || atom))
                word((gfx11() ? 0x8b7e007eu : 0x877e007eu) | (live << 8)); // S_AND_B32 EXEC, EXEC, live (skip helper lanes)
            if (global) {
                buffer(i.op, i.atom, Addr, store || atom ? B : D + c);
                if (atom) copy(D, B);
            } else {
                ds(i.op, i.atom, Addr, store ? 0 : D + c, store || atom ? B : 0, cas ? C : 0);
            }
            smov(kExec, Save);
        }
    }

    void control(const S::Inst& i) {
        const Op op = i.op;
        if (op == Op::kIf || op == Op::kLoop) {
            const uint32_t saved = stack.empty() ? Save + 1 : stack.back().saved + (stack.back().loop ? 2 : 1);
            // The GFX11 VS keeps its attribute ring descriptor above StackTop; tess/GS keep state at s64..s71.
            const uint32_t limit = (tess_tl || gs_gl) ? kTessOcOff : StackTop;
            if (saved + (op == Op::kLoop ? 1u : 0u) >= limit) {
                ok = false;
                return;
            }
            if (op == Op::kLoop) {
                smov(saved, kExec);
                smov(saved + 1, kExec);
            } else {
                src(A, i.src[0], 0);
                cmp(INe, kZero, A);
                mask(saved);
            }
            if (!stack.push({op == Op::kLoop, code.size(), saved})) ok = false;
        } else if (op == Op::kElse) {
            and_not(kExec, stack.back().saved, kExec);
        } else if (op == Op::kEndIf || op == Op::kEndLoop) {
            const Block& b = stack.back();
            if (b.loop) {
                smov(kExec, b.saved + 1);
                repeat(b.start);
            }
            smov(kExec, b.saved);
            stack.pop();
        } else if (op == Op::kRet || op == Op::kCont || op == Op::kBreak) {
            // A return never reconverges. Continue rejoins at the loop back
            // edge, break at loop exit. Remove lanes from intervening IFs.
            for (size_t n = stack.size(); n; --n) {
                const Block& b = stack[n - 1];
                if (b.loop) {
                    if (op != Op::kCont) and_not(b.saved + 1, b.saved + 1, kExec);
                    if (op != Op::kRet) break;
                }
                and_not(b.saved, b.saved, kExec);
            }
            smov(kExec, kZero);
        } else if (op == Op::kKill && io) {
            if (i.src[0].file == S::File::kNone) smov(11, kExec);
            else {
                src(A, i.src[0], 0);
                cmp(INe, kZero, A);
                word(gfx11() ? 0x8b0b6a7eu : 0x870b6a7eu); // S_AND_B32 s11, exec_lo, vcc_lo
            }
            and_not(live, live, 11);
            if (!wqm_mode) {
                for (size_t n = stack.size(); n; --n) {
                    const Block& b = stack[n - 1];
                    if (b.loop) and_not(b.saved + 1, b.saved + 1, 11);
                    and_not(b.saved, b.saved, 11);
                }
                and_not(kExec, kExec, 11);
            }
        } else if (op == Op::kBarrier) {
            // All loads and stores have already been waited on. Only the
            // execution barrier still needs a workgroup rendezvous.
            barrier();
        } else if (op == Op::kMemBar) {
            // Satisfied by the per-instruction waits and L0/L1 bypass on
            // every load (RDNA 2 ISA section 8.1.10).
            return;
        } else if (op != Op::kNop) ok = false;
    }

    void absolute(uint32_t x) {
        v2(ISub, T, kZero, x);
        v2(IMax, x, v(T), x);
    }

    void float_divide(uint32_t dst) {
        // V_DIV_SCALE avoids underflow during refinement. Preserve the second
        // scale's VCC through V_DIV_FMAS, then fix up zeros, infinities and NaNs
        // with the original operands (RDNA 2 ISA, VOP3 division instructions).
        constexpr uint32_t den = 10, r = 11, num = 12, q = 13, e = 14;
        scale(den, 11, B, B, A);
        v1(Rcp, r, v(den));
        fma(e, den, r, 242, true); // 1 - den * r
        fma(r, e, r, v(r));
        scale(num, kVcc, A, B, A);
        v2(Mul, q, v(num), r);
        fma(e, den, q, v(num), true);
        fma(q, e, r, v(q));
        fma(e, den, q, v(num), true);
        finish_div(dst, e, r, q, B, A);
    }

    void divide(Op op, uint32_t dst) {
        // Integer restoring division, one dividend bit per iteration. Avoid a
        // float estimate losing low quotient bits for large 32-bit operands.
        constexpr uint32_t Q = 12, R = 13, Sign = 14;
        const bool mod = op == Op::kUMod || op == Op::kIMod;
        const bool sign = op == Op::kIDiv || op == Op::kIMod;
        if (sign) {
            if (mod) copy(Sign, A);
            else v2(Xor, Sign, v(A), B);
            absolute(A);
            absolute(B);
        }
        copy(Q, A);
        imm(R, 0);
        smov(11, kZero + 32);
        const size_t start = code.size();
        v2(UShr, T, kZero + 31, Q);
        v2(Shl, R, kOne, R);
        v2(Or, R, v(T), R);
        v2(Shl, Q, kOne, Q);
        cmp(UGe, v(R), B);
        v2(ISub, T, v(R), B);
        v2(Select, R, v(R), T);
        v2(IAdd, T, kOne, Q);
        v2(Select, Q, v(Q), T);
        count_down(start);
        const uint32_t r = mod ? R : Q;
        if (sign) {
            cmp(IGt, kZero, Sign);
            v2(ISub, T, kZero, r);
            v2(Select, r, v(r), T);
        }
        cmp(INe, kZero, B);
        v2(Select, dst, kZero, r);
    }

    void compare(Cmp op, uint32_t dst) {
        cmp(op, v(A), B);
        v1(Mov, dst, kMinusOne);
        v2(Select, dst, kZero, dst);
    }

    void component(Op op, uint32_t dst) {
        switch (op) {
        case Op::kMov: copy(dst, A); break;
        case Op::kSel:
            cmp(INe, kZero, A);
            v2(Select, dst, v(C), B);
            break;
        case Op::kMin:
        case Op::kMax:
            // Equal signed zeros pick A. A NaN in A picks B.
            cmp(op == Op::kMin ? FGt : FLt, v(A), B);
            v2(Select, dst, v(A), B);
            cmp(FNe, v(A), A);
            v2(Select, dst, v(dst), B);
            break;
        case Op::kDiv: float_divide(dst); break;
        case Op::kPow:
            v1(Log, T, v(A));
            v2(Mul, T, v(T), B);
            v1(Exp, dst, v(T));
            break;
        case Op::kSin:
        case Op::kCos:
            v2(Mul, T, 248, A); // radians to turns
            v1(op == Op::kSin ? Sin : Cos, dst, v(T));
            break;
        case Op::kRcp: v1(Rcp, dst, v(A)); break;
        case Op::kRsq: v1(Rsq, dst, v(A)); break;
        case Op::kSqrt: v1(Sqrt, dst, v(A)); break;
        case Op::kExp2: v1(Exp, dst, v(A)); break;
        case Op::kLog2: v1(Log, dst, v(A)); break;
        case Op::kFloor: v1(Floor, dst, v(A)); break;
        case Op::kCeil: v1(Ceil, dst, v(A)); break;
        case Op::kTrunc: v1(Trunc, dst, v(A)); break;
        case Op::kRound: v1(Round, dst, v(A)); break;
        case Op::kFract:
            v1(Floor, T, v(A));
            v2(Sub, dst, v(A), T);
            break;
        case Op::kSign:
            cmp(FLt, kZero, A);
            v1(Mov, dst, 242); // 1.0
            v2(Select, dst, kZero, dst);
            cmp(FGt, kZero, A);
            v1(Mov, T, 243); // -1.0
            v2(Select, dst, v(dst), T);
            break;
        case Op::kSlt: compare(FLt, dst); break;
        case Op::kSle: compare(FLe, dst); break;
        case Op::kSeq: compare(FEq, dst); break;
        case Op::kSne: compare(FNe, dst); break;
        case Op::kSge: compare(FGe, dst); break;
        case Op::kSgt: compare(FGt, dst); break;
        case Op::kIAdd: v2(IAdd, dst, v(A), B); break;
        case Op::kISub: v2(ISub, dst, v(A), B); break;
        case Op::kIMul: mul_lo(dst, v(A), B); break;
        case Op::kINeg: v2(ISub, dst, kZero, A); break;
        case Op::kIAbs: absolute(A); copy(dst, A); break;
        case Op::kIMin: v2(IMin, dst, v(A), B); break;
        case Op::kIMax: v2(IMax, dst, v(A), B); break;
        case Op::kUMin: v2(UMin, dst, v(A), B); break;
        case Op::kUMax: v2(UMax, dst, v(A), B); break;
        case Op::kIDiv: case Op::kUDiv: case Op::kIMod: case Op::kUMod: divide(op, dst); break;
        case Op::kShl: v2(Shl, dst, v(B), A); break;
        case Op::kIShr: v2(IShr, dst, v(B), A); break;
        case Op::kUShr: v2(UShr, dst, v(B), A); break;
        case Op::kAnd: v2(And, dst, v(A), B); break;
        case Op::kOr: v2(Or, dst, v(A), B); break;
        case Op::kXor: v2(Xor, dst, v(A), B); break;
        case Op::kNot: v1(Not, dst, v(A)); break;
        case Op::kILt: compare(ILt, dst); break;
        case Op::kIGe: compare(IGe, dst); break;
        case Op::kIEq: compare(IEq, dst); break;
        case Op::kINe: compare(INe, dst); break;
        case Op::kULt: compare(ULt, dst); break;
        case Op::kUGe: compare(UGe, dst); break;
        case Op::kI2F: v1(I2F, dst, v(A)); break;
        case Op::kU2F: v1(U2F, dst, v(A)); break;
        case Op::kF2I: v1(F2I, dst, v(A)); break;
        case Op::kF2U: v1(F2U, dst, v(A)); break;
        case Op::kVoteAny:
            cmp(INe, kZero, A);
            vote_any(dst);
            break;
        case Op::kDdx:
        case Op::kDdy:
            if (!io) ok = false;
            else derivative(op == Op::kDdy, dst);
            break;
        default: ok = false; break;
        }
    }

    // Plain graphics operands already live in VGPRs. Read them directly,
    // retaining the pending D vector until all lanes (including swizzles)
    // are finished. Modified and indirect operands still need scratch.
    uint32_t float_operand(uint32_t scratch, const S::Src& s, uint8_t lane) {
        if (target == Isa::kGfx103 && ir.stage != S::Stage::kCompute && !s.neg && !s.abs && s.rel == S::kNoRel) {
            const uint32_t c = S::swz_comp(s.swizzle, lane);
            if (s.file == S::File::kTemp) return temp(s.index, c);
            if (s.file == S::File::kInput && (ir.stage == S::Stage::kVertex || ir.stage == S::Stage::kFragment))
                return vs_input(s.index) + c;
            if (s.file == S::File::kOutput && ir.stage != S::Stage::kTessCtrl)
                return (gs_gl ? gs_output(s.index) : vs_output(s.index)) + c;
        }
        src(scratch, s, lane, true);
        return scratch;
    }

    // The IR mask counts doubles, but the register file and commit() use
    // words. Stage each pair outside v3..6 so crossed swizzles stay intact.
    bool double_alu(const S::Inst& i, const S::OpInfo& info) {
        if (target != Isa::kGfx103 || (ir.stage != S::Stage::kVertex && ir.stage != S::Stage::kFragment &&
            ir.stage != S::Stage::kCompute) || tess_tl || gs_gl || i.dst.sat || (i.dst.mask & ~3u)) return false;
        constexpr uint32_t a = 8, b = 12, c = 14;
        constexpr uint32_t args[] = {a, b, c};
        for (uint8_t k = 0; k < 2; ++k) {
            if (!(i.dst.mask & (1u << k))) continue;
            const uint32_t dst = D + (S::double_result(i.op) ? 2 * k : k);
            for (uint32_t j = 0; j < info.srcs; ++j) {
                auto s = i.src[j];
                if (S::double_sources(i.op)) {
                    s.swizzle = S::double_swizzle(s.swizzle);
                    src(args[j], s, 2 * k);
                    src(args[j] + 1, s, 2 * k + 1, true); // sign bit in the high word
                } else src(args[j], s, k, true);
            }
            switch (i.op) {
            case Op::kDAdd: case Op::kDMul: case Op::kDMad: case Op::kDFma: {
                const bool fma = info.srcs == 3;
                word((fma ? 0xd54c0000u : i.op == Op::kDAdd ? 0xd5640000u : 0xd5650000u) | dst);
                word(v(a) | v(b) << 9 | (fma ? v(c) << 18 : 0u));
                break;
            }
            case Op::kF2D: v1(F32ToF64, dst, v(a)); break;
            case Op::kD2F: v1(F64ToF32, dst, v(a)); break;
            case Op::kDLt: case Op::kDGe: case Op::kDEq: case Op::kDNe:
                cmp(i.op == Op::kDLt ? DLt : i.op == Op::kDGe ? DGe : i.op == Op::kDEq ? DEq : DNe, v(a), b);
                v1(Mov, dst, kMinusOne);
                v2(Select, dst, kZero, dst);
                break;
            default: return false;
            }
        }
        return ok;
    }

    void alu(const S::Inst& i, const S::OpInfo& info) {
        const bool mods = info.cls == S::OpClass::kF || info.cls == S::OpClass::kAny;
        const bool dot = i.op >= Op::kDp2 && i.op <= Op::kDp4;
        if (dot) {
            const uint8_t n = i.op == Op::kDp2 ? 2 : i.op == Op::kDp3 ? 3 : 4;
            for (uint8_t c = 0; c < n; ++c) {
                const auto a = float_operand(A, i.src[0], c);
                const auto b = float_operand(B, i.src[1], c);
                v2(Mul, c ? T : D, v(a), b);
                if (c) v2(Add, D, v(D), T);
            }
        }
        for (uint8_t c = 0; c < 4; ++c) {
            if (!(i.dst.mask >> c & 1u)) continue;
            if (dot) copy(D + c, D);
            else if (i.op == Op::kMov && target == Isa::kGfx103 && ir.stage != S::Stage::kCompute) {
                src(D + c, i.src[0], c, mods);
            } else if (i.op == Op::kMul || i.op == Op::kAdd || i.op == Op::kMad) {
                const auto a = float_operand(A, i.src[0], c);
                const auto b = float_operand(B, i.src[1], c);
                if (i.op == Op::kMad) {
                    const auto addend = float_operand(C, i.src[2], c);
                    v2(Mul, D + c, v(a), b);
                    v2(Add, D + c, v(D + c), addend);
                } else v2(i.op == Op::kMul ? Mul : Add, D + c, v(a), b);
            } else {
                for (uint8_t s = 0; s < info.srcs; ++s) src(A + s, i.src[s], i.op == Op::kVoteAny ? 0 : c, mods);
                component(i.op, D + c);
            }
            if (mods && i.dst.sat && (i.op < Op::kSlt || i.op > Op::kSgt)) {
                cmp(FLt, kZero, D + c);
                v2(Select, D + c, kZero, D + c);
                v2(Min, D + c, 242, D + c);
            }
        }
    }

    // Gather all four lanes of every operand, then let the backend address the image.
    void texture(const S::Inst& i, const S::OpInfo& info) {
        if (io && io->direct_2d(target, i)) {
            // An implicit 2D sample only needs consecutive U,V in ALU scratch.
            src(A, i.src[0], 0, true);
            src(B, i.src[0], 1, true);
            if (!io->texture(*this, i, A, D)) ok = false;
            return;
        }
        const bool mods = i.op != Op::kTxs;
        for (uint8_t s = 0; s < info.srcs; ++s)
            for (uint8_t c = 0; c < 4; ++c) src(tex_ops() + 4 * s + c, i.src[s], c, mods);
        if (io) {
            if (!io->texture(*this, i, tex_ops(), D)) ok = false;
        } else {
            const uint32_t sbase = ir.stage == S::Stage::kCompute ? 8u : ir.stage == S::Stage::kTessEval ? 6u : 10u;
            uint32_t gather = 0;
            if (i.op == Op::kTg4 && target == Isa::kGfx103 && ir.stage == S::Stage::kCompute && i.target == S::TexTarget::k2D) {
                // IR validation guarantees an immediate component for 2D gathers.
                const auto& s = i.src[1];
                const uint32_t ch = ir.imm[4 * s.index + S::swz_comp(s.swizzle, 0)];
                if (ch < 4 && !s.neg && !s.abs) gather = 1u << ch;
            }
            if (!emit_image_op(*this, i, tex_ops(), D, sbase, false, why, false, gather)) ok = false;
        }
    }

    void interp(const S::Inst& i, const S::OpInfo& info) {
        for (uint8_t s = 0; s < info.srcs; ++s) {
            const bool mods = s == 0 || i.op == Op::kInterpO;
            for (uint8_t c = 0; c < 4; ++c) src(tex_ops() + 4 * s + c, i.src[s], c, mods);
        }
        if (!io->interp(*this, i, tex_ops(), D)) ok = false;
    }

    bool fail(const char* reason) {
        if (!why) why = reason;
        return false;
    }

    void gs_emit(const S::Inst& i) {
        if (!gs_gl || ir.stage != S::Stage::kGeometry || i.unit != 0) {
            ok = false;
            return;
        }
        if (i.op == Op::kEndPrim) {
            const size_t br = code.size();
            word(0xbf880000u);    // S_CBRANCH_EXECZ skip_cut
            smov(124, kGsWaveId); // M0 = gs_wave_id
            word(0xbf900012u);    // S_SENDMSG(MSG_GS, GS_OP_CUT, 0)
            code[br] |= static_cast<uint16_t>(code.size() - br - 1u);
            return;
        }
        smov(Save, kExec);
        cmp_imm(UGt, gs_gl->max_verts, gs_base + 5); // max_verts > emit_cnt
        narrow();
        const size_t br = code.size();
        word(0xbf880000u); // S_CBRANCH_EXECZ skip_emit
        descriptor_from(kGsRingTab, 0u); // GSVS ring V# -> s[12:15]
        v2_imm(Shl, B, 6u, gs_base + 5); // emit_cnt * 64 (16-lane swizzle)
        v2(IAdd, B, v(B), gs_base + 6);  // + lane_id * 4
        for (uint32_t sl = 0; sl < gs_gl->gs_out_slots; ++sl) {
            const uint32_t out_idx = static_cast<uint32_t>(gs_gl->slot_to_out[sl]);
            for (uint32_t c = 0; c < 4u; ++c) {
                const uint32_t k = sl * 4u + c;
                v2_imm(IAdd, Addr, k * gs_gl->max_verts * 64u, B);
                buf_store_off(gs_output(out_idx) + c, Addr, kGs2VsOff);
            }
        }
        smov(124, kGsWaveId); // M0 = gs_wave_id
        word(0xbf900022u);    // S_SENDMSG(MSG_GS, GS_OP_EMIT, 0)
        v2_imm(IAdd, gs_base + 5, 1u, gs_base + 5); // ++emit_cnt
        code[br] |= static_cast<uint16_t>(code.size() - br - 1u);
        smov(kExec, Save);
    }

    bool run() {
        prologue();
        for (const S::Inst& i : ir.code) {
            const auto& info = S::op_info(i.op);
            if (i.op == Op::kEmit || i.op == Op::kEndPrim) gs_emit(i);
            else if (info.cls == S::OpClass::kCtl) control(i);
            else if (i.op == Op::kLdImg || i.op == Op::kStImg) typed_image(i);
            else if (info.cls == S::OpClass::kMem) memory(i);
            else if (info.cls == S::OpClass::kTex) {
                texture(i, info);
            }
            else if (i.op == Op::kInterpC || i.op == Op::kInterpS || i.op == Op::kInterpO) {
                if (!io) return fail(info.name);
                interp(i, info);
            }
            else if (info.cls == S::OpClass::kD) {
                if (!double_alu(i, info)) return fail(info.name);
                auto dst = i.dst;
                if (S::double_result(i.op)) dst.mask = S::double_words(dst.mask);
                commit(dst);
                continue;
            }
            else alu(i, info);
            if (!ok) return fail(info.name);
            if (i.dst.file == S::File::kTemp || i.dst.file == S::File::kOutput) commit(i.dst);
        }
        if (ir.stage == S::Stage::kCompute) end();
        return ok;
    }
};

} // namespace

bool compile_compute(Isa target, const S::Module& ir, ComputeShader& out, const TypedImage* images) {
    out = {};
    if (target > Isa::kGfx11 || ir.stage != S::Stage::kCompute || !S::validate(ir)) return false;
    for (uint32_t size : ir.local_size)
        if (size > 1024) return false;
    // In WGP mode the workgroup spans four SIMD32s, 1024 wave32 VGPRs
    // each on GFX10. All its waves must fit simultaneously for barriers.
    const uint32_t threads = ir.local_size[0] * ir.local_size[1] * ir.local_size[2];
    bool tex = false;
    for (const auto& i : ir.code) tex |= S::op_info(i.op).cls == S::OpClass::kTex;
    const uint32_t regs = wave32_vgpr_alloc(target, FirstTemp + ir.temps * 4 + (tex ? FragmentIo::kTexRegs : 0u));
    if (regs > 256 || regs * ((threads + 127) / 128) > 1024) return false;
    Compiler cg(target, ir, out.code);
    cg.images = images;
    if (!cg.run()) {
        out = {};
        return false;
    }
    out.num_vgprs = regs;
    out.lds_bytes = ir.shared_bytes;
    return true;
}

bool compile_fragment(Isa target, const S::Module& ir, FragmentIo& io, uint32_t live_sgpr, FragmentShader& out) {
    out = {};
    if (target > Isa::kGfx11 || ir.stage != S::Stage::kFragment || live_sgpr >= 11 || !S::validate(ir) ||
        !ir.images.empty()) return false;
    bool tex = false, has_interp = false, has_ms_in = false;
    for (const auto& in : ir.inputs)
        has_ms_in |= in.sem == S::Sem::kSampleId || in.sem == S::Sem::kSamplePos || in.sem == S::Sem::kSampleMask ||
                     in.sample || in.centroid;
    for (const auto& i : ir.code) {
        tex |= S::op_info(i.op).cls == S::OpClass::kTex && !io.direct_2d(target, i);
        has_interp |= i.op == Op::kInterpC || i.op == Op::kInterpS || i.op == Op::kInterpO;
        out.kills |= i.op == Op::kKill;
        out.derivatives |= i.op == Op::kDdx || i.op == Op::kDdy || i.op == Op::kTex || i.op == Op::kTxb ||
                           i.op == Op::kTxp || i.op == Op::kLodq || i.op == Op::kInterpS || i.op == Op::kInterpO;
    }
    // All SPI inputs together use up to 22 VGPRs with PERSP_PULL_MODEL.
    // Leave one more for interpolation scratch before the first temporary.
    const uint32_t fbase = has_interp ? 24u : has_ms_in ? 20u : FirstTemp;
    const uint32_t ops_base = fbase + (ir.temps + ir.inputs.size() + ir.outputs.size()) * 4;
    const uint32_t bary = has_interp ? ops_base + FragmentIo::kTexRegs : 0;
    const uint32_t end = ops_base + (tex || has_interp ? FragmentIo::kTexRegs : 0) + (has_interp ? FragmentIo::kBaryRegs : 0);
    const uint32_t regs = wave32_vgpr_alloc(target, end);
    if (regs > 256) return (out.why = "pixel registers"), false;
    Compiler cg(target, ir, out.code);
    cg.first_temp = fbase;
    cg.io = &io;
    cg.live = live_sgpr;
    if (!cg.fragment(out.derivatives, bary)) {
        out = {};
        out.why = cg.why ? cg.why : "pixel interface";
        return false;
    }
    out.needs_mip_table = tex;
    out.num_vgprs = regs;
    return true;
}

bool compile_vertex(Isa target, const gpu::pipe::State& st, const uint8_t* fs_inputs, uint32_t count,
                    VertexShader& out) {
    out = {};
    if (target > Isa::kGfx11 || !st.vs_ir || !st.fs_ir || count > 32 || st.nattrib > gpu::pipe::kMaxAttribs)
        return false;
    const auto& ir = *st.vs_ir;
    if (ir.stage != S::Stage::kVertex || st.fs_ir->stage != S::Stage::kFragment || !S::validate(ir) || ir.shared_bytes)
        return false;
    out.why = !ir.images.empty() ? "vertex storage access" : nullptr;
    if (out.why) return false;
    bool tex = false;
    for (const auto& i : ir.code) tex |= S::op_info(i.op).cls == S::OpClass::kTex;
    // A captured scalar array can otherwise consume two whole vec4
    // banks (the indexed temporary and its final outputs). Pack unlinked
    // varyings by the components actually written and captured.
    uint32_t offsets[S::kMaxIo + 1]{}, words = 0;
    bool pack = st.so.nbuf && !count && ir.outputs.size() <= S::kMaxIo;
    if (pack) {
        for (const auto& i : ir.code)
            for (const auto& src : i.src) if (src.file == S::File::kOutput) pack = false;
        for (const auto& o : ir.outputs)
            if (o.sem != S::Sem::kGeneric && o.sem != S::Sem::kPosition) pack = false;
    }
    if (pack) {
        for (uint32_t n = 0; n < ir.outputs.size(); ++n) {
            const auto& o = ir.outputs[n];
            uint32_t width = o.sem == S::Sem::kPosition ? 4 : 1;
            for (const auto& i : ir.code)
                if (i.dst.file == S::File::kOutput && i.dst.index == n && i.dst.mask)
                    while (i.dst.mask >> width) ++width;
            for (uint32_t i = 0; i < st.so.ndecl; ++i) {
                const auto& c = st.so.decl[i];
                if (o.sem == c.sem && o.index == c.index && width < c.first + c.count) width = c.first + c.count;
            }
            offsets[n] = words;
            words += width;
        }
        offsets[ir.outputs.size()] = words;
    } else words = ir.outputs.size() * 4;
    const uint32_t regs = wave32_vgpr_alloc(target, FirstTemp + (ir.temps + ir.inputs.size()) * 4 + words +
                                                    (tex ? FragmentIo::kTexRegs : 0u));
    if (regs > 256) return (out.why = "vertex registers"), false;
    uint32_t pos = S::kNoRel, clip_idx[2] = {S::kNoRel, S::kNoRel}, cull_idx[2] = {S::kNoRel, S::kNoRel};
    uint8_t params[32], clip_mask = 0, cull_mask = 0;
    for (uint32_t n = 0; n < count; ++n) params[n] = Compiler::kUnlinked;
    for (uint32_t i = 0; i < ir.outputs.size(); ++i) {
        const auto& o = ir.outputs[i];
        if (o.sem == S::Sem::kViewport || o.sem == S::Sem::kLayer)
            return (out.why = "viewport or layer output"), false;
        if (o.sem == S::Sem::kBackColor && (st.rs.flags & abi::kPipeRsTwoSide)) return (out.why = "two-sided colour"), false;
        if (o.sem == S::Sem::kPosition && !o.index) pos = i;
        if (o.sem == S::Sem::kClipDist && o.index < 2) clip_idx[o.index] = i, clip_mask |= static_cast<uint8_t>((o.mask & 0xfu) << (4 * o.index));
        if (o.sem == S::Sem::kCullDist && o.index < 2) cull_idx[o.index] = i, cull_mask |= static_cast<uint8_t>((o.mask & 0xfu) << (4 * o.index));
        for (uint32_t n = 0; n < count; ++n) {
            if (fs_inputs[n] >= st.fs_ir->inputs.size()) return false;
            const auto& in = st.fs_ir->inputs[fs_inputs[n]];
            if (o.sem == in.sem && o.index == in.index && o.sem != S::Sem::kPosition) params[n] = static_cast<uint8_t>(i);
        }
    }
    if (pos == S::kNoRel || ir.outputs.size() >= Compiler::kUnlinked) return (out.why = "no position"), false;
    uint32_t cc_out[3]{}, ncc = 0, packed[8]{};
    // POS1.x carries the per-vertex size before any clip/cull vectors.
    if (target == Isa::kGfx103 && (st.rs.flags & abi::kPipeRsProgPointSize)) {
        for (uint32_t i = 0; i < ir.outputs.size(); ++i) {
            if (ir.outputs[i].sem != S::Sem::kPointSize) continue;
            cc_out[ncc++] = FirstTemp + (ir.temps + ir.inputs.size() + i) * 4;
            out.point_size = true;
            break;
        }
    }
    if (target == Isa::kGfx103 && clip_mask && cull_mask) {
        clip_mask &= st.rs.clip_mask;
        uint8_t used = clip_mask;
        const auto reg = [&](uint32_t idx, uint32_t k) {
            return FirstTemp + (ir.temps + ir.inputs.size() + idx) * 4 + (k & 3u);
        };
        for (uint32_t k = 0; k < 8; ++k) {
            if (clip_mask & (1u << k)) packed[k] = reg(clip_idx[k / 4], k);
            if (!(cull_mask & (1u << k))) continue;
            if (used == 0xff) return (out.why = "too many clip/cull distances"), false;
            const uint32_t slot = __builtin_ctz(~uint32_t{used});
            used |= 1u << slot;
            packed[slot] = reg(cull_idx[k / 4], k);
        }
        cull_mask = used & ~clip_mask;
        if (used & 0x0f) cc_out[ncc++] = 4;
        if (used & 0xf0) cc_out[ncc++] = 8;
    } else {
        for (uint32_t k = 0; k < 2; ++k) {
            if (clip_idx[k] != S::kNoRel && cull_idx[k] != S::kNoRel) return (out.why = "mixed clip/cull"), false;
            const uint32_t idx = clip_idx[k] != S::kNoRel ? clip_idx[k] : cull_idx[k];
            if (idx != S::kNoRel) cc_out[ncc++] = FirstTemp + (ir.temps + ir.inputs.size() + idx) * 4;
        }
    }
    Compiler cg(target, ir, out.code);
    if (pack) cg.output_offsets = offsets;
    if (!cg.vertex(st, pos, params, count, cc_out[0], cc_out[1], cc_out[2], packed)) {
        out = {};
        out.why = cg.why ? cg.why : "vertex interface";
        return false;
    }
    out.num_vgprs = regs;
    out.instance_id = cg.instance_id;
    out.clip_mask = clip_mask;
    out.cull_mask = cull_mask;
    return true;
}

bool compile_vertex(Isa target, const gpu::pipe::State& st, uint32_t fs_input, VertexShader& out) {
    out = {};
    if (!st.fs_ir || fs_input >= st.fs_ir->inputs.size() || fs_input > 255) return false;
    const auto& in = st.fs_ir->inputs[fs_input];
    if (in.interp == S::Interp::kNoPerspective || !st.vs_ir) return false;
    bool linked = false;
    for (const auto& o : st.vs_ir->outputs) linked |= o.sem == in.sem && o.index == in.index && o.sem != S::Sem::kPosition;
    const uint8_t input = static_cast<uint8_t>(fs_input);
    return linked && compile_vertex(target, st, &input, 1, out);
}

bool plan_tess(const S::Module& vs_ir, const S::Module& tcs_ir, const S::Module& tes_ir,
               uint32_t patch_vertices, TessLayout& out) {
    out = {};
    if (!patch_vertices || patch_vertices > 32 || !tcs_ir.patch_vertices || tcs_ir.patch_vertices > 32 ||
        vs_ir.outputs.size() > 48 || tcs_ir.inputs.size() > 48 ||
        tcs_ir.outputs.size() > 80 || tes_ir.inputs.size() > 80)
        return false;
    out.in_cp = static_cast<uint8_t>(patch_vertices);
    out.out_cp = tcs_ir.patch_vertices;
    for (auto& s : out.ls_out) s = -1;
    for (auto& s : out.hs_in) s = -1;
    for (auto& s : out.hs_out) s = -1;
    for (auto& s : out.tes_in) s = -1;

    // Link VS outputs -> TCS per-vertex inputs.
    for (uint32_t i = 0; i < tcs_ir.inputs.size(); ++i) {
        const auto& in = tcs_ir.inputs[i];
        if (S::prim_input(in.sem)) continue;
        for (uint32_t j = 0; j < vs_ir.outputs.size(); ++j) {
            const auto& o = vs_ir.outputs[j];
            if (o.sem == in.sem && o.index == in.index) {
                if (out.ls_out[j] < 0) out.ls_out[j] = static_cast<int8_t>(out.ls_slots++);
                out.hs_in[i] = out.ls_out[j];
                break;
            }
        }
    }
    if (!out.ls_slots) out.ls_slots = 1;

    // Assign TCS per-vertex outputs, per-patch outputs, and tessellation levels.
    for (uint32_t i = 0; i < tcs_ir.outputs.size(); ++i) {
        const auto& o = tcs_ir.outputs[i];
        if (o.sem == S::Sem::kTessOuter) {
            out.outer_out = static_cast<int8_t>(i);
        } else if (o.sem == S::Sem::kTessInner) {
            out.inner_out = static_cast<int8_t>(i);
        } else if (S::patch_io(o.sem)) {
            out.hs_out[i] = static_cast<int8_t>(out.hs_p_slots++);
        } else {
            out.hs_out[i] = static_cast<int8_t>(out.hs_v_slots++);
        }
    }
    // Place kTessOuter at hs_p_slots + 0 and kTessInner at hs_p_slots + 1 in LDS.
    if (out.outer_out >= 0) out.hs_out[out.outer_out] = static_cast<int8_t>(out.hs_p_slots);
    if (out.inner_out >= 0) out.hs_out[out.inner_out] = static_cast<int8_t>(out.hs_p_slots + 1u);

    // Link TCS outputs -> TES inputs.
    for (uint32_t i = 0; i < tes_ir.inputs.size(); ++i) {
        const auto& in = tes_ir.inputs[i];
        if (in.sem == S::Sem::kTessCoord || in.sem == S::Sem::kPrimitiveId || in.sem == S::Sem::kPatchVertices) continue;
        for (uint32_t j = 0; j < tcs_ir.outputs.size(); ++j) {
            const auto& o = tcs_ir.outputs[j];
            if (o.sem == in.sem && o.index == in.index) {
                out.tes_in[i] = out.hs_out[j];
                break;
            }
        }
    }

    const uint32_t max_cp = out.in_cp > out.out_cp ? out.in_cp : out.out_cp;
    uint32_t np = 32u / max_cp;
    if (!np) return false;
    while (np > 0) {
        const uint32_t lds_ls = np * out.in_cp * out.ls_slots * 16u;
        const uint32_t lds_v = np * out.out_cp * out.hs_v_slots * 16u;
        const uint32_t lds_p = np * (out.hs_p_slots + 2u) * 16u;
        const uint32_t lds = lds_ls + lds_v + lds_p;
        const uint32_t oc_v = np * out.out_cp * out.hs_v_slots * 16u;
        const uint32_t oc_p = np * out.hs_p_slots * 16u;
        if (lds <= 32768u && oc_v + oc_p <= 32768u) {
            out.num_patches = static_cast<uint8_t>(np);
            out.lds_hs_v = lds_ls;
            out.lds_hs_p = lds_ls + lds_v;
            out.lds_bytes = lds ? lds : 256u;
            out.oc_p_base = oc_v;
            out.oc_wg_bytes = oc_v + oc_p;
            return true;
        }
        --np;
    }
    return false;
}

bool compile_lshs(Isa target, const gpu::pipe::State& st, const S::Module& vs_ir,
                  const S::Module& tcs_ir, const S::Module& tes_ir, const TessLayout& tl, TessShader& out) {
    out = {};
    if (target != Isa::kGfx103 || vs_ir.stage != S::Stage::kVertex || tcs_ir.stage != S::Stage::kTessCtrl ||
        !S::validate(vs_ir) || !S::validate(tcs_ir) || vs_ir.shared_bytes || tcs_ir.shared_bytes ||
        !vs_ir.sbufs.empty() || !vs_ir.images.empty() || !vs_ir.samplers.empty() ||
        !tcs_ir.sbufs.empty() || !tcs_ir.images.empty() || !tcs_ir.samplers.empty() ||
        st.nattrib > gpu::pipe::kMaxAttribs) {
        out.why = "tessellation stage resources";
        return false;
    }
    const uint32_t ls_need = FirstTemp + 4u + (vs_ir.temps + vs_ir.inputs.size() + vs_ir.outputs.size()) * 4u;
    const uint32_t hs_need = FirstTemp + 4u + tcs_ir.temps * 4u;
    const uint32_t regs = wave32_vgpr_alloc(target, ls_need > hs_need ? ls_need : hs_need);
    if (regs > 256) return (out.why = "tessellation registers"), false;

    // Emit merged LS-HS into out.code using Compiler for both halves.
    // Hardware entry: s2=offchip_off, s3=merged_wave_info, s4=tf_off,
    // s[8:9]=ls_vtab, s[10:11]=ls_cb, s[12:13]=hs_cb, s[14:15]=ring_tab.
    // v0=patch_id, v1=rel_ids (rel_patch | inv_id<<8), v2=ls_vtx_id, v3=ls_rel_auto, v4=ls_inst_id.
    Compiler ls(target, vs_ir, out.code);
    ls.first_temp = FirstTemp + 4u;
    ls.tess_tl = &tl;
    ls.tess_base = FirstTemp;
    ls.tess_ls = true;

    // Save system SGPRs and user data pointers before LS runs.
    ls.smov(Compiler::kTessOcOff, 2);
    ls.smov(Compiler::kTessWave, 3);
    ls.smov(Compiler::kTessTfOff, 4);
    ls.word(0xbe80040cu | (Compiler::kTessHsCb << 16));    // S_MOV_B64 s[68:69], s[12:13]
    ls.word(0xbe80040eu | (Compiler::kTessRingTab << 16)); // S_MOV_B64 s[70:71], s[14:15]
    ls.word(0xbe800408u | (0u << 16));                     // S_MOV_B64 s[0:1], s[8:9] (ls_vtab)
    ls.word(0xbe80040au | (2u << 16));                     // S_MOV_B64 s[2:3], s[10:11] (ls_cb)

    // Save HS VGPRs into FirstTemp..FirstTemp+3 before LS overwrites v0..v3.
    ls.smov(kExec, 193); // EXEC = -1 (merged shaders do not guarantee full EXEC at entry)
    ls.copy(FirstTemp + 0, 0); // patch_id
    ls.v2_imm(And, FirstTemp + 1, 0xffu, 1); // rel_patch
    ls.v2_imm(UShr, FirstTemp + 2, 8u, 1);
    ls.v2_imm(And, FirstTemp + 2, 0xffu, FirstTemp + 2); // inv_id
    ls.lane_id(FirstTemp + 3);
    ls.copy(3, 4); // ls_instance_id -> v3
    ls.copy(0, 2); // ls_vertex_id -> v0

    // --- LS phase ---
    ls.word(0x8707ff41u); ls.word(0xffu); // S_AND_B32 s7, s65, 0xff (ls_vert_count)
    ls.lane_mask10(kExec, 7, 6);
    const size_t br_skip_ls = out.code.size();
    ls.word(0xbf880000u); // S_CBRANCH_EXECZ skip_ls
    if (!ls.fetch_inputs(st)) return (out = {}, out.why = ls.why ? ls.why : "ls inputs", false);
    for (uint32_t r = ls.vs_output(0); r < ls.vs_output(static_cast<uint32_t>(vs_ir.outputs.size())); ++r) ls.imm(r, 0);
    if (!ls.run()) return (out = {}, out.why = ls.why ? ls.why : "ls body", false);
    // Restore active LS lanes (in case LS had early returns) and write LS outputs to LDS.
    ls.word(0x8707ff41u); ls.word(0xffu);
    ls.lane_mask10(kExec, 7, 6);
    for (uint32_t i = 0; i < vs_ir.outputs.size(); ++i) {
        if (tl.ls_out[i] < 0) continue;
        ls.imm(Addr, tl.ls_slots * 16u);
        ls.mul_lo(Addr, v(Addr), FirstTemp + 3); // lane_id * ls_slots * 16
        ls.v2_imm(IAdd, Addr, static_cast<uint32_t>(tl.ls_out[i]) * 16u, Addr);
        for (uint32_t c = 0; c < 4; ++c) {
            ls.lds_write(Addr, ls.vs_output(i) + c);
            if (c < 3) ls.v2_imm(IAdd, Addr, 4, Addr);
        }
    }
    ls.wait_lgkm();
    {
        const size_t fwd = out.code.size() - br_skip_ls - 1u;
        if (fwd > 32767u) return (out = {}, out.why = "ls branch", false);
        out.code[br_skip_ls] |= static_cast<uint16_t>(fwd);
    }
    ls.smov(kExec, 193); // EXEC = -1
    ls.word(0xbf8a0000u); // S_BARRIER

    // --- HS phase ---
    Compiler hs(target, tcs_ir, out.code);
    hs.first_temp = FirstTemp + 4u;
    hs.tess_tl = &tl;
    hs.tess_base = FirstTemp;

    hs.word(0x9387ff41u); hs.word(0x00080008u); // S_BFE_U32 s7, s65, 0x00080008 (hs_thread_count)
    hs.lane_mask10(kExec, 7, 6);
    const size_t br_skip_hs = out.code.size();
    hs.word(0xbf880000u); // S_CBRANCH_EXECZ skip_hs
    hs.word(0xbe800400u | (2u << 16) | Compiler::kTessHsCb); // S_MOV_B64 s[2:3], s[68:69] (hs_cb)

    // Zero/default tessellation levels in LDS (1.0f) for inv_id == 0 before TCS runs.
    hs.smov(Save, kExec);
    hs.cmp(IEq, kZero, FirstTemp + 2); // inv_id == 0
    hs.narrow();
    hs.imm(Addr, (tl.hs_p_slots + 2u) * 16u);
    hs.mul_lo(Addr, v(Addr), FirstTemp + 1); // rel_patch
    hs.v2_imm(IAdd, Addr, tl.lds_hs_p + tl.hs_p_slots * 16u, Addr);
    hs.imm(T, 0x3f800000u); // 1.0f
    for (uint32_t j = 0; j < 8; ++j) {
        hs.lds_write(Addr, T);
        if (j < 7) hs.v2_imm(IAdd, Addr, 4, Addr);
    }
    hs.wait_lgkm();
    hs.smov(kExec, Save);

    if (!hs.run()) return (out = {}, out.why = hs.why ? hs.why : "hs body", false);

    // Restore active HS lanes and synchronize patch outputs in LDS.
    hs.word(0x9387ff41u); hs.word(0x00080008u);
    hs.lane_mask10(kExec, 7, 6);
    hs.wait_lgkm();
    hs.word(0xbf8a0000u); // S_BARRIER

    // Store HS per-vertex outputs from LDS to offchip buffer.
    if (tl.hs_v_slots) {
        hs.descriptor_from(Compiler::kTessRingTab, 0u); // offchip_buf V# -> s[12:15]
        for (uint32_t sl = 0; sl < tl.hs_v_slots; ++sl) {
            hs.imm(Addr, tl.out_cp);
            hs.mul_lo(Addr, v(Addr), FirstTemp + 1); // rel_patch * out_cp
            hs.v2(IAdd, Addr, v(Addr), FirstTemp + 2); // + inv_id
            hs.imm(T, tl.hs_v_slots * 16u);
            hs.mul_lo(Addr, v(T), Addr);
            hs.v2_imm(IAdd, Addr, sl * 16u, Addr);
            for (uint32_t c = 0; c < 4; ++c) {
                hs.v2_imm(IAdd, T, tl.lds_hs_v, Addr);
                hs.lds_read(A, T);
                hs.buf_store_off(A, Addr, Compiler::kTessOcOff);
                if (c < 3) hs.v2_imm(IAdd, Addr, 4, Addr);
            }
        }
    }

    // Invocation 0 of each patch stores per-patch outputs to offchip buffer and TF levels to TF ring.
    hs.cmp(IEq, kZero, FirstTemp + 2); // inv_id == 0
    hs.narrow();
    const size_t br_not_inv0 = out.code.size();
    hs.word(0xbf880000u); // S_CBRANCH_EXECZ skip_inv0

    if (tl.hs_p_slots) {
        hs.descriptor_from(Compiler::kTessRingTab, 0u); // offchip_buf V# -> s[12:15]
        for (uint32_t sl = 0; sl < tl.hs_p_slots; ++sl) {
            hs.imm(B, (tl.hs_p_slots + 2u) * 16u);
            hs.mul_lo(B, v(B), FirstTemp + 1); // LDS base
            hs.v2_imm(IAdd, B, tl.lds_hs_p + sl * 16u, B);
            hs.imm(Addr, tl.hs_p_slots * 16u);
            hs.mul_lo(Addr, v(Addr), FirstTemp + 1); // offchip base
            hs.v2_imm(IAdd, Addr, tl.oc_p_base + sl * 16u, Addr);
            for (uint32_t c = 0; c < 4; ++c) {
                hs.lds_read(A, B);
                hs.buf_store_off(A, Addr, Compiler::kTessOcOff);
                if (c < 3) { hs.v2_imm(IAdd, B, 4, B); hs.v2_imm(IAdd, Addr, 4, Addr); }
            }
        }
    }

    // Write Tessellation Factors to TF ring (outer then inner; no header on GFX10.3).
    hs.descriptor_from(Compiler::kTessRingTab, 1u); // tf_ring V# -> s[12:15]
    const uint32_t no = S::outer_levels(tes_ir.domain);
    const uint32_t ni = tes_ir.domain == S::Domain::kTriangles ? 1u : tes_ir.domain == S::Domain::kQuads ? 2u : 0u;
    const uint32_t ntf = no + ni;
    hs.imm(B, (tl.hs_p_slots + 2u) * 16u);
    hs.mul_lo(B, v(B), FirstTemp + 1);
    hs.v2_imm(IAdd, B, tl.lds_hs_p + tl.hs_p_slots * 16u, B); // LDS addr of outer[0]
    hs.imm(Addr, ntf * 4u);
    hs.mul_lo(Addr, v(Addr), FirstTemp + 1); // TF ring offset = rel_patch * ntf * 4
    for (uint32_t j = 0; j < ntf; ++j) {
        // Isolines swap outer[0] and outer[1] in hardware TF ring.
        const uint32_t src_off = (tes_ir.domain == S::Domain::kIsolines) ? ((j ^ 1u) * 4u)
                                 : (j < no ? j * 4u : 16u + (j - no) * 4u);
        hs.v2_imm(IAdd, T, src_off, B);
        hs.lds_read(A, T);
        hs.buf_store_off(A, Addr, Compiler::kTessTfOff);
        if (j + 1 < ntf) hs.v2_imm(IAdd, Addr, 4u, Addr);
    }

    {
        const size_t fwd = out.code.size() - br_not_inv0 - 1u;
        if (fwd > 32767u) return (out = {}, out.why = "hs inv0 branch", false);
        out.code[br_not_inv0] |= static_cast<uint16_t>(fwd);
    }
    {
        const size_t fwd = out.code.size() - br_skip_hs - 1u;
        if (fwd > 32767u) return (out = {}, out.why = "hs branch", false);
        out.code[br_skip_hs] |= static_cast<uint16_t>(fwd);
    }
    hs.end();
    if (!ls.ok || !hs.ok) return (out = {}, out.why = "lshs encode", false);
    out.num_vgprs = regs;
    out.lds_bytes = tl.lds_bytes;
    return true;
}

bool compile_tes(Isa target, const gpu::pipe::State& st, const S::Module& tes_ir,
                 const TessLayout& tl, const uint8_t* fs_inputs, uint32_t count, VertexShader& out) {
    out = {};
    if (target != Isa::kGfx103 || tes_ir.stage != S::Stage::kTessEval || !st.fs_ir || count > 32 ||
        !S::validate(tes_ir) || tes_ir.shared_bytes || !tes_ir.images.empty()) {
        out.why = "tes stage";
        return false;
    }
    bool tex = false;
    for (const auto& i : tes_ir.code) tex |= S::op_info(i.op).cls == S::OpClass::kTex;
    const uint32_t regs = wave32_vgpr_alloc(target, FirstTemp + 4u + (tes_ir.temps + tes_ir.inputs.size() + tes_ir.outputs.size()) * 4u +
                                                    (tex ? FragmentIo::kTexRegs : 0u));
    if (regs > 256) return (out.why = "tes registers"), false;

    uint32_t pos = S::kNoRel, clip_idx[2] = {S::kNoRel, S::kNoRel}, cull_idx[2] = {S::kNoRel, S::kNoRel};
    uint8_t params[32], clip_mask = 0, cull_mask = 0;
    for (uint32_t n = 0; n < count; ++n) params[n] = Compiler::kUnlinked;
    for (uint32_t i = 0; i < tes_ir.outputs.size(); ++i) {
        const auto& o = tes_ir.outputs[i];
        if (o.sem == S::Sem::kViewport || o.sem == S::Sem::kLayer)
            return (out.why = "tes viewport or layer"), false;
        if (o.sem == S::Sem::kBackColor && (st.rs.flags & abi::kPipeRsTwoSide)) return (out.why = "two-sided colour"), false;
        if (o.sem == S::Sem::kPosition && !o.index) pos = i;
        if (o.sem == S::Sem::kClipDist && o.index < 2) clip_idx[o.index] = i, clip_mask |= static_cast<uint8_t>((o.mask & 0xfu) << (4 * o.index));
        if (o.sem == S::Sem::kCullDist && o.index < 2) cull_idx[o.index] = i, cull_mask |= static_cast<uint8_t>((o.mask & 0xfu) << (4 * o.index));
        for (uint32_t n = 0; n < count; ++n) {
            if (fs_inputs[n] >= st.fs_ir->inputs.size()) return false;
            const auto& in = st.fs_ir->inputs[fs_inputs[n]];
            if (o.sem == in.sem && o.index == in.index && o.sem != S::Sem::kPosition) params[n] = static_cast<uint8_t>(i);
        }
    }
    if (pos == S::kNoRel || tes_ir.outputs.size() >= Compiler::kUnlinked) return (out.why = "no tes position"), false;
    uint32_t cc_out[2]{}, ncc = 0;
    if (st.rs.flags & abi::kPipeRsProgPointSize) {
        for (uint32_t i = 0; i < tes_ir.outputs.size(); ++i) {
            if (tes_ir.outputs[i].sem != S::Sem::kPointSize) continue;
            if ((clip_mask | cull_mask) & 0xf0u) return (out.why = "point size with clip/cull 1"), false;
            cc_out[ncc++] = FirstTemp + 4u + (tes_ir.temps + tes_ir.inputs.size() + i) * 4u;
            out.point_size = true;
            break;
        }
    }
    for (uint32_t k = 0; k < 2; ++k) {
        if (clip_idx[k] != S::kNoRel && cull_idx[k] != S::kNoRel) return (out.why = "mixed clip/cull"), false;
        const uint32_t idx = clip_idx[k] != S::kNoRel ? clip_idx[k] : cull_idx[k];
        if (idx != S::kNoRel) cc_out[ncc++] = FirstTemp + 4u + (tes_ir.temps + tes_ir.inputs.size() + idx) * 4u;
    }

    // Hardware entry for TES (VS_EN=1, VGPR_COMP_CNT=3, OC_LDS_EN=1, vs_user_count=8):
    // v0=u, v1=v, v2=rel_patch_id, v3=patch_id; s[0:1]=ring_tab, s[2:3]=cb, s[4:5]=sbuf, s[6:7]=img, s8=unused, s9=offchip_off.
    Compiler cg(target, tes_ir, out.code);
    cg.first_temp = FirstTemp + 4u;
    cg.tess_tl = &tl;
    cg.tess_base = FirstTemp;
    cg.tess_dom = tes_ir.domain;
    cg.smov(Compiler::kTessOcOff, 9);
    cg.smov(65, kExec);               // save live lanes
    for (uint32_t k = 0; k < 4; ++k) cg.copy(FirstTemp + k, k);
    for (uint32_t r = cg.vs_output(0); r < cg.vs_output(static_cast<uint32_t>(tes_ir.outputs.size())); ++r) cg.imm(r, 0);
    if (!cg.run()) return (out = {}, out.why = cg.why ? cg.why : "tes body", false);
    cg.smov(kExec, 65);
    const uint32_t filler = cg.vs_output(pos);
    cg.export4(12, filler, !cc_out[0] && !cc_out[1]);
    if (cc_out[0]) cg.export4(13, cc_out[0], !cc_out[1]);
    if (cc_out[1]) cg.export4(14, cc_out[1], true);
    for (uint32_t n = 0; n < count; ++n)
        cg.export4(32 + n, params[n] == Compiler::kUnlinked ? filler : cg.vs_output(params[n]), false);
    cg.end();
    if (!cg.ok) return (out = {}, out.why = "tes export", false);
    out.num_vgprs = regs;
    out.clip_mask = clip_mask;
    out.cull_mask = cull_mask;
    return true;
}

bool plan_gs(const gpu::pipe::State& st, const S::Module& es_ir, const S::Module& gs_ir,
             const uint8_t* fs_inputs, uint32_t count, GsLayout& out) {
    out = {};
    if (!st.fs_ir || count > 32 || es_ir.outputs.size() > 48 || gs_ir.inputs.size() > 48 ||
        gs_ir.outputs.size() > 48)
        return false;
    const uint32_t in_verts = S::gs_prim_vertices(gs_ir.gs_in);
    const uint32_t inv = gs_ir.gs_invocations;
    const uint32_t mv = gs_ir.gs_max_vertices;
    if (!in_verts || in_verts > 6 || !mv || !inv || inv > S::kMaxGsInvocations || mv * inv > S::kMaxGsVertices) return false;
    out.in_verts = static_cast<uint8_t>(in_verts);
    out.max_verts = static_cast<uint16_t>(mv);
    out.num_params = static_cast<uint8_t>(count);
    for (auto& s : out.es_out) s = -1;
    for (auto& s : out.gs_in) s = -1;
    for (auto& s : out.slot_to_out) s = -1;
    for (auto& s : out.gs_param_slot) s = -1;

    // Link ES outputs -> GS per-vertex inputs.
    for (uint32_t i = 0; i < gs_ir.inputs.size(); ++i) {
        const auto& in = gs_ir.inputs[i];
        if (in.sem == S::Sem::kPrimitiveId) {
            if (es_ir.stage == S::Stage::kTessEval && out.es_patch_id_slot < 0)
                out.es_patch_id_slot = static_cast<int8_t>(out.es_slots++);
            continue;
        }
        if (in.sem == S::Sem::kInvocationId) continue;
        for (uint32_t j = 0; j < es_ir.outputs.size(); ++j) {
            const auto& o = es_ir.outputs[j];
            if (o.sem == in.sem && o.index == in.index) {
                if (out.es_out[j] < 0) out.es_out[j] = static_cast<int8_t>(out.es_slots++);
                out.gs_in[i] = out.es_out[j];
                break;
            }
        }
    }
    if (!out.es_slots) out.es_slots = 1;
    out.esgs_itemsize = static_cast<uint32_t>(out.es_slots) * 4u;

    // 1 Wave32 per subgroup: <= 32 ES vertices, <= 32 GS primitives, LDS <= 32 KiB.
    const uint32_t max_es = 32768u / (out.esgs_itemsize * 4u);
    const uint32_t es_v = max_es < 32u ? max_es : 32u;
    if (es_v < in_verts) return false;
    out.es_verts_per_subgrp = static_cast<uint16_t>(es_v);
    // Each GS instance consumes a lane. Keep the usual 16-primitive
    // limit and reduce it when the instances would span multiple waves.
    out.gs_prims_per_subgrp = static_cast<uint16_t>(inv > 2u ? 32u / inv : 16u);
    const uint32_t lds = es_v * out.esgs_itemsize * 4u;
    out.lds_bytes = lds ? lds : 256u;

    // Link GS outputs -> GSVS ring slots (POS0, optional POS1/POS2, then FS params).
    int8_t out_to_slot[48];
    for (auto& s : out_to_slot) s = -1;
    auto add_slot = [&](uint32_t oi) -> int8_t {
        if (out_to_slot[oi] >= 0) return out_to_slot[oi];
        if (out.gs_out_slots >= 40) return -1;
        const int8_t sl = static_cast<int8_t>(out.gs_out_slots++);
        out_to_slot[oi] = sl;
        out.slot_to_out[sl] = static_cast<int8_t>(oi);
        return sl;
    };

    uint32_t pos = S::kNoRel, ps_idx = S::kNoRel;
    uint32_t clip_idx[2] = {S::kNoRel, S::kNoRel}, cull_idx[2] = {S::kNoRel, S::kNoRel};
    for (uint32_t i = 0; i < gs_ir.outputs.size(); ++i) {
        const auto& o = gs_ir.outputs[i];
        if (o.sem == S::Sem::kViewport || o.sem == S::Sem::kLayer) return false;
        if (o.sem == S::Sem::kBackColor && (st.rs.flags & abi::kPipeRsTwoSide)) return false;
        if (o.sem == S::Sem::kPosition && !o.index) pos = i;
        if (o.sem == S::Sem::kPointSize && (st.rs.flags & abi::kPipeRsProgPointSize)) ps_idx = i;
        if (o.sem == S::Sem::kClipDist && o.index < 2) {
            clip_idx[o.index] = i;
            out.clip_mask |= static_cast<uint8_t>((o.mask & 0xfu) << (4 * o.index));
        }
        if (o.sem == S::Sem::kCullDist && o.index < 2) {
            cull_idx[o.index] = i;
            out.cull_mask |= static_cast<uint8_t>((o.mask & 0xfu) << (4 * o.index));
        }
    }
    if (pos == S::kNoRel) return false;
    if (ps_idx != S::kNoRel && ((out.clip_mask | out.cull_mask) & 0xf0u)) return false;
    if ((clip_idx[0] != S::kNoRel && cull_idx[0] != S::kNoRel) ||
        (clip_idx[1] != S::kNoRel && cull_idx[1] != S::kNoRel))
        return false;

    if (add_slot(pos) < 0) return false; // slot 0 is always POS0
    if (ps_idx != S::kNoRel) {
        out.pos1_slot = add_slot(ps_idx);
        out.point_size = true;
    }
    for (uint32_t k = 0; k < 2; ++k) {
        const uint32_t idx = clip_idx[k] != S::kNoRel ? clip_idx[k] : cull_idx[k];
        if (idx == S::kNoRel) continue;
        const int8_t sl = add_slot(idx);
        if (sl < 0) return false;
        if (out.pos1_slot < 0) out.pos1_slot = sl;
        else out.pos2_slot = sl;
    }
    for (uint32_t n = 0; n < count; ++n) {
        if (fs_inputs[n] >= st.fs_ir->inputs.size()) return false;
        const auto& in = st.fs_ir->inputs[fs_inputs[n]];
        for (uint32_t i = 0; i < gs_ir.outputs.size(); ++i) {
            const auto& o = gs_ir.outputs[i];
            if (o.sem == in.sem && o.index == in.index && o.sem != S::Sem::kPosition) {
                const int8_t sl = add_slot(i);
                if (sl < 0) return false;
                out.gs_param_slot[n] = sl;
                break;
            }
        }
    }

    out.gsvs_vert_dw = static_cast<uint32_t>(out.gs_out_slots) * 4u;
    out.gsvs_itemsize = out.gsvs_vert_dw * mv;
    // Must fit comfortably inside the 4 MiB GSVS ring with VGT_GS_PER_VS = 2.
    if (uint64_t{out.gsvs_itemsize} * 4u * 64u > (4u << 20) / 2u) return false;
    return true;
}

bool compile_esgs(Isa target, const gpu::pipe::State& st, const S::Module& es_ir,
                  const S::Module& gs_ir, const GsLayout& gl, const TessLayout* tl, GsShader& out) {
    out = {};
    if (target != Isa::kGfx103 || gs_ir.stage != S::Stage::kGeometry ||
        (tl ? es_ir.stage != S::Stage::kTessEval : es_ir.stage != S::Stage::kVertex)) {
        out.why = "gs stage";
        return false;
    }
    if (!S::validate(es_ir) || !S::validate(gs_ir) || es_ir.shared_bytes || gs_ir.shared_bytes ||
        !es_ir.sbufs.empty() || !es_ir.images.empty() || !es_ir.samplers.empty() ||
        !gs_ir.sbufs.empty() || !gs_ir.images.empty() || !gs_ir.samplers.empty() ||
        st.nattrib > gpu::pipe::kMaxAttribs) {
        out.why = "gs stage resources";
        return false;
    }
    const uint32_t es_first = tl ? FirstTemp + 12u : FirstTemp + 8u;
    const uint32_t es_need = es_first + (es_ir.temps + es_ir.inputs.size() + es_ir.outputs.size()) * 4u;
    const uint32_t gs_need = FirstTemp + 8u + (gs_ir.temps + gs_ir.outputs.size()) * 4u;
    const uint32_t regs = wave32_vgpr_alloc(target, es_need > gs_need ? es_need : gs_need);
    if (regs > 256) return (out.why = "gs registers"), false;

    // Hardware entry (merged ES-GS, Wave32, USER_SGPR=8):
    // s2=gs2vs_off, s3=merged_wave_info (es_verts[7:0], gs_prims[15:8], gs_wave_id[23:16]),
    // s4=tcs_offchip_off (if TES+GS),
    // s[8:9]=es_vtab (or tess_ring_tab), s[10:11]=es_cb, s[12:13]=gs_cb, s[14:15]=gsvs_tab.
    // v0=vtx01, v1=vtx23, v2=gs_prim_id, v3=gs_inv_id, v4=vtx45,
    // v5..v8 = ES inputs (VS: v5=vtx_id, v8=inst_id; TES: v5=u, v6=v, v7=rel_patch, v8=patch_id).
    Compiler es(target, es_ir, out.code);
    es.first_temp = es_first;
    if (tl) {
        es.tess_tl = tl;
        es.tess_base = FirstTemp + 8u;
        es.tess_dom = es_ir.domain;
    }

    // Save system SGPRs and user data pointers before ES runs.
    es.smov(Compiler::kGs2VsOff, 2);
    es.smov(Compiler::kGsWave, 3);
    es.word(0x9380ff03u | (Compiler::kGsWaveId << 16)); es.word(0x00080010u); // S_BFE_U32 s67, s3, 0x00080010 (gs_wave_id)
    es.smov(Compiler::kTessOcOff, 4);
    es.word(0xbe80040cu | (Compiler::kGsCb << 16));      // S_MOV_B64 s[68:69], s[12:13]
    es.word(0xbe80040eu | (Compiler::kGsRingTab << 16)); // S_MOV_B64 s[70:71], s[14:15]
    es.word(0xbe800408u | (0u << 16));                   // S_MOV_B64 s[0:1], s[8:9]
    es.word(0xbe80040au | (2u << 16));                   // S_MOV_B64 s[2:3], s[10:11]

    // Save the GS inputs before ES overwrites v0..v4.
    es.smov(kExec, 193); // EXEC = -1 (merged shaders do not guarantee full EXEC at entry)
    es.copy(FirstTemp + 0, 0); // vtx0 | (vtx1 << 16)
    es.copy(FirstTemp + 1, 1); // vtx2 | (vtx3 << 16)
    es.copy(FirstTemp + 2, 2); // gs_prim_id
    es.copy(FirstTemp + 3, 4); // vtx4 | (vtx5 << 16)
    if (gs_ir.gs_invocations > 1) es.v2_imm(And, FirstTemp + 7, 31u, 3); // InvocationID in v3[4:0]
    es.lane_id(FirstTemp + 4);
    if (tl) {
        for (uint32_t k = 0; k < 4u; ++k) es.copy(FirstTemp + 8u + k, 5u + k); // u, v, rel_patch, patch_id
    } else {
        es.copy(3, 8); // instance_id -> v3
        es.copy(0, 5); // vertex_id -> v0
    }

    // --- ES phase ---
    es.word(0x8707ff41u); es.word(0xffu); // S_AND_B32 s7, s65, 0xff (es_vert_count)
    es.lane_mask10(kExec, 7, 6);
    const size_t br_skip_es = out.code.size();
    es.word(0xbf880000u); // S_CBRANCH_EXECZ skip_es
    if (!tl && !es.fetch_inputs(st)) return (out = {}, out.why = es.why ? es.why : "es inputs", false);
    for (uint32_t r = es.vs_output(0); r < es.vs_output(static_cast<uint32_t>(es_ir.outputs.size())); ++r) es.imm(r, 0);
    if (!es.run()) return (out = {}, out.why = es.why ? es.why : "es body", false);
    // Restore active ES lanes and store linked ES outputs to LDS.
    es.word(0x8707ff41u); es.word(0xffu);
    es.lane_mask10(kExec, 7, 6);
    for (uint32_t i = 0; i < es_ir.outputs.size(); ++i) {
        if (gl.es_out[i] < 0) continue;
        es.imm(Addr, gl.esgs_itemsize * 4u);
        es.mul_lo(Addr, v(Addr), FirstTemp + 4); // lane_id * esgs_itemsize * 4
        es.v2_imm(IAdd, Addr, static_cast<uint32_t>(gl.es_out[i]) * 16u, Addr);
        for (uint32_t c = 0; c < 4u; ++c) {
            es.lds_write(Addr, es.vs_output(i) + c);
            if (c < 3u) es.v2_imm(IAdd, Addr, 4u, Addr);
        }
    }
    if (tl && gl.es_patch_id_slot >= 0) {
        es.imm(Addr, gl.esgs_itemsize * 4u);
        es.mul_lo(Addr, v(Addr), FirstTemp + 4);
        es.v2_imm(IAdd, Addr, static_cast<uint32_t>(gl.es_patch_id_slot) * 16u, Addr);
        es.lds_write(Addr, FirstTemp + 11); // TES patch_id -> LDS for GS gl_PrimitiveIDIn
    }
    es.wait_lgkm();
    {
        const size_t fwd = out.code.size() - br_skip_es - 1u;
        if (fwd > 32767u) return (out = {}, out.why = "es branch", false);
        out.code[br_skip_es] |= static_cast<uint16_t>(fwd);
    }
    es.smov(kExec, 193); // EXEC = -1
    es.word(0xbf8a0000u); // S_BARRIER

    // --- GS phase ---
    Compiler gs(target, gs_ir, out.code);
    gs.first_temp = FirstTemp + 8u;
    gs.gs_gl = &gl;
    gs.gs_base = FirstTemp;

    gs.word(0x9387ff41u); gs.word(0x00080008u); // S_BFE_U32 s7, s65, 0x00080008 (gs_prim_count)
    gs.lane_mask10(kExec, 7, 6);
    const size_t br_skip_gs = out.code.size();
    gs.word(0xbf880000u); // S_CBRANCH_EXECZ skip_gs
    gs.word(0xbe800400u | (2u << 16) | Compiler::kGsCb); // S_MOV_B64 s[2:3], s[68:69] (gs_cb)

    // The copy shader reads a 16-lane swizzle. Lanes 16..31 start
    // after all components and vertices of the first 16 lanes.
    gs.imm(FirstTemp + 5, 0u);
    gs.v2_imm(And, FirstTemp + 6, 15u, FirstTemp + 4);
    gs.v2_imm(Shl, FirstTemp + 6, 2u, FirstTemp + 6);
    gs.v2_imm(And, T, 16u, FirstTemp + 4);
    gs.imm(Addr, gl.gsvs_itemsize * 4u);
    gs.mul_lo(Addr, v(Addr), T);
    gs.v2(IAdd, FirstTemp + 6, v(Addr), FirstTemp + 6);

    for (uint32_t r = gs.gs_output(0); r < gs.gs_output(static_cast<uint32_t>(gs_ir.outputs.size())); ++r) gs.imm(r, 0);
    if (!gs.run()) return (out = {}, out.why = gs.why ? gs.why : "gs body", false);

    {
        const size_t fwd = out.code.size() - br_skip_gs - 1u;
        if (fwd > 32767u) return (out = {}, out.why = "gs branch", false);
        out.code[br_skip_gs] |= static_cast<uint16_t>(fwd);
    }
    gs.smov(kExec, 193); // EXEC = -1
    gs.smov(124, Compiler::kGsWaveId); // M0 = gs_wave_id
    gs.word(0xbf900003u); // S_SENDMSG(MSG_GS_DONE, GS_OP_NOP)
    gs.end();
    if (!es.ok || !gs.ok) return (out = {}, out.why = "esgs encode", false);
    out.num_vgprs = regs;
    out.lds_bytes = gl.lds_bytes;
    return true;
}

bool compile_gs_copy(Isa target, const GsLayout& gl, VertexShader& out) {
    out = {};
    if (target != Isa::kGfx103 || !gl.gs_out_slots || gl.gs_out_slots > 40 || gl.num_params > 32 || !gl.max_verts) {
        out.why = "gs copy layout";
        return false;
    }
    const uint32_t regs = wave32_vgpr_alloc(target, FirstTemp + static_cast<uint32_t>(gl.gs_out_slots) * 4u);
    if (regs > 256) return (out.why = "gs copy registers"), false;

    Encoder enc{target, out.code};
    enc.descriptor_from(0u, 0u); // GSVS ring V# -> s[12:15]
    enc.v2_imm(Shl, B, 2u, 0u);  // byte offset = v0 << 2
    for (uint32_t sl = 0; sl < gl.gs_out_slots; ++sl) {
        for (uint32_t c = 0; c < 4u; ++c) {
            const uint32_t k = sl * 4u + c;
            enc.v2_imm(IAdd, Addr, k * gl.max_verts * 64u, B);
            const uint32_t dst = FirstTemp + sl * 4u + c;
            enc.word(0xe030d000u); // BUFFER_LOAD_DWORD OFFEN, GLC, DLC (GFX10.3)
            enc.word(0x80030000u | (dst << 8) | Addr); // SOFFSET = 0 (kZero), V# = s[12:15]
            enc.wait_vm();
        }
    }
    const uint32_t pos_reg = FirstTemp;
    const uint32_t pos1_reg = gl.pos1_slot >= 0 ? FirstTemp + static_cast<uint32_t>(gl.pos1_slot) * 4u : 0u;
    const uint32_t pos2_reg = gl.pos2_slot >= 0 ? FirstTemp + static_cast<uint32_t>(gl.pos2_slot) * 4u : 0u;
    enc.export4(12, pos_reg, !pos1_reg && !pos2_reg);
    if (pos1_reg) enc.export4(13, pos1_reg, !pos2_reg);
    if (pos2_reg) enc.export4(14, pos2_reg, true);
    for (uint32_t n = 0; n < gl.num_params; ++n) {
        const int8_t sl = gl.gs_param_slot[n];
        enc.export4(32 + n, sl >= 0 ? FirstTemp + static_cast<uint32_t>(sl) * 4u : pos_reg, false);
    }
    enc.end();
    if (!enc.ok) return (out = {}, out.why = "gs copy encode", false);
    out.num_vgprs = regs;
    out.point_size = gl.point_size;
    out.clip_mask = gl.clip_mask;
    out.cull_mask = gl.cull_mask;
    return true;
}

namespace {
struct ImageDims {
    uint8_t coords, layer, dim;
    int8_t ref;
    bool cube, ms;
};
bool image_dims(S::TexTarget t, ImageDims& out) {
    switch (t) {
    case S::TexTarget::k1D: out = {1, 0, 0, -1, false, false}; return true;
    case S::TexTarget::k2D: case S::TexTarget::kRect: out = {2, 0, 1, -1, false, false}; return true;
    case S::TexTarget::k3D: out = {3, 0, 2, -1, false, false}; return true;
    case S::TexTarget::kCube: out = {3, 0, 3, -1, true, false}; return true;
    case S::TexTarget::k1DArray: out = {1, 1, 4, -1, false, false}; return true;
    case S::TexTarget::k2DArray: out = {2, 1, 5, -1, false, false}; return true;
    case S::TexTarget::kCubeArray: out = {3, 1, 3, -1, true, false}; return true;
    case S::TexTarget::k2DMS: out = {2, 0, 6, -1, false, true}; return true;
    case S::TexTarget::k2DMSArray: out = {2, 1, 7, -1, false, true}; return true;
    case S::TexTarget::kShadow1D: out = {1, 0, 0, 1, false, false}; return true;
    case S::TexTarget::kShadow2D: case S::TexTarget::kShadowRect: out = {2, 0, 1, 2, false, false}; return true;
    case S::TexTarget::kShadowCubeArray: out = {3, 1, 3, 5, true, false}; return true;
    case S::TexTarget::kShadowCube: out = {3, 0, 3, 3, true, false}; return true;
    case S::TexTarget::kShadow1DArray: out = {1, 1, 4, 2, false, false}; return true;
    case S::TexTarget::kShadow2DArray: out = {2, 1, 5, 3, false, false}; return true;
    default: return false;
    }
}
} // namespace

bool emit_image_op(isa::Encoder& enc, const S::Inst& i, uint32_t ops, uint32_t dst,
                   uint32_t sbase, bool is_fs, const char*& why, bool direct_2d, uint32_t gather) {
    using S::Op;
    constexpr uint32_t kMipPtr = 72, kMipMeta = 74, kOobExec = 75, kMipHdr = 76, kExecSave = 84, kWaveMask = 85,
                       kCurLod = 86, kOff = 87, kImage = 88, kSampler = 96, kScratch = 10, kImageStride = 64;
    ImageDims d;
    const bool offset = S::has_tex_offset(i);
    if (i.target == S::TexTarget::kBuffer && enc.target == Isa::kGfx103 && !offset &&
        (i.op == Op::kTxf || i.op == Op::kTxs)) {
        enc.word(0xf4080000u | (kImage << 6) | (sbase >> 1)); // S_LOAD_DWORDX4
        enc.word(0xfa000000u | i.unit * kImageStride);
        enc.wait_lgkm();
        if (i.op == Op::kTxs) {
            enc.v1(isa::Mov, dst, kImage + 2); // NUM_RECORDS
            for (uint32_t c = 1; c < 4; ++c) enc.imm(dst + c, 0);
        } else {
            enc.word(0xe00ce000u); // BUFFER_LOAD_FORMAT_XYZW IDXEN
            enc.word(0x80000000u | (kImage / 4) << 16 | dst << 8 | ops);
            enc.wait_vm();
        }
        return enc.ok;
    }
    if (!image_dims(i.target, d) || (offset && (i.op == Op::kTxs || i.op == Op::kTxp))) return (why = "texture target"), false;
    uint32_t op10, op11;
    bool sampled = true;
    switch (i.op) {
    case Op::kTex: case Op::kTxp:
        if (is_fs) op10 = offset ? 48 : 32, op11 = offset ? 37 : 27;
        else op10 = offset ? 55 : 39, op11 = offset ? 41 : 31; // IMAGE_SAMPLE_LZ(_O)
        break;
    case Op::kTg4:
        if (!gather) return (why = "texture gather"), false;
        op10 = offset ? 87 : 71, op11 = 0; // IMAGE_GATHER4_LZ(_O)
        break;
    case Op::kTxd: op10 = offset ? 50 : 34, op11 = offset ? 38 : 28; break;
    case Op::kTxl: op10 = offset ? 52 : 36, op11 = offset ? 39 : 29; break;
    case Op::kTxb:
        if (!is_fs) return (why = "lod bias outside fragment"), false;
        op10 = offset ? 53 : 37, op11 = offset ? 40 : 30;
        break;
    case Op::kTxf: op10 = op11 = d.ms ? 0u : 1u, sampled = false; break; // IMAGE_LOAD (MS) or IMAGE_LOAD_MIP
    case Op::kTxs: op10 = 14, op11 = 23, sampled = false; break; // IMAGE_GET_RESINFO
    default: return false;
    }
    if (d.ms && sampled) return (why = "msaa texture op"), false;
    if (d.cube && (i.op == Op::kTxf || i.op == Op::kTxp))
        return (why = "cube texture op"), false;
    if (d.ref >= 0) {
        if (!sampled || (i.op == Op::kTxp && d.ref >= 3)) return (why = "shadow texture op"), false;
        op10 += 8, op11 += 5; // IMAGE_SAMPLE_C*
    }
    if (d.cube && i.op == Op::kTxd) {
        // Project both direction derivatives onto the selected face before
        // mip selection. For q = sc/(2*ma), dq = (dsc - 2*q*dma)/(2*ma).
        // Signed axes per face, in +X, -X, +Y, -Y, +Z, -Z order.
        constexpr int axes[6][2] = {{-3,-2}, {3,-2}, {1,3}, {1,-3}, {1,-2}, {-1,-2}};
        const auto face = ops + 12, inv = face + 1, q = inv + 1, tmp = q + 2;
        enc.cube(0, face, ops, ops + 1, ops + 2);
        enc.cube(3, inv, ops, ops + 1, ops + 2);
        enc.v2_imm(isa::And, inv, 0x7fffffffu, inv);
        enc.v1(isa::Rcp, inv, isa::v(inv));
        for (unsigned k = 0; k < 2; ++k) {
            enc.cube(k + 1, q + k, ops, ops + 1, ops + 2);
            enc.v2(isa::Mul, q + k, isa::v(q + k), inv);
            enc.v2(isa::Add, q + k, isa::v(q + k), q + k);
        }
        for (unsigned f = 0; f < 6; ++f) {
            enc.cmp_imm(isa::FEq, __builtin_bit_cast(uint32_t, float(f)), face);
            enc.mask(kWaveMask);
            for (uint32_t g = ops + 4; g <= ops + 8; g += 4) {
                for (unsigned k = 0; k < 2; ++k) {
                    const int axis = axes[f][k];
                    const uint32_t src = g + (axis < 0 ? -axis : axis) - 1;
                    if (axis < 0) enc.v2_imm(isa::Xor, tmp + k, 0x80000000u, src);
                    else enc.copy(tmp + k, src);
                    enc.fma(tmp + k, q + k, g + f / 2, isa::v(tmp + k), !(f & 1));
                }
                for (unsigned k = 0; k < 2; ++k) enc.v2(isa::Mul, g + k, isa::v(tmp + k), inv);
            }
            enc.smov(isa::kExec, kWaveMask);
        }
    }
    const uint32_t base = direct_2d ? ops : ops + 12;
    auto emit_img = [&](uint32_t o10, uint32_t o11, bool smp, uint32_t out_r) {
        const uint32_t samp = smp ? kSampler / 4 : 0;
        if (enc.gfx11()) {
            enc.word(0xf0000f00u | o11 << 18 | uint32_t{d.dim} << 2 | (smp ? 0 : 1u << 7));
            enc.word(base | out_r << 8 | (kImage / 4) << 16 | samp << 26);
        } else {
            const uint32_t dmask = gather ? gather : 15u;
            enc.word(0xf0000000u | dmask << 8 | o10 << 18 | uint32_t{d.dim} << 3 | (smp ? 0 : 1u << 12));
            enc.word(base | out_r << 8 | (kImage / 4) << 16 | samp << 21);
        }
        enc.wait_vm();
        if (d.cube && d.layer && i.op == Op::kTxs) {
            // GET_RESINFO reports faces. One cube has six array slices.
            enc.mul_hi_imm(out_r + 2, 0xaaaaaaabu, out_r + 2);
            enc.v2_imm(isa::UShr, out_r + 2, 2, out_r + 2);
        }
    };
    auto build_addr = [&](bool mip_mode, uint32_t& coord_start) -> uint32_t {
        uint32_t n = 0;
        auto at = [&] { return base + n++; };
        coord_start = 0;
        if (i.op == Op::kTxs) {
            if (d.ms || mip_mode) enc.imm(at(), 0);
            else enc.copy(at(), ops);
            return n;
        }
        if (i.op == Op::kTxp) enc.v1(isa::Rcp, kScratch, isa::v(ops + 3));
        if (offset && sampled)
            enc.imm(at(), (uint32_t(i.offset[0]) & 63) | (uint32_t(i.offset[1]) & 63) << 8 | (uint32_t(i.offset[2]) & 63) << 16);
        if (!mip_mode && i.op == Op::kTxb) enc.copy(at(), ops + 4);
        if (d.ref >= 0) {
            const uint32_t r = at();
            if (i.op == Op::kTxp) enc.v2(isa::Mul, r, isa::v(ops + d.ref), kScratch);
            else enc.copy(r, ops + d.ref);
        }
        if (!mip_mode && i.op == Op::kTxd) {
            for (uint32_t k = 0; k < (d.cube ? 2 : d.coords); ++k) enc.copy(at(), ops + 4 + k);
            for (uint32_t k = 0; k < (d.cube ? 2 : d.coords); ++k) enc.copy(at(), ops + 8 + k);
        }
        coord_start = n;
        if (d.cube) {
            const uint32_t u = at(), vr = at(), id = at();
            enc.cube(3, kScratch, ops, ops + 1, ops + 2); // ma = 2 * max(|x|,|y|,|z|)
            enc.v2_imm(isa::And, kScratch, 0x7fffffffu, kScratch);
            enc.v1(isa::Rcp, kScratch, isa::v(kScratch));
            enc.cube(1, u, ops, ops + 1, ops + 2); // sc
            enc.cube(2, vr, ops, ops + 1, ops + 2); // tc
            enc.cube(0, id, ops, ops + 1, ops + 2); // face id
            enc.v2(isa::Mul, u, isa::v(u), kScratch);
            enc.v2_imm(isa::Add, u, 0x3fc00000u, u); // + 1.5
            enc.v2(isa::Mul, vr, isa::v(vr), kScratch);
            enc.v2_imm(isa::Add, vr, 0x3fc00000u, vr); // + 1.5
            if (d.layer) {
                enc.v2_imm(isa::Add, kScratch, 0x3f000000u, ops + 3);
                enc.v1(isa::Floor, kScratch, isa::v(kScratch));
                enc.v2_imm(isa::Mul, kScratch, 0x41000000u, kScratch); // * 8.0
                enc.v2(isa::Add, id, isa::v(kScratch), id);
            }
        } else {
            for (uint32_t k = 0; k < d.coords; ++k) {
                const uint32_t r = at();
                if (i.op == Op::kTxp) enc.v2(isa::Mul, r, isa::v(ops + k), kScratch);
                else if (i.op == Op::kTxf && i.offset[k]) enc.v2_imm(isa::IAdd, r, uint32_t(int32_t(i.offset[k])), ops + k);
                else enc.copy(r, ops + k);
            }
            if (d.layer) {
                const uint32_t r = at();
                if (sampled) {
                    // Nearest layer as in gpu::sw. Clamping is part of the descriptor.
                    enc.v2_imm(isa::Add, r, 0x3f000000u, ops + d.coords);
                    enc.v1(isa::Floor, r, isa::v(r));
                } else enc.copy(r, ops + d.coords);
            }
        }
        if (!mip_mode && (i.op == Op::kTxl || i.op == Op::kTxf)) enc.copy(at(), ops + 4);
        return n;
    };
    const uint32_t table = i.unit * kImageStride;
    enc.word(0xf40c0000u | (kImage << 6) | (sbase >> 1)); // S_LOAD_DWORDX8 s[88:95], s[sbase:sbase+1]
    enc.word((enc.gfx11() ? 0xf8000000u : 0xfa000000u) | table);
    if (sampled) {
        enc.word(0xf4080000u | (kSampler << 6) | (sbase >> 1)); // S_LOAD_DWORDX4 s[96:99], s[sbase:sbase+1]
        enc.word((enc.gfx11() ? 0xf8000000u : 0xfa000000u) | (table + 32));
    }
    if (direct_2d) {
        // Keep implicit derivatives and min/mag filtering, but skip the mip table.
        enc.wait_lgkm();
        emit_img(op10, op11, true, dst);
        return enc.ok;
    }
    auto br_placeholder = [&](uint32_t op10_br, uint32_t op11_br) -> size_t {
        enc.before_branch();
        const size_t at = enc.code.size();
        enc.word(enc.gfx11() ? op11_br : op10_br);
        return at;
    };
    auto patch_br = [&](size_t at) {
        const size_t fwd = enc.code.size() - at - 1;
        if (fwd > 32767u) enc.ok = false;
        else if (at < enc.code.size()) enc.code[at] |= static_cast<uint16_t>(fwd);
    };
    if (d.ms || gather) { // TG4 always reads the base level
        enc.wait_lgkm();
        uint32_t cs = 0;
        build_addr(false, cs);
        if (enc.target == Isa::kGfx103 && i.target == S::TexTarget::k2DMS) {
            // S_BITCMP1_B32 on the linear-plane marker in descriptor word 7.
            enc.word(0xbf0d0000u | (isa::kZero << 8) | (kImage + 7));
            const size_t native = br_placeholder(0xbf840000u, 0);
            if (i.op == Op::kTxs) {
                enc.v1(isa::Mov, dst, kImage + 4);
                enc.v1(isa::Mov, dst + 1, kImage + 5);
                enc.imm(dst + 2, 0);
                enc.imm(dst + 3, 1);
            } else {
                const uint32_t idx = base + 3;
                enc.mul_lo(idx, kImage + 5, base + 2);
                enc.v2(isa::IAdd, idx, isa::v(base + 1), idx);
                enc.mul_lo(idx, kImage + 6, idx);
                enc.v2(isa::IAdd, idx, isa::v(base), idx);
                // Invalid coordinates must not address row padding or another sample.
                enc.cmp(isa::UGt, kImage + 4, base);
                enc.v2(isa::Select, idx, isa::kMinusOne, idx);
                enc.cmp(isa::UGt, kImage + 5, base + 1);
                enc.v2(isa::Select, idx, isa::kMinusOne, idx);
                enc.v1(isa::Mov, base + 4, kImage + 7);
                enc.v2_imm(isa::UShr, base + 4, 3, base + 4);
                enc.cmp(isa::UGt, isa::v(base + 4), base + 2);
                enc.v2(isa::Select, idx, isa::kMinusOne, idx);
                enc.word(0xe00ce000u); // BUFFER_LOAD_FORMAT_XYZW IDXEN
                enc.word(0x80000000u | (kImage / 4) << 16 | dst << 8 | idx);
                enc.wait_vm();
                enc.word(0xbf0d0000u | ((isa::kZero + 2) << 8) | (kImage + 7));
                const size_t rgba = br_placeholder(0xbf850000u, 0);
                enc.word(0xbf0d0000u | (isa::kOne << 8) | (kImage + 7));
                const size_t stencil = br_placeholder(0xbf850000u, 0);
                enc.v2_imm(isa::And, dst, 0xffffffu, dst);
                enc.v1(isa::U2F, dst, isa::v(dst));
                enc.v2_imm(isa::Mul, dst, __builtin_bit_cast(uint32_t, 1.f / 16777215.f), dst);
                enc.copy(dst + 1, dst), enc.copy(dst + 2, dst);
                enc.imm(dst + 3, 0x3f800000u);
                const size_t depth_done = br_placeholder(0xbf820000u, 0);
                patch_br(stencil);
                enc.v2_imm(isa::UShr, dst, 24, dst);
                patch_br(depth_done);
                patch_br(rgba);
            }
            const size_t done = br_placeholder(0xbf820000u, 0);
            patch_br(native);
            emit_img(op10, op11, sampled, dst);
            patch_br(done);
            return enc.ok;
        }
        emit_img(op10, op11, sampled, dst);
        return enc.ok;
    }
    // Load mip metadata (ptr[0..1], info, inverse squared anisotropy) from the unit's upper 16 bytes.
    enc.word(0xf4080000u | (kMipPtr << 6) | (sbase >> 1)); // S_LOAD_DWORDX4 s[72:75], s[sbase:sbase+1]
    enc.word((enc.gfx11() ? 0xf8000000u : 0xfa000000u) | (table + 48));
    enc.wait_lgkm();
    auto s_and_imm = [&](uint32_t sd, uint32_t sa, uint32_t imm) {
        const uint32_t op = enc.gfx11() ? 0x8b000000u : 0x87000000u;
        const uint32_t sel = isa::Encoder::selector(imm);
        enc.word(op | (sd << 16) | (sel << 8) | sa);
        if (sel == isa::kLit) enc.word(imm);
    };
    auto s_lshl_imm = [&](uint32_t sd, uint32_t sa, uint32_t sh) {
        enc.word((enc.gfx11() ? 0x84000000u : 0x8f000000u) | (sd << 16) | ((isa::kZero + sh) << 8) | sa);
    };
    auto s_xor = [&](uint32_t sd, uint32_t sa, uint32_t sb) {
        enc.word((enc.gfx11() ? 0x8d000000u : 0x89000000u) | (sd << 16) | (sb << 8) | sa);
    };
    // Sampled ops take the mip path when mip_filter != None (bits 5:4); kTxf/kTxs when has_mip (bit 6).
    s_and_imm(kOff, kMipMeta, sampled ? 0x30u : 0x40u);
    const size_t br_mip = br_placeholder(0xbf850000u, 0xbfa20000u); // S_CBRANCH_SCC1 mip_path
    // Fast single-level path
    uint32_t cs = 0;
    build_addr(false, cs);
    emit_img(op10, op11, sampled, dst);
    const size_t br_done_single = br_placeholder(0xbf820000u, 0xbfa00000u); // S_BRANCH done
    // Mipmapped path: load 32-byte header (min_lod, max_lod, lod_bias, flags, w0, h0, d0, 0).
    patch_br(br_mip);
    enc.word(0xf40c0000u | (kMipHdr << 6) | (kMipPtr >> 1)); // S_LOAD_DWORDX8 s[76:83], s[72:73], 0
    enc.word(enc.gfx11() ? 0xf8000000u : 0xfa000000u);
    enc.wait_lgkm();
    s_and_imm(kMipHdr + 7, kMipHdr + 3, 15u); // s83 = max_idx
    const bool gradients = enc.target == Isa::kGfx103 && sampled &&
                           (i.op == Op::kTxd || (is_fs && i.op != Op::kTxl));
    auto waterfall = [&](uint32_t v_lod, uint32_t o10, uint32_t o11, bool smp, uint32_t out_r) {
        enc.smov(kExecSave, isa::kExec);
        const size_t loop = enc.code.size();
        enc.word(0x7e000000u | (kCurLod << 17) | (2u << 9) | isa::v(v_lod)); // V_READFIRSTLANE_B32 s86, v_lod
        enc.cmp(isa::IEq, kCurLod, v_lod);
        enc.mask(kWaveMask);
        s_lshl_imm(kOff, kCurLod, 5u); // * 32
        enc.word(0xf40c0000u | (kImage << 6) | (kMipPtr >> 1)); // S_LOAD_DWORDX8 s[88:95], s[72:73], s87 offset:32
        enc.word((kOff << 25) | 32u);
        enc.wait_lgkm();
        if (gradients) {
            // Explicit LOD discards the footprint. Preserve derivatives for
            // anisotropic taps inside each selected single-level descriptor.
            s_and_imm(kOff, kSampler, 7u << 9);
            const size_t isotropic = br_placeholder(0xbf840000u, 0); // S_CBRANCH_SCC0
            emit_img(op10, op11, true, out_r);
            const size_t done = br_placeholder(0xbf820000u, 0);
            patch_br(isotropic);
            emit_img(o10, o11, smp, out_r);
            patch_br(done);
        } else emit_img(o10, o11, smp, out_r);
        s_xor(isa::kExec, isa::kExec, kWaveMask);
        enc.repeat(loop);
        enc.smov(isa::kExec, kExecSave);
    };
    const uint32_t v_lod_f = ops + 19,
                   v_c1 = ops + 23, v_tmp = ops + 27;
    if (!sampled) {
        const uint32_t v_lod0 = ops + 20;
        // kTxf / kTxs: explicit integer LOD; out-of-range LOD returns zero.
        enc.copy(v_lod0, i.op == Op::kTxs ? ops : ops + 4);
        for (uint32_t c = 0; c < 4; ++c) enc.imm(dst + c, 0);
        enc.cmp(isa::UGe, kMipHdr + 7, v_lod0); // max_idx >= v_lod0
        enc.smov(kOobExec, isa::kExec);
        enc.narrow();
        const size_t br_oob = br_placeholder(0xbf880000u, 0xbfa50000u); // S_CBRANCH_EXECZ
        uint32_t mcs = 0;
        build_addr(true, mcs);
        const uint32_t lo10 = i.op == Op::kTxs ? 14u : 0u, lo11 = i.op == Op::kTxs ? 23u : 0u;
        waterfall(v_lod0, lo10, lo11, false, dst);
        patch_br(br_oob);
        enc.smov(isa::kExec, kOobExec);
        patch_br(br_done_single);
        return enc.ok;
    }
    // Build base coordinates and compute LOD before selecting level descriptors.
    uint32_t mcs = 0;
    const uint32_t lod_slot = base + build_addr(true, mcs);
    const uint32_t d_coords = d.cube ? 2u : d.coords;
    if (i.op == Op::kTxl) {
        enc.copy(v_lod_f, ops + 4);
    } else if (!is_fs && i.op != Op::kTxd) {
        enc.v1(isa::Mov, v_lod_f, kMipHdr + 2); // lod_bias
    } else {
        enc.imm(v_c1, 0); // dx2
        enc.imm(v_c1 + 1, 0); // dy2
        for (uint32_t k = 0; k < d_coords; ++k) {
            const uint32_t sz = kMipHdr + 4 + k;
            if (i.op == Op::kTxd) {
                enc.v2(isa::Mul, v_tmp, sz, ops + 4 + k);
                enc.fma(v_c1, v_tmp, v_tmp, isa::v(v_c1));
                enc.v2(isa::Mul, v_tmp, sz, ops + 8 + k);
                enc.fma(v_c1 + 1, v_tmp, v_tmp, isa::v(v_c1 + 1));
            } else {
                enc.quad_diff(v_tmp, base + mcs + k, v_c1 + 2, false);
                enc.v2(isa::Mul, v_tmp, sz, v_tmp);
                enc.fma(v_c1, v_tmp, v_tmp, isa::v(v_c1));
                enc.quad_diff(v_tmp, base + mcs + k, v_c1 + 2, true);
                enc.v2(isa::Mul, v_tmp, sz, v_tmp);
                enc.fma(v_c1 + 1, v_tmp, v_tmp, isa::v(v_c1 + 1));
            }
        }
        enc.v2(isa::Max, v_lod_f, isa::v(v_c1), v_c1 + 1);
        if (gradients) {
            // Use the shorter axis, bounded by the requested anisotropy.
            enc.v2(isa::Min, v_tmp, isa::v(v_c1), v_c1 + 1);
            enc.v2(isa::Mul, v_lod_f, kMipPtr + 3, v_lod_f);
            enc.v2(isa::Max, v_lod_f, isa::v(v_tmp), v_lod_f);
        }
        enc.v1(isa::Log, v_lod_f, isa::v(v_lod_f));
        enc.v2_imm(isa::Mul, v_lod_f, 0x3f000000u, v_lod_f); // * 0.5
        enc.v2(isa::Add, v_lod_f, kMipHdr + 2, v_lod_f); // + sampler lod_bias
        if (i.op == Op::kTxb) enc.v2(isa::Add, v_lod_f, isa::v(ops + 4), v_lod_f);
    }
    // Clamp to [min_lod, max_lod] and feed IMAGE_SAMPLE_L so mag/min filter selection matches lod <= 0.
    enc.v2(isa::Max, v_lod_f, kMipHdr + 0, v_lod_f);
    enc.v2(isa::Min, v_lod_f, kMipHdr + 1, v_lod_f);
    enc.copy(lod_slot, v_lod_f);
    // Clamp to [0, max_idx] for mip table indexing.
    enc.v1(isa::U2F, v_tmp, kMipHdr + 7);
    // Gradient addresses can extend past ops+19. Reuse the source registers
    // only after packing the address, keeping the clamped LOD above it.
    const bool repack = gradients && (i.op == Op::kTxd || i.op == Op::kTxb);
    const uint32_t v_lod0 = repack ? ops : ops + 20, v_lod1 = v_lod0 + 1;
    const uint32_t v_frac = repack ? ops + 27 : ops + 22;
    enc.v2(isa::Max, v_lod_f, isa::kZero, v_lod_f);
    enc.v2(isa::Min, v_frac, isa::v(v_tmp), v_lod_f);
    if (repack) {
        s_and_imm(kOff, kSampler, 7u << 9);
        const size_t isotropic = br_placeholder(0xbf840000u, 0);
        build_addr(false, mcs);
        patch_br(isotropic);
    }
    uint32_t lop10 = offset ? 52u : 36u, lop11 = offset ? 39u : 29u; // IMAGE_SAMPLE_L(_O)
    if (d.ref >= 0) lop10 += 8u, lop11 += 5u; // IMAGE_SAMPLE_C_L(_O)
    // Bit 5 of flags (s79) = trilinear (PipeMipFilter::kLinear == 2).
    enc.word(0xbf0d0000u | ((isa::kZero + 5u) << 8) | (kMipHdr + 3)); // S_BITCMP1_B32 s79, 5
    const size_t br_trilin = br_placeholder(0xbf850000u, 0xbfa20000u); // S_CBRANCH_SCC1 trilinear
    // Nearest mip level: round(v_frac)
    enc.v2_imm(isa::Add, v_frac, 0x3f000000u, v_frac);
    enc.v1(isa::Floor, v_frac, isa::v(v_frac));
    enc.v1(isa::F2U, v_lod0, isa::v(v_frac));
    enc.v2(isa::UMin, v_lod0, kMipHdr + 7, v_lod0);
    waterfall(v_lod0, lop10, lop11, true, dst);
    const size_t br_done_near = br_placeholder(0xbf820000u, 0xbfa00000u); // S_BRANCH done
    // Trilinear: sample floor(v_frac) and min(floor+1, max_idx), lerp by v_frac.
    patch_br(br_trilin);
    const uint32_t scratch = repack ? ops + 2 : v_tmp;
    enc.v1(isa::Floor, scratch, isa::v(v_frac));
    enc.v1(isa::F2U, v_lod0, isa::v(scratch));
    enc.v2(isa::Sub, v_frac, isa::v(v_frac), scratch);
    enc.v2(isa::IAdd, v_lod1, isa::kOne, v_lod0);
    enc.v2(isa::UMin, v_lod1, kMipHdr + 7, v_lod1);
    waterfall(v_lod0, lop10, lop11, true, dst);
    waterfall(v_lod1, lop10, lop11, true, v_c1);
    for (uint32_t c = 0; c < 4; ++c) {
        enc.v2(isa::Sub, scratch, isa::v(v_c1 + c), dst + c);
        enc.fma(dst + c, scratch, v_frac, isa::v(dst + c));
    }
    patch_br(br_done_single);
    patch_br(br_done_near);
    return enc.ok;
}

} // namespace fb::rdna
