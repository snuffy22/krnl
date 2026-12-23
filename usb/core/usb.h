// Unified USB core, HCD interface, descriptor, and hub definitions
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "abi/endian.h"
#include "abi/pci.h"
#include "abi/ring.h"
#include "common/ring_client.h"
#include "common/pci_client.h"
#include "common/vec.h"
#include "usr/usr.h"

namespace usb {

// USB PCI Programming Interfaces (cls = 0x0C, sub = 0x03)
constexpr uint8_t kProgIfUhci = 0x00u;
constexpr uint8_t kProgIfOhci = 0x10u;
constexpr uint8_t kProgIfEhci = 0x20u;
constexpr uint8_t kProgIfXhci = 0x30u;

enum class UsbSpeed : uint8_t {
    kLow  = 0, // 1.5 Mbps (USB 1.0/1.1)
    kFull = 1, // 12 Mbps  (USB 1.1)
    kHigh = 2, // 480 Mbps (USB 2.0)
    kSuper = 3, // 5 Gbps and up (USB 3.x)
};

// Standard USB 2.0 8-byte SETUP packet (wire little-endian)
struct [[gnu::packed]] SetupPacket {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
};
static_assert(sizeof(SetupPacket) == 8);

// Standard USB requests & descriptor types
constexpr uint8_t kReqClearFeature    = 0x01u;
constexpr uint8_t kReqGetDescriptor   = 0x06u;
constexpr uint8_t kReqSetAddress      = 0x05u;
constexpr uint8_t kReqSetConfig       = 0x09u;
constexpr uint8_t kReqSetInterface    = 0x0Bu;
constexpr uint8_t kReqHidSetIdle      = 0x0Au;
constexpr uint8_t kReqHidSetProtocol  = 0x0Bu;

constexpr uint8_t kDescDevice         = 0x01u;
constexpr uint8_t kDescConfig         = 0x02u;
constexpr uint8_t kDescString         = 0x03u;
constexpr uint8_t kDescInterface      = 0x04u;
constexpr uint8_t kDescEndpoint       = 0x05u;
constexpr uint8_t kDescHid            = 0x21u;
constexpr uint8_t kDescHidReport      = 0x22u;
constexpr uint8_t kDescCsInterface    = 0x24u;
constexpr uint8_t kDescHub            = 0x29u;
constexpr uint8_t kDescHubSuper       = 0x2Au;
constexpr uint8_t kDescSsCompanion    = 0x30u;
constexpr uint8_t kDescPipeUsage      = 0x24u; // in a USB Attached SCSI interface

constexpr uint8_t kClassAudio         = 0x01u;
constexpr uint8_t kSubClassAudioStream = 0x02u;
constexpr uint8_t kClassHid           = 0x03u;
constexpr uint8_t kSubClassBoot       = 0x01u;
constexpr uint8_t kProtoKeyboard      = 0x01u;
constexpr uint8_t kProtoMouse         = 0x02u;
constexpr uint8_t kClassHub           = 0x09u;

// Communications Device Class 1.2 and the network functions built on it
constexpr uint8_t kClassComm          = 0x02u;
constexpr uint8_t kSubClassAcm        = 0x02u;
constexpr uint8_t kSubClassEcm        = 0x06u;
constexpr uint8_t kSubClassNcm        = 0x0Du;
constexpr uint8_t kClassWireless      = 0xE0u;
constexpr uint8_t kClassMisc          = 0xEFu;
constexpr uint8_t kClassCdcData       = 0x0Au;
constexpr uint8_t kCdcHeader          = 0x00u;
constexpr uint8_t kCdcUnion           = 0x06u;
constexpr uint8_t kCdcEthernet        = 0x0Fu;
constexpr uint8_t kCdcNcm             = 0x1Au;

struct UsbDevice {
    uint8_t  addr = 0;
    UsbSpeed speed = UsbSpeed::kFull;
    uint16_t ep0_max_pkt = 8;
    uint16_t vendor = 0, product = 0;
    uint8_t  dev_class = 0;
    uint8_t  configs = 1;
    uint8_t  config_val = 0;
};

struct UsbAudioEndpoint {
    uint8_t  iface_num = 0;
    uint8_t  alt_setting = 0;
    uint8_t  ep_num = 0;
    uint8_t  interval = 1;
    uint16_t max_pkt = 192;
    uint32_t sample_rate = 48000u;
    uint8_t  channels = 2u;
    uint8_t  bits = 16u;
    bool     present = false;
};

// HID interface with its Interrupt-IN endpoint
struct UsbHidEndpoint {
    uint8_t  iface_num = 0;
    uint8_t  ep_num = 0;
    uint16_t max_pkt = 8;
    uint8_t  interval = 10;
    uint8_t  boot = 0;        // boot protocol: kProtoKeyboard, kProtoMouse or 0
    uint16_t report_desc = 0; // length of the report descriptor
};

struct UsbMscEndpoint {
    uint8_t  iface_num = 0, alt = 0;
    uint8_t  ep_in = 0, ep_out = 0;
    uint16_t max_pkt_in = 512, max_pkt_out = 512;
    bool present() const { return ep_in && ep_out; }
};

struct UsbBulkEndpoint {
    uint8_t  ep = 0, burst = 0;
    uint16_t max_pkt = 0;
    uint32_t streams = 0; // stream IDs the device supports, 0 = none
};

// Interface setting of a USB Attached SCSI device
struct UsbUasFunction {
    uint8_t iface_num = 0, alt = 0;
    UsbBulkEndpoint cmd{}, status{}, in{}, out{};
};

// What the class drivers look for in a configuration
struct UsbFunctions {
    usr::Vec<UsbHidEndpoint> hid{};
    UsbAudioEndpoint audio{};
    usr::Vec<UsbMscEndpoint> msc{};
};

// Network function models, the preferred one first.
enum class UsbNetKind : uint8_t { kNcm, kEcm, kRndis, kAx88179, kCount };
constexpr uint8_t net_kind_bit(UsbNetKind k) { return static_cast<uint8_t>(1u << static_cast<uint8_t>(k)); }

// Network function: communications interface plus the data interface setting with the bulk pipes
struct UsbNetFunction {
    bool     present = false;
    UsbNetKind kind = UsbNetKind::kEcm;
    uint8_t  ctrl_iface = 0, data_iface = 0, data_alt = 0;
    uint8_t  ncm_caps = 0;       // bmNetworkCapabilities
    uint8_t  mac_string = 0;     // iMACAddress, ECM and NCM only
    uint16_t max_segment = 1514; // wMaxSegmentSize
    uint8_t  ep_in = 0, ep_out = 0, ep_notify = 0;
    uint16_t max_pkt_in = 0, max_pkt_out = 0, max_pkt_notify = 0;
    uint8_t  burst_in = 0, burst_out = 0;
    uint8_t  notify_interval = 0;
};

constexpr uint32_t kNoBuf = ~0u;

enum class XferState : uint8_t { kPending, kDone, kError };

struct UsbXfer {
    uint32_t  buf;  // DMA buffer index, kNoBuf for a zero-length packet
    uint32_t  len;  // requested bytes, then the bytes transferred
    uint32_t  hw;   // controller bookkeeping
    XferState state;
    uint16_t  stream; // 1 to UsbPipe::streams, 0 on a pipe without streams
};

struct UsbRingPos {
    uint32_t enq, cycle;
};

// Open endpoint: up to `slots` queued transfers that complete in order, each using one of `bufs`
// DMA buffers of `buf_size` bytes. With streams, transfers of different streams may finish in any order and are still
// returned in the order queued.
struct UsbPipe {
    uint8_t    dev_addr = 0, ep_num = 0;
    UsbSpeed   speed = UsbSpeed::kHigh;
    bool       is_in = false, is_intr = false, is_isoc = false; // isochronous: one packet per transfer and frame
    bool       own_buf = false;
    bool       on_heap = false; // freed with the controller
    uint16_t   ep0_max_pkt = 64, max_pkt = 512;
    uint8_t    max_burst = 0, interval = 0;
    uint32_t   slots = 0, bufs = 0, buf_size = 0;
    uint32_t   streams = 0;                  // bulk streams 1 to `streams`, 0 = an ordinary pipe
    uintptr_t  buf_va = 0;
    uint64_t   buf_pa = 0;
    UsbXfer*   xfer = nullptr;
    uint32_t   tail = 0, done = 0, head = 0; // free-running: queued, completed by the controller, returned to the caller
    uintptr_t  hc_va = 0;                    // controller ring memory
    uint64_t   hc_pa = 0;
    uint32_t   hc_enq = 0, hc_cycle = 1, hc_id = 0;
    UsbRingPos* hc_streams = nullptr;        // per stream, freed with the pipe
    UsbPipe*   next = nullptr;

