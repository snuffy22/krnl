// Intel Gen3 (i915/i945/G33/Pineview) KMS, 2D/3D ring, shaders, and HW cursor driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/drm.h"
#include "drivers/common/edid.h"
#include "drivers/common/gpu_util.h"
#include "drivers/common/i2c.h"
#include "drivers/fb_drv.h"

// Native Intel Gen3 (i915G/GV/GM, i945G/GM/GME, Q35/G33/Q33, Pineview D/M)
// KMS Modesetting, Primary Ring Buffer (PRB0), Hardware 2D Blitter, 3D Engine with
// Programmable Pixel Shaders, and 64x64 ARGB8888 Hardware Cursor Driver.
// BAR0 (pinfo.mmio2_va) = 512 KiB MMIO register aperture (0x00000..0x7FFFF).
// BAR2 (pinfo.mmio_va)  = linear GMADR graphics aperture (up to 32 MiB mapped).

namespace fb {
namespace {

// --- Chipset Family ---
enum class I915Gen : uint8_t {
    kI915 = 0, // 915G / 915GV / 915GM (GMA 900)
    kI945 = 1, // 945G / 945GM / 945GME (GMA 950)
    kG33  = 2, // Q35 / G33 / Q33 (GMA 3100)
    kPnv  = 3, // Pineview Desktop / Mobile (GMA 3150)
};

// --- MMIO Register Offsets (BAR0) ---
// GTT, Primary Ring Buffer 0 (PRB0) & Interrupt / Status
constexpr uintptr_t kRegPgetblCtl  = 0x02020;
constexpr uintptr_t kRegPrb0Tail   = 0x02030;
constexpr uintptr_t kRegPrb0Head   = 0x02034;
constexpr uintptr_t kRegPrb0Start  = 0x02038;
constexpr uintptr_t kRegPrb0Ctl    = 0x0203C;
constexpr uintptr_t kRegHwsPga     = 0x02080;
constexpr uintptr_t kRegHwstam     = 0x02098;
constexpr uintptr_t kRegMiMode     = 0x0209C;
constexpr uintptr_t kRegIer        = 0x020A0;
constexpr uintptr_t kRegIir        = 0x020A4;
constexpr uintptr_t kRegImr        = 0x020A8;

// GPIO DDC I2C Bit-Bang Registers
constexpr uintptr_t kRegGpioA      = 0x05010; // CRT / VGA DDC
constexpr uintptr_t kRegGpioB      = 0x05014; // LVDS / DVI DDC

// Display PLL & Pipe A / CRT / LVDS / SDVO / Plane A / Cursor A
constexpr uintptr_t kRegDpllA      = 0x06014;
constexpr uintptr_t kRegDpllAMd    = 0x0601C;
constexpr uintptr_t kRegFpa0       = 0x06040;
constexpr uintptr_t kRegFpa1       = 0x06044;
constexpr uintptr_t kRegPaletteA   = 0x0A000;

constexpr uintptr_t kRegHTotalA    = 0x60000;
constexpr uintptr_t kRegHBlankA    = 0x60004;
constexpr uintptr_t kRegHSyncA     = 0x60008;
constexpr uintptr_t kRegVTotalA    = 0x6000C;
constexpr uintptr_t kRegVBlankA    = 0x60010;
constexpr uintptr_t kRegVSyncA     = 0x60014;
constexpr uintptr_t kRegPipeASrc   = 0x6001C;
constexpr uintptr_t kRegAdpa       = 0x61100;
constexpr uintptr_t kRegSdvob      = 0x61140;
constexpr uintptr_t kRegSdvoc      = 0x61160;
constexpr uintptr_t kRegLvds       = 0x61180;
constexpr uintptr_t kRegPpStatus   = 0x61200;
constexpr uintptr_t kRegPpControl  = 0x61204;

constexpr uintptr_t kRegPipeAConf  = 0x70008;
constexpr uintptr_t kRegPipeAStat  = 0x70024;
constexpr uintptr_t kRegCurACntr   = 0x70080;
constexpr uintptr_t kRegCurABase   = 0x70084;
constexpr uintptr_t kRegCurAPos    = 0x70088;
constexpr uintptr_t kRegDspACntr   = 0x70180;
constexpr uintptr_t kRegDspAAddr   = 0x70184;
constexpr uintptr_t kRegDspAStride = 0x70188;
constexpr uintptr_t kRegDspASurf   = 0x7019C;
constexpr uintptr_t kRegVgaCntrl   = 0x71400;

// --- Bitfields ---
constexpr uint32_t kPgetblEnabled       = 1u << 0;
constexpr uint32_t kGttPteValid         = 1u << 0;
constexpr uintptr_t kGttMmioOffG33      = 0x80000u; // G33/Pineview GTTMMADR GTT offset
constexpr uintptr_t kMmioMappedCap      = 0x80000u; // Kernel BAR0 mapping cap (512 KiB)

constexpr uint32_t kGpioClkDirMask      = 1u << 0;
constexpr uint32_t kGpioClkDirOut       = 1u << 1;
constexpr uint32_t kGpioClkValMask      = 1u << 2;
constexpr uint32_t kGpioDataDirMask     = 1u << 8;
constexpr uint32_t kGpioDataDirOut      = 1u << 9;
constexpr uint32_t kGpioDataValMask     = 1u << 10;
constexpr uint32_t kGpioDataValIn       = 1u << 12;

constexpr uint32_t kPrb0CtlValid        = 1u << 0;
constexpr uint32_t kMiModeStopRing      = 1u << 8;
constexpr uint32_t kMiModeIdle          = 1u << 9;
constexpr uint32_t kMiModeMaskStopRing  = 1u << 24;
constexpr uint32_t kIrqUserInterrupt    = 1u << 1;

constexpr uint32_t kVgaDispDisable      = 1u << 31;
constexpr uint32_t kDpllVcoEnable       = 1u << 31;
constexpr uint32_t kDpllVgaModeDis      = 1u << 28;
constexpr uint32_t kDpllModeDacSerial   = 1u << 26;
constexpr uint32_t kDpllModeLvds        = 2u << 26;
constexpr uint32_t kAdpaDacEnable       = 1u << 31;
constexpr uint32_t kAdpaVsyncHigh       = 1u << 4;
constexpr uint32_t kAdpaHsyncHigh       = 1u << 3;
constexpr uint32_t kSdvoEnable          = 1u << 31;
constexpr uint32_t kSdvoPipeSelMask     = 1u << 30;
constexpr uint32_t kSdvoVsyncHigh       = 1u << 4;
constexpr uint32_t kSdvoHsyncHigh       = 1u << 3;
constexpr uint32_t kSdvoDetected        = 1u << 2;
constexpr uint32_t kLvdsPortEn          = 1u << 31;
constexpr uint32_t kLvdsPipeSelMask     = 1u << 30;
constexpr uint32_t kPpStatusOn          = 1u << 31;
constexpr uint32_t kPpControlPowerOn    = 1u << 0;
constexpr uint32_t kPpControlUnlock     = 0xABCD0000u;
constexpr uint32_t kPipeConfEnable      = 1u << 31;
constexpr uint32_t kPipeStatVblank      = 1u << 1;
constexpr uint32_t kDspPlaneEnable      = 1u << 31;
constexpr uint32_t kDspPlaneBgrx888     = 6u << 26;
constexpr uint32_t kCurModeArgb64x64    = 0x27u;

// --- DMA Allocation Layout (64 KiB contiguous <4 GiB) ---
constexpr uint32_t kDmaTotalBytes  = 65536u;
constexpr uint32_t kRingBytes      = 32768u; // [0x0000..0x7FFF] 8192 dwords (8 pages)
constexpr uint32_t kRingDwords     = kRingBytes >> 2;
constexpr uint32_t kRingMask       = kRingBytes - 1u;
constexpr uint32_t kHwsOffset      = 32768u; // [0x8000..0x8FFF] 4 KiB Hardware Status Page
constexpr uint32_t kHwsFenceIdx    = 0x20u;  // Dword index in HWS for MI_STORE_DATA_INDEX
constexpr uint32_t kCursorDmaOff   = 40960u; // [0xA000..0xDFFF] 16 KiB 64x64 ARGB8888 cursor

uintptr_t i915_dma_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000200000ULL;
#elif defined(__i386__)
    return 0x20040000U;
#else
    return 0x10200000U;
#endif
}

// --- MI Command Opcodes ---
constexpr uint32_t kMiNoop            = 0x00000000u;
constexpr uint32_t kMiUserInterrupt   = 0x02u << 23;
constexpr uint32_t kMiFlush           = (0x04u << 23) | (1u << 1); // Write flush + read/tex invalidate
constexpr uint32_t kMiStoreDataIndex  = (0x21u << 23) | 1u;        // 3 dwords (len-2 = 1)

// --- 2D Blitter Command Opcodes ---
constexpr uint32_t kXyColorBlt        = (0x2u << 29) | (0x50u << 22);
constexpr uint32_t kXySrcCopyBlt      = (0x2u << 29) | (0x53u << 22);
constexpr uint32_t kXyMonoSrcCopyImm  = (0x2u << 29) | (0x71u << 22);
constexpr uint32_t kBltWriteRgb       = 1u << 20;
constexpr uint32_t kBltWriteAlpha     = 1u << 21;
constexpr uint32_t kBltDepth16        = 0x1u << 24;
constexpr uint32_t kBltDepth32        = 0x3u << 24;

// --- 3D Pipeline Command Opcodes ---
constexpr uint32_t k3dCmdMapState          = 0x7D000000u;
constexpr uint32_t k3dCmdSamplerState      = 0x7D010000u;
constexpr uint32_t k3dCmdCoordSetBindings  = 0x7D020000u;
constexpr uint32_t k3dCmdLoadStateImm1     = 0x7D040000u;
constexpr uint32_t k3dCmdPixelShaderProg   = 0x7D050000u;
constexpr uint32_t k3dCmdPixelShaderConst  = 0x7D060000u;
constexpr uint32_t k3dCmdRasterRules       = 0x7D070000u;
constexpr uint32_t k3dCmdModes4            = 0x7D0D0000u;
constexpr uint32_t k3dCmdDrawRect          = 0x7D800003u;
constexpr uint32_t k3dCmdScissorRect0      = 0x7D810001u;
constexpr uint32_t k3dCmdDstBufVars        = 0x7D850000u;
constexpr uint32_t k3dCmdBufInfo           = 0x7D8E0001u;
constexpr uint32_t k3dCmdScissorEnable     = 0x7C100000u;
constexpr uint32_t k3dCmdFogColor          = 0x75000000u;
constexpr uint32_t k3dCmdPrimitive         = 0x7F000000u;

// BUF_INFO IDs
constexpr uint32_t kBuf3dIdColorBack       = 3u << 24;
constexpr uint32_t kBuf3dIdDepth           = 7u << 24;

// DST_BUF_VARS fields
constexpr uint32_t kDstOrgHortBiasHalf     = 0x8u << 20;
constexpr uint32_t kDstOrgVertBiasHalf     = 0x8u << 16;
constexpr uint32_t kColrBufArgb8888        = 3u << 8;
constexpr uint32_t kDepthFrmt16Fixed       = 0u << 2;
constexpr uint32_t kDepthFrmt24Fixed8Other = 2u << 2;

// LOAD_STATE_IMMEDIATE_1 masks (S0..S7)
constexpr uint32_t kI1LoadS2 = 1u << 6;
constexpr uint32_t kI1LoadS4 = 1u << 8;
constexpr uint32_t kI1LoadS5 = 1u << 9;
constexpr uint32_t kI1LoadS6 = 1u << 10;
constexpr uint32_t kI1LoadS7 = 1u << 11;

// S4 Vertex format & cull mode
constexpr uint32_t kS4CullModeNone  = 1u << 13;
constexpr uint32_t kS4VfmtSpecFog   = 1u << 12;
constexpr uint32_t kS4VfmtColor     = 1u << 11;
constexpr uint32_t kS4VfmtXyzw      = 2u << 6;

// S5 Stencil & color write mask
constexpr uint32_t kS5StencilTestEn  = 1u << 7;
constexpr uint32_t kS5StencilWriteEn = 1u << 6;

// S6 Alpha test, depth test/write, blend, color write
constexpr uint32_t kS6AlphaTestEn    = 1u << 31;
constexpr uint32_t kS6DepthTestEn    = 1u << 19;
constexpr uint32_t kS6CbufBlendEn    = 1u << 15;
constexpr uint32_t kS6DepthWriteEn   = 1u << 3;
constexpr uint32_t kS6ColorWriteEn   = 1u << 2;

// Intel Gen3 Blend Factors
constexpr uint32_t kBlendZero        = 1u;
constexpr uint32_t kBlendOne         = 2u;
constexpr uint32_t kBlendSrcColor    = 3u;
constexpr uint32_t kBlendInvSrcColor = 4u;
constexpr uint32_t kBlendSrcAlpha    = 5u;
constexpr uint32_t kBlendInvSrcAlpha = 6u;
constexpr uint32_t kBlendDstAlpha    = 7u;
constexpr uint32_t kBlendInvDstAlpha = 8u;
constexpr uint32_t kBlendDstColor    = 9u;
constexpr uint32_t kBlendInvDstColor = 10u;

// Intel Gen3 Compare Functions (0=ALWAYS, 1=NEVER, 2=LESS, 3=EQUAL, 4=LEQUAL, 5=GREATER, 6=NOTEQUAL, 7=GEQUAL)
constexpr uint32_t kCmpAlways   = 0u;
constexpr uint32_t kCmpNever    = 1u;
constexpr uint32_t kCmpLess     = 2u;
constexpr uint32_t kCmpEqual    = 3u;
constexpr uint32_t kCmpLequal   = 4u;
constexpr uint32_t kCmpGreater  = 5u;
constexpr uint32_t kCmpNotEqual = 6u;
constexpr uint32_t kCmpGequal   = 7u;

// --- Gen3 Pixel Shader ISA Constants ---
constexpr uint32_t kPsRegR     = 0u; // R0..R3 temp
constexpr uint32_t kPsRegT     = 1u; // T_TEX0=0, T_TEX1=1, T_DIFFUSE=8, T_SPECULAR=9, T_FOG_W=10
constexpr uint32_t kPsRegConst = 2u; // C0..C31
constexpr uint32_t kPsRegS     = 3u; // S0..S15 sampler
constexpr uint32_t kPsRegOc    = 4u; // oC output color

constexpr uint32_t kPsTTex0    = 0u;
constexpr uint32_t kPsTTex1    = 1u;
constexpr uint32_t kPsTDiffuse = 8u;
constexpr uint32_t kPsTSpecular = 9u;
constexpr uint32_t kPsTFogW    = 10u;

constexpr uint32_t kPsOpAdd    = 0x01u;
constexpr uint32_t kPsOpMov    = 0x02u;
constexpr uint32_t kPsOpMul    = 0x03u;
constexpr uint32_t kPsOpMad    = 0x04u;
constexpr uint32_t kPsOpDp3    = 0x06u;
constexpr uint32_t kPsOpDp4    = 0x07u;
constexpr uint32_t kPsOpMax    = 0x0Au;
constexpr uint32_t kPsOpMin    = 0x0Bu;
constexpr uint32_t kPsOpRcp    = 0x0Eu;
constexpr uint32_t kPsOpRsq    = 0x0Fu;
constexpr uint32_t kPsOpTexld  = 0x15u;
constexpr uint32_t kPsOpTexkill = 0x17u;
constexpr uint32_t kPsOpDcl    = 0x19u;

constexpr uint32_t kPsSwizX    = 0u;
constexpr uint32_t kPsSwizY    = 1u;
constexpr uint32_t kPsSwizZ    = 2u;
constexpr uint32_t kPsSwizW    = 3u;
constexpr uint32_t kPsSwizZero = 6u;
constexpr uint32_t kPsNegate   = 8u;

constexpr uint32_t kPsMaskRgb  = 0x7u;
constexpr uint32_t kPsMaskA    = 0x8u;
constexpr uint32_t kPsMaskAll  = 0xFu;

// --- VESA Mode Timing Table (RefClk = 96 MHz, P2 = 10) ---
struct I915ModeTiming {
    uint32_t width, height;
    uint32_t htotal, hsync_start, hsync_end;
    uint32_t vtotal, vsync_start, vsync_end;
    bool     hsync_pos, vsync_pos;
    // Gen3 DPLL dividers: m = 5*(m1+2) + (m2+2), vco = 96*m/(n+2), dot = vco/(p1*10)
    uint32_t n, m1, m2, p1;
    // Pineview DPLL dividers: m = m2+2, vco = 96*m/pnv_n, dot = vco/(p1*10)
    uint32_t pnv_n, pnv_m2;
};

constexpr I915ModeTiming kI915Modes[] = {
    // 640x480@60Hz (25.175 MHz -> 25.143 MHz: n=4, m1=18, m2=8 -> m=110, vco=1760 MHz, p1=7)
    { 640,  480,  800,  656,  752,  525,  490,  492, false, false, 4, 18,  8, 7, 6, 108},
    // 800x600@60Hz (40.000 MHz -> 40.000 MHz: n=4, m1=16, m2=8 -> m=100, vco=1600 MHz, p1=4)
    { 800,  600, 1056,  840,  968,  628,  601,  605, true,  true,  4, 16,  8, 4, 6,  98},
    // 1024x768@60Hz (65.000 MHz -> 65.067 MHz: n=4, m1=20, m2=10 -> m=122, vco=1952 MHz, p1=3)
    {1024,  768, 1344, 1048, 1184,  806,  771,  777, false, false, 4, 20, 10, 3, 6, 120},
    // 1280x1024@60Hz (108.000 MHz -> 108.000 MHz: n=2, m1=14, m2=8 -> m=90, vco=2160 MHz, p1=2)
    {1280, 1024, 1688, 1328, 1440, 1066, 1025, 1028, true,  true,  2, 14,  8, 2, 4,  88},
};

struct I915TexMeta {
    uint8_t  fmt = 0;        // 0=ARGB8888, 1=RGB565, 2=ARGB4444, 3=ARGB1555
    uint8_t  mip_levels = 1; // 1..5
    uint32_t mip_off[4]{};
};

struct I915CompiledShader {
    bool     valid = false;
    uint32_t id = 0u;
    uint32_t insn_count = 0u;
    uint32_t dwords[96]{};
};

constexpr size_t kMaxI915Shaders = 16u;

struct I915Dev {
    FbDev        base{};
    uintptr_t    mmio = 0;
    abi::IoRing* ring = nullptr;
    uint16_t     device_id = 0;
    I915Gen      gen = I915Gen::kI915;
    uint8_t      irq = 0;
    bool         irq_claimed = false;

