// x86_64 UEFI HAL (LAPIC/IOAPIC, MSI/MSI-X, CMOS RTC, 4-level paging, SMP)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "hal/hal.h"
#include "abi/vdso.h"
#include "hw/i8042.h"
#include "hw/i8254.h"
#include "hw/i8259.h"
#include "hw/linux_boot.h"
#include "hw/mc146818.h"
#include "hw/multiboot.h"
#include "hw/pci_config.h"
#include "hw/uart16550.h"
#include "hw/x86_regs.h"
#include "../../common/acpi.h"
#include "../../common/x86_pci.h"
#include "../../common/x86_vga.h"
#include "../../common/x86_rtc.h"
#include "../../common/aspace_registry.h"
#include "../../common/x86_iomap.h"
#include "../../common/x86_fault.h"
#include "../../common/x86_pmu.h"
#include "../../common/boot_mods.h"
#include "../../common/cmdline.h"
#include "../../common/report.h"
#include "../../common/x86_clock.h"
#include "../../common/x86_idle.h"
#include "../../common/x86_idle_alarm.h"
#include "../../common/x86_ioapic.h"
#include "../../common/x86_stopwatch.h"
#include "../../common/x86_timer.h"
#include "../../common/direct_map.h"
#include "../../common/percpu.h"
#include "../../common/rtc.h"
#include "../../common/usercopy.h"
#include "../../common/x86_lapic.h"
#include "../../common/x86_msi.h"
#include "../../common/x86_random.h"
#include "../../common/x86_vtd.h"
#include "../../common/x86_iommu.h"
#include "../../common/x86_cache.h"
#include "../../common/x86_svm.h"
#include "../../common/x86_vmx.h"
#include "../../common/amd_df.h"
#include "uga.h"

extern "C" {

void hal_gdt_flush(uint64_t gdt_ptr_addr);
[[noreturn]] void hal_enter_user_mode_asm(uint64_t entry, uint64_t user_sp, uint64_t arg0);
[[noreturn]] void hal_resume_user_frame_asm(const void* tf, uint64_t kstack_top);
extern const uint8_t hal_vector_entries[];
void hal_ipi_entry();
void hal_lapic_timer_entry();
void hal_spurious_entry();
void hal_int80_entry();
void hal_syscall_entry();
extern const uint8_t hal_exception_entries[];
extern uint8_t hal_ap_trampoline_start[];
extern uint8_t hal_ap_trampoline_end[];
extern uint8_t hal_reboot_start[];
extern uint8_t hal_reboot_end[];
uint32_t g_vm_md_clear = 0;
uint32_t g_vm_l1d_flush = 0;
uint16_t g_vm_verw_sel = 0x10;
}

namespace {

bool g_vm_ibpb = false;

using EfiStatus = uint64_t;
using EfiHandle = void*;

struct EfiTableHeader {
    uint64_t signature;
    uint32_t revision, header_size, crc32, reserved;
};

struct EfiBootServices {
    EfiTableHeader hdr;
    void *raise_tpl, *restore_tpl;
    EfiStatus (*allocate_pages)(uint32_t type, uint32_t memory_type, uint64_t pages, uint64_t* address);
    void* free_pages;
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

struct EfiSimpleTextOutput {
    EfiStatus (*reset)(void* self, uint8_t extended);
    EfiStatus (*output_string)(void* self, const uint16_t* str);
};

struct EfiSystemTable {
    EfiTableHeader hdr;
    uint16_t* firmware_vendor;
    uint32_t firmware_revision;
    EfiHandle console_in_handle; void* con_in;
    EfiHandle console_out_handle; EfiSimpleTextOutput* con_out;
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

alignas(16) uint8_t g_efi_mmap_buf[131072];
uint64_t g_efi_mmap_size = 0, g_efi_mmap_desc = 0;

template <typename F>
void each_efi_range(F&& f) {
    for (uint64_t off = 0; g_efi_mmap_desc != 0 && off + g_efi_mmap_desc <= g_efi_mmap_size; off += g_efi_mmap_desc)
        f(*reinterpret_cast<EfiMemoryDescriptor*>(g_efi_mmap_buf + off));
}

using namespace hw;

constexpr uint64_t kUserVirtBase = 0x0000001000000000ULL; // PML4[0], PDPT[64] (64 GiB)
constexpr size_t   kUserPdptFirst = 64;
constexpr size_t   kUserPdptCount = 256;                   // 256 GiB per process, PDs/PTs allocated on demand
constexpr size_t   kUserVirtSize = kUserPdptCount * (1ULL << 30);
constexpr size_t   kDevPdptFirst = kUserPdptFirst + kUserPdptCount; // Device-mapping window (BARs, GOP FB) after the user window
constexpr size_t   kDevPdptCount = 64;                     // 64 GiB, PDs/PTs allocated on demand
constexpr uint64_t kDevVirtBase  = kUserVirtBase + kUserVirtSize;
constexpr size_t   kDevVirtSize  = kDevPdptCount * (1ULL << 30);

// All RAM is mapped from here on; the identity map stays for the kernel image, firmware tables and devices.
constexpr uint64_t kDirectBase = 0xFFFF800000000000ULL; // PML4[256]
constexpr uint64_t kDirectMax  = 64ULL << 40;           // PML4[256..383]
constexpr uint64_t kIdentityMax = 64ULL << 30;

uintptr_t phys_ptr(hal::PhysAddr pa) { return static_cast<uintptr_t>(kDirectBase + pa); }
uint64_t ptr_phys(const void* p) { return reinterpret_cast<uint64_t>(p) - kDirectBase; } // of a phys_ptr()

hal::MemMap g_mem{1ULL << 32};

// Conventional memory above the AP trampoline: the RAM the 8237 reaches when the image covers the first 16 MiB.
constexpr uint64_t kIsaRamBase = 0x10000u, kIsaRamEnd = 0xA0000u;
uint64_t g_isa_ram = 0, g_isa_ram_end = 0;

void note_isa_ram(uint64_t base, uint64_t end) {
    base = ((base > kIsaRamBase ? base : kIsaRamBase) + 4095u) & ~4095ULL;
    end = (end < kIsaRamEnd ? end : kIsaRamEnd) & ~4095ULL;
    if (end <= base || end - base <= g_isa_ram_end - g_isa_ram) return;
    g_isa_ram = base;
    g_isa_ram_end = end;
}

// The loader's tables can be in this memory, so it joins the map after they are read.
void add_isa_ram() {
    if (g_isa_ram_end > g_isa_ram) g_mem.add(g_isa_ram, g_isa_ram_end - g_isa_ram);
}
hal::BootModule g_boot_modules[hal::kMaxBootModules];

inline void outb(uint16_t port, uint8_t val) { asm volatile("outb %0, %1" : : "a"(val), "Nd"(port)); }
inline uint8_t inb(uint16_t port) { uint8_t v; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
inline void outw(uint16_t port, uint16_t val) { asm volatile("outw %0, %1" : : "a"(val), "Nd"(port)); }
inline void io_wait() { outb(0x80, 0); }

uint64_t g_acpi_lapic_addr = 0;
uint64_t g_ioapic_base = 0;
uint64_t g_pcie_ecam_base = 0;
uint8_t  g_pcie_ecam_start_bus = 0;
uint8_t  g_pcie_ecam_end_bus = 0;
hal::x86::IoApic g_ioapic{};
hal::x86::Lapic g_lapic{};
uint32_t boot_apic_id();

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
    g_pcie_ecam_start_bus = static_cast<uint8_t>(g_acpi.ecam_start_bus);
    g_pcie_ecam_end_bus = static_cast<uint8_t>(g_acpi.ecam_end_bus);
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

bool irq_enable(hal::IrqId irq) {
    if (irq >= hal::x86::g_msi_first_irq) {
        return g_lapic.active(); // Edge-triggered MSI/MSI-X delivered directly to LAPIC
    }
    if (g_ioapic.active()) return g_ioapic.open(irq);
    if (irq >= 16u) return false;
    if (irq < 8) {
        outb(kPic1Data, static_cast<uint8_t>(inb(kPic1Data) & ~(1u << irq)));
    } else {
        outb(kPic1Data, static_cast<uint8_t>(inb(kPic1Data) & ~(1u << kPicCascadeIrq)));
        outb(kPic2Data, static_cast<uint8_t>(inb(kPic2Data) & ~(1u << (irq - 8))));
    }
    return true;
}

bool g_has_com1 = false;
bool g_vga_console = false;
hal::x86::VgaText<0xB8000u> g_vga;
bool g_boot_efi = false;
uint64_t g_gop_fb_phys = 0;
uint32_t g_gop_fb_w = 0, g_gop_fb_h = 0, g_gop_fb_pitch = 0, g_gop_fb_bpp = 0;
const char* g_fb_source = nullptr; // firmware protocol that described it
uint64_t g_early_fb_va = 0;

extern char g_cmdline[256];

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset);
void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, uint32_t val);

void serial_init() {
    if (g_vga_console || hal::cmdline_has(g_cmdline, "noserial") || hal::cmdline_has(g_cmdline, "console=fb")) {
        g_has_com1 = false;
        return;
    }
    if (g_boot_efi) {
        // Do not auto-use COM1 on bare-metal UEFI systems (many boards have an unwired
        // Super-I/O UART at 0x3F8). Require explicit console=com1/ttyS0/serial, or allow
        // headless (no GOP) and QEMU (host bridge subsys vendor 0x1AF4) virtual serial.
        const bool is_qemu = (pci_read32(0, 0, 0, 0x2C) & 0xFFFFu) == 0x1AF4u;
        const bool want_serial = hal::cmdline_has(g_cmdline, "console=com1") ||
                                 hal::cmdline_has(g_cmdline, "console=ttyS0") ||
                                 hal::cmdline_has(g_cmdline, "console=serial") ||
                                 (g_gop_fb_phys == 0) || is_qemu;
        if (!want_serial) {
            g_has_com1 = false;
            return;
        }
    }
    outb(kCom1 + kUartScr, 0xA5);
    g_has_com1 = (inb(kCom1 + kUartScr) == 0xA5);
    if (!g_has_com1) return;
    outb(kCom1 + kUartIer, 0); outb(kCom1 + kUartLcr, kUartLcrDlab);
    outb(kCom1 + kUartDll, 1); outb(kCom1 + kUartDlm, 0);
    outb(kCom1 + kUartLcr, kUartLcr8); outb(kCom1 + kUartFcr, kUartFcrStart); outb(kCom1 + kUartMcr, kUartMcrStart);
}

void serial_putc_raw(char c) {
    if (!g_has_com1) return;
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if ((inb(kCom1 + kUartLsr) & kUartLsrThre) != 0) break;
    }
    outb(kCom1, static_cast<uint8_t>(c));
}

void early_fb_putc(char c);

void console_putc(char c) {
    if (c == '\n') serial_putc_raw('\r');
    serial_putc_raw(c);
    early_fb_putc(c);
}

uint8_t g_console_lock = 0;

void console_write(const char* str, size_t len) {
    while (__atomic_test_and_set(&g_console_lock, __ATOMIC_ACQUIRE)) {
        asm volatile("pause");
    }
    for (size_t i = 0; i < len; ++i) console_putc(str[i]);
    __atomic_clear(&g_console_lock, __ATOMIC_RELEASE);
}

void console_write_screen(const char* str, size_t len) {
    while (__atomic_test_and_set(&g_console_lock, __ATOMIC_ACQUIRE)) {
        asm volatile("pause");
    }
    for (size_t i = 0; i < len; ++i) early_fb_putc(str[i]);
    __atomic_clear(&g_console_lock, __ATOMIC_RELEASE);
}

struct [[gnu::packed]] DescriptorPtr64 { uint16_t limit; uint64_t base; };
struct [[gnu::packed]] DescriptorPtr32 { uint16_t limit; uint32_t base; };
struct [[gnu::packed]] Tss64 {
    uint32_t reserved0; uint64_t rsp0, rsp1, rsp2, reserved1, ist[7], reserved2;
    uint16_t reserved3, iomap_base;
    uint8_t  iomap[8193]; // task_grant_io; the byte after the map denies, as the SDM asks
    uint8_t  iomap_ranges[8193]; // aspace_io_allow, loaded per address space
};

struct TrapFrame64;

struct alignas(4096) Cpu {
    // Offsets used by trap.S through %gs.
    uint32_t id;               // %gs:0
    uint32_t hw_id;            // %gs:4  APIC id
    uint64_t kstack_top;       // %gs:8
    uint64_t user_rsp_scratch; // %gs:16 user RSP during syscall entry
    Cpu* self;                 // %gs:24

