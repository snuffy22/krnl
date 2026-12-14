// PowerPC 64-bit Mac99 (970) HAL (OpenPIC, SLB/HTAB MMU, UniNorth PCI)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "hal/hal.h"
#include "abi/endian.h"
#include "../../common/boot_mods.h"
#include "../../common/ieee1275.h"

extern "C" {
extern char _trap_stack_top[];

void hal_vec_dsi();
void hal_vec_dslb();
void hal_vec_isi();
void hal_vec_islb();
void hal_vec_prog();
void hal_vec_dec();
void hal_vec_sc();
[[noreturn]] void hal_enter_user_mode_asm(uint64_t entry, uint64_t user_sp, uint64_t arg0);
}

namespace {

using hal::ieee1275::kEsccPage;
using hal::ieee1275::console_putc;
using hal::ieee1275::console_write;
using hal::ieee1275::pci_read32;
using hal::ieee1275::pci_write32;
using hal::ieee1275::shutdown;
using hal::ieee1275::reboot;

// QEMU mac99 PowerPC 970 timebase/decrementer frequency (~33 MHz on G5 / 25 MHz on mac99).
constexpr uint64_t kPpc64TimebaseHz = 25'000'000ULL;

constexpr uint64_t kUserVirtBase = 0x0000001000000000ULL; // ESID = 0x100
constexpr size_t   kUserVirtSize = 1024ULL * 1024 * 1024; // 1 GiB (4 x 256 MiB SLB segments)
constexpr size_t   kUserSlbSegs  = 4u;
constexpr size_t   kMaxAspaces   = 16;

// 256 KiB Book-S 64-bit Hashed Page Table (2048 PTEGs x 8 PTEs x 16 bytes = 262144 bytes).
alignas(262144) uint64_t g_htab[32768];
bool     g_aspace_used[kMaxAspaces];
// Book-S 64-bit Hashed Page Table (256 KiB = 2048 PTEGs x 8 PTEs x 16 bytes) is the sole page map.

hal::MemRegion  g_mem_regions[1];
hal::BootModule g_boot_modules[hal::kMaxBootModules];

uint64_t timer_now() {
    uint64_t tb = 0;
    asm volatile("mftb %0" : "=r"(tb));
    return tb;
}

void timer_set_next(uint64_t deadline_ticks) {
    const uint64_t now = timer_now();
    uint64_t delta = (deadline_ticks > now) ? (deadline_ticks - now) : 1u;
    if (delta > 0x7FFFFFFFULL) delta = 0x7FFFFFFFULL;
    const uint32_t dec = static_cast<uint32_t>(delta);
    asm volatile("mtdec %0" : : "r"(dec));
}

void install_vector(uintptr_t vec_addr, void (*handler)()) {
    const uint64_t addr = reinterpret_cast<uint64_t>(handler);
    auto* dst = reinterpret_cast<volatile uint32_t*>(vec_addr);
    dst[0] = 0x7C1043A6u;                             // mtsprg 0, r0
    dst[1] = 0x7C0902A6u;                             // mfctr  r0
    dst[2] = 0x7C1143A6u;                             // mtsprg 1, r0
    dst[3] = 0x3C000000u | ((addr >> 16) & 0xFFFFu);  // lis    r0, addr@h
    dst[4] = 0x60000000u | (addr & 0xFFFFu);          // ori    r0, r0, addr@l
    dst[5] = 0x7C0903A6u;                             // mtctr  r0
    dst[6] = 0x4E800420u;                             // bctr

    for (size_t i = 0; i < 32; i += 4) {
        asm volatile("dcbf 0, %0; sync; icbi 0, %0" : : "r"(vec_addr + i) : "memory");
    }
    asm volatile("isync" ::: "memory");
}

void init_ppc64_mmu() {
    for (size_t i = 0; i < 32768; ++i) g_htab[i] = 0;
    const uint64_t sdr1 = reinterpret_cast<uint64_t>(&g_htab[0]) & ~0x3FFFFULL; // HTABSIZE=0 (256 KiB)
    asm volatile("sync; mtsdr1 %0; isync; slbia; isync" : : "r"(sdr1) : "memory");
}

const hal::KernelCallbacks* g_callbacks = nullptr;

struct TrapFrame64 {
    uint64_t r[32];
    uint64_t lr;
    uint64_t ctr;
    uint64_t cr;
    uint64_t xer;
    uint64_t srr0;
    uint64_t srr1;
    uint64_t vector;
    uint64_t pad;
};
static_assert(sizeof(TrapFrame64) == 320, "TrapFrame64 must be 320 bytes");
static_assert(sizeof(TrapFrame64) <= sizeof(hal::TaskContext), "TaskContext too small for PPC64");

TrapFrame64*  g_current_task   = nullptr;
hal::AspaceId g_current_aspace = 0;

void register_callbacks(const hal::KernelCallbacks* cb) { g_callbacks = cb; }
bool irq_enable(hal::IrqId) { return true; }
uint64_t rtc_read_epoch() { return 0; }

hal::AspaceId aspace_create() {
    for (hal::AspaceId id = 1; id < kMaxAspaces; ++id) {
        if (!g_aspace_used[id]) {
            g_aspace_used[id] = true;
            return id;
        }
    }
    return hal::kInvalidAspace;
}

inline uint64_t make_vsid(hal::AspaceId id, uint64_t va) {
    const uint64_t seg = (va - kUserVirtBase) >> 28; // 0..3 (256 MiB segments)
    return 0x1000ULL + (static_cast<uint64_t>(id) << 2) + (seg & 3ULL);
}

void aspace_destroy(hal::AspaceId id) {
    if (id == 0 || id >= kMaxAspaces) return;
    const uint64_t vsid_base = 0x1000ULL + (static_cast<uint64_t>(id) << 2);
    for (size_t i = 0; i < 32768; i += 2) {
        if ((g_htab[i] & 1ULL) != 0) {
            const uint64_t vsid = g_htab[i] >> 12;
            if (vsid >= vsid_base && vsid < vsid_base + kUserSlbSegs) {
                g_htab[i] = 0;
                g_htab[i + 1] = 0;
            }
        }
    }
    g_aspace_used[id] = false;
    asm volatile("ptesync; slbia; isync" ::: "memory");
}

void load_user_slb(hal::AspaceId id) {
    asm volatile("isync; slbia; isync" ::: "memory");
    if (id == 0 || id >= kMaxAspaces) return;
    for (uint64_t seg = 0; seg < kUserSlbSegs; ++seg) {
        const uint64_t seg_va = kUserVirtBase + (seg << 28);
        const uint64_t vsid = make_vsid(id, seg_va);
        const uint64_t slb_rs = (vsid << 12) | (1ULL << 10);
        const uint64_t slb_rb = (seg_va & ~0xFFFFFFFULL) | (1ULL << 27) | seg;
        asm volatile("slbmte %0, %1" : : "r"(slb_rs), "r"(slb_rb) : "memory");
    }
    asm volatile("isync" ::: "memory");
}

bool aspace_query_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr* out_pa, uint32_t* out_flags) {
    if (aspace == 0 || aspace >= kMaxAspaces) return false;
    if ((va & 0xFFF) != 0 || va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const uint64_t vsid = make_vsid(aspace, va);
    const uint64_t vpn  = (vsid << 16) | ((va >> 12) & 0xFFFFULL);
    const uint64_t avpn = (vpn >> 11) << 7;
    const uint64_t hash = (vsid & 0x7FFFFFFFFFULL) ^ ((va >> 12) & 0xFFFFULL);
    const size_t base = static_cast<size_t>(hash & 0x7FFu) * 16u;
    for (size_t i = 0; i < 8; ++i) {
        if ((g_htab[base + i * 2] & 1ULL) != 0 && (g_htab[base + i * 2] & ~0x7FULL) == avpn) {
            const uint64_t pte1 = g_htab[base + i * 2 + 1];
            if (out_pa) *out_pa = static_cast<hal::PhysAddr>(pte1 & ~0xFFFULL);
            if (out_flags) {
                uint32_t f = hal::kMapRead | hal::kMapExec;
                if ((pte1 & 0x3ULL) == 0x2ULL) f |= hal::kMapWrite;
                *out_flags = f;
            }
            return true;
        }
    }
    return false;
}

bool aspace_map_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr pa, uint32_t flags) {
    if (aspace == 0 || aspace >= kMaxAspaces) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const uint64_t vsid = make_vsid(aspace, va);
    const uint64_t vpn  = (vsid << 16) | ((va >> 12) & 0xFFFFULL);
    const uint64_t avpn = (vpn >> 11) << 7; // bits 0..56 of PTE word 0
    const uint64_t hash = (vsid & 0x7FFFFFFFFFULL) ^ ((va >> 12) & 0xFFFFULL);
    const size_t pteg_idx = static_cast<size_t>(hash & 0x7FFu); // 2048 PTEGs in 256 KiB HTAB
    const size_t base = pteg_idx * 16u;

    if (flags == 0) {
        for (size_t i = 0; i < 8; ++i) {
            if ((g_htab[base + i * 2] & ~0x7FULL) == avpn && (g_htab[base + i * 2] & 1ULL) != 0) {
                g_htab[base + i * 2] = 0;
                g_htab[base + i * 2 + 1] = 0;
            }
        }
        asm volatile("ptesync; tlbie %0; eieio; tlbsync; ptesync" : : "r"(va) : "memory");
        return true;
    }

    const uint64_t wimg = ((flags & hal::kMapDevice) != 0) ? 0x28ULL : 0x10ULL; // I|G or M
    const uint64_t pp   = ((flags & hal::kMapWrite) != 0) ? 0x2ULL : 0x3ULL;   // RW or RO
    const uint64_t pte0 = avpn | 1ULL; // V=1, H=0, L=0 (4 KiB)
    const uint64_t pte1 = (pa & ~0xFFFULL) | (1ULL << 8) | (1ULL << 7) | wimg | pp; // R=1, C=1

    size_t slot = 8;
    for (size_t i = 0; i < 8; ++i) {
        if ((g_htab[base + i * 2] & 1ULL) != 0 && (g_htab[base + i * 2] & ~0x7FULL) == avpn) {
            slot = i;
            break;
        }
    }
    if (slot == 8) {
        for (size_t i = 0; i < 8; ++i) {
            if ((g_htab[base + i * 2] & 1ULL) == 0) { slot = i; break; }
        }
    }
    if (slot == 8) slot = (va >> 12) & 7u;

    g_htab[base + slot * 2 + 1] = pte1;
    asm volatile("eieio" ::: "memory");
    g_htab[base + slot * 2] = pte0;
    asm volatile("ptesync; tlbie %0; eieio; tlbsync; ptesync" : : "r"(va) : "memory");
    return true;
}

