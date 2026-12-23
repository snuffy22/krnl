// USB service: host controllers, enumeration, hubs and hotplug
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "usb-srv/bus.h"
#include "abi/platform.h"
#include "common/klog.h"
#include "common/mem.h"
#include "common/read_all.h"

namespace usb {

Host* g_hosts = nullptr;
Device* g_devices = nullptr;

namespace {

uint32_t g_next_id = 1;

constexpr uint16_t kPortConnection = 0, kPortReset = 4, kPortPower = 8; // hub port features
constexpr uint8_t kMaxDepth = 5;
constexpr const char* kSpeedNames[] = {"low", "full", "high", "super"};

int32_t ctrl(const Device& d, const SetupPacket& s, void* data = nullptr) {
    return d.host->hcd->control_xfer(d.host->hcd, d.dev.addr, d.dev.speed, d.dev.ep0_max_pkt, s, data, abi::le16_to_cpu(s.wLength));
}

uint8_t take_addr(Host* h) {
    for (uint32_t a = 1; a < 128u; ++a) {
        if (h->used[a / 32u] & (1u << (a % 32u))) continue;
        h->used[a / 32u] |= 1u << (a % 32u);
        return static_cast<uint8_t>(a);
    }
    return 0;
}

bool read_config(const Device& d, uint8_t index, usr::Vec<uint8_t>* out) {
    uint8_t hdr[9]{};
    const uint16_t value = static_cast<uint16_t>((kDescConfig << 8) | index);
    if (ctrl(d, make_setup(0x80u, kReqGetDescriptor, value, 0u, 9u), hdr) < 9) return false;
    uint16_t total = abi::rd_le16(hdr + 2);
    if (total > d.host->hcd->max_ctrl) total = d.host->hcd->max_ctrl;
    if (total < 9u || !out->resize(total)) return false;
    const int32_t n = ctrl(d, make_setup(0x80u, kReqGetDescriptor, value, 0u, total), out->data());
    return n >= 9 && out->resize(static_cast<size_t>(n));
}

void remove(Device* d) {
    for (Device* c = g_devices; c;) {
        if (c->parent != d) {
            c = c->next;
            continue;
        }
        remove(c);
        c = g_devices; // the list has changed
    }
    UsbHcd* hcd = d->host->hcd;
    device_pipes_gone(d);
    usb_pipe_close(hcd, &d->status);
    if (hcd->detach) hcd->detach(hcd, d->dev.addr);
    d->host->used[d->dev.addr / 32u] &= ~(1u << (d->dev.addr % 32u));
    for (Device** at = &g_devices; *at; at = &(*at)->next) {
        if (*at != d) continue;
        *at = d->next;
        break;
    }
    usr::destroy(d);
    device_list_changed();
}

Device* child(Host* h, Device* parent, uint8_t port) {
    for (Device* d = g_devices; d; d = d->next) if (d->host == h && d->parent == parent && d->port == port) return d;
    return nullptr;
}

void hub_start(Device* d);

// "usb <controller>-<port>[.<port>...]" of a device or of a port without one
void log_port(usr::KlogLine& log, const Host* h, const Device* parent, uint8_t port) {
    if (parent) {
        log_port(log, h, parent->parent, parent->port);
        log.s(".").u(port + 1u);
    } else {
        log.s("usb ").u(h->number).s("-").u(port + 1u);
    }
}

// Shows with three transfers in a row that the interrupt arrives. A keyboard or a hub may not complete any for long.
void prove_irq(Device* d) {
    UsbHcd* hcd = d->host->hcd;
    if (!hcd->irq_id || d->host->irq_seen) return;
    uint8_t status[2]{};
    for (uint32_t i = 0; i < 3u; ++i) {
        (void)hcd->irq_ack(hcd);
        (void)usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kIrqPoll, hcd->irq_id, 0, 0, 0, 110));
        if (ctrl(*d, make_setup(0x80u, 0x00u, 0u, 0u, 2u), status) < 2) return; // GET_STATUS
        int32_t arrived = abi::kErrAgain;
        while (arrived == abi::kErrAgain) arrived = usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kIrqWait, hcd->irq_id, 0, 0, 20u, 111));
        if (arrived != 1 || !hcd->irq_ack(hcd)) return;
    }
    d->host->irq_seen = true;
}