    TrapFrame64* task;
    hal::TaskContext* ctx;
    hal::AspaceId aspace;        // address space of the current task
    hal::AspaceId loaded_aspace; // address space in CR3
    hal::TlbGenerations tlb;
    bool tss_io_open;
    hal::x86::IoLoaded io_loaded;
    bool vmx_active;
    uint64_t loaded_vmcs_pa;
    volatile uint64_t vmcs_clear_req;
    uint64_t timer_deadline; // absolute HPET ticks for Atom C2
    uint64_t clock_checked; // of CycleClock::check()
    hal::x86::MsiVectors msi;
    hal::x86::AmdSvm::CpuAsids svm_asids;
    hal::x86::IntelVmx::CpuVpids vmx_vpids;
    hal::Vcpu* last_vcpu;
    uint64_t gdt[7]; // null, kernel code/data, user data/code, TSS (two slots)
    Tss64 tss;
    alignas(16) uint8_t stack[16384]; // secondary boot stack, then trap stack
    alignas(16) uint8_t fault_stack[4096]; // NMI, double fault, machine check
    alignas(4096) uint8_t svm_hsave[4096];
    alignas(4096) uint8_t svm_host_vmcb[4096];
};
static_assert(__builtin_offsetof(Cpu, id) == 0 && __builtin_offsetof(Cpu, kstack_top) == 8 &&
              __builtin_offsetof(Cpu, user_rsp_scratch) == 16 && __builtin_offsetof(Cpu, self) == 24);

hal::PerCpu<Cpu> g_cpu;
bool g_gs_base_ready = false;

uint32_t boot_apic_id() { return g_cpu[0].hw_id; }

inline Cpu& this_cpu() {
    if (!g_gs_base_ready) return g_cpu[0];
    Cpu* c;
    asm volatile("movq %%gs:24, %0" : "=r"(c));
    return *c;
}

hal::CpuId current_cpu_id() { return this_cpu().id; }

enum class IoMode : uint8_t { kNone, kAll, kRanges };

void tss_set_io_bitmap(Cpu& c, IoMode mode) {
    c.tss_io_open = mode != IoMode::kNone;
    c.tss.iomap_base = mode == IoMode::kAll      ? static_cast<uint16_t>(__builtin_offsetof(Tss64, iomap))
                     : mode == IoMode::kRanges ? static_cast<uint16_t>(__builtin_offsetof(Tss64, iomap_ranges))
                                               : static_cast<uint16_t>(sizeof(Tss64));
}

void init_cpu_record(Cpu& c, uint32_t id, uint32_t hw_id) {
    c.id = id;
    c.hw_id = hw_id;
    c.self = &c;
    c.kstack_top = reinterpret_cast<uint64_t>(&c.stack[sizeof(c.stack)]);
    c.aspace = hal::kInvalidAspace;
    c.loaded_aspace = 0xFFFFFFFFu;

    c.tss.rsp0 = c.kstack_top;
    c.tss.ist[0] = reinterpret_cast<uint64_t>(&c.fault_stack[sizeof(c.fault_stack)]);
    // Pre-initialize the allowed I/O bitmap once and toggle iomap_base in O(1).
    c.tss.iomap[8192] = 0xFFu;
    __builtin_memset(c.tss.iomap_ranges, 0xFF, sizeof(c.tss.iomap_ranges));
    auto deny = [&](uint16_t port) { c.tss.iomap[port >> 3] |= static_cast<uint8_t>(1u << (port & 7u)); };
    for (uint16_t p = kPic1Cmd; p <= kPic1Data; ++p) deny(p);
    for (uint16_t p = kPitCh0; p <= kPitCmd; ++p) deny(p);
    for (uint16_t p = kCmosIndex; p <= kCmosData; ++p) deny(p);
    for (uint16_t p = kPic2Cmd; p <= kPic2Data; ++p) deny(p);
    for (uint16_t p = kPciConfigAddr; p <= kPciConfigEnd; ++p) deny(p);
    c.tss.iomap_base = static_cast<uint16_t>(sizeof(Tss64));

    c.gdt[1] = 0x00AF9A000000FFFFULL;
    c.gdt[2] = 0x00CF92000000FFFFULL;
    c.gdt[3] = 0x00CFF2000000FFFFULL;
    c.gdt[4] = 0x00AFFA000000FFFFULL;
    const uint64_t base = reinterpret_cast<uint64_t>(&c.tss), limit = sizeof(Tss64) - 1;
    c.gdt[5] = (limit & 0xFFFFULL) | ((base & 0xFFFFFFULL) << 16) |
               (0x89ULL << 40) | (((limit >> 16) & 0xFULL) << 48) | (((base >> 24) & 0xFFULL) << 56);
    c.gdt[6] = (base >> 32) & 0xFFFFFFFFULL;
}

// Loads the calling CPU's own GDT and TSS.
void load_gdt_and_tss(Cpu& c) {
    const DescriptorPtr64 ptr{sizeof(c.gdt) - 1, reinterpret_cast<uint64_t>(&c.gdt[0])};
    hal_gdt_flush(reinterpret_cast<uint64_t>(&ptr));
    asm volatile("ltr %%ax" : : "a"(static_cast<uint16_t>(0x28)));
}

alignas(4096) uint64_t g_kern_pml4[512];
alignas(4096) uint64_t g_kern_pdpt[512];
alignas(4096) uint64_t g_kern_pd[4][512];
alignas(4096) uint64_t g_kern_pt0[512]; // 4 KiB leaves for [0..2 MiB) so page 0 stays unmapped (NULL guard)

const hal::KernelCallbacks* g_callbacks = nullptr;

// Per-process PML4 -> PDPT -> PD (user window at PDPT[64]); deeper tables are allocated on demand.
// With PCIDs the ID is the PCID; tlb_gen tells a CPU whether its cached entries for it are stale.
struct AspaceRec {
    uint64_t* pml4;
    uint64_t* pdpt;
    uint64_t* pd;
    uint64_t tlb_gen;
    bool io_allowed;
    hal::x86::IoGrant io_ranges;
};
hal::AspaceRegistry<AspaceRec> g_aspaces;
bool g_nxe_enabled = false;
bool g_pat_wc = false;
bool g_pcid_enabled = false;
uint64_t g_bsp_cr4 = 0;
uint64_t g_xsave_mask = 0; // non-zero when CR4.OSXSAVE + XCR0 are active
bool g_has_xsaveopt = false;

inline void write_xcr0(uint64_t val) {
    asm volatile("xsetbv" : : "c"(0u), "a"(static_cast<uint32_t>(val)),
                 "d"(static_cast<uint32_t>(val >> 32)) : "memory");
}
hal::PhysAddr g_kernel_identity_limit = 0x100000000ULL; // end of the identity map
alignas(4096) uint64_t g_direct_pdpt[512]; // the first 512 GiB
uint64_t* g_ap_pml4 = g_kern_pml4; // a starting CPU can only load a table below 4 GiB

extern "C" const uint8_t __ImageBase[];

// End of the RAM, the kernel image and the boot stack, at most 64 GiB.
uint64_t boot_memory_end() {
    uint64_t end = reinterpret_cast<uint64_t>(__builtin_frame_address(0)) + 4096u;
    for (const hal::MemRegion& r : g_mem)
        if (r.base + r.size > end) end = r.base + r.size;
    const uint64_t image = reinterpret_cast<uint64_t>(&__ImageBase[0]);
    if (image >= 0x100000000ULL) { // loaded by UEFI, with its PE header
        const auto u32_at = [](uint64_t a) { return *reinterpret_cast<const uint32_t*>(a); };
        const uint64_t e = image + u32_at(image + u32_at(image + 0x3Cu) + 0x50u);
        if (e > end) end = e;
    }
    return end < 0x1000000000ULL ? end : 0x1000000000ULL;
}

struct PageFmt {
    bool kGiant;
    uint64_t table(uint64_t pa) const { return pa | 3u; }                            // P | RW
    uint64_t block(uint64_t pa) const { return pa | 3u | (1u << 7) | (1u << 8); }    // P | RW | PS | G
    bool valid(uint64_t e) const { return (e & 1u) != 0; }
    uint64_t* next(uint64_t e) const {
        return (e & 0x81u) == 1u ? reinterpret_cast<uint64_t*>(e & 0x000FFFFFFFFFF000ULL) : nullptr;
    }
};

bool g_giant_pages = false;

// The first 64 GiB above kDirectBase share the identity map's entries.
void map_all_ram(bool has_1g) {
    g_giant_pages = has_1g;
    g_mem.clip(kDirectMax);
    for (uint64_t g = 0; g < (kIdentityMax >> 30); ++g) g_direct_pdpt[g] = g_kern_pdpt[g];
    g_kern_pml4[256] = PageFmt{has_1g}.table(reinterpret_cast<uint64_t>(&g_direct_pdpt[0]));
    const uint64_t mapped = has_1g ? kIdentityMax : g_kernel_identity_limit;
    hal::map_direct(g_mem, &g_kern_pml4[256], mapped >> 30, 1ULL << 32, PageFmt{has_1g});
}

bool direct_mapped(hal::PhysAddr pa) { return pa < kDirectMax && hal::direct_mapped(&g_kern_pml4[256], pa, PageFmt{true}); }

void init_paging() {
    constexpr uint64_t kPresent = 1ULL << 0;
    constexpr uint64_t kRw      = 1ULL << 1;
    constexpr uint64_t kPcd     = 1ULL << 4;
    constexpr uint64_t kPs2M    = 1ULL << 7;
    constexpr uint64_t kGlobal  = 1ULL << 8;

    // Cache IA32_EFER.NXE once instead of running rdmsr on every aspace_map_page.
    uint32_t efer_lo = 0, efer_hi = 0;
    asm volatile("rdmsr" : "=a"(efer_lo), "=d"(efer_hi) : "c"(hw::kMsrEfer));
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
    // Split [0..2 MiB) into 4 KiB pages with page 0 unmapped to catch kernel NULL dereferences.
    g_kern_pt0[0] = 0;
    for (uint64_t i = 1; i < 512; ++i) {
        g_kern_pt0[i] = (i << 12) | kPresent | kRw | kGlobal;
    }
    g_kern_pd[0][0] = reinterpret_cast<uint64_t>(&g_kern_pt0[0]) | kPresent | kRw;
    // Identity-map [4 GiB, 64 GiB) via 1 GiB global pages for >4 GiB RAM, ACPI, and PCIe64/GOP BARs.
    if (has_1g) {
        for (uint64_t g = 4; g < 64; ++g) {
            g_kern_pdpt[g] = (g << 30) | kPresent | kRw | kPs2M | kGlobal;
        }
        g_kernel_identity_limit = 0x1000000000ULL; // 64 GiB
    } else if (const uint64_t gib = (boot_memory_end() + 0x3FFFFFFFULL) >> 30; gib > 4) {
        auto* pd = static_cast<uint64_t*>(g_mem.alloc((gib - 4u) * 4096u, 0x100000000ULL));
        for (uint64_t g = 4; pd && g < gib; ++g, pd += 512) {
            g_kern_pdpt[g] = reinterpret_cast<uint64_t>(pd) | kPresent | kRw;
            for (uint64_t i = 0; i < 512; ++i) pd[i] = ((g << 30) | (i << 21)) | kPresent | kRw | kPs2M | kGlobal;
            g_kernel_identity_limit = (g + 1u) << 30;
        }
    }
    // Mark Local APIC (0xFEE00000), I/O APICs, HPET, and PCIe ECAM (<4 GiB) uncacheable (PCD).
    g_kern_pd[3][(0xFEE00000ULL - 0xC0000000ULL) >> 21] |= kPcd;
    hal::acpi_each_ioapic(g_acpi, [](uint32_t pa, uint32_t) { g_kern_pd[pa >> 30][(pa >> 21) & 511u] |= kPcd; });
    if (g_acpi.hpet_base != 0) {
        if (g_acpi.hpet_base < 0x100000000ULL) {
            g_kern_pd[g_acpi.hpet_base >> 30][(g_acpi.hpet_base >> 21) & 511u] |= kPcd;
        } else if (g_acpi.hpet_base < g_kernel_identity_limit) {
            g_kern_pdpt[g_acpi.hpet_base >> 30] |= kPcd;
        }
    }
    if (reinterpret_cast<uint64_t>(g_acpi.dmar) + g_acpi.dmar_len > g_kernel_identity_limit) g_acpi.dmar = nullptr;
    if (reinterpret_cast<uint64_t>(g_acpi.ivrs) + g_acpi.ivrs_len > g_kernel_identity_limit) g_acpi.ivrs = nullptr;
    if (reinterpret_cast<uint64_t>(g_acpi.madt) + g_acpi.madt_len > g_kernel_identity_limit) g_acpi.madt = nullptr;
    hal::x86::vtd_units(g_acpi.dmar, g_acpi.dmar_len, [](uint64_t base) {
        if (base < 0x100000000ULL) g_kern_pd[base >> 30][(base >> 21) & 511u] |= kPcd;
    });
    hal::x86::ivrs_units(g_acpi.ivrs, g_acpi.ivrs_len, [](uint64_t base, uint16_t, uint16_t) {
        if (base < 0x100000000ULL) {
            g_kern_pd[base >> 30][(base >> 21) & 511u] |= kPcd;
        } else if (base < g_kernel_identity_limit) {
            g_kern_pdpt[base >> 30] |= kPcd;
        }
    });
    // ECAM: 1 MiB per bus over the MCFG bus range; disable it if it is not fully identity-mapped.
    if (g_pcie_ecam_base != 0) {
        const uint64_t lo = g_pcie_ecam_base + (static_cast<uint64_t>(g_pcie_ecam_start_bus) << 20);
        const uint64_t hi = g_pcie_ecam_base + ((static_cast<uint64_t>(g_pcie_ecam_end_bus) + 1u) << 20);
        if (g_pcie_ecam_end_bus < g_pcie_ecam_start_bus || hi > g_kernel_identity_limit) {
            g_pcie_ecam_base = 0;
        } else {
            for (uint64_t a = lo & ~0x1FFFFFULL; a < hi; a += 0x200000ULL) {
                if (a < 0x100000000ULL) {
                    g_kern_pd[a >> 30][(a >> 21) & 511u] |= kPcd;
                } else {
                    g_kern_pdpt[a >> 30] |= kPcd;
                    a = (a | 0x3FFFFFFFULL) - 0x1FFFFFULL;
                }
            }
        }
    }
    // Map GOP framebuffer for early_fb_putc and mark its pages uncacheable (PCD) so
    // early console writes hit VRAM immediately instead of sitting in CPU write-back cache.
    if (g_gop_fb_phys != 0) {
        const uint64_t fb_sz = (g_gop_fb_pitch > 0 && g_gop_fb_h > 0)
                             ? static_cast<uint64_t>(g_gop_fb_pitch) * g_gop_fb_h
                             : 0x200000ULL;
        if (g_gop_fb_phys < g_kernel_identity_limit) {
            g_early_fb_va = g_gop_fb_phys;
            const uint64_t lo = g_gop_fb_phys & ~0x1FFFFFULL;
            const uint64_t hi = (g_gop_fb_phys + fb_sz + 0x1FFFFFULL) & ~0x1FFFFFULL;
            for (uint64_t a = lo; a < hi && a < g_kernel_identity_limit; a += 0x200000ULL) {
                if (a < 0x100000000ULL) {
                    g_kern_pd[a >> 30][(a >> 21) & 511u] |= kPcd;
                } else {
                    g_kern_pdpt[a >> 30] |= kPcd;
                    a = (a | 0x3FFFFFFFULL) - 0x1FFFFFULL;
                }
            }
        } else if (has_1g) {
            constexpr uint64_t kEarlyFbPdptIdx = kDevPdptFirst + kDevPdptCount; // after the user and device windows
            const uint64_t aligned = g_gop_fb_phys & ~((1ULL << 30) - 1ULL);
            g_kern_pdpt[kEarlyFbPdptIdx] = aligned | kPresent | kRw | kPs2M | kGlobal | kPcd;
            g_early_fb_va = (kEarlyFbPdptIdx << 30) + (g_gop_fb_phys - aligned);
        }
    }
    map_all_ram(has_1g);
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
    bool has_xsave = false;
    if (max_leaf >= 1u) {
        uint32_t a1 = 1u, b1 = 0, c1 = 0, d1 = 0;
        asm volatile("cpuid" : "+a"(a1), "=b"(b1), "=c"(c1), "=d"(d1));
        has_xsave = (c1 & (1u << 26)) != 0;
    }
    if (max_leaf >= 7u) {
        uint32_t a7 = 7u, b7 = 0, c7 = 0, d7 = 0;
        asm volatile("cpuid" : "+a"(a7), "=b"(b7), "+c"(c7), "+d"(d7));
        if (b7 & (1u << 7))  cr4 |= (1ULL << 20); // CR4.SMEP
        if (b7 & (1u << 20)) cr4 |= (1ULL << 21); // CR4.SMAP
        if (d7 & (1u << 10)) g_vm_md_clear = 1u;  // MD_CLEAR (VERW clears CPU buffers)
        if (d7 & (1u << 28)) {                    // L1D_FLUSH (IA32_FLUSH_CMD)
            uint64_t arch_cap = 0;
            if (d7 & (1u << 29)) {                // IA32_ARCH_CAPABILITIES
                uint32_t ac_lo = 0, ac_hi = 0;
                asm volatile("rdmsr" : "=a"(ac_lo), "=d"(ac_hi) : "c"(hw::kMsrArchCapabilities));
                arch_cap = (static_cast<uint64_t>(ac_hi) << 32) | ac_lo;
            }
            constexpr uint64_t kRdclNo = 1ULL << 0, kSkipL1dflVmentry = 1ULL << 3;
            if ((arch_cap & (kRdclNo | kSkipL1dflVmentry)) == 0ULL) g_vm_l1d_flush = 1u;
        }
    }
    if (has_xsave && max_leaf >= 0xDu) {
        cr4 |= (1ULL << 18); // CR4.OSXSAVE
    }
    g_bsp_cr4 = cr4;
    asm volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
    if (cr4 & (1ULL << 18)) {
        uint32_t ad = 0xDu, bd = 0, cd = 0, dd = 0;
        asm volatile("cpuid" : "+a"(ad), "=b"(bd), "+c"(cd), "=d"(dd));
        uint64_t want = 0x3ULL; // x87 | SSE
        if (ad & (1u << 2)) want |= (1ULL << 2); // AVX (YMM)
        if ((ad & 0xE0u) == 0xE0u) want |= 0xE0ULL; // AVX-512 (opmask | ZMM_Hi256 | Hi16_ZMM)
        auto try_xcr0 = [](uint64_t mask) -> bool {
            write_xcr0(mask);
            uint32_t a = 0xDu, b = 0, c = 0, d = 0;
            asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
            return b <= sizeof(hal::TaskContext::fpu);
        };
        if (!try_xcr0(want)) {
            want &= ~0xE0ULL; // drop AVX-512 if buffer too small
            if (!try_xcr0(want)) {
                want = 0x3ULL;
                if (!try_xcr0(want)) want = 0;
            }
        }
        g_xsave_mask = want;
        if (g_xsave_mask) {
            uint32_t a1 = 0xDu, b1 = 0, c1 = 1u, d1 = 0;
            asm volatile("cpuid" : "+a"(a1), "=b"(b1), "+c"(c1), "=d"(d1));
            g_has_xsaveopt = (a1 & 1u) != 0;
        } else {
            cr4 &= ~(1ULL << 18);
            g_bsp_cr4 = cr4;
            asm volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
        }
    }
    asm volatile("fninit" ::: "memory");
    g_cpu[0].loaded_aspace = 0;
}

uint64_t* zeroed_table() {
    const hal::PhysAddr pa = g_callbacks && g_callbacks->alloc_pt_page ? g_callbacks->alloc_pt_page() : 0;
    if (!pa) return nullptr;
    auto* t = reinterpret_cast<uint64_t*>(phys_ptr(pa));
    for (size_t i = 0; i < 512; ++i) t[i] = 0;
    return t;
}

void free_table(const void* t) {
    if (t && g_callbacks && g_callbacks->free_pt_page) g_callbacks->free_pt_page(ptr_phys(t));
}

const hal::x86::IoMapPages& io_map_pages() {
    static const hal::x86::IoMapPages pages{
        phys_ptr,
        []() -> hal::PhysAddr { return g_callbacks && g_callbacks->alloc_pt_page ? g_callbacks->alloc_pt_page() : 0; },
        [](hal::PhysAddr pa) { if (g_callbacks && g_callbacks->free_pt_page) g_callbacks->free_pt_page(pa); },
    };
    return pages;
}

hal::AspaceId aspace_create() {
    constexpr uint64_t kPresent = 1ULL << 0;
    constexpr uint64_t kRw      = 1ULL << 1;
    constexpr uint64_t kUser    = 1ULL << 2;
    const hal::AspaceId id = g_aspaces.alloc();
    if (id == hal::kInvalidAspace) return id;
    uint64_t* pml4 = zeroed_table();
    uint64_t* pdpt = pml4 ? zeroed_table() : nullptr;
    uint64_t* pd = pdpt ? zeroed_table() : nullptr;
    if (!pd) {
        free_table(pdpt);
        free_table(pml4);
        g_aspaces.release(id);
        return hal::kInvalidAspace;
    }
    for (size_t i = 0; i < 512; ++i) pdpt[i] = g_kern_pdpt[i]; // PDPT[0..3] remain Ring-0 only (U=0)
    // PML4[0] has U=1 so Ring 3 can walk to PDPT[64] (0x1000000000), while PDPT[0..3] stay U=0.
    pml4[0] = ptr_phys(pdpt) | kPresent | kRw | kUser;
    pdpt[kUserPdptFirst] = ptr_phys(pd) | kPresent | kRw | kUser;
    for (size_t i = 256; i < 512; ++i) pml4[i] = g_kern_pml4[i];
    AspaceRec* r = g_aspaces.get(id);
    r->pml4 = pml4, r->pdpt = pdpt, r->pd = pd;
    __atomic_store_n(&r->tlb_gen, hal::TlbGenerations::next(), __ATOMIC_RELEASE);
    return id;
}

void aspace_destroy(hal::AspaceId aspace) {
    AspaceRec* r = g_aspaces.get(aspace);
    if (!r) return;
    Cpu& me = this_cpu();
    if (me.loaded_aspace == aspace) {
        me.loaded_aspace = 0;
        asm volatile("mov %0, %%cr3" : : "r"(reinterpret_cast<uint64_t>(&g_kern_pml4[0])) : "memory");
    }
    // PDs of the user and the device window, each with its PTs.
    for (size_t e = kUserPdptFirst; e < kDevPdptFirst + kDevPdptCount; ++e) {
        if ((r->pdpt[e] & 1ULL) == 0) continue;
        auto* pd = reinterpret_cast<uint64_t*>(phys_ptr(r->pdpt[e] & 0x000FFFFFFFFFF000ULL));
        for (size_t d = 0; d < 512; ++d) {
            if ((pd[d] & 1ULL) != 0) free_table(reinterpret_cast<void*>(phys_ptr(pd[d] & 0x000FFFFFFFFFF000ULL)));
        }
        free_table(pd);
    }
    free_table(r->pdpt);
    free_table(r->pml4);
    {
        hal::x86::IoMapGuard g;
        r->io_ranges.release(io_map_pages());
    }
    for (uint32_t c = 0; c < g_cpu.count(); ++c) {
        if (g_cpu[c].loaded_aspace == aspace) g_cpu[c].loaded_aspace = 0xFFFFFFFFu;
    }
    g_aspaces.release(aspace);
}

uint64_t* walk_or_alloc_pte(hal::AspaceId aspace, hal::VirtAddr va, bool allocate) {
    const AspaceRec* r = g_aspaces.get(aspace);
    if (!r) return nullptr;
    const uint64_t off = static_cast<uint64_t>(va - kUserVirtBase);
    const size_t pdpt_off = static_cast<size_t>(off >> 30); // 0 = the first GiB of the user window
    const size_t pd_idx   = static_cast<size_t>((off >> 21) & 0x1FFu);
    const size_t pt_idx   = static_cast<size_t>((off >> 12) & 0x1FFu);

    uint64_t* pd = nullptr;
    if (pdpt_off == 0) {
        pd = r->pd;
    } else if (pdpt_off < kUserPdptCount + kDevPdptCount) {
        uint64_t& pdpte = r->pdpt[kUserPdptFirst + pdpt_off];
        if ((pdpte & 1ULL) == 0) {
            if (!allocate || !g_callbacks || !g_callbacks->alloc_pt_page) return nullptr;
            const hal::PhysAddr pd_pa = g_callbacks->alloc_pt_page();
            if (pd_pa == 0) return nullptr;
            auto* p = reinterpret_cast<uint64_t*>(phys_ptr(pd_pa));
            for (size_t i = 0; i < 512; ++i) p[i] = 0;
            pdpte = static_cast<uint64_t>(pd_pa) | 0x7ULL; // Present | RW | User
        }
        pd = reinterpret_cast<uint64_t*>(phys_ptr(pdpte & 0x000FFFFFFFFFF000ULL));
    } else {
        return nullptr;
    }

    uint64_t& pde = pd[pd_idx];
    if ((pde & 1ULL) == 0) {
        if (!allocate || !g_callbacks || !g_callbacks->alloc_pt_page) return nullptr;
        const hal::PhysAddr pt_pa = g_callbacks->alloc_pt_page();
        if (pt_pa == 0) return nullptr;
        auto* p = reinterpret_cast<uint64_t*>(phys_ptr(pt_pa));
        for (size_t i = 0; i < 512; ++i) p[i] = 0;
        pde = static_cast<uint64_t>(pt_pa) | 0x7ULL; // Present | RW | User
    }
    auto* pt = reinterpret_cast<uint64_t*>(phys_ptr(pde & 0x000FFFFFFFFFF000ULL));
    return &pt[pt_idx];
}

bool aspace_query_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr* out_pa, uint32_t* out_flags) {
    if ((va & 0xFFF) != 0) return false;
    if (va < kUserVirtBase || va >= kDevVirtBase + kDevVirtSize) return false;
    const uint64_t* pte_ptr = walk_or_alloc_pte(aspace, va, false);
    if (!pte_ptr || (*pte_ptr & 1ULL) == 0) return false;
    const uint64_t pte = *pte_ptr;
    if (out_pa) *out_pa = static_cast<hal::PhysAddr>(pte & 0x000FFFFFFFFFF000ULL);
    if (out_flags) {
        uint32_t f = hal::kMapRead;
        if (pte & (1ULL << 1)) f |= hal::kMapWrite;
        if (pte & (1ULL << 4)) f |= hal::kMapDevice;
        if (pte & (1ULL << 3)) f |= hal::kMapDevice | hal::kMapWriteCombine;
        if ((pte & (1ULL << 63)) == 0) f |= hal::kMapExec;
        *out_flags = f;
    }
    return true;
}

