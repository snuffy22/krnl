// USB service: owns all host controllers and hands devices and interfaces to the class drivers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "abi/modinfo.h"
#include "common/stop.h"
#include "abi/usb.h"
#include "common/mem.h"
#include "common/shm_map.h"
#include "usb-srv/bus.h"

KRNL_MOD_NAME("usb-srv");
KRNL_MOD_ROLE("usb");
KRNL_MATCH_PCI_CLASS("0c:03");
KRNL_MATCH_DT("brcm,bcm2835-usb");
KRNL_MATCH_DT("generic-ehci");
KRNL_MATCH_DT("generic-ohci");
KRNL_MATCH_DT("usb-dwc2");
KRNL_MATCH_DT("usb-ehci");
KRNL_MATCH_DT("usb-ohci");

namespace usb {

abi::IoRing g_ring;

namespace {

constexpr uint32_t kCheckMs = 250;  // looks at the root ports of a controller that does not announce changes
constexpr uint32_t kCheckAnnouncedMs = 10000;
constexpr uint32_t kPollMs = 10;    // controllers without a working interrupt
constexpr uint32_t kHotMs = 3;      // after a completion on such a controller the next one is waited for actively
constexpr uint32_t kPage = 4096;

enum class File : uint32_t { kDir, kList, kPorts, kCtl, kBusDir, kBusDevDir, kBusAttr };

struct Session {
    Session* next = nullptr;
    uint32_t id = 0;
    uint32_t task = 0;
    File     file = File::kDir;
    uint32_t dev_id = 0;
    uint8_t  attr = 0;
    uint32_t request_shm = 0;
    uint32_t events_shm = 0;
    abi::UsbEvents* events = nullptr;
};

struct Pipe {
    Pipe*     next = nullptr;
    uint32_t  id = 0;
    Session*  owner = nullptr;
    Device*   dev = nullptr;  // null once the device was removed
    uint8_t   iface = 0;
    bool      broken = false; // the client has queued nonsense
    bool      paused = false; // being reset
    uint32_t  shm = 0;
    abi::UsbRing* ring = nullptr;
    UsbPipe   pipe{};
};

Session* g_sessions = nullptr;
Pipe* g_pipes = nullptr;
uint32_t g_next_session = 1, g_next_pipe = 1;
int32_t g_time_fd = -1;
int32_t g_bus_ep = -1;
uint32_t g_hot_until = 0;
bool g_progress = false; // a transfer has completed since the flag was cleared
usr::ShmVaMap g_shm;     // request buffers of the clients

uint32_t load(const uint32_t* p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
void store(uint32_t* p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }

// Wakes the client with the first event after its client_arm().
void signal(Session* s) {
    if (!s->events) return;
    const uint32_t before = __atomic_fetch_add(&s->events->event, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s->events->waiting, __ATOMIC_SEQ_CST) != before) return;
    usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kFutexWake, 0, reinterpret_cast<uintptr_t>(&s->events->event), 0, 0, 3));
}

// --- Transfers ---

// Moves new transfers to the controller and finished ones back. True if a transfer has finished.
bool service(Pipe* p) {
    if (!p->dev || p->broken || p->paused) return false;
    UsbHcd* hcd = p->dev->host->hcd;
    UsbPipe& u = p->pipe;
    const uint32_t tail = load(&p->ring->tail);
    while (u.tail != tail) {
        const volatile abi::UsbRing::Entry& e = p->ring->xfer[u.tail & (u.slots - 1u)];
        const uint32_t buf = e.buf, len = e.len, stream = e.stream;
        if (usb_pipe_submit(hcd, &u, buf, len, stream)) continue;
        p->broken = true;
        store(&p->ring->gone, 1u);
        return true;
    }
    UsbXfer x{};
    bool any = false;
    while (usb_pipe_next(hcd, &u, &x)) {
        abi::UsbRing::Entry& e = p->ring->xfer[(u.head - 1u) & (u.slots - 1u)];
        e.len = x.len;
        e.status = x.state == XferState::kDone ? abi::kUsbDone : abi::kUsbError;
        store(&p->ring->done, u.head);
        any = true;
    }
    return any;
}

bool service_all() {
    bool any = false;
    for (Pipe* p = g_pipes; p; p = p->next) {
        if (!service(p)) continue;
        signal(p->owner);
        any = g_progress = true;
    }
    return any;
}

