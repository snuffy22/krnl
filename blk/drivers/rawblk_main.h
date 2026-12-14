// Shared entry template for standalone isolated block driver servers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "drivers/blk_drv.h"

namespace blk {
namespace detail {

inline uintptr_t rawblk_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000090000ULL;
#else
    return 0x10090000U;
#endif
}

inline uint8_t parse_hex2(const char* s) {
    uint8_t v = 0;
    for (int i = 0; i < 2; ++i) {
        const char c = s[i];
        uint8_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint8_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint8_t>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') d = static_cast<uint8_t>(10 + c - 'A');
        v = static_cast<uint8_t>((v << 4) | d);
    }
    return v;
}

inline bool parse_pci_arg(abi::IoRing& ring, uint32_t* bdf_out) {
    const int32_t afd = usr::p9_open(ring, "/proc/args", abi::kOpenRead);
    if (afd < 0) return false;
    char abuf[64]{};
    const int32_t an = usr::p9_read(ring, afd, abuf, sizeof(abuf) - 1);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(afd), 0, 0, 0, 10));
    if (an < 11) return false;
    abuf[an] = '\0';
    for (int32_t i = 0; i + 11 <= an; ++i) {
        if (abuf[i] == 'p' && abuf[i + 1] == 'c' && abuf[i + 2] == 'i' && abuf[i + 3] == '=' &&
            abuf[i + 6] == ':' && abuf[i + 9] == '.') {
            const uint8_t bus  = parse_hex2(abuf + i + 4);
            const uint8_t slot = parse_hex2(abuf + i + 7);
            const uint8_t func = static_cast<uint8_t>(abuf[i + 10] - '0');
            *bdf_out = abi::pci_encode_bdf(bus, slot, func);
            return true;
        }
    }
    return false;
}

} // namespace detail

// Shared standalone isolated block driver server harness.
// Spawned dynamically by devmgr with ONLY kCapServer (no global kCapBlk);
// hardware MMIO/PIO, DMA, and IRQ are authorized solely via per-device PCI ownership.
using PciBlkProbeFn = BlkDev* (*)(abi::IoRing&, const abi::PciDevInfo&);

[[noreturn]] inline void run_rawblk_driver(PciBlkProbeFn probe_fn) {
    abi::IoRing ring;
    usr::ring_init(ring);

    uint32_t bdf = 0;
    if (!detail::parse_pci_arg(ring, &bdf)) {
        usr::queue_exit(ring, 1);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    abi::PciDevInfo pinfo{};
    int32_t mrc = abi::kErrPerm;
    for (int tries = 0; tries < 80; ++tries) {
        abi::Sqe q = usr::make_sqe(abi::OpCode::kDevMap, 0,
                                   reinterpret_cast<uintptr_t>(&pinfo),
                                   sizeof(pinfo), 3, 11);
        q.aux[0] = bdf;
        mrc = usr::ring_call(ring, q);
        if (mrc == 0 && pinfo.present) break;
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 12));
    }
    if (mrc != 0 || !pinfo.present) {
        usr::queue_exit(ring, 2);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    BlkDev* dev = probe_fn(ring, pinfo);
    if (!dev) {
        usr::queue_exit(ring, 3);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    static constexpr char kPath[] = "/dev/rawblk0";
    const int32_t ep = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                          reinterpret_cast<uintptr_t>(kPath),
                                                          sizeof(kPath) - 1, 0, 14));
    if (ep < 0) {
        usr::queue_exit(ring, 4);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    usr::ShmCache shm_cache{};
    shm_cache.init(detail::rawblk_shm_va());
    abi::IpcMsg msg{};
    bool has_reply = false;
    uint32_t reply_req_id = 0;
    uint32_t reply_status = 0;

    for (;;) {
        const int32_t r = usr::ipc_reply_and_recv(ring, static_cast<uint32_t>(ep), &msg,
                                                  has_reply, reply_req_id, reply_status);
        has_reply = false;
        if (r <= 0) continue;

        int32_t rc = abi::kErrInval;
        const bool is_read = (msg.op == static_cast<uint32_t>(abi::OpCode::kRead));
        const bool is_write = (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite));
        if (msg.op == static_cast<uint32_t>(abi::OpCode::kClose)) {
            rc = abi::kErrOk;
        } else if ((is_read || is_write) && msg.shm_id != 0 && msg.len > 0 && msg.len <= 4096 &&
                   (msg.file_offset & 511u) == 0) {
            const uint64_t lba = msg.file_offset >> 9;
            bool done = false;
            if (dev->io_direct_batch) {
                uint64_t shm_pa = 0;
                abi::Sqe pin = usr::make_sqe(abi::OpCode::kDmaAlloc, msg.shm_id, 0, msg.len, 1, 21);
                pin.offset = msg.shm_offset;
                pin.aux[0] = reinterpret_cast<uintptr_t>(&shm_pa);
                if (usr::ring_call(ring, pin) == 0 && shm_pa != 0) {
                    DirectReq req{is_write, lba, shm_pa, msg.len, msg.req_id};
                    blk_mb();
                    done = dev->io_direct_batch(dev, ring, &req, 1);
                    blk_mb();
                }
            }
            if (!done) {
                char* base = shm_cache.map(ring, msg.shm_id);
                if (base) {
                    char* target = base + msg.shm_offset;
                    blk_mb();
                    done = is_write ? dev->write_sector(dev, ring, lba, target, msg.len)
                                    : dev->read_sector(dev, ring, lba, target, msg.len);
                    blk_mb();
                }
            }
            rc = done ? static_cast<int32_t>(msg.len) : abi::kErrInval;
        }
        has_reply = true;
        reply_req_id = msg.req_id;
        reply_status = static_cast<uint32_t>(rc);
    }
}

} // namespace blk
