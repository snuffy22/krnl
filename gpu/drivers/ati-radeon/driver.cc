// ATI Radeon R100 / RV100 / RV200 (7000/VE, 7200, Mobility M6, 7500) KMS, 2D/3D, DDC/EDID, and CP DMA driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/cursor.h"
#include "abi/drm.h"
#include "drivers/common/edid.h"
#include "drivers/common/gpu_util.h"
#include "drivers/common/i2c.h"
#include "drivers/common/pm4.h"
#include "drivers/fb_drv.h"

// Native ATI Radeon R100 / RV100 / RV200 (Radeon 7000 / VE, 7200, Mobility M6, 7500)
// KMS Modesetting, 2D/3D Hardware Acceleration, Dual-TMU Pipeline, CP DMA Ring & HW Cursor Driver.
// Register layout & sequences verified against Linux/Mesa radeon_reg.h / radeon_state.c / radeonfb.
// BAR0 = linear VRAM framebuffer aperture (up to 32 MiB mapped);
// BAR2 = 64 KiB MMIO register aperture (0x0000..0xFFFF).

namespace fb {
namespace {

// --- MMIO Register Offsets (BAR2) ---
constexpr uintptr_t kRegClockCntlIndex    = 0x0008;
constexpr uintptr_t kRegClockCntlData     = 0x000C;
constexpr uintptr_t kRegGenIntCntl        = 0x0040;
constexpr uintptr_t kRegGenIntStatus      = 0x0044;
constexpr uintptr_t kRegCrtcGenCntl       = 0x0050;
constexpr uintptr_t kRegCrtcExtCntl       = 0x0054;
constexpr uintptr_t kRegDacCntl           = 0x0058;
constexpr uintptr_t kRegCrtcStatus        = 0x005C;
constexpr uintptr_t kRegGpioVgaDdc        = 0x0060;
constexpr uintptr_t kRegPaletteIndex      = 0x00B0;
constexpr uintptr_t kRegPaletteData       = 0x00B4;
constexpr uintptr_t kRegRbbmSoftReset     = 0x00F0;
constexpr uintptr_t kRegConfigMemSize     = 0x00F8;
constexpr uintptr_t kRegMcFbLocation      = 0x0148;

constexpr uintptr_t kRegCrtcHTotalDisp    = 0x0200;
constexpr uintptr_t kRegCrtcHSyncStrtWid  = 0x0204;
constexpr uintptr_t kRegCrtcVTotalDisp    = 0x0208;
constexpr uintptr_t kRegCrtcVSyncStrtWid  = 0x020C;
constexpr uintptr_t kRegCrtcVlineCrnt     = 0x0210;
constexpr uintptr_t kRegCrtcOffset        = 0x0224;
constexpr uintptr_t kRegCrtcOffsetCntl    = 0x0228;
constexpr uintptr_t kRegCrtcPitch         = 0x022C;
constexpr uintptr_t kRegOvrClr            = 0x0230;
constexpr uintptr_t kRegOvrWidLeftRight   = 0x0234;
constexpr uintptr_t kRegOvrWidTopBottom   = 0x0238;
constexpr uintptr_t kRegDisplayBaseAddr   = 0x023C;

// Hardware Cursor Registers (CRTC1)
constexpr uintptr_t kRegCurOffset         = 0x0260;
constexpr uintptr_t kRegCurHorzVertPosn   = 0x0264;
constexpr uintptr_t kRegCurHorzVertOff    = 0x0268;
constexpr uintptr_t kRegCurClr0           = 0x026C;
constexpr uintptr_t kRegCurClr1           = 0x0270;

constexpr uintptr_t kRegSurfaceCntl       = 0x0B00;
constexpr uintptr_t kRegRbbmStatus        = 0x0E40;

// Command Processor (CP) Bus-Mastering Ring Buffer Registers (R100/RV100/RV200)
constexpr uintptr_t kRegCpRbBase          = 0x0700;
constexpr uintptr_t kRegCpRbCntl          = 0x0704;
constexpr uintptr_t kRegCpRbRptrAddr      = 0x070C;
constexpr uintptr_t kRegCpRbRptr          = 0x0710;
constexpr uintptr_t kRegCpRbWptr          = 0x0714;
constexpr uintptr_t kRegCpCsqCntl         = 0x0740;
constexpr uint32_t  kCpRingDwords         = 2048u; // 8 KiB ring buffer (power of 2)

// CP Packet3 Opcodes (R100/RV100/RV200)
constexpr uint32_t  kCpOpDrawImmd         = 0x29u; // CP_PACKET3_3D_DRAW_IMMD

// Interrupt & Soft-Reset Bitfields
constexpr uint32_t  kGenIntSwEn           = 1u << 25; // GEN_INT_CNTL: SW_INT_ENABLE
constexpr uint32_t  kGenIntSwTest         = 1u << 25; // GEN_INT_STATUS: SW_INT_TEST / ACK
constexpr uint32_t  kGenIntSwFire         = 1u << 26; // GEN_INT_STATUS: SW_INT_FIRE

constexpr uint32_t  kSoftResetCp          = 1u << 0;
constexpr uint32_t  kSoftResetHi          = 1u << 1;
constexpr uint32_t  kSoftResetSe          = 1u << 2;
constexpr uint32_t  kSoftResetRe          = 1u << 3;
constexpr uint32_t  kSoftResetPp          = 1u << 4;
constexpr uint32_t  kSoftResetE2          = 1u << 5;
constexpr uint32_t  kSoftResetRb          = 1u << 6;
constexpr uint32_t  kSoftResetEngineMask  = kSoftResetCp | kSoftResetHi | kSoftResetSe |
                                            kSoftResetRe | kSoftResetPp | kSoftResetE2 | kSoftResetRb;

uintptr_t radeon_dma_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x00000010001E0000ULL;
#elif defined(__i386__)
    return 0x20020000U;
#else
    return 0x101E0000U;
#endif
}

// 2D GUI Engine & Synchronization Registers (R100/RV100/RV200)
constexpr uintptr_t kRegSrcPitchOffset    = 0x1428;
constexpr uintptr_t kRegDstPitchOffset    = 0x142C;
constexpr uintptr_t kRegSrcYX             = 0x1434;
constexpr uintptr_t kRegDstYX             = 0x1438;
constexpr uintptr_t kRegDstHeightWidth    = 0x143C;
constexpr uintptr_t kRegDpGuiMasterCntl   = 0x146C;
constexpr uintptr_t kRegDpBrushFrgdClr    = 0x147C;
constexpr uintptr_t kRegDpSrcFrgdClr      = 0x15D8;
constexpr uintptr_t kRegDpSrcBkgdClr      = 0x15DC;
constexpr uintptr_t kRegDpCntl            = 0x16C0;
constexpr uintptr_t kRegDpDatatype        = 0x16C4;
constexpr uintptr_t kRegDpWriteMask       = 0x16CC;
constexpr uint32_t  kDpBytePixOrder       = 1u << 24;
constexpr uintptr_t kRegDefaultScBottomR  = 0x16E8;
constexpr uintptr_t kRegScTopLeft         = 0x16EC;
constexpr uintptr_t kRegScBottomRight     = 0x16F0;
constexpr uintptr_t kRegWaitUntil         = 0x1720;
constexpr uintptr_t kRegIsyncCntl         = 0x1724;
constexpr uintptr_t kRegHostData0         = 0x17C0;
constexpr uintptr_t kRegHostDataLast      = 0x17E0;
constexpr uintptr_t kRegRb2dDstCacheCtl   = 0x342C;

// 3D Setup Engine (SE), Pixel Pipeline (PP) & Render Backend (RB3D) Registers (R100/RV100/RV200)
constexpr uintptr_t kRegPpMisc            = 0x1C14;
constexpr uintptr_t kRegPpFogColor        = 0x1C18;
constexpr uintptr_t kRegRb3dBlendCntl     = 0x1C20;
constexpr uintptr_t kRegRb3dDepthOffset   = 0x1C24;
constexpr uintptr_t kRegRb3dDepthPitch    = 0x1C28;
constexpr uintptr_t kRegRb3dZStencilCntl  = 0x1C2C;
constexpr uintptr_t kRegPpCntl            = 0x1C38;
constexpr uintptr_t kRegRb3dCntl          = 0x1C3C;
constexpr uintptr_t kRegRb3dColorOffset   = 0x1C40;
constexpr uintptr_t kRegReWidthHeight     = 0x1C44;
constexpr uintptr_t kRegRb3dColorPitch    = 0x1C48;
constexpr uintptr_t kRegSeCntl            = 0x1C4C;
constexpr uintptr_t kRegSeCoordFmt        = 0x1C50;
constexpr uintptr_t kRegPpTxFilter0       = 0x1C54;
constexpr uintptr_t kRegPpTxFormat0       = 0x1C58;
constexpr uintptr_t kRegPpTxOffset0       = 0x1C5C;
constexpr uintptr_t kRegPpTxCBlend0       = 0x1C60;
constexpr uintptr_t kRegPpTxABlend0       = 0x1C64;
constexpr uintptr_t kRegPpTxFilter1       = 0x1C6C;
constexpr uintptr_t kRegPpTxFormat1       = 0x1C70;
constexpr uintptr_t kRegPpTxOffset1       = 0x1C74;
constexpr uintptr_t kRegPpTxCBlend1       = 0x1C78;
constexpr uintptr_t kRegPpTxABlend1       = 0x1C7C;
constexpr uintptr_t kRegRb3dPlaneMask     = 0x1C84;
constexpr uintptr_t kRegPpTexSize0        = 0x1D04;
constexpr uintptr_t kRegPpTexPitch0       = 0x1D08;
constexpr uintptr_t kRegPpTexSize1        = 0x1D0C;
constexpr uintptr_t kRegPpTexPitch1       = 0x1D10;
constexpr uintptr_t kRegRb3dStencilRefMsk = 0x1D7C;
constexpr uintptr_t kRegRb3dRopCntl       = 0x1D80;
constexpr uintptr_t kRegSeVportXScale     = 0x1D98;
constexpr uintptr_t kRegSeVportXOffset    = 0x1D9C;
constexpr uintptr_t kRegSeVportYScale     = 0x1DA0;
constexpr uintptr_t kRegSeVportYOffset    = 0x1DA4;
constexpr uintptr_t kRegSeVportZScale     = 0x1DA8;
constexpr uintptr_t kRegSeVportZOffset    = 0x1DAC;
constexpr uintptr_t kRegSeZBiasFactor     = 0x1DB0;
constexpr uintptr_t kRegSeZBiasConstant   = 0x1DB4;
constexpr uintptr_t kRegSePortData0       = 0x2000;
constexpr uintptr_t kRegSeVtxFmt          = 0x2080;
constexpr uintptr_t kRegSeVfCntl          = 0x2084;
constexpr uintptr_t kRegSeCntlStatus      = 0x2140;
constexpr uintptr_t kRegReTopLeft         = 0x26C0;
constexpr uintptr_t kRegReMisc            = 0x26C4;
constexpr uintptr_t kRegReAuxScissorCntl  = 0x26F0;
constexpr uintptr_t kRegRb3dDstCacheMode  = 0x3258;
constexpr uintptr_t kRegRb3dDstCacheCtl   = 0x325C;

// Indirect PLL Register Indices (via CLOCK_CNTL_INDEX / CLOCK_CNTL_DATA)
constexpr uint8_t kPllPpllCntl            = 0x02;
constexpr uint8_t kPllPpllRefDiv          = 0x03;
constexpr uint8_t kPllPpllDiv3            = 0x07;
constexpr uint8_t kPllVclkEcpCntl         = 0x08;
constexpr uint8_t kPllHTotalCntl          = 0x09;

// Clock / CRTC / DAC / RBBM Bitfields
constexpr uint32_t kPllWrEn               = 1u << 7;
constexpr uint32_t kPllDivSel3            = 3u << 8;
constexpr uint32_t kPpllReset             = 1u << 0;
constexpr uint32_t kPpllSleep             = 1u << 1;
constexpr uint32_t kPpllAtomicUpdateEn    = 1u << 14;
constexpr uint32_t kPpllVgaAtomicUpdateEn = 1u << 15;

constexpr uint32_t kCrtcPixWidth32        = 6u << 8;
constexpr uint32_t kCrtcCurEn             = 1u << 16;
constexpr uint32_t kCrtcExtDispEn         = 1u << 24;
constexpr uint32_t kCrtcEn                = 1u << 25;

constexpr uint32_t kCrtcVgaAtiLinear      = 1u << 3;
constexpr uint32_t kCrtcXcrtCntEn         = 1u << 4;
constexpr uint32_t kCrtcCrtOn             = 1u << 15;

constexpr uint32_t kDac8BitEn             = 1u << 0;
constexpr uint32_t kDacVgaAdrEn           = 1u << 8;
constexpr uint32_t kDacMaskAll            = 0xFF000000u;

constexpr uint32_t kRbbmFifoMask          = 0x7Fu;
constexpr uint32_t kRbbmGuiActive         = 1u << 31;

constexpr uint32_t kDstCacheFlushAll      = 0x0Fu;       // RB2D/RB3D_DC_FLUSH | DC_FREE
constexpr uint32_t kDstCacheBusy          = 1u << 31;    // RB2D/RB3D_DC_BUSY

// DP_GUI_MASTER_CNTL flags
constexpr uint32_t kGmcSrcPitchOffCntl    = 1u << 0;
constexpr uint32_t kGmcDstPitchOffCntl    = 1u << 1;
constexpr uint32_t kGmcBrushSolidColor    = 13u << 4;
constexpr uint32_t kGmcBrushNone          = 15u << 4;
constexpr uint32_t kGmcDst16Bpp           = 4u << 8;
constexpr uint32_t kGmcDst32Bpp           = 6u << 8;
constexpr uint32_t kGmcSrcDatatypeMonoFgBg = 0u << 12;
constexpr uint32_t kGmcSrcDatatypeColor   = 3u << 12;
constexpr uint32_t kGmcRop3SrcCopy        = 0xCCu << 16;
constexpr uint32_t kGmcRop3PatCopy        = 0xF0u << 16;
constexpr uint32_t kGmcDpSrcSourceMem     = 2u << 24;
constexpr uint32_t kGmcDpSrcSourceHost    = 3u << 24;
constexpr uint32_t kGmcClrCmpCntlDis      = 1u << 28;
constexpr uint32_t kGmcAuxClipDis         = 1u << 29;

// 3D PP_CNTL flags (0x1C38)
constexpr uint32_t kPpScissorEn           = 1u << 1;
constexpr uint32_t kPpTex0En              = 1u << 4;
constexpr uint32_t kPpTex1En              = 1u << 5;
constexpr uint32_t kPpTexBlend0En         = 1u << 12;
constexpr uint32_t kPpTexBlend1En         = 1u << 13;
constexpr uint32_t kPpSpecularEn          = 1u << 21;
constexpr uint32_t kPpFogEn               = 1u << 22;
constexpr uint32_t kPpAlphaTestEn         = 1u << 23;

// 3D RB3D_CNTL flags (0x1C3C)
constexpr uint32_t kRb3dAlphaBlendEn      = 1u << 0;
constexpr uint32_t kRb3dStencilEn         = 1u << 7;
constexpr uint32_t kRb3dZEn               = 1u << 8;
constexpr uint32_t kRb3dColorArgb8888     = 6u << 10;

// 3D RB3D_ZSTENCILCNTL flags (0x1C2C)
constexpr uint32_t kZFmt16                = 0u << 0;
constexpr uint32_t kZFmt24S8              = 2u << 0;
constexpr uint32_t kZWriteEn              = 1u << 30;

// 3D PP_FOG_COLOR flags (0x1C18)
constexpr uint32_t kFogUseSpecAlpha       = (0u << 24) | (0u << 25); // FOG_VERTEX | FOG_USE_SPEC_ALPHA

// 3D PP_TXCBLEND / PP_TXABLEND flags (R100/RV100/RV200 exact hardware enum values)
constexpr uint32_t kCArgZero              = 0u;
constexpr uint32_t kCArgCurrentColor      = 2u;
constexpr uint32_t kCArgDiffuseColor      = 4u;
constexpr uint32_t kCArgT0Color           = 10u;
constexpr uint32_t kCArgT1Color           = 12u;
constexpr uint32_t kCArgT1Alpha           = 13u;
constexpr uint32_t kCCompArgA             = 1u << 15;
constexpr uint32_t kBlendCtlAdd           = 0u << 18;
constexpr uint32_t kBlendCtlBlend         = 3u << 18; // A * C + (1 - A) * B
constexpr uint32_t kScale1x               = 0u << 21;
constexpr uint32_t kScale2x               = 1u << 21;
constexpr uint32_t kClampTx               = 1u << 23;

constexpr uint32_t kAArgZero              = 0u;
constexpr uint32_t kAArgCurrentAlpha      = 1u;
constexpr uint32_t kAArgDiffuseAlpha      = 2u;
constexpr uint32_t kAArgT0Alpha           = 5u;
constexpr uint32_t kAArgT1Alpha           = 6u;

// 3D SE_VTX_FMT flags (0x2080) — R100/RV100/RV200 exact hardware bit positions
constexpr uint32_t kVtxFmtXY              = 0x00000000u; // XY is implicit/always present
constexpr uint32_t kVtxFmtW0              = 0x00000001u;
constexpr uint32_t kVtxFmtPkColor         = 0x00000008u;
constexpr uint32_t kVtxFmtPkSpec          = 0x00000040u;
constexpr uint32_t kVtxFmtST0             = 0x00000080u;
constexpr uint32_t kVtxFmtST1             = 0x00000100u;
constexpr uint32_t kVtxFmtZ               = 0x80000000u;

// 3D SE_VF_CNTL flags (0x2084)
constexpr uint32_t kVfPrimTypeTriList     = 4u << 0;
constexpr uint32_t kVfPrimWalkRing        = 3u << 4;
constexpr uint32_t kVfRadeonMode          = 1u << 8;

// 3D SE_CNTL (0x1C4C) & SE_CNTL_STATUS (0x2140)
constexpr uint32_t kSeCntlDefault         = (3u << 1) | (3u << 3) | (1u << 5) |   // BFACE/FFACE SOLID | BADVTX_CULL_DIS
                                            (2u << 8) | (2u << 10) |              // DIFFUSE/ALPHA GOURAUD
                                            (2u << 12) | (2u << 14) |             // SPECULAR/FOG GOURAUD
                                            (1u << 27) | (1u << 28);              // OGL PIX CENTER | ROUND
constexpr uint32_t kSeTclBypass           = 1u << 8;

enum class RadeonChipset : uint8_t {
    kR100  = 0, // Radeon 7200 (QD/QE/QF/QG)
    kRv100 = 1, // Radeon 7000/VE, Mobility M6, ES1000/RN50
    kRv200 = 2, // Radeon 7500 (QW)
};

struct RadeonTexMeta {
    uint8_t  fmt = 0;        // 0=ARGB8888, 1=RGB565, 2=ARGB4444, 3=ARGB1555
    uint8_t  mip_levels = 1; // 1..5
    uint32_t mip_off[4]{};   // VRAM offsets for mip levels 1..4
};

struct RadeonPllParams {
    uint32_t dotclk_khz;
    // R100/RV100 27.00 MHz XTAL PLL parameters: pclk = (27000 * fb_div) / (ref_div * post_div)
    uint32_t ref_div, fb_div, post_code;
};

constexpr RadeonPllParams kRadeonPllTable[] = {
    {  25175u, 12u,  90u, 3u }, // 640x480@60Hz   (25.175 MHz VESA -> 25.31 MHz)
    {  40000u, 12u,  71u, 2u }, // 800x600@60Hz   (40.000 MHz VESA -> 39.94 MHz)
    {  65000u, 12u, 116u, 2u }, // 1024x768@60Hz  (65.000 MHz VESA -> 65.25 MHz)
    { 108000u, 12u,  96u, 1u }, // 1280x1024@60Hz (108.00 MHz VESA -> 108.00 MHz)
};

struct RadeonDev {
    FbDev         base{};
    abi::IoRing*  ring = nullptr;
    uintptr_t     mmio = 0;
    uint16_t      device_id = 0;
    uint8_t       irq = 0;
    bool          irq_claimed = false;
    RadeonChipset chipset = RadeonChipset::kRv100;
    uint32_t      mc_fb_base = 0;
    uint32_t      scanout_vram_off = 0;
    uint32_t      cursor_vram_off = 0;
    uint32_t      cursor_hot_x = 0, cursor_hot_y = 0;
    bool          cursor_ready = false;
    bool          cursor_visible = false;
    // 3D pipeline state (blend / scissor / depth / alpha / fog / stencil / textures)
    uint32_t      state_flags = 0u;
    uint32_t      sc_x = 0u, sc_y = 0u, sc_w = 0u, sc_h = 0u;
    uint32_t      alpha_func = 4u; // GL_GREATER
    uint8_t       alpha_ref = 128u;
    bool          fog_enabled = false;
    uint32_t      fog_rgb = 0u;
    bool          z_is_24s8 = false;
    uint32_t      stencil_func = 7u; // GL_ALWAYS
    uint8_t       stencil_ref = 0u;
    uint8_t       stencil_mask = 0xFFu;
    uint8_t       stencil_writemask = 0xFFu;
    uint32_t      stencil_sfail = 0u;
    uint32_t      stencil_zfail = 0u;
    uint32_t      stencil_zpass = 0u;
    RadeonTexMeta tex_meta[2]{};
    // Bus-mastering CP ring buffer (8 KiB ring + 4B RPTR writeback in 16 KiB DMA)
    bool          cp_enabled = false;
    bool          cp_3d_dirty = false;
    uintptr_t     cp_dma_va = 0;
    uint32_t      cp_dma_pa = 0;
    uint32_t      cp_csq_cntl = 0;
    uint32_t      cp_wptr = 0;
    uint32_t      cp_pending = 0;
    uint32_t      cp_reset_count = 0;
    // EDID preferred mode (0 if no DDC monitor responded)
    uint32_t      edid_w = 0, edid_h = 0;
    // Dirty-register cache (avoids re-emitting unchanged 3D registers)
    bool          reg_cache_valid = false;
    uint32_t      last_rb3d_cntl = 0xFFFFFFFFu;
    uint32_t      last_blendcntl = 0xFFFFFFFFu;
    uint32_t      last_zstencil = 0xFFFFFFFFu;
    uint32_t      last_stencilref = 0xFFFFFFFFu;
    uint32_t      last_pp_cntl = 0xFFFFFFFFu;
    uint32_t      last_pp_misc = 0xFFFFFFFFu;
    uint32_t      last_pp_fog = 0xFFFFFFFFu;
    uint32_t      last_se_cntl = 0xFFFFFFFFu;
    uint32_t      last_dst_off = 0xFFFFFFFFu;
    uint32_t      last_dst_pitch = 0xFFFFFFFFu;
    uint32_t      last_z_off = 0xFFFFFFFFu;
    uint32_t      last_z_pitch = 0xFFFFFFFFu;
    uint32_t      last_re_tl = 0xFFFFFFFFu;
    uint32_t      last_re_wh = 0xFFFFFFFFu;
    uint32_t      last_txfilter[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t      last_txformat[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t      last_txoffset[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t      last_txsize[2]   = {0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t      last_txpitch[2]  = {0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t      last_txcblend[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t      last_txablend[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
};

RadeonDev g_radeon{};

void radeon_invalidate_cache(RadeonDev* r) {
    r->reg_cache_valid = false;
    r->last_rb3d_cntl  = 0xFFFFFFFFu;
    r->last_blendcntl  = 0xFFFFFFFFu;
    r->last_zstencil   = 0xFFFFFFFFu;
    r->last_stencilref = 0xFFFFFFFFu;
    r->last_pp_cntl    = 0xFFFFFFFFu;
    r->last_pp_misc    = 0xFFFFFFFFu;
    r->last_pp_fog     = 0xFFFFFFFFu;
    r->last_se_cntl    = 0xFFFFFFFFu;
    r->last_dst_off    = 0xFFFFFFFFu;
    r->last_dst_pitch  = 0xFFFFFFFFu;
    r->last_z_off      = 0xFFFFFFFFu;
    r->last_z_pitch    = 0xFFFFFFFFu;
    r->last_re_tl      = 0xFFFFFFFFu;
    r->last_re_wh      = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < 2u; ++i) {
        r->last_txfilter[i] = 0xFFFFFFFFu;
        r->last_txformat[i] = 0xFFFFFFFFu;
        r->last_txoffset[i] = 0xFFFFFFFFu;
        r->last_txsize[i]   = 0xFFFFFFFFu;
        r->last_txpitch[i]  = 0xFFFFFFFFu;
        r->last_txcblend[i] = 0xFFFFFFFFu;
        r->last_txablend[i] = 0xFFFFFFFFu;
    }
}

inline void rad_mb() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

inline uint32_t r32(uintptr_t mmio, uintptr_t off) {
    return mmio_r32(mmio, off);
}
inline void w32(uintptr_t mmio, uintptr_t off, uint32_t v) {
    mmio_w32(mmio, off, v);
    rad_mb();
}

RadeonChipset radeon_classify(uint16_t dev_id) {
    switch (dev_id) {
        case abi::kPciDevAtiR100Qd:
        case abi::kPciDevAtiR100Qe:
        case abi::kPciDevAtiR100Qf:
        case abi::kPciDevAtiR100Qg:
            return RadeonChipset::kR100;
        case abi::kPciDevAtiRv200:
            return RadeonChipset::kRv200;
        default:
            return RadeonChipset::kRv100;
    }
}

const char* radeon_chip_name(RadeonChipset c) {
    switch (c) {
        case RadeonChipset::kR100:  return "ati-r100";
        case RadeonChipset::kRv200: return "ati-rv200";
        default:                    return "ati-rv100";
    }
}

// --- I2C Bit-Banged DDC2 / VESA EDID 1.3 Probing (GPIO_VGA_DDC = 0x0060) ---
void radeon_ddc_delay(void* ctx) {
    const uintptr_t mmio = reinterpret_cast<uintptr_t>(ctx);
    for (int i = 0; i < 64; ++i) (void)r32(mmio, kRegGpioVgaDdc);
}

void radeon_ddc_set(void* ctx, bool sda_hi, bool scl_hi) {
    // Active-low open-drain: EN=1 drives 0, EN=0 releases line high (pull-up).
    const uintptr_t mmio = reinterpret_cast<uintptr_t>(ctx);
    uint32_t v = (1u << 24) | (1u << 25); // GPIO_MASK_0 | GPIO_MASK_1
    if (!sda_hi) v |= (1u << 16);
    if (!scl_hi) v |= (1u << 17);
    w32(mmio, kRegGpioVgaDdc, v);
}

bool radeon_ddc_get_sda(void* ctx) {
    const uintptr_t mmio = reinterpret_cast<uintptr_t>(ctx);
    return (r32(mmio, kRegGpioVgaDdc) & (1u << 8)) != 0u;
}

// --- Forward Declarations ---
void radeon_init_2d(RadeonDev* r);
void radeon_engine_reset(RadeonDev* r);

void radeon_wait_fifo(uintptr_t mmio, uint32_t entries) {
    for (uint32_t spin = 0; spin < 200000u; ++spin) {
        if ((r32(mmio, kRegRbbmStatus) & kRbbmFifoMask) >= entries) return;
    }
}

void radeon_flush_caches_mmio(uintptr_t mmio) {
    w32(mmio, kRegRb2dDstCacheCtl, kDstCacheFlushAll);
    for (uint32_t spin = 0; spin < 10000u; ++spin) {
        if ((r32(mmio, kRegRb2dDstCacheCtl) & kDstCacheBusy) == 0u) break;
    }
    w32(mmio, kRegRb3dDstCacheCtl, kDstCacheFlushAll);
    for (uint32_t spin = 0; spin < 10000u; ++spin) {
        if ((r32(mmio, kRegRb3dDstCacheCtl) & kDstCacheBusy) == 0u) break;
    }
}

// --- Bus-Mastering Command Processor (CP) Ring Buffer + IRQ Fence + Reset ---
inline void radeon_cp_push_raw(RadeonDev* r, uint32_t dword) {
    auto* ring = reinterpret_cast<volatile uint32_t*>(r->cp_dma_va);
    ring[r->cp_wptr] = abi::cpu_to_le32(dword);
    r->cp_wptr = (r->cp_wptr + 1u) & (kCpRingDwords - 1u);
    ++r->cp_pending;
}

bool radeon_cp_flush(RadeonDev* r) {
    if (!r->cp_enabled || r->cp_pending == 0u) return true;
    const uintptr_t mmio = r->mmio;
    const bool use_irq = (r->irq_claimed && r->ring != nullptr);

    if (use_irq) {
        // Emit software-interrupt fence at the tail of the ring batch.
        radeon_cp_push_raw(r, pm4_type0(static_cast<uint32_t>(kRegGenIntStatus), 1u));
        radeon_cp_push_raw(r, kGenIntSwFire);
    }

    rad_mb();
    w32(mmio, kRegCpRbWptr, r->cp_wptr);

    auto* rptr_wb = reinterpret_cast<volatile uint32_t*>(r->cp_dma_va + kCpRingDwords * 4u);
    const uint32_t fast_spins = use_irq ? 64u : 200000u;
    for (uint32_t spin = 0; spin < fast_spins; ++spin) {
        rad_mb();
        const uint32_t cur = abi::le32_to_cpu(*rptr_wb) & (kCpRingDwords - 1u);
        if (cur == r->cp_wptr || (r32(mmio, kRegCpRbRptr) & (kCpRingDwords - 1u)) == r->cp_wptr) {
            if (use_irq && (r32(mmio, kRegGenIntStatus) & kGenIntSwTest) != 0u) {
                w32(mmio, kRegGenIntStatus, kGenIntSwTest);
            }
            r->cp_pending = 0u;
            return true;
        }
    }

    if (use_irq) {
        for (uint32_t tries = 0; tries < 20u; ++tries) {
            (void)usr::ring_call(*r->ring, usr::make_sqe(abi::OpCode::kIrqWait, r->irq, 0, 0, 50u, 134));
            const uint32_t istat = r32(mmio, kRegGenIntStatus);
            if ((istat & kGenIntSwTest) != 0u) {
                w32(mmio, kRegGenIntStatus, kGenIntSwTest);
            }
            rad_mb();
            const uint32_t cur = abi::le32_to_cpu(*rptr_wb) & (kCpRingDwords - 1u);
            if (cur == r->cp_wptr || (r32(mmio, kRegCpRbRptr) & (kCpRingDwords - 1u)) == r->cp_wptr) {
                r->cp_pending = 0u;
                return true;
            }
        }
    }

    // Ring timed out: soft-reset engine and recover cleanly.
    radeon_engine_reset(r);
    return false;
}

void radeon_cp_reserve(RadeonDev* r, uint32_t dwords) {
    if (!r->cp_enabled) return;
    if (r->cp_pending + dwords + 16u >= kCpRingDwords) {
        (void)radeon_cp_flush(r);
    }
}

void radeon_emit_reg(RadeonDev* r, uintptr_t reg, uint32_t val) {
    if (!r->cp_enabled) {
        radeon_wait_fifo(r->mmio, 1u);
        w32(r->mmio, reg, val);
        return;
    }
    radeon_cp_reserve(r, 2u);
    if (!r->cp_enabled) {
        radeon_wait_fifo(r->mmio, 1u);
        w32(r->mmio, reg, val);
        return;
    }
    radeon_cp_push_raw(r, pm4_type0(static_cast<uint32_t>(reg), 1u));
    radeon_cp_push_raw(r, val);
}

inline void radeon_set_reg(RadeonDev* r, uint32_t& cached, uintptr_t reg, uint32_t val) {
    if (r->reg_cache_valid && cached == val) return;
    cached = val;
    radeon_emit_reg(r, reg, val);
}

void radeon_engine_reset(RadeonDev* r) {
    const uintptr_t mmio = r->mmio;
    const uint32_t saved_csq = r->cp_csq_cntl ? r->cp_csq_cntl : r32(mmio, kRegCpCsqCntl);
    w32(mmio, kRegGenIntCntl, 0u);
    radeon_flush_caches_mmio(mmio);

    const uint32_t orig = r32(mmio, kRegRbbmSoftReset);
    w32(mmio, kRegRbbmSoftReset, orig | kSoftResetEngineMask);
    (void)r32(mmio, kRegRbbmSoftReset);
    for (uint32_t i = 0; i < 200u; ++i) (void)r32(mmio, kRegRbbmStatus);
    w32(mmio, kRegRbbmSoftReset, orig & ~kSoftResetEngineMask);
    (void)r32(mmio, kRegRbbmSoftReset);
    for (uint32_t i = 0; i < 200u; ++i) (void)r32(mmio, kRegRbbmStatus);

    w32(mmio, kRegGenIntStatus, 0xFFFFFFFFu);

    r->cp_wptr = 0u;
    r->cp_pending = 0u;
    r->cp_3d_dirty = false;
    radeon_invalidate_cache(r);
    ++r->cp_reset_count;
    if (r->cp_reset_count > 3u) {
        r->cp_enabled = false;
    }

    if (r->cp_enabled && r->cp_dma_pa != 0u) {
        auto* rptr_wb = reinterpret_cast<volatile uint32_t*>(r->cp_dma_va + kCpRingDwords * 4u);
        *rptr_wb = 0u;
        rad_mb();
        w32(mmio, kRegCpRbBase, r->cp_dma_pa);
        w32(mmio, kRegCpRbCntl, 10u); // log2(2048) - 1 = 10
        w32(mmio, kRegCpRbRptrAddr, r->cp_dma_pa + kCpRingDwords * 4u);
        w32(mmio, kRegCpRbWptr, 0u);
        if (saved_csq != 0u) {
            w32(mmio, kRegCpCsqCntl, saved_csq);
        }
        if (r->irq_claimed) {
            w32(mmio, kRegGenIntCntl, kGenIntSwEn);
        }
    }

    radeon_init_2d(r);
}

inline uint32_t r_pll(uintptr_t mmio, uint8_t idx) {
    w32(mmio, kRegClockCntlIndex, (r32(mmio, kRegClockCntlIndex) & ~0xBFu) | static_cast<uint32_t>(idx & 0x3Fu));
    return r32(mmio, kRegClockCntlData);
}

inline void w_pll(uintptr_t mmio, uint8_t idx, uint32_t val) {
    w32(mmio, kRegClockCntlIndex, (r32(mmio, kRegClockCntlIndex) & ~0xBFu) |
        static_cast<uint32_t>(idx & 0x3Fu) | kPllWrEn);
    w32(mmio, kRegClockCntlData, val);
}

void radeon_wait_idle_mmio(RadeonDev* r) {
    const uintptr_t mmio = r->mmio;
    radeon_wait_fifo(mmio, 64u);
    bool idle = false;
    for (uint32_t spin = 0; spin < 400000u; ++spin) {
        if ((r32(mmio, kRegRbbmStatus) & kRbbmGuiActive) == 0u) {
            idle = true;
            break;
        }
    }
    if (!idle) {
        radeon_engine_reset(r);
        return;
    }
    radeon_flush_caches_mmio(mmio);
}

void radeon_cp_flush_3d(RadeonDev* r) {
    if (r->cp_enabled && r->cp_3d_dirty) {
        r->cp_3d_dirty = false;
        radeon_emit_reg(r, kRegWaitUntil, 1u << 17); // WAIT_3D_IDLECLEAN
        radeon_emit_reg(r, kRegRb3dDstCacheCtl, kDstCacheFlushAll);
    }
}

void radeon_wait_idle(FbDev* self) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    radeon_cp_flush_3d(r);
    if (r->cp_enabled && r->cp_pending > 0u) {
        (void)radeon_cp_flush(r);
    }
    radeon_wait_idle_mmio(r);
}

inline uint64_t radeon_hw_pitch_bytes(uint32_t pitch_px, uint32_t bpp_bytes) {
    return (static_cast<uint64_t>(pitch_px) * bpp_bytes + 63u) & ~uint64_t(63u);
}

inline uint32_t radeon_pitch_offset_bpp(uint32_t mc_base, uint32_t vram_off, uint32_t pitch_px, uint32_t bpp_bytes) {
    const uint32_t pitch_64b = ((pitch_px * bpp_bytes) + 63u) >> 6; // pitch in 64-byte units
    const uint32_t off_1k    = (mc_base + vram_off) >> 10;          // offset in 1 KiB units
    return (pitch_64b << 22) | (off_1k & 0x3FFFFFu);
}

inline uint32_t radeon_pitch_offset(uint32_t mc_base, uint32_t vram_off, uint32_t pitch_px) {
    return radeon_pitch_offset_bpp(mc_base, vram_off, pitch_px, 4u);
}

void radeon_init_2d(RadeonDev* r) {
    const uintptr_t mmio = r->mmio;
    radeon_wait_fifo(mmio, 8u);
    w32(mmio, kRegDefaultScBottomR, (0x1FFFu << 16) | 0x1FFFu);
    w32(mmio, kRegScTopLeft, 0u);
    w32(mmio, kRegScBottomRight, (0x1FFFu << 16) | 0x1FFFu);
    w32(mmio, kRegDpWriteMask, 0xFFFFFFFFu);
    w32(mmio, kRegIsyncCntl, 0x0000001Fu); // Hardware 2D<->3D auto-sync
    w32(mmio, kRegSeCntlStatus, kSeTclBypass);
    w32(mmio, kRegSeCoordFmt, 0u);
    radeon_flush_caches_mmio(mmio);
    radeon_invalidate_cache(r);
}

// --- 2D Hardware Acceleration ---
bool radeon_hw_fill_rect(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    if (w == 0u || h == 0u) return true;
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (pitch_px == 0u || pitch_px > 4096u || ((pitch_px * 4u) & 63u) != 0u || x > pitch_px || w > pitch_px - x) return false;
    const uint64_t hw_pitch = radeon_hw_pitch_bytes(pitch_px, 4u);
    if (static_cast<uint64_t>(dst_vram_off) + (static_cast<uint64_t>(y) + h) * hw_pitch > r->base.vram_bytes) {
        return false;
    }
    radeon_cp_flush_3d(r);
    radeon_invalidate_cache(r);
    radeon_emit_reg(r, kRegDpGuiMasterCntl,
        kGmcDstPitchOffCntl | kGmcDst32Bpp | kGmcBrushSolidColor |
        kGmcRop3PatCopy | kGmcClrCmpCntlDis | kGmcAuxClipDis);
    radeon_emit_reg(r, kRegDstPitchOffset, radeon_pitch_offset(r->mc_fb_base, dst_vram_off, pitch_px));
    radeon_emit_reg(r, kRegDpBrushFrgdClr, rgb & 0x00FFFFFFu);
    radeon_emit_reg(r, kRegDpCntl, 3u); // DST_X_LEFT_TO_RIGHT | DST_Y_TOP_TO_BOTTOM
    radeon_emit_reg(r, kRegDstYX, (y << 16) | (x & 0xFFFFu));
    radeon_emit_reg(r, kRegDstHeightWidth, (h << 16) | (w & 0xFFFFu));
    if (!r->cp_enabled) radeon_wait_idle(self);
    return true;
}

bool radeon_hw_blit_2d(FbDev* self, uint32_t dst_vram_off, uint32_t src_vram_off, uint32_t pitch_px,
                       uint32_t dx, uint32_t dy, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
    if (w == 0u || h == 0u) return true;
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (pitch_px == 0u || pitch_px > 4096u || ((pitch_px * 4u) & 63u) != 0u || dx > pitch_px || w > pitch_px - dx ||
        sx > pitch_px || w > pitch_px - sx) return false;
    const uint64_t hw_pitch = radeon_hw_pitch_bytes(pitch_px, 4u);
    if (static_cast<uint64_t>(dst_vram_off) + (static_cast<uint64_t>(dy) + h) * hw_pitch > r->base.vram_bytes) {
        return false;
    }
    if (static_cast<uint64_t>(src_vram_off) + (static_cast<uint64_t>(sy) + h) * hw_pitch > r->base.vram_bytes) {
        return false;
    }
    radeon_cp_flush_3d(r);
    radeon_invalidate_cache(r);
    uint32_t dir = 3u;
    uint32_t sx_eff = sx, sy_eff = sy, dx_eff = dx, dy_eff = dy;
    if (dst_vram_off == src_vram_off) {
        if (dy > sy) { dir &= ~2u; sy_eff += h - 1u; dy_eff += h - 1u; }
        if (dx > sx) { dir &= ~1u; sx_eff += w - 1u; dx_eff += w - 1u; }
    }
    radeon_emit_reg(r, kRegDpGuiMasterCntl,
        kGmcSrcPitchOffCntl | kGmcDstPitchOffCntl | kGmcDst32Bpp |
        kGmcSrcDatatypeColor | kGmcRop3SrcCopy | kGmcDpSrcSourceMem |
        kGmcClrCmpCntlDis | kGmcAuxClipDis);
    radeon_emit_reg(r, kRegSrcPitchOffset, radeon_pitch_offset(r->mc_fb_base, src_vram_off, pitch_px));
    radeon_emit_reg(r, kRegDstPitchOffset, radeon_pitch_offset(r->mc_fb_base, dst_vram_off, pitch_px));
    radeon_emit_reg(r, kRegDpCntl, dir);
    radeon_emit_reg(r, kRegSrcYX, (sy_eff << 16) | (sx_eff & 0xFFFFu));
    radeon_emit_reg(r, kRegDstYX, (dy_eff << 16) | (dx_eff & 0xFFFFu));
    radeon_emit_reg(r, kRegDstHeightWidth, (h << 16) | (w & 0xFFFFu));
    if (!r->cp_enabled) radeon_wait_idle(self);
    return true;
}

bool radeon_hw_blit_mono1bpp(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                             uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                             uint32_t fg_rgb, uint32_t bg_rgb,
                             const uint8_t* bits, size_t bits_len) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (!bits || w == 0u || h == 0u || (w & 7u) != 0u || pitch_px == 0u || pitch_px > 4096u || ((pitch_px * 4u) & 63u) != 0u) return false;
    if (x > pitch_px || w > pitch_px - x) return false;
    const uint64_t hw_pitch = radeon_hw_pitch_bytes(pitch_px, 4u);
    if (static_cast<uint64_t>(dst_vram_off) + (static_cast<uint64_t>(y) + h) * hw_pitch > r->base.vram_bytes) {
        return false;
    }
    const size_t row_bytes = w / 8u;
    const size_t need_bytes = row_bytes * h;
    if (bits_len < need_bytes) return false;

    // Drain any pending CP ring commands before direct HOST_DATA0 expansion.
    radeon_cp_flush_3d(r);
    radeon_invalidate_cache(r);
    if (r->cp_enabled && r->cp_pending > 0u) {
        (void)radeon_cp_flush(r);
    }
    const uintptr_t mmio = r->mmio;
    radeon_wait_fifo(mmio, 11u);
    w32(mmio, kRegDpGuiMasterCntl,
        kGmcDstPitchOffCntl | kGmcBrushNone | kGmcDst32Bpp |
        kGmcSrcDatatypeMonoFgBg | kGmcRop3SrcCopy | kGmcDpSrcSourceHost |
        kGmcClrCmpCntlDis | kGmcAuxClipDis);
    w32(mmio, kRegDpDatatype, r32(mmio, kRegDpDatatype) | kDpBytePixOrder);
    w32(mmio, kRegDstPitchOffset, radeon_pitch_offset(r->mc_fb_base, dst_vram_off, pitch_px));
    w32(mmio, kRegDpSrcFrgdClr, fg_rgb & 0x00FFFFFFu);
    w32(mmio, kRegDpSrcBkgdClr, bg_rgb & 0x00FFFFFFu);
    w32(mmio, kRegDpWriteMask, 0xFFFFFFFFu);
    w32(mmio, kRegDpCntl, 3u); // DST_X_LEFT_TO_RIGHT | DST_Y_TOP_TO_BOTTOM
    w32(mmio, kRegDstYX, (y << 16) | (x & 0xFFFFu));
    w32(mmio, kRegDstHeightWidth, (h << 16) | (w & 0xFFFFu));

    const size_t total_words = (need_bytes + 3u) / 4u;
    const size_t full_words = need_bytes / 4u;
    const size_t rem_bytes = need_bytes & 3u;

    uint32_t fifo = 0u;
    for (size_t i = 0; i < total_words; ++i) {
        if (fifo == 0u) {
            for (uint32_t spin = 0; spin < 200000u; ++spin) {
                fifo = r32(mmio, kRegRbbmStatus) & kRbbmFifoMask;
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
        w32(mmio, reg, word);
        if (fifo > 0u) --fifo;
    }

    radeon_wait_idle_mmio(r);
    return true;
}

bool radeon_hw_clear_z16(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                         uint32_t w, uint32_t h, uint16_t z16) {
    if (w == 0u || h == 0u) return true;
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (pitch_px == 0u || pitch_px > 4096u || ((pitch_px * 2u) & 63u) != 0u || w > pitch_px || h > 4095u) return false;
    const uint64_t hw_pitch = radeon_hw_pitch_bytes(pitch_px, 2u);
    if (static_cast<uint64_t>(z_vram_off) + static_cast<uint64_t>(h) * hw_pitch > r->base.vram_bytes) {
        return false;
    }
    radeon_cp_flush_3d(r);
    radeon_invalidate_cache(r);
    radeon_emit_reg(r, kRegDpGuiMasterCntl,
        kGmcDstPitchOffCntl | kGmcDst16Bpp | kGmcBrushSolidColor |
        kGmcRop3PatCopy | kGmcClrCmpCntlDis | kGmcAuxClipDis);
    radeon_emit_reg(r, kRegDstPitchOffset, radeon_pitch_offset_bpp(r->mc_fb_base, z_vram_off, pitch_px, 2u));
    radeon_emit_reg(r, kRegDpWriteMask, 0xFFFFFFFFu);
    radeon_emit_reg(r, kRegDpBrushFrgdClr, static_cast<uint32_t>(z16));
    radeon_emit_reg(r, kRegDpCntl, 3u);
    radeon_emit_reg(r, kRegDstYX, 0u);
    radeon_emit_reg(r, kRegDstHeightWidth, (h << 16) | (w & 0xFFFFu));
    if (!r->cp_enabled) radeon_wait_idle(self);
    return true;
}

bool radeon_hw_clear_z24s8(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                           uint32_t w, uint32_t h, uint32_t z24_s8, uint32_t clear_mask) {
    if (w == 0u || h == 0u) return true;
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (pitch_px == 0u || pitch_px > 4096u || ((pitch_px * 4u) & 63u) != 0u || w > pitch_px || h > 4095u) return false;
    const uint64_t hw_pitch = radeon_hw_pitch_bytes(pitch_px, 4u);
    if (static_cast<uint64_t>(z_vram_off) + static_cast<uint64_t>(h) * hw_pitch > r->base.vram_bytes) {
        return false;
    }
    const uint32_t wmask = ((clear_mask & 1u) ? 0x00FFFFFFu : 0u) |
                           ((clear_mask & 2u) ? 0xFF000000u : 0u);
    if (wmask == 0u) return true;
    radeon_cp_flush_3d(r);
    radeon_invalidate_cache(r);
    radeon_emit_reg(r, kRegDpGuiMasterCntl,
        kGmcDstPitchOffCntl | kGmcDst32Bpp | kGmcBrushSolidColor |
        kGmcRop3PatCopy | kGmcClrCmpCntlDis | kGmcAuxClipDis);
    radeon_emit_reg(r, kRegDstPitchOffset, radeon_pitch_offset(r->mc_fb_base, z_vram_off, pitch_px));
    radeon_emit_reg(r, kRegDpWriteMask, wmask);
    radeon_emit_reg(r, kRegDpBrushFrgdClr, z24_s8);
    radeon_emit_reg(r, kRegDpCntl, 3u);
    radeon_emit_reg(r, kRegDstYX, 0u);
    radeon_emit_reg(r, kRegDstHeightWidth, (h << 16) | (w & 0xFFFFu));
    radeon_emit_reg(r, kRegDpWriteMask, 0xFFFFFFFFu);
    if (!r->cp_enabled) radeon_wait_idle(self);
    return true;
}

// --- KMS Modesetting & Scanout ---
bool radeon_hw_set_scanout(FbDev* self, uint32_t vram_off, bool vsync) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    radeon_cp_flush_3d(r);
    if (r->cp_enabled && r->cp_pending > 0u) {
        (void)radeon_cp_flush(r);
    }
    const uintptr_t mmio = r->mmio;
    if (vsync) {
        const uint32_t vact = r->base.height ? r->base.height : 768u;
        auto in_vblank = [&]() -> bool {
            if ((r32(mmio, kRegCrtcStatus) & 1u) != 0u) return true;
            const uint32_t cur_line = (r32(mmio, kRegCrtcVlineCrnt) >> 16) & 0x7FFu;
            return cur_line >= vact;
        };
        // Wait for leading edge of CRTC1 vertical blanking interval.
        for (uint32_t i = 0; i < 400000u && in_vblank(); ++i) {}
        for (uint32_t i = 0; i < 400000u && !in_vblank(); ++i) {}
    }
    w32(mmio, kRegCrtcOffsetCntl, 0u);
    w32(mmio, kRegCrtcOffset, vram_off & ~0x3Fu);
    r->scanout_vram_off = vram_off;
    return true;
}

bool radeon_hw_set_mode(FbDev* self, uint32_t width, uint32_t height, uint32_t bpp) {
    if (bpp != 32u) return false;
    auto* r = reinterpret_cast<RadeonDev*>(self);
    const VesaModeTiming* m = find_vesa_mode(width, height);
    if (!m) return false;
    const RadeonPllParams* pll = nullptr;
    for (const auto& cand : kRadeonPllTable) {
        if (cand.dotclk_khz == m->dotclk_khz) { pll = &cand; break; }
    }
    if (!pll) return false;

    const uint32_t pitch_px = (width + 15u) & ~15u; // 64-byte aligned scanline stride
    const size_t fb_bytes = static_cast<size_t>(pitch_px) * 4u * height;
    if (fb_bytes > r->base.vram_bytes) return false;

    radeon_wait_idle(self);

    // 1. Blank CRTC1 display output while reprogramming timing & pixel PLL.
    w32(r->mmio, kRegCrtcExtCntl, kCrtcVgaAtiLinear | kCrtcXcrtCntEn | (1u << 8));

    // 2. Program CRTC1 horizontal & vertical VESA timings.
    const uint32_t hsync_wid = m->h_sync_end - m->h_sync_start;
    const uint32_t vsync_wid = m->v_sync_end - m->v_sync_start;
    const uint32_t hsync_pol = m->hsync_pos ? 0u : 1u;
    const uint32_t vsync_pol = m->vsync_pos ? 0u : 1u;
    const uint32_t h_total_disp = (((m->w / 8u) - 1u) << 16) | ((m->h_total / 8u) - 1u);
    const uint32_t h_sync = (hsync_pol << 23) | (((hsync_wid / 8u) & 0x3Fu) << 16) |
                            ((m->h_sync_start - 1u) & 0x1FFFu);
    const uint32_t v_total_disp = ((m->h - 1u) << 16) | (m->v_total - 1u);
    const uint32_t v_sync = (vsync_pol << 23) | ((vsync_wid & 0x1Fu) << 16) |
                            ((m->v_sync_start - 1u) & 0x0FFFu);

    w32(r->mmio, kRegCrtcHTotalDisp, h_total_disp);
    w32(r->mmio, kRegCrtcHSyncStrtWid, h_sync);
    w32(r->mmio, kRegCrtcVTotalDisp, v_total_disp);
    w32(r->mmio, kRegCrtcVSyncStrtWid, v_sync);
    w32(r->mmio, kRegOvrClr, 0u);
    w32(r->mmio, kRegOvrWidLeftRight, 0u);
    w32(r->mmio, kRegOvrWidTopBottom, 0u);
    w32(r->mmio, kRegDisplayBaseAddr, r->mc_fb_base);
    w32(r->mmio, kRegCrtcOffset, 0u);
    w32(r->mmio, kRegCrtcOffsetCntl, 0u);
    const uint32_t pitch_chars = pitch_px / 8u;
    w32(r->mmio, kRegCrtcPitch, (pitch_chars << 16) | pitch_chars);

    // 3. Configure linear aperture endianness (auto-swap 32bpp on big-endian hosts).
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    w32(r->mmio, kRegSurfaceCntl, 1u << 21); // NONSURF_AP0_SWP_32BPP
#else
    w32(r->mmio, kRegSurfaceCntl, 0u);
#endif

    // 4. Program Primary Pixel PLL (PPLL_DIV_3) for target VESA dot clock.
    w_pll(r->mmio, kPllVclkEcpCntl, (r_pll(r->mmio, kPllVclkEcpCntl) & ~3u) | 0u); // CPU clock during switch
    w_pll(r->mmio, kPllPpllCntl, r_pll(r->mmio, kPllPpllCntl) | kPpllReset | kPpllAtomicUpdateEn | kPpllVgaAtomicUpdateEn);
    w_pll(r->mmio, kPllPpllRefDiv, (r_pll(r->mmio, kPllPpllRefDiv) & ~0x3FFu) | (pll->ref_div & 0x3FFu));
    w_pll(r->mmio, kPllPpllDiv3, (pll->fb_div & 0x7FFu) | ((pll->post_code & 0x7u) << 16));
    w_pll(r->mmio, kPllHTotalCntl, 0u);
    w32(r->mmio, kRegClockCntlIndex, (r32(r->mmio, kRegClockCntlIndex) & ~0x300u) | kPllDivSel3);
    w_pll(r->mmio, kPllPpllCntl, r_pll(r->mmio, kPllPpllCntl) & ~(kPpllReset | kPpllSleep));
    spin_delay(20000u);
    rad_mb();
    w_pll(r->mmio, kPllVclkEcpCntl, (r_pll(r->mmio, kPllVclkEcpCntl) & ~3u) | 3u); // VCLK_SRC_PPLL_CLK

    // 5. Program 8-bit linear RAMDAC gamma palette (256 entries) & enable primary CRT DAC.
    w32(r->mmio, kRegDacCntl, kDac8BitEn | kDacVgaAdrEn | kDacMaskAll);
    w32(r->mmio, kRegPaletteIndex, 0u);
    for (uint32_t i = 0; i < 256u; ++i) {
        w32(r->mmio, kRegPaletteData, (i << 16) | (i << 8) | i);
    }

    // 6. Enable CRTC1 32bpp xRGB8888 native mode and unblank CRT output.
    uint32_t gen = kCrtcPixWidth32 | kCrtcExtDispEn | kCrtcEn;
    if (r->cursor_visible) gen |= kCrtcCurEn;
    w32(r->mmio, kRegCrtcGenCntl, gen);
    w32(r->mmio, kRegCrtcExtCntl, kCrtcVgaAtiLinear | kCrtcXcrtCntEn | kCrtcCrtOn);

    r->base.width    = width;
    r->base.height   = height;
    r->base.pitch    = pitch_px * 4u;
    r->base.bpp      = 32u;
    r->base.fb_bytes = fb_bytes;
    r->scanout_vram_off = 0u;
    radeon_invalidate_cache(r);
    radeon_init_2d(r);
    (void)radeon_hw_fill_rect(self, 0u, pitch_px, 0u, 0u, width, height, 0x00000000u);
    radeon_wait_idle(self);
    return true;
}

// --- Hardware Mouse Cursor (64x64 2bpp AND/XOR) ---
bool radeon_hw_cursor_set(FbDev* self, const uint32_t* argb64x64, uint32_t hot_x, uint32_t hot_y) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (!argb64x64 || !r->base.pixels || r->base.vram_bytes < 16384u) return false;
    const uint32_t cur_off = static_cast<uint32_t>((r->base.vram_bytes - 4096u) & ~0xFFFu);
    uint8_t enc[1024];
    abi::cursor::encode_2bpp_and_xor_lsb(argb64x64, enc);
    auto* dst = reinterpret_cast<volatile uint8_t*>(r->base.pixels) + cur_off;
    for (size_t i = 0; i < sizeof(enc); ++i) dst[i] = enc[i];
    rad_mb();

    w32(r->mmio, kRegCurClr0, 0x00000000u);
    w32(r->mmio, kRegCurClr1, 0x00FFFFFFu);
    w32(r->mmio, kRegCurOffset, cur_off);
    r->cursor_vram_off = cur_off;
    r->cursor_hot_x = hot_x < 64u ? hot_x : 0u;
    r->cursor_hot_y = hot_y < 64u ? hot_y : 0u;
    r->cursor_ready = true;
    return true;
}

bool radeon_hw_cursor_move(FbDev* self, int32_t x, int32_t y, bool visible) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (!r->cursor_ready) return false;
    int32_t px = x - static_cast<int32_t>(r->cursor_hot_x);
    int32_t py = y - static_cast<int32_t>(r->cursor_hot_y);
    uint32_t ox = 0, oy = 0;
    if (px < 0) { ox = static_cast<uint32_t>(-px < 64 ? -px : 63); px = 0; }
    if (py < 0) { oy = static_cast<uint32_t>(-py < 64 ? -py : 63); py = 0; }

    w32(r->mmio, kRegCurOffset, r->cursor_vram_off | (1u << 31)); // Lock cursor during pos update
    w32(r->mmio, kRegCurHorzVertOff, (ox << 16) | oy);
    w32(r->mmio, kRegCurHorzVertPosn, (static_cast<uint32_t>(px) << 16) | static_cast<uint32_t>(py));
    w32(r->mmio, kRegCurOffset, r->cursor_vram_off);

    uint32_t gen = r32(r->mmio, kRegCrtcGenCntl);
    if (visible) gen |= kCrtcCurEn;
    else gen &= ~kCrtcCurEn;
    w32(r->mmio, kRegCrtcGenCntl, gen);
    r->cursor_visible = visible;
    return true;
}

// --- 3D Pipeline Helpers & State Hooks ---
inline uint32_t rad_log2(uint32_t v) {
    uint32_t l = 0;
    while (v > 1u) { v >>= 1; ++l; }
    return l;
}

// Map ABI compare function (0=NEVER, 1=LESS, 2=EQUAL, 3=LEQUAL, 4=GREATER, 5=NOTEQUAL, 6=GEQUAL, 7=ALWAYS)
// to R100 hardware test code (0=NEVER, 1=LESS, 2=LEQUAL, 3=EQUAL, 4=GEQUAL, 5=GREATER, 6=NEQUAL, 7=ALWAYS).
inline uint32_t rad_map_cmp_func(uint32_t abi_func) {
    static constexpr uint32_t kMap[8] = { 0u, 1u, 3u, 2u, 5u, 6u, 4u, 7u };
    return kMap[abi_func & 7u];
}

inline uint32_t rad_depth_func(uint32_t sf) {
    if ((sf & abi::k3dStateDepthAlways) != 0u) return 7u; // ALWAYS
    if ((sf & abi::k3dStateDepthGeq) != 0u)    return 4u; // GEQUAL
    if ((sf & abi::k3dStateDepthGt) != 0u)     return 5u; // GREATER
    if ((sf & abi::k3dStateDepthEq) != 0u)     return 3u; // EQUAL
    if ((sf & abi::k3dStateDepthNeq) != 0u)    return 6u; // NEQUAL
    if ((sf & abi::k3dStateDepthLeq) != 0u)    return 2u; // LEQUAL
    return 1u;                                            // LESS
}

void radeon_hw_set_3d_state(FbDev* self, uint32_t state_flags,
                            uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    r->state_flags = state_flags;
    r->sc_x = sx; r->sc_y = sy; r->sc_w = sw; r->sc_h = sh;
}

void radeon_hw_set_alpha_func(FbDev* self, uint32_t func, uint8_t ref8) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    r->alpha_func = func & 7u;
    r->alpha_ref  = ref8;
}

void radeon_hw_set_fog(FbDev* self, bool enabled, uint32_t rgb) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    r->fog_enabled = enabled;
    r->fog_rgb     = rgb & 0x00FFFFFFu;
}

void radeon_hw_set_stencil(FbDev* self, uint32_t func, uint8_t ref, uint8_t mask, uint8_t writemask,
                           uint32_t sfail, uint32_t zfail, uint32_t zpass) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    r->stencil_func      = func & 7u;
    r->stencil_ref       = ref;
    r->stencil_mask      = mask;
    r->stencil_writemask = writemask;
    r->stencil_sfail     = (sfail <= 5u) ? sfail : 0u;
    r->stencil_zfail     = (zfail <= 5u) ? zfail : 0u;
    r->stencil_zpass     = (zpass <= 5u) ? zpass : 0u;
}

void radeon_hw_set_z_format(FbDev* self, bool z24s8) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    r->z_is_24s8 = z24s8;
}

