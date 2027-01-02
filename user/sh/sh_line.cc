// Plan 9 shell: sh_line
// Copyright (C) 2026-2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "sh_internal.h"

namespace sh_int {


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

int32_t ring_call_retry(abi::IoRing& ring, const abi::Sqe& sq, int max_tries) {
    int32_t r = abi::kErrAgain;
    for (int i = 0; i < max_tries; ++i) {
        r = usr::ring_call(ring, sq);
        if (r != abi::kErrAgain) return r;
        // A yield returns at once on an idle CPU: after a few, wait for real time to pass.
        if (i >= kYieldRetries) usr::sleep_ms(ring, 10);
        else if (i >= 1) (void)usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 0));
    }
    return abi::kErrAgain;
}

int32_t open_retry(abi::IoRing& ring, const char* path, uint32_t flags, int max_tries) {
    return ring_call_retry(ring, usr::make_sqe(abi::OpCode::kOpen, 0,
                                               reinterpret_cast<uintptr_t>(path),
                                               static_cast<uint32_t>(usr::cstr_len(path)),
                                               flags, 1),
                           max_tries);
}

int32_t read_retry(abi::IoRing& ring, int32_t fd, void* buf, size_t len, int max_tries) {
    return ring_call_retry(ring, usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd),
                                               reinterpret_cast<uintptr_t>(buf),
                                               static_cast<uint32_t>(len), 0, 2),
                           max_tries);
}

int32_t unlink_retry(abi::IoRing& ring, const char* path, int max_tries) {
    return ring_call_retry(ring, usr::make_sqe(abi::OpCode::kUnlink, 0,
                                               reinterpret_cast<uintptr_t>(path),
                                               static_cast<uint32_t>(usr::cstr_len(path)),
                                               0, 908),
                           max_tries);
}

int32_t wait_retry(abi::IoRing& ring, int32_t tid, int max_tries) {
    return ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(tid), 0, 0, 0, 906),
                           max_tries);
}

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

size_t job_add(int32_t pid, const char* cmd) {
    size_t n = 0;
    while (n < g_jobs.size() && g_jobs[n].pid != 0) ++n;
    if (n == g_jobs.size() && !g_jobs.push(Job{})) return 0;
    Job& j = g_jobs[n];
    j.pid = pid, j.code = -1;
    if (!j.cmd.assign(cmd, usr::cstr_len(cmd))) return j.pid = 0, 0;
    return n + 1;
}

// Notices which jobs have ended.
void jobs_poll(abi::IoRing& ring) {
    const auto ended = [&](int32_t pid, int32_t& code) {
        code = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(pid), 0, 0, abi::kWaitNoHang, 906));
        if (code < 0 && code != abi::kErrAgain) code = 127; // somebody else has waited for it
        return code >= 0;
    };
    int32_t code = 0;
    for (Job& j : g_jobs) if (j.pid != 0 && j.code < 0 && ended(j.pid, code)) j.code = code;
    for (size_t i = 0; i < g_job_parts.size();) {
        if (!ended(g_job_parts[i], code)) { ++i; continue; }
        g_job_parts[i] = g_job_parts[g_job_parts.size() - 1];
        g_job_parts.pop();
    }
}

int32_t job_wait(abi::IoRing& ring, Job& j) {
    const int32_t code = j.code >= 0 ? j.code : wait_retry(ring, j.pid);
    j.pid = 0;
    return code;
}

// The job with this number, without one the last.
Job* job_number(const char* arg) {
    while (*arg == ' ' || *arg == '%') ++arg;
    if (*arg != '\0') {
        uint32_t n = 0;
        for (; *arg >= '0' && *arg <= '9' && n < 100000u; ++arg) n = n * 10u + static_cast<uint32_t>(*arg - '0');
        return *arg == '\0' && n >= 1 && n <= g_jobs.size() && g_jobs[n - 1].pid != 0 ? &g_jobs[n - 1] : nullptr;
    }
    for (size_t i = g_jobs.size(); i > 0; --i) if (g_jobs[i - 1].pid != 0) return &g_jobs[i - 1];
    return nullptr;
}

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

extern "C" void thread_test_worker(uintptr_t arg) {
    auto* st = reinterpret_cast<ThreadTestState*>(arg);
    abi::IoRing ring;
    usr::ring_init(ring);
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
    const uint32_t slot = __atomic_fetch_add(&st->done, 1u, __ATOMIC_RELAXED);
    usr::thread_exit(ring, &st->exited[slot]);
}

uint32_t parse_u32(const char* s) {
    uint32_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
    }
    return v;
}