void aspace_switch(hal::AspaceId aspace) {
    g_current_aspace = aspace;
    load_user_slb(aspace);
}

void phys_write(hal::PhysAddr dst, const void* src, size_t len) {
    auto* d = reinterpret_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < len; ++i) d[i] = s[i];
    for (size_t i = 0; i < len; i += 32) {
        asm volatile("dcbst 0, %0; sync; icbi 0, %0" : : "r"(dst + i) : "memory");
    }
    asm volatile("isync" ::: "memory");
}

void phys_zero(hal::PhysAddr dst, size_t len) {
    auto* d = reinterpret_cast<uint8_t*>(dst);
    for (size_t i = 0; i < len; ++i) d[i] = 0;
}

bool copy_from_user(void* dst, hal::VirtAddr src_va, size_t len) {
    if (len == 0) return true;
    if (g_current_aspace == 0 || g_current_aspace >= kMaxAspaces) return false;
    if (src_va < kUserVirtBase || src_va >= kUserVirtBase + kUserVirtSize ||
        len > (kUserVirtBase + kUserVirtSize) - src_va) {
        return false;
    }
    auto* out = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < len) {
        const uint64_t va = src_va + done;
        const size_t off = static_cast<size_t>(va & 0xFFFULL);
        hal::PhysAddr pa = 0;
        if (!aspace_query_page(g_current_aspace, va & ~0xFFFULL, &pa, nullptr) || pa == 0) return false;
        size_t chunk = 4096u - off;
        if (chunk > len - done) chunk = len - done;
        const auto* src = reinterpret_cast<const uint8_t*>(pa + off);
        for (size_t i = 0; i < chunk; ++i) out[done + i] = src[i];
        done += chunk;
    }
    return true;
}

