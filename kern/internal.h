// Internal microkernel state and cross-module declarations
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/acpi.h"
#include "abi/devmap.h"
#include "abi/dyn.h"
#include "abi/hwreg.h"
#include "abi/isa.h"
#include "abi/pci.h"
#include "abi/platform.h"
#include "abi/ring.h"
#include "abi/tty.h"
#include "abi/utf8.h"
#include "abi/vdso.h"
#include "abi/syscall.h"
#ifdef __x86_64__
#include "bzimage.h"
#elif defined(__aarch64__)
#include "adler32.h"
#endif
#include "bytebuf.h"
#include "idset.h"
#include "table.h"
#include "elf.h"
#include "hal/fdt.h"
#include "hal/fdt_lookup.h"
#include "hal/hal.h"
#include "isapnp.h"
#include "pci.h"
#include "pmm.h"
#include "spinlock.h"
#include "string.h"
#include "vec.h"
#include "vm.h"


namespace kern_int {

struct Task;
struct ServiceEndpoint;
struct Pipe;
struct FdEntry;
struct IrqLine;
struct PciDevice;
struct PerCpu;
struct StrBlock;
struct FaultDetail;

#ifndef KRNL_RT_CLASS
#define KRNL_RT_CLASS 1
#endif
#ifndef KRNL_RT_RESERVE
#define KRNL_RT_RESERVE 1
#endif
#ifndef KRNL_RT_LOCAL_TIMER
#define KRNL_RT_LOCAL_TIMER 1
#endif
constexpr bool kRtClass = KRNL_RT_CLASS != 0;
constexpr bool kRtReserve = kRtClass && (KRNL_RT_RESERVE != 0);
constexpr bool kRtLocalTimer = KRNL_RT_LOCAL_TIMER != 0;
extern const hal::HalOps* g_hal;
extern const hal::BootInfo* g_boot;
extern kern::Pmm g_pmm;
bool str_eq(const char* a, size_t a_len, const char* b);
inline void kern_lock_acquire();
inline void kern_lock_release();


constexpr uint32_t kReqOwnerCore1 = 0xFFFFFFFEu;
constexpr uint32_t kReqOwnerAny   = 0xFFFFFFFFu;
constexpr size_t kNoTask = 0xFFFFFFFFu;        // no task slot
constexpr uint32_t kShmCore1 = 0xFFFFFFFEu;    // grants to the server on the second CPU, in place of a task slot

// Task slots that may use an object; most objects have two or three, the rest is sorted.
class SlotList {
public:
    bool has(uint32_t slot) const {
        for (uint32_t i = 0; i < n_; ++i) if (first_[i] == slot) return true;
        const size_t i = lower(slot);
        return i < more_.size() && more_[i] == slot;
    }
    bool add(uint32_t slot) {
        if (has(slot)) return true;
        if (n_ < kInline) {
            first_[n_++] = slot;
            return true;
        }
        return more_.insert(lower(slot), slot) != nullptr;
    }
    void remove(uint32_t slot) {
        for (uint32_t i = 0; i < n_; ++i) {
            if (first_[i] != slot) continue;
            first_[i] = first_[--n_];
            return;
        }
        const size_t i = lower(slot);
        if (i < more_.size() && more_[i] == slot) more_.erase(i);
    }
    void release() {
        n_ = 0;
        more_.release();
    }

private:
    static constexpr uint32_t kInline = 4;
    size_t lower(uint32_t slot) const {
        size_t lo = 0, hi = more_.size();
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2u;
            if (more_[mid] < slot) lo = mid + 1u; else hi = mid;
        }
        return lo;
    }
    uint32_t n_ = 0;
    uint32_t first_[kInline] = {};
    kern::Vec<uint32_t> more_;
};

// Shared memory object; shm_id is its index + 1 in g_shm, free slots have no pages.
struct ShmObject {
    hal::PhysAddr pa0;             // absent pages of a lazy object are 0
    kern::Vec<hal::PhysAddr> more; // pages 1 .. npages - 1
    uint32_t npages;
    uint32_t refs;
    uint32_t owner;
    uint32_t present;              // pages of a lazy object
    bool lazy;                     // kShmLazy
    bool given_up;                 // its creator has dropped it
    bool sealed;                   // immutable shared code/rodata segment (world R/RX, never writable)
    uint64_t cache_tag;            // segment offset/size/index tag for kShmCache
    char cache_key[96];            // path key for kShmCache
    SlotList allowed;              // task slots, plus kShmCore1
    hal::PhysAddr page(size_t i) const { return i == 0 ? pa0 : more[i - 1u]; }
    void set_page(size_t i, hal::PhysAddr pa) { (i == 0 ? pa0 : more[i - 1u]) = pa; }
    uint32_t resident() const { return lazy ? present : npages; }
};

constexpr int32_t kBlockedAnyIrq = -2; // Task::blocked_irq: every line the task has claimed
struct IrqClaim {
    uint32_t slot;
    bool pending; // fired since this task last looked
    bool woken;   // and the task, which waited for it, is about to
};
// An interrupt some task has claimed (kern lock held).
struct IrqLine {
    kern::Vec<IrqClaim> claims;
    uint64_t fire_tick;
    uint64_t early_tick;
    uint32_t early; // unmasked this often in that tick with an owner outstanding
    bool held;      // in g_held_irqs
    bool routed;    // PCI functions are on it that tell whether they interrupt
    bool limited;   // fires without end, only open once per grace period
    uint32_t fires;
    uint32_t stray; // looks in a row that found no source
    uint64_t stray_tick; // of the first one
    // MSI source of a PCI function: masked here until claimed, and while its claimants do not look
    uint8_t msi;           // MsiMask: 0 none
    bool msi_masked;
    bool msi_logged;       // the storm was reported
    bool msi_storm;        // masked for firing while no claimant looked
    uint8_t msi_bus, msi_slot, msi_func;
    uint16_t msi_reg;      // mask register (kMsiPerVector) or capability (kMsiEnableOnly)
    volatile uint32_t* msix_ctrl; // vector control word (kMsiX)
    uint32_t unserviced;   // fires in msi_tick while every claim was still pending
    uint64_t msi_tick;
};
enum MsiMask : uint8_t { kMsiNone, kMsiPerVector, kMsiEnableOnly, kMsiX };
constexpr uint64_t kIrqShareGraceTicks = 2;
constexpr uint32_t kIrqEarlyPerTick = 32;
constexpr uint32_t kIrqLookEvery = 64, kIrqStrayLooks = 16; // 1024 interrupts without a source
constexpr uint64_t kIrqStrayTicks = 100;                    // in this time limit the line
constexpr uint32_t kIrqMsiStorm = 32; // MSI fires without a claimant looking before the source is held

// Lock-free SPSC inter-core message ring for multi-kernel SMP messaging.
struct InterCoreMsg {
    uint32_t kind;
    uint32_t from_cpu;
    uint32_t payload;
    uint32_t reserved;
};

struct alignas(64) InterCoreRing {
    static constexpr uint32_t kCapacity = 32;
    static constexpr uint32_t kMask = kCapacity - 1;
    uint32_t head;
    uint32_t tail;
    InterCoreMsg slots[kCapacity];

    bool push(const InterCoreMsg& msg) {
        const uint32_t t = tail, h = abi::atomic_load_acq(&head);
        if (t - h >= kCapacity) {
            return false;
        }
        slots[t & kMask] = msg;
        abi::atomic_store_rel(&tail, t + 1);
        return true;
    }

