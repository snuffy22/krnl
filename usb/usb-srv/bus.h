// USB service: host controllers, device tree and hotplug
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/usb.h"

namespace usb {

struct Claim {
    uint32_t session;
    uint8_t  iface;
    char     name[16];
};

struct Host {
    Host*    next = nullptr;
    UsbHcd*  hcd = nullptr;
    uint32_t number = 0;
    uint32_t pci = 0; // BDF + 1 for a removable controller
    uint32_t used[4]{1u, 0, 0, 0};   // device addresses
    usr::Vec<uint8_t> connected{};   // per root port
    bool     irq_seen = false;       // its interrupt has arrived at least once
    uint32_t missed = 0;             // completions found without one
    bool polled() const { return !hcd->irq_id || (!irq_seen && missed >= 3u); }
};

struct Device {
    Device*   next = nullptr;
    uint32_t  id = 0;
    Host*     host = nullptr;
    Device*   parent = nullptr;       // hub, null on a root port
    uint8_t   port = 0;               // of the parent or the root hub, from 0
    uint8_t   depth = 0;
    UsbDevice dev{};
    uint8_t   desc[18]{};             // device descriptor
    usr::Vec<uint8_t> config{};       // selected configuration with its interfaces and endpoints
    usr::Vec<Claim> claims{};
    uint8_t   hub_ports = 0;
    UsbPipe   status{};               // hub: status change endpoint
};

template <class F> void each_descriptor(const Device* d, F&& f) {
    const uint8_t* c = d->config.data();
    for (size_t off = 0, n = d->config.size(); off + 2u <= n && c[off] >= 2u && off + c[off] <= n; off += c[off]) f(c + off, c[off]);
}

// Only alternate setting zero describes the default interface. Other settings
// often repeat the same class for every supported streaming bandwidth.
template <class F> void each_default_interface(const Device* d, F&& f) {
    each_descriptor(d, [&](const uint8_t* e, uint8_t n) {
        if (e[1] == kDescInterface && n >= 9u && e[3] == 0) f(e[2], e[5], e[6]);
    });
}

extern abi::IoRing g_ring;
extern Host* g_hosts;
extern Device* g_devices; // oldest first

uint32_t now_ms();

// Takes over every host controller that no process owns.
void hosts_init(uint32_t pid);
bool hosts_rescan(uint32_t pid);
// Attaches and removes devices after changes on root ports and hubs.
bool hosts_changed();
void hosts_check();

Device* device_find(uint32_t id);
bool    device_configure(Device* d, uint8_t value);
// Interface an endpoint of the selected configuration belongs to, or -1.
int32_t device_endpoint_iface(const Device* d, uint8_t ep);
bool    device_has_iface(const Device* d, uint8_t iface);

// Resets a device through its port; it keeps its id, address and claims. One that does not come back as it was is
// removed, `d` is gone then.
bool    device_reset(Device* d);

// Called before a device goes away or is reset (main.cc).
void device_pipes_gone(Device* d);
void device_list_changed();

} // namespace usb
