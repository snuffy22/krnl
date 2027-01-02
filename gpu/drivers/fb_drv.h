// Framebuffer and GPU driver interface and probe declarations
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/drm.h"
#include "abi/endian.h"
#include "abi/pci.h"
#include "abi/platform.h"
#include "common/ring_client.h"
#include "core/fmt2d.h"
#include "core/pipe.h"
#include "core/vec.h"
#include "drivers/probe_scope.h"

namespace gpu::video { struct Decoder; struct Encoder; struct Conversion; }

namespace fb {

namespace tnl {
struct Batch;
struct DirectSink;
struct ObjectDraw;
}

// Screen depths a driver can set (FbDev::depths), by the depth argument of hw_set_mode: 8 (kRgb332 TrueColor through
// the fixed palette rgb332_palette), 15 (kXrgb1555), 16 (kRgb565), 24 (kRgb888, 3 bytes) and 32 (kXrgb8888)
constexpr uint32_t kDepth8 = 1u << 0, kDepth15 = 1u << 1, kDepth16 = 1u << 2, kDepth24 = 1u << 3, kDepth32 = 1u << 4;
constexpr uint32_t depth_bit(uint32_t depth) {
    return depth == 8 ? kDepth8 : depth == 15 ? kDepth15 : depth == 16 ? kDepth16 : depth == 24 ? kDepth24 : depth == 32 ? kDepth32 : 0;
}
constexpr uint32_t depth_bpp(uint32_t depth) { return depth == 15 ? 16 : depth; }
// DAC entry i of an 8 bpp screen as 0x00RRGGBB: the ramps of X11 TrueColor with masks 0xe0, 0x1c, 0x03
constexpr uint32_t rgb332_palette(uint32_t i) { return gpu::fmt2d_expand_rgb(abi::Fmt2d::kRgb332, i); }
// DAC entry i of a screen at depth as 0x00RRGGBB: rgb332_palette at 8, at 15 and 16 the ramps of DACs that take each
// field at the top bits of its index (the 5 or 6 bits replicated below), at 24 and 32 identity
constexpr uint32_t dac_ramp(uint32_t depth, uint32_t i) {
    auto rep = [](uint32_t v, uint32_t bits) { return (v >> (8u - bits)) << (8u - bits) | (v >> (8u - bits)) >> (2u * bits - 8u); };
    if (depth == 8) return rgb332_palette(i);
    if (depth == 15) return rep(i, 5) * 0x010101u;
    if (depth == 16) return rep(i, 5) << 16 | rep(i, 6) << 8 | rep(i, 5);
    return i * 0x010101u;
}

// Rectangle origin in a linear surface at byte offset off from FbDev::pixels; pitch in bytes.
struct Area {
    uint64_t off = 0;
    uint32_t pitch = 0, x = 0, y = 0;
};

// Requests of one engine, numbered in a sequence of its own that wraps
struct GpuWork {
    uint32_t count = 0; // changes with all work that is added
    uint32_t next = 0;  // the earliest request that takes more work
    uint32_t last = 0;  // the request that completes everything added so far
    uint32_t done = 0;  // the newest one known to be complete
};

// A reset of an engine: requests hung to last are lost, hung is the one that did not complete
struct GpuReset {
    bool ok = true;     // the engine works again
    bool named = false; // the driver can tell what follows
    uint32_t engine = 0, hung = 0, last = 0;
};

// A plain colour BO, single-sampled. gpu-srv sets the first part, FbDev::color_layout the second.
struct ColorSurf {
    uint64_t vram_off = 0; // once allocated
    gpu::pipe::PipeFmt fmt = gpu::pipe::PipeFmt::kNone;
    uint32_t width = 0, height = 0;
    uint32_t use = 0; // usage hints of the client, 0: unknown

