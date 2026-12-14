// AMD Radeon GCN (GFX6 SI / GFX7 CIK / GFX8 VI) 2D/3D GPU & DCE Display driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/drm.h"
#include "drivers/common/edid.h"
#include "drivers/common/gpu_util.h"
#include "drivers/common/i2c.h"
#include "drivers/common/pm4.h"
#include "drivers/fb_drv.h"

// Generic AMD GCN driver covering GFX6 (Southern Islands: Tahiti, Pitcairn, Verde, Oland, Hainan),
// GFX7 (Sea Islands / CIK: Bonaire, Hawaii, Kabini / HD 8400E, Kaveri, Mullins), and
// GFX8 (Volcanic Islands / VI: Topaz, Tonga, Fiji, Polaris 10/11/12, Carrizo, Stoney):
// - DCE6 / DCE8 / DCE10-11 Display / KMS (active-pipe detection, modeset, page-flip, vblank,
//   64x64 ARGB8888 HW cursor, and DC_GPIO_DDC1..4 I2C EDID probing)
// - MC_VM_FB_LOCATION VRAM base + bounded HDP coherency flush
// - Safe CP PM4 Ring Buffer probe: only engages GPU command submission if CP microcode is already
//   live and responds to a bounded EOP fence; otherwise gracefully falls back to CPU 2D + sw_rast 3D
// - Full GCN ISA Shader Encoder (SOPP, SOP1, VOP1, VOP2, VINTRP, MUBUF, MIMG, EXP) + TGSI PS compiler
// - 2D Acceleration via CP_DMA / DMA_DATA + 3D-quad blits, and full GCN 3D pipeline (CB/DB/PA/SC/SPI/SX/VGT)
//
// BAR0 (pinfo.mmio_va)  = linear VRAM aperture (up to 32 MiB mapped).
// BAR5 (CIK/VI) or BAR2 (SI) (pinfo.mmio2_va) = 256 KiB MMIO register aperture.

namespace fb {
namespace {

// --- GCN Architecture Generation ---
enum class GcnGen : uint8_t {
    kSi  = 0, // GFX6: Southern Islands (DCE6)
    kCik = 1, // GFX7: Sea Islands / CIK (DCE8) - Bonaire, Hawaii, Kabini, Kaveri, Mullins
    kVi  = 2, // GFX8: Volcanic Islands / VI (DCE10-11) - Tonga, Fiji, Polaris, Carrizo, Stoney
};

// --- MMIO Register Byte Offsets (BAR5 on CIK/VI, BAR2 on SI) ---
// VGA / MC / HDP / SRBM
constexpr uintptr_t kRegVgaRenderControl        = 0x0300;
constexpr uintptr_t kRegVgaHdpControl           = 0x0328;
constexpr uintptr_t kRegD1VgaControl            = 0x0330;
constexpr uintptr_t kRegMcVmFbLocation          = 0x2024;
constexpr uintptr_t kRegMcVmSysAperLow          = 0x2034; // mmMC_VM_SYSTEM_APERTURE_LOW_ADDR = 0x080D * 4
constexpr uintptr_t kRegMcVmSysAperHigh         = 0x2038; // mmMC_VM_SYSTEM_APERTURE_HIGH_ADDR = 0x080E * 4
constexpr uintptr_t kRegMcVmSysAperDefault      = 0x203C; // mmMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR = 0x080F * 4
constexpr uintptr_t kRegHdpNonsurfaceBase       = 0x2C04;
constexpr uintptr_t kRegHdpMemCoherencyFlush    = 0x5480;
constexpr uintptr_t kRegHdpRegCoherencyFlush    = 0x54A0;

// DCE6 / DCE8 / DCE10-11 DDC GPIO Bit-Bang Registers (DDC1..DDC4, stride 0x10)
constexpr uintptr_t kRegDcGpioDdc1Mask          = 0x64B0;
constexpr uintptr_t kRegDcGpioDdc1A             = 0x64B4;
constexpr uintptr_t kRegDcGpioDdc1En            = 0x64B8;
constexpr uintptr_t kRegDcGpioDdc1Y             = 0x64BC;
constexpr uintptr_t kDdcPortStride              = 0x0010;
constexpr uint32_t  kDdcClkBit                  = 1u << 0;
constexpr uint32_t  kDdcDataBit                 = 1u << 8;

// DCE6 / DCE8 / DCE10-11 Display Engine (CRTC0 base; CRTC0..5 stride = 0x0C00)
constexpr uintptr_t kDcePipeStride              = 0x0C00;
constexpr uint32_t  kMaxDcePipes                = 6u;

constexpr uintptr_t kRegGrphEnable              = 0x6800;
constexpr uintptr_t kRegGrphControl             = 0x6804;
constexpr uintptr_t kRegGrphSwapCntl            = 0x680C;
constexpr uintptr_t kRegGrphPrimaryAddr         = 0x6810;
constexpr uintptr_t kRegGrphSecondaryAddr       = 0x6814;
constexpr uintptr_t kRegGrphPitch               = 0x6818;
constexpr uintptr_t kRegGrphPrimaryAddrHi       = 0x681C;
constexpr uintptr_t kRegGrphSecondaryAddrHi     = 0x6820;
constexpr uintptr_t kRegGrphSurfOffX            = 0x6824;
constexpr uintptr_t kRegGrphSurfOffY            = 0x6828;
constexpr uintptr_t kRegGrphXStart              = 0x682C;
constexpr uintptr_t kRegGrphYStart              = 0x6830;
constexpr uintptr_t kRegGrphXEnd                = 0x6834;
constexpr uintptr_t kRegGrphYEnd                = 0x6838;
constexpr uintptr_t kRegGrphUpdate              = 0x6844;
constexpr uintptr_t kRegGrphFlipControl         = 0x6848;

constexpr uintptr_t kRegCurControl              = 0x6998;
constexpr uintptr_t kRegCurSurfaceAddr          = 0x699C;
constexpr uintptr_t kRegCurSize                 = 0x69A0;
constexpr uintptr_t kRegCurSurfaceAddrHi        = 0x69A4;
constexpr uintptr_t kRegCurPosition             = 0x69A8;
constexpr uintptr_t kRegCurHotSpot              = 0x69AC;
constexpr uintptr_t kRegCurUpdate               = 0x69B4;

constexpr uintptr_t kRegDesktopHeight           = 0x6B04;
constexpr uintptr_t kRegViewportStart           = 0x6D70;
constexpr uintptr_t kRegViewportSize            = 0x6D74;

constexpr uintptr_t kRegCrtcHTotal              = 0x6E00;
constexpr uintptr_t kRegCrtcHBlankStartEnd      = 0x6E04;
constexpr uintptr_t kRegCrtcHSyncA              = 0x6E08;
constexpr uintptr_t kRegCrtcHSyncACntl          = 0x6E0C;
constexpr uintptr_t kRegCrtcVTotal              = 0x6E20;
constexpr uintptr_t kRegCrtcVBlankStartEnd      = 0x6E24;
constexpr uintptr_t kRegCrtcVSyncA              = 0x6E28;
constexpr uintptr_t kRegCrtcVSyncACntl          = 0x6E2C;
constexpr uintptr_t kRegCrtcControl             = 0x6E80;
constexpr uintptr_t kRegCrtcBlankControl        = 0x6E84;
constexpr uintptr_t kRegCrtcInterlaceCntl       = 0x6E88;
constexpr uintptr_t kRegCrtcStatus              = 0x6E9C;
constexpr uintptr_t kRegCrtcStatusPosition      = 0x6EA0;
constexpr uintptr_t kRegCrtcUpdateLock          = 0x6ED4;
constexpr uintptr_t kRegCrtcMasterUpdateLock    = 0x6EF4;

// GRBM & Command Processor (CP)
constexpr uintptr_t kRegGrbmStatus              = 0x8010;
constexpr uintptr_t kRegGrbmSoftReset           = 0x8020; // mmGRBM_SOFT_RESET = 0x2008 * 4
constexpr uintptr_t kRegCpStat                  = 0x8680; // mmCP_STAT = 0x21A0 * 4
constexpr uintptr_t kRegSiCpMeCntl              = 0x86D8;
constexpr uintptr_t kRegCpRb0Rptr               = 0x8700;
constexpr uintptr_t kRegCpRb0Base               = 0xC100;
constexpr uintptr_t kRegCpRb0Cntl               = 0xC104;
constexpr uintptr_t kRegCpRb0RptrAddr           = 0xC10C;
constexpr uintptr_t kRegCpRb0RptrAddrHi         = 0xC110;
constexpr uintptr_t kRegCpRb0Wptr               = 0xC114;
constexpr uintptr_t kRegCpRbVmid                = 0xC144;
constexpr uintptr_t kRegCpPfpUcodeAddr          = 0xC150; // mmCP_PFP_UCODE_ADDR = 0x3054 * 4
constexpr uintptr_t kRegCpPfpUcodeData          = 0xC154; // mmCP_PFP_UCODE_DATA = 0x3055 * 4
constexpr uintptr_t kRegCpMeRamRaddr            = 0xC158; // mmCP_ME_RAM_RADDR   = 0x3056 * 4
constexpr uintptr_t kRegCpMeRamWaddr            = 0xC15C; // mmCP_ME_RAM_WADDR   = 0x3057 * 4
constexpr uintptr_t kRegCpMeRamData             = 0xC160; // mmCP_ME_RAM_DATA    = 0x3058 * 4
constexpr uintptr_t kRegCpCeUcodeAddr           = 0xC168; // mmCP_CE_UCODE_ADDR  = 0x305A * 4
constexpr uintptr_t kRegCpCeUcodeData           = 0xC16C; // mmCP_CE_UCODE_DATA  = 0x305B * 4
constexpr uintptr_t kRegScratchUmsk             = 0x8500;
constexpr uintptr_t kRegCpSemWaitTimer          = 0x85BC;
constexpr uintptr_t kRegCpSemIncompleteTimer    = 0x85C8;
constexpr uintptr_t kRegCpRbWptrDelay           = 0x8704;
constexpr uintptr_t kRegCikCpMeCntl             = 0x86D8; // mmCP_ME_CNTL = 0x21B6 * 4 on SI/CIK/VI
constexpr uintptr_t kRegCpMeqThresholds         = 0xC1E8; // mmCP_MEQ_THRESHOLDS = 0x307A * 4
constexpr uintptr_t kRegCpDebug                 = 0xC1FC; // mmCP_DEBUG = 0x307F * 4

constexpr uint32_t  kCpHaltMask                 = (1u << 24) | (1u << 26) | (1u << 28); // CE | PFP | ME (0x15000000)

// Config / UConfig Registers
constexpr uint32_t  kCfgSiVgtPrimitiveType      = 0x08958u;
constexpr uint32_t  kUcfgCikVgtPrimitiveType    = 0x30908u;

// SH Registers (SET_SH_REG base 0x0B000; LO/HI/RSRC1/RSRC2 are consecutive)
constexpr uint32_t  kShSpiPgmRsrc3Ps            = 0x0B01Cu; // CIK/VI CU_EN for PS
constexpr uint32_t  kShSpiPgmLoPs               = 0x0B020u;
constexpr uint32_t  kShSpiUserDataPs0           = 0x0B030u; // 16 SGPR user data regs (0xB030..0xB06C)

constexpr uint32_t  kShSpiPgmRsrc3Vs            = 0x0B118u; // CIK/VI CU_EN for VS
constexpr uint32_t  kShSpiPgmLoVs               = 0x0B120u;
constexpr uint32_t  kShSpiUserDataVs0           = 0x0B130u; // 16 SGPR user data regs (0xB130..0xB16C)

// Context Registers (SET_CONTEXT_REG base 0x28000)
constexpr uint32_t  kCtxDbRenderControl         = 0x28000u;
constexpr uint32_t  kCtxDbCountControl          = 0x28004u;
constexpr uint32_t  kCtxDbDepthView             = 0x28008u;
constexpr uint32_t  kCtxDbRenderOverride        = 0x2800Cu;
constexpr uint32_t  kCtxPaScScreenScissorTl     = 0x28030u;
constexpr uint32_t  kCtxPaScScreenScissorBr     = 0x28034u;
constexpr uint32_t  kCtxDbZInfo                 = 0x28040u;
constexpr uint32_t  kCtxDbStencilInfo           = 0x28044u;
constexpr uint32_t  kCtxDbZReadBase             = 0x28048u;
constexpr uint32_t  kCtxDbStencilReadBase       = 0x2804Cu;
constexpr uint32_t  kCtxDbZWriteBase            = 0x28050u;
constexpr uint32_t  kCtxDbStencilWriteBase      = 0x28054u;
constexpr uint32_t  kCtxDbDepthSize             = 0x28058u;
constexpr uint32_t  kCtxDbDepthSlice            = 0x2805Cu;

constexpr uint32_t  kCtxPaScWindowOffset        = 0x28200u;
constexpr uint32_t  kCtxPaScWindowScissorTl     = 0x28204u;
constexpr uint32_t  kCtxPaScWindowScissorBr     = 0x28208u;
constexpr uint32_t  kCtxPaScCliprectRule        = 0x2820Cu;
constexpr uint32_t  kCtxPaScEdgerule            = 0x28230u;
constexpr uint32_t  kCtxPaSuHwScreenOffset      = 0x28234u;
constexpr uint32_t  kCtxCbTargetMask            = 0x28238u;
constexpr uint32_t  kCtxCbShaderMask            = 0x2823Cu;
constexpr uint32_t  kCtxPaScGenericScissorTl    = 0x28240u;
constexpr uint32_t  kCtxPaScGenericScissorBr    = 0x28244u;
constexpr uint32_t  kCtxPaScVportScissor0Tl     = 0x28250u;
constexpr uint32_t  kCtxPaScVportScissor0Br     = 0x28254u;
constexpr uint32_t  kCtxPaScVportZmin0          = 0x282D0u;
constexpr uint32_t  kCtxPaScVportZmax0          = 0x282D4u;

constexpr uint32_t  kCtxVgtMaxVtxIndx           = 0x28400u;
constexpr uint32_t  kCtxVgtMinVtxIndx           = 0x28404u;
constexpr uint32_t  kCtxVgtIndxOffset           = 0x28408u;
constexpr uint32_t  kCtxDbStencilControl        = 0x2842Cu;
constexpr uint32_t  kCtxDbStencilRefMask        = 0x28430u;
constexpr uint32_t  kCtxDbStencilRefMaskBf      = 0x28434u;
constexpr uint32_t  kCtxPaClVportXscale0        = 0x2843Cu;
constexpr uint32_t  kCtxPaClVportXoffset0       = 0x28440u;
constexpr uint32_t  kCtxPaClVportYscale0        = 0x28444u;
constexpr uint32_t  kCtxPaClVportYoffset0       = 0x28448u;
constexpr uint32_t  kCtxPaClVportZscale0        = 0x2844Cu;
constexpr uint32_t  kCtxPaClVportZoffset0       = 0x28450u;

constexpr uint32_t  kCtxSpiPsInputCntl0         = 0x28644u;
constexpr uint32_t  kCtxSpiVsOutConfig          = 0x286C4u;
constexpr uint32_t  kCtxSpiPsInputEna           = 0x286CCu;
constexpr uint32_t  kCtxSpiPsInputAddr          = 0x286D0u;
constexpr uint32_t  kCtxSpiPsInControl          = 0x286D8u;
constexpr uint32_t  kCtxSpiBarycCntl            = 0x286E0u;
constexpr uint32_t  kCtxSpiShaderPosFormat      = 0x2870Cu;
constexpr uint32_t  kCtxSpiShaderZFormat        = 0x28710u;
constexpr uint32_t  kCtxSpiShaderColFormat      = 0x28714u;
constexpr uint32_t  kCtxCbBlend0Control         = 0x28780u;
constexpr uint32_t  kCtxDbDepthControl          = 0x28800u;
constexpr uint32_t  kCtxCbColorControl          = 0x28808u;
constexpr uint32_t  kCtxPaClClipCntl            = 0x28810u;
constexpr uint32_t  kCtxPaSuScModeCntl          = 0x28814u;
constexpr uint32_t  kCtxPaClVteCntl             = 0x28818u;
constexpr uint32_t  kCtxPaSuVtxCntl             = 0x28BE4u;

constexpr uint32_t  kCtxDbEqaa                  = 0x28804u;
constexpr uint32_t  kCtxDbShaderControl         = 0x2880Cu;
constexpr uint32_t  kCtxPaClVsOutCntl           = 0x2881Cu;
constexpr uint32_t  kCtxPaScModeCntl0           = 0x28A48u;
constexpr uint32_t  kCtxPaScModeCntl1           = 0x28A4Cu;
constexpr uint32_t  kCtxVgtPrimitiveIdEn        = 0x28A84u;
constexpr uint32_t  kCtxVgtShaderStagesEn       = 0x28B54u;
constexpr uint32_t  kCtxPaScAaConfig            = 0x28BE0u;
constexpr uint32_t  kCtxPaScAaMaskX0Y0X1Y0      = 0x28C38u;
constexpr uint32_t  kCtxPaScAaMaskX0Y1X1Y1      = 0x28C3Cu;
constexpr uint32_t  kCtxVgtVertexReuseBlockCntl = 0x28C58u;
constexpr uint32_t  kCtxVgtOutDeallocCntl       = 0x28C5Cu;
constexpr uint32_t  kCtxCbColor0Base            = 0x28C60u;
constexpr uint32_t  kCtxCbColor0Pitch           = 0x28C64u;
constexpr uint32_t  kCtxCbColor0Slice           = 0x28C68u;
constexpr uint32_t  kCtxCbColor0View            = 0x28C6Cu;
constexpr uint32_t  kCtxCbColor0Info            = 0x28C70u;
constexpr uint32_t  kCtxCbColor0Attrib          = 0x28C74u;

// Coherency bits for SURFACE_SYNC / ACQUIRE_MEM
constexpr uint32_t  kCoherTcActionEna           = 1u << 23;
constexpr uint32_t  kCoherTcl1ActionEna         = 1u << 22;
constexpr uint32_t  kCoherCbActionEna           = 1u << 25;
constexpr uint32_t  kCoherDbActionEna           = 1u << 26;
constexpr uint32_t  kCoherShKcActionEna         = 1u << 27;
constexpr uint32_t  kCoherShIcActionEna         = 1u << 29;
constexpr uint32_t  kCoherCb0DestBaseEna        = 1u << 6;
constexpr uint32_t  kCoherDbDestBaseEna         = 1u << 14;
constexpr uint32_t  kCoherAll                   = kCoherTcActionEna | kCoherTcl1ActionEna |
                                                  kCoherCbActionEna | kCoherDbActionEna |
                                                  kCoherShKcActionEna | kCoherShIcActionEna |
                                                  kCoherCb0DestBaseEna | kCoherDbDestBaseEna;

// EOP Event Types
constexpr uint32_t  kEventBottomOfPipeTs        = 40u;
constexpr uint32_t  kEventIdxEop                = 5u;
constexpr uint32_t  kPm4WriteData               = 0x37u;

// VGT Primitive Types
constexpr uint32_t  kVgtPrimTriList             = 4u;

// GCN CB / Texture / Buffer Data Formats
constexpr uint32_t  kGcnCbFmt8_8_8_8            = 10u; // COLOR_8_8_8_8
constexpr uint32_t  kGcnImgFmt8_8_8_8           = 10u; // IMG_DATA_FORMAT_8_8_8_8
constexpr uint32_t  kGcnImgFmt5_6_5             = 16u; // IMG_DATA_FORMAT_5_6_5
constexpr uint32_t  kGcnImgFmt1_5_5_5           = 17u; // IMG_DATA_FORMAT_1_5_5_5
constexpr uint32_t  kGcnImgFmt4_4_4_4           = 19u; // IMG_DATA_FORMAT_4_4_4_4
constexpr uint32_t  kGcnImgNumUnorm             = 0u;  // IMG_NUM_FORMAT_UNORM
constexpr uint32_t  kGcnBufFmt32_32_32_32       = 14u; // BUF_DATA_FORMAT_32_32_32_32
constexpr uint32_t  kGcnBufNumFloat             = 7u;  // BUF_NUM_FORMAT_FLOAT
constexpr uint32_t  kGcnDepthFmt16              = 1u;  // Z_16

// Compare / Blend / Stencil enums (matching GCN hardware encodings)
constexpr uint32_t  kGcnCmpNever                = 0u;
constexpr uint32_t  kGcnCmpLess                 = 1u;
constexpr uint32_t  kGcnCmpEqual                = 2u;
constexpr uint32_t  kGcnCmpLEqual               = 3u;
constexpr uint32_t  kGcnCmpGreater              = 4u;
constexpr uint32_t  kGcnCmpNotEqual             = 5u;
constexpr uint32_t  kGcnCmpGEqual               = 6u;
constexpr uint32_t  kGcnCmpAlways               = 7u;

constexpr uint32_t  kGcnBlendZero               = 0u;
constexpr uint32_t  kGcnBlendOne                = 1u;
constexpr uint32_t  kGcnBlendSrcColor           = 2u;
constexpr uint32_t  kGcnBlendOneMinusSrcCol     = 3u;
constexpr uint32_t  kGcnBlendSrcAlpha           = 4u;
constexpr uint32_t  kGcnBlendOneMinusSrcA       = 5u;
constexpr uint32_t  kGcnBlendDstAlpha           = 6u;
constexpr uint32_t  kGcnBlendOneMinusDstA       = 7u;
constexpr uint32_t  kGcnBlendDstColor           = 8u;
constexpr uint32_t  kGcnBlendOneMinusDstCol     = 9u;

constexpr uint32_t  kGcnStencilKeep             = 0u;
constexpr uint32_t  kGcnStencilZero             = 1u;
constexpr uint32_t  kGcnStencilReplace          = 3u; // STENCIL_REPLACE_TEST (2 = STENCIL_ONES)
constexpr uint32_t  kGcnStencilIncrClamp        = 5u; // STENCIL_ADD_CLAMP
constexpr uint32_t  kGcnStencilDecrClamp        = 6u; // STENCIL_SUB_CLAMP
constexpr uint32_t  kGcnStencilInvert           = 7u; // STENCIL_INVERT
constexpr uint32_t  kGcnStencilIncrWrap         = 8u; // STENCIL_ADD_WRAP
constexpr uint32_t  kGcnStencilDecrWrap         = 9u; // STENCIL_SUB_WRAP

// --- VRAM Reserved Tail Layout (top 512 KiB of mapped VRAM) ---
// [tail + 0x00000 .. +0x20000): 128 KiB Dynamic Vertex Buffer Pool
// [tail + 0x20000 .. +0x40000): 128 KiB GCN ISA Shader Pool (256-byte aligned)
// [tail + 0x40000 .. +0x60000): 128 KiB Mono 1bpp Scratch Texture Buffer
// [tail + 0x60000 .. +0x68000):  32 KiB CP PM4 Ring Buffer (8192 dwords)
// [tail + 0x68000 .. +0x6C000):  16 KiB 64x64 ARGB8888 HW Cursor Surface
// [tail + 0x6C000 .. +0x70000):  16 KiB Fallback WB/Fence Scratch Page
constexpr uint32_t  kTailReserveBytes           = 512u * 1024u;
constexpr uint32_t  kVbPoolOffRel               = 0x00000u;
constexpr uint32_t  kVbPoolBytes                = 128u * 1024u;
constexpr uint32_t  kShaderPoolOffRel           = 0x20000u;
constexpr uint32_t  kMonoScratchRel             = 0x40000u;
constexpr uint32_t  kMonoScratchBytes           = 128u * 1024u;
constexpr uint32_t  kRingOffRel                 = 0x60000u;
constexpr uint32_t  kRingBytes                  = 32u * 1024u;
constexpr uint32_t  kRingDwords                 = kRingBytes >> 2;
constexpr uint32_t  kRingMaskDw                 = kRingDwords - 1u;
constexpr uint32_t  kCursorOffRel               = 0x68000u;
constexpr uint32_t  kWbFallbackRel              = 0x6C000u;

// Shader Pool Offsets (256-byte aligned for SPI_SHADER_PGM_LO_*)
constexpr uint32_t  kShVsGouraud                = 0x0000u;
constexpr uint32_t  kShVsTex1                   = 0x0400u;
constexpr uint32_t  kShVsTex2                   = 0x0800u;
constexpr uint32_t  kShPsSolid                  = 0x0C00u;
constexpr uint32_t  kShPsBlit2d                 = 0x1000u;
constexpr uint32_t  kShPsDyn3d                  = 0x1400u; // 2 KiB dynamic 3D PS
constexpr uint32_t  kShPsTgsiBase               = 0x2000u; // 16 x 2 KiB compiled TGSI PS
constexpr uint32_t  kShPsTgsiStride             = 0x0800u;
constexpr size_t    kMaxGcnShaders              = 16u;

// CP writeback & EOP fence indices (in VRAM tail scratch)
constexpr uint32_t  kWbRptrIdx                  = 0u;
constexpr uint32_t  kWbFenceIdx                 = 16u;

uintptr_t gcn_dma_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x00000010002C0000ULL;
#elif defined(__i386__)
    return 0x20100000U;
#else
    return 0x102C0000U;
#endif
}

struct GcnDev {
    FbDev        base{};
    uintptr_t    mmio = 0;
    abi::IoRing* ring = nullptr;
    GcnGen       gen = GcnGen::kCik;
    uint16_t     device_id = 0;
    uint8_t      irq = 0;
    bool         irq_claimed = false;

