// AArch64 QEMU virt HAL (GIC, PL011, PL031 RTC, MMU, PCIe ECAM, SMP)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "hal/hal.h"
#include "abi/endian.h"
#include "../../common/boot_mods.h"

extern "C" {

void hal_vectors();
void hal_secondary_start();
[[noreturn]] void hal_enter_user_mode_asm(uint64_t entry, uint64_t user_sp, uint64_t arg0);
}

namespace {

constexpr uintptr_t kUartBase = 0x09000000;
constexpr uintptr_t kUartDr   = kUartBase + 0x00;
constexpr uintptr_t kUartFr   = kUartBase + 0x18;
constexpr uint32_t  kUartFrTxff = 1u << 5;

constexpr uintptr_t kGicdBase      = 0x08000000;
constexpr uintptr_t kGicdCtlr      = kGicdBase + 0x000;
constexpr uintptr_t kGicdIsenabler = kGicdBase + 0x100;
constexpr uintptr_t kGicdSgir      = kGicdBase + 0xF00;

constexpr uintptr_t kGiccBase = 0x08010000;
constexpr uintptr_t kGiccCtlr = kGiccBase + 0x000;
constexpr uintptr_t kGiccPmr  = kGiccBase + 0x004;
constexpr uintptr_t kGiccIar  = kGiccBase + 0x00C;
constexpr uintptr_t kGiccEoir = kGiccBase + 0x010;

constexpr uint32_t kIpiSgi   = 0;
constexpr uint32_t kTimerIrq = 30;
constexpr uint32_t kUartIrq  = 33; // PL011 UART0 SPI 1 (32 + 1)

uint32_t g_cpu_count = 1;

inline hal::CpuId current_cpu_id() {
    uint64_t mpidr;
    asm volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    return static_cast<hal::CpuId>(mpidr & 0xFFu);
}

constexpr uintptr_t kUserVirtBase = 0x0000001000000000ULL; // L1[64] (64 GiB)
constexpr size_t    kUserVirtSize = 1024ULL * 1024 * 1024; // 1 GiB per-process VA space (dynamic L3 PTs)
constexpr size_t    kMaxAspaces = 16;

inline uint32_t mmio_read32(uintptr_t addr) {
    return *reinterpret_cast<volatile uint32_t*>(addr);
}

inline void mmio_write32(uintptr_t addr, uint32_t val) {
    *reinterpret_cast<volatile uint32_t*>(addr) = val;
}

void uart_putc_raw(char c) {
    while ((mmio_read32(kUartFr) & kUartFrTxff) != 0) {}
    mmio_write32(kUartDr, static_cast<uint32_t>(static_cast<uint8_t>(c)));
}

void console_putc(char c) {
    if (c == '\n') uart_putc_raw('\r');
    uart_putc_raw(c);
}

void console_write(const char* str, size_t len) {
    for (size_t i = 0; i < len; ++i) console_putc(str[i]);
}

uint64_t timer_freq() {
    uint64_t f;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f;
}

uint64_t timer_now() {
    uint64_t t;
    asm volatile("mrs %0, cntpct_el0" : "=r"(t));
    return t;
}

void timer_set_next(uint64_t deadline_ticks) {
    asm volatile("msr cntp_cval_el0, %0" : : "r"(deadline_ticks));
    uint64_t ctl = 1;
    asm volatile("msr cntp_ctl_el0, %0" : : "r"(ctl));
    asm volatile("isb");
}

hal::MemRegion g_mem_regions[hal::kMaxMemRegions];
uint32_t g_mem_region_count = 0;
hal::BootModule g_boot_modules[hal::kMaxBootModules];

bool irq_enable(hal::IrqId irq) {
    if (irq >= 128) return false;
    if (irq >= 32) {
        // Route SPI to CPU 0 in GICD_ITARGETSR (byte-accessible) and set priority in GICD_IPRIORITYR.
        const uintptr_t target_reg = kGicdBase + 0x800 + (irq & ~3u);
        const uint32_t shift = (irq & 3u) * 8u;
        uint32_t t = mmio_read32(target_reg);
        t = (t & ~(0xFFu << shift)) | (0x01u << shift);
        mmio_write32(target_reg, t);

        const uintptr_t prio_reg = kGicdBase + 0x400 + (irq & ~3u);
        uint32_t p = mmio_read32(prio_reg);
        p = (p & ~(0xFFu << shift)) | (0x80u << shift);
        mmio_write32(prio_reg, p);
    }
    mmio_write32(kGicdIsenabler + (irq / 32) * 4, 1u << (irq % 32));
    return true;
}

hal::PhysAddr probe_virtio_mmio(uint32_t want_dev_id) {
    for (uint32_t i = 0; i < 32; ++i) {
        const uintptr_t base = 0x0a000000ULL + static_cast<uintptr_t>(i) * 0x200ULL;
        const uint32_t magic = mmio_read32(base + 0x00), dev_id = mmio_read32(base + 0x08);
        if (magic == 0x74726976u && dev_id == want_dev_id) {
            return static_cast<hal::PhysAddr>(base);
        }
    }
    return 0;
}

using abi::bswap32;
inline uint64_t read_be64(const uint8_t* p) { return abi::rd_be64(p); }

bool cstr_starts_with(const char* s, const char* prefix) {
    while (*prefix) {
        if (*s++ != *prefix++) return false;
    }
    return true;
}

bool cstr_eq(const char* a, const char* b) {
    while (*a && *b) {
        if (*a++ != *b++) return false;
    }
    return *a == '\0' && *b == '\0';
}

void discover_dtb_memory(uintptr_t dtb_addr) {
    g_mem_region_count = 0;
    const uintptr_t reserved_end = 0x40A00000;
    if (dtb_addr == 0) {
        dtb_addr = 0x40000000; // QEMU virt places DTB at start of RAM when booting ELF directly
    }

    if (dtb_addr != 0) {
        const auto* hdr = reinterpret_cast<const uint32_t*>(dtb_addr);
        if (bswap32(hdr[0]) == 0xd00dfeedU) {
            const uint32_t off_struct = bswap32(hdr[2]), off_strings = bswap32(hdr[3]);
            const auto* p = reinterpret_cast<const uint32_t*>(dtb_addr + off_struct);
            const char* strings = reinterpret_cast<const char*>(dtb_addr + off_strings);

            bool in_memory_node = false, in_cpus_node = false;
            uint32_t dtb_cpus = 0;
            int depth = 0;
            for (;;) {
                const uint32_t token = bswap32(*p++);
                if (token == 1) {
                    const char* name = reinterpret_cast<const char*>(p);
                    if (depth == 1 && cstr_starts_with(name, "memory")) in_memory_node = true;
                    else if (depth == 1 && cstr_eq(name, "cpus")) in_cpus_node = true;
                    else if (depth == 2 && in_cpus_node && cstr_starts_with(name, "cpu@")) ++dtb_cpus;
                    ++depth;
                    size_t len = 0;
                    while (name[len] != '\0') ++len;
                    p += (len + 4) / 4;
                } else if (token == 2) {
                    --depth;
                    if (depth <= 1) {
                        in_memory_node = false;
                        in_cpus_node = false;
                    }
                } else if (token == 3) {
                    const uint32_t len = bswap32(*p++), nameoff = bswap32(*p++);
                    const char* prop_name = strings + nameoff;
                    if (in_memory_node && cstr_eq(prop_name, "reg") && len >= 16) {
                        uint64_t base = read_be64(reinterpret_cast<const uint8_t*>(p));
                        uint64_t size = read_be64(reinterpret_cast<const uint8_t*>(p) + 8);
                        uint64_t end = base + size;
                        if (end > reserved_end && g_mem_region_count < hal::kMaxMemRegions) {
                            uint64_t usable_base = base < reserved_end ? reserved_end : base;
                            g_mem_regions[g_mem_region_count++] = hal::MemRegion{
                                .base = usable_base,
                                .size = end - usable_base,
                                .kind = hal::kMemUsable,
                                .reserved = 0,
                            };
                        }
                    }
                    p += (len + 3) / 4;
                } else if (token == 4) {
                    continue;
                } else {
                    break;
                }
            }
            if (dtb_cpus > 0) g_cpu_count = dtb_cpus;
        }
    }

    if (g_mem_region_count == 0) {
        g_mem_regions[g_mem_region_count++] = hal::MemRegion{
            .base = reserved_end,
            .size = 64 * 1024 * 1024,
            .kind = hal::kMemUsable,
            .reserved = 0,
        };
    }
}

alignas(4096) uint64_t g_kern_l1[512];
alignas(4096) uint64_t g_kern_l2[512];
alignas(4096) uint64_t g_aspace_l1[kMaxAspaces][512];
alignas(4096) uint64_t g_aspace_l2[kMaxAspaces][512];
alignas(4096) uint64_t g_aspace_l3[kMaxAspaces][512];
bool g_aspace_used[kMaxAspaces];

constexpr uint64_t kDescValid = 1ULL << 0;
constexpr uint64_t kDescTable = 1ULL << 1;
constexpr uint64_t kDescPage  = 1ULL << 1;
constexpr uint64_t kAttrDev   = 0ULL << 2;
constexpr uint64_t kAttrNorm  = 1ULL << 2;
constexpr uint64_t kApEl1Rw   = 0ULL << 6;
constexpr uint64_t kApEl0Rw   = 1ULL << 6;
constexpr uint64_t kApEl0Ro   = 3ULL << 6;
constexpr uint64_t kShInner   = 3ULL << 8;
constexpr uint64_t kAf        = 1ULL << 10;
constexpr uint64_t kNg        = 1ULL << 11; // Non-Global (tagged by TTBR0_EL1.ASID)
constexpr uint64_t kPxn       = 1ULL << 53;
constexpr uint64_t kUxn       = 1ULL << 54;
extern "C" {
alignas(16) uint8_t g_cpu_stacks[hal::kMaxCpus][16384];
}

hal::AspaceId g_loaded_aspace[hal::kMaxCpus] = {
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
};

void init_aarch64_mmu() {
    g_kern_l1[0] = 0x00000000ULL | kDescValid | kAttrDev | kApEl1Rw | kAf | kPxn | kUxn;
    // Map [0x4000000000, 0x4040000000) (1 GiB Device) for QEMU virt high PCIe ECAM at 0x4010000000.
    g_kern_l1[256] = 0x4000000000ULL | kDescValid | kAttrDev | kApEl1Rw | kAf | kPxn | kUxn;
    g_kern_l1[1] = reinterpret_cast<uint64_t>(&g_kern_l2[0]) | kDescValid | kDescTable;
    for (size_t i = 0; i < 64; ++i) { // 128 MiB RAM identity-mapped EL1-only
        g_kern_l2[i] = (0x40000000ULL + i * 0x200000ULL) |
                       kDescValid | kAttrNorm | kApEl1Rw | kShInner | kAf | kUxn;
    }

    const uint64_t mair = 0x000000000000FF00ULL;
    const uint64_t tcr = (25ULL << 0) | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) |
                         (0ULL << 14) | (1ULL << 23) | (2ULL << 32);