// Gives the device that answers at address 0 the address `addr` and reads its device descriptor.
bool address(Device* d, uint8_t addr) {
    UsbDevice& v = d->dev;
    constexpr uint16_t kValue = kDescDevice << 8;
    v.addr = 0u;
    v.ep0_max_pkt = v.speed == UsbSpeed::kSuper ? 512u : v.speed == UsbSpeed::kHigh ? 64u : 8u;
    // The first 8 bytes hold bMaxPacketSize0.
    if (ctrl(*d, make_setup(0x80u, kReqGetDescriptor, kValue, 0u, 8u), d->desc) < 8) return false;
    const uint8_t mps0 = d->desc[7];
    if (v.speed != UsbSpeed::kSuper && (mps0 == 8u || mps0 == 16u || mps0 == 32u || mps0 == 64u)) v.ep0_max_pkt = mps0;
    if (ctrl(*d, make_setup(0x00u, kReqSetAddress, addr, 0u, 0u)) < 0) return false;
    v.addr = addr;
    usb_sleep_ms(g_ring, 2u);
    return ctrl(*d, make_setup(0x80u, kReqGetDescriptor, kValue, 0u, 18u), d->desc) >= 18;
}

// Enumerates the device that answers at address 0.
bool attach(Host* h, Device* parent, uint8_t port, UsbSpeed speed) {
    UsbHcd* hcd = h->hcd;
    Device* d = usr::make<Device>();
    const uint8_t addr = d ? take_addr(h) : 0u;
    if (!addr) {
        usr::destroy(d);
        return false;
    }
    d->host = h;
    d->parent = parent;
    d->port = port;
    d->depth = parent ? static_cast<uint8_t>(parent->depth + 1u) : 0u;
    UsbDevice& v = d->dev;
    v.speed = speed;
    const uint8_t* desc = d->desc;
    const bool ok = [&] {
        if (!address(d, addr)) return false;
        v.dev_class = desc[4];
        v.vendor    = abi::rd_le16(desc + 8);
        v.product   = abi::rd_le16(desc + 10);
        v.configs   = desc[17];
        return read_config(*d, 0u, &d->config) &&
               ctrl(*d, make_setup(0x00u, kReqSetConfig, d->config[5], 0u, 0u)) >= 0;
    }();
    {
        usr::KlogLine log(g_ring);
        log_port(log, h, parent, port);
        log.s(" ").s(kSpeedNames[static_cast<uint8_t>(speed)]).s(" ").x(v.vendor, 4).s(":").x(v.product, 4);
        log.s(" class ").x(v.dev_class, 2).s(ok ? "" : " does not answer");
    }
    if (!ok) {
        if (hcd->detach) hcd->detach(hcd, v.addr);
        h->used[addr / 32u] &= ~(1u << (addr % 32u));
        usr::destroy(d);
        return false;
    }
    v.config_val = d->config[5];
    d->id = g_next_id++;
    Device** end = &g_devices;
    while (*end) end = &(*end)->next;
    *end = d;
    device_list_changed();
    prove_irq(d);
    if (v.dev_class == kClassHub && d->depth < kMaxDepth) hub_start(d);
    return true;
}

// --- Hubs ---

bool port_status(Device* hub, uint32_t port, uint8_t st[4]) {
    return ctrl(*hub, make_setup(0xA3u, 0x00u, 0u, static_cast<uint16_t>(port), 4u), st) >= 4;
}

int32_t port_feature(Device* hub, bool set, uint16_t feature, uint32_t port) {
    return ctrl(*hub, make_setup(0x23u, set ? 0x03u : 0x01u, feature, static_cast<uint16_t>(port), 0u));
}

enum class PortReset : uint8_t { kReady, kRetry, kGone };

