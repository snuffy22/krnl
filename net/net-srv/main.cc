// Dual-stack IPv4/IPv6 TCP/UDP/ICMP/DHCP/DNS/SNTP network server (/net/*)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/endian.h"
#include "common/ring_client.h"
#include "drivers/nic.h"

namespace {

uintptr_t shm_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000120000ULL;
#else
    return 0x10120000U;
#endif
}

// Dynamically sized TFTP buffer, TCP receive buffer, and advertised window (scaled from NIC RX ring at boot).
size_t   g_tftp_cap = 0;

constexpr size_t kMaxMappedShm = 64;
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
constexpr uintptr_t kShmSlotStride = 0x40000u; // 256 KiB per SHM slot (supports 64 KiB client SHMs)
constexpr size_t kMaxTcpRxBufCap   = 262144u;  // Up to 256 KiB per-connection dynamic TCP RX buffer
#else
constexpr uintptr_t kShmSlotStride = 0x20000u; // 128 KiB per SHM slot
constexpr size_t kMaxTcpRxBufCap   = 65536u;   // Up to 64 KiB per-connection dynamic TCP RX buffer on 32-bit
#endif
size_t   g_tcp_rx_buf_cap  = 32768u;
uint32_t g_tcp_max_adv_wnd = 16384u;
uint8_t  g_tcp_rx_wscale   = 0u;
inline uint16_t tcp_adv_wnd(size_t avail) {
    if (avail > g_tcp_max_adv_wnd) avail = g_tcp_max_adv_wnd;
    if (avail > 65535u) avail = 65535u;
    return static_cast<uint16_t>(avail);
}
uintptr_t g_shm_va[kMaxMappedShm];

char* map_client_shm(abi::IoRing& ring, uint32_t shm_id, uint32_t off = 0, uint32_t len = 0) {
    if (shm_id == 0 || shm_id >= kMaxMappedShm) return nullptr;
    if (off > 65536u || len > 65536u - off) return nullptr;
    if (g_shm_va[shm_id] != 0) return reinterpret_cast<char*>(g_shm_va[shm_id]);
    const uintptr_t va = shm_va_base() + static_cast<uintptr_t>(shm_id) * kShmSlotStride;
    if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, shm_id, va, 0, 0, 200)) != 0) {
        return nullptr;
    }
    g_shm_va[shm_id] = va;
    return reinterpret_cast<char*>(va);
}

const char* resolve_msg_src(abi::IoRing& ring, const abi::IpcMsg& msg, size_t* out_len) {
    if (msg.shm_id != 0) {
        const char* base = map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len);
        if (!base) {
            *out_len = 0;
            return nullptr;
        }
        *out_len = msg.len;
        return base + msg.shm_offset;
    }
    *out_len = (msg.len <= sizeof(msg.data)) ? msg.len : sizeof(msg.data);
    return msg.data;
}

uint16_t ipv4_checksum(const uint8_t* hdr, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2) {
        sum += (static_cast<uint32_t>(hdr[i]) << 8) | hdr[i + 1];
    }
    if ((len & 1u) != 0u) {
        sum += static_cast<uint32_t>(hdr[len - 1]) << 8;
    }
    while ((sum >> 16) != 0) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum & 0xFFFFu);
}

uint16_t udp_ipv4_checksum(const uint8_t src_ip[4], const uint8_t dst_ip[4],
                           const uint8_t* udp, size_t udp_len) {
    uint32_t sum = 0;
    sum += (static_cast<uint32_t>(src_ip[0]) << 8) | src_ip[1];
    sum += (static_cast<uint32_t>(src_ip[2]) << 8) | src_ip[3];
    sum += (static_cast<uint32_t>(dst_ip[0]) << 8) | dst_ip[1];
    sum += (static_cast<uint32_t>(dst_ip[2]) << 8) | dst_ip[3];
    sum += 17u;
    sum += static_cast<uint32_t>(udp_len);
    for (size_t i = 0; i + 1 < udp_len; i += 2) {
        sum += (static_cast<uint32_t>(udp[i]) << 8) | udp[i + 1];
    }
    if ((udp_len & 1u) != 0u) {
        sum += static_cast<uint32_t>(udp[udp_len - 1]) << 8;
    }
    while ((sum >> 16) != 0) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    const uint16_t res = static_cast<uint16_t>(~sum & 0xFFFFu);
    return (res == 0u) ? 0xFFFFu : res;
}

size_t append_ip(char* dst, size_t pos, const uint8_t ip[4]) {
    for (size_t k = 0; k < 4; ++k) {
        if (k > 0) dst[pos++] = '.';
        pos = usr::append_uint(dst, pos, ip[k]);
    }
    return pos;
}

uint8_t mask_to_prefix(const uint8_t m[4]) {
    uint32_t v = (static_cast<uint32_t>(m[0]) << 24) |
                 (static_cast<uint32_t>(m[1]) << 16) |
                 (static_cast<uint32_t>(m[2]) << 8) | m[3];
    uint8_t bits = 0;
    while ((v & 0x80000000u) != 0u) {
        ++bits;
        v <<= 1;
    }
    return bits;
}

bool parse_ipv4_str(const char* s, size_t len, uint8_t out[4]) {
    size_t pos = 0;
    for (size_t oct = 0; oct < 4; ++oct) {
        uint32_t val = 0;
        bool any = false;
        while (pos < len && s[pos] >= '0' && s[pos] <= '9') {
            val = val * 10u + static_cast<uint32_t>(s[pos++] - '0');
            any = true;
        }
        if (!any || val > 255u) return false;
        out[oct] = static_cast<uint8_t>(val);
        if (oct < 3) {
            if (pos >= len || s[pos] != '.') return false;
            ++pos;
        }
    }
    return true;
}

constexpr size_t kFallbackConns = 8;
constexpr size_t kMaxOooSegs    = 8;
constexpr size_t kOooSegStride  = 1536u;

enum class ConnState : uint8_t { kFree = 0, kAllocated = 1, kEstablished = 2, kClosed = 3, kListening = 4 };

struct OooSeg {
    uint32_t seq;
    uint16_t len;
    bool     used;
};

struct NetConn {
    ConnState state;
    bool wire_tcp;
    bool is_v6;
    uint8_t wire_rx_flags;
    uint8_t dst_ip[4];
    uint8_t dst_ip6[16];
    uint16_t dst_port;
    uint16_t src_port;
    uint32_t seq;
    uint32_t ack;
    uint32_t peer_wnd;
    uint8_t  rx_wscale;
    uint8_t  peer_wscale;
    bool     wscale_ok;
    uint32_t tx_bytes;
    uint32_t retransmits;
    uint32_t rx_segs;
    uint32_t rx_ooo;
    uint32_t rx_ooo_reass;
    uint32_t rx_dup;
    uint32_t rx_trunc;
    uint32_t acks_tx;
    uint32_t wait_calls;
    uint32_t wait_to;
    uint32_t sleep_hits;
    int32_t peer_id;
    int32_t accept_q[4];
    uint8_t accept_head;
    uint8_t accept_tail;
    char*  rx_buf;
    size_t rx_cap;
    size_t rx_len;
    uint8_t* ooo_buf;
    OooSeg ooo_meta[kMaxOooSegs];
    char   rx_fallback[256];
};

inline uint16_t tcp_adv_wnd_conn(const NetConn& c, size_t avail) {
    uint32_t cap = g_tcp_max_adv_wnd;
    if (c.wscale_ok && c.rx_wscale > 0u) {
        const size_t scaled_cap = (c.rx_cap > 4096u) ? (c.rx_cap - 4096u) : c.rx_cap;
        if (scaled_cap > cap) cap = static_cast<uint32_t>(scaled_cap);
    }
    if (avail > cap) avail = cap;
    if (c.wscale_ok && c.rx_wscale > 0u) {
        avail >>= c.rx_wscale;
    }
    if (avail > 65535u) avail = 65535u;
    return static_cast<uint16_t>(avail);
}

inline void tcp_clear_ooo(NetConn& c) {
    for (size_t i = 0; i < kMaxOooSegs; ++i) c.ooo_meta[i].used = false;
}

inline void tcp_drain_ooo(NetConn& c) {
    if (!c.ooo_buf || !c.rx_buf) return;
    bool progress = true;
    while (progress) {
        progress = false;
        for (size_t i = 0; i < kMaxOooSegs; ++i) {
            if (!c.ooo_meta[i].used) continue;
            const uint32_t sseq = c.ooo_meta[i].seq;
            const size_t slen = c.ooo_meta[i].len;
            const int32_t diff = static_cast<int32_t>(sseq - c.ack);
            if (diff > 0) continue;
            const size_t skip = static_cast<size_t>(-diff);
            if (skip >= slen) {
                c.ooo_meta[i].used = false;
                progress = true;
                continue;
            }
            const size_t take = slen - skip;
            const size_t avail = (c.rx_cap > c.rx_len + 1u) ? (c.rx_cap - 1u - c.rx_len) : 0u;
            if (avail < take) return; // Keep in OOO until space opens
            net::nic_fast_copy(c.rx_buf + c.rx_len, c.ooo_buf + i * kOooSegStride + skip, take);
            c.rx_len += take;
            c.rx_buf[c.rx_len] = '\0';
            c.ack += static_cast<uint32_t>(take);
            c.ooo_meta[i].used = false;
            ++c.rx_ooo_reass;
            progress = true;
        }
    }
}

inline void tcp_ingest_segment(NetConn& c, uint32_t seg_seq, const uint8_t* data, size_t plen) {
    if (plen == 0 || !c.rx_buf) return;
    ++c.rx_segs;
    const int32_t diff = static_cast<int32_t>(seg_seq - c.ack);
    if (diff <= 0) {
        const size_t skip = static_cast<size_t>(-diff);
        if (skip >= plen) {
            ++c.rx_dup;
            return;
        }
        const size_t take = plen - skip;
        const size_t avail = (c.rx_cap > c.rx_len + 1u) ? (c.rx_cap - 1u - c.rx_len) : 0u;
        const size_t cp = (take < avail) ? take : avail;
        if (cp < take) ++c.rx_trunc;
        net::nic_fast_copy(c.rx_buf + c.rx_len, data + skip, cp);
        c.rx_len += cp;
        c.rx_buf[c.rx_len] = '\0';
        c.ack += static_cast<uint32_t>(cp);
        tcp_drain_ooo(c);
    } else {
        ++c.rx_ooo;
        // Buffer out-of-order segment in per-connection OOO slab for fast reassembly.
        if (c.ooo_buf && plen <= kOooSegStride && static_cast<size_t>(diff) < c.rx_cap) {
            for (size_t i = 0; i < kMaxOooSegs; ++i) {
                if (c.ooo_meta[i].used && c.ooo_meta[i].seq == seg_seq) return; // Already buffered
            }
            for (size_t i = 0; i < kMaxOooSegs; ++i) {
                if (!c.ooo_meta[i].used) {
                    net::nic_fast_copy(c.ooo_buf + i * kOooSegStride, data, plen);
                    c.ooo_meta[i].seq = seg_seq;
                    c.ooo_meta[i].len = static_cast<uint16_t>(plen);
                    c.ooo_meta[i].used = true;
                    break;
                }
            }
        }
    }
}

inline void ensure_conn_rx_buf(abi::IoRing& ring, NetConn& c, bool is_udp, size_t idx) {
    if (c.rx_buf != nullptr && c.rx_cap > 0) return;
    if (!is_udp) {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
        const uintptr_t va = 0x0000001002000000ULL + idx * 0x40000ULL;
        const uintptr_t ova = 0x0000001003000000ULL + idx * 0x4000ULL;
#else
        const uintptr_t va = 0x10B00000U + idx * 0x10000U;
        const uintptr_t ova = 0x10D00000U + idx * 0x4000U;
#endif
        if (!c.ooo_buf) {
            abi::Sqe omsq = usr::make_sqe(abi::OpCode::kMap, 0, ova,
                                          static_cast<uint32_t>(kMaxOooSegs * kOooSegStride),
                                          abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 206);
            if (usr::ring_call(ring, omsq) == 0) {
                c.ooo_buf = reinterpret_cast<uint8_t*>(ova);
            }
        }
        for (size_t want = g_tcp_rx_buf_cap; want >= 4096u; want >>= 1) {
            abi::Sqe msq = usr::make_sqe(abi::OpCode::kMap, 0, va, static_cast<uint32_t>(want),
                                         abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 205);
            if (usr::ring_call(ring, msq) == 0) {
                c.rx_buf = reinterpret_cast<char*>(va);
                c.rx_cap = want;
                return;
            }
        }
    } else {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
        const uintptr_t va = 0x0000001003200000ULL + idx * 0x4000ULL;
#else
        const uintptr_t va = 0x10D80000U + idx * 0x4000U;
#endif
        for (size_t want = 16384u; want >= 4096u; want >>= 1) {
            abi::Sqe msq = usr::make_sqe(abi::OpCode::kMap, 0, va, static_cast<uint32_t>(want),
                                         abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 205);
            if (usr::ring_call(ring, msq) == 0) {
                c.rx_buf = reinterpret_cast<char*>(va);
                c.rx_cap = want;
                return;
            }
        }
    }
    c.rx_buf = c.rx_fallback;
    c.rx_cap = sizeof(c.rx_fallback);
}

NetConn  g_tcp_conns_fallback[kFallbackConns];
NetConn  g_udp_conns_fallback[kFallbackConns];
NetConn* g_tcp_conns = g_tcp_conns_fallback;
NetConn* g_udp_conns = g_udp_conns_fallback;
size_t   g_max_conns = kFallbackConns;

inline void init_conn_tables(abi::IoRing& ring) {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    const uintptr_t base = 0x0000001001480000ULL;
    constexpr size_t kConnCandidates[] = {64u, 32u, 16u};
#else
    const uintptr_t base = 0x10A80000U;
    constexpr size_t kConnCandidates[] = {32u, 16u};
#endif
    for (size_t n : kConnCandidates) {
        const size_t bytes = ((n * sizeof(NetConn) * 2u) + 4095u) & ~static_cast<size_t>(4095u);
        abi::Sqe msq = usr::make_sqe(abi::OpCode::kMap, 0, base, static_cast<uint32_t>(bytes),
                                     abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 207);
        if (usr::ring_call(ring, msq) == 0) {
            g_tcp_conns = reinterpret_cast<NetConn*>(base);
            g_udp_conns = g_tcp_conns + n;
            g_max_conns = n;
            return;
        }
    }
}
uint16_t g_ephemeral_port = 40000u;
uint32_t g_tcp_isn = 0x10000u;

struct NetStack {
    net::NicDev* nic = nullptr;
    uint8_t my_ip[4]     = {10, 0, 2, 15};
    uint8_t gw_ip[4]     = {10, 0, 2, 2};
    uint8_t dns_ip[4]    = {10, 0, 2, 3};
    uint8_t subnet[4]    = {255, 255, 255, 0};
    uint8_t prefix_len   = 24;
    bool    dhcp_leased  = false;
    uint8_t gw_mac[6]    = {0, 0, 0, 0, 0, 0};
    bool    gw_ready     = false;

    // IPv6 dual-stack state (RFC 8200 / RFC 4861 NDP / RFC 4443 ICMPv6)
    uint8_t ip6_ll[16]     = {0xfe,0x80,0,0,0,0,0,0,0,0,0,0xff,0xfe,0,0,0};
    uint8_t ip6_global[16] = {0xfe,0xc0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x15};
    uint8_t ip6_gw[16]     = {0xfe,0xc0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x02};
    uint8_t ip6_gw_mac[6]  = {0,0,0,0,0,0};
    bool    ip6_gw_ready   = false;
    bool    ip6_slaac_ok   = false;
    uint32_t ip6_tx        = 0;
    uint32_t ip6_rx        = 0;
    uint32_t ndp_rx        = 0;

    void init_ipv6_from_mac() {
        // RFC 4291 EUI-64 link-local fe80::(mac[0]^2):mac[1]:mac[2]:ff:fe:mac[3]:mac[4]:mac[5]
        ip6_ll[0] = 0xfe; ip6_ll[1] = 0x80;
        for (size_t i = 2; i < 8; ++i) ip6_ll[i] = 0;
        ip6_ll[8]  = static_cast<uint8_t>(nic->mac[0] ^ 0x02u);
        ip6_ll[9]  = nic->mac[1];
        ip6_ll[10] = nic->mac[2];
        ip6_ll[11] = 0xff;
        ip6_ll[12] = 0xfe;
        ip6_ll[13] = nic->mac[3];
        ip6_ll[14] = nic->mac[4];
        ip6_ll[15] = nic->mac[5];
        // Global SLAAC interface ID matches EUI-64 under fec0::/64 (QEMU slirp default)
        ip6_global[0] = 0xfe; ip6_global[1] = 0xc0;
        for (size_t i = 2; i < 8; ++i) ip6_global[i] = 0;
        for (size_t i = 8; i < 16; ++i) ip6_global[i] = ip6_ll[i];
    }

    static uint16_t ipv6_checksum(const uint8_t src[16], const uint8_t dst[16],
                                  uint8_t next_hdr, const uint8_t* payload, size_t len) {
        uint32_t sum = 0;
        for (size_t i = 0; i < 16; i += 2) {
            sum += (static_cast<uint32_t>(src[i]) << 8) | src[i + 1];
            sum += (static_cast<uint32_t>(dst[i]) << 8) | dst[i + 1];
        }
        sum += static_cast<uint32_t>(len >> 16);
        sum += static_cast<uint32_t>(len & 0xFFFFu);
        sum += static_cast<uint32_t>(next_hdr);
        for (size_t i = 0; i + 1 < len; i += 2) {
            sum += (static_cast<uint32_t>(payload[i]) << 8) | payload[i + 1];
        }
        if (len & 1u) sum += static_cast<uint32_t>(payload[len - 1]) << 8;
        while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
        return static_cast<uint16_t>(~sum);
    }

    void send_ipv6(abi::IoRing& ring, const uint8_t dst_mac[6], const uint8_t src[16],
                   const uint8_t dst[16], uint8_t next_hdr, uint8_t hop_limit,
                   const uint8_t* payload, size_t plen) {
        if (plen > 1400u) return;
        static uint8_t pkt[14 + 40 + 1400]{};
        for (size_t i = 0; i < 54; ++i) pkt[i] = 0;
        for (size_t i = 0; i < 6; ++i) { pkt[i] = dst_mac[i]; pkt[6 + i] = nic->mac[i]; }
        pkt[12] = 0x86; pkt[13] = 0xDD; // EtherType IPv6
        uint8_t* ip6 = pkt + 14;
        ip6[0] = 0x60; // Version 6
        ip6[4] = static_cast<uint8_t>((plen >> 8) & 0xFFu);
        ip6[5] = static_cast<uint8_t>(plen & 0xFFu);
        ip6[6] = next_hdr;
        ip6[7] = hop_limit;
        for (size_t i = 0; i < 16; ++i) { ip6[8 + i] = src[i]; ip6[24 + i] = dst[i]; }
        for (size_t i = 0; i < plen; ++i) ip6[40 + i] = payload[i];
        ++ip6_tx;
        tx_frame(ring, pkt, 14 + 40 + plen);
    }

    void send_ndp_na(abi::IoRing& ring, const uint8_t dst_mac[6], const uint8_t dst_ip[16],
                     const uint8_t target[16]) {
        uint8_t na[32]{};
        na[0] = 136; // Neighbor Advertisement
        na[1] = 0;
        na[4] = 0x60; // Solicited + Override
        for (size_t i = 0; i < 16; ++i) na[8 + i] = target[i];
        na[24] = 2; na[25] = 1; // Target Link-Layer Address option
        for (size_t i = 0; i < 6; ++i) na[26 + i] = nic->mac[i];
        const uint16_t cs = ipv6_checksum(target, dst_ip, 58, na, sizeof(na));
        na[2] = static_cast<uint8_t>(cs >> 8);
        na[3] = static_cast<uint8_t>(cs & 0xFFu);
        send_ipv6(ring, dst_mac, target, dst_ip, 58, 255, na, sizeof(na));
    }

    static bool ip6_eq(const volatile uint8_t* a, const uint8_t b[16]) {
        for (size_t i = 0; i < 16; ++i) if (a[i] != b[i]) return false;
        return true;
    }