    // Active DCE CRTC pipe byte offset (0, 0x0C00, 0x1800, ...)
    uintptr_t    crtc_off = 0;
    // GPU MC VRAM base address (from MC_VM_FB_LOCATION)
    uint64_t     vram_mc_base = 0;

    // Reserved VRAM tail offsets & CPU VAs
    uint32_t     vb_vram_off = 0;
    uint32_t     last_z_clear_off = 0xFFFFFFFFu;
    uint32_t     last_z_clear_h = 0u;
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
    uint32_t     alpha_func = 4u;
    uint8_t      alpha_ref = 128u;
    bool         fog_enabled = false;
    uint32_t     fog_rgb = 0;
    uint32_t     stencil_func = 7u;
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
    uint32_t     shader_ids[kMaxGcnShaders]{};
    bool         shader_valid[kMaxGcnShaders]{};
    uint32_t     bound_fs_id = 0u;
};

GcnDev g_gcn{};

inline uint32_t r32(const GcnDev* d, uintptr_t reg) { return mmio_r32(d->mmio, reg); }
inline void     w32(const GcnDev* d, uintptr_t reg, uint32_t v) { mmio_w32(d->mmio, reg, v); }

// --- Bounded HDP Coherency Flush ---
void gcn_hdp_flush(const GcnDev* d) {
    asm volatile("" ::: "memory");
    w32(d, kRegHdpMemCoherencyFlush, 0u);
    for (uint32_t i = 0; i < 1000u; ++i) {
        const uint32_t v = r32(d, kRegHdpMemCoherencyFlush);
        if (v == 0u || v == 0xFFFFFFFFu) break;
        asm volatile("" ::: "memory");
    }
    (void)r32(d, kRegHdpRegCoherencyFlush);
    (void)r32(d, kRegHdpNonsurfaceBase);
}

// --- Clear Framebuffer VRAM (prevent stale VRAM garbage on modeset) ---
void gcn_clear_vram(GcnDev* d, uint32_t vram_off, uint32_t pitch_px, uint32_t width, uint32_t height) {
    if (!d->base.pixels || pitch_px == 0u || width == 0u || height == 0u) return;
    const size_t need = static_cast<size_t>(vram_off) + static_cast<size_t>(pitch_px) * height * 4u;
    if (need > d->base.vram_bytes) return;
    auto* dst = reinterpret_cast<volatile uint32_t*>(
        reinterpret_cast<uintptr_t>(d->base.pixels) + vram_off);
    for (uint32_t y = 0; y < height; ++y) {
        volatile uint32_t* row = dst + static_cast<size_t>(y) * pitch_px;
        for (uint32_t x = 0; x < width; ++x) row[x] = 0u;
    }
    gcn_hdp_flush(d);
}

// --- GCN ISA Shader Encoder (GFX6 SI / GFX7 CIK / GFX8 VI) ---
struct GcnShaderProg {
    static constexpr uint32_t kMaxDwords = 512u;
    uint32_t code[kMaxDwords]{};
    uint32_t count = 0u;
    GcnGen   gen = GcnGen::kCik;

    void emit(uint32_t dw) {
        if (count < kMaxDwords) code[count++] = dw;
    }

    // SOPP (32-bit): 1011 1111 1 | OP[6:0] | SIMM16[15:0]
    void s_nop(uint16_t cnt = 0u) { emit(0xBF800000u | (0u << 16) | cnt); }
    void s_endpgm()               { emit(0xBF810000u); }
    void s_waitcnt(uint8_t vmcnt, uint8_t expcnt, uint8_t lgkmcnt) {
        const uint16_t imm = static_cast<uint16_t>((vmcnt & 0xFu) |
                                                   ((expcnt & 0x7u) << 4) |
                                                   ((lgkmcnt & 0xFu) << 8));
        emit(0xBF8C0000u | imm);
    }

    // SOP1 (32-bit): 1011 1110 1 | SDST[6:0] | OP[7:0] | SSRC0[7:0]
    void s_mov_b32(uint8_t sdst, uint8_t ssrc0) {
        const uint32_t op = (gen == GcnGen::kVi) ? 0u : 3u;
        emit(0xBE800000u | ((sdst & 0x7Fu) << 16) | (op << 8) | ssrc0);
    }
    void s_mov_b64(uint8_t sdst, uint8_t ssrc0) {
        const uint32_t op = (gen == GcnGen::kVi) ? 1u : 4u;
        emit(0xBE800000u | ((sdst & 0x7Fu) << 16) | (op << 8) | ssrc0);
    }
    void s_wqm_b64(uint8_t sdst, uint8_t ssrc0) {
        const uint32_t op = (gen == GcnGen::kVi) ? 7u : 10u;
        emit(0xBE800000u | ((sdst & 0x7Fu) << 16) | (op << 8) | ssrc0);
    }
    // SOP2: s_and_b64 sdst, ssrc0, ssrc1 (op = 15 on SI/CIK, 13 on VI)
    void s_and_b64(uint8_t sdst, uint8_t ssrc0, uint8_t ssrc1) {
        const uint32_t op = (gen == GcnGen::kVi) ? 13u : 15u;
        emit(0x80000000u | ((op & 0x7Fu) << 23) | ((sdst & 0x7Fu) << 16) |
             ((ssrc1 & 0xFFu) << 8) | (ssrc0 & 0xFFu));
    }
    // SMRD (SI/CIK 32-bit) / SMEM (VI 64-bit): s_load_dwordx4 (op=2) / s_load_dwordx8 (op=3)
    void s_load_dwords(uint8_t op_si_cik, uint8_t sdst, uint8_t sbase_sgpr, uint8_t imm_dw) {
        if (gen == GcnGen::kVi) {
            const uint32_t op_vi = (op_si_cik == 3u) ? 3u : 2u;
            emit(0xC0000000u | (op_vi << 18) | (1u << 17) |
                 ((sdst & 0x7Fu) << 6) | ((sbase_sgpr >> 1) & 0x3Fu));
            emit(static_cast<uint32_t>(imm_dw) * 4u);
        } else {
            emit(0xC0000000u | (static_cast<uint32_t>(op_si_cik & 0x1Fu) << 22) |
                 ((sdst & 0x7Fu) << 15) | (((sbase_sgpr >> 1) & 0x3Fu) << 9) |
                 (1u << 8) | imm_dw);
        }
    }
    // VOPC (32-bit): v_cmp_OP_f32 vcc, src0, vsrc1
    void v_cmp_f32(uint8_t op, uint16_t src0, uint8_t vsrc1) {
        const uint32_t op_enc = (gen == GcnGen::kVi) ? (0x40u + op) : op;
        emit(0x7C000000u | ((op_enc & 0xFFu) << 17) |
             (static_cast<uint32_t>(vsrc1) << 9) | (src0 & 0x1FFu));
    }

    // VOP1 (32-bit): 0111 111 | VDST[7:0] | OP[7:0] | SRC0[8:0]
    // SRC0: 0..103=SGPR, 128=0.0, 242=1.0, 256..511=VGPR0..255
    void v_mov_b32(uint8_t vdst, uint16_t src0) {
        emit(0x7E000000u | (static_cast<uint32_t>(vdst) << 17) | (1u << 9) | (src0 & 0x1FFu));
    }
    void v_cvt_f32_u32(uint8_t vdst, uint16_t src0) {
        const uint32_t op = (gen == GcnGen::kVi) ? 6u : 6u;
        emit(0x7E000000u | (static_cast<uint32_t>(vdst) << 17) | (op << 9) | (src0 & 0x1FFu));
    }
    void v_rcp_f32(uint8_t vdst, uint16_t src0) {
        const uint32_t op = (gen == GcnGen::kVi) ? 34u : 42u;
        emit(0x7E000000u | (static_cast<uint32_t>(vdst) << 17) | (op << 9) | (src0 & 0x1FFu));
    }
    void v_rsq_f32(uint8_t vdst, uint16_t src0) {
        const uint32_t op = (gen == GcnGen::kVi) ? 36u : 46u;
        emit(0x7E000000u | (static_cast<uint32_t>(vdst) << 17) | (op << 9) | (src0 & 0x1FFu));
    }

    // VOP2 (32-bit): 0 | OP[5:0] | VDST[7:0] | VSRC1[7:0] | SRC0[8:0]
    void vop2(uint32_t op_si_cik, uint32_t op_vi, uint8_t vdst, uint16_t src0, uint8_t vsrc1) {
        const uint32_t op = (gen == GcnGen::kVi) ? op_vi : op_si_cik;
        emit(((op & 0x3Fu) << 25) | (static_cast<uint32_t>(vdst) << 17) |
             (static_cast<uint32_t>(vsrc1) << 9) | (src0 & 0x1FFu));
    }
    void v_add_f32(uint8_t d, uint16_t s0, uint8_t v1) { vop2(3u,  1u,  d, s0, v1); }
    void v_sub_f32(uint8_t d, uint16_t s0, uint8_t v1) { vop2(4u,  2u,  d, s0, v1); }
    void v_mul_f32(uint8_t d, uint16_t s0, uint8_t v1) { vop2(8u,  5u,  d, s0, v1); }
    void v_min_f32(uint8_t d, uint16_t s0, uint8_t v1) { vop2(15u, 10u, d, s0, v1); }
    void v_max_f32(uint8_t d, uint16_t s0, uint8_t v1) { vop2(16u, 11u, d, s0, v1); }
    void v_mac_f32(uint8_t d, uint16_t s0, uint8_t v1) { vop2(31u, 22u, d, s0, v1); }
    void v_and_b32(uint8_t d, uint16_t s0, uint8_t v1) { vop2(27u, 19u, d, s0, v1); }

    // VINTRP (32-bit): PS attribute interpolation using barycentric (I, J) in VGPRs
    void v_interp(uint32_t op, uint8_t vdst, uint8_t vsrc, uint8_t attr, uint8_t chan) {
        const uint32_t prefix = (gen == GcnGen::kVi) ? 0xD4000000u : 0xC8000000u;
        emit(prefix | (static_cast<uint32_t>(vdst) << 18) | ((op & 3u) << 16) |
             ((attr & 0x3Fu) << 10) | ((chan & 3u) << 8) | vsrc);
    }
    void v_interp_attr4(uint8_t dst_base, uint8_t attr, uint8_t v_i, uint8_t v_j) {
        for (uint8_t c = 0; c < 4u; ++c) {
            v_interp(0u, static_cast<uint8_t>(dst_base + c), v_i, attr, c); // P1
            v_interp(1u, static_cast<uint8_t>(dst_base + c), v_j, attr, c); // P2
        }
    }

    // MUBUF (64-bit): Buffer load/store (vertex fetch / debug store)
    void mubuf_load(uint32_t op, uint8_t vdata, uint8_t vaddr, uint8_t srsrc_sgpr,
                    uint16_t offset, bool idxen, bool offen, bool glc = false) {
        const uint32_t w0 = 0xE0000000u | ((op & 0x7Fu) << 18) |
                            (glc ? (1u << 14) : 0u) |
                            (idxen ? (1u << 13) : 0u) | (offen ? (1u << 12) : 0u) |
                            (offset & 0xFFFu);
        const uint32_t w1 = vaddr | (static_cast<uint32_t>(vdata) << 8) |
                            (((srsrc_sgpr >> 2) & 0x1Fu) << 16) | (128u << 24); // soffset = 0
        emit(w0);
        emit(w1);
    }

    // MIMG (64-bit): Image/texture sample (IMAGE_SAMPLE = 32)
    void mimg_sample(uint8_t vdata, uint8_t vaddr, uint8_t srsrc_sgpr, uint8_t ssamp_sgpr,
                     uint8_t dmask = 0xFu) {
        const uint32_t w0 = 0xF0000000u | (32u << 18) | ((dmask & 0xFu) << 8);
        const uint32_t w1 = vaddr | (static_cast<uint32_t>(vdata) << 8) |
                            (((srsrc_sgpr >> 2) & 0x1Fu) << 16) |
                            (((ssamp_sgpr >> 2) & 0x1Fu) << 21);
        emit(w0);
        emit(w1);
    }

    // EXP (64-bit): Export POS / PARAM / MRT color
    void exp_out(uint8_t target, uint8_t v0, uint8_t v1, uint8_t v2, uint8_t v3,
                 bool done, bool vm, uint8_t en = 0xFu) {
        const uint32_t prefix = (gen == GcnGen::kVi) ? 0xC4000000u : 0xF8000000u;
        const uint32_t w0 = prefix | (en & 0xFu) | ((target & 0x3Fu) << 4) |
                            (done ? (1u << 11) : 0u) | (vm ? (1u << 12) : 0u);
        const uint32_t w1 = v0 | (static_cast<uint32_t>(v1) << 8) |
                            (static_cast<uint32_t>(v2) << 16) |
                            (static_cast<uint32_t>(v3) << 24);
        emit(w0);
        emit(w1);
    }