    asm volatile("msr mair_el1, %0" : : "r"(mair));
    asm volatile("msr tcr_el1, %0" : : "r"(tcr));
    asm volatile("msr ttbr0_el1, %0" : : "r"(reinterpret_cast<uint64_t>(&g_kern_l1[0])));
    asm volatile("isb");

    uint64_t sctlr;
    asm volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12);
    asm volatile("msr sctlr_el1, %0" : : "r"(sctlr));
    const uint64_t cpacr = (3ULL << 20); // FPEN = 0b11: enable EL0/EL1 hardware FP/SIMD
    asm volatile("msr cpacr_el1, %0; isb" : : "r"(cpacr) : "memory");
}

hal::AspaceId aspace_create() {
    size_t slot = kMaxAspaces;
    for (size_t i = 0; i < kMaxAspaces; ++i) {
        if (!g_aspace_used[i]) { slot = i; break; }
    }
    if (slot == kMaxAspaces) return hal::kInvalidAspace;
    g_aspace_used[slot] = true;
    for (size_t i = 0; i < 512; ++i) {
        g_aspace_l1[slot][i] = g_kern_l1[i];
        g_aspace_l2[slot][i] = 0;
        g_aspace_l3[slot][i] = 0;
    }
    g_aspace_l1[slot][64] = reinterpret_cast<uint64_t>(&g_aspace_l2[slot][0]) | kDescValid | kDescTable;
    g_aspace_l2[slot][0] = reinterpret_cast<uint64_t>(&g_aspace_l3[slot][0]) | kDescValid | kDescTable;
    return static_cast<hal::AspaceId>(slot + 1);
}