// Resets port `port` of a hub, whose device then answers at address 0.
PortReset hub_port_reset(Device* hub, uint32_t port, UsbSpeed* speed) {
    uint8_t st[4]{};
    if (port_feature(hub, true, kPortReset, port) < 0) return PortReset::kGone;
    bool ready = false;
    for (uint32_t t = 0; t < 50u && !ready; ++t) {
        usb_sleep_ms(g_ring, 10u);
        if (!port_status(hub, port, st)) return PortReset::kGone;
        ready = (st[0] & 0x13u) == 0x03u; // connected, enabled, reset finished
    }
    (void)port_feature(hub, false, 20u, port); // C_PORT_RESET
    (void)port_feature(hub, false, 16u, port); // C_PORT_CONNECTION
    if (!(st[0] & 1u)) return PortReset::kGone;
    if (!ready) return PortReset::kRetry;
    const uint16_t bits = abi::rd_le16(st);
    *speed = hub->dev.speed == UsbSpeed::kSuper ? UsbSpeed::kSuper
           : (bits & 0x0200u) ? UsbSpeed::kLow : (bits & 0x0400u) ? UsbSpeed::kHigh : UsbSpeed::kFull;
    usb_sleep_ms(g_ring, 10u); // reset recovery
    UsbHcd* hcd = hub->host->hcd;
    return !hcd->hub_child_attach || hcd->hub_child_attach(hcd, hub->dev.addr, static_cast<uint8_t>(port), hub->hub_ports, *speed)
               ? PortReset::kReady : PortReset::kRetry;
}

// Port numbers of a hub start at 1.
void hub_port(Device* hub, uint32_t port) {
    uint8_t st[4]{};
    if (!port_status(hub, port, st)) return;
    const uint16_t changes = abi::rd_le16(st + 2);
    // Every change reported has to be cleared, or the hub reports it again.
    constexpr uint16_t kClear[] = {16, 17, 18, 19, 20, 29, 25, 26};
    for (uint32_t i = 0; i < 8u; ++i) if (changes & (1u << i)) (void)port_feature(hub, false, kClear[i], port);

    Device* old = child(hub->host, hub, static_cast<uint8_t>(port - 1u));
    const bool connected = (st[0] & (1u << kPortConnection)) != 0u;
    if (old && connected && !(changes & 1u)) return;
    if (old) remove(old);
    if (!connected) return;
    if (changes & 1u) usb_sleep_ms(g_ring, 100u); // debounce

    for (uint32_t tries = 0; tries < 3u; ++tries) {
        UsbSpeed speed = UsbSpeed::kFull;
        const PortReset r = hub_port_reset(hub, port, &speed);
        if (r == PortReset::kGone || (r == PortReset::kReady && attach(hub->host, hub, static_cast<uint8_t>(port - 1u), speed))) return;
    }
}

void hub_start(Device* d) {
    UsbHcd* hcd = d->host->hcd;
    const bool ss = d->dev.speed == UsbSpeed::kSuper;
    uint8_t desc[16]{};
    const uint16_t value = static_cast<uint16_t>((ss ? kDescHubSuper : kDescHub) << 8);
    if (ctrl(*d, make_setup(0xA0u, kReqGetDescriptor, value, 0u, ss ? 12u : 8u), desc) < 6) return;
    if (ss) (void)ctrl(*d, make_setup(0x20u, 0x0Cu, d->depth, 0u, 0u)); // SET_HUB_DEPTH
    d->hub_ports = desc[2];
    for (uint32_t p = 1; p <= d->hub_ports; ++p) (void)port_feature(d, true, kPortPower, p);
    usb_sleep_ms(g_ring, desc[5] * 2u + 100u); // power good, then connection debounce

    const uint32_t id = d->id;
    for (uint32_t p = 1; device_find(id) && p <= d->hub_ports; ++p) hub_port(d, p);
    if (!device_find(id)) return;

    uint8_t ep = 0, interval = 0;
    uint16_t max_pkt = 0;
    each_descriptor(d, [&](const uint8_t* e, uint8_t n) {
        if (ep || e[1] != kDescEndpoint || n < 7u || !(e[2] & 0x80u) || (e[3] & 3u) != 3u) return;
        ep = e[2] & 0x0Fu;
        max_pkt = abi::rd_le16(e + 4) & 0x7FFu;
        interval = e[6];
    });
    if (!ep || !max_pkt) return;
    UsbPipe& s = d->status;
    usb_pipe_endpoint(&s, d->dev, ep, true, max_pkt);
    s.is_intr  = true;
    s.interval = interval;
    s.slots    = 2;
    s.bufs     = 1;
    s.buf_size = 1024;
    if (usb_pipe_open(hcd, &s)) (void)usb_pipe_submit(hcd, &s, 0, max_pkt);
    else s = UsbPipe{};
}

