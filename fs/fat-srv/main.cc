// FAT12/FAT16/FAT32 filesystem server with VFAT LFN support
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "common/ring_client.h"
#include "abi/endian.h"

namespace {

using abi::rd_le16;
using abi::rd_le32;
using abi::wr_le16;
using abi::wr_le32;

uintptr_t fat_shm_va() {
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

constexpr uint32_t kFatEoc  = 0x0FFFFFF8u;
constexpr uint32_t kFatMask = 0x0FFFFFFFu;
constexpr uint8_t  kAttrReadOnly = 0x01u;
constexpr uint8_t  kAttrVolumeId = 0x08u;
constexpr uint8_t  kAttrLfn      = 0x0Fu;
constexpr uint8_t  kAttrDir      = 0x10u;
constexpr uint8_t  kAttrArchive  = 0x20u;

char to_upper(char c) {
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

bool name_eq_ci(const char* a, size_t alen, const char* b, size_t blen) {
    if (alen != blen) return false;
    for (size_t i = 0; i < alen; ++i) {
        if (to_upper(a[i]) != to_upper(b[i])) return false;
    }
    return true;
}

bool is_dot_or_dotdot(const char* s, size_t n) {
    return (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.');
}

uint8_t lfn_checksum(const uint8_t sname[11]) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; ++i) {
        sum = static_cast<uint8_t>(((sum & 1u) ? 0x80u : 0u) + (sum >> 1) + sname[i]);
    }
    return sum;
}

void format_short_name(const uint8_t raw[11], char* out, size_t* out_len) {
    size_t n = 0;
    size_t base_end = 8;
    while (base_end > 0 && raw[base_end - 1] == ' ') --base_end;
    for (size_t i = 0; i < base_end; ++i) out[n++] = static_cast<char>(raw[i]);
    size_t ext_end = 3;
    while (ext_end > 0 && raw[8 + ext_end - 1] == ' ') --ext_end;
    if (ext_end > 0) {
        out[n++] = '.';
        for (size_t i = 0; i < ext_end; ++i) out[n++] = static_cast<char>(raw[8 + i]);
    }
    out[n] = '\0';
    *out_len = n;
}

bool is_valid_83_char(char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
    return c == '_' || c == '-' || c == '$' || c == '~' || c == '!' || c == '#';
}

// Build an 8.3 name; returns true if the input fits 8.3 losslessly without needing LFN.
bool make_short_name(const char* name, size_t len, uint32_t uniq_num, uint8_t out[11]) {
    for (int i = 0; i < 11; ++i) out[i] = ' ';
    size_t dot = len;
    for (size_t i = len; i > 0; --i) {
        if (name[i - 1] == '.') { dot = i - 1; break; }
    }
    bool exact = true;
    size_t bi = 0;
    for (size_t i = 0; i < dot; ++i) {
        char c = to_upper(name[i]);
        if (c != name[i] || !is_valid_83_char(c)) exact = false;
        if (c == ' ' || c == '.') { exact = false; continue; }
        if (!is_valid_83_char(c)) c = '_';
        if (bi < 8) out[bi++] = static_cast<uint8_t>(c);
        else exact = false;
    }
    if (bi == 0) { out[0] = '_'; bi = 1; exact = false; }
    size_t ei = 0;
    if (dot < len) {
        for (size_t i = dot + 1; i < len; ++i) {
            char c = to_upper(name[i]);
            if (c != name[i] || !is_valid_83_char(c)) exact = false;
            if (c == ' ' || c == '.') { exact = false; continue; }
            if (!is_valid_83_char(c)) c = '_';
            if (ei < 3) out[8 + ei++] = static_cast<uint8_t>(c);
            else exact = false;
        }
    }
    if (!exact || uniq_num > 0) {
        uint32_t u = (uniq_num > 0) ? uniq_num : 1u;
        char num[8];
        size_t nd = 0;
        uint32_t t = u;
        do { num[nd++] = static_cast<char>('0' + (t % 10u)); t /= 10u; } while (t > 0 && nd < 6);
        size_t keep = (bi + 1 + nd <= 8) ? bi : (8 - 1 - nd);
        out[keep] = '~';
        for (size_t k = 0; k < nd; ++k) out[keep + 1 + k] = static_cast<uint8_t>(num[nd - 1 - k]);
        for (size_t k = keep + 1 + nd; k < 8; ++k) out[k] = ' ';
        return false;
    }
    return exact;
}

struct DirEntryLoc {
    uint32_t dir_clus;
    uint32_t entry_sec;
    uint32_t entry_off;
    uint32_t first_clus;
    uint32_t size;
    uint8_t  attr;
    uint32_t lfn_start_idx; // entry index within dir cluster chain
    uint32_t short_idx;
};

struct Fat32Fs {
    abi::IoRing* ring;
    int32_t  blk_fd;
    uint32_t shm_id;
    char*    shm_buf;

    uint32_t bytes_per_sec;
    uint32_t sec_per_clus;
    uint32_t clus_size;
    uint32_t rsvd_sec_cnt;
    uint32_t num_fats;
    uint32_t fat_sz32;
    uint32_t root_clus;
    uint32_t total_sec;
    uint32_t data_start_sec;
    uint32_t max_clus;
    uint32_t alloc_hint;
    bool     mounted;

    // 32-slot write-back 512-byte sector cache inside 16 KiB SHM.
    static constexpr size_t kCacheSlots = 32;
    uint32_t cache_sec[kCacheSlots];
    uint32_t cache_age[kCacheSlots];
    bool     cache_valid[kCacheSlots];
    bool     cache_dirty[kCacheSlots];
    uint32_t cache_clock;

    bool sec_io_slot(bool is_write, uint32_t sec, size_t slot) {
        abi::Sqe sq = usr::make_sqe(is_write ? abi::OpCode::kWrite : abi::OpCode::kRead,
                                    static_cast<uint32_t>(blk_fd), 0, 512, 0, is_write ? 301 : 300);
        sq.flags = abi::kSqeFlagShm;
        sq.aux[0] = shm_id;
        sq.offset = static_cast<uint32_t>(slot) * 512u;
        sq.aux[1] = static_cast<uint64_t>(sec) << 9;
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

    size_t cache_pick(uint32_t sec, bool* hit) {
        for (size_t i = 0; i < kCacheSlots; ++i) {
            if (cache_valid[i] && cache_sec[i] == sec) {
                cache_age[i] = ++cache_clock;
                *hit = true;
                return i;
            }
        }
        size_t victim = 0;
        uint32_t oldest = 0xFFFFFFFFu;
        for (size_t i = 0; i < kCacheSlots; ++i) {
            if (!cache_valid[i]) { victim = i; break; }
            if (cache_age[i] < oldest) { oldest = cache_age[i]; victim = i; }
        }
        if (cache_valid[victim] && cache_dirty[victim]) {
            sec_io_slot(true, cache_sec[victim], victim);
            cache_dirty[victim] = false;
        }
        *hit = false;
        return victim;
    }

    uint8_t* sec_get(uint32_t sec, size_t* slot_out = nullptr) {
        bool hit = false;
        const size_t s = cache_pick(sec, &hit);
        if (!hit) {
            if (!sec_io_slot(false, sec, s)) return nullptr;
            cache_valid[s] = true;
            cache_dirty[s] = false;
            cache_sec[s] = sec;
            cache_age[s] = ++cache_clock;
        }
        if (slot_out) *slot_out = s;
        return reinterpret_cast<uint8_t*>(shm_buf) + s * 512u;
    }

    bool sec_read(uint32_t sec, uint8_t out[512]) {
        const uint8_t* p = sec_get(sec);
        if (!p) return false;
        for (size_t i = 0; i < 512; ++i) out[i] = p[i];
        return true;
    }

    bool sec_write(uint32_t sec, const uint8_t in[512]) {
        bool hit = false;
        const size_t s = cache_pick(sec, &hit);
        uint8_t* dst = reinterpret_cast<uint8_t*>(shm_buf) + s * 512u;
        if (in != dst) {
            for (size_t i = 0; i < 512; ++i) dst[i] = in[i];
        }
        cache_valid[s] = true;
        cache_dirty[s] = true;
        cache_sec[s] = sec;
        cache_age[s] = ++cache_clock;
        return true;
    }

    bool fsync_all() {
        for (size_t i = 0; i < kCacheSlots; ++i) {
            if (cache_valid[i] && cache_dirty[i]) {
                sec_io_slot(true, cache_sec[i], i);
                cache_dirty[i] = false;
            }
        }
        abi::Sqe sync = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(blk_fd), 0, 0, 0, 302);
        sync.aux[1] = 0;
        while (usr::ring_call(*ring, sync) == abi::kErrAgain) {}
        return true;
    }

    bool probe_and_mount(int32_t fd) {
        blk_fd = fd;
        for (size_t i = 0; i < kCacheSlots; ++i) { cache_valid[i] = false; cache_dirty[i] = false; }
        uint8_t bpb[512]{};
        if (!sec_read(0, bpb)) return false;
        if (bpb[510] != 0x55u || bpb[511] != 0xAAu) return false;
        const uint16_t bps = rd_le16(bpb + 11);
        const uint8_t  spc = bpb[13];
        const uint16_t rsvd = rd_le16(bpb + 14);
        const uint8_t  nfats = bpb[16];
        const uint16_t root_cnt = rd_le16(bpb + 17);
        const uint16_t fat16 = rd_le16(bpb + 22);
        const uint32_t tot16 = rd_le16(bpb + 19);
        const uint32_t tot32 = rd_le32(bpb + 32);
        const uint32_t fsz32 = rd_le32(bpb + 36);
        const uint32_t rclus = rd_le32(bpb + 44);
        if (bps != 512u || spc == 0 || (spc & (spc - 1u)) != 0 || spc > 64u) return false;
        if (rsvd == 0 || nfats == 0 || nfats > 4u || root_cnt != 0 || fat16 != 0) return false;
        if (fsz32 == 0 || rclus < 2u) return false;
        const uint32_t tot = (tot16 != 0) ? tot16 : tot32;
        const uint32_t data_start = static_cast<uint32_t>(rsvd) + static_cast<uint32_t>(nfats) * fsz32;
        if (tot <= data_start) return false;
        const uint32_t data_secs = tot - data_start;
        const uint32_t clus_cnt = data_secs / spc;
        if (clus_cnt < 16u) return false;

        bytes_per_sec  = bps;
        sec_per_clus   = spc;
        clus_size      = static_cast<uint32_t>(bps) * spc;
        rsvd_sec_cnt   = rsvd;
        num_fats       = nfats;
        fat_sz32       = fsz32;
        root_clus      = rclus;
        total_sec      = tot;
        data_start_sec = data_start;
        max_clus       = clus_cnt + 2u;
        alloc_hint     = 2u;
        mounted        = true;
        return true;
    }

    uint32_t clus_to_sec(uint32_t clus) const {
        return data_start_sec + (clus - 2u) * sec_per_clus;
    }

    uint32_t fat_get(uint32_t clus) {
        if (clus < 2u || clus >= max_clus) return kFatEoc;
        const uint32_t fat_off = clus * 4u;
        const uint32_t sec = rsvd_sec_cnt + (fat_off / 512u);
        const uint32_t off = fat_off % 512u;
        const uint8_t* p = sec_get(sec);
        if (!p) return kFatEoc;
        return rd_le32(p + off) & kFatMask;
    }

    bool fat_set(uint32_t clus, uint32_t val) {
        if (clus < 2u || clus >= max_clus) return false;
        const uint32_t fat_off = clus * 4u;
        const uint32_t rel_sec = fat_off / 512u;
        const uint32_t off = fat_off % 512u;
        for (uint32_t f = 0; f < num_fats; ++f) {
            const uint32_t sec = rsvd_sec_cnt + f * fat_sz32 + rel_sec;
            size_t slot = 0;
            uint8_t* p = sec_get(sec, &slot);
            if (!p) return false;
            const uint32_t old = rd_le32(p + off);
            wr_le32(p + off, (old & 0xF0000000u) | (val & kFatMask));
            cache_dirty[slot] = true;
        }
        return true;
    }

    uint32_t alloc_cluster() {
        for (uint32_t pass = 0; pass < 2; ++pass) {
            const uint32_t start = (pass == 0) ? alloc_hint : 2u;
            const uint32_t end = (pass == 0) ? max_clus : alloc_hint;
            for (uint32_t c = start; c < end; ++c) {
                if (fat_get(c) == 0u) {
                    if (!fat_set(c, 0x0FFFFFFFu)) return 0;
                    uint8_t zero[512]{};
                    const uint32_t base = clus_to_sec(c);
                    for (uint32_t s = 0; s < sec_per_clus; ++s) sec_write(base + s, zero);
                    alloc_hint = (c + 1u < max_clus) ? (c + 1u) : 2u;
                    return c;
                }
            }
        }
        return 0;
    }

    void free_chain(uint32_t start_clus) {
        uint32_t c = start_clus;
        uint32_t guard = 0;
        while (c >= 2u && c < max_clus && guard++ < 65536u) {
            const uint32_t next = fat_get(c);
            fat_set(c, 0u);
            if (next >= kFatEoc || next < 2u) break;
            c = next;
        }
    }

    // Lookup a single directory component inside dir_clus (handles both VFAT LFN and 8.3).
    bool dir_lookup(uint32_t dir_clus, const char* name, size_t nlen, DirEntryLoc* out) {
        char lfn_buf[260]{};
        bool lfn_active = false;
        uint8_t lfn_cksum = 0;
        uint32_t lfn_start = 0;
        uint32_t cur_clus = dir_clus;
        uint32_t idx = 0;
        uint32_t guard = 0;
        while (cur_clus >= 2u && cur_clus < max_clus && guard++ < 4096u) {
            const uint32_t base = clus_to_sec(cur_clus);
            for (uint32_t s = 0; s < sec_per_clus; ++s) {
                uint8_t sec[512];
                if (!sec_read(base + s, sec)) return false;
                for (uint32_t off = 0; off < 512; off += 32, ++idx) {
                    const uint8_t* e = sec + off;
                    if (e[0] == 0x00u) return false;
                    if (e[0] == 0xE5u) { lfn_active = false; continue; }
                    if (e[11] == kAttrLfn) {
                        const uint8_t seq = e[0] & 0x1Fu;
                        if (e[0] & 0x40u) {
                            for (size_t k = 0; k < sizeof(lfn_buf); ++k) lfn_buf[k] = 0;
                            lfn_active = (seq >= 1 && seq <= 20);
                            lfn_cksum = e[13];
                            lfn_start = idx;
                        }
                        if (lfn_active && seq >= 1 && seq <= 20 && e[13] == lfn_cksum) {
                            const size_t pos = static_cast<size_t>(seq - 1u) * 13u;
                            static constexpr uint8_t kOffs[13] = {1,3,5,7,9, 14,16,18,20,22,24, 28,30};
                            for (size_t k = 0; k < 13; ++k) {
                                const uint16_t ch = rd_le16(e + kOffs[k]);
                                if (ch == 0x0000u || ch == 0xFFFFu) {
                                    if (pos + k < sizeof(lfn_buf)) lfn_buf[pos + k] = '\0';
                                    break;
                                }
                                if (pos + k < sizeof(lfn_buf) - 1) {
                                    lfn_buf[pos + k] = (ch < 128u) ? static_cast<char>(ch) : '?';
                                }
                            }
                        }
                        continue;
                    }
                    if (e[11] & kAttrVolumeId) { lfn_active = false; continue; }
                    char sname[16];
                    size_t slen = 0;
                    format_short_name(e, sname, &slen);
                    bool matched = name_eq_ci(sname, slen, name, nlen);
                    if (!matched && lfn_active && lfn_checksum(e) == lfn_cksum) {
                        const size_t llen = usr::cstr_len(lfn_buf);
                        matched = name_eq_ci(lfn_buf, llen, name, nlen);
                    }
                    const bool had_lfn = (lfn_active && lfn_checksum(e) == lfn_cksum);
                    lfn_active = false;
                    if (matched) {
                        out->dir_clus      = dir_clus;
                        out->entry_sec     = base + s;
                        out->entry_off     = off;
                        out->first_clus    = (static_cast<uint32_t>(rd_le16(e + 20)) << 16) | rd_le16(e + 26);
                        out->size          = rd_le32(e + 28);
                        out->attr          = e[11];
                        out->lfn_start_idx = had_lfn ? lfn_start : idx;
                        out->short_idx     = idx;
                        return true;
                    }
                }
            }
            const uint32_t next = fat_get(cur_clus);
            if (next >= kFatEoc || next < 2u) break;
            cur_clus = next;
        }
        return false;
    }

    bool resolve_path(const char* rel, size_t rlen, DirEntryLoc* out, bool* is_root) {
        *is_root = false;
        while (rlen > 0 && rel[0] == '/') { ++rel; --rlen; }
        while (rlen > 0 && rel[rlen - 1] == '/') --rlen;
        if (rlen == 0 || (rlen == 1 && rel[0] == '.')) {
            *is_root = true;
            out->dir_clus = root_clus;
            out->first_clus = root_clus;
            out->size = 0;
            out->attr = kAttrDir;
            return true;
        }
        uint32_t cur = root_clus;
        size_t p = 0;
        DirEntryLoc loc{};
        while (p < rlen) {
            while (p < rlen && rel[p] == '/') ++p;
            if (p >= rlen) break;
            size_t start = p;
            while (p < rlen && rel[p] != '/') ++p;
            if (!dir_lookup(cur, rel + start, p - start, &loc)) return false;
            if (p < rlen) {
                if ((loc.attr & kAttrDir) == 0) return false;
                cur = (loc.first_clus >= 2u) ? loc.first_clus : root_clus;
            }
        }
        *out = loc;
        return true;
    }

    bool resolve_parent(const char* rel, size_t rlen, uint32_t* parent_clus,
                        const char** leaf, size_t* leaf_len) {
        while (rlen > 0 && rel[0] == '/') { ++rel; --rlen; }
        while (rlen > 0 && rel[rlen - 1] == '/') --rlen;
        if (rlen == 0) return false;
        size_t last_slash = rlen;
        for (size_t i = 0; i < rlen; ++i) if (rel[i] == '/') last_slash = i;
        if (last_slash == rlen) {
            *parent_clus = root_clus;
            *leaf = rel;
            *leaf_len = rlen;
            return true;
        }
        DirEntryLoc ploc{};
        bool is_root = false;
        if (!resolve_path(rel, last_slash, &ploc, &is_root)) return false;
        if (!is_root && (ploc.attr & kAttrDir) == 0) return false;
        *parent_clus = is_root ? root_clus : ((ploc.first_clus >= 2u) ? ploc.first_clus : root_clus);
        *leaf = rel + last_slash + 1;
        *leaf_len = rlen - last_slash - 1;
        return *leaf_len > 0;
    }

    // Write a directory entry at index `idx` within `dir_clus`'s cluster chain.
    bool dir_write_at(uint32_t dir_clus, uint32_t idx, const uint8_t entry[32],
                      uint32_t* out_sec = nullptr, uint32_t* out_off = nullptr) {
        const uint32_t epc = clus_size / 32u;
        const uint32_t clus_idx = idx / epc;
        const uint32_t in_clus = idx % epc;
        uint32_t c = dir_clus;
        for (uint32_t k = 0; k < clus_idx; ++k) {
            uint32_t next = fat_get(c);
            if (next >= kFatEoc || next < 2u) {
                next = alloc_cluster();
                if (next == 0) return false;
                fat_set(c, next);
            }
            c = next;
        }
        const uint32_t sec = clus_to_sec(c) + (in_clus * 32u) / 512u;
        const uint32_t off = (in_clus * 32u) % 512u;
        size_t slot = 0;
        uint8_t* p = sec_get(sec, &slot);
        if (!p) return false;
        for (size_t i = 0; i < 32; ++i) p[off + i] = entry[i];
        cache_dirty[slot] = true;
        if (out_sec) *out_sec = sec;
        if (out_off) *out_off = off;
        return true;
    }

    // Create a new file or directory entry (with VFAT LFN entries if needed).
    bool dir_add_entry(uint32_t dir_clus, const char* name, size_t nlen,
                       uint8_t attr, uint32_t first_clus, uint32_t size, DirEntryLoc* out) {
        if (nlen == 0 || nlen > 255) return false;
        uint8_t sname[11];
        bool exact = make_short_name(name, nlen, 0, sname);
        if (!exact) {
            for (uint32_t u = 1; u <= 99; ++u) {
                make_short_name(name, nlen, u, sname);
                char tmp[16];
                size_t tl = 0;
                format_short_name(sname, tmp, &tl);
                DirEntryLoc dummy{};
                if (!dir_lookup(dir_clus, tmp, tl, &dummy)) break;
            }
        }
        const uint32_t lfn_cnt = exact ? 0u : static_cast<uint32_t>((nlen + 12u) / 13u);
        const uint32_t need = lfn_cnt + 1u;

        // Find `need` contiguous free slots in dir_clus chain.
        uint32_t run_start = 0, run_len = 0, idx = 0;
        uint32_t c = dir_clus, guard = 0;
        bool found = false;
        while (c >= 2u && c < max_clus && guard++ < 4096u && !found) {
            const uint32_t base = clus_to_sec(c);
            for (uint32_t s = 0; s < sec_per_clus && !found; ++s) {
                uint8_t sec[512];
                if (!sec_read(base + s, sec)) return false;
                for (uint32_t off = 0; off < 512 && !found; off += 32, ++idx) {
                    const uint8_t b0 = sec[off];
                    if (b0 == 0x00u || b0 == 0xE5u) {
                        if (run_len == 0) run_start = idx;
                        ++run_len;
                        if (run_len >= need) { found = true; break; }
                    } else {
                        run_len = 0;
                    }
                }
            }
            if (found) break;
            const uint32_t next = fat_get(c);
            if (next >= kFatEoc || next < 2u) {
                if (run_len == 0) run_start = idx;
                found = true; // dir_write_at will extend cluster chain
                break;
            }
            c = next;
        }
        if (!found) return false;

        const uint8_t cksum = lfn_checksum(sname);
        static constexpr uint8_t kOffs[13] = {1,3,5,7,9, 14,16,18,20,22,24, 28,30};
        for (uint32_t k = 0; k < lfn_cnt; ++k) {
            const uint32_t seq = lfn_cnt - k;
            uint8_t le[32]{};
            le[0] = static_cast<uint8_t>(seq | ((k == 0) ? 0x40u : 0u));
            le[11] = kAttrLfn;
            le[13] = cksum;
            const size_t base_ch = static_cast<size_t>(seq - 1u) * 13u;
            for (size_t j = 0; j < 13; ++j) {
                uint16_t ch = 0xFFFFu;
                if (base_ch + j < nlen) ch = static_cast<uint8_t>(name[base_ch + j]);
                else if (base_ch + j == nlen) ch = 0x0000u;
                wr_le16(le + kOffs[j], ch);
            }
            if (!dir_write_at(dir_clus, run_start + k, le)) return false;
        }

        uint8_t se[32]{};
        for (int i = 0; i < 11; ++i) se[i] = sname[i];
        se[11] = attr;
        wr_le16(se + 20, static_cast<uint16_t>((first_clus >> 16) & 0xFFFFu));
        wr_le16(se + 26, static_cast<uint16_t>(first_clus & 0xFFFFu));
        wr_le32(se + 28, size);
        uint32_t esec = 0, eoff = 0;
        if (!dir_write_at(dir_clus, run_start + lfn_cnt, se, &esec, &eoff)) return false;

        out->dir_clus      = dir_clus;
        out->entry_sec     = esec;
        out->entry_off     = eoff;
        out->first_clus    = first_clus;
        out->size          = size;
        out->attr          = attr;
        out->lfn_start_idx = run_start;
        out->short_idx     = run_start + lfn_cnt;
        return true;
    }

    bool dir_mark_deleted(const DirEntryLoc& loc) {
        uint8_t del[32]{};
        del[0] = 0xE5u;
        for (uint32_t idx = loc.lfn_start_idx; idx <= loc.short_idx; ++idx) {
            if (!dir_write_at(loc.dir_clus, idx, del)) return false;
        }
        return true;
    }

    bool dir_is_empty(uint32_t dir_clus) {
        uint32_t c = dir_clus, guard = 0;
        while (c >= 2u && c < max_clus && guard++ < 4096u) {
            const uint32_t base = clus_to_sec(c);
            for (uint32_t s = 0; s < sec_per_clus; ++s) {
                uint8_t sec[512];
                if (!sec_read(base + s, sec)) return false;
                for (uint32_t off = 0; off < 512; off += 32) {
                    const uint8_t* e = sec + off;
                    if (e[0] == 0x00u) return true;
                    if (e[0] == 0xE5u || e[11] == kAttrLfn || (e[11] & kAttrVolumeId)) continue;
                    char sn[16];
                    size_t sl = 0;
                    format_short_name(e, sn, &sl);
                    if (!is_dot_or_dotdot(sn, sl)) return false;
                }
            }
            const uint32_t next = fat_get(c);
            if (next >= kFatEoc || next < 2u) break;
            c = next;
        }
        return true;
    }

    size_t list_dir(uint32_t dir_clus, char* out, size_t cap) {
        char lfn_buf[260]{};
        bool lfn_active = false;
        uint8_t lfn_cksum = 0;
        size_t pos = 0;
        uint32_t c = dir_clus, guard = 0;
        while (c >= 2u && c < max_clus && guard++ < 4096u) {
            const uint32_t base = clus_to_sec(c);
            for (uint32_t s = 0; s < sec_per_clus; ++s) {
                uint8_t sec[512];
                if (!sec_read(base + s, sec)) return pos;
                for (uint32_t off = 0; off < 512; off += 32) {
                    const uint8_t* e = sec + off;
                    if (e[0] == 0x00u) return pos;
                    if (e[0] == 0xE5u) { lfn_active = false; continue; }
                    if (e[11] == kAttrLfn) {
                        const uint8_t seq = e[0] & 0x1Fu;
                        if (e[0] & 0x40u) {
                            for (size_t k = 0; k < sizeof(lfn_buf); ++k) lfn_buf[k] = 0;
                            lfn_active = (seq >= 1 && seq <= 20);
                            lfn_cksum = e[13];
                        }
                        if (lfn_active && seq >= 1 && seq <= 20 && e[13] == lfn_cksum) {
                            const size_t bp = static_cast<size_t>(seq - 1u) * 13u;
                            static constexpr uint8_t kOffs[13] = {1,3,5,7,9, 14,16,18,20,22,24, 28,30};
                            for (size_t k = 0; k < 13; ++k) {
                                const uint16_t ch = rd_le16(e + kOffs[k]);
                                if (ch == 0x0000u || ch == 0xFFFFu) {
                                    if (bp + k < sizeof(lfn_buf)) lfn_buf[bp + k] = '\0';
                                    break;
                                }
                                if (bp + k < sizeof(lfn_buf) - 1) {
                                    lfn_buf[bp + k] = (ch < 128u) ? static_cast<char>(ch) : '?';
                                }
                            }
                        }
                        continue;
                    }
                    if (e[11] & kAttrVolumeId) { lfn_active = false; continue; }
                    char sname[16];
                    size_t slen = 0;
                    format_short_name(e, sname, &slen);
                    const char* disp = sname;
                    size_t dlen = slen;
                    if (lfn_active && lfn_checksum(e) == lfn_cksum) {
                        disp = lfn_buf;
                        dlen = usr::cstr_len(lfn_buf);
                    }
                    lfn_active = false;
                    if (is_dot_or_dotdot(disp, dlen)) continue;
                    if (pos > 0 && pos + 1 < cap) out[pos++] = ' ';
                    for (size_t k = 0; k < dlen && pos + 2 < cap; ++k) out[pos++] = disp[k];
                    if ((e[11] & kAttrDir) && pos + 1 < cap) out[pos++] = '/';
                }
            }
            const uint32_t next = fat_get(c);
            if (next >= kFatEoc || next < 2u) break;
            c = next;
        }
        return pos;
    }

    bool update_entry(const DirEntryLoc& loc, uint16_t fat_date = 0, uint16_t fat_time = 0) {
        size_t slot = 0;
        uint8_t* p = sec_get(loc.entry_sec, &slot);
        if (!p) return false;
        uint8_t* e = p + loc.entry_off;
        if (fat_date != 0) {
            if (rd_le16(e + 16) == 0) {
                wr_le16(e + 14, fat_time); // DIR_CrtTime
                wr_le16(e + 16, fat_date); // DIR_CrtDate
            }
            wr_le16(e + 18, fat_date); // DIR_LstAccDate
            wr_le16(e + 22, fat_time); // DIR_WrtTime
            wr_le16(e + 24, fat_date); // DIR_WrtDate
        }
        wr_le16(e + 20, static_cast<uint16_t>((loc.first_clus >> 16) & 0xFFFFu));
        wr_le16(e + 26, static_cast<uint16_t>(loc.first_clus & 0xFFFFu));
        wr_le32(e + 28, loc.size);
        cache_dirty[slot] = true;
        return true;
    }
};

void read_rtc_fat_datetime(abi::IoRing& ring, uint16_t* out_date, uint16_t* out_time) {
    *out_date = 0; *out_time = 0;
    const int32_t fd = usr::p9_open(ring, "/proc/rtc", abi::kOpenRead);
    if (fd < 0) return;
    char buf[32]{};
    const int32_t n = usr::p9_read(ring, fd, buf, sizeof(buf) - 1);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 206));
    if (n <= 0) return;
    uint64_t secs = 0;
    for (int32_t i = 0; i < n && buf[i] >= '0' && buf[i] <= '9'; ++i) {
        secs = secs * 10ULL + static_cast<uint64_t>(buf[i] - '0');
    }
    if (secs < 315532800ULL) return; // < 1980-01-01
    uint32_t tod = 0;
    const uint64_t days = abi::divmod_u64_u32(secs, 86400u, &tod);
    const uint32_t hh = tod / 3600u;
    const uint32_t mm = (tod % 3600u) / 60u;
    const uint32_t ss = tod % 60u;
    // Civil from days (Howard Hinnant, 32-bit unsigned safe for 1980..2107)
    const uint32_t z = static_cast<uint32_t>(days) + 719468u;
    const uint32_t era = z / 146097u;
    const uint32_t doe = z - era * 146097u;
    const uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    uint32_t y = yoe + era * 400u;
    const uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint32_t mp = (5u * doy + 2u) / 153u;
    const uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
    const uint32_t m = mp + (mp < 10u ? 3u : static_cast<uint32_t>(-9));
    if (m <= 2u) ++y;
    if (y >= 1980u && y <= 2107u) {
        *out_date = static_cast<uint16_t>((((y - 1980u) & 0x7Fu) << 9) |
                                          ((m & 0x0Fu) << 5) | (d & 0x1Fu));
        *out_time = static_cast<uint16_t>(((hh & 0x1Fu) << 11) | ((mm & 0x3Fu) << 5) | ((ss >> 1) & 0x1Fu));
    }
}

