// AMD Radeon R300 / R400 / R500 (9500-9800, X300-X850, X1300-X1950) KMS, 2D/3D, US Shader & CP PM4 driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/drm.h"
#include "drivers/common/edid.h"
#include "drivers/common/gpu_util.h"
#include "drivers/common/i2c.h"
#include "drivers/common/pm4.h"
#include "drivers/fb_drv.h"

// Native AMD R300 / R400 / R500 (R300, R350, R360, RV350, RV360, RV370, RV380,
// R420, R423, R430, R480, RV410, RS480, RS482, RV515, RV516, R520, RV530, RV560, RV570, R580) driver:
// - Display / KMS: Legacy CRTC1 + PPLL + DDC2B (R300/R400) & AVIVO D1CRTC/D1GRPH/D1CUR + P1PLL + DDC1 (R500)
// - 64x64 ARGB8888 Hardware Cursor (Legacy CRTC1 24+8 alpha on R300/R400, AVIVO D1CUR on R500)
// - 32 KiB CP PM4 Ring Buffer in reserved VRAM tail + GEN_INT SW IRQ fence + RBBM_SOFT_RESET recovery
// - Hardware 2D Blitter (fill, blit, 1bpp mono HOST_DATA expansion, Z16 & Z24S8 clears)
// - Full 3D Pipeline (VAP TCL bypass, SC, RB3D, ZB, TX, RS, FG alpha/fog, 3D_DRAW_IMMD_2)
// - Programmable Fragment Shaders: R300/R400 US (0x4600..0x49FF) & R500 Unified US (GA_US_VECTOR_INDEX/DATA)
//   plus TGSI fragment shader compiler via tgsi_parse_line
//
// BAR0 (pinfo.mmio_va)  = linear VRAM aperture (up to 32 MiB mapped).
// BAR2 (pinfo.mmio2_va) = 64 KiB MMIO register aperture (0x0000..0xFFFF).

namespace fb {
namespace {

// --- Chipset Generation ---
enum class R300Gen : uint8_t {
    kR300 = 0, // R300 / R350 / R360 / RV350 / RV360 / RV370 / RV380
    kR400 = 1, // R420 / R423 / R430 / R480 / RV410 / RS480 / RS482
    kR500 = 2, // RV515 / RV516 / R520 / RV530 / RV560 / RV570 / R580 (AVIVO + R500 US)
};

// --- MMIO Register Offsets (BAR2) ---
// Common / Legacy Clock, IRQ, Reset, MC
constexpr uintptr_t kRegClockCntlIndex      = 0x0008;
constexpr uintptr_t kRegClockCntlData       = 0x000C;
constexpr uintptr_t kRegGenIntCntl          = 0x0040;
constexpr uintptr_t kRegGenIntStatus        = 0x0044;
constexpr uintptr_t kRegCrtcGenCntl         = 0x0050;
constexpr uintptr_t kRegCrtcExtCntl         = 0x0054;
constexpr uintptr_t kRegDacCntl             = 0x0058;
constexpr uintptr_t kRegCrtcStatus          = 0x005C;
constexpr uintptr_t kRegGpioVgaDdc          = 0x0060;
constexpr uintptr_t kRegMcIndIndex          = 0x0070;
constexpr uintptr_t kRegMcIndData           = 0x0074;
constexpr uintptr_t kRegPaletteIndex        = 0x00B0;
constexpr uintptr_t kRegPaletteData         = 0x00B4;
constexpr uintptr_t kRegRbbmSoftReset       = 0x00F0;
constexpr uintptr_t kRegMcFbLocation        = 0x0148;

// Legacy CRTC1 & HW Cursor (R300 / R400)
constexpr uintptr_t kRegCrtcHTotalDisp      = 0x0200;
constexpr uintptr_t kRegCrtcHSyncStrtWid    = 0x0204;
constexpr uintptr_t kRegCrtcVTotalDisp      = 0x0208;
constexpr uintptr_t kRegCrtcVSyncStrtWid    = 0x020C;
constexpr uintptr_t kRegCrtcVlineCrnt       = 0x0210;
constexpr uintptr_t kRegCrtcOffset          = 0x0224;
constexpr uintptr_t kRegCrtcOffsetCntl      = 0x0228;
constexpr uintptr_t kRegCrtcPitch           = 0x022C;
constexpr uintptr_t kRegOvrClr              = 0x0230;
constexpr uintptr_t kRegOvrWidLeftRight     = 0x0234;
constexpr uintptr_t kRegOvrWidTopBottom     = 0x0238;
constexpr uintptr_t kRegDisplayBaseAddr     = 0x023C;
constexpr uintptr_t kRegCurOffset           = 0x0260;
constexpr uintptr_t kRegCurHorzVertPosn     = 0x0264;
constexpr uintptr_t kRegCurHorzVertOff      = 0x0268;
constexpr uintptr_t kRegSurfaceCntl         = 0x0B00;

// AVIVO Display, PLL & DDC1 (R500)
constexpr uintptr_t kRegVgaRenderControl    = 0x0300;
constexpr uintptr_t kRegD1VgaControl        = 0x0330;
constexpr uintptr_t kRegP1PllCntl           = 0x0400;
constexpr uintptr_t kRegP1PllFbDiv          = 0x0418;
constexpr uintptr_t kRegP1PllRefDiv         = 0x041C;
constexpr uintptr_t kRegP1PllPostDiv        = 0x0420;
constexpr uintptr_t kRegD1CrtcHTotal        = 0x6000;
constexpr uintptr_t kRegD1CrtcHBlankStartEnd = 0x6004;
constexpr uintptr_t kRegD1CrtcHSyncA        = 0x6008;
constexpr uintptr_t kRegD1CrtcHSyncACntl    = 0x600C;
constexpr uintptr_t kRegD1CrtcVTotal        = 0x6020;
constexpr uintptr_t kRegD1CrtcVBlankStartEnd = 0x6024;
constexpr uintptr_t kRegD1CrtcVSyncA        = 0x6028;
constexpr uintptr_t kRegD1CrtcVSyncACntl    = 0x602C;
constexpr uintptr_t kRegD1CrtcControl       = 0x6080;
constexpr uintptr_t kRegD1CrtcBlankControl  = 0x6084;
constexpr uintptr_t kRegD1CrtcInterlaceCntl = 0x6088;
constexpr uintptr_t kRegD1CrtcUpdateLock    = 0x60E0;
constexpr uintptr_t kRegD1GrphEnable        = 0x6100;
constexpr uintptr_t kRegD1GrphControl       = 0x6104;
constexpr uintptr_t kRegD1GrphPrimaryAddr   = 0x6110;
constexpr uintptr_t kRegD1GrphSecondaryAddr = 0x6118;
constexpr uintptr_t kRegD1GrphPitch         = 0x6120;
constexpr uintptr_t kRegD1GrphSurfOffX      = 0x6124;
constexpr uintptr_t kRegD1GrphSurfOffY      = 0x6128;
constexpr uintptr_t kRegD1GrphXStart        = 0x612C;
constexpr uintptr_t kRegD1GrphYStart        = 0x6130;
constexpr uintptr_t kRegD1GrphXEnd          = 0x6134;
constexpr uintptr_t kRegD1GrphYEnd          = 0x6138;
constexpr uintptr_t kRegD1GrphUpdate        = 0x6144;
constexpr uintptr_t kRegD1GrphFlipControl   = 0x6148;
constexpr uintptr_t kRegD1CurControl        = 0x6400;
constexpr uintptr_t kRegD1CurSurfaceAddr    = 0x6408;
constexpr uintptr_t kRegD1CurSize           = 0x6410;
constexpr uintptr_t kRegD1CurPosition       = 0x6414;
constexpr uintptr_t kRegD1CurHotSpot        = 0x6418;
constexpr uintptr_t kRegD1CurUpdate         = 0x6424;
constexpr uintptr_t kRegD1ModeDesktopSize   = 0x6530;
constexpr uintptr_t kRegD1ModeViewportStart = 0x6580;
constexpr uintptr_t kRegD1ModeViewportSize  = 0x6584;
constexpr uintptr_t kRegDcGpioDdc1Mask      = 0x7E40;
constexpr uintptr_t kRegDcGpioDdc1A         = 0x7E44;
constexpr uintptr_t kRegDcGpioDdc1En        = 0x7E48;
constexpr uintptr_t kRegDcGpioDdc1Y         = 0x7E4C;

// Command Processor (CP) & RBBM
constexpr uintptr_t kRegCpRbBase            = 0x0700;
constexpr uintptr_t kRegCpRbCntl            = 0x0704;
constexpr uintptr_t kRegCpRbRptrAddr        = 0x070C;
constexpr uintptr_t kRegCpRbRptr            = 0x0710;
constexpr uintptr_t kRegCpRbWptr            = 0x0714;
constexpr uintptr_t kRegCpCsqCntl           = 0x0740;
constexpr uintptr_t kRegRbbmStatus          = 0x0E40;

// 2D GUI Engine & Synchronization
constexpr uintptr_t kRegSrcPitchOffset      = 0x1428;
constexpr uintptr_t kRegDstPitchOffset      = 0x142C;
constexpr uintptr_t kRegSrcYX               = 0x1434;
constexpr uintptr_t kRegDstYX               = 0x1438;
constexpr uintptr_t kRegDstHeightWidth      = 0x143C;
constexpr uintptr_t kRegDpGuiMasterCntl     = 0x146C;
constexpr uintptr_t kRegDpBrushFrgdClr      = 0x147C;
constexpr uintptr_t kRegDpSrcFrgdClr        = 0x15D8;
constexpr uintptr_t kRegDpSrcBkgdClr        = 0x15DC;
constexpr uintptr_t kRegDpCntl              = 0x16C0;
constexpr uintptr_t kRegDpDatatype          = 0x16C4;
constexpr uintptr_t kRegDpWriteMask         = 0x16CC;
constexpr uintptr_t kRegDefaultScBottomR    = 0x16E8;
constexpr uintptr_t kRegScTopLeft           = 0x16EC;
constexpr uintptr_t kRegScBottomRight       = 0x16F0;
constexpr uintptr_t kRegWaitUntil           = 0x1720;
constexpr uintptr_t kRegIsyncCntl           = 0x1724;
constexpr uintptr_t kRegHostData0           = 0x17C0;
constexpr uintptr_t kRegHostDataLast        = 0x17E0;
constexpr uintptr_t kRegRb2dDstCacheCtl     = 0x342C;

// 3D VAP (Vertex Array Processor)
constexpr uintptr_t kRegVapCntl             = 0x2080;
constexpr uintptr_t kRegVapVfCntl           = 0x2084;
constexpr uintptr_t kRegVapOutVtxFmt0       = 0x2090;
constexpr uintptr_t kRegVapOutVtxFmt1       = 0x2094;
constexpr uintptr_t kRegVapVportXscale      = 0x2098;
constexpr uintptr_t kRegVapVportXoffset     = 0x209C;
constexpr uintptr_t kRegVapVportYscale      = 0x20A0;
constexpr uintptr_t kRegVapVportYoffset     = 0x20A4;
constexpr uintptr_t kRegVapVportZscale      = 0x20A8;
constexpr uintptr_t kRegVapVportZoffset     = 0x20AC;
constexpr uintptr_t kRegVapVteCntl          = 0x20B0;
constexpr uintptr_t kRegVapVtxSize          = 0x20B4;
constexpr uintptr_t kRegVapCntlStatus       = 0x2140;
constexpr uintptr_t kRegVapInputRoute0_0    = 0x2150;
constexpr uintptr_t kRegVapInputCntl0       = 0x2180;
constexpr uintptr_t kRegVapInputCntl1       = 0x2184;
constexpr uintptr_t kRegVapInputRoute1_0    = 0x21E0;
constexpr uintptr_t kRegVapClipCntl         = 0x221C;

// 3D GB / GA / SU / SC
constexpr uintptr_t kRegGbTileConfig        = 0x4018;
constexpr uintptr_t kRegR500RsIp0           = 0x4074;
constexpr uintptr_t kRegTxInvalTags         = 0x4100;
constexpr uintptr_t kRegTxEnable            = 0x4104;
constexpr uintptr_t kRegGaUsVectorIndex     = 0x4250;
constexpr uintptr_t kRegGaUsVectorData      = 0x4254;
constexpr uintptr_t kRegGaRoundMode         = 0x428C;
constexpr uintptr_t kRegSuVtxCntl           = 0x42B0;
constexpr uintptr_t kRegSuPolyOffsetEn      = 0x42B4;
constexpr uintptr_t kRegSuCullMode          = 0x42B8;
constexpr uintptr_t kRegRsCount             = 0x4300;
constexpr uintptr_t kRegRsInstCount         = 0x4304;
constexpr uintptr_t kRegR300RsIp0           = 0x4310;
constexpr uintptr_t kRegR500RsInst0         = 0x4320;
constexpr uintptr_t kRegR300RsInst0         = 0x4330;
constexpr uintptr_t kRegScClip0A            = 0x43B0;
constexpr uintptr_t kRegScClip0B            = 0x43B4;
constexpr uintptr_t kRegScClipRule          = 0x43D0;
constexpr uintptr_t kRegScScissor0          = 0x43E0;
constexpr uintptr_t kRegScScissor1          = 0x43E4;

// 3D Texture Units (0..1)
constexpr uintptr_t kRegTxFilter0Base       = 0x4400;
constexpr uintptr_t kRegTxFilter1Base       = 0x4440;
constexpr uintptr_t kRegTxFormat0Base       = 0x4480;
constexpr uintptr_t kRegTxFormat1Base       = 0x44C0;
constexpr uintptr_t kRegTxFormat2Base       = 0x4500;
constexpr uintptr_t kRegTxOffsetBase        = 0x4540;

// 3D Unified Shader (R300/R400 & R500)
constexpr uintptr_t kRegUsConfig            = 0x4600;
constexpr uintptr_t kRegUsPixsize           = 0x4604;
constexpr uintptr_t kRegR300UsCodeOffset    = 0x4608;
constexpr uintptr_t kRegR300UsCodeAddr0     = 0x4610;
constexpr uintptr_t kRegR300UsTexInst0      = 0x4620;
constexpr uintptr_t kRegR500UsCodeAddr      = 0x4630;
constexpr uintptr_t kRegR500UsCodeStart     = 0x4634;
constexpr uintptr_t kRegR500UsCodeRange     = 0x4638;
constexpr uintptr_t kRegR500UsCodeOffset    = 0x463C;
constexpr uintptr_t kRegR500UsOutFmt0       = 0x46A4;
constexpr uintptr_t kRegR300UsAluRgbInst0   = 0x46C0;
constexpr uintptr_t kRegR300UsAluRgbAddr0   = 0x47C0;
constexpr uintptr_t kRegR300UsAluAlphaInst0 = 0x48C0;
constexpr uintptr_t kRegR300UsAluAlphaAddr0 = 0x49C0;
constexpr uintptr_t kRegR300UsAluConstR0    = 0x4C00;

// 3D Fog & Alpha Test (FG)
constexpr uintptr_t kRegFgFogBlend          = 0x4BC0;
constexpr uintptr_t kRegFgFogColorR         = 0x4BC8;
constexpr uintptr_t kRegFgFogColorG         = 0x4BCC;
constexpr uintptr_t kRegFgFogColorB         = 0x4BD0;
constexpr uintptr_t kRegFgAlphaFunc         = 0x4BD4;

// 3D Render Backend Color (RB3D)
constexpr uintptr_t kRegRb3dCctl            = 0x4E00;
constexpr uintptr_t kRegRb3dBlendCntl       = 0x4E04;
constexpr uintptr_t kRegRb3dABlendCntl      = 0x4E08;
constexpr uintptr_t kRegRb3dColorChanMask   = 0x4E0C;
constexpr uintptr_t kRegRb3dRopCntl         = 0x4E18;
constexpr uintptr_t kRegRb3dColorOffset0    = 0x4E28;
constexpr uintptr_t kRegRb3dColorPitch0     = 0x4E38;
constexpr uintptr_t kRegRb3dDstCacheCtl     = 0x4E4C;

// 3D Depth & Stencil (ZB)
constexpr uintptr_t kRegZbCntl              = 0x4F00;
constexpr uintptr_t kRegZbZStencilCntl      = 0x4F04;
constexpr uintptr_t kRegZbStencilRefMask    = 0x4F08;
constexpr uintptr_t kRegZbFormat            = 0x4F10;
constexpr uintptr_t kRegZbZCacheCtl         = 0x4F18;
constexpr uintptr_t kRegZbDepthOffset       = 0x4F20;
constexpr uintptr_t kRegZbDepthPitch        = 0x4F24;

// PM4 Type-3 Opcode for R300/R500 Immediate Draw
constexpr uint32_t kPm4DrawImmd2            = 0x35u;

// Indirect Legacy PLL Register Indices
constexpr uint8_t kPllPpllCntl              = 0x02;
constexpr uint8_t kPllPpllRefDiv            = 0x03;
constexpr uint8_t kPllPpllDiv3              = 0x07;
constexpr uint8_t kPllVclkEcpCntl           = 0x08;
constexpr uint8_t kPllHTotalCntl            = 0x09;

// Bitfields
constexpr uint32_t kPllWrEn                 = 1u << 7;
constexpr uint32_t kPllDivSel3              = 3u << 8;
constexpr uint32_t kPpllReset               = 1u << 0;
constexpr uint32_t kPpllSleep               = 1u << 1;
constexpr uint32_t kPpllAtomicUpdateEn      = 1u << 14;
constexpr uint32_t kPpllVgaAtomicUpdateEn   = 1u << 15;

constexpr uint32_t kCrtcPixWidth32          = 6u << 8;
constexpr uint32_t kCrtcCurEn               = 1u << 16;
constexpr uint32_t kCrtcCurModeArgb         = 2u << 20; // 24-bit color + 8-bit pre-mult alpha
constexpr uint32_t kCrtcCurModeMask         = 3u << 20;
constexpr uint32_t kCrtcExtDispEn           = 1u << 24;
constexpr uint32_t kCrtcEn                  = 1u << 25;

constexpr uint32_t kCrtcVgaAtiLinear        = 1u << 3;
constexpr uint32_t kCrtcXcrtCntEn           = 1u << 4;
constexpr uint32_t kCrtcCrtOn               = 1u << 15;

constexpr uint32_t kDac8BitEn               = 1u << 0;
constexpr uint32_t kDacVgaAdrEn             = 1u << 8;
constexpr uint32_t kDacMaskAll              = 0xFF000000u;

constexpr uint32_t kGenIntSwEn              = 1u << 25;
constexpr uint32_t kGenIntSwTest            = 1u << 25;
constexpr uint32_t kGenIntSwFire            = 1u << 26;

constexpr uint32_t kRbbmFifoMask            = 0x7Fu;
constexpr uint32_t kRbbmGuiActive           = 1u << 31;
constexpr uint32_t kSoftResetEngineMask     = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) |
                                              (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7);

constexpr uint32_t kDstCacheFlushAll        = 0x0Fu;
constexpr uint32_t kDstCacheBusy            = 1u << 31;
constexpr uint32_t kZCacheFlushAll          = 0x03u;

// 2D DP_GUI_MASTER_CNTL flags
constexpr uint32_t kGmcSrcPitchOffCntl      = 1u << 0;
constexpr uint32_t kGmcDstPitchOffCntl      = 1u << 1;
constexpr uint32_t kGmcBrushSolidColor      = 13u << 4;
constexpr uint32_t kGmcBrushNone            = 15u << 4;
constexpr uint32_t kGmcDst16Bpp             = 4u << 8;
constexpr uint32_t kGmcDst32Bpp             = 6u << 8;
constexpr uint32_t kGmcSrcDatatypeMonoFgBg  = 0u << 12;
constexpr uint32_t kGmcSrcDatatypeColor     = 3u << 12;
constexpr uint32_t kGmcRop3SrcCopy          = 0xCCu << 16;
constexpr uint32_t kGmcRop3PatCopy          = 0xF0u << 16;
constexpr uint32_t kGmcDpSrcSourceMem       = 2u << 24;
constexpr uint32_t kGmcDpSrcSourceHost      = 3u << 24;
constexpr uint32_t kGmcClrCmpCntlDis        = 1u << 28;
constexpr uint32_t kGmcAuxClipDis           = 1u << 29;
constexpr uint32_t kDpBytePixOrder          = 1u << 24;

// 3D VAP / VF flags
constexpr uint32_t kVfPrimTriList           = 4u << 0;
constexpr uint32_t kVfPrimWalkRing          = 3u << 4;
constexpr uint32_t kVfRadeonMode            = 1u << 8;
constexpr uint32_t kVapTclBypass            = 1u << 8;

// R300 / R500 Blend Factors
constexpr uint32_t kBlendZero               = 1u;
constexpr uint32_t kBlendOne                = 2u;
constexpr uint32_t kBlendSrcColor           = 3u;
constexpr uint32_t kBlendOneMinusSrcColor   = 4u;
constexpr uint32_t kBlendSrcAlpha           = 5u;
constexpr uint32_t kBlendOneMinusSrcAlpha   = 6u;
constexpr uint32_t kBlendDstAlpha           = 7u;
constexpr uint32_t kBlendOneMinusDstAlpha   = 8u;
constexpr uint32_t kBlendDstColor           = 9u;
constexpr uint32_t kBlendOneMinusDstColor   = 10u;

// --- Reserved VRAM Tail Layout (top 64 KiB of mapped VRAM) ---
// [tail + 0x0000 .. +0x8000): 32 KiB CP PM4 Ring Buffer (8192 dwords)
// [tail + 0x8000 .. +0xC000): 16 KiB 64x64 ARGB8888 HW Cursor Surface
// [tail + 0xC000 .. +0xD000):  4 KiB RPTR Writeback fallback scratch
constexpr uint32_t kTailReserveBytes        = 64u * 1024u;
constexpr uint32_t kRingOffRel              = 0x0000u;
constexpr uint32_t kRingBytes               = 32u * 1024u;
constexpr uint32_t kRingDwords              = kRingBytes >> 2;
constexpr uint32_t kRingMaskDw              = kRingDwords - 1u;
constexpr uint32_t kCursorOffRel            = 0x8000u;
constexpr uint32_t kWbFallbackRel           = 0xC000u;

constexpr uint32_t kDmaWbBytes              = 4096u;
constexpr size_t   kMaxCustomShaders        = 16u;

uintptr_t r300_dma_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000240000ULL;
#elif defined(__i386__)
    return 0x20080000U;
#else
    return 0x10240000U;
#endif
}

