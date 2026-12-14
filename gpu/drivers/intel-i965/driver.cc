// Intel Gen4 / Gen4.5 (G965/GM965/G35 GMA X3000 & G45/GM45/G41 GMA X4500) GPU driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/drm.h"
#include "drivers/common/edid.h"
#include "drivers/common/gpu_util.h"
#include "drivers/common/i2c.h"
#include "drivers/fb_drv.h"

// Native Intel Gen4 (946GZ/G35/Q965/G965/GM965/GME965 - GMA X3000/X3100/X3500)
// and Gen4.5 (GM45/Q45/G45/G41/B43 - GMA X4500/X4500HD/4500MHD) driver:
// - KMS Modesetting (Pipe A / DPLL A / ADPA CRT / Plane A)
// - Primary Ring Buffer (PRB0), Hardware Status Page (HWS), and IRQ Fence
// - 2D Blitter (XY_COLOR_BLT, XY_SRC_COPY_BLT, XY_MONO_SRC_COPY_IMMEDIATE_BLT)
// - Gen4 Unified EU 3D Pipeline (State Pool, Surface/Sampler/CC/SF/WM States,
//   assembled Gen4 128-bit EU SF + SIMD8 WM shader kernels, 16-bit Z & 24-bit Z + 8-bit Stencil)
// - 64x64 ARGB8888 Hardware Cursor
//
// BAR0 (pinfo.mmio2_va) = 512 KiB MMIO register aperture (0x00000..0x7FFFF).
// BAR2 (pinfo.mmio_va)  = linear GMADR graphics aperture (up to 32 MiB mapped).

namespace fb {
namespace {

// --- Chipset Family ---
enum class I965Gen : uint8_t {
    kGen4  = 0, // Broadwater / Crestline (946GZ, G35, Q965, G965, GM965, GME965)
    kGen45 = 1, // Cantiga / Eaglelake (GM45, Q45, G45, G41, B43)
};

// --- MMIO Register Offsets (BAR0) ---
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
constexpr uintptr_t kRegDspALinOff = 0x70184;
constexpr uintptr_t kRegDspAStride = 0x70188;
constexpr uintptr_t kRegDspASurf   = 0x7019C;
constexpr uintptr_t kRegDspATileOf = 0x701A4;
constexpr uintptr_t kRegVgaCntrl   = 0x71400;

// --- Bitfields ---
constexpr uint32_t kPgetblEnabled      = 1u << 0;
constexpr uint32_t kGttPteValid        = 1u << 0;
constexpr uintptr_t kGttMmioOffGen4    = 0x80000u;  // Gen4 GTTMMADR GTT offset (512 KiB)
constexpr uintptr_t kGttMmioOffGen45   = 0x200000u; // Gen4.5 GTTMMADR GTT offset (2 MiB)
constexpr uintptr_t kMmioMappedCap     = 0x80000u;  // Kernel BAR0 mapping cap (512 KiB)

constexpr uint32_t kGpioClkDirMask     = 1u << 0;
constexpr uint32_t kGpioClkDirOut      = 1u << 1;
constexpr uint32_t kGpioClkValMask     = 1u << 2;
constexpr uint32_t kGpioDataDirMask    = 1u << 8;
constexpr uint32_t kGpioDataDirOut     = 1u << 9;
constexpr uint32_t kGpioDataValMask    = 1u << 10;
constexpr uint32_t kGpioDataValIn      = 1u << 12;

constexpr uint32_t kPrb0CtlValid       = 1u << 0;
constexpr uint32_t kMiModeStopRing     = 1u << 8;
constexpr uint32_t kMiModeIdle         = 1u << 9;
constexpr uint32_t kMiModeMaskStopRing = 1u << 24;
constexpr uint32_t kIrqUserInterrupt   = 1u << 1;

constexpr uint32_t kVgaDispDisable     = 1u << 31;
constexpr uint32_t kDpllVcoEnable      = 1u << 31;
constexpr uint32_t kDpllVgaModeDis     = 1u << 28;
constexpr uint32_t kDpllModeDacSerial  = 1u << 26;
constexpr uint32_t kDpllModeLvds       = 2u << 26;
constexpr uint32_t kAdpaDacEnable      = 1u << 31;
constexpr uint32_t kAdpaVsyncHigh      = 1u << 4;
constexpr uint32_t kAdpaHsyncHigh      = 1u << 3;
constexpr uint32_t kSdvoEnable         = 1u << 31;
constexpr uint32_t kSdvoPipeSelMask    = 1u << 30;
constexpr uint32_t kSdvoVsyncHigh      = 1u << 4;
constexpr uint32_t kSdvoHsyncHigh      = 1u << 3;
constexpr uint32_t kSdvoDetected       = 1u << 2;
constexpr uint32_t kLvdsPortEn         = 1u << 31;
constexpr uint32_t kLvdsPipeSelMask    = 1u << 30;
constexpr uint32_t kPpStatusOn         = 1u << 31;
constexpr uint32_t kPpControlPowerOn   = 1u << 0;
constexpr uint32_t kPpControlUnlock    = 0xABCD0000u;
constexpr uint32_t kPipeConfEnable     = 1u << 31;
constexpr uint32_t kPipeStatVblank     = 1u << 1;
constexpr uint32_t kDspPlaneEnable     = 1u << 31;
constexpr uint32_t kDspPlaneBgrx888    = 6u << 26;
constexpr uint32_t kCurModeArgb64x64   = 0x27u;

// --- DMA Allocation Layout (64 KiB contiguous <4 GiB) ---
constexpr uint32_t kDmaTotalBytes = 65536u;
constexpr uint32_t kRingBytes     = 32768u; // 8192 dwords in GTT aperture
constexpr uint32_t kRingDwords    = kRingBytes >> 2;
constexpr uint32_t kRingMask      = kRingBytes - 1u;
constexpr uint32_t kHwsOffset     = 32768u; // [0x8000..0x8FFF] 4 KiB Hardware Status Page
constexpr uint32_t kHwsFenceIdx   = 0x20u;  // Dword index in HWS for MI_STORE_DATA_INDEX
constexpr uint32_t kCursorDmaOff  = 40960u; // [0xA000..0xDFFF] 16 KiB 64x64 ARGB8888 cursor

// --- GMADR Reserved Tail Layout (top 512 KiB of 32 MiB aperture) ---
// [31.5 MiB + 0x00000 .. +0x20000): 128 KiB Dynamic Vertex Buffer (GTT)
// [31.5 MiB + 0x20000 .. +0x40000): 128 KiB Gen4 State Pool & EU Shader Kernels (GTT)
// [32.0 MiB - 0x0C000 .. -0x04000): 32 KiB PRB0 Primary Ring Buffer (GTT)
// [32.0 MiB - 0x04000 .. -0x00000): 16 KiB HW Cursor (GTT, used on Gen4.5 / G4X)
constexpr uint32_t kTailReserveBytes = 512u * 1024u;
constexpr uint32_t kVbPoolOffRel     = 0x00000u;
constexpr uint32_t kVbPoolBytes      = 128u * 1024u;
constexpr uint32_t kStatePoolOffRel  = 0x20000u;
constexpr uint32_t kRingOffRel       = kTailReserveBytes - kRingBytes - 16384u;
constexpr uint32_t kCursorOffRel     = kTailReserveBytes - 16384u;

// --- Gen4 State Pool Internal Offsets (relative to State Base Address) ---
constexpr uint32_t kStSurfRt         = 0x0000u; // 32 B (Surface State 0: Render Target)
constexpr uint32_t kStSurfTex0       = 0x0020u; // 32 B (Surface State 1: Texture Unit 0)
constexpr uint32_t kStSurfTex1       = 0x0040u; // 32 B (Surface State 2: Texture Unit 1)
constexpr uint32_t kStBindTable      = 0x0080u; // 32 B (Binding Table: 3 entries)
constexpr uint32_t kStSampler0       = 0x0100u; // 16 B (Sampler State 0)
constexpr uint32_t kStSampler1       = 0x0110u; // 16 B (Sampler State 1)
constexpr uint32_t kStBorderColor    = 0x0140u; // 64 B (Sampler Default Color)
constexpr uint32_t kStCcViewport     = 0x0180u; // 32 B (CC Viewport)
constexpr uint32_t kStCurbeData      = 0x01C0u; // 64 B (CURBE constants: fog RGB + 1.0 + 2.0)
constexpr uint32_t kStCcState        = 0x0200u; // 64 B (Color Calc State: Depth/Stencil/Alpha/Blend)
constexpr uint32_t kStVsState        = 0x0240u; // 64 B (VS Unit State)
constexpr uint32_t kStSfState        = 0x0280u; // 64 B (SF Unit State)
constexpr uint32_t kStWmState        = 0x02C0u; // 64 B (WM Unit State)
constexpr uint32_t kStKernelSf0      = 0x0400u; // 1024 B (SF EU Kernel: Gouraud + Spec/Fog)
constexpr uint32_t kStKernelSf1      = 0x0800u; // 1024 B (SF EU Kernel: 1-Tex + Spec/Fog)
constexpr uint32_t kStKernelSf2      = 0x0C00u; // 1024 B (SF EU Kernel: 2-Tex + Spec/Fog)
constexpr uint32_t kStKernelWmDyn    = 0x1000u; // 2048 B (Dynamic Gen4/Gen4.5 WM EU Kernel)
constexpr uint32_t kStKernelTgsiBase = 0x2000u; // 16 x 2048 B (Compiled TGSI Fragment Shaders)
constexpr uint32_t kStKernelTgsiSize = 0x0800u;
constexpr size_t   kMaxI965Shaders   = 16u;

uintptr_t i965_dma_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000240000ULL;
#elif defined(__i386__)
    return 0x20080000U;
#else
    return 0x10240000U;
#endif
}

// --- MI Command Opcodes ---
constexpr uint32_t kMiNoop           = 0x00000000u;
constexpr uint32_t kMiUserInterrupt  = 0x02u << 23;
constexpr uint32_t kMiFlush          = (0x04u << 23) | (1u << 1);
constexpr uint32_t kMiStoreDataIndex = (0x21u << 23) | 1u;

// --- 2D Blitter Command Opcodes ---
constexpr uint32_t kXyColorBlt       = (0x2u << 29) | (0x50u << 22);
constexpr uint32_t kXySrcCopyBlt     = (0x2u << 29) | (0x53u << 22);
constexpr uint32_t kXyMonoSrcCopyImm = (0x2u << 29) | (0x71u << 22);
constexpr uint32_t kBltWriteRgb      = 1u << 20;
constexpr uint32_t kBltWriteAlpha    = 1u << 21;
constexpr uint32_t kBltDepth16       = 0x1u << 24;
constexpr uint32_t kBltDepth32       = 0x3u << 24;

// --- Gen4 / Gen4.5 3D Pipeline Command Opcodes ---
constexpr uint32_t kCmdPipelineSelectGen4  = 0x61040000u; // 3D pipeline (Broadwater/Crestline)
constexpr uint32_t kCmdPipelineSelectGen45 = 0x69040000u; // 3D pipeline (Cantiga/Eaglelake)
constexpr uint32_t kCmdStateBaseAddress    = 0x61010004u; // 6 dwords (len-2 = 4)
constexpr uint32_t kCmdStateSip            = 0x61020000u; // 2 dwords
constexpr uint32_t kCmdUrbFence            = 0x60000001u; // 3 dwords
constexpr uint32_t kCmdCsUrbState          = 0x60010000u; // 2 dwords
constexpr uint32_t kCmdConstantBuffer      = 0x60020000u; // 2 dwords (+ valid bit 8)
constexpr uint32_t kCmdPipelinedPointers   = 0x78000005u; // 7 dwords
constexpr uint32_t kCmdBindingTablePtrs    = 0x78010004u; // 6 dwords
constexpr uint32_t kCmdVertexBuffers       = 0x78080003u; // 5 dwords (1 VB)
constexpr uint32_t kCmdVertexElements      = 0x78090000u; // + (2*N - 1)
constexpr uint32_t kCmdDrawingRectangle    = 0x79000002u; // 4 dwords
constexpr uint32_t kCmdDepthBufferGen4     = 0x79050003u; // 5 dwords
constexpr uint32_t kCmdDepthBufferGen45    = 0x79050004u; // 6 dwords
constexpr uint32_t kCmdPipeControl         = 0x7A000002u; // 4 dwords
constexpr uint32_t kCmd3dPrimitive         = 0x7B000004u; // 6 dwords

// Gen4 Surface Formats
constexpr uint32_t kSurfFmtB8G8R8A8Unorm   = 0x0C0u;
constexpr uint32_t kSurfFmtB5G6R5Unorm     = 0x140u;
constexpr uint32_t kSurfFmtB4G4R4A4Unorm   = 0x144u;
constexpr uint32_t kSurfFmtB5G5R5A1Unorm   = 0x142u;
constexpr uint32_t kSurfFmtR32G32B32A32F   = 0x000u;
constexpr uint32_t kSurfFmtR32G32F         = 0x085u;
constexpr uint32_t kSurfType2D             = 1u << 29;
constexpr uint32_t kDepthFmtD16Unorm       = 5u;
constexpr uint32_t kDepthFmtD24UnormS8Uint = 1u;

// Gen4 Compare Functions (0=ALWAYS, 1=NEVER, 2=LESS, 3=EQUAL, 4=LEQUAL, 5=GREATER, 6=NOTEQUAL, 7=GEQUAL)
constexpr uint32_t kCmpAlways   = 0u;
constexpr uint32_t kCmpNever    = 1u;
constexpr uint32_t kCmpLess     = 2u;
constexpr uint32_t kCmpEqual    = 3u;
constexpr uint32_t kCmpLEqual   = 4u;
constexpr uint32_t kCmpGreater  = 5u;
constexpr uint32_t kCmpNotEqual = 6u;
constexpr uint32_t kCmpGEqual   = 7u;

// Gen4 Blend Factors
constexpr uint32_t kBlendOne         = 1u;
constexpr uint32_t kBlendSrcColor    = 2u;
constexpr uint32_t kBlendSrcAlpha    = 3u;
constexpr uint32_t kBlendDstAlpha    = 4u;
constexpr uint32_t kBlendDstColor    = 5u;
constexpr uint32_t kBlendZero        = 0x11u;
constexpr uint32_t kBlendInvSrcColor = 0x12u;
constexpr uint32_t kBlendInvSrcAlpha = 0x13u;
constexpr uint32_t kBlendInvDstAlpha = 0x14u;
constexpr uint32_t kBlendInvDstColor = 0x15u;

// Gen4 Stencil Ops
constexpr uint32_t kStencilKeep     = 0u;
constexpr uint32_t kStencilZero     = 1u;
constexpr uint32_t kStencilReplace  = 2u;
constexpr uint32_t kStencilIncrSat  = 3u;
constexpr uint32_t kStencilDecrSat  = 4u;
constexpr uint32_t kStencilInvert   = 5u;
constexpr uint32_t kStencilIncrWrap = 6u;
constexpr uint32_t kStencilDecrWrap = 7u;

struct I965Dev {
    FbDev base;
    uintptr_t mmio = 0;
    abi::IoRing* ring = nullptr;
    I965Gen gen = I965Gen::kGen4;
    uint16_t device_id = 0;
    uint8_t irq = 0;
    bool irq_claimed = false;

