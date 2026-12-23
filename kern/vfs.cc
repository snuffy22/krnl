// Microkernel: Plan 9 namespaces, file descriptors, and /proc + /dev virtual files
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "internal.h"
#include "hal/fdt.h"

namespace kern_int {


// The open file of a descriptor, nullptr without memory. Pipes keep their state themselves.
OpenFile* open_file(FdEntry& fd) {
    if (fd.file == 0) {
        size_t i = g_open_files_free;
        while (i < g_open_files.size() && g_open_files[i].refs != 0) ++i;
        if (!g_open_files.reserve(i + 1u)) return nullptr;
        const bool service = fd.kind == FdKind::kService;
        g_open_files[i] = OpenFile{1, service ? fd.service_idx : ~0u, fd.server_fid, false, {}, 0, 0, fd.epoch};
        g_open_files_free = i + 1u;
        fd.file = static_cast<uint32_t>(i);
    }
    return &g_open_files[fd.file];
}

// Counts one more descriptor for the same open file. The copy is made after this.
bool retain_open(FdEntry& fd) {
    if (is_pipe(fd)) return true;
    OpenFile* f = open_file(fd);
    if (f) ++f->refs;
    return f != nullptr;
}

// True when no other descriptor names the open file.
bool release_open(const FdEntry& fd) {
    if (fd.file == 0) return true;
    if (--g_open_files[fd.file].refs != 0) return false;
    free_position(fd.file);
    if (fd.file < g_open_files_free) g_open_files_free = fd.file;
    return true;
}

void free_bind(PathBind& b) {
    b.alias.release();
    b.target.release();
}

void drop_ns(Task& t) {
    if (t.ns == 0) return;
    Namespace& ns = g_namespaces[t.ns];
    t.ns = 0;
    if (--ns.refs != 0) return;
    for (PathBind& b : ns.binds) free_bind(b);
    ns.binds.release();
    ns.isolated = false;
}

void share_ns(Task& dst, const Task* src) {
    drop_ns(dst);
    if (!src || process_of(src).ns == 0) return;
    dst.ns = process_of(src).ns;
    ++g_namespaces[dst.ns].refs;
}

// Sets or replaces a bind; a null target hides the path.
bool add_bind(Namespace& ns, const char* alias, size_t alias_len, const char* target, size_t target_len) {
    PathBind* b = ns.find(alias, alias_len);
    if (b) {
        if (target && !b->target.assign(target, target_len)) return false;
        b->hidden = target == nullptr;
        return true;
    }
    if (ns.binds.size() >= g_bind_limit) return false;
    PathBind n{};
    n.hidden = target == nullptr;
    if (!n.alias.assign(alias, alias_len) || (target && !n.target.assign(target, target_len)) || !ns.binds.push_back(n)) {
        free_bind(n);
        return false;
    }
    return true;
}

bool copy_binds(Namespace& dst, const Namespace& src) {
    for (const PathBind& b : src.binds) {
        if (dst.find(b.alias.data(), b.alias.size())) continue;
        if (!add_bind(dst, b.alias.data(), b.alias.size(), b.hidden ? nullptr : b.target.data(), b.target.size())) return false;
    }
    return true;
}

// The task's namespace for a change, nullptr without memory.
Namespace* own_ns(Task& t) {
    if (t.ns != 0 && g_namespaces[t.ns].refs == 1) return &g_namespaces[t.ns];
    size_t i = 1;
    while (i < g_namespaces.size() && g_namespaces[i].refs != 0) ++i;
    if (!g_namespaces.reserve(i + 1u)) return nullptr;
    Namespace& ns = g_namespaces[i];
    const uint32_t old = t.ns;
    ns.refs = 1;
    ns.isolated = old != 0 && g_namespaces[old].isolated;
    t.ns = static_cast<uint32_t>(i);
    if (old != 0 && !copy_binds(ns, g_namespaces[old])) {
        drop_ns(t);
        t.ns = old;
        return nullptr;
    }
    if (old != 0) --g_namespaces[old].refs;
    return &ns;
}

void release_task_strings(Task& t) {
    drop_ns(t);
    t.args.release();
    t.env.release();
    t.cwd.release();
}

// RLIMIT_STACK-style user stack reservation: Linux's 8 MiB default where the
// per-process VA window is large, at most 1/16 of the window on small ones.
// Only the argv/env frame is mapped eagerly; the rest faults in on demand.
size_t user_stack_reserve() {
    constexpr size_t kDefault = 8u * 1024u * 1024u;
    const size_t page = g_boot->page_size;
    size_t r = static_cast<size_t>(g_boot->user_vsize >> 4);
    if (r > kDefault) r = kDefault;
    r &= ~(page - 1u);
    return r < 16u * page ? 16u * page : r;
}

// Makes another CPU that runs t look at its state.
void interrupt_task(const Task& t) {
    const int32_t cpu = __atomic_load_n(&t.running_on_cpu, __ATOMIC_ACQUIRE);
    if (cpu < 0 || cpu == static_cast<int32_t>(current_cpu()) || !g_hal->ipi_send) return;
    kick_cpu(static_cast<uint32_t>(cpu));
}

// Drops whatever an ending task waits for.
void forget_waits(Task& t) {
    give_up_open(t);
    t.sleep_until = 0;
    t.poll_until = 0;
    t.poll_interrupted = false;
    t.blocked_pipe_idx = -1;
    t.blocked_space_svc1 = 0;
    t.blocked_wait_tid = -1;
    t.blocked_futex_va = 0;
    t.blocked_svc_idx = -1;
    t.blocked_irq = -1;
    t.blocked_needs_reply = false;
    t.blocked_deadline = 0;
    t.blocked_req_id = 0;
    t.blocked_req_owner = 0;
    t.blocked_xcore = false;
    t.batch_count = 0;
    t.batch_done = 0;
    t.batch_ready = false;
}

// Lets others use the position of an open file.
void free_position(uint32_t file) {
    uint32_t& holder = g_open_files[file].holder;
    if (holder != 0) g_tasks[holder - 1u].held_file = 0;
    holder = 0;
    for_waiters(WaitOn::kPosition, file, [](Task& t) {
        t.set_state(TaskState::kRunnable);
        kick_idle_cpu_for(t.slot);
        return true;
    });
}

void end_hold(const Task& t) {
    if (t.held_file != 0) free_position(t.held_file);
}

bool takes_signals(const Task& t) { return !t.in_signal && t.held_file == 0 && !t.ending; }

int32_t alloc_fd(Task* t, FdKind kind, uint32_t service_idx, uint32_t flags, uint32_t server_fid, uint32_t epoch) {
    // A missing standard stream must not alias the next file opened by an ELF.
    return process_of(t).fds.add(FdEntry{kind, service_idx, flags, server_fid, 0, epoch}, t->reserve_stdio ? 3 : 0);
}

int32_t copy_path_arg(kern::ByteBuf& out, uint64_t addr, uint64_t len) {
    if (len == 0 || len >= abi::kPathMax) return abi::kErrInval;
    if (!out.reserve(static_cast<size_t>(len))) return abi::kErrNoMem;
    if (!copy_from_user(out.data(), static_cast<hal::VirtAddr>(addr), static_cast<size_t>(len))) return abi::kErrPerm;
    out.set_size(static_cast<size_t>(len));
    return abi::kErrOk;
}

// Whether descriptors wait for the next server of the path: those without a fid do, see handle_serve()
bool awaits_server(const ServiceEndpoint& s, size_t idx) {
    if (s.is_prefix || s.open_notify) return false;
    for (size_t i = 0; i < g_task_count; ++i)
        for (size_t k = 0; k < g_tasks[i].fds.size(); ++k) {
            const FdEntry& fd = g_tasks[i].fds[k];
            if (fd.kind == FdKind::kService && fd.service_idx == idx && fd.epoch == s.epoch) return true;
        }
    return false;
}

bool resolve_srv_target(const char* srv_path, size_t srv_len, const char** target_out, size_t* target_len_out) {
    struct SrvDef { const char* name; const char* svc_path; bool is_prefix; };
    static constexpr SrvDef kBuiltins[] = {
        {"/srv/cons",  "/dev/cons", false},
        {"/srv/blk",   "/dev/blk0", false},
        {"/srv/ext2",  "/ext2",     true},
        {"/srv/ext2",  "/",         true},
        {"/srv/net",   "/dev/net",  true},
        {"/srv/tmpfs", "/tmp/note", false},
        {"/srv/tmpfs", "/tmp",      true},
        {"/srv/tmpfs", "/",         true},
        {"/srv/svc",   "/proc/svc", false},
    };
    for (const auto& d : kBuiltins) {
        if (!str_eq(srv_path, srv_len, d.name)) continue;
        for (size_t i = 0; i < g_services.size(); ++i) {
            if (!g_services[i].active || g_services[i].is_prefix != d.is_prefix) continue;
            if (!str_eq(g_services[i].path.data(), g_services[i].path.size(), d.svc_path)) continue;
            if (str_eq(d.svc_path, 1, "/")) {
                if (str_eq(d.name, 9, "/srv/ext2") && !str_eq("ext2", 4, g_services[i].fs_type)) continue;
                if (str_eq(d.name, 10, "/srv/tmpfs") && !str_eq("tmpfs", 5, g_services[i].fs_type)) continue;
            }
            *target_out = g_services[i].path.data();
            *target_len_out = g_services[i].path.size();
            return true;
        }
    }
    // Dynamic match: "/srv/<fstype>" matches any active service registered with that fs_type string.
    if (srv_len > 5 && str_eq(srv_path, 5, "/srv/")) {
        const char* want = srv_path + 5;
        const size_t wlen = srv_len - 5;
        for (size_t i = 0; i < g_services.size(); ++i) {
            if (!g_services[i].active || !g_services[i].fs_type[0]) continue;
            if (!str_eq(want, wlen, g_services[i].fs_type)) continue;
            *target_out = g_services[i].path.data();
            *target_len_out = g_services[i].path.size();
            return true;
        }
    }
    return false;
}

int32_t handle_mount(Task* t, const abi::Sqe& sqe) {
    if ((t->caps & kCapBind) == 0) return abi::kErrPerm;
    kern::ByteBuf mnt{}, srv{};
    ByteBufGuard mnt_guard{mnt}, srv_guard{srv};
    int32_t rc = copy_path_arg(mnt, sqe.addr, sqe.len);
    if (rc == abi::kErrOk) rc = copy_path_arg(srv, sqe.aux[0], sqe.aux[1]);
    if (rc != abi::kErrOk) return rc;
    const char* target = nullptr;
    size_t target_len = 0;
    if (!resolve_srv_target(srv.data(), srv.size(), &target, &target_len)) return abi::kErrNoEnt;
    Namespace* ns = own_ns(process_of(t));
    return ns && add_bind(*ns, mnt.data(), mnt.size(), target, target_len) ? abi::kErrOk : abi::kErrNoMem;
}

int32_t handle_unmount(Task* t, const abi::Sqe& sqe) {
    if ((t->caps & kCapBind) == 0) return abi::kErrPerm;
    kern::ByteBuf mnt{};
    ByteBufGuard mnt_guard{mnt};
    const int32_t rc = copy_path_arg(mnt, sqe.addr, sqe.len);
    if (rc != abi::kErrOk) return rc;
    auto remove = [&](Namespace& ns) {
        PathBind* b = ns.find(mnt.data(), mnt.size());
        if (!b || b->hidden) return false;
        free_bind(*b);
        ns.binds.erase(static_cast<size_t>(b - ns.binds.begin()));
        return true;
    };
    const bool isolated = process_of(t).ns != 0 && g_namespaces[process_of(t).ns].isolated;
    const PathBind* own = process_of(t).ns != 0 ? g_namespaces[process_of(t).ns].find(mnt.data(), mnt.size()) : nullptr;
    if ((own && !own->hidden) || isolated) {
        Namespace* ns = own_ns(process_of(t));
        if (!ns) return abi::kErrNoMem;
        if (remove(*ns)) return abi::kErrOk;
        return add_bind(*ns, mnt.data(), mnt.size(), nullptr, 0) ? abi::kErrOk : abi::kErrNoMem;
    }
    const bool global = (t->caps & kCapSuper) != 0 && g_namespaces.size() != 0;
    return global && remove(g_namespaces[0]) ? abi::kErrOk : abi::kErrNoEnt;
}

int32_t handle_unshare(Task* t) {
    if (process_of(t).ns != 0 && g_namespaces[process_of(t).ns].isolated) return abi::kErrOk;
    Namespace* ns = own_ns(process_of(t));
    if (!ns || (g_namespaces.size() != 0 && !copy_binds(*ns, g_namespaces[0]))) return abi::kErrNoMem;
    ns->isolated = true;
    return abi::kErrOk;
}

bool prefix_matches(const char* path, size_t path_len, const char* prefix, size_t prefix_len) {
    if (path_len <= prefix_len) return false;
    if (prefix_len == 1 && prefix[0] == '/') return path[0] == '/';
    for (size_t i = 0; i < prefix_len; ++i) {
        if (path[i] != prefix[i]) return false;
    }
    return path[prefix_len] == '/';
}

// Kernel-owned virtual mounts (/proc, /dev, /boot, /srv) sit above any "/" root filesystem mount.
bool is_kernel_mount_path(const char* p, size_t len) {
    size_t n = len;
    if (n > 1 && p[n - 1] == '/') --n;
    auto eq_or_under = [&](const char* m, size_t ml) {
        return str_eq(p, n, m) || prefix_matches(p, len, m, ml);
    };
    return eq_or_under("/proc", 5) || eq_or_under("/dev", 4) ||
           eq_or_under("/boot", 5) || eq_or_under("/srv", 4);
}

void prefix_subpath(const char* path, size_t plen, size_t best_len, const char*& sub, size_t& sub_len) {
    if (plen == best_len) {
        sub = ".";
        sub_len = 1u;
    } else if (best_len == 1u) {
        sub = path + 1u;
        sub_len = plen - 1u;
    } else {
        sub = path + best_len + 1u;
        sub_len = plen - best_len - 1u;
    }
}

int32_t copy_user_path(hal::VirtAddr uaddr, uint32_t ulen, kern::String& out) {
    if (ulen == 0 || ulen >= abi::kPathMax) {
        return abi::kErrInval;
    }
    if (!out.reserve(ulen)) {
        return abi::kErrNoMem;
    }
    if (!g_hal->copy_from_user(out.data(), uaddr, ulen)) {
        return abi::kErrPerm;
    }
    out.set_size(ulen);
    return abi::kErrOk;
}

bool fill_ipc_path(Task* t, const ServiceEndpoint& svc, abi::IpcMsg& msg,
                   const char* sub, size_t sub_len) {
    if (sub_len < sizeof(abi::IpcMsg::data)) {
        msg.len = static_cast<uint32_t>(sub_len);
        msg.shm_id = 0;
        msg.shm_offset = 0;
        for (size_t i = 0; i < sub_len; ++i) msg.data[i] = sub[i];
        msg.data[sub_len] = '\0';
        return true;
    }
    if (sub_len >= abi::kPathMax) return false;
    const uint32_t sid = alloc_path_shm(svc, sub, sub_len);
    if (sid == 0) return false;
    release_pending_path_shm(t);
    t->pending_path_shm = sid;
    msg.len = static_cast<uint32_t>(sub_len);
    msg.shm_id = sid;
    msg.shm_offset = 0;
    msg.reserved |= abi::kIpcFlagPathShm;
    return true;
}

bool fill_ipc_rename_paths(Task* t, const ServiceEndpoint& svc, abi::IpcMsg& msg,
                           const char* ssub, size_t sslen,
                           const char* dsub, size_t dslen) {
    if (sslen == 0 || dslen == 0 || sslen >= abi::kPathMax || dslen >= abi::kPathMax) {
        return false;
    }
    if (sslen + dslen + 2 <= sizeof(abi::IpcMsg::data)) {
        msg.len = static_cast<uint32_t>(sslen);
        msg.file_offset = static_cast<uint32_t>(dslen);
        msg.shm_id = 0;
        msg.shm_offset = 0;
        for (size_t i = 0; i < sslen; ++i) msg.data[i] = ssub[i];
        msg.data[sslen] = '\0';
        for (size_t i = 0; i < dslen; ++i) msg.data[sslen + 1 + i] = dsub[i];
        msg.data[sslen + 1 + dslen] = '\0';
        return true;
    }
    const uint32_t sid = alloc_path_shm(svc, ssub, sslen, dsub, dslen);
    if (sid == 0) return false;
    release_pending_path_shm(t);
    t->pending_path_shm = sid;
    msg.len = static_cast<uint32_t>(sslen);
    msg.file_offset = static_cast<uint32_t>(dslen);
    msg.shm_id = sid;
    msg.shm_offset = 0;
    msg.reserved |= abi::kIpcFlagPathShm;
    return true;
}

bool resolve_cwd_path(const Task* t, const char* raw, size_t raw_len, kern::String& out) {
    kern::String tmp;
    if (raw_len > 0 && raw[0] == '/') {
        if (!tmp.assign(raw, raw_len)) return false;
    } else {
        const size_t clen = process_of(t).cwd.size();
        const bool need_slash = (clen == 0 || process_of(t).cwd.data()[clen - 1] != '/');
        if (!tmp.reserve(clen + (need_slash ? 1u : 0u) + raw_len)) return false;
        if (clen > 0) tmp.append(process_of(t).cwd.data(), clen);
        if (need_slash) tmp.push_back('/');
        tmp.append(raw, raw_len);
    }

    // Normalize "." and ".." components.
    out.clear();
    if (!out.reserve(tmp.size() + 1u)) return false;
    out.push_back('/');
    const char* tdata = tmp.c_str();
    const size_t tlen = tmp.size();
    size_t p = 0;
    while (p < tlen) {
        while (p < tlen && tdata[p] == '/') ++p;
        if (p >= tlen) break;
        const size_t start = p;
        while (p < tlen && tdata[p] != '/') ++p;
        const size_t clen = p - start;
        if (clen == 1 && tdata[start] == '.') {
            continue;
        }
        if (clen == 2 && tdata[start] == '.' && tdata[start + 1] == '.') {
            size_t olen = out.size();
            if (olen > 1) {
                --olen;
                while (olen > 1 && out[olen - 1] != '/') --olen;
                out.set_size(olen);
            }
            continue;
        }
        const size_t extra = (out.size() > 1 ? 1u : 0u) + clen;
        if (out.size() + extra >= abi::kPathMax) return false;
        if (out.size() > 1) out.push_back('/');
        out.append(tdata + start, clen);
    }
    if (out.size() > 1 && out[out.size() - 1] == '/') {
        out.set_size(out.size() - 1);
    }
    return true;
}

bool resolve_task_path(Task* t, const char* raw, size_t raw_len, kern::String& out) {
    // H3: always normalize both relative and absolute paths (collapses '.' and '..').
    if (!resolve_cwd_path(t, raw, raw_len, out)) return false;
    if (g_namespaces.size() == 0) return true; // nothing bound yet
    const Namespace& ns = g_namespaces[process_of(t).ns];
    for (const PathBind& b : ns.binds) {
        if (b.hidden && (str_eq(out.c_str(), out.size(), b.alias.data()) ||
                         prefix_matches(out.c_str(), out.size(), b.alias.data(), b.alias.size()))) {
            return false;
        }
    }
    auto try_apply_bind = [&](const PathBind& b) -> bool {
        if (b.hidden) return false;
        if (str_eq(out.c_str(), out.size(), b.alias.data())) {
            if (b.target.size() >= abi::kPathMax) return false;
            return out.assign(b.target.data(), b.target.size());
        }
        if (prefix_matches(out.c_str(), out.size(), b.alias.data(), b.alias.size())) {
            const size_t tail_len = out.size() - b.alias.size();
            if (b.target.size() + tail_len >= abi::kPathMax) return false;
            kern::String replaced;
            if (!replaced.reserve(b.target.size() + tail_len)) return false;
            replaced.append(b.target.data(), b.target.size());
            replaced.append(out.c_str() + b.alias.size(), tail_len);
            out = static_cast<kern::String&&>(replaced);
            return true;
        }
        return false;
    };
    for (const PathBind& b : ns.binds)
        if (try_apply_bind(b)) return true;
    if (process_of(t).ns != 0 && !ns.isolated)
        for (const PathBind& b : g_namespaces[0].binds)
            if (try_apply_bind(b)) break;
    return true;
}

// Queues kOpen for sub on a service and blocks the task until its reply (fid or error).
int32_t forward_open(Task* t, uint32_t svc_idx, const char* sub, size_t sub_len, const abi::Sqe& sqe,
                     bool* should_resched, const ControllingTty* tty) {
    ServiceEndpoint& svc = g_services[svc_idx];
    if (!svc.room()) return wait_service_space(t, svc_idx, abi::OpCode::kOpen, should_resched);
    abi::IpcMsg& msg = svc.at(svc.tail);
    msg = abi::IpcMsg{};
    msg.req_id = new_req_id();
    msg.client_id = t->pid;
    msg.client_uid = t->uid;
    msg.client_gid = t->gid;
    msg.op = static_cast<uint32_t>(abi::OpCode::kOpen);
    msg.file_offset = sqe.op_flags & ~abi::kOpenCloseOnExec;
    if (tty) {
        msg.fid = tty->fid;
        msg.file_offset |= static_cast<uint64_t>(tty->generation) << 32;
    }
    if (!fill_ipc_path(t, svc, msg, sub, sub_len)) {
        return abi::kErrNoMem;
    }
    ++svc.tail;
    wake_service_waiters(svc_idx);
    t->set_state(TaskState::kBlocked);
    t->blocked_svc_idx = -1;
    t->blocked_req_id = msg.req_id;
    t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
    t->blocked_needs_reply = true;
    await_reply(*t);
    t->pending_ipc_done = false;
    t->pending_ipc_svc = static_cast<uint16_t>(svc_idx);
    t->pending_ipc_op = static_cast<uint8_t>(abi::OpCode::kOpen);
    t->pending_open_flags = sqe.op_flags;
    t->pending_open_epoch = g_services[svc_idx].epoch;
    *should_resched = true;
    return abi::kErrAgain;
}

void format_dev_cpu_topo(uint32_t cpu, kern::String& out) {
    const hal::CpuTopology& tp = g_per_cpu[cpu].topo;
    if (tp.valid) {
        out.fmt("cpu=%u hwid=0x%x package=%u die=%u core=%u thread=%u node=%u\n",
                cpu, tp.hw_id, tp.package, tp.die, tp.core, tp.thread, tp.node);
    } else {
        out.fmt("cpu=%u hwid=0x%x package=0 die=0 core=%u thread=0 node=0\n", cpu, cpu, cpu);
    }
}

void format_dev_cpu_info(uint32_t cpu, kern::String& out) {
    const bool online = g_online_cpus.test(cpu);
    out.fmt("cpu             : %u\n", cpu);
    out.fmt("online          : %u\n", online ? 1u : 0u);
    out.fmt("arch            : %s\n", g_boot->arch_name ? g_boot->arch_name : "unknown");
    out.fmt("platform        : %s\n", g_boot->platform_name ? g_boot->platform_name : "unknown");
    out.fmt("cpus            : %u (online=%u)  page_size: %u  acpi: %u  tlb_shootdowns: %u\n",
            g_boot->cpu_count, g_online_cpu_count, g_boot->page_size,
            (g_boot->acpi_lapic_base != 0 || g_boot->acpi_ecam_base != 0) ? 1u : 0u,
            g_tlb_shootdowns);
    if (online) {
#if defined(__i386__) || defined(__x86_64__)
        auto cpuid = [](uint32_t leaf, uint32_t sub, uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
            asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(sub));
        };
        uint32_t max_basic = 0, vb = 0, vc = 0, vd = 0;
        cpuid(0, 0, max_basic, vb, vc, vd);
        char vendor[13]{};
        for (int i = 0; i < 4; ++i) {
            vendor[i]     = static_cast<char>((vb >> (i * 8)) & 0xFFu);
            vendor[4 + i] = static_cast<char>((vd >> (i * 8)) & 0xFFu);
            vendor[8 + i] = static_cast<char>((vc >> (i * 8)) & 0xFFu);
        }
        out.fmt("vendor_id       : %s\n", vendor);

        uint32_t max_ext = 0, e0b = 0, e0c = 0, e0d = 0;
        cpuid(0x80000000u, 0, max_ext, e0b, e0c, e0d);
        if (max_ext >= 0x80000004u) {
            char brand[49]{};
            for (uint32_t l = 0; l < 3; ++l) {
                uint32_t r[4]{};
                cpuid(0x80000002u + l, 0, r[0], r[1], r[2], r[3]);
                for (int w = 0; w < 4; ++w) {
                    for (int k = 0; k < 4; ++k) {
                        brand[l * 16 + w * 4 + k] = static_cast<char>((r[w] >> (k * 8)) & 0xFFu);
                    }
                }
            }
            const char* bp = brand;
            while (*bp == ' ') ++bp;
            out.fmt("model name      : %s\n", bp);
        }
        uint32_t f1a = 0, f1b = 0, f1c = 0, f1d = 0;
        if (max_basic >= 1u) {
            cpuid(1, 0, f1a, f1b, f1c, f1d);
            const uint32_t stepping = f1a & 0xFu;
            const uint32_t base_mod = (f1a >> 4) & 0xFu;
            const uint32_t base_fam = (f1a >> 8) & 0xFu;
            const uint32_t ext_mod  = (f1a >> 16) & 0xFu;
            const uint32_t ext_fam  = (f1a >> 20) & 0xFFu;
            const uint32_t fam = (base_fam == 15u) ? (base_fam + ext_fam) : base_fam;
            const uint32_t mod = (base_fam == 6u || base_fam == 15u) ? ((ext_mod << 4) | base_mod) : base_mod;
            out.fmt("cpu family      : %u  model: %u  stepping: %u", fam, mod, stepping);
            if ((f1d & (1u << 19)) != 0u) out.fmt("  clflush: %uB", ((f1b >> 8) & 0xFFu) * 8u);
            out.fmt("  apic_id: %u\n", (f1b >> 24) & 0xFFu);
        }
        if (max_basic >= 0x1Au) {
            uint32_t f7a = 0, f7b = 0, f7c = 0, f7d = 0;
            cpuid(7, 0, f7a, f7b, f7c, f7d);
            if (f7d & (1u << 15)) { // Hybrid part (Intel P-core / E-core)
                uint32_t ha = 0, hb = 0, hc = 0, hd = 0;
                cpuid(0x1Au, 0, ha, hb, hc, hd);
                const uint32_t ctype = (ha >> 24) & 0xFFu;
                const char* cname = (ctype == 0x40u) ? "Core (P-core)"
                                  : (ctype == 0x20u) ? "Atom (E-core)" : "hybrid";
                out.fmt("core_type       : %s (0x%02x)\n", cname, ctype);
            }
        }
        if (max_ext >= 0x80000005u) {
            uint32_t a5 = 0, b5 = 0, c5 = 0, d5 = 0;
            cpuid(0x80000005u, 0, a5, b5, c5, d5);
            const uint32_t l1d_kb = (c5 >> 24) & 0xFFu;
            const uint32_t l1i_kb = (d5 >> 24) & 0xFFu;
            if (l1d_kb != 0 || l1i_kb != 0) {
                out.fmt("cache L1        : %u KB data, %u KB inst\n", l1d_kb, l1i_kb);
            }
        }
        if (max_ext >= 0x80000006u) {
            uint32_t a6 = 0, b6 = 0, c6 = 0, d6 = 0;
            cpuid(0x80000006u, 0, a6, b6, c6, d6);
            const uint32_t l2_kb = (c6 >> 16) & 0xFFFFu;
            const uint32_t l2_line = c6 & 0xFFu;
            if (l2_kb != 0) {
                out.fmt("cache L2        : %u KB", l2_kb);
                if (l2_line != 0) out.fmt(" (line %uB)", l2_line);
                out += '\n';
            }
        }
        uint32_t e1a = 0, e1b = 0, e1c = 0, e1d = 0;
        if (max_ext >= 0x80000001u) cpuid(0x80000001u, 0, e1a, e1b, e1c, e1d);
        if (max_basic >= 1u) {
            out += "flags           :";
            auto flag = [&](bool on, const char* name) { if (on) { out += ' '; out += name; } };
            flag(f1d & (1u << 0),  "fpu");
            flag(f1d & (1u << 1),  "vme");
            flag(f1d & (1u << 2),  "de");
            flag(f1d & (1u << 3),  "pse");
            flag(f1d & (1u << 4),  "tsc");
            flag(f1d & (1u << 5),  "msr");
            flag(f1d & (1u << 6),  "pae");
            flag(f1d & (1u << 7),  "mce");
            flag(f1d & (1u << 8),  "cx8");
            flag(f1d & (1u << 9),  "apic");
            flag(f1d & (1u << 11), "sep");
            flag(f1d & (1u << 12), "mtrr");
            flag(f1d & (1u << 13), "pge");
            flag(f1d & (1u << 14), "mca");
            flag(f1d & (1u << 15), "cmov");
            flag(f1d & (1u << 16), "pat");
            flag(f1d & (1u << 17), "pse36");
            flag(f1d & (1u << 19), "clflush");
            flag(f1d & (1u << 22), "acpi");
            flag(f1d & (1u << 23), "mmx");
            flag(f1d & (1u << 24), "fxsr");
            flag(f1d & (1u << 25), "sse");
            flag(f1d & (1u << 26), "sse2");
            flag(f1d & (1u << 28), "htt");
            flag(f1c & (1u << 0),  "sse3");
            flag(f1c & (1u << 1),  "pclmulqdq");
            flag(f1c & (1u << 9),  "ssse3");
            flag(f1c & (1u << 12), "fma");
            flag(f1c & (1u << 13), "cx16");
            flag(f1c & (1u << 19), "sse4_1");
            flag(f1c & (1u << 20), "sse4_2");
            flag(f1c & (1u << 21), "x2apic");
            flag(f1c & (1u << 22), "movbe");
            flag(f1c & (1u << 23), "popcnt");
            flag(f1c & (1u << 25), "aes");
            flag(f1c & (1u << 26), "xsave");
            flag(f1c & (1u << 28), "avx");
            flag(f1c & (1u << 29), "f16c");
            flag(f1c & (1u << 30), "rdrand");
            flag(f1c & (1u << 31), "hypervisor");
            flag(e1d & (1u << 11), "syscall");
            flag(e1d & (1u << 20), "nx");
            flag(e1d & (1u << 22), "mmxext");
            flag(e1d & (1u << 26), "pdpe1gb");
            flag(e1d & (1u << 27), "rdtscp");
            flag(e1d & (1u << 29), "lm");
            flag(e1d & (1u << 30), "3dnowext");
            flag(e1d & (1u << 31), "3dnow");
            flag(e1c & (1u << 0),  "lahf_lm");
            flag(e1c & (1u << 2),  "svm");
            flag(e1c & (1u << 5),  "lzcnt");
            flag(e1c & (1u << 6),  "sse4a");
            out += '\n';
        }
#elif defined(__aarch64__)
        uint64_t midr = 0, mpidr = 0, isar0 = 0, pfr0 = 0;
        asm volatile("mrs %0, midr_el1" : "=r"(midr));
        asm volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
        asm volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
        asm volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
        const uint32_t impl = static_cast<uint32_t>((midr >> 24) & 0xFFu);
        const uint32_t var  = static_cast<uint32_t>((midr >> 20) & 0xFu);
        const uint32_t part = static_cast<uint32_t>((midr >> 4) & 0xFFFu);
        const uint32_t rev  = static_cast<uint32_t>(midr & 0xFu);
        const char* vendor = (impl == 0x41u) ? "ARM" : (impl == 0x42u) ? "Broadcom"
                           : (impl == 0x43u) ? "Cavium" : (impl == 0x4Eu) ? "NVIDIA"
                           : (impl == 0x50u) ? "Ampere" : (impl == 0x51u) ? "Qualcomm"
                           : (impl == 0x61u) ? "Apple" : "unknown";
        const char* model = "unknown";
        const char* ctype = nullptr;
        if (impl == 0x41u) {
            switch (part) {
            case 0xD03u: model = "Cortex-A53";  ctype = "LITTLE"; break;
            case 0xD04u: model = "Cortex-A35";  ctype = "LITTLE"; break;
            case 0xD05u: model = "Cortex-A55";  ctype = "LITTLE"; break;
            case 0xD07u: model = "Cortex-A57";  ctype = "big";    break;
            case 0xD08u: model = "Cortex-A72";  ctype = "big";    break;
            case 0xD09u: model = "Cortex-A73";  ctype = "big";    break;
            case 0xD0Au: model = "Cortex-A75";  ctype = "big";    break;
            case 0xD0Bu: model = "Cortex-A76";  ctype = "big";    break;
            case 0xD0Cu: model = "Neoverse-N1"; ctype = "big";    break;
            case 0xD0Du: model = "Cortex-A77";  ctype = "big";    break;
            case 0xD40u: model = "Neoverse-V1"; ctype = "big";    break;
            case 0xD41u: model = "Cortex-A78";  ctype = "big";    break;
            case 0xD44u: model = "Cortex-X1";   ctype = "big";    break;
            case 0xD46u: model = "Cortex-A510"; ctype = "LITTLE"; break;
            case 0xD47u: model = "Cortex-A710"; ctype = "big";    break;
            case 0xD48u: model = "Cortex-X2";   ctype = "big";    break;
            default: break;
            }
        }
        out.fmt("vendor_id       : %s (0x%02x)\n", vendor, impl);
        out.fmt("model name      : %s (part=0x%03x r%up%u)\n", model, part, var, rev);
        if (ctype) out.fmt("core_type       : %s\n", ctype);
        out.fmt("midr            : 0x%08x  mpidr: 0x%llx\n",
                static_cast<uint32_t>(midr), static_cast<unsigned long long>(mpidr));
        out += "flags           :";
        auto flag = [&](bool on, const char* name) { if (on) { out += ' '; out += name; } };
        flag(((pfr0 >> 16) & 0xFu) != 0xFu, "fp");
        flag(((pfr0 >> 20) & 0xFu) != 0xFu, "asimd");
        flag(((pfr0 >> 32) & 0xFu) >= 1u,   "sve");
        flag(((isar0 >> 4) & 0xFu) >= 1u,   "aes");
        flag(((isar0 >> 4) & 0xFu) >= 2u,   "pmull");
        flag(((isar0 >> 8) & 0xFu) >= 1u,   "sha1");
        flag(((isar0 >> 12) & 0xFu) >= 1u,  "sha2");
        flag(((isar0 >> 16) & 0xFu) >= 1u,  "crc32");
        flag(((isar0 >> 20) & 0xFu) >= 2u,  "atomics");
        out += '\n';
#elif defined(__arm__)
        uint32_t midr = 0, mpidr = 0;
        asm volatile("mrc p15, 0, %0, c0, c0, 0" : "=r"(midr));
        asm volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(mpidr));
        const uint32_t impl = (midr >> 24) & 0xFFu;
        const uint32_t var  = (midr >> 20) & 0xFu;
        const uint32_t part = (midr >> 4) & 0xFFFu;
        const uint32_t rev  = midr & 0xFu;
        const char* model = (part == 0xB76u) ? "ARM1176" : (part == 0xC07u) ? "Cortex-A7"
                          : (part == 0xC09u) ? "Cortex-A9" : (part == 0xC0Fu) ? "Cortex-A15"
                          : (part == 0xD03u) ? "Cortex-A53" : "unknown";
        const char* ctype = (part == 0xC07u || part == 0xD03u) ? "LITTLE"
                          : (part == 0xC0Fu) ? "big" : nullptr;
        out.fmt("vendor_id       : %s (0x%02x)\n", impl == 0x41u ? "ARM" : "unknown", impl);
        out.fmt("model name      : %s (part=0x%03x r%up%u)\n", model, part, var, rev);
        if (ctype) out.fmt("core_type       : %s\n", ctype);
        out.fmt("midr            : 0x%08x  mpidr: 0x%08x\n", midr, mpidr);
#endif
    }
    if (g_boot->acpi_lapic_base != 0 || g_boot->acpi_ioapic_base != 0 ||
        g_boot->acpi_ecam_base != 0 || g_boot->acpi_hpet_hz != 0) {
        out += "hardware        :";
        if (g_boot->acpi_lapic_base != 0)  out.fmt(" lapic=0x%llx", static_cast<unsigned long long>(g_boot->acpi_lapic_base));
        if (g_boot->acpi_ioapic_base != 0) out.fmt(" ioapic=0x%llx", static_cast<unsigned long long>(g_boot->acpi_ioapic_base));
        if (g_boot->acpi_ecam_base != 0)   out.fmt(" ecam=0x%llx", static_cast<unsigned long long>(g_boot->acpi_ecam_base));
        if (g_boot->acpi_hpet_hz != 0)     out.fmt(" hpet_hz=%llu", static_cast<unsigned long long>(g_boot->acpi_hpet_hz));
        out += '\n';
    }
    out.fmt("stats           : ticks=%u switches=%u syscalls=%u ipi=%u tlb=%u\n",
            g_per_cpu[cpu].ticks, g_per_cpu[cpu].switches, g_per_cpu[cpu].syscalls,
            g_per_cpu[cpu].ipi_count, g_per_cpu[cpu].tlb_flushes);
}

