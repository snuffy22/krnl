// MIPS64 SGI O2 (IP32) HAL (CRIME/MACE, 16550 UART, TLB, PCI)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/ring.h"
#include "hal/hal.h"
#include "../../common/boot_mods.h"

extern "C" {
extern char _kernel_end[];

void hal_xtlb_refill();
void hal_vec_general();
void hal_wait_for_interrupt();

struct TrapFrame {
    uint64_t gpr[32];
    uint64_t lo;
    uint64_t hi;
    uint64_t epc;
    uint64_t status;
    uint64_t cause;
    uint64_t badvaddr;
};

static_assert(sizeof(TrapFrame) <= sizeof(hal::TaskContext), "TaskContext too small");

// Software page table indexed by [asid][page_idx] (used directly by trap.S).
// 12 aspaces (ASID 1..12) x 1024 4 KiB pages (4 MiB user window) = 104 KiB.
alignas(64) uint64_t g_aspace_pt[17][1024];

[[noreturn]] void hal_enter_user_mode_asm(const TrapFrame* frame);
}

namespace {

constexpr uint64_t kKseg0Base = 0xFFFFFFFF80000000ULL;
constexpr uint64_t kKseg1Base = 0xFFFFFFFFA0000000ULL;

// SGI O2 (IP32) MACE ISA 16550A UART (tty0) at phys 0x1F390000, 0x100 register stride.
constexpr hal::IrqId kConsoleIrq = 1;
constexpr hal::PhysAddr kMaceUartPhys = 0x1F390000ULL;
constexpr uintptr_t     kMaceUartBase = static_cast<uintptr_t>(kKseg1Base + kMaceUartPhys);

// SGI ARCS System Parameter Block (SPB) at 0xFFFFFFFF80001000.
constexpr uintptr_t kArcsSpbAddr = 0xFFFFFFFF80001000ULL;
constexpr uint32_t  kArcsSpbMagic = 0x53435241u; // "ARCS"

// CP0_Count frequency (50 MHz -> 500,000 ticks per 100 Hz quantum on R10000 / GXemul).
constexpr uint64_t kMipsTimerFreqHz = 50'000'000ULL;

// 64-bit XUSEG user window (matches user/user64.ld).
constexpr uintptr_t kUserVirtBase = 0x0000001000000000ULL;
constexpr size_t    kUserVirtSize = 4 * 1024 * 1024;
constexpr size_t    kMaxAspaces   = 16;

// CP0_Status for User mode: CU1 (FPU) | FR (32x64-bit FPR) | IM7 (timer) | KX | UX | KSU=User(2) | EXL | IE
constexpr uint64_t kUserStatus = (1ULL << 29) | (1ULL << 26) | (1ULL << 15) | (1ULL << 7) | (1ULL << 5) | (2ULL << 3) | (1ULL << 1) | (1ULL << 0);

bool g_rm5200;
uint32_t g_last_count = 0;
uint64_t g_count_hi = 0;
uint32_t g_compare_target = 0;

hal::MemRegion g_mem_regions[hal::kMaxMemRegions];
uint32_t g_mem_region_count = 0;
hal::BootModule g_boot_modules[hal::kMaxBootModules];

const hal::KernelCallbacks* g_callbacks = nullptr;
TrapFrame* g_current_task = nullptr;
hal::AspaceId g_current_aspace = hal::kInvalidAspace;

inline uint8_t mmio_r8(uintptr_t addr) {
    return *reinterpret_cast<volatile uint8_t*>(addr);
}

inline void mmio_w8(uintptr_t addr, uint8_t val) {
    *reinterpret_cast<volatile uint8_t*>(addr) = val;
}

void uart_init() {
    mmio_w8(kMaceUartBase + 0x100, 0x00); // IER = 0
    mmio_w8(kMaceUartBase + 0x300, 0x03); // LCR = 8N1, DLAB = 0
}

void uart_putc_raw(char c) {
    while ((mmio_r8(kMaceUartBase + 0x500) & (1u << 5)) == 0) {}
    mmio_w8(kMaceUartBase + 0x000, static_cast<uint8_t>(c));
}

void console_putc(char c) {
    if (c == '\n') uart_putc_raw('\r');
    uart_putc_raw(c);
}

void console_write(const char* str, size_t len) {
    for (size_t i = 0; i < len; ++i) console_putc(str[i]);
}

uint32_t cp0_read_count() {
    uint32_t v;
    asm volatile("mfc0 %0, $9" : "=r"(v));
    return v;
}

void cp0_write_compare(uint32_t v) {
    g_compare_target = v;
    asm volatile("mtc0 %0, $11; nop; nop" : : "r"(v));
}

uint64_t timer_now() {
    const uint32_t cur = cp0_read_count();
    if (cur < g_last_count) {
        g_count_hi += (1ULL << 32);
    }
    g_last_count = cur;
    return g_count_hi | cur;
}

void timer_set_next(uint64_t deadline_ticks) {
    const uint64_t now = timer_now();
    constexpr uint64_t kMinDelta = 500'000ULL;
    uint64_t delta = (deadline_ticks > now) ? (deadline_ticks - now) : kMinDelta;
    if (delta < kMinDelta) delta = kMinDelta;
    if (delta > 0x7FFFFFFFULL) delta = 0x7FFFFFFFULL;
    uint32_t base = static_cast<uint32_t>(now);
    // GXemul derives the periodic host timer from consecutive Compare writes.
    // Advance from the previous deadline to avoid accumulating interrupt
    // latency. Resync to Count if an entire period has already elapsed.
    if (g_rm5200 && g_compare_target != 0 &&
        static_cast<int32_t>(base - g_compare_target) < static_cast<int32_t>(delta)) {
        base = g_compare_target;
    }
    cp0_write_compare(base + static_cast<uint32_t>(delta));
}

void install_vector(uintptr_t vec_addr, void (*handler)()) {
    const uint32_t addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(handler));
    auto* dst = reinterpret_cast<volatile uint32_t*>(vec_addr);
    // lui $k0, addr@hi; ori $k0, $k0, addr@lo; jr $k0; nop
    dst[0] = 0x3C1A0000u | ((addr >> 16) & 0xFFFFu);
    dst[1] = 0x375A0000u | (addr & 0xFFFFu);
    dst[2] = 0x03400008u; // jr $k0
    dst[3] = 0x00000000u; // nop
    asm volatile("sync" ::: "memory");
}

