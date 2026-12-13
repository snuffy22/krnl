// PowerPC 32-bit Mac99 HAL (OpenPIC, Zilog SCC, BAT/hash MMU, UniNorth PCI)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "hal/hal.h"
#include "abi/endian.h"
#include "../../common/boot_mods.h"
#include "../../common/ieee1275.h"

extern "C" {
extern char _trap_stack_top[];

void hal_vec_dsi();
void hal_vec_isi();
void hal_vec_prog();
void hal_vec_dec();
void hal_vec_sc();
[[noreturn]] void hal_enter_user_mode_asm(uint32_t entry, uint32_t user_sp, uint32_t arg0);
}

namespace {

using hal::ieee1275::kEsccPage;
constexpr hal::IrqId kConsoleIrq = 1;
constexpr uintptr_t kEsccCtrl = kEsccPage + 0x20;
inline uint8_t mmio_r8(uintptr_t addr) { return *reinterpret_cast<const volatile uint8_t*>(addr); }
using hal::ieee1275::console_putc;
using hal::ieee1275::console_write;
using hal::ieee1275::pci_read32;
using hal::ieee1275::pci_write32;
using hal::ieee1275::shutdown;
using hal::ieee1275::reboot;

// QEMU mac99 PowerPC timebase/decrementer frequency (~25 MHz on G4/7400).
constexpr uint64_t kPpcTimebaseHz = 25'000'000ULL;

constexpr uintptr_t kUserVirtBase = 0x10000000; // Segment 1 (SR1)
constexpr size_t    kUserVirtSize = 4 * 1024 * 1024;
constexpr size_t    kFbApertureSize = 1024 * 1024;
constexpr uintptr_t kApertureEnd = kUserVirtBase + kUserVirtSize + kFbApertureSize;
constexpr size_t    kMaxAspaces = 16;

// 64 KiB Book-S Hashed Page Table (1024 PTEGs x 8 PTEs x 8 bytes = 65536 bytes).
alignas(65536) uint32_t g_htab[16384];
bool g_aspace_used[kMaxAspaces];

hal::MemRegion g_mem_regions[1];
hal::BootModule g_boot_modules[hal::kMaxBootModules];

uint64_t timer_now() {
    uint32_t hi1, lo, hi2;
    do {
        asm volatile("mftbu %0" : "=r"(hi1));
        asm volatile("mftb  %0" : "=r"(lo));
        asm volatile("mftbu %0" : "=r"(hi2));
    } while (hi1 != hi2);
    return (static_cast<uint64_t>(hi1) << 32) | lo;
}

void timer_set_next(uint64_t deadline_ticks) {
    const uint64_t now = timer_now();
    uint64_t delta = (deadline_ticks > now) ? (deadline_ticks - now) : 1;
    if (delta > 0x7FFFFFFFULL) delta = 0x7FFFFFFFULL;
    const uint32_t dec = static_cast<uint32_t>(delta);
    asm volatile("mtdec %0" : : "r"(dec));
}

void install_vector(uintptr_t vec_addr, void (*handler)()) {
    const uint32_t addr = reinterpret_cast<uint32_t>(handler);
    auto* dst = reinterpret_cast<volatile uint32_t*>(vec_addr);
    dst[0] = 0x7C1043A6u;                         // mtsprg 0, r0
    dst[1] = 0x7C0902A6u;                         // mfctr  r0
    dst[2] = 0x7C1143A6u;                         // mtsprg 1, r0
    dst[3] = 0x3C000000u | ((addr >> 16) & 0xFFFFu); // lis r0, addr@h
    dst[4] = 0x60000000u | (addr & 0xFFFFu);      // ori r0, r0, addr@l
    dst[5] = 0x7C0903A6u;                         // mtctr  r0
    dst[6] = 0x4E800420u;                         // bctr

    for (size_t i = 0; i < 32; i += 4) {
        asm volatile("dcbf 0, %0; sync; icbi 0, %0" : : "r"(vec_addr + i) : "memory");
    }
    asm volatile("isync" ::: "memory");
}

void init_ppc_mmu() {
    // Clear all BATs first.
    const uint32_t zero = 0;
    asm volatile(
        "mtibatu 0, %0; mtibatl 0, %0\n"
        "mtibatu 1, %0; mtibatl 1, %0\n"
        "mtibatu 2, %0; mtibatl 2, %0\n"
        "mtibatu 3, %0; mtibatl 3, %0\n"
        "mtdbatu 0, %0; mtdbatl 0, %0\n"
        "mtdbatu 1, %0; mtdbatl 1, %0\n"
        "mtdbatu 2, %0; mtdbatl 2, %0\n"
        "mtdbatu 3, %0; mtdbatl 3, %0\n"
        "isync\n"
        : : "r"(zero));

    // IBAT0/DBAT0: [0x00000000, 0x08000000) 128 MiB RAM, Supervisor-only (Vs=1, Vp=0), RW.
    const uint32_t bat0u = 0x00000FFEu; // BEPI=0, BL=128M (0x3FF << 2), Vs=1, Vp=0
    const uint32_t bat0l = 0x00000002u; // BRPN=0, WIMG=0000, PP=2 (RW)
    // DBAT1: [0x80000000, 0x90000000) 256 MiB KeyLargo MMIO, Supervisor-only, CI+G, RW.
    const uint32_t bat1u = 0x80001FFEu;
    const uint32_t bat1l = 0x8000002Au; // WIMG=0101 (I|G), PP=2
    // DBAT2: [0xF0000000, 0x100000000) 256 MiB UniNorth PCI config space, Supervisor-only, CI+G, RW.
    const uint32_t bat2u = 0xF0001FFEu, bat2l = 0xF000002Au;

    asm volatile(
        "mtibatl 0, %0; mtibatu 0, %1\n"
        "mtdbatl 0, %0; mtdbatu 0, %1\n"
        "mtdbatl 1, %2; mtdbatu 1, %3\n"
        "mtdbatl 2, %4; mtdbatu 2, %5\n"
        "isync\n"
        : : "r"(bat0l), "r"(bat0u), "r"(bat1l), "r"(bat1u), "r"(bat2l), "r"(bat2u));

    // Program SDR1 to our 64 KiB Hashed Page Table (HTABMASK = 0).
    const uint32_t sdr1 = reinterpret_cast<uint32_t>(&g_htab[0]) & 0xFFFF0000u;
    asm volatile("sync; mtsdr1 %0; isync" : : "r"(sdr1) : "memory");

    // Initialize Segment Registers SR0..SR15 (Ks=0, Kp=1, N=0, VSID = 0x1000 + sr).
    for (uint32_t sr = 0; sr < 16; ++sr) {
        const uint32_t val = (1u << 29) | (0x1000u + sr);
        asm volatile("mtsrin %0, %1" : : "r"(val), "r"(sr << 28));
    }
    asm volatile("isync; tlbia; sync; isync" ::: "memory");

    // Enable IR | DR (MMU on in supervisor mode).
    uint32_t msr;
    asm volatile("mfmsr %0" : "=r"(msr));
    msr |= 0x0030u; // IR | DR
    asm volatile("mtmsr %0; isync" : : "r"(msr) : "memory");
}

hal::AspaceId aspace_create() {
    for (size_t i = 0; i < kMaxAspaces; ++i) {
        if (!g_aspace_used[i]) {
            g_aspace_used[i] = true;
            return static_cast<hal::AspaceId>(i + 1);
        }
    }
    return hal::kInvalidAspace;
}

void aspace_destroy(hal::AspaceId aspace) {
    if (aspace == 0 || aspace > kMaxAspaces) return;
    const uint32_t vsid_bits = ((aspace * 31u) & 0xFFFFFFu) << 7;
    for (size_t i = 0; i < 16384; i += 2) {
        if ((g_htab[i] & 0x80000000u) != 0 && (g_htab[i] & 0x7FFFFF80u) == vsid_bits) {
            g_htab[i] = 0;
            g_htab[i + 1] = 0;
        }
    }
    for (uint32_t va = kUserVirtBase; va < kApertureEnd; va += 4096) {
        asm volatile("tlbie %0" : : "r"(va) : "memory");
    }
    asm volatile("eieio; tlbsync; sync" ::: "memory");
    g_aspace_used[aspace - 1] = false;
}

bool aspace_map_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr pa, uint32_t flags) {
    if (aspace == 0 || aspace > kMaxAspaces) return false;
    if ((va & 0xFFF) != 0 || (pa & 0xFFF) != 0) return false;
    if (va < kUserVirtBase || va >= kApertureEnd) return false;
    if (va >= kUserVirtBase + kUserVirtSize && flags != 0 && !(flags & hal::kMapDevice)) return false;

    const uint32_t vsid = aspace * 31u, page_idx = (static_cast<uint32_t>(va) >> 12) & 0xFFFFu;
    const uint32_t api = (static_cast<uint32_t>(va) >> 22) & 0x3Fu, hash0 = (vsid ^ page_idx) & 0x3FFu;
    const uint32_t hash1 = (~hash0) & 0x3FFu;

    const uint32_t pte0_pri = (1u << 31) | (vsid << 7) | api;            // V=1, H=0
    const uint32_t pte0_sec = (1u << 31) | (vsid << 7) | (1u << 6) | api; // V=1, H=1
    uint32_t* pteg0 = &g_htab[hash0 * 16];
    uint32_t* pteg1 = &g_htab[hash1 * 16];
    if (flags == 0) {
        for (size_t i = 0; i < 8; ++i) {
            if (pteg0[i * 2] == pte0_pri) {
                pteg0[i * 2] = 0;
                asm volatile("sync; tlbie %0; sync; isync" : : "r"(va) : "memory");
                return true;
            }
            if (pteg1[i * 2] == pte0_sec) {
                pteg1[i * 2] = 0;
                asm volatile("sync; tlbie %0; sync; isync" : : "r"(va) : "memory");
                return true;
            }
        }
        return true;
    }

    const uint32_t wimg = (flags & hal::kMapDevice) ? 0x28u : 0x00u; // CI+G for MMIO
    const uint32_t pp = (flags & hal::kMapWrite) ? 2u : 3u; // With Kp=1: PP=2 is RW, PP=3 is RO
    const uint32_t pte1 = (static_cast<uint32_t>(pa) & ~0xFFFu) | (1u << 8) | (1u << 7) | wimg | pp;

    // Update existing mapping in primary or secondary PTEG first.
    for (size_t i = 0; i < 8; ++i) {
        if (pteg0[i * 2] == pte0_pri) {
            pteg0[i * 2 + 1] = pte1;
            asm volatile("sync; tlbie %0; sync; isync" : : "r"(va) : "memory");
            return true;
        }
        if (pteg1[i * 2] == pte0_sec) {
            pteg1[i * 2 + 1] = pte1;
            asm volatile("sync; tlbie %0; sync; isync" : : "r"(va) : "memory");
            return true;
        }
    }
    // Insert into primary PTEG, falling back to secondary PTEG (H=1) if primary is full.
    // Fresh PTE inserts never had a cached valid TLB entry, so eieio+sync suffices (no tlbie).
    for (size_t i = 0; i < 8; ++i) {
        if ((pteg0[i * 2] & (1u << 31)) == 0) {
            pteg0[i * 2 + 1] = pte1;
            asm volatile("eieio" ::: "memory");
            pteg0[i * 2] = pte0_pri;
            asm volatile("sync" ::: "memory");
            return true;
        }
    }
    for (size_t i = 0; i < 8; ++i) {
        if ((pteg1[i * 2] & (1u << 31)) == 0) {
            pteg1[i * 2 + 1] = pte1;
            asm volatile("eieio" ::: "memory");
            pteg1[i * 2] = pte0_sec;
            asm volatile("sync" ::: "memory");
            return true;
        }
    }
    return false;
}

