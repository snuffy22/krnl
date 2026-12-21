// ext2/ext4 filesystem server with extent, htree, and journaling support
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "common/klog.h"
#include "common/lru_cache.h"
#include "common/fs_space.h"
#include "common/mount_args.h"
#include "common/open_files.h"
#include "common/read_all.h"
#include "common/ring_client.h"
#include "abi/endian.h"
#include "fs/ext2.h"
#include "../../gpu/core/mem.h"
#include "../../gpu/core/vec.h"

#if defined(KRNL_BOOT_TOOLS)
extern "C" {
extern uint8_t g_boot_tools_start[];
extern uint8_t g_boot_tools_end[];
}
#endif

namespace {

using abi::rd_le16;
using abi::rd_le32;
using abi::wr_le16;
using abi::wr_le32;

// Fallback in-memory ext2 disk for non-VirtIO targets (ppc/mips64) when LBA 2048 has no ext2 superblock.
constexpr uint32_t kMemDiskBlocks = 128; // 128 KiB built-in fallback (mapped lazily only if needed)
uint8_t* g_mem_disk = nullptr;
uint8_t* g_ram_image = nullptr;
size_t g_ram_image_bytes = 0;
const char* g_ram_source = "ramdisk";

size_t mem_disk_bytes() { return g_ram_image ? g_ram_image_bytes : kMemDiskBlocks * 1024u; }
bool g_use_mem_disk = false;
char g_ctl_resp[128] = "ok\n";

constexpr uint32_t kBlockBounceOff  = 0u;    // Dedicated 4 KiB block I/O bounce page
constexpr uint32_t kSectorBounceOff = 4096u; // Dedicated 4 KiB sector I/O bounce page
constexpr uint32_t kExt2ShmBytes    = 8192u;
// Multi-block device reads land in a second SHM object.
constexpr uint32_t kExt2RunBytes    = 65536u;
constexpr uint32_t kExt2ClientWindow = 65536u;

uint32_t read_rtc_epoch(abi::IoRing& ring) {
    static uint32_t s_cached_epoch = 0;
    if (s_cached_epoch != 0) return s_cached_epoch;
    const int32_t fd = usr::p9_open(ring, "/proc/rtc", abi::kOpenRead);
    if (fd < 0) {
        s_cached_epoch = 1767225600u;
        return s_cached_epoch;
    }
    char buf[32]{};
    const int32_t n = usr::p9_read(ring, fd, buf, sizeof(buf) - 1);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 206));
    if (n <= 0) {
        s_cached_epoch = 1767225600u;
        return s_cached_epoch;
    }
    buf[n] = '\0';
    uint32_t v = 0;
    for (size_t i = 0; buf[i] >= '0' && buf[i] <= '9'; ++i) {
        v = v * 10u + static_cast<uint32_t>(buf[i] - '0');
    }
    s_cached_epoch = (v > 0) ? v : 1767225600u;
    return s_cached_epoch;
}

bool blk_read_sector(abi::IoRing& ring, int32_t blk_fd, uint32_t shm_id, char* shm_buf,
                     uint32_t part_sector, uint8_t out[512]) {
    if (g_use_mem_disk) {
        const size_t max_sec = mem_disk_bytes() / 512u;
        if (part_sector >= max_sec) return false;
        const uint8_t* base = g_ram_image ? g_ram_image : g_mem_disk;
        if (!base) return false;
        const uint8_t* src = base + static_cast<size_t>(part_sector) * 512;
        for (size_t i = 0; i < 512; ++i) out[i] = src[i];
        return true;
    }
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd), 0, 512, 0, 300);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = shm_id;
    rd.offset = kSectorBounceOff;
    rd.aux[1] = static_cast<uint64_t>(part_sector) << 9;
    int32_t r = abi::kErrAgain;
    while (r == abi::kErrAgain) r = usr::ring_call(ring, rd);
    if (r != 512) return false;
    for (size_t i = 0; i < 512; ++i) out[i] = static_cast<uint8_t>(shm_buf[kSectorBounceOff + i]);
    return true;
}

bool blk_write_sector(abi::IoRing& ring, int32_t blk_fd, uint32_t shm_id, char* shm_buf,
                      uint32_t part_sector, const uint8_t in[512]) {
    if (g_use_mem_disk) {
        const size_t max_sec = mem_disk_bytes() / 512u;
        if (part_sector >= max_sec) return false;
        uint8_t* base = g_ram_image ? g_ram_image : g_mem_disk;
        if (!base) return false;
        uint8_t* dst = base + static_cast<size_t>(part_sector) * 512;
        for (size_t i = 0; i < 512; ++i) dst[i] = in[i];
        return true;
    }
    constexpr uint32_t kWriteOff = kSectorBounceOff + 512u;
    for (size_t i = 0; i < 512; ++i) shm_buf[kWriteOff + i] = static_cast<char>(in[i]);
    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(blk_fd), 0, 512, 0, 301);
    wr.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply; // the answer tells of errors, and that the buffer is free
    wr.aux[0] = shm_id;
    wr.offset = kWriteOff;
    wr.aux[1] = static_cast<uint64_t>(part_sector) << 9;
    int32_t r = abi::kErrAgain;
    while (r == abi::kErrAgain) r = usr::ring_call(ring, wr);
    if (r < 0) return false;
    // Sync barrier against blk-srv before reusing SHM slot.
    abi::Sqe sync = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd), 0, 0, 0, 302);
    sync.flags = abi::kSqeFlagShm;
    sync.aux[0] = shm_id;
    sync.offset = 0;
    return usr::call_service(ring, sync) >= 0;
}

struct Ext2Fs {
    abi::IoRing* ring;
    // Blocks a shrink unlinked; freed only once the inode no longer references them.
    gpu::Vec<uint32_t>* released_blocks = nullptr; // heap-owned: no exit-time destructor
    bool release_failed = false;
    int32_t blk_fd;
    bool is_root;
    uint32_t shm_id;
    char* shm_buf;
    uint32_t run_shm_id;
    uint8_t* run_buf;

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
    uint32_t feature_ro_compat;
    uint32_t csum_seed;
    uint16_t want_extra_isize;
    bool     is_ext4;
    bool     has_metadata_csum;
    const char* read_only; // why nothing may be written, or nullptr
    bool     orphans_released;

    // Group 0 cached counters (kept in sync with gd_raw for statfs/compat).
    uint32_t bg_block_bitmap;
    uint32_t bg_inode_bitmap;
    uint32_t bg_inode_table;
    uint16_t bg_free_blocks;
    uint16_t bg_free_inodes;

    uint8_t  sb_raw[1024];
    uint8_t* gd_raw;
    uint32_t gd_blocks;
    size_t   gd_map_bytes;
    bool     sb_gd_dirty;
    bool     trim_disabled;
    uint32_t trim_start;
    uint32_t trim_count;

    struct InodeRaw {
        uint8_t raw[128];
    };
    usr::BlockLruCache blk_cache;
    usr::LruCache<uint32_t, InodeRaw> inode_cache;

    uint32_t gd_block_bitmap(uint32_t g) const { return rd_le32(gd_raw + static_cast<size_t>(g) * desc_size + ext2::kGdBlockBitmap); }
    uint32_t gd_inode_bitmap(uint32_t g) const { return rd_le32(gd_raw + static_cast<size_t>(g) * desc_size + ext2::kGdInodeBitmap); }
    uint32_t gd_inode_table(uint32_t g)  const { return rd_le32(gd_raw + static_cast<size_t>(g) * desc_size + ext2::kGdInodeTable); }
    uint16_t gd_free_blocks(uint32_t g)  const { return rd_le16(gd_raw + static_cast<size_t>(g) * desc_size + ext2::kGdFreeBlocksCount); }
    uint16_t gd_free_inodes(uint32_t g)  const { return rd_le16(gd_raw + static_cast<size_t>(g) * desc_size + ext2::kGdFreeInodesCount); }
    uint16_t gd_used_dirs(uint32_t g)    const { return rd_le16(gd_raw + static_cast<size_t>(g) * desc_size + ext2::kGdUsedDirsCount); }
    void set_gd_free_blocks(uint32_t g, uint16_t v) { wr_le16(gd_raw + static_cast<size_t>(g) * desc_size + ext2::kGdFreeBlocksCount, v); if (g == 0) bg_free_blocks = v; }
    void set_gd_free_inodes(uint32_t g, uint16_t v) { wr_le16(gd_raw + static_cast<size_t>(g) * desc_size + ext2::kGdFreeInodesCount, v); if (g == 0) bg_free_inodes = v; }
    void set_gd_used_dirs(uint32_t g, uint16_t v)   { wr_le16(gd_raw + static_cast<size_t>(g) * desc_size + ext2::kGdUsedDirsCount, v); }