void format_isa_dev_name(size_t idx, kern::String& out) {
    const abi::IsaDevice& d = g_isa_devs[idx];
    if (d.pnp_id[0] != '\0') {
        size_t plen = 0;
        while (d.pnp_id[plen] != '\0') ++plen;
        uint32_t inst = 0;
        for (size_t j = 0; j < idx; ++j) {
            if (str_eq(d.pnp_id, plen, g_isa_devs[j].pnp_id)) ++inst;
        }
        out.fmt("%s:%02u", d.pnp_id, inst);
    } else {
        out.fmt("isa%zu", idx);
    }
}

void format_dev_bus_attr(uint32_t bus, uint32_t idx, uint32_t aid, kern::String& out) {
    if (bus == 1 && idx < g_pci_devs.size()) {
        const PciDevice& d = g_pci_devs[idx];
        if (aid == 1) out.fmt("0x%04x\n", d.vendor);
        else if (aid == 2) out.fmt("0x%04x\n", d.device);
        else if (aid == 3) out.fmt("0x%02x\n", d.cls);
        else if (aid == 4) out.fmt("0x%02x\n", d.sub);
        else if (aid == 5) out.fmt("%u\n", d.irq);
        else if (aid == 6) out.fmt("%u\n", (d.cmd & (abi::kPciCmdIoSpace | abi::kPciCmdMemSpace)) ? 1u : 0u);
        else if (aid == 7) out.fmt("%u\n", (d.cmd & abi::kPciCmdBusMaster) ? 1u : 0u);
        else if (aid == 8) out.fmt("%s\n", d.driver[0] ? d.driver : "none");
        else if (aid == 9) out.fmt("%s\n", abi::pci_device_name(d.vendor, d.device, d.cls, d.sub));
        else if (aid == 10) {
            for (uint32_t b = 0; b < abi::kPciNumBars; ++b) {
                if (d.bars[b].size == 0) continue;
                out.fmt("bar%u=0x%llx size=%llu flags=%s%s\n", b,
                        static_cast<unsigned long long>(d.bars[b].addr),
                        static_cast<unsigned long long>(d.bars[b].size),
                        (d.bars[b].flags & abi::kPciBarIo) ? "io" :
                            ((d.bars[b].flags & abi::kPciBarMem64) ? "mem64" : "mem32"),
                        (d.bars[b].flags & abi::kPciBarPrefetch) ? ",pref" : "");
            }
        }
    } else if (bus == 2 && idx < g_isa_dev_count) {
        const auto& d = g_isa_devs[idx];
        if (aid == 1) out.fmt("%s\n", d.pnp_id[0] ? d.pnp_id : "none");
        else if (aid == 2) out.fmt("%s\n", d.name[0] ? d.name : abi::isa_pnp_device_name(d.pnp_id));
        else if (aid == 3) out.fmt("%u\n", static_cast<unsigned>(d.csn));
        else if (aid == 4) out.fmt("0x%x/%u\n", static_cast<unsigned>(d.io_base), static_cast<unsigned>(d.io_len));
        else if (aid == 5) out.fmt("0x%x/0x%x\n", static_cast<unsigned>(d.mem_base), static_cast<unsigned>(d.mem_len));
        else if (aid == 6) out.fmt("%u\n", static_cast<unsigned>(d.irq));
        else if (aid == 7) out.fmt("%u\n", static_cast<unsigned>(d.dma));
    } else if (bus == 3 && idx < g_dt_bus_devs.size()) {
        const DtBusDev& d = g_dt_bus_devs[idx];
        if (aid == 1) out.fmt("%s\n", d.compat);
        else if (aid == 2) out.fmt("0x%llx\n", static_cast<unsigned long long>(d.reg_addr));
        else if (aid == 3) out.fmt("0x%llx\n", static_cast<unsigned long long>(d.reg_size));
        else if (aid == 4) out.fmt("%u\n", d.irq);
        else if (aid == 5) out.fmt("/dev/dt%s\n", d.dt_path);
    } else if (bus == 4 && idx < g_boot->cpu_count) {
        if (aid == 1) out.fmt("%s\n", g_boot->arch_name);
        else if (aid == 2) out.fmt("%s\n", g_boot->platform_name);
        else if (aid == 3) {
#if defined(__i386__) || defined(__x86_64__)
            uint32_t a = 0, vb = 0, vc = 0, vd = 0;
            asm volatile("cpuid" : "=a"(a), "=b"(vb), "=c"(vc), "=d"(vd) : "a"(0u), "c"(0u));
            char vendor[13]{};
            for (int i = 0; i < 4; ++i) {
                vendor[i]     = static_cast<char>((vb >> (i * 8)) & 0xFFu);
                vendor[4 + i] = static_cast<char>((vd >> (i * 8)) & 0xFFu);
                vendor[8 + i] = static_cast<char>((vc >> (i * 8)) & 0xFFu);
            }
            out.fmt("%s\n", vendor);
#elif defined(__aarch64__)
            uint64_t midr = 0;
            asm volatile("mrs %0, midr_el1" : "=r"(midr));
            const uint32_t impl = static_cast<uint32_t>((midr >> 24) & 0xFFu);
            out.fmt("%s\n", impl == 0x41u ? "ARM" : impl == 0x61u ? "Apple" : g_boot->arch_name);
#else
            out.fmt("%s\n", g_boot->arch_name);
#endif
        } else if (aid == 4) {
            out.fmt("%u\n", g_online_cpus.test(idx) ? 1u : 0u);
        } else if (aid == 5) {
            format_dev_cpu_info(idx, out);
        } else if (aid == 6) {
            format_dev_cpu_topo(idx, out);
        }
    }
}

bool open_boot_fdt(hal::fdt::FdtView& fdt) {
    if (!g_boot || g_boot->platform_blob == 0 || g_dt_node_count == 0) return false;
    return hal::fdt::FdtView::parse(
        g_boot->phys_map_base + static_cast<uintptr_t>(g_boot->platform_blob), fdt);
}

bool dt_resolve_path(const hal::fdt::FdtView& fdt, const char* rel, size_t rel_len,
                     bool& is_dir, uint32_t& struct_off, uint32_t& prop_len) {
    const uint8_t* const sbase = fdt.struct_data();
    const uint32_t ssize = fdt.struct_size();
    const char* const strs = fdt.strings_data();
    const uint32_t strsz = fdt.strings_size();
    if (!sbase || !strs) return false;

    const char* seg_ptr[hal::fdt::kMaxDepth]{};
    size_t seg_len[hal::fdt::kMaxDepth]{};
    int32_t nsegs = 0;
    size_t pos = 0;
    while (pos < rel_len) {
        while (pos < rel_len && rel[pos] == '/') ++pos;
        if (pos >= rel_len) break;
        const size_t start = pos;
        while (pos < rel_len && rel[pos] != '/') ++pos;
        if (nsegs >= static_cast<int32_t>(hal::fdt::kMaxDepth)) return false;
        seg_ptr[nsegs] = rel + start;
        seg_len[nsegs] = pos - start;
        ++nsegs;
    }

    int32_t depth = -1;
    int32_t matched = 0;
    uint32_t off = 0;
    while (off + 4u <= ssize) {
        const uint32_t tok = abi::rd_be32(sbase + off);
        if (tok == hal::fdt::kTokNop) {
            off += 4u;
            continue;
        }
        if (tok == hal::fdt::kTokBeginNode) {
            const uint32_t node_off = off;
            off += 4u;
            const char* name = reinterpret_cast<const char*>(sbase + off);
            uint32_t nlen = 0;
            while (off + nlen < ssize && sbase[off + nlen] != 0) ++nlen;
            if (off + nlen >= ssize) return false;
            off = (off + nlen + 1u + 3u) & ~3u;
            ++depth;
            if (depth == 0) {
                if (nsegs == 0) {
                    is_dir = true;
                    struct_off = node_off;
                    prop_len = 0;
                    return true;
                }
            } else if (depth == matched + 1 && matched < nsegs) {
                if (nlen == seg_len[matched] && str_eq(seg_ptr[matched], seg_len[matched], name)) {
                    ++matched;
                    if (matched == nsegs) {
                        is_dir = true;
                        struct_off = node_off;
                        prop_len = 0;
                        return true;
                    }
                }
            }
            continue;
        }
        if (tok == hal::fdt::kTokEndNode) {
            if (depth == matched) return false;
            --depth;
            off += 4u;
            continue;
        }
        if (tok == hal::fdt::kTokProp) {
            const uint32_t prop_off = off;
            if (off + 12u > ssize) return false;
            const uint32_t plen = abi::rd_be32(sbase + off + 4u);
            const uint32_t noff = abi::rd_be32(sbase + off + 8u);
            const uint32_t aligned = (plen + 3u) & ~3u;
            if (aligned > ssize - (off + 12u)) return false;
            if (depth == matched && matched + 1 == nsegs && noff < strsz) {
                const char* pname = strs + noff;
                if (str_eq(seg_ptr[matched], seg_len[matched], pname)) {
                    is_dir = false;
                    struct_off = prop_off;
                    prop_len = plen;
                    return true;
                }
            }
            off += 12u + aligned;
            continue;
        }
        break;
    }
    return false;
}