    void upload(GcnDev* d, uint32_t pool_off) const {
        if (d->shader_va == 0) return;
        auto* dst = reinterpret_cast<volatile uint32_t*>(d->shader_va + pool_off);
        for (uint32_t i = 0; i < count; ++i) dst[i] = abi::cpu_to_le32(code[i]);
        gcn_hdp_flush(d);
    }
};

// Build GCN Vertex Shader (fetches POS, COLOR, SPEC, optional UV0/UV1 via MUBUF, exports POS0 + PARAM0..3).
// SGPR0..3 = VB float V# (POS/UVs), SGPR4..7 = VB 8_8_8_8_UNORM BGRA V# (COLOR/SPEC), VGPR0 = VertexID.
void gcn_build_vs(GcnDev* d, uint32_t pool_off, uint32_t tex_count) {
    GcnShaderProg p{};
    p.gen = d->gen;
    // Fetch POS (offset 0, float4), COLOR (offset 16, BGRA8->RGBA), SPEC (offset 20, BGRA8->RGBA)
    p.mubuf_load(3u, 4u, 0u, 0u, 0u, true, false);  // v4..v7   = POS (x, y, z, rhw)
    p.mubuf_load(3u, 8u, 0u, 4u, 16u, true, false); // v8..v11  = COLOR (r, g, b, a)
    p.mubuf_load(3u, 12u, 0u, 4u, 20u, true, false);// v12..v15 = SPEC/FOG
    if (tex_count >= 1u) {
        p.mubuf_load(1u, 16u, 0u, 0u, 24u, true, false); // v16..v17 = UV0
    } else {
        p.v_mov_b32(16u, 128u);
        p.v_mov_b32(17u, 128u);
    }
    if (tex_count >= 2u) {
        p.mubuf_load(1u, 18u, 0u, 0u, 32u, true, false); // v18..v19 = UV1
    } else {
        p.v_mov_b32(18u, 128u);
        p.v_mov_b32(19u, 128u);
    }
    p.s_waitcnt(0u, 7u, 15u);
    // Export PARAM0..3 first, then POS0 LAST with DONE=1 (required by GCN/CIK SX/PA)
    p.exp_out(32u, 8u, 9u, 10u, 11u, false, false);   // PARAM0 = COLOR
    p.exp_out(33u, 12u, 13u, 14u, 15u, false, false); // PARAM1 = SPEC/FOG
    p.exp_out(34u, 16u, 17u, 16u, 17u, false, false); // PARAM2 = UV0
    p.exp_out(35u, 18u, 19u, 18u, 19u, false, false); // PARAM3 = UV1
    p.exp_out(12u, 4u, 5u, 6u, 7u, true, false);      // POS0 + DONE
    p.s_endpgm();
    p.upload(d, pool_off);
}

// Solid-fill PS: reads RGBA from SGPR0..3 -> V4..V7 -> EXP MRT0.
void gcn_build_solid_ps(GcnDev* d, uint32_t pool_off) {
    GcnShaderProg p{};
    p.gen = d->gen;
    p.v_mov_b32(4u, 0u);
    p.v_mov_b32(5u, 1u);
    p.v_mov_b32(6u, 2u);
    p.v_mov_b32(7u, 3u);
    p.exp_out(0u, 4u, 5u, 6u, 7u, true, true);
    p.s_endpgm();
    p.upload(d, pool_off);
}

// 2D-blit PS: interpolates UV0 (PARAM2) -> samples TEX0 (T# at S4..S11, S# at S12..S15) -> EXP MRT0.
void gcn_build_blit2d_ps(GcnDev* d, uint32_t pool_off) {
    GcnShaderProg p{};
    p.gen = d->gen;
    p.s_mov_b32(124u, 16u); // M0 = s16 (SPI prim_mask)
    p.s_wqm_b64(126u, 126u); // EXEC = WQM(EXEC)
    p.v_interp(0u, 4u, 0u, 2u, 0u);
    p.v_interp(1u, 4u, 1u, 2u, 0u);
    p.v_interp(0u, 5u, 0u, 2u, 1u);
    p.v_interp(1u, 5u, 1u, 2u, 1u);
    p.mimg_sample(8u, 4u, 4u, 12u, 0xFu);
    p.s_waitcnt(0u, 7u, 15u);
    p.exp_out(0u, 8u, 9u, 10u, 11u, true, true);
    p.s_endpgm();
    p.upload(d, pool_off);
}

void gcn_init_base_shaders(GcnDev* d) {
    if (d->shaders_inited || d->shader_va == 0) return;
    gcn_build_vs(d, kShVsGouraud, 0u);
    gcn_build_vs(d, kShVsTex1,    1u);
    gcn_build_vs(d, kShVsTex2,    2u);
    gcn_build_solid_ps(d, kShPsSolid);
    gcn_build_blit2d_ps(d, kShPsBlit2d);
    d->shaders_inited = true;
}

// Dynamically compile GCN 3D Pixel Shader for current pipeline state.
// PS Inputs: V0,V1 = persp barycentric (I, J); S6 = prim_mask (USER_SGPR = 6);
// User SGPRs: S0..S1 = 64-bit VRAM descriptor table ptr (T#0@0, S#0@8, T#1@12, S#1@20),
//             S2 = alpha_ref float, S3..S5 = FogRGB floats.
// Interpolated attributes: V4..V7 = COLOR, V8..V11 = SPEC/FOG, V12..V13 = UV0, V14..V15 = UV1.
void gcn_compile_dyn_ps(GcnDev* d, uint32_t tex_count, uint32_t tex1_flags) {
    const uint32_t st = d->state_flags;
    const bool t0_add     = (st & abi::k3dStateTexAdd) != 0u;
    const bool t0_mod2x   = !t0_add && ((st & abi::k3dStateTexMod2x) != 0u);
    const bool t1_decal   = (tex_count >= 2u) && ((tex1_flags & abi::kDualTex1Decal) != 0u);
    const bool t1_add     = (tex_count >= 2u) && !t1_decal && ((tex1_flags & abi::kDualTex1Add) != 0u);
    const bool t1_mod2x   = (tex_count >= 2u) && !t1_decal && !t1_add && ((tex1_flags & abi::kDualTex1Mod2x) != 0u);
    const bool color_sum  = (st & abi::k3dStateColorSum) != 0u;
    const bool fog        = d->fog_enabled;
    const bool alpha_test = (st & abi::k3dStateAlphaTest) != 0u;
    const uint32_t afunc  = alpha_test ? (d->alpha_func & 7u) : 7u;

    const uint32_t key = (tex_count & 3u) |
                         (t0_add ? (1u << 2) : 0u) |
                         (t0_mod2x ? (1u << 3) : 0u) |
                         (t1_decal ? (1u << 4) : 0u) |
                         (t1_add ? (1u << 5) : 0u) |
                         (t1_mod2x ? (1u << 6) : 0u) |
                         (color_sum ? (1u << 7) : 0u) |
                         (fog ? (1u << 8) : 0u) |
                         (afunc << 9);
    if (d->last_ps_key == key) return;

    GcnShaderProg p{};
    p.gen = d->gen;
    p.s_mov_b32(124u, 6u);                 // M0 = s6 (SPI prim_mask)
    p.v_interp_attr4(4u, 0u, 0u, 1u);      // V4..V7 = COLOR
    if (color_sum || fog) p.v_interp_attr4(8u, 1u, 0u, 1u); // V8..V11 = SPEC/FOG

    if (tex_count >= 1u) {
        p.s_load_dwords(3u, 8u, 0u, 0u);   // s[8:15]  = T#0
        p.s_load_dwords(2u, 16u, 0u, 8u);  // s[16:19] = S#0
        p.s_mov_b64(20u, 126u);            // save EXEC -> s[20:21]
        p.s_wqm_b64(126u, 126u);           // EXEC = WQM(EXEC) for UV derivatives
        p.v_interp(0u, 12u, 0u, 2u, 0u);
        p.v_interp(1u, 12u, 1u, 2u, 0u);
        p.v_interp(0u, 13u, 0u, 2u, 1u);
        p.v_interp(1u, 13u, 1u, 2u, 1u);
        p.s_waitcnt(15u, 7u, 0u);          // wait lgkmcnt(0) for T#0/S#0
        p.mimg_sample(16u, 12u, 8u, 16u, 0xFu); // TEX0 -> V16..V19
        p.s_waitcnt(0u, 7u, 15u);          // wait vmcnt(0)
        p.s_mov_b64(126u, 20u);            // restore EXEC
        if (t0_add) {
            for (uint8_t c = 0; c < 3u; ++c) p.v_add_f32(4u + c, 256u + 4u + c, 16u + c);
            p.v_mul_f32(7u, 256u + 7u, 19u);
        } else if (t0_mod2x) {
            for (uint8_t c = 0; c < 4u; ++c) p.v_mul_f32(4u + c, 256u + 4u + c, 16u + c);
            for (uint8_t c = 0; c < 3u; ++c) p.v_add_f32(4u + c, 256u + 4u + c, 4u + c);
        } else {
            for (uint8_t c = 0; c < 4u; ++c) p.v_mul_f32(4u + c, 256u + 4u + c, 16u + c);
        }
    }

    if (tex_count >= 2u) {
        p.s_load_dwords(3u, 8u, 0u, 12u);  // s[8:15]  = T#1
        p.s_load_dwords(2u, 16u, 0u, 20u); // s[16:19] = S#1
        p.s_mov_b64(20u, 126u);            // save EXEC
        p.s_wqm_b64(126u, 126u);           // EXEC = WQM(EXEC)
        p.v_interp(0u, 14u, 0u, 3u, 0u);
        p.v_interp(1u, 14u, 1u, 3u, 0u);
        p.v_interp(0u, 15u, 0u, 3u, 1u);
        p.v_interp(1u, 15u, 1u, 3u, 1u);
        p.s_waitcnt(15u, 7u, 0u);          // wait lgkmcnt(0) for T#1/S#1
        p.mimg_sample(20u, 14u, 8u, 16u, 0xFu); // TEX1 -> V20..V23
        p.s_waitcnt(0u, 7u, 15u);          // wait vmcnt(0)
        p.s_mov_b64(126u, 20u);            // restore EXEC
        if (t1_decal) {
            for (uint8_t c = 0; c < 3u; ++c) {
                p.v_sub_f32(24u + c, 256u + 20u + c, 4u + c);
                p.v_mac_f32(4u + c, 256u + 24u + c, 23u);
            }
        } else if (t1_add) {
            for (uint8_t c = 0; c < 3u; ++c) p.v_add_f32(4u + c, 256u + 4u + c, 20u + c);
            p.v_mul_f32(7u, 256u + 7u, 23u);
        } else if (t1_mod2x) {
            for (uint8_t c = 0; c < 4u; ++c) p.v_mul_f32(4u + c, 256u + 4u + c, 20u + c);
            for (uint8_t c = 0; c < 3u; ++c) p.v_add_f32(4u + c, 256u + 4u + c, 4u + c);
        } else {
            for (uint8_t c = 0; c < 4u; ++c) p.v_mul_f32(4u + c, 256u + 4u + c, 20u + c);
        }
    }

    if (color_sum) {
        for (uint8_t c = 0; c < 3u; ++c) p.v_add_f32(4u + c, 256u + 4u + c, 8u + c);
    }

    if (fog) {
        for (uint8_t c = 0; c < 3u; ++c) {
            p.v_mov_b32(28u + c, 3u + c);                  // V28 = FogRGB[c]
            p.v_sub_f32(24u + c, 256u + 4u + c, 28u + c);  // V24 = Color - FogRGB
            p.v_mov_b32(4u + c, 3u + c);                   // V4  = FogRGB
            p.v_mac_f32(4u + c, 256u + 24u + c, 11u);      // V4  = FogRGB + f * (Color - FogRGB)
        }
    }

    if (alpha_test && afunc != 7u) {
        // v_cmp_OP_f32 vcc, s2 (ref), v7 (alpha) -> pass condition for (alpha OP ref)
        static constexpr uint8_t kVopcForAlpha[8] = {
            0u,  // 0: NEVER   (F)
            4u,  // 1: LESS    (ref > alpha)
            2u,  // 2: EQUAL   (ref == alpha)
            6u,  // 3: LEQUAL  (ref >= alpha)
            1u,  // 4: GREATER (ref < alpha)
            13u, // 5: NOTEQUAL(ref != alpha)
            3u,  // 6: GEQUAL  (ref <= alpha)
            7u,  // 7: ALWAYS
        };
        p.v_cmp_f32(kVopcForAlpha[afunc], 2u, 7u);
        p.s_and_b64(126u, 126u, 106u); // EXEC &= VCC
    }

    p.exp_out(0u, 4u, 5u, 6u, 7u, true, true);
    p.s_endpgm();
    p.upload(d, kShPsDyn3d);
    d->last_ps_key = key;
}

// --- CP PM4 Ring Buffer Management (Safe Probe & Bounded Waits) ---
inline void gcn_ring_emit(GcnDev* d, uint32_t dw) {
    auto* ring_mem = reinterpret_cast<volatile uint32_t*>(d->ring_va);
    ring_mem[d->ring_wptr & kRingMaskDw] = abi::cpu_to_le32(dw);
    d->ring_wptr = (d->ring_wptr + 1u) & kRingMaskDw;
}

inline void gcn_ring_commit(GcnDev* d) {
    gcn_hdp_flush(d);
    w32(d, kRegCpRb0Wptr, d->ring_wptr);
    (void)r32(d, kRegCpRb0Wptr);
}

void gcn_invalidate_cache(GcnDev* d) {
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

void gcn_emit_cache_sync(GcnDev* d, uint32_t coher_cntl, uint32_t size_256b = 0xFFFFFFFFu,
                         uint64_t base_mc = 0u) {
    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };
    if (d->gen == GcnGen::kSi) {
        pm4_surface_sync(emit, coher_cntl, size_256b, static_cast<uint32_t>(base_mc >> 8));
    } else {
        pm4_acquire_mem(emit, coher_cntl, size_256b, 0u,
                        static_cast<uint32_t>(base_mc >> 8),
                        static_cast<uint32_t>(base_mc >> 40));
    }
}

void gcn_emit_prim_type(GcnDev* d, uint32_t prim) {
    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };
    if (d->gen == GcnGen::kSi) {
        pm4_set_config_reg(emit, kCfgSiVgtPrimitiveType, prim);
    } else {
        pm4_set_uconfig_reg(emit, kUcfgCikVgtPrimitiveType, prim);
    }
}

// Modern AMDGPU firmware header (common_firmware_header + gfx_firmware_header_v1_0, little-endian)
struct AmdgpuGfxFwHdr {
    uint32_t size_bytes;
    uint32_t header_size_bytes;
    uint16_t header_version_major;
    uint16_t header_version_minor;
    uint16_t ip_version_major;
    uint16_t ip_version_minor;
    uint32_t ucode_version;
    uint32_t ucode_size_bytes;
    uint32_t ucode_array_offset_bytes;
    uint32_t crc32;
    uint32_t ucode_feature_version;
    uint32_t jt_offset;
    uint32_t jt_size;
};
static_assert(sizeof(AmdgpuGfxFwHdr) == 44, "AmdgpuGfxFwHdr must be 44 bytes");

constexpr size_t kMaxFwBytes = 32u * 1024u;
uint8_t g_fw_pfp_buf[kMaxFwBytes];
uint8_t g_fw_ce_buf[kMaxFwBytes];
uint8_t g_fw_me_buf[kMaxFwBytes];

const char* gcn_chip_fw_prefix(uint16_t dev_id) {
    if (dev_id >= 0x6780u && dev_id <= 0x679Fu) return "tahiti";
    if (dev_id >= 0x6800u && dev_id <= 0x681Fu) return "pitcairn";
    if (dev_id >= 0x6820u && dev_id <= 0x683Fu) return "verde";
    if (dev_id >= 0x6600u && dev_id <= 0x661Fu) return "oland";
    if (dev_id >= 0x6660u && dev_id <= 0x666Fu) return "hainan";
    if (dev_id >= 0x6640u && dev_id <= 0x665Fu) return "bonaire";
    if (dev_id >= 0x67A0u && dev_id <= 0x67BFu) return "hawaii";
    if (dev_id >= 0x9830u && dev_id <= 0x983Fu) return "kabini";
    if (dev_id >= 0x1304u && dev_id <= 0x131Du) return "kaveri";
    if (dev_id >= 0x9850u && dev_id <= 0x985Fu) return "mullins";
    if (dev_id >= 0x6900u && dev_id <= 0x690Fu) return "topaz";
    if (dev_id >= 0x6920u && dev_id <= 0x693Fu) return "tonga";
    if (dev_id == 0x7300u)                      return "fiji";
    if (dev_id >= 0x9870u && dev_id <= 0x987Fu) return "carrizo";
    if (dev_id == 0x98E4u)                      return "stoney";
    if (dev_id >= 0x67C0u && dev_id <= 0x67DFu) return "polaris10";
    if (dev_id >= 0x67E0u && dev_id <= 0x67FFu) return "polaris11";
    if (dev_id >= 0x6980u && dev_id <= 0x699Fu) return "polaris12";
    return nullptr;
}

int32_t gcn_open_retry(abi::IoRing& ring, const char* path, uint32_t flags) {
    int32_t fd = abi::kErrAgain;
    for (uint32_t retry = 0; retry < 500u && fd == abi::kErrAgain; ++retry) {
        fd = usr::p9_open(ring, path, flags);
    }
    return fd;
}

void gcn_log_cons(abi::IoRing& ring, const char* msg, size_t len) {
    const int32_t cfd = gcn_open_retry(ring, "/dev/cons", abi::kOpenWrite);
    if (cfd < 0) return;
    int32_t r = abi::kErrAgain;
    for (uint32_t retry = 0; retry < 100u && r == abi::kErrAgain; ++retry) {
        r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cfd),
                                               reinterpret_cast<uintptr_t>(msg), static_cast<uint32_t>(len), 0, 156));
    }
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cfd), 0, 0, 0, 156));
}

bool gcn_read_fw_file(abi::IoRing& ring, const char* path, uint32_t shm_id,
                      const uint8_t* shm_buf, uint8_t* out, size_t max_bytes, size_t* out_len) {
    abi::StatInfo st{};
    int32_t sr = abi::kErrAgain;
    for (uint32_t retry = 0; retry < 500u && sr == abi::kErrAgain; ++retry) {
        abi::Sqe ssq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(path),
                                     static_cast<uint32_t>(usr::cstr_len(path)), 0, 155);
        ssq.aux[0] = reinterpret_cast<uintptr_t>(&st);
        sr = usr::ring_call(ring, ssq);
    }
    if (sr != 0 || st.kind != 1u || st.size < sizeof(AmdgpuGfxFwHdr) || st.size > max_bytes) return false;
    const size_t target_bytes = static_cast<size_t>(st.size);

    const int32_t fd = gcn_open_retry(ring, path, abi::kOpenRead);
    if (fd < 0) return false;
    size_t pos = 0;
    bool ok = true;
    for (uint32_t iter = 0; iter < 64u && pos < target_bytes; ++iter) {
        const size_t rem = target_bytes - pos;
        const size_t chunk = (shm_id != 0u && shm_buf != nullptr)
                                 ? ((rem > 2048u) ? 2048u : rem)
                                 : ((rem > 64u) ? 64u : rem);
        abi::Sqe sq{};
        if (shm_id != 0u && shm_buf != nullptr) {
            sq = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0,
                               static_cast<uint32_t>(chunk), 0, 155);
            sq.flags  = abi::kSqeFlagShm;
            sq.aux[0] = shm_id;
            sq.offset = 0;
            sq.aux[1] = static_cast<uint64_t>(pos);
        } else {
            sq = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd),
                               reinterpret_cast<uintptr_t>(out + pos),
                               static_cast<uint32_t>(chunk), 0, 155);
            sq.aux[1] = static_cast<uint64_t>(pos);
        }
        int32_t r = abi::kErrAgain;
        for (uint32_t retry = 0; retry < 500u && r == abi::kErrAgain; ++retry) {
            r = usr::ring_call(ring, sq);
        }
        if (r <= 0) { ok = false; break; }
        const size_t got = (static_cast<size_t>(r) < chunk) ? static_cast<size_t>(r) : chunk;
        if (shm_id != 0u && shm_buf != nullptr) {
            for (size_t i = 0; i < got; ++i) out[pos + i] = shm_buf[i];
        }
        pos += got;
    }
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 155));
    if (!ok || pos != target_bytes) return false;
    *out_len = pos;
    return true;
}

bool gcn_load_fw_blob(abi::IoRing& ring, const char* chip, const char* part,
                      uint32_t shm_id, const uint8_t* shm_buf,
                      uint8_t* buf, size_t max_bytes,
                      const uint32_t** out_dwords, uint32_t* out_count) {
    static constexpr const char* kDirs[2] = {
        "/nfs/firmware/amdgpu/",
        "/lib/firmware/amdgpu/",
    };
    size_t len = 0;
    bool loaded = false;
    for (size_t di = 0; di < 2u; ++di) {
        char path[96]{};
        size_t p = 0;
        p = usr::append_str(path, p, kDirs[di]);
        p = usr::append_str(path, p, chip);
        p = usr::append_str(path, p, "_");
        p = usr::append_str(path, p, part);
        p = usr::append_str(path, p, ".bin");
        path[p] = '\0';
        if (gcn_read_fw_file(ring, path, shm_id, shm_buf, buf, max_bytes, &len)) {
            loaded = true;
            break;
        }
    }
    if (!loaded || len < sizeof(AmdgpuGfxFwHdr)) {
        char m[128]{}; size_t mp = 0;
        mp = usr::append_str(m, mp, "[amd-gcn] fw ");
        mp = usr::append_str(m, mp, part);
        mp = usr::append_str(m, mp, " read fail shm=");
        mp = usr::append_uint(m, mp, shm_id);
        mp = usr::append_str(m, mp, " len=");
        mp = usr::append_uint(m, mp, len);
        mp = usr::append_str(m, mp, "\n");
        gcn_log_cons(ring, m, mp);
        return false;
    }
    AmdgpuGfxFwHdr hdr{};
    const auto* src = buf;
    auto* dst = reinterpret_cast<uint8_t*>(&hdr);
    for (size_t i = 0; i < sizeof(hdr); ++i) dst[i] = src[i];
    const uint32_t total_sz  = abi::le32_to_cpu(hdr.size_bytes);
    const uint32_t hdr_sz    = abi::le32_to_cpu(hdr.header_size_bytes);
    const uint16_t hdr_maj   = abi::le16_to_cpu(hdr.header_version_major);
    const uint32_t ucode_sz  = abi::le32_to_cpu(hdr.ucode_size_bytes);
    const uint32_t ucode_off = abi::le32_to_cpu(hdr.ucode_array_offset_bytes);
    if (total_sz != len || hdr_sz < sizeof(AmdgpuGfxFwHdr) || hdr_maj < 1u ||
        ucode_sz == 0u || (ucode_sz & 3u) != 0u || (ucode_off & 3u) != 0u ||
        ucode_off > len || ucode_sz > len - ucode_off) {
        char m[128]{}; size_t mp = 0;
        mp = usr::append_str(m, mp, "[amd-gcn] fw ");
        mp = usr::append_str(m, mp, part);
        mp = usr::append_str(m, mp, " hdr fail len=");
        mp = usr::append_uint(m, mp, len);
        mp = usr::append_str(m, mp, " tot=");
        mp = usr::append_uint(m, mp, total_sz);
        mp = usr::append_str(m, mp, " hsz=");
        mp = usr::append_uint(m, mp, hdr_sz);
        mp = usr::append_str(m, mp, "\n");
        gcn_log_cons(ring, m, mp);
        return false;
    }
    *out_dwords = reinterpret_cast<const uint32_t*>(buf + ucode_off);
    *out_count  = ucode_sz / 4u;
    return true;
}

