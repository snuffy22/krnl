// Buffers that a program shares with the GPU (docs/gpu-shared-memory.md), used through the requests of /dev/dri/card0:
// contents in every use, the caches of both sides, lifetime and limits. "shmbuf leave" ends while the GPU still writes,
// "shmbuf hold" waits until gpu-srv is gone and then uses its pages, "shmbuf speed" measures transfers of images.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "vk/vk_int.h"
#include "core/shader/ir.h"
#include "common/ring_client.h"
#include "abi/endian.h"
#include "libc/stdio.h"
#include "libc/stdlib.h"
#include "libc/string.h"
#include "libc/time.h"
#include "libc/unistd.h"

namespace S = gpu::shader;
using abi::GpuCmdOp;
using abi::PipeFmt;
using gpu::Vec;

namespace {

constexpr uint32_t kMiB = 1u << 20;
int checks;

void check(bool ok, const char* what, long got = 0) {
    ++checks;
    if (!ok) {
        printf("FAIL %s (%ld) after %d checks\n", what, got, checks);
        fflush(stdout);
        exit(1); // Later checks may need a mapping or fence that failed.
    }
}
uint64_t us() { return vki::host_now_us(); }

abi::IoRing g_ring;
vki::Conn g_conn;
Vec<uint32_t> g_cs;
uint32_t g_fence;

template<class... T> void cmd(GpuCmdOp op, T... args) {
    g_cs.push(abi::gpu_cmd_hdr(op, static_cast<uint16_t>(1 + sizeof...(args))));
    (g_cs.push(static_cast<uint32_t>(args)), ...);
}
int32_t submit() {
    if (g_cs.empty()) return 0;
    vki::Window w;
    uint8_t* p = w.payload();
    abi::DrmReq r{};
    r.op = static_cast<uint32_t>(abi::DrmOp::kCsSubmit), r.cs_shm_id = w.id, r.cs_shm_off = sizeof(r);
    r.cs_bytes = static_cast<uint32_t>(g_cs.size() * 4);
    if (r.cs_bytes > w.payload_bytes()) return abi::kErrInval;
    for (size_t i = 0; i < g_cs.size(); ++i) abi::wr_le32(p + i * 4, g_cs[i]);
    g_cs.clear();
    abi::DrmResp a{};
    return w.call(r, &a) ? 0 : a.status ? a.status : -1;
}
// Submits the commands with a fence behind them
uint32_t fence() {
    cmd(GpuCmdOp::kPipeQueryBegin, ++g_fence, abi::PipeQueryType::kFence, 0), cmd(GpuCmdOp::kPipeQueryEnd, g_fence);
    const int32_t r = submit();
    if (r) check(false, "submit", r);
    return g_fence;
}
bool passed(uint32_t f, bool& lost) {
    vki::Window w;
    const uint8_t* res = w.payload();
    abi::DrmReq r{};
    r.op = static_cast<uint32_t>(abi::DrmOp::kPipeQuery), r.handle = f, r.cs_shm_id = w.id, r.cs_shm_off = sizeof(r);
    lost = !w.call(r, nullptr) || abi::rd_le32(res + 4) == abi::kPipeQueryLost;
    return lost || abi::rd_le32(res + 4) == abi::kPipeQueryReady;
}
bool wait(uint32_t f) {
    const uint64_t t = us();
    for (bool lost; us() - t < 20000000;)
        if (passed(f, lost)) return cmd(GpuCmdOp::kPipeQueryDestroy, f), !lost;
    return false;
}
void finish(const char* what) { check(wait(fence()), what); }

struct Buf {
    uint32_t handle = 0, shm = 0;
    uint32_t* p = nullptr;
    int32_t status = 0;