    bool ndp_solicit_router(abi::IoRing& ring) {
        const uint8_t all_routers_mac[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0x02};
        const uint8_t all_routers_ip[16] = {0xff, 0x02, 0,0,0,0,0,0,0,0,0,0,0,0,0, 0x02};
        uint8_t rs[16]{};
        rs[0] = 133; // Router Solicitation
        rs[8] = 1; rs[9] = 1; // Source Link-Layer Address option
        for (size_t i = 0; i < 6; ++i) rs[10 + i] = nic->mac[i];
        const uint16_t cs = ipv6_checksum(ip6_ll, all_routers_ip, 58, rs, sizeof(rs));
        rs[2] = static_cast<uint8_t>(cs >> 8);
        rs[3] = static_cast<uint8_t>(cs & 0xFFu);
        send_ipv6(ring, all_routers_mac, ip6_ll, all_routers_ip, 58, 255, rs, sizeof(rs));

        for (uint32_t spins = 0; spins < 150u; ++spins) {
            wait_rx_step(ring, spins, 4, 15);
            const volatile uint8_t* f = nullptr;
            uint32_t rlen = 0, tok = 0;
            for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                if (f && rlen >= 70 && f[12] == 0x86 && f[13] == 0xDD &&
                    (f[14] >> 4) == 6 && f[20] == 58) {
                    const size_t ip6_plen = (static_cast<size_t>(f[18]) << 8) | f[19];
                    const size_t ip6_end = (ip6_plen <= rlen - 54u) ? (54u + ip6_plen) : rlen;
                    ++ip6_rx;
                    const uint8_t itype = f[54];
                    if (itype == 134 && ip6_end >= 70u) { // Router Advertisement
                        ++ndp_rx;
                        for (size_t i = 0; i < 6; ++i) ip6_gw_mac[i] = f[6 + i];
                        ip6_gw_ready = true;
                        // Parse RA options starting at offset 54 + 16 = 70
                        size_t off = 70;
                        while (off + 2 <= ip6_end) {
                            const uint8_t otype = f[off];
                            const size_t olen = static_cast<size_t>(f[off + 1]) * 8u;
                            if (olen == 0 || off + olen > ip6_end) break;
                            if (otype == 1 && olen >= 8) {
                                for (size_t i = 0; i < 6; ++i) ip6_gw_mac[i] = f[off + 2 + i];
                            } else if (otype == 3 && olen >= 32) { // Prefix Information
                                for (size_t i = 0; i < 8; ++i) ip6_global[i] = f[off + 16 + i];
                                for (size_t i = 8; i < 16; ++i) ip6_global[i] = ip6_ll[i];
                                ip6_slaac_ok = true;
                            }
                            off += olen;
                        }
                        rx_repost(tok);
                        return true;
                    }
                }
                rx_repost(tok);
            }
        }
        return false;
    }

    bool ndp_resolve(abi::IoRing& ring, const uint8_t target[16], uint8_t out_mac[6]) {
        uint8_t sn_mac[6] = {0x33, 0x33, 0xff, target[13], target[14], target[15]};
        uint8_t sn_ip[16] = {0xff, 0x02, 0,0,0,0,0,0,0,0,0, 0x01, 0xff, target[13], target[14], target[15]};
        const uint8_t* src_ip = (target[0] == 0xfe && target[1] == 0x80) ? ip6_ll : ip6_global;
        uint8_t ns[32]{};
        ns[0] = 135; // Neighbor Solicitation
        for (size_t i = 0; i < 16; ++i) ns[8 + i] = target[i];
        ns[24] = 1; ns[25] = 1; // Source Link-Layer Address option
        for (size_t i = 0; i < 6; ++i) ns[26 + i] = nic->mac[i];
        const uint16_t cs = ipv6_checksum(src_ip, sn_ip, 58, ns, sizeof(ns));
        ns[2] = static_cast<uint8_t>(cs >> 8);
        ns[3] = static_cast<uint8_t>(cs & 0xFFu);
        send_ipv6(ring, sn_mac, src_ip, sn_ip, 58, 255, ns, sizeof(ns));

        for (uint32_t spins = 0; spins < 150u; ++spins) {
            wait_rx_step(ring, spins, 4, 15);
            const volatile uint8_t* f = nullptr;
            uint32_t rlen = 0, tok = 0;
            for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                if (f && rlen >= 78 && f[12] == 0x86 && f[13] == 0xDD &&
                    (f[14] >> 4) == 6 && f[20] == 58) {
                    ++ip6_rx;
                    if (f[54] == 136 && ip6_eq(f + 62, target)) { // Neighbor Advertisement
                        ++ndp_rx;
                        for (size_t i = 0; i < 6; ++i) out_mac[i] = f[6 + i];
                        if (rlen >= 86 && f[78] == 2 && f[79] == 1) {
                            for (size_t i = 0; i < 6; ++i) out_mac[i] = f[80 + i];
                        }
                        rx_repost(tok);
                        return true;
                    }
                }
                rx_repost(tok);
            }
        }
        return false;
    }

    bool ping6(abi::IoRing& ring, const uint8_t target[16], const uint8_t dst_mac[6], uint8_t* out_ttl) {
        const uint8_t* src_ip = (target[0] == 0xfe && target[1] == 0x80) ? ip6_ll : ip6_global;
        uint8_t echo[16]{};
        echo[0] = 128; // ICMPv6 Echo Request
        echo[4] = 0x4b; echo[5] = 0x52; // id = "KR"
        echo[6] = 0x00; echo[7] = 0x01; // seq = 1
        echo[8] = 'k'; echo[9] = 'r'; echo[10] = 'n'; echo[11] = 'l';
        echo[12] = 'i'; echo[13] = 'p'; echo[14] = 'v'; echo[15] = '6';
        const uint16_t cs = ipv6_checksum(src_ip, target, 58, echo, sizeof(echo));
        echo[2] = static_cast<uint8_t>(cs >> 8);
        echo[3] = static_cast<uint8_t>(cs & 0xFFu);
        send_ipv6(ring, dst_mac, src_ip, target, 58, 64, echo, sizeof(echo));

        for (uint32_t spins = 0; spins < 150u; ++spins) {
            wait_rx_step(ring, spins, 4, 15);
            const volatile uint8_t* f = nullptr;
            uint32_t rlen = 0, tok = 0;
            for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                if (f && rlen >= 62 && f[12] == 0x86 && f[13] == 0xDD &&
                    (f[14] >> 4) == 6 && f[20] == 58) {
                    ++ip6_rx;
                    const uint8_t itype = f[54];
                    if (itype == 135 && rlen >= 78) { // Answer incoming NDP NS
                        ++ndp_rx;
                        uint8_t smac[6]{}, sip[16]{};
                        for (size_t i = 0; i < 6; ++i) smac[i] = f[6 + i];
                        for (size_t i = 0; i < 16; ++i) sip[i] = f[22 + i];
                        if (ip6_eq(f + 62, ip6_ll)) send_ndp_na(ring, smac, sip, ip6_ll);
                        else if (ip6_eq(f + 62, ip6_global)) send_ndp_na(ring, smac, sip, ip6_global);
                    } else if (itype == 129 && f[58] == 0x4b && f[59] == 0x52) { // Echo Reply
                        if (out_ttl) *out_ttl = f[21];
                        rx_repost(tok);
                        return true;
                    }
                }
                rx_repost(tok);
            }
        }
        return false;
    }

    void send_udp6(abi::IoRing& ring, const uint8_t dst_mac[6], const uint8_t dst[16],
                   uint16_t sport, uint16_t dport, const uint8_t* data, size_t len) {
        if (len > 1200u) return;
        static uint8_t udp[8 + 1200]{};
        for (size_t i = 0; i < 8; ++i) udp[i] = 0;
        const uint16_t ulen = static_cast<uint16_t>(8 + len);
        udp[0] = static_cast<uint8_t>(sport >> 8); udp[1] = static_cast<uint8_t>(sport & 0xFFu);
        udp[2] = static_cast<uint8_t>(dport >> 8); udp[3] = static_cast<uint8_t>(dport & 0xFFu);
        udp[4] = static_cast<uint8_t>(ulen >> 8);  udp[5] = static_cast<uint8_t>(ulen & 0xFFu);
        for (size_t i = 0; i < len; ++i) udp[8 + i] = data[i];
        const uint8_t* src_ip = (dst[0] == 0xfe && dst[1] == 0x80) ? ip6_ll : ip6_global;
        uint16_t cs = ipv6_checksum(src_ip, dst, 17, udp, ulen);
        if (cs == 0) cs = 0xFFFFu;
        udp[6] = static_cast<uint8_t>(cs >> 8); udp[7] = static_cast<uint8_t>(cs & 0xFFu);
        send_ipv6(ring, dst_mac, src_ip, dst, 17, 64, udp, ulen);
    }

    void send_tcp6_segment(abi::IoRing& ring, const uint8_t dst_mac[6], const uint8_t dst_ip[16],
                           uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack,
                           uint8_t flags, const uint8_t* payload, size_t plen,
                           uint16_t rcv_wnd = static_cast<uint16_t>(g_tcp_max_adv_wnd)) {
        if (plen > 1360u) plen = 1360u;
        static uint8_t tcp[20 + 1360]{};
        for (size_t i = 0; i < 20; ++i) tcp[i] = 0;
        tcp[0] = static_cast<uint8_t>(sport >> 8); tcp[1] = static_cast<uint8_t>(sport & 0xFFu);
        tcp[2] = static_cast<uint8_t>(dport >> 8); tcp[3] = static_cast<uint8_t>(dport & 0xFFu);
        tcp[4] = static_cast<uint8_t>((seq >> 24) & 0xFFu);
        tcp[5] = static_cast<uint8_t>((seq >> 16) & 0xFFu);
        tcp[6] = static_cast<uint8_t>((seq >> 8) & 0xFFu);
        tcp[7] = static_cast<uint8_t>(seq & 0xFFu);
        tcp[8] = static_cast<uint8_t>((ack >> 24) & 0xFFu);
        tcp[9] = static_cast<uint8_t>((ack >> 16) & 0xFFu);
        tcp[10] = static_cast<uint8_t>((ack >> 8) & 0xFFu);
        tcp[11] = static_cast<uint8_t>(ack & 0xFFu);
        tcp[12] = 0x50u;
        tcp[13] = flags;
        tcp[14] = static_cast<uint8_t>(rcv_wnd >> 8);
        tcp[15] = static_cast<uint8_t>(rcv_wnd & 0xFFu);
        for (size_t i = 0; i < plen; ++i) tcp[20 + i] = payload[i];
        const uint8_t* src_ip = (dst_ip[0] == 0xfe && dst_ip[1] == 0x80) ? ip6_ll : ip6_global;
        const uint16_t cs = ipv6_checksum(src_ip, dst_ip, 6, tcp, 20 + plen);
        tcp[16] = static_cast<uint8_t>(cs >> 8);
        tcp[17] = static_cast<uint8_t>(cs & 0xFFu);
        send_ipv6(ring, dst_mac, src_ip, dst_ip, 6, 64, tcp, 20 + plen);
    }

    bool wait_tcp6_reply(abi::IoRing& ring, const uint8_t peer_ip[16],
                         uint16_t peer_port, uint16_t local_port,
                         uint8_t* out_flags, uint32_t* out_seq,
                         char* out_payload = nullptr, size_t out_cap = 0, size_t* out_plen = nullptr,
                         uint32_t max_spins = 200u) {
        if (out_plen) *out_plen = 0;
        for (uint32_t spins = 0; spins < max_spins; ++spins) {
            wait_rx_step(ring, spins, 4, 20);
            const volatile uint8_t* f = nullptr;
            uint32_t rlen = 0, tok = 0;
            for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                if (f && rlen >= 74 && f[12] == 0x86 && f[13] == 0xDD && (f[14] >> 4) == 6) {
                    ++ip6_rx;
                    const uint8_t nh = f[20];
                    if (nh == 58 && rlen >= 78 && f[54] == 135) {
                        ++ndp_rx;
                        uint8_t smac[6]{}, sip[16]{};
                        for (size_t i = 0; i < 6; ++i) smac[i] = f[6 + i];
                        for (size_t i = 0; i < 16; ++i) sip[i] = f[22 + i];
                        if (ip6_eq(f + 62, ip6_ll)) send_ndp_na(ring, smac, sip, ip6_ll);
                        else if (ip6_eq(f + 62, ip6_global)) send_ndp_na(ring, smac, sip, ip6_global);
                    } else if (nh == 6 && ip6_eq(f + 22, peer_ip)) {
                        const uint16_t sp = static_cast<uint16_t>((f[54] << 8) | f[55]);
                        const uint16_t dp = static_cast<uint16_t>((f[56] << 8) | f[57]);
                        if (sp == peer_port && dp == local_port) {
                            const size_t ip6_plen = (static_cast<size_t>(f[18]) << 8) | f[19];
                            const size_t hdr_len = static_cast<size_t>((f[66] >> 4) & 0x0Fu) * 4u;
                            if (hdr_len >= 20u && 54u + hdr_len <= rlen) {
                                *out_flags = f[67];
                                *out_seq = (static_cast<uint32_t>(f[58]) << 24) |
                                           (static_cast<uint32_t>(f[59]) << 16) |
                                           (static_cast<uint32_t>(f[60]) << 8) |
                                           static_cast<uint32_t>(f[61]);
                                size_t plen = (ip6_plen > hdr_len) ? (ip6_plen - hdr_len) : 0u;
                                if (54u + hdr_len + plen > rlen) plen = rlen - (54u + hdr_len);
                                if (out_payload && out_cap > 0 && plen > 0) {
                                    const size_t cp = (plen < out_cap) ? plen : out_cap;
                                    for (size_t k = 0; k < cp; ++k) out_payload[k] = static_cast<char>(f[54u + hdr_len + k]);
                                    if (out_plen) *out_plen = cp;
                                }
                                rx_repost(tok);
                                return true;
                            }
                        }
                    }
                }
                demux_rx_frame(ring, f, rlen);
                rx_repost(tok);
            }
        }
        return false;
    }

    void tx_frame(abi::IoRing& ring, const uint8_t* frame, size_t len) {
        nic->tx_frame(nic, ring, frame, len);
    }

    bool tx_frame_direct(abi::IoRing& ring, uint32_t shm_id, uint32_t shm_off, size_t len) {
        return nic->tx_frame_direct(nic, ring, shm_id, shm_off, len);
    }

    bool rx_has_pending() const { return nic->rx_has_pending(nic); }

    bool rx_pop(const volatile uint8_t** f_out, uint32_t* len_out, uint32_t* tok_out) {
        return nic->rx_pop(nic, f_out, len_out, tok_out);
    }

    void rx_repost(uint32_t tok) { nic->rx_repost(nic, tok); }

    void sleep_ms(abi::IoRing& ring, uint32_t ms) {
        int32_t sr = abi::kErrAgain;
        for (uint32_t tries = 0; tries < 100u && sr == abi::kErrAgain; ++tries) {
            sr = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, ms, 115));
        }
    }

    void sleep_10ms(abi::IoRing& ring) {
        sleep_ms(ring, 10u);
    }

    uint32_t total_sleep10 = 0;

    void wait_rx_step(abi::IoRing& ring, uint32_t spins, uint32_t max_irq_spins, uint32_t max_sleep_spins) {
        for (uint32_t fast = 0; fast < 256u; ++fast) {
            if (rx_has_pending()) return;
        }
        net::nic_mb();
        if (rx_has_pending()) return;
        if (nic->irq_id != 0 && spins < max_irq_spins) {
            net::nic_wait_rx_irq(nic, ring);
        } else if (nic->needs_rx_poll_sleep && !nic->irq_wait_broken && spins < max_sleep_spins) {
            ++total_sleep10;
            sleep_10ms(ring);
        } else if (spins < 64u) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 115));
        } else {
            sleep_ms(ring, 1u);
        }
    }

    // RFC 2131 DHCP client: DISCOVER -> OFFER -> REQUEST -> ACK.
    bool run_dhcp(abi::IoRing& ring) {
        const uint32_t xid = 0x4B520000u |
                             (static_cast<uint32_t>(nic->mac[4]) << 8) |
                             static_cast<uint32_t>(nic->mac[5]);

        auto send_dhcp = [&](uint8_t msg_type, const uint8_t* req_ip, const uint8_t* srv_id) {
            static uint8_t pkt[384];
            for (size_t i = 0; i < sizeof(pkt); ++i) pkt[i] = 0;
            for (size_t i = 0; i < 6; ++i) pkt[i] = 0xFF;
            for (size_t i = 0; i < 6; ++i) pkt[6 + i] = nic->mac[i];
            pkt[12] = 0x08; pkt[13] = 0x00;

            uint8_t* bootp = pkt + 14 + 20 + 8;
            bootp[0] = 1; // BOOTREQUEST
            bootp[1] = 1; // Ethernet
            bootp[2] = 6; // HLEN
            bootp[3] = 0; // HOPS
            bootp[4] = static_cast<uint8_t>((xid >> 24) & 0xFF);
            bootp[5] = static_cast<uint8_t>((xid >> 16) & 0xFF);
            bootp[6] = static_cast<uint8_t>((xid >> 8) & 0xFF);
            bootp[7] = static_cast<uint8_t>(xid & 0xFF);
            bootp[10] = 0x80; bootp[11] = 0x00; // Broadcast flag
            for (size_t i = 0; i < 6; ++i) bootp[28 + i] = nic->mac[i];
            bootp[236] = 0x63; bootp[237] = 0x82; bootp[238] = 0x53; bootp[239] = 0x63;
            size_t opt = 240;
            bootp[opt++] = 53; bootp[opt++] = 1; bootp[opt++] = msg_type;
            if (req_ip) {
                bootp[opt++] = 50; bootp[opt++] = 4;
                for (size_t i = 0; i < 4; ++i) bootp[opt++] = req_ip[i];
            }
            if (srv_id) {
                bootp[opt++] = 54; bootp[opt++] = 4;
                for (size_t i = 0; i < 4; ++i) bootp[opt++] = srv_id[i];
            }
            bootp[opt++] = 55; bootp[opt++] = 3; bootp[opt++] = 1; bootp[opt++] = 3; bootp[opt++] = 6;
            bootp[opt++] = 255;
            if (opt < 300) opt = 300;

            const size_t udp_len = 8 + opt;
            const size_t ip_len  = 20 + udp_len;
            const size_t flen    = 14 + ip_len;

            uint8_t* ip = pkt + 14;
            ip[0] = 0x45;
            ip[2] = static_cast<uint8_t>((ip_len >> 8) & 0xFF);
            ip[3] = static_cast<uint8_t>(ip_len & 0xFF);
            ip[4] = 0x00; ip[5] = static_cast<uint8_t>(0x10 + msg_type);
            ip[6] = 0x00; ip[7] = 0x00;
            ip[8] = 64;
            ip[9] = 17;
            ip[16] = 255; ip[17] = 255; ip[18] = 255; ip[19] = 255;
            const uint16_t ip_csum = ipv4_checksum(ip, 20);
            ip[10] = static_cast<uint8_t>((ip_csum >> 8) & 0xFF);
            ip[11] = static_cast<uint8_t>(ip_csum & 0xFF);

            uint8_t* udp = ip + 20;
            udp[0] = 0x00; udp[1] = 68;
            udp[2] = 0x00; udp[3] = 67;
            udp[4] = static_cast<uint8_t>((udp_len >> 8) & 0xFF);
            udp[5] = static_cast<uint8_t>(udp_len & 0xFF);
            udp[6] = 0; udp[7] = 0;
            const uint16_t ucsum = udp_ipv4_checksum(ip + 12, ip + 16, udp, udp_len);
            udp[6] = static_cast<uint8_t>((ucsum >> 8) & 0xFF);
            udp[7] = static_cast<uint8_t>(ucsum & 0xFF);

            tx_frame(ring, pkt, flen);
        };

        auto wait_dhcp_reply = [&](uint8_t want_type, uint8_t yiaddr_out[4], uint8_t srv_out[4],
                                   uint8_t mask_out[4], uint8_t gw_out[4], uint8_t dns_out[4],
                                   bool* has_gw, bool* has_dns, bool* has_mask) -> bool {
            const uint32_t max_ticks = nic->needs_rx_poll_sleep ? 100u : 20u;
            for (uint32_t tick = 0; tick < max_ticks; ++tick) {
                for (uint32_t sub = 0; sub < 200u; ++sub) {
                    const volatile uint8_t* f = nullptr;
                    uint32_t rlen = 0, tok = 0;
                    for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                        bool matched = false;
                        if (f && rlen >= 14 + 20 + 8 + 244 &&
                            f[12] == 0x08 && f[13] == 0x00 && f[23] == 17) {
                            const size_t ihl = static_cast<size_t>(f[14] & 0x0Fu) * 4u;
                            const size_t uoff = 14u + ihl;
                            if (ihl >= 20u && uoff + 8u + 244u <= rlen) {
                                const uint16_t sport = static_cast<uint16_t>((f[uoff] << 8) | f[uoff + 1]);
                                const uint16_t dport = static_cast<uint16_t>((f[uoff + 2] << 8) | f[uoff + 3]);
                                const size_t boff = uoff + 8u;
                                const uint32_t rx_xid = (static_cast<uint32_t>(f[boff + 4]) << 24) |
                                                        (static_cast<uint32_t>(f[boff + 5]) << 16) |
                                                        (static_cast<uint32_t>(f[boff + 6]) << 8) |
                                                        static_cast<uint32_t>(f[boff + 7]);
                                if (sport == 67u && dport == 68u && f[boff] == 2u && rx_xid == xid &&
                                    f[boff + 236] == 0x63 && f[boff + 237] == 0x82 &&
                                    f[boff + 238] == 0x53 && f[boff + 239] == 0x63) {
                                    uint8_t mtype = 0;
                                    bool got_srv = false;
                                    size_t op = boff + 240u;
                                    while (op < rlen) {
                                        const uint8_t code = f[op++];
                                        if (code == 0) continue;
                                        if (code == 255) break;
                                        if (op >= rlen) break;
                                        const uint8_t olen = f[op++];
                                        if (op + olen > rlen) break;
                                        if (code == 53 && olen == 1) {
                                            mtype = f[op];
                                        } else if (code == 54 && olen == 4) {
                                            for (size_t k = 0; k < 4; ++k) srv_out[k] = f[op + k];
                                            got_srv = true;
                                        } else if (code == 1 && olen == 4) {
                                            for (size_t k = 0; k < 4; ++k) mask_out[k] = f[op + k];
                                            *has_mask = true;
                                        } else if (code == 3 && olen >= 4) {
                                            for (size_t k = 0; k < 4; ++k) gw_out[k] = f[op + k];
                                            *has_gw = true;
                                        } else if (code == 6 && olen >= 4) {
                                            for (size_t k = 0; k < 4; ++k) dns_out[k] = f[op + k];
                                            *has_dns = true;
                                        }
                                        op += olen;
                                    }
                                    if (mtype == want_type) {
                                        for (size_t k = 0; k < 4; ++k) yiaddr_out[k] = f[boff + 16 + k];
                                        if (!got_srv) {
                                            for (size_t k = 0; k < 4; ++k) srv_out[k] = f[26 + k];
                                        }
                                        matched = true;
                                    }
                                }
                            }
                        }
                        rx_repost(tok);
                        if (matched) return true;
                    }
                    net::nic_mb();
                }
                if (nic->irq_id != 0 && tick < 2u && !rx_has_pending()) {
                    net::nic_wait_rx_irq(nic, ring);
                } else if (!rx_has_pending()) {
                    sleep_10ms(ring);
                }
            }
            return false;
        };

        uint8_t offered_ip[4]{}, srv_id[4]{}, mask[4]{255, 255, 255, 0}, gw[4]{}, dns[4]{};
        bool has_gw = false, has_dns = false, has_mask = false;
        bool got_offer = false;
        for (uint32_t attempt = 0; attempt < 3u && !got_offer; ++attempt) {
            send_dhcp(1u, nullptr, nullptr); // DHCPDISCOVER
            got_offer = wait_dhcp_reply(2u, offered_ip, srv_id, mask, gw, dns, &has_gw, &has_dns, &has_mask);
        }
        if (!got_offer) return false;

        uint8_t ack_ip[4]{}, ack_srv[4]{};
        bool got_ack = false;
        for (uint32_t attempt = 0; attempt < 2u && !got_ack; ++attempt) {
            send_dhcp(3u, offered_ip, srv_id); // DHCPREQUEST
            got_ack = wait_dhcp_reply(5u, ack_ip, ack_srv, mask, gw, dns, &has_gw, &has_dns, &has_mask);
        }
        if (!got_ack) return false;

        for (size_t k = 0; k < 4; ++k) my_ip[k] = ack_ip[k];
        if (has_mask) {
            for (size_t k = 0; k < 4; ++k) subnet[k] = mask[k];
            prefix_len = mask_to_prefix(subnet);
        }
        if (has_gw) {
            for (size_t k = 0; k < 4; ++k) gw_ip[k] = gw[k];
        } else {
            for (size_t k = 0; k < 4; ++k) gw_ip[k] = srv_id[k];
        }
        if (has_dns) {
            for (size_t k = 0; k < 4; ++k) dns_ip[k] = dns[k];
        } else {
            for (size_t k = 0; k < 4; ++k) dns_ip[k] = gw_ip[k];
        }
        dhcp_leased = true;
        return true;
    }

    bool resolve_arp(abi::IoRing& ring, const uint8_t target_ip[4], uint8_t mac_out[6]) {
        uint8_t arp[60]{};
        for (size_t i = 0; i < 6; ++i) arp[i] = 0xFF;
        for (size_t i = 0; i < 6; ++i) arp[6 + i] = nic->mac[i];
        arp[12] = 0x08; arp[13] = 0x06;
        arp[14] = 0x00; arp[15] = 0x01;
        arp[16] = 0x08; arp[17] = 0x00;
        arp[18] = 6;
        arp[19] = 4;
        arp[20] = 0x00; arp[21] = 0x01;
        for (size_t i = 0; i < 6; ++i) arp[22 + i] = nic->mac[i];
        for (size_t i = 0; i < 4; ++i) arp[28 + i] = my_ip[i];
        for (size_t i = 0; i < 4; ++i) arp[38 + i] = target_ip[i];

        for (uint32_t attempt = 0; attempt < 2u; ++attempt) {
            tx_frame(ring, arp, sizeof(arp));
            for (uint32_t spins = 0; spins < 120u; ++spins) {
                wait_rx_step(ring, spins, 8, 120);
                const volatile uint8_t* f = nullptr;
                uint32_t rlen = 0, tok = 0;
                for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                    if (f && rlen >= 42) {
                        if (f[12] == 0x08 && f[13] == 0x06 &&
                            f[20] == 0x00 && f[21] == 0x02 &&
                            f[28] == target_ip[0] && f[29] == target_ip[1] &&
                            f[30] == target_ip[2] && f[31] == target_ip[3]) {
                            for (size_t i = 0; i < 6; ++i) mac_out[i] = f[22 + i];
                            rx_repost(tok);
                            return true;
                        }
                    }
                    demux_rx_frame(ring, f, rlen);
                    rx_repost(tok);
                }
            }
        }
        return false;
    }

    bool resolve_arp_gateway(abi::IoRing& ring, uint8_t gw_mac_out[6]) {
        return resolve_arp(ring, gw_ip, gw_mac_out);
    }

    bool resolve_next_hop_mac(abi::IoRing& ring, const uint8_t target_ip[4], uint8_t out_mac[6]) {
        if (gw_ready &&
            target_ip[0] == gw_ip[0] && target_ip[1] == gw_ip[1] &&
            target_ip[2] == gw_ip[2] && target_ip[3] == gw_ip[3]) {
            for (size_t k = 0; k < 6; ++k) out_mac[k] = gw_mac[k];
            return true;
        }
        bool same_subnet = true;
        for (size_t k = 0; k < 4; ++k) {
            if ((target_ip[k] & subnet[k]) != (my_ip[k] & subnet[k])) {
                same_subnet = false;
            }
        }
        if (same_subnet) {
            return resolve_arp(ring, target_ip, out_mac);
        }
        if (gw_ready) {
            for (size_t k = 0; k < 6; ++k) out_mac[k] = gw_mac[k];
            return true;
        }
        return false;
    }

    void send_udp_frame(abi::IoRing& ring, const uint8_t dst_mac[6], const uint8_t dst_ip[4],
                        uint16_t sport, uint16_t dport, const uint8_t* payload, size_t plen) {
        if (plen > 1472u) plen = 1472u;
        const size_t udp_len = 8u + plen;
        const size_t ip_len = 20u + udp_len;
        const size_t frame_len = (14u + ip_len) < 60u ? 60u : (14u + ip_len);
        static uint8_t pkt[1520];
        for (size_t i = 0; i < frame_len; ++i) pkt[i] = 0;
        for (size_t i = 0; i < 6; ++i) pkt[i] = dst_mac[i];
        for (size_t i = 0; i < 6; ++i) pkt[6 + i] = nic->mac[i];
        pkt[12] = 0x08; pkt[13] = 0x00;

        uint8_t* ip = pkt + 14;
        ip[0] = 0x45;
        ip[2] = static_cast<uint8_t>((ip_len >> 8) & 0xFFu);
        ip[3] = static_cast<uint8_t>(ip_len & 0xFFu);
        ip[4] = 0x00; ip[5] = 0x05;
        ip[6] = 0x40; ip[7] = 0x00;
        ip[8] = 64;
        ip[9] = 17;
        for (size_t i = 0; i < 4; ++i) ip[12 + i] = my_ip[i];
        for (size_t i = 0; i < 4; ++i) ip[16 + i] = dst_ip[i];
        const uint16_t ip_csum = ipv4_checksum(ip, 20);
        ip[10] = static_cast<uint8_t>((ip_csum >> 8) & 0xFFu);
        ip[11] = static_cast<uint8_t>(ip_csum & 0xFFu);

        uint8_t* udp = ip + 20;
        udp[0] = static_cast<uint8_t>((sport >> 8) & 0xFFu);
        udp[1] = static_cast<uint8_t>(sport & 0xFFu);
        udp[2] = static_cast<uint8_t>((dport >> 8) & 0xFFu);
        udp[3] = static_cast<uint8_t>(dport & 0xFFu);
        udp[4] = static_cast<uint8_t>((udp_len >> 8) & 0xFFu);
        udp[5] = static_cast<uint8_t>(udp_len & 0xFFu);
        udp[6] = 0; udp[7] = 0;
        for (size_t i = 0; i < plen; ++i) udp[8 + i] = payload[i];
        const uint16_t ucsum = udp_ipv4_checksum(my_ip, dst_ip, udp, udp_len);
        udp[6] = static_cast<uint8_t>((ucsum >> 8) & 0xFFu);
        udp[7] = static_cast<uint8_t>(ucsum & 0xFFu);

        tx_frame(ring, pkt, frame_len);
    }

    void send_udp_probe(abi::IoRing& ring, const uint8_t gw_mac[6]) {
        static constexpr char kPayload[] = "krnl-udp-ping";
        constexpr size_t kPayloadLen = sizeof(kPayload) - 1;
        constexpr size_t kUdpLen = 8 + kPayloadLen;
        constexpr size_t kIpLen = 20 + kUdpLen;
        constexpr size_t kFrameLen = 14 + kIpLen < 60 ? 60 : (14 + kIpLen);

        uint8_t pkt[kFrameLen]{};
        for (size_t i = 0; i < 6; ++i) pkt[i] = gw_mac[i];
        for (size_t i = 0; i < 6; ++i) pkt[6 + i] = nic->mac[i];
        pkt[12] = 0x08; pkt[13] = 0x00;

        uint8_t* ip = pkt + 14;
        ip[0] = 0x45;
        ip[1] = 0x00;
        ip[2] = static_cast<uint8_t>((kIpLen >> 8) & 0xFF);
        ip[3] = static_cast<uint8_t>(kIpLen & 0xFF);
        ip[4] = 0x00; ip[5] = 0x01;
        ip[6] = 0x40; ip[7] = 0x00;
        ip[8] = 64;
        ip[9] = 17;
        ip[10] = 0; ip[11] = 0;
        for (size_t i = 0; i < 4; ++i) ip[12 + i] = my_ip[i];
        for (size_t i = 0; i < 4; ++i) ip[16 + i] = gw_ip[i];
        const uint16_t csum = ipv4_checksum(ip, 20);
        ip[10] = static_cast<uint8_t>((csum >> 8) & 0xFF);
        ip[11] = static_cast<uint8_t>(csum & 0xFF);

        uint8_t* udp = ip + 20;
        udp[0] = 0x30; udp[1] = 0x39;
        udp[2] = 0x04; udp[3] = 0xD2;
        udp[4] = static_cast<uint8_t>((kUdpLen >> 8) & 0xFF);
        udp[5] = static_cast<uint8_t>(kUdpLen & 0xFF);
        udp[6] = 0; udp[7] = 0;
        for (size_t i = 0; i < kPayloadLen; ++i) udp[8 + i] = static_cast<uint8_t>(kPayload[i]);

        tx_frame(ring, pkt, kFrameLen);
    }

    bool ping_host(abi::IoRing& ring, const uint8_t dst_ip[4], const uint8_t dst_mac[6], uint16_t seq = 1u) {
        static constexpr char kPayload[] = "krnl-icmp-echo";
        constexpr size_t kPayloadLen = sizeof(kPayload) - 1;
        constexpr size_t kIcmpLen = 8 + kPayloadLen;
        constexpr size_t kIpLen = 20 + kIcmpLen;
        constexpr size_t kFrameLen = (14 + kIpLen) < 60 ? 60 : (14 + kIpLen);

        uint8_t pkt[kFrameLen]{};
        for (size_t i = 0; i < 6; ++i) pkt[i] = dst_mac[i];
        for (size_t i = 0; i < 6; ++i) pkt[6 + i] = nic->mac[i];
        pkt[12] = 0x08; pkt[13] = 0x00;

        uint8_t* ip = pkt + 14;
        ip[0] = 0x45;
        ip[2] = static_cast<uint8_t>((kIpLen >> 8) & 0xFF);
        ip[3] = static_cast<uint8_t>(kIpLen & 0xFF);
        ip[4] = 0x00; ip[5] = static_cast<uint8_t>(0x02 + (seq & 0xFFu));
        ip[6] = 0x40; ip[7] = 0x00;
        ip[8] = 64;
        ip[9] = 1;
        for (size_t i = 0; i < 4; ++i) ip[12 + i] = my_ip[i];
        for (size_t i = 0; i < 4; ++i) ip[16 + i] = dst_ip[i];
        const uint16_t ip_csum = ipv4_checksum(ip, 20);
        ip[10] = static_cast<uint8_t>((ip_csum >> 8) & 0xFF);
        ip[11] = static_cast<uint8_t>(ip_csum & 0xFF);

        uint8_t* icmp = ip + 20;
        icmp[0] = 8;
        icmp[1] = 0;
        icmp[4] = 0x12; icmp[5] = 0x34;
        icmp[6] = static_cast<uint8_t>((seq >> 8) & 0xFF);
        icmp[7] = static_cast<uint8_t>(seq & 0xFF);
        for (size_t i = 0; i < kPayloadLen; ++i) icmp[8 + i] = static_cast<uint8_t>(kPayload[i]);
        const uint16_t icmp_csum = ipv4_checksum(icmp, kIcmpLen);
        icmp[2] = static_cast<uint8_t>((icmp_csum >> 8) & 0xFF);
        icmp[3] = static_cast<uint8_t>(icmp_csum & 0xFF);

        tx_frame(ring, pkt, kFrameLen);

        const uint32_t max_spins = 120u;
        for (uint32_t spins = 0; spins < max_spins; ++spins) {
            wait_rx_step(ring, spins, 8, 120);
            const volatile uint8_t* f = nullptr;
            uint32_t rlen = 0, tok = 0;
            for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                if (f && rlen >= 42) {
                    if (f[12] == 0x08 && f[13] == 0x00 && (f[14] & 0x0Fu) == 5u && f[23] == 1 &&
                        f[26] == dst_ip[0] && f[27] == dst_ip[1] &&
                        f[28] == dst_ip[2] && f[29] == dst_ip[3] &&
                        f[34] == 0 && f[38] == 0x12 && f[39] == 0x34 &&
                        f[40] == static_cast<uint8_t>((seq >> 8) & 0xFF) &&
                        f[41] == static_cast<uint8_t>(seq & 0xFF)) {
                        rx_repost(tok);
                        return true;
                    }
                }
                demux_rx_frame(ring, f, rlen);
                rx_repost(tok);
            }
        }
        return false;
    }

    bool ping_gateway(abi::IoRing& ring, const uint8_t gw_mac[6]) {
        return ping_host(ring, gw_ip, gw_mac, 1u);
    }

    bool query_dns_server(abi::IoRing& ring, const uint8_t gw_mac[6],
                          uint8_t* out_rcode, bool* out_has_a, uint8_t out_a_ip[4],
                          const char* hostname = "localhost",
                          uint16_t qtype = 1u, uint8_t* out_aaaa_ip = nullptr) {
        *out_rcode = 0xFF;
        *out_has_a = false;
        uint8_t dns_q[96]{};
        dns_q[0] = 0x4B; dns_q[1] = 0x52;
        dns_q[2] = 0x01; dns_q[3] = 0x00;
        dns_q[4] = 0x00; dns_q[5] = 0x01;
        size_t qpos = 12;
        const char* hp = (hostname && hostname[0] != '\0') ? hostname : "localhost";
        while (*hp != '\0' && qpos + 2 < sizeof(dns_q) - 5) {
            const char* dot = hp;
            while (*dot != '\0' && *dot != '.') ++dot;
            size_t llen = static_cast<size_t>(dot - hp);
            if (llen > 63) llen = 63;
            if (qpos + 1 + llen >= sizeof(dns_q) - 5) break;
            dns_q[qpos++] = static_cast<uint8_t>(llen);
            for (size_t i = 0; i < llen; ++i) dns_q[qpos++] = static_cast<uint8_t>(hp[i]);
            hp = (*dot == '.') ? (dot + 1) : dot;
        }
        dns_q[qpos++] = 0;
        dns_q[qpos++] = static_cast<uint8_t>(qtype >> 8);
        dns_q[qpos++] = static_cast<uint8_t>(qtype & 0xFFu); // QTYPE=A(1) or AAAA(28)
        dns_q[qpos++] = 0x00; dns_q[qpos++] = 0x01; // QCLASS=IN
        const size_t kDnsLen = qpos;
        const size_t kUdpLen = 8 + kDnsLen;
        const size_t kIpLen = 20 + kUdpLen;
        const size_t kFrameLen = (14 + kIpLen) < 60 ? 60 : (14 + kIpLen);

        uint8_t pkt[160]{};
        for (size_t i = 0; i < 6; ++i) pkt[i] = gw_mac[i];
        for (size_t i = 0; i < 6; ++i) pkt[6 + i] = nic->mac[i];
        pkt[12] = 0x08; pkt[13] = 0x00;

        uint8_t* ip = pkt + 14;
        ip[0] = 0x45;
        ip[2] = static_cast<uint8_t>((kIpLen >> 8) & 0xFF);
        ip[3] = static_cast<uint8_t>(kIpLen & 0xFF);
        ip[4] = 0x00; ip[5] = 0x03;
        ip[6] = 0x40; ip[7] = 0x00;
        ip[8] = 64;
        ip[9] = 17;
        for (size_t i = 0; i < 4; ++i) ip[12 + i] = my_ip[i];
        for (size_t i = 0; i < 4; ++i) ip[16 + i] = dns_ip[i];
        const uint16_t ip_csum = ipv4_checksum(ip, 20);
        ip[10] = static_cast<uint8_t>((ip_csum >> 8) & 0xFF);
        ip[11] = static_cast<uint8_t>(ip_csum & 0xFF);

        uint8_t* udp = ip + 20;
        udp[0] = 0xD4; udp[1] = 0x31;
        udp[2] = 0x00; udp[3] = 0x35;
        udp[4] = static_cast<uint8_t>((kUdpLen >> 8) & 0xFF);
        udp[5] = static_cast<uint8_t>(kUdpLen & 0xFF);
        udp[6] = 0; udp[7] = 0;
        for (size_t i = 0; i < kDnsLen; ++i) udp[8 + i] = dns_q[i];

        tx_frame(ring, pkt, kFrameLen);

        for (uint32_t spins = 0; spins < 120u; ++spins) {
            wait_rx_step(ring, spins, 8, 40);
            const volatile uint8_t* f = nullptr;
            uint32_t rlen = 0, tok = 0;
            for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                if (f && rlen >= 54) {
                    if (f[12] == 0x08 && f[13] == 0x00 && (f[14] & 0x0Fu) == 5u && f[23] == 17 &&
                        f[26] == dns_ip[0] && f[27] == dns_ip[1] &&
                        f[28] == dns_ip[2] && f[29] == dns_ip[3] &&
                        f[34] == 0x00 && f[35] == 0x35 &&
                        f[42] == 0x4B && f[43] == 0x52 && (f[44] & 0x80u) != 0) {
                        const uint32_t udp_len = (static_cast<uint32_t>(f[38]) << 8) | f[39];
                        const uint32_t dns_len = (udp_len > 8 && 42u + udp_len - 8u <= rlen)
                                                 ? (udp_len - 8u) : 12u;
                        const volatile uint8_t* dns = f + 42;
                        *out_rcode = dns[3] & 0x0Fu;
                        const uint16_t qdcount = (static_cast<uint16_t>(dns[4]) << 8) | dns[5];
                        const uint16_t ancount = (static_cast<uint16_t>(dns[6]) << 8) | dns[7];
                        auto skip_dns_name = [&](size_t& p) -> bool {
                            while (p < dns_len) {
                                const uint8_t b = dns[p];
                                if (b == 0u) { ++p; return true; }
                                if ((b & 0xC0u) == 0xC0u) {
                                    if (p + 2u > dns_len) return false;
                                    p += 2u;
                                    return true;
                                }
                                if ((b & 0xC0u) != 0u) return false;
                                p += 1u + static_cast<size_t>(b);
                            }
                            return false;
                        };
                        size_t off = 12;
                        for (uint16_t q = 0; q < qdcount && off < dns_len; ++q) {
                            if (!skip_dns_name(off) || off + 4u > dns_len) { off = dns_len; break; }
                            off += 4u;
                        }
                        for (uint16_t a = 0; a < ancount && off + 12u <= dns_len; ++a) {
                            if (!skip_dns_name(off) || off + 10u > dns_len) break;
                            const uint16_t rtype = (static_cast<uint16_t>(dns[off]) << 8) | dns[off + 1];
                            const uint16_t rclass = (static_cast<uint16_t>(dns[off + 2]) << 8) | dns[off + 3];
                            const uint16_t rdlen = (static_cast<uint16_t>(dns[off + 8]) << 8) | dns[off + 9];
                            off += 10;
                            if (qtype == 1u && rtype == 1u && rclass == 1u && rdlen == 4u && off + 4u <= dns_len) {
                                for (size_t k = 0; k < 4; ++k) out_a_ip[k] = dns[off + k];
                                *out_has_a = true;
                                break;
                            }
                            if (qtype == 28u && rtype == 28u && rclass == 1u && rdlen == 16u && off + 16u <= dns_len && out_aaaa_ip) {
                                for (size_t k = 0; k < 16; ++k) out_aaaa_ip[k] = dns[off + k];
                                *out_has_a = true;
                                break;
                            }
                            off += rdlen;
                        }
                        rx_repost(tok);
                        return true;
                    }
                }
                demux_rx_frame(ring, f, rlen);
                rx_repost(tok);
            }
        }
        return false;
    }

    // RFC 4330 SNTP client (UDP port 123): returns Unix epoch seconds (NTP epoch - 2208988800).
    bool sntp_query(abi::IoRing& ring, const uint8_t gw_mac[6], const uint8_t srv_ip[4], uint64_t* out_unix) {
        if (!out_unix) return false;
        constexpr size_t kNtpLen = 48u;
        constexpr size_t kUdpLen = 8u + kNtpLen;
        constexpr size_t kIpLen  = 20u + kUdpLen;
        constexpr size_t kFlen   = 14u + kIpLen;
        uint8_t pkt[kFlen]{};
        for (size_t i = 0; i < 6; ++i) { pkt[i] = gw_mac[i]; pkt[6 + i] = nic->mac[i]; }
        pkt[12] = 0x08; pkt[13] = 0x00;
        uint8_t* ip = pkt + 14;
        ip[0] = 0x45;
        ip[2] = static_cast<uint8_t>(kIpLen >> 8); ip[3] = static_cast<uint8_t>(kIpLen & 0xFFu);
        ip[4] = 0x00; ip[5] = 0x09;
        ip[6] = 0x40; ip[7] = 0x00;
        ip[8] = 64; ip[9] = 17;
        for (size_t i = 0; i < 4; ++i) { ip[12 + i] = my_ip[i]; ip[16 + i] = srv_ip[i]; }
        const uint16_t ip_csum = ipv4_checksum(ip, 20);
        ip[10] = static_cast<uint8_t>(ip_csum >> 8); ip[11] = static_cast<uint8_t>(ip_csum & 0xFFu);
        uint8_t* udp = ip + 20;
        udp[0] = 0xBF; udp[1] = 0xE3; // sport = 49123
        udp[2] = 0x00; udp[3] = 0x7B; // dport = 123
        udp[4] = static_cast<uint8_t>(kUdpLen >> 8); udp[5] = static_cast<uint8_t>(kUdpLen & 0xFFu);
        udp[8] = 0x23; // LI=0, VN=4, Mode=3 (Client)
        tx_frame(ring, pkt, kFlen);

        for (uint32_t spins = 0; spins < 150u; ++spins) {
            wait_rx_step(ring, spins, 4, 15);
            const volatile uint8_t* f = nullptr;
            uint32_t rlen = 0, tok = 0;
            for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                if (f && rlen >= 90u && f[12] == 0x08 && f[13] == 0x00 && (f[14] & 0x0Fu) == 5u && f[23] == 17 &&
                    f[34] == 0x00 && f[35] == 0x7B && f[36] == 0xBF && f[37] == 0xE3) {
                    const volatile uint8_t* ntp = f + 42;
                    const uint32_t ntp_secs = (static_cast<uint32_t>(ntp[40]) << 24) |
                                              (static_cast<uint32_t>(ntp[41]) << 16) |
                                              (static_cast<uint32_t>(ntp[42]) << 8) |
                                              static_cast<uint32_t>(ntp[43]);
                    rx_repost(tok);
                    if (ntp_secs >= 2208988800u) {
                        *out_unix = static_cast<uint64_t>(ntp_secs - 2208988800u);
                        return true;
                    }
                    return false;
                }
                demux_rx_frame(ring, f, rlen);
                rx_repost(tok);
            }
        }
        return false;
    }

    // RFC 1350 TFTP RRQ download from 10.0.2.2:69 (octet mode) over wire UDP.
    bool tftp_get(abi::IoRing& ring, const uint8_t gw_mac[6], const char* fname,
                  uint8_t* dst, size_t dst_cap, size_t* out_len) {
        *out_len = 0;
        if (!fname || fname[0] == '\0' || !dst || dst_cap == 0) return false;
        const uint16_t cli_port = 54321u;
        auto send_udp = [&](uint16_t dport, const uint8_t* pay, size_t plen) {
            const size_t udp_len = 8 + plen;
            const size_t ip_len = 20 + udp_len;
            const size_t flen = (14 + ip_len < 60) ? 60 : (14 + ip_len);
            uint8_t pkt[160]{};
            if (flen > sizeof(pkt)) return;
            for (size_t i = 0; i < 6; ++i) pkt[i] = gw_mac[i];
            for (size_t i = 0; i < 6; ++i) pkt[6 + i] = nic->mac[i];
            pkt[12] = 0x08; pkt[13] = 0x00;
            uint8_t* ip = pkt + 14;
            ip[0] = 0x45;
            ip[2] = static_cast<uint8_t>((ip_len >> 8) & 0xFF);
            ip[3] = static_cast<uint8_t>(ip_len & 0xFF);
            ip[4] = 0x00; ip[5] = 0x07;
            ip[6] = 0x40; ip[7] = 0x00;
            ip[8] = 64; ip[9] = 17;
            for (size_t i = 0; i < 4; ++i) ip[12 + i] = my_ip[i];
            for (size_t i = 0; i < 4; ++i) ip[16 + i] = gw_ip[i];
            const uint16_t csum = ipv4_checksum(ip, 20);
            ip[10] = static_cast<uint8_t>((csum >> 8) & 0xFF);
            ip[11] = static_cast<uint8_t>(csum & 0xFF);
            uint8_t* udp = ip + 20;
            udp[0] = static_cast<uint8_t>((cli_port >> 8) & 0xFF);
            udp[1] = static_cast<uint8_t>(cli_port & 0xFF);
            udp[2] = static_cast<uint8_t>((dport >> 8) & 0xFF);
            udp[3] = static_cast<uint8_t>(dport & 0xFF);
            udp[4] = static_cast<uint8_t>((udp_len >> 8) & 0xFF);
            udp[5] = static_cast<uint8_t>(udp_len & 0xFF);
            for (size_t i = 0; i < plen; ++i) udp[8 + i] = pay[i];
            tx_frame(ring, pkt, flen);
        };

        uint8_t rrq[96]{};
        size_t rp = 0;
        rrq[rp++] = 0; rrq[rp++] = 1; // Opcode = RRQ
        for (size_t i = 0; fname[i] != '\0' && rp + 8 < sizeof(rrq); ++i) rrq[rp++] = static_cast<uint8_t>(fname[i]);
        rrq[rp++] = 0;
        static constexpr char kMode[] = "octet";
        for (size_t i = 0; i < sizeof(kMode); ++i) rrq[rp++] = static_cast<uint8_t>(kMode[i]);
        send_udp(69u, rrq, rp);

        uint16_t expect_blk = 1;
        size_t total = 0;
        for (uint32_t blk_iter = 0; blk_iter < 600; ++blk_iter) {
            bool got_blk = false;
            bool done = false;
            for (uint32_t spins = 0; spins < 120u; ++spins) {
                wait_rx_step(ring, spins, 8, 40);
                const volatile uint8_t* f = nullptr;
                uint32_t rlen = 0, tok = 0;
                for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                    if (f && rlen >= 46 && f[12] == 0x08 && f[13] == 0x00 && (f[14] & 0x0Fu) == 5u && f[23] == 17 &&
                        f[26] == gw_ip[0] && f[27] == gw_ip[1] &&
                        f[28] == gw_ip[2] && f[29] == gw_ip[3]) {
                        const uint16_t sport = static_cast<uint16_t>((f[34] << 8) | f[35]);
                        const uint16_t dport = static_cast<uint16_t>((f[36] << 8) | f[37]);
                        const uint16_t ulen  = static_cast<uint16_t>((f[38] << 8) | f[39]);
                        if (dport == cli_port && ulen >= 12 && 34u + ulen <= rlen) {
                            const uint16_t op = static_cast<uint16_t>((f[42] << 8) | f[43]);
                            if (op == 5u) { // TFTP ERROR
                                rx_repost(tok);
                                return false;
                            }
                            if (op == 3u) { // TFTP DATA
                                const uint16_t blk = static_cast<uint16_t>((f[44] << 8) | f[45]);
                                const size_t dlen = static_cast<size_t>(ulen - 12u);
                                if (blk == expect_blk) {
                                    for (size_t k = 0; k < dlen && total < dst_cap; ++k) {
                                        dst[total++] = f[46 + k];
                                    }
                                    uint8_t ack[4] = {0, 4, static_cast<uint8_t>(blk >> 8), static_cast<uint8_t>(blk & 0xFF)};
                                    send_udp(sport, ack, 4);
                                    ++expect_blk;
                                    got_blk = true;
                                    if (dlen < 512u || total >= dst_cap) done = true;
                                }
                            }
                        }
                    }
                    if (!got_blk) demux_rx_frame(ring, f, rlen);
                    rx_repost(tok);
                    if (got_blk) break;
                }
                if (got_blk) break;
            }
            if (!got_blk) return false;
            if (done) {
                *out_len = total;
                return true;
            }
        }
        return false;
    }

    static uint16_t tcp_checksum(const uint8_t src_ip[4], const uint8_t dst_ip[4],
                                 const uint8_t* tcp, size_t tcp_len) {
        uint32_t sum = 0;
        sum += (static_cast<uint32_t>(src_ip[0]) << 8) | src_ip[1];
        sum += (static_cast<uint32_t>(src_ip[2]) << 8) | src_ip[3];
        sum += (static_cast<uint32_t>(dst_ip[0]) << 8) | dst_ip[1];
        sum += (static_cast<uint32_t>(dst_ip[2]) << 8) | dst_ip[3];
        sum += 6u;
        sum += static_cast<uint32_t>(tcp_len);
        for (size_t i = 0; i + 1 < tcp_len; i += 2) {
            sum += (static_cast<uint32_t>(tcp[i]) << 8) | tcp[i + 1];
        }
        if ((tcp_len & 1u) != 0) {
            sum += static_cast<uint32_t>(tcp[tcp_len - 1]) << 8;
        }
        while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
        return static_cast<uint16_t>(~sum & 0xFFFFu);
    }

    void send_tcp_segment(abi::IoRing& ring, const uint8_t gw_mac[6], const uint8_t dst_ip[4],
                          uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack,
                          uint8_t flags, const uint8_t* payload, size_t plen,
                          uint16_t rcv_wnd = static_cast<uint16_t>(g_tcp_max_adv_wnd)) {
        if (plen > 1460u) plen = 1460u;
        // Include MSS=1460 + RFC 7323 WScale option on SYN segments.
        const bool is_syn = ((flags & 0x02u) != 0u && plen == 0u);
        const size_t opt_len = is_syn ? 8u : 0u;
        const size_t tcp_hlen = 20u + opt_len;
        const size_t tcp_len = tcp_hlen + plen;
        const size_t ip_len = 20u + tcp_len;
        const size_t frame_len = (14u + ip_len) < 60u ? 60u : (14u + ip_len);
        static uint8_t pkt[1520];
        for (size_t i = 0; i < frame_len; ++i) pkt[i] = 0;
        for (size_t i = 0; i < 6; ++i) pkt[i] = gw_mac[i];
        for (size_t i = 0; i < 6; ++i) pkt[6 + i] = nic->mac[i];
        pkt[12] = 0x08; pkt[13] = 0x00;

        uint8_t* ip = pkt + 14;
        ip[0] = 0x45;
        ip[2] = static_cast<uint8_t>((ip_len >> 8) & 0xFF);
        ip[3] = static_cast<uint8_t>(ip_len & 0xFF);
        ip[4] = 0x00; ip[5] = 0x04;
        ip[6] = 0x40; ip[7] = 0x00;
        ip[8] = 64;
        ip[9] = 6;
        for (size_t i = 0; i < 4; ++i) ip[12 + i] = my_ip[i];
        for (size_t i = 0; i < 4; ++i) ip[16 + i] = dst_ip[i];
        const uint16_t ip_csum = ipv4_checksum(ip, 20);
        ip[10] = static_cast<uint8_t>((ip_csum >> 8) & 0xFF);
        ip[11] = static_cast<uint8_t>(ip_csum & 0xFF);

        uint8_t* tcp = ip + 20;
        tcp[0] = static_cast<uint8_t>((sport >> 8) & 0xFF);
        tcp[1] = static_cast<uint8_t>(sport & 0xFF);
        tcp[2] = static_cast<uint8_t>((dport >> 8) & 0xFF);
        tcp[3] = static_cast<uint8_t>(dport & 0xFF);
        tcp[4] = static_cast<uint8_t>((seq >> 24) & 0xFF);
        tcp[5] = static_cast<uint8_t>((seq >> 16) & 0xFF);
        tcp[6] = static_cast<uint8_t>((seq >> 8) & 0xFF);
        tcp[7] = static_cast<uint8_t>(seq & 0xFF);
        tcp[8] = static_cast<uint8_t>((ack >> 24) & 0xFF);
        tcp[9] = static_cast<uint8_t>((ack >> 16) & 0xFF);
        tcp[10] = static_cast<uint8_t>((ack >> 8) & 0xFF);
        tcp[11] = static_cast<uint8_t>(ack & 0xFF);
        tcp[12] = static_cast<uint8_t>((tcp_hlen / 4u) << 4);
        tcp[13] = flags;
        tcp[14] = static_cast<uint8_t>((rcv_wnd >> 8) & 0xFF);
        tcp[15] = static_cast<uint8_t>(rcv_wnd & 0xFF);
        if (is_syn) {
            tcp[20] = 2u; tcp[21] = 4u; tcp[22] = 0x05u; tcp[23] = 0xB4u; // MSS = 1460
            tcp[24] = 1u;                                                  // NOP
            tcp[25] = 3u; tcp[26] = 3u; tcp[27] = g_tcp_rx_wscale;         // WScale
        }
        if (plen > 0) net::nic_fast_copy(tcp + tcp_hlen, payload, plen);
        const uint16_t tcsum = tcp_checksum(my_ip, dst_ip, tcp, tcp_len);
        tcp[16] = static_cast<uint8_t>((tcsum >> 8) & 0xFF);
        tcp[17] = static_cast<uint8_t>(tcsum & 0xFF);

        tx_frame(ring, pkt, frame_len);
    }

    void demux_rx_frame(abi::IoRing& ring, const volatile uint8_t* f, size_t flen, bool defer_ack = false) {
        if (!f || flen < 34u) return;
        if (f[12] != 0x08u || f[13] != 0x00u || (f[14] & 0x0Fu) != 5u) return;
        const uint8_t proto = f[23];
        const uint32_t ip_tot = (static_cast<uint32_t>(f[16]) << 8) | f[17];
        if (ip_tot < 20u || 14u + ip_tot > flen) return;

        if (proto == 6u) { // TCP
            if (flen < 54u || ip_tot < 40u) return;
            const uint16_t src_port = static_cast<uint16_t>((f[34] << 8) | f[35]);
            const uint16_t dst_port = static_cast<uint16_t>((f[36] << 8) | f[37]);
            const uint32_t seg_seq = (static_cast<uint32_t>(f[38]) << 24) |
                                     (static_cast<uint32_t>(f[39]) << 16) |
                                     (static_cast<uint32_t>(f[40]) << 8) | f[41];
            const uint32_t tcp_hlen = static_cast<uint32_t>((f[46] >> 4) & 0x0Fu) * 4u;
            const uint8_t flags = f[47];
            const uint16_t rwnd = static_cast<uint16_t>((f[48] << 8) | f[49]);
            if (tcp_hlen < 20u || ip_tot < 20u + tcp_hlen) return;
            const size_t plen = ip_tot - 20u - tcp_hlen;
            const size_t data_off = 34u + tcp_hlen;

            for (size_t i = 0; i < g_max_conns; ++i) {
                NetConn& c = g_tcp_conns[i];
                if (c.state != ConnState::kEstablished || !c.wire_tcp || c.is_v6) continue;
                if (c.src_port != dst_port || c.dst_port != src_port) continue;
                if (c.dst_ip[0] != f[26] || c.dst_ip[1] != f[27] ||
                    c.dst_ip[2] != f[28] || c.dst_ip[3] != f[29]) continue;

                c.peer_wnd = static_cast<uint32_t>(rwnd) << (c.wscale_ok ? c.peer_wscale : 0u);
                if (plen > 0) {
                    tcp_ingest_segment(c, seg_seq, const_cast<const uint8_t*>(f + data_off), plen);
                    if (gw_ready && !defer_ack) {
                        const size_t rem = (c.rx_cap > c.rx_len + 1u)
                            ? (c.rx_cap - 1u - c.rx_len) : 0u;
                        ++c.acks_tx;
                        send_tcp_segment(ring, gw_mac, c.dst_ip, c.src_port, c.dst_port,
                                         c.seq, c.ack, 0x10, nullptr, 0,
                                         tcp_adv_wnd_conn(c, rem));
                    }
                }
                if ((flags & 0x01u) != 0u) {
                    ++c.ack;
                    if (gw_ready) {
                        send_tcp_segment(ring, gw_mac, c.dst_ip, c.src_port, c.dst_port,
                                         c.seq, c.ack, 0x10, nullptr, 0, 0);
                    }
                    c.state = ConnState::kClosed;
                } else if ((flags & 0x04u) != 0u) {
                    c.state = ConnState::kClosed;
                }
                return;
            }
        } else if (proto == 17u) { // UDP
            if (flen < 42u || ip_tot < 28u) return;
            const uint16_t src_port = static_cast<uint16_t>((f[34] << 8) | f[35]);
            const uint16_t dst_port = static_cast<uint16_t>((f[36] << 8) | f[37]);
            const uint16_t ulen = static_cast<uint16_t>((f[38] << 8) | f[39]);
            if (ulen < 8u || 34u + ulen > flen) return;
            const size_t plen = static_cast<size_t>(ulen - 8u);
            if (plen == 0) return;

            for (size_t i = 0; i < g_max_conns; ++i) {
                NetConn& c = g_udp_conns[i];
                if (c.state != ConnState::kEstablished && c.state != ConnState::kAllocated) continue;
                if (c.is_v6 || c.src_port != dst_port) continue;
                const bool has_remote = (c.dst_ip[0] | c.dst_ip[1] | c.dst_ip[2] | c.dst_ip[3]) != 0u;
                if (has_remote) {
                    if (c.dst_ip[0] != f[26] || c.dst_ip[1] != f[27] ||
                        c.dst_ip[2] != f[28] || c.dst_ip[3] != f[29]) continue;
                }
                if (c.dst_port != 0u && c.dst_port != src_port) continue;
                const size_t avail = (c.rx_cap > c.rx_len + 1u)
                    ? (c.rx_cap - 1u - c.rx_len) : 0u;
                const size_t cp = (plen < avail) ? plen : avail;
                for (size_t k = 0; k < cp; ++k) {
                    c.rx_buf[c.rx_len + k] = static_cast<char>(f[42u + k]);
                }
                c.rx_len += cp;
                c.rx_buf[c.rx_len] = '\0';
                return;
            }
        }
    }

    void poll_udp(abi::IoRing& ring, NetConn& conn) {
        const uint32_t max_spins = nic->needs_rx_poll_sleep ? 10u : 64u;
        for (uint32_t spins = 0; spins < max_spins && conn.rx_len == 0; ++spins) {
            wait_rx_step(ring, spins, 2, 10);
            const volatile uint8_t* f = nullptr;
            uint32_t rlen = 0, tok = 0;
            for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                demux_rx_frame(ring, f, rlen);
                rx_repost(tok);
            }
        }
    }

    bool wait_tcp_reply(abi::IoRing& ring, const uint8_t dst_ip[4], uint16_t dport, uint16_t sport,
                        uint8_t* out_flags, uint32_t* out_seq,
                        char* out_payload = nullptr, size_t max_payload = 0, size_t* out_plen = nullptr,
                        uint32_t* out_ack = nullptr, uint16_t* out_wnd = nullptr, uint8_t* out_wscale = nullptr) {
        if (out_plen) *out_plen = 0;
        if (out_wscale) *out_wscale = 0xFFu;
        for (uint32_t spins = 0; spins < 200u; ++spins) {
            wait_rx_step(ring, spins, 4, 20);
            const volatile uint8_t* f = nullptr;
            uint32_t rlen = 0, tok = 0;
            for (uint32_t rx_n = 0; rx_n < 256u && rx_pop(&f, &rlen, &tok); ++rx_n) {
                if (f && rlen >= 42 && f[12] == 0x08 && f[13] == 0x06 &&
                    f[20] == 0x00 && f[21] == 0x01 &&
                    f[38] == my_ip[0] && f[39] == my_ip[1] &&
                    f[40] == my_ip[2] && f[41] == my_ip[3]) {
                    // Reply to incoming ARP request for our IP so peers never lose our MAC.
                    uint8_t reply[42]{};
                    for (size_t i = 0; i < 6; ++i) {
                        reply[i] = f[6 + i];
                        reply[6 + i] = nic->mac[i];
                        reply[22 + i] = nic->mac[i];
                        reply[32 + i] = f[22 + i];
                    }
                    reply[12] = 0x08; reply[13] = 0x06;
                    reply[14] = 0x00; reply[15] = 0x01;
                    reply[16] = 0x08; reply[17] = 0x00;
                    reply[18] = 6;    reply[19] = 4;
                    reply[20] = 0x00; reply[21] = 0x02;
                    for (size_t i = 0; i < 4; ++i) {
                        reply[28 + i] = my_ip[i];
                        reply[38 + i] = f[28 + i];
                    }
                    rx_repost(tok);
                    tx_frame(ring, reply, sizeof(reply));
                    continue;
                }
                if (f && rlen >= 54) {
                    if (f[12] == 0x08 && f[13] == 0x00 && (f[14] & 0x0Fu) == 5u && f[23] == 6 &&
                        f[26] == dst_ip[0] && f[27] == dst_ip[1] &&
                        f[28] == dst_ip[2] && f[29] == dst_ip[3]) {
                        const uint16_t rx_sp = (static_cast<uint16_t>(f[34]) << 8) | f[35];
                        const uint16_t rx_dp = (static_cast<uint16_t>(f[36]) << 8) | f[37];
                        if (rx_sp == dport && rx_dp == sport) {
                            *out_seq = (static_cast<uint32_t>(f[38]) << 24) |
                                       (static_cast<uint32_t>(f[39]) << 16) |
                                       (static_cast<uint32_t>(f[40]) << 8) | f[41];
                            if (out_ack) {
                                *out_ack = (static_cast<uint32_t>(f[42]) << 24) |
                                           (static_cast<uint32_t>(f[43]) << 16) |
                                           (static_cast<uint32_t>(f[44]) << 8) | f[45];
                            }
                            *out_flags = f[47];
                            if (out_wnd) {
                                *out_wnd = static_cast<uint16_t>((f[48] << 8) | f[49]);
                            }
                            const uint32_t tcp_hlen = static_cast<uint32_t>((f[46] >> 4) & 0xFu) * 4u;
                            if (out_wscale && tcp_hlen > 20u && 34u + tcp_hlen <= rlen) {
                                size_t opos = 54u;
                                const size_t oend = 34u + tcp_hlen;
                                while (opos < oend) {
                                    const uint8_t kind = f[opos];
                                    if (kind == 0u) break;
                                    if (kind == 1u) { ++opos; continue; }
                                    if (opos + 1u >= oend) break;
                                    const uint8_t olen = f[opos + 1u];
                                    if (olen < 2u || opos + olen > oend) break;
                                    if (kind == 3u && olen == 3u) {
                                        uint8_t ws = f[opos + 2u];
                                        if (ws > 14u) ws = 14u;
                                        *out_wscale = ws;
                                    }
                                    opos += olen;
                                }
                            }
                            if (out_payload && out_plen && max_payload > 0) {
                                const uint32_t ip_tot = (static_cast<uint32_t>(f[16]) << 8) | f[17];
                                if (tcp_hlen >= 20u && ip_tot > 20u + tcp_hlen && 14u + ip_tot <= rlen) {
                                    size_t plen = ip_tot - 20u - tcp_hlen;
                                    if (plen > max_payload) plen = max_payload;
                                    const size_t data_off = 34u + tcp_hlen;
                                    net::nic_fast_copy(out_payload, const_cast<const uint8_t*>(f + data_off), plen);
                                    *out_plen = plen;
                                }
                            }
                            rx_repost(tok);
                            return true;
                        }
                    }
                }
                demux_rx_frame(ring, f, rlen);
                rx_repost(tok);
            }
        }
        return false;
    }
};

