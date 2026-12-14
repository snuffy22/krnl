// AMD Radeon R600 / R700 (HD 2000 / 3000 / 4000 TeraScale 1) 2D/3D GPU & AVIVO KMS driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/drm.h"
#include "drivers/common/gpu_util.h"
#include "drivers/common/pm4.h"
#include "drivers/fb_drv.h"

// Native AMD R600 / R700 (R600, RV610, RV630, RV670, RV620, RV635, RS780, RS880,
// RV770, RV730, RV710, RV740) driver:
// - AVIVO Display / KMS (D1CRTC / D1GRPH / D1CUR / P1PLL) + 64x64 ARGB8888 HW Cursor
// - CP PM4 Ring Buffer (32 KiB) + DMA WB/EOP Fence + SURFACE_SYNC + GRBM_SOFT_RESET
// - R600 / R700 VLIW5 Shader ISA Encoder (CF, ALU, VTX, TEX) + TGSI Fragment Compiler
// - 2D Acceleration via 3D-blitter quads (fill, blit, 1bpp mono blit, Z16/Z24S8 clears)
// - Full 3D Pipeline (CB, DB, PA/SC, SPI, SQ, Texture/Sampler constants, dirty-state cache)
//
// BAR0 (pinfo.mmio_va)  = linear VRAM aperture (up to 32 MiB mapped).
// BAR2 (pinfo.mmio2_va) = 64 KiB MMIO register aperture (0x0000..0xFFFF).

namespace fb {
namespace {

// --- Chipset Family ---
enum class R600Gen : uint8_t {
    kR600 = 0, // R600, RV610, RV630, RV670, RV620, RV635, RS780, RS880
    kR700 = 1, // RV770, RV730, RV710, RV740
};

// --- MMIO Register Offsets (BAR2) ---
// Memory Controller & Reset
constexpr uintptr_t kRegVgaRenderControl     = 0x0300;
constexpr uintptr_t kRegD1VgaControl         = 0x0330;
constexpr uintptr_t kRegP1PllCntl            = 0x0400;
constexpr uintptr_t kRegP1PllFbDiv           = 0x0418;
constexpr uintptr_t kRegP1PllRefDiv          = 0x041C;
constexpr uintptr_t kRegP1PllPostDiv         = 0x0420;
constexpr uintptr_t kRegR700McVmFbLocation   = 0x2024;
constexpr uintptr_t kRegR600McVmFbLocation   = 0x2180;

// AVIVO D1CRTC / D1GRPH / D1CUR Display Engine
constexpr uintptr_t kRegD1CrtcHTotal         = 0x6000;
constexpr uintptr_t kRegD1CrtcHBlankStartEnd = 0x6004;
constexpr uintptr_t kRegD1CrtcHSyncA         = 0x6008;
constexpr uintptr_t kRegD1CrtcHSyncACntl     = 0x600C;
constexpr uintptr_t kRegD1CrtcVTotal         = 0x6020;
constexpr uintptr_t kRegD1CrtcVBlankStartEnd = 0x6024;
constexpr uintptr_t kRegD1CrtcVSyncA         = 0x6028;
constexpr uintptr_t kRegD1CrtcVSyncACntl     = 0x602C;
constexpr uintptr_t kRegD1CrtcControl        = 0x6080;
constexpr uintptr_t kRegD1CrtcBlankControl   = 0x6084;
constexpr uintptr_t kRegD1CrtcInterlaceCntl  = 0x6088;
constexpr uintptr_t kRegD1CrtcUpdateLock     = 0x60E0;

constexpr uintptr_t kRegD1GrphEnable         = 0x6100;
constexpr uintptr_t kRegD1GrphControl        = 0x6104;
constexpr uintptr_t kRegD1GrphPrimaryAddr    = 0x6110;
constexpr uintptr_t kRegD1GrphSecondaryAddr  = 0x6118;
constexpr uintptr_t kRegD1GrphPitch          = 0x6120;
constexpr uintptr_t kRegD1GrphSurfOffX       = 0x6124;
constexpr uintptr_t kRegD1GrphSurfOffY       = 0x6128;
constexpr uintptr_t kRegD1GrphXStart         = 0x612C;
constexpr uintptr_t kRegD1GrphYStart         = 0x6130;
constexpr uintptr_t kRegD1GrphXEnd           = 0x6134;
constexpr uintptr_t kRegD1GrphYEnd           = 0x6138;
constexpr uintptr_t kRegD1GrphUpdate         = 0x6144;
constexpr uintptr_t kRegD1GrphFlipControl    = 0x6148;

constexpr uintptr_t kRegD1CurControl         = 0x6400;
constexpr uintptr_t kRegD1CurSurfaceAddr     = 0x6408;
constexpr uintptr_t kRegD1CurSize            = 0x6410;
constexpr uintptr_t kRegD1CurPosition        = 0x6414;
constexpr uintptr_t kRegD1CurHotSpot         = 0x6418;
constexpr uintptr_t kRegD1CurUpdate          = 0x6424;

constexpr uintptr_t kRegD1ModeDesktopSize    = 0x6530;
constexpr uintptr_t kRegD1ModeViewportStart  = 0x6580;
constexpr uintptr_t kRegD1ModeViewportSize   = 0x6584;

// GRBM & Command Processor (CP)
constexpr uintptr_t kRegGrbmStatus           = 0x8010;
constexpr uintptr_t kRegGrbmSoftReset        = 0x8020;
constexpr uintptr_t kRegCpMeCntl             = 0x86D8;
constexpr uintptr_t kRegCpQueueThresholds    = 0x8760;
constexpr uintptr_t kRegCpRbBase             = 0xC100;
constexpr uintptr_t kRegCpRbCntl             = 0xC104;
constexpr uintptr_t kRegCpRbRptrWr           = 0xC108;
constexpr uintptr_t kRegCpRbRptrAddr         = 0xC10C;
constexpr uintptr_t kRegCpRbRptrAddrHi       = 0xC110;
constexpr uintptr_t kRegCpRbRptr             = 0xC114;
constexpr uintptr_t kRegCpRbWptr             = 0xC118;
constexpr uintptr_t kRegCpIntCntl            = 0xC124;
constexpr uintptr_t kRegCpIntStatus          = 0xC128;

// Config Registers (SET_CONFIG_REG base 0x08000)
constexpr uint32_t kCfgVgtPrimitiveType      = 0x08958u;
constexpr uint32_t kCfgSqConfig              = 0x08C00u;
constexpr uint32_t kCfgSqGprResMgmt1         = 0x08C04u;
constexpr uint32_t kCfgSqGprResMgmt2         = 0x08C08u;
constexpr uint32_t kCfgSqThreadResMgmt       = 0x08C0Cu;
constexpr uint32_t kCfgSqStackResMgmt1       = 0x08C10u;
constexpr uint32_t kCfgSqStackResMgmt2       = 0x08C14u;
constexpr uint32_t kCfgSpiConfigCntl         = 0x09100u;

// Context Registers (SET_CONTEXT_REG base 0x28000)
constexpr uint32_t kCtxDbDepthSize           = 0x28000u;
constexpr uint32_t kCtxDbDepthView           = 0x28004u;
constexpr uint32_t kCtxDbDepthBase           = 0x2800Cu;
constexpr uint32_t kCtxDbDepthInfo           = 0x28010u;
constexpr uint32_t kCtxDbStencilClear        = 0x28028u;
constexpr uint32_t kCtxDbDepthClear          = 0x2802Cu;
constexpr uint32_t kCtxPaScScreenScissorTl   = 0x28030u;
constexpr uint32_t kCtxPaScScreenScissorBr   = 0x28034u;
constexpr uint32_t kCtxCbColor0Base          = 0x28040u;
constexpr uint32_t kCtxCbColor0Size          = 0x28060u;
constexpr uint32_t kCtxCbColor0View          = 0x28080u;
constexpr uint32_t kCtxCbColor0Info          = 0x280A0u;
constexpr uint32_t kCtxCbColor0Tile          = 0x280C0u;
constexpr uint32_t kCtxCbColor0Frag          = 0x280E0u;
constexpr uint32_t kCtxCbColor0Mask          = 0x28100u;
constexpr uint32_t kCtxPaScWindowOffset      = 0x28200u;
constexpr uint32_t kCtxPaScWindowScissorTl   = 0x28204u;
constexpr uint32_t kCtxPaScWindowScissorBr   = 0x28208u;
constexpr uint32_t kCtxCbTargetMask          = 0x28238u;
constexpr uint32_t kCtxCbShaderMask          = 0x2823Cu;
constexpr uint32_t kCtxPaScGenericScissorTl  = 0x28240u;
constexpr uint32_t kCtxPaScGenericScissorBr  = 0x28244u;
constexpr uint32_t kCtxPaScVportScissor0Tl   = 0x28250u;
constexpr uint32_t kCtxPaScVportScissor0Br   = 0x28254u;
constexpr uint32_t kCtxPaScVportZmin0        = 0x282D0u;
constexpr uint32_t kCtxPaScVportZmax0        = 0x282D4u;
constexpr uint32_t kCtxSxAlphaTestControl    = 0x28410u;
constexpr uint32_t kCtxDbStencilRefMask      = 0x28430u;
constexpr uint32_t kCtxDbStencilRefMaskBf    = 0x28434u;
constexpr uint32_t kCtxSxAlphaRef            = 0x28438u;
constexpr uint32_t kCtxPaClVportXscale0      = 0x2843Cu;
constexpr uint32_t kCtxPaClVportXoffset0     = 0x28440u;
constexpr uint32_t kCtxPaClVportYscale0      = 0x28444u;
constexpr uint32_t kCtxPaClVportYoffset0     = 0x28448u;
constexpr uint32_t kCtxPaClVportZscale0      = 0x2844Cu;
constexpr uint32_t kCtxPaClVportZoffset0     = 0x28450u;
constexpr uint32_t kCtxSpiVsOutId0           = 0x28614u;
constexpr uint32_t kCtxSpiPsInputCntl0       = 0x28644u;
constexpr uint32_t kCtxSpiVsOutConfig        = 0x286C4u;
constexpr uint32_t kCtxSpiPsInControl0       = 0x286CCu;
constexpr uint32_t kCtxSpiPsInControl1       = 0x286D0u;
constexpr uint32_t kCtxSpiInputZ             = 0x286D8u;
constexpr uint32_t kCtxCbBlend0Control       = 0x28780u;
constexpr uint32_t kCtxDbDepthControl        = 0x28800u;
constexpr uint32_t kCtxCbColorControl        = 0x28808u;
constexpr uint32_t kCtxPaClClipCntl          = 0x28810u;
constexpr uint32_t kCtxPaSuScModeCntl        = 0x28814u;
constexpr uint32_t kCtxPaClVteCntl           = 0x28818u;
constexpr uint32_t kCtxSqPgmStartPs          = 0x28840u;
constexpr uint32_t kCtxSqPgmResourcesPs      = 0x28850u;
constexpr uint32_t kCtxSqPgmExportsPs        = 0x28854u;
constexpr uint32_t kCtxSqPgmStartVs          = 0x28858u;
constexpr uint32_t kCtxSqPgmResourcesVs      = 0x28868u;
constexpr uint32_t kCtxSqPgmStartFs          = 0x28894u;
constexpr uint32_t kCtxVgtMaxVtxIndx         = 0x28400u;
constexpr uint32_t kCtxVgtMinVtxIndx         = 0x28404u;
constexpr uint32_t kCtxPaSuVtxCntl           = 0x28C08u;

// ALU Constant Registers (PS constants start at 0x30000)
constexpr uint32_t kAluConstPs0              = 0x30000u;

// SURFACE_SYNC coherency bits
constexpr uint32_t kCoherTcActionEna         = 1u << 23;
constexpr uint32_t kCoherVcActionEna         = 1u << 24;
constexpr uint32_t kCoherCbActionEna         = 1u << 25;
constexpr uint32_t kCoherDbActionEna         = 1u << 26;
constexpr uint32_t kCoherShActionEna         = 1u << 27;
constexpr uint32_t kCoherCb0DestBaseEna      = 1u << 6;
constexpr uint32_t kCoherDbDestBaseEna       = 1u << 14;
constexpr uint32_t kCoherAll                 = kCoherTcActionEna | kCoherVcActionEna |
                                               kCoherCbActionEna | kCoherDbActionEna |
                                               kCoherShActionEna | kCoherCb0DestBaseEna |
                                               kCoherDbDestBaseEna;

// GRBM_SOFT_RESET bits
constexpr uint32_t kSoftResetAll             = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) |
                                               (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) |
                                               (1u << 8) | (1u << 9) | (1u << 11) | (1u << 12);

// CP_INT_CNTL / STATUS
constexpr uint32_t kCpIntTimeStamp           = 1u << 26;

// EOP Event Types
constexpr uint32_t kEventCacheFlushAndInv    = 22u;
constexpr uint32_t kEventIdxEop              = 5u;

// VGT Primitive Types
constexpr uint32_t kVgtPrimTriList           = 4u;
constexpr uint32_t kVgtPrimRectList          = 17u;

// R600 Surface / Texture Data Formats
constexpr uint32_t kFmt8_8_8_8               = 26u; // ARGB8888 / BGRA8888
constexpr uint32_t kFmt5_6_5                 = 8u;  // RGB565
constexpr uint32_t kFmt4_4_4_4               = 10u; // ARGB4444
constexpr uint32_t kFmt1_5_5_5               = 9u;  // ARGB1555
constexpr uint32_t kFmt32_32_Float           = 29u; // RG32F
constexpr uint32_t kFmt32_32_32_32_Float     = 34u; // RGBA32F
constexpr uint32_t kDepthFmt16               = 1u;  // DEPTH_16
constexpr uint32_t kDepthFmt8_24             = 3u;  // DEPTH_8_24 (24-bit Z + 8-bit S)

// R600 Compare Functions (0=NEVER, 1=LESS, 2=EQUAL, 3=LEQUAL, 4=GREATER, 5=NOTEQUAL, 6=GEQUAL, 7=ALWAYS)
constexpr uint32_t kR600CmpNever             = 0u;
constexpr uint32_t kR600CmpLess              = 1u;
constexpr uint32_t kR600CmpEqual             = 2u;
constexpr uint32_t kR600CmpLEqual            = 3u;
constexpr uint32_t kR600CmpGreater           = 4u;
constexpr uint32_t kR600CmpNotEqual          = 5u;
constexpr uint32_t kR600CmpGEqual            = 6u;
constexpr uint32_t kR600CmpAlways            = 7u;

// R600 Blend Factors
constexpr uint32_t kR600BlendZero            = 0u;
constexpr uint32_t kR600BlendOne             = 1u;
constexpr uint32_t kR600BlendSrcColor        = 2u;
constexpr uint32_t kR600BlendOneMinusSrcCol  = 3u;
constexpr uint32_t kR600BlendSrcAlpha        = 4u;
constexpr uint32_t kR600BlendOneMinusSrcA    = 5u;
constexpr uint32_t kR600BlendDstAlpha        = 6u;
constexpr uint32_t kR600BlendOneMinusDstA    = 7u;
constexpr uint32_t kR600BlendDstColor        = 8u;
constexpr uint32_t kR600BlendOneMinusDstCol  = 9u;

// R600 Stencil Ops
constexpr uint32_t kR600StencilKeep          = 0u;
constexpr uint32_t kR600StencilZero          = 1u;
constexpr uint32_t kR600StencilReplace       = 2u;
constexpr uint32_t kR600StencilIncrClamp     = 3u;
constexpr uint32_t kR600StencilDecrClamp     = 4u;
constexpr uint32_t kR600StencilInvert        = 5u;
constexpr uint32_t kR600StencilIncrWrap      = 6u;
constexpr uint32_t kR600StencilDecrWrap      = 7u;

// --- VRAM Reserved Tail Layout (top 512 KiB of mapped VRAM) ---
// [tail + 0x00000 .. +0x20000): 128 KiB Dynamic Vertex Buffer Pool
// [tail + 0x20000 .. +0x40000): 128 KiB VLIW5 Shader Pool (256-byte aligned)
// [tail + 0x40000 .. +0x60000): 128 KiB Mono 1bpp Scratch Texture Buffer
// [tail + 0x60000 .. +0x68000):  32 KiB CP PM4 Ring Buffer (8192 dwords)
// [tail + 0x68000 .. +0x6C000):  16 KiB 64x64 ARGB8888 HW Cursor Surface
// [tail + 0x6C000 .. +0x70000):  16 KiB Fallback WB/Fence Scratch Page
constexpr uint32_t kTailReserveBytes = 512u * 1024u;
constexpr uint32_t kVbPoolOffRel     = 0x00000u;
constexpr uint32_t kVbPoolBytes      = 128u * 1024u;
constexpr uint32_t kShaderPoolOffRel = 0x20000u;
constexpr uint32_t kMonoScratchRel   = 0x40000u;
constexpr uint32_t kMonoScratchBytes = 128u * 1024u;
constexpr uint32_t kRingOffRel       = 0x60000u;
constexpr uint32_t kRingBytes        = 32u * 1024u;
constexpr uint32_t kRingDwords       = kRingBytes >> 2;
constexpr uint32_t kRingMaskDw       = kRingDwords - 1u;
constexpr uint32_t kCursorOffRel     = 0x68000u;
constexpr uint32_t kWbFallbackRel    = 0x6C000u;

// Shader Pool Internal Offsets (all 256-byte aligned for SQ_PGM_START_*)
constexpr uint32_t kShFsGouraud      = 0x0000u;
constexpr uint32_t kShFsTex1         = 0x0200u;
constexpr uint32_t kShFsTex2         = 0x0400u;
constexpr uint32_t kShVsPass         = 0x0600u;
constexpr uint32_t kShPsSolid        = 0x0800u;
constexpr uint32_t kShPsBlit2d       = 0x0A00u;
constexpr uint32_t kShPsDyn3d        = 0x0C00u; // 2 KiB dynamic 3D PS
constexpr uint32_t kShPsTgsiBase     = 0x2000u; // 16 x 2 KiB compiled TGSI PS
constexpr uint32_t kShPsTgsiStride   = 0x0800u;
constexpr size_t   kMaxR600Shaders   = 16u;

// DMA allocation for CP writeback & EOP fence (16 KiB contiguous < 4 GiB)
constexpr uint32_t kDmaWbBytes       = 16384u;
constexpr uint32_t kWbRptrIdx        = 0u;
constexpr uint32_t kWbFenceIdx       = 16u;

uintptr_t r600_dma_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000280000ULL;
#elif defined(__i386__)
    return 0x200C0000U;
#else
    return 0x10280000U;
#endif
}