    bool make(uint32_t bytes, bool shared = true) {
        abi::DrmReq r{};
        r.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate), r.width = bytes;
        r.flags = abi::kGemFlagBuffer | (shared ? abi::kGemFlagShm : 0);
        abi::DrmResp a{};
        const bool ok = vki::drm_call(r, &a);
        status = a.status;
        if (!ok) return false;
        handle = a.handle, shm = a.shm_id;
        if (!shared) return true;
        uint64_t va = 0;
        abi::Sqe q = usr::make_sqe(abi::OpCode::kShmMap, shm, 0, 0, 0, 1);
        q.aux[0] = reinterpret_cast<uintptr_t>(&va);
        if (!shm || (status = usr::ring_call(g_ring, q)) != 0) return close(), false;
        return p = reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(va)), true;
    }
    void close() { // the mapping stays
        if (!handle) return;
        abi::DrmReq r{};
        r.op = static_cast<uint32_t>(abi::DrmOp::kGemClose), r.handle = handle;
        check(vki::drm_call(r, nullptr), "gem close"), handle = 0;
    }
    void unmap() {
        if (p) check(usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kShmUnmap, shm, 0, 0, 0, 1)) == 0, "unmap");
        p = nullptr;
    }
    void drop() { close(), unmap(); }
};

uint32_t image(uint32_t w, uint32_t h, PipeFmt fmt) {
    abi::DrmReq r{};
    r.op = static_cast<uint32_t>(abi::DrmOp::kGemCreate), r.flags = abi::kGemFlagTexture, r.width = w, r.height = h;
    r.fmt = static_cast<uint32_t>(fmt), r.target = static_cast<uint32_t>(abi::PipeTexTarget::k2D);
    abi::DrmResp a{};
    return vki::drm_call(r, &a) ? a.handle : 0;
}
void image_close(uint32_t h) {
    Buf b;
    b.handle = h, b.close();
}
void copy_image(bool to_buffer, uint32_t tex, uint32_t w, uint32_t h, uint32_t texel, uint32_t buf, uint32_t off = 0) {
    cmd(GpuCmdOp::kPipeCopyTexBuffer, to_buffer ? abi::kPipeCopyToBuffer : 0, tex, 0, 0, 0, 0, w, h, 1, buf, off, w * texel, w * h * texel);
}

void shader(uint32_t id, const S::Module& m) {
    const char* err = nullptr;
    check(!m.failed() && S::validate(m, &err), err ? err : "shader module");
    Vec<uint8_t> w;
    check(S::serialize(m, w), "serialize");
    g_cs.push(abi::gpu_cmd_hdr(GpuCmdOp::kPipeShaderCreate, static_cast<uint16_t>(3 + (w.size() + 3) / 4)));
    g_cs.push(id), g_cs.push(static_cast<uint32_t>(w.size()));
    for (size_t i = 0; i < w.size(); i += 4) {
        uint32_t v = 0;
        memcpy(&v, &w[i], w.size() - i < 4 ? w.size() - i : 4), g_cs.push(v);
    }
    const int32_t r = submit();
    check(!r, "shader", r);
}

enum : uint32_t { kCsWords = 1, kCsTexels, kVs, kFs };
constexpr uint32_t kGroup = 64;

S::Src x(S::Src s) { return s.swizzle = S::swz_rep(0), s; }
S::Src y(S::Src s) { return s.swizzle = S::swz_rep(1), s; }
S::Src z(S::Src s) { return s.swizzle = S::swz_rep(2), s; }
S::Src w(S::Src s) { return s.swizzle = S::swz_rep(3), s; }
constexpr S::Dst kMem1{S::File::kNone, 1, false, 0, 0, S::kNoRel};

