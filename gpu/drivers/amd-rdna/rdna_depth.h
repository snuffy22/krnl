// Linear depth and stencil transfers for a native Z32F depth buffer.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "drivers/amd-rdna/rdna_draw.h"
#include "core/pipe.h"

namespace fb::rdna {

struct Device;

// Both operations complete synchronously. The linear surface is a resolved
// host pointer into the VRAM heap. The private tile offset is BAR-relative.
bool depth_convert(Device& d, const gpu::pipe::Surface& zs, uint32_t tiled_offset,
                   const DepthLayout& layout, bool store);
bool packed_blit(Device& d, const gpu::pipe::Surface& dst, const gpu::pipe::Surface& src,
                 const gpu::pipe::Blit& b, const gpu::pipe::BlitSpan& x, const gpu::pipe::BlitSpan& y);
bool depth_fill(Device& d, const gpu::pipe::Surface& zs, uint32_t value, uint32_t mask);

// The render arena's first tiles can stay resident across draws. The caller
// marks z_dirty after a depth write, resolves before linear access or reuse,
// and may discard a freed or completely overwritten depth attachment.
bool depth_resident(const Device& d, const gpu::pipe::Surface& zs);
bool depth_clear_tiles(Device& d, const gpu::pipe::Surface& zs, uint32_t bits);
bool depth_acquire(Device& d, const gpu::pipe::Surface& zs, const DepthLayout& layout);
bool stencil_resolve(Device& d);
bool depth_resolve(Device& d);
// A freed or overwritten attachment may have a live partner in a different BO.
void depth_invalidate(Device& d, uintptr_t start, uint64_t size);
void depth_discard(Device& d);
bool depth_overlaps(const Device& d, uintptr_t start, uint64_t size);
// Host access never fails: a lost writeback discards the cached tiles.
bool depth_resolve_host(Device& d, uintptr_t start, uint64_t size);

namespace depth {

enum class OpKind { kLoad, kStore, kFill };

inline void unpack24(gpu::shader::Module& m, uint32_t value, uint32_t tmp) {
    using namespace gpu::shader;
    const auto imm = [&](uint32_t n) { return msrc(m.imm_u(n, 0, 0, 0)); };
    const auto reg = [](uint32_t r) { return rdst(r, 1); };
    // For n > 0, n/(2^24-1) lies more than half an ulp and at
    // most one ulp above the exactly representable n*2^-24.
    // Use the next float to avoid reciprocal approximation.
    m.emit(Op::kUMin, reg(tmp), rsrc(value), imm(1));
    m.emit(Op::kU2F, reg(value), rsrc(value));
    m.emit(Op::kMul, reg(value), rsrc(value), imm(0x33800000)); // 2^-24
    m.emit(Op::kIAdd, reg(value), rsrc(value), rsrc(tmp));
}

inline void pack24(gpu::shader::Module& m, uint32_t value, uint32_t tmp, uint32_t col, uint32_t row) {
    using namespace gpu::shader;
    const auto imm = [&](uint32_t n) { return msrc(m.imm_u(n, 0, 0, 0)); };
    const auto reg = [](uint32_t r) { return rdst(r, 1); };
    // Round z*(2^24-1) to nearest, ties upward. Split 2^24*z
    // into an integer and a fraction before subtracting z to avoid
    // rounding the product twice. For z >= .5 the fraction is zero.
    const auto half = imm(0x3f000000);
    m.emit(Op::kMax, reg(value), rsrc(value), imm(0));
    m.emit(Op::kMin, reg(value), rsrc(value), imm(0x3f800000));
    m.emit(Op::kMul, reg(tmp), rsrc(value), imm(0x4b800000)); // 2^24
    m.emit(Op::kF2U, reg(col), rsrc(tmp));
    m.emit(Op::kFract, reg(tmp), rsrc(tmp));
    m.emit(Op::kAdd, reg(tmp), rsrc(tmp), neg(half));
    m.emit(Op::kSge, reg(tmp), rsrc(tmp), rsrc(value));
    m.emit(Op::kSgt, reg(row), rsrc(value), half);
    // True predicates are all ones, i.e. -1.
    m.emit(Op::kISub, reg(value), rsrc(col), rsrc(tmp));
    m.emit(Op::kIAdd, reg(value), rsrc(value), rsrc(row));
}

// One workgroup covers an 8x8 Morton block for conversion, a linear span
// for clears. Slots 0 and 1 are the linear and tiled surfaces, 2 and 3
// the per-axis contributions to DepthLayout::offset. They include the
// 64 KiB tile numbers, which add, and intra-tile bits, which XOR.
inline bool build(gpu::shader::Module& m, OpKind kind, bool packed, bool wide = false, bool z16 = false) {
    using namespace gpu::shader;
    const bool fill = kind == OpKind::kFill, store = kind == OpKind::kStore;
    m.stage = Stage::kCompute;
    m.local_size[0] = fill ? 64 : 8;
    m.local_size[1] = fill ? 1 : 8;
    m.cbuf(0, 1);
    m.sbuf(0, fill || store);
    if (!fill) {
        m.sbuf(1, !store);
        m.sbuf(2, false);
        m.sbuf(3, false);
    }
    const auto id = m.input(Sem::kGlobalId);
    const Src x = isrc(id, swz_rep(0)), y = isrc(id, swz_rep(1));
    const auto param = [](uint8_t c) { return csrc(0, 0, swz_rep(c)); };
    const auto imm = [&](uint32_t n) { return msrc(m.imm_u(n, 0, 0, 0)); };
    const auto reg = [](uint32_t r) { return rdst(r, 1); };
    const auto col = m.temp(), linear = m.temp(), value = m.temp(), tmp = m.temp();
    Dst dst{};
    dst.mask = 1;
    if (z16 && store) {
        // One thread packs two adjacent horizontal pixels into one aligned 32-bit store.
        const auto x0 = m.temp(), x1 = m.temp(), row = m.temp(), tiled = m.temp(), v1 = m.temp();
        m.emit(Op::kShl, reg(x0), x, imm(1));
        m.emit(Op::kULt, reg(col), rsrc(x0), param(0));
        m.emit(Op::kULt, reg(tmp), y, param(2));
        m.emit(Op::kAnd, reg(col), rsrc(col), rsrc(tmp));
        m.emit(Op::kIf, {}, rsrc(col));
        m.emit(Op::kIMul, reg(linear), y, param(1));
        m.emit(Op::kShl, reg(tmp), x, imm(2));
        m.emit(Op::kIAdd, reg(linear), rsrc(linear), rsrc(tmp));
        m.emit(Op::kShl, reg(row), y, imm(2));
        m.emit(Op::kLdG, reg(row), rsrc(row)).unit = 3;
        auto load_z16 = [&](uint32_t px, uint32_t out_reg) {
            m.emit(Op::kShl, reg(col), rsrc(px), imm(2));
            m.emit(Op::kLdG, reg(col), rsrc(col)).unit = 2;
            m.emit(Op::kXor, reg(tmp), rsrc(col), rsrc(row));
            m.emit(Op::kAnd, reg(tmp), rsrc(tmp), imm(65535));
            m.emit(Op::kAnd, reg(col), rsrc(col), imm(~65535u));
            m.emit(Op::kAnd, reg(tiled), rsrc(row), imm(~65535u));
            m.emit(Op::kIAdd, reg(tiled), rsrc(col), rsrc(tiled));
            m.emit(Op::kOr, reg(tiled), rsrc(tiled), rsrc(tmp));
            m.emit(Op::kLdG, reg(out_reg), rsrc(tiled)).unit = 1;
            m.emit(Op::kMax, reg(out_reg), rsrc(out_reg), imm(0));
            m.emit(Op::kMin, reg(out_reg), rsrc(out_reg), imm(0x3f800000));
            const auto half = imm(0x3f000000);
            m.emit(Op::kMul, reg(tmp), rsrc(out_reg), imm(0x47800000)); // 2^16 * z (exact)
            m.emit(Op::kF2U, reg(col), rsrc(tmp));
            m.emit(Op::kFract, reg(tmp), rsrc(tmp));
            m.emit(Op::kAdd, reg(tiled), rsrc(tmp), neg(half)); // f - 0.5
            m.emit(Op::kSge, reg(tiled), rsrc(tiled), rsrc(out_reg)); // -1 if f - 0.5 >= z (+1)
            m.emit(Op::kISub, reg(col), rsrc(col), rsrc(tiled));
            m.emit(Op::kAdd, reg(tiled), rsrc(out_reg), neg(half)); // z - 0.5
            m.emit(Op::kSgt, reg(tiled), rsrc(tiled), rsrc(tmp)); // -1 if z - 0.5 > f (-1)
            m.emit(Op::kIAdd, reg(out_reg), rsrc(col), rsrc(tiled));
        };
        load_z16(x0, value);
        m.emit(Op::kIAdd, reg(x1), rsrc(x0), imm(1));
        m.emit(Op::kULt, reg(col), rsrc(x1), param(0));
        m.emit(Op::kIf, {}, rsrc(col));
        load_z16(x1, v1);
        m.emit(Op::kShl, reg(v1), rsrc(v1), imm(16));
        m.emit(Op::kElse);
        m.emit(Op::kLdG, reg(v1), rsrc(linear));
        m.emit(Op::kAnd, reg(v1), rsrc(v1), imm(0xffff0000));
        m.emit(Op::kEndIf);
        m.emit(Op::kOr, reg(value), rsrc(value), rsrc(v1));
        m.emit(Op::kStG, dst, rsrc(linear), rsrc(value));
        m.emit(Op::kEndIf);
        return !m.failed();
    }
    m.emit(Op::kULt, reg(col), x, param(0));
    if (!fill) {
        m.emit(Op::kULt, reg(tmp), y, param(2));
        m.emit(Op::kAnd, reg(col), rsrc(col), rsrc(tmp));
    }
    m.emit(Op::kIf, {}, rsrc(col));
    if (z16) {
        m.emit(Op::kAnd, reg(col), x, imm(~1u));
        m.emit(Op::kShl, reg(col), rsrc(col), imm(1));
    } else {
        m.emit(Op::kShl, reg(col), x, imm(wide ? 3u : 2u));
    }
    m.emit(Op::kIMul, reg(linear), y, param(1));
    m.emit(Op::kIAdd, reg(linear), rsrc(linear), rsrc(col));
    if (fill) {
        // The CPU supplies (width, pitch, ~mask, value & mask).
        m.emit(Op::kLdG, reg(value), rsrc(linear));
        m.emit(Op::kAnd, reg(value), rsrc(value), param(2));
        m.emit(Op::kOr, reg(value), rsrc(value), param(3));
        m.emit(Op::kStG, dst, rsrc(linear), rsrc(value));
    } else {
        const auto tiled = m.temp(), row = m.temp();
        if (wide || z16) m.emit(Op::kShl, reg(col), x, imm(2));
        m.emit(Op::kShl, reg(row), y, imm(2));
        m.emit(Op::kLdG, reg(col), rsrc(col)).unit = 2;
        m.emit(Op::kLdG, reg(row), rsrc(row)).unit = 3;
        m.emit(Op::kXor, reg(tmp), rsrc(col), rsrc(row));
        m.emit(Op::kAnd, reg(tmp), rsrc(tmp), imm(65535));
        m.emit(Op::kAnd, reg(col), rsrc(col), imm(~65535u));
        m.emit(Op::kAnd, reg(row), rsrc(row), imm(~65535u));
        m.emit(Op::kIAdd, reg(tiled), rsrc(col), rsrc(row));
        m.emit(Op::kOr, reg(tiled), rsrc(tiled), rsrc(tmp));
        m.emit(Op::kLdG, reg(value), rsrc(store ? tiled : linear)).unit = store ? 1 : 0;
        if (z16) {
            m.emit(Op::kAnd, reg(tmp), x, imm(1));
            m.emit(Op::kShl, reg(tmp), rsrc(tmp), imm(4));
            m.emit(Op::kUShr, reg(value), rsrc(value), rsrc(tmp));
            m.emit(Op::kAnd, reg(value), rsrc(value), imm(0xffff));
            m.emit(Op::kU2F, reg(value), rsrc(value));
            m.emit(Op::kMul, reg(value), rsrc(value), imm(0x37800080)); // 1 / 65535
        } else if (packed && !store) {
            m.emit(Op::kAnd, reg(value), rsrc(value), imm(0xffffff));
            unpack24(m, value, tmp);
        } else if (packed) {
            pack24(m, value, tmp, col, row);
            m.emit(Op::kLdG, reg(tmp), rsrc(linear));
            m.emit(Op::kAnd, reg(tmp), rsrc(tmp), imm(0xff000000));
            m.emit(Op::kOr, reg(value), rsrc(value), rsrc(tmp));
        }
        m.emit(Op::kStG, dst, rsrc(store ? linear : tiled), rsrc(value)).unit = store ? 0 : 1;
    }
    m.emit(Op::kEndIf);
    return !m.failed();
}

} // namespace depth
} // namespace fb::rdna