struct R600Dev {
    FbDev        base{};
    uintptr_t    mmio = 0;
    abi::IoRing* ring = nullptr;
    R600Gen      gen = R600Gen::kR600;
    uint16_t     device_id = 0;
    uint8_t      irq = 0;
    bool         irq_claimed = false;
    bool         cp_ucode_loaded = false;

    // GPU MC VRAM base address
    uint64_t     vram_mc_base = 0;

    // Reserved VRAM tail offsets & CPU VAs
    uint32_t     vb_vram_off = 0;
    uintptr_t    vb_va = 0;
    uint32_t     vb_write_off = 0;
    uint32_t     shader_vram_off = 0;
    uintptr_t    shader_va = 0;
    uint32_t     mono_vram_off = 0;
    uintptr_t    mono_va = 0;
    uint32_t     ring_vram_off = 0;
    uintptr_t    ring_va = 0;
    uint32_t     cursor_vram_off = 0;
    uintptr_t    cursor_va = 0;

    // CP Writeback & Fence buffer (DMA or fallback VRAM)
    uintptr_t    wb_va = 0;
    uint64_t     wb_mc = 0;

    // CP Ring state
    uint32_t     ring_wptr = 0; // dword index
    uint32_t     fence_seq = 0;
    uint32_t     reset_count = 0;
    bool         ring_ready = false;
    bool         shaders_inited = false;
    bool         pipeline_inited = false;

    // Cursor state
    int32_t      cur_x = 0;
    int32_t      cur_y = 0;
    uint32_t     cur_hot_x = 0;
    uint32_t     cur_hot_y = 0;
    bool         cur_visible = false;

    // 3D pipeline state
    uint32_t     state_flags = 0;
    uint32_t     sc_x = 0, sc_y = 0, sc_w = 0, sc_h = 0;
    uint32_t     alpha_func = 4u; // GL_GREATER
    uint8_t      alpha_ref = 128u;
    bool         fog_enabled = false;
    uint32_t     fog_rgb = 0;
    uint32_t     stencil_func = 7u; // GL_ALWAYS
    uint8_t      stencil_ref = 0, stencil_mask = 0xFFu, stencil_writemask = 0xFFu;
    uint32_t     stencil_sfail = 0, stencil_zfail = 0, stencil_zpass = 0;
    bool         z24s8 = false;
    uint8_t      tex_fmt[2] = {0, 0};
    uint8_t      tex_mips[2] = {1, 1};
    uint32_t     tex_mip_off[2][4] = {{0, 0, 0, 0}, {0, 0, 0, 0}};

    // Dirty-state cache
    bool         state_dirty = true;
    uint32_t     last_ps_key = 0xFFFFFFFFu;
    uint32_t     last_dst_off = 0xFFFFFFFFu;
    uint32_t     last_z_off = 0xFFFFFFFFu;
    uint32_t     last_pitch = 0xFFFFFFFFu;
    uint32_t     last_tex_count = 0xFFFFFFFFu;
    uint32_t     last_tex0_off = 0xFFFFFFFFu;
    uint32_t     last_tex1_off = 0xFFFFFFFFu;
    uint32_t     last_fog_rgb = 0xFFFFFFFFu;

    // Custom TGSI fragment shaders
    uint32_t     shader_ids[kMaxR600Shaders]{};
    bool         shader_valid[kMaxR600Shaders]{};
    uint32_t     bound_fs_id = 0u;
};

R600Dev g_r600{};

inline uint32_t r32(const R600Dev* d, uintptr_t reg) { return mmio_r32(d->mmio, reg); }
inline void     w32(const R600Dev* d, uintptr_t reg, uint32_t v) { mmio_w32(d->mmio, reg, v); }

// --- R600 / R700 VLIW5 Shader ISA Encoder ---
// Control Flow (CF) opcodes (bits 29:23 of CF_WORD1)
constexpr uint32_t kCfOpTex         = 0x01u;
constexpr uint32_t kCfOpVtx         = 0x02u;
constexpr uint32_t kCfOpAlu         = 0x08u;
constexpr uint32_t kCfOpCallFs      = 0x13u;
constexpr uint32_t kCfOpRet         = 0x15u;
constexpr uint32_t kCfOpExport      = 0x27u;
constexpr uint32_t kCfOpExportDone  = 0x28u;

// CF Export types
constexpr uint32_t kExportPixel     = 0u;
constexpr uint32_t kExportPos       = 1u;
constexpr uint32_t kExportParam     = 2u;

// ALU OP2 opcodes (bits 17:7 of ALU_WORD1_OP2)
constexpr uint32_t kAluOp2Add       = 0x00u;
constexpr uint32_t kAluOp2Mul       = 0x01u;
constexpr uint32_t kAluOp2Max       = 0x03u;
constexpr uint32_t kAluOp2Min       = 0x04u;
constexpr uint32_t kAluOp2KillGt    = 0x16u;
constexpr uint32_t kAluOp2Mov       = 0x19u;
constexpr uint32_t kAluOp2Dot4      = 0x50u;
constexpr uint32_t kAluOp2Rcp       = 0x60u;
constexpr uint32_t kAluOp2Rsq       = 0x66u;

// ALU OP3 opcodes (bits 17:13 of ALU_WORD1_OP3)
constexpr uint32_t kAluOp3MulAdd    = 0x10u;

// ALU special source selectors
constexpr uint32_t kAluSrcConstBase = 0x100u; // C0..C255
constexpr uint32_t kAluSrcZero      = 0xF8u;

struct R600Qword {
    uint32_t w0;
    uint32_t w1;
};

inline R600Qword cf_call_fs() {
    return {0u, (kCfOpCallFs << 23) | (1u << 31)};
}

inline R600Qword cf_ret() {
    return {0u, (kCfOpRet << 23) | (1u << 31)};
}

inline R600Qword cf_alu(uint32_t addr_qw, uint32_t count_qw) {
    // CF_ALU_WORD0: ADDR[21:0], CF_ALU_WORD1: COUNT[24:18] (count-1), CF_INST[29:26]=8, BARRIER=31
    const uint32_t cnt = (count_qw > 0u) ? (count_qw - 1u) : 0u;
    return {addr_qw & 0x3FFFFFu, ((cnt & 0x7Fu) << 18) | (kCfOpAlu << 26) | (1u << 31)};
}

inline R600Qword cf_vtx(uint32_t addr_qw, uint32_t count_fetch) {
    const uint32_t cnt = (count_fetch > 0u) ? (count_fetch - 1u) : 0u;
    return {addr_qw & 0xFFFFFFFFu, ((cnt & 0x7u) << 10) | (kCfOpVtx << 23) | (1u << 31)};
}

inline R600Qword cf_tex(uint32_t addr_qw, uint32_t count_tex) {
    const uint32_t cnt = (count_tex > 0u) ? (count_tex - 1u) : 0u;
    return {addr_qw & 0xFFFFFFFFu, ((cnt & 0x7u) << 10) | (kCfOpTex << 23) | (1u << 31)};
}

inline R600Qword cf_export(uint32_t type, uint32_t array_base, uint32_t rw_gpr,
                           bool done, bool eop) {
    const uint32_t op = done ? kCfOpExportDone : kCfOpExport;
    const uint32_t w0 = (array_base & 0x1FFFu) | ((type & 3u) << 13) | ((rw_gpr & 0x7Fu) << 15);
    // Swizzle XYZW = 0,1,2,3 in bits 0..11
    const uint32_t swiz = (0u << 0) | (1u << 3) | (2u << 6) | (3u << 9);
    const uint32_t w1 = swiz | (eop ? (1u << 21) : 0u) | (op << 23) | (1u << 31);
    return {w0, w1};
}

inline R600Qword alu_op2(uint32_t op, uint32_t dst_gpr, uint32_t dst_chan,
                         uint32_t src0_sel, uint32_t src0_chan, bool src0_neg,
                         uint32_t src1_sel, uint32_t src1_chan, bool src1_neg,
                         bool write_mask, bool clamp, bool last) {
    const uint32_t w0 = (src0_sel & 0x1FFu) |
                        ((src0_chan & 3u) << 10) |
                        (src0_neg ? (1u << 12) : 0u) |
                        ((src1_sel & 0x1FFu) << 13) |
                        ((src1_chan & 3u) << 23) |
                        (src1_neg ? (1u << 25) : 0u) |
                        (last ? (1u << 31) : 0u);
    const uint32_t w1 = (write_mask ? (1u << 4) : 0u) |
                        ((op & 0x7FFu) << 7) |
                        ((dst_gpr & 0x7Fu) << 21) |
                        ((dst_chan & 3u) << 29) |
                        (clamp ? (1u << 31) : 0u);
    return {w0, w1};
}

inline R600Qword alu_op3(uint32_t op, uint32_t dst_gpr, uint32_t dst_chan,
                         uint32_t src0_sel, uint32_t src0_chan, bool src0_neg,
                         uint32_t src1_sel, uint32_t src1_chan, bool src1_neg,
                         uint32_t src2_sel, uint32_t src2_chan, bool src2_neg,
                         bool clamp, bool last) {
    const uint32_t w0 = (src0_sel & 0x1FFu) |
                        ((src0_chan & 3u) << 10) |
                        (src0_neg ? (1u << 12) : 0u) |
                        ((src1_sel & 0x1FFu) << 13) |
                        ((src1_chan & 3u) << 23) |
                        (src1_neg ? (1u << 25) : 0u) |
                        (last ? (1u << 31) : 0u);
    const uint32_t w1 = (src2_sel & 0x1FFu) |
                        ((src2_chan & 3u) << 10) |
                        (src2_neg ? (1u << 12) : 0u) |
                        ((op & 0x1Fu) << 13) |
                        ((dst_gpr & 0x7Fu) << 21) |
                        ((dst_chan & 3u) << 29) |
                        (clamp ? (1u << 31) : 0u);
    return {w0, w1};
}

// Assemble a structured R600/R700 VLIW5 program with CF header + ALU/VTX/TEX clauses.
struct R600ShaderProg {
    static constexpr uint32_t kMaxCf = 32u;
    static constexpr uint32_t kMaxClauseQw = 192u;

    R600Qword cf[kMaxCf]{};
    uint32_t  cf_count = 0u;
    // Track which CF entries reference clause offsets so we can patch ADDR after CF section size is known
    uint8_t   cf_patch_kind[kMaxCf]{}; // 0=none, 1=alu, 2=vtx/tex
    uint32_t  cf_rel_qw[kMaxCf]{};

    R600Qword clauses[kMaxClauseQw]{};
    uint32_t  clause_qw = 0u;

    void emit_cf(R600Qword q) {
        if (cf_count < kMaxCf) {
            cf_patch_kind[cf_count] = 0u;
            cf[cf_count++] = q;
        }
    }

    uint32_t begin_alu() { return clause_qw; }

    void emit_alu(R600Qword q) {
        if (clause_qw < kMaxClauseQw) clauses[clause_qw++] = q;
    }

    void end_alu(uint32_t start_qw) {
        if (clause_qw > start_qw && cf_count < kMaxCf) {
            cf_patch_kind[cf_count] = 1u;
            cf_rel_qw[cf_count] = start_qw;
            cf[cf_count++] = cf_alu(0u, clause_qw - start_qw);
        }
    }

    void emit_vtx_fetch(uint32_t buf_id, uint32_t src_gpr, uint32_t dst_gpr,
                        uint32_t offset_bytes, uint32_t data_fmt,
                        uint32_t sel_x, uint32_t sel_y, uint32_t sel_z, uint32_t sel_w) {
        // VTX fetch is 128-bit (2 qwords), must be 16-byte (even qword) aligned
        if ((clause_qw & 1u) != 0u) emit_alu({0u, 0u});
        if (clause_qw + 2u > kMaxClauseQw || cf_count >= kMaxCf) return;
        const uint32_t rel = clause_qw;
        // VTX_WORD0: VTX_INST=0 (FETCH), FETCH_TYPE=0 (VERTEX_DATA), BUFFER_ID[15:8], SRC_GPR[22:16]
        const uint32_t w0 = ((buf_id & 0xFFu) << 8) | ((src_gpr & 0x7Fu) << 16);
        // VTX_WORD1: DST_GPR[6:0], DST_SEL_X..W[20:9], USE_CONST_FIELDS=0, DATA_FORMAT[27:22]
        const uint32_t w1 = (dst_gpr & 0x7Fu) |
                            ((sel_x & 7u) << 9) | ((sel_y & 7u) << 12) |
                            ((sel_z & 7u) << 15) | ((sel_w & 7u) << 18) |
                            ((data_fmt & 0x3Fu) << 22);
        // VTX_WORD2: OFFSET[15:0]
        const uint32_t w2 = offset_bytes & 0xFFFFu;
        clauses[clause_qw++] = {w0, w1};
        clauses[clause_qw++] = {w2, 0u};

        cf_patch_kind[cf_count] = 2u;
        cf_rel_qw[cf_count] = rel;
        cf[cf_count++] = cf_vtx(0u, 1u);
    }

    void emit_tex_sample(uint32_t res_id, uint32_t samp_id, uint32_t src_gpr, uint32_t dst_gpr) {
        if ((clause_qw & 1u) != 0u) emit_alu({0u, 0u});
        if (clause_qw + 2u > kMaxClauseQw || cf_count >= kMaxCf) return;
        const uint32_t rel = clause_qw;
        // TEX_WORD0: TEX_INST=0x10 (SAMPLE), RESOURCE_ID[15:8], SRC_GPR[22:16]
        const uint32_t w0 = 0x10u | ((res_id & 0xFFu) << 8) | ((src_gpr & 0x7Fu) << 16);
        // TEX_WORD1: DST_GPR[6:0], DST_SEL_XYZW=0,1,2,3 (bits 9..20), COORD_TYPE_XY=1 (normalized, bits 21..22)
        const uint32_t w1 = (dst_gpr & 0x7Fu) |
                            (0u << 9) | (1u << 12) | (2u << 15) | (3u << 18) |
                            (1u << 21) | (1u << 22);
        // TEX_WORD2: SAMPLER_ID[19:15], SRC_SEL_XYZW=0,1,2,3 (bits 20..31)
        const uint32_t w2 = ((samp_id & 0x1Fu) << 15) |
                            (0u << 20) | (1u << 23) | (2u << 26) | (3u << 29);
        clauses[clause_qw++] = {w0, w1};
        clauses[clause_qw++] = {w2, 0u};

        cf_patch_kind[cf_count] = 2u;
        cf_rel_qw[cf_count] = rel;
        cf[cf_count++] = cf_tex(0u, 1u);
    }

