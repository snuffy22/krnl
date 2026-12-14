// NVIDIA GF100 programmable shader objects: SM20 compile and code segment placement
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "prog.h"
#include "cg/sm20_cg.h"
#include "core/mem.h"

namespace fb::nvf {

Program* program_create(Device& d, const gpu::shader::Module& ir) {
    Accel& a = *d.accel;
    if (ir.stage != gpu::shader::Stage::kVertex && ir.stage != gpu::shader::Stage::kFragment) return nullptr;
    Sm20Options o;
    o.max_local_bytes = kTlsThreadBytes;
    o.color0_broadcast = ir.color0_all;
    Sm20Program sp;
    const char* err = nullptr;
    if (!sm20_compile(ir, o, sp, &err)) return nullptr;
    const uint64_t bytes = sp.code.size() * 4ull;
    // SP_START_ID must be 0x40 aligned; RangeHeap rounds sizes to 256 bytes.
    const uint64_t off = a.code_heap.alloc(bytes, 0x100);
    if (!off) return nullptr;
    Program* p = gpu::make<Program>();
    if (!p) return a.code_heap.release(off, bytes), nullptr;
    p->stage = ir.stage == gpu::shader::Stage::kVertex ? 0 : 1;
    p->off = off, p->bytes = bytes, p->gprs = static_cast<uint8_t>(sp.gprs), p->local_bytes = sp.local_bytes;
    p->cbuf_mask = sp.cbuf_mask >> 1, p->tex_mask = sp.tex_mask, p->input_mask = sp.attr_mask;
    p->clip_mask = sp.clip_mask, p->writes_depth = sp.writes_depth, p->kills = sp.kills, p->early_z = sp.early_depth;
    // The range may have held code of a destroyed program that earlier draws still run: drain, then upload
    // in stream order; pipe_draw issues the code MEM_BARRIER.
    {
        Pb pb(d, 2);
        if (!pb.ok()) return program_destroy(d, p), nullptr;
        pb.imm(k3d, 0x0110, 0);
    }
    m2mf_push(d, a.code.vram + off, sp.code.data(), static_cast<uint32_t>(bytes));
    a.code_dirty = true;
    return p;
}

void program_destroy(Device& d, Program* p) {
    if (!p) return;
    pipe_forget(d, p);
    d.accel->code_heap.release(p->off, p->bytes);
    gpu::destroy(p);
}

} // namespace fb::nvf
