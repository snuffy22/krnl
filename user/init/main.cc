// PID 1 system bootstrapper launching servers, filesystems, and shell
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "../common/ring_client.h"

namespace {

uintptr_t init_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000090000ULL;
#elif defined(__powerpc__)
    // mac99 has a 4 MiB user window starting at 0x10000000.
    return 0x10090000U;
#else
    return 0x18000000U;
#endif
}

constexpr int kMaxRingRetries = 2000;
constexpr uint32_t kMaxCrashRestarts = 5;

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

void sleep_ms(abi::IoRing& ring, uint32_t ms) {
    (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, ms, 32), kMaxRingRetries);
}

struct ManagedSvc {
    const char* name;
    uint32_t    caps;
    int32_t     pid;
    uint32_t    crash_count = 0;
    bool        exited_clean = false;
    bool        gave_up = false;
};

bool str_eq(const char* a, const char* b) {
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

int32_t spawn_with_caps(abi::IoRing& ring, const char* name, uint32_t caps, uint32_t op_flags) {
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kSpawn, caps,
                                reinterpret_cast<uintptr_t>(name),
                                static_cast<uint32_t>(usr::cstr_len(name)),
                                op_flags, 10);
    return usr::ring_call(ring, sq);
}

int32_t find_live_pid(abi::IoRing& ring, const char* name, int32_t fallback) {
    const int32_t pfd = open_retry(ring, "/proc/ps", abi::kOpenRead, 200);
    if (pfd < 0) return fallback;
    char buf[256]{};
    const int32_t n = ring_call_retry(ring, usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(pfd),
                                                          reinterpret_cast<uintptr_t>(buf),
                                                          static_cast<uint32_t>(sizeof(buf) - 1), 0, 2),
                                      200);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(pfd), 0, 0, 0, 28));
    if (n <= 0) return fallback;
    buf[n] = '\0';
    // Format: "#<id> <name> <state> ..."
    int32_t found = fallback;
    for (int32_t i = 0; i < n; ++i) {
        if (buf[i] != '#') continue;
        ++i;
        int32_t id = 0;
        while (i < n && buf[i] >= '0' && buf[i] <= '9') {
            id = id * 10 + (buf[i++] - '0');
        }
        while (i < n && buf[i] == ' ') ++i;
        size_t j = 0;
        while (name[j] != '\0' && i + static_cast<int32_t>(j) < n && buf[i + static_cast<int32_t>(j)] == name[j]) {
            ++j;
        }
        if (name[j] == '\0' && i + static_cast<int32_t>(j) < n && buf[i + static_cast<int32_t>(j)] == ' ') {
            const char st = (i + static_cast<int32_t>(j) + 1 < n) ? buf[i + static_cast<int32_t>(j) + 1] : 'Z';
            if (st != 'Z') found = id;
        }
    }
    return found;
}

