// Display and GPU hardware discovery and driver probe dispatcher
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/fb_drv.h"

namespace fb {
namespace {

struct PciFbDriverEntry {
    uint16_t vendor;
    uint16_t device;
    FbDev* (*probe)(abi::IoRing&, const abi::PciDevInfo&);
};

constexpr PciFbDriverEntry kNativeGpuDrivers[] = {
    {abi::kPciVendMatrox, abi::kPciDevMatroxG400,      probe_matrox_mga_pci},
    {abi::kPciVendMatrox, abi::kPciDevMatroxG550,      probe_matrox_mga_pci},
    {abi::kPciVendMatrox, abi::kPciDevMatroxG200,      probe_matrox_mga_pci},
    {abi::kPciVendMatrox, abi::kPciDevMatroxG200_PCI,  probe_matrox_mga_pci},
    {abi::kPciVendMatrox, abi::kPciDevMatrox2164W,     probe_matrox_mga_pci},
    {abi::kPciVendMatrox, abi::kPciDevMatrox2164W_AGP, probe_matrox_mga_pci},
    {abi::kPciVendMatrox, abi::kPciDevMatrox1064SG,    probe_matrox_mga_pci},
    {abi::kPciVendMatrox, abi::kPciDevMatrox1064SG_2,  probe_matrox_mga_pci},
    {abi::kPciVendAti,    abi::kPciDevAtiR100Qd,   probe_ati_radeon_pci},
    {abi::kPciVendAti,    abi::kPciDevAtiR100Qe,   probe_ati_radeon_pci},
    {abi::kPciVendAti,    abi::kPciDevAtiR100Qf,   probe_ati_radeon_pci},
    {abi::kPciVendAti,    abi::kPciDevAtiR100Qg,   probe_ati_radeon_pci},
    {abi::kPciVendAti,    abi::kPciDevAtiRv100Qy,  probe_ati_radeon_pci},
    {abi::kPciVendAti,    abi::kPciDevAtiRv100Qz,  probe_ati_radeon_pci},
    {abi::kPciVendAti,    abi::kPciDevAtiRn50,     probe_ati_radeon_pci},
    {abi::kPciVendAti,    abi::kPciDevAtiM6Ly,     probe_ati_radeon_pci},
    {abi::kPciVendAti,    abi::kPciDevAtiM6Lz,     probe_ati_radeon_pci},
    {abi::kPciVendAti,    abi::kPciDevAtiRv200,    probe_ati_radeon_pci},
    // AMD R300 / R350 / R360 / RV350 / RV360 / RV370 / RV380
    {abi::kPciVendAti, 0x4144u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4145u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x4146u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4147u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x4E44u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4E45u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x4E46u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4E47u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x4148u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4E48u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x4E49u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4E4Au, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x4E4Bu, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4150u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x4151u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4152u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x4153u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4E50u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x4E54u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x3E50u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x5460u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x5B60u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x5B62u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x5B63u, probe_amd_r300_pci},
    // AMD R400 / R420 / R423 / R430 / R480 / RV410 / RS480 / RS482
    {abi::kPciVendAti, 0x4A48u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4A49u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x4A4Au, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4A4Bu, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x4A4Cu, probe_amd_r300_pci}, {abi::kPciVendAti, 0x4A50u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x5548u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x5549u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x554Au, probe_amd_r300_pci}, {abi::kPciVendAti, 0x554Bu, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x554Du, probe_amd_r300_pci}, {abi::kPciVendAti, 0x554Fu, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x5D4Du, probe_amd_r300_pci}, {abi::kPciVendAti, 0x5D4Fu, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x5D52u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x5653u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x5E4Bu, probe_amd_r300_pci}, {abi::kPciVendAti, 0x5E4Cu, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x5E4Du, probe_amd_r300_pci}, {abi::kPciVendAti, 0x5954u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x5974u, probe_amd_r300_pci},
    // AMD R500 / RV515 / RV516 / R520 / RV530 / RV560 / RV570 / R580
    {abi::kPciVendAti, 0x7142u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x7146u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x7147u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x7149u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x7183u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x7100u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x7109u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x710Au, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x71C0u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x71C2u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x71C5u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x71C6u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x7280u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x7288u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x7291u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x7240u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x7244u, probe_amd_r300_pci}, {abi::kPciVendAti, 0x7249u, probe_amd_r300_pci},
    {abi::kPciVendAti, 0x724Bu, probe_amd_r300_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdR600,     probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv610,    probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv610Pro, probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv630Xt,  probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv630Pro, probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv670Xt,  probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv670Pro, probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv620,    probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv635,    probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRs780,    probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRs780M,   probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRs880,    probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRs880D,   probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv770Xt,  probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv770Pro, probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv730Xt,  probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv730Pro, probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv710,    probe_amd_r600_pci},
    {abi::kPciVendAti,    abi::kPciDevAmdRv740,    probe_amd_r600_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelI915G,  probe_intel_i915_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelI915GV, probe_intel_i915_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelI915GM, probe_intel_i915_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelI945G,  probe_intel_i915_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelI945GM, probe_intel_i915_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelI945GME,probe_intel_i915_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelQ35,    probe_intel_i915_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelG33,    probe_intel_i915_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelQ33,    probe_intel_i915_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelPnvD,   probe_intel_i915_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelPnvM,   probe_intel_i915_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelI946GZ, probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelG35,    probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelQ965,   probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelG965,   probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelGM965,  probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelGME965, probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelGM45,   probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelEgl,    probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelQ45,    probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelG45,    probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelG41,    probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelB43,    probe_intel_i965_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelB43Rev, probe_intel_i965_pci},
    {abi::kPciVendVirtio, abi::kPciDevVirtioGpuModern, probe_virtio_gpu_pci},
};

constexpr PciFbDriverEntry kPciFbDrivers[] = {
    {abi::kPciVendBochs, abi::kPciDevBochsVga, probe_bochs_vbe_pci},
};

FbDev g_mem_fb{};

uint16_t parse_hex_n(const char* s, int digs) {
    uint16_t v = 0;
    for (int i = 0; i < digs; ++i) {
        const char c = s[i];
        uint16_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint16_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint16_t>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') d = static_cast<uint16_t>(10 + c - 'A');
        v = static_cast<uint16_t>((v << 4) | d);
    }
    return v;
}

} // namespace

FbDev* probe_pci_table(abi::IoRing& ring, const PciFbDriverEntry* table, size_t count) {
    const int32_t pfd = usr::p9_open(ring, "/dev/pci", abi::kOpenRead);
    if (pfd < 0) return nullptr;
    static char pbuf[4096];
    const int32_t pn = usr::p9_read(ring, pfd, pbuf, sizeof(pbuf) - 1);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(pfd), 0, 0, 0, 108));
    if (pn <= 0) return nullptr;
    pbuf[pn] = '\0';
    const char* p = pbuf;
    while (*p != '\0') {
        const char* ln = p;
        while (*p != '\0' && *p != '\n') ++p;
        const size_t ll = static_cast<size_t>(p - ln);
        if (*p == '\n') ++p;
        if (ll < 17 || ln[2] != ':' || ln[5] != '.' || ln[12] != ':') continue;
        const uint16_t vend = parse_hex_n(ln + 8, 4);
        const uint16_t did  = parse_hex_n(ln + 13, 4);
        for (size_t i = 0; i < count; ++i) {
            const auto& drv = table[i];
            if (drv.vendor == vend && drv.device == did) {
                const uint8_t bus  = static_cast<uint8_t>(parse_hex_n(ln, 2));
                const uint8_t slot = static_cast<uint8_t>(parse_hex_n(ln + 3, 2));
                const uint8_t func = static_cast<uint8_t>(ln[6] - '0');
                abi::PciDevInfo pinfo{};
                abi::Sqe q = usr::make_sqe(abi::OpCode::kDevMap, 0,
                                           reinterpret_cast<uintptr_t>(&pinfo),
                                           sizeof(pinfo), 3, 109);
                q.aux[0] = abi::pci_encode_bdf(bus, slot, func);
                if (usr::ring_call(ring, q) == 0 && pinfo.present) {
                    if (FbDev* d = drv.probe(ring, pinfo)) return d;
                }
            }
        }
        if (table == kNativeGpuDrivers && vend == abi::kPciVendAti && abi::pci_is_amd_gcn(did)) {
            const uint8_t bus  = static_cast<uint8_t>(parse_hex_n(ln, 2));
            const uint8_t slot = static_cast<uint8_t>(parse_hex_n(ln + 3, 2));
            const uint8_t func = static_cast<uint8_t>(ln[6] - '0');
            abi::PciDevInfo pinfo{};
            abi::Sqe q = usr::make_sqe(abi::OpCode::kDevMap, 0,
                                       reinterpret_cast<uintptr_t>(&pinfo),
                                       sizeof(pinfo), 3, 109);
            q.aux[0] = abi::pci_encode_bdf(bus, slot, func);
            if (usr::ring_call(ring, q) == 0 && pinfo.present) {
                if (FbDev* d = probe_amd_gcn_pci(ring, pinfo)) return d;
            }
        }
    }
    return nullptr;
}

