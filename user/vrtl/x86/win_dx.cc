// vrtl: Win32 DirectDraw & DirectSound COM layer (+ ole32/dinput/shell32/version stubs)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "win.h"

#include "libc/stdio.h"
#include "libc/stdlib.h"
#include "libc/string.h"
#include "libc/time.h"

namespace vrtl {

namespace {

constexpr uint32_t kDdOk            = 0u;
constexpr uint32_t kDdErrGeneric    = 0x80004005u;
constexpr uint32_t kDdErrInvalid    = 0x80070057u;
constexpr uint32_t kDdErrNotFound   = 0x887600FFu;
constexpr uint32_t kDdErrOutOfMem   = 0x8007000Eu;

// DDSD_* flags
constexpr uint32_t kDdsdCaps          = 0x00000001u;
constexpr uint32_t kDdsdHeight        = 0x00000002u;
constexpr uint32_t kDdsdWidth         = 0x00000004u;
constexpr uint32_t kDdsdPitch         = 0x00000008u;
constexpr uint32_t kDdsdBackBufCount  = 0x00000020u;
constexpr uint32_t kDdsdPixelFormat   = 0x00001000u;
constexpr uint32_t kDdsdSurfacePtr    = 0x00000800u;

// DDSCAPS_* flags
constexpr uint32_t kDdscapsBackBuffer    = 0x00000004u;
constexpr uint32_t kDdscapsComplex       = 0x00000008u;
constexpr uint32_t kDdscapsFlip          = 0x00000010u;
constexpr uint32_t kDdscapsOffscreen     = 0x00000040u;
constexpr uint32_t kDdscapsPrimary       = 0x00000200u;

// DDBLT_* / DDBLTFAST_* flags
constexpr uint32_t kDdbltColorFill       = 0x00000400u;
constexpr uint32_t kDdbltKeySrc          = 0x00008000u;
constexpr uint32_t kDdbltFastSrcColorKey = 0x00000001u;

// DSBCAPS_* / DSBPLAY_* / DSBSTATUS_*
constexpr uint32_t kDsbcapsPrimary = 0x00000001u;
constexpr uint32_t kDsbPlayLooping = 0x00000001u;
constexpr uint32_t kDsbStatusPlay  = 0x00000001u;
constexpr uint32_t kDsbStatusLoop  = 0x00000004u;

uint64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// Convert millibels (-10000..0) to linear gain (0..256) using a fast piecewise approximation (~6 dB = 0.5x).
uint32_t mb_to_gain256(int32_t mb) {
    if (mb >= 0) return 256u;
    if (mb <= -9600) return 0u;
    const uint32_t att = static_cast<uint32_t>(-mb);
    const uint32_t halvings = att / 600u;
    const uint32_t rem = att % 600u;
    // Linear interp between 256 and 128 across 600 mB
    const uint32_t frac = 256u - (rem * 128u) / 600u;
    return halvings >= 16u ? 0u : (frac >> halvings);
}

void write_pixel_format(Win& w, uint32_t pf_va, uint32_t bpp, const Win::DDrawSurface* s = nullptr) {
    // DDPIXELFORMAT (32 bytes)
    w.wr32(pf_va + 0, 32u); // dwSize
    if (s && s->pf_flags != 0u) {
        w.wr32(pf_va + 4, s->pf_flags);
        w.wr32(pf_va + 8, 0u);
        w.wr32(pf_va + 12, bpp);
        w.wr32(pf_va + 16, s->r_mask);
        w.wr32(pf_va + 20, s->g_mask);
        w.wr32(pf_va + 24, s->b_mask);
        w.wr32(pf_va + 28, s->a_mask);
        return;
    }
    if (bpp == 8u) {
        w.wr32(pf_va + 4, 0x00000020u | 0x00000040u); // DDPF_PALETTEINDEXED8 | DDPF_RGB
        w.wr32(pf_va + 8, 0u);
        w.wr32(pf_va + 12, 8u);
        w.wr32(pf_va + 16, 0u);
        w.wr32(pf_va + 20, 0u);
        w.wr32(pf_va + 24, 0u);
        w.wr32(pf_va + 28, 0u);
    } else if (bpp == 16u) {
        w.wr32(pf_va + 4, 0x00000040u); // DDPF_RGB
        w.wr32(pf_va + 8, 0u);
        w.wr32(pf_va + 12, 16u);
        w.wr32(pf_va + 16, 0xF800u); // RGB565
        w.wr32(pf_va + 20, 0x07E0u);
        w.wr32(pf_va + 24, 0x001Fu);
        w.wr32(pf_va + 28, 0u);
    } else {
        w.wr32(pf_va + 4, 0x00000040u); // DDPF_RGB
        w.wr32(pf_va + 8, 0u);
        w.wr32(pf_va + 12, bpp);
        w.wr32(pf_va + 16, 0x00FF0000u);
        w.wr32(pf_va + 20, 0x0000FF00u);
        w.wr32(pf_va + 24, 0x000000FFu);
        w.wr32(pf_va + 28, bpp == 32u ? 0xFF000000u : 0u);
    }
}

void write_surface_desc(Win& w, uint32_t desc_va, const Win::DDrawSurface& s, bool include_ptr) {
    const uint32_t sz = w.rd32(desc_va);
    const uint32_t out_sz = (sz == 124u) ? 124u : 108u;
    uint8_t* p = w.gptr(desc_va, out_sz);
    if (!p) return;
    memset(p, 0, out_sz);
    w.wr32(desc_va + 0, out_sz);
    uint32_t flags = kDdsdCaps | kDdsdHeight | kDdsdWidth | kDdsdPitch | kDdsdPixelFormat;
    if (include_ptr) flags |= kDdsdSurfacePtr;
    w.wr32(desc_va + 4, flags);
    w.wr32(desc_va + 8, s.height);
    w.wr32(desc_va + 12, s.width);
    w.wr32(desc_va + 16, s.pitch);
    if (s.back_handle) {
        w.wr32(desc_va + 4, flags | kDdsdBackBufCount);
        w.wr32(desc_va + 20, 1u);
    }
    w.wr32(desc_va + 36, include_ptr ? s.pixel_va : 0u); // lpSurface
    write_pixel_format(w, desc_va + 72, s.bpp, &s);
    w.wr32(desc_va + 104, s.caps);
}

void blit_row_ckey8(uint8_t* drow, const uint8_t* srow, int32_t w, uint8_t ck8) {
    if (drow == srow || w <= 0) return;
    if (drow > srow && drow < srow + w) {
        for (int32_t x = w; x-- > 0;) {
            if (srow[x] != ck8) drow[x] = srow[x];
        }
        return;
    }
    int32_t x = 0;
    if constexpr (sizeof(uintptr_t) >= 8) {
        const uint64_t ck_rep = uint64_t{ck8} * 0x0101010101010101ull;
        for (; x + 8 <= w; x += 8) {
            uint64_t v = 0;
            memcpy(&v, srow + x, 8u);
            if (v == ck_rep) continue;
            const uint64_t diff = v ^ ck_rep;
            if (((diff - 0x0101010101010101ull) & ~diff & 0x8080808080808080ull) == 0ull) {
                memcpy(drow + x, &v, 8u);
            } else {
                for (int32_t k = 0; k < 8; ++k) {
                    const uint8_t px = srow[x + k];
                    if (px != ck8) drow[x + k] = px;
                }
            }
        }
    } else {
        const uint32_t ck_rep = uint32_t{ck8} * 0x01010101u;
        for (; x + 4 <= w; x += 4) {
            uint32_t v = 0;
            memcpy(&v, srow + x, 4u);
            if (v == ck_rep) continue;
            const uint32_t diff = v ^ ck_rep;
            if (((diff - 0x01010101u) & ~diff & 0x80808080u) == 0u) {
                memcpy(drow + x, &v, 4u);
            } else {
                for (int32_t k = 0; k < 4; ++k) {
                    const uint8_t px = srow[x + k];
                    if (px != ck8) drow[x + k] = px;
                }
            }
        }
    }
    for (; x < w; ++x) {
        if (srow[x] != ck8) drow[x] = srow[x];
    }
}

uint32_t alloc_com_object(Win& w, uint32_t vtable_va, uint32_t handle) {
    const uint32_t va = w.heap_alloc(8u, true);
    if (!va) return 0u;
    w.wr32(va + 0u, vtable_va);
    w.wr32(va + 4u, handle);
    return va;
}

} // namespace

uint32_t Win::dx_alloc_com(uint32_t vtable_va, uint32_t handle) {
    return alloc_com_object(*this, vtable_va, handle);
}

uint32_t Win::com_object_handle(uint32_t this_va) const {
    return this_va ? rd32(this_va + 4u) : 0u;
}

void Win::present_ddraw_primary() {
    if (!_allow_window || !_dd_primary) return;
    HandleObj* h = get_handle(_dd_primary, HandleKind::kDSurface);
    if (!h || !h->dds || !h->dds->pixel_va) return;
    DDrawSurface& s = *h->dds;
    if (s.width == 0 || s.width > 4096u || s.height == 0 || s.height > 4096u) return;
    if (s.bpp != 8u && s.bpp != 16u && s.bpp != 24u && s.bpp != 32u) return;
    const uint64_t total = static_cast<uint64_t>(s.pitch) * s.height;
    if (total == 0 || total > _arena_size || total > 0xFFFFF000ull) return;
    const uint8_t* src = gptr(s.pixel_va, static_cast<uint32_t>(total));
    if (!src) return;

    const uint64_t now = monotonic_ns();
    if (_last_present_ns && now - _last_present_ns < 8'000'000ull) {
        _dd_present_dirty = true;
        return; // cap at ~120 Hz; s.dirty_bands accumulates across skipped frames
    }
    _last_present_ns = now;
    _dd_present_dirty = false;

    if (!_gl_active && !_window) {
        if (!Window::possible(_vm.ring())) return;
        _window = std::make_unique<Window>(_vm.ring(), "vrtl Win32");
    }

    const uint32_t w = s.width, hh = s.height;
    const size_t npix = static_cast<size_t>(w) * hh;
    uint64_t bands = s.dirty_bands;
    s.dirty_bands = 0ull;

    // Select native 16-bit DRM format (RGB565 or XRGB1555) when presenting via Window (2x less SHM traffic, zero CPU LUT)
    abi::Fmt2d want_fmt = abi::Fmt2d::kXrgb8888;
    if (!_gl_active && s.bpp == 16u) {
        const bool is1555 = (s.r_mask == 0x7C00u && s.g_mask == 0x03E0u && s.b_mask == 0x001Fu);
        const bool is565 = (s.r_mask == 0u || s.r_mask == 0xF800u) &&
                           (s.g_mask == 0u || s.g_mask == 0x07E0u) &&
                           (s.b_mask == 0u || s.b_mask == 0x001Fu);
        if (is1555) want_fmt = abi::Fmt2d::kXrgb1555;
        else if (is565) want_fmt = abi::Fmt2d::kRgb565;
    }

    const bool win_ready = !_gl_active && _window && _window->shown();
    const bool same_pic = _dd_pic_valid && _pic.width == w && _pic.height == hh &&
                          _pic.format == want_fmt && _pic.count() == npix;
    if (bands == 0ull && win_ready && same_pic) return;
    const bool partial = !_gl_active && win_ready && same_pic && bands != ~0ull && bands != 0ull &&
                         __builtin_popcountll(bands) < 48;
    if (!partial) bands = ~0ull;

    _pic.width = w;
    _pic.height = hh;
    _pic.sx = _pic.sy = 1u;
    _pic.format = want_fmt;

    const uint32_t band_h = hh ? ((hh + 63u) >> 6) : 1u;
    auto for_dirty_ranges = [&](auto&& fn) {
        if (bands == ~0ull) {
            fn(0u, hh);
            return;
        }
        for (uint64_t rem = bands; rem;) {
            const uint32_t b0 = static_cast<uint32_t>(__builtin_ctzll(rem));
            const uint64_t shifted = rem >> b0;
            const uint32_t run = (shifted == ~0ull) ? (64u - b0) : static_cast<uint32_t>(__builtin_ctzll(~shifted));
            rem &= (b0 + run >= 64u) ? 0ull : ~(((uint64_t{1} << run) - 1u) << b0);
            const uint32_t y0 = b0 * band_h;
            if (y0 >= hh) break;
            const uint32_t y1 = (b0 + run) * band_h < hh ? (b0 + run) * band_h : hh;
            fn(y0, y1);
        }
    };

    if (want_fmt == abi::Fmt2d::kRgb565 || want_fmt == abi::Fmt2d::kXrgb1555) {
        if (_pic.pixels16.size() != npix) _pic.pixels16.resize(npix);
        const size_t row_bytes = static_cast<size_t>(w) * 2u;
        uint16_t* const base16 = _pic.pixels16.data();
        for_dirty_ranges([&](uint32_t y0, uint32_t y1) {
            if (s.pitch == row_bytes) {
                memcpy(base16 + static_cast<size_t>(y0) * w, src + static_cast<size_t>(y0) * s.pitch,
                       static_cast<size_t>(y1 - y0) * row_bytes);
            } else {
                for (uint32_t y = y0; y < y1; ++y) {
                    memcpy(base16 + static_cast<size_t>(y) * w, src + static_cast<size_t>(y) * s.pitch, row_bytes);
                }
            }
        });
        if (_window) {
            if (partial) {
                _dd_pic_valid = true;
                _window->show(_pic, false, 0u, ~0u, bands);
            } else {
                _dd_pic_valid = false;
                _window->show(_pic, true);
            }
        }
        return;
    }

    if (_pic.pixels.size() != npix) _pic.pixels.resize(npix);
    const DDrawPalette* pal = nullptr;
    const uint32_t pal_h = s.palette_handle ? s.palette_handle : _dd_palette;
    if (pal_h) {
        if (HandleObj* ph = get_handle(pal_h, HandleKind::kDPalette); ph && ph->ddp) pal = ph->ddp.get();
    }

    if (s.bpp == 8u) {
        uint32_t pal32[256];
        if (pal) {
            const uint32_t* entries = pal->entries;
            for (uint32_t i = 0; i < 256u; ++i) pal32[i] = 0xFF000000u | entries[i];
        } else {
            for (uint32_t i = 0; i < 256u; ++i) pal32[i] = 0xFF000000u | (i << 16) | (i << 8) | i;
        }
        for_dirty_ranges([&](uint32_t y0, uint32_t y1) {
            for (uint32_t y = y0; y < y1; ++y) {
                const uint8_t* row = src + static_cast<size_t>(y) * s.pitch;
                uint32_t* dst = _pic.pixels.data() + static_cast<size_t>(y) * w;
                uint32_t x = 0;
                for (; x + 4u <= w; x += 4u) {
                    dst[x + 0u] = pal32[row[x + 0u]];
                    dst[x + 1u] = pal32[row[x + 1u]];
                    dst[x + 2u] = pal32[row[x + 2u]];
                    dst[x + 3u] = pal32[row[x + 3u]];
                }
                for (; x < w; ++x) dst[x] = pal32[row[x]];
            }
        });
    } else if (s.bpp == 16u) {
        const bool is_555 = (s.r_mask == 0x7C00u);
        const uint32_t* lut = nullptr;
        if (is_555) {
            if (_dd_lut555.empty()) {
                _dd_lut555.resize(65536u);
                for (uint32_t p = 0; p < 65536u; ++p) {
                    const uint32_t r5 = (p >> 10) & 0x1Fu;
                    const uint32_t g5 = (p >> 5) & 0x1Fu;
                    const uint32_t b5 = p & 0x1Fu;
                    const uint32_t r = (r5 << 3) | (r5 >> 2);
                    const uint32_t g = (g5 << 3) | (g5 >> 2);
                    const uint32_t b = (b5 << 3) | (b5 >> 2);
                    _dd_lut555[p] = 0xFF000000u | (r << 16) | (g << 8) | b;
                }
            }
            lut = _dd_lut555.data();
        } else {
            if (_dd_lut565.empty()) {
                _dd_lut565.resize(65536u);
                for (uint32_t p = 0; p < 65536u; ++p) {
                    const uint32_t r5 = (p >> 11) & 0x1Fu;
                    const uint32_t g6 = (p >> 5) & 0x3Fu;
                    const uint32_t b5 = p & 0x1Fu;
                    const uint32_t r = (r5 << 3) | (r5 >> 2);
                    const uint32_t g = (g6 << 2) | (g6 >> 4);
                    const uint32_t b = (b5 << 3) | (b5 >> 2);
                    _dd_lut565[p] = 0xFF000000u | (r << 16) | (g << 8) | b;
                }
            }
            lut = _dd_lut565.data();
        }
        for_dirty_ranges([&](uint32_t y0, uint32_t y1) {
            for (uint32_t y = y0; y < y1; ++y) {
                const uint8_t* row = src + static_cast<size_t>(y) * s.pitch;
                uint32_t* dst = _pic.pixels.data() + static_cast<size_t>(y) * w;
                uint32_t x = 0;
                for (; x + 4u <= w; x += 4u) {
                    uint64_t q = 0;
                    memcpy(&q, row + static_cast<size_t>(x) * 2u, 8u);
                    dst[x + 0u] = lut[q & 0xFFFFu];
                    dst[x + 1u] = lut[(q >> 16) & 0xFFFFu];
                    dst[x + 2u] = lut[(q >> 32) & 0xFFFFu];
                    dst[x + 3u] = lut[q >> 48];
                }
                for (; x < w; ++x) {
                    uint16_t p = 0;
                    memcpy(&p, row + static_cast<size_t>(x) * 2u, 2u);
                    dst[x] = lut[p];
                }
            }
        });
    } else if (s.bpp == 24u) {
        for_dirty_ranges([&](uint32_t y0, uint32_t y1) {
            for (uint32_t y = y0; y < y1; ++y) {
                const uint8_t* row = src + static_cast<size_t>(y) * s.pitch;
                uint32_t* dst = _pic.pixels.data() + static_cast<size_t>(y) * w;
                for (uint32_t x = 0; x < w; ++x) {
                    const uint32_t b = row[static_cast<size_t>(x) * 3u + 0u];
                    const uint32_t g = row[static_cast<size_t>(x) * 3u + 1u];
                    const uint32_t r = row[static_cast<size_t>(x) * 3u + 2u];
                    dst[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
                }
            }
        });
    } else {
        for_dirty_ranges([&](uint32_t y0, uint32_t y1) {
            for (uint32_t y = y0; y < y1; ++y) {
                const uint8_t* row = src + static_cast<size_t>(y) * s.pitch;
                uint32_t* dst = _pic.pixels.data() + static_cast<size_t>(y) * w;
                uint32_t x = 0;
                for (; x + 4u <= w; x += 4u) {
                    uint32_t p0, p1, p2, p3;
                    memcpy(&p0, row + static_cast<size_t>(x + 0u) * 4u, 4u);
                    memcpy(&p1, row + static_cast<size_t>(x + 1u) * 4u, 4u);
                    memcpy(&p2, row + static_cast<size_t>(x + 2u) * 4u, 4u);
                    memcpy(&p3, row + static_cast<size_t>(x + 3u) * 4u, 4u);
                    dst[x + 0u] = 0xFF000000u | p0;
                    dst[x + 1u] = 0xFF000000u | p1;
                    dst[x + 2u] = 0xFF000000u | p2;
                    dst[x + 3u] = 0xFF000000u | p3;
                }
                for (; x < w; ++x) {
                    uint32_t p = 0;
                    memcpy(&p, row + static_cast<size_t>(x) * 4u, 4u);
                    dst[x] = 0xFF000000u | p;
                }
            }
        });
    }
    if (_gl_active) {
        _dd_pic_valid = true;
        present_ddraw_via_gl(_pic.pixels.data(), w, hh);
    } else if (_window) {
        if (partial) {
            _dd_pic_valid = true;
            _window->show(_pic, false, 0u, ~0u, bands);
        } else {
            _dd_pic_valid = false;
            _window->show(_pic, true);
        }
    }
}

void Win::set_dsb_playing(DSoundBuffer& b, bool playing) {
    if (b.playing == playing) return;
    b.playing = playing;
    if ((!b.primary || b.primary_written) && b.size > 0) {
        if (playing) {
            ++_dsb_playing_count;
        } else if (_dsb_playing_count > 0) {
            --_dsb_playing_count;
        }
    }
}

void Win::start_dsound_worker() {
    if (_dsound_started) return;
    _dsound_quit = false;
    _dsound_started = _dsound_thread.start<Win, &Win::dsound_audio_loop>(*this);
}

void Win::stop_dsound_worker() {
    bool join = false;
    {
        Guard guard(_dsound_mutex);
        if (_dsound_started) {
            _dsound_quit = true;
            join = true;
        }
    }
    if (join) {
        _dsound_wake.signal();
        _dsound_thread.join();
    }
    {
        Guard guard(_dsound_mutex);
        _dsound_started = false;
        _dsound_quit = false;
        _sound_started = false;
        _last_audio_ns = 0u;
        _dsound_rest = 0u;
    }
    _sound.reset();
}

uint32_t Win::mm_wave_open(Machine&, abi::x86::VmRegs& r) {
    const uint32_t dst = arg(r, 0), fmt = arg(r, 2), flags = arg(r, 5);
    if (!gptr(fmt, 16) || rd16(fmt) != 1) return 32;
    const uint32_t channels = rd16(fmt + 2), rate = rd32(fmt + 4), bits = rd16(fmt + 14);
    if ((channels != 1 && channels != 2) || (bits != 8 && bits != 16) || rate < 4000 || rate > 96000) return 32;
    if (flags & 1) return 0;
    if (flags & 0x70000u || !dst || !gptr(dst, 4)) return 11;
    Guard guard(_dsound_mutex);
    if (_wave_rate) return 4;
    _wave_rate = rate;
    _wave_channels = channels;
    _wave_bytes = bits / 8;
    wr32(dst, 1);
    return 0;
}

uint32_t Win::mm_wave_prepare(Machine&, abi::x86::VmRegs& r) {
    const uint32_t h = arg(r, 1);
    if (!h || !gptr(h, 32)) return 11;
    Guard guard(_dsound_mutex);
    if (arg(r, 0) != 1u || !_wave_rate) return 5;
    wr32(h + 16, rd32(h + 16) | 2);
    return 0;
}

uint32_t Win::mm_wave_unprepare(Machine&, abi::x86::VmRegs& r) {
    const uint32_t h = arg(r, 1);
    if (!h || !gptr(h, 32)) return 11;
    Guard guard(_dsound_mutex);
    if (arg(r, 0) != 1u || !_wave_rate) return 5;
    if (rd32(h + 16) & 16) return 33;
    wr32(h + 16, rd32(h + 16) & ~2u);
    return 0;
}

uint32_t Win::mm_wave_write(Machine&, abi::x86::VmRegs& r) {
    const uint32_t h = arg(r, 1);
    if (!h || !gptr(h, 32)) return 11;
    {
        Guard guard(_dsound_mutex);
        if (arg(r, 0) != 1u || !_wave_rate) return 5;
        const uint32_t flags = rd32(h + 16);
        if (!(flags & 2)) return 34;
        if (flags & 16) return 33;
        if (_wave_queue.size() >= 256u) return 7; // MMSYSERR_NOMEM
        const uint32_t addr = rd32(h), len = rd32(h + 4);
        if (!gptr(addr, len) || len < _wave_bytes * _wave_channels) return 11;
        _wave_queue.push_back({h, addr, len / (_wave_bytes * _wave_channels)});
        wr32(h + 16, (flags & ~1u) | 16);
    }
    mix_dsound_audio();
    _dsound_wake.signal();
    return 0;
}

void Win::wave_done() {
    const uint32_t h = _wave_queue.front().header;
    _wave_queue.erase(_wave_queue.begin());
    wr32(h + 16, (rd32(h + 16) & ~16u) | 1);
}

uint32_t Win::mm_wave_reset(Machine&, abi::x86::VmRegs& r) {
    Guard guard(_dsound_mutex);
    if (arg(r, 0) != 1u || !_wave_rate) return 5;
    while (!_wave_queue.empty()) wave_done();
    _wave_pos = 0;
    _wave_paused = false;
    return 0;
}

uint32_t Win::mm_wave_close(Machine&, abi::x86::VmRegs& r) {
    Guard guard(_dsound_mutex);
    if (arg(r, 0) != 1u || !_wave_rate) return 5;
    if (!_wave_queue.empty()) return 33;
    _wave_rate = _wave_pos = 0;
    _wave_paused = false;
    return 0;
}

uint32_t Win::mm_wave_pause(Machine&, abi::x86::VmRegs& r) {
    Guard guard(_dsound_mutex);
    if (arg(r, 0) != 1u || !_wave_rate) return 5;
    _wave_paused = true;
    return 0;
}

uint32_t Win::mm_wave_restart(Machine&, abi::x86::VmRegs& r) {
    {
        Guard guard(_dsound_mutex);
        if (arg(r, 0) != 1u || !_wave_rate) return 5;
        _wave_paused = false;
    }
    mix_dsound_audio();
    _dsound_wake.signal();
    return 0;
}

void Win::mix_wave(int32_t* dst, uint32_t frames) {
    if (_wave_paused) return;
    for (uint32_t i = 0; i < frames && !_wave_queue.empty(); ++i) {
        const auto& w = _wave_queue.front();
        const uint32_t addr = w.addr + static_cast<uint32_t>(_wave_pos / 44100) * _wave_channels * _wave_bytes;
        auto sample = [&](uint32_t a) -> int32_t {
            return _wave_bytes == 1 ? (static_cast<int32_t>(rd8(a)) - 128) * 256 : static_cast<int16_t>(rd16(a));
        };
        if (dst) {
            dst[2*i] += sample(addr);
            dst[2*i+1] += sample(addr + (_wave_channels - 1) * _wave_bytes);
        }
        _wave_pos += _wave_rate;
        while (!_wave_queue.empty() && _wave_pos / 44100 >= _wave_queue.front().frames) {
            _wave_pos -= uint64_t{44100} * _wave_queue.front().frames;
            wave_done();
        }
    }
    if (_wave_queue.empty()) _wave_pos = 0;
}

void Win::advance_dsound_locked(uint64_t now, int16_t* out_pcm, uint32_t& out_frames, bool& need_start) {
    out_frames = 0u;
    need_start = false;
    if (!mixer_active()) {
        _last_audio_ns = 0u;
        _dsound_rest = 0u;
        return;
    }
    if (_last_audio_ns == 0u) {
        _last_audio_ns = now;
        if (_allow_sound && SoundOut::available() && !_sound_started) {
            _sound_started = true;
            need_start = true;
        }
        return;
    }
    const uint64_t dt_ns = now > _last_audio_ns ? (now - _last_audio_ns) : 0ull;
    if (dt_ns < 4'000'000ull) return;
    _last_audio_ns = now;
    const uint64_t clamped_ns = dt_ns > 80'000'000ull ? 80'000'000ull : dt_ns;

    if (!_allow_sound || !SoundOut::available()) {
        mix_wave(nullptr, static_cast<uint32_t>(clamped_ns * 44100 / 1000000000));
        // Headless/silent mode: still advance DirectSound play cursors in real time for audio-synced video (Smacker)
        for (DSoundBuffer* bp : _dsb_list) {
            if (!bp) continue;
            DSoundBuffer& b = *bp;
            if (!b.playing || (b.primary && !b.primary_written) || b.size == 0) continue;
            const uint32_t ch = b.channels >= 2u ? 2u : 1u;
            const uint32_t bps = b.bits == 8u ? 1u : 2u;
            const uint32_t frame_bytes = ch * bps;
            const uint32_t rate = b.rate ? b.rate : 22050u;
            const uint64_t adv_frames = (clamped_ns * rate) / 1'000'000'000ull;
            const uint64_t adv_bytes = adv_frames * frame_bytes;
            if (b.looping) {
                b.play_pos = static_cast<uint32_t>((b.play_pos + adv_bytes) % b.size);
            } else if (b.play_pos + adv_bytes >= b.size) {
                set_dsb_playing(b, false);
                b.play_pos = b.play_frac = 0;
            } else {
                b.play_pos += static_cast<uint32_t>(adv_bytes);
            }
        }
        return;
    }

    constexpr uint32_t kOutRate = 44100u;
    if (!_sound_started) {
        _sound_started = true;
        need_start = true;
    }
    _dsound_rest += clamped_ns * kOutRate;
    const uint32_t frames = static_cast<uint32_t>(_dsound_rest / 1'000'000'000ull);
    _dsound_rest %= 1'000'000'000ull;
    if (!frames) return;
    const uint32_t n = frames > 4096u ? 4096u : frames;

    int32_t accum[4096 * 2];
    memset(accum, 0, static_cast<size_t>(n) * 2u * sizeof(int32_t));
    mix_wave(accum, n);

    for (DSoundBuffer* bp : _dsb_list) {
        if (!bp) continue;
        DSoundBuffer& b = *bp;
        if (!b.playing || (b.primary && !b.primary_written) || !b.data_va || b.size == 0) continue;
        const uint8_t* pcm = gptr(b.data_va, b.size);
        if (!pcm) continue;

        const uint32_t ch = b.channels >= 2u ? 2u : 1u;
        const uint32_t bps = b.bits == 8u ? 1u : 2u;
        const uint32_t frame_bytes = ch * bps;
        const uint32_t total_frames = b.size / frame_bytes;
        if (!total_frames) continue;

        const uint32_t vol = mb_to_gain256(b.volume_mb);
        const uint32_t gain_l = b.pan_mb > 0 ? (vol * mb_to_gain256(-b.pan_mb)) >> 8 : vol;
        const uint32_t gain_r = b.pan_mb < 0 ? (vol * mb_to_gain256(b.pan_mb)) >> 8 : vol;

        // 16.16 fixed-point resampling from b.rate -> kOutRate
        const uint32_t step_fp = static_cast<uint32_t>((static_cast<uint64_t>(b.rate ? b.rate : 22050u) << 16) / kOutRate);
        uint64_t pos_fp = (static_cast<uint64_t>(b.play_pos / frame_bytes) << 16) | b.play_frac;

        for (uint32_t f = 0; f < n; ++f) {
            uint32_t src_frame = static_cast<uint32_t>(pos_fp >> 16);
            if (src_frame >= total_frames) {
                if (b.looping) {
                    src_frame %= total_frames;
                    pos_fp = (static_cast<uint64_t>(src_frame) << 16) | (pos_fp & 0xFFFFu);
                } else {
                    set_dsb_playing(b, false);
                    b.play_pos = b.play_frac = 0;
                    break;
                }
            }
            const uint8_t* sp = pcm + src_frame * frame_bytes;
            int32_t sl = 0, sr = 0;
            if (bps == 1u) {
                sl = (static_cast<int32_t>(sp[0]) - 128) << 8;
                sr = ch == 2u ? ((static_cast<int32_t>(sp[1]) - 128) << 8) : sl;
            } else {
                int16_t v0 = 0, v1 = 0;
                memcpy(&v0, sp, 2u);
                if (ch == 2u) memcpy(&v1, sp + 2u, 2u);
                else v1 = v0;
                sl = v0;
                sr = v1;
            }
            accum[f * 2u + 0u] += (sl * static_cast<int32_t>(gain_l)) >> 8;
            accum[f * 2u + 1u] += (sr * static_cast<int32_t>(gain_r)) >> 8;
            pos_fp += step_fp;
        }
        if (b.playing) {
            const uint32_t ef = static_cast<uint32_t>(pos_fp >> 16);
            if (!b.looping && ef >= total_frames) {
                set_dsb_playing(b, false);
                b.play_pos = b.play_frac = 0;
            } else {
                b.play_pos = (ef % total_frames) * frame_bytes;
                b.play_frac = static_cast<uint16_t>(pos_fp);
            }
        }
    }

    for (uint32_t i = 0; i < n * 2u; ++i) {
        int32_t v = accum[i];
        if (v > 32767) v = 32767;
        else if (v < -32768) v = -32768;
        out_pcm[i] = static_cast<int16_t>(v);
    }
    out_frames = n;
}

void Win::dsound_audio_loop() {
    constexpr uint32_t kOutRate = 44100u;
    constexpr uint64_t kCadenceNs = 8'000'000ull; // ~8 ms real-time mixing cadence
    int16_t pcm[4096 * 2];
    for (;;) {
        const uint32_t seen = _dsound_wake.count();
        uint32_t frames = 0u;
        bool need_start = false;
        bool active = false;
        {
            Guard guard(_dsound_mutex);
            if (_dsound_quit) break;
            active = mixer_active();
            if (active) advance_dsound_locked(monotonic_ns(), pcm, frames, need_start);
            else _last_audio_ns = 0u;
        }
        // Perform snd-srv IPC strictly OUTSIDE _dsound_mutex so the vCPU thread never blocks!
        if (need_start || frames > 0u) {
            if (!_sound && _allow_sound && SoundOut::available()) {
                _sound = std::make_unique<SoundOut>(_audio_ring);
            }
            if (_sound) {
                if (need_start) _sound->start(kOutRate);
                if (frames > 0u) _sound->play(pcm, frames);
            }
        }
        _dsound_wake.wait(seen, active ? kCadenceNs : kNever);
    }
}

void Win::mix_dsound_audio() {
    // Decoupled onto dsound_audio_loop(): PeekMessage / Flip / SwapBuffers never block on mixing or snd-srv IPC!
    if (_dsound_started) return;
    Guard guard(_dsound_mutex);
    if (!mixer_active()) return;
    start_dsound_worker();
    if (_dsound_started) {
        _dsound_wake.signal(1);
        return;
    }
    // Fallback if thread creation failed
    int16_t pcm[4096 * 2];
    uint32_t frames = 0u;
    bool need_start = false;
    advance_dsound_locked(monotonic_ns(), pcm, frames, need_start);
    if (need_start || frames > 0u) {
        if (!_sound && _allow_sound && SoundOut::available()) _sound = std::make_unique<SoundOut>(_audio_ring);
        if (_sound) {
            if (need_start) _sound->start(44100u);
            if (frames > 0u) _sound->play(pcm, frames);
        }
    }
}

// The stereo backend keeps source and listener state for callers querying their settings.
// DS3D_DEFERRED updates become visible together at CommitDeferredSettings.
template<unsigned Offset, unsigned Count, bool Set>
uint32_t Win::dx_spatial(Machine&, abi::x86::VmRegs& regs) {
    auto* o = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDSBuffer);
    if (!o || !o->dsb || !o->dsb->spatial_va) return kDdErrInvalid;
    auto& b = *o->dsb;
    if constexpr (!Count) {
        Guard guard(_dsound_mutex);
        for (DSoundBuffer* buf : _dsb_list) {
            if (!buf || !buf->deferred) continue;
            for (unsigned i = 0; i < 16; ++i)
                if (buf->deferred & (1u << i)) buf->spatial[i] = buf->pending[i];
            buf->deferred = 0;
        }
        return kDdOk;
    }
    const uint32_t p = arg(regs, 1);
    if constexpr (Count == 16) {
        if (!p || !gptr(p, 64) || rd32(p) != 64) return kDdErrInvalid;
    }
    if constexpr (Set) {
        const uint32_t apply = arg(regs, Count == 16 ? 2 : Count + 1);
        if (apply > 1) return kDdErrInvalid;
        for (unsigned i = 0; i < Count; ++i) {
            const uint32_t v = Count == 16 ? rd32(p + 4 * i) : arg(regs, i + 1);
            if (apply) {
                b.pending[Offset + i] = v;
                b.deferred |= 1u << (Offset + i);
            } else {
                b.spatial[Offset + i] = v;
                b.deferred &= ~(1u << (Offset + i));
            }
        }
    } else {
        // GetOrientation and GetConeAngles each use two output pointers.
        constexpr unsigned words = Count == 6 ? 3 : Count == 2 ? 1 : Count;
        if (!p || !gptr(p, words * 4)) return kDdErrInvalid;
        if constexpr (Count == 6 || Count == 2) {
            const uint32_t up = arg(regs, 2);
            if (!up || !gptr(up, words * 4)) return kDdErrInvalid;
            memcpy(gptr(up, words * 4), b.spatial + Offset + words, words * 4);
        }
        memcpy(gptr(p, words * 4), b.spatial + Offset, words * 4);
    }
    return kDdOk;
}

void Win::register_dx() {
    auto m = [&](const char* label, uint8_t argc, ApiFn fn) {
        return register_com_method(label, argc, fn);
    };

    // Shared IDirectDraw methods
    const uint32_t dd_qi      = m("IDirectDraw::QueryInterface",        3, &Win::dx_dd_query_interface);
    const uint32_t dd_addref  = m("IDirectDraw::AddRef",                1, &Win::dx_dd_addref);
    const uint32_t dd_rel     = m("IDirectDraw::Release",               1, &Win::dx_dd_release);
    const uint32_t dd_compact = m("IDirectDraw::Compact",               1, &Win::k32_ret_zero);
    const uint32_t dd_clipper = m("IDirectDraw::CreateClipper",         4, &Win::dx_dd_create_clipper);
    const uint32_t dd_palette = m("IDirectDraw::CreatePalette",         5, &Win::dx_dd_create_palette);
    const uint32_t dd_surface = m("IDirectDraw::CreateSurface",         4, &Win::dx_dd_create_surface);
    const uint32_t dd_dupsurf = m("IDirectDraw::DuplicateSurface",      3, &Win::k32_ret_efail);
    const uint32_t dd_enummode= m("IDirectDraw::EnumDisplayModes",      5, &Win::dx_dd_enum_display_modes);
    const uint32_t dd_enumsurf= m("IDirectDraw::EnumSurfaces",          5, &Win::k32_ret_zero);
    const uint32_t dd_flipgdi = m("IDirectDraw::FlipToGDISurface",      1, &Win::k32_ret_zero);
    const uint32_t dd_getcaps = m("IDirectDraw::GetCaps",               3, &Win::dx_dd_get_caps);
    const uint32_t dd_getmode = m("IDirectDraw::GetDisplayMode",        2, &Win::dx_dd_get_display_mode);
    const uint32_t dd_fourcc  = m("IDirectDraw::GetFourCCCodes",        3, &Win::k32_ret_zero);
    const uint32_t dd_getgdi  = m("IDirectDraw::GetGDISurface",         2, &Win::k32_ret_efail);
    const uint32_t dd_monfreq = m("IDirectDraw::GetMonitorFrequency",   2, &Win::k32_ret_zero);
    const uint32_t dd_scanln  = m("IDirectDraw::GetScanLine",           2, &Win::k32_ret_zero);
    const uint32_t dd_vblank  = m("IDirectDraw::GetVerticalBlankStatus",2, &Win::k32_ret_zero);
    const uint32_t dd_init    = m("IDirectDraw::Initialize",            2, &Win::k32_ret_zero);
    const uint32_t dd_restmode= m("IDirectDraw::RestoreDisplayMode",    1, &Win::dx_dd_restore_display_mode);
    const uint32_t dd_setcoop = m("IDirectDraw::SetCooperativeLevel",   3, &Win::dx_dd_set_coop_level);
    const uint32_t dd_setmode1= m("IDirectDraw::SetDisplayMode",        4, &Win::dx_dd_set_display_mode);
    const uint32_t dd_setmode2= m("IDirectDraw2::SetDisplayMode",       6, &Win::dx_dd_set_display_mode);
    const uint32_t dd_waitvb  = m("IDirectDraw::WaitForVerticalBlank",  3, &Win::dx_dd_wait_vblank);

    // IDirectDraw vtable (23 slots; SetDisplayMode pops 4 args = RET 16)
    _vt_ddraw = alloc_com_vtable({
        dd_qi, dd_addref, dd_rel, dd_compact, dd_clipper, dd_palette, dd_surface, dd_dupsurf,
        dd_enummode, dd_enumsurf, dd_flipgdi, dd_getcaps, dd_getmode, dd_fourcc, dd_getgdi,
        dd_monfreq, dd_scanln, dd_vblank, dd_init, dd_restmode, dd_setcoop, dd_setmode1, dd_waitvb,
    });

    // IDirectDraw2 / IDirectDraw4 vtable (28 slots; SetDisplayMode pops 6 args = RET 24)
    const uint32_t dd2_vidmem   = m("IDirectDraw2::GetAvailableVidMem",   4, &Win::dx_dd2_get_avail_vid_mem);
    const uint32_t dd4_surfdc   = m("IDirectDraw4::GetSurfaceFromDC",     3, &Win::k32_ret_efail);
    const uint32_t dd4_restall  = m("IDirectDraw4::RestoreAllSurfaces",   1, &Win::k32_ret_zero);
    const uint32_t dd4_testcoop = m("IDirectDraw4::TestCooperativeLevel", 1, &Win::k32_ret_zero);
    const uint32_t dd4_devid    = m("IDirectDraw4::GetDeviceIdentifier",  3, &Win::dx_dd_get_device_identifier);
    _vt_ddraw2 = alloc_com_vtable({
        dd_qi, dd_addref, dd_rel, dd_compact, dd_clipper, dd_palette, dd_surface, dd_dupsurf,
        dd_enummode, dd_enumsurf, dd_flipgdi, dd_getcaps, dd_getmode, dd_fourcc, dd_getgdi,
        dd_monfreq, dd_scanln, dd_vblank, dd_init, dd_restmode, dd_setcoop, dd_setmode2, dd_waitvb,
        dd2_vidmem, dd4_surfdc, dd4_restall, dd4_testcoop, dd4_devid,
    });

    // IDirectDraw7 vtable (30 slots)
    _vt_ddraw7 = alloc_com_vtable({
        dd_qi, dd_addref, dd_rel, dd_compact, dd_clipper, dd_palette, dd_surface, dd_dupsurf,
        dd_enummode, dd_enumsurf, dd_flipgdi, dd_getcaps, dd_getmode, dd_fourcc, dd_getgdi,
        dd_monfreq, dd_scanln, dd_vblank, dd_init, dd_restmode, dd_setcoop, dd_setmode2, dd_waitvb,
        dd2_vidmem, dd4_surfdc, dd4_restall, dd4_testcoop, dd4_devid,
        m("IDirectDraw7::StartModeTest", 4, &Win::k32_ret_zero),
        m("IDirectDraw7::EvaluateMode",  3, &Win::k32_ret_zero),
    });

    // IDirectDrawSurface / Surface2 / Surface4 / Surface7 vtable (49 slots)
    _vt_ddsurface = alloc_com_vtable({
        m("IDirectDrawSurface::QueryInterface",       3, &Win::dx_dd_query_interface),
        m("IDirectDrawSurface::AddRef",               1, &Win::dx_dds_addref),
        m("IDirectDrawSurface::Release",              1, &Win::dx_dds_release),
        m("IDirectDrawSurface::AddAttachedSurface",   2, &Win::k32_ret_zero),
        m("IDirectDrawSurface::AddOverlayDirtyRect",  2, &Win::k32_ret_zero),
        m("IDirectDrawSurface::Blt",                  6, &Win::dx_dds_blt),
        m("IDirectDrawSurface::BltBatch",             4, &Win::k32_ret_zero),
        m("IDirectDrawSurface::BltFast",              6, &Win::dx_dds_blt_fast),
        m("IDirectDrawSurface::DeleteAttachedSurface",3, &Win::k32_ret_zero),
        m("IDirectDrawSurface::EnumAttachedSurfaces", 3, &Win::k32_ret_zero),
        m("IDirectDrawSurface::EnumOverlayZOrders",   4, &Win::k32_ret_zero),
        m("IDirectDrawSurface::Flip",                 3, &Win::dx_dds_flip),
        m("IDirectDrawSurface::GetAttachedSurface",   3, &Win::dx_dds_get_attached),
        m("IDirectDrawSurface::GetBltStatus",         2, &Win::k32_ret_zero),
        m("IDirectDrawSurface::GetCaps",              2, &Win::dx_dds_get_caps),
        m("IDirectDrawSurface::GetClipper",           2, &Win::k32_ret_efail),
        m("IDirectDrawSurface::GetColorKey",          3, &Win::k32_ret_efail),
        m("IDirectDrawSurface::GetDC",                2, &Win::dx_dds_get_dc),
        m("IDirectDrawSurface::GetFlipStatus",        2, &Win::k32_ret_zero),
        m("IDirectDrawSurface::GetOverlayPosition",   3, &Win::k32_ret_zero),
        m("IDirectDrawSurface::GetPalette",           2, &Win::dx_dds_get_palette),
        m("IDirectDrawSurface::GetPixelFormat",       2, &Win::dx_dds_get_pixel_format),
        m("IDirectDrawSurface::GetSurfaceDesc",       2, &Win::dx_dds_get_desc),
        m("IDirectDrawSurface::Initialize",           3, &Win::k32_ret_zero),
        m("IDirectDrawSurface::IsLost",               1, &Win::dx_dds_is_lost),
        m("IDirectDrawSurface::Lock",                 5, &Win::dx_dds_lock),
        m("IDirectDrawSurface::ReleaseDC",            2, &Win::dx_dds_release_dc),
        m("IDirectDrawSurface::Restore",              1, &Win::dx_dds_restore),
        m("IDirectDrawSurface::SetClipper",           2, &Win::dx_dds_set_clipper),
        m("IDirectDrawSurface::SetColorKey",          3, &Win::dx_dds_set_color_key),
        m("IDirectDrawSurface::SetOverlayPosition",   3, &Win::k32_ret_zero),
        m("IDirectDrawSurface::SetPalette",           2, &Win::dx_dds_set_palette),
        m("IDirectDrawSurface::Unlock",               2, &Win::dx_dds_unlock),
        m("IDirectDrawSurface::UpdateOverlay",        6, &Win::k32_ret_zero),
        m("IDirectDrawSurface::UpdateOverlayDisplay", 2, &Win::k32_ret_zero),
        m("IDirectDrawSurface::UpdateOverlayZOrder",  3, &Win::k32_ret_zero),
        m("IDirectDrawSurface2::GetDDInterface",      2, &Win::k32_ret_efail),
        m("IDirectDrawSurface2::PageLock",            2, &Win::k32_ret_zero),
        m("IDirectDrawSurface2::PageUnlock",          2, &Win::k32_ret_zero),
        m("IDirectDrawSurface3::SetSurfaceDesc",      3, &Win::k32_ret_zero),
        m("IDirectDrawSurface4::SetPrivateData",      5, &Win::k32_ret_zero),
        m("IDirectDrawSurface4::GetPrivateData",      4, &Win::k32_ret_efail),
        m("IDirectDrawSurface4::FreePrivateData",     2, &Win::k32_ret_zero),
        m("IDirectDrawSurface4::GetUniquenessValue",  2, &Win::k32_ret_zero),
        m("IDirectDrawSurface4::ChangeUniquenessValue",1,&Win::k32_ret_zero),
        m("IDirectDrawSurface7::SetPriority",         2, &Win::k32_ret_zero),
        m("IDirectDrawSurface7::GetPriority",         2, &Win::k32_ret_zero),
        m("IDirectDrawSurface7::SetLOD",              2, &Win::k32_ret_zero),
        m("IDirectDrawSurface7::GetLOD",              2, &Win::k32_ret_zero),
    });

    // IDirectDrawPalette vtable (7 slots)
    _vt_ddpalette = alloc_com_vtable({
        m("IDirectDrawPalette::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirectDrawPalette::AddRef",         1, &Win::dx_ddp_addref),
        m("IDirectDrawPalette::Release",        1, &Win::dx_ddp_release),
        m("IDirectDrawPalette::GetCaps",        2, &Win::k32_ret_zero),
        m("IDirectDrawPalette::GetEntries",     5, &Win::dx_ddp_get_entries),
        m("IDirectDrawPalette::Initialize",     4, &Win::k32_ret_zero),
        m("IDirectDrawPalette::SetEntries",     5, &Win::dx_ddp_set_entries),
    });

    // IDirectDrawClipper vtable (9 slots)
    _vt_ddclipper = alloc_com_vtable({
        m("IDirectDrawClipper::QueryInterface",    3, &Win::dx_dd_query_interface),
        m("IDirectDrawClipper::AddRef",            1, &Win::dx_dd_addref),
        m("IDirectDrawClipper::Release",           1, &Win::dx_ddc_release),
        m("IDirectDrawClipper::GetClipList",       4, &Win::k32_ret_zero),
        m("IDirectDrawClipper::GetHWnd",           2, &Win::k32_ret_zero),
        m("IDirectDrawClipper::Initialize",        3, &Win::k32_ret_zero),
        m("IDirectDrawClipper::IsClipListChanged", 2, &Win::k32_ret_zero),
        m("IDirectDrawClipper::SetClipList",       3, &Win::k32_ret_zero),
        m("IDirectDrawClipper::SetHWnd",           3, &Win::dx_ddc_set_hwnd),
    });

    // IDirect3D7 vtable (8 slots)
    _vt_d3d7 = alloc_com_vtable({
        m("IDirect3D7::QueryInterface",        3, &Win::dx_dd_query_interface),
        m("IDirect3D7::AddRef",                1, &Win::dx_dd_addref),
        m("IDirect3D7::Release",               1, &Win::dx_d3d7_release),
        m("IDirect3D7::EnumDevices",           3, &Win::dx_d3d7_enum_devices),
        m("IDirect3D7::CreateDevice",          4, &Win::dx_d3d7_create_device),
        m("IDirect3D7::CreateVertexBuffer",    4, &Win::dx_d3d7_create_vb),
        m("IDirect3D7::EnumZBufferFormats",    4, &Win::dx_d3d7_enum_zbuffer),
        m("IDirect3D7::EvictManagedTextures",  1, &Win::k32_ret_zero),
    });

    // IDirectSound vtable (11 slots)
    _vt_dsound = alloc_com_vtable({
        m("IDirectSound::QueryInterface",       3, &Win::dx_dd_query_interface),
        m("IDirectSound::AddRef",               1, &Win::dx_dd_addref),
        m("IDirectSound::Release",              1, &Win::dx_ds_release),
        m("IDirectSound::CreateSoundBuffer",    4, &Win::dx_ds_create_buf),
        m("IDirectSound::GetCaps",              2, &Win::dx_ds_get_caps),
        m("IDirectSound::DuplicateSoundBuffer", 3, &Win::dx_ds_dup_buf),
        m("IDirectSound::SetCooperativeLevel",  3, &Win::dx_ds_set_coop),
        m("IDirectSound::Compact",              1, &Win::k32_ret_zero),
        m("IDirectSound::GetSpeakerConfig",     2, &Win::k32_ret_zero),
        m("IDirectSound::SetSpeakerConfig",     2, &Win::k32_ret_zero),
        m("IDirectSound::Initialize",           2, &Win::k32_ret_zero),
    });

    // IDirectSoundBuffer vtable (21 slots)
    _vt_dsbuffer = alloc_com_vtable({
        m("IDirectSoundBuffer::QueryInterface",     3, &Win::dx_dd_query_interface),
        m("IDirectSoundBuffer::AddRef",             1, &Win::dx_dsb_addref),
        m("IDirectSoundBuffer::Release",            1, &Win::dx_dsb_release),
        m("IDirectSoundBuffer::GetCaps",            2, &Win::dx_dsb_get_caps),
        m("IDirectSoundBuffer::GetCurrentPosition", 3, &Win::dx_dsb_get_pos),
        m("IDirectSoundBuffer::GetFormat",          4, &Win::dx_dsb_get_format),
        m("IDirectSoundBuffer::GetVolume",          2, &Win::k32_ret_zero),
        m("IDirectSoundBuffer::GetPan",             2, &Win::k32_ret_zero),
        m("IDirectSoundBuffer::GetFrequency",       2, &Win::dx_dsb_get_freq),
        m("IDirectSoundBuffer::GetStatus",          2, &Win::dx_dsb_get_status),
        m("IDirectSoundBuffer::Initialize",         3, &Win::k32_ret_zero),
        m("IDirectSoundBuffer::Lock",               8, &Win::dx_dsb_lock),
        m("IDirectSoundBuffer::Play",               4, &Win::dx_dsb_play),
        m("IDirectSoundBuffer::SetCurrentPosition", 2, &Win::dx_dsb_set_pos),
        m("IDirectSoundBuffer::SetFormat",          2, &Win::dx_dsb_set_format),
        m("IDirectSoundBuffer::SetVolume",          2, &Win::dx_dsb_set_vol),
        m("IDirectSoundBuffer::SetPan",             2, &Win::dx_dsb_set_pan),
        m("IDirectSoundBuffer::SetFrequency",       2, &Win::dx_dsb_set_freq),
        m("IDirectSoundBuffer::Stop",               1, &Win::dx_dsb_stop),
        m("IDirectSoundBuffer::Unlock",             5, &Win::dx_dsb_unlock),
        m("IDirectSoundBuffer::Restore",            1, &Win::dx_dsb_restore),
    });

    // Allow titles that require a 3D listener to use the stereo mixer.
    // No hardware 3D voices are advertised.
    _vt_listener = alloc_com_vtable({
        m("IDirectSound3DListener::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirectSound3DListener::AddRef", 1, &Win::dx_dsb_addref),
        m("IDirectSound3DListener::Release", 1, &Win::dx_dsb_release),
        m("IDirectSound3DListener::GetAllParameters", 2, &Win::dx_spatial<0, 16, false>),
        m("IDirectSound3DListener::GetDistanceFactor", 2, &Win::dx_spatial<13, 1, false>),
        m("IDirectSound3DListener::GetDopplerFactor", 2, &Win::dx_spatial<15, 1, false>),
        m("IDirectSound3DListener::GetOrientation", 3, &Win::dx_spatial<7, 6, false>),
        m("IDirectSound3DListener::GetPosition", 2, &Win::dx_spatial<1, 3, false>),
        m("IDirectSound3DListener::GetRolloffFactor", 2, &Win::dx_spatial<14, 1, false>),
        m("IDirectSound3DListener::GetVelocity", 2, &Win::dx_spatial<4, 3, false>),
        m("IDirectSound3DListener::SetAllParameters", 3, &Win::dx_spatial<0, 16, true>),
        m("IDirectSound3DListener::SetDistanceFactor", 3, &Win::dx_spatial<13, 1, true>),
        m("IDirectSound3DListener::SetDopplerFactor", 3, &Win::dx_spatial<15, 1, true>),
        m("IDirectSound3DListener::SetOrientation", 8, &Win::dx_spatial<7, 6, true>),
        m("IDirectSound3DListener::SetPosition", 5, &Win::dx_spatial<1, 3, true>),
        m("IDirectSound3DListener::SetRolloffFactor", 3, &Win::dx_spatial<14, 1, true>),
        m("IDirectSound3DListener::SetVelocity", 5, &Win::dx_spatial<4, 3, true>),
        m("IDirectSound3DListener::CommitDeferredSettings", 1, &Win::dx_spatial<0, 0, true>),
    });

    _vt_source = alloc_com_vtable({
        m("IDirectSound3DBuffer::QueryInterface", 3, &Win::dx_dd_query_interface),
        m("IDirectSound3DBuffer::AddRef", 1, &Win::dx_dsb_addref),
        m("IDirectSound3DBuffer::Release", 1, &Win::dx_dsb_release),
        m("IDirectSound3DBuffer::GetAllParameters", 2, &Win::dx_spatial<0, 16, false>),
        m("IDirectSound3DBuffer::GetConeAngles", 3, &Win::dx_spatial<7, 2, false>),
        m("IDirectSound3DBuffer::GetConeOrientation", 2, &Win::dx_spatial<9, 3, false>),
        m("IDirectSound3DBuffer::GetConeOutsideVolume", 2, &Win::dx_spatial<12, 1, false>),
        m("IDirectSound3DBuffer::GetMaxDistance", 2, &Win::dx_spatial<14, 1, false>),
        m("IDirectSound3DBuffer::GetMinDistance", 2, &Win::dx_spatial<13, 1, false>),
        m("IDirectSound3DBuffer::GetMode", 2, &Win::dx_spatial<15, 1, false>),
        m("IDirectSound3DBuffer::GetPosition", 2, &Win::dx_spatial<1, 3, false>),
        m("IDirectSound3DBuffer::GetVelocity", 2, &Win::dx_spatial<4, 3, false>),
        m("IDirectSound3DBuffer::SetAllParameters", 3, &Win::dx_spatial<0, 16, true>),
        m("IDirectSound3DBuffer::SetConeAngles", 4, &Win::dx_spatial<7, 2, true>),
        m("IDirectSound3DBuffer::SetConeOrientation", 5, &Win::dx_spatial<9, 3, true>),
        m("IDirectSound3DBuffer::SetConeOutsideVolume", 3, &Win::dx_spatial<12, 1, true>),
        m("IDirectSound3DBuffer::SetMaxDistance", 3, &Win::dx_spatial<14, 1, true>),
        m("IDirectSound3DBuffer::SetMinDistance", 3, &Win::dx_spatial<13, 1, true>),
        m("IDirectSound3DBuffer::SetMode", 3, &Win::dx_spatial<15, 1, true>),
        m("IDirectSound3DBuffer::SetPosition", 5, &Win::dx_spatial<1, 3, true>),
        m("IDirectSound3DBuffer::SetVelocity", 5, &Win::dx_spatial<4, 3, true>),
    });

    // IDirectInputA / IDirectInput7A vtable (8 slots)
    _vt_dinput = alloc_com_vtable({
        m("IDirectInputA::QueryInterface",  3, &Win::dx_dd_query_interface),
        m("IDirectInputA::AddRef",          1, &Win::dx_dd_addref),
        m("IDirectInputA::Release",         1, &Win::dx_di_release),
        m("IDirectInputA::CreateDevice",    4, &Win::dx_di_create_device),
        m("IDirectInputA::EnumDevices",     5, &Win::dx_di_enum_devices),
        m("IDirectInputA::GetDeviceStatus", 2, &Win::k32_ret_zero),
        m("IDirectInputA::RunControlPanel", 3, &Win::k32_ret_zero),
        m("IDirectInputA::Initialize",      3, &Win::k32_ret_zero),
        m("IDirectInput2A::FindDevice",     4, &Win::k32_ret_efail),
        m("IDirectInput7A::CreateDeviceEx", 5, &Win::dx_di_create_device_ex),
    });

    // IDirectInputDeviceA / Device2A / Device7A vtable (26 slots)
    _vt_didevice = alloc_com_vtable({
        m("IDirectInputDeviceA::QueryInterface",      3, &Win::dx_dd_query_interface),
        m("IDirectInputDeviceA::AddRef",              1, &Win::dx_dd_addref),
        m("IDirectInputDeviceA::Release",             1, &Win::dx_did_release),
        m("IDirectInputDeviceA::GetCapabilities",     2, &Win::dx_did_get_caps),
        m("IDirectInputDeviceA::EnumObjects",         4, &Win::dx_did_enum_objects),
        m("IDirectInputDeviceA::GetProperty",         3, &Win::k32_ret_zero),
        m("IDirectInputDeviceA::SetProperty",         3, &Win::k32_ret_zero),
        m("IDirectInputDeviceA::Acquire",             1, &Win::k32_ret_zero),
        m("IDirectInputDeviceA::Unacquire",           1, &Win::k32_ret_zero),
        m("IDirectInputDeviceA::GetDeviceState",      3, &Win::dx_did_get_state),
        m("IDirectInputDeviceA::GetDeviceData",       5, &Win::dx_read_device_data),
        m("IDirectInputDeviceA::SetDataFormat",       2, &Win::k32_ret_zero),
        m("IDirectInputDeviceA::SetEventNotification",2, &Win::k32_ret_zero),
        m("IDirectInputDeviceA::SetCooperativeLevel", 3, &Win::k32_ret_zero),
        m("IDirectInputDeviceA::GetObjectInfo",       4, &Win::k32_ret_efail),
        m("IDirectInputDeviceA::GetDeviceInfo",       2, &Win::dx_did_get_info),
        m("IDirectInputDeviceA::RunControlPanel",     3, &Win::k32_ret_zero),
        m("IDirectInputDeviceA::Initialize",          4, &Win::k32_ret_zero),
        m("IDirectInputDevice2A::CreateEffect",       5, &Win::k32_ret_efail),
        m("IDirectInputDevice2A::EnumEffects",        4, &Win::k32_ret_zero),
        m("IDirectInputDevice2A::GetEffectInfo",      3, &Win::k32_ret_efail),
        m("IDirectInputDevice2A::GetForceFeedbackState",2,&Win::k32_ret_zero),
        m("IDirectInputDevice2A::SendForceFeedbackCommand",2,&Win::k32_ret_zero),
        m("IDirectInputDevice2A::EnumCreatedEffectObjects",4,&Win::k32_ret_zero),
        m("IDirectInputDevice2A::Escape",             2, &Win::k32_ret_efail),
        m("IDirectInputDevice2A::Poll",               1, &Win::k32_ret_zero),
    });

    // Exported DLL entry points
    register_api("ddraw.dll",   "DirectDrawCreate",       0, 3, &Win::dx_ddraw_create);
    register_api("ddraw.dll",   "DirectDrawCreateEx",     0, 4, &Win::dx_ddraw_create_ex);
    register_api("ddraw.dll",   "DirectDrawEnumerateA",   0, 2, &Win::dx_ddraw_enum_a);
    register_api("ddraw.dll",   "DirectDrawEnumerateExA", 0, 3, &Win::dx_ddraw_enum_ex_a);
    register_api("dsound.dll",  "DirectSoundCreate",      1, 3, &Win::dx_dsound_create);
    register_api("dsound.dll",  "DirectSoundEnumerateA",  2, 2, &Win::k32_ret_zero);

    // Lightweight stubs for commonly imported Win9x companion DLLs
    register_api("ole32.dll",   "CoInitialize",          0, 1, &Win::k32_ret_zero);
    register_api("ole32.dll",   "CoUninitialize",        0, 0, &Win::k32_ret_zero);
    register_api("ole32.dll",   "CoCreateInstance",      0, 5, &Win::ole_co_create_instance);
    register_api("dinput.dll",  "DirectInputCreateA",    0, 4, &Win::dx_dinput_create_a);
    register_api("dinput.dll",  "DirectInputCreateEx",   0, 5, &Win::dx_dinput_create_ex);
    register_api("shell32.dll", "ShellExecuteA",         0, 6, &Win::sh_shell_execute_a);
    register_api("shell32.dll", "SHGetFolderPathA",      0, 5, &Win::k32_ret_zero);
    register_api("version.dll", "GetFileVersionInfoSizeA", 0, 2, &Win::k32_ret_zero);
    register_api("version.dll", "GetFileVersionInfoA",   0, 4, &Win::k32_ret_zero);
    register_api("version.dll", "VerQueryValueA",        0, 4, &Win::k32_ret_zero);
}

// ============================================================================
// DirectDraw COM implementation
// ============================================================================

uint32_t Win::dx_ddraw_create(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t pp_dd = arg(regs, 1);
    if (!pp_dd) return kDdErrInvalid;
    HandleObj obj;
    obj.kind = HandleKind::kDDraw;
    obj.aux0 = 1u; // refcount
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) return kDdErrOutOfMem;
    const uint32_t com_va = alloc_com_object(*this, _vt_ddraw, h);
    if (!com_va) {
        close_handle(h);
        return kDdErrOutOfMem;
    }
    if (HandleObj* o = get_handle(h, HandleKind::kDDraw)) o->aux2 = com_va;
    wr32(pp_dd, com_va);
    return kDdOk;
}

uint32_t Win::dx_dd_query_interface(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t self = arg(regs, 0);
    const uint32_t riid = arg(regs, 1);
    const uint32_t ppv  = arg(regs, 2);
    if (!ppv) return kDdErrInvalid;
    wr32(ppv, 0u);

    const uint8_t* id = riid ? gptr(riid, 16u) : nullptr;
    const uint32_t h = com_object_handle(self);
    HandleObj* o = get_handle(h);
    if (!id || !o) return 0x80004002u; // E_NOINTERFACE

    static constexpr uint8_t kIidDevice1[16] = {
        0x00,0x88,0x10,0x64,0x7d,0x95,0xd0,0x11,0x89,0xab,0x00,0xa0,0xc9,0x05,0x41,0x29
    };
    static constexpr uint8_t kIidD3d3[16] = {
        0x40,0x32,0x22,0xbb,0x2b,0xe7,0xd0,0x11,0xa9,0xb4,0x00,0xaa,0x00,0xc0,0x99,0x3e
    };
    static constexpr uint8_t kIidD3d2[16] = {
        0xc1,0x1e,0xae,0x6a,0x2a,0x66,0xd0,0x11,0x88,0x9d,0x00,0xaa,0x00,0xbb,0xb7,0x6a
    };
    static constexpr uint8_t kIidTexture2[16] = {
        0x02,0x15,0x28,0x93,0xf8,0x8c,0xd0,0x11,0x89,0xab,0x00,0xa0,0xc9,0x05,0x41,0x29
    };
    static constexpr uint8_t kIidUnknown[16] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46
    };
    static constexpr uint8_t kIidDd1[16] = {
        0x80, 0xDB, 0x14, 0x6C, 0x33, 0xA7, 0xCE, 0x11, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60
    };
    static constexpr uint8_t kIidDd2[16] = {
        0xE0, 0xF3, 0xA6, 0xB3, 0x43, 0x2B, 0xCF, 0x11, 0xA2, 0xDE, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56
    };
    static constexpr uint8_t kIidDd4[16] = {
        0x9A, 0x50, 0x59, 0x9C, 0xBD, 0x39, 0xD1, 0x11, 0x8C, 0x4A, 0x00, 0xC0, 0x4F, 0xD9, 0x30, 0xC5
    };
    static constexpr uint8_t kIidDd7[16] = {
        0xC0, 0x5E, 0xE6, 0x15, 0x9C, 0x3B, 0xD2, 0x11, 0xB9, 0x2F, 0x00, 0x60, 0x97, 0x97, 0xEA, 0x5B
    };
    static constexpr uint8_t kIidD3d1[16] = {
        0x80,0x00,0xba,0x3b,0x21,0x24,0xcf,0x11,0xa3,0x1a,0x00,0xaa,0x00,0xb9,0x33,0x56
    };
    static constexpr uint8_t kIidHal[16] = {
        0xe0,0x3d,0xe6,0x84,0xaa,0x46,0xcf,0x11,0x81,0x6f,0x00,0x00,0xc0,0x20,0x15,0x6e
    };
    static constexpr uint8_t kIidTexture[16] = {
        0xe0,0xd9,0xdc,0x2c,0xa0,0x25,0xcf,0x11,0xa3,0x1a,0x00,0xaa,0x00,0xb9,0x33,0x56
    };
    static constexpr uint8_t kIidD3d7[16] = {
        0x77, 0x9E, 0x04, 0xF5, 0x61, 0x48, 0xD2, 0x11, 0xA4, 0x07, 0x00, 0xA0, 0xC9, 0x06, 0x29, 0xA8
    };
    static constexpr uint8_t kIidDds1[16] = {
        0x81, 0xDB, 0x14, 0x6C, 0x33, 0xA7, 0xCE, 0x11, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60
    };
    static constexpr uint8_t kIidDds2[16] = {
        0x85, 0x58, 0x80, 0x57, 0xEC, 0x6E, 0xCF, 0x11, 0x94, 0x41, 0xA8, 0x23, 0x03, 0xC1, 0x0E, 0x27
    };
    static constexpr uint8_t kIidDds4[16] = {
        0x30, 0x86, 0x2B, 0x0B, 0x35, 0xAD, 0xD0, 0x11, 0x8E, 0xA6, 0x00, 0x60, 0x97, 0x97, 0xEA, 0x5B
    };
    static constexpr uint8_t kIidDds7[16] = {
        0x80, 0x5A, 0x67, 0x06, 0x9B, 0x3B, 0xD2, 0x11, 0xB9, 0x2F, 0x00, 0x60, 0x97, 0x97, 0xEA, 0x5B
    };
    static constexpr uint8_t kIidDiA[16] = {
        0x44, 0x21, 0x52, 0x89, 0xD8, 0x0D, 0xCF, 0x11, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00
    };
    static constexpr uint8_t kIidDi2A[16] = {
        0x9C, 0xE6, 0x44, 0x59, 0xB3, 0x89, 0xD0, 0x11, 0xAB, 0x44, 0x00, 0xA0, 0xC9, 0x05, 0x41, 0x6E
    };
    static constexpr uint8_t kIidDi7A[16] = {
        0x50, 0xE4, 0xB7, 0x9A, 0xB9, 0x23, 0xD2, 0x11, 0xB3, 0x2F, 0x00, 0xC0, 0x4F, 0x8E, 0xCE, 0xE4
    };
    static constexpr uint8_t kIidDidA[16] = {
        0x46, 0x21, 0x52, 0x89, 0xD8, 0x0D, 0xCF, 0x11, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00
    };
    static constexpr uint8_t kIidDid2A[16] = {
        0x9E, 0xE6, 0x44, 0x59, 0xB3, 0x89, 0xD0, 0x11, 0xAB, 0x44, 0x00, 0xA0, 0xC9, 0x05, 0x41, 0x6E
    };
    static constexpr uint8_t kIidDid7A[16] = {
        0xA0, 0x8A, 0x94, 0x57, 0x25, 0x0E, 0xD3, 0x11, 0x88, 0x1C, 0x00, 0x50, 0x04, 0x76, 0x1E, 0x68
    };
    static constexpr uint8_t kIidDdp[16] = {
        0x84, 0xDB, 0x14, 0x6C, 0x33, 0xA7, 0xCE, 0x11, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60
    };
    static constexpr uint8_t kIidDdc[16] = {
        0x85, 0xDB, 0x14, 0x6C, 0x33, 0xA7, 0xCE, 0x11, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60
    };
    static constexpr uint8_t kIidDs[16] = {
        0x83, 0xFA, 0x9A, 0x27, 0x81, 0x49, 0xCE, 0x11, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60
    };
    static constexpr uint8_t kIidDsb[16] = {
        0x85, 0xFA, 0x9A, 0x27, 0x81, 0x49, 0xCE, 0x11, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60
    };

