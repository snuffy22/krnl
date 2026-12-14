// Shared freestanding GPU driver utilities (VESA modes, MMIO, texture upload, TGSI parser)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "abi/endian.h"

namespace fb {

// --- Standard VESA DMT Mode Timing Table ---
struct VesaModeTiming {
    uint32_t w, h;
    uint32_t h_sync_start, h_sync_end, h_total;
    uint32_t v_sync_start, v_sync_end, v_total;
    uint32_t dotclk_khz;
    bool hsync_pos;
    bool vsync_pos;
};

inline constexpr VesaModeTiming kVesaModes[] = {
    {  640,  480,  656,  752,  800,  490,  492,  525,  25175, false, false },
    {  800,  600,  840,  968, 1056,  601,  605,  628,  40000,  true,  true },
    { 1024,  768, 1048, 1184, 1344,  771,  777,  806,  65000, false, false },
    { 1280, 1024, 1328, 1440, 1688, 1025, 1028, 1066, 108000,  true,  true },
};

inline const VesaModeTiming* find_vesa_mode(uint32_t width, uint32_t height) {
    for (size_t i = 0; i < sizeof(kVesaModes) / sizeof(kVesaModes[0]); ++i) {
        if (kVesaModes[i].w == width && kVesaModes[i].h == height) {
            return &kVesaModes[i];
        }
    }
    return nullptr;
}

// --- Common MMIO & Bit Helpers ---
inline uint32_t mmio_r32(uintptr_t base, uintptr_t reg) {
    return abi::le32_to_cpu(*reinterpret_cast<volatile uint32_t*>(base + reg));
}

inline void mmio_w32(uintptr_t base, uintptr_t reg, uint32_t val) {
    *reinterpret_cast<volatile uint32_t*>(base + reg) = abi::cpu_to_le32(val);
}

inline uint32_t f2u(float f) {
    union {
        float fv;
        uint32_t uv;
    } u{f};
    return u.uv;
}

inline void spin_delay(uint32_t loops) {
    for (uint32_t i = 0; i < loops; ++i) {
        asm volatile("" ::: "memory");
    }
}

inline uint32_t tex_bpp_bytes(uint8_t fmt) {
    return (fmt >= 1u && fmt <= 3u) ? 2u : 4u;
}

// --- Shared Linear VRAM Texture Upload Helper ---
inline bool upload_tex_linear(volatile uint32_t* vram_base, size_t vram_bytes,
                              uint32_t tex_vram_off, uint32_t tex_w, uint32_t tex_h,
                              uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                              const uint32_t* pixels) {
    if (!vram_base || !pixels || w == 0u || h == 0u || tex_w == 0u || tex_h == 0u) return false;
    if (x + w > tex_w || y + h > tex_h) return false;
    const size_t end_off = static_cast<size_t>(tex_vram_off) +
                           static_cast<size_t>(tex_w) * tex_h * 4u;
    if (end_off > vram_bytes) return false;

    auto* dst = reinterpret_cast<volatile uint32_t*>(
        reinterpret_cast<uintptr_t>(vram_base) + tex_vram_off);
    for (uint32_t row = 0; row < h; ++row) {
        volatile uint32_t* drow = dst + (y + row) * tex_w + x;
        const uint32_t* srow = pixels + row * w;
        for (uint32_t col = 0; col < w; ++col) {
            drow[col] = srow[col];
        }
    }
    asm volatile("" ::: "memory");
    return true;
}

// --- Shared TGSI Fragment Shader Line & Operand Parser ---
enum class TgsiOp : uint8_t {
    kNone = 0,
    kMov,
    kAdd,
    kSub,
    kMul,
    kMad,
    kDp3,
    kDp4,
    kMax,
    kMin,
    kRcp,
    kRsq,
    kTex,
    kKil,
};

enum class TgsiRegFile : uint8_t {
    kNone = 0,
    kOut,
    kTemp,
    kIn,
    kConst,
    kSamp,
    kImm,
};

struct TgsiReg {
    TgsiRegFile file = TgsiRegFile::kNone;
    uint32_t idx = 0u;
    bool neg = false;
    uint8_t mask = 0xFu;
    uint8_t swiz[4] = {0u, 1u, 2u, 3u};
};

struct TgsiInsn {
    TgsiOp op = TgsiOp::kNone;
    bool sat = false;
    uint32_t num_ops = 0u;
    TgsiReg ops[4]{};
};

inline bool tgsi_parse_operand(const char* p, size_t len, TgsiReg* out) {
    if (!p || !out) return false;
    size_t i = 0;
    while (i < len && (p[i] == ' ' || p[i] == '\t')) ++i;
    bool neg = false;
    if (i < len && p[i] == '-') {
        neg = true;
        ++i;
    }

    auto match = [&](const char* k, size_t kl) -> bool {
        if (i + kl > len) return false;
        for (size_t j = 0; j < kl; ++j) {
            if (p[i + j] != k[j]) return false;
        }
        i += kl;
        return true;
    };

    TgsiReg r{};
    r.neg = neg;
    if (match("OUT[", 4))        r.file = TgsiRegFile::kOut;
    else if (match("TEMP[", 5))  r.file = TgsiRegFile::kTemp;
    else if (match("IN[", 3))    r.file = TgsiRegFile::kIn;
    else if (match("CONST[", 6)) r.file = TgsiRegFile::kConst;
    else if (match("SAMP[", 5))  r.file = TgsiRegFile::kSamp;
    else if (match("IMM[", 4))   r.file = TgsiRegFile::kImm;
    else return false;

    uint32_t idx = 0u;
    while (i < len && p[i] >= '0' && p[i] <= '9') {
        idx = idx * 10u + static_cast<uint32_t>(p[i++] - '0');
    }
    r.idx = idx;
    while (i < len && p[i] != '.') ++i;

    if (i < len && p[i] == '.') {
        ++i;
        uint8_t mask = 0u;
        uint8_t sw[4] = {0u, 1u, 2u, 3u};
        uint32_t cnt = 0u;
        while (i < len && cnt < 4u) {
            uint8_t ch = 0xFFu;
            if (p[i] == 'x' || p[i] == 'r')      { ch = 0u; mask |= 1u; }
            else if (p[i] == 'y' || p[i] == 'g') { ch = 1u; mask |= 2u; }
            else if (p[i] == 'z' || p[i] == 'b') { ch = 2u; mask |= 4u; }
            else if (p[i] == 'w' || p[i] == 'a') { ch = 3u; mask |= 8u; }
            else break;
            sw[cnt++] = ch;
            ++i;
        }
        if (cnt > 0u) {
            while (cnt < 4u) {
                sw[cnt] = sw[cnt - 1u];
                ++cnt;
            }
            for (uint32_t c = 0; c < 4u; ++c) r.swiz[c] = sw[c];
            r.mask = mask;
        }
    }

    *out = r;
    return true;
}

inline bool tgsi_parse_line(const char* ln, size_t ll, TgsiInsn* out) {
    if (!ln || !out) return false;
    while (ll > 0u && (ln[0] == ' ' || ln[0] == '\t')) { ++ln; --ll; }
    // Skip optional numeric line-number prefix emitted by emit_tgsi (e.g. "0: SUB ...")
    {
        size_t d = 0u;
        while (d < ll && ln[d] >= '0' && ln[d] <= '9') ++d;
        if (d > 0u && d < ll && ln[d] == ':') {
            ln += d + 1u;
            ll -= d + 1u;
            while (ll > 0u && (ln[0] == ' ' || ln[0] == '\t')) { ++ln; --ll; }
        }
    }
    while (ll > 0u && (ln[ll - 1u] == '\r' || ln[ll - 1u] == ' ' || ln[ll - 1u] == '\t')) --ll;
    if (ll < 3u) return false;

    auto op_is = [&](const char* op, size_t ol) -> bool {
        if (ll < ol) return false;
        for (size_t j = 0; j < ol; ++j) {
            if (ln[j] != op[j]) return false;
        }
        return (ll == ol || ln[ol] == ' ' || ln[ol] == '\t' || ln[ol] == '_');
    };

    TgsiInsn ins{};
    if (op_is("MOV", 3))      ins.op = TgsiOp::kMov;
    else if (op_is("ADD", 3)) ins.op = TgsiOp::kAdd;
    else if (op_is("SUB", 3)) ins.op = TgsiOp::kSub;
    else if (op_is("MUL", 3)) ins.op = TgsiOp::kMul;
    else if (op_is("MAD", 3)) ins.op = TgsiOp::kMad;
    else if (op_is("DP3", 3)) ins.op = TgsiOp::kDp3;
    else if (op_is("DP4", 3)) ins.op = TgsiOp::kDp4;
    else if (op_is("MAX", 3)) ins.op = TgsiOp::kMax;
    else if (op_is("MIN", 3)) ins.op = TgsiOp::kMin;
    else if (op_is("RCP", 3)) ins.op = TgsiOp::kRcp;
    else if (op_is("RSQ", 3)) ins.op = TgsiOp::kRsq;
    else if (op_is("TEX", 3)) ins.op = TgsiOp::kTex;
    else if (op_is("KIL", 3)) ins.op = TgsiOp::kKil;
    else return false;

    size_t sp = 0;
    while (sp < ll && ln[sp] != ' ' && ln[sp] != '\t') ++sp;
    ins.sat = (sp >= 4u && ln[sp - 4u] == '_' && ln[sp - 3u] == 'S' &&
               ln[sp - 2u] == 'A' && ln[sp - 1u] == 'T');

    const char* args = ln + sp;
    const size_t alen = ll - sp;
    size_t a = 0;
    while (a < alen && ins.num_ops < 4u) {
        size_t c = a;
        while (c < alen && args[c] != ',') ++c;
        TgsiReg reg{};
        if (tgsi_parse_operand(args + a, c - a, &reg)) {
            ins.ops[ins.num_ops++] = reg;
        }
        a = (c < alen) ? (c + 1u) : alen;
    }

    if (ins.num_ops == 0u) return false;
    *out = ins;
    return true;
}

} // namespace fb
