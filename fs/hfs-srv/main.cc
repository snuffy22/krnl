// Apple HFS/HFS+ filesystem server
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/endian.h"
#include "abi/ring.h"
#include "common/ring_client.h"

// Read-only HFS+ / HFSX (Mac OS Extended) filesystem server mounted at /hfs.
// Parses big-endian HFS+ Volume Header ("H+"/"HX"), Catalog B-Tree Header & Leaf nodes,
// UTF-16BE filenames, folder/file records, and 8-extent data forks.
// Supports batched linked IPC (op_flags=3) and auto-probes /dev/blk0p1..p16 + /dev/blk0.

namespace {

constexpr size_t   kMaxMappedShm  = 128;
constexpr size_t   kMaxOpenFids   = 16;
constexpr size_t   kMaxClients    = 16;
constexpr uint32_t kHfsRootCnid   = 2u;

uintptr_t hfs_blk_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000100000ULL;
#else
    return 0x10100000U;
#endif
}

uintptr_t shm_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000120000ULL;
#else
    return 0x10120000U;
#endif
}

uintptr_t g_shm_va[kMaxMappedShm]{};

char* map_client_shm(abi::IoRing& ring, uint32_t shm_id) {
    if (shm_id == 0 || shm_id >= kMaxMappedShm) return nullptr;
    if (g_shm_va[shm_id] != 0) return reinterpret_cast<char*>(g_shm_va[shm_id]);
    const uintptr_t va = shm_va_base() + static_cast<uintptr_t>(shm_id) * usr::kShmStride;
    if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, shm_id, va, 4096u, 0, 200)) != 0) {
        return nullptr;
    }
    g_shm_va[shm_id] = va;
    return reinterpret_cast<char*>(va);
}

struct HfsExtent {
    uint32_t start_block;
    uint32_t block_count;
};

struct HfsState {
    int32_t   blk_fd = -1;
    uint32_t  blk_shm_id = 0;
    uint8_t*  blk_shm = nullptr;
    bool      mounted = false;
    uint32_t  block_size = 4096u;
    uint32_t  total_blocks = 0u;
    HfsExtent cat_extents[8]{};
    uint64_t  cat_size = 0u;
    uint32_t  cat_first_leaf = 0u;
    uint16_t  cat_node_size = 4096u;
};

HfsState g_hfs{};
uint8_t  g_node_buf[8192]; // Catalog B-Tree node buffer (up to 8 KiB)

bool blk_read_sectors(abi::IoRing& ring, uint32_t lba, uint32_t count, uint8_t* out) {
    if (g_hfs.blk_fd < 0 || !g_hfs.blk_shm) return false;
    uint32_t done = 0;
    while (done < count) {
        uint32_t chunk = count - done;
        if (chunk > 8u) chunk = 8u; // 4096 bytes per SHM read
        abi::Sqe sqe = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(g_hfs.blk_fd),
                                     0, chunk * 512u, 0, 120);
        sqe.flags = abi::kSqeFlagShm;
        sqe.offset = 0; // shm_offset
        sqe.aux[0] = g_hfs.blk_shm_id;
        sqe.aux[1] = static_cast<uint64_t>(lba + done) << 9; // byte offset
        int32_t r = abi::kErrAgain;
        while (r == abi::kErrAgain) r = usr::ring_call(ring, sqe);
        if (r < 0) return false;
        for (uint32_t i = 0; i < chunk * 512u; ++i) out[done * 512u + i] = g_hfs.blk_shm[i];
        done += chunk;
    }
    return true;
}

