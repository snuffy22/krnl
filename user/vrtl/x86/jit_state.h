// vrtl: what translated code works on
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/vm.h"
#include "abi/vm_x86.h"
#include "libc/string.h"
#include "x87.h"

#include <stdint.h>

namespace vrtl {

class Interpreter;
struct Region;
struct JitInsn;

// The last operation that set flags: they are computed from its operands when something reads them.
enum class FlagOp : uint8_t { kNone, kAdd, kSub, kLogic, kInc, kDec, kShl, kShr, kSar, kShld, kShrd, kProduct };

struct JitState {
    static constexpr uint32_t kPageShift = 12, kLines = 2048, kLines64 = 4096, kNoPage = 0xFFFFFFFFu, kDispatchShift = 15, kDispatchSize = 1u << kDispatchShift;
    static constexpr uint64_t kNoPage64 = ~uint64_t{0};
    static constexpr uint32_t line_index(uint32_t tag) { return (tag >> kPageShift) & (kLines - 1u); }
    static constexpr uint32_t line64_index(uint64_t tag) { return static_cast<uint32_t>((tag >> kPageShift) & (kLines64 - 1u)); }

    // Offsets below the ends need no more checks for accesses of up to 4 bytes.
    struct Segment {
        uint32_t base = 0, load_end = 0, store_end = 0;
    };
    // Pages of RAM: the host's address is host plus the guest's
    struct alignas(16) Line {
        uint32_t load = kNoPage, store = kNoPage;
        uintptr_t host = 0;
    };
    struct alignas(32) Line64 {
        uint64_t load = kNoPage64, store = kNoPage64;
        uintptr_t host = 0;
        uint64_t global = 0;
    };
    static_assert(sizeof(Line) == 16 && sizeof(Line64) == 32);
    // Direct-mapped in-JIT region chaining table (keyed by (shape_id<<32)|rip on 64-bit, rip on 32-bit)
    struct Dispatch {
        uintptr_t tag = ~uintptr_t{0};
        void (*code)(JitState*) = nullptr;
    };
    static_assert(sizeof(Dispatch) == 2 * sizeof(uintptr_t));
    // Return address predictor stack (32 entries = 512 B in L1): stores expected return tag + link-slot pointer.
    static constexpr uint32_t kRasSize = 32;
    struct RasEntry {
        uintptr_t tag = ~uintptr_t{0};
        void (**slot)(JitState*) = nullptr;
    };
    static_assert(sizeof(RasEntry) == 2 * sizeof(uintptr_t));

    struct alignas(16) Sse {
        uint64_t xmm[16][2]{};
        uint32_t mxcsr = 0x1F80;
    };

    abi::x86::VmRegs g{};
    uint64_t cr2 = 0, kernel_gs_base = 0;
    uint32_t flags = 0; // FlagOp, and the bytes of its operands from bit 8 on
    uintptr_t a = 0, b = 0, c = 0;
    int32_t budget = 0;  // instructions until the code returns, counted in loops
    uint32_t failed = 0; // the access has to be left to the interpreter
    uint32_t retry = 0;       // the code returned before an instruction that the interpreter has to carry out
    uint32_t io_val = 0;      // result of JitCalls::port_in
    uint32_t irq_pending = 0; // non-zero if PIC or LAPIC has a pending interrupt
    Segment segments[6]{};
    Line* lines = tlb[0];       // active CPL TLB (tlb[0]=supervisor, tlb[1]=user)
    Line64* lines64 = tlb64[0]; // active CPL 64-bit TLB (overlaid on tlb)
    uint8_t* direct_ram = nullptr;
    uintptr_t arena_size = 0;          // guest arena limit in linux_user mode
    const uint8_t* code_map = nullptr; // 1 byte per 16 bytes of [0, ram_size), non-zero if code overlaps [va, va+3]
    const uint8_t* page_map = nullptr; // 1 byte per 16 bytes of [0, ram_size) for high RAM stores
    const void* vga_direct = nullptr;  // points to Vga::Direct when single-CPU Mode X inline writes allowed
    Dispatch* dispatch = nullptr;      // kDispatchSize entries for direct/indirect Op::CallInd tail-call chaining
    uintptr_t dispatch_tag = 0;        // high 32 bits = active (cs.base, cs.limit, shape) ID on 64-bit hosts
    uint32_t direct_end = 0;           // va < direct_end is contiguous RAM with no VGA/shown windows
    uint32_t high_end = 0;             // va < high_end is contiguous RAM (0..0xA0000 and 0x100000..ram_size)
    Interpreter* interpreter = nullptr;
    const Region* region = nullptr; // that runs
    X87 x87{};
    Sse sse{};
    RasEntry ras[kRasSize]{};
    uint32_t ras_top = 0;
    uint32_t ng_count[2]{};
    uint16_t ng_slots[2][512]{};
    uint32_t dirty_count[2]{};
    uint16_t dirty_slots[2][512]{};
    bool tlb_ready = false, tlb_is64 = false;
    union {
        Line tlb[2][kLines]{};
        Line64 tlb64[2][kLines64];
    };

