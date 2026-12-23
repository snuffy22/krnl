// PCI BAR decoding, PCIe extended capability walking and Resizable BAR support
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "pci.h"

namespace kern::pci {

namespace {

uint32_t rd(const hal::HalOps& hal, Bdf f, uint16_t off) { return hal.pci_read32(f.bus, f.slot, f.func, off); }
void wr(const hal::HalOps& hal, Bdf f, uint16_t off, uint32_t v) { hal.pci_write32(f.bus, f.slot, f.func, off, v); }

uint16_t bar_reg(uint32_t i) { return static_cast<uint16_t>(abi::kPciRegBar0 + i * 4u); }

// Size BAR i (decoding must be off); returns the number of BAR slots it occupies.
uint32_t size_bar(const hal::HalOps& hal, Bdf f, uint32_t i, uint32_t nbars, Bar& b) {
    const uint16_t reg = bar_reg(i);
    const uint32_t lo = rd(hal, f, reg);
    b = Bar{};
    if (lo == 0xFFFFFFFFu) return 1;
    if ((lo & 1u) != 0u) {
        wr(hal, f, reg, 0xFFFFFFFFu);
        uint32_t m = rd(hal, f, reg) & ~0x3u;
        wr(hal, f, reg, lo);
        b.flags = abi::kPciBarIo;
        b.addr = lo & ~0x3u;
        if (m == 0u) return 1;
        if ((m & 0xFFFF0000u) == 0u) m |= 0xFFFF0000u; // 16-bit I/O decoder
        b.size = m & (~m + 1u);
        return 1;
    }
    const bool is64 = ((lo >> 1) & 0x3u) == 0x2u && i + 1u < nbars;
    wr(hal, f, reg, 0xFFFFFFFFu);
    const uint32_t mlo = rd(hal, f, reg) & ~0xFu;
    wr(hal, f, reg, lo);
    uint64_t addr = lo & ~0xFu, mask = 0xFFFFFFFF00000000ULL | mlo;
    if (is64) {
        const uint32_t hi = rd(hal, f, static_cast<uint16_t>(reg + 4u));
        wr(hal, f, static_cast<uint16_t>(reg + 4u), 0xFFFFFFFFu);
        const uint32_t mhi = rd(hal, f, static_cast<uint16_t>(reg + 4u));
        wr(hal, f, static_cast<uint16_t>(reg + 4u), hi);
        addr |= static_cast<uint64_t>(hi) << 32;
        mask = (static_cast<uint64_t>(mhi) << 32) | mlo;
    }
    b.flags = (is64 ? abi::kPciBarMem64 : 0u) | ((lo & 0x8u) != 0u ? abi::kPciBarPrefetch : 0u);
    b.addr = addr;
    if ((mask & ~0xFULL) != 0u && (is64 || mlo != 0u)) b.size = mask & (~mask + 1u);
    return is64 ? 2u : 1u;
}

uint32_t cmd_without_decode(const hal::HalOps& hal, Bdf f, uint32_t* saved) {
    *saved = rd(hal, f, abi::kPciRegCommand) & 0xFFFFu;
    const uint32_t off = *saved & ~static_cast<uint32_t>(abi::kPciCmdIoSpace | abi::kPciCmdMemSpace);
    wr(hal, f, abi::kPciRegCommand, off);
    return off;
}

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1u) & ~(a - 1u); }

// Index of the highest set bit (v != 0).
uint32_t top_bit(uint64_t v) { return 63u - static_cast<uint32_t>(__builtin_clzll(v)); }

} // namespace

void probe_bars(const hal::HalOps& hal, Bdf f, uint8_t hdr_type, Bar* bars) {
    for (uint32_t i = 0; i < abi::kPciNumBars; ++i) bars[i] = Bar{};
    const uint32_t n = bar_count(hdr_type);
    if (n == 0 || !hal.pci_read32 || !hal.pci_write32) return;
    uint32_t saved = 0;
    (void)cmd_without_decode(hal, f, &saved);
    for (uint32_t i = 0; i < n;) i += size_bar(hal, f, i, n, bars[i]);
    wr(hal, f, abi::kPciRegCommand, saved);
}