// True if a hub had something to report; the device list may have changed then.
bool hub_check(Device* d) {
    UsbHcd* hcd = d->host->hcd;
    UsbXfer x{};
    if (!d->status.xfer || !usb_pipe_next(hcd, &d->status, &x)) return false;
    if (x.state != XferState::kDone) {
        // An unplugged hub fails as well; the port above tells.
        if (!usb_pipe_recover(hcd, &d->status)) usb_pipe_close(hcd, &d->status);
        else (void)usb_pipe_submit(hcd, &d->status, 0, d->status.max_pkt);
        return true;
    }
    usr::Vec<uint8_t> bits;
    const bool have = bits.append(d->status.data(0), x.len);
    (void)usb_pipe_submit(hcd, &d->status, 0, d->status.max_pkt);
    const uint32_t id = d->id;
    for (uint32_t p = 1; have && p <= d->hub_ports && p / 8u < bits.size() && device_find(id); ++p) {
        if (bits[p / 8u] & (1u << (p % 8u))) hub_port(d, p);
    }
    return true;
}

// --- Root ports ---

void root_port(Host* h, uint8_t port) {
    UsbHcd* hcd = h->hcd;
    const bool now = hcd->port_connected(hcd, port);
    const bool changed = hcd->port_changed(hcd, port); // unplugged and plugged in again since the last look
    if (now == (h->connected[port] != 0u) && !(now && changed)) return;
    if (Device* old = child(h, nullptr, port)) remove(old);
    h->connected[port] = 0u;
    if (!now) return;
    usb_sleep_ms(g_ring, 100u); // debounce
    (void)hcd->port_changed(hcd, port);
    if (!hcd->port_connected(hcd, port)) return;
    for (uint32_t tries = 0; tries < 3u; ++tries) {
        UsbSpeed speed = UsbSpeed::kFull;
        if (!hcd->port_reset(hcd, port, &speed)) {
            if (hcd->port_connected(hcd, port)) continue;
            break;
        }
        usb_sleep_ms(g_ring, 10u); // reset recovery
        if (attach(h, nullptr, port, speed)) break;
    }
    (void)hcd->port_changed(hcd, port);
    // One that cannot be used is left alone until it is plugged in again.
    h->connected[port] = hcd->port_connected(hcd, port) ? 1u : 0u;
}

bool is_usb_class(const char* line, size_t len) {
    constexpr char kTag[] = "cls=0c:03";
    for (size_t k = 17; k + sizeof(kTag) - 1u <= len; ++k) if (__builtin_memcmp(line + k, kTag, sizeof(kTag) - 1u) == 0) return true;
    return false;
}

bool add_controller(UsbHcd* hcd, uint32_t irq, const char* location, uint32_t pci = 0) {
    Host* h = hcd ? usr::make<Host>() : nullptr;
    if (!h || !h->connected.resize(hcd->num_ports)) {
        if (hcd) hcd->stop(hcd);
        usr::destroy(h);
        return false;
    }
    for (uint8_t& c : h->connected) c = 0u;
    h->hcd = hcd;
    h->pci = pci;
    if (hcd->irq_enable && irq) (void)hcd->irq_enable(hcd, irq);
    Host** end = &g_hosts;
    while (*end) {
        h->number = (*end)->number + 1u;
        end = &(*end)->next;
    }
    *end = h;
    usr::KlogLine(g_ring).s("usb ").u(h->number).s(": ").s(hcd->name).s(" at ").s(location)
        .s(", ports ").u(hcd->num_ports).s(hcd->irq_id ? ", irq " : ", polled, irq ").u(irq);
    return true;
}