void dt_list_dir(const hal::fdt::FdtView& fdt, uint32_t node_off, kern::String& out) {
    const uint8_t* const sbase = fdt.struct_data();
    const uint32_t ssize = fdt.struct_size();
    const char* const strs = fdt.strings_data();
    const uint32_t strsz = fdt.strings_size();
    if (!sbase || !strs || node_off + 4u > ssize) return;
    if (abi::rd_be32(sbase + node_off) != hal::fdt::kTokBeginNode) return;

    uint32_t off = node_off + 4u;
    while (off < ssize && sbase[off] != 0) ++off;
    if (off >= ssize) return;
    off = (off + 1u + 3u) & ~3u;

    int32_t depth = 0;
    while (off + 4u <= ssize) {
        const uint32_t tok = abi::rd_be32(sbase + off);
        if (tok == hal::fdt::kTokNop) {
            off += 4u;
            continue;
        }
        if (tok == hal::fdt::kTokBeginNode) {
            off += 4u;
            const char* name = reinterpret_cast<const char*>(sbase + off);
            uint32_t nlen = 0;
            while (off + nlen < ssize && sbase[off + nlen] != 0) ++nlen;
            if (off + nlen >= ssize) break;
            if (depth == 0 && nlen > 0) {
                if (!out.empty()) out += '\0';
                out.append(name, nlen);
                out += '/';
            }
            off = (off + nlen + 1u + 3u) & ~3u;
            ++depth;
            continue;
        }
        if (tok == hal::fdt::kTokEndNode) {
            off += 4u;
            if (depth == 0) break;
            --depth;
            continue;
        }
        if (tok == hal::fdt::kTokProp) {
            if (off + 12u > ssize) break;
            const uint32_t plen = abi::rd_be32(sbase + off + 4u);
            const uint32_t noff = abi::rd_be32(sbase + off + 8u);
            const uint32_t aligned = (plen + 3u) & ~3u;
            if (aligned > ssize - (off + 12u)) break;
            if (depth == 0 && noff < strsz) {
                const char* pname = strs + noff;
                size_t pnlen = 0;
                while (noff + pnlen < strsz && pname[pnlen] != '\0') ++pnlen;
                if (pnlen > 0) {
                    if (!out.empty()) out += '\0';
                    out.append(pname, pnlen);
                }
            }
            off += 12u + aligned;
            continue;
        }
        break;
    }
}

bool has_iommu() {
    if (!g_hal || !g_hal->iommu_status) return false;
    hal::IommuStatus st{};
    return g_hal->iommu_status(&st) && st.units > 0;
}

int32_t resolve_builtin_path(Task* t, const char* resolved, size_t resolved_len, bool for_open, BuiltinEntry& out) {
    auto found = [&](FdKind kind, uint32_t fid = 0, uint32_t service = 0) -> int32_t {
        out.kind = kind;
        out.fid = fid;
        out.service = service;
        out.stat_kind = (kind == FdKind::kVfsDir || kind == FdKind::kDevBusDir || kind == FdKind::kDevDtDir) ? 2u
                      : (kind == FdKind::kDevBusAttr || kind == FdKind::kDevDtProp || kind == FdKind::kBootElf) ? 1u : 4u;
        return abi::kErrOk;
    };
    if (str_eq(resolved, resolved_len, "/dev/ticks")) {
        return found(FdKind::kTicks);
    }
    if (str_eq(resolved, resolved_len, "/proc/ps")) {
        return found(FdKind::kProcPs);
    }
    if (str_eq(resolved, resolved_len, "/proc/args")) {
        return found(FdKind::kProcArgs);
    }
    if (str_eq(resolved, resolved_len, "/proc/argv")) {
        return found(FdKind::kProcArgv);
    }
    if (str_eq(resolved, resolved_len, "/proc/env")) {
        return found(FdKind::kProcEnv);
    }
    if (str_eq(resolved, resolved_len, "/proc/cwd")) {
        return found(FdKind::kProcCwd);
    }
    if (str_eq(resolved, resolved_len, "/proc/meminfo")) {
        return found(FdKind::kProcMeminfo);
    }
    if (str_eq(resolved, resolved_len, "/proc/swaps")) {
        return found(FdKind::kProcSwaps);
    }
    if (str_eq(resolved, resolved_len, "/proc/shm")) {
        return found(FdKind::kProcShm);
    }
    if (str_eq(resolved, resolved_len, "/proc/taskstats")) return found(FdKind::kProcTaskStats);
    if (str_eq(resolved, resolved_len, "/proc/top")) {
        return found(FdKind::kProcTop);
    }
    if (str_eq(resolved, resolved_len, "/proc/mounts")) {
        return found(FdKind::kProcMounts);
    }
    if (resolved_len > 6 && prefix_matches(resolved, resolved_len, "/boot", 5)) {
        const char* mname = resolved + 6;
        const size_t mlen = resolved_len - 6;
        for (uint32_t i = 0; i < g_boot->module_count; ++i) {
            if (str_eq(mname, mlen, g_boot->modules[i].name)) {
                return found(FdKind::kBootElf, i);
            }
        }
        return abi::kErrNoEnt;
    }
    auto has_acpi = []() -> bool {
        return g_boot->acpi_lapic_base != 0 || g_boot->acpi_ecam_base != 0 ||
               g_boot->acpi_pm1a_cnt != 0 || g_boot->acpi_hpet_base != 0 ||
               g_boot->acpi_rsdp != 0;
    };
    auto parse_u32_span = [](const char* s, size_t n, uint32_t& out) -> bool {
        if (n == 0) return false;
        uint32_t v = 0;
        for (size_t i = 0; i < n; ++i) {
            if (s[i] < '0' || s[i] > '9') return false;
            v = v * 10u + static_cast<uint32_t>(s[i] - '0');
        }
        out = v;
        return true;
    };
    auto parse_hex2 = [](const char* s, uint8_t& out) -> bool {
        uint8_t v = 0;
        for (int i = 0; i < 2; ++i) {
            const char c = s[i];
            uint8_t d = 0;
            if (c >= '0' && c <= '9') d = static_cast<uint8_t>(c - '0');
            else if (c >= 'a' && c <= 'f') d = static_cast<uint8_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') d = static_cast<uint8_t>(10 + c - 'A');
            else return false;
            v = static_cast<uint8_t>((v << 4) | d);
        }
        out = v;
        return true;
    };
    // Dynamic sysfs-like /dev/bus/{pci,isa,platform,cpu}/<device>/<attr> hierarchy.
    if (str_eq(resolved, resolved_len, "/dev/bus") || str_eq(resolved, resolved_len, "/dev/bus/")) {
        return found(FdKind::kDevBusDir, 0, 0x00FFFFFFu);
    }
    if (resolved_len > 9 && prefix_matches(resolved, resolved_len, "/dev/bus", 8)) {
        const char* sub = resolved + 9;
        size_t slen = resolved_len - 9;
        while (slen > 0 && sub[slen - 1] == '/') --slen;
        size_t s1 = 0;
        while (s1 < slen && sub[s1] != '/') ++s1;
        const char* bus_name = sub;
        const size_t bus_len = s1;
        const char* rest = (s1 < slen) ? (sub + s1 + 1) : nullptr;
        const size_t rlen = (s1 < slen) ? (slen - s1 - 1) : 0;
        size_t s2 = 0;
        while (rest && s2 < rlen && rest[s2] != '/') ++s2;
        const char* dev_name = rest;
        const size_t dev_len = s2;
        const char* attr_name = (rest && s2 < rlen) ? (rest + s2 + 1) : nullptr;
        const size_t attr_len = (rest && s2 < rlen) ? (rlen - s2 - 1) : 0;

        if (str_eq(bus_name, bus_len, "pci")) {
            if (g_pci_devs.empty()) return abi::kErrNoEnt;
            if (!dev_name || dev_len == 0) return found(FdKind::kDevBusDir, 0, (1u << 24) | 0xFFFFFFu);
            if (dev_len != 7 || dev_name[2] != ':' || dev_name[5] != '.' ||
                dev_name[6] < '0' || dev_name[6] > '7') return abi::kErrNoEnt;
            uint8_t b = 0, s = 0;
            if (!parse_hex2(dev_name, b) || !parse_hex2(dev_name + 3, s)) return abi::kErrNoEnt;
            const uint8_t f = static_cast<uint8_t>(dev_name[6] - '0');
            uint32_t idx = 0xFFFFFFu;
            for (size_t i = 0; i < g_pci_devs.size(); ++i) {
                if (g_pci_devs[i].bus == b && g_pci_devs[i].slot == s && g_pci_devs[i].func == f) {
                    idx = static_cast<uint32_t>(i);
                    break;
                }
            }
            if (idx == 0xFFFFFFu) return abi::kErrNoEnt;
            const uint32_t key = (1u << 24) | idx;
            if (!attr_name || attr_len == 0) return found(FdKind::kDevBusDir, 0, key);
            uint32_t aid = 0;
            if (str_eq(attr_name, attr_len, "vendor")) aid = 1;
            else if (str_eq(attr_name, attr_len, "device")) aid = 2;
            else if (str_eq(attr_name, attr_len, "class")) aid = 3;
            else if (str_eq(attr_name, attr_len, "subclass")) aid = 4;
            else if (str_eq(attr_name, attr_len, "irq")) aid = 5;
            else if (str_eq(attr_name, attr_len, "enabled")) aid = 6;
            else if (str_eq(attr_name, attr_len, "bus_master")) aid = 7;
            else if (str_eq(attr_name, attr_len, "driver")) aid = 8;
            else if (str_eq(attr_name, attr_len, "name")) aid = 9;
            else if (str_eq(attr_name, attr_len, "bars")) aid = 10;
            else return abi::kErrNoEnt;
            return found(FdKind::kDevBusAttr, aid, key);
        }
        if (str_eq(bus_name, bus_len, "isa")) {
            if (g_isa_dev_count == 0) return abi::kErrNoEnt;
            if (!dev_name || dev_len == 0) return found(FdKind::kDevBusDir, 0, (2u << 24) | 0xFFFFFFu);
            uint32_t idx = 0xFFFFFFu;
            for (size_t i = 0; i < g_isa_dev_count; ++i) {
                kern::String cand;
                format_isa_dev_name(i, cand);
                if (str_eq(dev_name, dev_len, cand.c_str())) {
                    idx = static_cast<uint32_t>(i);
                    break;
                }
            }
            if (idx == 0xFFFFFFu) return abi::kErrNoEnt;
            const uint32_t key = (2u << 24) | idx;
            if (!attr_name || attr_len == 0) return found(FdKind::kDevBusDir, 0, key);
            uint32_t aid = 0;
            if (str_eq(attr_name, attr_len, "id")) aid = 1;
            else if (str_eq(attr_name, attr_len, "name")) aid = 2;
            else if (str_eq(attr_name, attr_len, "csn")) aid = 3;
            else if (str_eq(attr_name, attr_len, "io")) aid = 4;
            else if (str_eq(attr_name, attr_len, "mem")) aid = 5;
            else if (str_eq(attr_name, attr_len, "irq")) aid = 6;
            else if (str_eq(attr_name, attr_len, "dma")) aid = 7;
            else return abi::kErrNoEnt;
            return found(FdKind::kDevBusAttr, aid, key);
        }
        if (str_eq(bus_name, bus_len, "platform")) {
            if (g_dt_bus_devs.empty()) return abi::kErrNoEnt;
            if (!dev_name || dev_len == 0) return found(FdKind::kDevBusDir, 0, (3u << 24) | 0xFFFFFFu);
            uint32_t idx = 0xFFFFFFu;
            for (size_t i = 0; i < g_dt_bus_devs.size(); ++i) {
                if (str_eq(dev_name, dev_len, g_dt_bus_devs[i].name)) {
                    idx = static_cast<uint32_t>(i);
                    break;
                }
            }
            if (idx == 0xFFFFFFu) return abi::kErrNoEnt;
            const uint32_t key = (3u << 24) | idx;
            if (!attr_name || attr_len == 0) return found(FdKind::kDevBusDir, 0, key);
            uint32_t aid = 0;
            if (str_eq(attr_name, attr_len, "compatible")) aid = 1;
            else if (str_eq(attr_name, attr_len, "mmio")) aid = 2;
            else if (str_eq(attr_name, attr_len, "size")) aid = 3;
            else if (str_eq(attr_name, attr_len, "irq")) aid = 4;
            else if (str_eq(attr_name, attr_len, "dt_path") && g_dt_bus_devs[idx].dt_path[0] != '\0') aid = 5;
            else return abi::kErrNoEnt;
            return found(FdKind::kDevBusAttr, aid, key);
        }
        // Unknown bus name under /dev/bus: fall through so dynamically
        // registered /dev/bus/<bus>/<item> services expose intermediate dirs.
    }
    if (str_eq(resolved, resolved_len, "/dev/cpu") || str_eq(resolved, resolved_len, "/dev/cpu/")) {
        return found(FdKind::kDevBusDir, 0, (4u << 24) | 0xFFFFFFu);
    }
    if (resolved_len > 9 && prefix_matches(resolved, resolved_len, "/dev/cpu", 8)) {
        const char* p = resolved + 9;
        size_t rem = resolved_len - 9;
        if (rem > 0 && p[rem - 1] == '/') --rem;
        size_t sep = 0;
        while (sep < rem && p[sep] != '/') ++sep;
        const char* dev_name = p;
        const size_t dev_len = sep;
        const char* attr_name = (sep < rem) ? (p + sep + 1) : nullptr;
        const size_t attr_len = (sep < rem) ? (rem - sep - 1) : 0;
        uint32_t idx = 0;
        if (dev_len <= 3 || !str_starts_with(dev_name, dev_len, "cpu") ||
            !parse_u32_span(dev_name + 3, dev_len - 3, idx) || idx >= g_boot->cpu_count) {
            return abi::kErrNoEnt;
        }
        const uint32_t key = (4u << 24) | idx;
        if (!attr_name || attr_len == 0) return found(FdKind::kDevBusDir, 0, key);
        uint32_t aid = 0;
        if (str_eq(attr_name, attr_len, "arch")) aid = 1;
        else if (str_eq(attr_name, attr_len, "platform")) aid = 2;
        else if (str_eq(attr_name, attr_len, "vendor")) aid = 3;
        else if (str_eq(attr_name, attr_len, "online")) aid = 4;
        else if (str_eq(attr_name, attr_len, "info")) aid = 5;
        else if (str_eq(attr_name, attr_len, "topology")) aid = 6;
        else return abi::kErrNoEnt;
        return found(FdKind::kDevBusAttr, aid, key);
    }
    if (str_eq(resolved, resolved_len, "/dev/iommu")) {
        return has_iommu() ? found(FdKind::kDevIommu) : abi::kErrNoEnt;
    }
    if (str_eq(resolved, resolved_len, "/dev/time")) {
        return found(FdKind::kDevTime);
    }
    if (str_eq(resolved, resolved_len, "/dev/kcons")) {
        if ((t->caps & (kCapSuper | kCapConsole)) == 0 && t->uid != 0) return abi::kErrPerm;
        if (for_open) {
            kern::SpinLockGuard guard(g_klog_lock);
            const int32_t cur = g_kcons_owner_id;
            if (cur >= 0 && cur != static_cast<int32_t>(t->pid)) {
                const Task* o = find_task_by_id(static_cast<uint32_t>(cur));
                if (o && o->state != TaskState::kExited && o->state != TaskState::kUnused) return abi::kErrExists;
            }
            // Everything logged so far went to the hardware directly.
            g_kcons_cursor = g_klog_seq;
            __atomic_store_n(&g_kcons_pending, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&g_kcons_owner_id, static_cast<int32_t>(t->pid), __ATOMIC_RELEASE);
        }
        return found(FdKind::kDevKcons);
    }
    if (str_eq(resolved, resolved_len, "/dev/klog")) {
        if ((t->caps & (kCapSuper | kCapConsole)) == 0 && t->uid != 0) return abi::kErrPerm;
        return found(FdKind::kDevKlog);
    }
    if (str_eq(resolved, resolved_len, "/dev/rtc")) {
        return found(FdKind::kDevRtc);
    }
    if (str_eq(resolved, resolved_len, "/dev/urandom")) {
        return found(FdKind::kDevUrandom);
    }
    if (str_eq(resolved, resolved_len, "/dev/pci")) {
        return !g_pci_devs.empty() ? found(FdKind::kDevPci) : abi::kErrNoEnt;
    }
    if (str_eq(resolved, resolved_len, "/dev/acpi")) {
        return has_acpi() ? found(FdKind::kDevAcpi) : abi::kErrNoEnt;
    }
    if (str_eq(resolved, resolved_len, "/dev/dt") || str_eq(resolved, resolved_len, "/dev/dt/") ||
        (resolved_len > 8 && prefix_matches(resolved, resolved_len, "/dev/dt", 7))) {
        hal::fdt::FdtView fdt;
        if (!open_boot_fdt(fdt)) return abi::kErrNoEnt;
        const char* rel = (resolved_len > 8) ? (resolved + 8) : "";
        const size_t rel_len = (resolved_len > 8) ? (resolved_len - 8) : 0;
        bool is_dir = false;
        uint32_t soff = 0, plen = 0;
        if (!dt_resolve_path(fdt, rel, rel_len, is_dir, soff, plen)) return abi::kErrNoEnt;
        return is_dir ? found(FdKind::kDevDtDir, 0, soff)
                      : found(FdKind::kDevDtProp, plen, soff);
    }
    if (str_eq(resolved, resolved_len, "/dev/isa")) {
        return g_isa_dev_count > 0 ? found(FdKind::kDevIsa) : abi::kErrNoEnt;
    }
    if (str_eq(resolved, resolved_len, "/dev/null")) {
        return found(FdKind::kDevNull);
    }
    if (str_eq(resolved, resolved_len, "/dev/zero")) {
        return found(FdKind::kDevZero);
    }
    if (str_eq(resolved, resolved_len, "/proc/limits")) {
        return found(FdKind::kProcLimits);
    }
    if (str_eq(resolved, resolved_len, "/proc/cpuidle")) {
        return found(FdKind::kProcCpuidle);
    }
    if (str_eq(resolved, resolved_len, "/proc/loadavg")) {
        return found(FdKind::kProcLoadAvg);
    }
    if (str_eq(resolved, resolved_len, "/proc/uptime")) {
        return found(FdKind::kProcUptime);
    }
    if (str_eq(resolved, resolved_len, "/proc/cmdline")) {
        return found(FdKind::kProcCmdline);
    }
    if (str_eq(resolved, resolved_len, "/proc/version")) {
        return found(FdKind::kProcVersion);
    }
    if (str_eq(resolved, resolved_len, "/proc/perf")) {
        return found(FdKind::kProcPerf);
    }
    if (str_eq(resolved, resolved_len, "/dev/power")) {
        return found(FdKind::kDevPower);
    }
    // Strip a single trailing '/' for directory opens (e.g. "/proc/" -> "/proc").
    size_t dir_len = resolved_len;
    if (dir_len > 1 && resolved[dir_len - 1] == '/') --dir_len;
    if (str_eq(resolved, dir_len, "/"))     return found(FdKind::kVfsDir, 7);
    if (str_eq(resolved, dir_len, "/proc")) return found(FdKind::kVfsDir, 0);
    if (str_eq(resolved, dir_len, "/dev"))  return found(FdKind::kVfsDir, 2);
    if (str_eq(resolved, dir_len, "/tmp"))  return found(FdKind::kVfsDir, 4);
    if (str_eq(resolved, dir_len, "/etc"))  return found(FdKind::kVfsDir, 5);
    if (str_eq(resolved, dir_len, "/boot")) return found(FdKind::kVfsDir, 6);
    if (str_eq(resolved, dir_len, "/srv"))  return found(FdKind::kVfsDir, 8);
    if (dir_len > 5 && prefix_matches(resolved, dir_len, "/dev", 4)) {
        for (size_t i = 0; i < g_services.size(); ++i) {
            if (!g_services[i].active) continue;
            if (prefix_matches(g_services[i].path.data(), g_services[i].path.size(), resolved, dir_len)) {
                return found(FdKind::kDevBusDir, static_cast<uint32_t>(dir_len), (5u << 24) | static_cast<uint32_t>(i));
            }
        }
    }
    if (dir_len > 6 && prefix_matches(resolved, dir_len, "/proc", 5)) {
        // Parse "/proc/<pid>" or "/proc/<pid>/status"
        size_t p = 6;
        uint32_t pid = 0;
        bool any = false;
        while (p < dir_len && resolved[p] >= '0' && resolved[p] <= '9') {
            pid = pid * 10u + static_cast<uint32_t>(resolved[p++] - '0');
            any = true;
        }
        if (any && p == dir_len) {
            if (!find_task_by_id(pid)) return abi::kErrNoEnt;
            return found(FdKind::kVfsDir, 1);
        }
        if (any && str_eq(resolved + p, dir_len - p, "/status")) {
            Task* target = find_task_by_id(pid);
            if (!target) return abi::kErrNoEnt;
            if ((t->caps & kCapSuper) == 0 && target->pid != t->pid && target->uid != t->uid) {
                return abi::kErrPerm;
            }
            return found(FdKind::kProcStatus, pid, target->id_round);
        }
        if (any && str_eq(resolved + p, dir_len - p, "/fds")) {
            Task* target = find_task_by_id(pid);
            if (!target) return abi::kErrNoEnt;
            if ((t->caps & kCapSuper) == 0 && target->pid != t->pid && target->uid != t->uid) {
                return abi::kErrPerm;
            }
            return found(FdKind::kProcFds, pid);
        }
    }
    if (str_eq(resolved, resolved_len, "/dev/remote") && abi::atomic_load_acq(&g_core1_online) != 0) {
        return found(FdKind::kRemote);
    }
    return abi::kErrNoEnt;
}

