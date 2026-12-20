// Lower linear storage image operations to the shared IR's raw storage buffers.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/pipe.h"

namespace gpu::shader {

// One descriptor per view. Bind exactly [offset, offset + slice * d) of the
// texture at slot[unit]. The caller must preserve aliasing or decline the draw.
struct LinearImages {
    pipe::LinearImage views[pipe::kMaxImages]{};
    uint8_t slot[pipe::kMaxImages]{};
    bool operator==(const LinearImages&) const = default;

    // Assign free buffer slots and validate the linear spans. A backend
    // with typed buffer instructions can use these views directly.
    bool plan_views(const Module& m, const pipe::Image* images, bool allow_unbound = false) {
        uint32_t used = 0;
        for (const auto& b : m.sbufs) {
            if (b.binding >= 32) return false;
            used |= 1u << b.binding;
        }
        for (const auto& im : m.images) {
            const unsigned n = im.unit;
            if (n >= pipe::kMaxImages || used == UINT32_MAX) return false;
            if (allow_unbound && !images[n].tex.mem.size) views[n] = {};
            else if (!pipe::linear_image(images[n], views[n])) return false;
            slot[n] = static_cast<uint8_t>(__builtin_ctz(~used));
            used |= 1u << slot[n];
        }
        return true;
    }

    bool plan(const Module& m, const pipe::Image* images) {
        return plan_views(m, images) && can_lower(m);
    }

    bool can_lower(const Module& m) const {
        for (const auto& im : m.images) {
            const auto& v = views[im.unit];
            if (v.fmt == abi::PipeFmt::kNone) continue;
            const auto& f = pipe::fmt_info(v.fmt);
            const bool raw = (f.kind == pipe::kFloat || f.kind == pipe::kSint || f.kind == pipe::kUint) &&
                             f.bytes == 4 * f.comps;
            const bool rgba8 = v.fmt == abi::PipeFmt::kR8G8B8A8Unorm || v.fmt == abi::PipeFmt::kR8G8B8A8Uint ||
                               v.fmt == abi::PipeFmt::kR8G8B8A8Sint;
            if ((!raw && !rgba8) || (v.pitch & 3u) || v.slice * v.d > 0xfffffff0u) return false;
        }
        return true;
    }