void ack_all() {
    for (Host* h = g_hosts; h; h = h->next) if (h->hcd->irq_id) h->hcd->irq_ack(h->hcd);
    usb_mb();
}

// Transfers of other devices go on while the service waits for a control transfer or a device to settle.
void wait_hook(abi::IoRing& ring, uint32_t ms) {
    const uint32_t start = now_ms();
    do {
        (void)service_all();
        if (!ms) return;
        ack_all();
        (void)service_all();
        const uint32_t left = ms - (now_ms() - start);
        if (left > ms) return;
        const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqWait, abi::kIrqAny, 0, 0, left ? left : 1u, 4));
        if (r < 0 && r != abi::kErrAgain) usr::sleep_ms(ring, left ? left : 1u);
    } while (now_ms() - start < ms);
}

void free_pipe(Pipe* p) {
    for (Pipe** at = &g_pipes; *at; at = &(*at)->next) {
        if (*at != p) continue;
        *at = p->next; // no longer serviced while the controller lets go of it
        break;
    }
    if (p->dev) usb_pipe_close(p->dev->host->hcd, &p->pipe);
    usr::shm_unmap(g_ring, p->shm);
    usr::destroy(p);
}

int32_t open_pipe(Session* s, Device* d, abi::UsbPipeInfo* info) {
    const int32_t iface = device_endpoint_iface(d, info->ep);
    bool claimed = false;
    for (const Claim& c : d->claims) claimed |= c.session == s->id && c.iface == iface;
    if (iface < 0 || !claimed) return abi::kErrPerm;
    UsbHcd* hcd = d->host->hcd;
    if (!info->slots || info->slots > 256u || (info->slots & (info->slots - 1u)) || !info->bufs || info->bufs > info->slots ||
        !info->buf_size || info->buf_size > hcd->max_buf || (info->buf_size & (info->buf_size - 1u)) || info->type > abi::kUsbIsoc ||
        info->streams > hcd->max_streams) {
        return abi::kErrInval;
    }
    const uint32_t ring = (static_cast<uint32_t>(sizeof(abi::UsbRing)) + info->slots * static_cast<uint32_t>(sizeof(abi::UsbRing::Entry)) + 63u) & ~63u;
    const uint32_t align = info->buf_size < kPage ? info->buf_size : kPage;
    const uint32_t first = (ring + align - 1u) & ~(align - 1u);
    const uint32_t slack = info->buf_size > kPage ? info->buf_size : 0u;
    if (static_cast<uint64_t>(info->bufs) * info->buf_size + first + slack > abi::kDmaAllocMaxPages * kPage) return abi::kErrTooBig;

    Pipe* p = usr::make<Pipe>();
    if (!p) return abi::kErrNoMem;
    uint64_t pa = 0;
    abi::Sqe q = usr::make_sqe(abi::OpCode::kShmCreate, s->task, 0, first + slack + info->bufs * info->buf_size, abi::kShmDma, 6);
    q.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    q.aux[2] = hcd->dma_limit == ~0ull ? 0u : hcd->dma_limit;
    const int32_t shm = usr::ring_call(g_ring, q);
    const uintptr_t va = shm > 0 ? usr::shm_map(g_ring, static_cast<uint32_t>(shm)) : 0;
    if (!va) {
        if (shm > 0) usr::shm_unmap(g_ring, static_cast<uint32_t>(shm));
        usr::destroy(p);
        return abi::kErrNoMem;
    }
    const uint32_t data = slack ? first + (static_cast<uint32_t>(-(pa + first)) & (slack - 1u)) : first;
    UsbPipe& u = p->pipe;
    usb_pipe_endpoint(&u, d->dev, info->ep & 0x0Fu, (info->ep & 0x80u) != 0u, info->max_pkt);
    u.is_intr   = info->type == abi::kUsbIntr;
    u.is_isoc   = info->type == abi::kUsbIsoc;
    u.max_burst = info->max_burst;
    u.interval  = info->interval;
    u.streams   = info->streams;
    u.slots     = info->slots;
    u.bufs      = info->bufs;
    u.buf_size  = info->buf_size;
    u.buf_va    = va + data;
    u.buf_pa    = pa + data;
    p->shm = static_cast<uint32_t>(shm);
    if (!usb_pipe_open(hcd, &u)) {
        usr::shm_unmap(g_ring, p->shm);
        usr::destroy(p);
        return abi::kErrIo;
    }
    p->ring  = reinterpret_cast<abi::UsbRing*>(va);
    p->id    = g_next_pipe++;
    p->owner = s;
    p->dev   = d;
    p->iface = static_cast<uint8_t>(iface);
    p->next  = g_pipes;
    g_pipes  = p;
    info->id = p->id;
    info->shm_id = p->shm;
    info->data = data;
    return abi::kErrOk;
}