    void upload(R600Dev* d, uint32_t pool_off) const {
        if (d->shader_va == 0) return;
        // Align clause base to even qword (16 bytes) after CF section
        const uint32_t clause_base_qw = (cf_count + 1u) & ~1u;
        auto* dst = reinterpret_cast<volatile uint32_t*>(d->shader_va + pool_off);
        for (uint32_t i = 0; i < cf_count; ++i) {
            R600Qword q = cf[i];
            if (cf_patch_kind[i] == 1u) {
                q.w0 = (clause_base_qw + cf_rel_qw[i]) & 0x3FFFFFu;
            } else if (cf_patch_kind[i] == 2u) {
                q.w0 = clause_base_qw + cf_rel_qw[i];
            }
            dst[i * 2u + 0u] = abi::cpu_to_le32(q.w0);
            dst[i * 2u + 1u] = abi::cpu_to_le32(q.w1);
        }
        for (uint32_t i = cf_count; i < clause_base_qw; ++i) {
            dst[i * 2u + 0u] = 0u;
            dst[i * 2u + 1u] = 0u;
        }
        for (uint32_t i = 0; i < clause_qw; ++i) {
            dst[(clause_base_qw + i) * 2u + 0u] = abi::cpu_to_le32(clauses[i].w0);
            dst[(clause_base_qw + i) * 2u + 1u] = abi::cpu_to_le32(clauses[i].w1);
        }
        asm volatile("" ::: "memory");
    }
};

// Build Fetch Shader (FS) for Gouraud (0 tex), 1-Tex, or 2-Tex vertex layouts.
// Vertex layout in VB:
//   off  0: float x, y, z, rhw  -> R1 (POS)
//   off 16: u32 color (BGRA8)   -> R2 (COLOR)
//   off 20: u32 spec  (BGRA8)   -> R3 (SPEC/FOG)
//   off 24: float u0, v0        -> R4 (UV0)  [tex_count >= 1]
//   off 32: float u1, v1        -> R5 (UV1)  [tex_count >= 2]
void r600_build_fetch_shader(R600Dev* d, uint32_t pool_off, uint32_t tex_count) {
    R600ShaderProg p{};
    // R0.x holds vertex ID; fetch from VS buffer resource 0 (offset 160)
    p.emit_vtx_fetch(0u, 0u, 1u,  0u, kFmt32_32_32_32_Float, 0u, 1u, 2u, 3u); // POS -> R1
    p.emit_vtx_fetch(0u, 0u, 2u, 16u, kFmt8_8_8_8,           2u, 1u, 0u, 3u); // BGRA -> R2.rgba
    p.emit_vtx_fetch(0u, 0u, 3u, 20u, kFmt8_8_8_8,           2u, 1u, 0u, 3u); // SPEC -> R3.rgba
    if (tex_count >= 1u) {
        p.emit_vtx_fetch(0u, 0u, 4u, 24u, kFmt32_32_Float, 0u, 1u, 4u, 5u);   // UV0 -> R4
    }
    if (tex_count >= 2u) {
        p.emit_vtx_fetch(0u, 0u, 5u, 32u, kFmt32_32_Float, 0u, 1u, 4u, 5u);   // UV1 -> R5
    }
    p.emit_cf(cf_ret());
    p.upload(d, pool_off);
}

// Build Pass-Through Vertex Shader (VS): calls FS, exports POS + 4 params (COLOR, SPEC, UV0, UV1).
void r600_build_pass_vs(R600Dev* d, uint32_t pool_off) {
    R600ShaderProg p{};
    p.emit_cf(cf_call_fs());
    p.emit_cf(cf_export(kExportPos,   60u, 1u, true,  false)); // POS0 = R1
    p.emit_cf(cf_export(kExportParam,  0u, 2u, false, false)); // PARAM0 = R2 (COLOR)
    p.emit_cf(cf_export(kExportParam,  1u, 3u, false, false)); // PARAM1 = R3 (SPEC/FOG)
    p.emit_cf(cf_export(kExportParam,  2u, 4u, false, false)); // PARAM2 = R4 (UV0)
    p.emit_cf(cf_export(kExportParam,  3u, 5u, true,  true));  // PARAM3 = R5 (UV1) + EOP
    p.upload(d, pool_off);
}

// Build Solid-Fill Pixel Shader (reads C0 -> R0 -> Export Pixel 0).
void r600_build_solid_ps(R600Dev* d, uint32_t pool_off) {
    R600ShaderProg p{};
    const uint32_t s = p.begin_alu();
    for (uint32_t c = 0; c < 4u; ++c) {
        p.emit_alu(alu_op2(kAluOp2Mov, 0u, c, kAluSrcConstBase + 0u, c, false,
                           kAluSrcZero, 0u, false, true, false, c == 3u));
    }
    p.end_alu(s);
    p.emit_cf(cf_export(kExportPixel, 0u, 0u, true, true));
    p.upload(d, pool_off);
}

// Build 2D-Blit Pixel Shader (samples TEX0 at R2.xy -> R0 -> Export Pixel 0).
void r600_build_blit2d_ps(R600Dev* d, uint32_t pool_off) {
    R600ShaderProg p{};
    p.emit_tex_sample(0u, 0u, 2u, 0u);
    p.emit_cf(cf_export(kExportPixel, 0u, 0u, true, true));
    p.upload(d, pool_off);
}

void r600_init_base_shaders(R600Dev* d) {
    if (d->shaders_inited || d->shader_va == 0) return;
    r600_build_fetch_shader(d, kShFsGouraud, 0u);
    r600_build_fetch_shader(d, kShFsTex1,    1u);
    r600_build_fetch_shader(d, kShFsTex2,    2u);
    r600_build_pass_vs(d, kShVsPass);
    r600_build_solid_ps(d, kShPsSolid);
    r600_build_blit2d_ps(d, kShPsBlit2d);
    d->shaders_inited = true;
}

// Dynamically compile R600/R700 VLIW5 3D Pixel Shader for current pipeline state.
// Inputs: R0=COLOR, R1=SPEC/FOG, R2=UV0, R3=UV1; Constants: C0=FogRGB, C1=(2.0,2.0,2.0,1.0).
void r600_compile_dyn_ps(R600Dev* d, uint32_t tex_count, uint32_t tex1_flags) {
    const uint32_t st = d->state_flags;
    const bool t0_add    = (st & abi::k3dStateTexAdd) != 0u;
    const bool t0_mod2x  = !t0_add && ((st & abi::k3dStateTexMod2x) != 0u);
    const bool t1_decal  = (tex_count >= 2u) && ((tex1_flags & abi::kDualTex1Decal) != 0u);
    const bool t1_add    = (tex_count >= 2u) && !t1_decal && ((tex1_flags & abi::kDualTex1Add) != 0u);
    const bool t1_mod2x  = (tex_count >= 2u) && !t1_decal && !t1_add && ((tex1_flags & abi::kDualTex1Mod2x) != 0u);
    const bool color_sum = (st & abi::k3dStateColorSum) != 0u;
    const bool fog       = d->fog_enabled;

    const uint32_t key = (tex_count & 3u) |
                         (t0_add ? (1u << 2) : 0u) |
                         (t0_mod2x ? (1u << 3) : 0u) |
                         (t1_decal ? (1u << 4) : 0u) |
                         (t1_add ? (1u << 5) : 0u) |
                         (t1_mod2x ? (1u << 6) : 0u) |
                         (color_sum ? (1u << 7) : 0u) |
                         (fog ? (1u << 8) : 0u);
    if (d->last_ps_key == key) return;

    R600ShaderProg p{};

    if (tex_count >= 1u) {
        p.emit_tex_sample(0u, 0u, 2u, 4u); // TEX0 -> R4
        const uint32_t s = p.begin_alu();
        if (t0_add) {
            for (uint32_t c = 0; c < 3u; ++c)
                p.emit_alu(alu_op2(kAluOp2Add, 0u, c, 0u, c, false, 4u, c, false, true, true, false));
            p.emit_alu(alu_op2(kAluOp2Mul, 0u, 3u, 0u, 3u, false, 4u, 3u, false, true, false, true));
        } else if (t0_mod2x) {
            for (uint32_t c = 0; c < 4u; ++c)
                p.emit_alu(alu_op2(kAluOp2Mul, 0u, c, 0u, c, false, 4u, c, false, true, false, c == 3u));
            for (uint32_t c = 0; c < 3u; ++c)
                p.emit_alu(alu_op2(kAluOp2Add, 0u, c, 0u, c, false, 0u, c, false, true, true, c == 2u));
        } else {
            for (uint32_t c = 0; c < 4u; ++c)
                p.emit_alu(alu_op2(kAluOp2Mul, 0u, c, 0u, c, false, 4u, c, false, true, false, c == 3u));
        }
        p.end_alu(s);
    }

    if (tex_count >= 2u) {
        p.emit_tex_sample(1u, 1u, 3u, 5u); // TEX1 -> R5
        const uint32_t s = p.begin_alu();
        if (t1_decal) {
            // R6.rgb = R5.rgb - R0.rgb; R0.rgb = MULADD(R6.rgb, R5.a, R0.rgb)
            for (uint32_t c = 0; c < 3u; ++c)
                p.emit_alu(alu_op2(kAluOp2Add, 6u, c, 5u, c, false, 0u, c, true, true, false, c == 2u));
            for (uint32_t c = 0; c < 3u; ++c)
                p.emit_alu(alu_op3(kAluOp3MulAdd, 0u, c, 6u, c, false, 5u, 3u, false, 0u, c, false, true, c == 2u));
        } else if (t1_add) {
            for (uint32_t c = 0; c < 3u; ++c)
                p.emit_alu(alu_op2(kAluOp2Add, 0u, c, 0u, c, false, 5u, c, false, true, true, false));
            p.emit_alu(alu_op2(kAluOp2Mul, 0u, 3u, 0u, 3u, false, 5u, 3u, false, true, false, true));
        } else if (t1_mod2x) {
            for (uint32_t c = 0; c < 4u; ++c)
                p.emit_alu(alu_op2(kAluOp2Mul, 0u, c, 0u, c, false, 5u, c, false, true, false, c == 3u));
            for (uint32_t c = 0; c < 3u; ++c)
                p.emit_alu(alu_op2(kAluOp2Add, 0u, c, 0u, c, false, 0u, c, false, true, true, c == 2u));
        } else {
            for (uint32_t c = 0; c < 4u; ++c)
                p.emit_alu(alu_op2(kAluOp2Mul, 0u, c, 0u, c, false, 5u, c, false, true, false, c == 3u));
        }
        p.end_alu(s);
    }

    if (color_sum) {
        const uint32_t s = p.begin_alu();
        for (uint32_t c = 0; c < 3u; ++c)
            p.emit_alu(alu_op2(kAluOp2Add, 0u, c, 0u, c, false, 1u, c, false, true, true, c == 2u));
        p.end_alu(s);
    }

    if (fog) {
        // Linear fog: R0.rgb = C0.rgb + R1.w * (R0.rgb - C0.rgb)
        const uint32_t s = p.begin_alu();
        for (uint32_t c = 0; c < 3u; ++c)
            p.emit_alu(alu_op2(kAluOp2Add, 6u, c, 0u, c, false, kAluSrcConstBase + 0u, c, true, true, false, c == 2u));
        for (uint32_t c = 0; c < 3u; ++c)
            p.emit_alu(alu_op3(kAluOp3MulAdd, 0u, c, 6u, c, false, 1u, 3u, false, kAluSrcConstBase + 0u, c, false, true, c == 2u));
        p.end_alu(s);
    }

    p.emit_cf(cf_export(kExportPixel, 0u, 0u, true, true));
    p.upload(d, kShPsDyn3d);
    d->last_ps_key = key;
}

// --- CP PM4 Ring Buffer Management ---
inline void r600_ring_emit(R600Dev* d, uint32_t dw) {
    auto* ring_mem = reinterpret_cast<volatile uint32_t*>(d->ring_va);
    ring_mem[d->ring_wptr & kRingMaskDw] = abi::cpu_to_le32(dw);
    d->ring_wptr = (d->ring_wptr + 1u) & kRingMaskDw;
}

inline void r600_ring_commit(R600Dev* d) {
    asm volatile("" ::: "memory");
    w32(d, kRegCpRbWptr, d->ring_wptr);
    (void)r32(d, kRegCpRbWptr);
}

void r600_invalidate_cache(R600Dev* d) {
    d->state_dirty    = true;
    d->last_ps_key    = 0xFFFFFFFFu;
    d->last_dst_off   = 0xFFFFFFFFu;
    d->last_z_off     = 0xFFFFFFFFu;
    d->last_pitch     = 0xFFFFFFFFu;
    d->last_tex_count = 0xFFFFFFFFu;
    d->last_tex0_off  = 0xFFFFFFFFu;
    d->last_tex1_off  = 0xFFFFFFFFu;
    d->last_fog_rgb   = 0xFFFFFFFFu;
}

bool r600_ring_init(R600Dev* d) {
    if (!d->cp_ucode_loaded || d->ring_va == 0 || d->wb_va == 0) {
        d->ring_ready = false;
        return false;
    }

    // Halt ME and perform GRBM soft reset
    w32(d, kRegCpMeCntl, 1u << 28);
    w32(d, kRegGrbmSoftReset, kSoftResetAll);
    (void)r32(d, kRegGrbmSoftReset);
    spin_delay(5000u);
    w32(d, kRegGrbmSoftReset, 0u);
    (void)r32(d, kRegGrbmSoftReset);
    spin_delay(5000u);

    auto* ring_mem = reinterpret_cast<volatile uint32_t*>(d->ring_va);
    for (uint32_t i = 0; i < kRingDwords; ++i) ring_mem[i] = abi::cpu_to_le32(pm4_type2());

    auto* wb = reinterpret_cast<volatile uint32_t*>(d->wb_va);
    for (uint32_t i = 0; i < 64u; ++i) wb[i] = 0u;

    const uint64_t ring_mc = d->vram_mc_base + d->ring_vram_off;
    const uint64_t rptr_mc = d->wb_mc + (kWbRptrIdx * 4u);

    // CP_RB_CNTL: RB_BUFSZ = log2(8192/2)=12, RB_BLKSZ = log2(8192/8)=10
    w32(d, kRegCpRbCntl, (12u << 0) | (10u << 8) | (1u << 31)); // RB_RPTR_WR_ENA
    w32(d, kRegCpRbRptrWr, 0u);
    w32(d, kRegCpRbWptr, 0u);
    w32(d, kRegCpRbRptrAddr, static_cast<uint32_t>(rptr_mc & 0xFFFFFFFCu));
    w32(d, kRegCpRbRptrAddrHi, static_cast<uint32_t>(rptr_mc >> 32));
    w32(d, kRegCpRbBase, static_cast<uint32_t>(ring_mc >> 8));
    w32(d, kRegCpRbCntl, (12u << 0) | (10u << 8));
    w32(d, kRegCpQueueThresholds, (0x16u << 0) | (0x08u << 8));
    w32(d, kRegCpIntCntl, kCpIntTimeStamp);
    w32(d, kRegCpMeCntl, 0u); // Unhalt ME
    (void)r32(d, kRegGrbmStatus);

    d->ring_wptr = 0u;
    d->fence_seq = 0u;
    d->ring_ready = true;
    d->pipeline_inited = false;
    r600_invalidate_cache(d);
    return true;
}

void r600_ring_reset(R600Dev* d) {
    ++d->reset_count;
    if (d->reset_count > 3u || !d->cp_ucode_loaded) {
        d->ring_ready = false;
        return;
    }
    (void)r600_ring_init(d);
}

bool r600_ring_wait_space(R600Dev* d, uint32_t dwords) {
    if (!d->ring_ready) return false;
    const uint32_t need = dwords + 16u;
    auto* wb = reinterpret_cast<volatile uint32_t*>(d->wb_va);
    for (uint32_t spin = 0; spin < 2000000u; ++spin) {
        const uint32_t rptr = abi::le32_to_cpu(wb[kWbRptrIdx]) & kRingMaskDw;
        const uint32_t free_dw = (rptr - d->ring_wptr - 1u) & kRingMaskDw;
        if (free_dw >= need) return true;
        if (spin == 4096u) {
            // Also check MMIO RPTR in case WB is disabled on some boards
            const uint32_t mmio_rptr = r32(d, kRegCpRbRptr) & kRingMaskDw;
            if (((mmio_rptr - d->ring_wptr - 1u) & kRingMaskDw) >= need) return true;
        }
        asm volatile("" ::: "memory");
    }
    r600_ring_reset(d);
    return d->ring_ready;
}