uint16_t find_ext_cap(const hal::HalOps& hal, Bdf f, uint16_t id, uint16_t start) {
    if (!hal.pci_read32) return 0;
    uint16_t off = start ? static_cast<uint16_t>((rd(hal, f, start) >> 20) & 0xFFCu) : abi::kPciExtCapBase;
    // Each capability is at least one dword, which bounds the walk.
    for (uint32_t hops = 0; off >= abi::kPciExtCapBase && hops < (abi::kPciExtCfgSize - abi::kPciExtCapBase) / 4u; ++hops) {
        const uint32_t h = rd(hal, f, off);
        if (h == 0u || h == 0xFFFFFFFFu) return 0;
        if ((h & 0xFFFFu) == id) return off;
        const uint16_t next = static_cast<uint16_t>((h >> 20) & 0xFFCu);
        if (next <= off) return 0;
        off = next;
    }
    return 0;
}

bool port_link(const hal::HalOps& hal, Bdf f, uint16_t pcie_cap, Link& l) {
    if (!pcie_cap || !hal.pci_read32) return false;
    constexpr uint32_t kTypeRoot = 4, kTypeDown = 6, kDllActive = 1u << 29, kTraining = 1u << 27;
    const uint32_t type = rd(hal, f, pcie_cap) >> 20 & 0xFu;
    if (type != kTypeRoot && type != kTypeDown) return false;
    const uint32_t cap = rd(hal, f, static_cast<uint16_t>(pcie_cap + 0x0Cu)), st = rd(hal, f, static_cast<uint16_t>(pcie_cap + 0x10u));
    l.max_speed = cap & 0xFu, l.max_width = cap >> 4 & 0x3Fu;
    l.speed = st >> 16 & 0xFu, l.width = st >> 20 & 0x3Fu;
    const bool reports_active = cap & 1u << 20;
    return l.width && !(st & kTraining) && (!reports_active || (st & kDllActive));
}

const char* link_speed_name(uint8_t code) {
    static const char* const kNames[] = {"?", "2.5", "5", "8", "16", "32", "64"};
    return kNames[code < sizeof(kNames) / sizeof(kNames[0]) ? code : 0];
}

Range bridge_mem_window(const hal::HalOps& hal, Bdf f) {
    const uint32_t v = rd(hal, f, abi::kPciRegBridgeMem);
    return Range{static_cast<uint64_t>(v & 0xFFF0u) << 16, (static_cast<uint64_t>(v & 0xFFF00000u)) | 0xFFFFFu};
}

