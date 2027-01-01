// HID input multiplexer server exposing /dev/kbd and /dev/mouse
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/input.h"
#include "abi/platform.h"
#include "display_idle.h"
#include "abi/modinfo.h"
#include "common/open_files.h"
#include "common/ready_files.h"
#include "common/brightness.h"
#include "common/cmdline.h"
#include "common/klog.h"
#include "common/pm_hook.h"
#include "common/ring_client.h"
#include "common/terminal_input.h"
#include "drivers/hid_drv.h"

KRNL_MOD_NAME("hid-srv");
KRNL_MOD_ROLE("hid");
KRNL_MATCH_ISA("PNP0303");
KRNL_MATCH_ISA("PNP0F13");
KRNL_MATCH_ACPI("PNP0C50");
KRNL_MATCH_ACPI("ACPI0C50");
KRNL_MATCH_DT("adc-keys");
KRNL_MATCH_DT("rk-gamepad");

namespace {

usr::ShmVaMap g_shm;

// Do not send Synaptics extension commands to arbitrary PS/2 mice.
// The driver also verifies the device identity before changing modes.
void start_pad(abi::IoRing& ring, const hid::EventSink& sink) {
    usr::Vec<char> devices;
    if (!usr::read_all(ring, "/dev/acpi/devices", devices)) return;
    constexpr char elan[] = " hid=LEN2141 ", pad[] = " hid=SYN3027 ", clickpad[] = " hid=SYN3098 ";
    for (size_t i = 0; i + sizeof(pad) - 1 <= devices.size(); ++i) {
        if (!__builtin_memcmp(devices.data() + i, elan, sizeof(elan) - 1))
            return hid::start_elan(sink);
        if (!__builtin_memcmp(devices.data() + i, pad, sizeof(pad) - 1))
            return hid::start_syn3027(ring, sink);
        if (!__builtin_memcmp(devices.data() + i, clickpad, sizeof(clickpad) - 1)) {
            if (hid::probe_synaptics(sink) == 0) (void)hid::syn_trial(ring, sink, false, true);
            return;
        }
    }
}

char* map_client_shm(abi::IoRing& ring, uint32_t shm_id, uint32_t off, uint32_t len) {
    if (off > 4096u || len > 4096u - off) return nullptr;
    return g_shm.slice(ring, shm_id, off, len);
}

template <size_t N>
struct EventQueue {
    abi::InputEvent buf[N]{};
    // Only the exclusive open may consume events until its last close.
    uint32_t owner = 0;
    bool readable(uint32_t fid) const { return !owner || owner == fid; }

    size_t head = 0;
    size_t tail = 0;

    void push(const abi::InputEvent& ev) {
        const size_t next = (tail + 1) % N;
        if (next == head) return; // Drop on overflow
        buf[tail] = ev;
        tail = next;
    }

    size_t pop_bytes(char* dst, size_t max_bytes) {
        size_t written = 0;
        while (head != tail && written + sizeof(abi::InputEvent) <= max_bytes) {
            const auto* src = reinterpret_cast<const char*>(&buf[head]);
            for (size_t i = 0; i < sizeof(abi::InputEvent); ++i) dst[written + i] = src[i];
            written += sizeof(abi::InputEvent);
            head = (head + 1) % N;
        }
        return written;
    }

