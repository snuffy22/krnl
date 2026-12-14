// IoRing submission/completion queue entries, opcodes, and error codes
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace abi {

inline constexpr uint32_t kRingCapacity = 16; // Power of two
inline constexpr uint32_t kRingMask = kRingCapacity - 1;
inline constexpr uint32_t kIpcRecvAny = 0xFFFFFFFFu; // Receive from any owned service endpoint

enum class Syscall : uint32_t {
    kRingEnter = 1, // arg0 = user ring addr, arg1 = flags
};

// Plan 9-style uniform operations + capability-gated device/SHM/IPC opcodes.
enum class OpCode : uint8_t {
    kNop       = 0,
    kOpen      = 1,  // addr = path ptr, len = path len, op_flags = OpenFlags -> fd
    kRead      = 2,  // handle = fd, addr = buf ptr, len = max bytes -> bytes read
    kWrite     = 3,  // handle = fd, addr = buf ptr (or flags=kSqeFlagShm, aux[0]=shm_id, offset=off), len -> bytes
    kClose     = 4,  // handle = fd -> 0
    kExit      = 5,  // op_flags = exit code
    kServe     = 6,  // addr = service path, len = path len -> endpoint handle
    kIpcRecv   = 7,  // handle = endpoint, addr = IpcMsg* buf, len = sizeof(IpcMsg) -> bytes or kErrAgain
    kIpcReply  = 8,  // handle = req_id, op_flags = status -> 0
    kDevMap    = 9,  // capability-gated: op_flags=0 console, op_flags=1 virtio-blk
    kShmCreate = 10, // allocates a 4 KiB shared memory object -> shm_id
    kShmMap    = 11, // handle = shm_id, addr = desired user VA -> 0
    kBind      = 12, // Plan 9 namespace bind: addr=alias, len=alias_len, aux[0]=target, aux[1]=target_len
    kDmaAlloc  = 13, // capability-gated: maps 4 KiB DMA page at addr, writes uint64_t phys to aux[0]
    kSpawn     = 14, // spawns a new user task from boot module name (addr, len) -> task_id
    kIrqClaim  = 15, // capability-gated: claims hardware IRQ (handle = irq) -> 0
    kIrqPoll   = 16, // returns pending IRQ count for claimed IRQ (handle = irq)
    kWait      = 17, // waits for task (handle = task_id) to exit -> exit_code
    kMap       = 18, // maps anonymous zeroed heap pages (addr=va or 0, len=bytes, aux[0]=uint64_t* va_out) -> 0
    kPipe      = 19, // creates anonymous pipe, writes int32_t[2]{rfd, wfd} to addr -> 0
    kUnlink    = 20, // deletes file via prefix-mounted server (addr=path, len=path_len) -> 0 or kErrNoEnt
    kUnmap     = 21, // unmaps & frees anonymous heap pages previously mapped via kMap (addr=va, len=bytes) -> 0
    kIrqWait   = 22, // blocks until claimed hardware IRQ (handle = irq) fires -> pending count
    kStat      = 23, // queries metadata via prefix-mounted server (addr=path, len=path_len, aux[0]=StatInfo*) -> 0
    kMkdir     = 24, // creates directory via prefix-mounted server (addr=path, len=path_len) -> 0
    kKill      = 25, // capability-gated (kCapSpawn): terminates task (handle = task_id) and cleans up its services -> 0
    kSleep     = 26, // blocks task for op_flags milliseconds (woken by timer tick) -> 0
    kChdir     = 27, // updates per-task working directory (addr = path, len = path_len) -> 0
    kShmUnmap  = 28, // unmaps SHM object (handle = shm_id, addr = user VA) and frees page when refcount==0 -> 0
    kRename    = 29, // renames file via prefix-mounted server (addr/len=src, aux[0]/aux[1]=dst) -> 0
    kPoll      = 30, // polls array of PollFd (addr = PollFd*, len = count) -> ready count
    kYield     = 31, // voluntarily yields CPU to scheduler -> 0
    kSignal    = 32, // delivers asynchronous signal (handle = task_id, op_flags = Signal) -> 0
    kProtect   = 33, // updates page protections (addr=va, len=bytes, op_flags=ProtFlags, W^X enforced) -> 0
    kThreadSpawn = 34, // spawns thread sharing caller's aspace (addr=entry, aux[0]=stack_top, aux[1]=arg0) -> tid
    kFutexWait   = 35, // blocks if *(uint32_t*)addr == op_flags until kFutexWake -> 0 or kErrAgain
    kFutexWake   = 36, // wakes up to op_flags (0=all) waiters on addr in caller's aspace -> woken count
    kMount       = 37, // Plan 9 dynamic mount: addr/len = mountpoint, aux[0]/aux[1] = /srv/<name> -> 0
    kUnmount     = 38, // Plan 9 dynamic unmount: addr/len = mountpoint -> 0 or kErrNoEnt
    kSetUid      = 39, // sets/queries task credentials: handle=uid (or 0xFFFFFFFF to query), op_flags=gid
    kAlarm       = 40, // schedules SIGALRM after op_flags ms (0 cancels) -> 0
    kFork        = 41, // clones current task (aspace, pages, fds, creds): parent gets child tid, child gets 0
    kExec        = 42, // replaces current task image in-place from boot module/ELF buffer (preserving PID & fds)
    kSigAction   = 43, // registers signal handler: handle=sig, addr=handler_va (0=dfl,1=ign), aux[0]=sig_stack_top
    kSigReturn   = 44, // restores interrupted user context after a user-space signal handler
    kSocketPair  = 45, // creates bidirectional local stream socket pair (int32_t[2] at addr) with SHM passing
    kSetPrio     = 46, // gets/sets task nice value [-20..19] (handle=tid or 0=self, op_flags=nice or 0x7FFFFFFF=query)
    kSetAffinity = 47, // gets/sets task CPU affinity bitmask (handle=tid or 0=self, op_flags=mask or 0=query)
    kUnshare     = 48, // detaches task into a private planB mount/bind namespace (copy-on-unshare)
    kDup2        = 49, // duplicates fd handle -> op_flags (closing op_flags if open) -> newfd
    kRemap       = 50, // mremap: addr=old_va, len=old_len, aux[0]=new_len, aux[1]=out_new_va_ptr -> 0
    kAdvise      = 51, // madvise/msync: addr=va, len=bytes, op_flags=AdviseOp -> 0
};

enum ProtFlags : uint32_t {
    kProtRead  = 1u << 0,
    kProtWrite = 1u << 1,
    kProtExec  = 1u << 2,
    kMapShared = 1u << 3, // MAP_SHARED: preserve shared writable physical frame across kFork (no CoW)
    kMapFile   = 1u << 4, // File-backed kMap: handle = open fd, aux[1] = file offset
    kMapLazy   = 1u << 5, // Demand-zero lazy reservation: allocate & zero page on first fault
    kMapGuard  = 1u << 6, // Reserve an unmapped guard page immediately after the VMA
};

enum AdviseOp : uint32_t {
    kAdvDontNeed = 1, // Release resident anonymous pages back to PMM (re-fault as zero)
    kAdvWillNeed = 2, // Prefault lazy pages into physical memory
    kAdvSync     = 3, // Flush dirty MAP_SHARED file-backed pages
};

enum SqeFlags : uint8_t {
    kSqeFlagShm       = 1u << 0, // Zero-copy read/write: aux[0] = shm_id, offset = byte offset
    kSqeFlagLink      = 1u << 1, // Linked SQE chain: retry on kErrAgain in-place, cancel rest on error
    kSqeFlagLastFd    = 1u << 2, // Substitute handle with fd produced by preceding kOpen in chain
    kSqeFlagWaitReply = 1u << 3, // Synchronous kWrite: block until server sends kIpcReply
};

enum OpenFlags : uint32_t {
    kOpenRead   = 1u << 0,
    kOpenWrite  = 1u << 1,
    kOpenCreate = 1u << 2,
    kOpenAppend = 1u << 3,
    kOpenTrunc  = 1u << 4,
    kOpenExclusive = 1u << 5, // with kOpenCreate, fail if the directory entry exists
};

// Optional creation permissions for kOpen and kMkdir. Older clients use server defaults.
inline constexpr uint32_t kCreateMode = 1u << 6;
inline constexpr uint32_t kCreateModeShift = 8;
inline constexpr uint32_t kCreateModeMask = 0777u;
inline constexpr uint32_t kStatNoFollow = 1u << 0;

inline constexpr uint16_t creation_mode(uint32_t flags, uint16_t fallback) {
    return (flags & kCreateMode) ? static_cast<uint16_t>((flags >> kCreateModeShift) & kCreateModeMask)
                                 : fallback;
}

enum CapBits : uint32_t {
    kCapConsole = 1u << 0,
    kCapServer  = 1u << 1,
    kCapBlk     = 1u << 2,
    kCapNet     = 1u << 3,
    kCapSpawn   = 1u << 4,
    kCapBind    = 1u << 5,
    kCapSuper   = 1u << 6, // Supervisor capability: gates kKill and kSpawnServer
};

inline constexpr uint32_t kSpawnNoCaps = 1u << 8; // op_flags bit: attenuate child caps to 0
inline constexpr uint32_t kSpawnElfBuf = 1u << 9; // op_flags bit: addr/len is raw ELF binary in user memory
inline constexpr uint32_t kSpawnCore1  = 1u << 10;// op_flags bit: schedule dynamically on Core 1 (SMP)
inline constexpr uint32_t kSpawnServer = 1u << 11;// op_flags bit: grant kCapServer & is_server=true (requires kCapSpawn)
// kSpawnElfBuf: aux[0..1] gives the address and byte length of consecutive
// NUL-terminated strings (including argv[0]). Otherwise it is a command line.
inline constexpr uint32_t kSpawnArgv = 1u << 12;
inline constexpr size_t kSpawnArgBytes = 128;
inline constexpr size_t kSpawnArgCount = 15;

enum ConsoleDevKind : uint32_t {
    kConsole16550Mmio      = 1,
    kConsolePl011Mmio      = 2,
    kConsoleCom1Io         = 3,
    kConsoleEsccMmio       = 4,
    kConsole16550Stride256 = 5, // SGI O2 MACE ISA 16550A (0x100 register stride)
};

struct ConsoleDevInfo {
    uint32_t kind;
    uint32_t io_port;
    uint64_t mmio_va;
    uint32_t irq;
    uint32_t reserved;
};

struct BlkDevInfo {
    uint32_t present;
    uint32_t io_port; // Non-zero for VirtIO-PCI legacy I/O-port transport
    uint64_t mmio_va; // Mapped VA including sub-page offset (e.g., 0x200 on aarch64)
    uint32_t irq;     // Delegated hardware IRQ (or 0 if polled)
    uint32_t reserved;
};

struct FbBootInfo {
    uint64_t fb_va;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t mapped_bytes;
    uint32_t present;
};

struct StatInfo {
    uint32_t inode;
    uint32_t kind;   // 1 = file, 2 = directory, 3 = symbolic link
    uint32_t size;   // byte size
    uint32_t blocks; // 512-byte sectors allocated
};

enum PollEvents : uint16_t {
    kPollIn   = 1u << 0,
    kPollOut  = 1u << 1,
    kPollHup  = 1u << 2,
    kPollNval = 1u << 3,
};

struct PollFd {
    int32_t  fd;
    uint16_t events;
    uint16_t revents;
};

enum Signal : uint32_t {
    kSigInt  = 2,
    kSigKill = 9,
    kSigUsr1 = 10,
    kSigAlrm = 14,
    kSigTerm = 15,
    kSigCont = 18,
    kSigTstp = 20,
};

inline constexpr uint64_t kSigDfl = 0;
inline constexpr uint64_t kSigIgn = 1;

enum ErrCode : int32_t {
    kErrOk       = 0,
    kErrInval    = -1,
    kErrNoEnt    = -2,
    kErrBadFd    = -3,
    kErrPerm     = -4,
    kErrNoMem    = -5,
    kErrNotImpl  = -6,
    kErrAgain    = -7,
    kErrReset    = -8,
    kErrExists   = -9,
    kErrTimedOut = -110,
};

// Fixed-width IPC message delivered from microkernel to a user-space Plan 9 server.
enum IpcMsgFlags : uint32_t {
    kIpcFlagLink    = 1u << 16, // next IpcMsg in server queue is linked to this one
    kIpcFlagLastFid = 1u << 17, // substitute fid opened by preceding linked kOpen
};

struct IpcMsg {
    uint32_t req_id;
    uint32_t client_id;
    uint32_t op;
    uint32_t len;
    uint32_t shm_id;     // Non-zero when zero-copy SHM payload is used
    uint32_t shm_offset; // Offset into shared 4 KiB page
    uint64_t file_offset;// 64-bit byte offset for kRead/kWrite, or op_flags for kOpen/kMkdir/kStat
    uint32_t reserved;   // Endpoint index on kIpcRecvAny
    uint32_t fid;        // Server-assigned file handle for prefix-mounted VFS
    uint16_t client_uid; // Caller UID credential
    uint16_t client_gid; // Caller GID credential
    char     data[100];  // Inline fallback payload / subpath for kOpen & kUnlink
};

struct alignas(64) Sqe {
    uint8_t  opcode;
    uint8_t  flags;
    uint16_t reserved;
    uint32_t handle;
    uint64_t offset;
    uint64_t addr;
    uint32_t len;
    uint32_t op_flags;
    uint64_t user_data;
    uint64_t aux[3];
};

static_assert(sizeof(Sqe) == 64, "Sqe must be 64 bytes");

struct alignas(16) Cqe {
    uint64_t user_data;
    int32_t  result;
    uint32_t flags;
};

static_assert(sizeof(Cqe) == 16, "Cqe must be 16 bytes");

struct alignas(64) IoRing {
    uint32_t sq_head;
    uint32_t sq_tail;
    uint32_t cq_head;
    uint32_t cq_tail;
    uint32_t capacity;
    uint32_t mask;
    uint32_t reserved[10];
    Sqe sq[kRingCapacity];
    Cqe cq[kRingCapacity];
};

inline uint32_t atomic_load_acq(const uint32_t* ptr) {
    return __atomic_load_n(ptr, __ATOMIC_ACQUIRE);
}

inline void atomic_store_rel(uint32_t* ptr, uint32_t val) {
    __atomic_store_n(ptr, val, __ATOMIC_RELEASE);
}

} // namespace abi