    // Primary Ring Buffer (PRB0 in GTT/GMADR) + HWS page + DMA cursor
    bool         ring_ready = false;
    uintptr_t    dma_va = 0;
    uint32_t     dma_pa = 0;
    uintptr_t    ring_va = 0;
    uint32_t     ring_gtt_off = 0;
    uint32_t     ring_tail = 0; // Byte offset into 32 KiB ring (always 4-byte aligned, 8-byte on commit)
    uint32_t     fence_seq = 0;
    uint32_t     ring_reset_count = 0;
    uint8_t      last_engine = 0; // 0=flushed, 1=2D blitter, 2=3D pipeline

    // Display & HW Cursor state
    uint32_t     scanout_vram_off = 0;
    uint32_t     cursor_vram_off = 0;
    uint32_t     cursor_hot_x = 0, cursor_hot_y = 0;
    bool         cursor_ready = false;
    bool         cursor_visible = false;
    bool         lvds_active = false;
    bool         sdvob_active = false;
    bool         sdvoc_active = false;

    // GTT inspection & mapping state
    bool         gtt_enabled = false;
    uintptr_t    gtt_va = 0;
    uint32_t     gtt_max_entries = 0;
    uint32_t     gtt_valid_pages = 0;

    // 3D Pipeline State
    uint32_t     state_flags = 0u;
    uint32_t     sc_x = 0u, sc_y = 0u, sc_w = 0u, sc_h = 0u;
    uint32_t     alpha_func = 4u; // GL_GREATER
    uint8_t      alpha_ref = 16u;
    bool         fog_enabled = false;
    uint32_t     fog_rgb = 0u;
    bool         z_is_24s8 = false;
    uint32_t     stencil_func = 7u; // GL_ALWAYS
    uint8_t      stencil_ref = 0u;
    uint8_t      stencil_mask = 0xFFu;
    uint8_t      stencil_writemask = 0xFFu;
    uint32_t     stencil_sfail = 0u;
    uint32_t     stencil_zfail = 0u;
    uint32_t     stencil_zpass = 0u;
    I915TexMeta  tex_meta[2]{};
    uint32_t     last_ps_key = 0xFFFFFFFFu;
    I915CompiledShader shaders[kMaxI915Shaders]{};
    uint32_t     bound_fs_id = 0u;

    // Dirty-state register cache (avoids re-emitting unchanged 3DSTATE_* commands)
    bool         cache_valid = false;
    uint32_t     last_dst_off = 0xFFFFFFFFu;
    uint32_t     last_pitch = 0xFFFFFFFFu;
    uint32_t     last_z_off = 0xFFFFFFFFu;
    bool         last_z24s8 = false;
    uint32_t     last_s2 = 0u, last_s4 = 0u, last_s5 = 0u, last_s6 = 0u, last_s7 = 0u;
    uint32_t     last_fog_rgb = 0xFFFFFFFFu;
    bool         last_sc_en = false;
    uint32_t     last_sc_xy = 0xFFFFFFFFu, last_sc_wh = 0xFFFFFFFFu;
    uint32_t     last_tex0_off = 0xFFFFFFFFu, last_tex0_w = 0u, last_tex0_h = 0u;
    uint32_t     last_tex1_off = 0xFFFFFFFFu, last_tex1_w = 0u, last_tex1_h = 0u;
    uint32_t     last_tex_flags = 0xFFFFFFFFu;
};

I915Dev g_i915{};

void i915_invalidate_cache(I915Dev* d) {
    d->cache_valid    = false;
    d->last_ps_key    = 0xFFFFFFFFu;
    d->last_dst_off   = 0xFFFFFFFFu;
    d->last_pitch     = 0xFFFFFFFFu;
    d->last_z_off     = 0xFFFFFFFFu;
    d->last_fog_rgb   = 0xFFFFFFFFu;
    d->last_sc_xy     = 0xFFFFFFFFu;
    d->last_sc_wh     = 0xFFFFFFFFu;
    d->last_tex0_off  = 0xFFFFFFFFu;
    d->last_tex0_w    = 0u;
    d->last_tex0_h    = 0u;
    d->last_tex1_off  = 0xFFFFFFFFu;
    d->last_tex1_w    = 0u;
    d->last_tex1_h    = 0u;
    d->last_tex_flags = 0xFFFFFFFFu;
}

// --- MMIO & Memory Barrier Helpers ---
inline void i915_mb() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

inline uint32_t r32(uintptr_t mmio, uintptr_t off) {
    return mmio_r32(mmio, off);
}

inline void w32(uintptr_t mmio, uintptr_t off, uint32_t v) {
    mmio_w32(mmio, off, v);
    i915_mb();
}

inline uint32_t f32_to_u32(float f) {
    return f2u(f);
}

inline bool is_g33_or_pnv(I915Gen gen) {
    return gen == I915Gen::kG33 || gen == I915Gen::kPnv;
}

// --- Intel GPIO I2C DDC Bit-Bang Adapter (GPIOA / GPIOB) ---
struct I915GpioI2cCtx {
    uintptr_t mmio;
    uintptr_t reg;
};

void i915_gpio_set_lines(void* ctx, bool sda_hi, bool scl_hi) {
    const auto* c = reinterpret_cast<const I915GpioI2cCtx*>(ctx);
    // Open-drain bit-bang: release high = input (DIR_OUT=0), drive low = output 0 (DIR_OUT=1, VAL_OUT=0).
    uint32_t v = kGpioClkDirMask | kGpioClkValMask | kGpioDataDirMask | kGpioDataValMask;
    if (!scl_hi) v |= kGpioClkDirOut;
    if (!sda_hi) v |= kGpioDataDirOut;
    w32(c->mmio, c->reg, v);
    (void)r32(c->mmio, c->reg);
}

bool i915_gpio_get_sda(void* ctx) {
    const auto* c = reinterpret_cast<const I915GpioI2cCtx*>(ctx);
    return (r32(c->mmio, c->reg) & kGpioDataValIn) != 0u;
}

bool i915_probe_edid_gpio(uintptr_t mmio, uintptr_t gpio_reg, EdidModeInfo* out) {
    I915GpioI2cCtx ctx{mmio, gpio_reg};
    I2cBitBangBus bus{};
    bus.ctx = &ctx;
    bus.set_lines = i915_gpio_set_lines;
    bus.get_sda = i915_gpio_get_sda;
    return edid_read_i2c(bus, out);
}

// --- Dynamic GTT PTE Inspection & Mapping Helpers ---
[[maybe_unused]] bool i915_gtt_map_page(I915Dev* d, uint32_t page_idx, uint64_t phys_addr, bool valid) {
    if (!d || d->gtt_va == 0 || page_idx >= d->gtt_max_entries) return false;
    uint32_t pte = static_cast<uint32_t>(phys_addr & 0xFFFFF000ULL);
    if (is_g33_or_pnv(d->gen)) {
        pte |= static_cast<uint32_t>((phys_addr >> 28) & 0xFF0ULL);
    }
    if (valid) pte |= kGttPteValid;
    mmio_w32(d->gtt_va, static_cast<uintptr_t>(page_idx) * 4u, pte);
    (void)mmio_r32(d->gtt_va, static_cast<uintptr_t>(page_idx) * 4u);
    i915_mb();
    return true;
}

uint32_t i915_gtt_count_valid_pages(const I915Dev* d, uint32_t max_pages) {
    if (!d || !d->gtt_enabled || d->gtt_va == 0 || d->gtt_max_entries == 0u) return 0u;
    const uint32_t limit = (max_pages < d->gtt_max_entries) ? max_pages : d->gtt_max_entries;
    uint32_t valid = 0u;
    for (uint32_t p = 0; p < limit; ++p) {
        const uint32_t pte = mmio_r32(d->gtt_va, static_cast<uintptr_t>(p) * 4u);
        if ((pte & kGttPteValid) == 0u) break;
        ++valid;
    }
    return valid;
}

// --- Primary Ring Buffer (PRB0) Management ---
void i915_ring_reset(I915Dev* d) {
    if (!d->dma_va || !d->ring_va) return;
    const uintptr_t mmio = d->mmio;
    ++d->ring_reset_count;

    // Request ring stop via masked MI_MODE write
    w32(mmio, kRegMiMode, kMiModeMaskStopRing | kMiModeStopRing);
    for (uint32_t i = 0; i < 100000u; ++i) {
        if ((r32(mmio, kRegMiMode) & kMiModeIdle) != 0u) break;
    }

    // Disable PRB0, zero ring memory, reprogram HEAD/TAIL/START/CTL, and resume
    w32(mmio, kRegPrb0Ctl, 0u);
    w32(mmio, kRegPrb0Head, 0u);
    w32(mmio, kRegPrb0Tail, 0u);
    auto* rb = reinterpret_cast<volatile uint32_t*>(d->ring_va);
    for (uint32_t i = 0; i < kRingDwords; ++i) rb[i] = 0u;
    i915_mb();

    w32(mmio, kRegHwsPga, (d->dma_pa + kHwsOffset) & ~0xFFFu);
    w32(mmio, kRegPrb0Start, d->ring_gtt_off & ~0xFFFu);
    w32(mmio, kRegPrb0Head, 0u);
    w32(mmio, kRegPrb0Tail, 0u);
    // PRB0_CTL: bits 20:12 = (ring_pages - 1) << 12 = (8 - 1) << 12 = 0x7000, bit 0 = RING_VALID
    w32(mmio, kRegPrb0Ctl, ((kRingBytes - 4096u) & 0x001FF000u) | kPrb0CtlValid);
    w32(mmio, kRegMiMode, kMiModeMaskStopRing); // Clear STOP_RING

    d->ring_tail = 0u;
    d->last_engine = 0u;
    i915_invalidate_cache(d);
    if (d->irq_claimed) {
        w32(mmio, kRegIir, kIrqUserInterrupt);
        w32(mmio, kRegHwstam, ~kIrqUserInterrupt);
        w32(mmio, kRegImr, ~kIrqUserInterrupt);
        w32(mmio, kRegIer, kIrqUserInterrupt);
    }
}

bool i915_ring_init(I915Dev* d) {
    if (!d->dma_va || !d->dma_pa || !d->ring_va) return false;
    auto* z = reinterpret_cast<uint8_t*>(d->dma_va);
    for (uint32_t i = 0; i < kDmaTotalBytes; ++i) z[i] = 0u;
    auto* rb = reinterpret_cast<volatile uint32_t*>(d->ring_va);
    for (uint32_t i = 0; i < kRingDwords; ++i) rb[i] = 0u;
    i915_mb();

    const uintptr_t mmio = d->mmio;
    w32(mmio, kRegPrb0Ctl, 0u);
    w32(mmio, kRegPrb0Head, 0u);
    w32(mmio, kRegPrb0Tail, 0u);
    w32(mmio, kRegHwsPga, (d->dma_pa + kHwsOffset) & ~0xFFFu);
    w32(mmio, kRegPrb0Start, d->ring_gtt_off & ~0xFFFu);
    w32(mmio, kRegPrb0Ctl, ((kRingBytes - 4096u) & 0x001FF000u) | kPrb0CtlValid);
    w32(mmio, kRegMiMode, kMiModeMaskStopRing); // Ensure ring is running

    if (d->irq_claimed) {
        w32(mmio, kRegIir, 0xFFFFFFFFu);
        w32(mmio, kRegHwstam, ~kIrqUserInterrupt);
        w32(mmio, kRegImr, ~kIrqUserInterrupt);
        w32(mmio, kRegIer, kIrqUserInterrupt);
    } else {
        w32(mmio, kRegImr, 0xFFFFFFFFu);
        w32(mmio, kRegIer, 0u);
    }

    d->ring_tail = 0u;
    d->fence_seq = 0u;
    d->last_engine = 0u;
    i915_invalidate_cache(d);
    d->ring_ready = true;
    return true;
}

bool i915_ring_wait_space(I915Dev* d, uint32_t need_dwords) {
    if (!d->ring_ready) return false;
    const uint32_t need_bytes = (need_dwords << 2) + 64u;
    if (need_bytes >= kRingBytes) return false;

    const uintptr_t mmio = d->mmio;
    for (uint32_t spin = 0; spin < 400000u; ++spin) {
        const uint32_t head = r32(mmio, kRegPrb0Head) & kRingMask;
        const uint32_t free_bytes = (head > d->ring_tail)
            ? (head - d->ring_tail)
            : (kRingBytes - d->ring_tail + head);
        if (free_bytes >= need_bytes) return true;
    }
    // Ring stalled: soft-reset to recover cleanly instead of wedging.
    i915_ring_reset(d);
    return true;
}

inline void i915_ring_emit(I915Dev* d, uint32_t dw) {
    auto* rb = reinterpret_cast<volatile uint32_t*>(d->ring_va);
    rb[d->ring_tail >> 2] = abi::cpu_to_le32(dw);
    d->ring_tail = (d->ring_tail + 4u) & kRingMask;
}

void i915_ring_commit(I915Dev* d) {
    if (!d->ring_ready) return;
    // PRB0_TAIL must be QWORD (8-byte) aligned.
    if ((d->ring_tail & 7u) != 0u) {
        i915_ring_emit(d, kMiNoop);
    }
    i915_mb();
    w32(d->mmio, kRegPrb0Tail, d->ring_tail & kRingMask);
}

void i915_wait_idle(FbDev* self) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->ring_ready) return;

    const uint32_t target_seq = ++d->fence_seq;
    if (target_seq == 0u) d->fence_seq = 1u;
    const uint32_t seq = d->fence_seq;

    if (!i915_ring_wait_space(d, 8u)) return;
    i915_ring_emit(d, kMiFlush);
    i915_ring_emit(d, kMiStoreDataIndex);
    i915_ring_emit(d, kHwsFenceIdx << 2);
    i915_ring_emit(d, seq);
    if (d->irq_claimed) {
        i915_ring_emit(d, kMiUserInterrupt);
    }
    i915_ring_commit(d);
    d->last_engine = 0u;

    auto* hws = reinterpret_cast<volatile uint32_t*>(d->dma_va + kHwsOffset);
    const uintptr_t mmio = d->mmio;

    // Fast micro-poll first (wait for HWS fence retirement, not just ring fetch)
    const uint32_t fast_spins = (d->irq_claimed && d->ring) ? 256u : 400000u;
    for (uint32_t spin = 0; spin < fast_spins; ++spin) {
        i915_mb();
        const uint32_t hws_seq = abi::le32_to_cpu(hws[kHwsFenceIdx]);
        if (static_cast<int32_t>(hws_seq - seq) >= 0) {
            if (d->irq_claimed) {
                const uint32_t iir = r32(mmio, kRegIir);
                if (iir & kIrqUserInterrupt) w32(mmio, kRegIir, kIrqUserInterrupt);
            }
            return;
        }
    }

    // IRQ-assisted wait
    if (d->irq_claimed && d->ring) {
        for (uint32_t tries = 0; tries < 20u; ++tries) {
            (void)usr::ring_call(*d->ring, usr::make_sqe(abi::OpCode::kIrqWait, d->irq, 0, 0, 50u, 134));
            const uint32_t iir = r32(mmio, kRegIir);
            if (iir & kIrqUserInterrupt) w32(mmio, kRegIir, kIrqUserInterrupt);
            i915_mb();
            const uint32_t hws_seq = abi::le32_to_cpu(hws[kHwsFenceIdx]);
            if (static_cast<int32_t>(hws_seq - seq) >= 0) return;
        }
    }

    // Fallback poll before soft reset
    for (uint32_t spin = 0; spin < 200000u; ++spin) {
        i915_mb();
        const uint32_t hws_seq = abi::le32_to_cpu(hws[kHwsFenceIdx]);
        if (static_cast<int32_t>(hws_seq - seq) >= 0) return;
    }

    i915_ring_reset(d);
}

