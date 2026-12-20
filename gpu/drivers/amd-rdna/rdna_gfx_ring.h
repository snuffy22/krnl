// GFX graphics command processor, one VMID 0 queue.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>

namespace fb::rdna {

struct Device;

// On Navi 23 a triangle following points in the same batch can lose the
// first vertex's X coordinate. Keep point lists in their own batches even
// when the render targets match. The ring orders the batches without a CPU wait.
struct DrawBatch {
    uint64_t color, depth;
    uint32_t pitch, width, height, format;
    bool points = false;
    // On Navi 23, switching fragment programs inside a batch can lose
    // individual draws when consecutive programs differ in alpha discard.
    uint64_t pixel_shader = 0;
    bool operator==(const DrawBatch&) const = default;
};

struct GfxRing {
    // VRAM byte ranges referenced by outstanding work, including the
    // unpublished tail. Untracked packets or a full table conservatively overlap every upload.
    struct Range { uint64_t begin, end, last; };
    Range busy[384];
    uint32_t busy_count = 0, uploads = 0, upload_waits = 0, queued_writes = 0, ring_drains = 0;
    uint32_t space_waits = 0;
    uint64_t space_wait_us = 0;
    uint64_t untracked_end = 0;
    void retire(uint32_t fence);
    void track(uint64_t start, uint64_t size);
    bool overlaps(uint64_t start, uint64_t size) const;

    DrawBatch batch{};
    uint64_t pending_end = 0;
    bool pending_writes = false;
    uint32_t write_batches = 0, joined_writes = 0;
    uint32_t draw_batches = 0, batched_draws = 0;
    uint64_t wptr = 0, done_wptr = 0;
    uint32_t offset = 0, rptr = 0, status = 0, fence_seq = 0;
    bool ready = false;
};

constexpr uint32_t kGfxMaxDwords = 8192;

bool gfx_ring_init(Device& dev, GfxRing& ring);
// Submit native-endian PM4 built by the driver only. Each submission starts
// with CLEAR_STATE. RELEASE_MEM makes all results visible before returning.
bool gfx_ring_submit(Device& dev, GfxRing& ring, const uint32_t* pm4, uint32_t count);
// A matching draw batch defers RELEASE_MEM and the doorbell until flush.
// All other submissions publish immediately, including any pending draws.
bool gfx_ring_submit_async(Device& dev, GfxRing& ring, const uint32_t* pm4, uint32_t count, bool clear_state = true,
                           const DrawBatch* batch = nullptr);
// Immediate clears need no staging and can cover larger spans per fence.
constexpr uint32_t kGfxStageBytes = 64u << 10, kGfxClearBytes = 1u << 20;
// A staged DMA upload reads from the driver's fenced, private arena.
bool gfx_ring_upload(Device& dev, GfxRing& ring, uint64_t dst, uint64_t src_mc, uint32_t bytes, bool clear = false);
bool gfx_ring_download(Device& dev, GfxRing& ring, uint64_t src, uint64_t dst_mc, uint32_t bytes);
// Consecutive WRITE_DATA packets may share the following draw's release.
// An explicit flush or a wait still publishes pending writes on their own.
bool gfx_ring_write(Device& dev, GfxRing& ring, uint64_t off, const void* data, uint32_t bytes);
void gfx_ring_flush(Device& dev, GfxRing& ring);
bool gfx_ring_fence_passed(const Device& dev, const GfxRing& ring, uint32_t seq);
bool gfx_ring_wait(Device& dev, GfxRing& ring, uint32_t seq);
bool gfx_ring_wait_idle(Device& dev, GfxRing& ring);
void gfx_ring_stop(Device& dev, GfxRing& ring);

} // namespace fb::rdna
