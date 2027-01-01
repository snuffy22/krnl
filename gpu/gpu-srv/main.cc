// gpu-srv: core globals, IPC loop, and entry point
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/modinfo.h"
#include "common/brightness.h"
#include "common/cmdline.h"
#include "common/pci_client.h"
#include "common/pm_hook.h"
#include "common/read_all.h"
#include "pnv_profile.h"
#include "srv_internal.h"
#include "audio_node.h"
#include "video/decode.h"
#include "drivers/common/tnl.h"

KRNL_MOD_NAME("gpu-srv");
KRNL_MOD_ROLE("gpu");
KRNL_MATCH_PCI_CLASS("03:*");
KRNL_MATCH_DT("img,img-bxm-4-64");
KRNL_MATCH_DT("rockchip,rk3326-vop");
KRNL_MATCH_DT("allwinner,sun50i-a64-de2");
KRNL_MATCH_DT("brcm,bcm2711-vc5");
KRNL_MATCH_DT("sunxi-de2");
KRNL_MATCH_DT("rk-vop");
KRNL_MATCH_DT("bcm-vc4-disp");
KRNL_MATCH_DT("apple,dcp");
KRNL_MATCH_DT("apple,t8122-dcp");
KRNL_MATCH_DT("apple,t8132-dcp");
KRNL_MATCH_DT("apple,t8142-dcp");
KRNL_MATCH_DT("apple,dcpext");
KRNL_MATCH_DT("apple,t8122-dcpext");
KRNL_MATCH_DT("apple,t8132-dcpext");
KRNL_MATCH_DT("apple,t8142-dcpext");
KRNL_MATCH_DT("apple,agx-t8103");
KRNL_MATCH_DT("apple,agx-t6000");
KRNL_MATCH_DT("apple,agx-t6001");
KRNL_MATCH_DT("apple,agx-t6002");
KRNL_MATCH_DT("apple,agx-t8112");
KRNL_MATCH_DT("apple,agx-t6020");
KRNL_MATCH_DT("apple,agx-t6021");
KRNL_MATCH_DT("apple,agx-t6022");
KRNL_MATCH_DT("apple,agx-t8122");
KRNL_MATCH_DT("apple,agx-t6030");
KRNL_MATCH_DT("apple,agx-t6031");
KRNL_MATCH_DT("apple,agx-t6034");
KRNL_MATCH_DT("apple,agx-t8132");
KRNL_MATCH_DT("apple,agx-t6040");
KRNL_MATCH_DT("apple,agx-t6041");
KRNL_MATCH_DT("apple,agx-t8142");
KRNL_MATCH_DT("apple,agx-t6050");
KRNL_MATCH_DT("apple,agx-t6051");
namespace fb::i915 {
bool pineview_options(FbDev*, bool, bool, bool);
extern bool pnv_upload;
bool pineview_latch_pending();
extern uintptr_t idle_pc[16];
extern uint64_t idle_ticks[16], idle_calls[16];
}

namespace gpusrv_int {

BufferedFlip g_flip{}, g_mailbox{};



usr::ShmVaMap g_shm; // Mapping::owner = client pid
gpusrv::SharedBufs g_shared;

void unmap_client_shm_id(abi::IoRing& ring, uint32_t shm_id) {
    if (g_shm.find(shm_id) == 0 || shm_used_by_gem_bo(shm_id)) return;
    g_shm.unmap(ring, shm_id);
}

void release_client_shms(abi::IoRing& ring, uint32_t pid) {
    if (pid == 0u) return;
    for (size_t i = g_shm.size(); i-- > 0;) {
        if (g_shm[i].val.owner == pid) unmap_client_shm_id(ring, g_shm[i].id);
    }
}

char* map_client_shm(abi::IoRing& ring, uint32_t shm_id, uint32_t client_pid) {
    if (g_shared.has(shm_id)) return nullptr; // for the GPU, not for requests
    const usr::ShmVaMap::Mapping* e = g_shm.entry(shm_id);
    if (e && client_pid != 0u && e->owner != 0u && e->owner != client_pid && !shm_used_by_gem_bo(shm_id)) {
        // Stale mapping from an exited client whose shm_id was recycled by the kernel.
        unmap_client_shm_id(ring, shm_id);
    }
    char* va = g_shm.map(ring, shm_id, abi::kDrmShmWindowMax);
    if (!va) return nullptr;
    usr::ShmVaMap::Mapping* m = g_shm.entry(shm_id);
    if (m->owner == 0u) m->owner = client_pid;
    return va;
}

bool starts_with(const char* s, size_t len, const char* pre) {
    size_t i = 0;
    while (pre[i] != '\0') {
        if (i >= len || s[i] != pre[i]) return false;
        ++i;
    }
    return true;
}

uint32_t parse_dec(const char* s, size_t len, size_t* pos) {
    while (*pos < len && s[*pos] == ' ') ++(*pos);
    uint32_t v = 0;
    while (*pos < len && s[*pos] >= '0' && s[*pos] <= '9') {
        v = v * 10u + static_cast<uint32_t>(s[*pos] - '0');
        ++(*pos);
    }
    return v;
}

uint32_t parse_hex32(const char* s, size_t len, size_t* pos) {
    while (*pos < len && s[*pos] == ' ') ++(*pos);
    if (*pos + 1 < len && s[*pos] == '0' && (s[*pos + 1] == 'x' || s[*pos + 1] == 'X')) *pos += 2;
    uint32_t v = 0;
    while (*pos < len) {
        const char c = s[*pos];
        uint32_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + c - 'A');
        else break;
        v = (v << 4) | d;
        ++(*pos);
    }
    return v;
}

// Software rendering into VRAM must not race engine work still queued on the same memory.
void cpu_sync(fb::FbDev* dev, bool vram) {
    if (vram && dev) gpusrv::gpu_wait_idle(dev);
}

gpusrv::BoView screen_view(fb::FbDev* dev) {
    gpusrv::BoView v;
    v.cpu = reinterpret_cast<uint8_t*>(const_cast<uint32_t*>(dev->pixels));
    v.in_vram = dev->hw_present, v.size = dev->fb_bytes;
    v.width = dev->width, v.height = dev->height, v.pitch = dev->pitch, v.bpp = dev->bpp;
    v.flags = abi::kGemFlagScanout, v.fmt = dev->fmt, v.tex_fmt = legacy_tex_fmt(dev->fmt);
    return v;
}

void fb_fill_rect(fb::FbDev* dev, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb) {
    if (!dev || !dev->pixels) return;
    (void)gpusrv::fill_2d(dev, screen_view(dev), x, y, w, h, rgb);
    if (dev->hw_flush && !dev->hw_lost) dev->hw_flush(dev);
}

void fb_scroll_up(fb::FbDev* dev, uint32_t dy, uint32_t rgb) {
    if (!dev || !dev->pixels || dy == 0) return;
    if (dy < dev->height) (void)gpusrv::blit_2d(dev, screen_view(dev), screen_view(dev), 0, 0, 0, dy, dev->width, dev->height - dy);
    fb_fill_rect(dev, 0, dy < dev->height ? dev->height - dy : 0, dev->width, dy, rgb);
}

// Resolved vertex and sampler bindings also hold the version. Invalidate them
// before handing a mutable view to the caller, even on a partial write.
void revoke_read_version(GemBo& bo) {
    if (!bo.read_version) return;
    bo.read_version = 0;
    gpusrv::pipe_bo_invalidated();
}
constinit gpu::RangeHeap g_vram_heap; // [fb_bytes, vram_total): offscreen VRAM
// Prefer the upper range to leave low addresses for resources with narrower addressing.
constinit gpu::RangeHeap g_high[2];
bool g_high_ready = false;
uint64_t g_high_bytes = 0, g_above4g_bytes = 0;
gpu::Vec<Retiring> g_retiring;
gpu::Vec<Placed> g_placed;
// Rings the driver gave up (FbDev::hw_lost) since the start, and whether it has none now as far as the server noticed
uint32_t g_epoch = 0u;
bool g_lost = false;
constinit gpu::RangeHeap g_slab_heap;
uint64_t g_vram_heap_end = 0; // heap covers [fb_bytes, end); grows when a driver attaches more VRAM
uint32_t g_tex_serial = 0;

constinit gpu::Vec<GemBo> g_gem_bos; // grows with the live BO count; freed slots are reused
constinit gpusrv::BoIndex g_gem_index; // handle to g_gem_bos slot of the live BOs

GemBo* gem_find(uint32_t handle) {
    const size_t i = g_gem_index.find(handle);
    return i < g_gem_bos.size() && g_gem_bos[i].used && g_gem_bos[i].handle == handle ? &g_gem_bos[i] : nullptr;
}

// Console messages; values are appended as decimals after each label.
void cons_log(abi::IoRing& ring, const char* msg, const char* const* labels,
              const uint64_t* vals, size_t nv, const char* tail) {
    gpu::Vec<char> m;
    auto app = [&](const char* t) { while (t && *t) (void)m.push(*t++); };
    app("[gpu-srv] "), app(msg);
    for (size_t i = 0; i < nv; ++i) {
        char tmp[24]{};
        const size_t n = usr::append_uint(tmp, 0, vals[i]);
        app(labels[i]), (void)m.append(tmp, n);
    }
    app(tail), (void)m.push('\n');
    if (m.failed()) return;
    const int32_t fd = usr::p9_open(ring, "/dev/cons", abi::kOpenWrite);
    if (fd < 0) return;
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd),
                                       reinterpret_cast<uintptr_t>(m.data()), static_cast<uint32_t>(m.size()), 0, 0));
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 0));
}

void warn_bo_alloc(abi::IoRing& ring, const char* what, uint64_t bytes) {
    uint64_t nbo = 0, vram = 0, sys = 0;
    for (const GemBo& bo : g_gem_bos) {
        if (!bo.used) continue;
        ++nbo;
        (bo.in_vram && !bo.sys ? vram : sys) += bo.alloc_sz;
    }
    static constexpr const char* kL[] = {" bytes=", " bos=", " vram_kib=", " sys_kib="};
    const uint64_t v[] = {bytes, nbo, vram >> 10, sys >> 10};
    cons_log(ring, what, kL, v, 4);
}
gpu::Vec<DrmClientCtx*> g_drm_clients; // open files; their addresses stay, the work log holds their losses
gpu::Vec<uint32_t> g_fb_writers;
uint32_t g_next_fid = 1u;

bool shm_used_by_gem_bo(uint32_t shm_id) {
    if (shm_id == 0u) return false;
    for (size_t i = 0; i < g_gem_bos.size(); ++i) {
        if (g_gem_bos[i].used && g_gem_bos[i].shm_id == shm_id) return true;
    }
    return false;
}
uint32_t     g_next_gem_handle = 1u, g_active_crtc_handle = abi::kDrmHandleScanout,
             g_drm_fence_seq = 0u, g_drm_master_pid = 0u;
gpu::Vec<CrtcBinding> g_crtcs;

static void ensure_crtcs(fb::FbDev* dev) {
    const uint32_t n = crtc_count(dev);
    if (g_crtcs.size() < n) (void)g_crtcs.resize(n);
}