// --- Requests ---

Pipe* find_pipe(const Session* s, uint32_t id) {
    for (Pipe* p = g_pipes; p; p = p->next) if (p->id == id && p->owner == s) return p;
    return nullptr;
}

void release(Session* s, const Device* d) {
    for (Pipe* p = g_pipes; p;) {
        Pipe* next = p->next;
        if (p->owner == s && (!d || p->dev == d)) {
            free_pipe(p);
            next = g_pipes;
        }
        p = next;
    }
    for (Device* o = g_devices; o; o = o->next) {
        if (d && o != d) continue;
        size_t k = 0;
        for (size_t i = 0; i < o->claims.size(); ++i) if (o->claims[i].session != s->id) o->claims[k++] = o->claims[i];
        while (o->claims.size() > k) o->claims.pop();
    }
}

// Reading descriptors and status is open to everyone; anything else needs a claim on what it addresses.
bool may_control(const Session* s, const Device* d, const SetupPacket& q) {
    const uint32_t recipient = q.bmRequestType & 0x1Fu, type = (q.bmRequestType >> 5) & 3u;
    const uint16_t index = abi::le16_to_cpu(q.wIndex);
    const bool in = (q.bmRequestType & 0x80u) != 0u;
    if (type == 0u && in) return true;
    if (type == 0u && recipient == 0u && (q.bRequest == kReqSetAddress || q.bRequest == kReqSetConfig)) return false;
    const int32_t iface = recipient == 1u ? index & 0xFF : recipient == 2u ? device_endpoint_iface(d, static_cast<uint8_t>(index)) : -1;
    for (const Claim& c : d->claims) if (c.session == s->id && (recipient != 1u && iface < 0 ? true : c.iface == iface)) return true;
    return false;
}

void fill_info(const Device* d, abi::UsbDevInfo* i) {
    const UsbDevice& v = d->dev;
    *i = abi::UsbDevInfo{d->id, v.vendor, v.product, static_cast<uint8_t>(d->host->number), v.dev_class,
                         static_cast<uint8_t>(v.speed), v.configs, v.config_val, v.addr, v.ep0_max_pkt, d->host->hcd->max_buf, d->host->hcd->max_streams};
}

int32_t attach_events(Session* s, uint32_t* shm_id) {
    if (!s->events) {
        uint64_t pa = 0;
        abi::Sqe q = usr::make_sqe(abi::OpCode::kShmCreate, s->task, 0, kPage, abi::kShmDma, 7);
        q.aux[0] = reinterpret_cast<uintptr_t>(&pa);
        const int32_t shm = usr::ring_call(g_ring, q);
        const uintptr_t va = shm > 0 ? usr::shm_map(g_ring, static_cast<uint32_t>(shm)) : 0;
        if (!va) {
            if (shm > 0) usr::shm_unmap(g_ring, static_cast<uint32_t>(shm));
            return abi::kErrNoMem;
        }
        s->events_shm = static_cast<uint32_t>(shm);
        s->events = reinterpret_cast<abi::UsbEvents*>(va);
        s->events->devices = 1;
    }
    *shm_id = s->events_shm;
    return abi::kErrOk;
}

