// Host test model of a Gen8 to Gen11 GT: execlists engines that decode and run rings and batches by the PRM layouts
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "drivers/intel-common/ddi.h"
#include "drivers/intel-gen8/gen8.h"
#include "drivers/intel-gen8/lrc.h"
#include "drivers/intel-gen8/regs.h"
#include "sinks.h"

#include <stdio.h>
#include <utility>
#include <vector>

namespace gen8_test {

using namespace fb;
using namespace fb::gen8;
using xe::Card;
using xe::g_card;

#define CHECK(c) ((c) ? (void)0 : (void)(++g_card.errors, printf("%s:%d: %s\n", __FILE__, __LINE__, #c)))

struct ModelEngine {
    uint32_t base = 0, domain = 0;
    bool icl = false;
    uint32_t elsp[4]{}, elsp_n = 0;
    uint64_t lrca = 0;       // of the running or last context
    bool active = false;     // the context runs
    bool queued = false;     // a submission waits for the engine
    bool hung = false;       // executes nothing until a reset
    uint32_t csb_w = 0;      // last CSB entry written
    uint32_t submits = 0, lite = 0, inhibited = 0, commands = 0, blits = 0;
    uint32_t swctrl = 0;     // BCS_SWCTRL, saved with the context
    bool unflushed = false;  // blits since the last MI_FLUSH_DW
};

// Decodes MI, PIPE_CONTROL and blitter commands; anything else counts as an error
struct Model {
    static inline Model* self = nullptr;
    ModelEngine eng[2];
    bool icl = false;
    bool gen9_wa = false;
    bool defer = false;       // the engine takes submissions on the next tick only
    uint32_t failing = 0;     // resets that time out
    uint32_t resets = 0, stray = 0;
    Sinks sinks;

    explicit Model(bool icl_) : icl(icl_) {
        self = this;
        eng[0].base = reg::kRcsBase, eng[0].domain = reg::kGdrstRender;
        eng[1].base = reg::kBcsBase, eng[1].domain = icl ? reg::kGdrstBltIcl : reg::kGdrstBlt;
        for (ModelEngine& e : eng) e.icl = icl;
        g_card.written = [](uint32_t r, uint32_t v) { self->written(r, v); };
        g_card.tick = [] { self->run_queued(), self->frame(); };
        g_card.read = [](uint32_t r, uint32_t& v) { return self->sinks.read(r, v); };
    }
    ~Model() { g_card.written = nullptr, g_card.tick = nullptr, g_card.read = nullptr; }

    static uint32_t& at(uint32_t r) { return g_card.regs[r / 4]; }

    // GGTT and PPGTT translation (vol 5): present bit, address 38:12
    static uint8_t* ggtt(uint64_t a) {
        const uint64_t pte = g_card.regs[(Card::kPteBase + a / 4096 * 8) / 4] | uint64_t{g_card.regs[(Card::kPteBase + a / 4096 * 8) / 4 + 1]} << 32;
        if (!(pte & 1)) return nullptr;
        return g_card.cpu((pte & kPteAddr) | (a & 4095));
    }
    static uint64_t le64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return abi::le64_to_cpu(v); }
    static uint8_t* ppgtt(uint64_t pml4, uint64_t va) {
        uint64_t table = pml4;
        for (int l = 3; l >= 0; --l) {
            const uint8_t* t = g_card.cpu(table);
            if (!t) return nullptr;
            const uint64_t e = le64(t + ((va >> (12 + 9 * l)) & 511) * 8);
            if (!(e & kPteP)) return nullptr;
            table = e & kPteAddr;
        }
        return g_card.cpu(table | (va & 4095));
    }
    static uint32_t rd32(uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return abi::le32_to_cpu(v); }
    static void wr32(uint8_t* p, uint32_t v) { v = abi::cpu_to_le32(v); memcpy(p, &v, 4); }

    ModelEngine* engine(uint32_t r) {
        for (ModelEngine& e : eng) if (r >= e.base && r < e.base + 0x1000) return &e;
        return nullptr;
    }

