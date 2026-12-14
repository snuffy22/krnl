// Standalone xHCI USB boot-protocol keyboard and mouse driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/hid_drv.h"

namespace hid {
namespace {

struct XhciTrb {
    uint64_t param;
    uint32_t status;
    uint32_t control;
};
static_assert(sizeof(XhciTrb) == 16, "xHCI TRB must be 16 bytes");

struct XhciErstEntry {
    uint64_t ring_base;
    uint32_t ring_size;
    uint32_t reserved;
};

constexpr uint32_t kRingTrbs = 64;
constexpr uint32_t kMaxHidSlots = 2;

struct XhciSlotState {
    uintptr_t ctx_va = 0;
    uint64_t  ctx_pa = 0;
    uint32_t  ep0_enq = 0;
    uint32_t  ep0_pcs = 1;
    uint32_t  ep1_enq = 0;
    uint32_t  ep1_pcs = 1;
    uint8_t   slot_id = 0;
    bool      is_mouse = false;
    uint8_t   prev_keys[6]{};
    uint8_t   prev_btns = 0;
};

struct XhciDev {
    HidDev base;
    HidDev* ps2_fallback = nullptr;
    uintptr_t mmio = 0;
    uintptr_t op_base = 0;
    uintptr_t db_base = 0;
    uintptr_t rt_base = 0;

    uintptr_t dcbaa_va = 0, cmd_va = 0, evt_va = 0;
    uint64_t  dcbaa_pa = 0, cmd_pa = 0, evt_pa = 0;

    uint32_t  cmd_enq = 0;
    uint32_t  cmd_pcs = 1;
    uint32_t  evt_deq = 0;
    uint32_t  evt_ccs = 1;

    XhciSlotState slots[kMaxHidSlots]{};
    uint32_t slot_count = 0;
    uint8_t  kbd_slot_id = 0;
    uint8_t  mouse_slot_id = 0;
};

XhciDev g_xhci{};

inline uintptr_t xhci_dma_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x00000010001A0000ULL;
#else
    return 0x101A0000U;
#endif
}

inline void xhci_mb() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

inline uint32_t x_r32(uintptr_t addr) {
    return abi::le32_to_cpu(*reinterpret_cast<const volatile uint32_t*>(addr));
}

inline void x_w32(uintptr_t addr, uint32_t v) {
    *reinterpret_cast<volatile uint32_t*>(addr) = abi::cpu_to_le32(v);
}

inline void x_w64(uintptr_t addr, uint64_t v) {
    x_w32(addr, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    x_w32(addr + 4, static_cast<uint32_t>(v >> 32));
}

bool xhci_alloc_dma(abi::IoRing& ring, uintptr_t va, uint64_t* pa_out) {
    uint64_t pa = 0;
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, va, 4096, 0, 140);
    sq.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    if (usr::ring_call(ring, sq) != 0 || pa == 0) return false;
    auto* p = reinterpret_cast<volatile uint8_t*>(va);
    for (size_t i = 0; i < 4096; ++i) p[i] = 0;
    *pa_out = pa;
    return true;
}

void write_trb(volatile XhciTrb* dst, uint64_t param, uint32_t status, uint32_t control) {
    auto* w = reinterpret_cast<volatile uint32_t*>(dst);
    w[0] = abi::cpu_to_le32(static_cast<uint32_t>(param & 0xFFFFFFFFu));
    w[1] = abi::cpu_to_le32(static_cast<uint32_t>(param >> 32));
    w[2] = abi::cpu_to_le32(status);
    xhci_mb();
    w[3] = abi::cpu_to_le32(control);
}

bool pop_event(XhciDev* d, XhciTrb* out) {
    auto* evt = reinterpret_cast<volatile XhciTrb*>(d->evt_va);
    auto* w = reinterpret_cast<const volatile uint32_t*>(&evt[d->evt_deq]);
    xhci_mb();
    const uint32_t ctrl = abi::le32_to_cpu(w[3]);
    if ((ctrl & 1u) != d->evt_ccs) return false;
    const uint64_t p_lo = abi::le32_to_cpu(w[0]);
    const uint64_t p_hi = abi::le32_to_cpu(w[1]);
    out->param   = p_lo | (p_hi << 32);
    out->status  = abi::le32_to_cpu(w[2]);
    out->control = ctrl;

    d->evt_deq = (d->evt_deq + 1u) % kRingTrbs;
    if (d->evt_deq == 0) d->evt_ccs ^= 1u;
    const uint64_t erdp = d->evt_pa + static_cast<uint64_t>(d->evt_deq) * sizeof(XhciTrb);
    x_w64(d->rt_base + 0x20u + 0x18u, erdp | (1ULL << 3)); // EHB=1
    return true;
}

bool submit_cmd(XhciDev* d, abi::IoRing& ring, uint64_t param, uint32_t status, uint32_t type_flags,
                uint8_t* slot_out = nullptr) {
    auto* cmd = reinterpret_cast<volatile XhciTrb*>(d->cmd_va);
    if (d->cmd_enq == kRingTrbs - 1) {
        // Link TRB back to ring start (toggle cycle).
        write_trb(&cmd[d->cmd_enq], d->cmd_pa, 0, (6u << 10) | (1u << 1) | d->cmd_pcs);
        d->cmd_enq = 0;
        d->cmd_pcs ^= 1u;
    }
    write_trb(&cmd[d->cmd_enq], param, status, type_flags | d->cmd_pcs);
    ++d->cmd_enq;
    xhci_mb();
    x_w32(d->db_base, 0); // Host Controller Command Doorbell

    XhciTrb ev{};
    for (uint32_t spin = 0; spin < 500000u; ++spin) {
        if (pop_event(d, &ev)) {
            const uint32_t etype = (ev.control >> 10) & 0x3Fu;
            if (etype == 33u) { // Command Completion Event
                const uint32_t cc = (ev.status >> 24) & 0xFFu;
                if (slot_out) *slot_out = static_cast<uint8_t>((ev.control >> 24) & 0xFFu);
                return cc == 1u; // Success
            }
        }
        if ((spin & 0x3FFFu) == 0x3FFFu) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 141));
        }
    }
    return false;
}

