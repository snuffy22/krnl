// vrtl: the modes of VBE and their linear memory
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "vbe.h"

#include "libc/string.h"
#include "vga.h"

#include <iterator>

namespace vrtl {

// Up to 11Bh those of the standard, behind them what else cards have
static constexpr VbeMode kModes[] = {
    {0x100, 640, 400, 8},     {0x101, 640, 480, 8},    {0x102, 800, 600, 4},    {0x103, 800, 600, 8},    {0x104, 1024, 768, 4},   {0x105, 1024, 768, 8},   {0x106, 1280, 1024, 4},
    {0x107, 1280, 1024, 8},   {0x108, 80, 60, 0},      {0x109, 132, 25, 0},     {0x10A, 132, 43, 0},     {0x10B, 132, 50, 0},     {0x10C, 132, 60, 0},     {0x10D, 320, 200, 15},
    {0x10E, 320, 200, 16},    {0x10F, 320, 200, 24},   {0x110, 640, 480, 15},   {0x111, 640, 480, 16},   {0x112, 640, 480, 24},   {0x113, 800, 600, 15},   {0x114, 800, 600, 16},
    {0x115, 800, 600, 24},    {0x116, 1024, 768, 15},  {0x117, 1024, 768, 16},  {0x118, 1024, 768, 24},  {0x119, 1280, 1024, 15}, {0x11A, 1280, 1024, 16}, {0x11B, 1280, 1024, 24},
    {0x140, 320, 200, 32},    {0x141, 640, 400, 32},   {0x142, 640, 480, 32},   {0x143, 800, 600, 32},   {0x144, 1024, 768, 32},  {0x145, 1280, 1024, 32}, {0x146, 320, 200, 8},
    {0x147, 320, 240, 8},     {0x148, 400, 300, 8},    {0x149, 512, 384, 8},    {0x14A, 320, 240, 16},   {0x14B, 400, 300, 16},   {0x14C, 512, 384, 16},   {0x14D, 640, 400, 16},
    {0x14E, 320, 240, 32},    {0x14F, 400, 300, 32},   {0x150, 512, 384, 32},    {0x151, 320, 240, 15},
};

const VbeMode* Vbe::modes(uint32_t& count) { return count = std::size(kModes), kModes; }

const VbeMode* Vbe::find(uint32_t number) {
    for (const VbeMode& m : kModes)
        if (m.number == number) return &m;
    return nullptr;
}

bool Vbe::open(Vm& vm) {
    constexpr uint32_t kMost = 8u << 20, kLeast = 1u << 20;
    constexpr uint64_t kTop = 0xF0000000;
    for (uint32_t n = kMost; !_memory.host && n >= kLeast; n /= 2)
        if (vm.create_memory(n, _memory)) {
            const uint64_t top = vm.caps().max_gpa < kTop ? vm.caps().max_gpa : kTop, at = (top - n) & ~uint64_t{kMost - 1u};
            if (top > n && at >= vm.ram_size() && vm.show(at, n, _memory, 0)) _address = at;
        }
    return _memory.host != nullptr;
}

bool Vbe::set_pitch(uint32_t bytes) {
    if (!_mode || bytes < _mode->width * _mode->bytes() || uint64_t{bytes} * _mode->height > this->bytes()) return false;
    _pitch = bytes;
    ++_dirty_gen;
    _dirty_bands = ~0ull, _band_hashes_valid = false;
    if (!set_start(_start)) _start = 0;
    return true;
}

bool Vbe::set_start(uint32_t offset) {
    if (!_mode || uint64_t{offset} + uint64_t{_pitch} * (_mode->height - 1u) + _mode->width * _mode->bytes() > bytes()) return false;
    _start = offset;
    ++_dirty_gen;
    _dirty_bands = ~0ull, _band_hashes_valid = false;
    return true;
}

uint8_t* Vbe::pixel_at(uint32_t x, uint32_t y) const {
    if (!_mode || x >= _mode->width || y >= _mode->height) return nullptr;
    const uint64_t off = uint64_t{_start} + uint64_t{y} * _pitch + uint64_t{x} * _mode->bytes();
    return off <= bytes() ? at(static_cast<uint32_t>(off), _mode->bytes()) : nullptr;
}

uint32_t Vbe::pixel(uint32_t x, uint32_t y) const {
    uint32_t v = 0;
    if (const uint8_t* p = pixel_at(x, y)) memcpy(&v, p, _mode->bytes());
    return v;
}

void Vbe::set_pixel(uint32_t x, uint32_t y, uint32_t v) {
    if (uint8_t* p = pixel_at(x, y)) {
        memcpy(p, &v, _mode->bytes());
        _dirty_bands |= dirty_band_bits(y, y + 1u, _mode->height);
        ++_dirty_gen;
    }
}

namespace {

uint64_t hash_vbe_bytes(uint64_t h, const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    if constexpr (sizeof(uintptr_t) < 8) {
        uint32_t lo = static_cast<uint32_t>(h), hi = static_cast<uint32_t>(h >> 32);
        while (len >= 8) {
            uint32_t w0, w1;
            __builtin_memcpy(&w0, p, 4);
            __builtin_memcpy(&w1, p + 4, 4);
            lo = (lo ^ w0) * 0x9E3779B1u;
            hi = (hi ^ w1) * 0x85EBCA77u;
            p += 8, len -= 8;
        }
        if (len >= 4) {
            uint32_t w0;
            __builtin_memcpy(&w0, p, 4);
            lo = (lo ^ w0) * 0x9E3779B1u;
            p += 4, len -= 4;
        }
        if (len) {
            uint32_t w = 0;
            __builtin_memcpy(&w, p, len);
            hi = (hi ^ w) * 0x85EBCA77u;
        }
        return static_cast<uint64_t>(hi ^ (hi >> 16)) << 32 | (lo ^ (lo >> 16));
    }
    constexpr uint64_t kMul = 0x9E3779B97F4A7C15ull;
    while (len >= 8) {
        uint64_t w;
        __builtin_memcpy(&w, p, 8);
        h = (h ^ w) * kMul;
        h ^= h >> 32;
        p += 8, len -= 8;
    }
    if (len) {
        uint64_t w = 0;
        __builtin_memcpy(&w, p, len);
        h = (h ^ w) * kMul;
        h ^= h >> 32;
    }
    return h;
}

} // namespace

uint64_t Vbe::scan_dirty_bands(uint64_t reg_h) const {
    if (!_mode || !_memory.host || !_mode->height) return 0ull;
    const uint32_t h = _mode->height;
    const uint32_t row_bytes = _mode->width * _mode->bytes();
    const uint32_t band_h = (h + 63u) >> 6;
    const bool reg_diff = (_mode->bits == 8u && reg_h != _last_scan_reg_h);
    const bool init = !_band_hashes_valid || reg_diff;
    uint64_t dirty = init ? ~0ull : _dirty_bands;
    _dirty_bands = 0ull;
    _last_scan_reg_h = reg_h;

    for (uint32_t b = 0; b < 64u; ++b) {
        const uint32_t y0 = b * band_h;
        if (y0 >= h) break;
        const uint32_t y1 = y0 + band_h < h ? y0 + band_h : h;
        uint64_t bh = 0xCBF29CE484222325ull ^ b;
        if (_pitch == row_bytes) {
            bh = hash_vbe_bytes(bh, _memory.host + _start + size_t{y0} * _pitch, size_t{y1 - y0} * row_bytes);
        } else {
            for (uint32_t y = y0; y < y1; ++y)
                bh = hash_vbe_bytes(bh, _memory.host + _start + size_t{y} * _pitch, row_bytes);
        }
        if (init || bh != _band_hashes[b]) {
            _band_hashes[b] = bh;
            dirty |= uint64_t{1} << b;
        }
    }
    _band_hashes_valid = true;
    return dirty;
}

void Vbe::render(const uint32_t (&colors)[256], Picture& p, uint64_t dirty_bands) const {
    if (!_mode || !_memory.host) return;
    const uint32_t w = _mode->width;
    const uint32_t h = _mode->height;
    const uint8_t bits = _mode->bits;
    const abi::Fmt2d want_fmt = (bits == 15) ? abi::Fmt2d::kXrgb1555
                              : (bits == 16) ? abi::Fmt2d::kRgb565
                                             : abi::Fmt2d::kXrgb8888;
    const size_t npix = size_t{w} * h;
    const bool same_buf = (p.width == w && p.height == h && p.format == want_fmt && p.count() == npix);
    if (!same_buf) dirty_bands = ~0ull;

    p.width = w;
    p.height = h;
    p.sx = p.sy = w <= 512 ? 2 : 1;
    p.format = want_fmt;

    const uint32_t band_h = h ? ((h + 63u) >> 6) : 1u;
    if (bits == 15 || bits == 16) {
        if (p.pixels16.size() != npix) p.pixels16.resize(npix);
        uint16_t* const base16 = p.pixels16.data();
        const size_t row_bytes = size_t{w} * 2u;
        if (dirty_bands == ~0ull) {
            if (_pitch == row_bytes) {
                memcpy(base16, _memory.host + _start, size_t{h} * row_bytes);
            } else {
                for (uint32_t y = 0; y < h; ++y)
                    memcpy(base16 + size_t{y} * w, _memory.host + _start + size_t{y} * _pitch, row_bytes);
            }
            return;
        }
        for (uint64_t rem = dirty_bands; rem;) {
            const uint32_t b0 = static_cast<uint32_t>(__builtin_ctzll(rem));
            const uint64_t shifted = rem >> b0;
            const uint32_t run = (shifted == ~0ull) ? (64u - b0) : static_cast<uint32_t>(__builtin_ctzll(~shifted));
            rem &= (b0 + run >= 64u) ? 0ull : ~(((uint64_t{1} << run) - 1u) << b0);
            const uint32_t y0 = b0 * band_h;
            if (y0 >= h) break;
            const uint32_t y1 = (b0 + run) * band_h < h ? (b0 + run) * band_h : h;
            if (_pitch == row_bytes) {
                memcpy(base16 + size_t{y0} * w, _memory.host + _start + size_t{y0} * _pitch, size_t{y1 - y0} * row_bytes);
            } else {
                for (uint32_t y = y0; y < y1; ++y)
                    memcpy(base16 + size_t{y} * w, _memory.host + _start + size_t{y} * _pitch, row_bytes);
            }
        }
        return;
    }

    if (p.pixels.size() != npix) p.pixels.resize(npix);
    auto render_rows = [&](uint32_t y0, uint32_t y1) {
        uint32_t* to = p.pixels.data() + size_t{y0} * w;
        for (uint32_t y = y0; y < y1; ++y, to += w) {
            const uint8_t* from = _memory.host + _start + size_t{y} * _pitch;
            switch (bits) {
            case 8: {
                uint32_t x = 0;
                for (; x + 4u <= w; x += 4u) {
                    to[x] = colors[from[x]];
                    to[x + 1u] = colors[from[x + 1u]];
                    to[x + 2u] = colors[from[x + 2u]];
                    to[x + 3u] = colors[from[x + 3u]];
                }
                for (; x < w; ++x) to[x] = colors[from[x]];
                break;
            }
            case 24: {
                uint32_t x = 0;
                for (; x + 1u < w; ++x, from += 3) {
                    uint32_t v;
                    memcpy(&v, from, 4);
                    to[x] = v & 0xFFFFFFu;
                }
                if (x < w) to[x] = static_cast<uint32_t>(from[2]) << 16 | static_cast<uint32_t>(from[1]) << 8 | from[0];
                break;
            }
            default:
                memcpy(to, from, size_t{w} * 4u);
                for (uint32_t x = 0; x < w; ++x) to[x] &= 0xFFFFFFu;
                break;
            }
        }
    };
    if (dirty_bands == ~0ull) {
        render_rows(0u, h);
        return;
    }
    for (uint64_t rem = dirty_bands; rem;) {
        const uint32_t b0 = static_cast<uint32_t>(__builtin_ctzll(rem));
        const uint64_t shifted = rem >> b0;
        const uint32_t run = (shifted == ~0ull) ? (64u - b0) : static_cast<uint32_t>(__builtin_ctzll(~shifted));
        rem &= (b0 + run >= 64u) ? 0ull : ~(((uint64_t{1} << run) - 1u) << b0);
        const uint32_t y0 = b0 * band_h;
        if (y0 >= h) break;
        const uint32_t y1 = (b0 + run) * band_h < h ? (b0 + run) * band_h : h;
        render_rows(y0, y1);
    }
}

} // namespace vrtl