// An Alpine Ridge switch can first become visible when a USB-C device is
// inserted. Only follow its internal xHCI branch, never external PCIe tunnels.
// Use firmware's reservation. Do not renumber configured bridges.
bool usb_route(const hal::HalOps& hal, Bdf root, UsbRoute& path) {
    const uint32_t buses = rd(hal, root, abi::kPciRegBridgeBus);
    uint8_t bus = static_cast<uint8_t>(buses >> 8);
    uint8_t last = static_cast<uint8_t>(buses >> 16);
    Range mem = bridge_mem_window(hal, root);
    if (!bus || bus > last || !mem.base || mem.base > mem.limit) return false;
    path = {};
    constexpr uint32_t kAlpineBridge = 0x15d38086u;
    constexpr uint32_t kAlpineUsb = 0x15d48086u;
    Bdf f{bus, 0, 0};
    const uint32_t id = rd(hal, f, 0);
    if (!id || id == 0xffffffffu) return false;
    if (id == kAlpineBridge) {
        for (unsigned level = 0; level < 2; ++level) {
            if (rd(hal, f, 0) != kAlpineBridge || (rd(hal, f, abi::kPciRegClassRev) >> 16) != 0x0604u) return false;
            uint32_t v = rd(hal, f, abi::kPciRegBridgeBus);
            if (!(v & 0xffff00u)) {
                if (rd(hal, f, abi::kPciRegCommand) & abi::kPciCmdMemSpace) return false;
                if (bus >= last || (!level && bus + 2u > last)) return false;
                // With a blank switch, the first two buses and first MiB
                // suffice. Refuse to overlap a sibling already set up by firmware.
                if (level) {
                    for (uint8_t slot = 0; slot < 32; ++slot) {
                        Bdf other{bus, slot, 0};
                        if (slot == f.slot || rd(hal, other, 0) == 0xffffffffu) continue;
                        if (rd(hal, other, abi::kPciRegBridgeBus) & 0xffff00u) return false;
                    }
                }
                const uint32_t end = level ? bus + 1u : last;
                v = (v & 0xff000000u) | (end << 16) | ((bus + 1u) << 8) | bus;
                const uint32_t base = static_cast<uint32_t>(mem.base);
                const uint32_t limit = level ? base : static_cast<uint32_t>(mem.limit);
                wr(hal, f, abi::kPciRegBridgeMem, (limit & 0xfff00000u) | (base >> 16));
                wr(hal, f, abi::kPciRegBridgeBus, v);
                if (rd(hal, f, abi::kPciRegBridgeBus) != v) return false;
            }
            const uint8_t sec = static_cast<uint8_t>(v >> 8), sub = static_cast<uint8_t>(v >> 16);
            const Range window = bridge_mem_window(hal, f);
            if (sec <= bus || sub < sec || sub > last || window.base < mem.base ||
                window.limit > mem.limit || window.base > window.limit) return false;
            path.bridges[level] = f;
            bus = sec;
            last = sub;
            mem = window;
            f = Bdf{bus, static_cast<uint8_t>(level ? 0 : 2), 0};
        }
        if (rd(hal, f, 0) != kAlpineUsb) return false;
        path.switched = true;
    }
    if ((rd(hal, f, abi::kPciRegClassRev) >> 8) != 0x0c0330u ||
        (rd(hal, f, abi::kPciRegHeaderType) & 0x007f0000u)) return false;
    path.controller = f;
    path.mem = mem;
    return true;
}

Range bridge_pref_window(const hal::HalOps& hal, Bdf f) {
    const uint32_t v = rd(hal, f, abi::kPciRegBridgePref);
    Range r{static_cast<uint64_t>(v & 0xFFF0u) << 16, (static_cast<uint64_t>(v & 0xFFF00000u)) | 0xFFFFFu};
    if ((v & 0xFu) == 0x1u) {
        r.base |= static_cast<uint64_t>(rd(hal, f, abi::kPciRegBridgePrefBaseHi)) << 32;
        r.limit |= static_cast<uint64_t>(rd(hal, f, abi::kPciRegBridgePrefLimitHi)) << 32;
    }
    return r;
}

