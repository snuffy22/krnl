// Host test: copies between images and buffers by the driver, by the CPU in turns, and in the driver's texture layout
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "mock_kernel.h"
#include "core/pipe.h"
#include "drivers/fb_drv.h"
#include <random>

using abi::GpuCmdOp;
using abi::PipeFmt;
namespace P = gpu::pipe;

namespace {

int g_checks, g_failed;
void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) ++g_failed, printf("FAIL %s\n", what);
}

constexpr size_t kVram = 64u << 20;
std::vector<uint32_t> g_vram(kVram / 4);
uint8_t* vram() { return reinterpret_cast<uint8_t*>(g_vram.data()); }
fb::FbDev g_card;
bool g_own_layout;            // the driver keeps textures inverted
uint64_t g_read;              // bytes by hw_read_rect
int g_linear, g_rows, g_own, g_refuse; // refuse: calls of the copy hooks that succeed before one fails, -1: none fails

bool refused() { return g_refuse >= 0 && g_refuse-- == 0; }

struct Client {
    uint32_t pid, shm;
    explicit Client(uint32_t p) : pid(p), shm(100 + p) { mock::g_kernel.shm[shm].resize(1u << 20); }
    uint8_t* mem() { return mock::g_kernel.shm[shm].data(); }
    void post(mock::Request& r, const abi::DrmReq& q) {
        memcpy(mem(), &q, sizeof(q));
        mock::g_kernel.post(r, pid, abi::OpCode::kWrite, shm, sizeof(q));
    }
    int32_t call(const abi::DrmReq& q) {
        mock::Request r;
        return post(r, q), mock::g_kernel.wait(r);
    }
    abi::DrmResp create(abi::DrmReq r) {
        r.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate);
        abi::DrmResp a{};
        if (call(r) < 0) return a;
        mock::Request q;
        mock::g_kernel.post(q, pid, abi::OpCode::kRead, shm, sizeof(a));
        mock::g_kernel.wait(q);
        return memcpy(&a, mem(), sizeof(a)), a;
    }
    void close(uint32_t h) {
        abi::DrmReq r{};
        r.op = static_cast<uint32_t>(abi::DrmOp::kGemClose), r.handle = h;
        call(r);
    }
    abi::DrmReq stream(std::vector<uint32_t> cmd, GpuCmdOp op = GpuCmdOp::kPipeCopyTexBuffer) {
        cmd.insert(cmd.begin(), static_cast<uint32_t>(op) | static_cast<uint32_t>(cmd.size() + 1) << 16);
        abi::DrmReq r{};
        r.op = static_cast<uint32_t>(abi::DrmOp::kCsSubmit), r.cs_bytes = static_cast<uint32_t>(cmd.size() * 4);
        r.cs_shm_id = shm, r.cs_shm_off = 4096;
        memcpy(mem() + 4096, cmd.data(), cmd.size() * 4);
        return r;
    }
};

struct Image {
    abi::DrmResp bo;
    P::Texture t;
    uint64_t size = 0;
};

Image image(Client& c, PipeFmt f, uint32_t w, uint32_t h, uint32_t layers, uint32_t levels) {
    Image i;
    abi::DrmReq r{};
    r.flags = abi::kGemFlagTexture, r.width = w, r.height = h, r.fmt = static_cast<uint32_t>(f), r.levels = levels, r.depth = layers;
    r.target = static_cast<uint32_t>(layers > 1 ? abi::PipeTexTarget::k2DArray : abi::PipeTexTarget::k2D);
    i.bo = c.create(r);
    i.t.fmt = f, i.t.width = w, i.t.height = h, i.t.depth = layers, i.t.levels = levels;
    i.t.target = layers > 1 ? abi::PipeTexTarget::k2DArray : abi::PipeTexTarget::k2D;
    i.t.row_align = g_own_layout ? 0 : g_card.pipe_tex_row_align;
    i.size = P::linear_offset(i.t, levels, 0);
    if (i.bo.handle && !P::fmt_info(f).compressed && !g_own_layout)
        check(i.bo.pitch == P::linear_pitch(i.t, 0), "row pitch of a texture");
    return i;
}

