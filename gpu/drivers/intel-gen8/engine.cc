// Intel Gen8 to Gen11 execlists engines: one context each, commands, fences, lock-ups and resets
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gen8.h"
#include "lrc.h"
#include "regs.h"

namespace fb::gen8 {

namespace {

constexpr uint32_t kRingBytes = 64 * 1024;
constexpr uint32_t kGap = 128; // between tail and head
constexpr uint32_t kMaxCommand = kRingBytes / 8, kMaxUnfenced = kRingBytes / 4;
constexpr uint32_t kFenceDwords = 6 + 2; // one PIPE_CONTROL and padding

uint32_t invalidate_dwords(const Engine& e) { return e.render() && e.d->verx10() == 90 ? 12 : 6; }
constexpr uint32_t kResetUs = 5000, kAnswerUs = 100000;
constexpr uint32_t kCacheLine = 64;
using intel::kHangLookUs;

uint32_t rd(const Engine& e, uint32_t r) { return e.d->rd(e.base + r); }
void wr(const Engine& e, uint32_t r, uint32_t v) { e.d->wr(e.base + r, v); }

// Without a shared LLC the engines see memory only: written lines go out, lines to read are dropped
void cpu_sync(const Engine& e, const uint8_t* p, size_t n) {
    if (!e.d->info_hw->llc) cache_flush(p, n);
}

volatile uint32_t* hws(const Engine& e, uint32_t dw) { return reinterpret_cast<volatile uint32_t*>(e.hws.cpu) + dw; }
uint8_t* image(const Engine& e) { return e.lrc.cpu + kPage; } // the register state follows the PPHWSP
void put(const Engine& e, uint32_t dw, uint32_t v) {
    reinterpret_cast<volatile uint32_t*>(image(e))[dw] = abi::cpu_to_le32(v);
}
uint32_t get(const Engine& e, uint32_t dw) { return abi::le32_to_cpu(reinterpret_cast<volatile uint32_t*>(image(e))[dw]); }

uint32_t csb_entries(const Engine& e) { return e.d->icl() ? reg::kCsbEntriesIcl : reg::kCsbEntries; }
uint32_t csb_write(const Engine& e) { return e.d->icl() ? reg::kHwsCsbWriteIcl : reg::kHwsCsbWrite; }

void dump(const Engine& e) {
    Device& d = *e.d;
    d.log(e.name, ~0ull, e.watch.overtime() ? ": request takes too long" : ": locked up");
    d.log("  head ", rd(e, reg::kRingHead), " tail ", rd(e, reg::kRingTail));
    d.log("  acthd ", rd(e, reg::kActhd), " ipehr ", rd(e, reg::kIpehr));
    d.log("  instdone ", rd(e, reg::kInstdone), " eir ", rd(e, reg::kEir));
    d.log("  execlist status ", rd(e, reg::kElStatus), " lrca ", rd(e, reg::kCurLrca));
    d.log("  fence ", seqno_done(e), " of ", e.seqno);
    d.log("  request ran ms ", e.watch.ran_us() / 1000, " without progress ", e.watch.still_us() / 1000);
}

// Context Status Buffer entries the engine wrote since the last look, from the status page (vol 2d)
void csb_read(Engine& e) {
    const uint32_t n = csb_entries(e);
    cpu_sync(e, e.hws.cpu + reg::kHwsCsb * 4, (csb_write(e) + 1 - reg::kHwsCsb) * 4);
    const uint32_t w = abi::le32_to_cpu(*hws(e, csb_write(e))) & 0xf;
    if (w >= n) return;
    while (e.csb_head != w) {
        e.csb_head = (e.csb_head + 1) % n;
        volatile uint32_t* q = hws(e, reg::kHwsCsb + 2 * e.csb_head);
        const uint32_t st = abi::le32_to_cpu(q[0]);
        if (!st) continue; // an entry of the reset value of the pointer
        q[0] = 0;
        if (st & (reg::kCsIdleToActive | reg::kCsPreempted | reg::kCsElementSwitch | reg::kCsLiteRestore)) e.pending = false;
        if (st & reg::kCsIdleToActive) e.active = true;
        if (st & (reg::kCsActiveToIdle | reg::kCsComplete)) e.active = false, e.restore = true;
    }
    cpu_sync(e, e.hws.cpu + reg::kHwsCsb * 4, n * 8);
}

uint64_t descriptor(const Engine& e) {
    const uint32_t lo = static_cast<uint32_t>(e.lrc.gtt) | reg::kDescValid | reg::kDescLegacy64 | reg::kDescPpgtt |
                        (e.restore ? 0 : reg::kDescForceRestore);
    return uint64_t{e.ctx_id} << 32 | lo;
}

// Element 0 only. The engine takes the tail from the image, also when the context still runs (lite restore).
void submit(Engine& e) {
    Device& d = *e.d;
    put(e, kCtxTail, e.tail);
    const uint32_t ctl = reg::kCtxInhibitSyncSwitch | reg::kCtxRestoreInhibit;
    put(e, kCtxControl, e.restore ? intel::masked_en(reg::kCtxInhibitSyncSwitch) | intel::masked_dis(reg::kCtxRestoreInhibit)
                                  : intel::masked_en(ctl));
    cpu_sync(e, image(e), kRingCtxDwords * 4);
    wmb();
    const uint64_t desc = descriptor(e);
    if (d.info_hw->elsq) {
        wr(e, reg::kElsq, static_cast<uint32_t>(desc));
        wr(e, reg::kElsq + 4, static_cast<uint32_t>(desc >> 32));
        wr(e, reg::kElCtrl, reg::kElLoad);
    } else {
        wr(e, reg::kElsp, 0), wr(e, reg::kElsp, 0); // element 1: invalid
        wr(e, reg::kElsp, static_cast<uint32_t>(desc >> 32));
        wr(e, reg::kElsp, static_cast<uint32_t>(desc));
    }
    e.pending = true, e.submitted = e.tail;
}

// Submits what the engine has not seen once it took the last submission. An idle context that saved an older head
// gets its tail again: a lite restore may have come too late for it.
void kick(Engine& e) {
    csb_read(e);
    if (e.pending) return;
    // On Gen9 a render lite restore can stall at the retiring batch's PIPE_CONTROL.
    // Leave the live context alone and submit the accumulated tail once idle.
    if (e.render() && e.d->verx10() == 90 && e.active) return;
    if (e.submitted != e.tail) return submit(e);
    if (!e.active && e.restore) {
        cpu_sync(e, image(e), kRingCtxDwords * 4);
        if ((get(e, kCtxHead) & reg::kHeadAddr) != e.tail) submit(e);
    }
}

void ring_put(Engine& e, uint32_t v) {
    *reinterpret_cast<volatile uint32_t*>(e.ring.cpu + e.tail) = abi::cpu_to_le32(v);
    e.tail = (e.tail + 4) & (kRingBytes - 1);
    e.space -= 4;
}

void pipe_control(Engine& e, uint32_t flags, uint32_t addr = 0, uint32_t data = 0) {
    ring_put(e, reg::kPipeControl);
    ring_put(e, flags);
    ring_put(e, addr), ring_put(e, 0);
    ring_put(e, data), ring_put(e, 0);
}

void flush_dw(Engine& e, uint32_t flags, uint32_t addr, uint32_t data) {
    ring_put(e, reg::kMiFlushDw | flags);
    ring_put(e, addr | reg::kFlushGgtt), ring_put(e, 0);
    ring_put(e, data);
}

uint32_t hws_gtt(const Engine& e, uint32_t dw) { return static_cast<uint32_t>(e.hws.gtt) + dw * 4; }

// Caches and TLBs drop what they hold before the next commands
void emit_invalidate(Engine& e) {
    using namespace reg;
    if (e.render()) {
        // WaPipeControlBeforeVFCacheInvalidation also applies to the ring.
        if (e.d->verx10() == 90) pipe_control(e, 0);
        pipe_control(e, kPcCsStall | kPcTlbInvalidate | kPcInstInvalidate | kPcTexInvalidate | kPcVfInvalidate |
                     kPcConstInvalidate | kPcStateInvalidate | kPcWriteImm | kPcGgtt, hws_gtt(e, kHwsScratch));
    } else
        flush_dw(e, kFlushTlb | kFlushStore, hws_gtt(e, kHwsScratch), 0), ring_put(e, kMiNoop), ring_put(e, kMiNoop);
    e.stale_tlb = false;
}

void emit_fence(Engine& e) {
    using namespace reg;
    ++e.seqno, e.fenced = e.tail;
    (void)e.marks.push({e.seqno, e.tail}); // without memory for it a later one counts
    if (e.render() && e.d->verx10() == 90) {
        // Gen9 can hang when a single PIPE_CONTROL flushes caches and writes the fence.
        pipe_control(e, kPcCsStall | kPcRtFlush | kPcDepthCacheFlush | kPcDcFlush);
        pipe_control(e, kPcCsStall | kPcFlushEnable | kPcWriteImm | kPcGgtt, hws_gtt(e, kHwsSeqno), e.seqno);
    } else if (e.render())
        pipe_control(e, kPcCsStall | kPcRtFlush | kPcDepthCacheFlush | kPcDcFlush | kPcWriteImm | kPcGgtt,
                     hws_gtt(e, kHwsSeqno), e.seqno);
    else
        flush_dw(e, kFlushStore, hws_gtt(e, kHwsSeqno), e.seqno);
}

bool make_space(Engine& e, uint32_t bytes) {
    while (e.space < bytes) {
        const bool last = e.first_mark >= e.marks.size();
        const RingMark m = last ? RingMark{e.seqno, e.fenced} : e.marks[e.first_mark];
        if (!engine_wait(e, m.seqno)) return false;
        e.space = (m.at - e.tail - kGap) & (kRingBytes - 1);
        if (last) return e.space >= bytes;
        ++e.first_mark;
    }
    if (const size_t n = e.first_mark; n >= 64 && n * 2 >= e.marks.size()) {
        for (size_t k = n; k < e.marks.size(); ++k) e.marks[k - n] = e.marks[k];
        for (size_t k = 0; k < n; ++k) e.marks.pop();
        e.first_mark = 0;
    }
    return true;
}

void ring_submit(Engine& e) {
    if (e.tail & 4) ring_put(e, reg::kMiNoop); // the tail is a multiple of 8 bytes
    const uint32_t from = e.submitted & ~(kCacheLine - 1);
    if (e.tail < from) {
        cpu_sync(e, e.ring.cpu + from, kRingBytes - from);
        cpu_sync(e, e.ring.cpu, e.tail);
    } else {
        cpu_sync(e, e.ring.cpu + from, e.tail - from);
    }
    wmb();
    e.dirty = true;
    kick(e);
}

bool close_fence(Engine& e, uint32_t seqno) {
    if (static_cast<int32_t>(seqno - e.seqno) <= 0 || !e.dirty) return true;
    if (!ring_begin(e, 0)) return false;
    emit_fence(e);
    ring_submit(e);
    e.dirty = false;
    return true;
}

// Ready for Reset first (vol 2c RESET_CTL), then the domain of the engine
bool reset(Device& d, uint32_t base, uint32_t domain) {
    d.wr(base + reg::kResetCtl, intel::masked_en(reg::kResetRequest));
    const bool ready = d.wait(base + reg::kResetCtl, reg::kResetReady, reg::kResetReady, kResetUs);
    d.wr(reg::kGdrst, domain);
    const bool done = d.wait(reg::kGdrst, domain, 0, kResetUs);
    d.wr(base + reg::kResetCtl, intel::masked_dis(reg::kResetRequest));
    if (!ready || !done) d.log(ready ? "engine: reset timed out at " : "engine: not ready for reset at ", base);
    return done;
}

// A new context: empty ring, status page, execlists on
bool hw_start(Engine& e) {
    Device& d = *e.d;
    __builtin_memset(e.hws.cpu, 0, kPage);
    const uint32_t n = csb_entries(e);
    *hws(e, csb_write(e)) = abi::cpu_to_le32(n - 1);
    *hws(e, reg::kHwsSeqno) = abi::cpu_to_le32(e.seqno);
    cpu_sync(e, e.hws.cpu, kPage);
    e.csb_head = n - 1;

    __builtin_memset(e.lrc.cpu, 0, e.lrc.size);
    uint32_t* regs = reinterpret_cast<uint32_t*>(image(e));
    RingCtx c{e.base, e.render(), d.icl(), d.gen9(), e.ring.gtt, kRingBytes, d.ppgtt.root_bus()};
    ring_context(regs, c);
    for (uint32_t i = 0; i < kRingCtxDwords; ++i) regs[i] = abi::cpu_to_le32(regs[i]);
    cpu_sync(e, e.lrc.cpu, e.lrc.size);

    wr(e, reg::kHwstam, ~0u);
    wr(e, reg::kImr, ~0u);
    wr(e, reg::kRingMode, intel::masked_en(d.icl() ? reg::kDisableLegacyIcl : reg::kRunListEnable));
    wr(e, reg::kHwsPga, static_cast<uint32_t>(e.hws.gtt));
    (void)rd(e, reg::kHwsPga);
    wr(e, reg::kMiMode, intel::masked_dis(reg::kStopRing));

    e.tail = e.submitted = e.fenced = 0;
    e.marks.clear(), e.first_mark = 0;
    e.space = kRingBytes - kGap;
    e.pending = e.active = e.restore = e.dirty = false;
    e.stale_tlb = true;
    return true;
}

// Resets the engine. It counts as back when its empty context answers a fence.
bool restart(Engine& e) {
    Device& d = *e.d;
    const uint32_t work = e.work;
    if (!reset(d, e.base, e.reset)) return d.fail("engine: reset timed out");
    e.ok = hw_start(e) && (!e.setup || e.setup(d));
    e.dirty = true;
    e.ok = e.ok && close_fence(e, request_seqno(e)) && d.wait_for([&] {
        kick(e);
        return seqno_passed(e, e.seqno);
    }, kAnswerUs);
    e.dirty = false, e.work = work;
    return e.ok;
}

bool recover(Engine& e) {
    Device& d = *e.d;
    if (!e.ok) return false; // again during the restart
    dump(e);
    e.ok = false;
    ++e.resets;
    e.watch.restart();
    if (e.dirty) ++e.seqno, e.dirty = false;
    const uint32_t hung = seqno_done(e) + 1, last = e.seqno;
    const bool back = restart(e);
    e.reset_log.add(hung);
    d.log(e.name, ~0ull, back ? ": restarted" : ": disabled");
    e.lost = !back;
    if (d.hw_lost) return false;
    d.hw_lost = !back && d.gpu_reset;
    if (d.gpu_reset) d.gpu_reset(&d, {back, true, e.render() ? 0u : 1u, hung, last});
    return false;
}

} // namespace

// An earlier instance of the driver may have left engines running on memory that is gone.
bool engines_stop(Device& d) {
    bool stopped = true;
    const uint32_t blt = d.icl() ? reg::kGdrstBltIcl : reg::kGdrstBlt;
    const uint32_t engines[][2] = {{reg::kRcsBase, reg::kGdrstRender}, {reg::kBcsBase, blt}};
    for (const auto& [base, domain] : engines) {
        d.wr(base + reg::kMiMode, intel::masked_en(reg::kStopRing));
        const bool idle = d.wait(base + reg::kMiMode, reg::kModeIdle, reg::kModeIdle, kResetUs);
        const bool done = reset(d, base, domain); // an idle engine keeps state, too
        stopped = stopped && (idle || done);
        if (!idle) d.log("engine: busy before its reset at ", base, " done ", done);
        d.wr(base + reg::kRingCtl, 0);
        (void)d.rd(base + reg::kRingCtl);
    }
    return stopped;
}

void ring_emit(Engine& e, uint32_t v) { ring_put(e, v); }

bool ring_begin(Engine& e, uint32_t dwords) {
    if (!e.ok) return false;
    if (e.setup_due) {
        e.setup_due = false;
        if (!e.setup(*e.d)) return false;
    }
    const uint32_t unfenced = (e.tail - e.fenced) & (kRingBytes - 1);
    if (dwords && unfenced >= kMaxUnfenced && !close_fence(e, request_seqno(e))) return false;
    // Commands do not cross the end; room for the fence remains, and for the padding to 8 bytes.
    const uint32_t fence = kFenceDwords + (e.render() && e.d->verx10() == 90 ? 6u : 0u);
    const uint32_t bytes = (dwords + (e.stale_tlb ? invalidate_dwords(e) + 2 : 0u) + fence + 2u) * 4u;
    const uint32_t left = kRingBytes - e.tail;
    if (bytes > kMaxCommand || !make_space(e, left < bytes ? left + bytes : bytes)) return false;
    e.work += dwords != 0;
    if (left < bytes) while (e.tail) ring_put(e, reg::kMiNoop);
    if (e.stale_tlb) emit_invalidate(e);
    return true;
}

bool request_end(Engine& e) {
    emit_fence(e);
    ring_submit(e);
    e.dirty = false;
    return true;
}

uint32_t seqno_done(const Engine& e) {
    cpu_sync(e, e.hws.cpu + reg::kHwsSeqno * 4, 4);
    return abi::le32_to_cpu(*hws(e, reg::kHwsSeqno));
}

bool seqno_passed(const Engine& e, uint32_t seqno) { return static_cast<int32_t>(seqno_done(e) - seqno) >= 0; }

bool engine_wait(Engine& e, uint32_t seqno) {
    if (!e.ok || !close_fence(e, seqno)) return false;
    const auto wait = [&] {
        return e.d->wait_for([&] {
            kick(e);
            return seqno_passed(e, seqno) || e.d->sys.stopping();
        }, kHangLookUs);
    };
    while (!wait())
        if (e.watch.look(*e.d, e.base, e.render(), seqno_done(e), seqno)) return recover(e);
    return seqno_passed(e, seqno);
}

bool engine_poll(Engine& e, uint32_t seqno) {
    if (!e.ok || seqno_passed(e, seqno) || !close_fence(e, seqno)) return true;
    kick(e);
    if (seqno_passed(e, seqno)) return true;
    if (!e.watch.poll(*e.d, e.base, e.render(), seqno_done(e), seqno)) return false;
    (void)recover(e);
    return true;
}

bool engine_idle(Engine& e) { return engine_wait(e, request_seqno(e)); }

bool engines_return(Device& d) {
    Engine* const engines[] = {d.rcs, d.bcs};
    for (Engine* e : engines) {
        if (!e || (!e->ok && !e->lost)) continue;
        if (e->lost ? !restart(*e) : !engine_idle(*e)) return false;
        e->lost = false;
    }
    d.hw_lost = false, d.log("gt: the engines answer again");
    return true;
}

void engine_tlb_invalidate(Device& d) {
    Engine* const engines[] = {d.rcs, d.bcs};
    for (Engine* e : engines) if (e) e->stale_tlb = true;
}

bool request_batch(Engine& e, uint64_t va) {
    if (!ring_begin(e, 3 + invalidate_dwords(e))) return false;
    if (e.render()) emit_invalidate(e); // the render caches hold what earlier batches read
    ring_put(e, reg::kMiBatchStart | reg::kBatchPpgtt);
    ring_put(e, static_cast<uint32_t>(va));
    ring_put(e, static_cast<uint32_t>(va >> 32));
    return request_end(e);
}

bool engine_start(Device& d, Engine& e) {
    e.d = &d;
    const uint32_t pages = e.render() ? d.lrc_pages : 2; // copy engine: PPHWSP and ring context (vol 3)
    if (!sysmem_alloc(d, e.ring, kRingBytes) || !sysmem_alloc(d, e.hws, kPage) || !sysmem_alloc(d, e.lrc, uint64_t{pages} * kPage))
        return d.fail("engine: out of memory");
    const uint32_t id = ++d.ctx_count;
    e.ctx_id = d.icl() ? static_cast<uint32_t>(e.cls) << reg::kIdClassShift | id << reg::kIdSwShift : id;
    e.ok = hw_start(e);
    return e.ok && (!e.setup || e.setup(d)) && engine_idle(e);
}

// The last request of either engine; a reset completes what it took
void fence_hooks(Device& d) {
    d.hw_fence = [](FbDev* self) {
        Device& dv = dev(self);
        return uint64_t{dv.bcs ? request_seqno(*dv.bcs) : 0u} << 32 | (dv.rcs ? request_seqno(*dv.rcs) : 0u);
    };
    d.hw_fence_passed = [](FbDev* self, uint64_t token) {
        Device& dv = dev(self);
        return (!dv.rcs || engine_poll(*dv.rcs, static_cast<uint32_t>(token))) &&
               (!dv.bcs || engine_poll(*dv.bcs, static_cast<uint32_t>(token >> 32))) && !self->hw_lost;
    };
    d.hw_work = [](FbDev* self, uint32_t n, GpuWork& w) {
        Device& dv = dev(self);
        Engine* const engines[] = {dv.rcs, dv.bcs};
        if (n >= sizeof(engines) / sizeof(*engines)) return false;
        Engine* e = engines[n];
        w = e ? GpuWork{e->work, e->seqno + 1, request_seqno(*e), seqno_done(*e)} : GpuWork{};
        return true;
    };
    d.hw_wait_idle = [](FbDev* self) {
        Device& dv = dev(self);
        Engine* const engines[] = {dv.rcs, dv.bcs};
        for (Engine* e : engines) if (e) (void)engine_idle(*e);
    };
    d.hw_rest = [](FbDev* self) {
        Device& dv = dev(self);
        Engine* const engines[] = {dv.rcs, dv.bcs};
        for (Engine* e : engines) if (e && e->ok && !engine_poll(*e, request_seqno(*e))) return false;
        dv.sleep();
        return true;
    };
}

} // namespace fb::gen8
