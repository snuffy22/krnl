// IPC proxy block driver delegating I/O to standalone block driver servers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/blk_drv.h"

namespace blk {
namespace {

struct BlkIpcDev {
    BlkDev base;
    int32_t fd = -1;
    uint32_t shm_id = 0;
    uintptr_t shm_va = 0;
};

BlkIpcDev g_blk_ipc{};

uintptr_t blk_ipc_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000150000ULL;
#else
    return 0x10150000U;
#endif
}

bool ipc_read_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, char* out_buf, size_t len) {
    auto* d = reinterpret_cast<BlkIpcDev*>(self);
    if (d->fd < 0 || d->shm_id == 0 || len == 0 || len > 4096) return false;
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(d->fd),
                                0, static_cast<uint32_t>(len), 0, 145);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = d->shm_id;
    rd.offset = 0;
    rd.aux[1] = sector << 9; // 64-bit byte offset
    int32_t r = abi::kErrAgain;
    for (uint32_t tries = 0; r == abi::kErrAgain && tries < 10000u; ++tries) {
        r = usr::ring_call(ring, rd);
        if (r == abi::kErrAgain) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 147));
        }
    }
    if (r < 0) return false;
    const auto* src = reinterpret_cast<const char*>(d->shm_va);
    for (size_t i = 0; i < len; ++i) out_buf[i] = src[i];
    return true;
}

bool ipc_write_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, const char* in_buf, size_t len) {
    auto* d = reinterpret_cast<BlkIpcDev*>(self);
    if (d->fd < 0 || d->shm_id == 0 || len == 0 || len > 4096) return false;
    auto* dst = reinterpret_cast<char*>(d->shm_va);
    for (size_t i = 0; i < len; ++i) dst[i] = in_buf[i];
    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(d->fd),
                                0, static_cast<uint32_t>(len), 0, 146);
    wr.flags = abi::kSqeFlagShm;
    wr.aux[0] = d->shm_id;
    wr.offset = 0;
    wr.aux[1] = sector << 9; // 64-bit byte offset
    int32_t r = abi::kErrAgain;
    for (uint32_t tries = 0; r == abi::kErrAgain && tries < 10000u; ++tries) {
        r = usr::ring_call(ring, wr);
        if (r == abi::kErrAgain) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 148));
        }
    }
    return r >= 0;
}

} // namespace

BlkDev* probe_blk_ipc(abi::IoRing& ring) {
    const int32_t fd = usr::p9_open(ring, "/dev/rawblk0", abi::kOpenRead | abi::kOpenWrite);
    if (fd < 0) return nullptr;
    const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096, 0, 142));
    if (sid <= 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 143));
        return nullptr;
    }
    const uintptr_t va = blk_ipc_shm_va();
    if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(sid), va, 4096, 0, 144)) != 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 143));
        return nullptr;
    }
    auto& d = g_blk_ipc;
    d = BlkIpcDev{};
    d.fd = fd;
    d.shm_id = static_cast<uint32_t>(sid);
    d.shm_va = va;
    d.base.name = "blk-ipc";
    d.base.read_sector = ipc_read_sector;
    d.base.write_sector = ipc_write_sector;
    return &d.base;
}

} // namespace blk
