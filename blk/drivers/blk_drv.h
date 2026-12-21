// Block device driver interface and probe declarations
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/endian.h"
#include "abi/pci.h"
#include "abi/platform.h"
#include "common/mem.h"
#include "common/pci_client.h"
#include "common/ring_client.h"
#include "common/vec.h"

namespace blk {

struct DirectReq {
    bool     is_write;
    uint64_t sector;
    uint64_t phys_buf;
    uint32_t byte_len;
    uint32_t req_id;
};

struct SgSeg {
    uint64_t phys_addr;
    uint32_t byte_len;
};

// Interrupt of a controller; one that is not delivered is found out, and the waits go on without it.
struct IrqLine {
    uint32_t id = 0;
    uint32_t wakeups = 0;
    uint32_t missed = 0; // requests in a row that ended without their interrupt

    void claim(abi::IoRing& ring, uint32_t irq) {
        if (irq && usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, irq, 0, 0, 0, 0)) == 0) id = irq;
    }
    bool usable() const { return id != 0 && missed < 4u; }
};

constexpr uint32_t kNoPci = ~0u;

struct BlkDev {
    const char* name = nullptr;
    IrqLine irq;
    uint32_t pci_bdf = kNoPci; // pci_encode_bdf() of the controller
    uint32_t ahci_port = 0; // bit for this socket, zero for non-AHCI devices
    uint32_t usb_id = 0;  // device of the USB service, which can be unplugged
    uint32_t sector_size = 512u;    // native logical sector size (512, 2048, or 4096 bytes)
    uint32_t max_dma_bytes = 4096u;
    uint32_t max_copy_bytes = 512u; // largest read_sector/write_sector, a multiple of sector_size
    uint64_t sectors = 0;           // logical sectors, zero if unknown
    bool     dma32 = false;         // io_direct_* takes addresses below 4 GiB only

    bool (*read_sector)(BlkDev* self, abi::IoRing& ring, uint64_t sector, char* out_buf, size_t len) = nullptr;
    // A null write operation means read only, including for cached access.
    bool (*write_sector)(BlkDev* self, abi::IoRing& ring, uint64_t sector, const char* in_buf, size_t len) = nullptr;
    bool (*io_direct_batch)(BlkDev* self, abi::IoRing& ring, const DirectReq* reqs, size_t count) = nullptr;
    bool (*io_direct_sg)(BlkDev* self, abi::IoRing& ring, bool is_write, uint64_t sector, const SgSeg* segs, size_t seg_count) = nullptr;
    // Optional: the drive writes its own cache to the medium.
    bool (*sync)(BlkDev* self, abi::IoRing& ring) = nullptr;
    // Optional: discard (TRIM/UNMAP/Deallocate) `count` logical sectors starting at `sector`.
    bool (*discard)(BlkDev* self, abi::IoRing& ring, uint64_t sector, uint64_t count) = nullptr;
    // Optional: MMC-3 optical disc control ("info", "toc", "prepare [tao|sao]", "finalize", "blank [fast|full]", "eject", "load").
    bool (*optical_cmd)(BlkDev* self, abi::IoRing& ring, const char* cmd, size_t len,
                        char* out, size_t out_cap, size_t* out_len) = nullptr;
    // Optional: read `sectors` raw 2352-byte CD-DA audio frames starting at `lba` via SCSI READ CD (0xBE).
    bool (*read_cdda)(BlkDev* self, abi::IoRing& ring, uint32_t lba, void* out_buf, uint32_t sectors) = nullptr;
    // Check for removal before serving even a cached read.
    bool (*media_changed)(BlkDev* self) = nullptr;
    // A removable slot outlives its disk. When offline, initialize fresh
    // media before returning true. When online, false retires this disk.
    bool (*media_ready)(BlkDev* self, abi::IoRing& ring, bool online) = nullptr;
    // Stops the controller and frees the instance with its memory. Without it the disk stays attached.
    void (*release)(BlkDev* self, abi::IoRing& ring) = nullptr;
};

constexpr uint64_t kDma32 = uint64_t{1} << 32; // limit for devices with 32-bit addresses

// Contiguous and cleared memory for a device, at an address that the kernel chooses.
struct DmaMem {
    uintptr_t va = 0;
    uint64_t  pa = 0;
    uint32_t  bytes = 0;

    bool alloc(abi::IoRing& ring, uint32_t n, uint64_t limit = 0) {
        uint64_t at = 0;
        abi::Sqe q = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, 0, n, 0, 101);
        q.aux[0] = reinterpret_cast<uintptr_t>(&pa);
        q.aux[1] = reinterpret_cast<uintptr_t>(&at);
        q.aux[2] = limit;
        if (usr::ring_call(ring, q) != 0 || !pa) return false;
        va = static_cast<uintptr_t>(at);
        bytes = n;
        return true;
    }
    // Only once the device has stopped
    void free(abi::IoRing& ring) {
        if (bytes) usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, va, bytes, 0, 101));
        *this = DmaMem{};
    }
};