hal::AspaceId g_loaded_aspace = 0xFFFFFFFFu;

void aspace_switch(hal::AspaceId aspace) {
    if (g_loaded_aspace == aspace) return;
    g_loaded_aspace = aspace;
    // Switch Segment Register 1 (0x10000000..0x1FFFFFFF) to VSID = aspace * 31.
    const uint32_t sr1 = (1u << 29) | ((aspace * 31u) & 0xFFFFFFu); // Kp=1 (user accessible via PP=2)
    asm volatile("mtsr 1, %0; isync" : : "r"(sr1) : "memory");
}

void phys_write(hal::PhysAddr pa, const void* src, size_t len) {
    auto* d = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(pa));
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < len; ++i) d[i] = s[i];
    // Flush D-cache & invalidate I-cache for loaded ELF code pages on PowerPC!
    const uintptr_t start = static_cast<uintptr_t>(pa) & ~31u, end = static_cast<uintptr_t>(pa) + len;
    for (uintptr_t a = start; a < end; a += 32) {
        asm volatile("dcbst 0, %0; sync; icbi 0, %0" : : "r"(a) : "memory");
    }
    asm volatile("sync; isync" ::: "memory");
}

void phys_zero(hal::PhysAddr pa, size_t len) {
    auto* d = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(pa));
    for (size_t i = 0; i < len; ++i) d[i] = 0;
}