    if (o->kind == HandleKind::kDDraw && (!memcmp(id, kIidD3d2, 16u) || !memcmp(id, kIidD3d3, 16u))) {
        const uint32_t vt = !memcmp(id, kIidD3d2, 16u) ? _vt_d3d2 : _vt_d3d3;
        HandleObj d3d;
        d3d.kind = HandleKind::kD3D7;
        d3d.aux0 = 1;
        const uint32_t dh = alloc_handle(std::move(d3d));
        if (!dh) return kDdErrOutOfMem;
        const uint32_t com = alloc_com_object(*this, vt, dh);
        if (!com) { close_handle(dh); return kDdErrOutOfMem; }
        get_handle(dh, HandleKind::kD3D7)->aux2 = com;
        wr32(ppv, com);
        return kDdOk;
    }
    if (o->kind == HandleKind::kDSurface && o->dds && !memcmp(id, kIidTexture2, 16u)) {
        if (!o->legacy_com) o->legacy_com = dx_alloc_com(_vt_tex2, h);
        if (!o->legacy_com) return kDdErrOutOfMem;
        ++o->dds->ref_count;
        wr32(ppv, o->legacy_com);
        return kDdOk;
    }
    const bool is_unk = (memcmp(id, kIidUnknown, 16u) == 0);
    bool supported = is_unk;
    uint32_t out_com = self;