void queue_ep1_in_trb(XhciDev* d, XhciSlotState& st) {
    if (st.slot_id == 0) return;
    // EP1 IN transfer ring lives at ctx_va + 0xC00 (32 TRBs), report buffer at ctx_va + 0xF00.
    auto* ep1 = reinterpret_cast<volatile XhciTrb*>(st.ctx_va + 0xC00);
    const uint64_t ep1_pa = st.ctx_pa + 0xC00;
    const uint64_t buf_pa = st.ctx_pa + 0xF00;
    if (st.ep1_enq == 31u) {
        write_trb(&ep1[31], ep1_pa, 0, (6u << 10) | (1u << 1) | st.ep1_pcs);
        st.ep1_enq = 0;
        st.ep1_pcs ^= 1u;
    }
    const uint32_t rlen = st.is_mouse ? 4u : 8u;
    // Normal TRB (type=1), IOC=1 (bit 5).
    write_trb(&ep1[st.ep1_enq], buf_pa, rlen, (1u << 10) | (1u << 5) | st.ep1_pcs);
    ++st.ep1_enq;
    xhci_mb();
    x_w32(d->db_base + static_cast<uintptr_t>(st.slot_id) * 4u, 3u); // DCI 3 = EP1 IN
}

bool ep0_get_config_desc(XhciDev* d, XhciSlotState& st, abi::IoRing& ring, uint8_t* out_proto) {
    auto* ep0 = reinterpret_cast<volatile XhciTrb*>(st.ctx_va + 0x900u);
    const uint64_t desc_pa = st.ctx_pa + 0xF40u;
    auto* desc = reinterpret_cast<volatile uint8_t*>(st.ctx_va + 0xF40u);
    for (size_t i = 0; i < 64; ++i) desc[i] = 0;

    // GET_DESCRIPTOR: bmRequestType=0x80, bRequest=0x06, wValue=0x0200 (Config), wIndex=0, wLength=32.
    const uint64_t setup = 0x0020000002000680ULL;
    write_trb(&ep0[st.ep0_enq++], setup, 8u, (2u << 10) | (3u << 16) | (1u << 6) | st.ep0_pcs); // Setup, TRT=IN(3), IDT
    write_trb(&ep0[st.ep0_enq++], desc_pa, 32u, (3u << 10) | (1u << 16) | st.ep0_pcs);          // Data IN (DIR=1)
    write_trb(&ep0[st.ep0_enq++], 0ULL, 0u, (4u << 10) | (1u << 5) | st.ep0_pcs);               // Status OUT (DIR=0), IOC
    xhci_mb();
    x_w32(d->db_base + static_cast<uintptr_t>(st.slot_id) * 4u, 1u); // DCI 1 = EP0

    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        XhciTrb ev{};
        if (pop_event(d, &ev)) {
            const uint32_t etype = (ev.control >> 10) & 0x3Fu;
            const uint32_t ev_slot = (ev.control >> 24) & 0xFFu;
            if (etype == 32u && ev_slot == st.slot_id) {
                // Scan descriptors for Interface Descriptor (type 4), HID class (3).
                size_t off = 0;
                while (off + 2 <= 32) {
                    const uint8_t dlen = desc[off];
                    const uint8_t dtype = desc[off + 1];
                    if (dlen < 2 || off + dlen > 32) break;
                    if (dtype == 4u && dlen >= 9 && desc[off + 5] == 3u) {
                        if (out_proto) *out_proto = desc[off + 7];
                        return true;
                    }
                    off += dlen;
                }
                return false;
            }
        }
        if ((spin & 0xFFu) == 0xFFu) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 62));
        }
    }
    return false;
}