bool user_range_valid(hal::VirtAddr addr, size_t len) {
    const uintptr_t end = kUserVirtBase + kUserVirtSize;
    return addr >= kUserVirtBase && addr <= end && len <= end - addr;
}

bool translate_user_page(hal::VirtAddr va, bool write, hal::PhysAddr* out_pa) {
    if (g_loaded_aspace == 0 || g_loaded_aspace > kMaxAspaces) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const uint32_t vsid = g_loaded_aspace * 31u, page_idx = (static_cast<uint32_t>(va) >> 12) & 0xFFFFu;
    const uint32_t api = (static_cast<uint32_t>(va) >> 22) & 0x3Fu, hash0 = (vsid ^ page_idx) & 0x3FFu;
    const uint32_t hash1 = (~hash0) & 0x3FFu, pte0_pri = (1u << 31) | (vsid << 7) | api;
    const uint32_t pte0_sec = (1u << 31) | (vsid << 7) | (1u << 6) | api;
    const uint32_t* pteg0 = &g_htab[hash0 * 16];
    const uint32_t* pteg1 = &g_htab[hash1 * 16];
    uint32_t pte1 = 0;
    bool found = false;
    for (size_t i = 0; i < 8; ++i) {
        if (pteg0[i * 2] == pte0_pri) { pte1 = pteg0[i * 2 + 1]; found = true; break; }
        if (pteg1[i * 2] == pte0_sec) { pte1 = pteg1[i * 2 + 1]; found = true; break; }
    }
    if (!found) return false;
    const uint32_t pp = pte1 & 3u;
    if (write && pp != 2u) return false;
    *out_pa = (pte1 & ~0xFFFu) | (static_cast<uint32_t>(va) & 0xFFFu);
    return true;
}

