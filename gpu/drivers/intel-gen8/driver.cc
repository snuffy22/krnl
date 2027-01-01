// Intel Gen8 to Gen11 integrated graphics driver: probe
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gen8.h"
#include "common/cmdline.h"
#include "video_decode.h"
#include "drivers/intel-common/render.h"
#include "regs.h"
#include "common/lru_cache.h"

namespace fb {

namespace gen8 {

namespace {

constexpr uint32_t kCxtSize = 0x21a8; // CXT_SIZE, ICL: render context cache lines in 27:16

uint32_t cfg_read(abi::IoRing& ring, const Device& d, uint32_t reg) {
    uint32_t v = 0;
    abi::Sqe q = usr::make_sqe(abi::OpCode::kDevMap, 0, reinterpret_cast<uintptr_t>(&v), sizeof(v), 4, 0);
    q.aux[0] = d.bdf;
    q.aux[1] = reg;
    return usr::ring_call(ring, q) == 0 ? v : 0;
}

void add(Device& d, const char* s) {
    if (d.info_len + usr::cstr_len(s) < sizeof(d.info)) d.info_len = usr::append_str(d.info, d.info_len, s);
    d.info[d.info_len] = '\0';
}
void add(Device& d, uint64_t v) {
    if (d.info_len + 20 < sizeof(d.info)) d.info_len = usr::append_uint(d.info, d.info_len, v);
    d.info[d.info_len] = '\0';
}

void topology_init(Device& d) {
    const uint32_t raw[4] = {d.rd(kFuse2), d.rd(kFuseMirror), d.rd(kFuseMirror + 4), d.rd(kFuseMirror + 8)};
    d.topo = topology_decode(d.verx10(), raw);
    d.log("fuses: fuse2 ", raw[0], " eu disable ", raw[1]);
    d.log("fuses: ", raw[2], " ", raw[3]);
    if (d.topo.known) d.log("fuses: slices ", d.topo.slice_mask, " subslices ", d.topo.subslice_mask), d.log("fuses: eus ", d.topo.eus);
    else d.log("fuses: no slice fuses in the PRM of this platform");
}

uint32_t lrc_pages(const Device& d) {
    uint32_t pages = d.info_hw->lrc_pages;
    if (d.icl()) { // PPHWSP, ring context and the render context with as much again for what CXT_SIZE leaves out
        const uint32_t lines = d.rd(kCxtSize) >> 16 & 0xfff, need = 2 + 2 * ((lines * 64 + kPage - 1) / kPage);
        if (need > pages) pages = need;
    }
    return pages;
}

// The render engine with the 3D pipeline and compute behind the pipe hooks
void render_start(Device& d) {
    if (!rcs_init(d)) {
        add(d, " rcs failed: ");
        return add(d, d.status);
    }
    if (!render_init(d) || !rect_init(d)) {
        add(d, " rcs 3d failed: ");
        return add(d, d.status);
    }
    const auto text = d.hw_blit_mono1bpp; // the blitter needs no change of engines for text
    render_hook(d);
    if (text) d.hw_blit_mono1bpp = text;
    fence_hook(d); // submits queued draws before the fence
    add(d, " rcs 3d");
}

bool start(abi::IoRing& ring, Device& d, const abi::PciDevInfo& p) {
    const abi::PciBar &regs = p.bar[0], &ap = p.bar[2];
    if (!abi::pci_bar_va(p, 0) || regs.map_size < regs.size || !abi::pci_bar_va(p, 2)) return d.fail("probe: register or aperture BAR not mapped");
    d.mmio = xe::Mmio(reinterpret_cast<volatile uint8_t*>(abi::pci_bar_va(p, 0)));
    d.pte_base = static_cast<uint32_t>(regs.size / 2); // vol 2c GTTMMADR: the GGTT from 8 MiB of 16
    const uint32_t bytes = p.fb_boot_pitch * p.fb_boot_height;
    d.log("probe: device ", p.device, d.chip.listed ? " listed in the PRMs, revision " : " by its ID range, revision ",
          cfg_read(ring, d, reg::kCfgRevision) & 0xff);
    d.log("probe: aperture mapped ", ap.map_size);
    d.log("probe: firmware framebuffer offset ", p.fb_boot_off, " pitch ", p.fb_boot_pitch);
    if (p.fb_boot_off == ~0ull || p.fb_boot_bar != 2 || p.fb_boot_bpp != 32 || !bytes || p.fb_boot_off & (kPage - 1) ||
        p.fb_boot_off + bytes > ap.map_size) return d.fail("probe: no firmware framebuffer in the aperture");
    d.width = p.fb_boot_width, d.height = p.fb_boot_height, d.pitch = p.fb_boot_pitch, d.bpp = 32;
    d.fb_bytes = bytes;
    const auto fb = static_cast<uint32_t>(p.fb_boot_off);
    if (!forcewake_init(d)) return false;
    topology_init(d);
    if (!engines_stop(d)) return d.fail("probe: an engine does not stop");
    if (!gtt_init(d, cfg_read(ring, d, reg::kCfgGgc), cfg_read(ring, d, reg::kCfgBdsm))) return false;
    // Neither engines nor planes use memory of an earlier driver now. They ignore the bus master bit.
    const int32_t kept = d.sys.dma_keep(d.bdf, true);
    if (kept == abi::kErrPerm) return d.fail("probe: another driver has the device");
    if (kept < 0) d.log("probe: memory is not kept after a crash, error ", static_cast<uint32_t>(-kept));
    if (!pool_init(d, fb, bytes, ap.map_size, usr::query_system_ram_bytes(ring))) return false;
    d.aperture = reinterpret_cast<volatile uint8_t*>(abi::pci_bar_va(p, 2)) + fb;
    d.pixels = reinterpret_cast<volatile uint32_t*>(d.aperture);
    pat_init(d);
    return ppgtt_init(d);
}

// The firmware's framebuffer shows again, and each engine gets a second to finish.
void stop_hook(FbDev* self) {
    Device& d = dev(self);
    const bool shown = (!d.hw_set_scanout || d.hw_set_scanout(self, 0, true)) && display_restore(d);
    Engine* const engines[] = {d.rcs, d.bcs, d.vcs};
    for (Engine* e : engines) if (e) (void)d.wait_for([&] { return engine_poll(*e, request_seqno(*e)); }, 1000000);
    const bool stopped = engines_stop(d);
    d.sleep();
    if (stopped && shown) (void)d.sys.dma_keep(d.bdf, false);
}

} // namespace

} // namespace gen8

bool intel_gen8_claims(uint16_t device) { return gen8::id_for(device).platform != gen8::Platform::kNone; }

FbDev* probe_intel_gen8_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    using namespace gen8;
    const Id id = pinfo.vendor == abi::kPciVendIntel ? id_for(pinfo.device) : Id{};
    Device* dp = id.platform != Platform::kNone ? gpu::make<Device>() : nullptr;
    if (!dp) return nullptr;
    Device& d = *dp;
    d.sys.init(&ring);
    d.tag = "[intel-gen8] ";
    d.info_hw = &platform_info(id.platform);
    d.chip = {pinfo.device, id.platform, id.listed, d.info_hw->name};
    d.video_requested = pinfo.device == 0x5916 && usr::cmdline_has(ring, "intel.vcs=1");
    d.bdf = abi::pci_encode_bdf(pinfo.bus, pinfo.slot, pinfo.func);
    if (!start(ring, d, pinfo)) return nullptr; // its memory may be in the GTT already
    d.name = "intel-gen8";
    d.hw_present = true;
    add(d, d.chip.name);
    add(d, " pool ");
    add(d, d.vram_bytes >> 20);
    add(d, " MiB");
    if (d.topo.known) add(d, " eus "), add(d, d.topo.eus);
    add(d, blt_init(d) ? " blt ok" : " blt failed: ");
    if (!d.bcs || !d.bcs->ok) add(d, d.status);
    d.lrc_pages = lrc_pages(d);
    if (d.lrc_pages != d.info_hw->lrc_pages) d.log("rcs: context pages ", d.lrc_pages);
    fence_hooks(d), sys_hooks(d), status_hooks(d), display_hooks(d);
    // EFI may hand us a scaled console despite an explicit native vbe= request.
    const Display& s = d.disp;
    if (d.hw_set_mode && wm::supported(d.chip.device) && s.trans == reg::kTransEdp &&
        (s.active_w > s.max_w || s.active_h > s.max_h)) {
        char tag[32] = "vbe=";
        size_t n = usr::append_uint(tag, 4, s.active_w);
        tag[n++] = 'x';
        tag[usr::append_uint(tag, n, s.active_h)] = 0;
        if (usr::cmdline_has(ring, tag) && !d.hw_set_mode(&d, s.active_w, s.active_h, 32))
            d.log("display: could not expand firmware source");
    }
    render_start(d);
    if (d.video_requested) add(d, video_start(d) ? " vcs ok" : " vcs unavailable");
    d.hw_info = d.info;
    d.hw_stop = stop_hook;
    return dp;
}

} // namespace fb