// Minimal RFC 793 TCP segment builder/verifier + loopback HTTP/1.0 exchange.
constexpr uint8_t kTcpFin = 0x01;
constexpr uint8_t kTcpSyn = 0x02;
constexpr uint8_t kTcpPsh = 0x08;
constexpr uint8_t kTcpAck = 0x10;

uint16_t tcp_checksum(const uint8_t src_ip[4], const uint8_t dst_ip[4],
                      const uint8_t* seg, size_t seg_len) {
    uint32_t sum = 0;
    sum += (static_cast<uint32_t>(src_ip[0]) << 8) | src_ip[1];
    sum += (static_cast<uint32_t>(src_ip[2]) << 8) | src_ip[3];
    sum += (static_cast<uint32_t>(dst_ip[0]) << 8) | dst_ip[1];
    sum += (static_cast<uint32_t>(dst_ip[2]) << 8) | dst_ip[3];
    sum += 6u; // TCP protocol
    sum += static_cast<uint32_t>(seg_len);
    for (size_t i = 0; i + 1 < seg_len; i += 2) {
        sum += (static_cast<uint32_t>(seg[i]) << 8) | seg[i + 1];
    }
    if (seg_len & 1u) {
        sum += static_cast<uint32_t>(seg[seg_len - 1]) << 8;
    }
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return static_cast<uint16_t>(~sum);
}

