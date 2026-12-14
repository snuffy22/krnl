// RISC-V 64-bit QEMU virt HAL (PLIC, 16550 UART, Goldfish RTC, Sv39, PCIe)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "hal/hal.h"
#include "abi/endian.h"
#include "../../common/boot_mods.h"

extern "C" {
extern char _trap_stack_top[];
extern char _secondary_stack_bottom[];
extern char _secondary_trap_stack_top[];

void hal_trap_entry();
void hal_secondary_start();
[[noreturn]] void hal_enter_user_mode_asm(uintptr_t entry,
                                          uintptr_t user_sp,
                                          uintptr_t trap_stack_top,
                                          uintptr_t arg0);
}

namespace {

constexpr uintptr_t kUartBase = 0x10000000;
constexpr uintptr_t kUartThr = kUartBase + 0x00;
constexpr uintptr_t kUartLsr = kUartBase + 0x05;
constexpr uint8_t kUartLsrThre = 1u << 5;

constexpr uint64_t kQemuVirtTimerHz = 10'000'000ULL;

constexpr uint64_t kPteV = 1ULL << 0;
constexpr uint64_t kPteR = 1ULL << 1;
constexpr uint64_t kPteW = 1ULL << 2;
constexpr uint64_t kPteX = 1ULL << 3;
constexpr uint64_t kPteU = 1ULL << 4;
constexpr uint64_t kPteA = 1ULL << 6;
constexpr uint64_t kPteD = 1ULL << 7;

constexpr uint64_t kSatpModeSv39 = 8ULL << 60;
constexpr uint64_t kSstatusSie = 1ULL << 1;
constexpr uint64_t kSieSsie = 1ULL << 1;
constexpr uint64_t kSieStie = 1ULL << 5;
constexpr uint64_t kSieSeie = 1ULL << 9;

constexpr uint64_t kScauseInterrupt = 1ULL << 63;
constexpr uint64_t kScauseSSoft = kScauseInterrupt | 1ULL;
constexpr uint64_t kScauseSTimer = kScauseInterrupt | 5ULL;
constexpr uint64_t kScauseSExt = kScauseInterrupt | 9ULL;
constexpr uint64_t kScauseUmodeEcall = 8ULL;

constexpr uintptr_t kPlicBase = 0x0c000000;
constexpr uint32_t kUartIrq = 10;

constexpr uintptr_t kUserVirtBase = 0x0000001000000000ULL; // L2[64] (64 GiB)
constexpr size_t    kUserVirtSize = 1024ULL * 1024 * 1024; // 1 GiB per-process VA space (dynamic Sv39 L0 PTs)
constexpr size_t    kMaxAspaces = 16;

uint32_t g_cpu_count = 1;
hal::CpuId g_boot_hart = 0;
uint64_t g_kernel_satp = 0;

// Shared kernel L1 table (covers [0x80000000, 0xc0000000) with 2 MiB supervisor-only pages).
alignas(4096) uint64_t g_kern_l2[512];
alignas(4096) uint64_t g_kern_l1[512];

// Per-process Sv39 page tables (aspace IDs 1..kMaxAspaces).
alignas(4096) uint64_t g_aspace_l2[kMaxAspaces][512];
alignas(4096) uint64_t g_aspace_l1[kMaxAspaces][512];
alignas(4096) uint64_t g_aspace_l0[kMaxAspaces][512];
bool g_aspace_used[kMaxAspaces];

hal::MemRegion g_mem_regions[hal::kMaxMemRegions];
uint32_t g_mem_region_count = 0;
hal::BootModule g_boot_modules[hal::kMaxBootModules];

bool irq_enable(hal::IrqId irq) {
    if (irq == 0 || irq >= 64) return false;
    const uintptr_t ctx = 2u * g_boot_hart + 1u;
    *reinterpret_cast<volatile uint32_t*>(kPlicBase + irq * 4) = 1;
    volatile uint32_t* en = reinterpret_cast<volatile uint32_t*>(kPlicBase + 0x2000 + ctx * 0x80 + (irq / 32) * 4);
    *en |= (1u << (irq % 32));
    *reinterpret_cast<volatile uint32_t*>(kPlicBase + 0x200000 + ctx * 0x1000) = 0;
    asm volatile("csrs sie, %0" : : "r"(kSieSeie));
    return true;
}

hal::PhysAddr probe_virtio_mmio(uint32_t want_dev_id) {
    for (uint32_t i = 0; i < 8; ++i) {
        const uintptr_t base = 0x10001000ULL + static_cast<uintptr_t>(i) * 0x1000ULL;
        const uint32_t magic = *reinterpret_cast<volatile uint32_t*>(base + 0x00);
        const uint32_t dev_id = *reinterpret_cast<volatile uint32_t*>(base + 0x08);
        if (magic == 0x74726976u && dev_id == want_dev_id) {
            return static_cast<hal::PhysAddr>(base);
        }
    }
    return 0;
}

inline hal::CpuId current_cpu_id() {
    uintptr_t tp_val;
    asm volatile("mv %0, tp" : "=r"(tp_val));
    return static_cast<hal::CpuId>(tp_val);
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

void discover_dtb(uintptr_t dtb_addr) {
    g_mem_region_count = 0;
    const uintptr_t reserved_end = 0x80A00000;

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
                    if (depth == 1 && cstr_starts_with(name, "memory")) {
                        in_memory_node = true;
                    } else if (depth == 1 && cstr_eq(name, "cpus")) {
                        in_cpus_node = true;
                    } else if (depth == 2 && in_cpus_node && cstr_starts_with(name, "cpu@")) {
                        ++dtb_cpus;
                    }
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

inline uint8_t mmio_read8(uintptr_t addr) {
    return *reinterpret_cast<volatile uint8_t*>(addr);
}

inline void mmio_write8(uintptr_t addr, uint8_t val) {
    *reinterpret_cast<volatile uint8_t*>(addr) = val;
}

void uart_putc_raw(char c) {
    while ((mmio_read8(kUartLsr) & kUartLsrThre) == 0) {
    }
    mmio_write8(kUartThr, static_cast<uint8_t>(c));
}

void console_putc(char c) {
    if (c == '\n') uart_putc_raw('\r');
    uart_putc_raw(c);
}

void console_write(const char* str, size_t len) {
    for (size_t i = 0; i < len; ++i) console_putc(str[i]);
}

uint64_t timer_now() {
    uint64_t t;
    asm volatile("rdtime %0" : "=r"(t));
    return t;
}

void timer_set_next(uint64_t deadline_ticks) {
    register uintptr_t a0 asm("a0") = static_cast<uintptr_t>(deadline_ticks);
    register uintptr_t a6 asm("a6") = 0;
    register uintptr_t a7 asm("a7") = 0x54494d45;
    asm volatile("ecall" : "+r"(a0) : "r"(a6), "r"(a7) : "memory");
}

extern "C" {
alignas(16) uint8_t g_cpu_stacks[hal::kMaxCpus][16384];
}

hal::AspaceId g_loaded_aspace[hal::kMaxCpus] = {
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
};

uint64_t make_pte(uintptr_t phys, uint64_t flags) {
    return ((static_cast<uint64_t>(phys) >> 12) << 10) | flags;
}

void init_sv39_mmu() {
    constexpr uint64_t kPteG = 1ULL << 5; // Global mapping (preserved across ASID switches)
    // L2[0]: 1 GiB MMIO [0x00000000, 0x40000000), supervisor-only (U=0, G=1).
    g_kern_l2[0] = make_pte(0x00000000, kPteV | kPteR | kPteW | kPteG | kPteA | kPteD);
    // L2[2]: 1 GiB RAM [0x80000000, 0xc0000000), 2 MiB supervisor-only pages (skipping OpenSBI at L1[0]).
    g_kern_l2[2] = make_pte(reinterpret_cast<uintptr_t>(g_kern_l1), kPteV);
    for (size_t i = 1; i < 64; ++i) { // 126 MiB RAM identity-mapped for kernel + phys_write
        g_kern_l1[i] = make_pte(0x80000000ULL + i * 0x200000ULL,
                                kPteV | kPteR | kPteW | kPteX | kPteG | kPteA | kPteD);
    }

    g_kernel_satp = kSatpModeSv39 | (reinterpret_cast<uintptr_t>(g_kern_l2) >> 12);
    asm volatile("sfence.vma" ::: "memory");
    asm volatile("csrw satp, %0" : : "r"(g_kernel_satp) : "memory");
    asm volatile("sfence.vma" ::: "memory");
    g_loaded_aspace[current_cpu_id() % hal::kMaxCpus] = 0;
}

hal::AspaceId aspace_create() {
    size_t slot = kMaxAspaces;
    for (size_t i = 0; i < kMaxAspaces; ++i) {
        if (!g_aspace_used[i]) { slot = i; break; }
    }
    if (slot == kMaxAspaces) return hal::kInvalidAspace;
    g_aspace_used[slot] = true;
    for (size_t i = 0; i < 512; ++i) {
        g_aspace_l2[slot][i] = g_kern_l2[i];
        g_aspace_l1[slot][i] = 0;
        g_aspace_l0[slot][i] = 0;
    }
    // Wire L2[64] (0x1000000000) -> L1[0] -> L0[0..511] for private 2 MiB user space.
    g_aspace_l2[slot][64] = make_pte(reinterpret_cast<uintptr_t>(g_aspace_l1[slot]), kPteV);
    g_aspace_l1[slot][0] = make_pte(reinterpret_cast<uintptr_t>(g_aspace_l0[slot]), kPteV);
    return static_cast<hal::AspaceId>(slot + 1);
}

const hal::KernelCallbacks* g_callbacks = nullptr;

uint64_t* walk_or_alloc_sv39_pte(size_t slot, hal::VirtAddr va, bool allocate) {
    const uint64_t off = static_cast<uint64_t>(va - kUserVirtBase);
    const size_t l1_idx = static_cast<size_t>((off >> 21) & 0x1FFu);
    const size_t l0_idx = static_cast<size_t>((off >> 12) & 0x1FFu);
    if (l1_idx == 0) return &g_aspace_l0[slot][l0_idx];
    uint64_t& l1e = g_aspace_l1[slot][l1_idx];
    if ((l1e & kPteV) == 0) {
        if (!allocate || !g_callbacks || !g_callbacks->alloc_pt_page) return nullptr;
        const hal::PhysAddr pt_pa = g_callbacks->alloc_pt_page();
        if (pt_pa == 0) return nullptr;
        auto* p = reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(pt_pa));
        for (size_t i = 0; i < 512; ++i) p[i] = 0;
        l1e = make_pte(static_cast<uintptr_t>(pt_pa), kPteV);
    }
    auto* l0 = reinterpret_cast<uint64_t*>(static_cast<uintptr_t>((l1e >> 10) << 12));
    return &l0[l0_idx];
}

void aspace_destroy(hal::AspaceId aspace) {
    if (aspace == 0 || aspace > kMaxAspaces) return;
    const size_t slot = aspace - 1;
    for (size_t i = 0; i < 512; ++i) g_aspace_l0[slot][i] = 0;
    for (size_t d = 1; d < 512; ++d) {
        if ((g_aspace_l1[slot][d] & kPteV) != 0) {
            const hal::PhysAddr pt_pa = static_cast<hal::PhysAddr>((g_aspace_l1[slot][d] >> 10) << 12);
            g_aspace_l1[slot][d] = 0;
            if (g_callbacks && g_callbacks->free_pt_page) g_callbacks->free_pt_page(pt_pa);
        }
    }
    g_aspace_used[slot] = false;
    for (size_t c = 0; c < hal::kMaxCpus; ++c) {
        if (g_loaded_aspace[c] == aspace) g_loaded_aspace[c] = 0xFFFFFFFFu;
    }
    const uint64_t asid = aspace;
    asm volatile("sfence.vma zero, %0" : : "r"(asid) : "memory");
}

bool aspace_query_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr* out_pa, uint32_t* out_flags) {
    if (aspace == 0 || aspace > kMaxAspaces) return false;
    if ((va & 0xFFF) != 0 || va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const uint64_t* pte_ptr = walk_or_alloc_sv39_pte(aspace - 1, va, false);
    if (!pte_ptr || (*pte_ptr & (kPteV | kPteU)) != (kPteV | kPteU)) return false;
    const uint64_t pte = *pte_ptr;
    if (out_pa) *out_pa = static_cast<hal::PhysAddr>((pte >> 10) << 12);
    if (out_flags) {
        uint32_t f = 0;
        if (pte & kPteR) f |= hal::kMapRead;
        if (pte & kPteW) f |= hal::kMapWrite;
        if (pte & kPteX) f |= hal::kMapExec;
        *out_flags = f;
    }
    return true;
}

bool aspace_map_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr pa, uint32_t flags) {
    if (aspace == 0 || aspace > kMaxAspaces) return false;
    if ((va & 0xFFF) != 0 || (pa & 0xFFF) != 0) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;

    const size_t slot = aspace - 1;
    const uint64_t asid = aspace;
    uint64_t* pte_ptr = walk_or_alloc_sv39_pte(slot, va, flags != 0);
    if (!pte_ptr) return (flags == 0);
    if (flags == 0) {
        *pte_ptr = 0;
        asm volatile("sfence.vma %0, %1" : : "r"(va), "r"(asid) : "memory");
        return true;
    }

    uint64_t pte_flags = kPteV | kPteU | kPteA | kPteD;
    if (flags & hal::kMapRead)  pte_flags |= kPteR;
    if (flags & hal::kMapWrite) pte_flags |= kPteW;
    if (flags & hal::kMapExec)  pte_flags |= kPteX;

    *pte_ptr = make_pte(static_cast<uintptr_t>(pa), pte_flags);
    asm volatile("sfence.vma %0, %1" : : "r"(va), "r"(asid) : "memory");
    return true;
}

void aspace_switch(hal::AspaceId aspace) {
    const uint32_t cpu = current_cpu_id() % hal::kMaxCpus;
    if (g_loaded_aspace[cpu] == aspace) return;
    g_loaded_aspace[cpu] = aspace;
    uint64_t satp = g_kernel_satp;
    if (aspace > 0 && aspace <= kMaxAspaces) {
        const size_t slot = aspace - 1;
        satp = kSatpModeSv39 | (static_cast<uint64_t>(aspace) << 44) |
               (reinterpret_cast<uintptr_t>(g_aspace_l2[slot]) >> 12);
    }
    asm volatile("csrw satp, %0" : : "r"(satp) : "memory");
    if (current_cpu_id() != g_boot_hart && aspace > 0) {
        const uint64_t asid = aspace;
        asm volatile("sfence.vma zero, %0" : : "r"(asid) : "memory");
    }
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

bool user_range_valid(hal::VirtAddr addr, size_t len) {
    const uintptr_t end = kUserVirtBase + kUserVirtSize;
    return addr >= kUserVirtBase && addr <= end && len <= end - addr;
}

bool translate_user_page(hal::VirtAddr va, bool write, hal::PhysAddr* out_pa) {
    const uint32_t cpu = current_cpu_id() % hal::kMaxCpus;
    const hal::AspaceId aspace = g_loaded_aspace[cpu];
    if (aspace == 0 || aspace > kMaxAspaces) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const uint64_t* pte_ptr = walk_or_alloc_sv39_pte(aspace - 1, va & ~0xFFFULL, false);
    if (!pte_ptr) return false;
    const uint64_t pte = *pte_ptr;
    constexpr uint64_t kReq = (1ULL << 0) | (1ULL << 4); // V | U
    if ((pte & kReq) != kReq) return false;
    if (write && (pte & (1ULL << 2)) == 0) return false; // W
    *out_pa = ((pte >> 10) << 12) | (va & 0xFFFULL);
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

struct TrapFrame {
    uintptr_t ra, sp, gp, tp, t0, t1, t2, s0, s1;
    uintptr_t a0, a1, a2, a3, a4, a5, a6, a7;
    uintptr_t s2, s3, s4, s5, s6, s7, s8, s9, s10, s11;
    uintptr_t t3, t4, t5, t6;
    uintptr_t sepc, sstatus, scause, stval;
};

static_assert(sizeof(TrapFrame) <= sizeof(hal::TaskContext), "TaskContext too small");
// g_callbacks declared above for dynamic Sv39 PT allocation.
TrapFrame* g_current_task[hal::kMaxCpus]{};
hal::TaskContext* g_current_ctx[hal::kMaxCpus]{};
alignas(16) const uint8_t g_zero_fpu[544]{};

void fpu_save(uint8_t* p) {
    uintptr_t fs = (1ULL << 13), fcsr = 0;
    asm volatile(
        "csrs sstatus, %[fs]\n"
        ".option push\n"
        ".option arch, +d\n"
        "fsd f0,   0(%[p])\n"  "fsd f1,   8(%[p])\n"  "fsd f2,  16(%[p])\n"  "fsd f3,  24(%[p])\n"
        "fsd f4,  32(%[p])\n"  "fsd f5,  40(%[p])\n"  "fsd f6,  48(%[p])\n"  "fsd f7,  56(%[p])\n"
        "fsd f8,  64(%[p])\n"  "fsd f9,  72(%[p])\n"  "fsd f10, 80(%[p])\n"  "fsd f11, 88(%[p])\n"
        "fsd f12, 96(%[p])\n"  "fsd f13,104(%[p])\n"  "fsd f14,112(%[p])\n"  "fsd f15,120(%[p])\n"
        "fsd f16,128(%[p])\n"  "fsd f17,136(%[p])\n"  "fsd f18,144(%[p])\n"  "fsd f19,152(%[p])\n"
        "fsd f20,160(%[p])\n"  "fsd f21,168(%[p])\n"  "fsd f22,176(%[p])\n"  "fsd f23,184(%[p])\n"
        "fsd f24,192(%[p])\n"  "fsd f25,200(%[p])\n"  "fsd f26,208(%[p])\n"  "fsd f27,216(%[p])\n"
        "fsd f28,224(%[p])\n"  "fsd f29,232(%[p])\n"  "fsd f30,240(%[p])\n"  "fsd f31,248(%[p])\n"
        "frcsr %[fcsr]\n"
        "sd %[fcsr], 256(%[p])\n"
        ".option pop\n"
        : [fcsr] "=&r"(fcsr)
        : [p] "r"(p), [fs] "r"(fs)
        : "memory");
}

void fpu_restore(const uint8_t* p) {
    uintptr_t fs = (1ULL << 13), fcsr = 0;
    asm volatile(
        "csrs sstatus, %[fs]\n"
        ".option push\n"
        ".option arch, +d\n"
        "fld f0,   0(%[p])\n"  "fld f1,   8(%[p])\n"  "fld f2,  16(%[p])\n"  "fld f3,  24(%[p])\n"
        "fld f4,  32(%[p])\n"  "fld f5,  40(%[p])\n"  "fld f6,  48(%[p])\n"  "fld f7,  56(%[p])\n"
        "fld f8,  64(%[p])\n"  "fld f9,  72(%[p])\n"  "fld f10, 80(%[p])\n"  "fld f11, 88(%[p])\n"
        "fld f12, 96(%[p])\n"  "fld f13,104(%[p])\n"  "fld f14,112(%[p])\n"  "fld f15,120(%[p])\n"
        "fld f16,128(%[p])\n"  "fld f17,136(%[p])\n"  "fld f18,144(%[p])\n"  "fld f19,152(%[p])\n"
        "fld f20,160(%[p])\n"  "fld f21,168(%[p])\n"  "fld f22,176(%[p])\n"  "fld f23,184(%[p])\n"
        "fld f24,192(%[p])\n"  "fld f25,200(%[p])\n"  "fld f26,208(%[p])\n"  "fld f27,216(%[p])\n"
        "fld f28,224(%[p])\n"  "fld f29,232(%[p])\n"  "fld f30,240(%[p])\n"  "fld f31,248(%[p])\n"
        "ld %[fcsr], 256(%[p])\n"
        "fscsr %[fcsr]\n"
        ".option pop\n"
        : [fcsr] "=&r"(fcsr)
        : [p] "r"(p), [fs] "r"(fs)
        : "memory");
}
hal::AspaceId g_current_aspace[hal::kMaxCpus]{};

uint64_t rtc_read_epoch() {
    // QEMU virt Goldfish RTC at 0x101000: TIME_LOW (+0x00) latches TIME_HIGH (+0x04), in nanoseconds.
    constexpr uintptr_t kGoldfishRtc = 0x101000UL;
    const uint32_t lo = *reinterpret_cast<const volatile uint32_t*>(kGoldfishRtc + 0x00);
    const uint32_t hi = *reinterpret_cast<const volatile uint32_t*>(kGoldfishRtc + 0x04);
    const uint64_t ns = (static_cast<uint64_t>(hi) << 32) | lo, sec = ns / 1000000000ULL;
    return (sec >= 1577836800ULL) ? sec : 1767225600ULL;
}

void register_callbacks(const hal::KernelCallbacks* callbacks) {
    g_callbacks = callbacks;
}

void task_init_context(hal::TaskContext* ctx, hal::VirtAddr entry, hal::VirtAddr user_sp, hal::Word arg0) {
    auto* f = reinterpret_cast<TrapFrame*>(ctx->storage);
    auto* bytes = reinterpret_cast<uint8_t*>(f);
    for (size_t i = 0; i < sizeof(TrapFrame); ++i) bytes[i] = 0;
    ctx->fpu_valid = 0;
    f->sepc = entry;
    f->sp = user_sp;
    f->a0 = arg0;
    f->sstatus = (1ULL << 5) | (1ULL << 13); // SPIE=1, SPP=0, FS=Initial (FPU enabled)
}

hal::Word ctx_get_retval(const hal::TaskContext* ctx) {
    return reinterpret_cast<const TrapFrame*>(ctx)->a0;
}

void ctx_set_retval(hal::TaskContext* ctx, hal::Word value) {
    reinterpret_cast<TrapFrame*>(ctx)->a0 = value;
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
    const uintptr_t trap_sp = (current_cpu_id() == g_boot_hart)
        ? reinterpret_cast<uintptr_t>(_trap_stack_top)
        : reinterpret_cast<uintptr_t>(&g_cpu_stacks[cpu][16384]);
    asm volatile("csrs sie, %0" : : "r"(kSieStie | kSieSsie));
    hal_enter_user_mode_asm(g_current_task[cpu]->sepc, g_current_task[cpu]->sp,
                            trap_sp, g_current_task[cpu]->a0);
}

// QEMU riscv64 virt PCIe ECAM base (identity-mapped in g_kern_l2[0] [0, 1 GiB)).
constexpr uintptr_t kPciEcamBase = 0x30000000ULL;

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

bool cpu_start(hal::CpuId target_cpu, void (*entry)(hal::CpuId cpu_id)) {
    register uintptr_t a0 asm("a0") = static_cast<uintptr_t>(target_cpu);
    register uintptr_t a1 asm("a1") = reinterpret_cast<uintptr_t>(&hal_secondary_start);
    register uintptr_t a2 asm("a2") = reinterpret_cast<uintptr_t>(entry);
    register uintptr_t a6 asm("a6") = 0;
    register uintptr_t a7 asm("a7") = 0x48534D;
    asm volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a2), "r"(a6), "r"(a7) : "memory");
    return a0 == 0;
}

void ipi_send(hal::CpuId target_cpu) {
    register uintptr_t a0 asm("a0") = (1ULL << target_cpu);
    register uintptr_t a1 asm("a1") = 0;
    register uintptr_t a6 asm("a6") = 0;
    register uintptr_t a7 asm("a7") = 0x735049;
    asm volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a6), "r"(a7) : "memory");
}