abi::DrmResp buffer(Client& c, uint32_t bytes) {
    abi::DrmReq r{};
    r.flags = abi::kGemFlagBuffer, r.width = bytes;
    return c.create(r);
}

bool check_bo(const abi::DrmResp& b) {
    const bool ok = b.handle && b.vram_off;
    if (!ok) check(false, "buffer object in VRAM");
    return ok;
}

enum Mode { kDriver, kRefusing, kCpu, kPadded, kPaddedCpu, kOwnLayout, kOwnCopy, kOwnRefusing };
constexpr bool own(Mode m) { return m >= kOwnLayout; }
constexpr bool padded(Mode m) { return m == kPadded || m == kPaddedCpu; }

// One random region against a copy byte by byte
void random_copy(Client& c, std::mt19937& rng, Mode mode) {
    constexpr PipeFmt kFmts[] = {PipeFmt::kR8Unorm, PipeFmt::kR16Float, PipeFmt::kB8G8R8A8Unorm, PipeFmt::kR32G32Uint,
                                 PipeFmt::kR32G32B32A32Float, PipeFmt::kBc1Unorm, PipeFmt::kZ24UnormS8Uint, PipeFmt::kZ32Float};
    auto up_to = [&](uint32_t n) { return static_cast<uint32_t>(rng() % (n + 1)); };
    const PipeFmt f = kFmts[rng() % std::size(kFmts)];
    const P::FmtInfo& fi = P::fmt_info(f);
    const uint32_t bw = fi.compressed ? 4 : 1, layers = 1 + up_to(2), levels = 1 + up_to(2);
    const Image img = image(c, f, 64 + up_to(400), 64 + up_to(400), layers, levels);
    const uint32_t level = up_to(levels - 1), lw = img.t.width >> level, lh = img.t.height >> level;
    const bool whole = rng() % 3 == 0, to_buf = rng() & 1;
    const uint32_t x = whole ? 0 : up_to(lw / bw - 1) * bw, y = whole ? 0 : up_to(lh / bw - 1) * bw;
    uint32_t w = whole || rng() % 4 == 0 ? lw - x : (1 + up_to((lw - x) / bw)) * bw, h = whole ? lh : (1 + up_to((lh - y) / bw)) * bw;
    w = w > lw - x ? lw - x : w, h = h > lh - y ? lh - y : h;
    const uint32_t layer = up_to(layers - 1), n = 1 + up_to(layers - layer - 1), cols = (w + bw - 1) / bw, rows = (h + bw - 1) / bw;
    const uint32_t aspect = f == PipeFmt::kZ24UnormS8Uint ? (rng() % 3) * abi::kPipeCopyDepth : 0;
    const uint32_t tb = aspect == abi::kPipeCopyStencil ? 1 : fi.bytes;
    const uint32_t row = cols * tb, row_bytes = row + (whole ? 0 : up_to(5) * tb), layer_bytes = row_bytes * (rows + (whole ? 0 : up_to(3)));
    const uint32_t off = up_to(40) * tb, bytes = off + layer_bytes * n;
    const abi::DrmResp buf = buffer(c, bytes);
    if (!check_bo(img.bo) || !check_bo(buf)) return;
    uint8_t *t = vram() + img.bo.vram_off, *b = vram() + buf.vram_off;
    std::vector<uint8_t> tex(img.size), mem(bytes);
    for (uint8_t& v : tex) v = static_cast<uint8_t>(rng());
    for (uint8_t& v : mem) v = static_cast<uint8_t>(rng());
    const uint8_t flip = own(mode) ? 0xff : 0;
    for (size_t i = 0; i < tex.size(); ++i) t[i] = tex[i] ^ flip;
    memcpy(b, mem.data(), bytes);
    const uint32_t pitch = P::linear_pitch(img.t, level);
    for (uint32_t l = 0; l < n; ++l)
        for (uint32_t r = 0; r < rows; ++r)
            for (uint32_t i = 0; i < cols; ++i)
                for (uint32_t k = 0; k < tb; ++k) {
                    uint8_t& m = mem[off + l * layer_bytes + r * row_bytes + i * tb + k];
                    uint8_t& v = tex[P::linear_offset(img.t, level, layer + l) + (y / bw + r) * pitch + (x / bw + i) * fi.bytes +
                                     (aspect == abi::kPipeCopyStencil ? 3 : k)];
                    const bool none = aspect == abi::kPipeCopyDepth && k == 3;
                    if (to_buf) m = none ? 0 : v;
                    else if (!none) v = m;
                }
    g_refuse = mode == kRefusing || mode == kOwnRefusing ? static_cast<int>(up_to(1)) : -1;
    const int32_t rc = c.call(c.stream({(to_buf ? abi::kPipeCopyToBuffer : 0) | aspect, img.bo.handle, level, layer, x, y, w, h, n,
                                        buf.handle, off, row_bytes, layer_bytes}));
    bool ok = rc >= 0 && !memcmp(b, mem.data(), bytes);
    for (size_t i = 0; ok && i < tex.size(); ++i) ok = t[i] == (tex[i] ^ flip);
    check(ok, "random copy");
    if (!ok) printf("  mode %d fmt %u level %u layer %u+%u at %u,%u %ux%u aspect %u to_buf %d rc %d\n", mode, static_cast<uint32_t>(f), level, layer,
                    n, x, y, w, h, aspect, to_buf, rc);
    c.close(img.bo.handle), c.close(buf.handle);
}