// Publishes a changed page of r: invalidated here, stale on every other CPU until it flushes the PCID.
void tlb_page_changed(AspaceRec* r, hal::AspaceId aspace, hal::VirtAddr va) {
    Cpu& me = this_cpu();
    if (g_pcid_enabled) {
        const uint64_t gen = hal::TlbGenerations::next();
        const uint64_t prev = __atomic_exchange_n(&r->tlb_gen, gen, __ATOMIC_ACQ_REL);
        if (me.loaded_aspace == aspace) me.tlb.advance(aspace, prev, gen);
    }
    if (me.loaded_aspace == aspace) asm volatile("invlpg (%0)" : : "r"(va) : "memory");
}

bool aspace_map_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr pa, uint32_t flags) {
    if ((va & 0xFFF) != 0 || (pa & 0xFFF) != 0) return false;
    if (va < kUserVirtBase || va >= kDevVirtBase + kDevVirtSize) return false;
    AspaceRec* r = g_aspaces.get(aspace);
    if (!r) return false;

    uint64_t* pt_entry = walk_or_alloc_pte(aspace, va, flags != 0);
    if (!pt_entry) {
        return (flags == 0); // Unmapping a non-existent PT entry is a no-op
    }
    if (flags == 0) {
        *pt_entry = 0;
        tlb_page_changed(r, aspace, va);
        return true;
    }

    uint64_t pte = pa | (1ULL << 0) | (1ULL << 2); // Present | User
    if (flags & hal::kMapWrite) pte |= (1ULL << 1);
    if (flags & hal::kMapDevice) {
        // PAT index 1 (PWT) is programmed to WC by init_pat(); index 2 (PCD) is UC-.
        pte |= ((flags & hal::kMapWriteCombine) && g_pat_wc) ? (1ULL << 3) : (1ULL << 4);
    }
    if ((flags & hal::kMapExec) == 0 && g_nxe_enabled) {
        pte |= (1ULL << 63);
    }

    *pt_entry = pte;
    tlb_page_changed(r, aspace, va);
    return true;
}

void aspace_switch(hal::AspaceId aspace) {
    Cpu& me = this_cpu();
    if (me.loaded_aspace == aspace) return;
    me.loaded_aspace = aspace;
    uint64_t cr3 = reinterpret_cast<uint64_t>(&g_kern_pml4[0]);
    if (AspaceRec* r = g_aspaces.get(aspace)) {
        cr3 = ptr_phys(r->pml4);
        if (g_pcid_enabled) {
            cr3 |= static_cast<uint64_t>(aspace);
            // NOFLUSH keeps the cached entries of this PCID.
            if (!me.tlb.take(aspace, __atomic_load_n(&r->tlb_gen, __ATOMIC_ACQUIRE))) cr3 |= (1ULL << 63);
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
    fast_copy(reinterpret_cast<void*>(phys_ptr(pa)), src, len);
}

void phys_zero(hal::PhysAddr pa, size_t len) {
    fast_zero(reinterpret_cast<void*>(phys_ptr(pa)), len);
}

void cache_clean(hal::PhysAddr pa, size_t len) { hal::x86::cache_clean_va(phys_ptr(pa), len); }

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

void init_machine_check(uint32_t cpu) {
    if (!hal::x86::mca_init(console_putc, cpu)) return;
    uint64_t cr4 = 0;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    asm volatile("mov %0, %%cr4" : : "r"(cr4 | hal::x86::kCr4Mce) : "memory");
}

constexpr uint32_t kFaultStackVectors[3] = {hal::x86::kVecNmi, hal::x86::kVecDoubleFault, hal::x86::kVecMachineCheck};

void init_idt_and_pic() {
    for (uint32_t v = 0; v < 32; ++v)
        set_idt_gate(static_cast<uint8_t>(v), reinterpret_cast<void (*)()>(reinterpret_cast<uintptr_t>(hal_exception_entries + v * 16u)), v == 3 ? 0xEE : 0x8E);
    for (const uint32_t* v = kFaultStackVectors; v != kFaultStackVectors + 3; ++v) g_idt[*v].ist = 1;
    for (uint32_t v = 0x20; v <= hal::x86::kMsiLastVector; ++v) {
        set_idt_gate(static_cast<uint8_t>(v), reinterpret_cast<void (*)()>(reinterpret_cast<uintptr_t>(hal_vector_entries + (v - 0x20) * 16u)), 0x8E);
    }
    set_idt_gate(0x80, hal_int80_entry, 0xEE);
    set_idt_gate(0xF0, hal_ipi_entry, 0x8E);
    set_idt_gate(0xF1, hal_lapic_timer_entry, 0x8E);
    set_idt_gate(0xFF, hal_spurious_entry, 0x8E);

    g_idt_ptr.limit = sizeof(g_idt) - 1;
    g_idt_ptr.base = reinterpret_cast<uint64_t>(&g_idt[0]);
    asm volatile("lidt %0" : : "m"(g_idt_ptr));

    outb(kPic1Cmd, kPicIcw1 | kPicIcw1Icw4); io_wait();
    outb(kPic2Cmd, kPicIcw1 | kPicIcw1Icw4); io_wait();
    outb(kPic1Data, 0x20); io_wait();
    outb(kPic2Data, 0x28); io_wait();
    outb(kPic1Data, 1u << kPicCascadeIrq); io_wait();
    outb(kPic2Data, kPicCascadeIrq); io_wait();
    outb(kPic1Data, kPicIcw4X86); io_wait();
    outb(kPic2Data, kPicIcw4X86); io_wait();
    outb(kPic1Data, 0xFE);
    outb(kPic2Data, 0xFF);
}

inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo = 0, hi = 0;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

inline void wrmsr(uint32_t msr, uint64_t val) {
    asm volatile("wrmsr" : : "c"(msr), "a"(static_cast<uint32_t>(val)), "d"(static_cast<uint32_t>(val >> 32)));
}

void init_cpu_gs(Cpu& c) {
    wrmsr(hw::kMsrGsBase, reinterpret_cast<uint64_t>(&c)); // IA32_GS_BASE (kernel active in Ring 0)
    wrmsr(hw::kMsrKernelGsBase, 0ULL);                     // IA32_KERNEL_GS_BASE (user GS = 0)
}

// IA32_PAT: power-on layout (WB, WT, UC-, UC) x2 with entry 1 changed to WC; same value on every CPU.
void init_pat() {
    uint32_t eax = 1, ebx = 0, ecx = 0, edx = 0;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if ((edx & (1u << 16)) == 0) return;
    wrmsr(hw::kMsrPat, 0x0007040600070106ULL);
    asm volatile("wbinvd" ::: "memory");
    g_pat_wc = true;
}

void init_syscall_msrs() {
    // Enable IA32_EFER.SCE (bit 0) for x86_64 syscall/sysret.
    wrmsr(hw::kMsrEfer, rdmsr(hw::kMsrEfer) | 1ULL);
    // IA32_STAR: syscall CS=0x08 (SS=0x10), sysretq CS=0x13+16=0x23 (SS=0x13+8=0x1B).
    wrmsr(hw::kMsrStar, (0x0013ULL << 48) | (0x0008ULL << 32));
    // IA32_LSTAR: 64-bit syscall entry point.
    wrmsr(hw::kMsrLstar, reinterpret_cast<uint64_t>(&hal_syscall_entry));
    // IA32_FMASK: no interrupt or single-step trap before the stack is switched, and no other flags of the program.
    wrmsr(hw::kMsrSfmask, 0x00047700ULL); // TF IF DF IOPL NT AC
}

// CPUs a machine without MADT reports through CPUID.
uint32_t cpuid_logical_cpus() {
    const hal::x86::CpuidRegs r = hal::x86::cpuid_native(nullptr, 1, 0);
    const uint32_t logical = (r.b >> 16) & 0xFFu;
    return (r.d & (1u << 28)) != 0 && logical >= 2 ? logical : 1u;
}

uint32_t g_unreachable_cpus = 0; // APIC ids that need x2APIC on a machine without it

// Numbers the CPUs, the boot CPU first, and allocates their records.
void init_cpu_records() {
    const uint32_t boot_id = g_lapic.id();
    g_cpu[0].hw_id = boot_id;
    const bool madt = g_acpi.cpu_count > 0 && g_acpi.madt;
    const uint32_t cap = madt ? g_acpi.cpu_count + 1u : cpuid_logical_cpus();
    if (cap <= 1u) return;
    auto* ids = static_cast<uint32_t*>(g_mem.alloc(cap * sizeof(uint32_t), g_kernel_identity_limit));
    if (!ids) return;
    uint32_t n = 0;
    if (madt) {
        n = hal::acpi_list_cpus(g_acpi, boot_id, g_lapic.x2apic() ? 0xFFFFFFFEu : hal::x86::Lapic::kMaxXapicId, ids, g_unreachable_cpus);
    } else {
        ids[n++] = boot_id;
        for (uint32_t id = 0; id < cap && n < cap; ++id) {
            if (id != boot_id) ids[n++] = id;
        }
    }
    if (reinterpret_cast<uint64_t>(g_kern_pml4) >= 0x100000000ULL) {
        g_ap_pml4 = static_cast<uint64_t*>(g_mem.alloc(sizeof(g_kern_pml4), 0x100000000ULL));
        for (size_t i = 0; g_ap_pml4 && i < 512; ++i) g_ap_pml4[i] = g_kern_pml4[i];
    }
    (void)g_cpu.grow(n, g_mem, g_kernel_identity_limit,
                     [&](uint32_t c, Cpu& rec) { init_cpu_record(rec, c, ids[c]); });
}

void init_ioapic() {
    if (g_ioapic_base == 0) return;
    // Mask legacy 8259A PIC completely and route hardware IRQs via ACPI IOAPIC.
    const uint8_t pic1 = inb(kPic1Data), pic2 = inb(kPic2Data);
    outb(kPic1Data, 0xFF);
    outb(kPic2Data, 0xFF);
    if (g_ioapic.init(g_acpi, g_cpu[0].hw_id, g_cpu[0].msi,
                      [](uint32_t pa) { return reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(pa)); },
                      [](size_t bytes) { return g_mem.alloc(bytes, g_kernel_identity_limit); })) return;
    outb(kPic1Data, pic1);
    outb(kPic2Data, pic2);
}

uint64_t g_pit_ticks = 0;
uint32_t g_pit_armed_delta = 0;
uint64_t g_tsc_base = 0;
uint64_t g_pit_per_tsc_fp32 = 0;
bool g_clock_from_pit = false; // no HPET and no usable cycle counter: only the ticks of the boot CPU tell the time
hal::x86::LapicTimer g_lapic_timer;
constinit const hal::x86::TscAndHpet g_clock_hw{g_hpet};
constinit hal::x86::TscClock g_clock{g_clock_hw};
alignas(4096) uint8_t g_vdso_page[4096]{};

void vdso_publish_clock(uint32_t mult, uint32_t shift, uint64_t cycles, uint64_t ticks) {
    auto* v = reinterpret_cast<abi::VdsoClockData*>(&g_vdso_page[0]);
    const uint32_t freq_hz = static_cast<uint32_t>(g_hpet.freq_hz);
    uint32_t mode = 0u, ns_mult = 0u, ns_shift = 0u, base_nsec = 0u;
    uint64_t base_sec = 0u;
    if (mult != 0u && freq_hz != 0u) {
        uint64_t q = (static_cast<uint64_t>(mult) * 1000000000ULL) / freq_hz;
        ns_shift = shift;
        while (q >= (1ULL << 32) && ns_shift > 0u) {
            q >>= 1;
            --ns_shift;
        }
        while (q != 0ULL && q < (1ULL << 31) && ns_shift < 63u) {
            q <<= 1;
            ++ns_shift;
        }
        if (q != 0ULL && q < (1ULL << 32)) {
            ns_mult = static_cast<uint32_t>(q);
            base_sec = ticks / freq_hz;
            const uint64_t rem = ticks % freq_hz;
            const uint64_t bus = (rem * 1000000ULL) / freq_hz;
            const uint64_t rem_us = (rem * 1000000ULL) % freq_hz;
            base_nsec = static_cast<uint32_t>(bus * 1000ULL + (rem_us * 1000ULL) / freq_hz);
            mode = static_cast<uint32_t>(abi::VdsoTscMode::kRdtscp);
        }
    }
    const uint32_t s = __atomic_load_n(&v->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&v->seq, s + 1u, __ATOMIC_RELEASE);
    v->tsc_mode = mode;
    v->ns_mult = ns_mult;
    v->ns_shift = ns_shift;
    v->base_nsec = base_nsec;
    v->base_cycles = cycles;
    v->base_sec = base_sec;
    __atomic_store_n(&v->magic, abi::kVdsoClockMagic, __ATOMIC_RELEASE);
    __atomic_store_n(&v->seq, s + 2u, __ATOMIC_RELEASE);
}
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
    constexpr uint16_t kCalTicks = 11932;
    const uint8_t p61 = static_cast<uint8_t>((inb(kPort61) & ~(kPort61Gate2 | kPort61Speaker)) | kPort61Gate2);
    outb(kPort61, static_cast<uint8_t>(p61 & ~kPort61Gate2));
    outb(kPitCmd, pit_channel(2) | kPitLowHigh | kPitOneShot);
    outb(kPitCh2, static_cast<uint8_t>(kCalTicks & 0xFFu));
    outb(kPitCh2, static_cast<uint8_t>((kCalTicks >> 8) & 0xFFu));
    outb(kPort61, p61);                                // gate2=1 starts countdown
    const uint64_t t0 = rdtsc64();
    for (uint32_t spin = 0; spin < 50000000u; ++spin) {
        if ((inb(kPort61) & kPort61Out2) != 0) break; // OUT2 goes high when count reaches 0
    }
    const uint64_t t1 = rdtsc64();
    outb(kPort61, static_cast<uint8_t>(p61 & ~kPort61Gate2));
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
    if (g_hpet.active) return g_clock.now();
    if (g_pit_per_tsc_fp32 != 0) {
        const uint64_t dt = rdtsc64() - g_tsc_base;
        return static_cast<uint64_t>((static_cast<unsigned __int128>(dt) * g_pit_per_tsc_fp32) >> 32);
    }
    return g_pit_ticks;
}

void timer_set_next(uint64_t deadline_ticks) {
    const uint64_t now = timer_now();
    const uint64_t delta = (deadline_ticks > now) ? (deadline_ticks - now) : 1ULL;
    if (g_lapic_timer.active() && !(g_clock_from_pit && this_cpu().id == 0)) {
        this_cpu().timer_deadline = deadline_ticks;
        g_lapic_timer.set(delta);
        return;
    }
    uint32_t pit_delta = 1u;
    if (g_hpet.active) {
        pit_delta = hal::hpet_delta_to_pit(delta, g_hpet);
    } else {
        pit_delta = static_cast<uint32_t>(delta > 65535ULL ? 65535ULL : delta);
    }
    g_pit_armed_delta = pit_delta;
    outb(kPitCmd, pit_channel(0) | kPitLowHigh | kPitOneShot);
    outb(kPitCh0, static_cast<uint8_t>(pit_delta & 0xFFu));
    outb(kPitCh0, static_cast<uint8_t>((pit_delta >> 8) & 0xFFu));
}

// Channel 0 counts down once more and then stays quiet, whatever the firmware left running.
void pit_stop() {
    outb(kPitCmd, pit_channel(0) | kPitLowHigh | kPitOneShot);
    outb(kPitCh0, 0);
    outb(kPitCh0, 0);
}

// IRQ0 is routed to CPU 0. Only use the otherwise idle PIT when the
// LAPIC is the event timer and HPET is the actual system clock.
hal::x86::IdleStates g_idle;
bool g_atom_probe = false;
uint32_t g_atom_verified = 0;
kern::SpinLock g_alarm_lock;
hal::x86::IdleAlarm g_alarm;

void pit_alarm(uint32_t count) {
    outb(kPitCmd, pit_channel(0) | kPitLowHigh | kPitOneShot);
    outb(kPitCh0, static_cast<uint8_t>(count));
    outb(kPitCh0, static_cast<uint8_t>(count >> 8));
}

void probe_atom_alarm() {
    if (!hal::cmdline_has(g_cmdline, "atom_c2") || !g_hpet.active || g_clock.active() ||
        !g_lapic_timer.active() || !g_ioapic.active() || g_cpu.count() != 2) return;
    if (!g_idle.atom_c2_capable()) return;
    g_atom_probe = true;
    pit_alarm(1193);
}

void arm_backup(uint64_t now) {
    const uint64_t at = g_alarm.armed;
    const uint32_t count = hal::hpet_delta_to_pit(at > now ? at - now : 1, g_hpet);
    pit_alarm(count < 16 ? 16 : count);
}

void ipi_send(hal::CpuId target_cpu);

void atom_alarm_irq() {
    // The first IRQ may be pending from boot. Require a fresh one-shot
    // before the CPU power driver can register a state that needs IRQ0.
    static bool first = true;
    if (first) {
        first = false;
        pit_alarm(1193);
        return;
    }
    uint32_t due;
    {
        kern::SpinLockGuard guard(g_alarm_lock);
        __atomic_store_n(&g_atom_verified, 1u, __ATOMIC_RELEASE);
        const uint64_t now = timer_now();
        due = g_alarm.interrupt(now);
        if (g_alarm.armed) arm_backup(now);
    }
    // IRQ0 itself wakes CPU 0. The regular wake IPI breaks CPU 1's
    // interruptible MWAIT even if it is pending before MONITOR.
    if (due & 2u) ipi_send(1);
}

uint64_t rtc_read_epoch() {
    return hal::x86::cmos_rtc_read_epoch(inb, outb);
}

alignas(4096) uint8_t  g_iommu_devtab[hal::x86::AmdIommu::kDevTabBytes];
alignas(4096) uint8_t  g_iommu_cmd[hal::x86::AmdIommu::kMaxUnits * hal::x86::AmdIommu::kCmdRingBytes];
alignas(4096) uint8_t  g_iommu_evt[hal::x86::AmdIommu::kMaxUnits * hal::x86::AmdIommu::kEvtRingBytes];
alignas(64)   uint64_t g_iommu_comp[hal::x86::AmdIommu::kMaxUnits]{};
alignas(4096) uint8_t  g_svm_iopm[hal::x86::AmdSvm::kIopmBytes];
alignas(4096) uint8_t  g_svm_msrpm[hal::x86::AmdSvm::kMsrpmBytes];
hal::x86::AmdIommu     g_amd_iommu;
hal::x86::AmdSvm       g_amd_svm;
hal::x86::IntelVmx     g_intel_vmx;

void ipi_send(hal::CpuId target_cpu);
uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset);

void vmx_poll_cpu() {
    Cpu& me = this_cpu();
    const uint64_t req = __atomic_load_n(&me.vmcs_clear_req, __ATOMIC_ACQUIRE);
    if (req == 0) return;
    if (me.vmx_active) {
        if (req == ~0ULL) {
            if (me.loaded_vmcs_pa != 0) {
                (void)hal::x86::IntelVmx::vmclear(me.loaded_vmcs_pa);
                me.loaded_vmcs_pa = 0;
            }
        } else {
            (void)hal::x86::IntelVmx::vmclear(req);
            if (me.loaded_vmcs_pa == req) me.loaded_vmcs_pa = 0;
        }
    }
    __atomic_store_n(&me.vmcs_clear_req, 0ULL, __ATOMIC_RELEASE);
}