    void written(uint32_t r, uint32_t v) {
        sinks.written(r, v);
        if (logging) (void)log.push_back({r, v});
        // TRANS_CONF state follows enable, DDI_BUF_CTL idle status follows disable (BDW vol 2c)
        if (r == reg::kPipeConf || r == reg::kPipeConf + reg::kPipeStride || r == reg::kPipeConf + 2 * reg::kPipeStride ||
            r == reg::kPipeConf + reg::kTransEdp)
            at(r) = (v & ~reg::kTransState) | (v & reg::kTransEnable ? reg::kTransState : 0);
        // power well and IO power states follow their requests (BDW vol 2c p.1198, SKL part 2 p.690)
        if (r == reg::kPwrWellCtl2 || r == reg::kPwrWellCtlAux2 || r == reg::kPwrWellCtlDdi2) {
            at(r) = (v & 0xaaaaaaaau) | (v & 0xaaaaaaaau) >> 1;
            if (r == reg::kPwrWellCtl2 && icl) // ICL fuses distribute with each power gate (ICL vol 2c part 1 p.754)
                for (uint32_t n = 1; n <= 4; ++n) at(reg::kFuseStatus) = (at(reg::kFuseStatus) & ~reg::icl_fuse_pg(n)) | (v & reg::icl_pw_req(n) ? reg::icl_fuse_pg(n) : 0);
        }
        for (uint32_t phy = 0; icl && phy < 2; ++phy) { // combo PHY group registers reach all four lanes
            const uint32_t off = r - intel::combo::base(phy);
            if (off >= 0x600 && off < 0x700)
                for (uint32_t ln = 0; ln < 4; ++ln) at(intel::combo::base(phy) + off + 0x200 + ln * 0x100) = v;
        }
        if (r == reg::kDbufCtlS1 || r == reg::kDbufCtlS2) at(r) = (v & ~reg::kDbufState) | (v & reg::kDbufReq ? reg::kDbufState : 0);
        for (uint32_t n = 0; icl && n < 2; ++n) // ICL DPLL power state and lock follow their requests
            if (r == reg::icl_dpll_enable(n))
                at(r) = (v & ~(intel::combo::kPllLock | intel::combo::kPllPowerState)) | (v >> 31 ? intel::combo::kPllLock : 0) |
                        (v & intel::combo::kPllPowerEnable ? intel::combo::kPllPowerState : 0);
        for (uint32_t n = 0; n < 4; ++n) // SKL DPLL lock follows its enable
            if (r == intel::ddi::kSklPllCtl[n])
                at(intel::ddi::kDpllStatus) = (at(intel::ddi::kDpllStatus) & ~intel::ddi::dpll_lock(n)) | (v >> 31 ? intel::ddi::dpll_lock(n) : 0);
        if (r == reg::kPpControl) at(reg::kPpStatus) = v & reg::kPpOn ? reg::kPpStatusOn : 0; // the sequencer at once
        if (r == reg::kPcodeData1) CHECK(v == 0), data1_set = true; // the high operand, never a command
        if (r == reg::kPcodeMailbox && (v & reg::kPcodeBusy)) pcode(v & 0xff);
        if (r >= 0x64000 && r < 0x64500 && (r & 0xff) == 0) at(r) = (v & ~(1u << 7)) | (v & 1u << 31 ? 0 : 1u << 7);
        if (r == reg::kFwMt || r == reg::kFwRender || r == reg::kFwChvRender || r == reg::kFwChvMedia) {
            const uint32_t ack = r == reg::kFwMt ? reg::kFwMtAck : r == reg::kFwRender ? reg::kFwRenderAck : r + 4;
            at(ack) = (at(ack) & ~(v >> 16)) | (v & v >> 16 & 0xffff);
        }
        if (r == reg::kGdrst && v) return gdrst(v);
        if (r == reg::kPipeSrc) src_frame = frames;
        if (r == reg::kPlaneSurf && src_frame != ~0ull) mixed += src_frame != frames, src_frame = ~0ull; // one vblank
        ModelEngine* e = engine(r);
        if (!e) return;
        const uint32_t off = r - e->base;
        if (off == reg::kResetCtl) {
            const uint32_t req = (at(r) & ~(v >> 16)) | (v & v >> 16 & 0xffff);
            at(r) = req & reg::kResetRequest ? req | reg::kResetReady : req & ~reg::kResetReady;
        } else if (off == reg::kMiMode) {
            at(r) = (v & v >> 16 & 0xffff) | reg::kModeIdle;
        } else if (!icl && off == reg::kElsp) {
            e->elsp[e->elsp_n++] = v;
            if (e->elsp_n == 4) e->elsp_n = 0, submit(*e, uint64_t{e->elsp[2]} << 32 | e->elsp[3], e->elsp[0] | e->elsp[1]);
        } else if (icl && off == reg::kElCtrl && v & reg::kElLoad) {
            submit(*e, uint64_t{at(e->base + reg::kElsq + 4)} << 32 | at(e->base + reg::kElsq), 0);
        }
    }