const hal::KernelCallbacks* g_callbacks = nullptr;

uint64_t* walk_or_alloc_l3_pte(size_t slot, hal::VirtAddr va, bool allocate) {
    const uint64_t off = static_cast<uint64_t>(va - kUserVirtBase);
    const size_t l2_idx = static_cast<size_t>((off >> 21) & 0x1FFu);
    const size_t l3_idx = static_cast<size_t>((off >> 12) & 0x1FFu);
    if (l2_idx == 0) return &g_aspace_l3[slot][l3_idx];
    uint64_t& l2e = g_aspace_l2[slot][l2_idx];
    if ((l2e & kDescValid) == 0) {
        if (!allocate || !g_callbacks || !g_callbacks->alloc_pt_page) return nullptr;
        const hal::PhysAddr pt_pa = g_callbacks->alloc_pt_page();
        if (pt_pa == 0) return nullptr;
        auto* p = reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(pt_pa));
        for (size_t i = 0; i < 512; ++i) p[i] = 0;
        l2e = static_cast<uint64_t>(pt_pa) | kDescValid | kDescTable;
    }
    auto* l3 = reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(l2e & 0x0000FFFFFFFFF000ULL));
    return &l3[l3_idx];
}

void aspace_destroy(hal::AspaceId aspace) {
    if (aspace == 0 || aspace > kMaxAspaces) return;
    const size_t slot = aspace - 1;
    for (size_t i = 0; i < 512; ++i) g_aspace_l3[slot][i] = 0;
    for (size_t d = 1; d < 512; ++d) {
        if ((g_aspace_l2[slot][d] & kDescValid) != 0) {
            const hal::PhysAddr pt_pa = static_cast<hal::PhysAddr>(g_aspace_l2[slot][d] & 0x0000FFFFFFFFF000ULL);
            g_aspace_l2[slot][d] = 0;
            if (g_callbacks && g_callbacks->free_pt_page) g_callbacks->free_pt_page(pt_pa);
        }
    }
    g_aspace_used[slot] = false;
    for (size_t c = 0; c < hal::kMaxCpus; ++c) {
        if (g_loaded_aspace[c] == aspace) g_loaded_aspace[c] = 0xFFFFFFFFu;
    }
    const uint64_t arg = static_cast<uint64_t>(aspace) << 48;
    asm volatile("dsb ishst; tlbi aside1is, %0; dsb ish; isb" : : "r"(arg) : "memory");
}

