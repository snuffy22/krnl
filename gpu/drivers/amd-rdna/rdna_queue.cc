// AMD GFX10 compute queues and wave32 dispatch
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/amd-rdna/rdna_queue.h"
#include "drivers/amd-rdna/rdna_device.h"
#include "drivers/common/pm4.h"
#include "abi/endian.h"
#include "core/pipe.h"

namespace fb::rdna {
namespace {

// CP queue registers, GC segment 0 offsets shared by GC 10.x and 11
// (gc_10_3_0_offset.h, gc_11_0_0_offset.h). Direct HQD programming follows
// AMD's amdgpu_amdkfd_gfx_v10/v11 and gfx_v10_0/gfx_v11_0 queue descriptions.
// One resident PM4 queue on MEC1, pipe 0, queue 0, VMID 0. No KIQ or MES.
constexpr uint32_t kMecRangeLo = 0x1dfc, kMecRangeHi = 0x1dfd, kWptrPoll = 0x1e23, kPqStatus = 0x1e58;
constexpr uint32_t kMqdBase = 0x1fa9, kActive = 0x1fab, kVmid = 0x1fac, kPersistent = 0x1fad;
constexpr uint32_t kPqBase = 0x1fb1, kRptr = 0x1fb3, kReport = 0x1fb4, kPoll = 0x1fb6;
constexpr uint32_t kDoorbell = 0x1fb8, kPqControl = 0x1fba, kIbControl = 0x1fbe, kIqRptr = 0x1fc0, kDequeue = 0x1fc1;
constexpr uint32_t kMqdControl = 0x1fcb, kEopBase = 0x1fce, kEopControl = 0x1fd0, kEopRptr = 0x1fd1;
constexpr uint32_t kEopWptr = 0x1fd2, kEopEvents = 0x1fd3, kError = 0x1fdc, kEopWptrMem = 0x1fdd, kWptr = 0x1fdf;
constexpr uint32_t kMec1 = 1u << 2;
constexpr uint32_t kBellBytes = 3u * 8u; // BAR2 byte offset, first ordinary MEC ring

// Separate cache lines for all writebacks. CP expects queue/EOP sizes as
// log2(dwords)-1, and their base addresses in units of 256 bytes.
constexpr uint32_t kRingDw = 1024, kMqd = 4096, kEop = 8192, kRptrMem = 10240;
constexpr uint32_t kWptrMem = kRptrMem + 128, kFence = kWptrMem + 128, kBytes = 12288;

uint32_t rd(const Device& d, uint32_t reg) { return d.read(d.regs.cp(reg)); }
void wr(const Device& d, uint32_t reg, uint32_t value) { d.write(d.regs.cp(reg), value); }

void configure(Device& d, uint32_t offset) {
    const uint64_t base = d.mc + offset;
    volatile uint32_t* mem = reinterpret_cast<volatile uint32_t*>(d.vram + offset);
    for (uint32_t i = 0; i < kBytes / 4; ++i) mem[i] = 0;

    // The compute MQD starts with a header and the COMPUTE_* register
    // image. The HQD image at dword 128 indexes registers from CP_MQD_BASE.
    volatile uint32_t* mqd = mem + kMqd / 4;
    mqd[0] = abi::cpu_to_le32(0xc0310800);
    mqd[11] = abi::cpu_to_le32(1); // PIPELINESTAT_ENABLE
    for (unsigned i = 0; i < 2; ++i) {
        mqd[23 + i] = 0xffffffffu; // STATIC_THREAD_MGMT_SE0/1
        mqd[26 + i] = 0xffffffffu; // STATIC_THREAD_MGMT_SE2/3
    }
    mqd[32] = abi::cpu_to_le32(d.isa == Isa::kGfx11 ? 7 : 3); // COMPUTE_MISC_RESERVED reset value

    auto set = [&](uint32_t reg, uint32_t value) {
        mqd[128 + reg - kMqdBase] = abi::cpu_to_le32(value);
        wr(d, reg, value);
    };
    auto addr = [&](uint32_t reg, uint64_t a) {
        set(reg, static_cast<uint32_t>(a));
        set(reg + 1, static_cast<uint32_t>(a >> 32));
    };
    wr(d, kWptrPoll, rd(d, kWptrPoll) & ~(1u << 31));
    wr(d, kDoorbell, 0);
    addr(kEopBase, (base + kEop) >> 8);
    // Drain leaves EOP and IQ pointers from the old queue in the HQD.
    // The replacement starts with an empty EOP ring and a fresh packet stream.
    set(kEopRptr, 0);
    set(kEopWptr, 0);
    set(kEopEvents, 0);
    set(kEopWptrMem, 0);
    set(kIqRptr, 0);
    set(kEopControl, 8); // 512 dwords
    addr(kMqdBase, base + kMqd);
    set(kMqdControl, 1u << 8); // privileged MQD, VMID 0
    addr(kPqBase, base >> 8);
    // KMD queue, privileged packets, unordered dispatch, 64-dword RPTR reports.
    set(kPqControl, (1u << 31) | (1u << 30) | (1u << 28) | (3u << 20) | (5u << 8) | 9u);
    set(kIbControl, 3u << 20);
    addr(kReport, base + kRptrMem);
    addr(kPoll, base + kWptrMem);
    set(kDequeue, 0);
    set(kRptr, 0);
    addr(kWptr, 0);
    set(kVmid, 0);
    set(kPersistent, d.isa == Isa::kGfx11 ? 0x0be05501u : (0x53u << 8) | 1u); // preload the compute state
    wr(d, kMecRangeLo, kBellBytes);
    wr(d, kMecRangeHi, kBellBytes + 4);
    set(kDoorbell, (1u << 30) | kBellBytes);
    mqd[128 + kActive - kMqdBase] = abi::cpu_to_le32(1);
    d.flush();
    wr(d, kEopRptr, 1u << 31); // start EOP fetcher
    wr(d, kActive, 1);
    wr(d, kPqStatus, rd(d, kPqStatus) | 2u);
}

void snapshot(Device& d, Queue& q) {
    q.rptr = rd(d, kRptr);
    q.hw_wptr = rd(d, kWptr);
    q.active = rd(d, kActive);
    q.error = rd(d, kError);
    q.eop_rptr = rd(d, kEopRptr);
    q.eop_wptr = rd(d, kEopWptr);
    q.bell = rd(d, kDoorbell);
    q.base = rd(d, kPqBase);
}

// Abort this queue on timeout. Never reuse the writeback or retry a
// potentially non-idempotent dispatch, even if RESET_WAVES times out.
void stop(Device& d, Queue& q, bool drain) {
    if (!drain && d.gart.active) d.base.hw_lost = true;
    q.ready = false;
    const uint32_t saved = d.read(d.regs.grbm_gfx_cntl);
    d.write(d.regs.grbm_gfx_cntl, kMec1);
    if (!drain) snapshot(d, q);
    wr(d, kDoorbell, 0);
    if (drain) wr(d, kDequeue, 1); // DRAIN_PIPE
    if (!drain || !d.wait(d.regs.cp(kActive), 1, 0, 100000)) {
        wr(d, kDequeue, 2); // RESET_WAVES
        if (!d.wait(d.regs.cp(kActive), 1, 0, 100000) && d.gart.active) d.base.hw_lost = true;
    }
    d.write(d.regs.grbm_gfx_cntl, saved);
    d.write(d.regs.mec_cntl, d.regs.mec_halt);
    d.delay(50);
}

// Each dispatch occupies a fixed slot, with a NOP before the final fence.
// Packets never straddle the ring boundary. The doorbell counts dwords
// monotonically, independent of the modulo address in VRAM.
constexpr uint32_t kSlotDw = 64, kReleaseDw = 8;
struct Batch {
    volatile uint32_t* ptr;
    uint32_t n = 0;
    void operator()(uint32_t word) {
        if (n < kSlotDw) ptr[n++] = abi::cpu_to_le32(word);
    }
};

bool submit(Device& d, Queue& q, Batch& b) {
    if (b.n + 2 + kReleaseDw > kSlotDw) return false; // leave room for NOP and RELEASE_MEM
    const uint64_t fence = d.mc + q.offset + kFence;
    const uint64_t next = q.wptr + kSlotDw;
    // The low word changes even at a 32-bit rollover. Start with a zeroed fence.
    const uint32_t seq = static_cast<uint32_t>(next);
    b(pm4_type3(kPm4Nop, kSlotDw - kReleaseDw - b.n - 1));
    while (b.n < kSlotDw - kReleaseDw) b(0);
    b(pm4_type3(0x49, 7)); // RELEASE_MEM, CACHE_FLUSH_AND_INV_TS_EVENT, event index 5
    b(0x14u | (5u << 8) | (3u << 12) | (3u << 14) | (3u << 20) | (1u << 22) | (3u << 25)); // GLM/GLV/GL1/GL2 WB+INV, forward, bypass
    b(1u << 29); // low dword to MC, no interrupt
    b(static_cast<uint32_t>(fence));
    b(static_cast<uint32_t>(fence >> 32));
    b(seq);
    b(0);
    b(0);

    const uintptr_t base = d.vram + q.offset;
    *reinterpret_cast<volatile uint64_t*>(base + kWptrMem) = abi::cpu_to_le64(next);
    d.flush();
    *reinterpret_cast<volatile uint64_t*>(d.doorbell + kBellBytes) = abi::cpu_to_le64(next);
    q.wptr = next;
    const auto* done = reinterpret_cast<volatile uint32_t*>(base + kFence);
    for (uint32_t i = 0; i < 100000u; ++i) {
        d.invalidate();
        if (abi::le32_to_cpu(*done) == seq) {
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            return true;
        }
        d.delay(10);
    }
    stop(d, q, false);
    return false;
}

} // namespace

bool queue_init(Device& d, Queue& q) {
    if (q.offset || !d.mmio || !d.regs.gc ||
        sizeof(uintptr_t) < 8 || !d.doorbell || (d.doorbell & 7u) || d.doorbell_bytes < kBellBytes + 8 ||
        !d.vram || d.bytes < kBytes || (d.mc & 4095u) || d.mc > (1ull << 48) - d.bytes) return false;

    const uint32_t saved = d.read(d.regs.grbm_gfx_cntl);
    if (saved == 0xffffffffu) return false;
    d.write(d.regs.grbm_gfx_cntl, kMec1);
    const uint64_t expected = d.mc + ((d.bytes - kBytes) & ~4095u);
    const auto pair = [&](uint32_t reg) { return rd(d, reg) | (uint64_t{rd(d, reg + 1)} << 32); };
    // Only reset our own halted pipe after a service restart. A foreign HQD
    // or any live MEC must be left untouched.
    if (pair(kPqBase) == (expected >> 8) && pair(kMqdBase) == expected + kMqd &&
        (d.read(d.regs.mec_cntl) & d.regs.mec_halted) == d.regs.mec_halted) {
        if ((rd(d, kActive) & 1u) && !rd(d, kDoorbell) && rd(d, kRptr) == rd(d, kWptr)) {
            wr(d, kActive, 0);
            wr(d, kEopRptr, 1u << 28); // RESET_FETCHER
            d.delay(50);
        }
    }
    const bool active = rd(d, kActive) & 1u;
    if (active) snapshot(d, q);
    d.write(d.regs.grbm_gfx_cntl, saved);
    if (active) return false;
    q.offset = d.alloc(kBytes, 4096);
    if (!q.offset) return false;

    d.write(d.regs.mec_cntl, d.regs.mec_halt);
    d.delay(50);
    d.write(d.regs.doorbell_aper, d.read(d.regs.doorbell_aper) | 1u);
    d.write(d.regs.grbm_gfx_cntl, 0);
    // VMID 0 uses buffer descriptors only. SH_MEM_BASES (flat scratch/LDS) stays untouched.
    d.write(d.regs.sh_mem_config, (3u << 14) | (3u << 2)); // prefetch, unaligned, 64-bit
    d.write(d.regs.grbm_gfx_cntl, kMec1);
    configure(d, q.offset);
    d.write(d.regs.grbm_gfx_cntl, saved);
    d.write(d.regs.mec_cntl, d.regs.mec_run);
    d.delay(50);

    // A queue that cannot deliver a fence must never be exposed to the pipe.
    Batch probe{reinterpret_cast<volatile uint32_t*>(d.vram + q.offset)};
    q.ready = submit(d, q, probe);
    return q.ready;
}

void queue_stop(Device& d, Queue& q) {
    if (q.ready) stop(d, q, true);
}

bool queue_dispatch(Device& d, Queue& q, const QueueDispatch& a) {
    if (!q.ready || (a.shader & 255u) || a.shader < d.mc + d.floor || a.shader >= (1ull << 48) ||
        (a.shader >= d.mc + q.offset && a.shader < d.mc + q.offset + kBytes) ||
        a.user_count > 16 || !a.vgprs || a.vgprs > 256 || a.lds_bytes > 65536) return false;
    uint32_t threads = 1;
    for (unsigned i = 0; i < 3; ++i) {
        if (!a.groups[i] || a.groups[i] > gpu::pipe::kMaxGroups || !a.local[i] || a.local[i] > 1024) return false;
        threads *= a.local[i];
        if (threads > 1024) return false;
    }
    const uint32_t waves = (threads + 31) / 32;
    // RDNA2 ISA 3.6.4/6: the allocation units doubled relative to RDNA1,
    // while the register encodings still count 8 VGPRs and 512 LDS bytes.
    const uint32_t vgprs = wave32_vgpr_alloc(d.isa, a.vgprs);
    const uint32_t gran = d.isa == Isa::kGfx101 ? 512 : 1024;
    const uint32_t lds = (a.lds_bytes + gran - 1) & ~(gran - 1);
    if (vgprs * ((waves + 3) / 4) > 1024) return false; // four SIMDs per WGP

    Batch b{reinterpret_cast<volatile uint32_t*>(d.vram + q.offset) + (q.wptr & (kRingDw - 1))};
    // ACQUIRE_MEM across the entire aperture. Invalidate instruction,
    // scalar, vector and L1 caches, write back and invalidate GL2 and GLM.
    b(pm4_type3(kPm4AcquireMem, 7));
    b(0);
    b(0xffffffffu);
    b(0xffffffu);
    b(0);
    b(0);
    b(10);
    b(1u | (3u << 4) | (7u << 7) | (3u << 14));

    const uint32_t pc[] = {static_cast<uint32_t>(a.shader >> 8), static_cast<uint32_t>(a.shader >> 40)};
    const uint32_t resources[] = {
        // Round to nearest, keep denormals, DX10 clamp, WGP, MEM_ORDERED, FWD_PROGRESS.
        (vgprs / 8 - 1) | (0xf0u << 12) | (1u << 21) | (7u << 29),
        (a.user_count << 1) | (7u << 7) | (2u << 11) | ((lds / 512) << 15), // TGID_XYZ, TIDIG_COMP_CNT
    };
    constexpr auto cs = Pm4Shader::kCompute;
    pm4_set_sh_reg_seq(b, 0xb830, pc, 2, cs);
    pm4_set_sh_reg_seq(b, 0xb848, resources, 2, cs);
    pm4_set_sh_reg(b, 0xb8a0, 0, cs); // PGM_RSRC3: no shared VGPRs
    pm4_set_sh_reg(b, 0xb854, waves % 4 == 0 ? 1u << 22 : 0, cs); // SIMD_DEST_CNTL
    pm4_set_sh_reg_seq(b, 0xb81c, a.local, 3, cs);
    if (a.user_count) pm4_set_sh_reg_seq(b, 0xb900, a.user, a.user_count, cs);
    b(pm4_type3(0x15, 4) | static_cast<uint32_t>(cs)); // DISPATCH_DIRECT, compute
    for (uint32_t count : a.groups) b(count);
    b(1u | (1u << 2) | (1u << 6) | (1u << 15)); // EN, FORCE_START_AT_000, ORDER_MODE, CS_W32_EN
    return submit(d, q, b);
}

} // namespace fb::rdna
