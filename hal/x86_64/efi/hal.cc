// x86_64 UEFI HAL (LAPIC/IOAPIC, MSI/MSI-X, CMOS RTC, 4-level paging, SMP)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "hal/hal.h"
#include "../../common/acpi.h"
#include "../../common/boot_mods.h"
#include "../../common/rtc.h"

extern "C" {

void hal_gdt_flush(uint64_t gdt_ptr_addr);
[[noreturn]] void hal_enter_user_mode_asm(uint64_t entry, uint64_t user_sp, uint64_t arg0);
[[noreturn]] void hal_resume_user_frame_asm(const void* tf, uint64_t kstack_top);
void hal_irq0_entry();
void hal_irq1_entry();
void hal_irq2_entry();
void hal_irq3_entry();
void hal_irq4_entry();
void hal_irq5_entry();
void hal_irq6_entry();
void hal_irq7_entry();
void hal_irq8_entry();
void hal_irq9_entry();
void hal_irq10_entry();
void hal_irq11_entry();
void hal_irq12_entry();
void hal_irq13_entry();
void hal_irq14_entry();
void hal_irq15_entry();
void hal_irq16_entry();
void hal_irq17_entry();
void hal_irq18_entry();
void hal_irq19_entry();
void hal_irq20_entry();
void hal_irq21_entry();
void hal_irq22_entry();
void hal_irq23_entry();
void hal_ipi_entry();
void hal_lapic_timer_entry();
void hal_spurious_entry();
void hal_int80_entry();
void hal_syscall_entry();
void hal_exc_gp_entry();
void hal_exc_pf_entry();
void hal_exc_err_entry();
void hal_exc_default_entry();
extern uint8_t hal_ap_trampoline_start[];
extern uint8_t hal_ap_trampoline_end[];
}

