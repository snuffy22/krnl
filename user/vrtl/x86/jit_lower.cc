// vrtl: lowers a region of the guest's code to RIR: blocks, registers and exits
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "jit_lower.h"
#include "vga.h"

#include "codegen/jit.h"
#include "codegen/link.h"
#include "comp/abi.h"
#include "comp/compile.h"
#include "comp/diag.h"
#include "libc/signal.h"
#include "libc/string.h"
#include "libc/sys/mman.h"
#include "libc/unistd.h"

#include <algorithm>
#include <memory>
#include <stddef.h>
#include <utility>

namespace vrtl {

static constexpr size_t kGprOffset[16] = {
    offsetof(abi::x86::VmRegs, rax), offsetof(abi::x86::VmRegs, rcx), offsetof(abi::x86::VmRegs, rdx), offsetof(abi::x86::VmRegs, rbx),
    offsetof(abi::x86::VmRegs, rsp), offsetof(abi::x86::VmRegs, rbp), offsetof(abi::x86::VmRegs, rsi), offsetof(abi::x86::VmRegs, rdi),
    offsetof(abi::x86::VmRegs, r8),  offsetof(abi::x86::VmRegs, r9),  offsetof(abi::x86::VmRegs, r10), offsetof(abi::x86::VmRegs, r11),
    offsetof(abi::x86::VmRegs, r12), offsetof(abi::x86::VmRegs, r13), offsetof(abi::x86::VmRegs, r14), offsetof(abi::x86::VmRegs, r15),
};
static constexpr size_t kRegs = offsetof(JitState, g);

static constexpr size_t kFlagOffset[4] = {offsetof(JitState, flags), offsetof(JitState, a), offsetof(JitState, b), offsetof(JitState, c)};

Value Lowering::load_gpr_slot(uint32_t i) { return _fast_tier ? kept(gpr_bytes(), kRegs + kGprOffset[i]) : _b.load(gpr_bytes(), _gpr_slot[i]); }
void Lowering::store_gpr_slot(uint32_t i, Value v) { _fast_tier ? keep(gpr_bytes(), kRegs + kGprOffset[i], v) : _b.store(gpr_bytes(), _gpr_slot[i], v); }
Value Lowering::load_flag_slot(uint32_t i) { return _fast_tier ? kept(flag_slot_bytes(i), kFlagOffset[i]) : _b.load(flag_slot_bytes(i), _flag_slot[i]); }
void Lowering::store_flag_slot(uint32_t i, Value v) { _fast_tier ? keep(flag_slot_bytes(i), kFlagOffset[i], v) : _b.store(flag_slot_bytes(i), _flag_slot[i], v); }

void Lowering::flush_flags() {
    const Flags& f = _env.flags;
    if (!_env.flags_dirty) return;
    store_flag_slot(0, _b.c(static_cast<uint32_t>(f.op) | static_cast<uint32_t>(f.size) << 8));
    if (f.a) store_flag_slot(1, f.a);
    if (f.b) store_flag_slot(2, f.b);
    if (f.op == FlagOp::kAdd || f.op == FlagOp::kSub || f.c) store_flag_slot(3, f.c ? f.c : _b.c(0));
    _env.flags_dirty = false;
}

void Lowering::flush_x87() {
    if (!_x87_top_slot || (!_env.x87_dirty && !_env.x87_delta && !_env.x87_valid && !_env.x87_empty)) return;
    const Value top = _b.load(4, _x87_top_slot);
    for (uint32_t s = 0; s < 8; ++s) {
        if (_env.x87_dirty >> s & 1u) _b.fstore(8, x87_slot(s ? _b.op(::Op::Add, top, _b.c(s)) : top), _env.x87[s]);
        _env.x87[s] = nullptr;
    }
    if (_env.x87_valid || _env.x87_empty) {
        auto expand = [](uint8_t mask) {
            uint32_t m16 = 0;
            for (uint32_t s = 0; s < 8; ++s)
                if (mask >> s & 1u) m16 |= 3u << (s * 2u);
            return m16 | (m16 << 16);
        };
        const size_t tw_off = offsetof(JitState, x87) + offsetof(X87, tw);
        const Value sh = _b.op(::Op::Shl, top, _b.c(1));
        Value tw = kept(2, tw_off);
        if (_env.x87_valid) {
            const Value clr = _b.zext(_b.op(::Op::ShrL, _b.zext(_b.op(::Op::Shl, _b.c(expand(_env.x87_valid)), sh), 4), _b.c(16)), 2);
            tw = _b.op(::Op::And, tw, _b.zext(_b.op(::Op::Not, clr), 2));
        }
        if (_env.x87_empty) {
            const Value set = _b.zext(_b.op(::Op::ShrL, _b.zext(_b.op(::Op::Shl, _b.c(expand(_env.x87_empty)), sh), 4), _b.c(16)), 2);
            tw = _b.op(::Op::Or, tw, set);
        }
        keep(2, tw_off, tw);
    }
    if (_env.x87_delta) _b.store(4, _x87_top_slot, _b.op(::Op::And, _b.op(::Op::Add, top, _b.c(_env.x87_delta)), _b.c(7)));
    _env.x87_dirty = 0;
    _env.x87_delta = 0;
    _env.x87_valid = 0;
    _env.x87_empty = 0;
}

void Lowering::flush(bool keep_flags) {
    for (uint32_t i = 0; i < gpr_count(); ++i)
        if (_env.dirty >> i & 1u) store_gpr_slot(i, _env.gpr[i]);
    _env.dirty = 0;
    if (keep_flags) flush_flags();
    else _env.flags_dirty = false, _env.flags_settled = false;
    flush_x87();
}

void Lowering::sync_flags() {
    if (!_writes_flags && !_uses_flags) return;
    if (_fast_tier) {
        flush_flags();
        return;
    }
    if (_env.flags_dirty) {
        const Flags& f = _env.flags;
        const uint32_t fb = flag_bytes();
        const Value hdr = _b.c(static_cast<uint32_t>(f.op) | static_cast<uint32_t>(f.size) << 8);
        _b.store(4, _flag_slot[0], hdr);
        if (_writes_flags) keep(4, offsetof(JitState, flags), hdr);
        if (f.a) {
            _b.store(fb, _flag_slot[1], f.a);
            if (_writes_flags) keep(fb, offsetof(JitState, a), f.a);
        }
        if (f.b) {
            _b.store(fb, _flag_slot[2], f.b);
            if (_writes_flags) keep(fb, offsetof(JitState, b), f.b);
        }
        if (f.op == FlagOp::kAdd || f.op == FlagOp::kSub || f.c) {
            const Value cv = f.c ? f.c : _b.c(0);
            _b.store(fb, _flag_slot[3], cv);
            if (_writes_flags) keep(fb, offsetof(JitState, c), cv);
        }
        _env.flags_dirty = false;
        return;
    }
    if (!_writes_flags) return;
    if (_env.flags_settled || _env.reach_flags.kind == FlagSummary::kSettled) {
        keep(4, offsetof(JitState, flags), _b.c(0));
        return;
    }
    const uint32_t fb = flag_bytes();
    const bool has_env = _env.flags.op != FlagOp::kNone;
    const bool has_reach = !has_env && _env.reach_flags.kind == FlagSummary::kKnown;
    const FlagOp known_op = has_env ? _env.flags.op : (has_reach ? _env.reach_flags.op : FlagOp::kNone);
    if (known_op == FlagOp::kLogic || known_op == FlagOp::kProduct) {
        const uint8_t sz = has_env ? _env.flags.size : _env.reach_flags.size;
        keep(4, offsetof(JitState, flags), _b.c(static_cast<uint32_t>(known_op) | static_cast<uint32_t>(sz) << 8));
        keep(fb, offsetof(JitState, a), _env.flags.a ? _env.flags.a : _b.load(fb, _flag_slot[1]));
        return;
    }
    if (known_op == FlagOp::kInc || known_op == FlagOp::kDec || known_op == FlagOp::kShl || known_op == FlagOp::kShr || known_op == FlagOp::kSar) {
        const uint8_t sz = has_env ? _env.flags.size : _env.reach_flags.size;
        keep(4, offsetof(JitState, flags), _b.c(static_cast<uint32_t>(known_op) | static_cast<uint32_t>(sz) << 8));
        keep(fb, offsetof(JitState, a), _env.flags.a ? _env.flags.a : _b.load(fb, _flag_slot[1]));
        keep(fb, offsetof(JitState, b), _env.flags.b ? _env.flags.b : _b.load(fb, _flag_slot[2]));
        return;
    }
    if ((known_op == FlagOp::kAdd || known_op == FlagOp::kSub) && ((has_env && !_env.flags.c) || (has_reach && _env.reach_flags.no_carry))) {
        const uint8_t sz = has_env ? _env.flags.size : _env.reach_flags.size;
        keep(4, offsetof(JitState, flags), _b.c(static_cast<uint32_t>(known_op) | static_cast<uint32_t>(sz) << 8));
        keep(fb, offsetof(JitState, a), _env.flags.a ? _env.flags.a : _b.load(fb, _flag_slot[1]));
        keep(fb, offsetof(JitState, b), _env.flags.b ? _env.flags.b : _b.load(fb, _flag_slot[2]));
        keep(fb, offsetof(JitState, c), _b.c(0));
        return;
    }
    keep(4, offsetof(JitState, flags), _b.load(4, _flag_slot[0]));
    keep(fb, offsetof(JitState, a), _b.load(fb, _flag_slot[1]));
    keep(fb, offsetof(JitState, b), _b.load(fb, _flag_slot[2]));
    keep(fb, offsetof(JitState, c), _b.load(fb, _flag_slot[3]));
}

void Lowering::sync_x87_top() {
    if (!_x87_top_slot) return;
    flush_x87();
    const size_t sw_off = offsetof(JitState, x87) + offsetof(X87, sw);
    const Value sw = _b.op(::Op::And, kept(2, sw_off), _b.c(0xC7FFu));
    const Value top = _b.op(::Op::Shl, _b.load(4, _x87_top_slot), _b.c(11));
    keep(2, sw_off, _b.op(::Op::Or, sw, top));
}

void Lowering::emit_tail_chain(Value fn, Value rem) {
    if (_cc_jit) _b.tail_call_ind(_calls.chain_sig, fn, {_state, _arg_direct_ram, _arg_page_map, rem});
    else _b.tail_call_ind(_calls.chain_sig, fn, _state);
}

void Lowering::sync_slots_to_state(bool sync_budget) {
    if (!_fast_tier) {
        const uint32_t gb = gpr_bytes();
        for (uint32_t i = 0; i < gpr_count(); ++i)
            if (_written_gprs >> i & 1u) keep(gb, kRegs + kGprOffset[i], _b.load(gb, _gpr_slot[i]));
        for (uint32_t i = 0; i < kGprs; ++i)
            if (_xmm_slots_written >> i & 1u) _b.fstore(8, _b.at(_state, static_cast<uint32_t>(offsetof(JitState, sse) + offsetof(JitState::Sse, xmm) + i * 16u)), _b.fload(8, _xmm_slot[i]));
    }
    if (sync_budget && _budget_slot) keep(4, offsetof(JitState, budget), _b.load(4, _budget_slot));
    sync_x87_top();
    if (_writes_flags && !_fast_tier) {
        const uint32_t fb = flag_bytes();
        keep(4, offsetof(JitState, flags), _b.load(4, _flag_slot[0]));
        keep(fb, offsetof(JitState, a), _b.load(fb, _flag_slot[1]));
        keep(fb, offsetof(JitState, b), _b.load(fb, _flag_slot[2]));
        keep(fb, offsetof(JitState, c), _b.load(fb, _flag_slot[3]));
    }
}

void Lowering::sync_state(bool sync_budget) {
    if (_fast_tier) {
        flush();
        if (sync_budget && _budget_slot) keep(4, offsetof(JitState, budget), _b.load(4, _budget_slot));
        sync_x87_top();
        return;
    }
    const uint32_t gb = gpr_bytes();
    for (uint32_t i = 0; i < gpr_count(); ++i)
        if (_written_gprs >> i & 1u) keep(gb, kRegs + kGprOffset[i], _env.gpr[i] ? _env.gpr[i] : _b.load(gb, _gpr_slot[i]));
    for (uint32_t i = 0; i < kGprs; ++i)
        if (_xmm_slots_written >> i & 1u) _b.fstore(8, _b.at(_state, static_cast<uint32_t>(offsetof(JitState, sse) + offsetof(JitState::Sse, xmm) + i * 16u)), _b.fload(8, _xmm_slot[i]));
    if (sync_budget && _budget_slot) keep(4, offsetof(JitState, budget), _b.load(4, _budget_slot));
    sync_x87_top();
    sync_flags();
}

Block* Lowering::shared_retry() {
    if (!_retry_bb) {
        Block* const here = _b.bb;
        _retry_bb = _b.block();
        _b.bb = _retry_bb;
        sync_slots_to_state(true);
        keep_region();
        keep(4, offsetof(JitState, retry), _b.c(1));
        _b.ret();
        _b.bb = here;
    }
    return _retry_bb;
}

Block* Lowering::shared_chain() {
    if (!_chain_bb) {
        Block* const here = _b.bb;
        _chain_bb = _b.block();
        _b.bb = _chain_bb;
        sync_slots_to_state(!_cc_jit);
        const Value rip = kept(rip_bytes(), kRegs + offsetof(abi::x86::VmRegs, rip));
        const Value rem = _b.sext(load_budget(), 4);
        Block *const check = _b.block(), *const hit = _b.block(), *const miss = _b.block();
        _b.br(is(::Op::LtS, _b.c(0), rem), check, miss, RirBuilder::kLikely);
        _b.bb = check;
        const Value disp = kept(sizeof(uintptr_t), offsetof(JitState, dispatch));
        const Value idx = _b.op(::Op::And, _b.op(::Op::Xor, rip, _b.op(::Op::ShrL, rip, _b.c(JitState::kDispatchShift))), _b.c(JitState::kDispatchSize - 1u));
        const Value entry = _b.op(::Op::Add, disp, _b.op(::Op::Shl, idx, _b.c(_b.wide ? 4u : 3u)));
        const Value tag = _b.load(sizeof(uintptr_t), entry);
        const Value want = _mode64 ? rip : _b.op(::Op::Or, rip, kept(sizeof(uintptr_t), offsetof(JitState, dispatch_tag)));
        Block* const non_sentinel = _b.block();
        _b.br(is(::Op::Eq, want, _b.word(-1)), miss, non_sentinel, RirBuilder::kNever);
        _b.bb = non_sentinel;
        _b.br(is(::Op::Eq, tag, want), hit, miss, RirBuilder::kLikely);
        _b.bb = hit;
        const Value fn = _b.load(sizeof(uintptr_t), _b.at(entry, static_cast<uint32_t>(offsetof(JitState::Dispatch, code))));
        emit_tail_chain(fn, rem);
        _b.bb = miss;
        if (_cc_jit) keep(4, offsetof(JitState, budget), rem);
        keep_region();
        _b.ret();
        _b.bb = here;
    }
    return _chain_bb;
}

Block* Lowering::retry() {
    Block *const here = _b.bb, *const bb = _b.block();
    const Env env = _env;
    _b.bb = bb;
    flush();
    keep(rip_bytes(), kRegs + offsetof(abi::x86::VmRegs, rip), rip_const(_insn->rip));
    _b.br(shared_retry());
    _b.bb = here;
    _env = env;
    return bb;
}

Block* Lowering::leaving(Value rip, bool retry, uint32_t chain_cost) {
    Block *const here = _b.bb, *const leave_bb = _b.block();
    const Env env = _env;
    _b.bb = leave_bb;
    if (rip->op == ::Op::Const) rip = rip_const(static_cast<uint64_t>(rip->imm));
    if (chain_cost) {
        leave(rip, chain_cost);
    } else {
        sync_state();
        keep_region();
        keep(rip_bytes(), kRegs + offsetof(abi::x86::VmRegs, rip), rip);
        if (retry) keep(4, offsetof(JitState, retry), _b.c(1));
        _b.ret();
    }
    _b.bb = here;
    _env = env;
    return leave_bb;
}

void Lowering::leave(Value rip, uint32_t chain_cost, bool is_ret) {
    const Value rem = _b.op(::Op::Sub, _b.sext(load_budget(), 4), _b.c(chain_cost));
    store_budget(rem);
    if (_fast_tier) {
        flush();
        keep(rip_bytes(), kRegs + offsetof(abi::x86::VmRegs, rip), rip);
        _b.br(shared_chain());
        return;
    }
    const uint64_t const_rip = rip->op == ::Op::Const ? (_mode64 ? static_cast<uint64_t>(rip->imm) : static_cast<uint32_t>(rip->imm)) : 0ull;
    if (rip->op == ::Op::Const && const_rip == _region.rip && joins(0) && (!_num_hoisted || _hoisted_invariant)) {
        Block *const check = _b.block(), *const miss = _b.block();
        _b.br(is(::Op::LtS, _b.c(0), rem), check, miss, RirBuilder::kLikely);
        const Env saved = _env;
        _b.bb = check;
        flush(_block_in_live[0] != 0);
        _b.br(_blocks[0]);
        _env = saved;
        _b.bb = miss;
        sync_state();
        keep_region();
        keep(rip_bytes(), kRegs + offsetof(abi::x86::VmRegs, rip), rip);
        _b.ret();
        return;
    }
    sync_state(!_cc_jit);
    Block *const check = _b.block(), *const miss = _b.block();
    _b.br(is(::Op::LtS, _b.c(0), rem), check, miss, RirBuilder::kLikely);
    _b.bb = check;
    const bool link_cs = (_shape.flat >> kCs & 1u) != 0 || (_shape.direct & 64u) != 0;
    if (rip->op == ::Op::Const && const_rip == _region.rip) {
        _b.br(_reentry_bb);
    } else if (_cc_jit && _can_patch && rip->op == ::Op::Const && link_cs && _calls.add_patch_exit) {
        const uint32_t exit_fn = _calls.add_patch_exit(_calls.ctx, _region.base + const_rip, const_rip);
        _b.tail_call(exit_fn, {_state, _arg_direct_ram, _arg_page_map, rem});
    } else {
        Value link_addr = nullptr;
        Value ras_slot = nullptr;
        Value ic_addr = nullptr;
        Value want = nullptr;
        auto compute_want = [&] {
            want = _mode64 ? rip : _b.op(::Op::Or, rip, kept(sizeof(uintptr_t), offsetof(JitState, dispatch_tag)));
            if (rip->op != ::Op::Const || (_mode64 ? const_rip == ~0ull : (!_b.wide && const_rip == 0xFFFFFFFFu))) {
                Block* const non_sentinel = _b.block();
                _b.br(is(::Op::Eq, want, _b.word(-1)), miss, non_sentinel, RirBuilder::kNever);
                _b.bb = non_sentinel;
            }
        };
        if (is_ret && link_cs) {
            compute_want();
            const Value prev = _b.op(::Op::And, _b.op(::Op::Sub, kept(4, offsetof(JitState, ras_top)), _b.c(1)), _b.c(JitState::kRasSize - 1u));
            keep(4, offsetof(JitState, ras_top), prev);
            const Value ras_base = _b.at(_state, static_cast<uint32_t>(offsetof(JitState, ras)));
            const Value ras_ent = _b.op(::Op::Add, ras_base, _b.op(::Op::Shl, prev, _b.c(_b.wide ? 4u : 3u)));
            const Value ras_tag = _b.load(sizeof(uintptr_t), ras_ent);
            Block *const tag_ok = _b.block(), *const ras_miss = _b.block(), *const ras_hit = _b.block(), *const slow_disp = _b.block();
            _b.br(is(::Op::Eq, ras_tag, want), tag_ok, ras_miss, RirBuilder::kLikely);
            _b.bb = tag_ok;
            const Value sl = _b.load(sizeof(uintptr_t), _b.at(ras_ent, static_cast<uint32_t>(offsetof(JitState::RasEntry, slot))));
            const Value rfn = _b.load(sizeof(uintptr_t), sl);
            _b.br(is(::Op::Ne, rfn, _b.word(0)), ras_hit, slow_disp, RirBuilder::kLikely);
            _b.bb = ras_hit;
            emit_tail_chain(rfn, rem);
            _b.bb = ras_miss;
            _b.br(slow_disp);
            _b.bb = slow_disp;
            const Value phi_slot = _b.f->newInst(::Op::Phi, IT_W, slow_disp);
            addArg(phi_slot, sl), addArg(phi_slot, _b.word(0));
            ras_slot = _b.add(phi_slot);
        } else if (can_link() && rip->op == ::Op::Const && link_cs) {
            link_addr = _b.word(reinterpret_cast<intptr_t>(alloc_link(_region.base + const_rip)));
            const Value linked = _b.load(sizeof(uintptr_t), link_addr);
            Block *const fast_hit = _b.block(), *const slow_disp = _b.block();
            _b.br(is(::Op::Ne, linked, _b.word(0)), fast_hit, slow_disp, RirBuilder::kLikely);
            _b.bb = fast_hit;
            emit_tail_chain(linked, rem);
            _b.bb = slow_disp;
            compute_want();
        } else if (can_ic() && rip->op != ::Op::Const) {
            compute_want();
            ic_addr = _b.word(reinterpret_cast<intptr_t>(alloc_ic()));
            const Value ic_tag = _b.load(sizeof(uintptr_t), ic_addr);
            Block *const ic_hit = _b.block(), *const slow_disp = _b.block();
            _b.br(is(::Op::Eq, ic_tag, want), ic_hit, slow_disp, RirBuilder::kLikely);
            _b.bb = ic_hit;
            const Value ic_fn = _b.load(sizeof(uintptr_t), _b.at(ic_addr, static_cast<uint32_t>(offsetof(Jit::IcSlot, code))));
            emit_tail_chain(ic_fn, rem);
            _b.bb = slow_disp;
        } else {
            compute_want();
        }
        Block* const hit = _b.block();
        const Value disp = kept(sizeof(uintptr_t), offsetof(JitState, dispatch));
        Value entry = nullptr;
        if (rip->op == ::Op::Const) {
            const uint32_t idx = Jit::dispatch_index(const_rip);
            entry = _b.at(disp, idx * static_cast<uint32_t>(sizeof(JitState::Dispatch)));
        } else {
            const Value idx = _b.op(::Op::And, _b.op(::Op::Xor, rip, _b.op(::Op::ShrL, rip, _b.c(JitState::kDispatchShift))), _b.c(JitState::kDispatchSize - 1u));
            entry = _b.op(::Op::Add, disp, _b.op(::Op::Shl, idx, _b.c(_b.wide ? 4u : 3u)));
        }
        const Value tag = _b.load(sizeof(uintptr_t), entry);
        _b.br(is(::Op::Eq, tag, want), hit, miss, RirBuilder::kLikely);
        _b.bb = hit;
        const Value fn = _b.load(sizeof(uintptr_t), _b.at(entry, static_cast<uint32_t>(offsetof(JitState::Dispatch, code))));
        if (link_addr) _b.store(sizeof(uintptr_t), link_addr, fn);
        if (ic_addr) {
            _b.store(sizeof(uintptr_t), _b.at(ic_addr, static_cast<uint32_t>(offsetof(Jit::IcSlot, code))), fn);
            _b.store(sizeof(uintptr_t), ic_addr, want);
        }
        if (ras_slot) {
            Block *const fill = _b.block(), *const go = _b.block();
            _b.br(is(::Op::Ne, ras_slot, _b.word(0)), fill, go, RirBuilder::kLikely);
            _b.bb = fill;
            _b.store(sizeof(uintptr_t), ras_slot, fn);
            _b.br(go);
            _b.bb = go;
        }
        emit_tail_chain(fn, rem);
    }
    _b.bb = miss;
    if (_cc_jit) keep(4, offsetof(JitState, budget), rem);
    keep_region();
    keep(rip_bytes(), kRegs + offsetof(abi::x86::VmRegs, rip), rip);
    _b.ret();
}

Value Lowering::gpr(uint32_t n) {
    if (!_env.gpr[n]) _env.gpr[n] = load_gpr_slot(n);
    return _env.gpr[n];
}

Value Lowering::reg(uint32_t n, uint32_t bytes, bool rex) {
    if (bytes == 1 && !rex && n >= 4 && n < 8) return _b.zext(_b.op(::Op::ShrL, gpr(n - 4u), _b.c(8)), 1);
    return bytes == gpr_bytes() ? gpr(n) : _b.zext(gpr(n), bytes);
}

// v is zero extended.
void Lowering::set_reg(uint32_t n, uint32_t bytes, Value v, bool rex) {
    const bool high = bytes == 1 && !rex && n >= 4 && n < 8;
    if (high) n -= 4;
    if (bytes < 4) {
        const uint64_t mask = high ? 0xFF00ull : bytes == 1 ? 0xFFull : 0xFFFFull;
        const Value keep_mask = _mode64 ? _b.c64(~mask) : _b.c(static_cast<uint32_t>(~mask));
        v = _b.op(::Op::Or, _b.op(::Op::And, gpr(n), keep_mask), high ? _b.op(::Op::Shl, v, _b.c(8)) : v);
    } else if (bytes == 4 && _mode64) {
        v = _b.zext(v, 4);
    }
    _env.gpr[n] = v;
    _env.dirty = static_cast<uint16_t>(_env.dirty | (1u << n));
}

void Lowering::step(const JitInsn& n) {
    sync_state();
    keep_region();
    keep(rip_bytes(), kRegs + offsetof(abi::x86::VmRegs, rip), rip_const(n.rip));
    const Value ok = _b.call(helper(Helper::kStep), {_state, _b.word(reinterpret_cast<intptr_t>(&n))}, true);
    Block *const next = _b.block(), *const leave = _b.block();
    _b.br(ok, next, leave, RirBuilder::kAlways);
    _b.bb = leave;
    _b.ret();
    _b.bb = next;
    if (!_fast_tier) {
        const uint32_t gb = gpr_bytes(), fb = flag_bytes();
        for (uint32_t i = 0; i < gpr_count(); ++i)
            if (_gpr_slot[i]) _b.store(gb, _gpr_slot[i], kept(gb, kRegs + kGprOffset[i]));
        for (uint32_t i = 0; i < kGprs; ++i)
            if (_xmm_slot[i]) _b.fstore(8, _xmm_slot[i], _b.fload(8, _b.at(_state, static_cast<uint32_t>(offsetof(JitState, sse) + offsetof(JitState::Sse, xmm) + i * 16u))));
        if (_flag_slot[0]) {
            _b.store(4, _flag_slot[0], kept(4, offsetof(JitState, flags)));
            _b.store(fb, _flag_slot[1], kept(fb, offsetof(JitState, a)));
            _b.store(fb, _flag_slot[2], kept(fb, offsetof(JitState, b)));
            _b.store(fb, _flag_slot[3], kept(fb, offsetof(JitState, c)));
        }
    }
    if (_x87_top_slot) {
        const size_t sw_off = offsetof(JitState, x87) + offsetof(X87, sw);
        _b.store(4, _x87_top_slot, _b.op(::Op::And, _b.op(::Op::ShrL, kept(2, sw_off), _b.c(11)), _b.c(7)));
    }
    _env = Env{};
    _env.no_hoist = true;
}

// Where to go on in a block or outside; one with other edges, too, expects everything in the state.
Block* Lowering::target(int32_t block, uint64_t rip, uint32_t chain_cost) {
    if (block < 0) return leaving(rip_const(rip), false, chain_cost);
    const uint32_t i = static_cast<uint32_t>(block);
    if (!_blocks[i]) {
        _blocks[i] = _b.block();
        if (joins(block)) {
            Env join_env{};
            if (_block_in_live[i] != 0 && i < _block_in_flag.size()) {
                const FlagSummary& fs = _block_in_flag[i];
                if (fs.kind == FlagSummary::kSettled) join_env.flags_settled = true;
                else if (fs.kind == FlagSummary::kKnown) join_env.reach_flags = fs;
            }
            _todo.push_back({i, join_env});
        } else {
            _todo.push_back({i, _env});
        }
    }
    return _blocks[i];
}

Value Lowering::checked(Value rip, uint32_t bytes) {
    rip = _b.zext(rip, bytes);
    if (_mode64) {
        if (_shape.direct & 16u) return rip;
        const Value canon = _b.op(::Op::ShrA, _b.op(::Op::Shl, rip, _b.c(16)), _b.c(16));
        Block* const inside = _b.block();
        _b.br(is(::Op::Eq, canon, rip), inside, retry(), RirBuilder::kAlways);
        _b.bb = inside;
        return rip;
    }
    if (_shape.flat >> kCs & 1u) return rip;
    Block* const inside = _b.block();
    _b.br(is(::Op::LeU, rip, kept(4, kRegs + offsetof(abi::x86::VmRegs, cs) + offsetof(abi::x86::VmSeg, limit))), inside, retry(), RirBuilder::kAlways);
    _b.bb = inside;
    return rip;
}

static Flow region_flow(const Insn& in) {
    if (in.op == 0xCD || in.op == 0xCF || in.op == (kOp0F | 0x05) || in.op == (kOp0F | 0x07)) return Flow::kLeave;
    if (in.op == 0xFA || in.op == 0xFB || in.op == 0x9D || in.op == 0x07 || in.op == 0x1F || in.op == (kOp0F | 0xA1) || in.op == (kOp0F | 0xA9) || in.op == 0x8E || in.op == 0xC4 || in.op == 0xC5 ||
        (in.op == (kOp0F | 0x20) && in.mod == 3 && in.reg == 2) ||
        in.op == (kOp0F | 0x31) ||
        (in.op == (kOp0F | 0x01) && ((in.mod != 3 && (in.reg & 7u) == 7) || (in.mod == 3 && (in.reg & 7u) == 7 && (in.rm & 7u) == 0))))
        return Flow::kPlain;
    return flow(in);
}

Block* Lowering::edge_bb(int32_t to, uint64_t rip, uint32_t cost, uint64_t from_rip) {
    if (to < 0) return leaving(rip_const(rip), false, cost);
    const uint32_t idx = static_cast<uint32_t>(to);
    const bool back = rip <= from_rip && _region.blocks[idx].loop != 0;
    const bool join = joins(to);
    if (!back && !join) return target(to, rip, cost);
    const bool need_flush = join && (_env.dirty != 0 || (_env.flags_dirty && _block_in_live[idx] != 0) ||
                                     _env.x87_dirty != 0 || _env.x87_delta != 0 || _env.x87_valid != 0 || _env.x87_empty != 0);
    if (!back && !need_flush) return target(to, rip, cost);
    Block *const here = _b.bb, *const tr = _b.block();
    const Env saved = _env;
    _b.bb = tr;
    if (back) {
        const Value budget = _b.op(::Op::Sub, _b.sext(load_budget(), 4), _b.c(_region.blocks[idx].loop));
        store_budget(budget);
        Block* const on = _b.block();
        _b.br(is(::Op::LtS, budget, _b.c(0)), leaving(rip_const(rip), false), on, RirBuilder::kNever);
        _b.bb = on;
    }
    if (join) flush(_block_in_live[idx] != 0);
    _b.br(target(to, rip, cost));
    _b.bb = here;
    _env = saved;
    return tr;
}

void Lowering::emit_branch(Value k, bool flip, const JitBlock& b, uint64_t from_rip, uint32_t cost) {
    const bool t_back = b.taken >= 0 && b.taken_rip <= from_rip && _region.blocks[static_cast<uint32_t>(b.taken)].loop != 0;
    const bool n_back = b.next >= 0 && b.next_rip <= from_rip && _region.blocks[static_cast<uint32_t>(b.next)].loop != 0;
    if (!t_back && !n_back && joins(b.taken) && joins(b.next) &&
        (_block_in_live[static_cast<uint32_t>(b.taken)] != 0) == (_block_in_live[static_cast<uint32_t>(b.next)] != 0)) {
        flush(_block_in_live[static_cast<uint32_t>(b.taken)] != 0);
    }
    Block *const taken = edge_bb(b.taken, b.taken_rip, cost, from_rip);
    Block *const next = edge_bb(b.next, b.next_rip, cost, from_rip);
    flip ? _b.br(k, next, taken) : _b.br(k, taken, next);
}

// The last instruction of a block
void Lowering::end(const JitBlock& b, const JitInsn& n) {
    constexpr uint8_t kCx = 1, kSp = 4;
    const Insn& in = n.in;
    const uint32_t which = in.reg & 7u;
    Value k = nullptr;
    bool flip = false;
    const uint32_t cost = b.count ? b.count : 1u;
    switch (region_flow(in)) {
    case Flow::kJump:
    case Flow::kPlain: {
        const bool jump = flow(in) == Flow::kJump;
        const int32_t to = jump ? b.taken : b.next;
        const uint64_t rip = jump ? b.taken_rip : b.next_rip;
        if (to < 0) return leave(rip_const(rip), cost);
        const uint32_t idx = static_cast<uint32_t>(to);
        if (rip <= n.rip && _region.blocks[idx].loop != 0) {
            const Value budget = _b.op(::Op::Sub, _b.sext(load_budget(), 4), _b.c(_region.blocks[idx].loop));
            store_budget(budget);
            Block* const on = _b.block();
            _b.br(is(::Op::LtS, budget, _b.c(0)), leaving(rip_const(rip), false), on, RirBuilder::kNever);
            _b.bb = on;
        }
        if (joins(to)) flush(_block_in_live[idx] != 0);
        return _b.br(target(to, rip, cost));
    }
    case Flow::kLeave: {
        const bool link_cs = (_shape.flat >> kCs & 1u) != 0 || (_shape.direct & 64u) != 0;
        auto push_ras = [&](uint64_t ret_rip) {
            if (!can_link() || !link_cs) return;
            const Value top = kept(4, offsetof(JitState, ras_top));
            const Value next_top = _b.op(::Op::And, _b.op(::Op::Add, top, _b.c(1)), _b.c(JitState::kRasSize - 1u));
            keep(4, offsetof(JitState, ras_top), next_top);
            const Value ras_base = _b.at(_state, static_cast<uint32_t>(offsetof(JitState, ras)));
            const Value ent = _b.op(::Op::Add, ras_base, _b.op(::Op::Shl, top, _b.c(_b.wide ? 4u : 3u)));
            const Value rrip = rip_const(ret_rip);
            const Value rtag = _mode64 ? rrip : _b.op(::Op::Or, rrip, kept(sizeof(uintptr_t), offsetof(JitState, dispatch_tag)));
            _b.store(sizeof(uintptr_t), ent, rtag);
            _b.store(sizeof(uintptr_t), _b.at(ent, static_cast<uint32_t>(offsetof(JitState::RasEntry, slot))),
                     _b.word(reinterpret_cast<intptr_t>(alloc_link(_region.base + ret_rip))));
        };
        if (in.op == 0xE8) {
            push(in.size, rip_const(b.next_rip));
            if (b.taken >= 0) {
                if (joins(b.taken)) flush(_block_in_live[static_cast<uint32_t>(b.taken)] != 0);
                return _b.br(target(b.taken, b.taken_rip, cost));
            }
            push_ras(b.next_rip);
            return leave(rip_const(branch_target(in, n.rip)), cost);
        }
        if (in.op == 0xFF) {
            const Value to = checked(get(place(in), in.size, in.rex), in.size);
            if (which == 2) {
                push(in.size, rip_const(b.next_rip));
                push_ras(b.next_rip);
            }
            return leave(to, cost);
        }
        if (in.op == 0xCD || in.op == 0xCF || in.op == (kOp0F | 0x05) || in.op == (kOp0F | 0x07)) {
            const Value rem = _b.op(::Op::Sub, _b.sext(load_budget(), 4), _b.c(cost));
            store_budget(rem);
            sync_state();
            keep_region();
            keep(rip_bytes(), kRegs + offsetof(abi::x86::VmRegs, rip), rip_const(n.rip));
            const Value ok = _b.call(helper(Helper::kSysFlow), {_state, _b.word(reinterpret_cast<intptr_t>(&n.in))}, true);
            Block *const cont = _b.block(), *const done = _b.block();
            _b.br(ok, cont, done, RirBuilder::kLikely);
            _b.bb = done;
            _b.ret();
            _b.bb = cont;
            const Value to = kept(rip_bytes(), kRegs + offsetof(abi::x86::VmRegs, rip));
            Block *const check = _b.block(), *const hit = _b.block(), *const miss = _b.block();
            _b.br(is(::Op::LtS, _b.c(0), rem), check, miss, RirBuilder::kLikely);
            _b.bb = check;
            const Value disp = kept(sizeof(uintptr_t), offsetof(JitState, dispatch));
            const Value idx = _b.op(::Op::And, _b.op(::Op::Xor, to, _b.op(::Op::ShrL, to, _b.c(JitState::kDispatchShift))), _b.c(JitState::kDispatchSize - 1u));
            const Value entry = _b.op(::Op::Add, disp, _b.op(::Op::Shl, idx, _b.c(_b.wide ? 4u : 3u)));
            const Value tag = _b.load(sizeof(uintptr_t), entry);
            const Value want = _mode64 ? to : _b.op(::Op::Or, to, kept(sizeof(uintptr_t), offsetof(JitState, dispatch_tag)));
            Block* const non_sentinel = _b.block();
            _b.br(is(::Op::Eq, want, _b.word(-1)), miss, non_sentinel, RirBuilder::kNever);
            _b.bb = non_sentinel;
            _b.br(is(::Op::Eq, tag, want), hit, miss, RirBuilder::kLikely);
            _b.bb = hit;
            const Value fn = _b.load(sizeof(uintptr_t), _b.at(entry, static_cast<uint32_t>(offsetof(JitState::Dispatch, code))));
            emit_tail_chain(fn, rem);
            _b.bb = miss;
            _b.ret();
            return;
        }
        const Value sp = stack(0), to = checked(load(kSs, sp, in.size), in.size);
        const uint32_t freed = in.size + (static_cast<uint32_t>(in.imm) & 0xFFFFu);
        set_reg(kSp, _shape.stack, _b.zext(_b.op(::Op::Add, sp, _b.c(freed)), _shape.stack), true);
        if (b.next >= 0) {
            Block* const hit = edge_bb(b.next, b.next_rip, cost, n.rip);
            Block* const miss_ret = leaving(to, false, cost);
            return _b.br(is(::Op::Eq, to, rip_const(b.next_rip)), hit, miss_ret, RirBuilder::kLikely);
        }
        return leave(to, cost, true);
    }
    default: break;
    }
    if (in.op >= 0xE0 && in.op <= 0xE3) {
        Value count = reg(kCx, in.address, true);
        if (in.op != 0xE3) {
            const Value z = in.op == 0xE2 ? nullptr : condition(in.op == 0xE1 ? 4 : 5);
            count = _b.zext(_b.op(::Op::Sub, count, _b.c(1)), in.address);
            set_reg(kCx, in.address, count, true);
            k = is(::Op::Ne, count, _b.c(0));
            if (z) k = _b.op(::Op::And, k, z);
        } else {
            k = is(::Op::Eq, count, _b.c(0));
        }
    } else {
        k = condition(in.op & 14u);
        flip = in.op & 1u;
    }
    emit_branch(k, flip, b, n.rip, cost);
}

void Lowering::analyze() {
    const size_t ninsns = _region.insns.size(), nblocks = _region.blocks.size();
    _live_flags.assign(ninsns, kAllFlags);

    auto gpr_bit = [](uint32_t r, uint32_t bytes, bool rex) -> uint16_t {
        if (bytes == 1 && !rex && r >= 4 && r < 8) r -= 4;
        return static_cast<uint16_t>(1u << (r & 15u));
    };

    uint16_t used = 0, written = 0, xmm_sd_used = 0, xmm_sd_written = 0, xmm_other = 0;
    uint8_t seg_written = 0, used_segs = 0;
    bool uses_mem = false, writes_mem = false, uses_flags = false, writes_flags = false, uses_x87 = false;

    struct Info {
        uint16_t written = 0;
        uint8_t reads = 0, writes = 0;
        bool retry = false, calls_step = false;
    };
    std::vector<Info> info(ninsns);

    auto flag_reads_cc = [](uint32_t cc) -> uint8_t {
        const uint32_t c = cc & 14u;
        return c == 2 ? kCf : c == 6 ? kAllFlags : kOther;
    };

    for (size_t k = 0; k < ninsns; ++k) {
        const JitInsn& jn = _region.insns[k];
        const Insn& in = jn.in;
        const uint32_t op = in.op, bytes = in.size, which = in.reg & 7u;
        const Flow fl = region_flow(in);
        Info& inf = info[k];
        struct WrittenTrack {
            uint16_t& w;
            uint16_t saved;
            uint16_t& out;
            ~WrittenTrack() { out = w, w |= saved; }
        } track{written, written, inf.written};
        written = 0;

        const bool nop_0f = (op & ~0xFFu) == kOp0F && ((op & 0xFFu) == 0x0D || ((op & 0xFFu) >= 0x18 && (op & 0xFFu) <= 0x1F));
        if (!nop_0f) {
            if (in.base != kNoReg) used |= static_cast<uint16_t>(1u << in.base);
            if (in.index != kNoReg) used |= static_cast<uint16_t>(1u << in.index);
            if (in.mod != 3 && op != 0x8D) uses_mem = true, used_segs |= static_cast<uint8_t>(1u << in.seg), inf.retry = true;
        }
        if (jn.patched && (in.imm_bytes || in.disp_bytes)) uses_mem = true;

        auto fallback = [&] {
            used = written = all_gprs();
            xmm_other = 0xFFFFu;
            uses_mem = writes_mem = uses_flags = writes_flags = true;
            used_segs = 0x3Fu;
            inf.reads = kAllFlags, inf.writes = 0, inf.retry = true, inf.calls_step = true;
        };

        if (fl == Flow::kBranch) {
            if (op >= 0xE0 && op <= 0xE3) {
                used |= 1u << 1;
                if (op != 0xE3) written |= 1u << 1;
                if (op == 0xE0 || op == 0xE1) inf.reads = kOther, uses_flags = true;
            } else {
                inf.reads = flag_reads_cc(op & 15u);
                uses_flags = true;
            }
            continue;
        }
        if (fl == Flow::kJump) continue;
        if (fl == Flow::kLeave) {
            if (op == 0xE8 || op == 0xC2 || op == 0xC3) {
                used |= 1u << 4, written |= 1u << 4, uses_mem = true, used_segs |= 1u << kSs, inf.retry = true;
                if (op == 0xE8) writes_mem = true;
            } else if (op == 0xCD || op == 0xCF || op == (kOp0F | 0x05) || op == (kOp0F | 0x07)) {
                uses_mem = writes_mem = true, used_segs = 0x3Fu, uses_flags = true, inf.reads = kAllFlags, inf.retry = true;
            } else if (op == 0xFF) {
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
                if (which == 2) used |= 1u << 4, written |= 1u << 4, writes_mem = true, used_segs |= 1u << kSs;
                uses_mem = true, inf.retry = true;
            }
            continue;
        }
        if (op & kOp0F) {
            const uint32_t op2 = op & 0xFFu;
            if ((op & ~0xFFu) == kOp0F38) {
                if ((op2 == 0xF0 || op2 == 0xF1) && in.rep == 0 && in.mod != 3 && (bytes == 2 || bytes == 4 || (bytes == 8 && _b.wide))) {
                    if (op2 == 0xF0) written |= gpr_bit(in.reg, bytes, in.rex);
                    else used |= gpr_bit(in.reg, bytes, in.rex), writes_mem = true;
                } else {
                    fallback();
                }
                continue;
            }
            if ((op & ~0xFFu) == kOp0F3A) {
                fallback();
                continue;
            }
            if ((op2 & 0xF0u) == 0x90) { // SETcc
                if (in.mod == 3) written |= gpr_bit(in.rm, 1, in.rex);
                else writes_mem = true;
                inf.reads = flag_reads_cc(op2 & 15u), uses_flags = true;
            } else if ((op2 & 0xF0u) == 0x40) { // CMOVcc
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
                used |= gpr_bit(in.reg, bytes, in.rex), written |= gpr_bit(in.reg, bytes, in.rex);
                inf.reads = flag_reads_cc(op2 & 15u), uses_flags = true;
            } else if ((op2 & 0xF8u) == 0xC8 && (bytes == 4 || bytes == 8)) { // BSWAP
                used |= gpr_bit(in.rm, bytes, true), written |= gpr_bit(in.rm, bytes, true);
            } else if ((op2 == 0xA4 || op2 == 0xAC) && !jn.patched && (bytes == 4 || bytes == 8) && ((in.imm & (bytes * 8u - 1u)) || in.mod == 3)) { // SHLD/SHRD imm
                if (in.imm & (bytes * 8u - 1u)) {
                    if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex), written |= gpr_bit(in.rm, bytes, in.rex);
                    else writes_mem = true;
                    used |= gpr_bit(in.reg, bytes, in.rex);
                    inf.writes = kAllFlags, writes_flags = true;
                }
            } else if ((op2 == 0xA5 || op2 == 0xAD) && (bytes == 4 || bytes == 8)) { // SHLD/SHRD CL
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex), written |= gpr_bit(in.rm, bytes, in.rex);
                else writes_mem = true;
                used |= gpr_bit(in.reg, bytes, in.rex) | (1u << 1);
                inf.reads = kAllFlags, uses_flags = true, writes_flags = true;
            } else if ((op2 == 0xA3 || op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB || (op2 == 0xBA && !jn.patched)) && (bytes == 2 || bytes == 4 || bytes == 8)) {
                const uint32_t bkind = op2 == 0xBA ? (in.reg & 7u) : ((op2 - 0xA3u) >> 3) + 4u;
                if (bkind >= 4 && bkind <= 7) {
                    if (in.mod == 3) {
                        used |= gpr_bit(in.rm, bytes, in.rex);
                        if (bkind > 4) written |= gpr_bit(in.rm, bytes, in.rex);
                    } else if (bkind > 4) {
                        writes_mem = true;
                    }
                    if (op2 != 0xBA) used |= gpr_bit(in.reg, bytes, in.rex);
                    inf.writes = kCf, writes_flags = true;
                } else {
                    fallback();
                }
            } else if (op2 == 0x20 && in.mod == 3 && in.reg == 2) { // MOV r32/r64, CR2
                written |= gpr_bit(in.rm, gpr_bytes(), true), inf.retry = true;
            } else if (op2 == 0x31 && _b.wide) { // RDTSC
                written |= (1u << 0) | (1u << 2);
            } else if (op2 == 0x01 && ((in.mod != 3 && (in.reg & 7u) == 7) || (_mode64 && in.mod == 3 && (in.reg & 7u) == 7 && (in.rm & 7u) == 0))) { // INVLPG / SWAPGS
                uses_mem = true, inf.retry = true;
            } else if ((_shape.direct & 8u) && !(jn.patched && in.imm_bytes) && supports_sse(in)) {
                const bool f2 = in.rep == 0xF2, f3 = in.rep == 0xF3, p66 = in.p66 && !f2 && !f3;
                if (in.mod != 3 && (op2 == 0x11 || op2 == 0x29 || op2 == 0x7F || op2 == 0xD6 || (op2 == 0x7E && !f3))) writes_mem = true;
                if ((op2 == 0x2A || op2 == 0x6E) && in.mod == 3) used |= gpr_bit(in.rm, in.size == 8 ? 8u : 4u, in.rex);
                if (op2 == 0x7E && !f3 && in.mod == 3) written |= gpr_bit(in.rm, in.size == 8 ? 8u : 4u, in.rex);
                if (op2 == 0x2C) written |= gpr_bit(in.reg, in.size == 8 ? 8u : 4u, in.rex);
                if (op2 == 0xD7) written |= gpr_bit(in.reg, 4, in.rex);
                if (op2 == 0x2E || op2 == 0x2F) inf.writes = kAllFlags, writes_flags = true;
                const uint16_t rb = static_cast<uint16_t>(1u << (in.reg & 15u)), rmb = static_cast<uint16_t>(1u << (in.rm & 15u));
                const bool reg_is_gpr = op2 == 0x2C || op2 == 0xD7;
                const bool sd_arith = f2 && (op2 == 0x10 || op2 == 0x11 || op2 == 0x2A || op2 == 0x2C || op2 == 0x51 || op2 == 0x58 || op2 == 0x59 || op2 == 0x5C || op2 == 0x5D || op2 == 0x5E || op2 == 0x5F);
                const bool sd_cmp = p66 && (op2 == 0x2E || op2 == 0x2F);
                const bool sd_zero = ((op2 == 0x57 && !f2 && !f3) || (op2 == 0xEF && p66)) && in.mod == 3 && rb == rmb;
                const bool sd_mov = (op2 == 0x28 || op2 == 0x29) && !f2 && !f3 && in.mod == 3;
                if (sd_arith || sd_cmp || sd_zero || sd_mov) {
                    if (!reg_is_gpr) xmm_sd_used |= rb;
                    if (in.mod == 3 && op2 != 0x2A) xmm_sd_used |= rmb;
                    if (sd_zero || (sd_arith && op2 != 0x11 && !reg_is_gpr) || (sd_mov && op2 == 0x28)) xmm_sd_written |= rb;
                    else if (((f2 && op2 == 0x11) || (sd_mov && op2 == 0x29)) && in.mod == 3) xmm_sd_written |= rmb;
                } else {
                    if (!reg_is_gpr) xmm_other |= rb;
                    if (in.mod == 3 && op2 != 0x6E && (op2 != 0x7E || f3)) xmm_other |= rmb;
                }
            } else if (op2 == 0xA0 || op2 == 0xA8) { // PUSH FS / GS
                used |= 1u << 4, written |= 1u << 4, uses_mem = writes_mem = true, used_segs |= 1u << kSs, inf.retry = true;
            } else if (op2 == 0xA1 || op2 == 0xA9) { // POP FS / GS
                used |= 1u << 4, written |= 1u << 4, uses_mem = true, used_segs |= 1u << kSs, inf.retry = true;
                seg_written |= 1u << (op2 == 0xA1 ? kFs : kGs);
            } else if (op2 == 0x0D || (op2 >= 0x18 && op2 <= 0x1F) || (op2 == 0xAE && in.mod == 3)) { // PREFETCH / multi-byte NOP / LFENCE / MFENCE / SFENCE
            } else if (op2 == 0xB0 || op2 == 0xB1) { // CMPXCHG
                used |= gpr_bit(0, bytes, in.rex) | gpr_bit(in.reg, bytes, in.rex), written |= gpr_bit(0, bytes, in.rex);
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex), written |= gpr_bit(in.rm, bytes, in.rex);
                else writes_mem = true;
                inf.writes = kAllFlags, writes_flags = true;
            } else if (op2 == 0xC0 || op2 == 0xC1) { // XADD
                used |= gpr_bit(in.reg, bytes, in.rex), written |= gpr_bit(in.reg, bytes, in.rex);
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex), written |= gpr_bit(in.rm, bytes, in.rex);
                else writes_mem = true;
                inf.writes = kAllFlags, writes_flags = true;
            } else if (op2 == 0xAF) { // IMUL
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
                used |= gpr_bit(in.reg, bytes, in.rex), written |= gpr_bit(in.reg, bytes, in.rex);
                inf.writes = kAllFlags, writes_flags = true;
            } else if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF) { // MOVZX/MOVSX
                const uint32_t from = op2 & 1u ? 2 : 1;
                if (in.mod == 3) used |= gpr_bit(in.rm, from, in.rex);
                written |= gpr_bit(in.reg, bytes, in.rex);
            } else if (op2 == 0xB8 && in.rep == 0xF3 && (bytes == 2 || bytes == 4 || (bytes == 8 && _b.wide))) { // POPCNT
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
                written |= gpr_bit(in.reg, bytes, in.rex);
                inf.writes = kAllFlags, writes_flags = true;
            } else if ((op2 == 0xBC || op2 == 0xBD) && (bytes == 2 || bytes == 4 || bytes == 8)) { // BSF/BSR/TZCNT/LZCNT
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
                used |= gpr_bit(in.reg, bytes, in.rex), written |= gpr_bit(in.reg, bytes, in.rex);
                inf.writes = in.rep == 0xF3 ? kCf : 0, uses_flags = true, writes_flags = true;
            } else {
                fallback();
            }
            continue;
        }
        if (op < 0x40 && (op & 7u) < 6) {
            const uint32_t kind = op >> 3;
            const bool to_reg = op & 2u, keeps = kind == 7;
            if (op & 4u) {
                used |= gpr_bit(0, bytes, true);
                if (!keeps) written |= gpr_bit(0, bytes, true);
            } else if (in.mod == 3 && (kind == 5 || kind == 6) && in.reg == in.rm) {
                if (bytes < 4) used |= gpr_bit(in.reg, bytes, in.rex);
                written |= gpr_bit(in.reg, bytes, in.rex);
            } else {
                used |= gpr_bit(in.reg, bytes, in.rex);
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
                if (!keeps) {
                    if (to_reg) written |= gpr_bit(in.reg, bytes, in.rex);
                    else if (in.mod == 3) written |= gpr_bit(in.rm, bytes, in.rex);
                    else writes_mem = true;
                }
            }
            if (kind == 2 || kind == 3) inf.reads = kCf, uses_flags = true;
            inf.writes = kAllFlags, writes_flags = true;
            continue;
        }
        switch (op) {
        case 0x06: case 0x0E: case 0x16: case 0x1E:
            used |= 1u << 4, written |= 1u << 4, uses_mem = writes_mem = true, used_segs |= 1u << kSs, inf.retry = true;
            break;
        case 0x07: case 0x1F:
            used |= 1u << 4, written |= 1u << 4, uses_mem = true, used_segs |= 1u << kSs, inf.retry = true;
            seg_written |= 1u << (op == 0x07 ? kEs : kDs);
            break;
        case 0x8C:
            if (which >= 6) { fallback(); break; }
            if (in.mod == 3) written |= gpr_bit(in.rm, bytes, in.rex);
            else uses_mem = writes_mem = true, inf.retry = true;
            break;
        case 0x8E:
            if (which >= 6 || which == kCs || which == kSs) { fallback(); break; }
            if (in.mod == 3) used |= gpr_bit(in.rm, 2, in.rex);
            seg_written |= 1u << which;
            inf.retry = true;
            break;
        case 0xC4: case 0xC5:
            if (!(_shape.direct & 64u) || in.mod == 3 || bytes != 2) { fallback(); break; }
            written |= gpr_bit(in.reg, bytes, in.rex), uses_mem = true, inf.retry = true;
            seg_written |= 1u << (op == 0xC4 ? kEs : kDs);
            break;
        case 0xEC: case 0xED:
            used |= 1u << 2, written |= 1u << 0, inf.retry = true, inf.calls_step = true;
            break;
        case 0xEE: case 0xEF:
            used |= (1u << 0) | (1u << 2), inf.retry = true, inf.calls_step = true;
            break;
        case 0xFA: case 0xFB:
            inf.retry = true;
            break;
        case 0xFC: case 0xFD:
            break;
        case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
        case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
            used |= gpr_bit(in.rm, bytes, true), written |= gpr_bit(in.rm, bytes, true);
            inf.writes = kOther, writes_flags = true, uses_flags = true;
            break;
        case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
            used |= gpr_bit(in.rm, bytes, true) | (1u << 4), written |= 1u << 4, uses_mem = writes_mem = true, used_segs |= 1u << kSs, inf.retry = true;
            break;
        case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            used |= 1u << 4, written |= gpr_bit(in.rm, bytes, true) | (1u << 4), uses_mem = true, used_segs |= 1u << kSs, inf.retry = true;
            break;
        case 0x60: case 0x61:
            used = 0xFF, written |= static_cast<uint16_t>(op == 0x60 ? (1u << 4) : 0xFF), uses_mem = true, used_segs |= 1u << kSs, inf.retry = true;
            if (op == 0x60) writes_mem = true;
            break;
        case 0x63:
            if (!_mode64) fallback();
            else {
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes == 2 ? 2u : 4u, in.rex);
                written |= gpr_bit(in.reg, bytes, in.rex);
            }
            break;
        case 0x68: case 0x6A:
            used |= 1u << 4, written |= 1u << 4, uses_mem = writes_mem = true, used_segs |= 1u << kSs, inf.retry = true;
            break;
        case 0x69: case 0x6B:
            if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
            written |= gpr_bit(in.reg, bytes, in.rex);
            inf.writes = kAllFlags, writes_flags = true;
            break;
        case 0x80: case 0x81: case 0x83:
            if (in.mod == 3) {
                used |= gpr_bit(in.rm, bytes, in.rex);
                if (which != 7) written |= gpr_bit(in.rm, bytes, in.rex);
            } else if (which != 7) {
                writes_mem = true;
            }
            if (which == 2 || which == 3) inf.reads = kCf, uses_flags = true;
            inf.writes = kAllFlags, writes_flags = true;
            break;
        case 0x84: case 0x85:
            used |= gpr_bit(in.reg, bytes, in.rex);
            if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
            inf.writes = kAllFlags, writes_flags = true;
            break;
        case 0x86: case 0x87:
            used |= gpr_bit(in.reg, bytes, in.rex), written |= gpr_bit(in.reg, bytes, in.rex);
            if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex), written |= gpr_bit(in.rm, bytes, in.rex);
            else writes_mem = true;
            break;
        case 0x88: case 0x89:
            used |= gpr_bit(in.reg, bytes, in.rex);
            if (in.mod == 3) written |= gpr_bit(in.rm, bytes, in.rex);
            else writes_mem = true;
            break;
        case 0x8A: case 0x8B:
            if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
            written |= gpr_bit(in.reg, bytes, in.rex);
            break;
        case 0x8D:
            if (in.mod == 3) fallback();
            else written |= gpr_bit(in.reg, bytes, in.rex);
            break;
        case 0x8F:
            if (which) fallback();
            else {
                used |= 1u << 4, written |= 1u << 4, uses_mem = true, used_segs |= 1u << kSs, inf.retry = true;
                if (in.mod == 3) written |= gpr_bit(in.rm, bytes, in.rex);
                else writes_mem = true;
            }
            break;
        case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
            if (in.rm != 0) used |= (1u << 0) | gpr_bit(in.rm, bytes, true), written |= (1u << 0) | gpr_bit(in.rm, bytes, true);
            break;
        case 0x98: used |= 1u << 0, written |= 1u << 0; break;
        case 0x99: used |= 1u << 0, written |= 1u << 2; break;
        case 0x9B:
            if (!(_shape.direct & 8u)) fallback();
            else inf.retry = true;
            break;
        case 0x9E: used |= 1u << 0, inf.reads = kOther, inf.writes = kCf, uses_flags = true, writes_flags = true; break;
        case 0x9F: used |= 1u << 0, written |= 1u << 0, inf.reads = kAllFlags, uses_flags = true; break;
        case 0x9C:
            if (!_mode64 && !(_shape.direct & (16u | 64u)) && !(_shape.mode == 4 && (_shape.direct & 3u) == 3u)) fallback();
            else used |= 1u << 4, written |= 1u << 4, uses_mem = writes_mem = true, used_segs |= 1u << kSs, inf.reads = kAllFlags, uses_flags = true, inf.retry = true;
            break;
        case 0x9D:
            used |= 1u << 4, written |= 1u << 4, uses_mem = true, used_segs |= 1u << kSs, inf.writes = kAllFlags, writes_flags = true, inf.retry = true;
            break;
        case 0xA0: case 0xA1: case 0xA2: case 0xA3:
            uses_mem = true, used_segs |= static_cast<uint8_t>(1u << in.seg), inf.retry = true;
            if (op & 2u) used |= gpr_bit(0, bytes, true), writes_mem = true;
            else written |= gpr_bit(0, bytes, true);
            break;
        case 0xA4: case 0xA5: case 0xAA: case 0xAB:
            if ((!in.rep || in.rep == 0xF3) && bytes <= gpr_bytes()) {
                const bool from = (op & 0xFEu) == 0xA4;
                used |= static_cast<uint16_t>((1u << 7) | (from ? (1u << 6) : (1u << 0)) | (in.rep ? (1u << 1) : 0u));
                written |= static_cast<uint16_t>((1u << 7) | (from ? (1u << 6) : 0u) | (in.rep ? (1u << 1) : 0u));
                uses_mem = writes_mem = true, used_segs |= static_cast<uint8_t>((1u << kEs) | (from ? (1u << in.seg) : 0u)), inf.retry = true;
            } else {
                fallback();
            }
            break;
        case 0xA6: case 0xA7: case 0xAE: case 0xAF:
            if (bytes <= gpr_bytes()) {
                const bool is_cmps = (op & 0xFEu) == 0xA6;
                used |= static_cast<uint16_t>((1u << 7) | (is_cmps ? (1u << 6) : (1u << 0)) | (in.rep ? (1u << 1) : 0u));
                written |= static_cast<uint16_t>((1u << 7) | (is_cmps ? (1u << 6) : 0u) | (in.rep ? (1u << 1) : 0u));
                uses_mem = true, used_segs |= static_cast<uint8_t>((1u << kEs) | (is_cmps ? (1u << in.seg) : 0u)), inf.retry = true, writes_flags = true;
                if (in.rep) inf.reads = kAllFlags, uses_flags = true;
                else inf.writes = kAllFlags;
            } else {
                fallback();
            }
            break;
        case 0xAC: case 0xAD:
            if (!in.rep && bytes <= gpr_bytes()) {
                used |= 1u << 6, written |= (1u << 0) | (1u << 6), uses_mem = true, used_segs |= static_cast<uint8_t>(1u << in.seg), inf.retry = true;
            } else {
                fallback();
            }
            break;
        case 0xA8: case 0xA9:
            used |= gpr_bit(0, bytes, true), inf.writes = kAllFlags, writes_flags = true;
            break;
        case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
            written |= gpr_bit(in.rm, bytes, in.rex);
            break;
        case 0xC0: case 0xC1: case 0xD0: case 0xD1: {
            const uint32_t smask = bytes == 8 ? 63u : 31u;
            const uint32_t by = op < 0xD0 ? static_cast<uint32_t>(in.imm) & smask : 1u;
            if (jn.patched) { fallback(); break; }
            if (by == 0 && in.mod == 3) {
                if (_mode64 && bytes == 4) used |= gpr_bit(in.rm, 4, in.rex), written |= gpr_bit(in.rm, 4, in.rex);
                break;
            }
            if ((which == 0 || which == 1) && by > 0) {
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex), written |= gpr_bit(in.rm, bytes, in.rex);
                else writes_mem = true;
                inf.writes = kCf, writes_flags = true;
                break;
            }
            if ((which == 2 || which == 3) && by > 0) {
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex), written |= gpr_bit(in.rm, bytes, in.rex);
                else writes_mem = true;
                inf.reads = kCf, inf.writes = kCf, uses_flags = true, writes_flags = true;
                break;
            }
            if (which < 4 || by == 0 || by >= bytes * 8u) { fallback(); break; }
            if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex), written |= gpr_bit(in.rm, bytes, in.rex);
            else writes_mem = true;
            inf.writes = kAllFlags, writes_flags = true;
            break;
        }
        case 0xD7:
            used |= (1u << 0) | (1u << 3), written |= 1u << 0, uses_mem = true, used_segs |= static_cast<uint8_t>(1u << in.seg), inf.retry = true;
            break;
        case 0xD2: case 0xD3:
            if (which >= 4 || which == 0 || which == 1) {
                used |= 1u << 1;
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex), written |= gpr_bit(in.rm, bytes, in.rex);
                else writes_mem = true;
                inf.reads = kAllFlags, uses_flags = true, writes_flags = true;
            } else {
                fallback();
            }
            break;
        case 0xC6: case 0xC7:
            if (which) fallback();
            else if (in.mod == 3) written |= gpr_bit(in.rm, bytes, in.rex);
            else writes_mem = true;
            break;
        case 0xC8:
            if (jn.patched || (in.imm & 31u)) fallback();
            else used |= (1u << 4) | (1u << 5), written |= (1u << 4) | (1u << 5), uses_mem = writes_mem = true, used_segs |= 1u << kSs, inf.retry = true;
            break;
        case 0xC9:
            used |= 1u << 5, written |= (1u << 4) | (1u << 5), uses_mem = true, used_segs |= 1u << kSs, inf.retry = true;
            break;
        case 0xF5:
            inf.reads = kCf, inf.writes = kCf, uses_flags = true, writes_flags = true;
            break;
        case 0xF8: case 0xF9:
            inf.writes = kCf, writes_flags = true;
            break;
        case 0xF6: case 0xF7:
            if (which < 2) {
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
                inf.writes = kAllFlags, writes_flags = true;
            } else if (which < 4) {
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex), written |= gpr_bit(in.rm, bytes, in.rex);
                else writes_mem = true;
                if (which == 3) inf.writes = kAllFlags, writes_flags = true;
            } else if (which <= 5) {
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
                used |= 1u << 0;
                written |= bytes == 1 ? (1u << 0) : static_cast<uint16_t>((1u << 0) | (1u << 2));
                inf.writes = kAllFlags, writes_flags = true;
            } else if (bytes <= 2 || _b.wide) {
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
                used |= bytes == 1 ? (1u << 0) : static_cast<uint16_t>((1u << 0) | (1u << 2));
                written |= bytes == 1 ? (1u << 0) : static_cast<uint16_t>((1u << 0) | (1u << 2));
                inf.retry = true;
            } else {
                fallback();
            }
            break;
        case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
            if ((_shape.direct & 8u) && supports_x87(in)) {
                if (!(op == 0xD9 && in.mod != 3 && (which == 5 || which == 7)) && !(op == 0xDB && in.mod == 3 && which == 4 && (in.rm & 7u) == 2)) uses_x87 = true;
                if (in.mod != 3 && ((op == 0xD9 && (which == 2 || which == 3 || which == 7)) ||
                                    (op == 0xDB && which >= 1 && which <= 3) ||
                                    (op == 0xDD && (which == 1 || which == 2 || which == 3 || which == 7)) ||
                                    (op == 0xDF && (which == 1 || which == 2 || which == 3 || which == 7))))
                    writes_mem = true;
                if ((op == 0xDA || op == 0xDB) && in.mod == 3 && which < 4) {
                    static constexpr uint8_t kFcmovCc[4] = {0x2, 0x4, 0x6, 0xA};
                    inf.reads = flag_reads_cc(kFcmovCc[which]), uses_flags = true;
                }
                if (op == 0xDF && in.mod == 3 && (in.reg & 7u) == 4 && (in.rm & 7u) == 0) used |= 1u, written |= 1u;
                if ((op == 0xDB || op == 0xDF) && in.mod == 3 && ((in.reg & 7u) == 5 || (in.reg & 7u) == 6)) inf.writes = kAllFlags, writes_flags = true;
            } else {
                fallback();
            }
            break;
        case 0xFE: case 0xFF:
            if (which < 2) {
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex), written |= gpr_bit(in.rm, bytes, in.rex);
                else writes_mem = true;
                inf.writes = kOther, writes_flags = true, uses_flags = true;
            } else if (which == 6 && op == 0xFF) {
                if (in.mod == 3) used |= gpr_bit(in.rm, bytes, in.rex);
                used |= 1u << 4, written |= 1u << 4, uses_mem = writes_mem = true, used_segs |= 1u << kSs, inf.retry = true;
            } else {
                fallback();
            }
            break;
        default:
            fallback();
            break;
        }
    }

    // Backward fixed-point flag liveness across all blocks in the region.
    std::vector<uint8_t> in_live(nblocks, 0), out_live(nblocks, 0);
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t bi = nblocks; bi-- > 0;) {
            const JitBlock& b = _region.blocks[bi];
            const Flow fl = region_flow(_region.insns[b.first + b.count - 1u].in);
            uint8_t live = 0;
            if (fl == Flow::kLeave) {
                live = b.taken >= 0 ? in_live[static_cast<size_t>(b.taken)]
                     : b.next >= 0  ? in_live[static_cast<size_t>(b.next)]
                                    : kAllFlags;
            } else {
                if (fl == Flow::kBranch || fl == Flow::kJump) live |= b.taken < 0 ? kAllFlags : in_live[static_cast<size_t>(b.taken)];
                if (fl == Flow::kBranch || fl == Flow::kPlain) live |= b.next < 0 ? kAllFlags : in_live[static_cast<size_t>(b.next)];
            }
            out_live[bi] = live;
            for (uint32_t k = b.first + b.count; k-- > b.first;) {
                _live_flags[k] = live;
                const Info& inf = info[k];
                if (inf.calls_step) {
                    live = kAllFlags;
                } else {
                    live = static_cast<uint8_t>((live & ~inf.writes) | inf.reads);
                }
            }
            if (live != in_live[bi]) in_live[bi] = live, changed = true;
        }
    }

    _block_in_live = std::move(in_live);

    // Forward fixed-point reaching-FlagOp analysis across region blocks so join blocks
    // whose predecessors all agree on the same FlagOp skip the dynamic dispatch ladder.
    auto flag_effect = [&](size_t k, const FlagSummary& prev) -> FlagSummary {
        const Info& inf = info[k];
        if (inf.calls_step) return {FlagSummary::kUnknown};
        const JitInsn& jn = _region.insns[k];
        const Insn& in = jn.in;
        const uint32_t op = in.op, bytes = in.size, which = in.reg & 7u;
        const uint8_t live = _live_flags[k];
        const Flow fl = region_flow(in);
        if (fl != Flow::kPlain) {
            if (fl == Flow::kLeave && (op == 0xCD || op == 0xCF || op == (kOp0F | 0x05) || op == (kOp0F | 0x07))) return {FlagSummary::kUnknown};
            return prev;
        }
        if (op < 0x40 && (op & 7u) < 6) {
            if (!live) return prev;
            const uint32_t kind = op >> 3;
            if (in.mod == 3 && !(op & 4u) && (kind == 5 || kind == 6) && in.reg == in.rm)
                return {FlagSummary::kKnown, FlagOp::kLogic, static_cast<uint8_t>(bytes), true};
            if (kind == 1 || kind == 4 || kind == 6) return {FlagSummary::kKnown, FlagOp::kLogic, static_cast<uint8_t>(bytes), true};
            if (kind == 0) return {FlagSummary::kKnown, FlagOp::kAdd, static_cast<uint8_t>(bytes), true};
            if (kind == 2) return {FlagSummary::kUnknown};
            if (kind == 5 || kind == 7) return {FlagSummary::kKnown, FlagOp::kSub, static_cast<uint8_t>(bytes), true};
            return {FlagSummary::kUnknown};
        }
        if (op & kOp0F) {
            const uint32_t op2 = op & 0xFFu;
            if ((op & ~0xFFu) != kOp0F) return prev;
            if (op2 == 0xAF) return live ? FlagSummary{FlagSummary::kKnown, FlagOp::kProduct, static_cast<uint8_t>(bytes), true} : prev;
            if (op2 == 0xB0 || op2 == 0xB1) return live ? FlagSummary{FlagSummary::kKnown, FlagOp::kSub, static_cast<uint8_t>(bytes), true} : prev;
            if (op2 == 0xC0 || op2 == 0xC1) return live ? FlagSummary{FlagSummary::kKnown, FlagOp::kAdd, static_cast<uint8_t>(bytes), true} : prev;
            if (op2 == 0x2E || op2 == 0x2F || (op2 == 0xB8 && in.rep == 0xF3) || op2 == 0xBC || op2 == 0xBD)
                return live || op2 == 0x2E || op2 == 0x2F ? FlagSummary{FlagSummary::kSettled} : prev;
            if (op2 == 0xA3 || op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB || op2 == 0xBA) {
                if (!live) return prev;
                return !(live & ~kCf) ? FlagSummary{FlagSummary::kKnown, FlagOp::kProduct, static_cast<uint8_t>(bytes), true} : FlagSummary{FlagSummary::kSettled};
            }
            if (op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAC || op2 == 0xAD) return live ? FlagSummary{FlagSummary::kUnknown} : prev;
            return prev;
        }
        switch (op) {
        case 0x80: case 0x81: case 0x83:
            if (!live) return prev;
            if (which == 1 || which == 4 || which == 6) return {FlagSummary::kKnown, FlagOp::kLogic, static_cast<uint8_t>(bytes), true};
            if (which == 0) return {FlagSummary::kKnown, FlagOp::kAdd, static_cast<uint8_t>(bytes), true};
            if (which == 5 || which == 7) return {FlagSummary::kKnown, FlagOp::kSub, static_cast<uint8_t>(bytes), true};
            return {FlagSummary::kUnknown};
        case 0x84: case 0x85: case 0xA8: case 0xA9:
            return live ? FlagSummary{FlagSummary::kKnown, FlagOp::kLogic, static_cast<uint8_t>(bytes), true} : prev;
        case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
        case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
            return (live & kOther) ? FlagSummary{FlagSummary::kKnown, (op & 8u) ? FlagOp::kDec : FlagOp::kInc, static_cast<uint8_t>(bytes), true} : prev;
        case 0xFE: case 0xFF:
            if (which < 2) return (live & kOther) ? FlagSummary{FlagSummary::kKnown, which ? FlagOp::kDec : FlagOp::kInc, static_cast<uint8_t>(bytes), true} : prev;
            return prev;
        case 0x69: case 0x6B:
            return live ? FlagSummary{FlagSummary::kKnown, FlagOp::kProduct, static_cast<uint8_t>(bytes), true} : prev;
        case 0xF6: case 0xF7:
            if (!live) return prev;
            if (which < 2) return {FlagSummary::kKnown, FlagOp::kLogic, static_cast<uint8_t>(bytes), true};
            if (which == 3) return {FlagSummary::kKnown, FlagOp::kSub, static_cast<uint8_t>(bytes), true};
            if (which == 4 || which == 5) return {FlagSummary::kKnown, FlagOp::kProduct, static_cast<uint8_t>(bytes), true};
            return prev;
        case 0xC0: case 0xC1: case 0xD0: case 0xD1: {
            if (!live) return prev;
            const uint32_t smask = bytes == 8 ? 63u : 31u;
            const uint32_t by = op < 0xD0 ? static_cast<uint32_t>(in.imm) & smask : 1u;
            if (by == 0) return prev;
            if (which < 4) return !(live & ~kCf) ? FlagSummary{FlagSummary::kKnown, FlagOp::kProduct, static_cast<uint8_t>(bytes), true} : FlagSummary{FlagSummary::kSettled};
            return {FlagSummary::kKnown, (which == 4 || which == 6) ? FlagOp::kShl : which == 5 ? FlagOp::kShr : FlagOp::kSar, static_cast<uint8_t>(bytes), true};
        }
        case 0xD2: case 0xD3:
            return live ? FlagSummary{FlagSummary::kUnknown} : prev;
        case 0xF5: case 0xF8: case 0xF9:
            if (!live) return prev;
            return !(live & ~kCf) ? FlagSummary{FlagSummary::kKnown, FlagOp::kProduct, 4, true} : FlagSummary{FlagSummary::kSettled};
        case 0x9C: case 0x9D: case 0x9E: case 0x9F:
            return {FlagSummary::kSettled};
        case 0xA6: case 0xA7: case 0xAE: case 0xAF:
            if (in.rep) return {FlagSummary::kUnknown};
            return live ? FlagSummary{FlagSummary::kKnown, FlagOp::kSub, static_cast<uint8_t>(bytes), true} : prev;
        case 0xDB: case 0xDF:
            if (in.mod == 3 && ((in.reg & 7u) == 5 || (in.reg & 7u) == 6)) return {FlagSummary::kSettled};
            return prev;
        default: return prev;
        }
    };
    auto join_flag = [](const FlagSummary& a, const FlagSummary& b) -> FlagSummary {
        if (a.kind == FlagSummary::kUninit) return b;
        if (b.kind == FlagSummary::kUninit) return a;
        if (a == b) return a;
        return {FlagSummary::kUnknown};
    };
    _block_in_flag.assign(nblocks, FlagSummary{});
    if (nblocks) _block_in_flag[0] = {FlagSummary::kUnknown};
    for (bool fchanged = true; fchanged;) {
        fchanged = false;
        for (size_t bi = 0; bi < nblocks; ++bi) {
            FlagSummary cur = _block_in_flag[bi];
            if (cur.kind == FlagSummary::kUninit) continue;
            const JitBlock& b = _region.blocks[bi];
            for (uint32_t k = b.first; k < b.first + b.count; ++k) cur = flag_effect(k, cur);
            auto prop = [&](int32_t to) {
                if (to < 0) return;
                const size_t ti = static_cast<size_t>(to);
                const FlagSummary joined = join_flag(_block_in_flag[ti], cur);
                if (joined != _block_in_flag[ti]) _block_in_flag[ti] = joined, fchanged = true;
            };
            prop(b.taken);
            prop(b.next);
        }
    }

    _used_gprs = static_cast<uint16_t>(used | written);
    _written_gprs = written;
    _seg_written = (_shape.direct & 64u) ? seg_written : 0u;
    _used_segs = used_segs;
    _xmm_slots_mask = _fast_tier ? 0u : static_cast<uint16_t>(xmm_sd_used & ~xmm_other);
    _xmm_slots_written = static_cast<uint16_t>(xmm_sd_written & _xmm_slots_mask);
    _uses_mem = uses_mem;
    _writes_mem = writes_mem;
    _uses_flags = uses_flags;
    _writes_flags = writes_flags;
    _uses_x87 = uses_x87;
    _has_loop = false;
    _self_reentry = false;
    for (const JitBlock& b : _region.blocks) {
        if (b.loop) _has_loop = true;
        const JitInsn& last_n = _region.insns[b.first + b.count - 1u];
        if (region_flow(last_n.in) == Flow::kLeave && last_n.in.op == 0xE8 && b.taken < 0 && branch_target(last_n.in, last_n.rip) == _region.rip)
            _self_reentry = true;
    }
    const bool direct32_hoist = _shape.mode == 4 && (_shape.direct & 3u) == 3u;
    const bool direct32_nobail = direct32_hoist && _region.no_bail;
    const bool real16_hoist = (_shape.direct & 64u) != 0 && (_shape.direct & 1u) != 0;
    const bool linux_hoist = (_shape.direct & 16u) != 0;
    const bool paged_hoist = !(_shape.direct & 19u);
    const bool flat_ds_ss = (_shape.flat >> kDs & 1u) && (_shape.flat >> kSs & 1u);
    bool leaf_ok = !_fast_tier && (((paged_hoist || direct32_hoist || linux_hoist) && flat_ds_ss) || real16_hoist);
    bool any_term_barrier = false;
    if (leaf_ok) {
        for (const JitBlock& b : _region.blocks) {
            const bool is_term = _has_loop && b.taken < 0 && b.next < 0;
            for (uint32_t k = b.first; k < b.first + b.count; ++k) {
                const Insn& in = _region.insns[k].in;
                const uint32_t op = in.op;
                if (info[k].calls_step || (in.rep != 0 && (op == 0xA4 || op == 0xA5 || op == 0xAA || op == 0xAB)) || op == (kOp0F | 0x01)) {
                    if (is_term) {
                        any_term_barrier = true;
                    } else {
                        leaf_ok = false;
                        break;
                    }
                }
            }
            if (!leaf_ok) break;
        }
    }
    _pure_leaf = leaf_ok && _has_loop;
    _num_hoisted = 0;
    _hoisted_invariant = false;
    if (leaf_ok) {
        constexpr uint8_t kSp = 4, kBp = 5;
        uint16_t hoist_written = 0;
        for (const JitBlock& b : _region.blocks) {
            if (b.taken < 0 && b.next < 0) continue; // terminal exit block cannot affect loop-invariant bases
            for (uint32_t k = b.first; k < b.first + b.count; ++k) hoist_written |= info[k].written;
        }
        uint32_t hoist_const_cnt[kMaxHoisted]{};
        auto add_hoist = [&](uint8_t base_reg, int32_t disp, uint32_t span, bool coalesce, bool is_write, bool is_const_disp) {
            if (span > 4096u) return;
            const int64_t lo = disp, hi = static_cast<int64_t>(disp) + span;
            for (uint32_t i = 0; i < _num_hoisted; ++i) {
                HoistedBase& h = _hoisted[i];
                if (h.base_reg != base_reg) continue;
                const int64_t hlo = h.disp, hhi = static_cast<int64_t>(h.disp) + h.span;
                const int64_t nlo = lo < hlo ? lo : hlo, nhi = hi > hhi ? hi : hhi;
                if (h.disp == disp || (coalesce && nhi - nlo <= 4096 && nlo >= INT32_MIN && nlo <= INT32_MAX)) {
                    if (nhi - nlo > 4096) return;
                    h.disp = static_cast<int32_t>(nlo);
                    h.span = static_cast<uint32_t>(nhi - nlo);
                    if (is_write) h.write = true;
                    if (is_const_disp) ++hoist_const_cnt[i];
                    return;
                }
            }
            if (_num_hoisted < kMaxHoisted) {
                hoist_const_cnt[_num_hoisted] = is_const_disp ? 1u : 0u;
                _hoisted[_num_hoisted++] = {base_reg, disp, span, nullptr, is_write};
            }
        };
        for (const JitBlock& b : _region.blocks) {
            uint16_t blk_written = 0;
            for (uint32_t k = b.first; k < b.first + b.count; ++k) {
                const JitInsn& jn = _region.insns[k];
                const Insn& in = jn.in;
                const uint16_t cur_written = blk_written;
                blk_written |= info[k].written;
                if (in.mod == 3 || in.base == kNoReg || in.rip || in.address != _shape.mode || (jn.patched && in.disp_bytes)) continue;
                if ((hoist_written >> in.base & 1u) || (cur_written >> in.base & 1u)) continue;
                if (real16_hoist || direct32_nobail) {
                    if (in.seg != kSs) continue;
                    if (real16_hoist && in.index != kNoReg) continue;
                } else if (in.seg != kDs && in.seg != kSs) {
                    continue;
                }
                const uint32_t op = in.op, which = in.reg & 7u;
                bool is_read = false, is_write = false;
                uint32_t mbytes = in.size;
                if (op < 0x40 && (op & 7u) < 4) {
                    const uint32_t kind = op >> 3;
                    if ((op & 2u) || kind == 7) is_read = true;
                    else is_write = true;
                } else if (op == 0x8A || op == 0x8B || op == 0x84 || op == 0x85 || op == 0x69 || op == 0x6B) {
                    is_read = true;
                } else if (op == 0x63 && _mode64) {
                    is_read = true, mbytes = in.size == 2 ? 2u : 4u;
                } else if (op == 0x88 || op == 0x89 || ((op == 0xC6 || op == 0xC7) && which == 0) || op == 0x86 || op == 0x87) {
                    is_write = true;
                } else if (op == 0x80 || op == 0x81 || op == 0x83) {
                    if (which == 7) is_read = true;
                    else is_write = true;
                } else if (op == 0xF6 || op == 0xF7) {
                    if (which < 2 || which >= 4) is_read = true;
                    else is_write = true;
                } else if (op == 0xFE || op == 0xFF) {
                    if (which < 2) is_write = true;
                    else if (op == 0xFF && which == 6) is_read = true;
                } else if (op == 0xC0 || op == 0xC1 || op == 0xD0 || op == 0xD1 || op == 0xD2 || op == 0xD3) {
                    if (!jn.patched) is_write = true;
                } else if ((op & kOp0F) && (op & ~0xFFu) == kOp0F) {
                    const uint32_t op2 = op & 0xFFu;
                    if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF) {
                        is_read = true, mbytes = (op2 & 1u) ? 2u : 1u;
                    } else if ((op2 & 0xF0u) == 0x40 || op2 == 0xAF) {
                        is_read = true;
                    } else if (op2 == 0xA4 || op2 == 0xA5 || op2 == 0xAC || op2 == 0xAD || op2 == 0xB0 || op2 == 0xB1 || op2 == 0xC0 || op2 == 0xC1) {
                        is_write = true;
                    } else if (op2 == 0xBA && !jn.patched && which >= 4) {
                        if (which == 4) is_read = true;
                        else is_write = true;
                    } else if ((_shape.direct & 8u) && !(jn.patched && in.imm_bytes) && supports_sse(in)) {
                        const bool f2 = in.rep == 0xF2, f3 = in.rep == 0xF3;
                        if (f2 || f3) {
                            if (op2 == 0x11) is_write = true, mbytes = f2 ? 8u : 4u;
                            else if (op2 == 0x10 || op2 == 0x51 || op2 == 0x58 || op2 == 0x59 || op2 == 0x5A || op2 == 0x5C || op2 == 0x5D || op2 == 0x5E || op2 == 0x5F || op2 == 0x2C)
                                is_read = true, mbytes = f2 ? 8u : 4u;
                            else if (op2 == 0x2A) is_read = true, mbytes = in.size == 8 ? 8u : 4u;
                            else if (f3 && (op2 == 0x6F || op2 == 0x7E)) is_read = true, mbytes = op2 == 0x7E ? 8u : 16u;
                            else if (f3 && op2 == 0x7F) is_write = true, mbytes = 16u;
                        } else if (op2 == 0x2E || op2 == 0x2F) {
                            is_read = true, mbytes = in.p66 ? 8u : 4u;
                        } else if (op2 == 0x11 || op2 == 0x29 || op2 == 0x7F) {
                            is_write = true, mbytes = 16u;
                        } else if (op2 == 0xD6) {
                            is_write = true, mbytes = 8u;
                        } else if (op2 == 0x10 || op2 == 0x28 || op2 == 0x6F || (op2 >= 0x51 && op2 <= 0x5F) || op2 == 0x70 ||
                                   op2 == 0x74 || op2 == 0x75 || op2 == 0x76 || op2 == 0xD4 || op2 == 0xDA || op2 == 0xDB ||
                                   op2 == 0xDE || op2 == 0xDF || op2 == 0xEB || op2 == 0xEF || (op2 >= 0xF8 && op2 <= 0xFE) ||
                                   op2 == 0x60 || op2 == 0x61 || op2 == 0x62 || op2 == 0x68 || op2 == 0x69 || op2 == 0x6A) {
                            is_read = true, mbytes = 16u;
                        }
                    }
                } else if (op >= 0xD8 && op <= 0xDF && (_shape.direct & 8u) && supports_x87(in)) {
                    if (op == 0xD8 || op == 0xDA) is_read = true, mbytes = 4u;
                    else if (op == 0xDC) is_read = true, mbytes = 8u;
                    else if (op == 0xDE) is_read = true, mbytes = 2u;
                    else if (op == 0xD9) {
                        if (which == 0) is_read = true, mbytes = 4u;
                        else if (which == 5) is_read = true, mbytes = 2u;
                        else if (which == 2 || which == 3) is_write = true, mbytes = 4u;
                        else if (which == 7) is_write = true, mbytes = 2u;
                    } else if (op == 0xDB) {
                        if (which == 0) is_read = true, mbytes = 4u;
                        else if (which >= 1 && which <= 3) is_write = true, mbytes = 4u;
                    } else if (op == 0xDD) {
                        if (which == 0) is_read = true, mbytes = 8u;
                        else if (which == 1 || which == 2 || which == 3) is_write = true, mbytes = 8u;
                        else if (which == 7) is_write = true, mbytes = 2u;
                    } else if (op == 0xDF) {
                        if (which == 0) is_read = true, mbytes = 2u;
                        else if (which == 5) is_read = true, mbytes = 8u;
                        else if (which >= 1 && which <= 3) is_write = true, mbytes = 2u;
                        else if (which == 7) is_write = true, mbytes = 8u;
                    }
                }
                if (!is_read && !is_write) continue;
                if (is_write && (_shape.direct & 4u) && in.base != kBp && in.base != kSp) continue;
                if (in.index == kNoReg) add_hoist(in.base, static_cast<int32_t>(in.disp), mbytes - 1u, true, is_write, true);
                else if (_has_loop && in.scale <= 2) add_hoist(in.base, static_cast<int32_t>(in.disp), (255u << in.scale) + mbytes - 1u, false, is_write, false);
            }
        }
        if (!_has_loop) {
            uint32_t keep_n = 0;
            for (uint32_t i = 0; i < _num_hoisted; ++i)
                if (hoist_const_cnt[i] >= 3u) _hoisted[keep_n++] = _hoisted[i];
            _num_hoisted = keep_n;
        }
        if (_num_hoisted && !any_term_barrier) {
            _hoisted_invariant = true;
            for (uint32_t i = 0; i < _num_hoisted; ++i) {
                if (_written_gprs >> _hoisted[i].base_reg & 1u) {
                    _hoisted_invariant = false;
                    break;
                }
            }
        }
    }
}