void supervise_core_svcs(abi::IoRing& ring, ManagedSvc svcs[5], uint32_t& restarts) {
    for (size_t i = 0; i < 5; ++i) {
        if (svcs[i].pid <= 0 || svcs[i].exited_clean || svcs[i].gave_up) continue;
        // Non-blocking WNOHANG poll (op_flags = 1) to check if the server has exited.
        const int32_t w = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait,
                                                             static_cast<uint32_t>(svcs[i].pid),
                                                             0, 0, 1u, 33));
        if (w == abi::kErrAgain || w < 0) continue;
        if (w == 0) {
            // Clean exit (e.g. fs-srv on a diskless system without /dev/blk0): do not respawn.
            svcs[i].pid = -1;
            svcs[i].exited_clean = true;
            continue;
        }
        // Non-zero exit code (crash): apply exponential backoff and cap rapid restarts.
        ++svcs[i].crash_count;
        if (svcs[i].crash_count > kMaxCrashRestarts) {
            svcs[i].pid = -1;
            svcs[i].gave_up = true;
            continue;
        }
        uint32_t backoff_ms = 50u << (svcs[i].crash_count - 1u);
        if (backoff_ms > 1000u) backoff_ms = 1000u;
        sleep_ms(ring, backoff_ms);
        svcs[i].pid = spawn_with_caps(ring, svcs[i].name, svcs[i].caps, abi::kSpawnServer);
        ++restarts;
    }
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    ManagedSvc svcs[5] = {
        {"cons-srv",  abi::kCapConsole | abi::kCapServer, -1},
        {"blk-srv",   abi::kCapBlk | abi::kCapServer,     -1},
        {"fs-srv",    abi::kCapServer,                    -1},
        {"net-srv",   abi::kCapNet | abi::kCapServer,     -1},
        {"tmpfs-srv", abi::kCapServer,                    -1},
    };
    ManagedSvc daemons[14] = {
        {"syslogd",  abi::kCapBind, -1},
        {"httpd",    abi::kCapBind, -1},
        {"rshd",     0u, -1},
        {"ext2-srv", abi::kCapServer, -1},
        {"devmgr",   abi::kCapServer | abi::kCapSpawn, -1},
        {"hid-srv",  abi::kCapConsole | abi::kCapServer, -1},
        {"gpu-srv",  abi::kCapConsole | abi::kCapServer, -1},
        {"snd-srv",  abi::kCapConsole | abi::kCapServer, -1},
        {"fat-srv",  abi::kCapServer, -1},
        {"iso9660-srv", abi::kCapServer, -1},
        {"p9-srv",   abi::kCapBlk | abi::kCapServer, -1},
        {"nfs-srv",  abi::kCapServer, -1},
        {"hfs-srv",  abi::kCapServer, -1},
        {"wm-srv",   abi::kCapConsole | abi::kCapServer, -1},
    };

    // 1. Bring up core user-space servers with least-privilege capability delegation.
    for (size_t i = 0; i < 4; ++i) {
        svcs[i].pid = spawn_with_caps(ring, svcs[i].name, svcs[i].caps, abi::kSpawnServer);
    }

    // 2. On SMP, Core 1 already runs tmpfs-srv (#5); on UP, spawn tmpfs-srv (#5) here.
    const int32_t probe = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
    if (probe >= 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(probe), 0, 0, 0, 11));
        svcs[4].pid = 5;
    } else {
        svcs[4].pid = spawn_with_caps(ring, svcs[4].name, svcs[4].caps, abi::kSpawnServer);
    }

#if defined(KRNL_GUI) || defined(KRNL_INTERACTIVE)
    daemons[3].pid = spawn_with_caps(ring, daemons[3].name, daemons[3].caps, abi::kSpawnServer);
    // Give the disk service time to publish its mount before starting the shell.
    // A missing disk must still leave an interactive console.
    if (daemons[3].pid >= 0) {
        for (unsigned attempt = 0; attempt < 50; ++attempt) {
            const int32_t fd = open_retry(ring, "/ext2/bin", abi::kOpenRead, 8);
            if (fd >= 0) {
                (void)usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose,
                                                       static_cast<uint32_t>(fd), 0, 0, 0, 11));
                break;
            }
            sleep_ms(ring, 20);
        }
    }
#endif

#ifdef KRNL_GUI
    // Graphical desktop/terminal boot: start the devices, then term (-> sh over PTY).
    daemons[5].pid = spawn_with_caps(ring, daemons[5].name, daemons[5].caps, abi::kSpawnServer);
    daemons[6].pid = spawn_with_caps(ring, daemons[6].name, daemons[6].caps, abi::kSpawnServer);
    (void)spawn_with_caps(ring, "term", abi::kCapSpawn | abi::kCapBind, 0);
