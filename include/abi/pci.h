// PCI configuration space, BAR, and device-info ABI definitions
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace abi {

// PCI Capability IDs
constexpr uint8_t kPciCapIdMsi           = 0x05u;
constexpr uint8_t kPciCapIdVendor        = 0x09u;
constexpr uint8_t kPciCapIdMsix          = 0x11u;
constexpr uint8_t kVirtioPciCapCommonCfg = 1u;
constexpr uint8_t kVirtioPciCapNotifyCfg = 2u;
constexpr uint8_t kVirtioPciCapIsrCfg    = 3u;
constexpr uint8_t kVirtioPciCapDeviceCfg = 4u;

struct VirtioPciCaps {
    uint8_t  valid;
    uint8_t  bar_idx;
    uint16_t pad;
    uint32_t common_off;
    uint32_t notify_off;
    uint32_t notify_mult;
    uint32_t isr_off;
    uint32_t dev_off;
};

// Returned by OpCode::kDevMap with op_flags == 3 (scoped per-device PCI handle).
struct PciDevInfo {
    uint16_t vendor;
    uint16_t device;
    uint8_t  bus;
    uint8_t  slot;
    uint8_t  func;
    uint8_t  irq;
    uint8_t  cls;
    uint8_t  sub;
    uint8_t  prog_if;
    uint8_t  bar0_is_io;
    uint8_t  present;
    uint8_t  rev;
    uint8_t  pad[2];
    uint32_t bar0_addr;
    uint32_t bar0_size;
    uint32_t bar2_addr;
    uint32_t bar4_addr;
    uint32_t owner_pid;
    uint64_t mmio_va;
    uint64_t mmio2_va;
    VirtioPciCaps virtio;
    uint64_t fb_boot_off;    // Firmware framebuffer offset in the mapped display aperture (~0 = none)
    uint32_t fb_boot_width;
    uint32_t fb_boot_height;
    uint32_t fb_boot_pitch;
    uint32_t fb_boot_bpp;
};

constexpr uint32_t pci_encode_bdf(uint8_t bus, uint8_t slot, uint8_t func) {
    return (static_cast<uint32_t>(bus) << 8) |
           (static_cast<uint32_t>(slot & 0x1Fu) << 3) |
           static_cast<uint32_t>(func & 0x7u);
}

// Standard PCI Type 0/1 Configuration Space Offsets
constexpr uint8_t kPciRegVendorId   = 0x00; // 16-bit Vendor ID (lo), 16-bit Device ID (hi)
constexpr uint8_t kPciRegCommand    = 0x04; // 16-bit Command (lo), 16-bit Status (hi)
constexpr uint8_t kPciRegClassRev   = 0x08; // Rev(7:0), ProgIF(15:8), Subclass(23:16), Class(31:24)
constexpr uint8_t kPciRegHeaderType = 0x0C; // CacheLine(7:0), Lat(15:8), HdrType(23:16), BIST(31:24)
constexpr uint8_t kPciRegBar0       = 0x10; // Base Address Register 0
constexpr uint8_t kPciRegBar1       = 0x14; // Base Address Register 1 (upper 32 bits of 64-bit BAR0)
constexpr uint8_t kPciRegSubsys     = 0x2C; // Subsys Vendor(15:0), Subsys Device(31:16)
constexpr uint8_t kPciRegCapPtr     = 0x34; // Capabilities Pointer (bits 7:0)
constexpr uint8_t kPciRegIrq        = 0x3C; // Interrupt Line(7:0), Interrupt Pin(15:8)

// PCI Command Register bits
constexpr uint16_t kPciCmdIoSpace   = 1u << 0;
constexpr uint16_t kPciCmdMemSpace  = 1u << 1;
constexpr uint16_t kPciCmdBusMaster = 1u << 2;

// PCI Status Register bits
constexpr uint16_t kPciStsCapList   = 1u << 4;

// Common PCI Vendor IDs
constexpr uint16_t kPciVendVirtio   = 0x1AF4u;
constexpr uint16_t kPciVendIntel    = 0x8086u;
constexpr uint16_t kPciVendQemu     = 0x1B36u;
constexpr uint16_t kPciVendBochs    = 0x1234u;
constexpr uint16_t kPciVendRealtek  = 0x10ECu;
constexpr uint16_t kPciVendMatrox   = 0x102Bu;
constexpr uint16_t kPciVendApple    = 0x106Bu;
constexpr uint16_t kPciVend3Com     = 0x10B7u;
constexpr uint16_t kPciVendVia      = 0x1106u;
constexpr uint16_t kPciVendAti      = 0x1002u;
constexpr uint16_t kPciVendNvidia   = 0x10DEu;
constexpr uint16_t kPciVendAmd      = 0x1022u;
constexpr uint16_t kPciVendAli      = 0x10B9u;
constexpr uint16_t kPciDevAliM5455  = 0x5455u; // ALi / ULi M5455 AC'97 Audio Controller

// Common VirtIO PCI Device IDs (Transitional 0x1000..0x103F, Modern 0x1040+)
constexpr uint16_t kPciDevVirtioNetLegacy  = 0x1000u;
constexpr uint16_t kPciDevVirtioBlkLegacy  = 0x1001u;
constexpr uint16_t kPciDevVirtioBalLegacy  = 0x1002u;
constexpr uint16_t kPciDevVirtioConsLegacy = 0x1003u;
constexpr uint16_t kPciDevVirtioScsiLegacy = 0x1004u;
constexpr uint16_t kPciDevVirtioRngLegacy  = 0x1005u;
constexpr uint16_t kPciDevVirtioNetModern  = 0x1041u;
constexpr uint16_t kPciDevVirtioBlkModern  = 0x1042u;
constexpr uint16_t kPciDevVirtioConsModern = 0x1043u;
constexpr uint16_t kPciDevVirtioRngModern  = 0x1044u;
constexpr uint16_t kPciDevVirtioGpuModern  = 0x1050u;
constexpr uint16_t kPciDevVirtioInpModern  = 0x1052u;

// Common QEMU / PC / PowerMac PCI Device IDs
constexpr uint16_t kPciDevIntelE1000       = 0x100Eu;
constexpr uint16_t kPciDevIntelE1000e      = 0x10D3u;
constexpr uint16_t kPciDevIntelE100        = 0x1229u; // Intel PRO/100 (82557/82558/82559, QEMU i82559b)
constexpr uint16_t kPciDevIntelE100ER      = 0x1209u; // Intel 82559ER (QEMU i82559er)
constexpr uint16_t kPciDevIntelE100_1029   = 0x1029u; // Intel 82559
constexpr uint16_t kPciDevIntelE100_1030   = 0x1030u; // Intel 82559 InBusiness
constexpr uint16_t kPciDevIntelE100_1039   = 0x1039u; // Intel ICH4 PRO/100 VE
constexpr uint16_t kPciDevIntelE100_1050   = 0x1050u; // Intel ICH5 PRO/100 VE
constexpr uint16_t kPciDevIntelE100_1064   = 0x1064u; // Intel ICH6/7 PRO/100 VE
constexpr uint16_t kPciDevIntelE100_2449   = 0x2449u; // Intel ICH2 PRO/100 VE
constexpr uint16_t kPciDevAmdPcnet32       = 0x2000u; // AMD Am79C970A/971/973 PCnet32 (QEMU -device pcnet)
constexpr uint16_t kPciDevAmdPcnetHome     = 0x2001u; // AMD Am79C978 HomePNA
constexpr uint16_t kPciDevIntelI440FX      = 0x1237u;
constexpr uint16_t kPciDevIntelPiix3Isa    = 0x7000u;
constexpr uint16_t kPciDevIntelPiix3Ide    = 0x7010u;
constexpr uint16_t kPciDevIntelPiix4Acpi   = 0x7113u;
constexpr uint16_t kPciDevIntelIch9Ahci    = 0x2922u;
constexpr uint16_t kPciDevIntelIchAc97     = 0x2415u; // Intel 82801AA AC'97 Audio (QEMU -device AC97)
constexpr uint16_t kPciDevIntelIch2Ac97    = 0x2445u; // Intel 82801BA/BAM AC'97 Audio
constexpr uint16_t kPciDevIntelIch4Ac97    = 0x24C5u; // Intel 82801DB/DBL/DBM AC'97 Audio
constexpr uint16_t kPciDevIntelIch5Ac97    = 0x24D5u; // Intel 82801EB/ER AC'97 Audio
constexpr uint16_t kPciDevIntelIch6Ac97    = 0x266Eu; // Intel 82801FB/FBM/FR/FW AC'97 Audio
constexpr uint16_t kPciDevIntelIch7Ac97    = 0x27DEu; // Intel 82801G (ICH7) AC'97 Audio
constexpr uint16_t kPciDevQemuPcieHost     = 0x0008u;
constexpr uint16_t kPciDevQemuXhci         = 0x000Du;
constexpr uint16_t kPciDevQemuNvme         = 0x0010u;
constexpr uint16_t kPciDevBochsVga         = 0x1111u;
constexpr uint16_t kPciDevRealtek8139      = 0x8139u;
constexpr uint16_t kPciDevMatrox1064SG     = 0x051Au; // Matrox Mystique (MGA-1064SG)
constexpr uint16_t kPciDevMatrox1064SG_2   = 0x051Eu; // Matrox Mystique 220 (MGA-1064SG)
constexpr uint16_t kPciDevMatrox2164W      = 0x051Bu; // Matrox Millennium II PCI (MGA-2164W)
constexpr uint16_t kPciDevMatrox2164W_AGP  = 0x051Fu; // Matrox Millennium II AGP (MGA-2164W)
constexpr uint16_t kPciDevMatroxG200_PCI   = 0x0520u; // Matrox Millennium G200 PCI
constexpr uint16_t kPciDevMatroxG200       = 0x0521u; // Matrox Millennium G200 AGP
constexpr uint16_t kPciDevMatroxG400       = 0x0525u; // Matrox Millennium G400 / G450
constexpr uint16_t kPciDevMatroxG550       = 0x2527u; // Matrox Millennium G550
constexpr uint16_t kPciDevRealtek8168      = 0x8168u;
constexpr uint16_t kPciDevRtl8111          = 0x8168u; // RTL8111/8168/8411 PCIe GbE
constexpr uint16_t kPciDevRtl8161          = 0x8161u; // RTL8111/8168 variant
constexpr uint16_t kPciDevRtl8136          = 0x8136u; // RTL8101E/8102E/8106E PCIe FE
constexpr uint16_t kPciDevRtl8169          = 0x8169u; // RTL8169 PCI GbE
constexpr uint16_t kPciDevRtl8167          = 0x8167u; // RTL8169SC/8110SC GbE
constexpr uint16_t kPciDev3Com3c905B       = 0x9055u; // 3Com 3c905B-TX Cyclone
constexpr uint16_t kPciDev3Com3c905BCombo  = 0x9058u; // 3Com 3c905B-Combo
constexpr uint16_t kPciDev3Com3c905BFx     = 0x905Au; // 3Com 3c905B-FX
constexpr uint16_t kPciDev3Com3c905C       = 0x9200u; // 3Com 3c905C-TX/TX-M Tornado
constexpr uint16_t kPciDev3Com3c920B       = 0x9201u; // 3Com 3c920B-EMB Tornado
constexpr uint16_t kPciDev3Com3c980        = 0x9805u; // 3Com 3c980-TX Server
constexpr uint16_t kPciDevViaRhine1        = 0x3043u; // VIA VT86C100A Rhine-I
constexpr uint16_t kPciDevViaRhine2        = 0x3065u; // VIA VT6102 Rhine-II
constexpr uint16_t kPciDevViaRhine3        = 0x3106u; // VIA VT6105/VT6105LOM Rhine-III
constexpr uint16_t kPciDevViaRhine3M       = 0x3053u; // VIA VT6105M Rhine-III Management
constexpr uint16_t kPciDevAtiR100Qd        = 0x5144u; // ATI Radeon 7200 (R100 QD)
constexpr uint16_t kPciDevAtiR100Qe        = 0x5145u; // ATI Radeon 7200 (R100 QE)
constexpr uint16_t kPciDevAtiR100Qf        = 0x5146u; // ATI Radeon 7200 (R100 QF)
constexpr uint16_t kPciDevAtiR100Qg        = 0x5147u; // ATI Radeon 7200 (R100 QG)
constexpr uint16_t kPciDevAtiRv100Qy       = 0x5159u; // ATI Radeon 7000/VE (RV100 QY)
constexpr uint16_t kPciDevAtiRv100Qz       = 0x515Au; // ATI Radeon 7000/VE (RV100 QZ)
constexpr uint16_t kPciDevAtiRn50          = 0x515Eu; // ATI ES1000 / RN50 (RV100)
constexpr uint16_t kPciDevAtiM6Ly          = 0x4C59u; // ATI Radeon Mobility M6 (RV100 LY)
constexpr uint16_t kPciDevAtiM6Lz          = 0x4C5Au; // ATI Radeon Mobility M6 (RV100 LZ)
constexpr uint16_t kPciDevAtiRv200         = 0x5157u; // ATI Radeon 7500 (RV200 QW)
constexpr uint16_t kPciDevAmdR600          = 0x9400u; // AMD Radeon HD 2900 XT (R600)
constexpr uint16_t kPciDevAmdRv610         = 0x94C1u; // AMD Radeon HD 2400 XT (RV610)
constexpr uint16_t kPciDevAmdRv610Pro      = 0x94C3u; // AMD Radeon HD 2400 PRO (RV610)
constexpr uint16_t kPciDevAmdRv630Xt       = 0x9588u; // AMD Radeon HD 2600 XT (RV630)
constexpr uint16_t kPciDevAmdRv630Pro      = 0x9589u; // AMD Radeon HD 2600 PRO (RV630)
constexpr uint16_t kPciDevAmdRv670Xt       = 0x9501u; // AMD Radeon HD 3870 (RV670)
constexpr uint16_t kPciDevAmdRv670Pro      = 0x9505u; // AMD Radeon HD 3850 (RV670)
constexpr uint16_t kPciDevAmdRv620         = 0x95C5u; // AMD Radeon HD 3450 (RV620)
constexpr uint16_t kPciDevAmdRv635         = 0x9598u; // AMD Radeon HD 3650 (RV635)
constexpr uint16_t kPciDevAmdRs780         = 0x9610u; // AMD Radeon HD 3200 IGP (RS780)
constexpr uint16_t kPciDevAmdRs780M        = 0x9612u; // AMD Radeon HD 3200 Mobile IGP (RS780M)
constexpr uint16_t kPciDevAmdRs880         = 0x9710u; // AMD Radeon HD 4200 IGP (RS880)
constexpr uint16_t kPciDevAmdRs880D        = 0x9715u; // AMD Radeon HD 4250 IGP (RS880)
constexpr uint16_t kPciDevAmdRv770Xt       = 0x9440u; // AMD Radeon HD 4870 (RV770)
constexpr uint16_t kPciDevAmdRv770Pro      = 0x9442u; // AMD Radeon HD 4850 (RV770)
constexpr uint16_t kPciDevAmdRv730Xt       = 0x9490u; // AMD Radeon HD 4670 (RV730)
constexpr uint16_t kPciDevAmdRv730Pro      = 0x9498u; // AMD Radeon HD 4650 (RV730)
constexpr uint16_t kPciDevAmdRv710         = 0x954Fu; // AMD Radeon HD 4350/4550 (RV710)
constexpr uint16_t kPciDevAmdRv740         = 0x94B3u; // AMD Radeon HD 4770 (RV740)
// AMD GCN (GFX6 SI / GFX7 CIK / GFX8 VI) representative PCI Device IDs
constexpr uint16_t kPciDevAmdTahiti        = 0x6798u; // AMD Radeon HD 7970 (SI Tahiti)
constexpr uint16_t kPciDevAmdPitcairn      = 0x6818u; // AMD Radeon HD 7870 (SI Pitcairn)
constexpr uint16_t kPciDevAmdVerde         = 0x683Du; // AMD Radeon HD 7770 (SI Cape Verde)
constexpr uint16_t kPciDevAmdOland         = 0x6610u; // AMD Radeon R7 250 (SI Oland)
constexpr uint16_t kPciDevAmdHainan        = 0x6660u; // AMD Radeon HD 8670M (SI Hainan)
constexpr uint16_t kPciDevAmdBonaire       = 0x6658u; // AMD Radeon R7 260X (CIK Bonaire)
constexpr uint16_t kPciDevAmdHawaii        = 0x67B0u; // AMD Radeon R9 290X (CIK Hawaii)
constexpr uint16_t kPciDevAmdKabini        = 0x9830u; // AMD Radeon HD 8400 / 8400E (CIK Kabini)
constexpr uint16_t kPciDevAmdKaveri        = 0x1304u; // AMD Radeon R7 (CIK Kaveri)
constexpr uint16_t kPciDevAmdMullins       = 0x9850u; // AMD Radeon R3 (CIK Mullins)
constexpr uint16_t kPciDevAmdTopaz         = 0x6900u; // AMD Radeon R7 M260 (VI Topaz/Iceland)
constexpr uint16_t kPciDevAmdTonga         = 0x6939u; // AMD Radeon R9 285/380 (VI Tonga)
constexpr uint16_t kPciDevAmdFiji          = 0x7300u; // AMD Radeon R9 Fury (VI Fiji)
constexpr uint16_t kPciDevAmdPolaris10     = 0x67DFu; // AMD Radeon RX 480/580 (VI Polaris 10)
constexpr uint16_t kPciDevAmdPolaris11     = 0x67FFu; // AMD Radeon RX 460/560 (VI Polaris 11)
constexpr uint16_t kPciDevAmdPolaris12     = 0x699Fu; // AMD Radeon RX 550 (VI Polaris 12)
constexpr uint16_t kPciDevAmdCarrizo       = 0x9874u; // AMD Radeon R7 (VI Carrizo)
constexpr uint16_t kPciDevAmdStoney        = 0x98E4u; // AMD Radeon R4/R5 (VI Stoney)

// NVIDIA GF100 (chipset 0xC0: GTX 465/470/480, Quadro/Tesla 4000-6000); the driver verifies PMC_BOOT_0.
inline constexpr bool pci_is_nv_gf100(uint16_t did) { return did >= 0x06C0u && did <= 0x06DFu; }

inline constexpr bool pci_is_amd_gcn_si(uint16_t did) {
    return (did >= 0x6780u && did <= 0x679Fu) || // Tahiti
           (did >= 0x6800u && did <= 0x683Fu) || // Pitcairn / Verde
           (did >= 0x6600u && did <= 0x663Fu) || // Oland
           (did >= 0x6660u && did <= 0x666Fu);   // Hainan
}

inline constexpr bool pci_is_amd_gcn_cik(uint16_t did) {
    return (did >= 0x6640u && did <= 0x665Fu) || // Bonaire
           (did >= 0x67A0u && did <= 0x67BFu) || // Hawaii
           (did >= 0x9830u && did <= 0x983Fu) || // Kabini (HD 8400E etc.)
           (did >= 0x1304u && did <= 0x131Du) || // Kaveri
           (did >= 0x9850u && did <= 0x985Fu);   // Mullins
}

inline constexpr bool pci_is_amd_gcn_vi(uint16_t did) {
    return (did >= 0x6900u && did <= 0x693Fu) || // Topaz / Tonga
           (did == 0x7300u)                   || // Fiji
           (did >= 0x67C0u && did <= 0x67FFu) || // Polaris 10 / 11
           (did >= 0x6980u && did <= 0x699Fu) || // Polaris 12
           (did >= 0x9870u && did <= 0x987Fu) || // Carrizo
           (did == 0x98E4u);                     // Stoney
}

inline constexpr bool pci_is_amd_gcn(uint16_t did) {
    return pci_is_amd_gcn_si(did) || pci_is_amd_gcn_cik(did) || pci_is_amd_gcn_vi(did);
}
constexpr uint16_t kPciDevIntelI915G       = 0x2582u; // Intel 915G (Gen3 GMA 900)
constexpr uint16_t kPciDevIntelI915GV      = 0x258Au; // Intel E7221 / 915GV (Gen3)
constexpr uint16_t kPciDevIntelI915GM      = 0x2592u; // Intel 915GM/GMS (Gen3 GMA 900)
constexpr uint16_t kPciDevIntelI945G       = 0x2772u; // Intel 945G (Gen3 GMA 950)
constexpr uint16_t kPciDevIntelI945GM      = 0x27A2u; // Intel 945GM/GMS (Gen3 GMA 950)
constexpr uint16_t kPciDevIntelI945GME     = 0x27AEu; // Intel 945GME (Gen3 GMA 950)
constexpr uint16_t kPciDevIntelQ35         = 0x29B2u; // Intel Q35 (Gen3 GMA 3100)
constexpr uint16_t kPciDevIntelG33         = 0x29C2u; // Intel G33/G31 (Gen3 GMA 3100)
constexpr uint16_t kPciDevIntelQ33         = 0x29D2u; // Intel Q33 (Gen3 GMA 3100)
constexpr uint16_t kPciDevIntelPnvD        = 0xA001u; // Intel Pineview Desktop (Gen3 GMA 3150)
constexpr uint16_t kPciDevIntelPnvM        = 0xA011u; // Intel Pineview Mobile (Gen3 GMA 3150)
constexpr uint16_t kPciDevIntelI946GZ      = 0x2972u; // Intel 946GZ (Gen4 GMA 3000)
constexpr uint16_t kPciDevIntelG35         = 0x2982u; // Intel G35 (Gen4 GMA X3500)
constexpr uint16_t kPciDevIntelQ965        = 0x2992u; // Intel Q965/Q963 (Gen4 GMA 3000)
constexpr uint16_t kPciDevIntelG965        = 0x29A2u; // Intel G965 (Gen4 GMA X3000)
constexpr uint16_t kPciDevIntelGM965       = 0x2A02u; // Intel GM965/GL960 (Gen4 GMA X3100)
constexpr uint16_t kPciDevIntelGME965      = 0x2A12u; // Intel GME965/GLE960 (Gen4 GMA X3100)
constexpr uint16_t kPciDevIntelGM45        = 0x2A42u; // Intel GM45/GS45/GL40 (Gen4.5 GMA 4500MHD)
constexpr uint16_t kPciDevIntelEgl         = 0x2E02u; // Intel Eaglelake IGD (Gen4.5)
constexpr uint16_t kPciDevIntelQ45         = 0x2E12u; // Intel Q45/Q43 (Gen4.5 GMA 4500)
constexpr uint16_t kPciDevIntelG45         = 0x2E22u; // Intel G45/G43 (Gen4.5 GMA X4500HD)
constexpr uint16_t kPciDevIntelG41         = 0x2E32u; // Intel G41 (Gen4.5 GMA X4500)
constexpr uint16_t kPciDevIntelB43         = 0x2E42u; // Intel B43 (Gen4.5 GMA 4500)
constexpr uint16_t kPciDevIntelB43Rev      = 0x2E92u; // Intel B43 rev (Gen4.5 GMA 4500)
constexpr uint16_t kPciDevAppleUniNorth    = 0x001Fu;
constexpr uint16_t kPciDevAppleUniNorth2   = 0x0020u;
constexpr uint16_t kPciDevAppleSungem      = 0x0021u;
constexpr uint16_t kPciDevAppleSungem2     = 0x0032u;
constexpr uint16_t kPciDevAppleK2Gmac      = 0x004Cu;
constexpr uint16_t kPciDevAppleKeyLargo    = 0x0022u;
constexpr uint16_t kPciDevAppleOhciUsb     = 0x0019u;
constexpr uint16_t kPciDevAppleOhciUsb2    = 0x003Fu;

// PCI Base Class Codes
constexpr uint8_t kPciClassStorage    = 0x01u;
constexpr uint8_t kPciClassNetwork    = 0x02u;
constexpr uint8_t kPciClassDisplay    = 0x03u;
constexpr uint8_t kPciClassMultimedia = 0x04u;
constexpr uint8_t kPciClassBridge     = 0x06u;
constexpr uint8_t kPciClassSerial     = 0x0Cu;

inline const char* pci_device_name(uint16_t vendor, uint16_t device, uint8_t cls, uint8_t sub) {
    if (vendor == kPciVendVirtio) {
        switch (device) {
            case kPciDevVirtioNetLegacy:
            case kPciDevVirtioNetModern:  return "virtio-net";
            case kPciDevVirtioBlkLegacy:
            case kPciDevVirtioBlkModern:  return "virtio-blk";
            case kPciDevVirtioBalLegacy:  return "virtio-balloon";
            case kPciDevVirtioConsLegacy:
            case kPciDevVirtioConsModern: return "virtio-console";
            case kPciDevVirtioScsiLegacy: return "virtio-scsi";
            case kPciDevVirtioRngLegacy:
            case kPciDevVirtioRngModern:  return "virtio-rng";
            case kPciDevVirtioGpuModern:  return "virtio-gpu";
            case kPciDevVirtioInpModern:  return "virtio-input";
            default:                      return "virtio-dev";
        }
    }
    if (vendor == kPciVendIntel) {
        switch (device) {
            case kPciDevIntelE1000:     return "intel-e1000";
            case kPciDevIntelE1000e:    return "intel-e1000e";
            case kPciDevIntelI440FX:    return "i440fx-host";
            case kPciDevIntelPiix3Isa:  return "piix3-isa";
            case kPciDevIntelPiix3Ide:  return "piix3-ide";
            case kPciDevIntelPiix4Acpi: return "piix4-acpi";
            case kPciDevIntelIch9Ahci:  return "ich9-ahci";
            case kPciDevIntelI946GZ:
            case kPciDevIntelG35:
            case kPciDevIntelQ965:
            case kPciDevIntelG965:
            case kPciDevIntelGM965:
            case kPciDevIntelGME965:    return "intel-i965";
            case kPciDevIntelGM45:
            case kPciDevIntelEgl:
            case kPciDevIntelQ45:
            case kPciDevIntelG45:
            case kPciDevIntelG41:
            case kPciDevIntelB43:
            case kPciDevIntelB43Rev:    return "intel-g45";
            default: break;
        }
    }
    if (vendor == kPciVendQemu) {
        switch (device) {
            case kPciDevQemuPcieHost: return "qemu-pcie-host";
            case kPciDevQemuXhci:     return "qemu-xhci";
            case kPciDevQemuNvme:     return "qemu-nvme";
            default: break;
        }
    }
    if (vendor == kPciVendBochs && device == kPciDevBochsVga) return "qemu-vga";
    if (vendor == kPciVendMatrox) {
        switch (device) {
            case kPciDevMatrox1064SG:
            case kPciDevMatrox1064SG_2: return "matrox-1064sg";
            case kPciDevMatrox2164W:
            case kPciDevMatrox2164W_AGP: return "matrox-2164w";
            case kPciDevMatroxG200_PCI:
            case kPciDevMatroxG200: return "matrox-g200";
            case kPciDevMatroxG400: return "matrox-g400";
            case kPciDevMatroxG550: return "matrox-g550";
            default: return "matrox-mga";
        }
    }
    if (vendor == kPciVendRealtek) {
        switch (device) {
            case kPciDevRealtek8139: return "rtl8139";
            case kPciDevRtl8111:
            case kPciDevRtl8161:
            case kPciDevRtl8136:
            case kPciDevRtl8169:
            case kPciDevRtl8167:     return "rtl8111";
            default: break;
        }
    }
    if (vendor == kPciVend3Com) {
        switch (device) {
            case kPciDev3Com3c905C:      return "3com-3c905c";
            case kPciDev3Com3c905B:
            case kPciDev3Com3c905BCombo:
            case kPciDev3Com3c905BFx:    return "3com-3c905b";
            case kPciDev3Com3c920B:      return "3com-3c920b";
            case kPciDev3Com3c980:       return "3com-3c980";
            default:                     return "3com-nic";
        }
    }
    if (vendor == kPciVendVia) {
        switch (device) {
            case kPciDevViaRhine1:       return "via-rhine1";
            case kPciDevViaRhine2:       return "via-rhine2";
            case kPciDevViaRhine3:       return "via-rhine3";
            case kPciDevViaRhine3M:      return "via-rhine3m";
            default: break;
        }
    }
    if (vendor == kPciVendAti) {
        switch (device) {
            case kPciDevAtiRv100Qy:
            case kPciDevAtiRv100Qz:      return "ati-radeon-rv100";
            case kPciDevAtiM6Ly:
            case kPciDevAtiM6Lz:         return "ati-radeon-m6";
            case kPciDevAtiRv200:        return "ati-radeon-rv200";
            case kPciDevAmdR600:         return "amd-r600";
            case kPciDevAmdRv610:
            case kPciDevAmdRv610Pro:     return "amd-rv610";
            case kPciDevAmdRv630Xt:
            case kPciDevAmdRv630Pro:     return "amd-rv630";
            case kPciDevAmdRv670Xt:
            case kPciDevAmdRv670Pro:     return "amd-rv670";
            case kPciDevAmdRv620:        return "amd-rv620";
            case kPciDevAmdRv635:        return "amd-rv635";
            case kPciDevAmdRs780:
            case kPciDevAmdRs780M:       return "amd-rs780";
            case kPciDevAmdRs880:
            case kPciDevAmdRs880D:       return "amd-rs880";
            case kPciDevAmdRv770Xt:
            case kPciDevAmdRv770Pro:     return "amd-rv770";
            case kPciDevAmdRv730Xt:
            case kPciDevAmdRv730Pro:     return "amd-rv730";
            case kPciDevAmdRv710:        return "amd-rv710";
            case kPciDevAmdRv740:        return "amd-rv740";
            default:
                if (device >= 0x9830u && device <= 0x983Fu) return "amd-kabini";
                if (device >= 0x1304u && device <= 0x131Du) return "amd-kaveri";
                if (device >= 0x9850u && device <= 0x985Fu) return "amd-mullins";
                if (pci_is_amd_gcn_si(device))              return "amd-gcn-si";
                if (pci_is_amd_gcn_cik(device))             return "amd-gcn-cik";
                if (pci_is_amd_gcn_vi(device))              return "amd-gcn-vi";
                return "ati-radeon";
        }
    }
    if (vendor == kPciVendAli) {
        switch (device) {
            case kPciDevAliM5455:        return "ali-m5455-ac97";
            default: break;
        }
    }
    if (vendor == kPciVendApple) {
        switch (device) {
            case kPciDevAppleUniNorth:
            case kPciDevAppleUniNorth2: return "uninorth-host";
            case kPciDevAppleSungem:    return "apple-sungem";
            case kPciDevAppleKeyLargo:  return "keylargo-macio";
            case kPciDevAppleOhciUsb:
            case kPciDevAppleOhciUsb2:  return "keylargo-usb";
            default: break;
        }
    }
    switch (cls) {
        case kPciClassStorage:    return (sub == 0x08u) ? "nvme-blk" : (sub == 0x06u ? "ahci-blk" : "pci-storage");
        case kPciClassNetwork:    return "pci-net";
        case kPciClassDisplay:    return "pci-display";
        case kPciClassMultimedia: return "pci-audio";
        case kPciClassBridge:     return (sub == 0x00u) ? "host-bridge" : "pci-bridge";
        case kPciClassSerial:     return (sub == 0x03u) ? "usb-ctrl" : "serial-ctrl";
        default:                  return "pci-dev";
    }
}

} // namespace abi