bool copy_from_user(void* dst, hal::VirtAddr src_user, size_t len) {
    if (!user_range_valid(src_user, len)) return false;
    auto* d = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < len) {
        const hal::VirtAddr va = src_user + done;
        hal::PhysAddr pa = 0;
        if (!translate_user_page(va, false, &pa)) return false;
        size_t chunk = 4096u - static_cast<size_t>(va & 0xFFFu);
        if (chunk > len - done) chunk = len - done;
        const auto* s = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(pa));
        for (size_t i = 0; i < chunk; ++i) d[done + i] = s[i];
        done += chunk;
    }
    return true;
}

bool copy_to_user(hal::VirtAddr dst_user, const void* src, size_t len) {
    if (!user_range_valid(dst_user, len)) return false;
    const auto* s = static_cast<const uint8_t*>(src);
    size_t done = 0;
    while (done < len) {
        const hal::VirtAddr va = dst_user + done;
        hal::PhysAddr pa = 0;
        if (!translate_user_page(va, true, &pa)) return false;
        size_t chunk = 4096u - static_cast<size_t>(va & 0xFFFu);
        if (chunk > len - done) chunk = len - done;
        auto* d = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(pa));
        for (size_t i = 0; i < chunk; ++i) d[i] = s[done + i];
        done += chunk;
    }
    return true;
}

struct TrapFrame {
    uint32_t r[32];
    uint32_t lr, ctr, cr, xer, srr0, srr1, vector, pad;
};

static_assert(sizeof(TrapFrame) <= sizeof(hal::TaskContext), "TaskContext too small");
const hal::KernelCallbacks* g_callbacks = nullptr;
TrapFrame* g_current_task = nullptr;
hal::AspaceId g_current_aspace = hal::kInvalidAspace;

uint64_t rtc_read_epoch() {
    // Monotonic PowerPC timebase offset from 2026-01-01 00:00:00 UTC (32-bit safe, no 64-bit div).
    return 1767225600ULL + (timer_now() >> 24);
}

void register_callbacks(const hal::KernelCallbacks* callbacks) { g_callbacks = callbacks; }
bool irq_enable(hal::IrqId) { return true; }