int32_t request(Session* s, abi::UsbRequest* shared) {
    abi::UsbRequest r;
    __builtin_memcpy(&r, shared, sizeof(r)); // the client could change it meanwhile
    if (r.op == abi::UsbOp::kAttach) return attach_events(s, &shared->shm_id);
    if (r.op == abi::UsbOp::kNext) {
        for (const Device* d = g_devices; d; d = d->next) {
            if (d->id <= r.device) continue;
            fill_info(d, &shared->info);
            return abi::kErrOk;
        }
        return abi::kErrNoEnt;
    }
    if (r.op == abi::UsbOp::kPipeClose) { // also after the device is gone
        Pipe* p = find_pipe(s, r.arg);
        if (!p) return abi::kErrNoEnt;
        free_pipe(p);
        return abi::kErrOk;
    }
    Device* d = device_find(r.device);
    if (!d) return abi::kErrNoEnt;
    switch (r.op) {
    case abi::UsbOp::kConfigure:
        if (!d->claims.empty()) return abi::kErrBusy;
        if (!device_configure(d, static_cast<uint8_t>(r.arg))) return abi::kErrIo;
        return abi::kErrOk;
    case abi::UsbOp::kClaim: {
        const auto iface = static_cast<uint8_t>(r.arg);
        if (d->hub_ports || r.arg > 255u || !device_has_iface(d, iface)) return abi::kErrNoEnt;
        for (const Claim& c : d->claims) if (c.iface == iface) return c.session == s->id ? abi::kErrOk : abi::kErrBusy;
        Claim c{s->id, iface, {}};
        for (size_t i = 0; i + 1u < sizeof(c.name) && r.name[i]; ++i) c.name[i] = r.name[i];
        return d->claims.push(c) ? abi::kErrOk : abi::kErrNoMem;
    }
    case abi::UsbOp::kRelease:
        release(s, d);
        return abi::kErrOk;
    case abi::UsbOp::kReset: {
        if (d->claims.empty()) return abi::kErrPerm;
        for (const Claim& c : d->claims) if (c.session != s->id) return abi::kErrBusy;
        return device_reset(d) ? abi::kErrOk : abi::kErrNoEnt;
    }
    case abi::UsbOp::kControl: {
        SetupPacket q;
        __builtin_memcpy(&q, r.setup, sizeof(q));
        const uint16_t len = abi::le16_to_cpu(q.wLength);
        if (len > abi::kUsbCtrlMax || len > d->host->hcd->max_ctrl) return abi::kErrTooBig;
        if (!may_control(s, d, q)) return abi::kErrPerm;
        const int32_t n = d->host->hcd->control_xfer(d->host->hcd, d->dev.addr, d->dev.speed, d->dev.ep0_max_pkt, q,
                                                     reinterpret_cast<uint8_t*>(shared) + abi::kUsbReqData, len);
        return n < 0 ? static_cast<int32_t>(abi::kErrIo) : n;
    }
    case abi::UsbOp::kPipeOpen: {
        const int32_t e = open_pipe(s, d, &r.pipe);
        if (e == abi::kErrOk) shared->pipe = r.pipe;
        return e;
    }
    case abi::UsbOp::kPipeReset: {
        Pipe* p = find_pipe(s, r.arg);
        if (!p || !p->dev || p->broken) return abi::kErrNoEnt;
        p->paused = true; // others are still serviced meanwhile
        const bool ok = d->host->hcd->pipe_reset(d->host->hcd, &p->pipe);
        p->paused = false;
        if (!ok) return abi::kErrIo;
        p->pipe.tail = p->pipe.done = p->pipe.head = 0;
        p->ring->tail = p->ring->done = 0;
        return abi::kErrOk;
    }
    default: return abi::kErrNotImpl;
    }
}

// --- Files ---

constexpr const char* kSpeeds[] = {"low", "full", "high", "super"};

void add(usr::Vec<char>& out, const char* s) { (void)out.append(s, usr::cstr_len(s)); }
void add_num(usr::Vec<char>& out, uint32_t v) {
    char t[12];
    t[usr::append_uint(t, 0, v)] = '\0';
    add(out, t);
}
void add_hex(usr::Vec<char>& out, uint32_t v) {
    for (int s = 12; s >= 0; s -= 4) (void)out.push("0123456789abcdef"[(v >> s) & 15u]);
}
void add_path(usr::Vec<char>& out, const Device* d) {
    if (d->parent) add_path(out, d->parent);
    else add_num(out, d->host->number);
    (void)out.push(d->parent ? '.' : '-');
    add_num(out, d->port + 1u);
}

void list_ports(usr::Vec<char>& out) {
    static constexpr const char* states[] = {
        "U0", "U1", "U2", "U3", "Disabled", "RxDetect", "Inactive", "Polling",
        "Recovery", "HotReset", "Compliance", "Test", "12", "13", "14", "Resume"
    };
    for (Host* h = g_hosts; h; h = h->next) {
        UsbHcd* hc = h->hcd;
        if (!hc->port_sc) continue;
        for (uint32_t p = 0; p < hc->num_ports; ++p) {
            uint8_t major = 0;
            const uint32_t st = hc->port_sc(hc, static_cast<uint8_t>(p), &major);
            add_num(out, h->number);
            add(out, "-");
            add_num(out, p + 1u);
            add(out, " usb");
            add_num(out, major);
            add(out, (st & 1u) ? " connected " : " disconnected ");
            add(out, states[(st >> 5) & 15u]);
            add(out, " portsc=");
            add_hex(out, st >> 16);
            add_hex(out, st);
            (void)out.push('\n');
        }
    }
}

