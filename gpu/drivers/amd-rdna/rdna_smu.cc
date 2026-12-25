// Navi 23 and GFX11 power management firmware messages
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/amd-rdna/rdna_smu.h"
#include "drivers/amd-rdna/rdna_device.h"
#include "drivers/amd-rdna/rdna_gfx11.h"
#include "abi/endian.h"

namespace fb::rdna {
namespace {

// smu_v13_0_7_ppsmc.h, mp_13_0_0_offset.h (MP1 segment 0)
constexpr uint32_t kMsgReg = 0x282, kParamReg = 0x292, kRespReg = 0x29a;
constexpr uint32_t kGetSmuVersion = 0x2, kAllowedLow = 0x4, kAllowedHigh = 0x5, kEnableAll = 0x6;
constexpr uint32_t kRunningLow = 0xc, kRunningHigh = 0xd, kDisallowGfxOff = 0x29;
constexpr uint32_t kFirmwareFlags = 0x03b00000u | 0x3010024u; // SMN byte address
constexpr uint32_t kRespOk = 1;
constexpr unsigned kGfxImu = 37, kGfxOff = 19;

// FW_DATA_READ, DPM_GFXCLK, DPM_SOCCLK, DPM_MP0CLK, THROTTLERS, VR0HOT,
// FW_CTF, FAN_CONTROL, GFX_IMU and MEM_TEMP_READ. No GFXOFF, BACO or deep sleep.
constexpr uint64_t kAllowed = 1ull << 0 | 1ull << 1 | 1ull << 5 | 1ull << 6 | 1ull << 24 | 1ull << 28 |
                              1ull << 29 | 1ull << 30 | 1ull << kGfxImu | 1ull << 47;

// PSP runtime database below the end of VRAM (amdgpu_psp.h).
constexpr uint64_t kRuntimeDb = 0x100000;
constexpr uint32_t kDbCookie = 0x0ed5, kDbScpm = 6, kDbMaxEntries = 0x40;

uint32_t scpm_status(Device& d, uint64_t vram_size) {
    if (vram_size < kRuntimeDb) return 0;
    const uint64_t db = vram_size - kRuntimeDb;
    uint8_t head[8];
    d.vram_read(db, head, sizeof(head));
    const uint32_t count = abi::rd_le32(head + 4) & 0xffffu;
    if ((abi::rd_le32(head) & 0xffffu) != kDbCookie || count >= kDbMaxEntries) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t entry[8];
        d.vram_read(db + 8 + 8 * i, entry, sizeof(entry));
        const uint32_t where = abi::rd_le32(entry + 4);
        if (abi::rd_le32(entry) != kDbScpm || (where >> 16) < 4) continue;
        uint8_t status[4];
        d.vram_read(db + (where & 0xffffu), status, sizeof(status));
        return abi::rd_le32(status);
    }
    return 0;
}

} // namespace

uint32_t smu_message(Device& d, uint32_t msg, uint32_t param, uint32_t* out) {
    // mp_11_0_offset.h: C2PMSG 66/82/90 match the SMU 13 offsets.
    const bool navi23 = d.isa == Isa::kGfx103;
    const uint32_t mp1 = d.ip.base(kHwMp1, 0);
    if (!mp1 || (navi23 && mp1 != 0x16000)) return 0;
    // The previous message must have completed before the next one.
    auto poll = [&] {
        for (unsigned i = 0; i < 2000 && !d.read(mp1 + kRespReg); ++i) d.delay(navi23 && msg != 0x36 && msg != 6 && msg != 7 ? 10 : 1000);
        return d.read(mp1 + kRespReg);
    };
    const uint32_t previous = poll();
    if (!previous || previous == UINT32_MAX) return previous;
    d.write(mp1 + kRespReg, 0);
    d.write(mp1 + kParamReg, param);
    d.write(mp1 + kMsgReg, msg);
    const uint32_t resp = poll();
    if (out) *out = d.read(mp1 + kParamReg);
    return resp;
}

static bool running_features(Device& d, SmuState& s) {
    uint32_t lo = 0, hi = 0;
    if ((s.response = smu_message(d, kRunningLow, 0, &lo)) != kRespOk ||
        (s.response = smu_message(d, kRunningHigh, 0, &hi)) != kRespOk) return false;
    s.features = lo | uint64_t{hi} << 32;
    return true;
}

