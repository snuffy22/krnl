// Pre-loaded HAL to microkernel direct-call interface
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/calendar.h"
#include "abi/cpuidle.h"
#include "abi/platform.h"
#include "abi/vm.h"
#include "kern/mem.h"
#include <stddef.h>
#include <stdint.h>

namespace hal {

// Word-size-agnostic types for 32-bit and 64-bit portability.
using PhysAddr = uint64_t;
using VirtAddr = uintptr_t;
using Word = uintptr_t;
using CpuId = uint32_t;
using IrqId = uint32_t;
using AspaceId = uint32_t;

inline constexpr uint32_t kAbiVersion = 15;
inline constexpr size_t kMaxBootModules = 128;
inline constexpr AspaceId kInvalidAspace = 0;

enum MemRegionKind : uint32_t {
    kMemUsable   = 1,
    kMemReserved = 2,
    kMemMmio     = 3,
};

enum MapFlags : uint32_t {
    kMapRead   = 1u << 0,
    kMapWrite  = 1u << 1,
    kMapExec   = 1u << 2,
    kMapDevice = 1u << 3,
    kMapWriteCombine = 1u << 4, // With kMapDevice: write-combining if supported, else uncached
};

struct MemRegion {
    PhysAddr base;
    uint64_t size;
    uint32_t kind;
    uint32_t reserved;
};

struct BootModule {
    const char* name;
    const uint8_t* data;
    size_t size;
};

// Opaque, arch-independent storage for a user task's saved integer + FPU/SIMD register state.
#if defined(__x86_64__) || defined(__i386__)
struct alignas(64) TaskContext {
    uint8_t storage[320];
#ifdef __x86_64__
    // 64-byte aligned for XSAVE/XRSTOR (x87 + SSE + AVX + AVX-512 = 2688 bytes).
    alignas(64) uint8_t fpu[2688];
#else
    // 64-byte aligned for XSAVE/XRSTOR (x87 + SSE + AVX = 832 bytes), FXSAVE (512), or FNSAVE (108).
    alignas(64) uint8_t fpu[896];
#endif
#elif defined(__ia64__)
struct alignas(512) TaskContext {
    uint8_t storage[640];
    alignas(512) uint8_t rse_buf[1536];
    alignas(16) uint8_t fpu[2048]; // f2..f127 (126 * 16 = 2016 bytes)
#else
struct alignas(16) TaskContext {
    uint8_t storage[320];
    alignas(16) uint8_t fpu[544];
#endif
#if defined(__riscv) && __riscv_xlen == 64
    // Inline so fork and signal snapshots own independent register files.
    struct VectorState {
        static constexpr size_t kMaxBytes = 128; // VLEN up to 1024 bits
        alignas(16) uint8_t regs[32 * kMaxBytes];
        Word vl, vtype, vstart, vcsr;
        bool valid;
    } vector;
#elif defined(__powerpc__) || defined(__powerpc64__)
    // Inline AltiVec/VMX state (v0..v31, vscr, vrsave) so fork and signal snapshots are independent.
    struct AltiVecState {
        alignas(16) uint8_t regs[32 * 16];
        alignas(16) uint8_t vscr[16];
        uint32_t vrsave;
        uint8_t valid;
    } altivec;
#elif defined(__sparc__) && !defined(__arch64__)
    // User register windows a trap could not spill to their unmapped stack yet
    struct WindowBuf {
        uint32_t count;
        uint32_t win[7][17]; // %sp, %l0..%l7, %i0..%i7
    } wbuf;
#endif
    uint8_t fpu_valid;
    bool step; // set with ctx_set_step
    Word tls;  // thread pointer, on the architectures that do not keep it in storage
};

// One saved user register for fault reports: arch name, value and role.
enum class RegRole : uint8_t { kGp, kPc, kSp, kFp, kRa, kStatus };
struct CtxReg {
    const char* name;
    Word value;
    RegRole role;
};
// Table entry of a TrapFrame member, read by ctx_reg_from_table.
struct RegDesc {
    const char* name;
    uint16_t off;
    uint8_t bytes;
    RegRole role;
    uint64_t writable = ~0ULL; // bits a debugger may change
};
inline bool ctx_reg_from_table(const RegDesc* t, size_t n, const TaskContext* ctx, uint32_t idx, CtxReg& out) {
    if (!ctx || idx >= n) return false;
    const uint8_t* p = ctx->storage + t[idx].off;
    uint64_t v = 0;
    if (t[idx].bytes == 8) memcpy(&v, p, 8);
    else {
        uint32_t w;
        memcpy(&w, p, 4);
        v = w;
    }
    out = {t[idx].name, static_cast<Word>(v), t[idx].role};
    return true;
}
inline bool ctx_set_reg_from_table(const RegDesc* t, size_t n, TaskContext* ctx, uint32_t idx, Word value) {
    if (idx >= n || t[idx].writable == 0) return false;
    uint8_t* p = ctx->storage + t[idx].off;
    auto merge = [&](auto w) {
        const auto mask = static_cast<decltype(w)>(t[idx].writable);
        memcpy(&w, p, sizeof(w));
        w = (w & ~mask) | (static_cast<decltype(w)>(value) & mask);
        memcpy(p, &w, sizeof(w));
    };
    if (t[idx].bytes == 8) merge(uint64_t{});
    else merge(uint32_t{});
    return true;
}

// Further range of a device without a devicetree node: kDevMapPlatform aux[2] = 1 + its index.
// PlatformDevice::regions points to static HAL data that lives as long as the boot information.
struct PlatformRegion {
    PhysAddr phys;
    uint64_t size;
    uint32_t map_flags; // kMapDevice, kMapWriteCombine; 0 for memory the CPU caches
};

struct PlatformDevice {
    PhysAddr phys;
    uint32_t size;
    IrqId irq;
    uint32_t kind;
    uint8_t mac[6] = {};
    uint16_t clock_khz = 0;
    bool (*media_present)() = nullptr;
    char compat[32] = {};
    uint32_t fdt_node = 0; // Devicetree node: structure block offset + 1, 0 without one
    uint32_t map_flags = kMapDevice; // of phys, as PlatformRegion::map_flags
    const PlatformRegion* regions = nullptr;
    uint32_t region_count = 0;
};

// Platform-normalized boot information passed from the pre-loaded HAL to the microkernel.
struct BootInfo {
    uint32_t abi_version;
    uint32_t word_bits;
    CpuId boot_cpu_id;
    uint32_t page_size;
    PhysAddr platform_blob;
    uint64_t timer_freq_hz;
    uint32_t counter_retry_mask = 0; // Low bits unreliable at a counter carry, zero for ordinary reads
    VirtAddr user_vbase;       // Base virtual address of per-process user window
    size_t   user_vsize;       // Size of per-process user virtual window
    const MemRegion* mem_regions;
    uint32_t mem_region_count;
    const BootModule* modules;
    uint32_t module_count;
    uint32_t cpu_count;        // CPU ids are 0..cpu_count - 1
    uint32_t cpu_features = 0; // common ISA features from firmware, when provided
    bool idle_ticks = false;   // the boot CPU needs its tick when idle, for polled devices or to keep the time
    uint32_t console_kind;     // abi::ConsoleDevKind
    uint32_t console_io_port;
    uint32_t console_irq;
    uint32_t reserved_pad;
    PhysAddr console_phys;
    PhysAddr blk_mmio_phys;    // Physical address of VirtIO-MMIO block device (or 0)
    PhysAddr net_mmio_phys;    // Physical address of VirtIO-MMIO net device (or 0)
    uint32_t blk_io_port;      // I/O BAR0 of VirtIO-PCI legacy block device (or 0)
    uint32_t net_io_port;      // I/O BAR0 of VirtIO-PCI legacy net device (or 0)
    uint32_t blk_irq;          // Hardware IRQ of VirtIO block device (or 0)
    uint32_t net_irq;          // Hardware IRQ of VirtIO net device (or 0)
    const char* arch_name;
    const char* platform_name;
    PhysAddr fb_phys = 0;      // Boot/firmware-initialized linear framebuffer PA (or 0)
    PhysAddr fb_uncached_phys = 0; // Optional uncached alias physical address of the same framebuffer
    uint64_t fb_dma = 0;       // Bus address for the platform GPU, 0 unless reserved and DMA-safe
    PhysAddr fb_spares = 0;    // Two reserved page-rounded frames with identity DMA addressing
    uint32_t fb_spare_bytes = 0; // Per frame, including any padding the GPU needs
    uint32_t fb_width = 0;
    uint32_t fb_height = 0;
    uint32_t fb_pitch = 0;     // Bytes per scanline
    PhysAddr vdso_pa = 0;      // Optional HAL-owned vDSO clock page PA (0 = kernel allocates for fixed counter)
    uint32_t fb_bpp = 0;       // Bits per pixel
    VirtAddr dev_vbase = 0;    // Per-process device-mapping VA window for PCI BARs / framebuffers
    size_t   dev_vsize = 0;    // (0 = none, the kernel then carves device mappings from the user window)
    PhysAddr pci_io_phys = 0;  // Memory window onto PCI I/O space (0 = port instructions or none)
    PhysAddr pci_mem_phys = 0; // CPU address of PCI memory address 0
    uint32_t call_frame = 0;   // bytes above its stack pointer that a called function may use, by the ABI
    uintptr_t phys_map_base = 0; // Kernel direct-map base for physical RAM (0 = identity, KSEG0 on mips64)
    PhysAddr acpi_lapic_base = 0;  // ACPI MADT Local APIC physical base (or 0)
    PhysAddr acpi_ioapic_base = 0; // ACPI MADT IOAPIC physical base (or 0)
    PhysAddr acpi_ecam_base = 0;   // ACPI MCFG PCIe ECAM physical base (or 0)
    uint32_t acpi_ecam_end_bus = 0;// ACPI MCFG PCIe ECAM end bus
    uint32_t acpi_ecam_start_bus = 0;// ACPI MCFG PCIe ECAM start bus
    uint32_t acpi_cpu_count = 0;   // ACPI MADT enabled CPU count
    PhysAddr acpi_hpet_base = 0;   // ACPI HPET physical base (or 0)
    uint64_t acpi_hpet_hz = 0;     // ACPI HPET main counter frequency in Hz (or 0)
    uint16_t acpi_pm1a_cnt = 0;    // ACPI FADT PM1a_CNT I/O port
    uint8_t  acpi_s5_typa = 0;     // AML-parsed DSDT _S5_ SLP_TYPa
    bool     acpi_s5_valid = false;// True if DSDT _S5_ package was parsed by AML interpreter
    uint32_t acpi_aml_nodes = 0;   // Number of AML namespace objects parsed in DSDT
    uint32_t acpi_prt_count = 0;   // Number of PCI _PRT routing entries parsed in DSDT
    uint64_t acpi_rsdp = 0;        // 0 without ACPI tables
    const char* cmdline = nullptr; // Bootloader kernel command line (or nullptr)
    uint32_t acpi_bsp_apic_id = 0; // BSP hardware Local APIC ID for MSI/IOAPIC routing
    const PlatformDevice* platform_devices = nullptr;
    uint32_t platform_device_count = 0;
    uint32_t console_flags = 0;
    PhysAddr dma_limit = 0; // If nonzero, usable pages below this address are reserved for uncached DMA.
    PhysAddr isa_dma_end = 0; // Usable pages below this address are kept for requests that name an address limit.
    PhysAddr uncached_ram_base = 0; // Base of optional uncached DRAM alias window
    uint64_t uncached_ram_size = 0; // Size of optional uncached DRAM alias window
};

// Topology of one CPU as decoded by the arch HAL (x86: CPUID/APIC ID, Linux-compatible ids).
struct CpuTopology {
    uint32_t hw_id;    // APIC ID / MPIDR / hart id
    uint32_t package;  // physical package id
    uint32_t die;      // physical die id
    uint32_t core;     // package-relative core id
    uint32_t thread;   // SMT thread within the core
    uint32_t node;     // vendor node within the package (AMD), else 0
    uint32_t valid;
};

enum class PmuOp : uint8_t { kNone, kStartLlc, kStart, kRead, kStopLlc, kStop };
struct PmuCounters {
    enum Index { kRefs, kMisses, kBranches, kMispredicts, kInstructions, kCycles, kRefCycles, kCount };
    uint64_t base[kCount], value[kCount];
    uint64_t mask, fixed_mask, added;
};

// Result of the optional hardware register ops below.
enum HwRegStatus : int32_t {
    kHwRegOk     = 0,
    kHwRegDenied = -1, // not on the HAL allow-list
    kHwRegFault  = -2, // the access faulted (x86 #GP) or returned a bus error
    kHwRegAbsent = -3, // the register space does not exist on this machine
    kHwRegBusy   = -4, // counter already in use
};

// A virtual machine and one of its CPUs, as the HAL knows them
struct Vm {};
struct Vcpu {};

// Microkernel callbacks invoked by the HAL on interrupts/syscalls/faults.
enum class DebugTrap : uint8_t { kBreakpoint, kStep };

struct KernelCallbacks {
    void (*on_timer_tick)();
    intptr_t (*on_syscall)(Word num, Word arg0, Word arg1, Word arg2);
    void (*on_user_fault)(Word cause, VirtAddr pc, VirtAddr fault_addr);
    // With pc of the saved context at the breakpoint instruction or after the step; false: a fault like any other.
    bool (*on_debug_trap)(DebugTrap kind);
    void (*on_ipi)(CpuId cpu_id);
    void (*on_irq)(IrqId irq);
    PhysAddr (*alloc_pt_page)() = nullptr;
    void (*free_pt_page)(PhysAddr pa) = nullptr;
    PhysAddr (*alloc_pt_block)(size_t pages) = nullptr; // a power of two, at a multiple of its size, not zeroed
    void (*free_pt_block)(PhysAddr pa, size_t pages) = nullptr;
    // Every other online CPU has called tlb_flush_cpu when this returns.
    void (*tlb_shootdown_all)() = nullptr;
};

// Address range the CPU forwards to the PCI root complex; raw holds the registers for the boot log.
struct PciHostWindow {
    uint64_t base;
    uint64_t limit; // inclusive
    uint32_t raw[3];
    bool     enabled;
};

// Limits for placing PCI windows; 0 = unknown.
struct PciHostInfo {
    uint32_t cpu_family;
    uint32_t cpu_model;
    uint32_t phys_bits;
    uint64_t ram_top_low;  // end of RAM below 4 GiB
    uint64_t ram_top_high; // end of RAM above 4 GiB
};

// What a device writes where to raise interrupt irq.
struct MsiRoute {
    uint64_t addr;
    uint32_t data;
    IrqId irq;
};

// A way for a CPU to sleep. latency_us is the time to wake up, residency_us the shortest sleep that saves power.
struct IdleState {
    char name[8];
    uint32_t latency_us;
    uint32_t residency_us;
    bool watches; // a write to the wake word ends it, not only an interrupt
};

using abi::IdleStateSpec;

enum class MemCacheType : uint8_t {
    kUncached     = 0,
    kWriteCombine = 1,
    kWriteThrough = 4,
    kWriteProtect = 5,
    kWriteBack    = 6,
};

struct IommuStatus {
    const char* kind = "none";
    uint32_t units = 0;
    bool active = false;
    uint32_t domains = 0;
    uint32_t events = 0;
    uint32_t last_event_code = 0;
    uint16_t last_event_bdf = 0;
    uint64_t last_event_addr = 0;
};

// Direct-call operations table exported by the same-privilege HAL.
struct HalOps {
    void (*console_putc)(char c);
    void (*console_write)(const char* str, size_t len);
    // Non-UART console outputs (VGA text, early framebuffer); kept fed while a user-space
    // console server owns the UART. Null when the console is serial only.
    void (*console_write_screen)(const char* str, size_t len);
    // Called when userspace maps the firmware framebuffer. Null for independent console surfaces.
    void (*console_release_screen)() = nullptr;
    uint64_t (*timer_now)();
    // What timer_now reads, and why not something better; can change while running, the time does not jump then.
    const char* (*clock_source)() = nullptr;
    // Optional UP vDSO TSC rescale: new_mhz==0 pauses vDSO TSC before a frequency change; >0 re-anchors & rescales.
    void (*clock_rescale)(uint32_t new_mhz, uint32_t nominal_mhz) = nullptr;
    void (*timer_set_next)(uint64_t deadline_ticks);
    uint64_t (*rtc_read_epoch)();
    void (*register_callbacks)(const KernelCallbacks* callbacks);
    bool (*irq_enable)(IrqId irq);