// --- KMS Display Modesetting, Page Flip & VBLANK ---
bool i915_hw_set_scanout(FbDev* self, uint32_t vram_off, bool vsync) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (d->ring_ready && d->last_engine != 0u && i915_ring_wait_space(d, 4u)) {
        i915_ring_emit(d, kMiFlush);
        i915_ring_commit(d);
        d->last_engine = 0u;
    }
    const uintptr_t mmio = d->mmio;
    if (vsync && (r32(mmio, kRegPipeAConf) & kPipeConfEnable) != 0u) {
        // Clear sticky VBLANK status bit in PIPEASTAT, then wait for next VBLANK.
        const uint32_t st = r32(mmio, kRegPipeAStat);
        w32(mmio, kRegPipeAStat, (st & 0xFFFF0000u) | kPipeStatVblank);
        for (uint32_t i = 0; i < 400000u; ++i) {
            if ((r32(mmio, kRegPipeAStat) & kPipeStatVblank) != 0u) break;
        }
    }
    const uint32_t aligned = vram_off & ~0x3Fu;
    w32(mmio, kRegDspAAddr, aligned);
    if (is_g33_or_pnv(d->gen)) {
        w32(mmio, kRegDspASurf, aligned);
    }
    d->scanout_vram_off = aligned;
    return true;
}

bool i915_hw_set_mode(FbDev* self, uint32_t width, uint32_t height, uint32_t bpp) {
    if (bpp != 32u) return false;
    auto* d = reinterpret_cast<I915Dev*>(self);
    const I915ModeTiming* m = nullptr;
    for (const auto& cand : kI915Modes) {
        if (cand.width == width && cand.height == height) { m = &cand; break; }
    }
    if (!m) return false;

    // 64-byte aligned scanline stride
    const uint32_t pitch_px = (width + 15u) & ~15u;
    const uint32_t pitch_bytes = pitch_px * 4u;
    const size_t fb_bytes = static_cast<size_t>(pitch_bytes) * height;
    if (fb_bytes > d->base.vram_bytes) return false;

    const uintptr_t mmio = d->mmio;

    // Detect active LVDS laptop panel and SDVO/HDMI/DVI outputs before touching Pipe A.
    const uint32_t orig_lvds  = r32(mmio, kRegLvds);
    const uint32_t orig_sdvob = r32(mmio, kRegSdvob);
    const uint32_t orig_sdvoc = r32(mmio, kRegSdvoc);
    const bool lvds_on  = d->lvds_active || ((orig_lvds & kLvdsPortEn) != 0u);
    const bool sdvob_on = d->sdvob_active || ((orig_sdvob & (kSdvoEnable | kSdvoDetected)) != 0u);
    const bool sdvoc_on = d->sdvoc_active || ((orig_sdvoc & (kSdvoEnable | kSdvoDetected)) != 0u);
    if (lvds_on) d->lvds_active = true;
    if (sdvob_on) d->sdvob_active = true;
    if (sdvoc_on) d->sdvoc_active = true;

    // Keep LVDS panel power sequencing enabled across modeset so laptop panels are not blanked.
    if (lvds_on) {
        const uint32_t pp = r32(mmio, kRegPpControl);
        w32(mmio, kRegPpControl, (pp & 0x0000FFFFu) | kPpControlUnlock | kPpControlPowerOn);
    }

    // 1. Disable legacy VGA plane, Display Plane A, and Pipe A cleanly.
    w32(mmio, kRegVgaCntrl, kVgaDispDisable);
    w32(mmio, kRegDspACntr, 0u);
    w32(mmio, kRegDspAAddr, 0u);
    w32(mmio, kRegPipeAConf, 0u);
    for (uint32_t i = 0; i < 50000u; ++i) {
        if ((r32(mmio, kRegPipeAConf) & (1u << 30)) == 0u) break;
    }

    // 2. Program DPLL A & FPA0/FPA1 for target VESA dot clock (96 MHz DREFCLK, P2 = /10).
    const uint32_t fp = (d->gen == I915Gen::kPnv)
        ? (((1u << (m->pnv_n & 7u)) << 16) | (m->pnv_m2 & 0xFFu))
        : (((m->n & 0x3Fu) << 16) | ((m->m1 & 0x3Fu) << 8) | (m->m2 & 0x3Fu));
    const uint32_t p1_bits = (1u << ((m->p1 - 1u) & 7u)) << 16;
    const uint32_t dpll_mode = lvds_on ? kDpllModeLvds : kDpllModeDacSerial;
    const uint32_t dpll = kDpllVcoEnable | kDpllVgaModeDis | dpll_mode | p1_bits;

    w32(mmio, kRegFpa0, fp);
    w32(mmio, kRegFpa1, fp);
    w32(mmio, kRegDpllA, dpll & ~kDpllVcoEnable);
    (void)r32(mmio, kRegDpllA);
    w32(mmio, kRegDpllA, dpll);
    if (d->gen != I915Gen::kI915) {
        w32(mmio, kRegDpllAMd, 0u);
    }
    // Wait for DPLL warmup (Intel PRM requires >= 150 us)
    for (uint32_t i = 0; i < 40000u; ++i) i915_mb();
    w32(mmio, kRegDpllA, dpll);
    for (uint32_t i = 0; i < 20000u; ++i) i915_mb();

    // 3. Program Pipe A horizontal & vertical timing registers.
    w32(mmio, kRegHTotalA,  ((m->htotal - 1u) << 16) | (m->width - 1u));
    w32(mmio, kRegHBlankA,  ((m->htotal - 1u) << 16) | (m->width - 1u));
    w32(mmio, kRegHSyncA,   ((m->hsync_end - 1u) << 16) | (m->hsync_start - 1u));
    w32(mmio, kRegVTotalA,  ((m->vtotal - 1u) << 16) | (m->height - 1u));
    w32(mmio, kRegVBlankA,  ((m->vtotal - 1u) << 16) | (m->height - 1u));
    w32(mmio, kRegVSyncA,   ((m->vsync_end - 1u) << 16) | (m->vsync_start - 1u));
    w32(mmio, kRegPipeASrc, ((m->width - 1u) << 16) | (m->height - 1u));

    // 4. Enable Pipe A, linear gamma palette, CRT DAC (ADPA), and active LVDS/SDVO outputs.
    w32(mmio, kRegPipeAConf, kPipeConfEnable);
    for (uint32_t i = 0; i < 256u; ++i) {
        w32(mmio, kRegPaletteA + i * 4u, (i << 16) | (i << 8) | i);
    }
    uint32_t adpa = kAdpaDacEnable;
    if (m->hsync_pos) adpa |= kAdpaHsyncHigh;
    if (m->vsync_pos) adpa |= kAdpaVsyncHigh;
    w32(mmio, kRegAdpa, adpa);

    if (lvds_on) {
        // Route Pipe A to LVDS while preserving BIOS panel channel/dither settings.
        w32(mmio, kRegLvds, (orig_lvds & ~kLvdsPipeSelMask) | kLvdsPortEn);
        const uint32_t pp = r32(mmio, kRegPpControl);
        w32(mmio, kRegPpControl, (pp & 0x0000FFFFu) | kPpControlUnlock | kPpControlPowerOn);
        for (uint32_t i = 0; i < 40000u; ++i) {
            if ((r32(mmio, kRegPpStatus) & kPpStatusOn) != 0u) break;
        }
    }
    if (sdvob_on) {
        uint32_t sdvob = (orig_sdvob & ~(kSdvoPipeSelMask | kSdvoHsyncHigh | kSdvoVsyncHigh)) | kSdvoEnable;
        if (m->hsync_pos) sdvob |= kSdvoHsyncHigh;
        if (m->vsync_pos) sdvob |= kSdvoVsyncHigh;
        w32(mmio, kRegSdvob, sdvob);
    }
    if (sdvoc_on) {
        uint32_t sdvoc = (orig_sdvoc & ~(kSdvoPipeSelMask | kSdvoHsyncHigh | kSdvoVsyncHigh)) | kSdvoEnable;
        if (m->hsync_pos) sdvoc |= kSdvoHsyncHigh;
        if (m->vsync_pos) sdvoc |= kSdvoVsyncHigh;
        w32(mmio, kRegSdvoc, sdvoc);
    }

    // 5. Enable Display Plane A (32bpp XRGB8888, linear scanout at VRAM offset 0).
    w32(mmio, kRegDspAStride, pitch_bytes);
    w32(mmio, kRegDspACntr, kDspPlaneEnable | kDspPlaneBgrx888);
    w32(mmio, kRegDspAAddr, 0u);
    if (is_g33_or_pnv(d->gen)) {
        w32(mmio, kRegDspASurf, 0u);
    }

    d->base.width    = width;
    d->base.height   = height;
    d->base.pitch    = pitch_bytes;
    d->base.bpp      = 32u;
    d->base.fb_bytes = fb_bytes;
    d->scanout_vram_off = 0u;
    i915_invalidate_cache(d);
    return true;
}

// --- Hardware 64x64 ARGB8888 Cursor ---
uint32_t i915_cursor_hw_base(const I915Dev* d) {
    // On i915/i945 CURABASE is a physical address; on G33/Pineview it is a GTT/VRAM offset.
    return is_g33_or_pnv(d->gen) ? d->cursor_vram_off : (d->dma_pa + kCursorDmaOff);
}