[[gnu::noinline]] void run_mounttest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    char srv_ls[128]{};
    const int32_t sfd = open_retry(ring, "/srv", abi::kOpenRead);
    if (sfd >= 0) {
        int32_t n = read_retry(ring, sfd, srv_ls, sizeof(srv_ls) - 1);
        if (n > 0) srv_ls[n] = '\0';
        usr::close(ring, sfd);
    }
    static constexpr char kMntDisk[] = "/mnt/disk";
    static constexpr char kSrvExt2[] = "/srv/ext2";
    abi::Sqe m1 = usr::make_sqe(abi::OpCode::kMount, 0, reinterpret_cast<uintptr_t>(kMntDisk),
                                sizeof(kMntDisk) - 1, 0, 164);
    m1.aux[0] = reinterpret_cast<uintptr_t>(kSrvExt2);
    m1.aux[1] = sizeof(kSrvExt2) - 1;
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
    const int32_t tfd = open_retry(ring, "/mnt/note/note", abi::kOpenRead);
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
             ok ? "[sh] srv_mount OK (srv=ext2,tmpfs mount_read=OK umount=ENOENT)\n"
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

// Logs in to "rshd --once" over loopback telnet and drives the PTY-backed sh: line editing,
// an external ELF with PTY stdin/stdout and Ctrl-D, then "exit" closing the connection.
[[gnu::noinline]] void run_rshtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "rshd";
    static constexpr char kArgs[] = "rshd --once --port 2324 --password selftest";
    abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, abi::kCapSuper | abi::kCapSpawn | abi::kCapBind,
                                reinterpret_cast<uintptr_t>(kMod), sizeof(kMod) - 1, 0, 175);
    sp.aux[0] = reinterpret_cast<uintptr_t>(kArgs);
    sp.aux[1] = sizeof(kArgs) - 1;
    const int32_t tid = usr::ring_call(ring, sp);

    static char rx[4096];
    size_t rx_len = 0, mark = 0;
    int32_t cfd = -1, dfd = -1;
    bool closed = false;
    const char* stage = "connect";
    auto pause = [&]() { (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10, 176)); };
    auto io = [&](abi::OpCode op, int32_t fd, uint32_t len) {
        abi::Sqe sq = usr::make_sqe(op, static_cast<uint32_t>(fd), 0, len, 0, 177);
        sq.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        sq.aux[0] = shm_id;
        sq.offset = 2560;
        return usr::ring_call(ring, sq);
    };
    auto send = [&](const char* msg, size_t n) {
        for (size_t i = 0; i < n; ++i) shm_buf[2560 + i] = msg[i];
        mark = rx_len;
        return io(abi::OpCode::kWrite, dfd, static_cast<uint32_t>(n)) == static_cast<int32_t>(n);
    };
    // Collects the stream with telnet commands removed until `token` shows up after `mark`.
    auto expect = [&](const char* token, uint32_t polls) {
        const size_t tl = usr::cstr_len(token);
        for (uint32_t i = 0; i < polls; ++i) {
            for (size_t k = mark; k + tl <= rx_len; ++k) {
                size_t m = 0;
                while (m < tl && rx[k + m] == token[m]) ++m;
                if (m == tl) {
                    mark = k + tl;
                    return true;
                }
            }
            if (closed) return false;
            const int32_t r = io(abi::OpCode::kRead, dfd, 1024);
            if (r > 0) {
                for (int32_t k = 0; k < r; ++k) {
                    const uint8_t c = static_cast<uint8_t>(shm_buf[2560 + k]);
                    if (c == 0xFF && k + 2 < r && static_cast<uint8_t>(shm_buf[2561 + k]) >= 251) k += 2;
                    else if (rx_len + 1 < sizeof(rx)) rx[rx_len++] = static_cast<char>(c);
                }
                continue;
            }
            if (r != abi::kErrAgain) closed = true;
            pause();
        }
        return false;
    };
    auto drop = [&]() {
        if (dfd >= 0) usr::close(ring, dfd);
        if (cfd >= 0) usr::close(ring, cfd);
        cfd = dfd = -1;
    };
    // rshd may still be starting: a loopback connect only reaches it once the port is announced.
    for (int attempt = 0; tid >= 0 && attempt < 20 && !(dfd >= 0 && expect("Password: ", 100)); ++attempt) {
        drop();
        rx_len = mark = 0;
        closed = false;
        cfd = open_retry(ring, "/dev/net/tcp/clone", abi::kOpenRead);
        if (cfd < 0) break;
        if (io(abi::OpCode::kRead, cfd, 16) <= 0) continue;
        const uint32_t cid = parse_u32(shm_buf + 2560);
        char path[32];
        (void)usr::fmt_buf(path, "/dev/net/tcp/%u/ctl", cid);
        const int32_t ctl_fd = open_retry(ring, path, abi::kOpenWrite);
        if (ctl_fd >= 0) {
            static constexpr char kConn[] = "connect 127.0.0.1!2324";
            (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(ctl_fd),
                                                      reinterpret_cast<uintptr_t>(kConn), sizeof(kConn) - 1, 0, 178));
            usr::close(ring, ctl_fd);
        }
        (void)usr::fmt_buf(path, "/dev/net/tcp/%u/data", cid);
        dfd = open_retry(ring, path, abi::kOpenRead | abi::kOpenWrite);
    }

    // Programs from files carry the name of their argv[0]: the wc under test adds to the count.
    auto live_programs = [&]() {
        static char ps[4096];
        const int32_t fd = usr::p9_open(ring, "/proc/ps", abi::kOpenRead);
        const int32_t n = (fd >= 0) ? usr::p9_read(ring, fd, ps, sizeof(ps) - 1) : -1;
        if (fd >= 0) usr::close(ring, fd);
        ps[n > 0 ? n : 0] = '\0';
        uint32_t count = 0;
        for (const char* q = ps; *q; ++q) count += starts_with(q, " wc ") && q[4] != 'Z';
        return count;
    };
    // An external program only sees PTY input sent after sh switched the line back to cooked mode.
    auto wait_child = [&](uint32_t before) {
        for (int i = 0; i < 500; ++i) {
            if (live_programs() > before) return true;
            pause();
        }
        return false;
    };
    // How often rshd ran, read from its status
    auto switches = [&]() {
        char path[48];
        (void)usr::fmt_buf(path, "/proc/%u/status", static_cast<unsigned>(tid));
        static char status[512];
        const int32_t fd = usr::p9_open(ring, path, abi::kOpenRead);
        const int32_t n = fd >= 0 ? usr::p9_read(ring, fd, status, sizeof(status) - 1) : -1;
        if (fd >= 0) usr::close(ring, fd);
        status[n > 0 ? n : 0] = '\0';
        for (const char* q = status; *q; ++q) if (starts_with(q, " sw=")) return parse_u32(q + 4);
        return uint32_t{0};
    };
    char got[64]{};
    bool ok = dfd >= 0 && !closed;
    if (ok) { stage = "login"; ok = send("selftest\r\n", 10) && expect("$ ", 1000); }
    if (ok) {
        stage = "idle"; // nothing to relay, nothing to do
        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 100, 176));
        const uint32_t before = switches();
        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 500, 176));
        ok = before != 0 && switches() - before < 10;
    }
    if (ok) {
        stage = "edit";
        static constexpr char kEdit[] = "echx\x7fo pty-rsh-ok\r";
        ok = send(kEdit, sizeof(kEdit) - 1) && expect("\n[sh] pty-rsh-ok\r\n", 1000) && expect("$ ", 1000);
        if (ok) got[usr::append_str(got, 0, "pty-rsh-ok")] = '\0';
    }
    if (ok) {
        stage = "elf-echo";
        const uint32_t before = live_programs();
        ok = send("/var/tmp/bin/wc\r", 17) && expect("/var/tmp/bin/wc\r\n", 1000);
        if (ok) stage = "elf-spawn", ok = wait_child(before);
        if (ok) {
            stage = "elf-output";
            ok = send("one two\r", 8) && send("\x04", 1) && expect("lines=1 words=2 bytes=8", 1000) &&
                 expect("$ ", 1000);
        }
    }
    if (ok) {
        stage = "exit";
        ok = send("exit\r", 5);
        (void)expect("\x01", 1000); // never sent: returns once rshd closed the connection
        ok = ok && closed;
    }
    drop();
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;
    char out[256];
    size_t pos = usr::fmt_buf(out, "[sh] rshd_pty %s (rx=%s", (ok && rc == 0) ? "OK" : "FAIL", got);
    if (!ok) {
        pos = usr::fmt_append(out, pos, " stage=%s tail=", stage);
        for (size_t k = (rx_len > 120) ? rx_len - 120 : 0; k < rx_len && pos + 16 < sizeof(out); ++k) {
            out[pos++] = (static_cast<uint8_t>(rx[k]) >= 0x20 && static_cast<uint8_t>(rx[k]) < 0x7F) ? rx[k] : '.';
        }
    }
    (void)usr::fmt_append(out, pos, " exit=%u)\n", static_cast<unsigned>(rc >= 0 ? rc : 99));
    sh_print(ring, cons_fd, shm_id, shm_buf, out);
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
    const int32_t sfd = open_retry(ring, "/var/log/syslog", abi::kOpenRead);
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
             ok ? "[sh] klog_syslog OK (klog=OK syslog=/var/log/syslog exit=0)\n"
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
    const bool ok = (str_contains(rbuf, "epoch=") && str_contains(rbuf, "UTC") &&
                     date_str[0] == '2' && date_str[1] == '0' && rc == 142);
    (void)usr::fmt_buf(out, "[sh] rtc_alarm %s (date=%s alarm_exit=%u)\n",
                       ok ? "OK" : "FAIL", date_str, static_cast<unsigned>(rc >= 0 ? rc : 99));
    sh_print(ring, cons_fd, shm_id, shm_buf, out);
}

