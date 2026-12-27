// x86 32-bit PC BIOS HAL (PIC, 16550 UART, CMOS RTC, 2-level paging, PCI)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "hal/hal.h"
#include "abi/vdso.h"
#include "abi/ring.h"
#include "hw/i8042.h"
#include "hw/i8254.h"
#include "hw/i8259.h"
#include "hw/mc146818.h"
#include "hw/multiboot.h"
#include "hw/pci_config.h"
#include "hw/uart16550.h"
#include "hw/x86_regs.h"
#include "../../common/x86_fault.h"
#include "../../common/x86_vm86.h"
#include "../../common/x86_vmx.h"
#include "../../common/acpi.h"
#include "../../common/x86_pci.h"
#include "../../common/x86_vga.h"
#include "../../common/fb_text.h"
#include "../../common/x86_rtc.h"
#include "../../common/aspace_registry.h"
#include "../../common/x86_iomap.h"
#include "../../common/boot_mods.h"
#include "../../common/cmdline.h"
#include "../../common/report.h"
#include "../../common/x86_clock.h"
#include "../../common/x86_mtrr.h"
#include "../../common/x86_idle.h"
#include "../../common/x86_ioapic.h"
#include "../../common/x86_stopwatch.h"
#include "../../common/x86_timer.h"
#include "../../common/percpu.h"
#include "../../common/rtc.h"
#include "../../common/usercopy.h"
#include "../../common/x86_lapic.h"
#include "../../common/x86_msi.h"
#include "../../common/x86_random.h"
#include "../../common/x86_cache.h"
#include "../../common/x86_pmu.h"

extern "C" {
extern char _kernel_end[];

void hal_gdt_flush(uint32_t gdt_ptr_addr);
[[noreturn]] void hal_enter_user_mode_asm(uint32_t entry, uint32_t user_sp);
[[noreturn]] void hal_resume_user_frame_asm(const void* tf, uint32_t kstack_top);
void hal_syscall_entry();
void hal_sysenter_entry();
void hal_amd_syscall_entry();
extern uint32_t hal_amd_kstack;
extern const uint8_t hal_vector_entries[];
void hal_ipi_entry();
void hal_lapic_timer_entry();
void hal_spurious_entry();
extern const uint8_t hal_exception_entries[];
extern char hal_ap_trampoline_start[];
extern char hal_ap_trampoline_end[];
}

struct Vm86Vm;

namespace {

using namespace hw;


constexpr uintptr_t kPhysMapBase    = 0xC0000000u; // PD[768]: higher-half kernel + direct map
constexpr uintptr_t kUserVirtBase   = 0x10000000u; // Per-process user window base (matches user32.ld)
constexpr uint32_t kAcpiWindowPde   = 0x83u; // Present | RW | PS (4 MiB), not global
constexpr size_t    kUserVirtSize   = 0x70000000u; // 1.75 GiB per-process user window (0x10000000..0x80000000)
constexpr uintptr_t kDevVirtBase    = kUserVirtBase + kUserVirtSize; // Device-mapping window (0x80000000..0xC0000000)
constexpr uintptr_t kEcamWinVa      = 0xFE800000u;  // PDE 1018: per-access 4 MiB ECAM window (Ring 0 only)
// Use every full supervisor PDE below ECAM for the permanent RAM map (1000 MiB).
constexpr uint32_t  kPhysMapSize    = kEcamWinVa - kPhysMapBase;
static_assert((kPhysMapSize & 0x3FFFFFu) == 0);
constexpr size_t    kDevVirtSize    = kPhysMapBase - kDevVirtBase;    // 0x80000000..0xC0000000 (1 GiB)

inline uintptr_t phys_ptr(hal::PhysAddr pa) {
    return pa < kPhysMapSize ? (kPhysMapBase + static_cast<uintptr_t>(pa)) : 0u;
}

inline uint32_t virt_to_phys(const void* p) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p) - kPhysMapBase);
}