void radeon_hw_set_tex_meta(FbDev* self, uint32_t unit, uint8_t fmt,
                            uint8_t mip_levels, const uint32_t mip_off[4]) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (unit >= 2u) return;
    RadeonTexMeta& tm = r->tex_meta[unit];
    tm.fmt = fmt;
    tm.mip_levels = (mip_levels >= 1u && mip_levels <= 5u) ? mip_levels : 1u;
    for (uint32_t i = 0; i < 4u; ++i) {
        tm.mip_off[i] = mip_off ? mip_off[i] : 0u;
    }
}

void radeon_setup_tmu(RadeonDev* r, uint32_t unit,
                      uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                      bool filter_lin, bool clamp_u, bool clamp_v,
                      bool mirror_u, bool mirror_v, bool mip_en) {
    const RadeonTexMeta& tm = r->tex_meta[unit & 1u];
    const bool is_pot = (tex_w > 0u) && (tex_h > 0u) &&
                        ((tex_w & (tex_w - 1u)) == 0u) && ((tex_h & (tex_h - 1u)) == 0u);
    const bool use_mip = mip_en && is_pot && (tm.mip_levels > 1u);

    uint32_t txfmt = 0u;
    uint32_t bpp_bytes = 4u;
    switch (tm.fmt) {
        case 1u: txfmt = 4u;               bpp_bytes = 2u; break; // RGB565
        case 2u: txfmt = 5u | (1u << 6);   bpp_bytes = 2u; break; // ARGB4444 | ALPHA_IN_MAP
        case 3u: txfmt = 3u | (1u << 6);   bpp_bytes = 2u; break; // ARGB1555 | ALPHA_IN_MAP
        default: txfmt = 6u | (1u << 6);   bpp_bytes = 4u; break; // ARGB8888 | ALPHA_IN_MAP
    }
    const uint32_t lw = rad_log2(tex_w) & 0xFu;
    const uint32_t lh = rad_log2(tex_h) & 0xFu;
    txfmt |= (lw << 8) | (lh << 12) | (lw << 16) | (lh << 20);
    if (!is_pot) txfmt |= (1u << 7); // TXFORMAT_NON_POWER2
    txfmt |= ((unit & 1u) << 24);    // ST_ROUTE_STQ0 / ST_ROUTE_STQ1

    uint32_t txfilt = filter_lin ? 1u : 0u; // MAG_FILTER
    if (use_mip) {
        txfilt |= filter_lin ? (7u << 1) : (2u << 1); // LINEAR_MIP_LINEAR : NEAREST_MIP_NEAREST
        txfilt |= ((static_cast<uint32_t>(tm.mip_levels - 1u) & 0xFu) << 16);
    } else {
        txfilt |= filter_lin ? (1u << 1) : (0u << 1); // MIN_FILTER_LINEAR : NEAREST
    }
    if (clamp_u)       txfilt |= (2u << 6); // CLAMP_S_CLAMP_LAST
    else if (mirror_u) txfilt |= (1u << 6); // CLAMP_S_MIRROR
    if (clamp_v)       txfilt |= (2u << 9); // CLAMP_T_CLAMP_LAST
    else if (mirror_v) txfilt |= (1u << 9); // CLAMP_T_MIRROR

    const uint32_t row_bytes = tex_w * bpp_bytes;
    const uint32_t txpitch = (row_bytes >= 32u) ? (row_bytes - 32u) : 0u;
    const uint32_t txsize = (((tex_h - 1u) & 0x7FFu) << 16) | ((tex_w - 1u) & 0x7FFu);
    const uint32_t txoff = (r->mc_fb_base + tex_vram_off) & ~0x1Fu;

    if (unit == 0u) {
        radeon_set_reg(r, r->last_txfilter[0], kRegPpTxFilter0, txfilt);
        radeon_set_reg(r, r->last_txformat[0], kRegPpTxFormat0, txfmt);
        radeon_set_reg(r, r->last_txoffset[0], kRegPpTxOffset0, txoff);
        radeon_set_reg(r, r->last_txsize[0],   kRegPpTexSize0,  txsize);
        radeon_set_reg(r, r->last_txpitch[0],  kRegPpTexPitch0, txpitch);
    } else {
        radeon_set_reg(r, r->last_txfilter[1], kRegPpTxFilter1, txfilt);
        radeon_set_reg(r, r->last_txformat[1], kRegPpTxFormat1, txfmt);
        radeon_set_reg(r, r->last_txoffset[1], kRegPpTxOffset1, txoff);
        radeon_set_reg(r, r->last_txsize[1],   kRegPpTexSize1,  txsize);
        radeon_set_reg(r, r->last_txpitch[1],  kRegPpTexPitch1, txpitch);
    }
}

