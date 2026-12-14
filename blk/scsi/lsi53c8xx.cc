// Symbios Logic / NCR 53C8xx PCI SCSI HBA driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "scsi/scsi.h"

// Native Symbios Logic / NCR 53C8xx (53C810 / 53C875 / 53C895A) SCSI HBA Driver
// (PCI vendor 0x1000, BAR1 MMIO + SCRIPTS DMA engine). Endian-clean for LE & BE hosts.

namespace blk::scsi {
namespace {

constexpr uintptr_t kLsiScid    = 0x04;
constexpr uintptr_t kLsiDstat   = 0x0C;
constexpr uintptr_t kLsiIstat   = 0x14;
constexpr uintptr_t kLsiDsp     = 0x2C;
constexpr uintptr_t kLsiDsps    = 0x30;
constexpr uintptr_t kLsiDmode   = 0x38;
constexpr uintptr_t kLsiDcntl   = 0x3B;
constexpr uintptr_t kLsiSien0   = 0x40;
constexpr uintptr_t kLsiSien1   = 0x41;
constexpr uintptr_t kLsiSist0   = 0x42;
constexpr uintptr_t kLsiSist1   = 0x43;
constexpr uintptr_t kLsiStime0  = 0x48;
constexpr uintptr_t kLsiRespid0 = 0x4C;

constexpr size_t kLsiMaxSg = 16u;

struct LsiDmaMem {
    uint32_t script[128];   // 0x0000..0x01FF (up to 64 SCRIPTS instructions)
    uint8_t  msg_out[4];    // 0x0200
    uint8_t  msg_in[4];     // 0x0204
    uint8_t  status[4];     // 0x0208
    uint8_t  pad1[4];       // 0x020C
    uint8_t  cdb[16];       // 0x0210..0x021F
    uint8_t  pad2[3552];    // align data to 4096
    uint8_t  data[4096];    // 0x1000..0x1FFF
};
static_assert(sizeof(LsiDmaMem) == 8192);
static_assert(offsetof(LsiDmaMem, msg_out) == 0x0200u);
static_assert(offsetof(LsiDmaMem, msg_in) == 0x0204u);
static_assert(offsetof(LsiDmaMem, status) == 0x0208u);
static_assert(offsetof(LsiDmaMem, cdb) == 0x0210u);
static_assert(offsetof(LsiDmaMem, data) == 0x1000u);

struct LsiHba {
    ScsiHba    base;
    uintptr_t  mmio = 0;
    LsiDmaMem* dma = nullptr;
    uint32_t   dma_pa = 0;
};

LsiHba g_lsi{};

inline uint8_t  r8(uintptr_t b, uintptr_t o)  { return *reinterpret_cast<volatile uint8_t*>(b + o); }
inline uint32_t r32(uintptr_t b, uintptr_t o) { return abi::le32_to_cpu(*reinterpret_cast<volatile uint32_t*>(b + o)); }
inline void w8(uintptr_t b, uintptr_t o, uint8_t v)   { *reinterpret_cast<volatile uint8_t*>(b + o) = v; blk_mb(); }
inline void w32(uintptr_t b, uintptr_t o, uint32_t v) { *reinterpret_cast<volatile uint32_t*>(b + o) = abi::cpu_to_le32(v); blk_mb(); }

void lsi_reset(uintptr_t mmio) {
    w8(mmio, kLsiIstat, 0x80u); // SRST
    for (uint32_t i = 0; i < 10000u; ++i) (void)r8(mmio, kLsiIstat);
    w8(mmio, kLsiIstat, 0x00u);
    w8(mmio, kLsiScid,    0x47u); // RRE | Host ID 7
    w8(mmio, kLsiRespid0, 0x80u); // Respond to ID 7
    w8(mmio, kLsiStime0,  0x0Cu); // Selection timeout ~400 ms
    w8(mmio, kLsiDmode,   0x00u); // PCI Memory space for both DMA source & destination
    w8(mmio, kLsiDcntl,   0x01u); // COM: 53C8xx compatibility
    w8(mmio, kLsiSien0,   0x8Fu); // Enable SCSI phase/disconnect/parity interrupts
    w8(mmio, kLsiSien1,   0x04u); // Enable Selection Timeout (STO)
    (void)r8(mmio, kLsiSist0);
    (void)r8(mmio, kLsiSist1);
    (void)r8(mmio, kLsiDstat);
}

bool lsi_exec_cdb_sg(ScsiHba* hba, abi::IoRing& ring, uint8_t target, uint8_t lun,
                     const uint8_t* cdb, uint8_t cdb_len, ScsiDir dir,
                     const SgSeg* segs, size_t seg_count, uint8_t* out_status) {
    auto* d = reinterpret_cast<LsiHba*>(hba);
    if (!cdb || cdb_len == 0u || cdb_len > 16u) return false;
    const bool has_data = (dir != ScsiDir::kNone && seg_count > 0u);
    if (has_data) {
        if (!segs || seg_count > kLsiMaxSg) return false;
        for (size_t i = 0; i < seg_count; ++i) {
            if (segs[i].phys_addr == 0u || segs[i].byte_len == 0u || segs[i].byte_len > 0x00FFFFFFu) {
                return false;
            }
            if (segs[i].phys_addr > 0xFFFFFFFFULL - static_cast<uint64_t>(segs[i].byte_len)) {
                return false; // 53C8xx SCRIPTS uses 32-bit DMA addresses
            }
        }
    }

    const uint32_t msg_out_pa = d->dma_pa + static_cast<uint32_t>(offsetof(LsiDmaMem, msg_out));
    const uint32_t msg_in_pa  = d->dma_pa + static_cast<uint32_t>(offsetof(LsiDmaMem, msg_in));
    const uint32_t status_pa  = d->dma_pa + static_cast<uint32_t>(offsetof(LsiDmaMem, status));
    const uint32_t cdb_pa     = d->dma_pa + static_cast<uint32_t>(offsetof(LsiDmaMem, cdb));

    d->dma->msg_out[0] = static_cast<uint8_t>(0xC0u | (lun & 0x07u)); // IDENTIFY + allow disconnect
    d->dma->msg_in[0]  = 0xFFu;
    d->dma->status[0]  = 0xFFu;
    for (uint8_t i = 0; i < cdb_len; ++i) d->dma->cdb[i] = cdb[i];

    // Build phase-driven SCRIPTS program (handles synchronous and async Disconnect/Reselect I/O)
    size_t pc = 0;
    auto emit = [&](uint32_t w0, uint32_t w1) -> size_t {
        const size_t idx = pc;
        d->dma->script[pc++] = abi::cpu_to_le32(w0);
        d->dma->script[pc++] = abi::cpu_to_le32(w1);
        return idx;
    };
    auto cur_pa = [&]() -> uint32_t { return d->dma_pa + static_cast<uint32_t>(pc * 4u); };
    auto patch  = [&](size_t idx, uint32_t addr) { d->dma->script[idx + 1u] = abi::cpu_to_le32(addr); };

    const uint32_t err_off = 124u; // script[124..125] = INT 0xFF
    const uint32_t err_pa  = d->dma_pa + err_off * 4u;
    d->dma->script[err_off]      = abi::cpu_to_le32(0x98080000u);
    d->dma->script[err_off + 1u] = abi::cpu_to_le32(0x000000FFu);

    const uint32_t data_ph = (dir == ScsiDir::kIn) ? 0x01u : 0x00u;

    // 1. Select target, send IDENTIFY, send CDB
    emit(0x43000000u | (static_cast<uint32_t>(target & 0x0Fu) << 16), err_pa);
    emit(0x06000001u, msg_out_pa);                                // MOVE 1, msg_out, WHEN MSG_OUT
    emit(0x02000000u | static_cast<uint32_t>(cdb_len), cdb_pa);   // MOVE cdb_len, cdb, WHEN CMD

    // 2. Phase dispatch loop
    const uint32_t loop_pa = cur_pa();
    size_t j_data = 0;
    if (has_data) j_data = emit(0x800B0000u | (data_ph << 24), 0u); // JUMP @do_data, WHEN DATA_IN/OUT
    const size_t j_stat = emit(0x830B0000u, 0u);                    // JUMP @do_status, WHEN STATUS
    const size_t j_msgi = emit(0x870B0000u, 0u);                    // JUMP @do_msgin,  WHEN MSG_IN
    emit(0x98080000u, 0x000000FEu);                                 // INT 0xFE (unexpected phase)

    // 3. Data phase (chained scatter-gather MOVE instructions)
    if (has_data) {
        patch(j_data, cur_pa());
        for (size_t i = 0; i < seg_count; ++i) {
            emit((data_ph << 24) | (segs[i].byte_len & 0x00FFFFFFu),
                 static_cast<uint32_t>(segs[i].phys_addr)); // MOVE seg_len, seg_pa, WHEN DATA
        }
        emit(0x80080000u, loop_pa);                                 // JUMP @loop
    }

    // 4. Status + Command Complete
    patch(j_stat, cur_pa());
    emit(0x03000001u, status_pa);                                   // MOVE 1, status, WHEN STATUS
    emit(0x07000001u, msg_in_pa);                                   // MOVE 1, msg_in, WHEN MSG_IN
    emit(0x60000040u, 0x00000000u);                                 // CLEAR ACK
    emit(0x48000000u, 0x00000000u);                                 // WAIT DISCONNECT
    emit(0x98080000u, 0x00000001u);                                 // INT 0x01 (Success)

    // 5. MSG_IN (Disconnect / Save Data Pointer)
    patch(j_msgi, cur_pa());
    emit(0x07000001u, msg_in_pa);                                   // MOVE 1, msg_in, WHEN MSG_IN
    emit(0x60000040u, 0x00000000u);                                 // CLEAR ACK
    const size_t j_disc = emit(0x800C0004u, 0u);                    // JUMP @do_disc, IF 0x04 (DISCONNECT)
    emit(0x80080000u, loop_pa);                                     // JUMP @loop

    // 6. Disconnect -> Wait Reselect -> Identify -> loop
    patch(j_disc, cur_pa());
    emit(0x48000000u, 0x00000000u);                                 // WAIT DISCONNECT
    emit(0x50000000u, err_pa);                                      // WAIT RESELECT @err_pa
    emit(0x07000001u, msg_in_pa);                                   // MOVE 1, msg_in (IDENTIFY), WHEN MSG_IN
    emit(0x60000040u, 0x00000000u);                                 // CLEAR ACK
    emit(0x80080000u, loop_pa);                                     // JUMP @loop

    // Clear stale interrupts and kick SCRIPTS by writing DSP
    (void)r8(d->mmio, kLsiSist0);
    (void)r8(d->mmio, kLsiSist1);
    (void)r8(d->mmio, kLsiDstat);
    blk_mb();
    w32(d->mmio, kLsiDsp, d->dma_pa);

    bool ok = false;
    for (uint32_t spin = 0; spin < 1000000u; ++spin) {
        const uint8_t istat = r8(d->mmio, kLsiIstat);
        if ((istat & 0x03u) != 0u) {
            const uint8_t s0 = r8(d->mmio, kLsiSist0);
            const uint8_t s1 = r8(d->mmio, kLsiSist1);
            const uint8_t ds = r8(d->mmio, kLsiDstat);
            if ((istat & 0x02u) != 0u || (s0 != 0u) || (s1 != 0u)) {
                // SCSI interrupt (e.g. Selection Timeout STO or phase mismatch): reset cleanly
                lsi_reset(d->mmio);
                return false;
            }
            if ((ds & 0x04u) != 0u) { // SIR (SCRIPTS INT)
                ok = (r32(d->mmio, kLsiDsps) == 1u);
                break;
            }
            lsi_reset(d->mmio);
            return false;
        }
        if ((spin & 0x3FFFu) == 0x3FFFu) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 128));
        }
    }
    if (!ok) {
        lsi_reset(d->mmio);
        return false;
    }

    blk_mb();
    const uint8_t scsi_st = *reinterpret_cast<const volatile uint8_t*>(&d->dma->status[0]);
    if (out_status) *out_status = scsi_st;
    return (scsi_st == kScsiStatusGood);
}