void gcn_init_gfx_regs(GcnDev* d) {
    if (d->gen == GcnGen::kSi) return;
    w32(d, 0xC400u, 0x00000003u);  // RLC_CGTT_MGCG_OVERRIDE: override MGCG + CGLS
    w32(d, 0x30800u, 0xE0000000u); // GRBM_GFX_INDEX = SE/SH/INSTANCE broadcast
    w32(d, 0x98F8u, 0x02010000u);  // GB_ADDR_CONFIG (Kabini: 2 pipes, 256B interleave, 1 SE, 32B SE tile, 1KB row)
    w32(d, 0x2F4Cu, 0x02010000u);  // HDP_ADDR_CONFIG
    w32(d, 0x9910u, 0x00000008u);  // GB_TILE_MODE0 = ARRAY_1D_TILED_THIN1 (DEPTH micro-tiling for DB Z16)
    w32(d, 0x9930u, 0x00000004u);  // GB_TILE_MODE8 = ARRAY_LINEAR_ALIGNED (for CB0 linear framebuffer)
    w32(d, 0x9934u, 0x00000000u);  // GB_TILE_MODE9 = ARRAY_LINEAR_GENERAL (for tightly packed linear textures)
    w32(d, 0x8BCCu, (0x20u << 0) | (0x40u << 6) | (0x30u << 15) | (0x30u << 21)); // PA_SC_FIFO_SIZE
    w32(d, 0x8B24u, (4095u << 0) | (255u << 16)); // PA_SC_FORCE_EOV_MAX_CNTS
    w32(d, 0x88C4u, (2u << 0) | (2u << 6));       // VGT_CACHE_INVALIDATION (VC_AND_TC | ES_AND_GS_AUTO)
    w32(d, 0x88D4u, 16u);          // VGT_GS_VERTEX_REUSE
    w32(d, 0x8974u, 1u);           // VGT_NUM_INSTANCES
    w32(d, 0x8A60u, 0u);           // PA_SU_LINE_STIPPLE_VALUE
    w32(d, 0x8B10u, 0u);           // PA_SC_LINE_STIPPLE_STATE
    w32(d, 0x913Cu, 4u);           // SPI_CONFIG_CNTL_1 (VTX_DONE_DELAY=4)
    w32(d, 0x90E0u, 0xFFFFFFFFu);  // SPI_STATIC_THREAD_MGMT_1
    w32(d, 0x90E4u, 0xFFFFFFFFu);  // SPI_STATIC_THREAD_MGMT_2
    w32(d, 0x90E8u, 0xFFFFFFFFu);  // SPI_STATIC_THREAD_MGMT_3
    w32(d, 0xB118u, 0x003FFFFFu);  // SPI_SHADER_PGM_RSRC3_VS
    w32(d, 0xB01Cu, 0x003FFFFFu);  // SPI_SHADER_PGM_RSRC3_PS
}

bool gcn_load_cp_microcode(abi::IoRing& ring, GcnDev* d, uint16_t dev_id) {
    const char* chip = gcn_chip_fw_prefix(dev_id);
    if (!chip) return false;

    uint32_t shm_id = 0;
    const uintptr_t shm_va = gcn_dma_va_base() + 0x10000u;
    const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096u, 0, 154));
    const uint8_t* shm_buf = nullptr;
    if (sid > 0) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(sid),
                                               shm_va, 4096u, 0, 154)) == 0) {
            shm_id  = static_cast<uint32_t>(sid);
            shm_buf = reinterpret_cast<const uint8_t*>(shm_va);
        }
    }

    const uint32_t* pfp_dw = nullptr; uint32_t pfp_cnt = 0;
    const uint32_t* ce_dw  = nullptr; uint32_t ce_cnt  = 0;
    const uint32_t* me_dw  = nullptr; uint32_t me_cnt  = 0;
    const bool ok = gcn_load_fw_blob(ring, chip, "pfp", shm_id, shm_buf, g_fw_pfp_buf, kMaxFwBytes, &pfp_dw, &pfp_cnt) &&
                    gcn_load_fw_blob(ring, chip, "ce",  shm_id, shm_buf, g_fw_ce_buf,  kMaxFwBytes, &ce_dw,  &ce_cnt) &&
                    gcn_load_fw_blob(ring, chip, "me",  shm_id, shm_buf, g_fw_me_buf,  kMaxFwBytes, &me_dw,  &me_cnt);

    if (shm_id != 0u) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmUnmap, shm_id, shm_va, 0, 0, 154));
    }
    if (!ok) return false;

    // Halt PFP, CE, and ME and soft-reset CP before loading microcode RAM
    const uintptr_t me_cntl_reg = (d->gen == GcnGen::kSi) ? kRegSiCpMeCntl : kRegCikCpMeCntl;
    w32(d, me_cntl_reg, kCpHaltMask);
    (void)r32(d, me_cntl_reg);
    constexpr uint32_t kGrbmResetGfx = 0x000033EBu; // CP|CB|DB|PA|SC|SPI|SX|VGT|IA
    w32(d, kRegGrbmSoftReset, kGrbmResetGfx);
    (void)r32(d, kRegGrbmSoftReset);
    for (uint32_t i = 0; i < 8000u; ++i) asm volatile("" ::: "memory");
    w32(d, kRegGrbmSoftReset, 0u);
    (void)r32(d, kRegGrbmSoftReset);
    for (uint32_t i = 0; i < 8000u; ++i) asm volatile("" ::: "memory");
    w32(d, me_cntl_reg, kCpHaltMask);
    (void)r32(d, me_cntl_reg);
    gcn_init_gfx_regs(d);

    // 1. PFP microcode
    w32(d, kRegCpPfpUcodeAddr, 0u);
    for (uint32_t i = 0; i < pfp_cnt; ++i) w32(d, kRegCpPfpUcodeData, abi::le32_to_cpu(pfp_dw[i]));
    w32(d, kRegCpPfpUcodeAddr, 0u);

    // 2. CE microcode
    w32(d, kRegCpCeUcodeAddr, 0u);
    for (uint32_t i = 0; i < ce_cnt; ++i) w32(d, kRegCpCeUcodeData, abi::le32_to_cpu(ce_dw[i]));
    w32(d, kRegCpCeUcodeAddr, 0u);

    // 3. ME microcode
    w32(d, kRegCpMeRamRaddr, 0u);
    w32(d, kRegCpMeRamWaddr, 0u);
    for (uint32_t i = 0; i < me_cnt; ++i) w32(d, kRegCpMeRamData, abi::le32_to_cpu(me_dw[i]));
    w32(d, kRegCpMeRamRaddr, 0u);
    w32(d, kRegCpMeRamWaddr, 0u);

    // Keep PFP, CE, and ME halted until CP_RB0_* is programmed.
    return true;
}

// Safe CP bring-up: if CP is halted, attempts to load modern headered amdgpu/*.bin
// (pfp/ce/me) microcode from VFS/NFS; then verifies ring liveness with a bounded EOP fence.
// Never wedges bare-metal hardware if firmware is absent or CP does not respond.
bool gcn_ring_probe_init(abi::IoRing& ring, GcnDev* d, uint16_t dev_id) {
    if (d->ring_va == 0 || d->wb_va == 0) return false;

    const uintptr_t me_cntl_reg = (d->gen == GcnGen::kSi) ? kRegSiCpMeCntl : kRegCikCpMeCntl;
    const uint32_t me_cntl = r32(d, me_cntl_reg);
    const uint32_t grbm_st = r32(d, kRegGrbmStatus);
    if (me_cntl == 0xFFFFFFFFu || grbm_st == 0xFFFFFFFFu) return false;

    bool loaded_ucode = false;
    if ((me_cntl & kCpHaltMask) != 0u || (grbm_st & (1u << 31)) != 0u) {
        if (!gcn_load_cp_microcode(ring, d, dev_id)) {
            char msg[96]{};
            size_t p = 0;
            p = usr::append_str(msg, p, "[amd-gcn] cp halted me_cntl=0x");
            for (int sh = 28; sh >= 0; sh -= 4) {
                const uint32_t nib = (me_cntl >> sh) & 0xFu;
                msg[p++] = static_cast<char>(nib < 10u ? ('0' + nib) : ('a' + nib - 10u));
            }
            p = usr::append_str(msg, p, " ucode=FAIL\n");
            gcn_log_cons(ring, msg, p);
            d->ring_ready = false;
            return false;
        }
        loaded_ucode = true;
    }

    auto* ring_mem = reinterpret_cast<volatile uint32_t*>(d->ring_va);
    for (uint32_t i = 0; i < kRingDwords; ++i) ring_mem[i] = abi::cpu_to_le32(pm4_type2());
    auto* wb = reinterpret_cast<volatile uint32_t*>(d->wb_va);
    for (uint32_t i = 0; i < 64u; ++i) wb[i] = 0u;
    gcn_hdp_flush(d);

    const uint64_t ring_mc = d->vram_mc_base + d->ring_vram_off;
    const uint64_t rptr_mc = d->wb_mc + (kWbRptrIdx * 4u);

    // Halt CP while programming CP_RB0_* registers so ring starts cleanly at rptr=wptr=0.
    w32(d, me_cntl_reg, kCpHaltMask);
    (void)r32(d, me_cntl_reg);
    gcn_init_gfx_regs(d);

    // Program CP_RB0 (RB_BUFSZ = log2(8192/2)=12, RB_BLKSZ = 2 -> 8 dwords)
    // First reset RPTR to 0 via RB_RPTR_WR_ENA (bit 31) + RB_NO_UPDATE (bit 27).
    w32(d, kRegCpRb0Cntl, (12u << 0) | (2u << 8) | (1u << 27) | (1u << 31));
    w32(d, kRegCpRb0Rptr, 0u);
    w32(d, kRegCpRb0Wptr, 0u);
    w32(d, kRegCpRb0RptrAddr, static_cast<uint32_t>(rptr_mc & 0xFFFFFFFCu));
    w32(d, kRegCpRb0RptrAddrHi, static_cast<uint32_t>(rptr_mc >> 32));
    w32(d, kRegCpRb0Base, static_cast<uint32_t>(ring_mc >> 8));
    if (d->gen != GcnGen::kSi) {
        w32(d, kRegCpMeqThresholds, (0x30u << 16) | 0x60u);
        w32(d, kRegCpRbVmid, 0u);
        w32(d, kRegCpSemWaitTimer, 0u);
        w32(d, kRegCpSemIncompleteTimer, 0u);
        w32(d, kRegCpRbWptrDelay, 0u);
        w32(d, kRegScratchUmsk, 0u);
        w32(d, kRegCpDebug, 0u);
    }
    w32(d, kRegCpRb0Cntl, (12u << 0) | (2u << 8));
    (void)r32(d, kRegCpRb0Cntl);

    // Unhalt PFP, CE, and ME now that CP_RB0 is configured.
    w32(d, me_cntl_reg, 0u);
    (void)r32(d, me_cntl_reg);

    d->ring_wptr = 0u;
    d->fence_seq = 1u;

    // Submit a bounded probe fence (NOP + WRITE_DATA + EVENT_WRITE_EOP)
    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };
    emit(pm4_type3(kPm4Nop, 1u));
    emit(0u);
    const uint64_t wd_mc = d->wb_mc + ((kWbFenceIdx + 1u) * 4u);
    emit(pm4_type3(kPm4WriteData, 4u));
    emit((5u << 8) | (1u << 20)); // DST_SEL=5 (memory), WR_CONFIRM=1, ENGINE_SEL=0 (ME)
    emit(static_cast<uint32_t>(wd_mc & 0xFFFFFFFCu));
    emit(static_cast<uint32_t>(wd_mc >> 32));
    emit(2u);
    pm4_event_write_eop(emit, kEventBottomOfPipeTs, kEventIdxEop,
                        d->wb_mc + (kWbFenceIdx * 4u), 1u, 0u, d->fence_seq, 0u, 0u);
    while ((d->ring_wptr & 7u) != 0u) emit(pm4_type2());
    gcn_ring_commit(d);

    // Bounded poll for CP response (periodically flush HDP read cache so CPU sees VRAM writeback)
    bool fence_ok = false;
    for (uint32_t spin = 0; spin < 50000u; ++spin) {
        if ((spin & 255u) == 0u) gcn_hdp_flush(d);
        if (abi::le32_to_cpu(wb[kWbFenceIdx]) >= d->fence_seq) {
            fence_ok = true;
            break;
        }
        asm volatile("" ::: "memory");
    }

    {
        auto append_hex = [](char* buf, size_t pos, uint32_t v) -> size_t {
            for (int sh = 28; sh >= 0; sh -= 4) {
                const uint32_t nib = (v >> sh) & 0xFu;
                buf[pos++] = static_cast<char>(nib < 10u ? ('0' + nib) : ('a' + nib - 10u));
            }
            return pos;
        };
        char msg[128]{};
        size_t p = 0;
        p = usr::append_str(msg, p, "[amd-gcn] cp ok=");
        p = usr::append_uint(msg, p, fence_ok ? 1u : 0u);
        p = usr::append_str(msg, p, " rptr=");
        p = usr::append_uint(msg, p, r32(d, kRegCpRb0Rptr));
        p = usr::append_str(msg, p, " grbm=0x");
        p = append_hex(msg, p, r32(d, kRegGrbmStatus));
        p = usr::append_str(msg, p, "\n");
        gcn_log_cons(ring, msg, p);
    }

    if (fence_ok) {
        d->ring_ready = true;
        d->pipeline_inited = false;
        gcn_invalidate_cache(d);
        return true;
    }

    // CP did not respond — re-halt if we unhalted it and fall back cleanly.
    if (loaded_ucode) w32(d, me_cntl_reg, kCpHaltMask);
    d->ring_ready = false;
    return false;
}

void gcn_ring_disable(GcnDev* d) {
    if (d->ring) {
        auto append_hex = [](char* buf, size_t pos, uint32_t v) -> size_t {
            for (int sh = 28; sh >= 0; sh -= 4) {
                const uint32_t nib = (v >> sh) & 0xFu;
                buf[pos++] = static_cast<char>(nib < 10u ? ('0' + nib) : ('a' + nib - 10u));
            }
            return pos;
        };
        char msg[96]{};
        size_t p = 0;
        p = usr::append_str(msg, p, "[amd-gcn] tmo grbm=");
        p = append_hex(msg, p, r32(d, kRegGrbmStatus));
        p = usr::append_str(msg, p, " g2=");
        p = append_hex(msg, p, r32(d, 0x8014u));
        p = usr::append_str(msg, p, " cp=");
        p = append_hex(msg, p, r32(d, kRegCpStat));
        p = usr::append_str(msg, p, " sh=");
        p = append_hex(msg, p, r32(d, 0x9B7Cu));
        p = usr::append_str(msg, p, "\n");
        gcn_log_cons(*d->ring, msg, p);
    }
    ++d->reset_count;
    d->ring_ready = false;
    d->base.hw_2d_accel = false;
    d->base.hw_3d_accel = false;
}

bool gcn_ring_wait_space(GcnDev* d, uint32_t dwords) {
    if (!d->ring_ready) return false;
    const uint32_t need = dwords + 16u;
    auto* wb = reinterpret_cast<volatile uint32_t*>(d->wb_va);
    for (uint32_t spin = 0; spin < 500000u; ++spin) {
        const uint32_t rptr = abi::le32_to_cpu(wb[kWbRptrIdx]) & kRingMaskDw;
        const uint32_t free_dw = (rptr - d->ring_wptr - 1u) & kRingMaskDw;
        if (free_dw >= need) return true;
        if ((spin & 4095u) == 4095u) {
            const uint32_t mmio_rptr = r32(d, kRegCpRb0Rptr) & kRingMaskDw;
            if (((mmio_rptr - d->ring_wptr - 1u) & kRingMaskDw) >= need) return true;
        }
        asm volatile("" ::: "memory");
    }
    gcn_ring_disable(d);
    return false;
}

void gcn_wait_idle(FbDev* self) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (!d->ring_ready) {
        gcn_hdp_flush(d);
        return;
    }

    const uint32_t seq = ++d->fence_seq;
    const uint64_t fence_mc = d->wb_mc + (kWbFenceIdx * 4u);
    if (!gcn_ring_wait_space(d, 20u)) return;

    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };
    // Flush CB+DB+TC and write EOP fence after cache flush completes (CACHE_FLUSH_AND_INV_TS_EVENT = 0x14)
    gcn_emit_cache_sync(d, kCoherAll);
    pm4_event_write_eop(emit, 0x14u, kEventIdxEop,
                        fence_mc, 1u, 0u, seq, 0u, 0u);
    gcn_ring_commit(d);

    auto* wb = reinterpret_cast<volatile uint32_t*>(d->wb_va);
    for (uint32_t spin = 0; spin < 500000u; ++spin) {
        if ((spin & 255u) == 0u) gcn_hdp_flush(d);
        if (abi::le32_to_cpu(wb[kWbFenceIdx]) >= seq) return;
        asm volatile("" ::: "memory");
    }
    gcn_ring_disable(d);
}

// --- DCE6 / DCE8 / DCE10-11 Display / KMS, VBlank, HW Cursor, and I2C EDID ---
struct GcnDdcCtx {
    const GcnDev* dev;
    uintptr_t     port_off;
};

void gcn_ddc_set_lines(void* ctx, bool sda_hi, bool scl_hi) {
    const auto* c = static_cast<const GcnDdcCtx*>(ctx);
    uint32_t en = 0u;
    if (!scl_hi) en |= kDdcClkBit;
    if (!sda_hi) en |= kDdcDataBit;
    w32(c->dev, kRegDcGpioDdc1En + c->port_off, en);
    (void)r32(c->dev, kRegDcGpioDdc1En + c->port_off);
}

bool gcn_ddc_get_sda(void* ctx) {
    const auto* c = static_cast<const GcnDdcCtx*>(ctx);
    return (r32(c->dev, kRegDcGpioDdc1Y + c->port_off) & kDdcDataBit) != 0u;
}

bool gcn_probe_edid(const GcnDev* d, EdidModeInfo* out) {
    if (!out) return false;
    *out = EdidModeInfo{};
    for (uint32_t port = 0; port < 4u; ++port) {
        const uintptr_t off = static_cast<uintptr_t>(port) * kDdcPortStride;
        const uint32_t saved_mask = r32(d, kRegDcGpioDdc1Mask + off);
        const uint32_t saved_en   = r32(d, kRegDcGpioDdc1En + off);
        if (saved_mask == 0xFFFFFFFFu) continue;

        w32(d, kRegDcGpioDdc1A + off, 0u);
        w32(d, kRegDcGpioDdc1En + off, 0u);
        w32(d, kRegDcGpioDdc1Mask + off, kDdcClkBit | kDdcDataBit);

        GcnDdcCtx ctx{d, off};
        I2cBitBangBus bus{};
        bus.ctx = &ctx;
        bus.set_lines = gcn_ddc_set_lines;
        bus.get_sda = gcn_ddc_get_sda;
        const bool ok = edid_read_i2c(bus, out);

        // Restore DDC GPIO state so hardware DDC/AUX is untouched
        w32(d, kRegDcGpioDdc1En + off, saved_en);
        w32(d, kRegDcGpioDdc1Mask + off, saved_mask);
        if (ok && out->valid) return true;
    }
    return false;
}

void gcn_wait_vblank(const GcnDev* d) {
    const uintptr_t off = d->crtc_off;
    const uint32_t ctrl = r32(d, kRegCrtcControl + off);
    if ((ctrl & 1u) == 0u || ctrl == 0xFFFFFFFFu) return;

    // Wait for exit of current vblank if already in it (bounded)
    for (uint32_t i = 0; i < 100000u; ++i) {
        if ((r32(d, kRegCrtcStatus + off) & 1u) == 0u) break;
        asm volatile("" ::: "memory");
    }
    // Wait for start of next vblank (bounded)
    for (uint32_t i = 0; i < 200000u; ++i) {
        if ((r32(d, kRegCrtcStatus + off) & 1u) != 0u) break;
        const uint32_t pos = r32(d, kRegCrtcStatusPosition + off) & 0xFFFFu;
        const uint32_t vb  = r32(d, kRegCrtcVBlankStartEnd + off) & 0xFFFFu;
        if (vb != 0u && pos >= vb) break;
        asm volatile("" ::: "memory");
    }
}

uintptr_t gcn_detect_active_pipe(const GcnDev* d) {
    for (uint32_t pipe = 0; pipe < kMaxDcePipes; ++pipe) {
        const uintptr_t off = static_cast<uintptr_t>(pipe) * kDcePipeStride;
        const uint32_t crtc_ctrl = r32(d, kRegCrtcControl + off);
        const uint32_t grph_en   = r32(d, kRegGrphEnable + off);
        if (crtc_ctrl != 0xFFFFFFFFu && grph_en != 0xFFFFFFFFu &&
            (crtc_ctrl & 1u) != 0u && (grph_en & 1u) != 0u) {
            return off;
        }
    }
    return 0u;
}

