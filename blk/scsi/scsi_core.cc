// Generic SCSI disk command and inquiry/capacity core
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "scsi/scsi.h"

namespace blk::scsi {
namespace {

struct ScsiDiskDev {
    BlkDev   base;
    ScsiHba* hba = nullptr;
    uint8_t  target = 0;
    uint8_t  lun = 0;
    uint32_t block_size = 512u;
    uint64_t sectors = 0;
};

ScsiDiskDev g_scsi_disk{};

bool scsi_exec_retry(ScsiHba* hba, abi::IoRing& ring, uint8_t target, uint8_t lun,
                     const uint8_t* cdb, uint8_t cdb_len, ScsiDir dir, void* buf, uint32_t len) {
    for (int tries = 0; tries < 3; ++tries) {
        uint8_t status = 0xFFu;
        if (hba->exec_cdb(hba, ring, target, lun, cdb, cdb_len, dir, buf, len, &status) &&
            status == kScsiStatusGood) {
            return true;
        }
        if (status == kScsiStatusCheckCondition) {
            // Clear Unit Attention via REQUEST SENSE (18 bytes) and retry
            uint8_t sense_cdb[6] = {kScsiOpRequestSense, 0u, 0u, 0u, 18u, 0u};
            uint8_t sense_buf[18]{};
            uint8_t st2 = 0xFFu;
            (void)hba->exec_cdb(hba, ring, target, lun, sense_cdb, 6u, ScsiDir::kIn, sense_buf, 18u, &st2);
        } else {
            return false;
        }
    }
    return false;
}

bool scsi_read_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, char* out_buf, size_t len) {
    auto* d = reinterpret_cast<ScsiDiskDev*>(self);
    if (!d->hba || !out_buf || len < 512u || (len & 511u) != 0 || (len / 512u) > 0xFFFFu || sector > 0xFFFFFFFFULL) {
        return false;
    }
    const uint16_t cnt = static_cast<uint16_t>(len / 512u);
    if (d->sectors > 0 && (sector >= d->sectors || cnt > d->sectors - sector)) return false;

    const uint32_t lba = static_cast<uint32_t>(sector);
    uint8_t cdb[10] = {
        kScsiOpRead10, 0u,
        static_cast<uint8_t>((lba >> 24) & 0xFFu),
        static_cast<uint8_t>((lba >> 16) & 0xFFu),
        static_cast<uint8_t>((lba >> 8) & 0xFFu),
        static_cast<uint8_t>(lba & 0xFFu),
        0u,
        static_cast<uint8_t>((cnt >> 8) & 0xFFu),
        static_cast<uint8_t>(cnt & 0xFFu),
        0u,
    };
    return scsi_exec_retry(d->hba, ring, d->target, d->lun, cdb, 10u, ScsiDir::kIn, out_buf,
                           static_cast<uint32_t>(cnt) * 512u);
}

bool scsi_write_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, const char* in_buf, size_t len) {
    auto* d = reinterpret_cast<ScsiDiskDev*>(self);
    if (!d->hba || !in_buf || len < 512u || (len & 511u) != 0 || (len / 512u) > 0xFFFFu || sector > 0xFFFFFFFFULL) {
        return false;
    }
    const uint16_t cnt = static_cast<uint16_t>(len / 512u);
    if (d->sectors > 0 && (sector >= d->sectors || cnt > d->sectors - sector)) return false;

    const uint32_t lba = static_cast<uint32_t>(sector);
    uint8_t cdb[10] = {
        kScsiOpWrite10, 0u,
        static_cast<uint8_t>((lba >> 24) & 0xFFu),
        static_cast<uint8_t>((lba >> 16) & 0xFFu),
        static_cast<uint8_t>((lba >> 8) & 0xFFu),
        static_cast<uint8_t>(lba & 0xFFu),
        0u,
        static_cast<uint8_t>((cnt >> 8) & 0xFFu),
        static_cast<uint8_t>(cnt & 0xFFu),
        0u,
    };
    return scsi_exec_retry(d->hba, ring, d->target, d->lun, cdb, 10u, ScsiDir::kOut,
                           const_cast<char*>(in_buf), static_cast<uint32_t>(cnt) * 512u);
}

bool scsi_exec_sg_retry(ScsiHba* hba, abi::IoRing& ring, uint8_t target, uint8_t lun,
                        const uint8_t* cdb, uint8_t cdb_len, ScsiDir dir,
                        const SgSeg* segs, size_t seg_count) {
    for (int tries = 0; tries < 3; ++tries) {
        uint8_t status = 0xFFu;
        if (hba->exec_cdb_sg(hba, ring, target, lun, cdb, cdb_len, dir, segs, seg_count, &status) &&
            status == kScsiStatusGood) {
            return true;
        }
        if (status == kScsiStatusCheckCondition) {
            // Clear Unit Attention via REQUEST SENSE (18 bytes) and retry
            uint8_t sense_cdb[6] = {kScsiOpRequestSense, 0u, 0u, 0u, 18u, 0u};
            uint8_t sense_buf[18]{};
            uint8_t st2 = 0xFFu;
            (void)hba->exec_cdb(hba, ring, target, lun, sense_cdb, 6u, ScsiDir::kIn, sense_buf, 18u, &st2);
        } else {
            return false;
        }
    }
    return false;
}

