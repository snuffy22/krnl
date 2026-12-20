// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "drivers/amd-rdna/rdna_cg.h"

namespace fb::rdna {

// Lower division, roots and conversions to the native GFX10.3 FP64 subset
// before assigning VGPRs. The lowered temporaries share registers by lifetime.
inline bool lower_fp64(Isa isa, const gpu::shader::Module*& ir, gpu::shader::Module& lowered) {
    namespace S = gpu::shader;
    using S::Op;
    constexpr auto native = S::double_bit(Op::kDAdd) | S::double_bit(Op::kDMul) | S::double_bit(Op::kDMad) |
                            S::double_bit(Op::kDFma) | S::double_bit(Op::kF2D) | S::double_bit(Op::kD2F) |
                            S::double_bit(Op::kDLt) | S::double_bit(Op::kDGe) | S::double_bit(Op::kDEq) | S::double_bit(Op::kDNe);
    if (isa != Isa::kGfx103 || !(S::double_ops(*ir) & ~native)) return true;
    if (!S::lower_doubles(*ir, native, lowered) || !S::compact_temps(lowered)) return false;
    ir = &lowered;
    return true;
}

} // namespace fb::rdna
