// Interactive shell and comprehensive kernel/server selftest runner
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "../../include/abi/pci.h"
#include "../common/ring_client.h"
#include "abi/endian.h"
#include "abi/input.h"
#include "usr/usr.h"

namespace {

uintptr_t sh_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000080000ULL;
#else
    return 0x10080000U;
#endif
}

bool cmd_eq(const char* a, const char* b) {
    while (*a && *b) {
        if (*a++ != *b++) return false;
    }
    return *a == '\0' && *b == '\0';
}

bool starts_with(const char* s, const char* pfx) {
    while (*pfx) {
        if (*s++ != *pfx++) return false;
    }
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

int32_t open_retry(abi::IoRing& ring, const char* path, uint32_t flags, int max_tries = kMaxRingRetries) {
    return ring_call_retry(ring, usr::make_sqe(abi::OpCode::kOpen, 0,
                                               reinterpret_cast<uintptr_t>(path),
                                               static_cast<uint32_t>(usr::cstr_len(path)),
                                               flags, 1),
                           max_tries);
}

int32_t read_retry(abi::IoRing& ring, int32_t fd, void* buf, size_t len, int max_tries = kMaxRingRetries) {
    return ring_call_retry(ring, usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd),
                                               reinterpret_cast<uintptr_t>(buf),
                                               static_cast<uint32_t>(len), 0, 2),
                           max_tries);
}

int32_t unlink_retry(abi::IoRing& ring, const char* path, int max_tries = kMaxRingRetries) {
    return ring_call_retry(ring, usr::make_sqe(abi::OpCode::kUnlink, 0,
                                               reinterpret_cast<uintptr_t>(path),
                                               static_cast<uint32_t>(usr::cstr_len(path)),
                                               0, 908),
                           max_tries);
}

int32_t wait_retry(abi::IoRing& ring, int32_t tid, int max_tries = kMaxRingRetries) {
    return ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(tid), 0, 0, 0, 906),
                           max_tries);
}

size_t g_tx_off = 0;
uint32_t g_tx_shm_id = 0;
char* g_tx_shm_buf = nullptr;
bool g_interactive = false;
int32_t g_last_bg_pid = -1;

struct Job {
    bool    used;
    int32_t pid;
    bool    stopped;
    char    cmd[48];
};
Job g_jobs[8]{};

void job_add(int32_t pid, const char* cmd) {
    if (pid < 0) return;
    for (size_t i = 0; i < 8; ++i) {
        if (!g_jobs[i].used) {
            g_jobs[i].used = true;
            g_jobs[i].pid = pid;
            g_jobs[i].stopped = false;
            size_t k = 0;
            while (cmd[k] != '\0' && k + 1 < sizeof(g_jobs[i].cmd)) {
                g_jobs[i].cmd[k] = cmd[k];
                ++k;
            }
            g_jobs[i].cmd[k] = '\0';
            return;
        }
    }
}

void job_remove(int32_t pid) {
    for (size_t i = 0; i < 8; ++i) {
        if (g_jobs[i].used && g_jobs[i].pid == pid) {
            g_jobs[i].used = false;
        }
    }
}

struct ShFunc {
    bool used;
    char name[32];
    char body[160];
};
ShFunc g_funcs[8]{};
char g_pos_args[9][48]{};
size_t g_pos_argc = 0;

bool sh_space(char c) { return c == ' ' || c == '\t' || c == '\n'; }

bool sh_copy(char* dst, size_t cap, const char* src) {
    const size_t len = usr::cstr_len(src);
    if (len >= cap) return false;
    for (size_t i = 0; i <= len; ++i) dst[i] = src[i];
    return true;
}

bool sh_quoted_escape(char quote, char next) {
    return next != '\0' && quote != '\'' && (quote == '\0' || next == '\\' ||
        next == '"' || next == '$' || next == '`' || next == '\n');
}

// Decode one shell word in place. Output can share the input buffer.
bool sh_word(const char*& src, char*& dst, bool split) {
    char quote = '\0';
    while (*src != '\0' && (quote != '\0' || !split || !sh_space(*src))) {
        const char ch = *src++;
        if (ch == '\\' && quote == '\0' && *src == '\0') return false;
        if (ch == '\\' && sh_quoted_escape(quote, *src)) {
            if (*src != '\n') *dst++ = *src;
            ++src;
        } else if (ch == quote && quote != '\0') quote = '\0';
        else if (quote == '\0' && (ch == '\'' || ch == '"')) quote = ch;
        else *dst++ = ch;
    }
    return quote == '\0';
}

struct ShWords {
    char buf[192];
    char* words[abi::kSpawnArgCount];
    size_t bytes = 0;
    size_t count = 0;

    bool parse(const char* input) {
        if (!sh_copy(buf, sizeof(buf), input)) return false;
        count = 0;
        const char* src = buf;
        char* dst = buf;
        while (*src != '\0') {
            while (sh_space(*src)) ++src;
            if (*src == '\0') break;
            if (count == sizeof(words) / sizeof(words[0])) return false;
            words[count++] = dst;
            if (!sh_word(src, dst, true)) return false;
            if (*src != '\0') ++src;
            *dst++ = '\0';
        }
        bytes = static_cast<size_t>(dst - buf);
        return true;
    }
};

const char* sh_find_operator(const char* p, const char* operators) {
    char quote = '\0';
    for (; *p != '\0'; ++p) {
        const char ch = *p;
        if (ch == '\\' && sh_quoted_escape(quote, p[1])) ++p;
        else if (ch == quote && quote != '\0') quote = '\0';
        else if (quote == '\0' && (ch == '\'' || ch == '"')) quote = ch;
        else if (quote == '\0') {
            for (const char* op = operators; *op != '\0'; ++op) {
                if (ch == *op) return p;
            }
        }
    }
    return nullptr;
}

void func_define(const char* name, const char* body) {
    size_t slot = 8;
    for (size_t i = 0; i < 8; ++i) {
        if (g_funcs[i].used && cmd_eq(g_funcs[i].name, name)) { slot = i; break; }
        if (!g_funcs[i].used && slot == 8) slot = i;
    }
    if (slot == 8) slot = 0;
    g_funcs[slot].used = true;
    size_t nl = 0;
    while (name[nl] != '\0' && nl + 1 < sizeof(g_funcs[slot].name)) { g_funcs[slot].name[nl] = name[nl]; ++nl; }
    g_funcs[slot].name[nl] = '\0';
    size_t bl = 0;
    while (body[bl] != '\0' && bl + 1 < sizeof(g_funcs[slot].body)) { g_funcs[slot].body[bl] = body[bl]; ++bl; }
    g_funcs[slot].body[bl] = '\0';
}

const ShFunc* func_find(const char* name) {
    for (size_t i = 0; i < 8; ++i) {
        if (g_funcs[i].used && cmd_eq(g_funcs[i].name, name)) return &g_funcs[i];
    }
    return nullptr;
}

struct ThreadTestState {
    usr::Mutex lock;
    volatile uint32_t go{0};
    volatile uint32_t parked{0};
    volatile uint32_t counter{0};
};

extern "C" void thread_test_worker(uintptr_t arg) {
    auto* st = reinterpret_cast<ThreadTestState*>(arg);
    abi::IoRing ring;
    usr::ring_init(ring);
    __atomic_fetch_add(&st->parked, 1u, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&st->go, __ATOMIC_ACQUIRE) == 0u) {
        usr::futex_wait(ring, &st->go, 0u);
    }
    for (uint32_t i = 0; i < 20u; ++i) {
        st->lock.lock(ring);
        const uint32_t v = st->counter;
        st->counter = v + 1u;
        st->lock.unlock(ring);
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 155));
    }
    usr::queue_exit(ring, 0);
    abi::sys_ring_enter(&ring, 0);
    for (;;) {}
}

uint32_t parse_u32(const char* s) {
    uint32_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
    }
    return v;
}

void sh_print(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* s);

[[gnu::noinline]] void run_mounttest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    char srv_ls[128]{};
    const int32_t sfd = open_retry(ring, "/srv", abi::kOpenRead);
    if (sfd >= 0) {
        int32_t n = read_retry(ring, sfd, srv_ls, sizeof(srv_ls) - 1);
        if (n > 0) srv_ls[n] = '\0';
        usr::close(ring, sfd);
    }
    static constexpr char kMntDisk[] = "/mnt/disk";
    static constexpr char kSrvFs[] = "/srv/fs";
    abi::Sqe m1 = usr::make_sqe(abi::OpCode::kMount, 0, reinterpret_cast<uintptr_t>(kMntDisk),
                                sizeof(kMntDisk) - 1, 0, 164);
    m1.aux[0] = reinterpret_cast<uintptr_t>(kSrvFs);
    m1.aux[1] = sizeof(kSrvFs) - 1;
    const int32_t rm1 = usr::ring_call(ring, m1);

    static constexpr char kMntNote[] = "/mnt/note";
    static constexpr char kSrvTmp[] = "/srv/tmpfs";
    abi::Sqe m2 = usr::make_sqe(abi::OpCode::kMount, 0, reinterpret_cast<uintptr_t>(kMntNote),
                                sizeof(kMntNote) - 1, 0, 165);
    m2.aux[0] = reinterpret_cast<uintptr_t>(kSrvTmp);
    m2.aux[1] = sizeof(kSrvTmp) - 1;
    const int32_t rm2 = usr::ring_call(ring, m2);

    char fbuf[64]{};
    const int32_t ffd = open_retry(ring, "/mnt/disk/persist", abi::kOpenRead);
    if (ffd >= 0) {
        char* sbuf = shm_buf + 2560;
        sbuf[0] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(ffd), 0, 63, 0, 168);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = 2560;
        int32_t n = ring_call_retry(ring, rd);
        if (n > 0) {
            if (n > 63) n = 63;
            for (int32_t i = 0; i < n; ++i) fbuf[i] = sbuf[i];
            fbuf[n] = '\0';
        }
        usr::close(ring, ffd);
    }
    char tbuf[64]{};
    const int32_t tfd = open_retry(ring, "/mnt/note", abi::kOpenRead);
    if (tfd >= 0) {
        char* sbuf = shm_buf + 2560;
        sbuf[0] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(tfd), 0, 63, 0, 169);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = 2560;
        int32_t n = ring_call_retry(ring, rd);
        if (n > 0) {
            if (n > 63) n = 63;
            for (int32_t i = 0; i < n; ++i) tbuf[i] = sbuf[i];
            tbuf[n] = '\0';
        }
        usr::close(ring, tfd);
    }
    const int32_t ru1 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmount, 0,
                                                           reinterpret_cast<uintptr_t>(kMntDisk),
                                                           sizeof(kMntDisk) - 1, 0, 166));
    const int32_t ru2 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmount, 0,
                                                           reinterpret_cast<uintptr_t>(kMntNote),
                                                           sizeof(kMntNote) - 1, 0, 167));
    const int32_t after = open_retry(ring, "/mnt/disk/persist", abi::kOpenRead);
    const bool ok = (rm1 == abi::kErrOk && rm2 == abi::kErrOk && ru1 == abi::kErrOk && ru2 == abi::kErrOk &&
                     cmd_eq(fbuf, "persistent-disk-ok") && starts_with(tbuf, "hello from planB tmpfs!") &&
                     after == abi::kErrNoEnt && srv_ls[0] != '\0');
    sh_print(ring, cons_fd, shm_id, shm_buf,
             ok ? "[sh] srv_mount OK (srv=fs,tmpfs mount_read=OK umount=ENOENT)\n"
                : "[sh] srv_mount FAIL\n");
}

[[gnu::noinline]] bool str_contains(const char* hay, const char* needle) {
    for (size_t i = 0; hay[i] != '\0'; ++i) {
        size_t j = 0;
        while (needle[j] != '\0' && hay[i + j] == needle[j]) ++j;
        if (needle[j] == '\0') return true;
    }
    return false;
}

[[gnu::noinline]] void fs_ctl_cmd(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                  const char* cmd, char* out, size_t out_cap) {
    out[0] = '\0';
    const int32_t cfd = open_retry(ring, "/fs/ctl", abi::kOpenRead | abi::kOpenWrite);
    if (cfd < 0) return;
    size_t clen = 0;
    while (cmd[clen] != '\0') ++clen;
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cfd),
                                       reinterpret_cast<uintptr_t>(cmd), static_cast<uint32_t>(clen), 0, 170));
    char* sbuf = shm_buf + 2560;
    sbuf[0] = '\0';
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cfd), 0,
                                static_cast<uint32_t>(out_cap - 1), 0, 171);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = shm_id;
    rd.offset = 2560;
    int32_t n = ring_call_retry(ring, rd);
    if (n > 0) {
        size_t k = static_cast<size_t>(n);
        if (k >= out_cap) k = out_cap - 1;
        for (size_t i = 0; i < k; ++i) out[i] = sbuf[i];
        out[k] = '\0';
    }
    usr::close(ring, cfd);
}

[[gnu::noinline]] void run_stattest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    char resp[128]{};
    fs_ctl_cmd(ring, shm_id, shm_buf, "chmod 755 /fs/persist", resp, sizeof(resp));
    char st[128]{};
    fs_ctl_cmd(ring, shm_id, shm_buf, "stat /fs/persist", st, sizeof(st));
    char lsl[320]{};
    const int32_t lfd = open_retry(ring, "/fs/lsl", abi::kOpenRead);
    if (lfd >= 0) {
        char* sbuf = shm_buf + 2560;
        sbuf[0] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(lfd), 0, 300, 0, 172);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = 2560;
        int32_t n = ring_call_retry(ring, rd);
        if (n > 0) {
            size_t k = static_cast<size_t>(n);
            if (k >= sizeof(lsl)) k = sizeof(lsl) - 1;
            for (size_t i = 0; i < k; ++i) lsl[i] = sbuf[i];
            lsl[k] = '\0';
        }
        usr::close(ring, lfd);
    }
    char r2[32]{};
    fs_ctl_cmd(ring, shm_id, shm_buf, "chmod 644 /fs/persist", r2, sizeof(r2));
    const bool ok = cmd_eq(resp, "ok") &&
                    str_contains(st, "mode=0755") &&
                    str_contains(st, "size=18") &&
                    str_contains(st, "mtime=") &&
                    str_contains(lsl, "-rwxr-xr-x 18 persist");
    sh_print(ring, cons_fd, shm_id, shm_buf,
             ok ? "[sh] fs_stat OK (mode=0755 size=18 lsl=-rwxr-xr-x)\n"
                : "[sh] fs_stat FAIL\n");
}

[[gnu::noinline]] void run_rshtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "rshd";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 0, 175));
    // Give rshd time to open PTY and announce TCP port 2323 (especially on slow GXemul mips64).
    for (int i = 0; i < 16; ++i) {
        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10, 176));
    }

    auto shm_read = [&](int32_t fd, uint32_t off, uint32_t max_len) {
        shm_buf[off] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, max_len, 0, 177);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = off;
        (void)ring_call_retry(ring, rd);
    };

    char rx[64]{};
    const int32_t cfd = open_retry(ring, "/net/tcp/clone", abi::kOpenRead);
    if (cfd >= 0) {
        shm_read(cfd, 2560, 16);
        const uint32_t cid = parse_u32(shm_buf + 2560);
        char ctlp[32], datap[32];
        size_t p = 0;
        p = usr::append_str(ctlp, p, "/net/tcp/");
        p = usr::append_uint(ctlp, p, cid);
        p = usr::append_str(ctlp, p, "/ctl");
        ctlp[p] = '\0';
        p = 0;
        p = usr::append_str(datap, p, "/net/tcp/");
        p = usr::append_uint(datap, p, cid);
        p = usr::append_str(datap, p, "/data");
        datap[p] = '\0';

        const int32_t ctl_fd = open_retry(ring, ctlp, abi::kOpenWrite);
        if (ctl_fd >= 0) {
            static constexpr char kConn[] = "connect 127.0.0.1!2323";
            (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(ctl_fd),
                                                      reinterpret_cast<uintptr_t>(kConn),
                                                      sizeof(kConn) - 1, 0, 178));
            usr::close(ring, ctl_fd);
        }
        const int32_t dfd = open_retry(ring, datap, abi::kOpenRead | abi::kOpenWrite);
        if (dfd >= 0) {
            // Send "echx\bo pty-rsh-ok\n" to exercise PTY backspace line-editing + remote execution!
            static constexpr char kCmd[] = "echx\bo pty-rsh-ok\n";
            (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dfd),
                                                      reinterpret_cast<uintptr_t>(kCmd),
                                                      sizeof(kCmd) - 1, 0, 179));
            for (int tries = 0; tries < 40; ++tries) {
                shm_read(dfd, 2560, 63);
                if (shm_buf[2560] != '\0') {
                    size_t k = 0;
                    while (k + 1 < sizeof(rx) && shm_buf[2560 + k] != '\0' && shm_buf[2560 + k] != '\n') {
                        rx[k] = shm_buf[2560 + k];
                        ++k;
                    }
                    rx[k] = '\0';
                    break;
                }
                if (tries < 15) {
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 180));
                } else {
                    (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10, 181));
                }
            }
            static constexpr char kQuit[] = "quit\n";
            (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dfd),
                                                      reinterpret_cast<uintptr_t>(kQuit),
                                                      sizeof(kQuit) - 1, 0, 182));
            usr::close(ring, dfd);
        }
        usr::close(ring, cfd);
    }
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;
    char out[128];
    size_t pos = 0;
    pos = usr::append_str(out, pos, (rc == 0 && cmd_eq(rx, "pty-rsh-ok"))
                                    ? "[sh] rshd_pty OK (rx=" : "[sh] rshd_pty FAIL (rx=");
    pos = usr::append_str(out, pos, rx);
    pos = usr::append_str(out, pos, " exit=");
    pos = usr::append_uint(out, pos, static_cast<uint64_t>(rc >= 0 ? rc : 99));
    pos = usr::append_str(out, pos, ")\n");
    out[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, out);
}

[[gnu::noinline]] void run_kpfs5test(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    // Create 15 files (proving kpfs v5 scales beyond the old 12-inode limit), stat the 15th, then clean up.
    static constexpr char kDir[] = "/fs/many";
    (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kMkdir, 0, reinterpret_cast<uintptr_t>(kDir),
                                                     sizeof(kDir) - 1, 0, 183));
    uint32_t created = 0;
    for (uint32_t i = 0; i < 15u; ++i) {
        char p[32];
        size_t pos = 0;
        pos = usr::append_str(p, pos, "/fs/many/f");
        pos = usr::append_uint(p, pos, i);
        p[pos] = '\0';
        const int32_t fd = open_retry(ring, p, abi::kOpenWrite | abi::kOpenCreate);
        if (fd >= 0) {
            ++created;
            usr::close(ring, fd);
        }
    }
    abi::StatInfo st{};
    static constexpr char kLast[] = "/fs/many/f14";
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(kLast),
                                sizeof(kLast) - 1, 0, 184);
    sq.aux[0] = reinterpret_cast<uintptr_t>(&st);
    int32_t sr = ring_call_retry(ring, sq);
    for (uint32_t i = 0; i < 15u; ++i) {
        char p[32];
        size_t pos = 0;
        pos = usr::append_str(p, pos, "/fs/many/f");
        pos = usr::append_uint(p, pos, i);
        p[pos] = '\0';
        unlink_retry(ring, p);
    }
    unlink_retry(ring, kDir);
    char out[96];
    size_t pos = 0;
    pos = usr::append_str(out, pos, (created == 15u && sr == 0) ? "[sh] kpfs_v5 OK (inodes=" : "[sh] kpfs_v5 FAIL (inodes=");
    pos = usr::append_uint(out, pos, created);
    pos = usr::append_str(out, pos, "/64)\n");
    out[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, out);
}

[[gnu::noinline]] void run_uidtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    // 1. Create /fs/secret as root (uid=0) with mode 0600 (owner-only).
    const int32_t sfd = open_retry(ring, "/fs/secret", abi::kOpenWrite | abi::kOpenCreate);
    if (sfd >= 0) usr::close(ring, sfd);
    char resp[64]{};
    fs_ctl_cmd(ring, shm_id, shm_buf, "chmod 600 /fs/secret", resp, sizeof(resp));

    // 2. Drop to uid=1000, gid=1000 via kSetUid.
    const int32_t rdrop = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, 1000u, 0, 0, 1000u, 185));
    const int32_t cur = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, 0xFFFFFFFFu, 0, 0, 0, 186));
    const uint32_t uid = static_cast<uint32_t>(cur) & 0xFFFFu;

    // 3. Enforce kpfs rwx: /fs/secret (0600) -> EPERM, /fs/persist (0644) RO -> OK, WR -> EPERM.
    const int32_t r_sec = open_retry(ring, "/fs/secret", abi::kOpenRead);
    const int32_t r_pro = open_retry(ring, "/fs/persist", abi::kOpenRead);
    if (r_pro >= 0) usr::close(ring, r_pro);
    const int32_t r_pwr = open_retry(ring, "/fs/persist", abi::kOpenWrite);

    // 4. Restore root (uid=0) and clean up /fs/secret.
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, 0u, 0, 0, 0u, 187));
    unlink_retry(ring, "/fs/secret");

    const bool ok = (rdrop == abi::kErrOk && uid == 1000u &&
                     r_sec == abi::kErrPerm && r_pro >= 0 && r_pwr == abi::kErrPerm);
    sh_print(ring, cons_fd, shm_id, shm_buf,
             ok ? "[sh] uid_perm OK (uid=1000 secret=EPERM persist_ro=OK persist_wr=EPERM)\n"
                : "[sh] uid_perm FAIL\n");
}

[[gnu::noinline]] void run_syslogtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    char kbuf[256]{};
    const int32_t kfd = open_retry(ring, "/dev/klog", abi::kOpenRead);
    if (kfd >= 0) {
        const int32_t n = usr::read(ring, kfd, kbuf, sizeof(kbuf) - 1);
        if (n > 0) kbuf[n] = '\0';
        usr::close(ring, kfd);
    }
    static constexpr char kMod[] = "syslogd";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 0, 190));
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;

    char sbuf[256]{};
    const int32_t sfd = open_retry(ring, "/fs/var/syslog", abi::kOpenRead);
    if (sfd >= 0) {
        char* shm = shm_buf + 2560;
        shm[0] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(sfd), 0, 240, 0, 191);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = 2560;
        int32_t n = ring_call_retry(ring, rd);
        if (n > 0) {
            if (n > 240) n = 240;
            for (int32_t i = 0; i < n; ++i) sbuf[i] = shm[i];
            sbuf[n] = '\0';
        }
        usr::close(ring, sfd);
    }
    const bool ok = (rc == 0 && str_contains(kbuf, "[kern] krnl booting on") &&
                     str_contains(sbuf, "[syslogd] t=") && str_contains(sbuf, "[kern] krnl booting on"));
    sh_print(ring, cons_fd, shm_id, shm_buf,
             ok ? "[sh] klog_syslog OK (klog=OK syslog=/fs/var/syslog exit=0)\n"
                : "[sh] klog_syslog FAIL\n");
}

[[gnu::noinline]] void run_rtctest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    char rbuf[64]{};
    const int32_t rfd = open_retry(ring, "/dev/rtc", abi::kOpenRead);
    if (rfd >= 0) {
        const int32_t n = usr::read(ring, rfd, rbuf, sizeof(rbuf) - 1);
        if (n > 0) rbuf[n] = '\0';
        usr::close(ring, rfd);
    }
    // Extract YYYY-MM-DD after "epoch=<num> ".
    char date_str[16]{};
    const char* sp = rbuf;
    while (*sp && *sp != ' ') ++sp;
    if (*sp == ' ') ++sp;
    for (size_t i = 0; i < 10 && sp[i] != '\0'; ++i) date_str[i] = sp[i];
    date_str[10] = '\0';

    static constexpr char kMod[] = "hello";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 9u, 192));
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;

    char out[96];
    size_t pos = 0;
    const bool ok = (str_contains(rbuf, "epoch=") && str_contains(rbuf, "UTC") &&
                     date_str[0] == '2' && date_str[1] == '0' && rc == 142);
    pos = usr::append_str(out, pos, ok ? "[sh] rtc_alarm OK (date=" : "[sh] rtc_alarm FAIL (date=");
    pos = usr::append_str(out, pos, date_str);
    pos = usr::append_str(out, pos, " alarm_exit=");
    pos = usr::append_uint(out, pos, static_cast<uint64_t>(rc >= 0 ? rc : 99));
    pos = usr::append_str(out, pos, ")\n");
    out[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, out);
}

[[gnu::noinline]] void run_forktest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "hello";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 10u, 193));
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;
    sh_print(ring, cons_fd, shm_id, shm_buf,
             (rc == 0) ? "[sh] fork_exec OK (fork_pipe=OK exec_exit=0)\n"
                       : "[sh] fork_exec FAIL\n");
}

[[gnu::noinline]] uint32_t read_cow_faults(abi::IoRing& ring) {
    const int32_t fd = open_retry(ring, "/proc/meminfo", abi::kOpenRead);
    if (fd < 0) return 0;
    char buf[160]{};
    const int32_t n = usr::read(ring, fd, buf, sizeof(buf) - 1);
    usr::close(ring, fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    for (int32_t i = 0; i + 4 < n; ++i) {
        if (buf[i] == 'c' && buf[i + 1] == 'o' && buf[i + 2] == 'w' && buf[i + 3] == '=') {
            uint32_t val = 0;
            int32_t j = i + 4;
            while (j < n && buf[j] >= '0' && buf[j] <= '9') {
                val = val * 10u + static_cast<uint32_t>(buf[j] - '0');
                ++j;
            }
            return val;
        }
    }
    return 0;
}

[[gnu::noinline]] void run_cowtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    const uint32_t before = read_cow_faults(ring);
    static constexpr char kMod[] = "hello";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 11u, 194));
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;
    const uint32_t after = read_cow_faults(ring);
    const uint32_t delta = (after >= before) ? (after - before) : 0;
    char out[96];
    size_t pos = 0;
    if (rc == 0 && delta >= 2) {
        pos = usr::append_str(out, pos, "[sh] cow_fork OK (faults=");
        pos = usr::append_uint(out, pos, delta);
        pos = usr::append_str(out, pos, " exit=0)\n");
    } else {
        pos = usr::append_str(out, pos, "[sh] cow_fork FAIL (faults=");
        pos = usr::append_uint(out, pos, delta);
        pos = usr::append_str(out, pos, " exit=");
        pos = usr::append_uint(out, pos, static_cast<uint64_t>(rc >= 0 ? rc : 99));
        pos = usr::append_str(out, pos, ")\n");
    }
    out[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, out);
}

[[gnu::noinline]] void run_sigtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "hello";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 12u, 195));
    int32_t rc = -1;
    if (tid >= 0) {
        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 30u, 196));
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSignal, static_cast<uint32_t>(tid), 0, 0, abi::kSigTerm, 197));
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSignal, static_cast<uint32_t>(tid), 0, 0, abi::kSigUsr1, 198));
        rc = wait_retry(ring, tid);
    }
    sh_print(ring, cons_fd, shm_id, shm_buf,
             (rc == 0) ? "[sh] sig_handler OK (usr1=OK alrm=OK ign=OK exit=0)\n"
                       : "[sh] sig_handler FAIL\n");
}

void sh_print(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* s) {
    const uint32_t sid = (g_tx_shm_id != 0) ? g_tx_shm_id : shm_id;
    char* sbuf = (g_tx_shm_buf != nullptr) ? g_tx_shm_buf : shm_buf;
    size_t idx = 0;
    while (s[idx] != '\0') {
        const size_t off = g_tx_off;
        g_tx_off = (g_tx_off + 256) & 4095; // 16 non-overlapping 256 B chunks matching kServiceQueueCap=16
        size_t n = 0;
        while (s[idx] != '\0' && n < 240) {
            sbuf[off + n] = s[idx];
            ++n;
            ++idx;
        }
        abi::Sqe zc = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cons_fd),
                                    0, static_cast<uint32_t>(n), 0, 50);
        zc.flags = abi::kSqeFlagShm;
        zc.aux[0] = sid;
        zc.offset = off;
        (void)ring_call_retry(ring, zc);
    }
}

constexpr size_t kListingBytes = 2048;

int32_t read_listing(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const char* path,
                     char* out, size_t capacity) {
    const int32_t fd = open_retry(ring, path, abi::kOpenRead);
    if (fd < 0) return fd;
    const size_t len = capacity < kListingBytes ? capacity : kListingBytes;
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, static_cast<uint32_t>(len), 0, 93);
    rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
    rd.aux[0] = shm_id;
    rd.offset = 4096 - kListingBytes;
    const int32_t n = ring_call_retry(ring, rd);
    usr::close(ring, fd);
    if (n > 0 && static_cast<size_t>(n) > len) return abi::kErrInval;
    for (int32_t i = 0; i < n; ++i) out[i] = shm_buf[rd.offset + i];
    return n;
}

int32_t list_path(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* path) {
    static constexpr char prefix[] = "[sh] ";
    static char line[sizeof(prefix) + kListingBytes + 1];
    size_t pos = usr::append_str(line, 0, prefix);
    const int32_t n = read_listing(ring, shm_id, shm_buf, path, line + pos, kListingBytes);
    if (n < 0) {
        pos = usr::append_str(line, pos, "ls: ");
        pos = usr::append_str(line, pos, path);
        pos = usr::append_str(line, pos, n == abi::kErrNoEnt ? ": ENOENT" : ": cannot read directory");
    } else {
        const size_t end = pos + static_cast<size_t>(n);
        if (g_interactive) {
            // Leave the last column free on an 80-column serial terminal.
            constexpr size_t width = 79;
            size_t row = 0, space = pos - 1;
            for (size_t i = pos; i < end; ++i) {
                if (line[i] == '\n') row = i + 1;
                if (line[i] == ' ') space = i;
                if (i >= row + width && space > row) {
                    line[space] = '\n';
                    row = space + 1;
                }
            }
        }
        pos = end;
    }
    line[pos++] = '\n';
    line[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, line);
    return n < 0 ? 1 : 0;
}

bool cat_path(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* path) {
    int32_t fd = open_retry(ring, path, abi::kOpenRead);
#ifndef KRNL_INTERACTIVE
    for (uint32_t tries = 0; fd < 0 && tries < 2000; ++tries) {
        fd = open_retry(ring, path, abi::kOpenRead);
    }
#endif
    if (fd < 0) {
        char line[192];
        size_t pos = 0;
        pos = usr::append_str(line, pos, "[sh] cat: ");
        pos = usr::append_str(line, pos, path);
        pos = usr::append_str(line, pos, ": ENOENT\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
        return false;
    }
    if (cmd_eq(path, "/dev/pci") || cmd_eq(path, "/proc/mounts")) {
        static char pbuf[4096];
        const int32_t pn = usr::p9_read(ring, fd, pbuf, sizeof(pbuf) - 1);
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 52));
        if (pn > 0) {
            pbuf[pn] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] ");
            sh_print(ring, cons_fd, shm_id, shm_buf, pbuf);
            if (pbuf[pn - 1] != '\n') sh_print(ring, cons_fd, shm_id, shm_buf, "\n");
        }
        return pn >= 0;
    }
    char* buf = shm_buf + 2560;
    buf[0] = '\0';
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, 511, 0, 51);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = shm_id;
    rd.offset = 2560;
    const int32_t rn = ring_call_retry(ring, rd);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 52));
    const size_t n = (rn > 0) ? ((static_cast<size_t>(rn) < 511u) ? static_cast<size_t>(rn) : 511u) : 0u;
    buf[n] = '\0';

    char line[540];
    size_t pos = 0;
    pos = usr::append_str(line, pos, "[sh] ");
    for (size_t i = 0; i < n && pos + 2u < sizeof(line); ++i) {
        if (buf[i] == '\0') break;
        line[pos++] = buf[i];
    }
    if (pos == 5u || line[pos - 1u] != '\n') line[pos++] = '\n';
    line[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, line);
    return rn >= 0;
}

int32_t write_text(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, int32_t fd,
                   const char* text, uint32_t offset, bool wait_reply) {
    char* buf = shm_buf + 3072;
    size_t n = 0;
    while (text[n] != '\0' && n < 1000) {
        buf[n] = text[n];
        ++n;
    }
    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd),
                                0, static_cast<uint32_t>(n), 0, 53);
    wr.flags = abi::kSqeFlagShm | (wait_reply ? abi::kSqeFlagWaitReply : 0);
    wr.aux[0] = shm_id;
    wr.offset = 3072;
    wr.aux[1] = offset;
    return ring_call_retry(ring, wr);
}

// Keep the command buffer intact until the service has acted on the request.
int32_t write_service_command(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                              const char* path, const char* command) {
    const int32_t fd = open_retry(ring, path, abi::kOpenWrite);
    if (fd < 0) return fd;
    const int32_t status = write_text(ring, shm_id, shm_buf, fd, command, 0, true);
    usr::close(ring, fd);
    return status;
}

void write_path(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const char* path, const char* text,
                bool append = false) {
    const uint32_t flags = abi::kOpenWrite | abi::kOpenCreate | (append ? abi::kOpenAppend : abi::kOpenTrunc);
    int32_t fd = open_retry(ring, path, flags);
#ifndef KRNL_INTERACTIVE
    for (uint32_t tries = 0; fd < 0 && tries < 2000; ++tries) {
        fd = open_retry(ring, path, flags);
    }
#endif
    if (fd < 0) return;
    write_text(ring, shm_id, shm_buf, fd, text, 0, false);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 54));
}

static int32_t g_last_status = 0;
static char g_history[16][96]{};
static size_t g_hist_count = 0;

void record_history(const char* cmd) {
    if (!cmd || cmd[0] == '\0') return;
    char* dst = g_history[g_hist_count % 16];
    size_t i = 0;
    while (cmd[i] != '\0' && i + 1 < 96) { dst[i] = cmd[i]; ++i; }
    dst[i] = '\0';
    ++g_hist_count;
}