// hello mode 21 writes 64 console lines in a burst; its exit code counts the writes the kernel refused.
[[gnu::noinline]] void run_constest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf) {
    static constexpr char kMod[] = "hello";
    const int32_t tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                           reinterpret_cast<uintptr_t>(kMod),
                                                           sizeof(kMod) - 1, 21u, 194));
    const int32_t rc = (tid >= 0) ? wait_retry(ring, tid) : -1;
    char out[64];
    (void)usr::fmt_buf(out, "[sh] cons_burst %s (refused=%u)\n",
                       rc == 0 ? "OK" : "FAIL", static_cast<unsigned>(rc >= 0 ? rc : 999));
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
    (void)usr::fmt_buf(out, "[sh] cow_fork %s (faults=%llu exit=%u)\n",
                       (rc == 0 && delta >= 2) ? "OK" : "FAIL",
                       static_cast<unsigned long long>(delta),
                       static_cast<unsigned>(rc >= 0 ? rc : 99));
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
    if (g_pipe_stdout) {
        usr::SharedPage page(ring);
        (void)usr::write_all(ring, 1, s, usr::cstr_len(s), page);
        return;
    }
    const uint32_t sid = (g_tx_shm_id != 0) ? g_tx_shm_id : shm_id;
    char* sbuf = (g_tx_shm_buf != nullptr) ? g_tx_shm_buf : shm_buf;
    size_t idx = 0;
    while (s[idx] != '\0') {
        const size_t off = g_tx_off;
        g_tx_off = (g_tx_off + 256) & 4095; // 16 non-overlapping 256 B chunks matching kServiceQueueCap=16
        // End the write after its last whole line, so other tasks' output lands between lines.
        size_t n = 0, cut = 0;
        while (s[idx + n] != '\0' && n < 240) {
            if (s[idx + n] == '\n') cut = n + 1;
            sbuf[off + n] = s[idx + n];
            ++n;
        }
        if (s[idx + n] != '\0' && cut) n = cut;
        idx += n;
        abi::Sqe zc = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cons_fd),
                                    0, static_cast<uint32_t>(n), 0, 50);
        zc.flags = abi::kSqeFlagShm;
        zc.aux[0] = sid;
        zc.offset = off;
        // Each write waits for its server: 16 queued writes plus the one being transmitted would
        // otherwise reuse a chunk before it is sent, and a full queue must hold sh back.
        zc.flags |= abi::kSqeFlagWaitReply;
        while (zc.len > 0) {
            const int32_t r = usr::ring_call(ring, zc);
            if (r > 0) {
                zc.offset += static_cast<uint32_t>(r);
                zc.len -= static_cast<uint32_t>(r) < zc.len ? static_cast<uint32_t>(r) : zc.len;
            } else if (r == abi::kErrAgain) {
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10, 50));
            } else {
                return; // hung up
            }
        }
    }
}

