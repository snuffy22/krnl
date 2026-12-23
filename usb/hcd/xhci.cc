// USB 3.x xHCI host controller driver (control, queued bulk/interrupt pipes, bulk streams, USB 2.0 and 3.x hubs)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/usb.h"
#include "common/klog.h"
#include "abi/endian.h"
#include "abi/pci.h"

namespace usb {
namespace {

inline uint8_t  mm8(uintptr_t a)  { return *reinterpret_cast<volatile uint8_t*>(a); }
inline uint32_t mm32(uintptr_t a) { return abi::le32_to_cpu(*reinterpret_cast<volatile uint32_t*>(a)); }
inline void     w32(uintptr_t a, uint32_t v) { usb_mb(); *reinterpret_cast<volatile uint32_t*>(a) = abi::cpu_to_le32(v); usb_mb(); }
inline void     w64(uintptr_t a, uint64_t v) {
    w32(a, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    w32(a + 4u, static_cast<uint32_t>(v >> 32));
}

struct alignas(16) XhciTrb {
    uint64_t param;
    uint32_t status;
    uint32_t ctrl;
};
static_assert(sizeof(XhciTrb) == 16);

constexpr uint32_t kTrbNormal       = 1u;
constexpr uint32_t kTrbSetup        = 2u;
constexpr uint32_t kTrbData         = 3u;
constexpr uint32_t kTrbStatus       = 4u;
constexpr uint32_t kTrbIsoch        = 5u;
constexpr uint32_t kTrbLink         = 6u;
constexpr uint32_t kTrbEnableSlot   = 9u;
constexpr uint32_t kTrbDisableSlot  = 10u;
constexpr uint32_t kTrbAddrDev      = 11u;
constexpr uint32_t kTrbCfgEp        = 12u;
constexpr uint32_t kTrbEvalCtx      = 13u;
constexpr uint32_t kTrbResetEp      = 14u;
constexpr uint32_t kTrbStopEp       = 15u;
constexpr uint32_t kTrbSetDeq       = 16u;
constexpr uint32_t kTrbXferEvent    = 32u;
constexpr uint32_t kTrbCmdCompEvent = 33u;
constexpr uint32_t kTrbPortEvent    = 34u;

constexpr uint32_t kTrbIsp = 1u << 2, kTrbIoc = 1u << 5, kTrbIdt = 1u << 6;
constexpr uint32_t kTrbSia = 1u << 31; // start isochronous ASAP

constexpr uint32_t kCcSuccess = 1u, kCcShort = 13u, kCcStopped = 26u, kCcStoppedShort = 28u;

constexpr uint32_t kPortCcs = 1u << 0, kPortPed = 1u << 1, kPortPr = 1u << 4, kPortPp = 1u << 9;
constexpr uint32_t kPortCsc = 1u << 17, kPortPrc = 1u << 21, kPortWrc = 1u << 19, kPortWpr = 1u << 31;
constexpr uint32_t kPortKeep = 0x0E00C200u;    // read/write bits to preserve; PLS is only written with LWS
constexpr uint32_t kPortChanges = 0x00FE0000u; // write-1-to-clear change bits

constexpr uint32_t kRingTrbs = 256; // one 4 KiB page, the last TRB links back
constexpr uint32_t kPage = 4096;

// Memory of a pipe with streams: the linear stream context array, then one small ring per stream
struct StreamLayout {
    uint32_t contexts; // power of two, the one of stream 0 is reserved
    uint32_t trbs;     // per ring
    uint32_t first;    // offset of the ring of stream 1
    uint32_t total;
};

StreamLayout stream_layout(const UsbPipe& p) {
    StreamLayout l{4u, 8u, 0u, 0u};
    while (l.contexts <= p.streams) l.contexts *= 2u;
    while (l.trbs < p.slots * 2u) l.trbs *= 2u;
    const uint32_t ring = l.trbs * static_cast<uint32_t>(sizeof(XhciTrb));
    l.first = (l.contexts * 16u + ring - 1u) & ~(ring - 1u);
    l.total = l.first + p.streams * ring;
    return l;
}

// Offset of the ring that carries the transfers of `stream`
uint32_t ring_offset(const UsbPipe& p, uint32_t stream) {
    if (!p.streams) return 0u;
    const StreamLayout l = stream_layout(p);
    return l.first + (stream - 1u) * l.trbs * static_cast<uint32_t>(sizeof(XhciTrb));
}

struct XhciSlot {
    XhciSlot* next = nullptr;
    uint8_t   slot_id = 0;
    uint8_t   port = 0;       // 1-based root hub port
    uint8_t   usb_addr = 0;   // logical address assigned by usb_core
    uint8_t   speed_id = 1;   // PSI: 1=Full 2=Low 3=High 4=Super 5=SuperPlus
    uint8_t   depth = 0;      // hub tiers above the device
    uint32_t  route = 0;
    uint8_t   hub_ports = 0;  // non-zero once the device is known to be a hub
    uint8_t   tt_slot = 0, tt_port = 0;
    uint8_t   max_dci = 1;
    uint16_t  ep0_mps = 8;
    uintptr_t va = 0;         // device context, then the EP0 ring in the second page
    uint64_t  pa = 0;
    uint32_t  ep0_enq = 0, ep0_cycle = 1;
};

struct XhciHcd {
    UsbHcd    base{};
    uintptr_t op = 0, rt = 0, db = 0;
    uint32_t  ctx = 32; // context size
    uint8_t   max_slots = 0;
    uint8_t*  port_major = nullptr; // USB major revision per root port

    // One DMA block, a page per item
    uintptr_t va = 0;
    uint64_t  pa = 0;
    static constexpr uint32_t kDcbaa = 0, kCmd = kPage, kEvt = 2 * kPage, kErst = 3 * kPage, kInCtx = 4 * kPage,
                              kData = 5 * kPage, kTotal = 6 * kPage;
    uintptr_t scratch_array = 0;
    uintptr_t scratch_blocks[16]{}; // 64 pages each, enough for the architectural maximum of 1023

    uint32_t cmd_enq = 0, cmd_cycle = 1, evt_deq = 0, evt_cycle = 1;
    XhciSlot* slots = nullptr;
    XhciSlot* fresh = nullptr; // answers at address 0
    uint32_t  retry_port = 0;  // number of a root port whose device was not addressed, 0 = none

    bool      cmd_done = false;
    bool      port_event = false; // a root port has changed
    uint32_t  cmd_cc = 0;
    uint8_t   cmd_slot = 0;
    bool      ctl_done = false;
    uint8_t   ctl_slot = 0;
    uint32_t  ctl_cc = 0, ctl_rem = 0;
    uint64_t  ctl_data_trb = 0, ctl_status_trb = 0;

    uint32_t* in_ctx(uint32_t index) { return reinterpret_cast<uint32_t*>(va + kInCtx + index * ctx); }
    void doorbell(uint8_t slot, uint32_t target) { w32(db + slot * 4u, target); }

    // Writes one TRB; the cycle bit goes last and hands it to the controller. Returns its index.
    static uint32_t push(uintptr_t ring_va, uint64_t ring_pa, uint32_t* enq, uint32_t* cycle, uint64_t param, uint32_t status,
                         uint32_t ctrl, uint32_t trbs = kRingTrbs) {
        auto* t = reinterpret_cast<volatile XhciTrb*>(ring_va);
        auto put = [&](uint32_t i, uint64_t p, uint32_t s, uint32_t c) {
            t[i].param = abi::cpu_to_le64(p);
            t[i].status = abi::cpu_to_le32(s);
            usb_mb();
            t[i].ctrl = abi::cpu_to_le32(c | *cycle);
        };
        if (*enq == trbs - 1u) {
            put(*enq, ring_pa, 0u, (kTrbLink << 10) | (1u << 1));
            *enq = 0;
            *cycle ^= 1u;
        }
        const uint32_t at = (*enq)++;
        put(at, param, status, ctrl);
        return at;
    }

    void complete(uint8_t slot, uint32_t dci, uint64_t trb, uint32_t cc, uint32_t rem) {
        if (dci == 1u) {
            if (slot != ctl_slot || ctl_done) return;
            if (trb == ctl_data_trb && cc == kCcShort) ctl_rem = rem;
            else if (trb == ctl_status_trb || (cc != kCcSuccess && cc != kCcShort)) {
                ctl_cc = cc;
                ctl_done = true;
            }
            return;
        }
        for (UsbPipe* p = base.pipes; p; p = p->next) {
            if (p->hc_id != ((static_cast<uint32_t>(slot) << 8) | dci)) continue;
            if (p->done == p->tail || (cc >= kCcStopped && cc <= kCcStoppedShort)) return;
            uint32_t n = p->done;
            auto is_at = [&](const UsbXfer& t) {
                return t.state == XferState::kPending && trb == p->hc_pa + ring_offset(*p, t.stream) + t.hw * sizeof(XhciTrb);
            };
            while (n != p->tail && !is_at(p->slot(n))) ++n;
            if (n == p->tail) return; // left over from before a reset
            for (; !p->streams && p->done != n; ++p->done) { // isochronous packets without an event missed their frame
                p->slot(p->done).len = 0u;
                p->slot(p->done).state = XferState::kError;
            }
            UsbXfer& x = p->slot(n);
            const bool ok = cc == kCcSuccess || cc == kCcShort;
            x.len = ok && rem <= x.len ? x.len - rem : 0u;
            x.state = ok ? XferState::kDone : XferState::kError;
            while (p->done != p->tail && p->slot(p->done).state != XferState::kPending) ++p->done;
            return;
        }
    }

    // A vanished PCI function can read as all ones or all zeroes. A
    // working HCSPARAMS1 always advertises at least one slot and port.
    uintptr_t params = 0;
    bool gone() const {
        const uint32_t v = mm32(params);
        return !v || v == 0xffffffffu;
    }

    void poll() {
        auto* ev = reinterpret_cast<volatile XhciTrb*>(va + kEvt);
        bool any = false;
        for (;;) {
            const uint32_t ctrl = abi::le32_to_cpu(ev[evt_deq].ctrl);
            if ((ctrl & 1u) != evt_cycle) break;
            usb_mb();
            const uint64_t param = abi::le64_to_cpu(ev[evt_deq].param);
            const uint32_t status = abi::le32_to_cpu(ev[evt_deq].status);
            if (++evt_deq == kRingTrbs) {
                evt_deq = 0;
                evt_cycle ^= 1u;
            }
            any = true;
            const uint32_t type = (ctrl >> 10) & 0x3Fu;
            const uint8_t slot = static_cast<uint8_t>(ctrl >> 24);
            if (type == kTrbCmdCompEvent) {
                cmd_cc = status >> 24;
                cmd_slot = slot;
                cmd_done = true;
            } else if (type == kTrbXferEvent) {
                complete(slot, (ctrl >> 16) & 0x1Fu, param, status >> 24, status & 0xFFFFFFu);
            } else if (type == kTrbPortEvent) {
                port_event = true;
            }
        }
        if (any) w64(rt + 0x38u, (pa + kEvt + evt_deq * 16ull) | (1u << 3));
    }

    // Yields while the controller is about to answer, then sleeps, up to about five seconds.
    bool wait(const bool& flag) {
        for (uint32_t t = 0; t < 4096u + 500u; ++t) {
            poll();
            if (flag) return true;
            if (!(t & 255u) && gone()) return false;
            if (t < 4096u) usb_delay(*base.ring, 1u); else usb_sleep_ms(*base.ring, 10u);
        }
        return false;
    }

    bool command(uint64_t param, uint32_t type, uint32_t extra = 0) {
        if (gone()) return false;
        cmd_done = false;
        push(va + kCmd, pa + kCmd, &cmd_enq, &cmd_cycle, param, 0u, (type << 10) | extra);
        doorbell(0, 0);
        return wait(cmd_done) && cmd_cc == kCcSuccess;
    }

    XhciSlot* find(uint8_t addr) {
        if (addr == 0u) return fresh;
        for (XhciSlot* s = slots; s; s = s->next) if (s->usb_addr == addr) return s;
        return nullptr;
    }

    // Input context with the slot context filled in and the given add/drop flags.
    void begin_ctx(const XhciSlot& s, uint32_t add, uint32_t drop) {
        __builtin_memset(reinterpret_cast<void*>(va + kInCtx), 0, kPage);
        in_ctx(0)[0] = abi::cpu_to_le32(drop);
        in_ctx(0)[1] = abi::cpu_to_le32(add | 1u);
        uint32_t* c = in_ctx(1);
        c[0] = abi::cpu_to_le32((static_cast<uint32_t>(s.max_dci) << 27) | (s.hub_ports ? 1u << 26 : 0u) |
                                (static_cast<uint32_t>(s.speed_id) << 20) | s.route);
        c[1] = abi::cpu_to_le32((static_cast<uint32_t>(s.hub_ports) << 24) | (static_cast<uint32_t>(s.port) << 16));
        c[2] = abi::cpu_to_le32(s.tt_slot | (static_cast<uint32_t>(s.tt_port) << 8));
    }

    void ep_ctx(uint32_t dci, uint32_t type, uint32_t mps, uint32_t burst, uint32_t interval, uint64_t ring, uint32_t average,
                uint32_t esit) {
        uint32_t* c = in_ctx(dci + 1u);
        c[0] = abi::cpu_to_le32(interval << 16);
        const uint32_t errors = (type & 3u) == 1u ? 0u : 3u; // isochronous packets are not repeated
        c[1] = abi::cpu_to_le32((errors << 1) | (type << 3) | (burst << 8) | (mps << 16));
        c[2] = abi::cpu_to_le32(static_cast<uint32_t>(ring) | 1u);
        c[3] = abi::cpu_to_le32(static_cast<uint32_t>(ring >> 32));
        c[4] = abi::cpu_to_le32(average | (esit << 16));
    }

    uint32_t ep_state(const XhciSlot& s, uint32_t dci) const {
        return abi::le32_to_cpu(*reinterpret_cast<volatile uint32_t*>(s.va + dci * ctx)) & 7u;
    }

    void drop_slot(XhciSlot* s) {
        (void)command(0, kTrbDisableSlot, static_cast<uint32_t>(s->slot_id) << 24);
        reinterpret_cast<volatile uint64_t*>(va + kDcbaa)[s->slot_id] = 0;
        XhciSlot** link = &slots;
        while (*link && *link != s) link = &(*link)->next;
        if (*link) *link = s->next;
        if (fresh == s) {
            fresh = nullptr;
            if (!s->depth) retry_port = s->port;
        }
        usb_dma_free(s->va);
        usr::free(s);
    }

    // Enables a device slot for `tmpl` and addresses the device.
    bool attach(const XhciSlot& tmpl) {
        auto failed = [&](const char* stage) {
            usr::KlogLine log(*base.ring);
            log.s("usb xhci port ").u(tmpl.port).s(" route ").x(tmpl.route, 5).s(" ").s(stage).s(" failed");
            if (cmd_done) log.s(" cc=").u(cmd_cc);
            else log.s(" timeout");
        };
        if (!command(0, kTrbEnableSlot) || cmd_slot == 0u || cmd_slot > max_slots) {
            failed("enable slot");
            return false;
        }
        auto* s = static_cast<XhciSlot*>(usr::malloc(sizeof(XhciSlot)));
        uint64_t spa = 0;
        const uintptr_t sva = s ? usb_dma_alloc(*base.ring, 2u * kPage, &spa, base.dma_limit) : 0;
        const uint32_t id = static_cast<uint32_t>(cmd_slot) << 24;
        if (!sva) {
            usr::free(s);
            (void)command(0, kTrbDisableSlot, id);
            return false;
        }
        *s = tmpl;
        s->slot_id = cmd_slot;
        s->va = sva;
        s->pa = spa;
        s->ep0_mps = s->speed_id >= 4u ? 512u : s->speed_id == 3u ? 64u : 8u;
        s->next = slots;
        slots = fresh = s;
        reinterpret_cast<volatile uint64_t*>(va + kDcbaa)[s->slot_id] = abi::cpu_to_le64(spa);
        begin_ctx(*s, 1u << 1, 0u);
        ep_ctx(1u, 4u, s->ep0_mps, 0u, 0u, spa + kPage, 8u, 0u);
        if (command(pa + kInCtx, kTrbAddrDev, id)) return true;
        failed("address device");
        drop_slot(s);
        return false;
    }

    // Restarts the control endpoint after a stall, an error or a timeout.
    void recover_ep0(XhciSlot& s) {
        const uint32_t target = (static_cast<uint32_t>(s.slot_id) << 24) | (1u << 16);
        const uint32_t st = ep_state(s, 1u);
        if (st == 2u) (void)command(0, kTrbResetEp, target);
        else if (st == 1u) (void)command(0, kTrbStopEp, target);
        (void)command((s.pa + kPage + s.ep0_enq * 16ull) | s.ep0_cycle, kTrbSetDeq, target);
    }

    bool configure_pipe(XhciSlot& s, UsbPipe* p, bool again) {
        const uint32_t dci = p->hc_id & 0xFFu;
        const StreamLayout l = stream_layout(*p);
        __builtin_memset(reinterpret_cast<void*>(p->hc_va), 0, p->streams ? l.total : kPage);
        for (uint32_t i = 1; i <= p->streams; ++i) { // primary transfer ring, cycle state 1
            reinterpret_cast<volatile uint64_t*>(p->hc_va)[i * 2u] = abi::cpu_to_le64((p->hc_pa + ring_offset(*p, i)) | (1u << 1) | 1u);
            p->hc_streams[i - 1u] = UsbRingPos{0u, 1u};
        }
        p->hc_enq = 0;
        p->hc_cycle = 1;
        if (dci > s.max_dci) s.max_dci = static_cast<uint8_t>(dci);
        begin_ctx(s, 1u << dci, again ? 1u << dci : 0u);
        uint32_t interval = 0;
        if (p->is_intr || p->is_isoc) {
            // Service interval as 2^n * 125 us. High and super speed descriptors hold n + 1, the others frames.
            if (!p->interval) interval = p->is_isoc ? 3u : 6u;
            else if (p->is_isoc && s.speed_id < 3u) interval = p->interval + 2u;
            else if (s.speed_id >= 3u) interval = p->interval - 1u;
            else interval = 31u - static_cast<uint32_t>(__builtin_clz(p->interval * 8u));
            if (interval > 15u) interval = 15u;
            if (s.speed_id < 3u) interval = interval < 3u ? 3u : interval > 10u ? 10u : interval;
        }
        const uint32_t burst = s.speed_id >= 4u ? p->max_burst : 0u;
        const uint32_t type = (p->is_isoc ? 1u : p->is_intr ? 3u : 2u) + (p->is_in ? 4u : 0u);
        const uint32_t esit = p->is_intr || p->is_isoc ? p->max_pkt * (burst + 1u) : 0u;
        ep_ctx(dci, type, p->max_pkt, burst, interval, p->hc_pa, esit ? p->max_pkt : p->buf_size, esit);
        if (p->streams) { // linear array of 2^(MaxPStreams + 1) contexts instead of a ring
            uint32_t* c = in_ctx(dci + 1u);
            c[0] |= abi::cpu_to_le32((static_cast<uint32_t>(__builtin_ctz(l.contexts)) - 1u) << 10 | 1u << 15);
            c[2] = abi::cpu_to_le32(static_cast<uint32_t>(p->hc_pa));
        }
        return command(pa + kInCtx, kTrbCfgEp, static_cast<uint32_t>(s.slot_id) << 24);
    }
};

inline XhciHcd* self(UsbHcd* h) { return reinterpret_cast<XhciHcd*>(h); }
inline uintptr_t port_reg(XhciHcd* x, uint8_t port) { return x->op + 0x400u + port * 0x10u; }

bool xhci_port_connected(UsbHcd* hcd, uint8_t port) {
    if (port >= hcd->num_ports) return false;
    const uint32_t st = mm32(port_reg(self(hcd), port));
    return st != 0xffffffffu && (st & kPortCcs);
}

bool xhci_port_changed(UsbHcd* hcd, uint8_t port) {
    const uintptr_t reg = port_reg(self(hcd), port);
    const uint32_t st = mm32(reg);
    if (st == 0xffffffffu) return false;
    // The next event comes only after all changes have been acknowledged.
    if (st & kPortChanges) w32(reg, (st & kPortKeep) | (st & kPortChanges));
    return (st & kPortCsc) != 0u;
}

bool xhci_ports_event(UsbHcd* hcd) {
    auto* x = self(hcd);
    x->poll();
    const bool any = x->port_event;
    x->port_event = false;
    return any;
}

bool xhci_port_reset(UsbHcd* hcd, uint8_t port, UsbSpeed* out_speed) {
    auto* x = self(hcd);
    if (!xhci_port_connected(hcd, port)) return false;
    const uintptr_t reg = port_reg(x, port);

    // A retry starts over with the devices found behind this port.
    bool again = x->retry_port == port + 1u;
    for (XhciSlot* s = x->slots; s;) {
        XhciSlot* next = s->next;
        if (s->port == port + 1u) {
            x->drop_slot(s);
            again = true;
        }
        s = next;
    }

    x->retry_port = 0u;

    // USB 3.x links train to the enabled state by themselves; a link that failed to needs a warm reset.
    uint32_t st = mm32(reg);
    const bool usb3 = x->port_major[port] >= 3u;
    if (!usb3 || again || !(st & kPortPed)) {
        const bool warm = usb3 && !(st & kPortPed);
        const uint32_t done = warm ? kPortWrc : kPortPrc;
        w32(reg, (st & kPortKeep) | kPortChanges);
        w32(reg, (st & kPortKeep) | (warm ? kPortWpr : kPortPr));
        for (uint32_t t = 0; t < 80u; ++t) {
            usb_sleep_ms(*hcd->ring, 10u);
            st = mm32(reg);
            if ((st & done) && !(st & kPortPr)) break;
        }
    }
    w32(reg, (st & kPortKeep) | kPortChanges);
    st = mm32(reg);
    if (st == 0xffffffffu) return false;
    if ((st & (kPortPed | kPortCcs)) != (kPortPed | kPortCcs)) {
        usr::KlogLine(*hcd->ring).s("usb xhci port ").u(port + 1u).s(" reset failed portsc=").x(st, 8);
        return false;
    }

    XhciSlot s{};
    s.port = static_cast<uint8_t>(port + 1u);
    s.speed_id = static_cast<uint8_t>((st >> 10) & 0xFu);
    if (out_speed) {
        *out_speed = s.speed_id >= 4u ? UsbSpeed::kSuper : s.speed_id == 3u ? UsbSpeed::kHigh
                   : s.speed_id == 2u ? UsbSpeed::kLow : UsbSpeed::kFull;
    }
    if (x->attach(s)) return true;
    x->retry_port = port + 1u;
    return false;
}

bool xhci_hub_child_attach(UsbHcd* hcd, uint8_t hub_addr, uint8_t hub_port, uint8_t hub_nports, UsbSpeed speed) {
    auto* x = self(hcd);
    XhciSlot* parent = x->find(hub_addr);
    if (!parent || !hub_port || parent->depth >= 5u) return false;
    if (!parent->hub_ports) {
        parent->hub_ports = hub_nports;
        x->begin_ctx(*parent, 0u, 0u);
        if (!x->command(x->pa + XhciHcd::kInCtx, kTrbCfgEp, static_cast<uint32_t>(parent->slot_id) << 24)) return false;
    }
    XhciSlot s{};
    s.port     = parent->port;
    s.depth    = static_cast<uint8_t>(parent->depth + 1u);
    s.route    = parent->route | (static_cast<uint32_t>(hub_port > 15u ? 15u : hub_port) << (4u * parent->depth));
    s.speed_id = speed == UsbSpeed::kSuper ? parent->speed_id : speed == UsbSpeed::kHigh ? 3u : speed == UsbSpeed::kLow ? 2u : 1u;
    if (s.speed_id < 3u) {
        // Full and low speed go through the transaction translator of the nearest high speed hub.
        s.tt_slot = parent->speed_id == 3u ? parent->slot_id : parent->tt_slot;
        s.tt_port = parent->speed_id == 3u ? hub_port : parent->tt_port;
    }
    return x->attach(s);
}

int32_t xhci_control_xfer(UsbHcd* hcd, uint8_t addr, UsbSpeed /*speed*/, uint16_t max_pkt,
                          const SetupPacket& setup, void* data, uint16_t len) {
    auto* x = self(hcd);
    XhciSlot* s = x->find(addr);
    if (!s || len > hcd->max_ctrl || (len && !data)) return -1;

    // Address Device has assigned the hardware address; only the core's logical one is recorded.
    if (setup.bmRequestType == 0x00u && setup.bRequest == kReqSetAddress) {
        s->usb_addr = static_cast<uint8_t>(abi::le16_to_cpu(setup.wValue) & 0x7Fu);
        x->fresh = nullptr;
        return 0;
    }
    if (s->speed_id == 1u && max_pkt != s->ep0_mps && max_pkt >= 8u && max_pkt <= 64u) {
        x->begin_ctx(*s, 1u << 1, 0u);
        x->in_ctx(0)[1] = abi::cpu_to_le32(1u << 1);
        x->ep_ctx(1u, 4u, max_pkt, 0u, 0u, 0u, 8u, 0u);
        if (!x->command(x->pa + XhciHcd::kInCtx, kTrbEvalCtx, static_cast<uint32_t>(s->slot_id) << 24)) return -1;
        s->ep0_mps = max_pkt;
    }

    const bool is_in = (setup.bmRequestType & 0x80u) != 0;
    auto* bounce = reinterpret_cast<uint8_t*>(x->va + XhciHcd::kData);
    if (len && !is_in) __builtin_memcpy(bounce, data, len);

    const uint64_t ring = s->pa + kPage;
    auto push = [&](uint64_t param, uint32_t status, uint32_t ctrl) {
        return ring + 16ull * XhciHcd::push(s->va + kPage, ring, &s->ep0_enq, &s->ep0_cycle, param, status, ctrl);
    };
    uint64_t words = 0;
    __builtin_memcpy(&words, &setup, sizeof(words));
    x->ctl_done = false;
    x->ctl_slot = s->slot_id;
    x->ctl_rem = 0;
    x->ctl_data_trb = 0;
    push(abi::le64_to_cpu(words), 8u, (kTrbSetup << 10) | kTrbIdt | ((len == 0u ? 0u : is_in ? 3u : 2u) << 16));
    if (len) x->ctl_data_trb = push(x->pa + XhciHcd::kData, len, (kTrbData << 10) | (is_in ? (1u << 16) | kTrbIsp : 0u));
    x->ctl_status_trb = push(0, 0, (kTrbStatus << 10) | kTrbIoc | (len && is_in ? 0u : 1u << 16));
    x->doorbell(s->slot_id, 1u);

    if (!x->wait(x->ctl_done) || x->ctl_cc != kCcSuccess) {
        x->ctl_done = true;
        x->recover_ep0(*s);
        return -1;
    }
    const uint32_t got = x->ctl_rem <= len ? len - x->ctl_rem : 0u;
    if (is_in && got) __builtin_memcpy(data, bounce, got);
    return static_cast<int32_t>(got);
}

bool xhci_pipe_open(UsbHcd* hcd, UsbPipe* p) {
    auto* x = self(hcd);
    XhciSlot* s = x->find(p->dev_addr);
    if (!s || !p->ep_num || p->ep_num > 15u || p->slots >= (p->streams ? kRingTrbs / 2u + 1u : kRingTrbs - 1u)) return false;
    if (p->streams) {
        p->hc_streams = static_cast<UsbRingPos*>(usr::malloc(p->streams * sizeof(UsbRingPos)));
        if (!p->hc_streams) return false;
    }
    p->hc_va = usb_dma_alloc(*hcd->ring, p->streams ? stream_layout(*p).total : kPage, &p->hc_pa, hcd->dma_limit);
    if (!p->hc_va) return false;
    p->hc_id = (static_cast<uint32_t>(s->slot_id) << 8) | (p->ep_num * 2u + (p->is_in ? 1u : 0u));
    if (x->configure_pipe(*s, p, false)) return true;
    usb_dma_free(p->hc_va);
    p->hc_va = 0;
    return false;
}

void xhci_pipe_queue(UsbHcd* hcd, UsbPipe* p, uint32_t n) {
    UsbXfer& t = p->slot(n);
    const uint32_t ring = ring_offset(*p, t.stream);
    UsbRingPos* s = p->streams ? &p->hc_streams[t.stream - 1u] : nullptr;
    t.hw = XhciHcd::push(p->hc_va + ring, p->hc_pa + ring, s ? &s->enq : &p->hc_enq, s ? &s->cycle : &p->hc_cycle,
                         t.buf == kNoBuf ? 0u : p->data_pa(t.buf), t.len,
                         (p->is_isoc ? (kTrbIsoch << 10) | kTrbSia : kTrbNormal << 10) | kTrbIoc | (p->is_in ? kTrbIsp : 0u),
                         s ? stream_layout(*p).trbs : kRingTrbs);
    self(hcd)->doorbell(static_cast<uint8_t>(p->hc_id >> 8), (p->hc_id & 0xFFu) | (static_cast<uint32_t>(t.stream) << 16));
}

void xhci_pipe_poll(UsbHcd* hcd, UsbPipe* /*p*/) { self(hcd)->poll(); }

bool xhci_pipe_reset(UsbHcd* hcd, UsbPipe* p) {
    auto* x = self(hcd);
    XhciSlot* s = x->find(p->dev_addr);
    if (!s) return false;
    const uint32_t dci = p->hc_id & 0xFFu;
    const uint32_t target = (static_cast<uint32_t>(s->slot_id) << 24) | (dci << 16);
    const uint32_t st = x->ep_state(*s, dci);
    if (st == 2u) (void)x->command(0, kTrbResetEp, target);
    else if (st == 1u) (void)x->command(0, kTrbStopEp, target);
    x->poll();
    p->done = p->tail;
    return x->configure_pipe(*s, p, true); // dropping and adding the endpoint also restarts its data toggle
}

void xhci_pipe_close(UsbHcd* hcd, UsbPipe* p) {
    auto* x = self(hcd);
    XhciSlot* s = x->find(p->dev_addr);
    if (!s || s->slot_id != p->hc_id >> 8) return; // went with its device
    const uint32_t dci = p->hc_id & 0xFFu, id = static_cast<uint32_t>(s->slot_id) << 24;
    if (x->ep_state(*s, dci) == 1u) (void)x->command(0, kTrbStopEp, id | (dci << 16));
    x->begin_ctx(*s, 0u, 1u << dci);
    (void)x->command(x->pa + XhciHcd::kInCtx, kTrbCfgEp, id);
}

void xhci_detach(UsbHcd* hcd, uint8_t addr) {
    auto* x = self(hcd);
    if (XhciSlot* s = addr ? x->find(addr) : x->fresh) x->drop_slot(s);
}

bool xhci_irq_ack(UsbHcd* hcd) {
    auto* x = self(hcd);
    const bool raised = (mm32(x->op + 0x04u) & (1u << 3)) != 0u;
    w32(x->op + 0x04u, 1u << 3);                      // USBSTS.EINT
    w32(x->rt + 0x20u, mm32(x->rt + 0x20u) | 1u);     // IMAN.IP
    return raised;
}

bool xhci_irq_enable(UsbHcd* hcd, uint32_t irq) {
    auto* x = self(hcd);
    if (!usb_claim_irq(hcd, irq)) return false;
    w32(x->rt + 0x20u, 3u);                // IMAN.IE, clear IP
    w32(x->op, mm32(x->op) | (1u << 2));   // USBCMD.INTE
    return true;
}

void halt(XhciHcd* x) {
    abi::IoRing& ring = *x->base.ring;
    w32(x->op, mm32(x->op) & ~5u);
    for (uint32_t t = 0; t < 10u && !(mm32(x->op + 0x04u) & 1u); ++t) usb_sleep_ms(ring, 10u);
    w32(x->op, 1u << 1); // HCRST, then wait until the controller is ready
    for (uint32_t t = 0; t < 100u; ++t) {
        usb_sleep_ms(ring, 10u);
        if (!(mm32(x->op) & (1u << 1)) && !(mm32(x->op + 0x04u) & (1u << 11))) break;
    }
}

void release(XhciHcd* x) {
    for (XhciSlot* s = x->slots; s;) {
        XhciSlot* next = s->next;
        usb_dma_free(s->va);
        usr::free(s);
        s = next;
    }
    for (uintptr_t b : x->scratch_blocks) usb_dma_free(b);
    usb_dma_free(x->scratch_array);
    usb_dma_free(x->va);
    usr::free(x->port_major);
    usr::free(x);
}

void xhci_stop(UsbHcd* hcd) {
    if (!self(hcd)->gone()) halt(self(hcd));
    release(self(hcd));
}

// Pages the controller keeps its own state in.
bool setup_scratchpad(XhciHcd* x, uint32_t pages) {
    if (!pages) return true;
    abi::IoRing& ring = *x->base.ring;
    uint64_t array_pa = 0;
    x->scratch_array = usb_dma_alloc(ring, pages * 8u, &array_pa, x->base.dma_limit);
    if (!x->scratch_array) return false;
    auto* entry = reinterpret_cast<volatile uint64_t*>(x->scratch_array);
    for (uint32_t i = 0; i < pages; i += 64u) {
        const uint32_t n = pages - i < 64u ? pages - i : 64u;
        uint64_t pa = 0;
        const uintptr_t va = usb_dma_alloc(ring, n * kPage, &pa, x->base.dma_limit);
        if (!va) return false;
        x->scratch_blocks[i / 64u] = va;
        for (uint32_t k = 0; k < n; ++k) entry[i + k] = abi::cpu_to_le64(pa + k * static_cast<uint64_t>(kPage));
    }
    *reinterpret_cast<volatile uint64_t*>(x->va + XhciHcd::kDcbaa) = abi::cpu_to_le64(array_pa);
    return true;
}

// Walks the extended capabilities: takes the controller from the firmware and records each port's USB revision.
void walk_capabilities(XhciHcd* x, uintptr_t mmio, uint32_t hccparams1, uint64_t limit) {
    abi::IoRing& ring = *x->base.ring;
    uint64_t off = static_cast<uint64_t>(hccparams1 >> 16) << 2;
    for (uint32_t step = 0; step < 256u && off && off + 16u <= limit; ++step) {
        const uintptr_t at = mmio + static_cast<uintptr_t>(off);
        const uint32_t cap = mm32(at);
        if (cap == 0xFFFFFFFFu) break;
        if ((cap & 0xFFu) == 1u) { // USBLEGSUP: resetting a controller the firmware owns can raise endless SMIs
            if (cap & (1u << 16)) {
                w32(at, cap | (1u << 24));
                for (uint32_t t = 0; t < 100u && (mm32(at) & (1u << 16)); ++t) usb_sleep_ms(ring, 10u);
                const uint32_t post = mm32(at);
                if (post & (1u << 16)) w32(at, (post & ~(1u << 16)) | (1u << 24));
            }
            uint32_t ctl = mm32(at + 4u);
            ctl &= ~((1u << 0) | (1u << 4) | (1u << 13) | (1u << 14) | (1u << 15));
            w32(at + 4u, ctl | (7u << 29));
        } else if ((cap & 0xFFu) == 2u) { // Supported Protocol
            const uint32_t ports = mm32(at + 8u);
            const uint32_t first = ports & 0xFFu, count = (ports >> 8) & 0xFFu;
            for (uint32_t i = 0; first && i < count && first - 1u + i < x->base.num_ports; ++i) {
                x->port_major[first - 1u + i] = static_cast<uint8_t>(cap >> 24);
            }
        }
        const uint32_t next = (cap >> 8) & 0xFFu;
        if (!next) break;
        off += next << 2;
    }
}

} // namespace

UsbHcd* probe_xhci_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    const uintptr_t mmio = abi::pci_bar_va(pinfo, 0);
    if (mmio == 0 || pinfo.prog_if != kProgIfXhci) return nullptr;
    const uint64_t limit = pinfo.bar[0].map_size;
    const uint8_t  caplen = mm8(mmio);
    const uint32_t hcsparams1 = mm32(mmio + 0x04u), hcsparams2 = mm32(mmio + 0x08u), hccparams1 = mm32(mmio + 0x10u);
    const uint32_t dboff = mm32(mmio + 0x14u) & ~0x3u, rtsoff = mm32(mmio + 0x18u) & ~0x1Fu;
    const uint32_t max_slots = hcsparams1 & 0xFFu, nports = hcsparams1 >> 24;
    if (caplen < 0x20u || !max_slots || !nports || caplen + 0x400u + nports * 0x10u > limit ||
        dboff < caplen || dboff + (max_slots + 1u) * 4u > limit || rtsoff < caplen || rtsoff + 0x40u > limit) return nullptr;