uint32_t crtc_count(fb::FbDev* dev) {
    if (!dev) return 0u;
    const uint32_t n = dev->hw_crtc_count ? dev->hw_crtc_count(dev) : 1u;
    return n ? n : 1u;
}

bool crtc_info(fb::FbDev* dev, uint32_t crtc, abi::DrmCrtcInfo& out) {
    out = {};
    const uint32_t n = crtc_count(dev);
    if (!dev || crtc >= n) return false;
    ensure_crtcs(dev);
    if (dev->hw_crtc_info) {
        fb::CrtcState st{};
        if (!dev->hw_crtc_info(dev, crtc, st)) return false;
        out.id = st.id, out.flags = st.flags;
        out.width = st.width, out.height = st.height, out.pitch = st.pitch, out.bpp = st.bpp, out.refresh_hz = st.refresh_hz;
        out.preferred_w = st.preferred_w, out.preferred_h = st.preferred_h;
        out.connector = static_cast<uint8_t>(st.connector);
        __builtin_memcpy(out.name, st.name, sizeof(out.name));
    } else {
        out.id = 0u;
        out.flags = abi::kCrtcFlagConnected | (dev->width && dev->height ? abi::kCrtcFlagEnabled : 0u) |
                    abi::kCrtcFlagPrimary | (dev->hw_set_mode ? abi::kCrtcFlagModeset : 0u);
        out.width = dev->width, out.height = dev->height, out.pitch = dev->pitch, out.bpp = dev->bpp, out.refresh_hz = 60u;
        out.preferred_w = dev->width, out.preferred_h = dev->height;
        out.connector = static_cast<uint8_t>(abi::ConnectorKind::kUnknown);
        __builtin_memcpy(out.name, "DISP-0", 7);
    }
    if (crtc == 0u) {
        out.handle = g_active_crtc_handle;
    } else if (crtc < g_crtcs.size()) {
        out.handle = g_crtcs[crtc].handle;
        out.x = g_crtcs[crtc].x, out.y = g_crtcs[crtc].y;
        if (g_crtcs[crtc].clone && (out.flags & abi::kCrtcFlagEnabled)) out.flags |= abi::kCrtcFlagClone;
    }
    return true;
}

bool crtc_set_secondary(fb::FbDev* dev, uint32_t crtc, uint32_t w, uint32_t h, uint32_t depth,
                        uint32_t handle, uint32_t x, uint32_t y, uint32_t pitch, uint32_t vram_off, bool clone) {
    if (!dev || crtc == 0u || crtc >= crtc_count(dev) || !dev->hw_crtc_set_mode) return false;
    ensure_crtcs(dev);
    if (!dev->hw_crtc_set_mode(dev, crtc, w, h, depth, pitch, vram_off)) return false;
    if (crtc < g_crtcs.size()) {
        const bool enabled = w != 0u && h != 0u;
        g_crtcs[crtc].handle = enabled ? handle : 0u;
        g_crtcs[crtc].x = enabled ? x : 0u;
        g_crtcs[crtc].y = enabled ? y : 0u;
        g_crtcs[crtc].scanout_off = enabled ? vram_off : 0u;
        g_crtcs[crtc].pitch = enabled ? pitch : 0u;
        g_crtcs[crtc].clone = enabled && clone;
    }
    return true;
}

void crtc_sync_clones(fb::FbDev* dev, uint32_t vram_off, uint32_t pitch, bool vsync) {
    if (!dev || !dev->hw_crtc_set_scanout) return;
    const uint32_t bpp_bytes = dev->bpp >= 8u ? dev->bpp / 8u : 4u;
    const uint32_t p = pitch ? pitch : dev->pitch;
    for (uint32_t i = 1u; i < g_crtcs.size(); ++i) {
        if (!g_crtcs[i].clone) continue;
        const uint32_t off = vram_off + g_crtcs[i].y * p + g_crtcs[i].x * bpp_bytes;
        if (dev->hw_crtc_set_scanout(dev, i, off, p, vsync)) g_crtcs[i].scanout_off = off, g_crtcs[i].pitch = p;
    }
}

void crtc_unbind_bo(fb::FbDev* dev, uint32_t handle) {
    if (!dev || !handle) return;
    for (uint32_t i = 1u; i < g_crtcs.size(); ++i) {
        if (g_crtcs[i].handle != handle) continue;
        g_crtcs[i].handle = 0u, g_crtcs[i].x = 0u, g_crtcs[i].y = 0u;
        if (dev->hw_crtc_set_scanout && dev->hw_crtc_set_scanout(dev, i, g_scanout, dev->pitch, false)) {
            g_crtcs[i].scanout_off = g_scanout, g_crtcs[i].pitch = dev->pitch, g_crtcs[i].clone = true;
        } else if (dev->hw_crtc_set_mode) {
            (void)dev->hw_crtc_set_mode(dev, i, 0u, 0u, 0u, 0u, 0u);
            g_crtcs[i].scanout_off = 0u, g_crtcs[i].pitch = 0u, g_crtcs[i].clone = false;
        }
    }
}
// Heap bytes of open BOs (VRAM, system memory) and their highest values since the start, for /dev/fb0/ctl
uint64_t g_bo_bytes[2], g_bo_peak[2];

void bo_account(const GemBo& bo, bool add) {
    if (bo.high) {
        const uint64_t delta = add ? bo.alloc_sz : -bo.alloc_sz;
        g_high_bytes += delta;
        if (bo.vram_off >= kFourGiB) g_above4g_bytes += delta;
    }
    const size_t k = bo.in_vram && !bo.sys ? 0u : 1u;
    if (!add) return void(g_bo_bytes[k] -= bo.alloc_sz);
    if ((g_bo_bytes[k] += bo.alloc_sz) > g_bo_peak[k]) g_bo_peak[k] = g_bo_bytes[k];
}

bool can_access_scanout(uint32_t pid, uint16_t uid, bool claim_if_none) {
    if (claim_if_none && g_drm_master_pid == 0u && pid != 0u) g_drm_master_pid = pid;
    if (uid == 0u) return true;
    return g_drm_master_pid != 0u && pid == g_drm_master_pid;
}

uint64_t g_shown_turn = 0u; // counts surfaces that came onto the screen

void note_shown(DrmClientCtx& c, uint32_t handle) {
    g_active_crtc_handle = c.shown = handle;
    c.shown_turn = ++g_shown_turn;
}

bool bo_accessible(const GemBo& bo, gpusrv::FileId file) {
    if (file.fid == 0u) return false;
    if (bo.owner_alive && bo.owner == file) return true;
    for (uint8_t i = 0; i < bo.importer_count; ++i)
        if (bo.importers[i] == file) return true;
    return false;
}

size_t shm_lower(const gpu::Vec<uint32_t>& v, uint32_t id) {
    size_t lo = 0, hi = v.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        if (v[mid] < id) lo = mid + 1u; else hi = mid;
    }
    return lo;
}

bool client_can_use_shm(const DrmClientCtx& cctx, uint32_t shm_id) {
    const size_t i = shm_lower(cctx.allowed_shms, shm_id);
    return shm_id > 0u && i < cctx.allowed_shms.size() && cctx.allowed_shms[i] == shm_id;
}

// Client memory of a request, need bytes at cs_shm_off; avail is all from there to the object's end.
// nullptr leaves the reason in status.
uint8_t* client_data(abi::IoRing& ring, const DrmClientCtx& cctx, const abi::DrmReq& req, uint64_t need, int32_t& status,
                     uint64_t* avail) {
    status = abi::kErrInval;
    if (!req.cs_shm_id) return nullptr;
    if (!client_can_use_shm(cctx, req.cs_shm_id)) return status = abi::kErrPerm, nullptr;
    char* base = map_client_shm(ring, req.cs_shm_id);
    const uint64_t size = base ? g_shm.entry(req.cs_shm_id)->size : 0u;
    // Replies are written in words: an aligned window keeps strict-alignment CPUs from trapping on them.
    if (!base || req.cs_shm_off > size || need > size - req.cs_shm_off || (req.cs_shm_off & 7u)) return nullptr;
    if (avail) *avail = size - req.cs_shm_off;
    status = 0;
    return reinterpret_cast<uint8_t*>(base) + req.cs_shm_off;
}

void allow_client_shm(DrmClientCtx& cctx, uint32_t shm_id) {
    if (shm_id == 0u || client_can_use_shm(cctx, shm_id) || !cctx.allowed_shms.push(shm_id)) return;
    for (size_t i = cctx.allowed_shms.size() - 1u; i > 0 && cctx.allowed_shms[i - 1u] > shm_id; --i) {
        cctx.allowed_shms[i] = cctx.allowed_shms[i - 1u];
        cctx.allowed_shms[i - 1u] = shm_id;
    }
}

size_t vram_total(const fb::FbDev* dev) {
    size_t v = dev->vram_bytes ? dev->vram_bytes : dev->fb_bytes;
    if (dev->hw_cursor && v > 16384u) v -= 16384u;
    return v;
}

gpusrv::WorkLog g_work;
gpusrv::Offenders g_offenders;
gpusrv::Pace g_pace;
abi::IoRing* g_ring = nullptr; // the server's ring, for reads outside the request handlers' arguments

DrmClientCtx* find_drm_file(gpusrv::FileId file) {
    for (DrmClientCtx* c : g_drm_clients)
        if (c->file == file) return c;
    return nullptr;
}

// Whether an open still serves the process, as its opener or as a user (a fork that inherited it): until then its
// mappings stay, open files keep their ids in allowed_shms
bool has_drm_file(uint32_t pid) {
    for (const DrmClientCtx* c : g_drm_clients) {
        if (c->client_pid == pid) return true;
        for (uint32_t u : c->users)
            if (u == pid) return true;
    }
    return false;
}

// Guilty resets of a process: of its open files and of those it closed
uint32_t process_guilty(uint32_t pid) {
    uint32_t n = g_offenders.guilty(pid);
    for (const DrmClientCtx* c : g_drm_clients) n += c->client_pid == pid ? c->losses.guilty : 0u;
    return n;
}
bool process_refused(uint32_t pid) { return process_guilty(pid) >= gpusrv::kMaxGuilty; }
// Its GPU is gone: the driver has no ring, or had none since the file was opened
bool file_lost(const fb::FbDev* dev, const DrmClientCtx& c) { return dev->hw_lost || c.epoch != g_epoch; }

// kOpen: a new file, answered with its fid (> 0) or an error
int32_t open_drm_file(uint32_t pid, uint16_t uid) {
    uint32_t fid = g_next_fid;
    while (fid == 0u || fid > 0x7fffffffu || find_drm_file({fid})) fid = fid > 0x7fffffffu ? 1u : fid + 1u;
    DrmClientCtx* c = usr::make<DrmClientCtx>();
    if (!c || !g_drm_clients.push(c)) return usr::destroy(c), abi::kErrNoMem;
    g_next_fid = fid + 1u;
    c->file = {fid}, c->client_pid = pid, c->client_uid = uid, c->epoch = g_epoch;
    if (g_drm_master_pid == 0u && pid != 0u) g_drm_master_pid = pid;
    return static_cast<int32_t>(fid);
}