namespace {

using EfiStatus = uint64_t;
using EfiHandle = void*;

struct EfiTableHeader {
    uint64_t signature;
    uint32_t revision, header_size, crc32, reserved;
};

struct EfiBootServices {
    EfiTableHeader hdr;
    void *raise_tpl, *restore_tpl, *allocate_pages, *free_pages;
    EfiStatus (*get_memory_map)(uint64_t*, void*, uint64_t*, uint64_t*, uint32_t*);
    void *allocate_pool, *free_pool, *create_event, *set_timer, *wait_for_event;
    void *signal_event, *close_event, *check_event, *install_protocol_interface;
    void *reinstall_protocol_interface, *uninstall_protocol_interface, *handle_protocol;
    void *reserved, *register_protocol_notify, *locate_handle, *locate_device_path;
    void *install_configuration_table, *load_image, *start_image, *exit, *unload_image;
    EfiStatus (*exit_boot_services)(EfiHandle, uint64_t);
    void *get_next_monotonic_count, *stall, *set_watchdog_timer;
    void *connect_controller, *disconnect_controller;
    void *open_protocol, *close_protocol, *open_protocol_info;
    void *protocols_per_handle, *locate_handle_buffer;
    EfiStatus (*locate_protocol)(const void* guid, void* registration, void** iface);
};

struct EfiGopModeInfo {
    uint32_t version, horizontal_res, vertical_res, pixel_format;
    uint32_t red_mask, green_mask, blue_mask, reserved_mask;
    uint32_t pixels_per_scan_line;
};

struct EfiGopMode {
    uint32_t max_mode, mode;
    EfiGopModeInfo* info;
    uint64_t size_of_info;
    uint64_t fb_base;
    uint64_t fb_size;
};

struct EfiGop {
    void *query_mode, *set_mode, *blt;
    EfiGopMode* mode;
};

struct EfiGuid {
    uint32_t d1;
    uint16_t d2;
    uint16_t d3;
    uint8_t  d4[8];
};

struct EfiConfigurationTable {
    EfiGuid vendor_guid;
    void*   vendor_table;
};

struct EfiSystemTable {
    EfiTableHeader hdr;
    uint16_t* firmware_vendor;
    uint32_t firmware_revision;
    EfiHandle console_in_handle; void* con_in;
    EfiHandle console_out_handle; void* con_out;
    EfiHandle std_err_handle; void* std_err;
    void* runtime_services;
    EfiBootServices* boot_services;
    uint64_t number_of_table_entries;
    void* configuration_table;
};

struct EfiMemoryDescriptor {
    uint32_t type, pad;
    uint64_t physical_start, virtual_start, number_of_pages, attribute;
};

constexpr uint16_t kCom1 = 0x3F8;
constexpr uint16_t kPic1Cmd = 0x20, kPic1Data = 0x21;
constexpr uint16_t kPic2Cmd = 0xA0, kPic2Data = 0xA1;
constexpr uint16_t kPitCh0 = 0x40, kPitCmd = 0x43;
constexpr uint64_t kPitBaseHz = 1'193'182ULL;

constexpr uint64_t kUserVirtBase = 0x0000001000000000ULL; // PML4[0], PDPT[64] (64 GiB)
constexpr size_t   kUserVirtSize = 1024ULL * 1024 * 1024;  // 1 GiB per-process user VA space (dynamic PTs)
constexpr size_t   kFbApertureSize = 32 * 1024 * 1024;     // 32 MiB high-res GOP/VRAM aperture in PDPT[65]
constexpr size_t   kMaxAspaces = 24;

hal::MemRegion g_mem_regions[hal::kMaxMemRegions];
uint32_t g_mem_region_count = 0;
hal::BootModule g_boot_modules[hal::kMaxBootModules];

inline void outb(uint16_t port, uint8_t val) { asm volatile("outb %0, %1" : : "a"(val), "Nd"(port)); }
inline uint8_t inb(uint16_t port) { uint8_t v; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
inline void outw(uint16_t port, uint16_t val) { asm volatile("outw %0, %1" : : "a"(val), "Nd"(port)); }
inline void io_wait() { outb(0x80, 0); }

uint64_t g_acpi_lapic_addr = 0;
uint64_t g_ioapic_base = 0;
uint64_t g_pcie_ecam_base = 0;
uint8_t  g_pcie_ecam_end_bus = 0;
uint32_t g_acpi_cpu_count = 0;
uint8_t  g_acpi_cpu_apic_ids[hal::kMaxCpus]{};
uint32_t g_irq_to_gsi[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
bool     g_irq_level_low[16]{};
bool     g_use_ioapic = false;

inline void ioapic_w32(uint32_t reg, uint32_t val) {
    *reinterpret_cast<volatile uint32_t*>(g_ioapic_base + 0x00) = reg;
    *reinterpret_cast<volatile uint32_t*>(g_ioapic_base + 0x10) = val;
}

void ioapic_set_redir(uint32_t gsi, uint8_t vector, bool masked, bool level_low) {
    if (g_ioapic_base == 0 || gsi >= 24) return;
    uint32_t lo = vector;
    if (level_low) lo |= (1u << 13) | (1u << 15); // Active-low | Level-triggered
    if (masked)    lo |= (1u << 16);              // Mask bit
    ioapic_w32(0x10u + gsi * 2u + 1u, 0u);        // Destination LAPIC ID 0
    ioapic_w32(0x10u + gsi * 2u, lo);
}

hal::AcpiInfo g_acpi{};
hal::HpetState g_hpet{};

// Patched by bzImage packager: [0]="KRNLBZ64" magic, [1]=bss_start, [2]=bss_end, [3]=image_end
extern "C" volatile uint64_t g_bz_meta[4] = {
    0x4B524E4C425A3634ULL, 0ULL, 0ULL, 0ULL,
};

void init_acpi_from_rsdp(uint64_t rsdp_pa) {
    if (rsdp_pa == 0) return;
    if (!hal::acpi_parse_tables(rsdp_pa, 0x1000000000ULL, g_acpi)) return;
    g_acpi_lapic_addr   = g_acpi.lapic_base;
    g_ioapic_base       = g_acpi.ioapic_base;
    g_pcie_ecam_base    = g_acpi.ecam_base;
    g_pcie_ecam_end_bus = g_acpi.ecam_end_bus;
    g_acpi_cpu_count    = g_acpi.cpu_count;
    for (uint32_t i = 0; i < g_acpi.cpu_count && i < hal::kMaxCpus; ++i) {
        g_acpi_cpu_apic_ids[i] = g_acpi.apic_ids[i];
    }
    for (uint32_t irq = 0; irq < 16u; ++irq) {
        g_irq_to_gsi[irq]    = g_acpi.iso_gsi[irq];
        g_irq_level_low[irq] = ((g_acpi.iso_flags[irq] & 0x0Cu) == 0x0Cu);
    }
}

void probe_acpi_madt(EfiSystemTable* st) {
    if (!st || !st->configuration_table || st->number_of_table_entries == 0) return;
    static constexpr EfiGuid kAcpi20Guid = {
        0x8868e871u, 0xe4f1u, 0x11d3u, {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}
    };
    static constexpr EfiGuid kAcpi10Guid = {
        0xeb9d2d30u, 0x2d88u, 0x11d3u, {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}
    };
    auto guid_eq = [](const EfiGuid& a, const EfiGuid& b) -> bool {
        if (a.d1 != b.d1 || a.d2 != b.d2 || a.d3 != b.d3) return false;
        for (int i = 0; i < 8; ++i) if (a.d4[i] != b.d4[i]) return false;
        return true;
    };
    const auto* tbls = reinterpret_cast<const EfiConfigurationTable*>(st->configuration_table);
    uint64_t rsdp_pa = 0;
    for (uint64_t i = 0; i < st->number_of_table_entries; ++i) {
        if (guid_eq(tbls[i].vendor_guid, kAcpi20Guid)) {
            rsdp_pa = reinterpret_cast<uint64_t>(tbls[i].vendor_table);
            break;
        }
        if (rsdp_pa == 0 && guid_eq(tbls[i].vendor_guid, kAcpi10Guid)) {
            rsdp_pa = reinterpret_cast<uint64_t>(tbls[i].vendor_table);
        }
    }
    init_acpi_from_rsdp(rsdp_pa);
}

void init_ioapic() {
    if (g_ioapic_base == 0) return;
    // Mask legacy 8259A PIC completely and route hardware IRQs via ACPI IOAPIC.
    outb(kPic1Data, 0xFF);
    outb(kPic2Data, 0xFF);
    for (uint32_t g = 0; g < 24; ++g) {
        ioapic_set_redir(g, static_cast<uint8_t>(0x20u + g), true, false);
    }
    // Unmask PIT timer IRQ 0 (mapped through MADT ISO, typically GSI 2 -> vector 0x20).
    ioapic_set_redir(g_irq_to_gsi[0], 0x20, false, false);
    g_use_ioapic = true;
}

bool irq_enable(hal::IrqId irq) {
    if (g_use_ioapic) {
        if (irq >= 24u) return false;
        const uint32_t gsi = (irq < 16u) ? g_irq_to_gsi[irq] : irq;
        const bool level_low = (irq >= 16u)
            ? true
            : (g_irq_level_low[irq] || (irq >= 9u && irq <= 11u));
        ioapic_set_redir(gsi, static_cast<uint8_t>(0x20u + irq), false, level_low);
        return true;
    }
    if (irq >= 16u) return false;
    if (irq < 8) {
        outb(kPic1Data, static_cast<uint8_t>(inb(kPic1Data) & ~(1u << irq)));
    } else {
        outb(kPic1Data, static_cast<uint8_t>(inb(kPic1Data) & ~(1u << 2)));
        outb(kPic2Data, static_cast<uint8_t>(inb(kPic2Data) & ~(1u << (irq - 8))));
    }
    return true;
}

bool g_has_com1 = true;

void serial_init() {
    outb(kCom1 + 7, 0xA5);
    g_has_com1 = (inb(kCom1 + 7) == 0xA5);
    if (!g_has_com1) return;
    outb(kCom1 + 1, 0x00); outb(kCom1 + 3, 0x80);
    outb(kCom1 + 0, 0x01); outb(kCom1 + 1, 0x00);
    outb(kCom1 + 3, 0x03); outb(kCom1 + 2, 0xC7); outb(kCom1 + 4, 0x0B);
}

void serial_putc_raw(char c) {
    if (!g_has_com1) return;
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if ((inb(kCom1 + 5) & 0x20) != 0) break;
    }
    outb(kCom1, static_cast<uint8_t>(c));
}

void early_fb_putc(char c);

void console_putc(char c) {
    if (c == '\n') serial_putc_raw('\r');
    serial_putc_raw(c);
    if (!g_has_com1) early_fb_putc(c);
}

uint8_t g_console_lock = 0;

void console_write(const char* str, size_t len) {
    while (__atomic_test_and_set(&g_console_lock, __ATOMIC_ACQUIRE)) {
        asm volatile("pause");
    }
    for (size_t i = 0; i < len; ++i) console_putc(str[i]);
    __atomic_clear(&g_console_lock, __ATOMIC_RELEASE);
}

struct [[gnu::packed]] DescriptorPtr64 { uint16_t limit; uint64_t base; };
struct [[gnu::packed]] DescriptorPtr32 { uint16_t limit; uint32_t base; };
struct [[gnu::packed]] Tss64 {
    uint32_t reserved0; uint64_t rsp0, rsp1, rsp2, reserved1, ist[7], reserved2;
    uint16_t reserved3, iomap_base;
    uint8_t  iomap[8193];
};

uint64_t g_gdt[5 + 2 * hal::kMaxCpus];
Tss64 g_tss[hal::kMaxCpus]{};
bool g_tss_io_open[hal::kMaxCpus]{};
DescriptorPtr64 g_gdt_ptr{};
alignas(16) uint8_t g_trap_stack[hal::kMaxCpus][16384];
alignas(16) uint8_t g_ap_boot_stack[hal::kMaxCpus][16384];

void tss_set_io_bitmap(uint32_t cpu, bool allow) {
    if (cpu >= hal::kMaxCpus || allow == g_tss_io_open[cpu]) return;
    g_tss_io_open[cpu] = allow;
    g_tss[cpu].iomap_base = allow
        ? static_cast<uint16_t>(__builtin_offsetof(Tss64, iomap))
        : static_cast<uint16_t>(sizeof(Tss64));
}

void write_tss_desc(size_t idx, const Tss64& tss) {
    const uint64_t base = reinterpret_cast<uint64_t>(&tss), limit = sizeof(Tss64) - 1;
    g_gdt[idx] = (limit & 0xFFFFULL) | ((base & 0xFFFFFFULL) << 16) |
                 (0x89ULL << 40) | (((limit >> 16) & 0xFULL) << 48) | (((base >> 24) & 0xFFULL) << 56);
    g_gdt[idx + 1] = (base >> 32) & 0xFFFFFFFFULL;
}

void init_gdt_and_tss() {
    g_gdt[0] = 0x0000000000000000ULL;
    g_gdt[1] = 0x00AF9A000000FFFFULL;
    g_gdt[2] = 0x00CF92000000FFFFULL;
    g_gdt[3] = 0x00CFF2000000FFFFULL;
    g_gdt[4] = 0x00AFFA000000FFFFULL;

    for (uint32_t c = 0; c < hal::kMaxCpus; ++c) {
        g_tss[c].rsp0 = reinterpret_cast<uint64_t>(&g_trap_stack[c][sizeof(g_trap_stack[c])]);
        // Pre-initialize the allowed I/O bitmap once and toggle iomap_base in O(1).
        for (size_t i = 0; i < 8192; ++i) g_tss[c].iomap[i] = 0x00u;
        g_tss[c].iomap[8192] = 0xFFu;
        auto deny = [&](uint16_t port) { g_tss[c].iomap[port >> 3] |= static_cast<uint8_t>(1u << (port & 7u)); };
        for (uint16_t p = 0x20; p <= 0x21; ++p) deny(p);
        for (uint16_t p = 0x40; p <= 0x43; ++p) deny(p);
        for (uint16_t p = 0x70; p <= 0x71; ++p) deny(p);
        for (uint16_t p = 0xA0; p <= 0xA1; ++p) deny(p);
        for (uint16_t p = 0xCF8; p <= 0xCFF; ++p) deny(p);
        g_tss[c].iomap_base = static_cast<uint16_t>(sizeof(Tss64));
        g_tss_io_open[c] = false;
        write_tss_desc(5u + c * 2u, g_tss[c]); // selector 0x28 + c*0x10
    }

    g_gdt_ptr.limit = sizeof(g_gdt) - 1;
    g_gdt_ptr.base = reinterpret_cast<uint64_t>(&g_gdt[0]);
    hal_gdt_flush(reinterpret_cast<uint64_t>(&g_gdt_ptr));
    asm volatile("ltr %%ax" : : "a"(static_cast<uint16_t>(0x28)));
}

alignas(4096) uint64_t g_kern_pml4[512];
alignas(4096) uint64_t g_kern_pdpt[512];
alignas(4096) uint64_t g_kern_pd[4][512];

alignas(4096) uint64_t g_aspace_pml4[kMaxAspaces][512];
alignas(4096) uint64_t g_aspace_pdpt[kMaxAspaces][512];
alignas(4096) uint64_t g_aspace_pd[kMaxAspaces][512];
alignas(4096) uint64_t g_aspace_pt[kMaxAspaces][512];
const hal::KernelCallbacks* g_callbacks = nullptr;

// Dynamic page tables for PD[1..511] and PDPT[65] (FB aperture) are allocated on demand from PMM.
uint8_t g_aspace_used[kMaxAspaces];
uint8_t g_aspace_io_allowed[kMaxAspaces];
uint8_t g_pcid_dirty[kMaxAspaces];
hal::AspaceId g_loaded_aspace[hal::kMaxCpus] = {
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
};
bool g_nxe_enabled = false;
bool g_pcid_enabled = false;
uint64_t g_bsp_cr4 = 0;
hal::PhysAddr g_kernel_identity_limit = 0x100000000ULL; // 4 GiB default, 64 GiB if 1 GiB pages supported

void init_paging() {
    constexpr uint64_t kPresent = 1ULL << 0;
    constexpr uint64_t kRw      = 1ULL << 1;
    constexpr uint64_t kPcd     = 1ULL << 4;
    constexpr uint64_t kPs2M    = 1ULL << 7;
    constexpr uint64_t kGlobal  = 1ULL << 8;

    // Cache IA32_EFER.NXE once instead of running rdmsr on every aspace_map_page.
    uint32_t efer_lo = 0, efer_hi = 0;
    asm volatile("rdmsr" : "=a"(efer_lo), "=d"(efer_hi) : "c"(0xC0000080u));
    g_nxe_enabled = (efer_lo & (1u << 11)) != 0;

    // Probe CPUID.01H for PCID (ECX[17]) and CPUID.80000001H for 1 GiB pages (EDX[26]).
    uint32_t eax = 1, ebx = 0, ecx = 0, edx = 0;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    const bool has_pcid = (ecx & (1u << 17)) != 0;
    uint32_t eeax = 0x80000000u, eebx = 0, eecx = 0, eedx = 0;
    asm volatile("cpuid" : "+a"(eeax), "=b"(eebx), "=c"(eecx), "=d"(eedx));
    bool has_1g = false;
    if (eeax >= 0x80000001u) {
        eeax = 0x80000001u; eebx = eecx = eedx = 0;
        asm volatile("cpuid" : "+a"(eeax), "=b"(eebx), "=c"(eecx), "=d"(eedx));
        has_1g = (eedx & (1u << 26)) != 0;
    }

    g_kern_pml4[0] = reinterpret_cast<uint64_t>(&g_kern_pdpt[0]) | kPresent | kRw;
    for (uint64_t g = 0; g < 4; ++g) {
        g_kern_pdpt[g] = reinterpret_cast<uint64_t>(&g_kern_pd[g][0]) | kPresent | kRw;
        for (uint64_t i = 0; i < 512; ++i) {
            g_kern_pd[g][i] = ((g << 30) | (i << 21)) | kPresent | kRw | kPs2M | kGlobal;
        }
    }
    // Identity-map [4 GiB, 64 GiB) via 1 GiB global pages for >4 GiB RAM, ACPI, and PCIe64/GOP BARs.
    if (has_1g) {
        for (uint64_t g = 4; g < 64; ++g) {
            g_kern_pdpt[g] = (g << 30) | kPresent | kRw | kPs2M | kGlobal;
        }
        g_kernel_identity_limit = 0x1000000000ULL; // 64 GiB
    }
    // Mark Local APIC (0xFEE00000), IOAPIC (0xFEC00000), HPET, and PCIe ECAM (<4 GiB) uncacheable (PCD).
    g_kern_pd[3][(0xFEE00000ULL - 0xC0000000ULL) >> 21] |= kPcd;
    g_kern_pd[3][(0xFEC00000ULL - 0xC0000000ULL) >> 21] |= kPcd;
    if (g_acpi.hpet_base != 0) {
        if (g_acpi.hpet_base < 0x100000000ULL) {
            g_kern_pd[g_acpi.hpet_base >> 30][(g_acpi.hpet_base >> 21) & 511u] |= kPcd;
        } else if (g_acpi.hpet_base < g_kernel_identity_limit) {
            g_kern_pdpt[g_acpi.hpet_base >> 30] |= kPcd;
        }
    }
    if (g_pcie_ecam_base != 0 && g_pcie_ecam_base < 0x100000000ULL) {
        for (uint64_t b = 0; b < 8; ++b) {
            const uint64_t a = g_pcie_ecam_base + (b << 21);
            if (a < 0x100000000ULL) g_kern_pd[a >> 30][(a >> 21) & 511u] |= kPcd;
        }
    }
    asm volatile("mov %0, %%cr3" : : "r"(reinterpret_cast<uint64_t>(&g_kern_pml4[0])) : "memory");
    uint64_t cr0 = 0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~((1ULL << 2) | (1ULL << 3)); // clear EM, TS
    cr0 |= (1ULL << 16) | (1ULL << 5) | (1ULL << 1); // CR0.WP | CR0.NE | CR0.MP
    asm volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
    uint64_t cr4 = 0;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ULL << 7) | (1ULL << 9) | (1ULL << 10); // CR4.PGE | OSFXSR | OSXMMEXCPT
    if (has_pcid) {
        cr4 |= (1ULL << 17); // CR4.PCIDE (zero-flush CR3 switch via PCID + NOFLUSH bit 63)
        g_pcid_enabled = true;
    }
    uint32_t max_leaf = 0, lb = 0, lc = 0, ld = 0;
    asm volatile("cpuid" : "+a"(max_leaf), "=b"(lb), "=c"(lc), "=d"(ld));
    if (max_leaf >= 7u) {
        uint32_t a7 = 7u, b7 = 0, c7 = 0, d7 = 0;
        asm volatile("cpuid" : "+a"(a7), "=b"(b7), "+c"(c7), "+d"(d7));
        if (b7 & (1u << 7))  cr4 |= (1ULL << 20); // CR4.SMEP
        if (b7 & (1u << 20)) cr4 |= (1ULL << 21); // CR4.SMAP
    }
    g_bsp_cr4 = cr4;
    asm volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
    asm volatile("fninit" ::: "memory");
    g_loaded_aspace[0] = 0;
}

hal::AspaceId aspace_create() {
    size_t slot = kMaxAspaces;
    for (size_t i = 0; i < kMaxAspaces; ++i) {
        if (!__atomic_test_and_set(&g_aspace_used[i], __ATOMIC_ACQUIRE)) { slot = i; break; }
    }
    if (slot == kMaxAspaces) return hal::kInvalidAspace;
    constexpr uint64_t kPresent = 1ULL << 0;
    constexpr uint64_t kRw      = 1ULL << 1;
    constexpr uint64_t kUser    = 1ULL << 2;

    for (size_t i = 0; i < 512; ++i) {
        g_aspace_pml4[slot][i] = 0;
        g_aspace_pdpt[slot][i] = g_kern_pdpt[i]; // PDPT[0..3] remain Ring-0 only (U=0)
        g_aspace_pd[slot][i] = 0;
        g_aspace_pt[slot][i] = 0;
    }
    // PML4[0] has U=1 so Ring 3 can walk to PDPT[64] (0x1000000000), while PDPT[0..3] stay U=0.
    g_aspace_pml4[slot][0] = reinterpret_cast<uint64_t>(&g_aspace_pdpt[slot][0]) | kPresent | kRw | kUser;
    g_aspace_pdpt[slot][64] = reinterpret_cast<uint64_t>(&g_aspace_pd[slot][0]) | kPresent | kRw | kUser;
    g_aspace_pd[slot][0] = reinterpret_cast<uint64_t>(&g_aspace_pt[slot][0]) | kPresent | kRw | kUser;
    g_pcid_dirty[slot] = 1;
    g_aspace_io_allowed[slot] = 0;
    return static_cast<hal::AspaceId>(slot + 1);
}

hal::CpuId current_cpu_id();

void aspace_destroy(hal::AspaceId aspace) {
    if (aspace == 0 || aspace > kMaxAspaces) return;
    const size_t slot = aspace - 1;
    const uint32_t cpu = current_cpu_id();
    if (g_loaded_aspace[cpu] == aspace) {
        g_loaded_aspace[cpu] = 0;
        asm volatile("mov %0, %%cr3" : : "r"(reinterpret_cast<uint64_t>(&g_kern_pml4[0])) : "memory");
    }
    for (size_t i = 0; i < 512; ++i) g_aspace_pt[slot][i] = 0;
    // Reclaim all dynamically allocated PT pages in PD[1..511] (1 GiB user window)
    for (size_t d = 1; d < 512; ++d) {
        const uint64_t pde = g_aspace_pd[slot][d];
        if ((pde & 1ULL) != 0) {
            const uint64_t pt_pa = pde & 0x000FFFFFFFFFF000ULL;
            g_aspace_pd[slot][d] = 0;
            if (g_callbacks && g_callbacks->free_pt_page) {
                g_callbacks->free_pt_page(static_cast<hal::PhysAddr>(pt_pa));
            }
        }
    }
    // Reclaim dynamically allocated PD + PTs in PDPT[65] (high-res FB aperture)
    const uint64_t fb_pdpte = g_aspace_pdpt[slot][65];
    if ((fb_pdpte & 1ULL) != 0) {
        const uint64_t pd_pa = fb_pdpte & 0x000FFFFFFFFFF000ULL;
        auto* fb_pd = reinterpret_cast<uint64_t*>(pd_pa);
        for (size_t d = 0; d < 512; ++d) {
            if ((fb_pd[d] & 1ULL) != 0) {
                const uint64_t pt_pa = fb_pd[d] & 0x000FFFFFFFFFF000ULL;
                fb_pd[d] = 0;
                if (g_callbacks && g_callbacks->free_pt_page) {
                    g_callbacks->free_pt_page(static_cast<hal::PhysAddr>(pt_pa));
                }
            }
        }
        g_aspace_pdpt[slot][65] = 0;
        if (g_callbacks && g_callbacks->free_pt_page) {
            g_callbacks->free_pt_page(static_cast<hal::PhysAddr>(pd_pa));
        }
    }
    g_pcid_dirty[slot] = 1;
    g_aspace_io_allowed[slot] = 0;
    if (g_loaded_aspace[0] == aspace) g_loaded_aspace[0] = 0xFFFFFFFFu;
    for (uint32_t c = 0; c < hal::kMaxCpus; ++c) {
        if (g_loaded_aspace[c] == aspace) g_loaded_aspace[c] = 0xFFFFFFFFu;
    }
    __atomic_clear(&g_aspace_used[slot], __ATOMIC_RELEASE);
}

uint64_t* walk_or_alloc_pte(size_t slot, hal::VirtAddr va, bool allocate) {
    const uint64_t off = static_cast<uint64_t>(va - kUserVirtBase);
    const size_t pdpt_off = static_cast<size_t>(off >> 30); // 0 = PDPT[64] (1 GiB), 1 = PDPT[65] (FB)
    const size_t pd_idx   = static_cast<size_t>((off >> 21) & 0x1FFu);
    const size_t pt_idx   = static_cast<size_t>((off >> 12) & 0x1FFu);

    uint64_t* pd = nullptr;
    if (pdpt_off == 0) {
        pd = &g_aspace_pd[slot][0];
    } else if (pdpt_off == 1) {
        uint64_t& pdpte = g_aspace_pdpt[slot][65];
        if ((pdpte & 1ULL) == 0) {
            if (!allocate || !g_callbacks || !g_callbacks->alloc_pt_page) return nullptr;
            const hal::PhysAddr pd_pa = g_callbacks->alloc_pt_page();
            if (pd_pa == 0) return nullptr;
            auto* p = reinterpret_cast<uint64_t*>(pd_pa);
            for (size_t i = 0; i < 512; ++i) p[i] = 0;
            pdpte = static_cast<uint64_t>(pd_pa) | 0x7ULL; // Present | RW | User
        }
        pd = reinterpret_cast<uint64_t*>(pdpte & 0x000FFFFFFFFFF000ULL);
    } else {
        return nullptr;
    }

    if (pdpt_off == 0 && pd_idx == 0) {
        return &g_aspace_pt[slot][pt_idx];
    }
    uint64_t& pde = pd[pd_idx];
    if ((pde & 1ULL) == 0) {
        if (!allocate || !g_callbacks || !g_callbacks->alloc_pt_page) return nullptr;
        const hal::PhysAddr pt_pa = g_callbacks->alloc_pt_page();
        if (pt_pa == 0) return nullptr;
        auto* p = reinterpret_cast<uint64_t*>(pt_pa);
        for (size_t i = 0; i < 512; ++i) p[i] = 0;
        pde = static_cast<uint64_t>(pt_pa) | 0x7ULL; // Present | RW | User
    }
    auto* pt = reinterpret_cast<uint64_t*>(pde & 0x000FFFFFFFFFF000ULL);
    return &pt[pt_idx];
}

bool aspace_query_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr* out_pa, uint32_t* out_flags) {
    if (aspace == 0 || aspace > kMaxAspaces) return false;
    if ((va & 0xFFF) != 0) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize + kFbApertureSize) return false;
    const uint64_t* pte_ptr = walk_or_alloc_pte(aspace - 1, va, false);
    if (!pte_ptr || (*pte_ptr & 1ULL) == 0) return false;
    const uint64_t pte = *pte_ptr;
    if (out_pa) *out_pa = static_cast<hal::PhysAddr>(pte & 0x000FFFFFFFFFF000ULL);
    if (out_flags) {
        uint32_t f = hal::kMapRead;
        if (pte & (1ULL << 1)) f |= hal::kMapWrite;
        if (pte & (1ULL << 4)) f |= hal::kMapDevice;
        if ((pte & (1ULL << 63)) == 0) f |= hal::kMapExec;
        *out_flags = f;
    }
    return true;
}

