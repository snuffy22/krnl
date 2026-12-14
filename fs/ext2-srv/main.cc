// ext2/ext4 filesystem server with extent, htree, and journaling support
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "common/ring_client.h"
#include "abi/endian.h"

namespace {

using abi::rd_le16;
using abi::rd_le32;
using abi::wr_le16;
using abi::wr_le32;

uintptr_t ext2_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000100000ULL;
#else
    return 0x10100000U;
#endif
}

// ext2 partition starts at LBA 2048 (1 MiB offset in the disk image).
constexpr uint32_t kExt2BaseSector = 2048;
constexpr uint16_t kExt2Magic      = 0xEF53u;
uint32_t g_ext2_base_sector = 0u;
constexpr uint32_t kExt2RootIno    = 2u;

// Fallback in-memory ext2 disk for non-VirtIO targets (ppc/mips64) when LBA 2048 has no ext2 superblock.
constexpr uint32_t kMemDiskBlocks = 128; // 128 KiB built-in fallback (mapped lazily only if needed)
constexpr uint32_t kTftpDiskBlocks = 256; // 256 KiB TFTP diskless RAM-disk
uint8_t* g_mem_disk = nullptr;
uint8_t* g_tftp_disk = nullptr;
bool g_use_mem_disk = false;
char g_ctl_resp[128] = "ok\n";

uint32_t read_rtc_epoch(abi::IoRing& ring) {
    const int32_t fd = usr::p9_open(ring, "/proc/rtc", abi::kOpenRead);
    if (fd < 0) return 1767225600u;
    char buf[32]{};
    const int32_t n = usr::p9_read(ring, fd, buf, sizeof(buf) - 1);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 206));
    if (n <= 0) return 1767225600u;
    buf[n] = '\0';
    uint32_t v = 0;
    for (size_t i = 0; buf[i] >= '0' && buf[i] <= '9'; ++i) {
        v = v * 10u + static_cast<uint32_t>(buf[i] - '0');
    }
    return (v > 0) ? v : 1767225600u;
}

bool blk_read_sector(abi::IoRing& ring, int32_t blk_fd, uint32_t shm_id, char* shm_buf,
                     uint32_t part_sector, uint8_t out[512]) {
    if (g_use_mem_disk) {
        const uint32_t max_sec = g_tftp_disk ? (kTftpDiskBlocks * 2) : (kMemDiskBlocks * 2);
        if (part_sector >= max_sec) return false;
        const uint8_t* base = g_tftp_disk ? g_tftp_disk : g_mem_disk;
        if (!base) return false;
        const uint8_t* src = base + static_cast<size_t>(part_sector) * 512;
        for (size_t i = 0; i < 512; ++i) out[i] = src[i];
        return true;
    }
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd), 0, 512, 0, 300);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = shm_id;
    rd.offset = 0;
    rd.aux[1] = static_cast<uint64_t>(g_ext2_base_sector + part_sector) << 9;
    int32_t r = abi::kErrAgain;
    while (r == abi::kErrAgain) r = usr::ring_call(ring, rd);
    if (r < 0) return false;
    for (size_t i = 0; i < 512; ++i) out[i] = static_cast<uint8_t>(shm_buf[i]);
    return true;
}

bool blk_write_sector(abi::IoRing& ring, int32_t blk_fd, uint32_t shm_id, char* shm_buf,
                      uint32_t part_sector, const uint8_t in[512]) {
    if (g_use_mem_disk) {
        const uint32_t max_sec = g_tftp_disk ? (kTftpDiskBlocks * 2) : (kMemDiskBlocks * 2);
        if (part_sector >= max_sec) return false;
        uint8_t* base = g_tftp_disk ? g_tftp_disk : g_mem_disk;
        if (!base) return false;
        uint8_t* dst = base + static_cast<size_t>(part_sector) * 512;
        for (size_t i = 0; i < 512; ++i) dst[i] = in[i];
        return true;
    }
    for (size_t i = 0; i < 512; ++i) shm_buf[512 + i] = static_cast<char>(in[i]);
    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(blk_fd), 0, 512, 0, 301);
    wr.flags = abi::kSqeFlagShm;
    wr.aux[0] = shm_id;
    wr.offset = 512;
    wr.aux[1] = static_cast<uint64_t>(g_ext2_base_sector + part_sector) << 9;
    int32_t r = abi::kErrAgain;
    while (r == abi::kErrAgain) r = usr::ring_call(ring, wr);
    if (r < 0) return false;
    // Sync barrier against blk-srv before reusing SHM slot.
    abi::Sqe sync = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd), 0, 0, 0, 302);
    sync.flags = abi::kSqeFlagShm;
    sync.aux[0] = shm_id;
    sync.offset = 0;
    while (usr::ring_call(ring, sync) == abi::kErrAgain) {}
    return true;
}

struct Ext2Fs {
    abi::IoRing* ring;
    int32_t blk_fd;
    uint32_t shm_id;
    char* shm_buf;

    uint32_t block_size;
    uint32_t sec_per_blk;
    uint32_t blocks_count;
    uint32_t inodes_count;
    uint32_t free_blocks_count;
    uint32_t free_inodes_count;
    uint32_t first_data_block;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint16_t inode_size;
    uint16_t desc_size;
    uint32_t num_groups;
    uint32_t feature_incompat;
    bool     is_ext4;

    // Group 0 cached counters (kept in sync with gd_raw for statfs/compat).
    uint32_t bg_block_bitmap;
    uint32_t bg_inode_bitmap;
    uint32_t bg_inode_table;
    uint16_t bg_free_blocks;
    uint16_t bg_free_inodes;
    uint16_t bg_used_dirs;

    uint8_t sb_raw[1024];
    uint8_t gd_raw[4096];
    bool sb_gd_dirty;

    static constexpr size_t kMaxCacheSlots = 16;
    size_t   cache_slot_count;
    uint32_t cache_blk[kMaxCacheSlots];
    uint32_t cache_age[kMaxCacheSlots];
    bool     cache_valid[kMaxCacheSlots];
    bool     cache_dirty[kMaxCacheSlots];
    uint32_t cache_clock;
    uint32_t cache_hits;
    uint32_t cache_misses;

    uint32_t gd_block_bitmap(uint32_t g) const { return rd_le32(gd_raw + g * desc_size + 0); }
    uint32_t gd_inode_bitmap(uint32_t g) const { return rd_le32(gd_raw + g * desc_size + 4); }
    uint32_t gd_inode_table(uint32_t g)  const { return rd_le32(gd_raw + g * desc_size + 8); }
    uint16_t gd_free_blocks(uint32_t g)  const { return rd_le16(gd_raw + g * desc_size + 12); }
    uint16_t gd_free_inodes(uint32_t g)  const { return rd_le16(gd_raw + g * desc_size + 14); }
    uint16_t gd_used_dirs(uint32_t g)    const { return rd_le16(gd_raw + g * desc_size + 16); }
    void set_gd_free_blocks(uint32_t g, uint16_t v) { wr_le16(gd_raw + g * desc_size + 12, v); if (g == 0) bg_free_blocks = v; }
    void set_gd_free_inodes(uint32_t g, uint16_t v) { wr_le16(gd_raw + g * desc_size + 14, v); if (g == 0) bg_free_inodes = v; }
    void set_gd_used_dirs(uint32_t g, uint16_t v)   { wr_le16(gd_raw + g * desc_size + 16, v); if (g == 0) bg_used_dirs = v; }