uint32_t rebar_grow(const hal::HalOps& hal, Bdf f, uint16_t cap, Bar* bars,
                    const Range* windows, uint32_t nwindows, BusyFn busy, void* ctx,
                    RebarResult* out, uint32_t max_out) {
    if (cap == 0 || !hal.pci_read32 || !hal.pci_write32) return 0;
    uint32_t nent = (rd(hal, f, static_cast<uint16_t>(cap + 8u)) >> 5) & 0x7u;
    if (nent == 0 || nent > abi::kPciNumBars) nent = 1;
    uint32_t nout = 0;
    for (uint32_t k = 0; k < nent && nout < max_out; ++k) {
        const uint16_t cap_reg = static_cast<uint16_t>(cap + 4u + k * 8u), ctl_reg = static_cast<uint16_t>(cap + 8u + k * 8u);
        const uint32_t capv = rd(hal, f, cap_reg), ctl = rd(hal, f, ctl_reg);
        const uint32_t idx = ctl & 0x7u;
        if (idx >= abi::kPciNumBars) continue;
        Bar& b = bars[idx];
        if ((b.flags & abi::kPciBarIo) != 0u || b.size == 0u || b.addr == 0u) continue;
        // Bit n of `sizes` = 2^(20+n) bytes supported (capability bits 31:4, control bits 31:16).
        const uint64_t sizes = ((capv >> 4) & 0x0FFFFFFFu) | (static_cast<uint64_t>(ctl >> 16) << 28);
        if (sizes == 0u) continue;
        const uint32_t cur = (ctl >> 8) & 0x3Fu, max_enc = top_bit(sizes);
        RebarResult& r = out[nout++];
        r = RebarResult{RebarResult::kAtMax, static_cast<uint8_t>(idx), b.size,
                        max_enc + 20u < 64u ? (1ULL << (max_enc + 20u)) : 0u, b.size, b.addr};
        if (max_enc <= cur) continue;
        const Range* win = nullptr;
        for (uint32_t w = 0; w < nwindows && !win; ++w) {
            if (windows[w].contains(b.addr, b.size)) win = &windows[w];
        }
        if (!win) {
            r.status = RebarResult::kNoWindow;
            continue;
        }
        r.status = RebarResult::kNoFit;
        const uint64_t addr_max = (b.flags & abi::kPciBarMem64) ? ~0ULL : 0xFFFFFFFFULL;
        for (uint32_t enc = max_enc; enc > cur; --enc) {
            if ((sizes & (1ULL << enc)) == 0u || enc + 20u >= 64u) continue;
            const uint64_t size = 1ULL << (enc + 20u);
            if (size - 1u > win->limit - win->base) continue;
            // Prefer growing in place, otherwise take the first free naturally aligned slot.
            uint64_t pick = 0;
            bool found = false;
            if ((b.addr & (size - 1u)) == 0u && win->contains(b.addr, size) && b.addr + size - 1u <= addr_max &&
                !busy(ctx, idx, b.addr, size)) {
                pick = b.addr;
                found = true;
            }
            for (uint64_t a = align_up(win->base, size); !found && a >= win->base && win->contains(a, size) &&
                                                         a + size - 1u <= addr_max; a += size) {
                if (!busy(ctx, idx, a, size)) {
                    pick = a;
                    found = true;
                }
                if (a + size < a) break;
            }
            if (!found) continue;
            const uint16_t reg = bar_reg(idx);
            const uint32_t lo = rd(hal, f, reg);
            uint32_t saved = 0;
            (void)cmd_without_decode(hal, f, &saved);
            wr(hal, f, ctl_reg, (ctl & ~(0x3Fu << 8)) | (enc << 8));
            wr(hal, f, reg, static_cast<uint32_t>(pick & 0xFFFFFFF0u) | (lo & 0xFu));
            if (b.flags & abi::kPciBarMem64) wr(hal, f, static_cast<uint16_t>(reg + 4u), static_cast<uint32_t>(pick >> 32));
            Bar nb{};
            (void)size_bar(hal, f, idx, abi::kPciNumBars, nb);
            if (nb.size != size || nb.addr != pick) {
                // Roll back to the firmware assignment.
                wr(hal, f, ctl_reg, ctl);
                wr(hal, f, reg, static_cast<uint32_t>(b.addr & 0xFFFFFFF0u) | (lo & 0xFu));
                if (b.flags & abi::kPciBarMem64) wr(hal, f, static_cast<uint16_t>(reg + 4u), static_cast<uint32_t>(b.addr >> 32));
                wr(hal, f, abi::kPciRegCommand, saved);
                r.status = RebarResult::kFailed;
                break;
            }
            wr(hal, f, abi::kPciRegCommand, saved);
            b.addr = pick;
            b.size = size;
            b.flags |= abi::kPciBarResized;
            r.status = RebarResult::kResized;
            r.new_size = size;
            r.new_addr = pick;
            break;
        }
    }
    return nout;
}