    switch (o->kind) {
    case HandleKind::kDDraw:
        if (memcmp(id, kIidDd1, 16u) == 0) {
            supported = true;
            if (o->aux2) out_com = o->aux2;
        } else if (memcmp(id, kIidDd7, 16u) == 0) {
            supported = true;
            if (!o->aux1) o->aux1 = alloc_com_object(*this, _vt_ddraw7, h);
            if (!o->aux1) return kDdErrOutOfMem;
            out_com = o->aux1;
        } else if (memcmp(id, kIidDd2, 16u) == 0 || memcmp(id, kIidDd4, 16u) == 0) {
            supported = true;
            if (!o->aux1) o->aux1 = alloc_com_object(*this, _vt_ddraw2, h);
            if (!o->aux1) return kDdErrOutOfMem;
            out_com = o->aux1;
        } else if (!memcmp(id, kIidD3d1, 16u) || !memcmp(id, kIidD3d7, 16u)) {
            HandleObj d3d;
            d3d.kind = HandleKind::kD3D7;
            d3d.aux0 = 1u;
            const uint32_t dh = alloc_handle(std::move(d3d));
            if (!dh) return kDdErrOutOfMem;
            const uint32_t dcom = alloc_com_object(*this, !memcmp(id, kIidD3d1, 16u) ? _vt_d3d1 : _vt_d3d7, dh);
            if (!dcom) { close_handle(dh); return kDdErrOutOfMem; }
            if (HandleObj* dobj = get_handle(dh, HandleKind::kD3D7)) dobj->aux2 = dcom;
            wr32(ppv, dcom);
            return kDdOk;
        }
        break;
    case HandleKind::kD3DDevice7:
        if (rd32(self) == _vt_dev2 && !memcmp(id, kIidDevice1, 16u)) {
            if (!o->legacy_com) o->legacy_com = dx_alloc_com(_vt_dev1, h);
            if (!o->legacy_com) return kDdErrOutOfMem;
            out_com = o->legacy_com;
            supported = true;
        }
        break;
    case HandleKind::kD3D7:
        supported = supported || memcmp(id, kIidD3d7, 16u) == 0;
        break;
    case HandleKind::kDSurface:
        if (!memcmp(id, kIidHal, 16u)) return legacy_device(self, ppv);
        if (!memcmp(id, kIidTexture, 16u)) {
            if (!o->aux2) o->aux2 = dx_alloc_com(_vt_tex1, h);
            if (!o->aux2) return kDdErrOutOfMem;
            out_com = o->aux2;
            supported = true;
        }
        supported = supported || memcmp(id, kIidDds1, 16u) == 0 || memcmp(id, kIidDds2, 16u) == 0 ||
                    memcmp(id, kIidDds4, 16u) == 0 || memcmp(id, kIidDds7, 16u) == 0;
        break;
    case HandleKind::kDInput:
        supported = supported || memcmp(id, kIidDiA, 16u) == 0 || memcmp(id, kIidDi2A, 16u) == 0 ||
                    memcmp(id, kIidDi7A, 16u) == 0;
        break;
    case HandleKind::kDIDevice:
        supported = supported || memcmp(id, kIidDidA, 16u) == 0 || memcmp(id, kIidDid2A, 16u) == 0 ||
                    memcmp(id, kIidDid7A, 16u) == 0;
        break;
    case HandleKind::kDPalette:
        supported = supported || memcmp(id, kIidDdp, 16u) == 0;
        break;
    case HandleKind::kDClipper:
        supported = supported || memcmp(id, kIidDdc, 16u) == 0;
        break;
    case HandleKind::kDSound:
        supported = supported || memcmp(id, kIidDs, 16u) == 0;
        break;
    case HandleKind::kDSBuffer:
        if (!o->dsb) return kDdErrInvalid;
        if (is_unk || !memcmp(id, kIidDsb, 16u)) {
            supported = true;
            out_com = o->dsb->com_va;
        } else if (o->dsb->ctrl3d && id[0] == (o->dsb->primary ? 0x84 : 0x86) &&
                   !memcmp(id + 1, kIidDsb + 1, 15u)) {
            // IID_IDirectSound3DListener and IID_IDirectSound3DBuffer
            const uint32_t vt = o->dsb->primary ? _vt_listener : _vt_source;
            if (!o->dsb->spatial_va) o->dsb->spatial_va = alloc_com_object(*this, vt, h);
            if (!o->dsb->spatial_va) return kDdErrOutOfMem;
            out_com = o->dsb->spatial_va;
            supported = true;
        }
        break;
    case HandleKind::kD3DLegacy:
        break;
    default:
        supported = false;
        break;
    }