void Lowering::block(uint32_t i) {
    const JitBlock& b = _region.blocks[i];
    const uint32_t sw = _shape.stack;
    const bool direct32_stack = (_shape.direct & 19u) == 3u && sw == 4 && (_shape.flat >> kSs & 1u);
    const bool linux_stack = (_shape.direct & 16u) != 0 && (sw == 4 || sw == 8) && (_shape.flat >> kSs & 1u);
    const bool coalesce_stack = ((!(_shape.direct & 19u) && (sw == 4 || sw == 8)) || direct32_stack || linux_stack) && (_shape.flat >> kSs & 1u);
    const uint32_t max_stack_run = direct32_stack ? 4u : 16u;
    auto is_push_op = [&](const JitInsn& ji) {
        const Insn& x = ji.in;
        if (x.size != sw) return false;
        if (x.op >= 0x50 && x.op <= 0x57) return x.rm != 4;
        if (x.op == 0x68 || x.op == 0x6A) return !ji.patched;
        return false;
    };
    auto is_pop_op = [&](const JitInsn& ji) {
        const Insn& x = ji.in;
        return x.size == sw && x.op >= 0x58 && x.op <= 0x5F && x.rm != 4;
    };
    for (uint32_t k = b.first; k < b.first + b.count; ++k) {
        const JitInsn& n = _region.insns[k];
        _insn = &n;
        if (coalesce_stack && (is_push_op(n) || is_pop_op(n))) {
            const bool is_push = is_push_op(n);
            uint32_t m = 1;
            while (k + m < b.first + b.count && m < max_stack_run) {
                const JitInsn& nx = _region.insns[k + m];
                if (!(is_push ? is_push_op(nx) : is_pop_op(nx))) break;
                ++m;
            }
            if (m >= 2) {
                const uint32_t total = m * sw;
                if (is_push) {
                    const Value new_sp = _b.zext(_b.op(::Op::Sub, gpr(4), _b.c(total)), sw);
                    const Value addr = access(kSs, new_sp, total, true, retry());
                    for (uint32_t j = 0; j < m; ++j) {
                        const JitInsn& ji = _region.insns[k + j];
                        const Value val = (ji.in.op == 0x68 || ji.in.op == 0x6A) ? immediate(ji, sw) : reg(ji.in.rm, sw, true);
                        _b.store(sw, _b.at(addr, (m - 1u - j) * sw), val);
                    }
                    set_reg(4, sw, new_sp, true);
                } else {
                    const Value old_sp = gpr(4);
                    const Value addr = access(kSs, old_sp, total, false, retry());
                    for (uint32_t j = 0; j < m; ++j)
                        set_reg(_region.insns[k + j].in.rm, sw, _b.load(sw, _b.at(addr, j * sw)), true);
                    set_reg(4, sw, _b.zext(_b.op(::Op::Add, old_sp, _b.c(total)), sw), true);
                }
                k += m - 1u;
                _insn = &_region.insns[k];
                if (k + 1u == b.first + b.count) end(b, _region.insns[k]);
                continue;
            }
        }
        if (k + 2u == b.first + b.count && (n.in.op == (kOp0F | 0xBC) || n.in.op == (kOp0F | 0xBD)) && n.in.rep != 0xF3 &&
            (n.in.size == 4 || n.in.size == 8) && _live_flags[k + 1u] == 0) {
            const JitInsn& nx = _region.insns[k + 1u];
            const uint32_t cc = nx.in.op & 15u;
            if (region_flow(nx.in) == Flow::kBranch && (nx.in.op < 0xE0 || nx.in.op > 0xE3) && (cc == 4 || cc == 5)) {
                const uint32_t bytes = n.in.size, bits = bytes * 8u;
                const Value v = get(place(n.in), bytes, n.in.rex);
                const Value nz = is(::Op::Ne, v, bytes == 8 ? _b.c64(0) : _b.c(0));
                const Value bit = (n.in.op & 0xFFu) == 0xBC ? _b.op(::Op::Ctz, v, bits)
                                                            : _b.op(::Op::Sub, _b.c(bits - 1u), _b.op(::Op::Clz, v, bits));
                set_reg(n.in.reg, gpr_bytes(), _b.select(nz, _b.zext(bit, bytes), gpr(n.in.reg)), true);
                const uint32_t cost = b.count ? b.count : 1u;
                emit_branch(nz, cc == 4, b, nx.rip, cost);
                break;
            }
        }
        if (k + 2u == b.first + b.count && (_shape.direct & 8u) && !n.in.rep &&
            (n.in.op == (kOp0F | 0x2E) || n.in.op == (kOp0F | 0x2F)) && _live_flags[k + 1u] == 0) {
            const JitInsn& nx = _region.insns[k + 1u];
            const uint32_t cc = nx.in.op & 15u;
            if (region_flow(nx.in) == Flow::kBranch && (nx.in.op < 0xE0 || nx.in.op > 0xE3) &&
                (cc == 2 || cc == 3 || cc == 6 || cc == 7)) {
                const bool is_sd = n.in.p66, mem = n.in.mod != 3;
                const uint32_t r = n.in.reg & 15u, rm = n.in.rm & 15u;
                auto xmm_p = [&](uint32_t idx) {
                    return (is_sd && _xmm_slot[idx]) ? _xmm_slot[idx]
                                                     : _b.at(_state, static_cast<uint32_t>(offsetof(JitState, sse) + offsetof(JitState::Sse, xmm) + idx * 16u));
                };
                const Value a = _b.fload(is_sd ? 8u : 4u, xmm_p(r));
                const Value bv = mem ? (is_sd ? load_f64(n.in.seg, offset(n.in)) : _b.fload(4, access(n.in.seg, offset(n.in), 4, false, retry())))
                                     : _b.fload(is_sd ? 8u : 4u, xmm_p(rm));
                const Value cmp = _b.fcmp((cc == 6 || cc == 7) ? ::Op::FLt : ::Op::FLe, bv, a);
                const bool flip = cc == 2 || cc == 6;
                const uint32_t cost = b.count ? b.count : 1u;
                emit_branch(cmp, flip, b, nx.rip, cost);
                break;
            }
        }
        const bool last = k + 1u == b.first + b.count;
        const uint8_t live = _live_flags[k];
        if (region_flow(n.in) == Flow::kPlain && !(n.in.op & kOp0F ? plain_0f(n, live) : plain(n, live))) step(n);
        if (last) end(b, n);
    }
}