    bool pop(InterCoreMsg& out) {
        const uint32_t h = head, t = abi::atomic_load_acq(&tail);
        if (h == t) {
            return false;
        }
        out = slots[h & kMask];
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

struct CorePmmCache {
    static constexpr size_t kCap = 16;
    hal::PhysAddr pages[kCap];
    size_t count;
};

struct KlogBuf {
    char data[224];
    size_t len = 0;

    void putc(char c) {
        if (len < sizeof(data)) data[len++] = c;
    }
    void puts(const char* s) {
        while (*s != '\0' && len < sizeof(data)) data[len++] = *s++;
    }
    void vfmt(const char* pattern, va_list ap) {
        kern::vformat([this](const char* s, size_t n) {
            const size_t space = sizeof(data) - len;
            const size_t take = n < space ? n : space;
            for (size_t i = 0; i < take; ++i) data[len++] = s[i];
        }, pattern, ap);
    }
    [[gnu::format(printf, 2, 3)]] void fmt(const char* pattern, ...) {
        va_list ap;
        va_start(ap, pattern);
        vfmt(pattern, ap);
        va_end(ap);
    }
};

constexpr uint64_t kIpcReplyTimeoutTicks = 500u; // 5 seconds at 100 Hz
constexpr uint64_t kIpcWorkTimeoutTicks = 3000u; // in all, while the server says that it works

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
    kDevTime    = 11,// Virtual /dev/time (monotonic uptime in ms + timer ticks)
    kProcStatus = 12,// Virtual /proc/<pid>/status (per-process state, core, pages, caps)
    kVfsDir      = 13,// Directory of the kernel (kernfs.cc): server_fid = its number, or service_idx = pid of /proc/<pid>
    kProcCwd     = 14,// Virtual /proc/cwd (per-process working directory)
    kProcMeminfo = 15,// Virtual /proc/meminfo (PMM, SHM, Core 1 cache, active task counts)
    kProcFds     = 16,// Virtual /proc/<pid>/fds (open file descriptor table)
    kProcTop     = 17,// Virtual /proc/top (per-task CPU ticks, switches, pages, fds)
    kProcEnv     = 18,// Virtual /proc/env (inherited environment, NUL-terminated NAME=value strings)
    kDevKlog     = 19,// Virtual /dev/klog (kernel ring buffer log)
    kDevRtc      = 20,// Virtual /dev/rtc (platform wall-clock RTC, read/write epoch)
    kSocket      = 21,// Bidirectional local stream socket (service_idx=in_pipe, server_fid=out_pipe)
    kDevUrandom  = 22,// Virtual /dev/urandom (kernel ChaCha20 CSPRNG, never waits)
    kDevPci      = 23,// Virtual /dev/pci (platform-independent PCI bus enumeration)
    kDevAcpi     = 24,// Virtual /dev/acpi (ACPI MADT/IOAPIC/MCFG ECAM hardware summary)
    kDevNull     = 25,// Virtual /dev/null (discards writes, EOF on read)
    kDevZero     = 26,// Virtual /dev/zero (zero-filled reads, discards writes)
    kProcUptime  = 27,// Virtual /proc/uptime (uptime in seconds, ms, and ticks)
    kDevPower    = 29,// Virtual /dev/power (write "poweroff" or "reboot")
    kProcCmdline = 31,// Virtual /proc/cmdline (bootloader kernel command line)
    kProcPerf    = 32,// Virtual /proc/perf (kernel & per-task syscall/IPC/IRQ/PC profiler)
    kDevIsa      = 34,// Virtual /dev/isa (ISA & ISAPnP 1.0a bus enumeration)
    kProcLoadAvg = 36,// Virtual /proc/loadavg (one-, five- and fifteen-minute averages)
    kProcArgv    = 37,// Virtual /proc/argv (exact NUL-separated argv block)
    kDevKcons    = 38,// Virtual /dev/kcons (console server's feed of unprinted kernel log text)
    kProcLimits  = 39,// Virtual /proc/limits (sizes derived from the memory: descriptors per task, tasks, pipe memory)
    kProcCpuidle = 40,// Virtual /proc/cpuidle (idle states of the CPUs and their use; a state can be added by writing an IdleStateSpec)
    kProcShm     = 42,// Virtual /proc/shm (shared memory objects: size, references, who created and who holds them)
    kProcVersion = 41,// Virtual /proc/version (kernel version, source revision, build time, architecture)
    kProcTaskStats = 43, // Process and CPU accounting for top
    kCap           = 44, // Kernel-enforced opaque capability descriptor (CapObj)
    kDevIommu      = 45, // Virtual /dev/iommu (IOMMU and hardware virtualization status)
    kVm            = 46, // Hardware VM descriptor (AMD SVM)
    kDevBusAttr    = 48, // Virtual /dev/bus/<bus>/<dev>/<attr> sysfs attribute file
    kDevDtProp     = 49, // Virtual /dev/dt/.../<prop> raw FDT property file
    kProcSwaps     = 50, // Virtual /proc/swaps (active swap area stats)
    kDevRandom     = 51, // Virtual /dev/random (like /dev/urandom, but waits for a seed that cannot be guessed)
};

struct PciDevice {
    uint8_t  bus;
    uint8_t  slot;
    uint8_t  func;
    uint32_t irq;
    uint32_t intx_irq; // routed INTx line, kept when MSI replaces irq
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
    uint8_t  msi_enabled;
    bool     usb_hotplug; // configure interrupts after restoring the controller BAR
    bool     intx_status; // PCI 2.3: tells whether it interrupts and can be told not to
    uint8_t  hdr_type;
    uint8_t  pcie_cap;
    uint16_t rebar_cap;
    int32_t  parent;   // g_pci_devs index of the upstream bridge (-1 = root bus)
    kern::pci::Bar bars[abi::kPciNumBars];
    uint32_t owner_pid;
    uint32_t dma_pid; // process that mapped the function first and may have given it memory, bound or not
    uint32_t dma_keep; // entry of g_dma_keeps + 1, 0 = none
    bool     dma_on;   // its driver asked for DMA
    abi::VirtioPciCaps virtio;
    char     driver[24];
    // Ports outside the BARs granted to the owner: SMBus base and PM index, IMC mailbox, CardBus windows
    struct IoSpan { uint16_t port, len; };
    kern::Vec<IoSpan> io_side;
};

// Unified platform bus device entry (merged from FDT and HAL platform_devices[]).
struct DtBusDev {
    char     name[48];
    char     compat[32];
    char     dt_path[96];
    uint64_t reg_addr;
    uint64_t reg_size;
    uint32_t irq;
};

struct FdEntry {
    FdKind kind;
    uint32_t service_idx;
    uint32_t flags;
    uint32_t server_fid;
    uint32_t file; // entry of g_open_files once it is needed, 0 before
    uint32_t epoch; // of the server, see service_of()
    uint32_t tty_generation = 0; // nonzero only for a controllable slave
};

// Weak identity, not an open file. It must not keep a PTY alive after logout.
struct ControllingTty {
    uint32_t service, epoch, fid, generation;
};

// What a kServePoll server told about a file.
struct Readiness {
    uint64_t answer_by; // when it was asked, the end of the wait for the first answer
    uint16_t events;
    bool known;
    uint32_t pollers;   // first entry of g_poll_waits + 1
};

// An open file of descriptors other than pipes: has an entry once it is copied, polled or has a status or position.
struct OpenFile {
    uint32_t refs; // descriptors, 0 = free
    uint32_t service_idx, server_fid;
    bool nonblock;
    Readiness ready;
    uint64_t position;
    uint32_t holder; // task slot + 1 between kPositionHold and kPositionSet
    uint32_t epoch;
};

// Kernel-enforced capability objects: unforgeable per-process fds minted by servers.
struct CapObj {
    uint32_t refs = 0;       // 0 = free
    uint32_t issuer_pid = 0; // process_of(minter).pid
    uint32_t rights = 0;
    uint64_t tag = 0;
};

// A task's descriptors; more than the first few take whole pages. Entries never move.
class FdTable {
    kern::Table<FdEntry, 16> table_;
    size_t end_ = 0;        // none open from here on
    size_t free_from_ = 0;  // none free below

public:
    size_t size() const { return end_; }
    FdEntry& operator[](size_t i) { return table_[i]; }
    const FdEntry& operator[](size_t i) const { return table_[i]; }
    bool open(uint64_t fd) const { return fd < end_ && table_[fd].kind != FdKind::kNone; }
    // Makes descriptors below n usable without further allocations.
    bool reserve(size_t n);
    // Opens the lowest free descriptor from `lowest` on; negative status at the limit or without memory.
    int32_t add(const FdEntry& e, size_t lowest);
    bool put(size_t fd, const FdEntry& e);
    void drop(size_t fd) {
        table_[fd] = FdEntry{};
        if (fd < free_from_) free_from_ = fd;
        while (end_ != 0 && table_[end_ - 1u].kind == FdKind::kNone) --end_;
    }
    void release() {
        table_.release();
        end_ = free_from_ = 0;
    }
};

enum class TaskState : uint8_t {
    kUnused   = 0,
    kRunnable = 1,
    kExited   = 2,
    kBlocked  = 3,
    kTransition = 4,
};

constexpr uint8_t kPageFlagLazy   = 1u << 5;
constexpr uint8_t kPageFlagShared = 1u << 6;
constexpr uint8_t kPageFlagCow    = 1u << 7;

using kern::Vma;
using kern::VmaKind;
constexpr size_t kServiceQueueMin = 16; // messages, a power of two
constexpr size_t kPipePages = 4;
constexpr uint32_t kPipeBuf = 4096; // PIPE_BUF: writes of up to this size are not split

struct Pipe {
    bool active;
    uint32_t read_open;
    uint32_t write_open;
    uint32_t head;
    uint32_t tail;
    uint32_t passed_shm;
    uint8_t* buf;
    hal::PhysAddr pa;
    uint32_t cap;       // power of two
    bool nonblock[2];   // of the open file that reads, the one that writes; a socket pair has its own with the reader
    uint32_t pollers;   // as in Readiness

    uint32_t used() const { return tail - head; }
    uint32_t space() const { return cap - used(); }
};

// A path that stands for another one, or that a private namespace hides.
struct PathBind {
    kern::ByteBuf alias;
    kern::ByteBuf target;
    bool hidden;
};

// Binds and mounts of one or more tasks; a task that changes a shared one gets its own copy first.
struct Namespace {
    uint32_t refs; // 0 = free
    bool isolated; // ignores the global binds (kUnshare)
    kern::Vec<PathBind> binds;

    PathBind* find(const char* path, size_t len) {
        for (PathBind& b : binds)
            if (str_eq(path, len, b.alias.data())) return &b;
        return nullptr;
    }
};

// Note to a server, without a reply: kClose, or kPoll with the entry of g_open_files as token. One that finds
// the queue full takes the next free slot, ahead of later requests.
struct ServiceNote {
    abi::OpCode op;
    uint32_t client_id, fid, token;
    uint16_t uid, gid;
};

struct ServiceEndpoint {
    bool active;
    bool is_prefix;
    bool supports_batch;
    bool terminal;
    bool open_notify; // exact-path server that tracks opens (kServeOpenNotify)
    bool streaming;   // kServeStreaming
    bool polls;       // kServePoll
    bool file_control; // kServeFileControl
    bool maps; // kServeMap
    bool files;       // kServeFiles
    bool fs_space;    // kServeFsSpace
    bool read_only;   // kServeReadOnly
    bool block;       // kServeBlock
    uint16_t mode, uid, gid; // who may open an exact path, see kServeMode
    uint64_t since;   // when it was registered, unless that was changed: the time of its file
    char fs_type[16]; // optional registered filesystem type name (from kServe aux[0]/aux[1])
    Readiness ready;  // of all files of an exact path, which share fid 0
    uint32_t remote_cpu;
    uint32_t epoch;     // another one for each server whose descriptors are not those of the server before
    kern::ByteBuf path; // stays when the server ends
    uint32_t owner_task_idx;
    uint32_t last_client_slot;
    abi::IpcMsg* queue;
    hal::PhysAddr queue_pa;
    uint32_t queue_pages;
    uint32_t cap;  // a power of two, 0 without a queue
    uint32_t head;
    uint32_t tail;
    uint32_t used() const { return tail - head; }
    abi::IpcMsg& at(uint32_t i) { return queue[i & (cap - 1u)]; }
    bool room(uint32_t n = 1); // grows the queue up to the limit
    bool grow_queue();
    void free_queue();
    kern::Vec<ServiceNote> late_notes;
};

// What a blocked task waits for, when others have to find it by that. Replies use g_req_senders.
enum class WaitOn : uint8_t { kNothing = 0, kPipe, kSpace, kTask, kChild, kFutex, kService, kDebug, kPosition, kSwap, kVcpu };

constexpr uint8_t kStopJob = 1u << 0, kStopDebug = 1u << 1;

// A wait with a timeout that returned kErrAgain goes on if the next call is the same one.
struct TimedCall {
    uint64_t addr, len, aux0, aux1;
    uint32_t handle, op_flags;
    uint8_t opcode;
    static TimedCall of(const abi::Sqe& s) { return {s.addr, s.len, s.aux[0], s.aux[1], s.handle, s.op_flags, s.opcode}; }
    bool operator==(const TimedCall&) const = default;
};

// Where symbolic links have led the paths of a call. The call starts over with each link, so its paths are looked up here.
struct PathLinks {
    kern::ByteBuf from[2], to[2]; // both absolute, before the binds; the second is that of kRename
    kern::ByteBuf target;         // of the link in the last reply
    uint32_t rest, which;         // aux[1] and aux[2] of that reply
    uint32_t count;
    uint32_t asked;               // kRename: the paths looked up on their own, 1 + 2
    bool asking;                  // the reply is to such a lookup, of path `which`