namespace {

constexpr uint64_t kWinAlign = 1ull << 20; // bridge window granularity
constexpr uint64_t k4G = 1ull << 32;
constexpr Range kNoRange{1, 0};

uint64_t align_down(uint64_t v, uint64_t a) { return v & ~(a - 1u); }
bool empty(const Range& r) { return r.base > r.limit; }
bool overlap(const Range& a, const Range& b) { return !empty(a) && !empty(b) && a.base <= b.limit && b.base <= a.limit; }
Range hull(const Range& a, const Range& b) {
    if (empty(a)) return b;
    return Range{a.base < b.base ? a.base : b.base, a.limit > b.limit ? a.limit : b.limit};
}

class Assigner {
public:
    Assigner(const hal::HalOps& hal, const Topology& t) : hal_(hal), t_(t) {}

    void run() {
        // Largest first, without moving anything that already has an address.
        size_t pn = 0;
        uint32_t pb = 0;
        uint64_t psize = ~0ull;
        for (;;) {
            size_t bn = t_.count;
            uint32_t bb = 0;
            uint64_t bsize = 0;
            for (size_t n = 0; n < t_.count; ++n) {
                for (uint32_t b = 0; b < abi::kPciNumBars; ++b) {
                    const Bar& x = t_.nodes[n].bars[b];
                    if ((x.flags & abi::kPciBarIo) != 0u || x.size == 0u || x.addr != 0u || x.size > psize) continue;
                    if (x.size == psize && (n < pn || (n == pn && b <= pb))) continue;
                    if (x.size > bsize) bn = n, bb = b, bsize = x.size;
                }
            }
            if (bn == t_.count) return;
            place(bn, bb);
            pn = bn, pb = bb, psize = bsize;
        }
    }

private:
    Range window(size_t n, bool pref) const {
        const Range r = pref ? bridge_pref_window(hal_, t_.nodes[n].f) : bridge_mem_window(hal_, t_.nodes[n].f);
        return r.base == 0u ? kNoRange : r;
    }

    bool above(size_t a, size_t n) const { // a is a bridge upstream of n
        for (int32_t p = t_.nodes[n].parent; p >= 0; p = t_.nodes[p].parent) {
            if (static_cast<size_t>(p) == a) return true;
        }
        return false;
    }

    // First range in the way of r; `grow` is the bridge whose window is extended over r, or -1 for the BAR itself.
    bool busy(const Range& r, size_t leaf, int32_t grow, bool pref, Range* hit) const {
        if (empty(r)) return false;
        for (size_t i = 0; i < t_.nreserved; ++i) {
            if (overlap(r, t_.reserved[i])) return *hit = t_.reserved[i], true;
        }
        for (size_t j = 0; j < t_.count; ++j) {
            if (grow >= 0 && above(static_cast<size_t>(grow), j)) continue;
            const Node& o = t_.nodes[j];
            for (uint32_t b = 0; b < abi::kPciNumBars; ++b) {
                const Bar& x = o.bars[b];
                if ((x.flags & abi::kPciBarIo) != 0u || x.size == 0u || x.addr == 0u) continue;
                const Range xr{x.addr, x.addr + x.size - 1u};
                if (overlap(r, xr)) return *hit = xr, true;
            }
            if (o.hdr_type != 1) continue;
            for (uint32_t k = 0; k < 2; ++k) {
                if ((k != 0) == pref && above(j, leaf)) continue;
                const Range w = window(j, k != 0);
                if (overlap(r, w)) return *hit = w, true;
            }
        }
        return false;
    }

    static Range granule(uint64_t a, uint64_t size) {
        return Range{align_down(a, kWinAlign), align_up(a + size, kWinAlign) - 1u};
    }

    // Checks the BAR and the window extension of every bridge above it.
    bool fits(size_t leaf, uint64_t a, uint64_t size, const Range& host, bool pref, uint64_t* growth, Range* hit) const {
        if (busy(Range{a, a + size - 1u}, leaf, -1, pref, hit)) return false;
        Range r = granule(a, size);
        *growth = 0;
        for (int32_t p = t_.nodes[leaf].parent; p >= 0; p = t_.nodes[p].parent) {
            const Range w = window(static_cast<size_t>(p), pref);
            const Range h = hull(w, r);
            if (h.base < host.base || h.limit > host.limit) return *hit = kNoRange, false;
            if (empty(w)) {
                if (busy(h, leaf, p, pref, hit)) return false;
            } else {
                if (h.base < w.base && busy(Range{h.base, w.base - 1u}, leaf, p, pref, hit)) return false;
                if (h.limit > w.limit && busy(Range{w.limit + 1u, h.limit}, leaf, p, pref, hit)) return false;
            }
            *growth += (h.limit - h.base) - (empty(w) ? 0u : w.limit - w.base);
            r = h;
        }
        return true;
    }