void r600_wait_idle(FbDev* self) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (!d->ring_ready) return;

    const uint32_t seq = ++d->fence_seq;
    const uint64_t fence_mc = d->wb_mc + (kWbFenceIdx * 4u);
    if (!r600_ring_wait_space(d, 16u)) return;

    auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };
    pm4_surface_sync(emit, kCoherAll, 0xFFFFFFFFu, 0u);
    pm4_event_write_eop(emit, kEventCacheFlushAndInv, kEventIdxEop,
                        fence_mc, 1u, 2u, seq, 0u);
    r600_ring_commit(d);

    auto* wb = reinterpret_cast<volatile uint32_t*>(d->wb_va);
    for (uint32_t spin = 0; spin < 2000000u; ++spin) {
        if (abi::le32_to_cpu(wb[kWbFenceIdx]) >= seq) {
            w32(d, kRegCpIntStatus, kCpIntTimeStamp);
            return;
        }
        if (d->irq_claimed && spin == 4096u && d->ring) {
            (void)usr::ring_call(*d->ring, usr::make_sqe(abi::OpCode::kIrqWait, d->irq, 0, 0, 2, 151));
        }
        asm volatile("" ::: "memory");
    }
    r600_ring_reset(d);
}

// --- AVIVO KMS Modesetting & HW Cursor ---
bool r600_set_pll(R600Dev* d, uint32_t dotclk_khz) {
    // Reference clock = 27000 kHz; VCO = 27000 * fb_div / ref_div, dotclk = VCO / post_div
    uint32_t best_err = 0xFFFFFFFFu;
    uint32_t best_ref = 3u, best_fb = 80u, best_post = 10u;
    for (uint32_t ref = 2u; ref <= 12u; ++ref) {
        for (uint32_t post = 2u; post <= 32u; ++post) {
            const uint32_t vco = dotclk_khz * post;
            if (vco < 600000u || vco > 1200000u) continue;
            const uint32_t fb = (vco * ref + 13500u) / 27000u;
            if (fb < 16u || fb > 255u) continue;
            const uint32_t clk = (27000u * fb) / (ref * post);
            const uint32_t err = (clk > dotclk_khz) ? (clk - dotclk_khz) : (dotclk_khz - clk);
            if (err < best_err) {
                best_err = err;
                best_ref = ref;
                best_fb = fb;
                best_post = post;
            }
        }
    }
    if (best_err == 0xFFFFFFFFu) return false;

    w32(d, kRegP1PllRefDiv, best_ref);
    w32(d, kRegP1PllFbDiv, best_fb << 16);
    w32(d, kRegP1PllPostDiv, best_post);
    w32(d, kRegP1PllCntl, r32(d, kRegP1PllCntl) | 1u);
    spin_delay(10000u);
    return true;
}

bool r600_hw_set_mode(FbDev* self, uint32_t width, uint32_t height, uint32_t bpp) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (bpp != 32u) return false;

    const VesaModeTiming* m = find_vesa_mode(width, height);
    if (!m) return false;

    const uint32_t pitch_px = (width + 63u) & ~63u;
    const uint32_t pitch_bytes = pitch_px * 4u;
    const size_t fb_bytes = static_cast<size_t>(pitch_bytes) * height;
    if (fb_bytes > d->base.vram_bytes) return false;

    // Disable VGA & lock CRTC updates
    w32(d, kRegD1VgaControl, 0u);
    w32(d, kRegVgaRenderControl, 0u);
    w32(d, kRegD1CrtcUpdateLock, 1u);
    w32(d, kRegD1CrtcControl, 0u);
    spin_delay(5000u);

    (void)r600_set_pll(d, m->dotclk_khz);

    // Program AVIVO D1CRTC timings
    const uint32_t h_blank_start = m->h_total - m->h_sync_start + m->w;
    const uint32_t h_blank_end   = m->h_total - m->h_sync_start;
    const uint32_t v_blank_start = m->v_total - m->v_sync_start + m->h;
    const uint32_t v_blank_end   = m->v_total - m->v_sync_start;

    w32(d, kRegD1CrtcHTotal, m->h_total - 1u);
    w32(d, kRegD1CrtcHBlankStartEnd, (h_blank_end << 16) | (h_blank_start & 0xFFFFu));
    w32(d, kRegD1CrtcHSyncA, (m->h_sync_end - m->h_sync_start) << 16);
    w32(d, kRegD1CrtcHSyncACntl, m->hsync_pos ? 0u : 1u);

    w32(d, kRegD1CrtcVTotal, m->v_total - 1u);
    w32(d, kRegD1CrtcVBlankStartEnd, (v_blank_end << 16) | (v_blank_start & 0xFFFFu));
    w32(d, kRegD1CrtcVSyncA, (m->v_sync_end - m->v_sync_start) << 16);
    w32(d, kRegD1CrtcVSyncACntl, m->vsync_pos ? 0u : 1u);
    w32(d, kRegD1CrtcInterlaceCntl, 0u);
    w32(d, kRegD1CrtcBlankControl, 0u);

    // Program AVIVO D1GRPH primary surface (32bpp ARGB8888 linear)
    const uint32_t fb_mc_lo = static_cast<uint32_t>(d->vram_mc_base & 0xFFFFFF00u);
    w32(d, kRegD1GrphEnable, 1u);
    w32(d, kRegD1GrphControl, (2u << 0) | (0u << 8)); // 32bpp ARGB8888
    w32(d, kRegD1GrphPrimaryAddr, fb_mc_lo);
    w32(d, kRegD1GrphSecondaryAddr, fb_mc_lo);
    w32(d, kRegD1GrphPitch, pitch_px);
    w32(d, kRegD1GrphSurfOffX, 0u);
    w32(d, kRegD1GrphSurfOffY, 0u);
    w32(d, kRegD1GrphXStart, 0u);
    w32(d, kRegD1GrphYStart, 0u);
    w32(d, kRegD1GrphXEnd, width);
    w32(d, kRegD1GrphYEnd, height);

    w32(d, kRegD1ModeDesktopSize, (width << 16) | height);
    w32(d, kRegD1ModeViewportStart, 0u);
    w32(d, kRegD1ModeViewportSize, (width << 16) | height);

    w32(d, kRegD1CrtcControl, 1u); // CRTC_MASTER_EN
    w32(d, kRegD1CrtcUpdateLock, 0u);

    d->base.width    = width;
    d->base.height   = height;
    d->base.pitch    = pitch_bytes;
    d->base.bpp      = 32u;
    d->base.fb_bytes = fb_bytes;
    return true;
}

bool r600_hw_set_scanout(FbDev* self, uint32_t vram_off, bool vsync) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (vram_off >= d->base.vram_bytes) return false;

    const uint32_t surf_mc = static_cast<uint32_t>((d->vram_mc_base + vram_off) & 0xFFFFFF00u);
    w32(d, kRegD1GrphFlipControl, vsync ? 0u : 1u);
    w32(d, kRegD1GrphUpdate, 1u << 16); // LOCK
    w32(d, kRegD1GrphPrimaryAddr, surf_mc);
    w32(d, kRegD1GrphSecondaryAddr, surf_mc);
    w32(d, kRegD1GrphUpdate, 0u); // UNLOCK

    if (vsync) {
        for (uint32_t i = 0; i < 200000u; ++i) {
            if ((r32(d, kRegD1GrphUpdate) & (1u << 8)) == 0u) break;
            asm volatile("" ::: "memory");
        }
    }
    return true;
}

bool r600_hw_cursor_set(FbDev* self, const uint32_t* argb64x64, uint32_t hot_x, uint32_t hot_y) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (d->cursor_va == 0) return false;
    auto* dst = reinterpret_cast<volatile uint32_t*>(d->cursor_va);
    if (argb64x64) {
        for (uint32_t i = 0; i < 64u * 64u; ++i) dst[i] = abi::cpu_to_le32(argb64x64[i]);
    } else {
        for (uint32_t i = 0; i < 64u * 64u; ++i) dst[i] = 0u;
    }
    asm volatile("" ::: "memory");
    d->cur_hot_x = hot_x & 63u;
    d->cur_hot_y = hot_y & 63u;

    const uint32_t cur_mc = static_cast<uint32_t>((d->vram_mc_base + d->cursor_vram_off) & 0xFFFFFF00u);
    w32(d, kRegD1CurUpdate, 1u << 16);
    w32(d, kRegD1CurSurfaceAddr, cur_mc);
    w32(d, kRegD1CurSize, (63u << 16) | 63u);
    w32(d, kRegD1CurHotSpot, (d->cur_hot_x << 16) | d->cur_hot_y);
    w32(d, kRegD1CurControl, (d->cur_visible ? 1u : 0u) | (2u << 8)); // 24bpp + alpha premult
    w32(d, kRegD1CurUpdate, 0u);
    return true;
}

bool r600_hw_cursor_move(FbDev* self, int32_t x, int32_t y, bool visible) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    d->cur_x = x;
    d->cur_y = y;
    d->cur_visible = visible;

    const uint32_t cx = (x < 0) ? 0u : static_cast<uint32_t>(x);
    const uint32_t cy = (y < 0) ? 0u : static_cast<uint32_t>(y);
    w32(d, kRegD1CurUpdate, 1u << 16);
    w32(d, kRegD1CurPosition, ((cx & 0xFFFFu) << 16) | (cy & 0xFFFFu));
    w32(d, kRegD1CurControl, (visible ? 1u : 0u) | (2u << 8));
    w32(d, kRegD1CurUpdate, 0u);
    return true;
}

// --- Dynamic Vertex Buffer Pool Allocator ---
uint64_t r600_alloc_vb(R600Dev* d, uint32_t bytes, volatile uint32_t** out_cpu) {
    const uint32_t aligned = (bytes + 63u) & ~63u;
    if (d->vb_write_off + aligned > kVbPoolBytes) {
        d->vb_write_off = 0u;
    }
    const uint32_t off = d->vb_write_off;
    d->vb_write_off += aligned;
    *out_cpu = reinterpret_cast<volatile uint32_t*>(d->vb_va + off);
    return d->vram_mc_base + d->vb_vram_off + off;
}

// --- 3D Pipeline State Helpers ---
uint32_t r600_map_cmp(uint32_t f) {
    switch (f) {
        case 0u: return kR600CmpNever;
        case 1u: return kR600CmpLess;
        case 2u: return kR600CmpEqual;
        case 3u: return kR600CmpLEqual;
        case 4u: return kR600CmpGreater;
        case 5u: return kR600CmpNotEqual;
        case 6u: return kR600CmpGEqual;
        default: return kR600CmpAlways;
    }
}

uint32_t r600_map_stencil_op(uint32_t op) {
    switch (op) {
        case 1u: return kR600StencilZero;
        case 2u: return kR600StencilReplace;
        case 3u: return kR600StencilIncrClamp;
        case 4u: return kR600StencilDecrClamp;
        case 5u: return kR600StencilInvert;
        case 6u: return kR600StencilIncrWrap;
        case 7u: return kR600StencilDecrWrap;
        default: return kR600StencilKeep;
    }
}

uint32_t r600_map_tex_fmt(uint8_t fmt) {
    switch (fmt) {
        case 1u: return kFmt5_6_5;
        case 2u: return kFmt4_4_4_4;
        case 3u: return kFmt1_5_5_5;
        default: return kFmt8_8_8_8;
    }
}

void r600_emit_static_init(R600Dev* d) {
    if (d->pipeline_inited) return;
    r600_init_base_shaders(d);

    auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };
    // SQ resource partitioning differs between R600 (TeraScale 1a) and R700 (TeraScale 1b)
    if (d->gen == R600Gen::kR700) {
        // R700: VC_ENABLE | DX9_CONSTS | ALU_INST_PREFER_VECTOR
        pm4_set_config_reg(emit, kCfgSqConfig, (1u << 0) | (1u << 2) | (1u << 3) | (3u << 24));
        pm4_set_config_reg(emit, kCfgSqGprResMgmt1, (124u << 0) | (60u << 16) | (4u << 28));
        pm4_set_config_reg(emit, kCfgSqGprResMgmt2, 0u);
        pm4_set_config_reg(emit, kCfgSqThreadResMgmt, (128u << 0) | (64u << 8));
        pm4_set_config_reg(emit, kCfgSqStackResMgmt1, (64u << 0) | (64u << 16));
        pm4_set_config_reg(emit, kCfgSqStackResMgmt2, 0u);
    } else {
        // R600: DX9_CONSTS | ALU_INST_PREFER_VECTOR
        pm4_set_config_reg(emit, kCfgSqConfig, (1u << 2) | (1u << 3) | (1u << 24));
        pm4_set_config_reg(emit, kCfgSqGprResMgmt1, (120u << 0) | (60u << 16) | (4u << 28));
        pm4_set_config_reg(emit, kCfgSqGprResMgmt2, 0u);
        pm4_set_config_reg(emit, kCfgSqThreadResMgmt, (96u << 0) | (48u << 8));
        pm4_set_config_reg(emit, kCfgSqStackResMgmt1, (48u << 0) | (48u << 16));
        pm4_set_config_reg(emit, kCfgSqStackResMgmt2, 0u);
    }
    pm4_set_config_reg(emit, kCfgSpiConfigCntl, 0u);

    // Pre-transformed screen-space coordinates: disable viewport transform & clip bypass
    pm4_set_context_reg(emit, kCtxPaClClipCntl, (1u << 16) | (1u << 22)); // CLIP_DISABLE | DX_CLIP_SPACE_DEF
    pm4_set_context_reg(emit, kCtxPaSuScModeCntl, (1u << 11));           // FACE=CCW, no culling
    pm4_set_context_reg(emit, kCtxPaClVteCntl, 0u);                      // Screen-space XYZW direct
    pm4_set_context_reg(emit, kCtxPaSuVtxCntl, (1u << 0) | (1u << 5));   // PIX_CENTER=OGL, QUANT_MODE=1/256
    pm4_set_context_reg(emit, kCtxPaScWindowOffset, 0u);
    pm4_set_context_reg(emit, kCtxPaScVportZmin0, f2u(0.0f));
    pm4_set_context_reg(emit, kCtxPaScVportZmax0, f2u(1.0f));
    pm4_set_context_reg(emit, kCtxPaClVportXscale0, f2u(1.0f));
    pm4_set_context_reg(emit, kCtxPaClVportXoffset0, f2u(0.0f));
    pm4_set_context_reg(emit, kCtxPaClVportYscale0, f2u(1.0f));
    pm4_set_context_reg(emit, kCtxPaClVportYoffset0, f2u(0.0f));
    pm4_set_context_reg(emit, kCtxPaClVportZscale0, f2u(1.0f));
    pm4_set_context_reg(emit, kCtxPaClVportZoffset0, f2u(0.0f));
    pm4_set_context_reg(emit, kCtxVgtMaxVtxIndx, 0xFFFFFFFFu);
    pm4_set_context_reg(emit, kCtxVgtMinVtxIndx, 0u);

    // SPI VS -> PS wiring (4 params: COLOR=0, SPEC=1, UV0=2, UV1=3)
    pm4_set_context_reg(emit, kCtxSpiVsOutConfig, (3u << 1)); // VS_EXPORT_COUNT = 3 (4 params)
    pm4_set_context_reg(emit, kCtxSpiVsOutId0, (0u << 0) | (1u << 8) | (2u << 16) | (3u << 24));
    for (uint32_t i = 0; i < 4u; ++i) {
        pm4_set_context_reg(emit, kCtxSpiPsInputCntl0 + i * 4u, i & 0xFFu);
    }
    pm4_set_context_reg(emit, kCtxSpiPsInControl0, (4u << 0) | (1u << 8)); // NUM_INTERP=4, PERSP_GRADIENT_ENA
    pm4_set_context_reg(emit, kCtxSpiPsInControl1, 0u);
    pm4_set_context_reg(emit, kCtxSpiInputZ, 0u);

    // VS program (constant pass-through VS)
    const uint64_t vs_mc = d->vram_mc_base + d->shader_vram_off + kShVsPass;
    pm4_set_context_reg(emit, kCtxSqPgmStartVs, static_cast<uint32_t>(vs_mc >> 8));
    pm4_set_context_reg(emit, kCtxSqPgmResourcesVs, (8u << 0) | (2u << 8)); // 8 GPRs, 2 stack entries
    pm4_set_context_reg(emit, kCtxSqPgmExportsPs, (1u << 1));               // 1 color export

    d->pipeline_inited = true;
}