// out[i * c0.y + c0.w] = in[i * c0.z] + c0.x after c1.x turns of a loop; offsets in bytes
void cs_words() {
    S::Module m;
    m.stage = S::Stage::kCompute, m.local_size[0] = kGroup;
    m.sbuf(0, false), m.sbuf(1, true), m.cbuf(0, 2);
    const uint32_t id = m.input(S::Sem::kGlobalId, 0, S::Interp::kFlat, 1), t = m.temp(), v = m.temp(), n = m.temp(), a = m.temp();
    const S::Src zero = S::msrc(m.imm_u(0, 1, 1664525, 0)), one = y(zero), mul = z(zero);
    m.emit(S::Op::kIMul, S::rdst(a, 1), x(S::isrc(id)), z(S::csrc(0, 0)));
    m.emit(S::Op::kLdG, S::rdst(v, 1), x(S::rsrc(a))).unit = 0;
    m.emit(S::Op::kMov, S::rdst(n, 1), x(zero)), m.emit(S::Op::kMov, S::rdst(t, 1), x(S::rsrc(v)));
    m.emit(S::Op::kLoop);
    m.emit(S::Op::kUGe, S::rdst(a, 1), x(S::rsrc(n)), x(S::csrc(0, 1)));
    m.emit(S::Op::kIf, {}, x(S::rsrc(a))), m.emit(S::Op::kBreak), m.emit(S::Op::kEndIf);
    m.emit(S::Op::kIMul, S::rdst(t, 1), x(S::rsrc(t)), mul), m.emit(S::Op::kIAdd, S::rdst(t, 1), x(S::rsrc(t)), one);
    m.emit(S::Op::kIAdd, S::rdst(n, 1), x(S::rsrc(n)), one);
    m.emit(S::Op::kEndLoop);
    m.emit(S::Op::kAnd, S::rdst(t, 1), x(S::rsrc(t)), y(S::csrc(0, 1))); // c1.y = 0 keeps the loop and leaves the value
    m.emit(S::Op::kIAdd, S::rdst(v, 1), x(S::rsrc(v)), x(S::rsrc(t))), m.emit(S::Op::kIAdd, S::rdst(v, 1), x(S::rsrc(v)), x(S::csrc(0, 0)));
    m.emit(S::Op::kIMul, S::rdst(a, 1), x(S::isrc(id)), y(S::csrc(0, 0))), m.emit(S::Op::kIAdd, S::rdst(a, 1), x(S::rsrc(a)), w(S::csrc(0, 0)));
    m.emit(S::Op::kStG, kMem1, x(S::rsrc(a)), x(S::rsrc(v))).unit = 1;
    shader(kCsWords, m);
}
// texel buffer image[i] = texel buffer texture[i]
void cs_texels() {
    S::Module m;
    m.stage = S::Stage::kCompute, m.local_size[0] = kGroup;
    m.sampler(0, S::TexTarget::kBuffer, S::TexRet::kUint), m.image(0, S::TexTarget::kBuffer, S::TexRet::kUint, true);
    const uint32_t id = m.input(S::Sem::kGlobalId, 0, S::Interp::kFlat, 1), v = m.temp();
    S::Inst& f = m.emit(S::Op::kTxf, S::rdst(v), x(S::isrc(id)), S::msrc(m.imm_u(0, 0, 0, 0)));
    f.unit = 0, f.target = S::TexTarget::kBuffer;
    S::Inst& s = m.emit(S::Op::kStImg, {S::File::kNone, S::kMaskAll, false, 0, 0, S::kNoRel}, x(S::isrc(id)), S::rsrc(v));
    s.unit = 0, s.target = S::TexTarget::kBuffer;
    shader(kCsTexels, m);
}
// colour = (vertex value, constant, texel of a buffer, word of a storage buffer)
void draw_shaders() {
    S::Module v;
    v.stage = S::Stage::kVertex;
    const uint32_t ip = v.input(S::Sem::kGeneric, 0), ic = v.input(S::Sem::kGeneric, 1);
    const uint32_t op = v.output(S::Sem::kPosition), oc = v.output(S::Sem::kGeneric, 0);
    v.emit(S::Op::kMov, S::odst(op), S::isrc(ip)), v.emit(S::Op::kMov, S::odst(oc), S::isrc(ic));
    shader(kVs, v);

    S::Module m;
    m.stage = S::Stage::kFragment;
    const uint32_t i = m.input(S::Sem::kGeneric, 0, S::Interp::kFlat), o = m.output(S::Sem::kColor), t = m.temp(), zero = m.imm_u(0, 0, 0, 0);
    m.cbuf(0, 1), m.sampler(0, S::TexTarget::kBuffer, S::TexRet::kUint);
    m.emit(S::Op::kMov, S::odst(o, 1), x(S::isrc(i))), m.emit(S::Op::kMov, S::odst(o, 2), x(S::csrc(0, 0)));
    S::Inst& f = m.emit(S::Op::kTxf, S::rdst(t), S::msrc(zero), S::msrc(zero));
    f.unit = 0, f.target = S::TexTarget::kBuffer;
    m.emit(S::Op::kMov, S::odst(o, 4), x(S::rsrc(t)));
    if (g_conn.pipe.max_gfx_storage_bufs) m.sbuf(0, false), m.emit(S::Op::kLdG, S::rdst(t, 1), S::msrc(zero)).unit = 0;
    m.emit(S::Op::kMov, S::odst(o, 8), x(S::rsrc(t)));
    shader(kFs, m);
}