uint32_t tlb_entries() { return g_rm5200 ? 48 : 64; }

void tlb_init() {
    uint32_t prid;
    asm volatile("mfc0 %0, $15" : "=r"(prid));
    g_rm5200 = ((prid >> 8) & 0xffu) == 0x28;
    // Invalidate every slot with a unique dummy VPN2 in KSEG0.
    asm volatile("mtc0 $zero, $5" ::: "memory"); // CP0_PageMask = 0 (4 KiB pages)
    asm volatile("mtc0 $zero, $6" ::: "memory"); // CP0_Wired = 0
    for (uint32_t i = 0; i < tlb_entries(); ++i) {
        const uint64_t dummy_hi = kKseg0Base + (static_cast<uint64_t>(i) << 13);
        asm volatile(
            "dmtc0 %0, $10\n"
            "dmtc0 $zero, $2\n"
            "dmtc0 $zero, $3\n"
            "mtc0  %1, $0\n"
            "nop; nop\n"
            "tlbwi\n"
            "nop; nop\n"
            :
            : "r"(dummy_hi), "r"(i)
            : "memory");
    }
}

bool g_aspace_used[kMaxAspaces];

hal::AspaceId aspace_create() {
    for (size_t i = 0; i < kMaxAspaces; ++i) {
        if (!g_aspace_used[i]) {
            g_aspace_used[i] = true;
            const hal::AspaceId id = static_cast<hal::AspaceId>(i + 1);
            for (size_t p = 0; p < 1024; ++p) g_aspace_pt[id][p] = 0;
            return id;
        }
    }
    return hal::kInvalidAspace;
}