bool aspace_query_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr* out_pa, uint32_t* out_flags) {
    if (aspace == 0 || aspace > kMaxAspaces) return false;
    if ((va & 0xFFF) != 0 || va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const uint64_t* pte_ptr = walk_or_alloc_l3_pte(aspace - 1, va, false);
    if (!pte_ptr || (*pte_ptr & (kDescValid | kDescPage)) != (kDescValid | kDescPage)) return false;
    const uint64_t pte = *pte_ptr;
    if ((pte & (1ULL << 6)) == 0) return false;
    if (out_pa) *out_pa = static_cast<hal::PhysAddr>(pte & 0x0000FFFFFFFFF000ULL);
    if (out_flags) {
        uint32_t f = hal::kMapRead;
        if ((pte & (1ULL << 7)) == 0) f |= hal::kMapWrite;
        if ((pte & kUxn) == 0) f |= hal::kMapExec;
        *out_flags = f;
    }
    return true;
}

bool aspace_map_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr pa, uint32_t flags) {
    if (aspace == 0 || aspace > kMaxAspaces) return false;
    if ((va & 0xFFF) != 0 || (pa & 0xFFF) != 0) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;

    const size_t slot = aspace - 1;
    const uint64_t tlbi_arg = (static_cast<uint64_t>(aspace) << 48) |
                              ((static_cast<uint64_t>(va) >> 12) & 0xFFFFFFFFFFFULL);
    uint64_t* pte_ptr = walk_or_alloc_l3_pte(slot, va, flags != 0);
    if (!pte_ptr) return (flags == 0);
    if (flags == 0) {
        *pte_ptr = 0;
        asm volatile("dsb ishst; tlbi vae1is, %0; dsb ish; isb" : : "r"(tlbi_arg) : "memory");
        return true;
    }

    uint64_t attr = (flags & hal::kMapDevice) ? kAttrDev : (kAttrNorm | kShInner);
    uint64_t ap = (flags & hal::kMapWrite) ? kApEl0Rw : kApEl0Ro;
    uint64_t pte = pa | kDescValid | kDescPage | attr | ap | kAf | kNg;
    if ((flags & hal::kMapExec) == 0) pte |= kUxn | kPxn;

    *pte_ptr = pte;
    asm volatile("dsb ishst; tlbi vae1is, %0; dsb ish; isb" : : "r"(tlbi_arg) : "memory");
    return true;
}

void aspace_switch(hal::AspaceId aspace) {
    const uint32_t cpu = current_cpu_id() % hal::kMaxCpus;
    if (g_loaded_aspace[cpu] == aspace) return;
    g_loaded_aspace[cpu] = aspace;
    uint64_t ttbr = reinterpret_cast<uint64_t>(&g_kern_l1[0]);
    if (aspace > 0 && aspace <= kMaxAspaces) {
        const size_t slot = aspace - 1;
        ttbr = (static_cast<uint64_t>(aspace) << 48) | reinterpret_cast<uint64_t>(&g_aspace_l1[slot][0]);
    }
    asm volatile("msr ttbr0_el1, %0; isb" : : "r"(ttbr) : "memory");
}