    // Per-process address space management.
    AspaceId (*aspace_create)();
    void (*aspace_destroy)(AspaceId aspace);
    bool (*aspace_map_page)(AspaceId aspace, VirtAddr va, PhysAddr pa, uint32_t flags);
    void (*aspace_switch)(AspaceId aspace);

    // Physical-memory byte copy (for ELF loading into non-active aspaces) & user-VA copy.
    void (*phys_write)(PhysAddr pa, const void* src, size_t len);
    void (*phys_zero)(PhysAddr pa, size_t len);
    // Makes all CPUs fetch the code now in memory; null where the hardware does that.
    void (*icache_sync)(PhysAddr pa, size_t len) = nullptr;
    // Writes back CPU data cache lines covering a physical range before a non-coherent device reads it.
    void (*cache_clean)(PhysAddr pa, size_t len) = nullptr;
    // Set where cache_clean reaches only the calling CPU's caches (x86 WBINVD): writes all of them back. The kernel runs
    // it on the other online CPUs after cache_clean (cache_wb_other_cpus).
    void (*cache_wb_cpu)() = nullptr;
    bool (*copy_from_user)(void* dst, VirtAddr src_user, size_t len);
    bool (*copy_to_user)(VirtAddr dst_user, const void* src, size_t len);

    // Task context & preemptive switching.
    void (*task_init_context)(TaskContext* ctx, VirtAddr entry, VirtAddr user_sp, Word arg0);
    Word (*ctx_get_retval)(const TaskContext* ctx);
    void (*ctx_set_retval)(TaskContext* ctx, Word value);
    // User thread pointer; also loaded when ctx is current on this CPU.
    void (*ctx_set_tls)(TaskContext* ctx, Word tls);
    Word (*ctx_get_tls)(const TaskContext* ctx);
    // State that stays in registers while a task is current (FPU, TLS): into ctx, or from a changed ctx. Optional.
    void (*ctx_store)(TaskContext* ctx) = nullptr;
    void (*ctx_load)(const TaskContext* ctx) = nullptr;
    // Saved user register idx (0..) for fault reports; false past the last one.
    bool (*ctx_reg)(const TaskContext* ctx, uint32_t idx, CtxReg& out);
    // Changes a saved register for a debugger, but no bits with effect on privileges; false for read-only ones.
    bool (*ctx_set_reg)(TaskContext* ctx, uint32_t idx, Word value);
    // The task traps after its next instruction; null where the CPU cannot do this.
    void (*ctx_set_step)(TaskContext* ctx, bool on) = nullptr;
    void (*task_grant_io)(TaskContext* ctx);
    // Single port ranges of an address space, for PCI I/O BARs; null where ports are memory windows.
    bool (*aspace_io_allow)(AspaceId aspace, uint32_t port, uint32_t len) = nullptr;
    void (*aspace_io_revoke)(AspaceId aspace, uint32_t port, uint32_t len) = nullptr;
    // Kernel accesses to chipset index/data ports; null without port instructions.
    uint8_t (*io_read8)(uint16_t port) = nullptr;
    void (*io_write8)(uint16_t port, uint8_t v) = nullptr;
    void (*task_set_current)(TaskContext* ctx, AspaceId aspace);
    void (*task_run_current)();