    uint8_t* data(uint32_t buf) const { return reinterpret_cast<uint8_t*>(buf_va + static_cast<uintptr_t>(buf) * buf_size); }
    uint64_t data_pa(uint32_t buf) const { return buf_pa + static_cast<uint64_t>(buf) * buf_size; }
    UsbXfer& slot(uint32_t n) const { return xfer[n & (slots - 1u)]; }
};

struct UsbHcd {
    const char* name = "usb-hcd";
    uint8_t     num_ports = 0;
    bool        remote = false; // a device of the USB service, which provides the transfer buffers
    uint16_t    max_ctrl = 4096;  // largest control data stage
    uint32_t    max_buf = 16384;  // largest pipe buffer
    uint32_t    max_streams = 0;  // streams of a bulk pipe, 0 = not supported
    uint32_t    irq_id = 0;     // claimed interrupt line, 0 = polled
    bool        announces = false; // no port change goes without an interrupt
    abi::IoRing* ring = nullptr;
    UsbPipe*    pipes = nullptr;
    uint64_t    dma_limit = 0x100000000ull; // end of the memory the controller can address

    int32_t (*control_xfer)(UsbHcd* hcd, uint8_t addr, UsbSpeed speed, uint16_t max_pkt,
                            const SetupPacket& setup, void* data, uint16_t len) = nullptr;
    // Queued transfers; callers use usb_pipe_*() below.
    bool    (*pipe_open)(UsbHcd* hcd, UsbPipe* p) = nullptr;
    void    (*pipe_queue)(UsbHcd* hcd, UsbPipe* p, uint32_t n) = nullptr; // transfer number n
    void    (*pipe_poll)(UsbHcd* hcd, UsbPipe* p) = nullptr;
    bool    (*pipe_reset)(UsbHcd* hcd, UsbPipe* p) = nullptr;
    void    (*pipe_close)(UsbHcd* hcd, UsbPipe* p) = nullptr; // afterwards the controller leaves its memory alone
    bool    (*pipe_wait)(UsbHcd* hcd, UsbPipe* p, uint32_t ms) = nullptr; // optional: see usb_pipe_wait()