    if (!supported) return 0x80004002u; // E_NOINTERFACE

    switch (o->kind) {
    case HandleKind::kDSurface: if (o->dds) ++o->dds->ref_count; break;
    case HandleKind::kDPalette: if (o->ddp) ++o->ddp->ref_count; break;
    case HandleKind::kDSBuffer: if (o->dsb) ++o->dsb->ref_count; break;
    default: ++o->aux0; break;
    }

    wr32(ppv, out_com);
    return kDdOk;
}

uint32_t Win::dx_dd_addref(Machine&, abi::x86::VmRegs& regs) {
    if (HandleObj* o = get_handle(com_object_handle(arg(regs, 0)))) return ++o->aux0;
    return 1u;
}

uint32_t Win::dx_dd_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    if (HandleObj* o = get_handle(h, HandleKind::kDDraw)) {
        if (o->aux0 > 1u) return --o->aux0;
        if (o->aux1) (void)heap_free(o->aux1);
        if (o->aux2) (void)heap_free(o->aux2);
        close_handle(h);
        return 0u;
    }
    return 0u;
}

uint32_t Win::dx_dd_create_clipper(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t pp = arg(regs, 2);
    if (!pp) return kDdErrInvalid;
    HandleObj obj;
    obj.kind = HandleKind::kDClipper;
    obj.aux0 = 1u;
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) return kDdErrOutOfMem;
    const uint32_t com_va = alloc_com_object(*this, _vt_ddclipper, h);
    if (!com_va) {
        close_handle(h);
        return kDdErrOutOfMem;
    }
    if (HandleObj* o = get_handle(h, HandleKind::kDClipper)) o->aux2 = com_va;
    wr32(pp, com_va);
    return kDdOk;
}

uint32_t Win::dx_dd_create_palette(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t table_va = arg(regs, 2);
    const uint32_t pp       = arg(regs, 3);
    if (!pp) return kDdErrInvalid;
    auto pal = std::make_unique<DDrawPalette>();
    for (uint32_t i = 0; i < 256u; ++i) {
        if (table_va) {
            const uint32_t r = rd8(table_va + i * 4u + 0u);
            const uint32_t g = rd8(table_va + i * 4u + 1u);
            const uint32_t b = rd8(table_va + i * 4u + 2u);
            pal->entries[i] = (r << 16) | (g << 8) | b;
        } else {
            pal->entries[i] = (i << 16) | (i << 8) | i;
        }
    }
    HandleObj obj;
    obj.kind = HandleKind::kDPalette;
    obj.ddp = std::move(pal);
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) return kDdErrOutOfMem;
    const uint32_t com_va = alloc_com_object(*this, _vt_ddpalette, h);
    if (!com_va) {
        close_handle(h);
        return kDdErrOutOfMem;
    }
    HandleObj* ph = get_handle(h, HandleKind::kDPalette);
    if (!ph || !ph->ddp) {
        close_handle(h);
        return kDdErrOutOfMem;
    }
    ph->ddp->com_va = com_va;
    if (!_dd_palette) _dd_palette = h;
    wr32(pp, com_va);
    return kDdOk;
}

uint32_t Win::dx_dd_create_surface(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t desc_va = arg(regs, 1);
    const uint32_t pp_surf = arg(regs, 2);
    if (!desc_va || !pp_surf || !gptr(desc_va, 108u)) return kDdErrInvalid;

    const uint32_t flags = rd32(desc_va + 4u);
    const uint32_t caps  = (flags & kDdsdCaps) ? rd32(desc_va + 104u) : kDdscapsOffscreen;
    const bool is_primary = (caps & kDdscapsPrimary) != 0u;
    uint32_t w = (!is_primary && (flags & kDdsdWidth))  ? rd32(desc_va + 12u) : _dd_width;
    uint32_t h = (!is_primary && (flags & kDdsdHeight)) ? rd32(desc_va + 8u)  : _dd_height;
    uint32_t bpp = _dd_bpp;
    uint32_t pf_flags = 0u, r_mask = 0u, g_mask = 0u, b_mask = 0u, a_mask = 0u;
    if (!is_primary && (flags & kDdsdPixelFormat)) {
        pf_flags = rd32(desc_va + 72u + 4u);
        const uint32_t req_bpp = rd32(desc_va + 72u + 12u);
        r_mask = rd32(desc_va + 72u + 16u);
        g_mask = rd32(desc_va + 72u + 20u);
        b_mask = rd32(desc_va + 72u + 24u);
        a_mask = rd32(desc_va + 72u + 28u);
        if (req_bpp == 8u || req_bpp == 16u || req_bpp == 24u || req_bpp == 32u) bpp = req_bpp;
        else if (req_bpp != 0u) return kDdErrInvalid;
    }
    if (!w) w = _dd_width;
    if (!h) h = _dd_height;
    if (w == 0 || w > 4096u || h == 0 || h > 4096u) return kDdErrInvalid;
    if (bpp != 8u && bpp != 16u && bpp != 24u && bpp != 32u) return kDdErrInvalid;
    const uint32_t pitch = ((w * (bpp / 8u)) + 3u) & ~3u;
    const uint64_t total = static_cast<uint64_t>(pitch) * h;
    if (total == 0 || total > _arena_size || total > 0xFFFFF000ull) return kDdErrOutOfMem;
    const uint32_t pix_va = vm_alloc(0, static_cast<uint32_t>(total));
    if (!pix_va) return kDdErrOutOfMem;

    auto surf = std::make_unique<DDrawSurface>();
    surf->width = w;
    surf->height = h;
    surf->bpp = bpp;
    surf->pitch = pitch;
    surf->caps = caps;
    surf->pixel_va = pix_va;
    surf->pf_flags = pf_flags;
    surf->r_mask = r_mask;
    surf->g_mask = g_mask;
    surf->b_mask = b_mask;
    surf->a_mask = a_mask;
    surf->gl_tex_dirty = true;

    uint32_t back_h = 0;
    const uint32_t back_cnt = (flags & kDdsdBackBufCount) ? rd32(desc_va + 20u) : 0u;
    if (is_primary && ((caps & (kDdscapsComplex | kDdscapsFlip)) || back_cnt > 0)) {
        const uint32_t back_pix = vm_alloc(0, static_cast<uint32_t>(total));
        if (!back_pix) { (void)vm_free(pix_va); return kDdErrOutOfMem; }
        auto back = std::make_unique<DDrawSurface>();
        back->width = w;
        back->height = h;
        back->bpp = bpp;
        back->pitch = pitch;
        back->caps = kDdscapsBackBuffer | kDdscapsFlip;
        back->pixel_va = back_pix;
        HandleObj bobj;
        bobj.kind = HandleKind::kDSurface;
        bobj.dds = std::move(back);
        back_h = alloc_handle(std::move(bobj));
        if (!back_h) { (void)vm_free(back_pix); (void)vm_free(pix_va); return kDdErrOutOfMem; }
        const uint32_t bcom = alloc_com_object(*this, _vt_ddsurface, back_h);
        if (!bcom) { close_handle(back_h); (void)vm_free(back_pix); (void)vm_free(pix_va); return kDdErrOutOfMem; }
        get_handle(back_h)->dds->com_va = bcom;
        surf->back_handle = back_h;
    }

    HandleObj obj;
    obj.kind = HandleKind::kDSurface;
    obj.dds = std::move(surf);
    auto cleanup_back = [&]() {
        if (back_h) {
            if (HandleObj* bh = get_handle(back_h, HandleKind::kDSurface); bh && bh->dds && bh->dds->pixel_va) {
                (void)vm_free(bh->dds->pixel_va);
            }
            close_handle(back_h);
        }
    };
    const uint32_t sh = alloc_handle(std::move(obj));
    if (!sh) { cleanup_back(); (void)vm_free(pix_va); return kDdErrOutOfMem; }
    const uint32_t com_va = alloc_com_object(*this, _vt_ddsurface, sh);
    if (!com_va) { close_handle(sh); cleanup_back(); (void)vm_free(pix_va); return kDdErrOutOfMem; }
    HandleObj* so = get_handle(sh, HandleKind::kDSurface);
    if (!so || !so->dds) { close_handle(sh); cleanup_back(); (void)vm_free(pix_va); return kDdErrOutOfMem; }
    so->dds->com_va = com_va;
    if (is_primary) _dd_primary = sh;
    wr32(pp_surf, com_va);
    return kDdOk;
}