struct OpenFid {
    bool used;
    bool writable;
    bool is_root;
    DirEntryLoc loc;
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

    const int32_t shm_id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 16384, 0, 100));
    char* shm_buf = reinterpret_cast<char*>(fat_shm_va());
    if (shm_id > 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(shm_id),
                                           fat_shm_va(), 16384, 0, 101));
    }

    static Fat32Fs fs{};
    fs.ring = &ring;
    fs.shm_id = static_cast<uint32_t>(shm_id);
    fs.shm_buf = shm_buf;

    // Probe partition nodes /dev/blk0p3, p1, p4, p2, then raw /dev/blk0 for a FAT32 BPB.
    static constexpr const char* kCandidates[5] = {
        "/dev/blk0p3", "/dev/blk0p1", "/dev/blk0p4", "/dev/blk0p2", "/dev/blk0"
    };
    for (size_t i = 0; i < 5 && !fs.mounted; ++i) {
        const int32_t fd = usr::p9_open(ring, kCandidates[i], abi::kOpenRead | abi::kOpenWrite);
        if (fd < 0) continue;
        if (!fs.probe_and_mount(fd)) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 102));
        }
    }

    static constexpr char kFatRoot[] = "/fat";
    // op_flags=3: prefix mount + batched linked IPC chains
    const int32_t ep_root = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kFatRoot),
                                                               sizeof(kFatRoot) - 1, 3, 103));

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

        if (!fs.mounted) {
            reply_status = abi::kErrNoEnt;
        } else if (ch && ch->err < 0) {
            if (op == static_cast<uint32_t>(abi::OpCode::kClose) && use_last_fid &&
                ch->fid > 0 && ch->fid <= kMaxFids) {
                g_fids[ch->fid - 1].used = false;
                ch->fid = 0;
            }
            reply_status = ch->err;
        } else if (op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
            const char* rel = msg.data;
            const size_t rlen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            if (rlen == 4 && rel[0] == '.' && rel[1] == 'c' && rel[2] == 't' && rel[3] == 'l') {
                reply_status = static_cast<int32_t>(kCtlFid);
            } else {
                DirEntryLoc loc{};
                bool is_root = false;
                bool found = fs.resolve_path(rel, rlen, &loc, &is_root);
                if (!found && (msg.file_offset & abi::kOpenCreate) != 0) {
                    uint32_t pclus = 0;
                    const char* leaf = nullptr;
                    size_t llen = 0;
                    if (fs.resolve_parent(rel, rlen, &pclus, &leaf, &llen) && !is_dot_or_dotdot(leaf, llen)) {
                        found = fs.dir_add_entry(pclus, leaf, llen, kAttrArchive, 0u, 0u, &loc);
                    }
                }
                if (!found) {
                    reply_status = abi::kErrNoEnt;
                } else if ((msg.file_offset & abi::kOpenWrite) != 0 &&
                           !is_root && (loc.attr & kAttrReadOnly) != 0) {
                    reply_status = abi::kErrPerm;
                } else {
                    if (!is_root && (loc.attr & kAttrDir) == 0 &&
                        (msg.file_offset & abi::kOpenWrite) != 0 &&
                        (msg.file_offset & abi::kOpenTrunc) != 0) {
                        if (loc.first_clus >= 2u) fs.free_chain(loc.first_clus);
                        loc.first_clus = 0;
                        loc.size = 0;
                        uint16_t fdate = 0, ftime = 0;
                        read_rtc_fat_datetime(ring, &fdate, &ftime);
                        fs.update_entry(loc, fdate, ftime);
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
                        g_fids[slot].is_root = is_root;
                        g_fids[slot].loc = loc;
                        reply_status = slot + 1;
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            const uint32_t fid = msg.fid;
            if (fid == kCtlFid) {
                char* dst = (msg.shm_id != 0) ? map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len) : nullptr;
                if (dst && msg.len >= 3) {
                    dst[msg.shm_offset + 0] = 'o';
                    dst[msg.shm_offset + 1] = 'k';
                    dst[msg.shm_offset + 2] = '\n';
                    if (msg.len > 3) dst[msg.shm_offset + 3] = '\0';
                    reply_status = 3;
                } else {
                    reply_status = abi::kErrInval;
                }
            } else if (fid == 0 || fid > kMaxFids || !g_fids[fid - 1].used) {
                reply_status = abi::kErrBadFd;
            } else {
                char* dst = (msg.shm_id != 0) ? map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len) : nullptr;
                if (!dst) {
                    reply_status = abi::kErrInval;
                } else {
                    const OpenFid& f = g_fids[fid - 1];
                    if (f.is_root || (f.loc.attr & kAttrDir) != 0) {
                        char lbuf[512]{};
                        const uint32_t dclus = f.is_root ? fs.root_clus
                                                         : ((f.loc.first_clus >= 2u) ? f.loc.first_clus : fs.root_clus);
                        const size_t lpos = fs.list_dir(dclus, lbuf, sizeof(lbuf));
                        const size_t n = (lpos < msg.len) ? lpos : msg.len;
                        if (dst) {
                            for (size_t i = 0; i < n; ++i) dst[msg.shm_offset + i] = lbuf[i];
                            if (n < msg.len) dst[msg.shm_offset + n] = '\0';
                        }
                        reply_status = static_cast<int32_t>(n);
                    } else {
                        const uint32_t foff = msg.file_offset;
                        size_t to_read = (foff < f.loc.size) ? (f.loc.size - foff) : 0u;
                        if (to_read > msg.len) to_read = msg.len;
                        size_t copied = 0;
                        uint32_t cur_clus = f.loc.first_clus;
                        uint32_t skip_clus = foff / fs.clus_size;
                        uint32_t in_clus = foff % fs.clus_size;
                        while (skip_clus > 0 && cur_clus >= 2u && cur_clus < fs.max_clus) {
                            cur_clus = fs.fat_get(cur_clus);
                            --skip_clus;
                        }
                        while (copied < to_read && cur_clus >= 2u && cur_clus < fs.max_clus) {
                            const uint32_t sec_idx = in_clus / 512u;
                            const uint32_t sec_off = in_clus % 512u;
                            size_t chunk = 512u - sec_off;
                            if (chunk > to_read - copied) chunk = to_read - copied;
                            const uint8_t* sp = fs.sec_get(fs.clus_to_sec(cur_clus) + sec_idx);
                            if (sp && dst) {
                                for (size_t i = 0; i < chunk; ++i) {
                                    dst[msg.shm_offset + copied + i] = static_cast<char>(sp[sec_off + i]);
                                }
                            }
                            copied += chunk;
                            in_clus += static_cast<uint32_t>(chunk);
                            if (in_clus >= fs.clus_size) {
                                in_clus = 0;
                                cur_clus = fs.fat_get(cur_clus);
                            }
                        }
                        if (dst && copied < msg.len) dst[msg.shm_offset + copied] = '\0';
                        reply_status = static_cast<int32_t>(copied);
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
            const uint32_t fid = msg.fid;
            if (fid == kCtlFid) {
                const char* src = msg.data;
                size_t clen = msg.len;
                if (msg.shm_id != 0) {
                    const char* cbuf = map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len);
                    if (!cbuf) { reply_status = abi::kErrInval; goto send_reply; }
                    src = cbuf + msg.shm_offset;
                } else if (clen > sizeof(msg.data)) {
                    clen = sizeof(msg.data);
                }
                if (clen >= 4 && src[0] == 's' && src[1] == 'y' && src[2] == 'n' && src[3] == 'c') {
                    fs.fsync_all();
                    reply_status = static_cast<int32_t>(clen);
                } else {
                    reply_status = abi::kErrInval;
                }
            } else if (fid == 0 || fid > kMaxFids || !g_fids[fid - 1].used) {
                reply_status = abi::kErrBadFd;
            } else if (!g_fids[fid - 1].writable || g_fids[fid - 1].is_root ||
                       (g_fids[fid - 1].loc.attr & kAttrDir) != 0) {
                reply_status = abi::kErrPerm;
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
                OpenFid& f = g_fids[fid - 1];
                const uint32_t foff = msg.file_offset;
                if (wlen > 0 && f.loc.first_clus < 2u) {
                    f.loc.first_clus = fs.alloc_cluster();
                    if (f.loc.first_clus < 2u) { reply_status = abi::kErrNoMem; goto send_reply; }
                }
                uint32_t cur_clus = f.loc.first_clus;
                uint32_t need_clus = foff / fs.clus_size;
                uint32_t in_clus = foff % fs.clus_size;
                while (need_clus > 0 && cur_clus >= 2u && cur_clus < fs.max_clus) {
                    uint32_t next = fs.fat_get(cur_clus);
                    if (next >= kFatEoc || next < 2u) {
                        next = fs.alloc_cluster();
                        if (next == 0) { reply_status = abi::kErrNoMem; goto send_reply; }
                        fs.fat_set(cur_clus, next);
                    }
                    cur_clus = next;
                    --need_clus;
                }
                size_t written = 0;
                while (written < wlen && cur_clus >= 2u && cur_clus < fs.max_clus) {
                    const uint32_t sec_idx = in_clus / 512u;
                    const uint32_t sec_off = in_clus % 512u;
                    size_t chunk = 512u - sec_off;
                    if (chunk > wlen - written) chunk = wlen - written;
                    size_t slot = 0;
                    uint8_t* sp = fs.sec_get(fs.clus_to_sec(cur_clus) + sec_idx, &slot);
                    if (!sp) { reply_status = abi::kErrInval; break; }
                    for (size_t i = 0; i < chunk; ++i) sp[sec_off + i] = static_cast<uint8_t>(src[written + i]);
                    fs.cache_dirty[slot] = true;
                    written += chunk;
                    in_clus += static_cast<uint32_t>(chunk);
                    if (in_clus >= fs.clus_size && written < wlen) {
                        in_clus = 0;
                        uint32_t next = fs.fat_get(cur_clus);
                        if (next >= kFatEoc || next < 2u) {
                            next = fs.alloc_cluster();
                            if (next == 0) { reply_status = abi::kErrNoMem; break; }
                            fs.fat_set(cur_clus, next);
                        }
                        cur_clus = next;
                    }
                }
                if (foff + static_cast<uint32_t>(written) > f.loc.size) {
                    f.loc.size = foff + static_cast<uint32_t>(written);
                }
                uint16_t fdate = 0, ftime = 0;
                read_rtc_fat_datetime(ring, &fdate, &ftime);
                fs.update_entry(f.loc, fdate, ftime);
                if (reply_status == abi::kErrOk) reply_status = static_cast<int32_t>(written);
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kClose)) {
            const uint32_t fid = msg.fid;
            if (fid > 0 && fid <= kMaxFids) g_fids[fid - 1].used = false;
            if (use_last_fid && ch) ch->fid = 0;
        } else if (op == static_cast<uint32_t>(abi::OpCode::kMkdir)) {
            const size_t mlen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            uint32_t pclus = 0;
            const char* leaf = nullptr;
            size_t llen = 0;
            DirEntryLoc existing{};
            if (!fs.resolve_parent(msg.data, mlen, &pclus, &leaf, &llen) || is_dot_or_dotdot(leaf, llen)) {
                reply_status = abi::kErrInval;
            } else if (fs.dir_lookup(pclus, leaf, llen, &existing)) {
                reply_status = abi::kErrInval;
            } else {
                const uint32_t nclus = fs.alloc_cluster();
                if (nclus == 0) {
                    reply_status = abi::kErrNoMem;
                } else {
                    uint8_t dot[32]{}, dotdot[32]{};
                    for (int i = 0; i < 11; ++i) { dot[i] = ' '; dotdot[i] = ' '; }
                    dot[0] = '.'; dot[11] = kAttrDir;
                    wr_le16(dot + 20, static_cast<uint16_t>((nclus >> 16) & 0xFFFFu));
                    wr_le16(dot + 26, static_cast<uint16_t>(nclus & 0xFFFFu));
                    dotdot[0] = '.'; dotdot[1] = '.'; dotdot[11] = kAttrDir;
                    const uint32_t pp = (pclus == fs.root_clus) ? 0u : pclus;
                    wr_le16(dotdot + 20, static_cast<uint16_t>((pp >> 16) & 0xFFFFu));
                    wr_le16(dotdot + 26, static_cast<uint16_t>(pp & 0xFFFFu));
                    fs.dir_write_at(nclus, 0, dot);
                    fs.dir_write_at(nclus, 1, dotdot);
                    DirEntryLoc out{};
                    if (!fs.dir_add_entry(pclus, leaf, llen, kAttrDir, nclus, 0u, &out)) {
                        fs.free_chain(nclus);
                        reply_status = abi::kErrNoMem;
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kUnlink)) {
            const size_t ulen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            DirEntryLoc loc{};
            bool is_root = false;
            if (!fs.resolve_path(msg.data, ulen, &loc, &is_root) || is_root) {
                reply_status = abi::kErrNoEnt;
            } else if ((loc.attr & kAttrDir) != 0 && loc.first_clus >= 2u && !fs.dir_is_empty(loc.first_clus)) {
                reply_status = abi::kErrInval;
            } else {
                fs.dir_mark_deleted(loc);
                if (loc.first_clus >= 2u) fs.free_chain(loc.first_clus);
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
                DirEntryLoc sloc{};
                bool sroot = false;
                uint32_t dp = 0;
                const char* dleaf = nullptr;
                size_t dleaf_len = 0;
                if (!fs.resolve_path(src, slen, &sloc, &sroot) || sroot ||
                    !fs.resolve_parent(dst, dlen, &dp, &dleaf, &dleaf_len) || is_dot_or_dotdot(dleaf, dleaf_len)) {
                    reply_status = abi::kErrNoEnt;
                } else {
                    DirEntryLoc old{};
                    if (fs.dir_lookup(dp, dleaf, dleaf_len, &old)) {
                        fs.dir_mark_deleted(old);
                        if (old.first_clus >= 2u) fs.free_chain(old.first_clus);
                    }
                    DirEntryLoc nloc{};
                    if (!fs.dir_add_entry(dp, dleaf, dleaf_len, sloc.attr, sloc.first_clus, sloc.size, &nloc)) {
                        reply_status = abi::kErrNoMem;
                    } else {
                        fs.dir_mark_deleted(sloc);
                    }
                }
            }
        } else if (op == static_cast<uint32_t>(abi::OpCode::kStat)) {
            const size_t stlen = (msg.len < sizeof(msg.data)) ? msg.len : (sizeof(msg.data) - 1u);
            DirEntryLoc loc{};
            bool is_root = false;
            if (!fs.resolve_path(msg.data, stlen, &loc, &is_root)) {
                reply_status = abi::kErrNoEnt;
            } else {
                const uint32_t kind = (is_root || (loc.attr & kAttrDir) != 0) ? 2u : 1u;
                const uint32_t size = (kind == 2u) ? 0u : loc.size;
                abi::StatInfo st{};
                st.inode = loc.first_clus;
                st.kind = kind;
                st.size = size;
                st.blocks = (size + 511u) / 512u;
                if (msg.shm_id != 0) {
                    char* dst = map_client_shm(ring, msg.shm_id, msg.shm_offset, sizeof(st));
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
                                           0, 0, static_cast<uint32_t>(reply_status), 105));
    }
}
