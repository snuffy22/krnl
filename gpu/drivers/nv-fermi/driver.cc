// NVIDIA Fermi (GF100) driver probe: adopts the VBIOS framebuffer and brings up PFIFO/PGRAPH acceleration
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "nvf.h"

namespace fb {
namespace nvf {
namespace {

constinit Device g_dev;

// nouveau nv41_timer_init: program PTIMER for nanosecond timestamps from the strap crystal (kHz).
void init_timer(const Mmio& m) {
    uint32_t f = 13500;
    switch (m.rd(0x101000) & 0x00400040) {
    case 0x00000040: f = 14318; break;
    case 0x00400000: f = 27000; break;
    case 0x00400040: f = 25000; break;
    default: break;
    }
    uint32_t mul = 1, n = f, den = 1000000 / 32;
    while (n < den * 2) {
        n += n / mul;
        ++mul;
    }
    while (n % 5 == 0 && den % 5 == 0) n /= 5, den /= 5;
    while (n % 2 == 0 && den % 2 == 0) n /= 2, den /= 2;
    while (n > 0xffff || den > 0xffff) n >>= 1, den >>= 1;
    m.wr(0x009220, mul - 1);
    m.wr(0x009200, n);
    m.wr(0x009210, den);
}

void init_privring(const Mmio& m) {
    m.mask(0x122310, 0x0003ffff, 0x00000800);
    m.wr(0x12232c, 0x00100064);
    m.wr(0x122330, 0x00100064);
    m.wr(0x122334, 0x00100064);
    m.mask(0x122348, 0x0003ffff, 0x00000100);
}

bool bring_up(Device& d) {
    const Mmio& m = d.mmio;
    init_timer(m);
    m.wr(0x000200, 0xffffffff);
    (void)m.rd(0x000200);
    init_privring(m);
    return vm_init(d) && fifo_init(d) && gr_init(d) && chan_init(d) && gr_ctx_init(d) && chan_start(d) &&
           accel_init(d);
}

} // namespace
} // namespace nvf

FbDev* probe_nv_fermi_pci(abi::IoRing&, const abi::PciDevInfo& pinfo) {
    using namespace nvf;
    if (pinfo.vendor != abi::kPciVendNvidia || !pinfo.mmio_va || !pinfo.mmio2_va) return nullptr;
    if (pinfo.fb_boot_off == ~0ull || pinfo.fb_boot_bpp != 32 || !pinfo.fb_boot_width || !pinfo.fb_boot_height)
        return nullptr;

    Device& d = g_dev;
    d.cpu_heap.reset();
    d.gpu_heap.reset();
    d.mmio = Mmio(reinterpret_cast<volatile uint32_t*>(pinfo.mmio2_va));
    d.pramin = Pramin(d.mmio);

    const uint32_t boot0 = d.mmio.rd(0x000000);
    d.chipset = (boot0 >> 20) & 0x1ff;
    if (!(boot0 & 0x1f000000) || d.chipset != 0x0c0 || d.mmio.rd(0x000004) != 0) return nullptr;
    if (!(d.mmio.rd(0x02240c) & 2)) return nullptr; // not POSTed by the VBIOS

    d.bar1 = reinterpret_cast<volatile uint8_t*>(pinfo.mmio_va);
    d.bar1_size = pinfo.bar0_size;
    d.scanout_vram = pinfo.fb_boot_off;

    FbDev& b = d.base;
    b = FbDev{};
    b.name = "nv-fermi";
    b.hw_present = true;
    b.width = pinfo.fb_boot_width;
    b.height = pinfo.fb_boot_height;
    b.pitch = pinfo.fb_boot_pitch;
    b.bpp = 32;
    b.pixels = reinterpret_cast<volatile uint32_t*>(d.bar1 + d.scanout_vram);
    b.fb_bytes = static_cast<size_t>(b.pitch) * b.height;
    // The driver pool sits at the top of the BAR1 window and must not overlap the scanout.
    if (d.scanout_vram + b.fb_bytes + kCpuPoolSize > d.bar1_size) return nullptr;

    // Without acceleration the adopted framebuffer still works unaccelerated.
    if (bring_up(d)) {
        accel_hook(d);
        d.status = b.hw_info = "ok gf100";
    } else {
        b.hw_info = d.status;
    }
    b.vram_bytes = d.bar1_size - kCpuPoolSize - d.scanout_vram;
    return &b;
}

} // namespace fb