void radeon_setup_3d_target(RadeonDev* r, uint32_t dst_vram_off, uint32_t pitch_px,
                            uint32_t z_vram_off, bool z_write, uint32_t num_tmus) {
    const uint32_t st = r->state_flags;
    const bool blend_on = (st & (abi::k3dStateBlend | abi::k3dStateBlendAdd |
                                 abi::k3dStateBlendMul | abi::k3dStateBlendMul2x |
                                 abi::k3dStateBlendSrcCol | abi::k3dStateBlendDstA)) != 0u;
    const bool z_on = (z_vram_off != 0xFFFFFFFFu) && ((st & abi::k3dStateDepthTest) != 0u || z_write);
    const bool stencil_on = (z_vram_off != 0xFFFFFFFFu) && r->z_is_24s8 &&
                            ((st & abi::k3dStateStencilTest) != 0u);
    const bool alpha_on = (st & abi::k3dStateAlphaTest) != 0u;
    const bool sc_on = ((st & abi::k3dStateScissor) != 0u) && r->sc_w > 0u && r->sc_h > 0u;

    uint32_t rb_cntl = kRb3dColorArgb8888;
    if (z_on || stencil_on) rb_cntl |= kRb3dZEn;
    if (stencil_on)         rb_cntl |= kRb3dStencilEn;
    if (blend_on)           rb_cntl |= kRb3dAlphaBlendEn;

    uint32_t zst = r->z_is_24s8 ? kZFmt24S8 : kZFmt16;
    if (z_on) {
        const uint32_t zfunc = ((st & abi::k3dStateDepthTest) != 0u) ? rad_depth_func(st) : 7u; // ALWAYS
        zst |= (zfunc << 4);
        if (z_write) zst |= kZWriteEn;
    } else {
        zst |= (7u << 4); // Z_TEST_ALWAYS when depth test is disabled
    }
    if (stencil_on) {
        zst |= (rad_map_cmp_func(r->stencil_func) << 12) |
               (r->stencil_sfail << 16) |
               (r->stencil_zpass << 20) |
               (r->stencil_zfail << 24);
    }

    // GL blend factors in R100 RB3D_BLENDCNTL use bit 5 = 1 (32 + GL factor).
    uint32_t bcntl = (33u << 16) | (32u << 24); // ONE / ZERO
    if (blend_on) {
        if ((st & abi::k3dStateBlendMul2x) != 0u) {
            bcntl = (36u << 16) | (34u << 24);     // DST_COLOR / SRC_COLOR (2x overbright)
        } else if ((st & abi::k3dStateBlendMul) != 0u) {
            bcntl = (36u << 16) | (32u << 24);     // DST_COLOR / ZERO
        } else if ((st & abi::k3dStateBlendSrcCol) != 0u) {
            bcntl = (37u << 16) | (35u << 24);     // ONE_MINUS_DST_COLOR / ONE_MINUS_SRC_COLOR
        } else if ((st & abi::k3dStateBlendDstA) != 0u) {
            bcntl = (40u << 16) | (41u << 24);     // DST_ALPHA / ONE_MINUS_DST_ALPHA
        } else if ((st & abi::k3dStateBlendAdd) != 0u) {
            bcntl = (33u << 16) | (33u << 24);     // ONE / ONE
        } else {
            bcntl = (38u << 16) | (39u << 24);     // SRC_ALPHA / ONE_MINUS_SRC_ALPHA
        }
    }

    uint32_t pp_cntl = kPpTexBlend0En;
    if (num_tmus >= 1u) pp_cntl |= kPpTex0En;
    if (num_tmus >= 2u) pp_cntl |= kPpTex1En | kPpTexBlend1En;
    if (sc_on)          pp_cntl |= kPpScissorEn;
    if (alpha_on)       pp_cntl |= kPpAlphaTestEn;
    if (r->fog_enabled) pp_cntl |= kPpFogEn;
    if ((st & abi::k3dStateColorSum) != 0u) pp_cntl |= kPpSpecularEn;

    const uint32_t pp_misc = static_cast<uint32_t>(r->alpha_ref) |
                             (alpha_on ? (rad_map_cmp_func(r->alpha_func) << 8) : (7u << 8));

    const uint32_t sx = sc_on ? r->sc_x : 0u;
    const uint32_t sy = sc_on ? r->sc_y : 0u;
    const uint32_t sw = sc_on ? r->sc_w : (r->base.width ? r->base.width : 1024u);
    const uint32_t sh = sc_on ? r->sc_h : (r->base.height ? r->base.height : 768u);

    radeon_set_reg(r, r->last_rb3d_cntl, kRegRb3dCntl, rb_cntl);
    radeon_set_reg(r, r->last_dst_off,   kRegRb3dColorOffset, (r->mc_fb_base + dst_vram_off) & ~0x1Fu);
    radeon_set_reg(r, r->last_dst_pitch, kRegRb3dColorPitch, pitch_px);
    if (z_on || stencil_on) {
        radeon_set_reg(r, r->last_z_off,   kRegRb3dDepthOffset, (r->mc_fb_base + z_vram_off) & ~0x1Fu);
        radeon_set_reg(r, r->last_z_pitch, kRegRb3dDepthPitch, pitch_px);
    }
    radeon_set_reg(r, r->last_zstencil, kRegRb3dZStencilCntl, zst);
    if (stencil_on) {
        const uint32_t srm = static_cast<uint32_t>(r->stencil_ref) |
                             (static_cast<uint32_t>(r->stencil_mask) << 8) |
                             (static_cast<uint32_t>(r->stencil_writemask) << 16);
        radeon_set_reg(r, r->last_stencilref, kRegRb3dStencilRefMsk, srm);
    }
    radeon_set_reg(r, r->last_blendcntl, kRegRb3dBlendCntl, bcntl);
    if (!r->reg_cache_valid) {
        radeon_emit_reg(r, kRegWaitUntil, (1u << 16) | (1u << 17)); // WAIT_2D_IDLECLEAN | WAIT_3D_IDLECLEAN
        radeon_emit_reg(r, kRegRb3dDstCacheMode, 0u);
        radeon_emit_reg(r, kRegRb3dPlaneMask, 0xFFFFFFFFu);
        radeon_emit_reg(r, kRegRb3dRopCntl, 0x00000C00u); // ROP_COPY
        radeon_emit_reg(r, kRegReMisc, 0u);
        radeon_emit_reg(r, kRegReAuxScissorCntl, 0u);
        radeon_emit_reg(r, kRegSeVportXScale, f2u(1.0f));
        radeon_emit_reg(r, kRegSeVportXOffset, f2u(0.0f));
        radeon_emit_reg(r, kRegSeVportYScale, f2u(1.0f));
        radeon_emit_reg(r, kRegSeVportYOffset, f2u(0.0f));
        radeon_emit_reg(r, kRegSeVportZScale, f2u(1.0f));
        radeon_emit_reg(r, kRegSeVportZOffset, f2u(0.0f));
        radeon_emit_reg(r, kRegSeZBiasFactor, 0u);
        radeon_emit_reg(r, kRegSeZBiasConstant, 0u);
        radeon_emit_reg(r, kRegSeCoordFmt, 0u);
        radeon_emit_reg(r, kRegSeCntlStatus, kSeTclBypass);
    }
    radeon_set_reg(r, r->last_pp_misc, kRegPpMisc, pp_misc);
    if (r->fog_enabled) {
        radeon_set_reg(r, r->last_pp_fog, kRegPpFogColor, (r->fog_rgb & 0x00FFFFFFu) | kFogUseSpecAlpha);
    }
    const uint32_t sx1 = sx + sw - 1u;
    const uint32_t sy1 = sy + sh - 1u;
    radeon_set_reg(r, r->last_re_tl,   kRegReTopLeft, (sy << 16) | (sx & 0xFFFFu));
    radeon_set_reg(r, r->last_re_wh,   kRegReWidthHeight, ((sy1 & 0xFFFFu) << 16) | (sx1 & 0xFFFFu));
    radeon_set_reg(r, r->last_se_cntl, kRegSeCntl, kSeCntlDefault);
    radeon_set_reg(r, r->last_pp_cntl, kRegPpCntl, pp_cntl);

    if (num_tmus == 0u) {
        // Untextured Gouraud: pass diffuse color & alpha straight through stage 0.
        radeon_set_reg(r, r->last_txcblend[0], kRegPpTxCBlend0, (kCArgDiffuseColor << 10) | kBlendCtlAdd | kScale1x | kClampTx);
        radeon_set_reg(r, r->last_txablend[0], kRegPpTxABlend0, (kAArgDiffuseAlpha << 8)  | kBlendCtlAdd | kScale1x | kClampTx);
    }
    r->reg_cache_valid = true;
}