    auto* x = static_cast<XhciHcd*>(usr::malloc(sizeof(XhciHcd)));
    if (!x) return nullptr;
    *x = XhciHcd{};
    UsbHcd& b = x->base;
    b.ring = &ring;
    b.num_ports = static_cast<uint8_t>(nports);
    b.dma_limit = (hccparams1 & 1u) ? ~0ull : 0x100000000ull;
    const uint32_t psa = (hccparams1 >> 12) & 0xFu; // MaxPSASize: up to 2^(psa + 1) contexts, stream 0 is reserved
    b.max_streams = psa ? (2u << psa) - 1u : 0u;
    if (b.max_streams > 0xFFFDu) b.max_streams = 0xFFFDu; // the IDs above have a meaning of their own
    x->params = mmio + 4u;
    x->op = mmio + caplen;
    x->db = mmio + dboff;
    x->rt = mmio + rtsoff;
    x->ctx = (hccparams1 & (1u << 2)) ? 64u : 32u;
    x->max_slots = static_cast<uint8_t>(max_slots);
    x->port_major = static_cast<uint8_t*>(usr::malloc(nports));
    x->va = usb_dma_alloc(ring, XhciHcd::kTotal, &x->pa, b.dma_limit);
    if (!x->port_major || !x->va) {
        release(x);
        return nullptr;
    }
    __builtin_memset(x->port_major, 2, nports);
    walk_capabilities(x, mmio, hccparams1, limit);
    halt(x);