inline void outb(uint16_t port, uint8_t val) {
    asm volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

inline uint8_t inb(uint16_t port) {
    uint8_t val;
    asm volatile("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

inline void outw(uint16_t port, uint16_t val) {
    asm volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

inline void io_wait() { outb(0x80, 0); }

hal::x86::VgaText<kPhysMapBase + 0xB8000u> g_vga;
hal::FbText g_fb_text; // framebuffer of the boot loader
bool g_screen_released = false; // a driver has the display: neither its framebuffer nor VGA memory and registers
bool g_has_com1 = false;

void serial_init() {
    outb(kCom1 + kUartScr, 0x5A);
    g_has_com1 = inb(kCom1 + kUartScr) == 0x5A;
    outb(kCom1 + kUartScr, 0xA5);
    g_has_com1 = g_has_com1 && inb(kCom1 + kUartScr) == 0xA5;
    if (!g_has_com1) return;
    outb(kCom1 + kUartIer, 0);
    outb(kCom1 + kUartLcr, kUartLcrDlab);
    outb(kCom1 + kUartDll, 1);
    outb(kCom1 + kUartDlm, 0);
    outb(kCom1 + kUartLcr, kUartLcr8);
    outb(kCom1 + kUartFcr, kUartFcrStart);
    outb(kCom1 + kUartMcr, kUartMcrStart);
}

void serial_putc_raw(char c) {
    if (!g_has_com1) return;
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if ((inb(kCom1 + kUartLsr) & kUartLsrThre) != 0) break;
    }
    outb(kCom1, static_cast<uint8_t>(c));
}

void console_write_screen(const char* str, size_t len) {
    if (g_screen_released) return;
    if (g_fb_text.pixels) return g_fb_text.write(str, len);
    for (size_t i = 0; i < len; ++i) g_vga.putc(str[i]);
    g_vga.update_cursor(outb);
}

void console_write(const char* str, size_t len) {
    console_write_screen(str, len); // first, it cannot wait for a device
    for (size_t i = 0; i < len; ++i) {
        if (str[i] == '\n') serial_putc_raw('\r');
        serial_putc_raw(str[i]);
    }
}

void console_putc(char c) { console_write(&c, 1); }

struct [[gnu::packed]] GdtEntry {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t  base_mid;
    uint8_t  access;
    uint8_t  gran;
    uint8_t  base_high;
};

struct [[gnu::packed]] DescriptorPtr {
    uint16_t limit;
    uint32_t base;
};

struct [[gnu::packed]] Tss32 {
    uint32_t prev_tss, esp0, ss0, esp1, ss1, esp2, ss2, cr3;
    uint32_t eip, eflags, eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t es, cs, ss, ds, fs, gs, ldt;
    uint16_t trap, iomap_base;
};
struct [[gnu::packed]] IoTss32 {
    Tss32   cpu;
    uint8_t iomap[8193];        // task_grant_io; the byte after the map denies, as the SDM asks
    uint8_t iomap_ranges[8193]; // aspace_io_allow, loaded per address space
    uint8_t vm86_irb[32];       // 256-bit Software Interrupt Redirection Bitmap for CR4.VME (at sizeof(IoTss32) - 32)
};
static_assert(sizeof(IoTss32) <= 0xFFFFu);

// GDT slots, the same in every CPU's own table.
enum : uint32_t { kGdtTss = 5, kGdtDfTss, kGdtCpuId, kGdtTls, kGdtLdt, kGdtEspFix, kGdtSlots };

struct TrapFrame;

struct alignas(64) Cpu {
    uint32_t id;
    uint32_t hw_id; // APIC id
    TrapFrame* task;
    hal::TaskContext* ctx;
    hal::AspaceId aspace;        // address space of the current task
    bool sysenter_tf;            // user EFLAGS.TF was set on SYSENTER/SYSCALL entry
    hal::AspaceId loaded_aspace; // address space in CR3
    bool tss_io_open;
    hal::x86::IoLoaded io_loaded;
    uint64_t clock_checked; // of CycleClock::check()
    hal::x86::MsiVectors msi;
    GdtEntry gdt[kGdtSlots];
    IoTss32 tss;
    // Double faults switch to their own task and stack so a broken kernel stack is reported instead of resetting.
    Tss32 df_tss;
    alignas(16) uint8_t df_stack[8192];
    alignas(16) uint8_t stack[16384]; // secondary boot stack, then trap stack
    uint32_t vmxon_pa; // region for VMX operation, from its first use on
    bool vmx_active;
    uint64_t loaded_vmcs_pa;
    volatile uint64_t vmcs_clear_req;
    hal::x86::IntelVmx::CpuVpids vmx_vpids;
    uint32_t vm86_host_esp;
    uint32_t vm86_host_cr3;
    uint32_t vm86_pending[8]; // bitmask of host IRQ vectors EOI'd during VM86 runs, awaiting kernel callbacks
    uint32_t vm86_guest_pc;
    uint32_t vm86_guest_cs;
    Vm86Vm* fpu_vm;
    volatile uint32_t fpu_flush_req;
    hal::Word irq_pc;
    hal::Word irq_fp;
    uint8_t irq_mode; // 0 = none, 1 = user, 2 = kernel, 3 = guest
    alignas(16) uint8_t vm86_stack[4096];
};
hal::PerCpu<Cpu> g_cpu;

// The CPU id is the segment limit of a GDT slot: LSL reads it without memory-mapped I/O.
hal::CpuId current_cpu_id() {
    uint32_t id = 0;
    asm("lsl %1, %0" : "+r"(id) : "r"(kGdtCpuId * 8u) : "cc");
    return id;
}
inline Cpu& this_cpu() { return g_cpu[current_cpu_id()]; }

hal::AcpiInfo g_acpi{};
hal::HpetState g_hpet{};
hal::x86::Lapic g_lapic{};
uint32_t g_lapic_base = 0;
uint32_t g_ioapic_base = 0;
hal::x86::IoApic g_ioapic{};
uint32_t g_bsp_cr4_bits = 0x00000010u;
bool g_has_vme = false;
bool g_has_fxsr = false;
uint64_t g_xsave_mask = 0;
bool g_has_xsaveopt = false;
alignas(64) uint8_t g_zero_fpu[sizeof(hal::TaskContext::fpu)]{};
bool g_zero_fpu_ready = false;

inline void write_xcr0(uint64_t val) {
    asm volatile("xsetbv" : : "c"(0u), "a"(static_cast<uint32_t>(val)),
                 "d"(static_cast<uint32_t>(val >> 32)) : "memory");
}

enum class IoMode : uint8_t { kNone, kAll, kRanges };

void tss_set_io_bitmap(Cpu& c, IoMode mode) {
    c.tss_io_open = mode != IoMode::kNone;
    c.tss.cpu.iomap_base = mode == IoMode::kAll      ? static_cast<uint16_t>(__builtin_offsetof(IoTss32, iomap))
                         : mode == IoMode::kRanges ? static_cast<uint16_t>(__builtin_offsetof(IoTss32, iomap_ranges))
                                                   : static_cast<uint16_t>(sizeof(IoTss32));
}

void set_gdt_entry(GdtEntry& e, uint32_t base, uint32_t limit, uint8_t access, uint8_t gran) {
    e.limit_low = static_cast<uint16_t>(limit & 0xFFFF);
    e.base_low  = static_cast<uint16_t>(base & 0xFFFF);
    e.base_mid  = static_cast<uint8_t>((base >> 16) & 0xFF);
    e.access    = access;
    e.gran      = static_cast<uint8_t>(((limit >> 16) & 0x0F) | (gran & 0xF0));
    e.base_high = static_cast<uint8_t>((base >> 24) & 0xFF);
}

extern uint32_t g_kern_pd[1024];

void df_hex(const char* name, uint32_t v) {
    char b[20];
    size_t n = 0;
    while (*name) b[n++] = *name++;
    b[n++] = '=';
    for (int i = 7; i >= 0; --i) b[n++] = "0123456789abcdef"[(v >> (i * 4)) & 0xFu];
    b[n++] = ' ';
    console_write(b, n);
}

// Entered by the #DF task gate: the faulting context is in the TSS named by the back link.
[[noreturn]] void df_task() {
    const Cpu& me = this_cpu();
    uint32_t cr2;
    asm volatile("mov %%cr2, %0" : "=r"(cr2));
    static constexpr char kHdr[] = "\n[hal] DOUBLE FAULT ";
    console_write(kHdr, sizeof(kHdr) - 1);
    df_hex("cr2", cr2);
    {
        const Tss32& t = me.tss.cpu;
        df_hex("cpu", me.id);
        df_hex("eip", t.eip), df_hex("cs", t.cs), df_hex("eflags", t.eflags), df_hex("cr3", t.cr3);
        console_write("\n", 1);
        df_hex("eax", t.eax), df_hex("ebx", t.ebx), df_hex("ecx", t.ecx), df_hex("edx", t.edx);
        df_hex("esi", t.esi), df_hex("edi", t.edi), df_hex("ebp", t.ebp), df_hex("esp", t.esp);
        df_hex("esp0", t.esp0);
        console_write("\n", 1);
        // Only the identity-mapped kernel image is known to be readable here.
        const uint32_t lo = kPhysMapBase + 0x00100000u, hi = reinterpret_cast<uint32_t>(_kernel_end);
        for (uint32_t i = 0; i < 16u; ++i) {
            const uint32_t a = t.esp + i * 4u;
            if (a < lo || a + 4u > hi) break;
            df_hex("", *reinterpret_cast<const uint32_t*>(a));
        }
        console_write("\n", 1);
    }
    for (;;) asm volatile("cli; hlt");
}

// Per-CPU event log in the 64 KiB after the kernel image; it survives a warm reset of the same image and is
// printed at the next boot, the only trace a triple fault leaves. A deliberate reboot or shutdown clears it.
constexpr uint32_t kCrumbBytes = 0x10000u, kCrumbMagic = 0x6b726e6cu, kCrumbEvents = 48;
enum : uint32_t { kCrumbTrap = 1, kCrumbSwitch, kCrumbDestroy };
struct Crumb {
    uint32_t tsc, kind, a, b;
};
struct CrumbCpu {
    uint32_t magic, pos;
    Crumb ev[kCrumbEvents];
};
constexpr uint32_t kCrumbCpus = kCrumbBytes / sizeof(CrumbCpu);
bool g_crumbs_on = false;

uint32_t crumb_base() { return (virt_to_phys(_kernel_end) + kCrumbBytes - 1u) & ~(kCrumbBytes - 1u); }
// Boot reservation: kernel image, embedded boot modules and the event log
uint32_t reserved_end() { return crumb_base() + kCrumbBytes; }
CrumbCpu* crumbs() { return reinterpret_cast<CrumbCpu*>(phys_ptr(crumb_base())); }

void crumb(uint32_t cpu, uint32_t kind, uint32_t a, uint32_t b) {
    if (!g_crumbs_on || cpu >= kCrumbCpus) return;
    CrumbCpu& c = crumbs()[cpu];
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    c.ev[c.pos % kCrumbEvents] = Crumb{lo, kind, a, b};
    ++c.pos;
}

void crumbs_clear() {
    for (uint32_t c = 0; c < kCrumbCpus; ++c) crumbs()[c].magic = 0, crumbs()[c].pos = 0;
}

void crumbs_report_and_arm() {
    static constexpr const char* kKind[] = {"?", "trap", "switch", "destroy"};
    for (uint32_t c = 0; c < kCrumbCpus; ++c) {
        const CrumbCpu& cc = crumbs()[c];
        if (cc.magic != kCrumbMagic || !cc.pos) continue;
        static constexpr char kHdr[] = "[hal] events before the last reset: ";
        console_write(kHdr, sizeof(kHdr) - 1);
        df_hex("cpu", c), df_hex("count", cc.pos);
        console_write("\n", 1);
        const uint32_t n = cc.pos < kCrumbEvents ? cc.pos : kCrumbEvents;
        const uint32_t last = cc.ev[(cc.pos - 1u) % kCrumbEvents].tsc;
        for (uint32_t i = cc.pos - n; i < cc.pos; ++i) {
            const Crumb& e = cc.ev[i % kCrumbEvents];
            const char* k = kKind[e.kind < 4u ? e.kind : 0u];
            console_write("  ", 2);
            size_t kl = 0;
            while (k[kl]) ++kl;
            console_write(k, kl);
            console_write(" ", 1);
            df_hex("a", e.a), df_hex("b", e.b), df_hex("dtsc", last - e.tsc);
            console_write("\n", 1);
        }
    }
    for (uint32_t c = 0; c < kCrumbCpus; ++c) crumbs()[c].pos = 0, crumbs()[c].magic = kCrumbMagic;
    g_crumbs_on = true;
}

void init_cpu_record(Cpu& c, uint32_t id, uint32_t hw_id) {
    c.id = id;
    c.hw_id = hw_id;
    c.aspace = hal::kInvalidAspace;
    c.loaded_aspace = 0xFFFFFFFFu;

    c.tss.cpu.ss0 = 0x10;
    c.tss.cpu.esp0 = reinterpret_cast<uint32_t>(&c.stack[sizeof(c.stack)]);
    c.tss.iomap[8192] = 0xFFu;
    __builtin_memset(c.tss.iomap_ranges, 0xFF, sizeof(c.tss.iomap_ranges));
    auto deny = [&](uint16_t port) { c.tss.iomap[port >> 3] |= static_cast<uint8_t>(1u << (port & 7u)); };
    for (uint16_t p = kPic1Cmd; p <= kPic1Data; ++p) deny(p);
    for (uint16_t p = kPitCh0; p <= kPitCmd; ++p) deny(p);
    for (uint16_t p = kCmosIndex; p <= kCmosData; ++p) deny(p);
    for (uint16_t p = kPic2Cmd; p <= kPic2Data; ++p) deny(p);
    for (uint16_t p = kPciConfigAddr; p <= kPciConfigEnd; ++p) deny(p); // PCI config & reset (0xCF9)
    // CR4.VME IRB: 0 = hardware real-mode IVT delivery, 1 = trap #GP to monitor (DPMI-hookable 1Ch/23h/24h).
    __builtin_memset(c.tss.vm86_irb, 0, sizeof(c.tss.vm86_irb));
    c.tss.vm86_irb[0x1Cu >> 3] |= static_cast<uint8_t>(1u << (0x1Cu & 7u));
    c.tss.vm86_irb[0x23u >> 3] |= static_cast<uint8_t>(1u << (0x23u & 7u));
    c.tss.vm86_irb[0x24u >> 3] |= static_cast<uint8_t>(1u << (0x24u & 7u));
    c.tss.cpu.iomap_base = static_cast<uint16_t>(sizeof(IoTss32));

    c.df_tss.ss0 = c.df_tss.ss = c.df_tss.ds = c.df_tss.es = c.df_tss.fs = c.df_tss.gs = 0x10;
    c.df_tss.cs = 0x08;
    c.df_tss.eip = reinterpret_cast<uint32_t>(&df_task);
    c.df_tss.esp = c.df_tss.esp0 = reinterpret_cast<uint32_t>(&c.df_stack[sizeof(c.df_stack)]);
    c.df_tss.eflags = 0x2u;
    c.df_tss.cr3 = virt_to_phys(&g_kern_pd[0]);
    c.df_tss.iomap_base = static_cast<uint16_t>(sizeof(Tss32));

    set_gdt_entry(c.gdt[1], 0, 0xFFFFF, 0x9A, 0xCF);
    set_gdt_entry(c.gdt[2], 0, 0xFFFFF, 0x92, 0xCF);
    set_gdt_entry(c.gdt[3], 0, 0xFFFFF, 0xFA, 0xCF);
    set_gdt_entry(c.gdt[4], 0, 0xFFFFF, 0xF2, 0xCF);
    set_gdt_entry(c.gdt[kGdtTss], reinterpret_cast<uint32_t>(&c.tss), sizeof(IoTss32) - 1, 0x89, 0x00);
    set_gdt_entry(c.gdt[kGdtDfTss], reinterpret_cast<uint32_t>(&c.df_tss), sizeof(Tss32) - 1, 0x89, 0x00);
    set_gdt_entry(c.gdt[kGdtCpuId], 0, id, 0x90, 0x40);
    set_gdt_entry(c.gdt[kGdtEspFix], reinterpret_cast<uint32_t>(c.vm86_stack), sizeof(c.vm86_stack) - 1u, 0x92, 0x40);
}

// Loads the calling CPU's own GDT and TSS.
void load_gdt_and_tss(Cpu& c) {
    const DescriptorPtr ptr{sizeof(c.gdt) - 1, reinterpret_cast<uint32_t>(&c.gdt[0])};
    hal_gdt_flush(reinterpret_cast<uint32_t>(&ptr));
    asm volatile("ltr %%ax" : : "a"(static_cast<uint16_t>(kGdtTss * 8u)));
}

alignas(4096) uint32_t g_kern_pd[1024];
struct AspaceRec {
    uint32_t* pd;
    bool io_allowed;
    hal::x86::IoGrant io_ranges;
};
hal::AspaceRegistry<AspaceRec> g_aspaces; // no TLB tags: IDs are bounded only by memory

hal::MemMap g_mem{kPhysMapSize, kPhysMapBase};
hal::BootModule g_boot_modules[hal::kBootModules];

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


struct [[gnu::packed]] VbeModeInfo {
    uint16_t attributes;
    uint8_t  win_a, win_b;
    uint16_t granularity, win_size, seg_a, seg_b;
    uint32_t win_func_ptr;
    uint16_t pitch;
    uint16_t width, height;
    uint8_t  w_char, y_char, planes, bpp, banks;
    uint8_t  memory_model, bank_size, image_pages, reserved0;
    uint8_t  red_mask, red_pos, green_mask, green_pos, blue_mask, blue_pos;
    uint8_t  rsvd_mask, rsvd_pos, direct_color_attrs;
    uint32_t phys_base_ptr;
    uint32_t offscreen_mem_off;
    uint16_t offscreen_mem_size;
    uint16_t lin_pitch;
};

uint64_t g_vbe_fb_phys = 0;
uint32_t g_vbe_fb_w = 0;
uint32_t g_vbe_fb_h = 0;
uint32_t g_vbe_fb_pitch = 0;
uint32_t g_vbe_fb_bpp = 0;
char g_cmdline[256]{};


uint64_t g_mem_beyond_window = 0;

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

// Low memory that the allocator never gets, for what the next kernel reads: the information of a Multiboot loader.
// The memory map of our loader stays there from the start.
constexpr uint32_t kNextInfo = 0x5000u, kNextCmdline = 0x5080u, kNextMap = 0x5200u, kNextMapEnd = 0x7C00u;
uint32_t g_next_map_len = 0; // 0: unknown, or too long

void keep_memory_map(uint32_t pa, uint32_t len) {
    if (len > kNextMapEnd - kNextMap) return;
    __builtin_memmove(reinterpret_cast<void*>(phys_ptr(kNextMap)), reinterpret_cast<const void*>(phys_ptr(pa)), len);
    g_next_map_len = len;
}

void discover_multiboot_memory(uint32_t magic, uint32_t mb_addr) {
    uint32_t map_pa = 0, map_len = 0;
    g_mem.clear();
    const uint64_t resv_end = reserved_end();

    if (magic == hw::kMultibootEax && mb_addr != 0 && phys_ptr(mb_addr) != 0) {
        const auto* mb = reinterpret_cast<const hw::MultibootInfo*>(phys_ptr(mb_addr));
        if ((mb->flags & hw::kMultibootMmap) != 0 && mb->mmap_addr != 0 && mb->mmap_length > 0 && phys_ptr(mb->mmap_addr) != 0) {
            map_pa = mb->mmap_addr;
            map_len = mb->mmap_length;
            uint32_t off = 0;
            while (off < mb->mmap_length) {
                const auto* e = reinterpret_cast<const hw::MultibootMmapEntry*>(phys_ptr(mb->mmap_addr + off));
                if (e->type == hw::kE820Ram && e->len > 0) {
                    uint64_t end = e->addr + e->len;
                    note_isa_ram(e->addr, end);
                    if (end > kPhysMapSize) {
                        g_mem_beyond_window += end - (e->addr > kPhysMapSize ? e->addr : kPhysMapSize);
                        end = kPhysMapSize;
                    }
                    const uint64_t base = e->addr < resv_end ? resv_end : e->addr;
                    if (end > base) g_mem.add(base, end - base);
                }
                off += e->size + sizeof(e->size);
            }
        }
        if ((mb->flags & hw::kMultibootCmdline) != 0 && mb->cmdline != 0 && phys_ptr(mb->cmdline) != 0) {
            const auto* src = reinterpret_cast<const char*>(phys_ptr(mb->cmdline));
            size_t i = 0;
            while (i + 1 < sizeof(g_cmdline) && src[i] != '\0') {
                g_cmdline[i] = src[i];
                ++i;
            }
            g_cmdline[i] = '\0';
        }
        if ((mb->flags & hw::kMultibootFramebuffer) != 0 && mb->framebuffer_type == 1u &&
            mb->framebuffer_addr != 0 && mb->framebuffer_addr < 0x100000000ULL &&
            mb->framebuffer_bpp == 32u && mb->framebuffer_width > 0 && mb->framebuffer_height > 0 &&
            mb->framebuffer_pitch >= mb->framebuffer_width * 4u) {
            g_vbe_fb_phys  = mb->framebuffer_addr;
            g_vbe_fb_w     = mb->framebuffer_width;
            g_vbe_fb_h     = mb->framebuffer_height;
            g_vbe_fb_pitch = mb->framebuffer_pitch;
            g_vbe_fb_bpp   = mb->framebuffer_bpp;
        } else if ((mb->flags & hw::kMultibootVbe) != 0 && mb->vbe_mode_info != 0 && phys_ptr(mb->vbe_mode_info) != 0) {
            const auto* vmi = reinterpret_cast<const VbeModeInfo*>(phys_ptr(mb->vbe_mode_info));
            const uint32_t pitch = (vmi->lin_pitch != 0) ? vmi->lin_pitch : vmi->pitch;
            if ((vmi->attributes & 0x80u) != 0 && vmi->bpp == 32u && vmi->phys_base_ptr != 0 &&
                vmi->width > 0 && vmi->height > 0 && pitch >= static_cast<uint32_t>(vmi->width) * 4u) {
                g_vbe_fb_phys  = static_cast<uint64_t>(vmi->phys_base_ptr);
                g_vbe_fb_w     = vmi->width;
                g_vbe_fb_h     = vmi->height;
                g_vbe_fb_pitch = pitch;
                g_vbe_fb_bpp   = vmi->bpp;
            }
        }
    }

    keep_memory_map(map_pa, map_len); // overwrites tables that a loader left there

    if (g_mem.count() == 0) {
        g_mem.add(resv_end, 64 * 1024 * 1024);
    }
    // The loader's tables can be in this memory, so it joins the map after they are read.
    if (g_isa_ram_end > g_isa_ram) g_mem.add(g_isa_ram, g_isa_ram_end - g_isa_ram);
}

const hal::KernelCallbacks* g_callbacks = nullptr;
constexpr size_t kApicPdeIdx = 0xFEC00000u >> 22; // PDE 1019: [0xFEC00000..0xFEFFFFFF] (IOAPIC + LAPIC)
constexpr size_t kEcamPdeIdx = kEcamWinVa >> 22;
constexpr size_t kVdsoPdeIdx = 0xFF000000u >> 22; // PDE 1020: [0xFF000000..0xFF000FFF] (1-page read/exec vDSO)
alignas(4096) uint32_t g_vdso_pt[1024]{};
alignas(4096) uint8_t  g_vdso_page[4096]{};
// Kernel device mappings after boot: the boot PDEs, then free kernel PDEs taken when needed and copied into every
// address space (g_kpd_lock orders that against the copy of the kernel half into a new one). Lock order: g_mmio_lock, then
// the PMM lock (alloc_pt_page) or g_kpd_lock; nothing is allocated or freed under g_kpd_lock, nothing takes g_mmio_lock.
constexpr uintptr_t kMmioWinVa = 0xFF400000u;
constexpr size_t kMmioBootPdes = 2, kMmioPdeIdx = kMmioWinVa >> 22;
alignas(4096) uint32_t g_mmio_pt[kMmioBootPdes * 1024u]{};
uint32_t g_mmio_pdes[1024 / 32]{};
uint32_t g_mmio_lock = 0, g_kpd_lock = 0;
void spin_lock(uint32_t& l) {
    while (__atomic_exchange_n(&l, 1u, __ATOMIC_ACQUIRE)) asm volatile("pause");
}
void spin_unlock(uint32_t& l) { __atomic_store_n(&l, 0u, __ATOMIC_RELEASE); }
void vm86_set_kernel_pde(size_t i, uint32_t pde);
enum class FastSyscall : uint8_t { kInt80 = 0, kSysenter, kAmdSyscall };
FastSyscall g_fast_syscall = FastSyscall::kInt80;
bool g_pat_wc = false;
hal::x86::MtrrState g_mtrr{};

// IA32_PAT: power-on layout (WB, WT, UC-, UC) x2 with entry 1 changed to WC; same value on every CPU.
void init_pat() {
    uint32_t eax = 1, ebx = 0, ecx = 0, edx = 0;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if ((edx & (1u << 16)) == 0) return;
    asm volatile("wrmsr" : : "c"(hw::kMsrPat), "a"(0x00070106u), "d"(0x00070406u));
    asm volatile("wbinvd" ::: "memory");
    g_pat_wc = true;
}

void init_paging_pse() {
    constexpr uint32_t kPdePresent = 1u << 0;
    constexpr uint32_t kPdeRw      = 1u << 1;
    constexpr uint32_t kPdePcd     = 1u << 4;
    constexpr uint32_t kPdePs4M    = 1u << 7;
    constexpr uint32_t kPdeGlobal  = 1u << 8;

    // Probe CPUID.01H:EDX[13] (PGE) so kernel 4 MiB pages stay pinned across CR3 switches.
    uint32_t eax = 1, ebx = 0, ecx = 0, edx = 0;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    const bool has_pge = (edx & (1u << 13)) != 0;
    const uint32_t gbit = has_pge ? kPdeGlobal : 0u;

    // Map [kPhysMapBase, kEcamWinVa) with supervisor-only 4 MiB pages.
    for (uint32_t i = 0; i < 1024; ++i) g_kern_pd[i] = 0;
    for (uint32_t i = 0; i < (kPhysMapSize >> 22); ++i) {
        g_kern_pd[(kPhysMapBase >> 22) + i] = (i * 0x00400000u) | kPdePresent | kPdeRw | kPdePs4M | gbit;
    }
    // Map [0xFEC00000, 0xFF000000) uncacheable (PCD) for IOAPIC (0xFEC00000) & LAPIC (0xFEE00000).
    // Map 1-page read/exec-only vDSO at 0xFF000000 (PD[1020]) shared across all user address spaces.
    g_vdso_page[0] = 0xCDu; g_vdso_page[1] = 0x80u; g_vdso_page[2] = 0xC3u; // default: int $0x80; ret
    g_vdso_pt[0] = virt_to_phys(&g_vdso_page[0]) | kPdePresent | (1u << 2); // Present | User (RO/X)
    g_kern_pd[kVdsoPdeIdx] = virt_to_phys(&g_vdso_pt[0]) | kPdePresent | (1u << 2);

    g_kern_pd[kApicPdeIdx] = 0xFEC00000u | kPdePresent | kPdeRw | kPdePcd | kPdePs4M | gbit;
    for (size_t i = 0; i < kMmioBootPdes; ++i) {
        g_kern_pd[kMmioPdeIdx + i] = virt_to_phys(&g_mmio_pt[i * 1024u]) | kPdePresent | kPdeRw;
        g_mmio_pdes[(kMmioPdeIdx + i) >> 5] |= 1u << ((kMmioPdeIdx + i) & 31u);
    }

    const uint32_t pd_phys = virt_to_phys(&g_kern_pd[0]);
    uint32_t cr4_bits = has_pge ? 0x00000090u : 0x00000010u; // PSE | (PGE)
    uint32_t max_leaf = 0, lb = 0, lc = 0, ld = 0;
    asm volatile("cpuid" : "+a"(max_leaf), "=b"(lb), "=c"(lc), "=d"(ld));
    if (max_leaf >= 7u) {
        uint32_t a7 = 7u, b7 = 0, c7 = 0, d7 = 0;
        asm volatile("cpuid" : "+a"(a7), "=b"(b7), "+c"(c7), "=d"(d7));
        if (b7 & (1u << 7))  cr4_bits |= (1u << 20); // SMEP
        if (b7 & (1u << 20)) cr4_bits |= (1u << 21); // SMAP
    }
    bool has_xsave = false;
    if (max_leaf >= 1u) {
        uint32_t a1 = 1u, b1 = 0, c1 = 0, d1 = 0;
        asm volatile("cpuid" : "+a"(a1), "=b"(b1), "=c"(c1), "=d"(d1));
        if (d1 & (1u << 1)) { // CPUID.1:EDX[1] = VME (Virtual-8086 Mode Extensions)
            g_has_vme = true;
            cr4_bits |= static_cast<uint32_t>(hw::kCr4Vme);
        }
        if ((d1 & (1u << 24)) && (d1 & (1u << 25))) { // FXSR + SSE
            g_has_fxsr = true;
            cr4_bits |= (1u << 9) | (1u << 10); // CR4.OSFXSR | OSXMMEXCPT
            has_xsave = (c1 & (1u << 26)) != 0;
        }
    }
    if (has_xsave && max_leaf >= 0xDu) {
        cr4_bits |= (1u << 18); // CR4.OSXSAVE
    }
    g_bsp_cr4_bits = cr4_bits;
    asm volatile(
        "mov %0, %%cr3\n"
        "mov %%cr4, %%eax\n"
        "or %1, %%eax\n"
        "mov %%eax, %%cr4\n"
        "mov %%cr0, %%eax\n"
        "and $0xFFFFFFF3, %%eax\n"
        "or $0x80010022, %%eax\n"
        "mov %%eax, %%cr0\n"
        "fninit\n"
        : : "r"(pd_phys), "r"(cr4_bits) : "eax", "memory");
    if (cr4_bits & (1u << 18)) {
        uint32_t ad = 0xDu, bd = 0, cd = 0, dd = 0;
        asm volatile("cpuid" : "+a"(ad), "=b"(bd), "+c"(cd), "+d"(dd));
        uint64_t want = 0x3ULL; // x87 | SSE
        if (ad & (1u << 2)) want |= (1ULL << 2); // AVX (YMM0..7)
        auto try_xcr0 = [](uint64_t mask) -> bool {
            write_xcr0(mask);
            uint32_t a = 0xDu, b = 0, c = 0, d = 0;
            asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "+d"(d));
            return b <= sizeof(hal::TaskContext::fpu);
        };
        if (!try_xcr0(want)) {
            want = 0x3ULL;
            if (!try_xcr0(want)) want = 0;
        }
        g_xsave_mask = want;
        if (g_xsave_mask) {
            uint32_t a1 = 0xDu, b1 = 0, c1 = 1u, d1 = 0;
            asm volatile("cpuid" : "+a"(a1), "=b"(b1), "+c"(c1), "=d"(d1));
            g_has_xsaveopt = (a1 & 1u) != 0;
        } else {
            cr4_bits &= ~(1u << 18);
            g_bsp_cr4_bits = cr4_bits;
            asm volatile("mov %%cr4, %%eax\n and $0xFFFBFFFF, %%eax\n mov %%eax, %%cr4\n" ::: "eax", "memory");
        }
    }
    g_cpu[0].loaded_aspace = 0;
    init_pat();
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
    if (!g_callbacks || !g_callbacks->alloc_pt_page) return hal::kInvalidAspace;
    const hal::AspaceId id = g_aspaces.alloc();
    if (id == hal::kInvalidAspace) return id;
    const hal::PhysAddr pd_pa = g_callbacks->alloc_pt_page();
    if (pd_pa == 0 || !phys_ptr(pd_pa)) {
        if (pd_pa && g_callbacks->free_pt_page) g_callbacks->free_pt_page(pd_pa);
        g_aspaces.release(id);
        return hal::kInvalidAspace;
    }
    auto* pd = reinterpret_cast<uint32_t*>(phys_ptr(pd_pa));
    for (size_t i = 0; i < 768; ++i) pd[i] = 0;
    spin_lock(g_kpd_lock);
    for (size_t i = 768; i < 1024; ++i) pd[i] = g_kern_pd[i];
    g_aspaces.get(id)->pd = pd;
    spin_unlock(g_kpd_lock);
    return id;
}

void aspace_destroy(hal::AspaceId aspace) {
    AspaceRec* r = g_aspaces.get(aspace);
    if (!r) return;
    Cpu& me = this_cpu();
    crumb(me.id, kCrumbDestroy, aspace, reinterpret_cast<uint32_t>(r->pd));
    if (me.loaded_aspace == aspace) {
        me.loaded_aspace = 0;
        const uint32_t cr3 = virt_to_phys(&g_kern_pd[0]);
        asm volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
    }
    spin_lock(g_kpd_lock);
    uint32_t* pd = r->pd;
    r->pd = nullptr;
    spin_unlock(g_kpd_lock);
    if (pd && g_callbacks && g_callbacks->free_pt_page) {
        for (size_t i = 0; i < 768; ++i) {
            if ((pd[i] & 1u) != 0u) {
                g_callbacks->free_pt_page(static_cast<hal::PhysAddr>(pd[i] & ~0xFFFu));
                pd[i] = 0;
            }
        }
        g_callbacks->free_pt_page(static_cast<hal::PhysAddr>(virt_to_phys(pd)));
    }
    {
        hal::x86::IoMapGuard g;
        r->io_ranges.release(io_map_pages());
    }
    for (uint32_t c = 0; c < g_cpu.count(); ++c) {
        if (g_cpu[c].loaded_aspace == aspace) g_cpu[c].loaded_aspace = 0xFFFFFFFFu;
    }
    g_aspaces.release(aspace);
}

bool aspace_map_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr pa, uint32_t flags) {
    if ((va & 0xFFF) != 0 || (pa & 0xFFF) != 0 || pa >= 0x100000000ULL) return false;
    if (va < kUserVirtBase || va >= kDevVirtBase + kDevVirtSize) return false;
    const AspaceRec* r = g_aspaces.get(aspace);
    uint32_t* pd = r ? r->pd : nullptr;
    if (!pd) return false;

    const size_t pd_idx = static_cast<size_t>(va >> 22);
    const size_t pt_idx = static_cast<size_t>((va >> 12) & 0x3FFu);
    uint32_t* pt = nullptr;
    if ((pd[pd_idx] & 1u) != 0u) {
        pt = reinterpret_cast<uint32_t*>(phys_ptr(pd[pd_idx] & ~0xFFFu));
    } else {
        if (flags == 0) return true;
        if (!g_callbacks || !g_callbacks->alloc_pt_page) return false;
        const hal::PhysAddr pt_pa = g_callbacks->alloc_pt_page();
        if (pt_pa == 0 || !phys_ptr(pt_pa)) return false;
        pt = reinterpret_cast<uint32_t*>(phys_ptr(pt_pa));
        for (size_t i = 0; i < 1024; ++i) pt[i] = 0;
        pd[pd_idx] = static_cast<uint32_t>(pt_pa) | (1u << 0) | (1u << 1) | (1u << 2);
    }

    if (flags == 0) {
        pt[pt_idx] = 0;
        if (this_cpu().loaded_aspace == aspace) {
            asm volatile("invlpg (%0)" : : "r"(va) : "memory");
        }
        return true;
    }

    uint32_t pte = static_cast<uint32_t>(pa) | (1u << 0) | (1u << 2); // Present | User
    if (flags & hal::kMapWrite) pte |= (1u << 1);
    if (flags & hal::kMapDevice) {
        // PAT index 1 (PWT) is WC after init_pat(); without PAT use MTRR WC (WB in PTE) if covered, else PCD (UC-).
        if ((flags & hal::kMapWriteCombine) && g_pat_wc) {
            pte |= (1u << 3);
        } else if ((flags & hal::kMapWriteCombine) && g_mtrr.covers_wc(pa)) {
            // Leave PWT=0, PCD=0 (WB) so hardware MTRR WC applies.
        } else {
            pte |= (1u << 4);
        }
    }

    pt[pt_idx] = pte;
    if (this_cpu().loaded_aspace == aspace) {
        asm volatile("invlpg (%0)" : : "r"(va) : "memory");
    }
    return true;
}

bool aspace_query_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr* out_pa, uint32_t* out_flags) {
    if ((va & 0xFFF) != 0) return false;
    if (va < kUserVirtBase || va >= kDevVirtBase + kDevVirtSize) return false;
    const AspaceRec* r = g_aspaces.get(aspace);
    const uint32_t* pd = r ? r->pd : nullptr;
    if (!pd) return false;
    const uint32_t pde = pd[va >> 22];
    if ((pde & 1u) == 0u) return false;
    const auto* pt = reinterpret_cast<const uint32_t*>(phys_ptr(pde & ~0xFFFu));
    const uint32_t pte = pt[(va >> 12) & 0x3FFu];
    if ((pte & 1u) == 0u) return false;
    const hal::PhysAddr pa = static_cast<hal::PhysAddr>(pte & ~0xFFFu);
    if (out_pa) *out_pa = pa;
    if (out_flags) {
        uint32_t f = hal::kMapRead | hal::kMapExec;
        if (pte & (1u << 1)) f |= hal::kMapWrite;
        if (pte & (1u << 4)) f |= hal::kMapDevice;
        else if (pte & (1u << 3)) f |= hal::kMapDevice | hal::kMapWriteCombine;
        else if (g_mtrr.covers_wc(pa)) f |= hal::kMapDevice | hal::kMapWriteCombine;
        *out_flags = f;
    }
    return true;
}

