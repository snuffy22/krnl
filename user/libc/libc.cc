// Minimal freestanding POSIX libc implementation over IoRing
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "libc/unistd.h"
#include "libc/fcntl.h"
#include "libc/sys/wait.h"
#include "libc/sys/stat.h"
#include "libc/sys/socket.h"
#include "libc/dirent.h"
#include "libc/string.h"
#include "libc/stdlib.h"
#include "libc/stdio.h"
#include "libc/poll.h"
#include "libc/ctype.h"
#include "libc/errno.h"
#include "libc/math.h"
#include "libc/sys/mman.h"
#include "abi/endian.h"
#include "../common/ring_client.h"

extern "C" int main(int argc, char** argv);

struct krnl_file {
    int      fd;
    bool     eof;
    bool     err;
    bool     is_std;
    int      unget_ch;
    uint32_t offset;
};

namespace {

abi::IoRing g_ring;
bool g_ring_ready = false;
pid_t g_pid = 0;
uint32_t g_shm_id = 0;
char* g_shm_buf = nullptr;

int g_cons_fd = -1;
constexpr int kMaxTrackedFds = 32;
char g_fd_paths[kMaxTrackedFds][128]{};
uint32_t g_fd_offsets[kMaxTrackedFds]{};

void track_fd_path(int fd, const char* path) {
    if (fd < 0 || fd >= kMaxTrackedFds || !path) return;
    g_fd_offsets[fd] = 0;
    size_t i = 0;
    while (path[i] != '\0' && i + 1 < sizeof(g_fd_paths[fd])) {
        g_fd_paths[fd][i] = path[i];
        ++i;
    }
    g_fd_paths[fd][i] = '\0';
}

const char* resolve_dirfd_path(int dirfd, const char* pathname, char* out, size_t cap) {
    if (!pathname || pathname[0] == '\0') return nullptr;
    if (dirfd == AT_FDCWD || pathname[0] == '/') return pathname;
    if (dirfd < 0 || dirfd >= kMaxTrackedFds || g_fd_paths[dirfd][0] == '\0') return nullptr;
    const char* base = g_fd_paths[dirfd];
    size_t pos = 0;
    for (size_t i = 0; base[i] != '\0' && pos + 1 < cap; ++i) out[pos++] = base[i];
    if (pos > 0 && out[pos - 1] != '/' && pos + 1 < cap) out[pos++] = '/';
    for (size_t i = 0; pathname[i] != '\0' && pos + 1 < cap; ++i) out[pos++] = pathname[i];
    out[pos] = '\0';
    return out;
}

uint32_t to_kern_open_flags(int flags) {
    uint32_t kf = 0;
    if (flags & O_RDONLY) kf |= abi::kOpenRead;
    if (flags & O_WRONLY) kf |= abi::kOpenWrite;
    if (flags & O_CREAT)  kf |= abi::kOpenCreate;
    if (flags & O_APPEND) kf |= abi::kOpenAppend;
    if (flags & O_TRUNC)  kf |= abi::kOpenTrunc;
    return kf;
}

bool ring_batch_3(abi::IoRing& ring, const abi::Sqe& s0, const abi::Sqe& s1, const abi::Sqe& s2,
                  int32_t out_res[3]) {
    usr::ring_push(ring, s0);
    usr::ring_push(ring, s1);
    usr::ring_push(ring, s2);
    uint32_t got = 0;
    for (int spins = 0; got < 3 && spins < 4096; ++spins) {
        abi::sys_ring_enter(&ring, 0);
        abi::Cqe cqe;
        while (got < 3 && usr::ring_pop_cqe(ring, cqe)) {
            out_res[got++] = cqe.result;
        }
    }
    return got == 3;
}

abi::IoRing& libc_ring() {
    if (!g_ring_ready) {
        usr::ring_init(g_ring);
        g_ring_ready = true;
    }
    return g_ring;
}

bool ensure_libc_shm() {
    if (g_shm_id != 0 && g_shm_buf != nullptr) return true;
    const int32_t sid = usr::ring_call(libc_ring(), usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096, 0, 9));
    if (sid <= 0) return false;
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    const uintptr_t va = 0x0000001018180000ULL;
#elif defined(__i386__)
    const uintptr_t va = 0x13D80000U;
#else
    const uintptr_t va = 0x10180000U;
#endif
    if (usr::ring_call(libc_ring(), usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(sid), va, 4096, 0, 10)) != 0) {
        return false;
    }
    g_shm_id = static_cast<uint32_t>(sid);
    g_shm_buf = reinterpret_cast<char*>(va);
    return true;
}

constexpr int kMaxRingRetries = 2000;

int32_t ring_call_retry(abi::IoRing& ring, const abi::Sqe& sq, int max_tries = kMaxRingRetries) {
    int32_t r = abi::kErrAgain;
    for (int i = 0; i < max_tries; ++i) {
        r = usr::ring_call(ring, sq);
        if (r != abi::kErrAgain) return r;
        if (i >= 1) {
            (void)usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 0));
        }
    }
    return abi::kErrAgain;
}

ssize_t read_at(int fd, void* buf, size_t count, uint32_t offset) {
    if (count == 0) return 0;
    if (fd >= 0 && fd < kMaxTrackedFds && g_fd_paths[fd][0] != '\0' && ensure_libc_shm()) {
        const size_t n = (count > 2048u) ? 2048u : count;
        abi::Sqe sq = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, static_cast<uint32_t>(n), 0, 2);
        sq.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        sq.aux[0] = g_shm_id;
        sq.offset = 0;
        sq.aux[1] = offset;
        const int32_t r = ring_call_retry(libc_ring(), sq);
        if (r > 0) {
            const size_t cp = (static_cast<size_t>(r) < n) ? static_cast<size_t>(r) : n;
            memcpy(buf, g_shm_buf, cp);
            return static_cast<ssize_t>(cp);
        }
        if (r == 0) return 0;
        if (r == abi::kErrAgain) {
            errno = EAGAIN;
            return -1;
        }
    }
    const int32_t r = ring_call_retry(libc_ring(), usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd),
                                                                 reinterpret_cast<uintptr_t>(buf),
                                                                 static_cast<uint32_t>(count), 0, 2));
    if (r == abi::kErrAgain) {
        errno = EAGAIN;
        return -1;
    }
    return static_cast<ssize_t>(r);
}

struct SockSlot {
    bool used;
    bool is_udp;
    char conn_id;
    int  clone_fd;
    int  data_fd;
    int  listen_fd;
};
constexpr int kSockFdBase = 100;
constexpr int kMaxSocks = 8;
SockSlot g_socks[kMaxSocks];

krnl_file g_stdin_obj  = {0, false, false, true, -1, 0};
krnl_file g_stdout_obj = {1, false, false, true, -1, 0};
krnl_file g_stderr_obj = {2, false, false, true, -1, 0};

char g_arg_raw[128];
char* g_argv[16];
char g_env_buf[256];
bool g_env_cached = false;
char g_env_val[128];

// Simple freestanding free-list heap allocator over kMap.
struct HeapBlk {
    size_t size;
    bool used;
    HeapBlk* next;
};

HeapBlk* g_heap_head = nullptr;

HeapBlk* grow_heap(size_t need) {
    constexpr size_t kMaxHeapMap = 0x7FFFF000u;
    if (need > kMaxHeapMap - sizeof(HeapBlk) - 4095u) return nullptr;
    const size_t total = (need + sizeof(HeapBlk) + 4095u) & ~static_cast<size_t>(4095u);
    uint64_t va = 0;
    abi::Sqe mp = usr::make_sqe(abi::OpCode::kMap, 0, 0, static_cast<uint32_t>(total),
                                abi::kProtRead | abi::kProtWrite, 1);
    mp.aux[0] = reinterpret_cast<uintptr_t>(&va);
    if (usr::ring_call(libc_ring(), mp) != 0 || va == 0) return nullptr;
    auto* blk = reinterpret_cast<HeapBlk*>(static_cast<uintptr_t>(va));
    blk->size = total - sizeof(HeapBlk);
    blk->used = false;
    blk->next = g_heap_head;
    g_heap_head = blk;
    return blk;
}

} // namespace

extern "C" {

FILE* stdin  = &g_stdin_obj;
FILE* stdout = &g_stdout_obj;
FILE* stderr = &g_stderr_obj;

[[gnu::section(".text.user_entry")]] void _start(uintptr_t task_id) {
    g_pid = static_cast<pid_t>(task_id & 0xFFFFu);
    usr::ring_init(g_ring);
    g_ring_ready = true;
    // Ensure POSIX stdin(0)/stdout(1)/stderr(2) are bound so user open() starts at fd >= 3.
    for (int sfd = 0; sfd < 3; ++sfd) {
        const int32_t probe = usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kWrite,
                                                                   static_cast<uint32_t>(sfd), 0, 0, 0, 1));
        if (probe == abi::kErrBadFd) {
            const int32_t cfd = usr::p9_open(g_ring, "/dev/cons",
                                             sfd == 0 ? abi::kOpenRead : abi::kOpenWrite);
            if (cfd >= 0 && cfd != sfd) {
                dup2(cfd, sfd);
                close(cfd);
            }
        }
    }
    int argc = 0;
    const ssize_t n = readfile(AT_FDCWD, "/proc/args", g_arg_raw, sizeof(g_arg_raw) - 1, 0);
    if (n > 0) {
        g_arg_raw[n] = '\0';
        char* p = g_arg_raw;
        while (*p != '\0' && argc < 15) {
            while (*p == ' ' || *p == '\t' || *p == '\n') ++p;
            if (*p == '\0') break;
            g_argv[argc++] = p;
            while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n') ++p;
            if (*p != '\0') *p++ = '\0';
        }
    }
    g_argv[argc] = nullptr;
    const int rc = main(argc, g_argv);
    _exit(rc);
}

size_t strlen(const char* s) {
    size_t n = 0;
    while (s[n] != '\0') ++n;
    return n;
}

int strcmp(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return static_cast<int>(static_cast<unsigned char>(*a)) -
           static_cast<int>(static_cast<unsigned char>(*b));
}

int strncmp(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i] || a[i] == '\0') {
            return static_cast<int>(static_cast<unsigned char>(a[i])) -
                   static_cast<int>(static_cast<unsigned char>(b[i]));
        }
    }
    return 0;
}

char* strcpy(char* dst, const char* src) {
    char* d = dst;
    while ((*d++ = *src++) != '\0') {}
    return dst;
}