    const uint32_t scratch = (((hcsparams2 >> 21) & 0x1Fu) << 5) | (hcsparams2 >> 27);
    if ((mm32(x->op + 0x04u) & (1u << 11)) || !setup_scratchpad(x, scratch)) {
        release(x);
        return nullptr;
    }

    usr::pci_dma_on(ring, pinfo);
    w32(x->op + 0x38u, max_slots);
    w64(x->op + 0x30u, x->pa + XhciHcd::kDcbaa);
    w64(x->op + 0x18u, (x->pa + XhciHcd::kCmd) | 1u);
    auto* erst = reinterpret_cast<volatile uint32_t*>(x->va + XhciHcd::kErst);
    const uint64_t evt = x->pa + XhciHcd::kEvt;
    erst[0] = abi::cpu_to_le32(static_cast<uint32_t>(evt));
    erst[1] = abi::cpu_to_le32(static_cast<uint32_t>(evt >> 32));
    erst[2] = abi::cpu_to_le32(kRingTrbs);
    w32(x->rt + 0x28u, 1u);
    w64(x->rt + 0x38u, evt);
    w64(x->rt + 0x30u, x->pa + XhciHcd::kErst);
    w32(x->rt + 0x24u, 160u); // at most one interrupt per 40 us

    w32(x->op, 1u); // run
    for (uint32_t t = 0; t < 10u && (mm32(x->op + 0x04u) & 1u); ++t) usb_sleep_ms(ring, 10u);
    for (uint32_t p = 0; p < nports; ++p) {
        const uintptr_t reg = port_reg(x, static_cast<uint8_t>(p));
        if (!(mm32(reg) & kPortPp)) w32(reg, (mm32(reg) & kPortKeep) | kPortPp);
    }

    b.name = "xhci-usb";
    b.gone = [](UsbHcd* hcd) { return self(hcd)->gone(); };
    b.port_sc = [](UsbHcd* hcd, uint8_t port, uint8_t* major) {
        *major = self(hcd)->port_major[port];
        return mm32(port_reg(self(hcd), port));
    };
    b.port_connected = xhci_port_connected;
    b.port_changed = xhci_port_changed;
    b.ports_event = xhci_ports_event;
    b.announces = true;
    b.port_reset = xhci_port_reset;
    b.control_xfer = xhci_control_xfer;
    b.hub_child_attach = xhci_hub_child_attach;
    b.pipe_open = xhci_pipe_open;
    b.pipe_queue = xhci_pipe_queue;
    b.pipe_poll = xhci_pipe_poll;
    b.pipe_reset = xhci_pipe_reset;
    b.pipe_close = xhci_pipe_close;
    b.detach = xhci_detach;
    b.irq_enable = xhci_irq_enable;
    b.irq_ack = xhci_irq_ack;
    b.stop = xhci_stop;
    return &b;
}

} // namespace usb
