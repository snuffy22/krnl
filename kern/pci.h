// PCI BAR decoding, PCIe extended capability walking and Resizable BAR support
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "abi/pci.h"
#include "hal/hal.h"

namespace kern::pci {

struct Bdf {
    uint8_t bus;
    uint8_t slot;
    uint8_t func;
};

struct Bar {
    uint64_t addr;
    uint64_t size;
    uint32_t flags; // abi::kPciBarIo / kPciBarMem64 / kPciBarPrefetch / kPciBarResized
};

// Inclusive bus address range; empty if base > limit.
struct Range {
    uint64_t base;
    uint64_t limit;
    bool contains(uint64_t a, uint64_t size) const {
        return base <= limit && size != 0 && a >= base && a + size - 1u >= a && a + size - 1u <= limit;
    }
};

// Number of BAR slots of a header type (6 for endpoints, 2 for PCI-to-PCI bridges, 1 for CardBus bridges).
inline uint32_t bar_count(uint8_t hdr_type) { return hdr_type == 0 ? 6u : (hdr_type == 1 ? 2u : (hdr_type == 2 ? 1u : 0u)); }

// Decode and size all BARs with I/O and memory decoding disabled; 64-bit BARs are sized over both dwords.
void probe_bars(const hal::HalOps& hal, Bdf f, uint8_t hdr_type, Bar* bars);

// Offset of extended capability `id` after `start` (0 = from the beginning), or 0 if absent.
uint16_t find_ext_cap(const hal::HalOps& hal, Bdf f, uint16_t id, uint16_t start = 0);

// PCI Express link below a root or downstream port: speed codes 1 .. 6 = 2.5, 5, 8, 16, 32, 64 GT/s.
struct Link {
    uint8_t speed, width;         // negotiated
    uint8_t max_speed, max_width; // of the port
};
// False for other functions, and for ports without an active link.
bool port_link(const hal::HalOps& hal, Bdf f, uint16_t pcie_cap, Link& l);
const char* link_speed_name(uint8_t code);

// Memory windows forwarded downstream by a type 1 bridge.
Range bridge_mem_window(const hal::HalOps& hal, Bdf f);
Range bridge_pref_window(const hal::HalOps& hal, Bdf f);

struct UsbRoute {
    Bdf bridges[2], controller;
    bool switched;
    Range mem;
};
bool usb_route(const hal::HalOps& hal, Bdf root, UsbRoute& path);

// True if [base, base + size) collides with anything other than BAR `bar` of the device being resized.
using BusyFn = bool (*)(void* ctx, uint32_t bar, uint64_t base, uint64_t size);

struct RebarResult {
    enum Status : uint8_t { kResized, kAtMax, kNoFit, kNoWindow, kFailed };
    Status   status;
    uint8_t  bar;
    uint64_t old_size;
    uint64_t max_size;
    uint64_t new_size;
    uint64_t new_addr;
};

// Grow every BAR listed in the Resizable BAR capability at `cap` to the largest supported size
// that fits into whichever upstream window holds it. Returns the number of results written.
uint32_t rebar_grow(const hal::HalOps& hal, Bdf f, uint16_t cap, Bar* bars,
                    const Range* windows, uint32_t nwindows, BusyFn busy, void* ctx,
                    RebarResult* out, uint32_t max_out);

// Enumerated function; parents precede their children, parent < 0 on a root bus.
struct Node {
    Bdf      f;
    int32_t  parent;
    uint8_t  hdr_type;
    Bar*     bars;
};

struct CfgChange {
    Bdf      f;
    uint16_t reg;
    uint32_t old_val;
    uint32_t val;
    uint32_t readback;
    bool     ok; // all writable bits read back as written
};

struct AssignResult {
    enum Status : uint8_t { kAssigned, kNoSpace, kWriteFailed };
    Status   status;
    size_t   node;
    uint32_t bar;
    uint64_t addr;
};

struct Topology {
    const Node*  nodes;
    size_t       count;
    const Range* host;      // ranges the CPU routes to the root bus
    size_t       nhost;
    const Range* reserved;  // ranges inside of them that are in use by the platform
    size_t       nreserved;
    void (*on_write)(void* ctx, const CfgChange& c);
    void (*on_result)(void* ctx, const AssignResult& r);
    void*        ctx;
};

// Place every memory BAR the firmware left at 0 and open the windows of all bridges above it.
// Assigned BARs never move; a placement that does not read back is rolled back.
void assign_unset_bars(const hal::HalOps& hal, const Topology& t);

} // namespace kern::pci