// --- Compiled Fragment Shader Representation ---
struct R300UsProgram {
    uint32_t tex_count = 0;
    uint32_t alu_count = 0;
    uint32_t max_temp = 0;
    uint32_t tex_inst[16]{};
    uint32_t alu_rgb_inst[32]{};
    uint32_t alu_rgb_addr[32]{};
    uint32_t alu_alpha_inst[32]{};
    uint32_t alu_alpha_addr[32]{};
};

struct R500UsInst {
    uint32_t w[6]{};
};

struct R500UsProgram {
    uint32_t   count = 0;
    uint32_t   max_temp = 0;
    R500UsInst inst[48]{};
};

struct R300ShaderSlot {
    uint32_t      id = 0;
    bool          valid = false;
    bool          is_r500 = false;
    R300UsProgram r300{};
    R500UsProgram r500{};
};

struct R300TexMeta {
    uint8_t  fmt = 0;        // 0=ARGB8888, 1=RGB565, 2=ARGB4444, 3=ARGB1555
    uint8_t  mip_levels = 1; // 1..5
    uint32_t mip_off[4]{};
};

struct R300Dev {
    FbDev          base{};
    abi::IoRing*   ring = nullptr;
    uintptr_t      mmio = 0;
    uint16_t       device_id = 0;
    uint8_t        irq = 0;
    bool           irq_claimed = false;
    bool           cp_ucode_loaded = false;
    R300Gen        gen = R300Gen::kR300;
    bool           is_r500 = false;

    uint32_t       mc_fb_base = 0;
    uint32_t       scanout_vram_off = 0;
    uint32_t       ring_vram_off = 0;
    uintptr_t      ring_va = 0;
    uint32_t       cursor_vram_off = 0;
    uintptr_t      cursor_va = 0;
    uint32_t       wb_mc = 0;
    uintptr_t      wb_va = 0;

    // CP Ring state
    bool           cp_enabled = false;
    bool           cp_3d_dirty = false;
    bool           cp_2d_dirty = false;
    uint32_t       cp_csq_cntl = 0;
    uint32_t       cp_wptr = 0;
    uint32_t       cp_pending = 0;
    uint32_t       cp_reset_count = 0;

    // Cursor state
    int32_t        cur_x = 0;
    int32_t        cur_y = 0;
    uint32_t       cur_hot_x = 0;
    uint32_t       cur_hot_y = 0;
    bool           cur_ready = false;
    bool           cur_visible = false;

    // EDID preferred mode
    EdidModeInfo   edid{};

    // 3D pipeline state
    uint32_t       state_flags = 0u;
    uint32_t       sc_x = 0u, sc_y = 0u, sc_w = 0u, sc_h = 0u;
    uint32_t       alpha_func = 4u; // GL_GREATER
    uint8_t        alpha_ref = 128u;
    bool           fog_enabled = false;
    uint32_t       fog_rgb = 0u;
    bool           z_is_24s8 = false;
    uint32_t       stencil_func = 7u; // GL_ALWAYS
    uint8_t        stencil_ref = 0u;
    uint8_t        stencil_mask = 0xFFu;
    uint8_t        stencil_writemask = 0xFFu;
    uint32_t       stencil_sfail = 0u;
    uint32_t       stencil_zfail = 0u;
    uint32_t       stencil_zpass = 0u;
    R300TexMeta    tex_meta[2]{};

    // Custom TGSI fragment shaders
    R300ShaderSlot shaders[kMaxCustomShaders]{};
    uint32_t       bound_fs_id = 0u;