    bool    (*gone)(UsbHcd* hcd) = nullptr; // PCI function no longer responds
    // Read-only xHCI diagnostic snapshot, without acknowledging change bits.
    uint32_t (*port_sc)(UsbHcd* hcd, uint8_t port, uint8_t* major) = nullptr;
    // Device attached to the root port, before any reset.
    bool    (*port_connected)(UsbHcd* hcd, uint8_t port) = nullptr;
    // Connection change since the last call
    bool    (*port_changed)(UsbHcd* hcd, uint8_t port) = nullptr;
    // Optional, for controllers whose interrupt can announce port changes: whether one did since the last call
    bool    (*ports_event)(UsbHcd* hcd) = nullptr;
    bool    (*port_reset)(UsbHcd* hcd, uint8_t port, UsbSpeed* out_speed) = nullptr;
    // Optional: no root port has a device, the controller may stop until the next port_reset()
    void    (*rest)(UsbHcd* hcd) = nullptr;
    bool    (*hub_child_attach)(UsbHcd* hcd, uint8_t hub_addr, uint8_t hub_port,
                                uint8_t hub_nports, UsbSpeed child_speed) = nullptr;
    void    (*detach)(UsbHcd* hcd, uint8_t addr) = nullptr; // optional: forgets a removed device
    // Claims the line and turns completion interrupts on.
    bool    (*irq_enable)(UsbHcd* hcd, uint32_t irq) = nullptr;
    // Clears the interrupt; false when it was not this controller that raised one.
    bool    (*irq_ack)(UsbHcd* hcd) = nullptr;
    void    (*stop)(UsbHcd* hcd) = nullptr; // halts the controller and frees it
};

inline void usb_mb() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

inline bool usb_claim_irq(UsbHcd* hcd, uint32_t irq) {
    if (!irq || usr::ring_call(*hcd->ring, usr::make_sqe(abi::OpCode::kIrqClaim, irq, 0, 0, 0, 214)) != 0) return false;
    hcd->irq_id = irq;
    return true;
}

// Called while a transfer or a delay is waited for; `ms` = 0 stands for one yield.
extern void (*usb_wait_hook)(abi::IoRing& ring, uint32_t ms);

inline void usb_delay(abi::IoRing& ring, uint32_t yields) {
    for (uint32_t i = 0; i < yields; ++i) {
        if (usb_wait_hook) usb_wait_hook(ring, 0u);
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 200));
    }
}