void radeon_setup_stage0_blend(RadeonDev* r) {
    const uint32_t st = r->state_flags;
    uint32_t cblend0;
    if ((st & abi::k3dStateTexAdd) != 0u) {
        // 1.0 * T0_COLOR + DIFFUSE_COLOR (using COMP(ZERO) = 1.0)
        cblend0 = kCArgZero | kCCompArgA | (kCArgT0Color << 5) | (kCArgDiffuseColor << 10) |
                  kBlendCtlAdd | kScale1x | kClampTx;
    } else {
        const uint32_t scale = ((st & abi::k3dStateTexMod2x) != 0u) ? kScale2x : kScale1x;
        cblend0 = kCArgDiffuseColor | (kCArgT0Color << 5) | (kCArgZero << 10) |
                  kBlendCtlAdd | scale | kClampTx;
    }
    const uint32_t ablend0 = kAArgDiffuseAlpha | (kAArgT0Alpha << 4) | (kAArgZero << 8) |
                             kBlendCtlAdd | kScale1x | kClampTx;
    radeon_set_reg(r, r->last_txcblend[0], kRegPpTxCBlend0, cblend0);
    radeon_set_reg(r, r->last_txablend[0], kRegPpTxABlend0, ablend0);
}

void radeon_setup_stage1_blend(RadeonDev* r, uint32_t tex1_flags) {
    uint32_t cblend1;
    uint32_t ablend1;
    if ((tex1_flags & abi::kDualTex1Decal) != 0u) {
        // GL_DECAL: T1_ALPHA * T1_COLOR + (1 - T1_ALPHA) * CURRENT_COLOR
        cblend1 = kCArgT1Alpha | (kCArgCurrentColor << 5) | (kCArgT1Color << 10) |
                  kBlendCtlBlend | kScale1x | kClampTx;
        ablend1 = (kAArgCurrentAlpha << 8) | kBlendCtlAdd | kScale1x | kClampTx;
    } else if ((tex1_flags & abi::kDualTex1Add) != 0u) {
        // GL_ADD: 1.0 * T1_COLOR + CURRENT_COLOR
        cblend1 = kCArgZero | kCCompArgA | (kCArgT1Color << 5) | (kCArgCurrentColor << 10) |
                  kBlendCtlAdd | kScale1x | kClampTx;
        ablend1 = (kAArgCurrentAlpha << 8) | kBlendCtlAdd | kScale1x | kClampTx;
    } else {
        // GL_MODULATE (1x or 2x overbright lightmap)
        const uint32_t scale = ((tex1_flags & abi::kDualTex1Mod2x) != 0u) ? kScale2x : kScale1x;
        cblend1 = kCArgCurrentColor | (kCArgT1Color << 5) | (kCArgZero << 10) |
                  kBlendCtlAdd | scale | kClampTx;
        ablend1 = kAArgCurrentAlpha | (kAArgT1Alpha << 4) | (kAArgZero << 8) |
                  kBlendCtlAdd | kScale1x | kClampTx;
    }
    radeon_set_reg(r, r->last_txcblend[1], kRegPpTxCBlend1, cblend1);
    radeon_set_reg(r, r->last_txablend[1], kRegPpTxABlend1, ablend1);
}

