// Standalone isolated Intel e1000 network driver server
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nic.h"

namespace {

uintptr_t drv_shm_va() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000090000ULL;
#else
    return 0x10090000U;
#endif
}

uint8_t parse_hex2(const char* s) {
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

char hex_nib(uint8_t n) {
    return (n < 10) ? static_cast<char>('0' + n) : static_cast<char>('a' + (n - 10));
}

size_t format_mac(char* dst, const uint8_t mac[6]) {
    size_t p = 0;
    for (size_t i = 0; i < 6; ++i) {
        if (i > 0) dst[p++] = ':';
        dst[p++] = hex_nib(static_cast<uint8_t>(mac[i] >> 4));
        dst[p++] = hex_nib(static_cast<uint8_t>(mac[i] & 0x0Fu));
    }
    dst[p++] = '\n';
    dst[p] = '\0';
    return p;
}

uint32_t copy_reply_bytes(abi::IoRing& ring, usr::ShmCache& shm_cache,
                          const abi::IpcMsg& msg, const void* src, size_t len,
                          uintptr_t* reply_addr, uint32_t* reply_len) {
    if (msg.shm_id != 0) {
        char* base = shm_cache.map(ring, msg.shm_id);
        const size_t n = (len < msg.len) ? len : msg.len;
        if (base) {
            uint8_t* dst = reinterpret_cast<uint8_t*>(base) + msg.shm_offset;
            const auto* s = static_cast<const uint8_t*>(src);
            for (size_t i = 0; i < n; ++i) dst[i] = s[i];
        }
        *reply_addr = 0;
        *reply_len = 0;
        return static_cast<uint32_t>(n);
    }
    const size_t n = (len < msg.len) ? len : msg.len;
    const size_t m = (n <= 64) ? n : 64;
    *reply_addr = reinterpret_cast<uintptr_t>(src);
    *reply_len = static_cast<uint32_t>(m);
    return static_cast<uint32_t>(m);
}

bool parse_pci_arg(abi::IoRing& ring, uint32_t* bdf_out) {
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

} // namespace

// Standalone isolated Intel e1000 PCI driver server.
// Spawned dynamically by devmgr with ONLY kCapServer (no global kCapNet);
// hardware MMIO, DMA, and IRQ access are authorized solely via per-device PCI ownership.
extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    uint32_t bdf = 0;
    if (!parse_pci_arg(ring, &bdf)) {
        usr::queue_exit(ring, 1);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Wait briefly for devmgr to finish binding owner_pid in /dev/pci.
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

    net::NicDev* nic = net::probe_e1000_pci(ring, pinfo);
    if (!nic) {
        usr::queue_exit(ring, 3);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    // Register control/addr endpoint before data endpoint so addr reads are never starved.
    static constexpr char kAddrPath[] = "/dev/ether0/addr";
    static constexpr char kDataPath[] = "/dev/ether0/data";
    const int32_t ep_addr = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kAddrPath),
                                                               sizeof(kAddrPath) - 1, 0, 14));
    const int32_t ep_data = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                               reinterpret_cast<uintptr_t>(kDataPath),
                                                               sizeof(kDataPath) - 1, 0, 15));
    if (ep_addr < 0 || ep_data < 0) {
        usr::queue_exit(ring, 4);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

    char mac_str[24]{};
    const size_t mac_len = format_mac(mac_str, nic->mac);

    usr::ShmCache shm_cache{};
    shm_cache.init(drv_shm_va());
    abi::IpcMsg msg{};
    uint8_t rx_copy[1536]{};
    bool has_reply = false;
    uint32_t reply_req_id = 0;
    uint32_t reply_status = 0;
    uintptr_t reply_addr = 0;
    uint32_t reply_len = 0;
    for (;;) {
        const int32_t r = usr::ipc_reply_and_recv(ring, abi::kIpcRecvAny, &msg,
                                                  has_reply, reply_req_id, reply_status,
                                                  reply_addr, reply_len);
        has_reply = false;
        reply_addr = 0;
        reply_len = 0;
        if (r <= 0) continue;

        if (msg.reserved == static_cast<uint32_t>(ep_addr)) {
            if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
                reply_status = copy_reply_bytes(ring, shm_cache, msg, mac_str, mac_len,
                                                &reply_addr, &reply_len);
            } else {
                reply_status = abi::kErrOk;
            }
            has_reply = true;
            reply_req_id = msg.req_id;
            continue;
        }

        // /dev/ether0/data: raw Ethernet frame TX (kWrite) and RX (kRead).
        if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
            int32_t rc = abi::kErrInval;
            if (msg.shm_id != 0 && msg.len > 0 && msg.len <= 1514) {
                if (nic->tx_frame_direct &&
                    nic->tx_frame_direct(nic, ring, msg.shm_id, msg.shm_offset, msg.len)) {
                    rc = static_cast<int32_t>(msg.len);
                } else {
                    char* base = shm_cache.map(ring, msg.shm_id);
                    if (base) {
                        const uint8_t* src = reinterpret_cast<const uint8_t*>(base) + msg.shm_offset;
                        nic->tx_frame(nic, ring, src, msg.len);
                        rc = static_cast<int32_t>(msg.len);
                    }
                }
            } else if (msg.len > 0 && msg.len <= 64) {
                nic->tx_frame(nic, ring, reinterpret_cast<const uint8_t*>(msg.data), msg.len);
                rc = static_cast<int32_t>(msg.len);
            }
            has_reply = true;
            reply_req_id = msg.req_id;
            reply_status = static_cast<uint32_t>(rc);
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            const volatile uint8_t* frame = nullptr;
            uint32_t flen = 0;
            uint32_t tok = 0;
            if (nic->rx_pop && nic->rx_pop(nic, &frame, &flen, &tok)) {
                const size_t n = (flen < sizeof(rx_copy)) ? flen : sizeof(rx_copy);
                for (size_t i = 0; i < n; ++i) rx_copy[i] = frame[i];
                if (nic->rx_repost) nic->rx_repost(nic, tok);
                reply_status = copy_reply_bytes(ring, shm_cache, msg, rx_copy, n,
                                                &reply_addr, &reply_len);
            } else {
                reply_status = 0;
            }
            has_reply = true;
            reply_req_id = msg.req_id;
        } else {
            has_reply = true;
            reply_req_id = msg.req_id;
            reply_status = abi::kErrOk;
        }
    }
}