void dispatch(uint32_t in, uint32_t out, uint32_t words, uint32_t add, uint32_t out_step = 4, uint32_t out_at = 0, uint32_t turns = 0) {
    cmd(GpuCmdOp::kPipeBindCompute, kCsWords);
    cmd(GpuCmdOp::kPipeSetStorageBuffer, 2, 0, in, 0, words * 4), cmd(GpuCmdOp::kPipeSetStorageBuffer, 2, 1, out, 0, words * out_step);
    cmd(GpuCmdOp::kPipeSetConstants, 2, 0, 32, add, out_step, 4, out_at, turns, 0, 0, 0);
    cmd(GpuCmdOp::kPipeDispatch, (words + kGroup - 1) / kGroup, 1, 1);
}

// Loop turns that keep the GPU busy for about 20 ms per dispatch
uint32_t g_turns = 1000;
void calibrate(const Buf& a, const Buf& b) {
    for (;; g_turns *= 2) {
        const uint64_t t = us();
        dispatch(a.handle, b.handle, kGroup, 0, 4, 0, g_turns), finish("calibration");
        if (us() - t > 20000 || g_turns > 1u << 28) break;
    }
    printf("%u turns for 20 ms\n", g_turns);
}
void busy(const Buf& a, const Buf& b, uint32_t ms) {
    for (uint32_t i = 0; i < ms; i += 20) dispatch(a.handle, b.handle, kGroup, 0, 4, 0, g_turns);
}

void transfers() {
    Buf a, b, v;
    check(a.make(3 * kMiB) && b.make(3 * kMiB + 100) && v.make(3 * kMiB, false), "buffers");
    long bad = 0;
    for (uint32_t i = 0; i < 3 * kMiB / 4; ++i) bad += a.p[i] || b.p[i];
    check(!bad, "filled with 0", bad);
    for (uint32_t i = 0; i < 3 * kMiB / 4; ++i) a.p[i] = i * 2654435761u;
    cmd(GpuCmdOp::kPipeCopyBuffer, v.handle, 0, a.handle, 0, 3 * kMiB), cmd(GpuCmdOp::kPipeCopyBuffer, b.handle, 100, v.handle, 0, 3 * kMiB);
    finish("copies"), bad = 0;
    for (uint32_t i = 0; i < 3 * kMiB / 4; ++i) bad += b.p[i + 25] != i * 2654435761u;
    check(!bad, "shared to ordinary to shared", bad);

    const uint32_t t = image(512, 512, PipeFmt::kR8G8B8A8Uint);
    for (uint32_t round = 0; round < 8; ++round) {
        for (uint32_t i = 0; i < 512 * 512; ++i) a.p[i] = i * 40503u + round;
        copy_image(false, t, 512, 512, 4, a.handle), copy_image(true, t, 512, 512, 4, b.handle), finish("image copies"), bad = 0;
        for (uint32_t i = 0; i < 512 * 512; ++i) bad += b.p[i] != i * 40503u + round;
        check(!bad, "shared to image to shared", bad);
    }
    image_close(t), a.drop(), b.drop(), v.drop();
}