void aspace_switch(hal::AspaceId aspace) {
    Cpu& me = this_cpu();
    if (me.loaded_aspace == aspace) return;
    me.loaded_aspace = aspace;
    uint32_t cr3 = virt_to_phys(&g_kern_pd[0]);
    if (const AspaceRec* r = g_aspaces.get(aspace); r && r->pd) cr3 = virt_to_phys(r->pd);
    crumb(me.id, kCrumbSwitch, aspace, cr3);
    asm volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

inline void fast_copy(void* dst, const void* src, size_t len) {
    using u32_u = uint32_t __attribute__((aligned(1), may_alias));
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    while (len >= 4) {
        *reinterpret_cast<u32_u*>(d) = *reinterpret_cast<const u32_u*>(s);
        d += 4;
        s += 4;
        len -= 4;
    }
    while (len-- > 0) *d++ = *s++;
}

inline void fast_zero(void* dst, size_t len) {
    using u32_u = uint32_t __attribute__((aligned(1), may_alias));
    auto* d = static_cast<uint8_t*>(dst);
    while (len >= 4) {
        *reinterpret_cast<u32_u*>(d) = 0;
        d += 4;
        len -= 4;
    }
    while (len-- > 0) *d++ = 0;
}

void phys_write(hal::PhysAddr pa, const void* src, size_t len) {
    fast_copy(reinterpret_cast<void*>(phys_ptr(pa)), src, len);
}

void phys_zero(hal::PhysAddr pa, size_t len) {
    fast_zero(reinterpret_cast<void*>(phys_ptr(pa)), len);
}

// Beyond the direct map phys_ptr is 0: WBINVD then
void cache_clean(hal::PhysAddr pa, size_t len) { hal::x86::cache_clean_va(phys_ptr(pa), len); }

struct [[gnu::packed]] IdtEntry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  zero;
    uint8_t  type_attr;
    uint16_t offset_high;
};

IdtEntry g_idt[256];
DescriptorPtr g_idt_ptr{};

void set_idt_gate(uint8_t vec, void (*handler)(), uint8_t type_attr) {
    const uint32_t addr = reinterpret_cast<uint32_t>(handler);
    g_idt[vec].offset_low  = static_cast<uint16_t>(addr & 0xFFFF);
    g_idt[vec].selector    = 0x08;
    g_idt[vec].zero        = 0;
    g_idt[vec].type_attr   = type_attr;
    g_idt[vec].offset_high = static_cast<uint16_t>((addr >> 16) & 0xFFFF);
}

void init_machine_check(uint32_t cpu) {
    if (!hal::x86::mca_init(console_putc, cpu)) return;
    uint32_t cr4 = 0;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    asm volatile("mov %0, %%cr4" : : "r"(cr4 | static_cast<uint32_t>(hal::x86::kCr4Mce)) : "memory");
}