    // Dirty-state cache
    bool           state_dirty = true;
    bool           static_inited = false;
    uint32_t       last_dst_off = 0xFFFFFFFFu;
    uint32_t       last_dst_pitch = 0xFFFFFFFFu;
    uint32_t       last_z_off = 0xFFFFFFFFu;
    uint32_t       last_z_pitch = 0xFFFFFFFFu;
    uint32_t       last_z_fmt = 0xFFFFFFFFu;
    uint32_t       last_zb_cntl = 0xFFFFFFFFu;
    uint32_t       last_zstencil = 0xFFFFFFFFu;
    uint32_t       last_stencilref = 0xFFFFFFFFu;
    uint32_t       last_blend = 0xFFFFFFFFu;
    uint32_t       last_ablend = 0xFFFFFFFFu;
    uint32_t       last_sc0 = 0xFFFFFFFFu;
    uint32_t       last_sc1 = 0xFFFFFFFFu;
    uint32_t       last_alpha = 0xFFFFFFFFu;
    uint32_t       last_fog_blend = 0xFFFFFFFFu;
    uint32_t       last_fog_rgb = 0xFFFFFFFFu;
    uint32_t       last_tx_enable = 0xFFFFFFFFu;
    uint32_t       last_shader_key = 0xFFFFFFFFu;
    uint32_t       last_vtx_key = 0xFFFFFFFFu;
    uint32_t       last_tx_filter0[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t       last_tx_format0[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t       last_tx_format1[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t       last_tx_format2[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t       last_tx_offset[2]  = {0xFFFFFFFFu, 0xFFFFFFFFu};
};

R300Dev g_r300{};

inline void r300_mb() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

inline uint32_t r32(const R300Dev* d, uintptr_t reg) { return mmio_r32(d->mmio, reg); }
inline void     w32(const R300Dev* d, uintptr_t reg, uint32_t v) { mmio_w32(d->mmio, reg, v); r300_mb(); }

void r300_invalidate_cache(R300Dev* d) {
    d->state_dirty     = true;
    d->last_dst_off    = 0xFFFFFFFFu;
    d->last_dst_pitch  = 0xFFFFFFFFu;
    d->last_z_off      = 0xFFFFFFFFu;
    d->last_z_pitch    = 0xFFFFFFFFu;
    d->last_z_fmt      = 0xFFFFFFFFu;
    d->last_zb_cntl    = 0xFFFFFFFFu;
    d->last_zstencil   = 0xFFFFFFFFu;
    d->last_stencilref = 0xFFFFFFFFu;
    d->last_blend      = 0xFFFFFFFFu;
    d->last_ablend     = 0xFFFFFFFFu;
    d->last_sc0        = 0xFFFFFFFFu;
    d->last_sc1        = 0xFFFFFFFFu;
    d->last_alpha      = 0xFFFFFFFFu;
    d->last_fog_blend  = 0xFFFFFFFFu;
    d->last_fog_rgb    = 0xFFFFFFFFu;
    d->last_tx_enable  = 0xFFFFFFFFu;
    d->last_shader_key = 0xFFFFFFFFu;
    d->last_vtx_key    = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < 2u; ++i) {
        d->last_tx_filter0[i] = 0xFFFFFFFFu;
        d->last_tx_format0[i] = 0xFFFFFFFFu;
        d->last_tx_format1[i] = 0xFFFFFFFFu;
        d->last_tx_format2[i] = 0xFFFFFFFFu;
        d->last_tx_offset[i]  = 0xFFFFFFFFu;
    }
}

// --- Chipset Classification ---
const char* r300_classify(uint16_t dev_id, R300Gen* out_gen) {
    switch (dev_id) {
        // R300 (Radeon 9500 / 9700)
        case 0x4144u: case 0x4145u: case 0x4146u: case 0x4147u:
        case 0x4E44u: case 0x4E45u: case 0x4E46u: case 0x4E47u:
            *out_gen = R300Gen::kR300; return "amd-r300";
        // R350 / R360 (Radeon 9800 / 9800 Pro / 9800 XT)
        case 0x4148u: case 0x4E48u: case 0x4E49u: case 0x4E4Au: case 0x4E4Bu:
            *out_gen = R300Gen::kR300; return "amd-r350";
        // RV350 / RV360 (Radeon 9550 / 9600 / Mobility 9600/9700)
        case 0x4150u: case 0x4151u: case 0x4152u: case 0x4153u:
        case 0x4E50u: case 0x4E54u:
            *out_gen = R300Gen::kR300; return "amd-rv350";
        // RV370 / RV380 (Radeon X300 / X550 / X600)
        case 0x3E50u: case 0x5460u: case 0x5B60u: case 0x5B62u: case 0x5B63u:
            *out_gen = R300Gen::kR300; return "amd-rv370";

        // R420 / R423 / R430 / R480 (Radeon X800 / X850)
        case 0x4A48u: case 0x4A49u: case 0x4A4Au: case 0x4A4Bu: case 0x4A4Cu: case 0x4A50u:
        case 0x5548u: case 0x5549u: case 0x554Au: case 0x554Bu: case 0x554Du: case 0x554Fu:
        case 0x5D4Du: case 0x5D4Fu: case 0x5D52u:
            *out_gen = R300Gen::kR400; return "amd-r420";
        // RV410 (Radeon X700)
        case 0x5653u: case 0x5E4Bu: case 0x5E4Cu: case 0x5E4Du:
            *out_gen = R300Gen::kR400; return "amd-rv410";
        // RS480 / RS482 (Radeon Xpress 200)
        case 0x5954u: case 0x5974u:
            *out_gen = R300Gen::kR400; return "amd-rs480";

        // RV515 / RV516 (Radeon X1300 / X1550)
        case 0x7142u: case 0x7146u: case 0x7147u: case 0x7149u: case 0x7183u:
            *out_gen = R300Gen::kR500; return "amd-rv515";
        // R520 (Radeon X1800)
        case 0x7100u: case 0x7109u: case 0x710Au:
            *out_gen = R300Gen::kR500; return "amd-r520";
        // RV530 (Radeon X1600 / X1650)
        case 0x71C0u: case 0x71C2u: case 0x71C5u: case 0x71C6u:
            *out_gen = R300Gen::kR500; return "amd-rv530";
        // RV560 / RV570 (Radeon X1650 XT / X1950 Pro / GT)
        case 0x7280u: case 0x7288u: case 0x7291u:
            *out_gen = R300Gen::kR500; return "amd-rv570";
        // R580 (Radeon X1900 / X1950 XT / XTX)
        case 0x7240u: case 0x7244u: case 0x7249u: case 0x724Bu:
            *out_gen = R300Gen::kR500; return "amd-r580";

        default:
            *out_gen = R300Gen::kR300; return "amd-r300";
    }
}

// --- DDC2B I2C Bit-Bang Callbacks for EDID Probing ---
void r300_ddc_delay(void* ctx) {
    auto* d = static_cast<R300Dev*>(ctx);
    for (int i = 0; i < 64; ++i) (void)r32(d, kRegRbbmStatus);
}

void r300_ddc_set_lines(void* ctx, bool sda_hi, bool scl_hi) {
    auto* d = static_cast<R300Dev*>(ctx);
    if (d->is_r500) {
        // AVIVO DC_GPIO_DDC1: bit 0 = SCL, bit 8 = SDA (active-low open-drain via EN)
        w32(d, kRegDcGpioDdc1Mask, (1u << 0) | (1u << 8));
        w32(d, kRegDcGpioDdc1A, 0u);
        uint32_t en = 0u;
        if (!scl_hi) en |= (1u << 0);
        if (!sda_hi) en |= (1u << 8);
        w32(d, kRegDcGpioDdc1En, en);
    } else {
        // Legacy GPIO_VGA_DDC (0x0060): mask 24/25, EN 16(SDA)/17(SCL)
        uint32_t v = (1u << 24) | (1u << 25);
        if (!sda_hi) v |= (1u << 16);
        if (!scl_hi) v |= (1u << 17);
        w32(d, kRegGpioVgaDdc, v);
    }
}

bool r300_ddc_get_sda(void* ctx) {
    auto* d = static_cast<R300Dev*>(ctx);
    if (d->is_r500) {
        return (r32(d, kRegDcGpioDdc1Y) & (1u << 8)) != 0u;
    }
    return (r32(d, kRegGpioVgaDdc) & (1u << 8)) != 0u;
}

bool r300_probe_edid(R300Dev* d) {
    I2cBitBangBus bus{};
    bus.ctx       = d;
    bus.set_lines = r300_ddc_set_lines;
    bus.get_sda   = r300_ddc_get_sda;
    bus.delay     = r300_ddc_delay;
    return edid_read_i2c(bus, &d->edid);
}

// --- Forward Declarations ---
void r300_init_2d(R300Dev* d);
void r300_engine_reset(R300Dev* d);

// --- FIFO, Cache Flush, CP PM4 Ring & IRQ Fence ---
void r300_wait_fifo(R300Dev* d, uint32_t entries) {
    for (uint32_t spin = 0; spin < 200000u; ++spin) {
        if ((r32(d, kRegRbbmStatus) & kRbbmFifoMask) >= entries) return;
    }
}

void r300_flush_caches_mmio(R300Dev* d) {
    w32(d, kRegRb2dDstCacheCtl, kDstCacheFlushAll);
    for (uint32_t spin = 0; spin < 10000u; ++spin) {
        if ((r32(d, kRegRb2dDstCacheCtl) & kDstCacheBusy) == 0u) break;
    }
    w32(d, kRegRb3dDstCacheCtl, kDstCacheFlushAll);
    for (uint32_t spin = 0; spin < 10000u; ++spin) {
        if ((r32(d, kRegRb3dDstCacheCtl) & kDstCacheBusy) == 0u) break;
    }
    w32(d, kRegZbZCacheCtl, kZCacheFlushAll);
}

inline void r300_cp_push(R300Dev* d, uint32_t dw) {
    auto* rb = reinterpret_cast<volatile uint32_t*>(d->ring_va);
    rb[d->cp_wptr] = abi::cpu_to_le32(dw);
    d->cp_wptr = (d->cp_wptr + 1u) & kRingMaskDw;
    ++d->cp_pending;
}

bool r300_cp_flush(R300Dev* d) {
    if (!d->cp_enabled || d->cp_pending == 0u) return true;
    const bool use_irq = (d->irq_claimed && d->ring != nullptr);

    if (use_irq) {
        r300_cp_push(d, pm4_type0(kRegGenIntStatus, 1u));
        r300_cp_push(d, kGenIntSwFire);
    }

    r300_mb();
    w32(d, kRegCpRbWptr, d->cp_wptr);

    auto* rptr_wb = reinterpret_cast<volatile uint32_t*>(d->wb_va);
    const uint32_t fast_spins = use_irq ? 64u : 200000u;
    for (uint32_t spin = 0; spin < fast_spins; ++spin) {
        r300_mb();
        const uint32_t wb_cur = abi::le32_to_cpu(*rptr_wb) & kRingMaskDw;
        if (wb_cur == d->cp_wptr || (r32(d, kRegCpRbRptr) & kRingMaskDw) == d->cp_wptr) {
            if (use_irq && (r32(d, kRegGenIntStatus) & kGenIntSwTest) != 0u) {
                w32(d, kRegGenIntStatus, kGenIntSwTest);
            }
            d->cp_pending = 0u;
            return true;
        }
    }

    if (use_irq) {
        for (uint32_t tries = 0; tries < 20u; ++tries) {
            (void)usr::ring_call(*d->ring, usr::make_sqe(abi::OpCode::kIrqWait, d->irq, 0, 0, 50u, 144));
            if ((r32(d, kRegGenIntStatus) & kGenIntSwTest) != 0u) {
                w32(d, kRegGenIntStatus, kGenIntSwTest);
            }
            r300_mb();
            const uint32_t wb_cur = abi::le32_to_cpu(*rptr_wb) & kRingMaskDw;
            if (wb_cur == d->cp_wptr || (r32(d, kRegCpRbRptr) & kRingMaskDw) == d->cp_wptr) {
                d->cp_pending = 0u;
                return true;
            }
        }
    }

    r300_engine_reset(d);
    return false;
}

void r300_cp_reserve(R300Dev* d, uint32_t dwords) {
    if (!d->cp_enabled) return;
    if (d->cp_pending + dwords + 32u >= kRingDwords) {
        (void)r300_cp_flush(d);
    }
}

void r300_emit_reg(R300Dev* d, uintptr_t reg, uint32_t val) {
    if (!d->cp_enabled) {
        r300_wait_fifo(d, 1u);
        w32(d, reg, val);
        return;
    }
    r300_cp_reserve(d, 2u);
    if (!d->cp_enabled) {
        r300_wait_fifo(d, 1u);
        w32(d, reg, val);
        return;
    }
    r300_cp_push(d, pm4_type0(static_cast<uint32_t>(reg), 1u));
    r300_cp_push(d, val);
}

void r300_emit_reg_seq(R300Dev* d, uintptr_t reg, const uint32_t* vals, uint32_t count) {
    if (count == 0u) return;
    if (!d->cp_enabled) {
        for (uint32_t i = 0; i < count; ++i) {
            r300_wait_fifo(d, 1u);
            w32(d, reg + i * 4u, vals[i]);
        }
        return;
    }
    r300_cp_reserve(d, count + 1u);
    if (!d->cp_enabled) {
        for (uint32_t i = 0; i < count; ++i) {
            r300_wait_fifo(d, 1u);
            w32(d, reg + i * 4u, vals[i]);
        }
        return;
    }
    r300_cp_push(d, pm4_type0(static_cast<uint32_t>(reg), count));
    for (uint32_t i = 0; i < count; ++i) r300_cp_push(d, vals[i]);
}

inline void r300_set_cached(R300Dev* d, uint32_t& slot, uintptr_t reg, uint32_t val) {
    if (!d->state_dirty && slot == val) return;
    slot = val;
    r300_emit_reg(d, reg, val);
}

void r300_cp_init(R300Dev* d) {
    if (!d->cp_ucode_loaded || d->ring_va == 0 || d->wb_va == 0) {
        d->cp_enabled = false;
        return;
    }
    auto* rb = reinterpret_cast<volatile uint32_t*>(d->ring_va);
    for (uint32_t i = 0; i < kRingDwords; ++i) rb[i] = abi::cpu_to_le32(pm4_type2());
    *reinterpret_cast<volatile uint32_t*>(d->wb_va) = 0u;
    r300_mb();

    d->cp_wptr = 0u;
    d->cp_pending = 0u;

    const uint32_t rb_mc = d->mc_fb_base + d->ring_vram_off;
    w32(d, kRegCpRbBase, rb_mc);
    // CP_RB_CNTL: RB_BUFSZ = log2(8192 dwords) - 1 = 12 (32 KiB)
    w32(d, kRegCpRbCntl, 12u);
    w32(d, kRegCpRbRptrAddr, d->wb_mc);
    w32(d, kRegCpRbWptr, 0u);

    const uint32_t csq = r32(d, kRegCpCsqCntl);
    if (csq != 0u && csq != 0xFFFFFFFFu) {
        d->cp_csq_cntl = csq;
    } else {
        d->cp_csq_cntl = (1u << 28); // CSQ_PRIBM_INDBM
        w32(d, kRegCpCsqCntl, d->cp_csq_cntl);
    }

    if (d->irq_claimed) {
        w32(d, kRegGenIntStatus, kGenIntSwTest);
        w32(d, kRegGenIntCntl, kGenIntSwEn);
    }
    d->cp_enabled = true;
}

void r300_engine_reset(R300Dev* d) {
    w32(d, kRegGenIntCntl, 0u);
    r300_flush_caches_mmio(d);

    const uint32_t orig = r32(d, kRegRbbmSoftReset);
    w32(d, kRegRbbmSoftReset, orig | kSoftResetEngineMask);
    (void)r32(d, kRegRbbmSoftReset);
    spin_delay(2000u);
    w32(d, kRegRbbmSoftReset, orig & ~kSoftResetEngineMask);
    (void)r32(d, kRegRbbmSoftReset);
    spin_delay(2000u);

    w32(d, kRegGenIntStatus, 0xFFFFFFFFu);

    d->cp_wptr = 0u;
    d->cp_pending = 0u;
    d->cp_3d_dirty = false;
    d->cp_2d_dirty = false;
    d->static_inited = false;
    r300_invalidate_cache(d);

    ++d->cp_reset_count;
    if (d->cp_reset_count > 3u || !d->cp_ucode_loaded) {
        d->cp_enabled = false;
    } else if (d->cp_enabled) {
        r300_cp_init(d);
    }
    r300_init_2d(d);
}

void r300_wait_idle_mmio(R300Dev* d) {
    r300_wait_fifo(d, 64u);
    bool idle = false;
    for (uint32_t spin = 0; spin < 400000u; ++spin) {
        if ((r32(d, kRegRbbmStatus) & kRbbmGuiActive) == 0u) {
            idle = true;
            break;
        }
    }
    if (!idle) {
        r300_engine_reset(d);
        return;
    }
    r300_flush_caches_mmio(d);
}

void r300_sync_3d_to_2d(R300Dev* d) {
    if (d->cp_3d_dirty) {
        d->cp_3d_dirty = false;
        r300_emit_reg(d, kRegWaitUntil, 1u << 17); // WAIT_3D_IDLECLEAN
        r300_emit_reg(d, kRegRb3dDstCacheCtl, kDstCacheFlushAll);
        r300_emit_reg(d, kRegZbZCacheCtl, kZCacheFlushAll);
    }
}

void r300_sync_2d_to_3d(R300Dev* d) {
    if (d->cp_2d_dirty) {
        d->cp_2d_dirty = false;
        r300_emit_reg(d, kRegWaitUntil, 1u << 16); // WAIT_2D_IDLECLEAN
        r300_emit_reg(d, kRegRb2dDstCacheCtl, kDstCacheFlushAll);
    }
}

void r300_hw_wait_idle(FbDev* self) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    r300_sync_3d_to_2d(d);
    if (d->cp_enabled && d->cp_pending > 0u) {
        (void)r300_cp_flush(d);
    }
    r300_wait_idle_mmio(d);
}

// --- Legacy Indirect PLL (R300 / R400) ---
inline uint32_t r_pll(const R300Dev* d, uint8_t idx) {
    w32(d, kRegClockCntlIndex, (r32(d, kRegClockCntlIndex) & ~0xBFu) | static_cast<uint32_t>(idx & 0x3Fu));
    return r32(d, kRegClockCntlData);
}

inline void w_pll(const R300Dev* d, uint8_t idx, uint32_t val) {
    w32(d, kRegClockCntlIndex, (r32(d, kRegClockCntlIndex) & ~0xBFu) |
        static_cast<uint32_t>(idx & 0x3Fu) | kPllWrEn);
    w32(d, kRegClockCntlData, val);
}

void r300_set_legacy_pll(R300Dev* d, uint32_t dotclk_khz) {
    // 27.00 MHz XTAL: pclk = (27000 * fb_div) / (ref_div * post_div)
    static constexpr uint32_t kPostDivs[]  = {1u, 2u, 4u, 8u, 3u, 6u, 12u};
    static constexpr uint32_t kPostCodes[] = {0u, 1u, 2u, 3u, 4u, 6u, 7u};
    const uint32_t ref_div = 12u;
    uint32_t best_fb = 116u, best_code = 2u, best_err = 0xFFFFFFFFu;
    for (size_t i = 0; i < sizeof(kPostDivs) / sizeof(kPostDivs[0]); ++i) {
        const uint32_t vco = dotclk_khz * kPostDivs[i];
        if (vco < 200000u || vco > 500000u) continue;
        const uint32_t fb = (vco * ref_div + 13500u) / 27000u;
        if (fb < 4u || fb > 511u) continue;
        const uint32_t clk = (27000u * fb) / (ref_div * kPostDivs[i]);
        const uint32_t err = (clk > dotclk_khz) ? (clk - dotclk_khz) : (dotclk_khz - clk);
        if (err < best_err) {
            best_err  = err;
            best_fb   = fb;
            best_code = kPostCodes[i];
        }
    }

    w_pll(d, kPllVclkEcpCntl, r_pll(d, kPllVclkEcpCntl) & ~3u);
    w_pll(d, kPllPpllCntl, r_pll(d, kPllPpllCntl) | kPpllReset | kPpllAtomicUpdateEn | kPpllVgaAtomicUpdateEn);
    w_pll(d, kPllPpllRefDiv, (r_pll(d, kPllPpllRefDiv) & ~0x3FFu) | (ref_div & 0x3FFu));
    w_pll(d, kPllPpllDiv3, (best_fb & 0x7FFu) | ((best_code & 0x7u) << 16));
    w_pll(d, kPllHTotalCntl, 0u);
    w32(d, kRegClockCntlIndex, (r32(d, kRegClockCntlIndex) & ~0x300u) | kPllDivSel3);
    w_pll(d, kPllPpllCntl, r_pll(d, kPllPpllCntl) & ~(kPpllReset | kPpllSleep));
    spin_delay(20000u);
    w_pll(d, kPllVclkEcpCntl, (r_pll(d, kPllVclkEcpCntl) & ~3u) | 3u);
}

// --- AVIVO P1PLL (R500) ---
void r500_set_avivo_pll(R300Dev* d, uint32_t dotclk_khz) {
    uint32_t best_ref = 2u, best_fb = 60u, best_post = 12u, best_err = 0xFFFFFFFFu;
    for (uint32_t ref = 2u; ref <= 16u; ++ref) {
        for (uint32_t post = 2u; post <= 32u; ++post) {
            const uint32_t vco = dotclk_khz * post;
            if (vco < 600000u || vco > 1200000u) continue;
            const uint32_t fb = (vco * ref + 13500u) / 27000u;
            if (fb < 16u || fb > 255u) continue;
            const uint32_t clk = (27000u * fb) / (ref * post);
            const uint32_t err = (clk > dotclk_khz) ? (clk - dotclk_khz) : (dotclk_khz - clk);
            if (err < best_err) {
                best_err  = err;
                best_ref  = ref;
                best_fb   = fb;
                best_post = post;
            }
        }
    }
    w32(d, kRegP1PllRefDiv, best_ref);
    w32(d, kRegP1PllFbDiv, best_fb << 16);
    w32(d, kRegP1PllPostDiv, best_post);
    w32(d, kRegP1PllCntl, r32(d, kRegP1PllCntl) | 1u);
    spin_delay(10000u);
}

// --- KMS Modesetting & Scanout ---
bool r300_hw_set_mode(FbDev* self, uint32_t width, uint32_t height, uint32_t bpp) {
    if (bpp != 32u) return false;
    auto* d = reinterpret_cast<R300Dev*>(self);
    const VesaModeTiming* m = find_vesa_mode(width, height);
    if (!m) return false;

    const uint32_t pitch_align = d->is_r500 ? 64u : 16u;
    const uint32_t pitch_px = (width + pitch_align - 1u) & ~(pitch_align - 1u);
    const uint32_t pitch_bytes = pitch_px * 4u;
    const size_t fb_bytes = static_cast<size_t>(pitch_bytes) * height;
    if (fb_bytes > d->base.vram_bytes) return false;

    r300_hw_wait_idle(self);

    if (d->is_r500) {
        // AVIVO D1CRTC / D1GRPH modesetting
        w32(d, kRegD1VgaControl, 0u);
        w32(d, kRegVgaRenderControl, 0u);
        w32(d, kRegD1CrtcUpdateLock, 1u);
        w32(d, kRegD1CrtcControl, 0u);
        spin_delay(5000u);

        r500_set_avivo_pll(d, m->dotclk_khz);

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

        const uint32_t fb_mc = d->mc_fb_base & 0xFFFFFF00u;
        w32(d, kRegD1GrphEnable, 1u);
        w32(d, kRegD1GrphControl, (2u << 0) | (0u << 8)); // 32bpp ARGB8888 linear
        w32(d, kRegD1GrphPrimaryAddr, fb_mc);
        w32(d, kRegD1GrphSecondaryAddr, fb_mc);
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

        w32(d, kRegD1CrtcControl, 1u);
        w32(d, kRegD1CrtcUpdateLock, 0u);
    } else {
        // Legacy CRTC1 modesetting (R300 / R400)
        w32(d, kRegCrtcExtCntl, kCrtcVgaAtiLinear | kCrtcXcrtCntEn | (1u << 8));

        const uint32_t h_sync_wid = m->h_sync_end - m->h_sync_start;
        const uint32_t v_sync_wid = m->v_sync_end - m->v_sync_start;
        const uint32_t h_pol = m->hsync_pos ? 0u : 1u;
        const uint32_t v_pol = m->vsync_pos ? 0u : 1u;

        w32(d, kRegCrtcHTotalDisp, (((m->w / 8u) - 1u) << 16) | ((m->h_total / 8u) - 1u));
        w32(d, kRegCrtcHSyncStrtWid, (h_pol << 23) | (((h_sync_wid / 8u) & 0x3Fu) << 16) |
                                     ((m->h_sync_start - 1u) & 0x1FFFu));
        w32(d, kRegCrtcVTotalDisp, ((m->h - 1u) << 16) | (m->v_total - 1u));
        w32(d, kRegCrtcVSyncStrtWid, (v_pol << 23) | ((v_sync_wid & 0x1Fu) << 16) |
                                     ((m->v_sync_start - 1u) & 0x0FFFu));
        w32(d, kRegOvrClr, 0u);
        w32(d, kRegOvrWidLeftRight, 0u);
        w32(d, kRegOvrWidTopBottom, 0u);
        w32(d, kRegDisplayBaseAddr, d->mc_fb_base);
        w32(d, kRegCrtcOffset, 0u);
        w32(d, kRegCrtcOffsetCntl, 0u);
        const uint32_t pitch_chars = pitch_px / 8u;
        w32(d, kRegCrtcPitch, (pitch_chars << 16) | pitch_chars);

#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        w32(d, kRegSurfaceCntl, 1u << 21);
#else
        w32(d, kRegSurfaceCntl, 0u);
#endif

        r300_set_legacy_pll(d, m->dotclk_khz);

        w32(d, kRegDacCntl, kDac8BitEn | kDacVgaAdrEn | kDacMaskAll);
        w32(d, kRegPaletteIndex, 0u);
        for (uint32_t i = 0; i < 256u; ++i) {
            w32(d, kRegPaletteData, (i << 16) | (i << 8) | i);
        }

        uint32_t gen = kCrtcPixWidth32 | kCrtcExtDispEn | kCrtcEn | kCrtcCurModeArgb;
        if (d->cur_visible) gen |= kCrtcCurEn;
        w32(d, kRegCrtcGenCntl, gen);
        w32(d, kRegCrtcExtCntl, kCrtcVgaAtiLinear | kCrtcXcrtCntEn | kCrtcCrtOn);
    }

    d->base.width       = width;
    d->base.height      = height;
    d->base.pitch       = pitch_bytes;
    d->base.bpp         = 32u;
    d->base.fb_bytes    = fb_bytes;
    d->scanout_vram_off = 0u;
    r300_invalidate_cache(d);
    r300_init_2d(d);
    return true;
}

bool r300_hw_set_scanout(FbDev* self, uint32_t vram_off, bool vsync) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (vram_off >= d->base.vram_bytes) return false;
    r300_sync_3d_to_2d(d);
    if (d->cp_enabled && d->cp_pending > 0u) {
        (void)r300_cp_flush(d);
    }

    if (d->is_r500) {
        const uint32_t surf_mc = (d->mc_fb_base + vram_off) & 0xFFFFFF00u;
        w32(d, kRegD1GrphFlipControl, vsync ? 0u : 1u);
        w32(d, kRegD1GrphUpdate, 1u << 16);
        w32(d, kRegD1GrphPrimaryAddr, surf_mc);
        w32(d, kRegD1GrphSecondaryAddr, surf_mc);
        w32(d, kRegD1GrphUpdate, 0u);
        if (vsync) {
            for (uint32_t i = 0; i < 200000u; ++i) {
                if ((r32(d, kRegD1GrphUpdate) & (1u << 8)) == 0u) break;
                asm volatile("" ::: "memory");
            }
        }
    } else {
        if (vsync) {
            const uint32_t vact = d->base.height ? d->base.height : 768u;
            auto in_vblank = [&]() -> bool {
                if ((r32(d, kRegCrtcStatus) & 1u) != 0u) return true;
                const uint32_t cur_line = (r32(d, kRegCrtcVlineCrnt) >> 16) & 0x7FFu;
                return cur_line >= vact;
            };
            for (uint32_t i = 0; i < 400000u && in_vblank(); ++i) {}
            for (uint32_t i = 0; i < 400000u && !in_vblank(); ++i) {}
        }
        w32(d, kRegCrtcOffsetCntl, 0u);
        w32(d, kRegCrtcOffset, vram_off & ~0x3Fu);
    }
    d->scanout_vram_off = vram_off;
    return true;
}

// --- 64x64 ARGB8888 Hardware Mouse Cursor ---
bool r300_hw_cursor_set(FbDev* self, const uint32_t* argb64x64, uint32_t hot_x, uint32_t hot_y) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (d->cursor_va == 0) return false;
    auto* dst = reinterpret_cast<volatile uint32_t*>(d->cursor_va);
    if (argb64x64) {
        for (uint32_t i = 0; i < 64u * 64u; ++i) {
            dst[i] = abi::cpu_to_le32(argb64x64[i]);
        }
    } else {
        for (uint32_t i = 0; i < 64u * 64u; ++i) dst[i] = 0u;
    }
    r300_mb();