inline void write_be16(uint8_t* p, uint16_t v) { abi::wr_be16(p, v); }
inline void write_be32(uint8_t* p, uint32_t v) { abi::wr_be32(p, v); }
inline uint32_t read_be32(const uint8_t* p) { return abi::rd_be32(p); }

size_t build_tcp_seg(uint8_t* out, const uint8_t src_ip[4], const uint8_t dst_ip[4],
                     uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack,
                     uint8_t flags, const char* payload, size_t plen) {
    for (size_t i = 0; i < 20; ++i) out[i] = 0;
    write_be16(out + 0, sport);
    write_be16(out + 2, dport);
    write_be32(out + 4, seq);
    write_be32(out + 8, ack);
    out[12] = 0x50; // Data offset = 5 (20 bytes)
    out[13] = flags;
    write_be16(out + 14, 4096); // Window
    for (size_t i = 0; i < plen; ++i) out[20 + i] = static_cast<uint8_t>(payload[i]);
    const uint16_t csum = tcp_checksum(src_ip, dst_ip, out, 20 + plen);
    write_be16(out + 16, csum);
    return 20 + plen;
}

bool run_tcp_http_loopback() {
    static constexpr uint8_t kLo[4] = {127, 0, 0, 1};
    uint8_t seg[128];
    uint32_t c_seq = 1000, s_seq = 5000;

    // 1. Client -> Server: SYN
    size_t n = build_tcp_seg(seg, kLo, kLo, 40000, 80, c_seq, 0, kTcpSyn, nullptr, 0);
    if (tcp_checksum(kLo, kLo, seg, n) != 0 || seg[13] != kTcpSyn) return false;
    uint32_t s_ack = read_be32(seg + 4) + 1;

    // 2. Server -> Client: SYN-ACK
    n = build_tcp_seg(seg, kLo, kLo, 80, 40000, s_seq, s_ack, kTcpSyn | kTcpAck, nullptr, 0);
    if (tcp_checksum(kLo, kLo, seg, n) != 0 || read_be32(seg + 8) != c_seq + 1) return false;
    ++c_seq;
    uint32_t c_ack = read_be32(seg + 4) + 1;

    // 3. Client -> Server: ACK + HTTP GET
    static constexpr char kReq[] = "GET / HTTP/1.0\r\n\r\n";
    n = build_tcp_seg(seg, kLo, kLo, 40000, 80, c_seq, c_ack, kTcpPsh | kTcpAck, kReq, sizeof(kReq) - 1);
    if (tcp_checksum(kLo, kLo, seg, n) != 0) return false;
    c_seq += sizeof(kReq) - 1;
    ++s_seq;
    s_ack = c_seq;

    // 4. Server -> Client: HTTP/1.0 200 OK
    static constexpr char kResp[] = "HTTP/1.0 200 OK\r\n\r\nkrnl";
    n = build_tcp_seg(seg, kLo, kLo, 80, 40000, s_seq, s_ack, kTcpPsh | kTcpAck | kTcpFin, kResp, sizeof(kResp) - 1);
    if (tcp_checksum(kLo, kLo, seg, n) != 0) return false;
    return seg[20] == 'H' && seg[29] == '2' && seg[30] == '0' && seg[31] == '0';
}