FbDev* probe_fb(abi::IoRing& ring) {
    // 0. Prefer native hardware GPU drivers (e.g., Matrox MGA G400 KMS + 2D/3D accel).
    if (FbDev* d = probe_pci_table(ring, kNativeGpuDrivers,
                                   sizeof(kNativeGpuDrivers) / sizeof(kNativeGpuDrivers[0]))) {
        return d;
    }

    // 1. Firmware/bootloader-initialized framebuffer (e.g., UEFI GOP, Multiboot VBE).
    if (FbDev* d = probe_boot_fb(ring)) return d;

    // 2. Fallback PCI display drivers (e.g., Bochs VBE).
    if (FbDev* d = probe_pci_table(ring, kPciFbDrivers,
                                   sizeof(kPciFbDrivers) / sizeof(kPciFbDrivers[0]))) {
        return d;
    }

    // 3. Headless fallback: demand-mapped 320x200x32 virtual framebuffer in user VA.
    constexpr uint32_t kW = 320;
    constexpr uint32_t kH = 200;
    constexpr size_t kBytes = static_cast<size_t>(kW) * kH * 4u;
    uint64_t va = 0;
    abi::Sqe map = usr::make_sqe(abi::OpCode::kMap, 0, 0, static_cast<uint32_t>(kBytes),
                                 abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 110);
    map.aux[0] = reinterpret_cast<uintptr_t>(&va);
    if (usr::ring_call(ring, map) == 0 && va != 0) {
        g_mem_fb = FbDev{};
        g_mem_fb.name = "mem-fb";
        g_mem_fb.hw_present = false;
        g_mem_fb.width = kW;
        g_mem_fb.height = kH;
        g_mem_fb.bpp = 32;
        g_mem_fb.pitch = kW * 4u;
        g_mem_fb.pixels = reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(va));
        g_mem_fb.fb_bytes = kBytes;
        return &g_mem_fb;
    }
    return nullptr;
}

} // namespace fb