bool gcn_hw_set_mode(FbDev* self, uint32_t width, uint32_t height, uint32_t bpp) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (bpp != 32u) return false;

    const VesaModeTiming* m = find_vesa_mode(width, height);
    if (!m) return false;

    const uint32_t pitch_px = (width + 63u) & ~63u;
    const uint32_t pitch_bytes = pitch_px * 4u;
    const size_t fb_bytes = static_cast<size_t>(pitch_bytes) * height;
    if (fb_bytes > d->base.vram_bytes) return false;

    const uintptr_t off = d->crtc_off;

    // Clear initial framebuffer VRAM before exposing it on scanout
    gcn_clear_vram(d, 0u, pitch_px, width, height);

    // Disable legacy VGA & lock CRTC updates
    w32(d, kRegD1VgaControl, 0u);
    w32(d, kRegVgaHdpControl, (1u << 4)); // VGA_MEMORY_DISABLE
    w32(d, kRegVgaRenderControl, 0u);
    w32(d, kRegCrtcMasterUpdateLock + off, 1u);
    w32(d, kRegCrtcUpdateLock + off, 1u);

    // Program DCE CRTC timings
    const uint32_t h_blank_start = m->h_total - m->h_sync_start + m->w;
    const uint32_t h_blank_end   = m->h_total - m->h_sync_start;
    const uint32_t v_blank_start = m->v_total - m->v_sync_start + m->h;
    const uint32_t v_blank_end   = m->v_total - m->v_sync_start;

    w32(d, kRegCrtcHTotal + off, m->h_total - 1u);
    w32(d, kRegCrtcHBlankStartEnd + off, (h_blank_end << 16) | (h_blank_start & 0xFFFFu));
    w32(d, kRegCrtcHSyncA + off, (m->h_sync_end - m->h_sync_start) << 16);
    w32(d, kRegCrtcHSyncACntl + off, m->hsync_pos ? 0u : 1u);

    w32(d, kRegCrtcVTotal + off, m->v_total - 1u);
    w32(d, kRegCrtcVBlankStartEnd + off, (v_blank_end << 16) | (v_blank_start & 0xFFFFu));
    w32(d, kRegCrtcVSyncA + off, (m->v_sync_end - m->v_sync_start) << 16);
    w32(d, kRegCrtcVSyncACntl + off, m->vsync_pos ? 0u : 1u);
    w32(d, kRegCrtcInterlaceCntl + off, 0u);
    w32(d, kRegCrtcBlankControl + off, 0u);

    // Program DCE GRPH primary surface (32bpp ARGB8888 linear)
    const uint32_t fb_mc_lo = static_cast<uint32_t>(d->vram_mc_base & 0xFFFFFF00u);
    const uint32_t fb_mc_hi = static_cast<uint32_t>((d->vram_mc_base >> 32) & 0xFFu);
    w32(d, kRegGrphEnable + off, 1u);
    w32(d, kRegGrphControl + off, (2u << 0) | (0u << 8)); // 32bpp ARGB8888, LINEAR_GENERAL
    w32(d, kRegGrphSwapCntl + off, 0u);
    w32(d, kRegGrphPrimaryAddrHi + off, fb_mc_hi);
    w32(d, kRegGrphPrimaryAddr + off, fb_mc_lo);
    w32(d, kRegGrphSecondaryAddrHi + off, fb_mc_hi);
    w32(d, kRegGrphSecondaryAddr + off, fb_mc_lo);
    w32(d, kRegGrphPitch + off, pitch_px);
    w32(d, kRegGrphSurfOffX + off, 0u);
    w32(d, kRegGrphSurfOffY + off, 0u);
    w32(d, kRegGrphXStart + off, 0u);
    w32(d, kRegGrphYStart + off, 0u);
    w32(d, kRegGrphXEnd + off, width);
    w32(d, kRegGrphYEnd + off, height);

    w32(d, kRegDesktopHeight + off, height);
    w32(d, kRegViewportStart + off, 0u);
    w32(d, kRegViewportSize + off, (width << 16) | height);

    w32(d, kRegCrtcControl + off, 1u); // CRTC_MASTER_EN
    w32(d, kRegCrtcUpdateLock + off, 0u);
    w32(d, kRegCrtcMasterUpdateLock + off, 0u);

    // Bounded wait for GRPH update latch
    for (uint32_t i = 0; i < 50000u; ++i) {
        if ((r32(d, kRegGrphUpdate + off) & (1u << 8)) == 0u) break;
        asm volatile("" ::: "memory");
    }

    d->base.width    = width;
    d->base.height   = height;
    d->base.pitch    = pitch_bytes;
    d->base.bpp      = 32u;
    d->base.fb_bytes = fb_bytes;
    return true;
}

bool gcn_hw_set_scanout(FbDev* self, uint32_t vram_off, bool vsync) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (vram_off >= d->base.vram_bytes) return false;

    gcn_hdp_flush(d);
    const uintptr_t off = d->crtc_off;
    const uint64_t surf_mc = d->vram_mc_base + vram_off;
    const uint32_t surf_lo = static_cast<uint32_t>(surf_mc & 0xFFFFFF00u);
    const uint32_t surf_hi = static_cast<uint32_t>((surf_mc >> 32) & 0xFFu);

    w32(d, kRegGrphFlipControl + off, vsync ? 0u : 1u);
    w32(d, kRegGrphUpdate + off, 1u << 16); // LOCK
    w32(d, kRegGrphPrimaryAddrHi + off, surf_hi);
    w32(d, kRegGrphPrimaryAddr + off, surf_lo);
    w32(d, kRegGrphSecondaryAddrHi + off, surf_hi);
    w32(d, kRegGrphSecondaryAddr + off, surf_lo);
    w32(d, kRegGrphUpdate + off, 0u); // UNLOCK

    if (vsync) {
        for (uint32_t i = 0; i < 200000u; ++i) {
            if ((r32(d, kRegGrphUpdate + off) & (1u << 8)) == 0u) break;
            asm volatile("" ::: "memory");
        }
        gcn_wait_vblank(d);
    }
    return true;
}

bool gcn_hw_cursor_set(FbDev* self, const uint32_t* argb64x64, uint32_t hot_x, uint32_t hot_y) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (d->cursor_va == 0) return false;
    auto* dst = reinterpret_cast<volatile uint32_t*>(d->cursor_va);
    if (argb64x64) {
        for (uint32_t i = 0; i < 64u * 64u; ++i) dst[i] = abi::cpu_to_le32(argb64x64[i]);
    } else {
        for (uint32_t i = 0; i < 64u * 64u; ++i) dst[i] = 0u;
    }
    gcn_hdp_flush(d);

    d->cur_hot_x = hot_x & 63u;
    d->cur_hot_y = hot_y & 63u;

    const uintptr_t off = d->crtc_off;
    const uint64_t cur_mc = d->vram_mc_base + d->cursor_vram_off;
    w32(d, kRegCurUpdate + off, 1u << 16);
    w32(d, kRegCurSurfaceAddrHi + off, static_cast<uint32_t>((cur_mc >> 32) & 0xFFu));
    w32(d, kRegCurSurfaceAddr + off, static_cast<uint32_t>(cur_mc & 0xFFFFFF00u));
    w32(d, kRegCurSize + off, (63u << 16) | 63u);
    w32(d, kRegCurHotSpot + off, (d->cur_hot_x << 16) | d->cur_hot_y);
    w32(d, kRegCurControl + off, (d->cur_visible ? 1u : 0u) | (2u << 8)); // 24bpp + premult alpha
    w32(d, kRegCurUpdate + off, 0u);
    return true;
}

bool gcn_hw_cursor_move(FbDev* self, int32_t x, int32_t y, bool visible) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    d->cur_x = x;
    d->cur_y = y;
    d->cur_visible = visible;

    const uintptr_t off = d->crtc_off;
    const uint32_t cx = (x < 0) ? 0u : static_cast<uint32_t>(x);
    const uint32_t cy = (y < 0) ? 0u : static_cast<uint32_t>(y);
    w32(d, kRegCurUpdate + off, 1u << 16);
    w32(d, kRegCurPosition + off, ((cx & 0xFFFFu) << 16) | (cy & 0xFFFFu));
    w32(d, kRegCurControl + off, (visible ? 1u : 0u) | (2u << 8));
    w32(d, kRegCurUpdate + off, 0u);
    return true;
}

// --- Dynamic Vertex Buffer Pool Allocator ---
uint64_t gcn_alloc_vb(GcnDev* d, uint32_t bytes, volatile uint32_t** out_cpu) {
    const uint32_t aligned = (bytes + 63u) & ~63u;
    if (d->vb_write_off + aligned > kVbPoolBytes) d->vb_write_off = 0u;
    const uint32_t off = d->vb_write_off;
    d->vb_write_off += aligned;
    *out_cpu = reinterpret_cast<volatile uint32_t*>(d->vb_va + off);
    return d->vram_mc_base + d->vb_vram_off + off;
}

// --- 3D Pipeline State Helpers ---
uint32_t gcn_map_cmp(uint32_t f) {
    switch (f) {
        case 0u: return kGcnCmpNever;
        case 1u: return kGcnCmpLess;
        case 2u: return kGcnCmpEqual;
        case 3u: return kGcnCmpLEqual;
        case 4u: return kGcnCmpGreater;
        case 5u: return kGcnCmpNotEqual;
        case 6u: return kGcnCmpGEqual;
        default: return kGcnCmpAlways;
    }
}

uint32_t gcn_map_stencil_op(uint32_t op) {
    switch (op) {
        case 1u: return kGcnStencilZero;
        case 2u: return kGcnStencilReplace;
        case 3u: return kGcnStencilIncrClamp;
        case 4u: return kGcnStencilDecrClamp;
        case 5u: return kGcnStencilInvert;
        case 6u: return kGcnStencilIncrWrap;
        case 7u: return kGcnStencilDecrWrap;
        default: return kGcnStencilKeep;
    }
}

uint32_t gcn_map_tex_fmt(uint8_t fmt) {
    switch (fmt) {
        case 1u: return kGcnImgFmt5_6_5;
        case 2u: return kGcnImgFmt4_4_4_4;
        case 3u: return kGcnImgFmt1_5_5_5;
        default: return kGcnImgFmt8_8_8_8;
    }
}

void gcn_emit_static_init(GcnDev* d) {
    if (d->pipeline_inited) return;
    gcn_init_base_shaders(d);
    gcn_emit_cache_sync(d, kCoherShIcActionEna | kCoherShKcActionEna |
                           kCoherTcActionEna | kCoherTcl1ActionEna);

    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };
    // Set CONTEXT_CONTROL (disable shadow load/save) and initialize all 3D context regs explicitly
    emit(pm4_type3(0x28u, 2u)); // PACKET3_CONTEXT_CONTROL
    emit(0x80000000u);
    emit(0x80000000u);
    // Screen-space direct (CLIP_DISABLE | DX_CLIP_SPACE_DEF=bit 19, VTX_XY/Z/W0_FMT)
    pm4_set_context_reg(emit, kCtxPaClClipCntl, (1u << 16) | (1u << 19));
    pm4_set_context_reg(emit, kCtxPaSuScModeCntl, 0u);
    pm4_set_context_reg(emit, kCtxPaClVteCntl, (1u << 8) | (1u << 9) | (1u << 10));
    pm4_set_context_reg(emit, kCtxPaSuVtxCntl, (1u << 0));
    pm4_set_context_reg(emit, kCtxPaScWindowOffset, 0u);
    pm4_set_context_reg(emit, kCtxPaScVportZmin0, f2u(0.0f));
    pm4_set_context_reg(emit, kCtxPaScVportZmax0, f2u(1.0f));
    pm4_set_context_reg(emit, kCtxPaClVportXscale0, f2u(512.0f));
    pm4_set_context_reg(emit, kCtxPaClVportXoffset0, f2u(512.0f));
    pm4_set_context_reg(emit, kCtxPaClVportYscale0, f2u(384.0f));
    pm4_set_context_reg(emit, kCtxPaClVportYoffset0, f2u(384.0f));
    pm4_set_context_reg(emit, kCtxPaClVportZscale0, f2u(1.0f));
    pm4_set_context_reg(emit, kCtxPaClVportZoffset0, f2u(0.0f));
    pm4_set_context_reg(emit, kCtxVgtMaxVtxIndx, 0xFFFFFFFFu);
    pm4_set_context_reg(emit, kCtxVgtMinVtxIndx, 0u);
    pm4_set_context_reg(emit, kCtxVgtIndxOffset, 0u);

    // Enable all CUs + max wave limit for VS & PS on CIK/VI (default CU_EN=0 / WAVE_LIMIT=0 hangs!)
    if (d->gen != GcnGen::kSi) {
        pm4_set_sh_reg(emit, kShSpiPgmRsrc3Vs, 0x003FFFFFu);
        pm4_set_sh_reg(emit, kShSpiPgmRsrc3Ps, 0x003FFFFFu);
    }
    // Essential PA / SC / DB / VGT defaults
    pm4_set_context_reg(emit, kCtxVgtShaderStagesEn, 0u);
    pm4_set_context_reg(emit, kCtxVgtPrimitiveIdEn, 0u);
    pm4_set_context_reg(emit, 0x28A40u, 0u);     // VGT_GS_MODE
    pm4_set_context_reg(emit, 0x28A94u, 0u);     // VGT_MULTI_PRIM_IB_RESET_EN
    pm4_set_context_reg(emit, 0x28AA0u, 0u);     // VGT_INSTANCE_STEP_RATE_0
    pm4_set_context_reg(emit, 0x28AA4u, 0u);     // VGT_INSTANCE_STEP_RATE_1
    pm4_set_context_reg(emit, 0x28AA8u, 0x7Fu);  // SI/CIK/VI IA_MULTI_VGT_PARAM (PRIMGROUP_SIZE=127)
    pm4_set_context_reg(emit, 0x28A6Cu, 0u);         // VGT_GS_OUT_PRIM_TYPE
    pm4_set_context_reg(emit, 0x28C40u, 0u);         // PA_SC_SHADER_CONTROL
    for (uint32_t i = 1u; i < 8u; ++i) {
        pm4_set_context_reg(emit, 0x28C70u + i * 0x3Cu, 0u); // CB_COLOR1..7_INFO = INVALID
    }
    pm4_set_context_reg(emit, 0x28AB4u, 0u);     // VGT_REUSE_OFF
    pm4_set_context_reg(emit, 0x28AB8u, 0u);     // VGT_VTX_CNT_EN
    pm4_set_context_reg(emit, 0x28B94u, 0u); // VGT_STRMOUT_CONFIG
    pm4_set_context_reg(emit, 0x28B98u, 0u); // VGT_STRMOUT_BUFFER_CONFIG
    pm4_set_context_reg(emit, 0x28BE8u, f2u(1.0f)); // PA_CL_GB_VERT_CLIP_ADJ
    pm4_set_context_reg(emit, 0x28BECu, f2u(1.0f)); // PA_CL_GB_VERT_DISC_ADJ
    pm4_set_context_reg(emit, 0x28BF0u, f2u(1.0f)); // PA_CL_GB_HORZ_CLIP_ADJ
    pm4_set_context_reg(emit, 0x28BF4u, f2u(1.0f)); // PA_CL_GB_HORZ_DISC_ADJ
    pm4_set_context_reg(emit, 0x286D4u, 0u); // SPI_INTERP_CONTROL_0
    pm4_set_context_reg(emit, 0x286E8u, 0u); // SPI_TMPRING_SIZE
    pm4_set_context_reg(emit, 0x28350u, 0u); // PA_SC_RASTER_CONFIG (Kabini 1SE/1SH/1RB = 0)
    pm4_set_context_reg(emit, 0x28354u, 0u); // PA_SC_RASTER_CONFIG_1
    pm4_set_context_reg(emit, kCtxVgtVertexReuseBlockCntl, 14u);
    pm4_set_context_reg(emit, kCtxVgtOutDeallocCntl, 16u);
    pm4_set_context_reg(emit, kCtxDbRenderControl, 0u);
    pm4_set_context_reg(emit, kCtxDbCountControl, 0u);
    pm4_set_context_reg(emit, kCtxDbRenderOverride, (2u << 0) | (2u << 2) | (2u << 4)); // FORCE_HIZ/HIS_DISABLE
    pm4_set_context_reg(emit, 0x28010u, 0u); // DB_RENDER_OVERRIDE2
    pm4_set_context_reg(emit, 0x28020u, f2u(0.0f)); // DB_DEPTH_BOUNDS_MIN
    pm4_set_context_reg(emit, 0x28024u, f2u(1.0f)); // DB_DEPTH_BOUNDS_MAX
    pm4_set_context_reg(emit, 0x28ABCu, 0u); // DB_HTILE_SURFACE
    pm4_set_context_reg(emit, 0x28AC0u, 0u); // DB_PRELOAD_CONTROL
    pm4_set_context_reg(emit, 0x28AC8u, 0u); // DB_SRESULTS_COMPARE_STATE0
    pm4_set_context_reg(emit, 0x28ACCu, 0u); // DB_SRESULTS_COMPARE_STATE1
    pm4_set_context_reg(emit, kCtxDbEqaa, 0u);
    pm4_set_context_reg(emit, kCtxDbShaderControl, (1u << 4) | (1u << 12)); // EARLY_Z_THEN_LATE_Z | EXEC_ON_NOOP
    pm4_set_context_reg(emit, kCtxPaClVsOutCntl, 0u);
    pm4_set_context_reg(emit, 0x28820u, 0u); // PA_CL_NANINF_CNTL
    pm4_set_context_reg(emit, 0x28A00u, 0x04000400u); // PA_SU_POINT_SIZE (128x128 px)
    pm4_set_context_reg(emit, 0x28A04u, 0xFFFF0000u); // PA_SU_POINT_MINMAX
    pm4_set_context_reg(emit, 0x28A0Cu, 0x00000008u); // PA_SU_LINE_CNTL
    pm4_set_context_reg(emit, 0x28B78u, 0u); // PA_SU_POLY_OFFSET_DB_FMT_CNTL
    pm4_set_context_reg(emit, 0x28BD4u, 0u); // PA_SC_CENTROID_PRIORITY_0
    pm4_set_context_reg(emit, 0x28BD8u, 0u); // PA_SC_CENTROID_PRIORITY_1
    pm4_set_context_reg(emit, 0x28BDCu, 0u); // PA_SC_LINE_CNTL
    for (uint32_t i = 0; i < 16u; ++i) {
        pm4_set_context_reg(emit, 0x28BF8u + i * 4u, 0u); // PA_SC_AA_SAMPLE_LOCS_PIXEL_*
    }
    for (uint32_t i = 0; i < 4u; ++i) {
        pm4_set_context_reg(emit, 0x28210u + i * 8u, 0u);          // PA_SC_CLIPRECT_i_TL
        pm4_set_context_reg(emit, 0x28214u + i * 8u, 0x3FFF3FFFu); // PA_SC_CLIPRECT_i_BR
    }
    pm4_set_context_reg(emit, 0x28C7Cu, 0u); // CB_COLOR0_CMASK
    pm4_set_context_reg(emit, 0x28C80u, 0u); // CB_COLOR0_CMASK_SLICE
    pm4_set_context_reg(emit, 0x28C84u, 0u); // CB_COLOR0_FMASK
    pm4_set_context_reg(emit, 0x28C88u, 0u); // CB_COLOR0_FMASK_SLICE
    pm4_set_context_reg(emit, kCtxPaSuHwScreenOffset, 0u);
    pm4_set_context_reg(emit, kCtxPaScCliprectRule, 0xFFFFu);
    pm4_set_context_reg(emit, kCtxPaScEdgerule, 0xAAAAAAAAu);
    pm4_set_context_reg(emit, kCtxPaScModeCntl0, 0u);
    pm4_set_context_reg(emit, kCtxPaScModeCntl1, (1u << 26) | (1u << 27)); // FORCE_EOV_CNTDWN | FORCE_EOV_REZ
    pm4_set_context_reg(emit, kCtxPaScAaConfig, 0u);
    pm4_set_context_reg(emit, kCtxPaScAaMaskX0Y0X1Y0, 0xFFFFFFFFu);
    pm4_set_context_reg(emit, kCtxPaScAaMaskX0Y1X1Y1, 0xFFFFFFFFu);

    // SPI VS -> PS wiring (4 params: COLOR=0, SPEC=1, UV0=2, UV1=3)
    pm4_set_context_reg(emit, kCtxSpiVsOutConfig, (3u << 1)); // VS_EXPORT_COUNT = 3 (4 params)
    for (uint32_t i = 0; i < 4u; ++i) {
        pm4_set_context_reg(emit, kCtxSpiPsInputCntl0 + i * 4u, i & 0xFFu);
    }
    pm4_set_context_reg(emit, kCtxSpiPsInputEna, (1u << 1));   // PERSP_CENTER_ENA
    pm4_set_context_reg(emit, kCtxSpiPsInputAddr, (1u << 1));  // PERSP_CENTER_ENA
    pm4_set_context_reg(emit, kCtxSpiPsInControl, 4u);         // NUM_INTERP = 4
    pm4_set_context_reg(emit, kCtxSpiBarycCntl, 0u);
    pm4_set_context_reg(emit, kCtxSpiShaderPosFormat, 4u);     // POS0 = SPI_SHADER_4COMP (4)
    pm4_set_context_reg(emit, kCtxSpiShaderZFormat, 0u);
    pm4_set_context_reg(emit, kCtxSpiShaderColFormat, 9u);     // COL0 = SPI_SHADER_32_ABGR (9)

    d->pipeline_inited = true;
}

void gcn_emit_cb_surface(GcnDev* d, uint32_t dst_vram_off, uint32_t pitch_px, uint32_t height_px) {
    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };
    const uint64_t cb_mc = d->vram_mc_base + dst_vram_off;
    const uint32_t pitch_tile = ((pitch_px + 7u) >> 3);
    const uint32_t slice_tile = pitch_tile * ((height_px + 7u) >> 3);
    const uint32_t cb_pitch = (pitch_tile > 0u ? pitch_tile - 1u : 0u) & 0x7FFu;
    const uint32_t cb_slice = (slice_tile > 0u ? slice_tile - 1u : 0u) & 0x3FFFFFu;
    // CB_COLOR0_INFO: FORMAT=8_8_8_8(10<<2), NUMBER_TYPE=UNORM(0<<8),
    //                 COMP_SWAP=SWAP_ALT(1<<11 for BGRA), BLEND_CLAMP(1<<15)
    // Uses CB_COLOR0_ATTRIB.TILE_MODE_INDEX=8 (ARRAY_LINEAR_ALIGNED).
    const uint32_t cb_info = (kGcnCbFmt8_8_8_8 << 2) | (1u << 11) | (1u << 15);

    pm4_set_context_reg(emit, kCtxCbColor0Base, static_cast<uint32_t>(cb_mc >> 8));
    pm4_set_context_reg(emit, kCtxCbColor0Pitch, cb_pitch);
    pm4_set_context_reg(emit, kCtxCbColor0Slice, cb_slice);
    pm4_set_context_reg(emit, kCtxCbColor0View, 0u);
    pm4_set_context_reg(emit, kCtxCbColor0Info, cb_info);
    pm4_set_context_reg(emit, kCtxCbColor0Attrib, 8u); // TILE_MODE_INDEX=8 (LINEAR_ALIGNED)
}