// The caches of the GPU must not keep what the CPU replaces
void cache_lines() {
    Buf a, b;
    check(a.make(64 * 1024) && b.make(64 * 1024), "buffers");
    long bad = 0, bad_run = 0, lost = 0;
    for (uint32_t round = 1; round <= 2000; ++round) { // the same line read by two dispatches, written between them
        const uint32_t n = round & 1 ? 8 : 4096;
        for (uint32_t i = 0; i < n; ++i) a.p[i] = round << 16 | i;
        dispatch(a.handle, b.handle, n < kGroup ? kGroup : n, round), finish("dispatch");
        for (uint32_t i = 0; i < n; ++i) bad += b.p[i] != (round << 16 | i) + round;
    }
    check(!bad, "storage buffer, written between dispatches", bad);

    memset(a.p, 0, 64 * 1024), memset(b.p, 0, 64 * 1024);
    for (uint32_t round = 1; round <= 300; ++round) { // the CPU writes one half of the lines while the GPU reads the other
        for (uint32_t i = 0; i < kGroup; ++i) a.p[i * 2] = round * 1000 + i;
        cmd(GpuCmdOp::kPipeBindCompute, kCsWords);
        uint32_t f = 0;
        for (uint32_t half = 0; half < 2; ++half) {
            cmd(GpuCmdOp::kPipeSetStorageBuffer, 2, 0, a.handle, 0, 4096), cmd(GpuCmdOp::kPipeSetStorageBuffer, 2, 1, b.handle, half * 4096, 4096);
            cmd(GpuCmdOp::kPipeSetConstants, 2, 0, 32, 0, 4, 4, 0, half ? 0 : g_turns / 40, 0, 0, 0);
            cmd(GpuCmdOp::kPipeDispatch, 2, 1, 1);
            f = fence();
            if (!half) for (uint32_t i = 0; i < kGroup; ++i) a.p[i * 2 + 1] = round * 2000 + i;
        }
        check(wait(f), "both halves");
        for (uint32_t i = 0; i < kGroup; ++i)
            bad_run += b.p[i * 2] != round * 1000 + i || b.p[1024 + i * 2] != round * 1000 + i || b.p[1025 + i * 2] != round * 2000 + i;
    }
    check(!bad_run, "read by a dispatch queued after the write, the line in use before", bad_run);

    for (uint32_t i = 0; i < kGroup; ++i) a.p[i] = i;
    for (uint32_t round = 1; round <= 300; ++round) { // the GPU writes the even words, the CPU the odd ones
        dispatch(a.handle, b.handle, kGroup, round, 8, 0, g_turns / 40);
        const uint32_t f = fence();
        for (uint32_t i = 0; i < kGroup; ++i) b.p[i * 2 + 1] = round * 3000 + i;
        check(wait(f), "even words");
        for (uint32_t i = 0; i < kGroup; ++i) lost += b.p[i * 2] != round + i || b.p[i * 2 + 1] != round * 3000 + i;
    }
    check(!lost, "lines that both sides write", lost);
    a.drop(), b.drop();
}

uint32_t f32(float f) { return __builtin_bit_cast(uint32_t, f); }