    bool blk_io_direct_slot(bool is_write, uint32_t blk, size_t slot) {
        const uint32_t start_sec = blk * sec_per_blk;
        const uint32_t off_bytes = static_cast<uint32_t>(slot) * block_size;
        if (g_use_mem_disk) {
            const uint32_t max_blk = (g_tftp_disk ? kTftpDiskBlocks : kMemDiskBlocks) * 1024u / block_size;
            if (blk >= max_blk) return false;
            uint8_t* base = g_tftp_disk ? g_tftp_disk : g_mem_disk;
            if (!base) return false;
            uint8_t* mem = base + static_cast<size_t>(blk) * block_size;
            uint8_t* buf = reinterpret_cast<uint8_t*>(shm_buf) + off_bytes;
            if (is_write) {
                for (size_t i = 0; i < block_size; ++i) mem[i] = buf[i];
            } else {
                for (size_t i = 0; i < block_size; ++i) buf[i] = mem[i];
            }
            return true;
        }
        abi::Sqe sq = usr::make_sqe(is_write ? abi::OpCode::kWrite : abi::OpCode::kRead,
                                    static_cast<uint32_t>(blk_fd), 0, block_size, 0, is_write ? 301 : 300);
        sq.flags = abi::kSqeFlagShm;
        sq.aux[0] = shm_id;
        sq.offset = off_bytes;
        sq.aux[1] = static_cast<uint64_t>(g_ext2_base_sector + start_sec) << 9;
        int32_t r = abi::kErrAgain;
        while (r == abi::kErrAgain) r = usr::ring_call(*ring, sq);
        if (r < 0) return false;
        if (is_write) {
            abi::Sqe sync = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd), 0, 0, 0, 302);
            sync.flags = abi::kSqeFlagShm;
            sync.aux[0] = shm_id;
            sync.offset = 0;
            while (usr::ring_call(*ring, sync) == abi::kErrAgain) {}
        }
        return true;
    }

    size_t cache_pick_slot(uint32_t blk, bool* was_hit) {
        const size_t nslots = cache_slot_count ? cache_slot_count : 1u;
        for (size_t i = 0; i < nslots; ++i) {
            if (cache_valid[i] && cache_blk[i] == blk) {
                cache_age[i] = ++cache_clock;
                *was_hit = true;
                return i;
            }
        }
        size_t victim = 0;
        uint32_t oldest = 0xFFFFFFFFu;
        for (size_t i = 0; i < nslots; ++i) {
            if (!cache_valid[i]) { victim = i; break; }
            if (cache_age[i] < oldest) { oldest = cache_age[i]; victim = i; }
        }
        if (cache_valid[victim] && cache_dirty[victim]) {
            blk_io_direct_slot(true, cache_blk[victim], victim);
            cache_dirty[victim] = false;
        }
        *was_hit = false;
        return victim;
    }

    uint8_t* cache_get(uint32_t blk, size_t* slot_out = nullptr) {
        if (cache_slot_count == 0) return nullptr;
        bool hit = false;
        const size_t s = cache_pick_slot(blk, &hit);
        if (hit) {
            ++cache_hits;
            if (slot_out) *slot_out = s;
            return reinterpret_cast<uint8_t*>(shm_buf) + s * block_size;
        }
        ++cache_misses;
        if (!blk_io_direct_slot(false, blk, s)) return nullptr;
        cache_valid[s] = true;
        cache_dirty[s] = false;
        cache_blk[s] = blk;
        cache_age[s] = ++cache_clock;
        if (slot_out) *slot_out = s;
        return reinterpret_cast<uint8_t*>(shm_buf) + s * block_size;
    }

    bool read_block(uint32_t blk, uint8_t* out) {
        const uint8_t* p = cache_get(blk);
        if (!p) return false;
        for (size_t i = 0; i < block_size; ++i) out[i] = p[i];
        return true;
    }

    bool write_block(uint32_t blk, const uint8_t* in) {
        bool hit = false;
        const size_t s = cache_pick_slot(blk, &hit);
        uint8_t* dst = reinterpret_cast<uint8_t*>(shm_buf) + s * block_size;
        if (in != dst) {
            for (size_t i = 0; i < block_size; ++i) dst[i] = in[i];
        }
        cache_valid[s] = true;
        cache_dirty[s] = true;
        cache_blk[s] = blk;
        cache_age[s] = ++cache_clock;
        return true;
    }

    bool flush_super_and_gd() {
        wr_le32(sb_raw + 12, free_blocks_count);
        wr_le32(sb_raw + 16, free_inodes_count);
        if (block_size == 1024u) {
            if (!write_block(1u, sb_raw)) return false;
        } else {
            if (!blk_write_sector(*ring, blk_fd, shm_id, shm_buf, 2, sb_raw) ||
                !blk_write_sector(*ring, blk_fd, shm_id, shm_buf, 3, sb_raw + 512)) {
                return false;
            }
        }
        const uint32_t gd_blk = (block_size == 1024u) ? 2u : 1u;
        sb_gd_dirty = false;
        return write_block(gd_blk, gd_raw);
    }

    bool read_inode(uint32_t ino, uint8_t out[128]) {
        if (ino == 0 || ino > inodes_count || inodes_per_group == 0) return false;
        const uint32_t g = (ino - 1u) / inodes_per_group;
        if (g >= num_groups) return false;
        const uint32_t idx = (ino - 1u) % inodes_per_group;
        const uint32_t byte_off = idx * inode_size;
        const uint32_t blk = gd_inode_table(g) + (byte_off / block_size);
        const uint32_t off = byte_off % block_size;
        const uint8_t* p = cache_get(blk);
        if (!p) return false;
        for (size_t i = 0; i < 128; ++i) out[i] = p[off + i];
        return true;
    }

    bool write_inode(uint32_t ino, const uint8_t in[128]) {
        if (ino == 0 || ino > inodes_count || inodes_per_group == 0) return false;
        const uint32_t g = (ino - 1u) / inodes_per_group;
        if (g >= num_groups) return false;
        const uint32_t idx = (ino - 1u) % inodes_per_group;
        const uint32_t byte_off = idx * inode_size;
        const uint32_t blk = gd_inode_table(g) + (byte_off / block_size);
        const uint32_t off = byte_off % block_size;
        size_t slot = 0;
        uint8_t* p = cache_get(blk, &slot);
        if (!p) return false;
        for (size_t i = 0; i < 128; ++i) p[off + i] = in[i];
        cache_dirty[slot] = true;
        return true;
    }

    uint32_t alloc_block() {
        static uint8_t bm[4096];
        for (uint32_t g = 0; g < num_groups; ++g) {
            if (gd_free_blocks(g) == 0) continue;
            const uint32_t bmb = gd_block_bitmap(g);
            if (!read_block(bmb, bm)) continue;
            const uint32_t grp_start = first_data_block + g * blocks_per_group;
            const uint32_t grp_rem = (grp_start < blocks_count) ? (blocks_count - grp_start) : 0u;
            const uint32_t limit = (grp_rem < blocks_per_group) ? grp_rem : blocks_per_group;
            for (uint32_t i = 0; i < limit && (i / 8) < block_size; ++i) {
                if ((bm[i / 8] & (1u << (i & 7u))) == 0) {
                    bm[i / 8] |= static_cast<uint8_t>(1u << (i & 7u));
                    if (!write_block(bmb, bm)) return 0;
                    if (free_blocks_count > 0) --free_blocks_count;
                    const uint16_t gf = gd_free_blocks(g);
                    if (gf > 0) set_gd_free_blocks(g, static_cast<uint16_t>(gf - 1u));
                    sb_gd_dirty = true;
                    const uint32_t blk = grp_start + i;
                    bool hit = false;
                    const size_t s = cache_pick_slot(blk, &hit);
                    uint8_t* dst = reinterpret_cast<uint8_t*>(shm_buf) + s * block_size;
                    for (uint32_t k = 0; k < block_size; ++k) dst[k] = 0;
                    cache_valid[s] = true;
                    cache_dirty[s] = true;
                    cache_blk[s] = blk;
                    cache_age[s] = ++cache_clock;
                    return blk;
                }
            }
        }
        return 0;
    }

    void free_block(uint32_t blk) {
        if (blk < first_data_block || blk >= blocks_count || blocks_per_group == 0) return;
        const uint32_t rel = blk - first_data_block;
        const uint32_t g = rel / blocks_per_group;
        const uint32_t i = rel % blocks_per_group;
        if (g >= num_groups || (i / 8) >= block_size) return;
        const uint32_t bmb = gd_block_bitmap(g);
        static uint8_t bm[4096];
        if (!read_block(bmb, bm)) return;
        if ((bm[i / 8] & (1u << (i & 7u))) != 0) {
            bm[i / 8] &= static_cast<uint8_t>(~(1u << (i & 7u)));
            write_block(bmb, bm);
            ++free_blocks_count;
            set_gd_free_blocks(g, static_cast<uint16_t>(gd_free_blocks(g) + 1u));
            sb_gd_dirty = true;
        }
    }

    uint32_t alloc_inode() {
        static uint8_t bm[4096];
        for (uint32_t g = 0; g < num_groups; ++g) {
            if (gd_free_inodes(g) == 0) continue;
            const uint32_t imb = gd_inode_bitmap(g);
            if (!read_block(imb, bm)) continue;
            const uint32_t start_i = (g == 0) ? 10u : 0u;
            for (uint32_t i = start_i; i < inodes_per_group && (i / 8) < block_size; ++i) {
                if ((bm[i / 8] & (1u << (i & 7u))) == 0) {
                    bm[i / 8] |= static_cast<uint8_t>(1u << (i & 7u));
                    if (!write_block(imb, bm)) return 0;
                    if (free_inodes_count > 0) --free_inodes_count;
                    const uint16_t gf = gd_free_inodes(g);
                    if (gf > 0) set_gd_free_inodes(g, static_cast<uint16_t>(gf - 1u));
                    sb_gd_dirty = true;
                    return g * inodes_per_group + i + 1u;
                }
            }
        }
        return 0;
    }

    void free_inode(uint32_t ino) {
        if (ino <= 10 || ino > inodes_count || inodes_per_group == 0) return;
        const uint32_t g = (ino - 1u) / inodes_per_group;
        const uint32_t i = (ino - 1u) % inodes_per_group;
        if (g >= num_groups || (i / 8) >= block_size) return;
        const uint32_t imb = gd_inode_bitmap(g);
        static uint8_t bm[4096];
        if (!read_block(imb, bm)) return;
        if ((bm[i / 8] & (1u << (i & 7u))) != 0) {
            bm[i / 8] &= static_cast<uint8_t>(~(1u << (i & 7u)));
            write_block(imb, bm);
            ++free_inodes_count;
            set_gd_free_inodes(g, static_cast<uint16_t>(gd_free_inodes(g) + 1u));
            sb_gd_dirty = true;
        }
    }

    static constexpr uint32_t kExt4ExtentsFl = 0x00080000u;
    static constexpr uint16_t kExt4ExtentMagic = 0xF30Au;

    static void ext4_init_inode_extents(uint8_t raw[128]) {
        wr_le32(raw + 32, rd_le32(raw + 32) | kExt4ExtentsFl);
        wr_le16(raw + 40, kExt4ExtentMagic); // eh_magic
        wr_le16(raw + 42, 0u);               // eh_entries
        wr_le16(raw + 44, 4u);               // eh_max (inline in inode)
        wr_le16(raw + 46, 0u);               // eh_depth
        wr_le32(raw + 48, 0u);               // eh_generation
    }

    uint32_t ext4_get_block_node(const uint8_t* node, uint32_t lbn, int guard) {
        if (guard > 6 || rd_le16(node + 0) != kExt4ExtentMagic) return 0;
        const uint16_t entries = rd_le16(node + 2);
        const uint16_t depth   = rd_le16(node + 6);
        if (depth == 0) {
            for (uint16_t i = 0; i < entries; ++i) {
                const uint8_t* ex = node + 12 + i * 12;
                const uint32_t ee_block = rd_le32(ex + 0);
                const uint16_t raw_len  = rd_le16(ex + 4);
                const bool unwritten    = (raw_len > 32768u);
                const uint32_t ee_len   = unwritten ? static_cast<uint32_t>(raw_len - 32768u) : raw_len;
                const uint32_t start_lo = rd_le32(ex + 8);
                if (lbn >= ee_block && lbn < ee_block + ee_len) {
                    return unwritten ? 0u : (start_lo + (lbn - ee_block));
                }
            }
            return 0;
        }
        // Internal index node: pick last entry with ei_block <= lbn.
        uint32_t child_blk = 0;
        for (uint16_t i = 0; i < entries; ++i) {
            const uint8_t* ix = node + 12 + i * 12;
            const uint32_t ei_block = rd_le32(ix + 0);
            if (ei_block <= lbn) child_blk = rd_le32(ix + 4);
            else break;
        }
        if (child_blk == 0) return 0;
        uint8_t nbuf[4096];
        if (!read_block(child_blk, nbuf)) return 0;
        return ext4_get_block_node(nbuf, lbn, guard + 1);
    }

    bool ext4_set_block(uint8_t ino_raw[128], uint32_t lbn, uint32_t phys) {
        uint8_t* hdr = ino_raw + 40;
        if (rd_le16(hdr + 0) != kExt4ExtentMagic) return false;
        uint16_t entries = rd_le16(hdr + 2);
        uint16_t eh_max  = rd_le16(hdr + 4);
        uint16_t depth   = rd_le16(hdr + 6);

        if (depth == 0) {
            // Try merging onto an existing contiguous leaf extent.
            for (uint16_t i = 0; i < entries; ++i) {
                uint8_t* ex = hdr + 12 + i * 12;
                const uint32_t eb = rd_le32(ex + 0);
                const uint16_t el = rd_le16(ex + 4);
                const uint32_t sp = rd_le32(ex + 8);
                if (eb + el == lbn && sp + el == phys && el < 32767u) {
                    wr_le16(ex + 4, static_cast<uint16_t>(el + 1u));
                    return true;
                }
            }
            if (entries < eh_max) {
                // Insert sorted by logical block.
                uint16_t ins = entries;
                while (ins > 0 && rd_le32(hdr + 12 + (ins - 1u) * 12) > lbn) {
                    uint8_t* dst = hdr + 12 + ins * 12;
                    uint8_t* src = hdr + 12 + (ins - 1u) * 12;
                    for (int k = 0; k < 12; ++k) dst[k] = src[k];
                    --ins;
                }
                uint8_t* ex = hdr + 12 + ins * 12;
                wr_le32(ex + 0, lbn);
                wr_le16(ex + 4, 1u);
                wr_le16(ex + 6, 0u);
                wr_le32(ex + 8, phys);
                wr_le16(hdr + 2, static_cast<uint16_t>(entries + 1u));
                return true;
            }
            // Promote inline depth-0 root to depth-1 external leaf block.
            const uint32_t leaf_blk = alloc_block();
            if (leaf_blk == 0) return false;
            static uint8_t lbuf[4096];
            for (uint32_t k = 0; k < block_size; ++k) lbuf[k] = 0;
            const uint16_t leaf_max = static_cast<uint16_t>((block_size - 12u) / 12u);
            wr_le16(lbuf + 0, kExt4ExtentMagic);
            wr_le16(lbuf + 2, entries);
            wr_le16(lbuf + 4, leaf_max);
            wr_le16(lbuf + 6, 0u);
            for (uint16_t i = 0; i < entries; ++i) {
                for (int k = 0; k < 12; ++k) lbuf[12 + i * 12 + k] = hdr[12 + i * 12 + k];
            }
            if (!write_block(leaf_blk, lbuf)) return false;
            wr_le32(ino_raw + 28, rd_le32(ino_raw + 28) + sec_per_blk);
            wr_le16(hdr + 2, 1u); // 1 index entry
            wr_le16(hdr + 6, 1u); // depth = 1
            wr_le32(hdr + 12 + 0, rd_le32(lbuf + 12)); // ei_block
            wr_le32(hdr + 12 + 4, leaf_blk);           // ei_leaf_lo
            wr_le16(hdr + 12 + 8, 0u);                 // ei_leaf_hi
            wr_le16(hdr + 12 + 10, 0u);
            depth = 1;
            entries = 1;
        }
        if (depth == 1 && entries > 0) {
            const uint32_t leaf_blk = rd_le32(hdr + 12 + (entries - 1u) * 12 + 4);
            static uint8_t lbuf[4096];
            if (leaf_blk == 0 || !read_block(leaf_blk, lbuf)) return false;
            if (rd_le16(lbuf + 0) != kExt4ExtentMagic) return false;
            uint16_t le = rd_le16(lbuf + 2);
            const uint16_t lmax = rd_le16(lbuf + 4);
            for (uint16_t i = 0; i < le; ++i) {
                uint8_t* ex = lbuf + 12 + i * 12;
                const uint32_t eb = rd_le32(ex + 0);
                const uint16_t el = rd_le16(ex + 4);
                const uint32_t sp = rd_le32(ex + 8);
                if (eb + el == lbn && sp + el == phys && el < 32767u) {
                    wr_le16(ex + 4, static_cast<uint16_t>(el + 1u));
                    return write_block(leaf_blk, lbuf);
                }
            }
            if (le >= lmax) return false;
            uint16_t ins = le;
            while (ins > 0 && rd_le32(lbuf + 12 + (ins - 1u) * 12) > lbn) {
                uint8_t* dst = lbuf + 12 + ins * 12;
                uint8_t* src = lbuf + 12 + (ins - 1u) * 12;
                for (int k = 0; k < 12; ++k) dst[k] = src[k];
                --ins;
            }
            uint8_t* ex = lbuf + 12 + ins * 12;
            wr_le32(ex + 0, lbn);
            wr_le16(ex + 4, 1u);
            wr_le16(ex + 6, 0u);
            wr_le32(ex + 8, phys);
            wr_le16(lbuf + 2, static_cast<uint16_t>(le + 1u));
            return write_block(leaf_blk, lbuf);
        }
        return false;
    }

    void ext4_free_node(const uint8_t* node, int guard) {
        if (guard > 6 || rd_le16(node + 0) != kExt4ExtentMagic) return;
        const uint16_t entries = rd_le16(node + 2);
        const uint16_t depth   = rd_le16(node + 6);
        if (depth == 0) {
            for (uint16_t i = 0; i < entries; ++i) {
                const uint8_t* ex = node + 12 + i * 12;
                const uint16_t raw_len = rd_le16(ex + 4);
                const uint32_t len = (raw_len > 32768u) ? static_cast<uint32_t>(raw_len - 32768u) : raw_len;
                const uint32_t start = rd_le32(ex + 8);
                for (uint32_t b = 0; b < len; ++b) free_block(start + b);
            }
            return;
        }
        for (uint16_t i = 0; i < entries; ++i) {
            const uint32_t child = rd_le32(node + 12 + i * 12 + 4);
            if (child != 0) {
                uint8_t nbuf[4096];
                if (read_block(child, nbuf)) ext4_free_node(nbuf, guard + 1);
                free_block(child);
            }
        }
    }

    uint32_t get_inode_block(const uint8_t ino_raw[128], uint32_t lbn) {
        if ((rd_le32(ino_raw + 32) & kExt4ExtentsFl) != 0 &&
            rd_le16(ino_raw + 40) == kExt4ExtentMagic) {
            return ext4_get_block_node(ino_raw + 40, lbn, 0);
        }
        if (lbn < 12) {
            return rd_le32(ino_raw + 40 + lbn * 4);
        }
        const uint32_t ppb = block_size / 4;
        if (lbn < 12 + ppb) {
            const uint32_t ind = rd_le32(ino_raw + 40 + 12 * 4);
            if (ind == 0) return 0;
            static uint8_t ibuf[4096];
            if (!read_block(ind, ibuf)) return 0;
            return rd_le32(ibuf + (lbn - 12) * 4);
        }
        const uint32_t rel = lbn - 12 - ppb;
        const uint32_t dind_cap = ppb * ppb;
        if (rel < dind_cap) {
            // Double-indirect (i_block[13]): supports files up to > 64 MiB (1 KiB blocks).
            const uint32_t dind = rd_le32(ino_raw + 40 + 13 * 4);
            if (dind == 0) return 0;
            const uint32_t l1_idx = rel / ppb;
            const uint32_t l2_idx = rel % ppb;
            static uint8_t d1buf[4096];
            if (!read_block(dind, d1buf)) return 0;
            const uint32_t l2_blk = rd_le32(d1buf + l1_idx * 4);
            if (l2_blk == 0) return 0;
            static uint8_t d2buf[4096];
            if (!read_block(l2_blk, d2buf)) return 0;
            return rd_le32(d2buf + l2_idx * 4);
        }
        // Triple-indirect (i_block[14]): supports files up to > 16 GiB (1 KiB blocks).
        const uint32_t tind = rd_le32(ino_raw + 40 + 14 * 4);
        if (tind == 0) return 0;
        const uint32_t rel3 = rel - dind_cap;
        const uint32_t t1_idx = rel3 / dind_cap;
        const uint32_t t2_idx = (rel3 / ppb) % ppb;
        const uint32_t t3_idx = rel3 % ppb;
        if (t1_idx >= ppb) return 0;
        static uint8_t t1buf[4096], t2buf[4096], t3buf[4096];
        if (!read_block(tind, t1buf)) return 0;
        const uint32_t t2_blk = rd_le32(t1buf + t1_idx * 4);
        if (t2_blk == 0 || !read_block(t2_blk, t2buf)) return 0;
        const uint32_t t3_blk = rd_le32(t2buf + t2_idx * 4);
        if (t3_blk == 0 || !read_block(t3_blk, t3buf)) return 0;
        return rd_le32(t3buf + t3_idx * 4);
    }

    bool set_inode_block(uint8_t ino_raw[128], uint32_t lbn, uint32_t blk) {
        if ((rd_le32(ino_raw + 32) & kExt4ExtentsFl) != 0 &&
            rd_le16(ino_raw + 40) == kExt4ExtentMagic) {
            return ext4_set_block(ino_raw, lbn, blk);
        }
        if (lbn < 12) {
            wr_le32(ino_raw + 40 + lbn * 4, blk);
            return true;
        }
        const uint32_t ppb = block_size / 4;
        if (lbn < 12 + ppb) {
            uint32_t ind = rd_le32(ino_raw + 40 + 12 * 4);
            if (ind == 0) {
                ind = alloc_block();
                if (ind == 0) return false;
                wr_le32(ino_raw + 40 + 12 * 4, ind);
                wr_le32(ino_raw + 28, rd_le32(ino_raw + 28) + sec_per_blk);
            }
            static uint8_t ibuf[4096];
            if (!read_block(ind, ibuf)) return false;
            wr_le32(ibuf + (lbn - 12) * 4, blk);
            return write_block(ind, ibuf);
        }
        const uint32_t rel = lbn - 12 - ppb;
        const uint32_t dind_cap = ppb * ppb;
        if (rel < dind_cap) {
            const uint32_t l1_idx = rel / ppb;
            const uint32_t l2_idx = rel % ppb;
            uint32_t dind = rd_le32(ino_raw + 40 + 13 * 4);
            if (dind == 0) {
                dind = alloc_block();
                if (dind == 0) return false;
                wr_le32(ino_raw + 40 + 13 * 4, dind);
                wr_le32(ino_raw + 28, rd_le32(ino_raw + 28) + sec_per_blk);
            }
            static uint8_t d1buf[4096];
            if (!read_block(dind, d1buf)) return false;
            uint32_t l2_blk = rd_le32(d1buf + l1_idx * 4);
            if (l2_blk == 0) {
                l2_blk = alloc_block();
                if (l2_blk == 0) return false;
                wr_le32(d1buf + l1_idx * 4, l2_blk);
                if (!write_block(dind, d1buf)) return false;
                wr_le32(ino_raw + 28, rd_le32(ino_raw + 28) + sec_per_blk);
            }
            static uint8_t d2buf[4096];
            if (!read_block(l2_blk, d2buf)) return false;
            wr_le32(d2buf + l2_idx * 4, blk);
            return write_block(l2_blk, d2buf);
        }
        const uint32_t rel3 = rel - dind_cap;
        const uint32_t t1_idx = rel3 / dind_cap;
        const uint32_t t2_idx = (rel3 / ppb) % ppb;
        const uint32_t t3_idx = rel3 % ppb;
        if (t1_idx >= ppb) return false;
        uint32_t tind = rd_le32(ino_raw + 40 + 14 * 4);
        if (tind == 0) {
            tind = alloc_block();
            if (tind == 0) return false;
            wr_le32(ino_raw + 40 + 14 * 4, tind);
            wr_le32(ino_raw + 28, rd_le32(ino_raw + 28) + sec_per_blk);
        }
        static uint8_t t1buf[4096], t2buf[4096], t3buf[4096];
        if (!read_block(tind, t1buf)) return false;
        uint32_t t2_blk = rd_le32(t1buf + t1_idx * 4);
        if (t2_blk == 0) {
            t2_blk = alloc_block();
            if (t2_blk == 0) return false;
            wr_le32(t1buf + t1_idx * 4, t2_blk);
            if (!write_block(tind, t1buf)) return false;
            wr_le32(ino_raw + 28, rd_le32(ino_raw + 28) + sec_per_blk);
        }
        if (!read_block(t2_blk, t2buf)) return false;
        uint32_t t3_blk = rd_le32(t2buf + t2_idx * 4);
        if (t3_blk == 0) {
            t3_blk = alloc_block();
            if (t3_blk == 0) return false;
            wr_le32(t2buf + t2_idx * 4, t3_blk);
            if (!write_block(t2_blk, t2buf)) return false;
            wr_le32(ino_raw + 28, rd_le32(ino_raw + 28) + sec_per_blk);
        }
        if (!read_block(t3_blk, t3buf)) return false;
        wr_le32(t3buf + t3_idx * 4, blk);
        return write_block(t3_blk, t3buf);
    }

    void free_inode_blocks(uint8_t raw[128]) {
        if ((rd_le32(raw + 32) & kExt4ExtentsFl) != 0 &&
            rd_le16(raw + 40) == kExt4ExtentMagic) {
            ext4_free_node(raw + 40, 0);
            ext4_init_inode_extents(raw);
            wr_le32(raw + 4, 0);
            wr_le32(raw + 28, 0);
            return;
        }
        const uint32_t ppb = block_size / 4;
        for (uint32_t b = 0; b < 12; ++b) {
            const uint32_t p = rd_le32(raw + 40 + b * 4);
            if (p != 0) free_block(p);
            wr_le32(raw + 40 + b * 4, 0);
        }
        const uint32_t ind = rd_le32(raw + 40 + 12 * 4);
        if (ind != 0) {
            static uint8_t ibuf[4096];
            if (read_block(ind, ibuf)) {
                for (uint32_t k = 0; k < ppb; ++k) {
                    const uint32_t p = rd_le32(ibuf + k * 4);
                    if (p != 0) free_block(p);
                }
            }
            free_block(ind);
            wr_le32(raw + 40 + 12 * 4, 0);
        }
        const uint32_t dind = rd_le32(raw + 40 + 13 * 4);
        if (dind != 0) {
            static uint8_t d1buf[4096];
            static uint8_t d2buf[4096];
            if (read_block(dind, d1buf)) {
                for (uint32_t k1 = 0; k1 < ppb; ++k1) {
                    const uint32_t l2 = rd_le32(d1buf + k1 * 4);
                    if (l2 != 0) {
                        if (read_block(l2, d2buf)) {
                            for (uint32_t k2 = 0; k2 < ppb; ++k2) {
                                const uint32_t p = rd_le32(d2buf + k2 * 4);
                                if (p != 0) free_block(p);
                            }
                        }
                        free_block(l2);
                    }
                }
            }
            free_block(dind);
            wr_le32(raw + 40 + 13 * 4, 0);
        }
        const uint32_t tind = rd_le32(raw + 40 + 14 * 4);
        if (tind != 0) {
            static uint8_t t1buf[4096], t2buf[4096], t3buf[4096];
            if (read_block(tind, t1buf)) {
                for (uint32_t k1 = 0; k1 < ppb; ++k1) {
                    const uint32_t t2 = rd_le32(t1buf + k1 * 4);
                    if (t2 != 0) {
                        if (read_block(t2, t2buf)) {
                            for (uint32_t k2 = 0; k2 < ppb; ++k2) {
                                const uint32_t t3 = rd_le32(t2buf + k2 * 4);
                                if (t3 != 0) {
                                    if (read_block(t3, t3buf)) {
                                        for (uint32_t k3 = 0; k3 < ppb; ++k3) {
                                            const uint32_t p = rd_le32(t3buf + k3 * 4);
                                            if (p != 0) free_block(p);
                                        }
                                    }
                                    free_block(t3);
                                }
                            }
                        }
                        free_block(t2);
                    }
                }
            }
            free_block(tind);
            wr_le32(raw + 40 + 14 * 4, 0);
        }
        wr_le32(raw + 4, 0);
        wr_le32(raw + 28, 0);
    }

    uint32_t dir_lookup(uint32_t dir_ino, const char* name, size_t nlen) {
        uint8_t ino_raw[128];
        if (!read_inode(dir_ino, ino_raw)) return 0;
        if ((rd_le16(ino_raw + 0) & 0xF000u) != 0x4000u) return 0;
        const uint32_t dsize = rd_le32(ino_raw + 4);
        const uint32_t nblks = (dsize + block_size - 1) / block_size;
        static uint8_t dbuf[4096];
        for (uint32_t b = 0; b < nblks; ++b) {
            const uint32_t phys = get_inode_block(ino_raw, b);
            if (phys == 0 || !read_block(phys, dbuf)) continue;
            uint32_t off = 0;
            while (off + 8 <= block_size) {
                const uint32_t e_ino = rd_le32(dbuf + off);
                const uint16_t rec_len = rd_le16(dbuf + off + 4);
                const uint8_t e_nlen = dbuf[off + 6];
                if (rec_len < 8 || off + rec_len > block_size) break;
                if (e_ino != 0 && e_nlen == nlen) {
                    bool eq = true;
                    for (size_t i = 0; i < nlen; ++i) {
                        if (static_cast<char>(dbuf[off + 8 + i]) != name[i]) { eq = false; break; }
                    }
                    if (eq) return e_ino;
                }
                off += rec_len;
            }
        }
        return 0;
    }

    bool dir_add_entry(uint32_t dir_ino, uint32_t child_ino, const char* name, size_t nlen, uint8_t ftype) {
        uint8_t ino_raw[128];
        if (!read_inode(dir_ino, ino_raw)) return false;
        const uint32_t need = static_cast<uint32_t>((8 + nlen + 3) & ~static_cast<size_t>(3));
        const uint32_t dsize = rd_le32(ino_raw + 4);
        const uint32_t nblks = (dsize + block_size - 1) / block_size;
        static uint8_t dbuf[4096];
        for (uint32_t b = 0; b < nblks; ++b) {
            const uint32_t phys = get_inode_block(ino_raw, b);
            if (phys == 0 || !read_block(phys, dbuf)) continue;
            uint32_t off = 0;
            while (off + 8 <= block_size) {
                const uint32_t e_ino = rd_le32(dbuf + off);
                const uint16_t rec_len = rd_le16(dbuf + off + 4);
                const uint8_t e_nlen = dbuf[off + 6];
                if (rec_len < 8 || off + rec_len > block_size) break;
                const uint32_t actual = (e_ino == 0) ? 0u : static_cast<uint32_t>((8 + e_nlen + 3) & ~3u);
                if (e_ino == 0 && rec_len >= need) {
                    wr_le32(dbuf + off, child_ino);
                    dbuf[off + 6] = static_cast<uint8_t>(nlen);
                    dbuf[off + 7] = ftype;
                    for (size_t i = 0; i < nlen; ++i) dbuf[off + 8 + i] = static_cast<uint8_t>(name[i]);
                    return write_block(phys, dbuf);
                }
                if (e_ino != 0 && rec_len >= actual + need) {
                    const uint16_t rem = static_cast<uint16_t>(rec_len - actual);
                    wr_le16(dbuf + off + 4, static_cast<uint16_t>(actual));
                    const uint32_t noff = off + actual;
                    wr_le32(dbuf + noff, child_ino);
                    wr_le16(dbuf + noff + 4, rem);
                    dbuf[noff + 6] = static_cast<uint8_t>(nlen);
                    dbuf[noff + 7] = ftype;
                    for (size_t i = 0; i < nlen; ++i) dbuf[noff + 8 + i] = static_cast<uint8_t>(name[i]);
                    return write_block(phys, dbuf);
                }
                off += rec_len;
            }
        }
        // Allocate a new directory block if existing blocks are full.
        const uint32_t nb = alloc_block();
        if (nb == 0) return false;
        if (!set_inode_block(ino_raw, nblks, nb)) { free_block(nb); return false; }
        for (uint32_t k = 0; k < block_size; ++k) dbuf[k] = 0;
        wr_le32(dbuf + 0, child_ino);
        wr_le16(dbuf + 4, static_cast<uint16_t>(block_size));
        dbuf[6] = static_cast<uint8_t>(nlen);
        dbuf[7] = ftype;
        for (size_t i = 0; i < nlen; ++i) dbuf[8 + i] = static_cast<uint8_t>(name[i]);
        if (!write_block(nb, dbuf)) return false;
        wr_le32(ino_raw + 4, dsize + block_size);
        wr_le32(ino_raw + 28, rd_le32(ino_raw + 28) + sec_per_blk);
        return write_inode(dir_ino, ino_raw);
    }

    bool dir_is_empty(uint32_t dir_ino) {
        uint8_t ino_raw[128];
        if (!read_inode(dir_ino, ino_raw)) return true;
        const uint32_t dsize = rd_le32(ino_raw + 4);
        const uint32_t nblks = (dsize + block_size - 1) / block_size;
        static uint8_t dbuf[4096];
        for (uint32_t b = 0; b < nblks; ++b) {
            const uint32_t phys = get_inode_block(ino_raw, b);
            if (phys == 0 || !read_block(phys, dbuf)) continue;
            uint32_t off = 0;
            while (off + 8 <= block_size) {
                const uint32_t eino = rd_le32(dbuf + off);
                const uint16_t rlen = rd_le16(dbuf + off + 4);
                const uint8_t nlen = dbuf[off + 6];
                if (rlen < 8 || off + rlen > block_size) break;
                if (eino != 0) {
                    const bool is_dot = (nlen == 1 && dbuf[off + 8] == '.');
                    const bool is_dotdot = (nlen == 2 && dbuf[off + 8] == '.' && dbuf[off + 9] == '.');
                    if (!is_dot && !is_dotdot) return false;
                }
                off += rlen;
            }
        }
        return true;
    }

    void dir_set_dotdot(uint32_t dir_ino, uint32_t new_parent) {
        uint8_t ino_raw[128];
        if (!read_inode(dir_ino, ino_raw)) return;
        const uint32_t phys = get_inode_block(ino_raw, 0);
        if (phys == 0) return;
        static uint8_t dbuf[4096];
        if (!read_block(phys, dbuf)) return;
        uint32_t off = 0;
        while (off + 8 <= block_size) {
            const uint16_t rlen = rd_le16(dbuf + off + 4);
            const uint8_t nlen = dbuf[off + 6];
            if (rlen < 8 || off + rlen > block_size) break;
            if (nlen == 2 && dbuf[off + 8] == '.' && dbuf[off + 9] == '.') {
                wr_le32(dbuf + off, new_parent);
                write_block(phys, dbuf);
                return;
            }
            off += rlen;
        }
    }

    bool dir_remove_entry(uint32_t dir_ino, const char* name, size_t nlen, uint32_t* removed_ino) {
        uint8_t ino_raw[128];
        if (!read_inode(dir_ino, ino_raw)) return false;
        const uint32_t dsize = rd_le32(ino_raw + 4);
        const uint32_t nblks = (dsize + block_size - 1) / block_size;
        static uint8_t dbuf[4096];
        for (uint32_t b = 0; b < nblks; ++b) {
            const uint32_t phys = get_inode_block(ino_raw, b);
            if (phys == 0 || !read_block(phys, dbuf)) continue;
            uint32_t off = 0;
            uint32_t prev_off = 0xFFFFFFFFu;
            while (off + 8 <= block_size) {
                const uint32_t e_ino = rd_le32(dbuf + off);
                const uint16_t rec_len = rd_le16(dbuf + off + 4);
                const uint8_t e_nlen = dbuf[off + 6];
                if (rec_len < 8 || off + rec_len > block_size) break;
                if (e_ino != 0 && e_nlen == nlen) {
                    bool eq = true;
                    for (size_t i = 0; i < nlen; ++i) {
                        if (static_cast<char>(dbuf[off + 8 + i]) != name[i]) { eq = false; break; }
                    }
                    if (eq) {
                        *removed_ino = e_ino;
                        if (prev_off != 0xFFFFFFFFu) {
                            const uint16_t prev_len = rd_le16(dbuf + prev_off + 4);
                            wr_le16(dbuf + prev_off + 4, static_cast<uint16_t>(prev_len + rec_len));
                        } else {
                            wr_le32(dbuf + off, 0);
                        }
                        return write_block(phys, dbuf);
                    }
                }
                prev_off = off;
                off += rec_len;
            }
        }
        return false;
    }

    int32_t read_link(const uint8_t raw[128], char* out, uint32_t cap) {
        if ((rd_le16(raw) & 0xF000u) != 0xA000u) return abi::kErrInval;
        const uint32_t size = rd_le32(raw + 4);
        const uint32_t count = size < cap ? size : cap;
        if (size <= 60u && rd_le32(raw + 28) == 0) {
            for (uint32_t i = 0; i < count; ++i) out[i] = static_cast<char>(raw[40 + i]);
            return static_cast<int32_t>(count);
        }
        uint32_t copied = 0;
        while (copied < count) {
            const uint32_t phys = get_inode_block(raw, copied / block_size);
            const uint8_t* block = phys != 0 ? cache_get(phys) : nullptr;
            if (!block) return abi::kErrInval;
            const uint32_t remain = count - copied;
            const uint32_t chunk = remain < block_size ? remain : block_size;
            for (uint32_t i = 0; i < chunk; ++i) out[copied + i] = static_cast<char>(block[i]);
            copied += chunk;
        }
        return static_cast<int32_t>(copied);
    }

    uint32_t resolve_path(const char* rel, size_t rlen, bool follow_final = true,
                          uint32_t start_ino = kExt2RootIno, int depth = 0) {
        if (depth > 8) return 0;
        uint32_t cur = start_ino;
        size_t p = 0;
        while (p < rlen) {
            while (p < rlen && rel[p] == '/') ++p;
            if (p >= rlen) break;
            size_t start = p;
            while (p < rlen && rel[p] != '/') ++p;
            const uint32_t parent = cur;
            cur = dir_lookup(parent, rel + start, p - start);
            if (cur == 0) return 0;
            uint8_t sraw[128];
            if ((p < rlen || follow_final) && read_inode(cur, sraw) && (rd_le16(sraw) & 0xF000u) == 0xA000u) {
                char target[128];
                const int32_t tlen = read_link(sraw, target, sizeof(target));
                if (tlen <= 0 || static_cast<uint32_t>(tlen) >= sizeof(target)) return 0;
                const char* tp = target;
                size_t tl = static_cast<size_t>(tlen);
                const uint32_t target_root = tp[0] == '/' ? kExt2RootIno : parent;
                if (tl >= 5 && tp[0] == '/' && tp[1] == 'e' && tp[2] == 'x' && tp[3] == 't' && tp[4] == '2' &&
                    (tl == 5 || tp[5] == '/')) {
                    tp += 5;
                    tl -= 5;
                }
                cur = resolve_path(tp, tl, true, target_root, depth + 1);
                if (cur == 0) return 0;
            }
        }
        return cur;
    }

    bool fsync_all() {
        if (sb_gd_dirty) {
            flush_super_and_gd();
        }
        const size_t nslots = cache_slot_count ? cache_slot_count : 1u;
        for (size_t i = 0; i < nslots; ++i) {
            if (cache_valid[i] && cache_dirty[i]) {
                blk_io_direct_slot(true, cache_blk[i], i);
                cache_dirty[i] = false;
            }
        }
        if (!g_use_mem_disk) {
            abi::Sqe sync = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd), 0, 0, 0, 302);
            sync.aux[1] = 0;
            while (usr::ring_call(*ring, sync) == abi::kErrAgain) {}
        }
        return true;
    }

    bool resolve_parent(const char* rel, size_t rlen, uint32_t* parent_ino,
                        const char** leaf, size_t* leaf_len) {
        while (rlen > 0 && rel[rlen - 1] == '/') --rlen;
        if (rlen == 0) return false;
        size_t last_slash = rlen;
        for (size_t i = 0; i < rlen; ++i) {
            if (rel[i] == '/') last_slash = i;
        }
        if (last_slash == rlen) {
            *parent_ino = kExt2RootIno;
            *leaf = rel;
            *leaf_len = rlen;
            return true;
        }
        *parent_ino = resolve_path(rel, last_slash);
        if (*parent_ino == 0) return false;
        *leaf = rel + last_slash + 1;
        *leaf_len = rlen - last_slash - 1;
        return *leaf_len > 0;
    }

    void format_mem_fallback() {
        if (!g_mem_disk) {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
            const uintptr_t mva = 0x0000001000200000ULL;
#else
            const uintptr_t mva = 0x10200000U;
#endif
            abi::Sqe msq = usr::make_sqe(abi::OpCode::kMap, 0, mva, kMemDiskBlocks * 1024u,
                                         abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 314);
            if (usr::ring_call(*ring, msq) != 0) return;
            g_mem_disk = reinterpret_cast<uint8_t*>(mva);
        }
        g_use_mem_disk = true;
        for (size_t i = 0; i < kMemDiskBlocks * 1024u; ++i) g_mem_disk[i] = 0;
        // Build a valid 128-block (128 KiB, 1 KiB block size) ext2 rev 1 filesystem in g_mem_disk:
        // Block 1: superblock, Block 2: group desc, Block 3: block bitmap, Block 4: inode bitmap,
        // Blocks 5..8: inode table (32 inodes x 128B), Block 9: root dir, Block 10: /etc dir, Block 11: /etc/hello.txt
        uint8_t* sb = g_mem_disk + 1024;
        wr_le32(sb + 0, 32);              // s_inodes_count
        wr_le32(sb + 4, kMemDiskBlocks);  // s_blocks_count
        wr_le32(sb + 12, kMemDiskBlocks - 12); // s_free_blocks_count
        wr_le32(sb + 16, 32 - 12);        // s_free_inodes_count
        wr_le32(sb + 20, 1);              // s_first_data_block
        wr_le32(sb + 24, 0);              // s_log_block_size (1024B)
        wr_le32(sb + 32, kMemDiskBlocks); // s_blocks_per_group
        wr_le32(sb + 40, 32);             // s_inodes_per_group
        wr_le16(sb + 56, kExt2Magic);     // s_magic
        wr_le32(sb + 76, 1);              // s_rev_level
        wr_le32(sb + 84, 11);             // s_first_ino
        wr_le16(sb + 88, 128);            // s_inode_size

        uint8_t* gd = g_mem_disk + 2 * 1024;
        wr_le32(gd + 0, 3);               // bg_block_bitmap
        wr_le32(gd + 4, 4);               // bg_inode_bitmap
        wr_le32(gd + 8, 5);               // bg_inode_table
        wr_le16(gd + 12, static_cast<uint16_t>(kMemDiskBlocks - 12));
        wr_le16(gd + 14, 32 - 12);
        wr_le16(gd + 16, 2);              // bg_used_dirs_count (root + /etc)

        // Mark blocks 1..11 used in block bitmap (bits 0..10).
        uint8_t* bbm = g_mem_disk + 3 * 1024;
        bbm[0] = 0xFF; bbm[1] = 0x07;
        // Mark inodes 1..12 used in inode bitmap (bits 0..11).
        uint8_t* ibm = g_mem_disk + 4 * 1024;
        ibm[0] = 0xFF; ibm[1] = 0x0F;

        auto ino_ptr = [&](uint32_t ino) -> uint8_t* { return g_mem_disk + 5 * 1024 + (ino - 1) * 128; };
        // Inode 2: / (root dir, block 9)
        uint8_t* r = ino_ptr(2);
        wr_le16(r + 0, 0x41ED); wr_le32(r + 4, 1024); wr_le16(r + 26, 3); wr_le32(r + 28, 2); wr_le32(r + 40, 9);
        uint8_t* rdir = g_mem_disk + 9 * 1024;
        wr_le32(rdir + 0, 2); wr_le16(rdir + 4, 12); rdir[6] = 1; rdir[7] = 2; rdir[8] = '.';
        wr_le32(rdir + 12, 2); wr_le16(rdir + 16, 12); rdir[18] = 2; rdir[19] = 2; rdir[20] = '.'; rdir[21] = '.';
        wr_le32(rdir + 24, 11); wr_le16(rdir + 28, 1000); rdir[30] = 3; rdir[31] = 2;
        rdir[32] = 'e'; rdir[33] = 't'; rdir[34] = 'c';

        // Inode 11: /etc (dir, block 10)
        uint8_t* e = ino_ptr(11);
        wr_le16(e + 0, 0x41ED); wr_le32(e + 4, 1024); wr_le16(e + 26, 2); wr_le32(e + 28, 2); wr_le32(e + 40, 10);
        uint8_t* edir = g_mem_disk + 10 * 1024;
        wr_le32(edir + 0, 11); wr_le16(edir + 4, 12); edir[6] = 1; edir[7] = 2; edir[8] = '.';
        wr_le32(edir + 12, 2); wr_le16(edir + 16, 12); edir[18] = 2; edir[19] = 2; edir[20] = '.'; edir[21] = '.';
        wr_le32(edir + 24, 12); wr_le16(edir + 28, 1000); edir[30] = 9; edir[31] = 1;
        static constexpr char kHn[] = "hello.txt";
        for (size_t i = 0; i < 9; ++i) edir[32 + i] = static_cast<uint8_t>(kHn[i]);

        // Inode 12: /etc/hello.txt (file, block 11)
        static constexpr char kHello[] = "hello from real Linux ext2!";
        uint8_t* f = ino_ptr(12);
        wr_le16(f + 0, 0x81A4); wr_le32(f + 4, sizeof(kHello) - 1); wr_le16(f + 26, 1); wr_le32(f + 28, 2); wr_le32(f + 40, 11);
        uint8_t* fdat = g_mem_disk + 11 * 1024;
        for (size_t i = 0; i < sizeof(kHello) - 1; ++i) fdat[i] = static_cast<uint8_t>(kHello[i]);
    }

    bool try_tftp_ramdisk() {
        int32_t tfd = abi::kErrNoEnt;
        for (int tries = 0; tries < 200 && tfd < 0; ++tries) {
            tfd = usr::p9_open(*ring, "/net/tftp", abi::kOpenRead | abi::kOpenWrite);
            if (tfd < 0) {
                usr::ring_call(*ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 309));
            }
        }
        if (tfd < 0) return false;
        static constexpr char kImgName[] = "ext2-net.img";
        abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(tfd),
                                    reinterpret_cast<uintptr_t>(kImgName), sizeof(kImgName) - 1, 0, 310);
        int32_t wres = abi::kErrAgain;
        while (wres == abi::kErrAgain) wres = usr::ring_call(*ring, wr);
        if (wres <= 0) {
            usr::ring_call(*ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(tfd), 0, 0, 0, 311));
            return false;
        }
        // First synchronous read blocks until net-srv finishes TFTP RRQ download.
        abi::Sqe rd0 = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(tfd), 0, 1024u, 0, 313);
        rd0.flags = abi::kSqeFlagShm;
        rd0.aux[0] = shm_id;
        rd0.offset = 0;
        rd0.aux[1] = 0;
        int32_t rn0 = abi::kErrAgain;
        while (rn0 == abi::kErrAgain) rn0 = usr::ring_call(*ring, rd0);
        if (rn0 <= 0) {
            usr::ring_call(*ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(tfd), 0, 0, 0, 311));
            return false;
        }
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
        const uintptr_t tva = 0x0000001000180000ULL;