    bool blk_io_direct(bool is_write, uint32_t blk, uint8_t* buf) {
        const uint32_t start_sec = blk * sec_per_blk;
        if (g_use_mem_disk) {
            const size_t max_blk = mem_disk_bytes() / block_size;
            if (blk >= max_blk) return false;
            uint8_t* base = g_ram_image ? g_ram_image : g_mem_disk;
            if (!base) return false;
            uint8_t* mem = base + static_cast<size_t>(blk) * block_size;
            if (is_write) {
                for (size_t i = 0; i < block_size; ++i) mem[i] = buf[i];
            } else {
                for (size_t i = 0; i < block_size; ++i) buf[i] = mem[i];
            }
            return true;
        }
        uint8_t* bounce = reinterpret_cast<uint8_t*>(shm_buf) + kBlockBounceOff;
        if (is_write) {
            if (read_only) return false;
            for (size_t i = 0; i < block_size; ++i) bounce[i] = buf[i];
        }
        abi::Sqe sq = usr::make_sqe(is_write ? abi::OpCode::kWrite : abi::OpCode::kRead,
                                    static_cast<uint32_t>(blk_fd), 0, block_size, 0, is_write ? 301 : 300);
        sq.flags = abi::kSqeFlagShm | (is_write ? abi::kSqeFlagWaitReply : 0u);
        sq.aux[0] = shm_id;
        sq.offset = kBlockBounceOff;
        sq.aux[1] = static_cast<uint64_t>(start_sec) << 9;
        int32_t r = abi::kErrAgain;
        while (r == abi::kErrAgain) r = usr::ring_call(*ring, sq);
        if (r < 0) return false;
        if (is_write) {
            abi::Sqe sync = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd), 0, 0, 0, 302);
            sync.flags = abi::kSqeFlagShm;
            sync.aux[0] = shm_id;
            sync.offset = 0;
            if (usr::call_service(*ring, sync) < 0) return false;
        } else {
            if (r != static_cast<int32_t>(block_size)) return false;
            for (size_t i = 0; i < block_size; ++i) buf[i] = bounce[i];
        }
        return true;
    }

    uint8_t* cache_get(uint32_t blk, uint32_t* slot_out = nullptr) {
        if (!blk_cache.ready()) return nullptr;
        uint32_t s = blk_cache.lookup(blk);
        if (s != usr::kCacheNil) {
            if (slot_out) *slot_out = s;
            return blk_cache.slot_data(s);
        }
        s = blk_cache.insert_or_acquire(blk, [&](uint64_t old_blk, uint8_t* old_data) {
            return blk_io_direct(true, static_cast<uint32_t>(old_blk), old_data);
        });
        if (s == usr::kCacheNil) return nullptr;
        uint8_t* data = blk_cache.slot_data(s);
        if (!blk_io_direct(false, blk, data)) {
            blk_cache.invalidate(blk);
            return nullptr;
        }
        if (slot_out) *slot_out = s;
        return data;
    }

    // Reads n disk-contiguous blocks with one device request into run_buf.
    bool blk_read_run(uint32_t blk, uint32_t n) {
        const uint32_t bytes = n * block_size;
        if (!run_buf || bytes > kExt2RunBytes) return false;
        if (g_use_mem_disk) {
            const size_t max_blk = mem_disk_bytes() / block_size;
            const uint8_t* base = g_ram_image ? g_ram_image : g_mem_disk;
            if (!base || blk >= max_blk || n > max_blk - blk) return false;
            __builtin_memcpy(run_buf, base + static_cast<size_t>(blk) * block_size, bytes);
            return true;
        }
        abi::Sqe sq = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd), 0, bytes, 0, 303);
        sq.flags = abi::kSqeFlagShm;
        sq.aux[0] = run_shm_id;
        sq.offset = 0;
        sq.aux[1] = static_cast<uint64_t>(blk * sec_per_blk) << 9;
        int32_t r = abi::kErrAgain;
        while (r == abi::kErrAgain) r = usr::ring_call(*ring, sq);
        return r == static_cast<int32_t>(bytes);
    }

    // Cached block lbn of a file; on a miss, also loads the following uncached blocks
    // up to end_lbn that are contiguous on disk with the same device request.
    const uint8_t* cache_get_file(const uint8_t ino_raw[128], uint32_t lbn, uint32_t phys, uint32_t end_lbn) {
        if (!blk_cache.ready() || blk_cache.peek(phys) != usr::kCacheNil) return cache_get(phys);
        const uint32_t max_run = kExt2RunBytes / block_size;
        uint32_t n = 1;
        uint32_t next;
        while (n < max_run && lbn + n <= end_lbn && get_inode_block(ino_raw, lbn + n, next) &&
               next == phys + n && blk_cache.peek(next) == usr::kCacheNil) {
            ++n;
        }
        if (n > 1 && blk_read_run(phys, n)) {
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t s = blk_cache.insert_or_acquire(phys + i, [&](uint64_t old_blk, uint8_t* old_data) {
                    return blk_io_direct(true, static_cast<uint32_t>(old_blk), old_data);
                });
                if (s == usr::kCacheNil) break;
                __builtin_memcpy(blk_cache.slot_data(s), run_buf + static_cast<size_t>(i) * block_size, block_size);
            }
        }
        return cache_get(phys);
    }

    uint8_t* cache_acquire_for_write(uint32_t blk, bool load_existing, uint32_t* slot_out = nullptr) {
        if (!blk_cache.ready()) return nullptr;
        bool existed = false;
        const uint32_t s = blk_cache.insert_or_acquire(blk, [&](uint64_t old_blk, uint8_t* old_data) {
            return blk_io_direct(true, static_cast<uint32_t>(old_blk), old_data);
        }, &existed);
        if (s == usr::kCacheNil) return nullptr;
        uint8_t* data = blk_cache.slot_data(s);
        if (!existed && load_existing) {
            if (!blk_io_direct(false, blk, data)) {
                blk_cache.invalidate(blk);
                return nullptr;
            }
        }
        blk_cache.mark_dirty(s);
        if (slot_out) *slot_out = s;
        return data;
    }

    bool read_block(uint32_t blk, uint8_t* out) {
        const uint8_t* p = cache_get(blk);
        if (!p) return false;
        for (size_t i = 0; i < block_size; ++i) out[i] = p[i];
        return true;
    }

    bool write_block(uint32_t blk, const uint8_t* in) {
        uint8_t* dst = cache_acquire_for_write(blk, false);
        if (!dst) return false;
        if (in != dst) {
            for (size_t i = 0; i < block_size; ++i) dst[i] = in[i];
        }
        return true;
    }

    static uint32_t crc32c_raw(uint32_t crc, const void* data, size_t len) {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            crc ^= p[i];
            for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
        }
        return crc;
    }

    uint32_t inode_csum_seed(uint32_t ino, const uint8_t raw[128]) const {
        const uint32_t ino_le = abi::cpu_to_le32(ino);
        uint32_t c = crc32c_raw(csum_seed, &ino_le, 4);
        return crc32c_raw(c, raw + ext2::kInoGeneration, 4);
    }

    void stamp_gd_csum(uint32_t g) {
        if (!has_metadata_csum || g >= num_groups) return;
        uint8_t* gd = gd_raw + static_cast<size_t>(g) * desc_size;
        const uint32_t g_le = abi::cpu_to_le32(g);
        uint32_t c = crc32c_raw(csum_seed, &g_le, 4);
        c = crc32c_raw(c, gd, ext2::kGdChecksum);
        const uint16_t z = 0;
        c = crc32c_raw(c, &z, 2);
        if (desc_size > ext2::kGdChecksum + 2u) {
            c = crc32c_raw(c, gd + ext2::kGdChecksum + 2u, desc_size - ext2::kGdChecksum - 2u);
        }
        wr_le16(gd + ext2::kGdChecksum, static_cast<uint16_t>(c & 0xFFFFu));
    }

    void update_bitmap_csum(uint32_t g, bool is_inode, const uint8_t* bm) {
        if (!has_metadata_csum || g >= num_groups) return;
        const uint32_t sz = (is_inode ? inodes_per_group : blocks_per_group) / 8u;
        const uint32_t c = crc32c_raw(csum_seed, bm, sz);
        uint8_t* gd = gd_raw + static_cast<size_t>(g) * desc_size;
        wr_le16(gd + (is_inode ? ext2::kGdInodeBitmapCsumLo : ext2::kGdBlockBitmapCsumLo), static_cast<uint16_t>(c & 0xFFFFu));
        if (desc_size >= ext2::kDescSize64) {
            wr_le16(gd + (is_inode ? ext2::kGdInodeBitmapCsumHi : ext2::kGdBlockBitmapCsumHi), static_cast<uint16_t>((c >> 16) & 0xFFFFu));
        }
    }

    void stamp_dir_block(uint32_t dir_ino, const uint8_t dir_raw[128], uint8_t* dbuf) const {
        if (!has_metadata_csum || block_size < 12u) return;
        const uint32_t toff = block_size - 12u;
        wr_le32(dbuf + toff + 0u, 0u);
        wr_le16(dbuf + toff + 4u, 12u);
        dbuf[toff + 6u] = 0u;
        dbuf[toff + 7u] = ext2::kFtDirCsum;
        const uint32_t c = crc32c_raw(inode_csum_seed(dir_ino, dir_raw), dbuf, toff);
        wr_le32(dbuf + toff + 8u, c);
    }

    void stamp_extent_block(uint32_t ino, const uint8_t ino_raw[128], uint8_t* ebuf) const {
        if (!has_metadata_csum || block_size < 4u) return;
        const uint32_t c = crc32c_raw(inode_csum_seed(ino, ino_raw), ebuf, block_size - 4u);
        wr_le32(ebuf + block_size - 4u, c);
    }

    bool flush_super_and_gd() {
        if (read_only) return false;
        wr_le32(sb_raw + ext2::kSbFreeBlocksCount, free_blocks_count);
        wr_le32(sb_raw + ext2::kSbFreeInodesCount, free_inodes_count);
        if (has_metadata_csum) {
            wr_le32(sb_raw + ext2::kSbChecksum, crc32c_raw(~0u, sb_raw, ext2::kSbChecksum));
            for (uint32_t g = 0; g < num_groups; ++g) stamp_gd_csum(g);
        }
        if (block_size == 1024u) {
            if (!write_block(1u, sb_raw)) return false;
        } else {
            if (!blk_write_sector(*ring, blk_fd, shm_id, shm_buf, ext2::kSuperOffset / 512u, sb_raw) ||
                !blk_write_sector(*ring, blk_fd, shm_id, shm_buf, ext2::kSuperOffset / 512u + 1u, sb_raw + 512)) {
                return false;
            }
        }
        const uint32_t gd_blk = (block_size == 1024u) ? 2u : 1u;
        sb_gd_dirty = false;
        for (uint32_t b = 0; b < gd_blocks; ++b) {
            if (!write_block(gd_blk + b, gd_raw + static_cast<size_t>(b) * block_size)) return false;
        }
        return true;
    }

    bool read_inode(uint32_t ino, uint8_t out[128]) {
        if (ino == 0 || ino > inodes_count || inodes_per_group == 0) return false;
        if (inode_cache.ready()) {
            if (const InodeRaw* cached = inode_cache.lookup(ino)) {
                for (size_t i = 0; i < 128; ++i) out[i] = cached->raw[i];
                return true;
            }
        }
        const uint32_t g = (ino - 1u) / inodes_per_group;
        if (g >= num_groups) return false;
        const uint32_t idx = (ino - 1u) % inodes_per_group;
        const uint32_t byte_off = idx * inode_size;
        const uint32_t blk = gd_inode_table(g) + (byte_off / block_size);
        const uint32_t off = byte_off % block_size;
        const uint8_t* p = cache_get(blk);
        if (!p) return false;
        for (size_t i = 0; i < 128; ++i) out[i] = p[off + i];
        if (inode_cache.ready()) {
            if (InodeRaw* ic = inode_cache.insert_or_acquire(ino)) {
                for (size_t i = 0; i < 128; ++i) ic->raw[i] = out[i];
            }
        }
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
        uint32_t slot = 0;
        uint8_t* p = cache_get(blk, &slot);
        if (!p) return false;
        for (size_t i = 0; i < 128; ++i) p[off + i] = in[i];
        if (has_metadata_csum) {
            uint8_t* full = p + off;
            const uint16_t extra = (inode_size > ext2::kGoodOldInodeSize) ? rd_le16(full + ext2::kInoExtraIsize) : 0u;
            const bool has_hi = (inode_size > ext2::kGoodOldInodeSize && (ext2::kGoodOldInodeSize + extra) >= (ext2::kInoChecksumHi + 2u));
            const uint16_t z = 0;
            uint32_t c = inode_csum_seed(ino, full);
            c = crc32c_raw(c, full, ext2::kInoChecksumLo);
            c = crc32c_raw(c, &z, 2);
            c = crc32c_raw(c, full + ext2::kInoChecksumLo + 2u, ext2::kGoodOldInodeSize - ext2::kInoChecksumLo - 2u);
            if (inode_size > ext2::kGoodOldInodeSize) {
                if (has_hi) {
                    c = crc32c_raw(c, full + ext2::kGoodOldInodeSize, ext2::kInoChecksumHi - ext2::kGoodOldInodeSize);
                    c = crc32c_raw(c, &z, 2);
                    c = crc32c_raw(c, full + ext2::kInoChecksumHi + 2u, inode_size - ext2::kInoChecksumHi - 2u);
                } else {
                    c = crc32c_raw(c, full + ext2::kGoodOldInodeSize, inode_size - ext2::kGoodOldInodeSize);
                }
            }
            wr_le16(full + ext2::kInoChecksumLo, static_cast<uint16_t>(c & 0xFFFFu));
            if (has_hi) wr_le16(full + ext2::kInoChecksumHi, static_cast<uint16_t>((c >> 16) & 0xFFFFu));
        }
        blk_cache.mark_dirty(slot);
        if (inode_cache.ready()) {
            if (InodeRaw* ic = inode_cache.insert_or_acquire(ino)) {
                for (size_t i = 0; i < 128; ++i) ic->raw[i] = in[i];
            }
        }
        return true;
    }

    uint32_t alloc_block() {
        if (trim_count) flush_trim();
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
                    update_bitmap_csum(g, false, bm);
                    if (free_blocks_count > 0) --free_blocks_count;
                    const uint16_t gf = gd_free_blocks(g);
                    if (gf > 0) set_gd_free_blocks(g, static_cast<uint16_t>(gf - 1u));
                    uint8_t* gd = gd_raw + static_cast<size_t>(g) * desc_size;
                    wr_le16(gd + ext2::kGdFlags, static_cast<uint16_t>(rd_le16(gd + ext2::kGdFlags) & ~ext2::kBgBlockUninit));
                    sb_gd_dirty = true;
                    const uint32_t blk = grp_start + i;
                    uint8_t* dst = cache_acquire_for_write(blk, false);
                    if (dst) {
                        for (uint32_t k = 0; k < block_size; ++k) dst[k] = 0;
                    }
                    return blk;
                }
            }
        }
        return 0;
    }

    void flush_trim() {
        if (!trim_count) return;
        const uint32_t s = trim_start, n = trim_count;
        trim_start = 0;
        trim_count = 0;
        if (trim_disabled || g_use_mem_disk || blk_fd < 0) return;
        const abi::BlkDiscardRange r{static_cast<uint64_t>(s) * block_size,
                                     static_cast<uint64_t>(n) * block_size};
        abi::Sqe q = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(blk_fd),
                                   reinterpret_cast<uintptr_t>(&r), sizeof(r), 0, 303);
        q.flags = abi::kSqeFlagWaitReply;
        q.aux[1] = abi::kBlkDiscard;
        if (usr::call_service(*ring, q) == abi::kErrNotImpl) trim_disabled = true;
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
            update_bitmap_csum(g, false, bm);
            ++free_blocks_count;
            set_gd_free_blocks(g, static_cast<uint16_t>(gd_free_blocks(g) + 1u));
            sb_gd_dirty = true;
            blk_cache.invalidate(blk);
            if (!trim_disabled && !g_use_mem_disk) {
                if (trim_count > 0u && blk == trim_start + trim_count) {
                    ++trim_count;
                } else {
                    flush_trim();
                    trim_start = blk;
                    trim_count = 1u;
                }
            }
        }
    }

    // ext2-srv writes the 128-byte base inode only: zero the extra fields (i_extra_isize = 0) of a reused large inode
    void clear_inode_extra(uint32_t ino) {
        if (inode_size <= ext2::kGoodOldInodeSize) return;
        const uint32_t byte_off = ((ino - 1u) % inodes_per_group) * inode_size;
        uint32_t slot = 0;
        uint8_t* p = cache_get(gd_inode_table((ino - 1u) / inodes_per_group) + byte_off / block_size, &slot);
        if (!p) return;
        for (uint32_t k = ext2::kGoodOldInodeSize; k < inode_size; ++k) p[byte_off % block_size + k] = 0;
        if (has_metadata_csum || want_extra_isize != 0u) {
            uint16_t extra = want_extra_isize ? want_extra_isize : 32u;
            if (extra > inode_size - ext2::kGoodOldInodeSize) extra = static_cast<uint16_t>(inode_size - ext2::kGoodOldInodeSize);
            wr_le16(p + (byte_off % block_size) + ext2::kInoExtraIsize, extra);
        }
        blk_cache.mark_dirty(slot);
    }

    uint32_t alloc_inode(bool is_dir = false) {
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
                    update_bitmap_csum(g, true, bm);
                    if (free_inodes_count > 0) --free_inodes_count;
                    const uint16_t gf = gd_free_inodes(g);
                    if (gf > 0) set_gd_free_inodes(g, static_cast<uint16_t>(gf - 1u));
                    if (is_dir) set_gd_used_dirs(g, static_cast<uint16_t>(gd_used_dirs(g) + 1u));
                    uint8_t* gd = gd_raw + static_cast<size_t>(g) * desc_size;
                    wr_le16(gd + ext2::kGdFlags, static_cast<uint16_t>(rd_le16(gd + ext2::kGdFlags) & ~ext2::kBgInodeUninit));
                    const uint32_t cur_unused = rd_le16(gd + ext2::kGdItableUnusedLo) |
                        ((desc_size >= ext2::kDescSize64) ? (static_cast<uint32_t>(rd_le16(gd + ext2::kGdItableUnusedHi)) << 16) : 0u);
                    const uint32_t max_unused = (i + 1u < inodes_per_group) ? (inodes_per_group - (i + 1u)) : 0u;
                    if (cur_unused > max_unused) {
                        wr_le16(gd + ext2::kGdItableUnusedLo, static_cast<uint16_t>(max_unused & 0xFFFFu));
                        if (desc_size >= ext2::kDescSize64) {
                            wr_le16(gd + ext2::kGdItableUnusedHi, static_cast<uint16_t>((max_unused >> 16) & 0xFFFFu));
                        }
                    }
                    sb_gd_dirty = true;
                    const uint32_t ino = g * inodes_per_group + i + 1u;
                    clear_inode_extra(ino);
                    return ino;
                }
            }
        }
        return 0;
    }

    void free_inode(uint32_t ino, bool is_dir = false) {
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
            update_bitmap_csum(g, true, bm);
            ++free_inodes_count;
            set_gd_free_inodes(g, static_cast<uint16_t>(gd_free_inodes(g) + 1u));
            if (is_dir && gd_used_dirs(g) > 0) set_gd_used_dirs(g, static_cast<uint16_t>(gd_used_dirs(g) - 1u));
            sb_gd_dirty = true;
            inode_cache.invalidate(ino);
        }
    }


    static void ext4_init_inode_extents(uint8_t raw[128]) {
        wr_le32(raw + ext2::kInoFlags, rd_le32(raw + ext2::kInoFlags) | ext2::kExtentsFl);
        wr_le16(raw + ext2::kInoBlock, ext2::kExtMagic);
        wr_le16(raw + ext2::kInoBlock + ext2::kExtHdrEntries, 0u);
        wr_le16(raw + ext2::kInoBlock + ext2::kExtHdrMax, 4u); // inline in inode
        wr_le16(raw + ext2::kInoBlock + ext2::kExtHdrDepth, 0u);
        wr_le32(raw + ext2::kInoBlock + ext2::kExtHdrGeneration, 0u);
    }

    bool ext4_get_block_node(const uint8_t* node, uint32_t lbn, int guard, uint32_t& phys) {
        if (guard > 6 || rd_le16(node + ext2::kExtHdrMagic) != ext2::kExtMagic) return false;
        const uint16_t entries = rd_le16(node + ext2::kExtHdrEntries);
        const uint16_t depth   = rd_le16(node + ext2::kExtHdrDepth);
        const uint32_t capacity = guard ? (block_size - ext2::kExtHdrSize) / ext2::kExtEntrySize : 4u;
        if (entries > capacity) return false;
        if (depth == 0) {
            for (uint16_t i = 0; i < entries; ++i) {
                const uint8_t* ex = node + ext2::kExtHdrSize + i * ext2::kExtEntrySize;
                const uint32_t ee_block = rd_le32(ex + ext2::kExtBlock);
                const uint16_t raw_len  = rd_le16(ex + ext2::kExtLen);
                const bool unwritten    = (raw_len > ext2::kExtInitMaxLen);
                const uint32_t ee_len   = unwritten ? static_cast<uint32_t>(raw_len - ext2::kExtInitMaxLen) : raw_len;
                const uint32_t start_lo = rd_le32(ex + ext2::kExtStartLo);
                if (lbn >= ee_block && lbn - ee_block < ee_len) {
                    if (unwritten) return true;
                    phys = start_lo + (lbn - ee_block);
                    return start_lo != 0 && phys >= start_lo;
                }
            }
            return true;
        }
        // Internal index node: pick last entry with ei_block <= lbn.
        uint32_t child_blk = 0;
        for (uint16_t i = 0; i < entries; ++i) {
            const uint8_t* ix = node + ext2::kExtHdrSize + i * ext2::kExtEntrySize;
            const uint32_t ei_block = rd_le32(ix + ext2::kExtBlock);
            if (ei_block <= lbn) child_blk = rd_le32(ix + ext2::kExtIdxLeafLo);
            else break;
        }
        if (!entries || lbn < rd_le32(node + ext2::kExtHdrSize + ext2::kExtBlock)) return true;
        if (!child_blk) return false;
        const uint8_t* child = cache_get(child_blk);
        return child && ext4_get_block_node(child, lbn, guard + 1, phys);
    }

    bool ext4_set_block(uint32_t ino, uint8_t ino_raw[128], uint32_t lbn, uint32_t phys) {
        uint8_t* hdr = ino_raw + ext2::kInoBlock;
        if (rd_le16(hdr + ext2::kExtHdrMagic) != ext2::kExtMagic) return false;
        uint16_t entries = rd_le16(hdr + ext2::kExtHdrEntries);
        uint16_t eh_max  = rd_le16(hdr + ext2::kExtHdrMax);
        uint16_t depth   = rd_le16(hdr + ext2::kExtHdrDepth);

        if (depth == 0) {
            // Try merging onto an existing contiguous leaf extent.
            for (uint16_t i = 0; i < entries; ++i) {
                uint8_t* ex = hdr + ext2::kExtHdrSize + i * ext2::kExtEntrySize;
                const uint32_t eb = rd_le32(ex + ext2::kExtBlock);
                const uint16_t el = rd_le16(ex + ext2::kExtLen);
                const uint32_t sp = rd_le32(ex + ext2::kExtStartLo);
                if (eb + el == lbn && sp + el == phys && el < 32767u) {
                    wr_le16(ex + ext2::kExtLen, static_cast<uint16_t>(el + 1u));
                    return true;
                }
            }
            if (entries < eh_max) {
                // Insert sorted by logical block.
                uint16_t ins = entries;
                while (ins > 0 && rd_le32(hdr + ext2::kExtHdrSize + (ins - 1u) * ext2::kExtEntrySize) > lbn) {
                    uint8_t* dst = hdr + ext2::kExtHdrSize + ins * ext2::kExtEntrySize;
                    uint8_t* src = hdr + ext2::kExtHdrSize + (ins - 1u) * ext2::kExtEntrySize;
                    for (int k = 0; k < 12; ++k) dst[k] = src[k];
                    --ins;
                }
                uint8_t* ex = hdr + ext2::kExtHdrSize + ins * ext2::kExtEntrySize;
                wr_le32(ex + ext2::kExtBlock, lbn);
                wr_le16(ex + ext2::kExtLen, 1u);
                wr_le16(ex + ext2::kExtStartHi, 0u);
                wr_le32(ex + ext2::kExtStartLo, phys);
                wr_le16(hdr + ext2::kExtHdrEntries, static_cast<uint16_t>(entries + 1u));
                return true;
            }
            // Promote inline depth-0 root to depth-1 external leaf block.
            const uint32_t leaf_blk = alloc_block();
            if (leaf_blk == 0) return false;
            static uint8_t lbuf[4096];
            for (uint32_t k = 0; k < block_size; ++k) lbuf[k] = 0;
            const uint16_t leaf_max = static_cast<uint16_t>((block_size - 12u - (has_metadata_csum ? 4u : 0u)) / 12u);
            wr_le16(lbuf + ext2::kExtHdrMagic, ext2::kExtMagic);
            wr_le16(lbuf + ext2::kExtHdrEntries, entries);
            wr_le16(lbuf + ext2::kExtHdrMax, leaf_max);
            wr_le16(lbuf + ext2::kExtHdrDepth, 0u);
            for (uint16_t i = 0; i < entries; ++i) {
                for (int k = 0; k < 12; ++k) lbuf[12 + i * 12 + k] = hdr[12 + i * 12 + k];
            }
            stamp_extent_block(ino, ino_raw, lbuf);
            if (!write_block(leaf_blk, lbuf)) return false;
            wr_le32(ino_raw + ext2::kInoBlocks, rd_le32(ino_raw + ext2::kInoBlocks) + sec_per_blk);
            wr_le16(hdr + ext2::kExtHdrEntries, 1u); // 1 index entry
            wr_le16(hdr + ext2::kExtHdrDepth, 1u); // depth = 1
            wr_le32(hdr + ext2::kExtHdrSize + ext2::kExtBlock, rd_le32(lbuf + ext2::kExtHdrSize + ext2::kExtBlock));
            wr_le32(hdr + ext2::kExtHdrSize + ext2::kExtIdxLeafLo, leaf_blk);
            wr_le16(hdr + ext2::kExtHdrSize + ext2::kExtIdxLeafHi, 0u);
            wr_le16(hdr + ext2::kExtHdrSize + ext2::kExtIdxUnused, 0u);
            depth = 1;
            entries = 1;
        }
        if (depth == 1 && entries > 0) {
            const uint32_t leaf_blk = rd_le32(hdr + ext2::kExtHdrSize + (entries - 1u) * ext2::kExtEntrySize + ext2::kExtIdxLeafLo);
            static uint8_t lbuf[4096];
            if (leaf_blk == 0 || !read_block(leaf_blk, lbuf)) return false;
            if (rd_le16(lbuf + ext2::kExtHdrMagic) != ext2::kExtMagic) return false;
            uint16_t le = rd_le16(lbuf + ext2::kExtHdrEntries);
            const uint16_t lmax = rd_le16(lbuf + ext2::kExtHdrMax);
            for (uint16_t i = 0; i < le; ++i) {
                uint8_t* ex = lbuf + ext2::kExtHdrSize + i * ext2::kExtEntrySize;
                const uint32_t eb = rd_le32(ex + ext2::kExtBlock);
                const uint16_t el = rd_le16(ex + ext2::kExtLen);
                const uint32_t sp = rd_le32(ex + ext2::kExtStartLo);
                if (eb + el == lbn && sp + el == phys && el < 32767u) {
                    wr_le16(ex + ext2::kExtLen, static_cast<uint16_t>(el + 1u));
                    stamp_extent_block(ino, ino_raw, lbuf);
                    return write_block(leaf_blk, lbuf);
                }
            }
            if (le >= lmax) return false;
            uint16_t ins = le;
            while (ins > 0 && rd_le32(lbuf + ext2::kExtHdrSize + (ins - 1u) * ext2::kExtEntrySize) > lbn) {
                uint8_t* dst = lbuf + ext2::kExtHdrSize + ins * ext2::kExtEntrySize;
                uint8_t* src = lbuf + ext2::kExtHdrSize + (ins - 1u) * ext2::kExtEntrySize;
                for (int k = 0; k < 12; ++k) dst[k] = src[k];
                --ins;
            }
            uint8_t* ex = lbuf + ext2::kExtHdrSize + ins * ext2::kExtEntrySize;
            wr_le32(ex + ext2::kExtBlock, lbn);
            wr_le16(ex + ext2::kExtLen, 1u);
            wr_le16(ex + ext2::kExtStartHi, 0u);
            wr_le32(ex + ext2::kExtStartLo, phys);
            wr_le16(lbuf + ext2::kExtHdrEntries, static_cast<uint16_t>(le + 1u));
            stamp_extent_block(ino, ino_raw, lbuf);
            return write_block(leaf_blk, lbuf);
        }
        return false;
    }

    void ext4_free_node(const uint8_t* node, int guard) {
        if (guard > 6 || rd_le16(node + ext2::kExtHdrMagic) != ext2::kExtMagic) return;
        const uint16_t entries = rd_le16(node + ext2::kExtHdrEntries);
        const uint16_t depth   = rd_le16(node + ext2::kExtHdrDepth);
        if (depth == 0) {
            for (uint16_t i = 0; i < entries; ++i) {
                const uint8_t* ex = node + ext2::kExtHdrSize + i * ext2::kExtEntrySize;
                const uint16_t raw_len = rd_le16(ex + ext2::kExtLen);
                const uint32_t len = (raw_len > ext2::kExtInitMaxLen) ? static_cast<uint32_t>(raw_len - ext2::kExtInitMaxLen) : raw_len;
                const uint32_t start = rd_le32(ex + ext2::kExtStartLo);
                for (uint32_t b = 0; b < len; ++b) free_block(start + b);
            }
            return;
        }
        for (uint16_t i = 0; i < entries; ++i) {
            const uint32_t child = rd_le32(node + ext2::kExtHdrSize + i * ext2::kExtEntrySize + ext2::kExtIdxLeafLo);
            if (child != 0) {
                uint8_t nbuf[4096];
                if (read_block(child, nbuf)) ext4_free_node(nbuf, guard + 1);
                free_block(child);
            }
        }
    }

    // Success with phys == 0 means a hole. A failed metadata read must never look like one.
    bool get_inode_block(const uint8_t ino_raw[128], uint32_t lbn, uint32_t& phys) {
        const uint8_t* blocks = ino_raw + ext2::kInoBlock;
        phys = 0;
        if (rd_le32(ino_raw + ext2::kInoFlags) & ext2::kExtentsFl) {
            return ext4_get_block_node(blocks, lbn, 0, phys);
        }
        if (lbn < ext2::kIndBlock) {
            phys = rd_le32(blocks + lbn * 4);
            return true;
        }
        const uint32_t ppb = block_size / 4;
        uint32_t rel = lbn - ext2::kIndBlock;
        uint32_t root = ext2::kIndBlock;
        uint32_t span = 1; // number of file blocks covered by one pointer at this level
        while (rel >= span * ppb) {
            if (root == ext2::kTIndBlock) return false;
            rel -= span * ppb;
            span *= ppb;
            ++root;
        }
        phys = rd_le32(blocks + root * 4);
        while (phys && span) {
            const uint8_t* table = cache_get(phys);
            if (!table) return false;
            phys = rd_le32(table + (rel / span) * 4);
            rel %= span;
            span /= ppb;
        }
        return true;
    }

    int32_t read_file(const uint8_t ino_raw[128], uint32_t foff, char* dst, size_t len, uint32_t& next_off) {
        const uint32_t fsize = rd_le32(ino_raw + ext2::kInoSize);
        size_t to_read = (foff < fsize) ? (fsize - foff) : 0u;
        if (to_read > len) to_read = len;
        // Sequential reads also prefetch up to one run past the request.
        uint32_t end_lbn = to_read ? static_cast<uint32_t>((foff + to_read - 1u) / block_size) : 0u;
        if (foff == next_off && fsize > 0) {
            const uint32_t last_lbn = (fsize - 1u) / block_size;
            const uint32_t ahead = end_lbn + kExt2RunBytes / block_size;
            end_lbn = ahead < last_lbn ? ahead : last_lbn;
        }
        size_t copied = 0;
        while (copied < to_read) {
            const uint32_t cur = foff + static_cast<uint32_t>(copied);
            const uint32_t lbn = cur / block_size;
            const uint32_t boff = cur % block_size;
            size_t chunk = block_size - boff;
            if (chunk > to_read - copied) chunk = to_read - copied;
            uint32_t phys;
            if (!get_inode_block(ino_raw, lbn, phys)) return abi::kErrIo;
            if (phys) {
                const uint8_t* block = cache_get_file(ino_raw, lbn, phys, end_lbn);
                if (!block) return abi::kErrIo;
                __builtin_memcpy(dst + copied, block + boff, chunk);
            } else {
                __builtin_memset(dst + copied, 0, chunk);
            }
            copied += chunk;
        }
        if (copied < len) dst[copied] = '\0';
        next_off = foff + static_cast<uint32_t>(copied);
        return static_cast<int32_t>(copied);
    }

    bool set_inode_block(uint32_t ino, uint8_t ino_raw[128], uint32_t lbn, uint32_t blk) {
        if ((rd_le32(ino_raw + ext2::kInoFlags) & ext2::kExtentsFl) != 0 &&
            rd_le16(ino_raw + ext2::kInoBlock) == ext2::kExtMagic) {
            return ext4_set_block(ino, ino_raw, lbn, blk);
        }
        if (lbn < 12) {
            wr_le32(ino_raw + ext2::kInoBlock + lbn * 4, blk);
            return true;
        }
        const uint32_t ppb = block_size / 4;
        if (lbn < 12 + ppb) {
            uint32_t ind = rd_le32(ino_raw + ext2::kInoBlock + ext2::kIndBlock * 4);
            if (ind == 0) {
                ind = alloc_block();
                if (ind == 0) return false;
                wr_le32(ino_raw + ext2::kInoBlock + ext2::kIndBlock * 4, ind);
                wr_le32(ino_raw + ext2::kInoBlocks, rd_le32(ino_raw + ext2::kInoBlocks) + sec_per_blk);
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
            uint32_t dind = rd_le32(ino_raw + ext2::kInoBlock + ext2::kDIndBlock * 4);
            if (dind == 0) {
                dind = alloc_block();
                if (dind == 0) return false;
                wr_le32(ino_raw + ext2::kInoBlock + ext2::kDIndBlock * 4, dind);
                wr_le32(ino_raw + ext2::kInoBlocks, rd_le32(ino_raw + ext2::kInoBlocks) + sec_per_blk);
            }
            static uint8_t d1buf[4096];
            if (!read_block(dind, d1buf)) return false;
            uint32_t l2_blk = rd_le32(d1buf + l1_idx * 4);
            if (l2_blk == 0) {
                l2_blk = alloc_block();
                if (l2_blk == 0) return false;
                wr_le32(d1buf + l1_idx * 4, l2_blk);
                if (!write_block(dind, d1buf)) return false;
                wr_le32(ino_raw + ext2::kInoBlocks, rd_le32(ino_raw + ext2::kInoBlocks) + sec_per_blk);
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
        uint32_t tind = rd_le32(ino_raw + ext2::kInoBlock + ext2::kTIndBlock * 4);
        if (tind == 0) {
            tind = alloc_block();
            if (tind == 0) return false;
            wr_le32(ino_raw + ext2::kInoBlock + ext2::kTIndBlock * 4, tind);
            wr_le32(ino_raw + ext2::kInoBlocks, rd_le32(ino_raw + ext2::kInoBlocks) + sec_per_blk);
        }
        static uint8_t t1buf[4096], t2buf[4096], t3buf[4096];
        if (!read_block(tind, t1buf)) return false;
        uint32_t t2_blk = rd_le32(t1buf + t1_idx * 4);
        if (t2_blk == 0) {
            t2_blk = alloc_block();
            if (t2_blk == 0) return false;
            wr_le32(t1buf + t1_idx * 4, t2_blk);
            if (!write_block(tind, t1buf)) return false;
            wr_le32(ino_raw + ext2::kInoBlocks, rd_le32(ino_raw + ext2::kInoBlocks) + sec_per_blk);
        }
        if (!read_block(t2_blk, t2buf)) return false;
        uint32_t t3_blk = rd_le32(t2buf + t2_idx * 4);
        if (t3_blk == 0) {
            t3_blk = alloc_block();
            if (t3_blk == 0) return false;
            wr_le32(t2buf + t2_idx * 4, t3_blk);
            if (!write_block(t2_blk, t2buf)) return false;
            wr_le32(ino_raw + ext2::kInoBlocks, rd_le32(ino_raw + ext2::kInoBlocks) + sec_per_blk);
        }
        if (!read_block(t3_blk, t3buf)) return false;
        wr_le32(t3buf + t3_idx * 4, blk);
        return write_block(t3_blk, t3buf);
    }

    // Drop the suffix of an ext2 block tree, including empty indirect blocks.
    // Each recursion level owns a separate buffer on the single-threaded server.
    bool trim_tree(uint8_t* entry, unsigned depth, uint32_t keep, uint32_t& released) {
        const uint32_t blk = rd_le32(entry);
        if (blk == 0) return true;
        if (depth != 0) {
            static uint8_t buffers[3][4096];
            uint8_t* table = buffers[depth - 1];
            if (!read_block(blk, table)) return false;
            const uint32_t count = block_size / 4;
            const uint32_t span = depth == 1 ? 1 : (depth == 2 ? count : count * count);
            bool any = false;
            for (uint32_t i = 0; i < count; ++i) {
                uint8_t* child = table + i * 4;
                if (keep < span && !trim_tree(child, depth - 1, keep, released)) return false;
                if (rd_le32(child)) any = true;
                keep = keep > span ? keep - span : 0;
            }
            if (any) return write_block(blk, table);
        }
        // Freed after the referencing tables and inode are written, so an I/O error cannot cross-link it.
        if (!released_blocks) released_blocks = gpu::make<gpu::Vec<uint32_t>>();
        if (!released_blocks || !released_blocks->push(blk)) release_failed = true;
        wr_le32(entry, 0);
        ++released;
        return true;
    }

    // Frees the blocks of the last shrink once its inode is on disk; otherwise they stay allocated (leaked).
    void settle_released(bool inode_written) {
        if (released_blocks) {
            if (inode_written && !release_failed)
                for (size_t i = 0; i < released_blocks->size(); ++i) free_block((*released_blocks)[i]);
            released_blocks->clear();
        }
        release_failed = false;
    }

    bool resize_inode(uint8_t raw[128], uint32_t size) {
        settle_released(false);
        const uint32_t old_size = rd_le32(raw + ext2::kInoSize);
        if ((rd_le32(raw + ext2::kInoFlags) & ext2::kExtentsFl) != 0 &&
            rd_le16(raw + ext2::kInoBlock) == ext2::kExtMagic) {
            if (size != 0 && size < old_size) return false;
            if (size == 0) {
                ext4_free_node(raw + ext2::kInoBlock, 0);
                ext4_init_inode_extents(raw);
                wr_le32(raw + ext2::kInoBlocks, 0);
            }
        } else if (size < old_size || size == 0) {
            uint32_t keep = (size + block_size - 1) / block_size;
            uint32_t released = 0;
            uint32_t span = 1;
            for (unsigned i = 0; i < 15; ++i) {
                const unsigned depth = i < 12 ? 0 : i - 11;
                if (depth) span *= block_size / 4;
                if (keep < span && !trim_tree(raw + ext2::kInoBlock + 4 * i, depth, keep, released))
                    return false;
                keep = keep > span ? keep - span : 0;
            }
            const uint32_t sectors = rd_le32(raw + ext2::kInoBlocks);
            const uint32_t freed = released * sec_per_blk;
            wr_le32(raw + ext2::kInoBlocks, sectors > freed ? sectors - freed : 0);
        }
        // Holes already read as zero. Clear the retained partial block as well.
        const uint32_t end = size < old_size ? size : old_size;
        if (size != old_size && end % block_size) {
            uint32_t phys;
            if (!get_inode_block(raw, end / block_size, phys)) return false;
            if (phys) {
                static uint8_t tail[4096];
                if (!read_block(phys, tail)) return false;
                for (uint32_t i = end % block_size; i < block_size; ++i) tail[i] = 0;
                if (!write_block(phys, tail)) return false;
            }
        }
        wr_le32(raw + ext2::kInoSize, size);
        return true;
    }

    void free_inode_blocks(uint8_t raw[128]) {
        resize_inode(raw, 0);
    }

    // Gives back an inode without links, with its blocks.
    void release_inode(uint32_t ino, uint8_t raw[128]) {
        const uint16_t type = rd_le16(raw + ext2::kInoMode) & ext2::kSIfmt;
        if (type != ext2::kSIflnk || rd_le32(raw + ext2::kInoSize) > ext2::kFastSymlinkMax) free_inode_blocks(raw);
        for (size_t i = 0; i < 128; ++i) raw[i] = 0;
        settle_released(write_inode(ino, raw));
        free_inode(ino, type == ext2::kSIfdir);
    }

    // Files that are open but have no name are in the list that starts in the super block and goes on in i_dtime.
    // The next mount releases them if their last close never came.
    bool orphan_add(uint32_t ino, uint8_t raw[128]) {
        wr_le16(raw + ext2::kInoLinksCount, 0);
        wr_le32(raw + ext2::kInoDtime, rd_le32(sb_raw + ext2::kSbLastOrphan));
        if (!write_inode(ino, raw)) return false;
        wr_le32(sb_raw + ext2::kSbLastOrphan, ino);
        return flush_super_and_gd();
    }

    void orphan_release(uint32_t ino) {
        uint8_t raw[128], before[128];
        if (!read_inode(ino, raw)) return;
        const uint32_t next = rd_le32(raw + ext2::kInoDtime);
        uint32_t at = rd_le32(sb_raw + ext2::kSbLastOrphan);
        if (at == ino) {
            wr_le32(sb_raw + ext2::kSbLastOrphan, next);
        } else {
            for (uint32_t n = 0; at != 0 && n < inodes_count; ++n) {
                if (!read_inode(at, before)) return;
                const uint32_t follows = rd_le32(before + ext2::kInoDtime);
                if (follows == ino) break;
                at = follows;
            }
            if (at == 0) return;
            wr_le32(before + ext2::kInoDtime, next);
            if (!write_inode(at, before)) return;
        }
        release_inode(ino, raw);
        flush_super_and_gd();
    }

    // An entry with links stays a file: its deletion or an ext4 truncation did not reach the disk.
    void release_orphans() {
        if ((feature_incompat & ext2::kIncompatRecover) != 0) return;
        uint8_t raw[128];
        while (const uint32_t ino = rd_le32(sb_raw + ext2::kSbLastOrphan)) {
            const bool ok = ino > 10 && read_inode(ino, raw) && rd_le16(raw + ext2::kInoMode) != 0;
            if (ok && rd_le16(raw + ext2::kInoLinksCount) == 0) {
                orphan_release(ino);
                continue;
            }
            wr_le32(sb_raw + ext2::kSbLastOrphan, ok ? rd_le32(raw + ext2::kInoDtime) : 0);
            wr_le32(raw + ext2::kInoDtime, 0);
            if (ok) (void)write_inode(ino, raw);
            flush_super_and_gd();
        }
    }

    // Whether a request may change the volume. The first one clears the orphans, as a mount alone writes nothing.
    bool begin_write() {
        if (read_only) return false;
        if (!orphans_released) orphans_released = true, release_orphans();
        return true;
    }

    // Why a volume may only be read, by the rules for feature flags and the state; nullptr: it may be written.
    static const char* why_read_only(const uint8_t* sb) {
        const bool rev1 = rd_le32(sb + ext2::kSbRevLevel) >= ext2::kDynamicRev;
        const uint32_t ro = rev1 ? rd_le32(sb + ext2::kSbFeatureRoCompat) : 0u, state = rd_le16(sb + ext2::kSbState);
        constexpr uint32_t kKept = ext2::kRoCompatSparseSuper | ext2::kRoCompatLargeFile | ext2::kRoCompatHugeFile | ext2::kRoCompatDirNlink |
                                   ext2::kRoCompatExtraIsize | ext2::kRoCompatMetadataCsum;
        if (rev1 && (rd_le32(sb + ext2::kSbFeatureIncompat) & ext2::kIncompatRecover)) return "its journal has to be replayed";
        if (ro & ~kKept) return "it has features that writes would break, such as checksums";
        if (!(state & ext2::kStateValid) || (state & ext2::kStateError)) return "it was not unmounted cleanly";
        return nullptr;
    }

    static bool readable(const uint8_t* sb) {
        constexpr uint32_t kKnown = ext2::kIncompatFiletype | ext2::kIncompatRecover | ext2::kIncompatExtents | ext2::kIncompat64Bit |
                                    ext2::kIncompatFlexBg | ext2::kIncompatCsumSeed;
        return rd_le16(sb + ext2::kSbMagic) == ext2::kMagic &&
               (rd_le32(sb + ext2::kSbRevLevel) < ext2::kDynamicRev || !(rd_le32(sb + ext2::kSbFeatureIncompat) & ~kKnown));
    }

    // A symlink target may live in a recursive lookup's temporary buffer.
    struct MissingLeaf {
        uint32_t parent = 0;
        char name[256];
        size_t len = 0;
    };

    uint32_t dir_lookup(uint32_t dir_ino, const char* name, size_t nlen, MissingLeaf* missing = nullptr) {
        uint8_t ino_raw[128];
        if (!read_inode(dir_ino, ino_raw)) return 0;
        if ((rd_le16(ino_raw + ext2::kInoMode) & ext2::kSIfmt) != ext2::kSIfdir) return 0;
        const uint32_t dsize = rd_le32(ino_raw + ext2::kInoSize);
        const uint32_t nblks = (dsize + block_size - 1) / block_size;
        static uint8_t dbuf[4096];
        for (uint32_t b = 0; b < nblks; ++b) {
            uint32_t phys;
            if (!get_inode_block(ino_raw, b, phys) || phys == 0 || !read_block(phys, dbuf)) {
                missing = nullptr;
                continue;
            }
            uint32_t off = 0;
            while (off + ext2::kDeName <= block_size) {
                const uint32_t e_ino = rd_le32(dbuf + off);
                const uint16_t rec_len = rd_le16(dbuf + off + ext2::kDeRecLen);
                const uint8_t e_nlen = dbuf[off + ext2::kDeNameLen];
                if (rec_len < 8 + e_nlen || off + rec_len > block_size) break;
                if (e_ino != 0 && e_nlen == nlen) {
                    bool eq = true;
                    for (size_t i = 0; i < nlen; ++i) {
                        if (static_cast<char>(dbuf[off + ext2::kDeName + i]) != name[i]) { eq = false; break; }
                    }
                    if (eq) return e_ino;
                }
                off += rec_len;
            }
            if (off != block_size) missing = nullptr;
        }
        // Only a complete directory search can authorize a new entry.
        if (missing && nlen <= sizeof(missing->name)) {
            missing->parent = dir_ino;
            missing->len = nlen;
            for (size_t i = 0; i < nlen; ++i) missing->name[i] = name[i];
        }
        return 0;
    }

    bool dir_add_entry(uint32_t dir_ino, uint32_t child_ino, const char* name, size_t nlen, uint8_t ftype) {
        if (nlen == 0 || nlen > abi::kNameMax) return false;
        uint8_t ino_raw[128];
        if (!read_inode(dir_ino, ino_raw)) return false;
        const uint32_t need = static_cast<uint32_t>((8 + nlen + 3) & ~static_cast<size_t>(3));
        const uint32_t dsize = rd_le32(ino_raw + ext2::kInoSize);
        const uint32_t nblks = (dsize + block_size - 1) / block_size;
        static uint8_t dbuf[4096];
        for (uint32_t b = 0; b < nblks; ++b) {
            uint32_t phys;
            if (!get_inode_block(ino_raw, b, phys)) return false;
            if (!phys) continue;
            if (!read_block(phys, dbuf)) return false;
            uint32_t off = 0;
            const uint32_t dir_lim = has_metadata_csum ? (block_size - 12u) : block_size;
            while (off + ext2::kDeName <= dir_lim) {
                const uint32_t e_ino = rd_le32(dbuf + off);
                const uint16_t rec_len = rd_le16(dbuf + off + ext2::kDeRecLen);
                const uint8_t e_nlen = dbuf[off + ext2::kDeNameLen];
                if (rec_len < 8 || off + rec_len > block_size) break;
                if (e_ino == 0 && rec_len == 12u && e_nlen == 0 && dbuf[off + ext2::kDeFileType] == ext2::kFtDirCsum) break;
                const uint32_t actual = (e_ino == 0) ? 0u : static_cast<uint32_t>((8 + e_nlen + 3) & ~3u);
                if (e_ino == 0 && rec_len >= need) {
                    wr_le32(dbuf + off, child_ino);
                    dbuf[off + ext2::kDeNameLen] = static_cast<uint8_t>(nlen);
                    dbuf[off + ext2::kDeFileType] = ftype;
                    for (size_t i = 0; i < nlen; ++i) dbuf[off + ext2::kDeName + i] = static_cast<uint8_t>(name[i]);
                    if ((rd_le32(ino_raw + ext2::kInoFlags) & ext2::kIndexFl) != 0u) {
                        wr_le32(ino_raw + ext2::kInoFlags, rd_le32(ino_raw + ext2::kInoFlags) & ~ext2::kIndexFl);
                        (void)write_inode(dir_ino, ino_raw);
                    }
                    stamp_dir_block(dir_ino, ino_raw, dbuf);
                    return write_block(phys, dbuf);
                }
                if (e_ino != 0 && rec_len >= actual + need) {
                    const uint16_t rem = static_cast<uint16_t>(rec_len - actual);
                    wr_le16(dbuf + off + ext2::kDeRecLen, static_cast<uint16_t>(actual));
                    const uint32_t noff = off + actual;
                    wr_le32(dbuf + noff, child_ino);
                    wr_le16(dbuf + noff + ext2::kDeRecLen, rem);
                    dbuf[noff + ext2::kDeNameLen] = static_cast<uint8_t>(nlen);
                    dbuf[noff + ext2::kDeFileType] = ftype;
                    for (size_t i = 0; i < nlen; ++i) dbuf[noff + ext2::kDeName + i] = static_cast<uint8_t>(name[i]);
                    if ((rd_le32(ino_raw + ext2::kInoFlags) & ext2::kIndexFl) != 0u) {
                        wr_le32(ino_raw + ext2::kInoFlags, rd_le32(ino_raw + ext2::kInoFlags) & ~ext2::kIndexFl);
                        (void)write_inode(dir_ino, ino_raw);
                    }
                    stamp_dir_block(dir_ino, ino_raw, dbuf);
                    return write_block(phys, dbuf);
                }
                off += rec_len;
            }
        }
        // Allocate a new directory block if existing blocks are full.
        const uint32_t nb = alloc_block();
        if (nb == 0) return false;
        if (!set_inode_block(dir_ino, ino_raw, nblks, nb)) { free_block(nb); return false; }
        for (uint32_t k = 0; k < block_size; ++k) dbuf[k] = 0;
        wr_le32(dbuf + ext2::kDeInode, child_ino);
        wr_le16(dbuf + ext2::kDeRecLen, static_cast<uint16_t>(has_metadata_csum ? block_size - 12u : block_size));
        dbuf[ext2::kDeNameLen] = static_cast<uint8_t>(nlen);
        dbuf[ext2::kDeFileType] = ftype;
        for (size_t i = 0; i < nlen; ++i) dbuf[ext2::kDeName + i] = static_cast<uint8_t>(name[i]);
        if ((rd_le32(ino_raw + ext2::kInoFlags) & ext2::kIndexFl) != 0u) {
            wr_le32(ino_raw + ext2::kInoFlags, rd_le32(ino_raw + ext2::kInoFlags) & ~ext2::kIndexFl);
        }
        stamp_dir_block(dir_ino, ino_raw, dbuf);
        if (!write_block(nb, dbuf)) return false;
        wr_le32(ino_raw + ext2::kInoSize, dsize + block_size);
        wr_le32(ino_raw + ext2::kInoBlocks, rd_le32(ino_raw + ext2::kInoBlocks) + sec_per_blk);
        return write_inode(dir_ino, ino_raw);
    }

    bool dir_is_empty(uint32_t dir_ino) {
        uint8_t ino_raw[128];
        if (!read_inode(dir_ino, ino_raw)) return false;
        const uint32_t dsize = rd_le32(ino_raw + ext2::kInoSize);
        const uint32_t nblks = (dsize + block_size - 1) / block_size;
        static uint8_t dbuf[4096];
        for (uint32_t b = 0; b < nblks; ++b) {
            uint32_t phys;
            if (!get_inode_block(ino_raw, b, phys)) return false;
            if (!phys) continue;
            if (!read_block(phys, dbuf)) return false;
            uint32_t off = 0;
            while (off + ext2::kDeName <= block_size) {
                const uint32_t eino = rd_le32(dbuf + off);
                const uint16_t rlen = rd_le16(dbuf + off + ext2::kDeRecLen);
                const uint8_t nlen = dbuf[off + ext2::kDeNameLen];
                if (rlen < 8 || off + rlen > block_size) break;
                if (eino != 0) {
                    const bool is_dot = (nlen == 1 && dbuf[off + ext2::kDeName] == '.');
                    const bool is_dotdot = (nlen == 2 && dbuf[off + ext2::kDeName] == '.' && dbuf[off + ext2::kDeName + 1] == '.');
                    if (!is_dot && !is_dotdot) return false;
                }
                off += rlen;
            }
        }
        return true;
    }

    void adjust_parent_links(uint32_t parent_ino, int delta) {
        uint8_t raw[128];
        if (!read_inode(parent_ino, raw)) return;
        const uint16_t links = rd_le16(raw + ext2::kInoLinksCount);
        if (delta < 0 && links <= 1) return;
        wr_le16(raw + ext2::kInoLinksCount, static_cast<uint16_t>(links + delta));
        write_inode(parent_ino, raw);
    }

    void dir_set_dotdot(uint32_t dir_ino, uint32_t new_parent) {
        uint8_t ino_raw[128];
        if (!read_inode(dir_ino, ino_raw)) return;
        uint32_t phys;
        if (!get_inode_block(ino_raw, 0, phys) || !phys) return;
        static uint8_t dbuf[4096];
        if (!read_block(phys, dbuf)) return;
        uint32_t off = 0;
        while (off + ext2::kDeName <= block_size) {
            const uint16_t rlen = rd_le16(dbuf + off + ext2::kDeRecLen);
            const uint8_t nlen = dbuf[off + ext2::kDeNameLen];
            if (rlen < 8 || off + rlen > block_size) break;
            if (nlen == 2 && dbuf[off + ext2::kDeName] == '.' && dbuf[off + ext2::kDeName + 1] == '.') {
                wr_le32(dbuf + off, new_parent);
                stamp_dir_block(dir_ino, ino_raw, dbuf);
                write_block(phys, dbuf);
                return;
            }
            off += rlen;
        }
    }

    bool dir_remove_entry(uint32_t dir_ino, const char* name, size_t nlen, uint32_t* removed_ino) {
        uint8_t ino_raw[128];
        if (!read_inode(dir_ino, ino_raw)) return false;
        const uint32_t dsize = rd_le32(ino_raw + ext2::kInoSize);
        const uint32_t nblks = (dsize + block_size - 1) / block_size;
        static uint8_t dbuf[4096];
        for (uint32_t b = 0; b < nblks; ++b) {
            uint32_t phys;
            if (!get_inode_block(ino_raw, b, phys)) return false;
            if (!phys) continue;
            if (!read_block(phys, dbuf)) return false;
            uint32_t off = 0;
            uint32_t prev_off = 0xFFFFFFFFu;
            while (off + ext2::kDeName <= block_size) {
                const uint32_t e_ino = rd_le32(dbuf + off);
                const uint16_t rec_len = rd_le16(dbuf + off + ext2::kDeRecLen);
                const uint8_t e_nlen = dbuf[off + ext2::kDeNameLen];
                if (rec_len < 8 || off + rec_len > block_size) break;
                if (e_ino != 0 && e_nlen == nlen) {
                    bool eq = true;
                    for (size_t i = 0; i < nlen; ++i) {
                        if (static_cast<char>(dbuf[off + ext2::kDeName + i]) != name[i]) { eq = false; break; }
                    }
                    if (eq) {
                        *removed_ino = e_ino;
                        if (prev_off != 0xFFFFFFFFu) {
                            const uint16_t prev_len = rd_le16(dbuf + prev_off + ext2::kDeRecLen);
                            wr_le16(dbuf + prev_off + ext2::kDeRecLen, static_cast<uint16_t>(prev_len + rec_len));
                        } else {
                            wr_le32(dbuf + off, 0);
                        }
                        if ((rd_le32(ino_raw + ext2::kInoFlags) & ext2::kIndexFl) != 0u) {
                            wr_le32(ino_raw + ext2::kInoFlags, rd_le32(ino_raw + ext2::kInoFlags) & ~ext2::kIndexFl);
                            (void)write_inode(dir_ino, ino_raw);
                        }
                        stamp_dir_block(dir_ino, ino_raw, dbuf);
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
        if ((rd_le16(raw + ext2::kInoMode) & ext2::kSIfmt) != ext2::kSIflnk) return abi::kErrInval;
        const uint32_t size = rd_le32(raw + ext2::kInoSize);
        const uint32_t count = size < cap ? size : cap;
        if (size <= ext2::kFastSymlinkMax && rd_le32(raw + ext2::kInoBlocks) == 0) {
            for (uint32_t i = 0; i < count; ++i) out[i] = static_cast<char>(raw[ext2::kInoBlock + i]);
            return static_cast<int32_t>(count);
        }
        uint32_t copied = 0;
        while (copied < count) {
            uint32_t phys;
            if (!get_inode_block(raw, copied / block_size, phys)) return abi::kErrIo;
            if (!phys) return abi::kErrInval;
            const uint8_t* block = cache_get(phys);
            if (!block) return abi::kErrIo;
            const uint32_t remain = count - copied;
            const uint32_t chunk = remain < block_size ? remain : block_size;
            for (uint32_t i = 0; i < chunk; ++i) out[copied + i] = static_cast<char>(block[i]);
            copied += chunk;
        }
        return static_cast<int32_t>(copied);
    }

    uint32_t resolve_path(const char* rel, size_t rlen, bool follow_final = true,
                          MissingLeaf* missing = nullptr, uint32_t start_ino = ext2::kRootIno, int depth = 0) {
        if (depth > 8) return 0;
        uint32_t cur = start_ino;
        size_t p = 0;
        while (p < rlen) {
            while (p < rlen && rel[p] == '/') ++p;
            if (p >= rlen) break;
            size_t start = p;
            while (p < rlen && rel[p] != '/') ++p;
            const uint32_t parent = cur;
            // Follow final links to their creation site, never create an intermediate component.
            MissingLeaf* leaf = p == rlen ? missing : nullptr;
            cur = dir_lookup(parent, rel + start, p - start, leaf);
            if (cur == 0) return 0;
            uint8_t sraw[128];
            if ((p < rlen || follow_final) && read_inode(cur, sraw) && (rd_le16(sraw + ext2::kInoMode) & ext2::kSIfmt) == ext2::kSIflnk) {
                char target[512];
                const int32_t tlen = read_link(sraw, target, sizeof(target));
                if (tlen <= 0 || static_cast<uint32_t>(tlen) >= sizeof(target)) return 0;
                const char* tp = target;
                size_t tl = static_cast<size_t>(tlen);
                const uint32_t target_root = tp[0] == '/' ? ext2::kRootIno : parent;
                if (tl >= 5 && tp[0] == '/' && tp[1] == 'e' && tp[2] == 'x' && tp[3] == 't' && tp[4] == '2' &&
                    (tl == 5 || tp[5] == '/')) {
                    tp += 5;
                    tl -= 5;
                }
                cur = resolve_path(tp, tl, true, leaf, target_root, depth + 1);
                if (cur == 0) return 0;
            }
        }
        return cur;
    }

    bool fsync_all() {
        flush_trim();
        bool ok = !sb_gd_dirty || flush_super_and_gd();
        if (!blk_cache.flush_all([&](uint64_t blk, uint8_t* data) {
                return blk_io_direct(true, static_cast<uint32_t>(blk), data);
            })) ok = false;
        if (!g_use_mem_disk) {
            abi::Sqe sync = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd), 0, 0, 0, 302);
            sync.flags = abi::kSqeFlagShm;
            sync.aux[0] = shm_id;
            sync.aux[1] = abi::kBlkSyncDrive;
            if (usr::call_service(*ring, sync) < 0) ok = false;
        }
        return ok;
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
            *parent_ino = ext2::kRootIno;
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
        wr_le32(sb + ext2::kSbInodesCount, 32);              // s_inodes_count
        wr_le32(sb + ext2::kSbBlocksCount, kMemDiskBlocks);  // s_blocks_count
        wr_le32(sb + ext2::kSbFreeBlocksCount, kMemDiskBlocks - 12); // s_free_blocks_count
        wr_le32(sb + ext2::kSbFreeInodesCount, 32 - 12);        // s_free_inodes_count
        wr_le32(sb + ext2::kSbFirstDataBlock, 1);              // s_first_data_block
        wr_le32(sb + ext2::kSbLogBlockSize, 0);              // s_log_block_size (1024B)
        wr_le32(sb + ext2::kSbBlocksPerGroup, kMemDiskBlocks); // s_blocks_per_group
        wr_le32(sb + ext2::kSbInodesPerGroup, 32);             // s_inodes_per_group
        wr_le16(sb + ext2::kSbMagic, ext2::kMagic);     // s_magic
        wr_le32(sb + ext2::kSbRevLevel, 1);              // s_rev_level
        wr_le32(sb + ext2::kSbFirstIno, 11);             // s_first_ino
        wr_le16(sb + ext2::kSbInodeSize, 128);            // s_inode_size

        uint8_t* gd = g_mem_disk + 2 * 1024;
        wr_le32(gd + ext2::kGdBlockBitmap, 3);               // bg_block_bitmap
        wr_le32(gd + ext2::kGdInodeBitmap, 4);               // bg_inode_bitmap
        wr_le32(gd + ext2::kGdInodeTable, 5);               // bg_inode_table
        wr_le16(gd + ext2::kGdFreeBlocksCount, static_cast<uint16_t>(kMemDiskBlocks - 12));
        wr_le16(gd + ext2::kGdFreeInodesCount, 32 - 12);
        wr_le16(gd + ext2::kGdUsedDirsCount, 2);              // bg_used_dirs_count (root + /etc)

        // Mark blocks 1..11 used in block bitmap (bits 0..10).
        uint8_t* bbm = g_mem_disk + 3 * 1024;
        bbm[0] = 0xFF; bbm[1] = 0x07;
        // Mark inodes 1..12 used in inode bitmap (bits 0..11).
        uint8_t* ibm = g_mem_disk + 4 * 1024;
        ibm[0] = 0xFF; ibm[1] = 0x0F;

        auto ino_ptr = [&](uint32_t ino) -> uint8_t* { return g_mem_disk + 5 * 1024 + (ino - 1) * 128; };
        // Inode 2: / (root dir, block 9)
        uint8_t* r = ino_ptr(2);
        wr_le16(r + ext2::kInoMode, ext2::kSIfdir | 0755); wr_le32(r + ext2::kInoSize, 1024); wr_le16(r + ext2::kInoLinksCount, 3); wr_le32(r + ext2::kInoBlocks, 2); wr_le32(r + ext2::kInoBlock, 9);
        uint8_t* rdir = g_mem_disk + 9 * 1024;
        wr_le32(rdir + 0, 2); wr_le16(rdir + 4, 12); rdir[6] = 1; rdir[7] = 2; rdir[8] = '.';
        wr_le32(rdir + 12, 2); wr_le16(rdir + 16, 12); rdir[18] = 2; rdir[19] = 2; rdir[20] = '.'; rdir[21] = '.';
        wr_le32(rdir + 24, 11); wr_le16(rdir + 28, 1000); rdir[30] = 3; rdir[31] = 2;
        rdir[32] = 'e'; rdir[33] = 't'; rdir[34] = 'c';

        // Inode 11: /etc (dir, block 10)
        uint8_t* e = ino_ptr(11);
        wr_le16(e + ext2::kInoMode, ext2::kSIfdir | 0755); wr_le32(e + ext2::kInoSize, 1024); wr_le16(e + ext2::kInoLinksCount, 2); wr_le32(e + ext2::kInoBlocks, 2); wr_le32(e + ext2::kInoBlock, 10);
        uint8_t* edir = g_mem_disk + 10 * 1024;
        wr_le32(edir + 0, 11); wr_le16(edir + 4, 12); edir[6] = 1; edir[7] = 2; edir[8] = '.';
        wr_le32(edir + 12, 2); wr_le16(edir + 16, 12); edir[18] = 2; edir[19] = 2; edir[20] = '.'; edir[21] = '.';
        wr_le32(edir + 24, 12); wr_le16(edir + 28, 1000); edir[30] = 9; edir[31] = 1;
        static constexpr char kHn[] = "hello.txt";
        for (size_t i = 0; i < 9; ++i) edir[32 + i] = static_cast<uint8_t>(kHn[i]);

        // Inode 12: /etc/hello.txt (file, block 11)
        static constexpr char kHello[] = "hello from real Linux ext2!";
        uint8_t* f = ino_ptr(12);
        wr_le16(f + ext2::kInoMode, ext2::kSIfreg | 0644); wr_le32(f + ext2::kInoSize, sizeof(kHello) - 1); wr_le16(f + ext2::kInoLinksCount, 1); wr_le32(f + ext2::kInoBlocks, 2); wr_le32(f + ext2::kInoBlock, 11);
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
        // The super block gives the size of the image.
        uint8_t head[2048];
        auto read_at = [&](size_t off, uint32_t len) {
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(tfd), 0, len, 0, 313);
            rd.flags = abi::kSqeFlagShm;
            rd.aux[0] = shm_id;
            rd.offset = 0;
            rd.aux[1] = off;
            int32_t rn = abi::kErrAgain;
            while (rn == abi::kErrAgain) rn = usr::ring_call(*ring, rd);
            return rn;
        };
        size_t off = 0;
        for (int32_t rn = rn0; rn > 0;) {
            for (int32_t i = 0; i < rn && off < sizeof(head); ++i) head[off++] = static_cast<uint8_t>(shm_buf[i]);
            if (off == sizeof(head)) break;
            rn = read_at(off, static_cast<uint32_t>(sizeof(head) - off < 1024u ? sizeof(head) - off : 1024u));
        }
        const uint8_t* sb = head + ext2::kSuperOffset;
        const uint32_t log_bs = off == sizeof(head) ? rd_le32(sb + ext2::kSbLogBlockSize) : 3u;
        const size_t bytes = log_bs <= 2u && rd_le16(sb + ext2::kSbMagic) == ext2::kMagic
                                 ? static_cast<size_t>(rd_le32(sb + ext2::kSbBlocksCount)) << (10u + log_bs) : 0;
        uint64_t va = 0;
        abi::Sqe msq = usr::make_sqe(abi::OpCode::kMap, 0, 0, static_cast<uint32_t>(bytes),
                                     abi::kProtRead | abi::kProtWrite | abi::kMapLazy, 312);
        msq.aux[0] = reinterpret_cast<uintptr_t>(&va);
        if (bytes < sizeof(head) || bytes > 0xFFFFF000u || usr::ring_call(*ring, msq) != 0 || va == 0) {
            usr::ring_call(*ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(tfd), 0, 0, 0, 311));
            return false;
        }
        auto* ram = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(va));
        for (size_t i = 0; i < sizeof(head); ++i) ram[i] = head[i];
        while (off < bytes) {
            const int32_t rn = read_at(off, static_cast<uint32_t>(bytes - off < 1024u ? bytes - off : 1024u));
            if (rn <= 0) break;
            for (int32_t i = 0; i < rn; ++i) ram[off + static_cast<size_t>(i)] = static_cast<uint8_t>(shm_buf[i]);
            off += static_cast<size_t>(rn);
        }
        usr::ring_call(*ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(tfd), 0, 0, 0, 311));
        g_ram_image_bytes = bytes;
        g_ram_image = ram;
        g_ram_source = "tftp";
        g_use_mem_disk = true;
        return true;
    }

    // Without a volume, /ext2 is in memory.
    bool mount(bool rw, bool tftp) {
        bool ok = blk_fd >= 0 && blk_read_sector(*ring, blk_fd, shm_id, shm_buf, ext2::kSuperOffset / 512u, sb_raw) &&
                  blk_read_sector(*ring, blk_fd, shm_id, shm_buf, ext2::kSuperOffset / 512u + 1u, sb_raw + 512) &&
                  readable(sb_raw);
        read_only = !ok ? nullptr : rw ? why_read_only(sb_raw) : "not mounted with rw";
        orphans_released = false;
        if (read_only && rw) usr::KlogLine(*ring).s("[ext2] mounted read only: ").s(read_only);
        if (!ok && rd_le16(sb_raw + ext2::kSbMagic) == ext2::kMagic) usr::KlogLine(*ring).s("[ext2] not mounted: unknown features");
        if (!ok) {
            if (blk_fd >= 0 && !is_root) return false;
#if defined(KRNL_BOOT_TOOLS)
            if (!tftp) {
                g_ram_image = g_boot_tools_start;
                g_ram_image_bytes = static_cast<size_t>(g_boot_tools_end - g_boot_tools_start);
                g_ram_source = "boot-tools";
                g_use_mem_disk = true;
            }
#endif
            if (!g_use_mem_disk && (!tftp || !try_tftp_ramdisk())) {
                format_mem_fallback();
            }
            blk_read_sector(*ring, blk_fd, shm_id, shm_buf, ext2::kSuperOffset / 512u, sb_raw);
            blk_read_sector(*ring, blk_fd, shm_id, shm_buf, ext2::kSuperOffset / 512u + 1u, sb_raw + 512);
        }
        inodes_count      = rd_le32(sb_raw + ext2::kSbInodesCount);
        blocks_count      = rd_le32(sb_raw + ext2::kSbBlocksCount);
        free_blocks_count = rd_le32(sb_raw + ext2::kSbFreeBlocksCount);
        free_inodes_count = rd_le32(sb_raw + ext2::kSbFreeInodesCount);
        first_data_block  = rd_le32(sb_raw + ext2::kSbFirstDataBlock);
        const uint32_t log_bs = rd_le32(sb_raw + ext2::kSbLogBlockSize);
        if (log_bs > 2u) return false; // support 1 KiB, 2 KiB, 4 KiB blocks
        block_size        = 1024u << log_bs;
        sec_per_blk       = block_size / 512u;
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
        constexpr size_t kExt2CacheMinBytes = 256u * 1024u;
        constexpr size_t kExt2CacheMaxBytes = 16u * 1024u * 1024u;
        constexpr uint32_t kInodeMinEntries = 512u;
        constexpr uint32_t kInodeMaxEntries = 4096u;
#else
        constexpr size_t kExt2CacheMinBytes = 128u * 1024u;
        constexpr size_t kExt2CacheMaxBytes = 2u * 1024u * 1024u;
        constexpr uint32_t kInodeMinEntries = 256u;
        constexpr uint32_t kInodeMaxEntries = 1024u;
#endif
        if (!blk_cache.init_scaled(*ring, block_size, 4u, kExt2CacheMinBytes, kExt2CacheMaxBytes, 8u)) {
            return false;
        }
        inode_cache.init_scaled(*ring, 1u, kInodeMinEntries, kInodeMaxEntries, 32u);
        blocks_per_group  = rd_le32(sb_raw + ext2::kSbBlocksPerGroup);
        inodes_per_group  = rd_le32(sb_raw + ext2::kSbInodesPerGroup);
        if (blocks_per_group == 0 || inodes_per_group == 0) return false;
        const uint32_t rev = rd_le32(sb_raw + ext2::kSbRevLevel);
        inode_size        = (rev >= ext2::kDynamicRev) ? rd_le16(sb_raw + ext2::kSbInodeSize) : ext2::kGoodOldInodeSize;
        if (inode_size < ext2::kGoodOldInodeSize) inode_size = ext2::kGoodOldInodeSize;
        feature_incompat  = (rev >= ext2::kDynamicRev) ? rd_le32(sb_raw + ext2::kSbFeatureIncompat) : 0u;
        feature_ro_compat = (rev >= ext2::kDynamicRev) ? rd_le32(sb_raw + ext2::kSbFeatureRoCompat) : 0u;
        want_extra_isize  = (rev >= ext2::kDynamicRev) ? rd_le16(sb_raw + ext2::kSbWantExtraIsize) : 0u;
        is_ext4           = (feature_incompat & ext2::kIncompatExtents) != 0;
        has_metadata_csum = (feature_ro_compat & ext2::kRoCompatMetadataCsum) != 0u;
        csum_seed         = !has_metadata_csum ? 0u
                            : (feature_incompat & ext2::kIncompatCsumSeed) ? rd_le32(sb_raw + ext2::kSbChecksumSeed)
                            : crc32c_raw(~0u, sb_raw + ext2::kSbUuid, ext2::kUuidLen);
        desc_size         = ((feature_incompat & ext2::kIncompat64Bit) != 0) ? rd_le16(sb_raw + ext2::kSbDescSize) : ext2::kDescSize;
        if (desc_size < ext2::kDescSize) desc_size = ext2::kDescSize;
        if (desc_size > ext2::kDescSize64) desc_size = ext2::kDescSize64;
        const uint32_t data_blks = (blocks_count > first_data_block) ? (blocks_count - first_data_block) : 1u;
        num_groups = (data_blks + blocks_per_group - 1u) / blocks_per_group;
        if (num_groups == 0) num_groups = 1u;
        if (num_groups > 65536u) num_groups = 65536u;
        const uint32_t gd_bytes = num_groups * desc_size;
        gd_blocks = (gd_bytes + block_size - 1u) / block_size;
        gd_raw = reinterpret_cast<uint8_t*>(
            usr::cache_kmap_alloc(*ring, static_cast<size_t>(gd_blocks) * block_size, &gd_map_bytes));
        if (!gd_raw) return false;
        sb_gd_dirty = false;

        const uint32_t gd_blk = (block_size == 1024u) ? 2u : 1u;
        for (uint32_t b = 0; b < gd_blocks; ++b) {
            if (!read_block(gd_blk + b, gd_raw + static_cast<size_t>(b) * block_size)) return false;
        }
        bg_block_bitmap = gd_block_bitmap(0);
        bg_inode_bitmap = gd_inode_bitmap(0);
        bg_inode_table  = gd_inode_table(0);
        bg_free_blocks  = gd_free_blocks(0);
        bg_free_inodes  = gd_free_inodes(0);
        return true;
    }
};

