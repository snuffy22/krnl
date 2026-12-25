// Navi 23 and GFX11 power management firmware messages
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <stdint.h>

namespace fb::rdna {

struct Device;

struct AtomBoot {
    uint32_t gfx_mhz = 0, mem_mhz = 0, ppt_id = 0;
    uint32_t pp_offset = 0, dpm_offset = 0;
    uint32_t powerplay = 0, smc_dpm = 0; // raw ATOM table headers (revision and length)
};

bool atom_boot_info(const uint8_t* rom, uint32_t size, AtomBoot& out);

struct SmuState {
    AtomBoot boot;
    uint64_t board_features = 0;
    uint32_t board_w = 0, dpm_step = 0;
    uint32_t rom_signature = 0;
    bool boot_valid = false;
    uint32_t flags = 0, version = 0, scpm = 0, response = 0;
    uint64_t features = 0;
    uint32_t driver_if = 0, metrics = 0; // Navi 23 private VRAM offset
};

struct SmuMetrics {
    uint32_t gfx_mhz, mem_mhz, busy_pct, socket_w, edge_c, hotspot_c, fan_rpm, vcn_pct;
};

// Use only a validated stock ROM table with its own board settings.
bool smu_board_table(const uint8_t* rom, uint32_t size, SmuState& s, volatile uint32_t* dest);
void smu_init_navi23(Device& d);
bool smu_metrics_navi23(Device& d, SmuMetrics& out);

// Send one message through the MP1 mailbox. Returns the SMU response code,
// 1 on success, and the returned parameter in *out.
uint32_t smu_message(Device& d, uint32_t msg, uint32_t param, uint32_t* out = nullptr);

// Enable the SMU features after the PSP started the PMFW. The GFX IMU
// feature powers up the GC, which the RLC autoload waits for. Without
// SCPM the driver selects the allowed features, with SCPM the PSP does.
const char* smu_start(Device& d, uint64_t vram_size, SmuState& s);

} // namespace fb::rdna