    size_t count() const { return (tail + N - head) % N; }
};

struct HidState {
    hid::DisplayIdle display;
    EventQueue<64> kbd;
    EventQueue<64> mouse;
    EventQueue<16> media;
    uint32_t key_presses = 0;
    bool mute_down = false;
    abi::InputEvent held_key{};
};

void sink_push_kbd(void* ctx, const abi::InputEvent& ev) {
    auto& state = *static_cast<HidState*>(ctx);
    if (ev.value == 1) ++state.key_presses;
    state.display.input(ev);
    if (hid::speaker_key(ev.code) || hid::brightness_direction(ev.code)) {
        if (ev.value == 1 && (ev.code != hid::kSpeakerMute || !state.mute_down)) state.media.push(ev);
        if (ev.code == hid::kSpeakerMute) state.mute_down = ev.value != 0;
        return;
    }
    if (ev.value == 1) state.held_key = ev;
    else if (ev.value == 0 && (ev.code == state.held_key.code || ev.mods != state.held_key.mods)) state.held_key = {};
    state.kbd.push(ev);
}

void sink_push_mouse(void* ctx, const abi::InputEvent& ev) {
    auto& state = *static_cast<HidState*>(ctx);
    state.display.input(ev);
    state.mouse.push(ev);
}

bool parse_hex_byte(const char* s, size_t len, size_t* pos, uint8_t* out) {
    while (*pos < len && s[*pos] == ' ') ++(*pos);
    uint32_t v = 0;
    int digs = 0;
    while (*pos < len && digs < 2) {
        const char c = s[*pos];
        uint32_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + c - 'A');
        else break;
        v = (v << 4) | d;
        ++(*pos);
        ++digs;
    }
    if (digs == 0) return false;
    *out = static_cast<uint8_t>(v);
    return true;
}