uint32_t Win::dx_dd_enum_display_modes(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t filter_va = arg(regs, 2);
    const uint32_t ctx       = arg(regs, 3);
    const uint32_t cb_va     = arg(regs, 4);
    if (!cb_va) return kDdErrInvalid;

    uint32_t fw = 0, fh = 0, fbpp = 0;
    if (filter_va && gptr(filter_va, 108u)) {
        const uint32_t fl = rd32(filter_va + 4u);
        if (fl & kDdsdWidth) fw = rd32(filter_va + 12u);
        if (fl & kDdsdHeight) fh = rd32(filter_va + 8u);
        if (fl & kDdsdPixelFormat) fbpp = rd32(filter_va + 72u + 12u);
    }

    struct ModeSpec { uint32_t w, h, bpp; };
    static constexpr ModeSpec kModes[] = {
        {320u, 200u, 8u}, {320u, 240u, 8u}, {640u, 400u, 8u},
        {640u, 480u, 8u}, {640u, 480u, 16u}, {640u, 480u, 32u},
        {800u, 600u, 8u}, {800u, 600u, 16u}, {800u, 600u, 32u},
        {1024u, 768u, 16u}, {1024u, 768u, 32u},
    };
    std::vector<ModeSpec> matched;
    for (const ModeSpec& ms : kModes) {
        if ((fw && ms.w != fw) || (fh && ms.h != fh) || (fbpp && ms.bpp != fbpp)) continue;
        matched.push_back(ms);
    }
    if (matched.empty()) return kDdOk;
    if (!_dd_enum_va) _dd_enum_va = heap_alloc(sizeof(kModes) / sizeof(kModes[0]) * 128u, true);
    if (!_dd_enum_va) return kDdErrOutOfMem;

    const bool is_dd7 = (arg(regs, 0) && rd32(arg(regs, 0)) == _vt_ddraw7) ||
                        (filter_va && gptr(filter_va, 4u) && rd32(filter_va) == 124u);
    regs.rax = kDdOk;
    for (size_t i = matched.size(); i-- > 0;) {
        const uint32_t dva = _dd_enum_va + static_cast<uint32_t>(i) * 128u;
        DDrawSurface tmp{};
        tmp.width = matched[i].w;
        tmp.height = matched[i].h;
        tmp.bpp = matched[i].bpp;
        tmp.pitch = ((tmp.width * (tmp.bpp / 8u)) + 3u) & ~3u;
        tmp.caps = kDdscapsPrimary;
        wr32(dva, is_dd7 ? 124u : 108u);
        write_surface_desc(*this, dva, tmp, false);
        const uint32_t cb_args[2] = {dva, ctx};
        invoke_callback(regs, cb_va, cb_args, 2u, true);
    }
    return kDdOk;
}

uint32_t Win::dx_dd2_get_avail_vid_mem(Machine&, abi::x86::VmRegs& regs) {
    if (const uint32_t pt = arg(regs, 2)) wr32(pt, 16u * 1024u * 1024u);
    if (const uint32_t pf = arg(regs, 3)) wr32(pf, 16u * 1024u * 1024u);
    return kDdOk;
}

uint32_t Win::dx_dd_get_caps(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t driver_va = arg(regs, 1);
    const uint32_t hel_va    = arg(regs, 2);
    auto fill = [&](uint32_t va) {
        if (!va) return;
        const uint32_t sz = rd32(va);
        if (sz >= 64u && gptr(va, sz)) {
            // DDCAPS_3D | BLT | BLTSTRETCH | COLORKEY | PALETTE
            wr32(va + 4u, 0x00000001u | 0x00000040u | 0x00000400u | 0x00000800u | 0x00002000u);
            wr32(va + 8u, 0x00081000u); // DDCAPS2_CANRENDERWINDOWED | DDCAPS2_WIDESURFACES
            wr32(va + 32u, 32u * 1024u * 1024u); // dwVidMemTotal = 32 MiB
            wr32(va + 36u, 32u * 1024u * 1024u); // dwVidMemFree
            constexpr uint32_t kSurfCaps = 0x0002327Cu; // 3DDEVICE | ZBUFFER | TEXTURE | PRIMARY | BACK | FLIP | COMPLEX | OFFSCREEN
            if (sz >= 144u) wr32(va + 140u, kSurfCaps);
            if (sz >= 356u) wr32(va + 352u, kSurfCaps);
        }
    };
    fill(driver_va);
    fill(hel_va);
    return kDdOk;
}

uint32_t Win::dx_dd_get_display_mode(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t desc_va = arg(regs, 1);
    if (!desc_va) return kDdErrInvalid;
    DDrawSurface tmp{};
    tmp.width = _dd_width;
    tmp.height = _dd_height;
    tmp.bpp = _dd_bpp;
    tmp.pitch = ((_dd_width * (_dd_bpp / 8u)) + 3u) & ~3u;
    tmp.caps = kDdscapsPrimary;
    write_surface_desc(*this, desc_va, tmp, false);
    return kDdOk;
}

uint32_t Win::dx_dd_restore_display_mode(Machine&, abi::x86::VmRegs&) {
    return kDdOk;
}

uint32_t Win::dx_dd_set_coop_level(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t hwnd = arg(regs, 1);
    if (hwnd && !_main_hwnd) _main_hwnd = hwnd;
    // Fullscreen exclusive mode activates a hidden top-level window even without ShowWindow.
    if (hwnd && (arg(regs, 2) & 0x11u) == 0x11u) {
        if (auto* o = get_handle(hwnd, HandleKind::kWindow); o && o->wnd && !o->wnd->visible && !(o->wnd->style & 0x40000000u)) {
            _active_hwnd = _focus_hwnd = hwnd;
            o->wnd->visible = true;
            const uint32_t t = tick_ms();
            push_msg({hwnd, 0x001Cu /* WM_ACTIVATEAPP */, 1u, 0u, t, _cursor_x, _cursor_y, 0});
            push_msg({hwnd, 0x0006u /* WM_ACTIVATE */, 1u, 0u, t, _cursor_x, _cursor_y, 0});
            push_msg({hwnd, 0x0007u /* WM_SETFOCUS */, 0u, 0u, t, _cursor_x, _cursor_y, 0});
        }
    }
    return kDdOk;
}

uint32_t Win::dx_dd_set_display_mode(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t w   = arg(regs, 1);
    const uint32_t h   = arg(regs, 2);
    const uint32_t bpp = arg(regs, 3);
    if (w >= 64u && w <= 2048u) _dd_width = w;
    if (h >= 64u && h <= 2048u) _dd_height = h;
    if (bpp == 8u || bpp == 16u || bpp == 24u || bpp == 32u) _dd_bpp = bpp;
    // A game may reset its software pointer even when re-entering the
    // same mode. Seed its WM_MOUSEMOVE baseline before the next host
    // report, so it measures motion from the new screen centre.
    if (_main_hwnd && w == _dd_width && h == _dd_height) {
        _cursor_x = w / 2;
        _cursor_y = h / 2;
        // Buffered DirectInput games can start their pointer at screen centre.
        const char* absolute = ::getenv("VRTL_WIN_ABSOLUTE_MOUSE");
        const bool centred = absolute && absolute[0] == '1';
        _host_x = centred ? _cursor_x : -1;
        _host_y = centred ? _cursor_y : -1;
        _cursor_warped = false;
        const uint32_t pos = ((h / 2) << 16) | (w / 2);
        push_msg({_main_hwnd, 0x0200u /* WM_MOUSEMOVE */, 0, pos, tick_ms(), _cursor_x, _cursor_y, 0});
    }
    return kDdOk;
}

uint32_t Win::dx_dd_wait_vblank(Machine&, abi::x86::VmRegs&) {
    present_ddraw_primary();
    mix_dsound_audio();
    return kDdOk;
}

uint32_t Win::dx_dds_addref(Machine&, abi::x86::VmRegs& regs) {
    if (HandleObj* o = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDSurface); o && o->dds) {
        return ++o->dds->ref_count;
    }
    return 1u;
}

uint32_t Win::dx_dds_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    HandleObj* o = get_handle(h, HandleKind::kDSurface);
    if (!o || !o->dds) return 0u;
    if (o->dds->ref_count > 1u) return --o->dds->ref_count;
    if (o->legacy_com) (void)heap_free(o->legacy_com);
    d3d_on_surface_release(*o->dds);
    if (o->dds->pixel_va) (void)vm_free(o->dds->pixel_va);
    if (o->dds->com_va) (void)heap_free(o->dds->com_va);
    if (o->aux2) (void)heap_free(o->aux2);
    if (o->dds->back_handle) {
        const uint32_t bh = o->dds->back_handle;
        if (HandleObj* bo = get_handle(bh, HandleKind::kDSurface); bo && bo->dds) {
            if (bo->dds->ref_count > 1u) {
                --bo->dds->ref_count;
            } else {
                if (bo->legacy_com) (void)heap_free(bo->legacy_com);
                d3d_on_surface_release(*bo->dds);
                if (bo->dds->pixel_va) (void)vm_free(bo->dds->pixel_va);
                if (bo->dds->com_va) (void)heap_free(bo->dds->com_va);
                if (bo->aux2) (void)heap_free(bo->aux2);
                if (_d3d_rt_handle == bh) _d3d_rt_handle = 0;
                close_handle(bh);
            }
        }
    }
    if (_d3d_rt_handle == h) _d3d_rt_handle = 0;
    if (_dd_primary == h) _dd_primary = 0;
    close_handle(h);
    return 0u;
}

uint32_t Win::dx_dds_blt(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst_h   = com_object_handle(arg(regs, 0));
    const uint32_t dst_rc  = arg(regs, 1);
    const uint32_t src_com = arg(regs, 2);
    const uint32_t src_rc  = arg(regs, 3);
    const uint32_t flags   = arg(regs, 4);
    const uint32_t bltfx   = arg(regs, 5);

    HandleObj* dh = get_handle(dst_h, HandleKind::kDSurface);
    if (!dh || !dh->dds) return kDdErrInvalid;
    DDrawSurface& dst = *dh->dds;

    int32_t raw_dx0 = 0, raw_dy0 = 0, raw_dx1 = static_cast<int32_t>(dst.width), raw_dy1 = static_cast<int32_t>(dst.height);
    if (dst_rc) {
        raw_dx0 = static_cast<int32_t>(rd32(dst_rc + 0u));
        raw_dy0 = static_cast<int32_t>(rd32(dst_rc + 4u));
        raw_dx1 = static_cast<int32_t>(rd32(dst_rc + 8u));
        raw_dy1 = static_cast<int32_t>(rd32(dst_rc + 12u));
    }
    const int64_t raw_dw64 = static_cast<int64_t>(raw_dx1) - raw_dx0;
    const int64_t raw_dh64 = static_cast<int64_t>(raw_dy1) - raw_dy0;
    if (raw_dw64 <= 0 || raw_dh64 <= 0 || raw_dw64 > 65536 || raw_dh64 > 65536) return kDdOk;
    const int32_t raw_dw = static_cast<int32_t>(raw_dw64), raw_dhh = static_cast<int32_t>(raw_dh64);

    const uint64_t d_total = static_cast<uint64_t>(dst.pitch) * dst.height;
    if (d_total == 0 || d_total > _arena_size || d_total > 0xFFFFF000ull) return kDdErrGeneric;
    uint8_t* dp = gptr(dst.pixel_va, static_cast<uint32_t>(d_total));
    if (!dp) return kDdErrGeneric;
    const uint32_t bpp_bytes = dst.bpp / 8u;

    if ((dst.caps & 0x20000u) && (flags & (0x02000000u | kDdbltColorFill))) {
        legacy_clear_depth();
        return kDdOk;
    }
    if ((flags & kDdbltColorFill) && bltfx) {
        int32_t dx0 = raw_dx0 < 0 ? 0 : raw_dx0;
        int32_t dy0 = raw_dy0 < 0 ? 0 : raw_dy0;
        int32_t dx1 = raw_dx1 > static_cast<int32_t>(dst.width) ? static_cast<int32_t>(dst.width) : raw_dx1;
        int32_t dy1 = raw_dy1 > static_cast<int32_t>(dst.height) ? static_cast<int32_t>(dst.height) : raw_dy1;
        if (dx1 <= dx0 || dy1 <= dy0) return kDdOk;
        const int32_t dw = dx1 - dx0;
        // DDBLTFX::dwFillColor is at offset 80
        const uint32_t color = rd32(bltfx + 80u);
        if (bpp_bytes == 1u) {
            for (int32_t y = dy0; y < dy1; ++y) {
                memset(dp + static_cast<size_t>(y) * dst.pitch + static_cast<size_t>(dx0),
                       static_cast<int>(color & 0xFFu), static_cast<size_t>(dw));
            }
        } else if (bpp_bytes == 2u) {
            const uint16_t c16 = static_cast<uint16_t>(color);
            const uint64_t c64 = uint64_t{c16} | (uint64_t{c16} << 16) | (uint64_t{c16} << 32) | (uint64_t{c16} << 48);
            for (int32_t y = dy0; y < dy1; ++y) {
                uint8_t* row = dp + static_cast<size_t>(y) * dst.pitch + static_cast<size_t>(dx0) * 2u;
                int32_t x = 0;
                for (; x + 4 <= dw; x += 4) memcpy(row + static_cast<size_t>(x) * 2u, &c64, 8u);
                for (; x < dw; ++x) memcpy(row + static_cast<size_t>(x) * 2u, &c16, 2u);
            }
        } else if (bpp_bytes == 4u) {
            const uint64_t c64 = uint64_t{color} | (uint64_t{color} << 32);
            for (int32_t y = dy0; y < dy1; ++y) {
                uint8_t* row = dp + static_cast<size_t>(y) * dst.pitch + static_cast<size_t>(dx0) * 4u;
                int32_t x = 0;
                for (; x + 2 <= dw; x += 2) memcpy(row + static_cast<size_t>(x) * 4u, &c64, 8u);
                for (; x < dw; ++x) memcpy(row + static_cast<size_t>(x) * 4u, &color, 4u);
            }
        } else {
            const uint8_t b0 = static_cast<uint8_t>(color), b1 = static_cast<uint8_t>(color >> 8), b2 = static_cast<uint8_t>(color >> 16);
            for (int32_t y = dy0; y < dy1; ++y) {
                uint8_t* row = dp + static_cast<size_t>(y) * dst.pitch + static_cast<size_t>(dx0) * 3u;
                for (int32_t x = 0; x < dw; ++x) {
                    row[static_cast<size_t>(x) * 3u + 0u] = b0;
                    row[static_cast<size_t>(x) * 3u + 1u] = b1;
                    row[static_cast<size_t>(x) * 3u + 2u] = b2;
                }
            }
        }
        dst.dirty_bands |= dirty_band_bits(static_cast<uint32_t>(dy0), static_cast<uint32_t>(dy1), dst.height);
        if (dst_h == _dd_primary) present_ddraw_primary();
        return kDdOk;
    }

    HandleObj* sh = src_com ? get_handle(com_object_handle(src_com), HandleKind::kDSurface) : nullptr;
    if (!sh || !sh->dds) return kDdOk;
    const DDrawSurface& src = *sh->dds;
    const uint64_t s_total = static_cast<uint64_t>(src.pitch) * src.height;
    if (s_total == 0 || s_total > _arena_size || s_total > 0xFFFFF000ull) return kDdOk;
    const uint8_t* sp = gptr(src.pixel_va, static_cast<uint32_t>(s_total));
    if (!sp || src.bpp != dst.bpp) return kDdOk;

    int32_t sx0 = 0, sy0 = 0, sx1 = static_cast<int32_t>(src.width), sy1 = static_cast<int32_t>(src.height);
    if (src_rc) {
        sx0 = static_cast<int32_t>(rd32(src_rc + 0u));
        sy0 = static_cast<int32_t>(rd32(src_rc + 4u));
        sx1 = static_cast<int32_t>(rd32(src_rc + 8u));
        sy1 = static_cast<int32_t>(rd32(src_rc + 12u));
    }
    const int64_t sw64 = static_cast<int64_t>(sx1) - sx0;
    const int64_t sh64 = static_cast<int64_t>(sy1) - sy0;
    if (sw64 <= 0 || sh64 <= 0 || sw64 > 65536 || sh64 > 65536) return kDdOk;
    const int32_t sw = static_cast<int32_t>(sw64), shh = static_cast<int32_t>(sh64);
    const bool ckey = (flags & kDdbltKeySrc) != 0u && src.has_src_ckey;
    const uint32_t ck = src.color_key_src;

    // Fast 1:1 non-stretched path (with or without color-key, handles edge clipping & overlapping self-blits)
    if (sw == raw_dw && shh == raw_dhh) {
        int64_t cx0 = raw_dx0, cy0 = raw_dy0, csx = sx0, csy = sy0, cw = raw_dw, ch = raw_dhh;
        if (csx < 0) { cx0 -= csx; cw += csx; csx = 0; }
        if (csy < 0) { cy0 -= csy; ch += csy; csy = 0; }
        if (cx0 < 0) { csx -= cx0; cw += cx0; cx0 = 0; }
        if (cy0 < 0) { csy -= cy0; ch += cy0; cy0 = 0; }
        if (csx + cw > static_cast<int64_t>(src.width))  cw = static_cast<int64_t>(src.width) - csx;
        if (csy + ch > static_cast<int64_t>(src.height)) ch = static_cast<int64_t>(src.height) - csy;
        if (cx0 + cw > static_cast<int64_t>(dst.width))  cw = static_cast<int64_t>(dst.width) - cx0;
        if (cy0 + ch > static_cast<int64_t>(dst.height)) ch = static_cast<int64_t>(dst.height) - cy0;
        if (cw > 0 && ch > 0) {
            const int32_t w = static_cast<int32_t>(cw), h = static_cast<int32_t>(ch);
            const bool rev_y = (src.pixel_va == dst.pixel_va && cy0 > csy);
            const int32_t y_beg = rev_y ? (h - 1) : 0;
            const int32_t y_end = rev_y ? -1 : h;
            const int32_t y_step = rev_y ? -1 : 1;
            if (!ckey) {
                const size_t row_bytes = static_cast<size_t>(w) * bpp_bytes;
                for (int32_t y = y_beg; y != y_end; y += y_step) {
                    memmove(dp + static_cast<size_t>(cy0 + y) * dst.pitch + static_cast<size_t>(cx0) * bpp_bytes,
                            sp + static_cast<size_t>(csy + y) * src.pitch + static_cast<size_t>(csx) * bpp_bytes,
                            row_bytes);
                }
            } else if (bpp_bytes == 1u) {
                const uint8_t ck8 = static_cast<uint8_t>(ck);
                for (int32_t y = y_beg; y != y_end; y += y_step) {
                    blit_row_ckey8(dp + static_cast<size_t>(cy0 + y) * dst.pitch + static_cast<size_t>(cx0),
                                   sp + static_cast<size_t>(csy + y) * src.pitch + static_cast<size_t>(csx),
                                   w, ck8);
                }
            } else if (bpp_bytes == 2u) {
                const uint16_t ck16 = static_cast<uint16_t>(ck);
                for (int32_t y = y_beg; y != y_end; y += y_step) {
                    const uint8_t* srow = sp + static_cast<size_t>(csy + y) * src.pitch + static_cast<size_t>(csx) * 2u;
                    uint8_t* drow = dp + static_cast<size_t>(cy0 + y) * dst.pitch + static_cast<size_t>(cx0) * 2u;
                    for (int32_t x = 0; x < w; ++x) {
                        uint16_t px = 0;
                        memcpy(&px, srow + static_cast<size_t>(x) * 2u, 2u);
                        if (px != ck16) memcpy(drow + static_cast<size_t>(x) * 2u, &px, 2u);
                    }
                }
            } else if (bpp_bytes == 4u) {
                for (int32_t y = y_beg; y != y_end; y += y_step) {
                    const uint8_t* srow = sp + static_cast<size_t>(csy + y) * src.pitch + static_cast<size_t>(csx) * 4u;
                    uint8_t* drow = dp + static_cast<size_t>(cy0 + y) * dst.pitch + static_cast<size_t>(cx0) * 4u;
                    for (int32_t x = 0; x < w; ++x) {
                        uint32_t px = 0;
                        memcpy(&px, srow + static_cast<size_t>(x) * 4u, 4u);
                        if (px != ck) memcpy(drow + static_cast<size_t>(x) * 4u, &px, 4u);
                    }
                }
            } else {
                const uint32_t ck24 = ck & 0x00FFFFFFu;
                for (int32_t y = y_beg; y != y_end; y += y_step) {
                    const uint8_t* srow = sp + static_cast<size_t>(csy + y) * src.pitch + static_cast<size_t>(csx) * 3u;
                    uint8_t* drow = dp + static_cast<size_t>(cy0 + y) * dst.pitch + static_cast<size_t>(cx0) * 3u;
                    for (int32_t x = 0; x < w; ++x) {
                        uint32_t px = 0;
                        memcpy(&px, srow + static_cast<size_t>(x) * 3u, 3u);
                        if (px != ck24) memcpy(drow + static_cast<size_t>(x) * 3u, &px, 3u);
                    }
                }
            }
            dst.dirty_bands |= dirty_band_bits(static_cast<uint32_t>(cy0), static_cast<uint32_t>(cy0 + h), dst.height);
        }
        dst.gl_tex_dirty = true;
        if (_d3d_scene_rendered && (dst_h == _d3d_rt_handle || dst_h == _dd_primary)) {
            d3d_on_ddraw_blt(dst_h, com_object_handle(src_com), raw_dx0, raw_dy0, raw_dw, raw_dhh, sx0, sy0, sw, shh, ckey);
        }
        if (dst_h == _dd_primary && !_d3d_scene_rendered) present_ddraw_primary();
        return kDdOk;
    }

    const uint64_t step_x = (static_cast<uint64_t>(static_cast<uint32_t>(sw)) << 16) / static_cast<uint32_t>(raw_dw);
    const uint64_t step_y = (static_cast<uint64_t>(static_cast<uint32_t>(shh)) << 16) / static_cast<uint32_t>(raw_dhh);
    const int64_t y_start = raw_dy0 < 0 ? -static_cast<int64_t>(raw_dy0) : 0;
    const int64_t y_end = (static_cast<int64_t>(raw_dy0) + raw_dhh > static_cast<int64_t>(dst.height))
                              ? (static_cast<int64_t>(dst.height) - raw_dy0) : static_cast<int64_t>(raw_dhh);
    const int64_t x_start = raw_dx0 < 0 ? -static_cast<int64_t>(raw_dx0) : 0;
    const int64_t x_end = (static_cast<int64_t>(raw_dx0) + raw_dw > static_cast<int64_t>(dst.width))
                              ? (static_cast<int64_t>(dst.width) - raw_dx0) : static_cast<int64_t>(raw_dw);
    if (x_start >= x_end || y_start >= y_end) return kDdOk;

    const bool fast_row = (sw == raw_dw && !ckey && static_cast<int64_t>(sx0) + x_start >= 0 &&
                           static_cast<int64_t>(sx0) + x_end <= static_cast<int64_t>(src.width));

    uint64_t acc_y = static_cast<uint64_t>(y_start) * step_y;
    for (int64_t y = y_start; y < y_end; ++y, acc_y += step_y) {
        const int64_t sy = static_cast<int64_t>(sy0) + static_cast<int64_t>(acc_y >> 16);
        if (sy < 0 || sy >= static_cast<int64_t>(src.height)) continue;
        const uint8_t* srow = sp + static_cast<size_t>(sy) * src.pitch;
        uint8_t* drow = dp + static_cast<size_t>(static_cast<int64_t>(raw_dy0) + y) * dst.pitch;
        if (fast_row) {
            memmove(drow + static_cast<size_t>(static_cast<int64_t>(raw_dx0) + x_start) * bpp_bytes,
                    srow + static_cast<size_t>(static_cast<int64_t>(sx0) + x_start) * bpp_bytes,
                    static_cast<size_t>(x_end - x_start) * bpp_bytes);
            continue;
        }
        uint64_t acc_x = static_cast<uint64_t>(x_start) * step_x;
        if (bpp_bytes == 1u) {
            const uint8_t ck8 = static_cast<uint8_t>(ck);
            for (int64_t x = x_start; x < x_end; ++x, acc_x += step_x) {
                const int64_t sx = static_cast<int64_t>(sx0) + static_cast<int64_t>(acc_x >> 16);
                if (sx < 0 || sx >= static_cast<int64_t>(src.width)) continue;
                const uint8_t px = srow[sx];
                if (ckey && px == ck8) continue;
                drow[static_cast<size_t>(static_cast<int64_t>(raw_dx0) + x)] = px;
            }
        } else if (bpp_bytes == 2u) {
            const uint16_t ck16 = static_cast<uint16_t>(ck);
            for (int64_t x = x_start; x < x_end; ++x, acc_x += step_x) {
                const int64_t sx = static_cast<int64_t>(sx0) + static_cast<int64_t>(acc_x >> 16);
                if (sx < 0 || sx >= static_cast<int64_t>(src.width)) continue;
                uint16_t px = 0;
                memcpy(&px, srow + static_cast<size_t>(sx) * 2u, 2u);
                if (ckey && px == ck16) continue;
                memcpy(drow + static_cast<size_t>(static_cast<int64_t>(raw_dx0) + x) * 2u, &px, 2u);
            }
        } else if (bpp_bytes == 4u) {
            for (int64_t x = x_start; x < x_end; ++x, acc_x += step_x) {
                const int64_t sx = static_cast<int64_t>(sx0) + static_cast<int64_t>(acc_x >> 16);
                if (sx < 0 || sx >= static_cast<int64_t>(src.width)) continue;
                uint32_t px = 0;
                memcpy(&px, srow + static_cast<size_t>(sx) * 4u, 4u);
                if (ckey && px == ck) continue;
                memcpy(drow + static_cast<size_t>(static_cast<int64_t>(raw_dx0) + x) * 4u, &px, 4u);
            }
        } else {
            for (int64_t x = x_start; x < x_end; ++x, acc_x += step_x) {
                const int64_t sx = static_cast<int64_t>(sx0) + static_cast<int64_t>(acc_x >> 16);
                if (sx < 0 || sx >= static_cast<int64_t>(src.width)) continue;
                uint32_t px = 0;
                memcpy(&px, srow + static_cast<size_t>(sx) * 3u, 3u);
                if (ckey && px == (ck & 0x00FFFFFFu)) continue;
                memcpy(drow + static_cast<size_t>(static_cast<int64_t>(raw_dx0) + x) * 3u, &px, 3u);
            }
        }
    }
    dst.dirty_bands |= dirty_band_bits(static_cast<uint32_t>(static_cast<int64_t>(raw_dy0) + y_start),
                                       static_cast<uint32_t>(static_cast<int64_t>(raw_dy0) + y_end), dst.height);
    dst.gl_tex_dirty = true;
    if (_d3d_scene_rendered && (dst_h == _d3d_rt_handle || dst_h == _dd_primary)) {
        d3d_on_ddraw_blt(dst_h, com_object_handle(src_com), raw_dx0, raw_dy0, raw_dw, raw_dhh, sx0, sy0, sw, shh, ckey);
    }
    if (dst_h == _dd_primary && !_d3d_scene_rendered) present_ddraw_primary();
    return kDdOk;
}