bool aspace_map_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr pa, uint32_t flags) {
    if (aspace == 0 || aspace > kMaxAspaces) return false;
    if ((va & 0xFFF) != 0 || (pa & 0xFFF) != 0) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize + kFbApertureSize) return false;

    const size_t slot = aspace - 1;
    const uint32_t cpu = current_cpu_id();
    uint64_t* pt_entry = walk_or_alloc_pte(slot, va, flags != 0);
    if (!pt_entry) {
        return (flags == 0); // Unmapping a non-existent PT entry is a no-op
    }
    if (flags == 0) {
        *pt_entry = 0;
        if (g_pcid_enabled) g_pcid_dirty[slot] = 1;
        if (g_loaded_aspace[cpu] == aspace) {
            asm volatile("invlpg (%0)" : : "r"(va) : "memory");
        }
        return true;
    }

    uint64_t pte = pa | (1ULL << 0) | (1ULL << 2); // Present | User
    if (flags & hal::kMapWrite) pte |= (1ULL << 1);
    if (flags & hal::kMapDevice) pte |= (1ULL << 4); // PCD
    if ((flags & hal::kMapExec) == 0 && g_nxe_enabled) {
        pte |= (1ULL << 63);
    }

    *pt_entry = pte;
    if (g_pcid_enabled) g_pcid_dirty[slot] = 1;
    if (g_loaded_aspace[cpu] == aspace) {
        asm volatile("invlpg (%0)" : : "r"(va) : "memory");
    }
    return true;
}

