// VirtIO-9P (9P2000.L) host filesystem client server
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "common/ring_client.h"
#include "abi/endian.h"
#include "abi/pci.h"

namespace {

using abi::rd_le16;
using abi::rd_le32;
using abi::rd_le64;
using abi::wr_le16;
using abi::wr_le32;
using abi::wr_le64;

inline void p9_mb() {
#if defined(__x86_64__) || defined(__i386__)
    asm volatile("mfence" ::: "memory");
#elif defined(__aarch64__)
    asm volatile("dsb sy" ::: "memory");
#elif defined(__riscv)
    asm volatile("fence rw, rw" ::: "memory");
#else
    asm volatile("" ::: "memory");
#endif
}

uintptr_t p9_dma_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000100000ULL;
#else
    return 0x10100000U;
#endif
}

uintptr_t client_shm_base_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000120000ULL;
#else
    return 0x10120000U;
#endif
}

constexpr size_t kMaxMappedShm = 64;
uintptr_t g_shm_va[kMaxMappedShm];

char* map_client_shm(abi::IoRing& ring, uint32_t shm_id, uint32_t off = 0, uint32_t len = 0) {
    if (shm_id == 0 || shm_id >= kMaxMappedShm) return nullptr;
    if (off > 4096u || len > 4096u - off) return nullptr;
    if (g_shm_va[shm_id] == 0) {
        const uintptr_t va = client_shm_base_va() + static_cast<uintptr_t>(shm_id) * usr::kShmStride;
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, shm_id, va, 4096, 0, 200)) != 0) {
            return nullptr;
        }
        g_shm_va[shm_id] = va;
    }
    return reinterpret_cast<char*>(g_shm_va[shm_id]);
}

constexpr uint16_t kVringDescFNext  = 1u;
constexpr uint16_t kVringDescFWrite = 2u;

struct [[gnu::packed]] VringDesc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct [[gnu::packed]] VringAvail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[16];
};

struct [[gnu::packed]] VringUsedElem {
    uint32_t id;
    uint32_t len;
};

struct [[gnu::packed]] VringUsed {
    uint16_t      flags;
    uint16_t      idx;
    VringUsedElem ring[16];
};

struct VirtioP9Dma {
    VringDesc  desc[16];    // 0x0000..0x00FF
    VringAvail avail;       // 0x0100..0x0123
    uint8_t    pad1[3804];  // align used to 0x1000
    VringUsed  used;        // 0x1000..0x1083
    uint8_t    pad2[3964];  // align req to 0x2000
    uint8_t    req[4096];   // 0x2000..0x2FFF
    uint8_t    resp[4096];  // 0x3000..0x3FFF
};
static_assert(sizeof(VirtioP9Dma) == 16384);

// 9P2000.L message types
constexpr uint8_t kP9Tlopen   = 12;
constexpr uint8_t kP9Tlcreate = 14;
constexpr uint8_t kP9Tgetattr = 24;
constexpr uint8_t kP9Treaddir = 40;
constexpr uint8_t kP9Tmkdir   = 72;
constexpr uint8_t kP9Trenameat= 74;
constexpr uint8_t kP9Tunlinkat= 76;
constexpr uint8_t kP9Tversion = 100;
constexpr uint8_t kP9Tattach  = 104;
constexpr uint8_t kP9Twalk    = 110;
constexpr uint8_t kP9Tread    = 116;
constexpr uint8_t kP9Twrite   = 118;
constexpr uint8_t kP9Tclunk   = 120;

constexpr uint32_t kP9RootFid = 1u;
constexpr uint32_t kP9TmpFid  = 2u;
constexpr uint32_t kP9TmpFid2 = 3u;
constexpr uint32_t kP9OpenFidBase = 16u;

inline uint8_t  r8(uintptr_t a)  { return *reinterpret_cast<volatile uint8_t*>(a); }
inline uint16_t r16(uintptr_t a) { return abi::le16_to_cpu(*reinterpret_cast<volatile uint16_t*>(a)); }
inline void w8(uintptr_t a, uint8_t v)   { *reinterpret_cast<volatile uint8_t*>(a) = v; p9_mb(); }
inline void w16(uintptr_t a, uint16_t v) { *reinterpret_cast<volatile uint16_t*>(a) = abi::cpu_to_le16(v); p9_mb(); }
inline void w32(uintptr_t a, uint32_t v) { *reinterpret_cast<volatile uint32_t*>(a) = abi::cpu_to_le32(v); p9_mb(); }

