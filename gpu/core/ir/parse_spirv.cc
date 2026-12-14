// Freestanding binary SPIR-V 1.0+ decoder to GfxIr
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/ir/ir.h"

namespace gpu::core::ir {
namespace {

constexpr uint32_t kSpvMagic = 0x07230203u;

// Core SPIR-V opcodes
constexpr uint16_t kSpvOpEntryPoint             = 15u;
constexpr uint16_t kSpvOpTypeFloat              = 22u;
constexpr uint16_t kSpvOpTypeVector             = 23u;
constexpr uint16_t kSpvOpTypeImage              = 25u;
constexpr uint16_t kSpvOpTypeSampledImage       = 27u;
constexpr uint16_t kSpvOpTypePointer            = 32u;
constexpr uint16_t kSpvOpConstant               = 43u;
constexpr uint16_t kSpvOpConstantComposite      = 44u;
constexpr uint16_t kSpvOpVariable               = 59u;
constexpr uint16_t kSpvOpLoad                   = 61u;
constexpr uint16_t kSpvOpStore                  = 62u;
constexpr uint16_t kSpvOpDecorate               = 71u;
constexpr uint16_t kSpvOpImageSampleImplicitLod = 87u;
constexpr uint16_t kSpvOpFAdd                   = 129u;
constexpr uint16_t kSpvOpFSub                   = 131u;
constexpr uint16_t kSpvOpFMul                   = 133u;
constexpr uint16_t kSpvOpVectorTimesScalar      = 142u;
constexpr uint16_t kSpvOpDot                    = 148u;
constexpr uint16_t kSpvOpKill                   = 252u;

// Storage classes
constexpr uint32_t kSpvStorageUniformConstant = 0u;
constexpr uint32_t kSpvStorageInput           = 1u;
constexpr uint32_t kSpvStorageOutput          = 3u;

// Decorations
constexpr uint32_t kSpvDecBuiltIn  = 11u;
constexpr uint32_t kSpvDecLocation = 30u;
constexpr uint32_t kSpvDecBinding  = 33u;

// BuiltIns
constexpr uint32_t kSpvBuiltInPosition = 0u;

constexpr size_t kMaxSpvIds = 128;

enum class SpvIdKind : uint8_t {
    kNone = 0,
    kTypeFloat,
    kTypeVec,
    kTypeSampler,
    kTypePtr,
    kConst,
    kVarIn,
    kVarOut,
    kVarSampler,
    kValue,
    kSamplerVal,
};

struct SpvIdInfo {
    SpvIdKind kind      = SpvIdKind::kNone;
    uint8_t   vec_len   = 1u;
    uint8_t   slot      = 0u;
    uint8_t   has_loc   = 0u;
    uint8_t   is_pos    = 0u;
    uint8_t   has_bind  = 0u;
    uint8_t   binding   = 0u;
    uint8_t   location  = 0u;
    uint16_t  ir_val    = kInvalidVal;
    float     cval[4]   = {0.0f, 0.0f, 0.0f, 0.0f};
};

inline float bits_to_f32(uint32_t u) {
    union { uint32_t u; float f; } cvt{u};
    return cvt.f;
}

Semantic semantic_for_loc(ShaderStage stage, bool is_out, uint8_t loc, bool is_pos) {
    if (is_pos) return Semantic::kPosition;
    if (stage == ShaderStage::kVertex) {
        if (!is_out) return Semantic::kNone;
        if (loc == 0u) return Semantic::kColor;
        if (loc == 1u) return Semantic::kGeneric0;
        return Semantic::kGeneric1;
    } else {
        if (is_out) return Semantic::kColor;
        if (loc == 0u) return Semantic::kColor;
        if (loc == 1u) return Semantic::kGeneric0;
        return Semantic::kGeneric1;
    }
}

InterpMode interp_for_loc(ShaderStage stage, uint8_t loc) {
    if (stage != ShaderStage::kFragment) return InterpMode::kNone;
    return (loc == 0u) ? InterpMode::kColor : InterpMode::kPerspective;
}

} // namespace

bool parse_spirv(const uint32_t* words, size_t word_count, IrModule& out) {
    if (!words || word_count < 5u || words[0] != kSpvMagic) return false;
    const uint32_t bound = words[3];
    if (bound == 0u || bound > kMaxSpvIds) return false;

    out = IrModule{};
    SpvIdInfo ids[kMaxSpvIds]{};
    bool has_entry = false;

    // Pass 1: header decorations & entry point stage
    size_t pc = 5u;
    while (pc < word_count) {
        const uint32_t w0 = words[pc];
        const uint16_t wc = static_cast<uint16_t>(w0 >> 16u);
        const uint16_t op = static_cast<uint16_t>(w0 & 0xFFFFu);
        if (wc == 0u || pc + wc > word_count) return false;

        if (op == kSpvOpEntryPoint && wc >= 4u) {
            const uint32_t model = words[pc + 1u];
            if (model == 0u) {
                out.stage = ShaderStage::kVertex;
                has_entry = true;
            } else if (model == 4u) {
                out.stage = ShaderStage::kFragment;
                has_entry = true;
            } else {
                return false;
            }
        } else if (op == kSpvOpDecorate && wc >= 3u) {
            const uint32_t target = words[pc + 1u];
            const uint32_t dec    = words[pc + 2u];
            if (target < bound) {
                if (dec == kSpvDecLocation && wc >= 4u) {
                    ids[target].has_loc  = 1u;
                    ids[target].location = static_cast<uint8_t>(words[pc + 3u]);
                } else if (dec == kSpvDecBuiltIn && wc >= 4u && words[pc + 3u] == kSpvBuiltInPosition) {
                    ids[target].is_pos = 1u;
                } else if (dec == kSpvDecBinding && wc >= 4u) {
                    ids[target].has_bind = 1u;
                    ids[target].binding  = static_cast<uint8_t>(words[pc + 3u]);
                }
            }
        }
        pc += wc;
    }

    if (!has_entry) return false;

    // Pass 2: types, constants, IO variables, and instructions
    pc = 5u;
    while (pc < word_count) {
        const uint32_t w0 = words[pc];
        const uint16_t wc = static_cast<uint16_t>(w0 >> 16u);
        const uint16_t op = static_cast<uint16_t>(w0 & 0xFFFFu);

        switch (op) {
        case kSpvOpTypeFloat:
            if (wc >= 3u && words[pc + 1u] < bound) {
                ids[words[pc + 1u]].kind = SpvIdKind::kTypeFloat;
                ids[words[pc + 1u]].vec_len = 1u;
            }
            break;

        case kSpvOpTypeVector:
            if (wc >= 4u && words[pc + 1u] < bound) {
                ids[words[pc + 1u]].kind = SpvIdKind::kTypeVec;
                ids[words[pc + 1u]].vec_len = static_cast<uint8_t>(words[pc + 3u]);
            }
            break;

        case kSpvOpTypeImage:
        case kSpvOpTypeSampledImage:
            if (wc >= 3u && words[pc + 1u] < bound) {
                ids[words[pc + 1u]].kind = SpvIdKind::kTypeSampler;
            }
            break;

        case kSpvOpTypePointer:
            if (wc >= 4u && words[pc + 1u] < bound) {
                ids[words[pc + 1u]].kind = SpvIdKind::kTypePtr;
                const uint32_t elem = words[pc + 3u];
                if (elem < bound) ids[words[pc + 1u]].vec_len = ids[elem].vec_len;
            }
            break;

        case kSpvOpConstant:
            if (wc >= 4u && words[pc + 2u] < bound) {
                SpvIdInfo& dst = ids[words[pc + 2u]];
                const float v = bits_to_f32(words[pc + 3u]);
                dst.kind = SpvIdKind::kConst;
                dst.vec_len = 1u;
                dst.cval[0] = v; dst.cval[1] = v; dst.cval[2] = v; dst.cval[3] = v;
                dst.ir_val = out.emit_const(v, v, v, v);
            }
            break;

        case kSpvOpConstantComposite:
            if (wc >= 4u && words[pc + 2u] < bound) {
                SpvIdInfo& dst = ids[words[pc + 2u]];
                dst.kind = SpvIdKind::kConst;
                const uint32_t res_ty = words[pc + 1u];
                dst.vec_len = (res_ty < bound && ids[res_ty].vec_len > 0u)
                    ? ids[res_ty].vec_len : static_cast<uint8_t>(wc - 3u);
                for (uint32_t c = 0u; c < 4u; ++c) {
                    if (pc + 3u + c < pc + wc && words[pc + 3u + c] < bound) {
                        dst.cval[c] = ids[words[pc + 3u + c]].cval[0];
                    } else {
                        dst.cval[c] = (c == 3u) ? 1.0f : 0.0f;
                    }
                }
                dst.ir_val = out.emit_const(dst.cval[0], dst.cval[1], dst.cval[2], dst.cval[3]);
            }
            break;

        case kSpvOpVariable:
            if (wc >= 4u && words[pc + 2u] < bound) {
                SpvIdInfo& v = ids[words[pc + 2u]];
                const uint32_t ty = words[pc + 1u];
                if (ty < bound && ids[ty].vec_len > 0u) v.vec_len = ids[ty].vec_len;
                const uint32_t sc = words[pc + 3u];
                if (sc == kSpvStorageInput) {
                    v.kind = SpvIdKind::kVarIn;
                    const Semantic sem = semantic_for_loc(out.stage, false, v.location, v.is_pos != 0u);
                    const InterpMode interp = interp_for_loc(out.stage, v.location);
                    v.slot = out.decl_in(sem, interp);
                } else if (sc == kSpvStorageOutput) {
                    v.kind = SpvIdKind::kVarOut;
                    const Semantic sem = semantic_for_loc(out.stage, true, v.location, v.is_pos != 0u);
                    v.slot = out.decl_out(sem);
                } else if (sc == kSpvStorageUniformConstant) {
                    v.kind = SpvIdKind::kVarSampler;
                    v.slot = v.has_bind ? v.binding : 0u;
                    out.use_sampler(v.slot);
                }
            }
            break;

        case kSpvOpLoad:
            if (wc >= 4u && words[pc + 2u] < bound && words[pc + 3u] < bound) {
                SpvIdInfo& dst = ids[words[pc + 2u]];
                const SpvIdInfo& ptr = ids[words[pc + 3u]];
                const uint32_t res_ty = words[pc + 1u];
                dst.vec_len = (res_ty < bound && ids[res_ty].vec_len > 0u) ? ids[res_ty].vec_len : ptr.vec_len;
                if (ptr.kind == SpvIdKind::kVarIn) {
                    dst.kind = SpvIdKind::kValue;
                    dst.ir_val = out.emit_load_in(ptr.slot);
                } else if (ptr.kind == SpvIdKind::kVarSampler) {
                    dst.kind = SpvIdKind::kSamplerVal;
                    dst.slot = ptr.slot;
                }
            }
            break;

        case kSpvOpStore:
            if (wc >= 3u && words[pc + 1u] < bound && words[pc + 2u] < bound) {
                const SpvIdInfo& ptr = ids[words[pc + 1u]];
                const SpvIdInfo& val = ids[words[pc + 2u]];
                if (ptr.kind == SpvIdKind::kVarOut && val.ir_val != kInvalidVal) {
                    out.emit_store_out(ptr.slot, val.ir_val);
                }
            }
            break;

        case kSpvOpFAdd:
        case kSpvOpFSub:
        case kSpvOpFMul:
        case kSpvOpVectorTimesScalar:
        case kSpvOpDot:
            if (wc >= 5u && words[pc + 2u] < bound && words[pc + 3u] < bound && words[pc + 4u] < bound) {
                const uint16_t a = ids[words[pc + 3u]].ir_val;
                const uint16_t b = ids[words[pc + 4u]].ir_val;
                if (a != kInvalidVal && b != kInvalidVal) {
                    IrOp irop = IrOp::kAdd;
                    if (op == kSpvOpFSub) irop = IrOp::kSub;
                    else if (op == kSpvOpFMul || op == kSpvOpVectorTimesScalar) irop = IrOp::kMul;
                    else if (op == kSpvOpDot) {
                        const uint8_t vlen = ids[words[pc + 3u]].vec_len;
                        if (vlen == 3u) irop = IrOp::kDp3;
                        else if (vlen == 4u) irop = IrOp::kDp4;
                        else return false;
                    }
                    const uint32_t res_ty = words[pc + 1u];
                    ids[words[pc + 2u]].kind = SpvIdKind::kValue;
                    ids[words[pc + 2u]].vec_len = (res_ty < bound && ids[res_ty].vec_len > 0u) ? ids[res_ty].vec_len : 1u;
                    ids[words[pc + 2u]].ir_val = out.emit_binop(irop, a, b);
                }
            }
            break;

        case kSpvOpImageSampleImplicitLod:
            if (wc >= 5u && words[pc + 2u] < bound && words[pc + 3u] < bound && words[pc + 4u] < bound) {
                const SpvIdInfo& samp = ids[words[pc + 3u]];
                const SpvIdInfo& coord = ids[words[pc + 4u]];
                if (samp.kind == SpvIdKind::kSamplerVal && coord.ir_val != kInvalidVal) {
                    const uint32_t res_ty = words[pc + 1u];
                    ids[words[pc + 2u]].kind = SpvIdKind::kValue;
                    ids[words[pc + 2u]].vec_len = (res_ty < bound && ids[res_ty].vec_len > 0u) ? ids[res_ty].vec_len : 4u;
                    ids[words[pc + 2u]].ir_val = out.emit_tex2d(samp.slot, coord.ir_val);
                }
            }
            break;

        case kSpvOpKill: {
            const uint16_t neg = out.emit_const(-1.0f, -1.0f, -1.0f, -1.0f);
            out.emit_unop(IrOp::kKill, neg);
            break;
        }

        // Benign metadata, debug, declaration, and function-structure opcodes
        case 0u:   // OpNop
        case 2u:   // OpSourceContinued
        case 3u:   // OpSource
        case 4u:   // OpSourceExtension
        case 5u:   // OpName
        case 6u:   // OpMemberName
        case 7u:   // OpString
        case 8u:   // OpLine
        case 10u:  // OpExtension
        case 11u:  // OpExtInstImport
        case 14u:  // OpMemoryModel
        case kSpvOpEntryPoint:
        case 16u:  // OpExecutionMode
        case 17u:  // OpCapability
        case 19u:  // OpTypeVoid
        case 20u:  // OpTypeBool
        case 21u:  // OpTypeInt
        case 33u:  // OpTypeFunction
        case 54u:  // OpFunction
        case 55u:  // OpFunctionParameter
        case 56u:  // OpFunctionEnd
        case kSpvOpDecorate:
        case 72u:  // OpMemberDecorate
        case 248u: // OpLabel
        case 253u: // OpReturn
        case 254u: // OpReturnValue
        case 317u: // OpNoLine
            break;

        default:
            return false;
        }
        pc += wc;
    }

    return out.inst_count > 0u;
}

} // namespace gpu::core::ir