size_t append_mac(char* out, size_t pos, const uint8_t mac[6]) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < 6; ++i) {
        out[pos++] = kHex[(mac[i] >> 4) & 0xF];
        out[pos++] = kHex[mac[i] & 0xF];
        if (i != 5) out[pos++] = ':';
    }
    return pos;
}

// Encode server fid: bit 16 = proto (0=tcp, 1=udp), bits 8..15 = conn_id (up to 256), bits 0..3 = kind (1=clone, 2=ctl, 3=data)
constexpr uint32_t make_net_fid(bool is_udp, uint32_t conn_id, uint32_t kind) {
    return (is_udp ? (1u << 16) : 0u) | ((conn_id & 0xFFu) << 8) | (kind & 0xFu) | 0x100000u;
}

bool sub_eq(const char* a, size_t a_len, const char* b) {
    size_t i = 0;
    while (i < a_len && b[i] != '\0') {
        if (a[i] != b[i]) return false;
        ++i;
    }
    return i == a_len && b[i] == '\0';
}

bool parse_connect_cmd(const char* s, size_t len, uint8_t ip_out[4], uint16_t* port_out, uint16_t* lport_out = nullptr) {
    // Format: "connect a.b.c.d!port[!lport]" (Plan 9 /net/tcp/N/ctl syntax)
    if (len < 10) return false;
    static constexpr char kPfx[] = "connect ";
    for (size_t i = 0; i < 8; ++i) {
        if (s[i] != kPfx[i]) return false;
    }
    size_t pos = 8;
    for (size_t oct = 0; oct < 4; ++oct) {
        uint32_t val = 0;
        bool any = false;
        while (pos < len && s[pos] >= '0' && s[pos] <= '9') {
            val = val * 10 + static_cast<uint32_t>(s[pos++] - '0');
            any = true;
        }
        if (!any || val > 255) return false;
        ip_out[oct] = static_cast<uint8_t>(val);
        if (oct < 3) {
            if (pos >= len || s[pos] != '.') return false;
            ++pos;
        }
    }
    if (pos >= len || s[pos] != '!') return false;
    ++pos;
    uint32_t port = 0;
    bool any_p = false;
    while (pos < len && s[pos] >= '0' && s[pos] <= '9') {
        port = port * 10 + static_cast<uint32_t>(s[pos++] - '0');
        any_p = true;
    }
    if (!any_p || port == 0 || port > 65535) return false;
    *port_out = static_cast<uint16_t>(port);
    if (lport_out) {
        *lport_out = 0;
        if (pos < len && s[pos] == '!') {
            ++pos;
            uint32_t lp = 0;
            bool any_lp = false;
            while (pos < len && s[pos] >= '0' && s[pos] <= '9') {
                lp = lp * 10 + static_cast<uint32_t>(s[pos++] - '0');
                any_lp = true;
            }
            if (any_lp && lp > 0 && lp <= 65535) *lport_out = static_cast<uint16_t>(lp);
        }
    }
    return true;
}

bool parse_ip6(const char* s, size_t len, uint8_t out[16]) {
    if (len < 2) return false;
    uint16_t head[8]{}, tail[8]{};
    size_t nh = 0, nt = 0;
    bool seen_dc = false;
    size_t pos = 0;
    while (pos < len) {
        if (s[pos] == ':') {
            if (pos + 1 < len && s[pos + 1] == ':') {
                if (seen_dc) return false;
                seen_dc = true;
                pos += 2;
                continue;
            }
            ++pos;
            if (pos >= len) return false;
        }
        uint32_t val = 0;
        int digs = 0;
        while (pos < len && digs < 4) {
            const char c = s[pos];
            uint32_t d = 0;
            if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + c - 'A');
            else break;
            val = (val << 4) | d;
            ++digs;
            ++pos;
        }
        if (digs == 0) return false;
        if (!seen_dc) {
            if (nh >= 8) return false;
            head[nh++] = static_cast<uint16_t>(val);
        } else {
            if (nt >= 8) return false;
            tail[nt++] = static_cast<uint16_t>(val);
        }
    }
    if (!seen_dc && nh != 8) return false;
    if (seen_dc && nh + nt > 7) return false;
    for (size_t i = 0; i < 16; ++i) out[i] = 0;
    for (size_t i = 0; i < nh; ++i) {
        out[i * 2] = static_cast<uint8_t>(head[i] >> 8);
        out[i * 2 + 1] = static_cast<uint8_t>(head[i] & 0xFFu);
    }
    for (size_t i = 0; i < nt; ++i) {
        const size_t idx = (8 - nt + i) * 2;
        out[idx] = static_cast<uint8_t>(tail[i] >> 8);
        out[idx + 1] = static_cast<uint8_t>(tail[i] & 0xFFu);
    }
    return true;
}