void Lowering::run() {
    analyze();
    _blocks.resize(_region.blocks.size());
    _b.bb = _b.block();
    _state = _b.add(_b.f->newInst(::Op::Arg, IT_W, _b.bb));
    _state->imm = 0;
    if (_cc_jit) {
        _arg_direct_ram = _b.add(_b.f->newInst(::Op::Arg, IT_W, _b.bb));
        _arg_direct_ram->imm = 1;
        _arg_page_map = _b.add(_b.f->newInst(::Op::Arg, IT_W, _b.bb));
        _arg_page_map->imm = 2;
        _arg_budget = _b.add(_b.f->newInst(::Op::Arg, IT_W, _b.bb));
        _arg_budget->imm = 3;
    }
    if (!_fast_tier) {
        const uint32_t gb = gpr_bytes(), fb = flag_bytes();
        for (uint32_t i = 0; i < gpr_count(); ++i)
            if (_used_gprs >> i & 1u) _gpr_slot[i] = _b.slot(gb, gb);
        for (uint32_t i = 0; i < kGprs; ++i)
            if (_xmm_slots_mask >> i & 1u) _xmm_slot[i] = _b.slot(8, 8);
        _budget_slot = _b.slot(4, 4);
        if (_uses_flags || _writes_flags) {
            _flag_slot[0] = _b.slot(4, 4);
            _flag_slot[1] = _b.slot(fb, fb);
            _flag_slot[2] = _b.slot(fb, fb);
            _flag_slot[3] = _b.slot(fb, fb);
        }
    } else if (_cc_jit) {
        _budget_slot = _b.slot(4, 4);
    }
    if (_cc_jit) _b.store(4, _budget_slot, _arg_budget);
    if (_uses_x87) {
        _x87_top_slot = _b.slot(4, 4);
        _x87_tmp_slot = _b.slot(8, 8);
    }
    if (_uses_mem) {
        if (_shape.direct & 16u) {
            _arena_size = kept(sizeof(uintptr_t), offsetof(JitState, arena_size));
            _arena_end4 = _b.op(::Op::Sub, _arena_size, _mode64 ? _b.c64(3) : _b.word(3));
            if (_writes_mem) _page_map = _cc_jit ? _arg_page_map : kept(sizeof(uintptr_t), offsetof(JitState, page_map));
        }
        if (_mode64) {
            if (_shape.direct & 32u) _direct_ram = _cc_jit ? _arg_direct_ram : kept(sizeof(uintptr_t), offsetof(JitState, direct_ram));
            if (!(_shape.direct & 16u)) _lines_base = kept(sizeof(uintptr_t), offsetof(JitState, lines64));
        } else {
            for (uint32_t s = 0; s < 6; ++s) {
                if ((_shape.flat >> s & 1u) || !(_used_segs >> s & 1u)) continue;
                const size_t off = offsetof(JitState, segments) + s * sizeof(JitState::Segment);
                if (!(_seg_written >> s & 1u)) _seg_base[s] = kept(4, off + offsetof(JitState::Segment, base));
                if (!(_shape.direct & (16u | 64u))) {
                    _seg_load_end[s] = kept(4, off + offsetof(JitState::Segment, load_end));
                    if (_writes_mem) _seg_store_end[s] = kept(4, off + offsetof(JitState::Segment, store_end));
                }
            }
            if (_shape.direct & 23u) {
                _direct_ram = _cc_jit ? _arg_direct_ram : kept(sizeof(uintptr_t), offsetof(JitState, direct_ram));
                const bool direct32 = _shape.mode == 4 && (_shape.direct & 3u) == 3u;
                if ((_shape.direct & 1u) && !direct32) {
                    _direct_end = kept(4, offsetof(JitState, direct_end));
                }
                if (_shape.direct & 2u) {
                    _high_end = kept(4, offsetof(JitState, high_end));
                    _high_span = _b.op(::Op::Sub, _high_end, _b.c(0x100000u));
                }
                if (_writes_mem && (_shape.direct & 3u) && !_page_map)
                    _page_map = _cc_jit ? _arg_page_map : kept(sizeof(uintptr_t), offsetof(JitState, page_map));
                if (_pure_leaf && (_shape.direct & 4u) && _writes_mem) {
                    _vga_direct = kept(sizeof(uintptr_t), offsetof(JitState, vga_direct));
                    _vga_base = _b.load(sizeof(uintptr_t), _b.at(_vga_direct, static_cast<uint32_t>(offsetof(Vga::Direct, base))));
                    _vga_all_planes = _b.load(4, _b.at(_vga_direct, static_cast<uint32_t>(offsetof(Vga::Direct, all_planes))));
                    for (uint32_t li = 0; li < 3; ++li)
                        _vga_limit[li] = _b.load(4, _b.at(_vga_direct, static_cast<uint32_t>(offsetof(Vga::Direct, limit) + li * 4u)));
                }
            }
            if (!(_shape.direct & 17u)) _lines_base = kept(sizeof(uintptr_t), offsetof(JitState, lines));
        }
    }
    if (!_fast_tier) {
        _reentry_bb = _b.block();
        _b.br(_reentry_bb);
        _b.bb = _reentry_bb;
        const uint32_t gb = gpr_bytes(), fb = flag_bytes();
        for (uint32_t i = 0; i < gpr_count(); ++i) {
            if (!(_used_gprs >> i & 1u)) continue;
            const Value init = kept(gb, kRegs + kGprOffset[i]);
            _b.store(gb, _gpr_slot[i], init);
            _env.gpr[i] = init;
        }
        for (uint32_t i = 0; i < kGprs; ++i) {
            if (!(_xmm_slots_mask >> i & 1u)) continue;
            _b.fstore(8, _xmm_slot[i], _b.fload(8, _b.at(_state, static_cast<uint32_t>(offsetof(JitState, sse) + offsetof(JitState::Sse, xmm) + i * 16u))));
        }
        if (!_cc_jit) _b.store(4, _budget_slot, kept(4, offsetof(JitState, budget)));
        if (_uses_flags || _writes_flags) {
            if (_block_in_live[0]) {
                _b.store(4, _flag_slot[0], kept(4, offsetof(JitState, flags)));
                _b.store(fb, _flag_slot[1], kept(fb, offsetof(JitState, a)));
                _b.store(fb, _flag_slot[2], kept(fb, offsetof(JitState, b)));
                _b.store(fb, _flag_slot[3], kept(fb, offsetof(JitState, c)));
            } else {
                _b.store(4, _flag_slot[0], _b.c(0));
            }
        }
    }
    if (_uses_x87) {
        const size_t sw_off = offsetof(JitState, x87) + offsetof(X87, sw);
        _b.store(4, _x87_top_slot, _b.op(::Op::And, _b.op(::Op::ShrL, kept(2, sw_off), _b.c(11)), _b.c(7)));
    }
    if (_uses_mem && _num_hoisted) {
        Value direct_end_v = _direct_end;
        if (!direct_end_v && !_mode64 && (_shape.direct & 3u) == 3u)
            direct_end_v = kept(4, offsetof(JitState, direct_end));
        for (uint32_t h = 0; h < _num_hoisted; ++h) {
            HoistedBase& hb = _hoisted[h];
            const Value base_v = _env.gpr[hb.base_reg];
            if (!base_v) continue;
            auto check_clean_pages = [&](Value ok, Value lo_va, Value host_lo) -> Value {
                const Value zero = _b.word(0);
                if (!hb.write) return _b.select(ok, host_lo, zero);
                Block *const chk = _b.block(), *const done = _b.block();
                _b.br(ok, chk, done, RirBuilder::kLikely);
                _b.bb = chk;
                Value pm = _b.load(1, _b.op(::Op::Add, _page_map, _b.op(::Op::ShrL, lo_va, _b.c(JitState::kPageShift))));
                if (hb.span) {
                    const Value hi_va = _b.op(::Op::Add, lo_va, _mode64 ? _b.c64(hb.span) : _b.word(hb.span));
                    const Value pm2 = _b.load(1, _b.op(::Op::Add, _page_map, _b.op(::Op::ShrL, hi_va, _b.c(JitState::kPageShift))));
                    pm = _b.op(::Op::Or, pm, pm2);
                }
                const Value clean_host = _b.select(is(::Op::Eq, pm, _b.c(0)), host_lo, zero);
                _b.br(done);
                _b.bb = done;
                const Value phi = _b.f->newInst(::Op::Phi, IT_W, done);
                addArg(phi, zero), addArg(phi, clean_host);
                return _b.add(phi);
            };
            if (_shape.direct & 16u) {
                if (_mode64) {
                    const Value lo_va = hb.disp ? _b.op(::Op::Add, base_v, _b.c64(static_cast<uint64_t>(static_cast<int64_t>(hb.disp)))) : base_v;
                    const Value lim = hb.span ? _b.select(is(::Op::LtU, _arena_size, _b.c64(hb.span)), _b.c64(0), _b.op(::Op::Sub, _arena_size, _b.c64(hb.span))) : _arena_size;
                    const Value ok = is(::Op::LtU, lo_va, lim);
                    const Value host_lo = (_shape.direct & 32u) ? _b.op(::Op::Add, _direct_ram, lo_va) : lo_va;
                    hb.host = check_clean_pages(ok, lo_va, host_lo);
                } else {
                    const Value lo_va = _b.zext(hb.disp ? _b.sum(base_v, _b.c(static_cast<uint32_t>(hb.disp))) : base_v, 4);
                    const Value lim = hb.span ? _b.select(is(::Op::LtU, _arena_size, _b.word(hb.span)), _b.word(0), _b.op(::Op::Sub, _arena_size, _b.word(hb.span))) : _arena_size;
                    const Value ok = is(::Op::LtU, lo_va, lim);
                    hb.host = check_clean_pages(ok, lo_va, _b.op(::Op::Add, _direct_ram, lo_va));
                }
            } else if (!_mode64 && _shape.mode == 4 && (_shape.direct & 3u) == 3u) {
                const Value lo_va = hb.disp ? _b.sum(base_v, _b.c(static_cast<uint32_t>(hb.disp))) : base_v;
                const Value rel = _b.zext(_b.op(::Op::Sub, lo_va, _b.c(0x100000u)), 4);
                const Value hi_lim = hb.span <= 3u ? _high_span
                                                   : _b.select(is(::Op::LtU, _high_span, _b.c(hb.span - 3u)), _b.c(0), _b.op(::Op::Sub, _high_span, _b.c(hb.span - 3u)));
                const Value low_lim = hb.span <= 3u ? direct_end_v
                                                    : _b.select(is(::Op::LtU, direct_end_v, _b.c(hb.span - 3u)), _b.c(0), _b.op(::Op::Sub, direct_end_v, _b.c(hb.span - 3u)));
                const Value ok = _b.op(::Op::Or, is(::Op::LtU, rel, hi_lim), is(::Op::LtU, lo_va, low_lim));
                hb.host = check_clean_pages(ok, lo_va, _b.op(::Op::Add, _direct_ram, lo_va));
            } else if ((_shape.direct & 64u) != 0 && (_shape.direct & 1u) != 0) {
                const Value lo_off = _b.zext(hb.disp ? _b.op(::Op::Add, base_v, _b.c(static_cast<uint32_t>(hb.disp))) : base_v, 2);
                const Value lo_va = _b.sum(lo_off, _seg_base[kSs]);
                const Value off_ok = is(::Op::LtU, lo_off, _b.c(0xFFFDu - hb.span));
                const Value low_lim = hb.span <= 3u ? direct_end_v
                                                    : _b.select(is(::Op::LtU, direct_end_v, _b.c(hb.span - 3u)), _b.c(0), _b.op(::Op::Sub, direct_end_v, _b.c(hb.span - 3u)));
                const Value ok = _b.op(::Op::And, off_ok, is(::Op::LtU, lo_va, low_lim));
                hb.host = check_clean_pages(ok, lo_va, _b.op(::Op::Add, _direct_ram, lo_va));
            } else if (_mode64) {
                const Value lo_va = hb.disp ? _b.op(::Op::Add, base_v, _b.c64(static_cast<uint64_t>(static_cast<int64_t>(hb.disp)))) : base_v;
                const Value hi_va = hb.span ? _b.op(::Op::Add, lo_va, _b.c64(hb.span)) : lo_va;
                const Value lo_pg = _b.op(::Op::And, lo_va, _b.c64(~uint64_t{(1u << JitState::kPageShift) - 1u}));
                const Value hi_pg = _b.op(::Op::And, hi_va, _b.c64(~uint64_t{(1u << JitState::kPageShift) - 1u}));
                const Value idx = _b.op(::Op::And, _b.op(::Op::ShrL, lo_va, _b.c(JitState::kPageShift - 5u)), _b.c((JitState::kLines64 - 1u) << 5));
                const Value line = _b.op(::Op::Add, _lines_base, idx);
                const Value tag = _b.load(8, _b.at(line, hb.write ? offsetof(JitState::Line64, store) : offsetof(JitState::Line64, load)));
                const Value ok = _b.op(::Op::And, is(::Op::Eq, lo_pg, hi_pg), is(::Op::Eq, tag, lo_pg));
                const Value host_lo = _b.op(::Op::Add, _b.load(8, _b.at(line, offsetof(JitState::Line64, host))), lo_va);
                hb.host = _b.select(ok, host_lo, _b.word(0));
            } else {
                const Value lo_va = hb.disp ? _b.sum(base_v, _b.c(static_cast<uint32_t>(hb.disp))) : base_v;
                const Value hi_va = hb.span ? _b.sum(lo_va, _b.c(hb.span)) : lo_va;
                const Value lo_pg = _b.op(::Op::And, lo_va, _b.c(0u - (1u << JitState::kPageShift)));
                const Value hi_pg = _b.op(::Op::And, hi_va, _b.c(0u - (1u << JitState::kPageShift)));
                const Value idx = _b.op(::Op::And, _b.op(::Op::ShrL, lo_va, _b.c(JitState::kPageShift - 4u)), _b.c((JitState::kLines - 1u) << 4));
                const Value line = _b.op(::Op::Add, _lines_base, idx);
                const Value tag = _b.load(4, _b.at(line, hb.write ? offsetof(JitState::Line, store) : offsetof(JitState::Line, load)));
                const Value same_pg = is(::Op::Eq, lo_pg, hi_pg);
                const Value ok = _b.op(::Op::And, same_pg, is(::Op::Eq, tag, lo_pg));
                const Value host_lo = _b.op(::Op::Add, _b.load(sizeof(uintptr_t), _b.at(line, offsetof(JitState::Line, host))), lo_va);
                hb.host = _b.select(ok, host_lo, _b.word(0));
            }
        }
    }
    _b.br(target(0, _region.rip, 0));
    while (!_todo.empty()) {
        const Todo t = _todo.back();
        _todo.pop_back();
        _env = t.env;
        _b.bb = _blocks[t.block];
        block(t.block);
    }
}

