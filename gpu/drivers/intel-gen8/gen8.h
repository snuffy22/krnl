// Intel Gen8 to Gen11 integrated graphics driver: device state and interfaces of its parts
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/util/range_heap.h"
#include "core/vec.h"
#include "drivers/fb_drv.h"
#include "drivers/intel-common/combo_phy.h"
#include "drivers/intel-common/hang.h"
#include "drivers/common/mode.h"
#include "drivers/intel-common/dp_aux.h"
#include "drivers/intel-common/dp_link.h"
#include "drivers/intel-common/io.h"
#include "core/mem.h"
#include "ids.h"
#include "watermarks.h"
#include "ppgtt.h"
#include "topology.h"

namespace fb::xe::eu {}

namespace fb::gen8 {

namespace eu = xe::eu; // the shader compiler serves all Intel drivers

inline constexpr uint32_t kPage = 4096;

struct Chip {
    uint16_t device = 0;
    Platform platform = Platform::kNone;
    bool listed = false; // in a PRM, else from the ID range of its platform
    const char* name = "";
};

// Driver memory: CPU-cached system pages, or a part of the pool. gtt is the GGTT address, also the PPGTT one.
struct Mem {
    uint8_t* cpu = nullptr;
    uint64_t gtt = 0, size = 0;
    uint32_t handle = 0;
    bool pooled = false;
    explicit operator bool() const { return size != 0; }
};

struct GttRange {
    uint64_t at, end;
};

// Pages of a shared buffer or a BO that the pool had no room for: pool offset, PPGTT only
struct SysMap {
    uint64_t off, size;
    uint8_t* cpu;
    uint32_t handle; // of the driver's own pages, 0 = shared
};

struct Device;
struct Render;
struct Shadow;

enum class EngineClass : uint8_t { kRender = 0, kVideo = 1, kCopy = 3 }; // ICL context ID engine class (vol 2d CONTEXT_DESCRIPTOR)

// Where the commands of a fence start in the ring
struct RingMark {
    uint32_t seqno, at;
};

// An execlists engine running one context in element 0 of the submit port or queue
struct Engine {
    const char* name = "";
    Device* d = nullptr;
    EngineClass cls = EngineClass::kCopy;
    uint32_t base = 0, reset = 0; // reset: its GDRST bit
    Mem ring, lrc, hws;           // hws: global status page with the CSB and the fences
    uint32_t tail = 0, space = 0; // bytes
    uint32_t submitted = 0;       // tail in the context image of the last submission
    uint32_t seqno = 0, fenced = 0;
    gpu::Vec<RingMark> marks;     // of the fences since the space was counted, from first_mark on
    size_t first_mark = 0;
    uint32_t csb_head = 0;        // last CSB entry read
    uint32_t ctx_id = 0;          // context descriptor, upper dword
    uint32_t resets = 0;
    bool pending = false;         // the engine has not taken the last submission yet
    bool active = false;          // the context runs
    bool restore = false;         // the image holds a saved context
    bool dirty = false;           // commands behind the last fence
    bool stale_tlb = false, ok = false, lost = false, setup_due = false;
    bool (*setup)(Device&) = nullptr; // first commands of a new context
    intel::HangWatch watch;
    intel::ResetLog reset_log;
    uint32_t work = 0; // GpuWork::count
    bool render() const { return cls == EngineClass::kRender; }
};

struct Display {
    uint32_t pipe = 0;      // offset of its register block from pipe A, on CHV from MMIO 0
    uint32_t index = 0;     // pipe A, B or C
    uint32_t trans = 0;     // offset of the transcoder from transcoder A
    uint32_t width = 0, height = 0;
    uint32_t stride = 0;    // bytes
    uint32_t active_w = 0, active_h = 0; // timing of the transcoder
    uint32_t max_w = 0, max_h = 0;       // source sizes covered by the linear watermarks
    wm::Plan console{};     // saved before expanding an upscaled eDP source
    bool expanded = false;
    uint32_t refresh = 0;   // Hz, 0 until measured
    uint32_t port = 0;      // DDI A-E driving the transcoder
    uint32_t mode = 0;      // TRANS_DDI_FUNC_CTL mode select
    gpu::Vec<uint8_t> edid; // of the sink, empty if none answered
    intel::AuxCh aux{};     // of a DP sink, ctl 0 if none
    uint8_t dpcd[16]{};     // DP receiver capabilities (DPCD 0x000-0x00f)
    modes::EdidInfo info;   // parsed edid, valid false if none
    modes::ModeTiming timing; // of the transcoder, clock 0 while the firmware's
    intel::DpLink link;     // trained DP link
    uint32_t plane_ctl = 0; // the firmware's plane control, restored after a mode set
    uint16_t lat10[8]{};    // SKL memory latencies in 0.1 us, read once
    bool lat_read = false;
    uint32_t edp_input = 0; // TRANS_DDI_FUNC_CTL_EDP input select of the pipe
    bool pp_read = false, backlight = false; // the firmware's eDP backlight enable
};

// BDW watermarks of one primary plane (BDW vol 11 p.183-191)
struct BdwWm {
    uint32_t pipe = 0;      // WM_PIPE
    uint32_t lp[3]{};       // WM_LP1-3, 0 if disabled
    uint32_t linetime = 0;  // WM_LINETIME
};

struct Device : FbDev, intel::Io {
    Chip chip{};
    Topology topo;
    const PlatformInfo* info_hw = nullptr;
    uint32_t bdf = 0;
    uint32_t pte_base = 0;          // GGTT entries in BAR0
    uint64_t gtt_size = 0;
    uint64_t scratch_bus = 0;       // page behind every unused GGTT and PPGTT entry
    uint32_t pool = 0;              // GGTT address of FbDev::pixels, inside the aperture
    volatile uint8_t* aperture = nullptr;
    uint64_t stolen = 0, stolen_size = 0;
    gpu::RangeHeap gtt_heap;        // GGTT addresses behind the aperture, for the driver's memory
    gpu::RangeHeap va_heap;         // PPGTT addresses above the GGTT, for client pages
    gpu::Vec<SysMap> sys_maps;      // ascending offsets
    Ppgtt ppgtt;
    Engine* rcs = nullptr;
    Engine* bcs = nullptr;
    Engine* vcs = nullptr;
    bool video_requested = false;
    Render* r3d = nullptr;          // 3D pipeline state (pipe hooks)
    bool blt_tiled = false;         // copies from and to Y tiles passed their self-test
    Display disp;
    Shadow *live_tile = nullptr, *armed_tile = nullptr;
    uint64_t tiled_flips = 0;
    uint32_t linear_wm[8]{};
    uint64_t queued = ~0ull;        // pool offset armed for a buffered flip
    uint64_t shown = 0;             // pool offset on the screen
    uint32_t fw_req = 0, fw_ack = 0, fw2_req = 0, fw2_ack = 0; // forcewake: GT (BDW, SKL+ GTI), render or CHV media
    mutable bool awake = false;
    mutable bool rp_active = false;
    mutable uint32_t rp_saved = 0;
    uint32_t ctx_count = 0;         // context IDs handed out
    uint32_t lrc_pages = 0;         // of the render context
    char info[256]{};
    size_t info_len = 0;