void task_init_context(hal::TaskContext* ctx, hal::VirtAddr entry, hal::VirtAddr user_sp, hal::Word arg0) {
    auto* f = reinterpret_cast<TrapFrame*>(ctx->storage);
    auto* bytes = reinterpret_cast<uint8_t*>(f);
    for (size_t i = 0; i < sizeof(TrapFrame); ++i) bytes[i] = 0;
    ctx->fpu_valid = 0;
    f->r[1] = static_cast<uint32_t>(user_sp);
    f->r[3] = static_cast<uint32_t>(arg0);
    f->srr0 = static_cast<uint32_t>(entry);
    f->srr1 = 0x0000F030u; // EE | PR | FP | ME | IR | DR
}

hal::Word ctx_get_retval(const hal::TaskContext* ctx) {
    return reinterpret_cast<const TrapFrame*>(ctx)->r[3];
}

void ctx_set_retval(hal::TaskContext* ctx, hal::Word value) {
    reinterpret_cast<TrapFrame*>(ctx)->r[3] = value;
}

void task_grant_io(hal::TaskContext*) {}

hal::TaskContext* g_current_ctx = nullptr;
alignas(16) const uint8_t g_zero_fpu[544]{};

void fpu_save(uint8_t* p) {
    uint32_t msr = 0, msr_fp = 0;
    asm volatile(
        "mfmsr %[msr]\n"
        "ori %[msr_fp], %[msr], 0x2000\n"
        "mtmsr %[msr_fp]\n"
        "isync\n"
        "stfd 0,   0(%[p])\n"  "stfd 1,   8(%[p])\n"  "stfd 2,  16(%[p])\n"  "stfd 3,  24(%[p])\n"
        "stfd 4,  32(%[p])\n"  "stfd 5,  40(%[p])\n"  "stfd 6,  48(%[p])\n"  "stfd 7,  56(%[p])\n"
        "stfd 8,  64(%[p])\n"  "stfd 9,  72(%[p])\n"  "stfd 10, 80(%[p])\n"  "stfd 11, 88(%[p])\n"
        "stfd 12, 96(%[p])\n"  "stfd 13,104(%[p])\n"  "stfd 14,112(%[p])\n"  "stfd 15,120(%[p])\n"
        "stfd 16,128(%[p])\n"  "stfd 17,136(%[p])\n"  "stfd 18,144(%[p])\n"  "stfd 19,152(%[p])\n"
        "stfd 20,160(%[p])\n"  "stfd 21,168(%[p])\n"  "stfd 22,176(%[p])\n"  "stfd 23,184(%[p])\n"
        "stfd 24,192(%[p])\n"  "stfd 25,200(%[p])\n"  "stfd 26,208(%[p])\n"  "stfd 27,216(%[p])\n"
        "stfd 28,224(%[p])\n"  "stfd 29,232(%[p])\n"  "stfd 30,240(%[p])\n"  "stfd 31,248(%[p])\n"
        "mffs 0\n"
        "stfd 0, 256(%[p])\n"
        "lfd 0, 0(%[p])\n"
        "mtmsr %[msr]\n"
        "isync\n"
        : [msr] "=&r"(msr), [msr_fp] "=&r"(msr_fp)
        : [p] "b"(p)
        : "memory");
}

void fpu_restore(const uint8_t* p) {
    uint32_t msr = 0, msr_fp = 0;
    asm volatile(
        "mfmsr %[msr]\n"
        "ori %[msr_fp], %[msr], 0x2000\n"
        "mtmsr %[msr_fp]\n"
        "isync\n"
        "lfd 0, 256(%[p])\n"
        "mtfsf 0xFF, 0\n"
        "lfd 0,   0(%[p])\n"  "lfd 1,   8(%[p])\n"  "lfd 2,  16(%[p])\n"  "lfd 3,  24(%[p])\n"
        "lfd 4,  32(%[p])\n"  "lfd 5,  40(%[p])\n"  "lfd 6,  48(%[p])\n"  "lfd 7,  56(%[p])\n"
        "lfd 8,  64(%[p])\n"  "lfd 9,  72(%[p])\n"  "lfd 10, 80(%[p])\n"  "lfd 11, 88(%[p])\n"
        "lfd 12, 96(%[p])\n"  "lfd 13,104(%[p])\n"  "lfd 14,112(%[p])\n"  "lfd 15,120(%[p])\n"
        "lfd 16,128(%[p])\n"  "lfd 17,136(%[p])\n"  "lfd 18,144(%[p])\n"  "lfd 19,152(%[p])\n"
        "lfd 20,160(%[p])\n"  "lfd 21,168(%[p])\n"  "lfd 22,176(%[p])\n"  "lfd 23,184(%[p])\n"
        "lfd 24,192(%[p])\n"  "lfd 25,200(%[p])\n"  "lfd 26,208(%[p])\n"  "lfd 27,216(%[p])\n"
        "lfd 28,224(%[p])\n"  "lfd 29,232(%[p])\n"  "lfd 30,240(%[p])\n"  "lfd 31,248(%[p])\n"
        "mtmsr %[msr]\n"
        "isync\n"
        : [msr] "=&r"(msr), [msr_fp] "=&r"(msr_fp)
        : [p] "b"(p)
        : "memory");
}