uint32_t Win::dx_dds_blt_fast(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dst_h   = com_object_handle(arg(regs, 0));
    int32_t        dx      = static_cast<int32_t>(arg(regs, 1));
    int32_t        dy      = static_cast<int32_t>(arg(regs, 2));
    const uint32_t src_com = arg(regs, 3);
    const uint32_t src_rc  = arg(regs, 4);
    const uint32_t trans   = arg(regs, 5);

    HandleObj* dh = get_handle(dst_h, HandleKind::kDSurface);
    HandleObj* sh = src_com ? get_handle(com_object_handle(src_com), HandleKind::kDSurface) : nullptr;
    if (!dh || !dh->dds || !sh || !sh->dds) return kDdErrInvalid;
    DDrawSurface& dst = *dh->dds;
    const DDrawSurface& src = *sh->dds;
    if (dst.bpp != src.bpp) return kDdOk;
    const uint64_t d_total = static_cast<uint64_t>(dst.pitch) * dst.height;
    const uint64_t s_total = static_cast<uint64_t>(src.pitch) * src.height;
    if (d_total > _arena_size || s_total > _arena_size) return kDdErrGeneric;
    uint8_t* dp = gptr(dst.pixel_va, static_cast<uint32_t>(d_total));
    const uint8_t* sp = gptr(src.pixel_va, static_cast<uint32_t>(s_total));
    if (!dp || !sp) return kDdErrGeneric;

    int32_t sx0 = 0, sy0 = 0, sx1 = static_cast<int32_t>(src.width), sy1 = static_cast<int32_t>(src.height);
    if (src_rc) {
        sx0 = static_cast<int32_t>(rd32(src_rc + 0u));
        sy0 = static_cast<int32_t>(rd32(src_rc + 4u));
        sx1 = static_cast<int32_t>(rd32(src_rc + 8u));
        sy1 = static_cast<int32_t>(rd32(src_rc + 12u));
    }
    int64_t cx0 = dx, cy0 = dy, csx = sx0, csy = sy0;
    int64_t cw = static_cast<int64_t>(sx1) - sx0, ch = static_cast<int64_t>(sy1) - sy0;
    if (cw <= 0 || ch <= 0) return kDdOk;

    // Pre-clip against source and destination bounds in 64-bit arithmetic
    if (csx < 0) { cx0 -= csx; cw += csx; csx = 0; }
    if (csy < 0) { cy0 -= csy; ch += csy; csy = 0; }
    if (cx0 < 0) { csx -= cx0; cw += cx0; cx0 = 0; }
    if (cy0 < 0) { csy -= cy0; ch += cy0; cy0 = 0; }
    if (csx + cw > static_cast<int64_t>(src.width))  cw = static_cast<int64_t>(src.width) - csx;
    if (csy + ch > static_cast<int64_t>(src.height)) ch = static_cast<int64_t>(src.height) - csy;
    if (cx0 + cw > static_cast<int64_t>(dst.width))  cw = static_cast<int64_t>(dst.width) - cx0;
    if (cy0 + ch > static_cast<int64_t>(dst.height)) ch = static_cast<int64_t>(dst.height) - cy0;
    if (cw <= 0 || ch <= 0) return kDdOk;
    dx = static_cast<int32_t>(cx0);
    dy = static_cast<int32_t>(cy0);
    sx0 = static_cast<int32_t>(csx);
    sy0 = static_cast<int32_t>(csy);
    const int32_t w = static_cast<int32_t>(cw), h = static_cast<int32_t>(ch);

    const size_t bpp_bytes = dst.bpp / 8u;
    const bool ckey = (trans & kDdbltFastSrcColorKey) != 0u && src.has_src_ckey;
    const uint32_t ck = src.color_key_src;

    const bool rev_y = (src.pixel_va == dst.pixel_va && dy > sy0);
    const int32_t y_beg = rev_y ? (h - 1) : 0;
    const int32_t y_end = rev_y ? -1 : h;
    const int32_t y_step = rev_y ? -1 : 1;

    if (!ckey) {
        const size_t row_bytes = static_cast<size_t>(w) * bpp_bytes;
        for (int32_t y = y_beg; y != y_end; y += y_step) {
            const uint8_t* srow = sp + static_cast<size_t>(sy0 + y) * src.pitch + static_cast<size_t>(sx0) * bpp_bytes;
            uint8_t* drow = dp + static_cast<size_t>(dy + y) * dst.pitch + static_cast<size_t>(dx) * bpp_bytes;
            memmove(drow, srow, row_bytes);
        }
    } else if (bpp_bytes == 1u) {
        const uint8_t ck8 = static_cast<uint8_t>(ck);
        for (int32_t y = y_beg; y != y_end; y += y_step) {
            const uint8_t* srow = sp + static_cast<size_t>(sy0 + y) * src.pitch + static_cast<size_t>(sx0);
            uint8_t* drow = dp + static_cast<size_t>(dy + y) * dst.pitch + static_cast<size_t>(dx);
            blit_row_ckey8(drow, srow, w, ck8);
        }
    } else if (bpp_bytes == 2u) {
        const uint16_t ck16 = static_cast<uint16_t>(ck);
        for (int32_t y = y_beg; y != y_end; y += y_step) {
            const uint8_t* srow = sp + static_cast<size_t>(sy0 + y) * src.pitch + static_cast<size_t>(sx0) * 2u;
            uint8_t* drow = dp + static_cast<size_t>(dy + y) * dst.pitch + static_cast<size_t>(dx) * 2u;
            for (int32_t x = 0; x < w; ++x) {
                uint16_t px = 0;
                memcpy(&px, srow + static_cast<size_t>(x) * 2u, 2u);
                if (px != ck16) memcpy(drow + static_cast<size_t>(x) * 2u, &px, 2u);
            }
        }
    } else if (bpp_bytes == 4u) {
        for (int32_t y = y_beg; y != y_end; y += y_step) {
            const uint8_t* srow = sp + static_cast<size_t>(sy0 + y) * src.pitch + static_cast<size_t>(sx0) * 4u;
            uint8_t* drow = dp + static_cast<size_t>(dy + y) * dst.pitch + static_cast<size_t>(dx) * 4u;
            for (int32_t x = 0; x < w; ++x) {
                uint32_t px = 0;
                memcpy(&px, srow + static_cast<size_t>(x) * 4u, 4u);
                if (px != ck) memcpy(drow + static_cast<size_t>(x) * 4u, &px, 4u);
            }
        }
    } else {
        const uint32_t ck24 = ck & 0x00FFFFFFu;
        for (int32_t y = y_beg; y != y_end; y += y_step) {
            const uint8_t* srow = sp + static_cast<size_t>(sy0 + y) * src.pitch + static_cast<size_t>(sx0) * 3u;
            uint8_t* drow = dp + static_cast<size_t>(dy + y) * dst.pitch + static_cast<size_t>(dx) * 3u;
            for (int32_t x = 0; x < w; ++x) {
                uint32_t px = 0;
                memcpy(&px, srow + static_cast<size_t>(x) * 3u, 3u);
                if (px != ck24) memcpy(drow + static_cast<size_t>(x) * 3u, &px, 3u);
            }
        }
    }
    dst.dirty_bands |= dirty_band_bits(static_cast<uint32_t>(dy), static_cast<uint32_t>(dy + h), dst.height);
    dst.gl_tex_dirty = true;
    if (_d3d_scene_rendered && (dst_h == _d3d_rt_handle || dst_h == _dd_primary)) {
        d3d_on_ddraw_blt(dst_h, com_object_handle(src_com), dx, dy, w, h, sx0, sy0, w, h, ckey);
    }
    if (dst_h == _dd_primary && !_d3d_scene_rendered) present_ddraw_primary();
    return kDdOk;
}

uint32_t Win::dx_dds_flip(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    HandleObj* o = get_handle(h, HandleKind::kDSurface);
    if (!o || !o->dds) return kDdErrInvalid;
    if (d3d_on_ddraw_flip()) {
        pump_window_events();
        mix_dsound_audio();
        return kDdOk;
    }
    if (o->dds->back_handle) {
        if (HandleObj* bo = get_handle(o->dds->back_handle, HandleKind::kDSurface); bo && bo->dds) {
            const uint32_t tmp = o->dds->pixel_va;
            o->dds->pixel_va = bo->dds->pixel_va;
            bo->dds->pixel_va = tmp;
        }
    }
    o->dds->dirty_bands = ~0ull;
    present_ddraw_primary();
    pump_window_events();
    mix_dsound_audio();
    return kDdOk;
}

uint32_t Win::dx_dds_get_attached(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h   = com_object_handle(arg(regs, 0));
    const uint32_t pp  = arg(regs, 2);
    if (!pp) return kDdErrInvalid;
    HandleObj* o = get_handle(h, HandleKind::kDSurface);
    if (!o || !o->dds || !o->dds->back_handle) return kDdErrNotFound;
    HandleObj* bo = get_handle(o->dds->back_handle, HandleKind::kDSurface);
    if (!bo || !bo->dds) return kDdErrNotFound;
    ++bo->dds->ref_count;
    wr32(pp, bo->dds->com_va);
    return kDdOk;
}

uint32_t Win::dx_dds_get_caps(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h  = com_object_handle(arg(regs, 0));
    const uint32_t pc = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kDSurface);
    if (!o || !o->dds || !pc) return kDdErrInvalid;
    wr32(pc, o->dds->caps);
    return kDdOk;
}

uint32_t Win::dx_dds_get_dc(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h   = com_object_handle(arg(regs, 0));
    const uint32_t pdc = arg(regs, 1);
    if (!pdc) return kDdErrInvalid;
    HandleObj* so = get_handle(h, HandleKind::kDSurface);
    if (!so || !so->dds || !so->dds->pixel_va) return kDdErrInvalid;

    auto dib = std::make_unique<GdiBitmap>();
    dib->bits_va = so->dds->pixel_va;
    dib->width = so->dds->width;
    dib->height = so->dds->height;
    dib->bpp = so->dds->bpp;
    dib->pitch = so->dds->pitch;
    dib->top_down = true;
    dib->owns_bits = false;
    const uint32_t pal_h = so->dds->palette_handle ? so->dds->palette_handle : _dd_palette;
    if (HandleObj* ph = pal_h ? get_handle(pal_h, HandleKind::kDPalette) : nullptr; ph && ph->ddp) {
        memcpy(dib->palette, ph->ddp->entries, sizeof(dib->palette));
    } else {
        memcpy(dib->palette, _gdi_palette, sizeof(dib->palette));
    }

    HandleObj bobj;
    bobj.kind = HandleKind::kBitmap;
    bobj.aux0 = so->dds->pixel_va;
    bobj.aux1 = so->dds->width;
    bobj.aux2 = so->dds->height;
    bobj.dib = std::move(dib);
    const uint32_t bh = alloc_handle(std::move(bobj));
    if (!bh) return kDdErrOutOfMem;

    HandleObj obj;
    obj.kind = HandleKind::kDc;
    obj.aux0 = h;
    obj.aux1 = bh;
    obj.temp_bmp = bh;
    const uint32_t dc = alloc_handle(std::move(obj));
    if (!dc) {
        close_handle(bh);
        return kDdErrOutOfMem;
    }
    wr32(pdc, dc);
    return kDdOk;
}

uint32_t Win::dx_dds_release_dc(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h  = com_object_handle(arg(regs, 0));
    const uint32_t dc = arg(regs, 1);
    if (HandleObj* dco = get_handle(dc, HandleKind::kDc); dco && dco->temp_bmp) {
        close_handle(dco->temp_bmp);
        dco->temp_bmp = 0;
    }
    close_handle(dc);
    if (HandleObj* so = get_handle(h, HandleKind::kDSurface); so && so->dds) so->dds->dirty_bands = ~0ull;
    if (h == _dd_primary) present_ddraw_primary();
    return kDdOk;
}

uint32_t Win::dx_dds_get_desc(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h       = com_object_handle(arg(regs, 0));
    const uint32_t desc_va = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kDSurface);
    if (!o || !o->dds || !desc_va) return kDdErrInvalid;
    write_surface_desc(*this, desc_va, *o->dds, false);
    return kDdOk;
}

uint32_t Win::dx_dds_get_palette(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h      = com_object_handle(arg(regs, 0));
    const uint32_t pp_pal = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kDSurface);
    if (!o || !o->dds || !pp_pal) return kDdErrInvalid;
    if (!o->dds->palette_handle) {
        wr32(pp_pal, 0u);
        return 0x887601CAu; // DDERR_NOPALETTEATTACHED
    }
    HandleObj* po = get_handle(o->dds->palette_handle, HandleKind::kDPalette);
    if (!po || !po->ddp) {
        wr32(pp_pal, 0u);
        return 0x887601CAu;
    }
    ++po->ddp->ref_count;
    wr32(pp_pal, po->ddp->com_va);
    return kDdOk;
}

uint32_t Win::dx_dds_get_pixel_format(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h     = com_object_handle(arg(regs, 0));
    const uint32_t pf_va = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kDSurface);
    if (!o || !o->dds || !pf_va || !gptr(pf_va, 32u)) return kDdErrInvalid;
    write_pixel_format(*this, pf_va, o->dds->bpp, o->dds.get());
    return kDdOk;
}

uint32_t Win::dx_dds_is_lost(Machine&, abi::x86::VmRegs&) { return kDdOk; }
uint32_t Win::dx_dds_restore(Machine&, abi::x86::VmRegs&) { return kDdOk; }

uint32_t Win::dx_dds_lock(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h       = com_object_handle(arg(regs, 0));
    const uint32_t rect_va = arg(regs, 1);
    const uint32_t desc_va = arg(regs, 2);
    HandleObj* o = get_handle(h, HandleKind::kDSurface);
    if (!o || !o->dds || !desc_va) return kDdErrInvalid;
    DDrawSurface& s = *o->dds;
    s.locked = true;
    s.lock_y0 = 0u;
    s.lock_y1 = s.height;
    write_surface_desc(*this, desc_va, s, true);
    if (rect_va) {
        const uint32_t rx = rd32(rect_va + 0u);
        const uint32_t ry = rd32(rect_va + 4u);
        const uint32_t ry1 = rd32(rect_va + 12u);
        if (rx < s.width && ry < s.height) {
            wr32(desc_va + 36u, s.pixel_va + ry * s.pitch + rx * (s.bpp / 8u));
        }
        if (ry < s.height) {
            s.lock_y0 = ry;
            s.lock_y1 = (ry1 > ry && ry1 <= s.height) ? ry1 : s.height;
        }
    }
    return kDdOk;
}

uint32_t Win::dx_dds_unlock(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    HandleObj* o = get_handle(h, HandleKind::kDSurface);
    if (!o || !o->dds) return kDdErrInvalid;
    o->dds->locked = false;
    o->dds->gl_tex_dirty = true;
    o->dds->dirty_bands |= dirty_band_bits(o->dds->lock_y0, o->dds->lock_y1, o->dds->height);
    if (h == _dd_primary && !_d3d_scene_rendered) {
        present_ddraw_primary();
        pump_window_events();
        mix_dsound_audio();
    }
    return kDdOk;
}