void phys_write(hal::PhysAddr pa, const void* src, size_t len) {
    auto* d = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(pa));
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < len; ++i) d[i] = s[i];
}

void phys_zero(hal::PhysAddr pa, size_t len) {
    auto* d = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(pa));
    for (size_t i = 0; i < len; ++i) d[i] = 0;
}

void init_gicv2() {
    mmio_write32(kGicdCtlr, 1);
    mmio_write32(kGicdIsenabler, (1u << kTimerIrq) | (1u << kIpiSgi));
    mmio_write32(kGiccPmr, 0xFF);
    mmio_write32(kGiccCtlr, 1);
}

struct TrapFrame {
    uint64_t x[31];
    uint64_t sp_el0;
    uint64_t elr_el1;
    uint64_t spsr_el1;
};

static_assert(sizeof(TrapFrame) <= sizeof(hal::TaskContext), "TaskContext too small");
// g_callbacks declared above for dynamic L3 PT allocation.
TrapFrame* g_current_task[hal::kMaxCpus]{};
hal::TaskContext* g_current_ctx[hal::kMaxCpus]{};
alignas(16) const uint8_t g_zero_fpu[544]{};

void fpu_save(uint8_t* p) {
    uint64_t fpcr = 0, fpsr = 0;
    asm volatile(
        ".arch_extension fp\n"
        "stp q0,  q1,  [%[p], #0]\n"
        "stp q2,  q3,  [%[p], #32]\n"
        "stp q4,  q5,  [%[p], #64]\n"
        "stp q6,  q7,  [%[p], #96]\n"
        "stp q8,  q9,  [%[p], #128]\n"
        "stp q10, q11, [%[p], #160]\n"
        "stp q12, q13, [%[p], #192]\n"
        "stp q14, q15, [%[p], #224]\n"
        "stp q16, q17, [%[p], #256]\n"
        "stp q18, q19, [%[p], #288]\n"
        "stp q20, q21, [%[p], #320]\n"
        "stp q22, q23, [%[p], #352]\n"
        "stp q24, q25, [%[p], #384]\n"
        "stp q26, q27, [%[p], #416]\n"
        "stp q28, q29, [%[p], #448]\n"
        "stp q30, q31, [%[p], #480]\n"
        "mrs %[fpcr], fpcr\n"
        "mrs %[fpsr], fpsr\n"
        "str %[fpcr], [%[p], #512]\n"
        "str %[fpsr], [%[p], #520]\n"
        ".arch_extension nofp\n"
        : [fpcr] "=&r"(fpcr), [fpsr] "=&r"(fpsr)
        : [p] "r"(p)
        : "memory");
}

void fpu_restore(const uint8_t* p) {
    uint64_t fpcr = 0, fpsr = 0;
    asm volatile(
        ".arch_extension fp\n"
        "ldp q0,  q1,  [%[p], #0]\n"
        "ldp q2,  q3,  [%[p], #32]\n"
        "ldp q4,  q5,  [%[p], #64]\n"
        "ldp q6,  q7,  [%[p], #96]\n"
        "ldp q8,  q9,  [%[p], #128]\n"
        "ldp q10, q11, [%[p], #160]\n"
        "ldp q12, q13, [%[p], #192]\n"
        "ldp q14, q15, [%[p], #224]\n"
        "ldp q16, q17, [%[p], #256]\n"
        "ldp q18, q19, [%[p], #288]\n"
        "ldp q20, q21, [%[p], #320]\n"
        "ldp q22, q23, [%[p], #352]\n"
        "ldp q24, q25, [%[p], #384]\n"
        "ldp q26, q27, [%[p], #416]\n"
        "ldp q28, q29, [%[p], #448]\n"
        "ldp q30, q31, [%[p], #480]\n"
        "ldr %[fpcr], [%[p], #512]\n"
        "ldr %[fpsr], [%[p], #520]\n"
        "msr fpcr, %[fpcr]\n"
        "msr fpsr, %[fpsr]\n"
        ".arch_extension nofp\n"
        : [fpcr] "=&r"(fpcr), [fpsr] "=&r"(fpsr)
        : [p] "r"(p)
        : "memory");
}
hal::AspaceId g_current_aspace[hal::kMaxCpus]{};