    uint32_t verx10() const { return info_hw->verx10; }
    bool gen9() const { return verx10() >= 90; }
    bool icl() const { return verx10() >= 110; }

    [[nodiscard]] uint32_t rd(uint32_t r) const {
        if (r < kGtEndReg && !awake) (void)wake();
        return intel::Io::rd(r);
    }
    void wr(uint32_t r, uint32_t v) const {
        if (r < kGtEndReg && !awake) (void)wake();
        intel::Io::wr(r, v);
    }
    void rmw(uint32_t r, uint32_t clr, uint32_t set) const { wr(r, (rd(r) & ~clr) | set); }
    bool wait(uint32_t r, uint32_t mask, uint32_t val, uint32_t timeout_us) const {
        return wait_for([&] { return (rd(r) & mask) == val; }, timeout_us);
    }
    bool wake() const;  // uncore.cc
    void request_render_clock();
    void sleep() const; // lets the GT power down

    static constexpr uint32_t kGtEndReg = 0x40000;
};

inline Device& dev(FbDev* f) { return static_cast<Device&>(*f); }
inline void wmb() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

// uncore.cc
bool forcewake_init(Device& d);
void status_hooks(Device& d);

// gtt.cc
uint64_t pte(uint64_t bus, bool cached);
bool gtt_init(Device& d, uint32_t ggc, uint64_t bdsm);
bool pool_init(Device& d, uint32_t fb_off, uint32_t fb_bytes, uint64_t aperture, uint64_t ram);
void pat_init(Device& d);
void cache_flush(const uint8_t* p, size_t n);
bool sysmem_alloc(Device& d, Mem& m, uint64_t bytes);
void sysmem_free(Device& d, Mem& m);
void sys_hooks(Device& d);
const SysMap* sys_map_at(const Device& d, uint64_t off);
bool ppgtt_init(Device& d); // mirrors the GGTT entries that exist so far
uint64_t ppgtt_bytes(const Device& d);

// engine.cc
bool engines_stop(Device& d);
bool engine_start(Device& d, Engine& e);
bool ring_begin(Engine& e, uint32_t dwords);
void ring_emit(Engine& e, uint32_t v);
bool request_end(Engine& e);  // closes the commands since ring_begin() with a fence and submits them
bool request_batch(Engine& e, uint64_t va);
bool engines_return(Device& d);
inline bool request_flush(Engine&) { return true; } // request_batch() submits at once
inline uint32_t request_seqno(const Engine& e) { return e.seqno + (e.dirty ? 1u : 0u); }
bool seqno_passed(const Engine& e, uint32_t s);
uint32_t seqno_done(const Engine& e);
bool engine_wait(Engine& e, uint32_t s);
bool engine_poll(Engine& e, uint32_t s);
bool engine_idle(Engine& e);
void engine_tlb_invalidate(Device& d); // before the next request of each engine
void fence_hooks(Device& d);

// blt.cc
bool blt_init(Device& d);

// rcs.cc
bool rcs_init(Device& d); // creates the render engine, its setup runs in each new context

// display.cc
bool display_take(Device& d, uint32_t fb, gpu::Vec<GttRange>& used);
void display_hooks(Device& d);
bool display_restore(Device& d);
void display_edid(Device& d, uint32_t gmbus0, uint32_t pin);
void display_dp(Device& d);
uint32_t chv_ddc_pin(const Device& d);

// display_ddi.cc: BDW, SKL, KBL, CFL and ICL mode set on the firmware's DDI port (ICL: the combo PHY ports)
bool bdw_watermarks(uint64_t sskpd, const modes::ModeTiming& m, uint32_t cdclk_khz, bool one_pipe, BdwWm& out);
uint32_t ddi_max_clock(const Device& d); // kHz, 0 if the transcoder cannot be mode set
bool ddi_modeset(Device& d, const modes::ModeTiming& m);

// display_skl.cc
bool skl_watermarks(const uint16_t lat10[8], const modes::ModeTiming& m, uint32_t alloc, SklWm& out);
bool skl_latencies(Device& d, uint16_t lat10[8]);
void skl_sagv(Device& d, bool on);
bool skl_ddb(const Device& d, bool one_pipe, uint32_t& buf_cfg, uint32_t& alloc);
void skl_wm_write(Device& d, const SklWm& wm, uint32_t buf_cfg, bool one_pipe);
bool skl_power_on(Device& d);
bool skl_io_power_on(Device& d, uint32_t port);
bool skl_dpll_on(Device& d, uint32_t port, uint32_t ctrl1, uint32_t cfgcr1, uint32_t cfgcr2);
void skl_dpll_off(Device& d, uint32_t port);
void skl_buf_trans(Device& d, uint32_t port, bool hdmi);

// display_icl.cc
bool icl_watermarks(const uint16_t lat10[8], const modes::ModeTiming& m, uint32_t alloc, SklWm& out);
bool icl_ddb(const Device& d, bool one_pipe, uint32_t& buf_cfg, uint32_t& cur_cfg, uint32_t& alloc);
void icl_wm_write(Device& d, const SklWm& wm, uint32_t buf_cfg, uint32_t cur_cfg);
bool icl_power_on(Device& d);
void icl_phy_init(Device& d, uint32_t port);
bool icl_aux_power_on(Device& d, uint32_t port);
bool icl_io_power(Device& d, uint32_t port, bool on);
bool icl_dpll_on(Device& d, uint32_t port, const intel::combo::PllState& st);
void icl_dpll_off(Device& d, uint32_t port);
uint32_t icl_ref_khz(const Device& d);
void icl_levels(Device& d, uint32_t port, bool hdmi, uint32_t port_clock, uint32_t lanes, const uint32_t* levels);
bool icl_buf_wait(Device& d, uint32_t port);

// display_chv.cc
bool chv_display_take(Device& d, uint32_t fb, gpu::Vec<GttRange>& used, bool& found);
void chv_display_hooks(Device& d);

// What drivers/intel-common asks for, see its device.h
inline constexpr bool kWideAddr = true;
inline constexpr bool kStencilW = true;     // separate stencil in W tiles (vol 5 Memory Views)
inline constexpr bool kCompute = true;      // whether the driver has emit_compute()
inline constexpr uint32_t kBigPage = kPage; // GGTT entries map 4 KiB
inline constexpr uint32_t kMiBatchEnd = 0xau << 23;
inline uint32_t gfx_ip(const Device& d) { return d.verx10() * 10u; } // graphics IP version x100
inline FbDev& fbdev(Device& d) { return d; }
inline const FbDev& fbdev(const Device& d) { return d; }
inline uint64_t pool_gtt(const Device& d) { return d.pool; }
inline bool pool_has(const Device& d, uint64_t off, uint64_t bytes) {
    if (off <= d.vram_bytes) return bytes <= d.vram_bytes - off;
    const SysMap* m = sys_map_at(d, off);
    return m && bytes <= m->size - (off - m->off);
}
inline volatile uint8_t* pool_cpu(const Device& d, uint64_t off) {
    const SysMap* m = off < d.vram_bytes ? nullptr : sys_map_at(d, off);
    return m ? m->cpu + (off - m->off) : d.aperture + off;
}
inline Mem pool_mem(const Device& d, uint64_t off, uint64_t bytes) { return {nullptr, d.pool + off, bytes, 0, true}; }
inline volatile uint8_t* mem_cpu(const Device& d, const Mem& m) { return m.pooled ? d.aperture + (m.gtt - d.pool) : m.cpu; }
// The driver's own memory is for data the CPU writes; what only the engines use comes from the pool.
inline Mem mem_alloc(Device& d, uint64_t bytes, bool cpu_visible) {
    Mem m;
    if (cpu_visible) (void)sysmem_alloc(d, m, bytes);
    return m;
}
inline Mem sys_alloc(Device& d, uint64_t bytes) { return mem_alloc(d, bytes, true); }
inline void mem_free(Device& d, Mem& m) {
    if (!m.pooled) return sysmem_free(d, m);
    d.vram_give(&d, m.gtt - d.pool, m.size);
    m = Mem{};
}
// Declines a pipe operation with its reason (FbDev::pipe_reason)
inline bool no(const Device& d, const char* why, uint32_t val = FbDev::kPipeNoReasonVal) { return pipe_decline(d, why, val); }
inline bool no_else(const Device& d, const char* why) { return d.pipe_reason ? false : no(d, why); }

} // namespace fb::gen8