    // GT driver mailbox: memory latencies (SKL vol 12 p.199) and SAGV control (p.198)
    uint32_t lat_sets[2]{};
    int sagv = -1;            // last SAGV request: 0 off, 3 on
    bool data1_set = false;   // since the last command
    void pcode(uint32_t cmd) {
        CHECK(data1_set);
        data1_set = false;
        uint32_t& data0 = at(reg::kPcodeData0);
        if (cmd == reg::kPcodeReadLatency && data0 < 2) data0 = lat_sets[data0];
        else if (cmd == reg::kPcodeSagv) sagv = static_cast<int>(data0), data0 = 1;
        else return void(at(reg::kPcodeMailbox) = 0xff);
        at(reg::kPcodeMailbox) = 0;
    }

    void gdrst(uint32_t v) {
        ++resets;
        if (failing) return void(--failing);
        for (ModelEngine& e : eng)
            if (v & e.domain) {
                CHECK(at(e.base + reg::kResetCtl) & reg::kResetReady); // vol 2c RESET_CTL handshake first
                e.hung = e.active = e.queued = false, e.lrca = 0, e.swctrl = 0;
                at(e.base + reg::kResetCtl) = 0;
                e.csb_w = (e.icl ? reg::kCsbEntriesIcl : reg::kCsbEntries) - 1;
            }
        at(reg::kGdrst) = 0;
    }

    void submit(ModelEngine& e, uint64_t desc, uint32_t element1) {
        CHECK(element1 == 0);                      // one element only
        CHECK(!e.queued);                          // never while the engine has not taken the last one
        CHECK(desc & reg::kDescValid);
        CHECK((desc & (3u << 3)) == reg::kDescLegacy64 && desc & reg::kDescPpgtt);
        CHECK(at(e.base + reg::kRingMode) & (e.icl ? reg::kDisableLegacyIcl : reg::kRunListEnable));
        ++e.submits;
        e.queued = true;
        pending_desc[&e - eng] = desc;
        if (!defer) run_queued();
    }
    uint64_t pending_desc[2]{};

    // 60 Hz on every pipe; the double buffered plane address latches at the frame's start
    static constexpr uint64_t kFrameUs = 16667;
    uint32_t live_flags = 0;
    uint64_t frames = 0, src_frame = ~0ull, mixed = 0;
    bool logging = false;
    std::vector<std::pair<uint32_t, uint32_t>> log; // register writes while logging
    void frame() {
        const uint64_t f = g_card.now / kFrameUs;
        if (f == frames) return;
        frames = f;
        for (uint32_t p = 0; p < 3; ++p) {
            at(reg::kFrameCount + p * reg::kPipeStride) = static_cast<uint32_t>(f);
            at(reg::kFrameStamp + p * reg::kPipeStride) = static_cast<uint32_t>(f * kFrameUs); // start of the frame
            at(reg::kPlaneSurfLive + p * reg::kPipeStride) = at(reg::kPlaneSurf + p * reg::kPipeStride) | live_flags;
        }
    }

    void run_queued() {
        for (ModelEngine& e : eng) if (e.queued) take(e, pending_desc[&e - eng]);
    }

    void csb(ModelEngine& e, uint32_t status, uint32_t id) {
        uint8_t* hws = ggtt(at(e.base + reg::kHwsPga));
        CHECK(hws != nullptr);
        if (!hws) return;
        const uint32_t n = e.icl ? reg::kCsbEntriesIcl : reg::kCsbEntries;
        e.csb_w = (e.csb_w + 1) % n;
        wr32(hws + (reg::kHwsCsb + 2 * e.csb_w) * 4, status);
        wr32(hws + (reg::kHwsCsb + 2 * e.csb_w + 1) * 4, id);
        wr32(hws + (e.icl ? reg::kHwsCsbWriteIcl : reg::kHwsCsbWrite) * 4, e.csb_w);
    }