    d->cur_hot_x = hot_x & 63u;
    d->cur_hot_y = hot_y & 63u;
    d->cur_ready = true;

    if (d->is_r500) {
        const uint32_t cur_mc = (d->mc_fb_base + d->cursor_vram_off) & 0xFFFFFF00u;
        w32(d, kRegD1CurUpdate, 1u << 16);
        w32(d, kRegD1CurSurfaceAddr, cur_mc);
        w32(d, kRegD1CurSize, (63u << 16) | 63u);
        w32(d, kRegD1CurHotSpot, (d->cur_hot_x << 16) | d->cur_hot_y);
        w32(d, kRegD1CurControl, (d->cur_visible ? 1u : 0u) | (2u << 8)); // 24bpp + alpha premult
        w32(d, kRegD1CurUpdate, 0u);
    } else {
        w32(d, kRegCurOffset, d->cursor_vram_off & ~0x3Fu);
        uint32_t gen = (r32(d, kRegCrtcGenCntl) & ~kCrtcCurModeMask) | kCrtcCurModeArgb;
        w32(d, kRegCrtcGenCntl, gen);
    }
    return true;
}

bool r300_hw_cursor_move(FbDev* self, int32_t x, int32_t y, bool visible) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (!d->cur_ready) return false;
    d->cur_x = x;
    d->cur_y = y;
    d->cur_visible = visible;

    if (d->is_r500) {
        const uint32_t cx = (x < 0) ? 0u : static_cast<uint32_t>(x);
        const uint32_t cy = (y < 0) ? 0u : static_cast<uint32_t>(y);
        w32(d, kRegD1CurUpdate, 1u << 16);
        w32(d, kRegD1CurPosition, ((cx & 0xFFFFu) << 16) | (cy & 0xFFFFu));
        w32(d, kRegD1CurControl, (visible ? 1u : 0u) | (2u << 8));
        w32(d, kRegD1CurUpdate, 0u);
    } else {
        int32_t px = x - static_cast<int32_t>(d->cur_hot_x);
        int32_t py = y - static_cast<int32_t>(d->cur_hot_y);
        uint32_t ox = 0u, oy = 0u;
        if (px < 0) { ox = static_cast<uint32_t>((-px < 64) ? -px : 63); px = 0; }
        if (py < 0) { oy = static_cast<uint32_t>((-py < 64) ? -py : 63); py = 0; }

        const uint32_t off = d->cursor_vram_off & ~0x3Fu;
        w32(d, kRegCurOffset, off | (1u << 31));
        w32(d, kRegCurHorzVertOff, (ox << 16) | oy);
        w32(d, kRegCurHorzVertPosn, (static_cast<uint32_t>(px) << 16) | static_cast<uint32_t>(py));
        w32(d, kRegCurOffset, off);

        uint32_t gen = (r32(d, kRegCrtcGenCntl) & ~kCrtcCurModeMask) | kCrtcCurModeArgb;
        if (visible) gen |= kCrtcCurEn;
        else gen &= ~kCrtcCurEn;
        w32(d, kRegCrtcGenCntl, gen);
    }
    return true;
}

// --- Hardware 2D Blitter ---
inline uint64_t r300_hw_pitch_bytes(uint32_t pitch_px, uint32_t bpp_bytes) {
    return (static_cast<uint64_t>(pitch_px) * bpp_bytes + 63u) & ~uint64_t(63u);
}

inline uint32_t r300_pitch_offset_bpp(uint32_t mc_base, uint32_t vram_off, uint32_t pitch_px, uint32_t bpp_bytes) {
    const uint32_t pitch_64b = ((pitch_px * bpp_bytes) + 63u) >> 6;
    const uint32_t off_1k    = (mc_base + vram_off) >> 10;
    return (pitch_64b << 22) | (off_1k & 0x3FFFFFu);
}

void r300_init_2d(R300Dev* d) {
    r300_wait_fifo(d, 8u);
    w32(d, kRegDefaultScBottomR, (0x1FFFu << 16) | 0x1FFFu);
    w32(d, kRegScTopLeft, 0u);
    w32(d, kRegScBottomRight, (0x1FFFu << 16) | 0x1FFFu);
    w32(d, kRegDpWriteMask, 0xFFFFFFFFu);
    w32(d, kRegIsyncCntl, 0x0000001Fu); // Hardware 2D<->3D auto-sync
    r300_flush_caches_mmio(d);
    r300_invalidate_cache(d);
}

bool r300_hw_fill_rect(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                       uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    if (w == 0u || h == 0u) return true;
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (pitch_px == 0u || pitch_px > 4096u || ((pitch_px * 4u) & 63u) != 0u || x > pitch_px || w > pitch_px - x) return false;
    const uint64_t hw_pitch = r300_hw_pitch_bytes(pitch_px, 4u);
    if (static_cast<uint64_t>(dst_vram_off) + (static_cast<uint64_t>(y) + h) * hw_pitch > d->base.vram_bytes) {
        return false;
    }
    r300_sync_3d_to_2d(d);
    r300_emit_reg(d, kRegDpGuiMasterCntl,
        kGmcDstPitchOffCntl | kGmcDst32Bpp | kGmcBrushSolidColor |
        kGmcRop3PatCopy | kGmcClrCmpCntlDis | kGmcAuxClipDis);
    r300_emit_reg(d, kRegDstPitchOffset, r300_pitch_offset_bpp(d->mc_fb_base, dst_vram_off, pitch_px, 4u));
    r300_emit_reg(d, kRegDpBrushFrgdClr, rgb & 0x00FFFFFFu);
    r300_emit_reg(d, kRegDpCntl, 3u);
    r300_emit_reg(d, kRegDstYX, (y << 16) | (x & 0xFFFFu));
    r300_emit_reg(d, kRegDstHeightWidth, (h << 16) | (w & 0xFFFFu));
    d->cp_2d_dirty = true;
    if (!d->cp_enabled) r300_hw_wait_idle(self);
    return true;
}

bool r300_hw_blit_2d(FbDev* self, uint32_t dst_vram_off, uint32_t src_vram_off, uint32_t pitch_px,
                     uint32_t dx, uint32_t dy, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
    if (w == 0u || h == 0u) return true;
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (pitch_px == 0u || pitch_px > 4096u || ((pitch_px * 4u) & 63u) != 0u || dx > pitch_px || w > pitch_px - dx ||
        sx > pitch_px || w > pitch_px - sx) return false;
    const uint64_t hw_pitch = r300_hw_pitch_bytes(pitch_px, 4u);
    if (static_cast<uint64_t>(dst_vram_off) + (static_cast<uint64_t>(dy) + h) * hw_pitch > d->base.vram_bytes) {
        return false;
    }
    if (static_cast<uint64_t>(src_vram_off) + (static_cast<uint64_t>(sy) + h) * hw_pitch > d->base.vram_bytes) {
        return false;
    }
    r300_sync_3d_to_2d(d);
    uint32_t dir = 3u;
    uint32_t sx_e = sx, sy_e = sy, dx_e = dx, dy_e = dy;
    if (dst_vram_off == src_vram_off) {
        if (dy > sy) { dir &= ~2u; sy_e += h - 1u; dy_e += h - 1u; }
        if (dx > sx) { dir &= ~1u; sx_e += w - 1u; dx_e += w - 1u; }
    }
    r300_emit_reg(d, kRegDpGuiMasterCntl,
        kGmcSrcPitchOffCntl | kGmcDstPitchOffCntl | kGmcDst32Bpp |
        kGmcSrcDatatypeColor | kGmcRop3SrcCopy | kGmcDpSrcSourceMem |
        kGmcClrCmpCntlDis | kGmcAuxClipDis);
    r300_emit_reg(d, kRegSrcPitchOffset, r300_pitch_offset_bpp(d->mc_fb_base, src_vram_off, pitch_px, 4u));
    r300_emit_reg(d, kRegDstPitchOffset, r300_pitch_offset_bpp(d->mc_fb_base, dst_vram_off, pitch_px, 4u));
    r300_emit_reg(d, kRegDpCntl, dir);
    r300_emit_reg(d, kRegSrcYX, (sy_e << 16) | (sx_e & 0xFFFFu));
    r300_emit_reg(d, kRegDstYX, (dy_e << 16) | (dx_e & 0xFFFFu));
    r300_emit_reg(d, kRegDstHeightWidth, (h << 16) | (w & 0xFFFFu));
    d->cp_2d_dirty = true;
    if (!d->cp_enabled) r300_hw_wait_idle(self);
    return true;
}

bool r300_hw_blit_mono1bpp(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           uint32_t fg_rgb, uint32_t bg_rgb,
                           const uint8_t* bits, size_t bits_len) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (!bits || w == 0u || h == 0u || (w & 7u) != 0u || pitch_px == 0u || pitch_px > 4096u || ((pitch_px * 4u) & 63u) != 0u) return false;
    if (x > pitch_px || w > pitch_px - x) return false;
    const uint64_t hw_pitch = r300_hw_pitch_bytes(pitch_px, 4u);
    if (static_cast<uint64_t>(dst_vram_off) + (static_cast<uint64_t>(y) + h) * hw_pitch > d->base.vram_bytes) {
        return false;
    }
    const size_t need_bytes = (w / 8u) * h;
    if (bits_len < need_bytes) return false;

    r300_sync_3d_to_2d(d);
    if (d->cp_enabled && d->cp_pending > 0u) {
        (void)r300_cp_flush(d);
    }

    r300_wait_fifo(d, 11u);
    w32(d, kRegDpGuiMasterCntl,
        kGmcDstPitchOffCntl | kGmcBrushNone | kGmcDst32Bpp |
        kGmcSrcDatatypeMonoFgBg | kGmcRop3SrcCopy | kGmcDpSrcSourceHost |
        kGmcClrCmpCntlDis | kGmcAuxClipDis);
    w32(d, kRegDpDatatype, r32(d, kRegDpDatatype) | kDpBytePixOrder);
    w32(d, kRegDstPitchOffset, r300_pitch_offset_bpp(d->mc_fb_base, dst_vram_off, pitch_px, 4u));
    w32(d, kRegDpSrcFrgdClr, fg_rgb & 0x00FFFFFFu);
    w32(d, kRegDpSrcBkgdClr, bg_rgb & 0x00FFFFFFu);
    w32(d, kRegDpWriteMask, 0xFFFFFFFFu);
    w32(d, kRegDpCntl, 3u);
    w32(d, kRegDstYX, (y << 16) | (x & 0xFFFFu));
    w32(d, kRegDstHeightWidth, (h << 16) | (w & 0xFFFFu));

    const size_t total_words = (need_bytes + 3u) / 4u;
    const size_t full_words = need_bytes / 4u;
    const size_t rem_bytes = need_bytes & 3u;
    uint32_t fifo = 0u;
    for (size_t i = 0; i < total_words; ++i) {
        if (fifo == 0u) {
            for (uint32_t spin = 0; spin < 200000u; ++spin) {
                fifo = r32(d, kRegRbbmStatus) & kRbbmFifoMask;
                if (fifo > 0u) break;
            }
        }
        uint32_t word = 0u;
        if (i < full_words) {
            word = abi::rd_le32(bits + i * 4u);
        } else if (rem_bytes > 0u) {
            uint8_t tail[4]{};
            for (size_t k = 0; k < rem_bytes; ++k) tail[k] = bits[full_words * 4u + k];
            word = abi::rd_le32(tail);
        }
        const uintptr_t reg = (i + 1u == total_words) ? kRegHostDataLast : kRegHostData0;
        w32(d, reg, word);
        if (fifo > 0u) --fifo;
    }

    r300_wait_idle_mmio(d);
    return true;
}

bool r300_hw_clear_z16(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                       uint32_t w, uint32_t h, uint16_t z16) {
    if (w == 0u || h == 0u) return true;
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (pitch_px == 0u || pitch_px > 4096u || ((pitch_px * 2u) & 63u) != 0u || w > pitch_px || h > 4095u) return false;
    const uint64_t hw_pitch = r300_hw_pitch_bytes(pitch_px, 2u);
    if (static_cast<uint64_t>(z_vram_off) + static_cast<uint64_t>(h) * hw_pitch > d->base.vram_bytes) {
        return false;
    }
    r300_sync_3d_to_2d(d);
    r300_emit_reg(d, kRegDpGuiMasterCntl,
        kGmcDstPitchOffCntl | kGmcDst16Bpp | kGmcBrushSolidColor |
        kGmcRop3PatCopy | kGmcClrCmpCntlDis | kGmcAuxClipDis);
    r300_emit_reg(d, kRegDstPitchOffset, r300_pitch_offset_bpp(d->mc_fb_base, z_vram_off, pitch_px, 2u));
    r300_emit_reg(d, kRegDpWriteMask, 0xFFFFFFFFu);
    r300_emit_reg(d, kRegDpBrushFrgdClr, static_cast<uint32_t>(z16));
    r300_emit_reg(d, kRegDpCntl, 3u);
    r300_emit_reg(d, kRegDstYX, 0u);
    r300_emit_reg(d, kRegDstHeightWidth, (h << 16) | (w & 0xFFFFu));
    d->cp_2d_dirty = true;
    if (!d->cp_enabled) r300_hw_wait_idle(self);
    return true;
}

bool r300_hw_clear_z24s8(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                         uint32_t w, uint32_t h, uint32_t z24_s8, uint32_t clear_mask) {
    if (w == 0u || h == 0u) return true;
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (pitch_px == 0u || pitch_px > 4096u || ((pitch_px * 4u) & 63u) != 0u || w > pitch_px || h > 4095u) return false;
    const uint64_t hw_pitch = r300_hw_pitch_bytes(pitch_px, 4u);
    if (static_cast<uint64_t>(z_vram_off) + static_cast<uint64_t>(h) * hw_pitch > d->base.vram_bytes) {
        return false;
    }
    const uint32_t wmask = ((clear_mask & 1u) ? 0x00FFFFFFu : 0u) |
                           ((clear_mask & 2u) ? 0xFF000000u : 0u);
    if (wmask == 0u) return true;
    r300_sync_3d_to_2d(d);
    r300_emit_reg(d, kRegDpGuiMasterCntl,
        kGmcDstPitchOffCntl | kGmcDst32Bpp | kGmcBrushSolidColor |
        kGmcRop3PatCopy | kGmcClrCmpCntlDis | kGmcAuxClipDis);
    r300_emit_reg(d, kRegDstPitchOffset, r300_pitch_offset_bpp(d->mc_fb_base, z_vram_off, pitch_px, 4u));
    r300_emit_reg(d, kRegDpWriteMask, wmask);
    r300_emit_reg(d, kRegDpBrushFrgdClr, z24_s8);
    r300_emit_reg(d, kRegDpCntl, 3u);
    r300_emit_reg(d, kRegDstYX, 0u);
    r300_emit_reg(d, kRegDstHeightWidth, (h << 16) | (w & 0xFFFFu));
    r300_emit_reg(d, kRegDpWriteMask, 0xFFFFFFFFu);
    d->cp_2d_dirty = true;
    if (!d->cp_enabled) r300_hw_wait_idle(self);
    return true;
}

// --- 3D State Setters ---
void r300_hw_set_3d_state(FbDev* self, uint32_t state_flags,
                          uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    d->state_flags = state_flags;
    d->sc_x = sx; d->sc_y = sy; d->sc_w = sw; d->sc_h = sh;
}

void r300_hw_set_alpha_func(FbDev* self, uint32_t func, uint8_t ref8) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    d->alpha_func = func & 7u;
    d->alpha_ref  = ref8;
}

void r300_hw_set_fog(FbDev* self, bool enabled, uint32_t rgb) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    d->fog_enabled = enabled;
    d->fog_rgb     = rgb & 0x00FFFFFFu;
}

void r300_hw_set_stencil(FbDev* self, uint32_t func, uint8_t ref, uint8_t mask, uint8_t writemask,
                         uint32_t sfail, uint32_t zfail, uint32_t zpass) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    d->stencil_func      = func & 7u;
    d->stencil_ref       = ref;
    d->stencil_mask      = mask;
    d->stencil_writemask = writemask;
    d->stencil_sfail     = sfail & 7u;
    d->stencil_zfail     = zfail & 7u;
    d->stencil_zpass     = zpass & 7u;
}

void r300_hw_set_z_format(FbDev* self, bool z24s8) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    d->z_is_24s8 = z24s8;
}

void r300_hw_set_tex_meta(FbDev* self, uint32_t unit, uint8_t fmt,
                          uint8_t mip_levels, const uint32_t mip_off[4]) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (unit >= 2u) return;
    d->tex_meta[unit].fmt = fmt;
    d->tex_meta[unit].mip_levels = (mip_levels > 0u) ? mip_levels : 1u;
    if (mip_off) {
        for (uint32_t i = 0; i < 4u; ++i) d->tex_meta[unit].mip_off[i] = mip_off[i];
    }
}