inline void usb_sleep_ms(abi::IoRing& ring, uint32_t ms) {
    if (usb_wait_hook) return usb_wait_hook(ring, ms);
    while (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, ms, 201)) == abi::kErrAgain) {}
}

inline SetupPacket make_setup(uint8_t bm, uint8_t req, uint16_t val, uint16_t idx, uint16_t len) {
    SetupPacket s{};
    s.bmRequestType = bm;
    s.bRequest      = req;
    s.wValue        = abi::cpu_to_le16(val);
    s.wIndex        = abi::cpu_to_le16(idx);
    s.wLength       = abi::cpu_to_le16(len);
    return s;
}

// Zeroed, physically contiguous DMA memory below `limit`; freed blocks are kept for the next allocation.
uintptr_t usb_dma_alloc(abi::IoRing& ring, uint32_t len, uint64_t* pa, uint64_t limit = ~0ull);
void      usb_dma_free(uintptr_t va);

// Sets the endpoint fields of a pipe.
void usb_pipe_endpoint(UsbPipe* p, const UsbDevice& dev, uint8_t ep, bool is_in, uint16_t max_pkt);
// Opens a pipe whose endpoint fields, slots (power of two), bufs and buf_size are set by the caller. Buffers are a power
// of two up to UsbHcd::max_buf; above 4 KiB they lie at a multiple of their size.
bool usb_pipe_open(UsbHcd* hcd, UsbPipe* p);
void usb_pipe_close(UsbHcd* hcd, UsbPipe* p);
bool usb_pipe_submit(UsbHcd* hcd, UsbPipe* p, uint32_t buf, uint32_t len, uint32_t stream = 0);
// Oldest completed transfer, or false if it is still running.
bool usb_pipe_next(UsbHcd* hcd, UsbPipe* p, UsbXfer* out);
// Sleeps until a transfer completes; true if about `ms` have passed without any event.
bool usb_pipe_wait(UsbHcd* hcd, UsbPipe* p, uint32_t ms);
// Clears an endpoint halt on both sides; all queued transfers are dropped.
bool usb_pipe_recover(UsbHcd* hcd, UsbPipe* p);
// Same for the endpoint that usb_bulk_xfer() uses
bool usb_clear_halt(UsbHcd* hcd, const UsbDevice& dev, uint8_t ep, bool is_in, uint16_t max_pkt);
// Synchronous bulk transfer over a pipe that is opened on first use.
int32_t usb_bulk_xfer(UsbHcd* hcd, const UsbDevice& dev, uint8_t ep, bool is_in, uint16_t max_pkt, void* buf, uint32_t len);

// Functions in a configuration descriptor (usb_desc.cc). `kinds`: net_kind_bit() of the wanted network functions.
void parse_functions(const uint8_t* cfg, uint16_t len, UsbFunctions* out);
bool parse_net(uint8_t kinds, const UsbDevice& dev, const uint8_t* cfg, uint16_t len, UsbNetFunction* out);
bool parse_uas(const uint8_t* cfg, uint16_t len, usr::Vec<UsbUasFunction>* out);

// Host Controller Drivers (usb/hcd/)
UsbHcd* probe_ohci_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
UsbHcd* probe_ohci_mmio(abi::IoRing& ring, uintptr_t mmio, const abi::PciDevInfo* pci = nullptr);
UsbHcd* probe_dwc2_mmio(abi::IoRing& ring, uintptr_t mmio);
UsbHcd* probe_uhci_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
UsbHcd* probe_ehci_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
UsbHcd* probe_ehci_mmio(abi::IoRing& ring, uintptr_t mmio, uint64_t size, const abi::PciDevInfo* pci = nullptr);
UsbHcd* probe_xhci_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);

} // namespace usb