void radeon_emit_immd_tris(RadeonDev* r, uint32_t vtx_fmt, uint32_t num_verts,
                           const uint32_t* dwords, uint32_t total_dwords) {
    const uint32_t vf_cntl = (num_verts << 16) | kVfRadeonMode | kVfPrimWalkRing | kVfPrimTypeTriList;
    if (r->cp_enabled) {
        const uint32_t payload = 2u + total_dwords;
        radeon_cp_reserve(r, 1u + payload);
        if (r->cp_enabled) {
            radeon_cp_push_raw(r, pm4_type3(kCpOpDrawImmd, payload));
            radeon_cp_push_raw(r, vtx_fmt);
            radeon_cp_push_raw(r, vf_cntl);
            for (uint32_t i = 0; i < total_dwords; ++i) {
                radeon_cp_push_raw(r, dwords[i]);
            }
            return;
        }
    }

    // MMIO FIFO fallback via SE_PORT_DATA0
    const uintptr_t mmio = r->mmio;
    radeon_wait_fifo(mmio, 2u);
    w32(mmio, kRegSeVtxFmt, vtx_fmt);
    w32(mmio, kRegSeVfCntl, vf_cntl);
    uint32_t i = 0u;
    while (i < total_dwords) {
        const uint32_t chunk = (total_dwords - i > 32u) ? 32u : (total_dwords - i);
        radeon_wait_fifo(mmio, chunk);
        for (uint32_t k = 0; k < chunk; ++k) {
            w32(mmio, kRegSePortData0, dwords[i + k]);
        }
        i += chunk;
    }
}