bool r300_hw_upload_tex(FbDev* self, uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                        uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                        const uint32_t* pixels) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (!upload_tex_linear(d->base.pixels, d->base.vram_bytes, tex_vram_off, tex_w, tex_h,
                           x, y, w, h, pixels)) {
        return false;
    }
    r300_emit_reg(d, kRegTxInvalTags, 0u);
    return true;
}

// --- R300 / R400 US Fragment Shader Encoder ---
// Register convention:
//   R0 = diffuse color (IN[0]), R1 = specular/fog (IN[3]), R2 = UV0 (IN[1]), R3 = UV1 (IN[2])
//   R4..R11 = TEMP[0..7], R0 = final pixel output (OUT[0] writes to R0 with OMASK)
namespace r300_us {
constexpr uint32_t kRgbOpMad  = 0u << 23;
constexpr uint32_t kRgbOpDp3  = 1u << 23;
constexpr uint32_t kRgbOpDp4  = 2u << 23;
constexpr uint32_t kRgbOpMin  = 4u << 23;
constexpr uint32_t kRgbOpMax  = 5u << 23;
constexpr uint32_t kRgbOmod2x = 1u << 27;
constexpr uint32_t kRgbClamp  = 1u << 30;

constexpr uint32_t kAlpOpMad  = 0u << 25;
constexpr uint32_t kAlpOpDp   = 1u << 25;
constexpr uint32_t kAlpOpMin  = 2u << 25;
constexpr uint32_t kAlpOpMax  = 3u << 25;
constexpr uint32_t kAlpOpRcp  = 8u << 25;
constexpr uint32_t kAlpOpRsq  = 10u << 25;
constexpr uint32_t kAlpClamp  = 1u << 30;

// Swizzle codes for R300 RGB/Alpha sources
constexpr uint32_t kRgbSwizXyz  = 0u;  // RGB
constexpr uint32_t kRgbSwizXxx  = 4u;  // RRR
constexpr uint32_t kRgbSwizYyy  = 5u;  // GGG
constexpr uint32_t kRgbSwizZzz  = 6u;  // BBB
constexpr uint32_t kRgbSwizWww  = 7u;  // AAA
constexpr uint32_t kRgbSrcZero  = 20u; // 0.0
constexpr uint32_t kRgbSrcOne   = 22u; // 1.0
constexpr uint32_t kRgbNegBit   = 1u << 5;

constexpr uint32_t kAlpSrcA     = 3u;
constexpr uint32_t kAlpSrcZero  = 6u;
constexpr uint32_t kAlpSrcOne   = 8u;
constexpr uint32_t kAlpNegBit   = 1u << 5;

inline uint32_t encode_tex(uint32_t src_reg, uint32_t dst_reg, uint32_t tex_unit, bool kill = false) {
    const uint32_t op = kill ? 1u : 2u; // 1=TEXKILL, 2=TEXLD
    return (src_reg & 0x1Fu) | ((dst_reg & 0x1Fu) << 6) |
           ((tex_unit & 0xFu) << 11) | ((op & 0x7u) << 15);
}

inline uint32_t encode_rgb_inst(uint32_t op, uint32_t sw0, uint32_t sw1, uint32_t sw2,
                                uint32_t omod = 0u, bool clamp = true) {
    return op | ((sw0 & 0x3Fu) << 0) | ((sw1 & 0x3Fu) << 6) | ((sw2 & 0x3Fu) << 12) |
           omod | (clamp ? kRgbClamp : 0u);
}

inline uint32_t encode_rgb_addr(uint32_t s0, uint32_t s1, uint32_t s2,
                                uint32_t dst, uint32_t wmask = 7u, uint32_t omask = 0u) {
    return (s0 & 0x3Fu) | ((s1 & 0x3Fu) << 6) | ((s2 & 0x3Fu) << 12) |
           ((dst & 0x1Fu) << 18) | ((wmask & 7u) << 23) | ((omask & 7u) << 26);
}

inline uint32_t encode_alp_inst(uint32_t op, uint32_t sw0, uint32_t sw1, uint32_t sw2,
                                bool clamp = true) {
    return op | ((sw0 & 0x3Fu) << 0) | ((sw1 & 0x3Fu) << 6) | ((sw2 & 0x3Fu) << 12) |
           (clamp ? kAlpClamp : 0u);
}

inline uint32_t encode_alp_addr(uint32_t s0, uint32_t s1, uint32_t s2,
                                uint32_t dst, bool wmask = true, bool omask = false) {
    return (s0 & 0x3Fu) | ((s1 & 0x3Fu) << 6) | ((s2 & 0x3Fu) << 12) |
           ((dst & 0x1Fu) << 18) | (wmask ? (1u << 23) : 0u) | (omask ? (1u << 24) : 0u);
}

inline void add_alu(R300UsProgram& p,
                    uint32_t rgb_inst, uint32_t rgb_addr,
                    uint32_t alp_inst, uint32_t alp_addr, uint32_t dst_reg) {
    if (p.alu_count >= 32u) return;
    const uint32_t idx = p.alu_count++;
    p.alu_rgb_inst[idx]   = rgb_inst;
    p.alu_rgb_addr[idx]   = rgb_addr;
    p.alu_alpha_inst[idx] = alp_inst;
    p.alu_alpha_addr[idx] = alp_addr;
    if (dst_reg > p.max_temp) p.max_temp = dst_reg;
}

void build_fixed_func(R300UsProgram& p, uint32_t tex_count, uint32_t state_flags, uint32_t tex1_flags) {
    p = R300UsProgram{};
    const bool color_sum = (state_flags & abi::k3dStateColorSum) != 0u;
    const bool mod2x0    = (state_flags & abi::k3dStateTexMod2x) != 0u;
    const bool add0      = (state_flags & abi::k3dStateTexAdd) != 0u;

    if (tex_count >= 1u) {
        p.tex_inst[p.tex_count++] = encode_tex(2u, 4u, 0u); // T0 -> R4
        p.max_temp = 4u;
    }
    if (tex_count >= 2u) {
        p.tex_inst[p.tex_count++] = encode_tex(3u, 5u, 1u); // T1 -> R5
        p.max_temp = 5u;
    }

    if (tex_count == 0u) {
        if (color_sum) {
            // R0 = R0 + R1 (RGB), R0.a = R0.a
            add_alu(p,
                encode_rgb_inst(kRgbOpMad, kRgbSwizXyz, kRgbSrcOne, kRgbSwizXyz),
                encode_rgb_addr(0u, 0u, 1u, 0u, 7u, 7u),
                encode_alp_inst(kAlpOpMad, kAlpSrcA, kAlpSrcOne, kAlpSrcZero),
                encode_alp_addr(0u, 0u, 0u, 0u, true, true), 0u);
        } else {
            // R0 = R0 * 1 + 0
            add_alu(p,
                encode_rgb_inst(kRgbOpMad, kRgbSwizXyz, kRgbSrcOne, kRgbSrcZero),
                encode_rgb_addr(0u, 0u, 0u, 0u, 7u, 7u),
                encode_alp_inst(kAlpOpMad, kAlpSrcA, kAlpSrcOne, kAlpSrcZero),
                encode_alp_addr(0u, 0u, 0u, 0u, true, true), 0u);
        }
        return;
    }

    // Stage 0: combine R4 (T0) with R0 (diffuse) -> R4
    const bool final0 = (tex_count == 1u && !color_sum);
    const uint32_t om0 = final0 ? 7u : 0u;
    if (add0) {
        add_alu(p,
            encode_rgb_inst(kRgbOpMad, kRgbSwizXyz, kRgbSrcOne, kRgbSwizXyz),
            encode_rgb_addr(4u, 0u, 0u, 4u, 7u, om0),
            encode_alp_inst(kAlpOpMad, kAlpSrcA, kAlpSrcA, kAlpSrcZero),
            encode_alp_addr(4u, 0u, 0u, 4u, true, final0), 4u);
    } else {
        add_alu(p,
            encode_rgb_inst(kRgbOpMad, kRgbSwizXyz, kRgbSwizXyz, kRgbSrcZero,
                            mod2x0 ? kRgbOmod2x : 0u),
            encode_rgb_addr(4u, 0u, 0u, 4u, 7u, om0),
            encode_alp_inst(kAlpOpMad, kAlpSrcA, kAlpSrcA, kAlpSrcZero),
            encode_alp_addr(4u, 0u, 0u, 4u, true, final0), 4u);
    }

    // Stage 1: combine R4 with R5 (T1) -> R4
    if (tex_count >= 2u) {
        const bool final1 = !color_sum;
        const uint32_t om1 = final1 ? 7u : 0u;
        if (tex1_flags & abi::kDualTex1Add) {
            add_alu(p,
                encode_rgb_inst(kRgbOpMad, kRgbSwizXyz, kRgbSrcOne, kRgbSwizXyz),
                encode_rgb_addr(4u, 0u, 5u, 4u, 7u, om1),
                encode_alp_inst(kAlpOpMad, kAlpSrcA, kAlpSrcA, kAlpSrcZero),
                encode_alp_addr(4u, 5u, 0u, 4u, true, final1), 4u);
        } else if (tex1_flags & abi::kDualTex1Decal) {
            // R6 = T1.rgb - R4.rgb; R4 = R6 * T1.a + R4.rgb
            add_alu(p,
                encode_rgb_inst(kRgbOpMad, kRgbSwizXyz, kRgbSrcOne, kRgbSwizXyz | kRgbNegBit, 0u, false),
                encode_rgb_addr(5u, 0u, 4u, 6u, 7u, 0u),
                encode_alp_inst(kAlpOpMad, kAlpSrcA, kAlpSrcOne, kAlpSrcZero),
                encode_alp_addr(4u, 0u, 0u, 6u, true, false), 6u);
            add_alu(p,
                encode_rgb_inst(kRgbOpMad, kRgbSwizXyz, kRgbSwizWww, kRgbSwizXyz),
                encode_rgb_addr(6u, 5u, 4u, 4u, 7u, om1),
                encode_alp_inst(kAlpOpMad, kAlpSrcA, kAlpSrcOne, kAlpSrcZero),
                encode_alp_addr(4u, 0u, 0u, 4u, true, final1), 4u);
        } else {
            const bool mod2x1 = (tex1_flags & abi::kDualTex1Mod2x) != 0u;
            add_alu(p,
                encode_rgb_inst(kRgbOpMad, kRgbSwizXyz, kRgbSwizXyz, kRgbSrcZero,
                                mod2x1 ? kRgbOmod2x : 0u),
                encode_rgb_addr(4u, 5u, 0u, 4u, 7u, om1),
                encode_alp_inst(kAlpOpMad, kAlpSrcA, kAlpSrcA, kAlpSrcZero),
                encode_alp_addr(4u, 5u, 0u, 4u, true, final1), 4u);
        }
    }

    if (color_sum) {
        add_alu(p,
            encode_rgb_inst(kRgbOpMad, kRgbSwizXyz, kRgbSrcOne, kRgbSwizXyz),
            encode_rgb_addr(4u, 0u, 1u, 4u, 7u, 7u),
            encode_alp_inst(kAlpOpMad, kAlpSrcA, kAlpSrcOne, kAlpSrcZero),
            encode_alp_addr(4u, 0u, 0u, 4u, true, true), 4u);
    }
}
} // namespace r300_us

// --- R500 Unified US Fragment Shader Encoder ---
namespace r500_us {
constexpr uint32_t kTypeAlu        = 0u;
constexpr uint32_t kTypeOut        = 1u;
constexpr uint32_t kTypeTex        = 3u;
constexpr uint32_t kInstTexSemWait = 1u << 31;

constexpr uint32_t kRgbOpMad       = 0u;
constexpr uint32_t kRgbOpDp3       = 1u;
constexpr uint32_t kRgbOpDp4       = 2u;
constexpr uint32_t kRgbOpMin       = 4u;
constexpr uint32_t kRgbOpMax       = 5u;

constexpr uint32_t kAlpOpMad       = 0u;
constexpr uint32_t kAlpOpDp        = 1u;
constexpr uint32_t kAlpOpMin       = 2u;
constexpr uint32_t kAlpOpMax       = 3u;
constexpr uint32_t kAlpOpRcp       = 8u;
constexpr uint32_t kAlpOpRsq       = 10u;

constexpr uint32_t kSwizR          = 0u;
constexpr uint32_t kSwizG          = 1u;
constexpr uint32_t kSwizB          = 2u;
constexpr uint32_t kSwizA          = 3u;
constexpr uint32_t kSwizZero       = 4u;
constexpr uint32_t kSwizOne        = 6u;

inline uint32_t swiz_rgb(uint32_t r, uint32_t g, uint32_t b, bool neg = false) {
    return ((r & 7u) << 0) | ((g & 7u) << 3) | ((b & 7u) << 6) | (neg ? (1u << 9) : 0u);
}

inline void add_tex(R500UsProgram& p, uint32_t src_reg, uint32_t dst_reg, uint32_t unit, bool kill = false) {
    if (p.count >= 48u) return;
    R500UsInst ins{};
    ins.w[0] = kTypeTex | (1u << 23); // TEX_SEM_ACQUIRE
    ins.w[1] = ((unit & 0xFu) << 16) | ((kill ? 1u : 2u) << 22); // TEXKILL=1, TEXLD=2
    ins.w[2] = (src_reg & 0x7Fu) | (0u << 8) | (1u << 10) | (2u << 12) | (3u << 14);
    ins.w[3] = (dst_reg & 0x7Fu) | (0u << 8) | (1u << 10) | (2u << 12) | (3u << 14);
    ins.w[4] = 0u;
    ins.w[5] = 0u;
    p.inst[p.count++] = ins;
    if (dst_reg > p.max_temp) p.max_temp = dst_reg;
}

inline void add_alu(R500UsProgram& p, bool is_out, bool tex_wait,
                    uint32_t rgb_op, uint32_t alp_op,
                    uint32_t s0, uint32_t s1, uint32_t s2,
                    uint32_t rgb_sw0, uint32_t rgb_sw1, uint32_t rgb_sw2,
                    uint32_t alp_sw0, uint32_t alp_sw1, uint32_t alp_sw2,
                    uint32_t dst_reg, uint32_t wmask, bool clamp, bool mod2x = false) {
    if (p.count >= 48u) return;
    R500UsInst ins{};
    const uint32_t rgb_wm = wmask & 7u;
    const uint32_t alp_wm = (wmask >> 3) & 1u;
    ins.w[0] = (is_out ? kTypeOut : kTypeAlu) |
               (rgb_wm << 9) | (alp_wm << 12) |
               (is_out ? ((rgb_wm << 13) | (alp_wm << 16)) : 0u) |
               (tex_wait ? kInstTexSemWait : 0u);
    ins.w[1] = (s0 & 0x7Fu) | ((s1 & 0x7Fu) << 8) | ((s2 & 0x7Fu) << 16);
    ins.w[2] = (s0 & 0x7Fu) | ((s1 & 0x7Fu) << 8) | ((s2 & 0x7Fu) << 16);
    ins.w[3] = (0u << 0) | ((rgb_sw0 & 0x3FFu) << 2) | ((rgb_sw1 & 0x3FFu) << 14) |
               ((dst_reg & 0x7Fu) << 24);
    ins.w[4] = (alp_op & 0xFu) | ((alp_sw0 & 0xFu) << 4) | ((alp_sw1 & 0xFu) << 9) |
               ((alp_sw2 & 0xFu) << 14) | (clamp ? (1u << 21) : 0u) |
               ((dst_reg & 0x7Fu) << 24);
    ins.w[5] = (rgb_op & 0xFu) | ((rgb_sw2 & 0x3FFu) << 4) |
               (mod2x ? (1u << 16) : 0u) | (clamp ? (1u << 21) : 0u);
    p.inst[p.count++] = ins;
    if (dst_reg > p.max_temp) p.max_temp = dst_reg;
}

void build_fixed_func(R500UsProgram& p, uint32_t tex_count, uint32_t state_flags, uint32_t tex1_flags) {
    p = R500UsProgram{};
    const bool color_sum = (state_flags & abi::k3dStateColorSum) != 0u;
    const bool mod2x0    = (state_flags & abi::k3dStateTexMod2x) != 0u;
    const bool add0      = (state_flags & abi::k3dStateTexAdd) != 0u;

    const uint32_t kRgb = swiz_rgb(kSwizR, kSwizG, kSwizB);
    const uint32_t kOne = swiz_rgb(kSwizOne, kSwizOne, kSwizOne);
    const uint32_t kZer = swiz_rgb(kSwizZero, kSwizZero, kSwizZero);
    const uint32_t kAaa = swiz_rgb(kSwizA, kSwizA, kSwizA);

    if (tex_count >= 1u) add_tex(p, 2u, 4u, 0u);
    if (tex_count >= 2u) add_tex(p, 3u, 5u, 1u);

    if (tex_count == 0u) {
        if (color_sum) {
            add_alu(p, true, false, kRgbOpMad, kAlpOpMad,
                    0u, 0u, 1u, kRgb, kOne, kRgb, kSwizA, kSwizOne, kSwizZero, 0u, 0xFu, true);
        } else {
            add_alu(p, true, false, kRgbOpMad, kAlpOpMad,
                    0u, 0u, 0u, kRgb, kOne, kZer, kSwizA, kSwizOne, kSwizZero, 0u, 0xFu, true);
        }
        return;
    }

    const bool final0 = (tex_count == 1u && !color_sum);
    if (add0) {
        add_alu(p, final0, true, kRgbOpMad, kAlpOpMad,
                4u, 0u, 0u, kRgb, kOne, kRgb, kSwizA, kSwizA, kSwizZero, 4u, 0xFu, true);
    } else {
        add_alu(p, final0, true, kRgbOpMad, kAlpOpMad,
                4u, 0u, 0u, kRgb, kRgb, kZer, kSwizA, kSwizA, kSwizZero, 4u, 0xFu, true, mod2x0);
    }

    if (tex_count >= 2u) {
        const bool final1 = !color_sum;
        if (tex1_flags & abi::kDualTex1Add) {
            add_alu(p, final1, false, kRgbOpMad, kAlpOpMad,
                    4u, 0u, 5u, kRgb, kOne, kRgb, kSwizA, kSwizA, kSwizZero, 4u, 0xFu, true);
        } else if (tex1_flags & abi::kDualTex1Decal) {
            const uint32_t kNegRgb = swiz_rgb(kSwizR, kSwizG, kSwizB, true);
            add_alu(p, false, false, kRgbOpMad, kAlpOpMad,
                    5u, 0u, 4u, kRgb, kOne, kNegRgb, kSwizA, kSwizOne, kSwizZero, 6u, 0xFu, false);
            add_alu(p, final1, false, kRgbOpMad, kAlpOpMad,
                    6u, 5u, 4u, kRgb, kAaa, kRgb, kSwizA, kSwizOne, kSwizZero, 4u, 0xFu, true);
        } else {
            const bool mod2x1 = (tex1_flags & abi::kDualTex1Mod2x) != 0u;
            add_alu(p, final1, false, kRgbOpMad, kAlpOpMad,
                    4u, 5u, 0u, kRgb, kRgb, kZer, kSwizA, kSwizA, kSwizZero, 4u, 0xFu, true, mod2x1);
        }
    }

    if (color_sum) {
        add_alu(p, true, false, kRgbOpMad, kAlpOpMad,
                4u, 0u, 1u, kRgb, kOne, kRgb, kSwizA, kSwizOne, kSwizZero, 4u, 0xFu, true);
    }
}
} // namespace r500_us