uint64_t rtc_read_epoch() {
    // ARM PL031 RTC at 0x09010000 on QEMU virt: RTCDR (+0x00) gives Unix epoch seconds.
    const uint32_t sec = *reinterpret_cast<const volatile uint32_t*>(0x09010000UL);
    return (sec >= 1577836800u) ? static_cast<uint64_t>(sec) : 1767225600ULL;
}

void register_callbacks(const hal::KernelCallbacks* callbacks) {
    g_callbacks = callbacks;
}

bool user_range_valid(hal::VirtAddr addr, size_t len) {
    const uintptr_t end = kUserVirtBase + kUserVirtSize;
    return addr >= kUserVirtBase && addr <= end && len <= end - addr;
}

bool translate_user_page(hal::VirtAddr va, bool write, hal::PhysAddr* out_pa) {
    const uint32_t cpu = current_cpu_id() % hal::kMaxCpus;
    const hal::AspaceId aspace = g_loaded_aspace[cpu];
    if (aspace == 0 || aspace > kMaxAspaces) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const uint64_t* pte_ptr = walk_or_alloc_l3_pte(aspace - 1, va & ~0xFFFULL, false);
    if (!pte_ptr) return false;
    const uint64_t pte = *pte_ptr;
    if ((pte & (kDescValid | kDescPage)) != (kDescValid | kDescPage)) return false;
    if ((pte & (1ULL << 6)) == 0) return false; // AP[1]=0 means EL1-only
    if (write && (pte & (1ULL << 7)) != 0) return false; // AP[2]=1 means read-only
    *out_pa = (pte & 0x0000FFFFFFFFF000ULL) | (va & 0xFFFULL);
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
        size_t chunk = 4096u - static_cast<size_t>(va & 0xFFFULL);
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
        size_t chunk = 4096u - static_cast<size_t>(va & 0xFFFULL);
        if (chunk > len - done) chunk = len - done;
        auto* d = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(pa));
        for (size_t i = 0; i < chunk; ++i) d[i] = s[done + i];
        done += chunk;
    }
    return true;
}

void task_init_context(hal::TaskContext* ctx, hal::VirtAddr entry, hal::VirtAddr user_sp, hal::Word arg0) {
    auto* f = reinterpret_cast<TrapFrame*>(ctx->storage);
    auto* bytes = reinterpret_cast<uint8_t*>(f);
    for (size_t i = 0; i < sizeof(TrapFrame); ++i) bytes[i] = 0;
    ctx->fpu_valid = 0;
    f->x[0] = arg0;
    f->sp_el0 = user_sp;
    f->elr_el1 = entry;
    f->spsr_el1 = 0;
}

hal::Word ctx_get_retval(const hal::TaskContext* ctx) {
    return reinterpret_cast<const TrapFrame*>(ctx)->x[0];
}

void ctx_set_retval(hal::TaskContext* ctx, hal::Word value) {
    reinterpret_cast<TrapFrame*>(ctx)->x[0] = value;
}

void task_grant_io(hal::TaskContext* /*ctx*/) {}

void task_set_current(hal::TaskContext* ctx, hal::AspaceId aspace) {
    const uint32_t cpu = current_cpu_id() % hal::kMaxCpus;
    if (g_current_ctx[cpu] && g_current_ctx[cpu] != ctx) {
        fpu_save(g_current_ctx[cpu]->fpu);
        g_current_ctx[cpu]->fpu_valid = 1;
    }
    if (!ctx) {
        g_current_ctx[cpu] = nullptr;
        g_current_task[cpu] = nullptr;
        g_current_aspace[cpu] = hal::kInvalidAspace;
        aspace_switch(hal::kInvalidAspace);
        return;
    }
    if (ctx != g_current_ctx[cpu]) {
        if (ctx->fpu_valid) fpu_restore(ctx->fpu);
        else fpu_restore(g_zero_fpu);
    }
    g_current_ctx[cpu] = ctx;
    g_current_task[cpu] = reinterpret_cast<TrapFrame*>(ctx->storage);
    g_current_aspace[cpu] = aspace;
    aspace_switch(aspace);
}

[[noreturn]] void task_run_current() {
    const uint32_t cpu = current_cpu_id() % hal::kMaxCpus;
    aspace_switch(g_current_aspace[cpu]);
    hal_enter_user_mode_asm(g_current_task[cpu]->elr_el1, g_current_task[cpu]->sp_el0, g_current_task[cpu]->x[0]);
}