uint32_t Win::dx_dds_set_clipper(Machine&, abi::x86::VmRegs&) { return kDdOk; }

uint32_t Win::dx_dds_set_color_key(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h    = com_object_handle(arg(regs, 0));
    const uint32_t ckva = arg(regs, 2);
    HandleObj* o = get_handle(h, HandleKind::kDSurface);
    if (!o || !o->dds) return kDdErrInvalid;
    if (ckva) {
        o->dds->color_key_src = rd32(ckva);
        o->dds->has_src_ckey = true;
    } else {
        o->dds->has_src_ckey = false;
    }
    o->dds->gl_tex_dirty = true;
    return kDdOk;
}

uint32_t Win::dx_dds_set_palette(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h      = com_object_handle(arg(regs, 0));
    const uint32_t palcom = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kDSurface);
    if (!o || !o->dds) return kDdErrInvalid;
    const uint32_t ph = palcom ? com_object_handle(palcom) : 0u;
    o->dds->palette_handle = ph;
    o->dds->gl_tex_dirty = true;
    o->dds->dirty_bands = ~0ull;
    if (h == _dd_primary && ph) {
        _dd_palette = ph;
        present_ddraw_primary();
    }
    return kDdOk;
}

uint32_t Win::dx_ddp_addref(Machine&, abi::x86::VmRegs& regs) {
    if (HandleObj* o = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDPalette); o && o->ddp) {
        return ++o->ddp->ref_count;
    }
    return 1u;
}

uint32_t Win::dx_ddp_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    HandleObj* o = get_handle(h, HandleKind::kDPalette);
    if (!o || !o->ddp) return 0u;
    if (o->ddp->ref_count > 1u) return --o->ddp->ref_count;
    if (o->ddp->com_va) (void)heap_free(o->ddp->com_va);
    if (_dd_palette == h) _dd_palette = 0;
    close_handle(h);
    return 0u;
}

uint32_t Win::dx_ddp_get_entries(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h     = com_object_handle(arg(regs, 0));
    const uint32_t start = arg(regs, 2);
    const uint32_t count = arg(regs, 3);
    const uint32_t out   = arg(regs, 4);
    HandleObj* o = get_handle(h, HandleKind::kDPalette);
    if (!o || !o->ddp || !out || start >= 256u) return kDdErrInvalid;
    for (uint32_t i = 0; i < count && start + i < 256u; ++i) {
        const uint32_t rgb = o->ddp->entries[start + i];
        wr8(out + i * 4u + 0u, static_cast<uint8_t>((rgb >> 16) & 0xFFu));
        wr8(out + i * 4u + 1u, static_cast<uint8_t>((rgb >> 8) & 0xFFu));
        wr8(out + i * 4u + 2u, static_cast<uint8_t>(rgb & 0xFFu));
        wr8(out + i * 4u + 3u, 0u);
    }
    return kDdOk;
}

uint32_t Win::dx_ddp_set_entries(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h     = com_object_handle(arg(regs, 0));
    const uint32_t start = arg(regs, 2);
    const uint32_t count = arg(regs, 3);
    const uint32_t in    = arg(regs, 4);
    HandleObj* o = get_handle(h, HandleKind::kDPalette);
    if (!o || !o->ddp || !in || start >= 256u) return kDdErrInvalid;
    for (uint32_t i = 0; i < count && start + i < 256u; ++i) {
        const uint32_t r = rd8(in + i * 4u + 0u);
        const uint32_t g = rd8(in + i * 4u + 1u);
        const uint32_t b = rd8(in + i * 4u + 2u);
        o->ddp->entries[start + i] = (r << 16) | (g << 8) | b;
    }
    if (h == _dd_palette) {
        if (HandleObj* po = _dd_primary ? get_handle(_dd_primary, HandleKind::kDSurface) : nullptr; po && po->dds) {
            po->dds->dirty_bands = ~0ull;
        }
        present_ddraw_primary();
    }
    return kDdOk;
}

uint32_t Win::dx_ddc_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    if (HandleObj* o = get_handle(h, HandleKind::kDClipper)) {
        if (o->aux0 > 1u) return --o->aux0;
        if (o->aux2) (void)heap_free(o->aux2);
        close_handle(h);
    }
    return 0u;
}

uint32_t Win::dx_ddc_set_hwnd(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h    = com_object_handle(arg(regs, 0));
    const uint32_t hwnd = arg(regs, 2);
    if (HandleObj* o = get_handle(h, HandleKind::kDClipper)) o->aux1 = hwnd;
    return kDdOk;
}

// ============================================================================
// DirectSound COM implementation
// ============================================================================

uint32_t Win::dx_dsound_create(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t pp_ds = arg(regs, 1);
    if (!pp_ds) return kDdErrInvalid;
    HandleObj obj;
    obj.kind = HandleKind::kDSound;
    obj.aux0 = 1u;
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) return kDdErrOutOfMem;
    const uint32_t com_va = alloc_com_object(*this, _vt_dsound, h);
    if (!com_va) {
        close_handle(h);
        return kDdErrOutOfMem;
    }
    if (HandleObj* o = get_handle(h, HandleKind::kDSound)) o->aux2 = com_va;
    wr32(pp_ds, com_va);
    return kDdOk;
}

uint32_t Win::dx_ds_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    if (HandleObj* o = get_handle(h, HandleKind::kDSound)) {
        if (o->aux0 > 1u) return --o->aux0;
        if (o->aux2) (void)heap_free(o->aux2);
        close_handle(h);
    }
    return 0u;
}

uint32_t Win::dx_ds_create_buf(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t desc_va = arg(regs, 1);
    const uint32_t pp_buf  = arg(regs, 2);
    if (!desc_va || !pp_buf) return kDdErrInvalid;

    // DSBUFFERDESC: +0 dwSize, +4 dwFlags, +8 dwBufferBytes, +12 dwReserved, +16 lpwfxFormat
    const uint32_t flags = rd32(desc_va + 4u);
    uint32_t bytes = rd32(desc_va + 8u);
    const uint32_t wfx_va = rd32(desc_va + 16u);
    const bool primary = (flags & kDsbcapsPrimary) != 0u;

    auto buf = std::make_unique<DSoundBuffer>();
    buf->primary = primary;
    buf->ctrl3d = (flags & 0x10u /* DSBCAPS_CTRL3D */) != 0;
    if (buf->ctrl3d && !primary) {
        // DS3DBUFFER defaults: omnidirectional, min 1, max 1e9, normal mode.
        const uint32_t source[16] = {64, 0,0,0, 0,0,0, 360,360, 0,0,0x3f800000,
                                     0, 0x3f800000, 0x4e6e6b28, 0};
        memcpy(buf->spatial, source, sizeof(source));
    }
    if (wfx_va) {
        // WAVEFORMATEX: +2 nChannels, +4 nSamplesPerSec, +14 wBitsPerSample
        const uint16_t ch   = rd16(wfx_va + 2u);
        const uint32_t rate = rd32(wfx_va + 4u);
        const uint16_t bits = rd16(wfx_va + 14u);
        if (ch == 1u || ch == 2u) buf->channels = ch;
        if (rate >= 4000u && rate <= 96000u) buf->rate = rate;
        if (bits == 8u || bits == 16u) buf->bits = bits;
    }
    buf->original_rate = buf->rate;
    if (primary && bytes == 0) bytes = 32768u;
    if (bytes > 16u * 1024u * 1024u) return kDdErrOutOfMem;
    if (bytes > 0) {
        const uint32_t data_va = vm_alloc(0, bytes);
        if (!data_va) return kDdErrOutOfMem;
        buf->data_va = data_va;
        buf->size = bytes;
    }

    const uint32_t alloc_va = buf->data_va;
    HandleObj obj;
    obj.kind = HandleKind::kDSBuffer;
    obj.dsb = std::move(buf);
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) {
        if (alloc_va) (void)vm_free(alloc_va);
        return kDdErrOutOfMem;
    }
    const uint32_t com_va = alloc_com_object(*this, _vt_dsbuffer, h);
    if (!com_va) {
        if (alloc_va) (void)vm_free(alloc_va);
        close_handle(h);
        return kDdErrOutOfMem;
    }
    HandleObj* dh = get_handle(h, HandleKind::kDSBuffer);
    if (!dh || !dh->dsb) {
        if (alloc_va) (void)vm_free(alloc_va);
        close_handle(h);
        return kDdErrOutOfMem;
    }
    dh->dsb->com_va = com_va;
    _dsb_handles.push_back(h);
    {
        Guard guard(_dsound_mutex);
        _dsb_list.push_back(dh->dsb.get());
    }
    wr32(pp_buf, com_va);
    return kDdOk;
}

uint32_t Win::dx_ds_dup_buf(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t orig_com = arg(regs, 1);
    const uint32_t pp_dup   = arg(regs, 2);
    if (!orig_com || !pp_dup) return kDdErrInvalid;
    HandleObj* orig_h = get_handle(com_object_handle(orig_com), HandleKind::kDSBuffer);
    if (!orig_h || !orig_h->dsb || orig_h->dsb->primary) return kDdErrInvalid;
    const DSoundBuffer& src = *orig_h->dsb;

    auto buf = std::make_unique<DSoundBuffer>();
    buf->size = src.size;
    buf->rate = src.rate;
    buf->channels = src.channels;
    buf->bits = src.bits;
    buf->volume_mb = src.volume_mb;
    buf->pan_mb = src.pan_mb;
    buf->primary = false;
    buf->ctrl3d = src.ctrl3d;
    buf->original_rate = src.original_rate;
    memcpy(buf->spatial, src.spatial, sizeof(buf->spatial));
    if (src.size > 0 && src.data_va) {
        const uint32_t data_va = vm_alloc(0, src.size);
        if (!data_va) return kDdErrOutOfMem;
        const uint8_t* sp = gptr(src.data_va, src.size);
        uint8_t* dp = gptr(data_va, src.size);
        if (sp && dp) memcpy(dp, sp, src.size);
        buf->data_va = data_va;
    }

    HandleObj obj;
    obj.kind = HandleKind::kDSBuffer;
    obj.dsb = std::move(buf);
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) {
        if (obj.dsb && obj.dsb->data_va) (void)vm_free(obj.dsb->data_va);
        return kDdErrOutOfMem;
    }
    const uint32_t com_va = alloc_com_object(*this, _vt_dsbuffer, h);
    if (!com_va) {
        if (HandleObj* dh = get_handle(h, HandleKind::kDSBuffer); dh && dh->dsb && dh->dsb->data_va) {
            (void)vm_free(dh->dsb->data_va);
        }
        close_handle(h);
        return kDdErrOutOfMem;
    }
    HandleObj* dup_h = get_handle(h, HandleKind::kDSBuffer);
    dup_h->dsb->com_va = com_va;
    _dsb_handles.push_back(h);
    {
        Guard guard(_dsound_mutex);
        _dsb_list.push_back(dup_h->dsb.get());
    }
    wr32(pp_dup, com_va);
    return kDdOk;
}

uint32_t Win::dx_ds_get_caps(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t caps_va = arg(regs, 1);
    if (!caps_va) return kDdErrInvalid;
    const uint32_t sz = rd32(caps_va);
    if (sz >= 40u) {
        wr32(caps_va + 4u, 0x00000F1Fu); // DSCAPS_PRIMARYMONO|STEREO|8BIT|16BIT|SECONDARY...
        wr32(caps_va + 8u, 8000u);
        wr32(caps_va + 12u, 44100u);
        wr32(caps_va + 16u, 1u);
        wr32(caps_va + 20u, 32u);
    }
    return kDdOk;
}

uint32_t Win::dx_ds_set_coop(Machine&, abi::x86::VmRegs&) { return kDdOk; }

uint32_t Win::dx_dsb_addref(Machine&, abi::x86::VmRegs& regs) {
    if (HandleObj* o = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDSBuffer); o && o->dsb) {
        return ++o->dsb->ref_count;
    }
    return 1u;
}

uint32_t Win::dx_dsb_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    HandleObj* o = get_handle(h, HandleKind::kDSBuffer);
    if (!o || !o->dsb) return 0u;
    if (o->dsb->ref_count > 1u) return --o->dsb->ref_count;
    {
        Guard guard(_dsound_mutex);
        set_dsb_playing(*o->dsb, false);
        DSoundBuffer* const target = o->dsb.get();
        for (size_t i = 0; i < _dsb_list.size(); ++i) {
            if (_dsb_list[i] == target) {
                _dsb_list[i] = _dsb_list.back();
                _dsb_list.pop_back();
                break;
            }
        }
    }
    if (o->dsb->data_va) (void)vm_free(o->dsb->data_va);
    if (o->dsb->spatial_va) (void)heap_free(o->dsb->spatial_va);
    if (o->dsb->com_va) (void)heap_free(o->dsb->com_va);
    for (size_t i = 0; i < _dsb_handles.size(); ++i) {
        if (_dsb_handles[i] == h) {
            _dsb_handles[i] = _dsb_handles.back();
            _dsb_handles.pop_back();
            break;
        }
    }
    close_handle(h);
    return 0u;
}

uint32_t Win::dx_dsb_get_caps(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h       = com_object_handle(arg(regs, 0));
    const uint32_t caps_va = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kDSBuffer);
    if (!o || !o->dsb || !caps_va) return kDdErrInvalid;
    wr32(caps_va + 4u, (o->dsb->primary ? kDsbcapsPrimary : 0u) | (o->dsb->ctrl3d ? 0x10u : 0u));
    wr32(caps_va + 8u, o->dsb->size);
    return kDdOk;
}

uint32_t Win::dx_dsb_get_pos(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h        = com_object_handle(arg(regs, 0));
    const uint32_t p_play   = arg(regs, 1);
    const uint32_t p_write  = arg(regs, 2);
    HandleObj* o = get_handle(h, HandleKind::kDSBuffer);
    if (!o || !o->dsb) return kDdErrInvalid;
    uint32_t play = 0u, write = 0u;
    {
        Guard guard(_dsound_mutex);
        const uint32_t sz = o->dsb->size ? o->dsb->size : 1u;
        play = o->dsb->play_pos % sz;
        write = (play + 1024u) % sz;
    }
    if (p_play)  wr32(p_play, play);
    if (p_write) wr32(p_write, write);
    return kDdOk;
}

uint32_t Win::dx_dsb_get_status(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h   = com_object_handle(arg(regs, 0));
    const uint32_t out = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kDSBuffer);
    if (!o || !o->dsb || !out) return kDdErrInvalid;
    uint32_t st = 0;
    {
        Guard guard(_dsound_mutex);
        if (o->dsb->playing) st |= kDsbStatusPlay;
        if (o->dsb->playing && o->dsb->looping) st |= kDsbStatusLoop;
    }
    wr32(out, st);
    return kDdOk;
}

uint32_t Win::dx_dsb_lock(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h      = com_object_handle(arg(regs, 0));
    uint32_t off          = arg(regs, 1);
    uint32_t bytes        = arg(regs, 2);
    const uint32_t pp1    = arg(regs, 3);
    const uint32_t plen1  = arg(regs, 4);
    const uint32_t pp2    = arg(regs, 5);
    const uint32_t plen2  = arg(regs, 6);
    const uint32_t flags  = arg(regs, 7);

    HandleObj* o = get_handle(h, HandleKind::kDSBuffer);
    if (!o || !o->dsb || !o->dsb->data_va || !o->dsb->size) return kDdErrInvalid;
    if (o->dsb->primary) {
        Guard guard(_dsound_mutex);
        if (!o->dsb->primary_written && o->dsb->playing) {
            ++_dsb_playing_count;
            _dsound_wake.signal(1);
        }
        o->dsb->primary_written = true;
    }
    const uint32_t sz = o->dsb->size;
    if (flags & 0x00000002u) { // DSBLOCK_ENTIREBUFFER
        off = 0;
        bytes = sz;
    } else if (flags & 0x00000001u) { // DSBLOCK_FROMWRITECURSOR
        Guard guard(_dsound_mutex);
        off = o->dsb->play_pos % sz;
    }
    if (off >= sz) off %= sz;
    if (bytes > sz) bytes = sz;
    const uint32_t first = (bytes <= sz - off) ? bytes : (sz - off);
    const uint32_t second = bytes - first;
    if (pp1)   wr32(pp1, o->dsb->data_va + off);
    if (plen1) wr32(plen1, first);
    if (pp2)   wr32(pp2, second ? o->dsb->data_va : 0u);
    if (plen2) wr32(plen2, second);
    return kDdOk;
}

uint32_t Win::dx_dsb_play(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h     = com_object_handle(arg(regs, 0));
    const uint32_t flags = arg(regs, 3);
    HandleObj* o = get_handle(h, HandleKind::kDSBuffer);
    if (!o || !o->dsb) return kDdErrInvalid;
    {
        Guard guard(_dsound_mutex);
        o->dsb->looping = (flags & kDsbPlayLooping) != 0u;
        set_dsb_playing(*o->dsb, true);
        if (!_dsound_started) start_dsound_worker();
    }
    _dsound_wake.signal(1);
    return kDdOk;
}

uint32_t Win::dx_dsb_set_pos(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h   = com_object_handle(arg(regs, 0));
    const uint32_t pos = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kDSBuffer);
    if (!o || !o->dsb) return kDdErrInvalid;
    Guard guard(_dsound_mutex);
    o->dsb->play_frac = 0;
    o->dsb->play_pos = o->dsb->size ? (pos % o->dsb->size) : 0u;
    return kDdOk;
}

uint32_t Win::dx_dsb_set_vol(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    if (HandleObj* o = get_handle(h, HandleKind::kDSBuffer); o && o->dsb) {
        Guard guard(_dsound_mutex);
        o->dsb->volume_mb = static_cast<int32_t>(arg(regs, 1));
    }
    return kDdOk;
}

uint32_t Win::dx_dsb_set_pan(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    if (HandleObj* o = get_handle(h, HandleKind::kDSBuffer); o && o->dsb) {
        Guard guard(_dsound_mutex);
        o->dsb->pan_mb = static_cast<int32_t>(arg(regs, 1));
    }
    return kDdOk;
}

uint32_t Win::dx_dsb_get_freq(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDSBuffer);
    const uint32_t dst = arg(regs, 1);
    if (!o || !o->dsb || !dst || !gptr(dst, 4u)) return kDdErrInvalid;
    Guard guard(_dsound_mutex);
    wr32(dst, o->dsb->rate);
    return kDdOk;
}

uint32_t Win::dx_dsb_set_freq(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDSBuffer);
    const uint32_t freq = arg(regs, 1);
    if (!o || !o->dsb || (freq && (freq < 100u || freq > 100000u))) return kDdErrInvalid;
    Guard guard(_dsound_mutex);
    o->dsb->rate = freq ? freq : o->dsb->original_rate; // DSBFREQUENCY_ORIGINAL
    return kDdOk;
}

uint32_t Win::dx_dsb_stop(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    if (HandleObj* o = get_handle(h, HandleKind::kDSBuffer); o && o->dsb) {
        Guard guard(_dsound_mutex);
        set_dsb_playing(*o->dsb, false);
    }
    return kDdOk;
}

uint32_t Win::dx_dsb_unlock(Machine&, abi::x86::VmRegs&) { return kDdOk; }
uint32_t Win::dx_dsb_restore(Machine&, abi::x86::VmRegs&) { return kDdOk; }

// ============================================================================
// DirectDraw 7 entry points & DirectInput COM implementation
// ============================================================================

uint32_t Win::dx_ddraw_create_ex(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t pp_dd = arg(regs, 1);
    const uint32_t riid  = arg(regs, 2);
    if (!pp_dd) return kDdErrInvalid;
    wr32(pp_dd, 0u);
    static constexpr uint8_t kIidDd7[16] = {
        0xC0, 0x5E, 0xE6, 0x15, 0x9C, 0x3B, 0xD2, 0x11, 0xB9, 0x2F, 0x00, 0x60, 0x97, 0x97, 0xEA, 0x5B
    };
    uint32_t vt = _vt_ddraw7;
    if (riid) {
        const uint8_t* id = gptr(riid, 16u);
        if (!id || memcmp(id, kIidDd7, 16u) != 0) vt = _vt_ddraw2;
    }
    HandleObj obj;
    obj.kind = HandleKind::kDDraw;
    obj.aux0 = 1u;
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) return kDdErrOutOfMem;
    const uint32_t com_va = alloc_com_object(*this, vt, h);
    if (!com_va) { close_handle(h); return kDdErrOutOfMem; }
    if (HandleObj* o = get_handle(h, HandleKind::kDDraw)) o->aux2 = com_va;
    wr32(pp_dd, com_va);
    return kDdOk;
}