// The file of a request; it also counts the sender as a user. nullptr leaves the reason in status.
DrmClientCtx* drm_file_of(const abi::IpcMsg& msg, int32_t& status) {
    DrmClientCtx* c = find_drm_file({msg.fid});
    status = abi::kErrReset; // a file of the server before this one: its objects are gone
    if (!c) return nullptr;
    bool known = msg.client_id == c->client_pid;
    for (uint32_t u : c->users) known |= u == msg.client_id;
    status = abi::kErrNoMem; // unknown users would lose their mappings while they still use the file
    if (!known && !c->users.push(msg.client_id)) return nullptr;
    c->client_uid = msg.client_uid;
    return c;
}

uint64_t g_flips, g_copies, g_raster_copies, g_buffered, g_flip_waits, g_cs_reads; // presented and queued images
uint64_t g_overlap, g_two_frames;
uint64_t g_dropped = 0;

bool mailbox_supported(const fb::FbDev* dev) {
    return (dev->hw_queue_scanout || (dev->color_queue && dev->hw_set_scanout)) && (dev->scanout_count >= 4 || dev->hw_scanout_frame || dev->scanout_mailbox);
}

bool flip_pending(fb::FbDev* dev) {
    if (g_flip.padded) return fb::i915::pineview_latch_pending();
    return g_flip.fence ? !dev->hw_fence_passed(dev, g_flip.fence) : dev->hw_scanout_pending(dev);
}
uint32_t g_scanout;         // video memory offset the display reads
uint32_t g_scanout_pitch;   // of a surface in the driver's layout, 0: the screen's
bool g_tile_scanout = false, g_tile_rt = true; // new colour buffers of clients that flip, or only draw, get the driver's layout
bool g_tile_tex = true;                        // new typed textures get it, where FbDev::linear_tex leaves the choice

bool has_color_layout(const fb::FbDev* dev) {
    return (dev->pipe_draw || dev->draw_tris) && dev->color_layout && dev->color_show && dev->color_cpu_begin && dev->color_cpu_end;
}

// The driver's layout of a colour buffer for its uses; false: linear rows
bool color_layout(fb::FbDev* dev, abi::Fmt2d fmt, uint32_t w, uint32_t h, uint32_t use, fb::ColorSurf& s) {
    s = {};
    if (!(use & abi::kTexUseTarget) || !(use & abi::kTexUseScanout ? g_tile_scanout : g_tile_rt) || !has_color_layout(dev)) return false;
    s.fmt = gpu::fmt2d_color(fmt), s.width = w, s.height = h, s.use = use;
    const bool ok = dev->color_layout(dev, s) && s.tiling && s.pitch && s.bytes && s.bytes <= kMaxBoBytes && !(s.align & (s.align - 1));
    if (!ok) s = {};
    return ok;
}

bool sys_take(abi::IoRing& ring, fb::FbDev* dev, uint64_t bytes, uint64_t& off, uint8_t*& cpu) {
    if (!dev->hw_sys_take) return false;
    if (dev->hw_sys_take(dev, bytes, off, cpu)) return true;
    static constexpr const char* kL[] = {" bytes=", " sys_used="};
    const uint64_t v[] = {bytes, dev->sys_used};
    static bool warned = false;
    if (!warned) warned = true, cons_log(ring, "no system pages for a BO:", kL, v, 2);
    return false;
}

// System pages for a colour BO that video memory has no room for. No plane reads them, so the layout is that of a target only.
bool color_sys_take(abi::IoRing& ring, fb::FbDev* dev, abi::Fmt2d fmt, uint32_t w, uint32_t h, uint32_t use, fb::ColorSurf& s, uint64_t& off) {
    uint8_t* cpu = nullptr;
    if (!color_layout(dev, fmt, w, h, use & ~abi::kTexUseScanout, s) || !sys_take(ring, dev, (s.bytes + 4095u) & ~uint64_t{4095}, off, cpu))
        return false;
    if (!(off & (s.align - 1u))) return true;
    return dev->hw_sys_give(dev, off), false;
}

bool set_scanout(fb::FbDev* dev, uint64_t at, bool vsync) {
    if (dev->pipe_finish_present && !dev->pipe_finish_present(dev)) return false;
    const uint32_t off = static_cast<uint32_t>(at);
    const bool ok = at < vram_total(dev) && dev->hw_set_scanout && dev->hw_set_scanout(dev, off, vsync); // no plane reads system pages
    if (ok) {
        g_scanout = off, g_scanout_pitch = 0;
        crtc_sync_clones(dev, off, dev->pitch, false);
    }
    return ok;
}

bool screen_format(const fb::FbDev* dev, const SurfaceView& s) {
    return s.fmt == abi::Fmt2d::kNative ? s.bpp == dev->bpp : gpu::fmt2d_same_layout(s.fmt, dev->fmt);
}

// The display reads rows of the screen's pitch and format
bool flippable(const fb::FbDev* dev, const SurfaceView& s) {
    return s.is_vram && dev->hw_set_scanout && s.stride * (s.bpp / 8u) == dev->pitch && s.height >= dev->height &&
           screen_format(dev, s);
}

bool valid_surface_bounds(const fb::FbDev* dev, const SurfaceView& s) {
    if (!dev || !s.pixels || s.width == 0u || s.height == 0u || s.stride < s.width) return false;
    const uint32_t bps = (s.bpp >= 8u) ? (s.bpp / 8u) : 4u;
    const uint64_t needed = static_cast<uint64_t>(s.stride) * static_cast<uint64_t>(s.height) * bps;
    if (needed == 0u || needed > s.size) return false;
    if (s.is_vram) {
        const uint64_t vt = vram_total(dev);
        if (s.vram_off > vt || needed > vt - s.vram_off) return false;
    }
    return true;
}

// Only callers that ask for them get surfaces in the driver's layout, which have no pixels for the CPU.
bool resolve_surface(fb::FbDev* dev, uint32_t handle, SurfaceView* out, gpusrv::FileId file, bool* out_perm_denied,
                     bool any_layout, bool for_present, bool readback) {
    if (out_perm_denied) *out_perm_denied = false;
    if (!dev || !dev->pixels) return false;
    if (handle == abi::kDrmHandleScanout) {
        const DrmClientCtx* c = find_drm_file(file);
        if (!c || !can_access_scanout(c->client_pid, c->client_uid)) {
            if (out_perm_denied) *out_perm_denied = true;
            return false;
        }
        out->pixels   = dev->pixels;
        out->width    = dev->width;
        out->height   = dev->height;
        const uint32_t bytes = gpu::fmt2d(dev->fmt).bytes();
        out->stride   = (dev->pitch >= dev->width * bytes) ? (dev->pitch / bytes) : dev->width;
        out->bpp      = dev->bpp;
        out->size     = static_cast<uint32_t>(dev->fb_bytes);
        out->vram_off = 0u;
        out->tex_fmt  = legacy_tex_fmt(dev->fmt);
        out->fmt      = dev->fmt;
        out->mip_levels = 1u;
        out->is_vram  = dev->hw_present;
        return true;
    }
    GemBo* bo = gem_find(handle);
    if (!bo || (!bo->pixels && !(readback && (bo->high || bo->keyed)) && !(any_layout && bo->color.tiling))) return false;
    if (!bo_accessible(*bo, file)) {
        if (out_perm_denied) *out_perm_denied = true;
        return false;
    }
    revoke_read_version(*bo); // Legacy surface commands can write through pixels.
    // Only bypass host resolution when a bitwise copy has blit_2d's semantics.
    // Textures and buffers (kNative) are not 2D surfaces. Other layouts may
    // need conversion or may be shown directly by a display engine.
    // A flippable VRAM scanout BO will be flushed directly by hw_set_scanout (with dead Z/S discard).
    const bool flip_defer = for_present && dev->pipe_raster_present && dev->hw_set_scanout &&
                            bo->in_vram && dev->hw_present && !bo->color.tiling &&
                            (dev->bpp == 32 ? bo->bpp == 32 : gpu::fmt2d_same_layout(bo->fmt, dev->fmt)) && bo->pitch == dev->pitch && bo->height >= dev->height;
    out->raster_present = for_present && dev->pipe_raster_present && !flip_defer &&
                          !g_scanout &&
                          bo->pixels && !bo->color.tiling && bo->bpp == 32 &&
                          (bo->fmt == abi::Fmt2d::kArgb8888 || bo->fmt == abi::Fmt2d::kXrgb8888);
    if (!bo->high && !out->raster_present && !flip_defer && dev->pipe_resolve_host &&
        !dev->pipe_resolve_host(dev, reinterpret_cast<uintptr_t>(bo->pixels), bo->size))
        return false;
    const uint32_t bps = (bo->bpp >= 8u) ? (bo->bpp / 8u) : 4u;
    out->pixels   = bo->pixels;
    out->width    = bo->width;
    out->height   = bo->height;
    out->stride   = (bo->pitch >= bo->width * bps) ? (bo->pitch / bps) : bo->width;
    out->bpp      = bo->bpp;
    out->size     = bo->size;
    out->vram_off = bo->vram_off;
    out->tex_fmt  = bo->tex_fmt;
    out->fmt      = bo->fmt;
    out->mip_levels = bo->mip_levels;
    for (uint32_t k = 0; k + 1u < out->mip_levels; ++k) out->mip_rel[k] = bo->mip_rel[k];
    out->is_vram  = bo->in_vram && dev->hw_present;
    out->color    = bo->color;
    return true;
}

} // namespace gpusrv_int

using namespace gpusrv_int;