// A large copy by the CPU leaves turns to others
void turns(Mode mode) {
    constexpr uint32_t kSize = 2048, kBytes = kSize * kSize * 4, kTurn = 256 * 1024;
    Client a(20), b(21);
    const Image img = image(a, PipeFmt::kB8G8R8A8Unorm, kSize, kSize, 1, 1);
    const abi::DrmResp buf = buffer(a, kBytes);
    check(check_bo(buffer(b, 64)), "buffer of the other client");
    if (!check_bo(img.bo) || !check_bo(buf)) return;
    memset(vram() + buf.vram_off, 0x5a, kBytes);
    const uint32_t polls = mock::g_kernel.polls;
    check(a.call(a.stream({0, img.bo.handle, 0, 0, 0, 0, kSize, kSize, 1, buf.handle, 0, kSize * 4, kBytes})) >= 0, "large copy");
    // not before the second part, and after the last one the answer comes first
    check(mock::g_kernel.polls - polls >= kBytes / kTurn - 2, "it looks for other requests between its parts");
    const uint8_t want = mode == kOwnLayout ? 0xa5 : 0x5a;
    bool ok = true;
    for (uint32_t i = 0; i < kBytes; ++i) ok &= vram()[img.bo.vram_off + i] == want;
    check(ok, "texels of the large copy");
    a.close(img.bo.handle), a.close(buf.handle);
}

// Reads of a buffer from any offset: only its ends may be left to the CPU
void reads(Client& c, std::mt19937& rng) {
    constexpr uint32_t kBytes = 300000;
    const abi::DrmResp buf = buffer(c, kBytes);
    if (!check_bo(buf)) return;
    uint8_t* b = vram() + buf.vram_off;
    for (uint32_t i = 0; i < kBytes; ++i) b[i] = static_cast<uint8_t>(rng());
    for (uint32_t i = 0; i < 200; ++i) {
        const bool odd = i % 4 == 3;
        const uint32_t off = i < 100 ? 16384 - i * 4 : static_cast<uint32_t>(rng() % 60000) & (odd ? ~0u : ~3u), n = 200000 + static_cast<uint32_t>(rng() % 9);
        abi::DrmReq q{};
        q.op = static_cast<uint32_t>(abi::DrmOp::kBufRead), q.handle = buf.handle, q.x = off, q.width = n;
        q.cs_shm_id = c.shm, q.cs_shm_off = 4096;
        g_read = 0;
        check(c.call(q) >= 0 && !memcmp(c.mem() + 4096, b + off, n), "bytes of a read");
        if (!(off & 3)) check(g_read + 2 * 256 + 4 >= n, "the GPU reads all but the ends");
    }
    c.close(buf.handle);
}