void* memcpy(void* dst, const void* src, size_t n) {
    using WordAlias [[gnu::may_alias]] = uintptr_t;
    constexpr size_t kW = sizeof(uintptr_t);
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    if (n >= kW && ((reinterpret_cast<uintptr_t>(d) ^ reinterpret_cast<uintptr_t>(s)) & (kW - 1u)) == 0u) {
        while (n > 0 && (reinterpret_cast<uintptr_t>(d) & (kW - 1u)) != 0u) {
            *d++ = *s++;
            --n;
        }
        auto* dw = reinterpret_cast<WordAlias*>(d);
        const auto* sw = reinterpret_cast<const WordAlias*>(s);
        while (n >= kW) {
            *dw++ = *sw++;
            n -= kW;
        }
        d = reinterpret_cast<uint8_t*>(dw);
        s = reinterpret_cast<const uint8_t*>(sw);
    }
    while (n-- > 0) *d++ = *s++;
    return dst;
}

void* memset(void* dst, int c, size_t n) {
    using WordAlias [[gnu::may_alias]] = uintptr_t;
    constexpr size_t kW = sizeof(uintptr_t);
    auto* d = static_cast<uint8_t*>(dst);
    const uint8_t b = static_cast<uint8_t>(c);
    if (n >= kW) {
        while (n > 0 && (reinterpret_cast<uintptr_t>(d) & (kW - 1u)) != 0u) {
            *d++ = b;
            --n;
        }
        uintptr_t fill = b;
        fill |= fill << 8;
        fill |= fill << 16;
#if __SIZEOF_POINTER__ == 8
        fill |= fill << 32;
#endif
        auto* dw = reinterpret_cast<WordAlias*>(d);
        while (n >= kW) {
            *dw++ = fill;
            n -= kW;
        }
        d = reinterpret_cast<uint8_t*>(dw);
    }
    while (n-- > 0) *d++ = b;
    return dst;
}

void* memmove(void* dst, const void* src, size_t n) {
    using WordAlias [[gnu::may_alias]] = uintptr_t;
    constexpr size_t kW = sizeof(uintptr_t);
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    if (d < s) {
        if (n >= kW && ((reinterpret_cast<uintptr_t>(d) ^ reinterpret_cast<uintptr_t>(s)) & (kW - 1u)) == 0u) {
            while (n > 0 && (reinterpret_cast<uintptr_t>(d) & (kW - 1u)) != 0u) {
                *d++ = *s++;
                --n;
            }
            auto* dw = reinterpret_cast<WordAlias*>(d);
            const auto* sw = reinterpret_cast<const WordAlias*>(s);
            while (n >= kW) {
                *dw++ = *sw++;
                n -= kW;
            }
            d = reinterpret_cast<uint8_t*>(dw);
            s = reinterpret_cast<const uint8_t*>(sw);
        }
        while (n-- > 0) *d++ = *s++;
    } else if (d > s) {
        d += n;
        s += n;
        if (n >= kW && ((reinterpret_cast<uintptr_t>(d) ^ reinterpret_cast<uintptr_t>(s)) & (kW - 1u)) == 0u) {
            while (n > 0 && (reinterpret_cast<uintptr_t>(d) & (kW - 1u)) != 0u) {
                *--d = *--s;
                --n;
            }
            auto* dw = reinterpret_cast<WordAlias*>(d);
            const auto* sw = reinterpret_cast<const WordAlias*>(s);
            while (n >= kW) {
                *--dw = *--sw;
                n -= kW;
            }
            d = reinterpret_cast<uint8_t*>(dw);
            s = reinterpret_cast<const uint8_t*>(sw);
        }
        while (n-- > 0) *--d = *--s;
    }
    return dst;
}

int memcmp(const void* a, const void* b, size_t n) {
    const auto* x = static_cast<const uint8_t*>(a);
    const auto* y = static_cast<const uint8_t*>(b);
    for (size_t i = 0; i < n; ++i) {
        if (x[i] != y[i]) return static_cast<int>(x[i]) - static_cast<int>(y[i]);
    }
    return 0;
}

int open(const char* path, int flags, ...) {
    if (!path) { errno = EINVAL; return -1; }
    const uint32_t kf = to_kern_open_flags(flags);
    const int32_t r = ring_call_retry(libc_ring(), usr::make_sqe(abi::OpCode::kOpen, 0,
                                                                 reinterpret_cast<uintptr_t>(path),
                                                                 static_cast<uint32_t>(strlen(path)),
                                                                 kf, 1));
    if (r >= 0) {
        track_fd_path(static_cast<int>(r), path);
        return static_cast<int>(r);
    }
    errno = (r == abi::kErrAgain) ? ETIMEDOUT : ENOENT;
    return -1;
}

int openat(int dirfd, const char* path, int flags, ...) {
    char joined[192];
    const char* resolved = resolve_dirfd_path(dirfd, path, joined, sizeof(joined));
    if (!resolved) { errno = ENOENT; return -1; }
    return open(resolved, flags);
}

ssize_t readfile(int dirfd, const char* pathname, void* buf, size_t count, int flags) {
    if (!buf && count > 0) return -1;
    char joined[192];
    const char* path = resolve_dirfd_path(dirfd, pathname, joined, sizeof(joined));
    if (!path) return -1;
    const uint32_t kf = to_kern_open_flags(flags) | abi::kOpenRead;
    const uint32_t plen = static_cast<uint32_t>(strlen(path));

    // Native 3-SQE linked batch: kOpen -> kRead(kSqeFlagLastFd) -> kClose(kSqeFlagLastFd).
    abi::Sqe s_open = usr::make_sqe(abi::OpCode::kOpen, 0, reinterpret_cast<uintptr_t>(path), plen, kf, 101);
    s_open.flags = abi::kSqeFlagLink;
    abi::Sqe s_read = usr::make_sqe(abi::OpCode::kRead, 0, reinterpret_cast<uintptr_t>(buf),
                                    static_cast<uint32_t>(count), 0, 102);
    s_read.flags = abi::kSqeFlagLink | abi::kSqeFlagLastFd;
    abi::Sqe s_close = usr::make_sqe(abi::OpCode::kClose, 0, 0, 0, 0, 103);
    s_close.flags = abi::kSqeFlagLastFd;

    int32_t res[3]{-1, -1, -1};
    if (!ring_batch_3(libc_ring(), s_open, s_read, s_close, res)) return -1;
    if (res[0] < 0) return -1;
    if (res[1] >= 0) return static_cast<ssize_t>(res[1]);

    // If inline IPC read returned kErrInval (e.g. count > 104 on an IPC-backed VFS file),
    // retry with a single 3-SQE zero-copy SHM batch for up to 2047 bytes.
    if (res[1] == abi::kErrInval && count > 0) {
        if (count <= 2047u && ensure_libc_shm()) {
            g_shm_buf[0] = '\0';
            abi::Sqe s_rshm = usr::make_sqe(abi::OpCode::kRead, 0, 0, static_cast<uint32_t>(count), 0, 104);
            s_rshm.flags = abi::kSqeFlagShm | abi::kSqeFlagLink | abi::kSqeFlagLastFd;
            s_rshm.aux[0] = g_shm_id;
            s_rshm.offset = 0;
            s_rshm.aux[1] = 0;
            int32_t sres[3]{-1, -1, -1};
            if (!ring_batch_3(libc_ring(), s_open, s_rshm, s_close, sres) || sres[0] < 0 || sres[1] < 0) {
                return -1;
            }
            const size_t cp = (static_cast<size_t>(sres[1]) < count) ? static_cast<size_t>(sres[1]) : count;
            if (cp > 0) memcpy(buf, g_shm_buf, cp);
            return static_cast<ssize_t>(cp);
        }
        // Fallback for large (> 2047B) IPC-backed files.
        const int fd = open(path, (flags & ~O_WRONLY) | O_RDONLY);
        if (fd < 0) return -1;
        size_t total = 0;
        auto* dst = static_cast<uint8_t*>(buf);
        while (total < count) {
            const ssize_t n = pread(fd, dst + total, count - total, total);
            if (n <= 0) break;
            total += static_cast<size_t>(n);
        }
        close(fd);
        return static_cast<ssize_t>(total);
    }
    return -1;
}

ssize_t writefile(int dirfd, const char* pathname, const void* buf, size_t count, int flags) {
    if (!buf && count > 0) return -1;
    char joined[192];
    const char* path = resolve_dirfd_path(dirfd, pathname, joined, sizeof(joined));
    if (!path) return -1;
    const uint32_t kf = (flags == 0)
        ? (abi::kOpenWrite | abi::kOpenCreate | abi::kOpenTrunc)
        : (to_kern_open_flags(flags) | abi::kOpenWrite);
    const uint32_t plen = static_cast<uint32_t>(strlen(path));

    abi::Sqe s_open = usr::make_sqe(abi::OpCode::kOpen, 0, reinterpret_cast<uintptr_t>(path), plen, kf, 111);
    s_open.flags = abi::kSqeFlagLink;
    abi::Sqe s_close = usr::make_sqe(abi::OpCode::kClose, 0, 0, 0, 0, 113);
    s_close.flags = abi::kSqeFlagLastFd;

    // Small attribute/file writes (<= 104B) fit inline in a single 3-SQE linked batch without SHM copy.
    if (count <= 104u) {
        abi::Sqe s_write = usr::make_sqe(abi::OpCode::kWrite, 0, reinterpret_cast<uintptr_t>(buf),
                                         static_cast<uint32_t>(count), 0, 112);
        s_write.flags = abi::kSqeFlagLink | abi::kSqeFlagLastFd;
        int32_t res[3]{-1, -1, -1};
        if (ring_batch_3(libc_ring(), s_open, s_write, s_close, res) && res[0] >= 0 && res[1] >= 0) {
            return static_cast<ssize_t>(res[1]);
        }
        if (res[0] < 0) return -1;
    }

    // Up to 2048B: single 3-SQE zero-copy SHM batch (kOpen -> kWrite(SHM) -> kClose).
    if (count > 0 && count <= 2048u && ensure_libc_shm()) {
        memcpy(g_shm_buf + 2048, buf, count);
        abi::Sqe s_wshm = usr::make_sqe(abi::OpCode::kWrite, 0, 0, static_cast<uint32_t>(count), 0, 114);
        s_wshm.flags = abi::kSqeFlagShm | abi::kSqeFlagLink | abi::kSqeFlagLastFd;
        s_wshm.aux[0] = g_shm_id;
        s_wshm.offset = 2048;
        int32_t sres[3]{-1, -1, -1};
        if (ring_batch_3(libc_ring(), s_open, s_wshm, s_close, sres) && sres[0] >= 0 && sres[1] >= 0) {
            return static_cast<ssize_t>(sres[1]);
        }
        if (sres[0] < 0) return -1;
    }

    // Fallback for > 2048B or kernel-only files that reject SHM writes.
    const int fd = open(path, (flags == 0) ? (O_WRONLY | O_CREAT | O_TRUNC) : (flags | O_WRONLY));
    if (fd < 0) return -1;
    size_t total = 0;
    const auto* src = static_cast<const uint8_t*>(buf);
    while (total < count) {
        const size_t chunk = ((count - total) > 2048u) ? 2048u : (count - total);
        const ssize_t n = pwrite(fd, src + total, chunk, total);
        if (n <= 0) break;
        total += static_cast<size_t>(n);
    }
    close(fd);
    return (total == count) ? static_cast<ssize_t>(total) : -1;
}