void r600_emit_cb_surface(R600Dev* d, uint32_t dst_vram_off, uint32_t pitch_px, uint32_t height_px) {
    auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };
    const uint64_t cb_mc = d->vram_mc_base + dst_vram_off;
    const uint32_t pitch_tile = ((pitch_px + 7u) >> 3);
    const uint32_t slice_tile = (pitch_tile * ((height_px + 7u) >> 3));
    const uint32_t cb_size = ((pitch_tile > 0u ? pitch_tile - 1u : 0u) & 0x3FFu) |
                             (((slice_tile > 0u ? slice_tile - 1u : 0u) & 0xFFFFFu) << 10);
    // CB_COLOR0_INFO: FORMAT=COLOR_8_8_8_8(26), ARRAY_MODE=LINEAR_GENERAL(0), COMP_SWAP=ALT(1 for BGRA), SOURCE_FORMAT=1
    const uint32_t cb_info = (kFmt8_8_8_8 << 2) | (1u << 12) | (1u << 27);

    pm4_set_context_reg(emit, kCtxCbColor0Base, static_cast<uint32_t>(cb_mc >> 8));
    pm4_set_context_reg(emit, kCtxCbColor0Size, cb_size);
    pm4_set_context_reg(emit, kCtxCbColor0View, 0u);
    pm4_set_context_reg(emit, kCtxCbColor0Info, cb_info);
    pm4_set_context_reg(emit, kCtxCbColor0Tile, 0u);
    pm4_set_context_reg(emit, kCtxCbColor0Frag, 0u);
    pm4_set_context_reg(emit, kCtxCbColor0Mask, 0u);
}

void r600_emit_tex_unit(R600Dev* d, uint32_t unit, uint32_t tex_vram_off,
                        uint32_t tex_w, uint32_t tex_h, bool linear,
                        bool clamp_u, bool clamp_v, bool mirror_u, bool mirror_v, bool mipmap) {
    auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };
    const uint8_t fmt = d->tex_fmt[unit & 1u];
    const uint32_t r600_fmt = r600_map_tex_fmt(fmt);
    const uint32_t pitch_tile = ((tex_w + 7u) >> 3);
    const uint64_t tex_mc = d->vram_mc_base + tex_vram_off;
    const uint32_t max_mip = (mipmap && d->tex_mips[unit & 1u] > 1u)
                                 ? static_cast<uint32_t>(d->tex_mips[unit & 1u] - 1u) : 0u;
    const uint64_t mip_mc = (max_mip > 0u && d->tex_mip_off[unit & 1u][0] != 0u)
                                ? (d->vram_mc_base + d->tex_mip_off[unit & 1u][0]) : tex_mc;

    // SQ_TEX_RESOURCE_WORD0..6
    uint32_t res[7]{};
    res[0] = (2u << 0) | // DIM = 2D
             (((pitch_tile > 0u ? pitch_tile - 1u : 0u) & 0x7FFu) << 8) |
             (((tex_w - 1u) & 0x1FFFu) << 19);
    res[1] = ((tex_h - 1u) & 0x1FFFu) | ((r600_fmt & 0x3Fu) << 26);
    res[2] = static_cast<uint32_t>(tex_mc >> 8);
    res[3] = static_cast<uint32_t>(mip_mc >> 8);
    // BGRA swizzle: X=2(B), Y=1(G), Z=0(R), W=3(A) for 8_8_8_8, else RGBA (0,1,2,3)
    const uint32_t sw = (fmt == 0u)
                            ? ((2u << 16) | (1u << 19) | (0u << 22) | (3u << 25))
                            : ((0u << 16) | (1u << 19) | (2u << 22) | (3u << 25));
    res[4] = sw | (max_mip << 28); // LAST_LEVEL
    res[5] = 0u;
    res[6] = (2u << 30); // TYPE = SQ_TEX_VTX_VALID_TEXTURE

    // PS texture resources start at offset 0 (7 dwords per resource)
    pm4_set_resource(emit, unit * 7u, res);

    // SQ_TEX_SAMPLER_WORD0..2
    auto clamp_mode = [](bool clamp, bool mirror) -> uint32_t {
        if (clamp) return 2u;  // SQ_TEX_CLAMP_LAST_TEXEL
        if (mirror) return 1u; // SQ_TEX_MIRROR
        return 0u;             // SQ_TEX_WRAP
    };
    const uint32_t filt = linear ? 1u : 0u; // POINT=0, LINEAR=1
    const uint32_t mip_filt = mipmap ? (linear ? 2u : 1u) : 0u;
    uint32_t samp[3]{};
    samp[0] = (clamp_mode(clamp_u, mirror_u) << 0) |
              (clamp_mode(clamp_v, mirror_v) << 3) |
              (0u << 6) |
              (filt << 9) | (filt << 12) | (mip_filt << 16);
    samp[1] = (max_mip << 12); // MAX_LOD
    samp[2] = 0u;
    pm4_set_sampler(emit, unit * 3u, samp);
}

void r600_emit_vb_resource(R600Dev* d, uint64_t vb_mc, uint32_t vb_bytes, uint32_t stride) {
    auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };
    uint32_t vtx[7]{};
    vtx[0] = static_cast<uint32_t>(vb_mc & 0xFFFFFFFFu);
    vtx[1] = (vb_bytes > 0u) ? (vb_bytes - 1u) : 0u;
    vtx[2] = static_cast<uint32_t>((vb_mc >> 32) & 0xFFu) | ((stride & 0x7FFu) << 8);
    vtx[3] = 0u;
    vtx[4] = 0u;
    vtx[5] = 0u;
    vtx[6] = (3u << 30); // TYPE = SQ_TEX_VTX_VALID_BUFFER
    // VS fetch resource 0 is at slot 160 (160 * 7 dwords)
    pm4_set_resource(emit, 160u * 7u, vtx);
}

void r600_emit_3d_state(R600Dev* d, uint32_t dst_vram_off, uint32_t pitch_px,
                        uint32_t z_vram_off, bool z_write,
                        uint32_t tex_count,
                        uint32_t tex0_off, uint32_t tex0_w, uint32_t tex0_h,
                        uint32_t tex1_off, uint32_t tex1_w, uint32_t tex1_h,
                        uint32_t tex1_flags, uint64_t vb_mc, uint32_t vb_bytes, uint32_t stride) {
    r600_emit_static_init(d);
    auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };

    const uint32_t st = d->state_flags;
    const uint32_t fb_h = (d->base.height > 0u) ? d->base.height : 768u;

    // Select PS: custom TGSI shader if bound, else dynamically compiled 3D PS
    uint32_t ps_pool_off = kShPsDyn3d;
    if (d->bound_fs_id != 0u) {
        for (size_t i = 0; i < kMaxR600Shaders; ++i) {
            if (d->shader_valid[i] && d->shader_ids[i] == d->bound_fs_id) {
                ps_pool_off = kShPsTgsiBase + static_cast<uint32_t>(i) * kShPsTgsiStride;
                break;
            }
        }
    }
    if (ps_pool_off == kShPsDyn3d) {
        r600_compile_dyn_ps(d, tex_count, tex1_flags);
    }

    // Color buffer
    if (d->state_dirty || d->last_dst_off != dst_vram_off || d->last_pitch != pitch_px) {
        r600_emit_cb_surface(d, dst_vram_off, pitch_px, fb_h);
        d->last_dst_off = dst_vram_off;
        d->last_pitch = pitch_px;
    }

    // Depth / Stencil buffer
    const bool has_z = (z_vram_off != 0xFFFFFFFFu && z_vram_off < d->base.vram_bytes);
    if (d->state_dirty || d->last_z_off != z_vram_off) {
        if (has_z) {
            const uint64_t db_mc = d->vram_mc_base + z_vram_off;
            const uint32_t pitch_tile = ((pitch_px + 7u) >> 3);
            const uint32_t slice_tile = pitch_tile * ((fb_h + 7u) >> 3);
            const uint32_t db_size = ((pitch_tile > 0u ? pitch_tile - 1u : 0u) & 0x3FFu) |
                                     (((slice_tile > 0u ? slice_tile - 1u : 0u) & 0xFFFFFu) << 10);
            const uint32_t db_fmt = d->z24s8 ? kDepthFmt8_24 : kDepthFmt16;
            pm4_set_context_reg(emit, kCtxDbDepthBase, static_cast<uint32_t>(db_mc >> 8));
            pm4_set_context_reg(emit, kCtxDbDepthSize, db_size);
            pm4_set_context_reg(emit, kCtxDbDepthView, 0u);
            pm4_set_context_reg(emit, kCtxDbDepthInfo, db_fmt & 0x7u);
        }
        d->last_z_off = z_vram_off;
    }

    // Pipeline state: blend, depth, stencil, alpha test, scissor
    if (d->state_dirty) {
        pm4_set_context_reg(emit, kCtxCbTargetMask, 0xFu);
        pm4_set_context_reg(emit, kCtxCbShaderMask, 0xFu);

        // Blend control
        const bool blend_en = (st & abi::k3dStateBlend) != 0u;
        uint32_t src_b = kR600BlendSrcAlpha, dst_b = kR600BlendOneMinusSrcA;
        if (st & abi::k3dStateBlendAdd)         { src_b = kR600BlendOne; dst_b = kR600BlendOne; }
        else if (st & abi::k3dStateBlendMul2x)  { src_b = kR600BlendDstColor; dst_b = kR600BlendSrcColor; }
        else if (st & abi::k3dStateBlendMul)    { src_b = kR600BlendDstColor; dst_b = kR600BlendZero; }
        else if (st & abi::k3dStateBlendSrcCol) { src_b = kR600BlendOneMinusDstCol; dst_b = kR600BlendOneMinusSrcCol; }
        else if (st & abi::k3dStateBlendDstA)   { src_b = kR600BlendDstAlpha; dst_b = kR600BlendOneMinusDstA; }

        const uint32_t blend_reg = (src_b << 0) | (0u << 5) | (dst_b << 8) |
                                   (src_b << 16) | (0u << 21) | (dst_b << 24);
        pm4_set_context_reg(emit, kCtxCbBlend0Control, blend_reg);
        // CB_COLOR_CONTROL: ROP3=0xCC (copy), TARGET_BLEND_ENABLE=bit 8 if blend_en
        pm4_set_context_reg(emit, kCtxCbColorControl, (0xCCu << 16) | (blend_en ? (1u << 8) : 0u));

        // Depth & Stencil control
        const bool z_en = has_z && ((st & abi::k3dStateDepthTest) != 0u);
        const bool z_wr = has_z && (z_write || ((st & abi::k3dStateDepthWrite) != 0u));
        uint32_t z_func = kR600CmpLess;
        if (st & abi::k3dStateDepthAlways)    z_func = kR600CmpAlways;
        else if (st & abi::k3dStateDepthLeq)  z_func = kR600CmpLEqual;
        else if (st & abi::k3dStateDepthGeq)  z_func = kR600CmpGEqual;
        else if (st & abi::k3dStateDepthGt)   z_func = kR600CmpGreater;
        else if (st & abi::k3dStateDepthEq)   z_func = kR600CmpEqual;
        else if (st & abi::k3dStateDepthNeq)  z_func = kR600CmpNotEqual;

        const bool st_en = has_z && d->z24s8 && ((st & abi::k3dStateStencilTest) != 0u);
        const uint32_t db_cntl = (st_en ? (1u << 0) : 0u) |
                                 (z_en ? (1u << 1) : 0u) |
                                 (z_wr ? (1u << 2) : 0u) |
                                 ((z_func & 7u) << 4) |
                                 ((r600_map_cmp(d->stencil_func) & 7u) << 8) |
                                 ((r600_map_stencil_op(d->stencil_sfail) & 7u) << 11) |
                                 ((r600_map_stencil_op(d->stencil_zpass) & 7u) << 14) |
                                 ((r600_map_stencil_op(d->stencil_zfail) & 7u) << 17);
        pm4_set_context_reg(emit, kCtxDbDepthControl, db_cntl);
        const uint32_t srm = static_cast<uint32_t>(d->stencil_ref) |
                             (static_cast<uint32_t>(d->stencil_mask) << 8) |
                             (static_cast<uint32_t>(d->stencil_writemask) << 16);
        pm4_set_context_reg(emit, kCtxDbStencilRefMask, srm);
        pm4_set_context_reg(emit, kCtxDbStencilRefMaskBf, srm);

        // Alpha test
        const bool at_en = (st & abi::k3dStateAlphaTest) != 0u;
        pm4_set_context_reg(emit, kCtxSxAlphaTestControl,
                            (r600_map_cmp(d->alpha_func) & 7u) | (at_en ? (1u << 3) : 0u));
        pm4_set_context_reg(emit, kCtxSxAlphaRef, f2u(static_cast<float>(d->alpha_ref) / 255.0f));

        // Scissor
        uint32_t sx0 = 0u, sy0 = 0u, sx1 = pitch_px, sy1 = fb_h;
        if ((st & abi::k3dStateScissor) != 0u && d->sc_w > 0u && d->sc_h > 0u) {
            sx0 = d->sc_x; sy0 = d->sc_y;
            sx1 = d->sc_x + d->sc_w; sy1 = d->sc_y + d->sc_h;
        }
        const uint32_t tl = (sx0 & 0x3FFFu) | ((sy0 & 0x3FFFu) << 16) | (1u << 31);
        const uint32_t br = (sx1 & 0x3FFFu) | ((sy1 & 0x3FFFu) << 16);
        pm4_set_context_reg(emit, kCtxPaScScreenScissorTl, tl & ~(1u << 31));
        pm4_set_context_reg(emit, kCtxPaScScreenScissorBr, br);
        pm4_set_context_reg(emit, kCtxPaScWindowScissorTl, tl);
        pm4_set_context_reg(emit, kCtxPaScWindowScissorBr, br);
        pm4_set_context_reg(emit, kCtxPaScGenericScissorTl, tl);
        pm4_set_context_reg(emit, kCtxPaScGenericScissorBr, br);
        pm4_set_context_reg(emit, kCtxPaScVportScissor0Tl, tl);
        pm4_set_context_reg(emit, kCtxPaScVportScissor0Br, br);
    }

    // Fog ALU constant C0
    if (d->fog_enabled && (d->state_dirty || d->last_fog_rgb != d->fog_rgb)) {
        const uint32_t fog_c[4] = {
            f2u(static_cast<float>((d->fog_rgb >> 16) & 0xFFu) / 255.0f),
            f2u(static_cast<float>((d->fog_rgb >> 8)  & 0xFFu) / 255.0f),
            f2u(static_cast<float>((d->fog_rgb >> 0)  & 0xFFu) / 255.0f),
            f2u(1.0f),
        };
        pm4_set_alu_const(emit, kAluConstPs0, fog_c, 4u);
        d->last_fog_rgb = d->fog_rgb;
    }

    // Shaders (FS + PS)
    if (d->state_dirty || d->last_tex_count != tex_count) {
        const uint32_t fs_off = (tex_count >= 2u) ? kShFsTex2 :
                                (tex_count == 1u) ? kShFsTex1 : kShFsGouraud;
        const uint64_t fs_mc = d->vram_mc_base + d->shader_vram_off + fs_off;
        pm4_set_context_reg(emit, kCtxSqPgmStartFs, static_cast<uint32_t>(fs_mc >> 8));
        d->last_tex_count = tex_count;
    }
    const uint64_t ps_mc = d->vram_mc_base + d->shader_vram_off + ps_pool_off;
    pm4_set_context_reg(emit, kCtxSqPgmStartPs, static_cast<uint32_t>(ps_mc >> 8));
    pm4_set_context_reg(emit, kCtxSqPgmResourcesPs, (12u << 0) | (2u << 8));

    // Texture units
    if (tex_count >= 1u && (d->state_dirty || d->last_tex0_off != tex0_off)) {
        r600_emit_tex_unit(d, 0u, tex0_off, tex0_w, tex0_h,
                           (st & abi::k3dStateTexFilterLin) != 0u,
                           (st & abi::k3dStateTexClampU) != 0u,
                           (st & abi::k3dStateTexClampV) != 0u,
                           (st & abi::k3dStateTexMirrorU) != 0u,
                           (st & abi::k3dStateTexMirrorV) != 0u,
                           (st & abi::k3dStateTexMipmap) != 0u);
        d->last_tex0_off = tex0_off;
    }
    if (tex_count >= 2u && (d->state_dirty || d->last_tex1_off != tex1_off)) {
        r600_emit_tex_unit(d, 1u, tex1_off, tex1_w, tex1_h,
                           (tex1_flags & abi::kDualTex1FilterLin) != 0u,
                           (tex1_flags & abi::kDualTex1ClampU) != 0u,
                           (tex1_flags & abi::kDualTex1ClampV) != 0u,
                           false, false,
                           (tex1_flags & abi::kDualTex1Mipmap) != 0u);
        d->last_tex1_off = tex1_off;
    }

    // Vertex buffer fetch resource
    r600_emit_vb_resource(d, vb_mc, vb_bytes, stride);
    d->state_dirty = false;
}