static IRFunc* function(IRModule& m, const char* name, u8 result, uint32_t params) {
    IRFunc* const f = m.A.make<IRFunc>();
    f->name = strtab.intern(name);
    f->index = m.funcs.n;
    f->retTy = result;
    f->retVal = result != IT_VOID;
    for (uint32_t i = 0; i < params; ++i) f->paramTy.push(IT_W);
    f->nparams = params;
    m.funcs.push(f);
    return f;
}

#if defined(__x86_64__)
namespace {

struct TrapEntry {
    uintptr_t fault_pc;
    uintptr_t handler_pc;
};
struct TrapSnapshot {
    std::vector<TrapEntry> entries{};
};
struct TrapRegionRec {
    uintptr_t rx_start, rx_end;
    std::vector<TrapEntry> entries{};
};

static Mutex g_trap_mutex{};
static TrapSnapshot* g_trap_active = nullptr;
static std::vector<TrapRegionRec> g_trap_regions{};
static std::vector<std::unique_ptr<TrapSnapshot>> g_trap_retired{};
static bool g_trap_installed = false;

static void vrtl_jit_sigsegv_handler(int sig, siginfo_t*, void* uctx) {
    if (uctx) {
        const TrapSnapshot* const snap = __atomic_load_n(&g_trap_active, __ATOMIC_ACQUIRE);
        if (snap && !snap->entries.empty()) {
            auto* const uc = static_cast<ucontext_t*>(uctx);
            const uintptr_t pc = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
            const TrapEntry* const data = snap->entries.data();
            size_t lo = 0, hi = snap->entries.size();
            while (lo < hi) {
                const size_t mid = lo + (hi - lo) / 2u;
                if (data[mid].fault_pc < pc) lo = mid + 1u;
                else hi = mid;
            }
            if (lo < snap->entries.size() && data[lo].fault_pc == pc) {
                uc->uc_mcontext.gregs[REG_RIP] = static_cast<greg_t>(data[lo].handler_pc);
                return;
            }
        }
    }
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(SIGSEGV, &dfl, nullptr);
    raise(sig);
}

static void trap_publish_locked() {
    auto next = std::make_unique<TrapSnapshot>();
    size_t total = 0;
    for (const TrapRegionRec& rec : g_trap_regions) total += rec.entries.size();
    if (!total) {
        __atomic_store_n(&g_trap_active, static_cast<TrapSnapshot*>(nullptr), __ATOMIC_RELEASE);
        return;
    }
    next->entries.reserve(total);
    for (const TrapRegionRec& rec : g_trap_regions)
        next->entries.insert(next->entries.end(), rec.entries.begin(), rec.entries.end());
    std::sort(next->entries.begin(), next->entries.end(),
              [](const TrapEntry& a, const TrapEntry& b) { return a.fault_pc < b.fault_pc; });
    TrapSnapshot* const ptr = next.get();
    g_trap_retired.push_back(std::move(next));
    __atomic_store_n(&g_trap_active, ptr, __ATOMIC_RELEASE);
}

} // namespace