    void take(ModelEngine& e, uint64_t desc) {
        e.queued = false;
        const uint64_t lrca = desc & 0xfffff000u;
        const bool same = e.active && lrca == e.lrca;
        uint8_t* img = ggtt(lrca + 4096);
        CHECK(img != nullptr);
        if (!img) return;
        const uint32_t ctl = rd32(img + kCtxControl * 4);
        if (!same && ctl & reg::kCtxRestoreInhibit) ++e.inhibited, e.swctrl = 0;
        if (same) ++e.lite;
        e.lrca = lrca;
        csb(e, same ? reg::kCsPreempted | reg::kCsLiteRestore : reg::kCsIdleToActive, static_cast<uint32_t>(desc >> 32));
        e.active = true;
        if (e.hung) return;
        run_ring(e, img);
        csb(e, reg::kCsActiveToIdle | reg::kCsComplete, static_cast<uint32_t>(desc >> 32));
        e.active = false;
    }

    void run_ring(ModelEngine& e, uint8_t* img) {
        const uint32_t start = rd32(img + kCtxStart * 4), ctl = rd32(img + kCtxCtl * 4);
        CHECK(ctl & 1);
        const uint32_t size = (ctl & 0x1ff000) + 4096;
        uint32_t head = rd32(img + kCtxHead * 4) & reg::kHeadAddr;
        const uint32_t tail = rd32(img + kCtxTail * 4);
        CHECK(tail % 8 == 0 && tail < size);
        const uint64_t pml4 = uint64_t{rd32(img + kCtxPdp0Udw * 4)} << 32 | rd32(img + kCtxPdp0Ldw * 4);
        bool null_pc = false, flushed = false;
        constexpr uint32_t caches = reg::kPcRtFlush | reg::kPcDepthCacheFlush | reg::kPcDcFlush;
        while (head != tail) {
            const auto dw = [&](uint32_t i) { return rd32(ggtt(start + (head + 4 * i) % size)); };
            if (gen9_wa && dw(0) == reg::kPipeControl && (dw(1) & reg::kPcVfInvalidate)) CHECK(null_pc);
            if (gen9_wa && dw(0) == reg::kPipeControl && (dw(1) & reg::kPcWriteImm) && !(dw(1) & reg::kPcVfInvalidate)) {
                CHECK(flushed && !(dw(1) & caches));
                CHECK((dw(1) & (reg::kPcCsStall | reg::kPcFlushEnable)) == (reg::kPcCsStall | reg::kPcFlushEnable));
            }
            flushed = dw(0) == reg::kPipeControl && dw(1) == (reg::kPcCsStall | caches);
            null_pc = dw(0) == reg::kPipeControl && !(dw(1) | dw(2) | dw(3) | dw(4) | dw(5));
            const uint32_t n = exec(e, dw, pml4, false);
            if (!n) break;
            head = (head + 4 * n) % size;
        }
        wr32(img + kCtxHead * 4, head); // saved with the context
        at(e.base + reg::kActhd) = start + head;
    }

    void run_batch(ModelEngine& e, uint64_t va, uint64_t pml4) {
        for (uint32_t guard = 0; guard < 1u << 20; ++guard) {
            uint8_t* p = ppgtt(pml4, va);
            CHECK(p != nullptr);
            if (!p) return;
            if (rd32(p) == kMiBatchEnd) return;
            const uint32_t n = exec(e, [&](uint32_t i) { return rd32(ppgtt(pml4, va + 4 * i)); }, pml4, true);
            if (!n) return;
            va += 4 * n;
        }
    }

    static void store(bool gtt, uint64_t pml4, uint64_t a, uint32_t v) {
        uint8_t* p = gtt ? ggtt(a) : ppgtt(pml4, a);
        CHECK(p != nullptr);
        if (p) wr32(p, v);
    }