// PSCI CPU_ON (0xC4000003) via HVC.
constexpr uintptr_t kPciEcamBase = 0x4010000000ULL;

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    if (bus >= 16 || slot >= 32 || func >= 8) return 0xFFFFFFFFu;
    const uintptr_t addr = kPciEcamBase | (static_cast<uintptr_t>(bus) << 20) |
                           (static_cast<uintptr_t>(slot) << 15) |
                           (static_cast<uintptr_t>(func) << 12) |
                           (static_cast<uintptr_t>(offset) & 0xFCu);
    return abi::le32_to_cpu(*reinterpret_cast<const volatile uint32_t*>(addr));
}

void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
    if (bus >= 16 || slot >= 32 || func >= 8) return;
    const uintptr_t addr = kPciEcamBase | (static_cast<uintptr_t>(bus) << 20) |
                           (static_cast<uintptr_t>(slot) << 15) |
                           (static_cast<uintptr_t>(func) << 12) |
                           (static_cast<uintptr_t>(offset) & 0xFCu);
    *reinterpret_cast<volatile uint32_t*>(addr) = abi::cpu_to_le32(val);
}

bool cpu_start(hal::CpuId target_cpu, void (*entry)(hal::CpuId)) {
    register uint64_t x0 asm("x0") = 0xC4000003ULL;
    register uint64_t x1 asm("x1") = static_cast<uint64_t>(target_cpu);
    register uint64_t x2 asm("x2") = reinterpret_cast<uint64_t>(&hal_secondary_start);
    register uint64_t x3 asm("x3") = reinterpret_cast<uint64_t>(entry);
    asm volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0 == 0;
}

// GICv2 Software Generated Interrupt (SGI 0) to target CPU.
void ipi_send(hal::CpuId target_cpu) {
    asm volatile("dsb ishst" ::: "memory");
    mmio_write32(kGicdSgir, (1u << (16u + target_cpu)) | kIpiSgi);
}

[[noreturn]] void halt() { for (;;) asm volatile("wfe"); }

[[noreturn]] void cpu_idle() {
    asm volatile("msr daifclr, #2; isb"); // Unmask IRQ
    for (;;) asm volatile("wfi");
}

void wait_for_interrupt() {
    // A pending IRQ wakes WFI even when masked. Unmask only after waking.
    asm volatile("dsb sy; wfi; msr daifclr, #2; isb; msr daifset, #2; isb" ::: "memory");
}

[[noreturn]] void shutdown() {
    register uint64_t x0 asm("x0") = 0x84000008ULL;
    asm volatile("hvc #0" : "+r"(x0) :: "memory");
    halt();
}

} // namespace

extern "C" void hal_trap_handler(TrapFrame* frame, uint64_t kind) {
    const uint32_t cpu = current_cpu_id() % hal::kMaxCpus;
    const bool from_user = (kind == 0 || kind == 1) && ((frame->spsr_el1 & 0xFu) == 0);
    if (from_user && g_current_task[cpu]) *g_current_task[cpu] = *frame;
    TrapFrame* caller = from_user ? g_current_task[cpu] : nullptr;

    if (kind == 1 || kind == 3) {
        const uint32_t iar = mmio_read32(kGiccIar), irq = iar & 0x3FFu;
        if (irq == kIpiSgi && g_callbacks && g_callbacks->on_ipi) {
            g_callbacks->on_ipi(current_cpu_id());
        } else if (irq == kTimerIrq) {
            // Finish the level-triggered IRQ before the scheduler can go idle.
            asm volatile("msr cntp_ctl_el0, xzr; isb" ::: "memory");
        } else if (irq < 1020 && g_callbacks && g_callbacks->on_irq) {
            // Mask level-triggered SPI in GICD until user driver clears device & calls kIrqWait.
            if (irq < 128) {
                mmio_write32(kGicdBase + 0x180 + (irq / 32) * 4, 1u << (irq % 32));
            }
            g_callbacks->on_irq(irq);
        }
        mmio_write32(kGiccEoir, iar);
        if (irq == kTimerIrq && g_callbacks && g_callbacks->on_timer_tick) {
            g_callbacks->on_timer_tick();
        }
        if (caller && g_current_task[cpu]) *frame = *g_current_task[cpu];
        return;
    }

    uint64_t esr = 0, far = 0;
    asm volatile("mrs %0, esr_el1" : "=r"(esr));
    asm volatile("mrs %0, far_el1" : "=r"(far));
    const uint32_t ec = static_cast<uint32_t>((esr >> 26) & 0x3Fu);

    if (kind == 0 && ec == 0x15u) {
        if (g_callbacks && g_callbacks->on_syscall) {
            intptr_t res = g_callbacks->on_syscall(frame->x[8], frame->x[0], frame->x[1], frame->x[2]);
            if (caller && g_current_task[cpu] == caller) caller->x[0] = static_cast<uint64_t>(res);
            else if (!caller) frame->x[0] = static_cast<uint64_t>(res);
        }
        if (caller && g_current_task[cpu]) *frame = *g_current_task[cpu];
        return;
    }

    if (!from_user || kind != 0) halt();

    if (g_callbacks && g_callbacks->on_user_fault) {
        g_callbacks->on_user_fault(esr, frame->elr_el1, far);
        if (g_current_task[cpu]) {
            *frame = *g_current_task[cpu];
            return;
        }
    }
    halt();
}