void aspace_switch(hal::AspaceId aspace) {
    const uint32_t cpu = current_cpu_id();
    if (g_loaded_aspace[cpu] == aspace) return;
    g_loaded_aspace[cpu] = aspace;
    uint64_t cr3 = reinterpret_cast<uint64_t>(&g_kern_pml4[0]);
    if (aspace > 0 && aspace <= kMaxAspaces) {
        const size_t slot = aspace - 1;
        cr3 = reinterpret_cast<uint64_t>(&g_aspace_pml4[slot][0]);
        if (g_pcid_enabled && cpu == 0) {
            cr3 |= static_cast<uint64_t>(aspace);
            if (!g_pcid_dirty[slot]) {
                cr3 |= (1ULL << 63); // NOFLUSH: keep cached TLB entries for this PCID
            } else {
                g_pcid_dirty[slot] = 0;
            }
        }
    }
    asm volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

inline void fast_copy(void* dst, const void* src, size_t len) {
    using u64_u = uint64_t __attribute__((aligned(1), may_alias));
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    while (len >= 8) {
        *reinterpret_cast<u64_u*>(d) = *reinterpret_cast<const u64_u*>(s);
        d += 8;
        s += 8;
        len -= 8;
    }
    while (len-- > 0) *d++ = *s++;
}

inline void fast_zero(void* dst, size_t len) {
    using u64_u = uint64_t __attribute__((aligned(1), may_alias));
    auto* d = static_cast<uint8_t*>(dst);
    while (len >= 8) {
        *reinterpret_cast<u64_u*>(d) = 0;
        d += 8;
        len -= 8;
    }
    while (len-- > 0) *d++ = 0;
}

void phys_write(hal::PhysAddr pa, const void* src, size_t len) {
    fast_copy(reinterpret_cast<void*>(static_cast<uintptr_t>(pa)), src, len);
}

void phys_zero(hal::PhysAddr pa, size_t len) {
    fast_zero(reinterpret_cast<void*>(static_cast<uintptr_t>(pa)), len);
}

struct [[gnu::packed]] IdtEntry64 {
    uint16_t offset_low, selector;
    uint8_t  ist, type_attr;
    uint16_t offset_mid;
    uint32_t offset_high, zero;
};

IdtEntry64 g_idt[256];
DescriptorPtr64 g_idt_ptr{};

void set_idt_gate(uint8_t vec, void (*handler)(), uint8_t type_attr) {
    const uint64_t addr = reinterpret_cast<uint64_t>(handler);
    g_idt[vec].offset_low  = static_cast<uint16_t>(addr & 0xFFFF);
    g_idt[vec].selector    = 0x08;
    g_idt[vec].ist         = 0;
    g_idt[vec].type_attr   = type_attr;
    g_idt[vec].offset_mid  = static_cast<uint16_t>((addr >> 16) & 0xFFFF);
    g_idt[vec].offset_high = static_cast<uint32_t>((addr >> 32) & 0xFFFFFFFF);
    g_idt[vec].zero        = 0;
}

void init_idt_and_pic() {
    for (uint16_t i = 0; i < 32; ++i) set_idt_gate(static_cast<uint8_t>(i), hal_exc_default_entry, 0x8E);
    set_idt_gate(8,  hal_exc_err_entry, 0x8E);
    set_idt_gate(10, hal_exc_err_entry, 0x8E);
    set_idt_gate(11, hal_exc_err_entry, 0x8E);
    set_idt_gate(12, hal_exc_err_entry, 0x8E);
    set_idt_gate(13, hal_exc_gp_entry, 0x8E);
    set_idt_gate(14, hal_exc_pf_entry, 0x8E);
    set_idt_gate(17, hal_exc_err_entry, 0x8E);
    set_idt_gate(21, hal_exc_err_entry, 0x8E);
    void (*const irq_entries[24])() = {
        hal_irq0_entry, hal_irq1_entry, hal_irq2_entry, hal_irq3_entry,
        hal_irq4_entry, hal_irq5_entry, hal_irq6_entry, hal_irq7_entry,
        hal_irq8_entry, hal_irq9_entry, hal_irq10_entry, hal_irq11_entry,
        hal_irq12_entry, hal_irq13_entry, hal_irq14_entry, hal_irq15_entry,
        hal_irq16_entry, hal_irq17_entry, hal_irq18_entry, hal_irq19_entry,
        hal_irq20_entry, hal_irq21_entry, hal_irq22_entry, hal_irq23_entry,
    };
    for (uint8_t i = 0; i < 24; ++i) set_idt_gate(static_cast<uint8_t>(0x20 + i), irq_entries[i], 0x8E);
    set_idt_gate(0x80, hal_int80_entry, 0xEE);
    set_idt_gate(0xF0, hal_ipi_entry, 0x8E);
    set_idt_gate(0xF1, hal_lapic_timer_entry, 0x8E);
    set_idt_gate(0xFF, hal_spurious_entry, 0x8E);

    g_idt_ptr.limit = sizeof(g_idt) - 1;
    g_idt_ptr.base = reinterpret_cast<uint64_t>(&g_idt[0]);
    asm volatile("lidt %0" : : "m"(g_idt_ptr));

    outb(kPic1Cmd, 0x11); io_wait();
    outb(kPic2Cmd, 0x11); io_wait();
    outb(kPic1Data, 0x20); io_wait();
    outb(kPic2Data, 0x28); io_wait();
    outb(kPic1Data, 0x04); io_wait();
    outb(kPic2Data, 0x02); io_wait();
    outb(kPic1Data, 0x01); io_wait();
    outb(kPic2Data, 0x01); io_wait();
    outb(kPic1Data, 0xFE);
    outb(kPic2Data, 0xFF);
}

uint64_t g_lapic_base = 0;

inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo = 0, hi = 0;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

inline void wrmsr(uint32_t msr, uint64_t val) {
    asm volatile("wrmsr" : : "c"(msr), "a"(static_cast<uint32_t>(val)), "d"(static_cast<uint32_t>(val >> 32)));
}

inline uint32_t lapic_r32(uint32_t off) {
    return *reinterpret_cast<const volatile uint32_t*>(static_cast<uintptr_t>(g_lapic_base + off));
}

inline void lapic_w32(uint32_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(g_lapic_base + off)) = val;
    (void)lapic_r32(0x020); // read-back to flush write buffer
}

inline void lapic_eoi() {
    if (g_lapic_base != 0) {
        *reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(g_lapic_base + 0x0B0)) = 0;
    }
}

void init_lapic() {
    uint64_t apic_msr = rdmsr(0x1Bu); // IA32_APIC_BASE
    apic_msr |= (1ULL << 11);         // APIC Global Enable
    wrmsr(0x1Bu, apic_msr);
    g_lapic_base = apic_msr & ~0xFFFULL;
    lapic_w32(0x080, 0);              // TPR = 0 (accept all priorities)
    lapic_w32(0x0F0, 0x1FFu);         // SVR: APIC Software Enable | spurious vector 0xFF
}

uint32_t cpu_to_apic_id(hal::CpuId cpu) {
    if (g_acpi_cpu_count > 0 && cpu < g_acpi_cpu_count) {
        return g_acpi_cpu_apic_ids[cpu];
    }
    return cpu;
}

struct alignas(64) CpuLocal {
    uint32_t cpu_id;           // %gs:0
    uint32_t pad;              // %gs:4
    uint64_t kstack_top;       // %gs:8  (kernel trap stack top for this CPU)
    uint64_t user_rsp_scratch; // %gs:16 (temporary user RSP save on syscall entry)
};

static_assert(__builtin_offsetof(CpuLocal, cpu_id) == 0, "CpuLocal::cpu_id offset");
static_assert(__builtin_offsetof(CpuLocal, kstack_top) == 8, "CpuLocal::kstack_top offset");
static_assert(__builtin_offsetof(CpuLocal, user_rsp_scratch) == 16, "CpuLocal::user_rsp_scratch offset");

CpuLocal g_cpu_local[hal::kMaxCpus]{};
bool g_gs_base_ready = false;

void init_cpu_gs(uint32_t cpu) {
    if (cpu >= hal::kMaxCpus) return;
    g_cpu_local[cpu].cpu_id = cpu;
    g_cpu_local[cpu].kstack_top = reinterpret_cast<uint64_t>(&g_trap_stack[cpu][sizeof(g_trap_stack[cpu])]);
    g_cpu_local[cpu].user_rsp_scratch = 0;
    wrmsr(0xC0000101u, reinterpret_cast<uint64_t>(&g_cpu_local[cpu])); // IA32_GS_BASE
}

void init_syscall_msrs() {
    // Enable IA32_EFER.SCE (bit 0) for x86_64 syscall/sysret.
    wrmsr(0xC0000080u, rdmsr(0xC0000080u) | 1ULL);
    // IA32_STAR: syscall CS=0x08 (SS=0x10), sysretq CS=0x13+16=0x23 (SS=0x13+8=0x1B).
    wrmsr(0xC0000081u, (0x0013ULL << 48) | (0x0008ULL << 32));
    // IA32_LSTAR: 64-bit syscall entry point.
    wrmsr(0xC0000082u, reinterpret_cast<uint64_t>(&hal_syscall_entry));
    // IA32_FMASK: clear IF (bit 9) on syscall entry so trap stack switch is interrupt-safe.
    wrmsr(0xC0000084u, 0x00000200ULL);
}

hal::CpuId lapic_cpu_id() {
    if (g_lapic_base == 0) return 0;
    const uint32_t hw_apic = lapic_r32(0x020) >> 24;
    if (g_acpi_cpu_count > 0) {
        for (uint32_t i = 0; i < g_acpi_cpu_count; ++i) {
            if (g_acpi_cpu_apic_ids[i] == hw_apic) return i;
        }
    }
    return (hw_apic < hal::kMaxCpus) ? static_cast<hal::CpuId>(hw_apic) : 0u;
}

hal::CpuId current_cpu_id() {
    if (!g_gs_base_ready) return 0;
    uint32_t id = 0;
    asm volatile("movl %%gs:0, %0" : "=r"(id));
    return id;
}

uint32_t detect_cpu_count() {
    if (g_acpi_cpu_count >= 1) {
        return (g_acpi_cpu_count <= hal::kMaxCpus) ? g_acpi_cpu_count : hal::kMaxCpus;
    }
    uint32_t eax = 1, ebx = 0, ecx = 0, edx = 0;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if ((edx & (1u << 28)) != 0) {
        const uint32_t logical = (ebx >> 16) & 0xFFu;
        if (logical >= 2) return (logical <= hal::kMaxCpus) ? logical : hal::kMaxCpus;
    }
    return 1;
}

uint64_t g_pit_ticks = 0;
uint32_t g_pit_armed_delta = 0;
uint64_t g_tsc_base = 0;
uint64_t g_pit_per_tsc_fp32 = 0;
// g_callbacks declared above for dynamic page-table allocation.