ssize_t read(int fd, void* buf, size_t count) {
    if (fd >= 0 && fd < kMaxTrackedFds && g_fd_paths[fd][0] != '\0') {
        auto* dst = static_cast<uint8_t*>(buf);
        size_t total = 0;
        while (total < count) {
            const ssize_t r = read_at(fd, dst + total, count - total, g_fd_offsets[fd]);
            if (r <= 0) break;
            g_fd_offsets[fd] += static_cast<uint32_t>(r);
            total += static_cast<size_t>(r);
            if (static_cast<size_t>(r) < 2047u && total < count) {
                // Might be a short server chunk or EOF; loop once more only if needed for large reads.
                if (count <= 2047u) break;
            }
        }
        return static_cast<ssize_t>(total);
    }
    return read_at(fd, buf, count, 0);
}

off_t lseek(int fd, off_t offset, int whence) {
    if (fd < 0 || fd >= kMaxTrackedFds) { errno = EBADF; return -1; }
    int64_t base = 0;
    if (whence == SEEK_SET) {
        base = 0;
    } else if (whence == SEEK_CUR) {
        base = static_cast<int64_t>(g_fd_offsets[fd]);
    } else if (whence == SEEK_END) {
        struct stat st{};
        if (g_fd_paths[fd][0] != '\0' && stat(g_fd_paths[fd], &st) == 0) {
            base = static_cast<int64_t>(st.st_size);
        } else {
            base = static_cast<int64_t>(g_fd_offsets[fd]);
        }
    } else {
        errno = EINVAL;
        return -1;
    }
    const int64_t np = base + offset;
    if (np < 0) { errno = EINVAL; return -1; }
    g_fd_offsets[fd] = static_cast<uint32_t>(np);
    return static_cast<off_t>(np);
}

int fstat(int fd, struct stat* st) {
    if (!st || fd < 0 || fd >= kMaxTrackedFds || g_fd_paths[fd][0] == '\0') {
        errno = EBADF;
        return -1;
    }
    return stat(g_fd_paths[fd], st);
}

int lstat(const char* path, struct stat* st) { return stat(path, st); }

ssize_t pread(int fd, void* buf, size_t count, size_t offset) {
    return read_at(fd, buf, count, static_cast<uint32_t>(offset));
}

ssize_t pwrite(int fd, const void* buf, size_t count, size_t offset) {
    if (count == 0) return 0;
    if (count <= 2048u && ensure_libc_shm()) {
        memcpy(g_shm_buf + 2048, buf, count);
        abi::Sqe sq = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd), 0, static_cast<uint32_t>(count), 0, 2);
        sq.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        sq.aux[0] = g_shm_id;
        sq.offset = 2048;
        sq.aux[1] = static_cast<uint32_t>(offset);
        const int32_t r = ring_call_retry(libc_ring(), sq);
        if (r == abi::kErrAgain) { errno = EAGAIN; return -1; }
        return static_cast<ssize_t>(r);
    }
    return -1;
}

static ssize_t write_once(int fd, const void* buf, size_t count) {
    int target_fd = fd;
    if (count == 0) return 0;
    int32_t r = 0;
    if (count > sizeof(abi::IpcMsg::data) && ensure_libc_shm()) {
        const auto* p = static_cast<const uint8_t*>(buf);
        size_t done = 0;
        while (done < count) {
            const size_t ch = (count - done > 1024u) ? 1024u : (count - done);
            const size_t off = (fd >= 0 && fd < kMaxTrackedFds) ? g_fd_offsets[fd] : 0u;
            const ssize_t w = pwrite(target_fd, p + done, ch, off);
            if (w <= 0) {
                if (done > 0) return static_cast<ssize_t>(done);
                r = static_cast<int32_t>(w);
                break;
            }
            if (fd >= 0 && fd < kMaxTrackedFds) g_fd_offsets[fd] += static_cast<uint32_t>(w);
            done += static_cast<size_t>(w);
            if (static_cast<size_t>(w) < ch) return static_cast<ssize_t>(done);
        }
        if (done > 0) return static_cast<ssize_t>(done);
    } else {
        abi::Sqe sq = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(target_fd),
                                    reinterpret_cast<uintptr_t>(buf),
                                    static_cast<uint32_t>(count), 0, 2);
        if (fd >= 0 && fd < kMaxTrackedFds) {
            sq.flags = abi::kSqeFlagWaitReply;
            sq.aux[1] = g_fd_offsets[fd];
        }
        r = ring_call_retry(libc_ring(), sq);
        if (r == abi::kErrAgain) { errno = EAGAIN; return -1; }
        if (r > 0 && fd >= 0 && fd < kMaxTrackedFds) {
            g_fd_offsets[fd] += static_cast<uint32_t>(r);
        }
    }
    if (r == abi::kErrBadFd && (fd == 1 || fd == 2)) {
        if (g_cons_fd < 0) {
            g_cons_fd = open("/dev/cons", O_WRONLY);
        }
        if (g_cons_fd >= 0 && count > 0) {
            if (count <= sizeof(abi::IpcMsg::data)) {
                r = ring_call_retry(libc_ring(), usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(g_cons_fd),
                                                               reinterpret_cast<uintptr_t>(buf),
                                                               static_cast<uint32_t>(count), 0, 2));
                if (r == abi::kErrAgain) { errno = EAGAIN; return -1; }
            } else if (count <= 4096u && ensure_libc_shm()) {
                memcpy(g_shm_buf, buf, count);
                abi::Sqe sq = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(g_cons_fd), 0, static_cast<uint32_t>(count), 0, 2);
                sq.flags = abi::kSqeFlagShm;
                sq.aux[0] = g_shm_id;
                sq.offset = 0;
                r = ring_call_retry(libc_ring(), sq);
                if (r == abi::kErrAgain) { errno = EAGAIN; return -1; }
            }
        }
    }
    return static_cast<ssize_t>(r);
}

ssize_t write(int fd, const void* buf, size_t count) {
    // Inherited stdout/stderr can be pipes, which take a user address rather than SHM.
    if ((fd != 1 && fd != 2) || g_fd_paths[fd][0] != '\0' || count == 0)
        return write_once(fd, buf, count);
    const auto* data = static_cast<const uint8_t*>(buf);
    size_t done = 0;
    while (done < count) {
        const size_t left = count - done;
        const size_t chunk = left < sizeof(abi::IpcMsg::data) ? left : sizeof(abi::IpcMsg::data);
        const ssize_t n = write_once(fd, data + done, chunk);
        if (n <= 0) return done ? static_cast<ssize_t>(done) : n;
        done += static_cast<size_t>(n);
    }
    return static_cast<ssize_t>(done);
}

int close(int fd) {
    if (fd >= kSockFdBase && fd < kSockFdBase + kMaxSocks) {
        SockSlot& s = g_socks[fd - kSockFdBase];
        if (!s.used) return -1;
        if (!s.is_udp && s.conn_id >= '0' && s.conn_id <= '9') {
            char ctl_path[32];
            snprintf(ctl_path, sizeof(ctl_path), "/net/tcp/%c/ctl", s.conn_id);
            const int ctl_fd = open(ctl_path, O_WRONLY);
            if (ctl_fd >= 0) {
                write(ctl_fd, "close", 5);
                close(ctl_fd);
            }
        }
        if (s.data_fd >= 0) close(s.data_fd);
        if (s.listen_fd >= 0) close(s.listen_fd);
        if (s.clone_fd >= 0) close(s.clone_fd);
        s.used = false;
        s.clone_fd = -1;
        s.data_fd = -1;
        s.listen_fd = -1;
        return 0;
    }
    if (fd >= 0 && fd < kMaxTrackedFds) g_fd_paths[fd][0] = '\0';
    return static_cast<int>(usr::ring_call(libc_ring(), usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 3)));
}

int dup2(int oldfd, int newfd) {
    if (oldfd < 0 || newfd < 0) return -1;
    const int32_t r = usr::ring_call(libc_ring(), usr::make_sqe(abi::OpCode::kDup2,
                                                                static_cast<uint32_t>(oldfd),
                                                                0, 0, static_cast<uint32_t>(newfd), 2));
    return (r < 0) ? -1 : static_cast<int>(r);
}

int chdir(const char* path) {
    if (!path || path[0] == '\0') { errno = EINVAL; return -1; }
    const int32_t r = ring_call_retry(libc_ring(), usr::make_sqe(abi::OpCode::kChdir, 0,
                                                                 reinterpret_cast<uintptr_t>(path),
                                                                 static_cast<uint32_t>(strlen(path)), 0, 2));
    if (r == 0) return 0;
    errno = (r == abi::kErrAgain) ? EAGAIN : ENOENT;
    return -1;
}

char* getcwd(char* buf, size_t size) {
    if (!buf || size < 2) return nullptr;
    const ssize_t n = readfile(AT_FDCWD, "/proc/cwd", buf, size - 1, 0);
    if (n <= 0) return nullptr;
    buf[n] = '\0';
    return buf;
}