bool parse_connect6_cmd(const char* s, size_t len, uint8_t ip6_out[16], uint16_t* port_out) {
    // Format: "connect <ipv6>!port" or "connect [<ipv6>]!port"
    if (len < 12) return false;
    static constexpr char kPfx[] = "connect ";
    for (size_t i = 0; i < 8; ++i) if (s[i] != kPfx[i]) return false;
    size_t bang = 0;
    for (size_t i = 8; i < len; ++i) if (s[i] == '!') { bang = i; break; }
    if (bang <= 9 || bang + 1 >= len) return false;
    size_t a_start = 8, a_end = bang;
    if (s[a_start] == '[' && s[a_end - 1] == ']') { ++a_start; --a_end; }
    if (a_end <= a_start) return false;
    bool has_colon = false;
    for (size_t i = a_start; i < a_end; ++i) if (s[i] == ':') { has_colon = true; break; }
    if (!has_colon || !parse_ip6(s + a_start, a_end - a_start, ip6_out)) return false;
    uint32_t port = 0;
    bool any_p = false;
    for (size_t i = bang + 1; i < len && s[i] >= '0' && s[i] <= '9'; ++i) {
        port = port * 10u + static_cast<uint32_t>(s[i] - '0');
        any_p = true;
    }
    if (!any_p || port == 0 || port > 65535u) return false;
    *port_out = static_cast<uint16_t>(port);
    return true;
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    char mac_str[48];
    char arp_str[96];
    char ping_str[64];
    char tcp_str[48];
    char dns_str[64];
    char dns_res_str[64] = "127.0.0.1\n";
    bool dns_queried = false;
    char ip_str[96];
    for (size_t i = 0; i < sizeof(mac_str); ++i) mac_str[i] = 0;
    for (size_t i = 0; i < sizeof(arp_str); ++i) arp_str[i] = 0;
    for (size_t i = 0; i < sizeof(ping_str); ++i) ping_str[i] = 0;
    for (size_t i = 0; i < sizeof(tcp_str); ++i) tcp_str[i] = 0;
    for (size_t i = 0; i < sizeof(dns_str); ++i) dns_str[i] = 0;
    for (size_t i = 0; i < sizeof(ip_str); ++i) ip_str[i] = 0;

    if (run_tcp_http_loopback()) {
        static constexpr char kTcpOk[] = "tcp_handshake=OK http=200";
        for (size_t i = 0; i < sizeof(kTcpOk); ++i) tcp_str[i] = kTcpOk[i];
    } else {
        static constexpr char kTcpFail[] = "tcp_handshake=FAIL";
        for (size_t i = 0; i < sizeof(kTcpFail); ++i) tcp_str[i] = kTcpFail[i];
    }

    NetStack dev;
    init_conn_tables(ring);
    dev.nic = net::probe_nic(ring);
    const bool ok = (dev.nic != nullptr);
    if (ok) {
        const uint32_t rslots = (dev.nic->rx_ring_size >= 8u) ? dev.nic->rx_ring_size : 8u;
        uint32_t wnd = ((rslots * 3u) / 4u) * 1448u;
        if (wnd < 8192u) wnd = 8192u;
        if (wnd > 65535u) wnd = 65535u;
        g_tcp_max_adv_wnd = wnd;
        size_t cap = static_cast<size_t>(rslots) * 2048u;
        if (cap < 16384u) cap = 16384u;
        if (cap > kMaxTcpRxBufCap) cap = kMaxTcpRxBufCap;
        g_tcp_rx_buf_cap = cap;
        // RFC 7323 window scale shift: 2 for 256 KiB, 1 for 128 KiB, 0 for <= 64 KiB.
        g_tcp_rx_wscale = (cap >= 262144u) ? 2u : (cap >= 131072u) ? 1u : 0u;
    }
    bool gw_ready = false;
    uint8_t saved_gw_mac[6]{};

    if (ok) {
        dev.run_dhcp(ring);

        size_t pos = append_mac(mac_str, 0, dev.nic->mac);
        pos = usr::append_str(mac_str, pos, " (tx=1)");
        mac_str[pos] = '\0';
        size_t ipos = 0;
        ipos = usr::append_str(ip_str, ipos, "ip=");
        ipos = append_ip(ip_str, ipos, dev.my_ip);
        ip_str[ipos++] = '/';
        ipos = usr::append_uint(ip_str, ipos, dev.prefix_len);
        ipos = usr::append_str(ip_str, ipos, " gw=");
        ipos = append_ip(ip_str, ipos, dev.gw_ip);
        ipos = usr::append_str(ip_str, ipos, " dns=");
        ipos = append_ip(ip_str, ipos, dev.dns_ip);
        ipos = usr::append_str(ip_str, ipos, " mac=");
        ipos = append_mac(ip_str, ipos, dev.nic->mac);
        ip_str[ipos] = '\0';

        uint8_t gw_mac[6]{};
        bool gw_ok = false;
        if (dev.resolve_arp_gateway(ring, gw_mac)) {
            gw_ok = true;
            dev.send_udp_probe(ring, gw_mac);
            size_t apos = 0;
            apos = usr::append_str(arp_str, apos, "gw=");
            apos = append_ip(arp_str, apos, dev.gw_ip);
            apos = usr::append_str(arp_str, apos, " mac=");
            apos = append_mac(arp_str, apos, gw_mac);
            apos = usr::append_str(arp_str, apos, " udp_tx=1");
            arp_str[apos] = '\0';

            if (dev.ping_gateway(ring, gw_mac)) {
                size_t ppos = append_ip(ping_str, 0, dev.gw_ip);
                ppos = usr::append_str(ping_str, ppos, " icmp_echo_reply seq=1 ok");
                ping_str[ppos] = '\0';
            } else {
                size_t ppos = append_ip(ping_str, 0, dev.gw_ip);
                ppos = usr::append_str(ping_str, ppos, " icmp_timeout");
                ping_str[ppos] = '\0';
            }

            if (gw_ok) {
                gw_ready = true;
                dev.gw_ready = true;
                for (size_t i = 0; i < 6; ++i) {
                    saved_gw_mac[i] = gw_mac[i];
                    dev.gw_mac[i] = gw_mac[i];
                }
            }
            uint8_t dns_rcode = 0xFF;
            bool dns_has_a = false;
            uint8_t dns_a_ip[4]{};
            if (dev.query_dns_server(ring, gw_mac, &dns_rcode, &dns_has_a, dns_a_ip)) {
                size_t dpos = append_ip(dns_str, 0, dev.dns_ip);
                dpos = usr::append_str(dns_str, dpos, " dns_rx=1 rcode=");
                dpos = usr::append_uint(dns_str, dpos, dns_rcode);
                if (dns_has_a) {
                    dpos = usr::append_str(dns_str, dpos, " a=");
                    dpos = append_ip(dns_str, dpos, dns_a_ip);
                }
                dpos = usr::append_str(dns_str, dpos, " rx_repost=");
                dpos = usr::append_uint(dns_str, dpos, dev.nic->rx_reposted);
                dpos = usr::append_str(dns_str, dpos, " irq=");
                dpos = usr::append_uint(dns_str, dpos, dev.nic->irq_wakeups);
                dns_str[dpos] = '\0';
            } else {
                size_t dpos = append_ip(dns_str, 0, dev.dns_ip);
                dpos = usr::append_str(dns_str, dpos, " dns_tx=1 rx_repost=");
                dpos = usr::append_uint(dns_str, dpos, dev.nic->rx_reposted);
                dpos = usr::append_str(dns_str, dpos, " irq=");
                dpos = usr::append_uint(dns_str, dpos, dev.nic->irq_wakeups);
                dns_str[dpos] = '\0';
            }
        } else {
            size_t apos = usr::append_str(arp_str, 0, "gw=");
            apos = append_ip(arp_str, apos, dev.gw_ip);
            apos = usr::append_str(arp_str, apos, " mac=timeout udp_tx=0");
            arp_str[apos] = '\0';
            size_t ppos = append_ip(ping_str, 0, dev.gw_ip);
            ppos = usr::append_str(ping_str, ppos, " no_arp");
            ping_str[ppos] = '\0';
            size_t dpos = append_ip(dns_str, 0, dev.dns_ip);
            dpos = usr::append_str(dns_str, dpos, " no_arp");
            dns_str[dpos] = '\0';
        }
    } else {
        static constexpr char kNoNet[] = "NO-VIRTIO-NET";
        for (size_t i = 0; i < sizeof(kNoNet); ++i) mac_str[i] = kNoNet[i];
        for (size_t i = 0; i < sizeof(kNoNet); ++i) arp_str[i] = kNoNet[i];
        for (size_t i = 0; i < sizeof(kNoNet); ++i) ping_str[i] = kNoNet[i];
        for (size_t i = 0; i < sizeof(kNoNet); ++i) dns_str[i] = kNoNet[i];
        static constexpr char kLoIp[] = "ip=127.0.0.1/8 loopback";
        for (size_t i = 0; i < sizeof(kLoIp); ++i) ip_str[i] = kLoIp[i];
    }

    static constexpr char kMacPath[]  = "/net/mac";
    static constexpr char kArpPath[]  = "/net/arp";
    static constexpr char kPingPath[] = "/net/ping";
    static constexpr char kTcpPath[]  = "/net/tcp";
    static constexpr char kDnsPath[]  = "/net/dns";
    static constexpr char kIpPath[]   = "/net/ip";
    static constexpr char kDhcpPath[] = "/net/dhcp";
    static constexpr char kTftpPath[] = "/net/tftp";
    static constexpr char kUdpPath[]  = "/net/udp";
    static constexpr char kIp6Path[]  = "/net/ip6";
    static constexpr char kPing6Path[] = "/net/ping6";
    static constexpr char kNtpPath[]   = "/net/ntp";
    static char ip6_str[192]{};
    static char ping6_str[128]{};
    static char ntp_str[64] = "ntp ready\n";
    auto append_hex16 = [](char* dst, size_t p, uint16_t v) -> size_t {
        static constexpr char kHex[] = "0123456789abcdef";
        bool started = false;
        for (int s = 12; s >= 0; s -= 4) {
            const uint8_t d = static_cast<uint8_t>((v >> s) & 0xFu);
            if (d != 0 || started || s == 0) { dst[p++] = kHex[d]; started = true; }
        }
        return p;
    };
    auto append_ip6 = [&](char* dst, size_t p, const uint8_t a[16]) -> size_t {
        for (size_t i = 0; i < 16; i += 2) {
            if (i > 0) dst[p++] = ':';
            p = append_hex16(dst, p, static_cast<uint16_t>((static_cast<uint16_t>(a[i]) << 8) | a[i + 1]));
        }
        return p;
    };
    auto refresh_ip6_str = [&]() {
        size_t p = usr::append_str(ip6_str, 0, "ll=");
        p = append_ip6(ip6_str, p, dev.ip6_ll);
        p = usr::append_str(ip6_str, p, " global=");
        p = append_ip6(ip6_str, p, dev.ip6_global);
        p = usr::append_str(ip6_str, p, " slaac=");
        p = usr::append_uint(ip6_str, p, dev.ip6_slaac_ok ? 1u : 0u);
        p = usr::append_str(ip6_str, p, " tx6=");
        p = usr::append_uint(ip6_str, p, dev.ip6_tx);
        p = usr::append_str(ip6_str, p, " rx6=");
        p = usr::append_uint(ip6_str, p, dev.ip6_rx);
        p = usr::append_str(ip6_str, p, " ndp=");
        p = usr::append_uint(ip6_str, p, dev.ndp_rx);
        ip6_str[p++] = '\n';
        ip6_str[p] = '\0';
    };
    if (ok) {
        dev.init_ipv6_from_mac();
        if (!dev.ip6_gw_ready && gw_ready) {
            for (size_t i = 0; i < 6; ++i) dev.ip6_gw_mac[i] = saved_gw_mac[i];
            dev.ip6_gw_ready = true;
        }
    }
    refresh_ip6_str();
    {
        size_t p = usr::append_str(ping6_str, 0, "ping6 ready\n");
        ping6_str[p] = '\0';
    }
    const int32_t ep_mac  = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kMacPath),
                                                               sizeof(kMacPath) - 1, 0, 102));
    const int32_t ep_arp  = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kArpPath),
                                                               sizeof(kArpPath) - 1, 0, 103));
    const int32_t ep_ping = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kPingPath),
                                                               sizeof(kPingPath) - 1, 0, 106));
    const int32_t ep_tcp  = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kTcpPath),
                                                               sizeof(kTcpPath) - 1, 0, 107));
    const int32_t ep_dns  = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kDnsPath),
                                                               sizeof(kDnsPath) - 1, 0, 108));
    const int32_t ep_ip   = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kIpPath),
                                                               sizeof(kIpPath) - 1, 0, 111));
    const int32_t ep_dhcp = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kDhcpPath),
                                                               sizeof(kDhcpPath) - 1, 0, 112));
    const int32_t ep_tftp = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kTftpPath),
                                                               sizeof(kTftpPath) - 1, 0, 113));
    const int32_t ep_ip6  = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kIp6Path),
                                                               sizeof(kIp6Path) - 1, 0, 114));
    const int32_t ep_ping6 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                reinterpret_cast<uintptr_t>(kPing6Path),
                                                                sizeof(kPing6Path) - 1, 0, 115));
    const int32_t ep_ntp   = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                reinterpret_cast<uintptr_t>(kNtpPath),
                                                                sizeof(kNtpPath) - 1, 0, 116));
    uint8_t* tftp_buf = nullptr;
    size_t tftp_len = 0;
    char dhcp_str[96]{};
    if (ok && (dev.dhcp_leased || gw_ready)) {
        size_t dp = usr::append_str(dhcp_str, 0, dev.dhcp_leased ? "dhcp=OK(lease) ip=" : "dhcp=OK ip=");
        dp = append_ip(dhcp_str, dp, dev.my_ip);
        dhcp_str[dp++] = '/';
        dp = usr::append_uint(dhcp_str, dp, dev.prefix_len);
        dp = usr::append_str(dhcp_str, dp, " gw=");
        dp = append_ip(dhcp_str, dp, dev.gw_ip);
        dp = usr::append_str(dhcp_str, dp, " dns=");
        dp = append_ip(dhcp_str, dp, dev.dns_ip);
        dhcp_str[dp] = '\0';
    } else {
        static constexpr char kDhcpLo[] = "dhcp=loopback ip=127.0.0.1/8";
        for (size_t i = 0; i < sizeof(kDhcpLo); ++i) dhcp_str[i] = kDhcpLo[i];
    }
    const int32_t ep_tcp_dir = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                  reinterpret_cast<uintptr_t>(kTcpPath),
                                                                  sizeof(kTcpPath) - 1, 1, 109));
    const int32_t ep_udp_dir = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                  reinterpret_cast<uintptr_t>(kUdpPath),
                                                                  sizeof(kUdpPath) - 1, 1, 110));

    abi::IpcMsg msg;
    for (;;) {
        const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcRecv,
                                                             abi::kIpcRecvAny,
                                                             reinterpret_cast<uintptr_t>(&msg),
                                                             sizeof(msg), 0, 104));
        if (r > 0) {
            const int32_t ep = static_cast<int32_t>(msg.reserved);
            if (ep == ep_tcp_dir || ep == ep_udp_dir) {
                const bool is_udp = (ep == ep_udp_dir);
                NetConn* table = is_udp ? g_udp_conns : g_tcp_conns;
                int32_t reply_status = abi::kErrOk;

                if (msg.op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
                    const char* sub = msg.data;
                    const size_t slen = (msg.len <= sizeof(msg.data)) ? msg.len : sizeof(msg.data);
                    if (sub_eq(sub, slen, "clone")) {
                        int32_t slot = -1;
                        for (size_t i = 0; i < g_max_conns; ++i) {
                            if (table[i].state == ConnState::kFree) {
                                slot = static_cast<int32_t>(i);
                                break;
                            }
                        }
                        if (slot < 0) {
                            reply_status = abi::kErrNoMem;
                        } else {
                            table[slot].state = ConnState::kAllocated;
                            ensure_conn_rx_buf(ring, table[slot], is_udp, static_cast<size_t>(slot));
                            table[slot].wire_tcp = false;
                            table[slot].is_v6 = false;
                            table[slot].wire_rx_flags = 0;
                            for (size_t k = 0; k < 4; ++k) table[slot].dst_ip[k] = 0;
                            for (size_t k = 0; k < 16; ++k) table[slot].dst_ip6[k] = 0;
                            table[slot].dst_port = 0;
                            table[slot].src_port = g_ephemeral_port++;
                            if (g_ephemeral_port > 60000u || g_ephemeral_port < 40000u) g_ephemeral_port = 40000u;
                            g_tcp_isn += 0x10001u;
                            table[slot].seq = g_tcp_isn;
                            table[slot].ack = 0;
                            table[slot].peer_wnd = 65535u;
                            table[slot].rx_wscale = g_tcp_rx_wscale;
                            table[slot].peer_wscale = 0u;
                            table[slot].wscale_ok = false;
                            table[slot].tx_bytes = 0;
                            table[slot].peer_id = -1;
                            table[slot].accept_head = 0;
                            table[slot].accept_tail = 0;
                            table[slot].rx_len = 0;
                            tcp_clear_ooo(table[slot]);
                            reply_status = static_cast<int32_t>(
                                make_net_fid(is_udp, static_cast<uint32_t>(slot), 1));
                        }
                    } else if (slen >= 5 && sub[0] >= '0' && sub[0] <= '9') {
                        uint32_t id = 0;
                        size_t dpos = 0;
                        while (dpos < slen && sub[dpos] >= '0' && sub[dpos] <= '9') {
                            id = id * 10u + static_cast<uint32_t>(sub[dpos++] - '0');
                        }
                        if (dpos == 0 || dpos >= slen || sub[dpos] != '/' || id >= g_max_conns) {
                            reply_status = abi::kErrNoEnt;
                        } else if (table[id].state == ConnState::kFree) {
                            reply_status = abi::kErrNoEnt;
                        } else if (sub_eq(sub + dpos + 1, slen - dpos - 1, "ctl")) {
                            reply_status = static_cast<int32_t>(make_net_fid(is_udp, id, 2));
                        } else if (sub_eq(sub + dpos + 1, slen - dpos - 1, "data")) {
                            reply_status = static_cast<int32_t>(make_net_fid(is_udp, id, 3));
                        } else if (!is_udp && sub_eq(sub + dpos + 1, slen - dpos - 1, "listen")) {
                            reply_status = static_cast<int32_t>(make_net_fid(false, id, 4));
                        } else {
                            reply_status = abi::kErrNoEnt;
                        }
                    } else {
                        reply_status = abi::kErrNoEnt;
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                    const uint32_t id = (msg.fid >> 8) & 0xFFu;
                    uint32_t kind = msg.fid & 0xFu;
                    size_t wlen = 0;
                    const char* wbuf = resolve_msg_src(ring, msg, &wlen);
                    static char ctl_wbuf[256];
                    if (kind == 2) {
                        size_t cl = (wbuf && wlen < sizeof(ctl_wbuf) - 1) ? wlen : (wbuf ? sizeof(ctl_wbuf) - 1 : 0u);
                        for (size_t i = 0; i < cl; ++i) ctl_wbuf[i] = wbuf[i];
                        ctl_wbuf[cl] = '\0';
                        wbuf = ctl_wbuf;
                        wlen = cl;
                    }

                    if (id < g_max_conns && kind == 2) { // ctl
                        uint8_t ip[4]{};
                        uint8_t ip6[16]{};
                        uint16_t port = 0;
                        if (parse_connect6_cmd(wbuf, wlen, ip6, &port)) {
                            for (size_t i = 0; i < 16; ++i) table[id].dst_ip6[i] = ip6[i];
                            table[id].dst_port = port;
                            table[id].rx_len = 0;
                            table[id].wire_tcp = false;
                            table[id].is_v6 = true;
                            table[id].wire_rx_flags = 0;
                            if (!is_udp && ok) {
                                if (!dev.ip6_gw_ready) (void)dev.ndp_solicit_router(ring);
                                if (dev.ip6_gw_ready) {
                                    dev.send_tcp6_segment(ring, dev.ip6_gw_mac, ip6, table[id].src_port,
                                                          port, table[id].seq, 0, 0x02, nullptr, 0);
                                    uint8_t rflags = 0;
                                    uint32_t rseq = 0;
                                    if (dev.wait_tcp6_reply(ring, ip6, port, table[id].src_port, &rflags, &rseq) &&
                                        (rflags & 0x04u) == 0u && (rflags & 0x12u) == 0x12u) {
                                        table[id].wire_rx_flags = rflags;
                                        table[id].ack = rseq + 1;
                                        table[id].seq += 1;
                                        dev.send_tcp6_segment(ring, dev.ip6_gw_mac, ip6, table[id].src_port,
                                                              port, table[id].seq, table[id].ack, 0x10, nullptr, 0);
                                        table[id].wire_tcp = true;
                                        table[id].state = ConnState::kEstablished;
                                    } else {
                                        table[id].wire_rx_flags = rflags;
                                        table[id].wire_tcp = false;
                                        table[id].state = ConnState::kClosed;
                                        reply_status = abi::kErrInval;
                                    }
                                } else {
                                    reply_status = abi::kErrInval;
                                }
                            } else {
                                table[id].state = ConnState::kEstablished;
                            }
                        } else if (uint16_t lport = 0; parse_connect_cmd(wbuf, wlen, ip, &port, &lport)) {
                            table[id].is_v6 = false;
                            for (size_t i = 0; i < 4; ++i) table[id].dst_ip[i] = ip[i];
                            table[id].dst_port = port;
                            if (lport != 0) table[id].src_port = lport;
                            table[id].rx_len = 0;
                            table[id].wire_tcp = false;
                            table[id].wire_rx_flags = 0;
                            if (!is_udp) {
                                const bool is_loopback = (ip[0] == 127 && ip[1] == 0 && ip[2] == 0 && ip[3] == 1);
                                if (!is_loopback && ok && !gw_ready) {
                                    if (dev.resolve_arp_gateway(ring, saved_gw_mac)) {
                                        gw_ready = true;
                                    }
                                }
                                if (!is_loopback && ok && gw_ready) {
                                    // Real wire IPv4/TCP SYN with RFC 7323 WScale (retry once if ARP/switch drops first SYN)
                                    bool syn_ok = false;
                                    uint8_t rflags = 0;
                                    uint32_t rseq = 0;
                                    uint16_t rwnd = 65535u;
                                    uint8_t peer_ws = 0xFFu;
                                    for (int syn_try = 0; syn_try < 2 && !syn_ok; ++syn_try) {
                                        dev.send_tcp_segment(ring, saved_gw_mac, ip, table[id].src_port,
                                                             port, table[id].seq, 0, 0x02, nullptr, 0);
                                        if (dev.wait_tcp_reply(ring, ip, port, table[id].src_port, &rflags, &rseq,
                                                               nullptr, 0, nullptr, nullptr, &rwnd, &peer_ws) &&
                                            (rflags & 0x04u) == 0u && (rflags & 0x12u) == 0x12u) {
                                            syn_ok = true;
                                        }
                                    }
                                    if (syn_ok) {
                                        table[id].wire_rx_flags = rflags;
                                        table[id].ack = rseq + 1;
                                        table[id].rx_wscale = g_tcp_rx_wscale;
                                        if (peer_ws != 0xFFu) {
                                            table[id].peer_wscale = peer_ws;
                                            table[id].wscale_ok = true;
                                        } else {
                                            table[id].peer_wscale = 0u;
                                            table[id].wscale_ok = false;
                                        }
                                        table[id].peer_wnd = static_cast<uint32_t>(rwnd) <<
                                            (table[id].wscale_ok ? table[id].peer_wscale : 0u);
                                        // SYN-ACK received: send ACK to complete 3-way handshake!
                                        table[id].seq += 1;
                                        const size_t rem_syn = (table[id].rx_cap > 1u) ? (table[id].rx_cap - 1u) : 0u;
                                        dev.send_tcp_segment(ring, saved_gw_mac, ip, table[id].src_port,
                                                             port, table[id].seq, table[id].ack, 0x10, nullptr, 0,
                                                             tcp_adv_wnd_conn(table[id], rem_syn));
                                        table[id].wire_tcp = true;
                                        table[id].state = ConnState::kEstablished;
                                    } else {
                                        table[id].wire_rx_flags = rflags;
                                        table[id].wire_tcp = false;
                                        table[id].state = ConnState::kClosed;
                                        reply_status = abi::kErrInval;
                                    }
                                } else if (is_loopback) {
                                    // Check if a local Plan 9 TCP listener is announced on this port.
                                    int32_t listener = -1;
                                    for (size_t li = 0; li < g_max_conns; ++li) {
                                        if (table[li].state == ConnState::kListening && table[li].src_port == port) {
                                            listener = static_cast<int32_t>(li);
                                            break;
                                        }
                                    }
                                    if (listener >= 0) {
                                        int32_t acc = -1;
                                        for (size_t ai = 0; ai < g_max_conns; ++ai) {
                                            if (table[ai].state == ConnState::kFree) {
                                                acc = static_cast<int32_t>(ai);
                                                break;
                                            }
                                        }
                                        if (acc >= 0) {
                                            table[acc].state = ConnState::kEstablished;
                                            ensure_conn_rx_buf(ring, table[acc], is_udp, static_cast<size_t>(acc));
                                            table[acc].src_port = port;
                                            table[acc].dst_port = table[id].src_port;
                                            table[acc].peer_id = static_cast<int32_t>(id);
                                            table[acc].accept_head = 0;
                                            table[acc].accept_tail = 0;
                                            table[acc].rx_len = 0;
                                            table[acc].wire_tcp = false;
                                            table[id].peer_id = acc;
                                            table[id].state = ConnState::kEstablished;
                                            const uint8_t next_tail = static_cast<uint8_t>((table[listener].accept_tail + 1u) & 3u);
                                            if (next_tail != table[listener].accept_head) {
                                                table[listener].accept_q[table[listener].accept_tail] = acc;
                                                table[listener].accept_tail = next_tail;
                                            }
                                        } else {
                                            reply_status = abi::kErrNoMem;
                                        }
                                    } else if (port == 80 && run_tcp_http_loopback()) {
                                        // Only the built-in HTTP endpoint can connect without
                                        // a listener. Other clients may retry after announce.
                                        table[id].state = ConnState::kEstablished;
                                        table[id].seq += 1;
                                    } else {
                                        reply_status = abi::kErrInval;
                                    }
                                } else if (run_tcp_http_loopback()) {
                                    table[id].state = ConnState::kEstablished;
                                    table[id].seq += 1;
                                } else {
                                    reply_status = abi::kErrInval;
                                }
                            } else {
                                table[id].state = ConnState::kEstablished;
                            }
                        } else if (!is_udp && wlen > 9 && wbuf[0] == 'a' && wbuf[1] == 'n' && wbuf[2] == 'n' &&
                                   wbuf[3] == 'o' && wbuf[4] == 'u' && wbuf[5] == 'n' && wbuf[6] == 'c' &&
                                   wbuf[7] == 'e' && wbuf[8] == ' ') {
                            uint32_t lport = 0;
                            for (size_t k = 9; k < wlen && wbuf[k] >= '0' && wbuf[k] <= '9'; ++k) {
                                lport = lport * 10u + static_cast<uint32_t>(wbuf[k] - '0');
                            }
                            if (lport > 0 && lport <= 65535) {
                                table[id].state = ConnState::kListening;
                                table[id].src_port = static_cast<uint16_t>(lport);
                                table[id].accept_head = 0;
                                table[id].accept_tail = 0;
                                table[id].peer_id = -1;
                            } else {
                                reply_status = abi::kErrInval;
                            }
                        } else if (sub_eq(wbuf, wlen, "close")) {
                            if (!is_udp && table[id].wire_tcp && ok) {
                                if (table[id].is_v6 && dev.ip6_gw_ready) {
                                    dev.send_tcp6_segment(ring, dev.ip6_gw_mac, table[id].dst_ip6,
                                                          table[id].src_port, table[id].dst_port,
                                                          table[id].seq, table[id].ack, 0x11, nullptr, 0);
                                } else if (!table[id].is_v6 && gw_ready) {
                                    dev.send_tcp_segment(ring, saved_gw_mac, table[id].dst_ip,
                                                         table[id].src_port, table[id].dst_port,
                                                         table[id].seq, table[id].ack, 0x11, nullptr, 0); // FIN+ACK
                                }
                            }
                            table[id].state = ConnState::kFree;
                            table[id].wire_tcp = false;
                            table[id].is_v6 = false;
                            table[id].peer_id = -1;
                            table[id].accept_head = 0;
                            table[id].accept_tail = 0;
                            table[id].rx_len = 0;
                        } else {
                            reply_status = abi::kErrInval;
                        }
                        if (reply_status == abi::kErrOk) {
                            reply_status = static_cast<int32_t>(wlen);
                        }
                    } else if (id < g_max_conns && kind == 3 && table[id].state == ConnState::kEstablished && wbuf != nullptr) { // data
                        if (!is_udp && table[id].peer_id >= 0 && table[id].peer_id < static_cast<int32_t>(g_max_conns)) {
                            NetConn& peer = table[table[id].peer_id];
                            size_t space = (peer.rx_cap > peer.rx_len + 1u)
                                               ? (peer.rx_cap - 1u - peer.rx_len)
                                               : 0;
                            size_t copy_n = wlen < space ? wlen : space;
                            for (size_t i = 0; i < copy_n; ++i) peer.rx_buf[peer.rx_len + i] = wbuf[i];
                            peer.rx_len += copy_n;
                            peer.rx_buf[peer.rx_len] = '\0';
                            table[id].seq += static_cast<uint32_t>(copy_n);
                            table[id].tx_bytes += static_cast<uint32_t>(copy_n);
                            reply_status = static_cast<int32_t>(copy_n);
                        } else if (!is_udp && table[id].wire_tcp && table[id].is_v6 && ok && dev.ip6_gw_ready) {
                            constexpr size_t kTcp6Mss = 1360u;
                            size_t sent = 0;
                            while (sent < wlen) {
                                const size_t seg_len = (wlen - sent > kTcp6Mss) ? kTcp6Mss : (wlen - sent);
                                uint8_t rflags = 0;
                                uint32_t rseq = 0;
                                size_t rplen = 0;
                                bool got_reply = false;
                                const size_t rx_avail = (table[id].rx_cap > table[id].rx_len + 1u)
                                    ? (table[id].rx_cap - 1u - table[id].rx_len) : 0u;
                                const uint16_t adv_wnd = tcp_adv_wnd(rx_avail);
                                for (int attempt = 0; attempt < 3 && !got_reply; ++attempt) {
                                    if (attempt > 0) ++table[id].retransmits;
                                    dev.send_tcp6_segment(ring, dev.ip6_gw_mac, table[id].dst_ip6,
                                                          table[id].src_port, table[id].dst_port,
                                                          table[id].seq, table[id].ack, 0x18,
                                                          reinterpret_cast<const uint8_t*>(wbuf + sent), seg_len, adv_wnd);
                                    got_reply = dev.wait_tcp6_reply(ring, table[id].dst_ip6, table[id].dst_port,
                                                                    table[id].src_port, &rflags, &rseq,
                                                                    table[id].rx_buf + table[id].rx_len, rx_avail, &rplen);
                                }
                                if (!got_reply) {
                                    if (sent == 0) reply_status = abi::kErrAgain;
                                    break;
                                }
                                table[id].seq += static_cast<uint32_t>(seg_len);
                                table[id].tx_bytes += static_cast<uint32_t>(seg_len);
                                sent += seg_len;
                                if (got_reply && rplen > 0) {
                                    if (rseq == table[id].ack) {
                                        table[id].rx_len += rplen;
                                        table[id].rx_buf[table[id].rx_len] = '\0';
                                        table[id].ack = rseq + static_cast<uint32_t>(rplen);
                                    }
                                    const size_t rem = (table[id].rx_cap > table[id].rx_len + 1u)
                                        ? (table[id].rx_cap - 1u - table[id].rx_len) : 0u;
                                    dev.send_tcp6_segment(ring, dev.ip6_gw_mac, table[id].dst_ip6,
                                                          table[id].src_port, table[id].dst_port,
                                                          table[id].seq, table[id].ack, 0x10, nullptr, 0,
                                                          tcp_adv_wnd(rem));
                                }
                                if (got_reply && (rflags & 0x04u) != 0) {
                                    table[id].state = ConnState::kClosed;
                                    if (sent == 0) reply_status = abi::kErrReset;
                                    break;
                                }
                                if (got_reply && (rflags & 0x01u) != 0) {
                                    ++table[id].ack;
                                    dev.send_tcp6_segment(ring, dev.ip6_gw_mac, table[id].dst_ip6,
                                                          table[id].src_port, table[id].dst_port,
                                                          table[id].seq, table[id].ack, 0x10, nullptr, 0, 0);
                                    table[id].state = ConnState::kClosed;
                                    break;
                                }
                            }
                            if (reply_status == abi::kErrOk) {
                                reply_status = static_cast<int32_t>(sent);
                            }
                        } else if (!is_udp && table[id].wire_tcp && !table[id].is_v6 && ok && gw_ready) {
                            // Pipelined multi-segment MSS (1460B) wire IPv4/TCP TX with cumulative ACK & retransmit.
                            constexpr size_t kTcpMss = 1460u;
                            constexpr size_t kMaxTxBurstSegs = 16u;
                            static uint8_t tx_rx_tmp[kOooSegStride];
                            size_t sent = 0;
                            while (sent < wlen) {
                                // Drain any stale RX frames before sending so peer_wnd & ack are fresh.
                                {
                                    const volatile uint8_t* f = nullptr;
                                    uint32_t flen = 0, tok = 0;
                                    const uint32_t burst = (dev.nic && dev.nic->rx_ring_size > 16u) ? dev.nic->rx_ring_size : 64u;
                                    for (uint32_t rx_n = 0; rx_n < burst && dev.rx_pop(&f, &flen, &tok); ++rx_n) {
                                        dev.demux_rx_frame(ring, f, flen, /*defer_ack=*/true);
                                        dev.rx_repost(tok);
                                    }
                                }
                                size_t batch_cap = kMaxTxBurstSegs * kTcpMss;
                                if (table[id].peer_wnd >= kTcpMss && table[id].peer_wnd < batch_cap) {
                                    batch_cap = table[id].peer_wnd;
                                }
                                const size_t batch_len = (wlen - sent > batch_cap) ? batch_cap : (wlen - sent);
                                const uint32_t batch_start_seq = table[id].seq;
                                const uint32_t expect_ack = batch_start_seq + static_cast<uint32_t>(batch_len);
                                uint8_t rflags = 0;
                                uint32_t rseq = 0;
                                uint32_t acked_bytes = 0;
                                bool rx_data_seen = false;
                                bool got_full_ack = false;
                                bool got_rst = false;
                                bool got_fin = false;
                                const size_t rx_avail = (table[id].rx_cap > table[id].rx_len + 1u)
                                    ? (table[id].rx_cap - 1u - table[id].rx_len) : 0u;
                                const uint16_t adv_wnd = tcp_adv_wnd_conn(table[id], rx_avail);
                                for (int attempt = 0; attempt < 3 && !got_full_ack && !got_rst; ++attempt) {
                                    if (attempt > 0) ++table[id].retransmits;
                                    // Transmit all unacked MSS segments in this batch back-to-back.
                                    size_t boff = acked_bytes;
                                    while (boff < batch_len) {
                                        const size_t sl = (batch_len - boff > kTcpMss) ? kTcpMss : (batch_len - boff);
                                        const uint8_t seg_flags = (boff + sl >= batch_len) ? 0x18u : 0x10u;
                                        dev.send_tcp_segment(ring, saved_gw_mac, table[id].dst_ip,
                                                             table[id].src_port, table[id].dst_port,
                                                             batch_start_seq + static_cast<uint32_t>(boff),
                                                             table[id].ack, seg_flags,
                                                             reinterpret_cast<const uint8_t*>(wbuf + sent + boff),
                                                             sl, adv_wnd);
                                        boff += sl;
                                    }
                                    // Wait for cumulative ACK covering batch_len (draining partial ACKs & piggybacked RX).
                                    for (int rtry = 0; rtry < 32 && !got_full_ack && !got_rst; ++rtry) {
                                        uint32_t rack = 0;
                                        uint16_t rwnd = 0;
                                        size_t rplen = 0;
                                        if (!dev.wait_tcp_reply(ring, table[id].dst_ip, table[id].dst_port,
                                                                table[id].src_port, &rflags, &rseq,
                                                                reinterpret_cast<char*>(tx_rx_tmp), sizeof(tx_rx_tmp),
                                                                &rplen, &rack, &rwnd)) {
                                            break;
                                        }
                                        table[id].peer_wnd = static_cast<uint32_t>(rwnd) <<
                                            (table[id].wscale_ok ? table[id].peer_wscale : 0u);
                                        if ((rflags & 0x04u) != 0u) {
                                            got_rst = true;
                                            break;
                                        }
                                        if (rplen > 0) {
                                            tcp_ingest_segment(table[id], rseq, tx_rx_tmp, rplen);
                                            rx_data_seen = true;
                                        }
                                        if ((rflags & 0x01u) != 0u) got_fin = true;
                                        if ((rflags & 0x10u) != 0u) {
                                            const int32_t adv = static_cast<int32_t>(rack - batch_start_seq);
                                            if (adv > 0) {
                                                const uint32_t adv_u = (static_cast<uint32_t>(adv) > batch_len)
                                                    ? static_cast<uint32_t>(batch_len) : static_cast<uint32_t>(adv);
                                                if (adv_u > acked_bytes) acked_bytes = adv_u;
                                            }
                                            if (static_cast<int32_t>(rack - expect_ack) >= 0) {
                                                got_full_ack = true;
                                            }
                                        }
                                    }
                                }
                                if (acked_bytes == 0 && !got_rst) {
                                    if (sent == 0) reply_status = abi::kErrAgain;
                                    break;
                                }
                                table[id].seq += acked_bytes;
                                table[id].tx_bytes += acked_bytes;
                                sent += acked_bytes;
                                if (rx_data_seen && !got_rst && !got_fin) {
                                    const size_t rem = (table[id].rx_cap > table[id].rx_len + 1u)
                                        ? (table[id].rx_cap - 1u - table[id].rx_len) : 0u;
                                    dev.send_tcp_segment(ring, saved_gw_mac, table[id].dst_ip,
                                                         table[id].src_port, table[id].dst_port,
                                                         table[id].seq, table[id].ack, 0x10, nullptr, 0,
                                                         tcp_adv_wnd_conn(table[id], rem));
                                }
                                if (got_rst) {
                                    table[id].state = ConnState::kClosed;
                                    if (sent == 0) reply_status = abi::kErrReset;
                                    break;
                                }
                                if (got_fin) {
                                    // Peer sent FIN: acknowledge FIN and close cleanly.
                                    ++table[id].ack;
                                    dev.send_tcp_segment(ring, saved_gw_mac, table[id].dst_ip,
                                                         table[id].src_port, table[id].dst_port,
                                                         table[id].seq, table[id].ack, 0x10, nullptr, 0, 0);
                                    table[id].state = ConnState::kClosed;
                                    break;
                                }
                                if (!got_full_ack) break;
                            }
                            if (reply_status == abi::kErrOk) {
                                reply_status = static_cast<int32_t>(sent);
                            }
                        } else if (is_udp && ok && table[id].is_v6) {
                            if (!dev.ip6_gw_ready) (void)dev.ndp_solicit_router(ring);
                            if (dev.ip6_gw_ready) {
                                dev.send_udp6(ring, dev.ip6_gw_mac, table[id].dst_ip6,
                                              table[id].src_port, table[id].dst_port,
                                              reinterpret_cast<const uint8_t*>(wbuf), wlen);
                                table[id].tx_bytes += static_cast<uint32_t>(wlen);
                                reply_status = static_cast<int32_t>(wlen);
                            } else {
                                reply_status = abi::kErrInval;
                            }
                        } else if (is_udp && ok && !table[id].is_v6 &&
                                   (table[id].dst_ip[0] | table[id].dst_ip[1] |
                                    table[id].dst_ip[2] | table[id].dst_ip[3]) != 0u &&
                                   table[id].dst_ip[0] != 127u) {
                            uint8_t dst_mac[6]{};
                            if (dev.resolve_next_hop_mac(ring, table[id].dst_ip, dst_mac)) {
                                dev.send_udp_frame(ring, dst_mac, table[id].dst_ip,
                                                   table[id].src_port, table[id].dst_port,
                                                   reinterpret_cast<const uint8_t*>(wbuf), wlen);
                                table[id].tx_bytes += static_cast<uint32_t>(wlen);
                                reply_status = static_cast<int32_t>(wlen);
                            } else {
                                reply_status = abi::kErrInval;
                            }
                        } else if (!is_udp && table[id].dst_port == 80 && wlen >= 4 &&
                            wbuf[0] == 'G' && wbuf[1] == 'E' && wbuf[2] == 'T' && wbuf[3] == ' ') {
                            static constexpr char kResp[] = "HTTP/1.0 200 OK\r\n\r\nkrnl-net-tcp!";
                            table[id].rx_len = sizeof(kResp) - 1;
                            for (size_t i = 0; i < table[id].rx_len; ++i) table[id].rx_buf[i] = kResp[i];
                            table[id].rx_buf[table[id].rx_len] = '\0';
                            reply_status = static_cast<int32_t>(wlen);
                        } else {
                            // Loopback echo for TCP/UDP data streams.
                            table[id].rx_len = wlen;
                            for (size_t i = 0; i < wlen; ++i) table[id].rx_buf[i] = wbuf[i];
                            table[id].rx_buf[wlen] = '\0';
                            reply_status = static_cast<int32_t>(wlen);
                        }
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
                    char* dst = (msg.shm_id != 0)
                                    ? map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len)
                                    : nullptr;
                    if (!dst) {
                        reply_status = abi::kErrInval;
                    } else {
                    const uint32_t id = (msg.fid >> 8) & 0xFFu;
                    uint32_t kind = msg.fid & 0xFu;
                    static char rbuf[4097];
                    size_t rlen = 0;
                    if (id < g_max_conns) {
                        if (kind == 1) { // clone -> ASCII conn id
                            rlen = usr::append_uint(rbuf, 0, id);
                            rbuf[rlen] = '\0';
                        } else if (kind == 2) { // ctl -> state string
                            const char* st = (table[id].state == ConnState::kEstablished) ? "state=ESTABLISHED"
                                           : (table[id].state == ConnState::kListening)   ? "state=LISTEN"
                                           : (table[id].state == ConnState::kAllocated)   ? "state=ALLOCATED"
                                                                                          : "state=CLOSED";
                            rlen = usr::append_str(rbuf, 0, st);
                            if (table[id].wire_tcp) {
                                rlen = usr::append_str(rbuf, rlen, " wire_tcp=1 tx=");
                                rlen = usr::append_uint(rbuf, rlen, table[id].tx_bytes);
                                rlen = usr::append_str(rbuf, rlen, " segs=");
                                rlen = usr::append_uint(rbuf, rlen, table[id].rx_segs);
                                rlen = usr::append_str(rbuf, rlen, " ooo=");
                                rlen = usr::append_uint(rbuf, rlen, table[id].rx_ooo);
                                rlen = usr::append_str(rbuf, rlen, " reass=");
                                rlen = usr::append_uint(rbuf, rlen, table[id].rx_ooo_reass);
                                rlen = usr::append_str(rbuf, rlen, " ws=");
                                rlen = usr::append_uint(rbuf, rlen, table[id].wscale_ok ? table[id].rx_wscale : 0u);
                                rlen = usr::append_str(rbuf, rlen, " dup=");
                                rlen = usr::append_uint(rbuf, rlen, table[id].rx_dup);
                                rlen = usr::append_str(rbuf, rlen, " trunc=");
                                rlen = usr::append_uint(rbuf, rlen, table[id].rx_trunc);
                                rlen = usr::append_str(rbuf, rlen, " acks=");
                                rlen = usr::append_uint(rbuf, rlen, table[id].acks_tx);
                                rlen = usr::append_str(rbuf, rlen, " wcalls=");
                                rlen = usr::append_uint(rbuf, rlen, table[id].wait_calls);
                                rlen = usr::append_str(rbuf, rlen, " wto=");
                                rlen = usr::append_uint(rbuf, rlen, table[id].wait_to);
                                rlen = usr::append_str(rbuf, rlen, " s10=");
                                rlen = usr::append_uint(rbuf, rlen, dev.total_sleep10);
                                rlen = usr::append_str(rbuf, rlen, " rxlen=");
                                rlen = usr::append_uint(rbuf, rlen, static_cast<uint32_t>(table[id].rx_len));
                                rlen = usr::append_str(rbuf, rlen, " rtr=");
                                rlen = usr::append_uint(rbuf, rlen, table[id].retransmits);
                                if (dev.nic) {
                                    rlen = usr::append_str(rbuf, rlen, " irqw=");
                                    rlen = usr::append_uint(rbuf, rlen, dev.nic->irq_wakeups);
                                    rlen = usr::append_str(rbuf, rlen, " irqto=");
                                    rlen = usr::append_uint(rbuf, rlen, dev.nic->irq_timeouts);
                                    rlen = usr::append_str(rbuf, rlen, " ovw=");
                                    rlen = usr::append_uint(rbuf, rlen, dev.nic->rx_overflows);
                                    rlen = usr::append_str(rbuf, rlen, " ring=");
                                    rlen = usr::append_uint(rbuf, rlen, dev.nic->rx_ring_size);
                                    rlen = usr::append_str(rbuf, rlen, " mwnd=");
                                    rlen = usr::append_uint(rbuf, rlen, g_tcp_max_adv_wnd);
                                }
                            }
                            rbuf[rlen] = '\0';
                        } else if (kind == 3) { // data -> drain FIFO TCP stream buffer
                            if (!is_udp && table[id].wire_tcp && ok &&
                                (table[id].is_v6 ? dev.ip6_gw_ready : gw_ready) &&
                                table[id].state == ConnState::kEstablished) {
                                // 1. Non-blocking burst drain of any already-arrived NIC RX frames.
                                {
                                    const uint32_t prev_ack = table[id].ack;
                                    const uint32_t prev_dup = table[id].rx_dup;
                                    const uint32_t prev_ooo = table[id].rx_ooo;
                                    const volatile uint8_t* f = nullptr;
                                    uint32_t flen = 0, tok = 0;
                                    const uint32_t burst = (dev.nic && dev.nic->rx_ring_size > 16u) ? dev.nic->rx_ring_size : 64u;
                                    for (uint32_t rx_n = 0; rx_n < burst && dev.rx_pop(&f, &flen, &tok); ++rx_n) {
                                        dev.demux_rx_frame(ring, f, flen, /*defer_ack=*/true);
                                        dev.rx_repost(tok);
                                    }
                                    if ((table[id].ack != prev_ack || table[id].rx_dup != prev_dup || table[id].rx_ooo != prev_ooo) &&
                                        !table[id].is_v6 && gw_ready) {
                                        const size_t rem_w = (table[id].rx_cap > table[id].rx_len + 1u)
                                            ? (table[id].rx_cap - 1u - table[id].rx_len) : 0u;
                                        dev.send_tcp_segment(ring, saved_gw_mac, table[id].dst_ip,
                                                             table[id].src_port, table[id].dst_port,
                                                             table[id].seq, table[id].ack, 0x10, nullptr, 0,
                                                             tcp_adv_wnd_conn(table[id], rem_w));
                                    }
                                }
                                // 2. If buffer is still empty, wait for the next TCP segment, then drain burst.
                                static uint8_t rd_seg_tmp[kOooSegStride];
                                for (int poll = 0; poll < 4 && table[id].rx_len == 0; ++poll) {
                                    const size_t rx_avail = (table[id].rx_cap > table[id].rx_len + 1u)
                                        ? (table[id].rx_cap - 1u - table[id].rx_len) : 0u;
                                    if (rx_avail == 0) break;
                                    uint8_t rflags = 0;
                                    uint32_t rseq = 0;
                                    uint16_t rwnd = 0;
                                    size_t rplen = 0;
                                    ++table[id].wait_calls;
                                    const bool got = table[id].is_v6
                                        ? dev.wait_tcp6_reply(ring, table[id].dst_ip6, table[id].dst_port,
                                                              table[id].src_port, &rflags, &rseq,
                                                              reinterpret_cast<char*>(rd_seg_tmp), sizeof(rd_seg_tmp), &rplen)
                                        : dev.wait_tcp_reply(ring, table[id].dst_ip, table[id].dst_port,
                                                             table[id].src_port, &rflags, &rseq,
                                                             reinterpret_cast<char*>(rd_seg_tmp), sizeof(rd_seg_tmp), &rplen,
                                                             nullptr, &rwnd);
                                    if (!got) { ++table[id].wait_to; break; }
                                    if (!table[id].is_v6) {
                                        table[id].peer_wnd = static_cast<uint32_t>(rwnd) <<
                                            (table[id].wscale_ok ? table[id].peer_wscale : 0u);
                                    }
                                    if (rplen > 0) {
                                        tcp_ingest_segment(table[id], rseq, rd_seg_tmp, rplen);
                                        // Drain any back-to-back segments already in NIC RX ring before ACKing.
                                        if (!table[id].is_v6) {
                                            const volatile uint8_t* f = nullptr;
                                            uint32_t flen = 0, tok = 0;
                                            const uint32_t burst = (dev.nic && dev.nic->rx_ring_size > 16u) ? dev.nic->rx_ring_size : 64u;
                                            for (uint32_t rx_n = 0; rx_n < burst && dev.rx_pop(&f, &flen, &tok); ++rx_n) {
                                                dev.demux_rx_frame(ring, f, flen, /*defer_ack=*/true);
                                                dev.rx_repost(tok);
                                            }
                                        }
                                        const size_t rem_w = (table[id].rx_cap > table[id].rx_len + 1u)
                                            ? (table[id].rx_cap - 1u - table[id].rx_len) : 0u;
                                        if (table[id].is_v6) {
                                            dev.send_tcp6_segment(ring, dev.ip6_gw_mac, table[id].dst_ip6,
                                                                  table[id].src_port, table[id].dst_port,
                                                                  table[id].seq, table[id].ack, 0x10, nullptr, 0,
                                                                  tcp_adv_wnd(rem_w));
                                        } else {
                                            dev.send_tcp_segment(ring, saved_gw_mac, table[id].dst_ip,
                                                                 table[id].src_port, table[id].dst_port,
                                                                 table[id].seq, table[id].ack, 0x10, nullptr, 0,
                                                                 tcp_adv_wnd_conn(table[id], rem_w));
                                        }
                                    }
                                    if ((rflags & 0x04u) != 0) {
                                        table[id].state = ConnState::kClosed;
                                        break;
                                    }
                                    if ((rflags & 0x01u) != 0) {
                                        ++table[id].ack;
                                        if (table[id].is_v6) {
                                            dev.send_tcp6_segment(ring, dev.ip6_gw_mac, table[id].dst_ip6,
                                                                  table[id].src_port, table[id].dst_port,
                                                                  table[id].seq, table[id].ack, 0x10, nullptr, 0, 0);
                                        } else {
                                            dev.send_tcp_segment(ring, saved_gw_mac, table[id].dst_ip,
                                                                 table[id].src_port, table[id].dst_port,
                                                                 table[id].seq, table[id].ack, 0x10, nullptr, 0, 0);
                                        }
                                        table[id].state = ConnState::kClosed;
                                        break;
                                    }
                                }
                            } else if (is_udp && ok && !table[id].is_v6 &&
                                       table[id].dst_ip[0] != 127u && table[id].rx_len == 0) {
                                dev.poll_udp(ring, table[id]);
                            }
                            const size_t prev_avail = (table[id].rx_cap > table[id].rx_len + 1u)
                                ? (table[id].rx_cap - 1u - table[id].rx_len) : 0u;
                            rlen = table[id].rx_len;
                            if (rlen > msg.len) rlen = msg.len;
                            if (rlen > 0) {
                                net::nic_fast_copy(dst + msg.shm_offset, table[id].rx_buf, rlen);
                                const size_t rem = table[id].rx_len - rlen;
                                if (rem > 0) {
                                    for (size_t i = 0; i < rem; ++i) table[id].rx_buf[i] = table[id].rx_buf[rlen + i];
                                }
                                table[id].rx_len = rem;
                                table[id].rx_buf[rem] = '\0';
                                // Send Window Update ACK only on meaningful window openings (RFC 813 SWS avoidance).
                                const size_t new_avail = (table[id].rx_cap > table[id].rx_len + 1u)
                                    ? (table[id].rx_cap - 1u - table[id].rx_len) : 0u;
                                const uint16_t old_wnd = table[id].is_v6 ? tcp_adv_wnd(prev_avail) : tcp_adv_wnd_conn(table[id], prev_avail);
                                const uint16_t new_wnd = table[id].is_v6 ? tcp_adv_wnd(new_avail) : tcp_adv_wnd_conn(table[id], new_avail);
                                if (!is_udp && table[id].wire_tcp && ok &&
                                    table[id].state == ConnState::kEstablished &&
                                    new_wnd > old_wnd &&
                                    (static_cast<uint32_t>(new_wnd - old_wnd) >= 4096u ||
                                     (old_wnd < 4096u && new_wnd >= 16384u))) {
                                    if (table[id].is_v6 && dev.ip6_gw_ready) {
                                        dev.send_tcp6_segment(ring, dev.ip6_gw_mac, table[id].dst_ip6,
                                                              table[id].src_port, table[id].dst_port,
                                                              table[id].seq, table[id].ack, 0x10, nullptr, 0,
                                                              new_wnd);
                                    } else if (!table[id].is_v6 && gw_ready) {
                                        dev.send_tcp_segment(ring, saved_gw_mac, table[id].dst_ip,
                                                             table[id].src_port, table[id].dst_port,
                                                             table[id].seq, table[id].ack, 0x10, nullptr, 0,
                                                             new_wnd);
                                    }
                                }
                            }
                            if (rlen < msg.len) dst[msg.shm_offset + rlen] = '\0';
                            if (rlen > 0) {
                                reply_status = static_cast<int32_t>(rlen);
                            } else if (table[id].state == ConnState::kClosed || table[id].state == ConnState::kFree) {
                                reply_status = abi::kErrReset;
                            } else {
                                reply_status = abi::kErrAgain;
                            }
                            kind = 99; // Already copied directly into dst SHM and set reply_status
                        } else if (kind == 4) { // listen -> accepted conn id (FIFO backlog)
                            if (table[id].accept_head != table[id].accept_tail) {
                                const int32_t acc = table[id].accept_q[table[id].accept_head];
                                table[id].accept_head = static_cast<uint8_t>((table[id].accept_head + 1u) & 3u);
                                rlen = usr::append_uint(rbuf, 0, static_cast<uint32_t>(acc));
                                rbuf[rlen] = '\0';
                            } else {
                                rbuf[0] = '\0';
                            }
                        }
                    }
                    if (kind != 99) {
                        size_t n = (rlen < msg.len) ? rlen : msg.len;
                        for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = rbuf[i];
                        if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                        rlen = n;
                        if (kind == 3) {
                            if (rlen > 0) {
                                reply_status = static_cast<int32_t>(rlen);
                            } else if (id < g_max_conns &&
                                       (table[id].state == ConnState::kClosed || table[id].state == ConnState::kFree)) {
                                reply_status = abi::kErrReset;
                            } else {
                                reply_status = abi::kErrAgain;
                            }
                        } else {
                            reply_status = static_cast<int32_t>(rlen);
                        }
                    }
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kClose)) {
                    const uint32_t id = (msg.fid >> 8) & 0xFFu;
                    uint32_t kind = msg.fid & 0xFu;
                    if (id < g_max_conns && (kind == 1 || (kind == 3 && table[id].state == ConnState::kClosed))) {
                        if (!is_udp && table[id].wire_tcp && ok && table[id].state == ConnState::kEstablished) {
                            if (table[id].is_v6) {
                                if (dev.ip6_gw_ready) {
                                    dev.send_tcp6_segment(ring, dev.ip6_gw_mac, table[id].dst_ip6,
                                                          table[id].src_port, table[id].dst_port,
                                                          table[id].seq, table[id].ack, 0x11, nullptr, 0);
                                }
                            } else if (gw_ready) {
                                dev.send_tcp_segment(ring, saved_gw_mac, table[id].dst_ip,
                                                     table[id].src_port, table[id].dst_port,
                                                     table[id].seq, table[id].ack, 0x11, nullptr, 0);
                            }
                        }
                        table[id].state = ConnState::kFree;
                        table[id].wire_tcp = false;
                        table[id].is_v6 = false;
                        table[id].rx_len = 0;
                        table[id].peer_id = -1;
                    }
                }

                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id,
                                                   0, 0, static_cast<uint32_t>(reply_status), 105));
                continue;
            }

            if (ep == ep_tftp) {
                int32_t rstat = abi::kErrNoEnt;
                if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                    if (!tftp_buf) {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
                        const uintptr_t tva = 0x0000001004000000ULL;
                        constexpr size_t kTftpCandidates[] = {4u * 1024u * 1024u, 1024u * 1024u, 256u * 1024u, 64u * 1024u};
#else
                        const uintptr_t tva = 0x10E00000U;
                        constexpr size_t kTftpCandidates[] = {1024u * 1024u, 256u * 1024u, 64u * 1024u};
#endif
                        for (size_t cap : kTftpCandidates) {
                            abi::Sqe msq = usr::make_sqe(abi::OpCode::kMap, 0, tva,
                                                         static_cast<uint32_t>(cap),
                                                         abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 114);
                            if (usr::ring_call(ring, msq) == 0) {
                                tftp_buf = reinterpret_cast<uint8_t*>(tva);
                                g_tftp_cap = cap;
                                break;
                            }
                        }
                    }
                    size_t avail = 0;
                    const char* fsrc = resolve_msg_src(ring, msg, &avail);
                    char fname[64]{};
                    size_t fl = (avail < sizeof(fname) - 1) ? avail : (sizeof(fname) - 1);
                    if (fsrc) {
                        for (size_t i = 0; i < fl; ++i) fname[i] = fsrc[i];
                    } else {
                        fl = 0;
                    }
                    while (fl > 0 && (fname[fl - 1] == '\n' || fname[fl - 1] == '\r' || fname[fl - 1] == ' ')) --fl;
                    fname[fl] = '\0';
                    tftp_len = 0;
                    if (tftp_buf && g_tftp_cap > 0 && ok && gw_ready && dev.tftp_get(ring, saved_gw_mac, fname, tftp_buf, g_tftp_cap, &tftp_len)) {
                        rstat = static_cast<int32_t>(tftp_len);
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
                    const size_t off = msg.file_offset;
                    char* dst = (msg.shm_id != 0)
                                    ? map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len)
                                    : nullptr;
                    if (!dst) {
                        rstat = abi::kErrInval;
                    } else {
                        size_t n = 0;
                        if (tftp_buf && off < tftp_len) {
                            n = tftp_len - off;
                            if (n > msg.len) n = msg.len;
                            for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = static_cast<char>(tftp_buf[off + i]);
                            if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                        }
                        rstat = static_cast<int32_t>(n);
                    }
                }
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id, 0, 0,
                                                   static_cast<uint32_t>(rstat), 105));
                continue;
            }
            if (ep == ep_ping && msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                size_t avail = 0;
                const char* in_src = resolve_msg_src(ring, msg, &avail);
                char ip_in[32]{};
                size_t ilen = avail < sizeof(ip_in) - 1 ? avail : sizeof(ip_in) - 1;
                if (in_src) {
                    for (size_t i = 0; i < ilen; ++i) ip_in[i] = in_src[i];
                } else {
                    ilen = 0;
                }
                while (ilen > 0 && (ip_in[ilen - 1] == '\n' || ip_in[ilen - 1] == '\r' || ip_in[ilen - 1] == ' ')) {
                    --ilen;
                }
                ip_in[ilen] = '\0';
                uint8_t target_ip[4]{};
                const bool gateway = sub_eq(ip_in, ilen, "gateway");
                if (ok && gw_ready && (gateway || parse_ipv4_str(ip_in, ilen, target_ip))) {
                    if (gateway) {
                        for (size_t k = 0; k < 4; ++k) target_ip[k] = dev.gw_ip[k];
                    }
                    uint8_t target_mac[6]{};
                    bool same_subnet = true;
                    for (size_t k = 0; k < 4; ++k) {
                        if ((target_ip[k] & dev.subnet[k]) != (dev.my_ip[k] & dev.subnet[k])) {
                            same_subnet = false;
                        }
                    }
                    bool have_mac = false;
                    if (same_subnet) {
                        have_mac = dev.resolve_arp(ring, target_ip, target_mac);
                    } else {
                        for (size_t k = 0; k < 6; ++k) target_mac[k] = saved_gw_mac[k];
                        have_mac = true;
                    }
                    static uint16_t s_ping_seq = 1u;
                    ++s_ping_seq;
                    if (!have_mac) {
                        size_t ppos = append_ip(ping_str, 0, target_ip);
                        ppos = usr::append_str(ping_str, ppos, " no_arp");
                        ping_str[ppos] = '\0';
                    } else if (dev.ping_host(ring, target_ip, target_mac, s_ping_seq)) {
                        size_t ppos = append_ip(ping_str, 0, target_ip);
                        ppos = usr::append_str(ping_str, ppos, " icmp_echo_reply seq=");
                        ppos = usr::append_uint(ping_str, ppos, s_ping_seq);
                        ppos = usr::append_str(ping_str, ppos, " ok");
                        ping_str[ppos] = '\0';
                    } else {
                        size_t ppos = append_ip(ping_str, 0, target_ip);
                        ppos = usr::append_str(ping_str, ppos, " icmp_timeout");
                        ping_str[ppos] = '\0';
                    }
                } else {
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id, 0, 0,
                                                       static_cast<uint32_t>(abi::kErrInval), 105));
                    continue;
                }
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id, 0, 0,
                                                   static_cast<uint32_t>(msg.len), 105));
                continue;
            }
            if (ep == ep_dns && msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                size_t avail = 0;
                const char* qsrc = resolve_msg_src(ring, msg, &avail);
                char qhost[64]{};
                size_t ql = (avail < sizeof(qhost) - 1) ? avail : (sizeof(qhost) - 1);
                if (qsrc) {
                    for (size_t i = 0; i < ql; ++i) qhost[i] = qsrc[i];
                } else {
                    ql = 0;
                }
                while (ql > 0 && (qhost[ql - 1] == '\n' || qhost[ql - 1] == '\r' || qhost[ql - 1] == ' ')) --ql;
                qhost[ql] = '\0';
                const char* hn = qhost;
                bool want_v6 = false;
                if (ql > 9 && qhost[0] == 'r' && qhost[1] == 'e' && qhost[2] == 's' && qhost[3] == 'o' &&
                    qhost[4] == 'l' && qhost[5] == 'v' && qhost[6] == 'e' && qhost[7] == '6' && qhost[8] == ' ') {
                    hn = qhost + 9;
                    want_v6 = true;
                } else if (ql > 5 && qhost[0] == 'a' && qhost[1] == 'a' && qhost[2] == 'a' && qhost[3] == 'a' && qhost[4] == ' ') {
                    hn = qhost + 5;
                    want_v6 = true;
                } else if (ql > 8 && qhost[0] == 'r' && qhost[1] == 'e' && qhost[2] == 's' && qhost[3] == 'o' &&
                    qhost[4] == 'l' && qhost[5] == 'v' && qhost[6] == 'e' && qhost[7] == ' ') {
                    hn = qhost + 8;
                }
                auto h_eq = [](const char* a, const char* b) -> bool {
                    while (*a && *b) { if (*a++ != *b++) return false; }
                    return *a == '\0' && *b == '\0';
                };
                if (want_v6) {
                    if (h_eq(hn, "localhost")) {
                        size_t rp = usr::append_str(dns_res_str, 0, "::1\n");
                        dns_res_str[rp] = '\0';
                    } else if (h_eq(hn, "gateway")) {
                        size_t rp = usr::append_str(dns_res_str, 0, "fec0::2\n");
                        dns_res_str[rp] = '\0';
                    } else if (ok && gw_ready) {
                        uint8_t rcode = 0xFF;
                        bool has_aaaa = false;
                        uint8_t dummy4[4]{};
                        uint8_t aaaa_ip[16]{};
                        if (dev.query_dns_server(ring, saved_gw_mac, &rcode, &has_aaaa, dummy4, hn, 28u, aaaa_ip) && has_aaaa) {
                            size_t rp = append_ip6(dns_res_str, 0, aaaa_ip);
                            dns_res_str[rp++] = '\n';
                            dns_res_str[rp] = '\0';
                        } else {
                            size_t rp = usr::append_str(dns_res_str, 0, "::\n");
                            dns_res_str[rp] = '\0';
                        }
                    } else {
                        size_t rp = usr::append_str(dns_res_str, 0, "::1\n");
                        dns_res_str[rp] = '\0';
                    }
                } else if (h_eq(hn, "localhost")) {
                    size_t rp = usr::append_str(dns_res_str, 0, "127.0.0.1\n");
                    dns_res_str[rp] = '\0';
                } else if (h_eq(hn, "gateway")) {
                    size_t rp = usr::append_str(dns_res_str, 0, "10.0.2.2\n");
                    dns_res_str[rp] = '\0';
                } else if (ok && gw_ready) {
                    uint8_t rcode = 0xFF;
                    bool has_a = false;
                    uint8_t a_ip[4]{};
                    if (dev.query_dns_server(ring, saved_gw_mac, &rcode, &has_a, a_ip, hn) && has_a) {
                        size_t rp = 0;
                        for (size_t k = 0; k < 4; ++k) {
                            if (k > 0) dns_res_str[rp++] = '.';
                            rp = usr::append_uint(dns_res_str, rp, a_ip[k]);
                        }
                        dns_res_str[rp++] = '\n';
                        dns_res_str[rp] = '\0';
                    } else {
                        size_t rp = usr::append_str(dns_res_str, 0, "0.0.0.0\n");
                        dns_res_str[rp] = '\0';
                    }
                } else {
                    size_t rp = usr::append_str(dns_res_str, 0, "127.0.0.1\n");
                    dns_res_str[rp] = '\0';
                }
                dns_queried = true;
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id, 0, 0,
                                                   static_cast<uint32_t>(msg.len), 105));
                continue;
            }
            if (ep == ep_ntp && msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                size_t avail = 0;
                const char* nsrc = resolve_msg_src(ring, msg, &avail);
                uint8_t nip[4]{};
                if (ok && gw_ready && nsrc && parse_ipv4_str(nsrc, avail, nip)) {
                    uint64_t usecs = 0;
                    if (dev.sntp_query(ring, saved_gw_mac, nip, &usecs)) {
                        size_t p = usr::append_str(ntp_str, 0, "ntp=");
                        p = usr::append_uint(ntp_str, p, usecs);
                        p = usr::append_str(ntp_str, p, " synced\n");
                        ntp_str[p] = '\0';
                        const int32_t rfd = usr::p9_open(ring, "/proc/rtc", abi::kOpenWrite);
                        if (rfd >= 0) {
                            char sbuf[24]{};
                            size_t sp = usr::append_uint(sbuf, 0, usecs);
                            sbuf[sp++] = '\n';
                            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(rfd),
                                                               reinterpret_cast<uintptr_t>(sbuf),
                                                               static_cast<uint32_t>(sp), 0, 118));
                            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd),
                                                               0, 0, 0, 119));
                        }
                    } else {
                        size_t p = usr::append_str(ntp_str, 0, "ntp timeout\n");
                        ntp_str[p] = '\0';
                    }
                }
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id, 0, 0,
                                                   static_cast<uint32_t>(msg.len), 105));
                continue;
            }
            if (ep == ep_ping6 && msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                size_t avail = 0;
                const char* psrc = resolve_msg_src(ring, msg, &avail);
                char tgt[64]{};
                size_t tl = (avail < sizeof(tgt) - 1) ? avail : (sizeof(tgt) - 1);
                if (psrc) {
                    for (size_t i = 0; i < tl; ++i) tgt[i] = psrc[i];
                } else {
                    tl = 0;
                }
                while (tl > 0 && (tgt[tl - 1] == '\n' || tgt[tl - 1] == '\r' || tgt[tl - 1] == ' ')) --tl;
                uint8_t tip6[16]{};
                if (ok && parse_ip6(tgt, tl, tip6)) {
                    if (!dev.ip6_gw_ready) (void)dev.ndp_solicit_router(ring);
                    uint8_t tmac[6]{};
                    bool have_mac = false;
                    if (tip6[0] == 0xfe && tip6[1] == 0x80) {
                        have_mac = dev.ndp_resolve(ring, tip6, tmac);
                    } else if (dev.ip6_gw_ready) {
                        for (size_t i = 0; i < 6; ++i) tmac[i] = dev.ip6_gw_mac[i];
                        have_mac = true;
                    }
                    uint8_t ttl6 = 0;
                    if (have_mac && dev.ping6(ring, tip6, tmac, &ttl6)) {
                        size_t p = usr::append_str(ping6_str, 0, "pong6 ");
                        p = append_ip6(ping6_str, p, tip6);
                        p = usr::append_str(ping6_str, p, " seq=1 hop=");
                        p = usr::append_uint(ping6_str, p, ttl6);
                        ping6_str[p++] = '\n';
                        ping6_str[p] = '\0';
                    } else {
                        size_t p = usr::append_str(ping6_str, 0, "ping6 timeout\n");
                        ping6_str[p] = '\0';
                    }
                }
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id, 0, 0,
                                                   static_cast<uint32_t>(msg.len), 105));
                continue;
            }
            const bool is_dns_q = (ep == ep_dns && dns_queried);
            if (is_dns_q) dns_queried = false;
            const char* src = mac_str;
            if (ep == ep_arp) {
                src = arp_str;
            } else if (ep == ep_ping) {
                src = ping_str;
            } else if (ep == ep_tcp) {
                src = tcp_str;
            } else if (ep == ep_dns) {
                src = is_dns_q ? dns_res_str : dns_str;
            } else if (ep == ep_ip) {
                src = ip_str;
            } else if (ep == ep_dhcp) {
                src = dhcp_str;
            } else if (ep == ep_ip6) {
                if (ok && !dev.ip6_slaac_ok) (void)dev.ndp_solicit_router(ring);
                refresh_ip6_str();
                src = ip6_str;
            } else if (ep == ep_ntp) {
                src = ntp_str;
            } else if (ep == ep_ping6) {
                if (ok && dev.ip6_gw_ready) {
                    uint8_t ttl6 = 0;
                    if (dev.ping6(ring, dev.ip6_gw, dev.ip6_gw_mac, &ttl6)) {
                        size_t p = usr::append_str(ping6_str, 0, "pong6 ");
                        p = append_ip6(ping6_str, p, dev.ip6_gw);
                        p = usr::append_str(ping6_str, p, " seq=1 hop=");
                        p = usr::append_uint(ping6_str, p, ttl6);
                        ping6_str[p++] = '\n';
                        ping6_str[p] = '\0';
                    } else {
                        size_t p = usr::append_str(ping6_str, 0, "ping6 timeout\n");
                        ping6_str[p] = '\0';
                    }
                }
                src = ping6_str;
            } else {
                (void)ep_mac;
            }
            size_t n = usr::cstr_len(src);
            const bool shm_read = msg.shm_id != 0 && msg.op == static_cast<uint32_t>(abi::OpCode::kRead);
            if (shm_read && !is_dns_q) {
                const size_t off = (msg.file_offset < n) ? msg.file_offset : n;
                src += off;
                n -= off;
            }
            if (n > msg.len) n = msg.len;
            uint32_t rstat = static_cast<uint32_t>(abi::kErrOk);
            uintptr_t raddr = 0;
            uint32_t rlen = 0;
            if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
                if (msg.shm_id != 0) {
                    char* dst = map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len);
                    if (dst) {
                        for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = src[i];
                        if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                        rstat = static_cast<uint32_t>(n);
                    } else {
                        rstat = static_cast<uint32_t>(abi::kErrInval);
                    }
                } else if (is_dns_q) {
                    rstat = static_cast<uint32_t>(n);
                    raddr = reinterpret_cast<uintptr_t>(src);
                    rlen = static_cast<uint32_t>(n);
                } else {
                    rstat = static_cast<uint32_t>(abi::kErrInval);
                }
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id,
                                               raddr, rlen, rstat, 105));
        } else {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 199));
        }
    }
}