hal::AspaceId g_loaded_aspace = hal::kInvalidAspace;

void aspace_destroy(hal::AspaceId aspace) {
    if (aspace == hal::kInvalidAspace || aspace > kMaxAspaces) return;
    for (size_t p = 0; p < 1024; ++p) g_aspace_pt[aspace][p] = 0;
    // Targeted per-ASID TLB invalidation (preserves TLB entries of all other active processes).
    uint64_t saved_hi = 0;
    asm volatile("dmfc0 %0, $10" : "=r"(saved_hi));
    for (uint32_t idx = 0; idx < tlb_entries(); ++idx) {
        uint64_t ehi = 0;
        asm volatile(
            "mtc0 %1, $0\n"
            "nop; nop\n"
            "tlbr\n"
            "nop; nop\n"
            "dmfc0 %0, $10\n"
            : "=r"(ehi)
            : "r"(idx)
            : "memory");
        if ((ehi & 0xFFULL) == static_cast<uint64_t>(aspace)) {
            const uint64_t dummy_hi = 0xFFFFFFFF80000000ULL + (static_cast<uint64_t>(idx) << 13);
            const uint64_t zero = 0;
            asm volatile(
                "dmtc0 %0, $10\n"
                "dmtc0 %1, $2\n"
                "dmtc0 %1, $3\n"
                "nop; nop\n"
                "tlbwi\n"
                "nop; nop\n"
                :
                : "r"(dummy_hi), "r"(zero)
                : "memory");
        }
    }
    asm volatile("dmtc0 %0, $10; nop; nop" : : "r"(saved_hi) : "memory");
    if (g_current_aspace == aspace) g_current_aspace = hal::kInvalidAspace;
    if (g_loaded_aspace == aspace) g_loaded_aspace = hal::kInvalidAspace;
    g_aspace_used[aspace - 1] = false;
}

bool aspace_map_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr pa, uint32_t flags) {
    if (aspace == hal::kInvalidAspace || aspace > kMaxAspaces) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const size_t idx = static_cast<size_t>((va - kUserVirtBase) >> 12);

    // MIPS64 EntryLo format: PFN[bits 35:6] | C[5:3] | D[2] | V[1] | G[0]
    // CCA = 2 (uncached) for device MMIO, CCA = 3 (cacheable noncoherent) for RAM.
    if (flags == 0) {
        g_aspace_pt[aspace][idx] = 0;
    } else {
        const uint64_t cca = (flags & hal::kMapDevice) ? 2ULL : 3ULL;
        const uint64_t dirty = ((flags & hal::kMapWrite) || (flags & hal::kMapDevice)) ? (1ULL << 2) : 0ULL;
        const uint64_t entry_lo = ((pa >> 12) << 6) | (cca << 3) | dirty | (1ULL << 1);
        g_aspace_pt[aspace][idx] = entry_lo;
    }

    // If this even/odd VPN2 pair is already cached in the hardware TLB, update it in place
    // so a previously invalid sibling half never triggers a spurious TLB Invalid fault.
    const uint64_t entry_hi = (static_cast<uint64_t>(va) & ~0x1FFFULL) | static_cast<uint64_t>(aspace);
    const size_t even_idx = idx & ~static_cast<size_t>(1);
    const uint64_t lo0 = g_aspace_pt[aspace][even_idx], lo1 = g_aspace_pt[aspace][even_idx + 1];

    uint64_t saved_hi = 0;
    int32_t probe_idx = -1;
    asm volatile(
        "dmfc0 %0, $10\n"
        "dmtc0 %2, $10\n"
        "nop; nop\n"
        "tlbp\n"
        "nop; nop\n"
        "mfc0  %1, $0\n"
        : "=&r"(saved_hi), "=&r"(probe_idx)
        : "r"(entry_hi)
        : "memory");
    if (probe_idx >= 0) {
        asm volatile(
            "dmtc0 %0, $2\n"
            "dmtc0 %1, $3\n"
            "nop; nop\n"
            "tlbwi\n"
            "nop; nop\n"
            :
            : "r"(lo0), "r"(lo1)
            : "memory");
    }
    asm volatile("dmtc0 %0, $10; nop; nop" : : "r"(saved_hi) : "memory");
    return true;
}