void add_host(uint32_t bdf, uint32_t pid, bool added = false) {
    abi::PciDevInfo info{};
    if (usr::pci_map(g_ring, bdf, &info) != 0 || (info.owner_pid && info.owner_pid != pid)) return;
    char row[8];
    usr::pci_format_bdf(row, bdf);
    if (usr::pci_bind(g_ring, row, "usb-srv", pid) < 0) return;
    UsbHcd* hcd = info.prog_if == kProgIfXhci ? probe_xhci_pci(g_ring, info)
                : info.prog_if == kProgIfEhci ? probe_ehci_pci(g_ring, info)
                : info.prog_if == kProgIfOhci ? probe_ohci_pci(g_ring, info)
                : info.prog_if == kProgIfUhci ? probe_uhci_pci(g_ring, info) : nullptr;
    const bool removable = added || (info.vendor == 0x8086 && info.device == 0x15d4);
    if (!add_controller(hcd, info.irq, row, removable ? bdf + 1u : 0u)) (void)usr::pci_unbind(g_ring, row);
}

void platform_hosts(uint32_t kind) {
    usr::for_each_platform_dev(g_ring, [&](uint32_t, const abi::PlatformDevInfo& info) {
        UsbHcd* hcd = kind == abi::kPlatformEhci ? probe_ehci_mmio(g_ring, info.mmio_va, info.mmio_size)
                    : kind == abi::kPlatformDwc2 ? probe_dwc2_mmio(g_ring, info.mmio_va)
                                                 : probe_ohci_mmio(g_ring, info.mmio_va);
        (void)add_controller(hcd, info.irq, "platform MMIO");
        return true;
    }, kind);
}

} // namespace

void hosts_init(uint32_t pid) {
    platform_hosts(abi::kPlatformEhci);
    platform_hosts(abi::kPlatformOhci);
    platform_hosts(abi::kPlatformDwc2);
    usr::Vec<char> list;
    if (usr::read_all(g_ring, "/dev/pci", list)) {
        // EHCI first: it takes the shared ports and leaves slower devices to its companions.
        for (uint32_t pass = 0; pass < 2u; ++pass) {
            usr::for_each_pci_row(list.data(), [&](const usr::PciRow& row) {
                if (!is_usb_class(row.line, row.len)) return true;
                abi::PciDevInfo info{};
                if (usr::pci_map(g_ring, row.bdf, &info) == 0 && (info.prog_if == kProgIfEhci) == (pass == 0u)) add_host(row.bdf, pid);
                return true;
            });
        }
    }
    if (g_hosts) usb_sleep_ms(g_ring, 100u); // devices show up after the ports have been powered
}

// The USB-C xHCI can disappear with the last cable. Retire its USB
// devices before releasing the controller and allow the same BDF to return.
bool hosts_rescan(uint32_t pid) {
    for (Host** at = &g_hosts; *at;) {
        Host* h = *at;
        if (!h->pci || !h->hcd->gone || !h->hcd->gone(h->hcd)) {
            at = &h->next;
            continue;
        }
        char row[8];
        usr::pci_format_bdf(row, h->pci - 1u);
        usr::KlogLine(g_ring).s("usb controller removed at ").s(row);
        *at = h->next;
        for (uint32_t p = 0; p < h->hcd->num_ports; ++p) {
            if (Device* d = child(h, nullptr, static_cast<uint8_t>(p))) remove(d);
        }
        h->hcd->stop(h->hcd);
        (void)usr::pci_unbind(g_ring, row);
        usr::destroy(h);
    }
    const int32_t result = usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kDevMap, 0, 0, 0, abi::kDevMapPciUsbScan, 120));
    if (result > 0) {
        add_host(static_cast<uint32_t>(result - 1), pid, true);
        usb_sleep_ms(g_ring, 100u); // same power-good delay as at boot
    }
    return result >= 0;
}

// Whether a hub or a root port has something to report
bool hosts_changed() {
    bool any = false;
    for (const Host* h = g_hosts; h; h = h->next) any |= h->hcd->ports_event && h->hcd->ports_event(h->hcd);
    for (Device* d = g_devices; d; d = d->next) {
        if (!d->hub_ports || !d->status.xfer) continue;
        d->host->hcd->pipe_poll(d->host->hcd, &d->status);
        any |= d->status.head != d->status.done;
    }
    return any;
}