    bool lower(const Module& in, Module& out) const {
        if (!out.copy_header(in)) return false;
        out.images.clear();
        out.code.clear();
        for (const auto& im : in.images) out.sbuf(slot[im.unit], im.writes);
        const uint32_t addr = out.temp(), valid = out.temp(), term = out.temp(), value = out.temp();
        auto imm = [&](uint32_t n) { return msrc(out.imm_u(n, 0, 0, 0), swz_rep(0)); };
        for (const Inst& i : in.code) {
            if (i.op != Op::kLdImg && i.op != Op::kStImg && i.op != Op::kAtomImg) {
                if (!out.code.push(i)) return false;
                continue;
            }
            const auto& v = views[i.unit];
            if (v.fmt == abi::PipeFmt::kNone) {
                // Unbound images return zero and have no side effects.
                if (i.op != Op::kStImg) out.emit(Op::kMov, i.dst, imm(0));
                continue;
            }
            const auto& f = pipe::fmt_info(v.fmt);
            const uint8_t mask = static_cast<uint8_t>((1u << f.comps) - 1);
            const uint8_t binding = slot[i.unit];
            auto axis = [&](uint8_t c, uint32_t limit, uint32_t stride) {
                Src x = i.src[0];
                x.swizzle = swz_rep(swz_comp(x.swizzle, c));
                out.emit(Op::kULt, rdst(c ? term : valid, 1), x, imm(limit));
                if (c) out.emit(Op::kAnd, rdst(valid, 1), rsrc(valid), rsrc(term));
                out.emit(Op::kIMul, rdst(c ? term : addr, 1), x, imm(stride));
                if (c) out.emit(Op::kIAdd, rdst(addr, 1), rsrc(addr), rsrc(term));
            };
            axis(0, v.w, f.bytes);
            if (i.target == TexTarget::k1DArray) axis(1, v.d, v.slice);
            else if (!is_1d(i.target)) {
                axis(1, v.h, v.pitch);
                if (i.target != TexTarget::k2D) axis(2, v.d, v.slice);
            }
            // Check coordinates separately, before an invalid one can wrap
            // to another row. The sentinel leaves room for all four lanes.
            out.emit(Op::kSel, rdst(addr, 1), rsrc(valid), rsrc(addr), imm(0xfffffff0u));
            if (f.comps == 4 && f.bytes == 4) {
                const auto shifts = msrc(out.imm_u(0, 8, 16, 24));
                if (i.op == Op::kStImg) {
                    if (f.kind == pipe::kUnorm) {
                        // Round clamp(x) * 255 to nearest, ties upward, like sw::unorm.
                        // The 24-bit significand times 255 fits exactly in a uint.
                        // 2^-9 still rounds to zero and bounds the first shift to 31.
                        out.emit(Op::kMax, rdst(value), i.src[1], imm(0x3b000000));
                        out.emit(Op::kMin, rdst(value), rsrc(value), imm(0x3f800000));
                        out.emit(Op::kUShr, rdst(term), rsrc(value), imm(23));
                        out.emit(Op::kISub, rdst(term), imm(149), rsrc(term));
                        out.emit(Op::kAnd, rdst(value), rsrc(value), imm(0x7fffff));
                        out.emit(Op::kOr, rdst(value), rsrc(value), imm(0x800000));
                        out.emit(Op::kIMul, rdst(value), rsrc(value), imm(255));
                        out.emit(Op::kUShr, rdst(value), rsrc(value), rsrc(term));
                        out.emit(Op::kIAdd, rdst(value), rsrc(value), imm(1));
                        out.emit(Op::kUShr, rdst(value), rsrc(value), imm(1));
                    } else {
                        out.emit(Op::kAnd, rdst(value), i.src[1], imm(255));
                    }
                    out.emit(Op::kShl, rdst(value), rsrc(value), shifts);
                    for (unsigned c = 1; c < 4; ++c)
                        out.emit(Op::kOr, rdst(value, 1), rsrc(value), rsrc(value, swz_rep(c)));
                    Dst dst{};
                    dst.mask = 1;
                    out.emit(Op::kStG, dst, rsrc(addr), rsrc(value)).unit = binding;
                } else if (i.op == Op::kLdImg) {
                    out.emit(Op::kLdG, rdst(value, 1), rsrc(addr)).unit = binding;
                    out.emit(Op::kUShr, rdst(value), rsrc(value, swz_rep(0)), shifts);
                    if (f.kind == pipe::kSint) {
                        out.emit(Op::kShl, rdst(value), rsrc(value), imm(24));
                        out.emit(Op::kIShr, rdst(value), rsrc(value), imm(24));
                    } else {
                        out.emit(Op::kAnd, rdst(value), rsrc(value), imm(255));
                        if (f.kind == pipe::kUnorm) {
                            out.emit(Op::kU2F, rdst(value), rsrc(value));
                            out.emit(Op::kDiv, rdst(value), rsrc(value), imm(0x437f0000)); // 255.0
                        }
                    }
                    out.emit(Op::kMov, i.dst, rsrc(value));
                } else return false;
            } else if (i.op == Op::kStImg) {
                Dst dst{};
                dst.mask = mask;
                out.emit(Op::kStG, dst, rsrc(addr), i.src[1]).unit = binding;
            } else if (i.op == Op::kAtomImg) {
                if (f.comps != 1 || (f.kind == pipe::kFloat && i.atom != AtomOp::kXchg)) return false;
                auto& a = out.emit(Op::kAtomG, i.dst, rsrc(addr), i.src[1], i.src[2]);
                a.unit = binding, a.atom = i.atom;
            } else {
                if (mask != kMaskAll) {
                    const uint32_t one = f.kind == pipe::kFloat ? 0x3f800000u : 1u;
                    out.emit(Op::kMov, rdst(value), msrc(out.imm_u(0, 0, 0, one)));
                }
                out.emit(Op::kLdG, rdst(value, mask), rsrc(addr)).unit = binding;
                out.emit(Op::kMov, i.dst, rsrc(value));
            }
            if (out.failed() || out.code.size() > kMaxCode) return false;
        }
        return !out.failed();
    }
};
} // namespace gpu::shader