uint32_t Win::dx_ddraw_enum_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t cb_va = arg(regs, 0);
    const uint32_t ctx   = arg(regs, 1);
    if (!cb_va) return kDdErrInvalid;
    if (!_dd_enum_str_va) {
        _dd_enum_str_va = heap_alloc(128u, true);
        if (_dd_enum_str_va) {
            write_cstr(_dd_enum_str_va + 0u, 64u, "Primary Display Driver");
            write_cstr(_dd_enum_str_va + 64u, 64u, "display");
        }
    }
    if (!_dd_enum_str_va) return kDdErrOutOfMem;
    regs.rax = kDdOk;
    const uint32_t cb_args[4] = {0u, _dd_enum_str_va + 0u, _dd_enum_str_va + 64u, ctx};
    invoke_callback(regs, cb_va, cb_args, 4u, true);
    return kDdOk;
}

uint32_t Win::dx_ddraw_enum_ex_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t cb_va = arg(regs, 0);
    const uint32_t ctx   = arg(regs, 1);
    if (!cb_va) return kDdErrInvalid;
    if (!_dd_enum_str_va) {
        _dd_enum_str_va = heap_alloc(128u, true);
        if (_dd_enum_str_va) {
            write_cstr(_dd_enum_str_va + 0u, 64u, "Primary Display Driver");
            write_cstr(_dd_enum_str_va + 64u, 64u, "display");
        }
    }
    if (!_dd_enum_str_va) return kDdErrOutOfMem;
    regs.rax = kDdOk;
    const uint32_t cb_args[5] = {0u, _dd_enum_str_va + 0u, _dd_enum_str_va + 64u, ctx, 0u};
    invoke_callback(regs, cb_va, cb_args, 5u, true);
    return kDdOk;
}

uint32_t Win::dx_dinput_create_a(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t pp_di = arg(regs, 2);
    if (!pp_di) return kDdErrInvalid;
    HandleObj obj;
    obj.kind = HandleKind::kDInput;
    obj.aux0 = 1u;
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) return kDdErrOutOfMem;
    const uint32_t com_va = alloc_com_object(*this, _vt_dinput, h);
    if (!com_va) { close_handle(h); return kDdErrOutOfMem; }
    if (HandleObj* o = get_handle(h, HandleKind::kDInput)) o->aux2 = com_va;
    wr32(pp_di, com_va);
    return kDdOk;
}

uint32_t Win::dx_dinput_create_ex(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t pp_di = arg(regs, 3);
    if (!pp_di) return kDdErrInvalid;
    HandleObj obj;
    obj.kind = HandleKind::kDInput;
    obj.aux0 = 1u;
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) return kDdErrOutOfMem;
    const uint32_t com_va = alloc_com_object(*this, _vt_dinput, h);
    if (!com_va) { close_handle(h); return kDdErrOutOfMem; }
    if (HandleObj* o = get_handle(h, HandleKind::kDInput)) o->aux2 = com_va;
    wr32(pp_di, com_va);
    return kDdOk;
}

uint32_t Win::dx_di_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    if (HandleObj* o = get_handle(h, HandleKind::kDInput)) {
        if (o->aux0 > 1u) return --o->aux0;
        if (o->aux2) (void)heap_free(o->aux2);
        close_handle(h);
    }
    return 0u;
}

uint32_t Win::dx_di_create_device(Machine&, abi::x86::VmRegs& regs) {
    return di_make_device(arg(regs, 1), arg(regs, 2));
}

uint32_t Win::dx_di_create_device_ex(Machine&, abi::x86::VmRegs& regs) {
    return di_make_device(arg(regs, 1), arg(regs, 3));
}

uint32_t Win::di_make_device(uint32_t rguid, uint32_t pp_dev) {
    if (!pp_dev) return kDdErrInvalid;
    wr32(pp_dev, 0u);
    static constexpr uint8_t kGuidSysMouse[16] = {
        0x60, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00
    };
    static constexpr uint8_t kGuidSysKbd[16] = {
        0x61, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00
    };
    const uint8_t* g = rguid ? gptr(rguid, 16u) : nullptr;
    uint32_t dev_type = 0u; // 1 = mouse, 2 = keyboard
    if (g && memcmp(g, kGuidSysMouse, 16u) == 0) dev_type = 1u;
    else if (g && memcmp(g, kGuidSysKbd, 16u) == 0) dev_type = 2u;
    else return 0x80040154u; // DIERR_DEVICENOTREG

    HandleObj obj;
    obj.kind = HandleKind::kDIDevice;
    obj.aux0 = 1u;       // refcount
    obj.mouse_sequence = _mouse_sequence;
    obj.aux1 = dev_type; // 1=mouse, 2=keyboard
    if (dev_type == 2u) obj.key_sequence = _key_sequence;
    obj.cur_x = _cursor_x;
    obj.cur_y = _cursor_y;
    const uint32_t h = alloc_handle(std::move(obj));
    if (!h) return kDdErrOutOfMem;
    const uint32_t com_va = alloc_com_object(*this, _vt_didevice, h);
    if (!com_va) { close_handle(h); return kDdErrOutOfMem; }
    if (HandleObj* o = get_handle(h, HandleKind::kDIDevice)) o->aux2 = com_va;
    wr32(pp_dev, com_va);
    return kDdOk;
}

uint32_t Win::dx_di_enum_devices(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t dev_type = arg(regs, 1); // 0=all, 2=mouse, 3=keyboard, 4=joystick
    const uint32_t cb_va    = arg(regs, 2);
    const uint32_t ctx      = arg(regs, 3);
    if (!cb_va) return kDdErrInvalid;
    // Only enumerate keyboard (3) and mouse (2); 0 joysticks
    const bool want_mouse = (dev_type == 0u || dev_type == 2u);
    const bool want_kbd   = (dev_type == 0u || dev_type == 3u);
    if (!want_mouse && !want_kbd) return kDdOk;

    static constexpr uint8_t kGuidSysMouse[16] = {
        0x60, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00
    };
    static constexpr uint8_t kGuidSysKbd[16] = {
        0x61, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00
    };
    // DIDEVICEINSTANCEA is 580 bytes; allocate scratch block for up to 2 instances
    const uint32_t buf = heap_alloc(2u * 584u, true);
    if (!buf) return kDdErrOutOfMem;
    auto fill_inst = [&](uint32_t va, const uint8_t guid[16], uint32_t type, const char* name) {
        wr32(va + 0u, 580u);
        if (uint8_t* p = gptr(va + 4u, 32u)) {
            memcpy(p, guid, 16u);
            memcpy(p + 16u, guid, 16u);
        }
        wr32(va + 36u, type);
        write_cstr(va + 40u, 260u, name);
        write_cstr(va + 300u, 260u, name);
    };
    regs.rax = kDdOk;
    if (want_kbd) {
        fill_inst(buf + 584u, kGuidSysKbd, 0x00000403u /* DIDEVTYPE_KEYBOARD | ENHANCED */, "Keyboard");
        const uint32_t cb_args[2] = {buf + 584u, ctx};
        invoke_callback(regs, cb_va, cb_args, 2u, true);
    }
    if (want_mouse) {
        fill_inst(buf + 0u, kGuidSysMouse, 0x00000202u /* DIDEVTYPE_MOUSE | TRADITIONAL */, "Mouse");
        const uint32_t cb_args[2] = {buf + 0u, ctx};
        invoke_callback(regs, cb_va, cb_args, 2u, true);
    }
    return kDdOk;
}

uint32_t Win::dx_did_enum_objects(Machine&, abi::x86::VmRegs& regs) {
    const auto* device = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDIDevice);
    const uint32_t cb = arg(regs, 1), ctx = arg(regs, 2), flags = arg(regs, 3);
    if (!device || !cb || _cb_frames.size() >= 256) return kDdErrInvalid;
    const bool mouse = device->aux1 == 1;
    const uint32_t buf = heap_alloc(316, true);
    if (!buf) return kDdErrOutOfMem;
    regs.rax = kDdOk;
    enum_input_next(regs, cb, ctx, buf, mouse, flags, 0);
    return kDdOk;
}

void Win::enum_input_next(abi::x86::VmRegs& r, uint32_t cb, uint32_t ctx, uint32_t buf,
                          bool mouse, uint32_t flags, uint32_t first) {
    // DIDEVICEOBJECTINSTANCEA. Reuse the buffer only after the guest callback returns.
    static constexpr const char* buttons[] = {"X-axis", "Y-axis", "Button 0", "Button 1", "Button 2"};
    static constexpr const char* keys[] = {
        nullptr,"Esc","1","2","3","4","5","6","7","8","9","0","-","=","Backspace","Tab",
        "Q","W","E","R","T","Y","U","I","O","P","[","]","Enter","Left Ctrl","A","S",
        "D","F","G","H","J","K","L",";","'","`","Left Shift","\\","Z","X","C","V",
        "B","N","M",",",".","/","Right Shift","Numpad *","Left Alt","Space","CapsLock","F1","F2","F3","F4","F5",
        "F6","F7","F8","F9","F10","NumLock","Scroll Lock","Numpad 7","Numpad 8","Numpad 9","Numpad -","Numpad 4",
        "Numpad 5","Numpad 6","Numpad +","Numpad 1","Numpad 2","Numpad 3","Numpad 0","Numpad ."
    };
    static constexpr struct { uint8_t dik; const char* name; } extra[] = {
        {0x57,"F11"},{0x58,"F12"},{0x9c,"Numpad Enter"},{0x9d,"Right Ctrl"},{0xb5,"Numpad /"},
        {0xb8,"Right Alt"},{0xc7,"Home"},{0xc8,"Up Arrow"},{0xc9,"PgUp"},{0xcb,"Left Arrow"},
        {0xcd,"Right Arrow"},{0xcf,"End"},{0xd0,"Down Arrow"},{0xd1,"PgDn"},{0xd2,"Insert"},{0xd3,"Delete"}
    };
    const uint32_t nk = sizeof(keys) / sizeof(keys[0]);
    const uint32_t count = mouse ? 5 : nk + sizeof(extra) / sizeof(extra[0]);
    for (uint32_t i = first; i < count; ++i) {
        const bool axis = mouse && i < 2;
        const uint32_t type = axis ? 1u : 4u;
        if ((flags & 0xffu) && !(flags & type)) continue;
        if (!mouse && !i) continue;
        const uint32_t instance = mouse ? (axis ? i : i - 2) : (i < nk ? i : extra[i - nk].dik);
        const char* name = mouse ? buttons[i] : (i < nk ? keys[i] : extra[i - nk].name);
        static constexpr uint8_t guid_tail[] = {0xcf,0x11,0xbf,0xc7,0x44,0x45,0x53,0x54,0,0};
        wr32(buf, 316);
        wr32(buf + 4, !mouse ? 0x55728220u : axis ? 0xa36d02e0u + i : 0xa36d02f0u);
        wr16(buf + 8, mouse ? 0xc9f3 : 0xd33c);
        memcpy(gptr(buf + 10, 10), guid_tail, 10);
        wr32(buf + 20, mouse ? (axis ? i * 4 : 12 + instance) : instance);
        wr32(buf + 24, type | (instance << 8));
        write_cstr(buf + 32, 260, name);
        const uint32_t args[] = {buf, ctx};
        const size_t depth = _cb_frames.size();
        invoke_callback(r, cb, args, 2, true);
        if (_cb_frames.size() > depth) {
            auto& f = _cb_frames.back();
            f.enum_next = i + 1;
            f.enum_mouse = mouse;
            f.enum_flags = flags;
            return;
        }
        break;
    }
    heap_free(buf);
}

uint32_t Win::dx_did_release(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    if (HandleObj* o = get_handle(h, HandleKind::kDIDevice)) {
        if (o->aux0 > 1u) return --o->aux0;
        if (o->aux2) (void)heap_free(o->aux2);
        close_handle(h);
    }
    return 0u;
}

uint32_t Win::dx_did_get_caps(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    const uint32_t va = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kDIDevice);
    if (!o || !va || !gptr(va, 44u)) return kDdErrInvalid;
    const uint32_t sz = rd32(va);
    if (sz < 24u) return kDdErrInvalid;
    wr32(va + 4u, 1u); // DIDC_ATTACHED
    wr32(va + 8u, o->aux1 == 1u ? 0x0202u : 0x0403u);
    wr32(va + 12u, o->aux1 == 1u ? 2u : 0u);  // dwAxes
    wr32(va + 16u, o->aux1 == 1u ? 3u : 128u); // dwButtons
    wr32(va + 20u, 0u); // dwPOVs
    return kDdOk;
}

uint32_t Win::dx_did_get_state(Machine&, abi::x86::VmRegs& regs) {
    pump_window_events_throttled();
    const uint32_t h = com_object_handle(arg(regs, 0));
    const uint32_t cb = arg(regs, 1);
    const uint32_t dst = arg(regs, 2);
    HandleObj* o = get_handle(h, HandleKind::kDIDevice);
    if (!o || !dst || !cb || cb > 1024u) return kDdErrInvalid;
    uint8_t* p = gptr(dst, cb);
    if (!p) return kDdErrInvalid;
    memset(p, 0, cb);
    if (o->aux1 == 1u && cb >= 16u) {
        const int32_t dx = _cursor_x - o->cur_x;
        const int32_t dy = _cursor_y - o->cur_y;
        o->cur_x = _cursor_x;
        o->cur_y = _cursor_y;
        wr32(dst + 0u, static_cast<uint32_t>(dx));
        wr32(dst + 4u, static_cast<uint32_t>(dy));
        wr32(dst + 8u, 0u);
        wr8(dst + 12u, (_key_state[0x01] & 0x80u) ? 0x80u : 0u);
        wr8(dst + 13u, (_key_state[0x02] & 0x80u) ? 0x80u : 0u);
    } else if (o->aux1 == 2u && cb >= 256u) {
        // Keep keypad and right-hand modifiers distinct from their virtual-key aliases.
        memcpy(p, _dik_state, sizeof(_dik_state));
    }
    return kDdOk;
}

uint32_t Win::dx_did_get_data(Machine&, abi::x86::VmRegs& regs) {
    pump_window_events_throttled();
    auto* device = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDIDevice);
    const uint32_t stride = arg(regs, 1), dst = arg(regs, 2), pinout = arg(regs, 3);
    if (!device || !gptr(pinout, 4) || (stride != 16 && stride != 20)) return kDdErrInvalid;
    uint32_t n = 0;
    if (device->aux1 == 1u) {
        uint32_t first = device->mouse_sequence;
        if (_mouse_sequence - first > kMouseQueue) first = _mouse_sequence - kMouseQueue;
        n = _mouse_sequence - first;
        if (n > rd32(pinout)) n = rd32(pinout);
        if (dst && !gptr(dst, n * stride)) return kDdErrInvalid;
        for (uint32_t i = 0; dst && i < n; ++i) {
            const MouseRecord& rec = _mouse_records[(first + i) % kMouseQueue];
            const uint32_t p = dst + i * stride;
            wr32(p, rec.offset);
            wr32(p + 4, rec.value);
            wr32(p + 8, rec.time);
            wr32(p + 12, first + i);
            if (stride == 20) wr32(p + 16, 0);
        }
        if (!(arg(regs, 4) & 1u /* DIGDD_PEEK */)) device->mouse_sequence = first + n;
    }
    wr32(pinout, n);
    return kDdOk;
}

uint32_t Win::dx_read_device_data(Machine& m, abi::x86::VmRegs& regs) {
    auto* device = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDIDevice);
    if (!device || device->aux1 != 2u) return dx_did_get_data(m, regs);
    pump_window_events_throttled();
    const uint32_t stride = arg(regs, 1), dst = arg(regs, 2), pinout = arg(regs, 3);
    if (!pinout || !gptr(pinout, 4) || (stride != 16 && stride != 20)) return kDdErrInvalid;
    uint32_t first = device->key_sequence;
    const bool overflow = (_key_sequence - first > kInputQueue);
    if (overflow) first = _key_sequence - kInputQueue;
    uint32_t n = _key_sequence - first;
    if (n > rd32(pinout)) n = rd32(pinout);
    if (dst && !gptr(dst, n * stride)) return kDdErrInvalid;
    for (uint32_t i = 0; dst && i < n; ++i) {
        const KeyRecord& rec = _key_records[(first + i) % kInputQueue];
        const uint32_t p = dst + i * stride;
        wr32(p, rec.offset);
        wr32(p + 4, rec.value);
        wr32(p + 8, rec.time);
        wr32(p + 12, first + i + 1u);
        if (stride == 20) wr32(p + 16, 0);
    }
    if (!(arg(regs, 4) & 1u /* DIGDD_PEEK */)) device->key_sequence = first + n;
    wr32(pinout, n);
    return overflow ? 1u /* DI_BUFFEROVERFLOW */ : kDdOk;
}

uint32_t Win::dx_did_get_info(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t h = com_object_handle(arg(regs, 0));
    const uint32_t va = arg(regs, 1);
    HandleObj* o = get_handle(h, HandleKind::kDIDevice);
    if (!o || !va || !gptr(va, 580u)) return kDdErrInvalid;
    static constexpr uint8_t kGuidSysMouse[16] = {
        0x60, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00
    };
    static constexpr uint8_t kGuidSysKbd[16] = {
        0x61, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11, 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00
    };
    const uint8_t* guid = (o->aux1 == 1u) ? kGuidSysMouse : kGuidSysKbd;
    wr32(va + 0u, 580u);
    if (uint8_t* p = gptr(va + 4u, 32u)) { memcpy(p, guid, 16u); memcpy(p + 16u, guid, 16u); }
    wr32(va + 36u, o->aux1 == 1u ? 0x0202u : 0x0403u);
    write_cstr(va + 40u, 260u, o->aux1 == 1u ? "Mouse" : "Keyboard");
    write_cstr(va + 300u, 260u, o->aux1 == 1u ? "Mouse" : "Keyboard");
    return kDdOk;
}

uint32_t Win::dx_dd_get_device_identifier(Machine&, abi::x86::VmRegs& regs) {
    const uint32_t va = arg(regs, 1);
    if (!va) return kDdErrInvalid;
    // DDDEVICEIDENTIFIER is 1068 bytes (DX6), DDDEVICEIDENTIFIER2 is 1072 bytes (DX7)
    const uint32_t sz = gptr(va, 1072u) ? 1072u : (gptr(va, 1068u) ? 1068u : 0u);
    if (!sz) return kDdErrInvalid;
    memset(gptr(va, sz), 0, sz);
    write_cstr(va + 0u, 512u, "vrtl_dd.dll");
    write_cstr(va + 512u, 512u, "krnl vrtl DirectDraw");
    wr32(va + 1024u, 0x000002BCu); // build 700
    wr32(va + 1028u, 0x00040007u); // DirectX 4.07
    wr32(va + 1032u, 0x00001AF4u); // dwVendorId (VirtIO)
    wr32(va + 1036u, 0x00001050u); // dwDeviceId (VirtIO GPU)
    wr32(va + 1040u, 0x11001AF4u); // dwSubSysId
    wr32(va + 1044u, 0x00000001u); // dwRevision
    wr32(va + 1048u, 0x5652544Cu); // guidDeviceIdentifier ("VRTL"...)
    wr32(va + 1052u, 0x00071050u);
    wr32(va + 1056u, 0x4B524E4Cu);
    wr32(va + 1060u, 0x44445257u);
    return kDdOk;
}

uint32_t Win::dx_dsb_get_format(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDSBuffer);
    const uint32_t wfx_va = arg(regs, 1);
    const uint32_t alloc_sz = arg(regs, 2);
    const uint32_t written_va = arg(regs, 3);
    if (!o || !o->dsb) return kDdErrInvalid;
    if (written_va && gptr(written_va, 4u)) wr32(written_va, 18u);
    if (wfx_va) {
        if (alloc_sz < 16u || !gptr(wfx_va, 16u)) return kDdErrInvalid;
        const DSoundBuffer& b = *o->dsb;
        const uint16_t align = static_cast<uint16_t>(b.channels * (b.bits / 8u));
        wr16(wfx_va + 0u, 1u); // WAVE_FORMAT_PCM
        wr16(wfx_va + 2u, b.channels);
        wr32(wfx_va + 4u, b.original_rate);
        wr32(wfx_va + 8u, b.original_rate * align);
        wr16(wfx_va + 12u, align);
        wr16(wfx_va + 14u, b.bits);
        if (alloc_sz >= 18u && gptr(wfx_va, 18u)) wr16(wfx_va + 16u, 0u);
    }
    return kDdOk;
}

uint32_t Win::dx_dsb_set_format(Machine&, abi::x86::VmRegs& regs) {
    HandleObj* o = get_handle(com_object_handle(arg(regs, 0)), HandleKind::kDSBuffer);
    const uint32_t wfx_va = arg(regs, 1);
    if (!o || !o->dsb || !wfx_va || !gptr(wfx_va, 16u)) return kDdErrInvalid;
    const uint16_t ch   = rd16(wfx_va + 2u);
    const uint32_t rate = rd32(wfx_va + 4u);
    const uint16_t bits = rd16(wfx_va + 14u);
    Guard guard(_dsound_mutex);
    if (ch == 1u || ch == 2u) o->dsb->channels = ch;
    if (rate >= 4000u && rate <= 96000u) o->dsb->original_rate = o->dsb->rate = rate;
    if (bits == 8u || bits == 16u) o->dsb->bits = bits;
    return kDdOk;
}

} // namespace vrtl