void draws() {
    Buf vb, ib, cb, tb, sb, out, args;
    check(vb.make(4096) && ib.make(256) && cb.make(256) && tb.make(256) && sb.make(256) && out.make(64 * 1024) && args.make(64), "buffers");
    const uint32_t rt = image(16, 16, PipeFmt::kR32G32B32A32Uint);
    check(rt, "target");
    for (uint32_t i = 0; i < 8; ++i) { // two quads: x, y, z, w, value
        vb.p[i * 5] = f32(i & 1 ? 1.f : -1.f), vb.p[i * 5 + 1] = f32(i & 2 ? 1.f : -1.f), vb.p[i * 5 + 2] = f32(0.5f), vb.p[i * 5 + 3] = f32(1.f);
        abi::wr_le32(reinterpret_cast<uint8_t*>(args.p) + 4 * (i & 3), 1);
    }
    cmd(GpuCmdOp::kPipeBindShaders, kVs, kFs);
    cmd(GpuCmdOp::kPipeSetTargets, 1, abi::kPipeNone, 0, 0, rt, 0, 0);
    cmd(GpuCmdOp::kPipeSetViewport, f32(0), f32(0), f32(16), f32(16), f32(0), f32(1));
    cmd(GpuCmdOp::kPipeSetVertexBuffer, 0, vb.handle, 0, 20, 0);
    cmd(GpuCmdOp::kPipeSetVertexAttribs, 2, 0, 0, PipeFmt::kR32G32B32A32Float, 0, 1, 0, PipeFmt::kR32Uint, 16);
    cmd(GpuCmdOp::kPipeSetIndexBuffer, ib.handle, 0, 2, 0, 0);
    cmd(GpuCmdOp::kPipeBindConstBuffer, 1, 0, cb.handle, 0, 256);
    cmd(GpuCmdOp::kPipeSetTexBuffer, 1, 0, tb.handle, PipeFmt::kR32Uint, 0, 64);
    const bool storage = g_conn.pipe.max_gfx_storage_bufs;
    if (storage) cmd(GpuCmdOp::kPipeSetStorageBuffer, 1, 0, sb.handle, 0, 256);
    long bad[5] = {};
    auto* idx = reinterpret_cast<uint16_t*>(ib.p);
    for (uint32_t r = 1; r <= 1000; ++r) {
        const uint32_t q = r % 2 * 4;
        for (uint32_t i = 0; i < 4; ++i) idx[i] = static_cast<uint16_t>(q + i), vb.p[(q + i) * 5 + 4] = r * 7;
        cb.p[0] = r * 11, tb.p[0] = r * 13, sb.p[0] = r * 17;
        cmd(GpuCmdOp::kPipeDrawIndexed, abi::PipePrim::kTriangleStrip, 0, 4, 0, 1, 0);
        copy_image(true, rt, 16, 16, 16, out.handle), finish("draw");
        for (uint32_t i = 0; i < 256; ++i) {
            const uint32_t* c = out.p + i * 4;
            bad[0] += c[0] != r * 7, bad[1] += c[1] != r * 11, bad[2] += c[2] != r * 13, bad[3] += c[3] != r * (storage ? 17 : 13);
        }
    }
    check(!bad[0], "vertices and indices", bad[0]), check(!bad[1], "constants", bad[1]), check(!bad[2], "texel buffer", bad[2]);
    check(!bad[3], "storage buffer of a draw", bad[3]);

    // Navi 23 compute submissions wait for completion. Exercise retirement
    // with an asynchronous graphics reader of a shared index buffer instead.
    if (!strcmp(g_conn.driver, "amd-navi23")) {
        cb.p[0] = 12345;
        cmd(GpuCmdOp::kPipeDrawIndexed, abi::PipePrim::kTriangleStrip, 0, 4, 0, 32768, 0);
        const uint32_t f = fence();
        ib.close();
        bool lost = false;
        check(!passed(f, lost), "draw pending at index buffer close");
        check(wait(f) && !lost, "draw after index buffer close");
        copy_image(true, rt, 16, 16, 16, out.handle), finish("retired draw");
        check(out.p[1] == 12345, "retired draw result");
        cmd(GpuCmdOp::kPipeSetIndexBuffer, abi::kPipeNone, 0, 2, 0, 0);
    }
    // Stream output only needs the vertex stage. The render target can live
    // outside the CPU aperture on drivers that implement capture in software.
    cmd(GpuCmdOp::kPipeSetTargets, 0, abi::kPipeNone, 0, 0);
    if (g_conn.pipe.features & abi::kPipeFeatStreamOut) {
        cmd(GpuCmdOp::kPipeSetRaster, abi::kPipeRsDiscard, 0, 0, 0, 0, 0, 0, f32(1), f32(1), 0);
        for (uint32_t r = 1; r <= 100; ++r) {
            for (uint32_t i = 0; i < 4; ++i) vb.p[i * 5 + 4] = r * 100 + i, out.p[i] = 0;
            cmd(GpuCmdOp::kPipeSetStreamOut, 1, 1, out.handle, 0, 4096, 4, static_cast<uint32_t>(S::Sem::kGeneric), 1u << 8, 0);
            cmd(GpuCmdOp::kPipeDraw, abi::PipePrim::kPoints, 0, 4, 1, 0), cmd(GpuCmdOp::kPipeSetStreamOut, 0, 0), finish("stream out");
            for (uint32_t i = 0; i < 4; ++i) bad[4] += out.p[i] != r * 100 + i;
        }
        check(!bad[4], "stream out", bad[4]), bad[4] = 0;
    }
    if (g_conn.pipe.max_cs_images) {
        for (uint32_t r = 1; r <= 100; ++r) {
            for (uint32_t i = 0; i < kGroup; ++i) tb.p[i] = r * 1000 + i;
            cmd(GpuCmdOp::kPipeBindCompute, kCsTexels), cmd(GpuCmdOp::kPipeSetTexBuffer, 2, 0, tb.handle, PipeFmt::kR32Uint, 0, kGroup);
            cmd(GpuCmdOp::kPipeSetStorageTexelBuffer, 2, 0, out.handle, PipeFmt::kR32Uint, 0, kGroup);
            cmd(GpuCmdOp::kPipeDispatchIndirect, args.handle, 0), finish("texels");
            for (uint32_t i = 0; i < kGroup; ++i) bad[4] += out.p[i] != r * 1000 + i;
        }
        check(!bad[4], "storage texel buffer, groups from a shared buffer", bad[4]);
    }
    finish("release targets");
    image_close(rt), vb.drop(), ib.drop(), cb.drop(), tb.drop(), sb.drop(), out.drop(), args.drop();
}