    // Walk from `a` past whatever is in the way; stop when only a window extension is blocked.
    bool search(size_t leaf, uint64_t a, uint64_t size, const Range& host, bool pref, bool up,
                uint64_t* best, uint64_t* pick) const {
        while (host.contains(a, size)) {
            uint64_t growth = 0;
            Range hit = kNoRange;
            if (fits(leaf, a, size, host, pref, &growth, &hit)) {
                if (growth < *best) *best = growth, *pick = a;
                return true;
            }
            if (!overlap(hit, granule(a, size))) return false;
            if (up) {
                const uint64_t next = align_up(hit.limit + 1u, size);
                if (next <= a) return false;
                a = next;
            } else {
                if (hit.base < size) return false;
                const uint64_t next = align_down(hit.base - size, size);
                if (next >= a) return false;
                a = next;
            }
        }
        return false;
    }

    bool find(size_t leaf, uint64_t size, Range host, bool pref, uint64_t* pick) const {
        Range near = kNoRange;
        for (int32_t p = t_.nodes[leaf].parent; p >= 0 && empty(near); p = t_.nodes[p].parent) {
            near = window(static_cast<size_t>(p), pref);
        }
        uint64_t best = ~0ull;
        if (empty(near)) return search(leaf, align_up(host.base, size), size, host, pref, true, &best, pick);
        if (near.base < host.base || near.limit > host.limit) return false;
        const bool hi = search(leaf, align_up(near.base, size), size, host, pref, true, &best, pick);
        const bool lo = near.limit >= size &&
                        search(leaf, align_down(near.limit + 1u - size, size), size, host, pref, false, &best, pick);
        return hi || lo;
    }

    bool write(Bdf f, uint16_t reg, uint32_t val, uint32_t mask = ~0u) {
        CfgChange c{f, reg, rd(hal_, f, reg), val, 0, false};
        wr(hal_, f, reg, val);
        c.readback = rd(hal_, f, reg);
        c.ok = ((c.readback ^ val) & mask) == 0u;
        t_.on_write(t_.ctx, c);
        return c.ok;
    }

    bool set_window(Bdf f, bool pref, uint32_t lo, uint32_t base_hi, uint32_t limit_hi) {
        constexpr uint32_t kAddr = 0xFFF0FFF0u;
        if (!pref) return write(f, abi::kPciRegBridgeMem, lo, kAddr);
        // Close the window while its upper halves change.
        if (rd(hal_, f, abi::kPciRegBridgePrefBaseHi) != base_hi || rd(hal_, f, abi::kPciRegBridgePrefLimitHi) != limit_hi) {
            if (!write(f, abi::kPciRegBridgePref, 0x0000FFF0u, kAddr) || !write(f, abi::kPciRegBridgePrefBaseHi, base_hi) ||
                !write(f, abi::kPciRegBridgePrefLimitHi, limit_hi)) return false;
        }
        return write(f, abi::kPciRegBridgePref, lo, kAddr);
    }