// ATOM ROM header and master data table v2.1 (atom.h, atomfirmware.h).
// FirmwareInfo v3 stores clock defaults in units of 10 kHz. A nonzero
// PowerPlay ID selects the SMC file instead of the ROM's PowerPlayInfo.
bool atom_boot_info(const uint8_t* rom, uint32_t size, AtomBoot& out) {
    if (!rom || size < 0x4a || abi::rd_le16(rom) != 0xaa55) return false;
    auto table = [&](uint32_t at, uint32_t minimum) -> const uint8_t* {
        if (!at || at > size || size - at < minimum) return nullptr;
        const uint32_t bytes = abi::rd_le16(rom + at);
        return bytes >= minimum && bytes <= size - at ? rom + at : nullptr;
    };
    const auto* header = table(abi::rd_le16(rom + 0x48), 0x22);
    if (!header || abi::rd_le32(header + 4) != 0x4d4f5441) return false;
    const auto* master = table(abi::rd_le16(header + 0x20), 36);
    if (!master || master[2] != 2 || master[3] != 1) return false;
    const auto* fw = table(abi::rd_le16(master + 12), 16);
    if (!fw || fw[2] != 3 || fw[3] > 4 || (fw[3] >= 3 && abi::rd_le16(fw) < 64)) return false;
    const auto* pp = table(abi::rd_le16(master + 34), 4);
    const auto* dpm = table(abi::rd_le16(master + 8), 4);
    out = {abi::rd_le32(fw + 8) / 100, abi::rd_le32(fw + 12) / 100,
           fw[3] >= 3 ? abi::rd_le32(fw + 60) : 0, abi::rd_le16(master + 34), abi::rd_le16(master + 8),
           pp ? abi::rd_le32(pp) : 0, dpm ? abi::rd_le32(dpm) : 0};
    return true;
}

// Dimgrey Cavefish SMU11 PPTable_t. Keep firmware thermal, fan,
// voltage and current protections. No link, memory, GFXOFF or sleep
// transitions while the firmware display plane is in use.
constexpr uint64_t kRequired = (3ull << 32) | 0x83000002u; // FAN, THERMAL, CTF, TDC, PPT, GFXCLK
constexpr uint64_t kPolicy = kRequired | 0x20000065u | (0x460ull << 32);

bool smu_board_table(const uint8_t* rom, uint32_t size, SmuState& s, volatile uint32_t* dest) {
    AtomBoot b{};
    if (!dest || !atom_boot_info(rom, size, b) || b.ppt_id ||
        b.powerplay != 0x001209a6 || b.smc_dpm != 0x09040128) return false;
    const auto* pp = rom + b.pp_offset;
    if (pp[4] != 2 || abi::rd_le16(pp + 5) != 802) return false;
    const auto* sku = pp + 802;
    const auto* board = rom + b.dpm_offset + 4;
    if (abi::rd_le32(sku) != 6) return false;
    s.board_features = abi::rd_le32(sku + 4) | (uint64_t{abi::rd_le32(sku + 8)} << 32);
    s.board_w = abi::rd_le16(sku + 12);
    if ((s.board_features & kRequired) != kRequired || !s.board_w || s.board_w > 160 ||
        !abi::rd_le16(sku + 44) || !abi::rd_le16(sku + 46) || !abi::rd_le16(sku + 52) ||
        !abi::rd_le16(sku + 54) || !abi::rd_le16(sku + 1018)) return false;
    // Replace only I2cControllers through BoardReserved, as in
    // sienna_cichlid_append_powerplay_table. Preserve MMHUB padding.
    for (unsigned i = 0; i < 1668; i += 4) {
        const auto* src = i >= 1344 && i < 1636 ? board + (i - 1344) : sku + i;
        dest[i / 4] = abi::cpu_to_le32(abi::rd_le32(src));
    }
    return true;
}

static void read_boot_info(Device& d, SmuState& s, gpu::Vec<uint8_t>& rom) {
    // amdgpu_soc15_read_bios_from_rom: ROM_DATA auto-increments. Only
    // change the ROM read cursor. All ATOM table pointers are 16-bit.
    const uint32_t base = d.ip.base(kHwSmuio, 0), ver = d.ip.version(kHwSmuio);
    if (base != 0x16800) return;
    uint32_t index = 0;
    switch (ver) {
        case ip_version(11, 0, 6):
        case ip_version(11, 0, 10):
        case ip_version(11, 0, 11): index = base + 0xe5; break;
        case ip_version(11, 0, 7):
        case ip_version(11, 0, 8): index = base + 0xe4; break;
        default: return;
    }
    if (!rom.resize(65536)) return;
    d.write(index, 0);
    s.rom_signature = d.read(index + 1);
    if ((s.rom_signature & 0xffff) != 0xaa55) return;
    abi::wr_le32(rom.data(), s.rom_signature);
    for (uint32_t i = 4; i < rom.size(); i += 4) abi::wr_le32(rom.data() + i, d.read(index + 1));
    s.boot_valid = atom_boot_info(rom.data(), 65536, s.boot);
}