#else
        const uintptr_t tva = 0x10180000U;
#endif
        abi::Sqe msq = usr::make_sqe(abi::OpCode::kMap, 0, tva, kTftpDiskBlocks * 1024u,
                                     abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 312);
        if (usr::ring_call(*ring, msq) != 0) {
            usr::ring_call(*ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(tfd), 0, 0, 0, 311));
            return false;
        }
        auto* ram = reinterpret_cast<uint8_t*>(tva);
        for (int32_t i = 0; i < rn0; ++i) ram[static_cast<uint32_t>(i)] = static_cast<uint8_t>(shm_buf[i]);
        uint32_t off = static_cast<uint32_t>(rn0);
        while (off < kTftpDiskBlocks * 1024u) {
            uint32_t chunk = kTftpDiskBlocks * 1024u - off;
            if (chunk > 1024u) chunk = 1024u;
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(tfd), 0, chunk, 0, 313);
            rd.flags = abi::kSqeFlagShm;
            rd.aux[0] = shm_id;
            rd.offset = 0;
            rd.aux[1] = off;
            int32_t rn = abi::kErrAgain;
            while (rn == abi::kErrAgain) rn = usr::ring_call(*ring, rd);
            if (rn <= 0) break;
            for (int32_t i = 0; i < rn; ++i) ram[off + static_cast<uint32_t>(i)] = static_cast<uint8_t>(shm_buf[i]);
            off += static_cast<uint32_t>(rn);
        }
        usr::ring_call(*ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(tfd), 0, 0, 0, 311));
        if (off < 2048u || rd_le16(ram + 1024 + 56) != kExt2Magic) return false;
        g_tftp_disk = ram;
        g_use_mem_disk = true;
        return true;
    }

    bool mount() {
        bool ok = blk_read_sector(*ring, blk_fd, shm_id, shm_buf, 2, sb_raw) &&
                  blk_read_sector(*ring, blk_fd, shm_id, shm_buf, 3, sb_raw + 512) &&
                  rd_le16(sb_raw + 56) == kExt2Magic;
        if (!ok) {
            if (!try_tftp_ramdisk()) {
                format_mem_fallback();
            }
            blk_read_sector(*ring, blk_fd, shm_id, shm_buf, 2, sb_raw);
            blk_read_sector(*ring, blk_fd, shm_id, shm_buf, 3, sb_raw + 512);
        }
        inodes_count      = rd_le32(sb_raw + 0);
        blocks_count      = rd_le32(sb_raw + 4);
        free_blocks_count = rd_le32(sb_raw + 12);
        free_inodes_count = rd_le32(sb_raw + 16);
        first_data_block  = rd_le32(sb_raw + 20);
        const uint32_t log_bs = rd_le32(sb_raw + 24);
        if (log_bs > 2u) return false; // support 1 KiB, 2 KiB, 4 KiB blocks
        block_size        = 1024u << log_bs;
        sec_per_blk       = block_size / 512u;
        cache_slot_count  = 16384u / block_size;
        if (cache_slot_count > kMaxCacheSlots) cache_slot_count = kMaxCacheSlots;
        blocks_per_group  = rd_le32(sb_raw + 32);
        inodes_per_group  = rd_le32(sb_raw + 40);
        if (blocks_per_group == 0 || inodes_per_group == 0) return false;
        const uint32_t rev = rd_le32(sb_raw + 76);
        inode_size        = (rev >= 1) ? rd_le16(sb_raw + 88) : 128u;
        if (inode_size < 128) inode_size = 128;
        feature_incompat  = (rev >= 1) ? rd_le32(sb_raw + 96) : 0u;
        is_ext4           = (feature_incompat & 0x40u) != 0; // EXT4_FEATURE_INCOMPAT_EXTENTS
        desc_size         = ((feature_incompat & 0x80u) != 0) ? rd_le16(sb_raw + 254) : 32u;
        if (desc_size < 32u) desc_size = 32u;
        if (desc_size > 64u) desc_size = 64u;
        const uint32_t data_blks = (blocks_count > first_data_block) ? (blocks_count - first_data_block) : 1u;
        num_groups = (data_blks + blocks_per_group - 1u) / blocks_per_group;
        const uint32_t max_groups = block_size / desc_size;
        if (num_groups == 0) num_groups = 1u;
        if (num_groups > max_groups) num_groups = max_groups;
        sb_gd_dirty = false;

        const uint32_t gd_blk = (block_size == 1024u) ? 2u : 1u;
        if (!read_block(gd_blk, gd_raw)) return false;
        bg_block_bitmap = gd_block_bitmap(0);
        bg_inode_bitmap = gd_inode_bitmap(0);
        bg_inode_table  = gd_inode_table(0);
        bg_free_blocks  = gd_free_blocks(0);
        bg_free_inodes  = gd_free_inodes(0);
        bg_used_dirs    = gd_used_dirs(0);
        return true;
    }
};