int32_t builtin_path(Task* t, const abi::Sqe& sqe, const char* resolved, size_t resolved_len, bool stat) {
    BuiltinEntry entry;
    const int32_t r = resolve_builtin_path(t, resolved, resolved_len, !stat, entry);
    if (r < 0) return r;
    if (!stat) return alloc_fd(t, entry.kind, entry.service, sqe.op_flags, entry.fid);
    if (entry.kind == FdKind::kBootElf) return stat_boot_module(sqe, entry.fid);
    if (entry.kind == FdKind::kDevDtProp) {
        const uint32_t sz = entry.fid;
        return put_synthetic_stat(sqe, {.inode = 0, .kind = 1u, .size = sz, .blocks = sz / 512u + (sz % 512u != 0)});
    }
    if (entry.kind == FdKind::kDevBusAttr) {
        const uint32_t bus = entry.service >> 24;
        if (bus == 4 && (entry.fid == 3 || entry.fid == 5 || entry.fid == 6)) {
            return put_synthetic_stat(sqe, {.inode = 0, .kind = 1u, .size = 0, .blocks = 0});
        }
        kern::String out;
        format_dev_bus_attr(bus, entry.service & 0xFFFFFFu, entry.fid, out);
        const uint32_t sz = static_cast<uint32_t>(out.size());
        return put_synthetic_stat(sqe, {.inode = 0, .kind = 1u, .size = sz, .blocks = sz / 512u + (sz % 512u != 0)});
    }
    return put_synthetic_stat(sqe, {.inode = 0, .kind = entry.stat_kind, .size = 0, .blocks = 0});
}

int32_t prefix_service(const char* resolved, size_t resolved_len) {
    int32_t best_svc = -1;
    size_t best_len = 0;
    for (size_t i = 0; i < g_services.size(); ++i) {
        if (g_services[i].active && g_services[i].is_prefix &&
            g_services[i].path.size() > best_len &&
            (prefix_matches(resolved, resolved_len, g_services[i].path.data(), g_services[i].path.size()) ||
             str_eq(resolved, resolved_len, g_services[i].path.data()))) {
            best_svc = static_cast<int32_t>(i);
            best_len = g_services[i].path.size();
        }
    }
    return best_svc;
}

int32_t controlling_tty(Task& process, uint64_t fd, ControllingTty& out) {
    if (fd > UINT32_MAX || !process.fds.open(static_cast<uint32_t>(fd))) return abi::kErrBadFd;
    const FdEntry& entry = process.fds[static_cast<uint32_t>(fd)];
    const ServiceEndpoint* svc = service_of(entry);
    if (!svc || !svc->terminal || ((svc->is_prefix || svc->open_notify) && !entry.tty_generation))
        return abi::kErrNotTty;
    constexpr uint32_t rw = abi::kOpenRead | abi::kOpenWrite;
    if ((entry.flags & rw) != rw) return abi::kErrPerm;
    out = {entry.service_idx, entry.epoch, entry.server_fid, entry.tty_generation};
    return abi::kErrOk;
}

int32_t handle_open(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == static_cast<uint8_t>(abi::OpCode::kOpen)) {
        release_pending_path_shm(t);
        const int32_t fd = t->pending_ipc_status < 0 ? t->pending_ipc_status
                         : alloc_fd(t, FdKind::kService, t->pending_ipc_svc, t->pending_open_flags,
                                    static_cast<uint32_t>(t->pending_ipc_status), t->pending_open_epoch);
        if (fd < 0) give_up_open(*t);
        else process_of(t).fds[fd].tty_generation = t->pending_tty_generation;
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        return fd;
    }
    kern::String raw_path;
    const int32_t cerr = copy_user_path(static_cast<hal::VirtAddr>(sqe.addr), sqe.len, raw_path);
    if (cerr != abi::kErrOk) {
        return cerr;
    }
    kern::String norm_path;
    if (!resolve_task_path(t, raw_path.c_str(), raw_path.size(), norm_path)) {
        return abi::kErrNoEnt;
    }
    const char* resolved = norm_path.c_str();
    const size_t resolved_len = norm_path.size();

    // Resolve after namespace translation, before the console alias. A new
    // open has independent status flags even when all three streams are pipes.
    if (str_eq(resolved, resolved_len, "/dev/tty")) {
        const ControllingTty& tty = process_of(t).ctty;
        if (!tty.epoch || tty.service >= g_services.size()) return abi::kErrNoXio;
        const ServiceEndpoint& svc = g_services[tty.service];
        if (!svc.active || !svc.terminal || svc.epoch != tty.epoch) return abi::kErrNoXio;
        if (abi::must_create(sqe.op_flags)) return abi::kErrExists;
        if (tty.generation) return forward_open(t, tty.service, ".", 1, sqe, should_resched, &tty);
        return alloc_fd(t, FdKind::kService, tty.service, sqe.op_flags, 0, tty.epoch);
    }

    // 1. Exact-match registered user-space Plan 9 servers first (e.g., /dev/cons, /tmp/note).
    for (size_t i = 0; i < g_services.size(); ++i) {
        if (g_services[i].active && !g_services[i].is_prefix &&
            str_eq(resolved, resolved_len, g_services[i].path.data())) {
            if (abi::must_create(sqe.op_flags)) return abi::kErrExists;
            if (g_services[i].open_notify) return forward_open(t, static_cast<uint32_t>(i), ".", 1, sqe, should_resched);
            return alloc_fd(t, FdKind::kService, static_cast<uint32_t>(i), sqe.op_flags, 0, g_services[i].epoch);
        }
    }

    // 2. Longest-prefix match for mounted Plan 9 filesystem servers (e.g., /ext2 -> /ext2/etc/hostname, / -> /etc/motd).
    const int32_t best_svc = prefix_service(resolved, resolved_len);
    if (best_svc >= 0) {
        const size_t best_len = g_services[best_svc].path.size();
        if (best_len == 1u && is_kernel_mount_path(resolved, resolved_len)) {
            return builtin_path(t, sqe, resolved, resolved_len, false);
        }
        const char* sub = nullptr;
        size_t sub_len = 0u;
        prefix_subpath(resolved, resolved_len, best_len, sub, sub_len);
        return forward_open(t, static_cast<uint32_t>(best_svc), sub, sub_len, sqe, should_resched);
    }

    return builtin_path(t, sqe, resolved, resolved_len, false);
}

static bool put_mtime(const abi::Sqe& sqe, const abi::ClockTime& mtime) {
    return !(sqe.op_flags & abi::kStatMtime) ||
           (sqe.aux[1] && copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[1]), &mtime, sizeof(mtime)));
}

static int32_t put_stat(const abi::Sqe& sqe, const abi::StatInfo& info) {
    const auto to = static_cast<hal::VirtAddr>(sqe.aux[0]);
    return to == 0 || copy_to_user(to, &info, sizeof(info)) ? abi::kErrOk : abi::kErrPerm;
}

int32_t put_synthetic_stat(const abi::Sqe& sqe, const abi::StatInfo& info) {
    if (!put_mtime(sqe, {g_boot_epoch, 0, 0})) return abi::kErrPerm;
    return put_stat(sqe, info);
}

int32_t stat_boot_module(const abi::Sqe& sqe, uint32_t i) {
    const auto size = static_cast<uint32_t>(g_boot->modules[i].size);
    if (!put_mtime(sqe, {KRNL_BUILD_EPOCH, 0, 0})) return abi::kErrPerm;
    return put_stat(sqe, {.inode = i + 1u, .kind = 1, .size = size, .blocks = size / 512u + (size % 512u != 0)});
}

// Asks a server about a path below it, or about its open file fid; the call waits for the reply.
int32_t send_meta_op(Task* t, uint32_t svc_idx, abi::OpCode op, uint32_t op_flags, const char* sub, size_t sub_len, uint32_t fid,
                     bool* should_resched, uint32_t payload) {
    ServiceEndpoint& svc = g_services[svc_idx];
    if (op == abi::OpCode::kFileControl) {
        if (!svc.file_control || svc.remote_cpu) return abi::kErrNotImpl;
        if (!validate_shm_range(payload, 0, 4096)) return abi::kErrInval;
    }
    if (!svc.room()) return wait_service_space(t, svc_idx, op, should_resched);
    abi::IpcMsg& msg = svc.at(svc.tail);
    msg = abi::IpcMsg{};
    msg.req_id = new_req_id();
    msg.client_id = t->pid;
    msg.client_uid = t->uid;
    msg.client_gid = t->gid;
    msg.file_offset = op == abi::OpCode::kStat ? op_flags & abi::kStatNoFollow : op_flags;
    if (op == abi::OpCode::kFileControl) {
        shm_grant(svc.owner_task_idx, payload);
        msg.file_offset |= static_cast<uint64_t>(payload) << 32;
        t->pending_ipc_svc = svc_idx;
    }
    msg.op = static_cast<uint32_t>(op);
    msg.fid = fid;
    if (op == abi::OpCode::kMap) {
        msg.file_offset |= static_cast<uint64_t>(g_boot->page_size) << 32;
        msg.len = payload;
    }
    if (fid == 0 && op != abi::OpCode::kAdvise && !fill_ipc_path(t, svc, msg, sub, sub_len)) {
        return abi::kErrNoMem;
    }
    ++svc.tail;
    wake_service_waiters(svc_idx);
    t->set_state(TaskState::kBlocked);
    t->blocked_svc_idx = -1;
    t->blocked_req_id = msg.req_id;
    t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
    t->blocked_needs_reply = true;
    await_reply(*t);
    t->pending_ipc_done = false;
    t->pending_ipc_op = static_cast<uint8_t>(op);
    *should_resched = true;
    return abi::kErrAgain;
}

int32_t stat_open_file(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (!process_of(t).fds.open(sqe.handle)) return abi::kErrBadFd;
    const FdEntry& fd = process_of(t).fds[sqe.handle];
    if (fd.kind == FdKind::kVfsDir || fd.kind == FdKind::kDevBusDir || fd.kind == FdKind::kDevDtDir) {
        return put_synthetic_stat(sqe, {.inode = 0, .kind = 2, .size = 0, .blocks = 0});
    }
    if (fd.kind == FdKind::kDevDtProp) {
        const uint32_t sz = fd.server_fid;
        return put_synthetic_stat(sqe, {.inode = 0, .kind = 1, .size = sz, .blocks = sz / 512u + (sz % 512u != 0)});
    }
    if (fd.kind == FdKind::kDevBusAttr) {
        const uint32_t bus = fd.service_idx >> 24;
        if (bus == 4 && (fd.server_fid == 3 || fd.server_fid == 5 || fd.server_fid == 6)) {
            return put_synthetic_stat(sqe, {.inode = 0, .kind = 1, .size = 0, .blocks = 0});
        }
        kern::String out;
        format_dev_bus_attr(bus, fd.service_idx & 0xFFFFFFu, fd.server_fid, out);
        const uint32_t sz = static_cast<uint32_t>(out.size());
        return put_synthetic_stat(sqe, {.inode = 0, .kind = 1, .size = sz, .blocks = sz / 512u + (sz % 512u != 0)});
    }
    if (fd.kind == FdKind::kBootElf && fd.server_fid < g_boot->module_count) return stat_boot_module(sqe, fd.server_fid);
    const ServiceEndpoint* svc = service_of(fd);
    if (!svc || fd.server_fid == 0 || !svc->files) return put_synthetic_stat(sqe, {.inode = 0, .kind = 4, .size = 0, .blocks = 0});
    return send_meta_op(t, fd.service_idx, abi::OpCode::kStat, 0, nullptr, 0, fd.server_fid, should_resched);
}

int32_t handle_prefix_meta_op(Task* t, const abi::Sqe& sqe, abi::OpCode op, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == static_cast<uint8_t>(op)) {
        release_pending_path_shm(t);
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        const int32_t st = t->pending_ipc_status;
        if (op == abi::OpCode::kFileControl && st == 0 &&
            sqe.op_flags <= static_cast<uint32_t>(abi::FileControl::kLstat))
            return static_cast<int32_t>(t->pending_ipc_svc + 1); // device identity within this boot
        if (op == abi::OpCode::kStat && st >= 0) {
            if (!put_mtime(sqe, t->pending_mtime)) return abi::kErrPerm;
            const uint32_t u = static_cast<uint32_t>(st), size = (u & 0x0FFFFFFFu) | t->pending_stat_high;
            const int32_t rc = put_stat(sqe, {.inode = 0, .kind = (u >> 28) & 0xFu, .size = size, .blocks = size / 512u + (size % 512u != 0)});
            if (rc == 0 && (sqe.op_flags & abi::kStatMode) && (t->pending_stat_mode & abi::kStatModeValid))
                return t->pending_stat_mode;
            return rc;
        }
        return st;
    }
    if (op == abi::OpCode::kFileControl && sqe.addr == 0) {
        if (!process_of(t).fds.open(sqe.handle)) return abi::kErrBadFd;
        const FdEntry& fd = process_of(t).fds[sqe.handle];
        if (!service_of(fd) || !fd.server_fid) return abi::kErrNotImpl;
        return send_meta_op(t, fd.service_idx, op, sqe.op_flags, nullptr, 0, fd.server_fid, should_resched,
                            static_cast<uint32_t>(sqe.aux[0]));
    }
    if (op == abi::OpCode::kStat && sqe.addr == 0) return stat_open_file(t, sqe, should_resched);
    kern::String raw_path;
    const int32_t cerr = copy_user_path(static_cast<hal::VirtAddr>(sqe.addr), sqe.len, raw_path);
    if (cerr != abi::kErrOk) {
        return cerr;
    }
    kern::String path_str;
    if (!resolve_task_path(t, raw_path.c_str(), raw_path.size(), path_str)) {
        return abi::kErrNoEnt;
    }
    const char* path = path_str.c_str();
    const size_t plen = path_str.size();
    if (op == abi::OpCode::kStat) {
        for (size_t i = 0; i < g_services.size(); ++i) {
            const ServiceEndpoint& svc = g_services[i];
            if (svc.active && !svc.is_prefix && str_eq(path, plen, svc.path.data()))
                return (sqe.op_flags & abi::kStatMount) ? abi::kErrNotImpl : put_synthetic_stat(sqe, {.inode = 0, .kind = 4, .size = 0, .blocks = 0});
        }
    }
    int32_t best_svc = prefix_service(path, plen);
    if (best_svc >= 0 && g_services[best_svc].path.size() == 1u && is_kernel_mount_path(path, plen)) {
        best_svc = -1;
    }
    if (op == abi::OpCode::kStat && (sqe.op_flags & abi::kStatMount) != 0) {
        if (best_svc < 0 || !g_services[best_svc].fs_space) return abi::kErrNotImpl;
        const auto& mount = g_services[best_svc].path;
        if (mount.size() >= sqe.aux[1]) return abi::kErrTooBig;
        const auto out = static_cast<hal::VirtAddr>(sqe.aux[0]);
        return copy_to_user(out, mount.data(), mount.size() + 1) ? abi::kErrOk : abi::kErrPerm;
    }
    if (best_svc < 0 && op == abi::OpCode::kFileControl) return abi::kErrNotImpl;
    if (best_svc < 0)
        return op == abi::OpCode::kStat ? builtin_path(t, sqe, path, plen, true) : abi::kErrNoEnt;
    const ServiceEndpoint& svc = g_services[best_svc];
    const size_t best_len = svc.path.size();
    const bool is_root = (plen == best_len);
    if (op == abi::OpCode::kStat && is_root && !svc.files) return put_synthetic_stat(sqe, {.inode = 0, .kind = 2, .size = 0, .blocks = 0});
    const char* sub = nullptr;
    size_t sub_len = 0u;
    prefix_subpath(path, plen, best_len, sub, sub_len);
    return send_meta_op(t, static_cast<uint32_t>(best_svc), op, sqe.op_flags, sub, sub_len,
                        0, should_resched, static_cast<uint32_t>(sqe.aux[0]));
}

int32_t handle_unlink(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    return handle_prefix_meta_op(t, sqe, abi::OpCode::kUnlink, should_resched);
}

int32_t handle_rename(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == static_cast<uint8_t>(abi::OpCode::kRename)) {
        release_pending_path_shm(t);
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        return t->pending_ipc_status;
    }
    if (sqe.aux[1] == 0 || sqe.aux[1] >= abi::kPathMax) {
        return abi::kErrInval;
    }
    kern::String raw_src, raw_dst;
    const int32_t err_s = copy_user_path(static_cast<hal::VirtAddr>(sqe.addr), sqe.len, raw_src);
    if (err_s != abi::kErrOk) return err_s;
    const int32_t err_d = copy_user_path(static_cast<hal::VirtAddr>(sqe.aux[0]),
                                         static_cast<uint32_t>(sqe.aux[1]), raw_dst);
    if (err_d != abi::kErrOk) return err_d;
    kern::String src_str, dst_str;
    if (!resolve_task_path(t, raw_src.c_str(), raw_src.size(), src_str) ||
        !resolve_task_path(t, raw_dst.c_str(), raw_dst.size(), dst_str)) {
        return abi::kErrNoEnt;
    }
    const char* src = src_str.c_str();
    const size_t slen = src_str.size();
    const char* dst = dst_str.c_str();
    const size_t dlen = dst_str.size();

    int32_t best_svc = -1;
    size_t best_len = 0;
    for (size_t i = 0; i < g_services.size(); ++i) {
        if (g_services[i].active && g_services[i].is_prefix && g_services[i].path.size() > best_len &&
            prefix_matches(src, slen, g_services[i].path.data(), g_services[i].path.size()) &&
            prefix_matches(dst, dlen, g_services[i].path.data(), g_services[i].path.size())) {
            best_svc = static_cast<int32_t>(i);
            best_len = g_services[i].path.size();
        }
    }
    if (best_svc < 0) return abi::kErrNoEnt;
    if (best_len == 1u && (is_kernel_mount_path(src, slen) || is_kernel_mount_path(dst, dlen))) return abi::kErrPerm;
    ServiceEndpoint& svc = g_services[best_svc];
    if (!svc.room()) return wait_service_space(t, static_cast<uint32_t>(best_svc), abi::OpCode::kRename, should_resched);
    const char* ssub = nullptr;
    const char* dsub = nullptr;
    size_t sslen = 0u, dslen = 0u;
    prefix_subpath(src, slen, best_len, ssub, sslen);
    prefix_subpath(dst, dlen, best_len, dsub, dslen);

    abi::IpcMsg& msg = svc.at(svc.tail);
    msg = abi::IpcMsg{};
    msg.req_id = new_req_id();
    msg.client_id = t->pid;
    msg.client_uid = t->uid;
    msg.client_gid = t->gid;
    msg.op = static_cast<uint32_t>(abi::OpCode::kRename);
    if (!fill_ipc_rename_paths(t, svc, msg, ssub, sslen, dsub, dslen)) {
        return abi::kErrNoMem;
    }
    ++svc.tail;
    wake_service_waiters(static_cast<uint32_t>(best_svc));
    t->set_state(TaskState::kBlocked);
    t->blocked_svc_idx = -1;
    t->blocked_req_id = msg.req_id;
    t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
    t->blocked_needs_reply = true;
    await_reply(*t);
    t->pending_ipc_done = false;
    t->pending_ipc_op = static_cast<uint8_t>(abi::OpCode::kRename);
    *should_resched = true;
    return abi::kErrAgain;
}

ShmObject* shm_obj_locked(uint32_t shm_id) {
    if (shm_id == 0 || shm_id > g_shm.size()) return nullptr;
    ShmObject& o = g_shm[shm_id - 1u];
    return o.pa0 != 0 ? &o : nullptr;
}

size_t dma_kept_pages(const DmaKeep& k) {
    size_t n = k.pages.size();
    kern::SpinLockGuard sg(g_shm_lock);
    for (const kern::ShmRef& r : k.shms)
        if (const ShmObject* o = shm_obj_locked(r.id)) n += o->npages;
    return n;
}

void log_dma_kept(const PciDevice& d, const DmaKeep& k, const char* what) {
    kwrite("[kern] pci %02x:%02x.%u %s %llu KiB of driver #%u\n", d.bus, d.slot, d.func, what,
           static_cast<unsigned long long>(dma_kept_pages(k)) * (g_boot->page_size / 1024u), k.pid);
}

// The device does no DMA any more.
void dma_forget(PciDevice& d) {
    if (d.dma_keep == 0) return;
    DmaKeep& k = g_dma_keeps[d.dma_keep - 1u];
    d.dma_keep = 0;
    if (--k.devices != 0) return;
    if (k.ended) {
        log_dma_kept(d, k, "stopped, frees");
        for (const kern::ShmRef& r : k.shms) shm_unref(r.id, 1);
        k.shms.release();
        k.pages.free_all_and_clear(g_pmm);
    }
    k = DmaKeep{};
}

DmaKeep* dma_keep_of(uint32_t pid) {
    for (size_t i = 0; pid != 0 && i < g_dma_keeps.size(); ++i)
        if (g_dma_keeps[i].pid == pid && !g_dma_keeps[i].ended) return &g_dma_keeps[i];
    return nullptr;
}

int32_t set_dma_keep(const Task& t, const abi::Sqe& sqe) {
    const uint32_t bdf = static_cast<uint32_t>(sqe.aux[0]);
    for (PciDevice& d : g_pci_devs) {
        if (d.bus != ((bdf >> 8) & 0xFFu) || d.slot != ((bdf >> 3) & 0x1Fu) || d.func != (bdf & 0x7u)) continue;
        if (t.pid == 0 || (t.pid != d.owner_pid && t.pid != d.dma_pid)) return abi::kErrPerm;
        if (sqe.aux[1] > 2) return abi::kErrInval;
        if (sqe.aux[1] == 2 && d.dma_keep) return abi::kErrBusy;
        dma_forget(d);
        if (sqe.aux[1] == 0) return abi::kErrOk;
        size_t i = 0;
        if (const DmaKeep* k = dma_keep_of(t.pid)) while (&g_dma_keeps[i] != k) ++i;
        else while (i < g_dma_keeps.size() && g_dma_keeps[i].pid != 0) ++i;
        if (!g_dma_keeps.reserve(i + 1u)) return abi::kErrNoMem;
        g_dma_keeps[i].pid = t.pid;
        ++g_dma_keeps[i].devices;
        d.dma_keep = static_cast<uint32_t>(i + 1u);
        return abi::kErrOk;
    }
    return abi::kErrNoEnt;
}

bool shm_can_access_locked(uint32_t task_slot, uint32_t shm_id) {
    const ShmObject* o = shm_obj_locked(shm_id);
    return o && (o->sealed || o->allowed.has(task_slot));
}

hal::PhysAddr shm_page_pa(uint32_t shm_id, size_t page) {
    kern::SpinLockGuard sg(g_shm_lock);
    const ShmObject* o = shm_obj_locked(shm_id);
    return (o && page < o->npages) ? o->page(page) : 0;
}

// User VA of SHM object sid in t's address space, or 0 when it is not mapped there.
hal::VirtAddr shm_user_va(Task* t, uint32_t sid) {
    const kern::ShmRef* r = process_of(t).vm.shm(sid);
    return r ? r->va : 0;
}

bool shm_can_access(uint32_t task_slot, uint32_t shm_id) {
    kern::SpinLockGuard sg(g_shm_lock);
    return shm_can_access_locked(task_slot, shm_id);
}

void shm_grant(uint32_t task_slot, uint32_t shm_id) {
    kern::SpinLockGuard sg(g_shm_lock);
    ShmObject* o = shm_obj_locked(shm_id);
    if (o) (void)o->allowed.add(task_slot); // out of memory leaves the access denied
}

void shm_grant_core1(uint32_t shm_id) {
    kern::SpinLockGuard sg(g_shm_lock);
    if (ShmObject* o = shm_obj_locked(shm_id)) (void)o->allowed.add(kShmCore1);
}

