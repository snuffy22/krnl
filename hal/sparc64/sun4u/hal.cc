// SPARC64 Sun4u HAL (Open Firmware, Sabre/Simba PCI, UltraSPARC MMU)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "hal/hal.h"
#include "abi/endian.h"
#include "../../common/boot_mods.h"

extern "C" {
extern char _trap_stack_top[];
[[noreturn]] void hal_enter_user_mode_asm(uint64_t entry, uint64_t user_sp, uint64_t arg0);

// Per-aspace 8 KiB UltraSPARC TTE table (16 aspaces x 512 pages x 8 bytes = 64 KiB).
// Accessed directly by hal_immu_miss / hal_dmmu_miss in trap.S via ASI 0x14!
alignas(4096) uint64_t g_pt_tte[16][512];
}

namespace {

// QEMU sun4u Sabre PBM PCI I/O window (NS16550A COM1 UART at +0x3F8) and PCI config window.
constexpr uint64_t kSabrePciCfg = 0x1FE01000000ULL;
constexpr uint64_t kSabrePciIo  = 0x1FE02000000ULL;
constexpr uint64_t kUartBase    = kSabrePciIo + 0x3F8ULL;

// QEMU sun4u UltraSPARC %tick frequency (~100 MHz).
constexpr uint64_t kSparcTickHz = 100'000'000ULL;

constexpr uint64_t kUserVirtBase = 0x0000000010000000ULL;
constexpr size_t   kUserVirtSize = 4u * 1024u * 1024u; // 4 MiB (512 x 8 KiB pages)
constexpr size_t   kPageSize     = 8192u;
constexpr size_t   kUserMaxPages = kUserVirtSize / kPageSize;
constexpr size_t   kMaxAspaces   = 16;

bool            g_aspace_used[kMaxAspaces];
hal::MemRegion  g_mem_regions[1];
hal::BootModule g_boot_modules[hal::kMaxBootModules];

inline uint8_t phys_io_r8(uint64_t addr) {
    uint8_t v = 0;
    asm volatile("lduba [%1] 0x15, %0" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

inline void phys_io_w8(uint64_t addr, uint8_t v) {
    asm volatile("stba %0, [%1] 0x15" : : "r"(v), "r"(addr) : "memory");
}

inline uint32_t phys_io_r32_le(uint64_t addr) {
    uint32_t v = 0;
    asm volatile("lduwa [%1] 0x1D, %0" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

inline void phys_io_w32_le(uint64_t addr, uint32_t v) {
    asm volatile("stwa %0, [%1] 0x1D" : : "r"(v), "r"(addr) : "memory");
}

void uart_putc_raw(char c) {
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if ((phys_io_r8(kUartBase + 5u) & 0x20u) != 0u) break;
    }
    phys_io_w8(kUartBase + 0u, static_cast<uint8_t>(c));
}

void console_putc(char c) {
    if (c == '\n') uart_putc_raw('\r');
    uart_putc_raw(c);
}

void console_write(const char* str, size_t len) {
    for (size_t i = 0; i < len; ++i) console_putc(str[i]);
}

uint64_t timer_now() {
    uint64_t t = 0;
    asm volatile("rd %%tick, %0" : "=r"(t));
    return t & 0x7FFFFFFFFFFFFFFFULL;
}

void timer_set_next(uint64_t deadline_ticks) {
    const uint64_t target = deadline_ticks & 0x7FFFFFFFFFFFFFFFULL; // bit 63 = 0 enables PIL 14
    asm volatile("wr %0, 0, %%tick_cmpr" : : "r"(target));
}

struct TrapFrame64 {
    uint64_t g[8];   // 0..63:    g[0]=0, g[1..7] = %g1..%g7
    uint64_t o[8];   // 64..127:  o[0..7] = %o0..%o7 (o[6] = %sp)
    uint64_t l[8];   // 128..191: l[0..7] = %l0..%l7
    uint64_t i[8];   // 192..255: i[0..7] = %i0..%i7 (i[6] = %fp)
    uint64_t tpc;    // 256
    uint64_t tnpc;   // 264
    uint64_t tstate; // 272
    uint64_t y;      // 280
    uint64_t tt;     // 288
    uint64_t sfar;   // 296
    uint64_t pad[2]; // 304..319
};
static_assert(sizeof(TrapFrame64) == 320, "TrapFrame64 must be 320 bytes");
static_assert(sizeof(TrapFrame64) <= sizeof(hal::TaskContext::storage), "TaskContext::storage too small for SPARC64");

const hal::KernelCallbacks* g_callbacks = nullptr;
TrapFrame64*  g_current_task   = nullptr;
hal::AspaceId g_current_aspace = 0;

void register_callbacks(const hal::KernelCallbacks* cb) { g_callbacks = cb; }
bool irq_enable(hal::IrqId) { return true; }
uint64_t rtc_read_epoch() { return 0; }

void set_primary_ctx(uint64_t ctx) {
    asm volatile("stxa %0, [%1] 0x58; membar #Sync" : : "r"(ctx), "r"(0x08ULL) : "memory");
}

void demap_ctx(uint64_t ctx) {
    const uint64_t saved = g_current_aspace;
    set_primary_ctx(ctx);
    // Demap Primary Context (type = 0x40 in bits 6..4, primary = 0x00 in bits 5..4) -> 0x40
    asm volatile(
        "stxa %%g0, [%0] 0x57\n"
        "stxa %%g0, [%0] 0x5F\n"
        "membar #Sync\n"
        : : "r"(0x40ULL) : "memory");
    set_primary_ctx(saved);
}

hal::AspaceId aspace_create() {
    for (hal::AspaceId id = 1; id < kMaxAspaces; ++id) {
        if (!g_aspace_used[id]) {
            g_aspace_used[id] = true;
            for (size_t i = 0; i < kUserMaxPages; ++i) g_pt_tte[id][i] = 0;
            demap_ctx(id);
            return id;
        }
    }
    return hal::kInvalidAspace;
}

void aspace_destroy(hal::AspaceId id) {
    if (id == 0 || id >= kMaxAspaces) return;
    for (size_t i = 0; i < kUserMaxPages; ++i) g_pt_tte[id][i] = 0;
    demap_ctx(id);
    g_aspace_used[id] = false;
}

bool aspace_map_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr pa, uint32_t flags) {
    if (aspace == 0 || aspace >= kMaxAspaces) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const size_t pg = static_cast<size_t>((va - kUserVirtBase) >> 13);
    if (pg >= kUserMaxPages) return false;

    if (flags == 0) {
        g_pt_tte[aspace][pg] = 0;
    } else {
        // UltraSPARC 8 KiB TTE: V(63) | PA[40:13] | CV(5) | CP(4) | E(3 for device) | W(1)
        uint64_t tte = (1ULL << 63) | (pa & ~0x1FFFULL);
        if ((flags & hal::kMapDevice) != 0) tte |= (1ULL << 3); // Side-effect, non-cacheable
        else                                tte |= (1ULL << 5) | (1ULL << 4); // CV | CP
        if ((flags & hal::kMapWrite) != 0)  tte |= (1ULL << 1); // W
        g_pt_tte[aspace][pg] = tte;
    }

    // Demap this page in Primary Context (if active or switch briefly)
    const uint64_t saved = g_current_aspace;
    set_primary_ctx(aspace);
    const uint64_t demap_va = (va & ~0x1FFFULL); // primary context page demap
    asm volatile(
        "stxa %%g0, [%0] 0x57\n"
        "stxa %%g0, [%0] 0x5F\n"
        "membar #Sync\n"
        : : "r"(demap_va) : "memory");
    set_primary_ctx(saved);
    return true;
}

void aspace_switch(hal::AspaceId aspace) {
    g_current_aspace = aspace;
    set_primary_ctx(aspace);
}

void phys_write(hal::PhysAddr dst, const void* src, size_t len) {
    auto* d = reinterpret_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < len; ++i) d[i] = s[i];
    for (size_t i = 0; i < len; i += 8) {
        asm volatile("flush %0" : : "r"(dst + i) : "memory");
    }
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
        const size_t pg = static_cast<size_t>((va - kUserVirtBase) >> 13);
        const size_t off = static_cast<size_t>(va & 0x1FFFULL);
        const uint64_t tte = g_pt_tte[g_current_aspace][pg];
        if ((tte & (1ULL << 63)) == 0) return false;
        const uint64_t pa = tte & 0x000001FFFFFFE000ULL;
        size_t chunk = kPageSize - off;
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
        const size_t pg = static_cast<size_t>((va - kUserVirtBase) >> 13);
        const size_t off = static_cast<size_t>(va & 0x1FFFULL);
        const uint64_t tte = g_pt_tte[g_current_aspace][pg];
        if ((tte & ((1ULL << 63) | (1ULL << 1))) != ((1ULL << 63) | (1ULL << 1))) return false; // V | W
        const uint64_t pa = tte & 0x000001FFFFFFE000ULL;
        size_t chunk = kPageSize - off;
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
    // SPARCv9 ABI: %sp = actual_sp - 2047, with 192-byte frame space below user_sp.
    const uint64_t aligned_sp = (user_sp - 192u) & ~15ULL;
    f->o[6]   = aligned_sp - 2047u;
    f->o[0]   = arg0;
    f->tpc    = entry;
    f->tnpc   = entry + 4u;
    f->tstate = 0x1200ULL; // PSTATE = PEF | IE (user mode, PRIV=0)
}

hal::Word ctx_get_retval(const hal::TaskContext* ctx) {
    return reinterpret_cast<const TrapFrame64*>(ctx)->o[0];
}

void task_grant_io(hal::TaskContext*) {}

void task_set_current(hal::TaskContext* ctx, hal::AspaceId aspace) {
    g_current_task = reinterpret_cast<TrapFrame64*>(ctx);
    aspace_switch(aspace);
}

[[noreturn]] void task_run_current() {
    aspace_switch(g_current_aspace);
    hal_enter_user_mode_asm(g_current_task->tpc, g_current_task->o[6], g_current_task->o[0]);
}

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    if (bus != 0 || slot >= 32 || func >= 8) return 0xFFFFFFFFu;
    const uint64_t addr = kSabrePciCfg + (static_cast<uint64_t>(slot) << 11) +
                          (static_cast<uint64_t>(func) << 8) + (offset & 0xFCu);
    return phys_io_r32_le(addr);
}

void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
    if (bus != 0 || slot >= 32 || func >= 8) return;
    const uint64_t addr = kSabrePciCfg + (static_cast<uint64_t>(slot) << 11) +
                          (static_cast<uint64_t>(func) << 8) + (offset & 0xFCu);
    phys_io_w32_le(addr, val);
}