[[gnu::noinline]] size_t read_interactive_line(abi::IoRing& ring, int32_t cons_fd, const char* ctl_path,
                                               uint32_t shm_id, char* shm_buf, const char* prompt,
                                               char* out, size_t out_cap) {
    auto send_ctl = [&](const char* s) {
        if (!ctl_path || ctl_path[0] == '\0') return;
        int32_t cfd = open_retry(ring, ctl_path, abi::kOpenWrite);
        if (cfd >= 0) {
            (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cfd),
                                                        reinterpret_cast<uintptr_t>(s),
                                                        static_cast<uint32_t>(usr::cstr_len(s)), 0, 92));
            usr::close(ring, cfd);
        }
    };
    send_ctl("rawon");
    sh_print(ring, cons_fd, shm_id, shm_buf, prompt);

    size_t len = 0;
    size_t cur = 0;
    size_t hist_pos = g_hist_count;
    int esc = 0; // 0=normal, 1=ESC, 2=CSI
    out[0] = '\0';

    auto redraw = [&]() {
        char rline[220]{};
        size_t rp = 0;
        rline[rp++] = '\r';
        rp = usr::append_str(rline, rp, prompt);
        for (size_t k = 0; k < len && rp + 8 < sizeof(rline); ++k) rline[rp++] = out[k];
        rp = usr::append_str(rline, rp, "\x1b[K");
        rline[rp] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, rline);
        if (cur < len) {
            char mv[16]{};
            size_t mp = usr::append_str(mv, 0, "\x1b[");
            mp = usr::append_uint(mv, mp, static_cast<uint64_t>(len - cur));
            mv[mp++] = 'D';
            mv[mp] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, mv);
        }
    };

    // Snapshot matching basenames on the first Tab so a displayed trailing
    // slash cannot move the next search into the selected directory.
    static constexpr char kBuiltins[] =
        "ls cat cd pwd echo env export history help ps top free df mounts clear exit ";
    static char matches[sizeof(kBuiltins) + kListingBytes];
    size_t match_end = 0, next_match = 0, replace_from = 0;
    auto try_tab_complete = [&]() {
        if (cur != len) return;
        if (match_end == 0) {
            size_t word = len;
            while (word && !sh_space(out[word - 1]) && out[word - 1] != '|') --word;
            replace_from = len;
            while (replace_from > word && out[replace_from - 1] != '/') --replace_from;

            size_t prev = word;
            while (prev && sh_space(out[prev - 1])) --prev;
            const bool command = replace_from == word && (prev == 0 || out[prev - 1] == '|');
            if (command && word == len) return;

            char dir[64] = ".";
            size_t used = 0;
            if (command) {
                sh_copy(dir, sizeof(dir), "/ext2/bin");
                used = usr::append_str(matches, 0, kBuiltins);
            } else if (replace_from > word) {
                size_t n = replace_from - word;
                if (n > 1) --n; // Keep the slash for the root directory.
                if (n >= sizeof(dir)) return;
                for (size_t i = 0; i < n; ++i) dir[i] = out[word + i];
                dir[n] = '\0';
            }

            auto append_dir_entries = [&](const char* dpath) {
                if (used > 0 && used + 1 < sizeof(matches) && matches[used - 1] != ' ')
                    matches[used++] = ' ';
                const int32_t n = read_listing(ring, shm_id, shm_buf, dpath, matches + used,
                                               sizeof(matches) - used - 1);
                if (n > 0) used += static_cast<size_t>(n);
            };
            append_dir_entries(dir);
            if (command) {
                append_dir_entries(
#if defined(__i386__)
                    "/nfs/x86/bin"
#elif defined(__x86_64__)
                    "/nfs/x86_64/bin"
#elif defined(__riscv)
                    "/nfs/riscv64/bin"
#elif defined(__aarch64__)
                    "/nfs/aarch64/bin"
#elif defined(__powerpc64__)
                    "/nfs/ppc64/bin"
#elif defined(__powerpc__)
                    "/nfs/ppc/bin"
#elif defined(__mips__)
                    "/nfs/mips64/bin"
#elif defined(__sparc__)
                    "/nfs/sparc64/bin"
#else
                    "/nfs/bin"
#endif
                );
            }
            matches[used] = '\0';

            // Compact the listing in place, skipping duplicate built-in and disk names.
            next_match = 0;
            for (size_t pos = 0; pos < used;) {
                const size_t start = pos;
                while (pos < used && !sh_space(matches[pos]) && matches[pos] != '\r') ++pos;
                const size_t size = pos - start;
                matches[pos++] = '\0';
                if (!size || replace_from + size >= out_cap || !starts_with(matches + start, out + replace_from))
                    continue;
                bool duplicate = false;
                for (size_t i = 0; i < match_end; i += usr::cstr_len(matches + i) + 1) {
                    if (cmd_eq(matches + i, matches + start)) { duplicate = true; break; }
                }
                if (!duplicate) {
                    for (size_t i = 0; i <= size; ++i) matches[match_end++] = matches[start + i];
                }
            }
            if (match_end == 0) return;
        }

        const char* match = matches + next_match;
        len = cur = usr::append_str(out, replace_from, match);
        out[len] = '\0';
        next_match += len - replace_from + 1;
        if (next_match == match_end) {
            // A unique directory can be completed further on the next Tab.
            if (match == matches) match_end = 0;
            next_match = 0;
        }
        redraw();
    };

    bool done = false;
    while (!done) {
        for (int32_t z = 0; z < 32; ++z) shm_buf[2560 + z] = '\0';
        abi::Sqe crd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cons_fd), 0, 32, 0, 90);
        crd.flags = abi::kSqeFlagShm;
        crd.aux[0] = shm_id;
        crd.aux[1] = 1;
        crd.offset = 2560;
        int32_t r = ring_call_retry(ring, crd);
        if (r <= 0 || shm_buf[2560] == '\0') {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 91));
            continue;
        }
        char rchunk[32];
        int32_t rc = 0;
        const int32_t lim = (r > 32) ? 32 : r;
        while (rc < lim && shm_buf[2560 + rc] != '\0') {
            rchunk[rc] = shm_buf[2560 + rc];
            ++rc;
        }
        for (int32_t i = 0; i < rc && !done; ++i) {
            const char ch = rchunk[i];
            if (ch != '\t') match_end = 0;
            if (esc == 1) {
                esc = (ch == '[') ? 2 : 0;
                continue;
            }
            if (esc == 2) {
                esc = 0;
                if (ch == 'A') { // Up arrow -> older history
                    const size_t min_h = (g_hist_count > 16) ? (g_hist_count - 16) : 0;
                    if (hist_pos > min_h) {
                        --hist_pos;
                        const char* h = g_history[hist_pos % 16];
                        len = 0;
                        while (h[len] != '\0' && len + 1 < out_cap) { out[len] = h[len]; ++len; }
                        out[len] = '\0';
                        cur = len;
                        redraw();
                    }
                } else if (ch == 'B') { // Down arrow -> newer history
                    if (hist_pos < g_hist_count) {
                        ++hist_pos;
                        len = 0;
                        if (hist_pos < g_hist_count) {
                            const char* h = g_history[hist_pos % 16];
                            while (h[len] != '\0' && len + 1 < out_cap) { out[len] = h[len]; ++len; }
                        }
                        out[len] = '\0';
                        cur = len;
                        redraw();
                    }
                } else if (ch == 'C') { // Right arrow
                    if (cur < len) {
                        ++cur;
                        sh_print(ring, cons_fd, shm_id, shm_buf, "\x1b[C");
                    }
                } else if (ch == 'D') { // Left arrow
                    if (cur > 0) {
                        --cur;
                        sh_print(ring, cons_fd, shm_id, shm_buf, "\x1b[D");
                    }
                }
                continue;
            }
            if (ch == '\x1b') { esc = 1; continue; }
            if (ch == '\r' || ch == '\n') {
                sh_print(ring, cons_fd, shm_id, shm_buf, "\n");
                done = true;
                break;
            }
            if (ch == 0x03) { // Ctrl-C
                sh_print(ring, cons_fd, shm_id, shm_buf, "^C\n");
                len = 0;
                cur = 0;
                out[0] = '\0';
                sh_print(ring, cons_fd, shm_id, shm_buf, prompt);
                continue;
            }
            if (ch == 0x0C) { // Ctrl-L clear screen
                sh_print(ring, cons_fd, shm_id, shm_buf, "\x1b[2J\x1b[H");
                redraw();
                continue;
            }
            if (ch == '\t') {
                try_tab_complete();
                continue;
            }
            if (ch == '\b' || ch == 0x7F) {
                if (cur > 0) {
                    for (size_t k = cur - 1; k + 1 < len; ++k) out[k] = out[k + 1];
                    --len;
                    --cur;
                    out[len] = '\0';
                    redraw();
                }
                continue;
            }
            if (ch >= 0x20 && ch < 0x7F && len + 1 < out_cap) {
                for (size_t k = len; k > cur; --k) out[k] = out[k - 1];
                out[cur] = ch;
                ++len;
                ++cur;
                out[len] = '\0';
                if (cur == len) {
                    char s[2] = {ch, '\0'};
                    sh_print(ring, cons_fd, shm_id, shm_buf, s);
                } else {
                    redraw();
                }
            }
        }
    }
    send_ctl("rawoff");
    return len;
}

void run_cmd_chain(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
                   uint32_t shm_id, char* shm_buf, const char* cmdline);
static const char* g_ctl_path = "/dev/consctl";

[[gnu::noinline]] void sh_set_fg_pid(abi::IoRing& ring, int32_t pid) {
    if (!g_ctl_path || g_ctl_path[0] == '\0') return;
    const int32_t cfd = usr::p9_open(ring, g_ctl_path, abi::kOpenWrite);
    if (cfd < 0) return;
    char msg[24]{};
    size_t mp = usr::append_str(msg, 0, "fg ");
    mp = usr::append_uint(msg, mp, static_cast<uint64_t>(pid > 0 ? pid : 0));
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cfd),
                                       reinterpret_cast<uintptr_t>(msg), static_cast<uint32_t>(mp), 0, 252));
    usr::close(ring, cfd);
}

[[gnu::noinline]] int32_t exec_file_elf(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                        const char* path, const char* args,
                                        char* out_buf, size_t out_cap, const char* input = nullptr);

[[gnu::noinline]] void eval_cmd_capture(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                        const char* subcmd, char* out, size_t out_cap) {
    if (out_cap == 0) return;
    out[0] = '\0';
    while (*subcmd == ' ' || *subcmd == '\t') ++subcmd;
    if (*subcmd == '\0') return;
    if (starts_with(subcmd, "echo ")) {
        size_t n = 0;
        const char* p = subcmd + 5;
        while (p[n] != '\0' && n + 1 < out_cap) { out[n] = p[n]; ++n; }
        out[n] = '\0';
    } else if (cmd_eq(subcmd, "pwd")) {
        const int32_t fd = usr::p9_open(ring, "/proc/cwd", abi::kOpenRead);
        if (fd >= 0) {
            const int32_t r = usr::p9_read(ring, fd, out, out_cap - 1);
            usr::close(ring, fd);
            out[r > 0 ? static_cast<size_t>(r) : 0u] = '\0';
        }
    } else if (starts_with(subcmd, "cat ") && subcmd[4] != '\0') {
        int32_t fd = open_retry(ring, subcmd + 4, abi::kOpenRead);
        if (fd >= 0) {
            char* buf = shm_buf + 2560;
            buf[0] = '\0';
            const uint32_t max_r = (out_cap - 1 < 240u) ? static_cast<uint32_t>(out_cap - 1) : 240u;
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, max_r, 0, 51);
            rd.flags = abi::kSqeFlagShm;
            rd.aux[0] = shm_id;
            rd.offset = 2560;
            int32_t r = ring_call_retry(ring, rd);
            usr::close(ring, fd);
            if (r > 0) {
                size_t n = static_cast<size_t>(r);
                if (n >= out_cap) n = out_cap - 1;
                for (size_t i = 0; i < n; ++i) out[i] = buf[i];
                out[n] = '\0';
            }
        }
    } else {
        char prog[64]{};
        size_t pl = 0;
        while (subcmd[pl] != '\0' && subcmd[pl] != ' ' && subcmd[pl] != '\t' && pl + 1 < sizeof(prog)) {
            prog[pl] = subcmd[pl];
            ++pl;
        }
        prog[pl] = '\0';
        int32_t rc = -1;
        if (prog[0] == '/') {
            rc = exec_file_elf(ring, shm_id, shm_buf, prog, subcmd, out, out_cap);
        } else {
            static constexpr const char* kDirs[] = {
                "/ext2/bin/", "/fs/bin/", "/boot/",
#if defined(__i386__)
                "/nfs/x86/bin/",
#elif defined(__x86_64__)
                "/nfs/x86_64/bin/",
#elif defined(__riscv)
                "/nfs/riscv64/bin/",
#elif defined(__aarch64__)
                "/nfs/aarch64/bin/",
#elif defined(__powerpc64__)
                "/nfs/ppc64/bin/",
#elif defined(__powerpc__)
                "/nfs/ppc/bin/",
#elif defined(__mips__)
                "/nfs/mips64/bin/",
#elif defined(__sparc__)
                "/nfs/sparc64/bin/",
#endif
                "/nfs/bin/"
            };
            for (size_t d = 0; d < sizeof(kDirs) / sizeof(kDirs[0]) && rc < 0; ++d) {
                char full[96]{};
                size_t fp = usr::append_str(full, 0, kDirs[d]);
                fp = usr::append_str(full, fp, prog);
                full[fp] = '\0';
                rc = exec_file_elf(ring, shm_id, shm_buf, full, subcmd, out, out_cap);
            }
        }
        (void)rc;
    }
    size_t len = usr::cstr_len(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) out[--len] = '\0';
}

[[gnu::noinline]] void expand_vars(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                   const char* src, char* dst, size_t dst_cap, bool keep_quotes = false) {
    static char env_buf[192];
    bool env_loaded = false;
    size_t env_len = 0;
    auto load_env = [&]() {
        if (env_loaded) return;
        env_loaded = true;
        const int32_t efd = usr::p9_open(ring, "/proc/env", abi::kOpenRead);
        if (efd >= 0) {
            const int32_t n = usr::p9_read(ring, efd, env_buf, sizeof(env_buf) - 1);
            usr::close(ring, efd);
            if (n > 0) env_len = static_cast<size_t>(n);
        }
    };
    auto lookup_env = [&](const char* key, size_t klen, size_t& vstart, size_t& vlen) -> bool {
        load_env();
        size_t p = 0;
        bool found = false;
        while (p < env_len) {
            while (p < env_len && env_buf[p] == ' ') ++p;
            size_t start = p;
            while (p < env_len && env_buf[p] != ' ' && env_buf[p] != '\n') ++p;
            size_t tok_len = p - start;
            if (tok_len > klen && env_buf[start + klen] == '=') {
                bool match = true;
                for (size_t m = 0; m < klen; ++m) {
                    if (env_buf[start + m] != key[m]) { match = false; break; }
                }
                if (match) {
                    vstart = start + klen + 1;
                    vlen = tok_len - (klen + 1);
                    found = true;
                }
            }
        }
        return found;
    };
    auto parse_arith_atom = [&](const char*& p) -> int32_t {
        while (*p == ' ' || *p == '\t') ++p;
        bool neg = false;
        if (*p == '-') { neg = true; ++p; }
        else if (*p == '+') { ++p; }
        if (*p == '$') ++p;
        if (*p >= '0' && *p <= '9') {
            int32_t v = 0;
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); ++p; }
            return neg ? -v : v;
        }
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || *p == '_') {
            char key[32]{};
            size_t kl = 0;
            while (((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                    (*p >= '0' && *p <= '9') || *p == '_') && kl + 1 < sizeof(key)) {
                key[kl++] = *p++;
            }
            size_t vs = 0, vl = 0;
            int32_t v = 0;
            if (lookup_env(key, kl, vs, vl)) {
                bool vn = false;
                size_t k = 0;
                if (k < vl && env_buf[vs + k] == '-') { vn = true; ++k; }
                while (k < vl && env_buf[vs + k] >= '0' && env_buf[vs + k] <= '9') {
                    v = v * 10 + (env_buf[vs + k] - '0');
                    ++k;
                }
                if (vn) v = -v;
            }
            return neg ? -v : v;
        }
        return 0;
    };

    size_t out = 0;
    bool in_squote = false;
    bool in_dquote = false;
    auto append_value = [&](const char* value, size_t len) {
        for (size_t i = 0; i < len && out + 1 < dst_cap; ++i) {
            const char ch = value[i];
            const bool control = ch == '\'' || ch == '|' || ch == '<' || ch == '>' || ch == '&' || ch == ';';
            if (keep_quotes && (ch == '"' || ch == '\\' || (!in_dquote && control))) {
                if (out + 2 >= dst_cap) break;
                dst[out++] = '\\';
            }
            dst[out++] = ch;
        }
    };
    for (size_t i = 0; src[i] != '\0' && out + 1 < dst_cap;) {
        const char quote = in_squote ? '\'' : in_dquote ? '"' : '\0';
        if (keep_quotes && src[i] == '\\' && sh_quoted_escape(quote, src[i + 1])) {
            if (out + 2 >= dst_cap) break;
            dst[out++] = src[i++];
            dst[out++] = src[i++];
            continue;
        }
        if (src[i] == '\'' && !in_dquote) {
            in_squote = !in_squote;
            if (keep_quotes) dst[out++] = src[i];
            ++i;
            continue;
        }
        if (src[i] == '"' && !in_squote) {
            in_dquote = !in_dquote;
            if (keep_quotes) dst[out++] = src[i];
            ++i;
            continue;
        }
        if (!in_squote && src[i] == '$' && src[i + 1] == '(' && src[i + 2] == '(') {
            const char* p = src + i + 3;
            int32_t acc = parse_arith_atom(p);
            while (*p != '\0' && !(p[0] == ')' && p[1] == ')')) {
                while (*p == ' ' || *p == '\t') ++p;
                if (p[0] == ')' && p[1] == ')') break;
                const char op = *p++;
                const int32_t rhs = parse_arith_atom(p);
                if (op == '+') acc += rhs;
                else if (op == '-') acc -= rhs;
                else if (op == '*') acc *= rhs;
                else if (op == '/' && rhs != 0) acc /= rhs;
                else if (op == '%' && rhs != 0) acc %= rhs;
            }
            if (p[0] == ')' && p[1] == ')') p += 2;
            if (acc < 0 && out + 1 < dst_cap) {
                dst[out++] = '-';
                acc = -acc;
            }
            char num[16];
            const size_t npos = usr::append_uint(num, 0, static_cast<uint32_t>(acc));
            for (size_t k = 0; k < npos && out + 1 < dst_cap; ++k) dst[out++] = num[k];
            i = static_cast<size_t>(p - src);
            continue;
        }
        if (!in_squote && src[i] == '$' && src[i + 1] == '(' && src[i + 2] != '(') {
            size_t j = i + 2;
            int depth = 1;
            char sub[128]{};
            size_t sl = 0;
            while (src[j] != '\0' && depth > 0) {
                if (src[j] == '(') ++depth;
                else if (src[j] == ')') {
                    --depth;
                    if (depth == 0) { ++j; break; }
                }
                if (sl + 1 < sizeof(sub)) sub[sl++] = src[j];
                ++j;
            }
            sub[sl] = '\0';
            char sub_exp[128]{};
            expand_vars(ring, shm_id, shm_buf, sub, sub_exp, sizeof(sub_exp));
            char cap[128]{};
            eval_cmd_capture(ring, shm_id, shm_buf, sub_exp, cap, sizeof(cap));
            append_value(cap, usr::cstr_len(cap));
            i = j;
            continue;
        }
        if (!in_squote && src[i] == '$' && src[i + 1] == '{') {
            size_t j = i + 2;
            char body[96]{};
            size_t bl = 0;
            while (src[j] != '\0' && src[j] != '}' && bl + 1 < sizeof(body)) body[bl++] = src[j++];
            if (src[j] == '}') ++j;
            body[bl] = '\0';
            // Split into name and optional op (:- / - / :+ / +) + word.
            size_t nlen = 0;
            while (nlen < bl && body[nlen] != ':' && body[nlen] != '-' && body[nlen] != '+') ++nlen;
            const char* op = body + nlen;
            const char* word = nullptr;
            char op_kind = 0; // '-' or '+'
            if (op[0] == ':' && (op[1] == '-' || op[1] == '+')) { op_kind = op[1]; word = op + 2; }
            else if (op[0] == '-' || op[0] == '+') { op_kind = op[0]; word = op + 1; }

            char val[64]{};
            size_t vlen = 0;
            bool is_set = false;
            if (nlen == 1 && body[0] >= '1' && body[0] <= '9') {
                const size_t idx = static_cast<size_t>(body[0] - '1');
                if (idx < g_pos_argc) {
                    is_set = true;
                    for (size_t k = 0; g_pos_args[idx][k] != '\0' && vlen + 1 < sizeof(val); ++k) val[vlen++] = g_pos_args[idx][k];
                }
            } else if (nlen == 1 && body[0] == '#') {
                is_set = true;
                vlen = usr::append_uint(val, 0, g_pos_argc);
            } else if (nlen > 0) {
                size_t vs = 0, vl = 0;
                if (lookup_env(body, nlen, vs, vl)) {
                    is_set = true;
                    for (size_t k = 0; k < vl && vlen + 1 < sizeof(val); ++k) val[vlen++] = env_buf[vs + k];
                }
            }
            val[vlen] = '\0';
            if (op_kind == '-') {
                if (is_set && vlen > 0) {
                    append_value(val, vlen);
                } else if (word) {
                    char wexp[64]{};
                    expand_vars(ring, shm_id, shm_buf, word, wexp, sizeof(wexp));
                    append_value(wexp, usr::cstr_len(wexp));
                }
            } else if (op_kind == '+') {
                if (is_set && vlen > 0 && word) {
                    char wexp[64]{};
                    expand_vars(ring, shm_id, shm_buf, word, wexp, sizeof(wexp));
                    append_value(wexp, usr::cstr_len(wexp));
                }
            } else {
                append_value(val, vlen);
            }
            i = j;
            continue;
        }
        if (!in_squote && src[i] == '$' && src[i + 1] == '?') {
            uint64_t val = static_cast<uint64_t>(g_last_status >= 0 ? g_last_status : 1);
            char num[16];
            size_t npos = usr::append_uint(num, 0, val);
            for (size_t k = 0; k < npos && out + 1 < dst_cap; ++k) dst[out++] = num[k];
            i += 2;
            continue;
        }
        if (!in_squote && src[i] == '$' && src[i + 1] == '#') {
            char num[16];
            size_t npos = usr::append_uint(num, 0, g_pos_argc);
            for (size_t k = 0; k < npos && out + 1 < dst_cap; ++k) dst[out++] = num[k];
            i += 2;
            continue;
        }
        if (!in_squote && src[i] == '$' && (src[i + 1] == '@' || src[i + 1] == '*')) {
            for (size_t a = 0; a < g_pos_argc; ++a) {
                if (a > 0 && out + 1 < dst_cap) dst[out++] = ' ';
                append_value(g_pos_args[a], usr::cstr_len(g_pos_args[a]));
            }
            i += 2;
            continue;
        }
        if (!in_squote && src[i] == '$' && src[i + 1] >= '1' && src[i + 1] <= '9') {
            const size_t idx = static_cast<size_t>(src[i + 1] - '1');
            if (idx < g_pos_argc) {
                append_value(g_pos_args[idx], usr::cstr_len(g_pos_args[idx]));
            }
            i += 2;
            continue;
        }
        if (!in_squote && src[i] == '$' && ((src[i + 1] >= 'A' && src[i + 1] <= 'Z') ||
                              (src[i + 1] >= 'a' && src[i + 1] <= 'z') || src[i + 1] == '_')) {
            size_t j = i + 1;
            char key[32]{};
            size_t klen = 0;
            while (((src[j] >= 'A' && src[j] <= 'Z') || (src[j] >= 'a' && src[j] <= 'z') ||
                    (src[j] >= '0' && src[j] <= '9') || src[j] == '_') &&
                   klen + 1 < sizeof(key)) {
                key[klen++] = src[j++];
            }
            key[klen] = '\0';
            size_t vs = 0, vl = 0;
            if (lookup_env(key, klen, vs, vl)) {
                append_value(env_buf + vs, vl);
            }
            i = j;
            continue;
        }
        dst[out++] = src[i++];
    }
    dst[out] = '\0';
}

[[gnu::noinline]] void run_script_file(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
                                       uint32_t shm_id, char* shm_buf, const char* path) {
    const int32_t fd = open_retry(ring, path, abi::kOpenRead);
    if (fd < 0) {
        g_last_status = 1;
        return;
    }
    static char script[1536];
    shm_buf[2560] = '\0';
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, sizeof(script) - 1, 0, 199);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = shm_id;
    rd.offset = 2560;
    int32_t r = ring_call_retry(ring, rd);
    usr::close(ring, fd);
    if (r < 0) {
        g_last_status = 1;
        return;
    }
    size_t n = usr::cstr_len(shm_buf + 2560);
    if (n >= sizeof(script)) n = sizeof(script) - 1;
    for (size_t i = 0; i < n; ++i) script[i] = shm_buf[2560 + i];
    script[n] = '\0';

    size_t pos = 0;
    while (pos < n) {
        char line[160]{};
        size_t l = 0;
        while (pos < n && script[pos] != '\n' && script[pos] != '\r') {
            if (l + 1 < sizeof(line)) line[l++] = script[pos];
            ++pos;
        }
        while (pos < n && (script[pos] == '\n' || script[pos] == '\r')) ++pos;
        line[l] = '\0';
        size_t s = 0;
        while (line[s] == ' ' || line[s] == '\t') ++s;
        if (line[s] == '\0' || line[s] == '#') continue;
        run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, line + s);
    }
}

[[gnu::noinline]] void run_scripttest(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
                                      uint32_t shm_id, char* shm_buf) {
    static char saved_env[192];
    size_t saved_env_len = 0;
    {
        const int32_t efd = usr::p9_open(ring, "/proc/env", abi::kOpenRead);
        if (efd >= 0) {
            const int32_t n = usr::p9_read(ring, efd, saved_env, sizeof(saved_env) - 1);
            usr::close(ring, efd);
            if (n > 0) saved_env_len = static_cast<size_t>(n);
        }
    }
    static constexpr char kDir[] = "/fs/etc";
    (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kMkdir, 0, reinterpret_cast<uintptr_t>(kDir),
                                                sizeof(kDir) - 1, 0, 200));
    static constexpr char kScript[] =
        "# krnl boot rc script\n"
        "export GREET=hello-rc\n"
        "true && echo $GREET-ok > /fs/etc/rc.out\n"
        "false && echo bad > /fs/etc/rc.out\n"
        "false || echo status=$? > /fs/etc/rc.st\n"
        "if [ -f /fs/etc/rc ] && [ $GREET = hello-rc ]; then echo if-ok > /fs/etc/rc.if; else echo if-bad > /fs/etc/rc.if; fi\n"
        "for k in a b c; do echo $k >> /fs/etc/rc.for; done\n"
        "export N=0\n"
        "while [ $N -lt 3 ]; do export N=$((N + 1)); done\n"
        "echo \"$N;ok\" > /fs/etc/rc.w\n"
        "echo $(echo cmdsub-ok) > /fs/etc/rc.sub\n"
        "echo hello-pipe | upper | grep HELLO > /fs/etc/rc.mp\n"
        "greet() { shift; echo hi-$1-$#-${UNSET_V:-def} > /fs/etc/rc.fn; }\n"
        "greet drop krnl os\n"
        "export TMPV=123\n"
        "unset TMPV\n"
        "echo ${TMPV:-gone} > /fs/etc/rc.un\n"
        "echo rv-ok > /fs/etc/rc.in\n"
        "read RV < /fs/etc/rc.in\n"
        "case $RV in foo|bar) echo bad > /fs/etc/rc.cs ;; rv-*) echo case-$RV > /fs/etc/rc.cs ;; *) echo miss > /fs/etc/rc.cs ;; esac\n";
    write_path(ring, shm_id, shm_buf, "/fs/etc/rc", kScript, false);
    run_script_file(ring, cons_fd, ticks_fd, shm_id, shm_buf, "/fs/etc/rc");

    if (saved_env_len > 0) {
        const int32_t wfd = usr::p9_open(ring, "/proc/env", abi::kOpenWrite);
        if (wfd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(wfd),
                                               reinterpret_cast<uintptr_t>(saved_env),
                                               static_cast<uint32_t>(saved_env_len), 0, 200));
            usr::close(ring, wfd);
        }
    }

    auto read_small = [&](const char* p, char* out, size_t cap) -> size_t {
        out[0] = '\0';
        shm_buf[2560] = '\0';
        const int32_t fd = open_retry(ring, p, abi::kOpenRead);
        if (fd < 0) return 0;
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, static_cast<uint32_t>(cap - 1), 0, 201);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = 2560;
        int32_t r = ring_call_retry(ring, rd);
        usr::close(ring, fd);
        if (r < 0) return 0;
        size_t n = usr::cstr_len(shm_buf + 2560);
        if (n >= cap) n = cap - 1;
        for (size_t i = 0; i < n; ++i) out[i] = shm_buf[2560 + i];
        out[n] = '\0';
        return n;
    };
    char out1[48]{}, out2[48]{}, out3[48]{}, out4[48]{}, out5[48]{}, out6[48]{}, out7[48]{}, out8[48]{}, out9[48]{}, out10[48]{};
    read_small("/fs/etc/rc.out", out1, sizeof(out1));
    read_small("/fs/etc/rc.st", out2, sizeof(out2));
    read_small("/fs/etc/rc.if", out3, sizeof(out3));
    read_small("/fs/etc/rc.for", out4, sizeof(out4));
    read_small("/fs/etc/rc.w", out5, sizeof(out5));
    read_small("/fs/etc/rc.sub", out6, sizeof(out6));
    read_small("/fs/etc/rc.mp", out7, sizeof(out7));
    read_small("/fs/etc/rc.fn", out8, sizeof(out8));
    read_small("/fs/etc/rc.cs", out9, sizeof(out9));
    read_small("/fs/etc/rc.un", out10, sizeof(out10));
    const bool ok = cmd_eq(out1, "hello-rc-ok") && cmd_eq(out2, "status=1") &&
                    cmd_eq(out3, "if-ok") && cmd_eq(out4, "abc") && cmd_eq(out5, "3;ok") &&
                    cmd_eq(out6, "cmdsub-ok") && cmd_eq(out7, "HELLO-PIPE") &&
                    cmd_eq(out8, "hi-krnl-2-def") && cmd_eq(out9, "case-rv-ok") && cmd_eq(out10, "gone");
    char msg[128];
    size_t pos = 0;
    if (ok) {
        pos = usr::append_str(msg, pos, "[sh] sh_script OK (var=");
        pos = usr::append_str(msg, pos, out1);
        pos = usr::append_str(msg, pos, " chain=OK if=OK for=abc rc=/fs/etc/rc)\n");
    } else {
        pos = usr::append_str(msg, pos, "[sh] sh_script FAIL (o1=");
        pos = usr::append_str(msg, pos, out1);
        pos = usr::append_str(msg, pos, " o2=");
        pos = usr::append_str(msg, pos, out2);
        pos = usr::append_str(msg, pos, " o3=");
        pos = usr::append_str(msg, pos, out3);
        pos = usr::append_str(msg, pos, " o4=");
        pos = usr::append_str(msg, pos, out4);
        pos = usr::append_str(msg, pos, ")\n");
    }
    msg[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, msg);
}

[[gnu::noinline]] void run_fslocktest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    char resp[64]{};
    // 1. rmdir ENOTEMPTY -> rm child -> rmdir ok
    static constexpr char kDir[] = "/fs/sym_dir";
    (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kMkdir, 0, reinterpret_cast<uintptr_t>(kDir),
                                                sizeof(kDir) - 1, 0, 202));
    const int32_t tfd = open_retry(ring, "/fs/sym_dir/tmp", abi::kOpenWrite | abi::kOpenCreate);
    if (tfd >= 0) usr::close(ring, tfd);
    fs_ctl_cmd(ring, shm_id, shm_buf, "rmdir /fs/sym_dir", resp, sizeof(resp));
    const bool rmdir_ne = cmd_eq(resp, "ENOTEMPTY");
    static constexpr char kTmp[] = "/fs/sym_dir/tmp";
    (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kUnlink, 0, reinterpret_cast<uintptr_t>(kTmp),
                                                sizeof(kTmp) - 1, 0, 203));
    fs_ctl_cmd(ring, shm_id, shm_buf, "rmdir /fs/sym_dir", resp, sizeof(resp));
    const bool rmdir_ok = cmd_eq(resp, "ok");

    // 2. symlink + transparent read
    fs_ctl_cmd(ring, shm_id, shm_buf, "symlink /fs/persist /fs/persist.lnk", resp, sizeof(resp));
    bool sym_ok = cmd_eq(resp, "ok");
    if (sym_ok) {
        shm_buf[2560] = '\0';
        const int32_t sfd = open_retry(ring, "/fs/persist.lnk", abi::kOpenRead);
        if (sfd >= 0) {
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(sfd), 0, 64, 0, 204);
            rd.flags = abi::kSqeFlagShm;
            rd.aux[0] = shm_id;
            rd.offset = 2560;
            (void)ring_call_retry(ring, rd);
            usr::close(ring, sfd);
            sym_ok = starts_with(shm_buf + 2560, "persistent-disk-ok");
        } else {
            sym_ok = false;
        }
    }
    static constexpr char kLnk[] = "/fs/persist.lnk";
    (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kUnlink, 0, reinterpret_cast<uintptr_t>(kLnk),
                                                sizeof(kLnk) - 1, 0, 205));

    // 3. advisory flock: exclusive conflict -> unlock -> concurrent shared x2 -> unlock
    fs_ctl_cmd(ring, shm_id, shm_buf, "flock ex /fs/persist 10", resp, sizeof(resp));
    bool lk_ok = cmd_eq(resp, "ok");
    fs_ctl_cmd(ring, shm_id, shm_buf, "flock ex /fs/persist 20", resp, sizeof(resp));
    lk_ok = lk_ok && cmd_eq(resp, "EAGAIN");
    fs_ctl_cmd(ring, shm_id, shm_buf, "flock sh /fs/persist 20", resp, sizeof(resp));
    lk_ok = lk_ok && cmd_eq(resp, "EAGAIN");
    fs_ctl_cmd(ring, shm_id, shm_buf, "flock un /fs/persist 10", resp, sizeof(resp));
    lk_ok = lk_ok && cmd_eq(resp, "ok");
    fs_ctl_cmd(ring, shm_id, shm_buf, "flock sh /fs/persist 10", resp, sizeof(resp));
    lk_ok = lk_ok && cmd_eq(resp, "ok");
    fs_ctl_cmd(ring, shm_id, shm_buf, "flock sh /fs/persist 20", resp, sizeof(resp));
    lk_ok = lk_ok && cmd_eq(resp, "ok");
    fs_ctl_cmd(ring, shm_id, shm_buf, "flock un /fs/persist 10", resp, sizeof(resp));
    fs_ctl_cmd(ring, shm_id, shm_buf, "flock un /fs/persist 20", resp, sizeof(resp));

    const bool all_ok = rmdir_ne && rmdir_ok && sym_ok && lk_ok;
    sh_print(ring, cons_fd, shm_id, shm_buf,
             all_ok ? "[sh] fs_sym_lock OK (symlink=OK rmdir=ENOTEMPTY/ok flock=EAGAIN/sh2)\n"
                    : "[sh] fs_sym_lock FAIL\n");
}

[[gnu::noinline]] bool lookup_passwd_user(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                          const char* want_name, uint32_t want_uid, bool by_name,
                                          char* out_name, size_t out_cap, uint32_t* out_uid, uint32_t* out_gid) {
    shm_buf[2560] = '\0';
    const int32_t fd = open_retry(ring, "/fs/etc/passwd", abi::kOpenRead);
    if (fd < 0) return false;
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, 255, 0, 206);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = shm_id;
    rd.offset = 2560;
    (void)ring_call_retry(ring, rd);
    usr::close(ring, fd);
    const char* p = shm_buf + 2560;
    while (*p) {
        char nm[24]{};
        size_t nl = 0;
        while (*p && *p != ':' && *p != '\n' && nl + 1 < sizeof(nm)) nm[nl++] = *p++;
        nm[nl] = '\0';
        if (*p != ':') { while (*p && *p != '\n') ++p; if (*p == '\n') ++p; continue; }
        ++p;
        uint32_t u = 0, g = 0;
        while (*p >= '0' && *p <= '9') { u = u * 10u + static_cast<uint32_t>(*p - '0'); ++p; }
        if (*p == ':') ++p;
        while (*p >= '0' && *p <= '9') { g = g * 10u + static_cast<uint32_t>(*p - '0'); ++p; }
        while (*p && *p != '\n') ++p;
        if (*p == '\n') ++p;
        if ((by_name && cmd_eq(nm, want_name)) || (!by_name && u == want_uid)) {
            if (out_name && out_cap > 0) {
                size_t k = 0;
                while (k + 1 < out_cap && nm[k] != '\0') { out_name[k] = nm[k]; ++k; }
                out_name[k] = '\0';
            }
            if (out_uid) *out_uid = u;
            if (out_gid) *out_gid = g;
            return true;
        }
    }
    return false;
}

[[gnu::noinline]] void run_svcdtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kPasswd[] = "root:0:0:/\nguest:1000:1000:/fs\n";
    write_path(ring, shm_id, shm_buf, "/fs/etc/passwd", kPasswd, false);

    uint32_t u = 0, g = 0;
    char resolved[24]{};
    bool login_ok = lookup_passwd_user(ring, shm_id, shm_buf, "guest", 0, true, nullptr, 0, &u, &g) &&
                    u == 1000u && g == 1000u;
    if (login_ok) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, u, 0, 0, g, 207));
        const int32_t cur = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, 0xFFFFFFFFu, 0, 0, 0, 208));
        login_ok = ((static_cast<uint32_t>(cur) & 0xFFFFu) == 1000u) &&
                   lookup_passwd_user(ring, shm_id, shm_buf, nullptr, 1000u, false, resolved, sizeof(resolved), nullptr, nullptr) &&
                   cmd_eq(resolved, "guest");
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, 0, 0, 0, 0, 209));
    }

    auto read_svc = [&](char* dst, size_t cap) {
        dst[0] = '\0';
        const int32_t fd = usr::p9_open(ring, "/proc/svc", abi::kOpenRead);
        if (fd < 0) return;
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, static_cast<uint32_t>(cap - 1), 0, 210);
        rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        rd.aux[0] = shm_id;
        rd.offset = 2560;
        usr::ring_call(ring, rd);
        usr::close(ring, fd);
        size_t i = 0;
        while (i + 1 < cap && shm_buf[2560 + i] != '\0') { dst[i] = shm_buf[2560 + i]; ++i; }
        dst[i] = '\0';
    };
    auto write_svc = [&](const char* msg) {
        const int32_t fd = usr::p9_open(ring, "/proc/svc", abi::kOpenWrite);
        if (fd < 0) return;
        const size_t n = usr::cstr_len(msg);
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd),
                                           reinterpret_cast<uintptr_t>(msg), static_cast<uint32_t>(n), 0, 211));
        usr::close(ring, fd);
    };
    auto contains_str = [](const char* hay, const char* needle) -> bool {
        const size_t nl = usr::cstr_len(needle);
        for (size_t i = 0; hay[i] != '\0'; ++i) {
            bool m = true;
            for (size_t j = 0; j < nl; ++j) {
                if (hay[i + j] != needle[j]) { m = false; break; }
            }
            if (m) return true;
        }
        return false;
    };

    char sbuf[192]{};
    write_svc("start syslogd");
    read_svc(sbuf, sizeof(sbuf));
    const bool start_ok = contains_str(sbuf, "syslogd:#");
    write_svc("stop syslogd");
    read_svc(sbuf, sizeof(sbuf));
    const bool stop_ok = !contains_str(sbuf, "syslogd:#");

    sh_print(ring, cons_fd, shm_id, shm_buf,
             (login_ok && start_ok && stop_ok)
                 ? "[sh] multiuser_svc OK (login=guest/root svc_start=OK svc_stop=OK)\n"
                 : "[sh] multiuser_svc FAIL\n");
}

[[gnu::noinline]] void run_nctest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "nc";
    static constexpr char kArgs[] = "-l 4242";
    abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, 0, reinterpret_cast<uintptr_t>(kMod),
                                sizeof(kMod) - 1, 0, 215);
    sp.aux[0] = reinterpret_cast<uintptr_t>(kArgs);
    sp.aux[1] = sizeof(kArgs) - 1;
    const int32_t pid = usr::ring_call(ring, sp);

    auto shm_rd = [&](int32_t fd, char* out, size_t cap) -> size_t {
        shm_buf[2560] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0,
                                    static_cast<uint32_t>(cap - 1), 0, 216);
        rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        rd.aux[0] = shm_id;
        rd.offset = 2560;
        usr::ring_call(ring, rd);
        size_t n = 0;
        while (n + 1 < cap && shm_buf[2560 + n] != '\0') { out[n] = shm_buf[2560 + n]; ++n; }
        out[n] = '\0';
        return n;
    };
    auto wr_str = [&](int32_t fd, const char* s) {
        const size_t n = usr::cstr_len(s);
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd),
                                           reinterpret_cast<uintptr_t>(s), static_cast<uint32_t>(n), 0, 217));
    };

    char rx[96]{};
    int32_t rc = -1;
    if (pid >= 0) {
        for (uint32_t y = 0; y < 8; ++y) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 218));
        }
        const int32_t cclone = open_retry(ring, "/net/tcp/clone", abi::kOpenRead);
        if (cclone >= 0) {
            char cid[16]{};
            shm_rd(cclone, cid, sizeof(cid));
            char ctl_p[32]{}, dat_p[32]{};
            size_t p = usr::append_str(ctl_p, 0, "/net/tcp/");
            p = usr::append_str(ctl_p, p, cid);
            p = usr::append_str(ctl_p, p, "/ctl");
            ctl_p[p] = '\0';
            p = usr::append_str(dat_p, 0, "/net/tcp/");
            p = usr::append_str(dat_p, p, cid);
            p = usr::append_str(dat_p, p, "/data");
            dat_p[p] = '\0';

            const int32_t cctl = open_retry(ring, ctl_p, abi::kOpenRead | abi::kOpenWrite);
            const int32_t cdat = open_retry(ring, dat_p, abi::kOpenRead | abi::kOpenWrite);
            for (uint32_t tries = 0; tries < 50; ++tries) {
                wr_str(cctl, "connect 127.0.0.1!4242");
                char st[48]{};
                shm_rd(cctl, st, sizeof(st));
                if (starts_with(st, "state=ESTABLISHED")) break;
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 219));
            }
            // Send 3 separate TCP segments to verify multi-segment stream reassembly.
            wr_str(cdat, "part1-");
            wr_str(cdat, "part2-");
            wr_str(cdat, "END");
            for (uint32_t tries = 0; tries < 200 && rx[0] == '\0'; ++tries) {
                shm_rd(cdat, rx, sizeof(rx));
                if (rx[0] == '\0') usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 220));
            }
            wr_str(cctl, "close");
            usr::close(ring, cdat);
            usr::close(ring, cctl);
            usr::close(ring, cclone);
        }
        rc = wait_retry(ring, pid);
    }
    const bool ok = (rc == 0 && cmd_eq(rx, "NC-OK:part1-part2-END"));
    char out[96];
    size_t pos = 0;
    if (ok) {
        pos = usr::append_str(out, pos, "[sh] nc_stream OK (rx=");
        pos = usr::append_str(out, pos, rx);
        pos = usr::append_str(out, pos, " exit=0)\n");
    } else {
        pos = usr::append_str(out, pos, "[sh] nc_stream FAIL (rx=");
        pos = usr::append_str(out, pos, rx);
        pos = usr::append_str(out, pos, " exit=");
        pos = usr::append_uint(out, pos, static_cast<uint64_t>(rc >= 0 ? rc : 99));
        pos = usr::append_str(out, pos, ")\n");
    }
    out[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, out);
}