int execve(const char* path, char* const argv[], char* const envp[]) {
    if (!path || path[0] == '\0') return -1;
    struct stat st{};
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 52 || st.st_size > 98304) {
        return -1;
    }
    const size_t total = static_cast<size_t>(st.st_size);
    uint8_t* elf = static_cast<uint8_t*>(malloc(total));
    if (!elf) return -1;
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        free(elf);
        return -1;
    }
    size_t rtot = 0;
    while (rtot < total) {
        const size_t chunk = (total - rtot > 1536u) ? 1536u : (total - rtot);
        const ssize_t n = read_at(fd, elf + rtot, chunk, static_cast<uint32_t>(rtot));
        if (n <= 0) break;
        rtot += static_cast<size_t>(n);
    }
    close(fd);
    if (rtot != total) {
        free(elf);
        return -1;
    }
    if (envp != nullptr) {
        char ebuf[256]{};
        size_t ep = 0;
        for (size_t i = 0; envp[i] != nullptr; ++i) {
            if (ep > 0 && ep + 1 < sizeof(ebuf)) ebuf[ep++] = ' ';
            const size_t l = strlen(envp[i]);
            for (size_t j = 0; j < l && ep + 1 < sizeof(ebuf); ++j) ebuf[ep++] = envp[i][j];
        }
        ebuf[ep] = '\0';
        const int efd = open("/proc/env", O_WRONLY);
        if (efd >= 0) {
            write(efd, ebuf, ep);
            close(efd);
        }
    }
    char abuf[128]{};
    size_t ap = 0;
    if (argv != nullptr) {
        for (size_t i = 0; argv[i] != nullptr; ++i) {
            if (ap > 0 && ap + 1 < sizeof(abuf)) abuf[ap++] = ' ';
            const size_t l = strlen(argv[i]);
            for (size_t j = 0; j < l && ap + 1 < sizeof(abuf); ++j) abuf[ap++] = argv[i][j];
        }
    }
    abuf[ap] = '\0';

    abi::Sqe sq = usr::make_sqe(abi::OpCode::kExec, 0,
                                reinterpret_cast<uintptr_t>(elf),
                                static_cast<uint32_t>(rtot),
                                abi::kSpawnElfBuf, 2);
    if (ap > 0) {
        sq.aux[0] = reinterpret_cast<uintptr_t>(abuf);
        sq.aux[1] = static_cast<uint64_t>(ap);
    }
    usr::ring_call(libc_ring(), sq);
    free(elf);
    return -1;
}

int execv(const char* path, char* const argv[]) {
    return execve(path, argv, nullptr);
}

int poll(struct pollfd* fds, nfds_t nfds, int timeout_ms) {
    if (!fds || nfds == 0 || nfds > 32) return -1;
    abi::PollFd kfds[32]{};
    for (nfds_t i = 0; i < nfds; ++i) {
        int raw_fd = fds[i].fd;
        if (raw_fd >= kSockFdBase && raw_fd < kSockFdBase + kMaxSocks) {
            const SockSlot& s = g_socks[raw_fd - kSockFdBase];
            raw_fd = s.used ? ((s.listen_fd >= 0) ? s.listen_fd : s.data_fd) : -1;
        }
        kfds[i].fd = raw_fd;
        kfds[i].events = static_cast<uint16_t>(fds[i].events);
        kfds[i].revents = 0;
    }
    int elapsed = 0;
    while (true) {
        int32_t ready = 0;
        for (nfds_t off = 0; off < nfds; off += 8) {
            const uint32_t chunk = static_cast<uint32_t>((nfds - off > 8) ? 8 : (nfds - off));
            const int32_t r = usr::ring_call(libc_ring(), usr::make_sqe(abi::OpCode::kPoll, 0,
                                                                        reinterpret_cast<uintptr_t>(&kfds[off]),
                                                                        chunk, 0, 2));
            if (r < 0) return -1;
            ready += r;
        }
        if (ready > 0 || timeout_ms == 0 || (timeout_ms > 0 && elapsed >= timeout_ms)) {
            for (nfds_t i = 0; i < nfds; ++i) {
                fds[i].revents = static_cast<short>(kfds[i].revents);
            }
            return static_cast<int>(ready);
        }
        uint32_t step = 10u;
        if (timeout_ms > 0 && timeout_ms - elapsed < 10) {
            step = static_cast<uint32_t>(timeout_ms - elapsed);
        }
        (void)ring_call_retry(libc_ring(), usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, step, 2));
        if (timeout_ms > 0) elapsed += static_cast<int>(step);
    }
}

int stat(const char* path, struct stat* st) {
    if (!path || !st) { errno = EINVAL; return -1; }
    abi::StatInfo ki{};
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(path),
                                static_cast<uint32_t>(strlen(path)), 0, 11);
    sq.aux[0] = reinterpret_cast<uintptr_t>(&ki);
    const int32_t r = ring_call_retry(libc_ring(), sq);
    if (r < 0) {
        errno = (r == abi::kErrAgain) ? ETIMEDOUT : ENOENT;
        return -1;
    }
    st->st_ino = ki.inode;
    st->st_mode = (ki.kind == 2u) ? (S_IFDIR | 0755u) : (S_IFREG | 0644u);
    st->st_size = ki.size;
    st->st_blocks = ki.blocks;
    return 0;
}

int mkdir(const char* path, uint32_t /*mode*/) {
    if (!path) { errno = EINVAL; return -1; }
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kMkdir, 0, reinterpret_cast<uintptr_t>(path),
                                static_cast<uint32_t>(strlen(path)), 0, 12);
    const int32_t r = ring_call_retry(libc_ring(), sq);
    if (r == 0) return 0;
    errno = (r == abi::kErrAgain) ? EAGAIN : EIO;
    return -1;
}

int unlink(const char* path) {
    if (!path) { errno = EINVAL; return -1; }
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kUnlink, 0, reinterpret_cast<uintptr_t>(path),
                                static_cast<uint32_t>(strlen(path)), 0, 13);
    const int32_t r = ring_call_retry(libc_ring(), sq);
    if (r == 0) return 0;
    errno = (r == abi::kErrAgain) ? EAGAIN : ENOENT;
    return -1;
}

int rename(const char* oldpath, const char* newpath) {
    if (!oldpath || !newpath) { errno = EINVAL; return -1; }
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kRename, 0, reinterpret_cast<uintptr_t>(oldpath),
                                static_cast<uint32_t>(strlen(oldpath)), 0, 14);
    sq.aux[0] = reinterpret_cast<uintptr_t>(newpath);
    sq.aux[1] = strlen(newpath);
    const int32_t r = ring_call_retry(libc_ring(), sq);
    if (r == 0) return 0;
    errno = (r == abi::kErrAgain) ? EAGAIN : EIO;
    return -1;
}

struct krnl_dir {
    char buf[512];
    size_t len;
    size_t pos;
    struct dirent ent;
};

DIR* opendir(const char* path) {
    const int fd = open(path, O_RDONLY);
    if (fd < 0) return nullptr;
    auto* d = static_cast<krnl_dir*>(calloc(1, sizeof(krnl_dir)));
    if (!d) { close(fd); return nullptr; }
    const ssize_t n = read(fd, d->buf, sizeof(d->buf) - 1);
    close(fd);
    if (n > 0) {
        d->len = static_cast<size_t>(n);
        d->buf[d->len] = '\0';
    }
    return d;
}

struct dirent* readdir(DIR* d) {
    if (!d) return nullptr;
    while (d->pos < d->len && (d->buf[d->pos] == ' ' || d->buf[d->pos] == '\n' || d->buf[d->pos] == '\r')) {
        ++d->pos;
    }
    if (d->pos >= d->len || d->buf[d->pos] == '\0') return nullptr;
    size_t k = 0;
    while (d->pos < d->len && d->buf[d->pos] != ' ' && d->buf[d->pos] != '\n' &&
           d->buf[d->pos] != '\r' && d->buf[d->pos] != '\0') {
        if (k + 1 < sizeof(d->ent.d_name)) d->ent.d_name[k++] = d->buf[d->pos];
        ++d->pos;
    }
    d->ent.d_name[k] = '\0';
    d->ent.d_type = (k > 0 && d->ent.d_name[k - 1] == '/') ? DT_DIR : DT_REG;
    return &d->ent;
}

void rewinddir(DIR* d) {
    if (d) d->pos = 0;
}

int closedir(DIR* d) {
    if (!d) return -1;
    free(d);
    return 0;
}

int socket(int domain, int type, int /*protocol*/) {
    if (domain != AF_INET || (type != SOCK_STREAM && type != SOCK_DGRAM)) return -1;
    int slot = -1;
    for (int i = 0; i < kMaxSocks; ++i) {
        if (!g_socks[i].used) { slot = i; break; }
    }
    if (slot < 0) return -1;
    const char* clone_path = (type == SOCK_DGRAM) ? "/net/udp/clone" : "/net/tcp/clone";
    const int cfd = open(clone_path, O_RDONLY);
    if (cfd < 0) return -1;
    char idbuf[8]{};
    const ssize_t n = read(cfd, idbuf, sizeof(idbuf) - 1);
    if (n <= 0 || idbuf[0] < '0' || idbuf[0] > '9') {
        close(cfd);
        return -1;
    }
    g_socks[slot].used = true;
    g_socks[slot].is_udp = (type == SOCK_DGRAM);
    g_socks[slot].conn_id = idbuf[0];
    g_socks[slot].clone_fd = cfd;
    g_socks[slot].data_fd = -1;
    g_socks[slot].listen_fd = -1;
    return kSockFdBase + slot;
}

int bind(int sockfd, const struct sockaddr* addr, uint32_t addrlen) {
    if (sockfd < kSockFdBase || sockfd >= kSockFdBase + kMaxSocks || !addr || addrlen < sizeof(sockaddr_in)) return -1;
    SockSlot& s = g_socks[sockfd - kSockFdBase];
    if (!s.used) return -1;
    const auto* sin = reinterpret_cast<const sockaddr_in*>(addr);
    const uint16_t port = abi::be16_to_cpu(sin->sin_port);
    char ctl_path[32];
    snprintf(ctl_path, sizeof(ctl_path), "/net/%s/%c/ctl", s.is_udp ? "udp" : "tcp", s.conn_id);
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "announce %u", static_cast<uint32_t>(port));
    const int ctl_fd = open(ctl_path, O_WRONLY);
    if (ctl_fd < 0) return -1;
    const ssize_t wr = write(ctl_fd, cmd, strlen(cmd));
    close(ctl_fd);
    return (wr >= 0) ? 0 : -1;
}

int listen(int sockfd, int /*backlog*/) {
    if (sockfd < kSockFdBase || sockfd >= kSockFdBase + kMaxSocks) return -1;
    SockSlot& s = g_socks[sockfd - kSockFdBase];
    if (!s.used || s.is_udp) return -1;
    char lpath[32];
    snprintf(lpath, sizeof(lpath), "/net/tcp/%c/listen", s.conn_id);
    s.listen_fd = open(lpath, O_RDONLY);
    return (s.listen_fd >= 0) ? 0 : -1;
}