bool validate_shm_range(uint32_t shm_id, uint64_t offset, uint32_t len, uint64_t* out_cap) {
    kern::SpinLockGuard sg(g_shm_lock);
    if (!shm_can_access_locked(process_idx(), shm_id)) return false;
    const uint64_t cap = static_cast<uint64_t>(g_shm[shm_id - 1u].npages) * g_boot->page_size;
    if (offset > cap || static_cast<uint64_t>(len) > cap - offset) return false;
    if (out_cap) *out_cap = cap;
    return true;
}

void shm_write_bytes(uint32_t shm_id, uint64_t offset, const void* src, size_t len) {
    const size_t psz = g_boot->page_size;
    const auto* bytes = static_cast<const uint8_t*>(src);
    size_t done = 0;
    while (done < len) {
        const size_t cur = static_cast<size_t>(offset) + done, pg = cur / psz, pg_off = cur % psz;
        const hal::PhysAddr pa = shm_page_pa(shm_id, pg);
        if (pa == 0) break;
        size_t chunk = psz - pg_off;
        if (chunk > len - done) chunk = len - done;
        g_hal->phys_write(pa + pg_off, bytes + done, chunk);
        done += chunk;
    }
}

// Copies bytes that already start at the read's file offset to the reader.
int32_t emit_read_span(const abi::Sqe& sqe, const void* data, size_t rem, bool nul_terminate_shm) {
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(data);
    const size_t copy_len = (rem < sqe.len) ? rem : sqe.len;
    if ((sqe.flags & abi::kSqeFlagShm) != 0) {
        const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
        if (!validate_shm_range(shm_id, sqe.offset, sqe.len)) {
            return abi::kErrInval;
        }
        if (copy_len > 0) {
            shm_write_bytes(shm_id, sqe.offset, ptr, copy_len);
        }
        if (nul_terminate_shm && copy_len < sqe.len) {
            const char nul = '\0';
            shm_write_bytes(shm_id, sqe.offset + copy_len, &nul, 1);
        }
        return static_cast<int32_t>(copy_len);
    }
    if (copy_len > 0 && !copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), ptr, copy_len)) {
        return abi::kErrPerm;
    }
    return static_cast<int32_t>(copy_len);
}

// Pages that a process has of its own, or shares with others after a fork. Looks at every address it has reserved.
size_t resident_pages(const Task& p) {
    size_t n = 0;
    for (size_t i = 0; i < p.owned.size(); ++i) n += p.owned[i].pa != 0;
    if (!g_hal->aspace_query_page || p.aspace == hal::kInvalidAspace) return n;
    for (const Vma& v : p.vm.vmas)
        for (hal::VirtAddr va = v.start; va < v.end; va += g_boot->page_size) n += g_hal->aspace_query_page(p.aspace, va, nullptr, nullptr);
    return n;
}

int32_t emit_read_result(const abi::Sqe& sqe, const void* data, size_t data_len, bool nul_terminate_shm) {
    const size_t file_off = static_cast<size_t>(sqe.aux[1]);
    if (file_off >= data_len) {
        return 0;
    }
    return emit_read_span(sqe, reinterpret_cast<const uint8_t*>(data) + file_off, data_len - file_off, nul_terminate_shm);
}

// First bytes of a write to a virtual file, from the caller's buffer or its shared-memory segment.
bool write_payload(Task* t, const abi::Sqe& sqe, char* buf, size_t cap, size_t& n) {
    n = sqe.len < cap ? sqe.len : cap;
    if ((sqe.flags & abi::kSqeFlagShm) != 0) {
        const uint32_t sid = static_cast<uint32_t>(sqe.aux[0]);
        const hal::VirtAddr sva = shm_user_va(t, sid);
        return validate_shm_range(sid, sqe.offset, n) && sva != 0 &&
               copy_from_user(buf, sva + static_cast<hal::VirtAddr>(sqe.offset), n);
    }
    return n == 0 || copy_from_user(buf, static_cast<hal::VirtAddr>(sqe.addr), n);
}

int32_t handle_write(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == sqe.opcode) {
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        t->cqe_flags = t->pending_ipc_flags;
        t->pending_ipc_flags = 0;
        if (t->pending_ipc_status < 0) return t->pending_ipc_status;
        if (t->pending_ipc_status > 0 || (sqe.flags & abi::kSqeFlagWaitReply) != 0) return t->pending_ipc_status;
        return static_cast<int32_t>(sqe.len);
    }
    if (!process_of(t).fds.open(sqe.handle)) {
        return abi::kErrBadFd;
    }
    const FdEntry& fd = process_of(t).fds[sqe.handle];
    if ((fd.flags & abi::kOpenWrite) == 0) {
        return abi::kErrPerm;
    }
    const bool resize = sqe.opcode == static_cast<uint8_t>(abi::OpCode::kFtruncate);
    if (resize && (fd.kind != FdKind::kService || sqe.offset > 0x0FFFFFFFu ||
                   sqe.len != 0 || (sqe.flags & abi::kSqeFlagShm))) return abi::kErrInval;
    if (fd.kind == FdKind::kDevNull || fd.kind == FdKind::kDevZero) {
        return static_cast<int32_t>(sqe.len);
    }
    if (fd.kind == FdKind::kDevKcons) {
        if (!(g_boot->console_flags & abi::kConsoleScreenKeyboard) || !g_hal->console_write_screen ||
            g_kcons_owner_id != static_cast<int32_t>(t->pid)) return abi::kErrPerm;
        char text[256];
        size_t n = 0;
        if (!write_payload(t, sqe, text, sizeof(text), n)) return abi::kErrInval;
        kern::SpinLockGuard guard(g_klog_lock);
        g_hal->console_write_screen(text, n);
        return static_cast<int32_t>(n);
    }
    if (fd.kind == FdKind::kDevKlog) {
        // Servers log like the kernel does: into the ring and, through its owner, onto the console.
        const bool shm = (sqe.flags & abi::kSqeFlagShm) != 0;
        const uint32_t sid = static_cast<uint32_t>(sqe.aux[0]);
        char line[256];
        const size_t n = sqe.len < sizeof(line) ? sqe.len : sizeof(line);
        if (n == 0) return 0;
        const hal::VirtAddr sva = shm ? shm_user_va(t, sid) : 0;
        if (shm && (!validate_shm_range(sid, sqe.offset, n) || sva == 0)) return abi::kErrInval;
        const hal::VirtAddr src = static_cast<hal::VirtAddr>(shm ? sva + sqe.offset : sqe.addr);
        if (!copy_from_user(line, src, n)) return abi::kErrInval;
        kwrite_buf(line, n);
        return static_cast<int32_t>(n);
    }
    if (fd.kind == FdKind::kProcCpuidle) {
        hal::IdleStateSpec spec{};
        if ((t->caps & kCapSuper) == 0) return abi::kErrPerm;
        if (sqe.len != sizeof(spec) || !copy_from_user(&spec, static_cast<hal::VirtAddr>(sqe.addr), sizeof(spec))) return abi::kErrInval;
        spec.name[sizeof(spec.name) - 1u] = '\0';
        if (!g_hal->idle_state_add || !g_hal->idle_state_add(spec)) return abi::kErrInval;
        update_idle_states();
        return static_cast<int32_t>(sizeof(spec));
    }
    if (fd.kind == FdKind::kProcPerf) {
        char cmd[32]{};
        size_t clen = 0;
        if (!write_payload(t, sqe, cmd, sizeof(cmd) - 1, clen)) return abi::kErrInval;
        auto stop_sampling = [] {
            __atomic_store_n(&g_pc_on, false, __ATOMIC_RELEASE);
            while (__atomic_load_n(&g_pc_users, __ATOMIC_ACQUIRE)) {} // ticks still using the ring
        };
        if (str_starts_with(cmd, clen, "off")) stop_sampling(), g_pc_ring.release();
        if (str_starts_with(cmd, clen, "on")) {
            stop_sampling();
            size_t want = 0;
            for (size_t i = 2; i < clen && (cmd[i] == ' ' || (cmd[i] >= '0' && cmd[i] <= '9')); ++i)
                if (cmd[i] != ' ' && want < (size_t{1} << 24)) want = want * 10 + static_cast<size_t>(cmd[i] - '0');
            want = want ? want : kPcDefaultSamples;
            if (want != g_pc_ring.size()) {
                g_pc_ring.release();
                if (g_pc_ring.reserve(want))
                    for (size_t i = 0; i < want; ++i) g_pc_ring.push_back(PcSample{0u, 0u, 0u});
            }
            __atomic_store_n(&g_pc_pos, 0u, __ATOMIC_RELEASE);
            if (!g_pc_ring.empty()) __atomic_store_n(&g_pc_on, true, __ATOMIC_RELEASE);
        }
        g_perf_syscalls = 0;
        g_perf_irq_waits = 0;
        g_perf_irq_timeouts = 0;
        g_perf_irq_hits = 0;
        g_cow_faults = 0;
        g_demand_faults = 0;
        __atomic_store_n(&g_kern_lock_spins, 0u, __ATOMIC_RELAXED);
        for (size_t i = 0; i < g_task_count; ++i) {
            g_tasks[i].cpu_ticks = 0;
            g_tasks[i].child_cpu_ticks = 0;
            g_tasks[i].syscalls = 0;
            g_tasks[i].switches = 0;
        }
        return static_cast<int32_t>(sqe.len);
    }
    if (fd.kind == FdKind::kDevRtc) {
        char cmd[32]{};
        size_t n = 0;
        if (!write_payload(t, sqe, cmd, sizeof(cmd) - 1, n)) return abi::kErrInval;
        size_t i = 0;
        if (n >= 6 && str_starts_with(cmd, n, "epoch=")) i = 6;
        uint64_t val = 0;
        bool any = false;
        for (; i < n && cmd[i] >= '0' && cmd[i] <= '9'; ++i) {
            val = val * 10ULL + static_cast<uint64_t>(cmd[i] - '0');
            any = true;
        }
        if (!any) return abi::kErrInval;
        const uint64_t elapsed = g_timer_ticks / 100u;
        g_rtc_base_secs = (val > elapsed) ? (val - elapsed) : 0ULL;
        return static_cast<int32_t>(sqe.len);
    }
    if (fd.kind == FdKind::kDevPower) {
        if ((t->caps & abi::kCapSuper) == 0 && t->uid != 0) return abi::kErrPerm;
        char cmd[16]{};
        size_t n = 0;
        if (!write_payload(t, sqe, cmd, sizeof(cmd) - 1, n)) return abi::kErrInval;
        while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r' || cmd[n - 1] == ' ')) --n;
        if (str_eq(cmd, n, "reboot") || str_eq(cmd, n, "reset") || str_eq(cmd, n, "poweroff") || str_eq(cmd, n, "halt")) {
            kcons_reclaim();
        }
        if (str_eq(cmd, n, "reboot") || str_eq(cmd, n, "reset")) {
            if (g_hal->reboot) g_hal->reboot();
            g_hal->shutdown();
        }
        if (str_eq(cmd, n, "poweroff") || str_eq(cmd, n, "halt")) {
            g_hal->shutdown();
        }
        return abi::kErrInval;
    }
    if (fd.kind == FdKind::kDevPci) {
        if ((t->caps & (abi::kCapSuper | abi::kCapServer)) == 0) {
            return abi::kErrPerm;
        }
        char cmd_buf[64];
        size_t n = sqe.len;
        if (n >= sizeof(cmd_buf)) n = sizeof(cmd_buf) - 1;
        if (n == 0) return abi::kErrInval;
        if (!copy_from_user(cmd_buf, static_cast<hal::VirtAddr>(sqe.addr), n)) {
            return abi::kErrPerm;
        }
        cmd_buf[n] = '\0';
        auto hex2 = [](const char* p, uint8_t& out) -> bool {
            uint8_t v = 0;
            for (int i = 0; i < 2; ++i) {
                char c = p[i];
                uint8_t d = 0;
                if (c >= '0' && c <= '9') d = static_cast<uint8_t>(c - '0');
                else if (c >= 'a' && c <= 'f') d = static_cast<uint8_t>(10 + c - 'a');
                else if (c >= 'A' && c <= 'F') d = static_cast<uint8_t>(10 + c - 'A');
                else return false;
                v = static_cast<uint8_t>((v << 4) | d);
            }
            out = v;
            return true;
        };
        bool is_bind = (n >= 13 && memcmp(cmd_buf, "bind ", 5) == 0);
        bool is_unbind = (n >= 14 && memcmp(cmd_buf, "unbind ", 7) == 0);
        if (!is_bind && !is_unbind) return abi::kErrInval;
        const char* p = is_bind ? (cmd_buf + 5) : (cmd_buf + 7);
        uint8_t bus = 0, slot = 0;
        if (!hex2(p, bus) || p[2] != ':' || !hex2(p + 3, slot) || p[5] != '.' ||
            p[6] < '0' || p[6] > '7') {
            return abi::kErrInval;
        }
        const uint8_t func = static_cast<uint8_t>(p[6] - '0');
        for (size_t i = 0; i < g_pci_devs.size(); ++i) {
            PciDevice& d = g_pci_devs[i];
            if (d.bus == bus && d.slot == slot && d.func == func) {
                const bool dev_allowed =
                    ((t->caps & abi::kCapSuper) != 0) ||
                    ((t->caps & (kCapServer | kCapSpawn)) == (kCapServer | kCapSpawn)) ||
                    (d.owner_pid != 0 && d.owner_pid == t->pid) ||
                    (d.cls == abi::kPciClassStorage && (t->caps & kCapBlk) != 0) ||
                    (d.cls == abi::kPciClassNetwork && (t->caps & kCapNet) != 0) ||
                    (d.cls == abi::kPciClassDisplay && (t->caps & kCapConsole) != 0) ||
                    (d.cls == abi::kPciClassMultimedia && (t->caps & kCapConsole) != 0) ||
                    (d.cls == 0x0Cu && d.sub == 0x03u && (t->caps & (kCapConsole | kCapBlk | kCapNet)) != 0) ||
                    (d.vendor == abi::kPciVendVirtio && d.device == abi::kPciDevVirtioInpModern &&
                     (t->caps & kCapConsole) != 0) ||
                    (d.vendor == abi::kPciVendVirtio && (d.device == 0x1009u || d.device == 0x1049u) &&
                     (t->caps & kCapBlk) != 0);
                if (!dev_allowed) return abi::kErrPerm;
                if (is_bind && d.owner_pid != 0 && d.owner_pid != t->pid && (t->caps & abi::kCapSuper) == 0) {
                    return abi::kErrPerm;
                }
                if (is_unbind) {
                    pci_stop_dma(d);
                    if (d.owner_pid == t->pid && (d.usb_hotplug || (d.vendor == 0x8086 && d.device == 0x15d4)))
                        pci_release_usb_msi(d, *t);
                    d.driver[0] = '\0';
                    d.owner_pid = d.dma_pid = 0;
                    return static_cast<int32_t>(n);
                }
                const char* drv = p + 7;
                while (*drv == ' ') ++drv;
                size_t dn = 0;
                while (drv[dn] != '\0' && drv[dn] != '\n' && drv[dn] != ' ' &&
                       dn + 1 < sizeof(d.driver)) {
                    d.driver[dn] = drv[dn];
                    ++dn;
                }
                d.driver[dn] = '\0';
                // Optional trailing owner PID: "bind BB:SS.F <drv> <pid>"
                const char* pidp = drv + dn;
                while (*pidp != '\0' && *pidp != '\n' && *pidp != ' ') ++pidp;
                while (*pidp == ' ') ++pidp;
                uint32_t opid = 0;
                if (*pidp >= '0' && *pidp <= '9') {
                    while (*pidp >= '0' && *pidp <= '9') {
                        opid = opid * 10u + static_cast<uint32_t>(*pidp - '0');
                        ++pidp;
                    }
                }
                d.owner_pid = opid;
                if (g_hal && g_hal->pci_read32 && g_hal->pci_write32) {
                    pci_enable_bridges(d);
                    const uint32_t cur = g_hal->pci_read32(d.bus, d.slot, d.func, abi::kPciRegCommand) & 0xFFFFu;
                    const uint32_t en = pci_command_for_driver(d, cur);
                    g_hal->pci_write32(d.bus, d.slot, d.func, abi::kPciRegCommand, en);
                    d.cmd = static_cast<uint16_t>(
                        g_hal->pci_read32(d.bus, d.slot, d.func, abi::kPciRegCommand) & 0xFFFFu);
                }
                return static_cast<int32_t>(n);
            }
        }
        return abi::kErrNoEnt;
    }
    if (fd.kind == FdKind::kProcEnv) {
        const size_t n = sqe.len;
        if (n > arg_max_bytes()) return abi::kErrTooBig;
        if (!process_of(t).env.reserve(n)) return abi::kErrNoMem;
        const bool copied = n == 0 || copy_from_user(process_of(t).env.data(), static_cast<hal::VirtAddr>(sqe.addr), n);
        const bool whole = copied && (n == 0 || process_of(t).env.data()[n - 1] == '\0');
        process_of(t).env.set_size(whole ? n : 0);
        if (!whole) return copied ? abi::kErrInval : abi::kErrPerm;
        return static_cast<int32_t>(n);
    }
    if (fd.kind == FdKind::kPipeWrite || fd.kind == FdKind::kSocket) {
        const uint32_t pidx = (fd.kind == FdKind::kSocket) ? fd.server_fid : fd.service_idx;
        if (!active_pipe(pidx)) {
            return abi::kErrBadFd;
        }
        Pipe& p = g_pipes[pidx];
        if (fd.kind == FdKind::kPipeWrite && p.read_open == 0) {
            // POSIX: SIGPIPE is raised once the syscall completes; its default action ends the writer.
            t->pending_sig_mask |= 1u << abi::kSigPipe;
            return abi::kErrReset;
        }
        const bool use_shm = (sqe.flags & abi::kSqeFlagShm) != 0;
        hal::VirtAddr src_va = static_cast<hal::VirtAddr>(sqe.addr);
        uint32_t n = sqe.len;
        if (use_shm) {
            const uint32_t sid = static_cast<uint32_t>(sqe.aux[0]);
            const hal::VirtAddr sva = shm_user_va(t, sid);
            if (!validate_shm_range(sid, sqe.offset, n) || sva == 0) {
                return abi::kErrInval;
            }
            src_va = sva + static_cast<hal::VirtAddr>(sqe.offset);
        }
        const uint32_t avail = p.space();
        if (n > avail) n = n <= kPipeBuf ? 0 : avail;
        if (n == 0) {
            if (sqe.len && nonblocking(fd, sqe)) return abi::kErrWouldBlock;
            // A producer may fill the pipe before the shell has spawned the
            // next stage on another CPU. Wake on a read or last reader close.
            if (sqe.len && (sqe.flags & abi::kSqeFlagWaitReply)) {
                t->wait_on(WaitOn::kPipe, pidx);
                t->blocked_pipe_idx = static_cast<int32_t>(pidx);
                t->blocked_pipe_dir = 2;
                *should_resched = true;
            }
            return abi::kErrAgain;
        }
        uint32_t done = 0;
        while (done < n) {
            const uint32_t at = p.tail & (p.cap - 1u);
            const uint32_t chunk = n - done < p.cap - at ? n - done : p.cap - at;
            if (!copy_from_user(p.buf + at, src_va + done, chunk)) {
                if (done == 0) return abi::kErrPerm;
                break;
            }
            p.tail += chunk;
            done += chunk;
        }
        if (fd.kind == FdKind::kSocket && !use_shm && sqe.aux[0] != 0) {
            const uint32_t pshm = static_cast<uint32_t>(sqe.aux[0]);
            if (!shm_can_access(process_idx(), pshm)) return abi::kErrPerm;
            p.passed_shm = pshm;
        }
        wake_pipe_waiters(pidx, 1);
        wake_pipe_pollers(p);
        return static_cast<int32_t>(done);
    }
    ServiceEndpoint* const server = service_of(fd);
    if (!server) return no_service(fd);
    ServiceEndpoint& svc = *server;
    abi::IpcMsg msg{};
    msg.req_id = new_req_id();
    msg.client_id = t->pid;
    msg.client_uid = t->uid;
    msg.client_gid = t->gid;
    if (resize && (!svc.is_prefix || svc.remote_cpu != 0)) return abi::kErrNotImpl;
    msg.op = sqe.opcode;
    msg.file_offset = resize ? sqe.offset : sqe.aux[1];
    msg.fid = fd.server_fid;
    msg.reserved = resize ? 0 : nonblock_flag(svc, fd, sqe) | append_flag(fd.flags);
    uint32_t pass_cap = 0;
    if (!resize && (sqe.flags & abi::kSqeFlagPassFd) != 0) {
        if (svc.remote_cpu != 0) return abi::kErrNotImpl;
        const uint32_t cfd = static_cast<uint32_t>(sqe.aux[2]);
        if (!process_of(t).fds.open(cfd)) return abi::kErrBadFd;
        const FdEntry& cfe = process_of(t).fds[cfd];
        if (cfe.kind != FdKind::kCap || cfe.service_idx == 0) return abi::kErrInval;
        pass_cap = cfe.service_idx;
        msg.reserved |= abi::kIpcFlagPassFd;
        msg.file_offset = pass_cap;
    }
    if ((msg.reserved & abi::kIpcFlagNonBlock) && svc.terminal && !svc.room()) return abi::kErrWouldBlock;

    if ((sqe.flags & abi::kSqeFlagShm) != 0) {
        const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
        if (!validate_shm_range(shm_id, sqe.offset, sqe.len)) {
            return abi::kErrInval;
        }
        svc.last_client_slot = process_idx();
        if (svc.remote_cpu != 0) {
            shm_grant_core1(shm_id);
        } else {
            shm_grant(svc.owner_task_idx, shm_id);
        }
        msg.len = sqe.len;
        msg.shm_id = shm_id;
        msg.shm_offset = static_cast<uint32_t>(sqe.offset);
        if (svc.remote_cpu != 0) {
            if (!g_xcore_to_core1.push(msg)) return abi::kErrAgain;
            ++g_zero_copy_writes;
            g_hal->ipi_send(g_sec_cpu_id);
        } else {
            if (!svc.room()) {
                return wait_service_space(t, fd.service_idx, static_cast<abi::OpCode>(sqe.opcode), should_resched);
            }
            if (pass_cap != 0) cap_retain(pass_cap);
            svc.at(svc.tail) = msg;
            ++g_zero_copy_writes;
            ++svc.tail;
            wake_service_waiters(fd.service_idx);
        }
        if ((sqe.flags & abi::kSqeFlagWaitReply) != 0) {
            t->set_state(TaskState::kBlocked);
            t->blocked_svc_idx = -1;
            t->blocked_req_id = msg.req_id;
            t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
            t->blocked_needs_reply = true;
            await_reply(*t, !service_is_streaming(svc));
            t->blocked_xcore = (svc.remote_cpu != 0);
            t->pending_ipc_done = false;
            t->pending_ipc_op = static_cast<uint8_t>(abi::OpCode::kWrite);
            *should_resched = true;
            return abi::kErrAgain;
        }
        return static_cast<int32_t>(sqe.len);
    }

    uint32_t len = sqe.len;
    if (len > sizeof(abi::IpcMsg::data)) {
        len = sizeof(abi::IpcMsg::data);
    }
    msg.len = len;
    msg.shm_id = 0;
    msg.shm_offset = 0;
    if (len > 0 && !copy_from_user(msg.data, static_cast<hal::VirtAddr>(sqe.addr), len)) {
        return abi::kErrPerm;
    }
    if (svc.remote_cpu != 0) {
        if (!g_xcore_to_core1.push(msg)) return abi::kErrAgain;
        g_hal->ipi_send(g_sec_cpu_id);
    } else {
        if (!svc.room()) {
            return wait_service_space(t, fd.service_idx, static_cast<abi::OpCode>(sqe.opcode), should_resched);
        }
        if (pass_cap != 0) cap_retain(pass_cap);
        svc.at(svc.tail) = msg;
        ++svc.tail;
        wake_service_waiters(fd.service_idx);
    }
    // On SMP an exiting disk program can race cons-srv on the same UART.
    // Keep its inline write completion, but let the terminal drain before
    // resuming the caller. Pipes and redirected output do not use this path.
    // A resize has no payload to complete early; its status is the server's reply.
    const bool wait_reply = resize || (sqe.flags & abi::kSqeFlagWaitReply) != 0;
    const bool drain_console = t->reserve_stdio && svc.owner_task_idx != process_idx() && svc.terminal;
    if (wait_reply || drain_console) {
        t->set_state(TaskState::kBlocked);
        t->blocked_svc_idx = -1;
        t->blocked_req_id = msg.req_id;
        t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
        t->blocked_needs_reply = wait_reply;
        await_reply(*t, !service_is_streaming(svc));
        t->blocked_xcore = (svc.remote_cpu != 0);
        t->pending_ipc_done = false;
        t->pending_ipc_op = sqe.opcode;
        *should_resched = true;
        if (wait_reply) return abi::kErrAgain;
    }
    return static_cast<int32_t>(len);
}