int32_t list_path(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* path) {
    usr::Vec<char> line;
    (void)line.fmt("[sh] ");
    const size_t start = line.size();
    const int32_t fd = open_retry(ring, path, abi::kOpenRead);
    int32_t n = fd;
    if (fd >= 0) {
        usr::SharedPage page(ring);
        while ((n = page.read(fd, line.size() - start)) > 0)
            if (!line.append(page.data(), static_cast<size_t>(n))) {
                n = abi::kErrNoMem;
                break;
            }
        usr::close(ring, fd);
    }
    if (n < 0) {
        (void)line.resize(start);
        (void)line.fmt("ls: %s: %s", path, n == abi::kErrNoEnt ? "ENOENT" : "cannot read directory");
    } else {
        for (char& c : line)
            if (c == '\0') c = ' ';
        if (g_interactive) {
            // Leave the last column free on an 80-column serial terminal.
            constexpr size_t width = 79;
            size_t row = 0, space = start - 1;
            for (size_t i = start; i < line.size(); ++i) {
                if (line[i] == ' ') space = i;
                if (i >= row + width && space > row) {
                    line[space] = '\n';
                    row = space + 1;
                }
            }
        }
    }
    if (line.push('\n') && line.push('\0')) sh_print(ring, cons_fd, shm_id, shm_buf, line.data());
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
        (void)usr::fmt_buf(line, "[sh] cat: %s: ENOENT\n", path);
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
        return false;
    }
    // Read to the end at an advancing offset into one heap line, printed in a single write so
    // other tasks' console output cannot land between the prefix and the text.
    constexpr uint32_t kChunk = 1024;
    constexpr char kPrefix[] = "[sh] ";
    char* buf = shm_buf + 2560;
    char* text = nullptr;
    size_t len = 0, cap = 0;
    bool ok = true;
    for (uint64_t off = 0;;) {
        buf[0] = '\0';
        abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, kChunk, 0, 51);
        rd.flags = abi::kSqeFlagShm;
        rd.aux[0] = shm_id;
        rd.aux[1] = off;
        rd.offset = 2560;
        const int32_t rn = ring_call_retry(ring, rd);
        if (rn <= 0) {
            ok = rn == 0;
            break;
        }
        const size_t lim = static_cast<size_t>(rn) < kChunk ? static_cast<size_t>(rn) : kChunk;
        size_t n = 0;
        while (n < lim && buf[n] != '\0') ++n;
        const size_t need = sizeof(kPrefix) + len + n + 1; // prefix, text, newline, NUL
        if (need > cap) {
            cap = need * 2;
            char* nb = static_cast<char*>(usr::malloc(cap));
            if (!nb) {
                ok = false;
                break;
            }
            for (size_t k = 0; k < len; ++k) nb[sizeof(kPrefix) - 1 + k] = text[sizeof(kPrefix) - 1 + k];
            usr::free(text);
            text = nb;
        }
        for (size_t k = 0; k < n; ++k) text[sizeof(kPrefix) - 1 + len + k] = buf[k];
        len += n;
        if (n < lim) break; // a NUL ends server text
        off += n;
    }
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 52));
    if (!text) {
        sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] \n");
        return ok;
    }
    for (size_t k = 0; k + 1 < sizeof(kPrefix); ++k) text[k] = kPrefix[k];
    size_t end = sizeof(kPrefix) - 1 + len;
    if (len == 0 || text[end - 1] != '\n') text[end++] = '\n';
    text[end] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, text);
    usr::free(text);
    return ok;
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
                bool append) {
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

void record_history(const char* cmd) {
    if (!cmd || cmd[0] == '\0') return;
    if (g_history[g_hist_count % 16].assign(cmd, usr::cstr_len(cmd))) ++g_hist_count;
}

// One line from the console for the read builtin: typeahead left by the line editor first, then
// interactive reads (parked by cons-srv until a line arrives); the rest of a chunk stays typeahead.
size_t read_console_line(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, char* val,
                         size_t cap) {
    size_t n = 0;
    for (;;) {
        char chunk[32];
        int32_t rc = 0;
        if (g_typeahead_len > 0 && g_typeahead_fd == cons_fd) {
            for (; rc < g_typeahead_len; ++rc) chunk[rc] = g_typeahead[rc];
            g_typeahead_len = 0;
        } else {
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cons_fd), 0, sizeof(chunk), 0, 266);
            rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
            rd.aux[0] = shm_id;
            rd.aux[1] = 1;
            rd.offset = 2560;
            const int32_t r = usr::call_service(ring, rd);
            if (r <= 0) break;
            rc = r > static_cast<int32_t>(sizeof(chunk)) ? static_cast<int32_t>(sizeof(chunk)) : r;
            for (int32_t i = 0; i < rc; ++i) chunk[i] = shm_buf[2560 + i];
        }
        for (int32_t i = 0; i < rc; ++i) {
            if (chunk[i] != '\n' && chunk[i] != '\r') {
                if (n + 1 < cap) val[n++] = chunk[i];
                continue;
            }
            int32_t from = i + 1;
            if (chunk[i] == '\r' && from < rc && chunk[from] == '\n') ++from;
            g_typeahead_len = 0;
            for (; from < rc && g_typeahead_len < static_cast<int32_t>(sizeof(g_typeahead)); ++from)
                g_typeahead[g_typeahead_len++] = chunk[from];
            g_typeahead_fd = cons_fd;
            val[n] = '\0';
            return n;
        }
    }
    val[n] = '\0';
    return n;
}