void r600_emit_draw(R600Dev* d, uint32_t prim_type, uint32_t num_verts) {
    auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };
    pm4_set_config_reg(emit, kCfgVgtPrimitiveType, prim_type);
    emit(pm4_type3(kPm4NumInstances, 1u));
    emit(1u);
    emit(pm4_type3(kPm4DrawIndexAuto, 2u));
    emit(num_verts);
    emit(2u); // DI_SRC_SEL_AUTO_INDEX
}

// --- 2D Acceleration via R600 3D-Blitter Quads ---
bool r600_hw_fill_rect(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                       uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes) return false;

    // 3 vertices for VGT_PRIM_RECT_LIST (x0,y0), (x1,y0), (x0,y1), 24 bytes each
    volatile uint32_t* vb = nullptr;
    const uint64_t vb_mc = r600_alloc_vb(d, 3u * 24u, &vb);
    const float fx0 = static_cast<float>(x), fy0 = static_cast<float>(y);
    const float fx1 = static_cast<float>(x + w), fy1 = static_cast<float>(y + h);
    const float px[3] = {fx0, fx1, fx0};
    const float py[3] = {fy0, fy0, fy1};
    for (uint32_t i = 0; i < 3u; ++i) {
        vb[i * 6u + 0u] = abi::cpu_to_le32(f2u(px[i]));
        vb[i * 6u + 1u] = abi::cpu_to_le32(f2u(py[i]));
        vb[i * 6u + 2u] = abi::cpu_to_le32(f2u(0.0f));
        vb[i * 6u + 3u] = abi::cpu_to_le32(f2u(1.0f));
        vb[i * 6u + 4u] = abi::cpu_to_le32(rgb | 0xFF000000u);
        vb[i * 6u + 5u] = 0u;
    }

    if (!r600_ring_wait_space(d, 256u)) return false;
    r600_emit_static_init(d);
    auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };

    const uint32_t fb_h = (y + h > d->base.height) ? (y + h) : d->base.height;
    r600_emit_cb_surface(d, dst_vram_off, pitch_px, fb_h);
    pm4_set_context_reg(emit, kCtxCbTargetMask, 0xFu);
    pm4_set_context_reg(emit, kCtxCbShaderMask, 0xFu);
    pm4_set_context_reg(emit, kCtxCbColorControl, 0xCCu << 16);
    pm4_set_context_reg(emit, kCtxDbDepthControl, 0u);
    pm4_set_context_reg(emit, kCtxSxAlphaTestControl, 0u);

    const uint32_t tl = (1u << 31);
    const uint32_t br = (pitch_px & 0x3FFFu) | ((fb_h & 0x3FFFu) << 16);
    pm4_set_context_reg(emit, kCtxPaScWindowScissorTl, tl);
    pm4_set_context_reg(emit, kCtxPaScWindowScissorBr, br);
    pm4_set_context_reg(emit, kCtxPaScGenericScissorTl, tl);
    pm4_set_context_reg(emit, kCtxPaScGenericScissorBr, br);
    pm4_set_context_reg(emit, kCtxPaScVportScissor0Tl, tl);
    pm4_set_context_reg(emit, kCtxPaScVportScissor0Br, br);

    const uint32_t col_c[4] = {
        f2u(static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f),
        f2u(static_cast<float>((rgb >> 8)  & 0xFFu) / 255.0f),
        f2u(static_cast<float>((rgb >> 0)  & 0xFFu) / 255.0f),
        f2u(1.0f),
    };
    pm4_set_alu_const(emit, kAluConstPs0, col_c, 4u);

    const uint64_t fs_mc = d->vram_mc_base + d->shader_vram_off + kShFsGouraud;
    const uint64_t ps_mc = d->vram_mc_base + d->shader_vram_off + kShPsSolid;
    pm4_set_context_reg(emit, kCtxSqPgmStartFs, static_cast<uint32_t>(fs_mc >> 8));
    pm4_set_context_reg(emit, kCtxSqPgmStartPs, static_cast<uint32_t>(ps_mc >> 8));
    pm4_set_context_reg(emit, kCtxSqPgmResourcesPs, (4u << 0) | (1u << 8));
    r600_emit_vb_resource(d, vb_mc, 3u * 24u, 24u);

    r600_emit_draw(d, kVgtPrimRectList, 3u);
    pm4_surface_sync(emit, kCoherCbActionEna | kCoherCb0DestBaseEna,
                     static_cast<uint32_t>((static_cast<uint64_t>(pitch_px) * fb_h * 4u + 255u) >> 8),
                     static_cast<uint32_t>((d->vram_mc_base + dst_vram_off) >> 8));
    r600_ring_commit(d);
    r600_invalidate_cache(d);
    return true;
}

bool r600_hw_blit_2d(FbDev* self, uint32_t dst_vram_off, uint32_t src_vram_off, uint32_t pitch_px,
                     uint32_t dx, uint32_t dy, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || src_vram_off >= d->base.vram_bytes) return false;

    const uint32_t src_h = (sy + h > d->base.height) ? (sy + h) : d->base.height;
    const uint32_t dst_h = (dy + h > d->base.height) ? (dy + h) : d->base.height;
    const float inv_w = 1.0f / static_cast<float>(pitch_px);
    const float inv_h = 1.0f / static_cast<float>(src_h);

    volatile uint32_t* vb = nullptr;
    const uint64_t vb_mc = r600_alloc_vb(d, 3u * 32u, &vb);
    const float px[3] = {static_cast<float>(dx), static_cast<float>(dx + w), static_cast<float>(dx)};
    const float py[3] = {static_cast<float>(dy), static_cast<float>(dy),     static_cast<float>(dy + h)};
    const float tu[3] = {static_cast<float>(sx) * inv_w, static_cast<float>(sx + w) * inv_w, static_cast<float>(sx) * inv_w};
    const float tv[3] = {static_cast<float>(sy) * inv_h, static_cast<float>(sy) * inv_h,     static_cast<float>(sy + h) * inv_h};
    for (uint32_t i = 0; i < 3u; ++i) {
        vb[i * 8u + 0u] = abi::cpu_to_le32(f2u(px[i]));
        vb[i * 8u + 1u] = abi::cpu_to_le32(f2u(py[i]));
        vb[i * 8u + 2u] = abi::cpu_to_le32(f2u(0.0f));
        vb[i * 8u + 3u] = abi::cpu_to_le32(f2u(1.0f));
        vb[i * 8u + 4u] = abi::cpu_to_le32(0xFFFFFFFFu);
        vb[i * 8u + 5u] = 0u;
        vb[i * 8u + 6u] = abi::cpu_to_le32(f2u(tu[i]));
        vb[i * 8u + 7u] = abi::cpu_to_le32(f2u(tv[i]));
    }

    if (!r600_ring_wait_space(d, 256u)) return false;
    r600_emit_static_init(d);
    auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };

    pm4_surface_sync(emit, kCoherCbActionEna | kCoherTcActionEna, 0xFFFFFFFFu, 0u);
    r600_emit_cb_surface(d, dst_vram_off, pitch_px, dst_h);
    pm4_set_context_reg(emit, kCtxCbTargetMask, 0xFu);
    pm4_set_context_reg(emit, kCtxCbShaderMask, 0xFu);
    pm4_set_context_reg(emit, kCtxCbColorControl, 0xCCu << 16);
    pm4_set_context_reg(emit, kCtxDbDepthControl, 0u);
    pm4_set_context_reg(emit, kCtxSxAlphaTestControl, 0u);

    const uint32_t tl = (1u << 31);
    const uint32_t br = (pitch_px & 0x3FFFu) | ((dst_h & 0x3FFFu) << 16);
    pm4_set_context_reg(emit, kCtxPaScWindowScissorTl, tl);
    pm4_set_context_reg(emit, kCtxPaScWindowScissorBr, br);
    pm4_set_context_reg(emit, kCtxPaScGenericScissorTl, tl);
    pm4_set_context_reg(emit, kCtxPaScGenericScissorBr, br);
    pm4_set_context_reg(emit, kCtxPaScVportScissor0Tl, tl);
    pm4_set_context_reg(emit, kCtxPaScVportScissor0Br, br);

    const uint8_t saved_fmt = d->tex_fmt[0];
    d->tex_fmt[0] = 0u;
    r600_emit_tex_unit(d, 0u, src_vram_off, pitch_px, src_h, false, true, true, false, false, false);
    d->tex_fmt[0] = saved_fmt;

    const uint64_t fs_mc = d->vram_mc_base + d->shader_vram_off + kShFsTex1;
    const uint64_t ps_mc = d->vram_mc_base + d->shader_vram_off + kShPsBlit2d;
    pm4_set_context_reg(emit, kCtxSqPgmStartFs, static_cast<uint32_t>(fs_mc >> 8));
    pm4_set_context_reg(emit, kCtxSqPgmStartPs, static_cast<uint32_t>(ps_mc >> 8));
    pm4_set_context_reg(emit, kCtxSqPgmResourcesPs, (4u << 0) | (1u << 8));
    r600_emit_vb_resource(d, vb_mc, 3u * 32u, 32u);

    r600_emit_draw(d, kVgtPrimRectList, 3u);
    pm4_surface_sync(emit, kCoherCbActionEna | kCoherCb0DestBaseEna,
                     static_cast<uint32_t>((static_cast<uint64_t>(pitch_px) * dst_h * 4u + 255u) >> 8),
                     static_cast<uint32_t>((d->vram_mc_base + dst_vram_off) >> 8));
    r600_ring_commit(d);
    r600_invalidate_cache(d);
    return true;
}

bool r600_hw_blit_mono1bpp(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           uint32_t fg_rgb, uint32_t bg_rgb,
                           const uint8_t* bits, size_t bits_len) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (!d->ring_ready || !bits || w == 0u || h == 0u || pitch_px == 0u || d->mono_va == 0) return false;
    const uint32_t tex_pitch = (w + 7u) & ~7u;
    if (static_cast<size_t>(tex_pitch) * h * 4u > kMonoScratchBytes) return false;
    const size_t row_bytes = (w + 7u) >> 3;
    if (row_bytes * h > bits_len) return false;

    auto* scratch = reinterpret_cast<volatile uint32_t*>(d->mono_va);
    const uint32_t fg = abi::cpu_to_le32(fg_rgb | 0xFF000000u);
    const uint32_t bg = abi::cpu_to_le32(bg_rgb | 0xFF000000u);
    for (uint32_t row = 0; row < h; ++row) {
        const uint8_t* srow = bits + row * row_bytes;
        volatile uint32_t* drow = scratch + row * tex_pitch;
        for (uint32_t col = 0; col < w; ++col) {
            const bool set = ((srow[col >> 3] >> (7u - (col & 7u))) & 1u) != 0u;
            drow[col] = set ? fg : bg;
        }
    }
    asm volatile("" ::: "memory");

    // Blit from mono scratch texture into destination surface
    const float inv_w = 1.0f / static_cast<float>(tex_pitch);
    const float inv_h = 1.0f / static_cast<float>(h);
    volatile uint32_t* vb = nullptr;
    const uint64_t vb_mc = r600_alloc_vb(d, 3u * 32u, &vb);
    const float px[3] = {static_cast<float>(x), static_cast<float>(x + w), static_cast<float>(x)};
    const float py[3] = {static_cast<float>(y), static_cast<float>(y),     static_cast<float>(y + h)};
    const float tu[3] = {0.0f, static_cast<float>(w) * inv_w, 0.0f};
    const float tv[3] = {0.0f, 0.0f, static_cast<float>(h) * inv_h};
    for (uint32_t i = 0; i < 3u; ++i) {
        vb[i * 8u + 0u] = abi::cpu_to_le32(f2u(px[i]));
        vb[i * 8u + 1u] = abi::cpu_to_le32(f2u(py[i]));
        vb[i * 8u + 2u] = abi::cpu_to_le32(f2u(0.0f));
        vb[i * 8u + 3u] = abi::cpu_to_le32(f2u(1.0f));
        vb[i * 8u + 4u] = abi::cpu_to_le32(0xFFFFFFFFu);
        vb[i * 8u + 5u] = 0u;
        vb[i * 8u + 6u] = abi::cpu_to_le32(f2u(tu[i]));
        vb[i * 8u + 7u] = abi::cpu_to_le32(f2u(tv[i]));
    }

    if (!r600_ring_wait_space(d, 256u)) return false;
    r600_emit_static_init(d);
    auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };

    const uint32_t dst_h = (y + h > d->base.height) ? (y + h) : d->base.height;
    pm4_surface_sync(emit, kCoherTcActionEna, 0xFFFFFFFFu, 0u);
    r600_emit_cb_surface(d, dst_vram_off, pitch_px, dst_h);
    pm4_set_context_reg(emit, kCtxCbTargetMask, 0xFu);
    pm4_set_context_reg(emit, kCtxCbShaderMask, 0xFu);
    pm4_set_context_reg(emit, kCtxCbColorControl, 0xCCu << 16);
    pm4_set_context_reg(emit, kCtxDbDepthControl, 0u);
    pm4_set_context_reg(emit, kCtxSxAlphaTestControl, 0u);

    const uint8_t saved_fmt = d->tex_fmt[0];
    d->tex_fmt[0] = 0u;
    r600_emit_tex_unit(d, 0u, d->mono_vram_off, tex_pitch, h, false, true, true, false, false, false);
    d->tex_fmt[0] = saved_fmt;

    const uint64_t fs_mc = d->vram_mc_base + d->shader_vram_off + kShFsTex1;
    const uint64_t ps_mc = d->vram_mc_base + d->shader_vram_off + kShPsBlit2d;
    pm4_set_context_reg(emit, kCtxSqPgmStartFs, static_cast<uint32_t>(fs_mc >> 8));
    pm4_set_context_reg(emit, kCtxSqPgmStartPs, static_cast<uint32_t>(ps_mc >> 8));
    pm4_set_context_reg(emit, kCtxSqPgmResourcesPs, (4u << 0) | (1u << 8));
    r600_emit_vb_resource(d, vb_mc, 3u * 32u, 32u);

    r600_emit_draw(d, kVgtPrimRectList, 3u);
    pm4_surface_sync(emit, kCoherCbActionEna | kCoherCb0DestBaseEna,
                     static_cast<uint32_t>((static_cast<uint64_t>(pitch_px) * dst_h * 4u + 255u) >> 8),
                     static_cast<uint32_t>((d->vram_mc_base + dst_vram_off) >> 8));
    r600_ring_commit(d);
    r600_invalidate_cache(d);
    return true;
}