struct OpenFid {
    bool used;
    bool writable;
    uint32_t ino;
};

struct ClientChain {
    bool active;
    uint32_t client_id;
    uint32_t fid;
    int32_t err;
};

constexpr size_t kMaxFids = 16;
constexpr size_t kMaxChains = 16;
constexpr uint32_t kCtlFid = kMaxFids + 1;
constexpr uint32_t kStatFsFid = kMaxFids + 2;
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

bool is_dot_or_dotdot(const char* s, size_t n) {
    return (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.');
}


} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    const int32_t shm_id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 16384, 0, 100));
    char* shm_buf = reinterpret_cast<char*>(ext2_shm_va());
    if (shm_id > 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(shm_id),
                                           ext2_shm_va(), 16384, 0, 101));
    }

    // Prefer MBR-discovered partition /dev/blk0p2 (zero hardcoded LBA!); fall back to /dev/blk0.
    int32_t blk_fd = usr::p9_open(ring, "/dev/blk0p2", abi::kOpenRead | abi::kOpenWrite);
    if (blk_fd >= 0) {
        g_ext2_base_sector = 0u;
    } else {
        g_ext2_base_sector = kExt2BaseSector;
        while (blk_fd < 0) {
            blk_fd = usr::p9_open(ring, "/dev/blk0", abi::kOpenRead | abi::kOpenWrite);
        }
    }

    static Ext2Fs fs{};
    fs.ring = &ring;
    fs.blk_fd = blk_fd;
    fs.shm_id = static_cast<uint32_t>(shm_id);
    fs.shm_buf = shm_buf;
    fs.mount();

    static constexpr char kExt2Root[] = "/ext2";
    // op_flags=3: bit 0 = prefix mount, bit 1 = supports batched linked IPC chains
    const int32_t ep_root = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kExt2Root),
                                                               sizeof(kExt2Root) - 1, 3, 102));

    abi::IpcMsg msg;
    for (;;) {
        const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcRecv,
                                                             static_cast<uint32_t>(ep_root),
                                                             reinterpret_cast<uintptr_t>(&msg),
                                                             sizeof(msg), 0, 103));
        if (r <= 0) continue;

        int32_t reply_status = abi::kErrOk;
        const uint32_t op = msg.op;
        const bool is_linked = (msg.reserved & abi::kIpcFlagLink) != 0;
        const bool use_last_fid = (msg.reserved & abi::kIpcFlagLastFid) != 0;
        ClientChain* ch = (is_linked || use_last_fid) ? get_client_chain(msg.client_id, true) : nullptr;
        if (use_last_fid) {
            msg.fid = ch ? ch->fid : 0u;
        }

        char* client_page = usr::map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len);
        if (ch && ch->err < 0) {
            if (op == static_cast<uint32_t>(abi::OpCode::kClose) && use_last_fid &&
                ch->fid > 0 && ch->fid <= kMaxFids) {
                g_fids[ch->fid - 1].used = false;
                ch->fid = 0;
            }
            reply_status = ch->err;
        } else if (msg.shm_id && !client_page) {
            reply_status = abi::kErrInval;
        } else if (op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
            const char* rel = msg.data;
            const size_t rlen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            const bool exclusive = (msg.file_offset & (abi::kOpenCreate | abi::kOpenExclusive)) ==
                                   (abi::kOpenCreate | abi::kOpenExclusive);
            if (exclusive && fs.resolve_path(rel, rlen, false) != 0) {
                reply_status = abi::kErrExists;
            } else if (rlen == 4 && rel[0] == '.' && rel[1] == 'c' && rel[2] == 't' && rel[3] == 'l') {
                reply_status = exclusive ? abi::kErrExists : static_cast<int32_t>(kCtlFid);
            } else if (rlen == 7 && rel[0] == '.' && rel[1] == 's' && rel[2] == 't' && rel[3] == 'a' &&
                       rel[4] == 't' && rel[5] == 'f' && rel[6] == 's') {
                reply_status = exclusive ? abi::kErrExists : static_cast<int32_t>(kStatFsFid);
            } else {
                uint32_t ino = fs.resolve_path(rel, rlen);
                bool existed = (ino != 0);
                if (ino == 0 && (msg.file_offset & abi::kOpenCreate) != 0) {
                    uint32_t parent_ino = 0;
                    const char* leaf = nullptr;
                    size_t leaf_len = 0;
                    if (fs.resolve_parent(rel, rlen, &parent_ino, &leaf, &leaf_len)) {
                        const uint32_t nino = fs.alloc_inode();
                        if (nino != 0) {
                            uint8_t raw[128]{};
                            const uint32_t now = read_rtc_epoch(ring);
                            wr_le16(raw, 0x8000u | abi::creation_mode(msg.file_offset, 0644u));
                            wr_le16(raw + 2, msg.client_uid);
                            wr_le16(raw + 24, msg.client_gid);
                            wr_le32(raw + 8, now);     // i_atime
                            wr_le32(raw + 12, now);    // i_ctime
                            wr_le32(raw + 16, now);    // i_mtime
                            wr_le16(raw + 26, 1u);     // i_links_count = 1
                            if (fs.is_ext4) Ext2Fs::ext4_init_inode_extents(raw);
                            if (fs.write_inode(nino, raw) &&
                                fs.dir_add_entry(parent_ino, nino, leaf, leaf_len, 1u)) {
                                ino = nino;
                            } else {
                                fs.free_inode(nino);
                            }
                        }
                    }
                }
                if (ino == 0) {
                    reply_status = abi::kErrNoEnt;
                } else {
                    bool perm_ok = true;
                    if (existed && (msg.file_offset & abi::kOpenWrite) != 0) {
                        uint8_t praw[128];
                        if (fs.read_inode(ino, praw)) {
                            const uint16_t pmode = rd_le16(praw + 0);
                            if ((pmode & 0xF000u) == 0x8000u && (pmode & 0222u) == 0u) {
                                perm_ok = false;
                            }
                        }
                    }
                    if (!perm_ok) {
                        reply_status = abi::kErrPerm;
                    } else {
                        // O_TRUNC on existing regular file: free data blocks and reset size to 0.
                        if ((msg.file_offset & abi::kOpenTrunc) != 0 && (msg.file_offset & abi::kOpenWrite) != 0) {
                            uint8_t traw[128];
                            if (fs.read_inode(ino, traw) && (rd_le16(traw + 0) & 0xF000u) == 0x8000u) {
                                fs.free_inode_blocks(traw);
                                fs.write_inode(ino, traw);
                            }
                        }
                        int32_t slot = -1;
                        for (size_t i = 0; i < kMaxFids; ++i) {
                            if (!g_fids[i].used) { slot = static_cast<int32_t>(i); break; }
                        }
                        if (slot < 0) {
                            reply_status = abi::kErrNoMem;
                        } else {
                            g_fids[slot].used = true;
                            g_fids[slot].writable = (msg.file_offset & abi::kOpenWrite) != 0;
                            g_fids[slot].ino = ino;
                            reply_status = slot + 1; // 1-based fid
                        }
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            const uint32_t fid = msg.fid;
            if (msg.shm_id == 0 || !client_page) {
                reply_status = abi::kErrInval;
            } else if (fid == kStatFsFid) {
                char sbuf[96]{};
                size_t sp = 0;
                const uint32_t used_b = (fs.blocks_count >= fs.free_blocks_count) ? (fs.blocks_count - fs.free_blocks_count) : 0u;
                const uint32_t used_i = (fs.inodes_count >= fs.free_inodes_count) ? (fs.inodes_count - fs.free_inodes_count) : 0u;
                sp = usr::append_str(sbuf, sp, "blocks=");
                sp = usr::append_uint(sbuf, sp, used_b);
                sbuf[sp++] = '/';
                sp = usr::append_uint(sbuf, sp, fs.blocks_count);
                sp = usr::append_str(sbuf, sp, " inodes=");
                sp = usr::append_uint(sbuf, sp, used_i);
                sbuf[sp++] = '/';
                sp = usr::append_uint(sbuf, sp, fs.inodes_count);
                sp = usr::append_str(sbuf, sp, " blksize=");
                sp = usr::append_uint(sbuf, sp, fs.block_size);
                sbuf[sp++] = '\n';
                sbuf[sp] = '\0';
                const size_t n = (msg.len < sp) ? msg.len : sp;
                char* dst = client_page;
                if (dst) {
                    for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = sbuf[i];
                    if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                }
                reply_status = static_cast<int32_t>(n);
            } else if (fid == kCtlFid) {
                const size_t rlen = usr::cstr_len(g_ctl_resp);
                const size_t n = (msg.len < rlen) ? msg.len : rlen;
                char* dst = client_page;
                if (dst) {
                    for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = g_ctl_resp[i];
                    if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                }
                reply_status = static_cast<int32_t>(n);
            } else if (fid == 0 || fid > kMaxFids || !g_fids[fid - 1].used) {
                reply_status = abi::kErrBadFd;
            } else {
                uint8_t ino_raw[128];
                if (!fs.read_inode(g_fids[fid - 1].ino, ino_raw)) {
                    reply_status = abi::kErrNoEnt;
                } else {
                    const uint16_t mode = rd_le16(ino_raw + 0);
                    char* dst = client_page;
                    if ((mode & 0xF000u) == 0x4000u) {
                        // Directory listing.
                        static char lbuf[2048];
                        size_t lpos = 0;
                        const uint32_t dsize = rd_le32(ino_raw + 4);
                        const uint32_t nblks = (dsize + fs.block_size - 1) / fs.block_size;
                        static uint8_t dbuf[4096];
                        for (uint32_t b = 0; b < nblks; ++b) {
                            const uint32_t phys = fs.get_inode_block(ino_raw, b);
                            if (phys == 0 || !fs.read_block(phys, dbuf)) continue;
                            uint32_t off = 0;
                            while (off + 8 <= fs.block_size) {
                                const uint32_t e_ino = rd_le32(dbuf + off);
                                const uint16_t rec_len = rd_le16(dbuf + off + 4);
                                const uint8_t e_nlen = dbuf[off + 6];
                                const uint8_t ftype = dbuf[off + 7];
                                if (rec_len < 8 || off + rec_len > fs.block_size) break;
                                if (e_ino != 0 && e_nlen > 0 &&
                                    !(e_nlen == 1 && dbuf[off + 8] == '.') &&
                                    !(e_nlen == 2 && dbuf[off + 8] == '.' && dbuf[off + 9] == '.')) {
                                    if (lpos > 0 && lpos + 1 < sizeof(lbuf)) lbuf[lpos++] = ' ';
                                    for (uint8_t k = 0; k < e_nlen && lpos + 2 < sizeof(lbuf); ++k) {
                                        lbuf[lpos++] = static_cast<char>(dbuf[off + 8 + k]);
                                    }
                                    if (ftype == 2 && lpos + 1 < sizeof(lbuf)) lbuf[lpos++] = '/';
                                }
                                off += rec_len;
                            }
                        }
                        lbuf[lpos] = '\0';
                        const size_t n = (lpos < msg.len) ? lpos : msg.len;
                        if (dst) {
                            for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = lbuf[i];
                            if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                        }
                        reply_status = static_cast<int32_t>(n);
                    } else {
                        // Regular file read from offset msg.file_offset (single copy: SHM cache -> client SHM).
                        const uint32_t fsize = rd_le32(ino_raw + 4);
                        const uint32_t foff = msg.file_offset;
                        size_t to_read = (foff < fsize) ? (fsize - foff) : 0u;
                        if (to_read > msg.len) to_read = msg.len;
                        size_t copied = 0;
                        while (copied < to_read) {
                            const uint32_t cur = foff + static_cast<uint32_t>(copied);
                            const uint32_t lbn = cur / fs.block_size;
                            const uint32_t boff = cur % fs.block_size;
                            size_t chunk = fs.block_size - boff;
                            if (chunk > to_read - copied) chunk = to_read - copied;
                            const uint32_t phys = fs.get_inode_block(ino_raw, lbn);
                            const uint8_t* cblk = (phys != 0) ? fs.cache_get(phys) : nullptr;
                            if (cblk && dst) {
                                for (size_t i = 0; i < chunk; ++i) {
                                    dst[msg.shm_offset + copied + i] = static_cast<char>(cblk[boff + i]);
                                }
                            } else if (dst) {
                                for (size_t i = 0; i < chunk; ++i) dst[msg.shm_offset + copied + i] = 0;
                            }
                            copied += chunk;
                        }
                        if (dst && copied < msg.len) dst[msg.shm_offset + copied] = '\0';
                        reply_status = static_cast<int32_t>(copied);
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
            const uint32_t fid = msg.fid;
            if (fid == kCtlFid) {
                const char* src = client_page ? client_page + msg.shm_offset : msg.data;
                const size_t avail_len = client_page ? msg.len : sizeof(msg.data);
                char cmd[128]{};
                size_t clen = (msg.len < avail_len) ? msg.len : avail_len;
                if (clen > sizeof(cmd) - 1) clen = sizeof(cmd) - 1;
                for (size_t i = 0; i < clen; ++i) cmd[i] = src[i];
                while (clen > 0 && (cmd[clen - 1] == '\n' || cmd[clen - 1] == '\r')) --clen;
                cmd[clen] = '\0';
                bool ok_ctl = false;
                bool custom_resp = false;
                if (clen >= 4 && cmd[0] == 's' && cmd[1] == 'y' && cmd[2] == 'n' && cmd[3] == 'c') {
                    ok_ctl = fs.fsync_all();
                } else if (clen > 9 && __builtin_memcmp(cmd, "readlink ", 9) == 0) {
                    const uint32_t ino = fs.resolve_path(cmd + 9, clen - 9, false);
                    uint8_t raw[128];
                    if (ino && fs.read_inode(ino, raw) && rd_le32(raw + 4) < sizeof(g_ctl_resp)) {
                        const int32_t n = fs.read_link(raw, g_ctl_resp, sizeof(g_ctl_resp) - 1);
                        if (n > 0) {
                            g_ctl_resp[n] = '\0';
                            ok_ctl = custom_resp = true;
                        }
                    }
                } else if (clen > 8 && cmd[0] == 's' && cmd[1] == 'y' && cmd[2] == 'm' &&
                           cmd[3] == 'l' && cmd[4] == 'i' && cmd[5] == 'n' && cmd[6] == 'k' && cmd[7] == ' ') {
                    const char* p = cmd + 8;
                    const char* sp = p;
                    while (*sp && *sp != ' ') ++sp;
                    if (*sp == ' ' && sp[1] != '\0') {
                        const size_t llen = static_cast<size_t>(sp - p);
                        const char* tgt = sp + 1;
                        const size_t tlen = usr::cstr_len(tgt);
                        uint32_t parent_ino = 0;
                        const char* leaf = nullptr;
                        size_t leaf_len = 0;
                        if (tlen > 0 && fs.resolve_parent(p, llen, &parent_ino, &leaf, &leaf_len) &&
                            fs.dir_lookup(parent_ino, leaf, leaf_len) == 0) {
                            const uint32_t nino = fs.alloc_inode();
                            if (nino != 0) {
                                uint8_t raw[128]{};
                                const uint32_t now = read_rtc_epoch(ring);
                                wr_le16(raw + 0, 0xA1FFu); // S_IFLNK | 0777
                                wr_le32(raw + 4, static_cast<uint32_t>(tlen));
                                wr_le32(raw + 8, now);
                                wr_le32(raw + 12, now);
                                wr_le32(raw + 16, now);
                                wr_le16(raw + 26, 1u);
                                bool data_ok = true;
                                if (tlen <= 60u) {
                                    for (size_t k = 0; k < tlen; ++k) raw[40 + k] = static_cast<uint8_t>(tgt[k]);
                                } else {
                                    const uint32_t blk = fs.alloc_block();
                                    if (blk == 0) {
                                        data_ok = false;
                                    } else {
                                        static uint8_t sblk[4096];
                                        for (uint32_t k = 0; k < fs.block_size; ++k) sblk[k] = 0;
                                        for (size_t k = 0; k < tlen && k < fs.block_size; ++k) sblk[k] = static_cast<uint8_t>(tgt[k]);
                                        data_ok = fs.write_block(blk, sblk);
                                        wr_le32(raw + 28, fs.sec_per_blk);
                                        wr_le32(raw + 40, blk);
                                    }
                                }
                                if (data_ok && fs.write_inode(nino, raw) &&
                                    fs.dir_add_entry(parent_ino, nino, leaf, leaf_len, 7u)) {
                                    ok_ctl = true;
                                } else {
                                    fs.free_inode(nino);
                                }
                            }
                        }
                    }
                } else if (clen > 6 && cmd[0] == 'c' && cmd[1] == 'h' && cmd[2] == 'm' &&
                           cmd[3] == 'o' && cmd[4] == 'd' && cmd[5] == ' ') {
                    const char* p = cmd + 6;
                    uint16_t perm = 0;
                    while (*p >= '0' && *p <= '7') {
                        perm = static_cast<uint16_t>((perm << 3) | static_cast<uint16_t>(*p - '0'));
                        ++p;
                    }
                    while (*p == ' ') ++p;
                    if (*p != '\0') {
                        const uint32_t ino = fs.resolve_path(p, usr::cstr_len(p));
                        uint8_t raw[128];
                        if (ino != 0 && fs.read_inode(ino, raw)) {
                            const uint16_t cur_mode = rd_le16(raw + 0);
                            wr_le16(raw + 0, static_cast<uint16_t>((cur_mode & 0xF000u) | (perm & 0x0FFFu)));
                            wr_le32(raw + 12, read_rtc_epoch(ring));
                            ok_ctl = fs.write_inode(ino, raw);
                        }
                    }
                } else if (clen > 6 && cmd[0] == 't' && cmd[1] == 'o' && cmd[2] == 'u' &&
                           cmd[3] == 'c' && cmd[4] == 'h' && cmd[5] == ' ') {
                    const char* p = cmd + 6;
                    while (*p == ' ') ++p;
                    if (*p != '\0') {
                        const size_t plen = usr::cstr_len(p);
                        uint32_t ino = fs.resolve_path(p, plen);
                        const uint32_t now = read_rtc_epoch(ring);
                        if (ino == 0) {
                            uint32_t parent_ino = 0;
                            const char* leaf = nullptr;
                            size_t leaf_len = 0;
                            if (fs.resolve_parent(p, plen, &parent_ino, &leaf, &leaf_len)) {
                                const uint32_t nino = fs.alloc_inode();
                                if (nino != 0) {
                                    uint8_t raw[128]{};
                                    wr_le16(raw + 0, 0x81A4u);
                                    wr_le32(raw + 8, now);
                                    wr_le32(raw + 12, now);
                                    wr_le32(raw + 16, now);
                                    wr_le16(raw + 26, 1u);
                                    if (fs.write_inode(nino, raw) &&
                                        fs.dir_add_entry(parent_ino, nino, leaf, leaf_len, 1u)) {
                                        ok_ctl = true;
                                    } else {
                                        fs.free_inode(nino);
                                    }
                                }
                            }
                        } else {
                            uint8_t raw[128];
                            if (fs.read_inode(ino, raw)) {
                                wr_le32(raw + 8, now);
                                wr_le32(raw + 12, now);
                                wr_le32(raw + 16, now);
                                ok_ctl = fs.write_inode(ino, raw);
                            }
                        }
                    }
                } else if (clen > 5 && cmd[0] == 'l' && cmd[1] == 'i' && cmd[2] == 'n' &&
                           cmd[3] == 'k' && cmd[4] == ' ') {
                    const char* p = cmd + 5;
                    while (*p == ' ') ++p;
                    const char* sp = p;
                    while (*sp && *sp != ' ') ++sp;
                    if (*sp == ' ' && sp[1] != '\0') {
                        const size_t slen = static_cast<size_t>(sp - p);
                        const char* dst = sp + 1;
                        while (*dst == ' ') ++dst;
                        const size_t dlen = usr::cstr_len(dst);
                        const uint32_t sino = fs.resolve_path(p, slen);
                        uint32_t dp = 0;
                        const char* dleaf = nullptr;
                        size_t dleaf_len = 0;
                        uint8_t sraw[128];
                        if (sino != 0 && dlen > 0 && fs.read_inode(sino, sraw) &&
                            (rd_le16(sraw + 0) & 0xF000u) != 0x4000u &&
                            fs.resolve_parent(dst, dlen, &dp, &dleaf, &dleaf_len) &&
                            fs.dir_lookup(dp, dleaf, dleaf_len) == 0) {
                            const uint8_t ft = ((rd_le16(sraw + 0) & 0xF000u) == 0xA000u) ? 7u : 1u;
                            if (fs.dir_add_entry(dp, sino, dleaf, dleaf_len, ft)) {
                                wr_le16(sraw + 26, static_cast<uint16_t>(rd_le16(sraw + 26) + 1u));
                                wr_le32(sraw + 12, read_rtc_epoch(ring));
                                ok_ctl = fs.write_inode(sino, sraw);
                            }
                        }
                    }
                } else if (clen > 5 && cmd[0] == 's' && cmd[1] == 't' && cmd[2] == 'a' &&
                           cmd[3] == 't' && cmd[4] == ' ') {
                    const char* p = cmd + 5;
                    while (*p == ' ') ++p;
                    if (*p != '\0') {
                        const uint32_t ino = fs.resolve_path(p, usr::cstr_len(p));
                        uint8_t raw[128];
                        if (ino != 0 && fs.read_inode(ino, raw)) {
                            const uint16_t mode = rd_le16(raw + 0) & 0x0FFFu;
                            const uint32_t size = rd_le32(raw + 4);
                            const uint32_t mtime = rd_le32(raw + 16);
                            const uint16_t nlink = rd_le16(raw + 26);
                            size_t rp = usr::append_str(g_ctl_resp, 0, "mode=0");
                            g_ctl_resp[rp++] = static_cast<char>('0' + ((mode >> 9) & 7u));
                            g_ctl_resp[rp++] = static_cast<char>('0' + ((mode >> 6) & 7u));
                            g_ctl_resp[rp++] = static_cast<char>('0' + ((mode >> 3) & 7u));
                            g_ctl_resp[rp++] = static_cast<char>('0' + (mode & 7u));
                            rp = usr::append_str(g_ctl_resp, rp, " ino=");
                            rp = usr::append_uint(g_ctl_resp, rp, ino);
                            rp = usr::append_str(g_ctl_resp, rp, " nlink=");
                            rp = usr::append_uint(g_ctl_resp, rp, nlink);
                            rp = usr::append_str(g_ctl_resp, rp, " size=");
                            rp = usr::append_uint(g_ctl_resp, rp, size);
                            rp = usr::append_str(g_ctl_resp, rp, " mtime=");
                            rp = usr::append_uint(g_ctl_resp, rp, mtime);
                            g_ctl_resp[rp++] = '\n';
                            g_ctl_resp[rp] = '\0';
                            ok_ctl = true;
                            custom_resp = true;
                        }
                    }
                }
                if (!custom_resp) {
                    g_ctl_resp[0] = ok_ctl ? 'o' : 'e';
                    g_ctl_resp[1] = ok_ctl ? 'k' : 'r';
                    g_ctl_resp[2] = ok_ctl ? '\n' : 'r';
                    g_ctl_resp[3] = ok_ctl ? '\0' : '\n';
                    g_ctl_resp[4] = '\0';
                }
                reply_status = ok_ctl ? static_cast<int32_t>(msg.len) : abi::kErrInval;
            } else if (fid == 0 || fid > kMaxFids || !g_fids[fid - 1].used) {
                reply_status = abi::kErrBadFd;
            } else if (!g_fids[fid - 1].writable) {
                reply_status = abi::kErrPerm;
            } else {
                const uint32_t ino = g_fids[fid - 1].ino;
                uint8_t ino_raw[128];
                if (!fs.read_inode(ino, ino_raw)) {
                    reply_status = abi::kErrNoEnt;
                } else if ((rd_le16(ino_raw + 0) & 0xF000u) != 0x8000u) {
                    reply_status = abi::kErrInval;
                } else {
                    const char* src = client_page ? client_page + msg.shm_offset : msg.data;
                    size_t wlen = msg.len;
                    if (!client_page && wlen > sizeof(msg.data)) {
                        wlen = sizeof(msg.data);
                    }
                    const uint32_t foff = msg.file_offset;
                    size_t written = 0;
                    while (written < wlen) {
                        const uint32_t cur = foff + static_cast<uint32_t>(written);
                        const uint32_t lbn = cur / fs.block_size;
                        const uint32_t boff = cur % fs.block_size;
                        size_t chunk = fs.block_size - boff;
                        if (chunk > wlen - written) chunk = wlen - written;
                        uint32_t phys = fs.get_inode_block(ino_raw, lbn);
                        bool is_new = false;
                        if (phys == 0) {
                            phys = fs.alloc_block();
                            if (phys == 0 || !fs.set_inode_block(ino_raw, lbn, phys)) {
                                reply_status = abi::kErrNoMem;
                                break;
                            }
                            wr_le32(ino_raw + 28, rd_le32(ino_raw + 28) + fs.sec_per_blk);
                            is_new = true;
                        }
                        bool hit = false;
                        const size_t slot = fs.cache_pick_slot(phys, &hit);
                        uint8_t* cblk = reinterpret_cast<uint8_t*>(fs.shm_buf) + slot * fs.block_size;
                        if (is_new) {
                            for (uint32_t k = 0; k < fs.block_size; ++k) cblk[k] = 0;
                        } else if (!hit) {
                            fs.blk_io_direct_slot(false, phys, slot);
                        }
                        fs.cache_valid[slot] = true;
                        fs.cache_dirty[slot] = true;
                        fs.cache_blk[slot] = phys;
                        fs.cache_age[slot] = ++fs.cache_clock;
                        for (size_t i = 0; i < chunk; ++i) {
                            cblk[boff + i] = static_cast<uint8_t>(src[written + i]);
                        }
                        written += chunk;
                    }
                    const uint32_t end_off = foff + static_cast<uint32_t>(written);
                    if (end_off > rd_le32(ino_raw + 4)) {
                        wr_le32(ino_raw + 4, end_off);
                    }
                    const uint32_t now = read_rtc_epoch(ring);
                    wr_le32(ino_raw + 12, now);
                    wr_le32(ino_raw + 16, now);
                    fs.write_inode(ino, ino_raw);
                    if (reply_status == abi::kErrOk) reply_status = static_cast<int32_t>(written);
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kClose)) {
            const uint32_t fid = msg.fid;
            if (fid > 0 && fid <= kMaxFids) g_fids[fid - 1].used = false;
            if (use_last_fid && ch) ch->fid = 0;
        } else if (op == static_cast<uint32_t>(abi::OpCode::kMkdir)) {
            uint32_t parent_ino = 0;
            const char* leaf = nullptr;
            size_t leaf_len = 0;
            if (!fs.resolve_parent(msg.data, msg.len, &parent_ino, &leaf, &leaf_len)) {
                reply_status = abi::kErrNoEnt;
            } else if (fs.dir_lookup(parent_ino, leaf, leaf_len) != 0) {
                reply_status = abi::kErrExists;
            } else {
                const uint32_t nino = fs.alloc_inode();
                const uint32_t blk = (nino != 0) ? fs.alloc_block() : 0;
                if (nino == 0 || blk == 0) {
                    if (blk != 0) fs.free_block(blk);
                    if (nino != 0) fs.free_inode(nino);
                    reply_status = abi::kErrNoMem;
                } else {
                    static uint8_t dbuf[4096];
                    for (uint32_t k = 0; k < fs.block_size; ++k) dbuf[k] = 0;
                    wr_le32(dbuf + 0, nino); wr_le16(dbuf + 4, 12); dbuf[6] = 1; dbuf[7] = 2; dbuf[8] = '.';
                    wr_le32(dbuf + 12, parent_ino);
                    wr_le16(dbuf + 16, static_cast<uint16_t>(fs.block_size - 12));
                    dbuf[18] = 2; dbuf[19] = 2; dbuf[20] = '.'; dbuf[21] = '.';
                    fs.write_block(blk, dbuf);

                    uint8_t raw[128]{};
                    const uint32_t now = read_rtc_epoch(ring);
                    wr_le16(raw, 0x4000u | abi::creation_mode(msg.file_offset, 0755u));
                    wr_le16(raw + 2, msg.client_uid);
                    wr_le16(raw + 24, msg.client_gid);
                    wr_le32(raw + 4, fs.block_size);
                    wr_le32(raw + 8, now);
                    wr_le32(raw + 12, now);
                    wr_le32(raw + 16, now);
                    wr_le16(raw + 26, 2u);     // i_links_count = 2 (. and parent)
                    wr_le32(raw + 28, fs.sec_per_blk);
                    if (fs.is_ext4) {
                        Ext2Fs::ext4_init_inode_extents(raw);
                        fs.set_inode_block(raw, 0, blk);
                    } else {
                        wr_le32(raw + 40, blk);
                    }
                    fs.write_inode(nino, raw);

                    fs.dir_add_entry(parent_ino, nino, leaf, leaf_len, 2u);
                    uint8_t prow[128];
                    if (fs.read_inode(parent_ino, prow)) {
                        wr_le16(prow + 26, static_cast<uint16_t>(rd_le16(prow + 26) + 1u));
                        fs.write_inode(parent_ino, prow);
                    }
                    ++fs.bg_used_dirs;
                    fs.flush_super_and_gd();
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kUnlink)) {
            uint32_t parent_ino = 0;
            const char* leaf = nullptr;
            size_t leaf_len = 0;
            uint32_t rem_ino = 0;
            const size_t ulen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            if (!fs.resolve_parent(msg.data, ulen, &parent_ino, &leaf, &leaf_len) ||
                is_dot_or_dotdot(leaf, leaf_len)) {
                reply_status = abi::kErrInval;
            } else {
                const uint32_t chk_ino = fs.dir_lookup(parent_ino, leaf, leaf_len);
                uint8_t chk_raw[128];
                if (chk_ino == 0 || !fs.read_inode(chk_ino, chk_raw)) {
                    reply_status = abi::kErrNoEnt;
                } else if (msg.client_uid != 0 && msg.client_uid != rd_le16(chk_raw + 2)) {
                    reply_status = abi::kErrPerm;
                } else if ((rd_le16(chk_raw + 0) & 0xF000u) == 0x4000u && !fs.dir_is_empty(chk_ino)) {
                    reply_status = abi::kErrInval; // ENOTEMPTY
                } else if (!fs.dir_remove_entry(parent_ino, leaf, leaf_len, &rem_ino)) {
                    reply_status = abi::kErrNoEnt;
                } else {
                uint8_t raw[128];
                if (fs.read_inode(rem_ino, raw)) {
                    const uint16_t rmode = rd_le16(raw + 0);
                    const uint32_t rsize = rd_le32(raw + 4);
                    const uint16_t rnlink = rd_le16(raw + 26);
                    const bool is_dir = ((rmode & 0xF000u) == 0x4000u);
                    if (!is_dir && rnlink > 1u) {
                        wr_le16(raw + 26, static_cast<uint16_t>(rnlink - 1u));
                        wr_le32(raw + 12, read_rtc_epoch(ring));
                        fs.write_inode(rem_ino, raw);
                    } else {
                        if (!((rmode & 0xF000u) == 0xA000u && rsize <= 60u)) {
                            fs.free_inode_blocks(raw);
                        }
                        for (size_t z = 0; z < 128; ++z) raw[z] = 0;
                        fs.write_inode(rem_ino, raw);
                        fs.free_inode(rem_ino);
                        if (is_dir) {
                            uint8_t prow[128];
                            if (fs.read_inode(parent_ino, prow)) {
                                const uint16_t pl = rd_le16(prow + 26);
                                if (pl > 1) wr_le16(prow + 26, static_cast<uint16_t>(pl - 1u));
                                fs.write_inode(parent_ino, prow);
                            }
                            if (fs.bg_used_dirs > 0) --fs.bg_used_dirs;
                            fs.flush_super_and_gd();
                        }
                    }
                }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kRename)) {
            const char* src = msg.data;
            const size_t slen = msg.len;
            if (slen == 0 || slen >= sizeof(msg.data) - 1u) {
                reply_status = abi::kErrInval;
                goto send_reply;
            }
            const char* dst = msg.data + slen + 1;
            size_t dlen = 0;
            while (slen + 1 + dlen < sizeof(msg.data) && dst[dlen] != '\0') ++dlen;
            uint32_t sp = 0, dp = 0;
            const char* sleaf = nullptr;
            const char* dleaf = nullptr;
            size_t sleaf_len = 0, dleaf_len = 0;
            if (!fs.resolve_parent(src, slen, &sp, &sleaf, &sleaf_len) ||
                !fs.resolve_parent(dst, dlen, &dp, &dleaf, &dleaf_len) ||
                is_dot_or_dotdot(sleaf, sleaf_len) || is_dot_or_dotdot(dleaf, dleaf_len)) {
                reply_status = abi::kErrNoEnt;
            } else {
                const uint32_t ino = fs.dir_lookup(sp, sleaf, sleaf_len);
                uint8_t raw[128];
                if (ino == 0 || !fs.read_inode(ino, raw)) {
                    reply_status = abi::kErrNoEnt;
                } else if (msg.client_uid != 0 && msg.client_uid != rd_le16(raw + 2)) {
                    reply_status = abi::kErrPerm;
                } else {
                    const uint16_t mode = rd_le16(raw + 0);
                    const uint8_t ftype = ((mode & 0xF000u) == 0x4000u) ? 2u : 1u;
                    const uint32_t old_dst = fs.dir_lookup(dp, dleaf, dleaf_len);
                    bool can_replace = true;
                    if (old_dst != 0 && old_dst != ino) {
                        uint8_t oraw[128];
                        if (fs.read_inode(old_dst, oraw) &&
                            (rd_le16(oraw + 0) & 0xF000u) == 0x4000u && !fs.dir_is_empty(old_dst)) {
                            can_replace = false;
                            reply_status = abi::kErrInval;
                        }
                    }
                    if (can_replace && old_dst != 0 && old_dst != ino) {
                        uint32_t rem_ino = 0;
                        if (fs.dir_remove_entry(dp, dleaf, dleaf_len, &rem_ino)) {
                            uint8_t oraw[128];
                            if (fs.read_inode(rem_ino, oraw)) {
                                const uint16_t omode = rd_le16(oraw + 0);
                                const uint32_t osize = rd_le32(oraw + 4);
                                const uint16_t onlink = rd_le16(oraw + 26);
                                const bool odir = ((omode & 0xF000u) == 0x4000u);
                                if (!odir && onlink > 1u) {
                                    wr_le16(oraw + 26, static_cast<uint16_t>(onlink - 1u));
                                    fs.write_inode(rem_ino, oraw);
                                } else {
                                    if (!((omode & 0xF000u) == 0xA000u && osize <= 60u)) {
                                        fs.free_inode_blocks(oraw);
                                    }
                                    for (size_t z = 0; z < 128; ++z) oraw[z] = 0;
                                    fs.write_inode(rem_ino, oraw);
                                    fs.free_inode(rem_ino);
                                    if (odir && fs.bg_used_dirs > 0) {
                                        fs.set_gd_used_dirs(0, static_cast<uint16_t>(fs.bg_used_dirs - 1u));
                                        fs.sb_gd_dirty = true;
                                    }
                                }
                            }
                        }
                    }
                    uint32_t moved_ino = 0;
                    if (!can_replace) {
                        // reply_status already set
                    } else if (old_dst == ino) {
                        reply_status = abi::kErrOk;
                    } else if (!fs.dir_add_entry(dp, ino, dleaf, dleaf_len, ftype)) {
                        reply_status = abi::kErrNoMem;
                    } else if (!fs.dir_remove_entry(sp, sleaf, sleaf_len, &moved_ino)) {
                        reply_status = abi::kErrInval;
                    } else if (ftype == 2u && sp != dp) {
                        // Cross-directory move of a subdirectory: update ".." and parent link counts.
                        fs.dir_set_dotdot(ino, dp);
                        uint8_t srow[128], drow[128];
                        if (fs.read_inode(sp, srow)) {
                            const uint16_t sl = rd_le16(srow + 26);
                            if (sl > 1) wr_le16(srow + 26, static_cast<uint16_t>(sl - 1u));
                            fs.write_inode(sp, srow);
                        }
                        if (fs.read_inode(dp, drow)) {
                            wr_le16(drow + 26, static_cast<uint16_t>(rd_le16(drow + 26) + 1u));
                            fs.write_inode(dp, drow);
                        }
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kStat)) {
            const size_t stlen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            const uint32_t ino = fs.resolve_path(msg.data, stlen, !(msg.file_offset & abi::kStatNoFollow));
            uint8_t raw[128];
            if (ino == 0 || !fs.read_inode(ino, raw)) {
                reply_status = abi::kErrNoEnt;
            } else {
                const uint16_t mode = rd_le16(raw + 0);
                const uint32_t size = rd_le32(raw + 4);
                const uint16_t type = mode & 0xF000u;
                const uint32_t kind = type == 0x4000u ? 2u : type == 0xA000u ? 3u : 1u;
                abi::StatInfo st{};
                st.size = size;
                st.kind = kind;
                if (msg.shm_id != 0) {
                    char* dst = client_page;
                    if (dst) {
                        const auto* s = reinterpret_cast<const uint8_t*>(&st);
                        for (size_t i = 0; i < sizeof(st); ++i) dst[msg.shm_offset + i] = static_cast<char>(s[i]);
                    }
                }
                reply_status = static_cast<int32_t>((kind << 28) | (size & 0x0FFFFFFFu));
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
                                           0, 0, static_cast<uint32_t>(reply_status), 104));
    }
}
