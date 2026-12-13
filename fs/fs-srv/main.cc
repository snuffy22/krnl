// kpfs persistent in-memory/disk filesystem server
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "common/ring_client.h"

namespace {

// Minimal USTAR (POSIX tar) header parser in user space.
// Reads 512-byte sectors from /dev/blk0 (blk-srv) via zero-copy SHM IPC.
struct UstarHeader {
    char name[100];
    char mode[8];
    char uid[8];
    char gid[8];
    char size[12];
    char mtime[12];
    char chksum[8];
    char typeflag;
    char linkname[100];
    char magic[6];
    char version[2];
};

uint32_t parse_octal(const char* s, size_t n) {
    uint32_t val = 0;
    for (size_t i = 0; i < n && s[i] != '\0' && s[i] != ' '; ++i) {
        if (s[i] >= '0' && s[i] <= '7') {
            val = (val << 3) | static_cast<uint32_t>(s[i] - '0');
        }
    }
    return val;
}

bool name_matches(const char* tar_name, const char* target) {
    if (tar_name[0] == '.' && tar_name[1] == '/') {
        tar_name += 2;
    }
    while (*tar_name != '\0' && *target != '\0') {
        if (*tar_name++ != *target++) return false;
    }
    return *tar_name == '\0' && *target == '\0';
}

bool is_descendant(const char* path, const char* dir) {
    while (*dir != '\0') {
        if (*path++ != *dir++) return false;
    }
    return *path == '/';
}

void copy_line(char* dst, size_t dst_cap, size_t* out_len, const char* src, uint32_t fsize) {
    size_t n = fsize < (dst_cap - 1) ? fsize : (dst_cap - 1);
    for (size_t i = 0; i < n; ++i) {
        if (src[i] == '\n' || src[i] == '\r') {
            n = i;
            break;
        }
        dst[i] = src[i];
    }
    dst[n] = '\0';
    *out_len = n;
}

uintptr_t fs_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000100000ULL;
#else
    return 0x10100000U;
#endif
}

constexpr int kBlkIoMaxRetries = 500;

int32_t blk_ring_call_bounded(abi::IoRing& ring, const abi::Sqe& sqe) {
    int32_t r = abi::kErrAgain;
    for (int tries = 0; tries < kBlkIoMaxRetries && r == abi::kErrAgain; ++tries) {
        r = usr::ring_call(ring, sqe);
        if (r == abi::kErrAgain) {
            if (tries < 64) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 303));
            } else {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 1u, 303));
            }
        }
    }
    return r;
}

bool read_blk_sector(abi::IoRing& ring, int32_t blk_fd, uint32_t shm_id, uint32_t sector, uint32_t shm_off = 0) {
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd),
                                0, 512, 0, 300);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = shm_id;
    rd.offset = shm_off;
    rd.aux[1] = sector;
    return blk_ring_call_bounded(ring, rd) >= 0;
}