void radeon_finish_3d_draw(RadeonDev* r) {
    if (r->cp_enabled) {
        r->cp_3d_dirty = true;
    } else {
        radeon_wait_idle_mmio(r);
    }
}

// --- 3D Draw Hooks ---
bool radeon_hw_draw_gouraud_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                uint32_t z_vram_off, bool z_write,
                                int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0,
                                int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1,
                                int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (pitch_px == 0u || pitch_px > 4096u || dst_vram_off >= r->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= r->base.vram_bytes) return false;
    radeon_setup_3d_target(r, dst_vram_off, pitch_px, z_vram_off, z_write, 0u);

    constexpr uint32_t kFmt = kVtxFmtXY | kVtxFmtZ | kVtxFmtW0 | kVtxFmtPkColor | kVtxFmtPkSpec;
    uint32_t buf[3u * 6u];
    uint32_t* p = buf;
    auto pack_v = [&](int32_t vx, int32_t vy, int32_t vz, uint32_t argb) {
        const float zf = static_cast<float>(vz < 0 ? 0 : (vz > 65535 ? 65535 : vz)) * (1.0f / 65535.0f);
        *p++ = f2u(static_cast<float>(vx));
        *p++ = f2u(static_cast<float>(vy));
        *p++ = f2u(zf);
        *p++ = f2u(1.0f);
        *p++ = (argb & 0xFF000000u) ? argb : (0xFF000000u | argb);
        *p++ = 0xFF000000u; // fog = 1.0 (no fog), specular = 0
    };
    pack_v(x0, y0, z0, rgb0);
    pack_v(x1, y1, z1, rgb1);
    pack_v(x2, y2, z2, rgb2);

    radeon_emit_immd_tris(r, kFmt, 3u, buf, 18u);
    radeon_finish_3d_draw(r);
    return true;
}