// Rows of a region of an inverted texture
template <typename Fn> bool own_rows(const P::Texture& t, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h, Fn fn) {
    const P::FmtInfo& fi = P::fmt_info(t.fmt);
    const uint32_t bw = fi.compressed ? 4 : 1, lw = t.width >> level ? t.width >> level : 1, row = (w + bw - 1) / bw * fi.bytes;
    const uint64_t pitch = t.pitch ? t.pitch : (lw + bw - 1) / bw * fi.bytes;
    for (uint32_t r = 0; r < (h + bw - 1) / bw; ++r) {
        uint8_t* at = vram() + t.mem.vram + P::linear_offset(t, level, layer) + (y / bw + r) * pitch + x / bw * fi.bytes;
        for (uint32_t i = 0; i < row; ++i) fn(at[i], size_t{r} * row + i);
    }
    return true;
}

bool tex_copy(fb::FbDev*, const P::Texture& t, uint32_t level, uint32_t layer, const P::Rect& r, uint32_t aspect, uint64_t at, uint32_t pitch, bool to_mem) {
    if (refused()) return false;
    const P::FmtInfo& fi = P::fmt_info(t.fmt);
    const uint32_t bw = fi.compressed ? 4 : 1, cols = (r.w + bw - 1) / bw, skip = aspect == abi::kPipeCopyStencil ? 3 : 0;
    const uint32_t tb = aspect == abi::kPipeCopyStencil ? 1 : fi.bytes;
    return ++g_own, own_rows(t, level, layer, r.x, r.y, r.w, r.h, [&](uint8_t& v, size_t i) {
        const uint32_t k = static_cast<uint32_t>(i % fi.bytes);
        if (k < skip || k >= skip + tb) return;
        uint8_t& m = vram()[at + i / (size_t{cols} * fi.bytes) * pitch + i / fi.bytes % cols * tb + k - skip];
        const bool none = aspect == abi::kPipeCopyDepth && k == 3;
        if (to_mem) m = none ? 0 : static_cast<uint8_t>(~v);
        else if (!none) v = static_cast<uint8_t>(~m);
    });
}

abi::DrmReq read_pixels(const Client& c, uint32_t handle, uint32_t level, const P::Rect& r) {
    abi::DrmReq q{};
    q.op = static_cast<uint32_t>(abi::DrmOp::kReadPixels), q.handle = handle, q.levels = level;
    q.x = r.x, q.y = r.y, q.width = r.w, q.height = r.h, q.cs_shm_id = c.shm, q.cs_shm_off = 4096;
    return q;
}

P::Rect part(std::mt19937& rng, uint32_t w, uint32_t h) {
    const auto x = static_cast<uint32_t>(rng() % w), y = static_cast<uint32_t>(rng() % h);
    return {x, y, 1 + static_cast<uint32_t>(rng() % (w - x)), 1 + static_cast<uint32_t>(rng() % (h - y))};
}

// Reads of a level of a texture in the driver's layout (inverted), or of level 0 in padded linear rows
void pixels(Client& c, std::mt19937& rng, bool inverted) {
    constexpr PipeFmt kFmts[] = {PipeFmt::kR16Float, PipeFmt::kB8G8R8A8Unorm, PipeFmt::kR32G32Uint, PipeFmt::kR32G32B32A32Float, PipeFmt::kZ24UnormS8Uint};
    const PipeFmt f = kFmts[rng() % std::size(kFmts)];
    const Image img = image(c, f, 40 + static_cast<uint32_t>(rng() % 90), 40 + static_cast<uint32_t>(rng() % 90), 1, 3);
    if (!check_bo(img.bo)) return;
    for (uint64_t i = 0; i < img.size; ++i) vram()[img.bo.vram_off + i] = static_cast<uint8_t>(rng());
    const uint32_t level = inverted ? static_cast<uint32_t>(rng() % 3) : 0, bytes = P::fmt_info(f).bytes, out = bytes < 4 ? 4 : bytes;
    const uint32_t lw = img.t.width >> level;
    const P::Rect r = part(rng, lw, img.t.height >> level);
    const int32_t rc = c.call(read_pixels(c, img.bo.handle, level, r));
    bool ok = rc >= 0;
    for (uint32_t y = 0; y < r.h; ++y)
        for (uint32_t x = 0; x < r.w; ++x)
            for (uint32_t k = 0; k < out; ++k) {
                const uint8_t v = vram()[img.bo.vram_off + P::linear_offset(img.t, level, 0) + (r.y + y) * uint64_t{P::linear_pitch(img.t, level)} +
                                         (r.x + x) * uint64_t{bytes} + k];
                ok &= c.mem()[4096 + (size_t{y} * r.w + x) * out + k] == (k < bytes ? static_cast<uint8_t>(inverted ? ~v : v) : 0);
            }
    check(ok, inverted ? "pixels of a texture in the driver's layout" : "pixels of a texture in padded rows");
    if (!ok) printf("  pixels fmt %u level %u %ux%u rc %d\n", static_cast<uint32_t>(f), level, img.t.width, img.t.height, rc);
    c.close(img.bo.handle);
}