// --- TGSI Fragment Shader Compiler (R300 & R500) ---
uint32_t r300_map_tgsi_reg(const TgsiReg& reg) {
    switch (reg.file) {
        case TgsiRegFile::kOut:   return 12u;
        case TgsiRegFile::kTemp:  return 4u + (reg.idx & 7u);
        case TgsiRegFile::kIn:
            if (reg.idx == 0u) return 0u;      // Diffuse
            if (reg.idx == 1u) return 2u;      // UV0
            if (reg.idx == 2u) return 3u;      // UV1
            return 1u;                         // Specular
        case TgsiRegFile::kConst: return 32u + (reg.idx & 0x1Fu);
        case TgsiRegFile::kSamp:  return reg.idx & 0xFu;
        default:                  return 0u;
    }
}

uint32_t r300_rgb_swiz_from_tgsi(const TgsiReg& r) {
    uint32_t sw = r300_us::kRgbSwizXyz;
    if (r.swiz[0] == r.swiz[1] && r.swiz[1] == r.swiz[2]) {
        if (r.swiz[0] == 0u) sw = r300_us::kRgbSwizXxx;
        else if (r.swiz[0] == 1u) sw = r300_us::kRgbSwizYyy;
        else if (r.swiz[0] == 2u) sw = r300_us::kRgbSwizZzz;
        else sw = r300_us::kRgbSwizWww;
    }
    if (r.neg) sw |= r300_us::kRgbNegBit;
    return sw;
}

bool r300_compile_tgsi(bool is_r500, const char* tgsi, size_t len, R300ShaderSlot* slot) {
    slot->is_r500 = is_r500;
    slot->r300 = R300UsProgram{};
    slot->r500 = R500UsProgram{};

    size_t pos = 0;
    uint32_t emitted = 0u;
    bool need_tex_wait = false;

    while (pos < len) {
        size_t nl = pos;
        while (nl < len && tgsi[nl] != '\n') ++nl;
        TgsiInsn ins{};
        const bool ok = tgsi_parse_line(tgsi + pos, nl - pos, &ins);
        pos = (nl < len) ? (nl + 1u) : len;
        if (!ok) continue;

        if (ins.op == TgsiOp::kTex && ins.num_ops >= 3u) {
            const uint32_t dst = r300_map_tgsi_reg(ins.ops[0]);
            const uint32_t crd = r300_map_tgsi_reg(ins.ops[1]);
            const uint32_t smp = r300_map_tgsi_reg(ins.ops[2]);
            if (is_r500) {
                r500_us::add_tex(slot->r500, crd, dst, smp, false);
                need_tex_wait = true;
            } else if (slot->r300.tex_count < 16u) {
                slot->r300.tex_inst[slot->r300.tex_count++] = r300_us::encode_tex(crd, dst, smp, false);
                if (dst > slot->r300.max_temp) slot->r300.max_temp = dst;
            }
            ++emitted;
            continue;
        }

        if (ins.op == TgsiOp::kKil && ins.num_ops >= 1u) {
            const uint32_t s0 = r300_map_tgsi_reg(ins.ops[0]);
            if (is_r500) {
                r500_us::add_tex(slot->r500, s0, 0u, 0u, true);
            } else if (slot->r300.tex_count < 16u) {
                slot->r300.tex_inst[slot->r300.tex_count++] = r300_us::encode_tex(s0, 0u, 0u, true);
            }
            ++emitted;
            continue;
        }

        if (ins.num_ops < 2u) continue;
        const uint32_t dst = r300_map_tgsi_reg(ins.ops[0]);
        const uint32_t s0  = r300_map_tgsi_reg(ins.ops[1]);
        const uint32_t s1  = (ins.num_ops >= 3u) ? r300_map_tgsi_reg(ins.ops[2]) : 0u;
        const uint32_t s2  = (ins.num_ops >= 4u) ? r300_map_tgsi_reg(ins.ops[3]) : 0u;
        const uint32_t wm  = ins.ops[0].mask;

        if (is_r500) {
            uint32_t rop = r500_us::kRgbOpMad, aop = r500_us::kAlpOpMad;
            uint32_t rsw0 = r500_us::swiz_rgb(ins.ops[1].swiz[0], ins.ops[1].swiz[1], ins.ops[1].swiz[2], ins.ops[1].neg);
            uint32_t rsw1 = r500_us::swiz_rgb(r500_us::kSwizOne, r500_us::kSwizOne, r500_us::kSwizOne);
            uint32_t rsw2 = r500_us::swiz_rgb(r500_us::kSwizZero, r500_us::kSwizZero, r500_us::kSwizZero);
            uint32_t asw0 = ins.ops[1].swiz[3] | (ins.ops[1].neg ? 8u : 0u);
            uint32_t asw1 = r500_us::kSwizOne;
            uint32_t asw2 = r500_us::kSwizZero;
            uint32_t rs1 = s1, rs2 = s2;

            switch (ins.op) {
                case TgsiOp::kMov: break;
                case TgsiOp::kAdd:
                    rs2 = s1;
                    rsw2 = r500_us::swiz_rgb(ins.ops[2].swiz[0], ins.ops[2].swiz[1], ins.ops[2].swiz[2], ins.ops[2].neg);
                    asw2 = ins.ops[2].swiz[3] | (ins.ops[2].neg ? 8u : 0u);
                    break;
                case TgsiOp::kSub:
                    rs2 = s1;
                    rsw2 = r500_us::swiz_rgb(ins.ops[2].swiz[0], ins.ops[2].swiz[1], ins.ops[2].swiz[2], !ins.ops[2].neg);
                    asw2 = ins.ops[2].swiz[3] | (!ins.ops[2].neg ? 8u : 0u);
                    break;
                case TgsiOp::kMul:
                    rsw1 = r500_us::swiz_rgb(ins.ops[2].swiz[0], ins.ops[2].swiz[1], ins.ops[2].swiz[2], ins.ops[2].neg);
                    asw1 = ins.ops[2].swiz[3] | (ins.ops[2].neg ? 8u : 0u);
                    break;
                case TgsiOp::kMad:
                    rsw1 = r500_us::swiz_rgb(ins.ops[2].swiz[0], ins.ops[2].swiz[1], ins.ops[2].swiz[2], ins.ops[2].neg);
                    rsw2 = r500_us::swiz_rgb(ins.ops[3].swiz[0], ins.ops[3].swiz[1], ins.ops[3].swiz[2], ins.ops[3].neg);
                    asw1 = ins.ops[2].swiz[3] | (ins.ops[2].neg ? 8u : 0u);
                    asw2 = ins.ops[3].swiz[3] | (ins.ops[3].neg ? 8u : 0u);
                    break;
                case TgsiOp::kDp3:
                    rop = r500_us::kRgbOpDp3; aop = r500_us::kAlpOpDp;
                    rsw1 = r500_us::swiz_rgb(ins.ops[2].swiz[0], ins.ops[2].swiz[1], ins.ops[2].swiz[2], ins.ops[2].neg);
                    asw1 = ins.ops[2].swiz[3];
                    break;
                case TgsiOp::kDp4:
                    rop = r500_us::kRgbOpDp4; aop = r500_us::kAlpOpDp;
                    rsw1 = r500_us::swiz_rgb(ins.ops[2].swiz[0], ins.ops[2].swiz[1], ins.ops[2].swiz[2], ins.ops[2].neg);
                    asw1 = ins.ops[2].swiz[3];
                    break;
                case TgsiOp::kMax:
                    rop = r500_us::kRgbOpMax; aop = r500_us::kAlpOpMax;
                    rsw1 = r500_us::swiz_rgb(ins.ops[2].swiz[0], ins.ops[2].swiz[1], ins.ops[2].swiz[2], ins.ops[2].neg);
                    asw1 = ins.ops[2].swiz[3];
                    break;
                case TgsiOp::kMin:
                    rop = r500_us::kRgbOpMin; aop = r500_us::kAlpOpMin;
                    rsw1 = r500_us::swiz_rgb(ins.ops[2].swiz[0], ins.ops[2].swiz[1], ins.ops[2].swiz[2], ins.ops[2].neg);
                    asw1 = ins.ops[2].swiz[3];
                    break;
                case TgsiOp::kRcp: aop = r500_us::kAlpOpRcp; break;
                case TgsiOp::kRsq: aop = r500_us::kAlpOpRsq; break;
                default: continue;
            }
            r500_us::add_alu(slot->r500, false, need_tex_wait, rop, aop,
                             s0, rs1, rs2, rsw0, rsw1, rsw2, asw0, asw1, asw2,
                             dst, wm, ins.sat);
            need_tex_wait = false;
            ++emitted;
        } else {
            uint32_t rop = r300_us::kRgbOpMad, aop = r300_us::kAlpOpMad;
            uint32_t rsw0 = r300_rgb_swiz_from_tgsi(ins.ops[1]);
            uint32_t rsw1 = r300_us::kRgbSrcOne;
            uint32_t rsw2 = r300_us::kRgbSrcZero;
            uint32_t asw0 = ins.ops[1].swiz[3] | (ins.ops[1].neg ? r300_us::kAlpNegBit : 0u);
            uint32_t asw1 = r300_us::kAlpSrcOne;
            uint32_t asw2 = r300_us::kAlpSrcZero;
            uint32_t rs1 = s1, rs2 = s2;

            switch (ins.op) {
                case TgsiOp::kMov: break;
                case TgsiOp::kAdd:
                    rs2 = s1;
                    rsw2 = r300_rgb_swiz_from_tgsi(ins.ops[2]);
                    asw2 = ins.ops[2].swiz[3] | (ins.ops[2].neg ? r300_us::kAlpNegBit : 0u);
                    break;
                case TgsiOp::kSub:
                    rs2 = s1;
                    rsw2 = r300_rgb_swiz_from_tgsi(ins.ops[2]) ^ r300_us::kRgbNegBit;
                    asw2 = ins.ops[2].swiz[3] | (!ins.ops[2].neg ? r300_us::kAlpNegBit : 0u);
                    break;
                case TgsiOp::kMul:
                    rsw1 = r300_rgb_swiz_from_tgsi(ins.ops[2]);
                    asw1 = ins.ops[2].swiz[3] | (ins.ops[2].neg ? r300_us::kAlpNegBit : 0u);
                    break;
                case TgsiOp::kMad:
                    rsw1 = r300_rgb_swiz_from_tgsi(ins.ops[2]);
                    rsw2 = r300_rgb_swiz_from_tgsi(ins.ops[3]);
                    asw1 = ins.ops[2].swiz[3] | (ins.ops[2].neg ? r300_us::kAlpNegBit : 0u);
                    asw2 = ins.ops[3].swiz[3] | (ins.ops[3].neg ? r300_us::kAlpNegBit : 0u);
                    break;
                case TgsiOp::kDp3:
                    rop = r300_us::kRgbOpDp3; aop = r300_us::kAlpOpDp;
                    rsw1 = r300_rgb_swiz_from_tgsi(ins.ops[2]);
                    asw1 = ins.ops[2].swiz[3];
                    break;
                case TgsiOp::kDp4:
                    rop = r300_us::kRgbOpDp4; aop = r300_us::kAlpOpDp;
                    rsw1 = r300_rgb_swiz_from_tgsi(ins.ops[2]);
                    asw1 = ins.ops[2].swiz[3];
                    break;
                case TgsiOp::kMax:
                    rop = r300_us::kRgbOpMax; aop = r300_us::kAlpOpMax;
                    rsw1 = r300_rgb_swiz_from_tgsi(ins.ops[2]);
                    asw1 = ins.ops[2].swiz[3];
                    break;
                case TgsiOp::kMin:
                    rop = r300_us::kRgbOpMin; aop = r300_us::kAlpOpMin;
                    rsw1 = r300_rgb_swiz_from_tgsi(ins.ops[2]);
                    asw1 = ins.ops[2].swiz[3];
                    break;
                case TgsiOp::kRcp: aop = r300_us::kAlpOpRcp; break;
                case TgsiOp::kRsq: aop = r300_us::kAlpOpRsq; break;
                default: continue;
            }
            r300_us::add_alu(slot->r300,
                r300_us::encode_rgb_inst(rop, rsw0, rsw1, rsw2, 0u, ins.sat),
                r300_us::encode_rgb_addr(s0, rs1, rs2, dst, wm & 7u, 0u),
                r300_us::encode_alp_inst(aop, asw0, asw1, asw2, ins.sat),
                r300_us::encode_alp_addr(s0, rs1, rs2, dst, (wm & 8u) != 0u, false),
                dst);
            ++emitted;
        }
    }

    if (emitted == 0u) return false;

    // Final export from OUT[0] (R12)
    if (is_r500) {
        const uint32_t kRgb = r500_us::swiz_rgb(r500_us::kSwizR, r500_us::kSwizG, r500_us::kSwizB);
        const uint32_t kOne = r500_us::swiz_rgb(r500_us::kSwizOne, r500_us::kSwizOne, r500_us::kSwizOne);
        const uint32_t kZer = r500_us::swiz_rgb(r500_us::kSwizZero, r500_us::kSwizZero, r500_us::kSwizZero);
        r500_us::add_alu(slot->r500, true, need_tex_wait, r500_us::kRgbOpMad, r500_us::kAlpOpMad,
                         12u, 0u, 0u, kRgb, kOne, kZer, r500_us::kSwizA, r500_us::kSwizOne, r500_us::kSwizZero,
                         0u, 0xFu, true);
    } else {
        r300_us::add_alu(slot->r300,
            r300_us::encode_rgb_inst(r300_us::kRgbOpMad, r300_us::kRgbSwizXyz, r300_us::kRgbSrcOne, r300_us::kRgbSrcZero),
            r300_us::encode_rgb_addr(12u, 0u, 0u, 0u, 7u, 7u),
            r300_us::encode_alp_inst(r300_us::kAlpOpMad, r300_us::kAlpSrcA, r300_us::kAlpSrcOne, r300_us::kAlpSrcZero),
            r300_us::encode_alp_addr(12u, 0u, 0u, 0u, true, true), 0u);
    }
    return true;
}

bool r300_hw_create_shader(FbDev* self, uint32_t shader_id, uint32_t stage,
                           const char* tgsi, size_t len) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (stage != 1u || shader_id == 0u || !tgsi || len == 0u) return false;

    size_t idx = kMaxCustomShaders;
    for (size_t i = 0; i < kMaxCustomShaders; ++i) {
        if (d->shaders[i].valid && d->shaders[i].id == shader_id) { idx = i; break; }
        if (!d->shaders[i].valid && idx == kMaxCustomShaders) idx = i;
    }
    if (idx >= kMaxCustomShaders) idx = 0u;

    R300ShaderSlot tmp{};
    if (!r300_compile_tgsi(d->is_r500, tgsi, len, &tmp)) return false;
    tmp.id = shader_id;
    tmp.valid = true;
    d->shaders[idx] = tmp;
    if (d->bound_fs_id == shader_id) d->last_shader_key = 0xFFFFFFFFu;
    return true;
}

bool r300_hw_bind_shader(FbDev* self, uint32_t stage, uint32_t shader_id) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (stage != 1u) return false;
    d->bound_fs_id = shader_id;
    d->last_shader_key = 0xFFFFFFFFu;
    return true;
}

// --- Emit Compiled US Fragment Shader to Hardware ---
void r300_emit_r300_us(R300Dev* d, const R300UsProgram& p) {
    const uint32_t alu_n = (p.alu_count > 0u) ? p.alu_count : 1u;
    const uint32_t tex_n = p.tex_count;
    const uint32_t nlevel = (tex_n > 0u) ? 1u : 0u;

    r300_emit_reg(d, kRegUsConfig, (nlevel & 3u) | (1u << 1)); // NLEVEL | ZERO_TIMES_ANYTHING_EQUALS_ZERO
    r300_emit_reg(d, kRegUsPixsize, p.max_temp & 0x1Fu);
    r300_emit_reg(d, kRegR300UsCodeOffset,
        (0u << 0) | (((alu_n - 1u) & 0x3Fu) << 6) |
        (0u << 12) | (((tex_n > 0u ? tex_n - 1u : 0u) & 0x1Fu) << 18));

    // Node 0..3 code addresses
    const uint32_t node_final = (0u << 0) | (((alu_n - 1u) & 0x3Fu) << 6) |
                                (0u << 12) | (((tex_n > 0u ? tex_n - 1u : 0u) & 0x1Fu) << 17) |
                                (1u << 22); // RGBA_OUT
    r300_emit_reg(d, kRegR300UsCodeAddr0, 0u);
    r300_emit_reg(d, kRegR300UsCodeAddr0 + 4u, 0u);
    r300_emit_reg(d, kRegR300UsCodeAddr0 + 8u, 0u);
    r300_emit_reg(d, kRegR300UsCodeAddr0 + 12u, node_final);

    if (tex_n > 0u) {
        r300_emit_reg_seq(d, kRegR300UsTexInst0, p.tex_inst, tex_n);
    }
    r300_emit_reg_seq(d, kRegR300UsAluRgbInst0, p.alu_rgb_inst, alu_n);
    r300_emit_reg_seq(d, kRegR300UsAluRgbAddr0, p.alu_rgb_addr, alu_n);
    r300_emit_reg_seq(d, kRegR300UsAluAlphaInst0, p.alu_alpha_inst, alu_n);
    r300_emit_reg_seq(d, kRegR300UsAluAlphaAddr0, p.alu_alpha_addr, alu_n);
    (void)kRegR300UsAluConstR0;
}