bool r600_clear_depth_common(R600Dev* d, uint32_t z_vram_off, uint32_t pitch_px,
                             uint32_t w, uint32_t h, float z_val, uint8_t s_val,
                             bool is_z24s8, uint32_t clear_mask) {
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    if (z_vram_off >= d->base.vram_bytes) return false;

    volatile uint32_t* vb = nullptr;
    const uint64_t vb_mc = r600_alloc_vb(d, 3u * 24u, &vb);
    const float px[3] = {0.0f, static_cast<float>(w), 0.0f};
    const float py[3] = {0.0f, 0.0f, static_cast<float>(h)};
    for (uint32_t i = 0; i < 3u; ++i) {
        vb[i * 6u + 0u] = abi::cpu_to_le32(f2u(px[i]));
        vb[i * 6u + 1u] = abi::cpu_to_le32(f2u(py[i]));
        vb[i * 6u + 2u] = abi::cpu_to_le32(f2u(z_val));
        vb[i * 6u + 3u] = abi::cpu_to_le32(f2u(1.0f));
        vb[i * 6u + 4u] = 0u;
        vb[i * 6u + 5u] = 0u;
    }

    if (!r600_ring_wait_space(d, 256u)) return false;
    r600_emit_static_init(d);
    auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };

    const uint64_t db_mc = d->vram_mc_base + z_vram_off;
    const uint32_t pitch_tile = ((pitch_px + 7u) >> 3);
    const uint32_t slice_tile = pitch_tile * ((h + 7u) >> 3);
    const uint32_t db_size = ((pitch_tile > 0u ? pitch_tile - 1u : 0u) & 0x3FFu) |
                             (((slice_tile > 0u ? slice_tile - 1u : 0u) & 0xFFFFFu) << 10);

    pm4_set_context_reg(emit, kCtxDbDepthBase, static_cast<uint32_t>(db_mc >> 8));
    pm4_set_context_reg(emit, kCtxDbDepthSize, db_size);
    pm4_set_context_reg(emit, kCtxDbDepthView, 0u);
    pm4_set_context_reg(emit, kCtxDbDepthInfo, is_z24s8 ? kDepthFmt8_24 : kDepthFmt16);
    pm4_set_context_reg(emit, kCtxDbDepthClear, f2u(z_val));
    pm4_set_context_reg(emit, kCtxDbStencilClear, s_val);

    pm4_set_context_reg(emit, kCtxCbTargetMask, 0u); // Disable color writes
    pm4_set_context_reg(emit, kCtxSxAlphaTestControl, 0u);

    const bool clr_z = (clear_mask & 1u) != 0u;
    const bool clr_s = is_z24s8 && ((clear_mask & 2u) != 0u);
    const uint32_t db_cntl = (clr_s ? (1u << 0) : 0u) |
                             (clr_z ? ((1u << 1) | (1u << 2)) : 0u) |
                             (kR600CmpAlways << 4) |
                             (kR600CmpAlways << 8) |
                             (kR600StencilReplace << 14);
    pm4_set_context_reg(emit, kCtxDbDepthControl, db_cntl);
    pm4_set_context_reg(emit, kCtxDbStencilRefMask,
                        static_cast<uint32_t>(s_val) | (0xFFu << 8) | (0xFFu << 16));

    const uint32_t tl = (1u << 31);
    const uint32_t br = (w & 0x3FFFu) | ((h & 0x3FFFu) << 16);
    pm4_set_context_reg(emit, kCtxPaScWindowScissorTl, tl);
    pm4_set_context_reg(emit, kCtxPaScWindowScissorBr, br);
    pm4_set_context_reg(emit, kCtxPaScGenericScissorTl, tl);
    pm4_set_context_reg(emit, kCtxPaScGenericScissorBr, br);
    pm4_set_context_reg(emit, kCtxPaScVportScissor0Tl, tl);
    pm4_set_context_reg(emit, kCtxPaScVportScissor0Br, br);

    const uint64_t fs_mc = d->vram_mc_base + d->shader_vram_off + kShFsGouraud;
    const uint64_t ps_mc = d->vram_mc_base + d->shader_vram_off + kShPsSolid;
    pm4_set_context_reg(emit, kCtxSqPgmStartFs, static_cast<uint32_t>(fs_mc >> 8));
    pm4_set_context_reg(emit, kCtxSqPgmStartPs, static_cast<uint32_t>(ps_mc >> 8));
    r600_emit_vb_resource(d, vb_mc, 3u * 24u, 24u);

    r600_emit_draw(d, kVgtPrimRectList, 3u);
    pm4_surface_sync(emit, kCoherDbActionEna | kCoherDbDestBaseEna,
                     static_cast<uint32_t>((static_cast<uint64_t>(pitch_px) * h * (is_z24s8 ? 4u : 2u) + 255u) >> 8),
                     static_cast<uint32_t>(db_mc >> 8));
    r600_ring_commit(d);
    r600_invalidate_cache(d);
    return true;
}

bool r600_hw_clear_z16(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                       uint32_t w, uint32_t h, uint16_t z16) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    return r600_clear_depth_common(d, z_vram_off, pitch_px, w, h,
                                   static_cast<float>(z16) / 65535.0f, 0u, false, 1u);
}

bool r600_hw_clear_z24s8(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                         uint32_t w, uint32_t h, uint32_t z24_s8, uint32_t clear_mask) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    const float zf = static_cast<float>(z24_s8 & 0x00FFFFFFu) / 16777215.0f;
    const uint8_t sv = static_cast<uint8_t>((z24_s8 >> 24) & 0xFFu);
    return r600_clear_depth_common(d, z_vram_off, pitch_px, w, h, zf, sv, true, clear_mask);
}

// --- 3D State Setters ---
void r600_hw_set_3d_state(FbDev* self, uint32_t state_flags,
                          uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    d->state_flags = state_flags;
    d->sc_x = sx; d->sc_y = sy; d->sc_w = sw; d->sc_h = sh;
    d->state_dirty = true;
}

void r600_hw_set_alpha_func(FbDev* self, uint32_t func, uint8_t ref8) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    d->alpha_func = func;
    d->alpha_ref = ref8;
    d->state_dirty = true;
}

void r600_hw_set_fog(FbDev* self, bool enabled, uint32_t rgb) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    d->fog_enabled = enabled;
    d->fog_rgb = rgb;
    d->state_dirty = true;
}

void r600_hw_set_stencil(FbDev* self, uint32_t func, uint8_t ref, uint8_t mask, uint8_t writemask,
                         uint32_t sfail, uint32_t zfail, uint32_t zpass) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    d->stencil_func = func;
    d->stencil_ref = ref;
    d->stencil_mask = mask;
    d->stencil_writemask = writemask;
    d->stencil_sfail = sfail;
    d->stencil_zfail = zfail;
    d->stencil_zpass = zpass;
    d->state_dirty = true;
}

void r600_hw_set_z_format(FbDev* self, bool z24s8) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    d->z24s8 = z24s8;
    d->state_dirty = true;
}

void r600_hw_set_tex_meta(FbDev* self, uint32_t unit, uint8_t fmt,
                          uint8_t mip_levels, const uint32_t mip_off[4]) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (unit >= 2u) return;
    d->tex_fmt[unit] = fmt;
    d->tex_mips[unit] = (mip_levels > 0u) ? mip_levels : 1u;
    if (mip_off) {
        for (uint32_t i = 0; i < 4u; ++i) d->tex_mip_off[unit][i] = mip_off[i];
    }
    d->state_dirty = true;
}

// --- 3D Triangle Drawing Hooks ---
bool r600_hw_draw_gouraud_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                              uint32_t z_vram_off, bool z_write,
                              int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0,
                              int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1,
                              int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (!d->ring_ready || pitch_px == 0u || dst_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    volatile uint32_t* vb = nullptr;
    const uint64_t vb_mc = r600_alloc_vb(d, 3u * 24u, &vb);
    const int32_t xs[3] = {x0, x1, x2}, ys[3] = {y0, y1, y2}, zs[3] = {z0, z1, z2};
    const uint32_t cs[3] = {rgb0, rgb1, rgb2};
    for (uint32_t i = 0; i < 3u; ++i) {
        vb[i * 6u + 0u] = abi::cpu_to_le32(f2u(static_cast<float>(xs[i])));
        vb[i * 6u + 1u] = abi::cpu_to_le32(f2u(static_cast<float>(ys[i])));
        vb[i * 6u + 2u] = abi::cpu_to_le32(f2u(static_cast<float>(zs[i]) / 65535.0f));
        vb[i * 6u + 3u] = abi::cpu_to_le32(f2u(1.0f));
        vb[i * 6u + 4u] = abi::cpu_to_le32(cs[i]);
        vb[i * 6u + 5u] = 0u;
    }

    if (!r600_ring_wait_space(d, 384u)) return false;
    r600_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                       0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, vb_mc, 3u * 24u, 24u);
    r600_emit_draw(d, kVgtPrimTriList, 3u);
    r600_ring_commit(d);
    return true;
}

bool r600_hw_draw_tex_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                          uint32_t z_vram_off, bool z_write,
                          uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                          int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0, int32_t u0, int32_t v0, int32_t q0,
                          int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1, int32_t u1, int32_t v1, int32_t q1,
                          int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2, int32_t u2, int32_t v2, int32_t q2) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (!d->ring_ready || pitch_px == 0u || tex_w == 0u || tex_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    volatile uint32_t* vb = nullptr;
    const uint64_t vb_mc = r600_alloc_vb(d, 3u * 32u, &vb);
    const int32_t xs[3] = {x0, x1, x2}, ys[3] = {y0, y1, y2}, zs[3] = {z0, z1, z2};
    const int32_t us[3] = {u0, u1, u2}, vs[3] = {v0, v1, v2}, qs[3] = {q0, q1, q2};
    const uint32_t cs[3] = {rgb0, rgb1, rgb2};
    const float inv_uv = 1.0f / 65536.0f;
    for (uint32_t i = 0; i < 3u; ++i) {
        const float rhw = (qs[i] != 0) ? (static_cast<float>(qs[i]) * inv_uv) : 1.0f;
        vb[i * 8u + 0u] = abi::cpu_to_le32(f2u(static_cast<float>(xs[i])));
        vb[i * 8u + 1u] = abi::cpu_to_le32(f2u(static_cast<float>(ys[i])));
        vb[i * 8u + 2u] = abi::cpu_to_le32(f2u(static_cast<float>(zs[i]) / 65535.0f));
        vb[i * 8u + 3u] = abi::cpu_to_le32(f2u(rhw));
        vb[i * 8u + 4u] = abi::cpu_to_le32(cs[i]);
        vb[i * 8u + 5u] = 0u;
        vb[i * 8u + 6u] = abi::cpu_to_le32(f2u(static_cast<float>(us[i]) * inv_uv));
        vb[i * 8u + 7u] = abi::cpu_to_le32(f2u(static_cast<float>(vs[i]) * inv_uv));
    }

    if (!r600_ring_wait_space(d, 384u)) return false;
    r600_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                       1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, vb_mc, 3u * 32u, 32u);
    r600_emit_draw(d, kVgtPrimTriList, 3u);
    r600_ring_commit(d);
    return true;
}

bool r600_hw_draw_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                           uint32_t z_vram_off, bool z_write,
                           uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                           const abi::GpuTexVertex3dZ* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (!d->ring_ready || !verts || tri_count == 0u || pitch_px == 0u || tex_w == 0u || tex_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    const float inv_uv = 1.0f / 65536.0f;
    const uint32_t max_batch = 512u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_batch) ? max_batch : (tri_count - done);
        const uint32_t vcount = batch * 3u;
        volatile uint32_t* vb = nullptr;
        const uint64_t vb_mc = r600_alloc_vb(d, vcount * 32u, &vb);
        for (uint32_t i = 0; i < vcount; ++i) {
            const auto& v = verts[done * 3u + i];
            vb[i * 8u + 0u] = abi::cpu_to_le32(f2u(static_cast<float>(v.x)));
            vb[i * 8u + 1u] = abi::cpu_to_le32(f2u(static_cast<float>(v.y)));
            vb[i * 8u + 2u] = abi::cpu_to_le32(f2u(static_cast<float>(v.z) / 65535.0f));
            vb[i * 8u + 3u] = abi::cpu_to_le32(f2u((v.q != 0) ? (static_cast<float>(v.q) * inv_uv) : 1.0f));
            vb[i * 8u + 4u] = abi::cpu_to_le32(v.rgb);
            vb[i * 8u + 5u] = 0u;
            vb[i * 8u + 6u] = abi::cpu_to_le32(f2u(static_cast<float>(v.u) * inv_uv));
            vb[i * 8u + 7u] = abi::cpu_to_le32(f2u(static_cast<float>(v.v) * inv_uv));
        }
        if (!r600_ring_wait_space(d, 384u)) return false;
        r600_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                           1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, vb_mc, vcount * 32u, 32u);
        r600_emit_draw(d, kVgtPrimTriList, vcount);
        r600_ring_commit(d);
        done += batch;
    }
    return true;
}

bool r600_hw_draw_dual_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                uint32_t z_vram_off, bool z_write,
                                uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                uint32_t tex1_flags,
                                const abi::GpuDualTexVertex3dZ* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (!d->ring_ready || !verts || tri_count == 0u || pitch_px == 0u) return false;
    if (tex0_w == 0u || tex0_h == 0u || tex1_w == 0u || tex1_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex0_vram_off >= d->base.vram_bytes ||
        tex1_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    const float inv_uv = 1.0f / 65536.0f;
    const uint32_t max_batch = 384u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_batch) ? max_batch : (tri_count - done);
        const uint32_t vcount = batch * 3u;
        volatile uint32_t* vb = nullptr;
        const uint64_t vb_mc = r600_alloc_vb(d, vcount * 40u, &vb);
        for (uint32_t i = 0; i < vcount; ++i) {
            const auto& v = verts[done * 3u + i];
            vb[i * 10u + 0u] = abi::cpu_to_le32(f2u(static_cast<float>(v.x)));
            vb[i * 10u + 1u] = abi::cpu_to_le32(f2u(static_cast<float>(v.y)));
            vb[i * 10u + 2u] = abi::cpu_to_le32(f2u(static_cast<float>(v.z) / 65535.0f));
            vb[i * 10u + 3u] = abi::cpu_to_le32(f2u((v.q != 0) ? (static_cast<float>(v.q) * inv_uv) : 1.0f));
            vb[i * 10u + 4u] = abi::cpu_to_le32(v.rgb);
            vb[i * 10u + 5u] = 0u;
            vb[i * 10u + 6u] = abi::cpu_to_le32(f2u(static_cast<float>(v.u0) * inv_uv));
            vb[i * 10u + 7u] = abi::cpu_to_le32(f2u(static_cast<float>(v.v0) * inv_uv));
            vb[i * 10u + 8u] = abi::cpu_to_le32(f2u(static_cast<float>(v.u1) * inv_uv));
            vb[i * 10u + 9u] = abi::cpu_to_le32(f2u(static_cast<float>(v.v1) * inv_uv));
        }
        if (!r600_ring_wait_space(d, 384u)) return false;
        r600_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                           2u, tex0_vram_off, tex0_w, tex0_h,
                           tex1_vram_off, tex1_w, tex1_h, tex1_flags, vb_mc, vcount * 40u, 40u);
        r600_emit_draw(d, kVgtPrimTriList, vcount);
        r600_ring_commit(d);
        done += batch;
    }
    return true;
}

bool r600_hw_draw_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                             uint32_t z_vram_off, bool z_write,
                             uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                             const abi::GpuWarpVtx1F* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (!d->ring_ready || !verts || tri_count == 0u || pitch_px == 0u || tex_w == 0u || tex_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    const uint32_t max_batch = 512u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_batch) ? max_batch : (tri_count - done);
        const uint32_t vcount = batch * 3u;
        const uint32_t total_dw = vcount * 8u;
        volatile uint32_t* vb = nullptr;
        const uint64_t vb_mc = r600_alloc_vb(d, total_dw * 4u, &vb);
        const auto* src = reinterpret_cast<const uint32_t*>(verts + done * 3u);
        for (uint32_t i = 0; i < total_dw; ++i) vb[i] = abi::cpu_to_le32(src[i]);

        if (!r600_ring_wait_space(d, 384u)) return false;
        r600_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                           1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, vb_mc, total_dw * 4u, 32u);
        r600_emit_draw(d, kVgtPrimTriList, vcount);
        r600_ring_commit(d);
        done += batch;
    }
    return true;
}

bool r600_hw_draw_dual_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                  uint32_t z_vram_off, bool z_write,
                                  uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                  uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                  uint32_t tex1_flags,
                                  const abi::GpuWarpVtx2F* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (!d->ring_ready || !verts || tri_count == 0u || pitch_px == 0u) return false;
    if (tex0_w == 0u || tex0_h == 0u || tex1_w == 0u || tex1_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex0_vram_off >= d->base.vram_bytes ||
        tex1_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    const uint32_t max_batch = 384u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_batch) ? max_batch : (tri_count - done);
        const uint32_t vcount = batch * 3u;
        const uint32_t total_dw = vcount * 10u;
        volatile uint32_t* vb = nullptr;
        const uint64_t vb_mc = r600_alloc_vb(d, total_dw * 4u, &vb);
        const auto* src = reinterpret_cast<const uint32_t*>(verts + done * 3u);
        for (uint32_t i = 0; i < total_dw; ++i) vb[i] = abi::cpu_to_le32(src[i]);

        if (!r600_ring_wait_space(d, 384u)) return false;
        r600_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                           2u, tex0_vram_off, tex0_w, tex0_h,
                           tex1_vram_off, tex1_w, tex1_h, tex1_flags, vb_mc, total_dw * 4u, 40u);
        r600_emit_draw(d, kVgtPrimTriList, vcount);
        r600_ring_commit(d);
        done += batch;
    }
    return true;
}