[[gnu::noinline]] void run_mmaptest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "hello";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 13u, 221));
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;
    sh_print(ring, cons_fd, shm_id, shm_buf,
             (rc == 0) ? "[sh] mmap_shared OK (shared_fork=OK boot_elf=OK fs_mmap=OK)\n"
                       : "[sh] mmap_shared FAIL\n");
}

[[gnu::noinline]] void run_socktest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "hello";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 14u, 222));
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;
    sh_print(ring, cons_fd, shm_id, shm_buf,
             (rc == 0) ? "[sh] socketpair OK (duplex=OK shm_pass=OK hup=OK exit=0)\n"
                       : "[sh] socketpair FAIL\n");
}

[[gnu::noinline]] void run_pietest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "pietest";
    static char out1[96];
    static char out2[96];
    auto run_once = [&](char* dst, size_t cap) -> int32_t {
        dst[0] = '\0';
        int32_t p[2] = {-1, -1};
        if (usr::pipe(ring, p) != 0) return -1;
        abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, 0,
                                    reinterpret_cast<uintptr_t>(kMod),
                                    sizeof(kMod) - 1, 0u, 223);
        sp.aux[2] = (1ULL << 32) | (0xFFFFULL << 16) | static_cast<uint64_t>(p[1]);
        const int32_t tid = usr::ring_call(ring, sp);
        usr::close(ring, p[1]);
        if (tid < 0) {
            usr::close(ring, p[0]);
            return -1;
        }
        size_t pos = 0;
        for (int tries = 0; tries < 64 && pos + 1 < cap; ++tries) {
            const int32_t n = usr::p9_read(ring, p[0], dst + pos, cap - 1 - pos);
            if (n == abi::kErrAgain) continue;
            if (n <= 0) break;
            pos += static_cast<size_t>(n);
        }
        dst[pos] = '\0';
        usr::close(ring, p[0]);
        return wait_retry(ring, tid);
    };
    const int32_t rc1 = run_once(out1, sizeof(out1));
    const int32_t rc2 = run_once(out2, sizeof(out2));
    auto has_sub = [](const char* s, const char* sub) -> bool {
        const size_t n = usr::cstr_len(sub);
        for (size_t i = 0; s[i] != '\0'; ++i) {
            bool match = true;
            for (size_t j = 0; j < n; ++j) {
                if (s[i + j] != sub[j]) { match = false; break; }
            }
            if (match) return true;
        }
        return false;
    };
    const bool reloc_ok = (rc1 == 0 && rc2 == 0 &&
                           has_sub(out1, "tag=PIE_OK fn=42") &&
                           has_sub(out2, "tag=PIE_OK fn=42"));
    bool diff_base = false;
    if (reloc_ok) {
        size_t i = 0;
        while (out1[i] != '\0' || out2[i] != '\0') {
            if (out1[i] != out2[i]) { diff_base = true; break; }
            ++i;
        }
    }
    sh_print(ring, cons_fd, shm_id, shm_buf,
             (reloc_ok && diff_base) ? "[sh] pie OK (reloc=OK dynamic_base=OK exit=0)\n"
                                     : "[sh] pie FAIL\n");
}

[[gnu::noinline]] void run_demandtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "hello";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 15u, 224));
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;
    sh_print(ring, cons_fd, shm_id, shm_buf,
             (rc == 0) ? "[sh] demand_paging OK (lazy=OK stack_grow=OK guard=OK exit=0)\n"
                       : "[sh] demand_paging FAIL\n");
}

[[gnu::noinline]] void run_schedtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "hello";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 16u, 225));
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;
    sh_print(ring, cons_fd, shm_id, shm_buf,
             (rc == 0) ? "[sh] sched_prio OK (prio=OK aff=OK exit=0)\n"
                       : "[sh] sched_prio FAIL\n");
}

[[gnu::noinline]] void run_nstest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "hello";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 17u, 227));
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;
    sh_print(ring, cons_fd, shm_id, shm_buf,
             (rc == 0) ? "[sh] ns_scale OK (unshare=OK whiteout=OK shm16k=OK exit=0)\n"
                       : "[sh] ns_scale FAIL\n");
}

[[gnu::noinline]] void run_rootfstest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    // 1. Copy PIE binary /boot/pietest onto persistent KPFS v6 block storage (/fs/bin/pietest).
    const int32_t sfd = open_retry(ring, "/boot/pietest", abi::kOpenRead);
    const int32_t dfd = open_retry(ring, "/fs/bin/pietest", abi::kOpenWrite | abi::kOpenCreate);
    size_t total = 0;
    bool cp_ok = false;
    if (sfd >= 0 && dfd >= 0) {
        cp_ok = true;
        while (total < 49152) {
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(sfd),
                                        reinterpret_cast<uintptr_t>(shm_buf + 2560),
                                        1536, 0, 227);
            rd.aux[1] = total;
            const int32_t n = usr::ring_call(ring, rd);
            if (n <= 0) break;
            abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dfd),
                                        0, static_cast<uint32_t>(n), 0, 228);
            wr.flags = abi::kSqeFlagShm;
            wr.aux[0] = shm_id;
            wr.offset = 2560;
            wr.aux[1] = total;
            int32_t r = ring_call_retry(ring, wr);
            if (r < 0) { cp_ok = false; break; }
            abi::StatInfo dst_st{};
            static constexpr char kDst[] = "/fs/bin/pietest";
            abi::Sqe sq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(kDst),
                                        sizeof(kDst) - 1, 0, 228);
            sq.aux[0] = reinterpret_cast<uintptr_t>(&dst_st);
            (void)ring_call_retry(ring, sq);
            total += static_cast<size_t>(n);
        }
    }
    if (sfd >= 0) usr::close(ring, sfd);
    if (dfd >= 0) usr::close(ring, dfd);

    // 2. Sync dirty superblock/inodes via /fs/ctl.
    char resp[64]{};
    fs_ctl_cmd(ring, shm_id, shm_buf, "sync", resp, sizeof(resp));
    const bool sync_ok = (resp[0] == 's' && resp[1] == 'y' && resp[5] == 'O' && resp[6] == 'K');

    // 3. Read back /fs/bin/pietest from disk and execute it as a relocated PIE binary!
    int32_t rc = -1;
    if (cp_ok && total >= 64) {
        uint8_t* elf_buf = static_cast<uint8_t*>(usr::malloc(total));
        const int32_t rfd = elf_buf ? open_retry(ring, "/fs/bin/pietest", abi::kOpenRead) : -1;
        size_t rtot = 0;
        if (rfd >= 0) {
            while (rtot < total) {
                const size_t chunk = (total - rtot > 1536) ? 1536 : (total - rtot);
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd),
                                            0, static_cast<uint32_t>(chunk), 0, 229);
                rd.flags = abi::kSqeFlagShm;
                rd.aux[0] = shm_id;
                rd.offset = 2560;
                rd.aux[1] = rtot;
                (void)ring_call_retry(ring, rd);
                for (size_t i = 0; i < chunk; ++i) elf_buf[rtot + i] = static_cast<uint8_t>(shm_buf[2560 + i]);
                rtot += chunk;
            }
            usr::close(ring, rfd);
            abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, 0, reinterpret_cast<uintptr_t>(elf_buf),
                                        static_cast<uint32_t>(rtot), abi::kSpawnElfBuf, 230);
            const int32_t tid = usr::ring_call(ring, sp);
            if (tid >= 0) rc = wait_retry(ring, tid);
        }
        if (elf_buf) usr::free(elf_buf);
    }
    sh_print(ring, cons_fd, shm_id, shm_buf,
             (cp_ok && sync_ok && rc == 0)
                 ? "[sh] rootfs_kpfs6 OK (sectors=1920 inodes=128 sync=OK pie_disk_exec=0)\n"
                 : "[sh] rootfs_kpfs6 FAIL\n");
}

[[gnu::noinline]] void run_net2test(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    // 1. Verify /dev/urandom returns distinct non-zero 16-byte entropy blocks.
    bool rng_ok = false;
    const int32_t ufd = open_retry(ring, "/dev/urandom", abi::kOpenRead);
    if (ufd >= 0) {
        uint8_t r1[16]{}, r2[16]{};
        const int32_t n1 = usr::p9_read(ring, ufd, r1, sizeof(r1));
        const int32_t n2 = usr::p9_read(ring, ufd, r2, sizeof(r2));
        usr::close(ring, ufd);
        bool nz = false, diff = false;
        for (size_t i = 0; i < 16; ++i) {
            if (r1[i] != 0 || r2[i] != 0) nz = true;
            if (r1[i] != r2[i]) diff = true;
        }
        rng_ok = (n1 == 16 && n2 == 16 && nz && diff);
    }

    // 2. Verify /net/dhcp endpoint.
    bool dhcp_ok = false;
    const int32_t dfd = open_retry(ring, "/net/dhcp", abi::kOpenRead);
    if (dfd >= 0) {
        shm_buf[2560] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(dfd), 0, 64, 0, 231);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = 2560;
        usr::ring_call(ring, rd);
        usr::close(ring, dfd);
        dhcp_ok = (shm_buf[2560] == 'd' && shm_buf[2561] == 'h' && shm_buf[2562] == 'c' && shm_buf[2563] == 'p');
    }

    // 3. Verify concurrent 2-client loopback TCP accept backlog on port 9090.
    auto net_rd = [&](int32_t fd, char* out, size_t cap) {
        shm_buf[2560] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, static_cast<uint32_t>(cap - 1), 0, 232);
        rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        rd.aux[0] = shm_id;
        rd.offset = 2560;
        usr::ring_call(ring, rd);
        size_t i = 0;
        while (i + 1 < cap && shm_buf[2560 + i] != '\0') { out[i] = shm_buf[2560 + i]; ++i; }
        out[i] = '\0';
    };
    auto net_wr = [&](int32_t fd, const char* s) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd),
                                           reinterpret_cast<uintptr_t>(s),
                                           static_cast<uint32_t>(usr::cstr_len(s)), 0, 233));
    };
    auto make_path = [](char* dst, char id_ch, const char* leaf) {
        size_t p = usr::append_str(dst, 0, "/net/tcp/");
        dst[p++] = id_ch;
        dst[p++] = '/';
        p = usr::append_str(dst, p, leaf);
        dst[p] = '\0';
    };

    bool backlog_ok = false;
    const int32_t l_cl = open_retry(ring, "/net/tcp/clone", abi::kOpenRead);
    const int32_t c1_cl = open_retry(ring, "/net/tcp/clone", abi::kOpenRead);
    const int32_t c2_cl = open_retry(ring, "/net/tcp/clone", abi::kOpenRead);
    if (l_cl >= 0 && c1_cl >= 0 && c2_cl >= 0) {
        char lid[8]{}, c1id[8]{}, c2id[8]{};
        net_rd(l_cl, lid, sizeof(lid));
        net_rd(c1_cl, c1id, sizeof(c1id));
        net_rd(c2_cl, c2id, sizeof(c2id));
        char lp[32], c1p[32], c2p[32];
        make_path(lp, lid[0], "ctl");
        const int32_t l_ctl = open_retry(ring, lp, abi::kOpenWrite);
        net_wr(l_ctl, "announce 9090");
        usr::close(ring, l_ctl);

        // Connect BOTH clients before accepting either (tests accept_q backlog!).
        make_path(c1p, c1id[0], "ctl");
        make_path(c2p, c2id[0], "ctl");
        const int32_t c1_ctl = open_retry(ring, c1p, abi::kOpenWrite);
        const int32_t c2_ctl = open_retry(ring, c2p, abi::kOpenWrite);
        net_wr(c1_ctl, "connect 127.0.0.1!9090");
        net_wr(c2_ctl, "connect 127.0.0.1!9090");
        usr::close(ring, c1_ctl);
        usr::close(ring, c2_ctl);

        // Accept BOTH from backlog!
        make_path(lp, lid[0], "listen");
        const int32_t l_acc = open_retry(ring, lp, abi::kOpenRead);
        char a1id[8]{}, a2id[8]{};
        net_rd(l_acc, a1id, sizeof(a1id));
        net_rd(l_acc, a2id, sizeof(a2id));
        usr::close(ring, l_acc);

        if (a1id[0] >= '0' && a1id[0] <= '7' && a2id[0] >= '0' && a2id[0] <= '7' && a1id[0] != a2id[0]) {
            make_path(c1p, c1id[0], "data");
            make_path(c2p, c2id[0], "data");
            const int32_t c1_d = open_retry(ring, c1p, abi::kOpenWrite);
            const int32_t c2_d = open_retry(ring, c2p, abi::kOpenWrite);
            net_wr(c1_d, "C1-OK");
            net_wr(c2_d, "C2-OK");
            usr::close(ring, c1_d);
            usr::close(ring, c2_d);

            char a1p[32], a2p[32], rx1[16]{}, rx2[16]{};
            make_path(a1p, a1id[0], "data");
            make_path(a2p, a2id[0], "data");
            const int32_t a1_d = open_retry(ring, a1p, abi::kOpenRead);
            const int32_t a2_d = open_retry(ring, a2p, abi::kOpenRead);
            net_rd(a1_d, rx1, sizeof(rx1));
            net_rd(a2_d, rx2, sizeof(rx2));
            usr::close(ring, a1_d);
            usr::close(ring, a2_d);

            backlog_ok = (rx1[0] == 'C' && rx1[1] == '1' && rx2[0] == 'C' && rx2[1] == '2');

            make_path(a1p, a1id[0], "ctl");
            make_path(a2p, a2id[0], "ctl");
            const int32_t a1_c = open_retry(ring, a1p, abi::kOpenWrite);
            const int32_t a2_c = open_retry(ring, a2p, abi::kOpenWrite);
            net_wr(a1_c, "close");
            net_wr(a2_c, "close");
            usr::close(ring, a1_c);
            usr::close(ring, a2_c);
        }
    }
    if (l_cl >= 0) usr::close(ring, l_cl);
    if (c1_cl >= 0) usr::close(ring, c1_cl);
    if (c2_cl >= 0) usr::close(ring, c2_cl);

    sh_print(ring, cons_fd, shm_id, shm_buf,
             (rng_ok && dhcp_ok && backlog_ok)
                 ? "[sh] net2_rng OK (backlog=2 dhcp=OK urandom=OK)\n"
                 : "[sh] net2_rng FAIL\n");
}

[[gnu::noinline]] void run_libctest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "libctest";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 0u, 234));
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;
    sh_print(ring, cons_fd, shm_id, shm_buf,
             (rc == 0) ? "[sh] posix_libc OK (fork_pipe=OK malloc=OK snprintf=OK urandom=OK exit=0)\n"
                       : "[sh] posix_libc FAIL\n");
}

[[gnu::noinline]] int32_t spawn_file_elf_bg(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                            const char* path, const char* args,
                                            int32_t infile = -1, int32_t outfile = -1, size_t argv_bytes = 0) {
    abi::StatInfo st{};
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(path),
                                static_cast<uint32_t>(usr::cstr_len(path)), 0, 248);
    sq.aux[0] = reinterpret_cast<uintptr_t>(&st);
    const int32_t sr = ring_call_retry(ring, sq);
    if (sr != 0 || st.kind != 1 || st.size < 52 || st.size > 524288) return -1;
    const size_t total = static_cast<size_t>(st.size);
    const size_t map_len = (total + 4095u) & ~size_t(4095u);
    uint64_t mapped_va = 0;
    abi::Sqe msq = usr::make_sqe(abi::OpCode::kMap, 0, 0, static_cast<uint32_t>(map_len),
                                 abi::kProtRead | abi::kProtWrite, 247);
    msq.aux[0] = reinterpret_cast<uintptr_t>(&mapped_va);
    if (usr::ring_call(ring, msq) != 0 || mapped_va == 0) return -1;
    uint8_t* elf_buf = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(mapped_va));
    const int32_t rfd = open_retry(ring, path, abi::kOpenRead);
    if (rfd < 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, mapped_va, static_cast<uint32_t>(map_len), 0, 251));
        return -1;
    }
    size_t rtot = 0;
    while (rtot < total) {
        const size_t chunk = (total - rtot > 1536) ? 1536 : (total - rtot);
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd),
                                    0, static_cast<uint32_t>(chunk), 0, 249);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = 2560;
        rd.aux[1] = rtot;
        int32_t n = ring_call_retry(ring, rd);
        if (n <= 0) break;
        for (int32_t i = 0; i < n; ++i) elf_buf[rtot + static_cast<size_t>(i)] = static_cast<uint8_t>(shm_buf[2560 + i]);
        rtot += static_cast<size_t>(n);
    }
    usr::close(ring, rfd);
    if (rtot != total) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, mapped_va, static_cast<uint32_t>(map_len), 0, 251));
        return -1;
    }
    abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, 0,
                                reinterpret_cast<uintptr_t>(elf_buf),
                                static_cast<uint32_t>(rtot),
                                2u | abi::kSpawnElfBuf, 250);
    if (argv_bytes) sp.op_flags |= abi::kSpawnArgv;
    if (args != nullptr && (args[0] != '\0' || argv_bytes)) {
        sp.aux[0] = reinterpret_cast<uintptr_t>(args);
        sp.aux[1] = argv_bytes ? argv_bytes : usr::cstr_len(args);
    }
    if (infile >= 0 || outfile >= 0) {
        sp.aux[2] = (1ULL << 32) | (static_cast<uint64_t>(static_cast<uint16_t>(infile)) << 16) |
                    static_cast<uint16_t>(outfile);
    }
    const int32_t tid = usr::ring_call(ring, sp);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, mapped_va, static_cast<uint32_t>(map_len), 0, 251));
    return tid;
}

[[gnu::noinline]] int32_t exec_file_elf(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                        const char* path, const char* args,
                                        char* out_buf, size_t out_cap, const char* input) {
    int32_t p[2] = {-1, -1};
    const bool capture = (out_buf != nullptr && out_cap > 0);
    if (capture) {
        out_buf[0] = '\0';
        if (usr::pipe(ring, p) != 0) return -1;
    }
    int32_t in[2] = {-1, -1};
    if (input) {
        // Short command scripts fit in a single write before launching the reader.
        const uint32_t len = static_cast<uint32_t>(usr::cstr_len(input));
        if (usr::pipe(ring, in) != 0 ||
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(in[1]),
                                               reinterpret_cast<uintptr_t>(input), len, 0, 250)) != static_cast<int32_t>(len)) {
            if (in[0] >= 0) { usr::close(ring, in[0]); usr::close(ring, in[1]); }
            if (capture) { usr::close(ring, p[0]); usr::close(ring, p[1]); }
            return -1;
        }
        usr::close(ring, in[1]);
    }
    const int32_t tid = spawn_file_elf_bg(ring, shm_id, shm_buf, path, args, in[0], p[1]);
    if (input) usr::close(ring, in[0]);
    if (capture) usr::close(ring, p[1]);
    if (tid < 0) {
        if (capture) usr::close(ring, p[0]);
        return -1;
    }
    if (capture) {
        size_t got = 0;
        int again = 0;
        // Retain a bounded prefix, but drain through EOF so the child can finish writing.
        char discard[128];
        for (;;) {
            const size_t room = out_cap - 1 - got;
            const int32_t n = usr::read(ring, p[0], room ? out_buf + got : discard,
                                        room ? room : sizeof(discard));
            if (n == abi::kErrAgain) {
                if (++again >= 20000) break;
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 251));
                continue;
            }
            if (n <= 0) break;
            again = 0;
            if (room) got += static_cast<size_t>(n);
        }
        out_buf[got] = '\0';
        usr::close(ring, p[0]);
    }
    if (!capture) sh_set_fg_pid(ring, tid);
    const int32_t rc = wait_retry(ring, tid);
    if (!capture) sh_set_fg_pid(ring, 0);
    return rc;
}