void r300_emit_r500_us(R300Dev* d, const R500UsProgram& p) {
    const uint32_t cnt = (p.count > 0u) ? p.count : 1u;
    r300_emit_reg(d, kRegUsConfig, 1u << 1); // ZERO_TIMES_ANYTHING_EQUALS_ZERO
    r300_emit_reg(d, kRegUsPixsize, p.max_temp & 0x7Fu);
    r300_emit_reg(d, kRegR500UsCodeAddr, (0u << 0) | (((cnt - 1u) & 0x1FFu) << 16));
    r300_emit_reg(d, kRegR500UsCodeStart, 0u);
    r300_emit_reg(d, kRegR500UsCodeRange, (0u << 0) | (((cnt - 1u) & 0x1FFu) << 16));
    r300_emit_reg(d, kRegR500UsCodeOffset, 0u);
    // ARGB8888 output format: C4_8 (0), B->C0, G->C1, R->C2, A->C3
    r300_emit_reg(d, kRegR500UsOutFmt0, (2u << 8) | (1u << 11) | (0u << 14) | (3u << 17));

    // Upload instructions via GA_US_VECTOR_INDEX / GA_US_VECTOR_DATA
    r300_emit_reg(d, kRegGaUsVectorIndex, 0u); // TYPE_INSTR (0) | INDEX 0
    for (uint32_t i = 0; i < cnt; ++i) {
        for (uint32_t w = 0; w < 6u; ++w) {
            r300_emit_reg(d, kRegGaUsVectorData, p.inst[i].w[w]);
        }
    }
}

// --- 3D Pipeline Helpers & State Emission ---
inline uint32_t r300_map_cmp(uint32_t abi_func) {
    // ABI: 0=NEVER, 1=LESS, 2=EQUAL, 3=LEQUAL, 4=GREATER, 5=NOTEQUAL, 6=GEQUAL, 7=ALWAYS
    // R300/R500: 0=NEVER, 1=LESS, 2=LEQUAL, 3=EQUAL, 4=GEQUAL, 5=GREATER, 6=NEQUAL, 7=ALWAYS
    static constexpr uint32_t kMap[8] = {0u, 1u, 3u, 2u, 5u, 6u, 4u, 7u};
    return kMap[abi_func & 7u];
}

inline uint32_t r300_depth_func(uint32_t sf) {
    if (sf & abi::k3dStateDepthAlways) return 7u;
    if (sf & abi::k3dStateDepthGeq)    return 4u;
    if (sf & abi::k3dStateDepthGt)     return 5u;
    if (sf & abi::k3dStateDepthEq)     return 3u;
    if (sf & abi::k3dStateDepthNeq)    return 6u;
    if (sf & abi::k3dStateDepthLeq)    return 2u;
    return 1u; // LESS
}

void r300_emit_static_3d(R300Dev* d) {
    if (d->static_inited) return;
    r300_emit_reg(d, kRegGbTileConfig, 0u); // Linear surfaces
    r300_emit_reg(d, kRegVapCntlStatus, kVapTclBypass);
    r300_emit_reg(d, kRegVapCntl, (10u << 0) | (5u << 4) | (5u << 8) | (12u << 18));
    r300_emit_reg(d, kRegVapClipCntl, 1u << 16); // CLIP_DISABLE
    // Screen-space XY, Z, 1/W directly from vertices (no viewport scale/offset)
    r300_emit_reg(d, kRegVapVteCntl, (1u << 8) | (1u << 9) | (1u << 10));
    r300_emit_reg(d, kRegVapVportXscale,  f2u(1.0f));
    r300_emit_reg(d, kRegVapVportXoffset, f2u(0.0f));
    r300_emit_reg(d, kRegVapVportYscale,  f2u(1.0f));
    r300_emit_reg(d, kRegVapVportYoffset, f2u(0.0f));
    r300_emit_reg(d, kRegVapVportZscale,  f2u(1.0f));
    r300_emit_reg(d, kRegVapVportZoffset, f2u(0.0f));

    r300_emit_reg(d, kRegGaRoundMode, 0u);
    r300_emit_reg(d, kRegSuVtxCntl, 1u << 0); // PIX_CENTER_OGL
    r300_emit_reg(d, kRegSuPolyOffsetEn, 0u);
    r300_emit_reg(d, kRegSuCullMode, 0u);
    r300_emit_reg(d, kRegScClipRule, 0xAAAAu);
    r300_emit_reg(d, kRegScClip0A, 0u);
    r300_emit_reg(d, kRegScClip0B, (0x1FFFu << 13) | 0x1FFFu);

    r300_emit_reg(d, kRegRb3dCctl, 1u << 10); // INDEPENDENT_COLORFORMAT_ENABLE
    r300_emit_reg(d, kRegRb3dColorChanMask, 0x0Fu);
    r300_emit_reg(d, kRegRb3dRopCntl, 0u);
    d->static_inited = true;
}

void r300_emit_tex_unit(R300Dev* d, uint32_t unit, uint32_t tex_vram_off,
                        uint32_t tex_w, uint32_t tex_h,
                        bool linear, bool clamp_u, bool clamp_v,
                        bool mirror_u, bool mirror_v, bool mipmap) {
    const uint32_t u = unit & 1u;
    auto wrap_mode = [](bool clamp, bool mirror) -> uint32_t {
        if (clamp)  return 2u; // CLAMP_TO_EDGE
        if (mirror) return 1u; // MIRROR
        return 0u;             // REPEAT
    };
    const uint32_t filt = linear ? 2u : 1u; // 1=NEAREST, 2=LINEAR
    const uint32_t mipf = mipmap ? (linear ? 2u : 1u) : 0u;
    const uint32_t filter0 = (wrap_mode(clamp_u, mirror_u) << 0) |
                             (wrap_mode(clamp_v, mirror_v) << 3) |
                             (2u << 6) |
                             (filt << 9) | (filt << 11) | (mipf << 13) |
                             (u << 25);

    const uint32_t max_mip = (mipmap && d->tex_meta[u].mip_levels > 1u)
                                 ? static_cast<uint32_t>(d->tex_meta[u].mip_levels - 1u) : 0u;
    const uint32_t fmt0 = ((tex_w - 1u) & 0x7FFu) |
                          (((tex_h - 1u) & 0x7FFu) << 11) |
                          ((max_mip & 0xFu) << 26) |
                          (1u << 31); // TXPITCH_EN

    uint32_t hw_fmt = 0x0Cu; // A8R8G8B8
    switch (d->tex_meta[u].fmt) {
        case 1u: hw_fmt = 0x04u; break; // R5G6B5
        case 2u: hw_fmt = 0x05u; break; // A4R4G4B4
        case 3u: hw_fmt = 0x06u; break; // A1R5G5B5
        default: hw_fmt = 0x0Cu; break; // A8R8G8B8
    }
    const uint32_t swiz = (d->tex_meta[u].fmt == 0u)
                              ? ((2u << 12) | (1u << 15) | (0u << 18) | (3u << 21))
                              : ((0u << 12) | (1u << 15) | (2u << 18) | (3u << 21));
    const uint32_t fmt1 = (hw_fmt & 0x1Fu) | swiz;
    const uint32_t fmt2 = (tex_w - 1u) & 0x3FFFu;
    const uint32_t off  = (d->mc_fb_base + tex_vram_off) & ~0x1Fu;

    r300_set_cached(d, d->last_tx_filter0[u], kRegTxFilter0Base + u * 4u, filter0);
    r300_emit_reg(d, kRegTxFilter1Base + u * 4u, 0u);
    r300_set_cached(d, d->last_tx_format0[u], kRegTxFormat0Base + u * 4u, fmt0);
    r300_set_cached(d, d->last_tx_format1[u], kRegTxFormat1Base + u * 4u, fmt1);
    r300_set_cached(d, d->last_tx_format2[u], kRegTxFormat2Base + u * 4u, fmt2);
    r300_set_cached(d, d->last_tx_offset[u],  kRegTxOffsetBase  + u * 4u, off);
}

void r300_emit_rs_and_vap(R300Dev* d, uint32_t tex_count, bool has_color1) {
    const uint32_t vtx_key = (tex_count & 3u) | (has_color1 ? 4u : 0u);
    if (!d->state_dirty && d->last_vtx_key == vtx_key) return;
    d->last_vtx_key = vtx_key;

    // Vertex dwords: XYZW (4) + Color0 (1) + Color1 (1 if has_color1) + UV0 (2) + UV1 (2)
    const uint32_t vtx_dw = 5u + (has_color1 ? 1u : 0u) + tex_count * 2u;
    const uint32_t out_fmt0 = (1u << 0) | (1u << 1) | (has_color1 ? (1u << 2) : 0u) | (1u << 24);
    const uint32_t out_fmt1 = ((tex_count >= 1u) ? 2u : 0u) | ((tex_count >= 2u) ? (2u << 3) : 0u);

    r300_emit_reg(d, kRegVapVtxSize, vtx_dw);
    r300_emit_reg(d, kRegVapOutVtxFmt0, out_fmt0);
    r300_emit_reg(d, kRegVapOutVtxFmt1, out_fmt1);
    r300_emit_reg(d, kRegVapInputCntl0, (1u << 0) | (1u << 1) | (1u << 2) | (has_color1 ? (1u << 3) : 0u));
    r300_emit_reg(d, kRegVapInputCntl1, ((tex_count >= 1u) ? 1u : 0u) | ((tex_count >= 2u) ? 2u : 0u));
    r300_emit_reg(d, kRegVapInputRoute0_0, 0x03020100u);
    r300_emit_reg(d, kRegVapInputRoute1_0, 0x0000F688u);

    // RS Interpolator routing:
    // Color0 -> R0, Color1 -> R1 (if present), Tex0 -> R2, Tex1 -> R3
    const uint32_t it_cnt = tex_count * 2u;
    const uint32_t ic_cnt = has_color1 ? 2u : 1u;
    const uint32_t rs_inst_cnt = (tex_count > ic_cnt) ? tex_count : ic_cnt;

    r300_emit_reg(d, kRegRsCount, (it_cnt & 0x7Fu) | ((ic_cnt & 0xFu) << 7) | (1u << 18));
    r300_emit_reg(d, kRegRsInstCount, ((rs_inst_cnt - 1u) & 0xFu));

    const uintptr_t ip_base   = d->is_r500 ? kRegR500RsIp0   : kRegR300RsIp0;
    const uintptr_t inst_base = d->is_r500 ? kRegR500RsInst0 : kRegR300RsInst0;

    for (uint32_t i = 0; i < rs_inst_cnt; ++i) {
        const uint32_t tex_addr = 2u + i;
        const uint32_t col_addr = i;
        const bool do_tex = (i < tex_count);
        const bool do_col = (i < ic_cnt);
        // RS_IP: route texcoord pairs (S, T, 0, 1)
        const uint32_t ip = ((i * 2u) << 0) | ((i * 2u + 1u) << 6) | (63u << 12) | (63u << 18);
        const uint32_t inst = (i << 0) |
                              (do_tex ? ((1u << 4) | ((tex_addr & 0x1Fu) << 6)) : 0u) |
                              (do_col ? ((1u << 12) | ((col_addr & 0x1Fu) << 18) | (i << 14)) : 0u);
        r300_emit_reg(d, ip_base + i * 4u, ip);
        r300_emit_reg(d, inst_base + i * 4u, inst);
    }
}

void r300_emit_3d_state(R300Dev* d, uint32_t dst_vram_off, uint32_t pitch_px,
                        uint32_t z_vram_off, bool z_write,
                        uint32_t tex_count,
                        uint32_t tex0_off, uint32_t tex0_w, uint32_t tex0_h,
                        uint32_t tex1_off, uint32_t tex1_w, uint32_t tex1_h,
                        uint32_t tex1_flags, bool has_color1) {
    r300_sync_2d_to_3d(d);
    r300_emit_static_3d(d);

    const uint32_t sf = d->state_flags;
    const uint32_t fb_h = (d->base.height > 0u) ? d->base.height : 768u;

    // Color target
    const uint32_t col_off   = (d->mc_fb_base + dst_vram_off) & ~0x1Fu;
    const uint32_t col_pitch = (pitch_px & 0x3FFEu) | (6u << 21); // ARGB8888 linear
    r300_set_cached(d, d->last_dst_off,   kRegRb3dColorOffset0, col_off);
    r300_set_cached(d, d->last_dst_pitch, kRegRb3dColorPitch0,  col_pitch);

    // Depth & Stencil
    const bool has_z = (z_vram_off != 0xFFFFFFFFu && z_vram_off < d->base.vram_bytes);
    const bool z_en  = has_z && ((sf & abi::k3dStateDepthTest) != 0u);
    const bool z_wr  = has_z && (z_write || ((sf & abi::k3dStateDepthWrite) != 0u));
    const bool st_en = has_z && d->z_is_24s8 && ((sf & abi::k3dStateStencilTest) != 0u);

    if (has_z) {
        const uint32_t z_off = (d->mc_fb_base + z_vram_off) & ~0x1Fu;
        const uint32_t z_pitch = pitch_px & 0x3FFCu;
        const uint32_t z_fmt = d->z_is_24s8 ? 2u : 0u;
        r300_set_cached(d, d->last_z_off,   kRegZbDepthOffset, z_off);
        r300_set_cached(d, d->last_z_pitch, kRegZbDepthPitch,  z_pitch);
        r300_set_cached(d, d->last_z_fmt,   kRegZbFormat,      z_fmt);
    }

    const uint32_t zb_cntl = (st_en ? 1u : 0u) | (z_en ? 2u : 0u) | (z_wr ? 4u : 0u);
    const uint32_t zstencil = (r300_depth_func(sf) << 0) |
                              (r300_map_cmp(d->stencil_func) << 3) |
                              ((d->stencil_sfail & 7u) << 6) |
                              ((d->stencil_zpass & 7u) << 9) |
                              ((d->stencil_zfail & 7u) << 12);
    const uint32_t sref = static_cast<uint32_t>(d->stencil_ref) |
                          (static_cast<uint32_t>(d->stencil_mask) << 8) |
                          (static_cast<uint32_t>(d->stencil_writemask) << 16);

    r300_set_cached(d, d->last_zb_cntl,    kRegZbCntl,          zb_cntl);
    r300_set_cached(d, d->last_zstencil,   kRegZbZStencilCntl,  zstencil);
    r300_set_cached(d, d->last_stencilref, kRegZbStencilRefMask, sref);

    // Alpha Blending
    const bool blend_en = (sf & abi::k3dStateBlend) != 0u;
    uint32_t sb = kBlendSrcAlpha, db = kBlendOneMinusSrcAlpha;
    if (sf & abi::k3dStateBlendAdd)         { sb = kBlendOne; db = kBlendOne; }
    else if (sf & abi::k3dStateBlendMul2x)  { sb = kBlendDstColor; db = kBlendSrcColor; }
    else if (sf & abi::k3dStateBlendMul)    { sb = kBlendDstColor; db = kBlendZero; }
    else if (sf & abi::k3dStateBlendSrcCol) { sb = kBlendOneMinusDstColor; db = kBlendOneMinusSrcColor; }
    else if (sf & abi::k3dStateBlendDstA)   { sb = kBlendDstAlpha; db = kBlendOneMinusDstAlpha; }

    const uint32_t blend = (blend_en ? 1u : 0u) | (sb << 16) | (db << 24);
    const uint32_t ablend = (sb << 16) | (db << 24);
    r300_set_cached(d, d->last_blend,  kRegRb3dBlendCntl,  blend);
    r300_set_cached(d, d->last_ablend, kRegRb3dABlendCntl, ablend);

    // Scissor
    uint32_t x0 = 0u, y0 = 0u, x1 = (pitch_px > 0u) ? (pitch_px - 1u) : 0u, y1 = fb_h - 1u;
    if ((sf & abi::k3dStateScissor) != 0u && d->sc_w > 0u && d->sc_h > 0u) {
        x0 = d->sc_x;
        y0 = d->sc_y;
        x1 = d->sc_x + d->sc_w - 1u;
        y1 = d->sc_y + d->sc_h - 1u;
    }
    const uint32_t sc0 = (x0 & 0x1FFFu) | ((y0 & 0x1FFFu) << 13);
    const uint32_t sc1 = (x1 & 0x1FFFu) | ((y1 & 0x1FFFu) << 13);
    r300_set_cached(d, d->last_sc0, kRegScScissor0, sc0);
    r300_set_cached(d, d->last_sc1, kRegScScissor1, sc1);

    // Alpha Test & Linear Fog
    const bool atest = (sf & abi::k3dStateAlphaTest) != 0u;
    const uint32_t fg_alpha = static_cast<uint32_t>(d->alpha_ref) |
                              (r300_map_cmp(d->alpha_func) << 8) |
                              (atest ? (1u << 11) : 0u);
    r300_set_cached(d, d->last_alpha, kRegFgAlphaFunc, fg_alpha);

    const uint32_t fg_blend = d->fog_enabled ? 1u : 0u;
    r300_set_cached(d, d->last_fog_blend, kRegFgFogBlend, fg_blend);
    if (d->fog_enabled && (d->state_dirty || d->last_fog_rgb != d->fog_rgb)) {
        d->last_fog_rgb = d->fog_rgb;
        r300_emit_reg(d, kRegFgFogColorR, ((d->fog_rgb >> 16) & 0xFFu) << 2);
        r300_emit_reg(d, kRegFgFogColorG, ((d->fog_rgb >> 8)  & 0xFFu) << 2);
        r300_emit_reg(d, kRegFgFogColorB, (d->fog_rgb         & 0xFFu) << 2);
    }

    // Textures
    const uint32_t tx_en = (tex_count == 2u) ? 3u : ((tex_count == 1u) ? 1u : 0u);
    r300_set_cached(d, d->last_tx_enable, kRegTxEnable, tx_en);
    if (tex_count >= 1u) {
        r300_emit_tex_unit(d, 0u, tex0_off, tex0_w, tex0_h,
                           (sf & abi::k3dStateTexFilterLin) != 0u,
                           (sf & abi::k3dStateTexClampU)    != 0u,
                           (sf & abi::k3dStateTexClampV)    != 0u,
                           (sf & abi::k3dStateTexMirrorU)   != 0u,
                           (sf & abi::k3dStateTexMirrorV)   != 0u,
                           (sf & abi::k3dStateTexMipmap)    != 0u);
    }
    if (tex_count >= 2u) {
        r300_emit_tex_unit(d, 1u, tex1_off, tex1_w, tex1_h,
                           (tex1_flags & abi::kDualTex1FilterLin) != 0u,
                           (tex1_flags & abi::kDualTex1ClampU)    != 0u,
                           (tex1_flags & abi::kDualTex1ClampV)    != 0u,
                           false, false,
                           (tex1_flags & abi::kDualTex1Mipmap)    != 0u);
    }

    // VAP & RS interpolators
    r300_emit_rs_and_vap(d, tex_count, has_color1);

    // Fragment Shader (custom TGSI or fixed-function US program)
    const uint32_t sh_key = (d->bound_fs_id != 0u)
                                ? (0x80000000u | (d->bound_fs_id & 0x7FFFFFFFu))
                                : ((tex_count & 3u) |
                                   (((sf & abi::k3dStateColorSum) ? 1u : 0u) << 2) |
                                   (((sf & abi::k3dStateTexMod2x) ? 1u : 0u) << 3) |
                                   (((sf & abi::k3dStateTexAdd)   ? 1u : 0u) << 4) |
                                   ((tex1_flags & 7u) << 5));

    if (d->state_dirty || d->last_shader_key != sh_key) {
        d->last_shader_key = sh_key;
        const R300ShaderSlot* custom = nullptr;
        if (d->bound_fs_id != 0u) {
            for (size_t i = 0; i < kMaxCustomShaders; ++i) {
                if (d->shaders[i].valid && d->shaders[i].id == d->bound_fs_id) {
                    custom = &d->shaders[i];
                    break;
                }
            }
        }
        if (custom) {
            if (d->is_r500) r300_emit_r500_us(d, custom->r500);
            else r300_emit_r300_us(d, custom->r300);
        } else if (d->is_r500) {
            R500UsProgram p{};
            r500_us::build_fixed_func(p, tex_count, sf, tex1_flags);
            r300_emit_r500_us(d, p);
        } else {
            R300UsProgram p{};
            r300_us::build_fixed_func(p, tex_count, sf, tex1_flags);
            r300_emit_r300_us(d, p);
        }
    }

    d->state_dirty = false;
    d->cp_3d_dirty = true;
}