[[noreturn]] void halt() {
    for (;;) asm volatile("wfi");
}

[[noreturn]] void cpu_idle() {
    asm volatile("csrs sie, %0" : : "r"(kSieSsie));
    asm volatile("csrs sstatus, %0" : : "r"(kSstatusSie));
    for (;;) asm volatile("wfi");
}

void wait_for_interrupt() {
    // WFI observes individually enabled interrupts even with SIE clear.
    // Unmask only after waking so a pending IRQ cannot race the wait.
    asm volatile("wfi; csrs sstatus, %0; csrc sstatus, %0" : : "r"(kSstatusSie) : "memory");
}

[[noreturn]] void shutdown() {
    register uintptr_t a0 asm("a0") = 0;
    register uintptr_t a1 asm("a1") = 0;
    register uintptr_t a6 asm("a6") = 0;
    register uintptr_t a7 asm("a7") = 0x53525354;
    asm volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a6), "r"(a7) : "memory");
    halt();
}

} // namespace

extern "C" void hal_trap_handler(TrapFrame* frame) {
    // Restore authoritative kernel hart ID into tp from the per-core kernel stack.
    const uintptr_t faddr = reinterpret_cast<uintptr_t>(frame);
    const uintptr_t sbase = reinterpret_cast<uintptr_t>(&g_cpu_stacks[0][0]);
    const uintptr_t send  = sbase + sizeof(g_cpu_stacks);
    const uintptr_t hart = (faddr >= sbase && faddr < send)
        ? ((faddr - sbase) >> 14)
        : g_boot_hart;
    asm volatile("mv tp, %0" : : "r"(hart));

    if (frame->scause == kScauseSSoft) {
        asm volatile("csrc sip, %0" : : "r"(kSieSsie));
        if (g_callbacks && g_callbacks->on_ipi) {
            g_callbacks->on_ipi(current_cpu_id());
        }
        return;
    }

    if (frame->scause == kScauseSExt) {
        const uintptr_t ctx = 2u * g_boot_hart + 1u;
        volatile uint32_t* claim = reinterpret_cast<volatile uint32_t*>(kPlicBase + 0x200000 + ctx * 0x1000 + 4);
        const uint32_t irq = *claim;
        if (irq != 0 && irq < 64) {
            // Mask level-triggered IRQ until user driver clears device & calls kIrqWait.
            volatile uint32_t* en = reinterpret_cast<volatile uint32_t*>(kPlicBase + 0x2000 + ctx * 0x80 + (irq / 32) * 4);
            *en &= ~(1u << (irq % 32));
            if (g_callbacks && g_callbacks->on_irq) {
                g_callbacks->on_irq(irq);
            }
        }
        *claim = irq;
        return;
    }

    const uint32_t cpu = current_cpu_id() % hal::kMaxCpus;
    const bool from_user = (frame->sstatus & (1ULL << 8)) == 0;
    if (from_user && g_current_task[cpu]) *g_current_task[cpu] = *frame;
    TrapFrame* caller = from_user ? g_current_task[cpu] : nullptr;

    if (frame->scause == kScauseSTimer) {
        if (g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        if (from_user && g_current_task[cpu]) *frame = *g_current_task[cpu];
        return;
    }

    if (frame->scause == kScauseUmodeEcall) {
        if (caller) caller->sepc += 4;
        else frame->sepc += 4;
        if (g_callbacks && g_callbacks->on_syscall) {
            intptr_t res = g_callbacks->on_syscall(frame->a7, frame->a0, frame->a1, frame->a2);
            if (caller && g_current_task[cpu] == caller) caller->a0 = static_cast<uintptr_t>(res);
            else if (!caller) frame->a0 = static_cast<uintptr_t>(res);
        } else if (caller && g_current_task[cpu] == caller) {
            caller->a0 = static_cast<uintptr_t>(-1);
        }
        if (from_user && g_current_task[cpu]) *frame = *g_current_task[cpu];
        return;
    }

    if (!from_user) halt();

    if (g_callbacks && g_callbacks->on_user_fault) {
        g_callbacks->on_user_fault(frame->scause, frame->sepc, frame->stval);
        if (g_current_task[cpu]) {
            *frame = *g_current_task[cpu];
            return;
        }
    }
    halt();
}

extern "C" [[noreturn]] void hal_secondary_main(uintptr_t hart_id, uintptr_t entry_ptr) {
    asm volatile("mv tp, %0" : : "r"(hart_id));
    asm volatile("sfence.vma" ::: "memory");
    asm volatile("csrw satp, %0" : : "r"(g_kernel_satp) : "memory");
    asm volatile("sfence.vma" ::: "memory");
    asm volatile("csrw sscratch, zero");
    asm volatile("csrw stvec, %0" : : "r"(reinterpret_cast<uintptr_t>(hal_trap_entry)));

    auto entry = reinterpret_cast<void (*)(hal::CpuId)>(entry_ptr);
    entry(static_cast<hal::CpuId>(hart_id));
    cpu_idle();
}

extern "C" [[noreturn]] void hal_main(uintptr_t hart_id, uintptr_t dtb_addr) {
    g_boot_hart = static_cast<hal::CpuId>(hart_id);
    asm volatile("mv tp, %0" : : "r"(hart_id));

    discover_dtb(dtb_addr);
    init_sv39_mmu();

    asm volatile("csrw sscratch, zero");
    asm volatile("csrw stvec, %0" : : "r"(reinterpret_cast<uintptr_t>(hal_trap_entry)));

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
            // Goldfish RTC at 0x00101000 on QEMU riscv64 virt (TIME_LOW + TIME_HIGH ns)
            const uint32_t lo = *reinterpret_cast<volatile uint32_t*>(0x00101000ULL);
            const uint32_t hi = *reinterpret_cast<volatile uint32_t*>(0x00101004ULL);
            return ((static_cast<uint64_t>(hi) << 32) | lo) / 1000000000ULL;
        },
        .wait_for_interrupt = wait_for_interrupt,
    };

    const hal::PhysAddr blk_phys = probe_virtio_mmio(2), net_phys = probe_virtio_mmio(1);
    const uint32_t blk_irq = blk_phys ? static_cast<uint32_t>(1 + ((blk_phys - 0x10001000ULL) / 0x1000ULL)) : 0;
    const uint32_t net_irq = net_phys ? static_cast<uint32_t>(1 + ((net_phys - 0x10001000ULL) / 0x1000ULL)) : 0;

    const hal::BootInfo boot{
        .abi_version = hal::kAbiVersion,
        .word_bits = static_cast<uint32_t>(sizeof(hal::Word) * 8),
        .boot_cpu_id = static_cast<hal::CpuId>(hart_id),
        .page_size = 4096,
        .platform_blob = static_cast<hal::PhysAddr>(dtb_addr),
        .timer_freq_hz = kQemuVirtTimerHz,
        .user_vbase = kUserVirtBase,
        .user_vsize = kUserVirtSize,
        .mem_regions = g_mem_regions,
        .mem_region_count = g_mem_region_count,
        .modules = g_boot_modules,
        .module_count = mod_count,
        .cpu_count = g_cpu_count,
        .console_kind = 1, // kConsole16550Mmio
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
        .arch_name = "riscv64",
        .platform_name = "qemu-virt",
    };

    kern_main(ops, boot);
}