void task_set_current(hal::TaskContext* ctx, hal::AspaceId aspace) {
    if (g_current_ctx && g_current_ctx != ctx) {
        fpu_save(g_current_ctx->fpu);
        g_current_ctx->fpu_valid = 1;
    }
    if (ctx != g_current_ctx) {
        if (ctx->fpu_valid) fpu_restore(ctx->fpu);
        else fpu_restore(g_zero_fpu);
    }
    g_current_ctx = ctx;
    g_current_task = reinterpret_cast<TrapFrame*>(ctx->storage);
    g_current_aspace = aspace;
    aspace_switch(aspace);
}

[[noreturn]] void task_run_current() {
    aspace_switch(g_current_aspace);
    hal_enter_user_mode_asm(g_current_task->srr0, g_current_task->r[1], g_current_task->r[3]);
}

hal::CpuId current_cpu_id() { return 0; }
bool cpu_start(hal::CpuId, void (*)(hal::CpuId)) { return false; }
void ipi_send(hal::CpuId) {}
[[noreturn]] void halt() { for (;;) {} }
[[noreturn]] void cpu_idle() { halt(); }

constexpr uint32_t kMsrPow = 1u << 18;
constexpr uint32_t kMsrEe = 1u << 15;

void wait_for_interrupt() {
    // A decrementer interrupt here nests inside a user trap. Put its
    // frame below the live kernel stack, then restore the user trap top.
    uint32_t msr, trap_top;
    asm volatile("mfmsr %0" : "=r"(msr));
    asm volatile("mfsprg %0, 2; mtsprg 2, 1; sync; mtmsr %1; isync; mtsprg 2, %0"
                 : "=&r"(trap_top) : "r"(msr | kMsrPow | kMsrEe) : "memory");
}

} // namespace