    // DMA allocation (HWS + physical cursor for Gen4)
    uintptr_t dma_va = 0;
    uint32_t dma_pa = 0;

    // GMADR reserved regions
    uintptr_t ring_va = 0;
    uint32_t ring_gtt_off = 0;
    uint32_t vb_gtt_off = 0;
    uintptr_t vb_va = 0;
    uint32_t vb_write_off = 0;
    uint32_t state_gtt_off = 0;
    uintptr_t state_va = 0;
    uint32_t cursor_gtt_off = 0;

    // Ring state
    uint32_t ring_tail = 0;
    uint32_t fence_seq = 0;
    uint32_t ring_reset_count = 0;
    bool ring_ready = false;
    bool kernels_uploaded = false;
    bool pipeline_inited = false;

    // Cursor & detected output state
    int32_t cur_x = 0;
    int32_t cur_y = 0;
    uint32_t cur_hot_x = 0;
    uint32_t cur_hot_y = 0;
    bool cur_visible = false;
    bool lvds_active = false;
    bool sdvob_active = false;
    bool sdvoc_active = false;

    // GTT inspection & mapping state
    bool gtt_enabled = false;
    uintptr_t gtt_va = 0;
    uint32_t gtt_max_entries = 0;
    uint32_t gtt_valid_pages = 0;

    // 3D pipeline state
    uint32_t state_flags = 0;
    uint32_t scissor_x = 0, scissor_y = 0, scissor_w = 0, scissor_h = 0;
    uint32_t alpha_func = 0;
    uint8_t alpha_ref = 0;
    bool fog_enabled = false;
    uint32_t fog_rgb = 0;
    uint32_t stencil_func = 7u;
    uint8_t stencil_ref = 0, stencil_mask = 0xFFu, stencil_writemask = 0xFFu;
    uint32_t stencil_sfail = 0, stencil_zfail = 0, stencil_zpass = 0;
    bool z24s8 = false;
    uint8_t tex_fmt[2] = {0, 0};
    uint8_t tex_mips[2] = {1, 1};
    uint32_t tex_mip_off[2][4] = {{0, 0, 0, 0}, {0, 0, 0, 0}};
    bool state_dirty = true;