    // Returns the dwords of the command at dw(0)
    template <class Dw> uint32_t exec(ModelEngine& e, Dw&& dw, uint64_t pml4, bool batch) {
        const uint32_t h = dw(0), type = h >> 29;
        ++e.commands;
        if (type == 0) {
            const uint32_t op = h >> 23 & 0x3f;
            if (op == 0) return 1;
            if (op == 0x26) { // MI_FLUSH_DW, 4 dwords with 32-bit data
                CHECK((h & 0x3f) == 2);
                e.unflushed = false;
                if ((h >> 14 & 3) == 1) store(dw(1) & 4, pml4, (dw(1) & ~7u) | uint64_t{dw(2) & 0xffff} << 32, dw(3));
                return 4;
            }
            if (op == 0x31) { // MI_BATCH_BUFFER_START, 48-bit address
                CHECK((h & 0xff) == 1 && !batch && h & reg::kBatchPpgtt);
                run_batch(e, dw(1) | uint64_t{dw(2) & 0xffff} << 32, pml4);
                return 3;
            }
            if (op == 0x0a) return CHECK(batch), 1;
            if (op == 0x22) return lri(e, dw);
            return CHECK(!"MI command"), 0;
        }
        if (type == 3 && (h >> 16) == (reg::kPipeControl >> 16)) {
            CHECK((h & 0xff) == 4);
            const uint32_t f = dw(1);
            if (f & reg::kPcWriteImm) CHECK(f & reg::kPcCsStall), store(f & reg::kPcGgtt, pml4, (dw(2) & ~3u) | uint64_t{dw(3)} << 32, dw(4));
            return 6;
        }
        if (type == 2) return blit(e, dw, pml4);
        return CHECK(!"command type"), 0;
    }

    // MI_LOAD_REGISTER_IMM; BCS_SWCTRL is masked and may change its Y tile bits only after a flush (vol 2c)
    template <class Dw> uint32_t lri(ModelEngine& e, Dw&& dw) {
        const uint32_t h = dw(0), len = (h & 0xff) + 2;
        CHECK(len % 2 == 1 && !(h & 0xf00));
        for (uint32_t i = 1; i + 1 < len; i += 2) {
            const uint32_t r = dw(i) & 0x7ffffc, v = dw(i + 1);
            CHECK(!(dw(i) >> 18)); // bits 22:18 of the offset (vol 2b MI_LOAD_REGISTER_IMM)
            if (r != reg::kBcsSwctrl) { at(r) = v; continue; }
            CHECK(e.base == reg::kBcsBase);
            const uint32_t now = (e.swctrl & ~(v >> 16)) | (v & v >> 16 & 0xffff);
            CHECK(!((now ^ e.swctrl) & 3) || !e.unflushed);
            e.swctrl = now;
        }
        return len;
    }

    struct Rect { uint32_t x1, y1, x2, y2; };
    static Rect rect(uint32_t a, uint32_t b) { return {a & 0xffff, a >> 16, b & 0xffff, b >> 16}; }
    static uint32_t bpp(uint32_t br13) { const uint32_t d = br13 >> 24 & 3; return d == 3 ? 4 : d ? 2 : 1; }

    // Y-major tiles of 128 bytes by 32 rows in columns of 16 bytes (vol 5 Tiling Algorithm, TiledOffsetY)
    static uint64_t tile_y(uint64_t pitch, uint32_t x, uint32_t y) {
        return y / 32 * pitch * 32 + x / 128 * 4096 + x % 128 / 16 * 512 + y % 32 * 16 + x % 16;
    }

    // A blit operand: linear with a signed pitch in bytes, or with the tiling bit Y tiles by BCS_SWCTRL and a pitch in
    // dwords; X tiles are not modelled, and the driver never has the Y bit on for a linear operand.
    struct Operand {
        uint64_t base;
        int64_t pitch;
        bool tiled;
    };
    static Operand operand(const ModelEngine& e, uint64_t base, uint32_t pitch, bool tiled, uint32_t y_bit) {
        CHECK(!tiled == !(e.swctrl & y_bit));
        if (!tiled) return CHECK(base % 64 == 0), Operand{base, static_cast<int16_t>(pitch & 0xffff), false};
        const uint32_t bytes = (pitch & 0xffff) * 4;
        CHECK(base % 4096 == 0 && bytes % 128 == 0 && !(pitch & 0x8000)); // vol 2b XY_SRC_COPY_BLT
        return {base, bytes, true};
    }

