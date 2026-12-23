// PCIe hot-add routing. Run with c++ -std=c++20 -Iinclude -I. scripts/test-usb-pci.cc kern/pci.cc -o /tmp/test-usb-pci
// SPDX-License-Identifier: GPL-2.0-only
#include "kern/pci.h"
#include <cassert>

namespace {
struct Function {
    uint8_t bus, slot;
    uint32_t config[64];
};

// HP EliteBook 1040 G4 with its USB-C Ethernet adapter present at boot.
Function devices[] = {
    {0, 28, {0x9d108086, 0, 0x06040000, 0, 0, 0, 0x006b0100, 0, 0xee00c000}},
    {1, 0,  {0x15d38086, 0, 0x06040000, 0, 0, 0, 0x006b0201, 0, 0xee00c000}},
    {2, 2,  {0x15d38086, 0, 0x06040000, 0, 0, 0, 0x00373702, 0, 0xd7f0d7f0}},
    {55, 0, {0x15d48086, 0, 0x0c033000}},
    {2, 1,  {0x15d38086, 0, 0x06040000, 0, 0, 0, 0x00360402, 0, 0xd7e0c000}},
};
unsigned writes;
uint32_t read32(uint8_t bus, uint8_t slot, uint8_t fn, uint16_t reg) {
    for (auto& d : devices) if (bus == d.bus && slot == d.slot && !fn) return d.config[reg / 4];
    return 0xffffffff;
}
void write32(uint8_t bus, uint8_t slot, uint8_t fn, uint16_t reg, uint32_t value) {
    assert(!fn && (reg == 0x18 || reg == 0x20));
    for (auto& d : devices) if (bus == d.bus && slot == d.slot) {
        assert(&d == &devices[1] || &d == &devices[2]);
        d.config[reg / 4] = value;
        ++writes;
        return;
    }
    assert(false);
}
}

int main() {
    hal::HalOps hal{};
    hal.pci_read32 = read32;
    hal.pci_write32 = write32;
    kern::pci::UsbRoute path{};
    auto scan = [&] { return kern::pci::usb_route(hal, {0, 28, 0}, path); };
    assert(scan() && path.switched && path.controller.bus == 55 && path.mem.base == 0xd7f00000);
    devices[3].config[0] = 0xffffffff;
    assert(!scan());
    devices[3].config[0] = 0x15d48086;
    devices[2].config[6] = 0x00703702; // outside the reserved buses
    assert(!scan());
    devices[2].config[6] = 0; // sibling already has an allocation
    assert(!scan() && !writes);
    devices[4].config[6] = devices[1].config[6] = 0;
    devices[3].bus = 3;
    assert(scan() && path.controller.bus == 3 && path.mem.base == 0xc0000000);
    assert(scan() && writes == 4);
    // A direct endpoint needs no switch configuration.
    devices[1] = {1, 0, {0x000d1b36, 0, 0x0c033000}};
    assert(scan() && !path.switched && path.controller.bus == 1);
    devices[1].config[2] = 0x0c032000; // EHCI
    assert(!scan() && writes == 4);
}