bool read_fork_bytes(abi::IoRing& ring, const HfsExtent extents[8], uint64_t fork_size,
                     uint64_t offset, uint8_t* out, size_t len, size_t* got_out) {
    *got_out = 0;
    if (offset >= fork_size || len == 0) return true;
    size_t want = len;
    if (want > fork_size - offset) want = static_cast<size_t>(fork_size - offset);
    const uint32_t bsz = g_hfs.block_size;
    const uint32_t blk_shift = static_cast<uint32_t>(__builtin_ctz(bsz));
    const uint32_t spb = bsz >> 9;
    size_t pos = 0;
    while (pos < want) {
        const uint64_t cur = offset + pos;
        const uint32_t log_blk = static_cast<uint32_t>(cur >> blk_shift);
        const uint32_t blk_off = static_cast<uint32_t>(cur & (bsz - 1u));
        // Map logical block through the 8 inline HFS+ extents.
        uint32_t acc = 0;
        uint32_t phys_blk = 0xFFFFFFFFu;
        for (int e = 0; e < 8; ++e) {
            if (extents[e].block_count == 0) break;
            if (log_blk < acc + extents[e].block_count) {
                phys_blk = extents[e].start_block + (log_blk - acc);
                break;
            }
            acc += extents[e].block_count;
        }
        if (phys_blk == 0xFFFFFFFFu) break;
        const uint32_t sec_in_blk = blk_off / 512u;
        const uint32_t sec_off = blk_off % 512u;
        uint8_t sec[512];
        if (!blk_read_sectors(ring, phys_blk * spb + sec_in_blk, 1u, sec)) return false;
        size_t take = 512u - sec_off;
        if (take > want - pos) take = want - pos;
        for (size_t i = 0; i < take; ++i) out[pos + i] = sec[sec_off + i];
        pos += take;
    }
    *got_out = pos;
    return true;
}

bool read_cat_node(abi::IoRing& ring, uint32_t node_idx, uint8_t* out) {
    size_t got = 0;
    const uint64_t off = static_cast<uint64_t>(node_idx) * g_hfs.cat_node_size;
    return read_fork_bytes(ring, g_hfs.cat_extents, g_hfs.cat_size, off, out, g_hfs.cat_node_size, &got) &&
           got == g_hfs.cat_node_size;
}

bool probe_hfs_dev(abi::IoRing& ring, const char* dev_path) {
    auto close_fd = [&](int32_t f) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(f), 0, 0, 0, 121));
    };
    const int32_t fd = usr::p9_open(ring, dev_path, abi::kOpenRead);
    if (fd < 0) return false;
    g_hfs.blk_fd = fd;
    uint8_t vh[512]{};
    if (!blk_read_sectors(ring, 2u, 1u, vh)) { // Volume Header at byte offset 1024 (LBA 2)
        close_fd(fd);
        g_hfs.blk_fd = -1;
        return false;
    }
    const uint16_t sig = abi::rd_be16(vh);
    if (sig != 0x482Bu && sig != 0x4858u) { // "H+" or "HX"
        close_fd(fd);
        g_hfs.blk_fd = -1;
        return false;
    }
    const uint32_t bsz = abi::rd_be32(vh + 40);
    if (bsz < 512u || bsz > 65536u || (bsz & (bsz - 1u)) != 0u) {
        close_fd(fd);
        g_hfs.blk_fd = -1;
        return false;
    }
    g_hfs.block_size = bsz;
    g_hfs.total_blocks = abi::rd_be32(vh + 44);
    // Catalog file fork descriptor at byte offset 272 in Volume Header.
    g_hfs.cat_size = abi::rd_be64(vh + 272);
    for (int i = 0; i < 8; ++i) {
        g_hfs.cat_extents[i].start_block = abi::rd_be32(vh + 272 + 16 + i * 8);
        g_hfs.cat_extents[i].block_count = abi::rd_be32(vh + 272 + 16 + i * 8 + 4);
    }
    // Read Catalog B-Tree Header Node (node 0, first 512 bytes suffice for BTNodeDescriptor + BTHeaderRec).
    uint8_t hdr[512]{};
    size_t got = 0;
    if (!read_fork_bytes(ring, g_hfs.cat_extents, g_hfs.cat_size, 0, hdr, 512u, &got) || got < 120u) {
        close_fd(fd);
        g_hfs.blk_fd = -1;
        return false;
    }
    if (hdr[8] != 1u) { // kBTHeaderNode == 1
        close_fd(fd);
        g_hfs.blk_fd = -1;
        return false;
    }
    g_hfs.cat_first_leaf = abi::rd_be32(hdr + 14 + 10);
    g_hfs.cat_node_size  = abi::rd_be16(hdr + 14 + 18);
    if (g_hfs.cat_node_size < 512u || g_hfs.cat_node_size > sizeof(g_node_buf)) {
        close_fd(fd);
        g_hfs.blk_fd = -1;
        return false;
    }
    g_hfs.mounted = true;
    return true;
}