// Pages of a closed buffer go to nobody else while the GPU may write to them
void close_in_use() {
    constexpr uint32_t kBytes = 256 * 1024;
    Buf a, b;
    check(a.make(kBytes) && b.make(4096), "buffers");
    for (uint32_t i = 0; i < kBytes / 4; ++i) a.p[i] = i;
    long wrong = 0, dirty = 0, taken = 0;
    uint32_t early = 0;
    for (uint32_t round = 1; round <= 10; ++round) {
        Buf out, next[8];
        check(out.make(kBytes), "buffer", out.status);
        busy(a, b, 200), dispatch(a.handle, out.handle, kBytes / 4, round);
        const uint32_t f = fence();
        uint32_t* p = out.p;
        out.close();
        bool lost = false;
        early += !passed(f, lost);
        for (Buf& n : next) {
            check(n.make(kBytes), "another buffer", n.status);
            for (uint32_t i = 0; n.p && i < kBytes / 4; ++i) dirty += n.p[i] != 0, n.p[i] = ~round;
        }
        check(wait(f) && !lost, "the fence");
        for (uint32_t i = 0; i < kBytes / 4; ++i) wrong += p[i] != i + round;
        for (Buf& n : next) {
            for (uint32_t i = 0; n.p && i < kBytes / 4; ++i) taken += n.p[i] != ~round;
            n.drop();
        }
        out.unmap();
    }
    printf("closed while the GPU was busy: %u of 10\n", early);
    if (!strcmp(g_conn.driver, "amd-navi23")) printf("Navi 23 waits for compute completion at submission\n");
    else check(early || !g_conn.pipe.hw_level, "the GPU was busy");
    check(!wrong, "results in a buffer that was closed", wrong);
    check(!dirty, "new buffers are filled with 0", dirty), check(!taken, "nobody else writes to them", taken);
    a.drop(), b.drop();
}

uint32_t fill_up(uint32_t bytes, Vec<Buf>& all) {
    int32_t r = 0;
    for (;;) {
        Buf b;
        if (!b.make(bytes)) { r = b.status; break; }
        b.p[0] = static_cast<uint32_t>(all.size()), b.p[bytes / 4 - 1] = ~b.p[0];
        all.push(b);
    }
    check(r == abi::kErrNoMem, "refused as out of memory", r);
    return static_cast<uint32_t>(all.size());
}
void limits() {
    uint32_t first = 0;
    for (uint32_t round = 0; round < 3; ++round) {
        Vec<Buf> all;
        const uint32_t n = fill_up(32 * kMiB, all);
        long bad = 0;
        for (uint32_t i = 0; i < n; ++i) bad += all[i].p[0] != i || all[i].p[8 * kMiB - 1] != ~i;
        check(!bad, "each has its own pages", bad);
        Buf v;
        check(v.make(kMiB, false), "an ordinary buffer beside them", v.status), v.drop();
        for (Buf& b : all) b.drop();
        if (!round) first = n, printf("%u MiB in buffers of 32 MiB\n", n * 32);
        check(n && n == first, "the same again after closing all", n);
    }
    Vec<Buf> many;
    for (uint32_t i = 0; i < 3000; ++i) {
        Buf b;
        if (!b.make(1 + i % 9000)) { check(false, "many small buffers", i); break; }
        b.p[0] = i, many.push(b);
    }
    long bad = 0;
    for (uint32_t i = 0; i < many.size(); ++i) bad += many[i].p[0] != i;
    check(!bad, "contents of many", bad);
    for (Buf& b : many) b.drop();
}

int leave() {
    Buf a, b, out;
    if (!a.make(4096) || !b.make(4096) || !out.make(8 * kMiB)) return 1;
    calibrate(a, b);
    for (int i = 0; i < 4; ++i) busy(a, b, 500), dispatch(out.handle, out.handle, 2 * kMiB, 1), fence();
    return printf("leaving while the GPU works\n"), 0;
}