// Counts the sampled task/PC (with_caller: task/PC/caller) keys in an open-addressed table and lists the most frequent.
void perf_pc_table(kern::String& out, uint32_t n, bool with_caller, uint32_t top) {
    struct Hit {
        uint32_t task;
        hal::Word pc, caller;
        uint32_t n;
    };
    size_t cap = 64;
    while (cap < 2u * n) cap *= 2;
    kern::Vec<Hit> tab;
    if (!tab.reserve(cap)) return;
    for (size_t i = 0; i < cap; ++i) tab.push_back(Hit{0u, 0u, 0u, 0u});
    for (uint32_t i = 0; i < n; ++i) {
        const PcSample sm = g_pc_ring[i];
        const hal::Word caller = with_caller ? sm.caller : 0;
        size_t h = (static_cast<size_t>(sm.pc) * 2654435761u ^ static_cast<size_t>(caller) * 40503u ^ sm.task) & (cap - 1);
        while (tab[h].n && (tab[h].task != sm.task || tab[h].pc != sm.pc || tab[h].caller != caller)) h = (h + 1) & (cap - 1);
        if (!tab[h].n) tab[h].task = sm.task, tab[h].pc = sm.pc, tab[h].caller = caller;
        ++tab[h].n;
    }
    for (uint32_t k = 0; k < top; ++k) {
        size_t best = cap;
        for (size_t h = 0; h < cap; ++h)
            if (tab[h].n && (best == cap || tab[h].n > tab[best].n)) best = h;
        if (best == cap) break;
        if (with_caller)
            out.fmt("call #%u %llx %llx %u\n", tab[best].task, static_cast<unsigned long long>(tab[best].pc),
                    static_cast<unsigned long long>(tab[best].caller), tab[best].n);
        else
            out.fmt("pc #%u %llx %u\n", tab[best].task, static_cast<unsigned long long>(tab[best].pc), tab[best].n);
        tab[best].n = 0;
    }
    tab.release();
}

void perf_pc_report(kern::String& out) {
    const uint32_t taken = __atomic_load_n(&g_pc_pos, __ATOMIC_ACQUIRE);
    const uint32_t n = taken < g_pc_ring.size() ? taken : static_cast<uint32_t>(g_pc_ring.size());
    out.fmt("pc samples=%u window=%u\n", taken, static_cast<uint32_t>(g_pc_ring.size()));
    perf_pc_table(out, n, false, 48);
    perf_pc_table(out, n, true, 48);
}