void jit_traps_register(uintptr_t rx_start, uintptr_t rx_end, const void* sites_raw, uint32_t count) {
    if (!count || !sites_raw || rx_end <= rx_start) return;
    const auto* const sites = static_cast<const TrapSite*>(sites_raw);
    Guard g(g_trap_mutex);
    if (!g_trap_installed) {
        struct sigaction sa{};
        sa.sa_sigaction = vrtl_jit_sigsegv_handler;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGSEGV, &sa, nullptr) == 0) g_trap_installed = true;
    }
    TrapRegionRec rec{rx_start, rx_end, {}};
    rec.entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
        rec.entries.push_back({rx_start + sites[i].faultOff, rx_start + sites[i].handlerOff});
    g_trap_regions.push_back(std::move(rec));
    trap_publish_locked();
}

void jit_traps_unregister_range(uintptr_t rx_start, uintptr_t rx_end) {
    if (__builtin_expect(__atomic_load_n(&g_trap_active, __ATOMIC_ACQUIRE) == nullptr, 1)) return;
    Guard g(g_trap_mutex);
    const size_t before = g_trap_regions.size();
    g_trap_regions.erase(std::remove_if(g_trap_regions.begin(), g_trap_regions.end(),
                                        [&](const TrapRegionRec& r) { return r.rx_start < rx_end && rx_start < r.rx_end; }),
                         g_trap_regions.end());
    if (g_trap_regions.size() != before) trap_publish_locked();
}
#endif