    // 3D dirty-state cache + custom TGSI shader slots
    uint32_t last_wm_key = 0xFFFFFFFFu;
    uint32_t last_fog_rgb = 0xFFFFFFFFu;
    uint32_t last_dst_off = 0xFFFFFFFFu;
    uint32_t last_z_off = 0xFFFFFFFFu;
    uint32_t last_pitch = 0xFFFFFFFFu;
    uint32_t last_tex_count = 0xFFFFFFFFu;
    uint32_t last_tex0_off = 0xFFFFFFFFu;
    uint32_t last_tex1_off = 0xFFFFFFFFu;
    uint32_t shader_ids[kMaxI965Shaders]{};
    bool     shader_valid[kMaxI965Shaders]{};
    uint32_t bound_fs_id = 0u;
    uint8_t  last_engine = 0u; // 0=flushed, 1=2D, 2=3D
};

I965Dev g_i965{};

// --- MMIO Helpers ---
inline uint32_t r32(const I965Dev* d, uintptr_t reg) {
    return mmio_r32(d->mmio, reg);
}

inline void w32(const I965Dev* d, uintptr_t reg, uint32_t val) {
    mmio_w32(d->mmio, reg, val);
}

inline void mmio_flush(const I965Dev* d) {
    (void)r32(d, kRegPrb0Head);
}

// --- Intel GPIO I2C DDC Bit-Bang Adapter (GPIOA / GPIOB) ---
struct I965GpioI2cCtx {
    const I965Dev* dev;
    uintptr_t reg;
};

void i965_gpio_set_lines(void* ctx, bool sda_hi, bool scl_hi) {
    const auto* c = reinterpret_cast<const I965GpioI2cCtx*>(ctx);
    // Open-drain bit-bang: release high = input (DIR_OUT=0), drive low = output 0 (DIR_OUT=1, VAL_OUT=0).
    uint32_t v = kGpioClkDirMask | kGpioClkValMask | kGpioDataDirMask | kGpioDataValMask;
    if (!scl_hi) v |= kGpioClkDirOut;
    if (!sda_hi) v |= kGpioDataDirOut;
    w32(c->dev, c->reg, v);
    (void)r32(c->dev, c->reg);
}

bool i965_gpio_get_sda(void* ctx) {
    const auto* c = reinterpret_cast<const I965GpioI2cCtx*>(ctx);
    return (r32(c->dev, c->reg) & kGpioDataValIn) != 0u;
}

bool i965_probe_edid_gpio(const I965Dev* d, uintptr_t gpio_reg, EdidModeInfo* out) {
    I965GpioI2cCtx ctx{d, gpio_reg};
    I2cBitBangBus bus{};
    bus.ctx = &ctx;
    bus.set_lines = i965_gpio_set_lines;
    bus.get_sda = i965_gpio_get_sda;
    return edid_read_i2c(bus, out);
}

// --- Dynamic GTT PTE Inspection & Mapping Helpers ---
[[maybe_unused]] bool i965_gtt_map_page(I965Dev* d, uint32_t page_idx, uint64_t phys_addr, bool valid) {
    if (!d || d->gtt_va == 0 || page_idx >= d->gtt_max_entries) return false;
    uint32_t pte = static_cast<uint32_t>(phys_addr & 0xFFFFF000ULL) |
                   static_cast<uint32_t>((phys_addr >> 28) & 0xFF0ULL);
    if (valid) pte |= kGttPteValid;
    mmio_w32(d->gtt_va, static_cast<uintptr_t>(page_idx) * 4u, pte);
    (void)mmio_r32(d->gtt_va, static_cast<uintptr_t>(page_idx) * 4u);
    asm volatile("" ::: "memory");
    return true;
}

uint32_t i965_gtt_count_valid_pages(const I965Dev* d, uint32_t max_pages) {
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

uint32_t map_cmp_func(uint32_t f) {
    switch (f) {
        case 0u: return kCmpNever;
        case 1u: return kCmpLess;
        case 2u: return kCmpEqual;
        case 3u: return kCmpLEqual;
        case 4u: return kCmpGreater;
        case 5u: return kCmpNotEqual;
        case 6u: return kCmpGEqual;
        default: return kCmpAlways;
    }
}

uint32_t map_stencil_op(uint32_t op) {
    switch (op) {
        case 1u: return kStencilZero;
        case 2u: return kStencilReplace;
        case 3u: return kStencilIncrSat;
        case 4u: return kStencilDecrSat;
        case 5u: return kStencilInvert;
        case 6u: return kStencilIncrWrap;
        case 7u: return kStencilDecrWrap;
        default: return kStencilKeep;
    }
}

uint32_t map_tex_format(uint8_t fmt) {
    switch (fmt) {
        case 1u: return kSurfFmtB5G6R5Unorm;
        case 2u: return kSurfFmtB4G4R4A4Unorm;
        case 3u: return kSurfFmtB5G5R5A1Unorm;
        default: return kSurfFmtB8G8R8A8Unorm;
    }
}

// --- Gen4 128-bit EU ISA Instruction Encoder ---
struct EuInst {
    uint32_t dw0;
    uint32_t dw1;
    uint32_t dw2;
    uint32_t dw3;
};

// Gen4 EU Opcodes
constexpr uint32_t kEuOpMov  = 0x01u;
constexpr uint32_t kEuOpSend = 0x31u;
constexpr uint32_t kEuOpAdd  = 0x40u;
constexpr uint32_t kEuOpMul  = 0x41u;
constexpr uint32_t kEuOpMac  = 0x48u;
constexpr uint32_t kEuOpDp4  = 0x54u;
constexpr uint32_t kEuOpDp3  = 0x56u;
constexpr uint32_t kEuOpLine = 0x59u;
constexpr uint32_t kEuOpPln  = 0x5Au;

// Gen4 Execution Sizes
constexpr uint32_t kEuExec4 = 2u << 21;
constexpr uint32_t kEuExec8 = 3u << 21;

// Gen4 Register Files & Data Types
constexpr uint32_t kEuFileGrf = 1u;
constexpr uint32_t kEuFileMrf = 2u;
constexpr uint32_t kEuFileImm = 3u;
constexpr uint32_t kEuTypeUd  = 0u;
constexpr uint32_t kEuTypeF   = 7u;

// Helper to build a Gen4 EU instruction with GRF/MRF operands (optional src1 negate & saturate)
EuInst eu_op2(uint32_t op, uint32_t exec_sz,
              uint32_t dst_file, uint32_t dst_reg, uint32_t dst_type,
              uint32_t s0_file, uint32_t s0_reg, uint32_t s0_type,
              uint32_t s1_file, uint32_t s1_reg, uint32_t s1_type,
              uint32_t mask_ctl = 0u, bool neg_s1 = false, bool sat = false) {
    EuInst ins{};
    ins.dw0 = (op & 0x7Fu) | exec_sz | (mask_ctl << 31) | (sat ? (1u << 31) : 0u);
    ins.dw1 = (dst_file & 3u) | ((dst_type & 7u) << 2) |
              ((s0_file & 3u) << 5) | ((s0_type & 7u) << 7) |
              ((s1_file & 3u) << 10) | ((s1_type & 7u) << 12) |
              ((dst_reg & 0x7Fu) << 16) | (1u << 29); // hstride=1
    ins.dw2 = ((s0_reg & 0x7Fu) << 0) | (4u << 16) | (3u << 20) | (1u << 23); // <8;8,1>
    ins.dw3 = ((s1_reg & 0x7Fu) << 0) | (4u << 16) | (3u << 20) | (1u << 23) |
              (neg_s1 ? (1u << 13) : 0u);
    return ins;
}

EuInst eu_mov_imm_f(uint32_t exec_sz, uint32_t dst_file, uint32_t dst_reg, float val) {
    EuInst ins{};
    ins.dw0 = kEuOpMov | exec_sz;
    ins.dw1 = (dst_file & 3u) | (kEuTypeF << 2) |
              (kEuFileImm << 5) | (kEuTypeF << 7) |
              ((dst_reg & 0x7Fu) << 16) | (1u << 29);
    ins.dw2 = 0u;
    ins.dw3 = f2u(val);
    return ins;
}

EuInst eu_send(uint32_t exec_sz, uint32_t dst_reg, uint32_t base_mrf,
               uint32_t target_sfid, uint32_t msg_len, uint32_t resp_len,
               uint32_t msg_desc, bool eot) {
    EuInst ins{};
    ins.dw0 = kEuOpSend | exec_sz | ((target_sfid & 0xFu) << 24);
    ins.dw1 = kEuFileGrf | (kEuTypeUd << 2) |
              (kEuFileGrf << 5) | (kEuTypeUd << 7) |
              (kEuFileImm << 10) | (kEuTypeUd << 12) |
              ((dst_reg & 0x7Fu) << 16) | (1u << 29);
    ins.dw2 = (base_mrf & 0xFu) << 24;
    ins.dw3 = (msg_desc & 0xFFFFu) |
              ((resp_len & 0xFu) << 16) |
              ((msg_len & 0xFu) << 20) |
              (eot ? (1u << 31) : 0u);
    return ins;
}

// Gen4 Shared Function IDs for SEND
constexpr uint32_t kSfidSampler  = 2u;
constexpr uint32_t kSfidDataPort = 5u;
constexpr uint32_t kSfidUrb      = 6u;

void write_kernel(I965Dev* d, uint32_t pool_off, const EuInst* prog, size_t count) {
    auto* dst = reinterpret_cast<volatile uint32_t*>(d->state_va + pool_off);
    for (size_t i = 0; i < count; ++i) {
        dst[i * 4u + 0u] = prog[i].dw0;
        dst[i * 4u + 1u] = prog[i].dw1;
        dst[i * 4u + 2u] = prog[i].dw2;
        dst[i * 4u + 3u] = prog[i].dw3;
    }
}

struct EuProg {
    EuInst insns[96]{};
    uint32_t count = 0u;
    bool overflow = false;
    void emit(const EuInst& ins) {
        if (count < 96u) insns[count++] = ins;
        else overflow = true;
    }
    // Emit Gen4.5 single-instruction `pln` or Gen4 `line` + `mac` pair for attribute interpolation.
    void emit_interp(I965Gen gen, uint32_t dst_file, uint32_t dst_reg, uint32_t coeff_grf, uint32_t xy_grf) {
        if (gen == I965Gen::kGen45) {
            emit(eu_op2(kEuOpPln, kEuExec8, dst_file, dst_reg, kEuTypeF,
                        kEuFileGrf, coeff_grf, kEuTypeF, kEuFileGrf, xy_grf, kEuTypeF));
        } else {
            // Gen4 (G965/GM965/G35): line acc0, coeff, x_deltas; mac dst, coeff+1, y_deltas
            emit(eu_op2(kEuOpLine, kEuExec8, kEuFileGrf, 30, kEuTypeF,
                        kEuFileGrf, coeff_grf, kEuTypeF, kEuFileGrf, xy_grf, kEuTypeF));
            emit(eu_op2(kEuOpMac,  kEuExec8, dst_file, dst_reg, kEuTypeF,
                        kEuFileGrf, coeff_grf, kEuTypeF, kEuFileGrf, xy_grf + 1u, kEuTypeF));
        }
    }
};

// Build a screen-space barycentric plane-equation SF EU kernel for `num_attrs` GRF attributes.
// Gen4 SF payload: r0 = header, r1 = edge deltas (inv_det, dx10, dy10, dx20, dy20),
// r3.. = v0 attrs, r3+N.. = v1 attrs, r3+2N.. = v2 attrs.
void emit_sf_barycentric_kernel(I965Dev* d, uint32_t pool_off, uint32_t num_attrs) {
    EuProg p{};
    p.emit(eu_op2(kEuOpMov, kEuExec8, kEuFileMrf, 0, kEuTypeUd, kEuFileGrf, 0, kEuTypeUd, 0, 0, 0, 1u));
    const uint32_t v0_base = 3u;
    const uint32_t v1_base = 3u + num_attrs;
    const uint32_t v2_base = 3u + 2u * num_attrs;
    for (uint32_t a = 0; a < num_attrs; ++a) {
        const uint32_t r_d10 = 16u;
        const uint32_t r_d20 = 17u;
        const uint32_t r_t0  = 18u;
        const uint32_t r_t1  = 19u;
        // d10 = v1 - v0; d20 = v2 - v0
        p.emit(eu_op2(kEuOpAdd, kEuExec4, kEuFileGrf, r_d10, kEuTypeF,
                      kEuFileGrf, v1_base + a, kEuTypeF, kEuFileGrf, v0_base + a, kEuTypeF, 0u, true));
        p.emit(eu_op2(kEuOpAdd, kEuExec4, kEuFileGrf, r_d20, kEuTypeF,
                      kEuFileGrf, v2_base + a, kEuTypeF, kEuFileGrf, v0_base + a, kEuTypeF, 0u, true));
        // dAttr/dx = (d10 * dy20 - d20 * dy10) * inv_det -> m[1 + 3*a]
        p.emit(eu_op2(kEuOpMul, kEuExec4, kEuFileGrf, r_t0, kEuTypeF, kEuFileGrf, r_d10, kEuTypeF, kEuFileGrf, 1u, kEuTypeF));
        p.emit(eu_op2(kEuOpMul, kEuExec4, kEuFileGrf, r_t1, kEuTypeF, kEuFileGrf, r_d20, kEuTypeF, kEuFileGrf, 1u, kEuTypeF));
        p.emit(eu_op2(kEuOpAdd, kEuExec4, kEuFileGrf, r_t0, kEuTypeF, kEuFileGrf, r_t0,  kEuTypeF, kEuFileGrf, r_t1, kEuTypeF, 0u, true));
        p.emit(eu_op2(kEuOpMul, kEuExec4, kEuFileMrf, 1u + a * 2u, kEuTypeF, kEuFileGrf, r_t0, kEuTypeF, kEuFileGrf, 1u, kEuTypeF));
        // Attr0 = v0 -> m[2 + 2*a]
        p.emit(eu_op2(kEuOpMov, kEuExec4, kEuFileMrf, 2u + a * 2u, kEuTypeF, kEuFileGrf, v0_base + a, kEuTypeF, 0, 0, 0));
    }
    const uint32_t msg_len = 1u + num_attrs * 2u;
    p.emit(eu_send(kEuExec8, 0, 0, kSfidUrb, msg_len > 15u ? 15u : msg_len, 0u, (1u << 11) | (1u << 12), true));
    write_kernel(d, pool_off, p.insns, p.count);
}

void i965_upload_eu_kernels(I965Dev* d) {
    if (d->kernels_uploaded || d->state_va == 0) return;
    // Pre-build barycentric plane-equation SF kernels for 1 (color+spec), 2 (+uv0), and 3 (+uv1) attributes.
    emit_sf_barycentric_kernel(d, kStKernelSf0, 1u);
    emit_sf_barycentric_kernel(d, kStKernelSf1, 2u);
    emit_sf_barycentric_kernel(d, kStKernelSf2, 3u);
    d->kernels_uploaded = true;
}

// Dynamically compile a Gen4 (line+mac) or Gen4.5 (pln) SIMD8 WM fragment kernel into kStKernelWmDyn.
void i965_compile_wm_kernel(I965Dev* d, uint32_t tex_count, uint32_t tex1_flags) {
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
    if (d->last_wm_key == key) return;

    // Gen4/Gen4.5 Data Port Render Target Write SIMD8 & Sampler SIMD8 descriptors
    const uint32_t kDpRtWriteSimd8 = (0u << 0) | (0x08u << 8) | (0x0Cu << 12);
    const uint32_t kSamplerSimd8T0 = (1u << 0) | (0u << 8) | (0u << 12);
    const uint32_t kSamplerSimd8T1 = (2u << 0) | (1u << 8) | (0u << 12);

    EuProg p{};
    // Copy r0 header to m0
    p.emit(eu_op2(kEuOpMov, kEuExec8, kEuFileMrf, 0, kEuTypeUd, kEuFileGrf, 0, kEuTypeUd, 0, 0, 0, 1u));

    // Interpolate primary RGBA -> r8..r11 (SF coeffs at r3..r6, xy deltas at r1, CURBE constants at r2)
    for (uint32_t c = 0; c < 4u; ++c) {
        p.emit_interp(d->gen, kEuFileGrf, 8u + c, 3u + c, 1u);
    }

    // Working color starts in r8..r11
    if (tex_count >= 1u) {
        // Sample TMU0 -> r12..r15
        p.emit_interp(d->gen, kEuFileMrf, 1, 7u, 1u); // U0
        p.emit_interp(d->gen, kEuFileMrf, 2, 8u, 1u); // V0
        p.emit(eu_send(kEuExec8, 12, 0, kSfidSampler, 3u, 4u, kSamplerSimd8T0, false));
        if (t0_add) {
            for (uint32_t c = 0; c < 3u; ++c)
                p.emit(eu_op2(kEuOpAdd, kEuExec8, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 12u + c, kEuTypeF, 0u, false, true));
            p.emit(eu_op2(kEuOpMul, kEuExec8, kEuFileGrf, 11u, kEuTypeF, kEuFileGrf, 11u, kEuTypeF, kEuFileGrf, 15u, kEuTypeF));
        } else if (t0_mod2x) {
            for (uint32_t c = 0; c < 4u; ++c)
                p.emit(eu_op2(kEuOpMul, kEuExec8, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 12u + c, kEuTypeF));
            for (uint32_t c = 0; c < 3u; ++c)
                p.emit(eu_op2(kEuOpAdd, kEuExec8, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, 0u, false, true));
        } else {
            for (uint32_t c = 0; c < 4u; ++c)
                p.emit(eu_op2(kEuOpMul, kEuExec8, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 12u + c, kEuTypeF));
        }
    }

    if (tex_count >= 2u) {
        // Sample TMU1 -> r16..r19
        p.emit_interp(d->gen, kEuFileMrf, 1, 9u,  1u); // U1
        p.emit_interp(d->gen, kEuFileMrf, 2, 10u, 1u); // V1
        p.emit(eu_send(kEuExec8, 16, 0, kSfidSampler, 3u, 4u, kSamplerSimd8T1, false));
        if (t1_decal) {
            // GL_DECAL: rgb = r8 + r19 * (r16 - r8)
            for (uint32_t c = 0; c < 3u; ++c) {
                p.emit(eu_op2(kEuOpAdd, kEuExec8, kEuFileGrf, 20u + c, kEuTypeF, kEuFileGrf, 16u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, 0u, true));
                p.emit(eu_op2(kEuOpMul, kEuExec8, kEuFileGrf, 20u + c, kEuTypeF, kEuFileGrf, 20u + c, kEuTypeF, kEuFileGrf, 19u, kEuTypeF));
                p.emit(eu_op2(kEuOpAdd, kEuExec8, kEuFileGrf, 8u + c,  kEuTypeF, kEuFileGrf, 8u + c,  kEuTypeF, kEuFileGrf, 20u + c, kEuTypeF, 0u, false, true));
            }
        } else if (t1_add) {
            for (uint32_t c = 0; c < 3u; ++c)
                p.emit(eu_op2(kEuOpAdd, kEuExec8, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 16u + c, kEuTypeF, 0u, false, true));
            p.emit(eu_op2(kEuOpMul, kEuExec8, kEuFileGrf, 11u, kEuTypeF, kEuFileGrf, 11u, kEuTypeF, kEuFileGrf, 19u, kEuTypeF));
        } else if (t1_mod2x) {
            p.emit(eu_mov_imm_f(kEuExec8, kEuFileGrf, 20u, 2.0f));
            for (uint32_t c = 0; c < 4u; ++c)
                p.emit(eu_op2(kEuOpMul, kEuExec8, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 16u + c, kEuTypeF));
            for (uint32_t c = 0; c < 3u; ++c)
                p.emit(eu_op2(kEuOpMul, kEuExec8, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 20u, kEuTypeF, 0u, false, true));
        } else {
            for (uint32_t c = 0; c < 4u; ++c)
                p.emit(eu_op2(kEuOpMul, kEuExec8, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 16u + c, kEuTypeF));
        }
    }

    if (color_sum) {
        // GL 1.4 secondary specular color RGB addition from SF attr r11..r13
        for (uint32_t c = 0; c < 3u; ++c) {
            p.emit_interp(d->gen, kEuFileGrf, 20u + c, 11u + c, 1u);
            p.emit(eu_op2(kEuOpAdd, kEuExec8, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 20u + c, kEuTypeF, 0u, false, true));
        }
    }

    if (fog) {
        // Linear fog blend using CURBE fog RGB (r2) and interpolated fog factor (r14 -> r23)
        p.emit_interp(d->gen, kEuFileGrf, 23u, 14u, 1u);
        for (uint32_t c = 0; c < 3u; ++c) {
            p.emit(eu_op2(kEuOpAdd, kEuExec8, kEuFileGrf, 20u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, kEuFileGrf, 2u, kEuTypeF, 0u, true));
            p.emit(eu_op2(kEuOpMul, kEuExec8, kEuFileGrf, 20u + c, kEuTypeF, kEuFileGrf, 20u + c, kEuTypeF, kEuFileGrf, 23u, kEuTypeF));
            p.emit(eu_op2(kEuOpAdd, kEuExec8, kEuFileGrf, 8u + c,  kEuTypeF, kEuFileGrf, 2u, kEuTypeF, kEuFileGrf, 20u + c, kEuTypeF, 0u, false, true));
        }
    }

    // Move final RGBA r8..r11 into m2..m5 and emit Render Target Write + EOT
    for (uint32_t c = 0; c < 4u; ++c) {
        p.emit(eu_op2(kEuOpMov, kEuExec8, kEuFileMrf, 2u + c, kEuTypeF, kEuFileGrf, 8u + c, kEuTypeF, 0, 0, 0));
    }
    p.emit(eu_send(kEuExec8, 0, 0, kSfidDataPort, 6u, 0u, kDpRtWriteSimd8, true));

    write_kernel(d, kStKernelWmDyn, p.insns, p.count);
    d->last_wm_key = key;
}

// --- Primary Ring Buffer (PRB0) Management ---
bool i965_ring_init(I965Dev* d) {
    if (d->dma_va == 0 || d->dma_pa == 0 || d->ring_va == 0) return false;

    w32(d, kRegPrb0Ctl, 0u);
    w32(d, kRegMiMode, kMiModeMaskStopRing | kMiModeStopRing);
    for (uint32_t i = 0; i < 100000u; ++i) {
        if ((r32(d, kRegMiMode) & kMiModeIdle) != 0u) break;
    }

    auto* ring_mem = reinterpret_cast<volatile uint32_t*>(d->ring_va);
    for (uint32_t i = 0; i < kRingDwords; ++i) ring_mem[i] = kMiNoop;
    auto* hws = reinterpret_cast<volatile uint32_t*>(d->dma_va + kHwsOffset);
    for (uint32_t i = 0; i < 1024u; ++i) hws[i] = 0u;

    w32(d, kRegHwsPga, d->dma_pa + kHwsOffset);
    w32(d, kRegHwstam, ~kIrqUserInterrupt);
    w32(d, kRegIir, 0xFFFFFFFFu);
    w32(d, kRegImr, ~kIrqUserInterrupt);
    w32(d, kRegIer, kIrqUserInterrupt);

    w32(d, kRegPrb0Head, 0u);
    w32(d, kRegPrb0Tail, 0u);
    w32(d, kRegPrb0Start, d->ring_gtt_off);
    w32(d, kRegPrb0Ctl, (kRingBytes - 4096u) | kPrb0CtlValid);
    w32(d, kRegMiMode, kMiModeMaskStopRing); // Resume ring
    mmio_flush(d);

    d->ring_tail = 0u;
    d->fence_seq = 0u;
    d->ring_ready = true;
    d->pipeline_inited = false;
    d->state_dirty = true;
    d->last_wm_key = 0xFFFFFFFFu;
    d->last_fog_rgb = 0xFFFFFFFFu;
    d->last_dst_off = 0xFFFFFFFFu;
    d->last_z_off = 0xFFFFFFFFu;
    d->last_engine = 0u;
    return true;
}

void i965_ring_reset(I965Dev* d) {
    ++d->ring_reset_count;
    (void)i965_ring_init(d);
}

inline void i965_ring_emit(I965Dev* d, uint32_t dw) {
    auto* ring_mem = reinterpret_cast<volatile uint32_t*>(d->ring_va);
    ring_mem[(d->ring_tail >> 2) & (kRingDwords - 1u)] = dw;
    d->ring_tail = (d->ring_tail + 4u) & kRingMask;
}

inline void i965_ring_commit(I965Dev* d) {
    if ((d->ring_tail & 4u) != 0u) i965_ring_emit(d, kMiNoop);
    asm volatile("" ::: "memory");
    w32(d, kRegPrb0Tail, d->ring_tail);
}

bool i965_ring_wait_space(I965Dev* d, uint32_t dwords) {
    if (!d->ring_ready) return false;
    const uint32_t need_bytes = (dwords + 4u) * 4u;
    for (uint32_t spin = 0; spin < 2000000u; ++spin) {
        const uint32_t head = r32(d, kRegPrb0Head) & 0x001FFFFCu;
        const uint32_t free_bytes = ((head - d->ring_tail - 8u) & kRingMask);
        if (free_bytes >= need_bytes) return true;
        asm volatile("" ::: "memory");
    }
    i965_ring_reset(d);
    return d->ring_ready;
}

void i965_wait_idle(FbDev* self) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (!d->ring_ready) return;

    const uint32_t seq = ++d->fence_seq;
    if (!i965_ring_wait_space(d, 10u)) return;
    i965_ring_emit(d, kCmdPipeControl);
    i965_ring_emit(d, (1u << 12) | (1u << 11) | (1u << 10) | (1u << 0)); // WC|IS|TC|DC flush
    i965_ring_emit(d, 0u);
    i965_ring_emit(d, 0u);
    i965_ring_emit(d, kMiFlush);
    i965_ring_emit(d, kMiStoreDataIndex);
    i965_ring_emit(d, kHwsFenceIdx << 2);
    i965_ring_emit(d, seq);
    i965_ring_emit(d, kMiUserInterrupt);
    i965_ring_commit(d);

    auto* hws = reinterpret_cast<volatile uint32_t*>(d->dma_va + kHwsOffset);
    for (uint32_t spin = 0; spin < 2000000u; ++spin) {
        if (hws[kHwsFenceIdx] >= seq) {
            w32(d, kRegIir, kIrqUserInterrupt);
            return;
        }
        if (d->irq_claimed && spin == 4096u && d->ring) {
            (void)usr::ring_call(*d->ring, usr::make_sqe(abi::OpCode::kIrqWait, d->irq, 0, 0, 2, 141));
        }
        asm volatile("" ::: "memory");
    }
    i965_ring_reset(d);
}

// --- KMS Modesetting (Pipe A / DPLL A / ADPA CRT / LVDS / SDVO / Plane A) ---
bool i965_calc_dpll(I965Gen gen, uint32_t target_khz, bool lvds, uint32_t* out_fp, uint32_t* out_dpll) {
    // Refclk = 96 MHz. Gen4 VCO = 1400..2800 MHz, Gen4.5 (G4X) VCO = 1750..3500 MHz.
    const uint32_t vco_min = (gen == I965Gen::kGen45) ? 1750000u : 1400000u;
    const uint32_t vco_max = (gen == I965Gen::kGen45) ? 3500000u : 2800000u;
    const uint32_t p2 = (target_khz < 200000u) ? 10u : 5u;

    uint32_t best_err = 0xFFFFFFFFu;
    uint32_t best_n = 3u, best_m1 = 17u, best_m2 = 7u, best_p1 = 2u;

    for (uint32_t n = 1u; n <= 4u; ++n) {
        for (uint32_t m1 = 10u; m1 <= 22u; ++m1) {
            for (uint32_t m2 = 5u; m2 <= 9u; ++m2) {
                const uint32_t m = 5u * (m1 + 2u) + (m2 + 2u);
                if (m < 70u || m > 120u) continue;
                const uint32_t vco = (96000u * m) / (n + 2u);
                if (vco < vco_min || vco > vco_max) continue;
                for (uint32_t p1 = 1u; p1 <= 8u; ++p1) {
                    const uint32_t clk = vco / (p1 * p2);
                    const uint32_t err = (clk > target_khz) ? (clk - target_khz) : (target_khz - clk);
                    if (err < best_err) {
                        best_err = err;
                        best_n = n;
                        best_m1 = m1;
                        best_m2 = m2;
                        best_p1 = p1;
                    }
                }
            }
        }
    }
    if (best_err == 0xFFFFFFFFu) return false;

    *out_fp = ((best_n & 0x3Fu) << 16) | ((best_m1 & 0x3Fu) << 8) | (best_m2 & 0x3Fu);
    const uint32_t p2_bits = (p2 == 5u) ? (1u << 24) : 0u;
    const uint32_t dpll_mode = lvds ? kDpllModeLvds : kDpllModeDacSerial;
    *out_dpll = kDpllVcoEnable | kDpllVgaModeDis | dpll_mode |
                p2_bits | (1u << (16u + best_p1 - 1u)) | (6u << 9); // DAC/Serial/LVDS 6x phase
    return true;
}

bool i965_hw_set_mode(FbDev* self, uint32_t width, uint32_t height, uint32_t bpp) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (bpp != 32u) return false;