int accept(int sockfd, struct sockaddr* /*addr*/, uint32_t* /*addrlen*/) {
    if (sockfd < kSockFdBase || sockfd >= kSockFdBase + kMaxSocks) return -1;
    SockSlot& s = g_socks[sockfd - kSockFdBase];
    if (!s.used || s.listen_fd < 0) return -1;
    char idbuf[8]{};
    for (int tries = 0; tries < 300; ++tries) {
        idbuf[0] = '\0';
        const ssize_t n = read(s.listen_fd, idbuf, sizeof(idbuf) - 1);
        if (n > 0 && idbuf[0] >= '0' && idbuf[0] <= '9') break;
        (void)ring_call_retry(libc_ring(), usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10, 2));
    }
    if (idbuf[0] < '0' || idbuf[0] > '9') return -1;
    int slot = -1;
    for (int i = 0; i < kMaxSocks; ++i) {
        if (!g_socks[i].used) { slot = i; break; }
    }
    if (slot < 0) return -1;
    g_socks[slot].used = true;
    g_socks[slot].is_udp = false;
    g_socks[slot].conn_id = idbuf[0];
    g_socks[slot].clone_fd = -1;
    g_socks[slot].listen_fd = -1;
    char dpath[32];
    snprintf(dpath, sizeof(dpath), "/net/tcp/%c/data", idbuf[0]);
    g_socks[slot].data_fd = open(dpath, O_RDWR);
    return (g_socks[slot].data_fd >= 0) ? (kSockFdBase + slot) : -1;
}

int connect(int sockfd, const struct sockaddr* addr, uint32_t addrlen) {
    if (sockfd < kSockFdBase || sockfd >= kSockFdBase + kMaxSocks || !addr || addrlen < sizeof(sockaddr_in)) return -1;
    SockSlot& s = g_socks[sockfd - kSockFdBase];
    if (!s.used) return -1;
    const auto* sin = reinterpret_cast<const sockaddr_in*>(addr);
    const uint32_t ip = abi::be32_to_cpu(sin->sin_addr.s_addr);
    const uint16_t port = abi::be16_to_cpu(sin->sin_port);
    char ctl_path[32];
    snprintf(ctl_path, sizeof(ctl_path), "/net/%s/%c/ctl", s.is_udp ? "udp" : "tcp", s.conn_id);
    char cmd[48];
    snprintf(cmd, sizeof(cmd), "connect %u.%u.%u.%u!%u",
             (ip >> 24) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 8) & 0xFFu, ip & 0xFFu,
             static_cast<uint32_t>(port));
    const int ctl_fd = open(ctl_path, O_WRONLY);
    if (ctl_fd < 0) return -1;
    const ssize_t wr = write(ctl_fd, cmd, strlen(cmd));
    close(ctl_fd);
    if (wr < 0) return -1;
    char data_path[32];
    snprintf(data_path, sizeof(data_path), "/net/%s/%c/data", s.is_udp ? "udp" : "tcp", s.conn_id);
    s.data_fd = open(data_path, O_RDWR);
    return (s.data_fd >= 0) ? 0 : -1;
}

ssize_t send(int sockfd, const void* buf, size_t len, int /*flags*/) {
    if (sockfd < kSockFdBase || sockfd >= kSockFdBase + kMaxSocks) return -1;
    SockSlot& s = g_socks[sockfd - kSockFdBase];
    if (!s.used || s.data_fd < 0) return -1;
    return write(s.data_fd, buf, len);
}

ssize_t recv(int sockfd, void* buf, size_t len, int /*flags*/) {
    if (sockfd < kSockFdBase || sockfd >= kSockFdBase + kMaxSocks) return -1;
    SockSlot& s = g_socks[sockfd - kSockFdBase];
    if (!s.used || s.data_fd < 0) return -1;
    for (int tries = 0; tries < 100; ++tries) {
        const ssize_t n = read(s.data_fd, buf, len);
        if (n > 0) return n;
        (void)ring_call_retry(libc_ring(), usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10, 2));
    }
    return 0;
}

int pipe(int fds[2]) {
    int32_t p[2] = {-1, -1};
    const int32_t r = usr::ring_call(libc_ring(), usr::make_sqe(abi::OpCode::kPipe, 0,
                                                                reinterpret_cast<uintptr_t>(p),
                                                                sizeof(p), 0, 4));
    if (r == 0) {
        fds[0] = p[0];
        fds[1] = p[1];
    }
    return static_cast<int>(r);
}

pid_t fork(void) {
    const pid_t r = static_cast<pid_t>(usr::ring_call(libc_ring(), usr::make_sqe(abi::OpCode::kFork, 0, 0, 0, 0, 5)));
    if (r == 0) {
        g_shm_id = 0;
        g_shm_buf = nullptr;
    }
    return r;
}

pid_t getpid(void) {
    return g_pid;
}

pid_t waitpid(pid_t pid, int* status, int /*options*/) {
    const int32_t rc = ring_call_retry(libc_ring(), usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(pid), 0, 0, 0, 6));
    if (rc < 0) {
        errno = (rc == abi::kErrAgain) ? EAGAIN : ECHILD;
        return -1;
    }
    if (status) *status = static_cast<int>(rc);
    return pid;
}

void _exit(int status) {
    usr::ring_call(libc_ring(), usr::make_sqe(abi::OpCode::kExit, 0, 0, 0, static_cast<uint32_t>(status), 7));
    for (;;) {}
}

void exit(int status) {
    _exit(status);
}

void* malloc(size_t size) {
    if (size == 0) return nullptr;
    if (size > static_cast<size_t>(0x7FFFF000u) - 15u) return nullptr;
    size = (size + 15u) & ~static_cast<size_t>(15u);
    for (HeapBlk* b = g_heap_head; b != nullptr; b = b->next) {
        if (!b->used && b->size >= size) {
            if (b->size >= size + sizeof(HeapBlk) + 16u) {
                auto* split = reinterpret_cast<HeapBlk*>(reinterpret_cast<uint8_t*>(b + 1) + size);
                split->size = b->size - size - sizeof(HeapBlk);
                split->used = false;
                split->next = b->next;
                b->size = size;
                b->next = split;
            }
            b->used = true;
            return b + 1;
        }
    }
    HeapBlk* nb = grow_heap(size);
    if (!nb) return nullptr;
    nb->used = true;
    return nb + 1;
}

void* calloc(size_t nmemb, size_t size) {
    if (nmemb == 0u || size == 0u) return malloc(0u);
    if (nmemb > 0x7FFF0000u || size > 0x7FFF0000u) return nullptr;
    if (nmemb > 0x7FFF0000u / size) return nullptr;
    const size_t total = nmemb * size;
    void* p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void* realloc(void* ptr, size_t size) {
    if (!ptr) return malloc(size);
    if (size == 0) { free(ptr); return nullptr; }
    auto* b = reinterpret_cast<HeapBlk*>(ptr) - 1;
    if (b->size >= size) return ptr;
    void* np = malloc(size);
    if (!np) return nullptr;
    memcpy(np, ptr, b->size);
    free(ptr);
    return np;
}

void free(void* ptr) {
    if (!ptr) return;
    auto* b = reinterpret_cast<HeapBlk*>(ptr) - 1;
    b->used = false;
    for (HeapBlk* cur = g_heap_head; cur != nullptr; ) {
        if (!cur->used && cur->next != nullptr && !cur->next->used &&
            reinterpret_cast<uint8_t*>(cur + 1) + cur->size == reinterpret_cast<uint8_t*>(cur->next)) {
            cur->size += sizeof(HeapBlk) + cur->next->size;
            cur->next = cur->next->next;
        } else {
            cur = cur->next;
        }
    }
}

int atoi(const char* s) {
    bool neg = false;
    while (*s == ' ') ++s;
    if (*s == '-') { neg = true; ++s; }
    int v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); ++s; }
    return neg ? -v : v;
}

static uint64_t u64_divmod(uint64_t n, uint32_t d, uint32_t* rem_out) {
    uint64_t q = 0, r = 0;
    for (int i = 63; i >= 0; --i) {
        r = (r << 1) | ((n >> i) & 1ULL);
        if (r >= d) { r -= d; q |= (1ULL << i); }
    }
    if (rem_out) *rem_out = static_cast<uint32_t>(r);
    return q;
}