bool copy_to_user(hal::VirtAddr dst_va, const void* src, size_t len) {
    if (len == 0) return true;
    if (g_current_aspace == 0 || g_current_aspace >= kMaxAspaces) return false;
    if (dst_va < kUserVirtBase || dst_va >= kUserVirtBase + kUserVirtSize ||
        len > (kUserVirtBase + kUserVirtSize) - dst_va) {
        return false;
    }
    const auto* in = static_cast<const uint8_t*>(src);
    size_t done = 0;
    while (done < len) {
        const uint64_t va = dst_va + done;
        const size_t off = static_cast<size_t>(va & 0xFFFULL);
        hal::PhysAddr pa = 0;
        uint32_t flags = 0;
        if (!aspace_query_page(g_current_aspace, va & ~0xFFFULL, &pa, &flags) || pa == 0) return false;
        if ((flags & hal::kMapWrite) == 0) return false;
        size_t chunk = 4096u - off;
        if (chunk > len - done) chunk = len - done;
        auto* dst = reinterpret_cast<uint8_t*>(pa + off);
        for (size_t i = 0; i < chunk; ++i) dst[i] = in[done + i];
        done += chunk;
    }
    return true;
}

void task_init_context(hal::TaskContext* ctx, hal::VirtAddr entry, hal::VirtAddr user_sp, hal::Word arg0) {
    auto* f = reinterpret_cast<TrapFrame64*>(ctx);
    *f = TrapFrame64{};
    f->r[1]  = (user_sp - 32u) & ~15ULL; // ELFv2 caller save area (16(r1) LR slot inside stack page)
    f->r[3]  = arg0;
    f->r[12] = entry;                    // ELFv2 global entry point address for TOC (r2) setup
    f->srr0  = entry;
    f->srr1  = (1ULL << 63) | 0xF030ULL; // SF | EE | PR | FP | ME | IR | DR
}