    uint32_t tiling = 0;   // 0: linear rows, else a number that only the driver understands
    uint32_t pitch = 0;    // bytes of a row of pixels, over all tiles
    uint32_t align = 4096; // of vram_off, any power of two
    uint64_t bytes = 0;    // with private data of the driver behind the pixels: never pitch * height
    bool shows = false;    // the display can show it: color_show
};

// A BO that gpu-srv would put into VRAM, for FbDev::hw_bo_place
// kLinear: buffers and 2D surfaces; kTexLayout: a texture in the driver's layout (pipe_tex_size), described by tex
enum class BoKind : uint8_t { kColor, kDepth, kTexture, kLinear, kTexLayout };
constexpr uint32_t kBoPlaceAll = 0xfu; // FbDev::bo_place_kinds of a driver that places everything; kTexLayout is opt-in
struct BoPlace {
    BoKind kind = BoKind::kLinear;
    const gpu::pipe::Texture* tex = nullptr; // kTexLayout
    uint32_t width = 0, height = 0;
    uint32_t pitch = 0;   // bytes of a row, 0 if it has none
    uint64_t bytes = 0;   // multiple of 4 KiB
    uint32_t use = 0;     // abi::kTexUse* hints, 0: unknown
    uint32_t align = 4096;
    bool scanout = false; // may be shown
    const ColorSurf* color = nullptr; // kColor: the layout color_layout chose, if any
};

enum class ColorOpKind : uint8_t { kFill, kCopy, kMono };

// A 2D operation on raw pixels inside dst and src, of which one may be linear
struct ColorOp {
    ColorOpKind kind = ColorOpKind::kFill;
    uint32_t bytes = 4; // of a pixel, the same in dst and src
    const ColorSurf* dst = nullptr;
    const ColorSurf* src = nullptr; // kCopy
    uint32_t x = 0, y = 0, w = 0, h = 0, sx = 0, sy = 0;
    uint32_t pixel = 0, back = 0; // kFill, kMono: the pixel; kMono: that of clear bits
    const uint8_t* bits = nullptr; // kMono: rows of w / 8 bytes (w is a multiple of 8), leftmost pixel in bit 7
    size_t bits_len = 0;
};

// Linear rows of a rectangle for the CPU, at its first pixel
struct CpuRows {
    uint8_t* at = nullptr;
    uint32_t pitch = 0;
};

enum class QueryState : uint8_t { kPending, kReady, kLost };

// State of one CRTC/output for multi-CRTC drivers (FbDev::hw_crtc_*).
struct CrtcState {
    uint32_t id = 0;
    uint32_t flags = 0; // abi::kCrtcFlag*
    uint32_t width = 0, height = 0, pitch = 0, bpp = 32, refresh_hz = 0;
    uint32_t preferred_w = 0, preferred_h = 0;
    uint32_t scanout_off = 0;
    abi::ConnectorKind connector = abi::ConnectorKind::kUnknown;
    char name[12]{};
};

struct FbDev {
    const char* name = nullptr;
    bool hw_present = false;
    // Set by the driver when it gives its ring or channel up (after gpu_reset with ok false), cleared once it has a new
    // one. Meanwhile gpu-srv asks it for no GPU work and no wait; the pipe hooks stay, as a driver has them from its start.
    bool hw_lost = false;
    bool hw_2d_accel = false;
    bool hw_3d_accel = false;
    bool hw_stencil = false;
    bool hw_depth24 = false; // hardware depth buffers are Z24S8 only (kDrmCapDepth24)
    uint32_t scanout_align = 4096u; // VRAM offset alignment hw_set_scanout needs (power of two, at least 4096)
    uint32_t tex_pitch_align = 0u; // required VRAM texture level-0 row pitch alignment in bytes (0 = tight)
    uint32_t target_row_align = 1; // allocation height in rows for linear colour targets, power of two
    bool hw_cursor = false;
    bool hw_venus = false;
    bool (*venus_info)(FbDev* self, abi::VenusInfo& out) = nullptr;
    bool (*venus_exec)(FbDev* self, const uint8_t* cmd, uint32_t cmd_bytes,
                       uint8_t* reply, uint32_t reply_cap, uint32_t* out_reply_bytes) = nullptr;
    const char* hw_info = nullptr; // Driver bring-up status reported via /dev/fb0/ctl
    // Optional: appends " key=value" pairs of the current state (clocks, limits) to that line.
    void (*hw_status)(FbDev* self, gpu::Vec<char>& out) = nullptr;
    // Optional: "set <key> <value>" written to /dev/fb0/ctl; false for a key the driver does not have.
    bool (*hw_set)(FbDev* self, const char* key, size_t len, uint32_t value) = nullptr;
    // Optional: no request came for a while, the driver may save power. False while the GPU still works: called again later.
    bool (*hw_rest)(FbDev* self) = nullptr;
    // Optional system S3 suspend/resume hooks (if null, gpu-srv idles, stops audio, and re-runs set_mode on resume).
    bool (*hw_suspend)(FbDev* self) = nullptr;
    bool (*hw_resume)(FbDev* self) = nullptr;
    bool (*hw_resume_check)(FbDev* self) = nullptr;
    // One-shot power deadline, independent of unrelated client traffic.
    // Set to zero to cancel. The server clears it before calling the driver.
    uint64_t power_deadline_us = 0;
    void (*hw_power_timeout)(FbDev* self) = nullptr;
    // Optional: a line the driver claimed whose interrupt also ends gpu-srv's wait for requests; hw_irq then services
    // the device (hw_rest stays as the fallback poll)
    uint32_t wake_irq = 0;
    void (*hw_irq)(FbDev* self) = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitch = 0; // bytes per scanline
    uint32_t bpp = 32;  // bits per pixel of the screen, with fmt set by set_depth
    abi::Fmt2d fmt = abi::Fmt2d::kXrgb8888;
    uint32_t depths = kDepth32; // depths hw_set_mode takes (kDepth*)
    bool set_depth(uint32_t depth) { // keeps a format of set_format at its depth
        if (!depth_bit(depth)) return false;
        fmt = gpu::fmt_depth(fmt) == depth ? fmt : gpu::depth_fmt(depth), bpp = depth_bpp(depth);
        return true;
    }
    bool set_format(abi::Fmt2d f) { // a screen format of another channel order: kXbgr8888
        if (!gpu::fmt_depth(f)) return false;
        fmt = f, bpp = gpu::fmt2d(f).bpp;
        return true;
    }
    uint32_t depth() const { return gpu::fmt_depth(fmt); }
    volatile uint32_t* pixels = nullptr;
    size_t fb_bytes = 0;   // active scanout size
    uint64_t fb_dma = 0;   // platform GPU address of the boot scanout, if available
    uint64_t vram_bus = 0; // bus address of pixels[0] for peer bus masters (0 = unknown)
    uint64_t scanout_dma = 0; // nonzero reserves offscreen VRAM for full frames, beginning at offset fb_bytes
    uint32_t scanout_count = 0;
    uint64_t scanout_extra[2]{}; // independently backed slots after the fixed frames
    bool (*hw_scanout_frame)(FbDev*, unsigned slot, bool acquire) = nullptr;
    uint64_t scanout_address(uint64_t offset) const {
        if (!scanout_span || offset % scanout_span) return 0;
        const uint64_t slot = offset / scanout_span;
        if (slot < scanout_count) return scanout_dma + offset;
        return slot - scanout_count < 2 ? scanout_extra[slot - scanout_count] : 0;
    }
    size_t scanout_span = 0; // bytes between those frames, including padding for tiled renderers
    size_t vram_bytes = 0; // total mapped VRAM aperture (for multi-BO / double-buffering / 3D)
    size_t vram_low_end = 0; // optional first-fit BO range [fb_bytes, low_end) below a reserved gap
    size_t vram_heap_start = 0; // first usable BO offset beyond any driver reservation