bool parse_hex_u32(const char* s, size_t* pos, uint32_t* out) {
    uint32_t v = 0;
    size_t p = *pos;
    if (s[p] == '0' && (s[p + 1] == 'x' || s[p + 1] == 'X')) p += 2;
    size_t start = p;
    while (true) {
        const char c = s[p];
        if (c >= '0' && c <= '9') v = (v << 4) | static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v = (v << 4) | static_cast<uint32_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = (v << 4) | static_cast<uint32_t>(c - 'A' + 10);
        else break;
        ++p;
    }
    if (p == start) return false;
    *pos = p;
    *out = v;
    return true;
}

struct VirtioP9Dev {
    abi::IoRing* ring;
    uintptr_t    cfg;
    uintptr_t    notify;
    VirtioP9Dma* dma;
    uint64_t     dma_pa;
    uint16_t     qsz;
    uint16_t     last_used;
    uint16_t     next_tag;
    bool         ready;

    bool rpc(uint8_t type, uint32_t req_len, uint8_t* out_type, uint32_t* out_len) {
        if (!ready || req_len < 7u || req_len > sizeof(dma->req)) return false;
        wr_le32(dma->req + 0, req_len);
        dma->req[4] = type;
        const uint16_t tag = (type == kP9Tversion) ? 0xFFFFu : next_tag++;
        wr_le16(dma->req + 5, tag);

        auto& d0 = dma->desc[0];
        auto& d1 = dma->desc[1];
        d0.addr  = abi::cpu_to_le64(dma_pa + 0x2000ULL);
        d0.len   = abi::cpu_to_le32(req_len);
        d0.flags = abi::cpu_to_le16(kVringDescFNext);
        d0.next  = abi::cpu_to_le16(1u);

        d1.addr  = abi::cpu_to_le64(dma_pa + 0x3000ULL);
        d1.len   = abi::cpu_to_le32(sizeof(dma->resp));
        d1.flags = abi::cpu_to_le16(kVringDescFWrite);
        d1.next  = 0;

        const uint16_t aidx = abi::le16_to_cpu(dma->avail.idx);
        dma->avail.ring[aidx % qsz] = 0;
        p9_mb();
        dma->avail.idx = abi::cpu_to_le16(static_cast<uint16_t>(aidx + 1u));
        p9_mb();
        w16(notify, 0u);

        bool done = false;
        for (uint32_t spins = 0; spins < 500000u; ++spins) {
            p9_mb();
            if (abi::le16_to_cpu(*reinterpret_cast<volatile uint16_t*>(&dma->used.idx)) != last_used) {
                last_used = static_cast<uint16_t>(last_used + 1u);
                done = true;
                break;
            }
            if ((spins & 0x3FFu) == 0x3FFu) {
                usr::ring_call(*ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 290));
            }
        }
        if (!done) return false;
        p9_mb();
        const uint32_t rlen = rd_le32(dma->resp + 0);
        const uint8_t  rty  = dma->resp[4];
        if (rlen < 7u || rlen > sizeof(dma->resp)) return false;
        *out_type = rty;
        *out_len  = rlen;
        return (rty == static_cast<uint8_t>(type + 1u));
    }

    bool p9_clunk(uint32_t fid) {
        wr_le32(dma->req + 7, fid);
        uint8_t rt = 0; uint32_t rl = 0;
        return rpc(kP9Tclunk, 11u, &rt, &rl);
    }

    bool p9_walk(uint32_t base_fid, uint32_t new_fid, const char* rel, size_t rlen) {
        while (rlen > 0 && rel[0] == '/') { ++rel; --rlen; }
        while (rlen > 0 && rel[rlen - 1] == '/') --rlen;
        const char* segs[16];
        size_t slens[16];
        uint16_t nsegs = 0;
        if (!(rlen == 0 || (rlen == 1 && rel[0] == '.'))) {
            size_t p = 0;
            while (p < rlen && nsegs < 16) {
                while (p < rlen && rel[p] == '/') ++p;
                if (p >= rlen) break;
                size_t s = p;
                while (p < rlen && rel[p] != '/') ++p;
                segs[nsegs] = rel + s;
                slens[nsegs] = p - s;
                ++nsegs;
            }
        }
        wr_le32(dma->req + 7, base_fid);
        wr_le32(dma->req + 11, new_fid);
        wr_le16(dma->req + 15, nsegs);
        uint32_t off = 17u;
        for (uint16_t i = 0; i < nsegs; ++i) {
            if (off + 2u + slens[i] > sizeof(dma->req)) return false;
            wr_le16(dma->req + off, static_cast<uint16_t>(slens[i]));
            off += 2u;
            for (size_t k = 0; k < slens[i]; ++k) dma->req[off++] = static_cast<uint8_t>(segs[i][k]);
        }
        uint8_t rt = 0; uint32_t rl = 0;
        if (!rpc(kP9Twalk, off, &rt, &rl)) return false;
        const uint16_t nwqid = rd_le16(dma->resp + 7);
        if (nwqid != nsegs) {
            return false;
        }
        return true;
    }

    bool p9_getattr(uint32_t fid, uint32_t* mode_out, uint64_t* size_out, uint64_t* blocks_out) {
        wr_le32(dma->req + 7, fid);
        wr_le64(dma->req + 11, 0x3FFULL); // basic mask
        uint8_t rt = 0; uint32_t rl = 0;
        if (!rpc(kP9Tgetattr, 19u, &rt, &rl) || rl < 7u + 8u + 13u + 4u + 4u + 4u + 8u + 8u + 8u + 8u + 8u) {
            return false;
        }
        // Rgetattr layout after 7B header:
        // valid[8] (7), qid[13] (15), mode[4] (28), uid[4] (32), gid[4] (36),
        // nlink[8] (40), rdev[8] (48), size[8] (56), blksize[8] (64), blocks[8] (72)
        if (mode_out)   *mode_out   = rd_le32(dma->resp + 28);
        if (size_out)   *size_out   = rd_le64(dma->resp + 56);
        if (blocks_out) *blocks_out = rd_le64(dma->resp + 72);
        return true;
    }

    bool p9_lopen(uint32_t fid, uint32_t flags) {
        wr_le32(dma->req + 7, fid);
        wr_le32(dma->req + 11, flags);
        uint8_t rt = 0; uint32_t rl = 0;
        return rpc(kP9Tlopen, 15u, &rt, &rl);
    }

    bool p9_lcreate(uint32_t dir_fid, const char* name, size_t nlen, uint32_t flags, uint32_t mode) {
        if (11u + 2u + nlen + 12u > sizeof(dma->req)) return false;
        wr_le32(dma->req + 7, dir_fid);
        wr_le16(dma->req + 11, static_cast<uint16_t>(nlen));
        uint32_t off = 13u;
        for (size_t k = 0; k < nlen; ++k) dma->req[off++] = static_cast<uint8_t>(name[k]);
        wr_le32(dma->req + off, flags); off += 4u;
        wr_le32(dma->req + off, mode);  off += 4u;
        wr_le32(dma->req + off, 0u);    off += 4u; // gid
        uint8_t rt = 0; uint32_t rl = 0;
        return rpc(kP9Tlcreate, off, &rt, &rl);
    }

    bool p9_mkdir(uint32_t dir_fid, const char* name, size_t nlen, uint32_t mode) {
        if (11u + 2u + nlen + 8u > sizeof(dma->req)) return false;
        wr_le32(dma->req + 7, dir_fid);
        wr_le16(dma->req + 11, static_cast<uint16_t>(nlen));
        uint32_t off = 13u;
        for (size_t k = 0; k < nlen; ++k) dma->req[off++] = static_cast<uint8_t>(name[k]);
        wr_le32(dma->req + off, mode); off += 4u;
        wr_le32(dma->req + off, 0u);   off += 4u; // gid
        uint8_t rt = 0; uint32_t rl = 0;
        return rpc(kP9Tmkdir, off, &rt, &rl);
    }

    bool p9_unlinkat(uint32_t dir_fid, const char* name, size_t nlen, uint32_t flags) {
        if (11u + 2u + nlen + 4u > sizeof(dma->req)) return false;
        wr_le32(dma->req + 7, dir_fid);
        wr_le16(dma->req + 11, static_cast<uint16_t>(nlen));
        uint32_t off = 13u;
        for (size_t k = 0; k < nlen; ++k) dma->req[off++] = static_cast<uint8_t>(name[k]);
        wr_le32(dma->req + off, flags); off += 4u;
        uint8_t rt = 0; uint32_t rl = 0;
        return rpc(kP9Tunlinkat, off, &rt, &rl);
    }

    bool p9_renameat(uint32_t odf, const char* on, size_t ol, uint32_t ndf, const char* nn, size_t nl) {
        if (7u + 4u + 2u + ol + 4u + 2u + nl > sizeof(dma->req)) return false;
        uint32_t off = 7u;
        wr_le32(dma->req + off, odf); off += 4u;
        wr_le16(dma->req + off, static_cast<uint16_t>(ol)); off += 2u;
        for (size_t k = 0; k < ol; ++k) dma->req[off++] = static_cast<uint8_t>(on[k]);
        wr_le32(dma->req + off, ndf); off += 4u;
        wr_le16(dma->req + off, static_cast<uint16_t>(nl)); off += 2u;
        for (size_t k = 0; k < nl; ++k) dma->req[off++] = static_cast<uint8_t>(nn[k]);
        uint8_t rt = 0; uint32_t rl = 0;
        return rpc(kP9Trenameat, off, &rt, &rl);
    }

    int32_t p9_read(uint32_t fid, uint64_t foff, uint32_t count, char* dst) {
        if (count > 3800u) count = 3800u;
        wr_le32(dma->req + 7, fid);
        wr_le64(dma->req + 11, foff);
        wr_le32(dma->req + 19, count);
        uint8_t rt = 0; uint32_t rl = 0;
        if (!rpc(kP9Tread, 23u, &rt, &rl) || rl < 11u) return abi::kErrInval;
        uint32_t got = rd_le32(dma->resp + 7);
        if (got > rl - 11u) got = rl - 11u;
        if (got > count) got = count;
        if (dst) {
            for (uint32_t i = 0; i < got; ++i) dst[i] = static_cast<char>(dma->resp[11u + i]);
        }
        return static_cast<int32_t>(got);
    }

    int32_t p9_write(uint32_t fid, uint64_t foff, uint32_t count, const char* src) {
        if (count > 3800u) count = 3800u;
        wr_le32(dma->req + 7, fid);
        wr_le64(dma->req + 11, foff);
        wr_le32(dma->req + 19, count);
        for (uint32_t i = 0; i < count; ++i) dma->req[23u + i] = static_cast<uint8_t>(src[i]);
        uint8_t rt = 0; uint32_t rl = 0;
        if (!rpc(kP9Twrite, 23u + count, &rt, &rl) || rl < 11u) return abi::kErrInval;
        return static_cast<int32_t>(rd_le32(dma->resp + 7));
    }

    size_t p9_readdir_list(uint32_t fid, char* out, size_t cap) {
        size_t pos = 0;
        uint64_t cookie = 0;
        for (int iter = 0; iter < 8; ++iter) {
            wr_le32(dma->req + 7, fid);
            wr_le64(dma->req + 11, cookie);
            wr_le32(dma->req + 19, 3800u);
            uint8_t rt = 0; uint32_t rl = 0;
            if (!rpc(kP9Treaddir, 23u, &rt, &rl) || rl < 11u) break;
            const uint32_t dlen = rd_le32(dma->resp + 7);
            if (dlen == 0) break;
            uint32_t off = 11u;
            const uint32_t end = (11u + dlen <= rl) ? (11u + dlen) : rl;
            while (off + 24u <= end) {
                const uint64_t next_off = rd_le64(dma->resp + off + 13);
                const uint8_t  dtype    = dma->resp[off + 21];
                const uint16_t nlen     = rd_le16(dma->resp + off + 22);
                if (off + 24u + nlen > end) break;
                const char* nm = reinterpret_cast<const char*>(dma->resp + off + 24u);
                const bool is_dot = (nlen == 1 && nm[0] == '.') || (nlen == 2 && nm[0] == '.' && nm[1] == '.');
                if (!is_dot) {
                    if (pos > 0 && pos + 1 < cap) out[pos++] = ' ';
                    for (uint16_t k = 0; k < nlen && pos + 2 < cap; ++k) out[pos++] = nm[k];
                    if (dtype == 4u && pos + 1 < cap) out[pos++] = '/';
                }
                cookie = next_off;
                off += 24u + nlen;
            }
        }
        return pos;
    }

    bool probe_and_init(abi::IoRing& r) {
        ring = &r;
        const int32_t pfd = usr::p9_open(r, "/dev/pci", abi::kOpenRead);
        if (pfd < 0) return false;
        char pbuf[2048]{};
        const int32_t plen = usr::p9_read(r, pfd, pbuf, sizeof(pbuf) - 1);
        usr::ring_call(r, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(pfd), 0, 0, 0, 201));
        if (plen <= 0) return false;
        pbuf[plen] = '\0';

        // Parse /dev/pci lines: "00:04.0 1af4:1009 ..."
        uint32_t found_bdf = 0xFFFFFFFFu;
        size_t i = 0;
        while (i < static_cast<size_t>(plen)) {
            const size_t line_start = i;
            while (i < static_cast<size_t>(plen) && pbuf[i] != '\n') ++i;
            size_t p = line_start;
            uint32_t bus = 0, slot = 0, func = 0, vend = 0, dev = 0;
            if (parse_hex_u32(pbuf, &p, &bus) && pbuf[p] == ':' && (++p, parse_hex_u32(pbuf, &p, &slot)) &&
                pbuf[p] == '.' && (++p, parse_hex_u32(pbuf, &p, &func))) {
                while (p < i && pbuf[p] == ' ') ++p;
                if (parse_hex_u32(pbuf, &p, &vend) && pbuf[p] == ':' && (++p, parse_hex_u32(pbuf, &p, &dev))) {
                    if (vend == abi::kPciVendVirtio && (dev == 0x1009u || dev == 0x1049u)) {
                        found_bdf = ((bus & 0xFFu) << 8) | ((slot & 0x1Fu) << 3) | (func & 7u);
                        break;
                    }
                }
            }
            if (i < static_cast<size_t>(plen)) ++i;
        }
        if (found_bdf == 0xFFFFFFFFu) return false;

        abi::PciDevInfo pinfo{};
        abi::Sqe dm = usr::make_sqe(abi::OpCode::kDevMap, 0,
                                    reinterpret_cast<uintptr_t>(&pinfo),
                                    sizeof(pinfo), 3u, 202);
        dm.aux[0] = found_bdf;
        if (usr::ring_call(r, dm) != 0 || pinfo.present == 0 || !pinfo.virtio.valid || pinfo.mmio_va == 0) return false;

        uint64_t pa = 0;
        abi::Sqe da = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, p9_dma_va(), sizeof(VirtioP9Dma), 0, 203);
        da.aux[0] = reinterpret_cast<uintptr_t>(&pa);
        if (usr::ring_call(r, da) != 0 || pa == 0) return false;

        dma = reinterpret_cast<VirtioP9Dma*>(p9_dma_va());
        dma_pa = pa;
        auto* raw = reinterpret_cast<uint8_t*>(p9_dma_va());
        for (size_t k = 0; k < sizeof(VirtioP9Dma); ++k) raw[k] = 0;

        const uintptr_t bar_va = static_cast<uintptr_t>(pinfo.mmio_va);
        cfg = bar_va + pinfo.virtio.common_off;

        w8(cfg + 0x14, 0u);
        w8(cfg + 0x14, 1u | 2u);
        w32(cfg + 0x08, 0u); w32(cfg + 0x0C, 0u);
        w32(cfg + 0x08, 1u); w32(cfg + 0x0C, 1u); // VIRTIO_F_VERSION_1
        w8(cfg + 0x14, 1u | 2u | 8u);
        if ((r8(cfg + 0x14) & 8u) == 0u) return false;

        w16(cfg + 0x16, 0u); // queue 0
        const uint16_t max_q = r16(cfg + 0x18);
        if (max_q < 4u) return false;
        qsz = (max_q < 16u) ? max_q : 16u;
        w16(cfg + 0x18, qsz);
        const uint16_t noff = r16(cfg + 0x1E);
        notify = bar_va + pinfo.virtio.notify_off + static_cast<uintptr_t>(noff) * pinfo.virtio.notify_mult;

        const uint64_t desc_pa  = pa;
        const uint64_t avail_pa = pa + 0x0100ULL;
        const uint64_t used_pa  = pa + 0x1000ULL;
        w32(cfg + 0x20, static_cast<uint32_t>(desc_pa));
        w32(cfg + 0x24, static_cast<uint32_t>(desc_pa >> 32));
        w32(cfg + 0x28, static_cast<uint32_t>(avail_pa));
        w32(cfg + 0x2C, static_cast<uint32_t>(avail_pa >> 32));
        w32(cfg + 0x30, static_cast<uint32_t>(used_pa));
        w32(cfg + 0x34, static_cast<uint32_t>(used_pa >> 32));
        w16(cfg + 0x1C, 1u);
        w8(cfg + 0x14, 1u | 2u | 8u | 4u);

        last_used = 0;
        next_tag = 1;
        ready = true;

        // Tversion("9P2000.L", msize=4096)
        wr_le32(dma->req + 7, 4096u);
        static constexpr char kVer[] = "9P2000.L";
        wr_le16(dma->req + 11, sizeof(kVer) - 1);
        for (size_t k = 0; k < sizeof(kVer) - 1; ++k) dma->req[13 + k] = static_cast<uint8_t>(kVer[k]);
        uint8_t rt = 0; uint32_t rl = 0;
        if (!rpc(kP9Tversion, 13u + sizeof(kVer) - 1, &rt, &rl)) { ready = false; return false; }

        // Tattach(fid=1, afid=NOFID, uname="root", aname="", n_uname=0)
        wr_le32(dma->req + 7, kP9RootFid);
        wr_le32(dma->req + 11, 0xFFFFFFFFu);
        static constexpr char kUser[] = "root";
        wr_le16(dma->req + 15, sizeof(kUser) - 1);
        for (size_t k = 0; k < sizeof(kUser) - 1; ++k) dma->req[17 + k] = static_cast<uint8_t>(kUser[k]);
        const uint32_t off = 17u + sizeof(kUser) - 1;
        wr_le16(dma->req + off, 0u); // aname=""
        wr_le32(dma->req + off + 2u, 0u); // n_uname=0
        if (!rpc(kP9Tattach, off + 6u, &rt, &rl)) { ready = false; return false; }

        return true;
    }
};