bool starts_with(const char* s, size_t len, const char* pre) {
    size_t i = 0;
    while (pre[i] != '\0') {
        if (i >= len || s[i] != pre[i]) return false;
        ++i;
    }
    return true;
}

} // namespace

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t /*task_id*/) {
    abi::IoRing ring;
    usr::ring_init(ring);
    usr::init_heap(&ring);

    hid::HidDev* drv = hid::probe_hid(ring);
    hid::GameportDev* gp = hid::probe_gameport_isa(ring);
    HidState state{};
    hid::EventSink sink{sink_push_kbd, sink_push_mouse, &state, false};

    if (drv && drv->ps2_aux) start_pad(ring, sink);

    static constexpr char kKbdPath[]   = "/dev/kbd";
    static constexpr char kMousePath[] = "/dev/mouse";
    static constexpr char kCtlPath[]   = "/dev/hidctl";

    const int32_t ep_ctl = usr::ring_call(ring, usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kCtlPath), sizeof(kCtlPath) - 1, 0, 100));
    const int32_t ep_kbd = usr::ring_call(ring, usr::with_mode(usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kKbdPath), sizeof(kKbdPath) - 1, abi::kServePoll | abi::kServeOpenNotify, 101), 0660, abi::kGidInput));
    const int32_t ep_mouse = usr::ring_call(ring, usr::with_mode(usr::make_sqe(
        abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kMousePath), sizeof(kMousePath) - 1, abi::kServePoll | abi::kServeOpenNotify, 102), 0660, abi::kGidInput));
    int32_t ep_js = -1;
    if (gp) {
        static constexpr char kJsPath[] = "/dev/js0";
        ep_js = usr::ring_call(ring, usr::with_mode(usr::make_sqe(
            abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kJsPath), sizeof(kJsPath) - 1, 0, 103), 0660, abi::kGidInput));
    }
    usr::PmHook pm;
    (void)pm.init(ring, "50-hid");

    usr::ReadyFiles polled;
    struct Reader { bool used = false; };
    usr::OpenFiles<Reader> readers;
    const auto events_of = [&](uint32_t endpoint, uint32_t fid) -> uint32_t {
        const auto& queue = static_cast<int32_t>(endpoint) == ep_kbd ? state.kbd : state.mouse;
        return queue.readable(fid) && queue.count() ? abi::kPollIn : 0u;
    };
    abi::IpcMsg msg{};
    const bool hw_poll = (drv && drv->hw_present && drv->poll_hw);
    // The display can change owners after HID starts. Only fall back to
    // the GPU on a busy panel, and wake through the same open control file.
    const int32_t probe = hw_poll ? usr::console_panel(ring, abi::kPanelProbe) : abi::kErrNotImpl;
    const bool have_panel = probe == 0 || probe == abi::kErrBusy;
    int32_t gpu_panel = -1;
    const auto set_dark = [&](bool dark) {
        if (dark) {
            const int32_t rc = usr::console_panel(ring, abi::kPanelBlank);
            if (rc != abi::kErrBusy) return rc == 0;
            gpu_panel = usr::p9_open(ring, "/dev/fb0/ctl", abi::kOpenWrite);
            if (gpu_panel < 0) return false;
            if (usr::gpu_panel_request(ring, gpu_panel, true) == 0) return true;
        } else {
            if (gpu_panel < 0) return usr::console_panel(ring, abi::kPanelWake) == 0;
            const int32_t rc = usr::gpu_panel_request(ring, gpu_panel, false);
            // The kernel restores the light on GPU driver exit.
            if (rc != 0 && rc != abi::kErrReset && rc != abi::kErrBadFd) return false;
        }
        (void)usr::close(ring, gpu_panel);
        gpu_panel = -1;
        return !dark;
    };
    usr::PmHook scanout;
    if (probe == 0) (void)scanout.init(ring, "51-scanout");
    uint32_t configurations = 0;
    bool keyboard = false, stream = false, pointer = false, elan = false;
    auto& idle = state.display;
    if (have_panel) {
        usr::Vec<char> cmdline;
        const char* value;
        size_t len;
        if (usr::read_cmdline(ring, cmdline) && usr::cmdline_value(cmdline.data(), "panel.blank=", value, len))
            (void)idle.configure(value, len);
    }
    uint32_t kbd_clients = 0, mouse_clients = 0;
    int32_t consctl_fd = -1;
    const auto forward_to_cons = [&]() {
        if (kbd_clients != 0 || state.kbd.count() == 0) return;
        if (consctl_fd < 0) consctl_fd = usr::p9_open(ring, "/dev/consctl", abi::kOpenWrite);
        char buf[7 + 64] = {'i', 'n', 'j', 'e', 'c', 't', ' '};
        size_t n = 0;
        auto emit = [&](const char* seq, size_t slen) {
            if (n + slen > 64u) return;
            for (size_t i = 0; i < slen; ++i) buf[7u + n++] = seq[i];
        };
        abi::InputEvent ev{};
        while (n + 4u <= 64u && state.kbd.pop_bytes(reinterpret_cast<char*>(&ev), sizeof(ev)) == sizeof(ev)) {
            if (ev.value != 1) continue;
            if (const char* seq = usr::terminal_key_sequence(ev))
                emit(seq, usr::cstr_len(seq));
            else if (ev.ascii)
                buf[7u + n++] = usr::terminal_ascii(ev);
        }
        if (n > 0 && consctl_fd >= 0) {
            (void)usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(consctl_fd),
                                                     reinterpret_cast<uintptr_t>(buf), 7u + n, 0, 106));
        }
    };
    for (;;) {
        // Finish the input request before calling another service.
        abi::InputEvent key{};
        while (state.media.pop_bytes(reinterpret_cast<char*>(&key), sizeof(key))) {
            if (const int direction = hid::brightness_direction(key.code)) {
                usr::step_brightness(ring, direction);
                continue;
            }
            const char* cmd = key.code == hid::kSpeakerMute ? "toggle" :
                              key.code == hid::kVolumeDown ? "quieter" : "louder";
            const int32_t fd = usr::p9_open(ring, "/dev/snd/controlC0", abi::kOpenWrite);
            if (fd >= 0) {
                (void)usr::write(ring, fd, cmd, usr::cstr_len(cmd));
                (void)usr::close(ring, fd);
            }
        }
        abi::Sqe recv = usr::make_sqe(abi::OpCode::kIpcRecv, abi::kIpcRecvAny, reinterpret_cast<uintptr_t>(&msg), sizeof(msg), 0, 104);
        if (hw_poll) {
            if (drv->event) {
                recv.op_flags |= abi::kIpcRecvWakeFutex;
                recv.aux[2] = reinterpret_cast<uintptr_t>(drv->event);
                recv.offset = drv->arm(drv);
            }
            drv->poll_hw(drv, ring, sink);
            forward_to_cons();
            if (state.media.count()) continue;
            if (drv->poll_ms) { // the driver sees by itself which interrupts arrive
                recv.op_flags |= abi::kIpcRecvTimeout;
                recv.aux[1] = drv->poll_ms;
            } else {
                recv.op_flags |= abi::kIpcRecvWakeIrq;
                recv.aux[0] = abi::kIrqAny;
            }
        }
        // Joystick reads sample directly. Only keyboard readers need periodic events.
        if (kbd_clients && gp && gp->poll) {
            const bool activity = idle.activity;
            gp->poll(gp, sink);
            idle.activity = activity; // gameport buttons can also emit terminal keys
            if (!(recv.op_flags & abi::kIpcRecvTimeout) || recv.aux[1] > 20u) {
                recv.op_flags |= abi::kIpcRecvTimeout;
                recv.aux[1] = 20u;
            }
        }
        // Share the driver's wait. Queues, remote output and status reads do not restart the timer.
        if (have_panel && (idle.seconds || idle.dark)) {
            uint64_t sec;
            uint32_t ns;
            if (usr::clock_monotonic(ring, &sec, &ns)) {
                const uint32_t delay = idle.update(sec * 1000 + ns / 1000000, set_dark);
                if (delay && (!(recv.op_flags & abi::kIpcRecvTimeout) || delay < recv.aux[1])) {
                    recv.op_flags |= abi::kIpcRecvTimeout;
                    recv.aux[1] = delay;
                }
            }
        }
        polled.update(ring, events_of);
        const int32_t r = usr::ipc_recv(ring, recv);
        if (r <= 0) continue;
        if (probe == 0 && scanout.handle_checked(ring, msg,
                [] { return 0; }, [] { return 0; },
                [&]() -> int32_t {
                    const int32_t start = usr::console_panel(ring, abi::kPanelFrame);
                    if (start == abi::kErrBusy) return abi::kErrNotImpl; // GPU takeover
                    if (start < 0) return start;
                    for (int i = 0; i < 5; ++i) {
                        usr::sleep_ms(ring, 20);
                        const int32_t next = usr::console_panel(ring, abi::kPanelFrame);
                        if (next == abi::kErrBusy) return abi::kErrNotImpl; // GPU takeover
                        if (next < 0) return next;
                        if (next != start) return abi::kErrOk;
                    }
                    return abi::kErrIo;
                }, [&] { return usr::console_panel(ring, abi::kPanelWake); })) continue;
        if (pm.handle_checked(
                ring, msg,
                [&]() -> int32_t {
                    if (idle.dark && !set_dark(false)) return abi::kErrIo;
                    idle.dark = false;
                    idle.activity = true;
                    state.held_key = {};
                    const auto* aux = drv ? drv->ps2_aux : nullptr;
                    configurations = aux ? aux->configurations : 0;
                    keyboard = aux && aux->keyboard_ack;
                    stream = aux && aux->ack && aux->stream_ack;
                    pointer = aux && aux->trial.active && aux->trial.pointer;
                    elan = aux && aux->elan;
                    if (drv && drv->suspend) drv->suspend(drv, ring);
                    usr::KlogLine(ring).s("hid-srv: pm suspended");
                    return abi::kErrOk;
                },
                [&]() -> int32_t {
                    if (drv && drv->resume) {
                        drv->resume(drv, ring);
                        if (drv->ps2_aux) start_pad(ring, sink);
                    }
                    if (have_panel) (void)usr::console_panel(ring, abi::kPanelWake);
                    usr::KlogLine(ring).s("hid-srv: pm resumed");
                    return abi::kErrOk;
                },
                [&]() -> int32_t {
                    if (!keyboard && !stream && !pointer && !elan) return abi::kErrNotImpl;
                    const auto* aux = drv->ps2_aux;
                    if (!aux || aux->configurations == configurations) return abi::kErrIo;
                    if (keyboard && !aux->keyboard_ack) return abi::kErrIo;
                    if (stream && !(aux->ack && aux->stream_ack)) return abi::kErrIo;
                    if (pointer && !(aux->trial.active && aux->trial.pointer && aux->stream_ack))
                        return abi::kErrIo;
                    if (elan && !aux->elan) return abi::kErrIo;
                    return abi::kErrOk;
                },
                [&]() -> int32_t {
                    if (!drv || !hid::retry_ps2(ring, drv->ps2_aux)) return abi::kErrNotImpl;
                    start_pad(ring, sink);
                    return abi::kErrOk;
                })) {
            continue;
        }
        if (hw_poll) {
            drv->poll_hw(drv, ring, sink);
            forward_to_cons();
        }

        const int32_t ep = static_cast<int32_t>(usr::msg_endpoint(msg));
        if (msg.op == static_cast<uint32_t>(abi::OpCode::kPoll)) {
            polled.add(ring, msg, events_of(usr::msg_endpoint(msg), msg.fid));
            continue;
        }
        const bool input = ep == ep_kbd || ep == ep_mouse;
        auto& queue = ep == ep_kbd ? state.kbd : state.mouse;
        if (input && msg.op == static_cast<uint32_t>(abi::OpCode::kClose)) {
            // The kernel sends this notification on the last reference, also on exit.
            polled.closed(msg);
            readers.close(msg.fid);
            if (ep == ep_kbd && kbd_clients > 0) --kbd_clients;
            if (ep == ep_mouse && mouse_clients) sink.pointer_open = --mouse_clients != 0;
            if (queue.owner == msg.fid) {
                queue.owner = 0;
                queue.head = queue.tail; // Do not deliver leftover input to the terminal.
            }
            continue;
        }
        int32_t reply_code = 0;
        if (input && msg.op == static_cast<uint32_t>(abi::OpCode::kOpen)) {
            const bool exclusive = (msg.file_offset & abi::kOpenExclusive) != 0;
            if (exclusive && queue.owner) {
                reply_code = abi::kErrBusy;
            } else if (const int32_t slot = readers.free_slot(); slot >= 0) {
                readers[slot].used = true;
                reply_code = slot + 1;
                if (exclusive) queue.owner = static_cast<uint32_t>(reply_code);
                if (ep == ep_kbd) ++kbd_clients;
                else { ++mouse_clients; sink.pointer_open = true; }
            } else {
                reply_code = abi::kErrNoMem;
            }
            polled.update(ring, events_of);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIpcReply, msg.req_id, 0, 0,
                                               static_cast<uint32_t>(reply_code), 105));
            continue;
        }
        char* buf = nullptr;
        if (msg.shm_id != 0) {
            buf = map_client_shm(ring, msg.shm_id, msg.shm_offset, msg.len);
            if (!buf) {
                usr::ring_call(ring, usr::make_sqe(
                    abi::OpCode::kIpcReply, msg.req_id, 0, 0, static_cast<uint32_t>(abi::kErrInval), 105));
                continue;
            }
        } else {
            if (msg.len > sizeof(msg.data)) msg.len = sizeof(msg.data);
            buf = msg.data;
        }

        if (msg.op == static_cast<uint32_t>(abi::OpCode::kRead)) {
            if (msg.shm_id == 0 || !buf) {
                reply_code = abi::kErrInval;
            } else if (ep == ep_kbd && msg.file_offset == abi::kKbdHeldKeyOffset) {
                if (state.kbd.readable(msg.fid) && state.held_key.type && msg.len >= sizeof(state.held_key)) {
                    __builtin_memcpy(buf, &state.held_key, sizeof(state.held_key));
                    reply_code = sizeof(state.held_key);
                }
            } else if (input && buf) {
                const size_t n = queue.readable(msg.fid) ? queue.pop_bytes(buf, msg.len) : 0;
                if (n == 0) {
                    for (size_t i = 0; i < msg.len; ++i) buf[i] = 0;
                }
                reply_code = static_cast<int32_t>(n);
            } else if (ep == ep_js && gp && buf) {
                const bool activity = idle.activity;
                if (gp->poll) gp->poll(gp, sink);
                idle.activity = activity;
                char out[128];
                const size_t p = usr::fmt_buf(
                    out, "drv=%s io=0x%x btn=0x%x x1=%u y1=%u x2=%u y2=%u\n",
                    gp->name ? gp->name : "gameport", static_cast<unsigned>(gp->io_port),
                    static_cast<unsigned>(gp->buttons), static_cast<unsigned>(gp->axes[0]),
                    static_cast<unsigned>(gp->axes[1]), static_cast<unsigned>(gp->axes[2]),
                    static_cast<unsigned>(gp->axes[3]));
                reply_code = static_cast<int32_t>(usr::read_slice(out, p, msg.file_offset, buf, msg.len));
            } else if (ep == ep_ctl && buf) {
                char out[896];
                size_t p = usr::fmt_buf(
                    out, "drv=%s hw=%u kbd_q=%u mouse_q=%u kbd_irq=%u mouse_irq=%u poll_ms=%u",
                    (drv && drv->name) ? drv->name : "none",
                    (drv && drv->hw_present) ? 1u : 0u,
                    static_cast<unsigned>(state.kbd.count()),
                    static_cast<unsigned>(state.mouse.count()),
                    drv ? drv->kbd_irq : 0u, drv ? drv->mouse_irq : 0u, drv ? drv->poll_ms : 0u);
                p = usr::fmt_append(out, p, " key_presses=%u", state.key_presses);
                if (have_panel) {
                    if (idle.dark && gpu_panel < 0 && usr::console_panel(ring, abi::kPanelProbe) == abi::kErrBusy) idle.dark = false;
                    p = usr::fmt_append(out, p, " blank_s=%u backlight=%s", idle.seconds, idle.dark ? "off" : "on");
                }
                if (drv && drv->ps2_aux) {
                    p = usr::fmt_append(
                        out, p, " aux_ack=%u aux_packets=%u aux_stream_ack=%u aux_bytes=%u aux_errors=%u aux_unsynced=%u aux_moves=%u",
                        drv->ps2_aux->ack, drv->ps2_aux->packets, drv->ps2_aux->stream_ack,
                        drv->ps2_aux->bytes, drv->ps2_aux->errors, drv->ps2_aux->unsynced, drv->ps2_aux->moves);
                    const auto& aux = *drv->ps2_aux;
                    if (aux.elan_id)
                        p = usr::fmt_append(out, p, "\nelan=%u id=%06x fw=%06x stick=%u scroll=%u horizontal=%u left=%u right=%u",
                                            aux.elan, aux.elan_id, aux.elan_fw, aux.stick, aux.scroll, aux.horizontal, aux.left, aux.right);
                    if (aux.mux)
                        p = usr::fmt_append(out, p, "\nmux=1 stick=%u scroll=%u horizontal=%u left=%u right=%u taps=%u,%u,%u",
                                            aux.stick, aux.scroll, aux.horizontal, aux.left, aux.right,
                                            aux.taps[0], aux.taps[1], aux.taps[2]);
                    const auto& a = aux.alps;
                    if (a.state)
                        p = usr::fmt_append(out, p, "\nalps=%s e6=%06x e7=%06x restored=%u",
                                            a.state, a.e6, a.e7, a.restored ? 1u : 0u);
                    const auto& syn = aux.syn;
                    if (syn.state) {
                        p = usr::fmt_append(out, p, "\nsyn=%s restored=%u id=%06x",
                                            syn.state, syn.restored ? 1u : 0u, syn.id & 0xFFFFFFu);
                        if (syn.valid) {
                            p = usr::fmt_append(out, p, " caps=%06x multifinger=%u",
                                                syn.caps & 0xFFFFFFu, syn.multifinger() ? 1u : 0u);
                        }
                        if (syn.has_ext) {
                            p = usr::fmt_append(out, p, " ext0c=%06x agm=%u image_sensor=%u",
                                                syn.ext & 0xFFFFFFu, syn.advanced() ? 1u : 0u, syn.image_sensor() ? 1u : 0u);
                        }
                    }
                    const auto& t = drv->ps2_aux->trial;
                    if (t.started || t.pending || t.saved_valid) {
                        const char* st = t.active ? "active" : t.pending ? "restore_failed" :
                                         t.started ? "done" : "setup_failed";
                        p = usr::fmt_append(
                            out, p, "\n%s=%s single=%u two=%u three_plus=%u agm_secondary=%u agm_two=%u agm_three=%u bad=%u",
                            t.pointer ? "synpad" : "syntest", st, t.single, t.two, t.three_plus, t.secondary, t.contact2, t.contact3, t.bad);
                    }
                }
                reply_code = static_cast<int32_t>(usr::read_slice(out, p, msg.file_offset, buf, msg.len));
            }
        } else if (msg.op == static_cast<uint32_t>(abi::OpCode::kWrite)) {
            if (ep == ep_ctl && buf && msg.len > 0) {
                // Commands: "sc <hex> ..." (inject PS/2 Set-1 scancodes)
                //           "ms <b0> <b1> <b2>" (inject 3-byte PS/2 mouse packet)
                //           "synprobe" (query capabilities once, cache in hidctl)
                //           "synpad" (Synaptics pointer mode after synprobe)
                //           "syntest" (15 seconds of counts), "synstop" (restore now)
                auto cmd = [&](const char* name) {
                    const size_t len = usr::cstr_len(name);
                    return (msg.len == len || (msg.len == len + 1 && buf[len] == '\n')) &&
                           starts_with(buf, msg.len, name);
                };
                if (starts_with(buf, msg.len, "blank ") || cmd("wake")) {
                    if (!abi::client_root(msg)) reply_code = abi::kErrPerm;
                    else if (!have_panel) reply_code = abi::kErrNotImpl;
                    else if (!cmd("wake") && !idle.configure(buf + 6, msg.len - 6)) reply_code = abi::kErrInval;
                    else {
                        idle.activity = true;
                        reply_code = static_cast<int32_t>(msg.len);
                    }
                } else if (drv && drv->ps2_aux && !drv->ps2_aux->elan && (cmd("alpsprobe") || cmd("alpstap") || cmd("alpsnotap"))) {
                    const int32_t rc = !abi::client_root(msg) ? abi::kErrPerm :
                        hid::probe_alps(sink, cmd("alpsprobe") ? -1 : cmd("alpstap") ? 1 : 0);
                    reply_code = rc < 0 ? rc : static_cast<int32_t>(msg.len);
                } else if (drv && drv->ps2_aux && !drv->ps2_aux->elan && (cmd("synprobe") || cmd("syntest") || cmd("synpad") || cmd("synstop"))) {
                    if (!abi::client_root(msg)) {
                        reply_code = abi::kErrPerm;
                    } else {
                        const int32_t rc = cmd("synprobe") ? hid::probe_synaptics(sink) :
                                           hid::syn_trial(ring, sink, cmd("synstop"), cmd("synpad"));
                        reply_code = rc < 0 ? rc : static_cast<int32_t>(msg.len);
                    }
                } else if (starts_with(buf, msg.len, "sc ") && drv && drv->feed_scancode) {
                    if (!abi::client_root(msg)) {
                        reply_code = abi::kErrPerm;
                    } else {
                        size_t pos = 3;
                        while (pos < msg.len) {
                            while (pos < msg.len && buf[pos] == ' ') ++pos;
                            if (pos >= msg.len || buf[pos] == '\n') break;
                            uint8_t sc = 0;
                            if (!parse_hex_byte(buf, msg.len, &pos, &sc)) break;
                            drv->feed_scancode(drv, sc, sink);
                        }
                        reply_code = static_cast<int32_t>(msg.len);
                    }
                } else if (starts_with(buf, msg.len, "ms ") && drv && drv->feed_mouse_byte) {
                    if (!abi::client_root(msg)) {
                        reply_code = abi::kErrPerm;
                    } else {
                        size_t pos = 3;
                        for (int k = 0; k < 3 && pos < msg.len; ++k) {
                            uint8_t b = 0;
                            if (!parse_hex_byte(buf, msg.len, &pos, &b)) break;
                            drv->feed_mouse_byte(drv, b, sink);
                        }
                        reply_code = static_cast<int32_t>(msg.len);
                    }
                } else {
                    reply_code = abi::kErrInval;
                }
            } else {
                reply_code = abi::kErrInval;
            }
        }

        polled.update(ring, events_of);
        usr::ring_call(ring, usr::make_sqe(
            abi::OpCode::kIpcReply, msg.req_id, 0, 0, static_cast<uint32_t>(reply_code), 105));
    }
}