int32_t handle_read(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == static_cast<uint8_t>(abi::OpCode::kRead)) {
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        t->cqe_flags = t->pending_ipc_flags;
        t->pending_ipc_flags = 0;
        if (t->pending_ipc_status < 0) return t->pending_ipc_status;
        if (t->pending_ipc_status > 0 || (sqe.flags & abi::kSqeFlagWaitReply) != 0) return t->pending_ipc_status;
        return static_cast<int32_t>(sqe.len);
    }
    if (!process_of(t).fds.open(sqe.handle)) {
        return abi::kErrBadFd;
    }
    const FdEntry& fd = process_of(t).fds[sqe.handle];
    if ((fd.flags & abi::kOpenRead) == 0) {
        return abi::kErrPerm;
    }
    if (fd.kind == FdKind::kPipeRead || fd.kind == FdKind::kSocket) {
        if (!active_pipe(fd.service_idx)) {
            return abi::kErrBadFd;
        }
        Pipe& p = g_pipes[fd.service_idx];
        const uint32_t avail = p.tail - p.head;
        if (avail == 0) {
            if (p.write_open == 0) return 0;
            if (nonblocking(fd, sqe)) return abi::kErrWouldBlock;
            t->wait_on(WaitOn::kPipe, fd.service_idx);
            t->blocked_pipe_idx = static_cast<int32_t>(fd.service_idx);
            t->blocked_pipe_dir = 1;
            *should_resched = true;
            return abi::kErrAgain;
        }
        const bool use_shm = (sqe.flags & abi::kSqeFlagShm) != 0;
        hal::VirtAddr dst_va = static_cast<hal::VirtAddr>(sqe.addr);
        uint32_t n = sqe.len;
        if (use_shm) {
            const uint32_t sid = static_cast<uint32_t>(sqe.aux[0]);
            const hal::VirtAddr sva = shm_user_va(t, sid);
            if (!validate_shm_range(sid, sqe.offset, n) || sva == 0) {
                return abi::kErrInval;
            }
            dst_va = sva + static_cast<hal::VirtAddr>(sqe.offset);
        }
        if (n > avail) n = avail;
        uint32_t done = 0;
        while (done < n) {
            const uint32_t at = p.head & (p.cap - 1u);
            const uint32_t chunk = n - done < p.cap - at ? n - done : p.cap - at;
            if (!copy_to_user(dst_va + done, p.buf + at, chunk)) {
                if (done > 0) wake_pipe_waiters(fd.service_idx, 2);
                if (done > 0) wake_pipe_pollers(p);
                return (done > 0) ? static_cast<int32_t>(done) : abi::kErrPerm;
            }
            p.head += chunk;
            done += chunk;
        }
        if (fd.kind == FdKind::kSocket && !use_shm && sqe.aux[0] != 0) {
            const uint32_t pshm = p.passed_shm;
            p.passed_shm = 0;
            if (pshm != 0) shm_grant(process_idx(), pshm);
            copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &pshm, sizeof(pshm));
        }
        wake_pipe_waiters(fd.service_idx, 2);
        wake_pipe_pollers(p);
        return static_cast<int32_t>(done);
    }
    if (fd.kind == FdKind::kTicks) {
        if (sqe.len < sizeof(uint64_t)) {
            return abi::kErrInval;
        }
        uint64_t ticks = g_timer_ticks;
        if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &ticks, sizeof(ticks))) {
            return abi::kErrPerm;
        }
        return static_cast<int32_t>(sizeof(ticks));
    }
    if (fd.kind == FdKind::kProcFds) {
        Task* target = find_task_by_id(fd.server_fid);
        if (!target) return abi::kErrNoEnt;
        kern::String out;
        for (size_t i = 0; i < process_of(target).fds.size(); ++i) {
            const FdKind k = process_of(target).fds[i].kind;
            if (k == FdKind::kNone) continue;
            if (!out.empty()) out += ' ';
            out.fmt("%u:", static_cast<unsigned int>(i));
            if (k == FdKind::kService) {
                const ServiceEndpoint* svc = service_of(process_of(target).fds[i]);
                out.fmt("svc(%s)", svc ? svc->path.data() : "ended");
            } else if (k == FdKind::kTicks) { out += "ticks"; }
            else if (k == FdKind::kPipeRead) { out += "pipe-r"; }
            else if (k == FdKind::kPipeWrite) { out += "pipe-w"; }
            else if (k == FdKind::kSocket) { out += "sock"; }
            else { out += "vfs"; }
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcPerf) {
        kern::String out;
        out.fmt("ticks=%llu sw=%u sys=%u ipc=%u zc=%u irqw=%u irqh=%u irqto=%u cow=%u dem=%u cpus=%u lspin=%llu\n",
                static_cast<unsigned long long>(g_timer_ticks),
                g_context_switches, g_perf_syscalls, g_ipc_replies, g_zero_copy_writes,
                g_perf_irq_waits, g_perf_irq_hits, g_perf_irq_timeouts,
                g_cow_faults, g_demand_faults, g_online_cpu_count,
                static_cast<unsigned long long>(__atomic_load_n(&g_kern_lock_spins, __ATOMIC_RELAXED)));
        for (uint32_t c = g_online_cpus.next(0); c != kern::CpuSet::kNone; c = g_online_cpus.next(c + 1u)) {
            const bool idle = __atomic_load_n(&g_per_cpu[c].idle, __ATOMIC_RELAXED) != 0u;
            const uint32_t idle_ticks = static_cast<uint32_t>(idle_time(g_per_cpu[c], g_hal->timer_now()) / g_tick_interval);
            out.fmt("cpu%u t=%u sw=%u sys=%u ipi=%u idle=%u it=%u wake=%u\n",
                    c, g_per_cpu[c].ticks, g_per_cpu[c].switches, g_per_cpu[c].syscalls,
                    g_per_cpu[c].ipi_count, idle ? 1u : 0u, idle_ticks, g_per_cpu[c].wakeups);
        }
        for (size_t i = 0; i < g_task_count; ++i) {
            if (g_tasks[i].state == TaskState::kUnused || g_tasks[i].state == TaskState::kExited) continue;
            const uint32_t core = (g_tasks[i].running_on_cpu >= 0)
                ? static_cast<uint32_t>(g_tasks[i].running_on_cpu)
                : g_tasks[i].last_cpu;
            out.fmt("#%u %s st=%c c=%u t=%u sw=%u sys=%u pg=%u\n",
                    g_tasks[i].id, g_tasks[i].name,
                    g_tasks[i].status_char(),
                    core, g_tasks[i].cpu_ticks, g_tasks[i].switches, g_tasks[i].syscalls,
                    static_cast<uint32_t>(g_tasks[i].owned.size()));
        }
        if (__atomic_load_n(&g_pc_on, __ATOMIC_ACQUIRE)) perf_pc_report(out);
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcTaskStats) {
        kern::String out;
        // Reserve before formatting so low memory returns an error instead of half a sample.
        if (!out.reserve(192 + g_task_count * 112)) return abi::kErrNoMem;
        const uint64_t now = g_hal->timer_now();
        uint64_t idle = 0;
        for (uint32_t c = g_online_cpus.next(0); c != kern::CpuSet::kNone; c = g_online_cpus.next(c + 1u))
            idle += idle_time(g_per_cpu[c], now);
        out.fmt("%llu %llu %u %u %llu %llu %u %u %u\n",
                static_cast<unsigned long long>(timer_to_us(now - g_clock_start)),
                static_cast<unsigned long long>(timer_to_us(idle)), g_online_cpu_count,
                static_cast<uint32_t>(g_boot->page_size / 1024),
                static_cast<unsigned long long>(g_pmm.total_usable_bytes() / 1024),
                static_cast<unsigned long long>(g_pmm.free_pages()) * (kern::Pmm::kPageSize / 1024),
                (g_load_avg[0] * 100 + 1024) / 2048, (g_load_avg[1] * 100 + 1024) / 2048,
                (g_load_avg[2] * 100 + 1024) / 2048);
        for (size_t i = 0; i < g_task_count; ++i) {
            Task& p = g_tasks[i];
            if (p.state == TaskState::kUnused || p.is_thread) continue;
            uint32_t ticks = __atomic_load_n(&p.cpu_ticks, __ATOMIC_RELAXED);
            char state = p.status_char();
            for_threads(p, [&](Task& thread) {
                ticks += __atomic_load_n(&thread.cpu_ticks, __ATOMIC_RELAXED);
                if (thread.runnable()) state = 'R';
            });
            const bool visible = (t->caps & kCapSuper) != 0 || p.pid == t->pid || p.uid == t->uid;
            const auto rss = visible ? static_cast<long long>(resident_pages(p)) : -1LL;
            char name[32];
            const char* command = p.name;
            if (visible && str_eq("elf-exec", sizeof("elf-exec") - 1, p.name) &&
                p.args.size() && p.args.data()[0]) {
                command = p.args.data();
                for (const char* c = command; *c; ++c) if (*c == '/' && c[1]) command = c + 1;
            }
            size_t n = 0;
            while (n + 1 < sizeof(name) && command[n]) {
                const auto c = static_cast<unsigned char>(command[n]);
                name[n++] = c >= 32 && c < 127 ? static_cast<char>(c) : '?';
            }
            name[n] = '\0';
            out.fmt("%u %u %u %c %u %lld %s\n", p.id, p.id_round,
                    static_cast<uint32_t>(p.uid), state, ticks, rss, name);
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcTop) {
        kern::String out;
        for (size_t i = 0; i < g_task_count; ++i) {
            if (g_tasks[i].state == TaskState::kUnused || g_tasks[i].state == TaskState::kExited) continue;
            if (!out.empty()) out += ' ';
            uint32_t nfd = 0;
            for (size_t f = 0; f < g_tasks[i].fds.size(); ++f) {
                if (g_tasks[i].fds[f].kind != FdKind::kNone) ++nfd;
            }
            const uint32_t core = (g_tasks[i].running_on_cpu >= 0)
                ? static_cast<uint32_t>(g_tasks[i].running_on_cpu)
                : g_tasks[i].last_cpu;
            out.fmt("#%u:%s(%c,c=%u,t=%u,sw=%u,pg=%u,fds=%u)",
                    g_tasks[i].id, g_tasks[i].name,
                    g_tasks[i].status_char(),
                    core, g_tasks[i].cpu_ticks, g_tasks[i].switches,
                    static_cast<uint32_t>(g_tasks[i].owned.size()), nfd);
        }
        for (uint32_t c = g_online_cpus.next(0); c != kern::CpuSet::kNone; c = g_online_cpus.next(c + 1u)) {
            out.fmt(" c%u(t=%u,sw=%u)", c, g_per_cpu[c].ticks, g_per_cpu[c].switches);
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcMeminfo) {
        uint32_t shm_active = 0;
        {
            kern::SpinLockGuard sg(g_shm_lock);
            for (const ShmObject& o : g_shm) {
                if (o.pa0 != 0) ++shm_active;
            }
        }
        uint32_t active_tasks = 0;
        for (size_t i = 0; i < g_task_count; ++i) {
            if (g_tasks[i].state == TaskState::kRunnable || g_tasks[i].state == TaskState::kBlocked) ++active_tasks;
        }
        kern::String out;
        out.fmt("free_pages=%llu total_pages=%llu shm_active=%u c1_cache=%u tasks=%u cow=%u demand=%u pt=%u stack=%u",
                static_cast<unsigned long long>(g_pmm.free_pages()),
                static_cast<unsigned long long>(g_pmm.total_usable_bytes() >> 12),
                shm_active, static_cast<uint32_t>(g_c1_pmm.count), active_tasks,
                g_cow_faults, g_demand_faults, g_pt_pages_alloc, g_stack_grows);
        uint32_t zombies = 0;
        size_t zombie_pages = 0;
        for (uint32_t i : tasks_in(TaskState::kExited)) {
            if (g_tasks[i].is_thread) continue;
            ++zombies;
            zombie_pages += resident_pages(g_tasks[i]);
        }
        out.fmt(" shm_pages=%llu user_pages=%llu kernel_pages=%llu zombies=%u zombie_pages=%llu",
                static_cast<unsigned long long>(g_pmm.used_pages(kern::PageUse::kShm)),
                static_cast<unsigned long long>(g_pmm.used_pages(kern::PageUse::kUser)),
                static_cast<unsigned long long>(g_pmm.used_pages(kern::PageUse::kKernel)),
                zombies, static_cast<unsigned long long>(zombie_pages));
        swap_format_meminfo(out);
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcSwaps) {
        kern::String out;
        swap_format_swaps(out);
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcShm) {
        kern::String out;
        {
            kern::SpinLockGuard sg(g_shm_lock);
            for (size_t o = 0; o < g_shm.size(); ++o) {
                if (g_shm[o].pa0 == 0) continue;
                const auto id = static_cast<uint32_t>(o + 1u);
                out.fmt("id=%u pages=%u refs=%u owner=%u%s", id, g_shm[o].npages, g_shm[o].refs, g_shm[o].owner,
                        g_shm[o].owner == 0 || find_task_by_id(g_shm[o].owner) ? "" : "(ended)");
                for (size_t i = 0; i < g_task_count; ++i)
                    if (g_tasks[i].state != TaskState::kUnused && g_tasks[i].vm.shm(id)) out.fmt(" #%u:%s", g_tasks[i].id, g_tasks[i].name);
                out += '\n';
            }
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcCwd) {
        return emit_read_result(sqe, process_of(t).cwd.data(), process_of(t).cwd.size());
    }
    if (fd.kind == FdKind::kProcArgv) {
        return emit_read_result(sqe, process_of(t).args.data(), process_of(t).args.size(), false);
    }
    if (fd.kind == FdKind::kProcArgs) {
        // Legacy text form: the packed strings joined by single spaces.
        const size_t n = process_of(t).args.empty() ? 0u : process_of(t).args.size() - 1u;
        kern::ByteBuf text{};
        if (!text.reserve(n)) return abi::kErrNoMem;
        const char* src = process_of(t).args.data();
        for (size_t i = 0; i < n; ++i) text.data()[i] = src[i] == '\0' ? ' ' : src[i];
        text.set_size(n);
        const int32_t rc = emit_read_result(sqe, text.data(), n, false);
        text.release();
        return rc;
    }
    if (fd.kind == FdKind::kProcEnv) {
        return emit_read_result(sqe, process_of(t).env.data(), process_of(t).env.size());
    }
    if (fd.kind == FdKind::kBootElf) {
        if (fd.server_fid >= g_boot->module_count) return abi::kErrNoEnt;
        const hal::BootModule* mod = &g_boot->modules[fd.server_fid];
        const size_t off = static_cast<size_t>(sqe.aux[1]);
        if (off >= mod->size) return 0;
        return emit_read_span(sqe, mod->data + off, mod->size - off, false);
    }
    if (fd.kind == FdKind::kDevBusDir) {
        kern::String out;
        const uint32_t bus = fd.service_idx >> 24;
        const uint32_t idx = fd.service_idx & 0xFFFFFFu;
        auto add_entry = [&](const char* name, size_t nlen, bool is_dir) {
            const char* p = out.data();
            const size_t ol = out.size();
            size_t pos = 0;
            while (pos < ol) {
                size_t end = pos;
                while (end < ol && p[end] != '\0') ++end;
                size_t el = end - pos;
                if (el > 0 && p[pos + el - 1] == '/') --el;
                if (el == nlen && memcmp(p + pos, name, nlen) == 0) return;
                pos = (end < ol) ? (end + 1) : ol;
            }
            if (!out.empty()) out += '\0';
            out.append(name, nlen);
            if (is_dir) out += '/';
        };
        auto add_words = [&](const char* s) {
            while (*s) {
                const char* start = s;
                while (*s && *s != ' ') ++s;
                if (s > start) {
                    if (!out.empty()) out += '\0';
                    out.append(start, static_cast<size_t>(s - start));
                }
                while (*s == ' ') ++s;
            }
        };
        if (bus == 0) { // /dev/bus
            for (size_t i = 0; i < g_services.size(); ++i) {
                if (!g_services[i].active) continue;
                if (!prefix_matches(g_services[i].path.data(), g_services[i].path.size(), "/dev/bus", 8)) continue;
                const char* sub = g_services[i].path.data() + 9;
                size_t sl = 0;
                while (sub[sl] != '\0' && sub[sl] != '/') ++sl;
                if (sl > 0) add_entry(sub, sl, g_services[i].is_prefix || sub[sl] == '/');
            }
            if (!g_pci_devs.empty()) add_entry("pci", 3, true);
            if (g_isa_dev_count > 0) add_entry("isa", 3, true);
            if (!g_dt_bus_devs.empty()) add_entry("platform", 8, true);
        } else if (bus == 1) { // /dev/bus/pci or /dev/bus/pci/<bdf>
            if (idx == 0xFFFFFFu) {
                for (size_t i = 0; i < g_pci_devs.size(); ++i) {
                    const PciDevice& d = g_pci_devs[i];
                    if (i > 0) out += '\0';
                    out.fmt("%02x:%02x.%u/", d.bus, d.slot, d.func);
                }
            } else if (idx < g_pci_devs.size()) {
                add_words("vendor device class subclass irq enabled bus_master driver name bars");
            }
        } else if (bus == 2) { // /dev/bus/isa or /dev/bus/isa/<pnp_id>:<nn>
            if (idx == 0xFFFFFFu) {
                for (size_t i = 0; i < g_isa_dev_count; ++i) {
                    if (i > 0) out += '\0';
                    format_isa_dev_name(i, out);
                    out += '/';
                }
            } else if (idx < g_isa_dev_count) {
                add_words("id name csn io mem irq dma");
            }
        } else if (bus == 3) { // /dev/bus/platform or /dev/bus/platform/<addr>.<name>
            if (idx == 0xFFFFFFu) {
                for (size_t i = 0; i < g_dt_bus_devs.size(); ++i) {
                    if (!out.empty()) out += '\0';
                    out += g_dt_bus_devs[i].name;
                    out += '/';
                }
            } else if (idx < g_dt_bus_devs.size()) {
                add_words(g_dt_bus_devs[idx].dt_path[0] != '\0'
                              ? "compatible mmio size irq dt_path"
                              : "compatible mmio size irq");
            }
        } else if (bus == 4) { // /dev/cpu or /dev/cpu/cpu<N>
            if (idx == 0xFFFFFFu) {
                for (uint32_t i = 0; i < g_boot->cpu_count; ++i) {
                    if (!out.empty()) out += '\0';
                    out.fmt("cpu%u/", i);
                }
            } else if (idx < g_boot->cpu_count) {
                add_words("info topology arch platform vendor online");
            }
        } else if (bus == 5 && idx < g_services.size() && g_services[idx].active) {
            // Dynamic intermediate directory under /dev (e.g. /dev/hwmon, /dev/snd).
            const char* full = g_services[idx].path.data();
            const size_t pfx_len = fd.server_fid;
            for (size_t i = 0; i < g_services.size(); ++i) {
                if (!g_services[i].active) continue;
                if (!prefix_matches(g_services[i].path.data(), g_services[i].path.size(), full, pfx_len)) continue;
                const char* sub = g_services[i].path.data() + pfx_len + 1;
                size_t sl = 0;
                while (sub[sl] != '\0' && sub[sl] != '/') ++sl;
                if (sl > 0) add_entry(sub, sl, g_services[i].is_prefix || sub[sl] == '/');
            }
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevBusAttr) {
        const uint32_t bus = fd.service_idx >> 24;
        const uint32_t idx = fd.service_idx & 0xFFFFFFu;
        const uint32_t aid = fd.server_fid;
        if (bus == 4 && idx < g_boot->cpu_count && (aid == 3 || aid == 5 || aid == 6)) {
            if (g_online_cpus.test(idx) && current_cpu() != idx) {
                if (!t->cpu_probe_restore) {
                    t->cpu_probe_saved_cpus.assign(affinity(*t));
                    t->cpu_probe_restore = true;
                }
                affinity(*t).reset();
                affinity(*t).set(idx);
                kick_idle_cpu_for(t->slot);
                *should_resched = true;
                return abi::kErrAgain;
            }
            if (t->cpu_probe_restore) {
                affinity(*t).assign(t->cpu_probe_saved_cpus);
                t->cpu_probe_restore = false;
            }
        }
        kern::String out;
        format_dev_bus_attr(bus, idx, aid, out);
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevKcons) {
        if (__atomic_load_n(&g_kcons_owner_id, __ATOMIC_ACQUIRE) != static_cast<int32_t>(t->pid)) return abi::kErrBadFd;
        const bool shm = (sqe.flags & abi::kSqeFlagShm) != 0;
        const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
        if (shm && !validate_shm_range(shm_id, sqe.offset, sqe.len)) return abi::kErrInval;
        size_t done = 0;
        while (done < sqe.len) {
            char tmp[512];
            size_t n = 0;
            {
                kern::SpinLockGuard klg(g_klog_lock);
                n = kcons_take_locked(tmp, sqe.len - done < sizeof(tmp) ? sqe.len - done : sizeof(tmp));
            }
            if (n == 0) break;
            if (shm) shm_write_bytes(shm_id, sqe.offset + done, tmp, n);
            else if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.addr + done), tmp, n)) return abi::kErrPerm;
            done += n;
        }
        return static_cast<int32_t>(done);
    }
    if (fd.kind == FdKind::kDevKlog) {
        // Copied out in pieces: the SHM and user copies must not run under g_klog_lock.
        const bool shm = (sqe.flags & abi::kSqeFlagShm) != 0;
        const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
        if (shm && !validate_shm_range(shm_id, sqe.offset, sqe.len)) return abi::kErrInval;
        const size_t off = static_cast<size_t>(sqe.aux[1]);
        size_t done = 0;
        while (done < sqe.len) {
            char tmp[512];
            size_t n = 0;
            {
                kern::SpinLockGuard klg(g_klog_lock);
                n = klog_read(tmp, off + done, sqe.len - done < sizeof(tmp) ? sqe.len - done : sizeof(tmp));
            }
            if (n == 0) break;
            if (shm) shm_write_bytes(shm_id, sqe.offset + done, tmp, n);
            else if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.addr + done), tmp, n)) return abi::kErrPerm;
            done += n;
        }
        if (shm && done < sqe.len) {
            const char nul = '\0';
            shm_write_bytes(shm_id, sqe.offset + done, &nul, 1);
        }
        return static_cast<int32_t>(done);
    }
    if (fd.kind == FdKind::kDevNull) {
        if ((sqe.flags & abi::kSqeFlagShm) != 0 && sqe.len > 0) {
            const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
            if (validate_shm_range(shm_id, sqe.offset, 1u)) {
                const char nul = '\0';
                shm_write_bytes(shm_id, sqe.offset, &nul, 1);
            }
        }
        return 0;
    }
    if (fd.kind == FdKind::kDevZero) {
        static const uint8_t kZeros[4096]{};
        constexpr size_t kMaxZeroRead = 262144u;
        size_t rem = (sqe.len > kMaxZeroRead) ? kMaxZeroRead : sqe.len;
        if ((sqe.flags & abi::kSqeFlagShm) != 0) {
            const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
            if (!validate_shm_range(shm_id, sqe.offset, static_cast<uint32_t>(rem))) return abi::kErrInval;
            size_t done = 0;
            while (done < rem) {
                const size_t c = (rem - done > sizeof(kZeros)) ? sizeof(kZeros) : (rem - done);
                shm_write_bytes(shm_id, sqe.offset + done, kZeros, c);
                done += c;
            }
            return static_cast<int32_t>(rem);
        }
        size_t done = 0;
        while (done < rem) {
            const size_t c = (rem - done > sizeof(kZeros)) ? sizeof(kZeros) : (rem - done);
            if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.addr + done), kZeros, c)) return abi::kErrPerm;
            done += c;
        }
        return static_cast<int32_t>(rem);
    }
    if (fd.kind == FdKind::kProcLoadAvg) {
        kern::String out;
        for (unsigned i = 0; i < 3; ++i) {
            const uint32_t hundredths = (g_load_avg[i] * 100 + 1024) / 2048;
            if (i) out += " ";
            out.fmt("%u.%02u", hundredths / 100, hundredths % 100);
        }
        out += "\n";
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcCpuidle) {
        kern::String out;
        for (uint32_t i = 0; i < g_idle_count; ++i) {
            const hal::IdleState& st = g_idle_choices[i].info;
            out.fmt("state%u %s latency_us=%u residency_us=%u%s\n", i, st.name, st.latency_us, st.residency_us, st.watches ? " watches" : "");
        }
        const uint64_t khz = g_boot->timer_freq_hz / 1000u;
        for (uint32_t c = g_online_cpus.next(0); c != kern::CpuSet::kNone; c = g_online_cpus.next(c + 1u)) {
            const uint64_t now = g_hal->timer_now(), idle = idle_time(g_per_cpu[c], now);
            out.fmt("cpu%u busy_us=%llu idle_us=%llu brief_us=%llu wake=%u empty=%u", c, static_cast<unsigned long long>(timer_to_us(now - g_clock_start - idle)),
                    static_cast<unsigned long long>(timer_to_us(idle)), static_cast<unsigned long long>(timer_to_us(g_per_cpu[c].idle_brief)),
                    g_per_cpu[c].wakeups, g_per_cpu[c].empty_wakeups);
            for (uint32_t i = 0; i < g_idle_count; ++i) {
                const IdleUse& u = g_idle_use[static_cast<size_t>(c) * g_idle_limit + i];
                out.fmt(" %s=%u/%llums", g_idle_choices[i].info.name, u.entries,
                        static_cast<unsigned long long>(u.time / (khz ? khz : 1u)));
            }
            out += '\n';
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcLimits) {
        kern::String out;
        out.fmt("fds_per_task=%llu tasks=%llu tasks_used=%llu pipe_pages=%llu pipe_pages_used=%llu "
                "queue=%u binds=%llu cpus=%u\n",
                static_cast<unsigned long long>(g_fd_limit), static_cast<unsigned long long>(g_tasks.limit()),
                static_cast<unsigned long long>(g_task_count), static_cast<unsigned long long>(g_pipe_page_limit),
                static_cast<unsigned long long>(g_pipe_pages), g_service_queue_max,
                static_cast<unsigned long long>(g_bind_limit), static_cast<unsigned>(g_online_cpus.count()));
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcUptime) {
        const uint64_t ms = g_timer_ticks * 10ULL;
        const uint64_t sec = ms / 1000u;
        kern::String out;
        out.fmt("uptime_s=%llu uptime_ms=%llu ticks=%llu\n",
                static_cast<unsigned long long>(sec),
                static_cast<unsigned long long>(ms),
                static_cast<unsigned long long>(g_timer_ticks));
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcPerf) {
        g_perf_syscalls = 0;
        g_perf_irq_waits = 0;
        g_perf_irq_timeouts = 0;
        g_perf_irq_hits = 0;
        g_cow_faults = 0;
        g_demand_faults = 0;
        __atomic_store_n(&g_kern_lock_spins, 0u, __ATOMIC_RELAXED);
        for (size_t i = 0; i < g_task_count; ++i) {
            g_tasks[i].cpu_ticks = 0;
            g_tasks[i].child_cpu_ticks = 0;
            g_tasks[i].syscalls = 0;
            g_tasks[i].switches = 0;
        }
        return static_cast<int32_t>(sqe.len);
    }
    if (fd.kind == FdKind::kDevIommu) {
        hal::IommuStatus st{};
        if (g_hal->iommu_status) (void)g_hal->iommu_status(&st);
        abi::VmCaps vc{};
        if (g_hal->vm_query) (void)g_hal->vm_query(&vc);
        kern::String out;
        out.fmt("iommu=%s units=%u active=%u domains=%u events=%u",
                st.kind ? st.kind : "none", st.units, st.active ? 1u : 0u, st.domains, st.events);
        if (st.events > 0) {
            out.fmt(" last_code=0x%x last_bdf=0x%04x last_addr=0x%llx",
                    st.last_event_code, st.last_event_bdf, static_cast<unsigned long long>(st.last_event_addr));
        }
        out.fmt("\nvm=%s caps=0x%x rev=%u max_vcpus=%u max_gpa=0x%llx\n",
                abi::vm_backend_name(vc.backend), vc.caps, vc.revision, vc.max_vcpus,
                static_cast<unsigned long long>(vc.max_gpa));
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcVersion) {
        kern::String out;
        out += "krnl " KRNL_VERSION " (" KRNL_GIT_REV ", " __DATE__ " " __TIME__ ") ";
        out += g_boot->arch_name;
        out += ' ';
        out += g_boot->platform_name;
        out += '\n';
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcCmdline) {
        kern::String out;
        if (g_boot && g_boot->cmdline && g_boot->cmdline[0]) out += g_boot->cmdline;
        out += '\n';
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevAcpi) {
        kern::String out;
        if (g_boot->acpi_lapic_base != 0 || g_boot->acpi_ecam_base != 0 ||
            g_boot->acpi_pm1a_cnt != 0 || g_boot->acpi_hpet_base != 0) {
            out.fmt("acpi=ok cpus=%u lapic=0x%llx ioapic=0x%llx hpet=0x%llx",
                    g_boot->acpi_cpu_count ? g_boot->acpi_cpu_count : g_boot->cpu_count,
                    static_cast<unsigned long long>(g_boot->acpi_lapic_base),
                    static_cast<unsigned long long>(g_boot->acpi_ioapic_base),
                    static_cast<unsigned long long>(g_boot->acpi_hpet_base));
            if (g_boot->acpi_hpet_hz != 0) {
                out.fmt(" hpet_hz=%llu", static_cast<unsigned long long>(g_boot->acpi_hpet_hz));
            }
            out.fmt(" ecam=0x%llx bus=0..%u pm1a=0x%llx",
                    static_cast<unsigned long long>(g_boot->acpi_ecam_base),
                    g_boot->acpi_ecam_end_bus,
                    static_cast<unsigned long long>(g_boot->acpi_pm1a_cnt));
            if (g_boot->acpi_s5_valid) out.fmt(" s5=%u", g_boot->acpi_s5_typa);
            out.fmt(" aml_objs=%u prt=%u rsdp=0x%llx\n", g_boot->acpi_aml_nodes, g_boot->acpi_prt_count,
                    static_cast<unsigned long long>(g_boot->acpi_rsdp));
        } else {
            out.fmt("acpi=none cpus=%u\n", g_boot->cpu_count);
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevDtDir) {
        hal::fdt::FdtView fdt;
        if (!open_boot_fdt(fdt)) return 0;
        kern::String out;
        dt_list_dir(fdt, fd.service_idx, out);
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevDtProp) {
        hal::fdt::FdtView fdt;
        if (!open_boot_fdt(fdt)) return 0;
        const uint8_t* const sbase = fdt.struct_data();
        const uint32_t ssize = fdt.struct_size();
        const uint32_t off = fd.service_idx;
        if (!sbase || off + 12u > ssize || abi::rd_be32(sbase + off) != hal::fdt::kTokProp) return 0;
        const uint32_t plen = abi::rd_be32(sbase + off + 4u);
        if (off + 12u + plen > ssize) return 0;
        return emit_read_result(sqe, sbase + off + 12u, plen);
    }
    if (fd.kind == FdKind::kDevIsa) {
        kern::String out;
        if (g_isa_dev_count == 0) {
            out += "none\n";
        } else {
            for (size_t i = 0; i < g_isa_dev_count; ++i) {
                const abi::IsaDevice& d = g_isa_devs[i];
                out.fmt("isa%u csn=%u id=%s",
                        static_cast<unsigned>(i),
                        static_cast<unsigned>(d.csn),
                        d.pnp_id[0] ? d.pnp_id : "PNP0000");
                if (d.io_base != 0) {
                    out.fmt(" io=0x%x/%u", static_cast<unsigned>(d.io_base), static_cast<unsigned>(d.io_len));
                }
                if (d.mem_len != 0) {
                    out.fmt(" mem=0x%x/0x%x", static_cast<unsigned>(d.mem_base), static_cast<unsigned>(d.mem_len));
                }
                out.fmt(" irq=%u", static_cast<unsigned>(d.irq));
                if (d.dma != abi::kIsaNoDma) {
                    out.fmt(" dma=%u", static_cast<unsigned>(d.dma));
                }
                if (d.is_pnp) out += " pnp=1";
                out.fmt(" name=%s\n", d.name[0] ? d.name : abi::isa_pnp_device_name(d.pnp_id));
            }
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevPci) {
        kern::String out;
        if (g_pci_devs.empty()) {
            out += "none\n";
        } else {
            for (size_t i = 0; i < g_pci_devs.size(); ++i) {
                const PciDevice& d = g_pci_devs[i];
                const kern::pci::Bar& b0 = d.bars[0];
                const bool enabled = pci_responds(d);
                out.fmt("%02x:%02x.%u %04x:%04x cls=%02x:%02x enabled=%u ",
                        d.bus, d.slot, d.func, d.vendor, d.device, d.cls, d.sub, enabled ? 1u : 0u);
                if (!enabled) {
                    out.fmt("name=%s\n", abi::pci_device_name(d.vendor, d.device, d.cls, d.sub));
                    continue;
                }
                out += "bar0=0x";
                if (b0.addr > 0xFFFFFFFFULL) {
                    out.fmt("%08x", static_cast<uint32_t>(b0.addr >> 32));
                }
                out.fmt("%08x(%s", static_cast<uint32_t>(b0.addr & 0xFFFFFFFFu),
                        (b0.flags & abi::kPciBarIo) ? "io" : "mmio");
                if (b0.size != 0) out.fmt(",%llu", static_cast<unsigned long long>(b0.size));
                if (d.msi_cap != 0) out += ",msi";
                if (d.msix_cap != 0) out += ",msix";
                out.fmt(") irq=%u bm=%u drv=%s",
                        d.irq, ((d.cmd & abi::kPciCmdBusMaster) != 0) ? 1u : 0u,
                        d.driver[0] != '\0' ? d.driver : "none");
                if (d.dma_keep != 0 && g_dma_keeps[d.dma_keep - 1u].ended) {
                    out.fmt(" kept_kib=%llu", static_cast<unsigned long long>(dma_kept_pages(g_dma_keeps[d.dma_keep - 1u])) *
                                                  (g_boot->page_size / 1024u));
                }
                out.fmt(" name=%s\n", abi::pci_device_name(d.vendor, d.device, d.cls, d.sub));
            }
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevUrandom) {
        // M6: ChaCha20 CSPRNG seeded from timer, RTC, and scheduler jitter.
        static uint32_t key[8]{};
        static uint32_t ctr = 0;
        static bool seeded = false;
        auto rotl32 = [](uint32_t v, int n) -> uint32_t { return (v << n) | (v >> (32 - n)); };
        auto qr = [&](uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
            a += b; d ^= a; d = rotl32(d, 16);
            c += d; b ^= c; b = rotl32(b, 12);
            a += b; d ^= a; d = rotl32(d, 8);
            c += d; b ^= c; b = rotl32(b, 7);
        };
        auto chacha_block = [&](uint32_t out[16]) {
            uint32_t st[16] = {
                0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u,
                key[0], key[1], key[2], key[3], key[4], key[5], key[6], key[7],
                ctr++, static_cast<uint32_t>(g_hal->timer_now()),
                static_cast<uint32_t>(g_context_switches), static_cast<uint32_t>(g_timer_ticks),
            };
            for (int i = 0; i < 16; ++i) out[i] = st[i];
            for (int r = 0; r < 10; ++r) {
                qr(out[0], out[4], out[8],  out[12]); qr(out[1], out[5], out[9],  out[13]);
                qr(out[2], out[6], out[10], out[14]); qr(out[3], out[7], out[11], out[15]);
                qr(out[0], out[5], out[10], out[15]); qr(out[1], out[6], out[11], out[12]);
                qr(out[2], out[7], out[8],  out[13]); qr(out[3], out[4], out[9],  out[14]);
            }
            for (int i = 0; i < 16; ++i) out[i] += st[i];
        };
        if (!seeded) {
            uint64_t t0 = g_hal->timer_now();
            uint64_t ep = g_hal->rtc_read_epoch ? g_hal->rtc_read_epoch() : 0x517cc1b727220a95ULL;
            key[0] = static_cast<uint32_t>(t0); key[1] = static_cast<uint32_t>(t0 >> 32);
            key[2] = static_cast<uint32_t>(ep); key[3] = static_cast<uint32_t>(ep >> 32);
            key[4] = g_context_switches ^ 0x9e3779b9u;
            key[5] = static_cast<uint32_t>(g_timer_ticks) ^ 0x7f4a7c15u;
            key[6] = t->id ^ 0xbf58476du;
            key[7] = g_ipc_replies ^ 0x94d049bbu;
            seeded = true;
        }
        key[0] ^= static_cast<uint32_t>(g_hal->timer_now());
        key[1] ^= g_context_switches;
        const size_t n = (sqe.len > 256) ? 256 : sqe.len;
        uint8_t rbuf[256];
        size_t pos = 0;
        while (pos < n) {
            uint32_t blk[16];
            chacha_block(blk);
            for (size_t w = 0; w < 16 && pos < n; ++w) {
                for (size_t b = 0; b < 4 && pos < n; ++b) {
                    rbuf[pos++] = static_cast<uint8_t>((blk[w] >> (b * 8)) & 0xFFu);
                }
            }
        }
        // Fast key erasure (forward secrecy).
        uint32_t rk[16];
        chacha_block(rk);
        for (int i = 0; i < 8; ++i) key[i] = rk[i];
        return emit_read_span(sqe, rbuf, n, false); // a stream: the offset does not apply
    }
    if (fd.kind == FdKind::kDevRtc) {
        const uint64_t epoch = realtime().sec;
        uint64_t days = epoch / 86400u;
        const uint32_t sec_of_day = static_cast<uint32_t>(epoch % 86400u);
        // Clamp to 1 billion years (2,500,000 Gregorian 400-year cycles) to prevent u32 year overflow.
        constexpr uint64_t kMaxRtcDays = 365242500000ULL;
        if (days > kMaxRtcDays) days = kMaxRtcDays;
        const uint32_t hour = sec_of_day / 3600u, min  = (sec_of_day % 3600u) / 60u;
        const uint32_t sec  = sec_of_day % 60u;
        const uint64_t cycles400 = days / 146097u;
        uint32_t rem_days = static_cast<uint32_t>(days % 146097u);
        uint32_t year = 1970u + static_cast<uint32_t>(cycles400) * 400u;
        auto is_leap = [](uint32_t y) { return ((y % 4u) == 0u && (y % 100u) != 0u) || ((y % 400u) == 0u); };
        for (uint32_t iter = 0; iter < 400u; ++iter) {
            const uint32_t dy = is_leap(year) ? 366u : 365u;
            if (rem_days < dy) break;
            rem_days -= dy;
            ++year;
        }
        static constexpr uint8_t kMd[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        uint32_t month = 1u;
        for (size_t m = 0; m < 12; ++m) {
            uint32_t dm = kMd[m];
            if (m == 1 && is_leap(year)) ++dm;
            if (rem_days < dm) break;
            rem_days -= dm;
            ++month;
        }
        const uint32_t day = rem_days + 1u;

        kern::String out;
        out.fmt("epoch=%llu %u-%02u-%02u %02u:%02u:%02u UTC",
                static_cast<unsigned long long>(epoch), year, month, day, hour, min, sec);
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kDevTime) {
        const uint64_t ticks = g_timer_ticks, now = g_hal->timer_now(), us = timer_to_us(now);
        kern::String out;
        out.fmt("uptime_ms=%llu ticks=%llu us=%llu freq_hz=%llu now=%llu",
                static_cast<unsigned long long>(ticks * 10ULL),
                static_cast<unsigned long long>(ticks),
                static_cast<unsigned long long>(us),
                static_cast<unsigned long long>(g_boot->timer_freq_hz),
                static_cast<unsigned long long>(now));
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcStatus) {
        Task* target = status_task(fd);
        if (!target) return abi::kErrNoEnt;
        const char st = target->status_char();
        kern::String out;
        const uint32_t core = (target->running_on_cpu >= 0)
            ? static_cast<uint32_t>(target->running_on_cpu)
            : target->last_cpu;
        out.fmt("pid=%u name=%s state=%c core=%u pages=%u caps=0x%x uid=%u gid=%u nice=%d aff=",
                target->id, target->name, st, core, static_cast<uint32_t>(target->owned.size()),
                target->caps, target->uid, target->gid, static_cast<int>(target->nice));
        cpuset_hex(affinity(*target), [&](char c) { out += c; });
        out.fmt(" sw=%u rss=%llu", target->switches, static_cast<unsigned long long>(resident_pages(process_of(target))));
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kVfsDir) {
        kern::String out;
        auto add_unique = [&](const char* name, size_t nlen, bool is_dir) {
            const char* p = out.data();
            const size_t ol = out.size();
            size_t pos = 0;
            while (pos < ol) {
                size_t end = pos;
                while (end < ol && p[end] != '\0') ++end;
                size_t el = end - pos;
                if (el > 0 && p[pos + el - 1] == '/') --el;
                if (el == nlen && memcmp(p + pos, name, nlen) == 0) return;
                pos = (end < ol) ? (end + 1) : ol;
            }
            if (!out.empty()) out += '\0';
            out.append(name, nlen);
            if (is_dir) out += '/';
        };
        auto add_words = [&](const char* s) {
            while (*s) {
                const char* start = s;
                while (*s && *s != ' ') ++s;
                if (s > start) {
                    if (!out.empty()) out += '\0';
                    out.append(start, static_cast<size_t>(s - start));
                }
                while (*s == ' ') ++s;
            }
        };
        auto list_svc_prefix = [&](const char* pfx, size_t pfx_len) {
            for (size_t i = 0; i < g_services.size(); ++i) {
                if (!g_services[i].active) continue;
                if (!prefix_matches(g_services[i].path.data(), g_services[i].path.size(), pfx, pfx_len)) continue;
                const char* sub = g_services[i].path.data() + pfx_len + 1;
                size_t sl = 0;
                while (sub[sl] != '\0' && sub[sl] != '/') ++sl;
                if (sl > 0) add_unique(sub, sl, g_services[i].is_prefix || sub[sl] == '/');
            }
        };
        if (fd.server_fid == 0) { // /proc
            add_words("ps mounts args argv env cwd meminfo swaps shm top uptime cmdline version perf loadavg limits taskstats");
            list_svc_prefix("/proc", 5);
            for (size_t i = 0; i < g_task_count; ++i) {
                if (g_tasks[i].state != TaskState::kUnused) {
                    if (!out.empty()) out += '\0';
                    out.fmt("%u/", g_tasks[i].id);
                }
            }
        } else if (fd.server_fid == 1) { // /proc/<pid>
            add_words("status fds");
        } else if (fd.server_fid == 2) { // /dev
            list_svc_prefix("/dev", 4);
            add_unique("bus", 3, true);
            add_unique("cpu", 3, true);
            if (has_iommu()) add_unique("iommu", 5, false);
            add_unique("ticks", 5, false);
            add_unique("time", 4, false);
            add_unique("klog", 4, false);
            add_unique("rtc", 3, false);
            if (!g_pci_devs.empty()) add_unique("pci", 3, false);
            if (g_boot->acpi_lapic_base != 0 || g_boot->acpi_ecam_base != 0 ||
                g_boot->acpi_pm1a_cnt != 0 || g_boot->acpi_hpet_base != 0 ||
                g_boot->acpi_rsdp != 0) add_unique("acpi", 4, false);
            if (g_dt_node_count > 0) add_unique("dt", 2, true);
            if (g_isa_dev_count > 0) add_unique("isa", 3, false);
            add_unique("null", 4, false);
            add_unique("zero", 4, false);
            add_unique("urandom", 7, false);
            add_unique("power", 5, false);
            if (abi::atomic_load_acq(&g_core1_online) != 0) add_unique("remote", 6, false);
        } else if (fd.server_fid == 4) { // /tmp
            list_svc_prefix("/tmp", 4);
        } else if (fd.server_fid == 5) { // /etc
            list_svc_prefix("/etc", 4);
        } else if (fd.server_fid == 6) { // /boot
            for (uint32_t i = 0; i < g_boot->module_count; ++i) {
                if (i > 0) out += '\0';
                out += g_boot->modules[i].name;
            }
        } else if (fd.server_fid == 7) { // /
            static constexpr const char* kRootDirs[] = {"boot", "dev", "etc", "proc", "srv", "tmp"};
            struct RootEntry {
                const char* data;
                size_t len;
            };
            RootEntry dirs[32];
            size_t ndirs = 0;
            auto cmp_entry = [](const RootEntry& a, const RootEntry& b) {
                size_t n = a.len < b.len ? a.len : b.len;
                for (size_t i = 0; i < n; ++i) {
                    if (a.data[i] != b.data[i]) {
                        return static_cast<uint8_t>(a.data[i]) < static_cast<uint8_t>(b.data[i]) ? -1 : 1;
                    }
                }
                return a.len < b.len ? -1 : (a.len > b.len ? 1 : 0);
            };
            auto add_dir = [&](const char* name, size_t len) {
                RootEntry e{name, len};
                for (size_t i = 0; i < ndirs; ++i) {
                    if (cmp_entry(dirs[i], e) == 0) return;
                }
                if (ndirs >= 32) return;
                size_t pos = ndirs++;
                dirs[pos] = e;
                while (pos > 0 && cmp_entry(dirs[pos - 1], dirs[pos]) > 0) {
                    RootEntry tmp = dirs[pos - 1];
                    dirs[pos - 1] = dirs[pos];
                    dirs[pos] = tmp;
                    --pos;
                }
            };
            for (const char* name : kRootDirs) {
                size_t len = 0;
                while (name[len] != '\0') ++len;
                add_dir(name, len);
            }
            for (size_t i = 0; i < g_services.size(); ++i) {
                const ServiceEndpoint& svc = g_services[i];
                if (!svc.active || !svc.is_prefix || svc.path.size() <= 1) continue;
                const char* name = svc.path.data() + 1;
                const size_t len = svc.path.size() - 1;
                size_t pos = 0;
                while (pos < len && name[pos] != '/') ++pos;
                if (pos != len) continue;
                add_dir(name, len);
            }
            for (size_t i = 0; i < ndirs; ++i) {
                if (i > 0) out += '\0';
                out.append(dirs[i].data, dirs[i].len);
                out += '/';
            }
        } else if (fd.server_fid == 8) { // /srv
            static constexpr const char* kSrvNames[] = {"cons", "blk", "ext2", "net", "tmpfs", "svc"};
            bool first = true;
            for (const char* sn : kSrvNames) {
                kern::String full("/srv/");
                full += sn;
                const char* tgt = nullptr;
                size_t tlen = 0;
                if (resolve_srv_target(full.c_str(), full.size(), &tgt, &tlen)) {
                    if (!first) out += '\0';
                    out += sn;
                    first = false;
                }
            }
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcMounts) {
        kern::String out;
        for (size_t i = 0; i < g_services.size(); ++i) {
            const ServiceEndpoint& svc = g_services[i];
            if (!svc.active) continue;
            const char* src = "srv";
            if (svc.owner_task_idx < g_task_count && g_tasks[svc.owner_task_idx].name[0] != '\0')
                src = g_tasks[svc.owner_task_idx].name;
            const char* fstype = svc.fs_type[0] ? svc.fs_type : (svc.is_prefix ? "p9fs" : "devfs");
            out.fmt("%s %s %s %s 0 0\n", src, svc.path.data(), fstype,
                    svc.remote_cpu != 0 ? "rw,c1" : svc.read_only ? "ro" : "rw");
        }
        out += "proc /proc procfs ro 0 0\n";
        out += "dev /dev devfs rw 0 0\n";
        out += "boot /boot bootfs ro 0 0\n";
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kProcPs) {
        kern::String out;
        for (size_t i = 0; i < g_task_count; ++i) {
            if (g_tasks[i].state == TaskState::kUnused) continue;
            const char st = g_tasks[i].status_char();
            if (!out.empty()) out += ' ';
            out.fmt("#%u %s %c", g_tasks[i].id, g_tasks[i].name, st);
        }
        return emit_read_result(sqe, out.c_str(), out.size());
    }
    if (fd.kind == FdKind::kRemote) {
        if (sqe.len < sizeof(uint32_t)) {
            return abi::kErrInval;
        }
        uint32_t val = 0;
        if (current_cpu() == g_sec_cpu_id || g_online_cpu_count <= 1u) {
            val = ++g_core1_remote_reads;
        } else {
            const uint32_t prev_seq = __atomic_load_n(&g_per_cpu[g_sec_cpu_id].reply_seq, __ATOMIC_ACQUIRE);
            g_per_cpu[g_sec_cpu_id].to_cpu.push(InterCoreMsg{
                .kind = 3, // kRemoteRead
                .from_cpu = static_cast<uint16_t>(current_cpu()),
                .payload = t->id,
                .reserved = 0,
            });
            g_hal->ipi_send(g_sec_cpu_id);
            for (uint32_t spin = 0; spin < 50000000u &&
                 __atomic_load_n(&g_per_cpu[g_sec_cpu_id].reply_seq, __ATOMIC_ACQUIRE) == prev_seq; ++spin) {
                kern::cpu_relax();
            }
            if (__atomic_load_n(&g_per_cpu[g_sec_cpu_id].reply_seq, __ATOMIC_ACQUIRE) == prev_seq) {
                return abi::kErrTimedOut;
            }
            val = g_per_cpu[g_sec_cpu_id].reply_val;
        }
        if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &val, sizeof(uint32_t))) {
            return abi::kErrPerm;
        }
        return static_cast<int32_t>(sizeof(uint32_t));
    }
    if (ServiceEndpoint* const server = service_of(fd)) {
        ServiceEndpoint& svc = *server;
        if ((sqe.flags & abi::kSqeFlagShm) == 0) {
            return abi::kErrInval;
        }
        const uint32_t shm_id = static_cast<uint32_t>(sqe.aux[0]);
        if (!validate_shm_range(shm_id, sqe.offset, sqe.len)) {
            return abi::kErrInval;
        }
        svc.last_client_slot = process_idx();
        if (svc.remote_cpu != 0) {
            shm_grant_core1(shm_id);
        } else {
            shm_grant(svc.owner_task_idx, shm_id);
        }
        // Build local SHM requests directly in the free slot. Clear the inline
        // payload as well, since a previous request may have used it.
        if (svc.remote_cpu == 0 && !svc.room()) {
            return wait_service_space(t, fd.service_idx, abi::OpCode::kRead, should_resched);
        }
        abi::IpcMsg remote_msg;
        abi::IpcMsg& msg = svc.remote_cpu != 0 ? remote_msg : svc.at(svc.tail);
        msg = {};
        msg.req_id = new_req_id();
        msg.client_id = t->pid;
        msg.client_uid = t->uid;
        msg.client_gid = t->gid;
        msg.op = static_cast<uint32_t>(abi::OpCode::kRead);
        msg.len = sqe.len;
        msg.shm_id = shm_id;
        msg.shm_offset = static_cast<uint32_t>(sqe.offset);
        msg.file_offset = sqe.aux[1];
        msg.fid = fd.server_fid;
        msg.reserved = nonblock_flag(svc, fd, sqe);
        if (svc.remote_cpu != 0) {
            if (!g_xcore_to_core1.push(msg)) return abi::kErrAgain;
            g_hal->ipi_send(g_sec_cpu_id);
        } else {
            ++svc.tail;
            wake_service_waiters(fd.service_idx);
        }
        t->set_state(TaskState::kBlocked);
        t->blocked_svc_idx = -1;
        t->blocked_req_id = msg.req_id;
        t->blocked_req_owner = (svc.remote_cpu != 0) ? kReqOwnerCore1 : svc.owner_task_idx;
        t->blocked_needs_reply = true;
        await_reply(*t, !service_is_streaming(svc));
        t->blocked_xcore = (svc.remote_cpu != 0);
        t->pending_ipc_done = false;
        t->pending_ipc_op = static_cast<uint8_t>(abi::OpCode::kRead);
        *should_resched = true;
        return abi::kErrAgain;
    }
    return fd.kind == FdKind::kService ? no_service(fd) : abi::kErrNotImpl;
}

// Terminal servers distinguish their data descriptors from control files on the same endpoint.
int32_t handle_terminal(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == sqe.opcode) {
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        return t->pending_ipc_status;
    }
    const auto op = static_cast<abi::OpCode>(sqe.opcode);
    const bool probe = op == abi::OpCode::kIsatty;
    Task& m = process_of(t);
    if (!probe && sqe.op_flags == static_cast<uint32_t>(abi::TtyControl::kSetControlling))
        return controlling_tty(m, sqe.handle, m.ctty);
    if (!probe && sqe.op_flags == static_cast<uint32_t>(abi::TtyControl::kDetachControlling)) {
        ControllingTty tty{};
        const int32_t rc = controlling_tty(m, sqe.handle, tty);
        if (rc < 0) return rc;
        if (tty.service != m.ctty.service || tty.epoch != m.ctty.epoch ||
            tty.fid != m.ctty.fid || tty.generation != m.ctty.generation) return abi::kErrNotTty;
        m.ctty = {};
        return abi::kErrOk;
    }
    // Unbound standard descriptors of disk executables fall back to /dev/cons.
    if (!m.fds.open(sqe.handle)) {
        const bool implicit_console = probe && !(sqe.op_flags & abi::kIsattyPosix) && m.reserve_stdio && sqe.handle < 3;
        return implicit_console ? 1 : abi::kErrBadFd;
    }
    const FdEntry& fd = m.fds[sqe.handle];
    ServiceEndpoint* const server = service_of(fd);
    if (!server || !server->terminal || server->remote_cpu != 0) return probe ? 0 : abi::kErrNotTty;

    uint32_t bytes = 0;
    if (!probe) {
        switch (static_cast<abi::TtyControl>(sqe.op_flags)) {
            case abi::TtyControl::kGetAttributes:
            case abi::TtyControl::kSetAttributes:
            case abi::TtyControl::kSetAttributesFlush: bytes = sizeof(abi::TtyAttributes); break;
            case abi::TtyControl::kGetWindow:
            case abi::TtyControl::kSetWindow: bytes = sizeof(abi::TtyWindow); break;
            default: return abi::kErrNotTty;
        }
        if (sqe.len != bytes || (bytes && (!(sqe.flags & abi::kSqeFlagShm) ||
            !validate_shm_range(static_cast<uint32_t>(sqe.aux[0]), sqe.offset, bytes)))) return abi::kErrInval;
    }

    ServiceEndpoint& svc = *server;
    if (!svc.room()) return wait_service_space(t, fd.service_idx, op, should_resched);
    abi::IpcMsg& msg = svc.at(svc.tail);
    msg = {};
    msg.req_id = new_req_id();
    msg.client_id = t->pid;
    msg.client_uid = t->uid;
    msg.client_gid = t->gid;
    msg.op = sqe.opcode;
    msg.fid = fd.server_fid;
    msg.file_offset = sqe.op_flags;
    if (bytes) {
        msg.len = bytes;
        msg.shm_id = static_cast<uint32_t>(sqe.aux[0]);
        msg.shm_offset = static_cast<uint32_t>(sqe.offset);
        shm_grant(svc.owner_task_idx, msg.shm_id);
    }
    ++svc.tail;
    wake_service_waiters(fd.service_idx);
    t->set_state(TaskState::kBlocked);
    t->blocked_svc_idx = -1;
    t->blocked_req_id = msg.req_id;
    t->blocked_req_owner = svc.owner_task_idx;
    t->blocked_needs_reply = true;
    await_reply(*t);
    t->blocked_xcore = false;
    t->pending_ipc_done = false;
    t->pending_ipc_op = sqe.opcode;
    *should_resched = true;
    return abi::kErrAgain;
}

int32_t handle_close(Task* t, const abi::Sqe& sqe) {
    if (!process_of(t).fds.open(sqe.handle)) {
        return abi::kErrBadFd;
    }
    close_entry(process_of(t), sqe.handle);
    process_of(t).fds.drop(sqe.handle);
    return abi::kErrOk;
}

void set_close_on_exec(FdEntry& fd, uint32_t open_flags) {
    fd.flags = (fd.flags & ~abi::kOpenCloseOnExec) | (open_flags & abi::kOpenCloseOnExec);
}

// What another program must not get, for kExec.
void close_marked(Task& t) {
    for (size_t i = t.fds.size(); i > 0; --i) {
        if (!t.fds.open(i - 1u) || (t.fds[i - 1u].flags & abi::kOpenCloseOnExec) == 0) continue;
        close_entry(t, i - 1u);
        t.fds.drop(i - 1u);
    }
}

int32_t handle_dup2(Task* t, const abi::Sqe& sqe) {
    const uint32_t oldfd = sqe.handle;
    if (!process_of(t).fds.open(oldfd)) return abi::kErrBadFd;
    if (oldfd == sqe.op_flags) return static_cast<int32_t>(oldfd);
    int32_t newfd = static_cast<int32_t>(sqe.op_flags);
    const bool lowest = sqe.op_flags == abi::kDupLowest;
    if (lowest && sqe.aux[0] >= g_fd_limit) return abi::kErrInval;
    if (!lowest && (newfd < 0 || static_cast<size_t>(newfd) >= g_fd_limit)) return abi::kErrBadFd;
    if (!lowest && !process_of(t).fds.reserve(static_cast<size_t>(newfd) + 1u)) return abi::kErrNoMem;
    if (!retain_open(process_of(t).fds[oldfd])) return abi::kErrNoMem;
    FdEntry src = process_of(t).fds[oldfd];
    set_close_on_exec(src, static_cast<uint32_t>(sqe.aux[1]));
    if (lowest) {
        const size_t from = static_cast<size_t>(sqe.aux[0]);
        newfd = process_of(t).fds.add(src, t->reserve_stdio && from < 3 ? 3 : from);
        if (newfd < 0) {
            (void)release_open(src);
            return newfd;
        }
    } else {
        if (process_of(t).fds.open(sqe.op_flags)) {
            abi::Sqe cl{};
            cl.handle = sqe.op_flags;
            handle_close(t, cl);
        }
        (void)process_of(t).fds.put(sqe.op_flags, src);
    }
    retain_pipe_fd(src);
    return newfd;
}

int32_t handle_file_status(Task* t, const abi::Sqe& sqe) {
    if (!process_of(t).fds.open(sqe.handle)) return abi::kErrBadFd;
    FdEntry& fd = process_of(t).fds[sqe.handle];
    if ((sqe.op_flags & abi::kStatusSet) != 0) {
        if ((sqe.op_flags & ~(abi::kStatusSet | abi::kStatusNonBlock)) != 0) return abi::kErrInval;
        const bool on = (sqe.op_flags & abi::kStatusNonBlock) != 0;
        OpenFile* f = is_pipe(fd) ? nullptr : open_file(fd);
        bool* set = is_pipe(fd) ? pipe_nonblock(fd) : f ? &f->nonblock : nullptr;
        if (!set) return abi::kErrNoMem;
        *set = on;
    } else if ((sqe.op_flags & abi::kStatusSetFd) != 0) {
        if ((sqe.op_flags & ~(abi::kStatusSetFd | abi::kOpenCloseOnExec)) != 0) return abi::kErrInval;
        set_close_on_exec(fd, sqe.op_flags);
    } else if (sqe.op_flags != abi::kStatusGet) {
        return abi::kErrInval;
    }
    constexpr uint32_t kOpenBits = abi::kOpenRead | abi::kOpenWrite | abi::kOpenAppend | abi::kOpenCloseOnExec;
    const bool server = fd.kind == FdKind::kService;
    return static_cast<int32_t>((fd.flags & kOpenBits) | (nonblocking(fd, abi::Sqe{}) ? abi::kStatusNonBlock : 0u) |
                                (is_pipe(fd) ? abi::kStatusPipe : 0u) | (server ? abi::kStatusServer : 0u) |
                                (is_terminal(fd) ? abi::kStatusTerminal : 0u));
}

// Files whose reads and writes end soon, so that others can wait for the position.
bool can_hold_position(const FdEntry& fd) {
    const ServiceEndpoint* svc = service_of(fd);
    return fd.kind == FdKind::kBootElf || (svc && svc->files);
}

int32_t handle_file_position(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    const bool set = sqe.op_flags == abi::kPositionSet;
    if (sqe.op_flags > abi::kPositionSet) return abi::kErrInval;
    FdTable& fds = process_of(t).fds;
    FdEntry* fd = fds.open(sqe.handle) ? &fds[sqe.handle] : nullptr;
    // Another thread may have closed the descriptor of a hold.
    if (t->held_file != 0 && (!set || !fd || fd->file != t->held_file)) {
        end_hold(*t);
        if (set) return abi::kErrBadFd;
    }
    if (!fd) return abi::kErrBadFd;
    if (is_pipe(*fd) || is_terminal(*fd)) return abi::kErrInval;
    OpenFile* f = open_file(*fd);
    if (!f) return abi::kErrNoMem;
    if (f->holder != 0 && f->holder != t->slot + 1u) {
        t->wait_on(WaitOn::kPosition, fd->file);
        *should_resched = true;
        return abi::kErrAgain;
    }
    if (!set) {
        if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &f->position, sizeof(f->position))) return abi::kErrPerm;
        if (sqe.op_flags == abi::kPositionHold && can_hold_position(*fd)) {
            f->holder = t->slot + 1u;
            t->held_file = fd->file;
        }
        return abi::kErrOk;
    }
    uint64_t position = 0;
    const bool got = copy_from_user(&position, static_cast<hal::VirtAddr>(sqe.addr), sizeof(position));
    if (got) f->position = position;
    end_hold(*t);
    return got ? abi::kErrOk : abi::kErrPerm;
}