    // PCI configuration space access (optional; returns 0xFFFFFFFF if absent).
    // Offsets 0x100..0xFFF (PCIe extended space) are only reachable through ECAM.
    uint32_t (*pci_read32)(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset);
    void (*pci_write32)(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, uint32_t val);
    // Narrow config writes where the bus has them (x86); without them callers read-modify-write the dword.
    void (*pci_write16)(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, uint16_t val) = nullptr;
    void (*pci_write8)(uint8_t bus, uint8_t slot, uint8_t func, uint16_t offset, uint8_t val) = nullptr;
    // False where a config access would never complete (e.g. empty slots on the PLDA root complex).
    bool (*pci_addr_valid)(uint8_t bus, uint8_t slot) = nullptr;

    // Multi-kernel SMP & power.
    CpuId (*cpu_id)();
    // nullptr once the CPU is on its way to entry, else the reason why it is not.
    const char* (*cpu_start)(CpuId target_cpu, void (*entry)(CpuId cpu_id));
    void (*ipi_send)(CpuId target_cpu);
    void (*cpu_idle)();
    void (*halt)();
    void (*shutdown)();
    void (*reboot)() = nullptr;
    // Prepare a direct kernel handoff in three scratch pages. On execute, success never returns.
    bool (*kexec)(uint32_t entry, PhysAddr scratch, bool execute) = nullptr;
    // Secondary CPUs can be spinning on the kernel lock with IRQs masked.
    void (*reboot_poll)() = nullptr;
    bool (*aspace_query_page)(AspaceId aspace, VirtAddr va, PhysAddr* out_pa, uint32_t* out_flags) = nullptr;
    uint64_t (*rtc_unix_secs)() = nullptr;
    uint32_t (*pci_route_irq)(uint8_t bus, uint8_t slot, uint8_t func, uint8_t pin, uint8_t legacy_irq) = nullptr;
    // Interrupt number of an input of the interrupt controller, 0 when it has none; and how the input works.
    IrqId (*irq_of_line)(uint32_t line) = nullptr;
    void (*irq_set_mode)(IrqId irq, bool level, bool active_low) = nullptr;
    // Message signalled interrupts of a started CPU; false when it has none left.
    bool (*msi_alloc)(CpuId cpu, MsiRoute* out) = nullptr;
    void (*msi_free)(IrqId irq) = nullptr;
    // Kernel pointer to device registers, uncached; nullptr when they are out of reach. Before any address space exists,
    // or at any time where unmap_mmio is set; unmap_mmio returns once no CPU holds the mapping.
    void* (*map_mmio)(PhysAddr pa, size_t len) = nullptr;
    void (*unmap_mmio)(void* va, size_t len) = nullptr;
    // This CPU drops its translations of non-global pages; with unmap_mmio for the other CPUs.
    void (*tlb_flush_cpu)() = nullptr;
    // Wait once, servicing pending interrupts. Enter and return with IRQs masked.
    void (*wait_for_interrupt)();
    // Idle states, shallow ones first; false past the last one. Without them only wait_for_interrupt is used.
    bool (*idle_state)(uint32_t idx, IdleState* out) = nullptr;
    // Like wait_for_interrupt; returns at once when *wake is not 0.
    void (*idle_enter)(uint32_t idx, const volatile uint32_t* wake) = nullptr;
    bool (*idle_state_add)(const IdleStateSpec& spec) = nullptr;