int vsnprintf(char* buf, size_t cap, const char* fmt, va_list ap) {
    size_t pos = 0;
    auto emit = [&](char c) {
        if (cap > 0 && pos + 1 < cap) buf[pos] = c;
        ++pos;
    };
    auto emit_pad = [&](int count, char ch) {
        for (int k = 0; k < count; ++k) emit(ch);
    };
    for (size_t i = 0; fmt[i] != '\0'; ++i) {
        if (fmt[i] != '%') {
            emit(fmt[i]);
            continue;
        }
        ++i;
        if (fmt[i] == '\0') break;
        bool left = false, plus = false, space = false, zero = false, alt = false;
        while (true) {
            if (fmt[i] == '-') { left = true; ++i; }
            else if (fmt[i] == '+') { plus = true; ++i; }
            else if (fmt[i] == ' ') { space = true; ++i; }
            else if (fmt[i] == '0') { zero = true; ++i; }
            else if (fmt[i] == '#') { alt = true; ++i; }
            else break;
        }
        (void)alt;
        int width = 0;
        if (fmt[i] == '*') { width = va_arg(ap, int); if (width < 0) { left = true; width = -width; } ++i; }
        else while (fmt[i] >= '0' && fmt[i] <= '9') { width = width * 10 + (fmt[i++] - '0'); }
        int prec = -1;
        if (fmt[i] == '.') {
            ++i;
            prec = 0;
            if (fmt[i] == '*') { prec = va_arg(ap, int); if (prec < 0) prec = -1; ++i; }
            else while (fmt[i] >= '0' && fmt[i] <= '9') { prec = prec * 10 + (fmt[i++] - '0'); }
        }
        int lmod = 0;
        if (fmt[i] == 'l') { lmod = 1; ++i; if (fmt[i] == 'l') { lmod = 2; ++i; } }
        else if (fmt[i] == 'h') { ++i; if (fmt[i] == 'h') ++i; }
        else if (fmt[i] == 'z' || fmt[i] == 't') { lmod = (sizeof(size_t) == 8) ? 2 : 0; ++i; }

        const char spec = fmt[i];
        if (spec == '\0') break;
        if (spec == '%') {
            emit('%');
        } else if (spec == 'c') {
            const char ch = static_cast<char>(va_arg(ap, int));
            if (!left && width > 1) emit_pad(width - 1, ' ');
            emit(ch);
            if (left && width > 1) emit_pad(width - 1, ' ');
        } else if (spec == 's') {
            const char* s = va_arg(ap, const char*);
            if (!s) s = "(null)";
            size_t len = strlen(s);
            if (prec >= 0 && static_cast<size_t>(prec) < len) len = static_cast<size_t>(prec);
            const int pad = (width > static_cast<int>(len)) ? (width - static_cast<int>(len)) : 0;
            if (!left) emit_pad(pad, ' ');
            for (size_t k = 0; k < len; ++k) emit(s[k]);
            if (left) emit_pad(pad, ' ');
        } else if (spec == 'd' || spec == 'i' || spec == 'u' || spec == 'x' || spec == 'X' || spec == 'o' || spec == 'p') {
            bool is_signed = (spec == 'd' || spec == 'i');
            uint64_t uv = 0;
            bool neg = false;
            if (spec == 'p') {
                uv = reinterpret_cast<uintptr_t>(va_arg(ap, void*));
            } else if (is_signed) {
                int64_t sv = (lmod == 2) ? va_arg(ap, long long) : (lmod == 1) ? va_arg(ap, long) : va_arg(ap, int);
                if (sv < 0) { neg = true; uv = static_cast<uint64_t>(-sv); }
                else uv = static_cast<uint64_t>(sv);
            } else {
                uv = (lmod == 2) ? va_arg(ap, unsigned long long) : (lmod == 1) ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int);
            }
            const uint32_t base = (spec == 'x' || spec == 'X' || spec == 'p') ? 16u : (spec == 'o' ? 8u : 10u);
            const char* digs = (spec == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
            char tmp[32];
            int n = 0;
            if (uv == 0) {
                if (prec != 0) tmp[n++] = '0';
            } else {
                while (uv > 0) { uint32_t rem = 0; uv = u64_divmod(uv, base, &rem); tmp[n++] = digs[rem]; }
            }
            const char* pfx = "";
            if (spec == 'p') pfx = "0x";
            else if (neg) pfx = "-";
            else if (plus && is_signed) pfx = "+";
            else if (space && is_signed) pfx = " ";
            const int plen = static_cast<int>(strlen(pfx));
            const int zpad = (prec > n) ? (prec - n) : 0;
            const int total = plen + zpad + n;
            const int pad = (width > total) ? (width - total) : 0;
            if (!left && (!zero || prec >= 0)) emit_pad(pad, ' ');
            for (int k = 0; k < plen; ++k) emit(pfx[k]);
            if (!left && zero && prec < 0) emit_pad(pad, '0');
            emit_pad(zpad, '0');
            while (n > 0) emit(tmp[--n]);
            if (left) emit_pad(pad, ' ');
        } else if (spec == 'f' || spec == 'F' || spec == 'e' || spec == 'E' || spec == 'g' || spec == 'G') {
            double v = va_arg(ap, double);
            char fbuf[64];
            int fp = 0;
            if (isnan(v)) {
                fbuf[fp++] = 'n'; fbuf[fp++] = 'a'; fbuf[fp++] = 'n';
            } else if (isinf(v)) {
                if (v < 0.0) fbuf[fp++] = '-';
                fbuf[fp++] = 'i'; fbuf[fp++] = 'n'; fbuf[fp++] = 'f';
            } else {
                if (v < 0.0) { fbuf[fp++] = '-'; v = -v; }
                else if (plus) fbuf[fp++] = '+';
                else if (space) fbuf[fp++] = ' ';
                int p = (prec >= 0) ? prec : 6;
                if (p > 9) p = 9;
                uint32_t scale_i = 1u;
                for (int k = 0; k < p; ++k) scale_i *= 10u;
                constexpr double kB30 = 1073741824.0;
                constexpr double kMaxVal = kB30 * kB30 - 1024.0; // < 2^60, fits in uint64_t
                if (v > kMaxVal) v = kMaxVal;
                const int32_t hi = static_cast<int32_t>(v / kB30);
                const double rem_d = v - static_cast<double>(hi) * kB30;
                int32_t lo = static_cast<int32_t>(rem_d);
                if (lo < 0) lo = 0;
                uint64_t ipart = (static_cast<uint64_t>(static_cast<uint32_t>(hi)) << 30) |
                                 static_cast<uint64_t>(static_cast<uint32_t>(lo));
                const double frac_d = (rem_d - static_cast<double>(lo)) *
                                      static_cast<double>(static_cast<int32_t>(scale_i)) + 0.5;
                uint32_t fpart = (frac_d > 0.0) ? static_cast<uint32_t>(static_cast<int32_t>(frac_d)) : 0u;
                if (fpart >= scale_i) { fpart -= scale_i; ++ipart; }
                char itmp[24];
                int in = 0;
                uint64_t t = ipart;
                if (t == 0) itmp[in++] = '0';
                else while (t > 0) {
                    uint32_t rem = 0u;
                    t = abi::divmod_u64_u32(t, 10u, &rem);
                    itmp[in++] = static_cast<char>('0' + rem);
                }
                while (in > 0 && fp < 60) fbuf[fp++] = itmp[--in];
                if (p > 0 && fp < 60) {
                    fbuf[fp++] = '.';
                    char ftmp[16];
                    uint32_t ft = fpart;
                    for (int k = p - 1; k >= 0; --k) { ftmp[k] = static_cast<char>('0' + (ft % 10u)); ft /= 10u; }
                    int flen = p;
                    if (spec == 'g' || spec == 'G') {
                        while (flen > 0 && ftmp[flen - 1] == '0') --flen;
                        if (flen == 0) --fp; // drop trailing '.'
                    }
                    for (int k = 0; k < flen && fp < 62; ++k) fbuf[fp++] = ftmp[k];
                }
            }
            const int pad = (width > fp) ? (width - fp) : 0;
            if (!left) emit_pad(pad, zero ? '0' : ' ');
            for (int k = 0; k < fp; ++k) emit(fbuf[k]);
            if (left) emit_pad(pad, ' ');
        }
    }
    if (cap > 0) buf[(pos < cap) ? pos : (cap - 1)] = '\0';
    return static_cast<int>(pos);
}

int vsprintf(char* buf, const char* fmt, va_list ap) {
    return vsnprintf(buf, 65536u, fmt, ap);
}

int sprintf(char* buf, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, 65536u, fmt, ap);
    va_end(ap);
    return n;
}

int snprintf(char* buf, size_t cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

char* getenv(const char* name) {
    if (!name || name[0] == '\0') return nullptr;
    if (!g_env_cached) {
        const ssize_t n = readfile(AT_FDCWD, "/proc/env", g_env_buf, sizeof(g_env_buf) - 1, 0);
        if (n <= 0) {
            g_env_buf[0] = '\0';
        } else {
            g_env_buf[n] = '\0';
        }
        g_env_cached = true;
    }
    if (g_env_buf[0] == '\0') return nullptr;
    const size_t nlen = strlen(name);
    const char* p = g_env_buf;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\n') ++p;
        if (*p == '\0') break;
        const char* start = p;
        while (*p != '\0' && *p != ' ' && *p != '\n') ++p;
        const size_t tlen = static_cast<size_t>(p - start);
        if (tlen > nlen && strncmp(start, name, nlen) == 0 && start[nlen] == '=') {
            size_t vlen = tlen - nlen - 1;
            if (vlen >= sizeof(g_env_val)) vlen = sizeof(g_env_val) - 1;
            memcpy(g_env_val, start + nlen + 1, vlen);
            g_env_val[vlen] = '\0';
            return g_env_val;
        }
    }
    return nullptr;
}

int setenv(const char* name, const char* value, int /*overwrite*/) {
    if (!name || !value) return -1;
    char cur[256]{};
    const int rfd = open("/proc/env", O_RDONLY);
    size_t pos = 0;
    if (rfd >= 0) {
        const ssize_t n = read(rfd, cur, sizeof(cur) - 1);
        close(rfd);
        if (n > 0) pos = static_cast<size_t>(n);
    }
    if (pos > 0 && cur[pos - 1] != ' ' && pos + 1 < sizeof(cur)) cur[pos++] = ' ';
    const int added = snprintf(cur + pos, sizeof(cur) - pos, "%s=%s", name, value);
    if (added < 0) return -1;
    pos += static_cast<size_t>(added);
    if (pos >= sizeof(cur)) pos = sizeof(cur) - 1;
    const int wfd = open("/proc/env", O_WRONLY);
    if (wfd < 0) return -1;
    const ssize_t wr = write(wfd, cur, pos);
    close(wfd);
    g_env_cached = false;
    return (wr >= 0) ? 0 : -1;
}

FILE* fopen(const char* path, const char* mode) {
    if (!path || !mode) return nullptr;
    int flags = O_RDONLY;
    if (mode[0] == 'w') flags = O_WRONLY | O_CREAT | O_TRUNC;
    else if (mode[0] == 'a') flags = O_WRONLY | O_CREAT | O_APPEND;
    else if (mode[0] == 'r' && (mode[1] == '+' || (mode[1] == 'b' && mode[2] == '+'))) flags = O_RDWR;
    const int fd = open(path, flags);
    if (fd < 0) return nullptr;
    auto* f = static_cast<krnl_file*>(calloc(1, sizeof(krnl_file)));
    if (!f) { close(fd); return nullptr; }
    f->fd = fd;
    f->unget_ch = -1;
    return f;
}

FILE* fdopen(int fd, const char* /*mode*/) {
    if (fd < 0) return nullptr;
    auto* f = static_cast<krnl_file*>(calloc(1, sizeof(krnl_file)));
    if (!f) return nullptr;
    f->fd = fd;
    f->unget_ch = -1;
    return f;
}

int fclose(FILE* stream) {
    if (!stream) return -1;
    const int rc = close(stream->fd);
    if (!stream->is_std) free(stream);
    return rc;
}

int fflush(FILE* /*stream*/) { return 0; }
int fileno(FILE* stream) { return stream ? stream->fd : -1; }
int setvbuf(FILE* /*stream*/, char* /*buf*/, int /*mode*/, size_t /*size*/) { return 0; }
int feof(FILE* stream) { return (stream && stream->eof) ? 1 : 0; }
int ferror(FILE* stream) { return (stream && stream->err) ? 1 : 0; }
void clearerr(FILE* stream) { if (stream) { stream->eof = false; stream->err = false; } }