// Hands two new descriptors to the caller, or opens none.
int32_t open_fd_pair(Task* t, const abi::Sqe& sqe, FdEntry a, FdEntry b) {
    const hal::VirtAddr dst = static_cast<hal::VirtAddr>(sqe.addr);
    set_close_on_exec(a, sqe.op_flags);
    set_close_on_exec(b, sqe.op_flags);
    const size_t lowest = t->reserve_stdio ? 3 : 0;
    const int32_t first = process_of(t).fds.add(a, lowest);
    if (first < 0) return first;
    const int32_t pair[2] = {first, process_of(t).fds.add(b, lowest)};
    if (pair[1] >= 0 && copy_to_user(dst, pair, sizeof(pair))) return abi::kErrOk;
    if (pair[1] >= 0) process_of(t).fds.drop(static_cast<size_t>(pair[1]));
    process_of(t).fds.drop(static_cast<size_t>(first));
    return pair[1] < 0 ? pair[1] : abi::kErrPerm;
}

void close_task_fds(Task& t) {
    for (size_t i = 0; i < t.fds.size(); ++i) {
        close_entry(t, i);
        t.fds[i].kind = FdKind::kNone;
    }
    t.fds.release();
}

// Ends all threads but t, which runs on this CPU, and waits until no CPU runs them. The leader keeps its record.
// False when t itself was ended meanwhile.
bool stop_other_threads(Task& p, Task& t) {
    for_threads(p, [&](Task& th) {
        if (&th != &t) stop_thread(th);
    });
    if (&p != &t) {
        p.ending = true;
        forget_waits(p);
        p.set_state(TaskState::kTransition);
        interrupt_task(p);
    }
    const uint32_t left = t.is_thread ? 1u : 0u;
    for (uint32_t spin = 1; !t.ending && (p.threads != left || (&p != &t && p.running_on_cpu != -1)); ++spin) {
        kern_lock_release();
        service_pending_tlb_shootdown(current_cpu());
        kern::cpu_relax();
        kern_lock_acquire();
        if ((spin & 0x3FFu) != 0) continue;
        for_threads(p, interrupt_task);
        interrupt_task(p);
    }
    return !t.ending;
}

int32_t handle_sleep(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->sleep_until == 0) {
        arm_sleep(*t, sqe, sqe.op_flags);
    }
    if (has_passed(t->sleep_until)) {
        t->sleep_until = 0;
        return abi::kErrOk;
    }
    note_sleep(*t);
    t->set_state(TaskState::kBlocked);
    *should_resched = true;
    return abi::kErrAgain;
}

} // namespace kern_int