bool lsi_exec_cdb(ScsiHba* hba, abi::IoRing& ring, uint8_t target, uint8_t lun,
                  const uint8_t* cdb, uint8_t cdb_len, ScsiDir dir,
                  void* buf, uint32_t buf_len, uint8_t* out_status) {
    auto* d = reinterpret_cast<LsiHba*>(hba);
    if (!cdb || cdb_len == 0u || cdb_len > 16u || buf_len > sizeof(d->dma->data)) return false;

    if (dir == ScsiDir::kOut && buf && buf_len > 0u) {
        const auto* src = static_cast<const uint8_t*>(buf);
        for (uint32_t i = 0; i < buf_len; ++i) d->dma->data[i] = src[i];
    }

    bool ok = false;
    if (dir == ScsiDir::kNone || !buf || buf_len == 0u) {
        ok = lsi_exec_cdb_sg(hba, ring, target, lun, cdb, cdb_len, ScsiDir::kNone, nullptr, 0u, out_status);
    } else {
        const SgSeg seg{static_cast<uint64_t>(d->dma_pa) + offsetof(LsiDmaMem, data), buf_len};
        ok = lsi_exec_cdb_sg(hba, ring, target, lun, cdb, cdb_len, dir, &seg, 1u, out_status);
    }
    if (!ok) return false;

    if (dir == ScsiDir::kIn && buf && buf_len > 0u) {
        auto* dst = static_cast<uint8_t*>(buf);
        const auto* src = reinterpret_cast<const volatile uint8_t*>(d->dma->data);
        for (uint32_t i = 0; i < buf_len; ++i) dst[i] = src[i];
    }
    return true;
}

} // namespace