[[gnu::noinline]] void run_ext2test(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    // 1. Start ext2-srv via /proc/svc service manager.
    const int32_t sfd = usr::p9_open(ring, "/proc/svc", abi::kOpenWrite);
    if (sfd >= 0) {
        static constexpr char kStart[] = "start ext2-srv";
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(sfd),
                                           reinterpret_cast<uintptr_t>(kStart), sizeof(kStart) - 1, 0, 235));
        usr::close(ring, sfd);
    }

    // 2. Read host-created /ext2/etc/hello.txt (from mke2fs -d or diskless TFTP ext2-net.img).
    int32_t hfd = abi::kErrNoEnt;
    for (int tries = 0; tries < 200 && hfd < 0; ++tries) {
        hfd = usr::p9_open(ring, "/ext2/etc/hello.txt", abi::kOpenRead);
        if (hfd < 0) {
            if (tries < 30) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 236));
            } else {
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 20u, 236));
            }
        }
    }
    bool host_ok = false;
    if (hfd >= 0) {
        shm_buf[2560] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(hfd), 0, 64, 0, 237);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = 2560;
        (void)ring_call_retry(ring, rd);
        usr::close(ring, hfd);
        host_ok = (shm_buf[2560] == 'h' && shm_buf[2571] == 'r' && shm_buf[2582] == 'e' && shm_buf[2585] == '2');
    }

    // 3. mkdir /ext2/work, write & read back /ext2/work/note.txt, stat it, create & unlink tmp.txt.
    static constexpr char kDir[]  = "/ext2/work";
    static constexpr char kNote[] = "/ext2/work/note.txt";
    static constexpr char kTmp[]  = "/ext2/work/tmp.txt";
    static constexpr char kBody[] = "written-by-krnl-ext2";
    int32_t mr = ring_call_retry(ring, usr::make_sqe(abi::OpCode::kMkdir, 0, reinterpret_cast<uintptr_t>(kDir),
                                                sizeof(kDir) - 1, 0, 237));
    const bool mkdir_ok = (mr == 0);

    bool wr_ok = false;
    const int32_t nfd = open_retry(ring, kNote, abi::kOpenWrite | abi::kOpenCreate);
    if (nfd >= 0) {
        for (size_t i = 0; i < sizeof(kBody) - 1; ++i) shm_buf[2560 + i] = kBody[i];
        abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(nfd),
                                    0, sizeof(kBody) - 1, 0, 238);
        wr.flags = abi::kSqeFlagShm;
        wr.aux[0] = shm_id;
        wr.offset = 2560;
        (void)ring_call_retry(ring, wr);
        usr::close(ring, nfd);

        const int32_t rfd = open_retry(ring, kNote, abi::kOpenRead);
        if (rfd >= 0) {
            shm_buf[2560] = '\0';
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd), 0, 64, 0, 239);
            rd.flags = abi::kSqeFlagShm;
            rd.aux[0] = shm_id;
            rd.offset = 2560;
            (void)ring_call_retry(ring, rd);
            usr::close(ring, rfd);
            wr_ok = (shm_buf[2560] == 'w' && shm_buf[2571] == 'k' && shm_buf[2576] == 'e' && shm_buf[2579] == '2');
        }
    }

    bool unlink_ok = false;
    const int32_t tfd = open_retry(ring, kTmp, abi::kOpenWrite | abi::kOpenCreate);
    if (tfd >= 0) {
        usr::close(ring, tfd);
        const int32_t ur = unlink_retry(ring, kTmp);
        const int32_t chk = open_retry(ring, kTmp, abi::kOpenRead);
        unlink_ok = (ur == 0 && chk == abi::kErrNoEnt);
    }

    // 4. Rename /ext2/work/note.txt -> /ext2/work/note2.txt and verify readback.
    static constexpr char kNote2[] = "/ext2/work/note2.txt";
    bool rename_ok = false;
    {
        abi::Sqe rn = usr::make_sqe(abi::OpCode::kRename, 0, reinterpret_cast<uintptr_t>(kNote),
                                    sizeof(kNote) - 1, 0, 240);
        rn.aux[0] = reinterpret_cast<uintptr_t>(kNote2);
        rn.aux[1] = sizeof(kNote2) - 1;
        int32_t rr = ring_call_retry(ring, rn);
        if (rr == 0 && open_retry(ring, kNote, abi::kOpenRead) == abi::kErrNoEnt) {
            const int32_t r2 = open_retry(ring, kNote2, abi::kOpenRead);
            if (r2 >= 0) {
                shm_buf[2560] = '\0';
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(r2), 0, 64, 0, 241);
                rd.flags = abi::kSqeFlagShm;
                rd.aux[0] = shm_id;
                rd.offset = 2560;
                (void)ring_call_retry(ring, rd);
                usr::close(ring, r2);
                rename_ok = (shm_buf[2560] == 'w' && shm_buf[2579] == '2');
            }
            // Verify O_TRUNC on /ext2/work/note2.txt: truncate 20B -> 8B ("trunc-ok").
            const int32_t tf = open_retry(ring, kNote2, abi::kOpenWrite | abi::kOpenTrunc);
            if (tf >= 0) {
                static constexpr char kTr[] = "trunc-ok";
                for (size_t i = 0; i < 8; ++i) shm_buf[2560 + i] = kTr[i];
                abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(tf), 0, 8, 0, 241);
                wr.flags = abi::kSqeFlagShm;
                wr.aux[0] = shm_id;
                wr.offset = 2560;
                (void)ring_call_retry(ring, wr);
                usr::close(ring, tf);
                const int32_t r3 = open_retry(ring, kNote2, abi::kOpenRead);
                if (r3 >= 0) {
                    shm_buf[2560] = '\0';
                    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(r3), 0, 64, 0, 241);
                    rd.flags = abi::kSqeFlagShm;
                    rd.aux[0] = shm_id;
                    rd.offset = 2560;
                    (void)ring_call_retry(ring, rd);
                    usr::close(ring, r3);
                    if (shm_buf[2560] != 't' || shm_buf[2567] != 'k' || shm_buf[2568] != '\0') rename_ok = false;
                } else {
                    rename_ok = false;
                }
            } else {
                rename_ok = false;
            }
        }
    }

    // 5. Copy >12 KiB ELF (/boot/hello -> /ext2/bin/hello) using single-indirect blocks and execute it!
    static constexpr char kBinDir[]   = "/ext2/bin";
    static constexpr char kBinHello[] = "/ext2/bin/hello";
    {
        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kMkdir, 0,
                                                    reinterpret_cast<uintptr_t>(kBinDir),
                                                    sizeof(kBinDir) - 1, 0, 242));
    }
    size_t total = 0;
    bool cp_ok = false;
    {
        const int32_t sfd = open_retry(ring, "/boot/hello", abi::kOpenRead);
        const int32_t dfd = open_retry(ring, kBinHello, abi::kOpenWrite | abi::kOpenCreate);
        if (sfd >= 0 && dfd >= 0) {
            cp_ok = true;
            while (total < 65536) {
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(sfd),
                                            reinterpret_cast<uintptr_t>(shm_buf + 2560),
                                            1536, 0, 243);
                rd.aux[1] = total;
                const int32_t n = usr::ring_call(ring, rd);
                if (n <= 0) break;
                abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dfd),
                                            0, static_cast<uint32_t>(n), 0, 244);
                wr.flags = abi::kSqeFlagShm;
                wr.aux[0] = shm_id;
                wr.offset = 2560;
                wr.aux[1] = total;
                int32_t r = ring_call_retry(ring, wr);
                if (r < 0) { cp_ok = false; break; }
                abi::StatInfo dst_st{};
                abi::Sqe sq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(kBinHello),
                                            sizeof(kBinHello) - 1, 0, 244);
                sq.aux[0] = reinterpret_cast<uintptr_t>(&dst_st);
                (void)ring_call_retry(ring, sq);
                total += static_cast<size_t>(n);
            }
        }
        if (sfd >= 0) usr::close(ring, sfd);
        if (dfd >= 0) usr::close(ring, dfd);
    }
    int32_t exec_rc = -1;
    if (cp_ok && total > 12288) {
        uint8_t* elf_buf = static_cast<uint8_t*>(usr::malloc(total));
        const int32_t rfd = elf_buf ? open_retry(ring, kBinHello, abi::kOpenRead) : -1;
        size_t rtot = 0;
        if (rfd >= 0) {
            while (rtot < total) {
                const size_t chunk = (total - rtot > 1536) ? 1536 : (total - rtot);
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd),
                                            0, static_cast<uint32_t>(chunk), 0, 245);
                rd.flags = abi::kSqeFlagShm;
                rd.aux[0] = shm_id;
                rd.offset = 2560;
                rd.aux[1] = rtot;
                int32_t n = ring_call_retry(ring, rd);
                if (n <= 0) break;
                for (int32_t i = 0; i < n; ++i) elf_buf[rtot + static_cast<size_t>(i)] = static_cast<uint8_t>(shm_buf[2560 + i]);
                rtot += static_cast<size_t>(n);
            }
            usr::close(ring, rfd);
        }
        if (rtot == total) {
            const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                   reinterpret_cast<uintptr_t>(elf_buf),
                                                                   static_cast<uint32_t>(rtot),
                                                                   2u | abi::kSpawnElfBuf, 246));
            if (tid >= 0) exec_rc = wait_retry(ring, tid);
        }
        if (elf_buf) usr::free(elf_buf);
    }

    // 6. Verify MBR partition device /dev/blk0p2 (when real VirtIO disk is present).
    bool mbr_ok = true;
    bool bin_ok = true;
    {
        const int32_t p2 = usr::p9_open(ring, "/dev/blk0p2", abi::kOpenRead);
        if (p2 >= 0) {
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(p2), 0, 512, 0, 247);
            rd.flags = abi::kSqeFlagShm;
            rd.aux[0] = shm_id;
            rd.offset = 2560;
            rd.aux[1] = 1024u; // ext2 superblock at byte offset 1024 (sector 2) inside partition
            int32_t pn = ring_call_retry(ring, rd);
            usr::close(ring, p2);
            // Verify ext2 magic 0xEF53 at offset 56 of superblock.
            mbr_ok = (pn >= 0 &&
                      static_cast<uint8_t>(shm_buf[2560 + 56]) == 0x53u &&
                      static_cast<uint8_t>(shm_buf[2560 + 57]) == 0xEFu);

            // 7. Execute disk-backed POSIX libc utilities from /ext2/bin/{cat,ls,lspci}.
            char cap[256]{};
            const int32_t cat_rc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cat",
                                                 "/ext2/bin/cat /ext2/etc/hostname", cap, sizeof(cap));
            const bool cat_ok = (cat_rc == 0 && cap[0] == 'k' && cap[1] == 'r' && cap[2] == 'n' && cap[3] == 'l');

            static char lscap[1024];
            const int32_t ls_rc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/ls",
                                                "/ext2/bin/ls /ext2/bin", lscap, sizeof(lscap));
            auto has_sub = [](const char* h, const char* n) -> bool {
                const size_t nl = usr::cstr_len(n);
                for (size_t i = 0; h[i] != '\0'; ++i) {
                    size_t j = 0;
                    while (j < nl && h[i + j] == n[j]) ++j;
                    if (j == nl) return true;
                }
                return false;
            };
            const bool ls_ok = (ls_rc == 0 && has_sub(lscap, "cat") && has_sub(lscap, "ls") && has_sub(lscap, "lspci"));

            char pcicap[256]{};
            const int32_t pci_rc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/lspci",
                                                 "/ext2/bin/lspci", pcicap, sizeof(pcicap));
            const bool pci_ok = (pci_rc == 0 && pcicap[0] != '\0');

            // 8. Fetch /etc/hello.txt from the disk-backed httpd and check the port in /ext2/etc/rc.
            bool srv_ok = false;
            const int32_t hpid = spawn_file_elf_bg(ring, shm_id, shm_buf, "/ext2/bin/httpd",
                                                   "/ext2/bin/httpd 8082 --once");
            if (hpid > 0) {
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 30, 252));
                char httpcap[256]{};
                const int32_t get_rc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/httpget",
                                                     "/ext2/bin/httpget 127.0.0.1 8082 /etc/hello.txt",
                                                     httpcap, sizeof(httpcap));
                const int32_t hrc = wait_retry(ring, hpid);
                char rccap[128]{};
                const int32_t rc_rc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cat",
                                                    "/ext2/bin/cat /ext2/etc/rc", rccap, sizeof(rccap));
                srv_ok = (get_rc == 0 && hrc == 0 && rc_rc == 0 &&
                          has_sub(httpcap, "HTTP/1.0 200 OK") && has_sub(httpcap, "Content-Length: 27\r\n") &&
                          has_sub(httpcap, "hello from real Linux ext2!") &&
                          has_sub(rccap, "httpd_port=8082"));
            }
            // 9. Disk-backed POSIX /ext2/bin/ed interactive/scripted line editor on /ext2.
            char edcap[128]{};
            const int32_t ed_rc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/ed",
                                                "/ext2/bin/ed -s", edcap, sizeof(edcap),
                                                "a\nalpha\nbeta\n.\n2c\nkrnl\n.\n1,2p\nw /ext2/edtest.txt\nq\n");
            char ed2cap[128]{};
            const int32_t ed2_rc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/ed",
                                                 "/ext2/bin/ed -s /ext2/edtest.txt", ed2cap, sizeof(ed2cap),
                                                 "1c\nhello\n.\n1,2p\nw\nq\n");
            char edcat[128]{};
            const int32_t edcat_rc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cat",
                                                   "/ext2/bin/cat /ext2/edtest.txt",
                                                   edcat, sizeof(edcat));
            static constexpr char kEdTest[] = "/ext2/edtest.txt";
            (void)unlink_retry(ring, kEdTest);
            const bool ed_ok = (ed_rc == 0 && ed2_rc == 0 && edcat_rc == 0 &&
                                has_sub(edcap, "alpha\nkrnl\n") &&
                                has_sub(ed2cap, "hello\nkrnl\n") &&
                                has_sub(edcat, "hello\nkrnl\n"));

            // 10. Disk-backed POSIX /ext2/bin/fetch HTTP download directly to /ext2/fetched.txt.
            bool fetch_ok = false;
            const int32_t fpid = spawn_file_elf_bg(ring, shm_id, shm_buf, "/ext2/bin/httpd",
                                                   "/ext2/bin/httpd 8083 --once");
            if (fpid > 0) {
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 30, 253));
                char fcap[128]{};
                const int32_t frc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/fetch",
                                                  "/ext2/bin/fetch http://localhost:8083/etc/hello.txt -o /ext2/fetched.txt",
                                                  fcap, sizeof(fcap));
                const int32_t hrc2 = wait_retry(ring, fpid);
                char fcat[128]{};
                const int32_t fcat_rc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cat",
                                                      "/ext2/bin/cat /ext2/fetched.txt",
                                                      fcat, sizeof(fcat));
                static constexpr char kFetched[] = "/ext2/fetched.txt";
                (void)unlink_retry(ring, kFetched);
                fetch_ok = (frc == 0 && hrc2 == 0 && fcat_rc == 0 &&
                            has_sub(fcap, "fetch: 27 bytes -> /ext2/fetched.txt") &&
                            has_sub(fcat, "hello from real Linux ext2!"));
            }

            // 11. Exercise ext2 double-indirect block (i_block[13]) at offset 272 KiB (lbn=272), read back, unlink.
            bool dind_ok = false;
            {
                static constexpr char kBigPath[] = "/ext2/dind.bin";
                static constexpr char kMagic[] = "DIND-OK!";
                int32_t dfd = open_retry(ring, kBigPath, abi::kOpenWrite | abi::kOpenCreate | abi::kOpenTrunc);
                if (dfd >= 0) {
                    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dfd),
                                                reinterpret_cast<uintptr_t>(kMagic), sizeof(kMagic) - 1, 0, 254);
                    wr.aux[1] = 272u * 1024u; // Logical block 272 -> i_block[13] double-indirect
                    int32_t wn = ring_call_retry(ring, wr);
                    usr::close(ring, dfd);
                    int32_t rfd = open_retry(ring, kBigPath, abi::kOpenRead);
                    if (rfd >= 0) {
                        shm_buf[2560] = '\0';
                        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd), 0,
                                                    static_cast<uint32_t>(sizeof(kMagic) - 1), 0, 255);
                        rd.flags = abi::kSqeFlagShm;
                        rd.aux[0] = shm_id;
                        rd.offset = 2560;
                        rd.aux[1] = 272u * 1024u;
                        int32_t rn = ring_call_retry(ring, rd);
                        usr::close(ring, rfd);
                        dind_ok = (wn == static_cast<int32_t>(sizeof(kMagic) - 1) &&
                                   rn == static_cast<int32_t>(sizeof(kMagic) - 1) &&
                                   shm_buf[2560] == 'D' && shm_buf[2561] == 'I' &&
                                   shm_buf[2562] == 'N' && shm_buf[2563] == 'D' &&
                                   shm_buf[2567] == '!');
                    }
                    (void)unlink_retry(ring, kBigPath);
                }
            }

            // 12. External /ext2/bin/* stdout redirection ("lspci > /ext2/pci.txt") + pipeline ("ls /ext2/bin | grep fetch").
            bool redir_ok = false;
            {
                run_cmd_chain(ring, cons_fd, 0, shm_id, shm_buf, "lspci > /ext2/pci.txt");
                char pcat[128]{};
                const int32_t pc_rc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cat",
                                                    "/ext2/bin/cat /ext2/pci.txt", pcat, sizeof(pcat));
                static constexpr char kPciTmp[] = "/ext2/pci.txt";
                (void)unlink_retry(ring, kPciTmp);

                run_cmd_chain(ring, cons_fd, 0, shm_id, shm_buf, "ls /ext2/bin | grep fetch > /ext2/pipe.txt");
                char pipecat[128]{};
                const int32_t pp_rc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cat",
                                                    "/ext2/bin/cat /ext2/pipe.txt", pipecat, sizeof(pipecat));
                static constexpr char kPipeTmp[] = "/ext2/pipe.txt";
                (void)unlink_retry(ring, kPipeTmp);
                bool has_fetch = false;
                for (size_t i = 0; pipecat[i] != '\0'; ++i) {
                    if (pipecat[i] == 'f' && pipecat[i + 1] == 'e' && pipecat[i + 2] == 't' &&
                        pipecat[i + 3] == 'c' && pipecat[i + 4] == 'h') {
                        has_fetch = true;
                        break;
                    }
                }
                redir_ok = (pc_rc == 0 && pcat[0] != '\0' && pp_rc == 0 && has_fetch);
            }

            // 13. POSIX /ext2/bin/* coreutils E2E: mkdir, cp, mv, grep, wc, rm.
            bool cu_ok = false;
            {
                const int32_t r1 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/mkdir", "/ext2/bin/mkdir /ext2/cu", nullptr, 0);
                const int32_t r2 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cp", "/ext2/bin/cp /ext2/etc/hello.txt /ext2/cu/a", nullptr, 0);
                const int32_t r3 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/mv", "/ext2/bin/mv /ext2/cu/a /ext2/cu/b", nullptr, 0);
                char gout[64]{}, wout[64]{};
                const int32_t r4 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/grep", "/ext2/bin/grep ext2 /ext2/cu/b", gout, sizeof(gout));
                const int32_t r5 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/wc", "/ext2/bin/wc /ext2/cu/b", wout, sizeof(wout));
                const int32_t r6 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/rm", "/ext2/bin/rm /ext2/cu/b", nullptr, 0);
                static constexpr char kCuDir[] = "/ext2/cu";
                (void)unlink_retry(ring, kCuDir);
                cu_ok = (r1 == 0 && r2 == 0 && r3 == 0 && r4 == 0 && r5 == 0 && r6 == 0 &&
                         gout[0] != '\0' && cmd_eq(wout, " 0  5 27 /ext2/cu/b\n"));
            }

            // 14. ext2-srv symlinks, chmod permissions, stat, and fsync via POSIX /ext2/bin/{ln,chmod,stat,sync}.
            bool ext2_meta_ok = false;
            {
                bool sym_ok = false;
                if (exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/ln",
                                  "/ext2/bin/ln -s /ext2/etc/hello.txt /ext2/link.txt", nullptr, 0) == 0) {
                    char lcat[64]{}, lstat[64]{};
                    const int32_t lrc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cat",
                                                      "/ext2/bin/cat /ext2/link.txt", lcat, sizeof(lcat));
                    const int32_t src = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/stat",
                                                      "/ext2/bin/stat -L -c %F /ext2/link.txt", lstat, sizeof(lstat));
                    sym_ok = (lrc == 0 && src == 0 &&
                              starts_with(lcat, "hello from real Linux ext2!") &&
                              str_contains(lstat, "regular file"));
                    static constexpr char kLnk[] = "/ext2/link.txt";
                    (void)unlink_retry(ring, kLnk);
                }
                bool perm_ok = false;
                write_path(ring, shm_id, shm_buf, "/ext2/perm.txt", "ro-test", false);
                if (exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/chmod",
                                  "/ext2/bin/chmod 0444 /ext2/perm.txt", nullptr, 0) == 0) {
                    int32_t wdeny = open_retry(ring, "/ext2/perm.txt", abi::kOpenWrite);
                    if (wdeny >= 0) usr::close(ring, wdeny);
                    const bool restored = (exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/chmod",
                                                         "/ext2/bin/chmod 0644 /ext2/perm.txt", nullptr, 0) == 0);
                    int32_t wok = open_retry(ring, "/ext2/perm.txt", abi::kOpenWrite);
                    if (wok >= 0) usr::close(ring, wok);
                    perm_ok = (wdeny == abi::kErrPerm && restored && wok >= 0);
                }
                static constexpr char kPerm[] = "/ext2/perm.txt";
                (void)unlink_retry(ring, kPerm);
                const bool sync_ok = (exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/sync",
                                                    "/ext2/bin/sync", nullptr, 0) == 0);
                char df_out[192]{};
                const bool df_ok = (exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/df",
                                                  "/ext2/bin/df /ext2", df_out, sizeof(df_out)) == 0 &&
                                    str_contains(df_out, "1K-blocks") && str_contains(df_out, "% /ext2") &&
                                    exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/df",
                                                  "/ext2/bin/df -i /ext2", df_out, sizeof(df_out)) == 0 &&
                                    str_contains(df_out, "Inodes") && str_contains(df_out, "% /ext2"));
                char if_out[128]{}, pg_out[128]{};
                const bool net_tools_ok = (exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/ifconfig",
                                                         "/ext2/bin/ifconfig", if_out, sizeof(if_out)) == 0 &&
                                           str_contains(if_out, "ip=") &&
                                           exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/ping",
                                                         "/ext2/bin/ping gateway", pg_out, sizeof(pg_out)) == 0 &&
                                           str_contains(pg_out, "10.0.2.2 icmp_echo_reply"));
                bool sort_ok = false;
                {
                    write_path(ring, shm_id, shm_buf, "/ext2/s.txt", "c\na\nb\na\n", false);
                    run_cmd_chain(ring, cons_fd, 0, shm_id, shm_buf, "cat /ext2/s.txt | sort | uniq > /ext2/su.txt");
                    char su[32]{};
                    const int32_t surc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cat",
                                                       "/ext2/bin/cat /ext2/su.txt", su, sizeof(su));
                    static constexpr char kSTmp[] = "/ext2/s.txt";
                    static constexpr char kSuTmp[] = "/ext2/su.txt";
                    (void)unlink_retry(ring, kSTmp);
                    (void)unlink_retry(ring, kSuTmp);
                    sort_ok = (surc == 0 && cmd_eq(su, "a\nb\nc\n"));
                }
                bool sig_job_ok = false;
                {
                    char ps_out[128]{};
                    const bool ps_ok = (exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/ps",
                                                      "/ext2/bin/ps -p 0 -o comm --no-headers",
                                                      ps_out, sizeof(ps_out)) == 0 &&
                                        cmd_eq(ps_out, "init\n"));
                    static constexpr char kHMod[] = "hello";
                    const int32_t jpid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                            reinterpret_cast<uintptr_t>(kHMod),
                                                                            sizeof(kHMod) - 1, 6u, 257));
                    bool stop_ok = false, cont_ok = false;
                    if (jpid > 0) {
                        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSignal, static_cast<uint32_t>(jpid),
                                                           0, 0, abi::kSigTstp, 258));
                        char spath[32]{};
                        size_t sp = usr::append_str(spath, 0, "/proc/");
                        sp = usr::append_uint(spath, sp, static_cast<uint64_t>(jpid));
                        sp = usr::append_str(spath, sp, "/status");
                        spath[sp] = '\0';
                        const int32_t sfd = usr::p9_open(ring, spath, abi::kOpenRead);
                        if (sfd >= 0) {
                            char sbuf[96]{};
                            const int32_t sn = usr::p9_read(ring, sfd, sbuf, sizeof(sbuf) - 1);
                            usr::close(ring, sfd);
                            if (sn > 0) { sbuf[sn] = '\0'; stop_ok = str_contains(sbuf, "state=T"); }
                        }
                        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSignal, static_cast<uint32_t>(jpid),
                                                           0, 0, abi::kSigCont, 259));
                        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSignal, static_cast<uint32_t>(jpid),
                                                           0, 0, abi::kSigTerm, 260));
                        cont_ok = (wait_retry(ring, jpid) == static_cast<int32_t>(128 + abi::kSigTerm));
                    }
                    sig_job_ok = (ps_ok && stop_ok && cont_ok);
                }
                // Sparse triple-indirect block (i_block[14]) E2E check: lbn = 12 + 256 + 65536 + 1 = 65805.
                bool tind_ok = false;
                {
                    static constexpr char kTindPath[] = "/ext2/tind.bin";
                    static constexpr char kTMagic[] = "TIND-OK!";
                    int32_t tfd = open_retry(ring, kTindPath, abi::kOpenWrite | abi::kOpenCreate | abi::kOpenTrunc);
                    if (tfd >= 0) {
                        const uint64_t toff = 65805ULL * 1024ULL;
                        abi::Sqe tw = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(tfd),
                                                    reinterpret_cast<uintptr_t>(kTMagic), sizeof(kTMagic) - 1, 0, 254);
                        tw.aux[1] = toff;
                        int32_t wn = ring_call_retry(ring, tw);
                        usr::close(ring, tfd);
                        int32_t rfd = open_retry(ring, kTindPath, abi::kOpenRead);
                        if (rfd >= 0) {
                            shm_buf[2560] = '\0';
                            abi::Sqe tr = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd), 0,
                                                        static_cast<uint32_t>(sizeof(kTMagic) - 1), 0, 255);
                            tr.flags = abi::kSqeFlagShm;
                            tr.aux[0] = shm_id;
                            tr.offset = 2560;
                            tr.aux[1] = toff;
                            int32_t rn = ring_call_retry(ring, tr);
                            usr::close(ring, rfd);
                            tind_ok = (wn == 8 && rn == 8 &&
                                       shm_buf[2560] == 'T' && shm_buf[2561] == 'I' &&
                                       shm_buf[2562] == 'N' && shm_buf[2567] == '!');
                        }
                        (void)unlink_retry(ring, kTindPath);
                    }
                }
                // /ext2/bin/{touch,date,uname} + ext2 RTC timestamp E2E check.
                bool tdu_ok = false;
                {
                    char dout[64]{}, uout[64]{};
                    const int32_t trc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/touch",
                                                      "/ext2/bin/touch /ext2/touched.txt", nullptr, 0);
                    const int32_t drc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/date",
                                                      "/ext2/bin/date +epoch=%s", dout, sizeof(dout));
                    const int32_t urc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/uname",
                                                      "/ext2/bin/uname -srm", uout, sizeof(uout));
                    static constexpr char kTouchPath[] = "/ext2/touched.txt";
                    (void)unlink_retry(ring, kTouchPath);
                    tdu_ok = (trc == 0 && drc == 0 && urc == 0 &&
                              starts_with(dout, "epoch=") && starts_with(uout, "krnl 0.16 "));
                }
                // /ext2/bin/{dmesg,top,free} + /dev/acpi E2E check.
                bool diag_ok = false;
                {
                    char dm[64]{}, tp[64]{}, fr[64]{}, ac[128]{};
                    const int32_t dmr = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/dmesg",
                                                      "/ext2/bin/dmesg", dm, sizeof(dm));
                    const int32_t tpr = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/top",
                                                      "/ext2/bin/top -b -n 1", tp, sizeof(tp));
                    const int32_t frr = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/free",
                                                      "/ext2/bin/free", fr, sizeof(fr));
                    bool acpi_ok = false;
                    const int32_t afd = usr::p9_open(ring, "/dev/acpi", abi::kOpenRead);
                    if (afd >= 0) {
                        const int32_t an = usr::p9_read(ring, afd, ac, sizeof(ac) - 1);
                        usr::close(ring, afd);
                        if (an > 0) {
                            ac[an] = '\0';
                            acpi_ok = starts_with(ac, "acpi=");
                            if (starts_with(ac, "acpi=ok")) {
                                sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] ");
                                sh_print(ring, cons_fd, shm_id, shm_buf, ac);
                            }
                        }
                    }
                    bool vdev_ok = false;
                    {
                        const int32_t nfd = usr::p9_open(ring, "/dev/null", abi::kOpenRead | abi::kOpenWrite);
                        const int32_t zfd = usr::p9_open(ring, "/dev/zero", abi::kOpenRead);
                        const int32_t ufd = usr::p9_open(ring, "/proc/uptime", abi::kOpenRead);
                        const int32_t cfd2 = usr::p9_open(ring, "/proc/cpuinfo", abi::kOpenRead);
                        bool n_ok = false, z_ok = false, u_ok = false, c_ok = false;
                        if (nfd >= 0) {
                            static constexpr char kD[] = "discard";
                            const int32_t w = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(nfd),
                                                                                 reinterpret_cast<uintptr_t>(kD), sizeof(kD) - 1, 0, 268));
                            char nb[8]{};
                            const int32_t r = usr::p9_read(ring, nfd, nb, sizeof(nb));
                            usr::close(ring, nfd);
                            n_ok = (w == static_cast<int32_t>(sizeof(kD) - 1) && r == 0);
                        }
                        if (zfd >= 0) {
                            char zb[16];
                            for (size_t k = 0; k < sizeof(zb); ++k) zb[k] = 'X';
                            const int32_t r = usr::p9_read(ring, zfd, zb, sizeof(zb));
                            usr::close(ring, zfd);
                            z_ok = (r == 16 && zb[0] == 0 && zb[15] == 0);
                        }
                        if (ufd >= 0) {
                            char ub[64]{};
                            const int32_t r = usr::p9_read(ring, ufd, ub, sizeof(ub) - 1);
                            usr::close(ring, ufd);
                            u_ok = (r > 0 && starts_with(ub, "uptime_s="));
                        }
                        if (cfd2 >= 0) {
                            char cb[96]{};
                            const int32_t r = usr::p9_read(ring, cfd2, cb, sizeof(cb) - 1);
                            usr::close(ring, cfd2);
                            c_ok = (r > 0 && starts_with(cb, "arch="));
                        }
                        vdev_ok = (n_ok && z_ok && u_ok && c_ok);
                    }
                    diag_ok = (dmr == 0 && tpr == 0 && frr == 0 && acpi_ok && vdev_ok &&
                               dm[0] != '\0' && tp[0] != '\0' && fr[0] != '\0');
                }
                // Hard link (i_links_count refcounting) + ext2 stat metadata (mode/nlink/mtime) E2E check.
                bool hlink_ok = false;
                {
                    char hs[96]{}, hc[64]{}, hs2[96]{};
                    const int32_t lrc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/ln",
                                                      "/ext2/bin/ln /ext2/etc/hello.txt /ext2/hl.txt", nullptr, 0);
                    const int32_t src1 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/stat",
                                                       "/ext2/bin/stat -c nlink=%h,mtime=%Y /ext2/hl.txt", hs, sizeof(hs));
                    const int32_t crc = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cat",
                                                      "/ext2/bin/cat /ext2/hl.txt", hc, sizeof(hc));
                    static constexpr char kHlPath[] = "/ext2/hl.txt";
                    (void)unlink_retry(ring, kHlPath);
                    const int32_t src2 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/stat",
                                                       "/ext2/bin/stat -c nlink=%h /ext2/etc/hello.txt", hs2, sizeof(hs2));
                    hlink_ok = (lrc == 0 && src1 == 0 && crc == 0 && src2 == 0 &&
                                str_contains(hs, "nlink=2") && str_contains(hs, "mtime=") &&
                                starts_with(hc, "hello from real Linux ext2!") &&
                                str_contains(hs2, "nlink=1"));
                }
                // /ext2/bin/{tar,hexdump,env} round-trip USTAR archive E2E check.
                bool tar_ok = false;
                {
                    char tout[64]{}, xcat[64]{}, hout[192]{}, eout[96]{};
                    const int32_t c1 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/tar",
                                                     "/ext2/bin/tar -cf /ext2/a.tar -C /ext2/etc hello.txt", nullptr, 0);
                    const int32_t c2 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/tar",
                                                     "/ext2/bin/tar -tf /ext2/a.tar", tout, sizeof(tout));
                    const int32_t c3 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/mkdir",
                                                     "/ext2/bin/mkdir /ext2/tdir", nullptr, 0);
                    const int32_t c4 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/tar",
                                                     "/ext2/bin/tar -xf /ext2/a.tar -C /ext2/tdir", nullptr, 0);
                    const int32_t c5 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cat",
                                                     "/ext2/bin/cat /ext2/tdir/hello.txt", xcat, sizeof(xcat));
                    const int32_t c6 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/hexdump",
                                                     "/ext2/bin/hexdump -C /ext2/etc/hello.txt", hout, sizeof(hout));
                    const int32_t c7 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/env",
                                                     "/ext2/bin/env", eout, sizeof(eout));
                    static constexpr char kTarArc[] = "/ext2/a.tar";
                    static constexpr char kTarOut[] = "/ext2/tdir/hello.txt";
                    static constexpr char kTarDir[] = "/ext2/tdir";
                    (void)unlink_retry(ring, kTarOut);
                    (void)unlink_retry(ring, kTarDir);
                    (void)unlink_retry(ring, kTarArc);
                    tar_ok = (c1 == 0 && c2 == 0 && c3 == 0 && c4 == 0 && c5 == 0 && c6 == 0 && c7 == 0 &&
                              cmd_eq(tout, "hello.txt\n") &&
                              starts_with(xcat, "hello from real Linux ext2!") &&
                              starts_with(hout, "00000000  68 65 6c 6c 6f") &&
                              str_contains(eout, "PATH="));
                }
                // /ext2/bin/{find,tree,du} (<dirent.h> DT_DIR/DT_REG recursive walk) E2E check.
                bool dirent_ok = false;
                {
                    char fout[128]{}, tout2[128]{}, duout[64]{};
                    const int32_t fr = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/find",
                                                     "/ext2/bin/find /ext2/etc -name *.txt", fout, sizeof(fout));
                    const int32_t tr = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/tree",
                                                     "/ext2/bin/tree --ascii /ext2/etc", tout2, sizeof(tout2));
                    const int32_t dr = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/du",
                                                     "/ext2/bin/du /ext2/etc", duout, sizeof(duout));
                    dirent_ok = (fr == 0 && tr == 0 && dr == 0 &&
                                 str_contains(fout, "/ext2/etc/hello.txt") &&
                                 str_contains(tout2, "|-- hello.txt") &&
                                 str_contains(duout, "\t/ext2/etc"));
                }
                // /ext2/bin/{cut,tr,tee,sleep,echo,true,false} POSIX text/pipeline utilities E2E check.
                bool text_ok = false;
                {
                    char cout[64]{}, eout2[64]{};
                    const int32_t r_cut = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/cut",
                                                        "/ext2/bin/cut -d f -f 2 /ext2/etc/hello.txt", cout, sizeof(cout));
                    const int32_t r_echo = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/echo",
                                                         "/ext2/bin/echo -n hi-echo", eout2, sizeof(eout2));
                    const int32_t r_slp = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/sleep",
                                                        "/ext2/bin/sleep 0.01", nullptr, 0);
                    const int32_t r_tr  = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/true",
                                                        "/ext2/bin/true", nullptr, 0);
                    const int32_t r_fa  = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/false",
                                                        "/ext2/bin/false", nullptr, 0);
                    // Verify /ext2/bin/tr and /ext2/bin/tee exist on ext2.
                    const int32_t f_tr = open_retry(ring, "/ext2/bin/tr", abi::kOpenRead);
                    const int32_t f_tee = open_retry(ring, "/ext2/bin/tee", abi::kOpenRead);
                    const bool bins_present = (f_tr >= 0 && f_tee >= 0);
                    if (f_tr >= 0) usr::close(ring, f_tr);
                    if (f_tee >= 0) usr::close(ring, f_tee);
                    text_ok = (r_cut == 0 && r_echo == 0 && r_slp == 0 && r_tr == 0 && r_fa == 1 &&
                               bins_present && starts_with(cout, "rom real") && starts_with(eout2, "hi-echo"));
                }
                // ext2 rmdir ENOTEMPTY + cross-dir directory rename (.. & parent nlink update) E2E check.
                bool rmdir_ok = false;
                {
                    static constexpr char kD1[] = "/ext2/rd1";
                    static constexpr char kD1s[] = "/ext2/rd1/sub";
                    static constexpr char kD2[] = "/ext2/rd2";
                    static constexpr char kD2s[] = "/ext2/rd2/sub";
                    auto mk_sync = [&](const char* p, size_t n) {
                        int32_t r = ring_call_retry(ring, usr::make_sqe(abi::OpCode::kMkdir, 0,
                                                                   reinterpret_cast<uintptr_t>(p),
                                                                   static_cast<uint32_t>(n), 0, 269));
                        return r == 0;
                    };
                    bool m1 = mk_sync(kD1, sizeof(kD1) - 1) && mk_sync(kD1s, sizeof(kD1s) - 1) && mk_sync(kD2, sizeof(kD2) - 1);
                    // Non-empty rmdir must fail!
                    const int32_t r_nonempty = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/rmdir",
                                                             "/ext2/bin/rmdir /ext2/rd1", nullptr, 0);
                    // Cross-directory directory rename (/ext2/rd1/sub -> /ext2/rd2/sub).
                    abi::Sqe rsq = usr::make_sqe(abi::OpCode::kRename, 0, reinterpret_cast<uintptr_t>(kD1s),
                                                 sizeof(kD1s) - 1, 0, 270);
                    rsq.aux[0] = reinterpret_cast<uintptr_t>(kD2s);
                    rsq.aux[1] = sizeof(kD2s) - 1;
                    int32_t rn = ring_call_retry(ring, rsq);
                    // Now /ext2/rd1 is empty -> rmdir succeeds; then remove /ext2/rd2/sub and /ext2/rd2.
                    const int32_t r_e1 = exec_file_elf(ring, shm_id, shm_buf, "/ext2/bin/rmdir",
                                                       "/ext2/bin/rmdir /ext2/rd1", nullptr, 0);
                    int32_t u1 = unlink_retry(ring, kD2s);
                    int32_t u2 = unlink_retry(ring, kD2);
                    rmdir_ok = (m1 && r_nonempty != 0 && rn == 0 && r_e1 == 0 && u1 == 0 && u2 == 0);
                }
                ext2_meta_ok = (sym_ok && perm_ok && sync_ok && df_ok && net_tools_ok && sort_ok && sig_job_ok && tind_ok && tdu_ok && diag_ok && hlink_ok && tar_ok && dirent_ok && text_ok && rmdir_ok);
            }

            bin_ok = (cat_ok && ls_ok && pci_ok && srv_ok && ed_ok && fetch_ok && dind_ok && redir_ok && cu_ok && ext2_meta_ok);
        }
    }

    {
        const int32_t pfd = open_retry(ring, "/ext2/etc/pxe.txt", abi::kOpenRead);
        if (pfd >= 0) {
            shm_buf[2560] = '\0';
            abi::Sqe prd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(pfd), 0, 32, 0, 261);
            prd.flags = abi::kSqeFlagShm;
            prd.aux[0] = shm_id;
            prd.offset = 2560;
            int32_t pn = ring_call_retry(ring, prd);
            usr::close(ring, pfd);
            if (pn >= 0 && starts_with(shm_buf + 2560, "tftp-diskless-ok")) {
                sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] pxe_tftp OK (diskless_ext2=OK)\n");
            }
        }
    }
    if (host_ok && mkdir_ok && wr_ok && unlink_ok && rename_ok && exec_rc == 0 && mbr_ok && bin_ok) {
        sh_print(ring, cons_fd, shm_id, shm_buf,
                 "[sh] ext2_rw OK (host_read=OK mkdir=OK write_read=OK unlink=OK rename=OK indirect_exec=0 mbr=OK bin_exec=OK)\n");
    } else {
        char fb[128];
        size_t fp = 0;
        fp = usr::append_str(fb, fp, "[sh] ext2_rw FAIL (h=");
        fp = usr::append_uint(fb, fp, host_ok ? 1 : 0);
        fp = usr::append_str(fb, fp, " m=");
        fp = usr::append_uint(fb, fp, mkdir_ok ? 1 : 0);
        fp = usr::append_str(fb, fp, " w=");
        fp = usr::append_uint(fb, fp, wr_ok ? 1 : 0);
        fp = usr::append_str(fb, fp, " u=");
        fp = usr::append_uint(fb, fp, unlink_ok ? 1 : 0);
        fp = usr::append_str(fb, fp, " r=");
        fp = usr::append_uint(fb, fp, rename_ok ? 1 : 0);
        fp = usr::append_str(fb, fp, " e=");
        fp = usr::append_uint(fb, fp, exec_rc == 0 ? 1 : 0);
        fp = usr::append_str(fb, fp, " p=");
        fp = usr::append_uint(fb, fp, mbr_ok ? 1 : 0);
        fp = usr::append_str(fb, fp, " b=");
        fp = usr::append_uint(fb, fp, bin_ok ? 1 : 0);
        fp = usr::append_str(fb, fp, ")\n");
        fb[fp] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, fb);
    }
}

[[gnu::noinline]] uint64_t read_time_us(abi::IoRing& ring) {
    const int32_t fd = usr::p9_open(ring, "/dev/time", abi::kOpenRead);
    if (fd < 0) return 0;
    char buf[96]{};
    const int32_t n = usr::p9_read(ring, fd, buf, sizeof(buf) - 1);
    usr::close(ring, fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    for (int32_t i = 0; i + 3 < n; ++i) {
        if (buf[i] == 'u' && buf[i + 1] == 's' && buf[i + 2] == '=') {
            uint64_t v = 0;
            for (int32_t j = i + 3; j < n && buf[j] >= '0' && buf[j] <= '9'; ++j) {
                v = v * 10ULL + static_cast<uint64_t>(buf[j] - '0');
            }
            return v;
        }
    }
    return 0;
}

[[gnu::noinline]] void run_ipctest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    constexpr uint32_t kFsIters = 500;
    constexpr uint32_t kSvcIters = 250;
    constexpr uint32_t kScratchOff = 2560;

    // 1. Measure synchronous zero-copy SHM IPC round-trips to fs-srv (/etc/version).
    uint64_t fs_us = 0;
    bool fs_ok = false;
    const int32_t vfd = usr::p9_open(ring, "/etc/version", abi::kOpenRead);
    if (vfd >= 0) {
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(vfd), 0, 64, 0, 120);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = kScratchOff;
        // Warmup 2 RPCs.
        for (uint32_t i = 0; i < 2; ++i) {
            (void)ring_call_retry(ring, rd);
        }
        const uint64_t t0 = read_time_us(ring);
        uint32_t ok_cnt = 0;
        for (uint32_t i = 0; i < kFsIters; ++i) {
            int32_t r = ring_call_retry(ring, rd);
            if (r > 0) ++ok_cnt;
        }
        const uint64_t t1 = read_time_us(ring);
        usr::close(ring, vfd);
        fs_us = (t1 > t0) ? (t1 - t0) : 1ULL;
        fs_ok = (ok_cnt == kFsIters);
    }

    // 2. Measure synchronous zero-copy SHM IPC round-trips to init (/proc/svc).
    uint64_t svc_us = 0;
    bool svc_ok = false;
    const int32_t sfd = usr::p9_open(ring, "/proc/svc", abi::kOpenRead);
    if (sfd >= 0) {
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(sfd), 0, 128, 0, 121);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = kScratchOff;
        for (uint32_t i = 0; i < 2; ++i) {
            (void)ring_call_retry(ring, rd);
        }
        const uint64_t t0 = read_time_us(ring);
        uint32_t ok_cnt = 0;
        for (uint32_t i = 0; i < kSvcIters; ++i) {
            int32_t r = ring_call_retry(ring, rd);
            if (r > 0) ++ok_cnt;
        }
        const uint64_t t1 = read_time_us(ring);
        usr::close(ring, sfd);
        svc_us = (t1 > t0) ? (t1 - t0) : 1ULL;
        svc_ok = (ok_cnt == kSvcIters);
    }

    // 3. Measure batched async io_uring throughput: 64 batches x 8 SQEs = 512 ops in 64 traps.
    uint64_t batch_us = 0;
    bool batch_ok = false;
    {
        constexpr uint32_t kBatches = 64;
        constexpr uint32_t kBatchSz = 8;
        uint64_t tbuf[kBatchSz]{};
        const int32_t tfd = usr::p9_open(ring, "/dev/ticks", abi::kOpenRead);
        if (tfd >= 0) {
            const uint64_t t0 = read_time_us(ring);
            uint32_t ok_ops = 0;
            for (uint32_t b = 0; b < kBatches; ++b) {
                for (uint32_t k = 0; k < kBatchSz; ++k) {
                    usr::ring_push(ring, usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(tfd),
                                                       reinterpret_cast<uintptr_t>(&tbuf[k]),
                                                       sizeof(uint64_t), 0, 130 + k));
                }
                abi::sys_ring_enter(&ring, 0);
                abi::Cqe cqe;
                while (usr::ring_pop_cqe(ring, cqe)) {
                    if (cqe.result == static_cast<int32_t>(sizeof(uint64_t))) ++ok_ops;
                }
            }
            const uint64_t t1 = read_time_us(ring);
            usr::close(ring, tfd);
            batch_us = (t1 > t0) ? (t1 - t0) : 1ULL;
            batch_ok = (ok_ops == kBatches * kBatchSz);
        }
    }

    char out[192];
    size_t pos = 0;
    pos = usr::append_str(out, pos, (fs_ok && svc_ok && batch_ok) ? "[sh] ipc_bench OK (fs500=" : "[sh] ipc_bench FAIL (fs500=");
    pos = usr::append_uint(out, pos, fs_us);
    pos = usr::append_str(out, pos, "us svc250=");
    pos = usr::append_uint(out, pos, svc_us);
    pos = usr::append_str(out, pos, "us batch512=");
    pos = usr::append_uint(out, pos, batch_us);
    pos = usr::append_str(out, pos, "us)\n");
    out[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, out);
}

[[gnu::noinline]] void run_fbtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    const int32_t sfd = usr::p9_open(ring, "/proc/svc", abi::kOpenWrite);
    if (sfd >= 0) {
        static constexpr char kStart[] = "start gpu-srv";
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(sfd),
                                           reinterpret_cast<uintptr_t>(kStart), sizeof(kStart) - 1, 0, 86));
        usr::close(ring, sfd);
    }
    int32_t cfd = -1;
    for (int tries = 0; tries < 200; ++tries) {
        cfd = usr::p9_open(ring, "/dev/fb0/ctl", abi::kOpenRead | abi::kOpenWrite);
        if (cfd >= 0) break;
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 87));
    }

    char* scratch = shm_buf + 2560;
    constexpr uint32_t kScratchOff = 2560;
    char ctl_info[96]{};
    uint32_t px_val = 0;
    bool ok = false;

    if (cfd >= 0) {
        abi::Sqe crd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cfd), 0, 95, 0, 88);
        crd.flags = abi::kSqeFlagShm;
        crd.aux[0] = shm_id;
        crd.offset = kScratchOff;
        int32_t cn = ring_call_retry(ring, crd);
        if (cn > 0) {
            const size_t cl = static_cast<size_t>(cn < 95 ? cn : 95);
            size_t i = 0;
            for (; i < cl && scratch[i] != '\0'; ++i) ctl_info[i] = scratch[i];
            ctl_info[i] = '\0';
        }

        // Draw an 8x4 rectangle of 0x112233 at (0,0) via /dev/fb0/ctl.
        static constexpr char kRect[] = "rect 0 0 8 4 112233";
        for (size_t i = 0; i < sizeof(kRect) - 1; ++i) scratch[i] = kRect[i];
        abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cfd), 0, sizeof(kRect) - 1, 0, 89);
        wr.flags = abi::kSqeFlagShm;
        wr.aux[0] = shm_id;
        wr.offset = kScratchOff;
        (void)ring_call_retry(ring, wr);
        usr::close(ring, cfd);

        // Read back pixel (0,0) from /dev/fb0/data (separate SHM offset 2624).
        const int32_t dfd = usr::p9_open(ring, "/dev/fb0/data", abi::kOpenRead);
        if (dfd >= 0) {
            abi::Sqe drd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(dfd), 0, 16, 0, 90);
            drd.flags = abi::kSqeFlagShm;
            drd.aux[0] = shm_id;
            drd.offset = kScratchOff + 64;
            int32_t dn = ring_call_retry(ring, drd);
            usr::close(ring, dfd);
            if (dn >= 4) {
                px_val = abi::rd_le32(reinterpret_cast<const uint8_t*>(scratch + 64));
                ok = (px_val == 0x00112233u && ctl_info[0] >= '1' && ctl_info[0] <= '9');
            }
        }
    }

    // Exercise term (8x16 PSF font + /dev/kbd + /dev/mouse rendering to /dev/fb0/data).
    bool term_ok = false;
    if (ok) {
        static constexpr char kTerm[]  = "term";
        static constexpr char kFbArg[] = "--once";
        abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, 0,
                                    reinterpret_cast<uintptr_t>(kTerm), sizeof(kTerm) - 1, 0, 91);
        sp.aux[0] = reinterpret_cast<uintptr_t>(kFbArg);
        sp.aux[1] = sizeof(kFbArg) - 1;
        const int32_t ftid = usr::ring_call(ring, sp);
        if (ftid > 0) {
            int32_t wres = ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(ftid), 0, 0, 0, 92));
            term_ok = (wres == 0);
        }
    }
    ok = ok && term_ok;

    char out[192]{};
    size_t pos = usr::append_str(out, 0, ok ? "[sh] fb_gfx OK (" : "[sh] fb_gfx FAIL (");
    pos = usr::append_str(out, pos, ctl_info);
    pos = usr::append_str(out, pos, " px=");
    static constexpr char kHex[] = "0123456789abcdef";
    out[pos++] = '0'; out[pos++] = 'x';
    for (int s = 20; s >= 0; s -= 4) out[pos++] = kHex[(px_val >> s) & 0xFu];
    pos = usr::append_str(out, pos, term_ok ? " term=OK)\n" : " term=FAIL)\n");
    out[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, out);
}

[[gnu::noinline]] void run_hidtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    const int32_t sfd = usr::p9_open(ring, "/proc/svc", abi::kOpenWrite);
    if (sfd >= 0) {
        static constexpr char kStart[] = "start hid-srv";
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(sfd),
                                           reinterpret_cast<uintptr_t>(kStart), sizeof(kStart) - 1, 0, 86));
        usr::close(ring, sfd);
    }
    int32_t cfd = -1;
    for (int tries = 0; tries < 200; ++tries) {
        cfd = usr::p9_open(ring, "/dev/hidctl", abi::kOpenRead | abi::kOpenWrite);
        if (cfd >= 0) break;
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 87));
    }

    char* scratch = shm_buf + 2560;
    constexpr uint32_t kScratchOff = 2560;
    char drv_name[32] = "none";
    char kbd_ch = '?';
    int32_t mdx = 0, mdy = 0, mbtn = 0;
    bool ctl_ok = false;

    if (cfd >= 0) {
        // Check /dev/hidctl status string ("drv=<name> hw=...").
        abi::Sqe crd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cfd), 0, 128, 0, 88);
        crd.flags = abi::kSqeFlagShm;
        crd.aux[0] = shm_id;
        crd.offset = kScratchOff;
        int32_t cn = ring_call_retry(ring, crd);
        if (cn > 0) {
            scratch[cn < 128 ? cn : 127] = '\0';
            ctl_ok = (scratch[0] == 'd' && scratch[1] == 'r' && scratch[2] == 'v' && scratch[3] == '=');
            if (ctl_ok) {
                size_t di = 0;
                while (di + 1 < sizeof(drv_name) && scratch[4 + di] != '\0' && scratch[4 + di] != ' ') {
                    drv_name[di] = scratch[4 + di];
                    ++di;
                }
                drv_name[di] = '\0';
            }
        }

        // Inject Shift+A (Set-1: 0x2A make LShift, 0x1E make 'a', 0x9E break 'a', 0xAA break LShift).
        static constexpr char kSc[] = "sc 2a 1e 9e aa";
        for (size_t i = 0; i < sizeof(kSc) - 1; ++i) scratch[i] = kSc[i];
        abi::Sqe wr1 = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cfd), 0, sizeof(kSc) - 1, 0, 89);
        wr1.flags = abi::kSqeFlagShm;
        wr1.aux[0] = shm_id;
        wr1.offset = kScratchOff;
        (void)ring_call_retry(ring, wr1);

        // Inject 3-byte PS/2 mouse packet at a separate SHM offset (kWrite IPC is async).
        static constexpr char kMs[] = "ms 29 05 fe";
        for (size_t i = 0; i < sizeof(kMs) - 1; ++i) scratch[64 + i] = kMs[i];
        abi::Sqe wr2 = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cfd), 0, sizeof(kMs) - 1, 0, 90);
        wr2.flags = abi::kSqeFlagShm;
        wr2.aux[0] = shm_id;
        wr2.offset = kScratchOff + 64;
        (void)ring_call_retry(ring, wr2);
        usr::close(ring, cfd);

        // Read decoded InputEvents from /dev/kbd.
        const int32_t kfd = usr::p9_open(ring, "/dev/kbd", abi::kOpenRead);
        if (kfd >= 0) {
            abi::Sqe krd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(kfd), 0, 128, 0, 91);
            krd.flags = abi::kSqeFlagShm;
            krd.aux[0] = shm_id;
            krd.offset = kScratchOff;
            int32_t kn = ring_call_retry(ring, krd);
            usr::close(ring, kfd);
            if (kn > 0) {
                const size_t n_ev = static_cast<size_t>(kn) / sizeof(abi::InputEvent);
                const auto* evs = reinterpret_cast<const abi::InputEvent*>(scratch);
                for (size_t i = 0; i < n_ev; ++i) {
                    if (evs[i].type == static_cast<uint16_t>(abi::InputEvType::kKey) &&
                        evs[i].value == 1 && evs[i].ascii != 0) {
                        kbd_ch = static_cast<char>(evs[i].ascii);
                    }
                }
            }
        }

        // Read decoded InputEvents from /dev/mouse.
        const int32_t mfd = usr::p9_open(ring, "/dev/mouse", abi::kOpenRead);
        if (mfd >= 0) {
            abi::Sqe mrd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(mfd), 0, 128, 0, 92);
            mrd.flags = abi::kSqeFlagShm;
            mrd.aux[0] = shm_id;
            mrd.offset = kScratchOff;
            int32_t mn = ring_call_retry(ring, mrd);
            usr::close(ring, mfd);
            if (mn > 0) {
                const size_t n_ev = static_cast<size_t>(mn) / sizeof(abi::InputEvent);
                const auto* evs = reinterpret_cast<const abi::InputEvent*>(scratch);
                for (size_t i = 0; i < n_ev; ++i) {
                    if (evs[i].type == static_cast<uint16_t>(abi::InputEvType::kRel)) {
                        if (evs[i].code == 0) mdx += evs[i].value;
                        else if (evs[i].code == 1) mdy += evs[i].value;
                    } else if (evs[i].type == static_cast<uint16_t>(abi::InputEvType::kBtn) && evs[i].code == 0) {
                        mbtn = evs[i].value;
                    }
                }
            }
        }
    }

    const bool ok = ctl_ok && kbd_ch == 'A' && mdx == 5 && mdy == 2 && mbtn == 1;
    char out[96]{};
    size_t pos = usr::append_str(out, 0, ok ? "[sh] hid_input OK (drv="
                                            : "[sh] hid_input FAIL (drv=");
    pos = usr::append_str(out, pos, drv_name);
    pos = usr::append_str(out, pos, " kbd=");
    out[pos++] = kbd_ch;
    pos = usr::append_str(out, pos, " mouse=");
    pos = usr::append_uint(out, pos, static_cast<uint32_t>(mdx));
    out[pos++] = ',';
    pos = usr::append_uint(out, pos, static_cast<uint32_t>(mdy));
    out[pos++] = ',';
    out[pos++] = mbtn ? 'L' : '-';
    pos = usr::append_str(out, pos, ")\n");
    out[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, out);
}