bool eq_utf16_ascii(const uint8_t* u16be, uint16_t ulen, const char* name, size_t nlen) {
    if (ulen != nlen) return false;
    for (size_t i = 0; i < nlen; ++i) {
        const uint16_t ch = abi::rd_be16(u16be + i * 2u);
        if (ch > 0x7Fu || static_cast<char>(ch) != name[i]) return false;
    }
    return true;
}

struct HfsNode {
    bool      valid = false;
    bool      is_dir = false;
    uint32_t  cnid = 0;
    uint64_t  size = 0;
    uint16_t  mode = 0;
    HfsExtent extents[8]{};
};

bool lookup_child(abi::IoRing& ring, uint32_t parent_cnid, const char* name, size_t nlen, HfsNode* out) {
    uint32_t node = g_hfs.cat_first_leaf;
    for (uint32_t hops = 0; hops < 256u && node != 0u; ++hops) {
        if (!read_cat_node(ring, node, g_node_buf)) return false;
        const int8_t kind = static_cast<int8_t>(g_node_buf[8]);
        const uint16_t nrecs = abi::rd_be16(g_node_buf + 10);
        const uint32_t next = abi::rd_be32(g_node_buf);
        if (kind != -1) { node = next; continue; } // kBTLeafNode == -1
        for (uint16_t r = 0; r < nrecs; ++r) {
            const uint16_t off = abi::rd_be16(g_node_buf + g_hfs.cat_node_size - 2u * (r + 1u));
            if (off + 8u >= g_hfs.cat_node_size) continue;
            const uint16_t klen = abi::rd_be16(g_node_buf + off);
            const uint32_t pid  = abi::rd_be32(g_node_buf + off + 2);
            const uint16_t ulen = abi::rd_be16(g_node_buf + off + 6);
            if (pid != parent_cnid) continue;
            if (off + 8u + ulen * 2u > g_hfs.cat_node_size) continue;
            if (!eq_utf16_ascii(g_node_buf + off + 8u, ulen, name, nlen)) continue;
            const uint32_t doff = off + 2u + klen;
            if (doff + 12u > g_hfs.cat_node_size) continue;
            const uint16_t rtype = abi::rd_be16(g_node_buf + doff);
            if (rtype == 0x0001u) { // Folder
                *out = HfsNode{};
                out->valid = true;
                out->is_dir = true;
                out->cnid = abi::rd_be32(g_node_buf + doff + 8);
                out->mode = (doff + 48u <= g_hfs.cat_node_size) ? abi::rd_be16(g_node_buf + doff + 46) : 0040755u;
                return true;
            } else if (rtype == 0x0002u && doff + 168u <= g_hfs.cat_node_size) { // File
                *out = HfsNode{};
                out->valid = true;
                out->is_dir = false;
                out->cnid = abi::rd_be32(g_node_buf + doff + 8);
                out->mode = abi::rd_be16(g_node_buf + doff + 46);
                out->size = abi::rd_be64(g_node_buf + doff + 88);
                for (int e = 0; e < 8; ++e) {
                    out->extents[e].start_block = abi::rd_be32(g_node_buf + doff + 104 + e * 8);
                    out->extents[e].block_count = abi::rd_be32(g_node_buf + doff + 104 + e * 8 + 4);
                }
                return true;
            }
        }
        node = next;
    }
    return false;
}

bool resolve_path(abi::IoRing& ring, const char* path, size_t plen, HfsNode* out) {
    *out = HfsNode{};
    out->valid = true;
    out->is_dir = true;
    out->cnid = kHfsRootCnid;
    out->mode = 0040755u;

    size_t i = 0;
    while (i < plen && path[i] == '/') ++i;
    while (i < plen) {
        if (!out->is_dir) return false;
        size_t s = i;
        while (i < plen && path[i] != '/') ++i;
        const size_t clen = i - s;
        while (i < plen && path[i] == '/') ++i;
        if (clen == 0 || (clen == 1 && path[s] == '.')) continue;
        HfsNode child{};
        if (!lookup_child(ring, out->cnid, path + s, clen, &child)) return false;
        *out = child;
    }
    return true;
}