BlkDev* probe_lsi53c8xx_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.vendor != 0x1000u || pinfo.mmio_va == 0) return nullptr;
    if (pinfo.cls != abi::kPciClassStorage || pinfo.sub != 0x00u) return nullptr;

    LsiHba& d = g_lsi;
    d = LsiHba{};
    d.mmio = static_cast<uintptr_t>(pinfo.mmio_va);

    // Allocate 8 KiB contiguous <4 GiB DMA memory (SCRIPTS + CDB + 4 KiB data buffer)
    uint64_t pa = 0;
    const uintptr_t va = blk_dma_va_base();
    abi::Sqe sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, va, sizeof(LsiDmaMem), 0, 129);
    sqe.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    if (usr::ring_call(ring, sqe) != 0 || pa == 0 || pa + sizeof(LsiDmaMem) > 0xFFFFFFFFULL) return nullptr;

    d.dma    = reinterpret_cast<LsiDmaMem*>(va);
    d.dma_pa = static_cast<uint32_t>(pa);
    auto* raw = reinterpret_cast<uint8_t*>(va);
    for (size_t i = 0; i < sizeof(LsiDmaMem); ++i) raw[i] = 0u;

    lsi_reset(d.mmio);

    d.base.name          = "lsi53c8xx";
    d.base.max_targets   = 8u;
    d.base.host_id       = 7u;
    d.base.max_dma_bytes = 65536u;
    d.base.exec_cdb      = lsi_exec_cdb;
    d.base.exec_cdb_sg   = lsi_exec_cdb_sg;
    return attach_scsi_disk(&d.base, ring);
}

} // namespace blk::scsi