uint8_t usb_hid_to_ascii(uint8_t usage, bool shift) {
    if (usage >= 0x04 && usage <= 0x1D) {
        return static_cast<uint8_t>((shift ? 'A' : 'a') + (usage - 0x04));
    }
    static constexpr char kNum[]  = "1234567890";
    static constexpr char kNumS[] = "!@#$%^&*()";
    if (usage >= 0x1E && usage <= 0x27) {
        return static_cast<uint8_t>((shift ? kNumS : kNum)[usage - 0x1E]);
    }
    switch (usage) {
        case 0x28: return '\n';
        case 0x2A: return '\b';
        case 0x2B: return '\t';
        case 0x2C: return ' ';
        case 0x2D: return shift ? '_' : '-';
        case 0x2E: return shift ? '+' : '=';
        case 0x37: return shift ? '>' : '.';
        case 0x38: return shift ? '?' : '/';
        default:   return 0;
    }
}

void xhci_poll_hw(HidDev* self, abi::IoRing& /*ring*/, const EventSink& sink) {
    auto* d = reinterpret_cast<XhciDev*>(self);
    XhciTrb ev{};
    while (pop_event(d, &ev)) {
        const uint32_t etype   = (ev.control >> 10) & 0x3Fu;
        const uint32_t dci     = (ev.control >> 16) & 0x1Fu;
        const uint8_t  ev_slot = static_cast<uint8_t>((ev.control >> 24) & 0xFFu);
        if (etype == 32u && dci == 3u) { // Transfer Event on EP1 IN
            for (uint32_t s = 0; s < d->slot_count; ++s) {
                auto& st = d->slots[s];
                if (st.slot_id != ev_slot) continue;
                const auto* rep = reinterpret_cast<const volatile uint8_t*>(st.ctx_va + 0xF00);
                if (st.is_mouse) {
                    const uint8_t btns = rep[0] & 0x07u;
                    const int8_t dx = static_cast<int8_t>(rep[1]);
                    const int8_t dy = static_cast<int8_t>(rep[2]);
                    if (sink.push_mouse) {
                        if (dx != 0) {
                            abi::InputEvent mev{};
                            mev.type = static_cast<uint16_t>(abi::InputEvType::kRel);
                            mev.code = 0;
                            mev.value = dx;
                            sink.push_mouse(sink.ctx, mev);
                        }
                        if (dy != 0) {
                            abi::InputEvent mev{};
                            mev.type = static_cast<uint16_t>(abi::InputEvType::kRel);
                            mev.code = 1;
                            mev.value = dy;
                            sink.push_mouse(sink.ctx, mev);
                        }
                        for (uint16_t b = 0; b < 3; ++b) {
                            const uint8_t mask = static_cast<uint8_t>(1u << b);
                            if ((btns & mask) != (st.prev_btns & mask)) {
                                abi::InputEvent bev{};
                                bev.type = static_cast<uint16_t>(abi::InputEvType::kBtn);
                                bev.code = b;
                                bev.value = (btns & mask) ? 1 : 0;
                                sink.push_mouse(sink.ctx, bev);
                            }
                        }
                    }
                    st.prev_btns = btns;
                } else {
                    const uint8_t mods = rep[0];
                    const bool shift = (mods & 0x22u) != 0;
                    for (int i = 0; i < 6; ++i) {
                        const uint8_t k = rep[2 + i];
                        if (k == 0) continue;
                        bool was_down = false;
                        for (int j = 0; j < 6; ++j) {
                            if (st.prev_keys[j] == k) { was_down = true; break; }
                        }
                        if (!was_down && sink.push_kbd) {
                            abi::InputEvent iev{};
                            iev.type  = static_cast<uint16_t>(abi::InputEvType::kKey);
                            iev.code  = k;
                            iev.value = 1;
                            iev.ascii = usb_hid_to_ascii(k, shift);
                            sink.push_kbd(sink.ctx, iev);
                        }
                    }
                    for (int i = 0; i < 6; ++i) st.prev_keys[i] = rep[2 + i];
                }
                queue_ep1_in_trb(d, st);
                break;
            }
        }
    }
}

