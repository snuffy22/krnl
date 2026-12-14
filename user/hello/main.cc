// Minimal user-space hello world verification program
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "../../include/abi/pci.h"
#include "../common/ring_client.h"

namespace {

alignas(16) uint8_t g_sig_stack[4096];
volatile uint32_t g_sig_usr1 = 0;
volatile uint32_t g_sig_alrm = 0;

void test_sig_handler(uintptr_t sig) {
    if (sig == abi::kSigUsr1) g_sig_usr1 = 1;
    else if (sig == abi::kSigAlrm) g_sig_alrm = 1;
    abi::IoRing sring;
    usr::ring_init(sring);
    usr::ring_push(sring, usr::make_sqe(abi::OpCode::kSigReturn, 0, 0, 0, 0, 99));
    abi::sys_ring_enter(&sring, 0);
    for (;;) {}
}

uintptr_t client_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000080000ULL;
#else
    return 0x10080000U;
#endif
}

[[gnu::noinline]] uint32_t grow_stack_sum(uint32_t depth) {
    volatile uint8_t frame[2048];
    for (size_t i = 0; i < sizeof(frame); i += 512) {
        frame[i] = static_cast<uint8_t>(depth);
    }
    if (depth == 0) {
        return static_cast<uint32_t>(frame[0]);
    }
    const uint32_t sub = grow_stack_sum(depth - 1u);
    return sub + static_cast<uint32_t>(frame[(depth & 3u) * 512u]);
}