bool i915_hw_cursor_set(FbDev* self, const uint32_t* argb64x64, uint32_t hot_x, uint32_t hot_y) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!argb64x64 || !d->base.pixels || d->cursor_vram_off == 0u) return false;

    const uint32_t cur_vram = d->cursor_vram_off;
    auto* dst_vram = reinterpret_cast<volatile uint32_t*>(
        reinterpret_cast<volatile uint8_t*>(d->base.pixels) + cur_vram);
    auto* dst_dma = d->dma_va
        ? reinterpret_cast<volatile uint32_t*>(d->dma_va + kCursorDmaOff)
        : nullptr;

    for (uint32_t i = 0; i < 64u * 64u; ++i) {
        const uint32_t px = abi::cpu_to_le32(argb64x64[i]);
        dst_vram[i] = px;
        if (dst_dma) dst_dma[i] = px;
    }
    i915_mb();

    d->cursor_vram_off = cur_vram;
    d->cursor_hot_x = hot_x < 64u ? hot_x : 0u;
    d->cursor_hot_y = hot_y < 64u ? hot_y : 0u;
    d->cursor_ready = true;

    if (d->cursor_visible) {
        w32(d->mmio, kRegCurACntr, kCurModeArgb64x64);
        w32(d->mmio, kRegCurABase, i915_cursor_hw_base(d));
    }
    return true;
}

bool i915_hw_cursor_move(FbDev* self, int32_t x, int32_t y, bool visible) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->cursor_ready) return false;

    const int32_t px = x - static_cast<int32_t>(d->cursor_hot_x);
    const int32_t py = y - static_cast<int32_t>(d->cursor_hot_y);
    uint32_t pos = 0u;
    if (px < 0) {
        const uint32_t ax = static_cast<uint32_t>(-px);
        pos |= (1u << 15) | ((ax < 4096u ? ax : 4095u) & 0xFFFu);
    } else {
        const uint32_t ax = static_cast<uint32_t>(px);
        pos |= (ax < 4096u ? ax : 4095u) & 0xFFFu;
    }
    if (py < 0) {
        const uint32_t ay = static_cast<uint32_t>(-py);
        pos |= (1u << 31) | (((ay < 4096u ? ay : 4095u) & 0xFFFu) << 16);
    } else {
        const uint32_t ay = static_cast<uint32_t>(py);
        pos |= ((ay < 4096u ? ay : 4095u) & 0xFFFu) << 16;
    }

    w32(d->mmio, kRegCurACntr, visible ? kCurModeArgb64x64 : 0u);
    w32(d->mmio, kRegCurAPos, pos);
    w32(d->mmio, kRegCurABase, i915_cursor_hw_base(d));
    d->cursor_visible = visible;
    return true;
}

// --- Hardware 2D Acceleration via Primary Ring Buffer ---
bool i915_hw_fill_rect(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                       uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    const uint32_t pitch_bytes = pitch_px * 4u;
    if (pitch_bytes > 0xFFFFu) return false;
    if (static_cast<uint64_t>(dst_vram_off) + static_cast<uint64_t>(y + h) * pitch_bytes > d->base.vram_bytes) {
        return false;
    }

    if (!i915_ring_wait_space(d, 8u)) return false;
    if (d->last_engine == 2u) { i915_ring_emit(d, kMiFlush); d->cache_valid = false; }
    i915_ring_emit(d, kXyColorBlt | kBltWriteRgb | kBltWriteAlpha | 4u);
    i915_ring_emit(d, kBltDepth32 | (0xF0u << 16) | (pitch_bytes & 0xFFFFu));
    i915_ring_emit(d, (y << 16) | (x & 0xFFFFu));
    i915_ring_emit(d, ((y + h) << 16) | ((x + w) & 0xFFFFu));
    i915_ring_emit(d, dst_vram_off);
    i915_ring_emit(d, rgb);
    i915_ring_commit(d);
    d->last_engine = 1u;
    return true;
}

bool i915_hw_blit_2d(FbDev* self, uint32_t dst_vram_off, uint32_t src_vram_off, uint32_t pitch_px,
                     uint32_t dx, uint32_t dy, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    const uint32_t pitch_bytes = pitch_px * 4u;
    if (pitch_bytes > 0xFFFFu) return false;
    if (static_cast<uint64_t>(dst_vram_off) + static_cast<uint64_t>(dy + h) * pitch_bytes > d->base.vram_bytes) {
        return false;
    }
    if (static_cast<uint64_t>(src_vram_off) + static_cast<uint64_t>(sy + h) * pitch_bytes > d->base.vram_bytes) {
        return false;
    }

    if (!i915_ring_wait_space(d, 10u)) return false;
    if (d->last_engine == 2u) { i915_ring_emit(d, kMiFlush); d->cache_valid = false; }
    i915_ring_emit(d, kXySrcCopyBlt | kBltWriteRgb | kBltWriteAlpha | 6u);
    i915_ring_emit(d, kBltDepth32 | (0xCCu << 16) | (pitch_bytes & 0xFFFFu));
    i915_ring_emit(d, (dy << 16) | (dx & 0xFFFFu));
    i915_ring_emit(d, ((dy + h) << 16) | ((dx + w) & 0xFFFFu));
    i915_ring_emit(d, dst_vram_off);
    i915_ring_emit(d, (sy << 16) | (sx & 0xFFFFu));
    i915_ring_emit(d, pitch_bytes & 0xFFFFu);
    i915_ring_emit(d, src_vram_off);
    i915_ring_commit(d);
    d->last_engine = 1u;
    return true;
}

bool i915_hw_blit_mono1bpp(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           uint32_t fg_rgb, uint32_t bg_rgb,
                           const uint8_t* bits, size_t bits_len) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->ring_ready || !bits || w == 0u || h == 0u || (w & 7u) != 0u || pitch_px == 0u) return false;
    const uint32_t pitch_bytes = pitch_px * 4u;
    if (pitch_bytes > 0xFFFFu) return false;
    if (static_cast<uint64_t>(dst_vram_off) + static_cast<uint64_t>(y + h) * pitch_bytes > d->base.vram_bytes) {
        return false;
    }
    const size_t src_row_bytes = w >> 3;
    if (bits_len < src_row_bytes * h) return false;

    // XY_MONO_SRC_COPY_IMMEDIATE_BLT pads each scanline to a 16-bit word boundary,
    // and its 8-bit command length field holds at most 255 dwords (header 7 + up to 240 data dwords).
    const uint32_t hw_row_bytes = static_cast<uint32_t>((src_row_bytes + 1u) & ~1u);
    if (hw_row_bytes > 480u) return false;
    const uint32_t max_rows_per_band = 480u / hw_row_bytes;
    if (max_rows_per_band == 0u) return false;

    uint32_t row = 0u;
    while (row < h) {
        const uint32_t band_h = (h - row > max_rows_per_band) ? max_rows_per_band : (h - row);
        const uint32_t payload_bytes = band_h * hw_row_bytes;
        const uint32_t data_dwords = ((payload_bytes + 7u) & ~7u) >> 2; // QWORD-aligned immediate data
        const uint32_t total_dwords = 7u + data_dwords;
        if (!i915_ring_wait_space(d, total_dwords + 4u)) return false;
        if (d->last_engine == 2u) { i915_ring_emit(d, kMiFlush); d->cache_valid = false; }

        i915_ring_emit(d, kXyMonoSrcCopyImm | kBltWriteRgb | kBltWriteAlpha | ((5u + data_dwords) & 0xFFu));
        i915_ring_emit(d, kBltDepth32 | (0xCCu << 16) | (pitch_bytes & 0xFFFFu));
        i915_ring_emit(d, ((y + row) << 16) | (x & 0xFFFFu));
        i915_ring_emit(d, ((y + row + band_h) << 16) | ((x + w) & 0xFFFFu));
        i915_ring_emit(d, dst_vram_off);
        i915_ring_emit(d, bg_rgb & 0x00FFFFFFu);
        i915_ring_emit(d, fg_rgb & 0x00FFFFFFu);

        // Pack scanlines (each padded to 16-bit word boundary) into little-endian dwords.
        uint32_t accum = 0u;
        uint32_t byte_in_dw = 0u;
        uint32_t emitted_dw = 0u;
        auto push_byte = [&](uint8_t b) {
            accum |= static_cast<uint32_t>(b) << (byte_in_dw * 8u);
            ++byte_in_dw;
            if (byte_in_dw == 4u) {
                i915_ring_emit(d, accum);
                accum = 0u;
                byte_in_dw = 0u;
                ++emitted_dw;
            }
        };
        for (uint32_t r = 0u; r < band_h; ++r) {
            const uint8_t* src = bits + (row + r) * src_row_bytes;
            for (size_t i = 0; i < src_row_bytes; ++i) push_byte(src[i]);
            if ((src_row_bytes & 1u) != 0u) push_byte(0u);
        }
        if (byte_in_dw != 0u) {
            i915_ring_emit(d, accum);
            ++emitted_dw;
        }
        while (emitted_dw < data_dwords) {
            i915_ring_emit(d, 0u);
            ++emitted_dw;
        }
        i915_ring_commit(d);
        d->last_engine = 1u;
        row += band_h;
    }
    return true;
}

bool i915_hw_clear_z16(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                       uint32_t w, uint32_t h, uint16_t z16) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    const uint32_t pitch_bytes = pitch_px * 2u;
    if (pitch_bytes > 0xFFFFu) return false;
    if (static_cast<uint64_t>(z_vram_off) + static_cast<uint64_t>(h) * pitch_bytes > d->base.vram_bytes) {
        return false;
    }

    if (!i915_ring_wait_space(d, 8u)) return false;
    if (d->last_engine == 2u) { i915_ring_emit(d, kMiFlush); d->cache_valid = false; }
    const uint32_t fill_val = static_cast<uint32_t>(z16) | (static_cast<uint32_t>(z16) << 16);
    i915_ring_emit(d, kXyColorBlt | 4u);
    i915_ring_emit(d, kBltDepth16 | (0xF0u << 16) | (pitch_bytes & 0xFFFFu));
    i915_ring_emit(d, 0u);
    i915_ring_emit(d, (h << 16) | (w & 0xFFFFu));
    i915_ring_emit(d, z_vram_off);
    i915_ring_emit(d, fill_val);
    i915_ring_commit(d);
    d->last_engine = 1u;
    return true;
}

bool i915_hw_clear_z24s8(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                         uint32_t w, uint32_t h, uint32_t z24_s8, uint32_t clear_mask) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    const uint32_t pitch_bytes = pitch_px * 4u;
    if (pitch_bytes > 0xFFFFu) return false;
    if (static_cast<uint64_t>(z_vram_off) + static_cast<uint64_t>(h) * pitch_bytes > d->base.vram_bytes) {
        return false;
    }

    uint32_t ch_mask = 0u;
    if ((clear_mask & 1u) != 0u) ch_mask |= kBltWriteRgb;   // Low 24 bits = Z24
    if ((clear_mask & 2u) != 0u) ch_mask |= kBltWriteAlpha; // High 8 bits = S8
    if (ch_mask == 0u) return true;

    if (!i915_ring_wait_space(d, 8u)) return false;
    if (d->last_engine == 2u) { i915_ring_emit(d, kMiFlush); d->cache_valid = false; }
    i915_ring_emit(d, kXyColorBlt | ch_mask | 4u);
    i915_ring_emit(d, kBltDepth32 | (0xF0u << 16) | (pitch_bytes & 0xFFFFu));
    i915_ring_emit(d, 0u);
    i915_ring_emit(d, (h << 16) | (w & 0xFFFFu));
    i915_ring_emit(d, z_vram_off);
    i915_ring_emit(d, z24_s8);
    i915_ring_commit(d);
    d->last_engine = 1u;
    return true;
}

// --- 3D Pipeline State Hooks ---
void i915_hw_set_3d_state(FbDev* self, uint32_t state_flags,
                          uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    d->state_flags = state_flags;
    d->sc_x = sx;
    d->sc_y = sy;
    d->sc_w = sw;
    d->sc_h = sh;
}

void i915_hw_set_alpha_func(FbDev* self, uint32_t func, uint8_t ref8) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    d->alpha_func = func & 7u;
    d->alpha_ref = ref8;
}

void i915_hw_set_fog(FbDev* self, bool enabled, uint32_t rgb) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    d->fog_enabled = enabled;
    d->fog_rgb = rgb & 0x00FFFFFFu;
}

void i915_hw_set_stencil(FbDev* self, uint32_t func, uint8_t ref, uint8_t mask, uint8_t writemask,
                         uint32_t sfail, uint32_t zfail, uint32_t zpass) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    d->stencil_func = func & 7u;
    d->stencil_ref = ref;
    d->stencil_mask = mask;
    d->stencil_writemask = writemask;
    d->stencil_sfail = sfail;
    d->stencil_zfail = zfail;
    d->stencil_zpass = zpass;
}

void i915_hw_set_z_format(FbDev* self, bool z24s8) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    d->z_is_24s8 = z24s8;
}

void i915_hw_set_tex_meta(FbDev* self, uint32_t unit, uint8_t fmt,
                          uint8_t mip_levels, const uint32_t mip_off[4]) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (unit >= 2u) return;
    I915TexMeta& tm = d->tex_meta[unit];
    tm.fmt = fmt;
    tm.mip_levels = (mip_levels >= 1u && mip_levels <= 5u) ? mip_levels : 1u;
    for (uint32_t i = 0; i < 4u; ++i) {
        tm.mip_off[i] = mip_off ? mip_off[i] : 0u;
    }
    d->cache_valid = false;
    d->last_tex0_off = 0xFFFFFFFFu;
    d->last_tex1_off = 0xFFFFFFFFu;
    d->last_tex_flags = 0xFFFFFFFFu;
}

// --- Gen3 3D State & Programmable Pixel Shader Emission ---
inline uint32_t i915_map_cmp_func(uint32_t gl_idx) {
    // 0=NEVER, 1=LESS, 2=EQUAL, 3=LEQUAL, 4=GREATER, 5=NOTEQUAL, 6=GEQUAL, 7=ALWAYS
    static constexpr uint32_t kMap[8] = {
        kCmpNever, kCmpLess, kCmpEqual, kCmpLequal,
        kCmpGreater, kCmpNotEqual, kCmpGequal, kCmpAlways
    };
    return kMap[gl_idx & 7u];
}

inline uint32_t i915_map_stencil_op(uint32_t op) {
    // 0=KEEP, 1=ZERO, 2=REPLACE, 3=INCR, 4=DECR, 5=INVERT
    static constexpr uint32_t kMap[6] = { 0u, 1u, 2u, 3u, 4u, 7u };
    return (op < 6u) ? kMap[op] : 0u;
}