inline uint64_t rdtsc64() {
    uint32_t lo = 0, hi = 0;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

void calibrate_tsc() {
    // 1. Prefer hypervisor paravirtualized TSC frequency leaf (CPUID 0x40000010, exact kHz on KVM).
    uint32_t eax = 0x40000000u, ebx = 0, ecx = 0, edx = 0;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if (eax >= 0x40000010u && eax < 0x40010000u) {
        uint32_t teax = 0x40000010u, tebx = 0, tecx = 0, tedx = 0;
        asm volatile("cpuid" : "+a"(teax), "=b"(tebx), "=c"(tecx), "=d"(tedx));
        if (teax >= 100000u) { // >= 100 MHz in kHz
            const uint64_t tsc_hz = static_cast<uint64_t>(teax) * 1000ULL;
            g_tsc_base = rdtsc64();
            g_pit_per_tsc_fp32 = (kPitBaseHz << 32) / tsc_hz;
            return;
        }
    }

    // 2. Fallback: calibrate TSC against PIT channel 2 one-shot countdown (11932 ticks = 10 ms).
    constexpr uint16_t kPitCh2 = 0x42;
    constexpr uint16_t kPort61 = 0x61;
    constexpr uint16_t kCalTicks = 11932;
    const uint8_t p61 = static_cast<uint8_t>((inb(kPort61) & 0xFCu) | 0x01u); // gate2=1, speaker=0
    outb(kPort61, static_cast<uint8_t>(p61 & ~0x01u)); // gate2=0
    outb(kPitCmd, 0xB0u);                              // ch2, lobyte/hibyte, mode 0 (one-shot)
    outb(kPitCh2, static_cast<uint8_t>(kCalTicks & 0xFFu));
    outb(kPitCh2, static_cast<uint8_t>((kCalTicks >> 8) & 0xFFu));
    outb(kPort61, p61);                                // gate2=1 starts countdown
    const uint64_t t0 = rdtsc64();
    for (uint32_t spin = 0; spin < 50000000u; ++spin) {
        if ((inb(kPort61) & 0x20u) != 0) break;        // OUT2 goes high when count reaches 0
    }
    const uint64_t t1 = rdtsc64();
    outb(kPort61, static_cast<uint8_t>(p61 & ~0x01u));
    const uint64_t dt = (t1 > t0) ? (t1 - t0) : 0ULL;
    if (dt >= 1000ULL) {
        g_tsc_base = t1;
        g_pit_per_tsc_fp32 = (static_cast<uint64_t>(kCalTicks) << 32) / dt;
    }
}

void init_hpet() {
    if (g_acpi.hpet_base != 0 && g_acpi.hpet_base < g_kernel_identity_limit) {
        (void)hal::hpet_init(g_acpi.hpet_base, g_hpet);
    }
}

uint64_t timer_now() {
    if (g_hpet.active) {
        return hal::hpet_read_counter(g_hpet);
    }
    if (g_pit_per_tsc_fp32 != 0) {
        const uint64_t dt = rdtsc64() - g_tsc_base;
        return static_cast<uint64_t>((static_cast<unsigned __int128>(dt) * g_pit_per_tsc_fp32) >> 32);
    }
    return g_pit_ticks;
}

void timer_set_next(uint64_t deadline_ticks) {
    if (current_cpu_id() != 0) {
        // Core 1 uses its own Local APIC one-shot timer (vector 0xF1) so it never touches Core 0's PIT.
        lapic_w32(0x3E0, 0x03u);      // Divide by 16
        lapic_w32(0x320, 0x000000F1u); // LVT Timer: one-shot, unmasked, vector 0xF1
        lapic_w32(0x380, 100000u);     // Initial count (~10ms on QEMU LAPIC)
        return;
    }
    const uint64_t now = timer_now();
    const uint64_t delta = (deadline_ticks > now) ? (deadline_ticks - now) : 1ULL;
    uint32_t pit_delta = 1u;
    if (g_hpet.active) {
        pit_delta = hal::hpet_delta_to_pit(delta, g_hpet);
    } else {
        pit_delta = static_cast<uint32_t>(delta > 65535ULL ? 65535ULL : delta);
    }
    g_pit_armed_delta = pit_delta;
    outb(kPitCmd, 0x30);
    outb(kPitCh0, static_cast<uint8_t>(pit_delta & 0xFFu));
    outb(kPitCh0, static_cast<uint8_t>((pit_delta >> 8) & 0xFFu));
}

uint8_t cmos_read(uint8_t reg) {
    outb(0x70, reg);
    return inb(0x71);
}

uint64_t rtc_read_epoch() {
    // MC146818 PC CMOS RTC via I/O ports 0x70/0x71.
    while ((cmos_read(0x0A) & 0x80u) != 0) {}
    uint8_t sec   = cmos_read(0x00), min   = cmos_read(0x02), hour  = cmos_read(0x04);
    uint8_t day   = cmos_read(0x07), month = cmos_read(0x08), year  = cmos_read(0x09);
    const uint8_t reg_b = cmos_read(0x0B);
    if ((reg_b & 0x04u) == 0) {
        sec   = hal::bcd_to_bin(sec);
        min   = hal::bcd_to_bin(min);
        hour  = hal::bcd_to_bin(hour & 0x7Fu);
        day   = hal::bcd_to_bin(day);
        month = hal::bcd_to_bin(month);
        year  = hal::bcd_to_bin(year);
    }
    return hal::ymd_to_epoch(2000u + year, month, day, hour, min, sec);
}

void register_callbacks(const hal::KernelCallbacks* callbacks) { g_callbacks = callbacks; }

bool user_range_valid(hal::VirtAddr addr, size_t len) {
    const uint64_t end = kUserVirtBase + kUserVirtSize;
    return addr >= kUserVirtBase && addr <= end && len <= end - addr;
}

bool translate_user_page(hal::VirtAddr va, bool write, hal::PhysAddr* out_pa) {
    const uint32_t cpu = current_cpu_id();
    const hal::AspaceId aspace = g_loaded_aspace[cpu];
    if (aspace == 0 || aspace > kMaxAspaces) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const uint64_t* pte_ptr = walk_or_alloc_pte(aspace - 1, va & ~0xFFFULL, false);
    if (!pte_ptr) return false;
    const uint64_t pte = *pte_ptr;
    if ((pte & ((1ULL << 0) | (1ULL << 2))) != ((1ULL << 0) | (1ULL << 2))) return false;
    if ((pte & (1ULL << 4)) != 0) return false; // Reject PCD (device MMIO) pages
    if (write && (pte & (1ULL << 1)) == 0) return false;
    const hal::PhysAddr pa = (pte & 0x000FFFFFFFFFF000ULL) | (va & 0xFFFULL);
    if (pa >= g_kernel_identity_limit) return false;
    *out_pa = pa;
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
        fast_copy(d + done, reinterpret_cast<const void*>(static_cast<uintptr_t>(pa)), chunk);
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
        fast_copy(reinterpret_cast<void*>(static_cast<uintptr_t>(pa)), s + done, chunk);
        done += chunk;
    }
    return true;
}

struct TrapFrame64 {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss;
};

static_assert(sizeof(TrapFrame64) == 176, "TrapFrame64 size must match hal_resume_user_frame_asm");
static_assert(sizeof(TrapFrame64) <= sizeof(hal::TaskContext), "TaskContext too small");
TrapFrame64* g_current_task[hal::kMaxCpus]{};
hal::TaskContext* g_current_ctx[hal::kMaxCpus]{};
alignas(16) uint8_t g_zero_fxsave[512]{};
bool g_zero_fxsave_ready = false;
hal::AspaceId g_current_aspace[hal::kMaxCpus] = {
    hal::kInvalidAspace, hal::kInvalidAspace, hal::kInvalidAspace, hal::kInvalidAspace,
    hal::kInvalidAspace, hal::kInvalidAspace, hal::kInvalidAspace, hal::kInvalidAspace,
};

void task_init_context(hal::TaskContext* ctx, hal::VirtAddr entry, hal::VirtAddr user_sp, hal::Word arg0) {
    auto* f = reinterpret_cast<TrapFrame64*>(ctx->storage);
    auto* bytes = reinterpret_cast<uint8_t*>(f);
    for (size_t i = 0; i < sizeof(TrapFrame64); ++i) bytes[i] = 0;
    ctx->fpu_valid = 0;
    f->rip = static_cast<uint64_t>(entry);
    f->cs = 0x23;
    f->rflags = 0x00000202;
    f->rsp = (static_cast<uint64_t>(user_sp) & ~0xFULL) - 8ULL;
    f->ss = 0x1B;
    f->rdi = static_cast<uint64_t>(arg0);
}

hal::Word ctx_get_retval(const hal::TaskContext* ctx) {
    return reinterpret_cast<const TrapFrame64*>(ctx)->rax;
}

void ctx_set_retval(hal::TaskContext* ctx, hal::Word value) {
    reinterpret_cast<TrapFrame64*>(ctx)->rax = value;
}

void task_grant_io(hal::TaskContext* /*ctx*/) {
    // H7: keep IOPL=0 (no cli/sti or PCI 0xCF8/0xCF9); grant device ports via TSS I/O bitmap.
    const uint32_t cpu = current_cpu_id();
    const hal::AspaceId aspace = g_current_aspace[cpu];
    if (aspace > 0 && aspace <= kMaxAspaces) {
        g_aspace_io_allowed[aspace - 1] = 1;
        tss_set_io_bitmap(cpu, true);
    }
}

void task_set_current(hal::TaskContext* ctx, hal::AspaceId aspace) {
    const uint32_t cpu = current_cpu_id();
    if (!g_zero_fxsave_ready) {
        g_zero_fxsave_ready = true;
        asm volatile("fninit; fxsave64 %0" : "=m"(g_zero_fxsave) :: "memory");
        for (size_t i = 160; i < 416; ++i) g_zero_fxsave[i] = 0;
    }
    if (g_current_ctx[cpu] && g_current_ctx[cpu] != ctx) {
        asm volatile("fxsave64 %0" : "=m"(*g_current_ctx[cpu]->fpu) :: "memory");
        g_current_ctx[cpu]->fpu_valid = 1;
    }
    if (!ctx) {
        g_current_ctx[cpu] = nullptr;
        g_current_task[cpu] = nullptr;
        g_current_aspace[cpu] = hal::kInvalidAspace;
        aspace_switch(hal::kInvalidAspace);
        tss_set_io_bitmap(cpu, false);
        return;
    }
    if (ctx != g_current_ctx[cpu]) {
        if (ctx->fpu_valid) {
            asm volatile("fxrstor64 %0" : : "m"(*ctx->fpu) : "memory");
        } else {
            asm volatile("fxrstor64 %0" : : "m"(g_zero_fxsave) : "memory");
        }
    }
    g_current_ctx[cpu] = ctx;
    g_current_task[cpu] = reinterpret_cast<TrapFrame64*>(ctx->storage);
    g_current_aspace[cpu] = aspace;
    aspace_switch(aspace);
    const bool io_ok = (aspace > 0 && aspace <= kMaxAspaces) ? (g_aspace_io_allowed[aspace - 1] != 0) : false;
    tss_set_io_bitmap(cpu, io_ok);
}

[[noreturn]] void task_run_current() {
    const uint32_t cpu = current_cpu_id();
    aspace_switch(g_current_aspace[cpu]);
    hal_resume_user_frame_asm(g_current_task[cpu], g_cpu_local[cpu].kstack_top);
}

extern "C" [[noreturn]] void hal_secondary_main(void (*entry)(hal::CpuId));

void delay_pit_us(uint32_t us) {
    // Use I/O port 0x80 (~1us per write on PC/QEMU) for short INIT/SIPI delays.
    for (uint32_t i = 0; i < us; ++i) io_wait();
}