    const VesaModeTiming* m = find_vesa_mode(width, height);
    if (!m) return false;

    // Detect active LVDS laptop panel and SDVO/HDMI/DVI outputs before touching Pipe A.
    const uint32_t orig_lvds  = r32(d, kRegLvds);
    const uint32_t orig_sdvob = r32(d, kRegSdvob);
    const uint32_t orig_sdvoc = r32(d, kRegSdvoc);
    const bool lvds_on  = d->lvds_active || ((orig_lvds & kLvdsPortEn) != 0u);
    const bool sdvob_on = d->sdvob_active || ((orig_sdvob & (kSdvoEnable | kSdvoDetected)) != 0u);
    const bool sdvoc_on = d->sdvoc_active || ((orig_sdvoc & (kSdvoEnable | kSdvoDetected)) != 0u);
    if (lvds_on) d->lvds_active = true;
    if (sdvob_on) d->sdvob_active = true;
    if (sdvoc_on) d->sdvoc_active = true;

    uint32_t fp = 0, dpll = 0;
    if (!i965_calc_dpll(d->gen, m->dotclk_khz, lvds_on, &fp, &dpll)) return false;

    const uint32_t pitch = ((width * 4u) + 63u) & ~63u;
    const size_t fb_bytes = static_cast<size_t>(pitch) * height;
    if (fb_bytes > d->base.vram_bytes) return false;

    // Keep LVDS panel power sequencing enabled across modeset so laptop panels are not blanked.
    if (lvds_on) {
        const uint32_t pp = r32(d, kRegPpControl);
        w32(d, kRegPpControl, (pp & 0x0000FFFFu) | kPpControlUnlock | kPpControlPowerOn);
    }

    w32(d, kRegVgaCntrl, kVgaDispDisable);
    w32(d, kRegDspACntr, 0u);
    w32(d, kRegDspASurf, 0u);
    w32(d, kRegPipeAConf, 0u);
    mmio_flush(d);
    spin_delay(20000u);

    w32(d, kRegFpa0, fp);
    w32(d, kRegFpa1, fp);
    w32(d, kRegDpllA, dpll);
    w32(d, kRegDpllAMd, 0u);
    mmio_flush(d);
    spin_delay(40000u);

    w32(d, kRegHTotalA,  ((m->h_total - 1u) << 16) | (m->w - 1u));
    w32(d, kRegHBlankA,  ((m->h_total - 1u) << 16) | (m->w - 1u));
    w32(d, kRegHSyncA,   ((m->h_sync_end - 1u) << 16) | (m->h_sync_start - 1u));
    w32(d, kRegVTotalA,  ((m->v_total - 1u) << 16) | (m->h - 1u));
    w32(d, kRegVBlankA,  ((m->v_total - 1u) << 16) | (m->h - 1u));
    w32(d, kRegVSyncA,   ((m->v_sync_end - 1u) << 16) | (m->v_sync_start - 1u));
    w32(d, kRegPipeASrc, ((m->w - 1u) << 16) | (m->h - 1u));

    for (uint32_t i = 0; i < 256u; ++i) {
        w32(d, kRegPaletteA + i * 4u, (i << 16) | (i << 8) | i);
    }

    w32(d, kRegPipeAConf, kPipeConfEnable);
    mmio_flush(d);
    spin_delay(20000u);

    uint32_t adpa = kAdpaDacEnable;
    if (m->hsync_pos) adpa |= kAdpaHsyncHigh;
    if (m->vsync_pos) adpa |= kAdpaVsyncHigh;
    w32(d, kRegAdpa, adpa);

    if (lvds_on) {
        // Route Pipe A to LVDS while preserving BIOS panel channel/dither settings.
        w32(d, kRegLvds, (orig_lvds & ~kLvdsPipeSelMask) | kLvdsPortEn);
        const uint32_t pp = r32(d, kRegPpControl);
        w32(d, kRegPpControl, (pp & 0x0000FFFFu) | kPpControlUnlock | kPpControlPowerOn);
        for (uint32_t i = 0; i < 40000u; ++i) {
            if ((r32(d, kRegPpStatus) & kPpStatusOn) != 0u) break;
        }
    }
    if (sdvob_on) {
        uint32_t sdvob = (orig_sdvob & ~(kSdvoPipeSelMask | kSdvoHsyncHigh | kSdvoVsyncHigh)) | kSdvoEnable;
        if (m->hsync_pos) sdvob |= kSdvoHsyncHigh;
        if (m->vsync_pos) sdvob |= kSdvoVsyncHigh;
        w32(d, kRegSdvob, sdvob);
    }
    if (sdvoc_on) {
        uint32_t sdvoc = (orig_sdvoc & ~(kSdvoPipeSelMask | kSdvoHsyncHigh | kSdvoVsyncHigh)) | kSdvoEnable;
        if (m->hsync_pos) sdvoc |= kSdvoHsyncHigh;
        if (m->vsync_pos) sdvoc |= kSdvoVsyncHigh;
        w32(d, kRegSdvoc, sdvoc);
    }

    w32(d, kRegDspALinOff, 0u);
    w32(d, kRegDspATileOf, 0u);
    w32(d, kRegDspAStride, pitch);
    w32(d, kRegDspACntr, kDspPlaneEnable | kDspPlaneBgrx888);
    w32(d, kRegDspASurf, 0u);
    mmio_flush(d);

    d->base.width    = width;
    d->base.height   = height;
    d->base.pitch    = pitch;
    d->base.bpp      = 32u;
    d->base.fb_bytes = fb_bytes;
    d->state_dirty   = true;
    return true;
}

bool i965_hw_set_scanout(FbDev* self, uint32_t vram_off, bool vsync) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (vram_off >= d->base.vram_bytes) return false;
    if (vsync) {
        w32(d, kRegPipeAStat, kPipeStatVblank);
        for (uint32_t i = 0; i < 200000u; ++i) {
            if ((r32(d, kRegPipeAStat) & kPipeStatVblank) != 0u) break;
        }
    }
    w32(d, kRegDspALinOff, 0u);
    w32(d, kRegDspASurf, vram_off & ~0xFFFu);
    mmio_flush(d);
    return true;
}

// --- Hardware 64x64 ARGB8888 Cursor ---
bool i965_hw_cursor_set(FbDev* self, const uint32_t* argb64x64, uint32_t hot_x, uint32_t hot_y) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (!argb64x64) return false;
    d->cur_hot_x = hot_x;
    d->cur_hot_y = hot_y;

    if (d->gen == I965Gen::kGen45) {
        auto* dst = reinterpret_cast<volatile uint32_t*>(
            reinterpret_cast<uintptr_t>(d->base.pixels) + d->cursor_gtt_off);
        for (uint32_t i = 0; i < 64u * 64u; ++i) dst[i] = argb64x64[i];
        w32(d, kRegCurABase, d->cursor_gtt_off);
    } else if (d->dma_va != 0 && d->dma_pa != 0) {
        auto* dst = reinterpret_cast<volatile uint32_t*>(d->dma_va + kCursorDmaOff);
        for (uint32_t i = 0; i < 64u * 64u; ++i) dst[i] = argb64x64[i];
        w32(d, kRegCurABase, d->dma_pa + kCursorDmaOff);
    } else {
        return false;
    }
    if (d->cur_visible) w32(d, kRegCurACntr, kCurModeArgb64x64);
    mmio_flush(d);
    return true;
}

bool i965_hw_cursor_move(FbDev* self, int32_t x, int32_t y, bool visible) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    d->cur_x = x;
    d->cur_y = y;
    d->cur_visible = visible;
    if (!visible) {
        w32(d, kRegCurACntr, 0u);
        mmio_flush(d);
        return true;
    }
    const int32_t px = x - static_cast<int32_t>(d->cur_hot_x);
    const int32_t py = y - static_cast<int32_t>(d->cur_hot_y);
    const uint32_t x_enc = (px < 0) ? ((1u << 15) | (static_cast<uint32_t>(-px) & 0x7FFFu))
                                    : (static_cast<uint32_t>(px) & 0x7FFFu);
    const uint32_t y_enc = (py < 0) ? ((1u << 15) | (static_cast<uint32_t>(-py) & 0x7FFFu))
                                    : (static_cast<uint32_t>(py) & 0x7FFFu);
    w32(d, kRegCurAPos, (y_enc << 16) | x_enc);
    w32(d, kRegCurACntr, kCurModeArgb64x64);
    w32(d, kRegCurABase, (d->gen == I965Gen::kGen45) ? d->cursor_gtt_off : (d->dma_pa + kCursorDmaOff));
    mmio_flush(d);
    return true;
}

// --- Hardware 2D Blitter (XY_COLOR_BLT / XY_SRC_COPY_BLT / XY_MONO_SRC_COPY_IMMEDIATE_BLT) ---
bool i965_hw_fill_rect(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                       uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes) return false;
    if (!i965_ring_wait_space(d, 6u)) return false;

    const uint32_t pitch_bytes = pitch_px * 4u;
    i965_ring_emit(d, kXyColorBlt | kBltWriteAlpha | kBltWriteRgb | 4u);
    i965_ring_emit(d, kBltDepth32 | (0xF0u << 16) | (pitch_bytes & 0xFFFFu));
    i965_ring_emit(d, ((y & 0xFFFFu) << 16) | (x & 0xFFFFu));
    i965_ring_emit(d, (((y + h) & 0xFFFFu) << 16) | ((x + w) & 0xFFFFu));
    i965_ring_emit(d, dst_vram_off);
    i965_ring_emit(d, rgb);
    i965_ring_commit(d);
    d->last_engine = 1u;
    return true;
}