void hosts_check() {
    for (Host* h = g_hosts; h; h = h->next) {
        bool used = false;
        for (uint32_t p = 0; p < h->hcd->num_ports; ++p) {
            root_port(h, static_cast<uint8_t>(p));
            used |= h->connected[p] != 0u;
        }
        if (!used && h->hcd->rest) h->hcd->rest(h->hcd);
    }
    for (Device* d = g_devices; d;) d = d->hub_ports && hub_check(d) ? g_devices : d->next;
}

Device* device_find(uint32_t id) {
    for (Device* d = g_devices; d; d = d->next) if (d->id == id) return d;
    return nullptr;
}

bool device_configure(Device* d, uint8_t value) {
    if (value == d->dev.config_val) return true;
    usr::Vec<uint8_t> c;
    for (uint8_t i = 0; i < d->dev.configs; ++i) {
        if (!read_config(*d, i, &c) || c[5] != value) continue;
        if (ctrl(*d, make_setup(0x00u, kReqSetConfig, value, 0u, 0u)) < 0) return false;
        d->config = static_cast<usr::Vec<uint8_t>&&>(c);
        d->dev.config_val = value;
        return true;
    }
    return false;
}

bool device_reset(Device* d) {
    Host* h = d->host;
    UsbHcd* hcd = h->hcd;
    const UsbDevice was = d->dev;
    uint8_t desc[18];
    __builtin_memcpy(desc, d->desc, sizeof(desc));
    device_pipes_gone(d);
    Device* const hub = d->parent;
    const uint8_t port = d->port;
    const bool replaced = !hub && hcd->port_changed(hcd, port); // since the last look
    bool ok = false, there = !replaced;
    if (hub && hcd->detach) hcd->detach(hcd, was.addr);
    for (uint32_t tries = 0; there && !ok && tries < 3u; ++tries) {
        bool ready = false;
        if (hub) {
            const PortReset r = hub_port_reset(hub, port + 1u, &d->dev.speed);
            ready = r == PortReset::kReady;
            there = r != PortReset::kGone;
        } else {
            ready = hcd->port_reset(hcd, port, &d->dev.speed);
            there = hcd->port_connected(hcd, port);
            usb_sleep_ms(g_ring, 10u); // reset recovery
        }
        ok = ready && address(d, was.addr);
        if (ready && !ok && hub && hcd->detach) hcd->detach(hcd, d->dev.addr);
    }
    const bool answers = ok;
    usr::Vec<uint8_t> config;
    for (uint8_t i = 0; ok && i < was.configs; ++i) if (read_config(*d, i, &config) && config[5] == was.config_val) break;
    ok = ok && d->dev.speed == was.speed && __builtin_memcmp(desc, d->desc, sizeof(desc)) == 0 && config.size() == d->config.size() &&
         __builtin_memcmp(config.data(), d->config.data(), config.size()) == 0 &&
         ctrl(*d, make_setup(0x00u, kReqSetConfig, was.config_val, 0u, 0u)) >= 0;
    {
        usr::KlogLine log(g_ring);
        log_port(log, h, hub, port);
        log.s(ok ? " reset" : " did not come back from a reset");
    }
    if (ok) {
        if (!hub) (void)hcd->port_changed(hcd, port); // of the reset itself
        return true;
    }
    d->dev.addr = was.addr;
    remove(d);
    if (!hub) h->connected[port] = !answers && !replaced && hcd->port_connected(hcd, port) ? 1u : 0u;
    if (!answers && !replaced) return false; // left alone until it is plugged in again
    if (hub) hub_port(hub, port + 1u);
    else root_port(h, port);
    return false;
}

int32_t device_endpoint_iface(const Device* d, uint8_t ep) {
    int32_t iface = -1, found = -1;
    each_descriptor(d, [&](const uint8_t* e, uint8_t n) {
        if (e[1] == kDescInterface && n >= 9u) iface = e[2];
        else if (e[1] == kDescEndpoint && n >= 7u && e[2] == ep && found < 0) found = iface;
    });
    return found;
}

bool device_has_iface(const Device* d, uint8_t iface) {
    bool found = false;
    each_descriptor(d, [&](const uint8_t* e, uint8_t n) { found |= e[1] == kDescInterface && n >= 9u && e[2] == iface; });
    return found;
}

} // namespace usb