void gcn_emit_vb_user_data(GcnDev* d, uint64_t vb_mc, uint32_t vb_bytes, uint32_t stride) {
    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };
    uint32_t vdesc[8]{};
    // S0..S3: float4 V# for POS / UV0 / UV1 (DST_SEL = X=4, Y=5, Z=6, W=7)
    vdesc[0] = static_cast<uint32_t>(vb_mc & 0xFFFFFFFFu);
    vdesc[1] = static_cast<uint32_t>((vb_mc >> 32) & 0xFFFFu) | ((stride & 0x3FFFu) << 16);
    vdesc[2] = vb_bytes;
    vdesc[3] = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) |
               (kGcnBufNumFloat << 12) | (kGcnBufFmt32_32_32_32 << 15);
    // S4..S7: 8_8_8_8_UNORM BGRA->RGBA V# for COLOR / SPEC (X=R=6, Y=G=5, Z=B=4, W=A=7)
    vdesc[4] = vdesc[0];
    vdesc[5] = vdesc[1];
    vdesc[6] = vdesc[2];
    vdesc[7] = (6u << 0) | (5u << 3) | (4u << 6) | (7u << 9) |
               (0u << 12) | (10u << 15); // NUM_FORMAT=UNORM(0), DATA_FORMAT=8_8_8_8(10)
    pm4_set_sh_reg_seq(emit, kShSpiUserDataVs0, vdesc, 8u);
}

void gcn_fill_tex_desc(GcnDev* d, uint32_t unit, uint32_t tex_vram_off,
                       uint32_t tex_w, uint32_t tex_h, bool linear,
                       bool clamp_u, bool clamp_v, bool mirror_u, bool mirror_v, bool mipmap,
                       volatile uint32_t* dst12) {
    const uint8_t fmt = d->tex_fmt[unit & 1u];
    const uint32_t img_fmt = gcn_map_tex_fmt(fmt);
    uint64_t tex_mc = d->vram_mc_base + tex_vram_off;
    uint32_t pitch_px = tex_w;

    // CIK linear texture fetch requires >= 64-byte row pitch (32 pixels at 16bpp, 16 at 32bpp)
    // and 256-byte base address alignment (tdesc[0] = tex_mc >> 8).
    // Repack narrow linear textures into the dynamic VRAM scratch pool with 64-byte row pitch.
    const uint32_t bpp_bytes = (fmt != 0u) ? 2u : 4u;
    const uint32_t align_px = 64u / bpp_bytes;
    if ((tex_w & (align_px - 1u)) != 0u && d->base.pixels) {
        const uint32_t pw = (tex_w + align_px - 1u) & ~(align_px - 1u);
        const uint64_t need = static_cast<uint64_t>(pw) * tex_h * bpp_bytes;
        if (need <= 32768u) {
            d->vb_write_off = (d->vb_write_off + 255u) & ~255u;
            volatile uint32_t* scratch32 = nullptr;
            const uint64_t scratch_mc = gcn_alloc_vb(d, static_cast<uint32_t>(need), &scratch32);
            if (bpp_bytes == 2u) {
                const auto* src16 = reinterpret_cast<const volatile uint16_t*>(
                    reinterpret_cast<const volatile uint8_t*>(d->base.pixels) + tex_vram_off);
                auto* dst16 = reinterpret_cast<volatile uint16_t*>(scratch32);
                for (uint32_t row = 0u; row < tex_h; ++row) {
                    for (uint32_t col = 0u; col < tex_w; ++col) {
                        dst16[row * pw + col] = src16[row * tex_w + col];
                    }
                }
            } else {
                const auto* src32 = d->base.pixels + (tex_vram_off / 4u);
                for (uint32_t row = 0u; row < tex_h; ++row) {
                    for (uint32_t col = 0u; col < tex_w; ++col) {
                        scratch32[row * pw + col] = src32[row * tex_w + col];
                    }
                }
            }
            tex_mc = scratch_mc;
            pitch_px = pw;
        }
    }

    const uint32_t max_mip = (mipmap && d->tex_mips[unit & 1u] > 1u && pitch_px == tex_w)
                                 ? static_cast<uint32_t>(d->tex_mips[unit & 1u] - 1u) : 0u;

    // 8-dword GCN Image Resource Descriptor (T#) using TILE_MODE_INDEX=9 (LINEAR_GENERAL)
    uint32_t tdesc[8]{};
    tdesc[0] = static_cast<uint32_t>(tex_mc >> 8);
    tdesc[1] = static_cast<uint32_t>((tex_mc >> 40) & 0xFFu) |
               ((img_fmt & 0x3Fu) << 20) | ((kGcnImgNumUnorm & 0xFu) << 26);
    tdesc[2] = ((tex_w - 1u) & 0x3FFFu) | (((tex_h - 1u) & 0x3FFFu) << 14);
    const uint32_t sw = (fmt == 1u)
                            ? ((6u << 0) | (5u << 3) | (4u << 6) | (1u << 9))  // RGB565: Z=R, Y=G, X=B, W=1.0
                            : ((6u << 0) | (5u << 3) | (4u << 6) | (7u << 9)); // ARGB8888/4444/1555: Z=R, Y=G, X=B, W=A
    tdesc[3] = sw | (max_mip << 16) | (9u << 20) | (9u << 28); // TILING_INDEX=9 (LINEAR_GENERAL), TYPE=2D(9)
    tdesc[4] = ((pitch_px > 0u ? (pitch_px - 1u) : 0u) & 0x3FFFu) << 13; // PITCH[26:13], DEPTH[12:0]=0
    tdesc[5] = 0u;
    tdesc[6] = 0u;
    tdesc[7] = 0u;

    auto clamp_mode = [](bool clamp, bool mirror) -> uint32_t {
        if (clamp) return 2u;  // SQ_TEX_CLAMP_LAST_TEXEL
        if (mirror) return 1u; // SQ_TEX_MIRROR
        return 0u;             // SQ_TEX_WRAP
    };
    const uint32_t filt = linear ? 1u : 0u;
    const uint32_t mip_f = mipmap ? (linear ? 2u : 1u) : 0u;
    uint32_t sdesc[4]{};
    sdesc[0] = (clamp_mode(clamp_u, mirror_u) << 0) |
               (clamp_mode(clamp_v, mirror_v) << 3);
    sdesc[1] = (max_mip << 12);
    sdesc[2] = (filt << 20) | (filt << 22) | (mip_f << 24);
    sdesc[3] = 0u;

    for (uint32_t i = 0; i < 8u; ++i) dst12[i] = abi::cpu_to_le32(tdesc[i]);
    for (uint32_t i = 0; i < 4u; ++i) dst12[8u + i] = abi::cpu_to_le32(sdesc[i]);
}

void gcn_emit_shader_pgm(GcnDev* d, uint32_t lo_reg, uint64_t pgm_mc,
                         uint32_t rsrc1, uint32_t rsrc2) {
    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };
    uint32_t vals[4] = {
        static_cast<uint32_t>(pgm_mc >> 8),
        static_cast<uint32_t>(pgm_mc >> 40),
        rsrc1,
        rsrc2,
    };
    pm4_set_sh_reg_seq(emit, lo_reg, vals, 4u);
}

void gcn_emit_draw(GcnDev* d, uint32_t prim_type, uint32_t vtx_count) {
    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };
    gcn_emit_prim_type(d, prim_type);
    emit(pm4_type3(kPm4NumInstances, 1u));
    emit(1u);
    emit(pm4_type3(kPm4DrawIndexAuto, 2u));
    emit(vtx_count);
    emit(2u); // VGT_DRAW_INITIATOR: DI_SRC_SEL_AUTO_INDEX
}

void gcn_emit_3d_state(GcnDev* d, uint32_t dst_vram_off, uint32_t pitch_px,
                       uint32_t z_vram_off, bool z_write, uint32_t tex_count,
                       uint32_t tex0_off, uint32_t tex0_w, uint32_t tex0_h,
                       uint32_t tex1_off, uint32_t tex1_w, uint32_t tex1_h,
                       uint32_t tex1_flags, uint64_t vb_mc, uint32_t vb_bytes, uint32_t stride) {
    gcn_emit_static_init(d);
    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };

    const uint32_t st = d->state_flags;
    const uint32_t fb_h = (d->base.height > 0u) ? d->base.height : 768u;

    uint32_t ps_pool_off = kShPsDyn3d;
    if (d->bound_fs_id != 0u) {
        for (size_t i = 0; i < kMaxGcnShaders; ++i) {
            if (d->shader_valid[i] && d->shader_ids[i] == d->bound_fs_id) {
                ps_pool_off = kShPsTgsiBase + static_cast<uint32_t>(i) * kShPsTgsiStride;
                break;
            }
        }
    }
    if (ps_pool_off == kShPsDyn3d) {
        const uint32_t prev_key = d->last_ps_key;
        gcn_compile_dyn_ps(d, tex_count, tex1_flags);
        if (d->last_ps_key != prev_key) {
            gcn_emit_cache_sync(d, kCoherShIcActionEna | kCoherShKcActionEna |
                                   kCoherTcActionEna | kCoherTcl1ActionEna);
        }
    } else if (d->state_dirty) {
        gcn_emit_cache_sync(d, kCoherShIcActionEna | kCoherShKcActionEna |
                               kCoherTcActionEna | kCoherTcl1ActionEna);
    }

    if (d->state_dirty || d->last_dst_off != dst_vram_off || d->last_pitch != pitch_px) {
        gcn_emit_cb_surface(d, dst_vram_off, pitch_px, fb_h);
        d->last_dst_off = dst_vram_off;
        d->last_pitch = pitch_px;
    }

    const bool z_en = (z_vram_off != 0xFFFFFFFFu && z_vram_off < d->base.vram_bytes) &&
                      ((st & abi::k3dStateDepthTest) != 0u);
    const bool z_wr = (z_vram_off != 0xFFFFFFFFu && z_vram_off < d->base.vram_bytes) &&
                      (z_write || ((st & abi::k3dStateDepthWrite) != 0u));
    const bool st_en = (z_vram_off != 0xFFFFFFFFu && z_vram_off < d->base.vram_bytes) &&
                       d->z24s8 && ((st & abi::k3dStateStencilTest) != 0u);
    bool has_z = (z_en || z_wr || st_en);
    if (d->state_dirty || d->last_z_off != (has_z ? z_vram_off : 0xFFFFFFFFu)) {
        uint32_t z_h = fb_h;
        if (has_z && d->last_z_clear_off == z_vram_off && d->last_z_clear_h > 0u && d->last_z_clear_h < z_h) {
            z_h = d->last_z_clear_h;
        }
        const uint32_t pitch_tile = ((pitch_px + 7u) >> 3);
        const uint32_t height_tile = ((z_h + 7u) >> 3);
        const uint32_t slice_tile = pitch_tile * height_tile;
        // Inside a 4B/px Z24S8 BO, place Z_16 (2B/px) at offset 0 and S_8 (1B/px) right after it (256B aligned).
        const uint64_t z16_bytes = ((static_cast<uint64_t>(pitch_tile) * 8u * height_tile * 8u * 2u) + 255u) & ~uint64_t(255u);
        const uint64_t s8_bytes  = d->z24s8 ? (static_cast<uint64_t>(pitch_tile) * 8u * height_tile * 8u) : 0u;
        const uint64_t bo_limit  = static_cast<uint64_t>(pitch_px) * z_h * (d->z24s8 ? 4u : 2u);
        const bool z_fits = has_z &&
                            (static_cast<uint64_t>(z_vram_off) + z16_bytes <= d->base.vram_bytes) &&
                            (z16_bytes <= bo_limit);
        const bool s_fits = z_fits && d->z24s8 &&
                            (static_cast<uint64_t>(z_vram_off) + z16_bytes + s8_bytes <= d->base.vram_bytes) &&
                            (z16_bytes + s8_bytes <= bo_limit);
        if (z_fits) {
            const uint64_t db_mc = d->vram_mc_base + z_vram_off;
            const uint64_t st_mc = db_mc + z16_bytes;
            pm4_set_context_reg(emit, kCtxDbZInfo, kGcnDepthFmt16);
            pm4_set_context_reg(emit, kCtxDbStencilInfo, s_fits ? 1u : 0u);
            pm4_set_context_reg(emit, kCtxDbZReadBase, static_cast<uint32_t>(db_mc >> 8));
            pm4_set_context_reg(emit, kCtxDbZWriteBase, static_cast<uint32_t>(db_mc >> 8));
            pm4_set_context_reg(emit, kCtxDbStencilReadBase, static_cast<uint32_t>(st_mc >> 8));
            pm4_set_context_reg(emit, kCtxDbStencilWriteBase, static_cast<uint32_t>(st_mc >> 8));
            pm4_set_context_reg(emit, kCtxDbDepthSize, (pitch_tile > 0u ? pitch_tile - 1u : 0u) & 0x7FFu);
            pm4_set_context_reg(emit, kCtxDbDepthSlice, (slice_tile > 0u ? slice_tile - 1u : 0u) & 0x3FFFFFu);
            pm4_set_context_reg(emit, kCtxDbDepthView, 0u);
        } else {
            has_z = false;
            pm4_set_context_reg(emit, kCtxDbZInfo, 0u);
            pm4_set_context_reg(emit, kCtxDbStencilInfo, 0u);
        }
        d->last_z_off = has_z ? z_vram_off : 0xFFFFFFFFu;
    }

    if (d->state_dirty) {
        const uint32_t col_mask = (st & abi::k3dStateNoColorWrite) ? 0u : 0xFu;
        pm4_set_context_reg(emit, kCtxCbTargetMask, col_mask);
        pm4_set_context_reg(emit, kCtxCbShaderMask, 0xFu);

        const bool blend_en = (st & abi::k3dStateBlend) != 0u;
        uint32_t src_b = kGcnBlendSrcAlpha, dst_b = kGcnBlendOneMinusSrcA;
        if (st & abi::k3dStateBlendAdd)         { src_b = kGcnBlendOne; dst_b = kGcnBlendOne; }
        else if (st & abi::k3dStateBlendMul2x)  { src_b = kGcnBlendDstColor; dst_b = kGcnBlendSrcColor; }
        else if (st & abi::k3dStateBlendMul)    { src_b = kGcnBlendDstColor; dst_b = kGcnBlendZero; }
        else if (st & abi::k3dStateBlendSrcCol) { src_b = kGcnBlendOneMinusDstCol; dst_b = kGcnBlendOneMinusSrcCol; }
        else if (st & abi::k3dStateBlendDstA)   { src_b = kGcnBlendDstAlpha; dst_b = kGcnBlendOneMinusDstA; }

        const uint32_t blend_reg = (src_b << 0) | (0u << 5) | (dst_b << 8) |
                                   (src_b << 16) | (0u << 21) | (dst_b << 24) |
                                   (blend_en ? (1u << 30) : 0u);
        pm4_set_context_reg(emit, kCtxCbBlend0Control, blend_reg);
        pm4_set_context_reg(emit, kCtxCbColorControl, (0xCCu << 16) | (1u << 4)); // CB_NORMAL

        const bool z_en = has_z && ((st & abi::k3dStateDepthTest) != 0u);
        const bool z_wr = has_z && (z_write || ((st & abi::k3dStateDepthWrite) != 0u));
        uint32_t z_func = kGcnCmpLess;
        if (st & abi::k3dStateDepthAlways)    z_func = kGcnCmpAlways;
        else if (st & abi::k3dStateDepthLeq)  z_func = kGcnCmpLEqual;
        else if (st & abi::k3dStateDepthGeq)  z_func = kGcnCmpGEqual;
        else if (st & abi::k3dStateDepthGt)   z_func = kGcnCmpGreater;
        else if (st & abi::k3dStateDepthEq)   z_func = kGcnCmpEqual;
        else if (st & abi::k3dStateDepthNeq)  z_func = kGcnCmpNotEqual;

        const uint32_t db_cntl = (st_en ? (1u << 0) : 0u) |
                                 (z_en ? (1u << 1) : 0u) |
                                 (z_wr ? (1u << 2) : 0u) |
                                 ((z_func & 7u) << 4) |
                                 ((gcn_map_cmp(d->stencil_func) & 7u) << 8);
        pm4_set_context_reg(emit, kCtxDbDepthControl, db_cntl);
        const uint32_t st_ops = (gcn_map_stencil_op(d->stencil_sfail) << 0) |
                                (gcn_map_stencil_op(d->stencil_zpass) << 4) |
                                (gcn_map_stencil_op(d->stencil_zfail) << 8);
        pm4_set_context_reg(emit, kCtxDbStencilControl, st_ops);
        const uint32_t st_ref = static_cast<uint32_t>(d->stencil_ref) |
                                (static_cast<uint32_t>(d->stencil_mask) << 8) |
                                (static_cast<uint32_t>(d->stencil_writemask) << 16);
        pm4_set_context_reg(emit, kCtxDbStencilRefMask, st_ref);
        pm4_set_context_reg(emit, kCtxDbStencilRefMaskBf, st_ref);

        uint32_t sx0 = 0u, sy0 = 0u, sx1 = pitch_px, sy1 = fb_h;
        if ((st & abi::k3dStateScissor) != 0u && d->sc_w > 0u && d->sc_h > 0u) {
            sx0 = d->sc_x;
            sy0 = d->sc_y;
            sx1 = d->sc_x + d->sc_w;
            sy1 = d->sc_y + d->sc_h;
        }
        const uint32_t tl = (sx0 & 0x7FFFu) | ((sy0 & 0x7FFFu) << 16);
        const uint32_t br = (sx1 & 0x7FFFu) | ((sy1 & 0x7FFFu) << 16);
        pm4_set_context_reg(emit, kCtxPaScScreenScissorTl, tl);
        pm4_set_context_reg(emit, kCtxPaScScreenScissorBr, br);
        pm4_set_context_reg(emit, kCtxPaScWindowScissorTl, tl | (1u << 31));
        pm4_set_context_reg(emit, kCtxPaScWindowScissorBr, br);
        pm4_set_context_reg(emit, kCtxPaScGenericScissorTl, tl | (1u << 31));
        pm4_set_context_reg(emit, kCtxPaScGenericScissorBr, br);
        pm4_set_context_reg(emit, kCtxPaScVportScissor0Tl, tl | (1u << 31));
        pm4_set_context_reg(emit, kCtxPaScVportScissor0Br, br);
        const bool alpha_en = (st & abi::k3dStateAlphaTest) != 0u;
        pm4_set_context_reg(emit, kCtxDbShaderControl,
                            (1u << 4) | (alpha_en ? (1u << 6) : 0u)); // EARLY_Z_THEN_LATE_Z | KILL_ENABLE
        d->state_dirty = false;
    }

    // Build VRAM texture descriptor table (T#0, S#0, T#1, S#1) when texturing is active
    uint64_t desc_mc = 0u;
    if (tex_count >= 1u) {
        volatile uint32_t* dtab = nullptr;
        desc_mc = gcn_alloc_vb(d, 24u * 4u, &dtab);
        const bool lin = (st & abi::k3dStateTexFilterLin) != 0u;
        gcn_fill_tex_desc(d, 0u, tex0_off, tex0_w, tex0_h, lin,
                          (st & abi::k3dStateTexClampU) != 0u,
                          (st & abi::k3dStateTexClampV) != 0u,
                          (st & abi::k3dStateTexMirrorU) != 0u,
                          (st & abi::k3dStateTexMirrorV) != 0u,
                          (st & abi::k3dStateTexMipmap) != 0u,
                          dtab);
        if (tex_count >= 2u) {
            gcn_fill_tex_desc(d, 1u, tex1_off, tex1_w, tex1_h, lin,
                              (tex1_flags & abi::kDualTex1ClampU) != 0u,
                              (tex1_flags & abi::kDualTex1ClampV) != 0u,
                              false, false, false,
                              dtab + 12u);
        }
        gcn_hdp_flush(d);
        if (d->last_tex0_off != tex0_off || (tex_count >= 2u && d->last_tex1_off != tex1_off)) {
            gcn_emit_cache_sync(d, kCoherTcActionEna | kCoherTcl1ActionEna);
            d->last_tex0_off = tex0_off;
            if (tex_count >= 2u) d->last_tex1_off = tex1_off;
        }
    }
    d->last_tex_count = tex_count;

    // PS User SGPRs: S0..S1 = desc_mc, S2 = alpha_ref, S3..S5 = FogRGB
    const float inv255 = 1.0f / 255.0f;
    uint32_t ps_sgprs[6] = {
        static_cast<uint32_t>(desc_mc & 0xFFFFFFFFu),
        static_cast<uint32_t>(desc_mc >> 32),
        f2u(static_cast<float>(d->alpha_ref) * inv255),
        f2u(static_cast<float>((d->fog_rgb >> 16) & 0xFFu) * inv255),
        f2u(static_cast<float>((d->fog_rgb >> 8)  & 0xFFu) * inv255),
        f2u(static_cast<float>( d->fog_rgb        & 0xFFu) * inv255),
    };
    pm4_set_sh_reg_seq(emit, kShSpiUserDataPs0, ps_sgprs, 6u);

    // Bind VS & PS programs + VB user data
    const uint32_t vs_off = (tex_count >= 2u) ? kShVsTex2 : (tex_count == 1u ? kShVsTex1 : kShVsGouraud);
    const uint32_t ps_vgprs = (ps_pool_off == kShPsDyn3d) ? 7u : 15u; // 32 VGPRs for dyn PS, 64 for TGSI PS
    gcn_emit_shader_pgm(d, kShSpiPgmLoVs, d->vram_mc_base + d->shader_vram_off + vs_off,
                        (7u << 0) | (1u << 6) | (0xC0u << 12), (8u << 1)); // 32 VGPRs, 16 SGPRs, 8 user SGPRs
    gcn_emit_shader_pgm(d, kShSpiPgmLoPs, d->vram_mc_base + d->shader_vram_off + ps_pool_off,
                        (ps_vgprs << 0) | (2u << 6) | (0xC0u << 12), (6u << 1)); // 24 SGPRs, 6 user SGPRs
    gcn_emit_vb_user_data(d, vb_mc, vb_bytes, stride);
}

