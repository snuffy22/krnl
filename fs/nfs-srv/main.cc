// NFSv4.0 network filesystem client server over TCP
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/endian.h"
#include "common/ring_client.h"

namespace {

// ---------------------------------------------------------------------------
// SHM mapping for client IPC requests + local SHM for /net/tcp I/O
// ---------------------------------------------------------------------------

uintptr_t client_shm_base_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000120000ULL;
#else
    return 0x10120000U;
#endif
}

uintptr_t tcp_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000100000ULL;
#else
    return 0x10100000U;
#endif
}

constexpr size_t kMaxMappedShm = 64;
#if defined(__mips__) || defined(__sparc__) || (defined(__powerpc__) && !defined(__powerpc64__))
constexpr uintptr_t kShmSlotStride = 0x20000u;
#elif __SIZEOF_POINTER__ == 8
constexpr uintptr_t kShmSlotStride = 0x40000u;
#else
constexpr uintptr_t kShmSlotStride = 0x20000u;
#endif
uintptr_t g_shm_va[kMaxMappedShm];

inline void nfs_fast_copy(void* dst, const void* src, size_t n) {
    auto* d = reinterpret_cast<uint8_t*>(dst);
    const auto* s = reinterpret_cast<const uint8_t*>(src);
    if (((reinterpret_cast<uintptr_t>(d) | reinterpret_cast<uintptr_t>(s)) & 7u) == 0u) {
        auto* d64 = reinterpret_cast<uint64_t*>(d);
        const auto* s64 = reinterpret_cast<const uint64_t*>(s);
        size_t w = n >> 3;
        while (w >= 4u) {
            d64[0] = s64[0];
            d64[1] = s64[1];
            d64[2] = s64[2];
            d64[3] = s64[3];
            d64 += 4;
            s64 += 4;
            w -= 4u;
        }
        while (w > 0u) {
            *d64++ = *s64++;
            --w;
        }
        d = reinterpret_cast<uint8_t*>(d64);
        s = reinterpret_cast<const uint8_t*>(s64);
        n &= 7u;
    }
    while (n > 0u) {
        *d++ = *s++;
        --n;
    }
}

char* map_client_shm(abi::IoRing& ring, uint32_t shm_id, uint32_t off = 0, uint32_t len = 0) {
    if (shm_id == 0 || shm_id >= kMaxMappedShm) return nullptr;
    if (off > 65536u || len > 65536u - off) return nullptr;
    if (g_shm_va[shm_id] == 0) {
        const uintptr_t va = client_shm_base_va() + static_cast<uintptr_t>(shm_id) * kShmSlotStride;
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, shm_id, va, 0, 0, 200)) != 0) {
            return nullptr;
        }
        g_shm_va[shm_id] = va;
    }
    return reinterpret_cast<char*>(g_shm_va[shm_id]);
}

uintptr_t rpc_tx_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001001400000ULL;
#else
    return 0x10A00000U;
#endif
}

uintptr_t rpc_rx_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001001440000ULL;
#else
    return 0x10A40000U;
#endif
}

uint32_t g_tcp_shm_bytes = 0;
uint32_t g_tcp_shm_id = 0;
uint8_t* g_tcp_shm_buf = nullptr;