inline void blk_mb() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

// Limit of one request: a drive may take 10 to 15 s to spin up, and the clients of a server wait 30 s in all.
constexpr uint32_t kIoTimeoutMs = 20000;

// Time limit that starts with the first look; counts a millisecond per look should the clock not answer.
class Deadline {
public:
    Deadline(abi::IoRing& ring, uint32_t ms) : ring_(ring), limit_(ms * 1000ULL) {}
    bool passed() {
        const uint64_t at = usr::clock_us(ring_);
        now_ = at ? at : now_ + 1000u;
        if (!start_) start_ = now_;
        return used_us() >= limit_;
    }
    uint64_t used_us() const { return now_ - start_; }

private:
    abi::IoRing& ring_;
    uint64_t limit_, start_ = 0, now_ = 0;
};

// Waits until done() is true, at most ms by the clock. ack() clears the interrupt at the device: before a look, so that
// what completes later raises a new one, and once at the end.
template <class Done, class Ack>
bool wait_done(abi::IoRing& ring, IrqLine* irq, uint32_t ms, Done done, Ack ack) {
    for (uint32_t i = 0; i < 64u; ++i) {
        if (!done()) continue;
        ack();
        return true;
    }
    const abi::Sqe yield = usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 0);
    Deadline limit(ring, ms);
    for (;;) {
        usr::still_working(ring);
        int32_t r = 1;
        if (irq && irq->usable()) {
            const abi::Sqe wait = usr::make_sqe(abi::OpCode::kIrqWait, irq->id, 0, 0, 20u, 0);
            while ((r = usr::ring_call(ring, wait)) == abi::kErrAgain) {} // the repeated call tells what ended the wait
            if (r > 0) ++irq->wakeups, irq->missed = 0;
            if (r < 0) irq->missed = ~0u;
        } else if (limit.used_us() < 2000u) {
            usr::ring_call(ring, yield);
        } else {
            usr::sleep_ms(ring, 1u);
        }
        ack();
        if (done()) {
            if (r == 0) ++irq->missed;
            return true;
        }
        if (limit.passed()) return done();
    }
}
template <class Done>
bool wait_done(abi::IoRing& ring, IrqLine* irq, uint32_t ms, Done done) {
    return wait_done(ring, irq, ms, done, [] {});
}

// Per-driver probe entry points (implemented in blk/drivers/<name>/driver.cc).
BlkDev* probe_sunxi_mmc(abi::IoRing& ring, const abi::PlatformDevInfo& info, uint32_t index);
BlkDev* probe_sdhci_platform(abi::IoRing& ring, const abi::PlatformDevInfo& info);
BlkDev* probe_dw_mmc(abi::IoRing& ring, const abi::PlatformDevInfo& info);
BlkDev* probe_sdhci_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
BlkDev* probe_blk_ipc(abi::IoRing& ring);
BlkDev* probe_virtio_blk_mmio(abi::IoRing& ring, uintptr_t mmio_va, const abi::PciDevInfo& pinfo);
BlkDev* probe_virtio_blk_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
enum class AhciProbe { First, Active, Empty };
bool probe_ahci_ports(abi::IoRing& ring, const abi::PciDevInfo& info, usr::Vec<BlkDev*>& out, AhciProbe mode, uint32_t claimed);
BlkDev* probe_ahci_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
BlkDev* probe_nvme_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
BlkDev* probe_pata_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
BlkDev* probe_floppy_isa(abi::IoRing& ring);

// Disks of the USB service (USB Attached SCSI or Bulk-Only). Waits up to `wait_ms` for the service, false without it.
bool usb_disks_attach(abi::IoRing& ring, uint32_t wait_ms);
bool usb_disks_changed(); // devices came or went since the last usb_disks_find()
// Appends the disks that are new since the last call; with `all` every one that is not in `out` yet.
void usb_disks_find(usr::Vec<BlkDev*>* out, bool all = false);
bool usb_disk_present(const BlkDev* dev);
// Sleeping until then: the word differs from the value of usb_disks_arm() after a change; null without the service.
const uint32_t* usb_disks_event();
uint32_t usb_disks_arm();

namespace sbp2 {
BlkDev* probe_sbp2_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
} // namespace sbp2

// Appends the disks found on all buses, USB disks and others until there are `max`. Controllers are bound to `pid` in
// /dev/pci. A scan is done later: `out` holds the disks in use, which are skipped.
// Returns whether a device was found before reserving empty AHCI controllers.
bool probe_blk_all(abi::IoRing& ring, usr::Vec<BlkDev*>* out, size_t max, uint32_t pid, bool scan = false);

} // namespace blk
