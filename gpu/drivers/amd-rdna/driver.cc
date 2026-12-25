// AMD RDNA. Adopt the firmware's linear scanout and timings.
// SPDX-License-Identifier: GPL-2.0-only
#include "drivers/amd-rdna/rdna_device.h"
#include "drivers/amd-rdna/rdna_gfx11.h"
#include "drivers/amd-rdna/rdna_smu.h"
#include "drivers/amd-rdna/rdna_dcn.h"
#include "drivers/amd-rdna/rdna_fw.h"
#include "drivers/common/wc_read.h"

namespace fb {
namespace rdna {
namespace {

// GFX11 and APU chips take their firmware names and register bases from IP discovery.
struct Chip {
    uint16_t id;
    Isa isa;
    const char* name;
    const char* firmware;
    bool apu = false;
};
constexpr Chip kChips[] = {
    {abi::kPciDevAmdNavi23, Isa::kGfx103, "amd-navi23", "dimgrey_cavefish", false},
    {abi::kPciDevAmdRaphael, Isa::kGfx103, "amd-raphael", nullptr, true},
    {abi::kPciDevAmdNavi33, Isa::kGfx11, "amd-navi33", nullptr, false},
};

// Fixed on all SOC15 parts (amdgpu_discovery.c): NBIO RCC_CONFIG_MEMSIZE in
// MiB and MP0 C2PMSG_33, whose bit 31 reports IFWI initialization done.
constexpr uint32_t kMemSize = 0xde3, kIfwiDone = 0x16061;

Device device;

// MMHUB 3.0.2 moved its MC block 0x80 dwords down (mmhub_3_0_x_offset.h).
uint32_t mmhub_mc(const Device& d) {
    const uint32_t base = d.ip.base(kHwMmhub, 0);
    return d.ip.version(kHwMmhub) == ip_version(3, 0, 2) ? base + 0x86c : base + 0x8ec;
}

// Navi 23 DCN 3.0.2 (dimgrey_cavefish_ip_offset.h, dcn_3_0_2_offset.h).
// HUBP and HUBPREQ use the same pipe stride. Only switch the primary
// surface address on a running, uncompressed, linear firmware plane.
constexpr uint32_t kFlip = 0x61b, kPrimary = 0x60a, kInUse = 0x625;
constexpr uint32_t kImmediate = 2, kPending = 1u << 8;

uint64_t plane_address(const Device& d, uint32_t reg) {
    return d.read(reg) | (uint64_t{d.read(reg + 1) & 0xffffu} << 32);
}

bool plane_flip(Device& d, uint64_t address, bool immediate) {
    const uint32_t h = d.hubp;
    d.write(h + kFlip, (d.boot_flip & ~kImmediate) | (immediate ? kImmediate : 0));
    // Writing the low half latches both halves. EARLIEST_INUSE confirms
    // the change before the client can draw into the previous buffer.
    d.write(h + kPrimary + 1, static_cast<uint32_t>(address >> 32));
    d.write(h + kPrimary, static_cast<uint32_t>(address));
    return d.wait(h + kFlip, kPending, 0, 50000) &&
           d.wait(h + kInUse, ~0u, static_cast<uint32_t>(address), 50000) &&
           plane_address(d, h + kInUse) == address;
}

bool switch_plane(FbDev* self, uint32_t off, bool vsync, uint64_t token) {
    Device& d = *reinterpret_cast<Device*>(self);
    if (!d.hubp || (off & 255u) || uint64_t{off} + self->fb_bytes > self->vram_bytes) return false;
    if (off && (d.flip_timeouts || !d.gfx.ready)) return false;
    if (token) {
        // A token is the full published write pointer. Only its low word
        // reaches memory, and at most one ring lies beyond done_wptr.
        if (!d.gfx.ready || token > d.gfx.wptr) return false;
        if (token > d.gfx.done_wptr && !gfx_ring_wait(d, d.gfx, static_cast<uint32_t>(token))) return false;
    } else if (d.gfx.ready && !gfx_ring_wait_idle(d, d.gfx) && off) return false;
    d.flush();
    if (plane_flip(d, d.boot_scanout + off, !vsync)) return true;
    ++d.flip_timeouts;
    // Return to the boot framebuffer before falling back to copies. If
    // restore also fails, keep all potentially displayed allocations held.
    // A later frame might still be writing the boot buffer.
    if (token && !gfx_ring_wait_idle(d, d.gfx)) self->hw_lost = true;
    if (!plane_flip(d, d.boot_scanout, true)) self->hw_lost = true;
    return false;
}

bool set_scanout(FbDev* self, uint32_t off, bool vsync) {
    return switch_plane(self, off, vsync, 0);
}

bool flip_fenced(FbDev* self, uint32_t off, uint64_t token) {
    return token && switch_plane(self, off, false, token);
}

void attach_scanout(Device& d) {
    auto& b = d.base;
    const uint64_t boot = reinterpret_cast<uintptr_t>(b.pixels) - d.vram;
    const uint32_t match = dcn_boot_plane(d);
    // Keep the stricter literal pitch check for switching primary surfaces.
    if (!match || (d.read(match + 0x607) & 0x3fffu) != b.pitch / 4) return;
    d.hubp = match;
    d.boot_flip = d.read(match + kFlip);
    d.boot_scanout = d.mc + boot;
    b.hw_set_scanout = set_scanout;
    b.hw_flip_fenced = flip_fenced;
}

void status(FbDev* self, gpu::Vec<char>& out) {
    auto& d = *reinterpret_cast<Device*>(self);
    auto text = [&](const char* s) { while (*s) (void)out.push(*s++); };
    auto hex = [&](const char* key, uint32_t value) {
        text(key);
        for (int n = 28; n >= 0; n -= 4) (void)out.push("0123456789abcdef"[value >> n & 15u]);
    };
    auto psp = [&](uint32_t n) { return d.read(d.regs.psp + n); };
    text(" gfx=");
    text(d.graphics_info);
    if (d.isa == Isa::kGfx103) text(d.native_msaa ? " msaa=1" : " msaa=0");
    if (d.gart.supported) {
        text(d.base.hw_sys_map && !self->hw_lost ? " shm=1" : " shm=0");
        hex(" shm_maps=", d.gart.mapped);
    }
    hex(" mem_mib=", d.read(d.regs.memsize));
    hex(" psp_boot=", psp(35));
    hex(" psp_cmd=", psp(64));
    hex(" psp_status=", d.psp_status);
    hex(" psp_wptr=", psp(67));
    hex(" psp_alive=", psp(81));
    if (d.isa == Isa::kGfx11 || d.apu) {
        // IP versions and segment 0 bases as hw_id:version@base.
        text(" ip=");
        for (size_t i = 0; i < d.ip.ips.size(); ++i) {
            const auto& b = d.ip.ips[i];
            if (i) text(",");
            hex("", (uint32_t{b.hw_id} << 16) | (b.instance << 8) | b.harvest);
            hex(":", b.version());
            hex("@", b.bases ? d.ip.base_list[b.first_base] : 0);
        }
        hex(" gc_se=", d.ip.gc.se);
        hex(" gc_sa=", d.ip.gc.sa_per_se);
        hex(" gc_wgp=", d.ip.gc.wgp_per_sa);
        hex(" gc_rb=", d.ip.gc.rb_per_se);
        if (d.apu) dcn_status(d, out);
    }
    if (d.isa == Isa::kGfx11) {
        hex(" psp_ifwi=", psp(33));
        hex(" psp_sos_ver=", psp(58));
        hex(" smu_flags=", d.smu.flags);
        const uint32_t mp1 = d.ip.base(kHwMp1, 0);
        hex(" mp1_msg=", d.read(mp1 + 0x282));
        hex(" mp1_param=", d.read(mp1 + 0x292));
        hex(" mp1_resp=", d.read(mp1 + 0x29a));
        hex(" smn_memsize=", pcie_read(d, d.regs.memsize));
        hex(" smn_mp1_flags=", pcie_read(d, (0x03b00000u | 0x3010024u) / 4u));
        hex(" smu_ver=", d.smu.version);
        hex(" smu_scpm=", d.smu.scpm);
        hex(" smu_resp=", d.smu.response);
        hex(" smu_feat_hi=", static_cast<uint32_t>(d.smu.features >> 32));
        hex(" smu_feat_lo=", static_cast<uint32_t>(d.smu.features));
        const uint32_t mm = mmhub_mc(d);
        hex(" mm_fb_base=", d.read(mm));
        hex(" mm_fb_top=", d.read(mm + 1));
        hex(" mm_sys_low=", d.read(mm + 5));
        hex(" mm_sys_high=", d.read(mm + 6));
        hex(" mm_fb_offset=", d.read(mm - 0x15));
        // DCN 3.2 segment 2: VM FB location, active pipe OTG/HUBP/DSCL/DIG state.
        dcn_status(d, out);
        // GC registers are only valid once the RLC has booted the IMU and GFX.
        if (!d.gc_on) return;
    }
    if (d.isa == Isa::kGfx103 && !d.apu) {
        SmuMetrics m{};
        if (smu_metrics_navi23(d, m)) {
            hex(" gfx_mhz=", m.gfx_mhz);
            hex(" mem_mhz=", m.mem_mhz);
            hex(" gfx_busy=", m.busy_pct);
            hex(" socket_w=", m.socket_w);
            hex(" edge_c=", m.edge_c);
            hex(" hotspot_c=", m.hotspot_c);
            if (m.fan_rpm != 0xffffu) hex(" fan_rpm=", m.fan_rpm);
            if (m.vcn_pct <= 100) hex(" vcn_busy=", m.vcn_pct);
        } else if (d.smu.metrics && d.smu.response == 1) {
            hex(" raw_gfx=", m.gfx_mhz);
            hex(" raw_mem=", m.mem_mhz);
            hex(" raw_busy=", m.busy_pct);
            hex(" raw_w=", m.socket_w);
        }
        if (d.smu.boot_valid) {
            hex(" boot_gfx_mhz=", d.smu.boot.gfx_mhz);
            hex(" boot_mem_mhz=", d.smu.boot.mem_mhz);
            hex(" board_w=", d.smu.board_w);
            hex(" board_lo=", static_cast<uint32_t>(d.smu.board_features));
            hex(" board_hi=", static_cast<uint32_t>(d.smu.board_features >> 32));
            hex(" dpm_step=", d.smu.dpm_step);
            hex(" ppt_id=", d.smu.boot.ppt_id);
            hex(" atom_pp=", d.smu.boot.powerplay);
            hex(" atom_dpm=", d.smu.boot.smc_dpm);
        } else {
            hex(" smuio_base=", d.ip.base(kHwSmuio, 0));
            hex(" smuio_ver=", d.ip.version(kHwSmuio));
            hex(" rom_sig=", d.smu.rom_signature);
        }
        hex(" smu_ver=", d.smu.version);
        hex(" mp1_base=", d.ip.base(kHwMp1, 0));
        hex(" mp1_ver=", d.ip.version(kHwMp1));
        hex(" smu_if=", d.smu.driver_if);
        hex(" smu_scpm=", d.smu.scpm);
        hex(" smu_resp=", d.smu.response);
        hex(" smu_feat_lo=", static_cast<uint32_t>(d.smu.features));
        hex(" smu_feat_hi=", static_cast<uint32_t>(d.smu.features >> 32));
        hex(" dcn_plane=", d.hubp);
        hex(" flip_timeouts=", d.flip_timeouts);
        if (d.hubp) {
            hex(" dcn_addr=", d.read(d.hubp + kPrimary));
            hex(" dcn_inuse=", d.read(d.hubp + kInUse));
            hex(" dcn_flip=", d.read(d.hubp + kFlip));
        }
    }
    hex(" pixel=", d.probe_pixel);
    hex(" depth=", d.probe_z);
    hex(" gfx_rptr=", d.gfx.rptr);
    hex(" gfx_wptr=", static_cast<uint32_t>(d.gfx.wptr));
    hex(" gfx_stat=", d.gfx.status);
    hex(" gfx_off=", d.gfx.offset);
    hex(" addr_cfg=", d.read(d.regs.gb_addr_config));
    hex(" rasters=", d.draws);
    hex(" sampled=", d.sampled);
    hex(" direct=", d.direct);
    hex(" native_vs=", d.native_vs);
    hex(" indexed=", d.indexed);
    hex(" direct_vb=", d.direct_vb);
    hex(" direct_ib=", d.direct_ib);
    hex(" clears=", d.clears);
    hex(" z_loads=", d.z_loads);
    hex(" z_queued=", d.z_queued);
    hex(" z_stores=", d.z_stores);
    hex(" z_idle=", d.z_idle);
    hex(" z_host=", d.z_host);
    hex(" negative_base=", d.negative_base_draws);
    hex(" rewritten_indices=", d.rewritten_indices);
    hex(" draws=", d.hw_draws);
    hex(" tess_draws=", d.hw_tess_draws);
    hex(" gs_draws=", d.hw_gs_draws);
    if (d.isa == Isa::kGfx103) {
        hex(" shader_draws=", d.shader_draws);
        hex(" vs_dw=", d.vs_dw);
        hex(" ps_dw=", d.ps_dw);
        hex(" vs_regs=", d.vs_regs);
        hex(" ps_regs=", d.ps_regs);
    }
    hex(" batches=", d.gfx.draw_batches);
    hex(" batched=", d.gfx.batched_draws);
    hex(" uploads=", d.gfx.uploads);
    hex(" upload_waits=", d.gfx.upload_waits);
    hex(" queued_writes=", d.gfx.queued_writes);
    hex(" write_batches=", d.gfx.write_batches);
    if (d.isa == Isa::kGfx103) hex(" joined_writes=", d.gfx.joined_writes);
    hex(" ring_drains=", d.gfx.ring_drains);
    hex(" space_waits=", d.gfx.space_waits);
    hex(" space_wait_us=", static_cast<uint32_t>(d.gfx.space_wait_us));
    hex(" draw_clears=", d.hw_clears);
    hex(" draw_noop=", d.hw_noop);
    hex(" code_gen=", d.code_gen);
    if (!d.gfx.ready) {
        hex(" active0=", d.read(d.regs.cp(0x1f40)));
        hex(" active1=", d.read(d.regs.cp(0x1f41)));
        hex(" csib=", d.read(d.regs.csib + 2));
    }
    hex(" fb_base=", d.read(d.regs.fb_base));
    hex(" fb_top=", d.read(d.regs.fb_top));
    hex(" fb_offset=", d.read(d.regs.fb_offset));
    hex(" sys_low=", d.read(d.regs.sys_low));
    hex(" sys_high=", d.read(d.regs.sys_high));
    hex(" ctx0=", d.read(d.regs.context0));
    hex(" cp_stat=", d.read(d.regs.cp_stat));
    hex(" mec=", d.read(d.regs.mec_cntl));
    hex(" me=", d.read(d.regs.me_cntl));
    hex(" rlc_boot=", d.read(d.regs.rlc_boot));
    if ((d.isa == Isa::kGfx11 || d.apu) && !d.gfx.ready) {
        // CP state of a graphics ring that failed to start (gc_10_3_0 / gc_11_0_0_offset.h)
        static constexpr struct { const char* name; uint32_t reg; } cp[] = {
            {" grbm_status=", 0xda4}, {" grbm_status2=", 0xda2}, {" grbm_se0=", 0xda6},
            {" vm_fault=", 0x15d3}, {" vm_fault_lo=", 0x15d4}, {" vm_fault_hi=", 0x15d5},
            {" cp_stalled1=", 0xf3d},
            {" cp_stalled2=", 0xf3e}, {" cp_stalled3=", 0xf3c}, {" cp_busy=", 0xf3f},
            {" me_hdr=", 0xf41}, {" pfp_hdr=", 0xf42}, {" pfp_ip=", 0xf45}, {" me_ip=", 0xf46},
            {" rb_rptr=", 0xf60}, {" rb_cntl=", 0x1de1}, {" rb_bell=", 0x1e8d}, {" cp_int0=", 0x1e0a},
            {" rb_wptr=", 0x1df4}, {" hqd_active=", 0x1e80}, {" hqd_base=", 0x1e86}, {" hqd_rptr=", 0x1e88},
            {" hqd_cntl=", 0x1e8f}, {" hqd_wptr=", 0x1e91}, {" hqd_mapped=", 0x1e94}, {" hqd_hq0=", 0x1e98},
            {" mqd_cntl=", 0x1e9a}, {" mqd_base=", 0x1e7e}, {" rb_base=", 0x1de0}, {" rb_active=", 0x1f40},
        };
        for (const auto& c : cp) hex(c.name, d.read(d.regs.cp(c.reg)));
    }
    hex(" q_wptr=", static_cast<uint32_t>(d.queue.wptr));
    if (!d.queue.ready && (d.queue.offset || d.queue.active)) {
        hex(" q_base=", d.queue.base);
        hex(" q_rptr=", d.queue.rptr);
        hex(" q_hw_wptr=", d.queue.hw_wptr);
        hex(" q_active=", d.queue.active);
        hex(" q_error=", d.queue.error);
        hex(" q_eop_rd=", d.queue.eop_rptr);
        hex(" q_eop_wr=", d.queue.eop_wptr);
        hex(" q_bell=", d.queue.bell);
    }
}

// The IP discovery table selects the register segments. Only the IP
// sets verified on hardware are accepted.
const char* discover(Device& d) {
    if (!d.apu && !d.wait(kIfwiDone, 0x80000000, 0x80000000, 2000000)) return "IFWI not ready";
    const uint32_t mb = d.read(kMemSize);
    if (!mb || mb == UINT32_MAX || (uint64_t{mb} << 20) < kDiscoveryOffset) return "invalid VRAM size";
    gpu::Vec<uint8_t> bin;
    if (!bin.resize(kDiscoveryBytes)) return "discovery memory";
    d.vram_read((uint64_t{mb} << 20) - kDiscoveryOffset, bin.data(), kDiscoveryBytes);
    if (!d.ip.parse(bin.data(), kDiscoveryBytes)) return "invalid IP discovery table";
    const uint32_t gc0 = d.ip.base(kHwGc, 0), gc1 = d.ip.base(kHwGc, 1), mp0 = d.ip.base(kHwMp0, 0);
    const uint32_t nbio2 = d.ip.base(kHwNbif, 2);
    if (d.isa == Isa::kGfx11) {
        const uint32_t nbio1 = d.ip.base(kHwNbif, 1), nbio3 = d.ip.base(kHwNbif, 3);
        if (d.ip.version(kHwGc) != ip_version(11, 0, 2)) return "unsupported GC version";
        if (!gc0 || !gc1 || !mp0 || !nbio1 || !nbio2 || !nbio3) return "missing register bases";
        d.regs = gc11_regs(gc0, gc1, nbio1, nbio2, nbio3, mp0);
    } else {
        const uint32_t gc_ver = d.ip.version(kHwGc);
        if ((gc_ver >> 8) != 0x0a03u) return "unsupported GC version";
        if (!gc0 || !gc1 || !mp0 || !nbio2) return "missing register bases";
        const uint32_t hdp0 = d.ip.base(kHwHdp, 0);
        d.regs = gc103_regs(gc0, gc1, nbio2, hdp0, mp0);
        d.pc_lines = (d.ip.gc.se == 1u) ? 256u : 1024u;
    }
    if (d.regs.memsize != kMemSize) return "unexpected NBIO base";
    return nullptr;
}

const char* start(Device& d, const Chip& chip, uint64_t visible, uint64_t front_end) {
    if (sizeof(uintptr_t) < 8 || !d.doorbell || d.doorbell_bytes < 4096) return "no compute doorbell";
    const bool gfx11 = d.isa == Isa::kGfx11;
    if (gfx11 || d.apu) {
        if (const char* why = discover(d)) return why;
    }

    // VMID 0 uses the firmware's existing MC aperture, not the PCI address.
    // Respect both the physical memory limit (excludes firmware reservations)
    // and the CPU-visible part of BAR0, including with resizable BAR enabled.
    // GC 11 is unpowered until the RLC autoload, the MMHUB has the same map.
    const uint32_t mm = gfx11 ? mmhub_mc(d) : 0;
    const uint32_t base = d.read(gfx11 ? mm : d.regs.fb_base), top = d.read(gfx11 ? mm + 1 : d.regs.fb_top);
    const uint32_t mb = d.read(kMemSize);
    if (top < base || top > 0xffffff || !mb || mb > (top - base + 1u) * 16u) return "invalid VRAM range";
    const uint64_t usable = uint64_t{mb} << 20;
    if (visible > usable) visible = usable;
    if (visible > UINT32_MAX) visible = UINT32_MAX;
    if (front_end >= visible || visible - front_end < (64u << 20)) return "limited VRAM aperture";
    d.floor = static_cast<uint32_t>(front_end);
    d.bytes = static_cast<uint32_t>(visible);
    d.mc = uint64_t{base} << 24;
    d.physical = uint64_t{d.read(gfx11 ? mm - 0x15 : d.regs.fb_offset)} << 24;
    const uint32_t low = d.read(gfx11 ? mm + 5 : d.regs.sys_low), high = d.read(gfx11 ? mm + 6 : d.regs.sys_high);
    if (low > d.mc >> 18 || high < (d.mc + visible - 1) >> 18 || (!gfx11 && (d.read(d.regs.context0) & 1u)))
        return "no VMID0 aperture";

    // Navi 23 can address memory outside BAR0 directly through VMID0.
    // Keep the top 32 MiB (including the IP discovery table) out of the
    // heap. Private CPU allocations and PSP pages stay below visible.
    constexpr uint64_t tail = 32u << 20;
    if (chip.id == abi::kPciDevAmdNavi23 && usable > visible + tail &&
        high >= (d.mc + usable - tail - 1) >> 18) {
        const uint64_t origin = reinterpret_cast<uintptr_t>(d.base.pixels) - d.vram;
        d.high_start = visible - origin;
        d.high_end = usable - tail - origin;
    }

    // Keep the PSP, its command pages and trusted memory separate from
    // the queue across gpu-srv restarts, regardless of the TOC's size.
    const uint32_t firmware_floor = d.bytes - (32u << 20);
    bool fresh = false;
    if (gfx11) {
        // The GC is powered by the SMU GFX IMU feature and accessible after
        // the RLC autoload. A live sOS means an earlier server instance
        // loaded the firmware, possibly without completing the bring-up.
        const char* why = nullptr;
        const uint32_t alive = d.read(d.regs.psp + 81);
        const bool resident = alive && alive != UINT32_MAX;
        d.floor = firmware_floor;
        if (resident && !firmware_resident(d)) return "unknown resident firmware";
        if (!resident && !load_firmware(d, chip.firmware, d.cp_starts, why)) return why;
        if ((why = smu_start(d, usable, d.smu))) return why;
        d.gc_on = true;
        // The autoload may complete during the SMU start. RS64 start addresses
        // are configured once per firmware load, by the instance completing it.
        fresh = !resident || !(d.read(d.regs.rlc_boot) & 0x80000000);
        if (fresh && resident && !read_firmware(d, chip.firmware, d.cp_starts, why)) return why;
        if (!d.wait(d.regs.rlc_boot, 0x80000000, 0x80000000, 2000000) || !d.wait(d.regs.cp_stat, ~0u, 0, 2000000))
            return "RLC autoload timeout";
        if ((d.read(d.regs.mec_cntl) & d.regs.mec_halted) != d.regs.mec_halted || d.read(d.regs.cp_stat))
            return "command processor busy";
    } else {
        // Never take over another driver's firmware or live command queues.
        if ((d.read(d.regs.mec_cntl) & d.regs.mec_halted) != d.regs.mec_halted ||
            (d.read(d.regs.me_cntl) & d.regs.me_halt) != d.regs.me_halt || d.read(d.regs.cp_stat))
            return "command processor busy";
        if (d.read(d.regs.rlc_boot) & 0x80000000) {
            if (!firmware_resident(d)) return "unknown resident firmware";
        } else {
            const char* why = nullptr;
            d.floor = firmware_floor;
            if (!load_firmware(d, chip.firmware, d.cp_starts, why)) return why;
            if (!d.wait(d.regs.rlc_boot, 0x80000000, 0x80000000, 2000000) || !d.wait(d.regs.cp_stat, ~0u, 0, 2000000))
                return "RLC autoload timeout";
        }
    }
    d.floor = static_cast<uint32_t>(front_end);
    d.bytes = firmware_floor;
    if (gfx11) {
        if (const char* why = gfx11_init(d, fresh)) return why;
        dcn_init(d, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(d.base.pixels) - d.vram));
    } else if (d.apu) {
        dcn_init(d, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(d.base.pixels) - d.vram));
    }
    if (const char* why = attach_compute(d)) return why;
    attach_raster(d);
    if (!gfx11 && !d.apu) {
        // The MP1 mailbox offsets are relative to the discovered segment,
        // not to the first message register in the static register map.
        gpu::Vec<uint8_t> bin;
        if (bin.resize(kDiscoveryBytes)) {
            d.vram_read(usable - kDiscoveryOffset, bin.data(), kDiscoveryBytes);
            if (d.ip.parse(bin.data(), kDiscoveryBytes)) smu_init_navi23(d);
        }
    }
    dcn_attach_cursor(d);
    // Expose only the gap between the front buffer and the lowest private
    // allocation. All BO offsets used by the server are relative to pixels.
    if (d.base.pipe_raster || d.base.pipe_draw || d.dcn.active) expose_vram(d);
    return nullptr;
}

FbDev* probe(Device& d, abi::IoRing& ring, const abi::PciDevInfo& p, const Chip& chip) {
    const uint64_t off = p.fb_boot_off, visible = p.bar[0].map_size;
    const uint64_t size = uint64_t{p.fb_boot_height} * p.fb_boot_pitch;
    if (!abi::pci_bar_va(p, 0) || !abi::pci_bar_va(p, 5) || p.bar[5].map_size < 0x80000 ||
        p.fb_boot_bar != 0 || off >= visible || (off & 3u) || p.fb_boot_bpp != 32 || !p.fb_boot_width ||
        !size || size > visible - off || p.fb_boot_pitch < uint64_t{p.fb_boot_width} * 4u || (p.fb_boot_pitch & 3u))
        return nullptr;
    d.ring = &ring;
    d.isa = chip.isa;
#if defined(__x86_64__)
    d.gart.supported = chip.id == abi::kPciDevAmdNavi23;
    d.gart.bdf = abi::pci_encode_bdf(p.bus, p.slot, p.func);
#endif
    d.apu = chip.apu;
    d.vram = abi::pci_bar_va(p, 0);
    d.mmio = abi::pci_bar_va(p, 5);
    d.doorbell = abi::pci_bar_va(p, 2);
    d.doorbell_bytes = static_cast<uint32_t>(p.bar[2].map_size);
    d.gc_on = chip.isa != Isa::kGfx11;
    auto& b = d.base;
    b.name = chip.name;
    b.hw_present = true;
    b.width = p.fb_boot_width;
    b.height = p.fb_boot_height;
    b.pitch = p.fb_boot_pitch;
    b.bpp = p.fb_boot_bpp;
    b.pixels = reinterpret_cast<volatile uint32_t*>(d.vram + off);
    b.fb_bytes = b.vram_bytes = static_cast<size_t>(size);
    b.hw_status = status;
    attach_wc_read(b, p.bar[0]);
    const char* why = start(d, chip, visible, off + size);
    b.hw_info = why ? why : "wave32 compute";
    return &b;
}

} // namespace

void expose_vram(Device& d) {
    const uint32_t fb_off = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(d.base.pixels) - d.vram);
    const uint32_t reserve = (d.isa == Isa::kGfx11 && !d.base.pipe_draw) ? (32u << 20) : 0u;
    d.base.vram_bytes = d.bytes > fb_off + reserve ? d.bytes - fb_off - reserve : d.base.fb_bytes;
    d.base.tex_pitch_align = 256;
    if (d.isa == Isa::kGfx103 && !d.apu && d.base.pipe_draw && !d.hubp) {
        attach_scanout(d);
        // A pending firmware update or an old in-use address can make a
        // single snapshot inconclusive. Revalidate the whole plane once.
        if (!d.hubp) {
            d.delay(20000);
            attach_scanout(d);
        }
    }
}
} // namespace rdna

FbDev* probe_amd_rdna_pci(abi::IoRing& ring, const abi::PciDevInfo& p) {
    for (const auto& chip : rdna::kChips)
        if (p.vendor == abi::kPciVendAti && p.device == chip.id && p.cls == abi::kPciClassDisplay)
            return rdna::probe(rdna::device, ring, p, chip);
    return nullptr;
}

} // namespace fb