void init_idt_and_pic() {
    for (uint32_t v = 0; v < 32; ++v)
        set_idt_gate(static_cast<uint8_t>(v), reinterpret_cast<void (*)()>(reinterpret_cast<uintptr_t>(hal_exception_entries + v * 16u)), v == 3 ? 0xEE : 0x8E);
    g_idt[8] = IdtEntry{0, static_cast<uint16_t>(kGdtDfTss * 8u), 0, 0x85, 0}; // task gate
    for (uint32_t v = 0x20; v <= hal::x86::kMsiLastVector; ++v) {
        set_idt_gate(static_cast<uint8_t>(v), reinterpret_cast<void (*)()>(reinterpret_cast<uintptr_t>(hal_vector_entries + (v - 0x20) * 16u)), 0x8E);
    }
    set_idt_gate(0x80, hal_syscall_entry, 0xEE);
    set_idt_gate(0xF0, hal_ipi_entry, 0x8E);
    set_idt_gate(0xF1, hal_lapic_timer_entry, 0x8E);
    set_idt_gate(0xFF, hal_spurious_entry, 0x8E);

    g_idt_ptr.limit = sizeof(g_idt) - 1;
    g_idt_ptr.base = reinterpret_cast<uint32_t>(&g_idt[0]);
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

uint64_t g_pit_ticks = 0;
uint16_t g_pit_last = 0; // channel 0 count when g_pit_ticks was last updated
bool g_pit_armed = false;
hal::PmTimerState g_pm_timer{};
hal::x86::LapicTimer g_lapic_timer;
hal::x86::TscAndRef g_clock_hw{g_hpet, g_pm_timer, hal::x86::TscReadMode::kRdtsc};
hal::x86::TscRefClock g_clock{g_clock_hw};

bool ref_active() { return g_hpet.active || g_pm_timer.active; }
uint64_t ref_freq_hz() { return g_hpet.active ? g_hpet.freq_hz : g_pm_timer.active ? hal::PmTimerState::kFreqHz : kPitBaseHz; }

void vdso_publish_clock(uint32_t mult, uint32_t shift, uint64_t cycles, uint64_t ticks) {
    static_assert(abi::kX86VdsoClockOffset + sizeof(abi::VdsoClockData) <= 4096u);
    auto* v = reinterpret_cast<abi::VdsoClockData*>(&g_vdso_page[abi::kX86VdsoClockOffset]);
    const uint32_t freq_hz = static_cast<uint32_t>(ref_freq_hz());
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
            switch (g_clock_hw.read_mode) {
            case hal::x86::TscReadMode::kRdtscp:      mode = static_cast<uint32_t>(abi::VdsoTscMode::kRdtscp); break;
            case hal::x86::TscReadMode::kLfenceRdtsc: mode = static_cast<uint32_t>(abi::VdsoTscMode::kLfenceRdtsc); break;
            default:                                  mode = static_cast<uint32_t>(abi::VdsoTscMode::kRdtsc); break;
            }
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

uint32_t g_vdso_boot_mult = 0u;
uint32_t g_vdso_boot_shift = 0u;

// On UP non-invariant-TSC systems (e.g. K6-2+/K6-III+), keep pmtimer/hpet as the kernel clocksource
// while publishing a rescalable vDSO TSC window anchored to it.
void init_up_vdso_tsc() {
    if (g_cpu.count() != 1u || !ref_active() || hal::cmdline_has(g_cmdline, "notsc")) return;
    const hal::x86::CpuIdent id = hal::x86::identify(hal::x86::native_source());
    if ((id.leaf1_edx & (1u << 4)) == 0u) return;
    const uint32_t target_ticks = static_cast<uint32_t>(ref_freq_hz() / 100u); // ~10 ms
    const uint64_t t0 = g_clock_hw.reference();
    const uint64_t c0 = g_clock_hw.cycles();
    uint64_t t1 = t0;
    while (t1 - t0 < target_ticks) t1 = g_clock_hw.reference();
    const uint64_t c1 = g_clock_hw.cycles();
    const uint64_t dt = t1 - t0;
    const uint64_t dc = c1 - c0;
    if (dt == 0u || dc == 0u || dc > 0xFFFFFFFFULL) return;
    uint32_t shift = 32u;
    while (shift > 0u && (dt >> (63u - shift)) != 0u) --shift;
    uint64_t q = (dt << shift) / dc;
    while (q >= (1ULL << 32) && shift > 0u) { q >>= 1; --shift; }
    while (q != 0ULL && q < (1ULL << 31) && shift < 63u) { q <<= 1; ++shift; }
    if (q == 0ULL || q >= (1ULL << 32)) return;
    g_vdso_boot_mult = static_cast<uint32_t>(q);
    g_vdso_boot_shift = shift;
    vdso_publish_clock(g_vdso_boot_mult, g_vdso_boot_shift, c1, t1);
}

void clock_rescale(uint32_t new_mhz, uint32_t nominal_mhz) {
    if (g_vdso_boot_mult == 0u || g_cpu.count() != 1u) return;
    if (new_mhz == 0u || nominal_mhz == 0u) {
        vdso_publish_clock(0u, 0u, 0u, 0u);
        return;
    }
    uint64_t q = (static_cast<uint64_t>(g_vdso_boot_mult) * nominal_mhz) / new_mhz;
    uint32_t shift = g_vdso_boot_shift;
    while (q >= (1ULL << 32) && shift > 0u) { q >>= 1; --shift; }
    while (q != 0ULL && q < (1ULL << 31) && shift < 63u) { q <<= 1; ++shift; }
    if (q == 0ULL || q >= (1ULL << 32)) {
        vdso_publish_clock(0u, 0u, 0u, 0u);
        return;
    }
    uint32_t eflags = 0;
    asm volatile("pushfl; popl %0; cli" : "=r"(eflags) :: "memory");
    const uint64_t ticks = g_clock_hw.reference();
    const uint64_t cycles = g_clock_hw.cycles();
    vdso_publish_clock(static_cast<uint32_t>(q), shift, cycles, ticks);
    asm volatile("pushl %0; popfl" :: "r"(eflags) : "memory", "cc");
}

void init_hpet() {
    if (g_acpi.hpet_base >= 0xFEC00000ULL && g_acpi.hpet_base <= 0xFEFFF000ULL) {
        (void)hal::hpet_init(g_acpi.hpet_base, g_hpet);
    }
}

void init_pm_timer() {
    if (!g_hpet.active && g_acpi.pm_tmr_port != 0u) {
        (void)hal::pm_timer_init(g_acpi.pm_tmr_port, g_acpi.pm_tmr_32bit, g_pm_timer);
    }
}

// Channel 0 keeps counting down after its interrupt, so this also covers the time until the interrupt is handled.
void pit_update() {
    if (!g_pit_armed) return;
    outb(kPitCmd, pit_channel(0) | kPitLatch);
    const uint8_t lo = inb(kPitCh0);
    const uint16_t count = static_cast<uint16_t>(lo | (inb(kPitCh0) << 8));
    g_pit_ticks += static_cast<uint16_t>(g_pit_last - count);
    g_pit_last = count;
}

uint64_t timer_now() {
    if (ref_active()) return g_clock.now();
    if (current_cpu_id() == 0) pit_update();
    return g_pit_ticks;
}

void timer_set_next(uint64_t deadline_ticks) {
    const uint64_t now = timer_now();
    if (g_lapic_timer.active() && (g_hpet.active || current_cpu_id() != 0)) {
        g_lapic_timer.set(deadline_ticks > now ? deadline_ticks - now : 1ULL);
        return;
    }
    uint32_t pit_delta = 1u;
    if (g_hpet.active) {
        const uint64_t delta = (deadline_ticks > now) ? (deadline_ticks - now) : 1ULL;
        pit_delta = hal::hpet_delta_to_pit(delta, g_hpet);
    } else if (g_pm_timer.active) {
        const uint64_t delta = (deadline_ticks > now) ? (deadline_ticks - now) : 1ULL;
        pit_delta = hal::pm_timer_delta_to_pit(delta);
    } else {
        uint64_t delta = (deadline_ticks > g_pit_ticks) ? (deadline_ticks - g_pit_ticks) : 1ULL;
        if (delta > 65535ULL) delta = 65535ULL;
        pit_delta = static_cast<uint32_t>(delta);
    }
    g_pit_last = static_cast<uint16_t>(pit_delta);
    g_pit_armed = true;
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

uint64_t rtc_read_epoch() {
    return hal::x86::cmos_rtc_read_epoch(inb, outb);
}

void register_callbacks(const hal::KernelCallbacks* callbacks) {
    g_callbacks = callbacks;
    g_aspaces.init(callbacks, phys_ptr, 0);
}

bool translate_user_page(hal::VirtAddr va, bool write, hal::PhysAddr* out_pa) {
    const hal::AspaceId loaded = this_cpu().loaded_aspace;
    const AspaceRec* r = g_aspaces.get(loaded);
    if (!r || !r->pd) return false;
    if (va < kUserVirtBase || va >= kUserVirtBase + kUserVirtSize) return false;
    const uint32_t pde = r->pd[va >> 22];
    if ((pde & ((1u << 0) | (1u << 2))) != ((1u << 0) | (1u << 2))) return false;
    const auto* pt = reinterpret_cast<const uint32_t*>(phys_ptr(pde & ~0xFFFu));
    const uint32_t pte = pt[(va >> 12) & 0x3FFu];
    if ((pte & ((1u << 0) | (1u << 2))) != ((1u << 0) | (1u << 2))) return false;
    if ((pte & ((1u << 4) | (1u << 3))) != 0) return false; // Reject PCD/PWT (device MMIO) pages
    if (write && (pte & (1u << 1)) == 0) return false;
    const hal::PhysAddr page_pa = pte & ~0xFFFu;
    if (page_pa >= kPhysMapSize) return false;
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

struct TrapFrame {
    uint32_t gs, fs, es, ds;
    uint32_t edi, esi, ebp, esp_dummy, ebx, edx, ecx, eax;
    uint32_t vector, error_code;
    uint32_t eip, cs, eflags, user_esp, user_ss;
};

static_assert(sizeof(TrapFrame) == 76, "TrapFrame size must match hal_resume_user_frame_asm");
static_assert(sizeof(TrapFrame) <= sizeof(hal::TaskContext), "TaskContext too small");

// Saved user registers in report order for kernel fault logs.
constexpr uint32_t kFlagTf = 1u << 8;

constexpr hal::RegDesc kCtxRegs[] = {
    {"eip", static_cast<uint16_t>(__builtin_offsetof(TrapFrame, eip)), 4, hal::RegRole::kPc},
    {"esp", static_cast<uint16_t>(__builtin_offsetof(TrapFrame, user_esp)), 4, hal::RegRole::kSp},
    {"ebp", static_cast<uint16_t>(__builtin_offsetof(TrapFrame, ebp)), 4, hal::RegRole::kFp},
    {"eax", static_cast<uint16_t>(__builtin_offsetof(TrapFrame, eax)), 4, hal::RegRole::kGp},
    {"ebx", static_cast<uint16_t>(__builtin_offsetof(TrapFrame, ebx)), 4, hal::RegRole::kGp},
    {"ecx", static_cast<uint16_t>(__builtin_offsetof(TrapFrame, ecx)), 4, hal::RegRole::kGp},
    {"edx", static_cast<uint16_t>(__builtin_offsetof(TrapFrame, edx)), 4, hal::RegRole::kGp},
    {"esi", static_cast<uint16_t>(__builtin_offsetof(TrapFrame, esi)), 4, hal::RegRole::kGp},
    {"edi", static_cast<uint16_t>(__builtin_offsetof(TrapFrame, edi)), 4, hal::RegRole::kGp},
    {"eflags", static_cast<uint16_t>(__builtin_offsetof(TrapFrame, eflags)), 4, hal::RegRole::kStatus, 0xCD5},
    {"err", static_cast<uint16_t>(__builtin_offsetof(TrapFrame, error_code)), 4, hal::RegRole::kStatus, 0},
};
bool ctx_reg(const hal::TaskContext* ctx, uint32_t idx, hal::CtxReg& out) {
    return hal::ctx_reg_from_table(kCtxRegs, sizeof(kCtxRegs) / sizeof(kCtxRegs[0]), ctx, idx, out);
}
bool ctx_set_reg(hal::TaskContext* ctx, uint32_t idx, hal::Word value) {
    return hal::ctx_set_reg_from_table(kCtxRegs, sizeof(kCtxRegs) / sizeof(kCtxRegs[0]), ctx, idx, value);
}

void ctx_set_step(hal::TaskContext* ctx, bool on) {
    auto* f = reinterpret_cast<TrapFrame*>(ctx);
    f->eflags = on ? f->eflags | kFlagTf : f->eflags & ~kFlagTf;
    ctx->step = on;
}

void task_init_context(hal::TaskContext* ctx, hal::VirtAddr entry, hal::VirtAddr user_sp, hal::Word arg0) {
    auto* f = reinterpret_cast<TrapFrame*>(ctx->storage);
    auto* bytes = reinterpret_cast<uint8_t*>(f);
    for (size_t i = 0; i < sizeof(TrapFrame); ++i) bytes[i] = 0;
    ctx->fpu_valid = 0;
    ctx->tls = 0;
    uint32_t stack_frame[2] = {0, static_cast<uint32_t>(arg0)};
    const uint32_t sp = static_cast<uint32_t>(user_sp) - sizeof(stack_frame);
    copy_to_user(sp, stack_frame, sizeof(stack_frame));

    f->gs = 0x23; f->fs = 0x23; f->es = 0x23; f->ds = 0x23;
    f->eip = static_cast<uint32_t>(entry);
    f->cs = 0x1B;
    f->eflags = 0x00000202;
    f->user_esp = sp;
    f->user_ss = 0x23;
}

hal::Word ctx_get_retval(const hal::TaskContext* ctx) {
    return reinterpret_cast<const TrapFrame*>(ctx)->eax;
}

void ctx_set_retval(hal::TaskContext* ctx, hal::Word value) {
    reinterpret_cast<TrapFrame*>(ctx)->eax = value;
}

void task_grant_io(hal::TaskContext* /*ctx*/) {
    // H7: keep IOPL=0 (no cli/sti or PCI 0xCF8/0xCF9); grant device ports via TSS I/O bitmap.
    Cpu& me = this_cpu();
    const hal::AspaceId as = me.aspace;
    if (AspaceRec* r = g_aspaces.get(as)) {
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
    asm volatile("lock; addl $0, (%%esp)" ::: "memory", "cc");
}

void fpu_save(uint8_t* area) {
    if (g_xsave_mask) {
        if (g_has_xsaveopt) {
            asm volatile("xsaveopt %0" : "=m"(*area) : "a"(static_cast<uint32_t>(g_xsave_mask)), "d"(static_cast<uint32_t>(g_xsave_mask >> 32)) : "memory");
        } else {
            asm volatile("xsave %0" : "=m"(*area) : "a"(static_cast<uint32_t>(g_xsave_mask)), "d"(static_cast<uint32_t>(g_xsave_mask >> 32)) : "memory");
        }
    } else if (g_has_fxsr) {
        asm volatile("fxsave %0" : "=m"(*area) :: "memory");
    } else {
        asm volatile("fnsave %0; frstor %0" : "=m"(*area) :: "memory");
    }
}

// Without an area: the initial state
void fpu_restore(const uint8_t* area) {
    const uint8_t* src = area ? area : g_zero_fpu;
    if (g_xsave_mask) {
        asm volatile("xrstor %0" : : "m"(*src), "a"(static_cast<uint32_t>(g_xsave_mask)), "d"(static_cast<uint32_t>(g_xsave_mask >> 32)) : "memory");
    } else if (g_has_fxsr) {
        asm volatile("fxrstor %0" : : "m"(*src) : "memory");
    } else if (area) {
        asm volatile("frstor %0" : : "m"(*area) : "memory");
    } else {
        asm volatile("fninit" ::: "memory");
    }
}

inline void cr0_set_ts(bool on) {
    if (on) {
        uint32_t c;
        asm volatile("mov %%cr0, %0; or $8, %0; mov %0, %%cr0" : "=&r"(c) :: "memory");
    } else {
        asm volatile("clts" ::: "memory");
    }
}

void (*g_vm86_fpu_flush)(Cpu& me, bool restore_host) = nullptr;

void ctx_store(hal::TaskContext* ctx) {
    Cpu& me = this_cpu();
    if (!ctx || me.ctx != ctx) return;
    if (me.fpu_vm && g_vm86_fpu_flush) {
        // Host ctx->fpu was already saved when me.fpu_vm took hardware FPU ownership (CR0.TS stayed 1 in ring 3).
        g_vm86_fpu_flush(me, false);
        return;
    }
    if (g_xsave_mask && !ctx->fpu_valid) {
        for (size_t i = 512; i < 576; ++i) ctx->fpu[i] = 0;
    }
    fpu_save(ctx->fpu);
    ctx->fpu_valid = 1;
}

void ctx_load(const hal::TaskContext* ctx) {
    Cpu& me = this_cpu();
    if (!ctx || me.ctx != ctx) return;
    if (me.fpu_vm && g_vm86_fpu_flush) g_vm86_fpu_flush(me, false);
    fpu_restore(ctx->fpu_valid ? ctx->fpu : nullptr);
    // %gs is loaded with the frame
    set_gdt_entry(me.gdt[kGdtTls], static_cast<uint32_t>(ctx->tls), 0xFFFFF, 0xF2, 0xCF);
}

void ctx_set_tls(hal::TaskContext* ctx, hal::Word tls) {
    ctx_store(ctx);
    ctx->tls = tls;
    reinterpret_cast<TrapFrame*>(ctx->storage)->gs = tls ? kGdtTls * 8u + 3u : 0x23u;
    ctx_load(ctx);
}

hal::Word ctx_get_tls(const hal::TaskContext* ctx) { return ctx->tls; }

void task_set_current(hal::TaskContext* ctx, hal::AspaceId aspace) {
    Cpu& me = this_cpu();
    if (!g_zero_fpu_ready && g_has_fxsr) {
        g_zero_fpu_ready = true;
        asm volatile("fninit; fxsave %0" : "=m"(g_zero_fpu) :: "memory");
        for (size_t i = 160; i < 288; ++i) g_zero_fpu[i] = 0; // zero XMM0..7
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
    me.task = reinterpret_cast<TrapFrame*>(ctx->storage);
    me.aspace = aspace;
    aspace_switch(aspace);
    io_mode_for(me, aspace);
}

[[noreturn]] void task_run_current() {
    Cpu& me = this_cpu();
    aspace_switch(me.aspace);
    hal_resume_user_frame_asm(me.task, me.tss.cpu.esp0);
}

extern "C" [[noreturn]] void hal_secondary_main(void (*entry)(hal::CpuId), Cpu* cpu);

uint32_t g_unreachable_cpus = 0; // APIC ids that need x2APIC on a machine without it

// CPUs a machine without MADT reports through CPUID.
uint32_t cpuid_logical_cpus() {
    if (hal::x86::cpuid_native(nullptr, 0, 0).a < 1u) return 1u;
    const hal::x86::CpuidRegs r = hal::x86::cpuid_native(nullptr, 1, 0);
    const uint32_t logical = (r.b >> 16) & 0xFFu;
    return (r.d & (1u << 28)) != 0 && logical >= 2 ? logical : 1u;
}

// Numbers the CPUs, the boot CPU first, and allocates their records. The MADT must still be mapped.
void init_cpu_records() {
    const uint32_t boot_id = g_lapic.id();
    g_cpu[0].hw_id = boot_id;
    const bool madt = g_acpi.cpu_count > 0 && g_acpi.madt;
    const uint32_t cap = madt ? g_acpi.cpu_count + 1u : cpuid_logical_cpus();
    if (cap <= 1u) return;
    auto* ids = static_cast<uint32_t*>(g_mem.alloc(cap * sizeof(uint32_t), kPhysMapSize));
    if (!ids) return;
    uint32_t n = 0;
    if (madt) {
        n = hal::acpi_list_cpus(g_acpi, boot_id, g_lapic.x2apic() ? 0xFFFFFFFEu : hal::x86::Lapic::kMaxXapicId,
                                ids, g_unreachable_cpus);
    } else {
        ids[n++] = boot_id;
        for (uint32_t id = 0; id < cap && n < cap; ++id) {
            if (id != boot_id) ids[n++] = id;
        }
    }
    (void)g_cpu.grow(n, g_mem, kPhysMapSize,
                     [&](uint32_t c, Cpu& rec) { init_cpu_record(rec, c, ids[c]); });
}

void init_ioapic() {
    if (g_ioapic_base == 0 || !g_lapic.active()) return;
    const uint8_t pic1 = inb(kPic1Data), pic2 = inb(kPic2Data);
    outb(kPic1Data, 0xFF);
    outb(kPic2Data, 0xFF);
    // Only the registers in the page of the APICs are mapped.
    if (g_ioapic.init(g_acpi, g_cpu[0].hw_id, g_cpu[0].msi,
                      [](uint32_t pa) { return reinterpret_cast<volatile uint32_t*>(pa >= 0xFEC00000u && pa <= 0xFEFFF000u ? pa : 0u); },
                      [](size_t bytes) { return g_mem.alloc(bytes, kPhysMapSize); })) return;
    outb(kPic1Data, pic1);
    outb(kPic2Data, pic2);
}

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

bool mmio_pde(size_t i) { return i < 1024 && (g_mmio_pdes[i >> 5] >> (i & 31u) & 1u); }

uint32_t* mmio_pte(uintptr_t va) {
    return mmio_pde(va >> 22) ? reinterpret_cast<uint32_t*>(phys_ptr(g_kern_pd[va >> 22] & ~0xFFFu)) + (va >> 12 & 1023u) : nullptr;
}

// A free kernel PDE, next to the mapping PDEs where there is one, in the kernel's directory and every copy of it
bool mmio_grow() {
    if (!g_callbacks || !g_callbacks->alloc_pt_page) return false;
    size_t pick = 0;
    for (size_t i = 1023; i >= 768; --i) {
        if (g_kern_pd[i]) continue;
        if (mmio_pde(i - 1) || mmio_pde(i + 1)) {
            pick = i;
            break;
        }
        if (!pick) pick = i;
    }
    if (!pick) return false;
    const hal::PhysAddr pt = g_callbacks->alloc_pt_page();
    if (!pt || !phys_ptr(pt) || pt >= 0x100000000ULL) {
        if (pt && g_callbacks->free_pt_page) g_callbacks->free_pt_page(pt);
        return false;
    }
    __builtin_memset(reinterpret_cast<void*>(phys_ptr(pt)), 0, 4096);
    const uint32_t pde = static_cast<uint32_t>(pt) | 0x3u; // P | RW
    spin_lock(g_kpd_lock);
    g_kern_pd[pick] = pde;
    g_aspaces.for_each([&](hal::AspaceId, AspaceRec& r) { if (r.pd) r.pd[pick] = pde; });
    vm86_set_kernel_pde(pick, pde);
    g_mmio_pdes[pick >> 5] |= 1u << (pick & 31u);
    spin_unlock(g_kpd_lock);
    return true;
}

// First fit over the PTEs of the mapping PDEs, 0 is free; uncached, not global, so a CR3 load drops them. Not from
// interrupt context, like unmap_mmio.
void* map_mmio(hal::PhysAddr pa, size_t len) {
    const hal::PhysAddr first = pa & ~hal::PhysAddr{0xFFFu};
    const size_t pages = static_cast<size_t>((pa + len - first + 0xFFFu) >> 12);
    if (!len || pa + len > 0x100000000ULL || pages > (1024u - 768u) * 1024u) return nullptr;
    spin_lock(g_mmio_lock);
    uintptr_t at = 0;
    for (;;) {
        size_t run = 0;
        for (size_t d = 768; d < 1024 && run < pages; ++d) {
            if (!mmio_pde(d)) {
                run = 0;
                continue;
            }
            const auto* pt = reinterpret_cast<const uint32_t*>(phys_ptr(g_kern_pd[d] & ~0xFFFu));
            for (size_t k = 0; k < 1024 && run < pages; ++k) {
                run = pt[k] ? 0 : run + 1;
                if (run == 1) at = d << 22 | k << 12;
            }
        }
        if (run == pages || !mmio_grow()) {
            if (run != pages) at = 0;
            break;
        }
    }
    for (size_t i = 0; at && i < pages; ++i) *mmio_pte(at + i * 4096u) = static_cast<uint32_t>(first + i * 4096u) | 0x1Bu; // P | RW | PWT | PCD
    spin_unlock(g_mmio_lock);
    return at ? reinterpret_cast<void*>(at + static_cast<uintptr_t>(pa - first)) : nullptr;
}

void unmap_mmio(void* p, size_t len) {
    const uintptr_t va = reinterpret_cast<uintptr_t>(p) & ~uintptr_t{0xFFFu};
    const size_t pages = ((reinterpret_cast<uintptr_t>(p) & 0xFFFu) + len + 0xFFFu) >> 12;
    if (!len || !mmio_pte(va)) return;
    spin_lock(g_mmio_lock);
    for (size_t i = 0; i < pages; ++i) {
        if (uint32_t* e = mmio_pte(va + i * 4096u)) *e = 0x2u; // held until every CPU dropped it
        asm volatile("invlpg (%0)" : : "r"(va + i * 4096u) : "memory");
    }
    spin_unlock(g_mmio_lock);
    if (g_callbacks && g_callbacks->tlb_shootdown_all) g_callbacks->tlb_shootdown_all();
    spin_lock(g_mmio_lock);
    for (size_t i = 0; i < pages; ++i)
        if (uint32_t* e = mmio_pte(va + i * 4096u)) *e = 0;
    spin_unlock(g_mmio_lock);
}

void tlb_flush_cpu() {
    uint32_t cr3 = 0;
    asm volatile("mov %%cr3, %0\n\tmov %0, %%cr3" : "+r"(cr3) : : "memory");
}

bool msi_alloc(hal::CpuId cpu, hal::MsiRoute* out) {
    return g_lapic.active() && g_cpu.has(cpu) && g_cpu[cpu].msi.alloc(cpu, g_cpu[cpu].hw_id, out);
}

void msi_free(hal::IrqId irq) { g_cpu[(irq - hal::x86::g_msi_first_irq) / hal::x86::kMsiPerCpu].msi.release(irq); }

const char* cpu_start(hal::CpuId cpu, void (*entry)(hal::CpuId)) {
    if (!g_lapic.active()) return "no local APIC";
    if (cpu == 0 || !g_cpu.has(cpu)) return "unknown CPU";
    Cpu& c = g_cpu[cpu];
    const size_t tlen = static_cast<size_t>(hal_ap_trampoline_end - hal_ap_trampoline_start);
    fast_copy(reinterpret_cast<void*>(phys_ptr(0x8000u)), hal_ap_trampoline_start, tlen);
    *reinterpret_cast<volatile uint32_t*>(phys_ptr(0x8F00u)) = virt_to_phys(&g_kern_pd[0]);
    *reinterpret_cast<volatile uint32_t*>(phys_ptr(0x8F04u)) = g_bsp_cr4_bits;
    *reinterpret_cast<volatile uint32_t*>(phys_ptr(0x8F08u)) = c.tss.cpu.esp0;
    *reinterpret_cast<volatile uint32_t*>(phys_ptr(0x8F0Cu)) = reinterpret_cast<uint32_t>(&hal_secondary_main);
    *reinterpret_cast<volatile uint32_t*>(phys_ptr(0x8F10u)) = reinterpret_cast<uint32_t>(entry);
    *reinterpret_cast<volatile uint32_t*>(phys_ptr(0x8F14u)) = reinterpret_cast<uint32_t>(&c);
    auto* taken = reinterpret_cast<volatile uint32_t*>(phys_ptr(0x8F18u)); // set by the trampoline after its last mailbox read
    *taken = 0;
    // Temporarily identity-map [0..4 MiB) so the AP trampoline stays mapped across CR0.PG=1.
    g_kern_pd[0] = kAcpiWindowPde;
    asm volatile("mov %%cr3, %%eax\n mov %%eax, %%cr3" : : : "eax", "memory");
    g_clock.expect_cpu();

    init_secondary_cpus();
    for (uint32_t attempt = 0; attempt < 2; ++attempt) {
        g_lapic.startup(c.hw_id, 0x08);
        hal::x86::Stopwatch watch(g_hpet);
        while (watch.us() < (attempt ? 1000000u : 1000u)) {
            if (__atomic_load_n(taken, __ATOMIC_ACQUIRE) != 0) {
                g_kern_pd[0] = 0;
                asm volatile("mov %%cr3, %%eax\n mov %%eax, %%cr3" : : : "eax", "memory");
                return g_clock.compare(true), nullptr;
            }
            asm volatile("pause");
        }
    }
    g_kern_pd[0] = 0;
    asm volatile("mov %%cr3, %%eax\n mov %%eax, %%cr3" : : : "eax", "memory");
    // Back to wait-for-SIPI, so a late start cannot read the next CPU's mailbox.
    g_lapic.init_assert(c.hw_id);
    g_lapic.init_deassert(c.hw_id);
    return "no answer to the startup IPI";
}

void ipi_send(hal::CpuId cpu) {
    if (g_cpu.has(cpu)) g_lapic.ipi(g_cpu[cpu].hw_id, 0xF0);
}

bool g_rdmsr_fixup_ok = false;

void boot_report(void (*put)(const char* s, size_t len)) {
    hal::Report r{put};
    if (g_lapic.active()) {
        r.s(g_acpi.madt ? "[acpi] madt cpus=" : "[hal] cpuid cpus=").u(g_cpu.count()).s(" lapic=").x(g_lapic_base).s(" ioapic=").x(g_ioapic_base).s(" ioapics=").u(g_ioapic.count()).s(" lines=").u(g_ioapic.lines());
        r.s(g_lapic.x2apic() ? " x2apic=on\n" : " x2apic=off\n");
    }
    if (g_mem_beyond_window != 0) {
        const auto src = hal::x86::native_source();
        const auto id = hal::x86::identify(src);
        const bool lm = id.max_ext >= 0x80000001u && (src.cpuid(src.ctx, 0x80000001u, 0).d & (1u << 29));
        r.s("[hal] RAM beyond the direct map, unused MiB: ").u(static_cast<uint32_t>(g_mem_beyond_window >> 20))
            .s(lm ? " (long mode available)\n" : " (no long mode)\n");
    }
    r.s("[hal] timer=").s(g_lapic_timer.active() ? "lapic hz=" : "pit hz=").u(g_lapic_timer.active() ? g_lapic_timer.hz() : kPitBaseHz).s("\n");
    if (g_pm_timer.active) {
        r.s("[hal] pmtimer=").x(g_pm_timer.port).s(g_pm_timer.is_32bit ? " 32bit\n" : " 24bit\n");
    }
    if (g_mtrr.kind != hal::x86::MtrrKind::kNone) {
        r.s("[hal] mtrr=").s(g_mtrr.kind_name()).s(" slots=").u(g_mtrr.count).s(g_mtrr.wc_supported ? " wc=1\n" : " wc=0\n");
    }
    r.s("[hal] syscall=").s(g_fast_syscall == FastSyscall::kSysenter ? "sysenter"
                           : g_fast_syscall == FastSyscall::kAmdSyscall ? "syscall" : "int80").s(" vdso=0xff000000\n");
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

hal::x86::IdleStates g_idle;
hal::x86::IdleStates::Use idle_use() {
    using Use = hal::x86::IdleStates::Use;
    return hal::cmdline_has(g_cmdline, "nomwait") ? Use::kNoMwait : hal::cmdline_has(g_cmdline, "mwait") ? Use::kForceMwait : Use::kAuto;
}
bool idle_state(uint32_t idx, hal::IdleState* out) { return g_idle.get(idx, out); }
void idle_enter(uint32_t idx, const volatile uint32_t* wake) { g_idle.enter(idx, wake); }
bool idle_state_add(const hal::IdleStateSpec& spec) { return g_idle.add_firmware(spec); }

void leave_vmx_this_cpu() {
    Cpu& me = this_cpu();
    if (!me.vmx_active) return;
    if (me.loaded_vmcs_pa != 0) {
        (void)hal::x86::IntelVmx::vmclear(me.loaded_vmcs_pa);
        me.loaded_vmcs_pa = 0;
    }
    hal::x86::IntelVmx::leave_cpu();
    me.vmx_active = false;
}

[[noreturn]] void shutdown() {
    asm volatile("cli");
    leave_vmx_this_cpu();
    crumbs_clear();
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
    halt();
}

[[noreturn]] void reboot() {
    asm volatile("cli");
    leave_vmx_this_cpu();
    crumbs_clear();
    if (g_acpi.reset_supported && g_acpi.reset_addr != 0) {
        if (g_acpi.reset_space == 1u && g_acpi.reset_addr < 0x10000ULL) {
            outb(static_cast<uint16_t>(g_acpi.reset_addr), g_acpi.reset_value);
        } else if (g_acpi.reset_space == 0u && g_acpi.reset_addr < 0x10000000ULL) {
            *reinterpret_cast<volatile uint8_t*>(static_cast<uintptr_t>(g_acpi.reset_addr)) = g_acpi.reset_value;
        }
    }
    outb(0xCF9, 0x02);
    outb(0xCF9, 0x06);
    for (int i = 0; i < 10000; ++i) {
        if ((inb(kPs2Stat) & kPs2StatInFull) == 0u) break;
    }
    outb(kPs2Cmd, kPs2CmdReset);
    struct { uint16_t lim; uint32_t base; } __attribute__((packed)) null_idtr{0, 0};
    asm volatile("lidt %0; int3" : : "m"(null_idtr));
    halt();
}

inline void outl(uint16_t port, uint32_t value) {
    asm volatile("outl %0, %1" : : "a"(value), "Nd"(port));
}

inline uint32_t inl(uint16_t port) {
    uint32_t value = 0;
    asm volatile("inl %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

// ECAM is reached through a 4 MiB PSE window (PDE 1018) of the live page directory, re-pointed per access.
uint32_t g_ecam_lock = 0;

volatile uint32_t* ecam_map(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset) {
    const uint64_t base = g_acpi.ecam_base;
    if (base == 0 || bus < g_acpi.ecam_start_bus || bus > g_acpi.ecam_end_bus) return nullptr;
    const uint64_t pa = base + ((static_cast<uint64_t>(bus) << 20) | (static_cast<uint64_t>(slot & 0x1Fu) << 15) |
                                (static_cast<uint64_t>(func & 0x7u) << 12) | (offset & 0xFFCu));
    if (pa >= 0x100000000ULL) return nullptr;
    while (__atomic_exchange_n(&g_ecam_lock, 1u, __ATOMIC_ACQUIRE)) asm volatile("pause");
    uint32_t cr3 = 0;
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    // CR3 contains a physical address; the active directory is accessible through the direct map.
    auto* pd = reinterpret_cast<volatile uint32_t*>(phys_ptr(cr3 & ~0xFFFu));
    pd[kEcamPdeIdx] = (static_cast<uint32_t>(pa) & ~0x3FFFFFu) | (1u << 0) | (1u << 1) | (1u << 4) | (1u << 7);
    const uintptr_t va = kEcamWinVa + (static_cast<uint32_t>(pa) & 0x3FFFFFu);
    asm volatile("invlpg (%0)" : : "r"(va) : "memory");
    return reinterpret_cast<volatile uint32_t*>(va);
}

void ecam_unmap() { __atomic_store_n(&g_ecam_lock, 0u, __ATOMIC_RELEASE); }

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset) {
    if (offset >= 0x1000u) return 0xFFFFFFFFu;
    if (offset >= 0x100u) {
        volatile uint32_t* r = ecam_map(bus, slot, func, offset);
        if (!r) return 0xFFFFFFFFu;
        const uint32_t v = *r;
        ecam_unmap();
        return v;
    }
    outl(kPciConfigAddr, pci_config_addr(bus, slot, func, offset));
    return inl(kPciConfigData);
}

void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, uint32_t val) {
    if (offset >= 0x1000u) return;
    if (offset >= 0x100u) {
        if (volatile uint32_t* r = ecam_map(bus, slot, func, offset)) {
            *r = val;
            ecam_unmap();
        }
        return;
    }
    outl(kPciConfigAddr, pci_config_addr(bus, slot, func, offset));
    outl(kPciConfigData, val);
}

// Byte lanes of the data port, or of the ECAM dword
template <class T> void pci_write_narrow(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, T val) {
    if (offset >= 0x1000u || (offset & (sizeof(T) - 1u))) return;
    if (offset >= 0x100u) {
        if (volatile uint32_t* r = ecam_map(bus, slot, func, offset)) {
            *reinterpret_cast<volatile T*>(reinterpret_cast<volatile uint8_t*>(r) + (offset & 3u)) = val;
            ecam_unmap();
        }
        return;
    }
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

} // namespace

void apply_fast_syscall_cpu(const Cpu& cpu) {
    if (g_fast_syscall == FastSyscall::kSysenter) {
        const uint32_t esp0 = cpu.tss.cpu.esp0;
        const uint32_t eip = reinterpret_cast<uint32_t>(&hal_sysenter_entry);
        asm volatile("wrmsr" : : "c"(hw::kMsrSysenterCs), "a"(0x08u), "d"(0u) : "memory");
        asm volatile("wrmsr" : : "c"(hw::kMsrSysenterEsp), "a"(esp0), "d"(0u) : "memory");
        asm volatile("wrmsr" : : "c"(hw::kMsrSysenterEip), "a"(eip), "d"(0u) : "memory");
    } else if (g_fast_syscall == FastSyscall::kAmdSyscall) {
        uint64_t efer = 0;
        if (hal::x86::native_source().rdmsr(nullptr, hw::kMsrEfer, &efer)) {
            efer |= 1ULL; // EFER.SCE
            asm volatile("wrmsr" : : "c"(hw::kMsrEfer), "a"(static_cast<uint32_t>(efer)), "d"(static_cast<uint32_t>(efer >> 32)) : "memory");
            const uint32_t star_lo = reinterpret_cast<uint32_t>(&hal_amd_syscall_entry);
            const uint32_t star_hi = (0x1Bu << 16) | 0x08u; // user CS=0x1B/SS=0x23, kernel CS=0x08/SS=0x10
            asm volatile("wrmsr" : : "c"(hw::kMsrStar), "a"(star_lo), "d"(star_hi) : "memory");
        }
    }
}

void init_fast_syscall() {
    const hal::x86::CpuidSource src = hal::x86::native_source();
    const hal::x86::CpuIdent id = hal::x86::identify(src);
    const bool no_sep = hal::cmdline_has(g_cmdline, "nosysenter");
    const bool no_sc  = hal::cmdline_has(g_cmdline, "nosyscall");
    // Intel/AMD SYSENTER (skip Pentium II erratum: family 6, model < 3, stepping < 3)
    const bool pii_bug = id.vendor == hal::x86::Vendor::kIntel && id.family == 6u && id.model < 3u && id.stepping < 3u;
    const bool has_sep = !no_sep && !pii_bug && (id.leaf1_edx & (1u << 11)) != 0u;
    // AMD K6-2/K6-III 32-bit SYSCALL (UP only; K7+ has SYSENTER too)
    const bool has_amd_sc = !no_sc && g_cpu.count() <= 1u && id.max_ext >= 0x80000001u &&
                            (src.cpuid(src.ctx, 0x80000001u, 0).d & (1u << 11)) != 0u;
    if (has_sep) {
        g_fast_syscall = FastSyscall::kSysenter;
        // push %ebp; mov %esp, %ebp; mov $0xFF00000A, %edx; sysenter; pop %ebp; ret
        static constexpr uint8_t kCode[12] = {0x55, 0x89, 0xE5, 0xBA, 0x0A, 0x00, 0x00, 0xFF, 0x0F, 0x34, 0x5D, 0xC3};
        for (size_t i = 0; i < sizeof(kCode); ++i) g_vdso_page[i] = kCode[i];
    } else if (has_amd_sc) {
        uint64_t efer = 0;
        if (src.rdmsr(src.ctx, hw::kMsrEfer, &efer)) {
            g_fast_syscall = FastSyscall::kAmdSyscall;
            hal_amd_kstack = g_cpu[0].tss.cpu.esp0;
            // mov %ecx, %edx; syscall; ret
            static constexpr uint8_t kCode[5] = {0x89, 0xCA, 0x0F, 0x05, 0xC3};
            for (size_t i = 0; i < sizeof(kCode); ++i) g_vdso_page[i] = kCode[i];
        }
    }
    apply_fast_syscall_cpu(g_cpu[0]);
}

extern "C" [[noreturn]] void hal_secondary_main(void (*entry)(hal::CpuId), Cpu* cpu) {
    load_gdt_and_tss(*cpu);
    asm volatile("lidt %0" : : "m"(g_idt_ptr));
    if (g_xsave_mask) write_xcr0(g_xsave_mask);
    asm volatile("fninit" ::: "memory");
    g_lapic.init_cpu();
    cpu->loaded_aspace = 0;
    init_pat();
    g_mtrr.apply_cpu();
    apply_fast_syscall_cpu(*cpu);
    init_machine_check(cpu->id);
    g_clock.compare(false);
    entry(cpu->id);
    cpu_idle();
}

void report_kernel_fault(const TrapFrame& f, uint32_t cpu) {
    uint32_t cr2 = 0, cr3 = 0;
    asm volatile("mov %%cr2, %0\n mov %%cr3, %1" : "=r"(cr2), "=r"(cr3));
    const bool user = (f.cs & 3u) == 3u;
    const uint32_t esp = user ? f.user_esp : reinterpret_cast<uint32_t>(&f.user_esp); // not pushed without a stack switch
    const hal::x86::FaultReg regs[] = {
        {"eip", f.eip}, {"error", f.error_code}, {"cr2", cr2}, {"cr3", cr3},
        {"cs", f.cs}, {"eflags", f.eflags}, {"esp", esp}, {"ebp", f.ebp},
        {"eax", f.eax}, {"ebx", f.ebx}, {"ecx", f.ecx}, {"edx", f.edx},
        {"esi", f.esi}, {"edi", f.edi},
    };
    hal::x86::fault_report(console_putc, f.vector, cpu, regs, sizeof(regs) / sizeof(regs[0]), esp, user ? 0u : kPhysMapBase + kPhysMapSize);
}

struct Vm86EntryRegs {
    uint32_t eax, ebx, ecx, edx, esi, edi, ebp;
    uint32_t eip, cs, eflags, esp, ss, es, ds, fs, gs;
};

struct Vm86TrapFrame {
    uint32_t gs, fs, es, ds;
    uint32_t edi, esi, ebp, esp_dummy, ebx, edx, ecx, eax;
    uint32_t vector, error_code;
    uint32_t eip, cs, eflags, user_esp, user_ss;
    uint32_t vm86_es, vm86_ds, vm86_fs, vm86_gs;
};

extern "C" Vm86TrapFrame* hal_vm86_enter(const Vm86EntryRegs* regs, uint32_t vm_cr3, uint32_t* host_esp_slot, uint32_t espfix_ss);
extern "C" [[noreturn]] void hal_vm86_return(uint32_t host_esp, Vm86TrapFrame* frame);

constexpr size_t kMaxVm86Vms = 4u;
struct Vm86Vm : hal::Vm, hal::Vcpu { // with one CPU
    bool      used = false, has_vcpu = false;
    uint32_t* pd = nullptr;
    bool      vif = false;
    uint32_t  kept = 0;               // IOPL and NT, which real mode can set without an effect: programs detect a 386 by them
    uint32_t  cr0 = hw::kCr0Et;       // real-mode shadow CR0 (PE=0)
    bool      protected_mode = false; // in ring 3, with addresses as paged below kVmLdt
    uint32_t  descriptors = 0;        // room in the LDT
    volatile int32_t fpu_cpu = -1;    // CPU holding this VM's live FPU state lazily, or -1
    Vm86EntryRegs regs{};
    alignas(64) uint8_t fpu[sizeof(hal::TaskContext::fpu)]{};
};
Vm86Vm g_vm86_vms[kMaxVm86Vms]{};

void vm86_fpu_flush_local(Cpu& me, bool restore_host) {
    Vm86Vm* const vm = me.fpu_vm;
    if (!vm) return;
    cr0_set_ts(false);
    fpu_save(vm->fpu);
    me.fpu_vm = nullptr;
    __atomic_store_n(&vm->fpu_cpu, -1, __ATOMIC_RELEASE);
    if (restore_host && me.ctx) fpu_restore(me.ctx->fpu_valid ? me.ctx->fpu : nullptr);
}

void vm86_fpu_poll(Cpu& me) {
    if (__atomic_load_n(&me.fpu_flush_req, __ATOMIC_ACQUIRE)) {
        vm86_fpu_flush_local(me, true);
        __atomic_store_n(&me.fpu_flush_req, 0u, __ATOMIC_RELEASE);
    }
}

void vm86_fpu_flush_cpu(int32_t target_cpu) {
    if (target_cpu < 0) return;
    Cpu& me = this_cpu();
    if (static_cast<uint32_t>(target_cpu) == me.id) {
        vm86_fpu_flush_local(me, true);
        return;
    }
    if (!g_cpu.has(static_cast<uint32_t>(target_cpu))) return;
    Cpu& dst = g_cpu[static_cast<uint32_t>(target_cpu)];
    uint32_t expected = 0;
    while (!__atomic_compare_exchange_n(&dst.fpu_flush_req, &expected, 1u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        expected = 0;
        vm86_fpu_poll(me);
        asm volatile("pause");
    }
    ipi_send(static_cast<uint32_t>(target_cpu));
    uint32_t spins = 0;
    while (__atomic_load_n(&dst.fpu_flush_req, __ATOMIC_ACQUIRE) != 0) {
        vm86_fpu_poll(me);
        asm volatile("pause");
        if (++spins == 100000u) {
            spins = 0;
            ipi_send(static_cast<uint32_t>(target_cpu));
        }
    }
}

namespace {
void vm86_set_kernel_pde(size_t i, uint32_t pde) {
    for (Vm86Vm& vm : g_vm86_vms)
        if (vm.used && vm.pd) vm.pd[i] = pde;
}
} // namespace

// The VM that this is, or nullptr for one of VT-x
template <class T> Vm86Vm* vm86_of(T& handle) {
    auto* vm = static_cast<Vm86Vm*>(&handle);
    return vm >= g_vm86_vms && vm < g_vm86_vms + kMaxVm86Vms ? vm : nullptr;
}

// The LDT of a VM lies in the last page table of its half, for the kernel only.
constexpr uint32_t kPteP = 1u, kPteW = 2u, kPteU = 4u, kVmLdt = kPhysMapBase - 0x400000u, kDescriptorsPerPage = 4096u / 8u;
constexpr uint32_t kVecSyscall = 0x80u; // set_idt_gate() above
constexpr uint32_t kEflagsRing3 = hal::x86::kVm86Flags; // what a guest may set; IF is on for the host, IOPL 0 traps the rest

uint32_t* vm_pte(const Vm86Vm& vm, uint32_t va, bool create = false) {
    uint32_t& pde = vm.pd[va >> 22];
    if (!(pde & kPteP)) {
        const hal::PhysAddr pa = create ? g_callbacks->alloc_pt_page() : 0;
        if (!pa) return nullptr;
        memset(reinterpret_cast<void*>(phys_ptr(pa)), 0, 4096u);
        pde = static_cast<uint32_t>(pa) | kPteP | kPteW | kPteU;
    }
    return reinterpret_cast<uint32_t*>(phys_ptr(pde & ~0xFFFu)) + (va >> 12 & 1023u);
}

uint64_t* vm_descriptor(const Vm86Vm& vm, uint32_t index) {
    if (index >= vm.descriptors) return nullptr;
    return reinterpret_cast<uint64_t*>(phys_ptr(*vm_pte(vm, kVmLdt + index * 8u) & ~0xFFFu)) + index % kDescriptorsPerPage;
}

bool vm86_set_descriptor_op(Vm86Vm& vm, uint32_t index, uint64_t d) {
    if (index >= 8192u) return false;
    constexpr uint32_t kUserSegment = 0x7000u; // S and DPL 3
    if (!vm.used || (d != 0 && (static_cast<uint32_t>(d >> 32) & kUserSegment) != kUserSegment)) return false;
    while (index >= vm.descriptors) {
        uint32_t* pte = vm_pte(vm, kVmLdt + vm.descriptors * 8u, true);
        const hal::PhysAddr pa = pte ? g_callbacks->alloc_pt_page() : 0;
        if (!pa) return false;
        memset(reinterpret_cast<void*>(phys_ptr(pa)), 0, 4096u);
        *pte = static_cast<uint32_t>(pa) | kPteP | kPteW;
        vm.descriptors += kDescriptorsPerPage;
    }
    *vm_descriptor(vm, index) = d;
    return true;
}

// A selector as the CPU has it loaded; without attributes if it would not load
abi::VmSeg vm_segment(const Vm86Vm& vm, uint32_t selector) {
    if ((selector & 0xFFFCu) == 0x0040u) return {static_cast<uint16_t>(selector), 0x00F3u, 0xFFFFu, 0x400u}; // DPMI BDA 0040h
    abi::VmSeg s{static_cast<uint16_t>(selector), 0, 0, 0};
    const uint64_t* p = (selector & 7u) == 7u ? vm_descriptor(vm, (selector & 0xFFFFu) >> 3) : nullptr;
    if (!p) return s;
    const uint64_t d = *p;
    const uint32_t limit = static_cast<uint32_t>((d & 0xFFFFu) | (d >> 32 & 0xF0000u));
    s.attrib = static_cast<uint16_t>((d >> 40 & 0xFFu) | (d >> 44 & 0xF00u));
    s.limit = d >> 55 & 1u ? limit << 12 | 0xFFFu : limit;
    s.base = (d >> 16 & 0xFFFFFFu) | (d >> 32 & 0xFF000000u);
    return s;
}

// Whether the entry to ring 3 will not fault in the kernel
bool vm_can_enter(const Vm86Vm& vm) {
    constexpr uint16_t kPresent = 0x80, kCode = 8, kReadWrite = 2;
    const abi::VmSeg cs = vm_segment(vm, vm.regs.cs), ss = vm_segment(vm, vm.regs.ss);
    if (!(cs.attrib & kPresent) || !(cs.attrib & kCode) || vm.regs.eip > cs.limit) return false;
    if (!(ss.attrib & kPresent) || (ss.attrib & kCode) || !(ss.attrib & kReadWrite)) return false;
    const uint32_t data[] = {vm.regs.ds, vm.regs.es, vm.regs.fs, vm.regs.gs};
    for (const uint32_t selector : data) {
        const abi::VmSeg s = vm_segment(vm, selector);
        if ((selector & 0xFFFCu) && (!(s.attrib & kPresent) || ((s.attrib & kCode) && !(s.attrib & kReadWrite)))) return false;
    }
    return true;
}

// Without these MSRs SYSENTER and SYSCALL of a guest fault, instead of using the kernel stack of the run.
void vm_fast_syscall(bool on) {
    if (g_fast_syscall == FastSyscall::kSysenter) {
        asm volatile("wrmsr" : : "c"(hw::kMsrSysenterCs), "a"(on ? 0x08u : 0u), "d"(0u) : "memory");
    } else if (g_fast_syscall == FastSyscall::kAmdSyscall) {
        uint32_t lo = 0, hi = 0;
        asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(hw::kMsrEfer));
        asm volatile("wrmsr" : : "c"(hw::kMsrEfer), "a"(on ? lo | 1u : lo & ~1u), "d"(hi) : "memory");
    }
}

struct Vm86Memory { // for Vm86Monitor
    const Vm86Vm& vm;
    uint8_t* at(uint32_t gpa, uint32_t rights) const {
        const uint32_t* pte = gpa < 0x110000u ? vm_pte(vm, gpa) : nullptr;
        const uintptr_t page = pte && (*pte & rights) == rights ? phys_ptr(*pte & ~0xFFFu) : 0u;
        return page ? reinterpret_cast<uint8_t*>(page) + (gpa & 0xFFFu) : nullptr;
    }
    bool read(uint32_t gpa, uint8_t& v) const {
        const uint8_t* p = at(gpa, kPteP);
        if (p) v = *p;
        return p != nullptr;
    }
    bool write(uint32_t gpa, uint8_t v) const {
        uint8_t* p = at(gpa, kPteP | kPteW);
        if (p) *p = v;
        return p != nullptr;
    }
};

// Calls f with the monitor of the guest's real mode and takes over what that has changed.
template <class F> bool vm86_monitor(Vm86Vm& vm, F f) {
    const Vm86Memory memory{vm};
    hal::x86::Vm86Monitor<Vm86Memory> m{memory, vm.regs.eip & 0xFFFFu, vm.regs.cs & 0xFFFFu, vm.regs.ss & 0xFFFFu, vm.regs.esp & 0xFFFFu, vm.regs.eflags & kEflagsRing3, vm.kept, vm.vif, vm.regs.eax, vm.regs.edx};
    const bool ok = f(m);
    vm.regs.eip = m.ip, vm.regs.cs = m.cs, vm.regs.esp = m.sp;
    vm.regs.eflags = m.flags | static_cast<uint32_t>(kEflagsVm | kEflagsIf | kEflagsFixed);
    vm.kept = m.kept, vm.vif = m.vif;
    return ok;
}

Vm86Vm* vm86_create_op() {
    if (!g_callbacks || !g_callbacks->alloc_pt_page || !g_callbacks->free_pt_page) return nullptr;
    for (size_t i = 0; i < kMaxVm86Vms; ++i) {
        if (g_vm86_vms[i].used) continue;
        const hal::PhysAddr pd_pa = g_callbacks->alloc_pt_page();
        if (!pd_pa) return nullptr;
        auto* pd = reinterpret_cast<uint32_t*>(phys_ptr(pd_pa));
        for (size_t j = 0; j < 768; ++j) pd[j] = 0;
        spin_lock(g_kpd_lock);
        for (size_t j = 768; j < 1024; ++j) pd[j] = g_kern_pd[j];
        pd[kVdsoPdeIdx] = 0;

        Vm86Vm& vm = g_vm86_vms[i];
        vm = Vm86Vm{};
        vm.used = true;
        vm.pd = pd;
        spin_unlock(g_kpd_lock);
        vm.vif = false;
        vm.regs.eflags = 0x00020202u; // VM=1, IF=1, IOPL=0, bit1=1
        vm.regs.eip = 0x0000u;
        vm.regs.esp = 0x7000u;
        ctx_store(this_cpu().ctx);
        fpu_restore(nullptr);
        fpu_save(vm.fpu);
        ctx_load(this_cpu().ctx);
        return &vm;
    }
    return nullptr;
}

void vm86_destroy_op(Vm86Vm& vm) {
    const int32_t owner = __atomic_load_n(&vm.fpu_cpu, __ATOMIC_ACQUIRE);
    if (owner >= 0) vm86_fpu_flush_cpu(owner);
    spin_lock(g_kpd_lock);
    vm.used = false;
    spin_unlock(g_kpd_lock);
    if (g_callbacks && g_callbacks->free_pt_page) {
        for (uint32_t i = 0; i < vm.descriptors; i += kDescriptorsPerPage) g_callbacks->free_pt_page(*vm_pte(vm, kVmLdt + i * 8u) & ~0xFFFu);
        for (size_t j = 0; j < 768; ++j)
            if (vm.pd[j] & kPteP) g_callbacks->free_pt_page(vm.pd[j] & ~0xFFFu);
        if (vm.pd)  g_callbacks->free_pt_page(static_cast<hal::PhysAddr>(virt_to_phys(vm.pd)));
    }
    vm = Vm86Vm{};
}

bool vm86_map_page_op(Vm86Vm& vm, uint64_t gpa, hal::PhysAddr hpa, bool writable) {
    if ((gpa & 0xFFFu) != 0 || (hpa & 0xFFFu) != 0 || gpa >= kVmLdt || hpa >= 0x100000000ULL) return false;
    uint32_t* pte = vm_pte(vm, static_cast<uint32_t>(gpa), hpa != 0);
    if (!pte) return hpa == 0;
    *pte = hpa ? static_cast<uint32_t>(hpa) | kPteP | kPteU | (writable ? kPteW : 0u) : 0u;
    return true;
}

bool vm86_get_regs_op(const Vm86Vm& vm, abi::VmRegs* out) {
    *out = abi::VmRegs{};
    out->rax = vm.regs.eax; out->rbx = vm.regs.ebx; out->rcx = vm.regs.ecx; out->rdx = vm.regs.edx;
    out->rsi = vm.regs.esi; out->rdi = vm.regs.edi; out->rbp = vm.regs.ebp; out->rsp = vm.regs.esp;
    out->rip = vm.regs.eip;
    out->rflags = (vm.regs.eflags & ~0x200u) | (vm.vif ? 0x200u : 0u);
    if (!vm.protected_mode) out->rflags |= vm.kept;
    if (vm.protected_mode) {
        out->cr0 = hw::kCr0Pe;
        out->rflags |= hw::kEflagsIopl; // the VM's owner decides about ports and IF
        out->cs = vm_segment(vm, vm.regs.cs), out->ds = vm_segment(vm, vm.regs.ds), out->es = vm_segment(vm, vm.regs.es);
        out->ss = vm_segment(vm, vm.regs.ss), out->fs = vm_segment(vm, vm.regs.fs), out->gs = vm_segment(vm, vm.regs.gs);
        return true;
    }
    out->cs = {static_cast<uint16_t>(vm.regs.cs), 0x009Bu, 0xFFFFu, static_cast<uint64_t>(vm.regs.cs & 0xFFFFu) << 4};
    out->ds = {static_cast<uint16_t>(vm.regs.ds), 0x0093u, 0xFFFFu, static_cast<uint64_t>(vm.regs.ds & 0xFFFFu) << 4};
    out->es = {static_cast<uint16_t>(vm.regs.es), 0x0093u, 0xFFFFu, static_cast<uint64_t>(vm.regs.es & 0xFFFFu) << 4};
    out->ss = {static_cast<uint16_t>(vm.regs.ss), 0x0093u, 0xFFFFu, static_cast<uint64_t>(vm.regs.ss & 0xFFFFu) << 4};
    out->fs = {static_cast<uint16_t>(vm.regs.fs), 0x0093u, 0xFFFFu, static_cast<uint64_t>(vm.regs.fs & 0xFFFFu) << 4};
    out->gs = {static_cast<uint16_t>(vm.regs.gs), 0x0093u, 0xFFFFu, static_cast<uint64_t>(vm.regs.gs & 0xFFFFu) << 4};
    return true;
}

bool vm86_set_regs_op(Vm86Vm& vm, const abi::VmRegs& in) {
    vm.protected_mode = (in.cr0 & hw::kCr0Pe) != 0;
    if (!vm.protected_mode) vm.kept = static_cast<uint32_t>(in.rflags) & hal::x86::kVm86Kept;
    const uint32_t reach = vm.protected_mode ? ~0u : 0xFFFFu;
    vm.regs.eax = static_cast<uint32_t>(in.rax);
    vm.regs.ebx = static_cast<uint32_t>(in.rbx);
    vm.regs.ecx = static_cast<uint32_t>(in.rcx);
    vm.regs.edx = static_cast<uint32_t>(in.rdx);
    vm.regs.esi = static_cast<uint32_t>(in.rsi);
    vm.regs.edi = static_cast<uint32_t>(in.rdi);
    vm.regs.ebp = static_cast<uint32_t>(in.rbp);
    vm.regs.esp = static_cast<uint32_t>(in.rsp) & reach;
    vm.regs.eip = static_cast<uint32_t>(in.rip) & reach;
    vm.regs.cs  = in.cs.selector;
    vm.regs.ds  = in.ds.selector;
    vm.regs.es  = in.es.selector;
    vm.regs.ss  = in.ss.selector;
    vm.regs.fs  = in.fs.selector;
    vm.regs.gs  = in.gs.selector;
    vm.vif = (in.rflags & 0x200ULL) != 0ULL;
    // Hardware VM86 always runs with VM=1, IF=1 (so host IRQs work), IOPL=0 (so I/O & flags trap).
    vm.regs.eflags = (static_cast<uint32_t>(in.rflags) & kEflagsRing3) | kEflagsFixed | kEflagsIf | (vm.protected_mode ? 0u : kEflagsVm);
    return true;
}

// Enters the guest's real-mode handler of a vector.
bool vm86_reflect(Vm86Vm& vm, uint32_t vector, abi::VmExit* out = nullptr) {
    return vm86_monitor(vm, [vector, out](auto& m) {
        if (m.interrupt(vector)) return true;
        if (out) {
            *out = abi::VmExit{};
            out->reason = abi::kVmExitMmio;
            out->mmio_gpa = m.fault_gpa;
            out->io_is_in = m.fault_write ? 0u : 1u;
        }
        return false;
    });
}

// Acknowledges (and masks, if level/ISA) a host IRQ vector immediately upon VM86 exit so EOIs are never dropped.
void ack_host_irq(Cpu& me, uint32_t vector) {
    if (vector == 0xF0u || vector == 0xF1u) {
        g_lapic.eoi();
        return;
    }
    if (vector == 0x20u) {
        if (g_ioapic.active()) g_lapic.eoi();
        else outb(kPic1Cmd, kPicEoi);
        return;
    }
    const bool isa = vector >= hal::x86::kIsaFirstVector && vector < hal::x86::kMsiFirstVector;
    if (const uint32_t irq = isa ? vector - hal::x86::kIsaFirstVector : me.id == 0 ? g_ioapic.irq_at(vector) : 0u) {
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
        return;
    }
    if (hal::x86::is_msi_vector(vector)) {
        g_lapic.eoi();
    }
}

void vmx_poll_cpu();

bool irq_sample_op(hal::Word& pc, hal::Word& aux, uint8_t& mode) {
    const Cpu& me = this_cpu();
    if (!me.irq_mode) return false;
    pc = me.irq_pc;
    mode = me.irq_mode;
    if (mode == 2u) {
        const uintptr_t fp = static_cast<uintptr_t>(me.irq_fp);
        const uintptr_t lo = reinterpret_cast<uintptr_t>(me.stack);
        const uintptr_t hi = lo + sizeof(me.stack);
        aux = ((fp & 3u) == 0 && fp >= lo && fp + 8u <= hi) ? reinterpret_cast<const uint32_t*>(fp)[1] : 0u;
    } else {
        aux = me.irq_fp;
    }
    return true;
}

void dispatch_deferred_irq(Cpu& me, uint32_t vector) {
    if (vector == 0xF0u) {
        vmx_poll_cpu();
        if (g_callbacks && g_callbacks->on_ipi) g_callbacks->on_ipi(me.id);
        return;
    }
    if (vector == 0xF1u) {
        g_clock.check(me.clock_checked);
        me.irq_pc = me.vm86_guest_pc;
        me.irq_fp = me.vm86_guest_cs;
        me.irq_mode = 3u;
        if (g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        me.irq_mode = 0u;
        return;
    }
    if (vector == 0x20u) {
        if (ref_active()) g_clock.check(me.clock_checked);
        me.irq_pc = me.vm86_guest_pc;
        me.irq_fp = me.vm86_guest_cs;
        me.irq_mode = 3u;
        if (!(g_hpet.active && g_lapic_timer.active()) && g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        me.irq_mode = 0u;
        return;
    }
    const bool isa = vector >= hal::x86::kIsaFirstVector && vector < hal::x86::kMsiFirstVector;
    if (const uint32_t irq = isa ? vector - hal::x86::kIsaFirstVector : me.id == 0 ? g_ioapic.irq_at(vector) : 0u) {
        if (g_callbacks && g_callbacks->on_irq) g_callbacks->on_irq(irq);
        return;
    }
    if (hal::x86::is_msi_vector(vector)) {
        const hal::IrqId irq = hal::x86::msi_irq(me.id, vector);
        if (g_callbacks && g_callbacks->on_irq) g_callbacks->on_irq(irq);
    }
}

// Fast-path ring-3 protected-mode #GP(0) for STI and scalar IN/OUT (avoids kVmGetRegs + interpreter + kVmSetRegs on every port I/O in DPMI/DOOM).
// Returns: 0 = fallback to kVmExitFault, 1 = handled in-kernel (continue running), 2 = filled out with kVmExitIo (return to caller).
uint32_t vm86_emulate_pm_gp(Vm86Vm& vm, abi::VmExit* out) {
    if (vm.regs.eflags & hw::kEflagsTf) return 0u;
    const abi::VmSeg cs = vm_segment(vm, vm.regs.cs);
    if (!(cs.attrib & 0x80u) || !(cs.attrib & 8u) || vm.regs.eip > cs.limit) return 0u;
    auto read_code = [&](uint32_t off, uint8_t& b) -> bool {
        if (off > cs.limit - vm.regs.eip) return false;
        const uint64_t lin64 = cs.base + vm.regs.eip + off;
        if (lin64 >= kVmLdt) return false;
        const uint32_t lin = static_cast<uint32_t>(lin64);
        const uint32_t* pte = vm_pte(vm, lin);
        if (!pte || !(*pte & kPteP)) return false;
        b = reinterpret_cast<const uint8_t*>(phys_ptr(*pte & ~0xFFFu))[lin & 0xFFFu];
        return true;
    };
    const bool d32 = (cs.attrib & hw::kSegDefault32) != 0;
    uint8_t op = 0;
    uint32_t len = 0;
    if (!read_code(len++, op)) return 0u;
    if (op == 0xFBu) { // STI
        vm.vif = true;
        vm.regs.eip = (vm.regs.eip + 1u) & (d32 ? ~0u : 0xFFFFu);
        return 1u;
    }
    const bool has66 = (op == 0x66u);
    if (has66 && !read_code(len++, op)) return 0u;
    const bool io = (op >= 0xE4u && op <= 0xE7u) || (op >= 0xECu && op <= 0xEFu);
    if (!io) return 0u;
    uint32_t port = vm.regs.edx & 0xFFFFu;
    if (op < 0xE8u) {
        uint8_t imm = 0;
        if (!read_code(len++, imm)) return 0u;
        port = imm;
    }
    const uint32_t slot = (d32 != has66) ? 4u : 2u;
    *out = abi::VmExit{};
    out->reason = abi::kVmExitIo;
    out->io_is_in = (op & 2u) ? 0u : 1u;
    out->io_size = static_cast<uint8_t>((op & 1u) ? slot : 1u);
    out->io_port = port;
    out->io_data = out->io_size == 4u ? vm.regs.eax : vm.regs.eax & ((1u << (out->io_size * 8u)) - 1u);
    out->insn_len = static_cast<uint8_t>(len);
    vm.regs.eip = (vm.regs.eip + len) & (d32 ? ~0u : 0xFFFFu);
    return 2u;
}

// Emulates privileged 0F-prefixed system instructions that trap with #GP in real-mode VM86 (e.g. MOV r32, CR0 in CPU detection, INVD/WBINVD, RDMSR/WRMSR).
// Returns: 0 = not handled, 1 = handled in-kernel (continue running), 2 = filled out with exit (return to caller).
uint32_t vm86_emulate_rm_system(Vm86Vm& vm, abi::VmExit* out) {
    const Vm86Memory memory{vm};
    const uint32_t start = vm.regs.eip & 0xFFFFu;
    uint32_t len = 0;
    bool wide = false;
    auto fetch = [&](uint8_t& b) -> bool {
        if (!memory.read(((vm.regs.cs & 0xFFFFu) << 4) + ((start + len) & 0xFFFFu), b)) return false;
        ++len;
        return true;
    };
    uint8_t op = 0;
    while (len < 15u) {
        if (!fetch(op)) return 0u;
        if (op == 0x66u) wide = true;
        else if (op == 0x67u || (op & 0xE7u) == 0x26u || op == 0x64u || op == 0x65u || op == 0xF0u || op == 0xF2u || op == 0xF3u) continue;
        else break;
    }
    if (op != 0x0Fu || !fetch(op)) return 0u;
    uint32_t* const gprs[8] = {&vm.regs.eax, &vm.regs.ecx, &vm.regs.edx, &vm.regs.ebx, &vm.regs.esp, &vm.regs.ebp, &vm.regs.esi, &vm.regs.edi};
    auto finish = [&]() -> uint32_t {
        vm.regs.eip = (start + len) & 0xFFFFu;
        *out = abi::VmExit{};
        if ((vm.regs.eflags & hw::kEflagsTf) && !vm86_reflect(vm, hw::kVecDb, out)) return 2u;
        return 1u;
    };
    if (op == 0x06u || op == 0x08u || op == 0x09u) { // CLTS / INVD / WBINVD
        if (op == 0x06u) vm.cr0 &= ~hw::kCr0Ts;
        return finish();
    }
    if (op == 0x30u || op == 0x32u) { // WRMSR / RDMSR
        vm.regs.eip = (start + len) & 0xFFFFu;
        *out = abi::VmExit{};
        out->reason = abi::kVmExitMsr;
        out->io_is_in = (op == 0x32u) ? 1u : 0u;
        out->mmio_gpa = vm.regs.ecx;
        out->insn_len = static_cast<uint8_t>(len);
        return 2u;
    }
    uint8_t modrm = 0;
    if (!fetch(modrm)) return 0u;
    const uint32_t mod = modrm >> 6, field = (modrm >> 3) & 7u, rm = modrm & 7u;
    if (op == 0x20u || op == 0x22u) { // MOV r32, CRn / MOV CRn, r32
        if (field != 0u && field != 2u && field != 3u && field != 4u) return 0u;
        if (op == 0x20u) {
            *gprs[rm] = (field == 0u) ? vm.cr0 : 0u;
            return finish();
        }
        if (field == 0u) {
            if (*gprs[rm] & hw::kCr0Pe) return 0u;
            vm.cr0 = (*gprs[rm] & ~hw::kCr0Pe) | hw::kCr0Et;
        }
        return finish();
    }
    if (op == 0x21u || op == 0x23u) { // MOV r32, DRn / MOV DRn, r32
        if (op == 0x21u) *gprs[rm] = 0u;
        return finish();
    }
    if (op == 0x01u && mod == 3u && (field == 4u || field == 6u)) { // SMSW / LMSW r16/r32
        if (field == 4u) {
            *gprs[rm] = wide ? (vm.cr0 & 0xFFFFu) : ((*gprs[rm] & ~0xFFFFu) | (vm.cr0 & 0xFFFFu));
            return finish();
        }
        if (*gprs[rm] & hw::kCr0Pe) return 0u;
        vm.cr0 = (vm.cr0 & ~0xFu) | (*gprs[rm] & 0xEu);
        return finish();
    }
    return 0u;
}

// Runs the guest up to an exit for the caller, with interrupts of the host open.
bool vm86_run(Vm86Vm& vm, bool window, abi::VmExit* out) {
    Cpu& me = this_cpu();
    uint32_t host_cr3 = 0;
    asm volatile("mov %%cr3, %0" : "=r"(host_cr3));
    *out = abi::VmExit{};

    for (;;) {
        if (window && vm.vif) {
            out->reason = abi::kVmExitIntr;
            return true;
        }
        const bool real = !vm.protected_mode;
        if (!real && !vm_can_enter(vm)) {
            out->reason = abi::kVmExitFault;
            out->mmio_gpa = kVecGp;
            return true;
        }
        const uint32_t saved_esp0 = me.tss.cpu.esp0;
        const uint16_t saved_iomap = me.tss.cpu.iomap_base;
        me.tss.cpu.esp0 = reinterpret_cast<uint32_t>(&me.vm86_stack[sizeof(me.vm86_stack)]);
        me.tss.cpu.iomap_base = static_cast<uint16_t>(sizeof(IoTss32)); // block direct I/O in VM86
        me.vm86_host_cr3 = host_cr3;

        uint32_t enter_eflags = (vm.regs.eflags & kEflagsRing3) | kEflagsFixed | kEflagsIf | (real ? kEflagsVm : 0u);
        if (real && g_has_vme) {
            if (vm.vif) enter_eflags |= static_cast<uint32_t>(hw::kEflagsVif);
            if (window && !vm.vif) enter_eflags |= static_cast<uint32_t>(hw::kEflagsVip);
        }
        vm.regs.eflags = enter_eflags;
        uint32_t espfix_ss = 0;
        if (!real && !(vm_segment(vm, vm.regs.ss).attrib & hw::kSegDefault32)) {
            // IRETD to a 16-bit ring-3 SS keeps ESP[31:16] from ring-0 ESP (Intel IA-32 espfix32):
            // IRET from kGdtEspFix:0x200 so guest ESP[31:16] is zeroed (required by 32-bit CS + 16-bit SS, e.g. DJGPP/Quake).
            constexpr uint32_t kEspFixOff = 0x200u;
            auto* const frame = reinterpret_cast<uint32_t*>(me.vm86_stack + kEspFixOff);
            frame[0] = vm.regs.eip;
            frame[1] = vm.regs.cs;
            frame[2] = vm.regs.eflags;
            frame[3] = vm.regs.esp;
            frame[4] = vm.regs.ss;
            espfix_ss = kGdtEspFix * 8u;
        }
        Vm86TrapFrame* f = hal_vm86_enter(&vm.regs, virt_to_phys(vm.pd), &me.vm86_host_esp, espfix_ss);

        me.tss.cpu.esp0 = saved_esp0;
        me.tss.cpu.iomap_base = saved_iomap;

        // Copy updated VM86 guest state back
        vm.regs.eax = f->eax; vm.regs.ebx = f->ebx; vm.regs.ecx = f->ecx; vm.regs.edx = f->edx;
        vm.regs.esi = f->esi; vm.regs.edi = f->edi; vm.regs.ebp = f->ebp;
        const bool wide = !real && (vm_segment(vm, f->user_ss).attrib & hw::kSegDefault32);
        vm.regs.esp = f->user_esp & (wide ? ~0u : 0xFFFFu);
        vm.regs.eip = f->eip & (real ? 0xFFFFu : ~0u);
        vm.regs.cs  = f->cs & 0xFFFFu;
        vm.regs.ss  = f->user_ss & 0xFFFFu;
        vm.regs.es  = (real ? f->vm86_es : f->es) & 0xFFFFu;
        vm.regs.ds  = (real ? f->vm86_ds : f->ds) & 0xFFFFu;
        vm.regs.fs  = (real ? f->vm86_fs : f->fs) & 0xFFFFu;
        vm.regs.gs  = (real ? f->vm86_gs : f->gs) & 0xFFFFu;
        if (real && g_has_vme) vm.vif = (f->eflags & hw::kEflagsVif) != 0;
        vm.regs.eflags = (f->eflags & kEflagsRing3) | kEflagsFixed | kEflagsIf | (real ? kEflagsVm : 0u);

        if (f->vector == kVecSyscall && !real) { // the gate that ring 3 may use: tell it like the other INT n
            vm.regs.eip -= 2u;
            out->reason = abi::kVmExitFault;
            out->mmio_gpa = kVecGp;
            out->vendor_info1 = kVecSyscall << 3 | 2u;
            return true;
        }
        if (f->vector >= 0x20u && f->vector < 0x100u) {
            if (f->vector == 0xF1u || f->vector == 0x20u) {
                me.vm86_guest_pc = real ? ((vm.regs.cs << 16) | (vm.regs.eip & 0xFFFFu)) : vm.regs.eip;
                me.vm86_guest_cs = vm.regs.cs;
            }
            ack_host_irq(me, f->vector);
            me.vm86_pending[f->vector >> 5] |= 1u << (f->vector & 31u);
            out->reason = abi::kVmExitIntr;
            return true;
        }
        if (!real && f->vector != kVecPf && f->vector != kVecMf) {
            if (f->vector == kVecGp && f->error_code == 0u) {
                const uint32_t emu = vm86_emulate_pm_gp(vm, out);
                if (emu == 1u) continue;
                if (emu == 2u) return true;
            }
            out->reason = abi::kVmExitFault;
            out->mmio_gpa = f->vector;
            out->vendor_info1 = f->error_code;
            return true;
        }
        if (f->vector < kVecGp) { // divide error, debug, invalid opcode: the guest's own
            if (!vm86_reflect(vm, f->vector, out)) return true;
            continue;
        }

        *out = abi::VmExit{};
        out->vendor_code = f->vector;
        out->vendor_info1 = f->error_code;
        if (f->vector == 14u) { // #PF
            uint32_t cr2 = 0;
            asm volatile("mov %%cr2, %0" : "=r"(cr2));
            out->reason = abi::kVmExitMmio;
            out->mmio_gpa = cr2;
            out->io_is_in = (f->error_code & 2u) ? 0u : 1u;
            out->vendor_info2 = cr2;
            return true;
        }
        if (f->vector != 13u) { // Other exception
            out->reason = f->vector == 16u ? abi::kVmExitFpu : abi::kVmExitVendor;
            return true;
        }

        if (!vm86_monitor(vm, [out](auto& m) { return m.emulate(out); })) {
            if (out->reason == abi::kVmExitVendor && vm86_emulate_rm_system(vm, out) == 1u) continue;
            return true;
        }
    }
}

bool vm86_run_op(Vm86Vm& vm, abi::VmRun* run) {
    if (run->flags & abi::kVmRunGprs) {
        vm.regs.eax = static_cast<uint32_t>(run->rax);
        vm.regs.ebx = static_cast<uint32_t>(run->rbx);
        vm.regs.ecx = static_cast<uint32_t>(run->rcx);
        vm.regs.edx = static_cast<uint32_t>(run->rdx);
        vm.regs.eip = static_cast<uint32_t>(run->rip) & (vm.protected_mode ? ~0u : 0xFFFFu);
    }
    if (run->event & abi::kVmEventValid) {
        if (vm.protected_mode || ((run->event & 0x700u) == 0 && !vm.vif)) return false;
        if (!vm86_reflect(vm, run->event & 0xFFu)) return false;
    }
    Cpu& me = this_cpu();
    if (me.fpu_vm == &vm) {
        // Fast path: hardware FPU already holds vm.fpu and host ctx->fpu is saved.
        cr0_set_ts(false);
    } else {
        const int32_t owner = __atomic_load_n(&vm.fpu_cpu, __ATOMIC_ACQUIRE);
        if (owner >= 0 && owner != static_cast<int32_t>(me.id)) vm86_fpu_flush_cpu(owner);
        if (me.fpu_vm) vm86_fpu_flush_local(me, false);
        else ctx_store(me.ctx);
        fpu_restore(vm.fpu);
        g_vm86_fpu_flush = vm86_fpu_flush_local;
        me.fpu_vm = &vm;
        __atomic_store_n(&vm.fpu_cpu, static_cast<int32_t>(me.id), __ATOMIC_RELEASE);
    }
    vm_fast_syscall(false);
    static_assert(kGdtTls * 8u == 0x40u);
    const GdtEntry saved_gdt8 = me.gdt[kGdtTls];
    if (vm.protected_mode) set_gdt_entry(me.gdt[kGdtTls], 0x400u, 0xFFFFu, 0xF2u, 0x00u); // DPMI BDA selector 0040h
    if (vm.descriptors) {
        set_gdt_entry(me.gdt[kGdtLdt], kVmLdt, vm.descriptors * 8u - 1u, 0x82, 0x00);
        asm volatile("lldt %w0" : : "r"(kGdtLdt * 8u));
    }
    const bool ok = vm86_run(vm, (run->flags & abi::kVmRunIrqWindow) != 0, &run->exit);
    if (vm.descriptors) asm volatile("lldt %w0" : : "r"(0u));
    if (vm.protected_mode) me.gdt[kGdtTls] = saved_gdt8;
    vm_fast_syscall(true);
    // Keep vm.fpu resident lazily; CR0.TS traps #NM if host userspace touches x87/SSE before next kVmRun.
    cr0_set_ts(true);
    run->rax = vm.regs.eax; run->rbx = vm.regs.ebx; run->rcx = vm.regs.ecx; run->rdx = vm.regs.edx;
    run->rip = vm.regs.eip;
    run->rflags = (vm.regs.eflags & ~static_cast<uint32_t>(kEflagsIf | kEflagsVm)) | (vm.vif ? kEflagsIf : 0u);
    run->exit.irq_ready = vm.vif ? 1u : 0u;
    return ok;
}

hal::x86::IntelVmx g_vmx;
using hal::x86::IntelVmx;

void vmx_poll_cpu() {
    Cpu& me = this_cpu();
    vm86_fpu_poll(me);
    const uint64_t req = __atomic_load_n(&me.vmcs_clear_req, __ATOMIC_ACQUIRE);
    if (req == 0) return;
    if (me.vmx_active) {
        if (req == ~0ULL) {
            if (me.loaded_vmcs_pa != 0) {
                (void)IntelVmx::vmclear(me.loaded_vmcs_pa);
                me.loaded_vmcs_pa = 0;
            }
        } else {
            (void)IntelVmx::vmclear(req);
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

bool vmx_available() {
    static bool known = false;
    if (known) return g_vmx.available;
    known = true;
    Cpu& me = this_cpu();
    if (me.vmxon_pa == 0) me.vmxon_pa = static_cast<uint32_t>(g_callbacks->alloc_pt_page());
    g_vmx.clear_remote_vmcs = vmx_remote_clear;
    g_vmx.init(me.vmxon_pa, g_callbacks->alloc_pt_page, g_callbacks->free_pt_page, kPhysMapBase);
    me.vmx_active = g_vmx.available;
    return g_vmx.available;
}

bool ensure_vmx_cpu() {
    if (!vmx_available()) return false;
    Cpu& me = this_cpu();
    if (me.vmx_active) return true;
    if (me.vmxon_pa == 0) me.vmxon_pa = static_cast<uint32_t>(g_callbacks->alloc_pt_page());
    if (!me.vmxon_pa) return false;
    me.vmx_active = g_vmx.init_cpu(me.vmxon_pa);
    return me.vmx_active;
}

bool vm_query_op(abi::VmCaps* out) {
    if (!out) return false;
    *out = abi::VmCaps{};
    out->backend = abi::kVmBackendVm86;
    out->caps = abi::kVmCapRealMode | abi::kVmCapUser32 | abi::kVmCapIrqInject;
    out->revision = 0x86u;
    out->max_vcpus = 1;
    out->max_gpa = kVmLdt; // real mode reaches 0x110000 of it
    if (vmx_available()) {
        out->backend = abi::kVmBackendIntelVtx;
        out->caps |= abi::kVmCapProtected32 | abi::kVmCapCpuid | abi::kVmCapMsr | (g_vmx.ept_available ? abi::kVmCapNestedPaging : 0u);
        out->revision = g_vmx.vmcs_rev;
        out->max_vcpus = ~0u;
        out->max_gpa = 1ull << 32;
    }
    return true;
}

hal::Vm* vm_create_op(uint32_t flags) {
    if (!vmx_available() || (flags & abi::kVmCreateUser32)) return vm86_create_op();
    return g_vmx.create_vm();
}

void vm_destroy_op(hal::Vm& vm) {
    if (Vm86Vm* vm86 = vm86_of(vm)) vm86_destroy_op(*vm86);
    else {
        Cpu& me = this_cpu();
        g_vmx.destroy_vm(static_cast<IntelVmx::Vm&>(vm), me.vmx_active ? me.id : ~0u, me.loaded_vmcs_pa);
    }
}

bool vm_map_op(hal::Vm& vm, uint64_t gpa, hal::PhysAddr hpa, size_t pages, bool writable) {
    Vm86Vm* vm86 = vm86_of(vm);
    if (!vm86) {
        const bool zap_on_oom = hpa == 0 && writable;
        return (hpa == 0 || hpa + pages * 4096ull <= kPhysMapSize) && g_vmx.map(static_cast<IntelVmx::Vm&>(vm), gpa, hpa, pages, writable, zap_on_oom);
    }
    for (uint64_t at = 0; at < pages * 4096ull; at += 4096u)
        if (!vm86_map_page_op(*vm86, gpa + at, hpa ? hpa + at : 0, writable)) return false;
    return true;
}

bool vm_set_descriptor_op(hal::Vm& vm, uint32_t index, uint64_t d) {
    Vm86Vm* vm86 = vm86_of(vm);
    return vm86 && vm86_set_descriptor_op(*vm86, index, d);
}

hal::Vcpu* vcpu_create_op(hal::Vm& vm) {
    if (Vm86Vm* vm86 = vm86_of(vm)) return vm86->has_vcpu ? nullptr : (vm86->has_vcpu = true, vm86);
    if (!ensure_vmx_cpu()) return nullptr;
    Cpu& me = this_cpu();
    IntelVmx::Vcpu* v = g_vmx.create_vcpu(static_cast<IntelVmx::Vm&>(vm), me.id, me.loaded_vmcs_pa);
    if (!v) return nullptr;
    ctx_store(me.ctx);
    fpu_restore(nullptr);
    fpu_save(g_vmx.at<uint8_t>(v->fpu_pa));
    ctx_load(me.ctx);
    return v;
}

bool vcpu_get_regs_op(hal::Vcpu& v, abi::VmRegs* out) {
    if (const Vm86Vm* vm86 = vm86_of(v)) return vm86_get_regs_op(*vm86, out);
    if (!ensure_vmx_cpu()) return false;
    Cpu& me = this_cpu();
    return g_vmx.get_regs(static_cast<IntelVmx::Vcpu&>(v), me.id, me.loaded_vmcs_pa, out);
}

bool vcpu_set_regs_op(hal::Vcpu& v, const abi::VmRegs& in) {
    if (Vm86Vm* vm86 = vm86_of(v)) return vm86_set_regs_op(*vm86, in);
    if (!ensure_vmx_cpu()) return false;
    Cpu& me = this_cpu();
    return g_vmx.set_regs(static_cast<IntelVmx::Vcpu&>(v), me.id, me.loaded_vmcs_pa, in);
}

bool vcpu_run_op(hal::Vcpu& v, abi::VmRun* run) {
    if (Vm86Vm* vm86 = vm86_of(v)) return vm86_run_op(*vm86, run);
    if (!ensure_vmx_cpu()) return false;
    Cpu& me = this_cpu();
    auto& vcpu = static_cast<IntelVmx::Vcpu&>(v);
    auto* fpu = g_vmx.at<uint8_t>(vcpu.fpu_pa);
    ctx_store(me.ctx);
    fpu_restore(fpu);
    const bool ok = g_vmx.run(vcpu, me.id, me.vmx_vpids, me.loaded_vmcs_pa, 0, run, me.tss_io_open);
    fpu_save(fpu);
    ctx_load(me.ctx);
    return ok;
}

// VMX root blocks INIT on the other CPUs, which can be waiting for the kernel lock with interrupts off: an NMI ends it.
bool g_kexec_stop_vmx = false;

void stop_vmx_for_kexec() {
    __atomic_store_n(&g_kexec_stop_vmx, true, __ATOMIC_RELEASE);
    for (uint32_t c = 1; c < g_cpu.count(); ++c)
        if (__atomic_load_n(&g_cpu[c].vmx_active, __ATOMIC_ACQUIRE)) g_lapic.nmi(g_cpu[c].hw_id);
    hal::x86::Stopwatch watch(g_hpet);
    for (uint32_t c = 1; c < g_cpu.count(); ++c) {
        while (__atomic_load_n(&g_cpu[c].vmx_active, __ATOMIC_ACQUIRE)) {
            if (watch.us() >= 1000000u) reboot();
            asm volatile("pause");
        }
    }
    leave_vmx_this_cpu();
}

// The range is memory in the map of the loader.
bool ram_at(uint32_t base, uint32_t end) {
    for (uint32_t off = 0; off < g_next_map_len;) {
        const auto* e = reinterpret_cast<const hw::MultibootMmapEntry*>(phys_ptr(kNextMap + off));
        if (e->type == hw::kE820Ram && e->addr <= base && e->addr + e->len >= end) return true;
        off += e->size + sizeof(e->size);
    }
    return false;
}

extern "C" uint8_t hal_reboot_start[], hal_reboot_end[];

// image: the payload of a checked bzImage (kern/bzimage.h), which the trampoline moves over this kernel
bool kexec(uint32_t image, hal::PhysAddr scratch, bool execute) {
    auto word = [image](int32_t at) { return *reinterpret_cast<const uint32_t*>(phys_ptr(image) + at); };
    const uint32_t end = word(0x88), bytes = word(0x8C), entry = word(0x214 - 0x600);
    const auto length = static_cast<size_t>(hal_reboot_end - hal_reboot_start);
    if (g_unreachable_cpus || g_acpi.pci_segments || (g_cpu.count() > 1 && !g_lapic.active())) return false;
    if (image < 0x100000u || scratch < end || length > 2048u || !ram_at(0x100000u, end)) return false;
    if (!execute) return true;
    if (this_cpu().id != 0) return false;

    auto* mb = reinterpret_cast<hw::MultibootInfo*>(phys_ptr(kNextInfo));
    static_assert(sizeof(*mb) <= kNextCmdline - kNextInfo && sizeof(g_cmdline) <= kNextMap - kNextCmdline);
    *mb = {};
    mb->flags = hw::kMultibootCmdline | hw::kMultibootMmap;
    mb->cmdline = kNextCmdline;
    fast_copy(reinterpret_cast<void*>(phys_ptr(kNextCmdline)), g_cmdline, sizeof(g_cmdline));
    mb->mmap_addr = kNextMap;
    mb->mmap_length = g_next_map_len;
    if (g_vbe_fb_phys) {
        mb->flags |= hw::kMultibootFramebuffer;
        mb->framebuffer_type = 1;
        mb->framebuffer_addr = g_vbe_fb_phys;
        mb->framebuffer_width = g_vbe_fb_w;
        mb->framebuffer_height = g_vbe_fb_h;
        mb->framebuffer_pitch = g_vbe_fb_pitch;
        mb->framebuffer_bpp = static_cast<uint8_t>(g_vbe_fb_bpp);
    }
    const auto at = static_cast<uint32_t>(scratch);
    fast_copy(reinterpret_cast<void*>(phys_ptr(at)), hal_reboot_start, length);

    asm volatile("cli" ::: "memory");
    if (hal::x86::pci_stop_masters(pci_read32, pci_write32, [](uint32_t) {}) < 0) reboot();
    stop_vmx_for_kexec();
    crumbs_clear();
    outb(kPic1Data, 0xFF);
    outb(kPic2Data, 0xFF);
    if (g_ioapic.active())
        for (uint32_t irq = 0; irq < hal::x86::g_msi_first_irq; ++irq) g_ioapic.mask(irq);
    if (g_lapic.active()) {
        g_lapic.timer_masked(0);
        reset_secondary_cpus();
    }
    // Paging can only be left from a page mapped at its physical address.
    g_kern_pd[at >> 22] = (at & 0xFFC00000u) | 0x83u; // P | RW | 4 MiB
    asm volatile("mov %0, %%cr3\n\tjmp *%%ebx" : : "r"(virt_to_phys(&g_kern_pd[0])), "b"(at), "S"(image), "c"(bytes), "d"(entry), "D"(kNextInfo) : "memory");
    __builtin_unreachable();
}

extern "C" void hal_trap_handler(TrapFrame* frame) {
    Cpu& me = this_cpu();
    if (frame->vector == hal::x86::kVecNmi || frame->vector == hal::x86::kVecMachineCheck) {
        if (me.vm86_host_esp != 0u) {
            me.vm86_host_esp = 0u;
            asm volatile("mov %0, %%cr3" : : "r"(me.vm86_host_cr3) : "memory");
        }
        if (frame->vector == hal::x86::kVecNmi && me.id != 0 && __atomic_load_n(&g_kexec_stop_vmx, __ATOMIC_ACQUIRE)) {
            leave_vmx_this_cpu();
            halt();
        }
        report_kernel_fault(*frame, me.id);
        halt();
    }
    if (((frame->eflags & kEflagsVm) || (frame->cs & 3u) == 3u) && me.vm86_host_esp != 0u) {
        const uint32_t host_esp = me.vm86_host_esp;
        const uint32_t host_cr3 = me.vm86_host_cr3;
        me.vm86_host_esp = 0u;
        asm volatile("mov %0, %%cr3" : : "r"(host_cr3) : "memory");
        hal_vm86_return(host_esp, reinterpret_cast<Vm86TrapFrame*>(frame));
    }
    const bool from_user = (frame->cs & 3u) == 3u;
    if (frame->vector != 0xF1 && frame->vector != 0x20) crumb(me.id, kCrumbTrap, frame->vector | (from_user ? 0x100u : 0u), frame->eip);
    if (from_user && me.task) *me.task = *frame;
    TrapFrame* caller = from_user ? me.task : nullptr;

    if (frame->vector == 0xF0) {
        g_lapic.eoi();
        vmx_poll_cpu();
        if (g_callbacks && g_callbacks->on_ipi) g_callbacks->on_ipi(me.id);
        if (from_user && me.task) *frame = *me.task;
        return;
    }

    if (frame->vector == 0xF1) {
        g_lapic.eoi();
        g_clock.check(me.clock_checked);
        me.irq_pc = frame->eip;
        me.irq_fp = frame->ebp;
        me.irq_mode = from_user ? 1u : 2u;
        if (g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        me.irq_mode = 0u;
        if (from_user && me.task) *frame = *me.task;
        return;
    }

    if (frame->vector == 0x20) {
        if (g_ioapic.active()) g_lapic.eoi();
        else outb(kPic1Cmd, kPicEoi);
        if (ref_active()) g_clock.check(me.clock_checked);
        me.irq_pc = frame->eip;
        me.irq_fp = frame->ebp;
        me.irq_mode = from_user ? 1u : 2u;
        if (!(g_hpet.active && g_lapic_timer.active()) && g_callbacks && g_callbacks->on_timer_tick) g_callbacks->on_timer_tick();
        me.irq_mode = 0u;
        if (from_user && me.task) *frame = *me.task;
        return;
    }

    const bool isa = frame->vector >= hal::x86::kIsaFirstVector && frame->vector < hal::x86::kMsiFirstVector;
    if (const uint32_t irq = isa ? frame->vector - hal::x86::kIsaFirstVector : me.id == 0 ? g_ioapic.irq_at(frame->vector) : 0u) {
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
        return;
    }

    if (hal::x86::is_msi_vector(frame->vector)) {
        const hal::IrqId irq = hal::x86::msi_irq(me.id, static_cast<uint32_t>(frame->vector));
        g_lapic.eoi();
        if (g_callbacks && g_callbacks->on_irq) g_callbacks->on_irq(irq);
        if (from_user && me.task) *frame = *me.task;
        return;
    }

    if (frame->vector == 0x80) {
        if (me.sysenter_tf) {
            me.sysenter_tf = false;
            frame->eflags |= 0x100u;
            if (caller) caller->eflags |= 0x100u;
        }
        if (g_callbacks && g_callbacks->on_syscall) {
            intptr_t res = g_callbacks->on_syscall(frame->eax, frame->ebx, frame->ecx, frame->edx);
            if (caller && me.task == caller) caller->eax = static_cast<uint32_t>(res);
            else if (!caller) frame->eax = static_cast<uint32_t>(res);
        } else if (caller && me.task == caller) {
            caller->eax = static_cast<uint32_t>(-1);
        }
        if (from_user && me.task) *frame = *me.task;
        for (uint32_t w = 0; w < 8u; ++w) {
            uint32_t bits = me.vm86_pending[w];
            if (bits == 0) continue;
            me.vm86_pending[w] = 0;
            while (bits != 0) {
                const uint32_t bit = static_cast<uint32_t>(__builtin_ctz(bits));
                bits &= bits - 1u;
                dispatch_deferred_irq(me, w * 32u + bit);
            }
            if (from_user && me.task) *frame = *me.task;
        }
        return;
    }

    if (frame->vector == hw::kVecNm && me.fpu_vm) {
        vm86_fpu_flush_local(me, true);
        return;
    }

    if (from_user && me.task && (frame->vector == 1 || frame->vector == 3)) {
        const bool step = frame->vector == 1;
        if (!step) --caller->eip; // the address of INT3
        if (g_callbacks && g_callbacks->on_debug_trap(step ? hal::DebugTrap::kStep : hal::DebugTrap::kBreakpoint)) {
            *frame = *me.task;
            return;
        }
        if (!step) ++caller->eip;
    }

    if (!from_user) {
        // Intel SYSENTER / AMD 32-bit SYSCALL do not clear EFLAGS.TF on Ring 0 entry,
        // firing a Ring 0 #DB right after the first instruction of the entry stub.
        if (frame->vector == 1 && (frame->eflags & 0x100u)) {
            frame->eflags &= ~0x100u;
            me.sysenter_tf = true;
            return;
        }
        uintptr_t ip = static_cast<uintptr_t>(frame->eip);
        if (hal::x86::rdmsr_fixup(&ip)) {
            frame->eip = ip;
            return;
        }
        report_kernel_fault(*frame, me.id);
        halt();
    }
    if (frame->vector == hal::x86::kVecNmi || frame->vector == hal::x86::kVecMachineCheck) {
        report_kernel_fault(*frame, me.id);
        halt();
    }

    uint32_t cr2 = 0;
    asm volatile("mov %%cr2, %0" : "=r"(cr2));
    if (g_callbacks && g_callbacks->on_user_fault) {
        g_callbacks->on_user_fault(frame->vector, frame->eip, cr2);
        if (me.task) {
            *frame = *me.task;
            return;
        }
    }
    halt();
}

// Temporarily identity-maps low physical memory (< 0xC0000000) for BIOS RSDP/ACPI table parsing
// before any user address space exists. acpi_window_unmap() removes every temporary PDE.
uint32_t acpi_window_map(uint64_t rsdp_pa) {
    const auto* rsdp = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(rsdp_pa));
    uint64_t sdt = hal::acpi_detail::rd32(rsdp + 16u);
    if (rsdp[15u] >= 2u && hal::acpi_detail::rd64(rsdp + 24u) != 0) sdt = hal::acpi_detail::rd64(rsdp + 24u);
    if (sdt >= kPhysMapBase) return 0x400000u;
    uint64_t end = (sdt & ~0x3FFFFFULL) + 0x800000ULL;
    if (end > kPhysMapBase) end = kPhysMapBase;
    for (uint32_t pa = 0; pa < end; pa += 0x400000u) {
        if (g_kern_pd[pa >> 22] == 0) g_kern_pd[pa >> 22] = pa | kAcpiWindowPde;
    }
    asm volatile("mov %%cr3, %%eax\n mov %%eax, %%cr3" : : : "eax", "memory");
    return static_cast<uint32_t>(end);
}

void acpi_window_unmap(uint32_t end) {
    for (uint32_t pa = 0; pa < end && pa < kPhysMapBase; pa += 0x400000u) {
        if (g_kern_pd[pa >> 22] == (pa | kAcpiWindowPde)) g_kern_pd[pa >> 22] = 0;
    }
    asm volatile("mov %%cr3, %%eax\n mov %%eax, %%cr3" : : : "eax", "memory");
}

void attach_boot_screen() {
    if (!g_vbe_fb_phys) return;
    g_fb_text.width = g_vbe_fb_w;
    g_fb_text.height = g_vbe_fb_h;
    g_fb_text.stride = g_vbe_fb_pitch / 4u;
    if (void* fb = map_mmio(g_vbe_fb_phys, size_t{g_vbe_fb_pitch} * g_vbe_fb_h)) g_fb_text.attach(reinterpret_cast<uintptr_t>(fb));
}

// Shows on a machine without a serial port how far the start got.
void boot_step(const char* text) { hal::Report{console_write}.s("[hal] ").s(text).s("\n"); }

extern "C" [[noreturn]] void hal_main(uint32_t multiboot_magic, uint32_t multiboot_info) {
    g_vga.clear();
    g_vga.update_cursor(outb);
    serial_init();
    init_cpu_record(g_cpu[0], 0, 0);
    load_gdt_and_tss(g_cpu[0]);
    crumbs_report_and_arm();
    init_paging_pse();
    // MemMap can allocate its own storage above the 128 MiB bootstrap mapping.
    discover_multiboot_memory(multiboot_magic, multiboot_info);
    attach_boot_screen();
    boot_step(g_has_com1 ? "started, com1=on" : "started, com1=off");
    // Temporarily identity-map [0..4 MiB) so acpi_find_rsdp_bios() can scan EBDA & 0xE0000..0xFFFFF.
    g_kern_pd[0] = kAcpiWindowPde;
    asm volatile("mov %%cr3, %%eax\n mov %%eax, %%cr3" : : : "eax", "memory");
    uint32_t acpi_limit = 0x400000u;
    if (const uint64_t rsdp = hal::acpi_find_rsdp_bios()) {
        acpi_limit = acpi_window_map(rsdp);
        (void)hal::acpi_parse_tables(rsdp, acpi_limit, g_acpi);
    }
    init_idt_and_pic();
    boot_step("ACPI tables read");
    init_hpet();
    init_pm_timer();
    g_clock.set_publish_hook(vdso_publish_clock);
    bool tsc_armed = false;
    uint32_t lapic_base = 0;
    if (g_acpi.lapic_base >= 0xFEC00000ULL && g_acpi.lapic_base <= 0xFEFFF000ULL) {
        lapic_base = static_cast<uint32_t>(g_acpi.lapic_base);
    } else if (hal::x86::cpuid_native(nullptr, 0, 0).a >= 1u &&
               (hal::x86::cpuid_native(nullptr, 1, 0).d & (1u << 9)) != 0) {
        uint64_t msr = 0;
        if (hal::x86::rdmsr_native(nullptr, 0x1Bu, &msr)) {
            const uint64_t base = msr & 0x000FFFFFFFFFF000ULL;
            if (base >= 0xFEC00000ULL && base <= 0xFEFFF000ULL) lapic_base = static_cast<uint32_t>(base);
        }
    }
    if (lapic_base != 0) {
        g_lapic_base = lapic_base;
        g_lapic.init_boot(lapic_base, !g_acpi.x2apic_opt_out && !hal::cmdline_has(g_cmdline, "nox2apic"));
        init_cpu_records();
        tsc_armed = ref_active() && hal::x86::use_cycles_ref(g_clock, g_clock_hw, hal::x86::native_source(), g_cmdline, g_cpu.count());
        if (tsc_armed) g_clock.begin();
        g_lapic_timer.calibrate(g_lapic, g_hpet, ref_freq_hz());
        if (g_hpet.active && g_lapic_timer.active()) pit_stop();
        if (tsc_armed && (g_lapic_timer.active() || g_pm_timer.active)) g_clock.start(ref_freq_hz());
        else if (!tsc_armed) init_up_vdso_tsc();
        if (g_acpi.ioapic_base >= 0xFEC00000ULL && g_acpi.ioapic_base <= 0xFEFFF000ULL) {
            g_ioapic_base = static_cast<uint32_t>(g_acpi.ioapic_base);
            init_ioapic();
        }
    } else if (ref_active()) {
        tsc_armed = hal::x86::use_cycles_ref(g_clock, g_clock_hw, hal::x86::native_source(), g_cmdline, 1u);
        if (tsc_armed) {
            g_clock.begin();
            g_clock.start(ref_freq_hz());
        } else {
            init_up_vdso_tsc();
        }
    }
    acpi_window_unmap(acpi_limit);
    g_idle.init(hal::x86::native_source(), idle_use());

    boot_step("clocks and interrupts set up");

    const uint32_t mod_count = hal::fill_boot_modules(g_boot_modules);

    hal::x86::sideband_init(pci_read32, pci_write32);
    g_rdmsr_fixup_ok = hal::x86::rdmsr_fault_selftest();
    g_mtrr.init(hal::x86::native_source());
    init_fast_syscall();
    init_machine_check(0);

    const hal::HalOps ops{
        .console_putc = console_putc,
        .console_write = console_write,
        .console_write_screen = console_write_screen,
        .console_release_screen = [] { g_screen_released = true; },
        .timer_now = timer_now,
        .clock_source = []() -> const char* { return ref_active() ? g_clock.source() : "pit"; },
        .clock_rescale = clock_rescale,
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
        .unmap_mmio = unmap_mmio,
        .tlb_flush_cpu = tlb_flush_cpu,
        .wait_for_interrupt = wait_for_interrupt,
        .idle_state = idle_state,
        .idle_enter = idle_enter,
        .idle_state_add = idle_state_add,
        .cpu_topology = hal::x86::cpu_topology_op,
        .boot_report = boot_report,
        .cpu_reg_read = hal::x86::cpu_reg_read_op,
        .cpu_reg_write = hal::x86::cpu_reg_write_op,
        .cpu_reg_kernel = hal::x86::cpu_reg_kernel_op,
        .pmu = hal::x86::pmu_op,
        .sideband_read = hal::x86::sideband_read_op,
        .mtrr_add = [](hal::PhysAddr base, uint64_t size, hal::MemCacheType type) -> int32_t {
            return g_mtrr.add(base, size, static_cast<hal::x86::MtrrType>(type));
        },
        .mtrr_del = [](int32_t handle) -> bool { return g_mtrr.del(handle); },
        .vm_query = vm_query_op,
        .vm_create = vm_create_op,
        .vm_destroy = vm_destroy_op,
        .vm_map = vm_map_op,
        .vm_set_descriptor = vm_set_descriptor_op,
        .vcpu_create = vcpu_create_op,
        .vcpu_get_regs = vcpu_get_regs_op,
        .vcpu_set_regs = vcpu_set_regs_op,
        .vcpu_run = vcpu_run_op,
        .random = hal::x86::random_op,
        .irq_sample = irq_sample_op,
    };

    const bool vga_console = g_vbe_fb_phys == 0 && (!g_has_com1 || hal::cmdline_has(g_cmdline, "console=vga"));
    const bool use_com1 = g_has_com1 && !vga_console;
#ifndef KRNL_GUI
    const bool fb_console = g_fb_text.pixels && !g_has_com1;
#else
    const bool fb_console = false; // the terminal program takes it
#endif
    const hal::BootInfo boot{
        .abi_version = hal::kAbiVersion,
        .word_bits = static_cast<uint32_t>(sizeof(hal::Word) * 8),
        .boot_cpu_id = 0,
        .page_size = 4096,
        .platform_blob = static_cast<hal::PhysAddr>(multiboot_info),
        .timer_freq_hz = ref_freq_hz(),
        .user_vbase = kUserVirtBase,
        .user_vsize = kUserVirtSize,
        .mem_regions = g_mem.begin(),
        .mem_region_count = g_mem.count(),
        .modules = g_boot_modules,
        .module_count = mod_count,
        .cpu_count = g_cpu.count(),
        .idle_ticks = !ref_active(),
        .console_kind = use_com1 ? abi::kConsoleCom1Io : 0u,
        .console_io_port = use_com1 ? kCom1 : 0u,
        .console_irq = use_com1 ? 4u : 0u,
        .reserved_pad = 0,
        .console_phys = 0,
        .blk_mmio_phys = 0,
        .net_mmio_phys = 0,
        .blk_io_port = 0,
        .net_io_port = 0,
        .blk_irq = 0,
        .net_irq = 0,
        .arch_name = "i386",
        .platform_name = "pc-bios",
        .fb_phys = g_vbe_fb_phys,
        .fb_width = g_vbe_fb_w,
        .fb_height = g_vbe_fb_h,
        .fb_pitch = g_vbe_fb_pitch,
        .fb_bpp = g_vbe_fb_bpp,
        .dev_vbase = kDevVirtBase,
        .dev_vsize = kDevVirtSize,
        .phys_map_base = kPhysMapBase,
        .acpi_lapic_base = static_cast<hal::PhysAddr>(g_acpi.lapic_base),
        .acpi_ioapic_base = static_cast<hal::PhysAddr>(g_acpi.ioapic_base),
        .acpi_ecam_base = static_cast<hal::PhysAddr>(g_acpi.ecam_base),
        .acpi_ecam_end_bus = g_acpi.ecam_end_bus,
        .acpi_ecam_start_bus = g_acpi.ecam_start_bus,
        .acpi_cpu_count = g_acpi.cpu_count ? g_cpu.count() + g_unreachable_cpus : 0u,
        .acpi_hpet_base = static_cast<hal::PhysAddr>(g_acpi.hpet_base),
        .acpi_hpet_hz = g_hpet.active ? g_hpet.freq_hz : 0ULL,
        .acpi_pm1a_cnt = g_acpi.pm1a_cnt,
        .acpi_s5_typa = g_acpi.s5_typa,
        .acpi_s5_valid = g_acpi.s5_valid,
        .acpi_aml_nodes = g_acpi.aml_nodes,
        .acpi_prt_count = g_acpi.prt_count,
        .acpi_rsdp = g_acpi.rsdp,
        .cmdline = g_cmdline,
        .acpi_bsp_apic_id = g_cpu[0].hw_id,
        .console_flags = vga_console || fb_console ? abi::kConsoleScreenKeyboard : 0u,
        .isa_dma_end = static_cast<hal::PhysAddr>(g_isa_ram_end),
    };

    kern_main(ops, boot);
}