    void release() {
        for (uint32_t i = 0; i < 2; ++i) from[i].release(), to[i].release();
        target.release();
        count = asked = 0;
        asking = false;
    }
};

// Why a copy between the kernel and a program failed while there is swap space: the page is on the disk, there was no
// free page, or the page could not be read.
enum class CopyMiss : uint8_t { kNone, kSwappedOut, kNoPage, kLost };

struct Task {
    hal::TaskContext ctx;
    uint32_t slot;           // index in g_tasks
    kern::CpuSet cpus;       // CPUs it may use, never empty for a live task
    kern::CpuSet cpu_probe_saved_cpus; // Saved affinity while temporarily migrated for /dev/cpu/cpuN/*
    bool cpu_probe_restore = false;
    hal::AspaceId aspace;
    FdTable fds;
    ControllingTty ctty{}; // process leader only
    uint32_t ns; // entry of g_namespaces, 0 = only the global binds
    kern::PageArray owned;
    hal::VirtAddr pinned_ring_va;
    abi::IoRing* pinned_ring_ptr;
    char name[16];
    // Runtime-sized per-task strings (released by release_task_strings()):
    // args: packed NUL-terminated argv strings (argv[0] first, may be empty),
    // env: whitespace-separated KEY=VAL text, cwd: normalized absolute path.
    kern::ByteBuf args;
    bool reserve_stdio;
    kern::ByteBuf env;
    kern::ByteBuf groups; // supplementary, uint16_t each
    uint16_t umask;
    kern::ByteBuf cwd;
    uint32_t id;
    uint32_t pid;        // id of the process; its leader has it as id
    uint32_t parent_tid;
    uint32_t caps;
    uint16_t uid;
    uint16_t gid;
    uint32_t exit_code;
    uint32_t exit_signal; // that ended the process, 0 = kExit
    uint32_t id_round;    // g_id_round when it got its id
    uint32_t pollers;     // as in Readiness, for its end
    int32_t blocked_svc_idx;
    uint32_t blocked_req_id;
    uint32_t blocked_req_owner;
    int32_t blocked_wait_tid;
    int32_t blocked_irq;
    kern::Vec<uint32_t> irqs; // it has claimed
    int32_t blocked_pipe_idx;
    uint8_t blocked_pipe_dir; // 1 = read, 2 = write
    uint32_t blocked_space_svc1; // service + 1 whose full queue holds a request back, 0 = none
    bool blocked_needs_reply;
    uint64_t blocked_deadline;
    uint64_t give_up_at; // end of the wait for a reply, also when the server still works
    uint64_t working_at; // when this server last said so (kReplyWorking), 0 = never
    bool blocked_xcore;
    bool pending_ipc_done;
    int32_t pending_ipc_status;
    Vma pending_map;
    bool pending_map_choose_va;
    abi::ClockTime pending_mtime;
    uint32_t pending_stat_high;
    uint16_t pending_stat_mode;
    uint32_t pending_ipc_flags;
    uint32_t cqe_flags;
    uint16_t pending_ipc_svc;
    uint8_t pending_ipc_op;
    uint32_t pending_open_flags, pending_open_epoch;
    uint32_t pending_tty_generation;
    uint32_t pending_path_shm;
    PathLinks links;
    int32_t chain_fd_plus1;
    int32_t chain_err;
    bool chain_failed;
    static constexpr size_t kMaxIpcBatch = 15; // leaves 1 SQE slot for kIpcRecv in 16-slot IoRing
    uint32_t batch_req_ids[kMaxIpcBatch];
    int32_t batch_results[kMaxIpcBatch];
    uint8_t batch_count;
    uint8_t batch_done;
    bool batch_ready;
    hal::VirtAddr code_lo, code_hi; // executable image span, for fault backtraces
    // The leader of a process has its state for all threads (process_of()): vm, owned, fds, args, env, groups, cwd, ns,
    // signal handlers, alarm, exit code; also services, shared memory and devices belong to it.
    kern::VmMap vm;
    uint32_t vm_slot;      // the leader
    uint32_t threads;      // of this process, apart from its leader
    uint32_t thread_first; // slot + 1
    uint32_t thread_next, thread_prev;
    uint32_t page_changes;     // of the leader: page faults resolved, pages made read-only
    uint32_t raced_changes;    // page_changes and page of the last fault that found the page in order
    hal::VirtAddr raced_page;
    hal::VirtAddr swap_wait_va;
    bool swap_wait_err;
    CopyMiss copy_miss;    // of the current call, at swap_wait_va
    bool exiting;          // leader of a process that ends once no CPU runs one of its threads
    bool ending;           // never runs user code again
    uint32_t id_next; // slot + 1 of the next task in the id hash
    bool id_linked;
    uint64_t sleep_until;
    TimedCall sleep_call; // that set sleep_until
    bool sleep_lazy;      // sleep_until waits for a CPU that has work
    uint64_t alarm_at;
    hal::VirtAddr sig_handlers[32];
    hal::VirtAddr sig_stack_top;
    uint32_t pending_sig_mask;
    bool in_signal;
    uint32_t held_file; // entry of g_open_files whose position it holds; signals wait
    hal::TaskContext saved_sig_ctx;
    uint64_t saved_sleep_until;     // of the call that the signal interrupted
    TimedCall saved_sleep_call;
    bool saved_sleep_lazy;
    uint32_t cpu_ticks;
    uint32_t child_cpu_ticks; // waited-for descendants, as POSIX counts them for the parent
    uint32_t syscalls;
    uint32_t switches;
    int8_t nice;
    uint8_t rt_prio; // 0 = nice scheduling; 1..8 = RT FIFO priority, 8 highest (only 0 with RT_CLASS=0)
    uint32_t rt_cpu1; // CPU + 1 reserved for this pinned RT task, 0 = none
    uint8_t time_slice;
    bool computes; // a timer tick has passed since it last waited
    bool woke;     // it has made another task ready since it last waited
    int8_t hands_over; // how often it waited soon after that, below 0 after it went on running instead
    uint8_t ran_on;    // how often it did, up to kMaxRanOn
    uint32_t held_by;  // CPU + 1 that keeps it for itself (PerCpu::held), 0 without one
    int32_t running_on_cpu;
    uint32_t last_cpu;
    hal::VirtAddr blocked_futex_va; // in shared memory offset | 1, 0 = none
    uint32_t blocked_futex_shm;     // object of a futex in shared memory, else 0
    bool is_server;
    bool is_thread;
    TaskState state;
    void set_state(TaskState s); // the only writer of state
    void set_nice(int8_t value);
    void set_rt_prio(uint8_t value);
    void enqueue_ready();
    uint8_t ready_level; // index in g_ready + 1 while runnable
    uint64_t poll_until;   // end of the kPoll in progress, 0 = none
    bool poll_interrupted; // a signal handler ran during it
    uint32_t poll_waits;   // first entry of g_poll_waits + 1
    void wait_on(WaitOn kind, uint64_t id); // blocks until for_waiters(kind, id) wakes it or its state changes
    WaitOn wait_kind;
    uint64_t wait_id;
    uint32_t wait_next, wait_prev; // slot + 1, in the wait list
    // Job control and the debugger are independent of the wait reason. A concurrent
    // syscall or IPC reply can change state while the task remains stopped.
    uint8_t stopped; // kStop bits
    void set_stop(uint8_t why, bool on);
    uint32_t debug;               // of the leader: entry of g_debug_targets + 1, 0 = not debugged
    abi::DebugEvent debug_event;  // the debugger has to hear of, kind 0 = none
    bool runnable() const { return state == TaskState::kRunnable && !stopped; }
    char status_char() const {
        if (state == TaskState::kExited) return 'Z';
        if (stopped) return 'T';
        if (state == TaskState::kRunnable) return 'R';
        return state == TaskState::kBlocked ? 'B' : '?';
    }
};

// Grows in chunks that never move, so references stay valid and CPUs may look at tasks without the kern lock.
class TaskTable {
    static constexpr size_t kChunk = 8;
    Task** chunks_ = nullptr;
    size_t count_ = 0, limit_ = 0, cpu_words_ = 0;

public:
    Task& operator[](size_t i) { return chunks_[i / kChunk][i % kChunk]; }
    size_t limit() const { return limit_; }
    bool init(size_t limit, uint32_t cpus);
    bool grow();
};

// Runnable tasks by priority. A set bit in g_ready_levels may be stale, a clear one is not.
// Levels 0..7 are real-time priorities 8..1 (RT preempts nice scheduling), followed by nice -20..19.
constexpr int kRtPriLevels = kRtClass ? 8 : 0;
constexpr int kNiceMin = -20, kNiceLevels = 40;
constexpr int kSchedLevels = kRtPriLevels + kNiceLevels;
static_assert(kSchedLevels <= 64, "g_ready_levels has one bit per level");

// Lists of waiting tasks by kind and id, first come first served.
struct WaitList {
    uint32_t first, last; // slot + 1
};

constexpr uint16_t kPollAny = 0xFFFF;

// One object a blocked task polls. The entries last until the task leaves its wait for any reason.
struct PollWait {
    uint32_t* head;        // of the object's list, nullptr = free
    uint32_t task, events;
    uint32_t next, prev;   // entry + 1, in the list
    uint32_t next_of_task; // entry + 1; of a free one the next free one
};

struct alignas(64) PerCpu {
    volatile uint32_t need_resched = 0; // in a cache line of its own, a sleeping CPU may watch it
    volatile uint32_t watching = 0;     // it does: a write wakes it, no IPI needed
    alignas(64) size_t current_idx = kNoTask;
    size_t robin_idx = kNoTask; // the last task pick_ready() chose
    uint32_t switches = 0;
    uint32_t ticks = 0;
    uint32_t syscalls = 0;
    uint32_t ipi_count = 0;
    uint32_t tlb_flushes = 0;
    volatile uint32_t online = 0;
    volatile uint32_t idle = 0; // waiting in schedule_next(); g_idle_cpus also drops CPUs already chosen for a task
    volatile uint32_t tlb_req = 0; // flushes asked for, tlb_ack follows it
    volatile uint32_t tlb_ack = 0;
    volatile uint32_t cache_req = 0; // cache write-backs asked for (HalOps::cache_wb_cpu), cache_ack follows it
    volatile uint32_t cache_ack = 0;
    uint64_t tick_deadline = 0;
    uint64_t timer_at = 0;         // what the timer is set for
    uint64_t local_deadline = 0;   // earliest deadline of pinned RT tasks homed on this CPU, 0 = none
    uint32_t rt_pinned = 0;        // pinned RT tasks that reserve this CPU from nice tasks
    size_t held = kNoTask;         // ready task kept for this CPU, whose task is about to wait
    uint64_t hold_at = 0;          // next look at it, 0 without one
    bool held_seen = false;        // the last look has found it already
    bool ticking = false;          // the timer is set for the next tick
    uint64_t idle_since = 0;       // timer_now() at the first sleep of this idle period, 0 before it
    uint64_t idle_until = 0;       // and at the end of the last one
    uint64_t idle_time = 0;        // of the finished idle periods
    uint64_t idle_brief = 0;       // of them, the ones shorter than g_brief_idle that ended with a task to run
    uint32_t wakeups = 0;          // from idle, also without work
    uint32_t empty_wakeups = 0;    // the CPU looked for a task and found none
    uint32_t smt_next = 0;         // ring of the online threads of this core
    InterCoreRing to_cpu{};
    uint32_t reply_val = 0;
    volatile uint32_t reply_seq = 0;
    hal::CpuTopology topo{};
    // HAL CPU register read executed on this CPU for a requester on another CPU.
    volatile uint32_t reg_req_seq = 0;
    volatile uint32_t reg_ack_seq = 0;
    uint32_t reg_num = 0;
    bool reg_write = false, reg_kernel = false;
    hal::PmuOp pmu_op = hal::PmuOp::kNone;
    bool pmu_active = false;
    hal::PmuCounters pmu{};
    int32_t reg_rc = 0;
    uint64_t reg_val = 0;
};

// /proc/perf PC sampling: "on [samples]" arms it, each tick then records the interrupted task's user PC (the
// syscall entry while in the kernel) and its caller, and reads report the most frequent PCs and PC/caller pairs.
struct PcSample {
    uint32_t task;
    hal::Word pc, caller;
};
constexpr size_t kPcDefaultSamples = 1u << 16;

class KernLockGuard {
public:
    KernLockGuard() { kern_lock_acquire(); }
    ~KernLockGuard() { kern_lock_release(); }
    KernLockGuard(const KernLockGuard&) = delete;
    KernLockGuard& operator=(const KernLockGuard&) = delete;
};
// Growable endpoint table; chunks never move, so references stay valid while other servers register.
class ServiceTable {
    static constexpr size_t kChunk = 16, kLimit = 0x10000; // endpoint numbers have 16 bits in FdEntry and IpcMsg
    kern::Vec<ServiceEndpoint*> chunks_;

public:
    size_t size() const { return chunks_.size() * kChunk; }
    ServiceEndpoint& operator[](size_t i) { return chunks_[i / kChunk][i % kChunk]; }
    bool grow() {
        constexpr size_t kPages = (kChunk * sizeof(ServiceEndpoint) + kern::Pmm::kPageSize - 1u) / kern::Pmm::kPageSize;
        if (size() >= kLimit || !chunks_.reserve(chunks_.size() + 1u)) return false;
        const hal::PhysAddr pa = g_pmm.alloc_contiguous(kPages);
        if (pa == 0) return false;
        if (pa + kPages * kern::Pmm::kPageSize - 1u > ~uintptr_t{0}) {
            g_pmm.free_contiguous(pa, kPages);
            return false;
        }
        auto* chunk = reinterpret_cast<ServiceEndpoint*>(kern::PageHeap::direct_base + static_cast<uintptr_t>(pa));
        memset(static_cast<void*>(chunk), 0, kPages * kern::Pmm::kPageSize);
        for (size_t i = 0; i < kChunk; ++i) chunk[i].last_client_slot = kNoTask;
        return chunks_.push_back(chunk) != nullptr;
    }
};
// Ids fit the 24 bits a program gets at its start; they are used again after the last one.
constexpr uint32_t kTaskIdMax = 0xFFFFFFu, kTaskIdRestart = 256u;

// Task that sent a recent request, so a reply finds it without a scan. Newer requests replace older entries.
struct ReqSender {
    uint32_t req_id, slot;
};

enum class PageFault : uint8_t { kResolved, kRefused, kNoPage, kSwapIn, kSwapReclaim };

// Opens whose task ended or stopped waiting before the answer: the server closes them again.
struct LostOpen {
    uint32_t req_id, svc_idx;
    ServiceNote close;
};

// Number of a new pipe with one reader and one writer, kNoPipe without memory.
constexpr uint32_t kNoPipe = 0xFFFFFFFFu;

// Idle states of the CPUs, shallow ones first, and what each CPU did with them.
struct IdleChoice {
    hal::IdleState info{};
    uint64_t residency = 0; // in timer ticks
};
struct IdleUse {
    uint32_t entries = 0;
    uint32_t seen = 0;      // decaying count of sleeps this long that no longer state would have suited
    uint64_t time = 0;
};

// A process with a debugger. The entry stays until the debugger has heard of the exit.
struct DebugTarget {
    uint32_t debugger, pid; // process ids
    uint32_t exit_code;
    bool active, exited;
    bool stopping; // the stop was asked for and has to be reported
};

constexpr int8_t kHandsOver = 2;
constexpr uint8_t kMaxRanOn = 7;

struct ByteBufGuard {
    kern::ByteBuf& buf;
    ~ByteBufGuard() { buf.release(); }
};

// Memory that devices may still write to when the process they got it from has ended.
struct DmaKeep {
    uint32_t pid;     // 0 = free entry
    uint32_t devices; // PciDevice::dma_keep of so many
    bool ended;       // without stopping them: pages and shms hold its memory
    kern::PageArray pages;
    kern::Vec<kern::ShmRef> shms;
};

// A futex in shared memory is the same one in every process that maps the object.
struct FutexKey {
    hal::VirtAddr va;
    uint32_t shm;
};

// Device mappings (PCI BARs, firmware framebuffer) per address space, allocated from the HAL device
// VA window, or from the user window above the mmap base when the HAL provides none.
struct DevMapping {
    hal::AspaceId aspace;
    uint32_t      attr;
    hal::PhysAddr pa;
    uint64_t      bytes;
    hal::VirtAddr va;
    uint64_t reserved = 0; // unmapped VA following the fixed boot frames
};

struct StrBlock;

// A run of argv or envp strings as kept per task: packed NUL-terminated strings (the block
// ends in NUL), or, for argv alone, whitespace-separated text split like a command line.
struct StrBlock {
    const char* s;
    size_t len;
    bool packed;