bool gpusrv::bo_view(fb::FbDev* dev, uint32_t handle, FileId file, BoView& out, BoUse use, bool keyed) {
    const bool raster_attachment = use == BoUse::kRasterAttachment;
    out = {};
    if (!dev || !dev->pixels) return false;
    if (g_flip.client && handle == abi::kDrmHandleScanout) finish_flip(dev);
    if (handle == abi::kDrmHandleScanout) {
        const DrmClientCtx* c = find_drm_file(file);
        if (!c || !can_access_scanout(c->client_pid, c->client_uid)) return false;
        if (dev->pipe_finish_present && !dev->pipe_finish_present(dev)) return false;
        if (!raster_attachment && dev->pipe_raster_flush && !dev->pipe_raster_flush(dev, false)) return false;
        out = screen_view(dev);
        return true;
    }
    GemBo* b = gem_find(handle);
    if (!b || (!b->pixels && !b->color.tiling && !b->high && !(keyed && b->keyed)) || (b->keyed && !keyed) || !bo_accessible(*b, file))
        return false;
    GemBo& bo = *b;
    if (g_flip.client && bo.in_vram && !bo.keyed && (bo.vram_off == g_scanout || bo.vram_off == g_flip.src.vram_off ||
        (g_mailbox.client && bo.vram_off == g_mailbox.src.vram_off)))
        finish_flip(dev);
    out.high = bo.high, out.keyed = bo.keyed;
    if (!bo.high && !bo.keyed && !raster_attachment && dev->pipe_resolve_host &&
        !dev->pipe_resolve_host(dev, reinterpret_cast<uintptr_t>(bo.pixels), bo.size)) return false;
    const bool linear = use == BoUse::kLinear || use == BoUse::kSampler;
    if (linear && bo.keyed) return false; // only the driver reaches its texels
    if (linear && bo.tex.driver_layout && bo.tex.samples > 1 && dev->pipe_ms_linearize) {
        auto t = bo.tex;
        t.mem = {bo.vram_off, bo.size};
        if (!bo.in_vram || !dev->pipe_ms_linearize(dev, t)) return false;
        bo.tex.driver_layout = false;
        bo.tex.serial = ++g_tex_serial;
        pipe_bo_invalidated();
    }
    // A sampled-only hint is not a promise. If another view could retain
    // write access (e.g. a render attachment), stay on byte comparisons for
    // this object's lifetime. Uploads write immediately and only need to
    // revoke existing bindings. Client-mapped and GPU-visible BOs never
    // receive a token, since their contents can change behind our back.
    const bool sample = use == BoUse::kSampler;
    const bool geometry = use == BoUse::kGeometry;
    if (!sample && !geometry) {
        revoke_read_version(bo);
        if (use != BoUse::kUpload && (bo.flags & abi::kGemFlagTexture)) bo.texture_alias = true;
    }
    const bool private_host = !bo.shm_id && !bo.shared && !bo.in_vram;
    const bool tracked = private_host && sample && !bo.texture_alias && bo.use == abi::kTexUseSampled &&
                         (bo.flags & abi::kGemFlagTexture) && !bo.tex.driver_layout && !bo.tex.driver_zs;
    if (tracked || (private_host && geometry && (bo.flags & abi::kGemFlagBuffer))) {
        static uint64_t next = 1;
        if (!bo.read_version && next) bo.read_version = next++;
        if (geometry) out.geometry_version = bo.read_version;
    }
    out.cpu = reinterpret_cast<uint8_t*>(const_cast<uint32_t*>(bo.pixels));
    out.in_vram = bo.in_vram && dev->hw_present, out.vram = bo.vram_off, out.size = bo.size;
    out.width = bo.width, out.height = bo.height, out.pitch = bo.pitch, out.bpp = bo.bpp, out.flags = bo.flags;
    out.tex_fmt = bo.tex_fmt, out.fmt = bo.fmt, out.tex = bo.tex, out.color = bo.color;
    if (tracked) out.tex.content_version = bo.read_version;
    return true;
}
namespace gpusrv_int {

gpu::Vec<uint8_t> g_cmd; // the command that runs, out of reach of the client

uint64_t g_vram_heap_base = 0;

} // namespace gpusrv_int

using namespace gpusrv_int;