// Depth buffers of windows have no typed texture
void depth_buffer(Client& c, std::mt19937& rng) {
    const bool z16 = rng() & 1, to_buf = rng() & 1;
    const uint32_t w = 30 + static_cast<uint32_t>(rng() % 60), h = 20 + static_cast<uint32_t>(rng() % 60), bytes = z16 ? 2 : 4;
    abi::DrmReq q{};
    q.flags = (z16 ? abi::kGemFlagDepth : abi::kGemFlagDepth24S8) | abi::kGemFlagVram, q.width = w, q.height = h;
    const abi::DrmResp zs = c.create(q), buf = buffer(c, w * h * bytes);
    if (!check_bo(zs) || !check_bo(buf)) return;
    uint8_t *z = vram() + zs.vram_off, *b = vram() + buf.vram_off;
    for (uint32_t i = 0; i < w * h * bytes; ++i) z[i] = static_cast<uint8_t>(rng()), b[i] = static_cast<uint8_t>(rng());
    const P::Rect r = part(rng, w, h);
    g_refuse = -1;
    bool ok = c.call(c.stream({to_buf ? abi::kPipeCopyToBuffer : 0, zs.handle, 0, 0, r.x, r.y, r.w, r.h, 1, buf.handle, 0, r.w * bytes, r.w * r.h * bytes})) >= 0;
    for (uint32_t y = 0; y < r.h; ++y)
        for (uint32_t i = 0; i < r.w * bytes; ++i) ok &= b[size_t{y} * r.w * bytes + i] == static_cast<uint8_t>(~z[(size_t{r.y + y} * w + r.x) * bytes + i]);
    check(ok, "copy of a depth buffer");
    ok = c.call(read_pixels(c, zs.handle, 0, r)) >= 0;
    for (uint32_t i = 0; i < r.w * r.h; ++i)
        for (uint32_t k = 0; k < 4; ++k) ok &= c.mem()[4096 + i * 4 + k] == (k < bytes ? static_cast<uint8_t>(~z[(size_t{r.y + i / r.w} * w + r.x + i % r.w) * bytes + k]) : 0);
    check(ok, "pixels of a depth buffer");
    c.close(zs.handle), c.close(buf.handle);
}

void set_mode(Mode m) {
    const bool gpu = m == kDriver || m == kRefusing || m == kPadded;
    g_own_layout = own(m);
    g_card.pipe_tex_row_align = padded(m) ? 256 : 0;
    g_card.pipe_tex_copy = m < kOwnCopy ? nullptr : tex_copy;
    g_card.pipe_copy = !gpu ? nullptr : +[](fb::FbDev*, uint64_t d, uint64_t s, uint64_t n) {
        if (refused()) return false;
        return ++g_linear, memcpy(vram() + d, vram() + s, n), true;
    };
    g_card.pipe_copy_rows = !gpu ? nullptr : +[](fb::FbDev*, uint64_t d, uint64_t dp, uint64_t s, uint64_t sp, uint32_t row, uint32_t rows) {
        if (refused()) return false;
        for (uint32_t r = 0; r < rows; ++r) memcpy(vram() + d + r * dp, vram() + s + r * sp, row);
        return ++g_rows, true;
    };
}