bool radeon_hw_draw_tex_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                            uint32_t z_vram_off, bool z_write,
                            uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                            int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0, int32_t u0, int32_t v0, int32_t q0,
                            int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1, int32_t u1, int32_t v1, int32_t q1,
                            int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2, int32_t u2, int32_t v2, int32_t q2) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (tex_w == 0u || tex_h == 0u || tex_w > 2048u || tex_h > 2048u) return false;
    if (pitch_px == 0u || pitch_px > 4096u || dst_vram_off >= r->base.vram_bytes ||
        tex_vram_off >= r->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= r->base.vram_bytes) return false;

    const uint32_t st = r->state_flags;
    radeon_setup_3d_target(r, dst_vram_off, pitch_px, z_vram_off, z_write, 1u);
    radeon_setup_tmu(r, 0u, tex_vram_off, tex_w, tex_h,
                     (st & abi::k3dStateTexFilterLin) != 0u,
                     (st & abi::k3dStateTexClampU) != 0u,
                     (st & abi::k3dStateTexClampV) != 0u,
                     (st & abi::k3dStateTexMirrorU) != 0u,
                     (st & abi::k3dStateTexMirrorV) != 0u,
                     (st & abi::k3dStateTexMipmap) != 0u);
    radeon_setup_stage0_blend(r);

    constexpr uint32_t kFmt = kVtxFmtXY | kVtxFmtZ | kVtxFmtW0 | kVtxFmtPkColor | kVtxFmtPkSpec | kVtxFmtST0;
    const float inv_65536 = 1.0f / 65536.0f;
    uint32_t buf[3u * 8u];
    uint32_t* p = buf;
    auto pack_tv = [&](int32_t vx, int32_t vy, int32_t vz, uint32_t argb, int32_t u, int32_t v, int32_t q) {
        const float zf = static_cast<float>(vz < 0 ? 0 : (vz > 65535 ? 65535 : vz)) * (1.0f / 65535.0f);
        const float wf = (q > 0) ? (static_cast<float>(q) * inv_65536) : 1.0f;
        *p++ = f2u(static_cast<float>(vx));
        *p++ = f2u(static_cast<float>(vy));
        *p++ = f2u(zf);
        *p++ = f2u(wf);
        *p++ = (argb & 0xFF000000u) ? argb : (0xFF000000u | argb);
        *p++ = 0xFF000000u;
        *p++ = f2u(static_cast<float>(u) * inv_65536);
        *p++ = f2u(static_cast<float>(v) * inv_65536);
    };
    pack_tv(x0, y0, z0, rgb0, u0, v0, q0);
    pack_tv(x1, y1, z1, rgb1, u1, v1, q1);
    pack_tv(x2, y2, z2, rgb2, u2, v2, q2);

    radeon_emit_immd_tris(r, kFmt, 3u, buf, 24u);
    radeon_finish_3d_draw(r);
    return true;
}

bool radeon_hw_draw_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                             uint32_t z_vram_off, bool z_write,
                             uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                             const abi::GpuTexVertex3dZ* verts, uint32_t tri_count) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (!verts || tri_count == 0u || tex_w == 0u || tex_h == 0u || tex_w > 2048u || tex_h > 2048u) return false;
    if (pitch_px == 0u || pitch_px > 4096u || dst_vram_off >= r->base.vram_bytes ||
        tex_vram_off >= r->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= r->base.vram_bytes) return false;

    const uint32_t st = r->state_flags;
    radeon_setup_3d_target(r, dst_vram_off, pitch_px, z_vram_off, z_write, 1u);
    radeon_setup_tmu(r, 0u, tex_vram_off, tex_w, tex_h,
                     (st & abi::k3dStateTexFilterLin) != 0u,
                     (st & abi::k3dStateTexClampU) != 0u,
                     (st & abi::k3dStateTexClampV) != 0u,
                     (st & abi::k3dStateTexMirrorU) != 0u,
                     (st & abi::k3dStateTexMirrorV) != 0u,
                     (st & abi::k3dStateTexMipmap) != 0u);
    radeon_setup_stage0_blend(r);

    constexpr uint32_t kFmt = kVtxFmtXY | kVtxFmtZ | kVtxFmtW0 | kVtxFmtPkColor | kVtxFmtPkSpec | kVtxFmtST0;
    constexpr uint32_t kMaxBatchTris = 32u;
    uint32_t buf[kMaxBatchTris * 3u * 8u];
    const float inv_65535 = 1.0f / 65535.0f;
    const float inv_65536 = 1.0f / 65536.0f;

    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > kMaxBatchTris) ? kMaxBatchTris : (tri_count - done);
        const uint32_t nverts = batch * 3u;
        uint32_t* p = buf;
        const abi::GpuTexVertex3dZ* src = verts + done * 3u;
        for (uint32_t i = 0; i < nverts; ++i) {
            const auto& v = src[i];
            const float zf = static_cast<float>(v.z < 0 ? 0 : (v.z > 65535 ? 65535 : v.z)) * inv_65535;
            const float wf = (v.q > 0) ? (static_cast<float>(v.q) * inv_65536) : 1.0f;
            *p++ = f2u(static_cast<float>(v.x));
            *p++ = f2u(static_cast<float>(v.y));
            *p++ = f2u(zf);
            *p++ = f2u(wf);
            *p++ = (v.rgb & 0xFF000000u) ? v.rgb : (0xFF000000u | v.rgb);
            *p++ = 0xFF000000u;
            *p++ = f2u(static_cast<float>(v.u) * inv_65536);
            *p++ = f2u(static_cast<float>(v.v) * inv_65536);
        }
        radeon_emit_immd_tris(r, kFmt, nverts, buf, nverts * 8u);
        done += batch;
    }
    radeon_finish_3d_draw(r);
    return true;
}

bool radeon_hw_draw_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                               uint32_t z_vram_off, bool z_write,
                               uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                               const abi::GpuWarpVtx1F* verts, uint32_t tri_count) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (!verts || tri_count == 0u || tex_w == 0u || tex_h == 0u || tex_w > 2048u || tex_h > 2048u) return false;
    if (pitch_px == 0u || pitch_px > 4096u || dst_vram_off >= r->base.vram_bytes ||
        tex_vram_off >= r->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= r->base.vram_bytes) return false;

    const uint32_t st = r->state_flags;
    radeon_setup_3d_target(r, dst_vram_off, pitch_px, z_vram_off, z_write, 1u);
    radeon_setup_tmu(r, 0u, tex_vram_off, tex_w, tex_h,
                     (st & abi::k3dStateTexFilterLin) != 0u,
                     (st & abi::k3dStateTexClampU) != 0u,
                     (st & abi::k3dStateTexClampV) != 0u,
                     (st & abi::k3dStateTexMirrorU) != 0u,
                     (st & abi::k3dStateTexMirrorV) != 0u,
                     (st & abi::k3dStateTexMipmap) != 0u);
    radeon_setup_stage0_blend(r);

    // GpuWarpVtx1F layout (x, y, z, rhw, color, specular, u0, v0) matches SE_VTX_FMT 1-to-1!
    constexpr uint32_t kFmt = kVtxFmtXY | kVtxFmtZ | kVtxFmtW0 | kVtxFmtPkColor | kVtxFmtPkSpec | kVtxFmtST0;
    constexpr uint32_t kMaxBatchTris = 32u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > kMaxBatchTris) ? kMaxBatchTris : (tri_count - done);
        const uint32_t nverts = batch * 3u;
        const auto* raw = reinterpret_cast<const uint32_t*>(verts + done * 3u);
        radeon_emit_immd_tris(r, kFmt, nverts, raw, nverts * 8u);
        done += batch;
    }
    radeon_finish_3d_draw(r);
    return true;
}