// "<controller>-<port>[.<port>...] id=<id> <vendor>:<product> <speed> cfg=<n>/<count> if=<interface>:<driver>,..."
void list_devices(usr::Vec<char>& out) {
    for (const Device* d = g_devices; d; d = d->next) {
        add_path(out, d);
        add(out, " id=");
        add_num(out, d->id);
        (void)out.push(' ');
        add_hex(out, d->dev.vendor);
        (void)out.push(':');
        add_hex(out, d->dev.product);
        (void)out.push(' ');
        add(out, kSpeeds[static_cast<uint8_t>(d->dev.speed)]);
        add(out, " cfg=");
        add_num(out, d->dev.config_val);
        (void)out.push('/');
        add_num(out, d->dev.configs);
        add(out, d->hub_ports ? " hub=" : " if=");
        if (d->hub_ports) add_num(out, d->hub_ports);
        for (size_t i = 0; i < d->claims.size(); ++i) {
            if (i) (void)out.push(',');
            add_num(out, d->claims[i].iface);
            (void)out.push(':');
            add(out, d->claims[i].name);
        }
        // Claims can be empty when a class service is stopped. Report the
        // cached descriptors separately, without issuing device requests.
        bool first = true;
        each_default_interface(d, [&](uint8_t iface, uint8_t cls, uint8_t sub) {
            add(out, first ? " classes=" : ",");
            first = false;
            add_num(out, iface);
            (void)out.push(':');
            add_hex(out, (cls << 8) | sub);
        });
        (void)out.push('\n');
    }
}

bool lookup(const abi::IpcMsg& m, File* file, uint32_t* dev_id = nullptr, uint8_t* attr = nullptr) {
    const usr::IpcPathView path(g_ring, m);
    if (!path.ok()) return false;
    const char* p = path.data();
    size_t n = path.len();
    while (n && *p == '/') ++p, --n;
    while (n && p[n - 1] == '/') --n;
    auto is = [&](const char* s) { return n == usr::cstr_len(s) && __builtin_memcmp(p, s, n) == 0; };
    if (g_bus_ep >= 0 && static_cast<int32_t>(m.reserved & 0xFFFFu) == g_bus_ep) {
        if (!n || is(".")) { *file = File::kBusDir; return true; }
        size_t slash = 0;
        while (slash < n && p[slash] != '/') ++slash;
        const char* dname = p;
        const size_t dlen = slash;
        const char* aname = (slash < n) ? (p + slash + 1) : nullptr;
        const size_t alen = (slash < n) ? (n - slash - 1) : 0;
        const Device* found = nullptr;
        for (const Device* d = g_devices; d; d = d->next) {
            usr::Vec<char> dp;
            add_path(dp, d);
            if (dp.size() == dlen && __builtin_memcmp(dp.data(), dname, dlen) == 0) { found = d; break; }
        }
        if (!found) return false;
        if (dev_id) *dev_id = found->id;
        if (!aname || alen == 0) { *file = File::kBusDevDir; return true; }
        auto ais = [&](const char* s) { return alen == usr::cstr_len(s) && __builtin_memcmp(aname, s, alen) == 0; };
        uint8_t a = 0;
        if (ais("vendor")) a = 1;
        else if (ais("product")) a = 2;
        else if (ais("class")) a = 3;
        else if (ais("subclass")) a = 4;
        else if (ais("protocol")) a = 5;
        else if (ais("speed")) a = 6;
        else if (ais("address")) a = 7;
        else if (ais("port")) a = 8;
        else if (ais("interfaces")) a = 9;
        else return false;
        if (attr) *attr = a;
        *file = File::kBusAttr;
        return true;
    }
    if (!n || is(".")) *file = File::kDir;
    else if (is("devices")) *file = File::kList;
    else if (is("ports")) *file = File::kPorts;
    else if (is("ctl")) *file = File::kCtl;
    else return false;
    return true;
}

Session* find_session(uint32_t id) {
    for (Session* s = g_sessions; s; s = s->next) if (s->id == id) return s;
    return nullptr;
}