struct OpenFid {
    bool used;
    bool writable;
    uint32_t ino;
    uint32_t next_off; // end of the last read, to detect sequential reads
    bool deleted;      // has no name any more
};

constexpr uint32_t kCtlFid = 0x7FFFFFFFu; // above all open files
constexpr uint32_t kStatFsFid = 0x7FFFFFFEu;
usr::OpenFiles<OpenFid> g_fids;
usr::ClientChains g_chains;

bool is_open(uint32_t ino, bool deleted) {
    bool found = false;
    for (size_t i = 0; i < g_fids.size(); ++i) {
        if (!g_fids[i].used || g_fids[i].ino != ino) continue;
        g_fids[i].deleted = g_fids[i].deleted || deleted;
        found = true;
    }
    return found;
}

// After the last link is gone: those who have the file open keep it.
void drop_inode(Ext2Fs& fs, uint32_t ino, uint8_t raw[128]) {
    if (is_open(ino, true)) (void)fs.orphan_add(ino, raw);
    else fs.release_inode(ino, raw);
}

void close_file(Ext2Fs& fs, uint32_t fid) {
    if (!g_fids.open(fid)) return;
    const OpenFid f = g_fids[fid - 1u];
    g_fids.close(fid);
    if (f.deleted && !is_open(f.ino, false)) fs.orphan_release(f.ino);
}