inline uint32_t i915_depth_cmp_func(uint32_t sf) {
    if ((sf & abi::k3dStateDepthAlways) != 0u) return kCmpAlways;
    if ((sf & abi::k3dStateDepthGeq) != 0u)    return kCmpGequal;
    if ((sf & abi::k3dStateDepthGt) != 0u)     return kCmpGreater;
    if ((sf & abi::k3dStateDepthEq) != 0u)     return kCmpEqual;
    if ((sf & abi::k3dStateDepthNeq) != 0u)    return kCmpNotEqual;
    if ((sf & abi::k3dStateDepthLeq) != 0u)    return kCmpLequal;
    return kCmpLess;
}

struct PsSrc {
    uint32_t type;
    uint32_t nr;
    uint32_t x, y, z, w; // Each 4-bit: [3]=negate, [2:0]=swizzle
};

inline PsSrc ps_src_xyzw(uint32_t type, uint32_t nr, bool neg = false) {
    const uint32_t n = neg ? kPsNegate : 0u;
    return PsSrc{type, nr, kPsSwizX | n, kPsSwizY | n, kPsSwizZ | n, kPsSwizW | n};
}

inline PsSrc ps_src_splat(uint32_t type, uint32_t nr, uint32_t ch, bool neg = false) {
    const uint32_t c = (ch & 7u) | (neg ? kPsNegate : 0u);
    return PsSrc{type, nr, c, c, c, c};
}

inline PsSrc ps_src_zero() {
    return PsSrc{kPsRegR, 0u, kPsSwizZero, kPsSwizZero, kPsSwizZero, kPsSwizZero};
}

struct PsBuilder {
    uint32_t dwords[96]{}; // Up to 32 instructions (3 dwords each)
    uint32_t insn_count = 0u;

    void emit_dcl_t(uint32_t t_nr, uint32_t chan_mask) {
        const uint32_t dw0 = (kPsOpDcl << 24) | (kPsRegT << 19) | ((t_nr & 0x1Fu) << 14) | ((chan_mask & 0xFu) << 10);
        dwords[insn_count * 3u + 0u] = dw0;
        dwords[insn_count * 3u + 1u] = 0u;
        dwords[insn_count * 3u + 2u] = 0u;
        ++insn_count;
    }

    void emit_dcl_s(uint32_t s_nr) {
        // D0_SAMPLE_TYPE_2D = 0 << 22
        const uint32_t dw0 = (kPsOpDcl << 24) | (kPsRegS << 19) | ((s_nr & 0x1Fu) << 14);
        dwords[insn_count * 3u + 0u] = dw0;
        dwords[insn_count * 3u + 1u] = 0u;
        dwords[insn_count * 3u + 2u] = 0u;
        ++insn_count;
    }

    void emit_texld(uint32_t dst_type, uint32_t dst_nr, uint32_t s_nr, uint32_t t_nr) {
        const uint32_t dw0 = (kPsOpTexld << 24) | ((dst_type & 7u) << 19) | ((dst_nr & 0x1Fu) << 14) | (s_nr & 0xFu);
        const uint32_t dw1 = ((kPsRegT & 7u) << 29) | ((t_nr & 0x1Fu) << 24);
        dwords[insn_count * 3u + 0u] = dw0;
        dwords[insn_count * 3u + 1u] = dw1;
        dwords[insn_count * 3u + 2u] = 0u;
        ++insn_count;
    }

    void emit_arith(uint32_t op, uint32_t dst_type, uint32_t dst_nr, uint32_t mask, bool sat,
                    const PsSrc& s0, const PsSrc& s1, const PsSrc& s2) {
        const uint32_t dw0 = (op << 24) |
                             (sat ? (1u << 22) : 0u) |
                             ((dst_type & 7u) << 19) |
                             ((dst_nr & 0x1Fu) << 14) |
                             ((mask & 0xFu) << 10) |
                             ((s0.type & 7u) << 7) |
                             ((s0.nr & 0x1Fu) << 2);
        const uint32_t dw1 = ((s0.x & 0xFu) << 28) |
                             ((s0.y & 0xFu) << 24) |
                             ((s0.z & 0xFu) << 20) |
                             ((s0.w & 0xFu) << 16) |
                             ((s1.type & 7u) << 13) |
                             ((s1.nr & 0x1Fu) << 8) |
                             ((s1.x & 0xFu) << 4) |
                             (s1.y & 0xFu);
        const uint32_t dw2 = ((s1.z & 0xFu) << 28) |
                             ((s1.w & 0xFu) << 24) |
                             ((s2.type & 7u) << 21) |
                             ((s2.nr & 0x1Fu) << 16) |
                             ((s2.x & 0xFu) << 12) |
                             ((s2.y & 0xFu) << 8) |
                             ((s2.z & 0xFu) << 4) |
                             (s2.w & 0xFu);
        dwords[insn_count * 3u + 0u] = dw0;
        dwords[insn_count * 3u + 1u] = dw1;
        dwords[insn_count * 3u + 2u] = dw2;
        ++insn_count;
    }
};

void i915_emit_pixel_shader(I915Dev* d, uint32_t num_tmus, uint32_t tex1_flags) {
    // If a custom compiled TGSI fragment shader is bound, emit it directly.
    if (d->bound_fs_id != 0u) {
        for (size_t i = 0; i < kMaxI915Shaders; ++i) {
            if (d->shaders[i].valid && d->shaders[i].id == d->bound_fs_id && d->shaders[i].insn_count > 0u) {
                const uint32_t ckey = 0x80000000u | d->bound_fs_id;
                if (d->last_ps_key == ckey) return;
                const uint32_t n = d->shaders[i].insn_count;
                i915_ring_emit(d, k3dCmdPixelShaderProg | ((n * 3u - 1u) & 0x1FFu));
                for (uint32_t w = 0; w < n * 3u; ++w) i915_ring_emit(d, d->shaders[i].dwords[w]);
                d->last_ps_key = ckey;
                return;
            }
        }
    }

    const uint32_t st = d->state_flags;
    const bool t0_add   = (st & abi::k3dStateTexAdd) != 0u;
    const bool t0_mod2x = !t0_add && (st & abi::k3dStateTexMod2x) != 0u;
    const bool t1_decal = (num_tmus >= 2u) && ((tex1_flags & abi::kDualTex1Decal) != 0u);
    const bool t1_add   = (num_tmus >= 2u) && !t1_decal && ((tex1_flags & abi::kDualTex1Add) != 0u);
    const bool t1_mod2x = (num_tmus >= 2u) && !t1_decal && !t1_add && ((tex1_flags & abi::kDualTex1Mod2x) != 0u);
    const bool color_sum = (st & abi::k3dStateColorSum) != 0u;
    const bool fog      = d->fog_enabled;

    const uint32_t key = (num_tmus & 3u) |
                         (t0_add ? (1u << 2) : 0u) |
                         (t0_mod2x ? (1u << 3) : 0u) |
                         (t1_decal ? (1u << 4) : 0u) |
                         (t1_add ? (1u << 5) : 0u) |
                         (t1_mod2x ? (1u << 6) : 0u) |
                         (fog ? (1u << 7) : 0u) |
                         (color_sum ? (1u << 8) : 0u);

    // Emit fog constant C0 only when fog is enabled and fog color changed (or cache invalidated).
    if (fog && (!d->cache_valid || d->last_fog_rgb != d->fog_rgb)) {
        const float fr = static_cast<float>((d->fog_rgb >> 16) & 0xFFu) * (1.0f / 255.0f);
        const float fg = static_cast<float>((d->fog_rgb >> 8) & 0xFFu) * (1.0f / 255.0f);
        const float fb = static_cast<float>(d->fog_rgb & 0xFFu) * (1.0f / 255.0f);
        i915_ring_emit(d, k3dCmdFogColor | (d->fog_rgb & 0x00FFFFFFu));
        i915_ring_emit(d, k3dCmdPixelShaderConst | 4u); // 6 dwords total (len-2 = 4): mask + C0[4]
        i915_ring_emit(d, 1u); // Register mask: C0
        i915_ring_emit(d, f32_to_u32(fr));
        i915_ring_emit(d, f32_to_u32(fg));
        i915_ring_emit(d, f32_to_u32(fb));
        i915_ring_emit(d, f32_to_u32(1.0f));
        d->last_fog_rgb = d->fog_rgb;
    }

    if (d->last_ps_key == key) return;

    PsBuilder ps{};
    const PsSrc z = ps_src_zero();

    // Declarations
    ps.emit_dcl_t(kPsTDiffuse, kPsMaskAll);
    if (num_tmus >= 1u) {
        ps.emit_dcl_t(kPsTTex0, 0x3u); // XY
        ps.emit_dcl_s(0u);
    }
    if (num_tmus >= 2u) {
        ps.emit_dcl_t(kPsTTex1, 0x3u); // XY
        ps.emit_dcl_s(1u);
    }
    if (color_sum) {
        ps.emit_dcl_t(kPsTSpecular, kPsMaskRgb); // RGB secondary specular color
    }
    if (fog) {
        ps.emit_dcl_t(kPsTFogW, 0x1u); // X = fog factor
    }

    const bool post_stage = color_sum || fog;
    const uint32_t final_type = post_stage ? kPsRegR : kPsRegOc;
    const uint32_t final_nr = 0u;

    if (num_tmus == 0u) {
        // Gouraud-only: output diffuse color
        ps.emit_arith(kPsOpMov, final_type, final_nr, kPsMaskAll, true,
                      ps_src_xyzw(kPsRegT, kPsTDiffuse), z, z);
    } else if (num_tmus == 1u) {
        // Sample TMU0 -> R0
        ps.emit_texld(kPsRegR, 0u, 0u, kPsTTex0);
        if (t0_add) {
            ps.emit_arith(kPsOpAdd, final_type, final_nr, kPsMaskRgb, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegT, kPsTDiffuse), z);
            ps.emit_arith(kPsOpMul, final_type, final_nr, kPsMaskA, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegT, kPsTDiffuse), z);
        } else if (t0_mod2x) {
            ps.emit_arith(kPsOpMul, kPsRegR, 0u, kPsMaskAll, false,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegT, kPsTDiffuse), z);
            ps.emit_arith(kPsOpAdd, final_type, final_nr, kPsMaskRgb, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegR, 0u), z);
            ps.emit_arith(kPsOpMov, final_type, final_nr, kPsMaskA, true,
                          ps_src_xyzw(kPsRegR, 0u), z, z);
        } else {
            // Standard GL_MODULATE
            ps.emit_arith(kPsOpMul, final_type, final_nr, kPsMaskAll, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegT, kPsTDiffuse), z);
        }
    } else {
        // Dual-TMU: sample TMU0 -> R0, TMU1 -> R1
        ps.emit_texld(kPsRegR, 0u, 0u, kPsTTex0);
        ps.emit_texld(kPsRegR, 1u, 1u, kPsTTex1);

        // Stage 0: combine R0 with T_DIFFUSE -> R0
        if (t0_add) {
            ps.emit_arith(kPsOpAdd, kPsRegR, 0u, kPsMaskRgb, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegT, kPsTDiffuse), z);
            ps.emit_arith(kPsOpMul, kPsRegR, 0u, kPsMaskA, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegT, kPsTDiffuse), z);
        } else if (t0_mod2x) {
            ps.emit_arith(kPsOpMul, kPsRegR, 0u, kPsMaskAll, false,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegT, kPsTDiffuse), z);
            ps.emit_arith(kPsOpAdd, kPsRegR, 0u, kPsMaskRgb, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegR, 0u), z);
        } else {
            ps.emit_arith(kPsOpMul, kPsRegR, 0u, kPsMaskAll, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegT, kPsTDiffuse), z);
        }

        // Stage 1: combine R0 with R1 -> final
        if (t1_decal) {
            // GL_DECAL: rgb = R0.rgb + R1.a * (R1.rgb - R0.rgb), a = R0.a
            ps.emit_arith(kPsOpAdd, kPsRegR, 2u, kPsMaskRgb, false,
                          ps_src_xyzw(kPsRegR, 1u), ps_src_xyzw(kPsRegR, 0u, true), z);
            ps.emit_arith(kPsOpMad, final_type, final_nr, kPsMaskRgb, true,
                          ps_src_splat(kPsRegR, 1u, kPsSwizW), ps_src_xyzw(kPsRegR, 2u), ps_src_xyzw(kPsRegR, 0u));
            ps.emit_arith(kPsOpMov, final_type, final_nr, kPsMaskA, true,
                          ps_src_xyzw(kPsRegR, 0u), z, z);
        } else if (t1_add) {
            ps.emit_arith(kPsOpAdd, final_type, final_nr, kPsMaskRgb, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegR, 1u), z);
            ps.emit_arith(kPsOpMul, final_type, final_nr, kPsMaskA, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegR, 1u), z);
        } else if (t1_mod2x) {
            ps.emit_arith(kPsOpMul, kPsRegR, 0u, kPsMaskAll, false,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegR, 1u), z);
            ps.emit_arith(kPsOpAdd, final_type, final_nr, kPsMaskRgb, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegR, 0u), z);
            ps.emit_arith(kPsOpMov, final_type, final_nr, kPsMaskA, true,
                          ps_src_xyzw(kPsRegR, 0u), z, z);
        } else {
            ps.emit_arith(kPsOpMul, final_type, final_nr, kPsMaskAll, true,
                          ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegR, 1u), z);
        }
    }

    if (color_sum) {
        const uint32_t cs_dst = fog ? kPsRegR : kPsRegOc;
        ps.emit_arith(kPsOpAdd, cs_dst, 0u, kPsMaskRgb, true,
                      ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegT, kPsTSpecular), z);
        if (!fog) {
            ps.emit_arith(kPsOpMov, kPsRegOc, 0u, kPsMaskA, true,
                          ps_src_xyzw(kPsRegR, 0u), z, z);
        }
    }

    if (fog) {
        // Fog blend: oC.rgb = C0.rgb + T_FOG_W.x * (R0.rgb - C0.rgb), oC.a = R0.a
        ps.emit_arith(kPsOpAdd, kPsRegR, 2u, kPsMaskRgb, false,
                      ps_src_xyzw(kPsRegR, 0u), ps_src_xyzw(kPsRegConst, 0u, true), z);
        ps.emit_arith(kPsOpMad, kPsRegOc, 0u, kPsMaskRgb, true,
                      ps_src_splat(kPsRegT, kPsTFogW, kPsSwizX), ps_src_xyzw(kPsRegR, 2u),
                      ps_src_xyzw(kPsRegConst, 0u));
        ps.emit_arith(kPsOpMov, kPsRegOc, 0u, kPsMaskA, true,
                      ps_src_xyzw(kPsRegR, 0u), z, z);
    }

    const uint32_t total_insns = ps.insn_count;
    i915_ring_emit(d, k3dCmdPixelShaderProg | ((total_insns * 3u - 1u) & 0x1FFu));
    for (uint32_t i = 0; i < total_insns * 3u; ++i) {
        i915_ring_emit(d, ps.dwords[i]);
    }
    d->last_ps_key = key;
}