bool cpu_start(hal::CpuId target_cpu, void (*entry)(hal::CpuId)) {
    if (target_cpu == 0 || target_cpu >= hal::kMaxCpus || g_lapic_base == 0 || !entry) return false;
    const uint64_t cr3 = reinterpret_cast<uint64_t>(&g_kern_pml4[0]);
    if (cr3 >= 0x100000000ULL) return false;
    const uint32_t apic_id = cpu_to_apic_id(target_cpu);

    // Copy 16->32->64-bit AP trampoline to physical 0x8000 (SIPI vector 0x08).
    constexpr uintptr_t kTrampAddr = 0x8000;
    const size_t tlen = static_cast<size_t>(hal_ap_trampoline_end - hal_ap_trampoline_start);
    auto* dst = reinterpret_cast<uint8_t*>(kTrampAddr);
    for (size_t i = 0; i < tlen; ++i) dst[i] = hal_ap_trampoline_start[i];

    // Populate mailbox at 0x8F00..0x8F4E.
    *reinterpret_cast<volatile uint64_t*>(0x8F00) = cr3;
    *reinterpret_cast<volatile uint64_t*>(0x8F08) = reinterpret_cast<uint64_t>(&g_ap_boot_stack[target_cpu][sizeof(g_ap_boot_stack[0])]);
    *reinterpret_cast<volatile uint64_t*>(0x8F10) = reinterpret_cast<uint64_t>(&hal_secondary_main);
    *reinterpret_cast<volatile uint64_t*>(0x8F18) = reinterpret_cast<uint64_t>(entry);
    // Mask IA32_EFER to writable bits only (SCE|LME|NXE = 0x901); writing read-only LMA (bit 10)
    // before CR0.PG=1 causes #GP -> triple fault on real AMD64 hardware!
    *reinterpret_cast<volatile uint32_t*>(0x8F20) = static_cast<uint32_t>(rdmsr(0xC0000080u) & 0x00000901u);

    auto* tmp_gdt = reinterpret_cast<volatile uint64_t*>(0x8F28);
    tmp_gdt[0] = 0x0000000000000000ULL; // null
    tmp_gdt[1] = 0x00CF9A000000FFFFULL; // 0x08: 32-bit flat code
    tmp_gdt[2] = 0x00AF9A000000FFFFULL; // 0x10: 64-bit flat code
    tmp_gdt[3] = 0x00CF92000000FFFFULL; // 0x18: flat data
    auto* tmp_gdtr = reinterpret_cast<volatile DescriptorPtr32*>(0x8F48);
    tmp_gdtr->limit = 4 * 8 - 1;
    tmp_gdtr->base = 0x8F28u;
    asm volatile("mfence" ::: "memory");

    // INIT IPI (assert + de-assert) -> 10ms delay -> SIPI (vector 0x08) -> 200us delay -> SIPI.
    auto wait_icr = []() {
        for (uint32_t i = 0; i < 100000u && (lapic_r32(0x300) & (1u << 12)) != 0; ++i) {
            asm volatile("pause");
        }
    };
    wait_icr();
    lapic_w32(0x310, apic_id << 24);
    lapic_w32(0x300, 0x0000C500u); // INIT, Level Assert
    wait_icr();
    lapic_w32(0x310, apic_id << 24);
    lapic_w32(0x300, 0x00008500u); // INIT, Level De-assert
    delay_pit_us(10000);

    for (int s = 0; s < 2; ++s) {
        wait_icr();
        lapic_w32(0x310, apic_id << 24);
        lapic_w32(0x300, 0x00004608u); // SIPI, vector 0x08 (0x8000)
        delay_pit_us(200);
    }
    return true;
}

void ipi_send(hal::CpuId target_cpu) {
    if (g_lapic_base == 0) return;
    const uint32_t apic_id = cpu_to_apic_id(target_cpu);
    asm volatile("mfence" ::: "memory");
    for (uint32_t i = 0; i < 100000u && (lapic_r32(0x300) & (1u << 12)) != 0; ++i) {
        asm volatile("pause");
    }
    lapic_w32(0x310, apic_id << 24);
    lapic_w32(0x300, 0x000040F0u); // Fixed delivery, vector 0xF0
}

[[noreturn]] void halt() { for (;;) asm volatile("cli; hlt"); }
[[noreturn]] void cpu_idle() {
    asm volatile("sti");
    for (;;) asm volatile("hlt");
}

void wait_for_interrupt() {
    asm volatile("sti; hlt; cli" ::: "memory");
}

[[noreturn]] void shutdown() {
    if (g_acpi.pm1a_cnt != 0) {
        const uint16_t typa = g_acpi.s5_valid ? g_acpi.s5_typa : 5u;
        outw(g_acpi.pm1a_cnt, static_cast<uint16_t>((typa << 10) | (1u << 13)));
        if (g_acpi.pm1b_cnt != 0) {
            const uint16_t typb = g_acpi.s5_valid ? g_acpi.s5_typb : 5u;
            outw(g_acpi.pm1b_cnt, static_cast<uint16_t>((typb << 10) | (1u << 13)));
        }
    }
    outw(0x604, 0x2000);
    outw(0xB004, 0x2000);
    outw(0x4004, 0x3400);
    halt();
}

[[noreturn]] void reboot() {
    asm volatile("cli");
    // 0. ACPI FADT RESET_REG if supported
    if (g_acpi.reset_supported && g_acpi.reset_addr != 0) {
        if (g_acpi.reset_space == 1u && g_acpi.reset_addr < 0x10000ULL) {
            outb(static_cast<uint16_t>(g_acpi.reset_addr), g_acpi.reset_value);
        } else if (g_acpi.reset_space == 0u && g_acpi.reset_addr < g_kernel_identity_limit) {
            *reinterpret_cast<volatile uint8_t*>(static_cast<uintptr_t>(g_acpi.reset_addr)) = g_acpi.reset_value;
        }
    }
    // 1. PCI Reset Control Register (0xCF9): full cold reset
    outb(0xCF9, 0x02);
    outb(0xCF9, 0x06);
    // 2. 8042 PS/2 keyboard controller CPU reset pulse
    for (int i = 0; i < 10000; ++i) {
        if ((inb(0x64) & 0x02u) == 0u) break;
    }
    outb(0x64, 0xFE);
    // 3. Fallback: triple-fault via null IDT
    struct { uint16_t lim; uint64_t base; } __attribute__((packed)) null_idtr{0, 0};
    asm volatile("lidt %0; int3" : : "m"(null_idtr));
    halt();
}

alignas(16) uint8_t g_efi_mmap_buf[16384];
uint64_t g_gop_fb_phys = 0;
uint32_t g_gop_fb_w = 0, g_gop_fb_h = 0, g_gop_fb_pitch = 0, g_gop_fb_bpp = 0;

void probe_uefi_gop(EfiSystemTable* st) {
    if (!st || !st->boot_services || !st->boot_services->locate_protocol) return;
    static constexpr uint8_t kGopGuid[16] = {
        0xDE, 0xA9, 0x42, 0x90, 0xDC, 0x23, 0x38, 0x4A,
        0x96, 0xFB, 0x7A, 0xDE, 0xD0, 0x80, 0x51, 0x6A,
    };
    void* iface = nullptr;
    if (st->boot_services->locate_protocol(kGopGuid, nullptr, &iface) != 0 || !iface) return;
    auto* gop = static_cast<EfiGop*>(iface);
    if (!gop->mode || !gop->mode->info || gop->mode->fb_base == 0) return;
    const auto* mi = gop->mode->info;
    if (mi->horizontal_res == 0 || mi->vertical_res == 0 || mi->pixels_per_scan_line < mi->horizontal_res) return;
    if (mi->pixel_format > 1u) return; // Only RGBX/BGRX 32bpp linear framebuffers
    g_gop_fb_phys  = gop->mode->fb_base;
    g_gop_fb_w     = mi->horizontal_res;
    g_gop_fb_h     = mi->vertical_res;
    g_gop_fb_pitch = mi->pixels_per_scan_line * 4u;
    g_gop_fb_bpp   = 32u;
}

void exit_uefi_boot_services(EfiHandle image_handle, EfiSystemTable* st) {
    EfiBootServices* bs = st->boot_services;
    for (int attempt = 0; attempt < 4; ++attempt) {
        uint64_t map_size = sizeof(g_efi_mmap_buf), map_key = 0, desc_size = 0;
        uint32_t desc_version = 0;
        if (bs->get_memory_map(&map_size, g_efi_mmap_buf, &map_key, &desc_size, &desc_version) == 0) {
            if (bs->exit_boot_services(image_handle, map_key) == 0) {
                g_mem_region_count = 0;
                // Pass 1: collect < 4 GiB conventional RAM first so DMA & AP trampoline stay < 4 GiB.
                for (uint64_t off = 0;
                     desc_size > 0 && off + desc_size <= map_size && g_mem_region_count < hal::kMaxMemRegions;
                     off += desc_size) {
                    const auto* d = reinterpret_cast<const EfiMemoryDescriptor*>(g_efi_mmap_buf + off);
                    if (d->type == 7 && d->number_of_pages > 0 &&
                        d->physical_start >= 0x100000ULL && d->physical_start < 0x100000000ULL) {
                        uint64_t sz = d->number_of_pages * 4096ULL;
                        if (d->physical_start + sz > 0x100000000ULL) sz = 0x100000000ULL - d->physical_start;
                        g_mem_regions[g_mem_region_count++] = hal::MemRegion{
                            .base = d->physical_start,
                            .size = sz,
                            .kind = hal::kMemUsable,
                            .reserved = 0,
                        };
                    }
                }
                // Pass 2: record > 4 GiB conventional RAM (within [4 GiB, 64 GiB) identity map).
                for (uint64_t off = 0;
                     desc_size > 0 && off + desc_size <= map_size && g_mem_region_count < hal::kMaxMemRegions;
                     off += desc_size) {
                    const auto* d = reinterpret_cast<const EfiMemoryDescriptor*>(g_efi_mmap_buf + off);
                    if (d->type == 7 && d->number_of_pages > 0 &&
                        d->physical_start >= 0x100000000ULL && d->physical_start < 0x1000000000ULL) {
                        uint64_t sz = d->number_of_pages * 4096ULL;
                        if (d->physical_start + sz > 0x1000000000ULL) sz = 0x1000000000ULL - d->physical_start;
                        g_mem_regions[g_mem_region_count++] = hal::MemRegion{
                            .base = d->physical_start,
                            .size = sz,
                            .kind = hal::kMemUsable,
                            .reserved = 0,
                        };
                    }
                }
                return;
            }
        }
    }
}

inline void outl(uint16_t port, uint32_t value) {
    asm volatile("outl %0, %1" : : "a"(value), "Nd"(port));
}

inline uint32_t inl(uint16_t port) {
    uint32_t value = 0;
    asm volatile("inl %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    if (g_pcie_ecam_base != 0 && bus <= g_pcie_ecam_end_bus && bus < 16) {
        const uintptr_t addr = static_cast<uintptr_t>(g_pcie_ecam_base) |
                               (static_cast<uintptr_t>(bus) << 20) |
                               (static_cast<uintptr_t>(slot) << 15) |
                               (static_cast<uintptr_t>(func) << 12) |
                               (static_cast<uintptr_t>(offset) & 0xFCu);
        return *reinterpret_cast<const volatile uint32_t*>(addr);
    }
    const uint32_t addr = (1u << 31) |
                          (static_cast<uint32_t>(bus) << 16) |
                          (static_cast<uint32_t>(slot) << 11) |
                          (static_cast<uint32_t>(func) << 8) |
                          (offset & 0xFCu);
    outl(0xCF8, addr);
    return inl(0xCFC);
}

void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
    if (g_pcie_ecam_base != 0 && bus <= g_pcie_ecam_end_bus && bus < 16) {
        const uintptr_t addr = static_cast<uintptr_t>(g_pcie_ecam_base) |
                               (static_cast<uintptr_t>(bus) << 20) |
                               (static_cast<uintptr_t>(slot) << 15) |
                               (static_cast<uintptr_t>(func) << 12) |
                               (static_cast<uintptr_t>(offset) & 0xFCu);
        *reinterpret_cast<volatile uint32_t*>(addr) = val;
        return;
    }
    const uint32_t addr = (1u << 31) |
                          (static_cast<uint32_t>(bus) << 16) |
                          (static_cast<uint32_t>(slot) << 11) |
                          (static_cast<uint32_t>(func) << 8) |
                          (offset & 0xFCu);
    outl(0xCF8, addr);
    outl(0xCFC, val);
}

uint32_t pci_route_irq(uint8_t bus, uint8_t slot, uint8_t /*func*/, uint8_t pin, uint8_t legacy_irq) {
    if (bus == 0u) {
        uint32_t gsi = 0;
        if (hal::acpi_lookup_pci_gsi(g_acpi, slot, pin, &gsi)) {
            if (g_use_ioapic ? (gsi < 24u) : (gsi < 16u)) {
                return gsi;
            }
        }
    }
    return legacy_irq;
}

