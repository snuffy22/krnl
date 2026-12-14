// PCI network controller discovery and driver probe dispatcher
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nic.h"

namespace net {
namespace {

struct PciNicDriverEntry {
    uint16_t vendor;
    uint16_t device;
    NicDev* (*probe)(abi::IoRing&, const abi::PciDevInfo&);
};

constexpr PciNicDriverEntry kPciNicDrivers[] = {
    {abi::kPciVendVirtio,  abi::kPciDevVirtioNetLegacy, probe_virtio_net_pci},
    {abi::kPciVendVirtio,  abi::kPciDevVirtioNetModern, probe_virtio_net_pci},
    {abi::kPciVendIntel,   abi::kPciDevIntelE1000,      probe_e1000_pci},
    {abi::kPciVendIntel,   abi::kPciDevIntelE1000e,     probe_e1000_pci},
    {abi::kPciVendIntel,   abi::kPciDevIntelE100,       probe_e100_pci},
    {abi::kPciVendIntel,   abi::kPciDevIntelE100ER,     probe_e100_pci},
    {abi::kPciVendIntel,   abi::kPciDevIntelE100_1029,  probe_e100_pci},
    {abi::kPciVendIntel,   abi::kPciDevIntelE100_1030,  probe_e100_pci},
    {abi::kPciVendIntel,   abi::kPciDevIntelE100_1039,  probe_e100_pci},
    {abi::kPciVendIntel,   abi::kPciDevIntelE100_1050,  probe_e100_pci},
    {abi::kPciVendIntel,   abi::kPciDevIntelE100_1064,  probe_e100_pci},
    {abi::kPciVendIntel,   abi::kPciDevIntelE100_2449,  probe_e100_pci},
    {abi::kPciVendAmd,     abi::kPciDevAmdPcnet32,      probe_pcnet32_pci},
    {abi::kPciVendAmd,     abi::kPciDevAmdPcnetHome,    probe_pcnet32_pci},
    {abi::kPciVendRealtek, abi::kPciDevRealtek8139,     probe_rtl8139_pci},
    {abi::kPciVendRealtek, abi::kPciDevRtl8111,         probe_rtl8111_pci},
    {abi::kPciVendRealtek, abi::kPciDevRtl8161,         probe_rtl8111_pci},
    {abi::kPciVendRealtek, abi::kPciDevRtl8136,         probe_rtl8111_pci},
    {abi::kPciVendRealtek, abi::kPciDevRtl8169,         probe_rtl8111_pci},
    {abi::kPciVendRealtek, abi::kPciDevRtl8167,         probe_rtl8111_pci},
    {abi::kPciVend3Com,    abi::kPciDev3Com3c905C,      probe_3c90x_pci},
    {abi::kPciVend3Com,    abi::kPciDev3Com3c905B,      probe_3c90x_pci},
    {abi::kPciVend3Com,    abi::kPciDev3Com3c905BCombo, probe_3c90x_pci},
    {abi::kPciVend3Com,    abi::kPciDev3Com3c905BFx,    probe_3c90x_pci},
    {abi::kPciVend3Com,    abi::kPciDev3Com3c920B,      probe_3c90x_pci},
    {abi::kPciVend3Com,    abi::kPciDev3Com3c980,       probe_3c90x_pci},
    {abi::kPciVendVia,     abi::kPciDevViaRhine1,       probe_via_rhine_pci},
    {abi::kPciVendVia,     abi::kPciDevViaRhine2,       probe_via_rhine_pci},
    {abi::kPciVendVia,     abi::kPciDevViaRhine3,       probe_via_rhine_pci},
    {abi::kPciVendVia,     abi::kPciDevViaRhine3M,      probe_via_rhine_pci},
    {abi::kPciVendApple,   abi::kPciDevAppleSungem,     probe_sungem_pci},
    {abi::kPciVendApple,   abi::kPciDevAppleSungem2,    probe_sungem_pci},
    {abi::kPciVendApple,   abi::kPciDevAppleK2Gmac,     probe_sungem_pci},
};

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

NicDev* probe_nic(abi::IoRing& ring) {
    // 0. Prefer a standalone isolated Ethernet driver server (/dev/ether0/{addr,data}) if present.
    if (NicDev* d = probe_ether_ipc(ring)) return d;

    // 1. Check platform-mapped MMIO/BootInfo NIC (riscv64/aarch64 virtio-mmio, ppc PCI-MMIO).
    abi::BlkDevInfo net{};
    if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kDevMap, 0,
                                           reinterpret_cast<uintptr_t>(&net),
                                           sizeof(net), 2, 100)) == 0 &&
        net.present != 0) {
        if (net.io_port != 0) {
            abi::PciDevInfo pinfo{};
            pinfo.present = 1;
            pinfo.bar0_is_io = 1;
            pinfo.bar0_addr = net.io_port;
            pinfo.irq = net.irq;
            if (NicDev* d = probe_virtio_net_pci(ring, pinfo)) return d;
        } else if (net.mmio_va != 0) {
            if (NicDev* d = probe_virtio_net_mmio(ring, static_cast<uintptr_t>(net.mmio_va), net.irq)) {
                return d;
            }
        }
    }

    // 2. Zero-BootInfo PCI discovery via /dev/pci against the registered driver table.
    const int32_t pfd = usr::p9_open(ring, "/dev/pci", abi::kOpenRead);
    if (pfd < 0) return nullptr;
    static char pbuf[4096];
    pbuf[0] = 0;
    pbuf[sizeof(pbuf) - 1] = 0;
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
        for (const auto& drv : kPciNicDrivers) {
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
                    if (NicDev* d = drv.probe(ring, pinfo)) return d;
                }
            }
        }
    }
    return nullptr;
}

} // namespace net