Region::Region() = default;
Region::~Region() = default;

void Region::drop() {
#if defined(__x86_64__)
    if (image && image->base && image->size) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(image->base);
        jit_traps_unregister_range(base, base + static_cast<uintptr_t>(image->size));
    }
#endif
    code = nullptr;
    image.reset();
    verified_gen = 0;
}

CodeArena::~CodeArena() {
    for (const Chunk& c : chunks) {
#if defined(__x86_64__)
        if (c.rx) jit_traps_unregister_range(reinterpret_cast<uintptr_t>(c.rx), reinterpret_cast<uintptr_t>(c.rx) + c.size);
#endif
        if (c.rx && c.rx != c.rw) munmap(c.rx, c.size);
        if (c.rw) munmap(c.rw, c.size);
    }
}

void CodeArena::reset() {
    for (const Chunk& c : chunks) {
#if defined(__x86_64__)
        if (c.rx) jit_traps_unregister_range(reinterpret_cast<uintptr_t>(c.rx), reinterpret_cast<uintptr_t>(c.rx) + c.size);
#endif
        if (c.rx && c.rx != c.rw) munmap(c.rx, c.size);
        if (c.rw) munmap(c.rw, c.size);
    }
    chunks.clear();
    total_bytes = 0;
}

uint8_t* CodeArena::peek_rx(size_t est, size_t align) {
    if (unavailable || !est || est > kMaxBytes) return nullptr;
    // Allocate only from the active tail chunk so sealed older chunks are never re-toggled RW->RX.
    if (!chunks.empty()) {
        const Chunk& c = chunks.back();
        const size_t base_used = (seal_once && c.rx == c.rw && c.used < c.sealed_end) ? c.sealed_end : c.used;
        const size_t at = (base_used + align - 1u) & ~(align - 1u);
        if (at <= c.size && est <= c.size - at) return c.rx + at;
    }
    const size_t sz = est > kChunk ? ((est + 4095u) & ~size_t{4095u}) : kChunk;
    if (sz > kMaxBytes || total_bytes > kMaxBytes - sz) return nullptr;
    // Hint within +-512 MiB of .text on x86-64 so helper calls patch as direct rel32 without PLT/GOT.
    void* map_hint = nullptr;
#if defined(__x86_64__)
    {
        const uintptr_t anchor = reinterpret_cast<uintptr_t>(&JitCalls::load);
        const uintptr_t lo = (anchor + (64ull << 20)) & ~uintptr_t{65535u};
        const uintptr_t hi = anchor + (512ull << 20);
        const uintptr_t step = (sz + 65535u) & ~size_t{65535u};
        static uintptr_t next_hint = 0;
        uintptr_t cur = __atomic_load_n(&next_hint, __ATOMIC_RELAXED);
        for (;;) {
            const uintptr_t use = (cur < lo || cur + step > hi) ? lo : cur;
            if (__atomic_compare_exchange_n(&next_hint, &cur, use + step, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                map_hint = reinterpret_cast<void*>(use);
                break;
            }
        }
    }
#endif
#if defined(__linux__) && defined(MFD_CLOEXEC)
    // Dual RW + RX alias mapping via memfd eliminates per-region mprotect() while preserving W^X.
    const int fd = memfd_create("vrtl_jit", MFD_CLOEXEC);
    if (fd >= 0) {
        if (ftruncate(fd, static_cast<off_t>(sz)) == 0) {
            void* const rw = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            void* const rx = rw != MAP_FAILED ? mmap(map_hint, sz, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0) : MAP_FAILED;
            close(fd);
            if (rw != MAP_FAILED && rx != MAP_FAILED) {
                total_bytes += sz;
                chunks.push_back({static_cast<uint8_t*>(rw), static_cast<uint8_t*>(rx), sz, 0, 0, 0, 0});
                return static_cast<uint8_t*>(rx);
            }
            if (rw != MAP_FAILED) munmap(rw, sz);
            if (rx != MAP_FAILED) munmap(rx, sz);
        } else {
            close(fd);
        }
    }
#endif
    // Single-mapped W^X fallback (used on krnl, where SHM enforces one mapping per address space).
    void* const p = mmap(map_hint, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        unavailable = true;
        return nullptr;
    }
    total_bytes += sz;
    chunks.push_back({static_cast<uint8_t*>(p), static_cast<uint8_t*>(p), sz, 0, 0, 0, 0});
    return static_cast<uint8_t*>(p);
}

uint8_t* CodeArena::alloc(size_t bytes, size_t align, Chunk*& out_chunk, uint8_t*& out_rx) {
    out_chunk = nullptr;
    out_rx = nullptr;
    if (!peek_rx(bytes, align)) return nullptr;
    Chunk& c = chunks.back();
    const size_t base_used = (seal_once && c.rx == c.rw && c.used < c.sealed_end) ? c.sealed_end : c.used;
    const size_t at = (base_used + align - 1u) & ~(align - 1u);
    if (c.rx == c.rw) {
        const size_t lo = at & ~size_t{4095u};
        const size_t hi = (at + bytes + 4095u) & ~size_t{4095u};
        if (lo < c.sealed_end) {
            const size_t unseal_hi = hi < c.sealed_end ? hi : c.sealed_end;
            if (mprotect(c.rw + lo, unseal_hi - lo, PROT_READ | PROT_WRITE) != 0) {
                unavailable = true;
                return nullptr;
            }
        }
        c.dirty_lo = c.dirty_hi ? (lo < c.dirty_lo ? lo : c.dirty_lo) : lo;
        c.dirty_hi = c.dirty_hi ? (hi > c.dirty_hi ? hi : c.dirty_hi) : hi;
    }
    c.used = at + bytes;
    out_chunk = &c;
    out_rx = c.rx + at;
    return c.rw + at;
}

bool CodeArena::seal(Chunk& chunk) {
    if (chunk.rx != chunk.rw) return true;
    if (chunk.dirty_hi > chunk.dirty_lo) {
        if (mprotect(chunk.rw + chunk.dirty_lo, chunk.dirty_hi - chunk.dirty_lo, PROT_READ | PROT_EXEC) != 0) {
            unavailable = true;
            return false;
        }
        if (chunk.dirty_hi > chunk.sealed_end) chunk.sealed_end = chunk.dirty_hi;
        chunk.dirty_lo = chunk.dirty_hi = 0;
    }
    return true;
}

static void reset_obj(Obj& o) {
    o.text.clear();
    o.literalWords.clear();
    o.relocs.clear();
    o.farWait.clear();
    o.farSeen = 0;
    o.dataRelocs.clear();
    o.funcs.clear();
    o.imports.clear();
    o.iatSlot.clear();
    o.importArgs.clear();
    o.startOff = o.startSize = 0;
    o.textAlign = 64;
    o.startCfi.clear();
    o.rodata.clear();
    o.data.clear();
    o.relro.clear();
    o.tdata.clear();
    o.bss = o.tbss = 0;
    o.tlsAlign = 1;
    o.initArray = o.finiArray = o.dllMain = -1;
    o.dataSec.clear();
    o.dataOff.clear();
    o.dataSize.clear();
    o.dataExport.clear();
    o.dataHidden.clear();
    o.dataTls.clear();
    o.dataName.clear();
    o.dataSection.clear();
    o.lines.clear();
    o.safepoints.clear();
    o.safepointLocs.clear();
    o.patchSites.clear();
    o.trapTable.clear();
    o.fdesc.clear();
    o.importWords = false;
    o.got = -1;
    o.usedAlign = 4;
    o.padByte = 0;
    o.shrinks = o.nearGp = false;
    o.nearOff = o.gpVA = o.tdataVA = o.tlsMemsz = 0;
    o.ehSyms = -1;
    o.emitEhFrame = false;
    o.ir = nullptr;
}

struct CompileCache {
    std::unique_ptr<Target> target;
    CallSig chain_sig;
    bool has_sig = false;
    Obj object;
    ::Vec<JitSym> symbols;
    ::Vec<u32> ext_fns;
    ::Vec<void*> ext_addrs;
    ::Vec<void*> direct_ext;
    ::Vec<i32> fn_slot;
    ::Vec<u8> needs_plt;
    ::Vec<u8> stub;
};

Jit::Jit(Interpreter& interpreter) : _i(interpreter) { _hot_arena.seal_once = true; }
Jit::~Jit() { drain_rejit(true); }
void Jit::set_compile_cache(std::unique_ptr<CompileCache> c) { _compile_cache = std::move(c); }
CompileCache* Jit::ensure_rejit_cache() {
    if (!_rejit_cache) _rejit_cache = std::make_unique<CompileCache>();
    return _rejit_cache.get();
}

struct PatchExitSpec {
    uint64_t target_va = 0;
    uint64_t target_rip = 0;
    uint32_t func_idx = 0;
};

#if defined(__x86_64__)
static constexpr size_t kColdStubStride = 48;

static void emit_cold_exit_stub(uint8_t* dst, uint64_t target_rip, bool mode64, const Region* owner) {
    static_assert(offsetof(JitState, budget) < 0x7FFFFFFFu);
    static_assert(offsetof(JitState, g) + offsetof(abi::x86::VmRegs, rip) < 0x7FFFFFFFu);
    static_assert(offsetof(JitState, region) < 0x7FFFFFFFu);
    uint8_t* p = dst;
    auto put32 = [&](uint32_t v) { memcpy(p, &v, 4); p += 4; };
    auto put64 = [&](uint64_t v) { memcpy(p, &v, 8); p += 8; };
    // movl %ecx, budget_off(%rdi)
    *p++ = 0x89; *p++ = 0x8F;
    put32(static_cast<uint32_t>(offsetof(JitState, budget)));
    const uint32_t rip_off = static_cast<uint32_t>(offsetof(JitState, g) + offsetof(abi::x86::VmRegs, rip));
    if (mode64) {
        // movabsq $target_rip, %rax; movq %rax, rip_off(%rdi)
        *p++ = 0x48; *p++ = 0xB8; put64(target_rip);
        *p++ = 0x48; *p++ = 0x89; *p++ = 0x87; put32(rip_off);
    } else {
        // movl $target_rip32, rip_off(%rdi)
        *p++ = 0xC7; *p++ = 0x87; put32(rip_off); put32(static_cast<uint32_t>(target_rip));
    }
    // movabsq $owner, %rax; movq %rax, region_off(%rdi)
    *p++ = 0x48; *p++ = 0xB8; put64(reinterpret_cast<uintptr_t>(owner));
    *p++ = 0x48; *p++ = 0x89; *p++ = 0x87; put32(static_cast<uint32_t>(offsetof(JitState, region)));
    // retq
    *p++ = 0xC3;
}
#endif

enum class ArenaLoad { kOk, kFallback, kFatal };

static ArenaLoad load_in_arena(CodeArena& arena, Obj& o, Target& t, const ::Vec<JitSym>& symbols, const char* entry, void*& out_addr, void*& out_gp, CompileCache& cc,
                               const std::vector<PatchExitSpec>* patch_exits = nullptr, const Region* owner = nullptr, uint64_t region_base = 0,
                               const JitShape& shape = {}, std::vector<PatchLink>* out_patch_links = nullptr) {
    if (arena.unavailable || o.data.n || o.bss || o.imports.n || o.dataRelocs.n) return ArenaLoad::kFallback;
    const u32 plt_ent = pltStubSize(t), got_ent = t.wordBits() / 8u;
    const size_t npatch = patch_exits ? patch_exits->size() : 0u;
    ::Vec<u32>& ext_fns = cc.ext_fns;
    ::Vec<void*>& ext_addrs = cc.ext_addrs;
    ::Vec<void*>& direct_ext = cc.direct_ext;
    ::Vec<i32>& fn_slot = cc.fn_slot;
    ::Vec<u8>& needs_plt = cc.needs_plt;
    ext_fns.n = 0, ext_addrs.n = 0;
    fn_slot.assign(o.funcs.n, -1);
    needs_plt.assign(o.funcs.n, 0);
    std::vector<int32_t> patch_fn_idx{};
    if (npatch) {
        patch_fn_idx.assign(o.funcs.n, -1);
        for (size_t k = 0; k < npatch; ++k) {
            const uint32_t fi = (*patch_exits)[k].func_idx;
            if (fi < o.funcs.n) patch_fn_idx[fi] = static_cast<int32_t>(k);
        }
    }
    for (const Reloc& rel : o.relocs) {
        if (rel.skind == RS_DATA && o.dataSec[rel.sym] == Global::NONE) return ArenaLoad::kFallback;
        if ((rel.skind != RS_FUNC && rel.skind != RS_FDESC) || o.funcs[rel.sym].emitted) continue;
        if (npatch && rel.sym < patch_fn_idx.size() && patch_fn_idx[rel.sym] >= 0) continue;
        if (rel.skind == RS_FDESC) needs_plt[rel.sym] = 1;
        if (fn_slot[rel.sym] >= 0) continue;
        void* addr = nullptr;
        const std::string_view sv(S(o.funcs[rel.sym].name));
        for (const JitSym& sym : symbols)
            if (sym.name && sv == sym.name) { addr = sym.addr; break; }
        if (!addr) return ArenaLoad::kFallback;
        fn_slot[rel.sym] = static_cast<i32>(ext_fns.n);
        ext_fns.push(rel.sym);
        ext_addrs.push(addr);
    }
    const u32 plt_base = static_cast<u32>(alignUp(o.text.n, 16));
    const u64 est_plt_end = ext_fns.n ? static_cast<u64>(plt_base) + static_cast<u64>(ext_fns.n) * (plt_ent ? plt_ent : 16u) : o.text.n;
#if defined(__x86_64__)
    const u64 est_stub_base = alignUp(est_plt_end, 16);
    const u64 est_text = npatch ? est_stub_base + static_cast<u64>(npatch) * kColdStubStride : est_plt_end;
#else
    const u64 est_text = est_plt_end;
#endif
    const u64 est_total = alignUp(alignUp(alignUp(est_text, 16) + o.rodata.n, 16) + o.relro.n, got_ent) + static_cast<u64>(got_ent) * ext_fns.n;
    if (!est_total || est_total > CodeArena::kMaxBytes) return ArenaLoad::kFallback;
    uint8_t* const rx_peek = arena.peek_rx(static_cast<size_t>(est_total), 16);
    if (!rx_peek) return ArenaLoad::kFallback;
    bool has_direct = npatch > 0;
    if ((ext_fns.n || npatch) && (t.elfMachine == EM_X86_64 || t.elfMachine == EM_386) && o.text.n < (1u << 29)) {
        direct_ext.assign(o.funcs.n, nullptr);
        u32 keep = 0;
        for (u32 k = 0; k < ext_fns.n; ++k) {
            const u32 sym = ext_fns[k];
            void* const addr = ext_addrs[k];
            const int64_t dist = static_cast<int64_t>(reinterpret_cast<uintptr_t>(addr)) - static_cast<int64_t>(reinterpret_cast<uintptr_t>(rx_peek));
            const bool in_range = t.elfMachine == EM_386 || (dist >= -(1ll << 30) && dist <= (1ll << 30));
            if (!needs_plt[sym] && in_range) {
                direct_ext[sym] = addr;
                fn_slot[sym] = -1;
                has_direct = true;
            } else {
                ext_fns[keep] = sym;
                ext_addrs[keep] = addr;
                fn_slot[sym] = static_cast<i32>(keep);
                ++keep;
            }
        }
        ext_fns.n = keep;
        ext_addrs.n = keep;
    }
    if (ext_fns.n && !plt_ent) return ArenaLoad::kFallback;
    const u64 plt_end = ext_fns.n ? static_cast<u64>(plt_base) + static_cast<u64>(ext_fns.n) * plt_ent : o.text.n;
#if defined(__x86_64__)
    const u64 stub_base = alignUp(plt_end, 16);
    const u64 text_sz = npatch ? stub_base + static_cast<u64>(npatch) * kColdStubStride : plt_end;
#else
    const u64 text_sz = plt_end;
#endif
    const u64 ro_off = alignUp(text_sz, 16);
    const u64 relro_off = alignUp(ro_off + o.rodata.n, 16);
    const u64 got_off = alignUp(relro_off + o.relro.n, got_ent);
    const u64 total = got_off + static_cast<u64>(got_ent) * ext_fns.n;
    if (!total || total > CodeArena::kMaxBytes) return ArenaLoad::kFallback;
    CodeArena::Chunk* chunk = nullptr;
    uint8_t* rx_mem = nullptr;
    uint8_t* const rw_mem = arena.alloc(static_cast<size_t>(total), 16, chunk, rx_mem);
    if (!rw_mem || !rx_mem || !chunk) return ArenaLoad::kFallback;
    if (ext_fns.n) {
        o.text.resize(static_cast<u32>(plt_end));
        for (u32 s = 0; s < o.funcs.n; ++s)
            if (fn_slot[s] >= 0) o.funcs[s].off = plt_base + static_cast<u32>(fn_slot[s]) * plt_ent;
    }
#if defined(__x86_64__)
    if (npatch) {
        for (size_t k = 0; k < npatch; ++k) {
            const uint32_t fi = (*patch_exits)[k].func_idx;
            direct_ext[fi] = rx_mem + stub_base + k * kColdStubStride;
        }
    }
#endif
    Layout L{};
    L.textVA = reinterpret_cast<uintptr_t>(rx_mem);
    L.roVA = L.textVA + ro_off;
    L.relroVA = L.textVA + relro_off;
    L.dataVA = L.bssVA = L.loadVA = L.roVA;
    link(o, t, L);
    if (has_direct) {
        const u64 wrap = t.ptrBits() == 32 ? 0xFFFFFFFFull : ~0ull;
        for (const Reloc& rel : o.relocs)
            if (rel.skind == RS_FUNC && rel.sym < direct_ext.n && direct_ext[rel.sym])
                t.applyReloc(o, rel, L.textVA + rel.off, (static_cast<u64>(reinterpret_cast<uintptr_t>(direct_ext[rel.sym])) + rel.addend) & wrap);
    }
    if (ext_fns.n) {
        ::Vec<u8>& stub = cc.stub;
        for (u32 k = 0; k < ext_fns.n; ++k) {
            stub.n = 0;
            if (!emitPltStub(stub, t, L.textVA + plt_base + static_cast<u64>(k) * plt_ent, L.textVA + got_off + static_cast<u64>(k) * got_ent)) {
                (void)arena.seal(*chunk);
                return ArenaLoad::kFatal;
            }
            memcpy(o.text.p + plt_base + static_cast<u64>(k) * plt_ent, stub.p, stub.n);
            const uintptr_t a = reinterpret_cast<uintptr_t>(ext_addrs[k]);
            memcpy(rw_mem + got_off + static_cast<u64>(k) * got_ent, &a, got_ent);
        }
    }
    if (o.text.n) memcpy(rw_mem, o.text.p, o.text.n);
#if defined(__x86_64__)
    if (npatch) {
        for (size_t k = 0; k < npatch; ++k) {
            const PatchExitSpec& pe = (*patch_exits)[k];
            uint8_t* const rw_stub = rw_mem + stub_base + k * kColdStubStride;
            memset(rw_stub, 0xCC, kColdStubStride);
            emit_cold_exit_stub(rw_stub, pe.target_rip, shape.mode == 8, owner);
        }
        if (rw_mem != rx_mem && out_patch_links) {
            for (const Reloc& rel : o.relocs) {
                if (rel.skind != RS_FUNC || rel.sym >= patch_fn_idx.size() || patch_fn_idx[rel.sym] < 0) continue;
                if (rel.off >= 1u && rel.off + 4u <= o.text.n && o.text[rel.off - 1u] == 0xE9) {
                    const size_t k = static_cast<size_t>(patch_fn_idx[rel.sym]);
                    const uint32_t code_off = rel.off - 1u;
                    out_patch_links->push_back(PatchLink{
                        rw_mem + code_off,
                        rx_mem + code_off,
                        rx_mem + stub_base + k * kColdStubStride,
                        (*patch_exits)[k].target_va,
                        region_base,
                        shape,
                        false,
                    });
                }
            }
        }
    }
#else
    (void)owner; (void)region_base; (void)shape; (void)out_patch_links;
#endif
    if (o.rodata.n) memcpy(rw_mem + ro_off, o.rodata.p, o.rodata.n);
    if (o.relro.n) memcpy(rw_mem + relro_off, o.relro.p, o.relro.n);
    if (text_sz) {
#if defined(__ia64__)
        for (u64 k = 0; k < text_sz; k += 32)
            __asm__ volatile("fc.i %0" ::"r"(rx_mem + k) : "memory");
        __asm__ volatile(";;\n\tsync.i\n\t;;\n\tsrlz.i\n\t;;" ::: "memory");
#else
        if (rw_mem != rx_mem) __builtin___clear_cache(reinterpret_cast<char*>(rw_mem), reinterpret_cast<char*>(rw_mem + text_sz));
        __builtin___clear_cache(reinterpret_cast<char*>(rx_mem), reinterpret_cast<char*>(rx_mem + text_sz));
#endif
    }
    if (!arena.seal(*chunk)) return ArenaLoad::kFatal;
#if defined(__x86_64__)
    if (o.trapTable.n)
        jit_traps_register(reinterpret_cast<uintptr_t>(rx_mem), reinterpret_cast<uintptr_t>(rx_mem + text_sz), o.trapTable.p, o.trapTable.n);
#endif
    const std::string_view ev(entry);
    for (u32 k = 0; k < o.funcs.n; ++k) {
        if (o.funcs[k].emitted && ev == S(o.funcs[k].name)) {
            out_addr = reinterpret_cast<void*>(funcAddr(o, L, k));
            out_gp = reinterpret_cast<void*>(static_cast<uintptr_t>(L.roVA));
            return out_addr ? ArenaLoad::kOk : ArenaLoad::kFatal;
        }
    }
    return ArenaLoad::kFatal;
}

bool compile(Region& r, int opt_level, CodeArena* arena, Jit* jit, CompileCache* cache_override, const CompileSink* sink,
             std::vector<PatchLink>* out_patch_links) {
    CompileCache local_cache;
    CompileCache* cc = cache_override ? cache_override : (jit ? jit->compile_cache() : &local_cache);
    if (!cache_override && jit && !cc) {
        auto created = std::make_unique<CompileCache>();
        cc = created.get();
        jit->set_compile_cache(std::move(created));
    }
    if (!cc->target) {
        const char* const host = hostTarget();
        cc->target.reset(host ? targetByName(host) : nullptr);
        if (cc->target) enableHostExts(*cc->target, false);
    }
    Target* const t = cc->target.get();
    if (!t) return false;
    t->resetPool();
    IRModule m;
    m.wordBits = t->wordBits();
    m.ptrBits = t->ptrBits();
    m.cc = t->cc;
#if defined(__x86_64__)
    constexpr bool kUseCCJit = true;
#else
    constexpr bool kUseCCJit = false;
#endif
    ::Vec<JitSym>& symbols = cc->symbols;
    symbols.n = 0;
    std::vector<PatchExitSpec> patch_exits{};
    struct HelperCtx {
        IRModule* m;
        ::Vec<JitSym>* symbols;
        std::vector<PatchExitSpec>* patch_exits;
    } hctx{&m, &symbols, &patch_exits};
    auto resolve = [](void* raw, Lowering::Helper h) -> uint32_t {
        struct Spec {
            const char* name;
            u8 ret;
            uint32_t params;
            void* addr;
        };
        static const Spec kSpecs[] = {
            {"vrtl_load", IT_W, 4, reinterpret_cast<void*>(&JitCalls::load)},
            {"vrtl_store", IT_VOID, 5, reinterpret_cast<void*>(&JitCalls::store)},
            {"vrtl_condition", IT_W, 2, reinterpret_cast<void*>(&JitCalls::condition)},
            {"vrtl_step", IT_W, 2, reinterpret_cast<void*>(&JitCalls::step)},
            {"vrtl_rep_string", IT_W, 2, reinterpret_cast<void*>(&JitCalls::rep_string)},
            {"vrtl_sys_flow", IT_W, 2, reinterpret_cast<void*>(&JitCalls::sys_flow)},
            {"vrtl_invlpg", IT_W, 3, reinterpret_cast<void*>(&JitCalls::invlpg)},
            {"vrtl_port_out", IT_W, 4, reinterpret_cast<void*>(&JitCalls::port_out)},
            {"vrtl_port_in", IT_W, 3, reinterpret_cast<void*>(&JitCalls::port_in)},
            {"vrtl_rdtsc", IT_W, 1, reinterpret_cast<void*>(&JitCalls::rdtsc)},
        };
        auto& c = *static_cast<HelperCtx*>(raw);
        const Spec& s = kSpecs[static_cast<size_t>(h)];
        c.symbols->push(JitSym{s.name, s.addr});
        return function(*c.m, s.name, s.ret, s.params)->index;
    };
    auto add_patch_exit = [](void* raw, uint64_t target_va, uint64_t target_rip) -> uint32_t {
        auto& c = *static_cast<HelperCtx*>(raw);
        char name[32];
        const uint32_t idx = static_cast<uint32_t>(c.patch_exits->size());
        char* p = name;
        *p++ = 'p'; *p++ = 'e'; *p++ = '_';
        uint32_t v = idx;
        char rev[16];
        int rn = 0;
        do { rev[rn++] = static_cast<char>('0' + (v % 10u)); v /= 10u; } while (v);
        while (rn--) *p++ = rev[rn];
        *p = 0;
        IRFunc* const pf = function(*c.m, name, IT_VOID, 4);
        pf->abi.cc = CC_JIT;
        c.patch_exits->push_back(PatchExitSpec{target_va, target_rip, pf->index});
        return pf->index;
    };
    if (!cc->has_sig) {
        Vec<AbiArg> cparams;
        const uint32_t nchain = kUseCCJit ? 4u : 1u;
        cparams.resize(nchain);
        for (uint32_t k = 0; k < nchain; ++k) cparams[k].ty = IT_W, cparams[k].size = m.wordBits / 8u;
        AbiArg cret{};
        cret.ty = IT_VOID, cret.size = 0;
        AbiSig asig;
        abiSignature(m, cparams, cret, asig, false, kUseCCJit ? static_cast<u8>(CC_JIT) : static_cast<u8>(0));
        cc->chain_sig.locs = std::move(asig.locs), cc->chain_sig.rets = std::move(asig.rets), cc->chain_sig.locFirst = std::move(asig.locFirst);
        cc->chain_sig.argStack = asig.argStack, cc->chain_sig.pop = asig.pop;
        cc->chain_sig.cc = kUseCCJit ? static_cast<u8>(CC_JIT) : static_cast<u8>(0);
        cc->has_sig = true;
    }
    CallSig csig;
    copyCallSig(csig, cc->chain_sig);
    const uint32_t chain_sig = m.sigs.n;
    m.sigs.push(std::move(csig));
    const bool can_patch = kUseCCJit && opt_level > 0 && arena && !arena->unavailable && !arena->full() &&
                           arena->total_bytes + (256u << 10) <= CodeArena::kMaxBytes && arena->dual_mapped() &&
                           (jit != nullptr || (sink && sink->alloc_link != nullptr)) && out_patch_links != nullptr;
    const Lowering::Calls calls{resolve, can_patch ? add_patch_exit : nullptr, &hctx, chain_sig};
    constexpr const char* kEntry = "vrtl_region";
    IRFunc* const f = function(m, kEntry, IT_VOID, kUseCCJit ? 4u : 1u);
    if constexpr (kUseCCJit) f->abi.cc = CC_JIT;
    f->exported = true;
    f->contract = 0; // preserve strict guest x87/SSE IEEE-754 rounding without host FMA contraction
    const uint8_t fround_modes = (t->features & FT_FROUND) ? t->froundModes : 0u;
    const bool has_v128 = t->elfMachine == EM_X86_64 && t->vec.bytes == 16 && (t->features & FT_VEC) != 0;
    const bool has_carry = (t->features & FT_CARRY) != 0;
    Lowering(f, m.wordBits == 64, r, calls, opt_level <= 0, jit, (t->features & FT_MULHS) != 0, sink, fround_modes,
             kUseCCJit, has_v128, has_carry, can_patch, false).run();

    Obj& object = cc->object;
    reset_obj(object);
    if (!jitCompileFunc(m, f, *t, object, opt_level)) return false;

    auto set_entry = [&](void* addr, void* gp) {
#if defined(__ia64__)
        r.desc[0] = addr;
        r.desc[1] = gp;
        r.code = addr ? reinterpret_cast<void (*)(JitState*)>(r.desc) : nullptr;
#else
        (void)gp;
        r.code = reinterpret_cast<void (*)(JitState*)>(addr);
#endif
    };
    const Region* const owner = (sink && sink->region_owner) ? sink->region_owner : &r;
    if (arena && !arena->unavailable) {
        void *fn_addr = nullptr, *fn_gp = nullptr;
        const ArenaLoad al = load_in_arena(*arena, object, *t, symbols, kEntry, fn_addr, fn_gp, *cc,
                                           patch_exits.empty() ? nullptr : &patch_exits, owner, r.base, r.shape, out_patch_links);
        if (al == ArenaLoad::kOk) {
            set_entry(fn_addr, fn_gp);
            r.image.reset();
            return r.code != nullptr;
        }
        if (al == ArenaLoad::kFatal || !patch_exits.empty()) return false;
    } else if (!patch_exits.empty()) {
        return false;
    }
    auto image = std::make_unique<JitImage>();
    StrBuf error;
    resetDiagErrors();
    jmp_buf jb;
    setFatalTrap(&jb, &error);
    const bool loaded = setjmp(jb) == 0 && (image->load(object, *t, false, nullptr, &symbols), true);
    clearFatalTrap();
    if (!loaded) return false;
#if defined(__x86_64__)
    if (object.trapTable.n && image->base && image->size)
        jit_traps_register(reinterpret_cast<uintptr_t>(image->base),
                           reinterpret_cast<uintptr_t>(image->base) + static_cast<uintptr_t>(image->size),
                           object.trapTable.p, object.trapTable.n);
#endif
    set_entry(image->lookup(object, kEntry), reinterpret_cast<void*>(static_cast<uintptr_t>(layoutAddr(object, image->L, LS_GP))));
    r.image = std::move(image);
    return r.code != nullptr;
}

} // namespace vrtl