    static bool space(char c) { return c == ' ' || c == '\t' || c == '\n'; }
    bool starts_at(size_t i) const {
        if (packed) return i < len && (i == 0 || s[i - 1] == '\0');
        return i < len && !space(s[i]) && (i == 0 || space(s[i - 1]));
    }
    // Byte i as laid out on the user stack (text separators become NULs).
    char at(size_t i) const { return i >= len || (!packed && space(s[i])) ? '\0' : s[i]; }
    // Bytes on the user stack: text gains the final NUL.
    size_t bytes() const { return packed ? len : len + 1u; }
    size_t count() const {
        size_t n = 0;
        for (size_t i = 0; i < len; ++i) n += starts_at(i) ? 1u : 0u;
        return n;
    }
};

// Shared kernel globals (defined in kern/main.cc)
extern const hal::HalOps* g_hal;
extern const hal::BootInfo* g_boot;
extern kern::Pmm g_pmm;
extern kern::SpinLock g_kern_lock;
extern kern::SpinLock g_shm_lock;
extern kern::SpinLock g_klog_lock;
extern uintptr_t g_kern_lock_spins;
extern volatile uint32_t g_smp_sched_ready;
extern uint64_t g_tick_interval;
extern uint64_t g_brief_idle;
extern uint64_t g_hold_time;
extern volatile uint64_t g_timer_ticks;
extern kern::SpinLock g_clock_lock;
extern uint64_t g_clock_start;
extern hal::PhysAddr g_vdso_pa;
extern hal::VirtAddr g_vdso_va;
extern bool g_vdso_fixed_counter;
extern uint32_t g_vdso_ns_mult;
extern uint32_t g_vdso_ns_shift;
extern uint32_t g_vdso_seq;
extern uint64_t g_clock_due;
extern uint64_t g_next_deadline;
extern uint64_t g_next_lazy;
extern uint32_t g_alarm_cpu;
extern uint64_t g_alarm_at;
extern uint32_t g_load_due;
extern uint32_t g_load_avg[3];
extern uint64_t g_rtc_base_secs;
extern uint64_t g_boot_epoch;
inline abi::ClockTime realtime() {
    const uint64_t ticks = g_timer_ticks;
    if (!g_rtc_base_secs)
        return {g_hal->rtc_read_epoch ? g_hal->rtc_read_epoch() : 1767225600ULL, 0, 0};
    return {g_rtc_base_secs + ticks / 100u, static_cast<uint32_t>(ticks % 100u) * 10000000u, 0};
}
extern kern::Vec<ShmObject> g_shm;
extern size_t g_shm_free_hint;
extern uint32_t g_zero_copy_writes;
extern kern::Table<IrqLine, 0> g_irq_lines;
extern kern::Vec<uint32_t> g_held_irqs;
extern CrossCoreIpcRing g_xcore_to_core1;
extern uint32_t g_xcore_ipc_replies;
extern uint32_t g_core1_online;
extern hal::CpuId g_sec_cpu_id;
extern uint32_t g_core1_remote_reads;
extern CorePmmCache g_c1_pmm;
extern char g_klog_boot[8192];
extern char* g_klog;
extern uint64_t g_klog_seq;
extern size_t g_klog_kept;
extern uint64_t g_klog_base;
extern int32_t  g_kcons_owner_id;
extern uint64_t g_kcons_cursor;
extern uint32_t g_kcons_pending;
extern bool     g_kcons_waiting;
extern kern::Vec<PciDevice> g_pci_devs;
extern kern::CpuSet g_online_cpus;
extern kern::Vec<DtBusDev> g_dt_bus_devs;
extern uint32_t g_dt_node_count;
extern abi::IsaDevice g_isa_devs[kern::isa::kMaxIsaDevices];
extern size_t         g_isa_dev_count;
extern uint16_t       g_isapnp_rd_port;
extern kern::Table<OpenFile> g_open_files;
extern size_t g_open_files_free;
extern kern::Table<CapObj> g_cap_objs;
extern size_t g_fd_limit;
extern uint32_t g_cow_faults;
extern uint32_t g_demand_faults;
extern uint32_t g_pt_pages_alloc;
extern uint32_t g_perf_syscalls;
extern uint32_t g_perf_irq_waits;
extern uint32_t g_perf_irq_timeouts;
extern uint32_t g_perf_irq_hits;
extern uint32_t g_stack_grows;
extern uint32_t g_service_queue_max;
extern TaskTable g_tasks;
extern kern::TaskSet g_timed;
extern kern::TaskSet g_woken;
extern kern::TaskSet g_to_place;
extern bool g_place_due;
extern kern::TaskSet g_unreclaimed;
extern kern::TaskSet g_in_state[5];
extern kern::TaskSet g_ready[kSchedLevels];
extern uint64_t g_ready_levels;
extern WaitList* g_waits;
extern uint32_t g_wait_mask;
extern kern::Table<PollWait> g_poll_waits;
extern uint32_t g_poll_waits_free;
extern kern::Table<Namespace> g_namespaces;
extern size_t g_bind_limit;
extern PerCpu g_boot_per_cpu;
extern PerCpu* g_per_cpu;
extern uint32_t g_cpu_limit;
extern uint32_t g_online_cpu_count;
extern kern::CpuSet g_idle_cpus;
extern kern::CpuSet g_scratch_cpus;
extern uint32_t g_tlb_shootdowns;
extern kern::Vec<PcSample> g_pc_ring;
extern uint32_t g_pc_pos;
extern uint32_t g_pc_users;
extern bool g_pc_on;
extern ServiceTable g_services;
extern uint64_t g_ready_services;
extern kern::Table<Pipe> g_pipes;
extern size_t g_pipe_free_from;
extern size_t g_pipe_pages;
extern size_t g_pipe_page_limit;
extern size_t g_task_count;
extern bool g_seen_client_task;
extern uint32_t g_next_task_id;
extern uint32_t g_id_round;
extern uint32_t* g_id_heads;
extern uint32_t g_id_mask;
extern uint32_t g_context_switches;
extern uint32_t g_next_req_id;
extern ReqSender* g_req_senders;
extern uint32_t g_req_sender_mask;
extern uint32_t g_ipc_replies;
extern size_t g_handoff_target;
extern kern::Vec<LostOpen> g_lost_opens;
template <typename T, size_t N> constexpr size_t countof(const T (&)[N]) { return N; }

// Virtual machines of the HAL (kern lock held)
struct VcpuObject {
    hal::Vcpu* hal;
    bool running;     // a task is in kVmRun
    bool kicked;
    uint32_t cpu;     // + 1, that is in vcpu_run without the kernel lock; it clears this without the lock too
    uint32_t entries; // of such a CPU
    uint32_t resumer; // slot + 1 of the task whose kVmRun the kernel holds or repeats (VMs with an interrupt controller)
    uint64_t limit_at; // of that kVmRun: the time of its limit_us, 0 for none
};
struct VmLazyRange { // memory of a kShmLazy object in a guest
    uint64_t gpa;
    size_t first, pages; // of the object
    uint32_t shm_id;
    bool writable;
};
constexpr size_t kMaxVmPciBdfs = 16u;
struct VmObject {
    uint32_t refs;                // descriptors, and the tasks that run its vCPUs
    hal::Vm* hal;
    uint32_t vcpu_count;
    bool has_pci;                 // a PCI device is attached through the IOMMU
    bool irqchip;                 // the HAL has its interrupt controller
    uint8_t pci_bdf_count;
    uint16_t pci_bdfs[kMaxVmPciBdfs];
    kern::Table<VcpuObject> vcpus;
    kern::Vec<uint32_t> shms;     // memory mapped into the guest
    kern::Vec<VmLazyRange> lazy;
};
extern kern::Table<VmObject> g_vms; // the first is not used
void vm_release(uint32_t vm_id);
bool vm_unmap_shm(uint32_t shm_id, size_t first, size_t pages);
uint32_t vm_shm_refs(uint32_t shm_id);
void limit_timer(uint64_t at);
extern IdleChoice* g_idle_choices;
extern IdleUse* g_idle_use;
extern uint32_t g_idle_count;
extern uint32_t g_idle_limit;
extern kern::Table<DebugTarget> g_debug_targets;
extern uint32_t g_service_epoch;
extern kern::Table<DmaKeep> g_dma_keeps;
extern kern::Vec<DevMapping> g_dev_maps;
extern kern::SpinLock g_dev_map_lock;
extern kern::SpinLock g_cpu_reg_lock;
extern kern::Vec<abi::PciIrqRoute> g_pci_routes;
extern uint8_t g_debug_buf[kern::Pmm::kPageSize];
extern uint8_t g_fork_page_buf[kern::Pmm::kPageSize];
extern FaultDetail* g_fault_detail;
extern const hal::KernelCallbacks g_callbacks;

// Cross-module kernel functions
void vdso_update_fixed();
void init_vdso_clock(const hal::BootInfo& boot);
bool map_vdso_page(hal::AspaceId aspace);
IrqClaim* irq_claim(uint64_t irq, uint32_t slot);
extern size_t g_klog_cap;
uint64_t klog_first();
size_t klog_copy(char* dst, uint64_t seq, size_t cap);
uint64_t klog_size();
size_t klog_read(char* dst, uint64_t off, size_t cap);
void kwrite_buf(const char* s, size_t len);
size_t kcons_take_locked(char* dst, size_t cap);
void kcons_release(int32_t owner_id);
void kcons_reclaim();
[[gnu::format(printf, 1, 2)]] void kwrite(const char* fmt, ...);
bool str_eq(const char* a, size_t a_len, const char* b);
bool str_starts_with(const char* s, size_t s_len, const char* prefix);
bool pci_responds(const PciDevice& d);
bool alloc_msi(hal::MsiRoute* out);
void msi_set_masked(IrqLine& line, bool masked);
void msi_record(const PciDevice& d, uint32_t irq, MsiMask kind, uint16_t reg, volatile uint32_t* msix_ctrl);
bool pci_configure_msi(PciDevice& d);
void pci_release_usb_msi(PciDevice& d, Task& owner);
bool pci_range_busy(void* ctx, uint32_t bar, uint64_t base, uint64_t size);
void fmt_size(kern::String& out, uint64_t bytes);
void pci_log_links();
void pci_resize_bars();
uint32_t pci_decode_bits(const PciDevice& d);
bool pci_is_bridge(const PciDevice& d);
void pci_stop_dma(PciDevice& d);
#if defined(__x86_64__) || defined(__aarch64__)
bool kexec_dma_ready();
#endif
uint32_t pci_command_for_driver(const PciDevice& d, uint32_t cmd);
int32_t pci_start_dma(PciDevice& d);
void pci_enable_bridges(const PciDevice& d);
void pci_log_bridge(const PciDevice& d);
void pci_log_write(void*, const kern::pci::CfgChange& c);
void pci_log_assign(void*, const kern::pci::AssignResult& r);
void pci_assign_bars();
void pci_log_host();
void pci_log_devices();
void enumerate_pci_bus();
int32_t pci_scan_usb();
void enumerate_device_tree();
uint32_t cap_mint_obj(uint32_t issuer_pid, uint64_t tag, uint32_t rights);
void cap_retain(uint32_t cap_id);
void cap_release(uint32_t cap_id);
bool is_pipe(const FdEntry& fd);
OpenFile* open_file(FdEntry& fd);
bool retain_open(FdEntry& fd);
bool release_open(const FdEntry& fd);
bool service_is_streaming(const ServiceEndpoint& svc);
const kern::TaskSet& tasks_in(TaskState s);
WaitList& wait_list(WaitOn kind, uint64_t id);
bool add_poll_wait(Task& t, uint32_t& head, uint16_t events);
void end_poll_waits(Task& t);
void wake_pollers(uint32_t& head, uint16_t events);
Task& process_of(Task* t);
const Task& process_of(const Task* t);
void note_task_deadline(Task& t, uint64_t at);
void join_process(Task& thread, Task& leader);
void leave_process(Task& thread);
void free_bind(PathBind& b);
void drop_ns(Task& t);
void share_ns(Task& dst, const Task* src);
bool add_bind(Namespace& ns, const char* alias, size_t alias_len, const char* target, size_t target_len);
bool copy_binds(Namespace& dst, const Namespace& src);
Namespace* own_ns(Task& t);
bool inherit_settings(Task& t, const Task* parent);
void release_task_strings(Task& t);
size_t user_stack_reserve();
hal::VirtAddr user_stack_low();
hal::VirtAddr user_mmap_limit();
size_t arg_max_bytes();
const kern::CpuSet& affinity(const Task& t);
kern::CpuSet& affinity(Task& t);
void inherit_affinity(Task& t, const Task* parent);
hal::Word pc_caller(hal::Word fp);
bool map_filled_page(hal::AspaceId aspace, hal::VirtAddr va, hal::PhysAddr pa, uint32_t flags);
void tlb_shootdown_broadcast(uint32_t aspace);
void tlb_shootdown_all();
void cache_wb_other_cpus();
ServiceEndpoint* service_of(const FdEntry& fd);
int32_t controlling_tty(Task& process, uint64_t fd, ControllingTty& out);
int32_t no_service(const FdEntry& fd);
void service_drained(size_t idx);
Pipe* active_pipe(uint32_t idx);
size_t free_task_slot();
void set_task_id(Task& t, uint32_t id);
uint32_t new_task_id();
bool copy_from_user(void* dst, hal::VirtAddr src, size_t len);
bool copy_to_user(hal::VirtAddr dst, const void* src, size_t len);
bool core_idle(uint32_t c);
uint32_t pick_idle_cpu(const Task& t, bool whole_core_only = false);
void kick_cpu(uint32_t c);
void kick_idle_cpu_for(size_t task_idx);
void wake_cpu_for(const Task& t);
void place_ready_tasks();
bool smt_should_move(const Task& t, uint32_t cpu);
void kcons_kick_locked();
uint64_t load_deadline(const uint64_t& from);
void store_deadline(uint64_t& to, uint64_t at);
bool has_passed(uint64_t at);
bool deadline_due(const uint64_t& next = g_next_deadline);
uint64_t reply_deadline();
void await_reply(Task& t, bool limited = true);
bool waits_for_cpu(const Task& t);
bool idle_cpu_has_work(hal::CpuId cpu);
bool any_pending_service_msgs();
void wake_service_waiters(uint32_t svc_idx);
uint32_t new_req_id();
bool finish_request(size_t i, uint32_t req_id, int32_t reply_status, uint32_t caller_owner, uint32_t pass_cap = 0, uint32_t stat_high = 0, const abi::Sqe* reply = nullptr);
Task* waiting_client(uint32_t req_id, uint32_t owner);
void give_up_open(Task& t);
void close_lost_open(uint32_t req_id, int32_t reply_status, uint32_t caller_owner);
void wake_req_waiters(uint32_t req_id, int32_t reply_status, uint32_t caller_owner, uint32_t pass_cap = 0, uint32_t stat_high = 0, const abi::Sqe* reply = nullptr);
void wake_space_waiters(uint32_t svc_idx);
int32_t wait_service_space(Task* t, uint32_t svc_idx, abi::OpCode op, bool* should_resched);
void wake_pipe_waiters(uint32_t pipe_idx, uint8_t dir);
uint32_t pipe_create();
void pipe_free(uint32_t idx);
void close_pipe_end(uint32_t idx, bool writer);
void retain_pipe_fd(const FdEntry& fd);
void close_pipe_fd(const FdEntry& fd);
void wake_task_waiters(Task& exited);
Task* status_task(const FdEntry& fd);
bool is_over(const Task& t);
void wake_pipe_pollers(Pipe& p);
bool* pipe_nonblock(const FdEntry& fd);
bool nonblocking(const FdEntry& fd, const abi::Sqe& sqe);
uint32_t nonblock_flag(const ServiceEndpoint& svc, const FdEntry& fd, const abi::Sqe& sqe);
uint32_t append_flag(uint32_t open_flags);
bool any_client_alive();
bool any_server_runnable();
void advance_clock();
uint64_t time_after_ms(uint64_t ms);
uint64_t time_of_tick(uint64_t tick);
uint64_t timer_to_us(uint64_t t);
void timer_to_timespec(uint64_t t, uint64_t* out_sec, uint32_t* out_nsec);
uint64_t idle_time(const PerCpu& pc, uint64_t now);
void note_idle_since(PerCpu& pc, uint64_t at);
void set_timer(PerCpu& pc, uint64_t at);
bool take_alarm(uint32_t cpu);
void arm_timer(uint32_t cpu, uint64_t at);
void note_timer_deadline(uint64_t at);
void arm_sleep(Task& t, const abi::Sqe& sqe, uint64_t ms, bool lazy = false);
void note_sleep(Task& t);
uint32_t arm_next_tick(uint32_t cpu);
void start_ticks(uint32_t cpu);
void arm_idle_timer(uint32_t cpu);
bool deadline_covered();
uint64_t us_to_timer(uint32_t us);
void update_idle_states();
uint32_t choose_idle_state(const IdleUse* use, uint32_t states, uint64_t until_timer, uint32_t* deepest);
void count_idle(IdleUse* use, uint32_t states, uint32_t state, uint64_t slept);
void sleep_once(hal::CpuId cpu);
void wait_for_work(hal::CpuId cpu);
void shutdown_if_finished();
void reclaim_exited_tasks();
void forget_readiness(uint32_t svc_idx);
void interrupt_task(const Task& t);
void forget_waits(Task& t);
void free_position(uint32_t file);
void end_hold(const Task& t);
bool takes_signals(const Task& t);
void deliver_pending_signal(Task& t);
hal::VirtAddr task_pc(const Task& t);
bool off_all_cpus(Task& p);
Task* debug_pending(Task& p);
void wake_debugger(uint32_t pid);
void debug_stop(Task& p);
bool debug_report(Task& t, abi::DebugEventKind kind, uint32_t code, hal::VirtAddr addr);
void set_step(Task& t, bool on);
void debug_resume(Task& t, bool step);
bool debug_add(uint32_t debugger, Task& p);
void debug_drop(DebugTarget& d);
void debug_drop_all(uint32_t debugger);
void debug_exited(Task& p);
bool waits_for_debugged(const Task& t);
uint64_t working_deadline(const Task& t, uint64_t now);
void finish_exit(Task& p);
void end_thread(Task& t);
void stop_thread(Task& t);
bool begin_exit(Task& p, uint32_t code, uint32_t sig = 0);
void task_left_cpu(Task& t);
bool makes_way(const Task& t);
size_t pick_ready(hal::CpuId cpu, size_t old_idx, bool expired, bool leave);
void note_wait(Task& t);
void hold_ready_task(Task& waker, PerCpu& pc, hal::CpuId cpu);
void release_held(PerCpu& pc);
bool held_too_long(PerCpu& pc);
bool any_rt_ready_for(hal::CpuId cpu);
void clock_work(bool busy = false);
void schedule_next();
int32_t alloc_fd(Task* t, FdKind kind, uint32_t service_idx, uint32_t flags, uint32_t server_fid = 0, uint32_t epoch = 0);
int32_t copy_path_arg(kern::ByteBuf& out, uint64_t addr, uint64_t len);
bool awaits_server(const ServiceEndpoint& s, size_t idx);
int32_t handle_serve(Task* t, const abi::Sqe& sqe);
int32_t handle_bind(Task* t, const abi::Sqe& sqe);
bool resolve_srv_target(const char* srv_path, size_t srv_len, const char** target_out, size_t* target_len_out);
int32_t handle_mount(Task* t, const abi::Sqe& sqe);
int32_t handle_unmount(Task* t, const abi::Sqe& sqe);
int32_t handle_unshare(Task* t);
bool prefix_matches(const char* path, size_t path_len, const char* prefix, size_t prefix_len);
uint32_t alloc_path_shm(const ServiceEndpoint& svc, const char* p1, size_t len1,
                        const char* p2 = nullptr, size_t len2 = 0);
int32_t copy_user_path(hal::VirtAddr uaddr, uint32_t ulen, kern::String& out);
int32_t call_path(Task* t, uint64_t addr, uint64_t len, kern::String& out, uint32_t which = 0);
bool apply_binds(Task* t, kern::String& path);
bool takes_path(uint8_t op);
bool take_link(Task& t, uint8_t op, const abi::Sqe* reply);
int32_t follow_link(Task* t, const abi::Sqe& sqe);
void restart_links(Task& t);
bool fill_ipc_path(Task* t, const ServiceEndpoint& svc, abi::IpcMsg& msg,
                   const char* sub, size_t sub_len);
bool fill_ipc_rename_paths(Task* t, const ServiceEndpoint& svc, abi::IpcMsg& msg,
                           const char* ssub, size_t sslen,
                           const char* dsub, size_t dslen);
bool resolve_cwd_path(const Task* t, const char* raw, size_t raw_len, kern::String& out);
int32_t forward_open(Task* t, uint32_t svc_idx, const char* sub, size_t sub_len, const abi::Sqe& sqe,
                     bool* should_resched, const ControllingTty* tty = nullptr);
// A file of the kernel (kernfs.cc) or one that a server registered: kind, fid and service are those of its descriptors.
struct BuiltinEntry {
    FdKind kind = FdKind::kNone;
    uint32_t fid = 0;
    uint32_t service = 0;
    uint32_t mode = 0; // type and permissions like st_mode
    uint32_t uid = 0, gid = 0;
    bool is_dir() const { return (mode & 0170000u) == 0040000u; }
};
int32_t find_kernel_path(const char* path, size_t len, BuiltinEntry& out);
int32_t exact_service(const char* path, size_t len); // the server that registered this path as a file, or -1
BuiltinEntry service_entry(uint32_t i);
int32_t open_kernel_path(Task* t, const abi::Sqe& sqe, const char* path, size_t len);
// kStat, kFileControl, kMkdir and kUnlink for a path of the kernel, or of the file that server svc >= 0 registered
int32_t kernel_path_op(Task* t, const abi::Sqe& sqe, abi::OpCode op, const char* path, size_t len, int32_t svc);
int32_t kernel_fd_op(Task* t, const abi::Sqe& sqe, abi::OpCode op, const FdEntry& fd); // kStat and kFileControl
// Attributes for kFileControl from the status of a kStat that a server of devices below its path replied
int32_t device_server_reply(Task* t, const abi::Sqe& sqe, uint32_t svc, int32_t st, const char* path, size_t len);
void list_kernel_dir(const FdEntry& fd, kern::String& out);
void format_dev_bus_attr(uint32_t bus, uint32_t idx, uint32_t aid, kern::String& out);
bool in_group(Task& t, uint32_t gid);
int32_t prefix_service(const char* resolved, size_t resolved_len);
bool is_kernel_mount_path(const char* p, size_t len);
void prefix_subpath(const char* path, size_t plen, size_t best_len, const char*& sub, size_t& sub_len);
int32_t handle_open(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_groups(Task* t, const abi::Sqe& sqe);
int32_t handle_set_uid(Task* t, const abi::Sqe& sqe);
uint32_t masked_mode(const Task* t, uint32_t flags, abi::OpCode op);
bool may_open_service(Task& t, const ServiceEndpoint& svc, uint32_t flags);
int32_t put_synthetic_stat(const abi::Sqe& sqe, const abi::StatInfo& info);
int32_t send_meta_op(Task* t, uint32_t svc_idx, abi::OpCode op, uint32_t op_flags, const char* sub, size_t sub_len, uint32_t fid,
                     bool* should_resched, uint32_t payload = 0);
int32_t stat_open_file(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_prefix_meta_op(Task* t, const abi::Sqe& sqe, abi::OpCode op, bool* should_resched);
int32_t handle_unlink(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_rename(Task* t, const abi::Sqe& sqe, bool* should_resched);
ShmObject* shm_obj_locked(uint32_t shm_id);
size_t dma_kept_pages(const DmaKeep& k);
void log_dma_kept(const PciDevice& d, const DmaKeep& k, const char* what);
void dma_forget(PciDevice& d);
DmaKeep* dma_keep_of(uint32_t pid);
int32_t set_dma_keep(const Task& t, const abi::Sqe& sqe);
bool shm_can_access_locked(uint32_t task_slot, uint32_t shm_id);
hal::PhysAddr shm_page_pa(uint32_t shm_id, size_t page);
hal::PhysAddr shm_fill(uint32_t shm_id, size_t page);
constexpr size_t kShmBlock = (2u << 20) / kern::Pmm::kPageSize; // pages of a lazy object that come together if possible
hal::VirtAddr shm_user_va(Task* t, uint32_t sid);
bool shm_can_access(uint32_t task_slot, uint32_t shm_id);
void shm_grant(uint32_t task_slot, uint32_t shm_id);
void shm_grant_core1(uint32_t shm_id);
bool validate_shm_range(uint32_t shm_id, uint64_t offset, uint32_t len, uint64_t* out_cap = nullptr);
void shm_write_bytes(uint32_t shm_id, uint64_t offset, const void* src, size_t len);
int32_t emit_read_span(const abi::Sqe& sqe, const void* data, size_t rem, bool nul_terminate_shm = true);
size_t resident_pages(const Task& p);
int32_t emit_read_result(const abi::Sqe& sqe, const void* data, size_t data_len, bool nul_terminate_shm = true);
bool write_payload(Task* t, const abi::Sqe& sqe, char* buf, size_t cap, size_t& n);
int32_t handle_write(Task* t, const abi::Sqe& sqe, bool* should_resched);
void perf_pc_table(kern::String& out, uint32_t n, bool with_caller, uint32_t top);
void perf_pc_report(kern::String& out);
int32_t handle_read(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_terminal(Task* t, const abi::Sqe& sqe, bool* should_resched);
void queue_note(ServiceEndpoint& svc, const ServiceNote& n);
bool send_note(uint32_t svc_idx, const ServiceNote& n);
void notify_service_close(Task& t, size_t fd_idx);
void close_entry(Task& t, size_t fd_idx);
int32_t handle_close(Task* t, const abi::Sqe& sqe);
void set_close_on_exec(FdEntry& fd, uint32_t open_flags);
void close_marked(Task& t);
int32_t handle_dup2(Task* t, const abi::Sqe& sqe);
uint16_t pipe_events(const FdEntry& fd);
Readiness* file_readiness(const Task* t, FdEntry& fd, bool* no_memory);
int32_t look_at_fds(Task* t, const abi::Sqe& sqe, uint64_t* answer_by);
int32_t handle_poll(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_ready(Task* t, const abi::Sqe& sqe);
bool is_terminal(const FdEntry& fd);
int32_t handle_file_status(Task* t, const abi::Sqe& sqe);
bool can_hold_position(const FdEntry& fd);
int32_t handle_file_position(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t open_fd_pair(Task* t, const abi::Sqe& sqe, FdEntry a, FdEntry b);
int32_t handle_pipe(Task* t, const abi::Sqe& sqe);
int32_t handle_socketpair(Task* t, const abi::Sqe& sqe);
int32_t dequeue_ipc_msg(uint32_t endpoint, hal::VirtAddr dst);
bool irq_open(uint32_t irq);
void irq_unmask_if_serviced(uint32_t irq);
uint64_t irq_release_held();
bool irq_consume(uint32_t irq, uint32_t slot);
bool irq_consume_any(uint32_t slot);
void irq_unmask_owned(uint32_t slot);
bool futex_key(Task* t, uint64_t addr, FutexKey* key);
uint64_t futex_id(const Task& t, const FutexKey& key);
int32_t handle_ipc_recv(Task* t, const abi::Sqe& sqe);
int32_t handle_ipc_reply(Task* t, const abi::Sqe& sqe);
bool task_has_more_ipc(uint32_t owner_slot);
int32_t handle_cap(Task* t, const abi::Sqe& sqe);
int32_t handle_vm(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t dev_map_mmio_range(Task* t, hal::VirtAddr va, hal::PhysAddr pa,
                           size_t num_pages, bool* out_newly_mapped = nullptr);
void dev_maps_forget(hal::AspaceId aspace);
bool dev_va_overlaps(hal::AspaceId aspace, hal::VirtAddr va, uint64_t bytes, hal::VirtAddr* next);
int32_t dev_map_alloc(Task* t, hal::PhysAddr pa, uint64_t bytes, uint32_t attr, hal::VirtAddr* out_va,
                      hal::VirtAddr required_va = 0);
void pci_map_bar(Task* t, const PciDevice& d, uint32_t n, bool wc, abi::PciBar& out);
int32_t hw_reg_status(int32_t rc);
// kernel: the HAL's kernel-only registers (cpu_reg_kernel), never set for user requests
int32_t cpu_reg_on(hal::CpuId cpu, uint32_t reg, uint64_t* val, bool write = false, hal::PmuOp pmu = hal::PmuOp::kNone,
                   bool kernel = false);
int32_t handle_affinity(Task* t, Task& target, const abi::Sqe& sqe, bool* should_resched);
const abi::PciIrqRoute* pci_irq_route(const PciDevice& dev);
bool pci_has_intx_status(const PciDevice& d);
bool irq_claimed(uint32_t irq);
bool pci_driven_by(const PciDevice& d, uint32_t slot);
bool pci_irq_claimed(const PciDevice& d);
int32_t set_pci_routes(const abi::Sqe& sqe);
uint32_t platform_cap(uint32_t kind);
bool open_boot_fdt(hal::fdt::FdtView& fdt);
int32_t scanout_frame(Task* t, const abi::Sqe& sqe);
int32_t dt_prop_op(Task* t, const abi::Sqe& sqe);
int32_t handle_dev_map(Task* t, const abi::Sqe& sqe);
bool task_owns_pci_dev(uint32_t tid, uint32_t match_irq = 0);
bool full_port_io(const Task* t);
void pci_io_bars(PciDevice& d, uint32_t pid, bool allow);
bool pci_io_side_reg(const PciDevice& d, uint16_t reg);
int32_t pci_smbus_pm(const PciDevice& d, const Task& t, uint32_t reg, uint8_t value, uint8_t mask);
bool va_range_conflict(const Task& m, hal::VirtAddr va, hal::VirtAddr bytes, hal::VirtAddr* next);
bool task_va_range_busy(const Task* t, hal::VirtAddr start_va, size_t num_pages);
hal::PhysAddr dma_alloc_pages(size_t num_pages, uint64_t limit, kern::PageUse use);
hal::PhysAddr dma_alloc_page(uint64_t limit, size_t& from, kern::PageUse use);
int32_t dma_pin_shm(Task* t, const abi::Sqe& sqe);
bool may_take(const Task* t, size_t pages);
int32_t handle_dma_alloc(Task* t, const abi::Sqe& sqe);
void shm_free_if_unreferenced(size_t idx);
uint32_t shm_alloc(size_t npages, uint32_t owner, const SlotList& allow, bool dma = false, uint64_t limit = 0, bool lazy = false,
                   size_t group = 1);
uint32_t alloc_path_shm(const ServiceEndpoint& svc, const char* p1, size_t len1,
                        const char* p2, size_t len2);
void shm_unref(uint32_t shm_id, uint32_t n);
void shm_give_up(uint32_t shm_id, uint32_t pid);
bool shm_given_up(uint32_t shm_id);
void release_pending_path_shm(Task* t);
int32_t handle_shm_create(Task* t, const abi::Sqe& sqe);
void invalidate_pinned_rings(Task& leader, hal::VirtAddr start, hal::VirtAddr end);
int32_t handle_shm_map(Task* t, const abi::Sqe& sqe);
int32_t handle_shm_unmap(Task* t, const abi::Sqe& sqe);
int32_t handle_shm_cache(Task* t, const abi::Sqe& sqe);
void release_task_shm(Task& t, DmaKeep* keep = nullptr);
bool spawn_elf_task(const hal::BootInfo& boot, uint32_t id, const char* mod_name,
                    uint32_t caps, bool is_server, hal::Word entry_arg = 0,
                    const Task* parent = nullptr, const StrBlock* args = nullptr);
Task* find_task_by_id(uint32_t tid);
void close_task_fds(Task& t);
bool stop_other_threads(Task& p, Task& t);
void free_task_vmas(Task& t, hal::AspaceId aspace);
hal::VirtAddr default_mmap_base();
void release_pci_bindings(uint32_t pid);
int32_t agp_gart_op(Task* t, const abi::Sqe& sqe);
void agp_gart_unbound(const PciDevice& d);
bool agp_aperture_closed(uint32_t pid, uint64_t pa, uint64_t bytes);
#if defined(__x86_64__) || defined(__aarch64__)
int32_t handle_kexec(Task* t, const abi::Sqe& sqe);
#endif
void release_task_resources(Task& child);
void reap_task(Task& child);
size_t startup_frame_bytes(const StrBlock& argv, const StrBlock& envp);
bool pack_args(kern::ByteBuf& dst, const StrBlock& blk);
int32_t copy_spawn_args(const abi::Sqe& sqe, bool packed, const kern::ByteBuf* env, kern::ByteBuf& out);
int32_t build_user_stack(hal::AspaceId aspace, kern::PageArray& pages, const StrBlock& args,
                         const char* argv0, const StrBlock& envp,
                         hal::VirtAddr* sp_out, hal::VirtAddr* lazy_end,
                         const abi::DynStartInfo* dyn_info = nullptr,
                         hal::VirtAddr* dyn_info_va_out = nullptr);
bool load_elf_with_interp(const hal::BootInfo& boot, hal::AspaceId aspace,
                          const uint8_t* elf_data, size_t elf_size,
                          hal::VirtAddr pie_bias, kern::ElfLoadResult* out,
                          abi::DynStartInfo* dyn_out, bool* has_dyn_out);
Vma lazy_anon_vma(hal::VirtAddr start, hal::VirtAddr end);
bool init_task_vm(Task& t, hal::VirtAddr bss_start, hal::VirtAddr bss_end, hal::VirtAddr max_vaddr,
                  hal::VirtAddr stack_lazy_end);
bool spawn_elf_bytes(const hal::BootInfo& boot, uint32_t task_id, const char* name,
                     const uint8_t* elf_data, size_t elf_size, uint32_t caps,
                     bool is_server, hal::Word entry_arg, const Task* parent,
                     const StrBlock& args);
int32_t handle_spawn(Task* caller, const abi::Sqe& sqe);
void end_service(size_t i);
int32_t handle_unserve(Task* t, const abi::Sqe& sqe);
void cleanup_task_services(uint32_t owner_idx, bool remote_only);
void log_process(const char* what, uint32_t number, const Task& p);
int32_t handle_kill(Task* caller, const abi::Sqe& sqe);
hal::VirtAddr call_sp(hal::VirtAddr top);
hal::VirtAddr own_signal_stack(const Task& t);
void deliver_signal(size_t task_idx, uint32_t sig);
void leave_signal(Task& t);
int32_t handle_signal(Task* caller, const abi::Sqe& sqe, bool* should_resched);
bool read_aspace(hal::AspaceId aspace, hal::VirtAddr va, size_t len);
bool debug_page(Task& p, hal::VirtAddr va, bool write, hal::PhysAddr* pa);
int32_t debug_copy(Task& p, const abi::Sqe& sqe, bool write);
int32_t debug_attach(Task* t, Task& p);
int32_t debug_wait(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t debug_info(Task& p, const abi::Sqe& sqe);
int32_t debug_regs(const Task& th, const abi::Sqe& sqe);
int32_t debug_set_reg(Task& th, uint32_t idx, uint64_t value);
void debug_resume_others(Task& p, const Task& t);
int32_t handle_debug(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_chdir(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_sleep(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_sleep_abs(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_wait(Task* t, const abi::Sqe& sqe, bool* should_resched);
bool vma_range_overlaps(const Task* t, hal::VirtAddr start, hal::VirtAddr end);
bool find_free_va_range(const Task* t, hal::VirtAddr start_va, size_t reserve_bytes,
                        hal::VirtAddr guard_limit, hal::VirtAddr* out_va);
int32_t install_file_pages(Task& client, const abi::Sqe& reply);
void file_pages_released(const Vma& v);
int32_t handle_map(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_unmap(Task* t, const abi::Sqe& sqe);
int32_t handle_protect(Task* t, const abi::Sqe& sqe);
int32_t handle_remap(Task* t, const abi::Sqe& sqe);
int32_t handle_advise(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_thread_spawn(Task* parent, const abi::Sqe& sqe);
int32_t handle_futex_wait(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t handle_futex_wake(Task* t, const abi::Sqe& sqe);
int32_t handle_thread_exit(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t fork_failed(const char* what, const Task& p);
int32_t handle_fork(Task* caller, hal::VirtAddr ring_user_addr, Task** forked_child_out);
int32_t handle_exec(Task* t, const abi::Sqe& sqe, hal::Word* entry_arg_out);
void log_driver_without_dma(uint32_t pid, hal::IrqId irq);
int32_t handle_irq_claim(Task* t, const abi::Sqe& sqe);
int32_t handle_irq_poll(Task* t, const abi::Sqe& sqe);
int32_t handle_irq_wait(Task* t, const abi::Sqe& sqe, bool* should_resched);
int32_t dispatch_sqe(Task* t, const abi::Sqe& sqe, bool* should_resched);
abi::IoRing* resolve_pinned_ring(Task* t, hal::VirtAddr ring_user_addr);
int32_t dispatch_linked_sqe(Task* t, const abi::Sqe& sqe, bool* should_resched, bool* retry_in_place);
bool starts_ipc_batch(const abi::Sqe& sqe);
bool try_linked_ipc_batch(Task* t, const abi::Sqe* sqes, uint32_t avail,
                          uint32_t* out_n, int32_t* out_res,
                          bool* should_resched, bool* retry_in_place);
int32_t read_ring_batch(hal::VirtAddr addr, abi::IoRing& ring, uint32_t& pending);
bool write_ring_batch(hal::VirtAddr addr, const abi::IoRing& ring, uint32_t processed);
intptr_t handle_ring_enter(hal::VirtAddr ring_user_addr);
void expire_deadlines(bool busy);
void log_clock_source();
void sample_load();
bool load_sample_due();
void clock_work(bool busy);
void on_timer_tick();
intptr_t on_syscall(hal::Word num, hal::Word arg0, hal::Word /*arg1*/, hal::Word /*arg2*/);
PageFault fault_user_page(Task* t, hal::VirtAddr page_va, bool for_write, bool can_wait = true);
constexpr uint32_t kExitNoMemory = 128u + abi::kSigKill;
bool fault_was_raced(Task* t, hal::VirtAddr page_va);
bool fault_user_range(Task* t, hal::VirtAddr va, size_t len, bool for_write);
int32_t handle_swap(Task* t, const abi::Sqe& sqe, bool* should_resched);
bool swap_begin_fault_in(Task* t, hal::VirtAddr page_va);
bool swap_wait_reclaim(Task* t);
bool swap_await_operands(Task* t, hal::VirtAddr ring, abi::Sqe& sqe);
bool swap_copy_missed(Task* t, hal::VirtAddr page_va, PageFault why);
bool swap_repeat_call(Task* t, int32_t& result);
void swap_leave_call();
bool swap_wait_for_memory(Task* t);
bool swap_should_throttle(const Task* t);
bool swap_handle_reply(uint32_t req_id, int32_t status, uint32_t caller_owner);
void swap_on_service_close(uint32_t svc_idx);
bool swap_try_reclaim_one();
void swap_maybe_reclaim();
void swap_slot_retain(uint32_t slot);
void swap_slot_release(uint32_t slot);
void swap_drop_range(Task& p, hal::VirtAddr start_va, hal::VirtAddr end_va);
void swap_drop_all(Task& p);
bool swap_remap_range(Task& p, hal::VirtAddr old_va, hal::VirtAddr new_va, size_t old_bytes, size_t new_bytes);
bool swap_clone_vmas(Task& parent, Task& child);
bool swap_has_pending_io();
size_t swap_free_slots();
void swap_format_swaps(kern::String& out);
void swap_format_meminfo(kern::String& out);
bool on_debug_trap(hal::DebugTrap kind);
void on_user_fault(hal::Word cause, hal::VirtAddr pc, hal::VirtAddr fault_addr);
void on_ipi(hal::CpuId cpu_id);
void secondary_kernel_main(hal::CpuId cpu_id);
void init_per_cpu(uint32_t cpus);
void grow_klog(uint64_t ram, uint32_t cpus);
void init_limits(uint32_t cpus);
void link_smt_siblings();
void start_secondary_cpus(const hal::HalOps& ops, const hal::BootInfo& boot);
bool irq_without_source(uint32_t irq);
void irq_look_for_stray(uint32_t irq, IrqLine& line);
void msi_check_storm(uint32_t irq, IrqLine& line);
void msi_log_storm(uint32_t irq, IrqLine& line);
bool irq_wake_claims(uint32_t irq, hal::CpuId cpu);
void on_irq(hal::IrqId irq);
void random_event(uint32_t source);
bool random_seeded(); // takes no lock
bool random_ready();
void random_bytes(uint8_t* out, size_t n);
hal::PhysAddr pmm_alloc_pt_page();
void pmm_free_pt_page(hal::PhysAddr pa);
const hal::BootModule* find_module(const hal::BootInfo& boot, const char* name);
bool spawn_elf_task(const hal::BootInfo& boot, uint32_t id, const char* mod_name,
                    uint32_t caps, bool is_server, hal::Word entry_arg,
                    const Task* parent, const StrBlock* args);

// Shared inline and template helpers

// Calls fn for each waiting task until it returns false; fn may wake the task it gets, but no other.
template <typename Fn>
void for_waiters(WaitOn kind, uint64_t id, Fn fn) {
    for (uint32_t at = wait_list(kind, id).first; at != 0;) {
        Task& t = g_tasks[at - 1u];
        at = t.wait_next;
        if (t.wait_kind == kind && t.wait_id == id && !fn(t)) return;
    }
}

// Calls fn for the threads of a process apart from its leader; fn may end the one it gets.
template <typename Fn>
void for_threads(Task& leader, Fn fn) {
    for (uint32_t at = leader.thread_first; at != 0;) {
        Task& t = g_tasks[at - 1u];
        at = t.thread_next;
        fn(t);
    }
}

// Emits a set as one hexadecimal number, CPU 0 in the lowest bit.
template <typename Put>
void cpuset_hex(const kern::CpuSet& set, Put put) {
    put('0'), put('x');
    bool started = false;
    for (size_t i = (g_cpu_limit + 31u) / 32u; i-- > 0;) {
        for (int shift = 28; shift >= 0; shift -= 4) {
            const uint32_t d = (set.bits32(i) >> shift) & 0xFu;
            if (d == 0 && !started && (i != 0 || shift != 0)) continue;
            started = true;
            put("0123456789abcdef"[d]);
        }
    }
}

inline hal::CpuId current_cpu() {
    if (!g_hal || !g_hal->cpu_id) return 0u;
    const hal::CpuId id = g_hal->cpu_id();
    return (id < g_cpu_limit) ? id : 0u;
}

// Answers requests of other CPUs; lock-free like the register read below.
inline void service_mailbox(hal::CpuId cpu_id) {
    if (g_hal->reboot_poll) g_hal->reboot_poll();
    PerCpu& pc = g_per_cpu[cpu_id];
    InterCoreMsg msg{};
    while (pc.to_cpu.pop(msg)) {
        if (msg.kind == 1) { // kPing
            pc.reply_val = msg.payload + 1u;
        } else if (msg.kind == 3) { // kRemoteRead
            pc.reply_val = __atomic_add_fetch(&g_core1_remote_reads, 1u, __ATOMIC_RELAXED);
        } else {
            continue;
        }
        __atomic_store_n(&pc.reply_seq, pc.reply_seq + 1u, __ATOMIC_RELEASE);
    }
}

// Only the target CPU changes its counters, including when the requesting CPU times out.
inline int32_t pmu_local(PerCpu& pc, hal::PmuOp op) {
    const int32_t rc = g_hal->pmu(op, pc.pmu);
    __atomic_store_n(&pc.pmu_active, pc.pmu.mask != 0, __ATOMIC_RELEASE);
    return rc;
}

// Answers a pending cross-CPU register read; lock-free, safe from IPI and lock-spin context.
inline void service_cpu_reg_request(hal::CpuId cpu_id) {
    PerCpu& pc = g_per_cpu[cpu_id];
    const uint32_t req = __atomic_load_n(&pc.reg_req_seq, __ATOMIC_ACQUIRE);
    if (req == __atomic_load_n(&pc.reg_ack_seq, __ATOMIC_RELAXED)) return;
    uint64_t v = pc.reg_val;
    if (pc.pmu_op != hal::PmuOp::kNone) pc.reg_rc = pmu_local(pc, pc.pmu_op);
    else if (pc.reg_kernel) pc.reg_rc = g_hal->cpu_reg_kernel(pc.reg_num, &v, pc.reg_write);
    else pc.reg_rc = pc.reg_write ? g_hal->cpu_reg_write(pc.reg_num, v) : g_hal->cpu_reg_read(pc.reg_num, &v);
    pc.reg_val = v;
    __atomic_store_n(&pc.reg_ack_seq, req, __ATOMIC_RELEASE);
}

inline void service_pending_cache_wb(PerCpu& pc) {
    const uint32_t req = __atomic_load_n(&pc.cache_req, __ATOMIC_ACQUIRE);
    if (req == __atomic_load_n(&pc.cache_ack, __ATOMIC_RELAXED)) return;
    g_hal->cache_wb_cpu();
    __atomic_store_n(&pc.cache_ack, req, __ATOMIC_RELEASE);
}

// Also answers cache write-backs: every wait for another CPU services both
inline void service_pending_tlb_shootdown(hal::CpuId cpu_id) {
    PerCpu& pc = g_per_cpu[cpu_id];
    service_pending_cache_wb(pc);
    const uint32_t req = __atomic_load_n(&pc.tlb_req, __ATOMIC_ACQUIRE);
    if (req == __atomic_load_n(&pc.tlb_ack, __ATOMIC_RELAXED)) return;
    __atomic_fetch_add(&pc.tlb_flushes, 1u, __ATOMIC_RELAXED);
    const size_t cur_idx = __atomic_load_n(&pc.current_idx, __ATOMIC_ACQUIRE);
    g_hal->aspace_switch(0);
    const hal::AspaceId as = cur_idx < kNoTask ? __atomic_load_n(&g_tasks[cur_idx].aspace, __ATOMIC_ACQUIRE) : hal::kInvalidAspace;
    if (as != hal::kInvalidAspace) g_hal->aspace_switch(as); // loads a page directory either way
    else if (g_hal->tlb_flush_cpu) g_hal->tlb_flush_cpu();
    __atomic_store_n(&pc.tlb_ack, req, __ATOMIC_RELEASE);
}

inline void kern_lock_acquire() {
    const hal::CpuId cpu = current_cpu();
    g_kern_lock.lock_polling([cpu]() {
        service_pending_tlb_shootdown(cpu);
        service_cpu_reg_request(cpu);
        service_mailbox(cpu);
    }, &g_kern_lock_spins);
}

inline void kern_lock_release() {
    if (g_place_due) place_ready_tasks();
    g_kern_lock.unlock();
}

inline void klog_emit_unlocked_kern(const KlogBuf& buf) {
    if (__atomic_load_n(&g_smp_sched_ready, __ATOMIC_ACQUIRE) != 0u) {
        kern_lock_release();
        kwrite_buf(buf.data, buf.len);
        kern_lock_acquire();
    } else {
        kwrite_buf(buf.data, buf.len);
    }
    kcons_kick_locked();
}

[[gnu::format(printf, 1, 2)]] inline void klog_fmt_unlocked_kern(const char* pattern, ...) {
    KlogBuf log;
    va_list ap;
    va_start(ap, pattern);
    log.vfmt(pattern, ap);
    va_end(ap);
    klog_emit_unlocked_kern(log);
}

inline size_t& current_idx_ref() {
    return g_per_cpu[current_cpu()].current_idx;
}

// Slot of the running process, which owns services and shared memory.
inline size_t process_idx() {
    const size_t idx = current_idx_ref();
    return idx < kNoTask ? process_of(&g_tasks[idx]).slot : idx;
}

inline Task* current_task() {
    const size_t idx = g_per_cpu[current_cpu()].current_idx;
    return (idx < g_task_count) ? &g_tasks[idx] : nullptr;
}

inline bool same_package(uint32_t a, uint32_t b) { return g_per_cpu[a].topo.package == g_per_cpu[b].topo.package; }

inline bool outranks(const Task& a, const Task& b); // defined below with the slice helpers
uint32_t pinned_rt_cpu(const Task& t);
void update_rt_reservation(Task& t);
bool cpu_rt_reserved(uint32_t cpu);
bool has_unreserved_cpu(const Task& t);

inline bool task_eligible_for_cpu(size_t idx, hal::CpuId cpu) {
    if (idx >= g_task_count) return false;
    const Task& t = g_tasks[idx];
    if (!t.runnable()) return false;
    if (t.running_on_cpu != -1 && t.running_on_cpu != static_cast<int32_t>(cpu)) return false;
    if (t.held_by != 0 && t.held_by != cpu + 1u) return false;
    if (!affinity(t).test(cpu)) return false;
    if (kRtReserve && t.rt_prio == 0 && cpu_rt_reserved(cpu) && has_unreserved_cpu(t)) return false;
    return true;
}

inline uint8_t slice_for_nice(int8_t nice) {
    if (nice < 0) return 4u;
    if (nice == 0) return 2u;
    return 1u;
}

inline uint8_t slice_for(const Task& t) {
    if constexpr (!kRtClass) {
        return slice_for_nice(t.nice);
    } else {
        return t.rt_prio != 0 ? 255u : slice_for_nice(t.nice);
    }
}

// Effective priority: RT beats nice scheduling, higher RT priority wins, equal RT does not.
inline bool outranks(const Task& a, const Task& b) {
    if constexpr (!kRtClass) {
        return a.nice < b.nice;
    } else {
        if (a.rt_prio != 0 || b.rt_prio != 0) {
            if (a.rt_prio == 0) return false;
            if (b.rt_prio == 0) return true;
            return a.rt_prio > b.rt_prio;
        }
        return a.nice < b.nice;
    }
}

// Whether is(server) holds for the service that t waits for, or for one that this one waits for, and so on
template <class Is> bool any_awaited(const Task& t, Is&& is) {
    const Task* at = &t;
    for (size_t hops = 0; hops < g_task_count && at->state == TaskState::kBlocked; ++hops) {
        uint32_t owner = kNoTask;
        if (at->blocked_space_svc1 != 0) owner = g_services[at->blocked_space_svc1 - 1u].owner_task_idx;
        else if (at->blocked_req_id != 0 || at->batch_count != 0) owner = at->blocked_req_owner;
        if (owner >= g_task_count) return false;
        at = &g_tasks[owner];
        if (is(*at)) return true;
    }
    return false;
}

// The next task of g_woken after old_idx that may run on cpu and that ok() accepts.
template <class Ok>
size_t pick_woken(hal::CpuId cpu, size_t old_idx, Ok ok) {
    const uint32_t start = old_idx < g_task_count ? static_cast<uint32_t>(old_idx) + 1u : 0u;
    for (uint32_t i = g_woken.next(start); i != kern::TaskSet::kNone; i = g_woken.next(i + 1u)) {
        if (ok(g_tasks[i]) && task_eligible_for_cpu(i, cpu)) return i;
    }
    for (uint32_t i = g_woken.next(0); i < start; i = g_woken.next(i + 1u)) {
        if (ok(g_tasks[i]) && task_eligible_for_cpu(i, cpu)) return i;
    }
    return kNoTask;
}

// Fault report detail: saved user registers and the words at the user stack pointer, for
// symbolizing with llvm-addr2line. Lines are filled before teardown while the aspace is current.
struct FaultDetail {
    static constexpr uint32_t kStackWords = 16;
    static constexpr uint32_t kScanWords = 2048; // stack window searched for return addresses
    static constexpr uint32_t kTraceMax = 24;
    static constexpr uint32_t kLines = 14; // registers (<= ~45 per arch), stack words and trace, ~10 per line
    KlogBuf line[kLines];
    uint32_t n = 0;

    KlogBuf& open(const char* tag) {
        KlogBuf& b = line[n < kLines ? n++ : kLines - 1];
        b.puts(tag);
        return b;
    }
    KlogBuf& room(KlogBuf& b, const char* tag, size_t need) {
        if (b.len + need < sizeof(b.data)) return b;
        b.putc('\n');
        return n < kLines ? open(tag) : b;
    }
    void collect(const Task& t) {
        if (!g_hal->ctx_reg) return;
        hal::VirtAddr sp = 0;
        hal::CtxReg r{};
        KlogBuf* b = &open("[kern]   regs:");
        for (uint32_t i = 0; g_hal->ctx_reg(&t.ctx, i, r); ++i) {
            if (r.role == hal::RegRole::kSp) sp = r.value;
            b = &room(*b, "[kern]   regs:", 6 + 2 * sizeof(hal::Word) + 4);
            b->fmt(" %s=0x%llx", r.name, static_cast<unsigned long long>(r.value));
        }
        b->putc('\n');
        if (!sp) return;
        b = &open("[kern]   stack sp=");
        b->fmt("0x%llx:", static_cast<unsigned long long>(sp));
        for (uint32_t i = 0; i < kStackWords; ++i) {
            hal::Word w = 0;
            if (!g_hal->copy_from_user(&w, sp + i * sizeof(w), sizeof(w))) break; // only resident pages
            b = &room(*b, "[kern]   stack:", 2 * sizeof(hal::Word) + 4);
            b->fmt(" 0x%llx", static_cast<unsigned long long>(w));
        }
        b->putc('\n');
        // Words in the code span above sp are likely return addresses: an unwinder-free backtrace
        const Task& img = process_of(&t); // threads run their leader's image
        if (img.code_hi <= img.code_lo) return;
        b = &open("[kern]   trace (code ");
        b->fmt("0x%llx-0x%llx):", static_cast<unsigned long long>(img.code_lo),
               static_cast<unsigned long long>(img.code_hi));
        uint32_t found = 0;
        for (uint32_t i = 0; i < kScanWords && found < kTraceMax; ++i) {
            hal::Word w = 0;
            if (!g_hal->copy_from_user(&w, sp + i * sizeof(w), sizeof(w))) break;
            if (w < img.code_lo || w >= img.code_hi) continue;
            b = &room(*b, "[kern]   trace:", 2 * sizeof(hal::Word) + 4);
            b->fmt(" 0x%llx", static_cast<unsigned long long>(w));
            ++found;
        }
        b->putc('\n');
    }
    void reset() {
        for (uint32_t i = 0; i < n; ++i) line[i].len = 0;
        n = 0;
    }
};

// Zeroed kernel array that lives as long as the kernel.
template <typename T>
T* boot_array(size_t n) {
    const size_t pages = (n * sizeof(T) + kern::Pmm::kPageSize - 1u) / kern::Pmm::kPageSize;
    const hal::PhysAddr pa = g_pmm.alloc_contiguous(pages);
    if (pa == 0) return nullptr;
    auto* p = reinterpret_cast<uint8_t*>(kern::PageHeap::direct_base + static_cast<uintptr_t>(pa));
    for (size_t i = 0; i < pages * kern::Pmm::kPageSize; ++i) p[i] = 0;
    return reinterpret_cast<T*>(p);
}

} // namespace kern_int