void aspace_switch(hal::AspaceId aspace) {
    if (aspace == hal::kInvalidAspace || aspace > kMaxAspaces) return;
    g_current_aspace = aspace;
    if (g_loaded_aspace == aspace) return;
    g_loaded_aspace = aspace;
    const uint64_t entry_hi = static_cast<uint64_t>(aspace);
    asm volatile("dmtc0 %0, $10; nop; nop" : : "r"(entry_hi) : "memory");
}

void phys_write(hal::PhysAddr pa, const void* src, size_t len) {
    auto* d = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(kKseg0Base + pa));
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < len; ++i) d[i] = s[i];
    asm volatile("sync" ::: "memory");
}

void phys_zero(hal::PhysAddr pa, size_t len) {
    auto* d = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(kKseg0Base + pa));
    for (size_t i = 0; i < len; ++i) d[i] = 0;
}

bool translate_user_byte(hal::VirtAddr va, bool write, hal::PhysAddr* pa_out) {
    if (g_current_aspace == hal::kInvalidAspace || g_current_aspace > kMaxAspaces) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const size_t idx = static_cast<size_t>((va - kUserVirtBase) >> 12);
    const uint64_t entry_lo = g_aspace_pt[g_current_aspace][idx];
    if ((entry_lo & 2ULL) == 0) return false; // V bit not set
    if (write && (entry_lo & 4ULL) == 0) return false; // D bit not set (RO/CoW page)
    const uint64_t page_pa = (entry_lo >> 6) << 12;
    *pa_out = page_pa | (static_cast<uint64_t>(va) & 0xFFFULL);
    return true;
}

bool copy_from_user(void* dst, hal::VirtAddr src_user, size_t len) {
    auto* d = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < len; ++i) {
        hal::PhysAddr pa = 0;
        if (!translate_user_byte(src_user + i, false, &pa)) return false;
        d[i] = *reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(kKseg0Base + pa));
    }
    return true;
}

bool copy_to_user(hal::VirtAddr dst_user, const void* src, size_t len) {
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < len; ++i) {
        hal::PhysAddr pa = 0;
        if (!translate_user_byte(dst_user + i, true, &pa)) return false;
        *reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(kKseg0Base + pa)) = s[i];
    }
    return true;
}

uint64_t rtc_read_epoch() {
    // SGI O2 IP32 epoch fallback + monotonic CP0 Count uptime seconds (50 MHz).
    return 1767225600ULL + (timer_now() / 50000000ULL);
}

void register_callbacks(const hal::KernelCallbacks* callbacks) { g_callbacks = callbacks; }
bool irq_enable(hal::IrqId) { return true; }

void task_init_context(hal::TaskContext* ctx, hal::VirtAddr entry, hal::VirtAddr user_sp, hal::Word arg0) {
    auto* f = reinterpret_cast<TrapFrame*>(ctx->storage);
    auto* bytes = reinterpret_cast<uint8_t*>(f);
    for (size_t i = 0; i < sizeof(TrapFrame); ++i) bytes[i] = 0;
    ctx->fpu_valid = 0;
    f->gpr[4]  = static_cast<uint64_t>(arg0);    // $a0
    f->gpr[25] = static_cast<uint64_t>(entry);   // $t9 (MIPS64 PIC entry)
    f->gpr[29] = static_cast<uint64_t>(user_sp); // $sp
    f->epc     = static_cast<uint64_t>(entry);
    f->status  = kUserStatus;
}