bool i965_hw_blit_2d(FbDev* self, uint32_t dst_vram_off, uint32_t src_vram_off, uint32_t pitch_px,
                     uint32_t dx, uint32_t dy, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || src_vram_off >= d->base.vram_bytes) return false;
    if (!i965_ring_wait_space(d, 8u)) return false;

    const uint32_t pitch_bytes = pitch_px * 4u;
    i965_ring_emit(d, kXySrcCopyBlt | kBltWriteAlpha | kBltWriteRgb | 6u);
    i965_ring_emit(d, kBltDepth32 | (0xCCu << 16) | (pitch_bytes & 0xFFFFu));
    i965_ring_emit(d, ((dy & 0xFFFFu) << 16) | (dx & 0xFFFFu));
    i965_ring_emit(d, (((dy + h) & 0xFFFFu) << 16) | ((dx + w) & 0xFFFFu));
    i965_ring_emit(d, dst_vram_off);
    i965_ring_emit(d, ((sy & 0xFFFFu) << 16) | (sx & 0xFFFFu));
    i965_ring_emit(d, pitch_bytes & 0xFFFFu);
    i965_ring_emit(d, src_vram_off);
    i965_ring_commit(d);
    d->last_engine = 1u;
    return true;
}

bool i965_hw_blit_mono1bpp(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           uint32_t fg_rgb, uint32_t bg_rgb,
                           const uint8_t* bits, size_t bits_len) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (!d->ring_ready || !bits || w == 0u || h == 0u || pitch_px == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes) return false;
    const uint32_t row_bytes = (w + 7u) >> 3;
    const uint64_t total_bytes64 = static_cast<uint64_t>(row_bytes) * h;
    if (total_bytes64 > bits_len || total_bytes64 > 1000u) return false;
    const uint32_t total_bytes = static_cast<uint32_t>(total_bytes64);
    const uint32_t imm_dwords = (total_bytes + 3u) >> 2;
    if (imm_dwords > 250u) return false; // 5 + imm_dwords must fit in 8-bit length field (<= 255)
    if (!i965_ring_wait_space(d, 7u + imm_dwords)) return false;

    const uint32_t pitch_bytes = pitch_px * 4u;
    i965_ring_emit(d, kXyMonoSrcCopyImm | kBltWriteAlpha | kBltWriteRgb | ((5u + imm_dwords) & 0xFFu));
    i965_ring_emit(d, kBltDepth32 | (0xCCu << 16) | (pitch_bytes & 0xFFFFu));
    i965_ring_emit(d, ((y & 0xFFFFu) << 16) | (x & 0xFFFFu));
    i965_ring_emit(d, (((y + h) & 0xFFFFu) << 16) | ((x + w) & 0xFFFFu));
    i965_ring_emit(d, dst_vram_off);
    i965_ring_emit(d, bg_rgb);
    i965_ring_emit(d, fg_rgb);
    for (uint32_t i = 0; i < imm_dwords; ++i) {
        uint32_t dw = 0u;
        for (uint32_t b = 0; b < 4u; ++b) {
            const uint32_t idx = i * 4u + b;
            if (idx < total_bytes) dw |= static_cast<uint32_t>(bits[idx]) << (b * 8u);
        }
        i965_ring_emit(d, dw);
    }
    i965_ring_commit(d);
    return true;
}

bool i965_hw_clear_z16(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                       uint32_t w, uint32_t h, uint16_t z16) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (!d->ring_ready || w == 0u || h == 0u || pitch_px == 0u) return false;
    if (z_vram_off >= d->base.vram_bytes) return false;
    if (!i965_ring_wait_space(d, 6u)) return false;

    const uint32_t pitch_bytes = pitch_px * 2u;
    const uint32_t fill = (static_cast<uint32_t>(z16) << 16) | z16;
    i965_ring_emit(d, kXyColorBlt | 4u);
    i965_ring_emit(d, kBltDepth16 | (0xF0u << 16) | (pitch_bytes & 0xFFFFu));
    i965_ring_emit(d, 0u);
    i965_ring_emit(d, ((h & 0xFFFFu) << 16) | (w & 0xFFFFu));
    i965_ring_emit(d, z_vram_off);
    i965_ring_emit(d, fill);
    i965_ring_commit(d);
    d->last_engine = 1u;
    return true;
}

bool i965_hw_clear_z24s8(FbDev* self, uint32_t z_vram_off, uint32_t pitch_px,
                         uint32_t w, uint32_t h, uint32_t z24_s8, uint32_t /*clear_mask*/) {
    return i965_hw_fill_rect(self, z_vram_off, pitch_px, 0u, 0u, w, h, z24_s8);
}

// --- 3D State Setters ---
void i965_hw_set_3d_state(FbDev* self, uint32_t state_flags,
                          uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    d->state_flags = state_flags;
    d->scissor_x = sx; d->scissor_y = sy;
    d->scissor_w = sw; d->scissor_h = sh;
    d->state_dirty = true;
}

void i965_hw_set_alpha_func(FbDev* self, uint32_t func, uint8_t ref8) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    d->alpha_func = func;
    d->alpha_ref = ref8;
    d->state_dirty = true;
}

void i965_hw_set_fog(FbDev* self, bool enabled, uint32_t rgb) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    d->fog_enabled = enabled;
    d->fog_rgb = rgb;
    d->state_dirty = true;
}

void i965_hw_set_stencil(FbDev* self, uint32_t func, uint8_t ref, uint8_t mask, uint8_t writemask,
                         uint32_t sfail, uint32_t zfail, uint32_t zpass) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    d->stencil_func = func;
    d->stencil_ref = ref;
    d->stencil_mask = mask;
    d->stencil_writemask = writemask;
    d->stencil_sfail = sfail;
    d->stencil_zfail = zfail;
    d->stencil_zpass = zpass;
    d->state_dirty = true;
}

void i965_hw_set_z_format(FbDev* self, bool z24s8) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    d->z24s8 = z24s8;
    d->state_dirty = true;
}

void i965_hw_set_tex_meta(FbDev* self, uint32_t unit, uint8_t fmt,
                          uint8_t mip_levels, const uint32_t mip_off[4]) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (unit >= 2u) return;
    d->tex_fmt[unit] = fmt;
    d->tex_mips[unit] = (mip_levels > 0u && mip_levels <= 4u) ? mip_levels : 1u;
    for (uint32_t i = 0; i < 4u; ++i) d->tex_mip_off[unit][i] = mip_off ? mip_off[i] : 0u;
    d->state_dirty = true;
}

// --- Gen4 State-in-Memory Builders ---
void write_surface_state(I965Dev* d, uint32_t pool_off, uint32_t gtt_addr,
                         uint32_t w, uint32_t h, uint32_t pitch_bytes, uint32_t surf_fmt,
                         uint32_t mip_count) {
    auto* s = reinterpret_cast<volatile uint32_t*>(d->state_va + pool_off);
    // Gen4 SURFACE_STATE (6 dwords)
    s[0] = kSurfType2D | ((surf_fmt & 0x1FFu) << 18);
    s[1] = gtt_addr;
    s[2] = (((h - 1u) & 0x1FFFu) << 19) | (((w - 1u) & 0x1FFFu) << 6) | ((mip_count > 0u ? (mip_count - 1u) : 0u) << 2);
    s[3] = ((pitch_bytes - 1u) & 0x1FFFFu) << 3; // Linear (tiled_surface = 0)
    s[4] = 0u;
    s[5] = 0u;
}

void write_sampler_state(I965Dev* d, uint32_t pool_off, bool filter_linear, bool mip_en,
                         bool clamp_u, bool clamp_v, bool mirror_u, bool mirror_v) {
    auto* s = reinterpret_cast<volatile uint32_t*>(d->state_va + pool_off);
    const uint32_t filter = filter_linear ? 1u : 0u; // 0 = NEAREST, 1 = LINEAR
    const uint32_t mip_f  = mip_en ? (filter_linear ? 3u : 1u) : 0u; // 0=NONE, 1=NEAREST, 3=LINEAR
    const uint32_t wrap_u = clamp_u ? 1u : (mirror_u ? 2u : 0u);
    const uint32_t wrap_v = clamp_v ? 1u : (mirror_v ? 2u : 0u);
    // Gen4 SAMPLER_STATE (4 dwords)
    s[0] = (filter << 17) | (filter << 14) | (mip_f << 12); // mag/min/mip filter
    s[1] = (wrap_u << 6) | (wrap_v << 3) | 0u;              // TCX/TCY/TCZ address control
    s[2] = d->state_gtt_off + kStBorderColor;
    s[3] = 0u;
}