// What the driver refuses and nobody else can do ends with an error and is listed with the driver's reason
void refusals(Client& c) {
    set_mode(kOwnRefusing), g_refuse = -1;
    const Image a = image(c, PipeFmt::kR8G8B8A8Unorm, 32, 32, 1, 1), b = image(c, PipeFmt::kR8G8B8A8Unorm, 32, 32, 1, 1);
    const abi::DrmResp buf = buffer(c, 4096);
    if (!check_bo(a.bo) || !check_bo(b.bo) || !check_bo(buf)) return;
    const fb::FbDev card = g_card;
    g_card.pipe_tex_copy = nullptr;
    g_card.pipe_tex_write = [](fb::FbDev* d, const P::Texture&, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const void*) {
        return d->pipe_reason = "no writes", false;
    };
    g_card.pipe_clear = [](fb::FbDev* d, P::State&, const P::Clear&) { return d->pipe_reason = "no clears", false; };
    g_card.pipe_blit = [](fb::FbDev* d, const P::Surface&, const P::Rect&, const P::Surface&, const P::Rect&, abi::PipeFilter, bool, bool) {
        return d->pipe_reason = "no blits", false;
    };
    const auto refused = [&](const abi::DrmReq& q, const char* entry) {
        const auto listed = [&] {
            gpu::Vec<char> v;
            gpusrv::pipe_sw_stats(v), (void)v.push('\0');
            return strstr(v.data(), entry) != nullptr;
        };
        const bool before = listed();
        check(!before && c.call(q) < 0 && listed(), entry);
    };
    const uint32_t ha = a.bo.handle, hb = b.bo.handle;
    check(c.call(c.stream({1, abi::kPipeNone, 0, 0, ha, 0, 0}, GpuCmdOp::kPipeSetTargets)) >= 0, "targets");
    refused(c.stream({abi::kPipeClearColor, 0, 0, 0, 0, 0, 0}, GpuCmdOp::kPipeClear), "pipe_fail[clear:no_clears]=1");
    refused(c.stream({ha, 0, 0, 0, 0, 8, 8, hb, 0, 0, 0, 0, 8, 8, 0}, GpuCmdOp::kPipeBlit), "pipe_fail[blit:no_blits]=1");
    refused(c.stream({ha, 0, 0, hb, 0, 0, 0, 0, 8, 8, 0, 0, 8, 8, 0, 0, 32, 32, abi::kPipeBlitColor, 0}, GpuCmdOp::kPipeBlitRegion), "pipe_fail[blit:no_blits]=2");
    refused(c.stream({0, ha, 0, 0, 0, 0, 8, 8, 1, buf.handle, 0, 32, 256}), "pipe_fail[copy:no_writes]=1");
    g_card.pipe_tex_copy = card.pipe_tex_copy, g_card.pipe_tex_write = card.pipe_tex_write;
    g_card.pipe_clear = card.pipe_clear, g_card.pipe_blit = card.pipe_blit;
    c.close(ha), c.close(hb), c.close(buf.handle);
}