uint32_t probe_virtio_pci_io(uint16_t target_device_id, uint32_t* out_irq) {
    if (out_irq) *out_irq = 0;
    // Ensure PIIX3 PIRQ[A..D] routing (bus 0, dev 1, fn 0, reg 0x60) is enabled for 8259A PIC.
    const uint32_t piix_id = pci_read32(0, 1, 0, 0x00);
    if ((piix_id & 0xFFFFu) == 0x8086u) {
        const uint32_t pirq = pci_read32(0, 1, 0, 0x60);
        if ((pirq & 0x80808080u) != 0) {
            pci_write32(0, 1, 0, 0x60, 0x0B0A0B0Au); // PIRQA=10, PIRQB=11, PIRQC=10, PIRQD=11
            outb(0x4D1, static_cast<uint8_t>(inb(0x4D1) | 0x0Cu)); // Level-triggered IRQ 10 & 11
        }
    }
    for (uint8_t slot = 0; slot < 32; ++slot) {
        const uint32_t id = pci_read32(0, slot, 0, 0x00);
        const uint16_t vendor = static_cast<uint16_t>(id & 0xFFFFu);
        const uint16_t device = static_cast<uint16_t>((id >> 16) & 0xFFFFu);
        if (vendor == 0x1AF4u && device == target_device_id) {
            const uint32_t bar0 = pci_read32(0, slot, 0, 0x10);
            if ((bar0 & 1u) != 0) {
                const uint32_t cmd = pci_read32(0, slot, 0, 0x04);
                pci_write32(0, slot, 0, 0x04, (cmd | 0x05u) & ~(1u << 10)); // I/O Space + Bus Master + IRQ enable
                const uint32_t intr = pci_read32(0, slot, 0, 0x3C);
                uint32_t irq_line = intr & 0xFFu;
                const uint32_t pin = (intr >> 8) & 0xFFu;
                if ((piix_id & 0xFFFFu) == 0x8086u && pin >= 1 && pin <= 4) {
                    const uint32_t pirq_idx = (static_cast<uint32_t>(slot) + pin - 2u) & 3u;
                    const uint32_t routed = (pci_read32(0, 1, 0, 0x60) >> (pirq_idx * 8u)) & 0x0Fu;
                    if (routed > 0 && routed < 16) irq_line = routed;
                }
                if (out_irq && irq_line > 0 && irq_line < 16) {
                    if (irq_line >= 8) {
                        outb(0x4D1, static_cast<uint8_t>(inb(0x4D1) | (1u << (irq_line - 8))));
                    }
                    *out_irq = irq_line;
                }
                return bar0 & ~3u;
            }
        }
    }
    return 0;
}

uint32_t g_early_fb_x = 0;
uint32_t g_early_fb_y = 0;

void early_fb_putc(char c) {
    if (g_gop_fb_phys == 0 || g_gop_fb_phys >= 0x1000000000ULL ||
        g_gop_fb_w < 8 || g_gop_fb_h < 8 || g_gop_fb_pitch < g_gop_fb_w * 4u) {
        return;
    }
    if (c == '\r') { g_early_fb_x = 0; return; }
    if (c == '\n') {
        g_early_fb_x = 0;
        g_early_fb_y += 8;
        if (g_early_fb_y + 8 > g_gop_fb_h) g_early_fb_y = 0;
        return;
    }
    auto* fb = reinterpret_cast<volatile uint8_t*>(static_cast<uintptr_t>(g_gop_fb_phys));
    const uint32_t fg = 0x00E0F0FFu, bg = 0x00101820u;
    const uint8_t pat = (c > ' ') ? static_cast<uint8_t>(0x3Cu) : 0x00u;
    for (uint32_t r = 0; r < 8; ++r) {
        auto* row = reinterpret_cast<volatile uint32_t*>(fb + (g_early_fb_y + r) * g_gop_fb_pitch + g_early_fb_x * 4u);
        const uint8_t bits = (r == 0 || r == 7) ? 0x00u : ((r == 3) ? static_cast<uint8_t>(c) : pat);
        for (uint32_t col = 0; col < 8; ++col) {
            row[col] = (bits & (1u << (7u - col))) ? fg : bg;
        }
    }
    g_early_fb_x += 8;
    if (g_early_fb_x + 8 > g_gop_fb_w) {
        g_early_fb_x = 0;
        g_early_fb_y += 8;
        if (g_early_fb_y + 8 > g_gop_fb_h) g_early_fb_y = 0;
    }
}

} // namespace

extern "C" [[noreturn]] void hal_secondary_main(void (*entry)(hal::CpuId)) {
    hal_gdt_flush(reinterpret_cast<uint64_t>(&g_gdt_ptr));
    asm volatile("lidt %0" : : "m"(g_idt_ptr));
    uint64_t cr0 = 0, cr4 = 0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 = (cr0 & ~((1ULL << 2) | (1ULL << 3))) | (1ULL << 16) | (1ULL << 5) | (1ULL << 1);
    asm volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    // Mirror BSP CR4 security & paging features: PGE, OSFXSR, OSXMMEXCPT, PCIDE, SMEP, SMAP.
    cr4 |= (g_bsp_cr4 & ((1ULL << 7) | (1ULL << 9) | (1ULL << 10) | (1ULL << 17) | (1ULL << 20) | (1ULL << 21)));
    asm volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
    asm volatile("fninit");
    init_lapic();
    const uint32_t cpu = lapic_cpu_id();
    init_cpu_gs(cpu);
    init_syscall_msrs();
    const uint16_t tss_sel = static_cast<uint16_t>(0x28u + cpu * 0x10u);
    asm volatile("ltr %%ax" : : "a"(tss_sel));
    entry(cpu);
    cpu_idle();
}