void i915_emit_tex_state(I915Dev* d, uint32_t num_tmus,
                         uint32_t tex0_off, uint32_t tex0_w, uint32_t tex0_h,
                         uint32_t tex1_off, uint32_t tex1_w, uint32_t tex1_h,
                         uint32_t tex1_flags) {
    if (num_tmus == 0u) return;
    const uint32_t st = d->state_flags;
    const uint32_t tex0_sf = st & (abi::k3dStateTexFilterLin | abi::k3dStateTexClampU |
                                   abi::k3dStateTexClampV | abi::k3dStateTexMirrorU |
                                   abi::k3dStateTexMirrorV | abi::k3dStateTexMipmap);
    const uint32_t cur_tex_flags = ((num_tmus & 3u) << 28) | tex0_sf |
                                   ((num_tmus >= 2u) ? (tex1_flags & 0x7Fu) : 0u);
    if (d->cache_valid &&
        d->last_tex_flags == cur_tex_flags &&
        d->last_tex0_off == tex0_off && d->last_tex0_w == tex0_w && d->last_tex0_h == tex0_h &&
        (num_tmus < 2u || (d->last_tex1_off == tex1_off && d->last_tex1_w == tex1_w && d->last_tex1_h == tex1_h))) {
        return;
    }

    const uint32_t mask = (num_tmus >= 2u) ? 0x3u : 0x1u;

    // 1. 3DSTATE_MAP_STATE
    i915_ring_emit(d, k3dCmdMapState | (3u * num_tmus));
    i915_ring_emit(d, mask);

    auto emit_map = [&](uint32_t unit, uint32_t off, uint32_t w, uint32_t h) {
        const I915TexMeta& tm = d->tex_meta[unit];
        uint32_t fmt_bits = (3u << 7) | (3u << 3); // MAPSURF_32BIT | MT_32BIT_ARGB8888
        uint32_t bpp_bytes = 4u;
        if (tm.fmt == 1u) {
            fmt_bits = (2u << 7) | (0u << 3); // MAPSURF_16BIT | MT_16BIT_RGB565
            bpp_bytes = 2u;
        } else if (tm.fmt == 2u) {
            fmt_bits = (2u << 7) | (2u << 3); // MAPSURF_16BIT | MT_16BIT_ARGB4444
            bpp_bytes = 2u;
        } else if (tm.fmt == 3u) {
            fmt_bits = (2u << 7) | (1u << 3); // MAPSURF_16BIT | MT_16BIT_ARGB1555
            bpp_bytes = 2u;
        }
        const uint32_t pitch_dwords = ((w * bpp_bytes) + 3u) >> 2;
        const uint32_t max_lod = (tm.mip_levels > 1u) ? (tm.mip_levels - 1u) : 0u;
        const uint32_t ms3 = (((h - 1u) & 0x7FFu) << 21) | (((w - 1u) & 0x7FFu) << 10) | fmt_bits;
        const uint32_t ms4 = (((pitch_dwords > 0u ? pitch_dwords - 1u : 0u) & 0x7FFu) << 21) |
                             ((max_lod & 0x3Fu) << 10);
        i915_ring_emit(d, off & ~3u);
        i915_ring_emit(d, ms3);
        i915_ring_emit(d, ms4);
    };

    emit_map(0u, tex0_off, tex0_w, tex0_h);
    if (num_tmus >= 2u) {
        emit_map(1u, tex1_off, tex1_w, tex1_h);
    }

    // 2. 3DSTATE_SAMPLER_STATE
    i915_ring_emit(d, k3dCmdSamplerState | (3u * num_tmus));
    i915_ring_emit(d, mask);

    auto emit_sampler = [&](uint32_t unit, bool lin, bool mip, uint32_t wrap_u, uint32_t wrap_v) {
        const uint32_t filt = lin ? 1u : 0u;
        const uint32_t mipf = (mip && d->tex_meta[unit].mip_levels > 1u) ? (lin ? 3u : 1u) : 0u;
        const uint32_t ss2 = (mipf << 24) | (filt << 20) | (filt << 17);
        const uint32_t ss3 = ((wrap_u & 7u) << 15) | ((wrap_v & 7u) << 12) | (2u << 9); // normalized coords
        i915_ring_emit(d, ss2);
        i915_ring_emit(d, ss3);
        i915_ring_emit(d, 0u); // border color
    };

    const uint32_t wrap0_u = (st & abi::k3dStateTexClampU) ? 2u : ((st & abi::k3dStateTexMirrorU) ? 1u : 0u);
    const uint32_t wrap0_v = (st & abi::k3dStateTexClampV) ? 2u : ((st & abi::k3dStateTexMirrorV) ? 1u : 0u);
    emit_sampler(0u, (st & abi::k3dStateTexFilterLin) != 0u, (st & abi::k3dStateTexMipmap) != 0u, wrap0_u, wrap0_v);

    if (num_tmus >= 2u) {
        const uint32_t wrap1_u = (tex1_flags & abi::kDualTex1ClampU) ? 2u : 0u;
        const uint32_t wrap1_v = (tex1_flags & abi::kDualTex1ClampV) ? 2u : 0u;
        emit_sampler(1u, (tex1_flags & abi::kDualTex1FilterLin) != 0u,
                     (tex1_flags & abi::kDualTex1Mipmap) != 0u, wrap1_u, wrap1_v);
    }

    d->last_tex0_off = tex0_off;
    d->last_tex0_w   = tex0_w;
    d->last_tex0_h   = tex0_h;
    if (num_tmus >= 2u) {
        d->last_tex1_off = tex1_off;
        d->last_tex1_w   = tex1_w;
        d->last_tex1_h   = tex1_h;
    }
    d->last_tex_flags = cur_tex_flags;
}

void i915_emit_3d_pipeline(I915Dev* d, uint32_t dst_vram_off, uint32_t pitch_px,
                           uint32_t z_vram_off, bool z_write,
                           uint32_t num_tmus, bool has_spec_fog,
                           uint32_t tex0_off, uint32_t tex0_w, uint32_t tex0_h,
                           uint32_t tex1_off, uint32_t tex1_w, uint32_t tex1_h,
                           uint32_t tex1_flags) {
    const bool use_z = (z_vram_off != 0xFFFFFFFFu);
    const uint32_t color_pitch_bytes = pitch_px * 4u;
    const uint32_t depth_pitch_bytes = d->z_is_24s8 ? (pitch_px * 4u) : (pitch_px * 2u);
    const uint32_t w = d->base.width ? d->base.width : 1024u;
    const uint32_t h = d->base.height ? d->base.height : 768u;
    const uint32_t st = d->state_flags;

    if (d->last_engine == 1u) {
        i915_ring_emit(d, kMiFlush);
        d->cache_valid = false;
    }
    d->last_engine = 2u;

    const uint32_t dst_aligned = dst_vram_off & ~0x3Fu;
    const uint32_t z_aligned = z_vram_off & ~0x3Fu;

    // 1. Color & Depth Buffer Info
    if (!d->cache_valid || d->last_dst_off != dst_aligned || d->last_pitch != pitch_px) {
        i915_ring_emit(d, k3dCmdBufInfo);
        i915_ring_emit(d, kBuf3dIdColorBack | (color_pitch_bytes & 0x3FFCu));
        i915_ring_emit(d, dst_aligned);
        d->last_dst_off = dst_aligned;
    }

    if (use_z && (!d->cache_valid || d->last_z_off != z_aligned || d->last_pitch != pitch_px || d->last_z24s8 != d->z_is_24s8)) {
        i915_ring_emit(d, k3dCmdBufInfo);
        i915_ring_emit(d, kBuf3dIdDepth | (depth_pitch_bytes & 0x3FFCu));
        i915_ring_emit(d, z_aligned);
        d->last_z_off = z_aligned;
    }

    // 2. Destination Buffer Variables
    if (!d->cache_valid || d->last_z24s8 != d->z_is_24s8) {
        const uint32_t dst_vars = kDstOrgHortBiasHalf | kDstOrgVertBiasHalf | kColrBufArgb8888 |
                                  (d->z_is_24s8 ? kDepthFrmt24Fixed8Other : kDepthFrmt16Fixed);
        i915_ring_emit(d, k3dCmdDstBufVars);
        i915_ring_emit(d, dst_vars);
        d->last_z24s8 = d->z_is_24s8;
    }
    d->last_pitch = pitch_px;

    // 3. Draw Rectangle, Rasterization Rules, Coordinate Bindings & Scissor Rectangle
    if (!d->cache_valid) {
        // OpenGL pixel-center & top-left fill convention
        i915_ring_emit(d, k3dCmdRasterRules | (1u << 12) | (1u << 10) | (1u << 8) | (0u << 0));
        // Default 1:1 texture coordinate set bindings (TC0 -> S0, TC1 -> S1)
        i915_ring_emit(d, k3dCmdCoordSetBindings | (1u << 3) | (0u << 0));
        // Clear stale stipple / logic-op modes
        i915_ring_emit(d, k3dCmdModes4);
        i915_ring_emit(d, k3dCmdDrawRect);
        i915_ring_emit(d, 0u);
        i915_ring_emit(d, 0u);
        i915_ring_emit(d, (((h - 1u) & 0xFFFFu) << 16) | ((w - 1u) & 0xFFFFu));
        i915_ring_emit(d, 0u);
    }

    const bool sc_on = ((st & abi::k3dStateScissor) != 0u) && d->sc_w > 0u && d->sc_h > 0u;
    if (sc_on) {
        const uint32_t x0 = d->sc_x;
        const uint32_t y0 = d->sc_y;
        const uint32_t x1 = d->sc_x + d->sc_w - 1u;
        const uint32_t y1 = d->sc_y + d->sc_h - 1u;
        const uint32_t sc_xy = ((y0 & 0xFFFFu) << 16) | (x0 & 0xFFFFu);
        const uint32_t sc_wh = ((y1 & 0xFFFFu) << 16) | (x1 & 0xFFFFu);
        if (!d->cache_valid || !d->last_sc_en || d->last_sc_xy != sc_xy || d->last_sc_wh != sc_wh) {
            i915_ring_emit(d, k3dCmdScissorRect0);
            i915_ring_emit(d, sc_xy);
            i915_ring_emit(d, sc_wh);
            i915_ring_emit(d, k3dCmdScissorEnable | 1u);
            d->last_sc_en = true;
            d->last_sc_xy = sc_xy;
            d->last_sc_wh = sc_wh;
        }
    } else if (!d->cache_valid || d->last_sc_en) {
        i915_ring_emit(d, k3dCmdScissorEnable);
        d->last_sc_en = false;
    }

    // 4. LOAD_STATE_IMMEDIATE_1 (S2, S4, S5, S6, S7)
    const uint32_t s2 = (num_tmus == 0u) ? 0xFFFFFFFFu
                      : ((num_tmus == 1u) ? 0xFFFFFFF0u : 0xFFFFFF00u);
    uint32_t s4 = kS4VfmtXyzw | kS4VfmtColor | kS4CullModeNone | (1u << 16);
    if (has_spec_fog) s4 |= kS4VfmtSpecFog;

    const bool stencil_on = use_z && d->z_is_24s8 && ((st & abi::k3dStateStencilTest) != 0u);
    uint32_t s5 = 0u;
    if (stencil_on) {
        s5 = (static_cast<uint32_t>(d->stencil_ref) << 24) |
             (static_cast<uint32_t>(d->stencil_mask) << 16) |
             (static_cast<uint32_t>(d->stencil_writemask) << 8) |
             kS5StencilTestEn |
             (d->stencil_writemask != 0u ? kS5StencilWriteEn : 0u);
    }

    uint32_t s6 = kS6ColorWriteEn;
    if ((st & abi::k3dStateAlphaTest) != 0u) {
        s6 |= kS6AlphaTestEn |
              (i915_map_cmp_func(d->alpha_func) << 28) |
              (static_cast<uint32_t>(d->alpha_ref) << 20);
    }
    if (use_z) {
        s6 |= kS6DepthTestEn | (i915_depth_cmp_func(st) << 16);
        if (z_write) s6 |= kS6DepthWriteEn;
    }
    if ((st & abi::k3dStateBlend) != 0u) {
        uint32_t src_f = kBlendSrcAlpha;
        uint32_t dst_f = kBlendInvSrcAlpha;
        if ((st & abi::k3dStateBlendMul2x) != 0u) {
            src_f = kBlendDstColor;
            dst_f = kBlendSrcColor;
        } else if ((st & abi::k3dStateBlendMul) != 0u) {
            src_f = kBlendDstColor;
            dst_f = kBlendZero;
        } else if ((st & abi::k3dStateBlendSrcCol) != 0u) {
            src_f = kBlendInvDstColor;
            dst_f = kBlendInvSrcColor;
        } else if ((st & abi::k3dStateBlendDstA) != 0u) {
            src_f = kBlendDstAlpha;
            dst_f = kBlendInvDstAlpha;
        } else if ((st & abi::k3dStateBlendAdd) != 0u) {
            src_f = kBlendOne;
            dst_f = kBlendOne;
        }
        s6 |= kS6CbufBlendEn | (src_f << 8) | (dst_f << 4);
    }

    uint32_t s7 = 0u;
    if (stencil_on) {
        s7 = (i915_map_cmp_func(d->stencil_func) << 29) |
             (i915_map_stencil_op(d->stencil_sfail) << 26) |
             (i915_map_stencil_op(d->stencil_zfail) << 23) |
             (i915_map_stencil_op(d->stencil_zpass) << 20);
    }

    if (!d->cache_valid || s2 != d->last_s2 || s4 != d->last_s4 || s5 != d->last_s5 ||
        s6 != d->last_s6 || s7 != d->last_s7) {
        i915_ring_emit(d, k3dCmdLoadStateImm1 | kI1LoadS2 | kI1LoadS4 | kI1LoadS5 | kI1LoadS6 | kI1LoadS7 | 4u);
        i915_ring_emit(d, s2);
        i915_ring_emit(d, s4);
        i915_ring_emit(d, s5);
        i915_ring_emit(d, s6);
        i915_ring_emit(d, s7);
        d->last_s2 = s2;
        d->last_s4 = s4;
        d->last_s5 = s5;
        d->last_s6 = s6;
        d->last_s7 = s7;
    }

    // 5. Texture Map & Sampler State + Programmable Pixel Shader
    i915_emit_tex_state(d, num_tmus, tex0_off, tex0_w, tex0_h, tex1_off, tex1_w, tex1_h, tex1_flags);
    i915_emit_pixel_shader(d, num_tmus, tex1_flags);
    d->cache_valid = true;
}