int hold() {
    Buf a, b, out;
    if (!a.make(64 * kMiB) || !b.make(4096) || !out.make(64 * kMiB)) return printf("no buffers\n"), 1;
    calibrate(a, b);
    for (uint32_t i = 0; i < 16 * kMiB; ++i) a.p[i] = i;
    printf("holding 128 MiB\n"), fflush(stdout);
    uint32_t rounds = 0;
    do { // until the server is gone, with work queued all the time
        busy(a, b, 200), dispatch(a.handle, out.handle, kMiB, ++rounds), cmd(GpuCmdOp::kPipeQueryBegin, ++g_fence, abi::PipeQueryType::kFence, 0);
        cmd(GpuCmdOp::kPipeQueryEnd, g_fence);
    } while (submit() == 0);
    printf("the server is gone after %u rounds\n", rounds);
    long bad = 0;
    for (uint32_t turn = 0; turn < 20; ++turn) { // the GPU must not write to the pages of somebody else, nor lose ours
        for (uint32_t i = 0; i < 16 * kMiB; ++i) bad += a.p[i] != i;
        for (uint32_t i = kMiB; i < 16 * kMiB; ++i) bad += out.p[i] != 0;
        vki::host_sleep_ms(500);
    }
    check(!bad, "the pages stay ours", bad);
    return printf("hold: %d checks, 0 failed\n", checks), 0;
}

uint32_t median(Vec<uint32_t>& v) {
    for (size_t i = 1; i < v.size(); ++i)
        for (size_t j = i; j && v[j - 1] > v[j]; --j) { const uint32_t t = v[j]; v[j] = v[j - 1], v[j - 1] = t; }
    return v[v.size() / 2];
}
// The program writes every texel and the GPU copies it into an image; the GPU copies it back and the program reads it
int speed() {
    printf("median us, image of RGBA8     to the image     and back\n");
    for (uint32_t side = 32; side <= 2048; side *= 2) {
        const uint32_t bytes = side * side * 4, n = bytes / 4;
        Buf b;
        const uint32_t t = image(side, side, PipeFmt::kR8G8B8A8Uint);
        if (!t || !b.make(bytes)) return printf("%u KiB refused (%d)\n", bytes / 1024, b.status), 1;
        Vec<uint32_t> up, down;
        uint32_t round = 0;
        for (const uint64_t t0 = us(); us() - t0 < 500000 || round < 5;) {
            uint64_t t1 = us();
            ++round;
            for (uint32_t i = 0; i < n; ++i) b.p[i] = i * 40503u + round;
            copy_image(false, t, side, side, 4, b.handle), finish("to the image"), up.push(static_cast<uint32_t>(us() - t1));
            b.p[round % n] = 0, t1 = us();
            copy_image(true, t, side, side, 4, b.handle), finish("from the image");
            uint32_t bad = 0;
            for (uint32_t i = 0; i < n; ++i) bad += b.p[i] != i * 40503u + round;
            down.push(static_cast<uint32_t>(us() - t1)), check(!bad, "the data", bad);
        }
        printf("%8u KiB %24u %12u\n", bytes / 1024, median(up), median(down));
        image_close(t), b.drop();
    }
    return 0;
}

} // namespace

extern "C" int main(int argc, char** argv) {
    const char* what = argc > 1 ? argv[1] : "";
    if (!vki::drm_open(g_conn)) return printf("no GPU server\n"), 1;
    usr::ring_init(g_ring);
    const bool shared = g_conn.caps & abi::kDrmCapShmBuffer, compute = g_conn.pipe.max_cs_threads >= kGroup;
    printf("%s: shared buffers %d, compute %d\n", g_conn.driver, shared, compute);
    if (!shared) return 0;
    if (!strcmp(what, "speed")) return speed();
    if (compute) cs_words();
    if (compute && g_conn.pipe.max_cs_images) cs_texels();
    if (!strcmp(what, "leave")) return compute ? leave() : 1;
    if (!strcmp(what, "hold")) return compute ? hold() : 1;
    draw_shaders(), transfers();
    if (compute) {
        Buf a, b;
        if (a.make(4096) && b.make(4096)) calibrate(a, b);
        a.drop(), b.drop(), cache_lines(), close_in_use();
    }
    draws(), limits();
    vki::drm_close();
    return printf("shmbuf: %d checks, 0 failed\n", checks), 0;
}