void vmx_remote_clear(uint32_t target_cpu, uint64_t vmcs_pa) {
    if (!g_cpu.has(target_cpu) || vmcs_pa == 0) return;
    Cpu& dst = g_cpu[target_cpu];
    uint64_t expected = 0;
    while (!__atomic_compare_exchange_n(&dst.vmcs_clear_req, &expected, vmcs_pa, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        expected = 0;
        vmx_poll_cpu();
        asm volatile("pause");
    }
    ipi_send(target_cpu);
    uint32_t spins = 0;
    while (__atomic_load_n(&dst.vmcs_clear_req, __ATOMIC_ACQUIRE) != 0) {
        vmx_poll_cpu();
        asm volatile("pause");
        if (++spins == 100000u) {
            spins = 0;
            ipi_send(target_cpu);
        }
    }
}

bool iommu_status_op(hal::IommuStatus* out) {
    if (!out) return false;
    *out = hal::IommuStatus{};
    if (g_amd_iommu.unit_count > 0) {
        g_amd_iommu.poll_events();
        out->kind = "amd-vi";
        out->units = static_cast<uint32_t>(g_amd_iommu.unit_count);
        out->active = g_amd_iommu.ready;
        uint32_t doms = 0;
        for (size_t i = 0; i < hal::x86::AmdIommu::kMaxDomains; ++i)
            if (g_amd_iommu.domains[i].used) ++doms;
        out->domains = doms;
        out->events = g_amd_iommu.faults;
        out->last_event_code = 0;
        out->last_event_bdf = g_amd_iommu.last_fault_bdf;
        out->last_event_addr = g_amd_iommu.last_fault_addr;
        return true;
    }
    if (g_acpi.dmar != nullptr) {
        out->kind = "intel-vtd";
        out->units = 1;
        out->active = false;
        return true;
    }
    return true;
}

int32_t iommu_create_domain_op() { return g_amd_iommu.create_domain(); }
void iommu_destroy_domain_op(int32_t dom_id) { g_amd_iommu.destroy_domain(dom_id); }
bool iommu_map_page_op(int32_t dom_id, uint64_t iova, hal::PhysAddr pa, bool writable) {
    return g_amd_iommu.map_page(dom_id, iova, pa, true, writable);
}
void iommu_unmap_page_op(int32_t dom_id, uint64_t iova) { g_amd_iommu.unmap_page(dom_id, iova); }
bool iommu_attach_device_op(int32_t dom_id, uint16_t bdf) { return g_amd_iommu.attach_device(dom_id, bdf); }
bool iommu_detach_device_op(uint16_t bdf) { g_amd_iommu.detach_device(bdf); return true; }

bool vm_query_op(abi::VmCaps* out) {
    if (!out) return false;
    *out = abi::VmCaps{};
    if (g_amd_svm.available) {
        out->backend = abi::kVmBackendAmdSvm;
        out->caps = abi::kVmCapRealMode | abi::kVmCapProtected32 | abi::kVmCapLong64 |
                    abi::kVmCapCpuid | abi::kVmCapMsr | abi::kVmCapIrqInject;
        if (g_amd_svm.npt_available) out->caps |= abi::kVmCapNestedPaging;
        out->revision = g_amd_svm.svm_rev;
        out->max_vcpus = ~0u;
        out->max_gpa = 1ULL << 48;
    } else if (g_intel_vmx.available) {
        out->backend = abi::kVmBackendIntelVtx;
        // Real mode is native with Unrestricted Guest, or transparently via guest-VM86 on pre-Westmere VT-x.
        out->caps = abi::kVmCapRealMode | abi::kVmCapProtected32 | abi::kVmCapLong64 |
                    abi::kVmCapCpuid | abi::kVmCapMsr | abi::kVmCapIrqInject;
        if (g_intel_vmx.ept_available) out->caps |= abi::kVmCapNestedPaging;
        out->revision = g_intel_vmx.vmcs_rev;
        out->max_vcpus = ~0u;
        out->max_gpa = 1ULL << 48;
    }
    if (g_amd_iommu.ready) out->caps |= abi::kVmCapIommu;
    out->iommu_units = static_cast<uint32_t>(g_amd_iommu.unit_count);
    out->iommu_faults = g_amd_iommu.faults;
    return true;
}

void ctx_store(hal::TaskContext* ctx);
void ctx_load(const hal::TaskContext* ctx);
void ctx_load_fpu(const hal::TaskContext* ctx);
void fpu_save(uint8_t* area);
void fpu_restore(const uint8_t* area);
extern uint8_t g_zero_fxsave[];

using hal::x86::AmdSvm;
using hal::x86::IntelVmx;

// One backend serves all VMs of this machine.
AmdSvm::Vm& svm_vm(hal::Vm& vm) { return static_cast<AmdSvm::Vm&>(vm); }
AmdSvm::Vcpu& svm_vcpu(hal::Vcpu& v) { return static_cast<AmdSvm::Vcpu&>(v); }
IntelVmx::Vm& vmx_vm(hal::Vm& vm) { return static_cast<IntelVmx::Vm&>(vm); }
IntelVmx::Vcpu& vmx_vcpu(hal::Vcpu& v) { return static_cast<IntelVmx::Vcpu&>(v); }

hal::Vm* vm_create_op(uint32_t flags) {
    if (flags != 0) return nullptr;
    if (g_amd_svm.available) return g_amd_svm.create_vm();
    return g_intel_vmx.create_vm();
}

void vm_destroy_op(hal::Vm& vm) {
    for (uint32_t c = 0; c < g_cpu.count(); ++c) {
        __atomic_store_n(&g_cpu[c].last_vcpu, nullptr, __ATOMIC_RELEASE);
    }
    int32_t& domain = g_amd_svm.available ? svm_vm(vm).iommu_dom : vmx_vm(vm).iommu_dom;
    if (domain >= 0) g_amd_iommu.destroy_domain(domain);
    if (g_amd_svm.available) g_amd_svm.destroy_vm(svm_vm(vm));
    else {
        Cpu& me = this_cpu();
        g_intel_vmx.destroy_vm(vmx_vm(vm), me.vmx_active ? me.id : ~0u, me.loaded_vmcs_pa);
    }
}

bool vm_map_op(hal::Vm& vm, uint64_t gpa, hal::PhysAddr hpa, size_t pages, bool writable) {
    const int32_t domain = g_amd_svm.available ? svm_vm(vm).iommu_dom : -1;
    // Only lazy unmaps without an attached IOMMU (hpa == 0, writable == true) may zap a 2 MiB PDE on split OOM.
    const bool zap_on_oom = domain < 0 && hpa == 0 && writable;
    if (!(g_amd_svm.available ? g_amd_svm.map(svm_vm(vm), gpa, hpa, pages, writable, zap_on_oom)
                              : g_intel_vmx.map(vmx_vm(vm), gpa, hpa, pages, writable, zap_on_oom))) return false;
    if (domain < 0) return true;
    if (hpa == 0) return g_amd_iommu.unmap_range(domain, gpa, pages);
    if (!g_amd_iommu.map_range(domain, gpa, hpa, pages, true, writable)) {
        (void)g_amd_iommu.unmap_range(domain, gpa, pages);
        (void)g_amd_svm.map(svm_vm(vm), gpa, 0, pages, false, false);
        return false;
    }
    return true;
}

hal::Vcpu* vcpu_create_op(hal::Vm& vm) {
    static_assert(sizeof(hal::TaskContext::fpu) <= 4096);
    uint64_t fpu = 0;
    hal::Vcpu* created = nullptr;
    if (g_amd_svm.available) {
        AmdSvm::Vcpu* v = g_amd_svm.create_vcpu(svm_vm(vm));
        if (v) fpu = v->fpu_pa, created = v;
    } else {
        Cpu& me = this_cpu();
        if (!me.vmx_active) return nullptr;
        IntelVmx::Vcpu* v = g_intel_vmx.create_vcpu(vmx_vm(vm), me.id, me.loaded_vmcs_pa);
        if (v) fpu = v->fpu_pa, created = v;
    }
    if (!created) return nullptr;
    memset(reinterpret_cast<void*>(phys_ptr(fpu)), 0, 4096);
    memcpy(reinterpret_cast<void*>(phys_ptr(fpu)), g_zero_fxsave, 512);
    return created;
}

bool vcpu_get_regs_op(hal::Vcpu& v, abi::VmRegs* out) {
    if (g_amd_svm.available) return g_amd_svm.get_regs(svm_vcpu(v), out);
    Cpu& me = this_cpu();
    if (!me.vmx_active) return false;
    return g_intel_vmx.get_regs(vmx_vcpu(v), me.id, me.loaded_vmcs_pa, out);
}

bool vcpu_set_regs_op(hal::Vcpu& v, const abi::VmRegs& in) {
    if (g_amd_svm.available) return g_amd_svm.set_regs(svm_vcpu(v), in);
    Cpu& me = this_cpu();
    if (!me.vmx_active) return false;
    return g_intel_vmx.set_regs(vmx_vcpu(v), me.id, me.loaded_vmcs_pa, in);
}

bool vcpu_run_op(hal::Vcpu& v, abi::VmRun* run) {
    Cpu& me = this_cpu();
    if (!g_amd_svm.available && !me.vmx_active) return false;
    if (g_vm_ibpb && __atomic_load_n(&me.last_vcpu, __ATOMIC_ACQUIRE) != &v) {
        wrmsr(hw::kMsrPredCmd, 1ULL);
        __atomic_store_n(&me.last_vcpu, &v, __ATOMIC_RELEASE);
    }
    auto* fpu = reinterpret_cast<uint8_t*>(phys_ptr(g_amd_svm.available ? svm_vcpu(v).fpu_pa : vmx_vcpu(v).fpu_pa));
    ctx_store(me.ctx);
    fpu_restore(fpu);
    const uint64_t fs_base = me.ctx ? me.ctx->tls : rdmsr(hw::kMsrFsBase);
    const bool ok = g_amd_svm.available
        ? g_amd_svm.run(svm_vcpu(v), me.id, me.svm_asids, reinterpret_cast<uint64_t>(&me.svm_host_vmcb[0]), run)
        : g_intel_vmx.run(vmx_vcpu(v), me.id, me.vmx_vpids, me.loaded_vmcs_pa, fs_base, run, me.tss_io_open);
    fpu_save(fpu);
    // Both SVM (VMLOAD host_vmcb) and VT-x (VMCS_HOST_FS_BASE) already restored IA32_FS_BASE.
    ctx_load_fpu(me.ctx);
    return ok;
}

bool sync_npt_to_iommu(uint64_t table_pa, int level, uint64_t gpa_base, int32_t domain) {
    const auto* entries = reinterpret_cast<const uint64_t*>(phys_ptr(table_pa));
    const uint64_t step = 4096ULL << (level * 9);
    for (size_t i = 0; i < 512u;) {
        const uint64_t e = entries[i];
        if ((e & 1ULL) == 0) {
            ++i;
            continue;
        }
        const uint64_t gpa = gpa_base + static_cast<uint64_t>(i) * step;
        const bool writable = (e & 2ULL) != 0;
        const uint64_t addr = e & 0x000FFFFFFFFFF000ULL;
        if (level == 0) {
            size_t run = 1u;
            while (i + run < 512u) {
                const uint64_t ne = entries[i + run];
                if ((ne & 1ULL) == 0 || ((ne & 2ULL) != 0) != writable ||
                    (ne & 0x000FFFFFFFFFF000ULL) != addr + static_cast<uint64_t>(run) * 4096u) break;
                ++run;
            }
            if (!g_amd_iommu.map_range(domain, gpa, addr, run, true, writable)) return false;
            i += run;
        } else if (level == 1 && (e & (1ULL << 7)) != 0) {
            if (!g_amd_iommu.map_range(domain, gpa, addr, 512u, true, writable)) return false;
            ++i;
        } else {
            if (!sync_npt_to_iommu(addr, level - 1, gpa, domain)) return false;
            ++i;
        }
    }
    return true;
}

bool vm_attach_pci_op(hal::Vm& vm, uint16_t bdf) {
    if (!g_amd_iommu.ready || !g_amd_svm.available) return false;
    if (bdf >= hal::x86::AmdIommu::kDevTabBdfs || g_amd_iommu.is_device_attached(bdf)) return false;
    for (size_t i = 0; i < g_amd_iommu.unit_count; ++i)
        if (g_amd_iommu.units[i].dev_id == bdf) return false;
    if (pci_read32(static_cast<uint8_t>(bdf >> 8), static_cast<uint8_t>((bdf >> 3) & 31u), static_cast<uint8_t>(bdf & 7u), 0) == 0xFFFFFFFFu) return false;
    int32_t& domain = svm_vm(vm).iommu_dom;
    bool fresh = false;
    if (domain < 0) {
        domain = g_amd_iommu.create_domain();
        if (domain < 0) return false;
        fresh = true;
        if (svm_vm(vm).npt_root_pa != 0 && !sync_npt_to_iommu(svm_vm(vm).npt_root_pa, 3, 0, domain)) {
            g_amd_iommu.destroy_domain(domain);
            domain = -1;
            return false;
        }
    }
    if (!g_amd_iommu.attach_device(domain, bdf)) {
        if (fresh) {
            g_amd_iommu.destroy_domain(domain);
            domain = -1;
        }
        return false;
    }
    return true;
}

void register_callbacks(const hal::KernelCallbacks* callbacks) {
    g_callbacks = callbacks;
    {
        uint32_t max_leaf = 0, b = 0, c = 0, d = 0, max_ext = 0x80000000u;
        asm volatile("cpuid" : "+a"(max_leaf), "=b"(b), "=c"(c), "=d"(d));
        bool ibpb = false;
        if (max_leaf >= 7u) {
            uint32_t a7 = 7u, b7 = 0, c7 = 0, d7 = 0;
            asm volatile("cpuid" : "+a"(a7), "=b"(b7), "+c"(c7), "+d"(d7));
            if (d7 & (1u << 26)) ibpb = true; // Intel IBRS/IBPB
        }
        asm volatile("cpuid" : "+a"(max_ext), "=b"(b), "=c"(c), "=d"(d));
        if (max_ext >= 0x80000008u) {
            uint32_t a8 = 0x80000008u, b8 = 0, c8 = 0, d8 = 0;
            asm volatile("cpuid" : "+a"(a8), "=b"(b8), "+c"(c8), "+d"(d8));
            if (b8 & (1u << 12)) ibpb = true; // AMD IBPB
        }
        if (ibpb && hal_wrmsr_safe(hw::kMsrPredCmd, 1ULL) == 0) g_vm_ibpb = true;
    }
    // With PCIDs the ID is the 12-bit PCID (0 is the kernel's); without, IDs are bounded only by memory.
    g_aspaces.init(callbacks, phys_ptr, g_pcid_enabled ? 4095u : 0u);
    if (!hal::cmdline_has(g_cmdline, "iommu=off") && g_acpi.ivrs && g_acpi.ivrs_len >= 48u) {
        g_amd_iommu.init(g_acpi.ivrs, g_acpi.ivrs_len, g_kernel_identity_limit,
                         g_iommu_devtab, g_iommu_cmd, g_iommu_evt, g_iommu_comp,
                         callbacks->alloc_pt_page, callbacks->free_pt_page, kDirectBase);
    }
    g_amd_svm.init(g_svm_iopm, g_svm_msrpm, reinterpret_cast<uint64_t>(&g_cpu[0].svm_hsave[0]),
                   callbacks->alloc_pt_page, callbacks->free_pt_page, kDirectBase);
    if (!g_amd_svm.available) {
        g_intel_vmx.clear_remote_vmcs = vmx_remote_clear;
        g_intel_vmx.init(reinterpret_cast<uint64_t>(&g_cpu[0].svm_hsave[0]),
                         callbacks->alloc_pt_page, callbacks->free_pt_page, kDirectBase);
        __atomic_store_n(&g_cpu[0].vmx_active, g_intel_vmx.available, __ATOMIC_RELEASE);
    }
}

bool translate_user_page(hal::VirtAddr va, bool write, hal::PhysAddr* out_pa) {
    Cpu& me = this_cpu();
    const hal::AspaceId aspace = me.loaded_aspace;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const uint64_t* pte_ptr = walk_or_alloc_pte(aspace, va & ~0xFFFULL, false);
    if (!pte_ptr) return false;
    const uint64_t pte = *pte_ptr;
    if ((pte & ((1ULL << 0) | (1ULL << 2))) != ((1ULL << 0) | (1ULL << 2))) return false;
    if ((pte & ((1ULL << 4) | (1ULL << 3))) != 0) return false; // Reject PCD/PWT (device MMIO) pages
    if (write && (pte & (1ULL << 1)) == 0) return false;
    const hal::PhysAddr page_pa = pte & 0x000FFFFFFFFFF000ULL;
    if (!direct_mapped(page_pa)) return false;
    *out_pa = page_pa;
    return true;
}

bool copy_from_user(void* dst, hal::VirtAddr src_user, size_t len) {
    return hal::user_range_valid(src_user, len, kUserVirtBase, kUserVirtSize) &&
           hal::copy_from_user_pages<4096u>(dst, src_user, len, translate_user_page, phys_ptr, fast_copy);
}

bool copy_to_user(hal::VirtAddr dst_user, const void* src, size_t len) {
    return hal::user_range_valid(dst_user, len, kUserVirtBase, kUserVirtSize) &&
           hal::copy_to_user_pages<4096u>(dst_user, src, len, translate_user_page, phys_ptr, fast_copy);
}

struct TrapFrame64 {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss;
};

static_assert(sizeof(TrapFrame64) == 176, "TrapFrame64 size must match hal_resume_user_frame_asm");
static_assert(sizeof(TrapFrame64) <= sizeof(hal::TaskContext), "TaskContext too small");
alignas(64) uint8_t g_zero_fxsave[sizeof(hal::TaskContext::fpu)]{};
bool g_zero_fxsave_ready = false;

// Saved user registers in report order for kernel fault logs.
constexpr uint32_t kFlagTf = 1u << 8;

constexpr hal::RegDesc kCtxRegs[] = {
    {"rip", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, rip)), 8, hal::RegRole::kPc},
    {"rsp", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, rsp)), 8, hal::RegRole::kSp},
    {"rbp", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, rbp)), 8, hal::RegRole::kFp},
    {"rax", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, rax)), 8, hal::RegRole::kGp},
    {"rbx", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, rbx)), 8, hal::RegRole::kGp},
    {"rcx", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, rcx)), 8, hal::RegRole::kGp},
    {"rdx", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, rdx)), 8, hal::RegRole::kGp},
    {"rsi", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, rsi)), 8, hal::RegRole::kGp},
    {"rdi", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, rdi)), 8, hal::RegRole::kGp},
    {"r8", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, r8)), 8, hal::RegRole::kGp},
    {"r9", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, r9)), 8, hal::RegRole::kGp},
    {"r10", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, r10)), 8, hal::RegRole::kGp},
    {"r11", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, r11)), 8, hal::RegRole::kGp},
    {"r12", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, r12)), 8, hal::RegRole::kGp},
    {"r13", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, r13)), 8, hal::RegRole::kGp},
    {"r14", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, r14)), 8, hal::RegRole::kGp},
    {"r15", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, r15)), 8, hal::RegRole::kGp},
    {"rflags", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, rflags)), 8, hal::RegRole::kStatus, 0xCD5},
    {"err", static_cast<uint16_t>(__builtin_offsetof(TrapFrame64, error_code)), 8, hal::RegRole::kStatus, 0},
};
bool ctx_reg(const hal::TaskContext* ctx, uint32_t idx, hal::CtxReg& out) {
    return hal::ctx_reg_from_table(kCtxRegs, sizeof(kCtxRegs) / sizeof(kCtxRegs[0]), ctx, idx, out);
}
bool ctx_set_reg(hal::TaskContext* ctx, uint32_t idx, hal::Word value) {
    reinterpret_cast<TrapFrame64*>(ctx)->vector = 0; // SYSRET would lose RCX and R11
    return hal::ctx_set_reg_from_table(kCtxRegs, sizeof(kCtxRegs) / sizeof(kCtxRegs[0]), ctx, idx, value);
}