// --- Hardware 3D Draw Hooks ---
bool i915_hw_draw_gouraud_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                              uint32_t z_vram_off, bool z_write,
                              int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0,
                              int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1,
                              int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->ring_ready || pitch_px == 0u || dst_vram_off >= d->base.vram_bytes) return false;
    const bool use_z = (z_vram_off != 0xFFFFFFFFu);
    if (use_z && z_vram_off >= d->base.vram_bytes) return false;

    const bool fog = d->fog_enabled;
    const uint32_t vtx_dwords = fog ? 6u : 5u;
    if (!i915_ring_wait_space(d, 192u + 3u * vtx_dwords)) return false;

    i915_emit_3d_pipeline(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                          0u, fog, 0u, 0u, 0u, 0u, 0u, 0u, 0u);

    const uint32_t total_vtx_dw = 3u * vtx_dwords;
    i915_ring_emit(d, k3dCmdPrimitive | ((total_vtx_dw - 1u) & 0x3FFFFu));

    auto emit_v = [&](int32_t vx, int32_t vy, int32_t vz, uint32_t rgb) {
        const float zf = static_cast<float>(vz < 0 ? 0 : (vz > 65535 ? 65535 : vz)) * (1.0f / 65535.0f);
        i915_ring_emit(d, f32_to_u32(static_cast<float>(vx)));
        i915_ring_emit(d, f32_to_u32(static_cast<float>(vy)));
        i915_ring_emit(d, f32_to_u32(zf));
        i915_ring_emit(d, f32_to_u32(1.0f));
        i915_ring_emit(d, (rgb & 0xFF000000u) ? rgb : (0xFF000000u | rgb));
        if (fog) i915_ring_emit(d, 0xFF000000u);
    };
    emit_v(x0, y0, z0, rgb0);
    emit_v(x1, y1, z1, rgb1);
    emit_v(x2, y2, z2, rgb2);
    i915_ring_commit(d);
    return true;
}

bool i915_hw_draw_tex_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                          uint32_t z_vram_off, bool z_write,
                          uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                          int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0, int32_t u0, int32_t v0, int32_t q0,
                          int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1, int32_t u1, int32_t v1, int32_t q1,
                          int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2, int32_t u2, int32_t v2, int32_t q2) {
    abi::GpuTexVertex3dZ verts[3]{
        {x0, y0, z0, rgb0, u0, v0, q0},
        {x1, y1, z1, rgb1, u1, v1, q1},
        {x2, y2, z2, rgb2, u2, v2, q2},
    };
    return self->hw_draw_tex_tris(self, dst_vram_off, pitch_px, z_vram_off, z_write,
                                  tex_vram_off, tex_w, tex_h, verts, 1u);
}

bool i915_hw_draw_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                           uint32_t z_vram_off, bool z_write,
                           uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                           const abi::GpuTexVertex3dZ* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->ring_ready || !verts || tri_count == 0u || pitch_px == 0u) return false;
    if (tex_w == 0u || tex_h == 0u || tex_w > 2048u || tex_h > 2048u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex_vram_off >= d->base.vram_bytes) return false;
    const bool use_z = (z_vram_off != 0xFFFFFFFFu);
    if (use_z && z_vram_off >= d->base.vram_bytes) return false;

    const bool fog = d->fog_enabled;
    const uint32_t vtx_dwords = fog ? 8u : 7u; // XYZW + COLOR + [SPEC_FOG] + UV0
    const uint32_t max_tris_per_chunk = 128u;
    const float inv_65536 = 1.0f / 65536.0f;

    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_tris_per_chunk) ? max_tris_per_chunk : (tri_count - done);
        const uint32_t vtx_total_dw = batch * 3u * vtx_dwords;
        const uint32_t resets_before = d->ring_reset_count;
        if (!i915_ring_wait_space(d, 192u + vtx_total_dw)) return false;

        if (done == 0u || d->ring_reset_count != resets_before) {
            i915_emit_3d_pipeline(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                                  1u, fog, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u);
        }

        i915_ring_emit(d, k3dCmdPrimitive | ((vtx_total_dw - 1u) & 0x3FFFFu));
        const abi::GpuTexVertex3dZ* vp = verts + done * 3u;
        for (uint32_t i = 0; i < batch * 3u; ++i) {
            const auto& v = vp[i];
            const float zf = static_cast<float>(v.z < 0 ? 0 : (v.z > 65535 ? 65535 : v.z)) * (1.0f / 65535.0f);
            const float wf = (v.q > 0) ? (static_cast<float>(v.q) * inv_65536) : 1.0f;
            i915_ring_emit(d, f32_to_u32(static_cast<float>(v.x)));
            i915_ring_emit(d, f32_to_u32(static_cast<float>(v.y)));
            i915_ring_emit(d, f32_to_u32(zf));
            i915_ring_emit(d, f32_to_u32(wf));
            i915_ring_emit(d, (v.rgb & 0xFF000000u) ? v.rgb : (0xFF000000u | v.rgb));
            if (fog) i915_ring_emit(d, 0xFF000000u);
            i915_ring_emit(d, f32_to_u32(static_cast<float>(v.u) * inv_65536));
            i915_ring_emit(d, f32_to_u32(static_cast<float>(v.v) * inv_65536));
        }
        i915_ring_commit(d);
        done += batch;
    }
    return true;
}

bool i915_hw_draw_dual_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                uint32_t z_vram_off, bool z_write,
                                uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                uint32_t tex1_flags,
                                const abi::GpuDualTexVertex3dZ* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->ring_ready || !verts || tri_count == 0u || pitch_px == 0u) return false;
    if (tex0_w == 0u || tex0_h == 0u || tex0_w > 2048u || tex0_h > 2048u) return false;
    if (tex1_w == 0u || tex1_h == 0u || tex1_w > 2048u || tex1_h > 2048u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex0_vram_off >= d->base.vram_bytes ||
        tex1_vram_off >= d->base.vram_bytes) return false;
    const bool use_z = (z_vram_off != 0xFFFFFFFFu);
    if (use_z && z_vram_off >= d->base.vram_bytes) return false;

    const bool fog = d->fog_enabled;
    const uint32_t vtx_dwords = fog ? 10u : 9u; // XYZW + COLOR + [SPEC_FOG] + UV0 + UV1
    const uint32_t max_tris_per_chunk = 96u;
    const float inv_65536 = 1.0f / 65536.0f;

    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_tris_per_chunk) ? max_tris_per_chunk : (tri_count - done);
        const uint32_t vtx_total_dw = batch * 3u * vtx_dwords;
        const uint32_t resets_before = d->ring_reset_count;
        if (!i915_ring_wait_space(d, 192u + vtx_total_dw)) return false;

        if (done == 0u || d->ring_reset_count != resets_before) {
            i915_emit_3d_pipeline(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                                  2u, fog, tex0_vram_off, tex0_w, tex0_h,
                                  tex1_vram_off, tex1_w, tex1_h, tex1_flags);
        }

        i915_ring_emit(d, k3dCmdPrimitive | ((vtx_total_dw - 1u) & 0x3FFFFu));
        const abi::GpuDualTexVertex3dZ* vp = verts + done * 3u;
        for (uint32_t i = 0; i < batch * 3u; ++i) {
            const auto& v = vp[i];
            const float zf = static_cast<float>(v.z < 0 ? 0 : (v.z > 65535 ? 65535 : v.z)) * (1.0f / 65535.0f);
            const float wf = (v.q > 0) ? (static_cast<float>(v.q) * inv_65536) : 1.0f;
            i915_ring_emit(d, f32_to_u32(static_cast<float>(v.x)));
            i915_ring_emit(d, f32_to_u32(static_cast<float>(v.y)));
            i915_ring_emit(d, f32_to_u32(zf));
            i915_ring_emit(d, f32_to_u32(wf));
            i915_ring_emit(d, (v.rgb & 0xFF000000u) ? v.rgb : (0xFF000000u | v.rgb));
            if (fog) i915_ring_emit(d, 0xFF000000u);
            i915_ring_emit(d, f32_to_u32(static_cast<float>(v.u0) * inv_65536));
            i915_ring_emit(d, f32_to_u32(static_cast<float>(v.v0) * inv_65536));
            i915_ring_emit(d, f32_to_u32(static_cast<float>(v.u1) * inv_65536));
            i915_ring_emit(d, f32_to_u32(static_cast<float>(v.v1) * inv_65536));
        }
        i915_ring_commit(d);
        done += batch;
    }
    return true;
}

bool i915_hw_draw_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                             uint32_t z_vram_off, bool z_write,
                             uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                             const abi::GpuWarpVtx1F* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->ring_ready || !verts || tri_count == 0u || pitch_px == 0u) return false;
    if (tex_w == 0u || tex_h == 0u || tex_w > 2048u || tex_h > 2048u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex_vram_off >= d->base.vram_bytes) return false;
    const bool use_z = (z_vram_off != 0xFFFFFFFFu);
    if (use_z && z_vram_off >= d->base.vram_bytes) return false;

    // GpuWarpVtx1F (8 dwords: x, y, z, rhw, color, specular/fog, u0, v0) matches Gen3 S4+S2 directly.
    const uint32_t vtx_dwords = 8u;
    const uint32_t max_tris_per_chunk = 128u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_tris_per_chunk) ? max_tris_per_chunk : (tri_count - done);
        const uint32_t vtx_total_dw = batch * 3u * vtx_dwords;
        const uint32_t resets_before = d->ring_reset_count;
        if (!i915_ring_wait_space(d, 192u + vtx_total_dw)) return false;

        if (done == 0u || d->ring_reset_count != resets_before) {
            i915_emit_3d_pipeline(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                                  1u, true, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u);
        }

        i915_ring_emit(d, k3dCmdPrimitive | ((vtx_total_dw - 1u) & 0x3FFFFu));
        const auto* src = reinterpret_cast<const uint32_t*>(verts + done * 3u);
        for (uint32_t i = 0; i < vtx_total_dw; ++i) {
            i915_ring_emit(d, src[i]);
        }
        i915_ring_commit(d);
        done += batch;
    }
    return true;
}

bool i915_hw_draw_dual_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                  uint32_t z_vram_off, bool z_write,
                                  uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                  uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                  uint32_t tex1_flags,
                                  const abi::GpuWarpVtx2F* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!d->ring_ready || !verts || tri_count == 0u || pitch_px == 0u) return false;
    if (tex0_w == 0u || tex0_h == 0u || tex0_w > 2048u || tex0_h > 2048u) return false;
    if (tex1_w == 0u || tex1_h == 0u || tex1_w > 2048u || tex1_h > 2048u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex0_vram_off >= d->base.vram_bytes ||
        tex1_vram_off >= d->base.vram_bytes) return false;
    const bool use_z = (z_vram_off != 0xFFFFFFFFu);
    if (use_z && z_vram_off >= d->base.vram_bytes) return false;

    // GpuWarpVtx2F (10 dwords: x, y, z, rhw, color, specular/fog, u0, v0, u1, v1) matches Gen3 S4+S2 directly.
    const uint32_t vtx_dwords = 10u;
    const uint32_t max_tris_per_chunk = 96u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_tris_per_chunk) ? max_tris_per_chunk : (tri_count - done);
        const uint32_t vtx_total_dw = batch * 3u * vtx_dwords;
        const uint32_t resets_before = d->ring_reset_count;
        if (!i915_ring_wait_space(d, 192u + vtx_total_dw)) return false;

        if (done == 0u || d->ring_reset_count != resets_before) {
            i915_emit_3d_pipeline(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                                  2u, true, tex0_vram_off, tex0_w, tex0_h,
                                  tex1_vram_off, tex1_w, tex1_h, tex1_flags);
        }

        i915_ring_emit(d, k3dCmdPrimitive | ((vtx_total_dw - 1u) & 0x3FFFFu));
        const auto* src = reinterpret_cast<const uint32_t*>(verts + done * 3u);
        for (uint32_t i = 0; i < vtx_total_dw; ++i) {
            i915_ring_emit(d, src[i]);
        }
        i915_ring_commit(d);
        done += batch;
    }
    return true;
}

bool i915_hw_upload_tex(FbDev* self, uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                        uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                        const uint32_t* pixels) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (!upload_tex_linear(d->base.pixels, d->base.vram_bytes, tex_vram_off, tex_w, tex_h,
                           x, y, w, h, pixels)) {
        return false;
    }
    i915_mb();
    if (d->ring_ready && d->last_engine == 2u) {
        if (i915_ring_wait_space(d, 2u)) {
            i915_ring_emit(d, kMiFlush); // Invalidate Gen3 texture & map caches
            i915_ring_commit(d);
        }
    }
    return true;
}

// Minimal TGSI Fragment Shader -> Intel Gen3 Pixel Shader ISA compiler
bool i915_map_tgsi_reg(const TgsiReg& reg, uint32_t* out_type, uint32_t* out_nr,
                       uint32_t* out_mask, PsSrc* out_src) {
    uint32_t rtype = kPsRegR;
    uint32_t rnr = reg.idx;
    switch (reg.file) {
        case TgsiRegFile::kOut:   rtype = kPsRegOc; rnr = 0u; break;
        case TgsiRegFile::kTemp:  rtype = kPsRegR;  rnr &= 3u; break;
        case TgsiRegFile::kIn:
            rtype = kPsRegT;
            if (rnr == 0u)      rnr = kPsTDiffuse;
            else if (rnr == 1u) rnr = kPsTTex0;
            else if (rnr == 2u) rnr = kPsTTex1;
            else if (rnr == 3u) rnr = kPsTSpecular;
            break;
        case TgsiRegFile::kConst: rtype = kPsRegConst; break;
        case TgsiRegFile::kSamp:  rtype = kPsRegS; break;
        default: return false;
    }
    PsSrc src{};
    src.type = rtype;
    src.nr = rnr;
    const uint32_t neg_bit = reg.neg ? kPsNegate : 0u;
    src.x = static_cast<uint32_t>(reg.swiz[0]) | neg_bit;
    src.y = static_cast<uint32_t>(reg.swiz[1]) | neg_bit;
    src.z = static_cast<uint32_t>(reg.swiz[2]) | neg_bit;
    src.w = static_cast<uint32_t>(reg.swiz[3]) | neg_bit;

    if (out_type) *out_type = rtype;
    if (out_nr)   *out_nr = rnr;
    if (out_mask) *out_mask = reg.mask;
    if (out_src)  *out_src = src;
    return true;
}