hal::Word ctx_get_retval(const hal::TaskContext* ctx) {
    return static_cast<hal::Word>(reinterpret_cast<const TrapFrame*>(ctx)->gpr[2]);
}

void ctx_set_retval(hal::TaskContext* ctx, hal::Word value) {
    reinterpret_cast<TrapFrame*>(ctx)->gpr[2] = value;
}

void task_grant_io(hal::TaskContext*) {}

hal::TaskContext* g_current_ctx = nullptr;
alignas(16) const uint8_t g_zero_fpu[544]{};

void fpu_save(uint8_t* p) {
    uint32_t st = 0, st_fp = 0, fcsr = 0;
    asm volatile(
        ".set push\n"
        ".set hardfloat\n"
        ".set fp=64\n"
        "mfc0 %[st], $12\n"
        "or %[st_fp], %[st], %[mask]\n"
        "mtc0 %[st_fp], $12\n"
        "nop; nop; nop; nop\n"
        "sdc1 $f0,   0(%[p])\n"  "sdc1 $f1,   8(%[p])\n"  "sdc1 $f2,  16(%[p])\n"  "sdc1 $f3,  24(%[p])\n"
        "sdc1 $f4,  32(%[p])\n"  "sdc1 $f5,  40(%[p])\n"  "sdc1 $f6,  48(%[p])\n"  "sdc1 $f7,  56(%[p])\n"
        "sdc1 $f8,  64(%[p])\n"  "sdc1 $f9,  72(%[p])\n"  "sdc1 $f10, 80(%[p])\n"  "sdc1 $f11, 88(%[p])\n"
        "sdc1 $f12, 96(%[p])\n"  "sdc1 $f13,104(%[p])\n"  "sdc1 $f14,112(%[p])\n"  "sdc1 $f15,120(%[p])\n"
        "sdc1 $f16,128(%[p])\n"  "sdc1 $f17,136(%[p])\n"  "sdc1 $f18,144(%[p])\n"  "sdc1 $f19,152(%[p])\n"
        "sdc1 $f20,160(%[p])\n"  "sdc1 $f21,168(%[p])\n"  "sdc1 $f22,176(%[p])\n"  "sdc1 $f23,184(%[p])\n"
        "sdc1 $f24,192(%[p])\n"  "sdc1 $f25,200(%[p])\n"  "sdc1 $f26,208(%[p])\n"  "sdc1 $f27,216(%[p])\n"
        "sdc1 $f28,224(%[p])\n"  "sdc1 $f29,232(%[p])\n"  "sdc1 $f30,240(%[p])\n"  "sdc1 $f31,248(%[p])\n"
        "cfc1 %[fcsr], $31\n"
        "sw %[fcsr], 256(%[p])\n"
        "mtc0 %[st], $12\n"
        "nop; nop; nop; nop\n"
        ".set pop\n"
        : [st] "=&r"(st), [st_fp] "=&r"(st_fp), [fcsr] "=&r"(fcsr)
        : [p] "r"(p), [mask] "r"((1u << 29) | (1u << 26))
        : "memory");
}