    // Read-only hardware monitoring access; the arch HAL owns the allow-lists.
    // Decodes the topology of the calling CPU.
    bool (*cpu_topology)(CpuTopology* out) = nullptr;
    // Prints what the HAL found before the kernel log existed, in whole lines.
    void (*boot_report)(void (*put)(const char* s, size_t len)) = nullptr;
    // Reads a CPU register (x86: MSR) on the calling CPU; faults return kHwRegFault.
    int32_t (*cpu_reg_read)(uint32_t reg, uint64_t* out) = nullptr;
    // Writes one of the few registers that set the speed of the calling CPU.
    int32_t (*cpu_reg_write)(uint32_t reg, uint64_t value) = nullptr;
    // Kernel-only registers on the calling CPU, never for user requests (i386: the AMD K7 SYSCFG and IORRs).
    int32_t (*cpu_reg_kernel)(uint32_t reg, uint64_t* val, bool write) = nullptr;
    // Kernel-only performance monitoring on the calling CPU.
    int32_t (*pmu)(PmuOp op, PmuCounters& counters) = nullptr;
    // Reads a platform sideband register; space is interpreted by the arch HAL (x86: AMD SMN).
    int32_t (*sideband_read)(uint32_t space, uint32_t node, uint32_t addr, uint32_t* out) = nullptr;
    // Broadcast TLB invalidation for coprocessors sharing the CPU's ASID space (Apple AGX): asid 0xFFFF drops all,
    // else [va, va + bytes) of asid, all of it when bytes is 0.
    void (*coproc_tlbi)(uint32_t asid, uint64_t va, uint64_t bytes) = nullptr;
    // Host bridge address routing; pci_host_window returns false past the last slot.
    bool (*pci_host_info)(PciHostInfo* out) = nullptr;
    bool (*pci_host_window)(uint32_t idx, PciHostWindow* out) = nullptr;
    // Address ranges in use by RAM, firmware or fixed platform devices; false past the last one.
    bool (*pci_host_reserved)(uint32_t idx, uint64_t* base, uint64_t* limit) = nullptr;
    // Physical memory cacheability range registers (x86 MTRR / K6 UWCCR); returns slot handle >= 0 or < 0.
    int32_t (*mtrr_add)(PhysAddr base, uint64_t size, MemCacheType type) = nullptr;
    bool (*mtrr_del)(int32_t handle) = nullptr;

