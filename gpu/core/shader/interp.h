// CPU interpreter for the shader IR: 4 lanes in lockstep with per-lane execution masks
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/shader/ir.h"

// A Program is a validated Module pre-decoded once (swizzles, operand files, jump targets).
// A Machine holds the mutable per-thread state (SoA register file, constants, CF stack) and runs
// one 4-lane group at a time: a 2x2 fragment quad (lane = x + 2 y, Ddx/Ddy use the quad) or
// four vertices. Untrusted shaders are bounded by kBudget executed instructions per group:
// lanes still running when a loop back-edge exceeds it are terminated and reported as not
// completed (vertex: clipped, fragment: killed).
namespace gpu::shader::interp {

constexpr uint32_t kLanes = 4, kAllLanes = 0xf;
constexpr uint32_t kBudget = 1u << 22;

// vec4 register for 4 lanes: v[component][lane], raw 32-bit values.
struct alignas(16) Reg {
    uint32_t v[4][kLanes];
};

// Texture instruction for the sampling implementation. Sources are swizzled with float
// modifiers applied; dst receives all four components (masking is done by the interpreter).
struct TexReq {
    Op op;
    uint8_t unit;
    TexTarget target;
    TexRet ret;
    uint32_t lanes; // lanes the result is used for; all four hold valid coordinates
    bool quad;      // lanes form a 2x2 quad: implicit derivatives available
    const Reg* src[3];
    Reg* dst;
};
using TexFn = void (*)(void* user, const TexReq& req);

struct Program;

// m must have passed validate(); returns nullptr on allocation failure or malformed input.
Program* create(const Module& m);
void destroy(Program* p);

struct Info {
    Stage stage;
    uint32_t inputs, outputs, temps;
    bool kills, writes_depth, early_depth, derivs; // derivs: Ddx/Ddy or implicit-LOD texturing
    bool color0_all;                               // FS: kColor 0 goes to every render target
};
const Info& info(const Program* p);
const Io& input(const Program* p, uint32_t i);
const Io& output(const Program* p, uint32_t i);

class Machine {
public:
    Machine() = default;
    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;

    // Sizes the register file for p, zeroes temps and constants.
    bool bind(const Program* p);
    // Copies constant buffer `binding` (zero padded to its declared size, extra bytes ignored).
    void set_cbuf(uint16_t binding, const uint8_t* bytes, uint64_t n);
    void set_tex(TexFn fn, void* user) { tex_ = fn, tex_user_ = user; }

    Reg* in(uint32_t i) { return file_.data() + in_base_ + i; }
    Reg* out(uint32_t i) { return file_.data() + out_base_ + i; }

    // Runs the lanes in `lanes` (quad: fragment 2x2 quad semantics). Outputs are zeroed first.
    // Returns the lanes that completed: not killed and within the instruction budget.
    uint32_t run(uint32_t lanes, bool quad);

    // Executed instruction count of the last run (for tests and statistics).
    uint32_t executed() const { return executed_; }

private:
    struct Frame {
        uint32_t saved, alt, cont, loop;
    };
    const Program* p_ = nullptr;
    Vec<Reg> file_;     // temps | inputs | outputs
    Vec<uint32_t> uni_; // immediates | constant buffers, 4 words per vec4
    Vec<Frame> stack_;
    uint32_t in_base_ = 0, out_base_ = 0, executed_ = 0;
    TexFn tex_ = nullptr;
    void* tex_user_ = nullptr;
};

} // namespace gpu::shader::interp