[[gnu::noinline]] void run_pcitest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    // 1. Start user-space devmgr via /proc/svc so it enumerates /dev/pci & binds matching drivers.
    const int32_t sfd = usr::p9_open(ring, "/proc/svc", abi::kOpenWrite);
    if (sfd >= 0) {
        static constexpr char kStart[] = "start devmgr";
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(sfd),
                                           reinterpret_cast<uintptr_t>(kStart), sizeof(kStart) - 1, 0, 86));
        usr::close(ring, sfd);
    }
    // Wait briefly for devmgr to register /dev/drivers.
    int32_t dfd = -1;
    for (int tries = 0; tries < 200; ++tries) {
        dfd = usr::p9_open(ring, "/dev/drivers", abi::kOpenRead);
        if (dfd >= 0) break;
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 87));
    }

    uint32_t devs = 0;
    uint32_t bound = 0;
    uint32_t has_blk = 0;
    uint32_t has_net = 0;
    bool ok = false;

    char* scratch = shm_buf + 2560;
    constexpr uint32_t kScratchOff = 2560;
    constexpr uint32_t kScratchLen = 1023;

    if (dfd >= 0) {
        scratch[0] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(dfd), 0, kScratchLen, 0, 88);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = kScratchOff;
        int32_t dn = ring_call_retry(ring, rd);
        usr::close(ring, dfd);
        if (dn > 0) {
            const uint32_t ulen = (static_cast<uint32_t>(dn) < kScratchLen) ? static_cast<uint32_t>(dn) : kScratchLen;
            scratch[ulen] = '\0';
            auto contains = [&](const char* hay, const char* needle) -> bool {
                size_t nl = usr::cstr_len(needle);
                for (size_t i = 0; hay[i] != '\0'; ++i) {
                    size_t j = 0;
                    while (j < nl && hay[i + j] == needle[j]) ++j;
                    if (j == nl) return true;
                }
                return false;
            };
            if (contains(scratch, "role=blk state=bound")) has_blk = 1;
            if (contains(scratch, "role=net state=bound")) has_net = 1;
            const char* q = scratch;
            while (*q != '\0') {
                if (q[0] == 's' && q[1] == 't' && q[2] == 'a' && q[3] == 't' && q[4] == 'e' &&
                    q[5] == '=' && q[6] == 'b' && q[7] == 'o' && q[8] == 'u' && q[9] == 'n' &&
                    q[10] == 'd') {
                    ++bound;
                    q += 11;
                } else {
                    ++q;
                }
            }
        }
    }

    uint32_t first_bdf = 0;
    char first_bdf_str[8]{};
    bool has_first_bdf = false;
    bool has_e1000_bdf = false;
    bool has_ahci_bdf = false;
    bool has_xhci_bdf = false;
    bool has_bochs_bdf = false;
    bool has_vinput_bdf = false;
    const int32_t fd = usr::p9_open(ring, "/dev/pci", abi::kOpenRead);
    if (fd >= 0) {
        scratch[0] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, kScratchLen, 0, 89);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.offset = kScratchOff;
        const int32_t n = usr::ring_call(ring, rd);
        usr::close(ring, fd);
        if (n > 0) {
            ok = true;
            const uint32_t ulen = (static_cast<uint32_t>(n) < kScratchLen) ? static_cast<uint32_t>(n) : kScratchLen;
            scratch[ulen] = '\0';
            if (!(scratch[0] == 'n' && scratch[1] == 'o' && scratch[2] == 'n' && scratch[3] == 'e')) {
                auto h2 = [](const char* p) -> uint8_t {
                    auto d = [](char c) -> uint8_t {
                        if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
                        if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(10 + c - 'a');
                        if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(10 + c - 'A');
                        return 0;
                    };
                    return static_cast<uint8_t>((d(p[0]) << 4) | d(p[1]));
                };
                if (ulen >= 7 && scratch[2] == ':' && scratch[5] == '.') {
                    for (size_t k = 0; k < 7; ++k) first_bdf_str[k] = scratch[k];
                    first_bdf_str[7] = '\0';
                    first_bdf = abi::pci_encode_bdf(h2(scratch), h2(scratch + 3),
                                                    static_cast<uint8_t>(scratch[6] - '0'));
                    has_first_bdf = true;
                }
                for (uint32_t i = 0; i < ulen; ++i) {
                    if (scratch[i] == '\n') ++devs;
                }
                // Detect Intel e1000 (8086:100e) BDF for standalone isolated driver spawn test.
                for (uint32_t i = 0; i + 17 <= ulen; ) {
                    uint32_t eol = i;
                    while (eol < ulen && scratch[eol] != '\n') ++eol;
                    if (eol - i >= 17 && scratch[i + 2] == ':' && scratch[i + 5] == '.' &&
                        scratch[i + 8] == '8' && scratch[i + 9] == '0' && scratch[i + 10] == '8' &&
                        scratch[i + 11] == '6' && scratch[i + 12] == ':' && scratch[i + 13] == '1' &&
                        scratch[i + 14] == '0' && scratch[i + 15] == '0' && scratch[i + 16] == 'e') {
                        has_e1000_bdf = true;
                    }
                    if (eol - i >= 17 && scratch[i + 2] == ':' && scratch[i + 5] == '.' &&
                        scratch[i + 8] == '8' && scratch[i + 9] == '0' && scratch[i + 10] == '8' &&
                        scratch[i + 11] == '6' && scratch[i + 12] == ':' && scratch[i + 13] == '2' &&
                        scratch[i + 14] == '9' && scratch[i + 15] == '2' && scratch[i + 16] == '2') {
                        has_ahci_bdf = true;
                    }
                    if (eol - i >= 17 && scratch[i + 2] == ':' && scratch[i + 5] == '.' &&
                        scratch[i + 8] == '1' && scratch[i + 9] == 'b' && scratch[i + 10] == '3' &&
                        scratch[i + 11] == '6' && scratch[i + 12] == ':' && scratch[i + 13] == '0' &&
                        scratch[i + 14] == '0' && scratch[i + 15] == '0' && scratch[i + 16] == 'd') {
                        has_xhci_bdf = true;
                    }
                    if (eol - i >= 17 && scratch[i + 2] == ':' && scratch[i + 5] == '.' &&
                        scratch[i + 8] == '1' && scratch[i + 9] == '2' && scratch[i + 10] == '3' &&
                        scratch[i + 11] == '4' && scratch[i + 12] == ':' && scratch[i + 13] == '1' &&
                        scratch[i + 14] == '1' && scratch[i + 15] == '1' && scratch[i + 16] == '1') {
                        has_bochs_bdf = true;
                    }
                    if (eol - i >= 17 && scratch[i + 2] == ':' && scratch[i + 5] == '.' &&
                        scratch[i + 8] == '1' && scratch[i + 9] == 'a' && scratch[i + 10] == 'f' &&
                        scratch[i + 11] == '4' && scratch[i + 12] == ':' && scratch[i + 13] == '1' &&
                        scratch[i + 14] == '0' && scratch[i + 15] == '5' && scratch[i + 16] == '2') {
                        has_vinput_bdf = true;
                    }
                    i = (eol < ulen) ? (eol + 1) : ulen;
                }
            }
        }
    }
    // Verify scoped PCI device handle (kDevMap op_flags=3): non-existent BDF -> ENOENT,
    // and first enumerated device -> valid vendor when PCI devices exist.
    bool handle_ok = true;
    bool spawn_ok = true;
    {
        abi::PciDevInfo miss{};
        abi::Sqe qmiss = usr::make_sqe(abi::OpCode::kDevMap, 0,
                                       reinterpret_cast<uintptr_t>(&miss),
                                       sizeof(miss), 3, 90);
        qmiss.aux[0] = abi::pci_encode_bdf(0, 31, 7);
        if (usr::ring_call(ring, qmiss) != abi::kErrNoEnt) handle_ok = false;
        if (has_first_bdf) {
            abi::PciDevInfo d0{};
            abi::Sqe q0 = usr::make_sqe(abi::OpCode::kDevMap, 0,
                                        reinterpret_cast<uintptr_t>(&d0),
                                        sizeof(d0), 3, 91);
            q0.aux[0] = first_bdf;
            const int32_t r0 = usr::ring_call(ring, q0);
            if (r0 != 0 || d0.present == 0 || d0.vendor == 0) handle_ok = false;
            // Verify scoped PCI config space read (kDevMap op_flags=4, offset 0x00).
            uint32_t cfg_id = 0;
            abi::Sqe qc = usr::make_sqe(abi::OpCode::kDevMap, 0,
                                        reinterpret_cast<uintptr_t>(&cfg_id),
                                        sizeof(cfg_id), 4, 92);
            qc.aux[0] = first_bdf;
            qc.aux[1] = 0x00;
            if (usr::ring_call(ring, qc) != 0 ||
                static_cast<uint16_t>(cfg_id & 0xFFFFu) != d0.vendor ||
                static_cast<uint16_t>((cfg_id >> 16) & 0xFFFFu) != d0.device) {
                handle_ok = false;
            }
            // Verify devmgr dynamic driver spawn + zero-priv scoped PCI ownership + crash/exit revocation.
            spawn_ok = false;
            const int32_t dw = usr::p9_open(ring, "/dev/drivers", abi::kOpenRead | abi::kOpenWrite);
            if (dw >= 0) {
                char scmd[48];
                size_t sp = 0;
                sp = usr::append_str(scmd, sp, "spawn ");
                sp = usr::append_str(scmd, sp, first_bdf_str);
                sp = usr::append_str(scmd, sp, " hello 18");
                scmd[sp] = '\0';
                abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dw),
                                            reinterpret_cast<uintptr_t>(scmd),
                                            static_cast<uint32_t>(sp), 0, 93);
                (void)ring_call_retry(ring, wr);
                // Synchronous FIFO read returns "spawn_pid=<pid>\n" after devmgr completes spawn + bind.
                scratch[0] = '\0';
                abi::Sqe rd2 = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(dw), 0, 64, 0, 94);
                rd2.flags = abi::kSqeFlagShm;
                rd2.aux[0] = shm_id;
                rd2.offset = kScratchOff;
                int32_t rn = ring_call_retry(ring, rd2);
                usr::close(ring, dw);
                int32_t cpid = -1;
                if (rn > 10 && scratch[0] == 's' && scratch[1] == 'p' && scratch[9] == '=') {
                    int32_t v = 0;
                    for (int32_t i = 10; i < rn && scratch[i] >= '0' && scratch[i] <= '9'; ++i) {
                        v = v * 10 + (scratch[i] - '0');
                    }
                    if (v > 0) cpid = v;
                }
                if (cpid > 0) {
                    const int32_t crc = wait_retry(ring, cpid);
                    abi::PciDevInfo after{};
                    abi::Sqe qa = usr::make_sqe(abi::OpCode::kDevMap, 0,
                                                reinterpret_cast<uintptr_t>(&after),
                                                sizeof(after), 3, 95);
                    qa.aux[0] = first_bdf;
                    if (crc == 0 && usr::ring_call(ring, qa) == 0 && after.owner_pid == 0) {
                        spawn_ok = true;
                    }
                }
            }
        }
    }
    char out[112];
    size_t pos = 0;
    pos = usr::append_str(out, pos, (ok && handle_ok && spawn_ok) ? "[sh] pci_bus OK (devs=" : "[sh] pci_bus FAIL (devs=");
    pos = usr::append_uint(out, pos, devs);
    pos = usr::append_str(out, pos, " bound=");
    pos = usr::append_uint(out, pos, bound);
    pos = usr::append_str(out, pos, " blk=");
    pos = usr::append_uint(out, pos, has_blk);
    pos = usr::append_str(out, pos, " net=");
    pos = usr::append_uint(out, pos, has_net);
    pos = usr::append_str(out, pos, spawn_ok ? " spawn=OK)\n" : " spawn=FAIL)\n");
    out[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, out);

    // If an Intel e1000 NIC is present, exercise dynamic standalone isolated driver ELF spawn:
    // devmgr spawns e1000-drv with ONLY kCapServer (0x2, no kCapNet), binds owner_pid in /dev/pci,
    // and e1000-drv serves /dev/ether0/{addr,data}.
    if (has_e1000_bdf) {
        int32_t epid = -1;
        const int32_t dw = usr::p9_open(ring, "/dev/drivers", abi::kOpenRead | abi::kOpenWrite);
        if (dw >= 0) {
            static constexpr char scmd[] = "autospawn net";
            abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dw),
                                        reinterpret_cast<uintptr_t>(scmd),
                                        sizeof(scmd) - 1, 0, 96);
            (void)ring_call_retry(ring, wr);
            scratch[0] = '\0';
            abi::Sqe rd2 = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(dw), 0, 64, 0, 97);
            rd2.flags = abi::kSqeFlagShm;
            rd2.aux[0] = shm_id;
            rd2.offset = kScratchOff;
            int32_t rn = ring_call_retry(ring, rd2);
            usr::close(ring, dw);
            if (rn > 10 && scratch[0] == 's' && scratch[1] == 'p' && scratch[9] == '=') {
                int32_t v = 0;
                for (int32_t i = 10; i < rn && scratch[i] >= '0' && scratch[i] <= '9'; ++i) {
                    v = v * 10 + (scratch[i] - '0');
                }
                if (v > 0) epid = v;
            }
        }

        char mac_str[24]{};
        bool mac_ok = false;
        int32_t afd = -1;
        for (int tries = 0; tries < 250; ++tries) {
            afd = usr::p9_open(ring, "/dev/ether0/addr", abi::kOpenRead);
            if (afd >= 0) break;
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 98));
        }
        if (afd >= 0) {
            scratch[0] = '\0';
            abi::Sqe rda = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(afd), 0, 32, 0, 99);
            rda.flags = abi::kSqeFlagShm;
            rda.aux[0] = shm_id;
            rda.offset = kScratchOff;
            int32_t an = ring_call_retry(ring, rda);
            usr::close(ring, afd);
            if (an >= 17) {
                size_t ml = 0;
                while (ml < 17 && scratch[ml] != '\n' && scratch[ml] != '\0') {
                    mac_str[ml] = scratch[ml];
                    ++ml;
                }
                mac_str[ml] = '\0';
                mac_ok = (ml == 17 && mac_str[2] == ':' && mac_str[5] == ':');
            }
        }

        // Verify least-privilege caps=0x2 (kCapServer only, zero kCapNet) via /proc/<epid>/status.
        bool caps_ok = false;
        if (epid > 0) {
            char spath[32];
            size_t sp = 0;
            sp = usr::append_str(spath, sp, "/proc/");
            sp = usr::append_uint(spath, sp, static_cast<uint32_t>(epid));
            sp = usr::append_str(spath, sp, "/status");
            spath[sp] = '\0';
            const int32_t stfd = usr::p9_open(ring, spath, abi::kOpenRead);
            if (stfd >= 0) {
                char stbuf[160]{};
                const int32_t stn = usr::p9_read(ring, stfd, stbuf, sizeof(stbuf) - 1);
                usr::close(ring, stfd);
                if (stn > 0) {
                    stbuf[stn] = '\0';
                    static constexpr char kNeedle[] = "caps=0x2";
                    for (int32_t i = 0; i + 8 <= stn; ++i) {
                        bool m = true;
                        for (int32_t j = 0; j < 8; ++j) {
                            if (stbuf[i + j] != kNeedle[j]) { m = false; break; }
                        }
                        if (m && (i + 8 == stn || stbuf[i + 8] == ' ' || stbuf[i + 8] == '\n' || stbuf[i + 8] == '\0')) {
                            caps_ok = true;
                            break;
                        }
                    }
                }
            }
        }

        // Verify raw Ethernet TX via /dev/ether0/data.
        bool tx_ok = false;
        const int32_t efd = usr::p9_open(ring, "/dev/ether0/data", abi::kOpenRead | abi::kOpenWrite);
        if (efd >= 0) {
            auto* f = reinterpret_cast<uint8_t*>(scratch);
            for (size_t i = 0; i < 60; ++i) f[i] = 0;
            for (size_t i = 0; i < 6; ++i) f[i] = 0xFFu;
            f[12] = 0x88u; f[13] = 0xB5u; // IEEE 802.1 local experimental EtherType
            abi::Sqe wre = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(efd), 0, 60, 0, 100);
            wre.flags = abi::kSqeFlagShm;
            wre.aux[0] = shm_id;
            wre.offset = kScratchOff;
            int32_t wn = ring_call_retry(ring, wre);
            usr::close(ring, efd);
            tx_ok = (wn == 60);
        }

        char eout[128];
        size_t ep = 0;
        ep = usr::append_str(eout, ep, (epid > 0 && mac_ok && caps_ok && tx_ok)
                                           ? "[sh] ether_drv OK (drv=e1000-drv pid="
                                           : "[sh] ether_drv FAIL (drv=e1000-drv pid=");
        ep = usr::append_uint(eout, ep, epid > 0 ? static_cast<uint32_t>(epid) : 0u);
        ep = usr::append_str(eout, ep, caps_ok ? " caps=0x2 mac=" : " caps=ERR mac=");
        ep = usr::append_str(eout, ep, mac_ok ? mac_str : "none");
        ep = usr::append_str(eout, ep, tx_ok ? " tx=OK)\n" : " tx=FAIL)\n");
        eout[ep] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, eout);
    }

    // If an Intel ICH9 AHCI controller is present, exercise standalone isolated ahci-drv ELF spawn:
    // devmgr spawns ahci-drv with ONLY kCapServer (0x2, no kCapBlk) serving /dev/rawblk0.
    if (has_ahci_bdf) {
        int32_t apid = -1;
        const int32_t dw = usr::p9_open(ring, "/dev/drivers", abi::kOpenRead | abi::kOpenWrite);
        if (dw >= 0) {
            static constexpr char scmd[] = "autospawn blk";
            abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dw),
                                        reinterpret_cast<uintptr_t>(scmd),
                                        sizeof(scmd) - 1, 0, 101);
            (void)ring_call_retry(ring, wr);
            scratch[0] = '\0';
            abi::Sqe rd2 = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(dw), 0, 64, 0, 102);
            rd2.flags = abi::kSqeFlagShm;
            rd2.aux[0] = shm_id;
            rd2.offset = kScratchOff;
            int32_t rn = ring_call_retry(ring, rd2);
            usr::close(ring, dw);
            if (rn > 10 && scratch[0] == 's' && scratch[1] == 'p' && scratch[9] == '=') {
                int32_t v = 0;
                for (int32_t i = 10; i < rn && scratch[i] >= '0' && scratch[i] <= '9'; ++i) {
                    v = v * 10 + (scratch[i] - '0');
                }
                if (v > 0) apid = v;
            }
        }

        bool caps_ok = false;
        if (apid > 0) {
            char spath[32];
            size_t sp = 0;
            sp = usr::append_str(spath, sp, "/proc/");
            sp = usr::append_uint(spath, sp, static_cast<uint32_t>(apid));
            sp = usr::append_str(spath, sp, "/status");
            spath[sp] = '\0';
            const int32_t stfd = usr::p9_open(ring, spath, abi::kOpenRead);
            if (stfd >= 0) {
                char stbuf[160]{};
                const int32_t stn = usr::p9_read(ring, stfd, stbuf, sizeof(stbuf) - 1);
                usr::close(ring, stfd);
                if (stn > 0) {
                    stbuf[stn] = '\0';
                    static constexpr char kNeedle[] = "caps=0x2";
                    for (int32_t i = 0; i + 8 <= stn; ++i) {
                        bool m = true;
                        for (int32_t j = 0; j < 8; ++j) {
                            if (stbuf[i + j] != kNeedle[j]) { m = false; break; }
                        }
                        if (m && (i + 8 == stn || stbuf[i + 8] == ' ' || stbuf[i + 8] == '\n' || stbuf[i + 8] == '\0')) {
                            caps_ok = true;
                            break;
                        }
                    }
                }
            }
        }

        bool mbr_ok = false;
        int32_t rfd = -1;
        for (int tries = 0; tries < 250; ++tries) {
            rfd = usr::p9_open(ring, "/dev/rawblk0", abi::kOpenRead);
            if (rfd >= 0) break;
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 103));
        }
        if (rfd >= 0) {
            for (size_t i = 0; i < 512; ++i) scratch[i] = 0;
            abi::Sqe rdb = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd), 0, 512, 0, 104);
            rdb.flags = abi::kSqeFlagShm;
            rdb.aux[0] = shm_id;
            rdb.offset = kScratchOff;
            rdb.aux[1] = 0; // sector 0 (MBR)
            int32_t bn = ring_call_retry(ring, rdb);
            usr::close(ring, rfd);
            const auto* b = reinterpret_cast<const uint8_t*>(scratch);
            mbr_ok = (bn == 512 && b[510] == 0x55u && b[511] == 0xAAu);
        }

        char bout[128];
        size_t bp = 0;
        bp = usr::append_str(bout, bp, (apid > 0 && caps_ok && mbr_ok)
                                           ? "[sh] blk_drv OK (drv=ahci-drv pid="
                                           : "[sh] blk_drv FAIL (drv=ahci-drv pid=");
        bp = usr::append_uint(bout, bp, apid > 0 ? static_cast<uint32_t>(apid) : 0u);
        bp = usr::append_str(bout, bp, caps_ok ? " caps=0x2" : " caps=ERR");
        bp = usr::append_str(bout, bp, mbr_ok ? " mbr=0x55aa)\n" : " mbr=FAIL)\n");
        bout[bp] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, bout);
    }

    // If an xHCI USB 3.0 controller is present, exercise standalone isolated xhci-drv ELF spawn:
    if (has_xhci_bdf) {
        int32_t upid = -1;
        const int32_t dw = usr::p9_open(ring, "/dev/drivers", abi::kOpenRead | abi::kOpenWrite);
        if (dw >= 0) {
            static constexpr char scmd[] = "autospawn usb";
            abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dw),
                                        reinterpret_cast<uintptr_t>(scmd),
                                        sizeof(scmd) - 1, 0, 105);
            (void)ring_call_retry(ring, wr);
            scratch[0] = '\0';
            abi::Sqe rd2 = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(dw), 0, 64, 0, 106);
            rd2.flags = abi::kSqeFlagShm;
            rd2.aux[0] = shm_id;
            rd2.offset = kScratchOff;
            int32_t rn = ring_call_retry(ring, rd2);
            usr::close(ring, dw);
            if (rn > 10 && scratch[0] == 's' && scratch[1] == 'p' && scratch[9] == '=') {
                int32_t v = 0;
                for (int32_t i = 10; i < rn && scratch[i] >= '0' && scratch[i] <= '9'; ++i) {
                    v = v * 10 + (scratch[i] - '0');
                }
                if (v > 0) upid = v;
            }
        }
        char uinfo[96]{};
        bool uinfo_ok = false;
        int32_t ufd = -1;
        for (int tries = 0; tries < 250; ++tries) {
            ufd = usr::p9_open(ring, "/dev/xhci0", abi::kOpenRead);
            if (ufd >= 0) break;
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 107));
        }
        if (ufd >= 0) {
            scratch[0] = '\0';
            abi::Sqe rdu = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(ufd), 0, 80, 0, 108);
            rdu.flags = abi::kSqeFlagShm;
            rdu.aux[0] = shm_id;
            rdu.offset = kScratchOff;
            int32_t un = ring_call_retry(ring, rdu);
            usr::close(ring, ufd);
            if (un > 0) {
                size_t ul = 0;
                while (ul < static_cast<size_t>(un) && ul + 1 < sizeof(uinfo) && scratch[ul] != '\n') {
                    uinfo[ul] = scratch[ul];
                    ++ul;
                }
                uinfo[ul] = '\0';
                uinfo_ok = (ul > 12);
            }
        }
        char uout[160];
        size_t up = 0;
        up = usr::append_str(uout, up, (upid > 0 && uinfo_ok) ? "[sh] usb_drv OK (" : "[sh] usb_drv FAIL (");
        up = usr::append_str(uout, up, uinfo_ok ? uinfo : "none");
        up = usr::append_str(uout, up, ")\n");
        uout[up] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, uout);
    }

    auto test_autospawn_drv = [&](const char* role_cmd, const char* dev_path, const char* tag) {
        int32_t dpid = -1;
        const int32_t dw = usr::p9_open(ring, "/dev/drivers", abi::kOpenRead | abi::kOpenWrite);
        if (dw >= 0) {
            abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dw),
                                        reinterpret_cast<uintptr_t>(role_cmd),
                                        static_cast<uint32_t>(usr::cstr_len(role_cmd)), 0, 105);
            (void)ring_call_retry(ring, wr);
            scratch[0] = '\0';
            abi::Sqe rd2 = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(dw), 0, 64, 0, 106);
            rd2.flags = abi::kSqeFlagShm;
            rd2.aux[0] = shm_id;
            rd2.offset = kScratchOff;
            int32_t rn = ring_call_retry(ring, rd2);
            usr::close(ring, dw);
            if (rn > 10 && scratch[0] == 's' && scratch[1] == 'p' && scratch[9] == '=') {
                int32_t v = 0;
                for (int32_t i = 10; i < rn && scratch[i] >= '0' && scratch[i] <= '9'; ++i) {
                    v = v * 10 + (scratch[i] - '0');
                }
                if (v > 0) dpid = v;
            }
        }
        char dinfo[96]{};
        bool dinfo_ok = false;
        int32_t dfd = -1;
        for (int tries = 0; tries < 250; ++tries) {
            dfd = usr::p9_open(ring, dev_path, abi::kOpenRead);
            if (dfd >= 0) break;
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 107));
        }
        if (dfd >= 0) {
            scratch[0] = '\0';
            abi::Sqe rdd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(dfd), 0, 80, 0, 108);
            rdd.flags = abi::kSqeFlagShm;
            rdd.aux[0] = shm_id;
            rdd.offset = kScratchOff;
            int32_t dn = ring_call_retry(ring, rdd);
            usr::close(ring, dfd);
            if (dn > 0) {
                size_t dl = 0;
                while (dl < static_cast<size_t>(dn) && dl + 1 < sizeof(dinfo) && scratch[dl] != '\n') {
                    dinfo[dl] = scratch[dl];
                    ++dl;
                }
                dinfo[dl] = '\0';
                dinfo_ok = (dl > 10);
            }
        }
        char dout[160];
        size_t dp = 0;
        dp = usr::append_str(dout, dp, "[sh] ");
        dp = usr::append_str(dout, dp, tag);
        dp = usr::append_str(dout, dp, (dpid > 0 && dinfo_ok) ? " OK (" : " FAIL (");
        dp = usr::append_str(dout, dp, dinfo_ok ? dinfo : "none");
        dp = usr::append_str(dout, dp, ")\n");
        dout[dp] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, dout);
    };
    if (has_bochs_bdf) test_autospawn_drv("autospawn gpu", "/dev/vbe0", "gpu_drv");
    if (has_vinput_bdf) test_autospawn_drv("autospawn hid", "/dev/vinput0", "hid_drv");
}

struct ShRedirection {
    char in[65]{}, out[65]{};
    bool append = false;

    bool parse(char* command) {
        const char* first = sh_find_operator(command, "<>");
        const char* op = first;
        while (op) {
            const bool reading = *op == '<';
            char* path = reading ? in : out;
            if (*path != '\0') return false;
            ++op;
            if (!reading && *op == '>') { append = true; ++op; }
            const char* next = sh_find_operator(op, "<>");
            const size_t len = next ? static_cast<size_t>(next - op) : usr::cstr_len(op);
            char operand[192];
            if (len >= sizeof(operand)) return false;
            for (size_t i = 0; i < len; ++i) operand[i] = op[i];
            operand[len] = '\0';
            ShWords words;
            if (!words.parse(operand) || words.count != 1 || !sh_copy(path, sizeof(in), words.words[0]) || *path == '\0') return false;
            op = next;
        }
        if (first) {
            size_t len = static_cast<size_t>(first - command);
            while (len > 0 && sh_space(command[len - 1])) --len;
            command[len] = '\0';
        }
        return *command != '\0';
    }
};

int32_t sh_open_retry(abi::IoRing& ring, const char* path, uint32_t flags) {
    return open_retry(ring, path, flags);
}

int32_t sh_stat_path(abi::IoRing& ring, const char* path, abi::StatInfo& info) {
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(path),
                                static_cast<uint32_t>(usr::cstr_len(path)), 0, 248);
    sq.aux[0] = reinterpret_cast<uintptr_t>(&info);
    return ring_call_retry(ring, sq);
}

[[gnu::noinline]] bool sh_copy_file(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                    const char* raw, uint32_t& copied) {
    ShWords args;
    if (!args.parse(raw) || args.count != 3) return false;
    const char* src = args.words[1];
    const char* dst = args.words[2];
    if (cmd_eq(src, dst)) return false;

    abi::StatInfo source{}, dest{};
    if (sh_stat_path(ring, src, source) != 0 || source.kind != 1) return false;
    const int32_t status = sh_stat_path(ring, dst, dest);
    uint32_t flags = abi::kOpenWrite;
    if (status == abi::kErrNoEnt) {
        flags |= abi::kOpenCreate | abi::kOpenExclusive;
    } else if (status != 0 || dest.kind != 1) {
        return false;
    } else if (dest.size > source.size) {
        // Service stat omits inode numbers. Truncating only longer files
        // keeps another name for the source from erasing its contents.
        flags |= abi::kOpenTrunc;
    }

    const int32_t sfd = open_retry(ring, src, abi::kOpenRead);
    if (sfd < 0) return false;
    int32_t dfd = -1;
    do {
        const uint32_t remaining = source.size - copied;
        const uint32_t chunk = remaining < 1536 ? remaining : 1536;
        int32_t n = 0;
        if (chunk != 0) {
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(sfd),
                                        reinterpret_cast<uintptr_t>(shm_buf + 2560), chunk, 0, 86);
            // Only /boot modules have a nonzero inode and read directly into user memory.
            if (source.inode == 0) {
                rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
                rd.aux[0] = shm_id;
                rd.offset = 2560;
            }
            rd.aux[1] = copied;
            n = ring_call_retry(ring, rd);
            if (n <= 0 || static_cast<uint32_t>(n) > chunk) break;
        }
        // Wait for the first successful read before creating or truncating dst.
        if (dfd < 0) {
            dfd = open_retry(ring, dst, flags);
            if (dfd < 0) break;
        }
        if (n == 0) break;
        abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dfd),
                                    0, static_cast<uint32_t>(n), 0, 87);
        wr.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        wr.aux[0] = shm_id;
        wr.offset = 2560;
        wr.aux[1] = copied;
        const int32_t written = ring_call_retry(ring, wr);
        if (written <= 0 || written > n) break;
        copied += static_cast<uint32_t>(written);
    } while (copied < source.size);
    usr::close(ring, sfd);
    if (dfd < 0) return false;
    return usr::close(ring, dfd) == 0 && copied == source.size;
}

bool sh_exec_path(abi::IoRing& ring, const char* name, char (&path)[65]) {
    for (const char* p = name; *p != '\0'; ++p) {
        if (*p == '/') return sh_copy(path, sizeof(path), name);
    }
    static constexpr const char* kDirs[] = {
        "/ext2/bin/", "/fs/bin/", "/boot/",
#if defined(__i386__)
        "/nfs/x86/bin/",
#elif defined(__x86_64__)
        "/nfs/x86_64/bin/",
#elif defined(__riscv)
        "/nfs/riscv64/bin/",
#elif defined(__aarch64__)
        "/nfs/aarch64/bin/",
#elif defined(__powerpc64__)
        "/nfs/ppc64/bin/",
#elif defined(__powerpc__)
        "/nfs/ppc/bin/",
#elif defined(__mips__)
        "/nfs/mips64/bin/",
#elif defined(__sparc__)
        "/nfs/sparc64/bin/",
#endif
        "/nfs/bin/"
    };
    for (const char* dir : kDirs) {
        size_t len = usr::append_str(path, 0, dir);
        if (!sh_copy(path + len, sizeof(path) - len, name)) continue;
        abi::StatInfo info{};
        if (sh_stat_path(ring, path, info) == 0 && info.kind == 1) return true;
    }
    return false;
}

int32_t sh_open_input(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const char* path, int32_t& feeder) {
    int32_t fd = sh_open_retry(ring, path, abi::kOpenRead);
    if (fd < 0) return fd;
    abi::StatInfo info{};
    if (sh_stat_path(ring, path, info) != 0 || info.kind != 1) return fd;
    usr::close(ring, fd);

    // File services require explicit offsets. Feed a stream to the inherited pipe.
    char args[abi::kSpawnArgBytes] = "cat\0--";
    const size_t end = usr::append_str(args, sizeof("cat\0--"), path);
    args[end] = '\0';
    int32_t pair[2];
    if (usr::pipe(ring, pair) != 0) return abi::kErrNoMem;
    feeder = spawn_file_elf_bg(ring, shm_id, shm_buf, "/ext2/bin/cat", args, -1, pair[1], end + 1);
    usr::close(ring, pair[1]);
    if (feeder >= 0) return pair[0];
    usr::close(ring, pair[0]);
    return abi::kErrNotImpl;
}

bool sh_write_bytes(abi::IoRing& ring, int32_t fd, const char* data, size_t len, uint32_t& offset) {
    while (len > 0) {
        const size_t count = len < sizeof(abi::IpcMsg::data) ? len : sizeof(abi::IpcMsg::data);
        abi::Sqe sq = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd), reinterpret_cast<uintptr_t>(data),
                                    static_cast<uint32_t>(count), 0, 53);
        sq.flags = abi::kSqeFlagWaitReply;
        sq.aux[1] = offset;
        const int32_t n = ring_call_retry(ring, sq);
        if (n <= 0 || static_cast<size_t>(n) > count) return false;
        offset += static_cast<uint32_t>(n);
        data += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

int32_t sh_open_output(abi::IoRing& ring, const ShRedirection& redir, uint32_t& offset) {
    offset = 0;
    if (redir.append) {
        abi::StatInfo info{};
        if (sh_stat_path(ring, redir.out, info) == 0) offset = info.size;
    }
    const uint32_t flags = abi::kOpenWrite | abi::kOpenCreate | (redir.append ? abi::kOpenAppend : abi::kOpenTrunc);
    return sh_open_retry(ring, redir.out, flags);
}

void sh_redirect_error(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf,
                       const char* path, int32_t error, bool input = false) {
    char line[128];
    size_t pos = usr::append_str(line, 0, "[sh] ");
    pos = usr::append_str(line, pos, path);
    const char* reason = error == abi::kErrNoEnt ? ": no such file or directory\n" :
                         error == abi::kErrPerm ? ": permission denied\n" :
                         input ? ": cannot read input\n" : ": cannot write output\n";
    pos = usr::append_str(line, pos, reason);
    line[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, line);
}

int32_t sh_echo(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* raw) {
    char command[192];
    ShRedirection redirect;
    if (!sh_copy(command, sizeof(command), raw) || !redirect.parse(command)) return 2;
    const char* src = command;
    char* dst = command;
    if (!sh_word(src, dst, false)) return 2;
    *dst = '\0';
    const char* text = command[4] ? command + 5 : "";
    // echo consumes no input, but opening it must succeed before we truncate output.
    if (redirect.in[0]) {
        const int32_t input = sh_open_retry(ring, redirect.in, abi::kOpenRead);
        if (input < 0) {
            sh_redirect_error(ring, cons_fd, shm_id, shm_buf, redirect.in, input, true);
            return 1;
        }
        usr::close(ring, input);
    }
    if (!redirect.out[0]) {
        char line[sizeof(command) + 7];
        size_t pos = usr::append_str(line, 0, "[sh] ");
        pos = usr::append_str(line, pos, text);
        line[pos++] = '\n';
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
        return 0;
    }
    uint32_t offset = 0;
    const int32_t fd = sh_open_output(ring, redirect, offset);
    if (fd < 0) {
        sh_redirect_error(ring, cons_fd, shm_id, shm_buf, redirect.out, fd);
        return 1;
    }
    // Keep a single write for message-oriented services such as /tmp/note.
    const int32_t n = write_text(ring, shm_id, shm_buf, fd, text, offset, true);
    usr::close(ring, fd);
    if (n == static_cast<int32_t>(usr::cstr_len(text))) return 0;
    sh_redirect_error(ring, cons_fd, shm_id, shm_buf, redirect.out, n);
    return 1;
}

bool sh_copy_output(abi::IoRing& ring, int32_t from, int32_t to, uint32_t offset, bool console) {
    // Coalesce short results with their label after EOF, past the kernel's task-exit messages.
    static char buf[512];
    size_t used = console ? usr::append_str(buf, 0, "[sh] pipeline_out=") : 0;
    bool ok = true;
    for (;;) {
        const int32_t n = read_retry(ring, from, buf + used, sizeof(buf) - used);
        if (n > 0) used += static_cast<size_t>(n);
        if (n <= 0 || used == sizeof(buf)) {
            if (ok) ok = sh_write_bytes(ring, to, buf, used, offset);
            if (n <= 0) return ok && n == 0;
            used = 0;
        }
    }
}