int fseek(FILE* stream, long offset, int whence) {
    if (!stream) return -1;
    int64_t base = 0;
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = static_cast<int64_t>(stream->offset);
    else if (whence == SEEK_END) {
        struct stat st{};
        if (fstat(stream->fd, &st) == 0) base = static_cast<int64_t>(st.st_size);
        else base = static_cast<int64_t>(stream->offset);
    } else return -1;
    const int64_t np = base + static_cast<int64_t>(offset);
    if (np < 0) return -1;
    stream->offset = static_cast<uint32_t>(np);
    stream->eof = false;
    stream->unget_ch = -1;
    return 0;
}

long ftell(FILE* stream) {
    if (!stream) return -1L;
    return static_cast<long>(stream->offset);
}

void rewind(FILE* stream) {
    if (stream) { fseek(stream, 0, SEEK_SET); clearerr(stream); }
}

size_t fread(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    if (!ptr || !stream || size == 0 || nmemb == 0) return 0;
    const size_t want = size * nmemb;
    auto* dst = static_cast<uint8_t*>(ptr);
    size_t done = 0;
    if (stream->unget_ch >= 0 && done < want) {
        dst[done++] = static_cast<uint8_t>(stream->unget_ch);
        stream->unget_ch = -1;
    }
    while (done < want) {
        const ssize_t r = read_at(stream->fd, dst + done, want - done, stream->offset);
        if (r <= 0) {
            stream->eof = true;
            break;
        }
        done += static_cast<size_t>(r);
        stream->offset += static_cast<uint32_t>(r);
    }
    return done / size;
}

int fgetc(FILE* stream) {
    unsigned char ch = 0;
    return (fread(&ch, 1, 1, stream) == 1) ? static_cast<int>(ch) : EOF;
}
int getc(FILE* stream) { return fgetc(stream); }
int getchar(void) { return fgetc(stdin); }
int ungetc(int c, FILE* stream) {
    if (!stream || c == EOF) return EOF;
    stream->unget_ch = static_cast<unsigned char>(c);
    stream->eof = false;
    return c;
}
int fputc(int c, FILE* stream) {
    const unsigned char ch = static_cast<unsigned char>(c);
    return (fwrite(&ch, 1, 1, stream) == 1) ? static_cast<int>(ch) : EOF;
}
int putc(int c, FILE* stream) { return fputc(c, stream); }
int putchar(int c) { return fputc(c, stdout); }
int fputs(const char* s, FILE* stream) {
    if (!s || !stream) return EOF;
    const size_t n = strlen(s);
    return (fwrite(s, 1, n, stream) == n) ? static_cast<int>(n) : EOF;
}

ssize_t write_at(int fd, const void* buf, size_t count, uint32_t offset) {
    if (count == 0) return 0;
    const auto* src = static_cast<const char*>(buf);
    size_t done = 0;
    while (done < count) {
        const size_t rem = count - done;
        if (rem <= sizeof(abi::IpcMsg::data)) {
            abi::Sqe sq = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd),
                                        reinterpret_cast<uintptr_t>(src + done),
                                        static_cast<uint32_t>(rem), 0, 2);
            sq.aux[1] = offset + static_cast<uint32_t>(done);
            const int32_t r = ring_call_retry(libc_ring(), sq);
            if (r == abi::kErrAgain) { errno = EAGAIN; return (done > 0) ? static_cast<ssize_t>(done) : -1; }
            if (r <= 0) return (done > 0) ? static_cast<ssize_t>(done) : static_cast<ssize_t>(r);
            done += static_cast<size_t>(r);
        } else if (ensure_libc_shm()) {
            const size_t chunk = (rem > 2048u) ? 2048u : rem;
            memcpy(g_shm_buf + 2048, src + done, chunk);
            abi::Sqe sq = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd), 0,
                                        static_cast<uint32_t>(chunk), 0, 2);
            sq.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
            sq.aux[0] = g_shm_id;
            sq.offset = 2048;
            sq.aux[1] = offset + static_cast<uint32_t>(done);
            const int32_t r = ring_call_retry(libc_ring(), sq);
            if (r == abi::kErrAgain) { errno = EAGAIN; return (done > 0) ? static_cast<ssize_t>(done) : -1; }
            if (r <= 0) return (done > 0) ? static_cast<ssize_t>(done) : static_cast<ssize_t>(r);
            done += static_cast<size_t>(r);
        } else {
            return (done > 0) ? static_cast<ssize_t>(done) : -1;
        }
    }
    return static_cast<ssize_t>(done);
}

size_t fwrite(const void* ptr, size_t size, size_t nmemb, FILE* stream) {
    if (!ptr || !stream || size == 0 || nmemb == 0) return 0;
    const size_t total = size * nmemb;
    const ssize_t w = stream->is_std
        ? write(stream->fd, ptr, total)
        : write_at(stream->fd, ptr, total, stream->offset);
    if (w <= 0) return 0;
    stream->offset += static_cast<uint32_t>(w);
    return static_cast<size_t>(w) / size;
}

char* fgets(char* s, int size, FILE* stream) {
    if (!s || size <= 1 || !stream || stream->eof) return nullptr;
    const size_t n = fread(s, 1, static_cast<size_t>(size - 1), stream);
    if (n == 0) return nullptr;
    s[n] = '\0';
    for (size_t i = 0; i < n; ++i) {
        if (s[i] == '\n') {
            s[i + 1] = '\0';
            if (!stream->is_std && i + 1 < n) {
                stream->offset -= static_cast<uint32_t>(n - (i + 1));
                stream->eof = false;
            }
            break;
        }
    }
    return s;
}

int vfprintf(FILE* stream, const char* fmt, va_list ap) {
    char buf[1024];
    const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n <= 0) return n;
    const size_t len = (static_cast<size_t>(n) < sizeof(buf)) ? static_cast<size_t>(n) : (sizeof(buf) - 1);
    fwrite(buf, 1, len, stream);
    return n;
}

int fprintf(FILE* stream, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int n = vfprintf(stream, fmt, ap);
    va_end(ap);
    return n;
}

int vprintf(const char* fmt, va_list ap) {
    return vfprintf(stdout, fmt, ap);
}

int printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int n = vfprintf(stdout, fmt, ap);
    va_end(ap);
    return n;
}

int vsscanf(const char* str, const char* fmt, va_list ap) {
    if (!str || !fmt) return 0;
    int assigned = 0;
    const char* s = str;
    for (const char* f = fmt; *f; ++f) {
        if (isspace(static_cast<unsigned char>(*f))) {
            while (isspace(static_cast<unsigned char>(*s))) ++s;
            continue;
        }
        if (*f != '%') {
            if (*s != *f) break;
            ++s;
            continue;
        }
        ++f;
        if (*f == '%') { if (*s != '%') break; ++s; continue; }
        size_t width = 0;
        while (*f >= '0' && *f <= '9') {
            width = width * 10u + static_cast<size_t>(*f - '0');
            ++f;
        }
        bool is_long = false;
        if (*f == 'l') { is_long = true; ++f; }
        if (*f == '\0') break;
        if (*f == 'd' || *f == 'i' || *f == 'u' || *f == 'x') {
            while (isspace(static_cast<unsigned char>(*s))) ++s;
            char* end = nullptr;
            const int base = (*f == 'x') ? 16 : (*f == 'i' ? 0 : 10);
            const long v = strtol(s, &end, base);
            if (end == s) break;
            s = end;
            if (is_long) *va_arg(ap, long*) = v;
            else *va_arg(ap, int*) = static_cast<int>(v);
            ++assigned;
        } else if (*f == 'f' || *f == 'g' || *f == 'e') {
            while (isspace(static_cast<unsigned char>(*s))) ++s;
            char* end = nullptr;
            const double v = strtod(s, &end);
            if (end == s) break;
            s = end;
            if (is_long) *va_arg(ap, double*) = v;
            else *va_arg(ap, float*) = static_cast<float>(v);
            ++assigned;
        } else if (*f == 's') {
            while (isspace(static_cast<unsigned char>(*s))) ++s;
            if (*s == '\0') break;
            char* dst = va_arg(ap, char*);
            size_t count = 0;
            while (*s && !isspace(static_cast<unsigned char>(*s)) && (width == 0 || count < width)) {
                *dst++ = *s++;
                ++count;
            }
            *dst = '\0';
            ++assigned;
        } else if (*f == 'c') {
            if (*s == '\0') break;
            *va_arg(ap, char*) = *s++;
            ++assigned;
        }
    }
    return assigned;
}

int sscanf(const char* str, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int n = vsscanf(str, fmt, ap);
    va_end(ap);
    return n;
}

int fscanf(FILE* stream, const char* fmt, ...) {
    char line[256]{};
    if (!fgets(line, sizeof(line), stream)) return EOF;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsscanf(line, fmt, ap);
    va_end(ap);
    return n;
}

int remove(const char* path) { return unlink(path); }

void perror(const char* s) {
    if (s && s[0]) fprintf(stderr, "%s: %s\n", s, strerror(errno));
    else fprintf(stderr, "%s\n", strerror(errno));
}

int puts(const char* s) {
    const size_t n = strlen(s);
    write(1, s, n);
    const char nl = '\n';
    write(1, &nl, 1);
    return static_cast<int>(n + 1);
}

static bool parse_dotted_ipv4(const char* s, uint32_t* be_out) {
    uint32_t parts[4] = {0, 0, 0, 0};
    int idx = 0;
    bool has_digit = false;
    for (const char* p = s; *p != '\0' && *p != '\n' && *p != '\r'; ++p) {
        if (*p == '.') {
            if (!has_digit || idx >= 3) return false;
            ++idx;
            has_digit = false;
        } else if (*p >= '0' && *p <= '9') {
            parts[idx] = parts[idx] * 10u + static_cast<uint32_t>(*p - '0');
            if (parts[idx] > 255u) return false;
            has_digit = true;
        } else {
            return false;
        }
    }
    if (idx != 3 || !has_digit) return false;
    const uint32_t h = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
    *be_out = abi::cpu_to_be32(h);
    return true;
}

int dns_resolve(const char* host, uint32_t* ipv4_be_out) {
    if (!host || !ipv4_be_out || host[0] == '\0') return -1;
    if (parse_dotted_ipv4(host, ipv4_be_out)) return 0;
    const int fd = open("/net/dns", O_RDWR);
    if (fd < 0) return -1;
    char q[80]{};
    const int qn = snprintf(q, sizeof(q), "resolve %s", host);
    if (qn > 0) write(fd, q, static_cast<size_t>(qn));
    char resp[32]{};
    const ssize_t rn = read(fd, resp, sizeof(resp) - 1);
    close(fd);
    if (rn <= 0) return -1;
    resp[rn] = '\0';
    return parse_dotted_ipv4(resp, ipv4_be_out) ? 0 : -1;
}