#if defined(GPU_LIBC_ENTRY)
extern "C" int main(int, char**) {
#else
extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
#endif
    abi::IoRing ring;
    usr::ring_init(ring);
    g_ring = &ring;
    const int32_t own_pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kGetId, 0, 0, 0, 0, 108));
    usr::init_heap(&ring); // drivers allocate dynamic state during probe
    i2c::clock_init(ring);  // calibrated delays for DDC bit-banging

    if (usr::Vec<char> args; usr::read_all(ring, "/proc/args", args) && !fb::parse_probe_scope(args.data(), args.size() - 1u, fb::g_probe_scope)) {
        cons_log(ring, "malformed arguments: ", nullptr, nullptr, 0, args.data());
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kExit, 0, 0, 0, 1, 0));
    }
    const fb::ProbeScope& scope = fb::g_probe_scope;
    char pci_name[8] = "all";
    if (scope.bdf != fb::kAnyPci) usr::pci_format_bdf(pci_name, scope.bdf);

    fb::FbDev* dev = nullptr;
    const bool native = scope.console && !usr::cmdline_has(ring, "gpu=boot"); // see probe_display()
    if (auto* dcp_probe = native ? &fb::probe_apple_dcp : nullptr) {
        abi::PlatformDevInfo dcp_dev{};
        if (usr::find_platform_dev(ring, abi::kPlatformAppleDcp, dcp_dev)) {
            dev = dcp_probe(ring, dcp_dev);
        }
        if (!dev && usr::find_platform_dev(ring, abi::kPlatformAppleDcpExt, dcp_dev)) {
            dev = dcp_probe(ring, dcp_dev);
        }
    }
    if (!dev) dev = fb::probe_fb(ring);
    if (auto* agx_probe = native ? &fb::probe_apple_agx : nullptr) {
        abi::PlatformDevInfo agx_dev{};
        if (usr::find_platform_dev(ring, abi::kPlatformAppleAgx, agx_dev)) {
            fb::FbDev* agx_fb = agx_probe(ring, agx_dev, dev);
            if (!dev && agx_fb) dev = agx_fb;
        }
    }
    if (!dev && !scope.console) { // another instance has the console
        cons_log(ring, "no driver for ", nullptr, nullptr, 0, pci_name);
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kExit, 0, 0, 0, 0, 0));
    }
    if (dev && scope.console) (void)usr::ring_call(ring, usr::make_sqe(abi::OpCode::kDevMap, 0, 0, 0, 6, 0)); // the kernel stops drawing
    if (dev) {
        dev->high_take = high_take;
        dev->high_give = [](fb::FbDev*, uint64_t off, uint64_t bytes) {
            g_high[off >= kFourGiB].release(off, bytes);
        };
    }
    if (dev) dev->vram_take = vram_take, dev->vram_give = vram_give, dev->mode_missing = gpusrv::mode_missing;
    if (dev) g_tile_scanout = dev->tile_scanout;
    if (dev && (!dev->depth() || gpu::fmt2d(dev->fmt).bpp != dev->bpp) && !dev->set_depth(dev->bpp)) dev = nullptr;
    if (dev && !(dev->depths & fb::depth_bit(dev->depth()))) dev->depths |= fb::depth_bit(dev->depth());
    if (dev) dev->gpu_reset = [](fb::FbDev* d, const fb::GpuReset& r) { g_work.reset(d, r), g_shared.reset(r); };
    if (dev) {
        dev->sys_limit = usr::query_system_ram_bytes(ring) / 2; // the rest stays for programs
        if (dev->sys_reach && dev->sys_reach < dev->sys_limit) dev->sys_limit = dev->sys_reach;
    }

    const unsigned card = scope.card;
    char fb_dir[24], ctl_path[32], data_path[32], modes_path[32], edid_path[32], crtcs_path[32], drm_path[32];
    usr::fmt_append(fb_dir, 0, "/dev/fb%u", card);
    const size_t ctl_n = usr::fmt_append(ctl_path, 0, "%s/ctl", fb_dir), data_n = usr::fmt_append(data_path, 0, "%s/data", fb_dir);
    const size_t modes_n = usr::fmt_append(modes_path, 0, "%s/modes", fb_dir), edid_n = usr::fmt_append(edid_path, 0, "%s/edid", fb_dir);
    const size_t crtcs_n = usr::fmt_append(crtcs_path, 0, "%s/crtcs", fb_dir);
    const size_t drm_n = usr::fmt_append(drm_path, 0, "/dev/dri/card%u", card);
    auto serve = [&](const char* path, size_t n, uint32_t flags, uint64_t tag) {
        return usr::ring_call(ring, usr::with_mode(usr::make_sqe(abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(path),
                                                                 static_cast<uint32_t>(n), flags, tag), 0660, abi::kGidVideo));
    };
    // Register ctl first so control writes drain ahead of data reads in kIpcRecvAny.
    const int32_t ep_ctl = serve(ctl_path, ctl_n, 0, 100);
    const int32_t ep_data = serve(data_path, data_n, 0, 101);
    const int32_t ep_modes = serve(modes_path, modes_n, 0, 106);
    const int32_t ep_edid = serve(edid_path, edid_n, 0, 107);
    const int32_t ep_crtcs = serve(crtcs_path, crtcs_n, 0, 110);
    const int32_t ep_drm = serve(drm_path, drm_n, abi::kServeOpenNotify, 102);
    gpusrv::AudioNode audio;
    int32_t ep_audio = -1;
    if (dev && dev->hw_audio_rates && dev->hw_audio_stream) {
        char path[32];
        ep_audio = serve(path, usr::fmt_append(path, 0, "%s/audio", fb_dir), 0, 109);
    }
    usr::PmHook pm;
    {
        char pm_name[24];
        usr::fmt_append(pm_name, 0, "10-gpu%u", card);
        (void)pm.init(ring, pm_name);
    }
    // HID holds the control file open while idle. Serialize the backlight
    // change with modesetting here, without taking DRM master from a client.
    uint32_t blanker = 0;
    const auto wake_panel = [&]() {
        if (blanker && usr::console_panel(ring, abi::kPanelWake) != 0) return false;
        blanker = 0;
        return true;
    };
    uint32_t pm_saved_w = 0, pm_saved_h = 0, pm_saved_depth = 0, pm_saved_scanout = 0;
    if (ep_ctl < 0 || ep_data < 0 || ep_modes < 0 || ep_edid < 0 || ep_drm < 0)
        cons_log(ring, "cannot register every device path", nullptr, nullptr, 0, "");
    {
        char line[96];
        usr::fmt_append(line, 0, "serving %s %s pci=%s%s drv=", fb_dir, drm_path, pci_name, scope.console ? " console" : "");
        cons_log(ring, line, nullptr, nullptr, 0, dev && dev->name ? dev->name : "none");
    }

    uint64_t next_display_poll = 0;
    uint64_t present_deadline = 0;
    constexpr uint32_t kRestMs = 50; // longer than a frame
    constexpr uint32_t kHeldMs = 1;  // until it looks again whether the GPU finished work of a held client
    if (dev && dev->hw_stop && !usr::take_stop_requests(ring)) cons_log(ring, "no orderly stop", nullptr, nullptr, 0, "");
    abi::IpcMsg msg{};
    for (bool awake = true;;) {
        if (g_flip.client && (dev->hw_lost || !flip_pending(dev))) advance_flip(dev, false);
        // Check even under continuous IPC. Only opted-in drivers read the
        // monotonic clock (vDSO fast path) or need a wakeup while idle.
        uint32_t display_wait_ms = 0;
        if (dev && dev->hw_poll_display && !dev->hw_lost) {
            const uint64_t now = usr::clock_us(ring);
            if (now >= next_display_poll) {
                dev->hw_poll_display(dev, now);
                next_display_poll = now + dev->display_poll_us;
                audio.publish(dev);
            }
            display_wait_ms = (static_cast<uint32_t>(next_display_poll - now) + 999u) / 1000u;
        }
        // unfinished command streams and new requests take turns
        bool held = false;
        const bool busy = continue_any_cs(ring, dev, held);
        // A quiet client must still get its last frame. A timeout falls
        // through to the driver's bounded fence wait, including hang recovery.
        held |= g_flip.client != nullptr;
        if (dev && dev->video && dev->video->reap) held |= dev->video->reap(dev->video->device);
        awake = (awake || busy) && dev && dev->hw_rest;
        abi::Sqe recv = usr::make_sqe(abi::OpCode::kIpcRecv, abi::kIpcRecvAny, reinterpret_cast<uintptr_t>(&msg), sizeof(msg), 0, 104);
        if (busy) recv.op_flags = abi::kIpcRecvNoWait;
        else if (held || awake) recv.op_flags = abi::kIpcRecvTimeout, recv.aux[1] = held ? kHeldMs : kRestMs;
        else if (display_wait_ms) recv.op_flags = abi::kIpcRecvTimeout, recv.aux[1] = display_wait_ms;
        // Posted raster work is already running. Give the client a chance
        // to submit its next stream, but also retire the last image on idle.
        if (!busy && dev && dev->pipe_finish_present) {
            const uint64_t now = usr::clock_us(ring);
            if (!present_deadline) present_deadline = now + 48000;
            const uint32_t ms = now < present_deadline ? (present_deadline - now + 999) / 1000 : 1;
            if (!(recv.op_flags & abi::kIpcRecvTimeout) || recv.aux[1] > ms) {
                recv.op_flags = abi::kIpcRecvTimeout;
                recv.aux[1] = ms;
            }
        }
        if (dev && dev->power_deadline_us && dev->hw_power_timeout && !dev->hw_lost) {
            const uint64_t now = usr::clock_us(ring);
            if (now >= dev->power_deadline_us) {
                dev->power_deadline_us = 0;
                dev->hw_power_timeout(dev);
            } else if (!busy) {
                const auto ms = 1 + (dev->power_deadline_us - now - 1) / 1000;
                if (!(recv.op_flags & abi::kIpcRecvTimeout) || ms < recv.aux[1]) {
                    recv.op_flags = abi::kIpcRecvTimeout;
                    recv.aux[1] = ms;
                }
            }
        }
        usr::stop_ends_wait(recv);
        const bool irq_wake = !busy && dev && dev->wake_irq && dev->hw_irq && !dev->hw_lost; // polls skip the line
        if (irq_wake) recv.op_flags |= abi::kIpcRecvWakeIrq, recv.aux[0] = dev->wake_irq;
        const int32_t r = take_waiting(msg) ? 1 : usr::ipc_recv(ring, recv);
        const int32_t ep = static_cast<int32_t>(msg.reserved & 0xFFFFu);
        // Status readers never touch scanout. Keep the posted frame and
        // its original idle deadline even under continuous monitoring.
        const bool status = r > 0 && ep == ep_ctl && (msg.op == static_cast<uint32_t>(abi::OpCode::kRead) ||
                                                     msg.op == static_cast<uint32_t>(abi::OpCode::kClose));
        if (!status) present_deadline = 0;
        if (dev && dev->pipe_finish_present &&
            (usr::stop_requested() || (r <= 0 && !busy) ||
             (status && present_deadline && usr::clock_us(ring) >= present_deadline) ||
             (r > 0 && !status && (ep != ep_drm || msg.op == static_cast<uint32_t>(abi::OpCode::kClose))))) {
            present_deadline = 0;
            (void)dev->pipe_finish_present(dev);
        }
        if (irq_wake && r <= 0) dev->hw_irq(dev);
        // Display-latched flips (fence == 0) advance non-blockingly at the top
        // of the loop as vblanks arrive; don't stall IPC after the 1 ms poll.
        if (g_flip.client && (usr::stop_requested() || (r <= 0 && (g_flip.fence != 0 || r != abi::kErrAgain)) ||
            (r > 0 && (static_cast<int32_t>(msg.reserved & 0xFFFFu) != ep_drm ||
            msg.fid != g_flip.client->file.fid || msg.client_id != g_flip.client->client_pid ||
            (msg.op != static_cast<uint32_t>(abi::OpCode::kRead) && msg.op != static_cast<uint32_t>(abi::OpCode::kWrite))))))
            finish_flip(dev);
        if (usr::stop_requested()) {
            // A fullscreen client can still own the displayed buffer. The next
            // kernel inherits the boot framebuffer, so flip back while the
            // driver can still drain rendering and wait for the display.
            if (g_scanout && !set_scanout(dev, 0u, true))
                cons_log(ring, "failed to restore scanout", nullptr, nullptr, 0, "");
            audio.stop();
            if (dev->power_deadline_us && dev->hw_power_timeout && !dev->hw_lost) {
                dev->power_deadline_us = 0;
                dev->hw_power_timeout(dev);
            }
            (void)wake_panel();
            dev->hw_stop(dev);
            cons_log(ring, "stopped", nullptr, nullptr, 0, "");
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kExit, 0, 0, 0, 0, 0));
        }
        if (!busy && !held && awake && r == abi::kErrAgain) { // wakes an idle CPU once after the last request
            awake = !dev->hw_rest(dev);
            vram_reap(dev, false), gpusrv::pipe_reap(dev, false);
        }
        lost_watch(dev);
        if (r <= 0) continue;
        struct PassFdGuard {
            abi::IoRing& ring;
            int32_t fd;
            ~PassFdGuard() {
                if (fd >= 0)
                    (void)usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 109));
            }
            int32_t release() {
                const int32_t f = fd;
                fd = -1;
                return f;
            }
        } pass_fd{ring, ((msg.reserved & abi::kIpcFlagPassFd) != 0 && msg.file_offset != 0xFFFFFFFFull)
                            ? static_cast<int32_t>(msg.file_offset)
                            : -1};
        if (pm.handle_checked(
                ring, msg,
                [&]() -> int32_t {
                    if (dev) {
                        if (!wake_panel()) return abi::kErrIo;
                        pm_saved_w = dev->width;
                        pm_saved_h = dev->height;
                        pm_saved_depth = dev->depth();
                        pm_saved_scanout = g_scanout;
                        if (g_flip.client) finish_flip(dev);
                        if (dev->hw_wait_idle && !dev->hw_lost) dev->hw_wait_idle(dev);
                        audio.stop();
                        if (dev->power_deadline_us && dev->hw_power_timeout && !dev->hw_lost) {
                            dev->power_deadline_us = 0;
                            dev->hw_power_timeout(dev);
                        }
                        if (dev->hw_suspend) { if (!dev->hw_suspend(dev)) return abi::kErrIo; }
                        else if (dev->hw_rest) (void)dev->hw_rest(dev);
                    }
                    cons_log(ring, "pm: suspended", nullptr, nullptr, 0, "");
                    return abi::kErrOk;
                },
                [&]() -> int32_t {
                    if (scope.bdf != fb::kAnyPci) (void)usr::pci_set_power_state(ring, scope.bdf, 0u);
                    if (dev) {
                        if (dev->hw_resume) {
                            if (!dev->hw_resume(dev)) return abi::kErrIo;
                        } else if (dev->hw_set_mode && pm_saved_w && pm_saved_h) {
                            (void)set_mode(dev, pm_saved_w, pm_saved_h, pm_saved_depth);
                            if (pm_saved_scanout != 0u) (void)set_scanout(dev, pm_saved_scanout, true);
                        } else if (dev->hw_set_scanout) {
                            (void)dev->hw_set_scanout(dev, pm_saved_scanout, true);
                        }
                        audio.publish(dev);
                    }
                    cons_log(ring, "pm: resumed", nullptr, nullptr, 0, "");
                    return abi::kErrOk;
                },
                [&]() -> int32_t {
                    if (!dev || !dev->hw_resume_check) return abi::kErrNotImpl;
                    return dev->hw_resume_check(dev) ? abi::kErrOk : abi::kErrIo;
                },
                []() -> int32_t { return abi::kErrNotImpl; })) {
            continue;
        }
        awake = true;

        int32_t reply_code = 0;
        if (DrmClientCtx* c = ep == ep_drm && msg.op != static_cast<uint32_t>(abi::OpCode::kClose) ? find_drm_file({msg.fid}) : nullptr; c && c->cs_busy) {
            constexpr size_t kMaxWaiting = 256u;
            if (c->waiting.size() >= kMaxWaiting || !c->waiting.push(msg)) reply(ring, msg.req_id, abi::kErrNoMem); // requests of one file keep their order
            else (void)pass_fd.release();
            continue;
        }
        char* shm = nullptr;
        if (msg.shm_id != 0) {
            shm = map_client_shm(ring, msg.shm_id, msg.client_id);
            const uint64_t size = shm ? g_shm.entry(msg.shm_id)->size : 0u;
            if (!shm || msg.shm_offset > size || msg.len > size - msg.shm_offset) {
                reply(ring, msg.req_id, abi::kErrInval);
                continue;
            }
        } else if (msg.len > sizeof(msg.data)) {
            msg.len = sizeof(msg.data);
        }
        char* buf = shm ? (shm + msg.shm_offset) : msg.data;

        if (ep_audio >= 0 && ep == ep_audio) {
            reply_code = audio.answer(ring, dev, msg, buf);
            if (msg.op == static_cast<uint32_t>(abi::OpCode::kClose) && !has_drm_file(msg.client_id)) release_client_shms(ring, msg.client_id);
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kOpen) && ep == ep_drm) {
            reply_code = open_drm_file(msg.client_id, msg.client_uid);
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kClose)) {
            if (ep == ep_ctl && blanker && msg.client_id == blanker) (void)wake_panel();
            if (ep == ep_data) {
                for (size_t i = 0; i < g_fb_writers.size(); ++i) {
                    if (g_fb_writers[i] != msg.client_id) continue;
                    g_fb_writers[i] = g_fb_writers[g_fb_writers.size() - 1u], (void)g_fb_writers.resize(g_fb_writers.size() - 1u);
                    if (g_fb_writers.size() == 0u && g_drm_clients.size() == 0u && dev && dev->hw_last_client) dev->hw_last_client(dev);
                    break;
                }
            }
            if (ep == ep_drm) {
                close_drm_file(ring, dev, {msg.fid}); // also from a process other than the opener
            } else if (!has_drm_file(msg.client_id)) {
                if ((ep == ep_ctl || ep == ep_data) && g_drm_master_pid == msg.client_id) g_drm_master_pid = 0u;
                release_client_shms(ring, msg.client_id);
            }
            reply_code = 0;
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            if (msg.shm_id == 0 || !shm) {
                reply_code = abi::kErrInval;
            } else if (ep == ep_ctl && buf) {
                gpu::Vec<char> out;
                auto app_s = [&](const char* t) { while (*t) (void)out.push(*t++); };
                auto app_u = [&](uint64_t v) {
                    char tmp[24]{}; size_t n = usr::append_uint(tmp, 0, v);
                    for (size_t i = 0; i < n; ++i) (void)out.push(tmp[i]);
                };
                if (dev) {
                    app_u(dev->width), app_s("x"), app_u(dev->height), app_s("x"), app_u(dev->bpp);
                    app_s(" pitch="), app_u(dev->pitch);
                    static const char* const kDepthFmts[] = {"rgb332", "xrgb1555", "rgb565", "rgb888", "xrgb8888"};
                    app_s(" fmt="), app_s(dev->fmt == abi::Fmt2d::kXbgr8888 ? "xbgr8888" : dev->fmt == abi::Fmt2d::kRgbx8888 ? "rgbx8888" : kDepthFmts[__builtin_ctz(fb::depth_bit(dev->depth()))]);
                    app_s(" depth="), app_u(dev->depth()), app_s(" depths=");
                    const char* sep = "";
                    for (uint32_t d : gpu::kDepths)
                        if (dev->depths & fb::depth_bit(d)) app_s(sep), app_u(d), sep = ",";
                    app_s(" drv="), app_s(dev->name ? dev->name : "none");
                    app_s(" hw="), app_u(dev->hw_present ? 1u : 0u);
                    app_s(" hw_cursor="), app_u(dev->hw_cursor ? 1u : 0u);
                    app_s(" pid="), app_u(static_cast<uint32_t>(own_pid));
                    if (dev->hw_info) {
                        app_s(" info=");
                        for (const char* c = dev->hw_info; *c; ++c) (void)out.push(*c == ' ' ? '_' : *c);
                    }
                    if (dev->hw_status) dev->hw_status(dev, out);
                    uint64_t nbo = 0, vram = 0, sys = 0;
                    for (const GemBo& bo : g_gem_bos) {
                        if (!bo.used) continue;
                        ++nbo;
                        (bo.in_vram && !bo.sys ? vram : sys) += bo.alloc_sz;
                    }
                    app_s(" bos="), app_u(nbo), app_s(" bo_vram_kib="), app_u(vram >> 10);
                    app_s(" bo_sys_kib="), app_u(sys >> 10), app_s(" shared_kib="), app_u(g_shared.bytes() >> 10);
                    app_s(" bo_vram_peak_kib="), app_u(g_bo_peak[0] >> 10), app_s(" bo_sys_peak_kib="), app_u(g_bo_peak[1] >> 10);
                    app_s(" pipe_hw="), app_u(gpusrv::g_pipe_hw_draws), app_s(" pipe_sw="), app_u(gpusrv::g_pipe_sw_draws);
                    app_s(" cs_hw="), app_u(gpusrv::g_pipe_hw_dispatches), app_s(" cs_sw="), app_u(gpusrv::g_pipe_sw_dispatches);
                    gpusrv::pipe_sw_stats(out);
                    app_s(" flips="), app_u(g_flips), app_s(" copies="), app_u(g_copies);
                    if (dev->pipe_raster_present) app_s(" raster_copies="), app_u(g_raster_copies);
                    if (dev->hw_flip_fenced || dev->hw_queue_scanout || dev->color_queue) {
                        app_s(" buffered="), app_u(g_buffered), app_s(" flip_waits="), app_u(g_flip_waits);
                        if (mailbox_supported(dev)) app_s(" dropped="), app_u(g_dropped);
                        if (dev->hw_scanout_frame)
                            app_s(" scanout_extra="), app_u(bool(dev->scanout_extra[0]) + bool(dev->scanout_extra[1]));
                        app_s(" cs_reads="), app_u(g_cs_reads);
                        app_s(" overlap="), app_u(g_overlap), app_s(" two_frames="), app_u(g_two_frames);
                    }
                    if (dev->linear_tex) app_s(" tile_tex="), app_u(g_tile_tex);
                    if (dev->fixed_exact) app_s(" fixed_sw="), app_u(gpusrv::g_fixed_exact_sw);
                    if (dev->color_layout) {
                        app_s(" tile_scanout="), app_u(g_tile_scanout), app_s(" tile_rt="), app_u(g_tile_rt);
                        uint64_t tiled = 0;
                        for (const GemBo& bo : g_gem_bos) tiled += bo.used && bo.color.tiling;
                        app_s(" tiled="), app_u(tiled);
                    }
                    uint64_t available = 0, largest = 0;
                    uint32_t spans = 0;
                    if (g_vram_heap_end != 0) {
                        g_vram_heap.free_stats(available, largest, spans);
                    } else if (dev->vram_bytes > dev->fb_bytes) {
                        available = largest = dev->vram_bytes - dev->fb_bytes;
                        spans = 1u;
                    }
                    app_s(" free_kib="), app_u(available >> 10);
                    app_s(" max_kib="), app_u(largest >> 10);
                    app_s(" spans="), app_u(spans);
                    app_s(" shown="), app_u(g_scanout), app_s(":"), app_u(g_scanout_pitch ? g_scanout_pitch : dev->pitch);
                    app_s(" draw_hw="), app_u(gpusrv::g_2d_hw), app_s(" draw_sw="), app_u(gpusrv::g_2d_sw);
                    app_s(" blank="), app_u(pnvtime::blanks);
                    app_s(" timeout="), app_u(pnvtime::timeouts);
#ifdef FB_TNL_PACKED_TRANSFORMS
                    app_s(" mvp4="), app_u(fb::tnl::jit_batches);
#endif
                    app_s(" pnvopt="), app_u(pnvtime::options);
                    if (pnvtime::s.armed || pnvtime::s.frame) {
                        const auto& stats = pnvtime::s;
                        app_s(" frame="), app_u(stats.frame), app_s(" us="), app_u(stats.elapsed);
                        for (unsigned i = 0; i < pnvtime::Count; ++i) {
                            app_s(pnvtime::labels[i]), app_u(stats.ticks[i]), app_s("/"), app_u(stats.calls[i]);
                        }
                        if (stats.frame == 960) {
                            app_s(" p50="), app_u(pnvtime::intervals[449]);
                            app_s(" p95="), app_u(pnvtime::intervals[854]);
                            app_s(" p99="), app_u(pnvtime::intervals[890]);
                            for (unsigned i = 0; i < 16 && fb::i915::idle_calls[i]; ++i) {
                                app_s(" wait="), app_u(i), app_s("/"),
                                    app_u(fb::i915::idle_calls[i]), app_s("/"), app_u(fb::i915::idle_ticks[i]);
                            }
                        }
                        app_s(" hit="), app_u(pnvtime::cached), app_s(" reads="), app_u(pnvtime::reads);
                        app_s(" blocked="), app_u(pnvtime::blocked), app_s(" poll="), app_u(pnvtime::blocked_ticks);
                        app_s(" fast="), app_u(stats.fast), app_s(" slow="), app_u(stats.slow), app_s(" direct="), app_u(stats.direct);
                        app_s(" ring_bytes="), app_u(stats.ring_bytes);
                        app_s(" vb_draw="), app_u(stats.vbo_draws), app_s(" vb_bytes="), app_u(stats.vbo_bytes);
                        app_s(" vb_inline="), app_u(stats.vbo_inline), app_s(" vb_reused="), app_u(stats.vbo_reused);
                        app_s(" vb_wait="), app_u(stats.vertex_waits);
                        app_s(" state_hits="), app_u(stats.state_hits), app_s(" state_saved="), app_u(stats.state_saved);
                        app_s(" state_bytes="), app_u(stats.state_emitted);
                        app_s(" fp_hits="), app_u(stats.fp_hits), app_s(" fp_misses="), app_u(stats.fp_misses);
                        app_s(" fp_saved="), app_u(stats.fp_saved);
                        app_s(" fp_declines=");
                        for (unsigned i = 0; i < 8; ++i) {
                            if (i) app_s("/");
                            app_u(stats.fp_declines[i]);
                        }
                    }
                    if (dev->high_end > dev->high_start) {
                        app_s(" high_total_kib="), app_u((dev->high_end - dev->high_start) >> 10);
                        app_s(" bo_high_kib="), app_u(g_high_bytes >> 10);
                        app_s(" bo_above4g_kib="), app_u(g_above4g_bytes >> 10);
                    }
                } else {
                    app_s("NO-FB");
                }
                const size_t p = out.size();
                // Honour the read offset so readers that continue to EOF (cat) terminate.
                const size_t off = msg.file_offset < p ? static_cast<size_t>(msg.file_offset) : p;
                const size_t n = (p - off < msg.len) ? p - off : msg.len;
                for (size_t i = 0; i < n; ++i) buf[i] = out[off + i];
                if (n < msg.len) buf[n] = '\0';
                reply_code = static_cast<int32_t>(n);
            } else if (ep == ep_modes && buf) {
                gpu::Vec<char> txt;
                auto app_s = [&](const char* s) { while (*s) (void)txt.push(*s++); };
                auto app_u = [&](uint32_t v) {
                    char tmp[16]{}; size_t n = usr::append_uint(tmp, 0, v);
                    for (size_t i = 0; i < n; ++i) (void)txt.push(tmp[i]);
                };
                if (dev) {
                    gpu::Vec<abi::DrmModeInfo> modes;
                    auto push_u = [&](const abi::DrmModeInfo& m) {
                        for (const abi::DrmModeInfo& e : modes)
                            if (e.width == m.width && e.height == m.height && e.refresh_hz == m.refresh_hz) return;
                        (void)modes.push(m);
                    };
                    if (dev->hw_get_modes) {
                        dev->hw_get_modes(dev, modes);
                    } else {
                        if (dev->edid_data && dev->edid_len >= 128u) {
                            fb::modes::EdidInfo ei{};
                            if (fb::modes::edid_parse(dev->edid_data, dev->edid_len, ei) && ei.valid) {
                                for (const fb::modes::ModeTiming& t : ei.modes) {
                                    abi::DrmModeInfo m{};
                                    m.width = t.hdisplay; m.height = t.vdisplay;
                                    m.refresh_hz = fb::modes::mode_refresh(t); m.clock_khz = t.clock;
                                    if (t.preferred) m.flags |= abi::kDrmModeFlagPreferred;
                                    push_u(m);
                                }
                            }
                        }
                        if (dev->hw_set_mode) {
                            static constexpr uint32_t kStdModes[][2] = {
                                {1920u, 1080u}, {1600u, 1200u}, {1280u, 1024u}, {1280u, 800u},
                                {1280u, 720u},  {1024u, 768u},  {800u, 600u},   {640u, 480u},
                            };
                            for (const auto& sm : kStdModes) {
                                const uint64_t need = mode_bytes(dev, sm[0], sm[1]);
                                if (dev->vram_bytes != 0u && need > dev->vram_bytes) continue;
                                abi::DrmModeInfo m{};
                                m.width = sm[0]; m.height = sm[1]; m.refresh_hz = 60u;
                                push_u(m);
                            }
                        }
                    }
                    bool found_cur = false;
                    for (abi::DrmModeInfo& m : modes) {
                        if (!found_cur && m.width == dev->width && m.height == dev->height) {
                            m.flags |= abi::kDrmModeFlagCurrent;
                            found_cur = true;
                        }
                    }
                    if (!found_cur && dev->width != 0u && dev->height != 0u) {
                        abi::DrmModeInfo cur{};
                        cur.width = dev->width; cur.height = dev->height; cur.refresh_hz = 60u;
                        cur.flags = abi::kDrmModeFlagCurrent | (modes.empty() && !dev->hw_poll_display ? abi::kDrmModeFlagPreferred : 0u);
                        (void)modes.push(cur);
                    }
                    for (const abi::DrmModeInfo& m : modes) {
                        app_u(m.width); (void)txt.push('x'); app_u(m.height);
                        (void)txt.push('@'); app_u(m.refresh_hz ? m.refresh_hz : 60u);
                        if (m.flags & (abi::kDrmModeFlagPreferred | abi::kDrmModeFlagCurrent)) {
                            app_s(" (");
                            if (m.flags & abi::kDrmModeFlagPreferred) app_s("preferred");
                            if ((m.flags & (abi::kDrmModeFlagPreferred | abi::kDrmModeFlagCurrent)) ==
                                (abi::kDrmModeFlagPreferred | abi::kDrmModeFlagCurrent)) app_s(",");
                            if (m.flags & abi::kDrmModeFlagCurrent) app_s("current");
                            (void)txt.push(')');
                        }
                        (void)txt.push('\n');
                    }
                }
                const size_t total = txt.size();
                const size_t off = msg.file_offset < total ? static_cast<size_t>(msg.file_offset) : total;
                const size_t n = (total - off < msg.len) ? (total - off) : msg.len;
                for (size_t i = 0; i < n; ++i) buf[i] = txt[off + i];
                reply_code = static_cast<int32_t>(n);
            } else if (ep == ep_edid && buf) {
                const size_t total = (dev && dev->edid_data) ? dev->edid_len : 0u;
                const size_t off = msg.file_offset < total ? static_cast<size_t>(msg.file_offset) : total;
                const size_t n = (total - off < msg.len) ? (total - off) : msg.len;
                for (size_t i = 0; i < n; ++i) buf[i] = static_cast<char>(dev->edid_data[off + i]);
                reply_code = static_cast<int32_t>(n);
            } else if (ep == ep_crtcs && buf) {
                gpu::Vec<char> txt;
                auto app_s = [&](const char* s) { while (*s) (void)txt.push(*s++); };
                auto app_u = [&](uint32_t v) {
                    char tmp[16]{}; size_t n = usr::append_uint(tmp, 0, v);
                    for (size_t i = 0; i < n; ++i) (void)txt.push(tmp[i]);
                };
                const uint32_t count = crtc_count(dev);
                for (uint32_t i = 0; i < count; ++i) {
                    abi::DrmCrtcInfo ci{};
                    if (!crtc_info(dev, i, ci)) continue;
                    app_u(ci.id), (void)txt.push(' '), app_s(ci.name[0] ? ci.name : "DISP");
                    app_s((ci.flags & abi::kCrtcFlagConnected) ? " connected" : " disconnected");
                    app_s((ci.flags & abi::kCrtcFlagEnabled) ? " enabled" : " disabled");
                    if (ci.flags & abi::kCrtcFlagPrimary) app_s(" primary");
                    if (ci.flags & abi::kCrtcFlagClone) app_s(" clone");
                    app_s(" "), app_u(ci.width), (void)txt.push('x'), app_u(ci.height);
                    (void)txt.push('@'), app_u(ci.refresh_hz ? ci.refresh_hz : 60u);
                    app_s(" pitch="), app_u(ci.pitch);
                    if (ci.preferred_w && ci.preferred_h)
                        app_s(" pref="), app_u(ci.preferred_w), (void)txt.push('x'), app_u(ci.preferred_h);
                    app_s(" bo="), app_u(ci.handle), (void)txt.push('+'), app_u(ci.x), (void)txt.push(','), app_u(ci.y);
                    (void)txt.push('\n');
                }
                const size_t total = txt.size();
                const size_t off = msg.file_offset < total ? static_cast<size_t>(msg.file_offset) : total;
                const size_t n = (total - off < msg.len) ? (total - off) : msg.len;
                for (size_t i = 0; i < n; ++i) buf[i] = txt[off + i];
                reply_code = static_cast<int32_t>(n);
            } else if (ep == ep_drm && buf) {
                DrmClientCtx* cctx = drm_file_of(msg, reply_code);
                if (cctx) {
                    allow_client_shm(*cctx, msg.shm_id);
                    if (cctx->last_resp.op == static_cast<uint32_t>(abi::DrmOp::kCsSubmit)) ++g_cs_reads;
                    const size_t n = (sizeof(cctx->last_resp) < msg.len) ? sizeof(cctx->last_resp) : msg.len;
                    const auto* src = reinterpret_cast<const uint8_t*>(&cctx->last_resp);
                    for (size_t i = 0; i < n; ++i) buf[i] = static_cast<char>(src[i]);
                    reply_code = static_cast<int32_t>(n);
                }
            } else if (ep == ep_data && buf && dev && dev->pixels) {
                if (msg.client_uid != 0u && !can_access_scanout(msg.client_id, msg.client_uid)) {
                    reply_code = abi::kErrPerm;
                } else {
                    const size_t off = static_cast<size_t>(msg.file_offset);
                    gpusrv::gpu_wait_idle(dev); // reads at any offset see queued 2D work
                    const volatile uint8_t* base = reinterpret_cast<const volatile uint8_t*>(dev->pixels);
                    size_t surf_bytes = dev->fb_bytes;
                    uint32_t active_vram = 0u;
                    const GemBo* tiled = nullptr;
                    uint64_t active_size = 0;
                    bool in_vram = true;
                    if (g_active_crtc_handle != abi::kDrmHandleScanout) {
                        for (size_t i = 0; i < g_gem_bos.size(); ++i) {
                            if (g_gem_bos[i].used && g_gem_bos[i].handle == g_active_crtc_handle && g_gem_bos[i].color.tiling) tiled = &g_gem_bos[i];
                            if (g_gem_bos[i].used && g_gem_bos[i].handle == g_active_crtc_handle &&
                                g_gem_bos[i].pixels) {
                                base = reinterpret_cast<const volatile uint8_t*>(g_gem_bos[i].pixels);
                                active_vram = g_gem_bos[i].vram_off;
                                active_size = g_gem_bos[i].size;
                                in_vram = g_gem_bos[i].in_vram;
                                if (g_gem_bos[i].size < surf_bytes) surf_bytes = g_gem_bos[i].size;
                                break;
                            }
                        }
                    }
                    if (off < surf_bytes) {
                        size_t n = msg.len;
                        if (n > surf_bytes - off) n = surf_bytes - off;
                        if (!tiled && dev->hw_sync_front && dev->pitch > 0u && n > 0u) {
                            const uint32_t y0 = static_cast<uint32_t>(off / dev->pitch);
                            const uint32_t y1 = static_cast<uint32_t>((off + n - 1u) / dev->pitch) + 1u;
                            if (y0 < dev->height) {
                                const uint32_t rh = (y1 <= dev->height) ? (y1 - y0) : (dev->height - y0);
                                dev->hw_sync_front(dev, active_vram, 0u, y0, dev->width, rh);
                            }
                        }
                        gpusrv::BoView rows;
                        rows.cpu = const_cast<uint8_t*>(base), rows.vram = active_vram, rows.size = surf_bytes, rows.in_vram = in_vram && !dev->hw_lost;
                        if (!tiled && g_scanout_pitch > dev->pitch && dev->pitch && active_vram == g_scanout && active_size) {
                            // /dev/fb0 exposes packed visible rows even for a padded scanout.
                            rows.size = active_size;
                            size_t copied = 0;
                            while (copied < n) {
                                const auto pos = off + copied, col = pos % dev->pitch;
                                const auto source = pos / dev->pitch * g_scanout_pitch + col;
                                const auto part = n - copied < dev->pitch - col ? n - copied : dev->pitch - col;
                                if (source + part > active_size || !buf_read(dev, rows, source, part,
                                    reinterpret_cast<uint8_t*>(buf) + copied)) break;
                                copied += part;
                            }
                            reply_code = copied == n ? static_cast<int32_t>(n) : abi::kErrIo;
                        } else {
                            const bool ok = !n || (tiled ? color_rows(dev, *tiled, off, n, buf)
                                : buf_read(dev, rows, static_cast<uint32_t>(off), static_cast<uint32_t>(n), reinterpret_cast<uint8_t*>(buf)));
                            reply_code = ok ? static_cast<int32_t>(n) : abi::kErrIo;
                        }
                    }
                }
            }
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
            if (ep == ep_ctl && buf && msg.len > 0 && dev) {
                const bool blank = msg.len == usr::kPanelCmdLen && starts_with(buf, msg.len, usr::kBlankPanel);
                const bool wake = msg.len == usr::kPanelCmdLen && starts_with(buf, msg.len, usr::kWakePanel);
                if (blank || wake) {
                    constexpr uint32_t caps = abi::kCapConsole | abi::kCapServer;
                    if (!scope.console || (msg.client_caps & caps) != caps || !msg.client_id)
                        reply_code = abi::kErrPerm;
                    else if (blanker && blanker != msg.client_id) reply_code = abi::kErrBusy;
                    else if (wake) reply_code = wake_panel() ? static_cast<int32_t>(msg.len) : abi::kErrIo;
                    else {
                        reply_code = usr::console_panel(ring, abi::kPanelBlank);
                        if (reply_code == 0) blanker = msg.client_id, reply_code = static_cast<int32_t>(msg.len);
                    }
                } else if (!can_access_scanout(msg.client_id, msg.client_uid)) {
                    reply_code = abi::kErrPerm;
                } else if (starts_with(buf, msg.len, "pnvopt ")) {
                    size_t pos = 7;
                    const auto bits = parse_dec(buf, msg.len, &pos);
                    // Bits 16..20 cap queued work in ms for asynchronous
                    // vertex buffers. Zero keeps the normal scheduler policy.
                    const auto ms = bits >> 16;
                    if (pos > 7 && ms < 30 && (!ms || ((bits & 1u) && (bits & 1024u))) && !pnvtime::s.armed) {
                        gpusrv::gpu_wait_idle(dev);
                        if (fb::i915::pineview_options(dev, bits & 1, bits & 2, ms != 0)) {
#ifdef FB_TNL_PACKED_TRANSFORMS
                            fb::tnl::jit_transform = (bits & 32) != 0;
                            fb::tnl::simd_transform = (bits & 4) != 0;
#endif
                            fb::i915::pnv_upload = (bits & 8) != 0;
                            g_pace.client_limit(ms * 1000000u);
                            pnvtime::options = bits;
                            reply_code = static_cast<int32_t>(msg.len);
                        } else reply_code = abi::kErrInval;
                    } else reply_code = abi::kErrInval;
                } else if (starts_with(buf, msg.len, "pnvprofile ")) {
                    if (!dev->name || __builtin_strcmp(dev->name, "intel-pnv") != 0) {
                        reply_code = abi::kErrInval;
                    } else {
                        for (unsigned i = 0; i < 16; ++i) {
                            fb::i915::idle_pc[i] = fb::i915::idle_calls[i] = fb::i915::idle_ticks[i] = 0;
                        }
#ifdef FB_TNL_PACKED_TRANSFORMS
                        fb::tnl::jit_batches = 0;
#endif
                        pnvtime::s = {};
                        pnvtime::cached = pnvtime::reads = pnvtime::blocked = pnvtime::blocked_ticks = 0;
                        pnvtime::cache_head = msg.len > 11 && (buf[11] == '2' || buf[11] == '3');
                        pnvtime::s.armed = msg.len > 11 && (buf[11] == '1' || buf[11] == '3');
                        reply_code = static_cast<int32_t>(msg.len);
                    }
                } else if (starts_with(buf, msg.len, "set ")) {
                    size_t end = 4;
                    while (end < msg.len && buf[end] > ' ') ++end;
                    size_t pos = end;
                    const uint32_t v = parse_dec(buf, msg.len, &pos);
                    const auto key = [&](const char* k) { return starts_with(buf + 4, end - 4, k) && end - 4 == usr::cstr_len(k); };
                    bool* const tile = dev->linear_tex && key("tile_tex") ? &g_tile_tex : !dev->color_layout ? nullptr : key("tile_scanout") ? &g_tile_scanout : key("tile_rt") ? &g_tile_rt : nullptr;
                    if (tile) *tile = v != 0u;
                    const bool exact = dev->fixed_exact && key("fixed_sw");
                    if (exact) gpusrv::g_fixed_exact_sw = v != 0u;
                    const bool ok = tile || exact || (dev->hw_set && dev->hw_set(dev, buf + 4, end - 4, v));
                    reply_code = ok ? static_cast<int32_t>(msg.len) : abi::kErrInval;
                } else if (starts_with(buf, msg.len, "clear ")) {
                    size_t pos = 6;
                    const uint32_t rgb = parse_hex32(buf, msg.len, &pos);
                    fb_fill_rect(dev, 0, 0, dev->width, dev->height, rgb);
                    reply_code = static_cast<int32_t>(msg.len);
                } else if (starts_with(buf, msg.len, "rect ")) {
                    size_t pos = 5;
                    const uint32_t x = parse_dec(buf, msg.len, &pos);
                    const uint32_t y = parse_dec(buf, msg.len, &pos);
                    const uint32_t w = parse_dec(buf, msg.len, &pos);
                    const uint32_t h = parse_dec(buf, msg.len, &pos);
                    const uint32_t rgb = parse_hex32(buf, msg.len, &pos);
                    fb_fill_rect(dev, x, y, w, h, rgb);
                    reply_code = static_cast<int32_t>(msg.len);
                } else if (starts_with(buf, msg.len, "pixel ")) {
                    size_t pos = 6;
                    const uint32_t x = parse_dec(buf, msg.len, &pos);
                    const uint32_t y = parse_dec(buf, msg.len, &pos);
                    const uint32_t rgb = parse_hex32(buf, msg.len, &pos);
                    fb_fill_rect(dev, x, y, 1, 1, rgb);
                    reply_code = static_cast<int32_t>(msg.len);
                } else if (starts_with(buf, msg.len, "scroll ")) {
                    size_t pos = 7;
                    const uint32_t dy = parse_dec(buf, msg.len, &pos);
                    const uint32_t rgb = parse_hex32(buf, msg.len, &pos);
                    fb_scroll_up(dev, dy, rgb);
                    reply_code = static_cast<int32_t>(msg.len);
                } else if (starts_with(buf, msg.len, "mode ")) {
                    size_t pos = 5;
                    const uint32_t mw = parse_dec(buf, msg.len, &pos);
                    const uint32_t mh = parse_dec(buf, msg.len, &pos);
                    const uint32_t depth = parse_dec(buf, msg.len, &pos);
                    if (set_mode(dev, mw, mh, depth)) {
                        g_active_crtc_handle = 0u;
                        reply_code = static_cast<int32_t>(msg.len);
                    } else {
                        reply_code = abi::kErrInval;
                    }
                } else if (starts_with(buf, msg.len, "crtc ")) {
                    size_t pos = 5;
                    const uint32_t cid = parse_dec(buf, msg.len, &pos);
                    while (pos < msg.len && buf[pos] == ' ') ++pos;
                    const size_t rem = pos < msg.len ? msg.len - pos : 0u;
                    bool ok = false;
                    if (cid < crtc_count(dev)) {
                        if (starts_with(buf + pos, rem, "detect")) {
                            ok = dev->hw_crtc_detect ? dev->hw_crtc_detect(dev, cid) : true;
                        } else if (starts_with(buf + pos, rem, "off")) {
                            ok = cid > 0u && crtc_set_secondary(dev, cid, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, false);
                        } else if (starts_with(buf + pos, rem, "clone")) {
                            abi::DrmCrtcInfo ci{};
                            if (cid > 0u && crtc_info(dev, cid, ci)) {
                                // Prefer exact primary resolution for a 1:1 clone, else a smaller mode that fits.
                                uint32_t cw = dev->width, ch = dev->height;
                                if (!crtc_set_secondary(dev, cid, cw, ch, dev->depth(), 0u, 0u, 0u, dev->pitch, g_scanout, true)) {
                                    cw = ci.preferred_w && ci.preferred_w <= dev->width ? ci.preferred_w : dev->width;
                                    ch = ci.preferred_h && ci.preferred_h <= dev->height ? ci.preferred_h : dev->height;
                                    ok = crtc_set_secondary(dev, cid, cw, ch, dev->depth(), 0u, 0u, 0u, dev->pitch, g_scanout, true);
                                } else {
                                    ok = true;
                                }
                            }
                        } else {
                            const uint32_t mw = parse_dec(buf, msg.len, &pos);
                            const uint32_t mh = parse_dec(buf, msg.len, &pos);
                            const uint32_t md = parse_dec(buf, msg.len, &pos);
                            if (cid == 0u) {
                                ok = set_mode(dev, mw, mh, md);
                                if (ok) g_active_crtc_handle = 0u;
                            } else if (mw && mh && mw <= dev->width && mh <= dev->height) {
                                ok = crtc_set_secondary(dev, cid, mw, mh, md ? md : dev->depth(), 0u, 0u, 0u, dev->pitch, g_scanout, true);
                            }
                        }
                    }
                    reply_code = ok ? static_cast<int32_t>(msg.len) : abi::kErrInval;
                } else if (starts_with(buf, msg.len, "cursor_shape ") || starts_with(buf, msg.len, "cursor ")) {
                    static uint8_t cur_asset[1280]{};
                    static size_t cur_asset_len = 0;
                    static bool cur_asset_tried = false;
                    static bool cursor_inited = false;
                    auto ensure_cursor_asset = [&]() -> bool {
                        if (cur_asset_tried) return cur_asset_len > 0;
                        cur_asset_tried = true;
                        static constexpr const char* kPaths[2] = {
                            "/ext2/etc/cursor.cur", "/boot/cursor.cur",
                        };
                        for (size_t i = 0; i < 2; ++i) {
                            const int32_t cfd = usr::p9_open(ring, kPaths[i], abi::kOpenRead);
                            if (cfd >= 0) {
                                const int32_t cn = usr::p9_read(ring, cfd, reinterpret_cast<char*>(cur_asset), sizeof(cur_asset));
                                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cfd), 0, 0, 0, 129));
                                if (cn > 0 && abi::cursor::valid_asset(cur_asset, static_cast<size_t>(cn))) {
                                    cur_asset_len = static_cast<size_t>(cn);
                                    return true;
                                }
                            }
                        }
                        return false;
                    };
                    auto apply_shape = [&](abi::cursor::Shape sh) {
                        if (!dev->hw_cursor || !dev->hw_cursor_set || !ensure_cursor_asset()) return;
                        static uint32_t cbuf[64u * 64u];
                        uint32_t hx = 0, hy = 0;
                        if (abi::cursor::decode_asset_argb64x64(cur_asset, cur_asset_len, sh, cbuf, &hx, &hy)) {
                            dev->hw_cursor_set(dev, cbuf, hx, hy);
                            cursor_inited = true;
                        }
                    };
                    if (starts_with(buf, msg.len, "cursor_shape ")) {
                        size_t pos = 13;
                        const uint32_t sh_id = parse_dec(buf, msg.len, &pos);
                        const auto sh = (sh_id <= 3u) ? static_cast<abi::cursor::Shape>(sh_id) : abi::cursor::Shape::kArrow;
                        apply_shape(sh);
                    } else {
                        size_t pos = 7;
                        const int32_t cx = static_cast<int32_t>(parse_dec(buf, msg.len, &pos));
                        const int32_t cy = static_cast<int32_t>(parse_dec(buf, msg.len, &pos));
                        uint32_t vis = 1u;
                        if (pos < msg.len) vis = parse_dec(buf, msg.len, &pos);
                        if (dev->hw_cursor && dev->hw_cursor_set && dev->hw_cursor_move) {
                            if (!cursor_inited) apply_shape(abi::cursor::Shape::kArrow);
                            dev->hw_cursor_move(dev, cx, cy, vis != 0u);
                        }
                    }
                    reply_code = static_cast<int32_t>(msg.len);
                } else {
                    reply_code = abi::kErrInval;
                }
            } else if (ep == ep_drm && buf) {
                DrmClientCtx* cctx = drm_file_of(msg, reply_code);
                if (cctx) {
                    allow_client_shm(*cctx, msg.shm_id);
                    handle_drm_req(ring, dev, *cctx, buf, msg.len, pass_fd.release());
                    if (cctx->cs_busy) {
                        cctx->cs_req = msg.req_id, cctx->cs_len = msg.len;
                        continue;
                    }
                    reply_code = (cctx->last_resp.status == 0) ? static_cast<int32_t>(msg.len) : cctx->last_resp.status;
                    if (cctx->reply_pass_fd >= 0) {
                        const int32_t cfd = cctx->reply_pass_fd;
                        cctx->reply_pass_fd = -1;
                        abi::Sqe rs = usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id, 0, 0,
                                                    static_cast<uint32_t>(reply_code), 105);
                        rs.aux[0] = abi::kReplyPassFd;
                        rs.aux[1] = static_cast<uint64_t>(cfd);
                        (void)usr::ring_call(ring, rs);
                        (void)usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cfd), 0, 0, 0, 109));
                        continue;
                    }
                }
            } else if (ep == ep_data && buf && dev && dev->pixels) {
                if (!can_access_scanout(msg.client_id, msg.client_uid)) {
                    reply_code = abi::kErrPerm;
                } else {
                    const size_t off = static_cast<size_t>(msg.file_offset);
                    bool known = false;
                    for (uint32_t w : g_fb_writers) known |= w == msg.client_id;
                    if (!known && off < dev->fb_bytes && g_fb_writers.push(msg.client_id) && dev->hw_cpu_client) dev->hw_cpu_client(dev);
                    if (off < dev->fb_bytes) {
                        size_t n = msg.len;
                        if (n > dev->fb_bytes - off) n = dev->fb_bytes - off;
                        gpusrv::gpu_wait_idle(dev); // CPU writes must not race queued 2D work
                        if ((off & 3u) == 0u && (n & 3u) == 0u) {
                            auto* dst32 = dev->pixels + (off / 4u);
                            const auto* src8 = reinterpret_cast<const uint8_t*>(buf);
                            const size_t words = n / 4u;
                            for (size_t i = 0; i < words; ++i) {
                                dst32[i] = abi::cpu_to_le32(abi::rd_le32(src8 + i * 4u));
                            }
                        } else {
                            auto* dst = reinterpret_cast<volatile uint8_t*>(dev->pixels) + off;
                            for (size_t i = 0; i < n; ++i) dst[i] = static_cast<uint8_t>(buf[i]);
                        }
                        reply_code = static_cast<int32_t>(n);
                    }
                }
            } else {
                reply_code = abi::kErrInval;
            }
        }

        reply(ring, msg.req_id, reply_code);
    }
}