void ctx_set_step(hal::TaskContext* ctx, bool on) {
    auto* f = reinterpret_cast<TrapFrame64*>(ctx);
    f->rflags = on ? f->rflags | kFlagTf : f->rflags & ~static_cast<uint64_t>(kFlagTf);
    f->vector = 0; // SYSRET would lose RCX and R11
    ctx->step = on;
}

void task_init_context(hal::TaskContext* ctx, hal::VirtAddr entry, hal::VirtAddr user_sp, hal::Word arg0) {
    auto* f = reinterpret_cast<TrapFrame64*>(ctx->storage);
    auto* bytes = reinterpret_cast<uint8_t*>(f);
    for (size_t i = 0; i < sizeof(TrapFrame64); ++i) bytes[i] = 0;
    ctx->fpu_valid = 0;
    ctx->tls = 0;
    ctx->step = false;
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
    Cpu& me = this_cpu();
    const hal::AspaceId aspace = me.aspace;
    if (AspaceRec* r = g_aspaces.get(aspace)) {
        r->io_allowed = true;
        tss_set_io_bitmap(me, IoMode::kAll);
    }
}

void io_mode_for(Cpu& me, hal::AspaceId aspace) {
    const AspaceRec* r = g_aspaces.get(aspace);
    if (r && r->io_allowed) return tss_set_io_bitmap(me, IoMode::kAll);
    if (!r || !r->io_ranges.any()) return tss_set_io_bitmap(me, IoMode::kNone);
    me.io_loaded.load(io_map_pages(), me.tss.iomap_ranges, aspace, r->io_ranges);
    tss_set_io_bitmap(me, IoMode::kRanges);
}

bool aspace_io_allow(hal::AspaceId aspace, uint32_t port, uint32_t len) {
    AspaceRec* r = g_aspaces.get(aspace);
    if (!r) return false;
    {
        hal::x86::IoMapGuard g;
        if (!r->io_ranges.allow(io_map_pages(), g_cpu[0].tss.iomap, port, len)) return false;
    }
    Cpu& me = this_cpu();
    if (me.aspace == aspace) io_mode_for(me, aspace);
    return true;
}

void aspace_io_revoke(hal::AspaceId aspace, uint32_t port, uint32_t len) {
    AspaceRec* r = g_aspaces.get(aspace);
    if (!r) return;
    hal::x86::IoMapGuard g;
    r->io_ranges.revoke(io_map_pages(), port, len);
    for (uint32_t c = 0; c < g_cpu.count(); ++c) g_cpu[c].io_loaded.revoke(g_cpu[c].tss.iomap_ranges, aspace, port, len);
    asm volatile("mfence" ::: "memory");
}

void fpu_save(uint8_t* area) {
    if (g_xsave_mask) {
        if (g_has_xsaveopt) {
            asm volatile("xsaveopt64 %0" : "=m"(*area) : "a"(static_cast<uint32_t>(g_xsave_mask)), "d"(static_cast<uint32_t>(g_xsave_mask >> 32)) : "memory");
        } else {
            asm volatile("xsave64 %0" : "=m"(*area) : "a"(static_cast<uint32_t>(g_xsave_mask)), "d"(static_cast<uint32_t>(g_xsave_mask >> 32)) : "memory");
        }
    } else {
        asm volatile("fxsave64 %0" : "=m"(*area) :: "memory");
    }
}

void fpu_restore(const uint8_t* area) {
    if (g_xsave_mask) {
        asm volatile("xrstor64 %0" : : "m"(*area), "a"(static_cast<uint32_t>(g_xsave_mask)), "d"(static_cast<uint32_t>(g_xsave_mask >> 32)) : "memory");
    } else {
        asm volatile("fxrstor64 %0" : : "m"(*area) : "memory");
    }
}

void ctx_store(hal::TaskContext* ctx) {
    if (!ctx || this_cpu().ctx != ctx) return;
    if (g_xsave_mask && !ctx->fpu_valid) {
        for (size_t i = 512; i < 576; ++i) ctx->fpu[i] = 0;
    }
    fpu_save(ctx->fpu);
    ctx->fpu_valid = 1;
}

void ctx_load_fpu(const hal::TaskContext* ctx) {
    if (!ctx || this_cpu().ctx != ctx) return;
    fpu_restore(ctx->fpu_valid ? ctx->fpu : g_zero_fxsave);
}

void ctx_load(const hal::TaskContext* ctx) {
    if (!ctx || this_cpu().ctx != ctx) return;
    ctx_load_fpu(ctx);
    wrmsr(hw::kMsrFsBase, ctx->tls); // IA32_FS_BASE
}

void ctx_set_tls(hal::TaskContext* ctx, hal::Word tls) {
    ctx_store(ctx);
    ctx->tls = tls;
    ctx_load(ctx);
}

hal::Word ctx_get_tls(const hal::TaskContext* ctx) { return ctx->tls; }

void task_set_current(hal::TaskContext* ctx, hal::AspaceId aspace) {
    Cpu& me = this_cpu();
    if (!g_zero_fxsave_ready) {
        g_zero_fxsave_ready = true;
        asm volatile("fninit; fxsave64 %0" : "=m"(g_zero_fxsave) :: "memory");
        for (size_t i = 160; i < 416; ++i) g_zero_fxsave[i] = 0;
    }
    const bool changed = me.ctx != ctx;
    if (changed) ctx_store(me.ctx);
    if (!ctx) {
        me.ctx = nullptr;
        me.task = nullptr;
        me.aspace = hal::kInvalidAspace;
        aspace_switch(hal::kInvalidAspace);
        tss_set_io_bitmap(me, IoMode::kNone);
        return;
    }
    me.ctx = ctx;
    if (changed) ctx_load(ctx);
    me.task = reinterpret_cast<TrapFrame64*>(ctx->storage);
    me.aspace = aspace;
    aspace_switch(aspace);
    io_mode_for(me, aspace);
}

[[noreturn]] void task_run_current() {
    Cpu& me = this_cpu();
    aspace_switch(me.aspace);
    hal_resume_user_frame_asm(me.task, me.kstack_top);
}

extern "C" [[noreturn]] void hal_secondary_main(void (*entry)(hal::CpuId), Cpu* cpu);

void delay_us(uint32_t us) {
    hal::x86::Stopwatch watch(g_hpet);
    while (watch.us() < us) asm volatile("pause");
}

// Resets all secondary CPUs into wait-for-SIPI at once, so the 10 ms INIT delay is spent only once.
void reset_secondary_cpus() {
    for (uint32_t c = 1; c < g_cpu.count(); ++c) {
        g_lapic.init_assert(g_cpu[c].hw_id);
        g_lapic.init_deassert(g_cpu[c].hw_id);
    }
    delay_us(10000);
}

void init_secondary_cpus() {
    static bool done = false;
    if (done) return;
    done = true;
    reset_secondary_cpus();
}

// Devices above 4 GiB get uncached 2 MiB pages in the direct map; below it the identity map has them.
void* map_mmio(hal::PhysAddr pa, size_t len) {
    constexpr uint64_t kBlock = 2ULL << 20, kAddr = 0x000FFFFFFFFFF000ULL;
    if (pa + len <= (1ULL << 32)) return reinterpret_cast<void*>(static_cast<uintptr_t>(pa));
    if (pa + len > kDirectMax) return nullptr;
    for (uint64_t b = pa & ~(kBlock - 1u); b < pa + len; b += kBlock) {
        uint64_t* t = g_kern_pml4;
        for (uint32_t shift = 39; shift > 21; shift -= 9) {
            uint64_t& e = t[((kDirectBase + b) >> shift) & 511u];
            if (e == 0) {
                uint64_t* below = zeroed_table();
                if (!below) return nullptr;
                e = ptr_phys(below) | 3u;
            }
            if ((e & 0x80u) != 0) return nullptr;
            t = reinterpret_cast<uint64_t*>(phys_ptr(e & kAddr));
        }
        uint64_t& e = t[(b >> 21) & 511u];
        if (e == 0) e = b | 3u | (1u << 3) | (1u << 4) | (1u << 7) | (1u << 8); // P | RW | PWT | PCD | PS | G
        else if ((e & (1u << 4)) == 0) return nullptr;
    }
    return reinterpret_cast<void*>(phys_ptr(pa));
}

bool msi_alloc(hal::CpuId cpu, hal::MsiRoute* out) {
    return g_lapic.active() && g_cpu.has(cpu) && g_cpu[cpu].msi.alloc(cpu, g_cpu[cpu].hw_id, out);
}

void msi_free(hal::IrqId irq) { g_cpu[(irq - hal::x86::g_msi_first_irq) / hal::x86::kMsiPerCpu].msi.release(irq); }

const char* cpu_start(hal::CpuId target_cpu, void (*entry)(hal::CpuId)) {
    if (target_cpu == 0 || !g_cpu.has(target_cpu) || !entry) return "unknown CPU";
    if (!g_lapic.active()) return "no local APIC";
    if (!g_ap_pml4) return "no page table memory below 4 GiB";
    Cpu& c = g_cpu[target_cpu];

    // Copy 16->32->64-bit AP trampoline to physical 0x8000 (SIPI vector 0x08).
    constexpr uintptr_t kTrampAddr = 0x8000;
    const size_t tlen = static_cast<size_t>(hal_ap_trampoline_end - hal_ap_trampoline_start);
    auto* dst = reinterpret_cast<uint8_t*>(kTrampAddr);
    for (size_t i = 0; i < tlen; ++i) dst[i] = hal_ap_trampoline_start[i];

    // Populate mailbox at 0x8F00..0x8F5F.
    *reinterpret_cast<volatile uint64_t*>(0x8F00) = reinterpret_cast<uint64_t>(g_ap_pml4);
    *reinterpret_cast<volatile uint64_t*>(0x8F08) = c.kstack_top;
    *reinterpret_cast<volatile uint64_t*>(0x8F10) = reinterpret_cast<uint64_t>(&hal_secondary_main);
    *reinterpret_cast<volatile uint64_t*>(0x8F18) = reinterpret_cast<uint64_t>(entry);
    // Mask IA32_EFER to writable bits only (SCE|LME|NXE = 0x901); writing read-only LMA (bit 10)
    // before CR0.PG=1 causes #GP -> triple fault on real AMD64 hardware!
    *reinterpret_cast<volatile uint32_t*>(0x8F20) = static_cast<uint32_t>(rdmsr(hw::kMsrEfer) & 0x00000901u);

    auto* tmp_gdt = reinterpret_cast<volatile uint64_t*>(0x8F28);
    tmp_gdt[0] = 0x0000000000000000ULL; // null
    tmp_gdt[1] = 0x00CF9A000000FFFFULL; // 0x08: 32-bit flat code
    tmp_gdt[2] = 0x00AF9A000000FFFFULL; // 0x10: 64-bit flat code
    tmp_gdt[3] = 0x00CF92000000FFFFULL; // 0x18: flat data
    auto* tmp_gdtr = reinterpret_cast<volatile DescriptorPtr32*>(0x8F48);
    tmp_gdtr->limit = 4 * 8 - 1;
    tmp_gdtr->base = 0x8F28u;
    *reinterpret_cast<volatile uint64_t*>(0x8F50) = reinterpret_cast<uint64_t>(&c);
    auto* taken = reinterpret_cast<volatile uint32_t*>(0x8F58); // set by the trampoline after its last mailbox read
    *taken = 0;
    g_clock.expect_cpu();

    init_secondary_cpus();
    for (uint32_t attempt = 0; attempt < 2; ++attempt) {
        g_lapic.startup(c.hw_id, 0x08);
        hal::x86::Stopwatch watch(g_hpet);
        while (watch.us() < (attempt ? 1000000u : 1000u)) {
            if (__atomic_load_n(taken, __ATOMIC_ACQUIRE) != 0) return g_clock.compare(true), nullptr;
            asm volatile("pause");
        }
    }
    // Back to wait-for-SIPI, so a late start cannot read the next CPU's mailbox.
    g_lapic.init_assert(c.hw_id);
    g_lapic.init_deassert(c.hw_id);
    return "no answer to the startup IPI";
}

void ipi_send(hal::CpuId target_cpu) {
    if (g_cpu.has(target_cpu)) g_lapic.ipi(g_cpu[target_cpu].hw_id, 0xF0);
}

bool g_rdmsr_fixup_ok = false;
uint32_t g_vtd_units = 0, g_vtd_stopped = 0, g_vtd_unreachable = 0;
uint32_t g_dma_stopped[0x10000 / 32]; // a bit for each bus, slot and function of the devices that stop_firmware_dma() stopped
bool g_boot_services_taken = false;
const char* g_hidden_dma = nullptr; // why efi=take left the memory alone

// Where the memory went that the kernel does not get.
void report_efi_memory(hal::Report& r) {
    static constexpr const char* kNames[] = {"reserved", "loader_code", "loader_data", "boot_code", "boot_data",
                                             "runtime_code", "runtime_data", "free", "unusable", "acpi_tables",
                                             "acpi_nvs", "mmio", "mmio_ports", "pal_code", "persistent", "unaccepted"};
    constexpr uint32_t kTypes = sizeof(kNames) / sizeof(kNames[0]);
    if (g_efi_mmap_desc == 0) return;
    r.s("[efi] memory:");
    for (uint32_t t = 0; t <= kTypes; ++t) { // the last: types of the vendor
        uint64_t pages = 0;
        each_efi_range([&](const EfiMemoryDescriptor& d) {
            if ((d.type < kTypes ? d.type : kTypes) == t) pages += d.number_of_pages;
        });
        const bool large = pages >= (1ULL << 18); // 1 GiB
        if (pages) r.s(" ").s(t < kTypes ? kNames[t] : "others").s("=").u(static_cast<uint32_t>(large ? pages >> 8 : pages * 4u)).s(large ? "M" : "K");
    }
    r.s("\n");
}

void boot_report(void (*put)(const char* s, size_t len)) {
    hal::Report r{put};
    report_efi_memory(r);
    if (g_boot_efi) r.s("[efi] boot services memory ").s(g_boot_services_taken ? "taken" : "left alone").s(g_hidden_dma ? ", may not be able to stop " : "").s(g_hidden_dma ? g_hidden_dma : "").s("\n");
    for (uint32_t at = 0; at < 0x10000u; ++at) {
        if (!(g_dma_stopped[at / 32] >> at % 32 & 1u)) continue;
        const uint32_t id = pci_read32(static_cast<uint8_t>(at >> 8), (at >> 3) & 31u, at & 7u, 0x00);
        r.s("[efi] dma stopped: ").u(at >> 8).s(":").u((at >> 3) & 31u).s(".").u(at & 7u).s(" vendor=").x(id & 0xFFFFu).s(" device=").x(id >> 16).s("\n");
    }
    if (g_acpi_lapic_addr != 0) {
        r.s("[acpi] madt cpus=").u(g_cpu.count()).s(" lapic=").x(g_acpi_lapic_addr).s(" ioapic=").x(g_ioapic_base).s(" ioapics=").u(g_ioapic.count()).s(" lines=").u(g_ioapic.lines());
        r.s(" iso0=").u(g_acpi.iso_gsi[0]);
        if (g_pcie_ecam_base != 0) {
            r.s(" ecam=").x(g_pcie_ecam_base).s(" buses=").u(g_pcie_ecam_start_bus).s("..").u(g_pcie_ecam_end_bus);
        }
        if (g_hpet.active) r.s(" hpet_hz=").u(static_cast<uint32_t>(g_hpet.freq_hz));
        r.s(g_lapic.x2apic() ? " x2apic=on" : " x2apic=off");
        if (g_unreachable_cpus != 0) r.s(" unreachable_cpus=").u(g_unreachable_cpus);
        r.s("\n");
    }
    if (g_vtd_units != 0) r.s("[acpi] vt-d units=").u(g_vtd_units).s(" left on by the firmware=").u(g_vtd_stopped).s("\n");
    if (g_amd_iommu.unit_count != 0) {
        r.s("[iommu] amd-vi units=").u(static_cast<uint32_t>(g_amd_iommu.unit_count))
         .s(" active=").u(g_amd_iommu.ready ? 1u : 0u)
         .s(" mmio=").x(g_amd_iommu.units[0].mmio).s("\n");
    }
    if (g_amd_svm.available) {
        r.s("[svm] amd-v rev=").u(g_amd_svm.svm_rev)
         .s(" asids=").u(g_amd_svm.max_asid)
         .s(" npt=").u(g_amd_svm.npt_available ? 1u : 0u).s("\n");
    }
    if (g_fb_source) {
        r.s("[hal] ").s(g_fb_source).s(" framebuffer at ").x(g_gop_fb_phys).s(" ").u(g_gop_fb_w).s("x").u(g_gop_fb_h);
        r.s(" pitch=").u(g_gop_fb_pitch).s("\n");
    }
    if (hal::cmdline_has(g_cmdline, "atom_c2"))
        r.s(g_atom_probe ? "[hal] atom_c2: probing PIT IRQ0 with HPET timekeeping\n" : "[hal] atom_c2: prerequisites unavailable\n");
    r.s("[hal] timer=").s(g_lapic_timer.active() ? "lapic hz=" : "pit hz=").u(g_lapic_timer.active() ? g_lapic_timer.hz() : kPitBaseHz).s("\n");
    r.s("[hal] kernel page tables at ").x(reinterpret_cast<uintptr_t>(&g_kern_pml4[0])).s("\n");
    r.s("[hal] rdmsr #GP fixup self-test ").s(g_rdmsr_fixup_ok ? "OK\n" : "FAILED\n");
}

[[noreturn]] void halt() { for (;;) asm volatile("cli; hlt"); }
[[noreturn]] void cpu_idle() {
    asm volatile("sti");
    for (;;) asm volatile("hlt");
}

void wait_for_interrupt() {
    asm volatile("sti; hlt; cli" ::: "memory");
}

hal::x86::IdleStates::Use idle_use() {
    using Use = hal::x86::IdleStates::Use;
    return hal::cmdline_has(g_cmdline, "nomwait") ? Use::kNoMwait : hal::cmdline_has(g_cmdline, "mwait") ? Use::kForceMwait : Use::kAuto;
}
bool idle_state(uint32_t idx, hal::IdleState* out) { return g_idle.get(idx, out); }
void idle_enter(uint32_t idx, const volatile uint32_t* wake) {
    if (idx != 1 || !__atomic_load_n(&g_atom_verified, __ATOMIC_ACQUIRE)) return g_idle.enter(idx, wake);
    Cpu& me = this_cpu();
    bool expired;
    {
        kern::SpinLockGuard guard(g_alarm_lock);
        const uint64_t now = timer_now();
        expired = me.timer_deadline <= now;
        if (!expired && g_alarm.join(me.id, me.timer_deadline)) arm_backup(now);
    }
    if (expired) {
        asm volatile("sti; nop; cli" ::: "memory"); // allow a pending local timer to run
        return;
    }
    g_idle.enter(idx, wake);
    {
        kern::SpinLockGuard guard(g_alarm_lock);
        g_alarm.leave(me.id);
    }
    // Even an unrelated early wake may have lost LAPIC ticks. An interrupt
    // inside enter() may already have installed a new deadline.
    timer_set_next(me.timer_deadline);
}
bool idle_state_add(const hal::IdleStateSpec& spec) {
    if (__atomic_load_n(&g_atom_verified, __ATOMIC_ACQUIRE) && g_idle.add_atom_c2(spec)) return true;
    return g_idle.add_firmware(spec);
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
        if ((inb(kPs2Stat) & kPs2StatInFull) == 0u) break;
    }
    outb(kPs2Cmd, kPs2CmdReset);
    // 3. Fallback: triple-fault via null IDT
    struct { uint16_t lim; uint64_t base; } __attribute__((packed)) null_idtr{0, 0};
    asm volatile("lidt %0; int3" : : "m"(null_idtr));
    halt();
}