void fpu_restore(const uint8_t* p) {
    uint32_t st = 0, st_fp = 0, fcsr = 0;
    asm volatile(
        ".set push\n"
        ".set hardfloat\n"
        ".set fp=64\n"
        "mfc0 %[st], $12\n"
        "or %[st_fp], %[st], %[mask]\n"
        "mtc0 %[st_fp], $12\n"
        "nop; nop; nop; nop\n"
        "ldc1 $f0,   0(%[p])\n"  "ldc1 $f1,   8(%[p])\n"  "ldc1 $f2,  16(%[p])\n"  "ldc1 $f3,  24(%[p])\n"
        "ldc1 $f4,  32(%[p])\n"  "ldc1 $f5,  40(%[p])\n"  "ldc1 $f6,  48(%[p])\n"  "ldc1 $f7,  56(%[p])\n"
        "ldc1 $f8,  64(%[p])\n"  "ldc1 $f9,  72(%[p])\n"  "ldc1 $f10, 80(%[p])\n"  "ldc1 $f11, 88(%[p])\n"
        "ldc1 $f12, 96(%[p])\n"  "ldc1 $f13,104(%[p])\n"  "ldc1 $f14,112(%[p])\n"  "ldc1 $f15,120(%[p])\n"
        "ldc1 $f16,128(%[p])\n"  "ldc1 $f17,136(%[p])\n"  "ldc1 $f18,144(%[p])\n"  "ldc1 $f19,152(%[p])\n"
        "ldc1 $f20,160(%[p])\n"  "ldc1 $f21,168(%[p])\n"  "ldc1 $f22,176(%[p])\n"  "ldc1 $f23,184(%[p])\n"
        "ldc1 $f24,192(%[p])\n"  "ldc1 $f25,200(%[p])\n"  "ldc1 $f26,208(%[p])\n"  "ldc1 $f27,216(%[p])\n"
        "ldc1 $f28,224(%[p])\n"  "ldc1 $f29,232(%[p])\n"  "ldc1 $f30,240(%[p])\n"  "ldc1 $f31,248(%[p])\n"
        "lw %[fcsr], 256(%[p])\n"
        "ctc1 %[fcsr], $31\n"
        "mtc0 %[st], $12\n"
        "nop; nop; nop; nop\n"
        ".set pop\n"
        : [st] "=&r"(st), [st_fp] "=&r"(st_fp), [fcsr] "=&r"(fcsr)
        : [p] "r"(p), [mask] "r"((1u << 29) | (1u << 26))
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
    hal_enter_user_mode_asm(g_current_task);
}

hal::CpuId current_cpu_id() { return 0; }
uint32_t pci_read32(uint8_t, uint8_t, uint8_t, uint8_t) { return 0xFFFFFFFFu; }
void pci_write32(uint8_t, uint8_t, uint8_t, uint8_t, uint32_t) {}

bool cpu_start(hal::CpuId, void (*)(hal::CpuId)) { return false; }
void ipi_send(hal::CpuId) {}
[[noreturn]] void halt() { for (;;) {} }
[[noreturn]] void cpu_idle() { halt(); }

void timer_tick() {
    // on_timer_tick rearms Compare once, acknowledging IP7 with IRQs masked.
    // MACE RX is polled. Notify the driver without reading its data register.
    if (g_callbacks && g_callbacks->on_irq && (mmio_r8(kMaceUartBase + 0x500) & 1u)) {
        g_callbacks->on_irq(kConsoleIrq);
    }
    if (g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
}

void wait_for_interrupt() {
    if (g_rm5200) {
        hal_wait_for_interrupt();
    } else {
        // The original R10000 has no WAIT instruction.
        while (static_cast<int32_t>(cp0_read_count() - g_compare_target) < 0) {}
    }
    timer_tick();
}

// Clean SGI ARCS PowerDown via SPB FirmwareVector[4] (offset 0x10).
[[noreturn]] void shutdown() {
    const auto* spb = reinterpret_cast<const volatile uint32_t*>(kArcsSpbAddr);
    if (spb[0] == kArcsSpbMagic) {
        const uint32_t fw_vec_32 = spb[8]; // offset 0x20: FirmwareVector
        const uintptr_t fw_vec = static_cast<uintptr_t>(static_cast<int32_t>(fw_vec_32));
        const uint32_t powerdown_32 = reinterpret_cast<const volatile uint32_t*>(fw_vec)[4]; // offset 0x10
        const uintptr_t powerdown_addr = static_cast<uintptr_t>(static_cast<int32_t>(powerdown_32));
        auto powerdown_fn = reinterpret_cast<void (*)()>(powerdown_addr);
        powerdown_fn();
    }
    halt();
}

// Discover usable physical RAM via SGI ARCS GetMemoryDescriptor (FirmwareVector offset 0x48).
struct ArcsMemDesc {
    uint32_t type;
    uint32_t base_page;
    uint32_t page_count;
};

void discover_arcs_memory() {
    const uint64_t kern_end_pa =
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(_kernel_end)) - kKseg0Base + 0xFFFULL) & ~0xFFFULL;

    const auto* spb = reinterpret_cast<const volatile uint32_t*>(kArcsSpbAddr);
    if (spb[0] == kArcsSpbMagic) {
        const uint32_t fw_vec_32 = spb[8];
        const uintptr_t fw_vec = static_cast<uintptr_t>(static_cast<int32_t>(fw_vec_32));
        const uint32_t get_mem_32 = reinterpret_cast<const volatile uint32_t*>(fw_vec)[0x48 / 4];
        const uintptr_t get_mem_addr = static_cast<uintptr_t>(static_cast<int32_t>(get_mem_32));
        using GetMemFn = const ArcsMemDesc* (*)(const ArcsMemDesc*);
        auto get_mem_desc = reinterpret_cast<GetMemFn>(get_mem_addr);

        const ArcsMemDesc* desc = nullptr;
        while ((desc = get_mem_desc(desc)) != nullptr && g_mem_region_count < hal::kMaxMemRegions) {
            if (desc->type == 2 && desc->page_count > 0) { // FreeMemory
                uint64_t base = static_cast<uint64_t>(desc->base_page) * 4096ULL;
                uint64_t end  = base + static_cast<uint64_t>(desc->page_count) * 4096ULL;
                if (end <= kern_end_pa) continue;
                if (base < kern_end_pa) base = kern_end_pa;
                if (end > base) {
                    g_mem_regions[g_mem_region_count++] = hal::MemRegion{
                        .base = base,
                        .size = end - base,
                        .kind = hal::kMemUsable,
                        .reserved = 0,
                    };
                }
            }
        }
    }

    if (g_mem_region_count == 0) {
        // Fallback: 52 MiB usable RAM [12 MiB .. 64 MiB).
        g_mem_regions[g_mem_region_count++] = hal::MemRegion{
            .base = 0x00C00000ULL,
            .size = 52ULL * 1024 * 1024,
            .kind = hal::kMemUsable,
            .reserved = 0,
        };
    }
}

} // namespace