void xhci_feed_scancode(HidDev* self, uint8_t sc, const EventSink& sink) {
    auto* d = reinterpret_cast<XhciDev*>(self);
    if (d->ps2_fallback && d->ps2_fallback->feed_scancode) {
        d->ps2_fallback->feed_scancode(d->ps2_fallback, sc, sink);
    }
}

void xhci_feed_mouse_byte(HidDev* self, uint8_t b, const EventSink& sink) {
    auto* d = reinterpret_cast<XhciDev*>(self);
    if (d->ps2_fallback && d->ps2_fallback->feed_mouse_byte) {
        d->ps2_fallback->feed_mouse_byte(d->ps2_fallback, b, sink);
    }
}

} // namespace

HidDev* probe_xhci_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (!pinfo.present || pinfo.mmio_va == 0) return nullptr;
    auto& d = g_xhci;
    d = XhciDev{};
    d.mmio = static_cast<uintptr_t>(pinfo.mmio_va);

    const uint32_t cap0 = x_r32(d.mmio + 0x00);
    const uint8_t caplen = static_cast<uint8_t>(cap0 & 0xFFu);
    if (caplen < 0x20 || caplen > 0x80) return nullptr;

    const uint32_t hcsparams1 = x_r32(d.mmio + 0x04);
    const uint32_t max_slots  = hcsparams1 & 0xFFu;
    const uint32_t max_ports  = (hcsparams1 >> 24) & 0xFFu;
    const uint32_t dboff      = x_r32(d.mmio + 0x14) & ~3u;
    const uint32_t rtsoff     = x_r32(d.mmio + 0x18) & ~0x1Fu;
    if (max_slots == 0 || max_ports == 0 || dboff >= 0x4000 || rtsoff >= 0x4000) return nullptr;

    d.op_base = d.mmio + caplen;
    d.db_base = d.mmio + dboff;
    d.rt_base = d.mmio + rtsoff;

    // 1. Halt and reset xHCI controller.
    x_w32(d.op_base + 0x00, x_r32(d.op_base + 0x00) & ~1u);
    for (uint32_t i = 0; i < 200000u && (x_r32(d.op_base + 0x04) & 1u) == 0; ++i) {}
    x_w32(d.op_base + 0x00, (1u << 1)); // HCRST
    for (uint32_t i = 0; i < 500000u &&
         ((x_r32(d.op_base + 0x00) & (1u << 1)) != 0 || (x_r32(d.op_base + 0x04) & (1u << 11)) != 0); ++i) {}
    if ((x_r32(d.op_base + 0x04) & (1u << 11)) != 0) return nullptr;

    // 2. Allocate DMA pages: DCBAA+ERST, Command Ring, Event Ring, and per-slot Context/EP pages.
    const uintptr_t base = xhci_dma_va_base();
    d.dcbaa_va = base + 0x0000;
    d.cmd_va   = base + 0x1000;
    d.evt_va   = base + 0x2000;
    if (!xhci_alloc_dma(ring, d.dcbaa_va, &d.dcbaa_pa) ||
        !xhci_alloc_dma(ring, d.cmd_va,   &d.cmd_pa)   ||
        !xhci_alloc_dma(ring, d.evt_va,   &d.evt_pa)) {
        return nullptr;
    }
    for (uint32_t s = 0; s < kMaxHidSlots; ++s) {
        d.slots[s].ctx_va = base + 0x3000u + static_cast<uintptr_t>(s) * 0x1000u;
        if (!xhci_alloc_dma(ring, d.slots[s].ctx_va, &d.slots[s].ctx_pa)) return nullptr;
    }

    // 3. Program CONFIG, DCBAAP, CRCR, Interrupter 0 ERST/ERDP/ERSTBA, then Run.
    const uint32_t slots = (max_slots > 32u) ? 32u : max_slots;
    x_w32(d.op_base + 0x38, slots);
    x_w64(d.op_base + 0x30, d.dcbaa_pa);
    x_w64(d.op_base + 0x18, d.cmd_pa | 1ULL); // RCS=1

    auto* erst = reinterpret_cast<volatile XhciErstEntry*>(d.dcbaa_va + 0x800);
    erst->ring_base = abi::cpu_to_le64(d.evt_pa);
    erst->ring_size = abi::cpu_to_le32(kRingTrbs);
    erst->reserved  = 0;
    const uintptr_t ir0 = d.rt_base + 0x20u;
    x_w32(ir0 + 0x08, 1u);                        // ERSTSZ = 1
    x_w64(ir0 + 0x18, d.evt_pa);                  // ERDP
    x_w64(ir0 + 0x10, d.dcbaa_pa + 0x800u);       // ERSTBA
    x_w32(ir0 + 0x00, 2u);                        // IMAN.IE = 1

    x_w32(d.op_base + 0x00, (1u << 0) | (1u << 2)); // RS | INTE
    for (uint32_t i = 0; i < 200000u && (x_r32(d.op_base + 0x04) & 1u) != 0; ++i) {}
    if ((x_r32(d.op_base + 0x04) & 1u) != 0) return nullptr;

    // 4. Scan root hub ports for connected USB HID devices (boot keyboard + boot mouse).
    for (uint32_t port = 0; port < max_ports && port < 16 && d.slot_count < kMaxHidSlots; ++port) {
        const uintptr_t portsc_addr = d.op_base + 0x400u + port * 0x10u;
        const uint32_t ps = x_r32(portsc_addr);
        if ((ps & 1u) == 0) continue; // Not connected (CCS=0)

        // Reset port (PR=1, preserve PP=bit9, clear RW1C status bits).
        x_w32(portsc_addr, (ps & 0x0E01C3E0u) | (1u << 4));
        for (uint32_t i = 0; i < 200000u && (x_r32(portsc_addr) & (1u << 1)) == 0; ++i) {}
        const uint32_t ps2 = x_r32(portsc_addr);
        if ((ps2 & (1u << 1)) == 0) continue; // PED=0
        const uint32_t speed = (ps2 >> 10) & 0xFu;

        uint8_t slot_id = 0;
        if (!submit_cmd(&d, ring, 0, 0, (9u << 10), &slot_id) || slot_id == 0) continue;

        auto& st = d.slots[d.slot_count];
        st.slot_id = slot_id;
        st.ep0_enq = 0;
        st.ep0_pcs = 1;
        st.ep1_enq = 0;
        st.ep1_pcs = 1;

        auto* dcbaa = reinterpret_cast<volatile uint64_t*>(d.dcbaa_va);
        dcbaa[slot_id] = abi::cpu_to_le64(st.ctx_pa);

        auto* in_ctx = reinterpret_cast<volatile uint32_t*>(st.ctx_va + 0x400);
        in_ctx[1] = abi::cpu_to_le32((1u << 0) | (1u << 1));
        in_ctx[8] = abi::cpu_to_le32((1u << 27) | (speed << 20));
        in_ctx[9] = abi::cpu_to_le32((port + 1u) << 16);
        const uint32_t mps0 = (speed == 4u) ? 512u : ((speed == 3u) ? 64u : 8u);
        in_ctx[17] = abi::cpu_to_le32((3u << 1) | (4u << 3) | (mps0 << 16));
        const uint64_t ep0_pa = st.ctx_pa + 0x900u;
        in_ctx[18] = abi::cpu_to_le32(static_cast<uint32_t>((ep0_pa | 1ULL) & 0xFFFFFFFFu));
        in_ctx[19] = abi::cpu_to_le32(static_cast<uint32_t>(ep0_pa >> 32));
        in_ctx[20] = abi::cpu_to_le32(8u);

        if (!submit_cmd(&d, ring, st.ctx_pa + 0x400u, 0,
                        (11u << 10) | (static_cast<uint32_t>(slot_id) << 24))) {
            st.slot_id = 0;
            continue;
        }

        // Identify HID Boot Keyboard (proto=1) vs Boot Mouse (proto=2) via Configuration Descriptor.
        uint8_t hid_proto = 1;
        (void)ep0_get_config_desc(&d, st, ring, &hid_proto);
        st.is_mouse = (hid_proto == 2u);

        // Configure Endpoint 1 IN (DCI=3, Interrupt IN, MaxPacketSize=8, Interval=4).
        in_ctx[1] = abi::cpu_to_le32((1u << 0) | (1u << 3));
        in_ctx[8] = abi::cpu_to_le32((3u << 27) | (speed << 20));
        in_ctx[32] = abi::cpu_to_le32(4u << 16);
        in_ctx[33] = abi::cpu_to_le32((3u << 1) | (7u << 3) | (8u << 16));
        const uint64_t ep1_pa = st.ctx_pa + 0xC00u;
        in_ctx[34] = abi::cpu_to_le32(static_cast<uint32_t>((ep1_pa | 1ULL) & 0xFFFFFFFFu));
        in_ctx[35] = abi::cpu_to_le32(static_cast<uint32_t>(ep1_pa >> 32));
        in_ctx[36] = abi::cpu_to_le32((8u << 16) | 8u);

        if (submit_cmd(&d, ring, st.ctx_pa + 0x400u, 0,
                       (12u << 10) | (static_cast<uint32_t>(slot_id) << 24))) {
            auto* ep0 = reinterpret_cast<volatile XhciTrb*>(st.ctx_va + 0x900u);
            write_trb(&ep0[st.ep0_enq++], 0x0000000000010900ULL, 8u, (2u << 10) | (1u << 6) | st.ep0_pcs);
            write_trb(&ep0[st.ep0_enq++], 0ULL, 0u, (4u << 10) | (1u << 16) | (1u << 5) | st.ep0_pcs);
            xhci_mb();
            x_w32(d.db_base + static_cast<uintptr_t>(slot_id) * 4u, 1u); // DCI 1 = EP0
            if (st.is_mouse) d.mouse_slot_id = slot_id;
            else d.kbd_slot_id = slot_id;
            ++d.slot_count;
            queue_ep1_in_trb(&d, st);
        } else {
            st.slot_id = 0;
        }
    }

    d.ps2_fallback = probe_ps2(ring);
    d.base.name = "xhci-usb";
    d.base.hw_present = true;
    d.base.kbd_irq = pinfo.irq;
    d.base.poll_hw = xhci_poll_hw;
    d.base.feed_scancode = xhci_feed_scancode;
    d.base.feed_mouse_byte = xhci_feed_mouse_byte;
    return &d.base;
}

void xhci_slot_info(const HidDev* dev, uint8_t* kbd_slot, uint8_t* mouse_slot) {
    if (kbd_slot) *kbd_slot = 0;
    if (mouse_slot) *mouse_slot = 0;
    if (!dev || dev != &g_xhci.base) return;
    if (kbd_slot) *kbd_slot = g_xhci.kbd_slot_id;
    if (mouse_slot) *mouse_slot = g_xhci.mouse_slot_id;
}

} // namespace hid
