// Console multiplexer server (/dev/cons) bridging serial, HID, and fbterm
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "common/ring_client.h"
#include "parport.h"

namespace {

// Direct user-space hardware UART driver (no kernel console syscalls!).
void hw_putc_raw(const abi::ConsoleDevInfo& dev, char c) {
    constexpr uint32_t kTxSpinLimit = 100000u;
    if (dev.kind == abi::kConsole16550Mmio) {
        const auto base = static_cast<uintptr_t>(dev.mmio_va);
        if (base == 0) return;
        uint8_t lsr = 0;
        for (uint32_t s = 0; s < kTxSpinLimit; ++s) {
            lsr = *reinterpret_cast<volatile uint8_t*>(base + 5);
            if ((lsr & (1u << 5)) != 0 || lsr == 0xFFu) break;
        }
        if (lsr != 0xFFu) *reinterpret_cast<volatile uint8_t*>(base + 0) = static_cast<uint8_t>(c);
    } else if (dev.kind == abi::kConsolePl011Mmio) {
        const auto base = static_cast<uintptr_t>(dev.mmio_va);
        if (base == 0) return;
        uint32_t fr = 0;
        for (uint32_t s = 0; s < kTxSpinLimit; ++s) {
            fr = *reinterpret_cast<volatile uint32_t*>(base + 0x18);
            if ((fr & (1u << 5)) == 0 || fr == 0xFFFFFFFFu) break;
        }
        if (fr != 0xFFFFFFFFu) *reinterpret_cast<volatile uint32_t*>(base + 0x00) = static_cast<uint32_t>(static_cast<uint8_t>(c));
    } else if (dev.kind == abi::kConsoleEsccMmio) {
        const auto base = static_cast<uintptr_t>(dev.mmio_va);
        if (base == 0) return;
        uint8_t rr0 = 0;
        for (uint32_t s = 0; s < kTxSpinLimit; ++s) {
            rr0 = *reinterpret_cast<volatile uint8_t*>(base + 0x20);
            if ((rr0 & 0x04u) != 0 || rr0 == 0xFFu) break;
        }
        if (rr0 != 0xFFu) *reinterpret_cast<volatile uint8_t*>(base + 0x30) = static_cast<uint8_t>(c);
    } else if (dev.kind == abi::kConsole16550Stride256) {
        const auto base = static_cast<uintptr_t>(dev.mmio_va);
        if (base == 0) return;
        uint8_t lsr = 0;
        for (uint32_t s = 0; s < kTxSpinLimit; ++s) {
            lsr = *reinterpret_cast<volatile uint8_t*>(base + 0x500);
            if ((lsr & (1u << 5)) != 0 || lsr == 0xFFu) break;
        }
        if (lsr != 0xFFu) *reinterpret_cast<volatile uint8_t*>(base + 0x000) = static_cast<uint8_t>(c);
    }
#if defined(__i386__) || defined(__x86_64__)
    else if (dev.kind == abi::kConsoleCom1Io) {
        const uint16_t port = static_cast<uint16_t>(dev.io_port);
        if (port == 0) return;
        uint8_t lsr = 0;
        for (uint32_t s = 0; s < kTxSpinLimit; ++s) {
            asm volatile("inb %1, %0" : "=a"(lsr) : "Nd"(static_cast<uint16_t>(port + 5)));
            if ((lsr & 0x20u) != 0 || lsr == 0xFFu) break;
        }
        if (lsr != 0xFFu) asm volatile("outb %0, %1" : : "a"(static_cast<uint8_t>(c)), "Nd"(port));
    }
#endif
}

void hw_write(const abi::ConsoleDevInfo& dev, const char* s, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (s[i] == '\n') hw_putc_raw(dev, '\r');
        hw_putc_raw(dev, s[i]);
    }
}