bool sh_command_separator(char c) { return c == '|' || c == '&' || c == ';'; }

bool sh_completion_separator(char c) {
    return sh_space(c) || sh_command_separator(c) || c == '<' || c == '>';
}

// Keep filesystem matches in byte order regardless of readdir order. Commands
// retain builtin and PATH precedence. A trailing slash only marks a directory.
static void add_completion(usr::Vec<char>& matches, const char* name, size_t size, bool command) {
    const size_t len = size - (name[size - 1] == '/');
    size_t at = 0;
    while (at < matches.size()) {
        const char* other = matches.data() + at;
        const size_t n = usr::cstr_len(other);
        const size_t other_len = n - (other[n - 1] == '/');
        const int cmp = __builtin_memcmp(name, other, len < other_len ? len : other_len);
        if (!cmp && len == other_len) return;
        if (!command && (cmp < 0 || (!cmp && len < other_len))) break;
        at += n + 1;
    }
    const size_t old_size = matches.size();
    if (!matches.resize(old_size + size + 1)) return;
    char* dst = matches.data() + at;
    __builtin_memmove(dst + size + 1, dst, old_size - at);
    __builtin_memcpy(dst, name, size);
    dst[size] = '\0';
}

[[gnu::noinline]] size_t read_interactive_line(abi::IoRing& ring, int32_t cons_fd, const char* ctl_path,
                                               uint32_t shm_id, char* shm_buf, const char* prompt,
                                               ShBuf& line) {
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
    enum class Escape { Text, Esc, Csi, Delete, Unsupported };
    Escape esc = Escape::Text;
    if (!line.reserve(256)) return 0;
    char* out = line.p;
    auto grow = [&](size_t want) {
        if (!line.reserve(want)) return false;
        out = line.p;
        return true;
    };
    out[0] = '\0';

    auto redraw = [&]() {
        ShText rline;
        const size_t plen = usr::cstr_len(prompt);
        if (!rline.reserve(plen + len + 8)) return;
        size_t rp = 0;
        rline.p[rp++] = '\r';
        rp = usr::append_str(rline.p, rp, prompt);
        for (size_t k = 0; k < len; ++k) rline.p[rp++] = out[k];
        rp = usr::append_str(rline.p, rp, "\x1b[K");
        rline.p[rp] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, rline.p);
        if (cur < len) {
            char mv[16];
            (void)usr::fmt_buf(mv, "\x1b[%zuD", utf8::columns(out, len) - utf8::columns(out, cur));
            sh_print(ring, cons_fd, shm_id, shm_buf, mv);
        }
    };

    auto erase_at = [&](size_t at) {
        if (at >= len) return;
        const size_t n = utf8::next(out + at, len - at);
        __builtin_memmove(out + at, out + at + n, len - at - n);
        len -= n;
        out[len] = '\0';
        redraw();
    };

    // Snapshot matching basenames on the first Tab so a displayed trailing
    // slash cannot move the next search into the selected directory.
    static constexpr char kBuiltins[] =
        "ls cat cd pwd echo env export history help ps top free df mounts clear exit ";
    usr::Vec<char> matches;
    size_t next_match = 0, word = 0, replace_from = 0, replace_to = 0;
    bool command = false;
    auto try_tab_complete = [&]() {
        if (matches.empty()) {
            word = cur;
            while (word && !sh_completion_separator(out[word - 1])) --word;
            replace_from = cur;
            while (replace_from > word && out[replace_from - 1] != '/') --replace_from;
            replace_to = cur;
            while (replace_to < len && !sh_completion_separator(out[replace_to]) && out[replace_to] != '/') ++replace_to;
            const bool followed_by_slash = out[replace_to] == '/';

            size_t prev = word;
            while (prev && sh_space(out[prev - 1])) --prev;
            command = !followed_by_slash && replace_from == word && (prev == 0 || sh_command_separator(out[prev - 1]));
            if (command && word == cur) return;
            const size_t prefix_len = cur - replace_from;

            auto append_matches = [&](const char* listing) {
                for (const char* end = listing; *end;) {
                    const char* name = end;
                    while (*end && !sh_space(*end) && *end != '\r') ++end;
                    size_t size = static_cast<size_t>(end - name);
                    if (*end) ++end;
                    if (!size || size < prefix_len || __builtin_memcmp(name, out + replace_from, prefix_len) != 0) continue;
                    const bool directory = name[size - 1] == '/';
                    if ((command && directory) || (followed_by_slash && !directory)) continue;
                    if (followed_by_slash) --size;

                    if (size) add_completion(matches, name, size, command);
                }
            };
            auto append_nul_matches = [&](const char* listing, size_t llen) {
                for (size_t p = 0; p < llen;) {
                    while (p < llen && listing[p] == '\0') ++p;
                    if (p >= llen) break;
                    const size_t start = p;
                    while (p < llen && listing[p] != '\0') ++p;
                    size_t size = p - start;
                    const char* name = listing + start;
                    if (!size || size < prefix_len || __builtin_memcmp(name, out + replace_from, prefix_len) != 0) continue;
                    const bool directory = name[size - 1] == '/';
                    if ((command && directory) || (followed_by_slash && !directory)) continue;
                    if (followed_by_slash) --size;

                    if (size) add_completion(matches, name, size, command);
                }
            };
            auto append_dir = [&](const char* dir) {
                abi::StatInfo info{};
                // Kernel directories such as /boot and / supply listings without stat.
                if (sh_stat_path(ring, dir, info) == 0 && info.kind != 2) return;
                usr::Vec<char> listing;
                if (usr::read_all(ring, dir, listing)) append_nul_matches(listing.data(), listing.size());
            };

            ShText dir;
            if (command) {
                append_matches(kBuiltins);
                ShEnv env;
                for (const char* at = sh_search_path(ring, env);;) {
                    const char* end = at;
                    while (*end && *end != ':') ++end;
                    if (end == at) append_dir(".");
                    else if (dir.assign(at, static_cast<size_t>(end - at))) append_dir(dir.p);
                    if (!*end) break;
                    at = end + 1;
                }
            } else if (replace_from == word) {
                append_dir(".");
            } else if (dir.assign(out + word, replace_from - word)) {
                append_dir(dir.p);
            }
            next_match = 0;
            if (matches.empty()) return;
        }

        const char* match = matches.data() + next_match;
        const size_t size = usr::cstr_len(match);
        bool add_slash = false;
        if (!command && size && matches.size() == size + 1 && match[size - 1] != '/' && out[replace_to] != '/') {
            // NFS entries and symlinks may name directories without a trailing slash.
            ShText path;
            const size_t dir_len = replace_from - word;
            if (path.assign(out + word, dir_len) && path.reserve(dir_len + size + 1)) {
                __builtin_memcpy(path.p + dir_len, match, size + 1);
                abi::StatInfo info{};
                add_slash = sh_stat_path(ring, path.p, info) == 0 && info.kind == 2;
            }
        }
        const size_t new_cur = replace_from + size + add_slash;
        const size_t tail = len - replace_to;
        if (!grow(new_cur + tail + 1)) return;
        __builtin_memmove(out + new_cur, out + replace_to, tail + 1);
        __builtin_memcpy(out + replace_from, match, size);
        if (add_slash) out[new_cur - 1] = '/';
        cur = replace_to = new_cur;
        len = new_cur + tail;
        next_match += size + 1;
        if (next_match == matches.size()) {
            // A unique directory can be completed further on the next Tab.
            if (match == matches.data()) matches.clear();
            next_match = 0;
        }
        redraw();
    };

    bool done = false;
    utf8::Decoder decoder; // of the characters typed
    const bool tty = cons_fd == g_tty_fd;
    while (!done) {
        for (int32_t z = 0; z < 32; ++z) shm_buf[2560 + z] = '\0';
        abi::Sqe crd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cons_fd), 0, 32, 0, 90);
        crd.flags = abi::kSqeFlagShm;
        crd.aux[0] = shm_id;
        crd.aux[1] = 1;
        crd.offset = 2560;
        char rchunk[32];
        int32_t rc = 0;
        if (g_typeahead_len > 0 && g_typeahead_fd == cons_fd) {
            for (; rc < g_typeahead_len; ++rc) rchunk[rc] = g_typeahead[rc];
            g_typeahead_len = 0;
        } else if (tty) {
            // The PTY answers once there is input, or with an error when the session hung up.
            crd.flags |= abi::kSqeFlagWaitReply;
            const int32_t r = usr::call_service(ring, crd);
            if (r < 0) {
                g_input_eof = true;
                len = 0;
                out[0] = '\0';
                break;
            }
            if (r == 0) continue;
            rc = (r > 32) ? 32 : r;
            for (int32_t i = 0; i < rc; ++i) rchunk[i] = shm_buf[2560 + i];
        } else {
            int32_t r = ring_call_retry(ring, crd);
            if (r <= 0 || shm_buf[2560] == '\0') {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 91));
                continue;
            }
            const int32_t lim = (r > 32) ? 32 : r;
            while (rc < lim && shm_buf[2560 + rc] != '\0') {
                rchunk[rc] = shm_buf[2560 + rc];
                ++rc;
            }
        }
        g_typeahead_len = 0;
        int32_t i = 0;
        for (; i < rc && !done; ++i) {
            const char ch = rchunk[i];
            if (ch != '\t') matches.clear();
            if (esc == Escape::Esc) {
                esc = ch == '[' ? Escape::Csi : Escape::Text;
                continue;
            }
            if (esc != Escape::Text) {
                if (ch >= ' ' && ch <= '?') {
                    esc = esc == Escape::Csi && ch == '3' ? Escape::Delete : Escape::Unsupported;
                    continue;
                }
                const Escape sequence = esc;
                esc = Escape::Text;
                if (sequence == Escape::Delete && ch == '~') erase_at(cur);
                if (sequence != Escape::Csi) continue;
                if (ch == 'A') { // Up arrow -> older history
                    const size_t min_h = (g_hist_count > 16) ? (g_hist_count - 16) : 0;
                    if (hist_pos > min_h) {
                        --hist_pos;
                        const char* h = g_history[hist_pos % 16].p;
                        len = 0;
                        if (grow(usr::cstr_len(h) + 1))
                            while (h[len] != '\0') { out[len] = h[len]; ++len; }
                        out[len] = '\0';
                        cur = len;
                        redraw();
                    }
                } else if (ch == 'B') { // Down arrow -> newer history
                    if (hist_pos < g_hist_count) {
                        ++hist_pos;
                        len = 0;
                        if (hist_pos < g_hist_count) {
                            const char* h = g_history[hist_pos % 16].p;
                            if (grow(usr::cstr_len(h) + 1))
                                while (h[len] != '\0') { out[len] = h[len]; ++len; }
                        }
                        out[len] = '\0';
                        cur = len;
                        redraw();
                    }
                } else if (ch == 'C') { // Right arrow
                    if (cur < len) {
                        const size_t n = utf8::next(out + cur, len - cur);
                        cur += n;
                        for (size_t k = utf8::columns(out + cur - n, n); k > 0; --k) sh_print(ring, cons_fd, shm_id, shm_buf, "\x1b[C");
                    }
                } else if (ch == 'D') { // Left arrow
                    if (cur > 0) {
                        const size_t n = utf8::last(out, cur);
                        cur -= n;
                        for (size_t k = utf8::columns(out + cur, n); k > 0; --k) sh_print(ring, cons_fd, shm_id, shm_buf, "\x1b[D");
                    }
                }
                continue;
            }
            if (ch == '\x1b') { esc = Escape::Esc; continue; }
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
            if (ch == 0x04 && tty && len == 0) { // Ctrl-D on an empty line ends the session
                sh_print(ring, cons_fd, shm_id, shm_buf, "exit\n");
                g_input_eof = true;
                done = true;
                break;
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
                if (cur > 0) erase_at(cur -= utf8::last(out, cur));
                continue;
            }
            decoder.feed(ch, [&](uint32_t c) {
                char s[utf8::kMostBytes + 1]{};
                if (c == utf8::kInvalid || utf8::is_control(c)) return;
                const size_t n = utf8::encode(c, s);
                if (!grow(len + n + 1)) return;
                __builtin_memmove(out + cur + n, out + cur, len - cur + 1);
                __builtin_memcpy(out + cur, s, n);
                len += n;
                cur += n;
                if (cur == len) sh_print(ring, cons_fd, shm_id, shm_buf, s);
                else redraw();
            });
        }
        if (done) {
            int32_t from = i + 1;
            if (i < rc && rchunk[i] == '\r' && from < rc && rchunk[from] == '\n') ++from;
            g_typeahead_len = 0;
            for (; from < rc && g_typeahead_len < static_cast<int32_t>(sizeof(g_typeahead)); ++from)
                g_typeahead[g_typeahead_len++] = rchunk[from];
            g_typeahead_fd = cons_fd;
        }
    }
    send_ctl("rawoff");
    return len;
}