int32_t open_file(const abi::IpcMsg& m) {
    File file;
    uint32_t dev_id = 0;
    uint8_t attr = 0;
    if (!lookup(m, &file, &dev_id, &attr)) return abi::kErrNoEnt;
    if (file == File::kCtl && m.client_uid) return abi::kErrPerm;
    Session* s = usr::make<Session>();
    if (!s) return abi::kErrNoMem;
    s->id = g_next_session++;
    s->task = m.client_id;
    s->file = file;
    s->dev_id = dev_id;
    s->attr = attr;
    s->next = g_sessions;
    g_sessions = s;
    return static_cast<int32_t>(s->id);
}

void close_session(Session* s) {
    if (s->file == File::kCtl) release(s, nullptr);
    if (s->events) usr::shm_unmap(g_ring, s->events_shm);
    if (s->request_shm) (void)g_shm.unmap(g_ring, s->request_shm);
    for (Session** at = &g_sessions; *at; at = &(*at)->next) {
        if (*at != s) continue;
        *at = s->next;
        break;
    }
    usr::destroy(s);
}

int32_t handle(const abi::IpcMsg& m) {
    const auto op = static_cast<abi::OpCode>(m.op);
    if (op == abi::OpCode::kOpen) return open_file(m);
    if (op == abi::OpCode::kStat) {
        File file;
        if (!lookup(m, &file)) return abi::kErrNoEnt;
        const uint32_t skind = (file == File::kDir || file == File::kBusDir || file == File::kBusDevDir) ? 2u
                             : (file == File::kBusAttr) ? 1u : 4u;
        return static_cast<int32_t>(skind << 28);
    }
    Session* s = find_session(m.fid);
    if (!s) return abi::kErrBadFd;
    if (op == abi::OpCode::kClose) {
        close_session(s);
        return abi::kErrOk;
    }
    if (op == abi::OpCode::kWrite) {
        if (s->file != File::kCtl) return abi::kErrPerm;
        if (!m.shm_id) return static_cast<int32_t>(m.len); // new transfers, which the main loop takes up
        if (s->task != m.client_id) return abi::kErrPerm;
        if (m.shm_offset || m.len < abi::kUsbReqBytes) return abi::kErrInval;
        if (s->request_shm && s->request_shm != m.shm_id) (void)g_shm.unmap(g_ring, s->request_shm);
        s->request_shm = m.shm_id;
        char* base = g_shm.map(g_ring, m.shm_id, abi::kUsbReqBytes);
        usr::ShmVaMap::Mapping* e = base ? g_shm.entry(m.shm_id) : nullptr;
        if (e) e->owner = m.client_id;
        if (!e || e->size < abi::kUsbReqBytes) return abi::kErrInval;
        return request(s, reinterpret_cast<abi::UsbRequest*>(base));
    }
    if (op != abi::OpCode::kRead) return abi::kErrNotImpl;
    if (s->file == File::kCtl || !m.shm_id) return abi::kErrInval;
    char* base = g_shm.map(g_ring, m.shm_id, 0);
    const usr::ShmVaMap::Mapping* e = base ? g_shm.entry(m.shm_id) : nullptr;
    int32_t n = abi::kErrInval;
    if (e && m.shm_offset <= e->size && m.len <= e->size - m.shm_offset) {
        usr::Vec<char> text;
        if (s->file == File::kDir) {
            add(text, "ctl");
            (void)text.push('\0');
            add(text, "devices");
            (void)text.push('\0');
            add(text, "ports");
        } else if (s->file == File::kPorts) {
            list_ports(text);
        } else if (s->file == File::kList) {
            list_devices(text);
        } else if (s->file == File::kBusDir) {
            for (const Device* d = g_devices; d; d = d->next) {
                if (text.size()) (void)text.push('\0');
                add_path(text, d);
                (void)text.push('/');
            }
        } else if (s->file == File::kBusDevDir) {
            static constexpr const char* kAttrs[] = {
                "vendor", "product", "class", "subclass", "protocol", "speed", "address", "port", "interfaces"
            };
            for (size_t i = 0; i < sizeof(kAttrs) / sizeof(kAttrs[0]); ++i) {
                if (i) (void)text.push('\0');
                add(text, kAttrs[i]);
            }
        } else if (s->file == File::kBusAttr) {
            if (const Device* d = device_find(s->dev_id)) {
                auto add_hex2 = [&](uint8_t v) {
                    static constexpr char kH[] = "0123456789abcdef";
                    add(text, "0x");
                    (void)text.push(kH[(v >> 4) & 0xFu]);
                    (void)text.push(kH[v & 0xFu]);
                };
                if (s->attr == 1) { add(text, "0x"); add_hex(text, d->dev.vendor); (void)text.push('\n'); }
                else if (s->attr == 2) { add(text, "0x"); add_hex(text, d->dev.product); (void)text.push('\n'); }
                else if (s->attr == 3) { add_hex2(d->desc[4]); (void)text.push('\n'); }
                else if (s->attr == 4) { add_hex2(d->desc[5]); (void)text.push('\n'); }
                else if (s->attr == 5) { add_hex2(d->desc[6]); (void)text.push('\n'); }
                else if (s->attr == 6) { add(text, kSpeeds[static_cast<uint8_t>(d->dev.speed)]); (void)text.push('\n'); }
                else if (s->attr == 7) { add_num(text, d->dev.addr); (void)text.push('\n'); }
                else if (s->attr == 8) { add_num(text, d->port + 1u); (void)text.push('\n'); }
                else if (s->attr == 9) {
                    each_default_interface(d, [&](uint8_t iface, uint8_t cls, uint8_t sub) {
                        add(text, "iface");
                        add_num(text, iface);
                        (void)text.push('=');
                        add_hex(text, (cls << 8) | sub);
                        (void)text.push('\n');
                    });
                }
            }
        }
        n = static_cast<int32_t>(usr::read_slice(text.data(), text.size(), m.file_offset, base + m.shm_offset, m.len));
    }
    (void)g_shm.unmap(g_ring, m.shm_id);
    return n;
}