    // Opens the windows from bridge p up to the root; restores each level if one fails.
    bool open_path(int32_t p, Range r, bool pref) {
        if (p < 0) return true;
        const Bdf f = t_.nodes[p].f;
        const Range w = window(static_cast<size_t>(p), pref);
        const Range h = hull(w, r);
        const uint16_t reg = pref ? abi::kPciRegBridgePref : abi::kPciRegBridgeMem;
        const uint32_t lo = rd(hal_, f, reg);
        const uint32_t bhi = pref ? rd(hal_, f, abi::kPciRegBridgePrefBaseHi) : 0u;
        const uint32_t lhi = pref ? rd(hal_, f, abi::kPciRegBridgePrefLimitHi) : 0u;
        const bool grow = h.base != w.base || h.limit != w.limit;
        const uint32_t val = (static_cast<uint32_t>(h.base >> 16) & 0xFFF0u) | (static_cast<uint32_t>(h.limit) & 0xFFF00000u);
        bool ok = !grow || set_window(f, pref, val, static_cast<uint32_t>(h.base >> 32), static_cast<uint32_t>(h.limit >> 32));
        const uint32_t cmd = rd(hal_, f, abi::kPciRegCommand) & 0xFFFFu;
        constexpr uint32_t kNeed = abi::kPciCmdMemSpace | abi::kPciCmdBusMaster;
        if (ok && (cmd & kNeed) != kNeed) ok = write(f, abi::kPciRegCommand, cmd | kNeed, 0xFFFFu);
        if (ok && open_path(t_.nodes[p].parent, h, pref)) return true;
        if (grow) (void)set_window(f, pref, lo, bhi, lhi);
        return false;
    }

    bool set_bar(const Node& n, uint32_t b, uint64_t a) {
        const uint16_t reg = bar_reg(b);
        uint32_t saved = 0;
        (void)cmd_without_decode(hal_, n.f, &saved);
        bool ok = write(n.f, reg, static_cast<uint32_t>(a) | (rd(hal_, n.f, reg) & 0xFu));
        if ((n.bars[b].flags & abi::kPciBarMem64) != 0u) {
            ok = write(n.f, static_cast<uint16_t>(reg + 4u), static_cast<uint32_t>(a >> 32)) && ok;
        }
        wr(hal_, n.f, abi::kPciRegCommand, saved);
        return ok;
    }

    // Prefetchable windows above 4 GiB need 64-bit registers in every bridge on the path.
    bool path_64bit(size_t leaf) const {
        for (int32_t p = t_.nodes[leaf].parent; p >= 0; p = t_.nodes[p].parent) {
            if ((rd(hal_, t_.nodes[p].f, abi::kPciRegBridgePref) & 0xFu) != 1u) return false;
        }
        return true;
    }

    void place(size_t leaf, uint32_t b) {
        const Node& n = t_.nodes[leaf];
        Bar& bar = n.bars[b];
        const bool mem64 = (bar.flags & abi::kPciBarMem64) != 0u, root = n.parent < 0;
        const bool can_pref = (bar.flags & abi::kPciBarPrefetch) != 0u;
        AssignResult res{AssignResult::kNoSpace, leaf, b, 0};
        // 64-bit prefetchable, then prefetchable below 4 GiB, then the 32-bit memory window.
        for (uint32_t pass = 0; pass < 3; ++pass) {
            const bool high = pass == 0, pref = pass < 2 && !root;
            if (high && (!mem64 || (!root && (!can_pref || !path_64bit(leaf))))) continue;
            if (pass == 1 && (root || !can_pref)) continue;
            for (size_t i = 0; i < t_.nhost; ++i) {
                Range h = t_.host[i];
                if (high != (h.base >= k4G)) continue;
                if (!high && h.limit >= k4G) h.limit = k4G - 1u;
                uint64_t a = 0;
                if (!find(leaf, bar.size, h, pref, &a) || a == 0u) continue;
                if (open_path(n.parent, granule(a, bar.size), pref) && set_bar(n, b, a)) {
                    bar.addr = a;
                    res.status = AssignResult::kAssigned;
                    res.addr = a;
                    t_.on_result(t_.ctx, res);
                    return;
                }
                (void)set_bar(n, b, 0);
                res.status = AssignResult::kWriteFailed;
            }
        }
        t_.on_result(t_.ctx, res);
    }

    const hal::HalOps& hal_;
    const Topology&    t_;
};

} // namespace

void assign_unset_bars(const hal::HalOps& hal, const Topology& t) {
    if (!hal.pci_read32 || !hal.pci_write32 || t.count == 0 || t.nhost == 0) return;
    Assigner(hal, t).run();
}

} // namespace kern::pci