bool hw_getc_nonblock(const abi::ConsoleDevInfo& dev, char* out) {
    if (dev.kind == abi::kConsole16550Mmio) {
        const auto base = static_cast<uintptr_t>(dev.mmio_va);
        if (base == 0) return false;
        const uint8_t lsr = *reinterpret_cast<volatile uint8_t*>(base + 5);
        if (lsr != 0xFFu && (lsr & 0x01u) != 0) {
            *out = static_cast<char>(*reinterpret_cast<volatile uint8_t*>(base + 0));
            return true;
        }
    } else if (dev.kind == abi::kConsolePl011Mmio) {
        const auto base = static_cast<uintptr_t>(dev.mmio_va);
        if (base == 0) return false;
        const uint32_t fr = *reinterpret_cast<volatile uint32_t*>(base + 0x18);
        if (fr != 0xFFFFFFFFu && (fr & (1u << 4)) == 0) {
            *out = static_cast<char>(*reinterpret_cast<volatile uint32_t*>(base + 0x00) & 0xFFu);
            return true;
        }
    } else if (dev.kind == abi::kConsoleEsccMmio) {
        const auto base = static_cast<uintptr_t>(dev.mmio_va);
        if (base == 0) return false;
        const uint8_t rr0 = *reinterpret_cast<volatile uint8_t*>(base + 0x20);
        if (rr0 != 0xFFu && (rr0 & 0x01u) != 0) {
            *out = static_cast<char>(*reinterpret_cast<volatile uint8_t*>(base + 0x30));
            return true;
        }
    } else if (dev.kind == abi::kConsole16550Stride256) {
        const auto base = static_cast<uintptr_t>(dev.mmio_va);
        if (base == 0) return false;
        const uint8_t lsr = *reinterpret_cast<volatile uint8_t*>(base + 0x500);
        if (lsr != 0xFFu && (lsr & 0x01u) != 0) {
            *out = static_cast<char>(*reinterpret_cast<volatile uint8_t*>(base + 0x000));
            return true;
        }
    }
#if defined(__i386__) || defined(__x86_64__)
    else if (dev.kind == abi::kConsoleCom1Io) {
        const uint16_t port = static_cast<uint16_t>(dev.io_port);
        if (port == 0) return false;
        uint8_t lsr = 0;
        asm volatile("inb %1, %0" : "=a"(lsr) : "Nd"(static_cast<uint16_t>(port + 5)));
        if (lsr != 0xFFu && (lsr & 0x01u) != 0) {
            uint8_t ch = 0;
            asm volatile("inb %1, %0" : "=a"(ch) : "Nd"(port));
            *out = static_cast<char>(ch);
            return true;
        }
    }
#endif
    return false;
}

void hw_enable_rx_irq(const abi::ConsoleDevInfo& dev) {
    if (dev.kind == abi::kConsole16550Mmio) {
        const auto base = static_cast<uintptr_t>(dev.mmio_va);
        *reinterpret_cast<volatile uint8_t*>(base + 1) = 0x01u; // IER: ERBFI
    } else if (dev.kind == abi::kConsolePl011Mmio) {
        const auto base = static_cast<uintptr_t>(dev.mmio_va);
        *reinterpret_cast<volatile uint32_t*>(base + 0x38) = (1u << 4); // IMSC: RXIM
    }
#if defined(__i386__) || defined(__x86_64__)
    else if (dev.kind == abi::kConsoleCom1Io) {
        const uint16_t port = static_cast<uint16_t>(dev.io_port);
        asm volatile("outb %0, %1" : : "a"(static_cast<uint8_t>(0x01)), "Nd"(static_cast<uint16_t>(port + 1)));
    }
#endif
}

void hw_configure_uart(const abi::ConsoleDevInfo& dev, uint32_t baud,
                       uint8_t data_bits = 8, uint8_t stop_bits = 1, char parity = 'n',
                       bool dtr = true, bool rts = true) {
    if (baud == 0) baud = 115200u;
    uint32_t div = 115200u / baud;
    if (div == 0) div = 1;
    if (div > 65535u) div = 65535u;
    uint8_t lcr = static_cast<uint8_t>((data_bits >= 5 && data_bits <= 8) ? (data_bits - 5u) : 3u);
    if (stop_bits == 2u) lcr |= 0x04u;
    if (parity == 'o' || parity == 'O') lcr |= 0x08u;
    else if (parity == 'e' || parity == 'E') lcr |= 0x18u;
    const uint8_t mcr = static_cast<uint8_t>(0x08u | (dtr ? 0x01u : 0x00u) | (rts ? 0x02u : 0x00u));
#if defined(__i386__) || defined(__x86_64__)
    if (dev.kind == abi::kConsoleCom1Io) {
        const uint16_t port = static_cast<uint16_t>(dev.io_port);
        asm volatile("outb %0, %1" : : "a"(static_cast<uint8_t>(0x00)), "Nd"(static_cast<uint16_t>(port + 1)));
        asm volatile("outb %0, %1" : : "a"(static_cast<uint8_t>(0x80u | lcr)), "Nd"(static_cast<uint16_t>(port + 3)));
        asm volatile("outb %0, %1" : : "a"(static_cast<uint8_t>(div & 0xFFu)), "Nd"(static_cast<uint16_t>(port + 0)));
        asm volatile("outb %0, %1" : : "a"(static_cast<uint8_t>((div >> 8) & 0xFFu)), "Nd"(static_cast<uint16_t>(port + 1)));
        asm volatile("outb %0, %1" : : "a"(lcr), "Nd"(static_cast<uint16_t>(port + 3)));
        asm volatile("outb %0, %1" : : "a"(static_cast<uint8_t>(0xC7)), "Nd"(static_cast<uint16_t>(port + 2)));
        asm volatile("outb %0, %1" : : "a"(mcr), "Nd"(static_cast<uint16_t>(port + 4)));
        asm volatile("outb %0, %1" : : "a"(static_cast<uint8_t>(0x01)), "Nd"(static_cast<uint16_t>(port + 1)));
    }
#else
    (void)dev;
    (void)div;
    (void)lcr;
    (void)mcr;
#endif
}