bool ensure_tcp_shm(abi::IoRing& ring) {
    if (g_tcp_shm_buf != nullptr) return true;
    constexpr uint32_t kShmCandidates[] = {65536u, 32768u, 16384u, 8192u, 4096u};
    for (uint32_t bytes : kShmCandidates) {
        const int32_t id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, bytes, 0, 201));
        if (id <= 0) continue;
        const uintptr_t va = tcp_shm_va();
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(id), va, 0, 0, 202)) == 0) {
            g_tcp_shm_id = static_cast<uint32_t>(id);
            g_tcp_shm_buf = reinterpret_cast<uint8_t*>(va);
            g_tcp_shm_bytes = bytes;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// XDR (RFC 4506) big-endian encoder / decoder
// ---------------------------------------------------------------------------

struct XdrEnc {
    uint8_t* buf;
    size_t   cap;
    size_t   pos;
    bool     ok;

    XdrEnc(uint8_t* b, size_t c) : buf(b), cap(c), pos(0), ok(true) {}

    void put_u32(uint32_t v) {
        if (!ok || pos + 4 > cap) { ok = false; return; }
        buf[pos++] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        buf[pos++] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        buf[pos++] = static_cast<uint8_t>((v >> 8)  & 0xFFu);
        buf[pos++] = static_cast<uint8_t>(v & 0xFFu);
    }

    void put_u64(uint64_t v) {
        put_u32(static_cast<uint32_t>(v >> 32));
        put_u32(static_cast<uint32_t>(v & 0xFFFFFFFFu));
    }

    void put_fixed(const void* data, size_t len) {
        const size_t pad = (4u - (len & 3u)) & 3u;
        if (!ok || pos + len + pad > cap) { ok = false; return; }
        nfs_fast_copy(buf + pos, data, len);
        pos += len;
        for (size_t i = 0; i < pad; ++i) buf[pos++] = 0;
    }

    void put_opaque(const void* data, size_t len) {
        put_u32(static_cast<uint32_t>(len));
        put_fixed(data, len);
    }

    void put_str(const char* s, size_t len) {
        put_opaque(s, len);
    }

    void put_cstr(const char* s) {
        size_t n = 0;
        while (s[n] != '\0') ++n;
        put_opaque(s, n);
    }
};

struct XdrDec {
    const uint8_t* buf;
    size_t         len;
    size_t         pos;
    bool           ok;

    XdrDec(const uint8_t* b, size_t l) : buf(b), len(l), pos(0), ok(true) {}

    uint32_t get_u32() {
        if (!ok || pos + 4 > len) { ok = false; return 0; }
        const uint32_t v = (static_cast<uint32_t>(buf[pos]) << 24) |
                           (static_cast<uint32_t>(buf[pos + 1]) << 16) |
                           (static_cast<uint32_t>(buf[pos + 2]) << 8) |
                           static_cast<uint32_t>(buf[pos + 3]);
        pos += 4;
        return v;
    }

    uint64_t get_u64() {
        const uint64_t hi = get_u32();
        const uint64_t lo = get_u32();
        return (hi << 32) | lo;
    }

    void skip(size_t n) {
        const size_t pad = (4u - (n & 3u)) & 3u;
        if (!ok || n > len || pos > len - n || pad > len - pos - n) { ok = false; return; }
        pos += n + pad;
    }

    void get_fixed(void* out, size_t n) {
        const size_t pad = (4u - (n & 3u)) & 3u;
        if (!ok || n > len || pos > len - n || pad > len - pos - n) { ok = false; return; }
        auto* d = reinterpret_cast<uint8_t*>(out);
        for (size_t i = 0; i < n; ++i) d[i] = buf[pos + i];
        pos += n + pad;
    }

    uint32_t get_opaque(void* out, size_t cap) {
        const uint32_t n = get_u32();
        if (!ok) return 0;
        const size_t pad = (4u - (n & 3u)) & 3u;
        if (n > len || pos > len - n || pad > len - pos - n) { ok = false; return 0; }
        if (out != nullptr) {
            const size_t cp = (n < cap) ? n : cap;
            nfs_fast_copy(out, buf + pos, cp);
        }
        pos += n + pad;
        return n;
    }
};

// ---------------------------------------------------------------------------
// NFSv4.1 (RFC 8881) & ONC-RPC v2 (RFC 5531) constants
// ---------------------------------------------------------------------------

constexpr uint32_t kRpcProgNfs    = 100003u;
constexpr uint32_t kRpcVersNfs4   = 4u;
constexpr uint32_t kRpcProcComp   = 1u;

constexpr uint32_t kNfs4Ok        = 0u;

constexpr uint32_t kOpClose           = 4u;
constexpr uint32_t kOpCommit          = 5u;
constexpr uint32_t kOpCreate          = 6u;
constexpr uint32_t kOpGetAttr         = 9u;
constexpr uint32_t kOpGetFh           = 10u;
constexpr uint32_t kOpLookup          = 15u;
constexpr uint32_t kOpOpen            = 18u;
constexpr uint32_t kOpPutFh           = 22u;
constexpr uint32_t kOpPutRootFh       = 24u;
constexpr uint32_t kOpRead            = 25u;
constexpr uint32_t kOpReadDir         = 26u;
constexpr uint32_t kOpRemove          = 28u;
constexpr uint32_t kOpRename          = 29u;
constexpr uint32_t kOpSaveFh          = 32u;
constexpr uint32_t kOpSetAttr         = 34u;
constexpr uint32_t kOpWrite           = 38u;
constexpr uint32_t kOpExchangeId      = 42u;
constexpr uint32_t kOpCreateSession   = 43u;
constexpr uint32_t kOpSequence        = 53u;
constexpr uint32_t kOpReclaimComplete = 58u;

constexpr uint32_t kNf4Reg            = 1u;
constexpr uint32_t kNf4Dir            = 2u;
constexpr uint32_t kFattrTypeBit      = 1u << 1; // FATTR4_TYPE (1)
constexpr uint32_t kFattrSizeBit      = 1u << 4; // FATTR4_SIZE (4)
constexpr uint32_t kFattrModeBit      = 1u << 1; // word1 bit 1 = FATTR4_MODE (33)

constexpr uint32_t kOpenAccessRead    = 1u;
constexpr uint32_t kOpenAccessWrite   = 2u;
constexpr uint32_t kOpenAccessBoth    = 3u;

constexpr size_t kMaxFhLen    = 128;
constexpr size_t kRpcHdrSlack = 4096u;

struct NfsFh {
    uint8_t data[kMaxFhLen]{};
    uint32_t len = 0;
};

struct NfsStateId {
    uint32_t seqid = 0;
    uint8_t  other[12]{};
};

// ---------------------------------------------------------------------------
// String / path utilities
// ---------------------------------------------------------------------------

bool starts_with(const char* s, size_t len, const char* pre) {
    size_t i = 0;
    while (pre[i] != '\0') {
        if (i >= len || s[i] != pre[i]) return false;
        ++i;
    }
    return true;
}

bool split_parent(const char* path, size_t len,
                  const char** par, size_t* plen,
                  const char** leaf, size_t* llen) {
    while (len > 0 && path[0] == '/') { ++path; --len; }
    while (len > 0 && path[len - 1] == '/') --len;
    if (len == 0) return false;
    size_t slash = len;
    for (size_t i = 0; i < len; ++i) {
        if (path[i] == '/') slash = i;
    }
    if (slash == len) {
        *par = ""; *plen = 0;
        *leaf = path; *llen = len;
    } else {
        *par = path; *plen = slash;
        *leaf = path + slash + 1; *llen = len - slash - 1;
    }
    return *llen > 0;
}

// ---------------------------------------------------------------------------
// NFSv4.1 TCP / ONC-RPC Client
// ---------------------------------------------------------------------------

struct NfsClient {
    int32_t  clone_fd = -1;
    int32_t  ctl_fd = -1;
    int32_t  data_fd = -1;
    bool     mounted = false;

    char     server_ip[32]{};
    char     server_port[12]{};
    char     export_path[64]{};

    uint32_t xid = 1;
    uint64_t client_id = 0;
    uint32_t create_seq = 0;
    uint8_t  session_id[16]{};
    uint32_t slot_seq = 1;
    bool     seq_pending = false;
    uint32_t rpc_count = 0;
    const char* last_err = "none";
    uint32_t last_status = 0;

    NfsFh    root_fh{};

    uint8_t* tx_buf = nullptr;
    uint8_t* rx_buf = nullptr;
    size_t   rpc_buf_cap = 0;
    size_t   max_nfs_read = 16384u;
    size_t   max_nfs_write = 16384u;

    bool ensure_rpc_bufs(abi::IoRing& ring) {
        if (tx_buf != nullptr && rx_buf != nullptr && rpc_buf_cap > kRpcHdrSlack) return true;
        if (!ensure_tcp_shm(ring)) return false;
        // Dynamically size RPC TX/RX buffers to match available SHM and virtual memory.
        constexpr size_t kRpcCandidates[] = {69632u, 36864u, 20480u, 8192u};
        for (size_t cap : kRpcCandidates) {
            if (cap - kRpcHdrSlack > g_tcp_shm_bytes && cap > 8192u) continue;
            const uintptr_t tva = rpc_tx_va();
            const uintptr_t rva = rpc_rx_va();
            abi::Sqe tsq = usr::make_sqe(abi::OpCode::kMap, 0, tva, static_cast<uint32_t>(cap),
                                         abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 203);
            abi::Sqe rsq = usr::make_sqe(abi::OpCode::kMap, 0, rva, static_cast<uint32_t>(cap),
                                         abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 204);
            if (usr::ring_call(ring, tsq) == 0 && usr::ring_call(ring, rsq) == 0) {
                tx_buf = reinterpret_cast<uint8_t*>(tva);
                rx_buf = reinterpret_cast<uint8_t*>(rva);
                rpc_buf_cap = cap;
                max_nfs_read = cap - kRpcHdrSlack;
                max_nfs_write = max_nfs_read;
                return true;
            }
        }
        return false;
    }

    void close_tcp(abi::IoRing& ring, bool keep_mounted = false) {
        if (data_fd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(data_fd), 0, 0, 0, 210));
            data_fd = -1;
        }
        if (ctl_fd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ctl_fd), 0, 0, 0, 211));
            ctl_fd = -1;
        }
        if (clone_fd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(clone_fd), 0, 0, 0, 212));
            clone_fd = -1;
        }
        if (!keep_mounted) mounted = false;
    }

    bool tcp_write_all(abi::IoRing& ring, const uint8_t* data, size_t len) {
        if (data_fd < 0 || !ensure_tcp_shm(ring)) return false;
        size_t off = 0;
        const size_t max_chunk = (g_tcp_shm_bytes > 2048u) ? (g_tcp_shm_bytes - 2048u) : 1460u;
        while (off < len) {
            size_t chunk = len - off;
            if (chunk > max_chunk) chunk = max_chunk;
            nfs_fast_copy(g_tcp_shm_buf + 2048u, data + off, chunk);
            abi::Sqe sqe = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(data_fd),
                                         0, static_cast<uint32_t>(chunk), 0, 213);
            sqe.flags = abi::kSqeFlagShm;
            sqe.offset = 2048u;
            sqe.aux[0] = g_tcp_shm_id;
            int32_t w = abi::kErrAgain;
            for (int tries = 0; tries < 500 && w == abi::kErrAgain; ++tries) {
                w = usr::ring_call(ring, sqe);
                if (w == abi::kErrAgain) {
                    if (tries < 64) {
                        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 214));
                    } else {
                        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 1u, 214));
                    }
                }
            }
            if (w <= 0) return false;
            const size_t wrote = (static_cast<size_t>(w) < chunk) ? static_cast<size_t>(w) : chunk;
            off += wrote;
        }
        return true;
    }

    bool tcp_read_exact(abi::IoRing& ring, uint8_t* dst, size_t len) {
        if (data_fd < 0 || !ensure_tcp_shm(ring)) return false;
        size_t off = 0;
        int empty_tries = 0;
        while (off < len) {
            size_t chunk = len - off;
            if (chunk > g_tcp_shm_bytes) chunk = g_tcp_shm_bytes;
            abi::Sqe sqe = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(data_fd),
                                         0, static_cast<uint32_t>(chunk), 0, 215);
            sqe.flags = abi::kSqeFlagShm;
            sqe.offset = 0;
            sqe.aux[0] = g_tcp_shm_id;
            const int32_t r = usr::ring_call(ring, sqe);
            if (r == abi::kErrAgain) {
                if (++empty_tries > 600) { last_status = static_cast<uint32_t>(-r); return false; }
                if (empty_tries > 64) {
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 2u, 216));
                } else {
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 216));
                }
                continue;
            }
            if (r <= 0) { last_status = static_cast<uint32_t>(r < 0 ? -r : 0); return false; }
            empty_tries = 0;
            const size_t got = (static_cast<size_t>(r) < chunk) ? static_cast<size_t>(r) : chunk;
            nfs_fast_copy(dst + off, g_tcp_shm_buf, got);
            off += got;
        }
        return true;
    }

    int32_t open_retry(abi::IoRing& ring, const char* path, uint32_t flags) {
        size_t len = 0;
        while (path[len] != '\0') ++len;
        int32_t fd = abi::kErrAgain;
        for (int tries = 0; tries < 500 && fd == abi::kErrAgain; ++tries) {
            fd = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kOpen, 0,
                                                    reinterpret_cast<uintptr_t>(path),
                                                    static_cast<uint32_t>(len), flags, 219));
            if (fd == abi::kErrAgain) {
                if (tries < 64) {
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 220));
                } else {
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 1u, 220));
                }
            }
        }
        return fd;
    }

    bool connect_tcp(abi::IoRing& ring, const char* ip, const char* port) {
        close_tcp(ring);
        if (!ensure_rpc_bufs(ring)) { last_err = "shm"; return false; }

        clone_fd = open_retry(ring, "/net/tcp/clone", abi::kOpenRead | abi::kOpenWrite);
        if (clone_fd < 0) { last_err = "clone"; last_status = static_cast<uint32_t>(-clone_fd); return false; }

        // Read conversation ID from /net/tcp/clone via SHM
        g_tcp_shm_buf[0] = 0;
        abi::Sqe rsqe = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(clone_fd), 0, 15u, 0, 221);
        rsqe.flags = abi::kSqeFlagShm;
        rsqe.offset = 0;
        rsqe.aux[0] = g_tcp_shm_id;
        int32_t cn = abi::kErrAgain;
        for (int tries = 0; tries < 500 && cn == abi::kErrAgain; ++tries) {
            cn = usr::ring_call(ring, rsqe);
            if (cn == abi::kErrAgain) {
                if (tries < 64) {
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 222));
                } else {
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 1u, 222));
                }
            }
        }
        if (cn <= 0) { close_tcp(ring); return false; }
        char cid[16]{};
        size_t clen = 0;
        while (clen < 15u && g_tcp_shm_buf[clen] >= '0' && g_tcp_shm_buf[clen] <= '9') {
            cid[clen] = static_cast<char>(g_tcp_shm_buf[clen]);
            ++clen;
        }
        cid[clen] = '\0';
        if (clen == 0) { close_tcp(ring); return false; }

        char ctl_path[64]{};
        size_t p = usr::append_str(ctl_path, 0, "/net/tcp/");
        p = usr::append_str(ctl_path, p, cid);
        p = usr::append_str(ctl_path, p, "/ctl");
        ctl_path[p] = '\0';

        char data_path[64]{};
        p = usr::append_str(data_path, 0, "/net/tcp/");
        p = usr::append_str(data_path, p, cid);
        p = usr::append_str(data_path, p, "/data");
        data_path[p] = '\0';

        ctl_fd = open_retry(ring, ctl_path, abi::kOpenRead | abi::kOpenWrite);
        if (ctl_fd < 0) { close_tcp(ring); return false; }

        // Use a privileged/reserved source port (< 1024) so Linux nfsd accepts without 'insecure'.
        // Seed from /dev/urandom on first connect so reboots never collide with stale server sockets.
        static uint16_t next_priv_port = 0u;
        if (next_priv_port == 0u) {
            uint16_t rnd = 0u;
            const int32_t ufd = open_retry(ring, "/dev/urandom", abi::kOpenRead);
            if (ufd >= 0) {
                abi::Sqe rsq = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(ufd),
                                             reinterpret_cast<uintptr_t>(&rnd), 2u, 0, 223);
                (void)usr::ring_call(ring, rsq);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ufd), 0, 0, 0, 224));
            }
            next_priv_port = static_cast<uint16_t>(700u + (rnd % 320u));
        }
        const uint16_t lport = next_priv_port;
        next_priv_port = (next_priv_port < 1019u) ? static_cast<uint16_t>(next_priv_port + 1u) : 700u;

        char cmd[96]{};
        p = usr::append_str(cmd, 0, "connect ");
        p = usr::append_str(cmd, p, ip);
        p = usr::append_str(cmd, p, "!");
        p = usr::append_str(cmd, p, port);
        p = usr::append_str(cmd, p, "!");
        p = usr::append_uint(cmd, p, lport);
        cmd[p] = '\0';
        for (size_t i = 0; i < p; ++i) g_tcp_shm_buf[2048u + i] = static_cast<uint8_t>(cmd[i]);

        abi::Sqe wsqe = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(ctl_fd),
                                      0, static_cast<uint32_t>(p), 0, 217);
        wsqe.flags = abi::kSqeFlagShm;
        wsqe.offset = 2048u;
        wsqe.aux[0] = g_tcp_shm_id;
        int32_t cw = abi::kErrAgain;
        for (int tries = 0; tries < 500 && cw == abi::kErrAgain; ++tries) {
            cw = usr::ring_call(ring, wsqe);
            if (cw == abi::kErrAgain) {
                if (tries < 64) {
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 218));
                } else {
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 1u, 218));
                }
            }
        }
        if (cw < 0) { last_err = "tcp_conn"; last_status = static_cast<uint32_t>(-cw); close_tcp(ring); return false; }

        data_fd = open_retry(ring, data_path, abi::kOpenRead | abi::kOpenWrite);
        if (data_fd < 0) { last_err = "data_open"; last_status = static_cast<uint32_t>(-data_fd); close_tcp(ring); return false; }
        return true;
    }

    // Begin an ONC-RPC v2 CALL for NFSv4.1 COMPOUND into tx_buf[4..] (leaving 4B RM header).
    XdrEnc begin_compound(uint32_t num_ops) {
        seq_pending = false;
        if (!tx_buf || rpc_buf_cap <= 4u) return XdrEnc(nullptr, 0);
        XdrEnc enc(tx_buf + 4, rpc_buf_cap - 4);
        const uint32_t cur_xid = ++xid;
        enc.put_u32(cur_xid);
        enc.put_u32(0u);            // CALL
        enc.put_u32(2u);            // RPC version 2
        enc.put_u32(kRpcProgNfs);
        enc.put_u32(kRpcVersNfs4);
        enc.put_u32(kRpcProcComp);
        // AUTH_SYS (flavor=1): stamp(4) + "krnl"(8) + uid(4) + gid(4) + gids_len(4) = 24 bytes
        enc.put_u32(1u);
        enc.put_u32(24u);
        enc.put_u32(0u);
        enc.put_cstr("krnl");
        enc.put_u32(0u);
        enc.put_u32(0u);
        enc.put_u32(0u);
        // AUTH_NONE verifier
        enc.put_u32(0u);
        enc.put_u32(0u);
        // COMPOUND4args
        enc.put_cstr("");           // tag
        enc.put_u32(1u);            // minorversion = 1 (NFSv4.1)
        enc.put_u32(num_ops);
        return enc;
    }

    void put_sequence(XdrEnc& enc) {
        seq_pending = true;
        enc.put_u32(kOpSequence);
        enc.put_fixed(session_id, 16);
        enc.put_u32(slot_seq);      // sa_sequenceid
        enc.put_u32(0u);            // sa_slotid
        enc.put_u32(0u);            // sa_highest_slotid
        enc.put_u32(0u);            // sa_cachethis = false
    }

    bool parse_sequence(XdrDec& dec) {
        const uint32_t op = dec.get_u32();
        const uint32_t st = dec.get_u32();
        if (!dec.ok || op != kOpSequence || st != kNfs4Ok) return false;
        dec.skip(16);               // sr_sessionid
        (void)dec.get_u32();        // sr_sequenceid
        (void)dec.get_u32();        // sr_slotid
        (void)dec.get_u32();        // sr_highest_slotid
        (void)dec.get_u32();        // sr_target_highest_slotid
        (void)dec.get_u32();        // sr_status_flags
        return dec.ok;
    }

    // Transmit tx_buf with Record Marking, receive full reply, validate RPC header & COMPOUND status.
    // Automatically reconnects TCP and retries once if an idle mounted connection was dropped by nfsd.
    bool call_compound(abi::IoRing& ring, const XdrEnc& enc, XdrDec& out_dec, uint32_t* out_status, uint32_t* out_res_ops) {
        if (!enc.ok) { seq_pending = false; return false; }
        const uint32_t rm = 0x80000000u | static_cast<uint32_t>(enc.pos);
        tx_buf[0] = static_cast<uint8_t>((rm >> 24) & 0xFFu);
        tx_buf[1] = static_cast<uint8_t>((rm >> 16) & 0xFFu);
        tx_buf[2] = static_cast<uint8_t>((rm >> 8)  & 0xFFu);
        tx_buf[3] = static_cast<uint8_t>(rm & 0xFFu);

        const bool had_seq = seq_pending;
        seq_pending = false;

        size_t total = 0;
        const bool was_mounted = mounted;
        const int max_attempts = was_mounted ? 2 : 1;
        for (int attempt = 0; attempt < max_attempts; ++attempt) {
            if (was_mounted && data_fd < 0) {
                if (!connect_tcp(ring, server_ip, server_port)) return false;
                mounted = true;
            }
            if (!tcp_write_all(ring, tx_buf, enc.pos + 4u)) {
                last_err = "tx";
                if (was_mounted) close_tcp(ring, /*keep_mounted=*/true);
                if (attempt + 1 < max_attempts) continue;
                return false;
            }

            total = 0;
            bool last = false;
            bool rx_ok = true;
            for (int frags = 0; !last && frags < 64; ++frags) {
                uint8_t hdr[4]{};
                if (!tcp_read_exact(ring, hdr, 4u)) {
                    last_err = "rx_hdr";
                    rx_ok = false;
                    break;
                }
                const uint32_t f = (static_cast<uint32_t>(hdr[0]) << 24) |
                                   (static_cast<uint32_t>(hdr[1]) << 16) |
                                   (static_cast<uint32_t>(hdr[2]) << 8) |
                                   static_cast<uint32_t>(hdr[3]);
                last = (f & 0x80000000u) != 0;
                const size_t flen = static_cast<size_t>(f & 0x7FFFFFFFu);
                if (flen > rpc_buf_cap - total) {
                    last_err = "rx_big"; last_status = static_cast<uint32_t>(flen);
                    rx_ok = false;
                    break;
                }
                if (flen > 0 && !tcp_read_exact(ring, rx_buf + total, flen)) {
                    last_err = "rx_body";
                    rx_ok = false;
                    break;
                }
                total += flen;
            }
            if (!rx_ok || !last) {
                if (rx_ok && !last) last_err = "rx_frag";
                if (was_mounted) close_tcp(ring, /*keep_mounted=*/true);
                if (attempt + 1 < max_attempts) continue;
                return false;
            }
            if (had_seq) ++slot_seq;
            ++rpc_count;
            break;
        }

        XdrDec dec(rx_buf, total);
        const uint32_t rxid = dec.get_u32();
        const uint32_t mtype = dec.get_u32();
        const uint32_t rstat = dec.get_u32();
        (void)dec.get_u32();        // verf flavor
        dec.get_opaque(nullptr, 0); // verf body
        const uint32_t astat = dec.get_u32();
        if (!dec.ok || rxid != xid || mtype != 1u || rstat != 0u || astat != 0u) {
            last_err = "rpc_hdr"; last_status = (rstat << 16) | (astat & 0xFFFFu);
            if (mounted && (!dec.ok || rxid != xid)) close_tcp(ring);
            return false;
        }

        const uint32_t cstatus = dec.get_u32();
        dec.get_opaque(nullptr, 0); // tag
        const uint32_t nres = dec.get_u32();
        if (!dec.ok) return false;
        if (out_status) *out_status = cstatus;
        if (out_res_ops) *out_res_ops = nres;
        out_dec = dec;
        return true;
    }

    // Establish NFSv4.1 session: EXCHANGE_ID -> CREATE_SESSION -> RECLAIM_COMPLETE + PUTROOTFH (+ export LOOKUP) + GETFH
    bool mount(abi::IoRing& ring, const char* ip, const char* port, const char* exp_path) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (mount_once(ring, ip, port, exp_path)) return true;
            close_tcp(ring);
        }
        return false;
    }

    bool mount_once(abi::IoRing& ring, const char* ip, const char* port, const char* exp_path) {
        last_err = "none"; last_status = 0;
        if (!connect_tcp(ring, ip, port)) return false;

        // 1. EXCHANGE_ID (use unique verifier per boot/mount so server never returns NFS4ERR_COMPLETE_ALREADY)
        {
            XdrEnc enc = begin_compound(1u);
            enc.put_u32(kOpExchangeId);
            uint8_t verf[8] = {'K','R','N','L','4','1','0','1'};
            const int32_t ufd = open_retry(ring, "/dev/urandom", abi::kOpenRead);
            if (ufd >= 0) {
                abi::Sqe rsq = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(ufd),
                                             reinterpret_cast<uintptr_t>(verf), 8u, 0, 223);
                (void)usr::ring_call(ring, rsq);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ufd), 0, 0, 0, 224));
            }
            enc.put_fixed(verf, 8);
            enc.put_cstr("krnl-nfs41-client");
            enc.put_u32(0u); // eia_flags
            enc.put_u32(0u); // SP4_NONE
            enc.put_u32(0u); // eia_client_impl_id len = 0

            XdrDec dec(nullptr, 0);
            uint32_t cst = 0, nres = 0;
            if (!call_compound(ring, enc, dec, &cst, &nres)) {
                close_tcp(ring); return false;
            }
            if (cst != kNfs4Ok || nres < 1) {
                last_err = "exch_id"; last_status = cst;
                close_tcp(ring); return false;
            }
            const uint32_t op = dec.get_u32();
            const uint32_t st = dec.get_u32();
            if (!dec.ok || op != kOpExchangeId || st != kNfs4Ok) { last_err = "exch_op"; last_status = st; close_tcp(ring); return false; }
            client_id = dec.get_u64();
            create_seq = dec.get_u32();
        }

        // 2. CREATE_SESSION
        {
            XdrEnc enc = begin_compound(1u);
            enc.put_u32(kOpCreateSession);
            enc.put_u64(client_id);
            enc.put_u32(create_seq);
            enc.put_u32(0u); // csa_flags
            auto put_chan = [&](uint32_t max_reqs) {
                enc.put_u32(0u);                                // headerpadsize
                enc.put_u32(static_cast<uint32_t>(rpc_buf_cap)); // maxrequestsize
                enc.put_u32(static_cast<uint32_t>(rpc_buf_cap)); // maxresponsesize
                enc.put_u32(static_cast<uint32_t>(rpc_buf_cap)); // maxresponsesize_cached
                enc.put_u32(16u);                               // maxoperations
                enc.put_u32(max_reqs);
                enc.put_u32(0u);                                // rdma_ird len
            };
            put_chan(4u);
            put_chan(1u);
            enc.put_u32(0x40000000u); // cb_program
            enc.put_u32(1u);          // sec_parms count
            enc.put_u32(0u);          // AUTH_NONE

            XdrDec dec(nullptr, 0);
            uint32_t cst = 0, nres = 0;
            if (!call_compound(ring, enc, dec, &cst, &nres)) {
                close_tcp(ring); return false;
            }
            if (cst != kNfs4Ok || nres < 1) {
                last_err = "csess"; last_status = cst;
                close_tcp(ring); return false;
            }
            const uint32_t op = dec.get_u32();
            const uint32_t st = dec.get_u32();
            if (!dec.ok || op != kOpCreateSession || st != kNfs4Ok) { last_err = "csess_op"; last_status = st; close_tcp(ring); return false; }
            dec.get_fixed(session_id, 16);
            (void)dec.get_u32(); // csr_sequenceid
            slot_seq = 1u;
        }

        // 3. SEQUENCE + RECLAIM_COMPLETE + PUTROOTFH + [LOOKUP export...] + GETFH
        {
            // Count export path components
            uint32_t comps = 0;
            const char* q = exp_path;
            while (*q != '\0') {
                while (*q == '/') ++q;
                if (*q == '\0') break;
                ++comps;
                while (*q != '\0' && *q != '/') ++q;
            }
            XdrEnc enc = begin_compound(4u + comps);
            put_sequence(enc);
            enc.put_u32(kOpReclaimComplete);
            enc.put_u32(0u); // rca_one_fs = false
            enc.put_u32(kOpPutRootFh);
            q = exp_path;
            while (*q != '\0') {
                while (*q == '/') ++q;
                if (*q == '\0') break;
                const char* s = q;
                while (*q != '\0' && *q != '/') ++q;
                enc.put_u32(kOpLookup);
                enc.put_str(s, static_cast<size_t>(q - s));
            }
            enc.put_u32(kOpGetFh);

            XdrDec dec(nullptr, 0);
            uint32_t cst = 0, nres = 0;
            if (!call_compound(ring, enc, dec, &cst, &nres)) {
                close_tcp(ring); return false;
            }
            if (cst != kNfs4Ok || nres < 4u + comps) {
                last_err = "lookup"; last_status = cst;
                close_tcp(ring); return false;
            }
            if (!parse_sequence(dec)) { close_tcp(ring); return false; }
            if (dec.get_u32() != kOpReclaimComplete || dec.get_u32() != kNfs4Ok) { close_tcp(ring); return false; }
            if (dec.get_u32() != kOpPutRootFh || dec.get_u32() != kNfs4Ok) { close_tcp(ring); return false; }
            for (uint32_t i = 0; i < comps; ++i) {
                if (dec.get_u32() != kOpLookup || dec.get_u32() != kNfs4Ok) { close_tcp(ring); return false; }
            }
            if (dec.get_u32() != kOpGetFh || dec.get_u32() != kNfs4Ok) { close_tcp(ring); return false; }
            root_fh.len = dec.get_opaque(root_fh.data, sizeof(root_fh.data));
            if (!dec.ok || root_fh.len == 0 || root_fh.len > kMaxFhLen) { close_tcp(ring); return false; }
        }

        // Save mount metadata
        size_t i = 0;
        for (; ip[i] != '\0' && i + 1 < sizeof(server_ip); ++i) server_ip[i] = ip[i];
        server_ip[i] = '\0';
        i = 0;
        for (; port[i] != '\0' && i + 1 < sizeof(server_port); ++i) server_port[i] = port[i];
        server_port[i] = '\0';
        i = 0;
        for (; exp_path[i] != '\0' && i + 1 < sizeof(export_path); ++i) export_path[i] = exp_path[i];
        export_path[i] = '\0';
        mounted = true;
        return true;
    }

    // Helper: parse GETATTR(TYPE|SIZE) response payload
    bool parse_getattr(XdrDec& dec, uint32_t* out_type, uint64_t* out_size) {
        if (dec.get_u32() != kOpGetAttr || dec.get_u32() != kNfs4Ok) return false;
        const uint32_t bmlen = dec.get_u32();
        if (!dec.ok || bmlen > 16u) return false;
        uint32_t bm0 = 0;
        for (uint32_t i = 0; i < bmlen && dec.ok; ++i) {
            const uint32_t w = dec.get_u32();
            if (i == 0) bm0 = w;
        }
        const uint32_t attr_len = dec.get_u32();
        const size_t attr_start = dec.pos;
        uint32_t ftype = kNf4Reg;
        uint64_t fsize = 0;
        if (bm0 & kFattrTypeBit) ftype = dec.get_u32();
        if (bm0 & kFattrSizeBit) fsize = dec.get_u64();
        const size_t consumed = dec.pos - attr_start;
        if (!dec.ok || consumed > attr_len) return false;
        if (consumed < attr_len) dec.skip(attr_len - consumed);
        else {
            const size_t pad = (4u - (attr_len & 3u)) & 3u;
            if (pad > 0 && dec.pos + pad <= dec.len) dec.pos += pad;
        }
        if (out_type) *out_type = ftype;
        if (out_size) *out_size = fsize;
        return dec.ok;
    }

    // Lookup path relative to root_fh and optionally fetch FH + TYPE + SIZE
    bool lookup_path(abi::IoRing& ring, const char* path, size_t plen,
                     NfsFh* out_fh, uint32_t* out_type, uint64_t* out_size) {
        if (!mounted) return false;
        uint32_t comps = 0;
        size_t pos = 0;
        while (pos < plen) {
            while (pos < plen && path[pos] == '/') ++pos;
            if (pos >= plen) break;
            const size_t s = pos;
            while (pos < plen && path[pos] != '/') ++pos;
            if (pos - s == 1u && path[s] == '.') continue;
            ++comps;
        }
        const uint32_t nops = 2u + comps + (out_fh ? 1u : 0u) + ((out_type || out_size) ? 1u : 0u);
        XdrEnc enc = begin_compound(nops);
        put_sequence(enc);
        enc.put_u32(kOpPutFh);
        enc.put_opaque(root_fh.data, root_fh.len);
        pos = 0;
        while (pos < plen) {
            while (pos < plen && path[pos] == '/') ++pos;
            if (pos >= plen) break;
            const size_t s = pos;
            while (pos < plen && path[pos] != '/') ++pos;
            if (pos - s == 1u && path[s] == '.') continue;
            enc.put_u32(kOpLookup);
            enc.put_str(path + s, pos - s);
        }
        if (out_fh) enc.put_u32(kOpGetFh);
        if (out_type || out_size) {
            enc.put_u32(kOpGetAttr);
            enc.put_u32(1u);
            enc.put_u32(kFattrTypeBit | kFattrSizeBit);
        }

        XdrDec dec(nullptr, 0);
        uint32_t cst = 1, nres = 0;
        if (!call_compound(ring, enc, dec, &cst, &nres)) return false;
        if (!parse_sequence(dec) || cst != kNfs4Ok) return false;
        if (dec.get_u32() != kOpPutFh || dec.get_u32() != kNfs4Ok) return false;
        for (uint32_t i = 0; i < comps; ++i) {
            if (dec.get_u32() != kOpLookup || dec.get_u32() != kNfs4Ok) return false;
        }
        if (out_fh) {
            if (dec.get_u32() != kOpGetFh || dec.get_u32() != kNfs4Ok) return false;
            out_fh->len = dec.get_opaque(out_fh->data, sizeof(out_fh->data));
            if (!dec.ok || out_fh->len == 0 || out_fh->len > kMaxFhLen) return false;
        }
        if (out_type || out_size) {
            if (!parse_getattr(dec, out_type, out_size)) return false;
        }
        return dec.ok;
    }

    // OPEN file (existing or create) in parent dir FH
    bool open_file(abi::IoRing& ring, const NfsFh& dir_fh, const char* name, size_t nlen,
                   uint32_t open_flags, uint32_t owner_id, NfsFh* out_fh, NfsStateId* out_sid) {
        if (!mounted) return false;
        const bool want_create = (open_flags & abi::kOpenCreate) != 0;
        const uint32_t access = ((open_flags & abi::kOpenWrite) && (open_flags & abi::kOpenRead))
                                ? kOpenAccessBoth
                                : ((open_flags & abi::kOpenWrite) ? kOpenAccessWrite : kOpenAccessRead);
        uint8_t owner_buf[8] = {
            'k', 'r', 'n', 'l',
            static_cast<uint8_t>((owner_id >> 24) & 0xFFu),
            static_cast<uint8_t>((owner_id >> 16) & 0xFFu),
            static_cast<uint8_t>((owner_id >> 8) & 0xFFu),
            static_cast<uint8_t>(owner_id & 0xFFu),
        };
        XdrEnc enc = begin_compound(4u);
        put_sequence(enc);
        enc.put_u32(kOpPutFh);
        enc.put_opaque(dir_fh.data, dir_fh.len);
        enc.put_u32(kOpOpen);
        enc.put_u32(0u);        // seqid (ignored in NFSv4.1)
        enc.put_u32(access | 0x00000400u); // share_access | OPEN4_SHARE_ACCESS_WANT_NO_DELEG
        enc.put_u32(0u);        // share_deny = NONE
        enc.put_u64(client_id); // owner.clientid
        enc.put_opaque(owner_buf, sizeof(owner_buf)); // per-fid open_owner so concurrent opens get distinct stateids
        if (want_create) {
            enc.put_u32(1u);    // OPEN4_CREATE
            enc.put_u32(0u);    // UNCHECKED4
            enc.put_u32(2u);    // attrmask: 2 words
            enc.put_u32(0u);
            enc.put_u32(kFattrModeBit);
            enc.put_u32(4u);    // attr_vals len = 4
            enc.put_u32(0644u); // mode
        } else {
            enc.put_u32(0u);    // OPEN4_NOCREATE
        }
        enc.put_u32(0u);        // CLAIM_NULL
        enc.put_str(name, nlen);
        enc.put_u32(kOpGetFh);

        XdrDec dec(nullptr, 0);
        uint32_t cst = 1, nres = 0;
        if (!call_compound(ring, enc, dec, &cst, &nres)) return false;
        if (!parse_sequence(dec) || cst != kNfs4Ok) return false;
        if (dec.get_u32() != kOpPutFh || dec.get_u32() != kNfs4Ok) return false;
        if (dec.get_u32() != kOpOpen || dec.get_u32() != kNfs4Ok) return false;
        out_sid->seqid = dec.get_u32();
        dec.get_fixed(out_sid->other, 12);
        // change_info4 (atomic:u32, before:u64, after:u64) + rflags:u32
        (void)dec.get_u32(); (void)dec.get_u64(); (void)dec.get_u64();
        (void)dec.get_u32();
        // attrset bitmap
        const uint32_t abm = dec.get_u32();
        if (!dec.ok || abm > 16u) return false;
        for (uint32_t i = 0; i < abm && dec.ok; ++i) (void)dec.get_u32();
        // delegation: OPEN_DELEGATE_NONE (0) or OPEN_DELEGATE_NONE_EXT (3)
        const uint32_t deleg = dec.get_u32();
        if (deleg == 3u) {
            const uint32_t why = dec.get_u32();
            if (why == 1u || why == 2u) (void)dec.get_u32(); // ond_server_will_push_deleg / signal_avail
        } else if (deleg != 0u) {
            return false;
        }
        if (dec.get_u32() != kOpGetFh || dec.get_u32() != kNfs4Ok) return false;
        out_fh->len = dec.get_opaque(out_fh->data, sizeof(out_fh->data));
        if (!dec.ok || out_fh->len == 0 || out_fh->len > kMaxFhLen) return false;
        if ((open_flags & abi::kOpenTrunc) != 0u) {
            if (!setattr_size(ring, *out_fh, *out_sid, 0u)) return false;
        }
        return true;
    }

    bool setattr_size(abi::IoRing& ring, const NfsFh& fh, const NfsStateId& sid, uint64_t new_size) {
        if (!mounted || fh.len == 0) return false;
        XdrEnc enc = begin_compound(3u);
        put_sequence(enc);
        enc.put_u32(kOpPutFh);
        enc.put_opaque(fh.data, fh.len);
        enc.put_u32(kOpSetAttr);
        enc.put_u32(sid.seqid);
        enc.put_fixed(sid.other, 12);
        enc.put_u32(1u);            // attrmask: 1 word
        enc.put_u32(kFattrSizeBit); // FATTR4_SIZE (4)
        enc.put_u32(8u);            // attr_vals len = 8
        enc.put_u64(new_size);

        XdrDec dec(nullptr, 0);
        uint32_t cst = 1, nres = 0;
        if (!call_compound(ring, enc, dec, &cst, &nres)) return false;
        if (!parse_sequence(dec) || cst != kNfs4Ok) return false;
        if (dec.get_u32() != kOpPutFh || dec.get_u32() != kNfs4Ok) return false;
        if (dec.get_u32() != kOpSetAttr || dec.get_u32() != kNfs4Ok) return false;
        return dec.ok;
    }

    void close_file(abi::IoRing& ring, const NfsFh& fh, const NfsStateId& sid, bool commit_writes = false) {
        if (!mounted || fh.len == 0) return;
        XdrEnc enc = begin_compound(commit_writes ? 4u : 3u);
        put_sequence(enc);
        enc.put_u32(kOpPutFh);
        enc.put_opaque(fh.data, fh.len);
        if (commit_writes) {
            enc.put_u32(kOpCommit);
            enc.put_u64(0u); // offset = 0
            enc.put_u32(0u); // count = 0 (commit to EOF)
        }
        enc.put_u32(kOpClose);
        enc.put_u32(0u); // seqid
        enc.put_u32(sid.seqid);
        enc.put_fixed(sid.other, 12);
        XdrDec dec(nullptr, 0);
        uint32_t cst = 1, nres = 0;
        if (call_compound(ring, enc, dec, &cst, &nres)) {
            (void)parse_sequence(dec);
        }
    }

    int32_t read_file(abi::IoRing& ring, const NfsFh& fh, const NfsStateId& sid,
                      uint64_t offset, uint32_t count, char* dst) {
        if (!mounted) return abi::kErrInval;
        if (count > max_nfs_read) count = static_cast<uint32_t>(max_nfs_read);
        XdrEnc enc = begin_compound(3u);
        put_sequence(enc);
        enc.put_u32(kOpPutFh);
        enc.put_opaque(fh.data, fh.len);
        enc.put_u32(kOpRead);
        enc.put_u32(sid.seqid);
        enc.put_fixed(sid.other, 12);
        enc.put_u64(offset);
        enc.put_u32(count);

        XdrDec dec(nullptr, 0);
        uint32_t cst = 1, nres = 0;
        if (!call_compound(ring, enc, dec, &cst, &nres)) return abi::kErrInval;
        if (!parse_sequence(dec) || cst != kNfs4Ok) return abi::kErrInval;
        if (dec.get_u32() != kOpPutFh || dec.get_u32() != kNfs4Ok) return abi::kErrInval;
        if (dec.get_u32() != kOpRead || dec.get_u32() != kNfs4Ok) return abi::kErrInval;
        (void)dec.get_u32(); // eof
        const uint32_t n = dec.get_opaque(dst, count);
        const uint32_t clamped = (n < count) ? n : count;
        return dec.ok ? static_cast<int32_t>(clamped) : abi::kErrInval;
    }

    int32_t write_file(abi::IoRing& ring, const NfsFh& fh, const NfsStateId& sid,
                       uint64_t offset, const char* src, uint32_t count) {
        if (!mounted) return abi::kErrInval;
        if (count > max_nfs_write) count = static_cast<uint32_t>(max_nfs_write);
        XdrEnc enc = begin_compound(3u);
        put_sequence(enc);
        enc.put_u32(kOpPutFh);
        enc.put_opaque(fh.data, fh.len);
        enc.put_u32(kOpWrite);
        enc.put_u32(sid.seqid);
        enc.put_fixed(sid.other, 12);
        enc.put_u64(offset);
        enc.put_u32(0u); // UNSTABLE4 (avoids per-chunk server fsync stall)
        enc.put_opaque(src, count);

        XdrDec dec(nullptr, 0);
        uint32_t cst = 1, nres = 0;
        if (!call_compound(ring, enc, dec, &cst, &nres)) return abi::kErrInval;
        if (!parse_sequence(dec) || cst != kNfs4Ok) return abi::kErrInval;
        if (dec.get_u32() != kOpPutFh || dec.get_u32() != kNfs4Ok) return abi::kErrInval;
        if (dec.get_u32() != kOpWrite || dec.get_u32() != kNfs4Ok) return abi::kErrInval;
        const uint32_t wrote = dec.get_u32();
        (void)dec.get_u32(); // committed
        dec.skip(8);         // writeverf
        return dec.ok ? static_cast<int32_t>(wrote) : abi::kErrInval;
    }

    size_t readdir_list(abi::IoRing& ring, const NfsFh& dir_fh, char* out, size_t cap) {
        if (!mounted || cap == 0) return 0;
        uint64_t cookie = 0u;
        uint8_t cookieverf[8]{};
        size_t pos = 0;
        bool eof = false;

        for (uint32_t page = 0; page < 16u && !eof && pos + 1 < cap; ++page) {
            XdrEnc enc = begin_compound(3u);
            put_sequence(enc);
            enc.put_u32(kOpPutFh);
            enc.put_opaque(dir_fh.data, dir_fh.len);
            enc.put_u32(kOpReadDir);
            enc.put_u64(cookie);
            enc.put_fixed(cookieverf, 8);
            enc.put_u32(1024u);         // dircount
            enc.put_u32(2048u);         // maxcount
            enc.put_u32(0u);            // attr_request bitmap len = 0

            XdrDec dec(nullptr, 0);
            uint32_t cst = 1, nres = 0;
            if (!call_compound(ring, enc, dec, &cst, &nres)) break;
            if (!parse_sequence(dec) || cst != kNfs4Ok) break;
            if (dec.get_u32() != kOpPutFh || dec.get_u32() != kNfs4Ok) break;
            if (dec.get_u32() != kOpReadDir || dec.get_u32() != kNfs4Ok) break;
            dec.get_fixed(cookieverf, 8);

            bool got_entry = false;
            while (dec.ok && dec.get_u32() != 0u) {
                cookie = dec.get_u64();
                char name[128]{};
                const uint32_t nlen = dec.get_opaque(name, sizeof(name) - 1);
                // skip fattr4 (bitmap + opaque vals)
                const uint32_t bmlen = dec.get_u32();
                if (!dec.ok || bmlen > 16u) break;
                for (uint32_t i = 0; i < bmlen && dec.ok; ++i) (void)dec.get_u32();
                dec.get_opaque(nullptr, 0);
                if (!dec.ok) break;
                got_entry = true;
                const uint32_t copy_len = (nlen < sizeof(name) - 1) ? nlen : static_cast<uint32_t>(sizeof(name) - 1);
                if (pos > 0 && pos + 1 < cap) out[pos++] = ' ';
                for (uint32_t i = 0; i < copy_len && pos + 1 < cap; ++i) out[pos++] = name[i];
            }
            if (!dec.ok) break;
            eof = (dec.get_u32() != 0u) || !got_entry;
        }
        out[pos] = '\0';
        return pos;
    }

    bool mkdir_at(abi::IoRing& ring, const NfsFh& dir_fh, const char* name, size_t nlen) {
        if (!mounted) return false;
        XdrEnc enc = begin_compound(3u);
        put_sequence(enc);
        enc.put_u32(kOpPutFh);
        enc.put_opaque(dir_fh.data, dir_fh.len);
        enc.put_u32(kOpCreate);
        enc.put_u32(kNf4Dir);
        enc.put_str(name, nlen);
        enc.put_u32(2u); // attrmask 2 words
        enc.put_u32(0u);
        enc.put_u32(kFattrModeBit);
        enc.put_u32(4u);
        enc.put_u32(0755u);

        XdrDec dec(nullptr, 0);
        uint32_t cst = 1, nres = 0;
        if (!call_compound(ring, enc, dec, &cst, &nres)) return false;
        return parse_sequence(dec) && cst == kNfs4Ok;
    }

    bool remove_at(abi::IoRing& ring, const NfsFh& dir_fh, const char* name, size_t nlen) {
        if (!mounted) return false;
        XdrEnc enc = begin_compound(3u);
        put_sequence(enc);
        enc.put_u32(kOpPutFh);
        enc.put_opaque(dir_fh.data, dir_fh.len);
        enc.put_u32(kOpRemove);
        enc.put_str(name, nlen);

        XdrDec dec(nullptr, 0);
        uint32_t cst = 1, nres = 0;
        if (!call_compound(ring, enc, dec, &cst, &nres)) return false;
        return parse_sequence(dec) && cst == kNfs4Ok;
    }

    bool rename_at(abi::IoRing& ring, const NfsFh& src_dir, const char* old_n, size_t olen,
                   const NfsFh& dst_dir, const char* new_n, size_t nlen) {
        if (!mounted) return false;
        XdrEnc enc = begin_compound(5u);
        put_sequence(enc);
        enc.put_u32(kOpPutFh);
        enc.put_opaque(src_dir.data, src_dir.len);
        enc.put_u32(kOpSaveFh);
        enc.put_u32(kOpPutFh);
        enc.put_opaque(dst_dir.data, dst_dir.len);
        enc.put_u32(kOpRename);
        enc.put_str(old_n, olen);
        enc.put_str(new_n, nlen);

        XdrDec dec(nullptr, 0);
        uint32_t cst = 1, nres = 0;
        if (!call_compound(ring, enc, dec, &cst, &nres)) return false;
        return parse_sequence(dec) && cst == kNfs4Ok;
    }
};