void i965_build_pipeline_states(I965Dev* d, uint32_t dst_vram_off, uint32_t pitch_px,
                                uint32_t z_vram_off, bool z_write,
                                uint32_t tex_count, uint32_t tex0_off, uint32_t tex0_w, uint32_t tex0_h,
                                uint32_t tex1_off, uint32_t tex1_w, uint32_t tex1_h,
                                uint32_t tex1_flags) {
    i965_upload_eu_kernels(d);

    const uint32_t rt_h = (d->base.height > 0u) ? d->base.height : 768u;
    write_surface_state(d, kStSurfRt, dst_vram_off, pitch_px, rt_h, pitch_px * 4u, kSurfFmtB8G8R8A8Unorm, 1u);

    if (tex_count >= 1u) {
        const uint32_t fmt0 = map_tex_format(d->tex_fmt[0]);
        const uint32_t pb0 = tex0_w * tex_bpp_bytes(d->tex_fmt[0]);
        write_surface_state(d, kStSurfTex0, tex0_off, tex0_w, tex0_h, pb0, fmt0, d->tex_mips[0]);
    }
    if (tex_count >= 2u) {
        const uint32_t fmt1 = map_tex_format(d->tex_fmt[1]);
        const uint32_t pb1 = tex1_w * tex_bpp_bytes(d->tex_fmt[1]);
        write_surface_state(d, kStSurfTex1, tex1_off, tex1_w, tex1_h, pb1, fmt1, d->tex_mips[1]);
    }

    auto* bt = reinterpret_cast<volatile uint32_t*>(d->state_va + kStBindTable);
    bt[0] = kStSurfRt;
    bt[1] = kStSurfTex0;
    bt[2] = kStSurfTex1;

    const bool filter0 = (d->state_flags & abi::k3dStateTexFilterLin) != 0u;
    const bool filter1 = (tex1_flags & abi::kDualTex1FilterLin) != 0u || filter0;
    const bool mip0 = ((d->state_flags & abi::k3dStateTexMipmap) != 0u) && (d->tex_mips[0] > 1u);
    const bool mip1 = ((tex1_flags & abi::kDualTex1Mipmap) != 0u) && (d->tex_mips[1] > 1u);
    write_sampler_state(d, kStSampler0, filter0, mip0,
                        (d->state_flags & abi::k3dStateTexClampU) != 0u,
                        (d->state_flags & abi::k3dStateTexClampV) != 0u,
                        (d->state_flags & abi::k3dStateTexMirrorU) != 0u,
                        (d->state_flags & abi::k3dStateTexMirrorV) != 0u);
    write_sampler_state(d, kStSampler1, filter1, mip1,
                        (tex1_flags & abi::kDualTex1ClampU) != 0u,
                        (tex1_flags & abi::kDualTex1ClampV) != 0u,
                        false, false);

    // Update CURBE constants (fog RGB + 1.0 + 2.0) when fog color changes
    if (d->last_fog_rgb != d->fog_rgb) {
        auto* cb = reinterpret_cast<volatile uint32_t*>(d->state_va + kStCurbeData);
        cb[0] = f2u(static_cast<float>((d->fog_rgb >> 16) & 0xFFu) * (1.0f / 255.0f));
        cb[1] = f2u(static_cast<float>((d->fog_rgb >> 8) & 0xFFu) * (1.0f / 255.0f));
        cb[2] = f2u(static_cast<float>(d->fog_rgb & 0xFFu) * (1.0f / 255.0f));
        cb[3] = f2u(1.0f);
        cb[4] = f2u(2.0f);
        for (uint32_t i = 5u; i < 16u; ++i) cb[i] = 0u;
        d->last_fog_rgb = d->fog_rgb;
    }

    auto* vp = reinterpret_cast<volatile uint32_t*>(d->state_va + kStCcViewport);
    vp[0] = f2u(0.0f);
    vp[1] = f2u(1.0f);

    // Color Calc State (CC_STATE, 8 dwords)
    auto* cc = reinterpret_cast<volatile uint32_t*>(d->state_va + kStCcState);
    for (uint32_t i = 0; i < 8u; ++i) cc[i] = 0u;

    const bool stencil_en = (d->state_flags & abi::k3dStateStencilTest) != 0u && d->z24s8;
    if (stencil_en) {
        cc[0] = (1u << 31) | // stencil_enable
                (map_cmp_func(d->stencil_func) << 28) |
                (map_stencil_op(d->stencil_sfail) << 25) |
                (map_stencil_op(d->stencil_zfail) << 22) |
                (map_stencil_op(d->stencil_zpass) << 19) |
                ((d->stencil_writemask != 0u) ? (1u << 18) : 0u);
        cc[1] = (static_cast<uint32_t>(d->stencil_ref) << 24) |
                (static_cast<uint32_t>(d->stencil_mask) << 16) |
                (static_cast<uint32_t>(d->stencil_writemask) << 8);
    }

    const bool use_z = (z_vram_off != 0xFFFFFFFFu);
    if (use_z) {
        uint32_t zcmp = kCmpLess;
        if ((d->state_flags & abi::k3dStateDepthAlways) != 0u) zcmp = kCmpAlways;
        else if ((d->state_flags & abi::k3dStateDepthLeq) != 0u) zcmp = kCmpLEqual;
        else if ((d->state_flags & abi::k3dStateDepthGeq) != 0u) zcmp = kCmpGEqual;
        else if ((d->state_flags & abi::k3dStateDepthGt) != 0u)  zcmp = kCmpGreater;
        else if ((d->state_flags & abi::k3dStateDepthEq) != 0u)  zcmp = kCmpEqual;
        else if ((d->state_flags & abi::k3dStateDepthNeq) != 0u) zcmp = kCmpNotEqual;
        cc[2] = (1u << 0) |                         // depth_test_enable
                (zcmp << 1) |                       // depth_test_func
                (z_write ? (1u << 4) : 0u);         // depth_write_enable
    }

    const bool alpha_test = (d->state_flags & abi::k3dStateAlphaTest) != 0u;
    if (alpha_test) {
        cc[3] |= (1u << 11) | (map_cmp_func(d->alpha_func) << 8);
        cc[7] = f2u(static_cast<float>(d->alpha_ref) / 255.0f);
    }

    const bool blend = (d->state_flags & (abi::k3dStateBlend | abi::k3dStateBlendAdd |
                                          abi::k3dStateBlendMul | abi::k3dStateBlendMul2x)) != 0u;
    if (blend) {
        uint32_t src_f = kBlendSrcAlpha, dst_f = kBlendInvSrcAlpha;
        if ((d->state_flags & abi::k3dStateBlendAdd) != 0u) {
            src_f = kBlendOne; dst_f = kBlendOne;
        } else if ((d->state_flags & abi::k3dStateBlendMul) != 0u) {
            src_f = kBlendDstColor; dst_f = kBlendZero;
        } else if ((d->state_flags & abi::k3dStateBlendMul2x) != 0u) {
            src_f = kBlendDstColor; dst_f = kBlendSrcColor;
        } else if ((d->state_flags & abi::k3dStateBlendSrcCol) != 0u) {
            src_f = kBlendInvDstColor; dst_f = kBlendInvSrcColor;
        } else if ((d->state_flags & abi::k3dStateBlendDstA) != 0u) {
            src_f = kBlendDstAlpha; dst_f = kBlendInvDstAlpha;
        }
        cc[3] |= (1u << 12); // color_blend_enable
        cc[5] = (src_f << 22) | (dst_f << 17) | (src_f << 12) | (dst_f << 7);
    }
    cc[4] = d->state_gtt_off + kStCcViewport;

    // VS Unit State (disabled — pass-through screen-space vertices)
    auto* vs = reinterpret_cast<volatile uint32_t*>(d->state_va + kStVsState);
    for (uint32_t i = 0; i < 8u; ++i) vs[i] = 0u;

    // SF Unit State (8 dwords)
    auto* sf = reinterpret_cast<volatile uint32_t*>(d->state_va + kStSfState);
    for (uint32_t i = 0; i < 8u; ++i) sf[i] = 0u;
    const uint32_t sf_kernel = (tex_count == 0u) ? kStKernelSf0 : ((tex_count == 1u) ? kStKernelSf1 : kStKernelSf2);
    const uint32_t urb_read_len = (tex_count == 0u) ? 1u : ((tex_count == 1u) ? 2u : 3u);
    sf[0] = (d->state_gtt_off + sf_kernel) | (1u << 1); // grf_reg_count = 1
    sf[1] = (urb_read_len << 11) | (1u << 18);          // dispatch_grf_start_reg = 1
    sf[4] = (4u << 25) | (1u << 19);                    // max_threads=4, urb_entry_allocation_size=1
    sf[6] = (1u << 30) | (1u << 29);                    // cull_mode=NONE, front_winding=CCW

    // WM Unit State (8 dwords)
    auto* wm = reinterpret_cast<volatile uint32_t*>(d->state_va + kStWmState);
    for (uint32_t i = 0; i < 8u; ++i) wm[i] = 0u;
    uint32_t wm_kernel = kStKernelWmDyn;
    bool custom_wm = false;
    if (d->bound_fs_id != 0u) {
        for (size_t i = 0; i < kMaxI965Shaders; ++i) {
            if (d->shader_valid[i] && d->shader_ids[i] == d->bound_fs_id) {
                wm_kernel = kStKernelTgsiBase + static_cast<uint32_t>(i) * kStKernelTgsiSize;
                custom_wm = true;
                break;
            }
        }
    }
    if (!custom_wm) {
        i965_compile_wm_kernel(d, tex_count, tex1_flags);
    }
    wm[0] = (d->state_gtt_off + wm_kernel) | (3u << 1); // grf_reg_count = 3 (64 GRFs)
    wm[1] = (3u << 18);                                 // binding_table_entry_count = 3
    wm[3] = (1u << 18) | (urb_read_len << 11) | (1u << 0); // dispatch_grf_start=1, curbe_read_len=1
    wm[4] = (d->state_gtt_off + kStSampler0) | (tex_count << 27);
    wm[5] = (31u << 25) | (1u << 19) | (1u << 0);       // max_threads=32, thread_dispatch_enable, SIMD8_dispatch
    wm[6] = (tex_count + 1u) << 20;                     // num_sf_outputs
}

void i965_emit_3d_pipeline(I965Dev* d, uint32_t dst_vram_off, uint32_t pitch_px,
                           uint32_t z_vram_off, bool z_write,
                           uint32_t tex_count, uint32_t tex0_off, uint32_t tex0_w, uint32_t tex0_h,
                           uint32_t tex1_off, uint32_t tex1_w, uint32_t tex1_h,
                           uint32_t tex1_flags, uint32_t vb_off, uint32_t vtx_stride_bytes) {
    const bool full_setup = !d->pipeline_inited || d->last_engine != 2u;
    const bool state_changed = full_setup || d->state_dirty ||
                               d->last_dst_off != dst_vram_off ||
                               d->last_z_off != z_vram_off ||
                               d->last_pitch != pitch_px ||
                               d->last_tex_count != tex_count ||
                               (tex_count >= 1u && d->last_tex0_off != tex0_off) ||
                               (tex_count >= 2u && d->last_tex1_off != tex1_off);

    if (state_changed) {
        i965_build_pipeline_states(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                                   tex_count, tex0_off, tex0_w, tex0_h, tex1_off, tex1_w, tex1_h, tex1_flags);
    }

    if (full_setup) {
        if (d->last_engine == 1u) i965_ring_emit(d, kMiFlush);
        // 1. PIPELINE_SELECT (3D)
        i965_ring_emit(d, (d->gen == I965Gen::kGen45) ? kCmdPipelineSelectGen45 : kCmdPipelineSelectGen4);

        // 2. STATE_BASE_ADDRESS (6 dwords)
        i965_ring_emit(d, kCmdStateBaseAddress);
        i965_ring_emit(d, d->state_gtt_off | 1u); // General State Base
        i965_ring_emit(d, d->state_gtt_off | 1u); // Surface State Base
        i965_ring_emit(d, d->state_gtt_off | 1u); // Indirect Object Base
        i965_ring_emit(d, 0xFFFFF001u);           // General State Upper Bound
        i965_ring_emit(d, 0xFFFFF001u);           // Indirect Object Upper Bound

        // 3. STATE_SIP (2 dwords)
        i965_ring_emit(d, kCmdStateSip);
        i965_ring_emit(d, 0u);

        // 4. URB_FENCE & CS_URB_STATE (Gen4 = 256 URB entries, Gen4.5 = 384 URB entries)
        const uint32_t urb_vs = 64u, urb_gs = 64u, urb_clp = 64u, urb_sf = 192u, urb_cs = 256u;
        i965_ring_emit(d, kCmdUrbFence | (1u << 13) | (1u << 12) | (1u << 11) | (1u << 10) | (1u << 9));
        i965_ring_emit(d, (urb_clp << 20) | (urb_gs << 10) | urb_vs);
        i965_ring_emit(d, (urb_cs << 10) | urb_sf);
        i965_ring_emit(d, kCmdCsUrbState);
        i965_ring_emit(d, (1u << 4) | 0u);
    }

    if (state_changed) {
        // Upload CURBE constant buffer (fog color + constants)
        i965_ring_emit(d, kCmdConstantBuffer | (1u << 8));
        i965_ring_emit(d, (d->state_gtt_off + kStCurbeData) | 0u); // 1 x 64B chunk

        // 5. 3DSTATE_PIPELINED_POINTERS (7 dwords)
        i965_ring_emit(d, kCmdPipelinedPointers);
        i965_ring_emit(d, d->state_gtt_off + kStVsState);
        i965_ring_emit(d, 0u); // GS disabled
        i965_ring_emit(d, 0u); // CLIP disabled
        i965_ring_emit(d, d->state_gtt_off + kStSfState);
        i965_ring_emit(d, d->state_gtt_off + kStWmState);
        i965_ring_emit(d, d->state_gtt_off + kStCcState);

        // 6. 3DSTATE_BINDING_TABLE_POINTERS (6 dwords)
        i965_ring_emit(d, kCmdBindingTablePtrs);
        i965_ring_emit(d, 0u);
        i965_ring_emit(d, 0u);
        i965_ring_emit(d, 0u);
        i965_ring_emit(d, 0u);
        i965_ring_emit(d, kStBindTable);

        // 7. 3DSTATE_DEPTH_BUFFER
        const bool use_z = (z_vram_off != 0xFFFFFFFFu);
        const uint32_t z_fmt = d->z24s8 ? kDepthFmtD24UnormS8Uint : kDepthFmtD16Unorm;
        const uint32_t z_pitch = pitch_px * (d->z24s8 ? 4u : 2u);
        const uint32_t rt_h = (d->base.height > 0u) ? d->base.height : 768u;
        i965_ring_emit(d, (d->gen == I965Gen::kGen45) ? kCmdDepthBufferGen45 : kCmdDepthBufferGen4);
        i965_ring_emit(d, (use_z ? (1u << 29) : (7u << 29)) | (z_fmt << 18) | ((z_pitch - 1u) & 0x1FFFFu));
        i965_ring_emit(d, use_z ? z_vram_off : 0u);
        i965_ring_emit(d, (((rt_h - 1u) & 0x1FFFu) << 19) | (((pitch_px - 1u) & 0x1FFFu) << 6));
        i965_ring_emit(d, 0u);
        if (d->gen == I965Gen::kGen45) i965_ring_emit(d, 0u);

        // 8. 3DSTATE_DRAWING_RECTANGLE (4 dwords — integrates scissor rect)
        uint32_t min_x = 0u, min_y = 0u;
        uint32_t max_x = (pitch_px > 0u) ? (pitch_px - 1u) : 1023u;
        uint32_t max_y = (rt_h > 0u) ? (rt_h - 1u) : 767u;
        if ((d->state_flags & abi::k3dStateScissor) != 0u && d->scissor_w > 0u && d->scissor_h > 0u) {
            min_x = d->scissor_x;
            min_y = d->scissor_y;
            max_x = d->scissor_x + d->scissor_w - 1u;
            max_y = d->scissor_y + d->scissor_h - 1u;
        }
        i965_ring_emit(d, kCmdDrawingRectangle);
        i965_ring_emit(d, ((min_y & 0xFFFFu) << 16) | (min_x & 0xFFFFu));
        i965_ring_emit(d, ((max_y & 0xFFFFu) << 16) | (max_x & 0xFFFFu));
        i965_ring_emit(d, 0u);

        // 10. 3DSTATE_VERTEX_ELEMENTS (XYZW + RGBA + Spec/Fog + optional UV0 + optional UV1)
        const uint32_t num_elems = 3u + tex_count;
        i965_ring_emit(d, kCmdVertexElements | ((2u * num_elems - 1u) & 0xFFu));
        // Elem 0: XYZW (offset 0, R32G32B32A32_FLOAT)
        i965_ring_emit(d, (0u << 27) | (1u << 26) | (kSurfFmtR32G32B32A32F << 16) | 0u);
        i965_ring_emit(d, (1u << 28) | (1u << 24) | (1u << 20) | (1u << 16));
        // Elem 1: Diffuse Color (offset 16, B8G8R8A8_UNORM)
        i965_ring_emit(d, (0u << 27) | (1u << 26) | (kSurfFmtB8G8R8A8Unorm << 16) | 16u);
        i965_ring_emit(d, (1u << 28) | (1u << 24) | (1u << 20) | (1u << 16));
        // Elem 2: Specular RGB + Fog Alpha (offset 20, B8G8R8A8_UNORM)
        i965_ring_emit(d, (0u << 27) | (1u << 26) | (kSurfFmtB8G8R8A8Unorm << 16) | 20u);
        i965_ring_emit(d, (1u << 28) | (1u << 24) | (1u << 20) | (1u << 16));
        if (tex_count >= 1u) {
            i965_ring_emit(d, (0u << 27) | (1u << 26) | (kSurfFmtR32G32F << 16) | 24u);
            i965_ring_emit(d, (1u << 28) | (1u << 24) | (2u << 20) | (3u << 16));
        }
        if (tex_count >= 2u) {
            i965_ring_emit(d, (0u << 27) | (1u << 26) | (kSurfFmtR32G32F << 16) | 32u);
            i965_ring_emit(d, (1u << 28) | (1u << 24) | (2u << 20) | (3u << 16));
        }

        d->last_dst_off   = dst_vram_off;
        d->last_z_off     = z_vram_off;
        d->last_pitch     = pitch_px;
        d->last_tex_count = tex_count;
        d->last_tex0_off  = tex0_off;
        d->last_tex1_off  = tex1_off;
    }

    // 9. 3DSTATE_VERTEX_BUFFERS (always updated for new VB offset)
    i965_ring_emit(d, kCmdVertexBuffers);
    i965_ring_emit(d, (0u << 27) | (vtx_stride_bytes & 0x7FFu));
    i965_ring_emit(d, vb_off);
    i965_ring_emit(d, d->vb_gtt_off + kVbPoolBytes - 1u);
    i965_ring_emit(d, 0u);

    d->pipeline_inited = true;
    d->state_dirty = false;
    d->last_engine = 2u;
}