    template <class Dw> uint32_t blit(ModelEngine& e, Dw&& dw, uint64_t pml4) {
        const uint32_t h = dw(0), op = h >> 22 & 0x7f, len = (h & 0xff) + 2, br13 = dw(1), bytes = bpp(br13);
        const Rect r = rect(dw(2), dw(3));
        const Operand to = operand(e, dw(4) | uint64_t{dw(5) & 0xffff} << 32, br13, h & reg::kBltDstTiled, reg::kSwctrlTileYDst);
        CHECK(r.x2 > r.x1 && r.y2 > r.y1 && r.x2 <= 0x7fff && r.y2 <= 0x7fff);
        CHECK(bytes != 4 || (h >> 20 & 3) == 3);                  // all channels at 32 bpp
        ++e.blits;
        e.unflushed = true;
        const auto px = [&](const Operand& s, uint32_t x, uint32_t y) {
            return ppgtt(pml4, s.base + (s.tiled ? tile_y(s.pitch, x * bytes, y) : s.pitch * y + uint64_t{x} * bytes));
        };
        const auto put = [&](uint8_t* q, uint32_t v) { CHECK(q != nullptr); if (q) memcpy(q, &v, bytes); };
        if (op == 0x50) { // XY_COLOR_BLT
            CHECK(len == 7 && (br13 >> 16 & 0xff) == 0xf0);
            for (uint32_t y = r.y1; y < r.y2; ++y)
                for (uint32_t x = r.x1; x < r.x2; ++x) put(px(to, x, y), dw(6));
            return len;
        }
        if (op == 0x53) { // XY_SRC_COPY_BLT: whole source first, as overlapping copies come out
            CHECK(len == 10 && (br13 >> 16 & 0xff) == 0xcc);
            const uint32_t sx = dw(6) & 0xffff, sy = dw(6) >> 16, w = r.x2 - r.x1, ht = r.y2 - r.y1;
            const Operand from = operand(e, dw(8) | uint64_t{dw(9) & 0xffff} << 32, dw(7), h & reg::kBltSrcTiled, reg::kSwctrlTileYSrc);
            CHECK(sx + w <= 0x7fff && sy + ht <= 0x7fff);
            if (from.base == to.base && (to.tiled || from.tiled)) // the driver keeps rectangles in Y tiles apart
                CHECK(sx + w <= r.x1 || r.x2 <= sx || sy + ht <= r.y1 || r.y2 <= sy);
            if (from.base == to.base && !to.tiled) CHECK(to.pitch % 64 == 0); // vol 10 BLT Programming Restrictions
            std::vector<uint32_t> tmp;
            for (uint32_t y = 0; y < ht; ++y)
                for (uint32_t x = 0; x < w; ++x) {
                    uint32_t v = 0;
                    if (uint8_t* q = px(from, sx + x, sy + y)) memcpy(&v, q, bytes);
                    else CHECK(!"source page");
                    tmp.push_back(v);
                }
            size_t i = 0;
            for (uint32_t y = r.y1; y < r.y2; ++y)
                for (uint32_t x = r.x1; x < r.x2; ++x) put(px(to, x, y), tmp[i++]);
            return len;
        }
        if (op == 0x71) { // XY_MONO_SRC_COPY_IMMEDIATE_BLT: rows padded to 16 bits, leftmost pixel in bit 7
            const uint32_t dwl = len - 8, w = r.x2 - r.x1, row = ((w + 7) / 8 + 1) & ~1u;
            CHECK(dwl % 2 == 0 && dwl * 4 >= row * (r.y2 - r.y1) && !to.tiled);
            for (uint32_t y = 0; y < r.y2 - r.y1; ++y)
                for (uint32_t x = 0; x < w; ++x) {
                    const uint32_t b = y * row + x / 8, byte = dw(8 + b / 4) >> 8 * (b % 4) & 0xff;
                    put(px(to, r.x1 + x, r.y1 + y), byte >> (7 - x % 8) & 1 ? dw(7) : dw(6));
                }
            return len;
        }
        return CHECK(!"blitter opcode"), 0;
    }
};

} // namespace gen8_test