bool hw_probe_com_io(uint16_t port) {
#if defined(__i386__) || defined(__x86_64__)
    uint8_t lsr = 0;
    asm volatile("inb %1, %0" : "=a"(lsr) : "Nd"(static_cast<uint16_t>(port + 5)));
    if (lsr == 0xFFu) return false;
    uint8_t saved = 0, r1 = 0, r2 = 0;
    asm volatile("inb %1, %0" : "=a"(saved) : "Nd"(static_cast<uint16_t>(port + 7)));
    asm volatile("outb %0, %1" : : "a"(static_cast<uint8_t>(0x5Au)), "Nd"(static_cast<uint16_t>(port + 7)));
    asm volatile("inb %1, %0" : "=a"(r1) : "Nd"(static_cast<uint16_t>(port + 7)));
    asm volatile("outb %0, %1" : : "a"(static_cast<uint8_t>(0xA5u)), "Nd"(static_cast<uint16_t>(port + 7)));
    asm volatile("inb %1, %0" : "=a"(r2) : "Nd"(static_cast<uint16_t>(port + 7)));
    asm volatile("outb %0, %1" : : "a"(saved), "Nd"(static_cast<uint16_t>(port + 7)));
    return (r1 == 0x5Au && r2 == 0xA5u);
#else
    (void)port;
    return false;
#endif
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);

    // Claim direct hardware UART capability + console IRQ delegation.
    abi::ConsoleDevInfo dev{};
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kDevMap, 0,
                                       reinterpret_cast<uintptr_t>(&dev),
                                       sizeof(dev), 0, 100));
    const int32_t irq_ok = (dev.irq != 0)
        ? usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, dev.irq, 0, 0, 0, 106))
        : -1;

    static constexpr char kCtlPath[]   = "/dev/consctl";
    static constexpr char kPtsPath[]   = "/dev/pts";
    static constexpr char kLpPath[]    = "/dev/lp0";
    static constexpr char kLpCtlPath[] = "/dev/lp0ctl";
    static constexpr char kTtyPath[]   = "/dev/tty";
    static constexpr char kPath[]      = "/dev/cons";
    const int32_t ep_ctl = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                              reinterpret_cast<uintptr_t>(kCtlPath),
                                                              sizeof(kCtlPath) - 1, 0, 107));
    const int32_t ep_pts = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                              reinterpret_cast<uintptr_t>(kPtsPath),
                                                              sizeof(kPtsPath) - 1, 1, 108));
    const int32_t ep_lp = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                             reinterpret_cast<uintptr_t>(kLpPath),
                                                             sizeof(kLpPath) - 1, 0, 111));
    const int32_t ep_lpctl = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                                reinterpret_cast<uintptr_t>(kLpCtlPath),
                                                                sizeof(kLpCtlPath) - 1, 0, 112));
    const int32_t ep_tty = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                              reinterpret_cast<uintptr_t>(kTtyPath),
                                                              sizeof(kTtyPath) - 1, 0, 114));
    const int32_t ep = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                          reinterpret_cast<uintptr_t>(kPath),
                                                          sizeof(kPath) - 1, 0, 101));

    parport::ParPort lp0{};
    (void)parport::probe(lp0);

    // Per-port UART driver instances (/dev/ttyS0..3 and /dev/ttyS0ctl..3ctl).
    // uarts[0] is backed by the primary console UART (also aliased at /dev/cons and /dev/tty).
    constexpr size_t kRxCap = 256;
    constexpr size_t kMaxUarts = 4;
    struct UartPort {
        abi::ConsoleDevInfo dev{};
        bool     present = false;
        bool     raw = false;
        bool     dtr = true;
        bool     rts = true;
        uint32_t baud = 115200u;
        uint8_t  data_bits = 8u;
        uint8_t  stop_bits = 1u;
        char     parity = 'n';
        uint32_t fg_pid = 0;
        int32_t  ep_data = -1;
        int32_t  ep_ctl = -1;
        char     rx[kRxCap]{};
        uint32_t rx_h = 0;
        uint32_t rx_t = 0;
    };
    static UartPort uarts[kMaxUarts]{};
    uarts[0].dev = dev;
    uarts[0].present = true;

    static constexpr uint16_t kComPorts[kMaxUarts] = {0x3F8u, 0x2F8u, 0x3E8u, 0x2E8u};
    static constexpr uint32_t kComIrqs[kMaxUarts]  = {4u, 3u, 4u, 3u};
    if (dev.kind == abi::kConsoleCom1Io) {
        for (size_t i = 1; i < kMaxUarts; ++i) {
            if (kComPorts[i] == dev.io_port) continue;
            if (hw_probe_com_io(kComPorts[i])) {
                uarts[i].dev = dev;
                uarts[i].dev.io_port = kComPorts[i];
                uarts[i].dev.irq = kComIrqs[i];
                uarts[i].present = true;
                uarts[i].raw = true; // Secondary serial ports default to raw mode
                hw_configure_uart(uarts[i].dev, uarts[i].baud, uarts[i].data_bits,
                                  uarts[i].stop_bits, uarts[i].parity, uarts[i].dtr, uarts[i].rts);
            }
        }
    }

    static constexpr const char* kTtySPaths[kMaxUarts] = {
        "/dev/ttyS0", "/dev/ttyS1", "/dev/ttyS2", "/dev/ttyS3"
    };
    static constexpr const char* kTtySCtlPaths[kMaxUarts] = {
        "/dev/ttyS0ctl", "/dev/ttyS1ctl", "/dev/ttyS2ctl", "/dev/ttyS3ctl"
    };
    for (size_t i = 0; i < kMaxUarts; ++i) {
        if (!uarts[i].present) continue;
        uarts[i].ep_data = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                              reinterpret_cast<uintptr_t>(kTtySPaths[i]),
                                                              10, 0, static_cast<uint32_t>(120 + i * 2)));
        uarts[i].ep_ctl = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kServe, 0,
                                                             reinterpret_cast<uintptr_t>(kTtySCtlPaths[i]),
                                                             13, 0, static_cast<uint32_t>(121 + i * 2)));
    }

    if (irq_ok == 0) {
        hw_enable_rx_irq(uarts[0].dev);
        static constexpr char kReady[] = "[cons-srv] driving UART directly from U-mode (zero-copy SHM + IRQ delegated, /dev/ttyS0..)\n";
        hw_write(uarts[0].dev, kReady, sizeof(kReady) - 1);
    } else {
        static constexpr char kReady[] = "[cons-srv] driving UART directly from U-mode (zero-copy SHM ready, /dev/ttyS0..)\n";
        hw_write(uarts[0].dev, kReady, sizeof(kReady) - 1);
    }

    // Pseudo-terminal (PTY) pairs served at /dev/pts/{0,1}/{master,slave,ctl}.
    constexpr size_t kMaxPtys = 2;
    struct Pty {
        char     m2s[kRxCap];
        uint32_t m2s_h;
        uint32_t m2s_t;
        char     s2m[kRxCap];
        uint32_t s2m_h;
        uint32_t s2m_t;
        uint32_t fg_pid;
        bool     raw;
    };
    static Pty ptys[kMaxPtys]{};
    auto pty_eq = [](const char* a, const char* b) -> bool {
        while (*a && *b) { if (*a++ != *b++) return false; }
        return *a == '\0' && *b == '\0';
    };

    auto send_sigint = [&](UartPort& u) {
        u.rx_h = u.rx_t;
        if (u.fg_pid != 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSignal, u.fg_pid, 0, 0, abi::kSigInt, 110));
        }
    };

    auto push_rx_char = [&](UartPort& u, char c) {
        if (!u.raw) {
            if (c == 0x03) { // Ctrl-C -> SIGINT to foreground task
                send_sigint(u);
                return;
            }
            if (c == '\r') c = '\n';
            if ((c == '\b' || c == 0x7F) && u.rx_t > u.rx_h) {
                --u.rx_t;
                return;
            }
        }
        if (u.rx_t - u.rx_h < kRxCap) {
            u.rx[u.rx_t % kRxCap] = c;
            ++u.rx_t;
        }
    };

    auto drain_uart_rx = [&](UartPort& u) {
        if (!u.present) return;
        char ch = 0;
        for (uint32_t n = 0; n < 64u && hw_getc_nonblock(u.dev, &ch); ++n) {
            if (ch == 0x03 && u.fg_pid != 0) {
                hw_write(u.dev, "^C\n", 3);
                send_sigint(u);
            } else if (u.raw) {
                push_rx_char(u, ch);
            } else if (ch == 0x03) {
                hw_write(u.dev, "^C\n", 3);
                send_sigint(u);
            } else if (ch == '\r' || ch == '\n') {
                hw_write(u.dev, "\n", 1);
                push_rx_char(u, '\n');
            } else if (ch == '\b' || ch == 0x7F) {
                if (u.rx_t > u.rx_h) {
                    hw_write(u.dev, "\b \b", 3);
                    push_rx_char(u, '\b');
                }
            } else if (ch >= 0x20 && ch < 0x7F) {
                hw_putc_raw(u.dev, ch);
                push_rx_char(u, ch);
            }
        }
    };

    auto rx_has_line = [&](const UartPort& u) -> bool {
        if (u.raw) return u.rx_t != u.rx_h;
        if (u.rx_t - u.rx_h >= kRxCap) return true;
        for (uint32_t i = u.rx_h; i != u.rx_t; ++i) {
            if (u.rx[i % kRxCap] == '\n') return true;
        }
        return false;
    };

    abi::IpcMsg msg;
    for (;;) {
        // Poll UART RX on all present ports even while no task is reading so Ctrl-C
        // terminates the running foreground process immediately and secondary ports don't overrun.
        for (size_t i = 0; i < kMaxUarts; ++i) {
            if (uarts[i].present) drain_uart_rx(uarts[i]);
        }
        const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcRecv,
                                                             abi::kIpcRecvAny,
                                                             reinterpret_cast<uintptr_t>(&msg),
                                                             sizeof(msg), 0, 102));
        if (r > 0) {
            char* client_page = usr::map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len);
            if (msg.shm_id && !client_page) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id, 0, 0, abi::kErrInval, 104));
                continue;
            }
            uint32_t reply_status = abi::kErrOk;
            if (static_cast<int32_t>(msg.reserved) == ep_pts) {
                if (msg.op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
                    int32_t fid = abi::kErrNoEnt;
                    if (pty_eq(msg.data, "0/master")) fid = 1;
                    else if (pty_eq(msg.data, "0/slave")) fid = 2;
                    else if (pty_eq(msg.data, "0/ctl")) fid = 3;
                    else if (pty_eq(msg.data, "1/master")) fid = 4;
                    else if (pty_eq(msg.data, "1/slave")) fid = 5;
                    else if (pty_eq(msg.data, "1/ctl")) fid = 6;
                    reply_status = static_cast<uint32_t>(fid);
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kClose)) {
                    reply_status = abi::kErrOk;
                } else if (msg.fid >= 1 && msg.fid <= 6) {
                    const uint32_t idx = (msg.fid - 1u) / 3u;
                    const uint32_t role = (msg.fid - 1u) % 3u; // 0=master, 1=slave, 2=ctl
                    Pty& pty = ptys[idx];
                    if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                        const char* src = client_page ? client_page + msg.shm_offset : msg.data;
                        size_t n = msg.len;
                        if (role == 0) { // master write -> slave RX through line discipline
                            for (size_t i = 0; i < n; ++i) {
                                char c = src[i];
                                if (!pty.raw) {
                                    if (c == 0x03) {
                                        pty.m2s_h = pty.m2s_t;
                                        if (pty.fg_pid != 0) {
                                            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSignal, pty.fg_pid,
                                                                               0, 0, abi::kSigInt, 111));
                                        }
                                        continue;
                                    }
                                    if (c == '\r') c = '\n';
                                    if (c == '\b' || c == 0x7F) {
                                        if (pty.m2s_t > pty.m2s_h) --pty.m2s_t;
                                        continue;
                                    }
                                }
                                if (pty.m2s_t - pty.m2s_h < kRxCap) {
                                    pty.m2s[pty.m2s_t % kRxCap] = c;
                                    ++pty.m2s_t;
                                }
                            }
                        } else if (role == 1) { // slave write -> master RX
                            for (size_t i = 0; i < n; ++i) {
                                if (pty.s2m_t - pty.s2m_h < kRxCap) {
                                    pty.s2m[pty.s2m_t % kRxCap] = src[i];
                                    ++pty.s2m_t;
                                }
                            }
                        } else { // ctl write: "reset", "rawon", "rawoff", or "fg <pid>"
                            if (n >= 5 && src[0] == 'r' && src[1] == 'e' && src[2] == 's' && src[3] == 'e' && src[4] == 't') {
                                pty.m2s_h = pty.m2s_t = 0;
                                pty.s2m_h = pty.s2m_t = 0;
                                pty.fg_pid = 0;
                                pty.raw = false;
                            } else if (n >= 5 && src[0] == 'r' && src[1] == 'a' && src[2] == 'w' && src[3] == 'o' && src[4] == 'n') {
                                pty.raw = true;
                            } else if (n >= 6 && src[0] == 'r' && src[1] == 'a' && src[2] == 'w' && src[3] == 'o' && src[4] == 'f' && src[5] == 'f') {
                                pty.raw = false;
                            } else if (n > 3 && src[0] == 'f' && src[1] == 'g' && src[2] == ' ') {
                                uint32_t pid = 0;
                                for (size_t i = 3; i < n && src[i] >= '0' && src[i] <= '9'; ++i) {
                                    pid = pid * 10u + static_cast<uint32_t>(src[i] - '0');
                                }
                                pty.fg_pid = pid;
                            }
                        }
                        reply_status = static_cast<uint32_t>(n);
                    } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
                        char* dst = client_page;
                        if (msg.shm_id == 0 || !dst) {
                            reply_status = static_cast<uint32_t>(abi::kErrInval);
                        } else {
                            size_t got = 0;
                            if (role == 0) { // master read <- slave TX (s2m)
                                while (got < msg.len && pty.s2m_h != pty.s2m_t) {
                                    dst[msg.shm_offset + got] = pty.s2m[pty.s2m_h % kRxCap];
                                    ++pty.s2m_h;
                                    ++got;
                                }
                            } else if (role == 1) { // slave read <- master TX (m2s)
                                if (pty.raw) {
                                    while (got < msg.len && pty.m2s_h != pty.m2s_t) {
                                        dst[msg.shm_offset + got] = pty.m2s[pty.m2s_h % kRxCap];
                                        ++pty.m2s_h;
                                        ++got;
                                    }
                                } else {
                                    bool has_nl = (pty.m2s_t - pty.m2s_h >= kRxCap);
                                    for (uint32_t i = pty.m2s_h; i != pty.m2s_t && !has_nl; ++i) {
                                        if (pty.m2s[i % kRxCap] == '\n') has_nl = true;
                                    }
                                    if (has_nl) {
                                        while (got < msg.len && pty.m2s_h != pty.m2s_t) {
                                            const char c = pty.m2s[pty.m2s_h % kRxCap];
                                            ++pty.m2s_h;
                                            dst[msg.shm_offset + got] = c;
                                            ++got;
                                            if (c == '\n') break;
                                        }
                                    }
                                }
                            } else { // ctl read
                                char st[32];
                                size_t p = 0;
                                p = usr::append_str(st, p, "pty=");
                                p = usr::append_uint(st, p, idx);
                                p = usr::append_str(st, p, " fg=");
                                p = usr::append_uint(st, p, pty.fg_pid);
                                got = (p < msg.len) ? p : msg.len;
                                for (size_t i = 0; i < got; ++i) dst[msg.shm_offset + i] = st[i];
                            }
                            if (got < msg.len) dst[msg.shm_offset + got] = '\0';
                            reply_status = static_cast<uint32_t>(got);
                        }
                    }
                }
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id,
                                                   0, 0, reply_status, 103));
                continue;
            } else {
                // Match /dev/consctl or /dev/ttyS<0..3>ctl
                int32_t ctl_u = -1;
                if (static_cast<int32_t>(msg.reserved) == ep_ctl) ctl_u = 0;
                else {
                    for (size_t i = 0; i < kMaxUarts; ++i) {
                        if (uarts[i].present && static_cast<int32_t>(msg.reserved) == uarts[i].ep_ctl) {
                            ctl_u = static_cast<int32_t>(i);
                            break;
                        }
                    }
                }
                if (ctl_u >= 0) {
                    UartPort& u = uarts[ctl_u];
                    if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                        const char* src = client_page ? client_page + msg.shm_offset : msg.data;
                        size_t n = msg.len;
                        if (!client_page && n > sizeof(msg.data)) {
                            n = sizeof(msg.data);
                        }
                        if (n > 7 && src[0] == 'i' && src[1] == 'n' && src[2] == 'j' &&
                            src[3] == 'e' && src[4] == 'c' && src[5] == 't' && src[6] == ' ') {
                            for (size_t i = 7; i < n; ++i) push_rx_char(u, src[i]);
                            reply_status = static_cast<uint32_t>(n);
                        } else if (n >= 5 && src[0] == 'r' && src[1] == 'a' && src[2] == 'w' &&
                                   src[3] == 'o' && src[4] == 'n') {
                            u.raw = true;
                            reply_status = static_cast<uint32_t>(n);
                        } else if (n >= 6 && src[0] == 'r' && src[1] == 'a' && src[2] == 'w' &&
                                   src[3] == 'o' && src[4] == 'f' && src[5] == 'f') {
                            u.raw = false;
                            reply_status = static_cast<uint32_t>(n);
                        } else if (n >= 5 && src[0] == 'c' && src[1] == 't' && src[2] == 'r' &&
                                   src[3] == 'l' && src[4] == 'c') {
                            send_sigint(u);
                            reply_status = static_cast<uint32_t>(n);
                        } else if (n > 3 && src[0] == 'f' && src[1] == 'g' && src[2] == ' ') {
                            uint32_t pid = 0;
                            for (size_t i = 3; i < n && src[i] >= '0' && src[i] <= '9'; ++i) {
                                pid = pid * 10u + static_cast<uint32_t>(src[i] - '0');
                            }
                            u.fg_pid = pid;
                            reply_status = static_cast<uint32_t>(n);
                        } else if (n > 5 && src[0] == 'b' && src[1] == 'a' && src[2] == 'u' &&
                                   src[3] == 'd' && src[4] == ' ') {
                            uint32_t b = 0;
                            for (size_t i = 5; i < n && src[i] >= '0' && src[i] <= '9'; ++i) {
                                b = b * 10u + static_cast<uint32_t>(src[i] - '0');
                            }
                            if (b >= 300u && b <= 115200u) {
                                u.baud = b;
                                hw_configure_uart(u.dev, u.baud, u.data_bits, u.stop_bits, u.parity, u.dtr, u.rts);
                            }
                            reply_status = static_cast<uint32_t>(n);
                        } else if (n >= 7 && src[0] == 'f' && src[1] == 'm' && src[2] == 't' && src[3] == ' ') {
                            // e.g. "fmt 8n1", "fmt 7e1", "fmt 8o2"
                            const char db = src[4], pa = src[5], sb = src[6];
                            if (db >= '5' && db <= '8' &&
                                (pa == 'n' || pa == 'e' || pa == 'o' || pa == 'N' || pa == 'E' || pa == 'O') &&
                                (sb == '1' || sb == '2')) {
                                u.data_bits = static_cast<uint8_t>(db - '0');
                                u.parity = (pa >= 'A' && pa <= 'Z') ? static_cast<char>(pa - 'A' + 'a') : pa;
                                u.stop_bits = static_cast<uint8_t>(sb - '0');
                                hw_configure_uart(u.dev, u.baud, u.data_bits, u.stop_bits, u.parity, u.dtr, u.rts);
                            }
                            reply_status = static_cast<uint32_t>(n);
                        } else if (n >= 5 && src[0] == 'd' && src[1] == 't' && src[2] == 'r' && src[3] == ' ') {
                            u.dtr = (src[4] != '0');
                            hw_configure_uart(u.dev, u.baud, u.data_bits, u.stop_bits, u.parity, u.dtr, u.rts);
                            reply_status = static_cast<uint32_t>(n);
                        } else if (n >= 5 && src[0] == 'r' && src[1] == 't' && src[2] == 's' && src[3] == ' ') {
                            u.rts = (src[4] != '0');
                            hw_configure_uart(u.dev, u.baud, u.data_bits, u.stop_bits, u.parity, u.dtr, u.rts);
                            reply_status = static_cast<uint32_t>(n);
                        } else if (ctl_u == 0 && n >= 5 && src[0] == 'c' && src[1] == 'o' && src[2] == 'm' &&
                                   src[3] == ' ' && src[4] >= '1' && src[4] <= '4') {
                            const uint32_t cidx = static_cast<uint32_t>(src[4] - '1');
                            if (u.dev.kind == abi::kConsoleCom1Io) {
                                u.dev.io_port = kComPorts[cidx];
                                u.dev.irq = kComIrqs[cidx];
                                hw_configure_uart(u.dev, u.baud, u.data_bits, u.stop_bits, u.parity, u.dtr, u.rts);
                            }
                            reply_status = static_cast<uint32_t>(n);
                        }
                    } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
                        char* base = client_page;
                        if (msg.shm_id == 0 || !base) {
                            reply_status = static_cast<uint32_t>(abi::kErrInval);
                        } else {
                            char st[96];
                            size_t pos = 0;
                            pos = usr::append_str(st, pos, u.raw ? "mode=raw fg=" : "mode=cooked fg=");
                            pos = usr::append_uint(st, pos, u.fg_pid);
                            pos = usr::append_str(st, pos, " baud=");
                            pos = usr::append_uint(st, pos, u.baud);
                            pos = usr::append_str(st, pos, " fmt=");
                            st[pos++] = static_cast<char>('0' + u.data_bits);
                            st[pos++] = u.parity;
                            st[pos++] = static_cast<char>('0' + u.stop_bits);
                            if (u.dev.kind == abi::kConsoleCom1Io) {
                                pos = usr::append_str(st, pos, " port=0x");
                                static constexpr char kHex[] = "0123456789abcdef";
                                const uint16_t p = static_cast<uint16_t>(u.dev.io_port);
                                if (p >= 0x1000u) st[pos++] = kHex[(p >> 12) & 0xFu];
                                st[pos++] = kHex[(p >> 8) & 0xFu];
                                st[pos++] = kHex[(p >> 4) & 0xFu];
                                st[pos++] = kHex[p & 0xFu];
                            }
                            const size_t n = pos < msg.len ? pos : msg.len;
                            for (size_t i = 0; i < n; ++i) base[msg.shm_offset + i] = st[i];
                            if (n < msg.len) base[msg.shm_offset + n] = '\0';
                            reply_status = static_cast<uint32_t>(n);
                        }
                    }
                    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id,
                                                       0, 0, reply_status, 103));
                    continue;
                }
            }
            if (static_cast<int32_t>(msg.reserved) == ep_lp ||
                static_cast<int32_t>(msg.reserved) == ep_lpctl) {
                const bool is_ctl = (static_cast<int32_t>(msg.reserved) == ep_lpctl);
                if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
                    if (msg.file_offset > 0) {
                        reply_status = 0u;
                    } else if (msg.shm_id == 0 || !client_page || msg.shm_offset > 4096u || msg.len > 4096u - msg.shm_offset) {
                        reply_status = static_cast<uint32_t>(abi::kErrInval);
                    } else {
                        char* base = client_page;
                        char st[128];
                        size_t pos = 0;
                        const uint8_t sr = parport::status(lp0);
                        pos = usr::append_str(st, pos, "port=0x");
                        static constexpr char kHex[] = "0123456789abcdef";
                        st[pos++] = kHex[(lp0.io_base >> 8) & 0xFu];
                        st[pos++] = kHex[(lp0.io_base >> 4) & 0xFu];
                        st[pos++] = kHex[lp0.io_base & 0xFu];
                        pos = usr::append_str(st, pos, " present=");
                        pos = usr::append_uint(st, pos, lp0.present ? 1u : 0u);
                        pos = usr::append_str(st, pos, " status=0x");
                        st[pos++] = kHex[(sr >> 4) & 0xFu];
                        st[pos++] = kHex[sr & 0xFu];
                        pos = usr::append_str(st, pos, " busy=");
                        pos = usr::append_uint(st, pos, (sr & parport::kStatNotBusy) ? 0u : 1u);
                        pos = usr::append_str(st, pos, " paperout=");
                        pos = usr::append_uint(st, pos, (sr & parport::kStatPaperOut) ? 1u : 0u);
                        pos = usr::append_str(st, pos, " select=");
                        pos = usr::append_uint(st, pos, (sr & parport::kStatSelect) ? 1u : 0u);
                        pos = usr::append_str(st, pos, " tx=");
                        pos = usr::append_uint(st, pos, lp0.tx_bytes);
                        st[pos++] = '\n';
                        const size_t n = pos < msg.len ? pos : msg.len;
                        for (size_t i = 0; i < n; ++i) base[msg.shm_offset + i] = st[i];
                        if (n < msg.len) base[msg.shm_offset + n] = '\0';
                        reply_status = static_cast<uint32_t>(n);
                    }
                } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
                    const char* src = client_page ? client_page + msg.shm_offset : msg.data;
                    size_t n = msg.len;
                    if (!client_page && n > sizeof(msg.data)) {
                        n = sizeof(msg.data);
                    }
                    if (!lp0.present) {
                        reply_status = static_cast<uint32_t>(abi::kErrNoEnt);
                    } else if (is_ctl) {
                        if ((n >= 5 && src[0] == 'r' && src[1] == 'e' && src[2] == 's' && src[3] == 'e' && src[4] == 't') ||
                            (n >= 4 && src[0] == 'i' && src[1] == 'n' && src[2] == 'i' && src[3] == 't')) {
                            parport::reset(lp0);
                        } else if (n >= 5 && src[0] == 'r' && src[1] == 'a' && src[2] == 'w' && src[3] == ' ') {
                            uint8_t v = 0;
                            for (size_t i = 4; i < n; ++i) {
                                const char c = src[i];
                                if (c >= '0' && c <= '9') v = static_cast<uint8_t>((v << 4) | (c - '0'));
                                else if (c >= 'a' && c <= 'f') v = static_cast<uint8_t>((v << 4) | (10 + c - 'a'));
                                else if (c >= 'A' && c <= 'F') v = static_cast<uint8_t>((v << 4) | (10 + c - 'A'));
                                else break;
                            }
                            parport::write_raw(lp0, v);
                        }
                        reply_status = static_cast<uint32_t>(n);
                    } else if (n > 0) {
                        const size_t sent = parport::write_spp(lp0, reinterpret_cast<const uint8_t*>(src), n);
                        reply_status = static_cast<uint32_t>(sent);
                    }
                }
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id,
                                                   0, 0, reply_status, 113));
                continue;
            }
            (void)ep;
            (void)ep_tty;
            size_t data_u = 0;
            for (size_t i = 1; i < kMaxUarts; ++i) {
                if (uarts[i].present && static_cast<int32_t>(msg.reserved) == uarts[i].ep_data) {
                    data_u = i;
                    break;
                }
            }
            UartPort& u = uarts[data_u];
            if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
                if (msg.shm_id == 0 || !client_page || msg.shm_offset > 4096u || msg.len > 4096u - msg.shm_offset) {
                    reply_status = static_cast<uint32_t>(abi::kErrInval);
                } else {
                    drain_uart_rx(u);
                    if (data_u == 0 && msg.file_offset == 1 && !rx_has_line(u)) {
                        // Bounded interactive wait: avoid blocking indefinitely in kIrqWait so
                        // concurrent console/PTY/consctl IPCs never deadlock if UART IRQ is silent.
                        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 5u, 108));
                        drain_uart_rx(u);
                        if (irq_ok == 0) {
                            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqPoll, u.dev.irq, 0, 0, 0, 109));
                        }
                    }
                    size_t got = 0;
                    char* base = client_page;
                    if (rx_has_line(u)) {
                        while (got < msg.len && u.rx_h != u.rx_t) {
                            const char c = u.rx[u.rx_h % kRxCap];
                            ++u.rx_h;
                            base[msg.shm_offset + got] = c;
                            ++got;
                            if (!u.raw && c == '\n') break;
                        }
                        if (got < msg.len) {
                            base[msg.shm_offset + got] = '\0';
                        }
                    } else if (msg.len > 0) {
                        base[msg.shm_offset] = '\0';
                    }
                    reply_status = static_cast<uint32_t>(got);
                }
            } else {
                const char* src = client_page ? client_page + msg.shm_offset : msg.data;
                size_t n = msg.len;
                if (!client_page && n > sizeof(msg.data)) {
                    n = sizeof(msg.data);
                }
                if (u.raw && data_u != 0) {
                    for (size_t i = 0; i < n; ++i) hw_putc_raw(u.dev, src[i]);
                } else {
                    hw_write(u.dev, src, n);
                }
                reply_status = static_cast<uint32_t>(n);
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id,
                                               0, 0, reply_status, 104));
        } else {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 115));
        }
    }
}