bool scsi_io_direct_sg(BlkDev* self, abi::IoRing& ring, bool is_write, uint64_t sector,
                       const SgSeg* segs, size_t seg_count) {
    auto* d = reinterpret_cast<ScsiDiskDev*>(self);
    if (!d->hba || !d->hba->exec_cdb_sg || !segs || seg_count == 0u || seg_count > 16u ||
        sector > 0xFFFFFFFFULL) {
        return false;
    }

    const uint32_t max_bytes =
        (d->hba->max_dma_bytes > 0u && d->hba->max_dma_bytes <= 65536u) ? d->hba->max_dma_bytes : 65536u;
    uint32_t total_bytes = 0u;
    for (size_t i = 0; i < seg_count; ++i) {
        if (segs[i].phys_addr == 0u || segs[i].byte_len == 0u || segs[i].byte_len > max_bytes - total_bytes) {
            return false;
        }
        total_bytes += segs[i].byte_len;
    }
    if (total_bytes < 512u || (total_bytes & 511u) != 0u) return false;
    const uint16_t cnt = static_cast<uint16_t>(total_bytes >> 9);
    if (cnt == 0u || cnt > 128u) return false;
    if (d->sectors > 0 && (sector >= d->sectors || cnt > d->sectors - sector)) return false;

    const uint32_t lba = static_cast<uint32_t>(sector);
    uint8_t cdb[10] = {
        is_write ? kScsiOpWrite10 : kScsiOpRead10, 0u,
        static_cast<uint8_t>((lba >> 24) & 0xFFu),
        static_cast<uint8_t>((lba >> 16) & 0xFFu),
        static_cast<uint8_t>((lba >> 8) & 0xFFu),
        static_cast<uint8_t>(lba & 0xFFu),
        0u,
        static_cast<uint8_t>((cnt >> 8) & 0xFFu),
        static_cast<uint8_t>(cnt & 0xFFu),
        0u,
    };
    return scsi_exec_sg_retry(d->hba, ring, d->target, d->lun, cdb, 10u,
                              is_write ? ScsiDir::kOut : ScsiDir::kIn, segs, seg_count);
}

bool scsi_io_direct_batch(BlkDev* self, abi::IoRing& ring, const DirectReq* reqs, size_t count) {
    if (!reqs || count == 0u) return false;
    bool all_ok = true;
    for (size_t i = 0; i < count; ++i) {
        const SgSeg seg{reqs[i].phys_buf, reqs[i].byte_len};
        if (!scsi_io_direct_sg(self, ring, reqs[i].is_write, reqs[i].sector, &seg, 1u)) {
            all_ok = false;
        }
    }
    return all_ok;
}

} // namespace

BlkDev* attach_scsi_disk(ScsiHba* hba, abi::IoRing& ring) {
    if (!hba || !hba->exec_cdb) return nullptr;

    for (uint8_t t = 0; t < hba->max_targets; ++t) {
        if (t == hba->host_id) continue;

        // 1. INQUIRY (36 bytes)
        uint8_t inq_cdb[6] = {kScsiOpInquiry, 0u, 0u, 0u, 36u, 0u};
        uint8_t inq[36]{};
        if (!scsi_exec_retry(hba, ring, t, 0u, inq_cdb, 6u, ScsiDir::kIn, inq, sizeof(inq))) {
            continue;
        }
        // Peripheral Device Type 0x00 = Direct-Access Block Device (disk)
        const uint8_t pdt = inq[0] & 0x1Fu;
        const uint8_t qual = (inq[0] >> 5) & 0x07u;
        if (qual != 0u || pdt != 0x00u) continue;

        // 2. TEST UNIT READY (clears initial Unit Attention)
        uint8_t tur_cdb[6] = {kScsiOpTestUnitReady, 0u, 0u, 0u, 0u, 0u};
        (void)scsi_exec_retry(hba, ring, t, 0u, tur_cdb, 6u, ScsiDir::kNone, nullptr, 0u);

        // 3. READ CAPACITY(10) (8 bytes: big-endian last_lba, block_len)
        uint8_t cap_cdb[10] = {kScsiOpReadCapacity10, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        uint8_t cap[8]{};
        uint64_t sectors = 0;
        uint32_t bsz = 512u;
        if (scsi_exec_retry(hba, ring, t, 0u, cap_cdb, 10u, ScsiDir::kIn, cap, sizeof(cap))) {
            const uint32_t last_lba = (static_cast<uint32_t>(cap[0]) << 24) |
                                      (static_cast<uint32_t>(cap[1]) << 16) |
                                      (static_cast<uint32_t>(cap[2]) << 8) |
                                      static_cast<uint32_t>(cap[3]);
            bsz = (static_cast<uint32_t>(cap[4]) << 24) |
                  (static_cast<uint32_t>(cap[5]) << 16) |
                  (static_cast<uint32_t>(cap[6]) << 8) |
                  static_cast<uint32_t>(cap[7]);
            if (bsz == 0u) bsz = 512u;
            sectors = static_cast<uint64_t>(last_lba) + 1ULL;
        }

        ScsiDiskDev& d = g_scsi_disk;
        d = ScsiDiskDev{};
        d.hba               = hba;
        d.target            = t;
        d.lun               = 0u;
        d.block_size        = bsz;
        d.sectors           = sectors;
        d.base.name          = hba->name;
        d.base.max_dma_bytes = hba->max_dma_bytes;
        d.base.read_sector   = scsi_read_sector;
        d.base.write_sector  = scsi_write_sector;
        if (hba->exec_cdb_sg != nullptr) {
            d.base.io_direct_sg    = scsi_io_direct_sg;
            d.base.io_direct_batch = scsi_io_direct_batch;
        }
        return &d.base;
    }
    return nullptr;
}

} // namespace blk::scsi