    void settle(); // brings g.rflags up to date
    void select_tlb(bool user) {
        lines = tlb[user ? 1 : 0];
        lines64 = tlb64[user ? 1 : 0];
    }
    void note_dirty(uint32_t ring, uint32_t idx) {
        const uint32_t n = dirty_count[ring];
        if (n < 512u) dirty_slots[ring][n] = static_cast<uint16_t>(idx);
        dirty_count[ring] = n + 1u;
    }
    void note_non_global(uint32_t ring, uint32_t idx) {
        const uint32_t n = ng_count[ring];
        if (n < 512u) ng_slots[ring][n] = static_cast<uint16_t>(idx);
        ng_count[ring] = n + 1u;
    }
    void flush(bool mode64 = true) {
        if (!tlb_ready || tlb_is64 != mode64) {
            memset(tlb64, 0xFF, mode64 ? sizeof(tlb64) : sizeof(tlb));
            tlb_ready = true, tlb_is64 = mode64;
            dirty_count[0] = dirty_count[1] = ng_count[0] = ng_count[1] = 0;
            return;
        }
        if (!dirty_count[0] && !dirty_count[1]) return;
        for (uint32_t r = 0; r < 2; ++r) {
            const uint32_t n = dirty_count[r];
            dirty_count[r] = 0;
            if (!n) continue;
            if (n <= 512u) {
                if (mode64) {
                    for (uint32_t k = 0; k < n; ++k) {
                        Line64& l = tlb64[r][dirty_slots[r][k]];
                        l.load = l.store = kNoPage64;
                    }
                } else {
                    for (uint32_t k = 0; k < n; ++k) {
                        Line& l = tlb[r][dirty_slots[r][k]];
                        l.load = l.store = kNoPage;
                    }
                }
            } else {
                if (mode64) memset(tlb64[r], 0xFF, sizeof(tlb64[r]));
                else memset(tlb[r], 0xFF, sizeof(tlb[r]));
            }
        }
        ng_count[0] = ng_count[1] = 0;
    }
    void clear_stores(bool mode64) {
        if (!dirty_count[0] && !dirty_count[1]) return;
        for (uint32_t r = 0; r < 2; ++r) {
            const uint32_t n = dirty_count[r];
            if (!n) continue;
            if (n <= 512u) {
                if (mode64) {
                    for (uint32_t k = 0; k < n; ++k) tlb64[r][dirty_slots[r][k]].store = kNoPage64;
                } else {
                    for (uint32_t k = 0; k < n; ++k) tlb[r][dirty_slots[r][k]].store = kNoPage;
                }
            } else {
                if (mode64) {
                    for (Line64& l : tlb64[r]) l.store = kNoPage64;
                } else {
                    for (Line& l : tlb[r]) l.store = kNoPage;
                }
            }
        }
    }
    void flush_non_global() {
        for (uint32_t r = 0; r < 2; ++r) {
            const uint32_t n = ng_count[r];
            ng_count[r] = 0;
            if (n <= 512u) {
                for (uint32_t k = 0; k < n; ++k) {
                    Line64& l = tlb64[r][ng_slots[r][k]];
                    if (!l.global) l.load = l.store = kNoPage64;
                }
            } else {
                for (Line64& l : tlb64[r])
                    if (l.load != kNoPage64 && !l.global) l.load = l.store = kNoPage64;
            }
        }
    }
};

// Called by translated code
struct JitCalls {
    static uintptr_t load(JitState* s, uintptr_t seg, uintptr_t offset, uintptr_t bytes);
    static void store(JitState* s, uintptr_t seg, uintptr_t offset, uintptr_t bytes, uintptr_t v);
    static uintptr_t condition(JitState* s, uintptr_t cc);
    static uintptr_t step(JitState* s, const JitInsn* insn); // 0: the code has to return
    static uintptr_t rep_string(JitState* s, const void* insn);
    static uintptr_t sys_flow(JitState* s, const void* insn);
    static uintptr_t invlpg(JitState* s, uintptr_t seg, uintptr_t off);
    static uintptr_t port_out(JitState* s, uintptr_t port, uintptr_t val, uintptr_t bytes);
    static uintptr_t port_in(JitState* s, uintptr_t port, uintptr_t bytes);
    static uintptr_t rdtsc(JitState* s);
};

} // namespace vrtl