// --- Hardware 2D Acceleration (CP_DMA / DMA_DATA when CP is live) ---
bool gcn_emit_dma_copy(GcnDev* d, uint64_t dst_mc, uint64_t src_mc, uint32_t bytes) {
    if (!d->ring_ready || bytes == 0u) return false;
    constexpr uint32_t kMaxDmaChunk = 0x1FFFFCu; // 4-byte aligned max <= 21-bit byte count (0x1FFFFF)
    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };
    uint32_t off = 0u;
    while (off < bytes) {
        const uint32_t chunk = (bytes - off > kMaxDmaChunk) ? kMaxDmaChunk : (bytes - off);
        const uint64_t s = src_mc + off;
        const uint64_t t = dst_mc + off;
        if (!gcn_ring_wait_space(d, 12u)) return false;
        if (d->gen == GcnGen::kSi) {
            // SI PACKET3_CP_DMA (5 payload dwords)
            emit(pm4_type3(kPm4CpDma, 5u));
            emit(static_cast<uint32_t>(s & 0xFFFFFFFFu));
            emit(static_cast<uint32_t>((s >> 32) & 0xFFu) | (1u << 31)); // CP_SYNC
            emit(static_cast<uint32_t>(t & 0xFFFFFFFFu));
            emit(static_cast<uint32_t>((t >> 32) & 0xFFu));
            emit(chunk);
        } else {
            // CIK / VI PACKET3_DMA_DATA (6 payload dwords)
            emit(pm4_type3(kPm4DmaData, 6u));
            emit((0u << 29) | (0u << 20) | (1u << 31)); // SRC=ADDR, DST=ADDR, CP_SYNC
            emit(static_cast<uint32_t>(s & 0xFFFFFFFFu));
            emit(static_cast<uint32_t>(s >> 32));
            emit(static_cast<uint32_t>(t & 0xFFFFFFFFu));
            emit(static_cast<uint32_t>(t >> 32));
            emit(chunk);
        }
        off += chunk;
        if (off < bytes) gcn_ring_commit(d);
    }
    return true;
}

bool gcn_emit_dma_fill(GcnDev* d, uint64_t dst_mc, uint32_t data32, uint32_t bytes) {
    if (!d->ring_ready || bytes == 0u) return false;
    constexpr uint32_t kMaxDmaChunk = 0x1FFFFCu; // 4-byte aligned max <= 21-bit byte count (0x1FFFFF)
    auto emit = [d](uint32_t dw) { gcn_ring_emit(d, dw); };
    uint32_t off = 0u;
    while (off < bytes) {
        const uint32_t chunk = (bytes - off > kMaxDmaChunk) ? kMaxDmaChunk : (bytes - off);
        const uint64_t t = dst_mc + off;
        if (!gcn_ring_wait_space(d, 12u)) return false;
        if (d->gen == GcnGen::kSi) {
            emit(pm4_type3(kPm4CpDma, 5u));
            emit(data32);
            emit((2u << 29) | (1u << 31)); // SRC_SEL=DATA(2), CP_SYNC
            emit(static_cast<uint32_t>(t & 0xFFFFFFFFu));
            emit(static_cast<uint32_t>((t >> 32) & 0xFFu));
            emit(chunk);
        } else {
            emit(pm4_type3(kPm4DmaData, 6u));
            emit((2u << 29) | (0u << 20) | (1u << 31)); // SRC=DATA(2), DST=ADDR(0), CP_SYNC
            emit(data32);
            emit(0u);
            emit(static_cast<uint32_t>(t & 0xFFFFFFFFu));
            emit(static_cast<uint32_t>(t >> 32));
            emit(chunk);
        }
        off += chunk;
        if (off < bytes) gcn_ring_commit(d);
    }
    return true;
}

bool gcn_hw_fill_rect(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                      uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes) return false;

    const uint32_t px = rgb & 0x00FFFFFFu;
    if (x == 0u && w == pitch_px) {
        const uint64_t dst_mc = d->vram_mc_base + dst_vram_off + static_cast<uint64_t>(y) * pitch_px * 4u;
        const uint64_t total64 = static_cast<uint64_t>(w) * h * 4u;
        if (total64 <= d->base.vram_bytes - dst_vram_off && total64 <= 0xFFFFFFFFu) {
            if (!gcn_emit_dma_fill(d, dst_mc, px, static_cast<uint32_t>(total64))) return false;
            gcn_emit_cache_sync(d, kCoherCbActionEna | kCoherCb0DestBaseEna);
            gcn_ring_commit(d);
            return true;
        }
    }
    for (uint32_t row = 0; row < h; ++row) {
        const uint64_t dst_mc = d->vram_mc_base + dst_vram_off +
                                (static_cast<uint64_t>(y + row) * pitch_px + x) * 4u;
        if (!gcn_emit_dma_fill(d, dst_mc, px, w * 4u)) return false;
        if ((row & 63u) == 63u) gcn_ring_commit(d);
    }
    gcn_emit_cache_sync(d, kCoherCbActionEna | kCoherCb0DestBaseEna);
    gcn_ring_commit(d);
    return true;
}

bool gcn_hw_blit_2d(FbDev* self, uint32_t dst_vram_off, uint32_t src_vram_off, uint32_t pitch_px,
                    uint32_t dx, uint32_t dy, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || src_vram_off >= d->base.vram_bytes) return false;

    const bool reverse = (dst_vram_off == src_vram_off && dy > sy);
    for (uint32_t i = 0; i < h; ++i) {
        const uint32_t row = reverse ? (h - 1u - i) : i;
        const uint64_t dst_mc = d->vram_mc_base + dst_vram_off +
                                (static_cast<uint64_t>(dy + row) * pitch_px + dx) * 4u;
        const uint64_t src_mc = d->vram_mc_base + src_vram_off +
                                (static_cast<uint64_t>(sy + row) * pitch_px + sx) * 4u;
        if (!gcn_emit_dma_copy(d, dst_mc, src_mc, w * 4u)) return false;
        if ((i & 63u) == 63u) gcn_ring_commit(d);
    }
    gcn_ring_commit(d);
    return true;
}

bool gcn_hw_blit_mono1bpp(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          uint32_t fg_rgb, uint32_t bg_rgb,
                          const uint8_t* bits, size_t bits_len) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (!d->ring_ready || !bits || w == 0u || h == 0u || pitch_px == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || d->mono_va == 0) return false;
    const size_t row_bytes = (w + 7u) / 8u;
    if (bits_len < row_bytes * h) return false;
    if (static_cast<size_t>(w) * h * 4u > kMonoScratchBytes) return false;

    const uint32_t fg = abi::cpu_to_le32(fg_rgb & 0x00FFFFFFu);
    const uint32_t bg = abi::cpu_to_le32(bg_rgb & 0x00FFFFFFu);
    auto* scratch = reinterpret_cast<volatile uint32_t*>(d->mono_va);
    for (uint32_t row = 0; row < h; ++row) {
        const uint8_t* src_row = bits + row * row_bytes;
        volatile uint32_t* dst_row = scratch + row * w;
        for (uint32_t col = 0; col < w; ++col) {
            const bool set = ((src_row[col >> 3] >> (7u - (col & 7u))) & 1u) != 0u;
            dst_row[col] = set ? fg : bg;
        }
    }
    gcn_hdp_flush(d);

    for (uint32_t row = 0; row < h; ++row) {
        const uint64_t dst_mc = d->vram_mc_base + dst_vram_off +
                                (static_cast<uint64_t>(y + row) * pitch_px + x) * 4u;
        const uint64_t src_mc = d->vram_mc_base + d->mono_vram_off + static_cast<uint64_t>(row) * w * 4u;
        if (!gcn_emit_dma_copy(d, dst_mc, src_mc, w * 4u)) return false;
        if ((row & 63u) == 63u) gcn_ring_commit(d);
    }
    gcn_ring_commit(d);
    return true;
}

bool gcn_hw_clear_z16(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                      uint32_t w, uint32_t h, uint16_t z16) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u || z_vram_off >= d->base.vram_bytes) return false;
    d->last_z_clear_off = z_vram_off;
    d->last_z_clear_h   = h;
    const uint32_t zpair = static_cast<uint32_t>(z16) | (static_cast<uint32_t>(z16) << 16);
    for (uint32_t row = 0; row < h; ++row) {
        const uint64_t dst_mc = d->vram_mc_base + z_vram_off + static_cast<uint64_t>(row) * pitch_px * 2u;
        if (!gcn_emit_dma_fill(d, dst_mc, zpair, ((w + 1u) & ~1u) * 2u)) return false;
        if ((row & 63u) == 63u) gcn_ring_commit(d);
    }
    gcn_emit_cache_sync(d, kCoherDbActionEna | kCoherDbDestBaseEna);
    gcn_ring_commit(d);
    return true;
}

bool gcn_hw_clear_z24s8(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                        uint32_t w, uint32_t h, uint32_t z24_s8, uint32_t clear_mask) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u || z_vram_off >= d->base.vram_bytes) return false;
    const uint32_t pitch_tile = ((pitch_px + 7u) >> 3);
    const uint32_t height_tile = ((h + 7u) >> 3);
    const uint64_t z16_bytes = ((static_cast<uint64_t>(pitch_tile) * 8u * height_tile * 8u * 2u) + 255u) & ~uint64_t(255u);
    const uint64_t s8_bytes  = ((static_cast<uint64_t>(pitch_tile) * 8u * height_tile * 8u) + 3u) & ~uint64_t(3u);
    const uint64_t bo_bytes  = static_cast<uint64_t>(pitch_px) * h * 4u;
    if (z16_bytes + s8_bytes > bo_bytes ||
        static_cast<uint64_t>(z_vram_off) + z16_bytes + s8_bytes > d->base.vram_bytes ||
        z16_bytes > 0xFFFFFFFFu || s8_bytes > 0xFFFFFFFFu) {
        return false;
    }
    d->last_z_clear_off = z_vram_off;
    d->last_z_clear_h   = h;
    if (clear_mask & 1u) {
        const uint16_t z16 = static_cast<uint16_t>((z24_s8 >> 8) & 0xFFFFu);
        const uint32_t zpair = static_cast<uint32_t>(z16) | (static_cast<uint32_t>(z16) << 16);
        if (!gcn_emit_dma_fill(d, d->vram_mc_base + z_vram_off, zpair, static_cast<uint32_t>(z16_bytes))) return false;
    }
    if (clear_mask & 2u) {
        const uint32_t s8 = (z24_s8 >> 24) & 0xFFu;
        const uint32_t s32 = s8 | (s8 << 8) | (s8 << 16) | (s8 << 24);
        if (!gcn_emit_dma_fill(d, d->vram_mc_base + z_vram_off + z16_bytes, s32, static_cast<uint32_t>(s8_bytes))) return false;
    }
    gcn_emit_cache_sync(d, kCoherDbActionEna | kCoherDbDestBaseEna);
    gcn_ring_commit(d);
    return true;
}

// --- 3D Pipeline State & Draw Hooks ---
void gcn_hw_set_3d_state(FbDev* self, uint32_t state_flags,
                         uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    d->state_flags = state_flags;
    d->sc_x = sx; d->sc_y = sy; d->sc_w = sw; d->sc_h = sh;
    d->state_dirty = true;
}

void gcn_hw_set_alpha_func(FbDev* self, uint32_t func, uint8_t ref8) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    d->alpha_func = func;
    d->alpha_ref = ref8;
    d->state_dirty = true;
}

void gcn_hw_set_fog(FbDev* self, bool enabled, uint32_t rgb) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    d->fog_enabled = enabled;
    d->fog_rgb = rgb;
    d->state_dirty = true;
}

void gcn_hw_set_stencil(FbDev* self, uint32_t func, uint8_t ref, uint8_t mask, uint8_t writemask,
                        uint32_t sfail, uint32_t zfail, uint32_t zpass) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    d->stencil_func = func;
    d->stencil_ref = ref;
    d->stencil_mask = mask;
    d->stencil_writemask = writemask;
    d->stencil_sfail = sfail;
    d->stencil_zfail = zfail;
    d->stencil_zpass = zpass;
    d->state_dirty = true;
}

void gcn_hw_set_z_format(FbDev* self, bool z24s8) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    d->z24s8 = z24s8;
    d->state_dirty = true;
}

void gcn_hw_set_tex_meta(FbDev* self, uint32_t unit, uint8_t fmt,
                         uint8_t mip_levels, const uint32_t mip_off[4]) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    const uint32_t u = unit & 1u;
    d->tex_fmt[u] = fmt;
    d->tex_mips[u] = (mip_levels > 0u) ? mip_levels : 1u;
    for (int i = 0; i < 4; ++i) d->tex_mip_off[u][i] = mip_off ? mip_off[i] : 0u;
    if (u == 0u) d->last_tex0_off = 0xFFFFFFFFu;
    else         d->last_tex1_off = 0xFFFFFFFFu;
}

bool gcn_hw_draw_gouraud_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                             uint32_t z_vram_off, bool z_write,
                             int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0,
                             int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1,
                             int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (!d->ring_ready || pitch_px == 0u || dst_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    volatile uint32_t* vb = nullptr;
    const uint64_t vb_mc = gcn_alloc_vb(d, 3u * 24u, &vb);
    const int32_t xs[3] = {x0, x1, x2};
    const int32_t ys[3] = {y0, y1, y2};
    const int32_t zs[3] = {z0, z1, z2};
    const uint32_t cs[3] = {rgb0, rgb1, rgb2};
    for (uint32_t i = 0; i < 3u; ++i) {
        vb[i * 6u + 0u] = abi::cpu_to_le32(f2u(static_cast<float>(xs[i])));
        vb[i * 6u + 1u] = abi::cpu_to_le32(f2u(static_cast<float>(ys[i])));
        vb[i * 6u + 2u] = abi::cpu_to_le32(f2u(static_cast<float>(zs[i]) / 65535.0f));
        vb[i * 6u + 3u] = abi::cpu_to_le32(f2u(1.0f));
        vb[i * 6u + 4u] = abi::cpu_to_le32(cs[i]);
        vb[i * 6u + 5u] = 0u;
    }

    if (!gcn_ring_wait_space(d, 256u)) return false;
    gcn_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                      0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, vb_mc, 3u * 24u, 24u);
    gcn_emit_draw(d, kVgtPrimTriList, 3u);
    gcn_ring_commit(d);
    return true;
}

bool gcn_hw_draw_tex_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                         uint32_t z_vram_off, bool z_write,
                         uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                         int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0, int32_t u0, int32_t v0, int32_t q0,
                         int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1, int32_t u1, int32_t v1, int32_t q1,
                         int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2, int32_t u2, int32_t v2, int32_t q2) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (!d->ring_ready || pitch_px == 0u || tex_w == 0u || tex_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    const float inv_uv = 1.0f / 65536.0f;
    volatile uint32_t* vb = nullptr;
    const uint64_t vb_mc = gcn_alloc_vb(d, 3u * 32u, &vb);
    const int32_t xs[3] = {x0, x1, x2}, ys[3] = {y0, y1, y2}, zs[3] = {z0, z1, z2};
    const int32_t us[3] = {u0, u1, u2}, vs[3] = {v0, v1, v2}, qs[3] = {q0, q1, q2};
    const uint32_t cs[3] = {rgb0, rgb1, rgb2};
    for (uint32_t i = 0; i < 3u; ++i) {
        vb[i * 8u + 0u] = abi::cpu_to_le32(f2u(static_cast<float>(xs[i])));
        vb[i * 8u + 1u] = abi::cpu_to_le32(f2u(static_cast<float>(ys[i])));
        vb[i * 8u + 2u] = abi::cpu_to_le32(f2u(static_cast<float>(zs[i]) / 65535.0f));
        vb[i * 8u + 3u] = abi::cpu_to_le32(f2u((qs[i] != 0) ? (static_cast<float>(qs[i]) * inv_uv) : 1.0f));
        vb[i * 8u + 4u] = abi::cpu_to_le32(cs[i]);
        vb[i * 8u + 5u] = 0u;
        vb[i * 8u + 6u] = abi::cpu_to_le32(f2u(static_cast<float>(us[i]) * inv_uv));
        vb[i * 8u + 7u] = abi::cpu_to_le32(f2u(static_cast<float>(vs[i]) * inv_uv));
    }

    if (!gcn_ring_wait_space(d, 256u)) return false;
    gcn_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                      1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, vb_mc, 3u * 32u, 32u);
    gcn_emit_draw(d, kVgtPrimTriList, 3u);
    gcn_ring_commit(d);
    return true;
}

bool gcn_hw_draw_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                          uint32_t z_vram_off, bool z_write,
                          uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                          const abi::GpuTexVertex3dZ* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<GcnDev*>(self);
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
        const uint64_t vb_mc = gcn_alloc_vb(d, vcount * 32u, &vb);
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
        if (!gcn_ring_wait_space(d, 256u)) return false;
        gcn_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                          1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, vb_mc, vcount * 32u, 32u);
        gcn_emit_draw(d, kVgtPrimTriList, vcount);
        gcn_ring_commit(d);
        done += batch;
    }
    return true;
}

bool gcn_hw_draw_dual_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                               uint32_t z_vram_off, bool z_write,
                               uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                               uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                               uint32_t tex1_flags,
                               const abi::GpuDualTexVertex3dZ* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<GcnDev*>(self);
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
        const uint64_t vb_mc = gcn_alloc_vb(d, vcount * 40u, &vb);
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
        if (!gcn_ring_wait_space(d, 256u)) return false;
        gcn_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                          2u, tex0_vram_off, tex0_w, tex0_h,
                          tex1_vram_off, tex1_w, tex1_h, tex1_flags, vb_mc, vcount * 40u, 40u);
        gcn_emit_draw(d, kVgtPrimTriList, vcount);
        gcn_ring_commit(d);
        done += batch;
    }
    return true;
}

bool gcn_hw_draw_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                            uint32_t z_vram_off, bool z_write,
                            uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                            const abi::GpuWarpVtx1F* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<GcnDev*>(self);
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
        const uint64_t vb_mc = gcn_alloc_vb(d, total_dw * 4u, &vb);
        const auto* src = reinterpret_cast<const uint32_t*>(verts + done * 3u);
        for (uint32_t i = 0; i < total_dw; ++i) vb[i] = abi::cpu_to_le32(src[i]);

        if (!gcn_ring_wait_space(d, 256u)) return false;
        gcn_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                          1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, vb_mc, total_dw * 4u, 32u);
        gcn_emit_draw(d, kVgtPrimTriList, vcount);
        gcn_ring_commit(d);
        done += batch;
    }
    return true;
}

bool gcn_hw_draw_dual_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                 uint32_t z_vram_off, bool z_write,
                                 uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                 uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                 uint32_t tex1_flags,
                                 const abi::GpuWarpVtx2F* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<GcnDev*>(self);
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
        const uint64_t vb_mc = gcn_alloc_vb(d, total_dw * 4u, &vb);
        const auto* src = reinterpret_cast<const uint32_t*>(verts + done * 3u);
        for (uint32_t i = 0; i < total_dw; ++i) vb[i] = abi::cpu_to_le32(src[i]);

        if (!gcn_ring_wait_space(d, 256u)) return false;
        gcn_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                          2u, tex0_vram_off, tex0_w, tex0_h,
                          tex1_vram_off, tex1_w, tex1_h, tex1_flags, vb_mc, total_dw * 4u, 40u);
        gcn_emit_draw(d, kVgtPrimTriList, vcount);
        gcn_ring_commit(d);
        done += batch;
    }
    return true;
}