uint32_t i965_alloc_vb(I965Dev* d, uint32_t bytes, volatile uint32_t** out_cpu) {
    const uint32_t aligned = (bytes + 63u) & ~63u;
    if (d->vb_write_off + aligned > kVbPoolBytes) {
        i965_wait_idle(&d->base);
        d->vb_write_off = 0u;
    }
    const uint32_t off = d->vb_write_off;
    d->vb_write_off += aligned;
    *out_cpu = reinterpret_cast<volatile uint32_t*>(d->vb_va + off);
    return d->vb_gtt_off + off;
}

void i965_emit_3d_primitive(I965Dev* d, uint32_t vtx_count) {
    // 3DPRIMITIVE: TRILIST (0x04), sequential vertices
    i965_ring_emit(d, kCmd3dPrimitive | (0x04u << 10));
    i965_ring_emit(d, vtx_count);
    i965_ring_emit(d, 0u); // start_vertex_location
    i965_ring_emit(d, 1u); // instance_count
    i965_ring_emit(d, 0u); // start_instance_location
    i965_ring_emit(d, 0u); // base_vertex_location
}

// --- 3D Draw Hooks ---
bool i965_hw_draw_gouraud_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                              uint32_t z_vram_off, bool z_write,
                              int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0,
                              int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1,
                              int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (!d->ring_ready || pitch_px == 0u || dst_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    volatile uint32_t* vb = nullptr;
    const uint32_t vb_gtt = i965_alloc_vb(d, 3u * 6u * 4u, &vb);
    const int32_t xs[3] = {x0, x1, x2}, ys[3] = {y0, y1, y2}, zs[3] = {z0, z1, z2};
    const uint32_t cs[3] = {rgb0, rgb1, rgb2};
    for (uint32_t i = 0; i < 3u; ++i) {
        vb[i * 6u + 0u] = f2u(static_cast<float>(xs[i]));
        vb[i * 6u + 1u] = f2u(static_cast<float>(ys[i]));
        vb[i * 6u + 2u] = f2u(static_cast<float>(zs[i]) / 65535.0f);
        vb[i * 6u + 3u] = f2u(1.0f);
        vb[i * 6u + 4u] = cs[i];
        vb[i * 6u + 5u] = 0u;
    }

    if (!i965_ring_wait_space(d, 64u)) return false;
    i965_emit_3d_pipeline(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                          0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, vb_gtt, 24u);
    i965_emit_3d_primitive(d, 3u);
    i965_ring_commit(d);
    return true;
}

bool i965_hw_draw_tex_tri(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                          uint32_t z_vram_off, bool z_write,
                          uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                          int32_t x0, int32_t y0, int32_t z0, uint32_t rgb0, int32_t u0, int32_t v0, int32_t q0,
                          int32_t x1, int32_t y1, int32_t z1, uint32_t rgb1, int32_t u1, int32_t v1, int32_t q1,
                          int32_t x2, int32_t y2, int32_t z2, uint32_t rgb2, int32_t u2, int32_t v2, int32_t q2) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (!d->ring_ready || pitch_px == 0u || tex_w == 0u || tex_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    volatile uint32_t* vb = nullptr;
    const uint32_t vb_gtt = i965_alloc_vb(d, 3u * 8u * 4u, &vb);
    const int32_t xs[3] = {x0, x1, x2}, ys[3] = {y0, y1, y2}, zs[3] = {z0, z1, z2};
    const int32_t us[3] = {u0, u1, u2}, vs[3] = {v0, v1, v2}, qs[3] = {q0, q1, q2};
    const uint32_t cs[3] = {rgb0, rgb1, rgb2};
    const float inv_uv = 1.0f / 65536.0f;
    for (uint32_t i = 0; i < 3u; ++i) {
        const float rhw = (qs[i] != 0) ? (static_cast<float>(qs[i]) * inv_uv) : 1.0f;
        vb[i * 8u + 0u] = f2u(static_cast<float>(xs[i]));
        vb[i * 8u + 1u] = f2u(static_cast<float>(ys[i]));
        vb[i * 8u + 2u] = f2u(static_cast<float>(zs[i]) / 65535.0f);
        vb[i * 8u + 3u] = f2u(rhw);
        vb[i * 8u + 4u] = cs[i];
        vb[i * 8u + 5u] = 0u;
        vb[i * 8u + 6u] = f2u(static_cast<float>(us[i]) * inv_uv);
        vb[i * 8u + 7u] = f2u(static_cast<float>(vs[i]) * inv_uv);
    }

    if (!i965_ring_wait_space(d, 64u)) return false;
    i965_emit_3d_pipeline(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                          1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, vb_gtt, 32u);
    i965_emit_3d_primitive(d, 3u);
    i965_ring_commit(d);
    return true;
}

bool i965_hw_draw_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                           uint32_t z_vram_off, bool z_write,
                           uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                           const abi::GpuTexVertex3dZ* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<I965Dev*>(self);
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
        const uint32_t vb_gtt = i965_alloc_vb(d, vcount * 8u * 4u, &vb);
        for (uint32_t i = 0; i < vcount; ++i) {
            const auto& v = verts[done * 3u + i];
            vb[i * 8u + 0u] = f2u(static_cast<float>(v.x));
            vb[i * 8u + 1u] = f2u(static_cast<float>(v.y));
            vb[i * 8u + 2u] = f2u(static_cast<float>(v.z) / 65535.0f);
            vb[i * 8u + 3u] = f2u((v.q != 0) ? (static_cast<float>(v.q) * inv_uv) : 1.0f);
            vb[i * 8u + 4u] = v.rgb;
            vb[i * 8u + 5u] = 0u;
            vb[i * 8u + 6u] = f2u(static_cast<float>(v.u) * inv_uv);
            vb[i * 8u + 7u] = f2u(static_cast<float>(v.v) * inv_uv);
        }
        if (!i965_ring_wait_space(d, 64u)) return false;
        i965_emit_3d_pipeline(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                              1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, vb_gtt, 32u);
        i965_emit_3d_primitive(d, vcount);
        i965_ring_commit(d);
        done += batch;
    }
    return true;
}

bool i965_hw_draw_dual_tex_tris(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                uint32_t z_vram_off, bool z_write,
                                uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                uint32_t tex1_flags,
                                const abi::GpuDualTexVertex3dZ* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<I965Dev*>(self);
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
        const uint32_t vb_gtt = i965_alloc_vb(d, vcount * 10u * 4u, &vb);
        for (uint32_t i = 0; i < vcount; ++i) {
            const auto& v = verts[done * 3u + i];
            vb[i * 10u + 0u] = f2u(static_cast<float>(v.x));
            vb[i * 10u + 1u] = f2u(static_cast<float>(v.y));
            vb[i * 10u + 2u] = f2u(static_cast<float>(v.z) / 65535.0f);
            vb[i * 10u + 3u] = f2u((v.q != 0) ? (static_cast<float>(v.q) * inv_uv) : 1.0f);
            vb[i * 10u + 4u] = v.rgb;
            vb[i * 10u + 5u] = 0u;
            vb[i * 10u + 6u] = f2u(static_cast<float>(v.u0) * inv_uv);
            vb[i * 10u + 7u] = f2u(static_cast<float>(v.v0) * inv_uv);
            vb[i * 10u + 8u] = f2u(static_cast<float>(v.u1) * inv_uv);
            vb[i * 10u + 9u] = f2u(static_cast<float>(v.v1) * inv_uv);
        }
        if (!i965_ring_wait_space(d, 64u)) return false;
        i965_emit_3d_pipeline(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                              2u, tex0_vram_off, tex0_w, tex0_h,
                              tex1_vram_off, tex1_w, tex1_h, tex1_flags, vb_gtt, 40u);
        i965_emit_3d_primitive(d, vcount);
        i965_ring_commit(d);
        done += batch;
    }
    return true;
}

bool i965_hw_draw_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                             uint32_t z_vram_off, bool z_write,
                             uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                             const abi::GpuWarpVtx1F* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (!d->ring_ready || !verts || tri_count == 0u || pitch_px == 0u || tex_w == 0u || tex_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    // GpuWarpVtx1F is 8 dwords (32 bytes): x, y, z, rhw, color, spec, u0, v0 — matches our VB layout 1:1.
    const uint32_t max_batch = 512u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_batch) ? max_batch : (tri_count - done);
        const uint32_t vcount = batch * 3u;
        const uint32_t total_dw = vcount * 8u;
        volatile uint32_t* vb = nullptr;
        const uint32_t vb_gtt = i965_alloc_vb(d, total_dw * 4u, &vb);
        const auto* src = reinterpret_cast<const uint32_t*>(verts + done * 3u);
        for (uint32_t i = 0; i < total_dw; ++i) vb[i] = src[i];

        if (!i965_ring_wait_space(d, 64u)) return false;
        i965_emit_3d_pipeline(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                              1u, tex_vram_off, tex_w, tex_h, 0u, 0u, 0u, 0u, vb_gtt, 32u);
        i965_emit_3d_primitive(d, vcount);
        i965_ring_commit(d);
        done += batch;
    }
    return true;
}

bool i965_hw_draw_dual_tex_tris_f(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                                  uint32_t z_vram_off, bool z_write,
                                  uint32_t tex0_vram_off, uint32_t tex0_w, uint32_t tex0_h,
                                  uint32_t tex1_vram_off, uint32_t tex1_w, uint32_t tex1_h,
                                  uint32_t tex1_flags,
                                  const abi::GpuWarpVtx2F* verts, uint32_t tri_count) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (!d->ring_ready || !verts || tri_count == 0u || pitch_px == 0u) return false;
    if (tex0_w == 0u || tex0_h == 0u || tex1_w == 0u || tex1_h == 0u) return false;
    if (dst_vram_off >= d->base.vram_bytes || tex0_vram_off >= d->base.vram_bytes ||
        tex1_vram_off >= d->base.vram_bytes) return false;
    if (z_vram_off != 0xFFFFFFFFu && z_vram_off >= d->base.vram_bytes) return false;

    // GpuWarpVtx2F is 10 dwords (40 bytes): x, y, z, rhw, color, spec, u0, v0, u1, v1 — matches our VB layout 1:1.
    const uint32_t max_batch = 384u;
    uint32_t done = 0u;
    while (done < tri_count) {
        const uint32_t batch = (tri_count - done > max_batch) ? max_batch : (tri_count - done);
        const uint32_t vcount = batch * 3u;
        const uint32_t total_dw = vcount * 10u;
        volatile uint32_t* vb = nullptr;
        const uint32_t vb_gtt = i965_alloc_vb(d, total_dw * 4u, &vb);
        const auto* src = reinterpret_cast<const uint32_t*>(verts + done * 3u);
        for (uint32_t i = 0; i < total_dw; ++i) vb[i] = src[i];

        if (!i965_ring_wait_space(d, 64u)) return false;
        i965_emit_3d_pipeline(d, dst_vram_off, pitch_px, z_vram_off, z_write,
                              2u, tex0_vram_off, tex0_w, tex0_h,
                              tex1_vram_off, tex1_w, tex1_h, tex1_flags, vb_gtt, 40u);
        i965_emit_3d_primitive(d, vcount);
        i965_ring_commit(d);
        done += batch;
    }
    return true;
}

bool i965_hw_upload_tex(FbDev* self, uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                        uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                        const uint32_t* pixels) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (!upload_tex_linear(d->base.pixels, d->base.vram_bytes, tex_vram_off, tex_w, tex_h,
                           x, y, w, h, pixels)) {
        return false;
    }
    if (d->ring_ready && d->last_engine == 2u && i965_ring_wait_space(d, 4u)) {
        i965_ring_emit(d, kCmdPipeControl);
        i965_ring_emit(d, (1u << 10) | (1u << 0)); // TC_FLUSH | DC_FLUSH
        i965_ring_emit(d, 0u);
        i965_ring_emit(d, 0u);
        i965_ring_commit(d);
    }
    return true;
}

// Minimal TGSI Fragment Shader -> Intel Gen4/Gen4.5 SIMD8 WM EU compiler
bool i965_map_tgsi_reg(const TgsiReg& reg, uint32_t* out_file, uint32_t* out_grf) {
    uint32_t file = kEuFileGrf, base = 8u;
    switch (reg.file) {
        case TgsiRegFile::kOut:   file = kEuFileMrf; base = 2u; break;
        case TgsiRegFile::kTemp:  file = kEuFileGrf; base = 16u + (reg.idx & 3u) * 4u; break;
        case TgsiRegFile::kIn:    file = kEuFileGrf; base = (reg.idx == 0u) ? 8u : 12u; break;
        case TgsiRegFile::kConst: file = kEuFileGrf; base = 2u; break;
        case TgsiRegFile::kSamp:  file = kEuFileImm; base = reg.idx & 1u; break;
        default: return false;
    }
    if (out_file) *out_file = file;
    if (out_grf)  *out_grf = base;
    return true;
}