bool r600_hw_upload_tex(FbDev* self, uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                        uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                        const uint32_t* pixels) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (!upload_tex_linear(d->base.pixels, d->base.vram_bytes, tex_vram_off, tex_w, tex_h,
                           x, y, w, h, pixels)) {
        return false;
    }
    if (d->ring_ready && r600_ring_wait_space(d, 8u)) {
        auto emit = [d](uint32_t dw) { r600_ring_emit(d, dw); };
        pm4_surface_sync(emit, kCoherTcActionEna,
                         static_cast<uint32_t>((static_cast<uint64_t>(tex_w) * tex_h * 4u + 255u) >> 8),
                         static_cast<uint32_t>((d->vram_mc_base + tex_vram_off) >> 8));
        r600_ring_commit(d);
    }
    return true;
}

// --- TGSI Fragment Shader -> R600 / R700 VLIW5 Compiler ---
// Register allocation:
//   IN[0]=R0 (COLOR), IN[1]=R2 (UV0), IN[2]=R3 (UV1), IN[3]=R1 (SPEC)
//   TEMP[0..7]=R4..R11, OUT[0]=R12, CONST[n]=kAluSrcConstBase+n
bool r600_map_tgsi_reg(const TgsiReg& reg, uint32_t* out_sel) {
    uint32_t sel = 0u;
    switch (reg.file) {
        case TgsiRegFile::kOut:   sel = 12u; break;
        case TgsiRegFile::kTemp:  sel = 4u + (reg.idx & 7u); break;
        case TgsiRegFile::kIn:
            if (reg.idx == 0u)      sel = 0u;
            else if (reg.idx == 1u) sel = 2u;
            else if (reg.idx == 2u) sel = 3u;
            else                    sel = 1u;
            break;
        case TgsiRegFile::kConst: sel = kAluSrcConstBase + (reg.idx & 0xFFu); break;
        case TgsiRegFile::kSamp:  sel = reg.idx & 15u; break;
        default: return false;
    }
    *out_sel = sel;
    return true;
}

bool r600_hw_create_shader(FbDev* self, uint32_t shader_id, uint32_t stage,
                           const char* tgsi, size_t len) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (stage != 1u || shader_id == 0u || !tgsi || len == 0u || d->shader_va == 0) return false;

    R600ShaderProg p{};
    size_t pos = 0;
    uint32_t emitted = 0u;

    while (pos < len && p.cf_count < R600ShaderProg::kMaxCf - 2u &&
           p.clause_qw < R600ShaderProg::kMaxClauseQw - 8u) {
        size_t nl = pos;
        while (nl < len && tgsi[nl] != '\n') ++nl;
        TgsiInsn ins{};
        const bool ok = tgsi_parse_line(tgsi + pos, nl - pos, &ins);
        pos = (nl < len) ? (nl + 1u) : len;
        if (!ok) continue;

        if (ins.op == TgsiOp::kTex && ins.num_ops >= 3u) {
            uint32_t dst = 0, coord = 0, samp = 0;
            if (r600_map_tgsi_reg(ins.ops[0], &dst) &&
                r600_map_tgsi_reg(ins.ops[1], &coord) &&
                r600_map_tgsi_reg(ins.ops[2], &samp)) {
                p.emit_tex_sample(samp, samp, coord, dst);
                ++emitted;
            }
            continue;
        }

        if (ins.op == TgsiOp::kKil && ins.num_ops >= 1u) {
            uint32_t s0 = 0;
            if (r600_map_tgsi_reg(ins.ops[0], &s0)) {
                const uint32_t st = p.begin_alu();
                p.emit_alu(alu_op2(kAluOp2KillGt, 0u, 0u, kAluSrcZero, 0u, false,
                                   s0, ins.ops[0].swiz[0], ins.ops[0].neg, false, false, true));
                p.end_alu(st);
                ++emitted;
            }
            continue;
        }

        if (ins.op == TgsiOp::kMad && ins.num_ops >= 4u) {
            uint32_t dst = 0, s0 = 0, s1 = 0, s2 = 0;
            if (r600_map_tgsi_reg(ins.ops[0], &dst) &&
                r600_map_tgsi_reg(ins.ops[1], &s0) &&
                r600_map_tgsi_reg(ins.ops[2], &s1) &&
                r600_map_tgsi_reg(ins.ops[3], &s2)) {
                const uint32_t st = p.begin_alu();
                for (uint32_t c = 0; c < 4u; ++c) {
                    p.emit_alu(alu_op3(kAluOp3MulAdd, dst, c,
                                       s0, ins.ops[1].swiz[c], ins.ops[1].neg,
                                       s1, ins.ops[2].swiz[c], ins.ops[2].neg,
                                       s2, ins.ops[3].swiz[c], ins.ops[3].neg,
                                       ins.sat, c == 3u));
                }
                p.end_alu(st);
                ++emitted;
            }
            continue;
        }

        uint32_t op2 = 0xFFFFu;
        bool is_sub = false;
        switch (ins.op) {
            case TgsiOp::kMov: op2 = kAluOp2Mov; break;
            case TgsiOp::kAdd: op2 = kAluOp2Add; break;
            case TgsiOp::kSub: op2 = kAluOp2Add; is_sub = true; break;
            case TgsiOp::kMul: op2 = kAluOp2Mul; break;
            case TgsiOp::kDp3:
            case TgsiOp::kDp4: op2 = kAluOp2Dot4; break;
            case TgsiOp::kMax: op2 = kAluOp2Max; break;
            case TgsiOp::kMin: op2 = kAluOp2Min; break;
            case TgsiOp::kRcp: op2 = kAluOp2Rcp; break;
            case TgsiOp::kRsq: op2 = kAluOp2Rsq; break;
            default: break;
        }
        if (op2 != 0xFFFFu && ins.num_ops >= 2u) {
            uint32_t dst = 0, s0 = 0, s1 = kAluSrcZero;
            if (!r600_map_tgsi_reg(ins.ops[0], &dst)) continue;
            if (!r600_map_tgsi_reg(ins.ops[1], &s0)) continue;
            bool neg1 = false;
            if (ins.num_ops >= 3u) {
                (void)r600_map_tgsi_reg(ins.ops[2], &s1);
                neg1 = ins.ops[2].neg;
            }
            const uint32_t st = p.begin_alu();
            for (uint32_t c = 0; c < 4u; ++c) {
                const bool wmask = ((ins.ops[0].mask >> c) & 1u) != 0u;
                const uint32_t ch1 = (ins.num_ops >= 3u) ? ins.ops[2].swiz[c] : 0u;
                p.emit_alu(alu_op2(op2, dst, c,
                                   s0, ins.ops[1].swiz[c], ins.ops[1].neg,
                                   s1, ch1, is_sub ^ neg1,
                                   wmask, ins.sat, c == 3u));
            }
            p.end_alu(st);
            ++emitted;
        }
    }

    if (emitted == 0u) return false;
    p.emit_cf(cf_export(kExportPixel, 0u, 12u, true, true));

    size_t slot = kMaxR600Shaders;
    for (size_t i = 0; i < kMaxR600Shaders; ++i) {
        if (d->shader_valid[i] && d->shader_ids[i] == shader_id) { slot = i; break; }
        if (!d->shader_valid[i] && slot == kMaxR600Shaders) slot = i;
    }
    if (slot >= kMaxR600Shaders) slot = 0u;
    d->shader_valid[slot] = true;
    d->shader_ids[slot] = shader_id;
    p.upload(d, kShPsTgsiBase + static_cast<uint32_t>(slot) * kShPsTgsiStride);
    if (d->bound_fs_id == shader_id) d->state_dirty = true;
    return true;
}

bool r600_hw_bind_shader(FbDev* self, uint32_t stage, uint32_t shader_id) {
    auto* d = reinterpret_cast<R600Dev*>(self);
    if (stage != 1u) return false;
    d->bound_fs_id = shader_id;
    d->state_dirty = true;
    return true;
}

const char* r600_chip_name(uint16_t dev_id, R600Gen* out_gen) {
    switch (dev_id) {
        case abi::kPciDevAmdR600:
            *out_gen = R600Gen::kR600; return "amd-r600";
        case abi::kPciDevAmdRv610:
        case abi::kPciDevAmdRv610Pro:
            *out_gen = R600Gen::kR600; return "amd-rv610";
        case abi::kPciDevAmdRv630Xt:
        case abi::kPciDevAmdRv630Pro:
            *out_gen = R600Gen::kR600; return "amd-rv630";
        case abi::kPciDevAmdRv670Xt:
        case abi::kPciDevAmdRv670Pro:
            *out_gen = R600Gen::kR600; return "amd-rv670";
        case abi::kPciDevAmdRv620:
            *out_gen = R600Gen::kR600; return "amd-rv620";
        case abi::kPciDevAmdRv635:
            *out_gen = R600Gen::kR600; return "amd-rv635";
        case abi::kPciDevAmdRs780:
        case abi::kPciDevAmdRs780M:
            *out_gen = R600Gen::kR600; return "amd-rs780";
        case abi::kPciDevAmdRs880:
        case abi::kPciDevAmdRs880D:
            *out_gen = R600Gen::kR600; return "amd-rs880";
        case abi::kPciDevAmdRv770Xt:
        case abi::kPciDevAmdRv770Pro:
            *out_gen = R600Gen::kR700; return "amd-rv770";
        case abi::kPciDevAmdRv730Xt:
        case abi::kPciDevAmdRv730Pro:
            *out_gen = R600Gen::kR700; return "amd-rv730";
        case abi::kPciDevAmdRv710:
            *out_gen = R600Gen::kR700; return "amd-rv710";
        case abi::kPciDevAmdRv740:
            *out_gen = R600Gen::kR700; return "amd-rv740";
        default:
            *out_gen = R600Gen::kR600; return "amd-r600";
    }
}

} // namespace

FbDev* probe_amd_r600_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.mmio_va == 0 || pinfo.mmio2_va == 0) return nullptr;

    R600Dev& d = g_r600;
    d = R600Dev{};
    d.mmio = static_cast<uintptr_t>(pinfo.mmio2_va);
    d.ring = &ring;
    d.device_id = pinfo.device;
    d.irq = pinfo.irq;

    const char* name = r600_chip_name(pinfo.device, &d.gen);

    // Determine GPU MC VRAM base address from MC_VM_FB_LOCATION (fallback to BAR0)
    const uint32_t fb_loc = r32(&d, (d.gen == R600Gen::kR700)
                                        ? kRegR700McVmFbLocation
                                        : kRegR600McVmFbLocation);
    if (fb_loc != 0u && fb_loc != 0xFFFFFFFFu) {
        d.vram_mc_base = static_cast<uint64_t>(fb_loc & 0xFFFFu) << 24;
    } else {
        d.vram_mc_base = static_cast<uint64_t>(pinfo.bar0_addr & 0xFFFFFFF0u);
    }

    constexpr size_t kMappedVramBytes = 32u * 1024u * 1024u;
    const size_t avail_vram = (pinfo.bar0_size != 0u && pinfo.bar0_size < kMappedVramBytes)
                                  ? static_cast<size_t>(pinfo.bar0_size)
                                  : kMappedVramBytes;
    if (avail_vram <= kTailReserveBytes) return nullptr;

    const uint32_t tail_base = static_cast<uint32_t>(avail_vram - kTailReserveBytes);
    const uintptr_t vram_va = static_cast<uintptr_t>(pinfo.mmio_va);

    d.base.name        = name;
    d.base.hw_present  = true;
    d.base.hw_2d_accel = true;
    d.base.hw_3d_accel = true;
    d.base.hw_warp1    = true;
    d.base.hw_dual_tex = true;
    d.base.hw_tex16    = true;
    d.base.hw_stencil  = true;
    d.base.hw_cursor   = true;
    d.base.pixels      = reinterpret_cast<volatile uint32_t*>(vram_va);
    d.base.vram_bytes  = tail_base;

    d.vb_vram_off     = tail_base + kVbPoolOffRel;
    d.vb_va           = vram_va + d.vb_vram_off;
    d.shader_vram_off = tail_base + kShaderPoolOffRel;
    d.shader_va       = vram_va + d.shader_vram_off;
    d.mono_vram_off   = tail_base + kMonoScratchRel;
    d.mono_va         = vram_va + d.mono_vram_off;
    d.ring_vram_off   = tail_base + kRingOffRel;
    d.ring_va         = vram_va + d.ring_vram_off;
    d.cursor_vram_off = tail_base + kCursorOffRel;
    d.cursor_va       = vram_va + d.cursor_vram_off;

    d.base.hw_fill_rect            = r600_hw_fill_rect;
    d.base.hw_blit_2d              = r600_hw_blit_2d;
    d.base.hw_blit_mono1bpp        = r600_hw_blit_mono1bpp;
    d.base.hw_set_mode             = r600_hw_set_mode;
    d.base.hw_set_scanout          = r600_hw_set_scanout;
    d.base.hw_wait_idle            = r600_wait_idle;
    d.base.hw_clear_z16            = r600_hw_clear_z16;
    d.base.hw_clear_z24s8          = r600_hw_clear_z24s8;
    d.base.hw_draw_gouraud_tri     = r600_hw_draw_gouraud_tri;
    d.base.hw_draw_tex_tri         = r600_hw_draw_tex_tri;
    d.base.hw_draw_tex_tris        = r600_hw_draw_tex_tris;
    d.base.hw_draw_dual_tex_tris   = r600_hw_draw_dual_tex_tris;
    d.base.hw_draw_tex_tris_f      = r600_hw_draw_tex_tris_f;
    d.base.hw_draw_dual_tex_tris_f = r600_hw_draw_dual_tex_tris_f;
    d.base.hw_upload_tex           = r600_hw_upload_tex;
    d.base.hw_set_3d_state         = r600_hw_set_3d_state;
    d.base.hw_set_alpha_func       = r600_hw_set_alpha_func;
    d.base.hw_set_fog              = r600_hw_set_fog;
    d.base.hw_set_stencil          = r600_hw_set_stencil;
    d.base.hw_set_z_format         = r600_hw_set_z_format;
    d.base.hw_set_tex_meta         = r600_hw_set_tex_meta;
    d.base.hw_create_shader        = r600_hw_create_shader;
    d.base.hw_bind_shader          = r600_hw_bind_shader;
    d.base.hw_cursor_set           = r600_hw_cursor_set;
    d.base.hw_cursor_move          = r600_hw_cursor_move;

    if (pinfo.irq != 0u && pinfo.irq != 0xFFu) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 152)) == 0) {
            d.irq_claimed = true;
        }
    }

    // Allocate DMA page for CP writeback & EOP fence (fallback to VRAM tail scratch)
    uint64_t dma_pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, r600_dma_va_base(), kDmaWbBytes, 0, 153);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&dma_pa);
    if (usr::ring_call(ring, dma_sqe) == 0 && dma_pa != 0 && dma_pa + kDmaWbBytes <= 0x100000000ULL) {
        d.wb_va = r600_dma_va_base();
        d.wb_mc = dma_pa;
    } else {
        d.wb_va = vram_va + tail_base + kWbFallbackRel;
        d.wb_mc = d.vram_mc_base + tail_base + kWbFallbackRel;
    }

    (void)r600_ring_init(&d);
    d.base.hw_2d_accel = d.ring_ready;
    d.base.hw_3d_accel = d.ring_ready;

    // Adopt active BIOS VBE / UEFI GOP 32bpp mode if already configured
    abi::FbBootInfo binfo{};
    if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kDevMap, 0,
                                           reinterpret_cast<uintptr_t>(&binfo),
                                           sizeof(binfo), 6, 111)) == 0 &&
        binfo.present && binfo.width > 0 && binfo.height > 0 && binfo.bpp == 32u) {
        d.base.width    = binfo.width;
        d.base.height   = binfo.height;
        d.base.pitch    = binfo.pitch;
        d.base.bpp      = binfo.bpp;
        d.base.fb_bytes = static_cast<size_t>(binfo.pitch) * binfo.height;
        return &d.base;
    }

    if (!r600_hw_set_mode(&d.base, 1024u, 768u, 32u)) return nullptr;
    return &d.base;
}

} // namespace fb