size_t list_dir(abi::IoRing& ring, uint32_t dir_cnid, char* dst, size_t cap) {
    size_t pos = 0;
    uint32_t node = g_hfs.cat_first_leaf;
    for (uint32_t hops = 0; hops < 256u && node != 0u; ++hops) {
        if (!read_cat_node(ring, node, g_node_buf)) break;
        const int8_t kind = static_cast<int8_t>(g_node_buf[8]);
        const uint16_t nrecs = abi::rd_be16(g_node_buf + 10);
        const uint32_t next = abi::rd_be32(g_node_buf);
        if (kind != -1) { node = next; continue; }
        for (uint16_t r = 0; r < nrecs; ++r) {
            const uint16_t off = abi::rd_be16(g_node_buf + g_hfs.cat_node_size - 2u * (r + 1u));
            if (off + 8u >= g_hfs.cat_node_size) continue;
            const uint16_t klen = abi::rd_be16(g_node_buf + off);
            const uint32_t pid  = abi::rd_be32(g_node_buf + off + 2);
            const uint16_t ulen = abi::rd_be16(g_node_buf + off + 6);
            if (pid != dir_cnid || ulen == 0) continue;
            if (off + 8u + ulen * 2u > g_hfs.cat_node_size) continue;
            const uint32_t doff = off + 2u + klen;
            if (doff + 2u > g_hfs.cat_node_size) continue;
            const uint16_t rtype = abi::rd_be16(g_node_buf + doff);
            if (rtype != 0x0001u && rtype != 0x0002u) continue;
            if (pos + ulen + 2u >= cap) return pos;
            for (uint16_t k = 0; k < ulen; ++k) {
                const uint16_t ch = abi::rd_be16(g_node_buf + off + 8u + k * 2u);
                dst[pos++] = (ch < 0x80u) ? static_cast<char>(ch) : '?';
            }
            if (rtype == 0x0001u) dst[pos++] = '/';
            dst[pos++] = '\n';
        }
        node = next;
    }
    return pos;
}

struct OpenFid {
    bool    used = false;
    bool    is_ctl = false;
    HfsNode node{};
};
OpenFid g_fids[kMaxOpenFids]{};

struct ClientChain {
    uint32_t client_id = 0;
    uint32_t fid = 0;
    int32_t  err = 0;
};
ClientChain g_chains[kMaxClients]{};