extern "C" uint64_t hal_trap_handler(TrapFrame64* frame) {
    const uint32_t cpu = current_cpu_id();
    const bool from_user = (frame->cs & 3u) == 3u;
    if (from_user && g_current_task[cpu]) *g_current_task[cpu] = *frame;
    TrapFrame64* caller = from_user ? g_current_task[cpu] : nullptr;

    if (frame->vector == 0xF0) {
        lapic_eoi();
        if (g_callbacks && g_callbacks->on_ipi) g_callbacks->on_ipi(current_cpu_id());
        if (from_user && g_current_task[cpu]) *frame = *g_current_task[cpu];
        return 0;
    }

    if (frame->vector == 0xF1) {
        lapic_eoi();
        if (g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        if (from_user && g_current_task[cpu]) *frame = *g_current_task[cpu];
        return 0;
    }

    if (frame->vector == 0x20) {
        g_pit_ticks += g_pit_armed_delta;
        if (g_use_ioapic) lapic_eoi();
        else outb(kPic1Cmd, 0x20);
        if (g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        if (from_user && g_current_task[cpu]) *frame = *g_current_task[cpu];
        return 0;
    }

    if (frame->vector >= 0x21 && frame->vector <= 0x37) {
        const uint32_t irq = static_cast<uint32_t>(frame->vector - 0x20);
        if (g_use_ioapic) {
            const uint32_t gsi = (irq < 16u) ? g_irq_to_gsi[irq] : irq;
            const bool level_low = (irq >= 16u)
                ? true
                : (g_irq_level_low[irq] || (irq >= 9u && irq <= 11u));
            ioapic_set_redir(gsi, static_cast<uint8_t>(frame->vector), true, level_low);
            lapic_eoi();
        } else if (irq < 16u) {
            if (irq < 8) {
                outb(kPic1Data, static_cast<uint8_t>(inb(kPic1Data) | (1u << irq)));
            } else {
                outb(kPic2Data, static_cast<uint8_t>(inb(kPic2Data) | (1u << (irq - 8))));
                outb(kPic2Cmd, 0x20);
            }
            outb(kPic1Cmd, 0x20);
        }
        if (g_callbacks && g_callbacks->on_irq) g_callbacks->on_irq(irq);
        if (from_user && g_current_task[cpu]) *frame = *g_current_task[cpu];
        return 0;
    }

    if (frame->vector == 0x80) {
        if (g_callbacks && g_callbacks->on_syscall) {
            intptr_t res = g_callbacks->on_syscall(frame->rax, frame->rdi, frame->rsi, frame->rdx);
            if (caller && g_current_task[cpu] == caller) caller->rax = static_cast<uint64_t>(res);
            else if (!caller) frame->rax = static_cast<uint64_t>(res);
        } else if (caller && g_current_task[cpu] == caller) {
            caller->rax = static_cast<uint64_t>(-1);
        }
        // A reused slot may now contain an initial or interrupt frame.
        // Only syscall frames may discard RCX and R11 on SYSRET.
        const bool same_task = (from_user && caller != nullptr && g_current_task[cpu] == caller &&
                                caller->vector == 0x80);
        if (from_user && g_current_task[cpu]) *frame = *g_current_task[cpu];
        return same_task ? 1ULL : 0ULL;
    }

    if (!from_user) halt();

    uint64_t cr2 = 0;
    asm volatile("mov %%cr2, %0" : "=r"(cr2));
    if (g_callbacks && g_callbacks->on_user_fault) {
        g_callbacks->on_user_fault(frame->vector, frame->rip, cr2);
        if (g_current_task[cpu]) {
            *frame = *g_current_task[cpu];
            return 0;
        }
    }
    halt();
}

[[noreturn]] void boot_common(const char* platform_name, hal::PhysAddr platform_blob) {
    asm volatile("cli");

    serial_init();
    init_gdt_and_tss();
    init_paging();
    init_hpet();
    if (!g_hpet.active) calibrate_tsc();
    init_idt_and_pic();
    init_lapic();
    init_cpu_gs(0);
    init_syscall_msrs();
    g_gs_base_ready = true;
    if (g_acpi_cpu_count > 1 && g_lapic_base != 0) {
        const uint8_t bsp_apic = static_cast<uint8_t>(lapic_r32(0x020) >> 24);
        for (uint32_t i = 1; i < g_acpi_cpu_count; ++i) {
            if (g_acpi_cpu_apic_ids[i] == bsp_apic) {
                g_acpi_cpu_apic_ids[i] = g_acpi_cpu_apic_ids[0];
                g_acpi_cpu_apic_ids[0] = bsp_apic;
                break;
            }
        }
    }
    init_ioapic();

    if (g_acpi_lapic_addr != 0) {
        auto put_s = [](const char* s) { while (*s) console_putc(*s++); };
        auto put_u = [&](uint64_t v) {
            char b[21]; int n = 0;
            if (v == 0) { console_putc('0'); return; }
            while (v > 0) { b[n++] = static_cast<char>('0' + (v % 10)); v /= 10; }
            while (n > 0) console_putc(b[--n]);
        };
        auto put_x = [&](uint64_t v) {
            put_s("0x");
            char b[16]; int n = 0;
            if (v == 0) { console_putc('0'); return; }
            while (v > 0) {
                uint8_t d = static_cast<uint8_t>(v & 0xFu);
                b[n++] = (d < 10) ? static_cast<char>('0' + d) : static_cast<char>('a' + d - 10);
                v >>= 4;
            }
            while (n > 0) console_putc(b[--n]);
        };
        put_s("[acpi] madt cpus="); put_u(g_acpi_cpu_count);
        put_s(" lapic="); put_x(g_acpi_lapic_addr);
        put_s(" ioapic="); put_x(g_ioapic_base);
        put_s(" iso0="); put_u(g_irq_to_gsi[0]);
        if (g_pcie_ecam_base != 0) {
            put_s(" ecam="); put_x(g_pcie_ecam_base);
            put_s(" buses=0.."); put_u(g_pcie_ecam_end_bus);
        }
        if (g_hpet.active) {
            put_s(" hpet_hz="); put_u(g_hpet.freq_hz);
        }
        put_s("\n");
    }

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
        .rtc_unix_secs = []() -> uint64_t {
            auto cmos = [](uint8_t reg) -> uint8_t { outb(0x70, reg); return inb(0x71); };
            for (int t = 0; t < 100000 && (cmos(0x0A) & 0x80u) != 0u; ++t) {}
            uint8_t s = cmos(0x00), mi = cmos(0x02), h = cmos(0x04);
            uint8_t d = cmos(0x07), mo = cmos(0x08), y = cmos(0x09);
            const uint8_t regb = cmos(0x0B);
            if ((regb & 0x04u) == 0u) {
                auto bcd = [](uint8_t v) -> uint8_t { return static_cast<uint8_t>((v & 0x0Fu) + ((v >> 4) * 10u)); };
                s = bcd(s); mi = bcd(mi); h = static_cast<uint8_t>((h & 0x80u) | bcd(h & 0x7Fu));
                d = bcd(d); mo = bcd(mo); y = bcd(y);
            }
            if ((regb & 0x02u) == 0u && (h & 0x80u) != 0u) h = static_cast<uint8_t>(((h & 0x7Fu) + 12u) % 24u);
            return hal::civil_to_unix(2000u + y, mo, d, h & 0x7Fu, mi, s);
        },
        .pci_route_irq = pci_route_irq,
        .wait_for_interrupt = wait_for_interrupt,
    };

    // Ensure PIIX3 PIRQ[A..D] routing (bus 0, dev 1, fn 0, reg 0x60) is enabled for 8259A PIC.
    const uint32_t piix_id = pci_read32(0, 1, 0, 0x00);
    if ((piix_id & 0xFFFFu) == 0x8086u) {
        pci_write32(0, 1, 0, 0x60, 0x0B0B0B0Bu);
        outb(0x4D1, static_cast<uint8_t>(inb(0x4D1) | 0x08u));
    }
    (void)&probe_virtio_pci_io;

    const hal::BootInfo boot{
        .abi_version = hal::kAbiVersion,
        .word_bits = static_cast<uint32_t>(sizeof(hal::Word) * 8),
        .boot_cpu_id = 0,
        .page_size = 4096,
        .platform_blob = platform_blob,
        .timer_freq_hz = g_hpet.active ? g_hpet.freq_hz : kPitBaseHz,
        .user_vbase = kUserVirtBase,
        .user_vsize = kUserVirtSize,
        .mem_regions = g_mem_regions,
        .mem_region_count = g_mem_region_count,
        .modules = g_boot_modules,
        .module_count = mod_count,
        .cpu_count = detect_cpu_count(),
        .console_kind = 3, // kConsoleCom1Io
        .console_io_port = kCom1,
        .console_irq = 4,
        .reserved_pad = 0,
        .console_phys = 0,
        .blk_mmio_phys = 0,
        .net_mmio_phys = 0,
        .blk_io_port = 0,
        .net_io_port = 0,
        .blk_irq = 0,
        .net_irq = 0,
        .arch_name = "x86_64",
        .platform_name = platform_name,
        .fb_phys = g_gop_fb_phys,
        .fb_width = g_gop_fb_w,
        .fb_height = g_gop_fb_h,
        .fb_pitch = g_gop_fb_pitch,
        .fb_bpp = g_gop_fb_bpp,
        .fb_vsize = kFbApertureSize,
        .phys_map_base = 0,
        .acpi_lapic_base = g_acpi_lapic_addr,
        .acpi_ioapic_base = g_ioapic_base,
        .acpi_ecam_base = g_pcie_ecam_base,
        .acpi_ecam_end_bus = g_pcie_ecam_end_bus,
        .acpi_cpu_count = g_acpi_cpu_count,
        .acpi_hpet_base = g_acpi.hpet_base,
        .acpi_hpet_hz = g_hpet.active ? g_hpet.freq_hz : 0ULL,
        .acpi_pm1a_cnt = g_acpi.pm1a_cnt,
        .acpi_s5_typa = g_acpi.s5_typa,
        .acpi_s5_valid = g_acpi.s5_valid,
        .acpi_aml_nodes = g_acpi.aml_nodes,
        .acpi_prt_count = g_acpi.prt_count,
    };

    kern_main(ops, boot);
}

extern "C" EfiStatus efi_main(EfiHandle image_handle, EfiSystemTable* system_table) {
    probe_uefi_gop(system_table);
    probe_acpi_madt(system_table);
    exit_uefi_boot_services(image_handle, system_table);
    boot_common("efi", reinterpret_cast<hal::PhysAddr>(system_table));
}

extern "C" void bzimage_main(uint32_t mb_magic, uint32_t mb_info_pa, uint32_t boot_params_pa) {
    const uint64_t kern_end = (g_bz_meta[3] > 0x100000ULL)
        ? ((g_bz_meta[3] + 0xFFFFFu) & ~0xFFFFFu)
        : 0x02000000ULL;

    auto add_usable = [&](uint64_t base, uint64_t size) {
        if (size == 0ULL || g_mem_region_count >= hal::kMaxMemRegions) return;
        uint64_t end = base + size;
        if (end < base) end = 0x1000000000ULL;
        if (end > 0x1000000000ULL) end = 0x1000000000ULL;
        if (base < kern_end) base = kern_end;
        base = (base + 4095ULL) & ~4095ULL;
        end  = end & ~4095ULL;
        if (end <= base) return;
        g_mem_regions[g_mem_region_count++] = hal::MemRegion{
            .base = base,
            .size = end - base,
            .kind = hal::kMemUsable,
            .reserved = 0,
        };
    };

    g_mem_region_count = 0;
    uint64_t rsdp_pa = 0ULL;

    if (mb_magic == 0x2BADB002u && mb_info_pa != 0u) {
        // Real-mode bzimage_setup.S handoff: Multiboot1 info at mb_info_pa
        const auto* mb = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(mb_info_pa));
        auto rd16 = [](const uint8_t* p, size_t off) -> uint16_t {
            return static_cast<uint16_t>(p[off]) | (static_cast<uint16_t>(p[off + 1]) << 8);
        };
        auto rd32 = [](const uint8_t* p, size_t off) -> uint32_t {
            return static_cast<uint32_t>(p[off]) | (static_cast<uint32_t>(p[off + 1]) << 8) |
                   (static_cast<uint32_t>(p[off + 2]) << 16) | (static_cast<uint32_t>(p[off + 3]) << 24);
        };
        const uint32_t flags = rd32(mb, 0x00);
        if ((flags & (1u << 6)) != 0u) {
            const uint32_t mmap_len  = rd32(mb, 0x2C);
            const uint32_t mmap_addr = rd32(mb, 0x30);
            uint32_t off = 0;
            while (off + 24u <= mmap_len) {
                const auto* e = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(mmap_addr + off));
                const uint32_t esz = rd32(e, 0);
                const uint64_t base = static_cast<uint64_t>(rd32(e, 4)) | (static_cast<uint64_t>(rd32(e, 8)) << 32);
                const uint64_t size = static_cast<uint64_t>(rd32(e, 12)) | (static_cast<uint64_t>(rd32(e, 16)) << 32);
                const uint32_t type = rd32(e, 20);
                if (type == 1u) add_usable(base, size);
                off += (esz >= 20u) ? (esz + 4u) : 24u;
            }
        }
        if ((flags & (1u << 11)) != 0u) {
            const uint32_t vbe_pa = rd32(mb, 0x4C);
            if (vbe_pa != 0u) {
                const auto* vbe = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(vbe_pa));
                const uint32_t pitch = rd16(vbe, 0x10);
                const uint32_t w     = rd16(vbe, 0x12);
                const uint32_t h     = rd16(vbe, 0x14);
                const uint32_t bpp   = vbe[0x19];
                const uint32_t fb_pa = rd32(vbe, 0x28);
                if (fb_pa != 0u && w > 0u && h > 0u && bpp == 32u && pitch >= w * 4u) {
                    g_gop_fb_phys  = fb_pa;
                    g_gop_fb_w     = w;
                    g_gop_fb_h     = h;
                    g_gop_fb_pitch = pitch;
                    g_gop_fb_bpp   = bpp;
                }
            }
        }
    } else if (boot_params_pa != 0u) {
        // Direct 32-bit Linux boot protocol handoff (GRUB/kexec): boot_params at boot_params_pa
        const auto* bp = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(boot_params_pa));
        auto rd16 = [bp](size_t off) -> uint16_t {
            return static_cast<uint16_t>(bp[off]) | (static_cast<uint16_t>(bp[off + 1]) << 8);
        };
        auto rd32 = [bp](size_t off) -> uint32_t {
            return static_cast<uint32_t>(bp[off]) | (static_cast<uint32_t>(bp[off + 1]) << 8) |
                   (static_cast<uint32_t>(bp[off + 2]) << 16) | (static_cast<uint32_t>(bp[off + 3]) << 24);
        };
        auto rd64 = [&](size_t off) -> uint64_t {
            return static_cast<uint64_t>(rd32(off)) | (static_cast<uint64_t>(rd32(off + 4)) << 32);
        };

        const uint8_t is_vga = bp[0x0F];
        if (is_vga == 0x23u || is_vga == 0x70u) {
            const uint32_t w = rd16(0x12);
            const uint32_t h = rd16(0x14);
            const uint32_t bpp = rd16(0x16);
            const uint32_t pitch = rd16(0x24);
            const uint64_t fb_lo = rd32(0x18);
            const uint64_t fb_hi = (rd32(0x36) & 2u) ? static_cast<uint64_t>(rd32(0x3A)) : 0ULL;
            const uint64_t fb_pa = fb_lo | (fb_hi << 32);
            if (fb_pa != 0ULL && w > 0u && h > 0u && bpp == 32u && pitch >= w * 4u) {
                g_gop_fb_phys  = fb_pa;
                g_gop_fb_w     = w;
                g_gop_fb_h     = h;
                g_gop_fb_pitch = pitch;
                g_gop_fb_bpp   = bpp;
            }
        }

        const uint32_t e820_n = bp[0x1E8];
        const uint32_t max_n = (e820_n < 128u) ? e820_n : 128u;
        for (uint32_t i = 0; i < max_n; ++i) {
            const size_t eoff = 0x2D0u + static_cast<size_t>(i) * 20u;
            if (rd32(eoff + 16u) == 1u) add_usable(rd64(eoff), rd64(eoff + 8u));
        }

        rsdp_pa = rd64(0x070);
    }

    if (rsdp_pa == 0ULL) rsdp_pa = hal::acpi_find_rsdp_bios();
    init_acpi_from_rsdp(rsdp_pa);

    if (g_mem_region_count == 0) {
        add_usable(kern_end, (0x08000000ULL > kern_end) ? (0x08000000ULL - kern_end) : 0x04000000ULL);
    }

    boot_common("bzimage", static_cast<hal::PhysAddr>(mb_magic == 0x2BADB002u ? mb_info_pa : boot_params_pa));
}