// ---------------------------------------------------------------------------
// Open handle table + VFS server loop
// ---------------------------------------------------------------------------

constexpr size_t kMaxFids = 32;
struct OpenFid {
    bool       used = false;
    bool       is_dir = false;
    bool       dirty = false;
    NfsFh      fh{};
    NfsStateId sid{};
};
OpenFid g_fids[kMaxFids];
NfsClient g_nfs;

uint32_t alloc_fid() {
    for (size_t i = 0; i < kMaxFids; ++i) {
        if (!g_fids[i].used) {
            g_fids[i] = OpenFid{};
            g_fids[i].used = true;
            return static_cast<uint32_t>(i + 1u);
        }
    }
    return 0;
}

bool parse_mount_cmd(const char* s, size_t len, char* ip, size_t ip_cap,
                     char* port, size_t port_cap, char* exp_p, size_t exp_cap) {
    // Format: "mount <ip> [port] [export]"
    size_t p = 6;
    while (p < len && s[p] == ' ') ++p;
    size_t n = 0;
    while (p < len && s[p] != ' ' && s[p] != '\n' && s[p] != '\r' && n + 1 < ip_cap) ip[n++] = s[p++];
    ip[n] = '\0';
    if (n == 0) return false;

    while (p < len && s[p] == ' ') ++p;
    n = 0;
    while (p < len && s[p] != ' ' && s[p] != '\n' && s[p] != '\r' && n + 1 < port_cap) port[n++] = s[p++];
    if (n == 0) { port[0] = '2'; port[1] = '0'; port[2] = '4'; port[3] = '9'; port[4] = '\0'; }
    else port[n] = '\0';

    while (p < len && s[p] == ' ') ++p;
    n = 0;
    while (p < len && s[p] != ' ' && s[p] != '\n' && s[p] != '\r' && n + 1 < exp_cap) exp_p[n++] = s[p++];
    if (n == 0) { exp_p[0] = '/'; exp_p[1] = '\0'; }
    else exp_p[n] = '\0';
    return true;
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    static constexpr char kCtlPath[] = "/nfs/ctl";
    static constexpr char kMntPath[] = "/nfs";

    const int32_t ep_ctl = usr::ring_call(ring, usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kCtlPath), sizeof(kCtlPath) - 1, 0, 260));
    const int32_t ep_mnt = usr::ring_call(ring, usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kMntPath), sizeof(kMntPath) - 1,
        3u, 261));

    abi::IpcMsg msg{};
    for (;;) {
        const int32_t r = usr::ring_call(ring, usr::make_sqe(
            abi::OpCode::kIpcRecv, abi::kIpcRecvAny,
            reinterpret_cast<uintptr_t>(&msg), sizeof(msg), 0, 262));
        if (r <= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 264));
            continue;
        }

        const int32_t ep = static_cast<int32_t>(msg.reserved & 0xFFFFu);
        const uint32_t op = msg.op;
        int32_t reply_status = abi::kErrOk;

        if (ep == ep_ctl) {
            if (op == static_cast<uint32_t>(abi::OpCode::kRead)) {
                char* dst = (msg.shm_id != 0) ? map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len) : nullptr;
                if (!dst) {
                    reply_status = abi::kErrInval;
                } else {
                    char out[192]{};
                    size_t p = 0;
                    p = usr::append_str(out, p, "mounted=");
                    p = usr::append_uint(out, p, g_nfs.mounted ? 1u : 0u);
                    if (g_nfs.mounted) {
                        p = usr::append_str(out, p, " server=");
                        p = usr::append_str(out, p, g_nfs.server_ip);
                        p = usr::append_str(out, p, ":");
                        p = usr::append_str(out, p, g_nfs.server_port);
                        p = usr::append_str(out, p, " export=");
                        p = usr::append_str(out, p, g_nfs.export_path);
                    }
                    p = usr::append_str(out, p, " rpcs=");
                    p = usr::append_uint(out, p, g_nfs.rpc_count);
                    if (!g_nfs.mounted) {
                        p = usr::append_str(out, p, " err=");
                        p = usr::append_str(out, p, g_nfs.last_err);
                        p = usr::append_str(out, p, " st=");
                        p = usr::append_uint(out, p, g_nfs.last_status);
                    }
                    p = usr::append_str(out, p, "\n");
                    const size_t n = (p < msg.len) ? p : msg.len;
                    for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = out[i];
                    if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                    reply_status = static_cast<int32_t>(n);
                }
            } else if (op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                const char* src = msg.data;
                size_t wlen = msg.len;
                if (msg.shm_id != 0) {
                    const char* cbuf = map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len);
                    if (!cbuf) { reply_status = abi::kErrInval; goto send_reply; }
                    src = cbuf + msg.shm_offset;
                } else if (wlen > sizeof(msg.data)) {
                    wlen = sizeof(msg.data);
                }
                if (starts_with(src, wlen, "mount ")) {
                    char ip[32]{}, port[12]{}, exp_p[64]{};
                    for (size_t i = 0; i < kMaxFids; ++i) g_fids[i].used = false;
                    if (parse_mount_cmd(src, wlen, ip, sizeof(ip), port, sizeof(port), exp_p, sizeof(exp_p)) &&
                        g_nfs.mount(ring, ip, port, exp_p)) {
                        reply_status = static_cast<int32_t>(wlen);
                    } else {
                        reply_status = abi::kErrInval;
                    }
                } else if (starts_with(src, wlen, "umount")) {
                    g_nfs.close_tcp(ring);
                    for (size_t i = 0; i < kMaxFids; ++i) g_fids[i].used = false;
                    reply_status = static_cast<int32_t>(wlen);
                } else {
                    reply_status = abi::kErrInval;
                }
            } else if (op == static_cast<uint32_t>(abi::OpCode::kStat)) {
                reply_status = abi::kErrInval;
            }
            goto send_reply;
        }

        if (ep != ep_mnt || !g_nfs.mounted) {
            if (ep == ep_mnt && op == static_cast<uint32_t>(abi::OpCode::kClose) &&
                msg.fid > 0 && msg.fid <= kMaxFids) {
                g_fids[msg.fid - 1].used = false;
                reply_status = abi::kErrOk;
            } else {
                reply_status = abi::kErrNoEnt;
            }
            goto send_reply;
        }

        if (op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
            const size_t plen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            const uint32_t fid = alloc_fid();
            if (fid == 0) { reply_status = abi::kErrNoMem; goto send_reply; }
            OpenFid& f = g_fids[fid - 1];
            if (plen == 0 || (plen == 1u && msg.data[0] == '.')) {
                f.is_dir = true;
                f.fh = g_nfs.root_fh;
                reply_status = static_cast<int32_t>(fid);
            } else {
                uint32_t ftype = kNf4Reg;
                NfsFh fh{};
                const bool exists = g_nfs.lookup_path(ring, msg.data, plen, &fh, &ftype, nullptr);
                if (exists && ftype == kNf4Dir) {
                    f.is_dir = true;
                    f.fh = fh;
                    reply_status = static_cast<int32_t>(fid);
                } else {
                    const char* par = nullptr; const char* leaf = nullptr;
                    size_t parl = 0, leafl = 0;
                    NfsFh dir_fh{};
                    if (!split_parent(msg.data, plen, &par, &parl, &leaf, &leafl) ||
                        !g_nfs.lookup_path(ring, par, parl, &dir_fh, nullptr, nullptr) ||
                        !g_nfs.open_file(ring, dir_fh, leaf, leafl, msg.file_offset, fid, &f.fh, &f.sid)) {
                        f.used = false;
                        reply_status = abi::kErrNoEnt;
                    } else {
                        f.is_dir = false;
                        reply_status = static_cast<int32_t>(fid);
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            const uint32_t fid = msg.fid;
            if (fid == 0 || fid > kMaxFids || !g_fids[fid - 1].used) {
                reply_status = abi::kErrBadFd;
            } else {
                char* dst = (msg.shm_id != 0) ? map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len) : nullptr;
                if (!dst) {
                    reply_status = abi::kErrInval;
                } else {
                    const OpenFid& f = g_fids[fid - 1];
                    if (f.is_dir) {
                        static char lbuf[2048];
                        const size_t lpos = g_nfs.readdir_list(ring, f.fh, lbuf, sizeof(lbuf));
                        const size_t n = (lpos < msg.len) ? lpos : msg.len;
                        if (dst) {
                            for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = lbuf[i];
                            if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                        }
                        reply_status = static_cast<int32_t>(n);
                    } else {
                        const int32_t n = g_nfs.read_file(ring, f.fh, f.sid, msg.file_offset, msg.len,
                                                          dst ? (dst + msg.shm_offset) : nullptr);
                        if (n >= 0 && dst && static_cast<uint32_t>(n) < msg.len) {
                            dst[msg.shm_offset + static_cast<uint32_t>(n)] = '\0';
                        }
                        reply_status = n;
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
            const uint32_t fid = msg.fid;
            if (fid == 0 || fid > kMaxFids || !g_fids[fid - 1].used || g_fids[fid - 1].is_dir) {
                reply_status = abi::kErrBadFd;
            } else {
                const char* src = msg.data;
                size_t wlen = msg.len;
                if (msg.shm_id != 0) {
                    const char* cbuf = map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len);
                    if (!cbuf) { reply_status = abi::kErrInval; goto send_reply; }
                    src = cbuf + msg.shm_offset;
                } else if (wlen > sizeof(msg.data)) {
                    wlen = sizeof(msg.data);
                }
                reply_status = g_nfs.write_file(ring, g_fids[fid - 1].fh, g_fids[fid - 1].sid,
                                                msg.file_offset, src, static_cast<uint32_t>(wlen));
                if (reply_status > 0) g_fids[fid - 1].dirty = true;
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kClose)) {
            const uint32_t fid = msg.fid;
            if (fid > 0 && fid <= kMaxFids && g_fids[fid - 1].used) {
                if (!g_fids[fid - 1].is_dir) {
                    g_nfs.close_file(ring, g_fids[fid - 1].fh, g_fids[fid - 1].sid, g_fids[fid - 1].dirty);
                }
                g_fids[fid - 1].used = false;
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kStat)) {
            const size_t stlen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            uint32_t ftype = kNf4Reg;
            uint64_t fsize = 0;
            if (!g_nfs.lookup_path(ring, msg.data, stlen, nullptr, &ftype, &fsize)) {
                reply_status = abi::kErrNoEnt;
            } else {
                const uint32_t kind = (ftype == kNf4Dir) ? 2u : 1u;
                const uint32_t sz32 = (kind == 2u) ? 0u : static_cast<uint32_t>(fsize);
                abi::StatInfo st{};
                st.kind = kind;
                st.size = sz32;
                st.blocks = (sz32 + 511u) / 512u;
                if (msg.shm_id != 0) {
                    char* dst = map_client_shm(ring, msg.shm_id, msg.shm_offset, sizeof(st));
                    if (dst) {
                        const auto* s = reinterpret_cast<const uint8_t*>(&st);
                        for (size_t i = 0; i < sizeof(st); ++i) dst[msg.shm_offset + i] = static_cast<char>(s[i]);
                    }
                }
                reply_status = static_cast<int32_t>((kind << 28) | (sz32 & 0x0FFFFFFFu));
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kMkdir)) {
            const size_t mlen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            const char* par = nullptr; const char* leaf = nullptr;
            size_t parl = 0, leafl = 0;
            NfsFh dir_fh{};
            if (!split_parent(msg.data, mlen, &par, &parl, &leaf, &leafl) ||
                !g_nfs.lookup_path(ring, par, parl, &dir_fh, nullptr, nullptr) ||
                !g_nfs.mkdir_at(ring, dir_fh, leaf, leafl)) {
                reply_status = abi::kErrInval;
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kUnlink)) {
            const size_t ulen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            const char* par = nullptr; const char* leaf = nullptr;
            size_t parl = 0, leafl = 0;
            NfsFh dir_fh{};
            if (!split_parent(msg.data, ulen, &par, &parl, &leaf, &leafl) ||
                !g_nfs.lookup_path(ring, par, parl, &dir_fh, nullptr, nullptr) ||
                !g_nfs.remove_at(ring, dir_fh, leaf, leafl)) {
                reply_status = abi::kErrInval;
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kRename)) {
            const size_t slen = msg.len;
            if (slen == 0 || slen >= sizeof(msg.data) - 1u) {
                reply_status = abi::kErrInval;
            } else {
                const char* src = msg.data;
                const char* dst = msg.data + slen + 1;
                size_t dlen = 0;
                while (slen + 1 + dlen < sizeof(msg.data) && dst[dlen] != '\0') ++dlen;
                const char* sp = nullptr; const char* sl = nullptr;
                const char* dp = nullptr; const char* dl = nullptr;
                size_t spl = 0, sll = 0, dpl = 0, dll = 0;
                NfsFh sdir{}, ddir{};
                if (!split_parent(src, slen, &sp, &spl, &sl, &sll) ||
                    !split_parent(dst, dlen, &dp, &dpl, &dl, &dll) ||
                    !g_nfs.lookup_path(ring, sp, spl, &sdir, nullptr, nullptr) ||
                    !g_nfs.lookup_path(ring, dp, dpl, &ddir, nullptr, nullptr) ||
                    !g_nfs.rename_at(ring, sdir, sl, sll, ddir, dl, dll)) {
                    reply_status = abi::kErrInval;
                }
            }
        } else {
            reply_status = abi::kErrNotImpl;
        }

    send_reply:
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id,
                                           0, 0, static_cast<uint32_t>(reply_status), 263));
    }
}