int32_t sh_spawn_module(abi::IoRing& ring, const char* name, const char* args, uint32_t mode,
                        int32_t infile, int32_t outfile) {
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kSpawn, 0, reinterpret_cast<uintptr_t>(name),
                                static_cast<uint32_t>(usr::cstr_len(name)), mode, 81);
    if (args && *args != '\0') {
        sq.aux[0] = reinterpret_cast<uintptr_t>(args);
        sq.aux[1] = usr::cstr_len(args);
    }
    sq.aux[2] = (1ULL << 32) | (static_cast<uint64_t>(static_cast<uint16_t>(infile)) << 16) |
                static_cast<uint16_t>(outfile);
    return usr::ring_call(ring, sq);
}

int32_t sh_launch(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const ShWords& words,
                  int32_t infile, int32_t outfile, bool pipeline) {
    const char* name = words.words[0];
    if (pipeline && cmd_eq(name, "upper")) return sh_spawn_module(ring, "hello", nullptr, 4, infile, outfile);
    if (words.bytes > abi::kSpawnArgBytes) return abi::kErrInval;
    char path[65];
    if (!sh_exec_path(ring, name, path)) return abi::kErrNoEnt;
    if (pipeline && starts_with(path, "/boot/")) {
        char tail[abi::kSpawnArgBytes]{};
        size_t len = 0;
        for (size_t i = 1; i < words.count; ++i) {
            if (i > 1) tail[len++] = ' ';
            len = usr::append_str(tail, len, words.words[i]);
        }
        return sh_spawn_module(ring, path + 6, tail, 0, infile, outfile);
    }
    const int32_t pid = spawn_file_elf_bg(ring, shm_id, shm_buf, path, words.buf, infile, outfile, words.bytes);
    return pid < 0 ? abi::kErrNoEnt : pid;
}

bool sh_pipeline_source(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const ShWords& words,
                        char (&source)[241], size_t& source_len) {
    if (cmd_eq(words.words[0], "echo")) {
        for (size_t i = 1; i < words.count; ++i) {
            if (i > 1) source[source_len++] = ' ';
            source_len = usr::append_str(source, source_len, words.words[i]);
        }
        return true;
    }
    if (!cmd_eq(words.words[0], "cat") || words.count != 2) return false;
    char path[65];
    if (sh_exec_path(ring, "cat", path)) return false;
    const int32_t fd = sh_open_retry(ring, words.words[1], abi::kOpenRead);
    if (fd < 0) return false;
    shm_buf[2560] = '\0';
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, sizeof(source) - 1, 0, 51);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = shm_id;
    rd.offset = 2560;
    (void)ring_call_retry(ring, rd);
    usr::close(ring, fd);
    while (source_len + 1 < sizeof(source) && shm_buf[2560 + source_len] != '\0') {
        source[source_len] = shm_buf[2560 + source_len];
        ++source_len;
    }
    return true;
}

[[gnu::noinline]] int32_t sh_run_pipeline(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf,
                        const char* raw, bool pipeline) {
    constexpr size_t kMaxStages = 4;
    // This nonrecursive path can run deep in a script on the two-page shell stack.
    static char stage[kMaxStages][160], source[241];
    static ShWords words;
    size_t count = 0;
    for (const char* start = raw;;) {
        while (sh_space(*start)) ++start;
        const char* end = sh_find_operator(start, "|");
        size_t len = end ? static_cast<size_t>(end - start) : usr::cstr_len(start);
        while (len > 0 && sh_space(start[len - 1])) --len;
        if (len == 0 || len >= sizeof(stage[0]) || count == kMaxStages) return 2;
        for (size_t i = 0; i < len; ++i) stage[count][i] = start[i];
        stage[count++][len] = '\0';
        if (!end) break;
        start = end + 1;
    }

    ShRedirection redirect;
    if (count == 1) {
        if (!redirect.parse(stage[0])) return 2;
    } else {
        ShRedirection input;
        if (!input.parse(stage[0]) || !redirect.parse(stage[count - 1]) || input.out[0] != '\0' || redirect.in[0] != '\0') return 2;
        sh_copy(redirect.in, sizeof(redirect.in), input.in);
        for (size_t i = 1; i + 1 < count; ++i) if (sh_find_operator(stage[i], "<>")) return 2;
    }
    if (!words.parse(stage[0]) || words.count == 0) return 2;
    size_t source_len = 0;
    const bool shell_source = pipeline && sh_pipeline_source(ring, shm_id, shm_buf, words, source, source_len);

    int32_t infile = -1, outfile = -1, pipe_source = -1, feeder = -1;
    uint32_t output_offset = 0;
    if (redirect.in[0] != '\0') {
        infile = sh_open_input(ring, shm_id, shm_buf, redirect.in, feeder);
        if (infile < 0) return 1;
    }
    if (redirect.out[0] != '\0') {
        outfile = sh_open_output(ring, redirect, output_offset);
        if (outfile < 0) {
            sh_redirect_error(ring, cons_fd, shm_id, shm_buf, redirect.out, outfile);
            if (infile >= 0) usr::close(ring, infile);
            if (feeder >= 0) usr::wait(ring, feeder);
            return 1;
        }
    }
    int32_t pids[kMaxStages] = {-1, -1, -1, -1};
    int32_t status = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!words.parse(stage[i]) || words.count == 0) { status = 2; break; }
        const bool capture = i + 1 < count || pipeline || outfile >= 0;
        int32_t pair[2] = {-1, -1};
        if (capture && usr::pipe(ring, pair) != 0) { status = 1; break; }
        if (i == 0 && shell_source) pipe_source = pair[1];
        else {
            pids[i] = sh_launch(ring, shm_id, shm_buf, words, infile, pair[1], pipeline);
            if (pair[1] >= 0) usr::close(ring, pair[1]);
            if (pids[i] < 0) status = pids[i] == abi::kErrNoEnt ? 127 : pids[i] == abi::kErrInval ? 2 : 126;
        }
        if (infile >= 0) usr::close(ring, infile);
        infile = pair[0];
        if (status != 0) break;
    }
    if (pipe_source >= 0) {
        uint32_t offset = 0;
        // The shell's fallback producer always fits into one pipe buffer.
        if (status == 0) sh_write_bytes(ring, pipe_source, source, source_len, offset);
        usr::close(ring, pipe_source);
    }
    if (status == 0 && infile >= 0) {
        if (!sh_copy_output(ring, infile, outfile >= 0 ? outfile : cons_fd, output_offset, outfile < 0)) {
            if (outfile >= 0) sh_redirect_error(ring, cons_fd, shm_id, shm_buf, redirect.out, 0);
            status = 1;
        }
        if (outfile < 0) sh_print(ring, cons_fd, shm_id, shm_buf, "\n");
    }
    if (infile >= 0) usr::close(ring, infile);
    if (outfile >= 0) usr::close(ring, outfile);
    if (feeder >= 0) wait_retry(ring, feeder);
    for (size_t i = 0; i < count; ++i) {
        if (pids[i] < 0) continue;
        if (count == 1 && !pipeline && outfile < 0) sh_set_fg_pid(ring, pids[i]);
        const int32_t result = wait_retry(ring, pids[i]);
        if (count == 1 && !pipeline && outfile < 0) sh_set_fg_pid(ring, 0);
        if (i + 1 == count && status == 0) status = result;
    }
    return status;
}