// Kernel command line, bounded like the Linux boot protocol cmdline_size of the bzImage header.
char g_cmdline[256]{};

void efi_puts(EfiSystemTable* st, const char* s) {
    if (!st || !st->con_out || !st->con_out->output_string || !s) return;
    uint16_t buf[128];
    size_t n = 0;
    auto flush = [&]() {
        if (n == 0) return;
        buf[n] = 0;
        st->con_out->output_string(st->con_out, buf);
        n = 0;
    };
    while (*s) {
        const char c = *s++;
        if (c == '\n') {
            if (n + 2 >= 127) flush();
            buf[n++] = '\r';
            buf[n++] = '\n';
        } else {
            if (n + 1 >= 127) flush();
            buf[n++] = static_cast<uint8_t>(c);
        }
    }
    flush();
}

void efi_put_dec(EfiSystemTable* st, uint64_t v) {
    char b[24];
    size_t n = 0;
    if (v == 0) { efi_puts(st, "0"); return; }
    while (v > 0 && n < 20) { b[n++] = static_cast<char>('0' + (v % 10)); v /= 10; }
    char out[24];
    for (size_t i = 0; i < n; ++i) out[i] = b[n - 1 - i];
    out[n] = '\0';
    efi_puts(st, out);
}

void efi_put_hex(EfiSystemTable* st, uint64_t v) {
    efi_puts(st, "0x");
    if (v == 0) { efi_puts(st, "0"); return; }
    char b[20];
    size_t n = 0;
    while (v > 0 && n < 16) {
        const uint8_t d = static_cast<uint8_t>(v & 0xFu);
        b[n++] = (d < 10) ? static_cast<char>('0' + d) : static_cast<char>('a' + d - 10);
        v >>= 4;
    }
    char out[20];
    for (size_t i = 0; i < n; ++i) out[i] = b[n - 1 - i];
    out[n] = '\0';
    efi_puts(st, out);
}

// Copies a command line of UTF-8, or UTF-16 from UEFI; returns false on binary data (e.g. boot manager OptionalData),
// which has control characters, or does not begin with ASCII.
template <class Ch> bool set_cmdline(const Ch* src, size_t max_chars) {
    size_t len = 0, n = 0;
    bool ok = true;
    while (len < max_chars && src[len] != 0) ++len;
    const auto put = [&](uint32_t c) {
        if (c == '\t') c = ' ';
        ok = ok && c != utf8::kInvalid && !utf8::is_control(c) && (n != 0 || c < 0x80u);
        char b[utf8::kMostBytes];
        const size_t bytes = utf8::encode(c, b);
        if (!ok || n + bytes >= sizeof(g_cmdline)) return;
        __builtin_memcpy(g_cmdline + n, b, bytes);
        n += bytes;
    };
    if constexpr (sizeof(Ch) == 1) utf8::decode(src, len, put);
    else utf8::from_utf16(len, [&](size_t i) { return uint32_t{src[i]}; }, put);
    g_cmdline[ok ? n : 0u] = '\0';
    return ok;
}

// UEFI: LoadedImage->LoadOptions holds the UCS-2 options from the shell, boot entry or chainloader.
void probe_uefi_load_options(EfiHandle image_handle, EfiSystemTable* st) {
    struct EfiLoadedImage {
        uint32_t revision;
        EfiHandle parent_handle;
        EfiSystemTable* system_table;
        EfiHandle device_handle;
        void* file_path;
        void* reserved;
        uint32_t load_options_size;
        void* load_options;
    };
    static constexpr EfiGuid kLoadedImageGuid{0x5B1B31A1u, 0x9562u, 0x11D2u,
                                              {0x8Eu, 0x3Fu, 0x00u, 0xA0u, 0xC9u, 0x69u, 0x72u, 0x3Bu}};
    if (!st || !st->boot_services || !st->boot_services->handle_protocol) return;
    using HandleProtocolFn = EfiStatus (*)(EfiHandle, const EfiGuid*, void**);
    const auto handle_protocol = reinterpret_cast<HandleProtocolFn>(st->boot_services->handle_protocol);
    void* iface = nullptr;
    if (handle_protocol(image_handle, &kLoadedImageGuid, &iface) != 0 || !iface) return;
    const auto* li = static_cast<const EfiLoadedImage*>(iface);
    if (li->load_options && li->load_options_size >= 2u) {
        (void)set_cmdline(static_cast<const uint16_t*>(li->load_options), li->load_options_size / 2u);
    }
}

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
    g_fb_source    = "gop";
}

// Tries every UGA device: with two graphics chips only one of them drives the panel.
void probe_efi_uga(EfiSystemTable* st) {
    static constexpr EfiGuid kUgaDrawGuid{0x982C298Bu, 0xF4FAu, 0x41CBu, {0xB8u, 0x38u, 0x77u, 0xAAu, 0x68u, 0x8Fu, 0xB8u, 0x39u}};
    static constexpr EfiGuid kConsoleControlGuid{0xF42F7782u, 0x012Eu, 0x4C12u, {0x99u, 0x56u, 0x49u, 0xF9u, 0x43u, 0x04u, 0xF7u, 0x21u}};
    using LocateHandlesFn = EfiStatus (*)(uint32_t type, const EfiGuid*, void* key, uint64_t* count, EfiHandle** handles);
    using HandleProtocolFn = EfiStatus (*)(EfiHandle, const EfiGuid*, void**);
    using FreePoolFn = EfiStatus (*)(void*);
    constexpr uint32_t kByProtocol = 2;
    if (!st || !st->boot_services) return;
    EfiBootServices* bs = st->boot_services;
    uint64_t count = 0;
    EfiHandle* handles = nullptr;
    if (reinterpret_cast<LocateHandlesFn>(bs->locate_handle_buffer)(kByProtocol, &kUgaDrawGuid, nullptr, &count, &handles) != 0) return;

    using hal::uga::ConsoleControl;
    void* iface = nullptr;
    ConsoleControl* con = bs->locate_protocol(&kConsoleControlGuid, nullptr, &iface) == 0 ? static_cast<ConsoleControl*>(iface) : nullptr;
    if (con) (void)con->set_mode(con, ConsoleControl::Mode::kGraphics);

    hal::uga::Framebuffer fb{};
    bool found = false;
    for (uint64_t i = 0; i < count && !found; ++i) {
        iface = nullptr;
        if (reinterpret_cast<HandleProtocolFn>(bs->handle_protocol)(handles[i], &kUgaDrawGuid, &iface) == 0 && iface)
            found = hal::uga::probe(static_cast<hal::uga::Draw*>(iface), {pci_read32, pci_write32}, fb);
    }
    (void)reinterpret_cast<FreePoolFn>(bs->free_pool)(handles);
    if (!found) {
        if (con) (void)con->set_mode(con, ConsoleControl::Mode::kText);
        efi_puts(st, "krnl: uga ");
        efi_put_dec(st, fb.width);
        efi_puts(st, "x");
        efi_put_dec(st, fb.height);
        efi_puts(st, " framebuffer not found\n");
        return;
    }
    g_gop_fb_phys = fb.phys;
    g_gop_fb_w = fb.width, g_gop_fb_h = fb.height;
    g_gop_fb_pitch = fb.pitch;
    g_gop_fb_bpp = 32u;
    g_fb_source = "uga";
}

enum EfiMemoryType : uint32_t { kEfiReserved = 0, kEfiBootCode = 3, kEfiBootData = 4, kEfiFree = 7 };

// Calls f(base, end) for the free memory, or that of the boot services, between 1 MiB and the end of the direct map.
template <typename F>
void each_efi_ram(bool boot_services, F&& f) {
    each_efi_range([&](const EfiMemoryDescriptor& d) {
        if (boot_services ? d.type != kEfiBootCode && d.type != kEfiBootData : d.type != kEfiFree) return;
        const uint64_t base = d.physical_start > 0x100000u ? d.physical_start : 0x100000u;
        const uint64_t last = d.physical_start + d.number_of_pages * 4096u, end = last < kDirectMax ? last : kDirectMax;
        if (!boot_services) note_isa_ram(d.physical_start, last);
        if (base < end) f(base, end);
    });
}

// Ranges of the boot services that hold something still in use stay as they are.
void keep_boot_services_range(uint64_t pa, uint64_t len) {
    each_efi_range([&](EfiMemoryDescriptor& d) {
        if ((d.type == kEfiBootCode || d.type == kEfiBootData) && pa < d.physical_start + d.number_of_pages * 4096u && d.physical_start < pa + len)
            d.type = kEfiReserved;
    });
}

// Devices may go on with DMA into buffers of the firmware, such as the receive ring after a start over the network.
// Bridges, interrupt controllers and displays stay as they are. False if a device may be out of reach.
bool stop_firmware_dma() {
    constexpr uint32_t kBusMaster = 1u << 2;
    if (g_acpi.pci_segments) return false;
    bool any = false;
    for (uint32_t at = 0; at < 0x10000u; ++at) { // every bus, slot and function
        const uint8_t bus = static_cast<uint8_t>(at >> 8), slot = (at >> 3) & 31u, func = at & 7u;
        const bool there = (pci_read32(bus, slot, func, 0x00) & 0xFFFFu) != 0xFFFFu;
        const uint32_t header = there ? pci_read32(bus, slot, func, 0x0C) >> 16 & 0xFFu : 0u;
        if (there) {
            any = true;
            const uint32_t cls = pci_read32(bus, slot, func, 0x08) >> 16, cmd = pci_read32(bus, slot, func, 0x04) & 0xFFFFu;
            if ((header & 0x7Fu) == 0 && cls >> 8 != 0x03u && cls >> 8 != 0x06u && cls != 0x0800u && (cmd & kBusMaster)) {
                pci_write32(bus, slot, func, 0x04, cmd & ~kBusMaster);
                if (pci_read32(bus, slot, func, 0x04) & kBusMaster) return false;
                g_dma_stopped[at / 32] |= 1u << at % 32;
            }
        }
        if (func == 0 && !(header & 0x80u)) at += 7u;
    }
    return any;
}

// A device in ACPI mode that could go on with DMA, or nullptr. Its registers are known only after running AML.
const char* hidden_dma_device() {
    const char* found = nullptr;
    hal::acpi_each_table(g_acpi.rsdp, g_kernel_identity_limit, [&](uint64_t pa, uint64_t len) {
        if (found) return;
        if (pa >= g_kernel_identity_limit || len > g_kernel_identity_limit - pa) found = "devices of an ACPI table out of reach";
        const auto* t = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(pa));
        if (!found && (hal::acpi_detail::sig_eq(t, "DSDT") || hal::acpi_detail::sig_eq(t, "SSDT"))) found = hal::acpi_dma_id(t, static_cast<uint32_t>(len));
    });
    return found;
}

// The firmware's page tables, stack, GDT and IDT are in this memory, and the loop in which the other CPUs wait.
void take_boot_services_memory() {
    if (!g_boot_efi || !hal::cmdline_has(g_cmdline, "efi=take")) return;
    if (!g_lapic.active() || g_unreachable_cpus != 0 || g_vtd_unreachable != 0) return;
    g_hidden_dma = hidden_dma_device();
    if (g_hidden_dma || !stop_firmware_dma()) return;
    init_secondary_cpus();
    hal::acpi_each_table(g_acpi.rsdp, g_kernel_identity_limit, keep_boot_services_range);
    if (g_gop_fb_phys != 0) keep_boot_services_range(g_gop_fb_phys, uint64_t{g_gop_fb_pitch} * g_gop_fb_h);
    g_boot_services_taken = true;
    const PageFmt fmt{g_giant_pages};
    const uint64_t mapped = (g_giant_pages ? kIdentityMax : g_kernel_identity_limit) >> 30;
    each_efi_ram(true, [&](uint64_t base, uint64_t end) {
        const uint64_t to = hal::map_direct_range(g_mem, &g_kern_pml4[256], base, end, mapped, 1ULL << 32, fmt);
        if (to > base) g_mem.add(base, to - base);
    });
}

// Save usable ranges before HAL and kernel allocations, including the range occupied by
// a bzImage. Reusing the allocator's remaining ranges would leak RAM on every reboot.
hw::E820Entry g_boot_ram[hw::kBpE820Max];
uint32_t g_boot_ram_count = 0;
bool g_boot_ram_full = false;

void remember_ram(uint64_t base, uint64_t end) {
    if (base < 0x100000u) base = 0x100000u;
    if (end <= base) return;
    for (uint32_t i = 0; i < g_boot_ram_count;) {
        const auto& r = g_boot_ram[i];
        if (end < r.base || base > r.base + r.size) {
            ++i;
            continue;
        }
        if (base > r.base) base = r.base;
        if (end < r.base + r.size) end = r.base + r.size;
        g_boot_ram[i] = g_boot_ram[--g_boot_ram_count];
        i = 0;
    }
    if (g_boot_ram_count == hw::kBpE820Max) g_boot_ram_full = true;
    else g_boot_ram[g_boot_ram_count++] = {base, end - base, hw::kE820Ram};
}

void remember_efi_ram() {
    each_efi_ram(false, remember_ram);
    if (g_boot_services_taken) each_efi_ram(true, remember_ram);
    // Only the running PE image can be reclaimed from EFI loader memory.
    const auto image = reinterpret_cast<uintptr_t>(__ImageBase);
    const auto pe = image + *reinterpret_cast<const uint32_t*>(image + 0x3cu);
    const auto size = *reinterpret_cast<const uint32_t*>(pe + 0x50u);
    remember_ram(image, image + size);
}

// VMX root blocks INIT on the APs and forbids clearing CR0.PG on the boot CPU.
// The APs can be waiting for the kernel lock with maskable interrupts off.
bool g_kexec_stop_vmx = false;

void stop_vmx_for_kexec() {
    if (!g_intel_vmx.available) return;
    __atomic_store_n(&g_kexec_stop_vmx, true, __ATOMIC_RELEASE);
    for (uint32_t c = 1; c < g_cpu.count(); ++c) {
        if (__atomic_load_n(&g_cpu[c].vmx_active, __ATOMIC_ACQUIRE))
            g_lapic.nmi(g_cpu[c].hw_id);
    }
    hal::x86::Stopwatch watch(g_hpet);
    for (uint32_t c = 1; c < g_cpu.count(); ++c) {
        while (__atomic_load_n(&g_cpu[c].vmx_active, __ATOMIC_ACQUIRE)) {
            if (watch.us() >= 1000000u) reboot();
            asm volatile("pause");
        }
    }
    if (__atomic_load_n(&g_cpu[0].vmx_active, __ATOMIC_ACQUIRE)) {
        if (g_cpu[0].loaded_vmcs_pa != 0) {
            (void)hal::x86::IntelVmx::vmclear(g_cpu[0].loaded_vmcs_pa);
            g_cpu[0].loaded_vmcs_pa = 0;
        }
        hal::x86::IntelVmx::leave_cpu();
        __atomic_store_n(&g_cpu[0].vmx_active, false, __ATOMIC_RELEASE);
    }
}

bool kexec(uint32_t entry, hal::PhysAddr scratch, bool execute) {
    if (g_boot_ram_full || !g_boot_ram_count || g_acpi.pci_segments || g_acpi.rsdp >= (1ULL << 32)) return false;
    if (g_unreachable_cpus || g_vtd_unreachable || (g_cpu.count() > 1 && !g_lapic.active())) return false;
    bool fits = true;
    const auto length = static_cast<size_t>(hal_reboot_end - hal_reboot_start);
    // The 32-bit trampoline maps only the first 4 GiB until boot_common sets up
    // full paging. All ACPI tables needed during early startup must be reachable.
    hal::acpi_each_table(g_acpi.rsdp, 1ULL << 32, [&](uint64_t pa, uint64_t len) {
        if (pa >= (1ULL << 32) || len > (1ULL << 32) - pa) fits = false;
    });
    if (!fits || length > 4096u - 32u || scratch + 12288u > (1ULL << 32)) return false;
    if (!execute) return true;
    if (this_cpu().id != 0) return false;

    // Linux boot_params fields consumed by bzimage_main. The copy and its data are
    // outside the destination, with no pointers into the outgoing kernel.
    auto* trampoline = reinterpret_cast<uint8_t*>(scratch);
    auto* bp = trampoline + 4096u;
    memcpy(trampoline, hal_reboot_start, length);
    memset(bp, 0, hw::kBootParamsSize);
    auto store = [bp](size_t offset, auto value) { memcpy(bp + offset, &value, sizeof(value)); };
    store(hw::kBpRsdp, g_acpi.rsdp);
    store(hw::kHdrCmdline, static_cast<uint32_t>(scratch + 8192u));
    memcpy(bp + 4096, g_cmdline, sizeof(g_cmdline));
    bp[hw::kBpE820Count] = static_cast<uint8_t>(g_boot_ram_count);
    memcpy(bp + hw::kBpE820, g_boot_ram, g_boot_ram_count * sizeof(hw::E820Entry));
    if (g_gop_fb_phys && g_gop_fb_bpp == 32u && g_gop_fb_pitch <= 65535u &&
        g_gop_fb_w <= 65535u && g_gop_fb_h <= 65535u) {
        bp[hw::kBpVideoType] = hw::kVideoEfi;
        store(hw::kBpLfbWidth, static_cast<uint16_t>(g_gop_fb_w));
        store(hw::kBpLfbHeight, static_cast<uint16_t>(g_gop_fb_h));
        store(hw::kBpLfbDepth, uint16_t{32});
        store(hw::kBpLfbBase, static_cast<uint32_t>(g_gop_fb_phys));
        store(hw::kBpLfbPitch, static_cast<uint16_t>(g_gop_fb_pitch));
        store(hw::kBpLfbCaps, hw::kLfbCap64Bit);
        store(hw::kBpLfbBaseHigh, static_cast<uint32_t>(g_gop_fb_phys >> 32));
    }

    asm volatile("cli" ::: "memory");
    if (!stop_firmware_dma()) reboot();
    stop_vmx_for_kexec();
    outb(kPic1Data, 0xFF);
    outb(kPic2Data, 0xFF);
    if (g_ioapic.active())
        for (uint32_t irq = 0; irq < hal::x86::g_msi_first_irq; ++irq) g_ioapic.mask(irq);
    if (g_lapic.active()) {
        g_lapic.timer_masked(0);
        reset_secondary_cpus();
    }
    using Jump = void (*)(uint32_t, uint8_t*);
    reinterpret_cast<Jump>(trampoline)(entry, bp);
    __builtin_unreachable();
}

void exit_uefi_boot_services(EfiHandle image_handle, EfiSystemTable* st) {
    EfiBootServices* bs = st->boot_services;
    EfiStatus last_mm_rc = 0, last_ebs_rc = 0;
    uint64_t last_map_size = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
        uint64_t map_size = sizeof(g_efi_mmap_buf), map_key = 0, desc_size = 0;
        uint32_t desc_version = 0;
        last_mm_rc = bs->get_memory_map(&map_size, g_efi_mmap_buf, &map_key, &desc_size, &desc_version);
        last_map_size = map_size;
        if (last_mm_rc == 0) {
            last_ebs_rc = bs->exit_boot_services(image_handle, map_key);
            if (last_ebs_rc == 0) {
                g_efi_mmap_size = map_size;
                g_efi_mmap_desc = desc_size;
                g_mem.clear();
                each_efi_ram(false, [](uint64_t base, uint64_t end) { g_mem.add(base, end - base); });
                add_isa_ram();
                return;
            }
        }
    }
    efi_puts(st, "krnl: ExitBootServices FAILED! mm_rc=");
    efi_put_hex(st, last_mm_rc);
    efi_puts(st, " map_size=");
    efi_put_dec(st, last_map_size);
    efi_puts(st, " ebs_rc=");
    efi_put_hex(st, last_ebs_rc);
    efi_puts(st, "\n");
}

inline void outl(uint16_t port, uint32_t value) {
    asm volatile("outl %0, %1" : : "a"(value), "Nd"(port));
}

