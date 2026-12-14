// IPC proxy NIC driver delegating packets to standalone NIC driver servers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nic.h"

namespace net {
namespace {

struct EtherIpcDev {
    NicDev base;
    abi::IoRing* ring = nullptr;
    int32_t data_fd = -1;
    uint32_t shm_id = 0;
    uintptr_t shm_va = 0;
};

EtherIpcDev g_ether_ipc{};

uintptr_t ether_ipc_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000260000ULL;
#else
    return 0x10260000U;
#endif
}

uint8_t hex_val(char c) {
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(10 + c - 'a');
    if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(10 + c - 'A');
    return 0;
}

bool parse_mac_str(const char* s, int32_t n, uint8_t out[6]) {
    if (n < 17) return false;
    for (int i = 0; i < 6; ++i) {
        if (i > 0 && s[i * 3 - 1] != ':') return false;
        out[i] = static_cast<uint8_t>((hex_val(s[i * 3]) << 4) | hex_val(s[i * 3 + 1]));
    }
    return true;
}

void ipc_tx_frame(NicDev* self, abi::IoRing& ring, const uint8_t* frame, size_t len) {
    auto* d = reinterpret_cast<EtherIpcDev*>(self);
    if (d->data_fd < 0 || d->shm_id == 0 || len == 0 || len > 1514) return;
    auto* dst = reinterpret_cast<uint8_t*>(d->shm_va);
    for (size_t i = 0; i < len; ++i) dst[i] = frame[i];
    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(d->data_fd),
                                0, static_cast<uint32_t>(len), 0, 140);
    wr.flags = abi::kSqeFlagShm;
    wr.aux[0] = d->shm_id;
    wr.offset = 0;
    usr::ring_call(ring, wr);
}

bool ipc_tx_frame_direct(NicDev* self, abi::IoRing& ring, uint32_t shm_id, uint32_t shm_off, size_t len) {
    auto* d = reinterpret_cast<EtherIpcDev*>(self);
    if (d->data_fd < 0 || shm_id == 0 || len == 0 || len > 1514) return false;
    abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(d->data_fd),
                                0, static_cast<uint32_t>(len), 0, 141);
    wr.flags = abi::kSqeFlagShm;
    wr.aux[0] = shm_id;
    wr.offset = shm_off;
    return usr::ring_call(ring, wr) > 0;
}

bool ipc_rx_has_pending(const NicDev* /*self*/) {
    return false;
}

bool ipc_rx_pop(NicDev* self, const volatile uint8_t** frame_out, uint32_t* len_out, uint32_t* token_out) {
    auto* d = reinterpret_cast<EtherIpcDev*>(self);
    if (d->data_fd < 0 || !d->ring || d->shm_id == 0) return false;
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(d->data_fd),
                                0, 1536, 0, 142);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = d->shm_id;
    rd.offset = 2048;
    const int32_t n = usr::ring_call(*d->ring, rd);
    if (n <= 0) return false;
    *frame_out = reinterpret_cast<const volatile uint8_t*>(d->shm_va + 2048);
    *len_out = static_cast<uint32_t>(n);
    *token_out = 0;
    return true;
}

void ipc_rx_repost(NicDev* self, uint32_t /*token*/) {
    ++self->rx_reposted;
}

} // namespace

NicDev* probe_ether_ipc(abi::IoRing& ring) {
    const int32_t afd = usr::p9_open(ring, "/dev/ether0/addr", abi::kOpenRead);
    if (afd < 0) return nullptr;
    char mbuf[32]{};
    const int32_t mn = usr::p9_read(ring, afd, mbuf, sizeof(mbuf) - 1);
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(afd), 0, 0, 0, 136));
    uint8_t mac[6]{};
    if (!parse_mac_str(mbuf, mn, mac)) return nullptr;

    const int32_t dfd = usr::p9_open(ring, "/dev/ether0/data", abi::kOpenRead | abi::kOpenWrite);
    if (dfd < 0) return nullptr;

    const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 4096, 0, 137));
    if (sid <= 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(dfd), 0, 0, 0, 138));
        return nullptr;
    }
    const uintptr_t va = ether_ipc_shm_va();
    if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmMap, static_cast<uint32_t>(sid), va, 4096, 0, 139)) != 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(dfd), 0, 0, 0, 138));
        return nullptr;
    }

    auto& d = g_ether_ipc;
    d = EtherIpcDev{};
    d.ring = &ring;
    d.data_fd = dfd;
    d.shm_id = static_cast<uint32_t>(sid);
    d.shm_va = va;
    d.base.name = "ether-ipc";
    for (size_t i = 0; i < 6; ++i) d.base.mac[i] = mac[i];
    d.base.needs_rx_poll_sleep = true;
    d.base.tx_frame = ipc_tx_frame;
    d.base.tx_frame_direct = ipc_tx_frame_direct;
    d.base.rx_has_pending = ipc_rx_has_pending;
    d.base.rx_pop = ipc_rx_pop;
    d.base.rx_repost = ipc_rx_repost;
    return &d.base;
}

} // namespace net