[[gnu::noinline]] void run_cmd_single(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
                                      uint32_t shm_id, char* shm_buf, const char* cmd, const char* quoted = nullptr) {
    const char* raw = quoted ? quoted : cmd;
    static char line[256];
    static int32_t tmpfs_pid = -1;  // Local server spawned by restarttest or watchdogtest.
    size_t pos = 0;

    // Generic background job: "<cmd> &"
    const size_t cmd_len = usr::cstr_len(cmd);
    const char* bg = sh_find_operator(raw, "&");
    if (bg && !bg[1] && cmd_len >= 3 && cmd[cmd_len - 2] == ' ' && cmd[cmd_len - 1] == '&') {
        char base[128];
        size_t blen = cmd_len - 2;
        if (blen >= sizeof(base)) blen = sizeof(base) - 1;
        for (size_t i = 0; i < blen; ++i) base[i] = cmd[i];
        base[blen] = '\0';
        static constexpr char kMod[] = "hello";
        const char* mod_name = cmd_eq(base, "hello") ? kMod : base;
        const int32_t pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                               reinterpret_cast<uintptr_t>(mod_name),
                                                               static_cast<uint32_t>(usr::cstr_len(mod_name)), 2, 82));
        g_last_status = pid >= 0 ? 0 : 1;
        if (pid >= 0) {
            g_last_bg_pid = pid;
            job_add(pid, base);
        }
        pos = 0;
        pos = usr::append_str(line, pos, pid >= 0 ? "[sh] bg pid=" : "[sh] bg FAIL pid=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(pid >= 0 ? pid : 0));
        pos = usr::append_str(line, pos, "\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
        return;
    }

    if (sh_find_operator(raw, "|")) {
        g_last_status = sh_run_pipeline(ring, cons_fd, shm_id, shm_buf, raw, true);
        return;
    }

    if (cmd_eq(cmd, "help")) {
        sh_print(ring, cons_fd, shm_id, shm_buf,
                 "[sh] commands: help ls [ls /] cat <p> cp <s> <d> exec <p> stat <p> mkdir <p> rm <p> echo <t> [> <p>] <cmd>|<cmd> [><p>] <cmd>& wait [pid] ps ping 10.0.2.2 ticks reboot poweroff exit\n");
    } else if (cmd_eq(cmd, "reboot") || cmd_eq(cmd, "poweroff") || cmd_eq(cmd, "shutdown") || cmd_eq(cmd, "halt")) {
        const bool is_reboot = cmd_eq(cmd, "reboot");
        const char* act = is_reboot ? "reboot" : "poweroff";
        sh_print(ring, cons_fd, shm_id, shm_buf, is_reboot ? "[sh] rebooting...\n" : "[sh] powering off...\n");
        const int32_t pfd = usr::p9_open(ring, "/dev/power", abi::kOpenWrite);
        if (pfd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(pfd),
                                               reinterpret_cast<uintptr_t>(act),
                                               static_cast<uint32_t>(usr::cstr_len(act)), 0, 94));
            usr::close(ring, pfd);
        } else {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] /dev/power unavailable\n");
        }
        g_last_status = 0;
    } else if (cmd_eq(cmd, "jobs")) {
        for (size_t i = 0; i < 8; ++i) {
            if (!g_jobs[i].used) continue;
            pos = 0;
            pos = usr::append_str(line, pos, "[sh] [");
            pos = usr::append_uint(line, pos, i + 1);
            pos = usr::append_str(line, pos, g_jobs[i].stopped ? "] Stopped pid=" : "] Running pid=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(g_jobs[i].pid));
            pos = usr::append_str(line, pos, " ");
            pos = usr::append_str(line, pos, g_jobs[i].cmd);
            pos = usr::append_str(line, pos, "\n");
            line[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, line);
        }
        g_last_status = 0;
    } else if (cmd_eq(cmd, "fg") || (starts_with(cmd, "fg ") && cmd[3] != '\0')) {
        size_t jidx = 8;
        if (starts_with(cmd, "fg ")) {
            const uint32_t jn = parse_u32(cmd + 3);
            if (jn >= 1 && jn <= 8 && g_jobs[jn - 1].used) jidx = jn - 1;
        } else {
            for (size_t i = 8; i > 0; --i) {
                if (g_jobs[i - 1].used) { jidx = i - 1; break; }
            }
        }
        if (jidx < 8) {
            const int32_t pid = g_jobs[jidx].pid;
            g_jobs[jidx].stopped = false;
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSignal, static_cast<uint32_t>(pid),
                                               0, 0, abi::kSigCont, 95));
            const int32_t code = wait_retry(ring, pid);
            job_remove(pid);
            if (pid == g_last_bg_pid) g_last_bg_pid = -1;
            g_last_status = code;
            pos = 0;
            pos = usr::append_str(line, pos, "[sh] fg pid=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(pid));
            pos = usr::append_str(line, pos, " exit=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(code >= 0 ? code : 99));
            pos = usr::append_str(line, pos, "\n");
            line[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, line);
        } else {
            g_last_status = 1;
        }
    } else if (cmd_eq(cmd, "bg") || (starts_with(cmd, "bg ") && cmd[3] != '\0')) {
        size_t jidx = 8;
        if (starts_with(cmd, "bg ")) {
            const uint32_t jn = parse_u32(cmd + 3);
            if (jn >= 1 && jn <= 8 && g_jobs[jn - 1].used) jidx = jn - 1;
        } else {
            for (size_t i = 8; i > 0; --i) {
                if (g_jobs[i - 1].used) { jidx = i - 1; break; }
            }
        }
        if (jidx < 8) {
            g_jobs[jidx].stopped = false;
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSignal, static_cast<uint32_t>(g_jobs[jidx].pid),
                                               0, 0, abi::kSigCont, 95));
            g_last_status = 0;
            pos = 0;
            pos = usr::append_str(line, pos, "[sh] bg pid=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(g_jobs[jidx].pid));
            pos = usr::append_str(line, pos, " resumed\n");
            line[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, line);
        } else {
            g_last_status = 1;
        }
    } else if (cmd_eq(cmd, "wait") || (starts_with(cmd, "wait ") && cmd[5] != '\0')) {
        const int32_t pid = starts_with(cmd, "wait ") ? static_cast<int32_t>(parse_u32(cmd + 5)) : g_last_bg_pid;
        const int32_t code = (pid > 0) ? wait_retry(ring, pid) : -1;
        g_last_status = code >= 0 ? code : 99;
        if (code >= 0) {
            job_remove(pid);
            if (pid == g_last_bg_pid) g_last_bg_pid = -1;
        }
        pos = 0;
        pos = usr::append_str(line, pos, "[sh] wait pid=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(pid >= 0 ? pid : 0));
        pos = usr::append_str(line, pos, " exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(g_last_status));
        pos = usr::append_str(line, pos, "\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "ls")) {
        char cwd[64]{};
        const int32_t cfd = usr::p9_open(ring, "/proc/cwd", abi::kOpenRead);
        if (cfd >= 0) {
            const int32_t n = usr::p9_read(ring, cfd, cwd, sizeof(cwd) - 1);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cfd), 0, 0, 0, 70));
            if (n > 0) cwd[n] = '\0';
        }
        if (cwd[0] == '\0') { cwd[0] = '/'; cwd[1] = '\0'; }
        g_last_status = list_path(ring, cons_fd, shm_id, shm_buf, cmd_eq(cwd, "/fs") ? "/fs/." : cwd);
    } else if (cmd_eq(cmd, "ls /")) {
        g_last_status = list_path(ring, cons_fd, shm_id, shm_buf, "/");
    } else if (cmd_eq(cmd, "mounts")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/mounts");
    } else if (cmd_eq(cmd, "ls /fs") || cmd_eq(cmd, "ls /fs/")) {
        g_last_status = list_path(ring, cons_fd, shm_id, shm_buf, "/fs/.");
    } else if (starts_with(cmd, "ls ") && cmd[3] != '\0') {
        g_last_status = list_path(ring, cons_fd, shm_id, shm_buf, cmd + 3);
    } else if (starts_with(cmd, "cp ") && cmd[3] != '\0') {
        uint32_t copied = 0;
        const bool ok = sh_copy_file(ring, shm_id, shm_buf, raw, copied);
        g_last_status = ok ? 0 : 1;
        pos = 0;
        pos = usr::append_str(line, pos, ok ? "[sh] cp OK (bytes=" : "[sh] cp FAIL (bytes=");
        pos = usr::append_uint(line, pos, copied);
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "exec ") && cmd[5] != '\0') {
        const char* p = cmd + 5;
        char path[64];
        size_t pi = 0;
        while (*p && *p != ' ' && pi + 1 < sizeof(path)) path[pi++] = *p++;
        path[pi] = '\0';
        while (*p == ' ') ++p;
        const char* args = cmd + 5; // Include program path as argv[0] for libc main(argc, argv)
        const size_t args_len = usr::cstr_len(args);

        abi::StatInfo st{};
        abi::Sqe sq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(path),
                                    static_cast<uint32_t>(pi), 0, 86);
        sq.aux[0] = reinterpret_cast<uintptr_t>(&st);
        int32_t sr = ring_call_retry(ring, sq);
        size_t total = (sr == 0 && st.kind == 1) ? st.size : 0;
        const size_t map_len = (total + 4095u) & ~size_t(4095u);
        uint64_t mapped_va = 0;
        if (total >= 52) {
            abi::Sqe msq = usr::make_sqe(abi::OpCode::kMap, 0, 0, static_cast<uint32_t>(map_len),
                                         abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 85);
            msq.aux[0] = reinterpret_cast<uintptr_t>(&mapped_va);
            if (usr::ring_call(ring, msq) != 0) mapped_va = 0;
        }
        uint8_t* elf_buf = (mapped_va != 0) ? reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(mapped_va)) : nullptr;
        int32_t exit_code = -1;
        if (elf_buf != nullptr) {
            const int32_t efd = open_retry(ring, path, abi::kOpenRead);
            if (efd >= 0) {
                size_t off = 0;
                bool read_ok = true;
                while (off < total) {
                    size_t chunk = total - off;
                    if (chunk > 1024) chunk = 1024;
                    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(efd),
                                                0, static_cast<uint32_t>(chunk), 0, 86);
                    rd.flags = abi::kSqeFlagShm;
                    rd.aux[0] = shm_id;
                    rd.offset = 2560;
                    rd.aux[1] = off;
                    int32_t rr = ring_call_retry(ring, rd);
                    if (rr <= 0) { read_ok = false; exit_code = 500 - rr; break; }
                    const size_t got = (static_cast<size_t>(rr) < chunk) ? static_cast<size_t>(rr) : chunk;
                    for (size_t i = 0; i < got; ++i) elf_buf[off + i] = static_cast<uint8_t>(shm_buf[2560 + i]);
                    off += got;
                }
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(efd), 0, 0, 0, 87));
                if (read_ok) {
                    abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, 0, reinterpret_cast<uintptr_t>(elf_buf),
                                                static_cast<uint32_t>(total), 2u | abi::kSpawnElfBuf, 88);
                    if (args_len > 0) {
                        sp.aux[0] = reinterpret_cast<uintptr_t>(args);
                        sp.aux[1] = args_len;
                    }
                    const int32_t child = usr::ring_call(ring, sp);
                    if (child >= 0) {
                        sh_set_fg_pid(ring, child);
                        exit_code = wait_retry(ring, child);
                        sh_set_fg_pid(ring, 0);
                    } else exit_code = 1000 + static_cast<int32_t>(elf_buf[0]);
                }
            } else {
                exit_code = 300 - efd;
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, mapped_va, static_cast<uint32_t>(map_len), 0, 89));
        } else {
            exit_code = 400;
        }
        pos = 0;
        pos = usr::append_str(line, pos, (exit_code == 0) ? "[sh] disk_exec OK (" : "[sh] disk_exec FAIL (");
        pos = usr::append_str(line, pos, path);
        pos = usr::append_str(line, pos, ", bytes=");
        pos = usr::append_uint(line, pos, total);
        pos = usr::append_str(line, pos, ", exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(exit_code >= 0 ? exit_code : 99));
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "exectest")) {
        const int32_t efd = usr::p9_open(ring, "/boot/hello", abi::kOpenRead);
        uint8_t* elf_buf = static_cast<uint8_t*>(usr::malloc(163840));
        size_t total = 0;
        if (efd >= 0 && elf_buf != nullptr) {
            while (total < 163840) {
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(efd),
                                            reinterpret_cast<uintptr_t>(elf_buf + total),
                                            static_cast<uint32_t>(163840 - total), 0, 86);
                rd.aux[1] = total;
                const int32_t n = usr::ring_call(ring, rd);
                if (n <= 0) break;
                total += static_cast<size_t>(n);
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(efd), 0, 0, 0, 87));
        }
        int32_t exit_code = -1;
        if (total >= 52) {
            const int32_t child = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                     reinterpret_cast<uintptr_t>(elf_buf),
                                                                     static_cast<uint32_t>(total),
                                                                     2u | abi::kSpawnElfBuf, 88));
            if (child >= 0) exit_code = wait_retry(ring, child);
        }
        if (elf_buf) usr::free(elf_buf);
        pos = 0;
        pos = usr::append_str(line, pos, (exit_code == 0) ? "[sh] elf_exec OK (bytes=" : "[sh] elf_exec FAIL (bytes=");
        pos = usr::append_uint(line, pos, total);
        pos = usr::append_str(line, pos, ", exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(exit_code >= 0 ? exit_code : 99));
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "cat ") && cmd[4] != '\0') {
        g_last_status = cat_path(ring, cons_fd, shm_id, shm_buf, cmd + 4) ? 0 : 1;
    } else if (starts_with(cmd, "stat ") && cmd[5] != '\0') {
        const char* path = cmd + 5;
        abi::StatInfo st{};
        const int32_t r = sh_stat_path(ring, path, st);
        g_last_status = r == 0 ? 0 : 1;
        pos = 0;
        pos = usr::append_str(line, pos, "[sh] stat ");
        pos = usr::append_str(line, pos, path);
        if (r == 0) {
            pos = usr::append_str(line, pos, " kind=");
            pos = usr::append_uint(line, pos, st.kind);
            pos = usr::append_str(line, pos, " size=");
            pos = usr::append_uint(line, pos, st.size);
        } else {
            pos = usr::append_str(line, pos, " ENOENT");
        }
        pos = usr::append_str(line, pos, "\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "mkdir ") && cmd[6] != '\0') {
        const char* path = cmd + 6;
        // An explicit mode asks KPFS to report an existing entry as an error.
        constexpr uint32_t flags = abi::kCreateMode | (0755u << abi::kCreateModeShift);
        const abi::Sqe sq = usr::make_sqe(abi::OpCode::kMkdir, 0, reinterpret_cast<uintptr_t>(path),
                                           static_cast<uint32_t>(usr::cstr_len(path)), flags, 81);
        g_last_status = ring_call_retry(ring, sq) == 0 ? 0 : 1;
    } else if (starts_with(cmd, "rm ") && cmd[3] != '\0') {
        g_last_status = unlink_retry(ring, cmd + 3) == 0 ? 0 : 1;
    } else if (cmd_eq(cmd, "ping 10.0.2.2")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/net/ping");
    } else if (starts_with(cmd, "ping ") && cmd[5] != '\0') {
        write_path(ring, shm_id, shm_buf, "/net/ping", cmd + 5);
        cat_path(ring, cons_fd, shm_id, shm_buf, "/net/ping");
    } else if (cmd_eq(cmd, "smptest")) {
        static constexpr char kMod[] = "hello";
        const int32_t child = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                 reinterpret_cast<uintptr_t>(kMod),
                                                                 sizeof(kMod) - 1,
                                                                 2u | abi::kSpawnCore1, 89));
        int32_t exit_code = -1;
        if (child >= 0) exit_code = wait_retry(ring, child);
        pos = 0;
        pos = usr::append_str(line, pos, (exit_code == 0) ? "[sh] smp_spawn OK (tid=" : "[sh] smp_spawn FAIL (tid=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(child >= 0 ? child : 0));
        pos = usr::append_str(line, pos, ", exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(exit_code >= 0 ? exit_code : 99));
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "smpschedtest")) {
        int32_t p[2] = {-1, -1};
        usr::pipe(ring, p);
        static constexpr char kMod[] = "hello";
        static constexpr char kMsg[] = "hello-from-core1!";
        abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, 0, reinterpret_cast<uintptr_t>(kMod),
                                    sizeof(kMod) - 1, 3u | abi::kSpawnCore1, 90);
        sp.aux[0] = reinterpret_cast<uintptr_t>(kMsg);
        sp.aux[1] = sizeof(kMsg) - 1;
        sp.aux[2] = (1ULL << 32) | (0xFFFFULL << 16) | static_cast<uint64_t>(p[1]);
        const int32_t child = usr::ring_call(ring, sp);
        usr::close(ring, p[1]);
        char rx[64]{};
        size_t total = 0;
        for (;;) {
            int32_t n = read_retry(ring, p[0], rx + total, sizeof(rx) - 1 - total);
            if (n <= 0) break;
            total += static_cast<size_t>(n);
            if (total + 1 >= sizeof(rx)) break;
        }
        rx[total] = '\0';
        usr::close(ring, p[0]);
        const int32_t ec = (child >= 0) ? wait_retry(ring, child) : -1;
        pos = 0;
        pos = usr::append_str(line, pos, (ec == 0 && cmd_eq(rx, kMsg))
                                         ? "[sh] smp_xcore_pipe OK (rx=" : "[sh] smp_xcore_pipe FAIL (rx=");
        pos = usr::append_str(line, pos, rx);
        pos = usr::append_str(line, pos, " exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(ec >= 0 ? ec : 99));
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "vmtest")) {
        static constexpr char kMod[] = "hello";
        const int32_t c1 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                              reinterpret_cast<uintptr_t>(kMod),
                                                              sizeof(kMod) - 1, 7u, 91));
        const int32_t rc1 = (c1 >= 0) ? wait_retry(ring, c1) : -1;
        const int32_t c2 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                              reinterpret_cast<uintptr_t>(kMod),
                                                              sizeof(kMod) - 1, 8u, 92));
        const int32_t rc2 = (c2 >= 0) ? wait_retry(ring, c2) : -1;
        pos = 0;
        if (rc1 >= 128 && rc2 >= 128) {
            pos = usr::append_str(line, pos, "[sh] vm_wx OK (wx=EPERM ro_fault=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc1));
            pos = usr::append_str(line, pos, " unmap_fault=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc2));
            pos = usr::append_str(line, pos, ")\n");
        } else {
            pos = usr::append_str(line, pos, "[sh] vm_wx FAIL (rc1=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc1 >= 0 ? rc1 : 999));
            pos = usr::append_str(line, pos, " rc2=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc2 >= 0 ? rc2 : 999));
            pos = usr::append_str(line, pos, ")\n");
        }
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "threadtest")) {
        uint64_t stk1 = 0, stk2 = 0;
        abi::Sqe m1 = usr::make_sqe(abi::OpCode::kMap, 0, 0, 4096, abi::kProtRead | abi::kProtWrite, 156);
        m1.aux[0] = reinterpret_cast<uintptr_t>(&stk1);
        abi::Sqe m2 = usr::make_sqe(abi::OpCode::kMap, 0, 0, 4096, abi::kProtRead | abi::kProtWrite, 157);
        m2.aux[0] = reinterpret_cast<uintptr_t>(&stk2);
        const int32_t rm1 = usr::ring_call(ring, m1);
        const int32_t rm2 = usr::ring_call(ring, m2);

        static ThreadTestState st{};
        st.lock.state = 0;
        st.go = 0;
        st.parked = 0;
        st.counter = 0;

        int32_t t1 = -1, t2 = -1, woke = 0, rc1 = -1, rc2 = -1;
        if (rm1 == abi::kErrOk && rm2 == abi::kErrOk && stk1 != 0 && stk2 != 0) {
            const uintptr_t entry = reinterpret_cast<uintptr_t>(&thread_test_worker);
            const uintptr_t arg = reinterpret_cast<uintptr_t>(&st);
            t1 = usr::thread_spawn(ring, entry, static_cast<uintptr_t>(stk1 + 4096 - 16), arg);
            t2 = usr::thread_spawn(ring, entry, static_cast<uintptr_t>(stk2 + 4096 - 16), arg);
            // Yield until both worker threads have parked on st.go == 0.
            for (int tries = 0; tries < 64 && __atomic_load_n(&st.parked, __ATOMIC_ACQUIRE) < 2u; ++tries) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 158));
            }
            // One extra yield so both are inside kFutexWait before wake.
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 159));
            __atomic_store_n(&st.go, 1u, __ATOMIC_RELEASE);
            woke = usr::futex_wake(ring, &st.go, 2u);
            if (t1 >= 0) rc1 = wait_retry(ring, t1);
            if (t2 >= 0) rc2 = wait_retry(ring, t2);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, static_cast<uintptr_t>(stk1), 4096, 0, 160));
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, static_cast<uintptr_t>(stk2), 4096, 0, 161));
        }
        pos = 0;
        if (rc1 == 0 && rc2 == 0 && st.counter == 40u && woke == 2) {
            pos = usr::append_str(line, pos, "[sh] thread_futex OK (threads=2 counter=");
            pos = usr::append_uint(line, pos, st.counter);
            pos = usr::append_str(line, pos, " wake=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(woke));
            pos = usr::append_str(line, pos, ")\n");
        } else {
            pos = usr::append_str(line, pos, "[sh] thread_futex FAIL (c=");
            pos = usr::append_uint(line, pos, st.counter);
            pos = usr::append_str(line, pos, " w=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(woke >= 0 ? woke : 99));
            pos = usr::append_str(line, pos, " rc1=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc1 >= 0 ? rc1 : 99));
            pos = usr::append_str(line, pos, " rc2=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc2 >= 0 ? rc2 : 99));
            pos = usr::append_str(line, pos, ")\n");
        }
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "mount ")) {
        const char* p = cmd + 6;
        char srv[32]{};
        char mnt[32]{};
        size_t sl = 0, ml = 0;
        while (*p && *p != ' ' && sl + 1 < sizeof(srv)) srv[sl++] = *p++;
        while (*p == ' ') ++p;
        while (*p && *p != ' ' && ml + 1 < sizeof(mnt)) mnt[ml++] = *p++;
        abi::Sqe mq = usr::make_sqe(abi::OpCode::kMount, 0, reinterpret_cast<uintptr_t>(mnt),
                                    static_cast<uint32_t>(ml), 0, 162);
        mq.aux[0] = reinterpret_cast<uintptr_t>(srv);
        mq.aux[1] = ml > 0 ? sl : 0;
        const int32_t r = usr::ring_call(ring, mq);
        sh_print(ring, cons_fd, shm_id, shm_buf, (r == abi::kErrOk) ? "[sh] mount OK\n" : "[sh] mount FAIL\n");
    } else if (starts_with(cmd, "umount ")) {
        const char* mnt = cmd + 7;
        size_t ml = 0;
        while (mnt[ml] != '\0') ++ml;
        const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmount, 0,
                                                             reinterpret_cast<uintptr_t>(mnt),
                                                             static_cast<uint32_t>(ml), 0, 163));
        sh_print(ring, cons_fd, shm_id, shm_buf, (r == abi::kErrOk) ? "[sh] umount OK\n" : "[sh] umount FAIL\n");
    } else if (cmd_eq(cmd, "ls -l") || cmd_eq(cmd, "ls -l /fs")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/fs/lsl");
    } else if (starts_with(cmd, "chmod ") || starts_with(cmd, "stat ")) {
        char resp[128]{};
        fs_ctl_cmd(ring, shm_id, shm_buf, cmd, resp, sizeof(resp));
        sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] ");
        sh_print(ring, cons_fd, shm_id, shm_buf, resp);
        sh_print(ring, cons_fd, shm_id, shm_buf, "\n");
    } else if (starts_with(cmd, "touch ") && cmd[6] != '\0') {
        const int32_t fd = open_retry(ring, cmd + 6, abi::kOpenWrite | abi::kOpenCreate);
        if (fd >= 0) usr::close(ring, fd);
        sh_print(ring, cons_fd, shm_id, shm_buf, fd >= 0 ? "[sh] touch OK\n" : "[sh] touch FAIL\n");
    } else if (cmd_eq(cmd, "id")) {
        const int32_t cur = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, 0xFFFFFFFFu, 0, 0, 0, 188));
        pos = 0;
        pos = usr::append_str(line, pos, "[sh] uid=");
        pos = usr::append_uint(line, pos, static_cast<uint32_t>(cur) & 0xFFFFu);
        pos = usr::append_str(line, pos, " gid=");
        pos = usr::append_uint(line, pos, (static_cast<uint32_t>(cur) >> 16) & 0xFFFFu);
        pos = usr::append_str(line, pos, "\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "su ") && cmd[3] != '\0') {
        const uint32_t u = parse_u32(cmd + 3);
        const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, u, 0, 0, u, 189));
        sh_print(ring, cons_fd, shm_id, shm_buf, r == abi::kErrOk ? "[sh] su OK\n" : "[sh] su EPERM\n");
    } else if (cmd_eq(cmd, "date")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/rtc");
    } else if (cmd_eq(cmd, "forktest")) {
        run_forktest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "cowtest")) {
        run_cowtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "sigtest")) {
        run_sigtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "history")) {
        const size_t total = g_hist_count;
        const size_t start = (total > 16) ? (total - 16) : 0;
        for (size_t idx = start; idx < total; ++idx) {
            pos = 0;
            pos = usr::append_uint(line, pos, idx + 1);
            pos = usr::append_str(line, pos, " ");
            pos = usr::append_str(line, pos, g_history[idx % 16]);
            line[pos++] = '\n';
            line[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, line);
        }
        g_last_status = 0;
    } else if (cmd_eq(cmd, "true")) {
        g_last_status = 0;
    } else if (cmd_eq(cmd, "false")) {
        g_last_status = 1;
    } else if (starts_with(cmd, "sh ") && cmd[3] != '\0') {
        run_script_file(ring, cons_fd, ticks_fd, shm_id, shm_buf, cmd + 3);
    } else if (starts_with(cmd, "source ") && cmd[7] != '\0') {
        run_script_file(ring, cons_fd, ticks_fd, shm_id, shm_buf, cmd + 7);
    } else if (starts_with(cmd, ". ") && cmd[2] != '\0') {
        run_script_file(ring, cons_fd, ticks_fd, shm_id, shm_buf, cmd + 2);
    } else if (cmd_eq(cmd, "test") || starts_with(cmd, "test ") || cmd_eq(cmd, "[") || starts_with(cmd, "[ ")) {
        static ShWords args;
        if (!args.parse(raw) || args.count == 0) {
            g_last_status = 2;
            return;
        }
        char* const* toks = args.words + 1;
        size_t nt = args.count - 1;
        if (cmd[0] == '[') {
            if (nt == 0 || !cmd_eq(toks[nt - 1], "]")) {
                g_last_status = 2;
                return;
            }
            --nt;
        }
        if (nt > 3) {
            g_last_status = 2;
            return;
        }
        bool cond = false;
        auto parse_i32 = [](const char* s) -> int32_t {
            bool neg = false;
            if (*s == '-') { neg = true; ++s; }
            int32_t v = 0;
            while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); ++s; }
            return neg ? -v : v;
        };
        if (nt == 1) {
            cond = (toks[0][0] != '\0');
        } else if (nt == 2) {
            if (cmd_eq(toks[0], "-n")) cond = (toks[1][0] != '\0');
            else if (cmd_eq(toks[0], "-z")) cond = (toks[1][0] == '\0');
            else if (cmd_eq(toks[0], "-f") || cmd_eq(toks[0], "-d") || cmd_eq(toks[0], "-e")) {
                abi::StatInfo st{};
                if (sh_stat_path(ring, toks[1], st) == 0) {
                    if (cmd_eq(toks[0], "-f")) cond = (st.kind == 1);
                    else if (cmd_eq(toks[0], "-d")) cond = (st.kind == 2);
                    else cond = true;
                }
            }
        } else if (nt == 3) {
            if (cmd_eq(toks[1], "=") || cmd_eq(toks[1], "==")) cond = cmd_eq(toks[0], toks[2]);
            else if (cmd_eq(toks[1], "!=")) cond = !cmd_eq(toks[0], toks[2]);
            else if (cmd_eq(toks[1], "-eq")) cond = (parse_i32(toks[0]) == parse_i32(toks[2]));
            else if (cmd_eq(toks[1], "-ne")) cond = (parse_i32(toks[0]) != parse_i32(toks[2]));
            else if (cmd_eq(toks[1], "-lt")) cond = (parse_i32(toks[0]) < parse_i32(toks[2]));
            else if (cmd_eq(toks[1], "-gt")) cond = (parse_i32(toks[0]) > parse_i32(toks[2]));
        }
        g_last_status = cond ? 0 : 1;
    } else if (starts_with(cmd, "source ") && cmd[7] != '\0') {
        run_script_file(ring, cons_fd, ticks_fd, shm_id, shm_buf, cmd + 7);
    } else if (cmd_eq(cmd, "scripttest")) {
        run_scripttest(ring, cons_fd, ticks_fd, shm_id, shm_buf);
    } else if (starts_with(cmd, "ln -s ") && cmd[6] != '\0') {
        char req[64]{};
        size_t rp = usr::append_str(req, 0, "symlink ");
        rp = usr::append_str(req, rp, cmd + 6);
        req[rp] = '\0';
        char resp[64]{};
        fs_ctl_cmd(ring, shm_id, shm_buf, req, resp, sizeof(resp));
        sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] ");
        sh_print(ring, cons_fd, shm_id, shm_buf, resp);
        sh_print(ring, cons_fd, shm_id, shm_buf, "\n");
    } else if (starts_with(cmd, "rmdir ") || starts_with(cmd, "flock ")) {
        char resp[64]{};
        fs_ctl_cmd(ring, shm_id, shm_buf, cmd, resp, sizeof(resp));
        sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] ");
        sh_print(ring, cons_fd, shm_id, shm_buf, resp);
        sh_print(ring, cons_fd, shm_id, shm_buf, "\n");
    } else if (cmd_eq(cmd, "fslocktest")) {
        run_fslocktest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "whoami")) {
        const int32_t cur = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, 0xFFFFFFFFu, 0, 0, 0, 212));
        const uint32_t uid = static_cast<uint32_t>(cur) & 0xFFFFu;
        char uname[24]{};
        if (!lookup_passwd_user(ring, shm_id, shm_buf, nullptr, uid, false, uname, sizeof(uname), nullptr, nullptr)) {
            usr::append_str(uname, 0, uid == 0 ? "root" : "unknown");
        }
        sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] ");
        sh_print(ring, cons_fd, shm_id, shm_buf, uname);
        sh_print(ring, cons_fd, shm_id, shm_buf, "\n");
    } else if (starts_with(cmd, "login ") && cmd[6] != '\0') {
        uint32_t u = 0, g = 0;
        if (lookup_passwd_user(ring, shm_id, shm_buf, cmd + 6, 0, true, nullptr, 0, &u, &g)) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, u, 0, 0, g, 213));
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] login OK\n");
        } else {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] login FAIL\n");
        }
    } else if (starts_with(cmd, "svc ") && cmd[4] != '\0') {
        const int32_t fd = usr::p9_open(ring, "/proc/svc", abi::kOpenWrite);
        if (fd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd),
                                               reinterpret_cast<uintptr_t>(cmd + 4),
                                               static_cast<uint32_t>(usr::cstr_len(cmd + 4)), 0, 214));
            usr::close(ring, fd);
        }
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/svc");
    } else if (cmd_eq(cmd, "svcdtest")) {
        run_svcdtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "nctest")) {
        run_nctest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "mmaptest")) {
        run_mmaptest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "socktest")) {
        run_socktest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "pietest")) {
        run_pietest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "demandtest")) {
        run_demandtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "schedtest")) {
        run_schedtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "nstest")) {
        run_nstest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "rootfstest")) {
        run_rootfstest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "net2test")) {
        run_net2test(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "libctest")) {
        run_libctest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "ext2test")) {
        run_ext2test(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "lspci")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/pci");
    } else if (cmd_eq(cmd, "lsdrv")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/drivers");
    } else if (cmd_eq(cmd, "pcitest")) {
        run_pcitest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "hidtest")) {
        run_hidtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "fbtest")) {
        run_fbtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "ipctest")) {
        run_ipctest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "sync")) {
        // Finish filesystem writeback before flushing the shared block cache.
        auto sync_ctl = [&](const char* path, bool optional = false) {
            const int32_t fd = open_retry(ring, path, abi::kOpenWrite);
            if (fd < 0) return optional && fd == abi::kErrNoEnt;
            static constexpr char request[] = "sync";
            abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd),
                                        reinterpret_cast<uintptr_t>(request), sizeof(request) - 1, 0, 170);
            wr.flags = abi::kSqeFlagWaitReply;
            const int32_t n = ring_call_retry(ring, wr);
            usr::close(ring, fd);
            return n == static_cast<int32_t>(wr.len);
        };
        const bool ext2_ok = sync_ctl("/ext2/.ctl", true);
        const bool kpfs_ok = sync_ctl("/fs/ctl");
        const bool disk_ok = sync_ctl("/dev/blk0.ctl");
        g_last_status = ext2_ok && kpfs_ok && disk_ok ? 0 : 1;
        sh_print(ring, cons_fd, shm_id, shm_buf, g_last_status ? "[sh] sync FAIL\n" : "[sh] sync OK\n");
    } else if (starts_with(cmd, "nice ") && cmd[5] != '\0') {
        bool neg = (cmd[5] == '-');
        const char* p = neg ? cmd + 6 : cmd + 5;
        int32_t v = 0;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); ++p; }
        if (neg) v = -v;
        const int32_t rc = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetPrio, 0, 0, 0, static_cast<uint32_t>(v), 226));
        sh_print(ring, cons_fd, shm_id, shm_buf, (rc == 0) ? "[sh] nice OK\n" : "[sh] nice FAIL\n");
    } else if (cmd_eq(cmd, "rtctest")) {
        run_rtctest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "dmesg")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/klog");
    } else if (cmd_eq(cmd, "syslogtest")) {
        run_syslogtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "uidtest")) {
        run_uidtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "kpfs5test")) {
        run_kpfs5test(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "stattest")) {
        run_stattest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "mounttest")) {
        run_mounttest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "captest")) {
        static constexpr char kMod[] = "hello";
        const int32_t child = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                 reinterpret_cast<uintptr_t>(kMod),
                                                                 sizeof(kMod) - 1,
                                                                 5u | abi::kSpawnNoCaps, 82));
        int32_t exit_code = -1;
        if (child >= 0) {
            exit_code = wait_retry(ring, child);
        }
        pos = 0;
        pos = usr::append_str(line, pos, (exit_code == 0)
            ? "[sh] cap_attenuate OK (sandbox child: dev=EPERM spawn=EPERM bind=EPERM)\n"
            : "[sh] cap_attenuate FAIL\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "ps")) {
        const int32_t pfd = usr::p9_open(ring, "/proc/ps", abi::kOpenRead);
        if (pfd >= 0) {
            char pbuf[256];
            const int32_t n = usr::p9_read(ring, pfd, pbuf, sizeof(pbuf) - 1);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(pfd), 0, 0, 0, 70));
            if (n > 0) {
                pbuf[n] = '\0';
                pos = 0;
                pos = usr::append_str(line, pos, "[sh] ");
                for (int32_t i = 0; i < n && pos + 2 < sizeof(line); ++i) {
                    if (pbuf[i] != '\0') line[pos++] = pbuf[i];
                }
                line[pos++] = '\n';
                line[pos] = '\0';
                sh_print(ring, cons_fd, shm_id, shm_buf, line);
            }
        }
    } else if (cmd_eq(cmd, "bind /my/note /tmp/note")) {
        usr::bind(ring, "/my/note", "/tmp/note");
        cat_path(ring, cons_fd, shm_id, shm_buf, "/my/note");
    } else if (cmd_eq(cmd, "heaptest")) {
        auto* a = static_cast<uint32_t*>(usr::malloc(64));
        auto* b = static_cast<uint32_t*>(usr::malloc(128));
        if (a && b && a != b) {
            a[0] = 0x12345678u;
            b[0] = 0xCAFEBABEu;
            usr::free(a);
            auto* c = static_cast<uint32_t*>(usr::malloc(48));
            if (c == a && b[0] == 0xCAFEBABEu) {
                usr::free(c);
                usr::free(b);
                sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] kmap_heap OK (libusr malloc/free/coalesce)\n");
            }
        }
    } else if (cmd_eq(cmd, "faulttest")) {
        const int32_t cid = usr::spawn(ring, "hello", 1);
        if (cid >= 0) {
            const int32_t code = wait_retry(ring, cid);
            pos = 0;
            pos = usr::append_str(line, pos, "[sh] fault_child reaped (exit=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(code));
            pos = usr::append_str(line, pos, ")\n");
            line[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, line);
        }
    } else if (cmd_eq(cmd, "cat /fs/persist")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/fs/persist");
    } else if (cmd_eq(cmd, "vfstest")) {
        write_path(ring, shm_id, shm_buf, "/fs/alpha.txt", "alpha-block-data");
        write_path(ring, shm_id, shm_buf, "/fs/beta.txt", "beta-block-data");
        cat_path(ring, cons_fd, shm_id, shm_buf, "/fs/beta.txt");
        const int32_t ur = unlink_retry(ring, "/fs/alpha.txt");
        const int32_t after = open_retry(ring, "/fs/alpha.txt", abi::kOpenRead);
        if (ur == 0 && after == abi::kErrNoEnt) {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] vfs_unlink OK (alpha=ENOENT)\n");
        }
    } else if (cmd_eq(cmd, "reaptest")) {
        // Repeated temporary ELF-sized mappings exceed the mac99 heap if not reclaimed.
        constexpr uint32_t kBufferBytes = 256u * 1024u;
        int reaped = 0;
        for (int i = 0; i < 12; ++i) {
            const int32_t cid = usr::spawn(ring, "hello", 2);
            if (cid < 0) break;
            if (wait_retry(ring, cid) == 0) ++reaped;
        }
        int unmapped = 0;
        for (; unmapped < 12; ++unmapped) {
            void* p = usr::map_pages(ring, kBufferBytes);
            if (!p || usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0,
                    reinterpret_cast<uintptr_t>(p), kBufferBytes, 0, 79)) != 0) break;
        }
        if (reaped == 12 && unmapped == 12) {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] reap_stress OK (reaped=12, unmap=OK)\n");
        }
    } else if (cmd_eq(cmd, "polltest")) {
        int32_t pfds[2] = {-1, -1};
        bool out_ok = false, in_ok = false, hup_ok = false;
        if (usr::pipe(ring, pfds) == 0) {
            abi::PollFd p1[2] = {
                {pfds[0], abi::kPollIn, 0},
                {pfds[1], abi::kPollOut, 0},
            };
            const int32_t r1 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kPoll, 0,
                                                                  reinterpret_cast<uintptr_t>(p1), 2, 0, 96));
            out_ok = (r1 == 1 && p1[0].revents == 0 && (p1[1].revents & abi::kPollOut) != 0);

            usr::write(ring, pfds[1], "hi", 2);
            abi::PollFd p2[1] = {{pfds[0], abi::kPollIn, 0}};
            const int32_t r2 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kPoll, 0,
                                                                  reinterpret_cast<uintptr_t>(p2), 1, 0, 97));
            in_ok = (r2 == 1 && (p2[0].revents & abi::kPollIn) != 0);

            char tmp[4];
            usr::read(ring, pfds[0], tmp, 2);
            usr::close(ring, pfds[1]);
            abi::PollFd p3[1] = {{pfds[0], abi::kPollIn, 0}};
            const int32_t r3 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kPoll, 0,
                                                                  reinterpret_cast<uintptr_t>(p3), 1, 0, 98));
            hup_ok = (r3 == 1 && (p3[0].revents & abi::kPollHup) != 0);
            usr::close(ring, pfds[0]);
        }
        pos = 0;
        pos = usr::append_str(line, pos, (out_ok && in_ok && hup_ok)
                                         ? "[sh] poll OK (out=1 in=1 hup=1)\n"
                                         : "[sh] poll FAIL\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "pipetest")) {
        int32_t pfds[2] = {-1, -1};
        if (usr::pipe(ring, pfds) == 0) {
            static constexpr char kPipeMsg[] = "hello-via-kpipe!";
            usr::write(ring, pfds[1], kPipeMsg, sizeof(kPipeMsg) - 1);
            usr::close(ring, pfds[1]);
            char pbuf[64];
            const int32_t n = usr::read(ring, pfds[0], pbuf, sizeof(pbuf) - 1);
            const int32_t eof = usr::read(ring, pfds[0], pbuf, sizeof(pbuf) - 1);
            usr::close(ring, pfds[0]);
            if (n > 0 && eof == 0) {
                pbuf[n] = '\0';
                pos = 0;
                pos = usr::append_str(line, pos, "[sh] pipe_rx=");
                pos = usr::append_str(line, pos, pbuf);
                pos = usr::append_str(line, pos, "\n");
                line[pos] = '\0';
                sh_print(ring, cons_fd, shm_id, shm_buf, line);
            }
        }
    } else if (cmd_eq(cmd, "ticks")) {
        uint64_t t = 0;
        usr::p9_read(ring, ticks_fd, &t, sizeof(t));
        pos = 0;
        pos = usr::append_str(line, pos, "[sh] ticks=");
        pos = usr::append_uint(line, pos, t);
        pos = usr::append_str(line, pos, "\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "audit")) {
        auto check_caps = [&](const char* path, const char* expect) -> bool {
            const int32_t fd = usr::p9_open(ring, path, abi::kOpenRead);
            if (fd < 0) return false;
            char b[128]{};
            const int32_t n = usr::p9_read(ring, fd, b, sizeof(b) - 1);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 99));
            if (n <= 0) return false;
            b[n] = '\0';
            for (int32_t i = 0; i < n; ++i) {
                if (starts_with(b + i, expect)) return true;
            }
            return false;
        };
        const bool ok = check_caps("/proc/0/status", "caps=0x7f") &&
                        check_caps("/proc/1/status", "caps=0x3") &&
                        check_caps("/proc/2/status", "caps=0x6") &&
                        check_caps("/proc/3/status", "caps=0x2") &&
                        check_caps("/proc/4/status", "caps=0xa") &&
                        check_caps("/proc/7/status", "caps=0x70");
        sh_print(ring, cons_fd, shm_id, shm_buf,
                 ok ? "[sh] cap_audit OK (init=0x7f cons=0x3 blk=0x6 fs=0x2 net=0xa sh=0x70)\n"
                    : "[sh] cap_audit FAIL\n");
    } else if (cmd_eq(cmd, "env")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/env");
    } else if (starts_with(cmd, "export ") && cmd[7] != '\0') {
        const char* kv = cmd + 7;
        char ebuf[192]{};
        size_t elen = 0;
        const int32_t rfd = usr::p9_open(ring, "/proc/env", abi::kOpenRead);
        if (rfd >= 0) {
            const int32_t n = usr::p9_read(ring, rfd, ebuf, sizeof(ebuf) - 1);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd), 0, 0, 0, 92));
            if (n > 0) elen = static_cast<size_t>(n);
        }
        if (elen > 0 && elen + 1 < sizeof(ebuf)) ebuf[elen++] = ' ';
        for (size_t i = 0; kv[i] != '\0' && elen + 1 < sizeof(ebuf); ++i) ebuf[elen++] = kv[i];
        ebuf[elen] = '\0';
        const int32_t wfd = usr::p9_open(ring, "/proc/env", abi::kOpenWrite);
        if (wfd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(wfd),
                                               reinterpret_cast<uintptr_t>(ebuf),
                                               static_cast<uint32_t>(elen), 0, 92));
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(wfd), 0, 0, 0, 92));
        }
    } else if (cmd_eq(cmd, "rshtest")) {
        run_rshtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "httptest")) {
        static constexpr char kMod[] = "httpd";
        const int32_t hpid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                reinterpret_cast<uintptr_t>(kMod),
                                                                sizeof(kMod) - 1, 0, 96));
        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 20, 96));
        auto http_get = [&](const char* req, char* out, size_t cap) {
            out[0] = '\0';
            const int32_t cl = open_retry(ring, "/net/tcp/clone", abi::kOpenRead);
            if (cl < 0) return;
            char* s = shm_buf + 2560;
            s[0] = '\0';
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cl), 0, 16, 0, 96);
            rd.flags = abi::kSqeFlagShm;
            rd.aux[0] = shm_id;
            rd.offset = 2560;
            (void)ring_call_retry(ring, rd);
            const uint32_t cid = parse_u32(s);
            char p[48];
            auto mkp = [&](const char* leaf) {
                size_t k = 0;
                k = usr::append_str(p, k, "/net/tcp/");
                k = usr::append_uint(p, k, cid);
                k = usr::append_str(p, k, "/");
                k = usr::append_str(p, k, leaf);
                p[k] = '\0';
            };
            mkp("ctl");
            const int32_t ctl = open_retry(ring, p, abi::kOpenWrite);
            if (ctl >= 0) {
                static constexpr char kConn[] = "connect 127.0.0.1!8081";
                abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(ctl),
                                            reinterpret_cast<uintptr_t>(kConn), sizeof(kConn) - 1, 0, 96);
                (void)ring_call_retry(ring, wr);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ctl), 0, 0, 0, 96));
            }
            mkp("data");
            const int32_t dat = open_retry(ring, p, abi::kOpenRead | abi::kOpenWrite);
            if (dat >= 0) {
                const size_t rlen = usr::cstr_len(req);
                abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dat),
                                            reinterpret_cast<uintptr_t>(req), static_cast<uint32_t>(rlen), 0, 96);
                (void)ring_call_retry(ring, wr);
                for (uint32_t tries = 0; tries < 25; ++tries) {
                    s[0] = '\0';
                    abi::Sqe drd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(dat), 0, static_cast<uint32_t>(cap - 1), 0, 96);
                    drd.flags = abi::kSqeFlagShm;
                    drd.aux[0] = shm_id;
                    drd.offset = 2560;
                    (void)ring_call_retry(ring, drd);
                    if (s[0] != '\0') break;
                    if (tries < 15) {
                        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 96));
                    } else {
                        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10, 96));
                    }
                }
                size_t k = 0;
                while (k + 1 < cap && s[k] != '\0') { out[k] = s[k]; ++k; }
                out[k] = '\0';
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(dat), 0, 0, 0, 96));
            }
            mkp("ctl");
            const int32_t ctl2 = open_retry(ring, p, abi::kOpenWrite);
            if (ctl2 >= 0) {
                static constexpr char kCl[] = "close";
                abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(ctl2),
                                            reinterpret_cast<uintptr_t>(kCl), sizeof(kCl) - 1, 0, 96);
                (void)ring_call_retry(ring, wr);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ctl2), 0, 0, 0, 96));
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cl), 0, 0, 0, 96));
        };
        auto has_sub = [&](const char* hay, const char* pat) -> bool {
            for (size_t i = 0; hay[i] != '\0'; ++i) {
                if (starts_with(hay + i, pat)) return true;
            }
            return false;
        };
        char r1[256], r2[256], r3[128];
        for (uint32_t attempt = 0; attempt < 6; ++attempt) {
            http_get("GET /proc/meminfo HTTP/1.1\r\n\r\n", r1, sizeof(r1));
            if (starts_with(r1, "HTTP/1.1")) break;
            (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 20, 96));
        }
        for (uint32_t attempt = 0; attempt < 3; ++attempt) {
            http_get("GET /fs/persist HTTP/1.1\r\n\r\n", r2, sizeof(r2));
            if (starts_with(r2, "HTTP/1.1")) break;
            (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 20, 96));
        }
        http_get("GET /quit HTTP/1.1\r\n\r\n", r3, sizeof(r3));
        if (!starts_with(r3, "HTTP/1.1") && hpid >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kKill, static_cast<uint32_t>(hpid), 0, 0, 0, 96));
        }
        const int32_t hexit = (hpid >= 0) ? wait_retry(ring, hpid) : -1;
        const bool ok1 = starts_with(r1, "HTTP/1.1 200 OK") && has_sub(r1, "free_pages=");
        const bool ok2 = starts_with(r2, "HTTP/1.1 200 OK") && has_sub(r2, "persistent-disk-ok");
        pos = 0;
        pos = usr::append_str(line, pos, (ok1 && ok2 && hexit == 0)
                                         ? "[sh] httpd OK (meminfo=200 fs=200 exit="
                                         : "[sh] httpd FAIL (exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(hexit >= 0 ? hexit : 99));
        if (!(ok1 && ok2 && hexit == 0)) {
            pos = usr::append_str(line, pos, " r1=");
            pos = usr::append_str(line, pos, r1);
            pos = usr::append_str(line, pos, " r2=");
            pos = usr::append_str(line, pos, r2);
        }
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "svc")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/svc");
    } else if (cmd_eq(cmd, "svctest")) {
        if (write_service_command(ring, shm_id, shm_buf, "/proc/svc", "restart tmpfs-srv") < 0) {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] svc_mgr FAIL\n");
            return;
        }
        tmpfs_pid = -1;  // init now owns the replacement.
        int32_t rfd = abi::kErrNoEnt;
        uint64_t t0 = 0, tcur = 0;
        usr::p9_read(ring, ticks_fd, &t0, sizeof(t0));
        while (rfd < 0) {
            rfd = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
            if (rfd >= 0) break;
            usr::p9_read(ring, ticks_fd, &tcur, sizeof(tcur));
            if (tcur >= t0 + 15) break;
        }
        bool ok = false;
        if (rfd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd), 0, 0, 0, 93));
            const int32_t sfd = usr::p9_open(ring, "/proc/svc", abi::kOpenRead);
            if (sfd >= 0) {
                char* sbuf = shm_buf + 2560;
                sbuf[0] = '\0';
                abi::Sqe srd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(sfd), 0, 190, 0, 94);
                srd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
                srd.aux[0] = shm_id;
                srd.offset = 2560;
                const int32_t sn = usr::ring_call(ring, srd);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(sfd), 0, 0, 0, 94));
                if (sn > 0) {
                    sbuf[sn < 190 ? sn : 190] = '\0';
                    for (int32_t i = 0; i < sn && sbuf[i] != '\0'; ++i) {
                        if (starts_with(sbuf + i, " restarts=1")) {
                            const char next = sbuf[i + sizeof(" restarts=1") - 1];
                            ok = next == '\0' || next == ' ';
                            break;
                        }
                    }
                }
            }
        }
        sh_print(ring, cons_fd, shm_id, shm_buf,
                 ok ? "[sh] svc_mgr OK (/proc/svc restarts=1)\n" : "[sh] svc_mgr FAIL\n");
    } else if (cmd_eq(cmd, "ttytest")) {
        auto ctl_write = [&](const char* s) {
            const int32_t cfd = usr::p9_open(ring, "/dev/consctl", abi::kOpenWrite);
            if (cfd >= 0) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cfd),
                                                   reinterpret_cast<uintptr_t>(s),
                                                   static_cast<uint32_t>(usr::cstr_len(s)), 0, 95));
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cfd), 0, 0, 0, 95));
            }
        };
        // 1. Cooked backspace line editing via /dev/consctl inject.
        ctl_write("inject ab\bc\n");
        char* rbuf = shm_buf + 2560;
        rbuf[0] = '\0';
        abi::Sqe crd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cons_fd), 0, 32, 0, 95);
        crd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        crd.aux[0] = shm_id;
        crd.offset = 2560;
        const int32_t cooked = usr::ring_call(ring, crd);
        const bool edit_ok = cooked == 3 && rbuf[0] == 'a' && rbuf[1] == 'c' && rbuf[2] == '\n';

        // 2. Raw/cooked mode toggle via /dev/consctl.
        ctl_write("baud 115200");
        ctl_write("rawon");
        const int32_t ctl_fd = usr::p9_open(ring, "/dev/consctl", abi::kOpenRead);
        bool raw_ok = false;
        if (ctl_fd >= 0) {
            rbuf[0] = '\0';
            abi::Sqe q = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(ctl_fd), 0, 48, 0, 96);
            q.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
            q.aux[0] = shm_id;
            q.offset = 2560;
            const int32_t n = usr::ring_call(ring, q);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ctl_fd), 0, 0, 0, 96));
            if (n > 0 && n <= 48) {
                rbuf[n] = '\0';
                raw_ok = starts_with(rbuf, "mode=raw") && str_contains(rbuf, "baud=115200");
            }
        }
        ctl_write("rawoff");

        // 3. Foreground task SIGINT via Ctrl-C (/dev/consctl "fg <pid>" + "ctrlc").
        static constexpr char kMod[] = "hello";
        const int32_t child = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                 reinterpret_cast<uintptr_t>(kMod),
                                                                 sizeof(kMod) - 1, 6u, 97));
        int32_t sig_exit = -1;
        if (child >= 0) {
            char fgcmd[24];
            size_t fp = 0;
            fp = usr::append_str(fgcmd, fp, "fg ");
            fp = usr::append_uint(fgcmd, fp, static_cast<uint64_t>(child));
            fgcmd[fp] = '\0';
            ctl_write(fgcmd);
            ctl_write("ctrlc");
            sig_exit = wait_retry(ring, child);
            ctl_write("fg 0");
        }
        // 4. Interactive line editing over /dev/pts/0: Up-arrow history + Left-arrow edit + Tab completion.
        bool lineedit_ok = false;
        char e1_dbg[64]{}, e2_dbg[64]{};
        {
            int32_t pm = open_retry(ring, "/dev/pts/0/master", abi::kOpenRead | abi::kOpenWrite);
            int32_t ps = open_retry(ring, "/dev/pts/0/slave", abi::kOpenRead | abi::kOpenWrite);
            int32_t pc = open_retry(ring, "/dev/pts/0/ctl", abi::kOpenWrite);
            if (pm >= 0 && ps >= 0 && pc >= 0) {
                static constexpr char kRst[] = "reset";
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(pc),
                                                          reinterpret_cast<uintptr_t>(kRst), sizeof(kRst) - 1, 0, 98));
                static constexpr char kTabSeq[] = "hist\t\n";
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(pm),
                                                          reinterpret_cast<uintptr_t>(kTabSeq), sizeof(kTabSeq) - 1, 0, 98));
                read_interactive_line(ring, ps, "/dev/pts/0/ctl", shm_id, shm_buf, "$ ", e1_dbg, sizeof(e1_dbg));

                record_history("hi");
                static constexpr char kHistSeq[] = "\x1b[A\x1b[D!\n";
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(pm),
                                                          reinterpret_cast<uintptr_t>(kHistSeq), sizeof(kHistSeq) - 1, 0, 98));
                read_interactive_line(ring, ps, "/dev/pts/0/ctl", shm_id, shm_buf, "$ ", e2_dbg, sizeof(e2_dbg));
                lineedit_ok = cmd_eq(e1_dbg, "history") && cmd_eq(e2_dbg, "h!i");
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(pc),
                                                          reinterpret_cast<uintptr_t>(kRst), sizeof(kRst) - 1, 0, 98));
            }
            if (pc >= 0) usr::close(ring, pc);
            if (ps >= 0) usr::close(ring, ps);
            if (pm >= 0) usr::close(ring, pm);
        }

        pos = 0;
        pos = usr::append_str(line, pos, (edit_ok && raw_ok && sig_exit == 130 && lineedit_ok)
                                         ? "[sh] tty_sigint OK (edit=ac raw=OK sigint_exit="
                                         : "[sh] tty_sigint FAIL (sigint_exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(sig_exit >= 0 ? sig_exit : 0));
        if (!lineedit_ok) {
            pos = usr::append_str(line, pos, " e1=");
            pos = usr::append_str(line, pos, e1_dbg);
            pos = usr::append_str(line, pos, " e2=");
            pos = usr::append_str(line, pos, e2_dbg);
        }
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "top")) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 99));
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/top");
    } else if (cmd_eq(cmd, "df")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/fs/statfs");
    } else if (cmd_eq(cmd, "mv") || starts_with(cmd, "mv ")) {
        static ShWords args;
        g_last_status = 2;
        if (args.parse(raw) && args.count == 3 && cmd_eq(args.words[0], "mv")) {
            const char* src = args.words[1];
            const char* dst = args.words[2];
            abi::Sqe sq = usr::make_sqe(abi::OpCode::kRename, 0, reinterpret_cast<uintptr_t>(src),
                                        static_cast<uint32_t>(usr::cstr_len(src)), 0, 95);
            sq.aux[0] = reinterpret_cast<uintptr_t>(dst);
            sq.aux[1] = usr::cstr_len(dst);
            g_last_status = ring_call_retry(ring, sq) == 0 ? 0 : 1;
        }
        sh_print(ring, cons_fd, shm_id, shm_buf, g_last_status == 0 ? "[sh] mv OK\n" : "[sh] mv FAIL\n");
    } else if (cmd_eq(cmd, "free")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/meminfo");
    } else if (cmd_eq(cmd, "shmtest")) {
        const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 0, 0, 96));
        const uintptr_t sva = sh_shm_va() + 8192;
        int32_t mr = -1, ur = -1;
        bool rw_ok = false;
        if (sid > 0) {
            mr = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(sid), sva, 4096, 0, 97));
            if (mr == 0) {
                volatile uint32_t* p = reinterpret_cast<volatile uint32_t*>(sva);
                *p = 0xCAFEBABEu;
                rw_ok = (*p == 0xCAFEBABEu);
            }
            ur = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmUnmap, static_cast<uint32_t>(sid), sva, 4096, 0, 98));
        }
        pos = 0;
        pos = usr::append_str(line, pos, (sid > 0 && mr == 0 && rw_ok && ur == 0)
                                         ? "[sh] shm_refcount OK (id=" : "[sh] shm_refcount FAIL (id=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(sid > 0 ? sid : 0));
        pos = usr::append_str(line, pos, " unmap=OK)\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "pwd")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/cwd");
    } else if (starts_with(cmd, "cd ") && cmd[3] != '\0') {
        const char* dir = cmd + 3;
        int32_t r = ring_call_retry(ring, usr::make_sqe(abi::OpCode::kChdir, 0, reinterpret_cast<uintptr_t>(dir),
                                                   static_cast<uint32_t>(usr::cstr_len(dir)), 0, 95));
        if (r < 0) {
            pos = 0;
            pos = usr::append_str(line, pos, "[sh] cd: ");
            pos = usr::append_str(line, pos, dir);
            pos = usr::append_str(line, pos, (r == abi::kErrNoEnt) ? ": no such directory\n" : ": not a directory\n");
            line[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, line);
            g_last_status = 1;
        } else {
            g_last_status = 0;
        }
    } else if (starts_with(cmd, "sleep ") && cmd[6] != '\0') {
        const uint32_t ms = parse_u32(cmd + 6);
        uint64_t t0 = 0, t1 = 0;
        usr::p9_read(ring, ticks_fd, &t0, sizeof(t0));
        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, ms, 94));
        usr::p9_read(ring, ticks_fd, &t1, sizeof(t1));
        pos = 0;
        pos = usr::append_str(line, pos, "[sh] sleep ");
        pos = usr::append_uint(line, pos, ms);
        pos = usr::append_str(line, pos, "ms OK (dt_ticks=");
        pos = usr::append_uint(line, pos, t1 >= t0 ? (t1 - t0) : 0);
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "kill ") && cmd[5] != '\0') {
        const uint32_t pid = parse_u32(cmd + 5);
        const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kKill, pid, 0, 0, 0, 89));
        pos = 0;
        pos = usr::append_str(line, pos, r == 0 ? "[sh] killed pid=" : "[sh] kill FAIL pid=");
        pos = usr::append_uint(line, pos, pid);
        pos = usr::append_str(line, pos, "\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "restarttest")) {
        // Kill live tmpfs-srv (#5), verify /tmp/note is ENOENT, respawn tmpfs-srv, and verify recovery.
        const int32_t kr = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kKill, 5, 0, 0, 0, 89));
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, 5, 0, 0, 0, 90));
        const int32_t dead_fd = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
        static constexpr char kTmpSrv[] = "tmpfs-srv";
        const int32_t new_pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                   reinterpret_cast<uintptr_t>(kTmpSrv),
                                                                   sizeof(kTmpSrv) - 1, abi::kSpawnServer, 91));
        tmpfs_pid = new_pid;
        int32_t rfd = abi::kErrNoEnt;
        uint64_t t0 = 0, tcur = 0;
        usr::p9_read(ring, ticks_fd, &t0, sizeof(t0));
        while (rfd < 0) {
            rfd = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
            if (rfd >= 0) break;
            usr::p9_read(ring, ticks_fd, &tcur, sizeof(tcur));
            if (tcur >= t0 + 10) break;
        }
        bool read_ok = false;
        if (rfd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd), 0, 0, 0, 93));
            static constexpr char kExpected[] = "recovered-tmpfs-ok";
            write_path(ring, shm_id, shm_buf, "/tmp/note", kExpected);
            const int32_t rfd2 = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
            if (rfd2 >= 0) {
                char* buf = shm_buf + 2560;
                buf[0] = '\0';
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd2), 0, 64, 0, 92);
                rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
                rd.aux[0] = shm_id;
                rd.offset = 2560;
                const int32_t n = usr::ring_call(ring, rd);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd2), 0, 0, 0, 93));
                read_ok = n == static_cast<int32_t>(sizeof(kExpected) - 1) && starts_with(buf, kExpected);
            }
        }
        pos = 0;
        pos = usr::append_str(line, pos,
            (kr == 0 && dead_fd == abi::kErrNoEnt && new_pid >= 0 && read_ok)
                ? "[sh] server_restart OK (killed=#5, dead=ENOENT, respawned=#"
                : "[sh] server_restart FAIL (killed=#5, respawned=#");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(new_pid >= 0 ? new_pid : 0));
        pos = usr::append_str(line, pos, ", read=");
        pos = usr::append_str(line, pos, read_ok ? "OK)\n" : "FAIL)\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "watchdogtest")) {
        if (tmpfs_pid <= 0) {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] watchdog FAIL (run restarttest first)\n");
            return;
        }
        // Trigger a real null-pointer page fault inside live tmpfs-srv, detect via kWait(0), and auto-respawn.
        if (write_service_command(ring, shm_id, shm_buf, "/tmp/note", "__CRASH__") != abi::kErrReset) {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] watchdog FAIL (expected server reset)\n");
            return;
        }
        uint32_t crashed_pid = 0;
        uint32_t crashed_code = 0;
        for (uint32_t tries = 0; tries < 16; ++tries) {
            int32_t packed = ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWait, 0, 0, 0, 0, 99));
            if (packed > 0) {
                const uint32_t tid = static_cast<uint32_t>(packed) >> 16;
                const uint32_t code = static_cast<uint32_t>(packed) & 0xFFFFu;
                // kWait(0) can also reap a task that exited before this test.
                if (tid == static_cast<uint32_t>(tmpfs_pid)) {
                    crashed_pid = tid;
                    crashed_code = code;
                    break;
                }
            }
        }
        const int32_t dead_fd = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
        static constexpr char kTmpSrv[] = "tmpfs-srv";
        const int32_t new_pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                   reinterpret_cast<uintptr_t>(kTmpSrv),
                                                                   sizeof(kTmpSrv) - 1, abi::kSpawnServer, 100));
        tmpfs_pid = new_pid;
        int32_t rfd = abi::kErrNoEnt;
        uint64_t t0 = 0, tcur = 0;
        usr::p9_read(ring, ticks_fd, &t0, sizeof(t0));
        while (rfd < 0) {
            rfd = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
            if (rfd >= 0) break;
            usr::p9_read(ring, ticks_fd, &tcur, sizeof(tcur));
            if (tcur >= t0 + 10) break;
        }
        bool io_ok = false;
        if (rfd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd), 0, 0, 0, 101));
            static constexpr char kExpected[] = "watchdog-recovered";
            write_path(ring, shm_id, shm_buf, "/tmp/note", kExpected);
            const int32_t rfd2 = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
            if (rfd2 >= 0) {
                char* buf = shm_buf + 2560;
                buf[0] = '\0';
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd2), 0, 64, 0, 102);
                rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
                rd.aux[0] = shm_id;
                rd.offset = 2560;
                const int32_t n = usr::ring_call(ring, rd);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd2), 0, 0, 0, 103));
                io_ok = n == static_cast<int32_t>(sizeof(kExpected) - 1) && starts_with(buf, kExpected);
            }
        }
        pos = 0;
        pos = usr::append_str(line, pos,
            (crashed_pid > 0 && crashed_code >= 128 && dead_fd == abi::kErrNoEnt && new_pid >= 0 && io_ok)
                ? "[sh] watchdog OK (crashed=#" : "[sh] watchdog FAIL (crashed=#");
        pos = usr::append_uint(line, pos, crashed_pid);
        pos = usr::append_str(line, pos, " exit=");
        pos = usr::append_uint(line, pos, crashed_code);
        pos = usr::append_str(line, pos, " respawned=#");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(new_pid >= 0 ? new_pid : 0));
        pos = usr::append_str(line, pos, " io=");
        pos = usr::append_str(line, pos, io_ok ? "OK)\n" : "FAIL)\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "nslookup") || starts_with(cmd, "nslookup ")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/net/dns");
    } else if (cmd_eq(cmd, "nettest")) {
        auto shm_rd = [&](int32_t fd, char* out, size_t max_len) {
            char* buf = shm_buf + 2560;
            buf[0] = '\0';
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0,
                                        static_cast<uint32_t>(max_len - 1), 0, 51);
            rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
            rd.aux[0] = shm_id;
            rd.offset = 2560;
            usr::ring_call(ring, rd);
            size_t i = 0;
            while (i + 1 < max_len && buf[i] != '\0') { out[i] = buf[i]; ++i; }
            out[i] = '\0';
        };
        auto wr_str = [&](int32_t fd, const char* s) {
            size_t n = usr::cstr_len(s);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd),
                                               reinterpret_cast<uintptr_t>(s), static_cast<uint32_t>(n), 0, 53));
        };
        auto cl_fd = [&](int32_t fd) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 52));
        };

        int32_t tcp_clone = abi::kErrNoEnt;
        while (tcp_clone < 0) tcp_clone = open_retry(ring, "/net/tcp/clone", abi::kOpenRead);
        char cid[16]{};
        shm_rd(tcp_clone, cid, sizeof(cid));
        int32_t tcp_ctl = open_retry(ring, "/net/tcp/0/ctl", abi::kOpenRead | abi::kOpenWrite);
        wr_str(tcp_ctl, "connect 127.0.0.1!80");
        int32_t tcp_data = open_retry(ring, "/net/tcp/0/data", abi::kOpenRead | abi::kOpenWrite);
        wr_str(tcp_data, "GET / HTTP/1.0\r\n\r\n");
        char http_rx[64]{};
        shm_rd(tcp_data, http_rx, sizeof(http_rx));
        wr_str(tcp_ctl, "close");
        cl_fd(tcp_data);
        cl_fd(tcp_ctl);
        cl_fd(tcp_clone);

        int32_t udp_clone = open_retry(ring, "/net/udp/clone", abi::kOpenRead);
        char ucid[16]{};
        shm_rd(udp_clone, ucid, sizeof(ucid));
        int32_t udp_ctl = open_retry(ring, "/net/udp/0/ctl", abi::kOpenRead | abi::kOpenWrite);
        wr_str(udp_ctl, "connect 127.0.0.1!9000");
        int32_t udp_data = open_retry(ring, "/net/udp/0/data", abi::kOpenRead | abi::kOpenWrite);
        wr_str(udp_data, "hello-udp-clone");
        char udp_rx[48]{};
        shm_rd(udp_data, udp_rx, sizeof(udp_rx));
        cl_fd(udp_data);
        cl_fd(udp_ctl);
        cl_fd(udp_clone);

        int32_t w_clone = open_retry(ring, "/net/tcp/clone", abi::kOpenRead);
        char wcid[16]{};
        shm_rd(w_clone, wcid, sizeof(wcid));
        int32_t w_ctl = open_retry(ring, "/net/tcp/0/ctl", abi::kOpenRead | abi::kOpenWrite);
#if defined(KRNL_INTERACTIVE) || defined(KRNL_GUI)
        wr_str(w_ctl, "connect 10.0.2.2!80");
#else
        // QEMU's guestfwd sink accepts the test payload without a host listener.
        wr_str(w_ctl, "connect 10.0.2.100!80");
