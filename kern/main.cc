// Microkernel core: IoRing dispatcher, IPC, capabilities, VMM, and scheduler
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/pci.h"
#include "abi/ring.h"
#include "abi/syscall.h"
#include "elf.h"
#include "hal/hal.h"
#include "pmm.h"
#include "string.h"

namespace {

const hal::HalOps* g_hal = nullptr;
const hal::BootInfo* g_boot = nullptr;
kern::Pmm g_pmm;
uint64_t g_tick_interval = 0;
volatile uint64_t g_timer_ticks = 0;
uint64_t g_rtc_base_secs = 0;

constexpr size_t kMaxShmObjects = 64;
constexpr size_t kMaxShmPagesPerObj = 16;
constexpr uint64_t kShmAllowCore1 = 1ULL << 63;
constexpr uint32_t kReqOwnerCore1 = 0xFFFFFFFEu;
constexpr uint32_t kReqOwnerAny   = 0xFFFFFFFFu;
hal::PhysAddr g_shm_pages[kMaxShmObjects];
hal::PhysAddr g_shm_extra_pages[kMaxShmObjects][kMaxShmPagesPerObj];
uint8_t g_shm_page_counts[kMaxShmObjects];
uint32_t g_shm_refs[kMaxShmObjects];
uint32_t g_shm_owner[kMaxShmObjects];
uint64_t g_shm_allowed_mask[kMaxShmObjects];
uint32_t g_shm_count = 0;
uint32_t g_zero_copy_writes = 0;

constexpr size_t kMaxDelegatedIrqs = 128;
volatile uint32_t g_irq_pending_mask[kMaxDelegatedIrqs];
uint32_t g_irq_owner[kMaxDelegatedIrqs];

// Lock-free SPSC inter-core message ring for multi-kernel SMP messaging.
struct InterCoreMsg {
    uint32_t kind;
    uint32_t from_cpu;
    uint32_t payload;
    uint32_t reserved;
};

struct alignas(64) InterCoreRing {
    uint32_t head;
    uint32_t tail;
    InterCoreMsg slots[8];

    bool push(const InterCoreMsg& msg) {
        const uint32_t t = tail, h = abi::atomic_load_acq(&head);
        if (t - h >= 8) {
            return false;
        }
        slots[t & 7] = msg;
        abi::atomic_store_rel(&tail, t + 1);
        return true;
    }

    bool pop(InterCoreMsg& out) {
        const uint32_t h = head, t = abi::atomic_load_acq(&tail);
        if (h == t) {
            return false;
        }
        out = slots[h & 7];
        abi::atomic_store_rel(&head, h + 1);
        return true;
    }
};

struct alignas(64) CrossCoreIpcRing {
    uint32_t head;
    uint32_t tail;
    abi::IpcMsg slots[8];

    bool push(const abi::IpcMsg& msg) {
        const uint32_t t = tail, h = abi::atomic_load_acq(&head);
        if (t - h >= 8) {
            return false;
        }
        slots[t & 7] = msg;
        abi::atomic_store_rel(&tail, t + 1);
        return true;
    }

    bool pop(abi::IpcMsg& out) {
        const uint32_t h = head, t = abi::atomic_load_acq(&tail);
        if (h == t) {
            return false;
        }
        out = slots[h & 7];
        abi::atomic_store_rel(&head, h + 1);
        return true;
    }
};

InterCoreRing g_ic_to_core1;
InterCoreRing g_ic_to_core0;
CrossCoreIpcRing g_xcore_to_core1;
char g_xcore_mount_path[32];
uint32_t g_xcore_mount_len = 0;
uint32_t g_xcore_mount_ready = 0;
uint32_t g_xcore_ipc_replies = 0;
uint32_t g_c0_remote_reply_seq = 0;
uint32_t g_c0_remote_reply_val = 0;
uint32_t g_core1_online = 0;
hal::CpuId g_sec_cpu_id = 1;
uint32_t g_core1_ipi_count = 0;
uint32_t g_core1_remote_reads = 0;
uint32_t g_core1_task_ready = 0;
uint32_t g_core1_u_done = 0;
uint32_t g_core1_u_syscalls = 0;

// Lock-free per-core PMM free-page cache for Core 1 (zero contention with Core 0 g_pmm).
struct CorePmmCache {
    static constexpr size_t kCap = 16;
    hal::PhysAddr pages[kCap];
    size_t count;

    hal::PhysAddr alloc_page() {
        if (count == 0) return 0;
        return pages[--count];
    }
    bool free_page(hal::PhysAddr pa) {
        if (pa == 0 || count >= kCap) return false;
        pages[count++] = pa;
        return true;
    }
};

CorePmmCache g_c1_pmm{};
struct RemoteExitRecord {
    bool valid;
    uint32_t tid;
    uint32_t exit_code;
    hal::AspaceId aspace;
    hal::PhysAddr pages[16];
    size_t page_count;
};
RemoteExitRecord g_c1_remote_rec{};

constexpr size_t kKlogCap = 2048;
char g_klog[kKlogCap];
size_t g_klog_head = 0;
size_t g_klog_len = 0;

void klog_putc(char c) {
    if (g_klog_len < kKlogCap) {
        g_klog[(g_klog_head + g_klog_len) % kKlogCap] = c;
        ++g_klog_len;
    } else {
        g_klog[g_klog_head] = c;
        g_klog_head = (g_klog_head + 1) % kKlogCap;
    }
}

void kwrite(const char* s) {
    size_t len = 0;
    while (s[len] != '\0') {
        klog_putc(s[len]);
        ++len;
    }
    g_hal->console_write(s, len);
}

void kwrite_uint(uint64_t value) {
    char buf[21];
    size_t i = 0;
    if (value == 0) {
        klog_putc('0');
        g_hal->console_putc('0');
        return;
    }
    while (value > 0) {
        uint32_t rem = 0;
        value = abi::divmod_u64_u32(value, 10, &rem);
        buf[i++] = static_cast<char>('0' + rem);
    }
    while (i > 0) {
        const char ch = buf[--i];
        klog_putc(ch);
        g_hal->console_putc(ch);
    }
}

void kwrite_hex(uint64_t value) {
    static constexpr char kHex[] = "0123456789abcdef";
    kwrite("0x");
    bool started = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint8_t nibble = static_cast<uint8_t>((value >> shift) & 0xf);
        if (nibble != 0 || started || shift == 0) {
            g_hal->console_putc(kHex[nibble]);
            started = true;
        }
    }
}

const hal::BootModule* find_module(const hal::BootInfo& boot, const char* name);

bool str_eq(const char* a, size_t a_len, const char* b) {
    size_t i = 0;
    while (i < a_len && b[i] != '\0') {
        if (a[i] != b[i]) {
            return false;
        }
        ++i;
    }
    return i == a_len && b[i] == '\0';
}

bool str_starts_with(const char* s, size_t s_len, const char* prefix) {
    size_t i = 0;
    while (prefix[i] != '\0') {
        if (i >= s_len || s[i] != prefix[i]) return false;
        ++i;
    }
    return true;
}

constexpr uint64_t kIpcReplyTimeoutTicks = 500u; // 5 seconds at 100 Hz

// Capability bits enforced by the microkernel (exported in abi::CapBits).
constexpr uint32_t kCapConsole = abi::kCapConsole;
constexpr uint32_t kCapServer  = abi::kCapServer;
constexpr uint32_t kCapBlk     = abi::kCapBlk;
constexpr uint32_t kCapNet     = abi::kCapNet;
constexpr uint32_t kCapSpawn   = abi::kCapSpawn;
constexpr uint32_t kCapBind    = abi::kCapBind;
constexpr uint32_t kCapSuper   = abi::kCapSuper;

// Per-task Plan 9-style file descriptor table.
enum class FdKind : uint8_t {
    kNone      = 0,
    kService   = 1, // Bound to a user-space server endpoint
    kTicks     = 2,
    kRemote    = 3, // Cross-core multi-kernel service on Core 1
    kProcPs    = 4, // Virtual /proc/ps task table
    kPipeRead   = 5, // Anonymous IPC pipe read end
    kPipeWrite  = 6, // Anonymous IPC pipe write end
    kProcArgs   = 7, // Virtual /proc/args (Plan 9 argv)
    kProcMounts = 8, // Virtual /proc/mounts (active Plan 9 service namespace)
    kBootElf    = 9, // Virtual /boot/hello (read-only raw ELF image for dynamic exec)
    kDevBus     = 10,// Virtual /dev/bus (normalized PCI / VirtIO-MMIO / UART device registry)
    kDevTime    = 11,// Virtual /dev/time (monotonic uptime in ms + timer ticks)
    kProcStatus = 12,// Virtual /proc/<pid>/status (per-process state, core, pages, caps)
    kVfsDir      = 13,// Virtual directory listing (/proc, /proc/<pid>, /dev, /net, /tmp, /etc, /boot)
    kProcCwd     = 14,// Virtual /proc/cwd (per-process working directory)
    kProcMeminfo = 15,// Virtual /proc/meminfo (PMM, SHM, Core 1 cache, active task counts)
    kProcFds     = 16,// Virtual /proc/<pid>/fds (open file descriptor table)
    kProcTop     = 17,// Virtual /proc/top (per-task CPU ticks, switches, pages, fds)
    kProcEnv     = 18,// Virtual /proc/env (per-task inherited environment KEY=VAL)
    kDevKlog     = 19,// Virtual /dev/klog (kernel ring buffer log)
    kDevRtc      = 20,// Virtual /dev/rtc (platform wall-clock RTC)
    kSocket      = 21,// Bidirectional local stream socket (service_idx=in_pipe, server_fid=out_pipe)
    kDevUrandom  = 22,// Virtual /dev/urandom (kernel xoshiro256** CSPRNG)
    kDevPci      = 23,// Virtual /dev/pci (platform-independent PCI bus enumeration)
    kDevAcpi     = 24,// Virtual /dev/acpi (ACPI MADT/IOAPIC/MCFG ECAM hardware summary)
    kDevNull     = 25,// Virtual /dev/null (discards writes, EOF on read)
    kDevZero     = 26,// Virtual /dev/zero (zero-filled reads, discards writes)
    kProcUptime  = 27,// Virtual /proc/uptime (uptime in seconds, ms, and ticks)
    kProcCpuinfo = 28,// Virtual /proc/cpuinfo (arch, platform, CPUs, page_size, acpi)
    kDevPower    = 29,// Virtual /dev/power (write "poweroff" or "reboot")
    kProcRtc     = 30,// Virtual /proc/rtc (read/write Unix epoch wall-clock seconds)
    kProcCmdline = 31,// Virtual /proc/cmdline (bootloader kernel command line)
};

struct PciDevice {
    uint8_t  bus;
    uint8_t  slot;
    uint8_t  func;
    uint8_t  irq;
    uint16_t vendor;
    uint16_t device;
    uint16_t subsys_vendor;
    uint16_t subsys_device;
    uint16_t cmd;
    uint8_t  cls;
    uint8_t  sub;
    uint8_t  prog_if;
    uint8_t  rev;
    uint8_t  caps_ptr;
    uint8_t  msi_cap;
    uint8_t  msix_cap;
    uint8_t  bar0_is_io;
    uint8_t  hdr_type;
    uint32_t bar0;
    uint64_t bar0_addr;
    uint32_t bar0_size;
    uint32_t bar_sizes[6];
    uint64_t bar1_addr;
    uint64_t bar2_addr;
    uint64_t bar4_addr;
    uint64_t bar5_addr;
    uint32_t owner_pid;
    abi::VirtioPciCaps virtio;
    char     driver[24];
};

constexpr size_t kMaxPciDevices = 48;
PciDevice g_pci_devs[kMaxPciDevices];
size_t g_pci_dev_count = 0;

void enumerate_pci_bus_num(uint8_t bus) {
    if (!g_hal || !g_hal->pci_read32) return;
    for (uint8_t slot = 0; slot < 32 && g_pci_dev_count < kMaxPciDevices; ++slot) {
        const uint32_t id0 = g_hal->pci_read32(bus, slot, 0, abi::kPciRegVendorId);
        const uint16_t v0 = static_cast<uint16_t>(id0 & 0xFFFFu);
        if (v0 == 0xFFFFu || v0 == 0x0000u) continue;
        const uint8_t hdr0 = static_cast<uint8_t>((g_hal->pci_read32(bus, slot, 0, abi::kPciRegHeaderType) >> 16) & 0xFFu);
        const uint8_t max_func = ((hdr0 & 0x80u) != 0) ? 8u : 1u;
        for (uint8_t func = 0; func < max_func && g_pci_dev_count < kMaxPciDevices; ++func) {
            const uint32_t id = (func == 0) ? id0 : g_hal->pci_read32(bus, slot, func, abi::kPciRegVendorId);
            const uint16_t vend = static_cast<uint16_t>(id & 0xFFFFu);
            if (vend == 0xFFFFu || vend == 0x0000u) continue;
            const uint32_t cmd_sts = g_hal->pci_read32(bus, slot, func, abi::kPciRegCommand);
            const uint32_t cls_reg = g_hal->pci_read32(bus, slot, func, abi::kPciRegClassRev);
            const uint8_t hdr_type = static_cast<uint8_t>(
                (g_hal->pci_read32(bus, slot, func, abi::kPciRegHeaderType) >> 16) & 0x7Fu);
            const uint32_t bar0 = g_hal->pci_read32(bus, slot, func, abi::kPciRegBar0);
            const uint32_t irq_reg = g_hal->pci_read32(bus, slot, func, abi::kPciRegIrq);
            const uint32_t subsys = (hdr_type == 0)
                ? g_hal->pci_read32(bus, slot, func, abi::kPciRegSubsys) : 0u;
            const uint8_t caps_ptr = (((cmd_sts >> 16) & abi::kPciStsCapList) != 0)
                ? static_cast<uint8_t>(g_hal->pci_read32(bus, slot, func, abi::kPciRegCapPtr) & 0xFCu) : 0u;

            const uint8_t bar0_is_io = static_cast<uint8_t>(bar0 & 1u);
            const bool bar0_is_64 = (!bar0_is_io && (bar0 & 0x6u) == 0x4u);
            uint64_t bar0_addr = bar0_is_io ? static_cast<uint64_t>(bar0 & ~0x3u) : static_cast<uint64_t>(bar0 & ~0xFu);
            if (bar0_is_64 && hdr_type == 0) {
                const uint32_t bar1_hi = g_hal->pci_read32(bus, slot, func, abi::kPciRegBar1);
                bar0_addr |= (static_cast<uint64_t>(bar1_hi) << 32);
            }
            uint32_t bar0_size = 0;
            uint32_t eff_bar0 = bar0;
            uint16_t eff_cmd = static_cast<uint16_t>(cmd_sts & 0xFFFFu);
            if (hdr_type == 0 && bar0 != 0xFFFFFFFFu && g_hal->pci_write32) {
                const uint32_t saved_cmd = cmd_sts & 0xFFFFu;
                g_hal->pci_write32(bus, slot, func, abi::kPciRegCommand,
                                   saved_cmd & ~static_cast<uint32_t>(abi::kPciCmdIoSpace | abi::kPciCmdMemSpace));
                g_hal->pci_write32(bus, slot, func, abi::kPciRegBar0, 0xFFFFFFFFu);
                const uint32_t mask = g_hal->pci_read32(bus, slot, func, abi::kPciRegBar0);
                g_hal->pci_write32(bus, slot, func, abi::kPciRegBar0, bar0);
                g_hal->pci_write32(bus, slot, func, abi::kPciRegCommand, saved_cmd);
                if (bar0_is_io) {
                    const uint32_t m = mask & ~0x3u;
                    if (m != 0u && m != 0xFFFFFFFCu) bar0_size = (~m + 1u) & 0xFFFFu;
                } else {
                    const uint32_t m = mask & ~0xFu;
                    if (m != 0u && m != 0xFFFFFFF0u) bar0_size = ~m + 1u;
                }
            }
            // If firmware left an MMIO BAR0 unassigned (addr == 0, size > 0), assign from PCIe MMIO window
            static uint64_t g_pci_mmio_next = 0xE0000000ULL;
            if (!bar0_is_io && bar0_addr == 0 && bar0_size > 0 && bar0_size <= 0x01000000u && g_hal->pci_write32) {
                const uint64_t align = static_cast<uint64_t>(bar0_size);
                const uint64_t assigned = (g_pci_mmio_next + align - 1u) & ~(align - 1u);
                if (assigned + align <= 0xF0000000ULL) {
                    g_pci_mmio_next = assigned + align;
                    eff_bar0 = static_cast<uint32_t>(assigned) | (bar0 & 0xFu);
                    g_hal->pci_write32(bus, slot, func, abi::kPciRegBar0, eff_bar0);
                    if (bar0_is_64) g_hal->pci_write32(bus, slot, func, abi::kPciRegBar1, static_cast<uint32_t>(assigned >> 32));
                    eff_cmd = static_cast<uint16_t>(eff_cmd | abi::kPciCmdMemSpace | abi::kPciCmdBusMaster);
                    g_hal->pci_write32(bus, slot, func, abi::kPciRegCommand, eff_cmd);
                    bar0_addr = assigned;
                }
            }

            PciDevice& d = g_pci_devs[g_pci_dev_count++];
            d = PciDevice{};
            d.bus           = bus;
            d.slot          = slot;
            d.func          = func;
            const uint8_t legacy_irq = static_cast<uint8_t>(irq_reg & 0xFFu);
            const uint8_t int_pin    = static_cast<uint8_t>((irq_reg >> 8) & 0xFFu);
            uint32_t routed_irq = legacy_irq;
            if (g_hal->pci_route_irq) {
                routed_irq = g_hal->pci_route_irq(bus, slot, func, int_pin, legacy_irq);
            }
            d.irq           = static_cast<uint8_t>(routed_irq & 0xFFu);
            d.vendor        = vend;
            d.device        = static_cast<uint16_t>((id >> 16) & 0xFFFFu);
            d.subsys_vendor = static_cast<uint16_t>(subsys & 0xFFFFu);
            d.subsys_device = static_cast<uint16_t>((subsys >> 16) & 0xFFFFu);
            d.cmd           = eff_cmd;
            d.cls           = static_cast<uint8_t>((cls_reg >> 24) & 0xFFu);
            d.sub           = static_cast<uint8_t>((cls_reg >> 16) & 0xFFu);
            d.prog_if       = static_cast<uint8_t>((cls_reg >> 8) & 0xFFu);
            d.rev           = static_cast<uint8_t>(cls_reg & 0xFFu);
            d.caps_ptr      = caps_ptr;
            d.bar0_is_io    = bar0_is_io;
            d.hdr_type      = hdr_type;
            d.bar0          = eff_bar0;
            d.bar0_addr     = bar0_addr;
            d.bar0_size     = bar0_size;
            d.bar_sizes[0]  = bar0_size;
            if (hdr_type == 0 && g_hal->pci_write32) {
                const uint32_t saved_cmd = eff_cmd;
                g_hal->pci_write32(bus, slot, func, abi::kPciRegCommand,
                                   saved_cmd & ~static_cast<uint32_t>(abi::kPciCmdIoSpace | abi::kPciCmdMemSpace));
                for (uint8_t bi = bar0_is_64 ? 2u : 1u; bi < 6u; ++bi) {
                    const uint8_t reg = static_cast<uint8_t>(abi::kPciRegBar0 + bi * 4u);
                    const uint32_t orig = g_hal->pci_read32(bus, slot, func, reg);
                    if (orig == 0xFFFFFFFFu) continue;
                    const bool is_io = (orig & 1u) != 0u;
                    const bool is_64 = (!is_io && (orig & 0x6u) == 0x4u);
                    g_hal->pci_write32(bus, slot, func, reg, 0xFFFFFFFFu);
                    const uint32_t mask = g_hal->pci_read32(bus, slot, func, reg);
                    g_hal->pci_write32(bus, slot, func, reg, orig);
                    if (is_io) {
                        const uint32_t m = mask & ~0x3u;
                        if (m != 0u && m != 0xFFFFFFFCu) d.bar_sizes[bi] = (~m + 1u) & 0xFFFFu;
                    } else {
                        const uint32_t m = mask & ~0xFu;
                        if (m != 0u && m != 0xFFFFFFF0u) d.bar_sizes[bi] = ~m + 1u;
                    }
                    if (is_64) ++bi;
                }
                g_hal->pci_write32(bus, slot, func, abi::kPciRegCommand, saved_cmd);
            }
            auto read_mem_bar = [&](uint8_t reg) -> uint64_t {
                if (hdr_type != 0) return 0ull;
                const uint32_t lo = g_hal->pci_read32(bus, slot, func, reg);
                if ((lo & 1u) != 0u) return static_cast<uint64_t>(lo & ~0x3u);
                uint64_t addr = static_cast<uint64_t>(lo & ~0xFu);
                if ((lo & 0x6u) == 0x4u && reg <= 0x20u) {
                    const uint32_t hi = g_hal->pci_read32(bus, slot, func, static_cast<uint8_t>(reg + 4u));
                    addr |= (static_cast<uint64_t>(hi) << 32);
                }
                return addr;
            };
            d.bar1_addr     = read_mem_bar(0x14);
            d.bar2_addr     = read_mem_bar(0x18);
            d.bar4_addr     = read_mem_bar(0x20);
            d.bar5_addr     = read_mem_bar(0x24);
            d.owner_pid     = 0;
            d.msi_cap       = 0;
            d.msix_cap      = 0;
            d.virtio        = abi::VirtioPciCaps{};
            d.driver[0]     = '\0';

            // Parse PCI capability list (MSI 0x05, MSI-X 0x11, and VirtIO-PCI Modern 0x09).
            if (caps_ptr != 0) {
                uint8_t cp = caps_ptr;
                for (int hops = 0; hops < 24 && cp >= 0x40u; ++hops) {
                    const uint32_t w0 = g_hal->pci_read32(bus, slot, func, cp);
                    const uint8_t cap_id = static_cast<uint8_t>(w0 & 0xFFu);
                    const uint8_t next   = static_cast<uint8_t>((w0 >> 8) & 0xFCu);
                    const uint8_t cfg_ty = static_cast<uint8_t>((w0 >> 24) & 0xFFu);
                    if (cap_id == abi::kPciCapIdMsi) {
                        d.msi_cap = cp;
#if defined(__x86_64__)
                        if (g_hal->pci_write32 && vend != abi::kPciVendVirtio && d.irq > 0 && d.irq < 16u && cp <= 0xF0u) {
                            const uint32_t mc = (w0 >> 16) & 0xFFFFu;
                            const bool is64 = (mc & (1u << 7)) != 0;
                            g_hal->pci_write32(bus, slot, func, static_cast<uint8_t>(cp + 4u), 0xFEE00000u);
                            if (is64) {
                                g_hal->pci_write32(bus, slot, func, static_cast<uint8_t>(cp + 8u), 0u);
                                g_hal->pci_write32(bus, slot, func, static_cast<uint8_t>(cp + 12u), 0x20u + d.irq);
                            } else {
                                g_hal->pci_write32(bus, slot, func, static_cast<uint8_t>(cp + 8u), 0x20u + d.irq);
                            }
                            g_hal->pci_write32(bus, slot, func, cp, (w0 & 0xFFFFu) | ((mc | 1u) << 16));
                        }
#endif
                    } else if (cap_id == abi::kPciCapIdMsix) {
                        d.msix_cap = cp;
#if defined(__x86_64__)
                        if (g_hal->pci_write32 && vend != abi::kPciVendVirtio && d.irq > 0 && d.irq < 16u && cp <= 0xF0u) {
                            const uint32_t tbl = g_hal->pci_read32(bus, slot, func, static_cast<uint8_t>(cp + 4u));
                            const uint8_t bir = static_cast<uint8_t>(tbl & 0x7u);
                            const uint32_t toff = tbl & ~0x7u;
                            const uint64_t bar_pa = (bir == 0) ? d.bar0_addr
                                                  : (bir == 1) ? d.bar1_addr
                                                  : (bir == 2) ? d.bar2_addr
                                                  : (bir == 4) ? d.bar4_addr
                                                  : (bir == 5) ? d.bar5_addr : 0ULL;
                            if (bar_pa != 0 && bar_pa < 0x100000000ULL && toff < 0x100000u) {
                                auto* ent = reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(bar_pa + toff));
                                ent[0] = 0xFEE00000u;           // LAPIC MSI-X addr lo
                                ent[1] = 0u;                    // LAPIC MSI-X addr hi
                                ent[2] = 0x20u + d.irq;         // Vector (matches x86_64 IDT 0x20+irq)
                                ent[3] = 0u;                    // Unmask vector 0
                                const uint32_t mc = ((w0 >> 16) & 0xFFFFu) & ~(1u << 14);
                                g_hal->pci_write32(bus, slot, func, cp, (w0 & 0xFFFFu) | ((mc | (1u << 15)) << 16));
                            }
                        }
#endif
                    } else if (vend == abi::kPciVendVirtio && cap_id == abi::kPciCapIdVendor) {
                        const uint32_t w1 = g_hal->pci_read32(bus, slot, func, static_cast<uint8_t>(cp + 4));
                        const uint8_t bar = static_cast<uint8_t>(w1 & 0xFFu);
                        const uint32_t off = g_hal->pci_read32(bus, slot, func, static_cast<uint8_t>(cp + 8));
                        if (cfg_ty == abi::kVirtioPciCapCommonCfg) {
                            d.virtio.bar_idx = bar;
                            d.virtio.common_off = off;
                            d.virtio.valid = 1;
                        } else if (cfg_ty == abi::kVirtioPciCapNotifyCfg) {
                            d.virtio.notify_off = off;
                            d.virtio.notify_mult = g_hal->pci_read32(bus, slot, func, static_cast<uint8_t>(cp + 16));
                        } else if (cfg_ty == abi::kVirtioPciCapIsrCfg) {
                            d.virtio.isr_off = off;
                        } else if (cfg_ty == abi::kVirtioPciCapDeviceCfg) {
                            d.virtio.dev_off = off;
                        }
                    }
                    if (next == 0 || next == cp) break;
                    cp = next;
                }
            }

            // Recurse into PCI-to-PCI / PCIe Root Port bridges (Header Type 1, class 06:04).
            if (hdr_type == 1 && d.cls == 0x06u && d.sub == 0x04u) {
                const uint8_t sec_bus = static_cast<uint8_t>((g_hal->pci_read32(bus, slot, func, 0x18) >> 8) & 0xFFu);
                if (sec_bus > bus) {
                    enumerate_pci_bus_num(sec_bus);
                }
            }
        }
    }
}

void enumerate_pci_bus() {
    g_pci_dev_count = 0;
    enumerate_pci_bus_num(0);
}

struct FdEntry {
    FdKind kind;
    uint8_t service_idx;
    uint32_t flags;
    uint32_t server_fid;
};

enum class TaskState : uint8_t {
    kUnused   = 0,
    kRunnable = 1,
    kExited   = 2,
    kBlocked  = 3,
    kStopped  = 4,
};

constexpr size_t kMaxFds = 16;
constexpr size_t kMaxTasks = 32;
#if __SIZEOF_POINTER__ == 8 || defined(__i386__)
constexpr size_t kMaxTaskPages = 384;
#else
constexpr size_t kMaxTaskPages = 256;
#endif
constexpr uint8_t kPageFlagLazy   = 1u << 5;
constexpr uint8_t kPageFlagShared = 1u << 6;
constexpr uint8_t kPageFlagCow    = 1u << 7;
static uint32_t g_cow_faults = 0;
static uint32_t g_demand_faults = 0;
static uint32_t g_pt_pages_alloc = 0;

constexpr size_t kMaxVmasPerTask = 32;
enum class VmaKind : uint8_t { kFree = 0, kAnon = 1, kFile = 2 };
struct Vma {
    VmaKind       kind;
    uint8_t       flags;     // hal::kMapRead/Write/Exec | kPageFlagLazy | kPageFlagShared | kPageFlagCow
    uint8_t       has_guard; // 1 = unmapped guard page at [end, end + page_sz)
    uint8_t       svc_fd;    // open VFS service fd for kFile (0xFF = boot module / none)
    uint32_t      file_off;  // byte offset into backing file / boot module
    uint32_t      mod_idx;   // g_boot->modules index (for boot module kFile, 0xFFFFFFFF otherwise)
    hal::VirtAddr start;     // inclusive page-aligned VA
    hal::VirtAddr end;       // exclusive page-aligned VA
};
static uint32_t g_stack_grows = 0;
constexpr size_t kMaxServices = 48;
constexpr size_t kMaxBinds = 8;
constexpr size_t kMaxTaskBinds = 8;
constexpr size_t kServiceQueueCap = 16;
constexpr size_t kMaxPipes = 32;
constexpr size_t kPipeBufCap = 256;

struct Pipe {
    bool active;
    uint32_t read_open;
    uint32_t write_open;
    uint32_t head;
    uint32_t tail;
    uint32_t passed_shm;
    uint8_t buf[kPipeBufCap];
};

struct NamespaceBind {
    bool active;
    char alias[32];
    size_t alias_len;
    char target[32];
    size_t target_len;
};

struct ServiceEndpoint {
    bool active;
    bool is_prefix;
    bool supports_batch;
    uint32_t remote_cpu;
    char path[32];
    size_t path_len;
    uint32_t owner_task_idx;
    uint32_t last_client_slot;
    abi::IpcMsg queue[kServiceQueueCap];
    uint32_t head;
    uint32_t tail;
};

bool service_is_streaming(const ServiceEndpoint& svc) {
    return str_eq(svc.path, svc.path_len, "/dev/cons") ||
           str_starts_with(svc.path, svc.path_len, "/dev/tty") ||
           str_starts_with(svc.path, svc.path_len, "/dev/hid") ||
           str_starts_with(svc.path, svc.path_len, "/dev/pty") ||
           str_eq(svc.path, svc.path_len, "/net") ||
           str_starts_with(svc.path, svc.path_len, "/net/");
}

struct Task {
    hal::TaskContext ctx;
    hal::AspaceId aspace;
    FdEntry fds[kMaxFds];
    NamespaceBind binds[kMaxTaskBinds];
    bool private_ns;
    uint8_t hidden_ns_count;
    char hidden_ns[4][32];
    uint8_t hidden_ns_len[4];
    hal::PhysAddr owned_pages[kMaxTaskPages];
    hal::VirtAddr owned_vas[kMaxTaskPages];
    uint8_t owned_flags[kMaxTaskPages];
    size_t owned_page_count;
    hal::VirtAddr pinned_ring_va;
    abi::IoRing* pinned_ring_ptr;
    char name[16];
    char args[abi::kSpawnArgBytes];
    bool reserve_stdio;
    size_t args_len;
    char env[192];
    size_t env_len;
    char cwd[64];
    size_t cwd_len;
    uint32_t id;
    uint32_t parent_tid;
    uint32_t caps;
    uint16_t uid;
    uint16_t gid;
    uint32_t exit_code;
    int32_t blocked_svc_idx;
    uint32_t blocked_req_id;
    uint32_t blocked_req_owner;
    int32_t blocked_wait_tid;
    int32_t blocked_irq;
    int32_t blocked_pipe_idx;
    uint8_t blocked_pipe_dir; // 1 = read, 2 = write
    bool blocked_needs_reply;
    uint64_t blocked_deadline_ticks;
    bool blocked_xcore;
    bool pending_ipc_done;
    int32_t pending_ipc_status;
    uint8_t pending_ipc_svc;
    uint8_t pending_ipc_op;
    uint32_t pending_open_flags;
    int32_t chain_fd_plus1;
    int32_t chain_err;
    bool chain_failed;
    static constexpr size_t kMaxIpcBatch = 8;
    uint32_t batch_req_ids[kMaxIpcBatch];
    int32_t batch_results[kMaxIpcBatch];
    uint8_t batch_count;
    uint8_t batch_done;
    bool batch_ready;
    hal::VirtAddr heap_next;
    hal::VirtAddr mmap_next;
    Vma vmas[kMaxVmasPerTask];
    uint64_t sleep_until_tick;
    uint64_t alarm_tick;
    hal::VirtAddr sig_handlers[32];
    hal::VirtAddr sig_stack_top;
    uint32_t pending_sig_mask;
    bool in_signal;
    hal::TaskContext saved_sig_ctx;
    uint64_t shm_mask;
    uint64_t shm_owned_mask;
    hal::VirtAddr shm_vas[kMaxShmObjects];
    uint8_t shm_map_pages[kMaxShmObjects];
    uint32_t cpu_ticks;
    uint32_t switches;
    int8_t nice;
    uint8_t time_slice;
    uint8_t cpu_affinity;
    hal::VirtAddr blocked_futex_va;
    bool is_server;
    bool is_thread;
    TaskState state;
};

constexpr size_t kMaxCore1Tasks = 4;
constexpr size_t kMaxCore1Services = 4;

// Shared-nothing local kernel state owned exclusively by Core 1.
struct alignas(64) Core1State {
    Task tasks[kMaxCore1Tasks];
    ServiceEndpoint services[kMaxCore1Services];
    size_t task_count;
    size_t current_idx;
    uint32_t switches;
    uint32_t timer_ticks;
    uint32_t ipc_replies;
};

Task g_tasks[kMaxTasks];
Core1State g_c1; // Independent local scheduler & service table on Core 1

struct alignas(64) CpuRunq {
    uint32_t online = 0, ipi_pongs = 0, timer_ticks = 0, reply_val = 0, reply_seq = 0;
    volatile bool idle = false;
    uint32_t switches = 0, syscalls = 0, tasks_run = 0, handoff_ready = 0, tlb_flushes = 0;
    size_t task_count = 0, current_idx = 0;
    InterCoreRing to_cpu{};
    InterCoreRing from_cpu{};
    Task tasks[2]{};
    Task handoff_task{};
    RemoteExitRecord remote_rec{};
    char pipe_buf[64]{};
};
CpuRunq g_cpus[hal::kMaxCpus]{};
uint32_t g_online_cpu_mask = 1u;
uint32_t g_online_cpu_count = 1u;
uint32_t g_tlb_shootdowns = 0u;
uint32_t g_c1_tlb_flushes = 0u;
volatile uint32_t g_tlb_ack_mask = 0u;
uint32_t g_worker_rr = 0u;

void tlb_shootdown_broadcast(uint32_t aspace) {
    if (g_online_cpu_count <= 1u || !g_hal || !g_hal->ipi_send) return;
    ++g_tlb_shootdowns;
    const InterCoreMsg msg{
        .kind = 9, // kTlbShootdown
        .from_cpu = static_cast<uint16_t>(g_boot->boot_cpu_id),
        .payload = static_cast<uint32_t>(aspace),
        .reserved = 0,
    };
    uint32_t wait_mask = 0u;
    if (abi::atomic_load_acq(&g_core1_online) != 0 && g_sec_cpu_id < 32u) {
        const uint32_t bit = 1u << g_sec_cpu_id;
        __atomic_fetch_or(&g_tlb_ack_mask, bit, __ATOMIC_ACQ_REL);
        if (g_ic_to_core1.push(msg)) {
            wait_mask |= bit;
            g_hal->ipi_send(g_sec_cpu_id);
        } else {
            __atomic_fetch_and(&g_tlb_ack_mask, ~bit, __ATOMIC_ACQ_REL);
        }
    }
    for (uint32_t c = 0; c < hal::kMaxCpus && c < 32u; ++c) {
        if (c == g_boot->boot_cpu_id || c == g_sec_cpu_id) continue;
        if (abi::atomic_load_acq(&g_cpus[c].online) != 0) {
            const uint32_t bit = 1u << c;
            __atomic_fetch_or(&g_tlb_ack_mask, bit, __ATOMIC_ACQ_REL);
            if (g_cpus[c].to_cpu.push(msg)) {
                wait_mask |= bit;
                g_hal->ipi_send(c);
            } else {
                __atomic_fetch_and(&g_tlb_ack_mask, ~bit, __ATOMIC_ACQ_REL);
            }
        }
    }
    if (wait_mask != 0u) {
        for (uint32_t spin = 0; spin < 50000u; ++spin) {
            if ((__atomic_load_n(&g_tlb_ack_mask, __ATOMIC_ACQUIRE) & wait_mask) == 0u) break;
#if defined(__x86_64__) || defined(__i386__)
            asm volatile("pause");
#endif
        }
        __atomic_fetch_and(&g_tlb_ack_mask, ~wait_mask, __ATOMIC_ACQ_REL);
    }
}
Task g_xcore_spawn_task; // Handoff slot for dynamic Core 1 kSpawn
ServiceEndpoint g_services[kMaxServices];
// RecvAny visits only nonempty local queues, in ascending endpoint order.
static_assert(kMaxServices <= 64);
uint64_t g_ready_services = 0;
NamespaceBind g_binds[kMaxBinds];
Pipe g_pipes[kMaxPipes];
size_t g_task_count = 0;
bool g_seen_client_task = false;
uint32_t g_next_task_id = 0;
uint32_t g_c1_tasks_run = 0;
char g_xcore_pipe_buf[64];
size_t g_current_idx = 0;
uint32_t g_context_switches = 0;
uint32_t g_next_req_id = 1;
uint32_t g_ipc_replies = 0;

Task* current_task() {
    return &g_tasks[g_current_idx];
}

bool any_pending_service_msgs() {
    for (size_t i = 0; i < kMaxServices; ++i) {
        if (g_services[i].active && g_services[i].head != g_services[i].tail) {
            return true;
        }
    }
    return false;
}

size_t g_handoff_target = kMaxTasks;

void wake_service_waiters(uint32_t svc_idx) {
    g_ready_services |= 1ULL << svc_idx;
    const uint32_t owner = g_services[svc_idx].owner_task_idx;
    if (owner < g_task_count) {
        Task& ot = g_tasks[owner];
        if (ot.state == TaskState::kBlocked &&
            (ot.blocked_svc_idx == static_cast<int32_t>(svc_idx) || ot.blocked_svc_idx == -2)) {
            ot.state = TaskState::kRunnable;
            ot.blocked_svc_idx = -1;
            g_handoff_target = owner;
            return;
        }
    }
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].state == TaskState::kBlocked &&
            (g_tasks[i].blocked_svc_idx == static_cast<int32_t>(svc_idx) ||
             (g_tasks[i].blocked_svc_idx == -2 && i == owner))) {
            g_tasks[i].state = TaskState::kRunnable;
            g_tasks[i].blocked_svc_idx = -1;
            g_handoff_target = i;
        }
    }
}

void wake_req_waiters(uint32_t req_id, int32_t reply_status, uint32_t caller_owner) {
    if (req_id == 0) return;
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].state == TaskState::kBlocked &&
            g_tasks[i].batch_count > 0 &&
            (caller_owner == kReqOwnerAny || g_tasks[i].blocked_req_owner == caller_owner)) {
            for (uint8_t k = 0; k < g_tasks[i].batch_count; ++k) {
                if (g_tasks[i].batch_req_ids[k] == req_id) {
                    g_tasks[i].batch_results[k] = reply_status;
                    g_tasks[i].batch_req_ids[k] = 0;
                    ++g_tasks[i].batch_done;
                    if (g_tasks[i].batch_done == g_tasks[i].batch_count) {
                        g_tasks[i].state = TaskState::kRunnable;
                        g_tasks[i].blocked_req_owner = 0;
                        g_tasks[i].blocked_deadline_ticks = 0;
                        g_tasks[i].batch_ready = true;
                        g_handoff_target = i;
                    }
                    return;
                }
            }
        }
        if (g_tasks[i].state == TaskState::kBlocked &&
            g_tasks[i].blocked_req_id == req_id &&
            (caller_owner == kReqOwnerAny || g_tasks[i].blocked_req_owner == caller_owner)) {
            g_tasks[i].state = TaskState::kRunnable;
            g_tasks[i].blocked_req_id = 0;
            g_tasks[i].blocked_req_owner = 0;
            g_tasks[i].blocked_deadline_ticks = 0;
            g_tasks[i].blocked_xcore = false;
            g_handoff_target = i;
            if (g_tasks[i].blocked_needs_reply) {
                g_tasks[i].blocked_needs_reply = false;
                g_tasks[i].pending_ipc_done = true;
                g_tasks[i].pending_ipc_status = reply_status;
            }
        }
    }
}

void wake_pipe_waiters(uint8_t pipe_idx, uint8_t dir) {
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].state == TaskState::kBlocked &&
            g_tasks[i].blocked_pipe_idx == static_cast<int32_t>(pipe_idx) &&
            (dir == 0 || g_tasks[i].blocked_pipe_dir == dir)) {
            g_tasks[i].state = TaskState::kRunnable;
            g_tasks[i].blocked_pipe_idx = -1;
            g_tasks[i].blocked_pipe_dir = 0;
        }
    }
}

void wake_task_waiters(uint32_t exited_tid) {
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].state == TaskState::kBlocked &&
            (g_tasks[i].blocked_wait_tid == static_cast<int32_t>(exited_tid) ||
             g_tasks[i].blocked_wait_tid == 0)) {
            g_tasks[i].state = TaskState::kRunnable;
            g_tasks[i].blocked_wait_tid = -1;
        }
    }
}

bool any_client_alive() {
    for (size_t i = 0; i < g_task_count; ++i) {
        if (!g_tasks[i].is_server &&
            (g_tasks[i].state == TaskState::kRunnable || g_tasks[i].state == TaskState::kBlocked)) {
            return true;
        }
    }
    return false;
}

bool any_server_runnable() {
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].is_server && g_tasks[i].state == TaskState::kRunnable) {
            return true;
        }
    }
    return false;
}

void c0_drain_ic_ring() {
    InterCoreMsg msg{};
    while (g_ic_to_core0.pop(msg)) {
        if (msg.kind == 2) { // kPong / kRemoteReply
            g_c0_remote_reply_val = msg.payload;
            abi::atomic_store_rel(&g_c0_remote_reply_seq, g_c0_remote_reply_seq + 1);
        } else if (msg.kind == 4) { // kRegisterMount from Core 1
            for (size_t i = 0; i < kMaxServices; ++i) {
                if (!g_services[i].active) {
                    g_services[i].active = true;
                    g_services[i].is_prefix = false;
                    g_services[i].remote_cpu = 1; // 1 = served by secondary core
                    g_services[i].owner_task_idx = 0xFFFFFFFFu;
                    g_services[i].head = 0;
                    g_services[i].tail = 0;
                    const size_t n = (g_xcore_mount_len < sizeof(g_services[i].path) - 1)
                                         ? g_xcore_mount_len
                                         : sizeof(g_services[i].path) - 1;
                    for (size_t j = 0; j < n; ++j) g_services[i].path[j] = g_xcore_mount_path[j];
                    g_services[i].path[n] = '\0';
                    g_services[i].path_len = n;
                    abi::atomic_store_rel(&g_xcore_mount_ready, 1);
                    break;
                }
            }
        } else if (msg.kind == 5) { // kIpcReply from Core 1 server
            ++g_ipc_replies;
            ++g_xcore_ipc_replies;
            wake_req_waiters(msg.payload, static_cast<int32_t>(msg.reserved), kReqOwnerCore1);
        } else if (msg.kind == 7) { // kTaskExited from dynamically spawned Core 1 task
            ++g_c1_tasks_run;
            g_c1_remote_rec.valid = true;
            g_c1_remote_rec.tid = msg.payload;
            g_c1_remote_rec.exit_code = msg.reserved;
            if (g_c1_remote_rec.aspace != hal::kInvalidAspace) {
                g_hal->aspace_destroy(g_c1_remote_rec.aspace);
                g_c1_remote_rec.aspace = hal::kInvalidAspace;
            }
            for (size_t i = 0; i < g_c1_remote_rec.page_count; ++i) {
                if (g_c1_remote_rec.pages[i] != 0) {
                    g_pmm.free_page(g_c1_remote_rec.pages[i]);
                    g_c1_remote_rec.pages[i] = 0;
                }
            }
            g_c1_remote_rec.page_count = 0;
            kwrite("[smp] core 1 dynamically executed & reaped task #");
            kwrite_uint(msg.payload);
            kwrite(" (c1_pmm_free=");
            kwrite_uint(g_c1_pmm.count);
            kwrite(")\n");
            wake_task_waiters(msg.payload);
        } else if (msg.kind == 8) { // kPipeWrite from Core 1 task
            const uint32_t pidx = msg.payload, len = msg.reserved;
            if (pidx < kMaxPipes && g_pipes[pidx].active) {
                Pipe& p = g_pipes[pidx];
                for (uint32_t i = 0; i < len && i < sizeof(g_xcore_pipe_buf); ++i) {
                    if (p.tail - p.head < kPipeBufCap) {
                        p.buf[p.tail % kPipeBufCap] = static_cast<uint8_t>(g_xcore_pipe_buf[i]);
                        ++p.tail;
                    }
                }
                wake_pipe_waiters(static_cast<uint8_t>(pidx), 1);
            }
        } else if (msg.kind == 9) { // kPipeCloseWrite from Core 1 task
            const uint32_t pidx = msg.payload;
            if (pidx < kMaxPipes && g_pipes[pidx].active) {
                if (g_pipes[pidx].write_open > 0) --g_pipes[pidx].write_open;
                wake_pipe_waiters(static_cast<uint8_t>(pidx), 0);
            }
        }
    }
    // Drain per-CPU lock-free SPSC rings from secondary worker cores (2..N-1).
    for (uint32_t c = 0; c < hal::kMaxCpus; ++c) {
        if (c == g_boot->boot_cpu_id || c == g_sec_cpu_id) continue;
        if (abi::atomic_load_acq(&g_cpus[c].online) == 0) continue;
        while (g_cpus[c].from_cpu.pop(msg)) {
            if (msg.kind == 7) {
                ++g_cpus[c].tasks_run;
                RemoteExitRecord& rec = g_cpus[c].remote_rec;
                rec.valid = true;
                rec.tid = msg.payload;
                rec.exit_code = msg.reserved;
                if (rec.aspace != hal::kInvalidAspace) {
                    g_hal->aspace_destroy(rec.aspace);
                    rec.aspace = hal::kInvalidAspace;
                }
                for (size_t i = 0; i < rec.page_count; ++i) {
                    if (rec.pages[i] != 0) {
                        g_pmm.free_page(rec.pages[i]);
                        rec.pages[i] = 0;
                    }
                }
                rec.page_count = 0;
                kwrite("[smp] core ");
                kwrite_uint(c);
                kwrite(" dynamically executed & reaped task #");
                kwrite_uint(msg.payload);
                kwrite("\n");
                wake_task_waiters(msg.payload);
            } else if (msg.kind == 8) {
                const uint32_t pidx = msg.payload, len = msg.reserved;
                if (pidx < kMaxPipes && g_pipes[pidx].active) {
                    Pipe& p = g_pipes[pidx];
                    for (uint32_t i = 0; i < len && i < sizeof(g_cpus[c].pipe_buf); ++i) {
                        if (p.tail - p.head < kPipeBufCap) {
                            p.buf[p.tail % kPipeBufCap] = static_cast<uint8_t>(g_cpus[c].pipe_buf[i]);
                            ++p.tail;
                        }
                    }
                    wake_pipe_waiters(static_cast<uint8_t>(pidx), 1);
                }
            } else if (msg.kind == 9) {
                const uint32_t pidx = msg.payload;
                if (pidx < kMaxPipes && g_pipes[pidx].active) {
                    if (g_pipes[pidx].write_open > 0) --g_pipes[pidx].write_open;
                    wake_pipe_waiters(static_cast<uint8_t>(pidx), 0);
                }
            }
        }
    }
}

inline uint8_t slice_for_nice(int8_t nice) {
    if (nice < 0) return 4u;
    if (nice == 0) return 2u;
    return 1u;
}

void copy_task_ns(Task& dst, const Task* src) {
    if (src) {
        dst.private_ns = src->private_ns;
        dst.hidden_ns_count = src->hidden_ns_count;
        for (size_t i = 0; i < 4; ++i) {
            dst.hidden_ns_len[i] = src->hidden_ns_len[i];
            for (size_t j = 0; j < 32; ++j) dst.hidden_ns[i][j] = src->hidden_ns[i][j];
        }
    } else {
        dst.private_ns = false;
        dst.hidden_ns_count = 0;
    }
}

void wait_for_interrupt(hal::CpuId cpu) {
    if (!g_hal || !g_hal->wait_for_interrupt) return;
    g_cpus[cpu].idle = true;
    g_hal->wait_for_interrupt();
    g_cpus[cpu].idle = false;
}

void shutdown_if_finished() {
    if (g_seen_client_task && !any_client_alive() && !any_pending_service_msgs() && !any_server_runnable()) {
        kwrite("[kern] all client tasks exited (switches=");
        kwrite_uint(g_context_switches);
        kwrite(", ipc_replies=");
        kwrite_uint(g_ipc_replies);
        kwrite(", zero_copy=");
        kwrite_uint(g_zero_copy_writes);
        kwrite(", timer_ticks=");
        kwrite_uint(g_timer_ticks);
        if (g_xcore_ipc_replies > 0) {
            kwrite(", xcore_ipc=");
            kwrite_uint(g_xcore_ipc_replies);
        }
        kwrite("). Shutting down.\n");
        g_hal->shutdown();
        for (;;) {
        }
    }
}

void schedule_next() {
    for (;;) {
        c0_drain_ic_ring();
        shutdown_if_finished();
        // Direct IPC handoff (L4-style fast path): switch straight to the just-woken
        // server or client in O(1), unless a core server's async queue is >= half full.
        if (g_handoff_target < g_task_count) {
            const size_t target = g_handoff_target;
            g_handoff_target = kMaxTasks;
            bool queue_pressure = false;
            for (size_t i = 0; i < 8; ++i) {
                if (g_services[i].active && g_services[i].remote_cpu == 0 &&
                    (g_services[i].tail - g_services[i].head) >= (kServiceQueueCap / 2)) {
                    queue_pressure = true;
                    break;
                }
            }
            if (!queue_pressure && target != g_current_idx && g_tasks[target].state == TaskState::kRunnable) {
                g_current_idx = target;
                g_tasks[target].time_slice = slice_for_nice(g_tasks[target].nice);
                ++g_context_switches;
                ++g_tasks[target].switches;
                g_hal->task_set_current(&g_tasks[g_current_idx].ctx, g_tasks[g_current_idx].aspace);
                return;
            }
        }
        // Low-latency microkernel priority: prefer runnable servers with pending IPC messages.
        for (size_t i = 0; i < kMaxServices; ++i) {
            if (g_services[i].active && g_services[i].remote_cpu == 0 &&
                g_services[i].head != g_services[i].tail) {
                const size_t owner = g_services[i].owner_task_idx;
                if (owner < g_task_count && owner != g_current_idx &&
                    g_tasks[owner].state == TaskState::kRunnable) {
                    g_current_idx = owner;
                    g_tasks[owner].time_slice = slice_for_nice(g_tasks[owner].nice);
                    ++g_context_switches;
                    ++g_tasks[owner].switches;
                    g_hal->task_set_current(&g_tasks[g_current_idx].ctx, g_tasks[g_current_idx].aspace);
                    return;
                }
            }
        }
        size_t best_idx = kMaxTasks;
        int8_t best_nice = 127;
        for (size_t step = 1; step <= g_task_count; ++step) {
            const size_t next = (g_current_idx + step) % g_task_count;
            if (g_tasks[next].state == TaskState::kRunnable) {
                if (best_idx == kMaxTasks || g_tasks[next].nice < best_nice) {
                    best_idx = next;
                    best_nice = g_tasks[next].nice;
                }
            }
        }
        if (best_idx != kMaxTasks) {
            g_tasks[best_idx].time_slice = slice_for_nice(g_tasks[best_idx].nice);
            if (best_idx != g_current_idx) {
                g_current_idx = best_idx;
                ++g_context_switches;
                ++g_tasks[best_idx].switches;
                g_hal->task_set_current(&g_tasks[g_current_idx].ctx, g_tasks[g_current_idx].aspace);
            }
            return;
        }
        if (g_hal->wait_for_interrupt) {
            wait_for_interrupt(g_boot->boot_cpu_id);
        } else {
            for (size_t i = 0; i < g_task_count; ++i) {
                if (g_tasks[i].state == TaskState::kBlocked && g_tasks[i].blocked_irq >= 0) {
                    if (i != g_current_idx) {
                        g_current_idx = i;
                        ++g_context_switches;
                        ++g_tasks[i].switches;
                        g_hal->task_set_current(&g_tasks[g_current_idx].ctx, g_tasks[g_current_idx].aspace);
                    }
                    return;
                }
            }
            return;
        }
    }
}

int32_t alloc_fd(Task* t, FdKind kind, uint8_t service_idx, uint32_t flags, uint32_t server_fid = 0) {
    // A missing standard stream must not alias the next file opened by an ELF.
    for (size_t i = t->reserve_stdio ? 3 : 0; i < kMaxFds; ++i) {
        if (t->fds[i].kind == FdKind::kNone) {
            t->fds[i].kind = kind;
            t->fds[i].service_idx = service_idx;
            t->fds[i].flags = flags;
            t->fds[i].server_fid = server_fid;
            return static_cast<int32_t>(i);
        }
    }
    return abi::kErrNoMem;
}

int32_t handle_serve(Task* t, const abi::Sqe& sqe) {
    if ((t->caps & kCapServer) == 0) {
        return abi::kErrPerm;
    }
    if (sqe.len == 0 || sqe.len >= sizeof(g_services[0].path)) {
        return abi::kErrInval;
    }
    char path_buf[sizeof(g_services[0].path)]{};
    if (!g_hal->copy_from_user(path_buf, static_cast<hal::VirtAddr>(sqe.addr), sqe.len)) {
        return abi::kErrPerm;
    }
    path_buf[sqe.len] = '\0';
    // H8: prevent service squatting on an already-active path owned by another task.
    for (size_t i = 0; i < kMaxServices; ++i) {
        if (g_services[i].active && str_eq(path_buf, sqe.len, g_services[i].path) &&
            (g_services[i].remote_cpu != 0 || g_services[i].owner_task_idx != g_current_idx)) {
            return abi::kErrPerm;
        }
    }
    for (size_t i = 0; i < kMaxServices; ++i) {
        if (!g_services[i].active) {
            for (size_t k = 0; k <= sqe.len; ++k) g_services[i].path[k] = path_buf[k];
            g_services[i].path_len = sqe.len;
            g_services[i].owner_task_idx = static_cast<uint32_t>(g_current_idx);
            g_services[i].last_client_slot = kMaxTasks;
            g_services[i].head = 0;
            g_services[i].tail = 0;
            g_services[i].is_prefix = (sqe.op_flags & 1u) != 0;
            g_services[i].supports_batch = (sqe.op_flags & 2u) != 0;
            g_services[i].active = true;
            return static_cast<int32_t>(i);
        }
    }
    return abi::kErrNoMem;
}

int32_t handle_bind(Task* t, const abi::Sqe& sqe) {
    if ((t->caps & kCapBind) == 0) {
        return abi::kErrPerm;
    }
    if (sqe.len == 0 || sqe.len >= 32 || sqe.aux[1] == 0 || sqe.aux[1] >= 32) {
        return abi::kErrInval;
    }
    NamespaceBind* table = ((t->caps & kCapSuper) != 0) ? g_binds : t->binds;
    const size_t limit = ((t->caps & kCapSuper) != 0) ? kMaxBinds : kMaxTaskBinds;
    for (size_t i = 0; i < limit; ++i) {
        if (!table[i].active) {
            if (!g_hal->copy_from_user(table[i].alias, static_cast<hal::VirtAddr>(sqe.addr), sqe.len) ||
                !g_hal->copy_from_user(table[i].target, static_cast<hal::VirtAddr>(sqe.aux[0]),
                                       static_cast<size_t>(sqe.aux[1]))) {
                return abi::kErrPerm;
            }
            table[i].alias[sqe.len] = '\0';
            table[i].alias_len = sqe.len;
            table[i].target[sqe.aux[1]] = '\0';
            table[i].target_len = static_cast<size_t>(sqe.aux[1]);
            table[i].active = true;
            return abi::kErrOk;
        }
    }
    return abi::kErrNoMem;
}

bool resolve_srv_target(const char* srv_path, size_t srv_len, const char** target_out, size_t* target_len_out) {
    struct SrvDef { const char* name; const char* svc_path; bool is_prefix; };
    static constexpr SrvDef kBuiltins[] = {
        {"/srv/cons",  "/dev/cons", false},
        {"/srv/blk",   "/dev/blk0", false},
        {"/srv/fs",    "/fs",       true},
        {"/srv/net",   "/net/tcp",  true},
        {"/srv/tmpfs", "/tmp/note", false},
        {"/srv/svc",   "/proc/svc", false},
    };
    for (const auto& d : kBuiltins) {
        if (str_eq(srv_path, srv_len, d.name)) {
            for (size_t i = 0; i < kMaxServices; ++i) {
                if (g_services[i].active && g_services[i].is_prefix == d.is_prefix &&
                    str_eq(g_services[i].path, g_services[i].path_len, d.svc_path)) {
                    *target_out = g_services[i].path;
                    *target_len_out = g_services[i].path_len;
                    return true;
                }
            }
            return false;
        }
    }
    return false;
}

int32_t handle_mount(Task* t, const abi::Sqe& sqe) {
    if ((t->caps & kCapBind) == 0) {
        return abi::kErrPerm;
    }
    if (sqe.len == 0 || sqe.len >= 32 || sqe.aux[1] == 0 || sqe.aux[1] >= 32) {
        return abi::kErrInval;
    }
    char mnt[32];
    char srv[32];
    if (!g_hal->copy_from_user(mnt, static_cast<hal::VirtAddr>(sqe.addr), sqe.len) ||
        !g_hal->copy_from_user(srv, static_cast<hal::VirtAddr>(sqe.aux[0]), static_cast<size_t>(sqe.aux[1]))) {
        return abi::kErrPerm;
    }
    mnt[sqe.len] = '\0';
    srv[sqe.aux[1]] = '\0';
    const char* target = nullptr;
    size_t target_len = 0;
    if (!resolve_srv_target(srv, static_cast<size_t>(sqe.aux[1]), &target, &target_len)) {
        return abi::kErrNoEnt;
    }
    // Replace existing mount at the same mountpoint, or allocate a free slot.
    size_t slot = kMaxTaskBinds;
    for (size_t i = 0; i < kMaxTaskBinds; ++i) {
        if (t->binds[i].active && str_eq(mnt, sqe.len, t->binds[i].alias)) {
            slot = i;
            break;
        }
        if (!t->binds[i].active && slot == kMaxTaskBinds) {
            slot = i;
        }
    }
    if (slot == kMaxTaskBinds) return abi::kErrNoMem;
    for (size_t i = 0; i < sqe.len; ++i) t->binds[slot].alias[i] = mnt[i];
    t->binds[slot].alias[sqe.len] = '\0';
    t->binds[slot].alias_len = sqe.len;
    for (size_t i = 0; i < target_len; ++i) t->binds[slot].target[i] = target[i];
    t->binds[slot].target[target_len] = '\0';
    t->binds[slot].target_len = target_len;
    t->binds[slot].active = true;
    return abi::kErrOk;
}

int32_t handle_unmount(Task* t, const abi::Sqe& sqe) {
    if ((t->caps & kCapBind) == 0) {
        return abi::kErrPerm;
    }
    if (sqe.len == 0 || sqe.len >= 32) {
        return abi::kErrInval;
    }
    char mnt[32];
    if (!g_hal->copy_from_user(mnt, static_cast<hal::VirtAddr>(sqe.addr), sqe.len)) {
        return abi::kErrPerm;
    }
    mnt[sqe.len] = '\0';
    for (size_t i = 0; i < kMaxTaskBinds; ++i) {
        if (t->binds[i].active && str_eq(mnt, sqe.len, t->binds[i].alias)) {
            t->binds[i].active = false;
            return abi::kErrOk;
        }
    }
    if (t->private_ns && t->hidden_ns_count < 4) {
        const size_t h = t->hidden_ns_count++;
        for (size_t i = 0; i < sqe.len; ++i) t->hidden_ns[h][i] = mnt[i];
        t->hidden_ns[h][sqe.len] = '\0';
        t->hidden_ns_len[h] = static_cast<uint8_t>(sqe.len);
        return abi::kErrOk;
    }
    return abi::kErrNoEnt;
}

int32_t handle_unshare(Task* t) {
    if (!t->private_ns) {
        t->private_ns = true;
        // Snapshot global binds into task's private namespace table.
        for (size_t g = 0; g < kMaxBinds; ++g) {
            if (!g_binds[g].active) continue;
            bool exists = false;
            for (size_t i = 0; i < kMaxTaskBinds; ++i) {
                if (t->binds[i].active && str_eq(t->binds[i].alias, t->binds[i].alias_len, g_binds[g].alias)) {
                    exists = true;
                    break;
                }
            }
            if (!exists) {
                for (size_t i = 0; i < kMaxTaskBinds; ++i) {
                    if (!t->binds[i].active) {
                        t->binds[i] = g_binds[g];
                        break;
                    }
                }
            }
        }
    }
    return abi::kErrOk;
}

bool prefix_matches(const char* path, size_t path_len, const char* prefix, size_t prefix_len) {
    if (path_len <= prefix_len) return false;
    for (size_t i = 0; i < prefix_len; ++i) {
        if (path[i] != prefix[i]) return false;
    }
    return path[prefix_len] == '/';
}

void resolve_cwd_path(const Task* t, const char* raw, size_t raw_len, char out[64], size_t* out_len) {
    char tmp[128];
    size_t tlen = 0;
    if (raw_len > 0 && raw[0] == '/') {
        for (size_t i = 0; i < raw_len && tlen + 1 < sizeof(tmp); ++i) tmp[tlen++] = raw[i];
    } else {
        for (size_t i = 0; i < t->cwd_len && tlen + 1 < sizeof(tmp); ++i) tmp[tlen++] = t->cwd[i];
        if (tlen == 0 || tmp[tlen - 1] != '/') {
            if (tlen + 1 < sizeof(tmp)) tmp[tlen++] = '/';
        }
        for (size_t i = 0; i < raw_len && tlen + 1 < sizeof(tmp); ++i) tmp[tlen++] = raw[i];
    }
    tmp[tlen] = '\0';

    // Normalize "." and ".." components.
    size_t olen = 0;
    out[olen++] = '/';
    size_t p = 0;
    while (p < tlen) {
        while (p < tlen && tmp[p] == '/') ++p;
        if (p >= tlen) break;
        size_t start = p;
        while (p < tlen && tmp[p] != '/') ++p;
        const size_t clen = p - start;
        if (clen == 1 && tmp[start] == '.') {
            continue;
        }
        if (clen == 2 && tmp[start] == '.' && tmp[start + 1] == '.') {
            if (olen > 1) {
                --olen;
                while (olen > 1 && out[olen - 1] != '/') --olen;
            }
            continue;
        }
        if (olen > 1 && olen + 1 < 64) out[olen++] = '/';
        for (size_t i = 0; i < clen && olen + 1 < 64; ++i) out[olen++] = tmp[start + i];
    }
    if (olen > 1 && out[olen - 1] == '/') --olen;
    out[olen] = '\0';
    *out_len = olen;
}

bool resolve_task_path(Task* t, const char* raw, size_t raw_len, char out[64], size_t* out_len) {
    // H3: always normalize both relative and absolute paths (collapses '.' and '..').
    resolve_cwd_path(t, raw, raw_len, out, out_len);
    size_t len = *out_len;
    if (t->private_ns) {
        for (size_t i = 0; i < t->hidden_ns_count; ++i) {
            if (str_eq(out, len, t->hidden_ns[i]) ||
                prefix_matches(out, len, t->hidden_ns[i], t->hidden_ns_len[i])) {
                return false;
            }
        }
    }
    auto try_apply_bind = [&](const NamespaceBind& b) -> bool {
        if (!b.active) return false;
        if (str_eq(out, len, b.alias)) {
            if (b.target_len >= 64) return false;
            for (size_t k = 0; k < b.target_len; ++k) out[k] = b.target[k];
            out[b.target_len] = '\0';
            len = b.target_len;
            return true;
        }
        if (prefix_matches(out, len, b.alias, b.alias_len)) {
            char tail[64];
            const size_t tail_len = len - b.alias_len;
            if (b.target_len + tail_len < 64) {
                for (size_t k = 0; k < tail_len; ++k) tail[k] = out[b.alias_len + k];
                for (size_t k = 0; k < b.target_len; ++k) out[k] = b.target[k];
                for (size_t k = 0; k < tail_len; ++k) out[b.target_len + k] = tail[k];
                len = b.target_len + tail_len;
                out[len] = '\0';
                return true;
            }
        }
        return false;
    };
    bool matched = false;
    for (size_t i = 0; i < kMaxTaskBinds; ++i) {
        if (try_apply_bind(t->binds[i])) { matched = true; break; }
    }
    if (!matched && !t->private_ns) {
        for (size_t i = 0; i < kMaxBinds; ++i) {
            if (try_apply_bind(g_binds[i])) break;
        }
    }
    *out_len = len;
    return true;
}

Task* find_task_by_id(uint32_t id);

int32_t handle_open(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == static_cast<uint8_t>(abi::OpCode::kOpen)) {
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        if (t->pending_ipc_status < 0) {
            return t->pending_ipc_status;
        }
        return alloc_fd(t, FdKind::kService, t->pending_ipc_svc, t->pending_open_flags,
                        static_cast<uint32_t>(t->pending_ipc_status));
    }
    if (sqe.len == 0 || sqe.len > 64) {
        return abi::kErrInval;
    }
    char raw_path[65];
    if (!g_hal->copy_from_user(raw_path, static_cast<hal::VirtAddr>(sqe.addr), sqe.len)) {
        return abi::kErrPerm;
    }
    raw_path[sqe.len] = '\0';
    char norm_path[64];
    size_t resolved_len = 0;
    if (!resolve_task_path(t, raw_path, sqe.len, norm_path, &resolved_len)) {
        return abi::kErrNoEnt;
    }
    const char* resolved = norm_path;

    // 1. Exact-match registered user-space Plan 9 servers first (e.g., /dev/cons, /etc/motd).
    for (size_t i = 0; i < kMaxServices; ++i) {
        if (g_services[i].active && !g_services[i].is_prefix &&
            str_eq(resolved, resolved_len, g_services[i].path)) {
            if ((sqe.op_flags & (abi::kOpenCreate | abi::kOpenExclusive)) ==
                (abi::kOpenCreate | abi::kOpenExclusive)) return abi::kErrExists;
            return alloc_fd(t, FdKind::kService, static_cast<uint8_t>(i), sqe.op_flags);
        }
    }

    // 2. Longest-prefix match for mounted Plan 9 filesystem servers (e.g., /fs -> /fs/alpha.txt).
    int32_t best_svc = -1;
    size_t best_len = 0;
    for (size_t i = 0; i < kMaxServices; ++i) {
        if (g_services[i].active && g_services[i].is_prefix &&
            g_services[i].path_len > best_len &&
            (prefix_matches(resolved, resolved_len, g_services[i].path, g_services[i].path_len) ||
             str_eq(resolved, resolved_len, g_services[i].path))) {
            best_svc = static_cast<int32_t>(i);
            best_len = g_services[i].path_len;
        }
    }
    if (best_svc >= 0) {
        ServiceEndpoint& svc = g_services[best_svc];
        if (svc.tail - svc.head >= kServiceQueueCap) {
            *should_resched = true;
            return abi::kErrAgain;
        }
        const bool is_root = (resolved_len == best_len);
        const char* sub = is_root ? "." : (resolved + best_len + 1);
        size_t sub_len = is_root ? 1u : (resolved_len - best_len - 1);
        if (sub_len >= sizeof(abi::IpcMsg::data)) sub_len = sizeof(abi::IpcMsg::data) - 1;
        abi::IpcMsg& msg = svc.queue[svc.tail % kServiceQueueCap];
        msg = abi::IpcMsg{};
        msg.req_id = g_next_req_id++;
        msg.client_id = t->id;
        msg.client_uid = t->uid;
        msg.client_gid = t->gid;
        msg.op = static_cast<uint32_t>(abi::OpCode::kOpen);
        msg.len = static_cast<uint32_t>(sub_len);
        msg.shm_id = 0;
        msg.shm_offset = 0;
        msg.file_offset = sqe.op_flags;
        msg.fid = 0;
        for (size_t i = 0; i < sub_len; ++i) msg.data[i] = sub[i];
        msg.data[sub_len] = '\0';
        ++svc.tail;
        wake_service_waiters(static_cast<uint32_t>(best_svc));
        t->state = TaskState::kBlocked;
        t->blocked_svc_idx = -1;
        t->blocked_req_id = msg.req_id;
        t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
        t->blocked_needs_reply = true;
        t->blocked_deadline_ticks = g_timer_ticks + kIpcReplyTimeoutTicks;
        t->pending_ipc_done = false;
        t->pending_ipc_svc = static_cast<uint8_t>(best_svc);
        t->pending_ipc_op = static_cast<uint8_t>(abi::OpCode::kOpen);
        t->pending_open_flags = sqe.op_flags;
        *should_resched = true;
        return abi::kErrAgain;
    }

    if (str_eq(resolved, resolved_len, "/dev/ticks")) {
        return alloc_fd(t, FdKind::kTicks, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/proc/ps")) {
        return alloc_fd(t, FdKind::kProcPs, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/proc/args")) {
        return alloc_fd(t, FdKind::kProcArgs, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/proc/env")) {
        return alloc_fd(t, FdKind::kProcEnv, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/proc/cwd")) {
        return alloc_fd(t, FdKind::kProcCwd, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/proc/meminfo")) {
        return alloc_fd(t, FdKind::kProcMeminfo, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/proc/top")) {
        return alloc_fd(t, FdKind::kProcTop, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/proc/mounts")) {
        return alloc_fd(t, FdKind::kProcMounts, 0, sqe.op_flags);
    }
    if (resolved_len > 6 && prefix_matches(resolved, resolved_len, "/boot", 5)) {
        const char* mname = resolved + 6;
        const size_t mlen = resolved_len - 6;
        for (uint32_t i = 0; i < g_boot->module_count; ++i) {
            if (str_eq(mname, mlen, g_boot->modules[i].name)) {
                return alloc_fd(t, FdKind::kBootElf, 0, sqe.op_flags, i);
            }
        }
        return abi::kErrNoEnt;
    }
    if (str_eq(resolved, resolved_len, "/dev/bus")) {
        return alloc_fd(t, FdKind::kDevBus, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/dev/time")) {
        return alloc_fd(t, FdKind::kDevTime, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/dev/klog")) {
        if ((t->caps & (kCapSuper | kCapConsole)) == 0 && t->uid != 0) return abi::kErrPerm;
        return alloc_fd(t, FdKind::kDevKlog, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/dev/rtc")) {
        return alloc_fd(t, FdKind::kDevRtc, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/dev/urandom")) {
        return alloc_fd(t, FdKind::kDevUrandom, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/dev/pci")) {
        return alloc_fd(t, FdKind::kDevPci, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/dev/acpi")) {
        return alloc_fd(t, FdKind::kDevAcpi, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/dev/null")) {
        return alloc_fd(t, FdKind::kDevNull, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/dev/zero")) {
        return alloc_fd(t, FdKind::kDevZero, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/proc/uptime")) {
        return alloc_fd(t, FdKind::kProcUptime, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/proc/cpuinfo")) {
        return alloc_fd(t, FdKind::kProcCpuinfo, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/proc/rtc")) {
        return alloc_fd(t, FdKind::kProcRtc, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/proc/cmdline")) {
        return alloc_fd(t, FdKind::kProcCmdline, 0, sqe.op_flags);
    }
    if (str_eq(resolved, resolved_len, "/dev/power")) {
        return alloc_fd(t, FdKind::kDevPower, 0, sqe.op_flags);
    }
    // Strip a single trailing '/' for directory opens (e.g. "/proc/" -> "/proc").
    size_t dir_len = resolved_len;
    if (dir_len > 1 && resolved[dir_len - 1] == '/') --dir_len;
    if (str_eq(resolved, dir_len, "/"))     return alloc_fd(t, FdKind::kVfsDir, 0, sqe.op_flags, 7);
    if (str_eq(resolved, dir_len, "/proc")) return alloc_fd(t, FdKind::kVfsDir, 0, sqe.op_flags, 0);
    if (str_eq(resolved, dir_len, "/dev"))  return alloc_fd(t, FdKind::kVfsDir, 0, sqe.op_flags, 2);
    if (str_eq(resolved, dir_len, "/net"))  return alloc_fd(t, FdKind::kVfsDir, 0, sqe.op_flags, 3);
    if (str_eq(resolved, dir_len, "/tmp"))  return alloc_fd(t, FdKind::kVfsDir, 0, sqe.op_flags, 4);
    if (str_eq(resolved, dir_len, "/etc"))  return alloc_fd(t, FdKind::kVfsDir, 0, sqe.op_flags, 5);
    if (str_eq(resolved, dir_len, "/boot")) return alloc_fd(t, FdKind::kVfsDir, 0, sqe.op_flags, 6);
    if (str_eq(resolved, dir_len, "/srv"))  return alloc_fd(t, FdKind::kVfsDir, 0, sqe.op_flags, 8);
    if (dir_len > 6 && prefix_matches(resolved, dir_len, "/proc", 5)) {
        // Parse "/proc/<pid>" or "/proc/<pid>/status"
        size_t p = 6;
        uint32_t pid = 0;
        bool any = false;
        while (p < dir_len && resolved[p] >= '0' && resolved[p] <= '9') {
            pid = pid * 10u + static_cast<uint32_t>(resolved[p++] - '0');
            any = true;
        }
        if (any && p == dir_len) {
            if (!find_task_by_id(pid)) return abi::kErrNoEnt;
            return alloc_fd(t, FdKind::kVfsDir, 0, sqe.op_flags, 1);
        }
        if (any && str_eq(resolved + p, dir_len - p, "/status")) {
            Task* target = find_task_by_id(pid);
            if (!target) return abi::kErrNoEnt;
            if ((t->caps & kCapSuper) == 0 && target->id != t->id && target->uid != t->uid) {
                return abi::kErrPerm;
            }
            return alloc_fd(t, FdKind::kProcStatus, 0, sqe.op_flags, pid);
        }
        if (any && str_eq(resolved + p, dir_len - p, "/fds")) {
            Task* target = find_task_by_id(pid);
            if (!target) return abi::kErrNoEnt;
            if ((t->caps & kCapSuper) == 0 && target->id != t->id && target->uid != t->uid) {
                return abi::kErrPerm;
            }
            return alloc_fd(t, FdKind::kProcFds, 0, sqe.op_flags, pid);
        }
    }
    if (str_eq(resolved, resolved_len, "/dev/remote") && abi::atomic_load_acq(&g_core1_online) != 0) {
        return alloc_fd(t, FdKind::kRemote, 0, sqe.op_flags);
    }
    return abi::kErrNoEnt;
}

int32_t handle_prefix_meta_op(Task* t, const abi::Sqe& sqe, abi::OpCode op, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == static_cast<uint8_t>(op)) {
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        const int32_t st = t->pending_ipc_status;
        if (op == abi::OpCode::kStat && st >= 0) {
            if (sqe.aux[0] != 0) {
                const uint32_t u = static_cast<uint32_t>(st);
                abi::StatInfo info{};
                info.inode = 0;
                info.kind = (u >> 28) & 0xFu;
                info.size = u & 0x0FFFFFFFu;
                info.blocks = (info.size + 511u) / 512u;
                if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &info, sizeof(info))) {
                    return abi::kErrPerm;
                }
            }
            return abi::kErrOk;
        }
        return st;
    }
    if (sqe.len == 0 || sqe.len > 64) {
        return abi::kErrInval;
    }
    char raw_path[65];
    if (!g_hal->copy_from_user(raw_path, static_cast<hal::VirtAddr>(sqe.addr), sqe.len)) {
        return abi::kErrPerm;
    }
    raw_path[sqe.len] = '\0';
    char path[64];
    size_t plen = 0;
    if (!resolve_task_path(t, raw_path, sqe.len, path, &plen)) {
        return abi::kErrNoEnt;
    }
    if (op == abi::OpCode::kStat && plen > 6 && prefix_matches(path, plen, "/boot", 5)) {
        const char* mname = path + 6;
        const size_t mlen = plen - 6;
        for (uint32_t i = 0; i < g_boot->module_count; ++i) {
            if (str_eq(mname, mlen, g_boot->modules[i].name)) {
                if (sqe.aux[0] != 0) {
                    abi::StatInfo info{};
                    info.inode = i + 1u;
                    info.kind = 1u;
                    info.size = static_cast<uint32_t>(g_boot->modules[i].size);
                    info.blocks = (info.size + 511u) / 512u;
                    if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &info, sizeof(info))) {
                        return abi::kErrPerm;
                    }
                }
                return abi::kErrOk;
            }
        }
        return abi::kErrNoEnt;
    }
    int32_t best_svc = -1;
    size_t best_len = 0;
    for (size_t i = 0; i < kMaxServices; ++i) {
        if (g_services[i].active && g_services[i].is_prefix &&
            g_services[i].path_len > best_len &&
            (prefix_matches(path, plen, g_services[i].path, g_services[i].path_len) ||
             str_eq(path, plen, g_services[i].path))) {
            best_svc = static_cast<int32_t>(i);
            best_len = g_services[i].path_len;
        }
    }
    if (best_svc < 0) return abi::kErrNoEnt;
    ServiceEndpoint& svc = g_services[best_svc];
    if (svc.tail - svc.head >= kServiceQueueCap) {
        *should_resched = true;
        return abi::kErrAgain;
    }
    const bool is_root = (plen == best_len);
    const char* sub = is_root ? "." : (path + best_len + 1);
    size_t sub_len = is_root ? 1u : (plen - best_len - 1);
    if (sub_len >= sizeof(abi::IpcMsg::data)) sub_len = sizeof(abi::IpcMsg::data) - 1;
    abi::IpcMsg& msg = svc.queue[svc.tail % kServiceQueueCap];
    msg = abi::IpcMsg{};
    msg.req_id = g_next_req_id++;
    msg.client_id = t->id;
    msg.client_uid = t->uid;
    msg.client_gid = t->gid;
    msg.file_offset = sqe.op_flags;
    msg.op = static_cast<uint32_t>(op);
    msg.len = static_cast<uint32_t>(sub_len);
    for (size_t i = 0; i < sub_len; ++i) msg.data[i] = sub[i];
    msg.data[sub_len] = '\0';
    ++svc.tail;
    wake_service_waiters(static_cast<uint32_t>(best_svc));
    t->state = TaskState::kBlocked;
    t->blocked_svc_idx = -1;
    t->blocked_req_id = msg.req_id;
    t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
    t->blocked_needs_reply = true;
    t->blocked_deadline_ticks = g_timer_ticks + kIpcReplyTimeoutTicks;
    t->pending_ipc_done = false;
    t->pending_ipc_op = static_cast<uint8_t>(op);
    *should_resched = true;
    return abi::kErrAgain;
}

int32_t handle_unlink(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    return handle_prefix_meta_op(t, sqe, abi::OpCode::kUnlink, should_resched);
}

int32_t handle_rename(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == static_cast<uint8_t>(abi::OpCode::kRename)) {
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        return t->pending_ipc_status;
    }
    if (sqe.len == 0 || sqe.len > 64 || sqe.aux[1] == 0 || sqe.aux[1] > 64) {
        return abi::kErrInval;
    }
    char raw_src[65], raw_dst[65];
    if (!g_hal->copy_from_user(raw_src, static_cast<hal::VirtAddr>(sqe.addr), sqe.len) ||
        !g_hal->copy_from_user(raw_dst, static_cast<hal::VirtAddr>(sqe.aux[0]), static_cast<size_t>(sqe.aux[1]))) {
        return abi::kErrPerm;
    }
    raw_src[sqe.len] = '\0';
    raw_dst[sqe.aux[1]] = '\0';
    char src[64], dst[64];
    size_t slen = 0, dlen = 0;
    if (!resolve_task_path(t, raw_src, sqe.len, src, &slen) ||
        !resolve_task_path(t, raw_dst, static_cast<size_t>(sqe.aux[1]), dst, &dlen)) {
        return abi::kErrNoEnt;
    }

    int32_t best_svc = -1;
    size_t best_len = 0;
    for (size_t i = 0; i < kMaxServices; ++i) {
        if (g_services[i].active && g_services[i].is_prefix && g_services[i].path_len > best_len &&
            prefix_matches(src, slen, g_services[i].path, g_services[i].path_len) &&
            prefix_matches(dst, dlen, g_services[i].path, g_services[i].path_len)) {
            best_svc = static_cast<int32_t>(i);
            best_len = g_services[i].path_len;
        }
    }
    if (best_svc < 0) return abi::kErrNoEnt;
    ServiceEndpoint& svc = g_services[best_svc];
    if (svc.tail - svc.head >= kServiceQueueCap) {
        *should_resched = true;
        return abi::kErrAgain;
    }
    const char* ssub = src + best_len + 1;
    const size_t sslen = slen - best_len - 1;
    const char* dsub = dst + best_len + 1;
    const size_t dslen = dlen - best_len - 1;
    if (sslen + dslen + 2 > sizeof(abi::IpcMsg::data)) return abi::kErrInval;

    abi::IpcMsg& msg = svc.queue[svc.tail % kServiceQueueCap];
    msg = abi::IpcMsg{};
    msg.req_id = g_next_req_id++;
    msg.client_id = t->id;
    msg.client_uid = t->uid;
    msg.client_gid = t->gid;
    msg.op = static_cast<uint32_t>(abi::OpCode::kRename);
    msg.len = static_cast<uint32_t>(sslen);
    msg.file_offset = static_cast<uint32_t>(dslen);
    for (size_t i = 0; i < sslen; ++i) msg.data[i] = ssub[i];
    msg.data[sslen] = '\0';
    for (size_t i = 0; i < dslen; ++i) msg.data[sslen + 1 + i] = dsub[i];
    msg.data[sslen + 1 + dslen] = '\0';
    ++svc.tail;
    wake_service_waiters(static_cast<uint32_t>(best_svc));
    t->state = TaskState::kBlocked;
    t->blocked_svc_idx = -1;
    t->blocked_req_id = msg.req_id;
    t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
    t->blocked_needs_reply = true;
    t->blocked_deadline_ticks = g_timer_ticks + kIpcReplyTimeoutTicks;
    t->pending_ipc_done = false;
    t->pending_ipc_op = static_cast<uint8_t>(abi::OpCode::kRename);
    *should_resched = true;
    return abi::kErrAgain;
}

bool shm_can_access(uint32_t task_slot, uint32_t shm_id) {
    if (shm_id == 0 || shm_id > g_shm_count || task_slot >= kMaxTasks) return false;
    const uint32_t idx = shm_id - 1u;
    if (g_shm_pages[idx] == 0) return false;
    return (g_shm_allowed_mask[idx] & (1ULL << task_slot)) != 0;
}

void shm_grant(uint32_t task_slot, uint32_t shm_id) {
    if (shm_id == 0 || shm_id > g_shm_count || task_slot >= kMaxTasks) return;
    g_shm_allowed_mask[shm_id - 1u] |= (1ULL << task_slot);
}

bool validate_shm_range(uint32_t shm_id, uint64_t offset, uint32_t len, uint64_t* out_cap = nullptr) {
    if (!shm_can_access(g_current_idx, shm_id)) return false;
    const uint32_t idx = shm_id - 1u;
    const uint64_t pages = (g_shm_page_counts[idx] > 0) ? g_shm_page_counts[idx] : 1u;
    const uint64_t cap = pages * g_boot->page_size;
    if (offset > cap || static_cast<uint64_t>(len) > cap - offset) return false;
    if (out_cap) *out_cap = cap;
    return true;
}

void shm_write_bytes(uint32_t shm_id, uint64_t offset, const void* src, size_t len) {
    const uint32_t idx = shm_id - 1u;
    const size_t psz = g_boot->page_size;
    const auto* bytes = static_cast<const uint8_t*>(src);
    size_t done = 0;
    while (done < len) {
        const size_t cur = static_cast<size_t>(offset) + done, pg = cur / psz, pg_off = cur % psz;
        size_t chunk = psz - pg_off;
        if (chunk > len - done) chunk = len - done;
        const hal::PhysAddr pa = (pg == 0) ? g_shm_pages[idx] : g_shm_extra_pages[idx][pg];
        g_hal->phys_write(pa + pg_off, bytes + done, chunk);
        done += chunk;
    }
}

// Copy a chunk already positioned by the device, or generated for this read.
int32_t emit_read_chunk(const abi::Sqe& sqe, const void* ptr, size_t len, bool nul_terminate_shm) {
    if (len == 0) return 0;
    const size_t copy_len = (len < sqe.len) ? len : sqe.len;
    if ((sqe.flags & abi::kSqeFlagShm) != 0) {
        const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
        if (!validate_shm_range(shm_id, sqe.offset, sqe.len)) {
            return abi::kErrInval;
        }
        if (copy_len > 0) {
            shm_write_bytes(shm_id, sqe.offset, ptr, copy_len);
        }
        if (nul_terminate_shm && copy_len < sqe.len) {
            const char nul = '\0';
            shm_write_bytes(shm_id, sqe.offset + copy_len, &nul, 1);
        }
        return static_cast<int32_t>(copy_len);
    }
    if (copy_len > 0 && !g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), ptr, copy_len)) {
        return abi::kErrPerm;
    }
    return static_cast<int32_t>(copy_len);
}

// For a complete virtual file, apply the shared-memory file offset once.
int32_t emit_read_result(const abi::Sqe& sqe, const void* data, size_t data_len, bool nul_terminate_shm = true) {
    const size_t off = (sqe.flags & abi::kSqeFlagShm) ? static_cast<size_t>(sqe.aux[1]) : 0u;
    if (off >= data_len) return 0;
    return emit_read_chunk(sqe, static_cast<const uint8_t*>(data) + off, data_len - off, nul_terminate_shm);
}

int32_t handle_write(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == static_cast<uint8_t>(abi::OpCode::kWrite)) {
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        if (t->pending_ipc_status < 0) return t->pending_ipc_status;
        if (t->pending_ipc_status > 0 || (sqe.flags & abi::kSqeFlagWaitReply) != 0) return t->pending_ipc_status;
        return static_cast<int32_t>(sqe.len);
    }
    if (sqe.handle >= kMaxFds || t->fds[sqe.handle].kind == FdKind::kNone) {
        return abi::kErrBadFd;
    }
    const FdEntry& fd = t->fds[sqe.handle];
    if ((fd.flags & abi::kOpenWrite) == 0) {
        return abi::kErrPerm;
    }
    if (fd.kind == FdKind::kDevNull || fd.kind == FdKind::kDevZero) {
        return static_cast<int32_t>(sqe.len);
    }
    if (fd.kind == FdKind::kProcRtc) {
        char cmd[32]{};
        size_t n = sqe.len < sizeof(cmd) - 1 ? sqe.len : sizeof(cmd) - 1;
        if ((sqe.flags & abi::kSqeFlagShm) != 0) {
            const uint32_t sid = static_cast<uint32_t>(sqe.aux[0]);
            if (!validate_shm_range(sid, sqe.offset, n) || sid - 1u >= kMaxShmObjects ||
                (t->shm_mask & (1ULL << (sid - 1u))) == 0 ||
                !g_hal->copy_from_user(cmd, t->shm_vas[sid - 1u] + static_cast<hal::VirtAddr>(sqe.offset), n)) {
                return abi::kErrInval;
            }
        } else if (n > 0 && !g_hal->copy_from_user(cmd, static_cast<hal::VirtAddr>(sqe.addr), n)) {
            return abi::kErrInval;
        }
        uint64_t val = 0;
        bool any = false;
        for (size_t i = 0; i < n && cmd[i] >= '0' && cmd[i] <= '9'; ++i) {
            val = val * 10ULL + static_cast<uint64_t>(cmd[i] - '0');
            any = true;
        }
        if (!any) return abi::kErrInval;
        const uint64_t elapsed = abi::divmod_u64_u32(g_timer_ticks, 100u, nullptr);
        g_rtc_base_secs = (val > elapsed) ? (val - elapsed) : 0ULL;
        return static_cast<int32_t>(sqe.len);
    }
    if (fd.kind == FdKind::kDevPower) {
        if ((t->caps & abi::kCapSuper) == 0 && t->uid != 0) return abi::kErrPerm;
        char cmd[16]{};
        size_t n = sqe.len < sizeof(cmd) - 1 ? sqe.len : sizeof(cmd) - 1;
        if ((sqe.flags & abi::kSqeFlagShm) != 0) {
            const uint32_t sid = static_cast<uint32_t>(sqe.aux[0]);
            if (!validate_shm_range(sid, sqe.offset, n) || sid - 1u >= kMaxShmObjects ||
                (t->shm_mask & (1ULL << (sid - 1u))) == 0 ||
                !g_hal->copy_from_user(cmd, t->shm_vas[sid - 1u] + static_cast<hal::VirtAddr>(sqe.offset), n)) {
                return abi::kErrInval;
            }
        } else if (n > 0 && !g_hal->copy_from_user(cmd, static_cast<hal::VirtAddr>(sqe.addr), n)) {
            return abi::kErrInval;
        }
        while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r' || cmd[n - 1] == ' ')) --n;
        if (str_eq(cmd, n, "reboot") || str_eq(cmd, n, "reset")) {
            if (g_hal->reboot) g_hal->reboot();
            g_hal->shutdown();
        }
        if (str_eq(cmd, n, "poweroff") || str_eq(cmd, n, "halt")) {
            g_hal->shutdown();
        }
        return abi::kErrInval;
    }
    if (fd.kind == FdKind::kDevPci) {
        if ((t->caps & (abi::kCapSuper | abi::kCapServer)) == 0) {
            return abi::kErrPerm;
        }
        char cmd_buf[64];
        size_t n = sqe.len;
        if (n >= sizeof(cmd_buf)) n = sizeof(cmd_buf) - 1;
        if (n == 0) return abi::kErrInval;
        if (!g_hal->copy_from_user(cmd_buf, static_cast<hal::VirtAddr>(sqe.addr), n)) {
            return abi::kErrPerm;
        }
        cmd_buf[n] = '\0';
        auto hex2 = [](const char* p, uint8_t& out) -> bool {
            uint8_t v = 0;
            for (int i = 0; i < 2; ++i) {
                char c = p[i];
                uint8_t d = 0;
                if (c >= '0' && c <= '9') d = static_cast<uint8_t>(c - '0');
                else if (c >= 'a' && c <= 'f') d = static_cast<uint8_t>(10 + c - 'a');
                else if (c >= 'A' && c <= 'F') d = static_cast<uint8_t>(10 + c - 'A');
                else return false;
                v = static_cast<uint8_t>((v << 4) | d);
            }
            out = v;
            return true;
        };
        bool is_bind = (n >= 13 && cmd_buf[0] == 'b' && cmd_buf[1] == 'i' &&
                        cmd_buf[2] == 'n' && cmd_buf[3] == 'd' && cmd_buf[4] == ' ');
        bool is_unbind = (n >= 14 && cmd_buf[0] == 'u' && cmd_buf[1] == 'n' &&
                          cmd_buf[2] == 'b' && cmd_buf[3] == 'i' &&
                          cmd_buf[4] == 'n' && cmd_buf[5] == 'd' && cmd_buf[6] == ' ');
        if (!is_bind && !is_unbind) return abi::kErrInval;
        const char* p = is_bind ? (cmd_buf + 5) : (cmd_buf + 7);
        uint8_t bus = 0, slot = 0;
        if (!hex2(p, bus) || p[2] != ':' || !hex2(p + 3, slot) || p[5] != '.' ||
            p[6] < '0' || p[6] > '7') {
            return abi::kErrInval;
        }
        const uint8_t func = static_cast<uint8_t>(p[6] - '0');
        for (size_t i = 0; i < g_pci_dev_count; ++i) {
            PciDevice& d = g_pci_devs[i];
            if (d.bus == bus && d.slot == slot && d.func == func) {
                const bool dev_allowed =
                    ((t->caps & abi::kCapSuper) != 0) ||
                    ((t->caps & (kCapServer | kCapSpawn)) == (kCapServer | kCapSpawn)) ||
                    (d.owner_pid != 0 && d.owner_pid == t->id) ||
                    (d.cls == abi::kPciClassStorage && (t->caps & kCapBlk) != 0) ||
                    (d.cls == abi::kPciClassNetwork && (t->caps & kCapNet) != 0) ||
                    (d.cls == abi::kPciClassDisplay && (t->caps & kCapConsole) != 0) ||
                (d.cls == abi::kPciClassMultimedia && (t->caps & kCapConsole) != 0) ||
                    (d.cls == abi::kPciClassMultimedia && (t->caps & kCapConsole) != 0) ||
                    (d.cls == 0x0Cu && d.sub == 0x03u && (t->caps & (kCapConsole | kCapBlk)) != 0) ||
                    (d.vendor == abi::kPciVendVirtio && d.device == abi::kPciDevVirtioInpModern &&
                     (t->caps & kCapConsole) != 0) ||
                    (d.vendor == abi::kPciVendVirtio && (d.device == 0x1009u || d.device == 0x1049u) &&
                     (t->caps & kCapBlk) != 0);
                if (!dev_allowed) return abi::kErrPerm;
                if (is_unbind) {
                    d.driver[0] = '\0';
                    d.owner_pid = 0;
                    return static_cast<int32_t>(n);
                }
                const char* drv = p + 7;
                while (*drv == ' ') ++drv;
                size_t dn = 0;
                while (drv[dn] != '\0' && drv[dn] != '\n' && drv[dn] != ' ' &&
                       dn + 1 < sizeof(d.driver)) {
                    d.driver[dn] = drv[dn];
                    ++dn;
                }
                d.driver[dn] = '\0';
                // Optional trailing owner PID: "bind BB:SS.F <drv> <pid>"
                const char* pidp = drv + dn;
                while (*pidp != '\0' && *pidp != '\n' && *pidp != ' ') ++pidp;
                while (*pidp == ' ') ++pidp;
                uint32_t opid = 0;
                if (*pidp >= '0' && *pidp <= '9') {
                    while (*pidp >= '0' && *pidp <= '9') {
                        opid = opid * 10u + static_cast<uint32_t>(*pidp - '0');
                        ++pidp;
                    }
                }
                d.owner_pid = opid;
                if (g_hal && g_hal->pci_read32 && g_hal->pci_write32) {
                    const uint32_t cur = g_hal->pci_read32(d.bus, d.slot, d.func, abi::kPciRegCommand) & 0xFFFFu;
                    const uint32_t en = cur | abi::kPciCmdBusMaster |
                        (d.bar0_is_io ? abi::kPciCmdIoSpace : abi::kPciCmdMemSpace);
                    g_hal->pci_write32(d.bus, d.slot, d.func, abi::kPciRegCommand, en);
                    d.cmd = static_cast<uint16_t>(
                        g_hal->pci_read32(d.bus, d.slot, d.func, abi::kPciRegCommand) & 0xFFFFu);
                }
                return static_cast<int32_t>(n);
            }
        }
        return abi::kErrNoEnt;
    }
    if (fd.kind == FdKind::kProcEnv) {
        size_t n = sqe.len;
        if (n >= sizeof(t->env)) n = sizeof(t->env) - 1;
        if (n > 0 && !g_hal->copy_from_user(t->env, static_cast<hal::VirtAddr>(sqe.addr), n)) {
            return abi::kErrPerm;
        }
        t->env[n] = '\0';
        t->env_len = n;
        return static_cast<int32_t>(n);
    }
    if (fd.kind == FdKind::kPipeWrite || fd.kind == FdKind::kSocket) {
        const uint32_t pidx = (fd.kind == FdKind::kSocket) ? fd.server_fid : fd.service_idx;
        if (pidx >= kMaxPipes || !g_pipes[pidx].active) {
            return abi::kErrBadFd;
        }
        Pipe& p = g_pipes[pidx];
        if (fd.kind == FdKind::kPipeWrite && p.read_open == 0) return abi::kErrReset;
        uint8_t tmp[128];
        uint32_t n = sqe.len;
        if (n > sizeof(tmp)) n = sizeof(tmp);
        const uint32_t avail = kPipeBufCap - (p.tail - p.head);
        if (n > avail) n = avail;
        if (n == 0) return abi::kErrAgain;
        if (!g_hal->copy_from_user(tmp, static_cast<hal::VirtAddr>(sqe.addr), n)) {
            return abi::kErrPerm;
        }
        for (uint32_t i = 0; i < n; ++i) {
            p.buf[p.tail % kPipeBufCap] = tmp[i];
            ++p.tail;
        }
        if (fd.kind == FdKind::kSocket && sqe.aux[0] != 0) {
            const uint32_t pshm = static_cast<uint32_t>(sqe.aux[0]);
            if (!shm_can_access(g_current_idx, pshm)) return abi::kErrPerm;
            p.passed_shm = pshm;
        }
        wake_pipe_waiters(static_cast<uint8_t>(pidx), 1);
        return static_cast<int32_t>(n);
    }
    if (fd.kind != FdKind::kService || fd.service_idx >= kMaxServices || !g_services[fd.service_idx].active) {
        return abi::kErrInval;
    }

    ServiceEndpoint& svc = g_services[fd.service_idx];
    abi::IpcMsg msg{};
    msg.req_id = g_next_req_id++;
    msg.client_id = t->id;
    msg.client_uid = t->uid;
    msg.client_gid = t->gid;
    msg.op = static_cast<uint32_t>(abi::OpCode::kWrite);
    msg.file_offset = sqe.aux[1];
    msg.fid = fd.server_fid;

    if ((sqe.flags & abi::kSqeFlagShm) != 0) {
        const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
        if (!validate_shm_range(shm_id, sqe.offset, sqe.len)) {
            return abi::kErrInval;
        }
        svc.last_client_slot = g_current_idx;
        if (svc.remote_cpu != 0) {
            g_shm_allowed_mask[shm_id - 1u] |= kShmAllowCore1;
        } else {
            shm_grant(svc.owner_task_idx, shm_id);
        }
        msg.len = sqe.len;
        msg.shm_id = shm_id;
        msg.shm_offset = static_cast<uint32_t>(sqe.offset);
        if (svc.remote_cpu != 0) {
            if (!g_xcore_to_core1.push(msg)) return abi::kErrAgain;
            ++g_zero_copy_writes;
            g_hal->ipi_send(g_sec_cpu_id);
        } else {
            if (svc.tail - svc.head >= kServiceQueueCap) {
                return abi::kErrAgain;
            }
            svc.queue[svc.tail % kServiceQueueCap] = msg;
            ++g_zero_copy_writes;
            ++svc.tail;
            wake_service_waiters(fd.service_idx);
        }
        if ((sqe.flags & abi::kSqeFlagWaitReply) != 0) {
            t->state = TaskState::kBlocked;
            t->blocked_svc_idx = -1;
            t->blocked_req_id = msg.req_id;
            t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
            t->blocked_needs_reply = true;
            t->blocked_deadline_ticks = service_is_streaming(svc) ? 0 : (g_timer_ticks + kIpcReplyTimeoutTicks);
            t->blocked_xcore = (svc.remote_cpu != 0);
            t->pending_ipc_done = false;
            t->pending_ipc_op = static_cast<uint8_t>(abi::OpCode::kWrite);
            *should_resched = true;
            return abi::kErrAgain;
        }
        return static_cast<int32_t>(sqe.len);
    }

    uint32_t len = sqe.len;
    if (len > sizeof(abi::IpcMsg::data)) {
        len = sizeof(abi::IpcMsg::data);
    }
    msg.len = len;
    msg.shm_id = 0;
    msg.shm_offset = 0;
    if (len > 0 && !g_hal->copy_from_user(msg.data, static_cast<hal::VirtAddr>(sqe.addr), len)) {
        return abi::kErrPerm;
    }
    if (svc.remote_cpu != 0) {
        if (!g_xcore_to_core1.push(msg)) return abi::kErrAgain;
        g_hal->ipi_send(g_sec_cpu_id);
    } else {
        if (svc.tail - svc.head >= kServiceQueueCap) {
            return abi::kErrAgain;
        }
        svc.queue[svc.tail % kServiceQueueCap] = msg;
        ++svc.tail;
        wake_service_waiters(fd.service_idx);
    }
    if ((sqe.flags & abi::kSqeFlagWaitReply) != 0) {
        t->state = TaskState::kBlocked;
        t->blocked_svc_idx = -1;
        t->blocked_req_id = msg.req_id;
        t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
        t->blocked_needs_reply = true;
        t->blocked_deadline_ticks = service_is_streaming(svc) ? 0 : (g_timer_ticks + kIpcReplyTimeoutTicks);
        t->blocked_xcore = (svc.remote_cpu != 0);
        t->pending_ipc_done = false;
        t->pending_ipc_op = static_cast<uint8_t>(abi::OpCode::kWrite);
        *should_resched = true;
        return abi::kErrAgain;
    }
    return static_cast<int32_t>(len);
}

int32_t handle_read(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == static_cast<uint8_t>(abi::OpCode::kRead)) {
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        if (t->pending_ipc_status < 0) return t->pending_ipc_status;
        if (t->pending_ipc_status > 0 || (sqe.flags & abi::kSqeFlagWaitReply) != 0) return t->pending_ipc_status;
        return static_cast<int32_t>(sqe.len);
    }
    if (sqe.handle >= kMaxFds || t->fds[sqe.handle].kind == FdKind::kNone) {
        return abi::kErrBadFd;
    }
    const FdEntry& fd = t->fds[sqe.handle];
    if ((fd.flags & abi::kOpenRead) == 0) {
        return abi::kErrPerm;
    }
    if (fd.kind == FdKind::kPipeRead || fd.kind == FdKind::kSocket) {
        if (fd.service_idx >= kMaxPipes || !g_pipes[fd.service_idx].active) {
            return abi::kErrBadFd;
        }
        Pipe& p = g_pipes[fd.service_idx];
        const uint32_t avail = p.tail - p.head;
        if (avail == 0) {
            if (p.write_open == 0) return 0;
            t->state = TaskState::kBlocked;
            t->blocked_pipe_idx = static_cast<int32_t>(fd.service_idx);
            t->blocked_pipe_dir = 1;
            *should_resched = true;
            return abi::kErrAgain;
        }
        uint8_t tmp[128];
        uint32_t n = sqe.len;
        if (n > sizeof(tmp)) n = sizeof(tmp);
        if (n > avail) n = avail;
        for (uint32_t i = 0; i < n; ++i) {
            tmp[i] = p.buf[p.head % kPipeBufCap];
            ++p.head;
        }
        if (fd.kind == FdKind::kSocket && sqe.aux[0] != 0) {
            const uint32_t pshm = p.passed_shm;
            p.passed_shm = 0;
            if (pshm != 0) shm_grant(g_current_idx, pshm);
            g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &pshm, sizeof(pshm));
        }
        wake_pipe_waiters(fd.service_idx, 2);
        if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), tmp, n)) {
            return abi::kErrPerm;
        }
        return static_cast<int32_t>(n);
    }
    if (fd.kind == FdKind::kTicks) {
        if (sqe.len < sizeof(uint64_t)) {
            return abi::kErrInval;
        }
        uint64_t ticks = g_timer_ticks;
        if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &ticks, sizeof(ticks))) {
            return abi::kErrPerm;
        }
        return static_cast<int32_t>(sizeof(ticks));
    }
    if (fd.kind == FdKind::kProcFds) {
        Task* target = find_task_by_id(fd.server_fid);
        if (!target) return abi::kErrNoEnt;
        kern::String out;
        for (size_t i = 0; i < kMaxFds; ++i) {
            const FdKind k = target->fds[i].kind;
            if (k == FdKind::kNone) continue;
            if (!out.empty()) out += ' ';
            out.fmt("%u:", static_cast<unsigned int>(i));
            if (k == FdKind::kService && target->fds[i].service_idx < kMaxServices) {
                out.fmt("svc(%s)", g_services[target->fds[i].service_idx].path);
            } else if (k == FdKind::kTicks) { out += "ticks"; }
            else if (k == FdKind::kPipeRead) { out += "pipe-r"; }
            else if (k == FdKind::kPipeWrite) { out += "pipe-w"; }
            else if (k == FdKind::kSocket) { out += "sock"; }
            else { out += "vfs"; }
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcTop) {
        kern::String out;
        for (size_t i = 0; i < g_task_count; ++i) {
            if (g_tasks[i].state == TaskState::kUnused || g_tasks[i].state == TaskState::kExited) continue;
            if (!out.empty()) out += ' ';
            uint32_t nfd = 0;
            for (size_t f = 0; f < kMaxFds; ++f) {
                if (g_tasks[i].fds[f].kind != FdKind::kNone) ++nfd;
            }
            out.fmt("#%u:%s(%c,t=%u,sw=%u,pg=%u,fds=%u)",
                    g_tasks[i].id, g_tasks[i].name,
                    g_tasks[i].state == TaskState::kRunnable ? 'R' : 'B',
                    g_tasks[i].cpu_ticks, g_tasks[i].switches,
                    static_cast<uint32_t>(g_tasks[i].owned_page_count), nfd);
        }
        if (abi::atomic_load_acq(&g_core1_online) != 0) {
            out.fmt(" c1(t=%u,ran=%u)", static_cast<uint32_t>(g_c1.timer_ticks), g_c1_tasks_run);
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcMeminfo) {
        uint32_t shm_active = 0;
        for (size_t i = 0; i < g_shm_count && i < kMaxShmObjects; ++i) {
            if (g_shm_pages[i] != 0) ++shm_active;
        }
        uint32_t active_tasks = 0;
        for (size_t i = 0; i < g_task_count; ++i) {
            if (g_tasks[i].state == TaskState::kRunnable || g_tasks[i].state == TaskState::kBlocked) ++active_tasks;
        }
        kern::String out;
        out.fmt("free_pages=%llu total_pages=%llu shm_active=%u c1_cache=%u tasks=%u cow=%u demand=%u pt=%u stack=%u",
                static_cast<unsigned long long>(g_pmm.free_pages()),
                static_cast<unsigned long long>(g_pmm.total_usable_bytes() >> 12),
                shm_active, static_cast<uint32_t>(g_c1_pmm.count), active_tasks,
                g_cow_faults, g_demand_faults, g_pt_pages_alloc, g_stack_grows);
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcCwd) {
        return emit_read_result(sqe, t->cwd, t->cwd_len);
    }
    if (fd.kind == FdKind::kProcArgs) {
        return emit_read_result(sqe, t->args, t->args_len, false);
    }
    if (fd.kind == FdKind::kProcEnv) {
        return emit_read_result(sqe, t->env, t->env_len);
    }
    if (fd.kind == FdKind::kBootElf) {
        if (fd.server_fid >= g_boot->module_count) return abi::kErrNoEnt;
        const hal::BootModule* mod = &g_boot->modules[fd.server_fid];
        const size_t off = static_cast<size_t>(sqe.aux[1]);
        if (off >= mod->size) return 0;
        return emit_read_chunk(sqe, mod->data + off, mod->size - off, false);
    }
    if (fd.kind == FdKind::kDevBus) {
        kern::String out;
        out.fmt("cons(kind=%u", g_boot->console_kind);
        if (g_boot->console_phys != 0) out.fmt(",mmio=0x%llx", static_cast<unsigned long long>(g_boot->console_phys));
        else if (g_boot->console_io_port != 0) out.fmt(",io=0x%x", g_boot->console_io_port);
        out.fmt(",irq=%u)", g_boot->console_irq);
        if (g_boot->blk_mmio_phys != 0 || g_boot->blk_io_port != 0) {
            if (g_boot->blk_mmio_phys != 0) out.fmt(" virtio-blk(mmio=0x%llx,irq=%u)", static_cast<unsigned long long>(g_boot->blk_mmio_phys), g_boot->blk_irq);
            else out.fmt(" virtio-blk(pci_io=0x%x,irq=%u)", g_boot->blk_io_port, g_boot->blk_irq);
        } else {
            for (size_t i = 0; i < g_pci_dev_count; ++i) {
                const PciDevice& d = g_pci_devs[i];
                if (d.vendor == abi::kPciVendVirtio &&
                    (d.device == abi::kPciDevVirtioBlkLegacy || d.device == abi::kPciDevVirtioBlkModern)) {
                    out.fmt(" virtio-blk(pci=0x%llx,irq=%u)", static_cast<unsigned long long>(d.bar0_addr), d.irq);
                    break;
                }
            }
        }
        if (g_boot->net_mmio_phys != 0 || g_boot->net_io_port != 0) {
            if (g_boot->net_mmio_phys != 0) out.fmt(" virtio-net(mmio=0x%llx,irq=%u)", static_cast<unsigned long long>(g_boot->net_mmio_phys), g_boot->net_irq);
            else out.fmt(" virtio-net(pci_io=0x%x,irq=%u)", g_boot->net_io_port, g_boot->net_irq);
        } else {
            for (size_t i = 0; i < g_pci_dev_count; ++i) {
                const PciDevice& d = g_pci_devs[i];
                if (d.vendor == abi::kPciVendVirtio &&
                    (d.device == abi::kPciDevVirtioNetLegacy || d.device == abi::kPciDevVirtioNetModern)) {
                    out.fmt(" virtio-net(pci=0x%llx,irq=%u)", static_cast<unsigned long long>(d.bar0_addr), d.irq);
                    break;
                }
                if (d.vendor == abi::kPciVendIntel && d.device == abi::kPciDevIntelE1000) {
                    out.fmt(" e1000-net(pci=0x%llx,irq=%u)", static_cast<unsigned long long>(d.bar0_addr), d.irq);
                    break;
                }
            }
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevKlog) {
        const size_t off = static_cast<size_t>(sqe.aux[1]);
        const size_t avail = (off < g_klog_len) ? (g_klog_len - off) : 0;
        size_t copy_len = (avail < sqe.len) ? avail : sqe.len;
        char tmp[512];
        if (copy_len > sizeof(tmp)) copy_len = sizeof(tmp);
        for (size_t i = 0; i < copy_len; ++i) {
            tmp[i] = g_klog[(g_klog_head + off + i) % kKlogCap];
        }
        return emit_read_chunk(sqe, tmp, copy_len, true);
    }
    if (fd.kind == FdKind::kDevNull) {
        if ((sqe.flags & abi::kSqeFlagShm) != 0 && sqe.len > 0) {
            const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
            if (validate_shm_range(shm_id, sqe.offset, 1u)) {
                const char nul = '\0';
                shm_write_bytes(shm_id, sqe.offset, &nul, 1);
            }
        }
        return 0;
    }
    if (fd.kind == FdKind::kDevZero) {
        static const uint8_t kZeros[256]{};
        size_t rem = (sqe.len > g_boot->page_size) ? g_boot->page_size : sqe.len;
        if ((sqe.flags & abi::kSqeFlagShm) != 0) {
            const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
            if (!validate_shm_range(shm_id, sqe.offset, static_cast<uint32_t>(rem))) return abi::kErrInval;
            size_t done = 0;
            while (done < rem) {
                const size_t c = (rem - done > sizeof(kZeros)) ? sizeof(kZeros) : (rem - done);
                shm_write_bytes(shm_id, sqe.offset + done, kZeros, c);
                done += c;
            }
            return static_cast<int32_t>(rem);
        }
        size_t done = 0;
        while (done < rem) {
            const size_t c = (rem - done > sizeof(kZeros)) ? sizeof(kZeros) : (rem - done);
            if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr + done), kZeros, c)) return abi::kErrPerm;
            done += c;
        }
        return static_cast<int32_t>(rem);
    }
    if (fd.kind == FdKind::kProcUptime) {
        const uint64_t ms = g_timer_ticks * 10ULL;
        const uint64_t sec = abi::divmod_u64_u32(ms, 1000u, nullptr);
        kern::String out;
        out.fmt("uptime_s=%llu uptime_ms=%llu ticks=%llu\n",
                static_cast<unsigned long long>(sec),
                static_cast<unsigned long long>(ms),
                static_cast<unsigned long long>(g_timer_ticks));
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcRtc) {
        const uint64_t now = g_rtc_base_secs + abi::divmod_u64_u32(g_timer_ticks, 100u, nullptr);
        kern::String out;
        out.fmt("%llu\n", static_cast<unsigned long long>(now));
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcCpuinfo) {
        kern::String out;
        out.fmt("arch=%s platform=%s cpus=%u online=%u page_size=%u acpi=%u tlb_shootdowns=%u\n",
                g_boot->arch_name ? g_boot->arch_name : "unknown",
                g_boot->platform_name ? g_boot->platform_name : "unknown",
                g_boot->cpu_count, g_online_cpu_count, g_boot->page_size,
                (g_boot->acpi_lapic_base != 0 || g_boot->acpi_ecam_base != 0) ? 1u : 0u,
                g_tlb_shootdowns);
#if defined(__i386__) || defined(__x86_64__)
        auto cpuid = [](uint32_t leaf, uint32_t sub, uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
            asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(sub));
        };
        uint32_t max_basic = 0, vb = 0, vc = 0, vd = 0;
        cpuid(0, 0, max_basic, vb, vc, vd);
        char vendor[13]{};
        for (int i = 0; i < 4; ++i) {
            vendor[i]     = static_cast<char>((vb >> (i * 8)) & 0xFFu);
            vendor[4 + i] = static_cast<char>((vd >> (i * 8)) & 0xFFu);
            vendor[8 + i] = static_cast<char>((vc >> (i * 8)) & 0xFFu);
        }
        out.fmt("vendor_id       : %s\n", vendor);

        uint32_t max_ext = 0, e0b = 0, e0c = 0, e0d = 0;
        cpuid(0x80000000u, 0, max_ext, e0b, e0c, e0d);
        if (max_ext >= 0x80000004u) {
            char brand[49]{};
            for (uint32_t l = 0; l < 3; ++l) {
                uint32_t r[4]{};
                cpuid(0x80000002u + l, 0, r[0], r[1], r[2], r[3]);
                for (int w = 0; w < 4; ++w) {
                    for (int k = 0; k < 4; ++k) {
                        brand[l * 16 + w * 4 + k] = static_cast<char>((r[w] >> (k * 8)) & 0xFFu);
                    }
                }
            }
            const char* bp = brand;
            while (*bp == ' ') ++bp;
            out.fmt("model name      : %s\n", bp);
        }
        uint32_t f1a = 0, f1b = 0, f1c = 0, f1d = 0;
        if (max_basic >= 1u) {
            cpuid(1, 0, f1a, f1b, f1c, f1d);
            const uint32_t stepping = f1a & 0xFu;
            const uint32_t base_mod = (f1a >> 4) & 0xFu;
            const uint32_t base_fam = (f1a >> 8) & 0xFu;
            const uint32_t ext_mod  = (f1a >> 16) & 0xFu;
            const uint32_t ext_fam  = (f1a >> 20) & 0xFFu;
            const uint32_t fam = (base_fam == 15u) ? (base_fam + ext_fam) : base_fam;
            const uint32_t mod = (base_fam == 6u || base_fam == 15u) ? ((ext_mod << 4) | base_mod) : base_mod;
            out.fmt("cpu family      : %u  model: %u  stepping: %u", fam, mod, stepping);
            if ((f1d & (1u << 19)) != 0u) out.fmt("  clflush: %uB", ((f1b >> 8) & 0xFFu) * 8u);
            out.fmt("  apic_id: %u\n", (f1b >> 24) & 0xFFu);
        }
        if (max_ext >= 0x80000005u) {
            uint32_t a5 = 0, b5 = 0, c5 = 0, d5 = 0;
            cpuid(0x80000005u, 0, a5, b5, c5, d5);
            const uint32_t l1d_kb = (c5 >> 24) & 0xFFu;
            const uint32_t l1i_kb = (d5 >> 24) & 0xFFu;
            if (l1d_kb != 0 || l1i_kb != 0) {
                out.fmt("cache L1        : %u KB data, %u KB inst\n", l1d_kb, l1i_kb);
            }
        }
        if (max_ext >= 0x80000006u) {
            uint32_t a6 = 0, b6 = 0, c6 = 0, d6 = 0;
            cpuid(0x80000006u, 0, a6, b6, c6, d6);
            const uint32_t l2_kb = (c6 >> 16) & 0xFFFFu;
            const uint32_t l2_line = c6 & 0xFFu;
            if (l2_kb != 0) {
                out.fmt("cache L2        : %u KB", l2_kb);
                if (l2_line != 0) out.fmt(" (line %uB)", l2_line);
                out += '\n';
            }
        }
        uint32_t e1a = 0, e1b = 0, e1c = 0, e1d = 0;
        if (max_ext >= 0x80000001u) cpuid(0x80000001u, 0, e1a, e1b, e1c, e1d);
        if (max_basic >= 1u) {
            out += "flags           :";
            auto flag = [&](bool on, const char* name) { if (on) { out += ' '; out += name; } };
            flag(f1d & (1u << 0),  "fpu");
            flag(f1d & (1u << 1),  "vme");
            flag(f1d & (1u << 2),  "de");
            flag(f1d & (1u << 3),  "pse");
            flag(f1d & (1u << 4),  "tsc");
            flag(f1d & (1u << 5),  "msr");
            flag(f1d & (1u << 6),  "pae");
            flag(f1d & (1u << 7),  "mce");
            flag(f1d & (1u << 8),  "cx8");
            flag(f1d & (1u << 9),  "apic");
            flag(f1d & (1u << 11), "sep");
            flag(f1d & (1u << 12), "mtrr");
            flag(f1d & (1u << 13), "pge");
            flag(f1d & (1u << 14), "mca");
            flag(f1d & (1u << 15), "cmov");
            flag(f1d & (1u << 16), "pat");
            flag(f1d & (1u << 17), "pse36");
            flag(f1d & (1u << 19), "clflush");
            flag(f1d & (1u << 22), "acpi");
            flag(f1d & (1u << 23), "mmx");
            flag(f1d & (1u << 24), "fxsr");
            flag(f1d & (1u << 25), "sse");
            flag(f1d & (1u << 26), "sse2");
            flag(f1d & (1u << 28), "htt");
            flag(f1c & (1u << 0),  "sse3");
            flag(f1c & (1u << 1),  "pclmulqdq");
            flag(f1c & (1u << 9),  "ssse3");
            flag(f1c & (1u << 12), "fma");
            flag(f1c & (1u << 13), "cx16");
            flag(f1c & (1u << 19), "sse4_1");
            flag(f1c & (1u << 20), "sse4_2");
            flag(f1c & (1u << 21), "x2apic");
            flag(f1c & (1u << 22), "movbe");
            flag(f1c & (1u << 23), "popcnt");
            flag(f1c & (1u << 25), "aes");
            flag(f1c & (1u << 26), "xsave");
            flag(f1c & (1u << 28), "avx");
            flag(f1c & (1u << 29), "f16c");
            flag(f1c & (1u << 30), "rdrand");
            flag(f1c & (1u << 31), "hypervisor");
            flag(e1d & (1u << 11), "syscall");
            flag(e1d & (1u << 20), "nx");
            flag(e1d & (1u << 22), "mmxext");
            flag(e1d & (1u << 26), "pdpe1gb");
            flag(e1d & (1u << 27), "rdtscp");
            flag(e1d & (1u << 29), "lm");
            flag(e1d & (1u << 30), "3dnowext");
            flag(e1d & (1u << 31), "3dnow");
            flag(e1c & (1u << 0),  "lahf_lm");
            flag(e1c & (1u << 2),  "svm");
            flag(e1c & (1u << 5),  "lzcnt");
            flag(e1c & (1u << 6),  "sse4a");
            out += '\n';
        }
#endif
        if (g_boot->acpi_lapic_base != 0 || g_boot->acpi_ioapic_base != 0 ||
            g_boot->acpi_ecam_base != 0 || g_boot->acpi_hpet_hz != 0) {
            out += "hardware        :";
            if (g_boot->acpi_lapic_base != 0)  out.fmt(" lapic=0x%llx", static_cast<unsigned long long>(g_boot->acpi_lapic_base));
            if (g_boot->acpi_ioapic_base != 0) out.fmt(" ioapic=0x%llx", static_cast<unsigned long long>(g_boot->acpi_ioapic_base));
            if (g_boot->acpi_ecam_base != 0)   out.fmt(" ecam=0x%llx", static_cast<unsigned long long>(g_boot->acpi_ecam_base));
            if (g_boot->acpi_hpet_hz != 0)     out.fmt(" hpet_hz=%llu", static_cast<unsigned long long>(g_boot->acpi_hpet_hz));
            out += '\n';
        }
        for (uint32_t c = 0; c < hal::kMaxCpus; ++c) {
            if ((g_online_cpu_mask & (1u << c)) == 0) continue;
            if (c == g_boot->boot_cpu_id) {
                out.fmt("cpu%u: ticks=%llu switches=%u ipc=%u\n",
                        c, static_cast<unsigned long long>(g_timer_ticks), g_context_switches, g_ipc_replies);
            } else if (c == g_sec_cpu_id) {
                out.fmt("cpu%u: ticks=%u switches=%u tasks=%u ipi=%u tlb=%u\n",
                        c, g_c1.timer_ticks, g_c1.switches, g_c1_tasks_run, g_core1_ipi_count, g_c1_tlb_flushes);
            } else {
                out.fmt("cpu%u: ticks=%u switches=%u syscalls=%u tasks=%u ipi=%u tlb=%u\n",
                        c, g_cpus[c].timer_ticks, g_cpus[c].switches, g_cpus[c].syscalls,
                        g_cpus[c].tasks_run, g_cpus[c].ipi_pongs, g_cpus[c].tlb_flushes);
            }
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcCmdline) {
        kern::String out;
        if (g_boot && g_boot->cmdline && g_boot->cmdline[0]) out += g_boot->cmdline;
        out += '\n';
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevAcpi) {
        kern::String out;
        if (g_boot->acpi_lapic_base != 0 || g_boot->acpi_ecam_base != 0 ||
            g_boot->acpi_pm1a_cnt != 0 || g_boot->acpi_hpet_base != 0) {
            out.fmt("acpi=ok cpus=%u lapic=0x%llx ioapic=0x%llx hpet=0x%llx",
                    g_boot->acpi_cpu_count ? g_boot->acpi_cpu_count : g_boot->cpu_count,
                    static_cast<unsigned long long>(g_boot->acpi_lapic_base),
                    static_cast<unsigned long long>(g_boot->acpi_ioapic_base),
                    static_cast<unsigned long long>(g_boot->acpi_hpet_base));
            if (g_boot->acpi_hpet_hz != 0) {
                out.fmt(" hpet_hz=%llu", static_cast<unsigned long long>(g_boot->acpi_hpet_hz));
            }
            out.fmt(" ecam=0x%llx bus=0..%u pm1a=0x%llx",
                    static_cast<unsigned long long>(g_boot->acpi_ecam_base),
                    g_boot->acpi_ecam_end_bus,
                    static_cast<unsigned long long>(g_boot->acpi_pm1a_cnt));
            if (g_boot->acpi_s5_valid) out.fmt(" s5=%u", g_boot->acpi_s5_typa);
            out.fmt(" aml_objs=%u prt=%u\n", g_boot->acpi_aml_nodes, g_boot->acpi_prt_count);
        } else {
            out.fmt("acpi=none cpus=%u\n", g_boot->cpu_count);
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevPci) {
        kern::String out;
        if (g_pci_dev_count == 0) {
            out += "none\n";
        } else {
            for (size_t i = 0; i < g_pci_dev_count; ++i) {
                const PciDevice& d = g_pci_devs[i];
                out.fmt("%02x:%02x.%u %04x:%04x cls=%02x:%02x bar0=0x",
                        d.bus, d.slot, d.func, d.vendor, d.device, d.cls, d.sub);
                if (d.bar0_addr > 0xFFFFFFFFULL) {
                    out.fmt("%08x", static_cast<uint32_t>(d.bar0_addr >> 32));
                }
                out.fmt("%08x(%s", static_cast<uint32_t>(d.bar0_addr & 0xFFFFFFFFu),
                        d.bar0_is_io ? "io" : "mmio");
                if (d.bar0_size != 0) out.fmt(",%u", d.bar0_size);
                if (d.msi_cap != 0) out += ",msi";
                if (d.msix_cap != 0) out += ",msix";
                out.fmt(") irq=%u bm=%u drv=%s name=%s\n",
                        d.irq, ((d.cmd & abi::kPciCmdBusMaster) != 0) ? 1u : 0u,
                        d.driver[0] != '\0' ? d.driver : "none",
                        abi::pci_device_name(d.vendor, d.device, d.cls, d.sub));
            }
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevUrandom) {
        // M6: ChaCha20 CSPRNG seeded from timer, RTC, and scheduler jitter.
        static uint32_t key[8]{};
        static uint32_t ctr = 0;
        static bool seeded = false;
        auto rotl32 = [](uint32_t v, int n) -> uint32_t { return (v << n) | (v >> (32 - n)); };
        auto qr = [&](uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
            a += b; d ^= a; d = rotl32(d, 16);
            c += d; b ^= c; b = rotl32(b, 12);
            a += b; d ^= a; d = rotl32(d, 8);
            c += d; b ^= c; b = rotl32(b, 7);
        };
        auto chacha_block = [&](uint32_t out[16]) {
            uint32_t st[16] = {
                0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u,
                key[0], key[1], key[2], key[3], key[4], key[5], key[6], key[7],
                ctr++, static_cast<uint32_t>(g_hal->timer_now()),
                static_cast<uint32_t>(g_context_switches), static_cast<uint32_t>(g_timer_ticks),
            };
            for (int i = 0; i < 16; ++i) out[i] = st[i];
            for (int r = 0; r < 10; ++r) {
                qr(out[0], out[4], out[8],  out[12]); qr(out[1], out[5], out[9],  out[13]);
                qr(out[2], out[6], out[10], out[14]); qr(out[3], out[7], out[11], out[15]);
                qr(out[0], out[5], out[10], out[15]); qr(out[1], out[6], out[11], out[12]);
                qr(out[2], out[7], out[8],  out[13]); qr(out[3], out[4], out[9],  out[14]);
            }
            for (int i = 0; i < 16; ++i) out[i] += st[i];
        };
        if (!seeded) {
            uint64_t t0 = g_hal->timer_now();
            uint64_t ep = g_hal->rtc_read_epoch ? g_hal->rtc_read_epoch() : 0x517cc1b727220a95ULL;
            key[0] = static_cast<uint32_t>(t0); key[1] = static_cast<uint32_t>(t0 >> 32);
            key[2] = static_cast<uint32_t>(ep); key[3] = static_cast<uint32_t>(ep >> 32);
            key[4] = g_context_switches ^ 0x9e3779b9u;
            key[5] = static_cast<uint32_t>(g_timer_ticks) ^ 0x7f4a7c15u;
            key[6] = t->id ^ 0xbf58476du;
            key[7] = g_ipc_replies ^ 0x94d049bbu;
            seeded = true;
        }
        key[0] ^= static_cast<uint32_t>(g_hal->timer_now());
        key[1] ^= g_context_switches;
        const size_t n = (sqe.len > 256) ? 256 : sqe.len;
        uint8_t rbuf[256];
        size_t pos = 0;
        while (pos < n) {
            uint32_t blk[16];
            chacha_block(blk);
            for (size_t w = 0; w < 16 && pos < n; ++w) {
                for (size_t b = 0; b < 4 && pos < n; ++b) {
                    rbuf[pos++] = static_cast<uint8_t>((blk[w] >> (b * 8)) & 0xFFu);
                }
            }
        }
        // Fast key erasure (forward secrecy).
        uint32_t rk[16];
        chacha_block(rk);
        for (int i = 0; i < 8; ++i) key[i] = rk[i];
        return emit_read_chunk(sqe, rbuf, n, false);
    }
    if (fd.kind == FdKind::kDevRtc) {
        const uint64_t epoch = g_hal->rtc_read_epoch ? g_hal->rtc_read_epoch() : 1767225600ULL;
        uint32_t sec_of_day = 0;
        uint64_t days = abi::divmod_u64_u32(epoch, 86400u, &sec_of_day);
        // Clamp to 1 billion years (2,500,000 Gregorian 400-year cycles) to prevent u32 year overflow.
        constexpr uint64_t kMaxRtcDays = 365242500000ULL;
        if (days > kMaxRtcDays) days = kMaxRtcDays;
        const uint32_t hour = sec_of_day / 3600u, min  = (sec_of_day % 3600u) / 60u;
        const uint32_t sec  = sec_of_day % 60u;
        uint32_t rem_days = 0;
        const uint64_t cycles400 = abi::divmod_u64_u32(days, 146097u, &rem_days);
        uint32_t year = 1970u + static_cast<uint32_t>(cycles400) * 400u;
        auto is_leap = [](uint32_t y) { return ((y % 4u) == 0u && (y % 100u) != 0u) || ((y % 400u) == 0u); };
        for (uint32_t iter = 0; iter < 400u; ++iter) {
            const uint32_t dy = is_leap(year) ? 366u : 365u;
            if (rem_days < dy) break;
            rem_days -= dy;
            ++year;
        }
        static constexpr uint8_t kMd[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        uint32_t month = 1u;
        for (size_t m = 0; m < 12; ++m) {
            uint32_t dm = kMd[m];
            if (m == 1 && is_leap(year)) ++dm;
            if (rem_days < dm) break;
            rem_days -= dm;
            ++month;
        }
        const uint32_t day = rem_days + 1u;

        kern::String out;
        out.fmt("epoch=%llu %u-%02u-%02u %02u:%02u:%02u UTC",
                static_cast<unsigned long long>(epoch), year, month, day, hour, min, sec);
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevTime) {
        const uint64_t ticks = g_timer_ticks, now = g_hal->timer_now();
        const uint32_t hz_khz = static_cast<uint32_t>(abi::divmod_u64_u32(g_boot->timer_freq_hz, 1000u, nullptr));
        const uint64_t us = (hz_khz > 0) ? abi::divmod_u64_u32(now * 1000ULL, hz_khz, nullptr) : (ticks * 10000ULL);
        kern::String out;
        out.fmt("uptime_ms=%llu ticks=%llu us=%llu",
                static_cast<unsigned long long>(ticks * 10ULL),
                static_cast<unsigned long long>(ticks),
                static_cast<unsigned long long>(us));
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcStatus) {
        Task* target = find_task_by_id(fd.server_fid);
        if (!target) return abi::kErrNoEnt;
        const char st = (target->state == TaskState::kRunnable) ? 'R'
                      : (target->state == TaskState::kBlocked)  ? 'B'
                      : (target->state == TaskState::kStopped)  ? 'T'
                      : (target->state == TaskState::kExited)   ? 'Z' : '?';
        kern::String out;
        out.fmt("pid=%u name=%s state=%c core=0 pages=%u caps=0x%x uid=%u gid=%u nice=%d aff=0x%x",
                target->id, target->name, st, static_cast<uint32_t>(target->owned_page_count),
                target->caps, target->uid, target->gid, static_cast<int>(target->nice),
                target->cpu_affinity);
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kVfsDir) {
        kern::String out;
        auto list_svc_prefix = [&](const char* pfx, size_t pfx_len) {
            for (size_t i = 0; i < kMaxServices; ++i) {
                if (!g_services[i].active) continue;
                if (!prefix_matches(g_services[i].path, g_services[i].path_len, pfx, pfx_len)) continue;
                const char* sub = g_services[i].path + pfx_len + 1;
                if (!out.empty()) out += ' ';
                out += sub;
                if (g_services[i].is_prefix) out += '/';
            }
        };
        if (fd.server_fid == 0) { // /proc
            out += "ps mounts args env cwd meminfo top uptime cpuinfo cmdline rtc";
            list_svc_prefix("/proc", 5);
            for (size_t i = 0; i < g_task_count; ++i) {
                if (g_tasks[i].state != TaskState::kUnused) {
                    out.fmt(" %u/", g_tasks[i].id);
                }
            }
        } else if (fd.server_fid == 1) { // /proc/<pid>
            out += "status fds";
        } else if (fd.server_fid == 2) { // /dev
            list_svc_prefix("/dev", 4);
            if (!out.empty()) out += ' ';
            out += "ticks time bus klog rtc pci acpi null zero urandom power";
            if (abi::atomic_load_acq(&g_core1_online) != 0) out += " remote";
        } else if (fd.server_fid == 3) { // /net
            list_svc_prefix("/net", 4);
        } else if (fd.server_fid == 4) { // /tmp
            list_svc_prefix("/tmp", 4);
        } else if (fd.server_fid == 5) { // /etc
            list_svc_prefix("/etc", 4);
        } else if (fd.server_fid == 6) { // /boot
            for (uint32_t i = 0; i < g_boot->module_count; ++i) {
                if (i > 0) out += ' ';
                out += g_boot->modules[i].name;
            }
        } else if (fd.server_fid == 7) { // /
            out += "boot/ dev/ etc/ ";
            for (const auto& svc : g_services) {
                if (svc.active && svc.is_prefix && str_eq(svc.path, svc.path_len, "/ext2")) {
                    out += "ext2/ ";
                    break;
                }
            }
            out += "fs/ net/ proc/ srv/ tmp/";
        } else if (fd.server_fid == 8) { // /srv
            static constexpr const char* kSrvNames[] = {"cons", "blk", "fs", "net", "tmpfs", "svc"};
            bool first = true;
            for (const char* sn : kSrvNames) {
                kern::String full("/srv/");
                full += sn;
                const char* tgt = nullptr;
                size_t tlen = 0;
                if (resolve_srv_target(full.c_str(), full.size(), &tgt, &tlen)) {
                    if (!first) out += ' ';
                    out += sn;
                    first = false;
                }
            }
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcMounts) {
        kern::String out;
        for (size_t i = 0; i < kMaxServices; ++i) {
            if (!g_services[i].active) continue;
            const char* src = "srv";
            if (g_services[i].owner_task_idx < g_task_count && g_tasks[g_services[i].owner_task_idx].name[0] != '\0') {
                src = g_tasks[g_services[i].owner_task_idx].name;
            }
            const char* fstype = g_services[i].is_prefix ? "p9fs" : "devfs";
            if (str_eq(g_services[i].path, g_services[i].path_len, "/ext2")) fstype = "ext2";
            else if (str_eq(g_services[i].path, g_services[i].path_len, "/fat")) fstype = "vfat";
            else if (str_eq(g_services[i].path, g_services[i].path_len, "/nfs")) fstype = "nfs4";
            else if (str_eq(g_services[i].path, g_services[i].path_len, "/tmp")) fstype = "tmpfs";
            else if (str_eq(g_services[i].path, g_services[i].path_len, "/fs")) fstype = "ramfs";
            out.fmt("%s %s %s %s 0 0\n", src, g_services[i].path, fstype,
                    g_services[i].remote_cpu != 0 ? "rw,c1" : "rw");
        }
        out += "proc /proc procfs ro 0 0\n";
        out += "dev /dev devfs rw 0 0\n";
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcPs) {
        kern::String out;
        for (size_t i = 0; i < g_task_count; ++i) {
            if (g_tasks[i].state == TaskState::kUnused) continue;
            const char st = (g_tasks[i].state == TaskState::kRunnable) ? 'R'
                          : (g_tasks[i].state == TaskState::kBlocked)  ? 'B'
                          : (g_tasks[i].state == TaskState::kStopped)  ? 'T'
                          : (g_tasks[i].state == TaskState::kExited)   ? 'Z' : '?';
            if (!out.empty()) out += ' ';
            out.fmt("#%u %s %c", g_tasks[i].id, g_tasks[i].name, st);
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kRemote) {
        if (sqe.len < sizeof(uint32_t)) {
            return abi::kErrInval;
        }
        const uint32_t prev_seq = abi::atomic_load_acq(&g_c0_remote_reply_seq);
        g_ic_to_core1.push(InterCoreMsg{
            .kind = 3, // kRemoteRead
            .from_cpu = g_boot->boot_cpu_id,
            .payload = t->id,
            .reserved = 0,
        });
        g_hal->ipi_send(g_sec_cpu_id);
        for (uint32_t spin = 0; spin < 50000000u && abi::atomic_load_acq(&g_c0_remote_reply_seq) == prev_seq; ++spin) {
            c0_drain_ic_ring();
            asm volatile("" ::: "memory");
        }
        if (abi::atomic_load_acq(&g_c0_remote_reply_seq) == prev_seq) {
            return abi::kErrTimedOut;
        }
        const uint32_t val = g_c0_remote_reply_val;
        if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &val, sizeof(uint32_t))) {
            return abi::kErrPerm;
        }
        return static_cast<int32_t>(sizeof(uint32_t));
    }
    if (fd.kind == FdKind::kService && fd.service_idx < kMaxServices && g_services[fd.service_idx].active) {
        ServiceEndpoint& svc = g_services[fd.service_idx];
        if ((sqe.flags & abi::kSqeFlagShm) == 0) {
            return abi::kErrInval;
        }
        const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
        if (!validate_shm_range(shm_id, sqe.offset, sqe.len)) {
            return abi::kErrInval;
        }
        svc.last_client_slot = g_current_idx;
        if (svc.remote_cpu != 0) {
            g_shm_allowed_mask[shm_id - 1u] |= kShmAllowCore1;
        } else {
            shm_grant(svc.owner_task_idx, shm_id);
        }
        // Build local SHM requests directly in the free slot. Clear the inline
        // payload as well, since a previous request may have used it.
        if (svc.remote_cpu == 0 && svc.tail - svc.head >= kServiceQueueCap) {
            return abi::kErrAgain;
        }
        abi::IpcMsg remote_msg;
        abi::IpcMsg& msg = svc.remote_cpu != 0 ? remote_msg : svc.queue[svc.tail % kServiceQueueCap];
        msg = {};
        msg.req_id = g_next_req_id++;
        msg.client_id = t->id;
        msg.client_uid = t->uid;
        msg.client_gid = t->gid;
        msg.op = static_cast<uint32_t>(abi::OpCode::kRead);
        msg.len = sqe.len;
        msg.shm_id = shm_id;
        msg.shm_offset = static_cast<uint32_t>(sqe.offset);
        msg.file_offset = sqe.aux[1];
        msg.fid = fd.server_fid;
        if (svc.remote_cpu != 0) {
            if (!g_xcore_to_core1.push(msg)) return abi::kErrAgain;
            g_hal->ipi_send(g_sec_cpu_id);
        } else {
            ++svc.tail;
            wake_service_waiters(fd.service_idx);
        }
        t->state = TaskState::kBlocked;
        t->blocked_svc_idx = -1;
        t->blocked_req_id = msg.req_id;
        t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
        t->blocked_needs_reply = true;
        t->blocked_deadline_ticks = service_is_streaming(svc) ? 0 : (g_timer_ticks + kIpcReplyTimeoutTicks);
        t->blocked_xcore = (svc.remote_cpu != 0);
        t->pending_ipc_done = false;
        t->pending_ipc_op = static_cast<uint8_t>(abi::OpCode::kRead);
        *should_resched = true;
        return abi::kErrAgain;
    }
    return abi::kErrNotImpl;
}

int32_t handle_close(Task* t, const abi::Sqe& sqe) {
    if (sqe.handle >= kMaxFds || t->fds[sqe.handle].kind == FdKind::kNone) {
        return abi::kErrBadFd;
    }
    const FdEntry& fd = t->fds[sqe.handle];
    if (fd.kind == FdKind::kPipeRead && fd.service_idx < kMaxPipes && g_pipes[fd.service_idx].active) {
        if (g_pipes[fd.service_idx].read_open > 0) --g_pipes[fd.service_idx].read_open;
        wake_pipe_waiters(fd.service_idx, 0);
        if (g_pipes[fd.service_idx].read_open == 0 && g_pipes[fd.service_idx].write_open == 0) {
            g_pipes[fd.service_idx].active = false;
        }
    } else if (fd.kind == FdKind::kPipeWrite && fd.service_idx < kMaxPipes && g_pipes[fd.service_idx].active) {
        if (g_pipes[fd.service_idx].write_open > 0) --g_pipes[fd.service_idx].write_open;
        wake_pipe_waiters(fd.service_idx, 0);
        if (g_pipes[fd.service_idx].read_open == 0 && g_pipes[fd.service_idx].write_open == 0) {
            g_pipes[fd.service_idx].active = false;
        }
    } else if (fd.kind == FdKind::kSocket) {
        if (fd.service_idx < kMaxPipes && g_pipes[fd.service_idx].active) {
            if (g_pipes[fd.service_idx].read_open > 0) --g_pipes[fd.service_idx].read_open;
            wake_pipe_waiters(fd.service_idx, 0);
            if (g_pipes[fd.service_idx].read_open == 0 && g_pipes[fd.service_idx].write_open == 0) {
                g_pipes[fd.service_idx].active = false;
            }
        }
        if (fd.server_fid < kMaxPipes && g_pipes[fd.server_fid].active) {
            if (g_pipes[fd.server_fid].write_open > 0) --g_pipes[fd.server_fid].write_open;
            wake_pipe_waiters(static_cast<uint8_t>(fd.server_fid), 0);
            if (g_pipes[fd.server_fid].read_open == 0 && g_pipes[fd.server_fid].write_open == 0) {
                g_pipes[fd.server_fid].active = false;
            }
        }
    } else if (fd.kind == FdKind::kService && fd.service_idx < kMaxServices &&
               g_services[fd.service_idx].active && g_services[fd.service_idx].is_prefix) {
        // M1: only notify the server when the last open fd referencing (service_idx, server_fid) closes.
        bool still_referenced = false;
        for (size_t ti = 0; ti < g_task_count && !still_referenced; ++ti) {
            if (g_tasks[ti].state == TaskState::kUnused) continue;
            for (size_t fi = 0; fi < kMaxFds; ++fi) {
                if (&g_tasks[ti] == t && fi == sqe.handle) continue;
                const FdEntry& o = g_tasks[ti].fds[fi];
                if (o.kind == FdKind::kService && o.service_idx == fd.service_idx && o.server_fid == fd.server_fid) {
                    still_referenced = true;
                    break;
                }
            }
        }
        ServiceEndpoint& svc = g_services[fd.service_idx];
        if (!still_referenced && svc.tail - svc.head < kServiceQueueCap) {
            abi::IpcMsg& msg = svc.queue[svc.tail % kServiceQueueCap];
            msg = abi::IpcMsg{};
            msg.req_id = g_next_req_id++;
            msg.client_id = t->id;
            msg.client_uid = t->uid;
            msg.client_gid = t->gid;
            msg.op = static_cast<uint32_t>(abi::OpCode::kClose);
            msg.fid = fd.server_fid;
            ++svc.tail;
            wake_service_waiters(fd.service_idx);
        }
    }
    t->fds[sqe.handle].kind = FdKind::kNone;
    t->fds[sqe.handle].flags = 0;
    t->fds[sqe.handle].server_fid = 0;
    return abi::kErrOk;
}

int32_t handle_dup2(Task* t, const abi::Sqe& sqe) {
    const uint32_t oldfd = sqe.handle, newfd = sqe.op_flags;
    if (oldfd >= kMaxFds || newfd >= kMaxFds || t->fds[oldfd].kind == FdKind::kNone) {
        return abi::kErrBadFd;
    }
    if (oldfd == newfd) {
        return static_cast<int32_t>(newfd);
    }
    if (t->fds[newfd].kind != FdKind::kNone) {
        abi::Sqe cl{};
        cl.handle = newfd;
        handle_close(t, cl);
    }
    const FdEntry src = t->fds[oldfd];
    t->fds[newfd] = src;
    if (src.kind == FdKind::kPipeRead && src.service_idx < kMaxPipes && g_pipes[src.service_idx].active) {
        ++g_pipes[src.service_idx].read_open;
    } else if (src.kind == FdKind::kPipeWrite && src.service_idx < kMaxPipes && g_pipes[src.service_idx].active) {
        ++g_pipes[src.service_idx].write_open;
    } else if (src.kind == FdKind::kSocket) {
        if (src.service_idx < kMaxPipes && g_pipes[src.service_idx].active) {
            ++g_pipes[src.service_idx].read_open;
        }
        if (src.server_fid < kMaxPipes && g_pipes[src.server_fid].active) {
            ++g_pipes[src.server_fid].write_open;
        }
    }
    return static_cast<int32_t>(newfd);
}

int32_t handle_poll(Task* t, const abi::Sqe& sqe) {
    const size_t count = sqe.len;
    if (count == 0 || count > 8) {
        return abi::kErrInval;
    }
    abi::PollFd pfds[8]{};
    if (!g_hal->copy_from_user(pfds, static_cast<hal::VirtAddr>(sqe.addr), count * sizeof(abi::PollFd))) {
        return abi::kErrPerm;
    }
    int32_t ready = 0;
    for (size_t i = 0; i < count; ++i) {
        pfds[i].revents = 0;
        const int32_t fdi = pfds[i].fd;
        if (fdi < 0 || static_cast<size_t>(fdi) >= kMaxFds || t->fds[fdi].kind == FdKind::kNone) {
            pfds[i].revents = abi::kPollNval;
            ++ready;
            continue;
        }
        const FdEntry& fd = t->fds[fdi];
        uint16_t rev = 0;
        if (fd.kind == FdKind::kPipeRead && fd.service_idx < kMaxPipes && g_pipes[fd.service_idx].active) {
            const Pipe& p = g_pipes[fd.service_idx];
            if (p.tail - p.head > 0) rev |= abi::kPollIn;
            if (p.write_open == 0) rev |= abi::kPollHup;
        } else if (fd.kind == FdKind::kPipeWrite && fd.service_idx < kMaxPipes && g_pipes[fd.service_idx].active) {
            const Pipe& p = g_pipes[fd.service_idx];
            if (kPipeBufCap - (p.tail - p.head) > 0) rev |= abi::kPollOut;
            if (p.read_open == 0) rev |= abi::kPollHup;
        } else if (fd.kind == FdKind::kSocket) {
            if (fd.service_idx < kMaxPipes && g_pipes[fd.service_idx].active) {
                const Pipe& in_p = g_pipes[fd.service_idx];
                if (in_p.tail - in_p.head > 0) rev |= abi::kPollIn;
                if (in_p.write_open == 0) rev |= abi::kPollHup;
            }
            if (fd.server_fid < kMaxPipes && g_pipes[fd.server_fid].active) {
                const Pipe& out_p = g_pipes[fd.server_fid];
                if (kPipeBufCap - (out_p.tail - out_p.head) > 0 && out_p.read_open > 0) rev |= abi::kPollOut;
                if (out_p.read_open == 0) rev |= abi::kPollHup;
            }
        } else if (fd.kind == FdKind::kSocket) {
        if (fd.service_idx < kMaxPipes && g_pipes[fd.service_idx].active) {
            if (g_pipes[fd.service_idx].read_open > 0) --g_pipes[fd.service_idx].read_open;
            wake_pipe_waiters(fd.service_idx, 0);
            if (g_pipes[fd.service_idx].read_open == 0 && g_pipes[fd.service_idx].write_open == 0) {
                g_pipes[fd.service_idx].active = false;
            }
        }
        if (fd.server_fid < kMaxPipes && g_pipes[fd.server_fid].active) {
            if (g_pipes[fd.server_fid].write_open > 0) --g_pipes[fd.server_fid].write_open;
            wake_pipe_waiters(static_cast<uint8_t>(fd.server_fid), 0);
            if (g_pipes[fd.server_fid].read_open == 0 && g_pipes[fd.server_fid].write_open == 0) {
                g_pipes[fd.server_fid].active = false;
            }
        }
    } else if (fd.kind == FdKind::kService && fd.service_idx < kMaxServices && g_services[fd.service_idx].active) {
            rev |= abi::kPollIn;
            if (g_services[fd.service_idx].tail - g_services[fd.service_idx].head < kServiceQueueCap) {
                rev |= abi::kPollOut;
            }
        } else {
            rev |= abi::kPollIn;
        }
        pfds[i].revents = static_cast<uint16_t>(rev & (pfds[i].events | abi::kPollHup | abi::kPollNval));
        if (pfds[i].revents != 0) ++ready;
    }
    if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), pfds, count * sizeof(abi::PollFd))) {
        return abi::kErrPerm;
    }
    return ready;
}

int32_t handle_pipe(Task* t, const abi::Sqe& sqe) {
    if (sqe.len < sizeof(int32_t) * 2) {
        return abi::kErrInval;
    }
    for (size_t i = 0; i < kMaxPipes; ++i) {
        if (!g_pipes[i].active) {
            const int32_t rfd = alloc_fd(t, FdKind::kPipeRead, static_cast<uint8_t>(i), abi::kOpenRead);
            if (rfd < 0) return rfd;
            const int32_t wfd = alloc_fd(t, FdKind::kPipeWrite, static_cast<uint8_t>(i), abi::kOpenWrite);
            if (wfd < 0) {
                t->fds[rfd].kind = FdKind::kNone;
                return wfd;
            }
            g_pipes[i].active = true;
            g_pipes[i].read_open = 1;
            g_pipes[i].write_open = 1;
            g_pipes[i].head = 0;
            g_pipes[i].tail = 0;
            g_pipes[i].passed_shm = 0;
            const int32_t pair[2] = {rfd, wfd};
            if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), pair, sizeof(pair))) {
                t->fds[rfd].kind = FdKind::kNone;
                t->fds[wfd].kind = FdKind::kNone;
                g_pipes[i].active = false;
                return abi::kErrPerm;
            }
            return abi::kErrOk;
        }
    }
    return abi::kErrNoMem;
}

int32_t handle_socketpair(Task* t, const abi::Sqe& sqe) {
    if (sqe.len < sizeof(int32_t) * 2) return abi::kErrInval;
    size_t pa = kMaxPipes, pb = kMaxPipes;
    for (size_t i = 0; i < kMaxPipes; ++i) {
        if (!g_pipes[i].active) {
            if (pa == kMaxPipes) pa = i;
            else { pb = i; break; }
        }
    }
    if (pb == kMaxPipes) return abi::kErrNoMem;
    const int32_t fd0 = alloc_fd(t, FdKind::kSocket, static_cast<uint8_t>(pb),
                                 abi::kOpenRead | abi::kOpenWrite, static_cast<uint32_t>(pa));
    if (fd0 < 0) return fd0;
    const int32_t fd1 = alloc_fd(t, FdKind::kSocket, static_cast<uint8_t>(pa),
                                 abi::kOpenRead | abi::kOpenWrite, static_cast<uint32_t>(pb));
    if (fd1 < 0) {
        t->fds[fd0].kind = FdKind::kNone;
        return fd1;
    }
    const size_t idxs[2] = {pa, pb};
    for (size_t k = 0; k < 2; ++k) {
        const size_t idx = idxs[k];
        g_pipes[idx].active = true;
        g_pipes[idx].read_open = 1;
        g_pipes[idx].write_open = 1;
        g_pipes[idx].head = 0;
        g_pipes[idx].tail = 0;
        g_pipes[idx].passed_shm = 0;
    }
    const int32_t pair[2] = {fd0, fd1};
    if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), pair, sizeof(pair))) {
        t->fds[fd0].kind = FdKind::kNone;
        t->fds[fd1].kind = FdKind::kNone;
        g_pipes[pa].active = false;
        g_pipes[pb].active = false;
        return abi::kErrPerm;
    }
    return abi::kErrOk;
}

int32_t dequeue_ipc_msg(uint32_t endpoint, hal::VirtAddr dst) {
    ServiceEndpoint& svc = g_services[endpoint];
    abi::IpcMsg& msg = svc.queue[svc.head % kServiceQueueCap];
    msg.reserved = (msg.reserved & 0xFFFF0000u) | endpoint;
    if (!g_hal->copy_to_user(dst, &msg, sizeof(msg))) return abi::kErrPerm;
    ++svc.head;
    if (svc.head == svc.tail) g_ready_services &= ~(1ULL << endpoint);
    return static_cast<int32_t>(sizeof(msg));
}

int32_t handle_ipc_recv(Task* t, const abi::Sqe& sqe) {
    if (sqe.len < sizeof(abi::IpcMsg)) {
        return abi::kErrInval;
    }
    if (sqe.handle == abi::kIpcRecvAny) {
        for (uint64_t mask = g_ready_services; mask; mask &= mask - 1) {
            const uint32_t i = __builtin_ctzll(mask);
            ServiceEndpoint& svc = g_services[i];
            if (svc.active && svc.owner_task_idx == g_current_idx && svc.head != svc.tail) {
                return dequeue_ipc_msg(i, static_cast<hal::VirtAddr>(sqe.addr));
            }
        }
        if ((sqe.op_flags & 1u) != 0) {
            return abi::kErrAgain; // Non-blocking poll for batched server drain
        }
        t->state = TaskState::kBlocked;
        t->blocked_svc_idx = -2;
        t->blocked_req_id = 0;
        t->blocked_deadline_ticks = 0;
        return abi::kErrAgain;
    }
    if (sqe.handle >= kMaxServices || !g_services[sqe.handle].active) {
        return abi::kErrBadFd;
    }
    ServiceEndpoint& svc = g_services[sqe.handle];
    if (svc.owner_task_idx != g_current_idx) {
        return abi::kErrPerm;
    }
    if (svc.head == svc.tail) {
        t->state = TaskState::kBlocked;
        t->blocked_svc_idx = static_cast<int32_t>(sqe.handle);
        t->blocked_req_id = 0;
        t->blocked_deadline_ticks = 0;
        return abi::kErrAgain;
    }
    return dequeue_ipc_msg(sqe.handle, static_cast<hal::VirtAddr>(sqe.addr));
}

int32_t handle_ipc_reply(Task* t, const abi::Sqe& sqe) {
    if ((t->caps & kCapServer) == 0) {
        return abi::kErrPerm;
    }
    if (sqe.handle == 0) {
        return abi::kErrInval;
    }
    ++g_ipc_replies;
    wake_req_waiters(sqe.handle, static_cast<int32_t>(sqe.op_flags), g_current_idx);
    return abi::kErrOk;
}

bool task_va_range_busy(const Task* t, hal::VirtAddr start_va, size_t num_pages);

int32_t dev_map_mmio_range(Task* t, hal::VirtAddr va, hal::PhysAddr pa,
                           size_t num_pages, bool* out_newly_mapped = nullptr) {
    if (out_newly_mapped) *out_newly_mapped = false;
    if (num_pages == 0) return abi::kErrOk;
    if (task_va_range_busy(t, va, num_pages)) {
        bool same = (g_hal->aspace_query_page != nullptr);
        if (same) {
            for (size_t p = 0; p < num_pages; ++p) {
                hal::PhysAddr cur_pa = 0;
                if (!g_hal->aspace_query_page(t->aspace, va + static_cast<hal::VirtAddr>(p) * 4096u, &cur_pa, nullptr) ||
                    cur_pa != pa + static_cast<hal::PhysAddr>(p) * 4096u) {
                    same = false;
                    break;
                }
            }
        }
        return same ? abi::kErrOk : abi::kErrExists;
    }
    for (size_t p = 0; p < num_pages; ++p) {
        if (!g_hal->aspace_map_page(t->aspace, va + static_cast<hal::VirtAddr>(p) * 4096u,
                                    pa + static_cast<hal::PhysAddr>(p) * 4096u,
                                    hal::kMapRead | hal::kMapWrite | hal::kMapDevice)) {
            for (size_t u = 0; u < p; ++u) {
                g_hal->aspace_map_page(t->aspace, va + static_cast<hal::VirtAddr>(u) * 4096u, 0, 0);
            }
            return abi::kErrNoMem;
        }
    }
    if (out_newly_mapped) *out_newly_mapped = true;
    return abi::kErrOk;
}

int32_t handle_dev_map(Task* t, const abi::Sqe& sqe) {
    if (sqe.op_flags == 3 || sqe.op_flags == 4) {
        // op_flags == 3: scoped per-device PCI handle (BAR mapping + metadata).
        // op_flags == 4: scoped PCI config space read32 (aux[0]=bdf, aux[1]=offset).
        const uint32_t bdf = static_cast<uint32_t>(sqe.aux[0]);
        const uint8_t bus  = static_cast<uint8_t>((bdf >> 8) & 0xFFu);
        const uint8_t slot = static_cast<uint8_t>((bdf >> 3) & 0x1Fu);
        const uint8_t func = static_cast<uint8_t>(bdf & 0x7u);
        for (size_t i = 0; i < g_pci_dev_count; ++i) {
            const PciDevice& d = g_pci_devs[i];
            if (d.bus == bus && d.slot == slot && d.func == func) {
                const bool allowed =
                    ((t->caps & abi::kCapSuper) != 0) ||
                    (d.owner_pid != 0 && d.owner_pid == t->id) ||
                    (d.cls == abi::kPciClassStorage && (t->caps & kCapBlk) != 0) ||
                    (d.cls == abi::kPciClassNetwork && (t->caps & kCapNet) != 0) ||
                    (d.cls == abi::kPciClassDisplay && (t->caps & kCapConsole) != 0) ||
                (d.cls == abi::kPciClassMultimedia && (t->caps & kCapConsole) != 0) ||
                    (d.cls == abi::kPciClassMultimedia && (t->caps & kCapConsole) != 0) ||
                    (d.cls == 0x0Cu && d.sub == 0x03u && (t->caps & (kCapConsole | kCapBlk)) != 0) ||
                    (d.vendor == abi::kPciVendVirtio && d.device == abi::kPciDevVirtioInpModern &&
                     (t->caps & kCapConsole) != 0) ||
                    (d.vendor == abi::kPciVendVirtio && (d.device == 0x1009u || d.device == 0x1049u) &&
                     (t->caps & kCapBlk) != 0);
                if (!allowed) {
                    return abi::kErrPerm;
                }
                if (sqe.op_flags == 4) {
                    if (sqe.len < sizeof(uint32_t) || !g_hal->pci_read32) return abi::kErrInval;
                    const uint8_t reg = static_cast<uint8_t>(sqe.aux[1] & 0xFCu);
                    const uint32_t val = g_hal->pci_read32(d.bus, d.slot, d.func, reg);
                    if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &val, sizeof(val))) {
                        return abi::kErrPerm;
                    }
                    return abi::kErrOk;
                }
                if (sqe.len < sizeof(abi::PciDevInfo)) {
                    return abi::kErrInval;
                }
                abi::PciDevInfo info{};
                info.vendor     = d.vendor;
                info.device     = d.device;
                info.bus        = d.bus;
                info.slot       = d.slot;
                info.func       = d.func;
                info.irq        = d.irq;
                info.cls        = d.cls;
                info.sub        = d.sub;
                info.prog_if    = d.prog_if;
                info.bar0_is_io = d.bar0_is_io;
                info.present    = 1;
                info.rev        = d.rev;
                info.bar0_addr  = d.bar0_addr;
                info.bar0_size  = d.bar0_size;
                info.bar2_addr  = static_cast<uint32_t>(d.bar2_addr);
                info.bar4_addr  = static_cast<uint32_t>(d.bar4_addr);
                info.owner_pid  = d.owner_pid;
                info.virtio     = d.virtio;
                const bool is_ahci = (d.cls == abi::kPciClassStorage && d.sub == 0x06u && d.bar5_addr != 0);
                const bool is_pata = (d.cls == abi::kPciClassStorage && d.sub == 0x01u);
                const bool is_scsi_mmio = (!d.virtio.valid && d.cls == abi::kPciClassStorage && d.sub == 0x00u && d.bar0_is_io && d.bar1_addr != 0);
                const bool is_rtl_mmio = (d.vendor == abi::kPciVendRealtek && d.bar0_is_io && d.bar2_addr != 0);
                const bool is_rtl8139_mmio = (d.vendor == abi::kPciVendRealtek && d.device == abi::kPciDevRealtek8139 && d.bar0_is_io && d.bar1_addr != 0);
                const bool is_3com_mmio = (d.vendor == abi::kPciVend3Com && d.bar0_is_io && d.bar1_addr != 0);
                const bool is_via_mmio = (d.vendor == abi::kPciVendVia && d.cls == abi::kPciClassNetwork && d.bar0_is_io && d.bar1_addr != 0);
                const bool is_pcnet_mmio = (d.vendor == abi::kPciVendAmd && d.cls == abi::kPciClassNetwork && d.bar0_is_io && d.bar1_addr != 0);
                const bool is_uhci = (d.cls == abi::kPciClassSerial && d.sub == 0x03u && d.prog_if == 0x00u && d.bar4_addr != 0);
                const uint64_t virtio_bar = d.virtio.valid
                    ? (d.virtio.bar_idx == 4 ? d.bar4_addr
                        : (d.virtio.bar_idx == 2 ? d.bar2_addr
                            : (d.virtio.bar_idx == 1 ? d.bar1_addr
                                : (d.virtio.bar_idx == 5 ? d.bar5_addr : static_cast<uint64_t>(d.bar0_addr)))))
                    : 0ull;
                const uint64_t map_bar = is_ahci ? d.bar5_addr
                    : (is_rtl_mmio ? d.bar2_addr
                        : ((is_rtl8139_mmio || is_3com_mmio || is_via_mmio || is_pcnet_mmio) ? d.bar1_addr
                            : (is_scsi_mmio ? d.bar1_addr
                                : (virtio_bar != 0 ? virtio_bar : (!d.bar0_is_io ? static_cast<uint64_t>(d.bar0_addr) : 0ull)))));
                const uint8_t map_bar_idx = is_ahci ? 5u
                    : (is_rtl_mmio ? 2u
                        : ((is_rtl8139_mmio || is_3com_mmio || is_via_mmio || is_scsi_mmio) ? 1u
                            : (virtio_bar != 0 ? d.virtio.bar_idx : 0u)));
                if (g_hal->pci_read32 && g_hal->pci_write32) {
                    const uint32_t cs = g_hal->pci_read32(d.bus, d.slot, d.func, abi::kPciRegCommand);
                    const uint32_t need = (is_rtl_mmio || is_rtl8139_mmio || is_3com_mmio || is_via_mmio || is_pcnet_mmio || is_scsi_mmio || is_uhci || is_pata) ? 0x07u
                        : (0x04u | ((d.bar0_is_io && !is_ahci) ? 0x01u : 0x02u));
                    const uint32_t next_cs = (cs | need) & ~(1u << 10);
                    if (next_cs != cs) {
                        g_hal->pci_write32(d.bus, d.slot, d.func, abi::kPciRegCommand, next_cs);
                    }
                    if (is_uhci) {
                        // Disable UHCI legacy keyboard/mouse SMI emulation (PCI reg 0xC0 = LEGSUP).
                        g_hal->pci_write32(d.bus, d.slot, d.func, 0xC0u, 0x8F00u);
                    }
                }
                if ((d.bar0_addr != 0 && d.bar0_is_io) || is_uhci || is_pata || d.cls == abi::kPciClassDisplay) {
                    g_hal->task_grant_io(&t->ctx);
                }
                if (d.cls == abi::kPciClassDisplay && map_bar != 0) {
                    const bool is_matrox = (d.vendor == abi::kPciVendMatrox);
                    const bool is_radeon = (d.vendor == abi::kPciVendAti);
                    const bool is_intel  = (d.vendor == abi::kPciVendIntel && d.bar2_addr != 0);
                    const hal::PhysAddr fb_pa = static_cast<hal::PhysAddr>(is_intel ? d.bar2_addr : map_bar) & ~0xFFFULL;
                    const bool use_hires = ((is_matrox || is_radeon || is_intel) && g_boot->fb_vsize >= 4096u);
                    size_t fb_pages = d.virtio.valid ? 4u : 80u;
                    if (use_hires) {
                        const uint32_t fb_bar_size = is_intel ? d.bar_sizes[2] : d.bar_sizes[0];
                        const uint32_t vram_bytes = (fb_bar_size != 0 && fb_bar_size < g_boot->fb_vsize)
                            ? fb_bar_size : g_boot->fb_vsize;
                        fb_pages = vram_bytes / 4096u;
                        if (!is_intel) info.bar0_size = vram_bytes;
                    }
                    // Even a small Bochs framebuffer can cover the driver's own ELF image.
                    const hal::VirtAddr fb_va = g_boot->fb_vsize >= fb_pages * 4096u
                        ? (g_boot->user_vbase + g_boot->user_vsize)
                        : (g_boot->user_vbase + 0x40000u);
                    bool fb_newly_mapped = false;
                    const int32_t fb_rc = dev_map_mmio_range(t, fb_va, fb_pa, fb_pages, &fb_newly_mapped);
                    if (fb_rc != abi::kErrOk) {
                        return fb_rc;
                    }
                    auto rollback_fb = [&]() {
                        if (fb_newly_mapped) {
                            for (size_t u = 0; u < fb_pages; ++u) {
                                g_hal->aspace_map_page(t->aspace, fb_va + static_cast<hal::VirtAddr>(u) * 4096u, 0, 0);
                            }
                        }
                    };
                    info.mmio_va = static_cast<uint64_t>(fb_va);
                    if (is_intel) {
                        // Intel Gen3 i915/i945/G33/Pineview BAR0 = 512 KiB MMIO registers.
                        if (d.bar0_addr == 0) {
                            rollback_fb();
                            return abi::kErrInval;
                        }
                        if (g_boot->user_vsize < 0x200000u) {
                            rollback_fb();
                            return abi::kErrNoMem;
                        }
                        const hal::PhysAddr r_pa = static_cast<hal::PhysAddr>(d.bar0_addr) & ~0xFFFULL;
                        const hal::VirtAddr r_va = g_boot->user_vbase + g_boot->user_vsize - 0x100000u;
                        size_t r_pages = 128u;
                        if (d.bar_sizes[0] != 0) {
                            const size_t bp = (static_cast<size_t>(d.bar_sizes[0]) + 4095u) / 4096u;
                            if (bp < r_pages) r_pages = bp;
                        }
                        const int32_t r_rc = dev_map_mmio_range(t, r_va, r_pa, r_pages);
                        if (r_rc != abi::kErrOk) {
                            rollback_fb();
                            return r_rc;
                        }
                        info.mmio2_va = static_cast<uint64_t>(r_va);
                    } else if (is_matrox && d.bar1_addr != 0) {
                        // Matrox MGA BAR1 = 16 KiB MMIO control registers (ILOAD + 2D/3D + CRTC + DAC).
                        const hal::PhysAddr r_pa = static_cast<hal::PhysAddr>(d.bar1_addr) & ~0xFFFULL;
                        const hal::VirtAddr r_va = g_boot->user_vbase + 0x104000u;
                        size_t r_pages = 4u;
                        if (d.bar_sizes[1] != 0) {
                            const size_t bp = (static_cast<size_t>(d.bar_sizes[1]) + 4095u) / 4096u;
                            if (bp < r_pages) r_pages = bp;
                        }
                        const int32_t r_rc = dev_map_mmio_range(t, r_va, r_pa, r_pages);
                        if (r_rc != abi::kErrOk) {
                            rollback_fb();
                            return r_rc;
                        }
                        info.mmio2_va = static_cast<uint64_t>(r_va);
                    } else if (is_radeon && d.bar5_addr != 0) {
                        // AMD CIK/VI BAR5 = 256 KiB MMIO register aperture (BAR0=VRAM, BAR2=Doorbell).
                        const hal::PhysAddr r_pa = static_cast<hal::PhysAddr>(d.bar5_addr) & ~0xFFFULL;
                        size_t r_pages = 64u;
                        if (d.bar_sizes[5] != 0) {
                            const size_t bp = (static_cast<size_t>(d.bar_sizes[5]) + 4095u) / 4096u;
                            if (bp < r_pages) r_pages = bp;
                        }
                        if (g_boot->user_vsize < 0x200000u) {
                            rollback_fb();
                            return abi::kErrNoMem;
                        }
                        const hal::VirtAddr r_va = g_boot->user_vbase + g_boot->user_vsize - 0x100000u;
                        const int32_t r_rc = dev_map_mmio_range(t, r_va, r_pa, r_pages);
                        if (r_rc != abi::kErrOk) {
                            rollback_fb();
                            return r_rc;
                        }
                        info.mmio2_va = static_cast<uint64_t>(r_va);
                    } else if (d.bar2_addr != 0) {
                        const hal::PhysAddr r_pa = static_cast<hal::PhysAddr>(d.bar2_addr) & ~0xFFFULL;
                        size_t r_pages = is_radeon ? 64u : 1u; // ATI/AMD BAR2 = 64 KiB (R100..R700) or 256 KiB (SI)
                        if (d.bar_sizes[2] != 0) {
                            const size_t bp = (static_cast<size_t>(d.bar_sizes[2]) + 4095u) / 4096u;
                            if (bp < r_pages) r_pages = bp;
                        }
                        if (r_pages > 4u && g_boot->user_vsize < 0x200000u) {
                            rollback_fb();
                            return abi::kErrNoMem;
                        }
                        const hal::VirtAddr r_va = (r_pages > 4u)
                            ? (g_boot->user_vbase + g_boot->user_vsize - 0x100000u)
                            : (g_boot->user_vbase + 0x104000u);
                        const int32_t r_rc = dev_map_mmio_range(t, r_va, r_pa, r_pages);
                        if (r_rc != abi::kErrOk) {
                            rollback_fb();
                            return r_rc;
                        }
                        info.mmio2_va = static_cast<uint64_t>(r_va);
                    }
                } else if (map_bar != 0) {
                    const hal::PhysAddr page_pa = static_cast<hal::PhysAddr>(map_bar) & ~0xFFFULL;
                    const uint64_t sub_off = static_cast<uint64_t>(map_bar) & 0xFFFULL;
                    // Dedicated non-overlapping PCI MMIO window outside server DMA/SHM (0x10110000..0x102FFFFF).
                    const hal::VirtAddr pci_mmio_base = (g_boot->user_vsize >= 64u * 1024u * 1024u)
                        ? (g_boot->user_vbase + 0x02000000u)
                        : (g_boot->user_vbase + 0x00280000u);
                    const hal::VirtAddr pci_mmio_stride = (g_boot->user_vsize >= 64u * 1024u * 1024u)
                        ? 0x10000u : 0x8000u;
                    const hal::VirtAddr mmio_va = pci_mmio_base + static_cast<hal::VirtAddr>(i) * pci_mmio_stride;
                    const bool is_nvme = (d.cls == abi::kPciClassStorage && d.sub == 0x08u);
                    const bool is_xhci = (d.cls == 0x0Cu && d.sub == 0x03u);
                    const bool is_hda  = (d.cls == abi::kPciClassMultimedia && d.sub == 0x03u);
                    size_t np = ((d.vendor == abi::kPciVendIntel && (d.device == abi::kPciDevIntelE1000 || d.device == abi::kPciDevIntelE1000e)) ||
                                 (d.vendor == abi::kPciVendApple && (d.device == abi::kPciDevAppleSungem || d.device == abi::kPciDevAppleSungem2 || d.device == abi::kPciDevAppleK2Gmac)))
                        ? 8u : ((is_nvme || is_xhci || is_hda) ? 4u : (is_ahci ? 2u : ((d.virtio.valid && d.virtio.bar_idx == 4) ? 4u : 1u)));
                    if (map_bar_idx < 6u && d.bar_sizes[map_bar_idx] != 0) {
                        const size_t bar_pages = (static_cast<size_t>(d.bar_sizes[map_bar_idx]) + 4095u) / 4096u;
                        if (bar_pages < np) np = bar_pages;
                    }
                    const hal::VirtAddr mmio_end = mmio_va + static_cast<hal::VirtAddr>(np) * 4096u;
                    if (mmio_end < mmio_va || mmio_end > g_boot->user_vbase + g_boot->user_vsize) {
                        return abi::kErrNoMem;
                    }
                    const int32_t mmio_rc = dev_map_mmio_range(t, mmio_va, page_pa, np);
                    if (mmio_rc != abi::kErrOk) {
                        return mmio_rc;
                    }
                    info.mmio_va = static_cast<uint64_t>(mmio_va) + sub_off;
                }
                if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &info, sizeof(info))) {
                    return abi::kErrPerm;
                }
                return abi::kErrOk;
            }
        }
        return abi::kErrNoEnt;
    }
    if (sqe.op_flags == 1 || sqe.op_flags == 2) {
        const bool is_net = (sqe.op_flags == 2);
        const uint32_t req_cap = is_net ? kCapNet : kCapBlk;
        if ((t->caps & req_cap) == 0) {
            return abi::kErrPerm;
        }
        if (sqe.len < sizeof(abi::BlkDevInfo)) {
            return abi::kErrInval;
        }
        const hal::PhysAddr dev_phys = is_net ? g_boot->net_mmio_phys : g_boot->blk_mmio_phys;
        const uint32_t dev_io = is_net ? g_boot->net_io_port : g_boot->blk_io_port;
        const uint32_t dev_irq = is_net ? g_boot->net_irq : g_boot->blk_irq;
        abi::BlkDevInfo info{0, 0, 0, dev_irq, 0};
        if (dev_phys != 0) {
            const hal::PhysAddr page_pa = dev_phys & ~0xFFFULL;
            const uint64_t sub_off = dev_phys & 0xFFFULL;
            const hal::VirtAddr mmio_va = g_boot->user_vbase + (is_net ? 0x108000 : 0x104000);
            const int32_t rc = dev_map_mmio_range(t, mmio_va, page_pa, 1u);
            if (rc != abi::kErrOk) {
                return rc;
            }
            info.present = 1;
            info.mmio_va = static_cast<uint64_t>(mmio_va) + sub_off;
        } else if (dev_io != 0) {
            g_hal->task_grant_io(&t->ctx);
            info.present = 1;
            info.io_port = dev_io;
        }
        if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &info, sizeof(info))) {
            return abi::kErrPerm;
        }
        return abi::kErrOk;
    }

    if (sqe.op_flags == 7) {
        // op_flags == 7: enable PCIe MSI (cap ID 0x05) for a scoped PCI device (aux[0]=bdf, aux[1]=vector).
        if (!g_hal->pci_read32 || !g_hal->pci_write32) return abi::kErrNotImpl;
        const uint32_t bdf = static_cast<uint32_t>(sqe.aux[0]);
        const uint8_t bus  = static_cast<uint8_t>((bdf >> 8) & 0xFFu);
        const uint8_t slot = static_cast<uint8_t>((bdf >> 3) & 0x1Fu);
        const uint8_t func = static_cast<uint8_t>(bdf & 0x7u);
        for (size_t i = 0; i < g_pci_dev_count; ++i) {
            const PciDevice& d = g_pci_devs[i];
            if (d.bus == bus && d.slot == slot && d.func == func) {
                const bool allowed = ((t->caps & abi::kCapSuper) != 0) ||
                                     (d.owner_pid != 0 && d.owner_pid == t->id) ||
                                     (d.cls == abi::kPciClassStorage && (t->caps & kCapBlk) != 0) ||
                                     (d.cls == abi::kPciClassNetwork && (t->caps & kCapNet) != 0);
                if (!allowed) return abi::kErrPerm;
                const uint32_t status = g_hal->pci_read32(bus, slot, func, 0x04) >> 16;
                if ((status & (1u << 4)) == 0) return abi::kErrNotImpl;
                uint8_t cap = static_cast<uint8_t>(g_hal->pci_read32(bus, slot, func, 0x34) & 0xFCu);
                for (int lim = 0; cap >= 0x40 && lim < 32; ++lim) {
                    const uint32_t hdr = g_hal->pci_read32(bus, slot, func, cap);
                    if ((hdr & 0xFFu) == 0x05u) { // MSI Capability
#if defined(__i386__) || defined(__x86_64__)
                        const bool is64 = ((hdr >> 16) & (1u << 7)) != 0;
                        const uint32_t vec = static_cast<uint32_t>(sqe.aux[1]) & 0xFFu;
                        if (vec < 0x30u || vec > 0xEFu || vec == 0x80u) return abi::kErrInval;
                        g_hal->pci_write32(bus, slot, func, static_cast<uint8_t>(cap + 4), 0xFEE00000u);
                        if (is64) {
                            g_hal->pci_write32(bus, slot, func, static_cast<uint8_t>(cap + 8), 0u);
                            g_hal->pci_write32(bus, slot, func, static_cast<uint8_t>(cap + 12), vec);
                        } else {
                            g_hal->pci_write32(bus, slot, func, static_cast<uint8_t>(cap + 8), vec);
                        }
#else
                        return abi::kErrNotImpl;
#endif
                        g_hal->pci_write32(bus, slot, func, cap, hdr | (1u << 16)); // MSI Enable
                        return abi::kErrOk;
                    }
                    cap = static_cast<uint8_t>((hdr >> 8) & 0xFCu);
                }
                return abi::kErrNoEnt;
            }
        }
        return abi::kErrNoEnt;
    }

    if (sqe.op_flags == 5) {
        if ((t->caps & kCapConsole) == 0) {
            return abi::kErrPerm;
        }
        g_hal->task_grant_io(&t->ctx);
        return abi::kErrOk;
    }
    if (sqe.op_flags == 6) {
        // Boot/firmware-initialized framebuffer passthrough (e.g., UEFI GOP).
        if ((t->caps & kCapConsole) == 0) {
            return abi::kErrPerm;
        }
        if (sqe.len < sizeof(abi::FbBootInfo)) {
            return abi::kErrInval;
        }
        abi::FbBootInfo info{};
        if (g_boot->fb_phys != 0 && g_boot->fb_width > 0 && g_boot->fb_height > 0 &&
            g_boot->fb_pitch >= g_boot->fb_width * 4u) {
            const bool hi_res_aperture = (g_boot->fb_vsize >= 4096u);
            const size_t max_fb_pages = hi_res_aperture ? (g_boot->fb_vsize / 4096u) : 192u;
            const size_t total_bytes = static_cast<size_t>(g_boot->fb_pitch) * g_boot->fb_height;
            size_t pages = (total_bytes + 4095u) / 4096u;
            if (pages > max_fb_pages) pages = max_fb_pages;
            const hal::PhysAddr fb_pa = g_boot->fb_phys & ~0xFFFULL;
            const hal::VirtAddr fb_va = hi_res_aperture
                ? (g_boot->user_vbase + g_boot->user_vsize)
                : (g_boot->user_vbase + 0x40000u);
            const int32_t fb_rc = dev_map_mmio_range(t, fb_va, fb_pa, pages);
            if (fb_rc != abi::kErrOk) {
                return fb_rc;
            }
            const uint32_t mapped = static_cast<uint32_t>(pages * 4096u);
            uint32_t eff_h = g_boot->fb_height;
            if (static_cast<uint64_t>(g_boot->fb_pitch) * eff_h > mapped) {
                eff_h = mapped / g_boot->fb_pitch;
            }
            info.fb_va = static_cast<uint64_t>(fb_va);
            info.width = g_boot->fb_width;
            info.height = eff_h;
            info.pitch = g_boot->fb_pitch;
            info.bpp = g_boot->fb_bpp ? g_boot->fb_bpp : 32u;
            info.mapped_bytes = mapped;
            info.present = 1;
        }
        if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &info, sizeof(info))) {
            return abi::kErrPerm;
        }
        return abi::kErrOk;
    }

    if ((t->caps & kCapConsole) == 0) {
        return abi::kErrPerm;
    }
    if (sqe.len < sizeof(abi::ConsoleDevInfo)) {
        return abi::kErrInval;
    }

    abi::ConsoleDevInfo info{
        .kind = g_boot->console_kind,
        .io_port = g_boot->console_io_port,
        .mmio_va = 0,
        .irq = g_boot->console_irq,
        .reserved = 0,
    };

    if (g_boot->console_phys != 0) {
        const hal::VirtAddr mmio_va = g_boot->user_vbase + 0x100000; // +1 MiB in server aspace
        const hal::PhysAddr console_pa = g_boot->console_phys & ~static_cast<hal::PhysAddr>(g_boot->page_size - 1u);
        const int32_t rc = dev_map_mmio_range(t, mmio_va, console_pa, 1u);
        if (rc != abi::kErrOk) {
            return rc;
        }
        info.mmio_va = static_cast<uint64_t>(mmio_va) +
                       (static_cast<uint64_t>(g_boot->console_phys) & (static_cast<uint64_t>(g_boot->page_size) - 1ULL));
    }
    if (g_boot->console_io_port != 0) {
        g_hal->task_grant_io(&t->ctx);
    }

    if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &info, sizeof(info))) {
        return abi::kErrPerm;
    }
    return abi::kErrOk;
}

bool task_owns_pci_dev(uint32_t tid, uint32_t match_irq = 0) {
    if (tid == 0) return false;
    for (size_t i = 0; i < g_pci_dev_count; ++i) {
        if (g_pci_devs[i].owner_pid == tid &&
            (match_irq == 0 || g_pci_devs[i].irq == match_irq)) {
            return true;
        }
    }
    return false;
}

// Check whether any page in [start_va, start_va + num_pages * page_sz) is already mapped
// in t->aspace (via hardware page table query, active VMAs, or active SHM mappings).
bool task_va_range_busy(const Task* t, hal::VirtAddr start_va, size_t num_pages) {
    if (!t || num_pages == 0) return false;
    const uint32_t page_sz = g_boot->page_size;
    const hal::VirtAddr bytes = static_cast<hal::VirtAddr>(num_pages) * page_sz;
    if (bytes / page_sz != num_pages || start_va + bytes < start_va) return true;
    const hal::VirtAddr end_va = start_va + bytes;
    if (g_hal && g_hal->aspace_query_page && t->aspace != hal::kInvalidAspace) {
        for (size_t i = 0; i < num_pages; ++i) {
            hal::PhysAddr pa = 0;
            uint32_t fl = 0;
            if (g_hal->aspace_query_page(t->aspace, start_va + static_cast<hal::VirtAddr>(i) * page_sz, &pa, &fl)) {
                return true;
            }
        }
    }
    for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
        if (t->vmas[i].kind == VmaKind::kFree) continue;
        const hal::VirtAddr vend = t->vmas[i].end + (t->vmas[i].has_guard ? page_sz : 0u);
        if (start_va < vend && end_va > t->vmas[i].start) return true;
    }
    for (size_t i = 0; i < kMaxShmObjects; ++i) {
        if ((t->shm_mask & (1ULL << i)) == 0 || t->shm_vas[i] == 0) continue;
        const hal::VirtAddr sstart = t->shm_vas[i];
        const hal::VirtAddr send = sstart + static_cast<hal::VirtAddr>(t->shm_map_pages[i]) * page_sz;
        if (start_va < send && end_va > sstart) return true;
    }
    return false;
}

int32_t handle_dma_alloc(Task* t, const abi::Sqe& sqe) {
    if ((t->caps & (kCapConsole | kCapBlk | kCapNet)) == 0 && !task_owns_pci_dev(t->id)) {
        return abi::kErrPerm;
    }
    const uint32_t page_sz = g_boot->page_size;
    // op_flags == 1: resolve physical address of a pinned SHM slice for zero-copy direct DMA.
    if (sqe.op_flags == 1) {
        const uint32_t shm_id = sqe.handle;
        if (shm_id == 0 || shm_id > g_shm_count || g_shm_pages[shm_id - 1] == 0) {
            return abi::kErrInval;
        }
        if (!shm_can_access(g_current_idx, shm_id)) {
            return abi::kErrPerm;
        }
        const uint32_t npages = g_shm_page_counts[shm_id - 1] > 0 ? g_shm_page_counts[shm_id - 1] : 1u;
        if (sqe.offset >= static_cast<uint64_t>(npages) * page_sz) {
            return abi::kErrInval;
        }
        const uint32_t off32 = static_cast<uint32_t>(sqe.offset), page_idx = off32 / page_sz;
        const uint32_t page_off = off32 % page_sz;
        if (page_idx >= npages || sqe.len == 0 || sqe.len > page_sz - page_off) {
            return abi::kErrInval;
        }
        const hal::PhysAddr base_pa = (page_idx == 0)
            ? g_shm_pages[shm_id - 1]
            : g_shm_extra_pages[shm_id - 1][page_idx];
        const uint64_t pa = static_cast<uint64_t>(base_pa) + page_off;
        if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &pa, sizeof(pa))) {
            return abi::kErrPerm;
        }
        const size_t slot = static_cast<size_t>(shm_id - 1u);
        if (slot < kMaxShmObjects && (t->shm_owned_mask & (1ULL << slot)) == 0) {
            t->shm_owned_mask |= (1ULL << slot);
            __atomic_fetch_add(&g_shm_refs[slot], 1u, __ATOMIC_ACQ_REL);
        }
        return abi::kErrOk;
    }
    size_t num_pages = (sqe.len == 0) ? 1 : ((sqe.len + page_sz - 1) / page_sz);
    if (num_pages > 64 || (sqe.addr & (page_sz - 1u)) != 0) {
        return abi::kErrInval;
    }
    const hal::VirtAddr base_va = static_cast<hal::VirtAddr>(sqe.addr);
    const hal::VirtAddr uend = g_boot->user_vbase + g_boot->user_vsize;
    if (base_va < g_boot->user_vbase || base_va >= uend ||
        num_pages * static_cast<size_t>(page_sz) > static_cast<size_t>(uend - base_va)) {
        return abi::kErrInval;
    }
    if (task_va_range_busy(t, base_va, num_pages)) {
        return abi::kErrExists;
    }
    if (t->owned_page_count + num_pages > kMaxTaskPages) {
        return abi::kErrNoMem;
    }
    // op_flags == 2: 24-bit ISA DMA allocation (< 16 MiB, not crossing a 64 KiB boundary).
    const hal::PhysAddr pa = (sqe.op_flags == 2)
        ? g_pmm.alloc_contiguous_below(num_pages, 0x01000000u, 0x10000u)
        : g_pmm.alloc_contiguous(num_pages);
    if (pa == 0) {
        return abi::kErrNoMem;
    }
    for (size_t i = 0; i < num_pages; ++i) {
        const hal::PhysAddr p = pa + static_cast<hal::PhysAddr>(i) * page_sz;
        const hal::VirtAddr v = base_va + static_cast<hal::VirtAddr>(i) * page_sz;
        g_hal->phys_zero(p, page_sz);
        if (!g_hal->aspace_map_page(t->aspace, v, p, hal::kMapRead | hal::kMapWrite)) {
            for (size_t j = 0; j < i; ++j) {
                g_hal->aspace_map_page(t->aspace, base_va + static_cast<hal::VirtAddr>(j) * page_sz, 0, 0);
            }
            for (size_t j = 0; j < num_pages; ++j) {
                g_pmm.free_page(pa + static_cast<hal::PhysAddr>(j) * page_sz);
            }
            return abi::kErrInval;
        }
    }
    for (size_t i = 0; i < num_pages; ++i) {
        t->owned_pages[t->owned_page_count] = pa + static_cast<hal::PhysAddr>(i) * page_sz;
        t->owned_vas[t->owned_page_count] = base_va + static_cast<hal::VirtAddr>(i) * page_sz;
        t->owned_flags[t->owned_page_count] = static_cast<uint8_t>(hal::kMapRead | hal::kMapWrite);
        ++t->owned_page_count;
    }
    if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &pa, sizeof(pa))) {
        return abi::kErrPerm;
    }
    return abi::kErrOk;
}

void shm_free_if_unreferenced(size_t idx) {
    if (g_shm_refs[idx] == 0 && g_shm_pages[idx] != 0) {
        const size_t npages = g_shm_page_counts[idx] > 0 ? g_shm_page_counts[idx] : 1u;
        for (size_t p = 0; p < npages; ++p) {
            const hal::PhysAddr pa = (p == 0) ? g_shm_pages[idx] : g_shm_extra_pages[idx][p];
            if (pa != 0) g_pmm.free_page(pa);
            g_shm_extra_pages[idx][p] = 0;
        }
        g_shm_pages[idx] = 0;
        g_shm_page_counts[idx] = 0;
        g_shm_owner[idx] = 0;
        g_shm_allowed_mask[idx] = 0;
    }
}

int32_t handle_shm_create(Task* t, const abi::Sqe& sqe) {
    size_t slot = kMaxShmObjects;
    for (size_t i = 0; i < g_shm_count && i < kMaxShmObjects; ++i) {
        if (g_shm_pages[i] == 0) { slot = i; break; }
    }
    if (slot == kMaxShmObjects) {
        if (g_shm_count >= kMaxShmObjects) return abi::kErrNoMem;
        slot = g_shm_count;
    }
    const uint32_t page_sz = g_boot->page_size;
    const uint32_t page_shift = static_cast<uint32_t>(__builtin_ctz(page_sz));
    const uint64_t npages64 = (sqe.len > page_sz)
        ? ((static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) >> page_shift)
        : 1ULL;
    if (npages64 == 0 || npages64 > kMaxShmPagesPerObj) return abi::kErrInval;
    const size_t npages = static_cast<size_t>(npages64);
    for (size_t p = 0; p < npages; ++p) {
        const hal::PhysAddr pa = g_pmm.alloc_page();
        if (pa == 0) {
            for (size_t j = 0; j < p; ++j) g_pmm.free_page(g_shm_extra_pages[slot][j]);
            return abi::kErrNoMem;
        }
        g_hal->phys_zero(pa, page_sz);
        g_shm_extra_pages[slot][p] = pa;
    }
    g_shm_pages[slot] = g_shm_extra_pages[slot][0];
    g_shm_page_counts[slot] = static_cast<uint8_t>(npages);
    g_shm_refs[slot] = 1;
    g_shm_owner[slot] = t->id;
    g_shm_allowed_mask[slot] = (1ULL << g_current_idx);
    if (t->is_server) {
        for (size_t i = 0; i < kMaxServices; ++i) {
            if (g_services[i].active && g_services[i].remote_cpu == 0 &&
                g_services[i].owner_task_idx == g_current_idx &&
                g_services[i].last_client_slot < kMaxTasks) {
                g_shm_allowed_mask[slot] |= (1ULL << g_services[i].last_client_slot);
            }
        }
    }
    t->shm_owned_mask |= (1ULL << slot);
    if (slot >= g_shm_count) {
        abi::atomic_store_rel(&g_shm_count, static_cast<uint32_t>(slot + 1));
    }
    return static_cast<int32_t>(slot + 1); // 1-based shm_id
}

int32_t handle_shm_map(Task* t, const abi::Sqe& sqe) {
    if (sqe.handle == 0 || sqe.handle > g_shm_count) {
        return abi::kErrInval;
    }
    const size_t idx = sqe.handle - 1;
    const hal::PhysAddr pa0 = g_shm_pages[idx];
    if (pa0 == 0) {
        return abi::kErrInval;
    }
    if (!shm_can_access(g_current_idx, sqe.handle)) {
        return abi::kErrPerm;
    }
    const uint32_t page_sz = g_boot->page_size;
    const size_t total_pages = g_shm_page_counts[idx] > 0 ? g_shm_page_counts[idx] : 1u;
    size_t map_pages = total_pages;
    if (sqe.len > 0) {
        if (sqe.len > total_pages * page_sz) {
            map_pages = total_pages;
        } else {
            const size_t req_pages = (sqe.len + page_sz - 1u) / page_sz;
            if (req_pages < map_pages) map_pages = req_pages;
        }
    }
    const hal::VirtAddr va = static_cast<hal::VirtAddr>(sqe.addr);
    if (idx < kMaxShmObjects && (t->shm_mask & (1ULL << idx)) != 0) {
        if (t->shm_vas[idx] == va && map_pages <= t->shm_map_pages[idx]) {
            return abi::kErrOk; // Idempotent re-map at same VA
        }
        return abi::kErrInval; // Prevent duplicate mapping overwriting shm_vas[idx] (UAF)
    }
    const uint64_t map_bytes = static_cast<uint64_t>(map_pages) * page_sz;
    if ((va & (page_sz - 1u)) != 0 || va < g_boot->user_vbase ||
        map_bytes > g_boot->user_vsize || va > g_boot->user_vbase + g_boot->user_vsize - map_bytes) {
        return abi::kErrPerm;
    }
    if (task_va_range_busy(t, va, map_pages)) {
        return abi::kErrExists;
    }
    if (t->pinned_ring_ptr != nullptr &&
        t->pinned_ring_va < va + map_bytes && t->pinned_ring_va + sizeof(abi::IoRing) > va) {
        t->pinned_ring_ptr = nullptr;
        t->pinned_ring_va = 0;
    }
    for (size_t p = 0; p < map_pages; ++p) {
        const hal::PhysAddr pa = (p == 0) ? pa0 : g_shm_extra_pages[idx][p];
        if (!g_hal->aspace_map_page(t->aspace, va + p * page_sz, pa, hal::kMapRead | hal::kMapWrite)) {
            for (size_t j = 0; j < p; ++j) g_hal->aspace_map_page(t->aspace, va + j * page_sz, 0, 0);
            return abi::kErrInval;
        }
    }
    if (idx < kMaxShmObjects) {
        t->shm_vas[idx] = va;
        t->shm_map_pages[idx] = static_cast<uint8_t>(map_pages);
        if ((t->shm_mask & (1ULL << idx)) == 0) {
            t->shm_mask |= (1ULL << idx);
            __atomic_fetch_add(&g_shm_refs[idx], 1u, __ATOMIC_ACQ_REL);
        }
    }
    return abi::kErrOk;
}

int32_t handle_shm_unmap(Task* t, const abi::Sqe& sqe) {
    if (sqe.handle == 0 || sqe.handle > g_shm_count) {
        return abi::kErrInval;
    }
    const size_t idx = sqe.handle - 1;
    const uint32_t page_sz = g_boot->page_size;
    if (idx < kMaxShmObjects && (t->shm_mask & (1ULL << idx)) != 0) {
        const hal::VirtAddr va = t->shm_vas[idx];
        const size_t np = t->shm_map_pages[idx];
        if (va != 0 && t->aspace != hal::kInvalidAspace) {
            for (size_t p = 0; p < np; ++p) {
                g_hal->aspace_map_page(t->aspace, va + p * page_sz, 0, 0);
            }
            tlb_shootdown_broadcast(t->aspace);
        }
        t->shm_vas[idx] = 0;
        t->shm_map_pages[idx] = 0;
        t->shm_mask &= ~(1ULL << idx);
        if (g_shm_refs[idx] > 0) __atomic_fetch_sub(&g_shm_refs[idx], 1u, __ATOMIC_ACQ_REL);
    }
    if (idx < kMaxShmObjects && (t->shm_owned_mask & (1ULL << idx)) != 0) {
        t->shm_owned_mask &= ~(1ULL << idx);
        if (g_shm_refs[idx] > 0) __atomic_fetch_sub(&g_shm_refs[idx], 1u, __ATOMIC_ACQ_REL);
    }
    shm_free_if_unreferenced(idx);
    return abi::kErrOk;
}

void release_task_shm(Task& t) {
    const uint32_t page_sz = g_boot->page_size;
    for (size_t idx = 0; idx < kMaxShmObjects; ++idx) {
        bool touched = false;
        if ((t.shm_mask & (1ULL << idx)) != 0) {
            const hal::VirtAddr va = t.shm_vas[idx];
            const size_t np = t.shm_map_pages[idx];
            if (va != 0 && t.aspace != hal::kInvalidAspace) {
                for (size_t p = 0; p < np; ++p) {
                    g_hal->aspace_map_page(t.aspace, va + p * page_sz, 0, 0);
                }
            }
            t.shm_vas[idx] = 0;
            t.shm_map_pages[idx] = 0;
            t.shm_mask &= ~(1ULL << idx);
            if (g_shm_refs[idx] > 0) __atomic_fetch_sub(&g_shm_refs[idx], 1u, __ATOMIC_ACQ_REL);
            touched = true;
        }
        if ((t.shm_owned_mask & (1ULL << idx)) != 0) {
            t.shm_owned_mask &= ~(1ULL << idx);
            if (g_shm_refs[idx] > 0) __atomic_fetch_sub(&g_shm_refs[idx], 1u, __ATOMIC_ACQ_REL);
            touched = true;
        }
        if (touched) shm_free_if_unreferenced(idx);
    }
}

bool spawn_elf_task(const hal::BootInfo& boot, uint32_t id, const char* mod_name,
                    uint32_t caps, bool is_server, hal::Word entry_arg = 0,
                    const Task* parent = nullptr);

Task* find_task_by_id(uint32_t tid) {
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].state != TaskState::kUnused && g_tasks[i].id == tid) {
            return &g_tasks[i];
        }
    }
    return nullptr;
}

void close_task_fds(Task& t) {
    for (size_t i = 0; i < kMaxFds; ++i) {
        const FdEntry& fd = t.fds[i];
        if (fd.kind == FdKind::kPipeRead && fd.service_idx < kMaxPipes && g_pipes[fd.service_idx].active) {
            if (g_pipes[fd.service_idx].read_open > 0) --g_pipes[fd.service_idx].read_open;
            wake_pipe_waiters(fd.service_idx, 0);
            if (g_pipes[fd.service_idx].read_open == 0 && g_pipes[fd.service_idx].write_open == 0) {
                g_pipes[fd.service_idx].active = false;
            }
        } else if (fd.kind == FdKind::kPipeWrite && fd.service_idx < kMaxPipes && g_pipes[fd.service_idx].active) {
            if (g_pipes[fd.service_idx].write_open > 0) --g_pipes[fd.service_idx].write_open;
            wake_pipe_waiters(fd.service_idx, 0);
            if (g_pipes[fd.service_idx].read_open == 0 && g_pipes[fd.service_idx].write_open == 0) {
                g_pipes[fd.service_idx].active = false;
            }
        } else if (fd.kind == FdKind::kSocket) {
            if (fd.service_idx < kMaxPipes && g_pipes[fd.service_idx].active) {
                if (g_pipes[fd.service_idx].read_open > 0) --g_pipes[fd.service_idx].read_open;
                wake_pipe_waiters(fd.service_idx, 0);
                if (g_pipes[fd.service_idx].read_open == 0 && g_pipes[fd.service_idx].write_open == 0) {
                    g_pipes[fd.service_idx].active = false;
                }
            }
            if (fd.server_fid < kMaxPipes && g_pipes[fd.server_fid].active) {
                if (g_pipes[fd.server_fid].write_open > 0) --g_pipes[fd.server_fid].write_open;
                wake_pipe_waiters(static_cast<uint8_t>(fd.server_fid), 0);
                if (g_pipes[fd.server_fid].read_open == 0 && g_pipes[fd.server_fid].write_open == 0) {
                    g_pipes[fd.server_fid].active = false;
                }
            }
        } else if (fd.kind == FdKind::kService && fd.server_fid != 0 &&
                   fd.service_idx < kMaxServices && g_services[fd.service_idx].active) {
            bool still_referenced = false;
            for (size_t ti = 0; ti < g_task_count && !still_referenced; ++ti) {
                if (g_tasks[ti].state == TaskState::kUnused) continue;
                for (size_t fi = 0; fi < kMaxFds; ++fi) {
                    if (&g_tasks[ti] == &t && fi == i) continue;
                    const FdEntry& o = g_tasks[ti].fds[fi];
                    if (o.kind == FdKind::kService && o.service_idx == fd.service_idx && o.server_fid == fd.server_fid) {
                        still_referenced = true;
                        break;
                    }
                }
            }
            ServiceEndpoint& svc = g_services[fd.service_idx];
            if (!still_referenced && svc.tail - svc.head < kServiceQueueCap) {
                abi::IpcMsg& msg = svc.queue[svc.tail % kServiceQueueCap];
                msg = abi::IpcMsg{};
                msg.req_id = g_next_req_id++;
                msg.client_id = t.id;
                msg.client_uid = t.uid;
                msg.client_gid = t.gid;
                msg.op = static_cast<uint32_t>(abi::OpCode::kClose);
                msg.fid = fd.server_fid;
                ++svc.tail;
                wake_service_waiters(fd.service_idx);
            }
        }
        t.fds[i].kind = FdKind::kNone;
        t.fds[i].flags = 0;
        t.fds[i].server_fid = 0;
    }
}

void kill_aspace_threads(hal::AspaceId aspace, const Task* exclude) {
    if (aspace == hal::kInvalidAspace) return;
    for (size_t i = 0; i < g_task_count; ++i) {
        Task& th = g_tasks[i];
        if (&th != exclude && th.state != TaskState::kUnused && th.is_thread && th.aspace == aspace) {
            close_task_fds(th);
            th.aspace = hal::kInvalidAspace;
            th.is_thread = false;
            th.owned_page_count = 0;
            th.blocked_futex_va = 0;
            th.state = TaskState::kUnused;
        }
    }
}

void free_task_vmas(Task& t, hal::AspaceId aspace) {
    if (!g_hal || !g_hal->aspace_query_page || aspace == hal::kInvalidAspace) {
        for (size_t i = 0; i < kMaxVmasPerTask; ++i) t.vmas[i].kind = VmaKind::kFree;
        return;
    }
    const uint32_t page_sz = g_boot->page_size;
    for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
        if (t.vmas[i].kind == VmaKind::kFree) continue;
        for (hal::VirtAddr va = t.vmas[i].start; va < t.vmas[i].end; va += page_sz) {
            hal::PhysAddr pa = 0;
            if (g_hal->aspace_query_page(aspace, va, &pa, nullptr) && pa != 0) {
                g_hal->aspace_map_page(aspace, va, 0, 0);
                g_pmm.free_page(pa);
            }
        }
        t.vmas[i].kind = VmaKind::kFree;
        t.vmas[i].start = 0;
        t.vmas[i].end = 0;
    }
}

hal::VirtAddr default_mmap_base() {
    if (g_boot && g_boot->user_vsize >= 8u * 1024u * 1024u) {
        return g_boot->user_vbase + 0x400000u; // +4 MiB: cleanly above ELF + low SHM/MMIO
    }
    return g_boot ? (g_boot->user_vbase + 0x140000u) : 0;
}

void reap_task(Task& child) {
    const uint32_t slot = static_cast<uint32_t>(&child - g_tasks);
    if (slot < 32) {
        const uint32_t bit = 1u << slot;
        for (size_t q = 0; q < kMaxDelegatedIrqs; ++q) {
            g_irq_owner[q] &= ~bit;
            __atomic_fetch_and(&g_irq_pending_mask[q], ~bit, __ATOMIC_ACQ_REL);
        }
    }
    if (slot < 64) {
        const uint64_t sbit = 1ULL << slot;
        for (size_t i = 0; i < kMaxShmObjects; ++i) {
            g_shm_allowed_mask[i] &= ~sbit;
        }
    }
    for (size_t i = 0; i < g_pci_dev_count; ++i) {
        if (g_pci_devs[i].owner_pid == child.id) g_pci_devs[i].owner_pid = 0;
    }
    close_task_fds(child);
    if (!child.is_thread) {
        if (child.aspace != hal::kInvalidAspace) {
            kill_aspace_threads(child.aspace, &child);
            free_task_vmas(child, child.aspace);
            g_hal->aspace_destroy(child.aspace);
            child.aspace = hal::kInvalidAspace;
        }
        for (size_t i = 0; i < child.owned_page_count; ++i) {
            if (child.owned_pages[i] != 0) {
                g_pmm.free_page(child.owned_pages[i]);
                child.owned_pages[i] = 0;
            }
        }
    } else {
        child.aspace = hal::kInvalidAspace;
        child.is_thread = false;
    }
    release_task_shm(child);
    child.owned_page_count = 0;
    child.blocked_futex_va = 0;
    child.chain_fd_plus1 = 0;
    child.chain_err = 0;
    child.chain_failed = false;
    child.batch_count = 0;
    child.batch_done = 0;
    child.batch_ready = false;
    child.pinned_ring_ptr = nullptr;
    child.pinned_ring_va = 0;
    for (size_t s = 0; s < kMaxServices; ++s) {
        if (g_services[s].last_client_slot == slot) g_services[s].last_client_slot = kMaxTasks;
    }
    child.state = TaskState::kUnused;
}

struct DynamicElfStage {
    hal::PhysAddr pa = 0;
    size_t pages = 0;
    uint8_t* data = nullptr;

    bool alloc_and_copy(hal::VirtAddr user_va, size_t len) {
        if (len < 52) return false;
        pages = (len + kern::Pmm::kPageSize - 1u) / kern::Pmm::kPageSize;
        if (pages == 0 || pages > g_pmm.free_pages()) { pages = 0; return false; }
        pa = g_pmm.alloc_contiguous(pages);
        if (pa == 0) { pages = 0; return false; }
#ifdef __mips__
        constexpr uintptr_t kDirectBase = 0xFFFFFFFF80000000ULL;
#else
        constexpr uintptr_t kDirectBase = 0;
#endif
        data = reinterpret_cast<uint8_t*>(kDirectBase + static_cast<uintptr_t>(pa));
        if (!g_hal->copy_from_user(data, user_va, len)) {
            release();
            return false;
        }
        return true;
    }

    void release() {
        if (pa != 0 && pages > 0) {
            g_pmm.free_contiguous(pa, pages);
            pa = 0;
            pages = 0;
            data = nullptr;
        }
    }

    ~DynamicElfStage() { release(); }
};

bool spawn_elf_bytes(const hal::BootInfo& boot, uint32_t task_id, const char* name,
                     const uint8_t* elf_data, size_t elf_size, uint32_t caps,
                     bool is_server, hal::Word entry_arg, const Task* parent,
                     const char* init_args, size_t init_args_len, bool packed_args) {
    if (elf_size < 52 || elf_data[0] != 0x7Fu || elf_data[1] != 'E' ||
        elf_data[2] != 'L' || elf_data[3] != 'F') {
        return false;
    }
    size_t slot = kMaxTasks;
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].state == TaskState::kUnused) { slot = i; break; }
    }
    if (slot == kMaxTasks) {
        if (g_task_count >= kMaxTasks) return false;
        slot = g_task_count++;
    }

    const hal::AspaceId aspace = g_hal->aspace_create();
    if (aspace == hal::kInvalidAspace) return false;

    Task& t = g_tasks[slot];
    t.aspace = aspace;
    t.id = task_id;
    t.reserve_stdio = true;
    t.caps = caps;
    t.uid = parent ? parent->uid : 0u;
    t.gid = parent ? parent->gid : 0u;
    t.exit_code = 0;
    t.blocked_svc_idx = -1;
    t.blocked_req_id = 0;
    t.blocked_wait_tid = -1;
    t.blocked_irq = -1;
    t.blocked_needs_reply = false;
    t.blocked_deadline_ticks = 0;
    t.blocked_xcore = false;
    t.pending_ipc_done = false;
    t.pending_ipc_status = 0;
    t.pending_ipc_svc = 0;
    t.owned_page_count = 0;
    t.pinned_ring_va = 0;
    t.pinned_ring_ptr = nullptr;
    t.args[0] = '\0';
    t.args_len = 0;
    if (parent && parent->env_len > 0) {
        for (size_t i = 0; i <= parent->env_len; ++i) t.env[i] = parent->env[i];
        t.env_len = parent->env_len;
    } else {
        t.env[0] = '\0';
        t.env_len = 0;
    }
    t.shm_mask = 0;
    t.shm_owned_mask = 0;
    for (size_t i = 0; i < kMaxShmObjects; ++i) { t.shm_vas[i] = 0; t.shm_map_pages[i] = 0; }
    t.blocked_req_owner = 0;
    t.cpu_ticks = 0;
    t.switches = 0;
    t.nice = parent ? parent->nice : 0;
    t.time_slice = slice_for_nice(t.nice);
    t.cpu_affinity = parent ? parent->cpu_affinity
                            : static_cast<uint8_t>(abi::atomic_load_acq(&g_core1_online) != 0 ? 0x3u : 0x1u);
    t.sleep_until_tick = 0;
    t.alarm_tick = 0;
    for (size_t s = 0; s < 32; ++s) t.sig_handlers[s] = 0;
    t.sig_stack_top = 0;
    t.pending_sig_mask = 0;
    t.in_signal = false;
    t.blocked_futex_va = 0;
    t.is_thread = false;
    t.blocked_pipe_idx = -1;
    t.blocked_pipe_dir = 0;
    if (parent && parent->cwd_len > 0) {
        for (size_t i = 0; i <= parent->cwd_len; ++i) t.cwd[i] = parent->cwd[i];
        t.cwd_len = parent->cwd_len;
    } else {
        t.cwd[0] = '/';
        t.cwd[1] = '\0';
        t.cwd_len = 1;
    }
    t.heap_next = boot.user_vbase + 0x140000;
    t.mmap_next = default_mmap_base();
    for (size_t i = 0; i < kMaxVmasPerTask; ++i) t.vmas[i].kind = VmaKind::kFree;
    t.is_server = is_server;
    if (!is_server) g_seen_client_task = true;
    t.state = TaskState::kRunnable;

    const hal::VirtAddr pie_bias = boot.user_vbase + 0x40000 + ((t.id & 7u) * 0x10000);
    const kern::ElfLoadResult elf = kern::load_elf(*g_hal, g_pmm, aspace, elf_data, elf_size, pie_bias);
    if (!elf.ok) {
        g_hal->aspace_destroy(aspace);
        t.state = TaskState::kUnused;
        return false;
    }
    for (size_t i = 0; i < elf.page_count && t.owned_page_count < kMaxTaskPages; ++i) {
        t.owned_pages[t.owned_page_count] = elf.pages[i];
        t.owned_vas[t.owned_page_count] = elf.vas[i];
        t.owned_flags[t.owned_page_count] = elf.flags[i];
        ++t.owned_page_count;
    }
    if (elf.bss_end > elf.bss_start) {
        t.vmas[0].kind      = VmaKind::kAnon;
        t.vmas[0].flags     = static_cast<uint8_t>(hal::kMapRead | hal::kMapWrite | kPageFlagLazy);
        t.vmas[0].has_guard = 0;
        t.vmas[0].svc_fd    = 0xFFu;
        t.vmas[0].file_off  = 0;
        t.vmas[0].mod_idx   = 0xFFFFFFFFu;
        t.vmas[0].start     = elf.bss_start;
        t.vmas[0].end       = elf.bss_end;
    }
    const hal::VirtAddr min_mmap = (elf.max_vaddr + 0x1FFFFFu) & ~static_cast<hal::VirtAddr>(0xFFFFFu);
    if (min_mmap > t.mmap_next) t.mmap_next = min_mmap;
    // 1 MiB demand-paged user stack growth region below the initial 16 KiB stack (guard page below).
    if (boot.user_vsize >= 8ULL * 1024 * 1024) {
        const hal::VirtAddr st_top  = boot.user_vbase + boot.user_vsize;
        const hal::VirtAddr st_init = st_top - 4u * boot.page_size;
        const hal::VirtAddr st_low  = st_top - 256u * boot.page_size;
        t.vmas[1].kind      = VmaKind::kAnon;
        t.vmas[1].flags     = static_cast<uint8_t>(hal::kMapRead | hal::kMapWrite | kPageFlagLazy);
        t.vmas[1].has_guard = 0;
        t.vmas[1].svc_fd    = 0xFFu;
        t.vmas[1].file_off  = 0;
        t.vmas[1].mod_idx   = 0xFFFFFFFFu;
        t.vmas[1].start     = st_low;
        t.vmas[1].end       = st_init;
    }

    constexpr size_t kUserStackPages = 4; // 16 KiB user stack
    const hal::VirtAddr stack_top = boot.user_vbase + boot.user_vsize;
    const hal::VirtAddr stack_base = stack_top - static_cast<hal::VirtAddr>(kUserStackPages * boot.page_size);
    for (size_t spg = 0; spg < kUserStackPages; ++spg) {
        const hal::PhysAddr spa = g_pmm.alloc_page();
        if (spa == 0) {
            g_hal->aspace_destroy(aspace);
            t.state = TaskState::kUnused;
            return false;
        }
        g_hal->phys_zero(spa, boot.page_size);
        const hal::VirtAddr sva = stack_base + static_cast<hal::VirtAddr>(spg * boot.page_size);
        if (!g_hal->aspace_map_page(aspace, sva, spa, hal::kMapRead | hal::kMapWrite)) {
            g_pmm.free_page(spa);
            g_hal->aspace_destroy(aspace);
            t.state = TaskState::kUnused;
            return false;
        }
        if (t.owned_page_count < kMaxTaskPages) {
            t.owned_pages[t.owned_page_count] = spa;
            t.owned_vas[t.owned_page_count] = sva;
            t.owned_flags[t.owned_page_count] = static_cast<uint8_t>(hal::kMapRead | hal::kMapWrite);
            ++t.owned_page_count;
        }
    }

    size_t nlen = 0;
    while (nlen < sizeof(t.name) - 1 && name[nlen] != '\0') {
        t.name[nlen] = name[nlen];
        ++nlen;
    }
    t.name[nlen] = '\0';
    for (size_t i = 0; i < kMaxFds; ++i) {
        t.fds[i].kind = FdKind::kNone;
        t.fds[i].service_idx = 0;
        t.fds[i].flags = 0;
        t.fds[i].server_fid = 0;
    }
    for (size_t i = 0; i < kMaxTaskBinds; ++i) {
        t.binds[i] = parent ? parent->binds[i] : NamespaceBind{};
    }
    copy_task_ns(t, parent);

    g_hal->aspace_switch(aspace);
    // SysV startup stack: argc, argv[], NULL, envp[], NULL, then the strings.
    const hal::VirtAddr str_va = stack_top - sizeof(t.args) - sizeof(t.env);
    hal::Word frame[1 + abi::kSpawnArgCount + 1 + sizeof(t.env) / 2 + 1]{};
    size_t words = 1;
    auto push_strings = [&](const char* src, size_t len, hal::VirtAddr va, size_t limit, bool packed) {
        char buf[sizeof(t.env)];
        auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n'; };
        for (size_t i = 0; i < len; ++i) buf[i] = src[i];
        buf[len] = '\0';
        size_t pos = 0;
        while (pos < len && limit > 0) {
            if (!packed && space(buf[pos])) { ++pos; continue; }
            frame[words++] = static_cast<hal::Word>(va + pos);
            --limit;
            while (pos < len && (packed ? buf[pos] != '\0' : !space(buf[pos]))) ++pos;
            if (pos < len) buf[pos++] = '\0';
        }
        ++words; // NULL terminator
        g_hal->copy_to_user(va, buf, packed ? len : len + 1);
    };
    push_strings(init_args_len || packed_args ? init_args : t.name,
                 init_args_len || packed_args ? init_args_len : nlen,
                 str_va, abi::kSpawnArgCount, packed_args);
    frame[0] = static_cast<hal::Word>(words - 2);
    push_strings(t.env, t.env_len, str_va + sizeof(t.args), sizeof(t.env) / 2, false);
    const size_t frame_bytes = words * sizeof(hal::Word);
    const hal::VirtAddr init_sp = (str_va - frame_bytes) & ~static_cast<hal::VirtAddr>(15);
    g_hal->copy_to_user(init_sp, frame, frame_bytes);
    const hal::Word arg = (entry_arg != 0) ? entry_arg : static_cast<hal::Word>(task_id);
    g_hal->task_init_context(&t.ctx, elf.entry, init_sp, arg);
    if (task_id >= g_next_task_id) g_next_task_id = task_id + 1;

    kwrite("[kern] spawned task #");
    kwrite_uint(task_id);
    kwrite(" (");
    kwrite(name);
    kwrite(") aspace=");
    kwrite_uint(aspace);
    kwrite(" entry=");
    kwrite_hex(elf.entry);
    kwrite("\n");
    return true;
}

int32_t handle_spawn(Task* caller, const abi::Sqe& sqe) {
    if ((caller->caps & kCapSpawn) == 0) {
        return abi::kErrPerm;
    }
    const bool from_elf_buf = (sqe.op_flags & abi::kSpawnElfBuf) != 0;
    DynamicElfStage elf_stage;
    char name[32];
    if (from_elf_buf) {
        if (!elf_stage.alloc_and_copy(static_cast<hal::VirtAddr>(sqe.addr), sqe.len)) {
            return (sqe.len < 52) ? abi::kErrInval : abi::kErrNoMem;
        }
        static constexpr char kDynName[] = "elf-exec";
        for (size_t i = 0; i < sizeof(kDynName); ++i) name[i] = kDynName[i];
    } else {
        if (sqe.len == 0 || sqe.len >= 32) {
            return abi::kErrInval;
        }
        if (!g_hal->copy_from_user(name, static_cast<hal::VirtAddr>(sqe.addr), sqe.len)) {
            return abi::kErrPerm;
        }
        name[sqe.len] = '\0';
    }
    char args_buf[abi::kSpawnArgBytes];
    size_t args_len = 0;
    const bool packed_args = (sqe.op_flags & abi::kSpawnArgv) != 0;
    if (packed_args && (!from_elf_buf || !sqe.aux[0] || !sqe.aux[1] || sqe.aux[1] > sizeof(args_buf)))
        return abi::kErrInval;
    if (sqe.aux[0] != 0 && sqe.aux[1] > 0) {
        args_len = static_cast<size_t>(sqe.aux[1]);
        if (!packed_args && args_len >= sizeof(args_buf)) args_len = sizeof(args_buf) - 1;
        if (!g_hal->copy_from_user(args_buf, static_cast<hal::VirtAddr>(sqe.aux[0]), args_len)) {
            return abi::kErrPerm;
        }
        if (packed_args) {
            size_t argc = 0;
            for (size_t i = 0; i < args_len; ++i) if (args_buf[i] == '\0') ++argc;
            if (args_buf[args_len - 1] != '\0' || argc > abi::kSpawnArgCount) return abi::kErrInval;
        } else {
            args_buf[args_len] = '\0';
        }
    }
    uint32_t new_id = g_next_task_id;
    for (size_t probe = 0; probe < kMaxTasks + 4u; ++probe) {
        if (find_task_by_id(new_id) == nullptr &&
            !(g_c1.task_count >= 2 && g_c1.tasks[1].id == new_id && g_c1.tasks[1].state != TaskState::kExited)) {
            break;
        }
        ++new_id;
    }
    const bool spawn_srv = (sqe.op_flags & abi::kSpawnServer) != 0;
    if (spawn_srv && (caller->caps & (kCapSuper | kCapServer)) == 0) {
        return abi::kErrPerm;
    }
    const uint32_t child_caps = (sqe.handle != 0)
        ? (caller->caps & sqe.handle)
        : (spawn_srv ? kCapServer
                     : (((sqe.op_flags & abi::kSpawnNoCaps) != 0) ? 0u : (caller->caps & ~kCapSuper)));
    const hal::Word entry_arg = static_cast<hal::Word>(new_id | ((sqe.op_flags & 0xFFu) << 16));

    // Dynamic multi-kernel spawn onto any online secondary worker core (2..N-1)
    // when caller affinity targets a worker core, or as load-balanced overflow from kSpawnCore1.
    if (!from_elf_buf && g_online_cpu_count > 2u) {
        uint32_t target_worker = hal::kMaxCpus;
        const uint32_t worker_mask = caller->cpu_affinity & g_online_cpu_mask &
                                     ~((1u << g_boot->boot_cpu_id) | (1u << g_sec_cpu_id));
        if (worker_mask != 0 && (caller->cpu_affinity & ((1u << g_boot->boot_cpu_id) | (1u << g_sec_cpu_id))) == 0) {
            for (uint32_t c = 0; c < hal::kMaxCpus; ++c) {
                if ((worker_mask & (1u << c)) != 0 && abi::atomic_load_acq(&g_cpus[c].online) != 0) {
                    target_worker = c;
                    break;
                }
            }
        } else if ((sqe.op_flags & abi::kSpawnCore1) != 0 && g_c1_remote_rec.tid != 0) {
            c0_drain_ic_ring();
            for (uint32_t step = 0; step < hal::kMaxCpus; ++step) {
                const uint32_t c = (g_worker_rr + step) % hal::kMaxCpus;
                if (c == g_boot->boot_cpu_id || c == g_sec_cpu_id) continue;
                if (abi::atomic_load_acq(&g_cpus[c].online) != 0 &&
                    g_cpus[c].remote_rec.tid == 0 &&
                    abi::atomic_load_acq(&g_cpus[c].handoff_ready) == 0) {
                    target_worker = c;
                    g_worker_rr = (c + 1u) % hal::kMaxCpus;
                    break;
                }
            }
        }
        if (target_worker < hal::kMaxCpus) {
            c0_drain_ic_ring();
            CpuRunq& wcpu = g_cpus[target_worker];
            if (wcpu.remote_rec.tid != 0 || abi::atomic_load_acq(&wcpu.handoff_ready) != 0) {
                return abi::kErrAgain;
            }
            const hal::BootModule* mod = find_module(*g_boot, name);
            if (!mod) return abi::kErrNoEnt;
            const hal::AspaceId aspace = g_hal->aspace_create();
            if (aspace == hal::kInvalidAspace) return abi::kErrNoMem;
            const hal::VirtAddr pie_bias = g_boot->user_vbase + 0x40000;
            const kern::ElfLoadResult elf = kern::load_elf(*g_hal, g_pmm, aspace, mod->data, mod->size, pie_bias);
            if (!elf.ok) {
                g_hal->aspace_destroy(aspace);
                return abi::kErrNoMem;
            }
            const hal::PhysAddr stack_pa = g_pmm.alloc_page();
            if (stack_pa == 0) {
                g_hal->aspace_destroy(aspace);
                return abi::kErrNoMem;
            }
            g_hal->phys_zero(stack_pa, g_boot->page_size);
            const hal::VirtAddr stack_va = g_boot->user_vbase + g_boot->user_vsize - g_boot->page_size;
            g_hal->aspace_map_page(aspace, stack_va, stack_pa, hal::kMapRead | hal::kMapWrite);

            wcpu.remote_rec.valid = false;
            wcpu.remote_rec.tid = new_id;
            wcpu.remote_rec.exit_code = 0;
            wcpu.remote_rec.aspace = aspace;
            wcpu.remote_rec.page_count = 0;
            for (size_t i = 0; i < elf.page_count && wcpu.remote_rec.page_count < 16; ++i) {
                wcpu.remote_rec.pages[wcpu.remote_rec.page_count++] = elf.pages[i];
            }
            if (wcpu.remote_rec.page_count < 16) {
                wcpu.remote_rec.pages[wcpu.remote_rec.page_count++] = stack_pa;
            }
            wcpu.handoff_task = Task{};
            wcpu.handoff_task.aspace = aspace;
            wcpu.handoff_task.id = new_id;
            wcpu.handoff_task.caps = child_caps;
            wcpu.handoff_task.is_server = false;
            wcpu.handoff_task.state = TaskState::kRunnable;
            wcpu.handoff_task.blocked_svc_idx = -1;
            for (size_t i = 0; i < args_len; ++i) wcpu.handoff_task.args[i] = args_buf[i];
            wcpu.handoff_task.args[args_len] = '\0';
            wcpu.handoff_task.args_len = args_len;
            if ((sqe.aux[2] & (1ULL << 32)) != 0) {
                const uint32_t out_fd = static_cast<uint32_t>(sqe.aux[2] & 0xFFFFu);
                if (out_fd < kMaxFds && caller->fds[out_fd].kind == FdKind::kPipeWrite) {
                    wcpu.handoff_task.fds[1] = caller->fds[out_fd];
                    ++g_pipes[caller->fds[out_fd].service_idx].write_open;
                }
            }
            g_hal->aspace_switch(aspace);
            g_hal->task_init_context(&wcpu.handoff_task.ctx, elf.entry,
                                     stack_va + g_boot->page_size - 16, entry_arg);
            g_hal->aspace_switch(caller->aspace);
            g_next_task_id = new_id + 1;
            abi::atomic_store_rel(&wcpu.handoff_ready, 1u);
            g_hal->ipi_send(target_worker);
            return static_cast<int32_t>(new_id);
        }
    }

    // Dynamic multi-kernel spawn onto Core 1 when kSpawnCore1 is set or caller is pinned to Core 1.
    if (!from_elf_buf && ((sqe.op_flags & abi::kSpawnCore1) != 0 || caller->cpu_affinity == 0x2u) &&
        abi::atomic_load_acq(&g_core1_online) != 0) {
        c0_drain_ic_ring();
        if (g_c1_remote_rec.tid != 0) return abi::kErrAgain;
        const hal::BootModule* mod = find_module(*g_boot, name);
        if (!mod) return abi::kErrNoEnt;
        const hal::AspaceId aspace = g_hal->aspace_create();
        if (aspace == hal::kInvalidAspace) return abi::kErrNoMem;
        const hal::VirtAddr pie_bias = g_boot->user_vbase + 0x40000;
        const kern::ElfLoadResult elf = kern::load_elf(*g_hal, g_pmm, aspace, mod->data, mod->size, pie_bias);
        if (!elf.ok) {
            g_hal->aspace_destroy(aspace);
            return abi::kErrNoMem;
        }
        const hal::PhysAddr stack_pa = g_pmm.alloc_page();
        if (stack_pa == 0) {
            g_hal->aspace_destroy(aspace);
            return abi::kErrNoMem;
        }
        g_hal->phys_zero(stack_pa, g_boot->page_size);
        const hal::VirtAddr stack_va = g_boot->user_vbase + g_boot->user_vsize - g_boot->page_size;
        g_hal->aspace_map_page(aspace, stack_va, stack_pa, hal::kMapRead | hal::kMapWrite);

        g_c1_remote_rec.valid = false;
        g_c1_remote_rec.tid = new_id;
        g_c1_remote_rec.exit_code = 0;
        g_c1_remote_rec.aspace = aspace;
        g_c1_remote_rec.page_count = 0;
        for (size_t i = 0; i < elf.page_count && g_c1_remote_rec.page_count < 16; ++i) {
            g_c1_remote_rec.pages[g_c1_remote_rec.page_count++] = elf.pages[i];
        }
        if (g_c1_remote_rec.page_count < 16) {
            g_c1_remote_rec.pages[g_c1_remote_rec.page_count++] = stack_pa;
        }

        g_xcore_spawn_task = Task{};
        g_xcore_spawn_task.aspace = aspace;
        g_xcore_spawn_task.id = new_id;
        g_xcore_spawn_task.caps = child_caps;
        g_xcore_spawn_task.is_server = false;
        g_xcore_spawn_task.state = TaskState::kRunnable;
        g_xcore_spawn_task.blocked_svc_idx = -1;
        for (size_t i = 0; i < args_len; ++i) g_xcore_spawn_task.args[i] = args_buf[i];
        g_xcore_spawn_task.args[args_len] = '\0';
        g_xcore_spawn_task.args_len = args_len;
        if ((sqe.aux[2] & (1ULL << 32)) != 0) {
            const uint32_t out_fd = static_cast<uint32_t>(sqe.aux[2] & 0xFFFFu);
            if (out_fd < kMaxFds && caller->fds[out_fd].kind == FdKind::kPipeWrite) {
                g_xcore_spawn_task.fds[1] = caller->fds[out_fd];
                ++g_pipes[caller->fds[out_fd].service_idx].write_open;
            }
        }
        g_hal->aspace_switch(aspace);
        g_hal->task_init_context(&g_xcore_spawn_task.ctx, elf.entry,
                                 stack_va + g_boot->page_size - 16, entry_arg);
        g_hal->aspace_switch(caller->aspace);
        g_next_task_id = new_id + 1;

        g_ic_to_core1.push(InterCoreMsg{
            .kind = 6, // kSpawnTask on Core 1
            .from_cpu = g_boot->boot_cpu_id,
            .payload = new_id,
            .reserved = 0,
        });
        g_hal->ipi_send(g_sec_cpu_id);
        return static_cast<int32_t>(new_id);
    }

    const bool ok = from_elf_buf
        ? spawn_elf_bytes(*g_boot, new_id, name, elf_stage.data, sqe.len, child_caps, spawn_srv, entry_arg, caller, args_buf, args_len, packed_args)
        : spawn_elf_task(*g_boot, new_id, name, child_caps, spawn_srv, entry_arg, caller);
    elf_stage.release();
    // Restore caller's address space after spawn_elf_task switched aspaces!
    g_hal->aspace_switch(caller->aspace);
    if (!ok) return abi::kErrNoMem;

    Task* child = find_task_by_id(new_id);
    if (child) {
        // Keep the legacy text representation for /proc/args consumers.
        if (packed_args) --args_len;
        for (size_t i = 0; i < args_len; ++i)
            child->args[i] = packed_args && args_buf[i] == '\0' ? ' ' : args_buf[i];
        child->args[args_len] = '\0';
        child->args_len = args_len;

        // Optional stdin (fd 0) / stdout (fd 1) FD inheritance for multi-process pipelines.
        if ((sqe.aux[2] & (1ULL << 32)) != 0) {
            const uint32_t in_fd = static_cast<uint32_t>((sqe.aux[2] >> 16) & 0xFFFFu);
            const uint32_t out_fd = static_cast<uint32_t>(sqe.aux[2] & 0xFFFFu);
            if (in_fd < kMaxFds && caller->fds[in_fd].kind != FdKind::kNone) {
                child->fds[0] = caller->fds[in_fd];
                if (child->fds[0].kind == FdKind::kPipeRead && child->fds[0].service_idx < kMaxPipes) {
                    ++g_pipes[child->fds[0].service_idx].read_open;
                } else if (child->fds[0].kind == FdKind::kSocket) {
                    if (child->fds[0].service_idx < kMaxPipes) ++g_pipes[child->fds[0].service_idx].read_open;
                    if (child->fds[0].server_fid < kMaxPipes) ++g_pipes[child->fds[0].server_fid].write_open;
                }
            }
            if (out_fd < kMaxFds && caller->fds[out_fd].kind != FdKind::kNone) {
                child->fds[1] = caller->fds[out_fd];
                if (child->fds[1].kind == FdKind::kPipeWrite && child->fds[1].service_idx < kMaxPipes) {
                    ++g_pipes[child->fds[1].service_idx].write_open;
                } else if (child->fds[1].kind == FdKind::kSocket) {
                    if (child->fds[1].service_idx < kMaxPipes) ++g_pipes[child->fds[1].service_idx].read_open;
                    if (child->fds[1].server_fid < kMaxPipes) ++g_pipes[child->fds[1].server_fid].write_open;
                }
            }
        }
    }
    return static_cast<int32_t>(new_id);
}

void cleanup_task_services(uint32_t owner_idx, bool remote_only) {
    for (size_t i = 0; i < kMaxServices; ++i) {
        ServiceEndpoint& svc = g_services[i];
        if (!svc.active) continue;
        const bool match = remote_only ? (svc.remote_cpu != 0) : (svc.remote_cpu == 0 && svc.owner_task_idx == owner_idx);
        if (!match) continue;
        while (svc.head != svc.tail) {
            const abi::IpcMsg& m = svc.queue[svc.head % kServiceQueueCap];
            wake_req_waiters(m.req_id, abi::kErrReset, kReqOwnerAny);
            ++svc.head;
        }
        g_ready_services &= ~(1ULL << i);
        svc.active = false;
        svc.remote_cpu = 0;
        svc.path[0] = '\0';
        svc.path_len = 0;
    }
    // Wake any client blocked on an already-popped in-flight single or batch request to this server.
    const uint32_t match_owner = remote_only ? kReqOwnerCore1 : owner_idx;
    for (size_t ti = 0; ti < g_task_count; ++ti) {
        Task& ct = g_tasks[ti];
        if (ct.state != TaskState::kBlocked || ct.blocked_req_owner != match_owner) continue;
        if (ct.batch_count > 0) {
            for (uint8_t k = 0; k < ct.batch_count; ++k) {
                if (ct.batch_req_ids[k] != 0) {
                    ct.batch_results[k] = abi::kErrReset;
                    ct.batch_req_ids[k] = 0;
                }
            }
            ct.batch_done = ct.batch_count;
            ct.batch_ready = true;
            ct.blocked_req_owner = 0;
            ct.blocked_deadline_ticks = 0;
            ct.state = TaskState::kRunnable;
        } else if (ct.blocked_req_id != 0) {
            ct.state = TaskState::kRunnable;
            ct.blocked_req_id = 0;
            ct.blocked_req_owner = 0;
            ct.blocked_deadline_ticks = 0;
            ct.blocked_xcore = false;
            if (ct.blocked_needs_reply) {
                ct.blocked_needs_reply = false;
                ct.pending_ipc_done = true;
                ct.pending_ipc_status = abi::kErrReset;
            }
        }
    }
    if (!remote_only && owner_idx < g_task_count) {
        const uint32_t dead_pid = g_tasks[owner_idx].id;
        for (size_t i = 0; i < g_pci_dev_count; ++i) {
            if (g_pci_devs[i].owner_pid == dead_pid) {
                g_pci_devs[i].owner_pid = 0;
            }
        }
    }
}

int32_t handle_kill(Task* caller, const abi::Sqe& sqe) {
    if ((caller->caps & kCapSuper) == 0) {
        return abi::kErrPerm;
    }
    const uint32_t target_id = sqe.handle;
    if (target_id == caller->id || target_id == 0) {
        return abi::kErrInval;
    }
    for (size_t i = 0; i < g_task_count; ++i) {
        Task& t = g_tasks[i];
        if (t.state != TaskState::kUnused && t.id == target_id) {
            if (t.state == TaskState::kExited) return abi::kErrOk;
            cleanup_task_services(static_cast<uint32_t>(i), false);
            close_task_fds(t);
            t.blocked_needs_reply = false;
            t.blocked_deadline_ticks = 0;
            t.blocked_req_id = 0;
            t.blocked_req_owner = 0;
            t.blocked_xcore = false;
            t.blocked_svc_idx = -1;
            t.exit_code = 137;
            t.state = TaskState::kExited;
            wake_task_waiters(t.id);
            kwrite("[kern] killed task #");
            kwrite_uint(t.id);
            kwrite(" (");
            kwrite(t.name);
            kwrite(")\n");
            return abi::kErrOk;
        }
    }
    if (g_c1.task_count >= 2 && target_id == g_c1.tasks[1].id && abi::atomic_load_acq(&g_core1_online) != 0) {
        cleanup_task_services(0, true);
        g_c1.tasks[1].state = TaskState::kExited;
        kwrite("[kern] killed task #");
        kwrite_uint(target_id);
        kwrite(" (tmpfs-srv)\n");
        return abi::kErrOk;
    }
    return abi::kErrNoEnt;
}

void deliver_signal(size_t task_idx, uint32_t sig) {
    Task& t = g_tasks[task_idx];
    if (t.state == TaskState::kUnused || t.state == TaskState::kExited) return;
    if (sig == 0 || sig > 31) return;
    if (sig == abi::kSigTstp) {
        t.state = TaskState::kStopped;
        return;
    }
    if (sig == abi::kSigCont) {
        if (t.state == TaskState::kStopped) t.state = TaskState::kRunnable;
        return;
    }
    const hal::VirtAddr handler = (sig == abi::kSigKill) ? abi::kSigDfl : t.sig_handlers[sig];
    if (handler == abi::kSigIgn) return;
    if (handler != abi::kSigDfl && t.sig_stack_top != 0) {
        if (t.in_signal) {
            t.pending_sig_mask |= (1u << sig);
            return;
        }
        t.saved_sig_ctx = t.ctx;
        t.in_signal = true;
        const hal::AspaceId prev_as = current_task()->aspace;
        if (t.aspace != prev_as) g_hal->aspace_switch(t.aspace);
        g_hal->task_init_context(&t.ctx, handler, t.sig_stack_top, static_cast<hal::Word>(sig));
        if (t.aspace != prev_as) g_hal->aspace_switch(prev_as);
        if (t.state == TaskState::kBlocked) {
            t.sleep_until_tick = 0;
            t.blocked_pipe_idx = -1;
            t.blocked_wait_tid = -1;
            t.blocked_futex_va = 0;
            t.blocked_svc_idx = -1;
            if (t.blocked_needs_reply) {
                t.blocked_needs_reply = false;
                t.blocked_deadline_ticks = 0;
                t.blocked_req_id = 0;
                t.blocked_req_owner = 0;
                t.blocked_xcore = false;
                t.pending_ipc_done = true;
                t.pending_ipc_status = abi::kErrReset;
            } else if (t.batch_count > 0) {
                for (uint8_t k = 0; k < t.batch_count; ++k) {
                    if (t.batch_req_ids[k] != 0) {
                        t.batch_results[k] = abi::kErrReset;
                        t.batch_req_ids[k] = 0;
                    }
                }
                t.batch_done = t.batch_count;
                t.batch_ready = true;
                t.blocked_deadline_ticks = 0;
                t.blocked_req_owner = 0;
            } else {
                t.blocked_deadline_ticks = 0;
                t.blocked_req_id = 0;
                t.blocked_req_owner = 0;
                t.blocked_xcore = false;
            }
            t.state = TaskState::kRunnable;
        }
        return;
    }
    cleanup_task_services(static_cast<uint32_t>(task_idx), false);
    close_task_fds(t);
    t.sleep_until_tick = 0;
    t.alarm_tick = 0;
    t.blocked_pipe_idx = -1;
    t.blocked_wait_tid = -1;
    t.blocked_svc_idx = -1;
    t.blocked_needs_reply = false;
    t.blocked_deadline_ticks = 0;
    t.blocked_req_id = 0;
    t.blocked_req_owner = 0;
    t.blocked_xcore = false;
    t.batch_count = 0;
    t.batch_done = 0;
    t.batch_ready = false;
    t.exit_code = 128u + sig;
    t.state = TaskState::kExited;
    wake_task_waiters(t.id);
    kwrite("[kern] signal ");
    kwrite_uint(sig);
    kwrite(" -> task #");
    kwrite_uint(t.id);
    kwrite(" (");
    kwrite(t.name);
    kwrite(")\n");
}

int32_t handle_signal(Task* caller, const abi::Sqe& sqe) {
    if ((caller->caps & (kCapConsole | kCapSuper | kCapSpawn)) == 0) {
        return abi::kErrPerm;
    }
    const uint32_t target_id = sqe.handle, sig = sqe.op_flags;
    if (target_id == 0 || target_id == caller->id || sig == 0 || sig > 31) {
        return abi::kErrInval;
    }
    for (size_t i = 0; i < g_task_count; ++i) {
        Task& t = g_tasks[i];
        if (t.state != TaskState::kUnused && t.id == target_id) {
            if (t.is_server && (caller->caps & kCapSuper) == 0) {
                return abi::kErrPerm;
            }
            if ((caller->caps & kCapSuper) == 0 &&
                !((caller->caps & kCapConsole) != 0 && sig == abi::kSigInt) &&
                t.parent_tid != caller->id && t.uid != caller->uid) {
                return abi::kErrPerm;
            }
            if (t.state == TaskState::kExited) return abi::kErrOk;
            deliver_signal(i, sig);
            return abi::kErrOk;
        }
    }
    return abi::kErrNoEnt;
}

int32_t handle_chdir(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (sqe.len == 0 || sqe.len >= 64) {
        return abi::kErrInval;
    }
    char raw[64];
    if (!g_hal->copy_from_user(raw, static_cast<hal::VirtAddr>(sqe.addr), sqe.len)) {
        return abi::kErrPerm;
    }
    raw[sqe.len] = '\0';
    char cand[64];
    size_t cand_len = 0;
    resolve_cwd_path(t, raw, sqe.len, cand, &cand_len);
    if (cand_len > 1 && cand[cand_len - 1] == '/') {
        --cand_len;
        cand[cand_len] = '\0';
    }

    auto commit_cwd = [&]() -> int32_t {
        for (size_t i = 0; i <= cand_len; ++i) t->cwd[i] = cand[i];
        t->cwd_len = cand_len;
        return abi::kErrOk;
    };

    if (t->pending_ipc_done && t->pending_ipc_op == static_cast<uint8_t>(abi::OpCode::kChdir)) {
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        const int32_t st = t->pending_ipc_status;
        if (st < 0) return st;
        const uint32_t kind = (static_cast<uint32_t>(st) >> 28) & 0xFu;
        if (kind != 2u) return abi::kErrInval;
        return commit_cwd();
    }

    // 1. Built-in kernel virtual directories.
    if (str_eq(cand, cand_len, "/")     || str_eq(cand, cand_len, "/proc") ||
        str_eq(cand, cand_len, "/dev")  || str_eq(cand, cand_len, "/net")  ||
        str_eq(cand, cand_len, "/tmp")  || str_eq(cand, cand_len, "/etc")  ||
        str_eq(cand, cand_len, "/boot") || str_eq(cand, cand_len, "/srv")) {
        return commit_cwd();
    }
    // 2. /proc/<pid> for an active task.
    if (cand_len > 6 && prefix_matches(cand, cand_len, "/proc", 5)) {
        bool all_digits = true;
        uint32_t pid = 0;
        for (size_t i = 6; i < cand_len; ++i) {
            if (cand[i] < '0' || cand[i] > '9') { all_digits = false; break; }
            pid = pid * 10u + static_cast<uint32_t>(cand[i] - '0');
        }
        if (all_digits && find_task_by_id(pid) != nullptr) {
            return commit_cwd();
        }
    }
    // 3. Exact prefix service mountpoints (e.g. /fs, /ext2, /dev/pts, /net/tcp) or namespace binds.
    for (size_t i = 0; i < kMaxServices; ++i) {
        if (g_services[i].active && g_services[i].is_prefix &&
            str_eq(cand, cand_len, g_services[i].path)) {
            return commit_cwd();
        }
    }
    for (size_t i = 0; i < kMaxTaskBinds; ++i) {
        if (t->binds[i].active && str_eq(cand, cand_len, t->binds[i].alias)) {
            return commit_cwd();
        }
    }
    for (size_t i = 0; i < kMaxBinds; ++i) {
        if (g_binds[i].active && str_eq(cand, cand_len, g_binds[i].alias)) {
            return commit_cwd();
        }
    }
    // 4. Subdirectory inside a prefix-mounted server (e.g. /fs/sub, /ext2/bin): validate via kStat IPC.
    int32_t best_svc = -1;
    size_t best_len = 0;
    for (size_t i = 0; i < kMaxServices; ++i) {
        if (g_services[i].active && g_services[i].is_prefix &&
            g_services[i].path_len > best_len &&
            prefix_matches(cand, cand_len, g_services[i].path, g_services[i].path_len)) {
            best_svc = static_cast<int32_t>(i);
            best_len = g_services[i].path_len;
        }
    }
    if (best_svc >= 0) {
        ServiceEndpoint& svc = g_services[best_svc];
        if (svc.tail - svc.head >= kServiceQueueCap) {
            *should_resched = true;
            return abi::kErrAgain;
        }
        const char* sub = cand + best_len + 1;
        size_t sub_len = cand_len - best_len - 1;
        if (sub_len >= sizeof(abi::IpcMsg::data)) sub_len = sizeof(abi::IpcMsg::data) - 1;
        abi::IpcMsg& msg = svc.queue[svc.tail % kServiceQueueCap];
        msg = abi::IpcMsg{};
        msg.req_id = g_next_req_id++;
        msg.client_id = t->id;
        msg.client_uid = t->uid;
        msg.client_gid = t->gid;
        msg.op = static_cast<uint32_t>(abi::OpCode::kStat);
        msg.len = static_cast<uint32_t>(sub_len);
        msg.shm_id = 0;
        msg.shm_offset = 0;
        msg.file_offset = 0;
        msg.fid = 0;
        for (size_t i = 0; i < sub_len; ++i) msg.data[i] = sub[i];
        msg.data[sub_len] = '\0';
        ++svc.tail;
        wake_service_waiters(static_cast<uint32_t>(best_svc));
        t->state = TaskState::kBlocked;
        t->blocked_svc_idx = -1;
        t->blocked_req_id = msg.req_id;
        t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
        t->blocked_needs_reply = true;
        t->blocked_deadline_ticks = g_timer_ticks + kIpcReplyTimeoutTicks;
        t->pending_ipc_done = false;
        t->pending_ipc_op = static_cast<uint8_t>(abi::OpCode::kChdir);
        *should_resched = true;
        return abi::kErrAgain;
    }
    return abi::kErrNoEnt;
}

int32_t handle_sleep(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->sleep_until_tick == 0) {
        uint32_t delta_ticks = (sqe.op_flags + 9u) / 10u;
        if (delta_ticks == 0) delta_ticks = 1;
        t->sleep_until_tick = g_timer_ticks + static_cast<uint64_t>(delta_ticks);
    }
    if (g_timer_ticks >= t->sleep_until_tick) {
        t->sleep_until_tick = 0;
        return abi::kErrOk;
    }
    t->state = TaskState::kBlocked;
    *should_resched = true;
    return abi::kErrAgain;
}

int32_t handle_wait(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    const uint32_t target_id = sqe.handle;
    auto can_wait = [&](const Task& c) -> bool {
        return ((t->caps & kCapSuper) != 0) || (c.parent_tid == t->id) || (c.uid == t->uid);
    };
    if (target_id == 0) {
        // kWaitAny: reap any exited child/authorized task and return ((tid << 16) | (exit_code & 0xFFFF)).
        for (size_t i = 0; i < g_task_count; ++i) {
            if (g_tasks[i].state == TaskState::kExited && g_tasks[i].id != t->id && can_wait(g_tasks[i])) {
                const uint32_t tid = g_tasks[i].id, code = g_tasks[i].exit_code;
                reap_task(g_tasks[i]);
                return static_cast<int32_t>((tid << 16) | (code & 0xFFFFu));
            }
        }
        t->state = TaskState::kBlocked;
        t->blocked_wait_tid = 0;
        *should_resched = true;
        return abi::kErrAgain;
    }
    if (target_id == t->id) {
        return abi::kErrInval;
    }
    c0_drain_ic_ring();
    if (g_c1_remote_rec.tid == target_id && g_c1_remote_rec.tid != 0) {
        if (g_c1_remote_rec.valid) {
            const int32_t code = static_cast<int32_t>(g_c1_remote_rec.exit_code);
            g_c1_remote_rec.valid = false;
            g_c1_remote_rec.tid = 0;
            return code;
        }
        t->state = TaskState::kBlocked;
        t->blocked_wait_tid = static_cast<int32_t>(target_id);
        *should_resched = true;
        return abi::kErrAgain;
    }
    for (uint32_t c = 0; c < hal::kMaxCpus; ++c) {
        if (c == g_boot->boot_cpu_id || c == g_sec_cpu_id) continue;
        RemoteExitRecord& rec = g_cpus[c].remote_rec;
        if (rec.tid == target_id && rec.tid != 0) {
            if (rec.valid) {
                const int32_t code = static_cast<int32_t>(rec.exit_code);
                rec.valid = false;
                rec.tid = 0;
                return code;
            }
            t->state = TaskState::kBlocked;
            t->blocked_wait_tid = static_cast<int32_t>(target_id);
            t->blocked_xcore = true;
            *should_resched = true;
            return abi::kErrAgain;
        }
    }
    Task* child = find_task_by_id(target_id);
    if (!child) {
        return abi::kErrInval;
    }
    if (!can_wait(*child)) {
        return abi::kErrPerm;
    }
    if (child->state == TaskState::kExited) {
        const int32_t code = static_cast<int32_t>(child->exit_code);
        reap_task(*child);
        return code;
    }
    if ((sqe.op_flags & 1u) != 0u) {
        return abi::kErrAgain; // Non-blocking WNOHANG poll
    }
    t->state = TaskState::kBlocked;
    t->blocked_wait_tid = static_cast<int32_t>(target_id);
    *should_resched = true;
    return abi::kErrAgain;
}

Vma* alloc_vma_slot(Task* t) {
    for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
        if (t->vmas[i].kind == VmaKind::kFree) return &t->vmas[i];
    }
    return nullptr;
}

bool vma_range_overlaps(const Task* t, hal::VirtAddr start, hal::VirtAddr end) {
    const uint32_t page_sz = g_boot->page_size;
    for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
        if (t->vmas[i].kind == VmaKind::kFree) continue;
        const hal::VirtAddr vend = t->vmas[i].end + (t->vmas[i].has_guard ? page_sz : 0u);
        if (start < vend && end > t->vmas[i].start) return true;
    }
    return false;
}

bool find_free_va_range(const Task* t, hal::VirtAddr start_va, size_t reserve_bytes,
                        hal::VirtAddr guard_limit, hal::VirtAddr* out_va) {
    const uint32_t page_sz = g_boot->page_size;
    const size_t reserve_pages = reserve_bytes >> static_cast<uint32_t>(__builtin_ctz(page_sz));
    if (reserve_pages == 0) return false;
    hal::VirtAddr va = start_va;
    for (size_t skip = 0; skip < 4096u; ++skip) {
        if (va + reserve_bytes < va || va + reserve_bytes > guard_limit) {
            return false;
        }
        bool jumped = false;
        for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
            if (t->vmas[i].kind == VmaKind::kFree) continue;
            const hal::VirtAddr vend = t->vmas[i].end + (t->vmas[i].has_guard ? page_sz : 0u);
            if (va < vend && va + reserve_bytes > t->vmas[i].start) {
                if (vend <= va) return false;
                va = vend;
                jumped = true;
                break;
            }
        }
        if (jumped) continue;
        for (size_t i = 0; i < kMaxShmObjects; ++i) {
            if ((t->shm_mask & (1ULL << i)) == 0 || t->shm_vas[i] == 0) continue;
            const hal::VirtAddr sstart = t->shm_vas[i];
            const hal::VirtAddr send = sstart + static_cast<hal::VirtAddr>(t->shm_map_pages[i]) * page_sz;
            if (va < send && va + reserve_bytes > sstart) {
                if (send <= va) return false;
                va = send;
                jumped = true;
                break;
            }
        }
        if (jumped) continue;
        if (!task_va_range_busy(t, va, reserve_pages)) {
            *out_va = va;
            return true;
        }
        hal::VirtAddr next_va = va + page_sz;
        if (g_hal->aspace_query_page != nullptr) {
            for (size_t p = reserve_pages; p > 0; --p) {
                const hal::VirtAddr pva = va + static_cast<hal::VirtAddr>(p - 1u) * page_sz;
                hal::PhysAddr dummy_pa = 0;
                if (g_hal->aspace_query_page(t->aspace, pva, &dummy_pa, nullptr)) {
                    next_va = pva + page_sz;
                    break;
                }
            }
        }
        if (next_va <= va) return false;
        va = next_va;
    }
    return false;
}

int32_t handle_map(Task* t, const abi::Sqe& sqe) {
    const uint32_t page_sz = g_boot->page_size;
    const bool use_vma = (g_hal->aspace_query_page != nullptr);
    const uint64_t max_map_len = use_vma ? static_cast<uint64_t>(g_boot->user_vsize) : 262144ULL;
    if (sqe.len == 0 || sqe.len > max_map_len) {
        return abi::kErrInval;
    }
    // Enforce W^X on requested page protections (default prot bits == 0 -> R|W).
    const bool is_shared = (sqe.op_flags & abi::kMapShared) != 0;
    const bool is_file = (sqe.op_flags & abi::kMapFile) != 0;
    const bool is_guard = (sqe.op_flags & abi::kMapGuard) != 0;
    const bool is_lazy = (sqe.op_flags & abi::kMapLazy) != 0 && (!is_file || use_vma) && !is_shared;
    const uint32_t prot_bits = sqe.op_flags & (abi::kProtRead | abi::kProtWrite | abi::kProtExec);
    uint32_t map_flags = hal::kMapRead | hal::kMapWrite;
    if (prot_bits != 0) {
        if ((prot_bits & abi::kProtWrite) && (prot_bits & abi::kProtExec)) {
            return abi::kErrPerm;
        }
        map_flags = 0;
        if (prot_bits & abi::kProtRead)  map_flags |= hal::kMapRead;
        if (prot_bits & abi::kProtWrite) map_flags |= hal::kMapWrite;
        if (prot_bits & abi::kProtExec)  map_flags |= hal::kMapExec;
        if (map_flags == 0) {
            return abi::kErrInval;
        }
    }
    const hal::BootModule* file_mod = nullptr;
    uint32_t file_mod_idx = 0xFFFFFFFFu;
    uint8_t file_svc_fd = 0xFFu;
    size_t file_off = 0;
    if (is_file) {
        if (sqe.handle >= kMaxFds) {
            return abi::kErrBadFd;
        }
        if (t->fds[sqe.handle].kind == FdKind::kBootElf) {
            const uint32_t mi = t->fds[sqe.handle].service_idx;
            if (mi >= g_boot->module_count) return abi::kErrBadFd;
            file_mod = &g_boot->modules[mi];
            file_mod_idx = mi;
            file_off = static_cast<size_t>(sqe.aux[1]);
        } else if (use_vma && t->fds[sqe.handle].kind == FdKind::kService) {
            file_svc_fd = static_cast<uint8_t>(sqe.handle);
            file_off = static_cast<size_t>(sqe.aux[1]);
        } else {
            return abi::kErrBadFd;
        }
    }
    const uint32_t page_shift = static_cast<uint32_t>(__builtin_ctz(page_sz));
    const uint64_t num_pages64 = (static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) >> page_shift;
    const uint64_t map_bytes64 = num_pages64 << page_shift;
    const uint64_t reserve_bytes64 = map_bytes64 + (is_guard ? page_sz : 0ULL);
    if (num_pages64 == 0 || reserve_bytes64 < map_bytes64 || reserve_bytes64 > g_boot->user_vsize) {
        return abi::kErrInval;
    }
    const size_t num_pages = static_cast<size_t>(num_pages64);
    const size_t reserve_pages = num_pages + (is_guard ? 1u : 0u);
    if (!use_vma && num_pages > kMaxTaskPages - t->owned_page_count) {
        return abi::kErrNoMem;
    }
    const size_t map_bytes = static_cast<size_t>(map_bytes64);
    const size_t reserve_bytes = static_cast<size_t>(reserve_bytes64);
    // Reserve top 16 pages for stack growth + 1 unmapped guard page below it.
    const hal::VirtAddr guard_limit = g_boot->user_vbase + g_boot->user_vsize - 17u * page_sz;
    hal::VirtAddr base_va = static_cast<hal::VirtAddr>(sqe.addr);
    if (base_va == 0) {
        hal::VirtAddr& cursor = use_vma ? t->mmap_next : t->heap_next;
        if (cursor == 0) cursor = default_mmap_base();
        if (!find_free_va_range(t, cursor, reserve_bytes, guard_limit, &base_va)) {
            return abi::kErrNoMem;
        }
        if (base_va + reserve_bytes < base_va || base_va + reserve_bytes > guard_limit) {
            return abi::kErrNoMem;
        }
        if ((use_vma && vma_range_overlaps(t, base_va, base_va + reserve_bytes)) ||
            task_va_range_busy(t, base_va, reserve_pages)) {
            return abi::kErrNoMem;
        }
        cursor = base_va + reserve_bytes;
    } else {
        if ((base_va & (page_sz - 1u)) != 0 ||
            base_va < g_boot->user_vbase ||
            base_va + reserve_bytes < base_va ||
            base_va + reserve_bytes > guard_limit) {
            return abi::kErrInval;
        }
        if (use_vma && vma_range_overlaps(t, base_va, base_va + reserve_bytes)) {
            return abi::kErrInval;
        }
        if (task_va_range_busy(t, base_va, reserve_pages)) {
            return abi::kErrExists;
        }
    }

    if (use_vma) {
        Vma* v = alloc_vma_slot(t);
        if (!v) return abi::kErrNoMem;
        uint8_t vflags = static_cast<uint8_t>(map_flags);
        if (is_shared) vflags |= kPageFlagShared;
        if (is_lazy)   vflags |= kPageFlagLazy;
        if (!is_lazy) {
            for (size_t i = 0; i < num_pages; ++i) {
                const hal::PhysAddr pa = g_pmm.alloc_page();
                if (pa == 0) {
                    for (size_t j = 0; j < i; ++j) {
                        hal::PhysAddr rpa = 0;
                        if (g_hal->aspace_query_page(t->aspace, base_va + j * page_sz, &rpa, nullptr) && rpa != 0) {
                            g_hal->aspace_map_page(t->aspace, base_va + j * page_sz, 0, 0);
                            g_pmm.free_page(rpa);
                        }
                    }
                    return abi::kErrNoMem;
                }
                g_hal->phys_zero(pa, page_sz);
                if (file_mod != nullptr) {
                    const size_t off = file_off + i * page_sz;
                    if (off < file_mod->size) {
                        size_t copy_n = file_mod->size - off;
                        if (copy_n > page_sz) copy_n = page_sz;
                        g_hal->phys_write(pa, file_mod->data + off, copy_n);
                    }
                }
                if (!g_hal->aspace_map_page(t->aspace, base_va + i * page_sz, pa, map_flags)) {
                    g_pmm.free_page(pa);
                    for (size_t j = 0; j < i; ++j) {
                        hal::PhysAddr rpa = 0;
                        if (g_hal->aspace_query_page(t->aspace, base_va + j * page_sz, &rpa, nullptr) && rpa != 0) {
                            g_hal->aspace_map_page(t->aspace, base_va + j * page_sz, 0, 0);
                            g_pmm.free_page(rpa);
                        }
                    }
                    return abi::kErrNoMem;
                }
            }
        }
        v->kind      = is_file ? VmaKind::kFile : VmaKind::kAnon;
        v->flags     = vflags;
        v->has_guard = is_guard ? 1u : 0u;
        v->svc_fd    = file_svc_fd;
        v->file_off  = static_cast<uint32_t>(file_off);
        v->mod_idx   = file_mod_idx;
        v->start     = base_va;
        v->end       = base_va + map_bytes;
    } else {
        if (num_pages > kMaxTaskPages || t->owned_page_count + num_pages > kMaxTaskPages) {
            return abi::kErrNoMem;
        }
        if (task_va_range_busy(t, base_va, reserve_pages)) {
            return abi::kErrExists;
        }
        const size_t base_owned = t->owned_page_count;
        auto rollback_owned = [&](size_t count) {
            for (size_t j = 0; j < count; ++j) {
                const size_t idx = base_owned + j;
                if (t->owned_pages[idx] != 0) {
                    g_hal->aspace_map_page(t->aspace, t->owned_vas[idx], 0, 0);
                    g_pmm.free_page(t->owned_pages[idx]);
                }
                t->owned_pages[idx] = 0;
                t->owned_vas[idx] = 0;
                t->owned_flags[idx] = 0;
            }
            t->owned_page_count = base_owned;
        };
        for (size_t i = 0; i < num_pages; ++i) {
            if (is_lazy) {
                t->owned_pages[t->owned_page_count] = 0;
                t->owned_vas[t->owned_page_count] = base_va + i * page_sz;
                t->owned_flags[t->owned_page_count] = static_cast<uint8_t>(map_flags | kPageFlagLazy);
                ++t->owned_page_count;
                continue;
            }
            const hal::PhysAddr pa = g_pmm.alloc_page();
            if (pa == 0) {
                rollback_owned(i);
                return abi::kErrNoMem;
            }
            g_hal->phys_zero(pa, page_sz);
            if (file_mod != nullptr) {
                const size_t off = file_off + i * page_sz;
                if (off < file_mod->size) {
                    size_t copy_n = file_mod->size - off;
                    if (copy_n > page_sz) copy_n = page_sz;
                    g_hal->phys_write(pa, file_mod->data + off, copy_n);
                }
            }
            if (!g_hal->aspace_map_page(t->aspace, base_va + i * page_sz, pa, map_flags)) {
                g_pmm.free_page(pa);
                rollback_owned(i);
                return abi::kErrInval;
            }
            t->owned_pages[t->owned_page_count] = pa;
            t->owned_vas[t->owned_page_count] = base_va + i * page_sz;
            t->owned_flags[t->owned_page_count] = static_cast<uint8_t>(map_flags | (is_shared ? kPageFlagShared : 0u));
            ++t->owned_page_count;
        }
    }
    if (sqe.aux[0] != 0) {
        const uint64_t va64 = static_cast<uint64_t>(base_va);
        if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &va64, sizeof(va64))) {
            return abi::kErrPerm;
        }
    }
    return abi::kErrOk;
}

int32_t handle_unmap(Task* t, const abi::Sqe& sqe) {
    const uint32_t page_sz = g_boot->page_size;
    if (sqe.len == 0 || (sqe.addr & (page_sz - 1u)) != 0) {
        return abi::kErrInval;
    }
    const uint64_t aligned_len64 = (static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) & ~(static_cast<uint64_t>(page_sz) - 1ULL);
    if (aligned_len64 == 0 || aligned_len64 > g_boot->user_vsize) {
        return abi::kErrInval;
    }
    const hal::VirtAddr start_va = static_cast<hal::VirtAddr>(sqe.addr);
    const size_t aligned_len = static_cast<size_t>(aligned_len64);
    if (start_va + aligned_len < start_va) {
        return abi::kErrInval;
    }
    const hal::VirtAddr end_va = start_va + aligned_len;
    if (t->pinned_ring_ptr != nullptr &&
        t->pinned_ring_va + sizeof(abi::IoRing) > start_va && t->pinned_ring_va < end_va) {
        t->pinned_ring_ptr = nullptr;
        t->pinned_ring_va = 0;
    }
    size_t freed = 0;
    if (g_hal->aspace_query_page != nullptr) {
        for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
            Vma& v = t->vmas[i];
            if (v.kind == VmaKind::kFree || v.end <= start_va || v.start >= end_va) continue;
            const hal::VirtAddr lo = (start_va > v.start) ? start_va : v.start;
            const hal::VirtAddr hi = (end_va < v.end) ? end_va : v.end;
            const bool needs_split = (lo > v.start && hi < v.end);
            Vma* right = needs_split ? alloc_vma_slot(t) : nullptr;
            if (needs_split && !right) {
                if (freed > 0) tlb_shootdown_broadcast(t->aspace);
                return abi::kErrNoMem;
            }
            for (hal::VirtAddr va = lo; va < hi; va += page_sz) {
                hal::PhysAddr pa = 0;
                if (g_hal->aspace_query_page(t->aspace, va, &pa, nullptr) && pa != 0) {
                    g_hal->aspace_map_page(t->aspace, va, 0, 0);
                    g_pmm.free_page(pa);
                }
                ++freed;
            }
            if (lo == v.start && hi == v.end) {
                v.kind = VmaKind::kFree;
                v.start = 0;
                v.end = 0;
            } else if (lo == v.start) {
                if (v.kind == VmaKind::kFile) v.file_off += static_cast<uint32_t>(hi - v.start);
                v.start = hi;
            } else if (hi == v.end) {
                v.end = lo;
                v.has_guard = 0;
            } else {
                // Split VMA around hole [lo, hi)
                *right = v;
                right->start = hi;
                if (right->kind == VmaKind::kFile) right->file_off += static_cast<uint32_t>(hi - v.start);
                v.end = lo;
                v.has_guard = 0;
            }
        }
    }
    for (size_t i = 0; i < t->owned_page_count; ++i) {
        const bool is_lazy = (t->owned_pages[i] == 0 && (t->owned_flags[i] & kPageFlagLazy) != 0);
        if ((t->owned_pages[i] != 0 || is_lazy) && t->owned_vas[i] >= start_va && t->owned_vas[i] < end_va) {
            if (t->owned_pages[i] != 0) {
                g_hal->aspace_map_page(t->aspace, t->owned_vas[i], 0, 0);
                g_pmm.free_page(t->owned_pages[i]);
            }
            t->owned_pages[i] = 0;
            t->owned_vas[i] = 0;
            t->owned_flags[i] = 0;
            ++freed;
        }
    }
    if (freed > 0 && g_hal->aspace_query_page == nullptr) {
        // Reuse the slots and address range of a released temporary buffer.
        while (t->owned_page_count > 0 && t->owned_vas[t->owned_page_count - 1] == 0) {
            --t->owned_page_count;
        }
        if (end_va == t->heap_next && freed == aligned_len / page_sz) {
            t->heap_next = start_va;
        }
    }
    if (freed > 0) {
        tlb_shootdown_broadcast(t->aspace);
        return abi::kErrOk;
    }
    return abi::kErrInval;
}

int32_t handle_protect(Task* t, const abi::Sqe& sqe) {
    const uint32_t page_sz = g_boot->page_size;
    if (sqe.len == 0 || (sqe.addr & (page_sz - 1u)) != 0) {
        return abi::kErrInval;
    }
    if ((sqe.op_flags & abi::kProtWrite) && (sqe.op_flags & abi::kProtExec)) {
        return abi::kErrPerm;
    }
    uint32_t map_flags = 0;
    if (sqe.op_flags & abi::kProtRead)  map_flags |= hal::kMapRead;
    if (sqe.op_flags & abi::kProtWrite) map_flags |= hal::kMapWrite;
    if (sqe.op_flags & abi::kProtExec)  map_flags |= hal::kMapExec;
    if (map_flags == 0) {
        return abi::kErrInval;
    }
    const size_t aligned_len = (static_cast<size_t>(sqe.len) + page_sz - 1u) & ~(static_cast<size_t>(page_sz) - 1u);
    const hal::VirtAddr start_va = static_cast<hal::VirtAddr>(sqe.addr);
    if (aligned_len == 0 || start_va + aligned_len < start_va) {
        return abi::kErrInval;
    }
    const hal::VirtAddr end_va = start_va + aligned_len;
    if (t->pinned_ring_ptr != nullptr &&
        t->pinned_ring_va + sizeof(abi::IoRing) > start_va && t->pinned_ring_va < end_va) {
        t->pinned_ring_ptr = nullptr;
        t->pinned_ring_va = 0;
    }
    size_t updated = 0;
    if (g_hal->aspace_query_page != nullptr) {
        for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
            Vma& v = t->vmas[i];
            if (v.kind == VmaKind::kFree || v.end <= start_va || v.start >= end_va) continue;
            const hal::VirtAddr lo = (start_va > v.start) ? start_va : v.start;
            const hal::VirtAddr hi = (end_va < v.end) ? end_va : v.end;
            const bool is_shared = (v.flags & kPageFlagShared) != 0;
            const bool is_cow = !is_shared && ((v.flags & kPageFlagCow) != 0);
            const uint32_t hw_flags = is_cow ? (map_flags & ~hal::kMapWrite) : map_flags;
            for (hal::VirtAddr va = lo; va < hi; va += page_sz) {
                hal::PhysAddr pa = 0;
                if (g_hal->aspace_query_page(t->aspace, va, &pa, nullptr) && pa != 0) {
                    const bool pg_cow = is_cow || (!is_shared && g_pmm.ref_count(pa) > 1);
                    const uint32_t pflags = pg_cow ? (map_flags & ~hal::kMapWrite) : hw_flags;
                    if (!g_hal->aspace_map_page(t->aspace, va, pa, pflags)) return abi::kErrInval;
                }
                ++updated;
            }
            if (lo == v.start && hi == v.end) {
                uint8_t nf = static_cast<uint8_t>(map_flags);
                if (is_shared) nf |= kPageFlagShared;
                if (v.flags & kPageFlagLazy) nf |= kPageFlagLazy;
                if (is_cow && (map_flags & hal::kMapWrite) != 0) nf |= kPageFlagCow;
                v.flags = nf;
            }
        }
    }
    for (size_t i = 0; i < t->owned_page_count; ++i) {
        if (t->owned_pages[i] != 0 && t->owned_vas[i] >= start_va && t->owned_vas[i] < end_va) {
            const uint8_t cur_flags = t->owned_flags[i];
            const bool is_shared = (cur_flags & kPageFlagShared) != 0;
            const bool is_cow = !is_shared && (((cur_flags & kPageFlagCow) != 0) ||
                                               (g_pmm.ref_count(t->owned_pages[i]) > 1));
            const uint32_t hw_flags = is_cow ? (map_flags & ~hal::kMapWrite) : map_flags;
            if (!g_hal->aspace_map_page(t->aspace, t->owned_vas[i], t->owned_pages[i], hw_flags)) {
                return abi::kErrInval;
            }
            uint8_t new_flags = static_cast<uint8_t>(map_flags);
            if (is_shared) new_flags |= kPageFlagShared;
            if (is_cow && (map_flags & hal::kMapWrite) != 0) new_flags |= kPageFlagCow;
            t->owned_flags[i] = new_flags;
            ++updated;
        }
    }
    if (updated > 0) {
        tlb_shootdown_broadcast(t->aspace);
        return abi::kErrOk;
    }
    return abi::kErrInval;
}

int32_t handle_remap(Task* t, const abi::Sqe& sqe) {
    if (!g_hal->aspace_query_page) return abi::kErrInval;
    const uint32_t page_sz = g_boot->page_size;
    if (sqe.len == 0 || sqe.aux[0] == 0 || (sqe.addr & (page_sz - 1u)) != 0) return abi::kErrInval;
    const uint64_t old_bytes64 = (static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) & ~(static_cast<uint64_t>(page_sz) - 1ULL);
    const uint64_t new_bytes64 = (static_cast<uint64_t>(sqe.aux[0]) + page_sz - 1ULL) & ~(static_cast<uint64_t>(page_sz) - 1ULL);
    if (old_bytes64 == 0 || new_bytes64 == 0 || old_bytes64 > g_boot->user_vsize || new_bytes64 > 64ULL * 1024 * 1024) {
        return abi::kErrInval;
    }
    const size_t old_bytes = static_cast<size_t>(old_bytes64);
    const size_t new_bytes = static_cast<size_t>(new_bytes64);

    const hal::VirtAddr old_va = static_cast<hal::VirtAddr>(sqe.addr);
    Vma* v = nullptr;
    for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
        if (t->vmas[i].kind != VmaKind::kFree && t->vmas[i].start == old_va &&
            static_cast<size_t>(t->vmas[i].end - t->vmas[i].start) == old_bytes) {
            v = &t->vmas[i];
            break;
        }
    }
    if (!v) return abi::kErrInval;

    // In-place shrink: free tail pages directly without moving the VMA
    if (new_bytes <= old_bytes) {
        if (new_bytes < old_bytes && t->pinned_ring_ptr != nullptr &&
            t->pinned_ring_va + sizeof(abi::IoRing) > old_va + new_bytes &&
            t->pinned_ring_va < old_va + old_bytes) {
            t->pinned_ring_ptr = nullptr;
            t->pinned_ring_va = 0;
        }
        for (hal::VirtAddr va = old_va + new_bytes; va < old_va + old_bytes; va += page_sz) {
            hal::PhysAddr pa = 0;
            if (g_hal->aspace_query_page(t->aspace, va, &pa, nullptr) && pa != 0) {
                g_hal->aspace_map_page(t->aspace, va, 0, 0);
                g_pmm.free_page(pa);
            }
        }
        v->end = old_va + new_bytes;
        if (new_bytes < old_bytes) {
            tlb_shootdown_broadcast(t->aspace);
        }
        if (sqe.aux[1] != 0) {
            const uint64_t va64 = static_cast<uint64_t>(old_va);
            if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[1]), &va64, sizeof(va64))) return abi::kErrPerm;
        }
        return abi::kErrOk;
    }

    // Grow by relocating zero-copy to a fresh VA range (preserving all resident physical frames!)
    const hal::VirtAddr guard_limit = g_boot->user_vbase + g_boot->user_vsize - 17u * page_sz;
    const size_t reserve_bytes = new_bytes + (v->has_guard ? page_sz : 0u);
    if (reserve_bytes < new_bytes) return abi::kErrInval;
    const size_t reserve_pages = reserve_bytes >> static_cast<uint32_t>(__builtin_ctz(page_sz));
    if (t->mmap_next == 0) t->mmap_next = default_mmap_base();
    hal::VirtAddr new_va = t->mmap_next;
    if (!find_free_va_range(t, new_va, reserve_bytes, guard_limit, &new_va) ||
        new_va + reserve_bytes < new_va || new_va + reserve_bytes > guard_limit ||
        vma_range_overlaps(t, new_va, new_va + reserve_bytes) ||
        task_va_range_busy(t, new_va, reserve_pages)) {
        return abi::kErrNoMem;
    }

    for (size_t off = 0; off < old_bytes; off += page_sz) {
        hal::PhysAddr pa = 0;
        uint32_t hw_flags = 0;
        if (g_hal->aspace_query_page(t->aspace, old_va + off, &pa, &hw_flags) && pa != 0) {
            if (!g_hal->aspace_map_page(t->aspace, new_va + off, pa, hw_flags)) {
                // Roll back any pages already moved
                for (size_t r = 0; r < off; r += page_sz) {
                    hal::PhysAddr rpa = 0;
                    if (g_hal->aspace_query_page(t->aspace, new_va + r, &rpa, nullptr) && rpa != 0) {
                        g_hal->aspace_map_page(t->aspace, new_va + r, 0, 0);
                    }
                }
                return abi::kErrNoMem;
            }
        }
    }
    if (t->pinned_ring_ptr != nullptr &&
        t->pinned_ring_va + sizeof(abi::IoRing) > old_va &&
        t->pinned_ring_va < old_va + old_bytes) {
        t->pinned_ring_ptr = nullptr;
        t->pinned_ring_va = 0;
    }
    for (size_t off = 0; off < old_bytes; off += page_sz) {
        g_hal->aspace_map_page(t->aspace, old_va + off, 0, 0);
    }
    t->mmap_next = new_va + reserve_bytes;
    v->start = new_va;
    v->end   = new_va + new_bytes;
    v->flags |= kPageFlagLazy; // Grown tail pages fault in on demand
    tlb_shootdown_broadcast(t->aspace);
    if (sqe.aux[1] != 0) {
        const uint64_t va64 = static_cast<uint64_t>(new_va);
        if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[1]), &va64, sizeof(va64))) return abi::kErrPerm;
    }
    return abi::kErrOk;
}

int32_t handle_advise(Task* t, const abi::Sqe& sqe) {
    if (!g_hal->aspace_query_page) return abi::kErrOk;
    const uint32_t page_sz = g_boot->page_size;
    if (sqe.len == 0 || (sqe.addr & (page_sz - 1u)) != 0) return abi::kErrInval;
    const uint64_t aligned_len64 = (static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) & ~(static_cast<uint64_t>(page_sz) - 1ULL);
    if (aligned_len64 == 0 || aligned_len64 > g_boot->user_vsize) return abi::kErrInval;
    const hal::VirtAddr start_va = static_cast<hal::VirtAddr>(sqe.addr);
    const size_t aligned_len = static_cast<size_t>(aligned_len64);
    if (start_va + aligned_len < start_va) return abi::kErrInval;
    const hal::VirtAddr end_va = start_va + aligned_len;

    if (sqe.op_flags == abi::kAdvDontNeed) {
        for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
            Vma& v = t->vmas[i];
            if (v.kind != VmaKind::kAnon || (v.flags & kPageFlagShared) != 0) continue;
            if (v.end <= start_va || v.start >= end_va) continue;
            const hal::VirtAddr lo = (start_va > v.start) ? start_va : v.start;
            const hal::VirtAddr hi = (end_va < v.end) ? end_va : v.end;
            for (hal::VirtAddr va = lo; va < hi; va += page_sz) {
                hal::PhysAddr pa = 0;
                if (g_hal->aspace_query_page(t->aspace, va, &pa, nullptr) && pa != 0) {
                    g_hal->aspace_map_page(t->aspace, va, 0, 0);
                    g_pmm.free_page(pa);
                }
            }
            v.flags |= kPageFlagLazy;
        }
        tlb_shootdown_broadcast(t->aspace);
        return abi::kErrOk;
    }
    if (sqe.op_flags == abi::kAdvWillNeed) {
        for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
            Vma& v = t->vmas[i];
            if (v.kind == VmaKind::kFree || v.end <= start_va || v.start >= end_va) continue;
            const hal::VirtAddr lo = (start_va > v.start) ? start_va : v.start;
            const hal::VirtAddr hi = (end_va < v.end) ? end_va : v.end;
            const uint32_t mflags = static_cast<uint32_t>(v.flags & (hal::kMapRead | hal::kMapWrite | hal::kMapExec));
            for (hal::VirtAddr va = lo; va < hi; va += page_sz) {
                if (!g_hal->aspace_query_page(t->aspace, va, nullptr, nullptr)) {
                    const hal::PhysAddr pa = g_pmm.alloc_page();
                    if (pa == 0) return abi::kErrNoMem;
                    g_hal->phys_zero(pa, page_sz);
                    if (v.kind == VmaKind::kFile && v.mod_idx < g_boot->module_count) {
                        const hal::BootModule& m = g_boot->modules[v.mod_idx];
                        const size_t off = v.file_off + static_cast<size_t>(va - v.start);
                        if (off < m.size) {
                            size_t cn = m.size - off;
                            if (cn > page_sz) cn = page_sz;
                            g_hal->phys_write(pa, m.data + off, cn);
                        }
                    }
                    if (!g_hal->aspace_map_page(t->aspace, va, pa, mflags)) {
                        g_pmm.free_page(pa);
                        return abi::kErrNoMem;
                    }
                }
            }
        }
        return abi::kErrOk;
    }
    if (sqe.op_flags == abi::kAdvSync) {
        for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
            Vma& v = t->vmas[i];
            if (v.kind != VmaKind::kFile || v.end <= start_va || v.start >= end_va) continue;
            if (v.svc_fd != 0xFFu && (v.flags & kPageFlagShared) != 0) {
                const hal::VirtAddr eff_start = (start_va > v.start) ? start_va : v.start;
                const uint32_t rel_off = v.file_off + static_cast<uint32_t>(eff_start - v.start);
                if (sqe.aux[0] != 0) {
                    const uint64_t meta = (static_cast<uint64_t>(v.svc_fd) << 32) | static_cast<uint64_t>(rel_off);
                    if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &meta, sizeof(meta))) {
                        return abi::kErrPerm;
                    }
                }
                return static_cast<int32_t>(v.svc_fd);
            }
            return abi::kErrOk;
        }
        return abi::kErrInval;
    }
    return abi::kErrInval;
}

int32_t handle_thread_spawn(Task* parent, const abi::Sqe& sqe) {
    const hal::VirtAddr entry = static_cast<hal::VirtAddr>(sqe.addr);
    const hal::VirtAddr stack_top = static_cast<hal::VirtAddr>(sqe.aux[0]);
    const hal::Word arg0 = static_cast<hal::Word>(sqe.aux[1]);
    if (entry < g_boot->user_vbase || entry >= g_boot->user_vbase + g_boot->user_vsize ||
        stack_top < g_boot->user_vbase + 64 || stack_top > g_boot->user_vbase + g_boot->user_vsize ||
        (stack_top & 0xFu) != 0) {
        return abi::kErrInval;
    }
    size_t slot = kMaxTasks;
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].state == TaskState::kUnused) { slot = i; break; }
    }
    if (slot == kMaxTasks) {
        if (g_task_count >= kMaxTasks) return abi::kErrNoMem;
        slot = g_task_count++;
    }

    Task& t = g_tasks[slot];
    t.aspace = parent->aspace;
    t.id = g_next_task_id++;
    t.caps = parent->caps;
    t.uid = parent->uid;
    t.gid = parent->gid;
    t.exit_code = 0;
    t.blocked_svc_idx = -1;
    t.blocked_req_id = 0;
    t.blocked_wait_tid = -1;
    t.blocked_irq = -1;
    t.blocked_pipe_idx = -1;
    t.blocked_pipe_dir = 0;
    t.blocked_needs_reply = false;
    t.blocked_deadline_ticks = 0;
    t.blocked_xcore = false;
    t.pending_ipc_done = false;
    t.pending_ipc_status = 0;
    t.pending_ipc_svc = 0;
    t.owned_page_count = 0;
    t.pinned_ring_va = 0;
    t.pinned_ring_ptr = nullptr;
    t.args[0] = '\0';
    t.args_len = 0;
    t.reserve_stdio = parent->reserve_stdio;
    for (size_t i = 0; i <= parent->env_len; ++i) t.env[i] = parent->env[i];
    t.env_len = parent->env_len;
    for (size_t i = 0; i <= parent->cwd_len; ++i) t.cwd[i] = parent->cwd[i];
    t.cwd_len = parent->cwd_len;
    for (size_t i = 0; i < sizeof(t.name); ++i) t.name[i] = parent->name[i];
    t.shm_mask = 0;
    t.shm_owned_mask = 0;
    for (size_t i = 0; i < kMaxShmObjects; ++i) { t.shm_vas[i] = 0; t.shm_map_pages[i] = 0; }
    t.blocked_req_owner = 0;
    t.cpu_ticks = 0;
    t.switches = 0;
    t.nice = parent ? parent->nice : 0;
    t.time_slice = slice_for_nice(t.nice);
    t.cpu_affinity = parent ? parent->cpu_affinity
                            : static_cast<uint8_t>(abi::atomic_load_acq(&g_core1_online) != 0 ? 0x3u : 0x1u);
    t.sleep_until_tick = 0;
    t.alarm_tick = 0;
    t.blocked_futex_va = 0;
    t.heap_next = parent->heap_next;
    t.sleep_until_tick = 0;
    t.alarm_tick = 0;
    for (size_t s = 0; s < 32; ++s) t.sig_handlers[s] = 0;
    t.sig_stack_top = 0;
    t.pending_sig_mask = 0;
    t.in_signal = false;
    t.is_server = parent->is_server;
    t.is_thread = true;
    t.state = TaskState::kRunnable;

    for (size_t i = 0; i < kMaxFds; ++i) {
        t.fds[i].kind = FdKind::kNone;
        t.fds[i].service_idx = 0;
        t.fds[i].flags = 0;
        t.fds[i].server_fid = 0;
    }
    for (size_t i = 0; i < kMaxTaskBinds; ++i) {
        t.binds[i] = parent->binds[i];
    }
    copy_task_ns(t, parent);

    g_hal->task_init_context(&t.ctx, entry, stack_top, arg0);
    if (t.caps & (abi::kCapConsole | abi::kCapBlk | abi::kCapNet)) {
        g_hal->task_grant_io(&t.ctx);
    }
    return static_cast<int32_t>(t.id);
}

int32_t handle_futex_wait(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    const hal::VirtAddr va = static_cast<hal::VirtAddr>(sqe.addr);
    if ((va & 3u) != 0 || va < g_boot->user_vbase || va + 4 > g_boot->user_vbase + g_boot->user_vsize) {
        return abi::kErrInval;
    }
    uint32_t cur = 0;
    if (!g_hal->copy_from_user(&cur, va, sizeof(cur))) {
        return abi::kErrPerm;
    }
    if (cur != sqe.op_flags) {
        return abi::kErrOk;
    }
    t->state = TaskState::kBlocked;
    t->blocked_futex_va = va;
    *should_resched = true;
    return abi::kErrAgain;
}

int32_t handle_futex_wake(Task* t, const abi::Sqe& sqe) {
    const hal::VirtAddr va = static_cast<hal::VirtAddr>(sqe.addr);
    if ((va & 3u) != 0 || va < g_boot->user_vbase || va + 4 > g_boot->user_vbase + g_boot->user_vsize) {
        return abi::kErrInval;
    }
    const uint32_t max_wake = sqe.op_flags;
    int32_t woken = 0;
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].state == TaskState::kBlocked &&
            g_tasks[i].aspace == t->aspace &&
            g_tasks[i].blocked_futex_va == va) {
            g_tasks[i].blocked_futex_va = 0;
            g_tasks[i].state = TaskState::kRunnable;
            ++woken;
            if (max_wake != 0 && static_cast<uint32_t>(woken) >= max_wake) {
                break;
            }
        }
    }
    return woken;
}

alignas(16) static uint8_t g_fork_page_buf[kern::Pmm::kPageSize];

int32_t handle_fork(Task* parent, hal::VirtAddr ring_user_addr, Task** forked_child_out) {
    *forked_child_out = nullptr;
    if (parent->is_thread) return abi::kErrInval;

    size_t slot = kMaxTasks;
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].state == TaskState::kUnused) { slot = i; break; }
    }
    if (slot == kMaxTasks) {
        if (g_task_count >= kMaxTasks) return abi::kErrNoMem;
        slot = g_task_count++;
    }

    const hal::AspaceId aspace = g_hal->aspace_create();
    if (aspace == hal::kInvalidAspace) return abi::kErrNoMem;

    const uint32_t page_sz = g_boot->page_size;
    const hal::VirtAddr page_mask = static_cast<hal::VirtAddr>(page_sz - 1);
    const hal::VirtAddr ring_pg0 = ring_user_addr & ~page_mask;
    const hal::VirtAddr ring_pg1 = (ring_user_addr + sizeof(abi::IoRing) - 1) & ~page_mask;
    Task& child = g_tasks[slot];
    parent->pinned_ring_ptr = nullptr;
    parent->pinned_ring_va = 0;
    child.pinned_ring_ptr = nullptr;
    child.pinned_ring_va = 0;
    child.aspace = aspace;
    child.id = g_next_task_id++;
    child.parent_tid = parent->id;
    child.caps = parent->caps & ~kCapSuper;
    child.uid = parent->uid;
    child.gid = parent->gid;
    for (size_t i = 0; i < kMaxFds; ++i) child.fds[i] = FdEntry{FdKind::kNone, 0, 0, 0};
    child.exit_code = 0;
    child.blocked_svc_idx = -1;
    child.blocked_req_id = 0;
    child.blocked_wait_tid = -1;
    child.blocked_irq = -1;
    child.blocked_pipe_idx = -1;
    child.blocked_pipe_dir = 0;
    child.blocked_needs_reply = false;
    child.blocked_deadline_ticks = 0;
    child.blocked_xcore = false;
    child.pending_ipc_done = false;
    child.pending_ipc_status = 0;
    child.pending_ipc_svc = 0;
    child.owned_page_count = 0;
    child.shm_mask = 0;
    child.shm_owned_mask = 0;
    for (size_t i = 0; i < kMaxShmObjects; ++i) { child.shm_vas[i] = 0; child.shm_map_pages[i] = 0; }
    child.blocked_req_owner = 0;
    for (size_t i = 0; i < kMaxShmObjects; ++i) {
        if (((parent->shm_mask | parent->shm_owned_mask) & (1ULL << i)) != 0) {
            shm_grant(static_cast<uint32_t>(slot), static_cast<uint32_t>(i + 1));
        }
    }
    child.cpu_ticks = 0;
    child.switches = 0;
    child.nice = parent->nice;
    child.time_slice = slice_for_nice(child.nice);
    child.cpu_affinity = parent->cpu_affinity;
    child.sleep_until_tick = 0;
    child.alarm_tick = 0;
    for (size_t s = 0; s < 32; ++s) child.sig_handlers[s] = parent->sig_handlers[s];
    child.sig_stack_top = parent->sig_stack_top;
    child.pending_sig_mask = 0;
    child.in_signal = false;
    child.blocked_futex_va = 0;
    child.heap_next = parent->heap_next;
    child.mmap_next = parent->mmap_next;
    for (size_t i = 0; i < kMaxVmasPerTask; ++i) child.vmas[i].kind = VmaKind::kFree;
    child.is_server = false;
    child.is_thread = false;
    child.state = TaskState::kUnused;

    for (size_t i = 0; i < parent->owned_page_count; ++i) {
        if (parent->owned_pages[i] == 0) {
            if ((parent->owned_flags[i] & kPageFlagLazy) != 0 && child.owned_page_count < kMaxTaskPages) {
                child.owned_pages[child.owned_page_count] = 0;
                child.owned_vas[child.owned_page_count] = parent->owned_vas[i];
                child.owned_flags[child.owned_page_count] = parent->owned_flags[i];
                ++child.owned_page_count;
            }
            continue;
        }
        const hal::VirtAddr va = parent->owned_vas[i];
        const hal::PhysAddr pa = parent->owned_pages[i];
        const bool is_shared = (parent->owned_flags[i] & kPageFlagShared) != 0;
        const uint8_t base_flags = static_cast<uint8_t>(parent->owned_flags[i] & ~(kPageFlagCow | kPageFlagShared));
        const uint32_t mflags = base_flags != 0
                                    ? static_cast<uint32_t>(base_flags)
                                    : static_cast<uint32_t>(hal::kMapRead | hal::kMapWrite);
#ifdef __sparc__
        // SPARCv9 hardware register-window spills write directly to the user stack at TL=1;
        // eagerly copy stack pages on fork() while keeping all data/heap/BSS pages zero-copy CoW.
        const bool is_ring_page = (va == ring_pg0 || va == ring_pg1 ||
                                   va >= g_boot->user_vbase + g_boot->user_vsize - 4u * page_sz);
#else
        const bool is_ring_page = (va == ring_pg0 || va == ring_pg1);
#endif
        if (is_ring_page) {
            // Eagerly copy only the IoRing page(s) so kernel CQE writes for parent & child stay isolated.
            const hal::PhysAddr cpa = g_pmm.alloc_page();
            if (cpa == 0) {
                reap_task(child);
                return abi::kErrNoMem;
            }
            if (!g_hal->copy_from_user(g_fork_page_buf, va, page_sz)) {
                g_pmm.free_page(cpa);
                reap_task(child);
                return abi::kErrPerm;
            }
            g_hal->phys_write(cpa, g_fork_page_buf, page_sz);
            if (!g_hal->aspace_map_page(aspace, va, cpa, mflags)) {
                g_pmm.free_page(cpa);
                reap_task(child);
                return abi::kErrNoMem;
            }
            // If parent's ring page was CoW from an earlier fork, break CoW for parent now.
            if ((parent->owned_flags[i] & kPageFlagCow) != 0) {
                if (g_pmm.ref_count(pa) <= 1) {
                    g_hal->aspace_map_page(parent->aspace, va, pa, mflags);
                    parent->owned_flags[i] = static_cast<uint8_t>(mflags);
                } else {
                    const hal::PhysAddr ppa = g_pmm.alloc_page();
                    if (ppa == 0) {
                        g_pmm.free_page(cpa);
                        reap_task(child);
                        return abi::kErrNoMem;
                    }
                    g_hal->phys_write(ppa, g_fork_page_buf, page_sz);
                    g_hal->aspace_map_page(parent->aspace, va, ppa, mflags);
                    g_pmm.free_page(pa);
                    parent->owned_pages[i] = ppa;
                    parent->owned_flags[i] = static_cast<uint8_t>(mflags);
                }
            }
            child.owned_pages[child.owned_page_count] = cpa;
            child.owned_vas[child.owned_page_count] = va;
            child.owned_flags[child.owned_page_count] = static_cast<uint8_t>(mflags);
            ++child.owned_page_count;
        } else if (is_shared || (mflags & hal::kMapWrite) == 0) {
            // MAP_SHARED or Read-only/executable page: share zero-copy with refcount bump (no CoW).
            if (!g_pmm.retain_page(pa)) {
                reap_task(child);
                return abi::kErrNoMem;
            }
            if (!g_hal->aspace_map_page(aspace, va, pa, mflags)) {
                g_pmm.free_page(pa);
                reap_task(child);
                return abi::kErrNoMem;
            }
            child.owned_pages[child.owned_page_count] = pa;
            child.owned_vas[child.owned_page_count] = va;
            child.owned_flags[child.owned_page_count] = static_cast<uint8_t>(mflags | (is_shared ? kPageFlagShared : 0u));
            ++child.owned_page_count;
        } else {
            // Writable page: mark RO + CoW in both parent and child; copy lazily on write fault.
            const uint32_t ro_flags = mflags & ~hal::kMapWrite;
            if (!g_pmm.retain_page(pa)) {
                reap_task(child);
                return abi::kErrNoMem;
            }
            if (!g_hal->aspace_map_page(aspace, va, pa, ro_flags)) {
                g_pmm.free_page(pa);
                reap_task(child);
                return abi::kErrNoMem;
            }
            g_hal->aspace_map_page(parent->aspace, va, pa, ro_flags);
            parent->owned_flags[i] = static_cast<uint8_t>(mflags | kPageFlagCow);
            child.owned_pages[child.owned_page_count] = pa;
            child.owned_vas[child.owned_page_count] = va;
            child.owned_flags[child.owned_page_count] = static_cast<uint8_t>(mflags | kPageFlagCow);
            ++child.owned_page_count;
        }
    }

    // Clone VMA table (zero-copy MAP_SHARED / RO, CoW for writable private resident pages).
    if (g_hal->aspace_query_page != nullptr) {
        for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
            Vma& pv = parent->vmas[i];
            if (pv.kind == VmaKind::kFree) continue;
            child.vmas[i] = pv;
            const bool is_shared = (pv.flags & kPageFlagShared) != 0;
            const uint32_t mflags = static_cast<uint32_t>(pv.flags & (hal::kMapRead | hal::kMapWrite | hal::kMapExec));
            const bool make_cow = !is_shared && ((mflags & hal::kMapWrite) != 0);
            if (make_cow) {
                pv.flags |= kPageFlagCow;
                child.vmas[i].flags |= kPageFlagCow;
            }
            const uint32_t hw_flags = make_cow ? (mflags & ~hal::kMapWrite) : mflags;
            for (hal::VirtAddr va = pv.start; va < pv.end; va += page_sz) {
                hal::PhysAddr pa = 0;
                if (g_hal->aspace_query_page(parent->aspace, va, &pa, nullptr) && pa != 0) {
                    if (!g_pmm.retain_page(pa)) {
                        reap_task(child);
                        return abi::kErrNoMem;
                    }
                    if (!g_hal->aspace_map_page(aspace, va, pa, hw_flags)) {
                        g_pmm.free_page(pa);
                        reap_task(child);
                        return abi::kErrNoMem;
                    }
                    if (make_cow) {
                        g_hal->aspace_map_page(parent->aspace, va, pa, hw_flags);
                    }
                }
            }
        }
    }
    tlb_shootdown_broadcast(parent->aspace);

    child.ctx = parent->ctx;
    for (size_t i = 0; i < sizeof(child.name); ++i) child.name[i] = parent->name[i];
    for (size_t i = 0; i <= parent->args_len; ++i) child.args[i] = parent->args[i];
    child.args_len = parent->args_len;
    child.reserve_stdio = parent->reserve_stdio;
    for (size_t i = 0; i <= parent->env_len; ++i) child.env[i] = parent->env[i];
    child.env_len = parent->env_len;
    for (size_t i = 0; i <= parent->cwd_len; ++i) child.cwd[i] = parent->cwd[i];
    child.cwd_len = parent->cwd_len;
    for (size_t i = 0; i < kMaxTaskBinds; ++i) child.binds[i] = parent->binds[i];
    copy_task_ns(child, parent);
    for (size_t i = 0; i < kMaxFds; ++i) {
        child.fds[i] = parent->fds[i];
        if (child.fds[i].kind == FdKind::kPipeRead && child.fds[i].service_idx < kMaxPipes &&
            g_pipes[child.fds[i].service_idx].active) {
            ++g_pipes[child.fds[i].service_idx].read_open;
        } else if (child.fds[i].kind == FdKind::kPipeWrite && child.fds[i].service_idx < kMaxPipes &&
                   g_pipes[child.fds[i].service_idx].active) {
            ++g_pipes[child.fds[i].service_idx].write_open;
        } else if (child.fds[i].kind == FdKind::kSocket) {
            if (child.fds[i].service_idx < kMaxPipes && g_pipes[child.fds[i].service_idx].active) {
                ++g_pipes[child.fds[i].service_idx].read_open;
            }
            if (child.fds[i].server_fid < kMaxPipes && g_pipes[child.fds[i].server_fid].active) {
                ++g_pipes[child.fds[i].server_fid].write_open;
            }
        }
    }
    child.state = TaskState::kRunnable;
    *forked_child_out = &child;
    return static_cast<int32_t>(child.id);
}

int32_t handle_exec(Task* t, const abi::Sqe& sqe, hal::Word* entry_arg_out) {
    if (t->is_thread) return abi::kErrInval;
    t->pinned_ring_ptr = nullptr;
    t->pinned_ring_va = 0;
    const bool from_elf_buf = (sqe.op_flags & abi::kSpawnElfBuf) != 0;
    DynamicElfStage elf_stage;
    const uint8_t* elf_data = nullptr;
    size_t elf_size = 0;
    char name[32]{};
    if (from_elf_buf) {
        if (!elf_stage.alloc_and_copy(static_cast<hal::VirtAddr>(sqe.addr), sqe.len)) {
            return (sqe.len < 52) ? abi::kErrInval : abi::kErrNoMem;
        }
        elf_data = elf_stage.data;
        elf_size = sqe.len;
        static constexpr char kDyn[] = "elf-exec";
        for (size_t i = 0; i < sizeof(kDyn); ++i) name[i] = kDyn[i];
    } else {
        if (sqe.len == 0 || sqe.len >= sizeof(name)) return abi::kErrInval;
        if (!g_hal->copy_from_user(name, static_cast<hal::VirtAddr>(sqe.addr), sqe.len)) return abi::kErrPerm;
        name[sqe.len] = '\0';
        const hal::BootModule* mod = find_module(*g_boot, name);
        if (!mod) return abi::kErrNoEnt;
        elf_data = mod->data;
        elf_size = mod->size;
    }
    char args_buf[128]{};
    size_t args_len = 0;
    if (sqe.aux[0] != 0 && sqe.aux[1] > 0) {
        args_len = static_cast<size_t>(sqe.aux[1]);
        if (args_len >= sizeof(args_buf)) args_len = sizeof(args_buf) - 1;
        if (!g_hal->copy_from_user(args_buf, static_cast<hal::VirtAddr>(sqe.aux[0]), args_len)) return abi::kErrPerm;
        args_buf[args_len] = '\0';
    }

    const hal::AspaceId new_aspace = g_hal->aspace_create();
    if (new_aspace == hal::kInvalidAspace) return abi::kErrNoMem;

    const hal::VirtAddr pie_bias = g_boot->user_vbase + 0x40000 + (((t->id + 1u) & 7u) * 0x10000);
    const kern::ElfLoadResult elf = kern::load_elf(*g_hal, g_pmm, new_aspace, elf_data, elf_size, pie_bias);
    if (!elf.ok) {
        g_hal->aspace_destroy(new_aspace);
        return abi::kErrInval;
    }
    if (elf.page_count + 1u > kMaxTaskPages) {
        g_hal->aspace_destroy(new_aspace);
        for (size_t i = 0; i < elf.page_count; ++i) g_pmm.free_page(elf.pages[i]);
        return abi::kErrNoMem;
    }
    const uint32_t page_sz = g_boot->page_size;
    const hal::PhysAddr stack_pa = g_pmm.alloc_page();
    if (stack_pa == 0) {
        g_hal->aspace_destroy(new_aspace);
        for (size_t i = 0; i < elf.page_count; ++i) g_pmm.free_page(elf.pages[i]);
        return abi::kErrNoMem;
    }
    g_hal->phys_zero(stack_pa, page_sz);
    const hal::VirtAddr stack_va = g_boot->user_vbase + g_boot->user_vsize - page_sz;
    if (!g_hal->aspace_map_page(new_aspace, stack_va, stack_pa, hal::kMapRead | hal::kMapWrite)) {
        g_pmm.free_page(stack_pa);
        g_hal->aspace_destroy(new_aspace);
        for (size_t i = 0; i < elf.page_count; ++i) g_pmm.free_page(elf.pages[i]);
        return abi::kErrNoMem;
    }

    // Tear down the old address space while preserving PID, FDs, CWD, env, binds, and credentials!
    const hal::AspaceId old_aspace = t->aspace;
    kill_aspace_threads(old_aspace, t);
    free_task_vmas(*t, old_aspace);
    g_hal->aspace_switch(new_aspace);
    if (old_aspace != hal::kInvalidAspace) g_hal->aspace_destroy(old_aspace);
    for (size_t i = 0; i < t->owned_page_count; ++i) {
        if (t->owned_pages[i] != 0) g_pmm.free_page(t->owned_pages[i]);
    }
    release_task_shm(*t);

    t->aspace = new_aspace;
    t->owned_page_count = 0;
    for (size_t i = 0; i < elf.page_count && t->owned_page_count < kMaxTaskPages; ++i) {
        t->owned_pages[t->owned_page_count] = elf.pages[i];
        t->owned_vas[t->owned_page_count] = elf.vas[i];
        t->owned_flags[t->owned_page_count] = elf.flags[i];
        ++t->owned_page_count;
    }
    if (t->owned_page_count < kMaxTaskPages) {
        t->owned_pages[t->owned_page_count] = stack_pa;
        t->owned_vas[t->owned_page_count] = stack_va;
        t->owned_flags[t->owned_page_count] = static_cast<uint8_t>(hal::kMapRead | hal::kMapWrite);
        ++t->owned_page_count;
    }
    if (elf.bss_end > elf.bss_start) {
        t->vmas[0].kind      = VmaKind::kAnon;
        t->vmas[0].flags     = static_cast<uint8_t>(hal::kMapRead | hal::kMapWrite | kPageFlagLazy);
        t->vmas[0].has_guard = 0;
        t->vmas[0].svc_fd    = 0xFFu;
        t->vmas[0].file_off  = 0;
        t->vmas[0].mod_idx   = 0xFFFFFFFFu;
        t->vmas[0].start     = elf.bss_start;
        t->vmas[0].end       = elf.bss_end;
    }
    t->heap_next = g_boot->user_vbase + 0x140000;
    t->mmap_next = default_mmap_base();
    const hal::VirtAddr min_mmap = (elf.max_vaddr + 0x1FFFFFu) & ~static_cast<hal::VirtAddr>(0xFFFFFu);
    if (min_mmap > t->mmap_next) t->mmap_next = min_mmap;
    for (size_t s = 0; s < 32; ++s) t->sig_handlers[s] = 0;
    t->sig_stack_top = 0;
    t->pending_sig_mask = 0;
    t->in_signal = false;
    size_t nlen = 0;
    while (nlen + 1 < sizeof(t->name) && name[nlen] != '\0') { t->name[nlen] = name[nlen]; ++nlen; }
    t->name[nlen] = '\0';
    for (size_t i = 0; i <= args_len; ++i) t->args[i] = args_buf[i];
    t->args_len = args_len;

    const hal::Word entry_arg = static_cast<hal::Word>(t->id | ((sqe.op_flags & 0xFFu) << 16));
    g_hal->task_init_context(&t->ctx, elf.entry, stack_va + page_sz - 16, entry_arg);
    g_hal->task_set_current(&t->ctx, t->aspace);
    *entry_arg_out = entry_arg;
    return abi::kErrOk;
}

int32_t handle_irq_claim(Task* t, const abi::Sqe& sqe) {
    const hal::IrqId irq = sqe.handle;
    if (irq == 0 || irq >= kMaxDelegatedIrqs) {
        return abi::kErrInval;
    }
    bool irq_allowed = ((t->caps & abi::kCapSuper) != 0) || task_owns_pci_dev(t->id, irq);
    if (!irq_allowed && (t->caps & kCapConsole) != 0 &&
        (irq == g_boot->console_irq || irq == 1u || irq == 12u)) {
        irq_allowed = true;
    }
    if (!irq_allowed && (t->caps & kCapBlk) != 0 && irq == g_boot->blk_irq) {
        irq_allowed = true;
    }
    if (!irq_allowed && (t->caps & kCapNet) != 0 && irq == g_boot->net_irq) {
        irq_allowed = true;
    }
    if (!irq_allowed) {
        for (size_t i = 0; i < g_pci_dev_count; ++i) {
            const PciDevice& d = g_pci_devs[i];
            if (d.irq != irq) continue;
            if ((d.cls == abi::kPciClassStorage && (t->caps & kCapBlk) != 0) ||
                (d.cls == abi::kPciClassNetwork && (t->caps & kCapNet) != 0) ||
                (d.cls == abi::kPciClassDisplay && (t->caps & kCapConsole) != 0) ||
                (d.cls == abi::kPciClassMultimedia && (t->caps & kCapConsole) != 0) ||
                (d.cls == 0x0Cu && d.sub == 0x03u && (t->caps & kCapConsole) != 0) ||
                (d.vendor == abi::kPciVendVirtio && d.device == abi::kPciDevVirtioInpModern &&
                 (t->caps & kCapConsole) != 0)) {
                irq_allowed = true;
                break;
            }
        }
    }
    if (!irq_allowed) {
        return abi::kErrPerm;
    }
    const uint32_t slot = static_cast<uint32_t>(t - g_tasks);
    if (irq >= kMaxDelegatedIrqs || slot >= 32) {
        return abi::kErrInval;
    }
    g_irq_owner[irq] |= (1u << slot);
    __atomic_fetch_and(&g_irq_pending_mask[irq], ~(1u << slot), __ATOMIC_ACQ_REL);
    return g_hal->irq_enable(irq) ? abi::kErrOk : abi::kErrInval;
}

int32_t handle_irq_poll(Task* t, const abi::Sqe& sqe) {
    const hal::IrqId irq = sqe.handle;
    const uint32_t slot = static_cast<uint32_t>(t - g_tasks);
    if (irq >= kMaxDelegatedIrqs || slot >= 32 || (g_irq_owner[irq] & (1u << slot)) == 0) {
        return abi::kErrPerm;
    }
    const uint32_t bit = 1u << slot;
    const uint32_t prev = __atomic_fetch_and(&g_irq_pending_mask[irq], ~bit, __ATOMIC_ACQ_REL);
    const bool had = (prev & bit) != 0;
    if (had) {
        g_hal->irq_enable(irq);
    }
    return had ? 1 : 0;
}

int32_t handle_irq_wait(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    const hal::IrqId irq = sqe.handle;
    const uint32_t slot = static_cast<uint32_t>(t - g_tasks);
    if (irq >= kMaxDelegatedIrqs || slot >= 32 || (g_irq_owner[irq] & (1u << slot)) == 0) {
        return abi::kErrPerm;
    }
    const uint32_t bit = 1u << slot;
    if ((__atomic_fetch_and(&g_irq_pending_mask[irq], ~bit, __ATOMIC_ACQ_REL) & bit) != 0) {
        t->sleep_until_tick = 0;
        g_hal->irq_enable(irq);
        return 1;
    }
    if (sqe.op_flags > 0) {
        if (t->sleep_until_tick != 0 && g_timer_ticks >= t->sleep_until_tick) {
            t->sleep_until_tick = 0;
            t->blocked_irq = -1;
            return 0;
        }
        if (t->sleep_until_tick == 0) {
            uint32_t delta_ticks = (sqe.op_flags + 9u) / 10u;
            if (delta_ticks == 0) delta_ticks = 1;
            t->sleep_until_tick = g_timer_ticks + static_cast<uint64_t>(delta_ticks);
        }
    }
    t->state = TaskState::kBlocked;
    t->blocked_irq = static_cast<int32_t>(irq);
    g_hal->irq_enable(irq);
    if ((__atomic_fetch_and(&g_irq_pending_mask[irq], ~bit, __ATOMIC_ACQ_REL) & bit) != 0) {
        t->state = TaskState::kRunnable;
        t->blocked_irq = -1;
        t->sleep_until_tick = 0;
        g_hal->irq_enable(irq);
        return 1;
    }
    *should_resched = true;
    return abi::kErrAgain;
}

int32_t dispatch_sqe(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    switch (static_cast<abi::OpCode>(sqe.opcode)) {
        case abi::OpCode::kNop:
            return abi::kErrOk;
        case abi::OpCode::kOpen: {
            int32_t res = handle_open(t, sqe, should_resched);
            if (res == abi::kErrNoEnt) {
                *should_resched = true;
            }
            return res;
        }
        case abi::OpCode::kUnlink:
            return handle_unlink(t, sqe, should_resched);
        case abi::OpCode::kRename:
            return handle_rename(t, sqe, should_resched);
        case abi::OpCode::kRead:
            return handle_read(t, sqe, should_resched);
        case abi::OpCode::kWrite:
            return handle_write(t, sqe, should_resched);
        case abi::OpCode::kClose:
            return handle_close(t, sqe);
        case abi::OpCode::kServe:
            return handle_serve(t, sqe);
        case abi::OpCode::kIpcRecv: {
            int32_t res = handle_ipc_recv(t, sqe);
            if (res == abi::kErrAgain) {
                *should_resched = true;
            }
            return res;
        }
        case abi::OpCode::kIpcReply:
            return handle_ipc_reply(t, sqe);
        case abi::OpCode::kDevMap:
            return handle_dev_map(t, sqe);
        case abi::OpCode::kShmCreate:
            return handle_shm_create(t, sqe);
        case abi::OpCode::kShmMap:
            return handle_shm_map(t, sqe);
        case abi::OpCode::kShmUnmap:
            return handle_shm_unmap(t, sqe);
        case abi::OpCode::kBind:
            return handle_bind(t, sqe);
        case abi::OpCode::kDmaAlloc:
            return handle_dma_alloc(t, sqe);
        case abi::OpCode::kSpawn:
            return handle_spawn(t, sqe);
        case abi::OpCode::kIrqClaim:
            return handle_irq_claim(t, sqe);
        case abi::OpCode::kIrqPoll:
            return handle_irq_poll(t, sqe);
        case abi::OpCode::kIrqWait:
            return handle_irq_wait(t, sqe, should_resched);
        case abi::OpCode::kStat:
            return handle_prefix_meta_op(t, sqe, abi::OpCode::kStat, should_resched);
        case abi::OpCode::kMkdir:
            return handle_prefix_meta_op(t, sqe, abi::OpCode::kMkdir, should_resched);
        case abi::OpCode::kKill:
            return handle_kill(t, sqe);
        case abi::OpCode::kSleep:
            return handle_sleep(t, sqe, should_resched);
        case abi::OpCode::kChdir:
            return handle_chdir(t, sqe, should_resched);
        case abi::OpCode::kWait:
            return handle_wait(t, sqe, should_resched);
        case abi::OpCode::kMap:
            return handle_map(t, sqe);
        case abi::OpCode::kUnmap:
            return handle_unmap(t, sqe);
        case abi::OpCode::kRemap:
            return handle_remap(t, sqe);
        case abi::OpCode::kAdvise:
            return handle_advise(t, sqe);
        case abi::OpCode::kPipe:
            return handle_pipe(t, sqe);
        case abi::OpCode::kSocketPair:
            return handle_socketpair(t, sqe);
        case abi::OpCode::kSetPrio: {
            Task* target = (sqe.handle == 0 || sqe.handle == 0xFFFFFFFFu) ? t : find_task_by_id(sqe.handle);
            if (!target) return abi::kErrNoEnt;
            if (sqe.op_flags == 0x7FFFFFFFu) {
                return static_cast<int32_t>(target->nice);
            }
            const int32_t new_nice = static_cast<int32_t>(sqe.op_flags);
            if (new_nice < -20 || new_nice > 19) return abi::kErrInval;
            if (target != t && t->uid != 0 && (t->caps & kCapSuper) == 0) return abi::kErrPerm;
            if (new_nice < static_cast<int32_t>(target->nice) && t->uid != 0 && (t->caps & kCapSuper) == 0) {
                return abi::kErrPerm;
            }
            target->nice = static_cast<int8_t>(new_nice);
            target->time_slice = slice_for_nice(target->nice);
            return abi::kErrOk;
        }
        case abi::OpCode::kUnshare:
            return handle_unshare(t);
        case abi::OpCode::kDup2:
            return handle_dup2(t, sqe);
        case abi::OpCode::kSetAffinity: {
            Task* target = (sqe.handle == 0 || sqe.handle == 0xFFFFFFFFu) ? t : find_task_by_id(sqe.handle);
            if (!target) return abi::kErrNoEnt;
            if (sqe.op_flags == 0u) {
                return static_cast<int32_t>(target->cpu_affinity);
            }
            const uint32_t avail = g_online_cpu_mask;
            const uint32_t masked = sqe.op_flags & avail;
            if (masked == 0u || (sqe.op_flags & ~avail) != 0u) return abi::kErrInval;
            if (target != t && t->uid != 0 && (t->caps & kCapSuper) == 0) return abi::kErrPerm;
            target->cpu_affinity = static_cast<uint8_t>(masked);
            return abi::kErrOk;
        }
        case abi::OpCode::kPoll:
            return handle_poll(t, sqe);
        case abi::OpCode::kYield:
            *should_resched = true;
            return abi::kErrOk;
        case abi::OpCode::kSignal:
            return handle_signal(t, sqe);
        case abi::OpCode::kProtect:
            return handle_protect(t, sqe);
        case abi::OpCode::kThreadSpawn:
            return handle_thread_spawn(t, sqe);
        case abi::OpCode::kFutexWait:
            return handle_futex_wait(t, sqe, should_resched);
        case abi::OpCode::kFutexWake:
            return handle_futex_wake(t, sqe);
        case abi::OpCode::kMount:
            return handle_mount(t, sqe);
        case abi::OpCode::kUnmount:
            return handle_unmount(t, sqe);
        case abi::OpCode::kSetUid: {
            if (sqe.handle == 0xFFFFFFFFu) {
                return static_cast<int32_t>((static_cast<uint32_t>(t->gid) << 16) | t->uid);
            }
            if (t->uid != 0 && (t->caps & kCapSuper) == 0) {
                return abi::kErrPerm;
            }
            t->uid = static_cast<uint16_t>(sqe.handle & 0xFFFFu);
            t->gid = static_cast<uint16_t>(sqe.op_flags & 0xFFFFu);
            return abi::kErrOk;
        }
        case abi::OpCode::kAlarm: {
            if (sqe.op_flags == 0) {
                t->alarm_tick = 0;
            } else {
                uint32_t dt = (sqe.op_flags + 9u) / 10u;
                if (dt == 0) dt = 1;
                t->alarm_tick = g_timer_ticks + static_cast<uint64_t>(dt);
            }
            return abi::kErrOk;
        }
        case abi::OpCode::kSigAction: {
            const uint32_t sig = sqe.handle;
            if (sig == 0 || sig > 31 || sig == abi::kSigKill) return abi::kErrInval;
            const hal::VirtAddr h = static_cast<hal::VirtAddr>(sqe.addr);
            if (h > 1 && (h < g_boot->user_vbase || h >= g_boot->user_vbase + g_boot->user_vsize)) {
                return abi::kErrPerm;
            }
            if (sqe.aux[0] != 0) {
                const hal::VirtAddr st = static_cast<hal::VirtAddr>(sqe.aux[0]);
                if (st < g_boot->user_vbase || st > g_boot->user_vbase + g_boot->user_vsize) {
                    return abi::kErrPerm;
                }
                t->sig_stack_top = st;
            }
            t->sig_handlers[sig] = h;
            return abi::kErrOk;
        }
        case abi::OpCode::kFork:
        case abi::OpCode::kExec:
        case abi::OpCode::kSigReturn:
            return abi::kErrNotImpl;
        case abi::OpCode::kExit:
            t->exit_code = sqe.op_flags;
            t->state = TaskState::kExited;
            cleanup_task_services(static_cast<uint32_t>(g_current_idx), false);
            close_task_fds(*t);
            wake_task_waiters(t->id);
            kwrite("[kern] task #");
            kwrite_uint(t->id);
            kwrite(" exited (code=");
            kwrite_uint(t->exit_code);
            kwrite(")\n");
            *should_resched = true;
            return abi::kErrOk;
    }
    return abi::kErrNotImpl;
}

abi::IoRing* resolve_pinned_ring(Task* t, hal::VirtAddr ring_user_addr) {
    if (t->pinned_ring_ptr != nullptr && t->pinned_ring_va == ring_user_addr) {
        return t->pinned_ring_ptr;
    }
    const uint32_t page_sz = g_boot->page_size;
    const hal::VirtAddr page_off = ring_user_addr & static_cast<hal::VirtAddr>(page_sz - 1);
    if ((ring_user_addr & 0x3Fu) != 0 || page_off + sizeof(abi::IoRing) > page_sz) {
        return nullptr;
    }
    const hal::VirtAddr page_va = ring_user_addr & ~static_cast<hal::VirtAddr>(page_sz - 1);
    for (size_t i = 0; i < t->owned_page_count; ++i) {
        if (t->owned_pages[i] != 0 &&
            t->owned_vas[i] == page_va &&
            (t->owned_flags[i] & hal::kMapWrite) != 0 &&
            (t->owned_flags[i] & (kPageFlagCow | kPageFlagLazy)) == 0) {
            const uintptr_t kva = g_boot->phys_map_base +
                                  static_cast<uintptr_t>(t->owned_pages[i]) +
                                  static_cast<uintptr_t>(page_off);
            t->pinned_ring_va = ring_user_addr;
            t->pinned_ring_ptr = reinterpret_cast<abi::IoRing*>(kva);
            return t->pinned_ring_ptr;
        }
    }
    return nullptr;
}

int32_t dispatch_linked_sqe(Task* t, const abi::Sqe& sqe, bool* should_resched, bool* retry_in_place) {
    *retry_in_place = false;
    const bool linked = (sqe.flags & abi::kSqeFlagLink) != 0;
    const bool use_last_fd = (sqe.flags & abi::kSqeFlagLastFd) != 0;
    const auto op = static_cast<abi::OpCode>(sqe.opcode);

    // Only LastFd needs a different handle. Dispatch ordinary requests
    // directly from the ring snapshot without another 64-byte copy.
    auto dispatch_last_fd = [&]() {
        abi::Sqe resolved = sqe;
        resolved.handle = static_cast<uint32_t>(t->chain_fd_plus1 - 1);
        return dispatch_sqe(t, resolved, should_resched);
    };

    if (t->chain_failed) {
        int32_t res = t->chain_err;
        if (op == abi::OpCode::kClose && use_last_fd && t->chain_fd_plus1 > 0) {
            res = dispatch_last_fd();
            if (res == abi::kErrAgain && *should_resched) {
                *retry_in_place = true;
                return res;
            }
            t->chain_fd_plus1 = 0;
        }
        if (!linked) {
            t->chain_failed = false;
            t->chain_err = 0;
            t->chain_fd_plus1 = 0;
        }
        return res;
    }

    int32_t res = abi::kErrOk;
    if (use_last_fd) {
        if (t->chain_fd_plus1 <= 0) {
            res = abi::kErrBadFd;
        } else {
            res = dispatch_last_fd();
        }
    } else {
        res = dispatch_sqe(t, sqe, should_resched);
    }

    const bool wait_io = (sqe.flags & abi::kSqeFlagWaitReply) &&
                         (sqe.opcode == static_cast<uint8_t>(abi::OpCode::kRead) ||
                          sqe.opcode == static_cast<uint8_t>(abi::OpCode::kWrite));
    if (res == abi::kErrAgain && *should_resched && (linked || use_last_fd || wait_io)) {
        *retry_in_place = true;
        return res;
    }

    if (op == abi::OpCode::kOpen && linked) {
        if (res >= 0) {
            t->chain_fd_plus1 = res + 1;
        } else {
            t->chain_fd_plus1 = 0;
            t->chain_failed = true;
            t->chain_err = res;
        }
    } else if (res < 0 && linked) {
        t->chain_failed = true;
        t->chain_err = res;
    }
    if (op == abi::OpCode::kClose && use_last_fd) {
        t->chain_fd_plus1 = 0;
    }
    if (!linked) {
        t->chain_failed = false;
        t->chain_err = 0;
        t->chain_fd_plus1 = 0;
    }
    return res;
}

bool starts_ipc_batch(const abi::Sqe& sqe) {
    return static_cast<abi::OpCode>(sqe.opcode) == abi::OpCode::kOpen &&
           (sqe.flags & (abi::kSqeFlagLink | abi::kSqeFlagLastFd)) == abi::kSqeFlagLink;
}

// Enqueues an entire linked kOpen -> (kRead|kWrite)* -> kClose SQE chain to a
// batch-capable server in one go (standard Plan 9 ops, single client<->server round-trip).
bool try_linked_ipc_batch(Task* t, const abi::Sqe* sqes, uint32_t avail,
                          uint32_t* out_n, int32_t* out_res,
                          bool* should_resched, bool* retry_in_place) {
    *retry_in_place = false;
    if (t->chain_failed) return false;
    if (t->batch_ready) {
        const uint8_t n = t->batch_count;
        if (n == 0 || n > avail) {
            t->batch_count = 0;
            t->batch_done = 0;
            t->batch_ready = false;
            return false;
        }
        for (uint8_t k = 0; k < n; ++k) out_res[k] = t->batch_results[k];
        *out_n = n;
        t->batch_count = 0;
        t->batch_done = 0;
        t->batch_ready = false;
        return true;
    }
    if (avail < 2u) return false;
    const abi::Sqe& s0 = sqes[0];
    if (!starts_ipc_batch(s0)) return false;

    uint32_t n = 1;
    const uint32_t limit = (avail < Task::kMaxIpcBatch) ? avail : static_cast<uint32_t>(Task::kMaxIpcBatch);
    while (n < limit) {
        const abi::Sqe& sk = sqes[n];
        if ((sk.flags & abi::kSqeFlagLastFd) == 0) return false;
        const auto opk = static_cast<abi::OpCode>(sk.opcode);
        const bool is_linked = (sk.flags & abi::kSqeFlagLink) != 0;
        if (opk == abi::OpCode::kClose) {
            if (is_linked) return false;
            ++n;
            break;
        }
        if (opk != abi::OpCode::kRead && opk != abi::OpCode::kWrite) return false;
        if (!is_linked) return false;
        ++n;
    }
    if (n < 2u || static_cast<abi::OpCode>(sqes[n - 1u].opcode) != abi::OpCode::kClose) {
        return false;
    }

    if (s0.len == 0 || s0.len > 64) return false;
    char raw_path[65];
    if (!g_hal->copy_from_user(raw_path, static_cast<hal::VirtAddr>(s0.addr), s0.len)) return false;
    raw_path[s0.len] = '\0';
    char norm_path[64];
    size_t resolved_len = 0;
    if (!resolve_task_path(t, raw_path, s0.len, norm_path, &resolved_len)) return false;

    int32_t best_svc = -1;
    size_t best_len = 0;
    for (size_t i = 0; i < kMaxServices; ++i) {
        if (g_services[i].active && g_services[i].is_prefix && g_services[i].supports_batch &&
            g_services[i].remote_cpu == 0 && g_services[i].path_len > best_len &&
            (prefix_matches(norm_path, resolved_len, g_services[i].path, g_services[i].path_len) ||
             str_eq(norm_path, resolved_len, g_services[i].path))) {
            best_svc = static_cast<int32_t>(i);
            best_len = g_services[i].path_len;
        }
    }
    if (best_svc < 0) return false;

    ServiceEndpoint& svc = g_services[best_svc];
    if (kServiceQueueCap - (svc.tail - svc.head) < n) {
        *should_resched = true;
        *retry_in_place = true;
        return true;
    }

    const char* rel = norm_path + svc.path_len;
    size_t rel_len = resolved_len - svc.path_len;
    if (rel_len > 0 && rel[0] == '/') {
        ++rel;
        --rel_len;
    }
    if (rel_len >= sizeof(abi::IpcMsg::data)) return false;

    // Pre-build and validate all N standard IpcMsgs before touching svc.queue.
    abi::IpcMsg msgs[Task::kMaxIpcBatch]{};
    uint32_t shms_to_grant[Task::kMaxIpcBatch]{};
    uint32_t shm_cnt = 0;

    msgs[0].op = static_cast<uint32_t>(abi::OpCode::kOpen);
    msgs[0].len = static_cast<uint32_t>(rel_len);
    msgs[0].file_offset = s0.op_flags;
    msgs[0].reserved = abi::kIpcFlagLink;
    for (size_t k = 0; k < rel_len; ++k) msgs[0].data[k] = rel[k];
    msgs[0].data[rel_len] = '\0';

    for (uint32_t j = 1; j < n; ++j) {
        const abi::Sqe& sj = sqes[j];
        const auto opj = static_cast<abi::OpCode>(sj.opcode);
        msgs[j].op = static_cast<uint32_t>(opj);
        msgs[j].reserved = abi::kIpcFlagLastFid | ((j + 1u < n) ? abi::kIpcFlagLink : 0u);
        if (opj == abi::OpCode::kRead) {
            if ((sj.flags & abi::kSqeFlagShm) == 0) return false;
            const uint32_t sid = static_cast<uint32_t>(sj.aux[0]);
            if (!validate_shm_range(sid, sj.offset, sj.len)) return false;
            msgs[j].len = sj.len;
            msgs[j].shm_id = sid;
            msgs[j].shm_offset = static_cast<uint32_t>(sj.offset);
            msgs[j].file_offset = sj.aux[1];
            shms_to_grant[shm_cnt++] = sid;
        } else if (opj == abi::OpCode::kWrite) {
            if ((sj.flags & abi::kSqeFlagShm) != 0) {
                const uint32_t sid = static_cast<uint32_t>(sj.aux[0]);
                if (!validate_shm_range(sid, sj.offset, sj.len)) return false;
                msgs[j].len = sj.len;
                msgs[j].shm_id = sid;
                msgs[j].shm_offset = static_cast<uint32_t>(sj.offset);
                msgs[j].file_offset = sj.aux[1];
                shms_to_grant[shm_cnt++] = sid;
            } else {
                if (sj.len > sizeof(abi::IpcMsg::data)) return false;
                if (sj.len > 0 && !g_hal->copy_from_user(msgs[j].data, static_cast<hal::VirtAddr>(sj.addr), sj.len)) {
                    return false;
                }
                msgs[j].len = sj.len;
                msgs[j].file_offset = sj.offset;
            }
        }
    }

    svc.last_client_slot = g_current_idx;
    for (uint32_t s = 0; s < shm_cnt; ++s) shm_grant(svc.owner_task_idx, shms_to_grant[s]);

    for (uint32_t j = 0; j < n; ++j) {
        const uint32_t rid = g_next_req_id++;
        msgs[j].req_id = rid;
        msgs[j].client_id = t->id;
        msgs[j].client_uid = t->uid;
        msgs[j].client_gid = t->gid;
        t->batch_req_ids[j] = rid;
        t->batch_results[j] = 0;
        svc.queue[svc.tail % kServiceQueueCap] = msgs[j];
        ++svc.tail;
    }
    wake_service_waiters(static_cast<uint32_t>(best_svc));

    t->state = TaskState::kBlocked;
    t->blocked_svc_idx = -1;
    t->blocked_req_id = 0;
    t->blocked_req_owner = svc.owner_task_idx;
    t->blocked_needs_reply = false;
    t->blocked_deadline_ticks = service_is_streaming(svc) ? 0 : (g_timer_ticks + kIpcReplyTimeoutTicks);
    t->blocked_xcore = false;
    t->batch_count = static_cast<uint8_t>(n);
    t->batch_done = 0;
    t->batch_ready = false;
    *should_resched = true;
    *retry_in_place = true;
    return true;
}

// Snapshot unpinned rings (including Core 1's) before dispatch. The local SQ and
// CQ are packed from slot zero, even when the user queues wrap around.
int32_t read_ring_batch(hal::VirtAddr addr, abi::IoRing& ring, uint32_t& pending) {
    if (!g_hal->copy_from_user(&ring, addr, offsetof(abi::IoRing, reserved))) {
        return abi::kErrPerm;
    }
    if (ring.capacity != abi::kRingCapacity || ring.mask != abi::kRingMask) {
        return abi::kErrInval;
    }

    pending = ring.sq_tail - ring.sq_head;
    if (pending > abi::kRingCapacity) pending = abi::kRingCapacity;
    if (pending == 0) return abi::kErrOk;

    const hal::VirtAddr base = addr + offsetof(abi::IoRing, sq);
    const uint32_t start = ring.sq_head & ring.mask;
    const uint32_t first = pending <= abi::kRingCapacity - start ? pending : abi::kRingCapacity - start;
    if (!g_hal->copy_from_user(ring.sq, base + start * sizeof(abi::Sqe), first * sizeof(abi::Sqe))) {
        return abi::kErrPerm;
    }
    if (pending > first && !g_hal->copy_from_user(&ring.sq[first], base, (pending - first) * sizeof(abi::Sqe))) {
        return abi::kErrPerm;
    }
    return abi::kErrOk;
}

bool write_ring_batch(hal::VirtAddr addr, const abi::IoRing& ring, uint32_t processed) {
    if (processed > 0) {
        const hal::VirtAddr base = addr + offsetof(abi::IoRing, cq);
        const uint32_t start = ring.cq_tail & ring.mask;
        const uint32_t first = processed <= abi::kRingCapacity - start ? processed : abi::kRingCapacity - start;
        if (!g_hal->copy_to_user(base + start * sizeof(abi::Cqe), ring.cq, first * sizeof(abi::Cqe))) {
            return false;
        }
        if (processed > first && !g_hal->copy_to_user(base, &ring.cq[first], (processed - first) * sizeof(abi::Cqe))) {
            return false;
        }
    }
    // Publish only kernel-owned indices, after the completions are visible.
    const uint32_t sq_head = ring.sq_head + processed, cq_tail = ring.cq_tail + processed;
    return g_hal->copy_to_user(addr + offsetof(abi::IoRing, sq_head), &sq_head, sizeof(sq_head)) &&
           g_hal->copy_to_user(addr + offsetof(abi::IoRing, cq_tail), &cq_tail, sizeof(cq_tail));
}

intptr_t handle_ring_enter(hal::VirtAddr ring_user_addr) {
    Task* t = current_task();

    // Zero-copy kernel-pinned IoRing fast path: read/write SQEs & CQEs directly in kernel RAM.
    if (abi::IoRing* k_ring = resolve_pinned_ring(t, ring_user_addr)) {
        if (k_ring->capacity != abi::kRingCapacity || k_ring->mask != abi::kRingMask) {
            return abi::kErrInval;
        }
        uint32_t processed = 0;
        bool should_resched = false;
        Task* forked_child = nullptr;
        uint32_t fork_cq_idx = 0;
        const uint32_t sq_tail_snap = k_ring->sq_tail;
        while (k_ring->sq_head != sq_tail_snap && processed < abi::kRingCapacity && !should_resched) {
            const uint32_t avail = static_cast<uint32_t>(sq_tail_snap - k_ring->sq_head);
            // Skip speculative copies for Reply+Recv and other unlinked SQEs.
            // The batch parser still validates the private snapshot below.
            if (t->batch_ready ||
                (avail >= 2u && starts_ipc_batch(k_ring->sq[k_ring->sq_head & abi::kRingMask]))) {
                abi::Sqe batch_sqes[Task::kMaxIpcBatch]{};
                const uint32_t copy_n = (avail < Task::kMaxIpcBatch) ? avail : static_cast<uint32_t>(Task::kMaxIpcBatch);
                for (uint32_t b = 0; b < copy_n; ++b) {
                    batch_sqes[b] = k_ring->sq[(k_ring->sq_head + b) & abi::kRingMask];
                }
                uint32_t bn = 0;
                int32_t bres[Task::kMaxIpcBatch]{};
                bool retry_batch = false;
                if (try_linked_ipc_batch(t, batch_sqes, copy_n, &bn, bres, &should_resched, &retry_batch)) {
                    if (retry_batch) break;
                    for (uint32_t b = 0; b < bn; ++b) {
                        k_ring->cq[k_ring->cq_tail & abi::kRingMask] =
                            abi::Cqe{.user_data = batch_sqes[b].user_data, .result = bres[b], .flags = 0};
                        ++k_ring->cq_tail;
                    }
                    k_ring->sq_head += bn;
                    processed += bn;
                    continue;
                }
            }
            const abi::Sqe sqe = k_ring->sq[k_ring->sq_head & abi::kRingMask];
            ++k_ring->sq_head;

            if (static_cast<abi::OpCode>(sqe.opcode) == abi::OpCode::kSigReturn) {
                if (!t->in_signal) {
                    k_ring->cq[k_ring->cq_tail & abi::kRingMask] =
                        abi::Cqe{.user_data = sqe.user_data, .result = abi::kErrInval, .flags = 0};
                    ++k_ring->cq_tail;
                    ++processed;
                    continue;
                }
                t->ctx = t->saved_sig_ctx;
                t->in_signal = false;
                if (t->pending_sig_mask != 0) {
                    for (uint32_t s = 1; s < 32; ++s) {
                        if ((t->pending_sig_mask & (1u << s)) != 0) {
                            t->pending_sig_mask &= ~(1u << s);
                            deliver_signal(g_current_idx, s);
                            break;
                        }
                    }
                }
                return static_cast<intptr_t>(g_hal->ctx_get_retval(&t->ctx));
            }

            if (static_cast<abi::OpCode>(sqe.opcode) == abi::OpCode::kExec) {
                hal::Word exec_arg = 0;
                const int32_t eres = handle_exec(t, sqe, &exec_arg);
                if (eres == abi::kErrOk) {
                    return static_cast<intptr_t>(exec_arg);
                }
                k_ring->cq[k_ring->cq_tail & abi::kRingMask] =
                    abi::Cqe{.user_data = sqe.user_data, .result = eres, .flags = 0};
                ++k_ring->cq_tail;
                ++processed;
                continue;
            }

            int32_t res = 0;
            bool retry_in_place = false;
            if (static_cast<abi::OpCode>(sqe.opcode) == abi::OpCode::kFork) {
                res = handle_fork(t, ring_user_addr, &forked_child);
                fork_cq_idx = k_ring->cq_tail & abi::kRingMask;
            } else {
                res = dispatch_linked_sqe(t, sqe, &should_resched, &retry_in_place);
            }
            if (retry_in_place) {
                --k_ring->sq_head;
                break;
            }

            k_ring->cq[k_ring->cq_tail & abi::kRingMask] = abi::Cqe{
                .user_data = sqe.user_data,
                .result = res,
                .flags = 0,
            };
            ++k_ring->cq_tail;
            ++processed;
            if (forked_child != nullptr) {
                abi::IoRing child_ring = *k_ring;
                child_ring.cq[fork_cq_idx].result = 0;
                g_hal->aspace_switch(forked_child->aspace);
                g_hal->copy_to_user(ring_user_addr, &child_ring, sizeof(child_ring));
                g_hal->aspace_switch(t->aspace);
                break;
            }
        }
        if (should_resched) {
            schedule_next();
        }
        return static_cast<intptr_t>(processed);
    }

    abi::IoRing ring;
    uint32_t pending = 0;
    const int32_t err = read_ring_batch(ring_user_addr, ring, pending);
    if (err != abi::kErrOk) return err;

    uint32_t processed = 0;
    bool should_resched = false;
    Task* forked_child = nullptr;
    uint32_t fork_local_idx = 0;

    for (uint32_t i = 0; i < pending && !should_resched; ++i) {
        if (pending - i >= 2u || t->batch_ready) {
            uint32_t bn = 0;
            int32_t bres[Task::kMaxIpcBatch];
            bool retry_batch = false;
            if (try_linked_ipc_batch(t, &ring.sq[i], pending - i, &bn, bres, &should_resched, &retry_batch)) {
                if (retry_batch) break;
                for (uint32_t b = 0; b < bn; ++b) {
                    ring.cq[processed++] = abi::Cqe{.user_data = ring.sq[i + b].user_data, .result = bres[b], .flags = 0};
                }
                i += bn - 1u;
                continue;
            }
        }
        const abi::Sqe& sqe = ring.sq[i];

        if (static_cast<abi::OpCode>(sqe.opcode) == abi::OpCode::kSigReturn) {
            if (!t->in_signal) {
                ring.cq[processed++] = abi::Cqe{.user_data = sqe.user_data, .result = abi::kErrInval, .flags = 0};
                continue;
            }
            t->ctx = t->saved_sig_ctx;
            t->in_signal = false;
            if (t->pending_sig_mask != 0) {
                for (uint32_t s = 1; s < 32; ++s) {
                    if ((t->pending_sig_mask & (1u << s)) != 0) {
                        t->pending_sig_mask &= ~(1u << s);
                        deliver_signal(g_current_idx, s);
                        break;
                    }
                }
            }
            return static_cast<intptr_t>(g_hal->ctx_get_retval(&t->ctx));
        }

        if (static_cast<abi::OpCode>(sqe.opcode) == abi::OpCode::kExec) {
            hal::Word exec_arg = 0;
            const int32_t eres = handle_exec(t, sqe, &exec_arg);
            if (eres == abi::kErrOk) {
                return static_cast<intptr_t>(exec_arg);
            }
            ring.cq[processed++] = abi::Cqe{.user_data = sqe.user_data, .result = eres, .flags = 0};
            continue;
        }

        int32_t res = 0;
        bool retry_in_place = false;
        if (static_cast<abi::OpCode>(sqe.opcode) == abi::OpCode::kFork) {
            res = handle_fork(t, ring_user_addr, &forked_child);
            fork_local_idx = processed;
        } else {
            res = dispatch_linked_sqe(t, sqe, &should_resched, &retry_in_place);
        }
        if (retry_in_place) break;

        ring.cq[processed++] = abi::Cqe{
            .user_data = sqe.user_data,
            .result = res,
            .flags = 0,
        };
        if (forked_child != nullptr) break;
    }

    if (!write_ring_batch(ring_user_addr, ring, processed)) {
        return abi::kErrPerm;
    }
    if (forked_child != nullptr) {
        ring.cq[fork_local_idx].result = 0;
        g_hal->aspace_switch(forked_child->aspace);
        write_ring_batch(ring_user_addr, ring, processed);
        g_hal->aspace_switch(t->aspace);
    }
    if (should_resched) {
        schedule_next();
    }
    return static_cast<intptr_t>(processed);
}

void c1_drain_ic_ring() {
    InterCoreMsg msg{};
    while (g_ic_to_core1.pop(msg)) {
        if (msg.kind == 9) { // kTlbShootdown
            ++g_c1_tlb_flushes;
            if (g_c1.task_count > 0 && g_c1.current_idx < g_c1.task_count) {
                g_hal->aspace_switch(0);
                g_hal->aspace_switch(g_c1.tasks[g_c1.current_idx].aspace);
            }
            if (g_sec_cpu_id < 32u) {
                __atomic_fetch_and(&g_tlb_ack_mask, ~(1u << g_sec_cpu_id), __ATOMIC_ACQ_REL);
            }
            continue;
        }
        if (msg.kind == 6) { // kSpawnTask dynamically on Core 1
            const size_t slot = (g_c1.current_idx == 2) ? 3 : 2;
            if (g_c1.task_count <= slot) g_c1.task_count = slot + 1;
            g_c1.tasks[slot] = g_xcore_spawn_task;
            g_c1.tasks[slot].state = TaskState::kRunnable;
            continue;
        }
        uint32_t reply_val = msg.payload + 1;
        if (msg.kind == 3) { // kRemoteRead
            reply_val = ++g_core1_remote_reads;
        }
        InterCoreMsg reply{
            .kind = 2, // kPong / kRemoteReply
            .from_cpu = 1,
            .payload = reply_val,
            .reserved = 0,
        };
        g_ic_to_core0.push(reply);
        g_hal->ipi_send(msg.from_cpu);
    }

    abi::IpcMsg imsg{};
    while (g_xcore_to_core1.pop(imsg)) {
        ServiceEndpoint& svc = g_c1.services[0];
        if (svc.active && (svc.tail - svc.head) < kServiceQueueCap) {
            svc.queue[svc.tail % kServiceQueueCap] = imsg;
            ++svc.tail;
            for (size_t i = 0; i < g_c1.task_count; ++i) {
                if (g_c1.tasks[i].state == TaskState::kBlocked &&
                    (g_c1.tasks[i].blocked_svc_idx == 0 || g_c1.tasks[i].blocked_svc_idx == -2)) {
                    g_c1.tasks[i].state = TaskState::kRunnable;
                    g_c1.tasks[i].blocked_svc_idx = -1;
                }
            }
        }
    }
}

void c1_schedule_next() {
    for (;;) {
        c1_drain_ic_ring();
        for (size_t step = 1; step <= g_c1.task_count; ++step) {
            const size_t next = (g_c1.current_idx + step) % g_c1.task_count;
            if (g_c1.tasks[next].state == TaskState::kRunnable) {
                g_c1.current_idx = next;
                ++g_c1.switches;
                g_hal->task_set_current(&g_c1.tasks[next].ctx, g_c1.tasks[next].aspace);
                return;
            }
        }
        wait_for_interrupt(g_sec_cpu_id);
    }
}

void on_timer_tick() {
    const hal::CpuId cur_cpu = g_hal->cpu_id();
    if (cur_cpu != g_boot->boot_cpu_id) {
        if (cur_cpu != g_sec_cpu_id && cur_cpu < hal::kMaxCpus) {
            ++g_cpus[cur_cpu].timer_ticks;
            g_hal->timer_set_next(g_hal->timer_now() + g_tick_interval);
            InterCoreMsg msg{};
            while (g_cpus[cur_cpu].to_cpu.pop(msg)) {
                if (msg.kind == 1) {
                    g_cpus[cur_cpu].reply_val = msg.payload + 1;
                    abi::atomic_store_rel(&g_cpus[cur_cpu].reply_seq, g_cpus[cur_cpu].reply_seq + 1);
                    ++g_cpus[cur_cpu].ipi_pongs;
                } else if (msg.kind == 9) { // kTlbShootdown
                    ++g_cpus[cur_cpu].tlb_flushes;
                    if (g_cpus[cur_cpu].task_count > 0 && g_cpus[cur_cpu].current_idx < g_cpus[cur_cpu].task_count) {
                        g_hal->task_set_current(&g_cpus[cur_cpu].tasks[g_cpus[cur_cpu].current_idx].ctx,
                                                g_cpus[cur_cpu].tasks[g_cpus[cur_cpu].current_idx].aspace);
                    }
                    if (cur_cpu < 32u) {
                        __atomic_fetch_and(&g_tlb_ack_mask, ~(1u << cur_cpu), __ATOMIC_ACQ_REL);
                    }
                }
            }
            return;
        }
        ++g_c1.timer_ticks;
        g_hal->timer_set_next(g_hal->timer_now() + g_tick_interval);
        if (g_cpus[cur_cpu].idle) return;
        c1_drain_ic_ring();
        if (g_c1.task_count > 1) {
            for (size_t step = 1; step <= g_c1.task_count; ++step) {
                const size_t next = (g_c1.current_idx + step) % g_c1.task_count;
                if (g_c1.tasks[next].state == TaskState::kRunnable) {
                    if (next != g_c1.current_idx) {
                        g_c1.current_idx = next;
                        ++g_c1.switches;
                        g_hal->task_set_current(&g_c1.tasks[next].ctx, g_c1.tasks[next].aspace);
                    }
                    break;
                }
            }
        }
        return;
    }
    g_timer_ticks = g_timer_ticks + 1;
    const bool idle = g_cpus[cur_cpu].idle;
    if (!idle && g_current_idx < g_task_count) {
        ++g_tasks[g_current_idx].cpu_ticks;
        if (g_tasks[g_current_idx].time_slice > 0) {
            --g_tasks[g_current_idx].time_slice;
        }
    }
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].state == TaskState::kBlocked &&
            g_tasks[i].sleep_until_tick != 0 &&
            g_timer_ticks >= g_tasks[i].sleep_until_tick) {
            g_tasks[i].blocked_irq = -1;
            g_tasks[i].state = TaskState::kRunnable;
        }
        if (g_tasks[i].state == TaskState::kBlocked &&
            g_tasks[i].blocked_deadline_ticks != 0 &&
            g_timer_ticks >= g_tasks[i].blocked_deadline_ticks) {
            if (g_tasks[i].blocked_needs_reply) {
                g_tasks[i].blocked_needs_reply = false;
                g_tasks[i].blocked_deadline_ticks = 0;
                g_tasks[i].blocked_req_id = 0;
                g_tasks[i].blocked_req_owner = 0;
                g_tasks[i].blocked_xcore = false;
                g_tasks[i].pending_ipc_done = true;
                g_tasks[i].pending_ipc_status = abi::kErrTimedOut;
                g_tasks[i].state = TaskState::kRunnable;
            } else if (g_tasks[i].batch_count > 0) {
                for (uint8_t k = 0; k < g_tasks[i].batch_count; ++k) {
                    if (g_tasks[i].batch_req_ids[k] != 0) {
                        g_tasks[i].batch_results[k] = abi::kErrTimedOut;
                        g_tasks[i].batch_req_ids[k] = 0;
                    }
                }
                g_tasks[i].batch_done = g_tasks[i].batch_count;
                g_tasks[i].batch_ready = true;
                g_tasks[i].blocked_deadline_ticks = 0;
                g_tasks[i].blocked_req_owner = 0;
                g_tasks[i].state = TaskState::kRunnable;
            }
        }
        if ((g_tasks[i].state == TaskState::kRunnable || g_tasks[i].state == TaskState::kBlocked) &&
            g_tasks[i].alarm_tick != 0 &&
            g_timer_ticks >= g_tasks[i].alarm_tick) {
            g_tasks[i].alarm_tick = 0;
            deliver_signal(i, abi::kSigAlrm);
        }
    }
    g_hal->timer_set_next(g_hal->timer_now() + g_tick_interval);
    // The interrupted scheduler will rescan the run queue after this IRQ.
    if (idle) return;
    bool need_preempt = (g_current_idx >= g_task_count ||
                         g_tasks[g_current_idx].state != TaskState::kRunnable ||
                         g_tasks[g_current_idx].time_slice == 0);
    if (!need_preempt) {
        for (size_t i = 0; i < g_task_count; ++i) {
            if (i != g_current_idx && g_tasks[i].state == TaskState::kRunnable &&
                g_tasks[i].nice < g_tasks[g_current_idx].nice) {
                need_preempt = true;
                break;
            }
        }
    }
    if (!need_preempt) {
        for (size_t i = 0; i < kMaxServices; ++i) {
            if (g_services[i].active && g_services[i].remote_cpu == 0 &&
                g_services[i].head != g_services[i].tail) {
                need_preempt = true;
                break;
            }
        }
    }
    if (need_preempt) {
        schedule_next();
    }
}

[[gnu::noinline]] intptr_t handle_core1_ring_enter(hal::VirtAddr ring_user_addr) {
    Task* t = &g_c1.tasks[g_c1.current_idx];
    abi::IoRing ring;
    uint32_t pending = 0;
    const int32_t err = read_ring_batch(ring_user_addr, ring, pending);
    if (err != abi::kErrOk) return err;

    uint32_t processed = 0;
    bool should_resched = false, notify_exit = false;
    uint32_t exit_tid = 0, exit_code = 0;
    while (processed < pending && !should_resched) {
        const abi::Sqe& sqe = ring.sq[processed];
        const auto op = static_cast<abi::OpCode>(sqe.opcode);
        int32_t res = abi::kErrOk;

        if (t->id == 100) {
            ++g_core1_u_syscalls;
            if (op == abi::OpCode::kExit) {
                t->state = TaskState::kExited;
                abi::atomic_store_rel(&g_core1_u_done, 1);
                should_resched = true;
            }
        } else if (op == abi::OpCode::kServe) {
            if ((t->caps & kCapServer) == 0) {
                res = abi::kErrPerm;
            } else if (g_c1.services[0].active && g_c1.services[0].owner_task_idx != g_c1.current_idx) {
                res = abi::kErrPerm;
            } else {
                char path[32];
                const size_t n = (sqe.len < sizeof(path) - 1) ? sqe.len : sizeof(path) - 1;
                if (!g_hal->copy_from_user(path, static_cast<hal::VirtAddr>(sqe.addr), n)) {
                    res = abi::kErrPerm;
                } else {
                    path[n] = '\0';
                    ServiceEndpoint& svc = g_c1.services[0];
                    svc.active = true;
                    svc.is_prefix = false;
                    svc.remote_cpu = 0;
                    svc.owner_task_idx = static_cast<uint32_t>(g_c1.current_idx);
                    svc.head = 0;
                    svc.tail = 0;
                    for (size_t i = 0; i <= n; ++i) {
                        svc.path[i] = path[i];
                        g_xcore_mount_path[i] = path[i];
                    }
                    svc.path_len = n;
                    g_xcore_mount_len = static_cast<uint32_t>(n);
                    g_ic_to_core0.push(InterCoreMsg{
                        .kind = 4, // kRegisterMount
                        .from_cpu = 1,
                        .payload = 0,
                        .reserved = 0,
                    });
                    g_hal->ipi_send(g_boot->boot_cpu_id);
                    res = 0;
                }
            }
        } else if (op == abi::OpCode::kIpcRecv) {
            c1_drain_ic_ring();
            ServiceEndpoint& svc = g_c1.services[0];
            if (svc.active && svc.head != svc.tail) {
                abi::IpcMsg msg = svc.queue[svc.head % kServiceQueueCap];
                msg.reserved = 0;
                if (!g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &msg, sizeof(msg))) {
                    res = abi::kErrPerm;
                } else {
                    ++svc.head;
                    res = static_cast<int32_t>(sizeof(msg));
                }
            } else {
                t->state = TaskState::kBlocked;
                t->blocked_svc_idx = 0;
                res = abi::kErrAgain;
                should_resched = true;
            }
        } else if (op == abi::OpCode::kShmMap) {
            const uint32_t count = abi::atomic_load_acq(&g_shm_count);
            if (sqe.handle == 0 || sqe.handle > count) {
                res = abi::kErrInval;
            } else {
                const size_t idx = sqe.handle - 1;
                if ((g_shm_allowed_mask[idx] & kShmAllowCore1) == 0) {
                    res = abi::kErrPerm;
                } else if (idx < kMaxShmObjects && (t->shm_mask & (1ULL << idx)) != 0) {
                    res = (t->shm_vas[idx] == static_cast<hal::VirtAddr>(sqe.addr)) ? abi::kErrOk : abi::kErrInval;
                } else {
                    const uint32_t page_sz = g_boot->page_size;
                    const hal::VirtAddr va = static_cast<hal::VirtAddr>(sqe.addr);
                    if ((va & (page_sz - 1u)) != 0 || va < g_boot->user_vbase ||
                        page_sz > g_boot->user_vsize || va > g_boot->user_vbase + g_boot->user_vsize - page_sz) {
                        res = abi::kErrPerm;
                    } else if (task_va_range_busy(t, va, 1)) {
                        res = abi::kErrExists;
                    } else {
                        // Atomic CAS retain (ref > 0 -> ref + 1) to prevent cross-core UAF with Core 0 free.
                        uint32_t cur_ref = __atomic_load_n(&g_shm_refs[idx], __ATOMIC_ACQUIRE);
                        bool retained = false;
                        for (uint32_t cas_tries = 0; cur_ref > 0 && cas_tries < 1024u; ++cas_tries) {
                            if (__atomic_compare_exchange_n(&g_shm_refs[idx], &cur_ref, cur_ref + 1u,
                                                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                                retained = true;
                                break;
                            }
                        }
                        const hal::PhysAddr pa = retained ? g_shm_pages[idx] : 0;
                        if (!retained || pa == 0) {
                            if (retained) __atomic_fetch_sub(&g_shm_refs[idx], 1u, __ATOMIC_ACQ_REL);
                            res = abi::kErrInval;
                        } else if (g_hal->aspace_map_page(t->aspace, va, pa, hal::kMapRead | hal::kMapWrite)) {
                            t->shm_vas[idx] = va;
                            t->shm_map_pages[idx] = 1;
                            t->shm_mask |= (1ULL << idx);
                            res = abi::kErrOk;
                        } else {
                            __atomic_fetch_sub(&g_shm_refs[idx], 1u, __ATOMIC_ACQ_REL);
                            res = abi::kErrPerm;
                        }
                    }
                }
            }
        } else if (op == abi::OpCode::kIpcReply) {
            if ((t->caps & kCapServer) == 0) {
                res = abi::kErrPerm;
            } else if (sqe.handle == 0) {
                res = abi::kErrInval;
            } else {
                ++g_c1.ipc_replies;
                g_ic_to_core0.push(InterCoreMsg{
                    .kind = 5, // kIpcReply
                    .from_cpu = 1,
                    .payload = sqe.handle,
                    .reserved = sqe.op_flags,
                });
                g_hal->ipi_send(g_boot->boot_cpu_id);
                res = abi::kErrOk;
            }
        } else if (op == abi::OpCode::kOpen) {
            char pbuf[32]{};
            size_t plen = sqe.len < sizeof(pbuf) - 1 ? sqe.len : sizeof(pbuf) - 1;
            if (plen > 0 && g_hal->copy_from_user(pbuf, static_cast<hal::VirtAddr>(sqe.addr), plen) &&
                str_eq(pbuf, plen, "/proc/args")) {
                int32_t fd = abi::kErrNoMem;
                for (size_t i = 0; i < kMaxFds; ++i) {
                    if (t->fds[i].kind == FdKind::kNone) {
                        t->fds[i].kind = FdKind::kProcArgs;
                        t->fds[i].flags = sqe.op_flags;
                        fd = static_cast<int32_t>(i);
                        break;
                    }
                }
                res = fd;
            } else {
                res = abi::kErrNoEnt;
            }
        } else if (op == abi::OpCode::kRead) {
            if (sqe.handle < kMaxFds && t->fds[sqe.handle].kind == FdKind::kProcArgs) {
                const size_t n = t->args_len < sqe.len ? t->args_len : sqe.len;
                if (n > 0 && !g_hal->copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), t->args, n)) {
                    res = abi::kErrPerm;
                } else {
                    res = static_cast<int32_t>(n);
                }
            } else {
                res = abi::kErrBadFd;
            }
        } else if (op == abi::OpCode::kWrite) {
            if (sqe.handle < kMaxFds && t->fds[sqe.handle].kind == FdKind::kPipeWrite) {
                size_t n = sqe.len < sizeof(g_xcore_pipe_buf) ? sqe.len : sizeof(g_xcore_pipe_buf);
                if (n > 0 && !g_hal->copy_from_user(g_xcore_pipe_buf, static_cast<hal::VirtAddr>(sqe.addr), n)) {
                    res = abi::kErrPerm;
                } else {
                    g_ic_to_core0.push(InterCoreMsg{
                        .kind = 8, // kPipeWrite
                        .from_cpu = 1,
                        .payload = t->fds[sqe.handle].service_idx,
                        .reserved = static_cast<uint32_t>(n),
                    });
                    g_hal->ipi_send(g_boot->boot_cpu_id);
                    res = static_cast<int32_t>(n);
                }
            } else {
                res = abi::kErrBadFd;
            }
        } else if (op == abi::OpCode::kClose) {
            if (sqe.handle < kMaxFds && t->fds[sqe.handle].kind != FdKind::kNone) {
                if (t->fds[sqe.handle].kind == FdKind::kPipeWrite) {
                    g_ic_to_core0.push(InterCoreMsg{
                        .kind = 9, // kPipeCloseWrite
                        .from_cpu = 1,
                        .payload = t->fds[sqe.handle].service_idx,
                        .reserved = 0,
                    });
                    g_hal->ipi_send(g_boot->boot_cpu_id);
                }
                t->fds[sqe.handle].kind = FdKind::kNone;
                res = abi::kErrOk;
            } else {
                res = abi::kErrBadFd;
            }
        } else if (op == abi::OpCode::kExit) {
            t->state = TaskState::kExited;
            if (!t->is_server && t->id != 100) {
                notify_exit = true;
                exit_tid = t->id;
                exit_code = sqe.op_flags;
            }
            should_resched = true;
        } else {
            res = abi::kErrNotImpl;
        }

        ring.cq[processed++] = abi::Cqe{sqe.user_data, res, 0};
    }
    const bool written = t->state == TaskState::kExited || write_ring_batch(ring_user_addr, ring, processed);
    if (notify_exit) {
        // Switch Core 1 off t->aspace before notifying Core 0 to destroy it, then schedule.
        g_hal->aspace_switch(0);
        g_ic_to_core0.push(InterCoreMsg{
            .kind = 7, // kTaskExited
            .from_cpu = 1,
            .payload = exit_tid,
            .reserved = exit_code,
        });
        g_hal->ipi_send(g_boot->boot_cpu_id);
    }
    if (should_resched) {
        c1_schedule_next();
    }
    return written ? static_cast<intptr_t>(processed) : abi::kErrPerm;
}

void worker_wait_next_task(hal::CpuId cpu_id) {
    CpuRunq& cpu = g_cpus[cpu_id];
    for (;;) {
        InterCoreMsg msg{};
        while (cpu.to_cpu.pop(msg)) {
            if (msg.kind == 1) {
                cpu.reply_val = msg.payload + 1;
                abi::atomic_store_rel(&cpu.reply_seq, cpu.reply_seq + 1);
                ++cpu.ipi_pongs;
            }
        }
        if (abi::atomic_load_acq(&cpu.handoff_ready) != 0) {
            const size_t next_slot = (cpu.task_count == 0) ? 0u : (cpu.current_idx ^ 1u);
            cpu.tasks[next_slot] = cpu.handoff_task;
            cpu.current_idx = next_slot;
            if (cpu.task_count <= next_slot) cpu.task_count = next_slot + 1;
            ++cpu.switches;
            abi::atomic_store_rel(&cpu.handoff_ready, 0u);
            g_hal->task_set_current(&cpu.tasks[next_slot].ctx, cpu.tasks[next_slot].aspace);
            g_hal->timer_set_next(g_hal->timer_now() + g_tick_interval);
            return;
        }
    }
}

intptr_t handle_worker_ring_enter(hal::CpuId cpu_id, hal::VirtAddr ring_user_addr) {
    CpuRunq& cpu = g_cpus[cpu_id];
    Task* t = &cpu.tasks[cpu.current_idx];
    abi::IoRing ring{};
    if (!g_hal->copy_from_user(&ring, ring_user_addr, sizeof(ring))) {
        return abi::kErrInval;
    }
    intptr_t processed = 0;
    bool notify_c0 = false;
    bool exited = false;
    const uint32_t sq_tail_snap = ring.sq_tail;
    while (ring.sq_head != sq_tail_snap && processed < static_cast<intptr_t>(abi::kRingCapacity)) {
        const abi::Sqe sqe = ring.sq[ring.sq_head & abi::kRingMask];
        ++ring.sq_head;
        ++cpu.syscalls;
        int32_t res = abi::kErrNotImpl;
        const abi::OpCode op = static_cast<abi::OpCode>(sqe.opcode);
        if (op == abi::OpCode::kYield || op == abi::OpCode::kNop) {
            res = abi::kErrOk;
        } else if (op == abi::OpCode::kWrite && sqe.handle == 1 &&
                   t->fds[1].kind == FdKind::kPipeWrite && sqe.len > 0) {
            const uint32_t n = (sqe.len < sizeof(cpu.pipe_buf)) ? sqe.len : static_cast<uint32_t>(sizeof(cpu.pipe_buf));
            if (g_hal->copy_from_user(cpu.pipe_buf, static_cast<hal::VirtAddr>(sqe.addr), n)) {
                cpu.from_cpu.push(InterCoreMsg{8, cpu_id, t->fds[1].service_idx, n});
                notify_c0 = true;
                res = static_cast<int32_t>(n);
            } else {
                res = abi::kErrInval;
            }
        } else if (op == abi::OpCode::kClose) {
            if (sqe.handle < kMaxFds && t->fds[sqe.handle].kind == FdKind::kPipeWrite) {
                cpu.from_cpu.push(InterCoreMsg{9, cpu_id, t->fds[sqe.handle].service_idx, 0});
                notify_c0 = true;
                t->fds[sqe.handle].kind = FdKind::kNone;
            }
            res = abi::kErrOk;
        } else if (op == abi::OpCode::kExit) {
            if (t->fds[1].kind == FdKind::kPipeWrite) {
                cpu.from_cpu.push(InterCoreMsg{9, cpu_id, t->fds[1].service_idx, 0});
                t->fds[1].kind = FdKind::kNone;
            }
            t->state = TaskState::kExited;
            t->exit_code = sqe.op_flags;
            cpu.from_cpu.push(InterCoreMsg{7, cpu_id, t->id, t->exit_code});
            notify_c0 = true;
            exited = true;
            res = abi::kErrOk;
        }
        ring.cq[ring.cq_tail & abi::kRingMask] = abi::Cqe{
            .user_data = sqe.user_data,
            .result = res,
            .flags = 0,
        };
        ++ring.cq_tail;
        ++processed;
        if (exited) break;
    }
    if (!exited) {
        g_hal->copy_to_user(ring_user_addr, &ring, sizeof(ring));
    }
    if (notify_c0) {
        g_hal->ipi_send(g_boot->boot_cpu_id);
    }
    if (exited) {
        g_hal->aspace_switch(0);
        worker_wait_next_task(cpu_id);
    }
    return processed;
}

intptr_t on_syscall(hal::Word num, hal::Word arg0, hal::Word /*arg1*/, hal::Word /*arg2*/) {
    if (num == static_cast<hal::Word>(abi::Syscall::kRingEnter)) {
        const hal::CpuId cur_cpu = g_hal->cpu_id();
        if (cur_cpu != g_boot->boot_cpu_id) {
            if (cur_cpu == g_sec_cpu_id) {
                return handle_core1_ring_enter(static_cast<hal::VirtAddr>(arg0));
            }
            if (cur_cpu < hal::kMaxCpus) {
                return handle_worker_ring_enter(cur_cpu, static_cast<hal::VirtAddr>(arg0));
            }
            return abi::kErrInval;
        }
        Task* caller = current_task();
        const bool in_signal = caller->in_signal;
        const intptr_t result = handle_ring_enter(static_cast<hal::VirtAddr>(arg0));
        // An alarm during idle can replace the sleeping caller's context.
        // Return the syscall result to the interrupted code, preserving the handler argument.
        if (!in_signal && caller->in_signal && g_hal->ctx_set_retval) {
            g_hal->ctx_set_retval(&caller->saved_sig_ctx, result);
            return static_cast<intptr_t>(g_hal->ctx_get_retval(&caller->ctx));
        }
        return result;
    }
    return abi::kErrNotImpl;
}

void on_user_fault(hal::Word cause, hal::VirtAddr pc, hal::VirtAddr fault_addr) {
    if (g_hal->cpu_id && g_hal->cpu_id() != g_boot->boot_cpu_id) {
        const hal::CpuId cur_cpu = g_hal->cpu_id();
        if (cur_cpu != g_sec_cpu_id && cur_cpu < hal::kMaxCpus) {
            CpuRunq& cpu = g_cpus[cur_cpu];
            Task* ct = &cpu.tasks[cpu.current_idx];
            ct->state = TaskState::kExited;
            ct->exit_code = 128u + static_cast<uint32_t>(cause & 0x7Fu);
            const uint32_t tid = ct->id, code = ct->exit_code;
            g_hal->aspace_switch(0);
            cpu.from_cpu.push(InterCoreMsg{7, cur_cpu, tid, code});
            g_hal->ipi_send(g_boot->boot_cpu_id);
            worker_wait_next_task(cur_cpu);
            return;
        }
        // H6: isolate Core 1 user faults without touching Core 0 scheduler state.
        if (g_c1.current_idx < g_c1.task_count) {
            Task* ct = &g_c1.tasks[g_c1.current_idx];
            ct->state = TaskState::kExited;
            ct->exit_code = 128u + static_cast<uint32_t>(cause & 0x7Fu);
            const bool notify = (!ct->is_server && ct->id != 100);
            const uint32_t tid = ct->id, code = ct->exit_code;
            g_hal->aspace_switch(0);
            if (notify) {
                g_ic_to_core0.push(InterCoreMsg{7, 1, tid, code});
                g_hal->ipi_send(g_boot->boot_cpu_id);
            }
        }
        c1_schedule_next();
        return;
    }
    Task* t = current_task();
    const uint32_t page_sz = g_boot->page_size;
    const hal::VirtAddr page_va = fault_addr & ~static_cast<hal::VirtAddr>(page_sz - 1);
    // 1. VMA-backed demand paging (lazy anon, demand-paged file) & VMA CoW write faults.
    if (g_hal->aspace_query_page != nullptr) {
        for (size_t i = 0; i < kMaxVmasPerTask; ++i) {
            Vma& v = t->vmas[i];
            if (v.kind == VmaKind::kFree) continue;
            if (v.has_guard && page_va == v.end) break; // Guard page: always trap!
            if (page_va < v.start || page_va >= v.end) continue;
            const uint32_t orig_flags = static_cast<uint32_t>(v.flags & (hal::kMapRead | hal::kMapWrite | hal::kMapExec));
            hal::PhysAddr old_pa = 0;
            uint32_t hw_flags = 0;
            if (g_hal->aspace_query_page(t->aspace, page_va, &old_pa, &hw_flags) && old_pa != 0) {
                // Resident page: resolve CoW write fault if VMA is writable + CoW
                if ((v.flags & kPageFlagCow) != 0 && (orig_flags & hal::kMapWrite) != 0 &&
                    (hw_flags & hal::kMapWrite) == 0) {
                    if (g_pmm.ref_count(old_pa) <= 1) {
                        g_hal->aspace_map_page(t->aspace, page_va, old_pa, orig_flags);
                        ++g_cow_faults;
                        return;
                    }
                    const hal::PhysAddr new_pa = g_pmm.alloc_page();
                    if (new_pa != 0 && g_hal->copy_from_user(g_fork_page_buf, page_va, page_sz)) {
                        g_hal->phys_write(new_pa, g_fork_page_buf, page_sz);
                        if (g_hal->aspace_map_page(t->aspace, page_va, new_pa, orig_flags)) {
                            g_pmm.free_page(old_pa);
                            ++g_cow_faults;
                            return;
                        }
                    }
                    if (new_pa != 0) g_pmm.free_page(new_pa);
                }
                break;
            }
            // Non-resident page inside VMA: demand-zero or demand-paged file fill
            const hal::PhysAddr new_pa = g_pmm.alloc_page();
            if (new_pa != 0) {
                g_hal->phys_zero(new_pa, page_sz);
                if (v.kind == VmaKind::kFile && v.mod_idx < g_boot->module_count) {
                    const hal::BootModule& m = g_boot->modules[v.mod_idx];
                    const size_t off = v.file_off + static_cast<size_t>(page_va - v.start);
                    if (off < m.size) {
                        size_t cn = m.size - off;
                        if (cn > page_sz) cn = page_sz;
                        g_hal->phys_write(new_pa, m.data + off, cn);
                    }
                }
                if (g_hal->aspace_map_page(t->aspace, page_va, new_pa, orig_flags)) {
                    ++g_demand_faults;
                    return;
                }
                g_pmm.free_page(new_pa);
            }
            break;
        }
    }
    for (size_t i = 0; i < t->owned_page_count; ++i) {
        if (t->owned_pages[i] != 0 && t->owned_vas[i] == page_va &&
            (t->owned_flags[i] & kPageFlagCow) != 0) {
            const hal::PhysAddr old_pa = t->owned_pages[i];
            const uint32_t orig_flags = static_cast<uint32_t>(t->owned_flags[i] & ~kPageFlagCow);
            if (g_pmm.ref_count(old_pa) <= 1) {
                g_hal->aspace_map_page(t->aspace, page_va, old_pa, orig_flags);
                t->owned_flags[i] = static_cast<uint8_t>(orig_flags);
                ++g_cow_faults;
                return;
            }
            const hal::PhysAddr new_pa = g_pmm.alloc_page();
            if (new_pa != 0 && g_hal->copy_from_user(g_fork_page_buf, page_va, page_sz)) {
                g_hal->phys_write(new_pa, g_fork_page_buf, page_sz);
                if (g_hal->aspace_map_page(t->aspace, page_va, new_pa, orig_flags)) {
                    g_pmm.free_page(old_pa);
                    t->owned_pages[i] = new_pa;
                    t->owned_flags[i] = static_cast<uint8_t>(orig_flags);
                    ++g_cow_faults;
                    return;
                }
            }
            if (new_pa != 0) g_pmm.free_page(new_pa);
            break;
        }
        // Demand-zero lazy kMap reservation: allocate and zero physical page on first touch.
        if (t->owned_pages[i] == 0 && t->owned_vas[i] == page_va &&
            (t->owned_flags[i] & kPageFlagLazy) != 0) {
            const uint32_t orig_flags = static_cast<uint32_t>(t->owned_flags[i] & ~kPageFlagLazy);
            const hal::PhysAddr new_pa = g_pmm.alloc_page();
            if (new_pa != 0) {
                g_hal->phys_zero(new_pa, page_sz);
                if (g_hal->aspace_map_page(t->aspace, page_va, new_pa, orig_flags)) {
                    t->owned_pages[i] = new_pa;
                    t->owned_flags[i] = static_cast<uint8_t>(orig_flags);
                    ++g_demand_faults;
                    return;
                }
                g_pmm.free_page(new_pa);
            }
            break;
        }
    }
    // Automatic user stack growth: grow down to 64 KiB (16 pages); guard page below traps.
    const hal::VirtAddr stack_top = g_boot->user_vbase + g_boot->user_vsize;
    const hal::VirtAddr stack_min = stack_top - 16 * page_sz;
    if (page_va >= stack_min && page_va < stack_top && t->owned_page_count < kMaxTaskPages) {
        bool already_mapped = false;
        for (size_t i = 0; i < t->owned_page_count; ++i) {
            if (t->owned_vas[i] == page_va) { already_mapped = true; break; }
        }
        if (!already_mapped) {
            const hal::PhysAddr new_pa = g_pmm.alloc_page();
            if (new_pa != 0) {
                g_hal->phys_zero(new_pa, page_sz);
                if (g_hal->aspace_map_page(t->aspace, page_va, new_pa, hal::kMapRead | hal::kMapWrite)) {
                    t->owned_pages[t->owned_page_count] = new_pa;
                    t->owned_vas[t->owned_page_count] = page_va;
                    t->owned_flags[t->owned_page_count] = static_cast<uint8_t>(hal::kMapRead | hal::kMapWrite);
                    ++t->owned_page_count;
                    ++g_stack_grows;
                    return;
                }
                g_pmm.free_page(new_pa);
            }
        }
    }
    kwrite("[kern] user fault isolated! killing task #");
    kwrite_uint(t->id);
    kwrite(" (");
    kwrite(t->name);
    kwrite(") cause=");
    kwrite_hex(cause);
    kwrite(" pc=");
    kwrite_hex(pc);
    kwrite(" addr=");
    kwrite_hex(fault_addr);
    kwrite("\n");
    t->exit_code = 128u + static_cast<uint32_t>(cause & 0x7Fu);
    t->state = TaskState::kExited;
    cleanup_task_services(static_cast<uint32_t>(g_current_idx), false);
    close_task_fds(*t);
    wake_task_waiters(t->id);
    schedule_next();
}

void on_ipi(hal::CpuId cpu_id) {
    if (cpu_id == g_boot->boot_cpu_id) {
        c0_drain_ic_ring();
    } else if (cpu_id == g_sec_cpu_id) {
        __atomic_fetch_add(&g_core1_ipi_count, 1, __ATOMIC_RELAXED);
        c1_drain_ic_ring();
    } else if (cpu_id < hal::kMaxCpus) {
        InterCoreMsg msg{};
        while (g_cpus[cpu_id].to_cpu.pop(msg)) {
            if (msg.kind == 1) {
                g_cpus[cpu_id].reply_val = msg.payload + 1;
                abi::atomic_store_rel(&g_cpus[cpu_id].reply_seq, g_cpus[cpu_id].reply_seq + 1);
                ++g_cpus[cpu_id].ipi_pongs;
            } else if (msg.kind == 9) { // kTlbShootdown
                ++g_cpus[cpu_id].tlb_flushes;
                if (g_cpus[cpu_id].task_count > 0 && g_cpus[cpu_id].current_idx < g_cpus[cpu_id].task_count) {
                    g_hal->aspace_switch(0);
                    g_hal->aspace_switch(g_cpus[cpu_id].tasks[g_cpus[cpu_id].current_idx].aspace);
                }
                if (cpu_id < 32u) {
                    __atomic_fetch_and(&g_tlb_ack_mask, ~(1u << cpu_id), __ATOMIC_ACQ_REL);
                }
            }
        }
    }
}

void secondary_worker_main(hal::CpuId cpu_id) {
    if (cpu_id < hal::kMaxCpus) {
        abi::atomic_store_rel(&g_cpus[cpu_id].online, 1);
        worker_wait_next_task(cpu_id);
        g_hal->task_run_current();
    }
    g_hal->cpu_idle();
}

void secondary_kernel_main(hal::CpuId /*cpu_id*/) {
    abi::atomic_store_rel(&g_core1_online, 1);
    for (uint32_t sp = 0; sp < 200000000u && abi::atomic_load_acq(&g_core1_task_ready) == 0; ++sp) {
        asm volatile("" ::: "memory");
    }
    if (abi::atomic_load_acq(&g_core1_task_ready) == 0) {
        g_hal->cpu_idle();
    }
    g_c1.current_idx = 0;
    g_hal->task_set_current(&g_c1.tasks[0].ctx, g_c1.tasks[0].aspace);
    g_hal->timer_set_next(g_hal->timer_now() + g_tick_interval);
    g_hal->task_run_current();
}

void on_irq(hal::IrqId irq) {
    if (irq < kMaxDelegatedIrqs && g_irq_owner[irq] != 0) {
        __atomic_fetch_or(&g_irq_pending_mask[irq], g_irq_owner[irq], __ATOMIC_ACQ_REL);
        for (size_t i = 0; i < g_task_count; ++i) {
            if (g_tasks[i].state == TaskState::kBlocked &&
                g_tasks[i].blocked_irq == static_cast<int32_t>(irq)) {
                g_tasks[i].state = TaskState::kRunnable;
                g_tasks[i].blocked_irq = -1;
                g_tasks[i].sleep_until_tick = 0;
            }
        }
    }
}

hal::PhysAddr pmm_alloc_pt_page() {
    const hal::PhysAddr pa = g_pmm.alloc_page();
    if (pa != 0) ++g_pt_pages_alloc;
    return pa;
}

void pmm_free_pt_page(hal::PhysAddr pa) {
    if (pa != 0) {
        if (g_pt_pages_alloc > 0) --g_pt_pages_alloc;
        g_pmm.free_page(pa);
    }
}

const hal::KernelCallbacks g_callbacks{
    .on_timer_tick = on_timer_tick,
    .on_syscall = on_syscall,
    .on_user_fault = on_user_fault,
    .on_ipi = on_ipi,
    .on_irq = on_irq,
    .alloc_pt_page = pmm_alloc_pt_page,
    .free_pt_page = pmm_free_pt_page,
};

const hal::BootModule* find_module(const hal::BootInfo& boot, const char* name) {
    for (uint32_t i = 0; i < boot.module_count; ++i) {
        size_t len = 0;
        while (boot.modules[i].name[len] != '\0') ++len;
        if (str_eq(boot.modules[i].name, len, name)) {
            return &boot.modules[i];
        }
    }
    return nullptr;
}

bool spawn_elf_task(const hal::BootInfo& boot, uint32_t id, const char* mod_name,
                    uint32_t caps, bool is_server, hal::Word entry_arg,
                    const Task* parent) {
    size_t slot = kMaxTasks;
    for (size_t i = 0; i < g_task_count; ++i) {
        if (g_tasks[i].state == TaskState::kUnused) {
            slot = i;
            break;
        }
    }
    if (slot == kMaxTasks) {
        if (g_task_count >= kMaxTasks) return false;
        slot = g_task_count++;
    }
    const hal::BootModule* mod = find_module(boot, mod_name);
    if (!mod) {
        return false;
    }
    const hal::AspaceId aspace = g_hal->aspace_create();
    if (aspace == hal::kInvalidAspace) {
        return false;
    }
    const hal::VirtAddr pie_bias = boot.user_vbase + 0x40000 + ((id & 7u) * 0x10000);
    const kern::ElfLoadResult loaded = kern::load_elf(*g_hal, g_pmm, aspace, mod->data, mod->size, pie_bias);
    if (!loaded.ok) {
        g_hal->aspace_destroy(aspace);
        return false;
    }

    // Allocate and map private user stack at the top of this task's address space.
    // SPARCv9 uses 192-byte register-window stack frames, so pre-map 4 pages (32 KiB) on __sparc__.
#ifdef __sparc__
    constexpr size_t kInitStackPages = 4;
#else
    constexpr size_t kInitStackPages = 2;
#endif
    hal::PhysAddr stack_pas[kInitStackPages]{};
    hal::VirtAddr stack_vas[kInitStackPages]{};
    const hal::VirtAddr stack_va = boot.user_vbase + boot.user_vsize - boot.page_size;
    for (size_t sp = 0; sp < kInitStackPages; ++sp) {
        stack_pas[sp] = g_pmm.alloc_page();
        stack_vas[sp] = stack_va - static_cast<hal::VirtAddr>(sp * boot.page_size);
        if (stack_pas[sp] == 0) {
            for (size_t k = 0; k < sp; ++k) g_pmm.free_page(stack_pas[k]);
            g_hal->aspace_destroy(aspace);
            return false;
        }
        g_hal->phys_zero(stack_pas[sp], boot.page_size);
        if (!g_hal->aspace_map_page(aspace, stack_vas[sp], stack_pas[sp], hal::kMapRead | hal::kMapWrite)) {
            for (size_t k = 0; k <= sp; ++k) g_pmm.free_page(stack_pas[k]);
            g_hal->aspace_destroy(aspace);
            return false;
        }
    }

    if (id >= g_next_task_id) g_next_task_id = id + 1;
    Task& t = g_tasks[slot];
    t.aspace = aspace;
    t.id = id;
    t.parent_tid = parent ? parent->id : 0;
    t.caps = caps;
    t.uid = parent ? parent->uid : 0;
    t.gid = parent ? parent->gid : 0;
    t.exit_code = 0;
    t.blocked_svc_idx = -1;
    t.blocked_req_id = 0;
    t.blocked_wait_tid = -1;
    t.blocked_irq = -1;
    t.blocked_needs_reply = false;
    t.blocked_deadline_ticks = 0;
    t.pending_ipc_done = false;
    t.pending_ipc_status = 0;
    t.pending_ipc_svc = 0;
    t.heap_next = boot.user_vbase + 0x140000;
    t.mmap_next = default_mmap_base();
    const hal::VirtAddr min_mmap = (loaded.max_vaddr + 0x1FFFFFu) & ~static_cast<hal::VirtAddr>(0xFFFFFu);
    if (min_mmap > t.mmap_next) t.mmap_next = min_mmap;
    for (size_t i = 0; i < kMaxVmasPerTask; ++i) t.vmas[i].kind = VmaKind::kFree;
    if (loaded.bss_end > loaded.bss_start) {
        t.vmas[0].kind      = VmaKind::kAnon;
        t.vmas[0].flags     = static_cast<uint8_t>(hal::kMapRead | hal::kMapWrite | kPageFlagLazy);
        t.vmas[0].has_guard = 0;
        t.vmas[0].svc_fd    = 0xFFu;
        t.vmas[0].file_off  = 0;
        t.vmas[0].mod_idx   = 0xFFFFFFFFu;
        t.vmas[0].start     = loaded.bss_start;
        t.vmas[0].end       = loaded.bss_end;
    }
    t.is_server = is_server;
    if (!is_server) g_seen_client_task = true;
    t.state = TaskState::kRunnable;
    t.owned_page_count = 0;
    t.pinned_ring_va = 0;
    t.pinned_ring_ptr = nullptr;
    for (size_t i = 0; i < loaded.page_count && t.owned_page_count < kMaxTaskPages; ++i) {
        t.owned_pages[t.owned_page_count] = loaded.pages[i];
        t.owned_vas[t.owned_page_count] = loaded.vas[i];
        t.owned_flags[t.owned_page_count] = loaded.flags[i];
        ++t.owned_page_count;
    }
    for (size_t sp = 0; sp < kInitStackPages && t.owned_page_count < kMaxTaskPages; ++sp) {
        t.owned_pages[t.owned_page_count] = stack_pas[sp];
        t.owned_vas[t.owned_page_count] = stack_vas[sp];
        t.owned_flags[t.owned_page_count] = static_cast<uint8_t>(hal::kMapRead | hal::kMapWrite);
        ++t.owned_page_count;
    }
    size_t ni = 0;
    while (ni + 1 < sizeof(t.name) && mod_name[ni] != '\0') {
        t.name[ni] = mod_name[ni];
        ++ni;
    }
    t.name[ni] = '\0';
    t.reserve_stdio = false;
    t.args[0] = '\0';
    t.args_len = 0;
    if (parent && parent->env_len > 0) {
        for (size_t i = 0; i <= parent->env_len; ++i) t.env[i] = parent->env[i];
        t.env_len = parent->env_len;
    } else {
        t.env[0] = '\0';
        t.env_len = 0;
    }
    t.shm_mask = 0;
    t.shm_owned_mask = 0;
    for (size_t i = 0; i < kMaxShmObjects; ++i) { t.shm_vas[i] = 0; t.shm_map_pages[i] = 0; }
    t.blocked_req_owner = 0;
    t.cpu_ticks = 0;
    t.switches = 0;
    t.nice = parent ? parent->nice : 0;
    t.time_slice = slice_for_nice(t.nice);
    t.cpu_affinity = parent ? parent->cpu_affinity
                            : static_cast<uint8_t>(abi::atomic_load_acq(&g_core1_online) != 0 ? 0x3u : 0x1u);
    t.sleep_until_tick = 0;
    t.alarm_tick = 0;
    for (size_t s = 0; s < 32; ++s) t.sig_handlers[s] = 0;
    t.sig_stack_top = 0;
    t.pending_sig_mask = 0;
    t.in_signal = false;
    t.blocked_futex_va = 0;
    t.is_thread = false;
    t.blocked_pipe_idx = -1;
    t.blocked_pipe_dir = 0;
    if (parent && parent->cwd_len > 0) {
        for (size_t i = 0; i <= parent->cwd_len; ++i) t.cwd[i] = parent->cwd[i];
        t.cwd_len = parent->cwd_len;
    } else {
        t.cwd[0] = '/';
        t.cwd[1] = '\0';
        t.cwd_len = 1;
    }
    for (size_t i = 0; i < kMaxFds; ++i) {
        t.fds[i].kind = FdKind::kNone;
        t.fds[i].service_idx = 0;
        t.fds[i].flags = 0;
    }
    for (size_t i = 0; i < kMaxTaskBinds; ++i) {
        if (parent) {
            t.binds[i] = parent->binds[i];
        } else {
            t.binds[i].active = false;
            t.binds[i].alias_len = 0;
            t.binds[i].target_len = 0;
        }
    }
    copy_task_ns(t, parent);

    // Switch to the new aspace briefly so arch init can push initial stack args if needed (e.g. i386 cdecl).
    g_hal->aspace_switch(aspace);
    const hal::Word arg0 = (entry_arg != 0) ? entry_arg : static_cast<hal::Word>(id);
    g_hal->task_init_context(&t.ctx, loaded.entry, stack_va + boot.page_size - 16, arg0);
    kwrite("[kern] spawned task #");
    kwrite_uint(id);
    kwrite(" (");
    kwrite(mod_name);
    kwrite(") aspace=");
    kwrite_uint(aspace);
    kwrite(" entry=");
    kwrite_hex(loaded.entry);
    kwrite("\n");
    return true;
}

} // namespace

extern "C" [[noreturn]] void kern_main(const hal::HalOps& ops,
                                          const hal::BootInfo& boot) {
    g_hal = &ops;
    g_boot = &boot;
    g_tick_interval = abi::divmod_u64_u32(boot.timer_freq_hz, 100);
    if (g_hal->rtc_unix_secs) g_rtc_base_secs = g_hal->rtc_unix_secs();

    kwrite("[kern] krnl booting on ");
    kwrite(boot.arch_name);
    kwrite(" (");
    kwrite_uint(boot.word_bits);
    kwrite("-bit) / ");
    kwrite(boot.platform_name);
    kwrite("\n");

#ifdef __mips__
    g_pmm.init(boot.mem_regions, boot.mem_region_count, 0xFFFFFFFF80000000ULL);
    kern::String::set_allocator(&g_pmm, 0xFFFFFFFF80000000ULL);
#else
    g_pmm.init(boot.mem_regions, boot.mem_region_count, 0);
    kern::String::set_allocator(&g_pmm, 0);
#endif
    enumerate_pci_bus();
    kwrite("[kern] pmm: regions=");
    kwrite_uint(boot.mem_region_count);
    kwrite(" usable_kib=");
    kwrite_uint(g_pmm.total_usable_bytes() >> 10);
    kwrite(" free_pages=");
    kwrite_uint(g_pmm.free_pages());
    kwrite(" cpus=");
    kwrite_uint(boot.cpu_count);
    if (boot.blk_irq || boot.net_irq) {
        kwrite(" blk_irq=");
        kwrite_uint(boot.blk_irq);
        kwrite(" net_irq=");
        kwrite_uint(boot.net_irq);
    }
    kwrite("\n");

    ops.register_callbacks(&g_callbacks);

    // Multi-kernel SMP bring-up when HAL reports >1 CPU.
    g_sec_cpu_id = boot.boot_cpu_id ^ 1u;
    bool tmpfs_on_core1 = false;
    hal::AspaceId tmpfs_c1_aspace = hal::kInvalidAspace;
    hal::VirtAddr tmpfs_c1_entry = 0;
    if (boot.cpu_count > 1 && ops.cpu_start(g_sec_cpu_id, secondary_kernel_main)) {
        // Pre-populate Core 1's lock-free local PMM page cache.
        for (size_t i = 0; i < CorePmmCache::kCap; ++i) {
            const hal::PhysAddr p = g_pmm.alloc_page();
            if (p != 0) g_c1_pmm.free_page(p);
        }
        bool c1_ready = false;
        for (uint32_t spin = 0; spin < 50000000u; ++spin) {
            if (abi::atomic_load_acq(&g_core1_online) != 0) {
                c1_ready = true;
                break;
            }
            asm volatile("" ::: "memory");
        }
        if (!c1_ready) {
            kwrite("[smp] core 1 did not come online, continuing UP\n");
        } else {

        // Load Core 1 local tasks: task 0 = U-mode worker (hello), task 1 = real tmpfs-srv server!
        const hal::BootModule* mod = find_module(boot, "hello");
        const hal::AspaceId c1_aspace = ops.aspace_create();
        const kern::ElfLoadResult c1_elf = kern::load_elf(ops, g_pmm, c1_aspace, mod->data, mod->size);
        const hal::PhysAddr c1_stack_pa = g_pmm.alloc_page();
        ops.phys_zero(c1_stack_pa, boot.page_size);
        const hal::VirtAddr c1_stack_va = boot.user_vbase + boot.user_vsize - boot.page_size;
        ops.aspace_map_page(c1_aspace, c1_stack_va, c1_stack_pa, hal::kMapRead | hal::kMapWrite);
        g_c1.tasks[0].aspace = c1_aspace;
        g_c1.tasks[0].id = 100; // Core 1 U-mode worker sentinel ID
        g_c1.tasks[0].state = TaskState::kRunnable;
        ops.aspace_switch(c1_aspace);
        ops.task_init_context(&g_c1.tasks[0].ctx, c1_elf.entry, c1_stack_va + boot.page_size - 16, 100);
        ops.aspace_switch(0);

        const hal::BootModule* tmpfs_mod = find_module(boot, "tmpfs-srv");
        tmpfs_c1_aspace = ops.aspace_create();
        const kern::ElfLoadResult tmpfs_elf = kern::load_elf(ops, g_pmm, tmpfs_c1_aspace, tmpfs_mod->data, tmpfs_mod->size);
        const hal::PhysAddr t_stack_pa = g_pmm.alloc_page();
        ops.phys_zero(t_stack_pa, boot.page_size);
        ops.aspace_map_page(tmpfs_c1_aspace, c1_stack_va, t_stack_pa, hal::kMapRead | hal::kMapWrite);
        g_c1.tasks[1].aspace = tmpfs_c1_aspace;
        g_c1.tasks[1].id = 5;
        g_c1.tasks[1].caps = kCapServer;
        g_c1.tasks[1].is_server = true;
        g_c1.tasks[1].state = TaskState::kRunnable;
        g_c1.tasks[1].blocked_svc_idx = -1;
        ops.aspace_switch(tmpfs_c1_aspace);
        ops.task_init_context(&g_c1.tasks[1].ctx, tmpfs_elf.entry, c1_stack_va + boot.page_size - 16, 5);
        ops.aspace_switch(0);
        tmpfs_c1_entry = tmpfs_elf.entry;
        g_c1.task_count = 2;
        tmpfs_on_core1 = true;

        abi::atomic_store_rel(&g_core1_task_ready, 1);

        for (uint32_t sp = 0; sp < 50000000u &&
             (abi::atomic_load_acq(&g_core1_u_done) == 0 ||
              abi::atomic_load_acq(&g_xcore_mount_ready) == 0); ++sp) {
            c0_drain_ic_ring();
            asm volatile("" ::: "memory");
        }
        if (abi::atomic_load_acq(&g_core1_u_done) == 0 ||
            abi::atomic_load_acq(&g_xcore_mount_ready) == 0) {
            kwrite("[smp] WARN: core 1 U-mode/tmpfs startup timed out\n");
        }
        kwrite("[smp] core 1 executed U-mode task (aspace=");
        kwrite_uint(c1_aspace);
        kwrite(", syscalls=");
        kwrite_uint(g_core1_u_syscalls);
        kwrite(") OK\n");
        kwrite("[smp] core 1 multi-kernel scheduler running tmpfs-srv (/tmp/note)\n");

        const uint32_t prev_seq = abi::atomic_load_acq(&g_c0_remote_reply_seq);
        g_ic_to_core1.push(InterCoreMsg{
            .kind = 1, // kPing
            .from_cpu = boot.boot_cpu_id,
            .payload = 0x1234,
            .reserved = 0,
        });
        ops.ipi_send(g_sec_cpu_id);

        for (uint32_t sp = 0; sp < 50000000u && abi::atomic_load_acq(&g_c0_remote_reply_seq) == prev_seq; ++sp) {
            c0_drain_ic_ring();
            asm volatile("" ::: "memory");
        }
        if (abi::atomic_load_acq(&g_c0_remote_reply_seq) == prev_seq) {
            kwrite("[smp] WARN: core 0 <-> core 1 IPI ping/pong timed out\n");
        } else {
            kwrite("[smp] core 0 <-> core 1 inter-core IPI ping/pong OK (reply=");
            kwrite_hex(g_c0_remote_reply_val);
            kwrite(")\n");
        }

        g_online_cpu_mask = (1u << boot.boot_cpu_id) | (1u << g_sec_cpu_id);
        g_online_cpu_count = 2;
        bool ipi_all_ok = true;
        const uint32_t max_c = (boot.cpu_count < hal::kMaxCpus)
                                   ? boot.cpu_count
                                   : static_cast<uint32_t>(hal::kMaxCpus);
        for (uint32_t c = 0; c < max_c; ++c) {
            if (c == boot.boot_cpu_id || c == g_sec_cpu_id) continue;
            if (!ops.cpu_start(c, secondary_worker_main)) continue;
            bool on = false;
            for (uint32_t sp = 0; sp < 50000000u; ++sp) {
                if (abi::atomic_load_acq(&g_cpus[c].online) != 0) { on = true; break; }
                asm volatile("" ::: "memory");
            }
            if (!on) { ipi_all_ok = false; continue; }
            const uint32_t pseq = abi::atomic_load_acq(&g_cpus[c].reply_seq), ping_val = 0x2000u + c;
            g_cpus[c].to_cpu.push(InterCoreMsg{
                .kind = 1,
                .from_cpu = static_cast<uint8_t>(boot.boot_cpu_id),
                .payload = ping_val,
                .reserved = 0,
            });
            ops.ipi_send(c);
            bool got = false;
            for (uint32_t sp = 0; sp < 50000000u; ++sp) {
                if (abi::atomic_load_acq(&g_cpus[c].reply_seq) != pseq) { got = true; break; }
                asm volatile("" ::: "memory");
            }
            if (!got || g_cpus[c].reply_val != ping_val + 1) ipi_all_ok = false;
            g_online_cpu_mask |= (1u << c);
            ++g_online_cpu_count;
        }
        kwrite("[smp] online_cpus=");
        kwrite_uint(g_online_cpu_count);
        kwrite(" mask=");
        kwrite_hex(g_online_cpu_mask);
        kwrite(ipi_all_ok ? " ipi_all=OK\n" : " ipi_all=FAIL\n");
        }
    }

    // Minimal microkernel boot: spawn ONLY the user-space init supervisor (#0).
    // init delegates least-privilege capabilities to servers & clients and serves /proc/svc.
    const uint32_t init_caps = kCapConsole | kCapServer | kCapBlk | kCapNet |
                               kCapSpawn | kCapBind | kCapSuper;
    spawn_elf_task(boot, 0, "init", init_caps, true);
    if (tmpfs_on_core1) {
        kwrite("[kern] spawned task #5 (tmpfs-srv) on core 1 aspace=");
        kwrite_uint(tmpfs_c1_aspace);
        kwrite(" entry=");
        kwrite_hex(tmpfs_c1_entry);
        kwrite("\n");
    }

    g_current_idx = 0;
    ops.task_set_current(&g_tasks[0].ctx, g_tasks[0].aspace);
    ops.timer_set_next(ops.timer_now() + g_tick_interval);

    kwrite("[kern] starting multi-server user space...\n");
    ops.task_run_current();

    for (;;) {
    }
}