bool is_dot_or_dotdot(const char* s, size_t n) {
    return (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.');
}


} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);
    usr::init_heap(&ring);

    const int32_t shm_id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, kExt2ShmBytes, 0, 100));
    char* shm_buf = shm_id > 0 ? reinterpret_cast<char*>(usr::shm_map(ring, static_cast<uint32_t>(shm_id), kExt2ShmBytes)) : nullptr;
    const int32_t run_shm_id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, kExt2RunBytes, 0, 104));
    const uintptr_t run_va = run_shm_id > 0 ? usr::shm_map(ring, static_cast<uint32_t>(run_shm_id), kExt2RunBytes) : 0;
    const bool run_ok = run_va != 0;

    static constexpr char kRoot[] = "/ext2";
    const usr::MountArgs args(ring);
    const char* const at = args.at ? args.at : kRoot;
    const bool tftp = args.dev && usr::volume::same(args.dev, "tftp", 5, false);
    const int32_t blk_fd = tftp ? -1 : args.open(ring);
    if (args.dev && blk_fd < 0 && !args.root) usr::exit(ring, 1);

    static Ext2Fs fs{};
    fs.ring = &ring;
    fs.blk_fd = blk_fd;
    fs.is_root = args.root;
    fs.shm_id = static_cast<uint32_t>(shm_id);
    fs.shm_buf = shm_buf;
    fs.run_shm_id = run_ok ? static_cast<uint32_t>(run_shm_id) : 0u;
    fs.run_buf = run_ok ? reinterpret_cast<uint8_t*>(run_va) : nullptr;
    if (!fs.mount(args.rw, tftp) && !args.root && args.dev) usr::exit(ring, 1);

    auto serve = usr::make_sqe(abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(at),
        static_cast<uint32_t>(usr::cstr_len(at)), abi::kServePrefix | abi::kServeBatch | abi::kServeFiles |
        abi::kServeFsSpace | (fs.read_only ? abi::kServeReadOnly : 0u), 102);
    serve.aux[0] = static_cast<uint32_t>(abi::FsType::kExt2);
    const int32_t ep_root = usr::ring_call(ring, serve);

    abi::IpcMsg msg;
    for (bool ending = false;;) {
        const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcRecv,
                                                             static_cast<uint32_t>(ep_root),
                                                             reinterpret_cast<uintptr_t>(&msg),
                                                             sizeof(msg), 0, 103));
        if (r <= 0) continue;

        int32_t reply_status = abi::kErrOk;
        uint32_t stat_high = 0;
        const uint32_t op = msg.op;
        const bool is_linked = (msg.reserved & abi::kIpcFlagLink) != 0;
        const bool use_last_fid = (msg.reserved & abi::kIpcFlagLastFid) != 0;
        usr::ClientChain* ch = (is_linked || use_last_fid) ? g_chains.get(msg.client_id) : nullptr;
        if (use_last_fid) {
            msg.fid = ch ? ch->fid : 0u;
        }

        const bool is_path_shm = (msg.reserved & abi::kIpcFlagPathShm) != 0;
        char* client_page = is_path_shm
            ? nullptr
            : usr::map_client_shm<kExt2ClientWindow>(ring, msg.shm_id, msg.shm_offset, msg.len);
        if (ch && ch->err < 0) {
            if (op == static_cast<uint32_t>(abi::OpCode::kClose) && use_last_fid &&
                g_fids.open(ch->fid)) {
                close_file(fs, ch->fid);
                ch->fid = 0;
            }
            reply_status = ch->err;
        } else if (!is_path_shm && msg.shm_id && !client_page) {
            reply_status = abi::kErrInval;
        } else if ((op == static_cast<uint32_t>(abi::OpCode::kMkdir) || op == static_cast<uint32_t>(abi::OpCode::kUnlink) ||
                    op == static_cast<uint32_t>(abi::OpCode::kRename)) && !fs.begin_write()) {
            reply_status = abi::kErrPerm;
        } else if (op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
            usr::IpcPathView pv(ring, msg);
            if (!pv.ok()) {
                reply_status = abi::kErrInval;
                goto send_reply;
            }
            const char* rel = pv.data();
            const size_t rlen = pv.len();
            const bool exclusive = abi::must_create(msg.file_offset);
            if (usr::is_fs_space(pv)) {
                reply_status = usr::open_fs_space(msg.file_offset);
            } else if (exclusive && fs.resolve_path(rel, rlen, false) != 0) {
                reply_status = abi::kErrExists;
            } else if (rlen == 4 && rel[0] == '.' && rel[1] == 'c' && rel[2] == 't' && rel[3] == 'l') {
                reply_status = exclusive ? abi::kErrExists : static_cast<int32_t>(kCtlFid);
            } else if (rlen == 7 && rel[0] == '.' && rel[1] == 's' && rel[2] == 't' && rel[3] == 'a' &&
                       rel[4] == 't' && rel[5] == 'f' && rel[6] == 's') {
                reply_status = exclusive ? abi::kErrExists : static_cast<int32_t>(kStatFsFid);
            } else {
                Ext2Fs::MissingLeaf missing;
                const bool create = (msg.file_offset & abi::kOpenCreate) != 0;
                uint32_t ino = fs.resolve_path(rel, rlen, true, create ? &missing : nullptr);
                if (((msg.file_offset & abi::kOpenWrite) != 0 ? ino != 0 || create : ino == 0 && create) && !fs.begin_write()) {
                    reply_status = abi::kErrPerm;
                    goto send_reply;
                }
                const bool existed = (ino != 0);
                if (ino == 0 && missing.parent != 0) {
                    const uint32_t nino = fs.alloc_inode();
                    if (nino != 0) {
                        uint8_t raw[128]{};
                        const uint32_t now = read_rtc_epoch(ring);
                        wr_le16(raw + ext2::kInoMode, ext2::kSIfreg | abi::creation_mode(msg.file_offset, 0644u));
                        wr_le16(raw + ext2::kInoUid, msg.client_uid);
                        wr_le16(raw + ext2::kInoGid, msg.client_gid);
                        wr_le32(raw + ext2::kInoAtime, now);     // i_atime
                        wr_le32(raw + ext2::kInoCtime, now);    // i_ctime
                        wr_le32(raw + ext2::kInoMtime, now);    // i_mtime
                        wr_le16(raw + ext2::kInoLinksCount, 1u);     // i_links_count = 1
                        if (fs.is_ext4) Ext2Fs::ext4_init_inode_extents(raw);
                        if (fs.write_inode(nino, raw) &&
                            fs.dir_add_entry(missing.parent, nino, missing.name, missing.len, ext2::kFtRegFile)) {
                            ino = nino;
                        } else {
                            fs.free_inode(nino);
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
                            const uint16_t pmode = rd_le16(praw + ext2::kInoMode);
                            if ((pmode & ext2::kSIfmt) == ext2::kSIfreg && (pmode & 0222u) == 0u) {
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
                            if (fs.read_inode(ino, traw) && (rd_le16(traw + ext2::kInoMode) & ext2::kSIfmt) == ext2::kSIfreg) {
                                fs.free_inode_blocks(traw);
                                fs.settle_released(fs.write_inode(ino, traw));
                            }
                        }
                        const int32_t slot = g_fids.free_slot();
                        if (slot < 0) {
                            reply_status = abi::kErrNoMem;
                        } else {
                            g_fids[slot].used = true;
                            g_fids[slot].writable = (msg.file_offset & abi::kOpenWrite) != 0;
                            g_fids[slot].ino = ino;
                            g_fids[slot].next_off = 0;
                            g_fids[slot].deleted = false;
                            reply_status = slot + 1; // 1-based fid
                        }
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            const uint32_t fid = msg.fid;
            if (msg.shm_id == 0 || !client_page) {
                reply_status = abi::kErrInval;
            } else if (fid == usr::kFsSpaceFid) {
                const char* source = g_use_mem_disk ? g_ram_source : args.dev;
                reply_status = usr::read_fs_space(msg, client_page,
                    {.blocks = fs.blocks_count, .free_blocks = fs.free_blocks_count,
                     .available_blocks = fs.free_blocks_count, .inodes = fs.inodes_count,
                     .free_inodes = fs.free_inodes_count, .block_size = fs.block_size}, source);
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
                reply_status = static_cast<int32_t>(usr::read_slice(sbuf, sp, msg.file_offset, client_page + msg.shm_offset, msg.len));
            } else if (fid == kCtlFid) {
                reply_status = static_cast<int32_t>(usr::read_slice(g_ctl_resp, usr::cstr_len(g_ctl_resp), msg.file_offset,
                                                                    client_page + msg.shm_offset, msg.len));
            } else if (!g_fids.open(fid)) {
                reply_status = abi::kErrBadFd;
            } else {
                uint8_t ino_raw[128];
                if (!fs.read_inode(g_fids[fid - 1].ino, ino_raw)) {
                    reply_status = abi::kErrIo;
                } else {
                    const uint16_t mode = rd_le16(ino_raw + ext2::kInoMode);
                    char* dst = client_page;
                    if ((mode & ext2::kSIfmt) == ext2::kSIfdir) {
                        // Directory listing.
                        static char lbuf[2048];
                        size_t lpos = 0;
                        const uint32_t dsize = rd_le32(ino_raw + ext2::kInoSize);
                        const uint32_t nblks = (dsize + fs.block_size - 1) / fs.block_size;
                        static uint8_t dbuf[4096];
                        for (uint32_t b = 0; b < nblks; ++b) {
                            uint32_t phys;
                            if (!fs.get_inode_block(ino_raw, b, phys) || (phys && !fs.read_block(phys, dbuf))) {
                                reply_status = abi::kErrIo;
                                break;
                            }
                            if (!phys) continue;
                            uint32_t off = 0;
                            while (off + ext2::kDeName <= fs.block_size) {
                                const uint32_t e_ino = rd_le32(dbuf + off);
                                const uint16_t rec_len = rd_le16(dbuf + off + ext2::kDeRecLen);
                                const uint8_t e_nlen = dbuf[off + ext2::kDeNameLen];
                                const uint8_t ftype = dbuf[off + ext2::kDeFileType];
                                if (rec_len < 8 || off + rec_len > fs.block_size) break;
                                if (e_ino != 0 && e_nlen > 0 &&
                                    !(e_nlen == 1 && dbuf[off + ext2::kDeName] == '.') &&
                                    !(e_nlen == 2 && dbuf[off + ext2::kDeName] == '.' && dbuf[off + ext2::kDeName + 1] == '.')) {
                                    if (lpos > 0 && lpos + 1 < sizeof(lbuf)) lbuf[lpos++] = ' ';
                                    for (uint8_t k = 0; k < e_nlen && lpos + 2 < sizeof(lbuf); ++k) {
                                        lbuf[lpos++] = static_cast<char>(dbuf[off + ext2::kDeName + k]);
                                    }
                                    if (ftype == ext2::kFtDir && lpos + 1 < sizeof(lbuf)) lbuf[lpos++] = '/';
                                }
                                off += rec_len;
                            }
                        }
                        if (reply_status == abi::kErrOk) {
                            reply_status = static_cast<int32_t>(usr::read_slice(lbuf, lpos, msg.file_offset,
                                                                                dst + msg.shm_offset, msg.len));
                        }
                    } else {
                        reply_status = fs.read_file(ino_raw, msg.file_offset, dst + msg.shm_offset, msg.len,
                                                    g_fids[fid - 1].next_off);
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kFtruncate)) {
            const uint32_t fid = msg.fid;
            uint8_t raw[128];
            if (!g_fids.open(fid) || !g_fids[fid - 1].writable) {
                reply_status = abi::kErrBadFd;
            } else {
                const uint32_t ino = g_fids[fid - 1].ino;
                if (!fs.read_inode(ino, raw) || (rd_le16(raw + ext2::kInoMode) & ext2::kSIfmt) != ext2::kSIfreg) {
                    reply_status = abi::kErrInval;
                } else if (!fs.resize_inode(raw, msg.file_offset)) {
                    fs.settle_released(false);
                    reply_status = abi::kErrNotImpl;
                } else {
                    const uint32_t now = read_rtc_epoch(ring);
                    wr_le32(raw + ext2::kInoCtime, now);
                    wr_le32(raw + ext2::kInoMtime, now);
                    const bool written = fs.write_inode(ino, raw);
                    fs.settle_released(written);
                    if (!written) reply_status = abi::kErrReset;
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
                bool perm_denied = false;
                bool io_error = false;
                bool busy = false;
                if (clen >= 4 && cmd[0] == 's' && cmd[1] == 'y' && cmd[2] == 'n' && cmd[3] == 'c') {
                    ok_ctl = fs.fsync_all();
                    io_error = !ok_ctl;
                } else if (clen == 7 && __builtin_memcmp(cmd, "unmount", 7) == 0) {
                    // Only init can give up the root volume during an orderly reboot.
                    bool in_use = (args.root && msg.client_id != 0) || !args.dev;
                    for (size_t i = 0; i < g_fids.size(); ++i) in_use |= g_fids[i].used;
                    if (msg.client_uid != 0) perm_denied = true;
                    else if (in_use) busy = true;
                    else ending = ok_ctl = fs.fsync_all(), io_error = !ok_ctl;
                } else if (clen > 9 && __builtin_memcmp(cmd, "readlink ", 9) == 0) {
                    const uint32_t ino = fs.resolve_path(cmd + 9, clen - 9, false);
                    uint8_t raw[128];
                    if (ino && fs.read_inode(ino, raw) && rd_le32(raw + ext2::kInoSize) < sizeof(g_ctl_resp)) {
                        const int32_t n = fs.read_link(raw, g_ctl_resp, sizeof(g_ctl_resp) - 1);
                        if (n > 0) {
                            g_ctl_resp[n] = '\0';
                            ok_ctl = custom_resp = true;
                        }
                    }
                } else if (__builtin_memcmp(cmd, "stat ", 5) != 0 && !fs.begin_write()) { // the others below change something
                    perm_denied = true;
                } else if (clen > 8 && cmd[0] == 's' && cmd[1] == 'y' && cmd[2] == 'm' &&
                           cmd[3] == 'l' && cmd[4] == 'i' && cmd[5] == 'n' && cmd[6] == 'k' && cmd[7] == ' ') {
                    if (msg.client_uid != 0) {
                        perm_denied = true;
                    } else {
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
                                wr_le16(raw + ext2::kInoMode, ext2::kSIflnk | 0777);
                                wr_le32(raw + ext2::kInoSize, static_cast<uint32_t>(tlen));
                                wr_le32(raw + ext2::kInoAtime, now);
                                wr_le32(raw + ext2::kInoCtime, now);
                                wr_le32(raw + ext2::kInoMtime, now);
                                wr_le16(raw + ext2::kInoLinksCount, 1u);
                                bool data_ok = true;
                                if (tlen <= ext2::kFastSymlinkMax) {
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
                                        wr_le32(raw + ext2::kInoBlocks, fs.sec_per_blk);
                                        wr_le32(raw + ext2::kInoBlock, blk);
                                    }
                                }
                                if (data_ok && fs.write_inode(nino, raw) &&
                                    fs.dir_add_entry(parent_ino, nino, leaf, leaf_len, ext2::kFtSymlink)) {
                                    ok_ctl = true;
                                } else {
                                    fs.free_inode(nino);
                                }
                            }
                        }
                    }
                    }
                } else if (clen > 6 && cmd[0] == 'c' && cmd[1] == 'h' && cmd[2] == 'm' &&
                           cmd[3] == 'o' && cmd[4] == 'd' && cmd[5] == ' ') {
                    if (msg.client_uid != 0) {
                        perm_denied = true;
                    } else {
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
                            const uint16_t cur_mode = rd_le16(raw + ext2::kInoMode);
                            wr_le16(raw + ext2::kInoMode, static_cast<uint16_t>((cur_mode & ext2::kSIfmt) | (perm & 0x0FFFu)));
                            wr_le32(raw + ext2::kInoCtime, read_rtc_epoch(ring));
                            ok_ctl = fs.write_inode(ino, raw);
                        }
                    }
                    }
                } else if (clen > 6 && cmd[0] == 't' && cmd[1] == 'o' && cmd[2] == 'u' &&
                           cmd[3] == 'c' && cmd[4] == 'h' && cmd[5] == ' ') {
                    if (msg.client_uid != 0) {
                        perm_denied = true;
                    } else {
                    const char* p = cmd + 6;
                    while (*p == ' ') ++p;
                    if (*p != '\0') {
                        const size_t plen = usr::cstr_len(p);
                        Ext2Fs::MissingLeaf missing;
                        const uint32_t ino = fs.resolve_path(p, plen, true, &missing);
                        const uint32_t now = read_rtc_epoch(ring);
                        if (ino == 0 && missing.parent != 0) {
                            const uint32_t nino = fs.alloc_inode();
                            if (nino != 0) {
                                uint8_t raw[128]{};
                                wr_le16(raw + ext2::kInoMode, ext2::kSIfreg | 0644);
                                wr_le32(raw + ext2::kInoAtime, now);
                                wr_le32(raw + ext2::kInoCtime, now);
                                wr_le32(raw + ext2::kInoMtime, now);
                                wr_le16(raw + ext2::kInoLinksCount, 1u);
                                if (fs.write_inode(nino, raw) &&
                                    fs.dir_add_entry(missing.parent, nino, missing.name, missing.len, ext2::kFtRegFile)) {
                                    ok_ctl = true;
                                } else {
                                    fs.free_inode(nino);
                                }
                            }
                        } else if (ino != 0) {
                            uint8_t raw[128];
                            if (fs.read_inode(ino, raw)) {
                                wr_le32(raw + ext2::kInoAtime, now);
                                wr_le32(raw + ext2::kInoCtime, now);
                                wr_le32(raw + ext2::kInoMtime, now);
                                ok_ctl = fs.write_inode(ino, raw);
                            }
                        }
                    }
                    }
                } else if (clen > 5 && cmd[0] == 'l' && cmd[1] == 'i' && cmd[2] == 'n' &&
                           cmd[3] == 'k' && cmd[4] == ' ') {
                    if (msg.client_uid != 0) {
                        perm_denied = true;
                    } else {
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
                            (rd_le16(sraw + ext2::kInoMode) & ext2::kSIfmt) != ext2::kSIfdir &&
                            fs.resolve_parent(dst, dlen, &dp, &dleaf, &dleaf_len) &&
                            fs.dir_lookup(dp, dleaf, dleaf_len) == 0) {
                            const uint8_t ft = ((rd_le16(sraw + ext2::kInoMode) & ext2::kSIfmt) == ext2::kSIflnk) ? ext2::kFtSymlink : ext2::kFtRegFile;
                            if (fs.dir_add_entry(dp, sino, dleaf, dleaf_len, ft)) {
                                wr_le16(sraw + ext2::kInoLinksCount, static_cast<uint16_t>(rd_le16(sraw + ext2::kInoLinksCount) + 1u));
                                wr_le32(sraw + ext2::kInoCtime, read_rtc_epoch(ring));
                                ok_ctl = fs.write_inode(sino, sraw);
                            }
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
                            const uint16_t mode = rd_le16(raw + ext2::kInoMode) & 0x0FFFu;
                            const uint32_t size = rd_le32(raw + ext2::kInoSize);
                            const uint32_t mtime = rd_le32(raw + ext2::kInoMtime);
                            const uint16_t nlink = rd_le16(raw + ext2::kInoLinksCount);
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
                reply_status = perm_denied ? abi::kErrPerm
                             : busy        ? abi::kErrBusy
                             : io_error    ? abi::kErrIo
                             : ok_ctl      ? static_cast<int32_t>(msg.len)
                                           : abi::kErrInval;
            } else if (!g_fids.open(fid)) {
                reply_status = abi::kErrBadFd;
            } else if (!g_fids[fid - 1].writable) {
                reply_status = abi::kErrPerm;
            } else {
                const uint32_t ino = g_fids[fid - 1].ino;
                uint8_t ino_raw[128];
                if (!fs.read_inode(ino, ino_raw)) {
                    reply_status = abi::kErrNoEnt;
                } else if ((rd_le16(ino_raw + ext2::kInoMode) & ext2::kSIfmt) != ext2::kSIfreg) {
                    reply_status = abi::kErrInval;
                } else {
                    const char* src = client_page ? client_page + msg.shm_offset : msg.data;
                    size_t wlen = msg.len;
                    if (!client_page && wlen > sizeof(msg.data)) {
                        wlen = sizeof(msg.data);
                    }
                    const uint32_t foff = (msg.reserved & abi::kIpcFlagAppend) ? rd_le32(ino_raw + ext2::kInoSize) : msg.file_offset;
                    size_t written = 0;
                    while (written < wlen) {
                        const uint32_t cur = foff + static_cast<uint32_t>(written);
                        const uint32_t lbn = cur / fs.block_size;
                        const uint32_t boff = cur % fs.block_size;
                        size_t chunk = fs.block_size - boff;
                        if (chunk > wlen - written) chunk = wlen - written;
                        uint32_t phys;
                        if (!fs.get_inode_block(ino_raw, lbn, phys)) {
                            reply_status = abi::kErrIo;
                            break;
                        }
                        bool is_new = false;
                        if (phys == 0) {
                            phys = fs.alloc_block();
                            if (phys == 0 || !fs.set_inode_block(ino, ino_raw, lbn, phys)) {
                                reply_status = abi::kErrNoMem;
                                break;
                            }
                            wr_le32(ino_raw + ext2::kInoBlocks, rd_le32(ino_raw + ext2::kInoBlocks) + fs.sec_per_blk);
                            is_new = true;
                        }
                        uint8_t* cblk = fs.cache_acquire_for_write(phys, !is_new);
                        if (!cblk) {
                            reply_status = abi::kErrInval;
                            break;
                        }
                        if (is_new) {
                            for (uint32_t k = 0; k < fs.block_size; ++k) cblk[k] = 0;
                        }
                        for (size_t i = 0; i < chunk; ++i) {
                            cblk[boff + i] = static_cast<uint8_t>(src[written + i]);
                        }
                        written += chunk;
                    }
                    const uint32_t end_off = foff + static_cast<uint32_t>(written);
                    if (end_off > rd_le32(ino_raw + ext2::kInoSize)) {
                        wr_le32(ino_raw + ext2::kInoSize, end_off);
                    }
                    const uint32_t now = read_rtc_epoch(ring);
                    wr_le32(ino_raw + ext2::kInoCtime, now);
                    wr_le32(ino_raw + ext2::kInoMtime, now);
                    fs.write_inode(ino, ino_raw);
                    if (reply_status == abi::kErrOk) reply_status = static_cast<int32_t>(written);
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kClose)) {
            const uint32_t fid = msg.fid;
            close_file(fs, fid);
            if (use_last_fid && ch) ch->fid = 0;
        } else if (op == static_cast<uint32_t>(abi::OpCode::kMkdir)) {
            usr::IpcPathView pv(ring, msg);
            uint32_t parent_ino = 0;
            const char* leaf = nullptr;
            size_t leaf_len = 0;
            if (!pv.ok()) {
                reply_status = abi::kErrInval;
            } else if (!fs.resolve_parent(pv.data(), pv.len(), &parent_ino, &leaf, &leaf_len)) {
                reply_status = abi::kErrNoEnt;
            } else if (fs.dir_lookup(parent_ino, leaf, leaf_len) != 0) {
                reply_status = abi::kErrExists;
            } else {
                const uint32_t nino = fs.alloc_inode(true);
                const uint32_t blk = (nino != 0) ? fs.alloc_block() : 0;
                if (nino == 0 || blk == 0) {
                    if (blk != 0) fs.free_block(blk);
                    if (nino != 0) fs.free_inode(nino, true);
                    reply_status = abi::kErrNoMem;
                } else {
                    static uint8_t dbuf[4096];
                    for (uint32_t k = 0; k < fs.block_size; ++k) dbuf[k] = 0;
                    wr_le32(dbuf + 0, nino); wr_le16(dbuf + 4, 12); dbuf[6] = 1; dbuf[7] = 2; dbuf[8] = '.';
                    wr_le32(dbuf + 12, parent_ino);
                    const uint32_t dir_lim = fs.has_metadata_csum ? (fs.block_size - 12u) : fs.block_size;
                    wr_le16(dbuf + 16, static_cast<uint16_t>(dir_lim - 12u));
                    dbuf[18] = 2; dbuf[19] = 2; dbuf[20] = '.'; dbuf[21] = '.';

                    uint8_t raw[128]{};
                    const uint32_t now = read_rtc_epoch(ring);
                    wr_le16(raw + ext2::kInoMode, ext2::kSIfdir | abi::creation_mode(msg.file_offset, 0755u));
                    wr_le16(raw + ext2::kInoUid, msg.client_uid);
                    wr_le16(raw + ext2::kInoGid, msg.client_gid);
                    wr_le32(raw + ext2::kInoSize, fs.block_size);
                    wr_le32(raw + ext2::kInoAtime, now);
                    wr_le32(raw + ext2::kInoCtime, now);
                    wr_le32(raw + ext2::kInoMtime, now);
                    wr_le16(raw + ext2::kInoLinksCount, 2u);     // i_links_count = 2 (. and parent)
                    wr_le32(raw + ext2::kInoBlocks, fs.sec_per_blk);
                    if (fs.is_ext4) {
                        Ext2Fs::ext4_init_inode_extents(raw);
                        fs.set_inode_block(nino, raw, 0, blk);
                    } else {
                        wr_le32(raw + ext2::kInoBlock, blk);
                    }
                    fs.stamp_dir_block(nino, raw, dbuf);
                    fs.write_block(blk, dbuf);
                    if (!fs.write_inode(nino, raw) || !fs.dir_add_entry(parent_ino, nino, leaf, leaf_len, ext2::kFtDir)) {
                        fs.free_block(blk);
                        fs.free_inode(nino, true);
                        reply_status = abi::kErrNoMem;
                    } else {
                        fs.adjust_parent_links(parent_ino, 1);
                    }
                    fs.flush_super_and_gd();
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kUnlink)) {
            usr::IpcPathView pv(ring, msg);
            uint32_t parent_ino = 0;
            const char* leaf = nullptr;
            size_t leaf_len = 0;
            uint32_t rem_ino = 0;
            if (!pv.ok() || !fs.resolve_parent(pv.data(), pv.len(), &parent_ino, &leaf, &leaf_len) ||
                is_dot_or_dotdot(leaf, leaf_len)) {
                reply_status = abi::kErrInval;
            } else {
                const uint32_t chk_ino = fs.dir_lookup(parent_ino, leaf, leaf_len);
                uint8_t chk_raw[128];
                if (chk_ino == 0 || !fs.read_inode(chk_ino, chk_raw)) {
                    reply_status = abi::kErrNoEnt;
                } else if (msg.client_uid != 0 && msg.client_uid != rd_le16(chk_raw + ext2::kInoUid)) {
                    reply_status = abi::kErrPerm;
                } else if ((rd_le16(chk_raw + ext2::kInoMode) & ext2::kSIfmt) == ext2::kSIfdir && !fs.dir_is_empty(chk_ino)) {
                    reply_status = abi::kErrInval; // ENOTEMPTY
                } else if (!fs.dir_remove_entry(parent_ino, leaf, leaf_len, &rem_ino)) {
                    reply_status = abi::kErrNoEnt;
                } else {
                uint8_t raw[128];
                if (fs.read_inode(rem_ino, raw)) {
                    const uint16_t rmode = rd_le16(raw + ext2::kInoMode);
                    const uint16_t rnlink = rd_le16(raw + ext2::kInoLinksCount);
                    const bool is_dir = ((rmode & ext2::kSIfmt) == ext2::kSIfdir);
                    if (!is_dir && rnlink > 1u) {
                        wr_le16(raw + ext2::kInoLinksCount, static_cast<uint16_t>(rnlink - 1u));
                        wr_le32(raw + ext2::kInoCtime, read_rtc_epoch(ring));
                        fs.write_inode(rem_ino, raw);
                    } else {
                        drop_inode(fs, rem_ino, raw);
                        if (is_dir) {
                            fs.adjust_parent_links(parent_ino, -1);
                            fs.flush_super_and_gd();
                        }
                    }
                }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kRename)) {
            usr::IpcRenamePaths rp(ring, msg);
            if (!rp.ok()) {
                reply_status = abi::kErrInval;
                goto send_reply;
            }
            const char* src = rp.src();
            const size_t slen = rp.slen();
            const char* dst = rp.dst();
            const size_t dlen = rp.dlen();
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
                } else if (msg.client_uid != 0 && msg.client_uid != rd_le16(raw + ext2::kInoUid)) {
                    reply_status = abi::kErrPerm;
                } else {
                    const uint16_t type = rd_le16(raw + ext2::kInoMode) & ext2::kSIfmt;
                    const uint8_t ftype = type == ext2::kSIfdir ? ext2::kFtDir : type == ext2::kSIflnk ? ext2::kFtSymlink : ext2::kFtRegFile;
                    if (ftype == 2u && sp != dp) {
                        // A directory must not move below itself: walk the destination's ancestors to the root.
                        uint32_t up = dp;
                        for (uint32_t depth = 0; up != 2u && depth < 4096u; ++depth) {
                            if (up == ino) break;
                            up = fs.dir_lookup(up, "..", 2);
                            if (up == 0) break;
                        }
                        if (up == ino || dp == ino) {
                            reply_status = abi::kErrInval;
                            goto send_reply;
                        }
                    }
                    const uint32_t old_dst = fs.dir_lookup(dp, dleaf, dleaf_len);
                    if (old_dst == ino) goto send_reply;
                    if (old_dst != 0) {
                        uint8_t oraw[128];
                        if (!fs.read_inode(old_dst, oraw)) {
                            reply_status = abi::kErrNoEnt;
                            goto send_reply;
                        }
                        const uint16_t otype = rd_le16(oraw + ext2::kInoMode) & ext2::kSIfmt;
                        const bool odir = otype == ext2::kSIfdir;
                        if (odir != (ftype == 2u) || (odir && !fs.dir_is_empty(old_dst))) {
                            reply_status = abi::kErrInval;
                            goto send_reply;
                        }
                        uint32_t rem_ino = 0;
                        if (!fs.dir_remove_entry(dp, dleaf, dleaf_len, &rem_ino)) {
                            reply_status = abi::kErrNoEnt;
                            goto send_reply;
                        }
                        const uint16_t onlink = rd_le16(oraw + ext2::kInoLinksCount);
                        if (!odir && onlink > 1u) {
                            wr_le16(oraw + ext2::kInoLinksCount, static_cast<uint16_t>(onlink - 1u));
                            fs.write_inode(rem_ino, oraw);
                        } else {
                            drop_inode(fs, rem_ino, oraw);
                            // Removing a directory drops its ".." link even for a same-parent rename.
                            if (odir) fs.adjust_parent_links(dp, -1);
                        }
                    }
                    uint32_t moved_ino = 0;
                    if (!fs.dir_add_entry(dp, ino, dleaf, dleaf_len, ftype)) {
                        reply_status = abi::kErrNoMem;
                    } else if (!fs.dir_remove_entry(sp, sleaf, sleaf_len, &moved_ino)) {
                        reply_status = abi::kErrInval;
                    } else if (ftype == 2u && sp != dp) {
                        // Cross-directory move of a subdirectory: update ".." and parent link counts.
                        fs.dir_set_dotdot(ino, dp);
                        fs.adjust_parent_links(sp, -1);
                        fs.adjust_parent_links(dp, 1);
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kStat) && msg.fid == kCtlFid) {
            reply_status = 4 << 28;
        } else if (op == static_cast<uint32_t>(abi::OpCode::kStat)) {
            usr::IpcPathView pv(ring, msg);
            const uint32_t ino = msg.fid != 0 ? (g_fids.open(msg.fid) ? g_fids[msg.fid - 1].ino : 0u)
                : pv.ok() ? fs.resolve_path(pv.data(), pv.len(), !(msg.file_offset & abi::kStatNoFollow)) : 0u;
            uint8_t raw[128];
            if (ino == 0 || !fs.read_inode(ino, raw)) {
                reply_status = abi::kErrNoEnt;
            } else {
                const uint16_t mode = rd_le16(raw + ext2::kInoMode);
                const uint32_t size = rd_le32(raw + ext2::kInoSize);
                const uint16_t type = mode & ext2::kSIfmt;
                const uint32_t kind = type == ext2::kSIfdir ? 2u : type == ext2::kSIflnk ? 3u : 1u;
                abi::StatInfo st{};
                st.size = size;
                stat_high = size >> 28;
                st.kind = kind;
                if (!is_path_shm && msg.shm_id != 0) {
                    if (msg.shm_offset > 4096u || sizeof(abi::StatInfo) > 4096u - msg.shm_offset || !client_page) {
                        reply_status = abi::kErrInval;
                    } else {
                        const auto* s = reinterpret_cast<const uint8_t*>(&st);
                        for (size_t i = 0; i < sizeof(st); ++i) client_page[msg.shm_offset + i] = static_cast<char>(s[i]);
                        reply_status = static_cast<int32_t>((kind << 28) | (size & 0x0FFFFFFFu));
                    }
                } else {
                    reply_status = static_cast<int32_t>((kind << 28) | (size & 0x0FFFFFFFu));
                }
            }
        } else {
            reply_status = abi::kErrNotImpl;
        }

    send_reply:
        if (fs.trim_count) fs.flush_trim();
        if (ch && ch->err == 0 && is_linked) {
            if (op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
                if (reply_status >= 0) ch->fid = static_cast<uint32_t>(reply_status);
                else ch->err = reply_status;
            } else if (reply_status < 0) {
                ch->err = reply_status;
            }
        }
        if (ch && !is_linked) {
            ch->fid = 0;
            ch->err = 0;
        }

        auto reply = usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id, 0, 0, static_cast<uint32_t>(reply_status), 104);
        if (stat_high) {
            reply.aux[0] = abi::kReplyStat;
            reply.aux[1] = stat_high;
        }
        usr::ring_call(ring, reply);
        if (ending) usr::exit(ring, 0);
    }
}