#else
    // 3. Spawn initial client workloads (hello=#6 + Plan 9 shell sh=#7) in a single atomic ring batch
    // so hello (#6) cannot preempt init and claim PID #7 before sh is spawned on slower targets.
    {
        static constexpr char kHello[] = "hello";
        static constexpr char kSh[] = "sh";
        abi::Sqe s1 = usr::make_sqe(abi::OpCode::kSpawn, abi::kCapSpawn | abi::kCapBind,
                                    reinterpret_cast<uintptr_t>(kHello), sizeof(kHello) - 1, 0, 10);
        abi::Sqe s2 = usr::make_sqe(abi::OpCode::kSpawn, abi::kCapSuper | abi::kCapSpawn | abi::kCapBind,
                                    reinterpret_cast<uintptr_t>(kSh), sizeof(kSh) - 1, 0, 11);
        usr::ring_push(ring, s1);
        usr::ring_push(ring, s2);
        abi::sys_ring_enter(&ring, 0);
        ring.cq_head = ring.cq_tail;
    }
#endif

    // 4. Serve /proc/svc for live service inspection and supervised restarts.
    static constexpr char kSvcPath[] = "/proc/svc";
    const int32_t ep = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                          reinterpret_cast<uintptr_t>(kSvcPath),
                                                          sizeof(kSvcPath) - 1, 0, 12));
    if (ep < 0) {
        usr::queue_exit(ring, 1);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    uint32_t restarts = 0;
    uint32_t read_count = 0;
    abi::IpcMsg msg{};
    char reply_buf[192];
    usr::ShmCache shm_cache{};
    shm_cache.init(init_shm_va());
    bool has_reply = false;
    uint32_t reply_req_id = 0;
    uint32_t reply_status = 0;
    uintptr_t reply_addr = 0;
    uint32_t reply_len = 0;

    for (;;) {
        const int32_t r = usr::ipc_reply_and_recv(ring, static_cast<uint32_t>(ep), &msg,
                                                  has_reply, reply_req_id, reply_status,
                                                  reply_addr, reply_len);
        has_reply = false;
        reply_addr = 0;
        reply_len = 0;
        if (r <= 0) {
            supervise_core_svcs(ring, svcs, restarts);
            continue;
        }

        if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            if ((read_count++ & 255u) == 0u) {
                supervise_core_svcs(ring, svcs, restarts);
            }
            size_t pos = 0;
            for (size_t i = 0; i < 5; ++i) {
                if (i > 0 && pos + 1 < sizeof(reply_buf)) reply_buf[pos++] = ' ';
                pos = usr::append_str(reply_buf, pos, svcs[i].name);
                pos = usr::append_str(reply_buf, pos, ":#");
                pos = usr::append_uint(reply_buf, pos, static_cast<uint64_t>(svcs[i].pid >= 0 ? svcs[i].pid : 0));
            }
            pos = usr::append_str(reply_buf, pos, " restarts=");
            pos = usr::append_uint(reply_buf, pos, restarts);
            for (size_t i = 0; i < 3; ++i) {
                if (daemons[i].pid >= 0 && pos + 20 < sizeof(reply_buf)) {
                    reply_buf[pos++] = ' ';
                    pos = usr::append_str(reply_buf, pos, daemons[i].name);
                    pos = usr::append_str(reply_buf, pos, ":#");
                    pos = usr::append_uint(reply_buf, pos, static_cast<uint64_t>(daemons[i].pid));
                }
            }
            reply_buf[pos] = '\0';
            if (msg.shm_id != 0) {
                char* base = shm_cache.map(ring, msg.shm_id);
                has_reply = true;
                reply_req_id = msg.req_id;
                if (!base) {
                    reply_status = static_cast<uint32_t>(abi::kErrInval);
                } else {
                    char* dst = base + msg.shm_offset;
                    const size_t n = pos < msg.len ? pos : msg.len;
                    for (size_t i = 0; i < n; ++i) dst[i] = reply_buf[i];
                    if (n < msg.len) dst[n] = '\0';
                    reply_status = static_cast<uint32_t>(n);
                }
            } else {
                has_reply = true;
                reply_req_id = msg.req_id;
                reply_addr = reinterpret_cast<uintptr_t>(reply_buf);
                reply_len = static_cast<uint32_t>(pos);
                reply_status = static_cast<uint32_t>(pos);
            }
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
            supervise_core_svcs(ring, svcs, restarts);
            char cmd[64];
            size_t clen = 0;
            if (msg.shm_id != 0) {
                char* base = shm_cache.map(ring, msg.shm_id);
                if (base) {
                    const char* src = base + msg.shm_offset;
                    clen = msg.len < sizeof(cmd) - 1 ? msg.len : sizeof(cmd) - 1;
                    for (size_t i = 0; i < clen; ++i) cmd[i] = src[i];
                }
            } else {
                clen = msg.len < sizeof(cmd) - 1 ? msg.len : sizeof(cmd) - 1;
                for (size_t i = 0; i < clen; ++i) cmd[i] = msg.data[i];
            }
            while (clen > 0 && (cmd[clen - 1] == '\n' || cmd[clen - 1] == '\r' || cmd[clen - 1] == ' ')) {
                --clen;
            }
            cmd[clen] = '\0';

            if (starts_with(cmd, "restart ")) {
                const char* target = cmd + 8;
                for (size_t i = 0; i < 5; ++i) {
                    if (str_eq(svcs[i].name, target)) {
                        if (svcs[i].crash_count >= kMaxCrashRestarts) {
                            sleep_ms(ring, 500u);
                        }
                        const int32_t live_pid = find_live_pid(ring, svcs[i].name, svcs[i].pid);
                        if (live_pid >= 0) {
                            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kKill,
                                                               static_cast<uint32_t>(live_pid), 0, 0, 0, 24));
                            (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWait,
                                                                      static_cast<uint32_t>(live_pid), 0, 0, 0, 25),
                                                  200);
                        }
                        svcs[i].exited_clean = false;
                        svcs[i].gave_up = false;
                        svcs[i].pid = spawn_with_caps(ring, svcs[i].name, svcs[i].caps, abi::kSpawnServer);
                        ++restarts;
                        break;
                    }
                }
            } else if (starts_with(cmd, "start ")) {
                const char* target = cmd + 6;
                for (size_t i = 0; i < sizeof(daemons) / sizeof(daemons[0]); ++i) {
                    if (str_eq(daemons[i].name, target)) {
                        const int32_t live_pid = (daemons[i].pid >= 0)
                                                     ? find_live_pid(ring, daemons[i].name, daemons[i].pid)
                                                     : -1;
                        if (live_pid < 0) {
                            const uint32_t fl = ((daemons[i].caps & abi::kCapServer) != 0) ? abi::kSpawnServer : 0u;
                            daemons[i].pid = spawn_with_caps(ring, daemons[i].name, daemons[i].caps, fl);
                        }
                        break;
                    }
                }
            } else if (starts_with(cmd, "stop ")) {
                const char* target = cmd + 5;
                for (size_t i = 0; i < sizeof(daemons) / sizeof(daemons[0]); ++i) {
                    if (str_eq(daemons[i].name, target)) {
                        if (daemons[i].pid >= 0) {
                            const int32_t live_pid = find_live_pid(ring, daemons[i].name, daemons[i].pid);
                            if (live_pid >= 0) {
                                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kKill,
                                                                   static_cast<uint32_t>(live_pid), 0, 0, 0, 24));
                                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWait,
                                                                          static_cast<uint32_t>(live_pid), 0, 0, 0, 25),
                                                      200);
                            }
                            daemons[i].pid = -1;
                        }
                        break;
                    }
                }
            } else if (starts_with(cmd, "load ")) {
                // Hot-reload a daemon binary from VFS/NFS: "load gpu-srv /nfs/x86/bin/gpu-srv"
                const char* p = cmd + 5;
                char target[32]{};
                size_t ti = 0;
                while (*p && *p != ' ' && ti + 1 < sizeof(target)) target[ti++] = *p++;
                target[ti] = '\0';
                while (*p == ' ') ++p;
                const char* path = p;
                const size_t plen = usr::cstr_len(path);
                for (size_t i = 0; plen > 0 && i < sizeof(daemons) / sizeof(daemons[0]); ++i) {
                    if (!str_eq(daemons[i].name, target)) continue;
                    if (daemons[i].pid >= 0) {
                        const int32_t live_pid = find_live_pid(ring, daemons[i].name, daemons[i].pid);
                        if (live_pid >= 0) {
                            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kKill,
                                                               static_cast<uint32_t>(live_pid), 0, 0, 0, 24));
                            (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWait,
                                                                      static_cast<uint32_t>(live_pid), 0, 0, 0, 25),
                                                  200);
                        }
                        daemons[i].pid = -1;
                    }
                    abi::StatInfo st{};
                    abi::Sqe sq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(path),
                                                static_cast<uint32_t>(plen), 0, 26);
                    sq.aux[0] = reinterpret_cast<uintptr_t>(&st);
                    const int32_t sr = ring_call_retry(ring, sq);
                    const size_t total = (sr == 0 && st.kind == 1) ? st.size : 0;
                    if (total >= 52) {
                        const size_t map_len = (total + 4095u) & ~size_t(4095u);
                        uint64_t mapped_va = 0;
                        abi::Sqe msq = usr::make_sqe(abi::OpCode::kMap, 0, 0, static_cast<uint32_t>(map_len),
                                                     abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 27);
                        msq.aux[0] = reinterpret_cast<uintptr_t>(&mapped_va);
                        if (usr::ring_call(ring, msq) == 0 && mapped_va != 0) {
                            auto* elf_buf = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(mapped_va));
                            const int32_t efd = open_retry(ring, path, abi::kOpenRead);
                            static int32_t s_rshm = -1;
                            static char* s_rbuf = nullptr;
                            if (s_rshm < 0) {
                                s_rshm = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096u, 0, 27));
                                if (s_rshm > 0) s_rbuf = shm_cache.map(ring, static_cast<uint32_t>(s_rshm));
                            }
                            const int32_t rshm = s_rshm;
                            char* rbuf = s_rbuf;
                            if (efd >= 0 && rbuf != nullptr) {
                                size_t off = 0;
                                bool ok = true;
                                while (off < total) {
                                    size_t chunk = total - off;
                                    if (chunk > 1024) chunk = 1024;
                                    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(efd),
                                                                0, static_cast<uint32_t>(chunk), 0, 28);
                                    rd.flags = abi::kSqeFlagShm;
                                    rd.aux[0] = static_cast<uint32_t>(rshm);
                                    rd.offset = 0;
                                    rd.aux[1] = off;
                                    const int32_t rr = ring_call_retry(ring, rd);
                                    if (rr <= 0) { ok = false; break; }
                                    const size_t got = (static_cast<size_t>(rr) < chunk) ? static_cast<size_t>(rr) : chunk;
                                    for (size_t bi = 0; bi < got; ++bi) elf_buf[off + bi] = static_cast<uint8_t>(rbuf[bi]);
                                    off += got;
                                }
                                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose,
                                                                   static_cast<uint32_t>(efd), 0, 0, 0, 29));
                                if (ok) {
                                    const uint32_t sfl = abi::kSpawnElfBuf |
                                        (((daemons[i].caps & abi::kCapServer) != 0) ? abi::kSpawnServer : 0u);
                                    abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, daemons[i].caps,
                                                                reinterpret_cast<uintptr_t>(elf_buf),
                                                                static_cast<uint32_t>(total), sfl, 30);
                                    daemons[i].pid = usr::ring_call(ring, sp);
                                }
                            } else if (efd >= 0) {
                                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose,
                                                                   static_cast<uint32_t>(efd), 0, 0, 0, 29));
                            }
                            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, mapped_va,
                                                               static_cast<uint32_t>(map_len), 0, 31));
                        }
                    }
                    break;
                }
            }
            if (msg.req_id != 0) {
                has_reply = true;
                reply_req_id = msg.req_id;
                reply_status = static_cast<uint32_t>(msg.len);
            }
        } else if (msg.req_id != 0) {
            has_reply = true;
            reply_req_id = msg.req_id;
            reply_status = abi::kErrOk;
        }
    }
}