hal::CpuId current_cpu_id() { return 0; }
bool cpu_start(hal::CpuId, void (*)(hal::CpuId)) { return false; }
void ipi_send(hal::CpuId) {}
[[noreturn]] void halt() { for (;;) {} }
[[noreturn]] void cpu_idle() { halt(); }

[[noreturn]] void shutdown() {
    // QEMU sun4u EBus power-management register (auxio/power at Sabre PCI I/O + 0x7240)
    phys_io_w8(0x1FE02007240ULL, 0x01u);
    // Fallback: QEMU sun4u SuperIO / EBus power-off at 0x1FE00007240
    phys_io_w8(0x1FE00007240ULL, 0x01u);
    halt();
}

} // namespace

extern "C" void hal_trap_handler(TrapFrame64* frame) {
    const bool from_user = (frame->tstate & (0x04ULL << 8)) == 0; // PSTATE.PRIV == 0
    if (from_user && g_current_task) *g_current_task = *frame;
    TrapFrame64* caller = from_user ? g_current_task : nullptr;

    if (frame->tt == 0x4E) { // PIL 14: %tick_cmpr timer interrupt
        // Clear pending %tick_cmpr softint (bit 0 of CLEAR_SOFTINT = %asr21) and disarm %tick_cmpr
        asm volatile("wr %0, 0, %%tick_cmpr\n wr %%g0, 1, %%asr21" : : "r"(1ULL << 63));
        if (from_user && g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        if (from_user && g_current_task) *frame = *g_current_task;
        return;
    }

    if (frame->tt == 0x16D) { // ta 0x6d syscall
        // Advance tpc/tnpc past the `ta 0x6d` instruction!
        const uint64_t next_pc = frame->tnpc;
        if (caller) {
            caller->tpc = next_pc;
            caller->tnpc = next_pc + 4u;
        } else {
            frame->tpc = next_pc;
            frame->tnpc = next_pc + 4u;
        }
        if (g_callbacks && g_callbacks->on_syscall) {
            intptr_t res = g_callbacks->on_syscall(frame->g[1], frame->o[0], frame->o[1], frame->o[2]);
            if (caller) caller->o[0] = static_cast<uint64_t>(res);
            else frame->o[0] = static_cast<uint64_t>(res);
        } else if (caller) {
            caller->o[0] = static_cast<uint64_t>(-1);
        }
        if (from_user && g_current_task) *frame = *g_current_task;
        return;
    }

    if (!from_user) {
        if ((frame->tt == 0x6C || frame->tt == 0x68) && g_callbacks && g_callbacks->on_user_fault &&
            (frame->sfar & ~0x1FFFULL) >= kUserVirtBase &&
            (frame->sfar & ~0x1FFFULL) < kUserVirtBase + kUserVirtSize) {
            // CoW or demand-stack-growth fault triggered while spilling a user window onto the user stack.
            g_callbacks->on_user_fault(frame->tt, frame->tpc, frame->sfar & ~0x1FFFULL);
            return;
        }
        console_write("[sparc64] KERNEL TRAP tt=0x", 27);
        const char* hex = "0123456789abcdef";
        for (int s = 12; s >= 0; s -= 4) console_putc(hex[(frame->tt >> s) & 0xF]);
        console_write(" pc=0x", 6);
        for (int s = 60; s >= 0; s -= 4) console_putc(hex[(frame->tpc >> s) & 0xF]);
        console_write(" sfar=0x", 8);
        for (int s = 60; s >= 0; s -= 4) console_putc(hex[(frame->sfar >> s) & 0xF]);
        console_putc('\n');
        halt();
    }

    if (g_callbacks && g_callbacks->on_user_fault) {
        g_callbacks->on_user_fault(frame->tt, frame->tpc, frame->sfar & ~0x1FFFULL);
        if (g_current_task) {
            *frame = *g_current_task;
            return;
        }
    }
    halt();
}

extern "C" [[noreturn]] void hal_main(uint64_t of_entry) {
    set_primary_ctx(0);

    // 128 MiB RAM: reserve [0x00000000, 0x02000000) (32 MiB for OpenBIOS + kernel), usable = 96 MiB.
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
        .ctx_set_retval = [](hal::TaskContext* ctx, hal::Word value) {
            reinterpret_cast<TrapFrame64*>(ctx)->o[0] = value;
        },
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
        .reboot = shutdown,
    };

    const hal::BootInfo boot{
        .abi_version = hal::kAbiVersion,
        .word_bits = 64,
        .boot_cpu_id = 0,
        .page_size = kPageSize,
        .platform_blob = static_cast<hal::PhysAddr>(of_entry),
        .timer_freq_hz = kSparcTickHz,
        .user_vbase = kUserVirtBase,
        .user_vsize = kUserVirtSize,
        .mem_regions = g_mem_regions,
        .mem_region_count = 1,
        .modules = g_boot_modules,
        .module_count = mod_count,
        .cpu_count = 1,
        .console_kind = 1, // kConsole16550Mmio (Sabre PCI I/O COM1 UART)
        .console_io_port = 0,
        .console_irq = 0,
        .reserved_pad = 0,
        .console_phys = kUartBase,
        .blk_mmio_phys = 0,
        .net_mmio_phys = 0,
        .blk_io_port = 0,
        .net_io_port = 0,
        .blk_irq = 0,
        .net_irq = 0,
        .arch_name = "sparc64",
        .platform_name = "sun4u",
    };

    kern_main(ops, boot);
}