    // Optional hardware 2D acceleration & KMS hooks (nullptr = software fallback in gpu-srv). The first three take
    // surfaces of the screen's pixel size (mono: of its format), pitch_px in such pixels, and colours as pixel values of
    // the screen's format (0x00RRGGBB at 32 bpp).
    bool (*hw_fill_rect)(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) = nullptr;
    bool (*hw_blit_2d)(FbDev* self, uint32_t dst_vram_off, uint32_t src_vram_off, uint32_t pitch_px,
                       uint32_t dx, uint32_t dy, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) = nullptr;
    bool (*hw_blit_mono1bpp)(FbDev* self, uint32_t dst_vram_off, uint32_t pitch_px,
                             uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                             uint32_t fg_rgb, uint32_t bg_rgb,
                             const uint8_t* bits, size_t bits_len) = nullptr;
    // Optional raw fills and copies of 1, 2 or 4 byte pixels with independent pitches; false leaves the area alone.
    // Copies handle overlap like memmove or refuse it.
    bool (*hw_fill_area)(FbDev* self, const Area& dst, uint32_t w, uint32_t h, uint32_t bytes, uint32_t pixel) = nullptr;
    bool (*hw_copy_area)(FbDev* self, const Area& dst, const Area& src, uint32_t w, uint32_t h, uint32_t bytes) = nullptr;
    // Mode at one of the depths (8, 15, 16, 24, 32) it lists in depths; sets width, height, pitch and set_depth(depth).
    bool (*hw_set_mode)(FbDev* self, uint32_t width, uint32_t height, uint32_t depth) = nullptr;
    // Optional hotplug poll between requests. Refresh connector metadata only;
    // mode changes still go through the normal scanout allocation checks.
    void (*hw_poll_display)(FbDev* self, uint64_t now_us) = nullptr;
    uint32_t display_poll_us = 50000; // between those polls
    // Optional driver-owned EDID bytes (128 * N), valid until the next poll.
    const uint8_t* edid_data = nullptr;
    size_t         edid_len  = 0;
    // Optional, both: sound through the HDMI transmitter, sent to it by a driver of snd-srv (abi/hdmi_audio.h)
    uint32_t (*hw_audio_rates)(FbDev* self) = nullptr;            // HdmiAudioSink::rates
    bool (*hw_audio_stream)(FbDev* self, uint32_t rate) = nullptr; // 0: off
    // Optional driver-specific mode list (appends to `out`; nullptr = gpu-srv synthesizes from EDID/VESA).
    void (*hw_get_modes)(FbDev* self, gpu::Vec<abi::DrmModeInfo>& out) = nullptr;
    bool (*hw_set_scanout)(FbDev* self, uint32_t vram_off, bool vsync) = nullptr;
    // Optional multi-CRTC hooks (nullptr = single-CRTC device using width/height/hw_set_mode/hw_set_scanout).
    uint32_t (*hw_crtc_count)(FbDev* self) = nullptr;
    bool (*hw_crtc_info)(FbDev* self, uint32_t crtc, CrtcState& out) = nullptr;
    void (*hw_crtc_get_modes)(FbDev* self, uint32_t crtc, gpu::Vec<abi::DrmModeInfo>& out) = nullptr;
    bool (*hw_crtc_get_edid)(FbDev* self, uint32_t crtc, const uint8_t*& data, size_t& len) = nullptr;
    // width == 0 && height == 0 disables the CRTC; pitch == 0 picks the driver's default stride for width.
    bool (*hw_crtc_set_mode)(FbDev* self, uint32_t crtc, uint32_t width, uint32_t height,
                             uint32_t depth, uint32_t pitch, uint32_t vram_off) = nullptr;
    bool (*hw_crtc_set_scanout)(FbDev* self, uint32_t crtc, uint32_t vram_off, uint32_t pitch, bool vsync) = nullptr;
    bool (*hw_crtc_detect)(FbDev* self, uint32_t crtc) = nullptr;
    // The last client left: its last DRM file closed (also at the client's exit) after its objects were released, or the
    // last process that wrote /dev/fbN/data closed it, with no other client left. An add-on display gives the monitor
    // back; waits for the GPU no longer than hw_set_scanout.
    void (*hw_last_client)(FbDev* self) = nullptr;
    // A client's first CPU access to card memory, which no other hook sees: a write of /dev/fbN/data (once per process)
    // or a present of a buffer in system memory, such as a dumb BO (once per DRM file). An add-on display takes the
    // monitor as at a GPU op; hw_last_client gives it back.
    void (*hw_cpu_client)(FbDev* self) = nullptr;
    // A display-side fence. Queue a completed frame, poll the latch, then
    // retire it with hw_set_scanout on the same offset before reusing either BO.
    bool (*hw_queue_scanout)(FbDev* self, uint32_t vram_off) = nullptr;
    uint32_t scanout_y_align = 0; // optional direct Y-tiled scanout of display-sized colour shadows
    bool scanout_mailbox = false; // dynamically allocated scanout buffers can also retain a replacement
    bool (*hw_scanout_pending)(FbDev* self) = nullptr;
    // Immediately latch a buffer after its nonzero hw_fence token passes.
    // Subsequent rendering may be in flight, but must leave this buffer alone.
    bool (*hw_flip_fenced)(FbDev* self, uint32_t vram_off, uint64_t token) = nullptr;
    void (*hw_flush)(FbDev* self) = nullptr;
    void (*hw_wait_idle)(FbDev* self) = nullptr;
    // Optional: the process ends and others get its memory: returns once the device writes to none of it.
    void (*hw_stop)(FbDev* self) = nullptr;
    // The BO range [vram_off, vram_off + bytes) is freed after hw_wait_idle: driver copies of it must not outlive it.
    void (*hw_vram_free)(FbDev* self, uint64_t vram_off, uint64_t bytes) = nullptr;
    // Optional, replaces hw_wait_idle and hw_vram_free when a BO goes: returns once queued GPU work no longer
    // accesses [vram_off, vram_off + bytes), with driver copies of it dropped and other surfaces left as they are.
    void (*hw_vram_retire)(FbDev* self, uint64_t vram_off, uint64_t bytes) = nullptr;
    // Optional pair: a token (0: none now) that passes once the GPU finished the work queued so far, and its test.
    // With them a freed BO range returns to the heap (after hw_vram_free) once its token passed, without waiting, and
    // shaders are destroyed then. Tokens pass in the order in which they were taken.
    uint64_t (*hw_fence)(FbDev* self) = nullptr;
    bool (*hw_fence_passed)(FbDev* self, uint64_t token) = nullptr;
    // Optional: the requests of engine n (GpuReset::engine), false past the last engine. Only reads the driver's counters.
    bool (*hw_work)(FbDev* self, uint32_t n, GpuWork& w) = nullptr;
    // Set by gpu-srv: the driver calls it after every reset. It calls nothing of the driver but hw_work.
    void (*gpu_reset)(FbDev* self, const GpuReset& r) = nullptr;
    // Set by gpu-srv: offscreen video memory for the driver itself, at an offset like vram_off.
    bool (*vram_take)(FbDev* self, uint64_t bytes, uint64_t align, uint64_t& off) = nullptr;
    void (*vram_give)(FbDev* self, uint64_t off, uint64_t bytes) = nullptr;
    // Video memory is full: returns some of what vram_take handed out, false when nothing can go.
    bool (*hw_vram_reclaim)(FbDev* self) = nullptr;
    // Optional pair: the driver places BOs in VRAM itself, for hardware that renders only to fixed places. Asked before
    // gpu-srv allocates a BO from its VRAM heap. True: the BO is at off, gpu-srv never gives the range to its heap and
    // calls hw_bo_unplace once the GPU is done with it. False: not in VRAM, the BO gets system memory as when VRAM is full.
    // kTexLayout: off is a key, unique among the placed textures, a multiple of BoPlace::align up to 0xfffff000; gpu-srv
    // never addresses [off, off + bytes) and refuses such BOs everywhere but the hooks that take the texture (draws,
    // targets, pipe_tex_write/read/copy, pipe_blit). The texture comes back cleared: reads give zeros until written.
    bool (*hw_bo_place)(FbDev* self, const BoPlace& bo, uint64_t& off) = nullptr;
    void (*hw_bo_unplace)(FbDev* self, uint64_t off, uint64_t bytes) = nullptr;
    uint32_t bo_place_kinds = kBoPlaceAll; // 1 << BoKind that hw_bo_place is asked for; the others come from gpu-srv's heap
    // GPU-only VRAM, in offsets from pixels. No CPU mapping exists for this range. With high_write and high_read it holds
    // sampled textures: those of pipe_draw drivers, and the driver-layout textures of draw_tris drivers.
    uint64_t (*high_take)(FbDev*, uint64_t bytes) = nullptr;
    void (*high_give)(FbDev*, uint64_t off, uint64_t bytes) = nullptr;
    uint64_t high_start = 0, high_end = 0;
    // Null source clears the range before first use.
    bool (*high_write)(FbDev*, uint64_t off, const void* src, uint32_t bytes) = nullptr;
    bool (*high_read)(FbDev*, uint64_t off, void* dst, uint32_t bytes) = nullptr;
    // Depth/stencil surfaces from that heap too, after hw_bo_place: the depth buffer of the MX is local buffer memory.
    bool zs_high = false;
    // Optional pair: zeroed system memory for BOs that video memory has no room for. The GPU reaches it at off, an offset
    // like vram_off past the end of video memory; cpu is the mapping for the CPU. Given back once no GPU work uses it.
    bool (*hw_sys_take)(FbDev* self, uint64_t bytes, uint64_t& off, uint8_t*& cpu) = nullptr;
    void (*hw_sys_give)(FbDev* self, uint64_t off) = nullptr;
    uint64_t sys_limit = 0; // set by gpu-srv: most bytes that hw_sys_take and shared buffers may hold together
    uint64_t sys_used = 0;  // held of them: a driver with hw_sys_map counts those of hw_sys_take, gpu-srv the shared buffers
    // Optional pair, only with hw_fence: the GPU reaches the pages of a shared buffer at off, an offset like that of hw_sys_take.
    // bus: `count` addresses of pages of `page` bytes; cpu: their mapping. No flush is needed. False: it has mapped nothing.
    bool (*hw_sys_map)(FbDev* self, const uint64_t* bus, uint32_t count, uint32_t page, uint8_t* cpu, uint64_t& off) = nullptr;
    // The token of their last work has passed. When it returns, the GPU cannot reach the pages any more.
    void (*hw_sys_unmap)(FbDev* self, uint64_t off) = nullptr;
    // CPU mappings for software fallback with a mix of VRAM and shared buffers.
    uint8_t* (*hw_sys_cpu)(const FbDev*, uint64_t off, uint64_t bytes) = nullptr;
    uint64_t sys_max_addr = 0; // set by the driver: highest end address of a page for hw_sys_map, 0 = any
    uint64_t sys_reach = 0;    // set by the driver: most bytes for sys_limit, what the GPU can address of them, 0 = any
    bool pipe_tex_vram = false; // textures and targets in memory of the server cannot be drawn with: creating one fails instead
    // Host-addressed raster driver: textures need hw_sys_take GPU mappings (may become attachments later). draw_tris driver:
    // sampled-only textures get hw_sys_take memory before video memory (render-only cards build theirs from the CPU copy)
    bool pipe_tex_sys = false;
    // Brings rectangle (x, y, w, h) of the surface at vram_off up to date for a CPU read; GPU copies stay valid.
    bool (*hw_sync_read)(FbDev* self, uint64_t vram_off, uint32_t x, uint32_t y, uint32_t w, uint32_t h) = nullptr;
    // Copies rectangle (x, y, w, h) of 32-bit texels to dst, tightly packed and in video memory byte order, after all
    // GPU work on it. The image starts level_off bytes into the surface at vram_off, its rows are pitch bytes apart.
    // False: the caller reads through the CPU mapping.
    bool (*hw_read_rect)(FbDev* self, uint64_t vram_off, uint32_t level_off, uint32_t pitch, uint32_t x, uint32_t y,
                         uint32_t w, uint32_t h, uint32_t* dst) = nullptr;
    // Refresh the CPU view of a host-only primary/back surface before a pixel read or SW draw.
    bool (*hw_sync_front)(FbDev* self, uint32_t vram_off, uint32_t x, uint32_t y, uint32_t w, uint32_t h) = nullptr;
    // Programmable pipeline (gpu::pipe; nullptr = gpu-srv software fallback). Memory offsets are
    // relative to `pixels` like all other hooks; gpu-srv has validated every range in the state.
    // Hardware capabilities; size/level are filled by gpu-srv. pipe_shader_create returns nullptr for a
    // module beyond them, which gpu-srv then runs in software when the driver uses linear layouts.
    void (*pipe_caps)(FbDev* self, abi::PipeCaps& caps) = nullptr;
    // abi::kFmtCap* of one format (DrmOp::kFormatCaps); nullptr: formats keep the capabilities GL implies
    uint32_t (*pipe_fmt_caps)(FbDev* self, abi::PipeFmt fmt) = nullptr;
    gpu::pipe::Shader* (*pipe_shader_create)(FbDev* self, const gpu::shader::Module& ir) = nullptr;
    // Queued GPU work no longer uses the shader (hw_fence or hw_wait_idle)
    void (*pipe_shader_destroy)(FbDev* self, gpu::pipe::Shader* sh) = nullptr;
    bool (*pipe_draw)(FbDev* self, gpu::pipe::State& st, const gpu::pipe::Draw& draw) = nullptr;
    // Optional hardware rasterization with host buffers and shared vertex
    // processing. Decline only before submission, with no visible writes.
    enum class RasterResult { kDeclined, kSubmitted, kFailed, kEmpty }; // kEmpty: all primitives culled before upload
    RasterResult (*pipe_raster)(FbDev*, const gpu::pipe::State&, const gpu::pipe::Draw&) = nullptr;
    // On decline a rasterizer may request a retry on this many leading
    // vertices or indices of an independent triangle list. The caller
    // consumes a prefix only after a successful retry.
    uint32_t pipe_raster_prefix = 0;
    // At a successful slice boundary a tiler may retain work for private
    // attachments if it copied all inputs. Resolve it before overlapping BO
    // accesses, release, software drawing or presentation.
    bool (*pipe_raster_flush)(FbDev*, bool slice_end) = nullptr;
    // A retained linear back buffer may still be on the GPU at present.
    // Copy this rectangle to the same coordinates on the fixed scanout.
    // For a partial copy with no outstanding flip, allow the rasterizer
    // to include display writeback in its final render pass.
    bool pipe_present_writeback = false;
    RasterResult (*pipe_raster_present)(FbDev*, uintptr_t start, uint32_t pitch, const gpu::pipe::Rect&) = nullptr;
    // Optional asynchronous presentation for unsynchronized partial copies.
    // The driver owns all inputs and sets pipe_finish_present while busy.
    decltype(pipe_raster_present) pipe_post_present = nullptr;
    bool (*pipe_finish_present)(FbDev*) = nullptr;
    // On idle, retire a posted frame without dismantling the scanout
    // buffers. Return true to keep them briefly for the next frame.
    bool (*pipe_idle_present)(FbDev*) = nullptr;
    // A host raster driver may retain native tiles between draws.
    // Resolve overlaps before any other access to the linear host range.
    bool (*pipe_resolve_host)(FbDev*, uintptr_t start, uint64_t bytes) = nullptr;
    void (*pipe_discard_host)(FbDev*, uintptr_t start, uint64_t bytes) = nullptr;
    RasterResult (*pipe_raster_clear)(FbDev*, const gpu::pipe::State&, const gpu::pipe::Clear&) = nullptr;
    // Compute (abi::kPipeFeatCompute in pipe_caps): st.cs with the stage 2 constants and textures, sbuf and img.
    // Compute-only drivers can opt into CPU addresses in Mem (as in the software pipe).
    // A graphics driver that loses pipe_draw must never receive those addresses as VRAM offsets.
    bool pipe_compute_host = false;
    // Reject unsupported bindings before submission. A failed dispatch itself must never be replayed.
    bool (*pipe_dispatch_supported)(FbDev* self, const gpu::pipe::State& st, const gpu::pipe::Dispatch& d) = nullptr;
    bool (*pipe_dispatch)(FbDev* self, gpu::pipe::State& st, const gpu::pipe::Dispatch& d) = nullptr;
    // Optional: false when the driver cannot execute this resolved draw; gpu-srv then runs it in software
    // (same conditions as the per-shader fallback). A pipe_draw it accepted right before comes with Draw::supported.
    bool (*pipe_draw_supported)(FbDev* self, const gpu::pipe::State& st, const gpu::pipe::Draw& draw) = nullptr;
    bool (*pipe_clear)(FbDev* self, gpu::pipe::State& st, const gpu::pipe::Clear& clear) = nullptr;
    // Writes and copies ordered with previously submitted GPU work.
    bool (*pipe_write)(FbDev* self, uint64_t dst, const void* data, uint32_t bytes) = nullptr;
    // Optional: rows of packed bytes whose destinations are pitch bytes apart (nullptr: one pipe_write per row).
    bool (*pipe_write_rows)(FbDev* self, uint64_t dst, uint64_t pitch, const void* data, uint32_t row, uint32_t rows) = nullptr;
    bool (*pipe_copy)(FbDev* self, uint64_t dst, uint64_t src, uint64_t bytes) = nullptr;
    // Optional: rows between ranges that do not overlap, each with a pitch of its own (nullptr or false: the CPU copies).
    bool (*pipe_copy_rows)(FbDev* self, uint64_t dst, uint64_t dst_pitch, uint64_t src, uint64_t src_pitch, uint32_t row,
                           uint32_t rows) = nullptr;
    // Optional: zeroes a new BO range [vram_off, vram_off + bytes) with the GPU, ordered before later GPU work and
    // pipe writes like them (gpu-srv CPU access waits with hw_wait_idle); false leaves it to the CPU.
    bool (*hw_vram_clear)(FbDev* self, uint64_t vram_off, uint64_t bytes) = nullptr;
    // Scaled, format-converting color blit; rects are validated against the surfaces. A mirrored axis reads
    // the source rect from its far edge; drivers return false for what they cannot do. Blits within one depth
    // format copy texels, stencil included.
    bool (*pipe_blit)(FbDev* self, const gpu::pipe::Surface& dst, const gpu::pipe::Rect& dr,
                      const gpu::pipe::Surface& src, const gpu::pipe::Rect& sr, abi::PipeFilter filter,
                      bool mirror_x, bool mirror_y) = nullptr;
    // Optional: the whole blit, also of multisampled surfaces (abi kPipeBlitRegion) and single depth/stencil aspects.
    // False for what the driver cannot do: gpu-srv then tries pipe_blit and software.
    bool (*pipe_blit_region)(FbDev* self, const gpu::pipe::Surface& dst, const gpu::pipe::Surface& src,
                             const gpu::pipe::Blit& b) = nullptr;
    // 2D commands of gpu-srv on the pipe hooks. Row pitch multiple for linear colour targets, 0 = 2D runs without the pipe.
    uint32_t pipe_2d_pitch = 0;
    bool pipe_tex_linear = false; // samples textures with Texture::pitch at that multiple (else gpu-srv copies sources)
    // Optional one-way conversion for software fallback. Preserve all layers
    // and samples in tightly packed linear planes, or leave the BO unchanged.
    bool (*pipe_ms_linearize)(FbDev*, const gpu::pipe::Texture&) = nullptr;
    bool pipe_ms_linear = false; // gpu-srv may allocate linear multisample planes for software fallback
    // Linear pipe textures gpu-srv allocates (not Vulkan linear images): rows of every level padded to a multiple of
    // this, as Texture::row_align; 0 = tight. A multiple of every texel size (16). The driver then takes its layout
    // from linear_pitch/linear_level_bytes; amd-gcn (gcn_pipe.cc) and nv-tesla (compute.cc, pipe.cc) still use the
    // tight level_bytes, right only at 0.
    uint32_t pipe_tex_row_align = 0;
    bool pipe_batch_clear = false; // native clears order their own work against pending raster draws
    bool pipe_native_only = false; // reject unsupported operations instead of running them in software
    bool pipe_cpu_upload = false; // CPU writes to VRAM without queued users reach the next draw, no pipe_write needed
    bool pipe_buf_sys = false;    // driver reads kGemFlagBuffer on the CPU; keep buffers in cached system memory
    bool pipe_2d_host = false;    // the GPU renders only front and back buffer, other surfaces are current for the CPU only
    // Optional: the CPU changed this range of an offscreen surface the driver may hold a copy of.
    void (*pipe_cpu_wrote)(FbDev* self, uint64_t off, uint64_t bytes) = nullptr;
    // Queries (abi::PipeQueryType): the result sums the intervals between begin and end since creation, to which
    // only draws with State::count_samples contribute. gpu-srv keeps at most one interval of a kind open on the device.
    // stream: vertex stream of a primitive query, below PipeCaps::max_vertex_streams
    gpu::pipe::Query* (*pipe_query_create)(FbDev* self, abi::PipeQueryType type, uint32_t stream) = nullptr;
    void (*pipe_query_destroy)(FbDev* self, gpu::pipe::Query* q) = nullptr;
    bool (*pipe_query_begin)(FbDev* self, gpu::pipe::Query* q) = nullptr;
    bool (*pipe_query_end)(FbDev* self, gpu::pipe::Query* q) = nullptr;
    // With wait never kPending; kLost: a reset took work between creation and end. Both leave value alone.
    QueryState (*pipe_query_result)(FbDev* self, gpu::pipe::Query* q, bool wait, uint64_t& value) = nullptr;
    // Optional: current time of the clock kTimestamp queries use, in nanoseconds. Without it gpu-srv takes the CPU's.
    uint64_t (*pipe_timestamp)(FbDev* self) = nullptr;
    // Driver texture layout, chosen per texture: 0 (or nullptr) keeps the gpu::pipe linear layout written by gpu-srv.
    uint64_t (*pipe_tex_size)(FbDev* self, const gpu::pipe::Texture& tex) = nullptr;
    // Optional: alignment of such a texture in GPU memory, a power of two; 0 (or nullptr): 4 KiB
    uint64_t (*pipe_tex_align)(FbDev* self, const gpu::pipe::Texture& tex) = nullptr;
    bool (*pipe_tex_write)(FbDev* self, const gpu::pipe::Texture& tex, uint32_t level, uint32_t layer,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void* data) = nullptr;
    // Optional zero-copy SHM DMA upload: returns false to fall back to pipe_tex_write().
    bool (*pipe_tex_write_shm)(FbDev* self, const gpu::pipe::Texture& tex, uint32_t level, uint32_t layer,
                               uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t shm_id, uint64_t shm_off) = nullptr;
    // Reads the region back as packed rows (the pipe_tex_write data layout), ordered after submitted GPU work.
    bool (*pipe_tex_read)(FbDev* self, const gpu::pipe::Texture& tex, uint32_t level, uint32_t layer,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h, void* data) = nullptr;
    // Optional, for textures in the driver's layout: copy by the GPU, in order with its other work, between region r of an
    // image and rows of packed texels in VRAM at vram_off, pitch bytes apart. aspect: 0 or abi::kPipeCopyDepth / Stencil.
    // False leaves both alone: gpu-srv goes through pipe_tex_read and pipe_tex_write.
    bool (*pipe_tex_copy)(FbDev* self, const gpu::pipe::Texture& tex, uint32_t level, uint32_t layer, const gpu::pipe::Rect& r,
                          uint32_t aspect, uint64_t vram_off, uint32_t pitch, bool to_mem) = nullptr;
    // Driver depth/stencil layout of single-level 2D depth BOs (pitch: their linear row bytes): bytes, 0 (or nullptr)
    // keeps linear rows. Such surfaces and textures carry driver_zs; only the driver (pipe_tex_write/read) touches them.
    uint64_t (*pipe_zs_size)(FbDev* self, abi::PipeFmt fmt, uint32_t width, uint32_t height, uint32_t pitch) = nullptr;
    // Optional: alignment of such a depth BO in GPU memory, a power of two; 0 (or nullptr): 4 KiB
    uint64_t (*pipe_zs_align)(FbDev* self, abi::PipeFmt fmt, uint32_t width, uint32_t height, uint32_t pitch) = nullptr;
    bool linear_tex = false;   // the driver takes single-sampled textures in linear rows, too (`set tile_tex 0`)
    bool tile_scanout = false; // whether BOs for the display get the layout of color_layout() before `set tile_scanout`
    // Optional, all four or none: driver layout of plain colour BOs, see docs/gpu-3d-interface.md. Chosen once from the usage
    // hints, when the BO is made; false keeps linear rows. hw_set_scanout always shows linear rows of the screen's pitch.
    // After zeroing an aperture BO, initialize any driver-private compression metadata.
    void (*init_metadata)(FbDev*, uint64_t off, uint64_t bytes, uint32_t w, uint32_t h,
                          abi::PipeFmt depth, const ColorSurf&) = nullptr;
    bool (*color_layout)(FbDev* self, ColorSurf& s) = nullptr;
    // Arm a tiled flip. Poll hw_scanout_pending, then retire with color_show on the same surface.
    bool (*color_queue)(FbDev* self, const ColorSurf& s) = nullptr;
    bool (*color_show)(FbDev* self, const ColorSurf& s, bool vsync) = nullptr;
    // The CPU's view of r, once queued work on s is done. Without keep the CPU writes all of r, its old pixels are not
    // needed. One view at a time; false: no view now, gpu-srv copies through a linear BO.
    bool (*color_cpu_begin)(FbDev* self, const ColorSurf& s, const gpu::pipe::Rect& r, bool keep, CpuRows& out) = nullptr;
    void (*color_cpu_end)(FbDev* self, const ColorSurf& s, const gpu::pipe::Rect& r, bool written) = nullptr;
    // Optional: tiles of view_tile_w bytes by view_tile_h rows, at multiples of their size, in which color_cpu_begin gives
    // an in-place view of any rectangle (e.g. no detiling aperture); 0 for any rectangle. gpu-srv cuts the CPU's accesses
    // to tiled colour at those edges (SwLayouts in pipe_srv.cc) when a tile holds a whole, even number of pixels of the
    // format; other targets it cannot reach in place are staged once for all pieces. A piece refused after the first
    // leaves the pieces before it written and the access fails, as a hardware draw lost midway.
    uint32_t view_tile_w = 0, view_tile_h = 0;
    // Optional: pixels of r to rows of the CPU that are `pitch` apart, for large reads. False: through a view.
    bool (*color_read)(FbDev* self, const ColorSurf& s, const gpu::pipe::Rect& r, uint8_t* out, uint32_t pitch) = nullptr;
    // Optional: the 2D engine, if dst or src is tiled; queued in order with other work. Copies handle overlap like memmove
    // or refuse it. False leaves dst alone: not this operation on these surfaces, the pipe takes it.
    bool (*color_2d)(FbDev* self, const ColorOp& op) = nullptr;
    // Draws honour Texture::first_layer/layers, view targets and Sampler::unnormalized; otherwise gpu-srv treats
    // textures using them as unsupported by the driver.
    bool pipe_tex_views = false;
    // Fixed-function hardware (abi::PipeLevel::kFixed) instead of pipe_draw: draws triangles the T&L layer made of a draw
    // (drivers/common/tnl.h) with State::ff and the state after the vertex stage. Textures are always in the driver's
    // layout (pipe_tex_size 0: it cannot sample such a texture), vertex, index and constant buffers are not in VRAM.
    // What the hardware lacks: with fixed_exact false gpu-srv draws the triangles of that draw with the software pipe
    // (docs/gpu-3d-interface.md), when it can address the targets and textures; else draw_tris draws it in its closest
    // mode and reports that to mode_missing.
    // Fixed-function devices with hardware vertex processing consume the original draw.
    bool (*draw_fixed)(FbDev*, const gpu::pipe::State&, const gpu::pipe::Draw&) = nullptr;
    bool (*fixed_fragment_ok)(const gpu::shader::Module&, const float (*)[4], uint32_t) = nullptr;
    // Optional object-space transform and lighting. False declines before submission.
    bool (*draw_object)(FbDev*, const gpu::pipe::State&, const tnl::ObjectDraw&) = nullptr;
    bool (*draw_tris)(FbDev* self, const gpu::pipe::State& st, const tnl::Batch& batch) = nullptr;
    // Optional, with draw_tris: false when draw_tris would draw st in a closest mode (a mode_missing note), with the mode
    // as pipe_reason. Asked before a draw once the render state changed (State::gen_render).
    bool (*fixed_exact)(FbDev* self, const gpu::pipe::State& st) = nullptr;
    // Optional: false when draw_tris would draw this batch of st in a closest mode for its vertices (e.g. projective
    // coordinates on two units), with the mode as pipe_reason. Asked for each batch of the states whose fixed_exact was
    // true and set fixed_batch_check.
    bool (*fixed_batch_exact)(FbDev* self, const gpu::pipe::State& st, const tnl::Batch& batch) = nullptr;
    mutable bool fixed_batch_check = false;
    // Optional, for those software draws and those of sw_layouts: level `level` of a texture or colour target in the
    // driver's layout as the CPU reads it in place, offsets from pixels. False: the CPU cannot (no CPU mapping); the draw
    // stays with draw_tris. A view of driver_zs depth without TexelView::codec has the words of the pipe's format.
    bool (*cpu_tex_view)(FbDev* self, const gpu::pipe::Texture& tex, uint32_t level, gpu::pipe::TexelView& out) = nullptr;
    // Optional: rows [y, y + h) of a driver_zs depth target from the top as w words each in the driver's encoding, read
    // into or written from words (the software draw's copy of its box); returns the encoding, null when it cannot
    const gpu::pipe::DepthCodec* (*pipe_zs_words)(FbDev* self, const gpu::pipe::Texture& zs, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                                  uint32_t* words, bool write) = nullptr;
    // Optional: closes the apertures cpu_tex_view opened for its views (HDP surfaces); gpu-srv calls it after each series
    void (*cpu_views_end)(FbDev* self) = nullptr;
    // Vintage cards only: software draws of programs beyond the hardware reach the driver's layouts as above, through
    // cpu_tex_view, color_cpu_begin and pipe_tex_read/write. Modern drivers convert in the driver instead.
    bool sw_layouts = false;
    // Screen coordinates the rasterizer takes, in pixels of the target (e.g. 12.4 fixed point): tnl cuts triangles,
    // lines and points to them, within its guard band. Points and lines whose centre lies beyond are dropped: keep a margin.
    float tnl_coord_min = -1e30f, tnl_coord_max = 1e30f;
    // Optional direct vertex DMA streaming for filled triangles (bypasses intermediate Batch buffer).
    // Returns true if direct mode is active; sets `nothing` if draw is culled/empty, `failed` if HW cannot draw it.
    bool (*draw_begin)(FbDev* self, const gpu::pipe::State& st, bool fill, tnl::DirectSink& sink, bool& nothing, bool& failed) = nullptr;
    // Set by gpu-srv: logs the name of a mode once.
    void (*mode_missing)(const FbDev* self, const char* mode) = nullptr;
    // Why the driver last declined a pipe operation (shader create, draw_supported, clear, blit, query create or
    // begin): a static string and an optional value (kPipeNoReasonVal: none). gpu-srv clears both before each call.
    static constexpr uint32_t kPipeNoReasonVal = 0xffffffffu;
    mutable const char* pipe_reason = nullptr;
    mutable uint32_t pipe_reason_val = kPipeNoReasonVal;
    mutable bool pipe_reason_sw = false; // the driver succeeded, but ran the operation on the CPU itself
    // Optional hardware mouse cursor hooks (64x64 ARGB8888; nullptr = built-in arrow).
    bool (*hw_cursor_set)(FbDev* self, const uint32_t* argb64x64, uint32_t hot_x, uint32_t hot_y) = nullptr;
    bool (*hw_cursor_move)(FbDev* self, int32_t x, int32_t y, bool visible) = nullptr;
    bool (*rgb_to_yuv)(FbDev*, uint64_t src, uint64_t dst, const gpu::video::Conversion&) = nullptr;
    gpu::video::Decoder* video = nullptr;
    gpu::video::Encoder* encoder = nullptr;
};

// Declines a pipe operation with the reason gpu-srv reports (FbDev::pipe_reason); returns false.
inline bool pipe_decline(const FbDev& b, const char* why, uint32_t val = FbDev::kPipeNoReasonVal) {
    b.pipe_reason = why, b.pipe_reason_val = val;
    return false;
}
template <typename E> constexpr uint32_t pipe_ev(E e) { return static_cast<uint32_t>(e); }

// FbDev::fixed_exact of a driver: its state translation `translate` run with the notes to mode_missing taken, false
// with the first as pipe_reason. The translation must not touch the hardware. `kept`, null-terminated: closest modes
// of common paths the driver keeps for speed, documented as deviations.
template <typename F> bool fixed_exact_by_notes(FbDev& b, F&& translate, const char* const* kept = nullptr) {
    static const char* first;
    static const char* const* keep;
    first = nullptr, keep = kept;
    void (*const missing)(const FbDev*, const char*) = b.mode_missing;
    b.mode_missing = [](const FbDev*, const char* mode) {
        for (const char* const* k = keep; k && *k; ++k)
            if (!__builtin_strcmp(*k, mode)) return;
        first = first ? first : mode;
    };
    translate();
    b.mode_missing = missing;
    return first ? pipe_decline(b, first) : true;
}

// Marks an operation the driver completes on the CPU, with the reason gpu-srv reports
inline void pipe_cpu_done(const FbDev& b, const char* why, uint32_t val = FbDev::kPipeNoReasonVal) {
    b.pipe_reason = why, b.pipe_reason_val = val, b.pipe_reason_sw = true;
}

FbDev* probe_boot_fb(abi::IoRing& ring);
FbDev* probe_bcm_vc4(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_sunxi_de2(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_rk_vop(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
void attach_mali_midgard(abi::IoRing& ring, FbDev& display);
FbDev* probe_sun_ffb(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_sun_cg6(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_sun_tcx(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_pdm_fb(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_valkyrie_fb(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_next_fb(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_x68k_fb(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_samsung_magic2_fb(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_sony_rsx(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_sgi_vpro(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_sgi_impact(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_sgi_crime(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_sgi_newport(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_nvidia_tegra(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
FbDev* probe_ingenic_lcdc(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
[[gnu::weak]] FbDev* probe_apple_dcp(abi::IoRing& ring, const abi::PlatformDevInfo& dev);
[[gnu::weak]] FbDev* probe_apple_agx(abi::IoRing& ring, const abi::PlatformDevInfo& dev, FbDev* display = nullptr);
FbDev* probe_matrox_mga_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_3dfx_voodoo_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_s3_savage_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_matrox_parhelia_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_matrox_m9x_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_via_chrome9_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_number9_i128_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_3dlabs_wildcat_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_rendition_verite_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_s3_virge_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_s3_trio64_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_ati_mach32_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_xgi_volari_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_nv_nv1_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_powervr_kyro_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_ati_radeon_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_sis_315_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_3dlabs_permedia_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_3dlabs_glint_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_ati_mach64_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_via_unichrome_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_ati_rage128_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_intel_i810_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_intel_i740_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_amd_r300_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_amd_juniper_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_amd_r600_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_amd_rdna_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_amd_gcn_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_nv_riva_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_nv_curie_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_nv_fermi_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_nv_kepler_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_nv_maxwell_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_nv_turing_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_nv_tesla_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_intel_i915_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_intel_poulsbo_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_intel_i965_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_intel_gen6_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
bool intel_gen6_claims(uint16_t device); // device IDs probe_intel_gen6_pci takes
FbDev* probe_intel_gen8_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
bool intel_gen8_claims(uint16_t device); // device IDs probe_intel_gen8_pci takes
FbDev* probe_intel_xe_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
bool intel_xe_claims(uint16_t device); // device IDs probe_intel_xe_pci takes
FbDev* probe_virtio_gpu_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_vmware_svga_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_aspeed_ast_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_qemu_qxl_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_sis_300_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_trident_3dimage_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_cirrus_gd5446_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_cirrus_laguna_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_smi_lynx3d_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_bochs_vbe_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_hp_visfx_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
FbDev* probe_dec_tga_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
// The devices of g_probe_scope
FbDev* probe_fb(abi::IoRing& ring);

} // namespace fb