inline uint32_t inl(uint16_t port) {
    uint32_t value = 0;
    asm volatile("inl %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

// ECAM covers the MCFG bus range and the 4 KiB extended space; CF8/CFC only the first 256 bytes.
volatile uint32_t* ecam_reg(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset) {
    if (g_pcie_ecam_base == 0 || bus < g_pcie_ecam_start_bus || bus > g_pcie_ecam_end_bus) return nullptr;
    return reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(g_pcie_ecam_base) |
                                                (static_cast<uintptr_t>(bus) << 20) |
                                                (static_cast<uintptr_t>(slot & 0x1Fu) << 15) |
                                                (static_cast<uintptr_t>(func & 0x7u) << 12) |
                                                (static_cast<uintptr_t>(offset) & 0xFFCu));
}

bool pci_host_reserved(uint32_t idx, uint64_t* base, uint64_t* limit) {
    if (idx == 0) { // IOAPIC, HPET, LAPIC and flash
        *base = 0xFEC00000ull;
        *limit = 0xFFFFFFFFull;
        return true;
    }
    if (g_pcie_ecam_base != 0 && idx-- == 1) {
        *base = g_pcie_ecam_base + (static_cast<uint64_t>(g_pcie_ecam_start_bus) << 20);
        *limit = g_pcie_ecam_base + ((static_cast<uint64_t>(g_pcie_ecam_end_bus) + 1u) << 20) - 1u;
        return true;
    }
    const uint64_t off = static_cast<uint64_t>(idx - 1u) * g_efi_mmap_desc;
    if (g_efi_mmap_desc == 0 || off + g_efi_mmap_desc > g_efi_mmap_size) return false;
    const auto* d = reinterpret_cast<const EfiMemoryDescriptor*>(g_efi_mmap_buf + off);
    const uint64_t pages = d->number_of_pages ? d->number_of_pages : 1u;
    *base = d->physical_start;
    *limit = d->physical_start + pages * 4096u - 1u;
    return true;
}

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset) {
    if (offset >= 0x1000u) return 0xFFFFFFFFu;
    if (volatile uint32_t* r = ecam_reg(bus, slot, func, offset)) return *r;
    if (offset >= 0x100u) return 0xFFFFFFFFu;
    outl(kPciConfigAddr, pci_config_addr(bus, slot, func, offset));
    return inl(kPciConfigData);
}

void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, uint32_t val) {
    if (offset >= 0x1000u) return;
    if (volatile uint32_t* r = ecam_reg(bus, slot, func, offset)) {
        *r = val;
        return;
    }
    if (offset >= 0x100u) return;
    outl(kPciConfigAddr, pci_config_addr(bus, slot, func, offset));
    outl(kPciConfigData, val);
}

// Byte lanes of the ECAM dword, or of the data port
template <class T> void pci_write_narrow(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, T val) {
    if (offset >= 0x1000u || (offset & (sizeof(T) - 1u))) return;
    if (volatile uint32_t* r = ecam_reg(bus, slot, func, offset)) {
        *reinterpret_cast<volatile T*>(reinterpret_cast<volatile uint8_t*>(r) + (offset & 3u)) = val;
        return;
    }
    if (offset >= 0x100u) return;
    outl(kPciConfigAddr, pci_config_addr(bus, slot, func, offset));
    if constexpr (sizeof(T) == 1) outb(static_cast<uint16_t>(kPciConfigData + (offset & 3u)), val);
    else outw(static_cast<uint16_t>(kPciConfigData + (offset & 2u)), val);
}
void pci_write16(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, uint16_t val) { pci_write_narrow(bus, slot, func, offset, val); }
void pci_write8(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, uint8_t val) { pci_write_narrow(bus, slot, func, offset, val); }

// The 8259A only has the ISA interrupts, and the firmware has set their modes.
hal::IrqId irq_of_line(uint32_t line) {
    return g_ioapic.active() ? g_ioapic.irq_of(line) : line < 16u ? line : 0u;
}

void irq_set_mode(hal::IrqId irq, bool level, bool active_low) {
    if (g_ioapic.active()) g_ioapic.set_mode(irq, level, active_low);
}

uint32_t pci_route_irq(uint8_t bus, uint8_t slot, uint8_t /*func*/, uint8_t pin, uint8_t legacy_irq) {
    return hal::x86::pci_route_irq_acpi(g_acpi, pci_read32, irq_of_line, bus, slot, pin, legacy_irq);
}

uint32_t g_early_fb_x = 0;
utf8::Decoder g_early_fb_text;
uint32_t g_early_fb_y = 0;
bool g_early_fb_cleared = false;

extern "C" const uint8_t g_mod_font8x8_start[];
extern "C" const uint8_t g_mod_font8x8_end[];

void early_fb_clear_cells(volatile uint8_t* fb, uint32_t y, uint32_t first_x, uint32_t end_x) {
    const uint32_t bg = 0x00101820u;
    for (uint32_t r = 0; r < 8 && y + r < g_gop_fb_h; ++r) {
        auto* row = reinterpret_cast<volatile uint32_t*>(fb + static_cast<size_t>(y + r) * g_gop_fb_pitch);
        for (uint32_t x = first_x; x < end_x; ++x) row[x] = bg;
    }
}

void early_fb_clear_row(volatile uint8_t* fb, uint32_t y) {
    early_fb_clear_cells(fb, y, 0, g_gop_fb_w);
}

void early_fb_clear_screen(volatile uint8_t* fb) {
    for (uint32_t y = 0; y < g_gop_fb_h; y += 8) early_fb_clear_row(fb, y);
}

bool early_fb_escape(volatile uint8_t* fb, char c) {
    enum class State : uint8_t { kText, kEscape, kCsi };
    static State state = State::kText;
    static uint32_t params[2]{};
    static unsigned param = 0;
    static bool ignore = false;
    if (c == '\x1b') {
        state = State::kEscape;
        return true;
    }
    if (state == State::kText) return false;
    if (state == State::kEscape) {
        state = c == '[' ? State::kCsi : State::kText;
        params[0] = params[1] = 0;
        param = 0;
        ignore = false;
        return true;
    }
    if (c >= '0' && c <= '9') {
        if (!ignore && params[param] < 10000u)
            params[param] = params[param] * 10u + static_cast<uint32_t>(c - '0');
        return true;
    }
    if (c == ';' && param == 0) {
        param = 1;
        return true;
    }
    if (c >= ' ' && c < '@') {
        ignore = true;
        return true;
    }
    state = State::kText;
    if (ignore) return true;

    if (g_gop_fb_w < 8u || g_gop_fb_h < 8u) return true;
    const uint32_t last_x = (g_gop_fb_w / 8u - 1u) * 8u;
    const uint32_t last_y = (g_gop_fb_h / 8u - 1u) * 8u;
    const uint32_t step = (params[0] ? params[0] : 1u) * 8u;
    auto min = [](uint32_t a, uint32_t b) { return a < b ? a : b; };
    switch (c) {
        case 'K':
            if (params[0] == 0) early_fb_clear_cells(fb, g_early_fb_y, g_early_fb_x, g_gop_fb_w);
            if (params[0] == 1) early_fb_clear_cells(fb, g_early_fb_y, 0, min(g_early_fb_x + 8u, g_gop_fb_w));
            if (params[0] == 2) early_fb_clear_row(fb, g_early_fb_y);
            break;
        case 'A': g_early_fb_y -= min(g_early_fb_y, step); break;
        case 'B': g_early_fb_y = min(g_early_fb_y + step, last_y); break;
        case 'C': g_early_fb_x = min(g_early_fb_x + step, last_x); break;
        case 'D': g_early_fb_x -= min(g_early_fb_x, step); break;
        case 'H':
        case 'f':
            g_early_fb_y = min(params[0] ? (params[0] - 1u) * 8u : 0u, last_y);
            g_early_fb_x = min(params[1] ? (params[1] - 1u) * 8u : 0u, last_x);
            break;
        case 'J':
            if (params[0] == 2) early_fb_clear_screen(fb);
            break;
    }
    return true;
}

void early_fb_cell(volatile uint8_t* fb, uint8_t code) {
    const uint32_t fg = 0x00E0F0FFu, bg = 0x00101820u;
    const uint8_t* const glyph = g_mod_font8x8_start + 4u + code * 8u; // PSF1 with 256 glyphs
    for (uint32_t r = 0; r < 8; ++r) {
        auto* row = reinterpret_cast<volatile uint32_t*>(fb + static_cast<size_t>(g_early_fb_y + r) * g_gop_fb_pitch +
                                                         static_cast<size_t>(g_early_fb_x) * 4u);
        for (uint32_t col = 0; col < 8; ++col) row[col] = (glyph[r] & (1u << (7u - col))) ? fg : bg;
    }
    g_early_fb_x += 8;
    if (g_early_fb_x + 8 > g_gop_fb_w) {
        g_early_fb_x = 0;
        g_early_fb_y += 8;
        if (g_early_fb_y + 8 > g_gop_fb_h) g_early_fb_y = 0;
        early_fb_clear_row(fb, g_early_fb_y);
    }
}

void early_fb_putc(char c) {
    if (g_vga_console) {
        g_vga.putc(c);
        g_vga.update_cursor(outb);
        return;
    }
    const uint64_t va = (g_early_fb_va != 0) ? g_early_fb_va
                      : ((g_gop_fb_phys != 0 && g_gop_fb_phys < 0x1000000000ULL) ? g_gop_fb_phys : 0ULL);
    if (va == 0 || g_gop_fb_w < 8 || g_gop_fb_h < 8 || g_gop_fb_pitch < g_gop_fb_w * 4u) {
        return;
    }
    auto* fb = reinterpret_cast<volatile uint8_t*>(static_cast<uintptr_t>(va));
    if (!g_early_fb_cleared) {
        g_early_fb_cleared = true;
        early_fb_clear_screen(fb);
    }
    if (early_fb_escape(fb, c)) return;
    if (c == '\r') { g_early_fb_x = 0; return; }
    if (c == '\b') { if (g_early_fb_x >= 8) g_early_fb_x -= 8; return; }
    if (c == '\n') {
        g_early_fb_x = 0;
        g_early_fb_y += 8;
        if (g_early_fb_y + 8 > g_gop_fb_h) g_early_fb_y = 0;
        early_fb_clear_row(fb, g_early_fb_y);
        return;
    }
    if (static_cast<uint8_t>(c) >= ' ') hal::text_cells(g_early_fb_text, c, [&](uint8_t code) { early_fb_cell(fb, code); });
}

} // namespace

extern "C" [[noreturn]] void hal_secondary_main(void (*entry)(hal::CpuId), Cpu* cpu) {
    asm volatile("mov %0, %%cr3" : : "r"(reinterpret_cast<uint64_t>(&g_kern_pml4[0])) : "memory");
    load_gdt_and_tss(*cpu);
    asm volatile("lidt %0" : : "m"(g_idt_ptr));
    uint64_t cr0 = 0, cr4 = 0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 = (cr0 & ~((1ULL << 2) | (1ULL << 3))) | (1ULL << 16) | (1ULL << 5) | (1ULL << 1);
    asm volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    // Mirror BSP CR4 security & paging features: PGE, OSFXSR, OSXMMEXCPT, PCIDE, OSXSAVE, SMEP, SMAP.
    cr4 |= (g_bsp_cr4 & ((1ULL << 7) | (1ULL << 9) | (1ULL << 10) | (1ULL << 17) | (1ULL << 18) | (1ULL << 20) | (1ULL << 21)));
    asm volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
    if (g_xsave_mask) write_xcr0(g_xsave_mask);
    asm volatile("fninit");
    init_cpu_gs(*cpu);
    g_lapic.init_cpu();
    init_syscall_msrs();
    init_pat();
    init_machine_check(cpu->id);
    if (g_amd_svm.available) {
        g_amd_svm.init_cpu(reinterpret_cast<uint64_t>(&cpu->svm_hsave[0]));
    } else if (g_intel_vmx.available) {
        const bool active = g_intel_vmx.init_cpu(reinterpret_cast<uint64_t>(&cpu->svm_hsave[0]));
        __atomic_store_n(&cpu->vmx_active, active, __ATOMIC_RELEASE);
    }
    g_clock.compare(false);
    entry(cpu->id);
    cpu_idle();
}

void report_kernel_fault(const TrapFrame64& f, uint32_t cpu) {
    uint64_t cr2 = 0, cr3 = 0;
    asm volatile("mov %%cr2, %0\n mov %%cr3, %1" : "=r"(cr2), "=r"(cr3));
    const hal::x86::FaultReg regs[] = {
        {"rip", f.rip}, {"image", reinterpret_cast<uint64_t>(&__ImageBase[0])}, {"error", f.error_code}, {"cr2", cr2},
        {"cr3", cr3}, {"cs", f.cs}, {"rflags", f.rflags}, {"rsp", f.rsp},
        {"rax", f.rax}, {"rbx", f.rbx}, {"rcx", f.rcx}, {"rdx", f.rdx},
        {"rsi", f.rsi}, {"rdi", f.rdi}, {"rbp", f.rbp}, {"r8", f.r8},
        {"r9", f.r9}, {"r10", f.r10}, {"r11", f.r11}, {"r12", f.r12},
        {"r13", f.r13}, {"r14", f.r14}, {"r15", f.r15},
    };
    const Cpu& c = g_cpu[cpu];
    const uint64_t lo = reinterpret_cast<uint64_t>(&c.stack[0]), hi = lo + sizeof(c.stack);
    uint64_t end = 0;
    if ((f.cs & 3u) == 0) end = f.rsp >= lo && f.rsp < hi ? hi : g_kernel_identity_limit;
    hal::x86::fault_report(console_putc, static_cast<uint32_t>(f.vector), cpu, regs, sizeof(regs) / sizeof(regs[0]), f.rsp, end);
}

extern "C" [[noreturn]] void hal_fatal_handler(const TrapFrame64* frame) {
    const uintptr_t at = reinterpret_cast<uintptr_t>(frame);
    uint32_t cpu = 0;
    for (uint32_t c = 0; c < g_cpu.count(); ++c) {
        const uintptr_t lo = reinterpret_cast<uintptr_t>(&g_cpu[c].fault_stack[0]);
        if (at >= lo && at < lo + sizeof(Cpu::fault_stack)) cpu = c;
    }
    if (frame->vector == hal::x86::kVecNmi && cpu != 0 &&
        __atomic_load_n(&g_kexec_stop_vmx, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_cpu[cpu].vmx_active, __ATOMIC_ACQUIRE)) {
        if (g_cpu[cpu].loaded_vmcs_pa != 0) {
            (void)hal::x86::IntelVmx::vmclear(g_cpu[cpu].loaded_vmcs_pa);
            g_cpu[cpu].loaded_vmcs_pa = 0;
        }
        hal::x86::IntelVmx::leave_cpu();
        __atomic_store_n(&g_cpu[cpu].vmx_active, false, __ATOMIC_RELEASE);
        halt();
    }
    report_kernel_fault(*frame, cpu);
    halt();
}