// --- 3D_DRAW_IMMD_2 Submission ---
void r300_begin_draw_immd2(R300Dev* d, uint32_t vcount, uint32_t vtx_dwords) {
    const uint32_t total_payload = 1u + vcount * vtx_dwords;
    const uint32_t vf_cntl = kVfPrimTriList | kVfPrimWalkRing | kVfRadeonMode | (vcount << 16);
    if (d->cp_enabled) {
        r300_cp_reserve(d, total_payload + 1u);
        if (d->cp_enabled) {
            r300_cp_push(d, pm4_type3(kPm4DrawImmd2, total_payload));
            r300_cp_push(d, vf_cntl);
            return;
        }
    }
    r300_wait_fifo(d, 2u);
    w32(d, kRegVapVfCntl, vf_cntl);
}

inline void r300_push_vtx_dw(R300Dev* d, uint32_t dw) {
    if (d->cp_enabled) {
        r300_cp_push(d, dw);
    } else {
        // Direct MMIO fallback via VAP_VF_CNTL / port data (0x2000)
        r300_wait_fifo(d, 1u);
        w32(d, 0x2000u, dw);
    }
}

// --- 3D Triangle Drawing Hooks ---
bool r300_hw_draw_gouraud_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                              uint32_t z_vram_off, bool z_write,
                              int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0,
                              int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1,
                              int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (pitch_px == 0u || dst_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    const bool has_c1 = d->fog_enabled || ((d->state_flags & abi::k3dStateColorSum) != 0u);
    r300_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                       0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, has_c1);

    const uint32_t vdw = has_c1 ? 6u : 5u;
    r300_begin_draw_immd2(d, 3u, vdw);
    const int32_t xs[3] = {x0, x1, x2}, ys[3] = {y0, y1, y2}, zs[3] = {z0, z1, z2};
    const uint32_t cs[3] = {rgb0, rgb1, rgb2};
    for (uint32_t i = 0; i < 3u; ++i) {
        r300_push_vtx_dw(d, f2u(static_cast<float>(xs[i])));
        r300_push_vtx_dw(d, f2u(static_cast<float>(ys[i])));
        r300_push_vtx_dw(d, f2u(static_cast<float>(zs[i]) / 65535.0f));
        r300_push_vtx_dw(d, f2u(1.0f));
        r300_push_vtx_dw(d, cs[i]);
        if (has_c1) r300_push_vtx_dw(d, 0xFF000000u);
    }
    return true;
}

bool r300_hw_draw_tex_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                          uint32_t z_vram_off, bool z_write,
                          uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                          int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0, int32_t u0, int32_t v0, int32_t q0,
                          int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1, int32_t u1, int32_t v1, int32_t q1,
                          int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2, int32_t u2, int32_t v2, int32_t q2) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (pitch_px == 0u || tex_w == 0u || tex_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    const bool has_c1 = d->fog_enabled || ((d->state_flags & abi::k3dStateColorSum) != 0u);
    r300_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                       1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, has_c1);

    const uint32_t vdw = has_c1 ? 8u : 7u;
    r300_begin_draw_immd2(d, 3u, vdw);
    const int32_t xs[3] = {x0, x1, x2}, ys[3] = {y0, y1, y2}, zs[3] = {z0, z1, z2};
    const int32_t us[3] = {u0, u1, u2}, vs[3] = {v0, v1, v2}, qs[3] = {q0, q1, q2};
    const uint32_t cs[3] = {rgb0, rgb1, rgb2};
    const float inv_uv = 1.0f / 65536.0f;
    for (uint32_t i = 0; i < 3u; ++i) {
        const float rhw = (qs[i] != 0) ? (static_cast<float>(qs[i]) * inv_uv) : 1.0f;
        r300_push_vtx_dw(d, f2u(static_cast<float>(xs[i])));
        r300_push_vtx_dw(d, f2u(static_cast<float>(ys[i])));
        r300_push_vtx_dw(d, f2u(static_cast<float>(zs[i]) / 65535.0f));
        r300_push_vtx_dw(d, f2u(rhw));
        r300_push_vtx_dw(d, cs[i]);
        if (has_c1) r300_push_vtx_dw(d, 0xFF000000u);
        r300_push_vtx_dw(d, f2u(static_cast<float>(us[i]) * inv_uv));
        r300_push_vtx_dw(d, f2u(static_cast<float>(vs[i]) * inv_uv));
    }
    return true;
}

bool r300_hw_draw_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                           uint32_t z_vram_off, bool z_write,
                           uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                           const abi::GpuTexVertex3dZ* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (!verts || tri_count == 0u || pitch_px == 0u || tex_w == 0u || tex_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    const bool has_c1 = d->fog_enabled || ((d->state_flags & abi::k3dStateColorSum) != 0u);
    r300_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                       1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, has_c1);

    const uint32_t vdw = has_c1 ? 8u : 7u;
    const float inv_uv = 1.0f / 65536.0f;
    const uint32_t max_batch = 128u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_batch) ? max_batch : (tri_count - done);
        const uint32_t vcount = batch * 3u;
        r300_begin_draw_immd2(d, vcount, vdw);
        for (uint32_t i = 0; i < vcount; ++i) {
            const auto& v = verts[done * 3u + i];
            const float rhw = (v.q != 0) ? (static_cast<float>(v.q) * inv_uv) : 1.0f;
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.x)));
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.y)));
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.z) / 65535.0f));
            r300_push_vtx_dw(d, f2u(rhw));
            r300_push_vtx_dw(d, v.rgb);
            if (has_c1) r300_push_vtx_dw(d, 0xFF000000u);
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.u) * inv_uv));
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.v) * inv_uv));
        }
        done += batch;
    }
    return true;
}

bool r300_hw_draw_dual_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                uint32_t z_vram_off, bool z_write,
                                uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                uint32_t tex1_flags,
                                const abi::GpuDualTexVertex3dZ* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (!verts || tri_count == 0u || pitch_px == 0u) return false;
    if (tex0_w == 0u || tex0_h == 0u || tex1_w == 0u || tex1_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex0_vram_off >= d->base.vram_bytes ||
        tex1_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    const bool has_c1 = d->fog_enabled || ((d->state_flags & abi::k3dStateColorSum) != 0u);
    r300_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                       2u, tex0_vram_off, tex0_w, tex0_h,
                       tex1_vram_off, tex1_w, tex1_h, tex1_flags, has_c1);

    const uint32_t vdw = has_c1 ? 10u : 9u;
    const float inv_uv = 1.0f / 65536.0f;
    const uint32_t max_batch = 96u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_batch) ? max_batch : (tri_count - done);
        const uint32_t vcount = batch * 3u;
        r300_begin_draw_immd2(d, vcount, vdw);
        for (uint32_t i = 0; i < vcount; ++i) {
            const auto& v = verts[done * 3u + i];
            const float rhw = (v.q != 0) ? (static_cast<float>(v.q) * inv_uv) : 1.0f;
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.x)));
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.y)));
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.z) / 65535.0f));
            r300_push_vtx_dw(d, f2u(rhw));
            r300_push_vtx_dw(d, v.rgb);
            if (has_c1) r300_push_vtx_dw(d, 0xFF000000u);
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.u0) * inv_uv));
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.v0) * inv_uv));
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.u1) * inv_uv));
            r300_push_vtx_dw(d, f2u(static_cast<float>(v.v1) * inv_uv));
        }
        done += batch;
    }
    return true;
}

bool r300_hw_draw_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                             uint32_t z_vram_off, bool z_write,
                             uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                             const abi::GpuWarpVtx1F* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (!verts || tri_count == 0u || pitch_px == 0u || tex_w == 0u || tex_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    r300_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                       1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, true);

    const uint32_t max_batch = 128u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_batch) ? max_batch : (tri_count - done);
        const uint32_t vcount = batch * 3u;
        r300_begin_draw_immd2(d, vcount, 8u);
        for (uint32_t i = 0; i < vcount; ++i) {
            const auto& v = verts[done * 3u + i];
            r300_push_vtx_dw(d, f2u(v.x));
            r300_push_vtx_dw(d, f2u(v.y));
            r300_push_vtx_dw(d, f2u(v.z));
            r300_push_vtx_dw(d, f2u(v.rhw));
            r300_push_vtx_dw(d, v.color);
            r300_push_vtx_dw(d, v.specular);
            r300_push_vtx_dw(d, f2u(v.u0));
            r300_push_vtx_dw(d, f2u(v.v0));
        }
        done += batch;
    }
    return true;
}

bool r300_hw_draw_dual_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                  uint32_t z_vram_off, bool z_write,
                                  uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                  uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                  uint32_t tex1_flags,
                                  const abi::GpuWarpVtx2F* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<R300Dev*>(self);
    if (!verts || tri_count == 0u || pitch_px == 0u) return false;
    if (tex0_w == 0u || tex0_h == 0u || tex1_w == 0u || tex1_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex0_vram_off >= d->base.vram_bytes ||
        tex1_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    r300_emit_3d_state(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                       2u, tex0_vram_off, tex0_w, tex0_h,
                       tex1_vram_off, tex1_w, tex1_h, tex1_flags, true);

    const uint32_t max_batch = 96u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_batch) ? max_batch : (tri_count - done);
        const uint32_t vcount = batch * 3u;
        r300_begin_draw_immd2(d, vcount, 10u);
        for (uint32_t i = 0; i < vcount; ++i) {
            const auto& v = verts[done * 3u + i];
            r300_push_vtx_dw(d, f2u(v.x));
            r300_push_vtx_dw(d, f2u(v.y));
            r300_push_vtx_dw(d, f2u(v.z));
            r300_push_vtx_dw(d, f2u(v.rhw));
            r300_push_vtx_dw(d, v.color);
            r300_push_vtx_dw(d, v.specular);
            r300_push_vtx_dw(d, f2u(v.u0));
            r300_push_vtx_dw(d, f2u(v.v0));
            r300_push_vtx_dw(d, f2u(v.u1));
            r300_push_vtx_dw(d, f2u(v.v1));
        }
        done += batch;
    }
    return true;
}

} // namespace

FbDev* probe_amd_r300_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.mmio_va == 0 || pinfo.mmio2_va == 0) return nullptr;

    R300Dev& d = g_r300;
    d = R300Dev{};
    d.mmio      = static_cast<uintptr_t>(pinfo.mmio2_va);
    d.ring      = &ring;
    d.device_id = pinfo.device;
    d.irq       = pinfo.irq;

    const char* name = r300_classify(pinfo.device, &d.gen);
    d.is_r500 = (d.gen == R300Gen::kR500);

    // Read GPU MC VRAM base address (fallback to BAR0)
    uint32_t fb_loc = 0u;
    if (d.is_r500) {
        w32(&d, kRegMcIndIndex, 0x04u); // R520/RV515 MC_FB_LOCATION
        fb_loc = r32(&d, kRegMcIndData);
    } else {
        fb_loc = r32(&d, kRegMcFbLocation);
    }
    if (fb_loc != 0u && fb_loc != 0xFFFFFFFFu) {
        d.mc_fb_base = (fb_loc & 0xFFFFu) << 16;
    } else {
        d.mc_fb_base = static_cast<uint32_t>(pinfo.bar0_addr & 0xFFFFFFF0u);
    }

    constexpr size_t kMappedVramBytes = 32u * 1024u * 1024u;
    const size_t avail_vram = (pinfo.bar0_size != 0u && pinfo.bar0_size < kMappedVramBytes)
                                  ? static_cast<size_t>(pinfo.bar0_size)
                                  : kMappedVramBytes;
    if (avail_vram <= kTailReserveBytes) return nullptr;

    const uint32_t tail_base = static_cast<uint32_t>(avail_vram - kTailReserveBytes);
    const uintptr_t vram_va  = static_cast<uintptr_t>(pinfo.mmio_va);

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

    d.ring_vram_off   = tail_base + kRingOffRel;
    d.ring_va         = vram_va + d.ring_vram_off;
    d.cursor_vram_off = tail_base + kCursorOffRel;
    d.cursor_va       = vram_va + d.cursor_vram_off;

    // Wire all FbDev hooks
    d.base.hw_fill_rect            = r300_hw_fill_rect;
    d.base.hw_blit_2d              = r300_hw_blit_2d;
    d.base.hw_blit_mono1bpp        = r300_hw_blit_mono1bpp;
    d.base.hw_set_mode             = r300_hw_set_mode;
    d.base.hw_set_scanout          = r300_hw_set_scanout;
    d.base.hw_wait_idle            = r300_hw_wait_idle;
    d.base.hw_clear_z16            = r300_hw_clear_z16;
    d.base.hw_clear_z24s8          = r300_hw_clear_z24s8;
    d.base.hw_draw_gouraud_tri     = r300_hw_draw_gouraud_tri;
    d.base.hw_draw_tex_tri         = r300_hw_draw_tex_tri;
    d.base.hw_draw_tex_tris        = r300_hw_draw_tex_tris;
    d.base.hw_draw_dual_tex_tris   = r300_hw_draw_dual_tex_tris;
    d.base.hw_draw_tex_tris_f      = r300_hw_draw_tex_tris_f;
    d.base.hw_draw_dual_tex_tris_f = r300_hw_draw_dual_tex_tris_f;
    d.base.hw_upload_tex           = r300_hw_upload_tex;
    d.base.hw_set_3d_state         = r300_hw_set_3d_state;
    d.base.hw_set_alpha_func       = r300_hw_set_alpha_func;
    d.base.hw_set_fog              = r300_hw_set_fog;
    d.base.hw_set_stencil          = r300_hw_set_stencil;
    d.base.hw_set_z_format         = r300_hw_set_z_format;
    d.base.hw_set_tex_meta         = r300_hw_set_tex_meta;
    d.base.hw_create_shader        = r300_hw_create_shader;
    d.base.hw_bind_shader          = r300_hw_bind_shader;
    d.base.hw_cursor_set           = r300_hw_cursor_set;
    d.base.hw_cursor_move          = r300_hw_cursor_move;

    if (pinfo.irq != 0u && pinfo.irq != 0xFFu) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 142)) == 0) {
            d.irq_claimed = true;
        }
    }

    // Allocate DMA page for CP RPTR writeback (fallback to VRAM tail scratch)
    uint64_t dma_pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, r300_dma_va_base(), kDmaWbBytes, 0, 143);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&dma_pa);
    if (usr::ring_call(ring, dma_sqe) == 0 && dma_pa != 0 && dma_pa + kDmaWbBytes <= 0x100000000ULL) {
        d.wb_va = r300_dma_va_base();
        d.wb_mc = static_cast<uint32_t>(dma_pa);
    } else {
        d.wb_va = vram_va + tail_base + kWbFallbackRel;
        d.wb_mc = d.mc_fb_base + tail_base + kWbFallbackRel;
    }

    r300_init_2d(&d);
    r300_cp_init(&d);
    (void)r300_probe_edid(&d);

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

    uint32_t mode_w = 1024u, mode_h = 768u;
    if (d.edid.valid) {
        edid_pick_supported_mode(d.edid, &mode_w, &mode_h);
    }
    if (!r300_hw_set_mode(&d.base, mode_w, mode_h, 32u)) return nullptr;
    return &d.base;
}

} // namespace fb