// --- Main loop ---

bool pending(const Host* h) {
    for (const Pipe* p = g_pipes; p; p = p->next) if (p->dev && p->dev->host == h && p->pipe.tail != p->pipe.head) return true;
    return false;
}

void set_idle(uint32_t v) {
    for (Session* s = g_sessions; s; s = s->next) if (s->events) __atomic_store_n(&s->events->idle, v, __ATOMIC_SEQ_CST);
}

// After a wait that timed out, completions nobody announced tell that the interrupt does not work.
void note_timeout() {
    for (Host* h = g_hosts; h; h = h->next) {
        bool any = false;
        for (Pipe* p = g_pipes; p; p = p->next) {
            if (!p->dev || p->dev->host != h) continue;
            h->hcd->pipe_poll(h->hcd, &p->pipe);
            any |= p->pipe.head != p->pipe.done;
        }
        if (any && !h->irq_seen) ++h->missed;
    }
}

// Submits `recv` behind a queued reply.
int32_t receive(const abi::Sqe& recv) {
    usr::ring_push(g_ring, recv);
    int32_t r = abi::kErrAgain;
    do {
        abi::sys_ring_enter(&g_ring, 0);
        for (abi::Cqe c; usr::ring_pop_cqe(g_ring, c);) if (c.user_data == recv.user_data) r = c.result;
    } while (g_ring.sq_head != g_ring.sq_tail);
    return r;
}