extern "C" void hal_trap_handler(TrapFrame* frame) {
    const bool from_user = (frame->srr1 & (1u << 14)) != 0; // MSR.PR
    if (from_user && g_current_task) *g_current_task = *frame;
    TrapFrame* caller = from_user ? g_current_task : nullptr;

    if (frame->vector == 0x900) { // Decrementer timer interrupt
        if (!from_user) frame->srr1 &= ~(kMsrPow | kMsrEe);
        // The ESCC has no routed interrupt here. Sample RR0 without consuming data.
        if (g_callbacks && g_callbacks->on_irq && (mmio_r8(kEsccCtrl) & 1u)) {
            g_callbacks->on_irq(kConsoleIrq);
        }
        if (g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        if (from_user && g_current_task) *frame = *g_current_task;
        return;
    }

    if (frame->vector == 0xC00) { // System Call (sc)
        if (g_callbacks && g_callbacks->on_syscall) {
            intptr_t res = g_callbacks->on_syscall(frame->r[0], frame->r[3], frame->r[4], frame->r[5]);
            if (caller) caller->r[3] = static_cast<uint32_t>(res);
            else frame->r[3] = static_cast<uint32_t>(res);
        } else if (caller) {
            caller->r[3] = static_cast<uint32_t>(-1);
        }
        if (from_user && g_current_task) *frame = *g_current_task;
        return;
    }

    if (!from_user) halt();

    uint32_t dar = 0;
    asm volatile("mfdar %0" : "=r"(dar));
    if (g_callbacks && g_callbacks->on_user_fault) {
        g_callbacks->on_user_fault(frame->vector, frame->srr0, dar);
        if (g_current_task) {
            *frame = *g_current_task;
            return;
        }
    }
    halt();
}

extern "C" [[noreturn]] void hal_main(uint32_t of_entry) {
    // Store kernel trap stack in SPRG2 and install PowerPC exception vectors.
    const uint32_t trap_sp = reinterpret_cast<uint32_t>(_trap_stack_top);
    asm volatile("mtsprg 2, %0" : : "r"(trap_sp));

    install_vector(0x300, hal_vec_dsi);
    install_vector(0x400, hal_vec_isi);
    install_vector(0x500, hal_vec_prog);
    install_vector(0x600, hal_vec_prog);
    install_vector(0x700, hal_vec_prog);
    install_vector(0x800, hal_vec_prog);
    install_vector(0x900, hal_vec_dec);
    install_vector(0xC00, hal_vec_sc);

    // Select 7400 doze mode (HID0.DOZE), keeping the decrementer running.
    uint32_t hid0;
    asm volatile("mfspr %0, 1008" : "=r"(hid0));
    hid0 = (hid0 & ~(3u << 21)) | (1u << 23);
    asm volatile("sync; mtspr 1008, %0; isync" : : "r"(hid0) : "memory");

    init_ppc_mmu();

    // 128 MiB RAM: reserve [0x00000000, 0x01800000) (24 MiB for vectors + kernel), usable = 104 MiB.
    g_mem_regions[0] = hal::MemRegion{
        .base = 0x01800000ULL,
        .size = 104ULL * 1024 * 1024,
        .kind = hal::kMemUsable,
        .reserved = 0,
    };

    const uint32_t mod_count = hal::fill_boot_modules(g_boot_modules);

    const hal::HalOps ops{
        .console_putc = console_putc,
        .console_write = console_write,
        .timer_now = timer_now,
        .timer_set_next = timer_set_next,
        .rtc_read_epoch = rtc_read_epoch,
        .register_callbacks = register_callbacks,
        .irq_enable = irq_enable,
        .aspace_create = aspace_create,
        .aspace_destroy = aspace_destroy,
        .aspace_map_page = aspace_map_page,
        .aspace_switch = aspace_switch,
        .phys_write = phys_write,
        .phys_zero = phys_zero,
        .copy_from_user = copy_from_user,
        .copy_to_user = copy_to_user,
        .task_init_context = task_init_context,
        .ctx_get_retval = ctx_get_retval,
        .ctx_set_retval = ctx_set_retval,
        .task_grant_io = task_grant_io,
        .task_set_current = task_set_current,
        .task_run_current = task_run_current,
        .pci_read32 = pci_read32,
        .pci_write32 = pci_write32,
        .cpu_id = current_cpu_id,
        .cpu_start = cpu_start,
        .ipi_send = ipi_send,
        .cpu_idle = cpu_idle,
        .halt = halt,
        .shutdown = shutdown,
        .reboot = reboot,
        .wait_for_interrupt = wait_for_interrupt,
    };

    hal::PhysAddr blk_mmio_phys = 0, net_mmio_phys = 0;
    hal::ieee1275::probe_uninorth_virtio(&blk_mmio_phys, &net_mmio_phys);

    const hal::BootInfo boot{
        .abi_version = hal::kAbiVersion,
        .word_bits = 32,
        .boot_cpu_id = 0,
        .page_size = 4096,
        .platform_blob = static_cast<hal::PhysAddr>(of_entry),
        .timer_freq_hz = kPpcTimebaseHz,
        .user_vbase = kUserVirtBase,
        .user_vsize = kUserVirtSize,
        .mem_regions = g_mem_regions,
        .mem_region_count = 1,
        .modules = g_boot_modules,
        .module_count = mod_count,
        .cpu_count = 1,
        .console_kind = 4, // kConsoleEsccMmio
        .console_io_port = 0,
        .console_irq = kConsoleIrq,
        .reserved_pad = 0,
        .console_phys = kEsccPage,
        .blk_mmio_phys = blk_mmio_phys,
        .net_mmio_phys = net_mmio_phys,
        .blk_io_port = 0,
        .net_io_port = 0,
        .blk_irq = 0,
        .net_irq = 0,
        .arch_name = "ppc",
        .platform_name = "mac99",
        .fb_vsize = kFbApertureSize,
    };

    kern_main(ops, boot);
}