// An unsuccessful conversion must leave the original layout usable. Once
// successful, even a different view of the BO must see the same linear data.
void multisample(Client& c) {
    const auto caps = g_card.pipe_caps;
    g_card.pipe_caps = [](fb::FbDev*, abi::PipeCaps& c) { c.sample_counts = 1 | 4; };
    g_card.pipe_ms_linearize = [](fb::FbDev*, const P::Texture&) { return false; };
    set_mode(kOwnLayout);
    abi::DrmReq req{};
    req.flags = abi::kGemFlagTexture, req.width = 64, req.height = 32, req.depth = 2, req.pitch = 4;
    req.target = static_cast<uint32_t>(abi::PipeTexTarget::k2DArray);
    req.fmt = static_cast<uint32_t>(PipeFmt::kZ32FloatS8X24Uint);
    const auto bo = c.create(req);
    const auto view = [&](gpusrv::BoView& v, gpusrv::BoUse use = gpusrv::BoUse::kGeneral) {
        return gpusrv::bo_view(&g_card, bo.handle, {mock::g_kernel.files[c.pid]}, v, use);
    };
    gpusrv::BoView before, after;
    constexpr auto linear = gpusrv::BoUse::kLinear;
    check(view(before) && before.tex.driver_layout && before.size >= 64 * 32 * 2 * 4 * 8, "space for packed MS planes");
    check(!view(after, linear) && view(after) && after.tex.driver_layout && after.tex.serial == before.tex.serial,
          "failed conversion keeps the tiled layout");
    g_card.pipe_ms_linearize = [](fb::FbDev*, const P::Texture& t) {
        if (t.samples != 4 || t.depth != 2 || t.mem.size < P::linear_offset(t, 1, 0)) return false;
        memset(vram() + t.mem.vram, 42, P::linear_offset(t, 1, 0));
        return true;
    };
    check(view(after, linear) && !after.tex.driver_layout && after.tex.serial != before.tex.serial &&
          after.cpu[64 * 32 * 2 * 4 * 8 - 1] == 42, "linear conversion publishes all planes and invalidates views");
    g_card.pipe_ms_linearize = [](fb::FbDev*, const P::Texture&) { return false; };
    check(view(before, linear) && !before.tex.driver_layout && before.tex.serial == after.tex.serial, "convert only once");
    c.close(bo.handle);
    g_card.pipe_ms_linearize = nullptr;
    g_card.pipe_caps = caps;
}

// Three pages outside the CPU aperture, straddling the 32-bit offset limit.
void high_vram(Client& c) {
    set_mode(kPaddedCpu);
    constexpr uint64_t limit = uint64_t{1} << 32;
    static uint8_t pages[3 * 4096];
    g_card.high_start = limit - 4096, g_card.high_end = limit + 8192;
    g_card.high_write = [](fb::FbDev* d, uint64_t off, const void* src, uint32_t n) {
        if (off < d->high_start || off >= d->high_end || n > d->high_end - off) return false;
        auto* p = pages + (off - d->high_start);
        src ? memcpy(p, src, n) : memset(p, 0, n);
        return true;
    };
    g_card.high_read = [](fb::FbDev* d, uint64_t off, void* dst, uint32_t n) {
        if (off < d->high_start || off >= d->high_end || n > d->high_end - off) return false;
        return memcpy(dst, pages + (off - d->high_start), n), true;
    };
    auto make = [&] { return image(c, PipeFmt::kB8G8R8A8Unorm, 16, 16, 1, 1).bo; };
    auto unmapped = [&](const abi::DrmResp& bo, uint64_t off) {
        gpusrv::BoView v;
        return bo.handle && !bo.vram_off && gpusrv::bo_view(&g_card, bo.handle, {mock::g_kernel.files[c.pid]}, v) &&
               v.in_vram && v.high && !v.cpu && v.vram == off;
    };
    // A hybrid driver needs a CPU mapping even when the high heap is empty.
    g_card.pipe_draw_supported = [](fb::FbDev*, const P::State&, const P::Draw&) { return false; };
    const auto hybrid = make();
    gpusrv::BoView view;
    check(check_bo(hybrid) && gpusrv::bo_view(&g_card, hybrid.handle, {mock::g_kernel.files[c.pid]}, view) &&
          view.cpu == vram() + hybrid.vram_off && !view.high, "hybrid texture is CPU-visible");
    c.close(hybrid.handle);
    g_card.pipe_draw_supported = nullptr;
    const auto a = make(), b = make(), low = make(), visible = make(), buf = buffer(c, 4096);
    check(unmapped(a, limit) && unmapped(b, limit + 4096) && unmapped(low, limit - 4096), "GPU-only texture offsets");
    check(check_bo(visible) && check_bo(buf), "full high heap falls back to visible memory");
    const uint32_t h = b.handle;
    check(c.call(c.stream({h, 0, 0, 2, 3, 1, 2, 11, 22}, GpuCmdOp::kTexWrite)) >= 0, "unmapped texture upload");
    const auto copy = [&](uint32_t flags) {
        return c.call(c.stream({flags, h, 0, 0, 2, 3, 1, 2, 1, buf.handle, 0, 8, 16})) >= 0;
    };
    auto* words = reinterpret_cast<uint32_t*>(vram() + buf.vram_off);
    check(copy(abi::kPipeCopyToBuffer) && words[0] == 11 && words[2] == 22, "staged read with padded rows");
    words[0] = 33, words[2] = 44;
    check(copy(0) && c.call(read_pixels(c, h, 0, {2, 3, 1, 2})) >= 0 &&
          abi::rd_le32(c.mem() + 4096) == 33 && abi::rd_le32(c.mem() + 4100) == 44, "staged write and pixel readback");
    check(c.call(c.stream({h, 0, 0, 0, 0, 8, 8, visible.handle, 0, 0, 0, 0, 8, 8, 0}, GpuCmdOp::kPipeBlit)) < 0,
          "software blit cannot address GPU-only memory");
    c.close(h);
    const auto reuse = make();
    check(unmapped(reuse, limit + 4096) && !abi::rd_le32(pages + 8192 + 3 * 256 + 8), "released high page is reused and cleared");
    c.close(a.handle), c.close(reuse.handle), c.close(low.handle), c.close(visible.handle), c.close(buf.handle);
}

} // namespace

