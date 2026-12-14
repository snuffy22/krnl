// SCSI transport, CDB command, and HBA driver interface
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "drivers/blk_drv.h"

namespace blk::scsi {

enum class ScsiDir : uint8_t {
    kNone = 0,
    kIn   = 1, // Target -> Host (READ, INQUIRY, READ CAPACITY)
    kOut  = 2, // Host -> Target (WRITE)
};

// Standard SCSI status bytes
constexpr uint8_t kScsiStatusGood           = 0x00u;
constexpr uint8_t kScsiStatusCheckCondition = 0x02u;

// Standard SCSI CDB opcodes
constexpr uint8_t kScsiOpTestUnitReady  = 0x00u;
constexpr uint8_t kScsiOpRequestSense   = 0x03u;
constexpr uint8_t kScsiOpInquiry        = 0x12u;
constexpr uint8_t kScsiOpReadCapacity10 = 0x25u;
constexpr uint8_t kScsiOpRead10         = 0x28u;
constexpr uint8_t kScsiOpWrite10        = 0x2Au;

struct ScsiHba {
    const char* name = "scsi-hba";
    uint8_t     max_targets = 8u;
    uint8_t     host_id = 7u;
    uint32_t    max_dma_bytes = 4096u;

    // Execute a single SCSI CDB on (target, lun).
    // Returns true if command completed with SCSI status GOOD (0x00).
    bool (*exec_cdb)(ScsiHba* hba, abi::IoRing& ring, uint8_t target, uint8_t lun,
                     const uint8_t* cdb, uint8_t cdb_len,
                     ScsiDir dir, void* buf, uint32_t buf_len,
                     uint8_t* out_status) = nullptr;

    // Optional zero-copy scatter-gather CDB execution using physical DMA segments.
    bool (*exec_cdb_sg)(ScsiHba* self, abi::IoRing& ring, uint8_t target, uint8_t lun,
                        const uint8_t* cdb, uint8_t cdb_len, ScsiDir dir,
                        const SgSeg* segs, size_t seg_count,
                        uint8_t* scsi_status) = nullptr;
};

// Shared SCSI disk attachment: scans targets 0..max_targets-1 (skipping host_id)
// for a Direct-Access Block Device (type 0x00) and wraps it as a blk::BlkDev*.
BlkDev* attach_scsi_disk(ScsiHba* hba, abi::IoRing& ring);

// SCSI HBA PCI probe entry points (blk/scsi/)
BlkDev* probe_virtio_scsi_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
BlkDev* probe_esp_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
BlkDev* probe_lsi53c8xx_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
BlkDev* probe_aic7xxx_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);

} // namespace blk::scsi