static int write_ctl_cmd(const char* ctl_path, const char* cmd) {
    const int fd = open(ctl_path, O_WRONLY);
    if (fd < 0) return -1;
    const size_t n = strlen(cmd);
    const ssize_t r = write(fd, cmd, n);
    close(fd);
    return (r > 0) ? 0 : -1;
}

int symlink(const char* target, const char* linkpath) {
    if (!target || !linkpath) return -1;
    if (strncmp(linkpath, "/ext2/", 6) == 0) {
        char cmd[128]{};
        const char* t = (strncmp(target, "/ext2/", 6) == 0) ? (target + 6) : target;
        snprintf(cmd, sizeof(cmd), "symlink %s %s", linkpath + 6, t);
        return write_ctl_cmd("/ext2/.ctl", cmd);
    }
    if (strncmp(linkpath, "/fs/", 4) == 0) {
        char cmd[128]{};
        snprintf(cmd, sizeof(cmd), "symlink %s %s", linkpath + 4, target);
        return write_ctl_cmd("/fs/ctl", cmd);
    }
    return -1;
}

int chmod(const char* path, uint32_t mode) {
    if (!path) return -1;
    char oct[8]{};
    oct[0] = '0';
    oct[1] = static_cast<char>('0' + ((mode >> 6) & 7u));
    oct[2] = static_cast<char>('0' + ((mode >> 3) & 7u));
    oct[3] = static_cast<char>('0' + (mode & 7u));
    oct[4] = '\0';
    if (strncmp(path, "/ext2/", 6) == 0) {
        char cmd[128]{};
        snprintf(cmd, sizeof(cmd), "chmod %s %s", oct, path + 6);
        return write_ctl_cmd("/ext2/.ctl", cmd);
    }
    if (strncmp(path, "/fs/", 4) == 0) {
        char cmd[128]{};
        snprintf(cmd, sizeof(cmd), "chmod %s %s", oct, path + 4);
        return write_ctl_cmd("/fs/ctl", cmd);
    }
    return -1;
}

int fsync(int /*fd*/) {
    sync();
    return 0;
}

void sync(void) {
    (void)write_ctl_cmd("/ext2/.ctl", "sync");
    (void)write_ctl_cmd("/fs/ctl", "sync");
}

char* strchr(const char* s, int c) {
    const char ch = static_cast<char>(c);
    for (; *s != '\0'; ++s) {
        if (*s == ch) return const_cast<char*>(s);
    }
    return (ch == '\0') ? const_cast<char*>(s) : nullptr;
}

char* strtok(char* str, const char* delim) {
    static char* saved = nullptr;
    char* p = str ? str : saved;
    if (!p) return nullptr;
    while (*p != '\0' && strchr(delim, *p) != nullptr) ++p;
    if (*p == '\0') { saved = nullptr; return nullptr; }
    char* tok = p;
    while (*p != '\0' && strchr(delim, *p) == nullptr) ++p;
    if (*p != '\0') {
        *p = '\0';
        saved = p + 1;
    } else {
        saved = nullptr;
    }
    return tok;
}

void qsort(void* base, size_t nmemb, size_t size, int (*compar)(const void*, const void*)) {
    if (!base || nmemb < 2 || size == 0 || !compar) return;
    auto* bytes = static_cast<uint8_t*>(base);
    auto swap_elem = [&](size_t a, size_t b) {
        uint8_t* pa = bytes + a * size;
        uint8_t* pb = bytes + b * size;
        for (size_t k = 0; k < size; ++k) {
            const uint8_t tmp = pa[k];
            pa[k] = pb[k];
            pb[k] = tmp;
        }
    };
    for (size_t gap = nmemb / 2; gap > 0; gap /= 2) {
        for (size_t i = gap; i < nmemb; ++i) {
            for (size_t j = i; j >= gap && compar(bytes + (j - gap) * size, bytes + j * size) > 0; j -= gap) {
                swap_elem(j - gap, j);
            }
        }
    }
}

int system(const char* command) {
    if (!command) return 1;
    static constexpr char kShMod[] = "sh";
    char args[192]{};
    const int alen = snprintf(args, sizeof(args), "sh -c %s", command);
    if (alen <= 0) return -1;
    abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, 0, reinterpret_cast<uintptr_t>(kShMod),
                                sizeof(kShMod) - 1, 2u, 240);
    sp.aux[0] = reinterpret_cast<uintptr_t>(args);
    sp.aux[1] = static_cast<uint64_t>(alen);
    const int32_t pid = usr::ring_call(g_ring, sp);
    if (pid < 0) return -1;
    int st = 0;
    waitpid(pid, &st, 0);
    return st;
}

int kill(pid_t pid, int sig) {
    if (pid <= 0 || sig <= 0 || sig > 31) return -1;
    const int32_t r = usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kSignal,
                                                           static_cast<uint32_t>(pid), 0, 0,
                                                           static_cast<uint32_t>(sig), 241));
    return (r == 0) ? 0 : -1;
}

int usleep(uint32_t usec) {
    if (usec == 0) {
        usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 242));
        return 0;
    }
    uint32_t ms = (usec + 999u) / 1000u;
    (void)ring_call_retry(g_ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, ms, 242));
    return 0;
}

unsigned int sleep(unsigned int seconds) {
    if (seconds > 0) usleep(seconds * 1000000u);
    return 0;
}

void* mmap(void* /*addr*/, size_t length, int prot, int /*flags*/, int /*fd*/, off_t /*offset*/) {
    if (length == 0) return MAP_FAILED;
    const size_t aligned = (length + 4095u) & ~static_cast<size_t>(4095u);
    uint32_t kprot = 0;
    if (prot & PROT_READ)  kprot |= abi::kProtRead;
    if (prot & PROT_WRITE) kprot |= abi::kProtWrite;
    if (prot & PROT_EXEC)  kprot |= abi::kProtExec;
    uint64_t va = 0;
    abi::Sqe mp = usr::make_sqe(abi::OpCode::kMap, 0, 0, static_cast<uint32_t>(aligned), kprot, 250);
    mp.aux[0] = reinterpret_cast<uintptr_t>(&va);
    if (usr::ring_call(libc_ring(), mp) != 0 || va == 0) return MAP_FAILED;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(va));
}

int munmap(void* addr, size_t length) {
    if (!addr || length == 0) return -1;
    const size_t aligned = (length + 4095u) & ~static_cast<size_t>(4095u);
    abi::Sqe um = usr::make_sqe(abi::OpCode::kUnmap, 0, reinterpret_cast<uintptr_t>(addr),
                                static_cast<uint32_t>(aligned), 0, 251);
    return (usr::ring_call(libc_ring(), um) == 0) ? 0 : -1;
}

int mprotect(void* /*addr*/, size_t /*len*/, int /*prot*/) { return 0; }

ssize_t sendto(int sockfd, const void* buf, size_t len, int flags,
               const struct sockaddr* dest_addr, socklen_t addrlen) {
    if (dest_addr && addrlen >= sizeof(struct sockaddr_in)) {
        (void)connect(sockfd, dest_addr, addrlen);
    }
    return send(sockfd, buf, len, flags);
}

ssize_t recvfrom(int sockfd, void* buf, size_t len, int flags,
                 struct sockaddr* src_addr, socklen_t* addrlen) {
    if (src_addr && addrlen && *addrlen >= sizeof(struct sockaddr_in)) {
        memset(src_addr, 0, sizeof(struct sockaddr_in));
        src_addr->sa_family = AF_INET;
        *addrlen = sizeof(struct sockaddr_in);
    }
    return recv(sockfd, buf, len, flags);
}

int getsockname(int /*sockfd*/, struct sockaddr* addr, socklen_t* addrlen) {
    if (addr && addrlen && *addrlen >= sizeof(struct sockaddr_in)) {
        memset(addr, 0, sizeof(struct sockaddr_in));
        addr->sa_family = AF_INET;
        *addrlen = sizeof(struct sockaddr_in);
        return 0;
    }
    return -1;
}

int setsockopt(int /*sockfd*/, int /*level*/, int /*optname*/, const void* /*optval*/, socklen_t /*optlen*/) { return 0; }
int getsockopt(int /*sockfd*/, int /*level*/, int /*optname*/, void* optval, socklen_t* optlen) {
    if (optval && optlen && *optlen >= sizeof(int)) { *static_cast<int*>(optval) = 0; *optlen = sizeof(int); }
    return 0;
}
int shutdown(int /*sockfd*/, int /*how*/) { return 0; }

#if __SIZEOF_POINTER__ == 4
static uint64_t udivmod64(uint64_t n, uint64_t d, uint64_t* rem_out) {
    if (d == 0) { if (rem_out) *rem_out = 0; return 0; }
    uint64_t q = 0, r = 0;
    for (int i = 63; i >= 0; --i) {
        r = (r << 1) | ((n >> i) & 1ULL);
        if (r >= d) {
            r -= d;
            q |= (1ULL << i);
        }
    }
    if (rem_out) *rem_out = r;
    return q;
}

uint64_t __udivdi3(uint64_t a, uint64_t b) { return udivmod64(a, b, nullptr); }
uint64_t __umoddi3(uint64_t a, uint64_t b) { uint64_t r = 0; udivmod64(a, b, &r); return r; }

int64_t __divdi3(int64_t a, int64_t b) {
    const bool neg = (a < 0) != (b < 0);
    const uint64_t ua = (a < 0) ? (0ULL - static_cast<uint64_t>(a)) : static_cast<uint64_t>(a);
    const uint64_t ub = (b < 0) ? (0ULL - static_cast<uint64_t>(b)) : static_cast<uint64_t>(b);
    const uint64_t q = udivmod64(ua, ub, nullptr);
    return neg ? -static_cast<int64_t>(q) : static_cast<int64_t>(q);
}

int64_t __moddi3(int64_t a, int64_t b) {
    const bool neg = (a < 0);
    const uint64_t ua = (a < 0) ? (0ULL - static_cast<uint64_t>(a)) : static_cast<uint64_t>(a);
    const uint64_t ub = (b < 0) ? (0ULL - static_cast<uint64_t>(b)) : static_cast<uint64_t>(b);
    uint64_t r = 0;
    udivmod64(ua, ub, &r);
    return neg ? -static_cast<int64_t>(r) : static_cast<int64_t>(r);
}
#endif

} // extern "C"