extern "C" [[noreturn]] void hal_secondary_main(uintptr_t entry_ptr) {
    // Enable the same 39-bit EL1 MMU configuration on secondary core.
    const uint64_t mair = 0x000000000000FF00ULL;
    const uint64_t tcr = (25ULL << 0) | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) |
                         (0ULL << 14) | (1ULL << 23) | (2ULL << 32);
    asm volatile("msr mair_el1, %0" : : "r"(mair));
    asm volatile("msr tcr_el1, %0" : : "r"(tcr));
    asm volatile("msr ttbr0_el1, %0; isb" : : "r"(reinterpret_cast<uint64_t>(&g_kern_l1[0])));
    uint64_t sctlr;
    asm volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12);
    asm volatile("msr sctlr_el1, %0; isb" : : "r"(sctlr));
    const uint64_t cpacr = (3ULL << 20); // FPEN = 0b11: enable EL0/EL1 hardware FP/SIMD
    asm volatile("msr cpacr_el1, %0; isb" : : "r"(cpacr) : "memory");

    asm volatile("msr vbar_el1, %0; isb" : : "r"(reinterpret_cast<uint64_t>(&hal_vectors)));
    mmio_write32(kGicdIsenabler, (1u << kIpiSgi) | (1u << kTimerIrq));
    mmio_write32(kGiccPmr, 0xFF);
    mmio_write32(kGiccCtlr, 1);

    auto entry = reinterpret_cast<void (*)(hal::CpuId)>(entry_ptr);
    entry(current_cpu_id());
    cpu_idle();
}

extern "C" [[noreturn]] void hal_main(uintptr_t dtb_addr) {
    init_aarch64_mmu();
    discover_dtb_memory(dtb_addr);
    init_gicv2();

    asm volatile("msr vbar_el1, %0; isb" : : "r"(reinterpret_cast<uint64_t>(&hal_vectors)));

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
        .aspace_query_page = aspace_query_page,
        .rtc_unix_secs = []() -> uint64_t {
            // ARM PL031 RTC at 0x09010000 on QEMU virt (RTCDR = Unix epoch seconds)
            return static_cast<uint64_t>(*reinterpret_cast<volatile uint32_t*>(0x09010000ULL));
        },
        .wait_for_interrupt = wait_for_interrupt,
    };

    const hal::PhysAddr blk_phys = probe_virtio_mmio(2), net_phys = probe_virtio_mmio(1);
    const uint32_t blk_irq = blk_phys ? static_cast<uint32_t>(48 + ((blk_phys - 0x0a000000ULL) / 0x200ULL)) : 0;
    const uint32_t net_irq = net_phys ? static_cast<uint32_t>(48 + ((net_phys - 0x0a000000ULL) / 0x200ULL)) : 0;

    const hal::BootInfo boot{
        .abi_version = hal::kAbiVersion,
        .word_bits = static_cast<uint32_t>(sizeof(hal::Word) * 8),
        .boot_cpu_id = 0,
        .page_size = 4096,
        .platform_blob = static_cast<hal::PhysAddr>(dtb_addr),
        .timer_freq_hz = timer_freq(),
        .user_vbase = kUserVirtBase,
        .user_vsize = kUserVirtSize,
        .mem_regions = g_mem_regions,
        .mem_region_count = g_mem_region_count,
        .modules = g_boot_modules,
        .module_count = mod_count,
        .cpu_count = g_cpu_count,
        .console_kind = 2, // kConsolePl011Mmio
        .console_io_port = 0,
        .console_irq = kUartIrq,
        .reserved_pad = 0,
        .console_phys = kUartBase,
        .blk_mmio_phys = blk_phys,
        .net_mmio_phys = net_phys,
        .blk_io_port = 0,
        .net_io_port = 0,
        .blk_irq = blk_irq,
        .net_irq = net_irq,
        .arch_name = "aarch64",
        .platform_name = "qemu-virt",
    };

    kern_main(ops, boot);
}