bool write_blk_sector(abi::IoRing& ring, int32_t blk_fd, uint32_t shm_id, uint32_t sector, uint32_t shm_off = 0) {
    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(blk_fd),
                                0, 512, 0, 301);
    wr.flags = abi::kSqeFlagShm;
    wr.aux[0] = shm_id;
    wr.offset = shm_off;
    wr.aux[1] = sector;
    if (blk_ring_call_bounded(ring, wr) < 0) return false;
    // FIFO barrier against blk-srv so SHM buffer is never overwritten before DMA completes.
    abi::Sqe sync = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd), 0, 0, 0, 302);
    sync.flags = abi::kSqeFlagShm;
    sync.aux[0] = shm_id;
    sync.offset = 0;
    return blk_ring_call_bounded(ring, sync) >= 0;
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    int32_t blk_fd = abi::kErrNoEnt;
    for (int attempt = 0; attempt < 50; ++attempt) {
        blk_fd = usr::p9_open(ring, "/dev/blk0", abi::kOpenRead | abi::kOpenWrite);
        if (blk_fd >= 0) break;
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 20u, 9));
    }
    if (blk_fd < 0) {
        usr::queue_exit(ring, 0);
        abi::sys_ring_enter(&ring, 0);
        return;
    }

    const int32_t shm_id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 0, 0, 10));
    if (shm_id <= 0) {
        usr::queue_exit(ring, 1);
        abi::sys_ring_enter(&ring, 0);
        return;
    }
    const uintptr_t shm_va = fs_shm_va();
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(shm_id), shm_va, 4096, 0, 11));
    char* shm_buf = reinterpret_cast<char*>(shm_va);

    char motd[128];
    size_t motd_len = 0;
    char version[128];
    size_t version_len = 0;
    char ls_buf[192];
    size_t ls_len = 0;
    for (size_t i = 0; i < sizeof(motd); ++i) motd[i] = 0;
    for (size_t i = 0; i < sizeof(version); ++i) version[i] = 0;
    for (size_t i = 0; i < sizeof(ls_buf); ++i) ls_buf[i] = 0;

    // Scan multi-sector USTAR archive on /dev/blk0.
    uint32_t sector = 0;
    for (uint32_t entries = 0; entries < 16; ++entries) {
        if (!read_blk_sector(ring, blk_fd, static_cast<uint32_t>(shm_id), sector)) {
            break;
        }
        const auto* hdr = reinterpret_cast<const UstarHeader*>(shm_buf);
        if (hdr->name[0] == '\0') {
            break;
        }
        char entry_name[64];
        size_t en = 0;
        const char* raw_name = hdr->name;
        if (raw_name[0] == '.' && raw_name[1] == '/') raw_name += 2;
        while (en < sizeof(entry_name) - 1 && raw_name[en] != '\0') {
            entry_name[en] = raw_name[en];
            ++en;
        }
        entry_name[en] = '\0';

        const uint32_t fsize = parse_octal(hdr->size, sizeof(hdr->size));
        const uint32_t data_sectors = (fsize + 511) / 512;

        // Append filename to /fs/ls listing.
        if (en > 0 && ls_len + en + 2 < sizeof(ls_buf)) {
            if (ls_len > 0) ls_buf[ls_len++] = ' ';
            for (size_t i = 0; i < en; ++i) ls_buf[ls_len++] = entry_name[i];
            ls_buf[ls_len] = '\0';
        }

        if (name_matches(entry_name, "etc/motd") && fsize > 0) {
            if (read_blk_sector(ring, blk_fd, static_cast<uint32_t>(shm_id), sector + 1)) {
                copy_line(motd, sizeof(motd), &motd_len, shm_buf, fsize);
            }
        } else if (name_matches(entry_name, "etc/version") && fsize > 0) {
            if (read_blk_sector(ring, blk_fd, static_cast<uint32_t>(shm_id), sector + 1)) {
                copy_line(version, sizeof(version), &version_len, shm_buf, fsize);
            }
        }
        sector += 1 + data_sectors;
    }

    if (motd_len == 0) {
        static constexpr char kDefault[] = "KRNL-USTAR-FALLBACK";
        motd_len = sizeof(kDefault) - 1;
        for (size_t i = 0; i < motd_len; ++i) motd[i] = kDefault[i];
        motd[motd_len] = '\0';
    }
    if (version_len == 0) {
        static constexpr char kDefVer[] = "krnl-fallback";
        version_len = sizeof(kDefVer) - 1;
        for (size_t i = 0; i < version_len; ++i) version[i] = kDefVer[i];
        version[version_len] = '\0';
    }
    if (ls_len == 0) {
        static constexpr char kDefLs[] = "etc/motd etc/version (fallback)";
        ls_len = sizeof(kDefLs) - 1;
        for (size_t i = 0; i < ls_len; ++i) ls_buf[i] = kDefLs[i];
        ls_buf[ls_len] = '\0';
    }

    static constexpr char kMotdPath[]    = "/etc/motd";
    static constexpr char kVerPath[]     = "/etc/version";
    static constexpr char kLsPath[]      = "/fs/ls";
    static constexpr char kCachePath[]   = "/fs/cache";
    static constexpr char kStatfsPath[]  = "/fs/statfs";
    static constexpr char kCtlPath[]     = "/fs/ctl";
    static constexpr char kLslPath[]     = "/fs/lsl";
    static constexpr char kFsRoot[]      = "/fs";
    const int32_t ep_motd   = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                 reinterpret_cast<uintptr_t>(kMotdPath),
                                                                 sizeof(kMotdPath) - 1, 0, 102));
    const int32_t ep_ver    = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                 reinterpret_cast<uintptr_t>(kVerPath),
                                                                 sizeof(kVerPath) - 1, 0, 103));
    const int32_t ep_ls     = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                 reinterpret_cast<uintptr_t>(kLsPath),
                                                                 sizeof(kLsPath) - 1, 0, 104));
    const int32_t ep_cache  = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                 reinterpret_cast<uintptr_t>(kCachePath),
                                                                 sizeof(kCachePath) - 1, 0, 108));
    const int32_t ep_statfs = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                 reinterpret_cast<uintptr_t>(kStatfsPath),
                                                                 sizeof(kStatfsPath) - 1, 0, 109));
    const int32_t ep_ctl    = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                 reinterpret_cast<uintptr_t>(kCtlPath),
                                                                 sizeof(kCtlPath) - 1, 0, 110));
    const int32_t ep_lsl    = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                 reinterpret_cast<uintptr_t>(kLslPath),
                                                                 sizeof(kLslPath) - 1, 0, 111));
    const int32_t ticks_fd  = usr::p9_open(ring, "/dev/ticks", abi::kOpenRead);
    auto now_ticks = [&]() -> uint16_t {
        uint32_t t = 0;
        if (ticks_fd >= 0) {
            usr::p9_read(ring, ticks_fd, &t, sizeof(t));
        }
        const uint16_t v = static_cast<uint16_t>(t & 0xFFFFu);
        return (v != 0) ? v : 1u;
    };
    char ctl_resp[128]{};
    size_t ctl_resp_len = 0;
    // Prefix-mounted Plan 9 block-allocated filesystem at /fs (op_flags = 1 -> prefix mount).
    const int32_t ep_fsroot = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                 reinterpret_cast<uintptr_t>(kFsRoot),
                                                                 sizeof(kFsRoot) - 1, 1, 107));

    // KPFS v6: Superblock at sector 64, 128-entry Inode Table at sectors 65..80 (8 inodes/sector),
    // 1920 Data/Indirect Sectors at sectors 81..2000 (1 MiB disk, direct + single-indirect up to 130 KiB/file).
    constexpr uint32_t kSuperSector = 64;
    constexpr uint32_t kInodeStartSector = 65;
    constexpr uint32_t kInodeSectors = 16;
    constexpr uint32_t kDataStartSector = kInodeStartSector + kInodeSectors; // 81
    constexpr uint32_t kMaxDataSectors = 1920;
    constexpr size_t kBitmapWords = 30;
    constexpr size_t kMaxInodes = 128;
    constexpr size_t kInodesPerSector = 8;
    constexpr size_t kDirectBlocks = 4;    // 2 KiB direct
    constexpr size_t kIndirectEntries = 256; // 128 KiB single-indirect (256 x uint16_t)
    constexpr size_t kMaxFileBlocks = kDirectBlocks + kIndirectEntries;
    constexpr size_t kMaxOpenFids = 16;
    constexpr size_t kCacheSlots = 16;

    struct KpfsInode {
        char     name[32];
        uint32_t size;
        uint16_t sectors[kDirectBlocks]; // Direct data sectors (73..447), 0 if unallocated
        uint16_t indirect;               // Single-indirect sector pointer (256 x uint16_t)
        uint16_t mode;                   // POSIX permission bits (e.g. 0644, 0755)
        uint16_t mtime;                  // Modification tick timestamp from /dev/ticks
        uint16_t uid;                    // Owner UID
        uint16_t gid;                    // Owner GID
        uint8_t  kind;                   // 1 = file, 2 = directory
        uint8_t  used;
        uint8_t  pad[8];
    };
    static_assert(sizeof(KpfsInode) == 64, "KpfsInode must be 64 bytes (8 per sector)");
    struct KpfsSuper {
        char      magic[4]; // "KPF6"
        uint32_t  version;
        uint32_t  inode_count;
        uint32_t  data_start;
        uint64_t  block_bitmap[kBitmapWords]; // Bit i -> sector (kDataStartSector + i), up to 1920 sectors
    };
    static_assert(sizeof(KpfsSuper) <= 512, "KpfsSuper must fit in 1 sector");

    struct OpenFid {
        bool     used;
        bool     append;
        uint32_t inode_idx;
    };

    struct InodeLock {
        uint8_t  mode;     // 0 = unlocked, 1 = shared, 2 = exclusive
        uint8_t  sh_count;
        uint32_t owner;
    };

    struct CacheSlot {
        bool     valid;
        uint32_t sector;
        uint32_t last_use;
        uint8_t  data[512];
    };

    static KpfsSuper sb{};
    static KpfsInode inodes[kMaxInodes]{};
    static InodeLock locks[kMaxInodes]{};
    static CacheSlot cache[kCacheSlots]{};
    static OpenFid fids[kMaxOpenFids]{};
    uint32_t cache_tick = 1;
    uint32_t cache_hits = 0;
    uint32_t cache_misses = 0;
    for (size_t i = 0; i < kCacheSlots; ++i) cache[i].valid = false;
    for (size_t i = 0; i < kMaxOpenFids; ++i) fids[i].used = false;

    // Try loading existing KPFS v6 superblock + 16 inode sectors from disk, else format fresh.
    if (read_blk_sector(ring, blk_fd, static_cast<uint32_t>(shm_id), kSuperSector) &&
        shm_buf[0] == 'K' && shm_buf[1] == 'P' && shm_buf[2] == 'F' && shm_buf[3] == '6') {
        const auto* disk_sb = reinterpret_cast<const KpfsSuper*>(shm_buf);
        sb = *disk_sb;
        for (uint32_t s = 0; s < kInodeSectors; ++s) {
            if (read_blk_sector(ring, blk_fd, static_cast<uint32_t>(shm_id), kInodeStartSector + s)) {
                const auto* src_in = reinterpret_cast<const KpfsInode*>(shm_buf);
                for (size_t k = 0; k < kInodesPerSector; ++k) {
                    inodes[s * kInodesPerSector + k] = src_in[k];
                }
            }
        }
    } else {
        sb.magic[0] = 'K'; sb.magic[1] = 'P'; sb.magic[2] = 'F'; sb.magic[3] = '6';
        sb.version = 6;
        sb.inode_count = kMaxInodes;
        sb.data_start = kDataStartSector;
        for (size_t w = 0; w < kBitmapWords; ++w) sb.block_bitmap[w] = 0;
        for (size_t i = 0; i < kMaxInodes; ++i) {
            inodes[i] = KpfsInode{};
        }
    }

    auto flush_super = [&]() {
        for (size_t i = 0; i < 512; ++i) shm_buf[2048 + i] = 0;
        *reinterpret_cast<KpfsSuper*>(shm_buf + 2048) = sb;
        write_blk_sector(ring, blk_fd, static_cast<uint32_t>(shm_id), kSuperSector, 2048);
    };

    auto flush_inode = [&](size_t ino) {
        const uint32_t sec_idx = static_cast<uint32_t>(ino / kInodesPerSector);
        auto* dst_in = reinterpret_cast<KpfsInode*>(shm_buf + 2560);
        for (size_t k = 0; k < kInodesPerSector; ++k) {
            dst_in[k] = inodes[sec_idx * kInodesPerSector + k];
        }
        write_blk_sector(ring, blk_fd, static_cast<uint32_t>(shm_id), kInodeStartSector + sec_idx, 2560);
    };

    auto find_cache_slot = [&](uint32_t sec) -> int32_t {
        for (size_t i = 0; i < kCacheSlots; ++i) {
            if (cache[i].valid && cache[i].sector == sec) return static_cast<int32_t>(i);
        }
        return -1;
    };

    auto alloc_cache_slot = [&](uint32_t sec) -> size_t {
        size_t victim = 0;
        uint32_t oldest = 0xFFFFFFFFu;
        for (size_t i = 0; i < kCacheSlots; ++i) {
            if (!cache[i].valid) { victim = i; break; }
            if (cache[i].last_use < oldest) { oldest = cache[i].last_use; victim = i; }
        }
        cache[victim].valid = true;
        cache[victim].sector = sec;
        cache[victim].last_use = cache_tick++;
        return victim;
    };

    auto cached_read_sector = [&](uint32_t sec, uint8_t out[512]) {
        const int32_t hit = find_cache_slot(sec);
        if (hit >= 0) {
            ++cache_hits;
            cache[hit].last_use = cache_tick++;
            for (size_t i = 0; i < 512; ++i) out[i] = cache[hit].data[i];
            return;
        }
        ++cache_misses;
        const size_t slot = alloc_cache_slot(sec);
        for (size_t i = 0; i < 512; ++i) cache[slot].data[i] = 0;
        if (read_blk_sector(ring, blk_fd, static_cast<uint32_t>(shm_id), sec, 3072)) {
            for (size_t i = 0; i < 512; ++i) cache[slot].data[i] = static_cast<uint8_t>(shm_buf[3072 + i]);
        }
        for (size_t i = 0; i < 512; ++i) out[i] = cache[slot].data[i];
    };

    auto cached_write_sector = [&](uint32_t sec, const uint8_t in[512]) {
        int32_t slot = find_cache_slot(sec);
        if (slot < 0) slot = static_cast<int32_t>(alloc_cache_slot(sec));
        cache[slot].last_use = cache_tick++;
        const uint32_t shm_off = (sec & 3u) * 512u;
        for (size_t i = 0; i < 512; ++i) {
            cache[slot].data[i] = in[i];
            shm_buf[shm_off + i] = static_cast<char>(in[i]);
        }
        write_blk_sector(ring, blk_fd, static_cast<uint32_t>(shm_id), sec, shm_off);
    };

    auto find_inode = [&](const char* name) -> int32_t {
        for (size_t i = 0; i < kMaxInodes; ++i) {
            if (inodes[i].used && name_matches(inodes[i].name, name)) {
                return static_cast<int32_t>(i);
            }
        }
        return -1;
    };

    auto resolve_symlink = [&](int32_t ino) -> int32_t {
        static uint8_t sym_scratch[512];
        for (int hop = 0; hop < 4 && ino >= 0 && inodes[ino].kind == 3; ++hop) {
            if (inodes[ino].sectors[0] == 0) return -1;
            cached_read_sector(inodes[ino].sectors[0], sym_scratch);
            char target[32]{};
            size_t tlen = inodes[ino].size < sizeof(target) - 1 ? inodes[ino].size : sizeof(target) - 1;
            for (size_t k = 0; k < tlen; ++k) target[k] = static_cast<char>(sym_scratch[k]);
            target[tlen] = '\0';
            ino = find_inode(target);
        }
        return (ino >= 0 && inodes[ino].kind != 3) ? ino : -1;
    };

    auto parent_dir_ok = [&](const char* name) -> bool {
        size_t slash = 0;
        bool has_slash = false;
        for (size_t i = 0; name[i] != '\0'; ++i) {
            if (name[i] == '/') { slash = i; has_slash = true; }
        }
        if (!has_slash) return true;
        char dir[32];
        if (slash == 0 || slash >= sizeof(dir)) return false;
        for (size_t i = 0; i < slash; ++i) dir[i] = name[i];
        dir[slash] = '\0';
        const int32_t dino = find_inode(dir);
        return dino >= 0 && inodes[dino].kind == 2;
    };

    auto has_children = [&](const char* dir) {
        for (const auto& in : inodes) {
            if (in.used && is_descendant(in.name, dir)) return true;
        }
        return false;
    };

    auto can_rename = [&](int32_t ino, const char* dst, int32_t old_dst) {
        const bool dir = inodes[ino].kind == 2;
        const size_t dlen = usr::cstr_len(dst);
        if (dlen >= sizeof(inodes[ino].name) || !parent_dir_ok(dst)) return false;
        if (old_dst >= 0 && (inodes[old_dst].kind == 2) != dir) return false;
        if (!dir) return true;

        // KPFS stores full paths. Validate every new name before replacing anything.
        const char* src = inodes[ino].name;
        if (is_descendant(dst, src) || has_children(dst)) return false;
        const size_t slen = usr::cstr_len(src);
        for (const auto& in : inodes) {
            if (in.used && is_descendant(in.name, src) &&
                dlen + usr::cstr_len(in.name + slen) >= sizeof(in.name)) return false;
        }
        return true;
    };

    auto alloc_sector = [&]() -> uint16_t {
        for (uint32_t b = 0; b < kMaxDataSectors; ++b) {
            const uint32_t w = b >> 6;
            const uint32_t bit = b & 63u;
            if ((sb.block_bitmap[w] & (1ULL << bit)) == 0) {
                sb.block_bitmap[w] |= (1ULL << bit);
                return static_cast<uint16_t>(kDataStartSector + b);
            }
        }
        return 0;
    };

    auto free_sector = [&](uint16_t sec) {
        if (sec >= kDataStartSector && sec < kDataStartSector + kMaxDataSectors) {
            const uint32_t b = static_cast<uint32_t>(sec - kDataStartSector);
            sb.block_bitmap[b >> 6] &= ~(1ULL << (b & 63u));
            const int32_t slot = find_cache_slot(sec);
            if (slot >= 0) cache[slot].valid = false;
        }
    };

    static uint8_t sec_scratch[512];
    static uint8_t ind_scratch[512];

    auto get_file_sector = [&](uint32_t ino, size_t blk, bool alloc, bool* allocated_new) -> uint16_t {
        *allocated_new = false;
        if (blk < kDirectBlocks) {
            if (inodes[ino].sectors[blk] == 0 && alloc) {
                inodes[ino].sectors[blk] = alloc_sector();
                *allocated_new = (inodes[ino].sectors[blk] != 0);
            }
            return inodes[ino].sectors[blk];
        }
        const size_t idx = blk - kDirectBlocks;
        if (idx >= kIndirectEntries) return 0;
        if (inodes[ino].indirect == 0) {
            if (!alloc) return 0;
            const uint16_t isec = alloc_sector();
            if (isec == 0) return 0;
            inodes[ino].indirect = isec;
            for (size_t i = 0; i < 512; ++i) ind_scratch[i] = 0;
            cached_write_sector(isec, ind_scratch);
        }
        cached_read_sector(inodes[ino].indirect, ind_scratch);
        auto* ptrs = reinterpret_cast<uint16_t*>(ind_scratch);
        if (ptrs[idx] == 0 && alloc) {
            const uint16_t dsec = alloc_sector();
            if (dsec == 0) return 0;
            ptrs[idx] = dsec;
            cached_write_sector(inodes[ino].indirect, ind_scratch);
            *allocated_new = true;
        }
        return ptrs[idx];
    };

    abi::IpcMsg msg;
    bool has_reply = false;
    uint32_t reply_req_id = 0;
    uint32_t reply_status = 0;
    for (;;) {
        const int32_t r = usr::ipc_reply_and_recv(ring, abi::kIpcRecvAny, &msg,
                                                  has_reply, reply_req_id, reply_status);
        has_reply = false;
        if (r > 0) {
            char* client_page = usr::map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len);
            if (msg.shm_id && !client_page) {
                has_reply = true;
                reply_req_id = msg.req_id;
                reply_status = abi::kErrInval;
                continue;
            }
            if (static_cast<int32_t>(msg.reserved) == ep_fsroot) {
                int32_t reply_code = abi::kErrOk;
                if (msg.op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
                    const bool root = msg.data[0] == '.' && msg.data[1] == '\0';
                    const bool exclusive = (msg.file_offset & (abi::kOpenCreate | abi::kOpenExclusive)) ==
                                           (abi::kOpenCreate | abi::kOpenExclusive);
                    if (exclusive && (root || find_inode(msg.data) >= 0)) {
                        reply_code = abi::kErrExists;
                    } else if (root) {
                        reply_code = abi::kErrNoMem;
                        for (size_t fi = 1; fi < kMaxOpenFids; ++fi) {
                            if (!fids[fi].used) {
                                fids[fi].used = true;
                                fids[fi].inode_idx = 0xFFFFFFFFu; // /fs root directory listing
                                reply_code = static_cast<int32_t>(fi);
                                break;
                            }
                        }
                    } else {
                    int32_t ino = find_inode(msg.data);
                    if (ino >= 0 && inodes[ino].kind == 3) {
                        ino = resolve_symlink(ino);
                    }
                    if (ino < 0 && ((msg.file_offset & (abi::kOpenCreate | abi::kOpenWrite)) != 0)) {
                        if (parent_dir_ok(msg.data)) {
                            for (size_t i = 0; i < kMaxInodes; ++i) {
                                if (!inodes[i].used) {
                                    const uint16_t sec = alloc_sector();
                                    if (sec == 0) break;
                                    inodes[i].used = 1;
                                    inodes[i].kind = 1;
                                    inodes[i].size = 0;
                                    inodes[i].sectors[0] = sec;
                                    for (size_t b = 1; b < kDirectBlocks; ++b) inodes[i].sectors[b] = 0;
                                    inodes[i].indirect = 0;
                                    size_t ni = 0;
                                    while (ni + 1 < sizeof(inodes[i].name) && msg.data[ni] != '\0') {
                                        inodes[i].name[ni] = msg.data[ni];
                                        ++ni;
                                    }
                                    inodes[i].name[ni] = '\0';
                                    inodes[i].mode = abi::creation_mode(msg.file_offset, 0644u);
                                    inodes[i].mtime = now_ticks();
                                    inodes[i].uid = msg.client_uid;
                                    inodes[i].gid = msg.client_gid;
                                    flush_inode(i);
                                    flush_super();
                                    ino = static_cast<int32_t>(i);
                                    break;
                                }
                            }
                        }
                    }
                    if (ino < 0) {
                        reply_code = abi::kErrNoEnt;
                    } else {
                        // Enforce POSIX rwx permission bits for non-root callers.
                        bool perm_ok = (msg.client_uid == 0);
                        if (!perm_ok) {
                            const auto& in = inodes[ino];
                            const uint32_t shift = (msg.client_uid == in.uid) ? 6u
                                                 : (msg.client_gid == in.gid) ? 3u : 0u;
                            const uint16_t bits = static_cast<uint16_t>((in.mode >> shift) & 7u);
                            perm_ok = true;
                            if ((msg.file_offset & abi::kOpenRead) != 0 && (bits & 4u) == 0) perm_ok = false;
                            if ((msg.file_offset & abi::kOpenWrite) != 0 && (bits & 2u) == 0) perm_ok = false;
                        }
                        if (!perm_ok) {
                            reply_code = abi::kErrPerm;
                        } else {
                            reply_code = abi::kErrNoMem;
                            for (size_t fi = 1; fi < kMaxOpenFids; ++fi) {
                                if (!fids[fi].used) {
                                    fids[fi].used = true;
                                    fids[fi].append = (msg.file_offset & abi::kOpenAppend) != 0;
                                    fids[fi].inode_idx = static_cast<uint32_t>(ino);
                                    reply_code = static_cast<int32_t>(fi);
                                    break;
                                }
                            }
                        }
                    }
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kMkdir)) {
                    if (find_inode(msg.data) >= 0) {
                        reply_code = (msg.file_offset & abi::kCreateMode) ? abi::kErrExists : abi::kErrOk;
                    } else if (!parent_dir_ok(msg.data)) {
                        reply_code = abi::kErrNoEnt;
                    } else {
                        reply_code = abi::kErrNoMem;
                        for (size_t i = 0; i < kMaxInodes; ++i) {
                            if (!inodes[i].used) {
                                inodes[i].used = 1;
                                inodes[i].kind = 2; // directory
                                inodes[i].size = 0;
                                for (size_t b = 0; b < kDirectBlocks; ++b) inodes[i].sectors[b] = 0;
                                inodes[i].indirect = 0;
                                size_t ni = 0;
                                while (ni + 1 < sizeof(inodes[i].name) && msg.data[ni] != '\0') {
                                    inodes[i].name[ni] = msg.data[ni];
                                    ++ni;
                                }
                                inodes[i].name[ni] = '\0';
                                inodes[i].mode = abi::creation_mode(msg.file_offset, 0755u);
                                inodes[i].mtime = now_ticks();
                                inodes[i].uid = msg.client_uid;
                                inodes[i].gid = msg.client_gid;
                                flush_inode(i);
                                flush_super();
                                reply_code = abi::kErrOk;
                                break;
                            }
                        }
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kStat)) {
                    int32_t ino = find_inode(msg.data);
                    if (ino >= 0 && !(msg.file_offset & abi::kStatNoFollow)) ino = resolve_symlink(ino);
                    if (ino < 0) {
                        reply_code = abi::kErrNoEnt;
                    } else {
                        const uint32_t packed = (static_cast<uint32_t>(inodes[ino].kind & 0xFu) << 28) |
                                                (inodes[ino].size & 0x0FFFFFFFu);
                        reply_code = static_cast<int32_t>(packed);
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kUnlink)) {
                    const int32_t ino = find_inode(msg.data);
                    if (ino < 0) {
                        reply_code = abi::kErrNoEnt;
                    } else if (inodes[ino].kind == 2 && has_children(inodes[ino].name)) {
                        reply_code = abi::kErrInval;
                    } else {
                        for (size_t b = 0; b < kDirectBlocks; ++b) {
                            if (inodes[ino].sectors[b] != 0) free_sector(inodes[ino].sectors[b]);
                            inodes[ino].sectors[b] = 0;
                        }
                        if (inodes[ino].indirect != 0) {
                            cached_read_sector(inodes[ino].indirect, ind_scratch);
                            const auto* ptrs = reinterpret_cast<const uint16_t*>(ind_scratch);
                            for (size_t b = 0; b < kIndirectEntries; ++b) {
                                if (ptrs[b] != 0) free_sector(ptrs[b]);
                            }
                            free_sector(inodes[ino].indirect);
                            inodes[ino].indirect = 0;
                        }
                        inodes[ino].used = 0;
                        inodes[ino].kind = 0;
                        inodes[ino].size = 0;
                        inodes[ino].name[0] = '\0';
                        locks[ino] = InodeLock{};
                        flush_inode(static_cast<size_t>(ino));
                        flush_super();
                        reply_code = abi::kErrOk;
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kRename)) {
                    const char* src = msg.data;
                    const char* dst = msg.data + msg.len + 1;
                    const int32_t ino = find_inode(src);
                    const int32_t old_dst = find_inode(dst);
                    if (ino < 0) {
                        reply_code = abi::kErrNoEnt;
                    } else if (old_dst != ino && !can_rename(ino, dst, old_dst)) {
                        reply_code = abi::kErrInval;
                    } else {
                        if (old_dst >= 0 && old_dst != ino) {
                            for (size_t b = 0; b < kDirectBlocks; ++b) {
                                if (inodes[old_dst].sectors[b] != 0) free_sector(inodes[old_dst].sectors[b]);
                                inodes[old_dst].sectors[b] = 0;
                            }
                            if (inodes[old_dst].indirect != 0) {
                                cached_read_sector(inodes[old_dst].indirect, ind_scratch);
                                const auto* ptrs = reinterpret_cast<const uint16_t*>(ind_scratch);
                                for (size_t b = 0; b < kIndirectEntries; ++b) {
                                    if (ptrs[b] != 0) free_sector(ptrs[b]);
                                }
                                free_sector(inodes[old_dst].indirect);
                                inodes[old_dst].indirect = 0;
                            }
                            inodes[old_dst].used = 0;
                            inodes[old_dst].kind = 0;
                            inodes[old_dst].size = 0;
                            inodes[old_dst].name[0] = '\0';
                            locks[old_dst] = InodeLock{};
                        }
                        // Rewrite the subtree in place and flush each affected sector once.
                        bool dirty[kInodeSectors]{};
                        if (old_dst >= 0) dirty[old_dst / kInodesPerSector] = true;
                        const bool dir = inodes[ino].kind == 2;
                        for (size_t i = 0; i < kMaxInodes; ++i) {
                            auto& in = inodes[i];
                            if (!in.used) continue;
                            const bool child = i != static_cast<size_t>(ino);
                            if (child && (!dir || !is_descendant(in.name, src))) continue;
                            char name[sizeof(in.name)];
                            size_t end = usr::append_str(name, 0, dst);
                            if (child) end = usr::append_str(name, end, in.name + msg.len);
                            name[end] = '\0';
                            for (size_t k = 0; k <= end; ++k) in.name[k] = name[k];
                            dirty[i / kInodesPerSector] = true;
                        }
                        for (size_t s = 0; s < kInodeSectors; ++s) {
                            if (dirty[s]) flush_inode(s * kInodesPerSector);
                        }
                        flush_super();
                        reply_code = abi::kErrOk;
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kClose)) {
                    if (msg.fid > 0 && msg.fid < kMaxOpenFids) {
                        fids[msg.fid].used = false;
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                    if (msg.fid > 0 && msg.fid < kMaxOpenFids && fids[msg.fid].used) {
                        const uint32_t ino = fids[msg.fid].inode_idx;
                        if (ino >= kMaxInodes || inodes[ino].kind != 1) {
                            reply_code = abi::kErrInval;
                        } else {
                        const char* wsrc = client_page ? client_page + msg.shm_offset : msg.data;
                        size_t wlen = msg.len;
                        if (!client_page && wlen > sizeof(msg.data)) {
                            wlen = sizeof(msg.data);
                        }
                        if (true) {
                        constexpr size_t kMaxFileBytes = kMaxFileBlocks * 512;
                        const size_t base_off = (fids[msg.fid].append && msg.file_offset == 0)
                                                    ? inodes[ino].size
                                                    : msg.file_offset;
                        if (base_off < kMaxFileBytes) {
                            if (base_off + wlen > kMaxFileBytes) wlen = kMaxFileBytes - base_off;
                            size_t written = 0;
                            while (written < wlen) {
                                const size_t cur_off = base_off + written;
                                const size_t blk = cur_off / 512;
                                const size_t in_blk = cur_off % 512;
                                size_t chunk = 512 - in_blk;
                                if (chunk > wlen - written) chunk = wlen - written;

                                bool alloc_new = false;
                                const uint16_t dsec = get_file_sector(ino, blk, true, &alloc_new);
                                if (dsec == 0) break;
                                if (alloc_new) {
                                    for (size_t i = 0; i < 512; ++i) sec_scratch[i] = 0;
                                } else if (chunk < 512) {
                                    cached_read_sector(dsec, sec_scratch);
                                }
                                for (size_t i = 0; i < chunk; ++i) {
                                    sec_scratch[in_blk + i] = static_cast<uint8_t>(wsrc[written + i]);
                                }
                                cached_write_sector(dsec, sec_scratch);
                                written += chunk;
                            }
                            if (base_off + written > inodes[ino].size) {
                                inodes[ino].size = static_cast<uint32_t>(base_off + written);
                            }
                            inodes[ino].mtime = now_ticks();
                            flush_inode(ino);
                            flush_super();
                            reply_code = written > 0 || msg.len == 0 ? static_cast<int32_t>(written) : abi::kErrNoMem;
                        } else {
                            reply_code = abi::kErrNoMem;
                        }
                        }
                        }
                    } else {
                        reply_code = abi::kErrBadFd;
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead) && msg.shm_id != 0) {
                    if (msg.fid > 0 && msg.fid < kMaxOpenFids && fids[msg.fid].used) {
                        const uint32_t ino = fids[msg.fid].inode_idx;
                        char* dst = client_page;
                        if (dst && (ino == 0xFFFFFFFFu || inodes[ino].kind == 2)) {
                            // Directory listing for /fs/. (root) or /fs/<dir>
                            char dbuf[192];
                            size_t dpos = 0;
                            const char* dir_pfx = (ino == 0xFFFFFFFFu) ? "" : inodes[ino].name;
                            size_t pfx_len = 0;
                            while (dir_pfx[pfx_len] != '\0') ++pfx_len;
                            for (size_t i = 0; i < kMaxInodes; ++i) {
                                if (!inodes[i].used) continue;
                                const char* nm = inodes[i].name;
                                const char* entry = nullptr;
                                if (ino == 0xFFFFFFFFu) {
                                    bool has_slash = false;
                                    for (size_t k = 0; nm[k] != '\0'; ++k) {
                                        if (nm[k] == '/') { has_slash = true; break; }
                                    }
                                    if (!has_slash) entry = nm;
                                } else {
                                    bool match = true;
                                    for (size_t k = 0; k < pfx_len; ++k) {
                                        if (nm[k] != dir_pfx[k]) { match = false; break; }
                                    }
                                    if (match && nm[pfx_len] == '/' && nm[pfx_len + 1] != '\0') {
                                        entry = nm + pfx_len + 1;
                                    }
                                }
                                if (entry) {
                                    if (dpos > 0 && dpos + 1 < sizeof(dbuf)) dbuf[dpos++] = ' ';
                                    for (size_t k = 0; entry[k] != '\0' && dpos + 2 < sizeof(dbuf); ++k) {
                                        dbuf[dpos++] = entry[k];
                                    }
                                    if (inodes[i].kind == 2 && dpos + 1 < sizeof(dbuf)) dbuf[dpos++] = '/';
                                }
                            }
                            dbuf[dpos] = '\0';
                            const size_t n = dpos < msg.len ? dpos : msg.len;
                            for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = dbuf[i];
                            if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                            reply_code = static_cast<int32_t>(n);
                        } else if (dst) {
                            const size_t fsize = inodes[ino].size;
                            const size_t base_off = msg.file_offset;
                            size_t to_read = (base_off < fsize) ? (fsize - base_off) : 0;
                            if (to_read > msg.len) to_read = msg.len;
                            size_t done = 0;
                            while (done < to_read) {
                                const size_t cur_off = base_off + done;
                                const size_t blk = cur_off / 512;
                                const size_t in_blk = cur_off % 512;
                                size_t chunk = 512 - in_blk;
                                if (chunk > to_read - done) chunk = to_read - done;
                                bool dummy = false;
                                const uint16_t dsec = get_file_sector(ino, blk, false, &dummy);
                                if (dsec != 0) {
                                    cached_read_sector(dsec, sec_scratch);
                                    for (size_t i = 0; i < chunk; ++i) {
                                        dst[msg.shm_offset + done + i] = static_cast<char>(sec_scratch[in_blk + i]);
                                    }
                                }
                                done += chunk;
                            }
                            if (done < msg.len) dst[msg.shm_offset + done] = '\0';
                            reply_code = static_cast<int32_t>(done);
                        } else {
                            reply_code = abi::kErrInval;
                        }
                    } else {
                        reply_code = abi::kErrBadFd;
                    }
                }
                has_reply = true;
                reply_req_id = msg.req_id;
                reply_status = static_cast<uint32_t>(reply_code);
                continue;
            }

            // Only /fs/ctl accepts writes among the exact-match endpoints.
            if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite) &&
                static_cast<int32_t>(msg.reserved) != ep_ctl) {
                has_reply = true;
                reply_req_id = msg.req_id;
                reply_status = abi::kErrPerm;
                continue;
            }

            char cache_buf[80];
            const char* src = motd;
            size_t src_len = motd_len;
            if (static_cast<int32_t>(msg.reserved) == ep_ver) {
                src = version;
                src_len = version_len;
            } else if (static_cast<int32_t>(msg.reserved) == ep_ls) {
                src = ls_buf;
                src_len = ls_len;
            } else if (static_cast<int32_t>(msg.reserved) == ep_cache) {
                size_t p = 0;
                p = usr::append_str(cache_buf, p, "hits=");
                p = usr::append_uint(cache_buf, p, cache_hits);
                p = usr::append_str(cache_buf, p, " misses=");
                p = usr::append_uint(cache_buf, p, cache_misses);
                cache_buf[p] = '\0';
                src = cache_buf;
                src_len = p;
            } else if (static_cast<int32_t>(msg.reserved) == ep_statfs) {
                uint32_t sec_used = 0;
                for (uint32_t b = 0; b < kMaxDataSectors; ++b) {
                    if ((sb.block_bitmap[b >> 6] & (1ULL << (b & 63u))) != 0) ++sec_used;
                }
                uint32_t ino_used = 0;
                for (size_t i = 0; i < kMaxInodes; ++i) {
                    if (inodes[i].used) ++ino_used;
                }
                size_t p = 0;
                p = usr::append_str(cache_buf, p, "sectors=");
                p = usr::append_uint(cache_buf, p, sec_used);
                p = usr::append_str(cache_buf, p, "/");
                p = usr::append_uint(cache_buf, p, kMaxDataSectors);
                p = usr::append_str(cache_buf, p, " inodes=");
                p = usr::append_uint(cache_buf, p, ino_used);
                p = usr::append_str(cache_buf, p, "/");
                p = usr::append_uint(cache_buf, p, kMaxInodes);
                cache_buf[p] = '\0';
                src = cache_buf;
                src_len = p;
            } else if (static_cast<int32_t>(msg.reserved) == ep_ctl) {
                if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                    const char* wsrc = client_page ? client_page + msg.shm_offset : msg.data;
                    size_t wlen = msg.len;
                    char cmd[64]{};
                    if (wlen >= sizeof(cmd)) wlen = sizeof(cmd) - 1;
                    for (size_t i = 0; i < wlen; ++i) cmd[i] = wsrc[i];
                    while (wlen > 0 && (cmd[wlen - 1] == '\n' || cmd[wlen - 1] == '\r' || cmd[wlen - 1] == ' ')) --wlen;
                    cmd[wlen] = '\0';
                    ctl_resp_len = 0;
                    if (wlen == 4 && cmd[0] == 's' && cmd[1] == 'y' && cmd[2] == 'n' && cmd[3] == 'c') {
                        flush_super();
                        for (uint32_t s = 0; s < kInodeSectors; ++s) {
                            flush_inode(static_cast<size_t>(s) * kInodesPerSector);
                        }
                        ctl_resp_len = usr::append_str(ctl_resp, 0, "sync OK");
                    } else if (wlen > 6 && cmd[0] == 'c' && cmd[1] == 'h' && cmd[2] == 'm' &&
                        cmd[3] == 'o' && cmd[4] == 'd' && cmd[5] == ' ') {
                        const char* p = cmd + 6;
                        uint16_t mode = 0;
                        while (*p >= '0' && *p <= '7') {
                            mode = static_cast<uint16_t>((mode << 3) | static_cast<uint16_t>(*p - '0'));
                            ++p;
                        }
                        while (*p == ' ') ++p;
                        if (p[0] == '/' && p[1] == 'f' && p[2] == 's' && p[3] == '/') p += 4;
                        const int32_t ino = find_inode(p);
                        if (ino >= 0) {
                            inodes[ino].mode = mode & 0777u;
                            inodes[ino].mtime = now_ticks();
                            flush_inode(static_cast<size_t>(ino));
                            ctl_resp_len = usr::append_str(ctl_resp, 0, "ok");
                        } else {
                            ctl_resp_len = usr::append_str(ctl_resp, 0, "ENOENT");
                        }
                    } else if (wlen > 5 && cmd[0] == 's' && cmd[1] == 't' && cmd[2] == 'a' &&
                               cmd[3] == 't' && cmd[4] == ' ') {
                        const char* p = cmd + 5;
                        while (*p == ' ') ++p;
                        if (p[0] == '/' && p[1] == 'f' && p[2] == 's' && p[3] == '/') p += 4;
                        const int32_t ino = find_inode(p);
                        if (ino >= 0) {
                            const auto& in = inodes[ino];
                            size_t q = 0;
                            q = usr::append_str(ctl_resp, q, "mode=0");
                            ctl_resp[q++] = static_cast<char>('0' + ((in.mode >> 6) & 7u));
                            ctl_resp[q++] = static_cast<char>('0' + ((in.mode >> 3) & 7u));
                            ctl_resp[q++] = static_cast<char>('0' + (in.mode & 7u));
                            q = usr::append_str(ctl_resp, q, " size=");
                            q = usr::append_uint(ctl_resp, q, in.size);
                            q = usr::append_str(ctl_resp, q, " mtime=");
                            q = usr::append_uint(ctl_resp, q, in.mtime);
                            q = usr::append_str(ctl_resp, q, " uid=");
                            q = usr::append_uint(ctl_resp, q, in.uid);
                            q = usr::append_str(ctl_resp, q, " gid=");
                            q = usr::append_uint(ctl_resp, q, in.gid);
                            q = usr::append_str(ctl_resp, q,
                                                in.kind == 2 ? " kind=dir name="
                                                             : (in.kind == 3 ? " kind=symlink name=" : " kind=file name="));
                            q = usr::append_str(ctl_resp, q, in.name);
                            ctl_resp_len = q;
                        } else {
                            ctl_resp_len = usr::append_str(ctl_resp, 0, "ENOENT");
                        }
                    } else if (wlen > 9 && __builtin_memcmp(cmd, "readlink ", 9) == 0) {
                        const int32_t ino = find_inode(cmd + 9);
                        if (ino >= 0 && inodes[ino].kind == 3 && inodes[ino].size < sizeof(ctl_resp)) {
                            cached_read_sector(inodes[ino].sectors[0], sec_scratch);
                            ctl_resp_len = inodes[ino].size;
                            for (size_t i = 0; i < ctl_resp_len; ++i) ctl_resp[i] = static_cast<char>(sec_scratch[i]);
                        }
                    } else if (wlen > 8 && cmd[0] == 's' && cmd[1] == 'y' && cmd[2] == 'm' &&
                               cmd[3] == 'l' && cmd[4] == 'i' && cmd[5] == 'n' && cmd[6] == 'k' && cmd[7] == ' ') {
                        const char* p = cmd + 8;
                        while (*p == ' ') ++p;
                        if (p[0] == '/' && p[1] == 'f' && p[2] == 's' && p[3] == '/') p += 4;
                        char tgt[32]{}, lnk[32]{};
                        size_t tl = 0, ll = 0;
                        while (*p && *p != ' ' && tl + 1 < sizeof(tgt)) tgt[tl++] = *p++;
                        tgt[tl] = '\0';
                        while (*p == ' ') ++p;
                        if (p[0] == '/' && p[1] == 'f' && p[2] == 's' && p[3] == '/') p += 4;
                        while (*p && *p != ' ' && ll + 1 < sizeof(lnk)) lnk[ll++] = *p++;
                        lnk[ll] = '\0';
                        if (tl == 0 || ll == 0 || !parent_dir_ok(lnk) || find_inode(lnk) >= 0) {
                            ctl_resp_len = usr::append_str(ctl_resp, 0, "EINVAL");
                        } else {
                            int32_t slot = -1;
                            for (size_t i = 0; i < kMaxInodes; ++i) {
                                if (!inodes[i].used) { slot = static_cast<int32_t>(i); break; }
                            }
                            const uint16_t sec = (slot >= 0) ? alloc_sector() : 0;
                            if (slot < 0 || sec == 0) {
                                ctl_resp_len = usr::append_str(ctl_resp, 0, "ENOMEM");
                            } else {
                                inodes[slot].used = 1;
                                inodes[slot].kind = 3; // symlink
                                inodes[slot].size = static_cast<uint32_t>(tl);
                                inodes[slot].sectors[0] = sec;
                                for (size_t b = 1; b < kDirectBlocks; ++b) inodes[slot].sectors[b] = 0;
                                inodes[slot].indirect = 0;
                                for (size_t k = 0; k <= ll; ++k) inodes[slot].name[k] = lnk[k];
                                inodes[slot].mode = 0777u;
                                inodes[slot].mtime = now_ticks();
                                inodes[slot].uid = msg.client_uid;
                                inodes[slot].gid = msg.client_gid;
                                for (size_t k = 0; k < 512; ++k) sec_scratch[k] = 0;
                                for (size_t k = 0; k < tl; ++k) sec_scratch[k] = static_cast<uint8_t>(tgt[k]);
                                cached_write_sector(sec, sec_scratch);
                                flush_inode(static_cast<size_t>(slot));
                                flush_super();
                                ctl_resp_len = usr::append_str(ctl_resp, 0, "ok");
                            }
                        }
                    } else if (wlen > 6 && cmd[0] == 'r' && cmd[1] == 'm' && cmd[2] == 'd' &&
                               cmd[3] == 'i' && cmd[4] == 'r' && cmd[5] == ' ') {
                        const char* p = cmd + 6;
                        while (*p == ' ') ++p;
                        if (p[0] == '/' && p[1] == 'f' && p[2] == 's' && p[3] == '/') p += 4;
                        const int32_t ino = find_inode(p);
                        if (ino < 0) {
                            ctl_resp_len = usr::append_str(ctl_resp, 0, "ENOENT");
                        } else if (inodes[ino].kind != 2) {
                            ctl_resp_len = usr::append_str(ctl_resp, 0, "ENOTDIR");
                        } else if (has_children(inodes[ino].name)) {
                            ctl_resp_len = usr::append_str(ctl_resp, 0, "ENOTEMPTY");
                        } else {
                            inodes[ino].used = 0;
                            locks[ino] = InodeLock{};
                            flush_inode(static_cast<size_t>(ino));
                            flush_super();
                            ctl_resp_len = usr::append_str(ctl_resp, 0, "ok");
                        }
                    } else if (wlen > 6 && cmd[0] == 'f' && cmd[1] == 'l' && cmd[2] == 'o' &&
                               cmd[3] == 'c' && cmd[4] == 'k' && cmd[5] == ' ') {
                        const char* p = cmd + 6;
                        while (*p == ' ') ++p;
                        char op[4]{};
                        size_t ol = 0;
                        while (*p && *p != ' ' && ol + 1 < sizeof(op)) op[ol++] = *p++;
                        op[ol] = '\0';
                        while (*p == ' ') ++p;
                        if (p[0] == '/' && p[1] == 'f' && p[2] == 's' && p[3] == '/') p += 4;
                        char path[32]{};
                        size_t pl = 0;
                        while (*p && *p != ' ' && pl + 1 < sizeof(path)) path[pl++] = *p++;
                        path[pl] = '\0';
                        while (*p == ' ') ++p;
                        uint32_t owner = 1;
                        if (*p >= '0' && *p <= '9') {
                            owner = 0;
                            while (*p >= '0' && *p <= '9') {
                                owner = owner * 10u + static_cast<uint32_t>(*p - '0');
                                ++p;
                            }
                        }
                        int32_t ino = find_inode(path);
                        if (ino >= 0 && inodes[ino].kind == 3) ino = resolve_symlink(ino);
                        if (ino < 0) {
                            ctl_resp_len = usr::append_str(ctl_resp, 0, "ENOENT");
                        } else {
                            auto& lk = locks[ino];
                            if (op[0] == 's' && op[1] == 'h') {
                                if (lk.mode == 2 && lk.owner != owner) {
                                    ctl_resp_len = usr::append_str(ctl_resp, 0, "EAGAIN");
                                } else {
                                    lk.mode = 1;
                                    if (lk.sh_count < 255) ++lk.sh_count;
                                    ctl_resp_len = usr::append_str(ctl_resp, 0, "ok");
                                }
                            } else if (op[0] == 'e' && op[1] == 'x') {
                                if (lk.mode == 0 || (lk.mode == 2 && lk.owner == owner)) {
                                    lk.mode = 2;
                                    lk.sh_count = 0;
                                    lk.owner = owner;
                                    ctl_resp_len = usr::append_str(ctl_resp, 0, "ok");
                                } else {
                                    ctl_resp_len = usr::append_str(ctl_resp, 0, "EAGAIN");
                                }
                            } else if (op[0] == 'u' && op[1] == 'n') {
                                if (lk.mode == 1) {
                                    if (lk.sh_count > 1) --lk.sh_count;
                                    else { lk.mode = 0; lk.sh_count = 0; }
                                    ctl_resp_len = usr::append_str(ctl_resp, 0, "ok");
                                } else if (lk.mode == 2 && (lk.owner == owner || owner == 0)) {
                                    lk.mode = 0;
                                    lk.owner = 0;
                                    ctl_resp_len = usr::append_str(ctl_resp, 0, "ok");
                                } else {
                                    ctl_resp_len = usr::append_str(ctl_resp, 0, "ok");
                                }
                            } else {
                                ctl_resp_len = usr::append_str(ctl_resp, 0, "EINVAL");
                            }
                        }
                    }
                    ctl_resp[ctl_resp_len] = '\0';
                    has_reply = true;
                    reply_req_id = msg.req_id;
                    reply_status = msg.len;
                    continue;
                }
                src = ctl_resp;
                src_len = ctl_resp_len;
            } else if (static_cast<int32_t>(msg.reserved) == ep_lsl) {
                static char lsl_buf[384];
                size_t p = 0;
                for (size_t i = 0; i < kMaxInodes && p + 40 < sizeof(lsl_buf); ++i) {
                    if (!inodes[i].used) continue;
                    const auto& in = inodes[i];
                    if (p > 0) lsl_buf[p++] = ' ';
                    lsl_buf[p++] = (in.kind == 2) ? 'd' : (in.kind == 3 ? 'l' : '-');
                    for (int s = 6; s >= 0; s -= 3) {
                        const uint16_t bits = static_cast<uint16_t>((in.mode >> s) & 7u);
                        lsl_buf[p++] = (bits & 4u) ? 'r' : '-';
                        lsl_buf[p++] = (bits & 2u) ? 'w' : '-';
                        lsl_buf[p++] = (bits & 1u) ? 'x' : '-';
                    }
                    lsl_buf[p++] = ' ';
                    p = usr::append_uint(lsl_buf, p, in.size);
                    lsl_buf[p++] = ' ';
                    p = usr::append_str(lsl_buf, p, in.name);
                    if (in.kind == 2) lsl_buf[p++] = '/';
                }
                lsl_buf[p] = '\0';
                src = lsl_buf;
                src_len = p;
            } else {
                (void)ep_motd;
            }

            reply_status = abi::kErrOk;
            if (msg.shm_id != 0) {
                char* dst = client_page;
                if (dst) {
                    const size_t offset = msg.file_offset;
                    const size_t remaining = offset < src_len ? src_len - offset : 0;
                    const size_t n = remaining < msg.len ? remaining : msg.len;
                    reply_status = static_cast<uint32_t>(n);
                    for (size_t i = 0; i < n; ++i) {
                        dst[msg.shm_offset + i] = src[offset + i];
                    }
                    if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                }
            }
            has_reply = true;
            reply_req_id = msg.req_id;
        } else if (r == abi::kErrAgain) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 304));
        }
    }
}