extern "C" void hal_trap_handler(TrapFrame* frame) {
    const bool from_user = ((frame->status >> 3) & 3u) == 2u; // CP0_Status.KSU == User
    if (from_user && g_current_task) *g_current_task = *frame;
    TrapFrame* caller = from_user ? g_current_task : nullptr;

    const uint32_t exc_code = static_cast<uint32_t>((frame->cause >> 2) & 0x1Fu);

    if (exc_code == 0) { // Hardware Interrupt
        if ((frame->cause & (1ULL << 15)) != 0) { // IP7: CP0_Count == CP0_Compare
            timer_tick();
            if (from_user && g_current_task) *frame = *g_current_task;
            return;
        }
        return;
    }

    if (exc_code == 8) { // Syscall
        frame->epc += 4;
        if (caller) caller->epc = frame->epc;
        if (g_callbacks && g_callbacks->on_syscall) {
            const intptr_t res = g_callbacks->on_syscall(
                static_cast<hal::Word>(frame->gpr[2]),  // $v0
                static_cast<hal::Word>(frame->gpr[4]),  // $a0
                static_cast<hal::Word>(frame->gpr[5]),  // $a1
                static_cast<hal::Word>(frame->gpr[6])); // $a2
            if (caller) caller->gpr[2] = static_cast<uint64_t>(res);
            else frame->gpr[2] = static_cast<uint64_t>(res);
        } else if (caller) {
            caller->gpr[2] = static_cast<uint64_t>(-1);
        }
        if (from_user && g_current_task) *frame = *g_current_task;
        // If CP0_Count passed CP0_Compare while interrupts were masked in kernel mode,
        // deliver the overdue timer tick immediately so heavy syscall loops never starve ticks.
        if (static_cast<int32_t>(cp0_read_count() - g_compare_target) >= 0) {
            timer_tick();
            if (from_user && g_current_task) *frame = *g_current_task;
        }
        return;
    }

    if (!from_user) halt();

    if (g_callbacks && g_callbacks->on_user_fault) {
        g_callbacks->on_user_fault(
            static_cast<hal::Word>(exc_code),
            static_cast<hal::VirtAddr>(frame->epc),
            static_cast<hal::VirtAddr>(frame->badvaddr));
        if (g_current_task) {
            *frame = *g_current_task;
            return;
        }
    }
    halt();
}

