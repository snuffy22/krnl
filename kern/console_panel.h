// Backlight of a firmware or driver-owned Gen9 eDP panel.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>

namespace kern_int {

struct ConsolePanel {
    static constexpr uint32_t kEdp = 0x6f400, kControl = 0xc7204;
    static constexpr uint32_t kPanelOn = 1, kBacklight = 4;
    volatile uint32_t* edp = nullptr;
    volatile uint32_t* control = nullptr;
    volatile uint32_t* frame = nullptr;
    uint32_t owner = 0;

    // A mapped BAR alone is insufficient when another task owns the PCI function.
    static bool driver(uint32_t pid, uint32_t pci, uint32_t dma) {
        return pid && dma == pid && (!pci || pci == pid);
    }

    bool ready() const {
        if (!edp || !control) return false;
        const uint32_t link = *edp, v = *control;
        return link != ~0u && (link & (1u << 31)) && v != ~0u &&
               (v & (kPanelOn | kBacklight)) == (kPanelOn | kBacklight);
    }

    // PP_CONTROL only. Keep the panel power, sequencing, unlock and PWM duty intact.
    bool wake() {
        if (!owner) return true;
        const uint32_t v = *control;
        if (v == ~0u || !(v & kPanelOn)) return false;
        *control = v | kBacklight;
        const uint32_t actual = *control;
        if (actual == ~0u || !(actual & kBacklight)) return false;
        owner = 0;
        return true;
    }

    bool blank(uint32_t pid) {
        if (!pid || owner || !ready()) return false;
        owner = pid;
        const uint32_t v = *control;
        *control = v & ~kBacklight;
        if ((*control & (kPanelOn | kBacklight)) == kPanelOn) return true;
        takeover();
        return false;
    }

    // Best-effort restore when a GPU driver takes over or the owner exits: never leave a stale owner.
    void takeover() {
        if (!owner) return;
        (void)wake();
        owner = 0;
    }
};

} // namespace kern_int