bool i915_hw_create_shader(FbDev* self, uint32_t shader_id, uint32_t stage,
                           const char* tgsi, size_t len) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    // Stage 1 = fragment shader (Gen3 has programmable pixel shaders, fixed-function vertex pipeline)
    if (stage != 1u || shader_id == 0u || !tgsi || len == 0u) return false;

    PsBuilder ps{};
    ps.emit_dcl_t(kPsTDiffuse, kPsMaskAll);
    ps.emit_dcl_t(kPsTTex0, 0x3u);
    ps.emit_dcl_s(0u);
    ps.emit_dcl_t(kPsTTex1, 0x3u);
    ps.emit_dcl_s(1u);
    const PsSrc z = ps_src_zero();

    size_t pos = 0;
    uint32_t emitted = 0u;
    while (pos < len && ps.insn_count < 31u) {
        size_t nl = pos;
        while (nl < len && tgsi[nl] != '\n') ++nl;
        TgsiInsn ins{};
        const bool ok = tgsi_parse_line(tgsi + pos, nl - pos, &ins);
        pos = (nl < len) ? (nl + 1u) : len;
        if (!ok) continue;

        if (ins.op == TgsiOp::kKil && ins.num_ops >= 1u) {
            uint32_t dt = 0, dn = 0;
            if (i915_map_tgsi_reg(ins.ops[0], &dt, &dn, nullptr, nullptr)) {
                ps.emit_arith(kPsOpTexkill, dt, dn, kPsMaskAll, false, z, z, z);
                ++emitted;
            }
            continue;
        }
        if (ins.op == TgsiOp::kTex && ins.num_ops >= 3u) {
            uint32_t dt = 0, dn = 0, tt = 0, tn = 0, st = 0, sn = 0;
            if (i915_map_tgsi_reg(ins.ops[0], &dt, &dn, nullptr, nullptr) &&
                i915_map_tgsi_reg(ins.ops[1], &tt, &tn, nullptr, nullptr) &&
                i915_map_tgsi_reg(ins.ops[2], &st, &sn, nullptr, nullptr)) {
                ps.emit_texld(dt, dn, sn & 0xFu, tn & 0x1Fu);
                ++emitted;
            }
            continue;
        }

        uint32_t ps_op = 0xFFu;
        bool is_sub = false;
        switch (ins.op) {
            case TgsiOp::kMov: ps_op = kPsOpMov; break;
            case TgsiOp::kAdd: ps_op = kPsOpAdd; break;
            case TgsiOp::kSub: ps_op = kPsOpAdd; is_sub = true; break;
            case TgsiOp::kMul: ps_op = kPsOpMul; break;
            case TgsiOp::kMad: ps_op = kPsOpMad; break;
            case TgsiOp::kDp3: ps_op = kPsOpDp3; break;
            case TgsiOp::kDp4: ps_op = kPsOpDp4; break;
            case TgsiOp::kMax: ps_op = kPsOpMax; break;
            case TgsiOp::kMin: ps_op = kPsOpMin; break;
            case TgsiOp::kRcp: ps_op = kPsOpRcp; break;
            case TgsiOp::kRsq: ps_op = kPsOpRsq; break;
            default: break;
        }
        if (ps_op != 0xFFu && ins.num_ops >= 2u) {
            uint32_t dt = 0, dn = 0, dmask = kPsMaskAll;
            PsSrc s0 = z, s1 = z, s2 = z;
            if (!i915_map_tgsi_reg(ins.ops[0], &dt, &dn, &dmask, nullptr)) continue;
            if (!i915_map_tgsi_reg(ins.ops[1], nullptr, nullptr, nullptr, &s0)) continue;
            if (ins.num_ops >= 3u) (void)i915_map_tgsi_reg(ins.ops[2], nullptr, nullptr, nullptr, &s1);
            if (ins.num_ops >= 4u) (void)i915_map_tgsi_reg(ins.ops[3], nullptr, nullptr, nullptr, &s2);
            if (is_sub) {
                s1.x ^= kPsNegate; s1.y ^= kPsNegate; s1.z ^= kPsNegate; s1.w ^= kPsNegate;
            }
            ps.emit_arith(ps_op, dt, dn, dmask, ins.sat, s0, s1, s2);
            ++emitted;
        }
    }
    if (emitted == 0u) return false;

    size_t slot = kMaxI915Shaders;
    for (size_t i = 0; i < kMaxI915Shaders; ++i) {
        if (d->shaders[i].valid && d->shaders[i].id == shader_id) { slot = i; break; }
        if (!d->shaders[i].valid && slot == kMaxI915Shaders) slot = i;
    }
    if (slot >= kMaxI915Shaders) slot = 0u;
    d->shaders[slot].valid = true;
    d->shaders[slot].id = shader_id;
    d->shaders[slot].insn_count = ps.insn_count;
    for (uint32_t i = 0; i < ps.insn_count * 3u; ++i) d->shaders[slot].dwords[i] = ps.dwords[i];
    if (d->bound_fs_id == shader_id) d->last_ps_key = 0xFFFFFFFFu;
    return true;
}

bool i915_hw_bind_shader(FbDev* self, uint32_t stage, uint32_t shader_id) {
    auto* d = reinterpret_cast<I915Dev*>(self);
    if (stage != 1u) return false;
    d->bound_fs_id = shader_id;
    d->last_ps_key = 0xFFFFFFFFu;
    return true;
}

const char* i915_chip_name(uint16_t dev_id, I915Gen* out_gen) {
    switch (dev_id) {
        case abi::kPciDevIntelI915G:
        case abi::kPciDevIntelI915GV:
        case abi::kPciDevIntelI915GM:
            *out_gen = I915Gen::kI915;
            return "intel-i915";
        case abi::kPciDevIntelI945G:
        case abi::kPciDevIntelI945GM:
        case abi::kPciDevIntelI945GME:
            *out_gen = I915Gen::kI945;
            return "intel-i945";
        case abi::kPciDevIntelQ35:
        case abi::kPciDevIntelG33:
        case abi::kPciDevIntelQ33:
            *out_gen = I915Gen::kG33;
            return "intel-g33";
        case abi::kPciDevIntelPnvD:
        case abi::kPciDevIntelPnvM:
            *out_gen = I915Gen::kPnv;
            return "intel-pnv";
        default:
            *out_gen = I915Gen::kI915;
            return "intel-i915";
    }
}

} // namespace

FbDev* probe_intel_i915_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.mmio_va == 0 || pinfo.mmio2_va == 0) return nullptr;

    I915Dev& d = g_i915;
    d = I915Dev{};
    d.mmio = static_cast<uintptr_t>(pinfo.mmio2_va);
    d.ring = &ring;
    d.device_id = pinfo.device;
    d.irq = pinfo.irq;

    const char* name = i915_chip_name(pinfo.device, &d.gen);

    // Mapped linear GMADR graphics aperture (up to 32 MiB mapped by kernel).
    // Reserve top 48 KiB: 16 KiB HW cursor at [vram-16K..vram) and 32 KiB PRB0 ring at [vram-48K..vram-16K).
    constexpr size_t kDefaultVramBytes = 32u * 1024u * 1024u;
    constexpr size_t kCursorReserveBytes = 16384u;
    constexpr size_t kTailReserveBytes = kRingBytes + kCursorReserveBytes; // 48 KiB

    // Verify GTT enable status via PGETBL_CTL and clamp usable VRAM if readable GTT has <32 MiB valid.
    d.gtt_enabled = (r32(d.mmio, kRegPgetblCtl) & kPgetblEnabled) != 0u;
    if (is_g33_or_pnv(d.gen) && pinfo.bar0_size > kGttMmioOffG33) {
        uintptr_t mapped_bar0 = (pinfo.bar0_size < kMmioMappedCap) ? pinfo.bar0_size : kMmioMappedCap;
        if (pinfo.mmio_va > pinfo.mmio2_va) {
            const uintptr_t gap = static_cast<uintptr_t>(pinfo.mmio_va - pinfo.mmio2_va);
            if (mapped_bar0 > gap) mapped_bar0 = gap;
        }
        if (mapped_bar0 > kGttMmioOffG33) {
            d.gtt_va = d.mmio + kGttMmioOffG33;
            d.gtt_max_entries = static_cast<uint32_t>((mapped_bar0 - kGttMmioOffG33) / 4u);
        }
    }
    size_t total_vram_bytes = kDefaultVramBytes;
    if (d.gtt_enabled && d.gtt_va != 0) {
        const uint32_t max_pages = static_cast<uint32_t>(kDefaultVramBytes / 4096u);
        d.gtt_valid_pages = i915_gtt_count_valid_pages(&d, max_pages);
        if (d.gtt_valid_pages > 0u) {
            const size_t gtt_bytes = static_cast<size_t>(d.gtt_valid_pages) * 4096u;
            if (gtt_bytes < total_vram_bytes && gtt_bytes > kTailReserveBytes) {
                total_vram_bytes = gtt_bytes;
            }
        }
    }

    // Record BIOS-active LVDS / SDVO / HDMI outputs.
    d.lvds_active  = (r32(d.mmio, kRegLvds) & kLvdsPortEn) != 0u;
    d.sdvob_active = (r32(d.mmio, kRegSdvob) & (kSdvoEnable | kSdvoDetected)) != 0u;
    d.sdvoc_active = (r32(d.mmio, kRegSdvoc) & (kSdvoEnable | kSdvoDetected)) != 0u;

    d.base.name        = name;
    d.base.hw_present  = true;
    d.base.hw_2d_accel = true;
    d.base.hw_3d_accel = true;
    d.base.hw_warp1    = true;
    d.base.hw_dual_tex = true;
    d.base.hw_tex16    = true;
    d.base.hw_stencil  = true;
    d.base.hw_cursor   = true;
    d.base.pixels      = reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(pinfo.mmio_va));
    d.cursor_vram_off  = static_cast<uint32_t>(total_vram_bytes - kCursorReserveBytes);
    d.ring_gtt_off     = static_cast<uint32_t>(total_vram_bytes - kTailReserveBytes);
    d.ring_va          = static_cast<uintptr_t>(pinfo.mmio_va) + d.ring_gtt_off;
    d.base.vram_bytes  = total_vram_bytes - kTailReserveBytes;

    d.base.hw_fill_rect            = i915_hw_fill_rect;
    d.base.hw_blit_2d              = i915_hw_blit_2d;
    d.base.hw_blit_mono1bpp        = i915_hw_blit_mono1bpp;
    d.base.hw_set_mode             = i915_hw_set_mode;
    d.base.hw_set_scanout          = i915_hw_set_scanout;
    d.base.hw_wait_idle            = i915_wait_idle;
    d.base.hw_clear_z16            = i915_hw_clear_z16;
    d.base.hw_clear_z24s8          = i915_hw_clear_z24s8;
    d.base.hw_draw_gouraud_tri     = i915_hw_draw_gouraud_tri;
    d.base.hw_draw_tex_tri         = i915_hw_draw_tex_tri;
    d.base.hw_draw_tex_tris        = i915_hw_draw_tex_tris;
    d.base.hw_draw_dual_tex_tris   = i915_hw_draw_dual_tex_tris;
    d.base.hw_draw_tex_tris_f      = i915_hw_draw_tex_tris_f;
    d.base.hw_draw_dual_tex_tris_f = i915_hw_draw_dual_tex_tris_f;
    d.base.hw_upload_tex           = i915_hw_upload_tex;
    d.base.hw_set_3d_state         = i915_hw_set_3d_state;
    d.base.hw_set_alpha_func       = i915_hw_set_alpha_func;
    d.base.hw_set_fog              = i915_hw_set_fog;
    d.base.hw_set_stencil          = i915_hw_set_stencil;
    d.base.hw_set_z_format         = i915_hw_set_z_format;
    d.base.hw_set_tex_meta         = i915_hw_set_tex_meta;
    d.base.hw_create_shader        = i915_hw_create_shader;
    d.base.hw_bind_shader          = i915_hw_bind_shader;
    d.base.hw_cursor_set           = i915_hw_cursor_set;
    d.base.hw_cursor_move          = i915_hw_cursor_move;

    // Claim PCI IRQ line for MI_USER_INTERRUPT fence wakeups (safe poll fallback if unavailable).
    if (pinfo.irq != 0u && pinfo.irq != 0xFFu) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 133)) == 0) {
            d.irq_claimed = true;
        }
    }

    // Allocate 64 KiB contiguous <4 GiB DMA memory (32 KiB PRB0 ring + 4 KiB HWS + scratch + 16 KiB cursor).
    uint64_t dma_pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, i915_dma_va_base(), kDmaTotalBytes, 0, 132);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&dma_pa);
    if (usr::ring_call(ring, dma_sqe) == 0 && dma_pa != 0 && dma_pa + kDmaTotalBytes <= 0x100000000ULL) {
        d.dma_va = i915_dma_va_base();
        d.dma_pa = static_cast<uint32_t>(dma_pa);
        (void)i915_ring_init(&d);
    }

    // Adopt firmware/bootloader 32bpp VBE/GOP mode if already active; otherwise natively modeset 1024x768x32.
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

    // Probe monitor EDID over I2C DDC (GPIOA CRT / GPIOB LVDS/DVI) and pick initial mode.
    EdidModeInfo edid{};
    const bool got_edid = d.lvds_active
        ? (i915_probe_edid_gpio(d.mmio, kRegGpioB, &edid) || i915_probe_edid_gpio(d.mmio, kRegGpioA, &edid))
        : (i915_probe_edid_gpio(d.mmio, kRegGpioA, &edid) || i915_probe_edid_gpio(d.mmio, kRegGpioB, &edid));
    uint32_t init_w = 1024u, init_h = 768u;
    if (got_edid) {
        edid_pick_supported_mode(edid, &init_w, &init_h);
    }
    if (!i915_hw_set_mode(&d.base, init_w, init_h, 32u)) {
        if ((init_w != 1024u || init_h != 768u) &&
            i915_hw_set_mode(&d.base, 1024u, 768u, 32u)) {
            return &d.base;
        }
        return nullptr;
    }
    return &d.base;
}

} // namespace fb