bool split_parent(const char* rel, size_t rlen, const char** parent, size_t* plen,
                  const char** leaf, size_t* llen) {
    while (rlen > 0 && rel[0] == '/') { ++rel; --rlen; }
    while (rlen > 0 && rel[rlen - 1] == '/') --rlen;
    if (rlen == 0) return false;
    size_t slash = rlen;
    for (size_t i = 0; i < rlen; ++i) if (rel[i] == '/') slash = i;
    if (slash == rlen) {
        *parent = ".";
        *plen = 1;
        *leaf = rel;
        *llen = rlen;
        return true;
    }
    *parent = rel;
    *plen = slash;
    *leaf = rel + slash + 1;
    *llen = rlen - slash - 1;
    return *llen > 0;
}

struct OpenFid {
    bool used;
    bool is_dir;
    uint32_t p9_fid;
};

struct ClientChain {
    bool active;
    uint32_t client_id;
    uint32_t fid;
    int32_t err;
};

constexpr size_t kMaxFids = 16;
constexpr size_t kMaxChains = 16;
OpenFid g_fids[kMaxFids];
ClientChain g_chains[kMaxChains];

ClientChain* get_client_chain(uint32_t client_id, bool create) {
    ClientChain* free_slot = nullptr;
    for (size_t i = 0; i < kMaxChains; ++i) {
        if (g_chains[i].active && g_chains[i].client_id == client_id) return &g_chains[i];
        if (!g_chains[i].active && !free_slot) free_slot = &g_chains[i];
    }
    if (create && free_slot) {
        free_slot->active = true;
        free_slot->client_id = client_id;
        free_slot->fid = 0;
        free_slot->err = 0;
        return free_slot;
    }
    return nullptr;
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    static VirtioP9Dev dev{};
    dev.probe_and_init(ring);

    static constexpr char kHostRoot[] = "/host";
    const int32_t ep_root = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kHostRoot),
                                                               sizeof(kHostRoot) - 1, 3, 103));

    abi::IpcMsg msg;
    for (;;) {
        const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcRecv,
                                                             static_cast<uint32_t>(ep_root),
                                                             reinterpret_cast<uintptr_t>(&msg),
                                                             sizeof(msg), 0, 104));
        if (r <= 0) continue;

        int32_t reply_status = abi::kErrOk;
        const uint32_t op = msg.op;
        const bool is_linked = (msg.reserved & abi::kIpcFlagLink) != 0;
        const bool use_last_fid = (msg.reserved & abi::kIpcFlagLastFid) != 0;
        ClientChain* ch = (is_linked || use_last_fid) ? get_client_chain(msg.client_id, true) : nullptr;
        if (use_last_fid) msg.fid = ch ? ch->fid : 0u;

        if (!dev.ready) {
            reply_status = abi::kErrNoEnt;
        } else if (ch && ch->err < 0) {
            if (op == static_cast<uint32_t>(abi::OpCode::kClose) && use_last_fid &&
                ch->fid > 0 && ch->fid <= kMaxFids) {
                dev.p9_clunk(g_fids[ch->fid - 1].p9_fid);
                g_fids[ch->fid - 1].used = false;
                ch->fid = 0;
            }
            reply_status = ch->err;
        } else if (op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
            const size_t rlen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            int32_t slot = -1;
            for (size_t i = 0; i < kMaxFids; ++i) {
                if (!g_fids[i].used) { slot = static_cast<int32_t>(i); break; }
            }
            if (slot < 0) {
                reply_status = abi::kErrNoMem;
            } else {
                const uint32_t pfid = kP9OpenFidBase + static_cast<uint32_t>(slot);
                uint32_t p9_flags = 0u;
                if ((msg.file_offset & abi::kOpenRead) && (msg.file_offset & abi::kOpenWrite)) p9_flags = 2u;
                else if (msg.file_offset & abi::kOpenWrite) p9_flags = 1u;
                if (msg.file_offset & abi::kOpenTrunc) p9_flags |= 0x200u;

                bool opened = false;
                bool is_dir = false;
                if (dev.p9_walk(kP9RootFid, pfid, msg.data, rlen)) {
                    uint32_t mode = 0;
                    dev.p9_getattr(pfid, &mode, nullptr, nullptr);
                    is_dir = ((mode & 0xF000u) == 0x4000u);
                    if (dev.p9_lopen(pfid, is_dir ? 0u : p9_flags)) {
                        opened = true;
                    } else {
                        dev.p9_clunk(pfid);
                    }
                } else if (msg.file_offset & abi::kOpenCreate) {
                    const char* par = nullptr; const char* leaf = nullptr;
                    size_t plen = 0, llen = 0;
                    if (split_parent(msg.data, rlen, &par, &plen, &leaf, &llen) &&
                        dev.p9_walk(kP9RootFid, pfid, par, plen)) {
                        if (dev.p9_lcreate(pfid, leaf, llen, p9_flags, 0644u)) {
                            opened = true;
                        } else {
                            dev.p9_clunk(pfid);
                        }
                    }
                }
                if (!opened) {
                    reply_status = abi::kErrNoEnt;
                } else {
                    g_fids[slot].used = true;
                    g_fids[slot].is_dir = is_dir;
                    g_fids[slot].p9_fid = pfid;
                    reply_status = slot + 1;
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
                        char lbuf[512]{};
                        const size_t lpos = dev.p9_readdir_list(f.p9_fid, lbuf, sizeof(lbuf));
                        const size_t n = (lpos < msg.len) ? lpos : msg.len;
                        if (dst) {
                            for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = lbuf[i];
                            if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                        }
                        reply_status = static_cast<int32_t>(n);
                    } else {
                        const int32_t n = dev.p9_read(f.p9_fid, msg.file_offset, msg.len,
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
            if (fid == 0 || fid > kMaxFids || !g_fids[fid - 1].used) {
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
                reply_status = dev.p9_write(g_fids[fid - 1].p9_fid, msg.file_offset,
                                            static_cast<uint32_t>(wlen), src);
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kClose)) {
            const uint32_t fid = msg.fid;
            if (fid > 0 && fid <= kMaxFids && g_fids[fid - 1].used) {
                dev.p9_clunk(g_fids[fid - 1].p9_fid);
                g_fids[fid - 1].used = false;
            }
            if (use_last_fid && ch) ch->fid = 0;
        } else if (op == static_cast<uint32_t>(abi::OpCode::kMkdir)) {
            const size_t mlen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            const char* par = nullptr; const char* leaf = nullptr;
            size_t plen = 0, llen = 0;
            if (!split_parent(msg.data, mlen, &par, &plen, &leaf, &llen) ||
                !dev.p9_walk(kP9RootFid, kP9TmpFid, par, plen)) {
                reply_status = abi::kErrNoEnt;
            } else {
                if (!dev.p9_mkdir(kP9TmpFid, leaf, llen, 0755u)) reply_status = abi::kErrInval;
                dev.p9_clunk(kP9TmpFid);
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kUnlink)) {
            const size_t ulen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            const char* par = nullptr; const char* leaf = nullptr;
            size_t plen = 0, llen = 0;
            if (!split_parent(msg.data, ulen, &par, &plen, &leaf, &llen) ||
                !dev.p9_walk(kP9RootFid, kP9TmpFid, par, plen)) {
                reply_status = abi::kErrNoEnt;
            } else {
                if (!dev.p9_unlinkat(kP9TmpFid, leaf, llen, 0u)) {
                    if (!dev.p9_unlinkat(kP9TmpFid, leaf, llen, 0x200u)) reply_status = abi::kErrInval;
                }
                dev.p9_clunk(kP9TmpFid);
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
                if (!split_parent(src, slen, &sp, &spl, &sl, &sll) ||
                    !split_parent(dst, dlen, &dp, &dpl, &dl, &dll) ||
                    !dev.p9_walk(kP9RootFid, kP9TmpFid, sp, spl)) {
                    reply_status = abi::kErrNoEnt;
                } else {
                    if (!dev.p9_walk(kP9RootFid, kP9TmpFid2, dp, dpl)) {
                        reply_status = abi::kErrNoEnt;
                    } else {
                        if (!dev.p9_renameat(kP9TmpFid, sl, sll, kP9TmpFid2, dl, dll)) {
                            reply_status = abi::kErrInval;
                        }
                        dev.p9_clunk(kP9TmpFid2);
                    }
                    dev.p9_clunk(kP9TmpFid);
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kStat)) {
            const size_t stlen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            if (!dev.p9_walk(kP9RootFid, kP9TmpFid, msg.data, stlen)) {
                reply_status = abi::kErrNoEnt;
            } else {
                uint32_t mode = 0; uint64_t size = 0, blocks = 0;
                if (!dev.p9_getattr(kP9TmpFid, &mode, &size, &blocks)) {
                    reply_status = abi::kErrNoEnt;
                } else {
                    const uint32_t kind = ((mode & 0xF000u) == 0x4000u) ? 2u : 1u;
                    const uint32_t sz32 = (kind == 2u) ? 0u : static_cast<uint32_t>(size);
                    abi::StatInfo st{};
                    st.inode = 0;
                    st.kind = kind;
                    st.size = sz32;
                    st.blocks = static_cast<uint32_t>(blocks);
                    if (msg.shm_id != 0) {
                        char* dst = map_client_shm(ring, msg.shm_id, msg.shm_offset, sizeof(st));
                        if (dst) {
                            const auto* s = reinterpret_cast<const uint8_t*>(&st);
                            for (size_t i = 0; i < sizeof(st); ++i) dst[msg.shm_offset + i] = static_cast<char>(s[i]);
                        }
                    }
                    reply_status = static_cast<int32_t>((kind << 28) | (sz32 & 0x0FFFFFFFu));
                }
                dev.p9_clunk(kP9TmpFid);
            }
        } else {
            reply_status = abi::kErrNotImpl;
        }

    send_reply:
        if (ch && ch->err == 0 && is_linked) {
            if (op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
                if (reply_status >= 0) ch->fid = static_cast<uint32_t>(reply_status);
                else ch->err = reply_status;
            } else if (reply_status < 0) {
                ch->err = reply_status;
            }
        }
        if (ch && !is_linked) {
            ch->active = false;
            ch->fid = 0;
            ch->err = 0;
        }

        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id,
                                           0, 0, static_cast<uint32_t>(reply_status), 105));
    }
}