ClientChain& get_chain(uint32_t cid) {
    for (size_t i = 0; i < kMaxClients; ++i) {
        if (g_chains[i].client_id == cid) return g_chains[i];
    }
    for (size_t i = 0; i < kMaxClients; ++i) {
        if (g_chains[i].client_id == 0) {
            g_chains[i] = ClientChain{cid, 0, 0};
            return g_chains[i];
        }
    }
    return g_chains[0];
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096u, 0, 10));
    if (sid > 0) {
        const uintptr_t va = hfs_blk_shm_va();
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(sid), va, 4096u, 0, 11)) == 0) {
            g_hfs.blk_shm_id = static_cast<uint32_t>(sid);
            g_hfs.blk_shm = reinterpret_cast<uint8_t*>(va);
        }
    }

    static constexpr const char* kDevs[] = {
        "/dev/blk0p1", "/dev/blk0p2", "/dev/blk0p3", "/dev/blk0p4",
        "/dev/blk0p5", "/dev/blk0p6", "/dev/blk0p7", "/dev/blk0p8",
        "/dev/blk0",
    };
    for (const char* dev : kDevs) {
        if (probe_hfs_dev(ring, dev)) break;
    }

    static constexpr char kMount[] = "/hfs";
    const int32_t ep = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                          reinterpret_cast<uintptr_t>(kMount),
                                                          sizeof(kMount) - 1, 3, 20));
    (void)ep;

    abi::IpcMsg msg{};
    bool has_reply = false;
    uint32_t reply_req_id = 0;
    uint32_t reply_status = 0;
    for (;;) {
        const int32_t r = usr::ipc_reply_and_recv(ring, abi::kIpcRecvAny, &msg,
                                                  has_reply, reply_req_id, reply_status);
        has_reply = false;
        if (r <= 0) continue;

        const bool is_link = (msg.reserved & abi::kIpcFlagLink) != 0u;
        const bool use_last = (msg.reserved & abi::kIpcFlagLastFid) != 0u;
        ClientChain& ch = get_chain(msg.client_id);
        uint32_t fid = use_last ? ch.fid : msg.fid;
        int32_t rc = abi::kErrOk;

        if (use_last && ch.err < 0) {
            rc = ch.err;
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
            const char* sub = msg.data;
            size_t slen = msg.len < sizeof(msg.data) ? msg.len : sizeof(msg.data);
            if (slen >= 4 && sub[0] == '/' && sub[1] == 'h' && sub[2] == 'f' && sub[3] == 's') {
                sub += 4;
                slen -= 4;
            }
            while (slen > 0 && sub[0] == '/') { ++sub; --slen; }
            uint32_t slot = 0;
            for (uint32_t i = 1; i < kMaxOpenFids; ++i) {
                if (!g_fids[i].used) { slot = i; break; }
            }
            if (slot == 0) {
                rc = abi::kErrNoMem;
            } else if (slen == 4 && sub[0] == '.' && sub[1] == 'c' && sub[2] == 't' && sub[3] == 'l') {
                g_fids[slot] = OpenFid{true, true, HfsNode{}};
                rc = static_cast<int32_t>(slot);
            } else if (!g_hfs.mounted) {
                rc = abi::kErrNoEnt;
            } else {
                HfsNode node{};
                if (resolve_path(ring, sub, slen, &node)) {
                    g_fids[slot] = OpenFid{true, false, node};
                    rc = static_cast<int32_t>(slot);
                } else {
                    rc = abi::kErrNoEnt;
                }
            }
            if (is_link) {
                if (rc >= 0) { ch.fid = static_cast<uint32_t>(rc); ch.err = 0; }
                else { ch.fid = 0; ch.err = rc; }
            }
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            if (fid == 0 || fid >= kMaxOpenFids || !g_fids[fid].used) {
                rc = abi::kErrBadFd;
            } else if (msg.shm_id == 0 || msg.len == 0 || msg.shm_offset > 4096u || msg.len > 4096u - msg.shm_offset) {
                rc = abi::kErrInval;
            } else {
                char* dst = map_client_shm(ring, msg.shm_id);
                if (!dst) {
                    rc = abi::kErrInval;
                } else if (g_fids[fid].is_ctl) {
                    char info[96]{};
                    size_t p = usr::append_str(info, 0, "hfs+ bsz=");
                    p = usr::append_uint(info, p, g_hfs.block_size);
                    p = usr::append_str(info, p, " blocks=");
                    p = usr::append_uint(info, p, g_hfs.total_blocks);
                    info[p++] = '\n';
                    size_t n = (msg.file_offset < p) ? (p - msg.file_offset) : 0u;
                    if (n > msg.len) n = msg.len;
                    for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = info[msg.file_offset + i];
                    rc = static_cast<int32_t>(n);
                } else if (g_fids[fid].node.is_dir) {
                    static char dbuf[2048];
                    const size_t dlen = list_dir(ring, g_fids[fid].node.cnid, dbuf, sizeof(dbuf));
                    size_t n = (msg.file_offset < dlen) ? (dlen - msg.file_offset) : 0u;
                    if (n > msg.len) n = msg.len;
                    for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = dbuf[msg.file_offset + i];
                    rc = static_cast<int32_t>(n);
                } else {
                    size_t got = 0;
                    if (read_fork_bytes(ring, g_fids[fid].node.extents, g_fids[fid].node.size,
                                        msg.file_offset, reinterpret_cast<uint8_t*>(dst + msg.shm_offset),
                                        msg.len, &got)) {
                        rc = static_cast<int32_t>(got);
                    } else {
                        rc = abi::kErrInval;
                    }
                }
            }
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kStat)) {
            if (fid == 0 || fid >= kMaxOpenFids || !g_fids[fid].used) {
                rc = abi::kErrBadFd;
            } else {
                rc = static_cast<int32_t>(g_fids[fid].node.size);
            }
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kClose)) {
            if (fid > 0 && fid < kMaxOpenFids) g_fids[fid].used = false;
            if (!is_link) { ch.fid = 0; ch.err = 0; }
            rc = abi::kErrOk;
        } else {
            rc = abi::kErrPerm; // Read-only HFS+ server
        }

        has_reply = true;
        reply_req_id = msg.req_id;
        reply_status = static_cast<uint32_t>(rc);
    }
}
