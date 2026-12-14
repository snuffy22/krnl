// NVIDIA GPU register access, PTIMER timeouts and PRAMIN window helpers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/endian.h"
#include <stddef.h>
#include <stdint.h>

namespace fb::nv {

inline constexpr uint64_t kMsec = 1'000'000ull;

class Mmio {
public:
    constexpr Mmio() = default;
    explicit constexpr Mmio(volatile uint32_t* base) : base_(base) {}

    [[nodiscard]] uint32_t rd(uint32_t reg) const { return abi::le32_to_cpu(base_[reg >> 2]); }
    void wr(uint32_t reg, uint32_t v) const { base_[reg >> 2] = abi::cpu_to_le32(v); }
    uint32_t mask(uint32_t reg, uint32_t clr, uint32_t set) const {
        const uint32_t old = rd(reg);
        wr(reg, (old & ~clr) | set);
        return old;
    }

    // PTIMER nanoseconds; the high word is re-read to catch a low-word carry.
    [[nodiscard]] uint64_t ns() const {
        uint32_t hi, lo;
        do {
            hi = rd(0x9410);
            lo = rd(0x9400);
        } while (hi != rd(0x9410));
        return (static_cast<uint64_t>(hi) << 32) | lo;
    }

    template <class Cond>
    [[nodiscard]] bool wait(uint64_t timeout_ns, Cond&& cond) const {
        const uint64_t end = ns() + timeout_ns;
        while (!cond()) {
            if (ns() > end) return cond();
        }
        return true;
    }

    [[nodiscard]] bool wait_eq(uint32_t reg, uint32_t m, uint32_t v, uint64_t timeout_ns = 2000 * kMsec) const {
        return wait(timeout_ns, [&] { return (rd(reg) & m) == v; });
    }

    [[nodiscard]] volatile uint32_t* base() const { return base_; }

private:
    volatile uint32_t* base_ = nullptr;
};

// 1 MiB legacy VRAM window at BAR0+0x700000, base selected in 64 KiB units by 0x1700.
class Pramin {
public:
    constexpr Pramin() = default;
    explicit constexpr Pramin(Mmio m) : m_(m) {}

    void wr32(uint64_t vram, uint32_t v) { m_.wr(slot(vram), v); }
    [[nodiscard]] uint32_t rd32(uint64_t vram) { return m_.rd(slot(vram)); }
    void fill(uint64_t vram, size_t bytes, uint32_t v) {
        for (size_t i = 0; i < bytes; i += 4) wr32(vram + i, v);
    }
    void copy(uint64_t vram, const uint32_t* src, size_t words) {
        for (size_t i = 0; i < words; ++i) wr32(vram + i * 4, src[i]);
    }

private:
    static constexpr uint32_t kWindow = 0x700000, kSize = 0x100000;

    uint32_t slot(uint64_t vram) {
        const uint64_t base = vram & ~static_cast<uint64_t>(kSize - 1);
        if (base != base_) {
            m_.wr(0x1700, static_cast<uint32_t>(base >> 16));
            base_ = base;
        }
        return kWindow + static_cast<uint32_t>(vram - base);
    }

    Mmio m_;
    uint64_t base_ = ~0ull;
};

} // namespace fb::nv