bool gcn_hw_upload_tex(FbDev* self, uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                       uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                       const uint32_t* pixels) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (!upload_tex_linear(d->base.pixels, d->base.vram_bytes, tex_vram_off, tex_w, tex_h,
                           x, y, w, h, pixels)) {
        return false;
    }
    gcn_hdp_flush(d);
    if (d->ring_ready && gcn_ring_wait_space(d, 12u)) {
        const uint32_t sz_256b = static_cast<uint32_t>((static_cast<uint64_t>(tex_w) * tex_h * 4u + 255u) >> 8);
        gcn_emit_cache_sync(d, kCoherTcActionEna | kCoherTcl1ActionEna, sz_256b,
                            d->vram_mc_base + tex_vram_off);
        gcn_ring_commit(d);
    }
    return true;
}

// --- TGSI Fragment Shader -> GCN ISA Compiler ---
// VGPR layout: IN[0]=V4..7 (COLOR), IN[1]=V12..15 (UV0), IN[2]=V16..19 (UV1), IN[3]=V8..11 (SPEC),
//              TEMP[0..7]=V20..51, OUT[0]=V52..55.
bool gcn_map_tgsi_vgpr(const TgsiReg& reg, uint8_t* out_base) {
    switch (reg.file) {
        case TgsiRegFile::kOut:  *out_base = 52u; return true;
        case TgsiRegFile::kTemp: *out_base = static_cast<uint8_t>(20u + ((reg.idx & 7u) * 4u)); return true;
        case TgsiRegFile::kIn:
            if (reg.idx == 0u)      *out_base = 4u;
            else if (reg.idx == 1u) *out_base = 12u;
            else if (reg.idx == 2u) *out_base = 16u;
            else                    *out_base = 8u;
            return true;
        default: return false;
    }
}

bool gcn_hw_create_shader(FbDev* self, uint32_t shader_id, uint32_t stage,
                          const char* tgsi, size_t len) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (stage != 1u || shader_id == 0u || !tgsi || len == 0u || d->shader_va == 0) return false;

    // Pre-pass: parse IMM[n] FLT32 {0x..., 0x..., 0x..., 0x...} declarations and check TEX usage
    uint32_t imm_vals[8][4]{};
    bool uses_tex = false;
    {
        size_t pos = 0u;
        while (pos < len) {
            size_t nl = pos;
            while (nl < len && tgsi[nl] != '\n') ++nl;
            const char* ln = tgsi + pos;
            const size_t ll = nl - pos;
            pos = (nl < len) ? (nl + 1u) : len;
            if (ll >= 4u && ln[0] == 'I' && ln[1] == 'M' && ln[2] == 'M' && ln[3] == '[') {
                size_t k = 4u;
                uint32_t idx = 0u;
                while (k < ll && ln[k] >= '0' && ln[k] <= '9') {
                    idx = idx * 10u + static_cast<uint32_t>(ln[k++] - '0');
                }
                while (k < ll && ln[k] != '{') ++k;
                if (k < ll && ln[k] == '{' && idx < 8u) {
                    ++k;
                    for (uint32_t c = 0u; c < 4u && k < ll; ++c) {
                        while (k < ll && (ln[k] == ' ' || ln[k] == ',' || ln[k] == '\t')) ++k;
                        if (k + 2u <= ll && ln[k] == '0' && (ln[k + 1u] == 'x' || ln[k + 1u] == 'X')) {
                            k += 2u;
                            uint32_t v = 0u;
                            while (k < ll) {
                                const char ch = ln[k];
                                if (ch >= '0' && ch <= '9') v = (v << 4) | static_cast<uint32_t>(ch - '0');
                                else if (ch >= 'a' && ch <= 'f') v = (v << 4) | static_cast<uint32_t>(ch - 'a' + 10);
                                else if (ch >= 'A' && ch <= 'F') v = (v << 4) | static_cast<uint32_t>(ch - 'A' + 10);
                                else break;
                                ++k;
                            }
                            imm_vals[idx][c] = v;
                        }
                    }
                }
            } else {
                TgsiInsn chk{};
                if (tgsi_parse_line(ln, ll, &chk) && chk.op == TgsiOp::kTex) uses_tex = true;
            }
        }
    }

    GcnShaderProg p{};
    p.gen = d->gen;
    p.s_mov_b32(124u, 6u); // M0 = s6 (SPI prim_mask after 6 user SGPRs)
    p.s_wqm_b64(126u, 126u);
    if (uses_tex) {
        p.s_load_dwords(3u, 8u, 0u, 0u);  // s_load_dwordx8 T#0 into s[8:15]
        p.s_load_dwords(2u, 16u, 0u, 8u); // s_load_dwordx4 S#0 into s[16:19]
    }
    p.v_interp_attr4(4u,  0u, 0u, 1u); // IN[0]: COLOR
    p.v_interp_attr4(8u,  1u, 0u, 1u); // IN[3]: SPEC
    p.v_interp_attr4(12u, 2u, 0u, 1u); // IN[1]: UV0
    p.v_interp_attr4(16u, 3u, 0u, 1u); // IN[2]: UV1
    if (uses_tex) p.s_waitcnt(15u, 7u, 0u);

    auto load_src = [&](const TgsiReg& reg, uint8_t scratch, uint8_t* out_base) -> bool {
        if (reg.file == TgsiRegFile::kImm) {
            const uint32_t ii = reg.idx & 7u;
            for (uint8_t c = 0u; c < 4u; ++c) {
                p.v_mov_b32(scratch + c, 255u);
                p.emit(imm_vals[ii][c]);
            }
            *out_base = scratch;
            return true;
        }
        return gcn_map_tgsi_vgpr(reg, out_base);
    };

    size_t pos = 0;
    uint32_t emitted = 0u;
    while (pos < len && p.count + 24u < GcnShaderProg::kMaxDwords) {
        size_t nl = pos;
        while (nl < len && tgsi[nl] != '\n') ++nl;
        TgsiInsn ins{};
        const bool ok = tgsi_parse_line(tgsi + pos, nl - pos, &ins);
        pos = (nl < len) ? (nl + 1u) : len;
        if (!ok) continue;

        if (ins.op == TgsiOp::kTex && ins.num_ops >= 3u) {
            uint8_t dst = 0, coord = 0;
            if (gcn_map_tgsi_vgpr(ins.ops[0], &dst) && load_src(ins.ops[1], 56u, &coord)) {
                p.mimg_sample(dst, coord, 8u, 16u, 0xFu);
                p.s_waitcnt(0u, 7u, 15u);
                ++emitted;
            }
            continue;
        }

        if (ins.op == TgsiOp::kMad && ins.num_ops >= 4u) {
            uint8_t dst = 0, s0 = 0, s1 = 0, s2 = 0;
            if (gcn_map_tgsi_vgpr(ins.ops[0], &dst) && load_src(ins.ops[1], 56u, &s0) &&
                load_src(ins.ops[2], 60u, &s1) && load_src(ins.ops[3], 56u, &s2)) {
                for (uint8_t c = 0; c < 4u; ++c) {
                    if (((ins.ops[0].mask >> c) & 1u) == 0u) continue;
                    p.v_mov_b32(dst + c, 256u + s2 + ins.ops[3].swiz[c]);
                    p.v_mac_f32(dst + c, 256u + s0 + ins.ops[1].swiz[c], s1 + ins.ops[2].swiz[c]);
                }
                ++emitted;
            }
            continue;
        }

        if ((ins.op == TgsiOp::kDp3 || ins.op == TgsiOp::kDp4) && ins.num_ops >= 3u) {
            uint8_t dst = 0, s0 = 0, s1 = 0;
            if (gcn_map_tgsi_vgpr(ins.ops[0], &dst) && load_src(ins.ops[1], 56u, &s0) &&
                load_src(ins.ops[2], 60u, &s1)) {
                const uint8_t acc = 56u;
                p.v_mul_f32(acc, 256u + s0 + ins.ops[1].swiz[0], s1 + ins.ops[2].swiz[0]);
                p.v_mac_f32(acc, 256u + s0 + ins.ops[1].swiz[1], s1 + ins.ops[2].swiz[1]);
                p.v_mac_f32(acc, 256u + s0 + ins.ops[1].swiz[2], s1 + ins.ops[2].swiz[2]);
                if (ins.op == TgsiOp::kDp4) {
                    p.v_mac_f32(acc, 256u + s0 + ins.ops[1].swiz[3], s1 + ins.ops[2].swiz[3]);
                }
                for (uint8_t c = 0; c < 4u; ++c) {
                    if (((ins.ops[0].mask >> c) & 1u) != 0u) p.v_mov_b32(dst + c, 256u + acc);
                }
                ++emitted;
            }
            continue;
        }

        if (ins.num_ops >= 2u) {
            uint8_t dst = 0, s0 = 0, s1 = 0;
            if (!gcn_map_tgsi_vgpr(ins.ops[0], &dst) || !load_src(ins.ops[1], 56u, &s0)) continue;
            const bool has_s1 = (ins.num_ops >= 3u && load_src(ins.ops[2], 60u, &s1));
            for (uint8_t c = 0; c < 4u; ++c) {
                if (((ins.ops[0].mask >> c) & 1u) == 0u) continue;
                const uint16_t r0 = static_cast<uint16_t>(256u + s0 + ins.ops[1].swiz[c]);
                const uint8_t  r1 = has_s1 ? static_cast<uint8_t>(s1 + ins.ops[2].swiz[c]) : 0u;
                switch (ins.op) {
                    case TgsiOp::kMov: p.v_mov_b32(dst + c, r0); break;
                    case TgsiOp::kAdd: if (has_s1) p.v_add_f32(dst + c, r0, r1); break;
                    case TgsiOp::kSub: if (has_s1) p.v_sub_f32(dst + c, r0, r1); break;
                    case TgsiOp::kMul: if (has_s1) p.v_mul_f32(dst + c, r0, r1); break;
                    case TgsiOp::kMax: if (has_s1) p.v_max_f32(dst + c, r0, r1); break;
                    case TgsiOp::kMin: if (has_s1) p.v_min_f32(dst + c, r0, r1); break;
                    case TgsiOp::kRcp: p.v_rcp_f32(dst + c, r0); break;
                    case TgsiOp::kRsq: p.v_rsq_f32(dst + c, r0); break;
                    default: break;
                }
            }
            ++emitted;
        }
    }

    if (emitted == 0u) return false;
    p.exp_out(0u, 52u, 53u, 54u, 55u, true, true);
    p.s_endpgm();

    size_t slot = kMaxGcnShaders;
    for (size_t i = 0; i < kMaxGcnShaders; ++i) {
        if (d->shader_valid[i] && d->shader_ids[i] == shader_id) { slot = i; break; }
        if (!d->shader_valid[i] && slot == kMaxGcnShaders) slot = i;
    }
    if (slot >= kMaxGcnShaders) slot = 0u;
    d->shader_valid[slot] = true;
    d->shader_ids[slot] = shader_id;
    p.upload(d, kShPsTgsiBase + static_cast<uint32_t>(slot) * kShPsTgsiStride);
    d->state_dirty = true;
    return true;
}

bool gcn_hw_bind_shader(FbDev* self, uint32_t stage, uint32_t shader_id) {
    auto* d = reinterpret_cast<GcnDev*>(self);
    if (stage != 1u) return false;
    d->bound_fs_id = shader_id;
    d->state_dirty = true;
    return true;
}

const char* gcn_chip_name(uint16_t did, GcnGen* out_gen) {
    if (did >= 0x6780u && did <= 0x679Fu) { *out_gen = GcnGen::kSi;  return "amd-tahiti"; }
    if (did >= 0x6800u && did <= 0x681Fu) { *out_gen = GcnGen::kSi;  return "amd-pitcairn"; }
    if (did >= 0x6820u && did <= 0x683Fu) { *out_gen = GcnGen::kSi;  return "amd-verde"; }
    if (did >= 0x6600u && did <= 0x663Fu) { *out_gen = GcnGen::kSi;  return "amd-oland"; }
    if (did >= 0x6660u && did <= 0x666Fu) { *out_gen = GcnGen::kSi;  return "amd-hainan"; }
    if (did >= 0x6640u && did <= 0x665Fu) { *out_gen = GcnGen::kCik; return "amd-bonaire"; }
    if (did >= 0x67A0u && did <= 0x67BFu) { *out_gen = GcnGen::kCik; return "amd-hawaii"; }
    if (did >= 0x9830u && did <= 0x983Fu) { *out_gen = GcnGen::kCik; return "amd-kabini"; }
    if (did >= 0x1304u && did <= 0x131Du) { *out_gen = GcnGen::kCik; return "amd-kaveri"; }
    if (did >= 0x9850u && did <= 0x985Fu) { *out_gen = GcnGen::kCik; return "amd-mullins"; }
    if (did >= 0x6900u && did <= 0x691Fu) { *out_gen = GcnGen::kVi;  return "amd-topaz"; }
    if (did >= 0x6920u && did <= 0x693Fu) { *out_gen = GcnGen::kVi;  return "amd-tonga"; }
    if (did == 0x7300u)                   { *out_gen = GcnGen::kVi;  return "amd-fiji"; }
    if (did >= 0x67C0u && did <= 0x67DFu) { *out_gen = GcnGen::kVi;  return "amd-polaris10"; }
    if (did >= 0x67E0u && did <= 0x67FFu) { *out_gen = GcnGen::kVi;  return "amd-polaris11"; }
    if (did >= 0x6980u && did <= 0x699Fu) { *out_gen = GcnGen::kVi;  return "amd-polaris12"; }
    if (did >= 0x9870u && did <= 0x987Fu) { *out_gen = GcnGen::kVi;  return "amd-carrizo"; }
    if (did == 0x98E4u)                   { *out_gen = GcnGen::kVi;  return "amd-stoney"; }
    *out_gen = GcnGen::kCik;
    return "amd-gcn";
}

} // namespace

FbDev* probe_amd_gcn_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.mmio_va == 0 || pinfo.mmio2_va == 0) return nullptr;

    GcnDev& d = g_gcn;
    d = GcnDev{};
    d.mmio = static_cast<uintptr_t>(pinfo.mmio2_va);
    d.ring = &ring;
    d.device_id = pinfo.device;
    d.irq = pinfo.irq;

    const char* name = gcn_chip_name(pinfo.device, &d.gen);

    // Determine GPU MC VRAM base address from MC_VM_FB_LOCATION (fallback to BAR0)
    const uint32_t fb_loc = r32(&d, kRegMcVmFbLocation);
    if (fb_loc != 0u && fb_loc != 0xFFFFFFFFu) {
        d.vram_mc_base = static_cast<uint64_t>(fb_loc & 0xFFFFu) << 24;
        // Preserve BIOS/GOP GMC aperture if already configured; only open if zeroed.
        if (r32(&d, kRegMcVmSysAperHigh) == 0u) {
            const uint64_t fb_top = (static_cast<uint64_t>((fb_loc >> 16) + 1u) << 24) - 1ULL;
            w32(&d, kRegMcVmSysAperLow,     static_cast<uint32_t>(d.vram_mc_base >> 18));
            w32(&d, kRegMcVmSysAperHigh,    static_cast<uint32_t>(fb_top >> 18));
            w32(&d, kRegMcVmSysAperDefault, static_cast<uint32_t>(d.vram_mc_base >> 12));
        }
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

    d.crtc_off = gcn_detect_active_pipe(&d);

    d.base.name       = name;
    d.base.hw_present = true;
    d.base.hw_cursor  = true;
    d.base.pixels     = reinterpret_cast<volatile uint32_t*>(vram_va);
    d.base.vram_bytes = tail_base;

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

    d.base.hw_fill_rect            = gcn_hw_fill_rect;
    d.base.hw_blit_2d              = gcn_hw_blit_2d;
    d.base.hw_blit_mono1bpp        = gcn_hw_blit_mono1bpp;
    d.base.hw_set_mode             = gcn_hw_set_mode;
    d.base.hw_set_scanout          = gcn_hw_set_scanout;
    d.base.hw_wait_idle            = gcn_wait_idle;
    d.base.hw_clear_z16            = gcn_hw_clear_z16;
    d.base.hw_clear_z24s8          = gcn_hw_clear_z24s8;
    d.base.hw_draw_gouraud_tri     = gcn_hw_draw_gouraud_tri;
    d.base.hw_draw_tex_tri         = gcn_hw_draw_tex_tri;
    d.base.hw_draw_tex_tris        = gcn_hw_draw_tex_tris;
    d.base.hw_draw_dual_tex_tris   = gcn_hw_draw_dual_tex_tris;
    d.base.hw_draw_tex_tris_f      = gcn_hw_draw_tex_tris_f;
    d.base.hw_draw_dual_tex_tris_f = gcn_hw_draw_dual_tex_tris_f;
    d.base.hw_upload_tex           = gcn_hw_upload_tex;
    d.base.hw_set_3d_state         = gcn_hw_set_3d_state;
    d.base.hw_set_alpha_func       = gcn_hw_set_alpha_func;
    d.base.hw_set_fog              = gcn_hw_set_fog;
    d.base.hw_set_stencil          = gcn_hw_set_stencil;
    d.base.hw_set_z_format         = gcn_hw_set_z_format;
    d.base.hw_set_tex_meta         = gcn_hw_set_tex_meta;
    d.base.hw_create_shader        = gcn_hw_create_shader;
    d.base.hw_bind_shader          = gcn_hw_bind_shader;
    d.base.hw_cursor_set           = gcn_hw_cursor_set;
    d.base.hw_cursor_move          = gcn_hw_cursor_move;

    if (pinfo.irq != 0u && pinfo.irq != 0xFFu) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 152)) == 0) {
            d.irq_claimed = true;
        }
    }

    // Place CP writeback & EOP fence in VRAM tail scratch so GPU MC (VRAM aperture)
    // can write directly without requiring GART/IOMMU system-RAM page tables.
    d.wb_va = vram_va + tail_base + kWbFallbackRel;
    d.wb_mc = d.vram_mc_base + tail_base + kWbFallbackRel;

    // Safe CP bring-up: load amdgpu/*.bin CP microcode if halted, enable HW 2D/3D if fence responds
    if (gcn_ring_probe_init(ring, &d, pinfo.device)) {
        d.base.hw_2d_accel = true;
        d.base.hw_3d_accel = true;
        d.base.hw_warp1    = true;
        d.base.hw_dual_tex = true;
        d.base.hw_tex16    = true;
        d.base.hw_stencil  = true;
    }

    // 1. Adopt active BIOS VBE / UEFI GOP 32bpp mode if already configured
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

    // 2. Adopt active DCE primary surface if firmware already initialized a 32bpp linear mode
    const uintptr_t off = d.crtc_off;
    const uint32_t crtc_ctrl = r32(&d, kRegCrtcControl + off);
    const uint32_t grph_en   = r32(&d, kRegGrphEnable + off);
    const uint32_t grph_ctl  = r32(&d, kRegGrphControl + off);
    if (crtc_ctrl != 0xFFFFFFFFu && (crtc_ctrl & 1u) != 0u &&
        (grph_en & 1u) != 0u && (grph_ctl & 3u) == 2u) {
        const uint32_t x0 = r32(&d, kRegGrphXStart + off) & 0x3FFFu;
        const uint32_t y0 = r32(&d, kRegGrphYStart + off) & 0x3FFFu;
        const uint32_t x1 = r32(&d, kRegGrphXEnd + off) & 0x3FFFu;
        const uint32_t y1 = r32(&d, kRegGrphYEnd + off) & 0x3FFFu;
        const uint32_t pitch_px = r32(&d, kRegGrphPitch + off) & 0x3FFFu;
        const uint32_t w = (x1 > x0) ? (x1 - x0) : 0u;
        const uint32_t h = (y1 > y0) ? (y1 - y0) : 0u;
        const size_t fbb = static_cast<size_t>(pitch_px) * 4u * h;
        if (w >= 640u && w <= 4096u && h >= 480u && h <= 2160u &&
            pitch_px >= w && fbb <= d.base.vram_bytes) {
            d.base.width    = w;
            d.base.height   = h;
            d.base.pitch    = pitch_px * 4u;
            d.base.bpp      = 32u;
            d.base.fb_bytes = fbb;
            // Point DCE scanout to offset 0 of our mapped VRAM and clear it cleanly
            gcn_clear_vram(&d, 0u, pitch_px, w, h);
            (void)gcn_hw_set_scanout(&d.base, 0u, false);
            return &d.base;
        }
    }

    // 3. Probe EDID over DCE DDC1..4 I2C and set preferred VESA mode (fallback 1024x768)
    uint32_t mode_w = 1024u, mode_h = 768u;
    EdidModeInfo edid{};
    if (gcn_probe_edid(&d, &edid)) {
        edid_pick_supported_mode(edid, &mode_w, &mode_h);
    }
    if (!gcn_hw_set_mode(&d.base, mode_w, mode_h, 32u)) {
        if (!gcn_hw_set_mode(&d.base, 1024u, 768u, 32u)) return nullptr;
    }
    return &d.base;
}

} // namespace fb
