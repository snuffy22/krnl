// AMD RDNA graphics CP, RB0 submission on ME0/pipe 0 (GFX10.3 and GFX11 RS64).
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/amd-rdna/rdna_gfx_ring.h"
#include "drivers/amd-rdna/rdna_device.h"
#include "drivers/common/pm4.h"
#include "abi/endian.h"

namespace fb::rdna {
namespace {

// CP ring registers, GC segment 0 offsets shared by GC 10.3 and 11. The
// queue writes the read pointer to memory. GFX10.3 advances RB0 WPTR through
// MMIO, GFX11 maps its gfx HQD from an MQD and rings a doorbell. The MEC's
// separate doorbell range and queue state survive graphics startup and shutdown.
constexpr uint32_t kRptr = 0xf60, kDelay = 0xf61, kBase = 0x1de0;
constexpr uint32_t kControl = 0x1de1, kRptrWr = 0x1de2, kReport = 0x1de3;
constexpr uint32_t kDeviceId = 0x1deb, kVmid = 0x1df1, kWptr = 0x1df4;
constexpr uint32_t kMaxContext = 0x1e4e, kBaseHi = 0x1e51, kPoll = 0x1e8b;
constexpr uint32_t kDoorbell = 0x1e8d, kActive = 0x1f40, kActive1 = 0x1f41;
constexpr uint32_t kBellLower = 0x1dfa, kBellUpper = 0x1dfb;
// GFX11 doorbell at amdgpu's GFX_RING0 slot, above the MEC range. The RS64
// PFP fetches nothing from an RB0 set up without an MQD (Navi 33).
constexpr uint32_t kGfxBell = 0x8bu * 8u;
constexpr uint32_t kGfxBellControl = kGfxBell | (1u << 30);
// Inline uploads share the RDNA 2 ring with draw packets. Reserve enough
// space for two frames of streaming traffic and keep the GFX11 layout intact.
constexpr uint32_t ring_order(Isa isa) { return isa == Isa::kGfx103 ? 18u : 13u; }
constexpr uint32_t ring_dw(Isa isa) { return 2u << ring_order(isa); }
constexpr uint32_t kRptrMem = ring_dw(Isa::kGfx11) * 4, kWptrMem = kRptrMem + 128;
constexpr uint32_t kMqd = kRptrMem + 2048, kClear = kRptrMem + 4096, kBytes = kClear + 4096;
constexpr uint32_t fence_offset(Isa isa) { return ring_dw(isa) * 4 + 256; }
// GFX11 gfx HQD (gc_11_0_0_offset.h), imaged from dword 128 of the
// v11_gfx_mqd at CP_GFX_MQD_BASE_ADDR, as KIQ MAP_QUEUES loads it.
constexpr uint32_t kMqdBase = 0x1e7e, kHqdActive = 0x1e80, kHqdVmid = 0x1e81, kHqdPriority = 0x1e84;
constexpr uint32_t kHqdQuantum = 0x1e85, kHqdBase = 0x1e86, kHqdRptr = 0x1e88, kHqdReport = 0x1e89;
constexpr uint32_t kHqdControl = 0x1e8f, kHqdWptr = 0x1e91, kMqdControl = 0x1e9a;
static_assert(kMqd + (128 + kMqdControl - kMqdBase + 1) * 4 <= kClear);
// Queue state registers per generation: GFX10.3 RB0, GFX11 gfx HQD.
struct QueueRegs { uint32_t active, base, base_hi, report, rptr; };
constexpr QueueRegs queue_regs(Isa isa) {
    return isa == Isa::kGfx11 ? QueueRegs{kHqdActive, kHqdBase, kHqdBase + 1, kHqdReport, kHqdRptr}
                              : QueueRegs{kActive, kBase, kBaseHi, kReport, kRptr};
}
constexpr uint32_t kAlignDw = 256;
static_assert(kGfxMaxDwords + kAlignDw + 32 < ring_dw(Isa::kGfx11));

// GFX10 context register map as described by AMD's clearstate_gfx10.h.
// The CP captures the power-on context in its preamble and restores it on
// CLEAR_STATE. Specify every register in each defined extent, including
// zeros, so a previous server's render targets cannot survive a restart.
// clearstate_gfx11.h keeps the offsets and drops the VGT GS/ES, index,
// multi-prim and reuse defaults, which are holes on GFX11.
uint32_t initial_context(Isa isa, uint32_t n) {
    if (isa == Isa::kGfx11) {
        switch (n) {
        case 0x100: case 0x295: case 0x296: case 0x297: case 0x2aa: case 0x316: case 0x317: return 0;
        default: break;
        }
    }
    constexpr uint32_t tl = 1u << 31, br = (16384u << 16) | 16384u, one = 0x3f800000;
    if (n >= 0x094 && n < 0x0b4) return (n & 1) ? br : tl; // viewport scissors
    if (n >= 0x0b4 && n < 0x0d4) return (n & 1) ? one : 0; // viewport depth ranges
    switch (n) {
    case 0x00d: case 0x082: case 0x091: return br; // screen, window, generic
    case 0x085: case 0x087: case 0x089: case 0x08b: return br; // clip rectangles
    case 0x081: case 0x090: return tl;
    case 0x01f: return 0x00150055; // DB_RMI_L2_CACHE_CONTROL
    case 0x083: return 0xffff; // CLIPRECT_RULE
    case 0x08c: return 0xaa99aaaa; // EDGERULE
    case 0x08e: case 0x08f: case 0x100: return ~0u; // target, shader, max vertex
    case 0x104: return 0x00550055; // CB_RMI_GL2_CACHE_CONTROL
    case 0x10c: case 0x10d: return 1u << 24; // front and back stencil ref masks
    case 0x1b6: return 2; // SPI_PS_IN_CONTROL
    case 0x204: return 0x90000; // PA_CL_CLIP_CNTL
    case 0x205: return 4; // PA_SU_SC_MODE_CNTL
    case 0x295: return 256; // GS_PER_ES
    case 0x296: return 128; // ES_PER_GS
    case 0x297: return 2; // GS_PER_VS
    case 0x2aa: return 255; // IA_MULTI_VGT_PARAM
    case 0x2f7: return 0x1000; // PA_SC_LINE_CNTL
    case 0x2f9: return 5; // PA_SU_VTX_CNTL
    case 0x2fa: case 0x2fb: case 0x2fc: case 0x2fd: return one; // guard band
    case 0x30e: case 0x30f: return ~0u; // AA masks
    case 0x311: return 3; // PA_SC_BINNER_CNTL_0
    case 0x313: return 1u << 20; // conservative rasterization control
    case 0x316: return 30; // vertex reuse
    case 0x317: return 32; // output deallocation
    default: return 0;
    }
}

struct Stream {
    volatile uint32_t* mem;
    uint64_t pos;
    uint32_t mask;
    void operator()(uint32_t word) { mem[pos++ & mask] = abi::cpu_to_le32(word); }
};

// One copy for the RLC clear-state IB, the same sequence for the CP.
void clear_preamble(Isa isa, Stream& s) {
    s(pm4_type3(0x4a, 1)); s(2u << 28); // BEGIN_CLEAR_STATE
    s(pm4_type3(0x28, 2)); s(1u << 31); s(1u << 31); // CONTEXT_CONTROL, no shadowing
    struct Span { uint16_t first, count; };
    static constexpr Span gfx10[] = {{0, 215}, {0xd8, 272}, {0x1f5, 4}, {0x1ff, 158},
                                     {0x2a0, 2}, {0x2a3, 1}, {0x2a5, 66}, {0x2f5, 203}};
    static constexpr Span gfx11[] = {{0, 215}, {0xd8, 272}, {0x1f5, 4}, {0x1ff, 158},
                                     {0x2a0, 2}, {0x2a3, 1}, {0x2a6, 282}};
    constexpr auto fits = [](const auto& ranges) {
        uint32_t words = 12; // preamble, context control, tile steering, end, clear
        for (const auto& range : ranges) words += 2 + range.count;
        return words <= (kBytes - kClear) / 4;
    };
    static_assert(fits(gfx10) && fits(gfx11));
    auto emit = [&](const auto& spans) {
        for (const auto& span : spans) {
            s(pm4_type3(kPm4SetContextReg, span.count + 1));
            s(span.first);
            for (uint32_t i = 0; i < span.count; ++i) s(initial_context(isa, span.first + i));
        }
    };
    if (isa == Isa::kGfx11) emit(gfx11);
    else emit(gfx10);
    pm4_set_context_reg(s, 0x2835c, 0); // PA_SC_TILE_STEERING_OVERRIDE
    s(pm4_type3(0x4a, 1)); s(3u << 28); // END_CLEAR_STATE
    s(pm4_type3(0x12, 1)); s(0);
}

uint32_t rd(const Device& d, uint32_t reg) { return d.read(d.regs.cp(reg)); }
void wr(const Device& d, uint32_t reg, uint32_t value) { d.write(d.regs.cp(reg), value); }

uint64_t pair(Device& d, uint32_t reg) {
    return d.read(reg) | (uint64_t{d.read(reg + 1)} << 32);
}

void set_pair(Device& d, uint32_t reg, uint64_t addr) {
    d.write(reg, static_cast<uint32_t>(addr));
    d.write(reg + 1, static_cast<uint32_t>(addr >> 32));
}

void halt(Device& d, GfxRing& r, bool completed) {
    if (!completed && d.gart.active) d.base.hw_lost = true;
    r.ready = false;
    const uint32_t saved = d.read(d.regs.grbm_gfx_cntl);
    d.write(d.regs.grbm_gfx_cntl, 0);
    const QueueRegs q = queue_regs(d.isa);
    r.rptr = rd(d, q.rptr);
    r.status = d.read(d.regs.cp_stat);
    d.write(d.regs.me_cntl, d.read(d.regs.me_cntl) | d.regs.me_halt);
    // Keep an unconfirmed batch identifiable across a service restart.
    // RPTR can reach WPTR before its draws finish writing memory.
    if (d.wait(d.regs.cp_stat, ~0u, 0, 100000) && completed) {
        wr(d, q.active, 0);
        d.write(d.regs.csib + 2, 0);
    }
    d.write(d.regs.grbm_gfx_cntl, saved);
}

uint32_t emit_fence_async(Device& d, GfxRing& r, Stream& s) {
    const uint64_t addr = d.mc + r.offset + fence_offset(d.isa);
    // Put padding before the fence. A zero-length TYPE3 NOP is special on
    // GFX10, so use a full extra alignment unit for one dword of padding.
    uint32_t pad = static_cast<uint32_t>(0 - s.pos - 8) & (kAlignDw - 1);
    if (pad == 1) pad += kAlignDw;
    if (pad) {
        s(pm4_type3(kPm4Nop, pad - 1));
        for (uint32_t i = 1; i < pad; ++i) s(0);
    }
    const uint32_t seq = static_cast<uint32_t>(s.pos + 8);
    s(pm4_type3(0x49, 7)); // RELEASE_MEM, CACHE_FLUSH_AND_INV_TS_EVENT, EOP
    s(0x14u | (5u << 8) | (3u << 12) | (3u << 14) | (3u << 20) | (1u << 22) | (3u << 25)); // GLM/GLV/GL1/GL2 WB+INV
    s(1u << 29); // 32-bit write, no interrupt
    s(static_cast<uint32_t>(addr));
    s(static_cast<uint32_t>(addr >> 32));
    s(seq); s(0); s(0);
    r.wptr = s.pos;
    r.fence_seq = seq;
    const uintptr_t base = d.vram + r.offset;
    *reinterpret_cast<volatile uint64_t*>(base + ring_dw(d.isa) * 4 + 128) = abi::cpu_to_le64(r.wptr);
    d.flush();
    if (d.isa == Isa::kGfx11) *reinterpret_cast<volatile uint64_t*>(d.doorbell + kGfxBell) = abi::cpu_to_le64(r.wptr);
    else set_pair(d, d.regs.cp(kWptr), r.wptr);
    return seq;
}

bool wait_seq(Device& d, GfxRing& r, uint32_t seq) {
    const auto* fence = reinterpret_cast<const volatile uint32_t*>(d.vram + r.offset + fence_offset(d.isa));
    for (unsigned i = 0; i < 100000; ++i) {
        d.invalidate();
        const uint32_t cur = abi::le32_to_cpu(*fence);
        const bool done = seq == r.fence_seq ? cur == seq : static_cast<int32_t>(cur - seq) >= 0;
        if (done) {
            d.invalidate();
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            r.retire(cur);
            return true;
        }
        d.delay(10);
    }
    halt(d, r, false);
    return false;
}

bool finish(Device& d, GfxRing& r, Stream& s) {
    const uint32_t seq = emit_fence_async(d, r, s);
    return wait_seq(d, r, seq);
}

// gfx_v11_0_gfx_mqd_init values: privileged VMID 0 kernel queue with the
// doorbell at GFX_RING0, quantum enabled, normal priority.
void map_gfx11(Device& d, uint32_t offset, uint32_t control) {
    const uint64_t mc = d.mc + offset;
    auto* mqd = reinterpret_cast<volatile uint32_t*>(d.vram + offset + kMqd);
    auto set = [&](uint32_t reg, uint32_t value) {
        mqd[128 + reg - kMqdBase] = abi::cpu_to_le32(value);
        wr(d, reg, value);
    };
    auto addr = [&](uint32_t reg, uint64_t a) {
        set(reg, static_cast<uint32_t>(a));
        set(reg + 1, static_cast<uint32_t>(a >> 32));
    };
    *reinterpret_cast<volatile uint64_t*>(d.doorbell + kGfxBell) = 0;
    addr(kMqdBase, mc + kMqd);
    set(kMqdControl, 1u << 8);
    set(kHqdVmid, 0);
    set(kHqdPriority, 0);
    set(kHqdQuantum, 0xa01);
    addr(kHqdBase, mc >> 8);
    addr(kHqdReport, mc + kRptrMem);
    addr(kPoll, mc + kWptrMem);
    set(kHqdControl, control);
    set(kDoorbell, kGfxBellControl);
    set(kHqdRptr, 0);
    addr(kHqdWptr, 0);
    wr(d, kBellLower, kGfxBell);
    wr(d, kBellUpper, 0xffc);
    mqd[128 + kHqdActive - kMqdBase] = abi::cpu_to_le32(1);
    d.flush();
    wr(d, kHqdActive, 1);
}

} // namespace

bool gfx_ring_init(Device& d, GfxRing& r) {
    const uint32_t mask = ring_dw(d.isa) - 1, report = ring_dw(d.isa) * 4;
    const uint32_t poll = report + 128, clear = report + 4096, bytes = clear + 4096;
    if (r.offset || !d.mmio || !d.vram || sizeof(uintptr_t) < 8 ||
        (d.isa != Isa::kGfx103 && d.isa != Isa::kGfx11) ||
        (d.isa == Isa::kGfx11 && (!d.doorbell || d.doorbell_bytes < kGfxBell + 8)) ||
        (d.mc & 4095u) || d.bytes < bytes || d.mc > (1ull << 48) - d.bytes) return false;
    const uint32_t saved = d.read(d.regs.grbm_gfx_cntl), me = d.read(d.regs.me_cntl);
    if (saved == ~0u || me == ~0u || (me & d.regs.me_halt) != d.regs.me_halt || d.read(d.regs.cp_stat)) return false;
    const uint32_t offset = (d.bytes - bytes) & ~4095u;
    if (!offset || offset < d.floor) return false;
    const uint64_t mc = d.mc + offset;
    d.write(d.regs.grbm_gfx_cntl, 0);
    // Halt applies to both graphics pipes. Never take over another active
    // ring, even if its owner left the command processors halted.
    const QueueRegs q = queue_regs(d.isa);
    const uint64_t old = rd(d, q.base) | (uint64_t{rd(d, q.base_hi)} << 32);
    if (rd(d, kActive1) & 1) {
        d.write(d.regs.grbm_gfx_cntl, saved);
        return false;
    }
    if ((rd(d, q.active) & 1) || d.read(d.regs.csib + 2)) {
        const bool ours = old == (mc >> 8) && pair(d, d.regs.cp(q.report)) == mc + report &&
                          pair(d, d.regs.cp(kPoll)) == mc + poll && (rd(d, kDoorbell) & ~(1u << 31)) == (d.isa == Isa::kGfx11 ? kGfxBellControl : 0) &&
                          (!d.read(d.regs.csib + 2) || pair(d, d.regs.csib) == mc + clear);
        const uint32_t wptr = d.isa == Isa::kGfx11 ? rd(d, kHqdWptr) : rd(d, kWptr);
        if (!ours || ((rd(d, q.rptr) ^ wptr) & mask)) {
            d.write(d.regs.grbm_gfx_cntl, saved);
            return false;
        }
        d.invalidate();
        auto* prior = reinterpret_cast<const volatile uint32_t*>(d.vram + offset);
        if (prior[fence_offset(d.isa) / 4] != prior[poll / 4]) {
            d.write(d.regs.grbm_gfx_cntl, saved);
            return false;
        }
    }
    r.offset = d.alloc(bytes, 4096);
    if (!r.offset) {
        d.write(d.regs.grbm_gfx_cntl, saved);
        return false;
    }
    wr(d, q.active, 0);
    d.write(d.regs.csib + 2, 0);
    auto* cpu = reinterpret_cast<volatile uint32_t*>(d.vram + r.offset);
    for (uint32_t i = 0; i < bytes / 4; ++i) cpu[i] = 0;
    Stream csib{cpu + clear / 4, 0, mask};
    clear_preamble(d.isa, csib);
    d.flush();
    d.write(d.regs.csib + 1, static_cast<uint32_t>((mc + clear) >> 32));
    d.write(d.regs.csib, static_cast<uint32_t>(mc + clear));
    d.write(d.regs.csib + 2, static_cast<uint32_t>(csib.pos));
    wr(d, kDelay, 0);
    wr(d, kVmid, 0);
    wr(d, kDoorbell, 0);
    // log2(ring bytes / 8), 1/4-ring report, GFX11 kernel queue
    const uint32_t control = ring_order(d.isa) | ((ring_order(d.isa) - 2) << 8) | (d.isa == Isa::kGfx11 ? 1u << 29 : 0);
    if (d.isa == Isa::kGfx11) {
        // amdgpu's default GFX11 order: unhalt the RS64 PFP and ME, then map
        // the queue from its MQD. CP_STAT settles once both are idle.
        wr(d, kMaxContext, 7);
        wr(d, kDeviceId, 1);
        d.write(d.regs.me_cntl, me & ~d.regs.me_halt);
        if (!d.wait(d.regs.cp_stat, ~0u, 0, 100000)) {
            r.status = d.read(d.regs.cp_stat);
            d.write(d.regs.me_cntl, d.read(d.regs.me_cntl) | d.regs.me_halt);
            d.write(d.regs.grbm_gfx_cntl, saved);
            return false;
        }
        map_gfx11(d, r.offset, control);
        d.write(d.regs.grbm_gfx_cntl, saved);
    } else {
        wr(d, kControl, control | (1u << 27) | (1u << 31)); // NO_UPDATE and RPTR_WR_ENA
        wr(d, kRptrWr, 0);
        set_pair(d, d.regs.cp(kWptr), 0);
        set_pair(d, d.regs.cp(kReport), mc + report);
        set_pair(d, d.regs.cp(kPoll), mc + poll);
        d.delay(1000);
        wr(d, kControl, control);
        wr(d, kBase, static_cast<uint32_t>(mc >> 8));
        wr(d, kBaseHi, static_cast<uint32_t>(mc >> 40));
        wr(d, kActive, 1);
        wr(d, kMaxContext, 7);
        wr(d, kDeviceId, 1);
        d.write(d.regs.grbm_gfx_cntl, saved);
        d.write(d.regs.me_cntl, me & ~d.regs.me_halt);
    }
    Stream s{cpu, 0, mask};
    clear_preamble(d.isa, s);
    if (d.isa != Isa::kGfx11) {
        s(pm4_type3(kPm4SetBase, 3)); s(3); s(0x8000); s(0x8000); // CE partition, no CE on GFX11
    }
    r.ready = finish(d, r, s);
    return r.ready;
}

bool gfx_ring_fence_passed(const Device& d, const GfxRing& r, uint32_t seq) {
    if (!r.ready) return true;
    d.invalidate();
    const auto* fence = reinterpret_cast<const volatile uint32_t*>(d.vram + r.offset + fence_offset(d.isa));
    if (static_cast<int32_t>(abi::le32_to_cpu(*fence) - seq) >= 0) {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        return true;
    }
    return false;
}

bool gfx_ring_wait(Device& d, GfxRing& r, uint32_t seq) {
    return r.ready && wait_seq(d, r, seq);
}

// A buffered flip can finish with the next frame already in flight.
// Only RELEASE_MEM, never the read pointer, retires the referenced bytes.
// At most one ring is outstanding, so the low word identifies a prefix
// even across a 32-bit wrap. Unpublished references lie past wptr.
void GfxRing::retire(uint32_t fence) {
    const uint32_t advance = fence - static_cast<uint32_t>(done_wptr);
    if (!advance || (advance & (kAlignDw - 1)) || advance > wptr - done_wptr) return;
    done_wptr += advance;
    if (untracked_end <= done_wptr) untracked_end = 0;
    if (done_wptr == wptr && !pending_end) {
        busy_count = 0;
        return;
    }
    uint32_t n = 0;
    for (uint32_t i = 0; i < busy_count; ++i)
        if (busy[i].last > done_wptr) busy[n++] = busy[i];
    busy_count = n;
}

void GfxRing::track(uint64_t start, uint64_t size) {
    if (!size) return;
    const uint64_t last = pending_end ? pending_end : wptr;
    const uint64_t end = start + size;
    for (uint32_t i = 0; i < busy_count; ++i) {
        auto& range = busy[i];
        if (start >= range.end || end <= range.begin) continue;
        if (start < range.begin) range.begin = start;
        if (end > range.end) range.end = end;
        range.last = last;
        return;
    }
    if (busy_count == sizeof busy / sizeof busy[0]) {
        // Cover the whole prefix and keep tracking newer work individually.
        untracked_end = last;
        busy_count = 0;
    } else busy[busy_count++] = {start, end, last};
}

bool GfxRing::overlaps(uint64_t start, uint64_t size) const {
    if (untracked_end) return true;
    for (uint32_t i = 0; i < busy_count; ++i)
        if (start < busy[i].end && busy[i].begin < start + size) return true;
    return false;
}

void gfx_ring_flush(Device& d, GfxRing& r) {
    if (!r.pending_end) return;
    Stream s{reinterpret_cast<volatile uint32_t*>(d.vram + r.offset), r.pending_end, ring_dw(d.isa) - 1};
    r.pending_end = 0;
    if (r.pending_writes) ++r.write_batches;
    else ++r.draw_batches;
    r.pending_writes = false;
    emit_fence_async(d, r, s);
}

bool gfx_ring_wait_idle(Device& d, GfxRing& r) {
    gfx_ring_flush(d, r);
    if (!r.ready) return false;
    if (r.done_wptr != r.wptr && !gfx_ring_wait(d, r, r.fence_seq)) return false;
    return true;
}

// A RELEASE_MEM fence retires a prefix, even if the CP has started the
// next submission. Its low word is unambiguous within one ring of work.
// Never use RPTR here: command fetch can run ahead of memory writes.
static bool wait_space(Device& d, GfxRing& r, uint64_t required) {
    const auto* fence = reinterpret_cast<const volatile uint32_t*>(d.vram + r.offset + fence_offset(d.isa));
    auto reclaim = [&]() {
        d.invalidate();
        const uint32_t cur = abi::le32_to_cpu(*fence);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        r.retire(cur);
        return r.done_wptr >= required;
    };
    if (reclaim()) return true;
    if (d.isa != Isa::kGfx103) {
        ++r.ring_drains;
        return gfx_ring_wait_idle(d, r);
    }
    ++r.space_waits;
    const uint64_t start = d.ring ? usr::clock_us(*d.ring) : 0;
    for (unsigned i = 0; i < 100000; ++i) {
        d.delay(10);
        if (reclaim()) break;
    }
    if (start) {
        const uint64_t end = usr::clock_us(*d.ring);
        if (end >= start) r.space_wait_us += end - start;
    }
    if (r.done_wptr >= required) return true;
    halt(d, r, false);
    return false;
}

static bool submit(Device& d, GfxRing& r, const uint32_t* pm4, uint32_t count, bool clear_state,
                   const DrawBatch* batch, const uint8_t* data, uint64_t off, uint32_t staged_bytes = 0) {
    if (!r.ready || (!pm4 && !data) || !count || count > kGfxMaxDwords) return false;
    // Keep the unpublished tail in the ring. Reserve the final RELEASE_MEM,
    // including the extra alignment unit needed for a one-word NOP.
    const uint32_t need = count + kAlignDw + 32u;
    const uint32_t capacity = ring_dw(d.isa) - 1; // never let the producer lap the consumer
    // A pending upload run contains only ME writes, never an earlier draw.
    // The reverse transition (draw to upload) still requires an EOP flush.
    const bool writes = data && d.isa == Isa::kGfx103;
    const bool append = r.pending_writes ? (writes || batch) : batch && *batch == r.batch;
    if (r.pending_end && (!append || r.pending_end - r.done_wptr + need > capacity))
        gfx_ring_flush(d, r);
    if (r.wptr - r.done_wptr + need > capacity && !wait_space(d, r, r.wptr + need - capacity)) return false;
    Stream s{reinterpret_cast<volatile uint32_t*>(d.vram + r.offset), r.pending_end ? r.pending_end : r.wptr, ring_dw(d.isa) - 1};
    const bool join = r.pending_writes && batch;
    if (!r.pending_end || join) {
        // Wait for the previous submission's EOP CB/DB flush before starting the next one.
        if (!join && r.wptr != r.done_wptr) {
            const uint64_t fence = d.mc + r.offset + fence_offset(d.isa);
            s(pm4_type3(0x3c, 6)); // WAIT_REG_MEM: ME, memory, EQUAL
            s(3u | (1u << 4));
            s(static_cast<uint32_t>(fence));
            s(static_cast<uint32_t>(fence >> 32));
            s(r.fence_seq);
            s(~0u);
            s(4u);
        }
        s(pm4_type3(kPm4AcquireMem, 7));
        // Within the same submission, invalidate on ME after WR_CONFIRM.
        // A PFP acquire could run ahead of the writes. Hold back PFP
        // (including index fetch) until the ME acquire has completed.
        s(join ? 1u << 31 : 0u); s(~0u); s(0xffffff); s(0); s(0); s(10);
        s(1u | (3u << 4) | (7u << 7) | (3u << 14)); // GLI, GLM, GLK, GLV, GL1, GL2
        s(pm4_type3(0x42, 1)); s(0); // PFP_SYNC_ME
    }
    if (clear_state) { s(pm4_type3(0x12, 1)); s(0); } // CLEAR_STATE
    if (data) {
        // Confirm each ME write before the next write, acquire or release.
        const uint64_t mc = d.buffer_address(off);
        s(pm4_type3(0x37, count - 1));
        s((5u << 8) | (1u << 20)); // memory, WR_CONFIRM
        s(static_cast<uint32_t>(mc)); s(static_cast<uint32_t>(mc >> 32));
        for (uint32_t i = 0; i < count - 4; ++i) s(abi::rd_le32(data + 4 * i));
    } else {
        for (uint32_t i = 0; i < count; ++i) s(pm4[i]);
    }
    if (writes) {
        r.pending_writes = true;
        r.pending_end = s.pos;
    } else if (batch) {
        if (join) {
            ++r.write_batches;
            ++r.joined_writes;
            r.pending_writes = false;
        }
        r.batch = *batch;
        r.pending_end = s.pos;
        ++r.batched_draws;
    } else {
        if (!data && !staged_bytes) r.untracked_end = s.pos;
        emit_fence_async(d, r, s);
    }
    if (data) r.track(off, 4 * (count - 4));
    if (staged_bytes) r.track(off, staged_bytes);
    return true;
}

bool gfx_ring_submit_async(Device& d, GfxRing& r, const uint32_t* pm4, uint32_t count, bool clear_state,
                           const DrawBatch* batch) {
    return submit(d, r, pm4, count, clear_state, batch, nullptr, 0);
}

// CP_SYNC orders the EOP fence after DMA. SRC_SEL=DATA can clear a BO
// without touching a staging buffer or transferring zeros across PCIe.
static bool dma(Device& d, GfxRing& r, uint64_t off, uint64_t stage_mc, uint32_t bytes, bool download, bool clear) {
    if (!bytes || bytes > (clear ? kGfxClearBytes : kGfxStageBytes) || !d.gpu_range(off, bytes)) return false;
    const uint64_t mc = d.buffer_address(off);
    const uint64_t src = download ? mc : clear ? 0 : stage_mc;
    const uint64_t dst = download ? stage_mc : mc;
    const uint32_t cmd[] = {pm4_type3(kPm4DmaData, 6), (1u << 31) | (clear ? 2u << 29 : 0u),
                            static_cast<uint32_t>(src), static_cast<uint32_t>(src >> 32),
                            static_cast<uint32_t>(dst), static_cast<uint32_t>(dst >> 32), bytes};
    if (!submit(d, r, cmd, 7, false, nullptr, nullptr, off, bytes)) return false;
    if (download) return gfx_ring_wait_idle(d, r);
    ++r.queued_writes;
    return true;
}

bool gfx_ring_upload(Device& d, GfxRing& r, uint64_t dst, uint64_t src_mc, uint32_t bytes, bool clear) {
    return dma(d, r, dst, src_mc, bytes, false, clear);
}

bool gfx_ring_download(Device& d, GfxRing& r, uint64_t src, uint64_t dst_mc, uint32_t bytes) {
    return dma(d, r, src, dst_mc, bytes, true, false);
}

bool gfx_ring_write(Device& d, GfxRing& r, uint64_t off, const void* src, uint32_t bytes) {
    if (!src || !bytes || ((off | bytes) & 3) || !d.gpu_range(off, bytes)) return false;
    auto* data = static_cast<const uint8_t*>(src);
    while (bytes) {
        const uint32_t limit = (kGfxMaxDwords - 4) * 4;
        const uint32_t n = bytes < limit ? bytes : limit;
        if (!submit(d, r, nullptr, 4 + n / 4, false, nullptr, data, off)) return false;
        off += n;
        data += n;
        bytes -= n;
    }
    ++r.queued_writes;
    return true;
}

bool gfx_ring_submit(Device& d, GfxRing& r, const uint32_t* pm4, uint32_t count) {
    return gfx_ring_submit_async(d, r, pm4, count, true) && gfx_ring_wait_idle(d, r);
}

void gfx_ring_stop(Device& d, GfxRing& r) {
    if (r.ready) {
        gfx_ring_wait_idle(d, r);
        halt(d, r, true);
    }
}

} // namespace fb::rdna