extern "C" [[noreturn]] void hal_main() {
    uart_init();
    tlb_init();

    // Install MIPS64 exception vectors in KSEG0 (BEV=0):
    // 0x80000000 = TLB Refill, 0x80000080 = XTLB Refill (64-bit XUSEG), 0x80000180 = General.
    install_vector(kKseg0Base + 0x0000, hal_xtlb_refill);
    install_vector(kKseg0Base + 0x0080, hal_xtlb_refill);
    install_vector(kKseg0Base + 0x0180, hal_vec_general);

    discover_arcs_memory();

    const uint32_t mod_count = hal::fill_boot_modules(g_boot_modules);

    const hal::HalOps ops{
        .console_putc       = console_putc,
        .console_write      = console_write,
        .timer_now          = timer_now,
        .timer_set_next     = timer_set_next,
        .rtc_read_epoch     = rtc_read_epoch,
        .register_callbacks = register_callbacks,
        .irq_enable         = irq_enable,
        .aspace_create      = aspace_create,
        .aspace_destroy     = aspace_destroy,
        .aspace_map_page    = aspace_map_page,
        .aspace_switch      = aspace_switch,
        .phys_write         = phys_write,
        .phys_zero          = phys_zero,
        .copy_from_user     = copy_from_user,
        .copy_to_user       = copy_to_user,
        .task_init_context  = task_init_context,
        .ctx_get_retval     = ctx_get_retval,
        .ctx_set_retval     = ctx_set_retval,
        .task_grant_io      = task_grant_io,
        .task_set_current   = task_set_current,
        .task_run_current   = task_run_current,
        .pci_read32         = pci_read32,
        .pci_write32        = pci_write32,
        .cpu_id             = current_cpu_id,
        .cpu_start          = cpu_start,
        .ipi_send           = ipi_send,
        .cpu_idle           = cpu_idle,
        .halt               = halt,
        .shutdown           = shutdown,
        .wait_for_interrupt = wait_for_interrupt,
    };

    const hal::BootInfo boot{
        .abi_version      = hal::kAbiVersion,
        .word_bits        = 64,
        .boot_cpu_id      = 0,
        .page_size        = 4096,
        .platform_blob    = kArcsSpbAddr,
        .timer_freq_hz    = kMipsTimerFreqHz,
        .user_vbase       = kUserVirtBase,
        .user_vsize       = kUserVirtSize,
        .mem_regions      = g_mem_regions,
        .mem_region_count = g_mem_region_count,
        .modules          = g_boot_modules,
        .module_count     = mod_count,
        .cpu_count        = 1,
        .console_kind     = abi::kConsole16550Stride256,
        .console_io_port  = 0,
        .console_irq      = kConsoleIrq,
        .reserved_pad     = 0,
        .console_phys     = kMaceUartPhys,
        .blk_mmio_phys    = 0,
        .net_mmio_phys    = 0,
        .blk_io_port      = 0,
        .net_io_port      = 0,
        .blk_irq          = 0,
        .net_irq          = 0,
        .arch_name        = "mips64",
        .platform_name    = "sgi-ip32-arcs",
        .phys_map_base    = kKseg0Base,
    };

    kern_main(ops, boot);
}