hal::Word ctx_get_retval(const hal::TaskContext* ctx) {
    return reinterpret_cast<const TrapFrame64*>(ctx)->r[3];
}

void ctx_set_retval(hal::TaskContext* ctx, hal::Word value) {
    reinterpret_cast<TrapFrame64*>(ctx)->r[3] = value;
}

void task_grant_io(hal::TaskContext*) {}

void task_set_current(hal::TaskContext* ctx, hal::AspaceId aspace) {
    g_current_task = reinterpret_cast<TrapFrame64*>(ctx);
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

} // namespace

extern "C" void hal_trap_handler(TrapFrame64* frame) {
    const bool from_user = (frame->srr1 & (1ULL << 14)) != 0; // MSR.PR
    if (from_user && g_current_task) *g_current_task = *frame;
    TrapFrame64* caller = from_user ? g_current_task : nullptr;

    if (frame->vector == 0x900) { // Decrementer timer interrupt
        if (from_user && g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        if (from_user && g_current_task) *frame = *g_current_task;
        return;
    }

    if (frame->vector == 0xC00) { // System Call (sc)
        if (g_callbacks && g_callbacks->on_syscall) {
            intptr_t res = g_callbacks->on_syscall(frame->r[0], frame->r[3], frame->r[4], frame->r[5]);
            if (caller) caller->r[3] = static_cast<uint64_t>(res);
            else frame->r[3] = static_cast<uint64_t>(res);
        } else if (caller) {
            caller->r[3] = static_cast<uint64_t>(-1);
        }
        if (from_user && g_current_task) *frame = *g_current_task;
        return;
    }

    if (!from_user) halt();

    uint64_t dar = 0;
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

extern "C" [[noreturn]] void hal_main(uint64_t of_entry) {
    const uint64_t trap_sp = reinterpret_cast<uint64_t>(_trap_stack_top);
    asm volatile("mtsprg 2, %0" : : "r"(trap_sp));

    install_vector(0x300, hal_vec_dsi);
    install_vector(0x380, hal_vec_dslb);
    install_vector(0x400, hal_vec_isi);
    install_vector(0x480, hal_vec_islb);
    install_vector(0x500, hal_vec_prog);
    install_vector(0x600, hal_vec_prog);
    install_vector(0x700, hal_vec_prog);
    install_vector(0x800, hal_vec_prog);
    install_vector(0x900, hal_vec_dec);
    install_vector(0xC00, hal_vec_sc);

    init_ppc64_mmu();

    // 128 MiB RAM: reserve [0x00000000, 0x02000000) (32 MiB for vectors + kernel), usable = 96 MiB.
    g_mem_regions[0] = hal::MemRegion{
        .base = 0x02000000ULL,
        .size = 96ULL * 1024 * 1024,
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
        .aspace_query_page = aspace_query_page,
    };

    hal::PhysAddr blk_mmio_phys = 0, net_mmio_phys = 0;
    hal::ieee1275::probe_uninorth_virtio(&blk_mmio_phys, &net_mmio_phys);

    const hal::BootInfo boot{
        .abi_version = hal::kAbiVersion,
        .word_bits = 64,
        .boot_cpu_id = 0,
        .page_size = 4096,
        .platform_blob = static_cast<hal::PhysAddr>(of_entry),
        .timer_freq_hz = kPpc64TimebaseHz,
        .user_vbase = kUserVirtBase,
        .user_vsize = kUserVirtSize,
        .mem_regions = g_mem_regions,
        .mem_region_count = 1,
        .modules = g_boot_modules,
        .module_count = mod_count,
        .cpu_count = 1,
        .console_kind = 4, // kConsoleEsccMmio
        .console_io_port = 0,
        .console_irq = 1,
        .reserved_pad = 0,
        .console_phys = kEsccPage,
        .blk_mmio_phys = blk_mmio_phys,
        .net_mmio_phys = net_mmio_phys,
        .blk_io_port = 0,
        .net_io_port = 0,
        .blk_irq = 0,
        .net_irq = 0,
        .arch_name = "ppc64",
        .platform_name = "mac99",
    };

    kern_main(ops, boot);
}