uint32_t parse_meminfo_field(abi::IoRing& ring, const char* key) {
    const int32_t fd = usr::p9_open(ring, "/proc/meminfo", abi::kOpenRead);
    if (fd < 0) return 0;
    char buf[160]{};
    const int32_t n = usr::p9_read(ring, fd, buf, sizeof(buf) - 1);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 90));
    if (n <= 0) return 0;
    const size_t klen = usr::cstr_len(key);
    for (int32_t i = 0; i + static_cast<int32_t>(klen) < n; ++i) {
        bool match = true;
        for (size_t j = 0; j < klen; ++j) {
            if (buf[i + static_cast<int32_t>(j)] != key[j]) { match = false; break; }
        }
        if (match) {
            uint32_t v = 0;
            for (int32_t p = i + static_cast<int32_t>(klen); p < n && buf[p] >= '0' && buf[p] <= '9'; ++p) {
                v = v * 10u + static_cast<uint32_t>(buf[p] - '0');
            }
            return v;
        }
    }
    return 0;
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t task_id) {
    const uint32_t mode = static_cast<uint32_t>((task_id >> 16) & 0xFFFFu);
    // Fault-isolation test mode (op_flags=1): trigger an unmapped user read.
    if (mode == 18u) {
        // Zero-privilege scoped PCI driver test: spawned by devmgr with kSpawnNoCaps and args="pci=BB:SS.F".
        abi::IoRing ring;
        usr::ring_init(ring);
        int32_t exit_code = 1;
        const int32_t afd = usr::p9_open(ring, "/proc/args", abi::kOpenRead);
        char abuf[32]{};
        int32_t an = 0;
        if (afd >= 0) {
            an = usr::p9_read(ring, afd, abuf, sizeof(abuf) - 1);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(afd), 0, 0, 0, 1));
        }
        if (an >= 11 && abuf[0] == 'p' && abuf[1] == 'c' && abuf[2] == 'i' && abuf[3] == '=' &&
            abuf[6] == ':' && abuf[9] == '.') {
            auto h2 = [](const char* s) -> uint8_t {
                auto d = [](char c) -> uint8_t {
                    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
                    if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(10 + c - 'a');
                    if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(10 + c - 'A');
                    return 0;
                };
                return static_cast<uint8_t>((d(s[0]) << 4) | d(s[1]));
            };
            const uint32_t bdf = abi::pci_encode_bdf(h2(abuf + 4), h2(abuf + 7),
                                                     static_cast<uint8_t>(abuf[10] - '0'));
            abi::PciDevInfo info{};
            int32_t r = abi::kErrPerm;
            for (int tries = 0; tries < 50; ++tries) {
                abi::Sqe q = usr::make_sqe(abi::OpCode::kDevMap, 0,
                                           reinterpret_cast<uintptr_t>(&info),
                                           sizeof(info), 3, 2);
                q.aux[0] = bdf;
                r = usr::ring_call(ring, q);
                if (r == 0) break;
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 3));
            }
            if (r == 0 && info.present != 0 && info.vendor != 0) {
                uint32_t cfg_id = 0;
                abi::Sqe qc = usr::make_sqe(abi::OpCode::kDevMap, 0,
                                            reinterpret_cast<uintptr_t>(&cfg_id),
                                            sizeof(cfg_id), 4, 4);
                qc.aux[0] = bdf;
                qc.aux[1] = 0x00;
                const int32_t rc = usr::ring_call(ring, qc);
                // Verify we are denied access to a non-owned BDF.
                abi::PciDevInfo other{};
                abi::Sqe qo = usr::make_sqe(abi::OpCode::kDevMap, 0,
                                            reinterpret_cast<uintptr_t>(&other),
                                            sizeof(other), 3, 5);
                qo.aux[0] = abi::pci_encode_bdf(0, 31, 7);
                const int32_t ro = usr::ring_call(ring, qo);
                if (rc == 0 &&
                    static_cast<uint16_t>(cfg_id & 0xFFFFu) == info.vendor &&
                    static_cast<uint16_t>((cfg_id >> 16) & 0xFFFFu) == info.device &&
                    ro != 0) {
                    exit_code = 0;
                }
            }
        }
        usr::queue_exit(ring, static_cast<uint32_t>(exit_code));
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }
    if (mode == 1u) {
        volatile uint32_t* bad = reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(0x4));
        (void)*bad;
        for (;;) {}
    }

    abi::IoRing ring;
    usr::ring_init(ring);

    // Quick-exit mode (op_flags=2): used by sh reaptest to stress spawn/reap slot recycling.
    if (mode == 2u) {
        usr::queue_exit(ring, 0);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Capability-attenuation sandbox test (op_flags=5 | kSpawnNoCaps): all privileged ops must return EPERM.
    if (mode == 5u) {
        abi::ConsoleDevInfo dev{};
        const int32_t r_dev = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kDevMap, 0,
                                                                 reinterpret_cast<uintptr_t>(&dev),
                                                                 sizeof(dev), 0, 30));
        static constexpr char kMod[] = "hello";
        const int32_t r_sp = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                reinterpret_cast<uintptr_t>(kMod),
                                                                sizeof(kMod) - 1, 2, 31));
        static constexpr char kA[] = "/x";
        static constexpr char kB[] = "/y";
        abi::Sqe b = usr::make_sqe(abi::OpCode::kBind, 0, reinterpret_cast<uintptr_t>(kA), 2, 0, 32);
        b.aux[0] = reinterpret_cast<uintptr_t>(kB);
        b.aux[1] = 2;
        const int32_t r_bind = usr::ring_call(ring, b);
        const uint32_t code = (r_dev == abi::kErrPerm && r_sp == abi::kErrPerm && r_bind == abi::kErrPerm) ? 0u : 1u;
        usr::queue_exit(ring, code);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Pipeline producer mode (op_flags=3): read /proc/args -> write to inherited fd 1 (stdout pipe).
    if (mode == 3u) {
        const int32_t afd = usr::p9_open(ring, "/proc/args", abi::kOpenRead);
        if (afd >= 0) {
            char buf[64];
            const int32_t n = usr::p9_read(ring, afd, buf, sizeof(buf) - 1);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(afd), 0, 0, 0, 20));
            if (n > 0) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, 1,
                                                   reinterpret_cast<uintptr_t>(buf),
                                                   static_cast<uint32_t>(n), 0, 21));
            }
        }
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, 1, 0, 0, 0, 22));
        usr::queue_exit(ring, 0);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Pipeline uppercase filter mode (op_flags=4): read fd 0 (stdin pipe) -> uppercase -> write fd 1.
    if (mode == 4u) {
        char buf[64];
        for (;;) {
            int32_t n = abi::kErrAgain;
            while (n == abi::kErrAgain) {
                n = usr::p9_read(ring, 0, buf, sizeof(buf));
            }
            if (n <= 0) break;
            for (int32_t i = 0; i < n; ++i) {
                if (buf[i] >= 'a' && buf[i] <= 'z') buf[i] = static_cast<char>(buf[i] - 'a' + 'A');
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, 1,
                                               reinterpret_cast<uintptr_t>(buf),
                                               static_cast<uint32_t>(n), 0, 23));
        }
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, 0, 0, 0, 0, 24));
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, 1, 0, 0, 0, 25));
        usr::queue_exit(ring, 0);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Sleep worker mode (op_flags=6): blocks in kSleep until SIGINT/Ctrl-C or timeout.
    if (mode == 6u) {
        int32_t r = abi::kErrAgain;
        while (r == abi::kErrAgain) {
            r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 500, 33));
        }
        usr::queue_exit(ring, 0);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // W^X & kProtect RO fault test mode (op_flags=7):
    // 1. Multi-page kMap(8192, R|W) succeeds and writes both pages.
    // 2. W^X violation (kMap R|W|X and kProtect R|W|X) must return kErrPerm.
    // 3. kProtect(R) succeeds, readback matches, and writing to the RO page must fault!
    if (mode == 7u) {
        uint64_t va = 0;
        abi::Sqe m1 = usr::make_sqe(abi::OpCode::kMap, 0, 0, 8192, abi::kProtRead | abi::kProtWrite, 40);
        m1.aux[0] = reinterpret_cast<uintptr_t>(&va);
        const int32_t rm1 = usr::ring_call(ring, m1);

        uint64_t va_wx = 0;
        abi::Sqe mwx = usr::make_sqe(abi::OpCode::kMap, 0, 0, 4096,
                                     abi::kProtRead | abi::kProtWrite | abi::kProtExec, 41);
        mwx.aux[0] = reinterpret_cast<uintptr_t>(&va_wx);
        const int32_t rwx1 = usr::ring_call(ring, mwx);

        const int32_t rwx2 = usr::ring_call(ring, usr::make_sqe(
            abi::OpCode::kProtect, 0, static_cast<uintptr_t>(va), 8192,
            abi::kProtRead | abi::kProtWrite | abi::kProtExec, 42));

        if (rm1 != abi::kErrOk || va == 0 || rwx1 != abi::kErrPerm || rwx2 != abi::kErrPerm) {
            usr::queue_exit(ring, 2);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }

        volatile uint32_t* p0 = reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(va));
        volatile uint32_t* p1 = reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(va + 4096));
        *p0 = 0x12345678u;
        *p1 = 0xCAFEBABEu;

        const int32_t rro = usr::ring_call(ring, usr::make_sqe(
            abi::OpCode::kProtect, 0, static_cast<uintptr_t>(va), 8192, abi::kProtRead, 43));
        if (rro != abi::kErrOk || *p0 != 0x12345678u || *p1 != 0xCAFEBABEu) {
            usr::queue_exit(ring, 3);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }

        // Intentional write to read-only page: must trigger hardware page fault & kernel kill!
        *p1 = 0xDEADBEEFu;
        usr::queue_exit(ring, 4);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // kUnmap PTE-invalidation fault test mode (op_flags=8):
    // Maps a page, writes it, unmaps it, then reads it — must trigger hardware fault!
    if (mode == 8u) {
        uint64_t va = 0;
        abi::Sqe m1 = usr::make_sqe(abi::OpCode::kMap, 0, 0, 4096, abi::kProtRead | abi::kProtWrite, 44);
        m1.aux[0] = reinterpret_cast<uintptr_t>(&va);
        if (usr::ring_call(ring, m1) != abi::kErrOk || va == 0) {
            usr::queue_exit(ring, 2);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        volatile uint32_t* p = reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(va));
        *p = 0x55AA55AAu;
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, static_cast<uintptr_t>(va), 4096, 0, 45)) != abi::kErrOk) {
            usr::queue_exit(ring, 3);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        // Intentional read from unmapped page: must trigger hardware page fault!
        (void)*p;
        usr::queue_exit(ring, 4);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // SIGALRM test mode (op_flags=9): arm 30ms kAlarm then sleep 500ms -> must exit 142 (128+14).
    if (mode == 9u) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kAlarm, 0, 0, 0, 30, 46));
        int32_t r = abi::kErrAgain;
        while (r == abi::kErrAgain) {
            r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 500, 47));
        }
        usr::queue_exit(ring, 0);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // kFork + in-place kExec test mode (op_flags=10):
    // 1. Creates a pipe p[2] and calls kFork.
    // 2. Child (pid==0) writes "fork-ok" into p[1], closes p[0]/p[1], then calls kExec("hello", 2) in-place!
    // 3. Parent (pid>0) closes p[1], reads "fork-ok" from p[0], waits for child (exit==0), exits 0!
    if (mode == 10u) {
        int32_t p[2] = {-1, -1};
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kPipe, 0,
                                               reinterpret_cast<uintptr_t>(p), sizeof(p), 0, 48)) != abi::kErrOk) {
            usr::queue_exit(ring, 2);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        const int32_t pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kFork, 0, 0, 0, 0, 49));
        if (pid < 0) {
            usr::queue_exit(ring, 3);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        if (pid == 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(p[0]), 0, 0, 0, 50));
            static constexpr char kMsg[] = "fork-ok";
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(p[1]),
                                               reinterpret_cast<uintptr_t>(kMsg), sizeof(kMsg) - 1, 0, 51));
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(p[1]), 0, 0, 0, 52));
            static constexpr char kMod[] = "hello";
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kExec, 0, reinterpret_cast<uintptr_t>(kMod),
                                               sizeof(kMod) - 1, 2u, 53));
            usr::queue_exit(ring, 4);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(p[1]), 0, 0, 0, 54));
        char rx[32]{};
        int32_t n = abi::kErrAgain;
        while (n == abi::kErrAgain) {
            n = usr::p9_read(ring, p[0], rx, sizeof(rx) - 1);
        }
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(p[0]), 0, 0, 0, 55));
        int32_t rc = abi::kErrAgain;
        while (rc == abi::kErrAgain) {
            rc = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(pid), 0, 0, 0, 56));
        }
        const bool ok = (n == 7 && rx[0] == 'f' && rx[1] == 'o' && rx[2] == 'r' && rx[3] == 'k' &&
                         rx[4] == '-' && rx[5] == 'o' && rx[6] == 'k' && rc == 0);
        usr::queue_exit(ring, ok ? 0u : 5u);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Milestone 69: Copy-on-Write kFork test (mode == 11).
    if (mode == 11u) {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
        constexpr uintptr_t kCowVa = 0x0000001000160000ULL;
#else
        constexpr uintptr_t kCowVa = 0x10160000U;
#endif
        const int32_t mr = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kMap, 0, kCowVa, 4096,
                                                              abi::kProtRead | abi::kProtWrite, 57));
        if (mr != 0) {
            usr::queue_exit(ring, 1u);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        volatile char* p = reinterpret_cast<volatile char*>(kCowVa);
        static constexpr char kOrig[] = "PARENT-ORIG";
        for (size_t i = 0; i < sizeof(kOrig); ++i) p[i] = kOrig[i];

        const int32_t pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kFork, 0, 0, 0, 0, 58));
        if (pid < 0) {
            usr::queue_exit(ring, 2u);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        if (pid == 0) {
            const bool saw_orig = (p[0] == 'P' && p[7] == 'O');
            static constexpr char kChild[] = "CHILD-COW!";
            for (size_t i = 0; i < sizeof(kChild); ++i) p[i] = kChild[i];
            const bool saw_child = (p[0] == 'C' && p[6] == 'C');
            usr::queue_exit(ring, (saw_orig && saw_child) ? 0u : 3u);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        int32_t rc = abi::kErrAgain;
        while (rc == abi::kErrAgain) {
            rc = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(pid), 0, 0, 0, 59));
        }
        const bool still_orig = (p[0] == 'P' && p[7] == 'O');
        p[7] = 'N';
        p[8] = 'E';
        p[9] = 'W';
        const bool updated = (p[7] == 'N' && p[8] == 'E' && p[9] == 'W');
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, kCowVa, 4096, 0, 60));
        usr::queue_exit(ring, (rc == 0 && still_orig && updated) ? 0u : 4u);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Milestone 70: User-space signal handler test (mode == 12).
    if (mode == 12u) {
        g_sig_usr1 = 0;
        g_sig_alrm = 0;
        const uintptr_t stk_top = reinterpret_cast<uintptr_t>(g_sig_stack + sizeof(g_sig_stack));
        const uintptr_t hfn = reinterpret_cast<uintptr_t>(&test_sig_handler);
        abi::Sqe sa1 = usr::make_sqe(abi::OpCode::kSigAction, abi::kSigUsr1, hfn, 0, 0, 61);
        sa1.aux[0] = stk_top;
        abi::Sqe sa2 = usr::make_sqe(abi::OpCode::kSigAction, abi::kSigAlrm, hfn, 0, 0, 62);
        sa2.aux[0] = stk_top;
        abi::Sqe sa3 = usr::make_sqe(abi::OpCode::kSigAction, abi::kSigTerm, abi::kSigIgn, 0, 0, 63);
        usr::ring_call(ring, sa1);
        usr::ring_call(ring, sa2);
        usr::ring_call(ring, sa3);
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kAlarm, 0, 0, 0, 40u, 64));
        for (uint32_t spins = 0; spins < 20u && (g_sig_usr1 == 0 || g_sig_alrm == 0); ++spins) {
            while (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10u, 65)) == abi::kErrAgain &&
                   (g_sig_usr1 == 0 || g_sig_alrm == 0)) {}
        }
        const uint32_t code = (g_sig_usr1 == 1 && g_sig_alrm == 1) ? 0u : (10u + g_sig_usr1 * 2u + g_sig_alrm);
        usr::queue_exit(ring, code);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Milestone 75: MAP_SHARED across kFork + file-backed kMap (mode == 13).
    if (mode == 13u) {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
        constexpr uintptr_t kSharedVa = 0x0000001000170000ULL;
#else
        constexpr uintptr_t kSharedVa = 0x10170000U;
#endif
        constexpr uintptr_t kBootVa = kSharedVa + 4096;
        constexpr uintptr_t kFsVa   = kSharedVa + 8192;

        // 1. MAP_SHARED page across kFork
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kMap, 0, kSharedVa, 4096,
                                               abi::kProtRead | abi::kProtWrite | abi::kMapShared, 66)) != 0) {
            usr::queue_exit(ring, 1u);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        volatile char* sp = reinterpret_cast<volatile char*>(kSharedVa);
        sp[0] = 'I'; sp[1] = 'N'; sp[2] = 'I'; sp[3] = 'T'; sp[4] = '\0';

        const int32_t pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kFork, 0, 0, 0, 0, 67));
        if (pid < 0) {
            usr::queue_exit(ring, 2u);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        if (pid == 0) {
            static constexpr char kMsg[] = "SHARED-OK!";
            for (size_t i = 0; i < sizeof(kMsg); ++i) sp[i] = kMsg[i];
            usr::queue_exit(ring, 0u);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        int32_t rc = abi::kErrAgain;
        while (rc == abi::kErrAgain) {
            rc = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(pid), 0, 0, 0, 68));
        }
        const bool shared_ok = (rc == 0 && sp[0] == 'S' && sp[7] == 'O' && sp[8] == 'K');

        // 2. Kernel file-backed kMap on /boot/hello (RO)
        const int32_t bfd = usr::p9_open(ring, "/boot/hello", abi::kOpenRead);
        bool boot_ok = false;
        if (bfd >= 0) {
            if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kMap, static_cast<uint32_t>(bfd),
                                                   kBootVa, 4096, abi::kProtRead | abi::kMapFile, 69)) == 0) {
                const volatile uint8_t* elf = reinterpret_cast<const volatile uint8_t*>(kBootVa);
                boot_ok = (elf[0] == 0x7Fu && elf[1] == 'E' && elf[2] == 'L' && elf[3] == 'F');
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(bfd), 0, 0, 0, 70));
        }

        // 3. Service file-backed mmap of /fs/persist + kProtect RO
        bool fs_ok = false;
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kMap, 0, kFsVa, 4096,
                                               abi::kProtRead | abi::kProtWrite, 71)) == 0) {
            const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 0, 0, 72));
            const uintptr_t sva = client_shm_va();
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(sid), sva, 4096, 0, 73));
            char* sbuf = reinterpret_cast<char*>(sva);
            sbuf[0] = '\0';
            int32_t ffd = abi::kErrAgain;
            while (ffd == abi::kErrAgain) ffd = usr::p9_open(ring, "/fs/persist", abi::kOpenRead);
            if (ffd >= 0) {
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(ffd), 0, 64, 0, 74);
                rd.flags = abi::kSqeFlagShm;
                rd.aux[0] = static_cast<uint32_t>(sid);
                rd.offset = 0;
                while (usr::ring_call(ring, rd) == abi::kErrAgain) {}
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ffd), 0, 0, 0, 75));
                char* fp = reinterpret_cast<char*>(kFsVa);
                for (size_t i = 0; i < 64; ++i) fp[i] = sbuf[i];
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kProtect, 0, kFsVa, 4096, abi::kProtRead, 76));
                fs_ok = (fp[0] == 'p' && fp[11] == 'd' && fp[16] == 'o' && fp[17] == 'k');
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmUnmap, static_cast<uint32_t>(sid), sva, 4096, 0, 77));
        }

        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, kSharedVa, 12288, 0, 78));
        usr::queue_exit(ring, (shared_ok && boot_ok && fs_ok) ? 0u : 5u);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Milestone 76: Bidirectional kSocketPair + kPoll + SHM handle passing across kFork (mode == 14).
    if (mode == 14u) {
        int32_t s[2] = {-1, -1};
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSocketPair, 0,
                                               reinterpret_cast<uintptr_t>(s), sizeof(s), 0, 79)) != 0) {
            usr::queue_exit(ring, 1u);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 0, 0, 80));
        const uintptr_t sva = client_shm_va();
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(sid), sva, 4096, 0, 81));
        volatile char* sbuf = reinterpret_cast<volatile char*>(sva);
        static constexpr char kInit[] = "ZERO-COPY-SHM!";
        for (size_t i = 0; i < sizeof(kInit); ++i) sbuf[i] = kInit[i];

        const int32_t pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kFork, 0, 0, 0, 0, 82));
        if (pid < 0) {
            usr::queue_exit(ring, 2u);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        if (pid == 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(s[0]), 0, 0, 0, 83));
            char rx[16]{};
            uint32_t rx_shm = 0;
            int32_t n = abi::kErrAgain;
            while (n == abi::kErrAgain) {
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(s[1]),
                                            reinterpret_cast<uintptr_t>(rx), sizeof(rx) - 1, 0, 84);
                rd.aux[0] = reinterpret_cast<uintptr_t>(&rx_shm);
                n = usr::ring_call(ring, rd);
            }
            bool ok = (n == 4 && rx[0] == 'P' && rx[1] == 'I' && rx[2] == 'N' && rx[3] == 'G' && rx_shm != 0);
            if (ok) {
                const uintptr_t cva = sva + 4096;
                if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, rx_shm, cva, 4096, 0, 85)) == 0) {
                    volatile char* cbuf = reinterpret_cast<volatile char*>(cva);
                    ok = (cbuf[0] == 'Z' && cbuf[10] == 'S' && cbuf[12] == 'M');
                    static constexpr char kReplyShm[] = "PONG-SHM";
                    for (size_t i = 0; i < sizeof(kReplyShm); ++i) cbuf[i] = kReplyShm[i];
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmUnmap, rx_shm, cva, 4096, 0, 86));
                } else {
                    ok = false;
                }
            }
            static constexpr char kPong[] = "PONG";
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(s[1]),
                                               reinterpret_cast<uintptr_t>(kPong), 4, 0, 87));
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(s[1]), 0, 0, 0, 88));
            usr::queue_exit(ring, ok ? 0u : 3u);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }

        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(s[1]), 0, 0, 0, 83));
        static constexpr char kPing[] = "PING";
        abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(s[0]),
                                    reinterpret_cast<uintptr_t>(kPing), 4, 0, 84);
        wr.aux[0] = static_cast<uint64_t>(sid);
        usr::ring_call(ring, wr);

        char rx[16]{};
        int32_t n = abi::kErrAgain;
        while (n == abi::kErrAgain) {
            n = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(s[0]),
                                                   reinterpret_cast<uintptr_t>(rx), sizeof(rx) - 1, 0, 85));
        }
        int32_t rc = abi::kErrAgain;
        while (rc == abi::kErrAgain) {
            rc = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(pid), 0, 0, 0, 86));
        }
        abi::PollFd pfd{s[0], abi::kPollIn | abi::kPollOut, 0};
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kPoll, 0, reinterpret_cast<uintptr_t>(&pfd), 1, 0, 87));
        const bool hup_ok = (pfd.revents & abi::kPollHup) != 0;
        const bool duplex_ok = (n == 4 && rx[0] == 'P' && rx[1] == 'O' && rx[2] == 'N' && rx[3] == 'G');
        const bool shm_ok = (sbuf[0] == 'P' && sbuf[5] == 'S' && sbuf[7] == 'M');
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(s[0]), 0, 0, 0, 88));
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmUnmap, static_cast<uint32_t>(sid), sva, 4096, 0, 89));
        usr::queue_exit(ring, (rc == 0 && duplex_ok && shm_ok && hup_ok) ? 0u : 4u);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Milestone 78: Demand-zero paging (kMapLazy) + automatic stack growth + guard page (mode == 15).
    if (mode == 15u) {
        const uint32_t free0 = parse_meminfo_field(ring, "free_pages=");
        const uint32_t dem0 = parse_meminfo_field(ring, "demand=");
        uint64_t va = 0;
        abi::Sqe mp = usr::make_sqe(abi::OpCode::kMap, 0, 0, 16384,
                                    abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 91);
        mp.aux[0] = reinterpret_cast<uintptr_t>(&va);
        const int32_t mrc = usr::ring_call(ring, mp);
        const uint32_t free1 = parse_meminfo_field(ring, "free_pages=");
        bool lazy_ok = (mrc == 0 && va != 0 && free1 == free0);
        if (lazy_ok) {
            auto* p0 = reinterpret_cast<volatile uint8_t*>(static_cast<uintptr_t>(va));
            auto* p2 = reinterpret_cast<volatile uint8_t*>(static_cast<uintptr_t>(va + 8192));
            if (*p0 != 0 || *p2 != 0) lazy_ok = false;
            *p0 = 0xA5;
            *p2 = 0x5A;
            if (*p0 != 0xA5 || *p2 != 0x5A) lazy_ok = false;
            const uint32_t dem1 = parse_meminfo_field(ring, "demand=");
            const uint32_t free2 = parse_meminfo_field(ring, "free_pages=");
            if (dem1 < dem0 + 2u || free2 + 2u > free0) lazy_ok = false;
            if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, va, 16384, 0, 92)) != 0) {
                lazy_ok = false;
            }
        }

        // Grow user stack past initial 8 KiB (~16 KiB recursion depth).
        const uint32_t st0 = parse_meminfo_field(ring, "stack=");
        const uint32_t sum = grow_stack_sum(7u);
        const uint32_t st1 = parse_meminfo_field(ring, "stack=");
        const bool stack_ok = (sum == 28u && st1 > st0);

        // Guard page verification: forked child recurses past 64 KiB and must be fault-killed.
        bool guard_ok = false;
        const int32_t pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kFork, 0, 0, 0, 0, 93));
        if (pid == 0) {
            (void)grow_stack_sum(34u);
            usr::queue_exit(ring, 0u);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        if (pid > 0) {
            int32_t rc = abi::kErrAgain;
            while (rc == abi::kErrAgain) {
                rc = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(pid), 0, 0, 0, 94));
            }
            guard_ok = (rc >= 128);
        }

        usr::queue_exit(ring, (lazy_ok && stack_ok && guard_ok) ? 0u : 1u);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Milestone 79: Priority / nice scheduler & SMP CPU affinity (mode == 16).
    if (mode == 16u) {
        // The priority comparison requires both children to compete for
        // the same CPU. Fork inherits this mask. Exercise CPU 1 afterwards.
        const int32_t aff0 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetAffinity, 0, 0, 0, 0u, 108));
        bool aff_ok = (aff0 == 1 || aff0 == 3);
        if (aff_ok) {
            if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetAffinity, 0, 0, 0, 1u, 109)) != 0) aff_ok = false;
            // Apply the mask before either fork if we started on CPU 1.
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 109));
            if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetAffinity, 0, 0, 0, 0u, 110)) != 1) aff_ok = false;
            if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetAffinity, 0, 0, 0, 0x80u, 111)) != abi::kErrInval) aff_ok = false;
        }
        const int32_t orig_nice = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetPrio, 0, 0, 0, 0x7FFFFFFFu, 95));
        bool prio_ok = (orig_nice == 0);
        int32_t p[2] = {-1, -1};
        if (prio_ok && usr::ring_call(ring, usr::make_sqe(abi::OpCode::kPipe, 0, reinterpret_cast<uintptr_t>(p), sizeof(p), 0, 96)) == 0) {
            // Spawn low-priority (nice=10) child first, then high-priority (nice=-5) child.
            const int32_t lo_pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kFork, 0, 0, 0, 0, 97));
            if (lo_pid == 0) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetPrio, 0, 0, 0, 10u, 98));
                // Yield once so parent can fork high-priority sibling before we finish.
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 99));
                volatile uint32_t acc = 0;
                for (uint32_t i = 0; i < 60000u; ++i) acc += i;
                const char tag = 'L';
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(p[1]),
                                                   reinterpret_cast<uintptr_t>(&tag), 1, 0, 100));
                usr::queue_exit(ring, (acc != 0) ? 0u : 1u);
                abi::sys_ring_enter(&ring, 0);
                for (;;) {}
            }
            const int32_t hi_pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kFork, 0, 0, 0, 0, 101));
            if (hi_pid == 0) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetPrio, 0, 0, 0, static_cast<uint32_t>(-5), 102));
                volatile uint32_t acc = 0;
                for (uint32_t i = 0; i < 60000u; ++i) acc += i;
                const char tag = 'H';
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(p[1]),
                                                   reinterpret_cast<uintptr_t>(&tag), 1, 0, 103));
                usr::queue_exit(ring, (acc != 0) ? 0u : 1u);
                abi::sys_ring_enter(&ring, 0);
                for (;;) {}
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(p[1]), 0, 0, 0, 104));
            int32_t r1 = abi::kErrAgain, r2 = abi::kErrAgain;
            while (r1 == abi::kErrAgain) r1 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(hi_pid), 0, 0, 0, 105));
            while (r2 == abi::kErrAgain) r2 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(lo_pid), 0, 0, 0, 106));
            char order[4]{};
            size_t got = 0;
            while (got < 2) {
                const int32_t n = usr::p9_read(ring, p[0], order + got, 2 - got);
                if (n <= 0) break;
                got += static_cast<size_t>(n);
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(p[0]), 0, 0, 0, 107));
            prio_ok = (r1 == 0 && r2 == 0 && got == 2 && order[0] == 'H' && order[1] == 'L');
        } else {
            prio_ok = false;
        }

        if (aff_ok) {
            if (aff0 == 3) {
                if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetAffinity, 0, 0, 0, 2u, 112)) != 0) {
                    aff_ok = false;
                } else {
                    static constexpr char kMod[] = "hello";
                    const int32_t c1_tid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                              reinterpret_cast<uintptr_t>(kMod),
                                                                              sizeof(kMod) - 1, 2u, 113));
                    int32_t c1_rc = abi::kErrAgain;
                    while (c1_tid >= 0 && c1_rc == abi::kErrAgain) {
                        c1_rc = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(c1_tid), 0, 0, 0, 114));
                    }
                    if (c1_tid < 0 || c1_rc != 0) aff_ok = false;
                }
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetAffinity, 0, 0, 0, static_cast<uint32_t>(aff0), 115));
        }

        usr::queue_exit(ring, (prio_ok && aff_ok) ? 0u : 1u);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Milestone 80: Per-process planB mount namespaces (kUnshare) & 16 KiB multi-page SHM (mode == 17).
    if (mode == 17u) {
        // 1. Multi-page (16 KiB / 4-page) SHM create, map, write across page 0 & page 3, unmap.
        bool shm4_ok = false;
        const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 16384, 0, 116));
        const uintptr_t sva = client_shm_va();
        if (sid > 0 &&
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(sid), sva, 16384, 0, 117)) == 0) {
            auto* b = reinterpret_cast<volatile uint8_t*>(sva);
            b[0] = 0x11;
            b[4096] = 0x22;
            b[8192] = 0x33;
            b[16383] = 0x44;
            shm4_ok = (b[0] == 0x11 && b[4096] == 0x22 && b[8192] == 0x33 && b[16383] == 0x44);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmUnmap, static_cast<uint32_t>(sid), sva, 16384, 0, 118));
        }

        // 2. Per-process namespace isolation via kFork + kUnshare + private kBind + private kUnmount whiteout.
        bool ns_ok = false;
        const int32_t pid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kFork, 0, 0, 0, 0, 119));
        if (pid == 0) {
            bool cok = (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnshare, 0, 0, 0, 0, 120)) == 0);
            static constexpr char kAlias[] = "/my/ns";
            static constexpr char kTarget[] = "/tmp/note";
            abi::Sqe b = usr::make_sqe(abi::OpCode::kBind, 0, reinterpret_cast<uintptr_t>(kAlias),
                                       sizeof(kAlias) - 1, 0, 121);
            b.aux[0] = reinterpret_cast<uintptr_t>(kTarget);
            b.aux[1] = sizeof(kTarget) - 1;
            if (usr::ring_call(ring, b) != 0) cok = false;
            if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmount, 0,
                                                   reinterpret_cast<uintptr_t>(kTarget),
                                                   sizeof(kTarget) - 1, 0, 122)) != 0) cok = false;
            // Inside child's private namespace: /tmp/note is hidden (ENOENT), /my/ns works!
            const int32_t hidden_fd = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
            const int32_t alias_fd = usr::p9_open(ring, "/my/ns", abi::kOpenRead);
            if (hidden_fd != abi::kErrNoEnt || alias_fd < 0) cok = false;
            if (alias_fd >= 0) usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(alias_fd), 0, 0, 0, 123));
            usr::queue_exit(ring, cok ? 0u : 2u);
            abi::sys_ring_enter(&ring, 0);
            for (;;) {}
        }
        if (pid > 0) {
            int32_t rc = abi::kErrAgain;
            while (rc == abi::kErrAgain) {
                rc = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, static_cast<uint32_t>(pid), 0, 0, 0, 124));
            }
            // Parent namespace must be unaffected: /tmp/note still visible, /my/ns is ENOENT!
            const int32_t p_orig = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
            const int32_t p_alias = usr::p9_open(ring, "/my/ns", abi::kOpenRead);
            if (p_orig >= 0) usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(p_orig), 0, 0, 0, 125));
            ns_ok = (rc == 0 && p_orig >= 0 && p_alias == abi::kErrNoEnt);
        }

        usr::queue_exit(ring, (shm4_ok && ns_ok) ? 0u : 1u);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Core 1 U-mode worker path: batch 3 kNop + kExit directly to Core 1's local kernel instance.
    if (task_id == 100) {
        usr::ring_push(ring, usr::make_sqe(abi::OpCode::kNop, 0, 0, 0, 0, 1));
        usr::ring_push(ring, usr::make_sqe(abi::OpCode::kNop, 0, 0, 0, 0, 2));
        usr::ring_push(ring, usr::make_sqe(abi::OpCode::kNop, 0, 0, 0, 0, 3));
        usr::queue_exit(ring, 0);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Verify capability enforcement: unprivileged client cannot call kDevMap.
    abi::ConsoleDevInfo dev{};
    const int32_t cap_check = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kDevMap, 0,
                                                                 reinterpret_cast<uintptr_t>(&dev),
                                                                 sizeof(dev), 0, 99));

    int32_t cons_fd = abi::kErrNoEnt;
    while (cons_fd < 0) {
        cons_fd = usr::p9_open(ring, "/dev/cons", abi::kOpenWrite);
    }
    const int32_t ticks_fd = usr::p9_open(ring, "/dev/ticks", abi::kOpenRead);

    // First client (task #6) dynamically spawns a peer client via kSpawn!
    int32_t spawned_id = -1;
    if (task_id == 6) {
        static constexpr char kMod[] = "hello";
        spawned_id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                        reinterpret_cast<uintptr_t>(kMod),
                                                        sizeof(kMod) - 1, 0, 98));
    }

    const int32_t shm_id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 0, 0, 10));
    const uintptr_t shm_va = client_shm_va();
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(shm_id), shm_va, 4096, 0, 11));

    char* shm_buf = reinterpret_cast<char*>(shm_va);
    size_t pos = 0;
    pos = usr::append_str(shm_buf, pos, "[user #");
    pos = usr::append_uint(shm_buf, pos, task_id);
    pos = usr::append_str(shm_buf, pos, "] Hello via zero-copy SHM! (dev_map=");
    pos = usr::append_str(shm_buf, pos, (cap_check == abi::kErrPerm) ? "EPERM" : "ERR");
    if (spawned_id >= 0) {
        pos = usr::append_str(shm_buf, pos, ", spawned=#");
        pos = usr::append_uint(shm_buf, pos, static_cast<uint64_t>(spawned_id));
    }
    pos = usr::append_str(shm_buf, pos, ")\n");

    abi::Sqe zc = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cons_fd),
                                0, static_cast<uint32_t>(pos), 0, 12);
    zc.flags = abi::kSqeFlagShm;
    zc.aux[0] = static_cast<uint64_t>(shm_id);
    zc.offset = 0;
    usr::ring_call(ring, zc);

    uint64_t ticks = 0;
    while (ticks < 4) {
        usr::p9_read(ring, ticks_fd, &ticks, sizeof(ticks));
    }

    // Open /etc/motd served by user-space USTAR fs-srv (backed by blk-srv VirtIO DMA).
    int32_t motd_fd = abi::kErrNoEnt;
    while (motd_fd < 0) {
        motd_fd = usr::p9_open(ring, "/etc/motd", abi::kOpenRead);
    }
    char* motd_buf = shm_buf + 512;
    motd_buf[0] = '\0';
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(motd_fd),
                                0, 64, 0, 15);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = static_cast<uint64_t>(shm_id);
    rd.offset = 512;
    usr::ring_call(ring, rd);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(motd_fd), 0, 0, 0, 16));

    uint32_t remote_val = 0;
    const int32_t remote_fd = usr::p9_open(ring, "/dev/remote", abi::kOpenRead);
    if (remote_fd >= 0) {
        usr::p9_read(ring, remote_fd, &remote_val, sizeof(remote_val));
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(remote_fd), 0, 0, 0, 19));
    }

    size_t pos2 = 0;
    pos2 = usr::append_str(shm_buf + 256, pos2, "[user #");
    pos2 = usr::append_uint(shm_buf + 256, pos2, task_id);
    pos2 = usr::append_str(shm_buf + 256, pos2, "] Done ticks=");
    pos2 = usr::append_uint(shm_buf + 256, pos2, ticks);
    pos2 = usr::append_str(shm_buf + 256, pos2, " motd=\"");
    pos2 = usr::append_str(shm_buf + 256, pos2, motd_buf);
    pos2 = usr::append_str(shm_buf + 256, pos2, "\"");
    if (remote_fd >= 0) {
        pos2 = usr::append_str(shm_buf + 256, pos2, " remote_core1=");
        pos2 = usr::append_uint(shm_buf + 256, pos2, remote_val);
    }
    pos2 = usr::append_str(shm_buf + 256, pos2, "\n");

    abi::Sqe zc2 = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cons_fd),
                                 0, static_cast<uint32_t>(pos2), 0, 20);
    zc2.flags = abi::kSqeFlagShm;
    zc2.aux[0] = static_cast<uint64_t>(shm_id);
    zc2.offset = 256;
    usr::ring_push(ring, zc2);
    usr::queue_close(ring, ticks_fd, 21);
    usr::queue_close(ring, cons_fd, 22);
    usr::queue_exit(ring, 0);
    abi::sys_ring_enter(&ring, 0);

    for (;;) {
    }
}