bool radeon_hw_draw_dual_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                  uint32_t z_vram_off, bool z_write,
                                  uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                  uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                  uint32_t tex1_flags,
                                  const abi::GpuDualTexVertex3dZ* verts, uint32_t tri_count) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (!verts || tri_count == 0u) return false;
    if (tex0_w == 0u || tex0_h == 0u || tex0_w > 2048u || tex0_h > 2048u) return false;
    if (tex1_w == 0u || tex1_h == 0u || tex1_w > 2048u || tex1_h > 2048u) return false;
    if (pitch_px == 0u || pitch_px > 4096u || dst_vram_off >= r->base.vram_bytes ||
        tex0_vram_off >= r->base.vram_bytes || tex1_vram_off >= r->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= r->base.vram_bytes) return false;

    const uint32_t st = r->state_flags;
    radeon_setup_3d_target(r, dst_vram_off, pitch_px, z_vram_off, z_write, 2u);
    radeon_setup_tmu(r, 0u, tex0_vram_off, tex0_w, tex0_h,
                     (st & abi::k3dStateTexFilterLin) != 0u,
                     (st & abi::k3dStateTexClampU) != 0u,
                     (st & abi::k3dStateTexClampV) != 0u,
                     (st & abi::k3dStateTexMirrorU) != 0u,
                     (st & abi::k3dStateTexMirrorV) != 0u,
                     (st & abi::k3dStateTexMipmap) != 0u);
    radeon_setup_tmu(r, 1u, tex1_vram_off, tex1_w, tex1_h,
                     (tex1_flags & abi::kDualTex1FilterLin) != 0u,
                     (tex1_flags & abi::kDualTex1ClampU) != 0u,
                     (tex1_flags & abi::kDualTex1ClampV) != 0u,
                     false, false,
                     (tex1_flags & abi::kDualTex1Mipmap) != 0u);
    radeon_setup_stage0_blend(r);
    radeon_setup_stage1_blend(r, tex1_flags);

    constexpr uint32_t kFmt = kVtxFmtXY | kVtxFmtZ | kVtxFmtW0 | kVtxFmtPkColor | kVtxFmtPkSpec |
                              kVtxFmtST0 | kVtxFmtST1;
    constexpr uint32_t kMaxBatchTris = 24u;
    uint32_t buf[kMaxBatchTris * 3u * 10u];
    const float inv_65535 = 1.0f / 65535.0f;
    const float inv_65536 = 1.0f / 65536.0f;

    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > kMaxBatchTris) ? kMaxBatchTris : (tri_count - done);
        const uint32_t nverts = batch * 3u;
        uint32_t* p = buf;
        const abi::GpuDualTexVertex3dZ* src = verts + done * 3u;
        for (uint32_t i = 0; i < nverts; ++i) {
            const auto& v = src[i];
            const float zf = static_cast<float>(v.z < 0 ? 0 : (v.z > 65535 ? 65535 : v.z)) * inv_65535;
            const float wf = (v.q > 0) ? (static_cast<float>(v.q) * inv_65536) : 1.0f;
            *p++ = f2u(static_cast<float>(v.x));
            *p++ = f2u(static_cast<float>(v.y));
            *p++ = f2u(zf);
            *p++ = f2u(wf);
            *p++ = (v.rgb & 0xFF000000u) ? v.rgb : (0xFF000000u | v.rgb);
            *p++ = 0xFF000000u;
            *p++ = f2u(static_cast<float>(v.u0) * inv_65536);
            *p++ = f2u(static_cast<float>(v.v0) * inv_65536);
            *p++ = f2u(static_cast<float>(v.u1) * inv_65536);
            *p++ = f2u(static_cast<float>(v.v1) * inv_65536);
        }
        radeon_emit_immd_tris(r, kFmt, nverts, buf, nverts * 10u);
        done += batch;
    }
    radeon_finish_3d_draw(r);
    return true;
}

bool radeon_hw_draw_dual_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                    uint32_t z_vram_off, bool z_write,
                                    uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                    uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                    uint32_t tex1_flags,
                                    const abi::GpuWarpVtx2F* verts, uint32_t tri_count) {
    auto* r = reinterpret_cast<RadeonDev*>(self);
    if (!verts || tri_count == 0u) return false;
    if (tex0_w == 0u || tex0_h == 0u || tex0_w > 2048u || tex0_h > 2048u) return false;
    if (tex1_w == 0u || tex1_h == 0u || tex1_w > 2048u || tex1_h > 2048u) return false;
    if (pitch_px == 0u || pitch_px > 4096u || dst_vram_off >= r->base.vram_bytes ||
        tex0_vram_off >= r->base.vram_bytes || tex1_vram_off >= r->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= r->base.vram_bytes) return false;

    const uint32_t st = r->state_flags;
    radeon_setup_3d_target(r, dst_vram_off, pitch_px, z_vram_off, z_write, 2u);
    radeon_setup_tmu(r, 0u, tex0_vram_off, tex0_w, tex0_h,
                     (st & abi::k3dStateTexFilterLin) != 0u,
                     (st & abi::k3dStateTexClampU) != 0u,
                     (st & abi::k3dStateTexClampV) != 0u,
                     (st & abi::k3dStateTexMirrorU) != 0u,
                     (st & abi::k3dStateTexMirrorV) != 0u,
                     (st & abi::k3dStateTexMipmap) != 0u);
    radeon_setup_tmu(r, 1u, tex1_vram_off, tex1_w, tex1_h,
                     (tex1_flags & abi::kDualTex1FilterLin) != 0u,
                     (tex1_flags & abi::kDualTex1ClampU) != 0u,
                     (tex1_flags & abi::kDualTex1ClampV) != 0u,
                     false, false,
                     (tex1_flags & abi::kDualTex1Mipmap) != 0u);
    radeon_setup_stage0_blend(r);
    radeon_setup_stage1_blend(r, tex1_flags);

    // GpuWarpVtx2F layout (x, y, z, rhw, color, specular, u0, v0, u1, v1) matches SE_VTX_FMT 1-to-1!
    constexpr uint32_t kFmt = kVtxFmtXY | kVtxFmtZ | kVtxFmtW0 | kVtxFmtPkColor | kVtxFmtPkSpec |
                              kVtxFmtST0 | kVtxFmtST1;
    constexpr uint32_t kMaxBatchTris = 24u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > kMaxBatchTris) ? kMaxBatchTris : (tri_count - done);
        const uint32_t nverts = batch * 3u;
        const auto* raw = reinterpret_cast<const uint32_t*>(verts + done * 3u);
        radeon_emit_immd_tris(r, kFmt, nverts, raw, nverts * 10u);
        done += batch;
    }
    radeon_finish_3d_draw(r);
    return true;
}

} // namespace

FbDev* probe_ati_radeon_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.mmio_va == 0 || pinfo.mmio2_va == 0) return nullptr;

    RadeonDev& r = g_radeon;
    r = RadeonDev{};
    r.ring = &ring;
    r.mmio = static_cast<uintptr_t>(pinfo.mmio2_va);
    r.device_id = pinfo.device;
    r.irq = pinfo.irq;
    r.chipset = radeon_classify(pinfo.device);

    // Read internal memory controller framebuffer base (MC_FB_LOCATION[15:0] << 16) & VRAM size (up to 32 MiB).
    const uint32_t mc_loc = r32(r.mmio, kRegMcFbLocation);
    r.mc_fb_base = (mc_loc & 0xFFFFu) << 16;
    const uint32_t hw_mem = r32(r.mmio, kRegConfigMemSize);
    size_t vram = 32u * 1024u * 1024u;
    if (hw_mem >= 4u * 1024u * 1024u && hw_mem < vram) vram = hw_mem;
    if (pinfo.bar0_size != 0 && pinfo.bar0_size < vram) vram = pinfo.bar0_size;

    r.base.name        = radeon_chip_name(r.chipset);
    r.base.hw_present  = true;
    r.base.hw_2d_accel = true;
    r.base.hw_3d_accel = true;
    r.base.hw_warp1    = true;
    r.base.hw_dual_tex = true;
    r.base.hw_tex16    = true;
    r.base.hw_stencil  = true;
    r.base.hw_cursor   = true;
    r.base.pixels      = reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(pinfo.mmio_va));
    r.base.vram_bytes  = vram;

    r.base.hw_fill_rect          = radeon_hw_fill_rect;
    r.base.hw_blit_2d            = radeon_hw_blit_2d;
    r.base.hw_blit_mono1bpp      = radeon_hw_blit_mono1bpp;
    r.base.hw_set_mode           = radeon_hw_set_mode;
    r.base.hw_set_scanout        = radeon_hw_set_scanout;
    r.base.hw_wait_idle          = radeon_wait_idle;
    r.base.hw_clear_z16          = radeon_hw_clear_z16;
    r.base.hw_clear_z24s8        = radeon_hw_clear_z24s8;
    r.base.hw_draw_gouraud_tri   = radeon_hw_draw_gouraud_tri;
    r.base.hw_draw_tex_tri       = radeon_hw_draw_tex_tri;
    r.base.hw_draw_tex_tris      = radeon_hw_draw_tex_tris;
    r.base.hw_draw_tex_tris_f    = radeon_hw_draw_tex_tris_f;
    r.base.hw_draw_dual_tex_tris = radeon_hw_draw_dual_tex_tris;
    r.base.hw_draw_dual_tex_tris_f = radeon_hw_draw_dual_tex_tris_f;
    r.base.hw_set_3d_state       = radeon_hw_set_3d_state;
    r.base.hw_set_alpha_func     = radeon_hw_set_alpha_func;
    r.base.hw_set_fog            = radeon_hw_set_fog;
    r.base.hw_set_stencil        = radeon_hw_set_stencil;
    r.base.hw_set_z_format       = radeon_hw_set_z_format;
    r.base.hw_set_tex_meta       = radeon_hw_set_tex_meta;
    r.base.hw_cursor_set         = radeon_hw_cursor_set;
    r.base.hw_cursor_move        = radeon_hw_cursor_move;

    // Claim PCI IRQ for CP software-interrupt fence completion.
    if (pinfo.irq != 0u && pinfo.irq != 0xFFu) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 133)) == 0) {
            r.irq_claimed = true;
        }
    }

    // Allocate 16 KiB contiguous <4 GiB DMA memory for the CP bus-mastering ring buffer.
    // Activates automatically if CP microcode is already running; otherwise uses MMIO FIFO.
    uint64_t dma_pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, radeon_dma_va_base(), 16384u, 0, 132);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&dma_pa);
    if (usr::ring_call(ring, dma_sqe) == 0 && dma_pa != 0 && dma_pa + 16384u <= 0x100000000ULL) {
        r.cp_dma_va = radeon_dma_va_base();
        r.cp_dma_pa = static_cast<uint32_t>(dma_pa);
        auto* z = reinterpret_cast<uint8_t*>(r.cp_dma_va);
        for (size_t i = 0; i < 16384u; ++i) z[i] = 0;
        const uint32_t csq_cntl = r32(r.mmio, kRegCpCsqCntl);
        if ((csq_cntl & 0xF0000000u) != 0u) {
            r.cp_csq_cntl = csq_cntl;
            w32(r.mmio, kRegCpRbBase, r.cp_dma_pa);
            w32(r.mmio, kRegCpRbCntl, 10u); // log2(2048) - 1 = 10
            w32(r.mmio, kRegCpRbRptrAddr, r.cp_dma_pa + kCpRingDwords * 4u);
            w32(r.mmio, kRegCpRbWptr, 0u);
            r.cp_wptr = 0u;
            r.cp_pending = 0u;
            r.cp_enabled = true;
            if (r.irq_claimed) {
                w32(r.mmio, kRegGenIntStatus, kGenIntSwTest);
                w32(r.mmio, kRegGenIntCntl, kGenIntSwEn);
            }
            radeon_emit_reg(&r, kRegDpWriteMask, 0xFFFFFFFFu);
            (void)radeon_cp_flush(&r);
        }
    }

    // Probe monitor native resolution via I2C DDC2 / VESA EDID 1.3 (GPIO_VGA_DDC).
    const I2cBitBangBus ddc_bus{
        reinterpret_cast<void*>(r.mmio),
        radeon_ddc_set,
        radeon_ddc_get_sda,
        radeon_ddc_delay,
    };
    EdidModeInfo edid{};
    uint32_t pref_w = 1024u, pref_h = 768u;
    if (edid_read_i2c(ddc_bus, &edid)) {
        r.edid_w = edid.width;
        r.edid_h = edid.height;
        edid_pick_supported_mode(edid, &pref_w, &pref_h);
    }

    // Adopt firmware/bootloader 32bpp mode if already active; otherwise natively modeset EDID/1024x768.
    abi::FbBootInfo binfo{};
    if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kDevMap, 0,
                                           reinterpret_cast<uintptr_t>(&binfo),
                                           sizeof(binfo), 6, 111)) == 0 &&
        binfo.present && binfo.width > 0 && binfo.height > 0 && binfo.bpp == 32u) {
        r.base.width    = binfo.width;
        r.base.height   = binfo.height;
        r.base.pitch    = binfo.pitch;
        r.base.bpp      = binfo.bpp;
        r.base.fb_bytes = static_cast<size_t>(binfo.pitch) * binfo.height;
        radeon_init_2d(&r);
        return &r.base;
    }

    if (!radeon_hw_set_mode(&r.base, pref_w, pref_h, 32u)) return nullptr;
    return &r.base;
}

} // namespace fb