[[noreturn]] void serve(uint32_t pid) {
    (void)usr::take_stop_requests(g_ring);
    uint32_t checked = now_ms();
    bool look = true;
    bool watch_pci = true;
    uint32_t scanned = checked;
    constexpr uint32_t kScanMs = 1000;
    abi::IpcMsg msg;
    bool has_reply = false;
    uint32_t reply_id = 0;
    int32_t status = 0;
    for (;;) {
        if (usr::stop_requested()) {
            for (Host* h = g_hosts; h; h = h->next) h->hcd->stop(h->hcd);
            usr::exit(g_ring, 0);
        }
        g_progress = false;
        (void)service_all();
        uint32_t now = now_ms();
        if (watch_pci && now - scanned >= kScanMs) {
            watch_pci = hosts_rescan(pid);
            scanned = now = now_ms();
            look = true;
        }
        bool polled = false, unsure = false, announced = true;
        for (const Host* h = g_hosts; h; h = h->next) {
            const bool active = pending(h);
            polled |= active && h->polled();
            unsure |= active && !h->irq_seen;
            announced &= h->irq_seen && h->hcd->announces;
        }
        const uint32_t every = announced ? (watch_pci ? kScanMs : kCheckAnnouncedMs) : kCheckMs;
        look |= hosts_changed();
        if (look || now - checked >= every) {
            look = false;
            hosts_check();
            checked = now = now_ms();
        }
        if (g_progress && polled) g_hot_until = now + kHotMs;
        const bool hot = polled && static_cast<int32_t>(g_hot_until - now) > 0;

        abi::Sqe recv = usr::make_sqe(abi::OpCode::kIpcRecv, abi::kIpcRecvAny, reinterpret_cast<uintptr_t>(&msg), sizeof(msg), abi::kIpcRecvNoWait, 9);
        bool blocking = false;
        if (!g_progress && !hot) {
            // Clients announce transfers from here on; those queued before are taken up now.
            set_idle(1u);
            ack_all();
            look = hosts_changed();
            blocking = !service_all() && !look;
            if (blocking) {
                const uint32_t check = every - (now - checked), wait = polled || unsure ? kPollMs : check;
                bool irq = false;
                for (const Host* h = g_hosts; h; h = h->next) irq |= h->hcd->irq_id != 0u;
                recv.op_flags = abi::kIpcRecvTimeout | (irq ? abi::kIpcRecvWakeIrq : 0u);
                recv.aux[0] = abi::kIrqAny;
                recv.aux[1] = wait < check ? wait : check ? check : 1u;
            }
        }
        if (has_reply) usr::ring_push(g_ring, usr::make_sqe(abi::OpCode::kIpcReply, reply_id, 0, 0, static_cast<uint32_t>(status), 8));
        has_reply = false;
        if (blocking) usr::stop_ends_wait(recv);
        int32_t r = receive(recv);
        if (blocking && r == abi::kErrAgain) r = receive(recv); // tells what ended the wait, see usr::ipc_recv()
        set_idle(0u);
        if (r > 0) {
            status = handle(msg);
            has_reply = true;
            reply_id = msg.req_id;
        } else if (blocking && r == 0) {
            for (Host* h = g_hosts; h; h = h->next) {
                if (h->irq_seen || !h->hcd->irq_id) continue;
                for (Pipe* p = g_pipes; p && !h->irq_seen; p = p->next) {
                    if (!p->dev || p->dev->host != h) continue;
                    h->hcd->pipe_poll(h->hcd, &p->pipe);
                    h->irq_seen = p->pipe.head != p->pipe.done;
                }
            }
        } else if (blocking) {
            note_timeout();
        } else if (hot) {
            ack_all(); // the line may be shared
            usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 0));
        }
    }
}

} // namespace

// Milliseconds since boot from the "us=" field of /dev/time.
uint32_t now_ms() {
    char t[96];
    const int32_t n = usr::p9_read(g_ring, g_time_fd, t, sizeof(t));
    for (int32_t i = 0; i + 3 < n; ++i) {
        if (t[i] != 'u' || t[i + 1] != 's' || t[i + 2] != '=') continue;
        uint64_t us = 0;
        for (i += 3; i < n && t[i] >= '0' && t[i] <= '9'; ++i) us = us * 10u + static_cast<uint32_t>(t[i] - '0');
        return static_cast<uint32_t>(us / 1000u);
    }
    return 0;
}

void device_list_changed() {
    for (Session* s = g_sessions; s; s = s->next) {
        if (!s->events) continue;
        __atomic_fetch_add(&s->events->devices, 1u, __ATOMIC_SEQ_CST);
        signal(s);
    }
}

void device_pipes_gone(Device* d) {
    for (Pipe* p = g_pipes; p; p = p->next) {
        if (p->dev != d) continue;
        p->dev = nullptr; // not serviced while the controller lets go of it
        usb_pipe_close(d->host->hcd, &p->pipe);
        store(&p->ring->gone, 1u);
        signal(p->owner);
    }
}

} // namespace usb

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t task_id) {
    using namespace usb;
    usr::ring_init(g_ring);
    usr::init_heap(&g_ring);
    g_time_fd = usr::p9_open(g_ring, "/dev/time", abi::kOpenRead);
    static constexpr char kPath[] = "/dev/usb";
    if (g_time_fd >= 0) {
        usb_wait_hook = wait_hook;
        hosts_init(static_cast<uint32_t>(task_id));
        hosts_check(); // clients find the devices that were there at boot
        static constexpr char kBusPath[] = "/dev/bus/usb";
        if (usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kPath), sizeof(kPath) - 1,
                                                 abi::kServePrefix, 0)) >= 0) {
            g_bus_ep = usr::ring_call(g_ring, usr::make_sqe(abi::OpCode::kServe, 0, reinterpret_cast<uintptr_t>(kBusPath),
                                                            sizeof(kBusPath) - 1, abi::kServePrefix, 0));
            serve(static_cast<uint32_t>(task_id));
        }
    }
    usr::exit(g_ring, 1);
}