#endif
        int32_t w_data = open_retry(ring, "/net/tcp/0/data", abi::kOpenRead | abi::kOpenWrite);
        wr_str(w_data, "GET / HTTP/1.0");
        char wctl_st[64]{};
        shm_rd(w_ctl, wctl_st, sizeof(wctl_st));
        wr_str(w_ctl, "close");
        cl_fd(w_data);
        cl_fd(w_ctl);
        cl_fd(w_clone);

        const bool tcp_ok = (cid[0] == '0' && http_rx[9] == '2' && http_rx[10] == '0' && http_rx[11] == '0');
        pos = 0;
        pos = usr::append_str(line, pos, tcp_ok ? "[sh] net_clone OK (tcp=200 udp=" : "[sh] net_clone FAIL (udp=");
        pos = usr::append_str(line, pos, udp_rx);
        pos = usr::append_str(line, pos, " ");
        pos = usr::append_str(line, pos, wctl_st);
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);

        // Plan 9 TCP server socket test: announce 8080 -> connect 127.0.0.1!8080 -> listen -> data exchange.
        int32_t l_clone = open_retry(ring, "/net/tcp/clone", abi::kOpenRead);
        char lcid[16]{};
        shm_rd(l_clone, lcid, sizeof(lcid));
        int32_t l_ctl = open_retry(ring, "/net/tcp/0/ctl", abi::kOpenRead | abi::kOpenWrite);
        wr_str(l_ctl, "announce 8080");
        cl_fd(l_ctl);

        int32_t c_clone = open_retry(ring, "/net/tcp/clone", abi::kOpenRead);
        char ccid[16]{};
        shm_rd(c_clone, ccid, sizeof(ccid));
        int32_t c_ctl = open_retry(ring, "/net/tcp/1/ctl", abi::kOpenRead | abi::kOpenWrite);
        wr_str(c_ctl, "connect 127.0.0.1!8080");
        cl_fd(c_ctl);

        int32_t l_lis = open_retry(ring, "/net/tcp/0/listen", abi::kOpenRead);
        char acc_id[16]{};
        shm_rd(l_lis, acc_id, sizeof(acc_id));
        cl_fd(l_lis);

        int32_t c_data = open_retry(ring, "/net/tcp/1/data", abi::kOpenRead | abi::kOpenWrite);
        int32_t a_data = open_retry(ring, "/net/tcp/2/data", abi::kOpenRead | abi::kOpenWrite);
        wr_str(c_data, "ping-server");
        char srv_rx[32]{};
        shm_rd(a_data, srv_rx, sizeof(srv_rx));
        wr_str(a_data, "pong-client");
        char cli_rx[32]{};
        shm_rd(c_data, cli_rx, sizeof(cli_rx));
        cl_fd(a_data);
        cl_fd(c_data);
        int32_t a_ctl = open_retry(ring, "/net/tcp/2/ctl", abi::kOpenWrite);
        wr_str(a_ctl, "close");
        cl_fd(a_ctl);
        int32_t c_ctl2 = open_retry(ring, "/net/tcp/1/ctl", abi::kOpenWrite);
        wr_str(c_ctl2, "close");
        cl_fd(c_ctl2);
        int32_t l_ctl2 = open_retry(ring, "/net/tcp/0/ctl", abi::kOpenWrite);
        wr_str(l_ctl2, "close");
        cl_fd(l_ctl2);
        cl_fd(c_clone);
        cl_fd(l_clone);

        pos = 0;
        pos = usr::append_str(line, pos, (acc_id[0] == '2' && cmd_eq(srv_rx, "ping-server") && cmd_eq(cli_rx, "pong-client"))
                                         ? "[sh] tcp_listen OK (accepted=" : "[sh] tcp_listen FAIL (accepted=");
        pos = usr::append_str(line, pos, acc_id);
        pos = usr::append_str(line, pos, " rx=");
        pos = usr::append_str(line, pos, srv_rx);
        pos = usr::append_str(line, pos, " reply=");
        pos = usr::append_str(line, pos, cli_rx);
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "fstest")) {
        auto call_mkdir = [&](const char* path) -> int32_t {
            int32_t r = ring_call_retry(ring, usr::make_sqe(abi::OpCode::kMkdir, 0,
                                                       reinterpret_cast<uintptr_t>(path),
                                                       static_cast<uint32_t>(usr::cstr_len(path)), 0, 70));
            return r;
        };
        auto call_stat = [&](const char* path, abi::StatInfo* st) -> int32_t {
            abi::Sqe sqe = usr::make_sqe(abi::OpCode::kStat, 0,
                                         reinterpret_cast<uintptr_t>(path),
                                         static_cast<uint32_t>(usr::cstr_len(path)), 0, 71);
            sqe.aux[0] = reinterpret_cast<uintptr_t>(st);
            return ring_call_retry(ring, sqe);
        };

        call_mkdir("/fs/sub");
        abi::StatInfo dir_st{};
        call_stat("/fs/sub", &dir_st);

        int32_t wfd = open_retry(ring, "/fs/sub/big", abi::kOpenWrite | abi::kOpenCreate);
        for (size_t i = 0; i < 1200; ++i) shm_buf[2048 + i] = 'x';
        shm_buf[2048 + 0] = 'A';
        shm_buf[2048 + 600] = 'B';
        shm_buf[2048 + 1199] = 'Z';
        abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(wfd), 0, 1200, 0, 72);
        wr.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        wr.aux[0] = shm_id;
        wr.offset = 2048;
        const int32_t written = ring_call_retry(ring, wr);
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(wfd), 0, 0, 0, 73));

        abi::StatInfo file_st{};
        call_stat("/fs/sub/big", &file_st);

        int32_t rfd = open_retry(ring, "/fs/sub/big", abi::kOpenRead);
        for (size_t i = 0; i < 1200; ++i) shm_buf[2048 + i] = 0;
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd), 0, 1200, 0, 74);
        rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        rd.aux[0] = shm_id;
        rd.offset = 2048;
        const int32_t bytes_read = ring_call_retry(ring, rd);
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd), 0, 0, 0, 75));

        const bool data_ok = (written == static_cast<int32_t>(wr.len) && bytes_read == static_cast<int32_t>(rd.len) &&
                              dir_st.kind == 2 && file_st.kind == 1 && file_st.size == 1200 &&
                              file_st.blocks == 3 && shm_buf[2048] == 'A' &&
                              shm_buf[2048 + 600] == 'B' && shm_buf[2048 + 1199] == 'Z');

        int32_t cfd = open_retry(ring, "/fs/cache", abi::kOpenRead);
        char* stats = shm_buf + 2560;
        abi::Sqe crd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cfd), 0, 48, 0, 76);
        crd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        crd.aux[0] = shm_id;
        crd.offset = 2560;
        const int32_t stats_bytes = ring_call_retry(ring, crd);
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cfd), 0, 0, 0, 77));

        const bool stats_ok = stats_bytes > 0 && static_cast<uint32_t>(stats_bytes) <= crd.len;
        if (stats_ok) stats[stats_bytes] = '\0';

        pos = 0;
        pos = usr::append_str(line, pos, (data_ok && stats_ok)
                                         ? "[sh] kpfs_v3 OK (dir=2 big=1200B/3blk "
                                         : "[sh] kpfs_v3 FAIL (");
        pos = usr::append_str(line, pos, stats_ok ? stats : "/fs/cache read failed");
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "echo ") && cmd[5] != '\0') {
        g_last_status = sh_echo(ring, cons_fd, shm_id, shm_buf, raw);
    } else if (cmd[0] != '\0') {
        const char* ext_cmd = cmd;
        char prog[64]{};
        size_t plen = 0;
        while (ext_cmd[plen] != '\0' && ext_cmd[plen] != ' ' && ext_cmd[plen] != '\t' && plen + 1 < sizeof(prog)) {
            prog[plen] = ext_cmd[plen];
            ++plen;
        }
        prog[plen] = '\0';
        if (cmd_eq(prog, "shift")) {
            size_t n = 1;
            const char* sp = ext_cmd + plen;
            while (*sp == ' ' || *sp == '\t') ++sp;
            if (*sp >= '0' && *sp <= '9') {
                n = 0;
                while (*sp >= '0' && *sp <= '9') { n = n * 10 + static_cast<size_t>(*sp - '0'); ++sp; }
            }
            if (n > g_pos_argc) {
                g_last_status = 1;
            } else {
                for (size_t a = n; a < g_pos_argc; ++a) {
                    for (size_t k = 0; k < sizeof(g_pos_args[0]); ++k) g_pos_args[a - n][k] = g_pos_args[a][k];
                }
                g_pos_argc -= n;
                g_last_status = 0;
            }
            return;
        }
        if (cmd_eq(prog, "unset")) {
            const char* up = ext_cmd + plen;
            while (*up == ' ' || *up == '\t') ++up;
            char key[32]{};
            size_t kl = 0;
            while (*up != '\0' && *up != ' ' && *up != '\t' && kl + 1 < sizeof(key)) key[kl++] = *up++;
            key[kl] = '\0';
            if (kl > 0) {
                char ebuf[192]{}, nbuf[192]{};
                size_t elen = 0, nlen = 0;
                const int32_t rfd = usr::p9_open(ring, "/proc/env", abi::kOpenRead);
                if (rfd >= 0) {
                    const int32_t n = usr::p9_read(ring, rfd, ebuf, sizeof(ebuf) - 1);
                    usr::close(ring, rfd);
                    if (n > 0) elen = static_cast<size_t>(n);
                }
                size_t p = 0;
                while (p < elen) {
                    while (p < elen && ebuf[p] == ' ') ++p;
                    size_t st = p;
                    while (p < elen && ebuf[p] != ' ' && ebuf[p] != '\n') ++p;
                    size_t tl = p - st;
                    if (tl == 0) continue;
                    bool is_key = (tl > kl && ebuf[st + kl] == '=');
                    if (is_key) {
                        for (size_t m = 0; m < kl; ++m) if (ebuf[st + m] != key[m]) { is_key = false; break; }
                    }
                    if (!is_key) {
                        if (nlen > 0 && nlen + 1 < sizeof(nbuf)) nbuf[nlen++] = ' ';
                        for (size_t m = 0; m < tl && nlen + 1 < sizeof(nbuf); ++m) nbuf[nlen++] = ebuf[st + m];
                    }
                }
                const int32_t wfd = usr::p9_open(ring, "/proc/env", abi::kOpenWrite);
                if (wfd >= 0) {
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(wfd),
                                                       reinterpret_cast<uintptr_t>(nbuf),
                                                       static_cast<uint32_t>(nlen), 0, 267));
                    usr::close(ring, wfd);
                }
            }
            g_last_status = 0;
            return;
        }
        if (cmd_eq(prog, "set") && starts_with(ext_cmd + plen, " --")) {
            const char* ap = ext_cmd + plen + 3;
            g_pos_argc = 0;
            while (*ap != '\0' && g_pos_argc < 9) {
                while (*ap == ' ' || *ap == '\t') ++ap;
                if (*ap == '\0') break;
                size_t al = 0;
                while (*ap != '\0' && *ap != ' ' && *ap != '\t' && al + 1 < sizeof(g_pos_args[0])) {
                    g_pos_args[g_pos_argc][al++] = *ap++;
                }
                g_pos_args[g_pos_argc][al] = '\0';
                ++g_pos_argc;
            }
            g_last_status = 0;
            return;
        }
        if (cmd_eq(prog, "read")) {
            const char* rp = ext_cmd + plen;
            while (*rp == ' ' || *rp == '\t') ++rp;
            char vname[32]{};
            size_t vl = 0;
            while (*rp != '\0' && *rp != ' ' && *rp != '\t' && *rp != '<' && vl + 1 < sizeof(vname)) vname[vl++] = *rp++;
            vname[vl] = '\0';
            while (*rp == ' ' || *rp == '\t') ++rp;
            const char* in_path = nullptr;
            char ipbuf[64]{};
            if (*rp == '<') {
                ++rp;
                while (*rp == ' ' || *rp == '\t') ++rp;
                size_t il = 0;
                while (*rp != '\0' && *rp != ' ' && *rp != '\t' && il + 1 < sizeof(ipbuf)) ipbuf[il++] = *rp++;
                ipbuf[il] = '\0';
                if (il == 0 || (*rp != '\0' && !sh_space(*rp))) {
                    g_last_status = 2;
                    return;
                }
                in_path = ipbuf;
            }
            char val[96]{};
            size_t val_len = 0;
            if (in_path) {
                const int32_t ifd = open_retry(ring, in_path, abi::kOpenRead);
                if (ifd < 0) {
                    g_last_status = 1;
                    return;
                }
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(ifd), 0, sizeof(val) - 1, 0, 265);
                rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
                rd.aux[0] = shm_id;
                rd.offset = 2560;
                const int32_t n = ring_call_retry(ring, rd);
                usr::close(ring, ifd);
                if (n <= 0 || static_cast<uint32_t>(n) > rd.len) {
                    g_last_status = 1;
                    return;
                }
                while (val_len < static_cast<size_t>(n)) {
                    const char c = shm_buf[rd.offset + val_len];
                    if (c == '\0' || c == '\n' || c == '\r') break;
                    val[val_len++] = c;
                }
            } else {
                while (val_len + 1 < sizeof(val)) {
                    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cons_fd), 0, 1, 0, 266);
                    rd.flags = abi::kSqeFlagShm; rd.aux[0] = shm_id; rd.offset = 2560;
                    int32_t rr = ring_call_retry(ring, rd);
                    if (rr <= 0) {
                        g_last_status = 1;
                        return;
                    }
                    char c = shm_buf[2560];
                    if (c == '\n' || c == '\r') break;
                    val[val_len++] = c;
                }
            }
            val[val_len] = '\0';
            if (vl > 0) {
                char ecmd[144]{};
                size_t ep = usr::append_str(ecmd, 0, "export ");
                ep = usr::append_str(ecmd, ep, vname);
                ecmd[ep++] = '=';
                ep = usr::append_str(ecmd, ep, val);
                ecmd[ep] = '\0';
                run_cmd_single(ring, cons_fd, ticks_fd, shm_id, shm_buf, ecmd);
            }
            g_last_status = 0;
            return;
        }
        if (const ShFunc* fn = func_find(prog)) {
            char saved_args[9][48]{};
            const size_t saved_argc = g_pos_argc;
            for (size_t a = 0; a < saved_argc; ++a) {
                for (size_t k = 0; k < sizeof(saved_args[0]); ++k) saved_args[a][k] = g_pos_args[a][k];
            }
            g_pos_argc = 0;
            const char* ap = ext_cmd + plen;
            while (*ap != '\0' && g_pos_argc < 9) {
                while (*ap == ' ' || *ap == '\t') ++ap;
                if (*ap == '\0') break;
                size_t al = 0;
                while (*ap != '\0' && *ap != ' ' && *ap != '\t' && al + 1 < sizeof(g_pos_args[0])) {
                    g_pos_args[g_pos_argc][al++] = *ap++;
                }
                g_pos_args[g_pos_argc][al] = '\0';
                ++g_pos_argc;
            }
            run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, fn->body);
            g_pos_argc = saved_argc;
            for (size_t a = 0; a < saved_argc; ++a) {
                for (size_t k = 0; k < sizeof(saved_args[0]); ++k) g_pos_args[a][k] = saved_args[a][k];
            }
            return;
        }
        g_last_status = sh_run_pipeline(ring, cons_fd, shm_id, shm_buf, raw, false);
        if (g_last_status == 127) {
            pos = 0;
            pos = usr::append_str(line, pos, "[sh] unknown command: ");
            pos = usr::append_str(line, pos, cmd);
            pos = usr::append_str(line, pos, " (try 'help')\n");
            line[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, line);
        }
    }
}

void run_cmd_chain(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
                   uint32_t shm_id, char* shm_buf, const char* cmdline) {
    auto find_kw = [](const char* s, const char* kw) -> const char* {
        const size_t kl = usr::cstr_len(kw);
        for (size_t i = 0; s[i] != '\0'; ++i) {
            size_t j = 0;
            while (j < kl && s[i + j] == kw[j]) ++j;
            if (j == kl) return s + i;
        }
        return nullptr;
    };

    // Trim leading whitespace.
    while (*cmdline == ' ' || *cmdline == '\t') ++cmdline;
    if (*cmdline == '\0' || *cmdline == '#') return;

    // Shell function definition: <name>() { <body> }
    {
        size_t fn_len = 0;
        while (((cmdline[fn_len] >= 'A' && cmdline[fn_len] <= 'Z') ||
                (cmdline[fn_len] >= 'a' && cmdline[fn_len] <= 'z') ||
                (cmdline[fn_len] >= '0' && cmdline[fn_len] <= '9') ||
                cmdline[fn_len] == '_') && fn_len < 31) {
            ++fn_len;
        }
        if (fn_len > 0 && cmdline[fn_len] == '(' && cmdline[fn_len + 1] == ')') {
            const char* p = cmdline + fn_len + 2;
            while (*p == ' ' || *p == '\t') ++p;
            if (*p == '{') {
                ++p;
                while (*p == ' ' || *p == '\t') ++p;
                const char* end = p;
                const char* close_brace = nullptr;
                while (*end != '\0') {
                    if (*end == '}') close_brace = end;
                    ++end;
                }
                if (close_brace && close_brace > p) {
                    char fname[32]{};
                    for (size_t k = 0; k < fn_len; ++k) fname[k] = cmdline[k];
                    fname[fn_len] = '\0';
                    char fbody[160]{};
                    size_t bl = static_cast<size_t>(close_brace - p);
                    while (bl > 0 && (p[bl - 1] == ' ' || p[bl - 1] == '\t' || p[bl - 1] == ';')) --bl;
                    if (bl >= sizeof(fbody)) bl = sizeof(fbody) - 1;
                    for (size_t k = 0; k < bl; ++k) fbody[k] = p[k];
                    fbody[bl] = '\0';
                    func_define(fname, fbody);
                    g_last_status = 0;
                    return;
                }
            }
        }
    }

    // Inline conditional: if <cond>; then <body1>[; else <body2>]; fi
    if (starts_with(cmdline, "if ")) {
        const char* p_then = find_kw(cmdline + 3, "; then ");
        const char* p_fi   = find_kw(cmdline + 3, "; fi");
        if (p_then && p_fi && p_then < p_fi) {
            char cond_buf[160]{};
            size_t cl = static_cast<size_t>(p_then - (cmdline + 3));
            if (cl >= sizeof(cond_buf)) cl = sizeof(cond_buf) - 1;
            for (size_t k = 0; k < cl; ++k) cond_buf[k] = cmdline[3 + k];
            cond_buf[cl] = '\0';
            run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, cond_buf);

            const char* body_start = p_then + 7;
            const char* p_else = find_kw(body_start, "; else ");
            char branch[160]{};
            const char* bsrc = nullptr;
            size_t blen = 0;
            if (g_last_status == 0) {
                bsrc = body_start;
                blen = static_cast<size_t>(((p_else && p_else < p_fi) ? p_else : p_fi) - body_start);
            } else if (p_else && p_else < p_fi) {
                bsrc = p_else + 7;
                blen = static_cast<size_t>(p_fi - bsrc);
            }
            if (bsrc && blen > 0) {
                if (blen >= sizeof(branch)) blen = sizeof(branch) - 1;
                for (size_t k = 0; k < blen; ++k) branch[k] = bsrc[k];
                branch[blen] = '\0';
                run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, branch);
            }
            return;
        }
    }

    // Inline loop: for <var> in <w1> <w2> ...; do <body>; done
    if (starts_with(cmdline, "for ")) {
        const char* p = cmdline + 4;
        while (*p == ' ' || *p == '\t') ++p;
        char var_name[32]{};
        size_t vl = 0;
        while (*p != '\0' && *p != ' ' && *p != '\t' && vl + 1 < sizeof(var_name)) var_name[vl++] = *p++;
        var_name[vl] = '\0';
        while (*p == ' ' || *p == '\t') ++p;
        const char* p_do   = find_kw(p, "; do ");
        const char* p_done = find_kw(p, "; done");
        if (vl > 0 && starts_with(p, "in ") && p_do && p_done && p_do < p_done) {
            const char* list_p = p + 3;
            char body_buf[160]{};
            size_t bl = static_cast<size_t>(p_done - (p_do + 5));
            if (bl >= sizeof(body_buf)) bl = sizeof(body_buf) - 1;
            for (size_t k = 0; k < bl; ++k) body_buf[k] = p_do[5 + k];
            body_buf[bl] = '\0';

            while (list_p < p_do) {
                while (list_p < p_do && (*list_p == ' ' || *list_p == '\t')) ++list_p;
                if (list_p >= p_do) break;
                char item[48]{};
                size_t il = 0;
                while (list_p < p_do && *list_p != ' ' && *list_p != '\t' && il + 1 < sizeof(item)) {
                    item[il++] = *list_p++;
                }
                item[il] = '\0';
                char exp_cmd[96]{};
                size_t ep = 0;
                ep = usr::append_str(exp_cmd, ep, "export ");
                ep = usr::append_str(exp_cmd, ep, var_name);
                exp_cmd[ep++] = '=';
                ep = usr::append_str(exp_cmd, ep, item);
                exp_cmd[ep] = '\0';
                run_cmd_single(ring, cons_fd, ticks_fd, shm_id, shm_buf, exp_cmd);
                run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, body_buf);
            }
            return;
        }
    }

    // Inline case: case <word> in <pat>) <body> ;; ... esac
    if (starts_with(cmdline, "case ")) {
        const char* p_in   = find_kw(cmdline + 5, " in ");
        const char* p_esac = find_kw(cmdline + 5, " esac");
        if (p_in && p_esac && p_in < p_esac) {
            char raw_w[64]{};
            size_t wl = static_cast<size_t>(p_in - (cmdline + 5));
            while (wl > 0 && (cmdline[5 + wl - 1] == ' ' || cmdline[5 + wl - 1] == '\t')) --wl;
            if (wl >= sizeof(raw_w)) wl = sizeof(raw_w) - 1;
            for (size_t k = 0; k < wl; ++k) raw_w[k] = cmdline[5 + k];
            raw_w[wl] = '\0';
            char word[64]{};
            expand_vars(ring, shm_id, shm_buf, raw_w, word, sizeof(word));

            auto pat_match = [](const char* pat, const char* str) -> bool {
                if (pat[0] == '*' && pat[1] == '\0') return true;
                size_t pl = usr::cstr_len(pat);
                size_t sl = usr::cstr_len(str);
                if (pl > 0 && pat[pl - 1] == '*') {
                    if (sl < pl - 1) return false;
                    for (size_t k = 0; k < pl - 1; ++k) if (pat[k] != str[k]) return false;
                    return true;
                }
                if (pl > 0 && pat[0] == '*') {
                    if (sl < pl - 1) return false;
                    for (size_t k = 0; k < pl - 1; ++k) if (pat[1 + k] != str[sl - (pl - 1) + k]) return false;
                    return true;
                }
                return cmd_eq(pat, str);
            };

            const char* p = p_in + 4;
            while (p < p_esac) {
                while (p < p_esac && (*p == ' ' || *p == '\t' || *p == ';')) ++p;
                if (p >= p_esac) break;
                const char* rparen = p;
                while (rparen < p_esac && *rparen != ')') ++rparen;
                if (rparen >= p_esac) break;
                const char* body_start = rparen + 1;
                const char* semi2 = body_start;
                while (semi2 + 1 < p_esac && !(semi2[0] == ';' && semi2[1] == ';')) ++semi2;
                const char* body_end = (semi2 + 1 < p_esac && semi2[0] == ';' && semi2[1] == ';') ? semi2 : p_esac;

                // Test '|'-separated alternatives in [p, rparen).
                bool matched = false;
                const char* ap = p;
                while (ap < rparen && !matched) {
                    const char* bar = ap;
                    while (bar < rparen && *bar != '|') ++bar;
                    char alt[48]{};
                    size_t al = static_cast<size_t>(bar - ap);
                    while (al > 0 && (ap[al - 1] == ' ' || ap[al - 1] == '\t')) --al;
                    size_t lead = 0;
                    while (lead < al && (ap[lead] == ' ' || ap[lead] == '\t')) ++lead;
                    size_t cl = al - lead;
                    if (cl >= sizeof(alt)) cl = sizeof(alt) - 1;
                    for (size_t k = 0; k < cl; ++k) alt[k] = ap[lead + k];
                    alt[cl] = '\0';
                    if (pat_match(alt, word)) matched = true;
                    ap = (bar < rparen) ? (bar + 1) : rparen;
                }
                if (matched) {
                    char body_buf[160]{};
                    size_t bl = static_cast<size_t>(body_end - body_start);
                    if (bl >= sizeof(body_buf)) bl = sizeof(body_buf) - 1;
                    for (size_t k = 0; k < bl; ++k) body_buf[k] = body_start[k];
                    body_buf[bl] = '\0';
                    run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, body_buf);
                    return;
                }
                p = (body_end + 1 < p_esac && body_end[0] == ';' && body_end[1] == ';') ? (body_end + 2) : p_esac;
            }
            return;
        }
    }

    // Inline loop: while <cond>; do <body>; done
    if (starts_with(cmdline, "while ")) {
        const char* p_do   = find_kw(cmdline + 6, "; do ");
        const char* p_done = find_kw(cmdline + 6, "; done");
        if (p_do && p_done && p_do < p_done) {
            char cond_buf[160]{};
            size_t cl = static_cast<size_t>(p_do - (cmdline + 6));
            if (cl >= sizeof(cond_buf)) cl = sizeof(cond_buf) - 1;
            for (size_t k = 0; k < cl; ++k) cond_buf[k] = cmdline[6 + k];
            cond_buf[cl] = '\0';
            char body_buf[160]{};
            size_t bl = static_cast<size_t>(p_done - (p_do + 5));
            if (bl >= sizeof(body_buf)) bl = sizeof(body_buf) - 1;
            for (size_t k = 0; k < bl; ++k) body_buf[k] = p_do[5 + k];
            body_buf[bl] = '\0';
            for (int iter = 0; iter < 64; ++iter) {
                run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, cond_buf);
                if (g_last_status != 0) break;
                run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, body_buf);
            }
            return;
        }
    }

    size_t i = 0;
    int prev_op = 0; // 0 = start, 1 = ';', 2 = '&&', 3 = '||'
    while (cmdline[i] != '\0') {
        while (cmdline[i] == ' ' || cmdline[i] == '\t') ++i;
        if (cmdline[i] == '\0' || cmdline[i] == '#') break;
        char seg[160]{};
        size_t sl = 0;
        int next_op = 0;
        bool sq = false, dq = false;
        int paren = 0;
        while (cmdline[i] != '\0') {
            const char quote = sq ? '\'' : dq ? '"' : '\0';
            if (cmdline[i] == '\\' && sh_quoted_escape(quote, cmdline[i + 1])) {
                if (sl + 2 < sizeof(seg)) { seg[sl++] = cmdline[i]; seg[sl++] = cmdline[i + 1]; }
                i += 2;
                continue;
            }
            if (cmdline[i] == '\'' && !dq) { sq = !sq; }
            else if (cmdline[i] == '"' && !sq) { dq = !dq; }
            else if (!sq && cmdline[i] == '(') { ++paren; }
            else if (!sq && cmdline[i] == ')' && paren > 0) { --paren; }
            if (!sq && !dq && paren == 0) {
                if (cmdline[i] == ';') { next_op = 1; ++i; break; }
                if (cmdline[i] == '&' && cmdline[i + 1] == '&') { next_op = 2; i += 2; break; }
                if (cmdline[i] == '|' && cmdline[i + 1] == '|') { next_op = 3; i += 2; break; }
            }
            if (sl + 1 < sizeof(seg)) seg[sl++] = cmdline[i];
            ++i;
        }
        while (sl > 0 && (seg[sl - 1] == ' ' || seg[sl - 1] == '\t')) --sl;
        seg[sl] = '\0';
        const bool should_run = (prev_op == 0 || prev_op == 1 ||
                                 (prev_op == 2 && g_last_status == 0) ||
                                 (prev_op == 3 && g_last_status != 0));
        if (should_run && sl > 0) {
            char expanded[192], plain[sizeof(expanded)];
            expand_vars(ring, shm_id, shm_buf, seg, expanded, sizeof(expanded), true);
            const char* src = expanded;
            char* dst = plain;
            if (!sh_word(src, dst, false)) { g_last_status = 2; return; }
            *dst = '\0';
            run_cmd_single(ring, cons_fd, ticks_fd, shm_id, shm_buf, plain, expanded);
        }
        prev_op = next_op;
    }
}

void run_cmd(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
             uint32_t shm_id, char* shm_buf, const char* cmd) {
    static char pfx[160];
    size_t pos = 0;
    pos = usr::append_str(pfx, pos, "[sh] $ ");
    pos = usr::append_str(pfx, pos, cmd);
    pos = usr::append_str(pfx, pos, "\n");
    pfx[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, pfx);
    record_history(cmd);
    run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, cmd);
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    static abi::IoRing ring;
    usr::ring_init(ring);
    usr::init_heap(&ring);

    int32_t cons_fd = abi::kErrNoEnt;
    while (cons_fd < 0) cons_fd = usr::p9_open(ring, "/dev/cons", abi::kOpenRead | abi::kOpenWrite);
    const int32_t ticks_fd = usr::p9_open(ring, "/dev/ticks", abi::kOpenRead);

    const int32_t shm_id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 0, 0, 10));
    const uintptr_t shm_va = sh_shm_va();
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(shm_id), shm_va, 4096, 0, 11));
    char* shm_buf = reinterpret_cast<char*>(shm_va);

    const int32_t tx_shm_id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 0, 0, 12));
    if (tx_shm_id > 0) {
        const uintptr_t tx_va = shm_va + 4096;
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(tx_shm_id), tx_va, 4096, 0, 13)) == 0) {
            g_tx_shm_id = static_cast<uint32_t>(tx_shm_id);
            g_tx_shm_buf = reinterpret_cast<char*>(tx_va);
        }
    }

    const int32_t env_init_fd = usr::p9_open(ring, "/proc/env", abi::kOpenWrite);
    if (env_init_fd >= 0) {
        static constexpr char kDefEnv[] = "PATH=/ext2/bin:/fs/bin:/boot TMPDIR=/ext2/tmp";
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(env_init_fd),
                                           reinterpret_cast<uintptr_t>(kDefEnv),
                                           sizeof(kDefEnv) - 1, 0, 14));
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(env_init_fd), 0, 0, 0, 14));
    }

    // Check /proc/args for CLI modes: "sh -c <cmd>", "sh --pty <slave>", or "sh <script>".
    char cli_args[128]{};
    {
        const int32_t afd = usr::p9_open(ring, "/proc/args", abi::kOpenRead);
        if (afd >= 0) {
            const int32_t an = usr::p9_read(ring, afd, cli_args, sizeof(cli_args) - 1);
            usr::close(ring, afd);
            if (an > 0) cli_args[an] = '\0';
        }
    }
    const char* argp = cli_args;
    while (*argp == ' ' || *argp == '\t') ++argp;
    // Skip argv[0] ("sh") if present.
    if (argp[0] == 's' && argp[1] == 'h' && (argp[2] == ' ' || argp[2] == '\t' || argp[2] == '\0')) {
        argp += 2;
        while (*argp == ' ' || *argp == '\t') ++argp;
    }

    if (starts_with(argp, "-c ") && argp[3] != '\0') {
        run_cmd_chain(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, argp + 3);
        usr::queue_close(ring, ticks_fd, 60);
        usr::queue_close(ring, cons_fd, 61);
        usr::queue_exit(ring, static_cast<uint32_t>(g_last_status));
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }
    if (starts_with(argp, "--pty ") && argp[6] != '\0') {
        g_interactive = true;
        const int32_t pfd = open_retry(ring, argp + 6, abi::kOpenRead | abi::kOpenWrite);
        if (pfd >= 0) {
            usr::close(ring, cons_fd);
            cons_fd = pfd;
        }
        char pty_ctl[48]{};
        size_t pcl = usr::cstr_len(argp + 6);
        if (pcl > 5 && cmd_eq(argp + 6 + pcl - 5, "slave") && pcl < sizeof(pty_ctl)) {
            for (size_t k = 0; k < pcl - 5; ++k) pty_ctl[k] = argp[6 + k];
            size_t cp = usr::append_str(pty_ctl, pcl - 5, "ctl");
            pty_ctl[cp] = '\0';
        }
        g_ctl_path = pty_ctl[0] ? pty_ctl : "";
        sh_print(ring, cons_fd, static_cast<uint32_t>(shm_id), shm_buf,
                 "krnl sh (type 'help' or 'exit')\n");
        for (;;) {
            char rx_cmd[128]{};
            const size_t rn = read_interactive_line(ring, cons_fd, pty_ctl,
                                                    static_cast<uint32_t>(shm_id), shm_buf, "$ ",
                                                    rx_cmd, sizeof(rx_cmd));
            if (cmd_eq(rx_cmd, "exit") || cmd_eq(rx_cmd, "quit")) break;
            if (rn > 0) {
                record_history(rx_cmd);
                run_cmd_chain(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, rx_cmd);
            }
        }
        usr::queue_close(ring, ticks_fd, 60);
        usr::queue_close(ring, cons_fd, 61);
        usr::queue_exit(ring, 0);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }
    if (argp[0] == '/') {
        char spath[64]{};
        size_t sl = 0;
        while (argp[sl] != '\0' && argp[sl] != ' ' && argp[sl] != '\t' && sl + 1 < sizeof(spath)) {
            spath[sl] = argp[sl];
            ++sl;
        }
        spath[sl] = '\0';
        const char* ap = argp + sl;
        g_pos_argc = 0;
        while (*ap != '\0' && g_pos_argc < 9) {
            while (*ap == ' ' || *ap == '\t') ++ap;
            if (*ap == '\0') break;
            size_t al = 0;
            while (*ap != '\0' && *ap != ' ' && *ap != '\t' && al + 1 < sizeof(g_pos_args[0])) {
                g_pos_args[g_pos_argc][al++] = *ap++;
            }
            g_pos_args[g_pos_argc][al] = '\0';
            ++g_pos_argc;
        }
        run_script_file(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, spath);
        usr::queue_close(ring, ticks_fd, 60);
        usr::queue_close(ring, cons_fd, 61);
        usr::queue_exit(ring, static_cast<uint32_t>(g_last_status));
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

#ifdef KRNL_INTERACTIVE
    g_interactive = true;
    sh_print(ring, cons_fd, static_cast<uint32_t>(shm_id), shm_buf,
             "\n[sh] krnl planB interactive shell (type 'help', or 'exit' to shutdown)\n");
    for (;;) {
        char rx_cmd[128]{};
        const size_t rn = read_interactive_line(ring, cons_fd, "/dev/consctl",
                                                static_cast<uint32_t>(shm_id), shm_buf, "krnl$ ",
                                                rx_cmd, sizeof(rx_cmd));
        if (cmd_eq(rx_cmd, "exit") || cmd_eq(rx_cmd, "quit")) {
            sh_print(ring, cons_fd, static_cast<uint32_t>(shm_id), shm_buf, "[sh] exit 0\n");
            break;
        }
        if (rn > 0) {
            run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, rx_cmd);
        }
    }
#else
    // Execute built-in Plan 9 shell session commands.
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ls");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /fs/ls");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "mounts");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/bus");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/pci");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /etc/motd");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /etc/version");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo hello from planB tmpfs! > /tmp/note");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /tmp/note");
    for (int tries = 0; tries < 600; ++tries) {
        const int32_t mfd = usr::p9_open(ring, "/net/mac", abi::kOpenRead);
        if (mfd >= 0) { usr::close(ring, mfd); break; }
        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10, 15));
    }
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /net/mac");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /net/dhcp");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /net/arp");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ping 10.0.2.2");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /net/tcp");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /net/dns");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /net/ip");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "nettest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ps");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "bind /my/note /tmp/note");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "heaptest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "faulttest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "pipetest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "polltest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo persistent-disk-ok > /fs/persist");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /fs/persist");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo line1 > /fs/log");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo +line2 >> /fs/log");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "mv /fs/log /fs/log2");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /fs/log2");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "df");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "vfstest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "fstest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ls /fs");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ls /fs/sub");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "exectest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "mkdir /fs/bin");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cp /boot/hello /fs/bin/hello");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "exec /fs/bin/hello");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cp /boot/wc /fs/bin/wc");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /etc/motd | wc");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "smptest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "smpschedtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "vmtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "threadtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "mounttest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "stattest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "kpfs5test");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "uidtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "syslogtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "rtctest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "forktest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cowtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "sigtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "scripttest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "fslocktest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "svcdtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "nctest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "mmaptest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "socktest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "pietest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "demandtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "schedtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "nstest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "rootfstest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "net2test");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "libctest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ext2test");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "pcitest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "hidtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "fbtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ipctest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo last-line-ok | tail -n 1");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "captest");

    // Exercise cons-srv RX line ring buffer (/dev/consctl inject -> /dev/cons read -> sh parser).
    const int32_t ctl_fd = open_retry(ring, "/dev/consctl", abi::kOpenWrite);
    if (ctl_fd >= 0) {
        static constexpr char kInj[] = "inject stat /fs/sub\n";
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(ctl_fd),
                                           reinterpret_cast<uintptr_t>(kInj), sizeof(kInj) - 1, 0, 83));
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ctl_fd), 0, 0, 0, 84));
        shm_buf[2560] = '\0';
        abi::Sqe crd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cons_fd), 0, 64, 0, 85);
        crd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        crd.aux[0] = static_cast<uint32_t>(shm_id);
        crd.offset = 2560;
        const int32_t received = usr::ring_call(ring, crd);
        char rx_cmd[64];
        size_t rn = 0;
        while (static_cast<int32_t>(rn) < received && rn + 1 < sizeof(rx_cmd) &&
               shm_buf[2560 + rn] != '\0' && shm_buf[2560 + rn] != '\n') {
            rx_cmd[rn] = shm_buf[2560 + rn];
            ++rn;
        }
        rx_cmd[rn] = '\0';
        if (rn > 0) {
            run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, rx_cmd);
        }
    }
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "reaptest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo multi-proc-pipe! | upper");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo pipe-to-file | upper > /fs/pipeout");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /fs/pipeout");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "hello &");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "wait");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "restarttest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "watchdogtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/time");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "sleep 20");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /proc/7/status");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /proc/7/fds");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "top");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "audit");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "svc");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "svctest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ttytest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "export USER=krnl");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "env");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo hello-grep-ok | grep grep");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo first-line | head -n 1");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo krnl | hexdump -C");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "httptest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "rshtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ls /proc");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ls /dev");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cd /nonexistent");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cd /fs/persist");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cd /fs");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "pwd");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ls");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "free");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "shmtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat persist");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cd ..");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "pwd");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "free");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "shmtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ticks");
    sh_print(ring, cons_fd, static_cast<uint32_t>(shm_id), shm_buf, "[sh] exit 0\n");
#endif

    usr::queue_close(ring, ticks_fd, 60);
    usr::queue_close(ring, cons_fd, 61);
    usr::queue_exit(ring, 0);
    abi::sys_ring_enter(&ring, 0);
    for (;;) {}
}