bool i965_hw_create_shader(FbDev* self, uint32_t shader_id, uint32_t stage,
                           const char* tgsi, size_t len) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (stage != 1u || shader_id == 0u || !tgsi || len == 0u || d->state_va == 0) return false;

    const uint32_t kDpRtWriteSimd8 = (0u << 0) | (0x08u << 8) | (0x0Cu << 12);
    EuProg p{};
    p.emit(eu_op2(kEuOpMov, kEuExec8, kEuFileMrf, 0, kEuTypeUd, kEuFileGrf, 0, kEuTypeUd, 0, 0, 0, 1u));
    // Interpolate IN[0] (RGBA) -> r8..r11 and IN[1] (UV0) -> r12..r13
    for (uint32_t c = 0; c < 4u; ++c) p.emit_interp(d->gen, kEuFileGrf, 8u + c, 3u + c, 1u);
    p.emit_interp(d->gen, kEuFileGrf, 12u, 7u, 1u);
    p.emit_interp(d->gen, kEuFileGrf, 13u, 8u, 1u);

    size_t pos = 0;
    uint32_t emitted = 0u;
    while (pos < len && p.count < 88u) {
        size_t nl = pos;
        while (nl < len && tgsi[nl] != '\n') ++nl;
        TgsiInsn ins{};
        const bool ok = tgsi_parse_line(tgsi + pos, nl - pos, &ins);
        pos = (nl < len) ? (nl + 1u) : len;
        if (!ok) continue;

        if (ins.op == TgsiOp::kTex && ins.num_ops >= 3u) {
            uint32_t df = 0, dg = 0, cf = 0, cg = 0, sf = 0, sg = 0;
            if (i965_map_tgsi_reg(ins.ops[0], &df, &dg) &&
                i965_map_tgsi_reg(ins.ops[1], &cf, &cg) &&
                i965_map_tgsi_reg(ins.ops[2], &sf, &sg)) {
                const uint32_t sdesc = ((1u + sg) << 0) | (sg << 8);
                p.emit(eu_op2(kEuOpMov, kEuExec8, kEuFileMrf, 1u, kEuTypeF, cf, cg, kEuTypeF, 0, 0, 0));
                p.emit(eu_op2(kEuOpMov, kEuExec8, kEuFileMrf, 2u, kEuTypeF, cf, cg + 1u, kEuTypeF, 0, 0, 0));
                p.emit(eu_send(kEuExec8, (df == kEuFileGrf) ? dg : 28u, 0, kSfidSampler, 3u, 4u, sdesc, false));
                if (df == kEuFileMrf) {
                    for (uint32_t c = 0; c < 4u; ++c)
                        p.emit(eu_op2(kEuOpMov, kEuExec8, kEuFileMrf, dg + c, kEuTypeF, kEuFileGrf, 28u + c, kEuTypeF, 0, 0, 0));
                }
                ++emitted;
            }
            continue;
        }
        if (ins.op == TgsiOp::kMad && ins.num_ops >= 4u) {
            uint32_t df = 0, dg = 0, f0 = 0, g0 = 0, f1 = 0, g1 = 0, f2 = 0, g2 = 0;
            if (i965_map_tgsi_reg(ins.ops[0], &df, &dg) &&
                i965_map_tgsi_reg(ins.ops[1], &f0, &g0) &&
                i965_map_tgsi_reg(ins.ops[2], &f1, &g1) &&
                i965_map_tgsi_reg(ins.ops[3], &f2, &g2)) {
                for (uint32_t c = 0; c < 4u; ++c) {
                    p.emit(eu_op2(kEuOpMul, kEuExec8, kEuFileGrf, 28u + c, kEuTypeF, f0, g0 + c, kEuTypeF, f1, g1 + c, kEuTypeF));
                    p.emit(eu_op2(kEuOpAdd, kEuExec8, df, dg + c, kEuTypeF, kEuFileGrf, 28u + c, kEuTypeF, f2, g2 + c, kEuTypeF, 0u, false, ins.sat));
                }
                ++emitted;
            }
            continue;
        }

        uint32_t eu_op = 0xFFu;
        bool is_sub = false;
        switch (ins.op) {
            case TgsiOp::kMov: eu_op = kEuOpMov; break;
            case TgsiOp::kAdd: eu_op = kEuOpAdd; break;
            case TgsiOp::kSub: eu_op = kEuOpAdd; is_sub = true; break;
            case TgsiOp::kMul: eu_op = kEuOpMul; break;
            case TgsiOp::kDp3: eu_op = kEuOpDp3; break;
            case TgsiOp::kDp4: eu_op = kEuOpDp4; break;
            default: break;
        }
        if (eu_op != 0xFFu && ins.num_ops >= 2u) {
            uint32_t df = 0, dg = 0, f0 = 0, g0 = 0, f1 = kEuFileGrf, g1 = 0;
            bool neg1 = false;
            if (!i965_map_tgsi_reg(ins.ops[0], &df, &dg)) continue;
            if (!i965_map_tgsi_reg(ins.ops[1], &f0, &g0)) continue;
            if (ins.num_ops >= 3u) {
                (void)i965_map_tgsi_reg(ins.ops[2], &f1, &g1);
                neg1 = ins.ops[2].neg;
            }
            for (uint32_t c = 0; c < 4u; ++c) {
                p.emit(eu_op2(eu_op, kEuExec8, df, dg + c, kEuTypeF, f0, g0 + c, kEuTypeF,
                              f1, g1 + c, kEuTypeF, 0u, is_sub ^ neg1, ins.sat));
            }
            ++emitted;
        }
    }
    if (emitted == 0u) return false;
    p.emit(eu_send(kEuExec8, 0, 0, kSfidDataPort, 6u, 0u, kDpRtWriteSimd8, true));
    if (p.overflow || static_cast<uint32_t>(p.count) * 16u > kStKernelTgsiSize) return false;

    size_t slot = kMaxI965Shaders;
    for (size_t i = 0; i < kMaxI965Shaders; ++i) {
        if (d->shader_valid[i] && d->shader_ids[i] == shader_id) { slot = i; break; }
        if (!d->shader_valid[i] && slot == kMaxI965Shaders) slot = i;
    }
    if (slot >= kMaxI965Shaders) slot = 0u;
    d->shader_valid[slot] = true;
    d->shader_ids[slot] = shader_id;
    write_kernel(d, kStKernelTgsiBase + static_cast<uint32_t>(slot) * kStKernelTgsiSize, p.insns, p.count);
    if (d->bound_fs_id == shader_id) d->state_dirty = true;
    return true;
}

bool i965_hw_bind_shader(FbDev* self, uint32_t stage, uint32_t shader_id) {
    auto* d = reinterpret_cast<I965Dev*>(self);
    if (stage != 1u) return false;
    d->bound_fs_id = shader_id;
    d->state_dirty = true;
    return true;
}

const char* i965_chip_name(uint16_t dev_id, I965Gen* out_gen) {
    switch (dev_id) {
        case abi::kPciDevIntelI946GZ:
        case abi::kPciDevIntelQ965:
            *out_gen = I965Gen::kGen4;
            return "intel-gma3000";
        case abi::kPciDevIntelG35:
            *out_gen = I965Gen::kGen4;
            return "intel-x3500";
        case abi::kPciDevIntelG965:
            *out_gen = I965Gen::kGen4;
            return "intel-x3000";
        case abi::kPciDevIntelGM965:
        case abi::kPciDevIntelGME965:
            *out_gen = I965Gen::kGen4;
            return "intel-x3100";
        case abi::kPciDevIntelGM45:
        case abi::kPciDevIntelEgl:
        case abi::kPciDevIntelQ45:
        case abi::kPciDevIntelG45:
        case abi::kPciDevIntelG41:
        case abi::kPciDevIntelB43:
        case abi::kPciDevIntelB43Rev:
            *out_gen = I965Gen::kGen45;
            return "intel-x4500";
        default:
            *out_gen = I965Gen::kGen4;
            return "intel-i965";
    }
}

} // namespace

FbDev* probe_intel_i965_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.mmio_va == 0 || pinfo.mmio2_va == 0) return nullptr;

    I965Dev& d = g_i965;
    d = I965Dev{};
    d.mmio = static_cast<uintptr_t>(pinfo.mmio2_va);
    d.ring = &ring;
    d.device_id = pinfo.device;
    d.irq = pinfo.irq;

    const char* name = i965_chip_name(pinfo.device, &d.gen);

    constexpr size_t kDefaultVramBytes = 32u * 1024u * 1024u;

    // Verify GTT enable status via PGETBL_CTL and clamp usable VRAM if readable GTT has <32 MiB valid.
    d.gtt_enabled = (r32(&d, kRegPgetblCtl) & kPgetblEnabled) != 0u;
    const uintptr_t gtt_off = (d.gen == I965Gen::kGen45) ? kGttMmioOffGen45 : kGttMmioOffGen4;
    if (pinfo.bar0_size > gtt_off) {
        uintptr_t mapped_bar0 = (pinfo.bar0_size < kMmioMappedCap) ? pinfo.bar0_size : kMmioMappedCap;
        if (pinfo.mmio_va > pinfo.mmio2_va) {
            const uintptr_t gap = static_cast<uintptr_t>(pinfo.mmio_va - pinfo.mmio2_va);
            if (mapped_bar0 > gap) mapped_bar0 = gap;
        }
        if (mapped_bar0 > gtt_off) {
            d.gtt_va = d.mmio + gtt_off;
            d.gtt_max_entries = static_cast<uint32_t>((mapped_bar0 - gtt_off) / 4u);
        }
    }
    size_t total_vram_bytes = kDefaultVramBytes;
    if (d.gtt_enabled && d.gtt_va != 0) {
        const uint32_t max_pages = static_cast<uint32_t>(kDefaultVramBytes / 4096u);
        d.gtt_valid_pages = i965_gtt_count_valid_pages(&d, max_pages);
        if (d.gtt_valid_pages > 0u) {
            const size_t gtt_bytes = static_cast<size_t>(d.gtt_valid_pages) * 4096u;
            if (gtt_bytes < total_vram_bytes && gtt_bytes > kTailReserveBytes) {
                total_vram_bytes = gtt_bytes;
            }
        }
    }

    // Record BIOS-active LVDS / SDVO / HDMI outputs.
    d.lvds_active  = (r32(&d, kRegLvds) & kLvdsPortEn) != 0u;
    d.sdvob_active = (r32(&d, kRegSdvob) & (kSdvoEnable | kSdvoDetected)) != 0u;
    d.sdvoc_active = (r32(&d, kRegSdvoc) & (kSdvoEnable | kSdvoDetected)) != 0u;

    const uint32_t tail_base = static_cast<uint32_t>(total_vram_bytes - kTailReserveBytes);
    const uintptr_t gmadr_va = static_cast<uintptr_t>(pinfo.mmio_va);

    d.base.name        = name;
    d.base.hw_present  = true;
    d.base.hw_2d_accel = true;
    d.base.hw_3d_accel = true;
    d.base.hw_warp1    = true;
    d.base.hw_dual_tex = true;
    d.base.hw_tex16    = true;
    d.base.hw_stencil  = true;
    d.base.hw_cursor   = true;
    d.base.pixels      = reinterpret_cast<volatile uint32_t*>(gmadr_va);
    d.base.vram_bytes  = tail_base;

    d.vb_gtt_off     = tail_base + kVbPoolOffRel;
    d.vb_va          = gmadr_va + d.vb_gtt_off;
    d.state_gtt_off  = tail_base + kStatePoolOffRel;
    d.state_va       = gmadr_va + d.state_gtt_off;
    d.ring_gtt_off   = tail_base + kRingOffRel;
    d.ring_va        = gmadr_va + d.ring_gtt_off;
    d.cursor_gtt_off = tail_base + kCursorOffRel;

    d.base.hw_fill_rect            = i965_hw_fill_rect;
    d.base.hw_blit_2d              = i965_hw_blit_2d;
    d.base.hw_blit_mono1bpp        = i965_hw_blit_mono1bpp;
    d.base.hw_set_mode             = i965_hw_set_mode;
    d.base.hw_set_scanout          = i965_hw_set_scanout;
    d.base.hw_wait_idle            = i965_wait_idle;
    d.base.hw_clear_z16            = i965_hw_clear_z16;
    d.base.hw_clear_z24s8          = i965_hw_clear_z24s8;
    d.base.hw_draw_gouraud_tri     = i965_hw_draw_gouraud_tri;
    d.base.hw_draw_tex_tri         = i965_hw_draw_tex_tri;
    d.base.hw_draw_tex_tris        = i965_hw_draw_tex_tris;
    d.base.hw_draw_dual_tex_tris   = i965_hw_draw_dual_tex_tris;
    d.base.hw_draw_tex_tris_f      = i965_hw_draw_tex_tris_f;
    d.base.hw_draw_dual_tex_tris_f = i965_hw_draw_dual_tex_tris_f;
    d.base.hw_upload_tex           = i965_hw_upload_tex;
    d.base.hw_set_3d_state         = i965_hw_set_3d_state;
    d.base.hw_set_alpha_func       = i965_hw_set_alpha_func;
    d.base.hw_set_fog              = i965_hw_set_fog;
    d.base.hw_set_stencil          = i965_hw_set_stencil;
    d.base.hw_set_z_format         = i965_hw_set_z_format;
    d.base.hw_set_tex_meta         = i965_hw_set_tex_meta;
    d.base.hw_create_shader        = i965_hw_create_shader;
    d.base.hw_bind_shader          = i965_hw_bind_shader;
    d.base.hw_cursor_set           = i965_hw_cursor_set;
    d.base.hw_cursor_move          = i965_hw_cursor_move;

    if (pinfo.irq != 0u && pinfo.irq != 0xFFu) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 143)) == 0) {
            d.irq_claimed = true;
        }
    }

    uint64_t dma_pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, i965_dma_va_base(), kDmaTotalBytes, 0, 142);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&dma_pa);
    if (usr::ring_call(ring, dma_sqe) == 0 && dma_pa != 0 && dma_pa + kDmaTotalBytes <= 0x100000000ULL) {
        d.dma_va = i965_dma_va_base();
        d.dma_pa = static_cast<uint32_t>(dma_pa);
        (void)i965_ring_init(&d);
    }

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
        ? (i965_probe_edid_gpio(&d, kRegGpioB, &edid) || i965_probe_edid_gpio(&d, kRegGpioA, &edid))
        : (i965_probe_edid_gpio(&d, kRegGpioA, &edid) || i965_probe_edid_gpio(&d, kRegGpioB, &edid));
    uint32_t init_w = 1024u, init_h = 768u;
    if (got_edid) {
        edid_pick_supported_mode(edid, &init_w, &init_h);
    }
    if (!i965_hw_set_mode(&d.base, init_w, init_h, 32u)) {
        if ((init_w != 1024u || init_h != 768u) &&
            i965_hw_set_mode(&d.base, 1024u, 768u, 32u)) {
            return &d.base;
        }
        return nullptr;
    }
    return &d.base;
}

} // namespace fb