extern "C" uint64_t hal_trap_handler(TrapFrame64* frame) {
    Cpu& me = this_cpu();
    const bool from_user = (frame->cs & 3u) == 3u;
    if (from_user && me.task) *me.task = *frame;
    TrapFrame64* caller = from_user ? me.task : nullptr;

    if (frame->vector == 0xF0) {
        g_lapic.eoi();
        vmx_poll_cpu();
        if (g_callbacks && g_callbacks->on_ipi) g_callbacks->on_ipi(me.id);
        if (from_user && me.task) *frame = *me.task;
        return 0;
    }

    if (frame->vector == 0xF1) {
        g_lapic.eoi();
        g_clock.check(me.clock_checked);
        if (g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        if (from_user && me.task) *frame = *me.task;
        return 0;
    }

    if (frame->vector == 0x20) {
        g_pit_ticks += g_pit_armed_delta;
        if (g_ioapic.active()) g_lapic.eoi();
        else outb(kPic1Cmd, kPicEoi);
        if (g_atom_probe) atom_alarm_irq();
        if ((g_clock_from_pit || !g_lapic_timer.active()) && g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        if (from_user && me.task) *frame = *me.task;
        return 0;
    }

    const bool isa = frame->vector >= hal::x86::kIsaFirstVector && frame->vector < hal::x86::kMsiFirstVector;
    if (const uint32_t irq = isa ? static_cast<uint32_t>(frame->vector - hal::x86::kIsaFirstVector) : me.id == 0 ? g_ioapic.irq_at(frame->vector) : 0u) {
        if (g_ioapic.active()) {
            g_ioapic.mask(irq);
            g_lapic.eoi();
        } else if (irq < 16u) {
            if (irq < 8) {
                outb(kPic1Data, static_cast<uint8_t>(inb(kPic1Data) | (1u << irq)));
            } else {
                outb(kPic2Data, static_cast<uint8_t>(inb(kPic2Data) | (1u << (irq - 8))));
                outb(kPic2Cmd, kPicEoi);
            }
            outb(kPic1Cmd, kPicEoi);
        }
        if (g_callbacks && g_callbacks->on_irq) g_callbacks->on_irq(irq);
        if (from_user && me.task) *frame = *me.task;
        return 0;
    }

    if (hal::x86::is_msi_vector(frame->vector)) {
        const hal::IrqId irq = hal::x86::msi_irq(me.id, static_cast<uint32_t>(frame->vector));
        g_lapic.eoi();
        if (g_callbacks && g_callbacks->on_irq) g_callbacks->on_irq(irq);
        if (from_user && me.task) *frame = *me.task;
        return 0;
    }

    if (frame->vector == 0x80) {
        if (g_callbacks && g_callbacks->on_syscall) {
            intptr_t res = g_callbacks->on_syscall(frame->rax, frame->rdi, frame->rsi, frame->rdx);
            if (caller && me.task == caller) caller->rax = static_cast<uint64_t>(res);
            else if (!caller) frame->rax = static_cast<uint64_t>(res);
        } else if (caller && me.task == caller) {
            caller->rax = static_cast<uint64_t>(-1);
        }
        // A reused slot may now contain an initial or interrupt frame.
        // Only syscall frames may discard RCX and R11 on SYSRET.
        const bool same_task = (from_user && caller != nullptr && me.task == caller &&
                                caller->vector == 0x80);
        if (from_user && me.task) *frame = *me.task;
        return same_task ? 1ULL : 0ULL;
    }

    if (from_user && me.task && (frame->vector == 1 || frame->vector == 3)) {
        const bool step = frame->vector == 1;
        if (!step) --caller->rip; // the address of INT3
        if (g_callbacks && g_callbacks->on_debug_trap(step ? hal::DebugTrap::kStep : hal::DebugTrap::kBreakpoint)) {
            *frame = *me.task;
            return 0;
        }
        if (!step) ++caller->rip;
    }

    if (!from_user) {
        uintptr_t ip = static_cast<uintptr_t>(frame->rip);
        if (hal::x86::rdmsr_fixup(&ip)) {
            frame->rip = ip;
            return 0;
        }
        report_kernel_fault(*frame, me.id);
        halt();
    }

    uint64_t cr2 = 0;
    asm volatile("mov %%cr2, %0" : "=r"(cr2));
    if (g_callbacks && g_callbacks->on_user_fault) {
        g_callbacks->on_user_fault(frame->vector, frame->rip, cr2);
        if (me.task) {
            *frame = *me.task;
            return 0;
        }
    }
    halt();
}

[[noreturn]] void boot_common(const char* platform_name, hal::PhysAddr platform_blob) {
    asm volatile("cli");

#ifndef KRNL_VERSION
#define KRNL_VERSION "0.16"
#endif
#ifndef KRNL_GIT_REV
#define KRNL_GIT_REV "unknown"
#endif

    // Only the legacy BIOS text path may use the VGA aperture and CRT ports.
    g_vga_console = !g_boot_efi && !g_gop_fb_phys && hal::cmdline_has(g_cmdline, "console=vga");
    serial_init();
    init_cpu_record(g_cpu[0], 0, 0);
    load_gdt_and_tss(g_cpu[0]);
    init_paging();
    if (g_vga_console) {
        g_vga.clear();
        g_vga.update_cursor(outb);
    }
    {
        const char* s = "[hal] krnl " KRNL_VERSION " (" KRNL_GIT_REV ", " __DATE__ " " __TIME__ ") paging ready (";
        while (*s) console_putc(*s++);
        s = g_boot_efi ? "efi" : "bzimage";
        while (*s) console_putc(*s++);
        s = g_has_com1 ? ", com1=on)\n" : ", com1=off)\n";
        while (*s) console_putc(*s++);
    }
    hal::x86::vtd_units(g_acpi.dmar, g_acpi.dmar_len, [](uint64_t base) {
        ++g_vtd_units;
        if (base >= 0x100000000ULL) ++g_vtd_unreachable;
        else if (hal::x86::vtd_disable(base)) ++g_vtd_stopped;
    });
    init_hpet();
    if (!g_hpet.active) calibrate_tsc();
    g_clock_from_pit = !g_hpet.active && g_pit_per_tsc_fp32 == 0;
    init_idt_and_pic();
    const uint64_t apic_base = rdmsr(hw::kMsrApicBase) & 0x000FFFFFFFFFF000ULL; // IA32_APIC_BASE
    g_lapic.init_boot(apic_base, !g_acpi.x2apic_opt_out && !hal::cmdline_has(g_cmdline, "nox2apic"));
    g_clock.set_publish_hook(vdso_publish_clock);
    const bool tsc = g_hpet.active && hal::x86::use_cycles(g_clock, hal::x86::native_source(), g_cmdline);
    if (tsc) g_clock.begin();
    g_lapic_timer.calibrate(g_lapic, g_hpet, g_hpet.active ? g_hpet.freq_hz : kPitBaseHz);
    if (!g_clock_from_pit && g_lapic_timer.active()) pit_stop();
    if (tsc && g_lapic_timer.active()) g_clock.start(g_hpet.freq_hz);
    g_idle.init(hal::x86::native_source(), idle_use());
    init_cpu_gs(g_cpu[0]);
    init_syscall_msrs();
    init_pat();
    g_gs_base_ready = true;
    init_cpu_records();
    init_ioapic();
    probe_atom_alarm();
    take_boot_services_memory();
    if (g_boot_efi) remember_efi_ram();

    const uint32_t mod_count = hal::fill_boot_modules(g_boot_modules);

    hal::x86::sideband_init(pci_read32, pci_write32);
    g_rdmsr_fixup_ok = hal::x86::rdmsr_fault_selftest();
    init_machine_check(0);

    const hal::HalOps ops{
        .console_putc = console_putc,
        .console_write = console_write,
        .console_write_screen = console_write_screen,
        .timer_now = timer_now,
        .clock_source = []() -> const char* { return g_hpet.active ? g_clock.source() : g_clock_from_pit ? "pit" : "tsc, no hpet"; },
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
        .cache_clean = cache_clean,
        .cache_wb_cpu = hal::x86::cache_wb_cpu_for(hal::x86::clflush_line()),
        .copy_from_user = copy_from_user,
        .copy_to_user = copy_to_user,
        .task_init_context = task_init_context,
        .ctx_get_retval = ctx_get_retval,
        .ctx_set_retval = ctx_set_retval,
        .ctx_set_tls = ctx_set_tls,
        .ctx_get_tls = ctx_get_tls,
        .ctx_store = ctx_store,
        .ctx_load = ctx_load,
        .ctx_reg = ctx_reg,
        .ctx_set_reg = ctx_set_reg,
        .ctx_set_step = ctx_set_step,
        .task_grant_io = task_grant_io,
        .aspace_io_allow = aspace_io_allow,
        .aspace_io_revoke = aspace_io_revoke,
        .io_read8 = inb,
        .io_write8 = outb,
        .task_set_current = task_set_current,
        .task_run_current = task_run_current,
        .pci_read32 = pci_read32,
        .pci_write32 = pci_write32,
        .pci_write16 = pci_write16,
        .pci_write8 = pci_write8,
        .cpu_id = current_cpu_id,
        .cpu_start = cpu_start,
        .ipi_send = ipi_send,
        .cpu_idle = cpu_idle,
        .halt = halt,
        .shutdown = shutdown,
        .reboot = reboot,
        .kexec = kexec,
        .reboot_poll = vmx_poll_cpu,
        .aspace_query_page = aspace_query_page,
        .rtc_unix_secs = []() -> uint64_t {
            return hal::mc146818_unix_secs([](uint8_t reg) -> uint8_t { outb(kCmosIndex, reg); return inb(kCmosData); });
        },
        .pci_route_irq = pci_route_irq,
        .irq_of_line = irq_of_line,
        .irq_set_mode = irq_set_mode,
        .msi_alloc = msi_alloc,
        .msi_free = msi_free,
        .map_mmio = map_mmio,
        .wait_for_interrupt = wait_for_interrupt,
        .idle_state = idle_state,
        .idle_enter = idle_enter,
        .idle_state_add = idle_state_add,
        .cpu_topology = hal::x86::cpu_topology_op,
        .boot_report = boot_report,
        .cpu_reg_read = hal::x86::cpu_reg_read_op,
        .cpu_reg_write = hal::x86::cpu_reg_write_op,
        .pmu = hal::x86::pmu_op,
        .sideband_read = hal::x86::sideband_read_op,
        .pci_host_info = hal::x86::pci_host_info_op,
        .pci_host_window = hal::x86::pci_host_window_op,
        .pci_host_reserved = pci_host_reserved,
        .iommu_status = iommu_status_op,
        .iommu_create_domain = iommu_create_domain_op,
        .iommu_destroy_domain = iommu_destroy_domain_op,
        .iommu_map_page = iommu_map_page_op,
        .iommu_unmap_page = iommu_unmap_page_op,
        .iommu_attach_device = iommu_attach_device_op,
        .iommu_detach_device = iommu_detach_device_op,
        .vm_query = vm_query_op,
        .vm_create = vm_create_op,
        .vm_destroy = vm_destroy_op,
        .vm_map = vm_map_op,
        .vm_attach_pci = vm_attach_pci_op,
        .vcpu_create = vcpu_create_op,
        .vcpu_get_regs = vcpu_get_regs_op,
        .vcpu_set_regs = vcpu_set_regs_op,
        .vcpu_run = vcpu_run_op,
        .random = hal::x86::random_op,
    };

    const hal::BootInfo boot{
        .abi_version = hal::kAbiVersion,
        .word_bits = static_cast<uint32_t>(sizeof(hal::Word) * 8),
        .boot_cpu_id = 0,
        .page_size = 4096,
        .platform_blob = platform_blob,
        .timer_freq_hz = g_hpet.active ? g_hpet.freq_hz : kPitBaseHz,
        .user_vbase = kUserVirtBase,
        .user_vsize = kUserVirtSize,
        .mem_regions = g_mem.begin(),
        .mem_region_count = g_mem.count(),
        .modules = g_boot_modules,
        .module_count = mod_count,
        .cpu_count = g_cpu.count(),
        .idle_ticks = g_clock_from_pit,
        .console_kind = g_has_com1 ? 3u : 0u, // kConsoleCom1Io only when serial is active
        .console_io_port = g_has_com1 ? kCom1 : 0u,
        .console_irq = g_has_com1 ? 4u : 0u,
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
        .vdso_pa = reinterpret_cast<hal::PhysAddr>(&g_vdso_page[0]),
        .fb_bpp = g_gop_fb_bpp,
        .dev_vbase = kDevVirtBase,
        .dev_vsize = kDevVirtSize,
        .phys_map_base = kDirectBase,
        .acpi_lapic_base = g_acpi_lapic_addr ? g_acpi_lapic_addr : apic_base,
        .acpi_ioapic_base = g_ioapic_base,
        .acpi_ecam_base = g_pcie_ecam_base,
        .acpi_ecam_end_bus = g_pcie_ecam_end_bus,
        .acpi_ecam_start_bus = g_pcie_ecam_start_bus,
        .acpi_cpu_count = g_acpi.cpu_count ? g_cpu.count() + g_unreachable_cpus : 0u,
        .acpi_hpet_base = g_acpi.hpet_base,
        .acpi_hpet_hz = g_hpet.active ? g_hpet.freq_hz : 0ULL,
        .acpi_pm1a_cnt = g_acpi.pm1a_cnt,
        .acpi_s5_typa = g_acpi.s5_typa,
        .acpi_s5_valid = g_acpi.s5_valid,
        .acpi_aml_nodes = g_acpi.aml_nodes,
        .acpi_prt_count = g_acpi.prt_count,
        .acpi_rsdp = g_acpi.rsdp,
        .cmdline = g_cmdline,
        .acpi_bsp_apic_id = boot_apic_id(),
#ifndef KRNL_GUI
        .console_flags = (g_gop_fb_phys || g_vga_console) ? abi::kConsoleScreenKeyboard : 0u,
#else
        .console_flags = g_vga_console ? abi::kConsoleScreenKeyboard : 0u,
#endif
        .isa_dma_end = g_isa_ram_end,
    };

    kern_main(ops, boot);
}

namespace {

// The identity map ends where user space starts. Returns the address of fn in a copy of the image below that,
// with its base relocations applied; nullptr when no copy is needed or possible. Runs before any data changes.
uint64_t relocated(EfiBootServices* bs, uint64_t fn) {
    const uint64_t image = reinterpret_cast<uint64_t>(&__ImageBase[0]);
    const auto u32_at = [](uint64_t a) { return *reinterpret_cast<const uint32_t*>(a); };
    const uint64_t pe = image + u32_at(image + 0x3Cu);
    const uint32_t size = u32_at(pe + 0x50u), reloc = u32_at(pe + 0xB0u), reloc_size = u32_at(pe + 0xB4u);
    if (image + size <= kIdentityMax) return 0;
    uint64_t to = kIdentityMax - 1u;
    if (bs->allocate_pages(1 /* below address */, 1 /* loader code */, (size + 4095u) / 4096u, &to) != 0) return 0;
    memcpy(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(image), size);
    for (uint32_t off = 0; off + 8u <= reloc_size;) {
        const uint64_t block = to + reloc + off;
        const uint32_t page = u32_at(block), bytes = u32_at(block + 4u);
        if (bytes < 8u) break;
        for (uint32_t e = 8; e < bytes; e += 2u) {
            const uint16_t v = *reinterpret_cast<const uint16_t*>(block + e);
            if ((v >> 12) == 10u) *reinterpret_cast<uint64_t*>(to + page + (v & 0xFFFu)) += to - image; // DIR64
        }
        off += bytes;
    }
    return to + (fn - image);
}

alignas(16) uint8_t g_boot_stack[65536];

[[noreturn]] void boot_efi(const char* name, hal::PhysAddr blob) { boot_common(name, blob); }

} // namespace

extern "C" EfiStatus efi_main(EfiHandle image_handle, EfiSystemTable* system_table) {
    if (const uint64_t to = relocated(system_table->boot_services, reinterpret_cast<uint64_t>(&efi_main)))
        return reinterpret_cast<EfiStatus (*)(EfiHandle, EfiSystemTable*)>(to)(image_handle, system_table);
    g_boot_efi = true;
    efi_puts(system_table, "krnl " KRNL_VERSION " (" KRNL_GIT_REV ", " __DATE__ " " __TIME__ ") x86_64 efi_main\n");
    probe_uefi_load_options(image_handle, system_table);
    if (g_cmdline[0] != '\0') {
        efi_puts(system_table, "krnl: cmdline=");
        efi_puts(system_table, g_cmdline);
        efi_puts(system_table, "\n");
    }
    if (!hal::cmdline_has(g_cmdline, "fb=uga")) probe_uefi_gop(system_table);
    if (g_gop_fb_phys == 0) probe_efi_uga(system_table);
    if (g_gop_fb_phys != 0) {
        efi_puts(system_table, "krnl: fb ");
        efi_put_dec(system_table, g_gop_fb_w);
        efi_puts(system_table, "x");
        efi_put_dec(system_table, g_gop_fb_h);
        efi_puts(system_table, " fb=");
        efi_put_hex(system_table, g_gop_fb_phys);
        efi_puts(system_table, " pitch=");
        efi_put_dec(system_table, g_gop_fb_pitch);
        efi_puts(system_table, "\n");
    } else {
        efi_puts(system_table, "krnl: fb=none\n");
    }
    probe_acpi_madt(system_table);
    efi_puts(system_table, "krnl: acpi cpus=");
    efi_put_dec(system_table, g_acpi.cpu_count);
    efi_puts(system_table, " lapic=");
    efi_put_hex(system_table, g_acpi_lapic_addr);
    efi_puts(system_table, " ioapic=");
    efi_put_hex(system_table, g_ioapic_base);
    efi_puts(system_table, "\nkrnl: exiting UEFI boot services...\n");
    exit_uefi_boot_services(image_handle, system_table);
    // The firmware's stack may be above the identity map.
    const uint64_t top = reinterpret_cast<uint64_t>(g_boot_stack) + sizeof(g_boot_stack) - 32u;
    asm volatile("mov %0, %%rsp; xor %%ebp, %%ebp; call *%1" : : "r"(top), "r"(&boot_efi), "c"("efi"), "d"(uint64_t{0}) : "memory");
    __builtin_unreachable();
}

extern "C" void bzimage_main(uint32_t mb_magic, uint32_t mb_info_pa, uint32_t boot_params_pa) {
    const uint64_t kern_end = (g_bz_meta[3] > 0x100000ULL)
        ? ((g_bz_meta[3] + 0xFFFFFu) & ~0xFFFFFu)
        : 0x02000000ULL;

    // A boot loader can omit the loaded image from its list of free ranges.
    const uint64_t kern_start = reinterpret_cast<uintptr_t>(__ImageBase);
    if (g_bz_meta[3]) remember_ram(kern_start, g_bz_meta[3]);

    auto add_usable = [&](uint64_t base, uint64_t size) {
        if (size == 0ULL) return;
        uint64_t end = base + size;
        if (end < base || end > kDirectMax) end = kDirectMax;
        remember_ram(base, end);
        note_isa_ram(base, end);
        if (base < 0x100000u) base = 0x100000u;
        base = (base + 4095ULL) & ~4095ULL;
        end  = end & ~4095ULL;
        if (end <= base) return;
        // kexec can place the image anywhere in low RAM. Recover both sides.
        if (base < kern_start) g_mem.add(base, (end < kern_start ? end : kern_start) - base);
        if (base < kern_end) base = kern_end;
        if (end > base) g_mem.add(base, end - base);
    };

    g_mem.clear();
    uint64_t rsdp_pa = 0ULL;

    if (mb_magic == hw::kMultibootEax && mb_info_pa != 0u) {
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
        if ((flags & hw::kMultibootCmdline) != 0u && rd32(mb, offsetof(hw::MultibootInfo, cmdline)) != 0u) {
            (void)set_cmdline(reinterpret_cast<const char*>(static_cast<uintptr_t>(rd32(mb, offsetof(hw::MultibootInfo, cmdline)))), sizeof(g_cmdline));
        }
        if ((flags & hw::kMultibootMmap) != 0u) {
            const uint32_t mmap_len  = rd32(mb, offsetof(hw::MultibootInfo, mmap_length));
            const uint32_t mmap_addr = rd32(mb, offsetof(hw::MultibootInfo, mmap_addr));
            uint32_t off = 0;
            while (off + 24u <= mmap_len) {
                const auto* e = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(mmap_addr + off));
                const uint32_t esz = rd32(e, 0);
                const uint64_t base = static_cast<uint64_t>(rd32(e, 4)) | (static_cast<uint64_t>(rd32(e, 8)) << 32);
                const uint64_t size = static_cast<uint64_t>(rd32(e, 12)) | (static_cast<uint64_t>(rd32(e, 16)) << 32);
                const uint32_t type = rd32(e, 20);
                if (type == hw::kE820Ram) add_usable(base, size);
                off += (esz >= 20u) ? (esz + 4u) : 24u;
            }
        }
        if ((flags & hw::kMultibootVbe) != 0u) {
            const uint32_t vbe_pa = rd32(mb, offsetof(hw::MultibootInfo, vbe_mode_info));
            if (vbe_pa != 0u) {
                const auto* vbe = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(vbe_pa));
                const uint32_t pitch = rd16(vbe, 0x10);
                const uint32_t w     = rd16(vbe, 0x12);
                const uint32_t h     = rd16(vbe, 0x14);
                const uint32_t bpp   = vbe[0x19];
                const uint32_t fb_pa = rd32(vbe, 0x28);
                if (fb_pa != 0u && w > 0u && h > 0u && bpp == 32u && pitch >= w * 4u) {
                    g_fb_source    = "vbe";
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

        // setup_header cmd_line_ptr with the high half in ext_cmd_line_ptr.
        const uint64_t cmd_pa = rd32(hw::kHdrCmdline) | (static_cast<uint64_t>(rd32(hw::kBpExtCmdline)) << 32);
        if (cmd_pa != 0u) {
            (void)set_cmdline(reinterpret_cast<const char*>(static_cast<uintptr_t>(cmd_pa)), sizeof(g_cmdline));
        }

        const uint8_t is_vga = bp[hw::kBpVideoType];
        if (is_vga == hw::kVideoVesa || is_vga == hw::kVideoEfi) {
            const uint32_t w = rd16(hw::kBpLfbWidth);
            const uint32_t h = rd16(hw::kBpLfbHeight);
            const uint32_t bpp = rd16(hw::kBpLfbDepth);
            const uint32_t pitch = rd16(hw::kBpLfbPitch);
            const uint64_t fb_lo = rd32(hw::kBpLfbBase);
            const uint64_t fb_hi = (rd32(hw::kBpLfbCaps) & hw::kLfbCap64Bit) ? static_cast<uint64_t>(rd32(hw::kBpLfbBaseHigh)) : 0ULL;
            const uint64_t fb_pa = fb_lo | (fb_hi << 32);
            if (fb_pa != 0ULL && w > 0u && h > 0u && bpp == 32u && pitch >= w * 4u) {
                g_gop_fb_phys  = fb_pa;
                g_gop_fb_w     = w;
                g_gop_fb_h     = h;
                g_gop_fb_pitch = pitch;
                g_gop_fb_bpp   = bpp;
            }
        }

        const uint32_t e820_n = bp[hw::kBpE820Count];
        const uint32_t max_n = (e820_n < hw::kBpE820Max) ? e820_n : hw::kBpE820Max;
        rsdp_pa = rd64(hw::kBpRsdp);
        // MemMap can grow into the former scratch area. Read the whole table first.
        hw::E820Entry ranges[hw::kBpE820Max];
        memcpy(ranges, bp + hw::kBpE820, max_n * sizeof(hw::E820Entry));
        for (uint32_t i = 0; i < max_n; ++i)
            if (ranges[i].type == hw::kE820Ram) add_usable(ranges[i].base, ranges[i].size);
    }

    if (rsdp_pa == 0ULL) rsdp_pa = hal::acpi_find_rsdp_bios();
    init_acpi_from_rsdp(rsdp_pa);

    if (g_mem.count() == 0) {
        g_boot_ram_full = true; // a fallback size cannot establish a safe reboot destination
        add_usable(kern_end, (0x08000000ULL > kern_end) ? (0x08000000ULL - kern_end) : 0x04000000ULL);
    }
    add_isa_ram();

    boot_common("bzimage", static_cast<hal::PhysAddr>(mb_magic == hw::kMultibootEax ? mb_info_pa : boot_params_pa));
}