    // Optional IOMMU (AMD-Vi / VT-d) and hardware virtualization (AMD SVM).
    bool (*iommu_status)(IommuStatus* out) = nullptr;
    int32_t (*iommu_create_domain)() = nullptr;
    void (*iommu_destroy_domain)(int32_t dom_id) = nullptr;
    bool (*iommu_map_page)(int32_t dom_id, uint64_t iova, PhysAddr pa, bool writable) = nullptr;
    void (*iommu_unmap_page)(int32_t dom_id, uint64_t iova) = nullptr;
    bool (*iommu_attach_device)(int32_t dom_id, uint16_t bdf) = nullptr;
    bool (*iommu_detach_device)(uint16_t bdf) = nullptr;

    bool (*vm_query)(abi::VmCaps* out) = nullptr;
    Vm* (*vm_create)(uint32_t flags) = nullptr; // abi::kVmCreate*
    void (*vm_destroy)(Vm& vm) = nullptr; // and its vCPUs
    // Contiguous pages of the host, or with hpa 0 none. vCPUs that run meanwhile see the change after their next exit.
    bool (*vm_map)(Vm& vm, uint64_t gpa, PhysAddr hpa, size_t pages, bool writable) = nullptr;
    bool (*vm_set_descriptor)(Vm& vm, uint32_t index, uint64_t descriptor) = nullptr; // of the LDT
    bool (*vm_attach_pci)(Vm& vm, uint16_t bdf) = nullptr;
    Vcpu* (*vcpu_create)(Vm& vm) = nullptr;
    bool (*vcpu_get_regs)(Vcpu& vcpu, abi::VmRegs* out) = nullptr;
    bool (*vcpu_set_regs)(Vcpu& vcpu, const abi::VmRegs& in) = nullptr;
    // Called without the kernel lock and with interrupts off; false for an event the guest cannot take
    bool (*vcpu_run)(Vcpu& vcpu, abi::VmRun* run) = nullptr;
    // An interrupt controller of the guest in the kernel (abi::kVmCreateIrqChip, kVmSetIrq), with the kernel lock
    bool (*vm_irqchip)(Vm& vm, uint64_t a0, uint64_t a1, uint64_t a2) = nullptr;
    bool (*vm_set_irq)(Vm& vm, uint32_t vcpu, uint32_t irq, bool level) = nullptr;
    // After kVmExitHlt: true if the vCPU has no interrupt to take. Its thread then waits until vm_wake names the
    // vCPU or the time `until` of timer_now() (0: none).
    bool (*vcpu_wait)(Vcpu& vcpu, uint64_t* until) = nullptr;
    // After vm_set_irq and each vcpu_run, until it returns 0: the number + 1 of a vCPU whose thread goes on
    uint32_t (*vm_wake)(Vm& vm) = nullptr;

    // kDevMapPlatformCall for the driver of dev; data holds call.data_len bytes, copied back after the call.
    // Refuses by default: kErrNotImpl for kinds without ops. Each kind's ops are an allowlist that checks its
    // arguments, numbered and laid out in an include/abi header shared with the driver (abi/sony_rsx.h).
    // Runs under g_kern_lock: no op may block or wait.
    int32_t (*platform_call)(const PlatformDevice& dev, abi::PlatformCall& call, void* data) = nullptr;

    // 64 bits of the CPU's true random number generator; false when it has none or it fails.
    bool (*random)(uint64_t* out) = nullptr;
};

using abi::civil_to_unix;

} // namespace hal

extern "C" [[noreturn]] void kern_main(const hal::HalOps& ops,
                                          const hal::BootInfo& boot);