[[gnu::noinline]] void sh_set_fg_pid(abi::IoRing& ring, int32_t pid) {
    if (!g_ctl_path || g_ctl_path[0] == '\0') return;
    const int32_t cfd = open_retry(ring, g_ctl_path, abi::kOpenWrite);
    if (cfd < 0) return;
    char msg[24];
    const size_t mp = usr::fmt_buf(msg, "fg %u", static_cast<unsigned>(pid > 0 ? pid : 0));
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cfd),
                                       reinterpret_cast<uintptr_t>(msg), static_cast<uint32_t>(mp), 0, 252));
    usr::close(ring, cfd);
}

// Keys typed ahead of a foreground program belong to it: hand them back to the terminal's input.
[[gnu::noinline]] void sh_return_typeahead(abi::IoRing& ring, int32_t cons_fd) {
    if (g_typeahead_len <= 0 || g_typeahead_fd != cons_fd || !g_ctl_path || g_ctl_path[0] == '\0') return;
    const int32_t cfd = open_retry(ring, g_ctl_path, abi::kOpenWrite);
    if (cfd < 0) return;
    char msg[8 + sizeof(g_typeahead)];
    size_t mp = usr::append_str(msg, 0, "inject ");
    for (int32_t i = 0; i < g_typeahead_len; ++i) msg[mp++] = g_typeahead[i];
    if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cfd),
                                           reinterpret_cast<uintptr_t>(msg), static_cast<uint32_t>(mp), 0, 253)) > 0)
        g_typeahead_len = 0;
    usr::close(ring, cfd);
}

void env_load(abi::IoRing& ring, ShEnv& env) {
    if (usr::read_all(ring, "/proc/env", env)) env.pop(); // the NUL of read_all
}

} // namespace sh_int