fb::FbDev* fb::probe_fb(abi::IoRing&) {
    fb::FbDev& d = g_card;
    d.name = "mock", d.pixels = g_vram.data(), d.hw_present = true;
    d.width = 320, d.height = 200, d.pitch = 1280, d.bpp = 32, d.fb_bytes = 1280 * 200, d.vram_bytes = kVram;
    d.pipe_draw = [](fb::FbDev*, P::State&, const P::Draw&) { return false; };
    d.hw_read_rect = [](fb::FbDev*, uint64_t off, uint32_t level, uint32_t pitch, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t* to) {
        if (uint64_t{w} * h < 64) return false; // faster with the CPU
        for (uint32_t r = 0; r < h; ++r) memcpy(to + size_t{r} * w, vram() + off + level + (y + r) * uint64_t{pitch} + x * 4, w * 4);
        return g_read += uint64_t{w} * h * 4, true;
    };
    d.pipe_tex_size = [](fb::FbDev*, const P::Texture& t) {
        return g_own_layout ? P::linear_size(t.fmt, t.target, t.width, t.height, t.depth, t.levels) : 0;
    };
    d.pipe_zs_size = [](fb::FbDev*, PipeFmt, uint32_t, uint32_t h, uint32_t pitch) { return g_own_layout ? uint64_t{pitch} * h : 0; };
    d.pipe_tex_write = [](fb::FbDev*, const P::Texture& t, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void* p) {
        return own_rows(t, level, layer, x, y, w, h, [&](uint8_t& v, size_t i) { v = ~static_cast<const uint8_t*>(p)[i]; });
    };
    d.pipe_tex_read = [](fb::FbDev*, const P::Texture& t, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h, void* p) {
        return own_rows(t, level, layer, x, y, w, h, [&](uint8_t& v, size_t i) { static_cast<uint8_t*>(p)[i] = ~v; });
    };
    return &d;
}

int main() {
    std::thread(server_main, 0).detach();
    std::mt19937 rng(1);
    Client c(10);
    for (const Mode m : {kDriver, kRefusing, kCpu, kPadded, kPaddedCpu, kOwnLayout, kOwnCopy, kOwnRefusing}) {
        const int copies = g_linear, rows = g_rows;
        set_mode(m);
        for (int i = 0; i < 400; ++i) random_copy(c, rng, m);
        if (m == kDriver) check(g_linear > copies && g_rows > rows, "the driver copied");
        if (m == kCpu || m == kOwnLayout) turns(m);
        if (m == kOwnCopy) check(g_own >= 400, "the driver copied its own layout");
        if (own(m))
            for (int i = 0; i < 60; ++i) pixels(c, rng, true), depth_buffer(c, rng);
        if (padded(m))
            for (int i = 0; i < 60; ++i) pixels(c, rng, false);
    }
    reads(c, rng), refusals(c), multisample(c), high_vram(c);
    printf("copy_test: %d checks, %d failed, %d + %d copies by the driver\n", g_checks, g_failed, g_linear, g_rows);
    fflush(stdout);
    _Exit(g_failed != 0);
}