// SMU 11.0.12 uses the smu_v11_0_7_ppsmc.h message set. Require
// Dimgrey Cavefish's driver interface before requesting a table transfer.
void smu_init_navi23(Device& d) {
    auto& s = d.smu;
    if (d.isa != Isa::kGfx103 || s.metrics || d.ip.version(kHwMp1) != ip_version(11, 0, 12)) return;
    gpu::Vec<uint8_t> rom;
    read_boot_info(d, s, rom);
    s.scpm = scpm_status(d, uint64_t{d.read(d.regs.memsize)} << 20);
    auto send = [&](uint32_t msg, uint32_t param, uint32_t* out = nullptr) {
        return (s.response = smu_message(d, msg, param, out)) == kRespOk;
    };
    if (!send(kGetSmuVersion, 0, &s.version) || !send(3, 0, &s.driver_if)) return;
    // Linux sienna_cichlid_get_smu_metrics_data selects V2 for Dimgrey
    // Cavefish >= 0x3b2300. FW 0x3b3200 reports IF 0x13 instead of 0xf.
    if (s.version >> 16 != 0x3b || (s.driver_if != 0xf && !(s.driver_if == 0x13 && s.version == 0x3b3200))) return;
    if (!running_features(d, s)) return;
    // One dedicated page, never exported as a BO, even on a late response.
    const uint32_t page = d.alloc(4096, 4096);
    if (!page) return;
    // A firmware success response without a DMA must not expose stale VRAM.
    auto* table = reinterpret_cast<volatile uint32_t*>(d.vram + page);
    for (unsigned i = 0; i < 38; ++i) table[i] = 0; // through V2 VcnActivityPercentage
    d.flush();
    const uint64_t mc = d.mc + page;
    if (!send(0xe, static_cast<uint32_t>(mc >> 32)) || !send(0xf, static_cast<uint32_t>(mc))) return;
    s.metrics = page;
    if (s.scpm || s.features || !s.boot_valid || s.version != 0x3b3200 || s.driver_if != 0x13) return;
    s.dpm_step = 1;
    if (!smu_board_table(rom.data(), rom.size(), s, table)) return;
    d.flush();
    s.dpm_step = 2;
    if (!send(0x13, 0)) return; // TransferTableDram2Smu(TABLE_PPTABLE)
    s.dpm_step = 3;
    if (!send(0x36, 0)) return; // RunDcBtc
    const uint64_t mask = s.board_features & kPolicy;
    s.dpm_step = 4;
    if (!send(kAllowedHigh, static_cast<uint32_t>(mask >> 32)) ||
        !send(kAllowedLow, static_cast<uint32_t>(mask))) return;
    s.dpm_step = 5;
    if (!send(kEnableAll, 0)) return;
    if (!running_features(d, s) || (s.features & kRequired) != kRequired || (s.features & ~mask)) {
        if (send(7, 0)) running_features(d, s); // DisableAll, initially idle
        return;
    }
    s.dpm_step = 6;
}

bool smu_metrics_navi23(Device& d, SmuMetrics& out) {
    auto& s = d.smu;
    if (d.isa != Isa::kGfx103 || !s.metrics || s.response != kRespOk || d.base.hw_lost) return false;
    // TransferTableSmu2Dram(TABLE_SMU_METRICS). The first fields of
    // SmuMetrics_t through V4 in smu11_driver_if_sienna_cichlid.h agree:
    // 13 current clocks, six 16-bit averages, activity, voltages and power.
    if ((s.response = smu_message(d, 0x12, 5)) != kRespOk) return false;
    d.invalidate();
    const auto* table = reinterpret_cast<const volatile uint32_t*>(d.vram + s.metrics);
    auto word = [&](uint32_t i) { return abi::le32_to_cpu(table[i]); };
    const uint32_t power = word(18);
    // On MP1 11.0.12 the V2 table adds 20 bytes of throttling data
    // before CurrFanSpeed and the combined VCN activity percentage.
    const unsigned extra = s.version >= 0x3b2300 ? 5 : 0;
    out = {word(0), word(2), word(16) & 0xffffu, power & 0xffffu, power >> 16, word(19) & 0xffffu,
           word(25 + extra) >> 16, word(32 + extra) & 0xffffu};
    return out.gfx_mhz && out.gfx_mhz < 10000 && out.mem_mhz < 10000 && out.busy_pct <= 100;
}

const char* smu_start(Device& d, uint64_t vram_size, SmuState& s) {
    if (!d.ip.base(kHwMp1, 0)) return "SMU register base";
    // Navi 33 reads MP1_FIRMWARE_FLAGS as 0 through RSMU while the PMFW
    // answers its mailbox. Its version reply proves the firmware is running.
    s.flags = pcie_read(d, kFirmwareFlags / 4u);
    s.scpm = scpm_status(d, vram_size);
    if ((s.response = smu_message(d, kGetSmuVersion, 0, &s.version)) != kRespOk) return "SMU firmware not running";
    if (!running_features(d, s)) return "SMU feature status";
    if (!(s.features >> kGfxImu & 1u)) {
        if (!s.scpm && ((s.response = smu_message(d, kAllowedHigh, static_cast<uint32_t>(kAllowed >> 32))) != kRespOk ||
                        (s.response = smu_message(d, kAllowedLow, static_cast<uint32_t>(kAllowed))) != kRespOk))
            return "SMU allowed features";
        if ((s.response = smu_message(d, kEnableAll, 0)) != kRespOk) return "SMU feature enable";
        if (!running_features(d, s)) return "SMU feature status";
        if (!(s.features >> kGfxImu & 1u)) return "SMU GFX IMU feature off";
    }
    // The driver accesses GC registers at any time: keep the GC powered.
    if (s.features >> kGfxOff & 1u && (s.response = smu_message(d, kDisallowGfxOff, 0)) != kRespOk)
        return "SMU GFXOFF";
    return nullptr;
}

} // namespace fb::rdna
