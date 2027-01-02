// Plan 9 shell: command execution, pipelines, and entry point
// Copyright (C) 2026-2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "sh_internal.h"
#include "../common/accounts.h"
#include "common/sync.h"

namespace sh_int {


uint32_t g_task_id = 0;

size_t g_tx_off = 0;
uint32_t g_tx_shm_id = 0;
char* g_tx_shm_buf = nullptr;
bool g_interactive = false;
// Inherited stdout is not a terminal (sh in a pipeline or redirected): print there, appending.
bool g_pipe_stdout = false;
ShFunc g_funcs[8]{};
char g_pos_args[9][48]{};
size_t g_pos_argc = 0;
usr::Vec<Job> g_jobs;
usr::Vec<int32_t> g_job_parts; // the other programs of the pipelines

// PTY slave of "sh --pty": the session input that can hang up.
int32_t g_tty_fd = -1;
bool g_input_eof = false;
// Standard streams of external commands: those given to sh, or the PTY. Without one, libc opens the console.
int32_t g_std[3] = {-1, -1, -1};

int32_t g_last_status = 0;
ShBuf g_history[16]{};
size_t g_hist_count = 0;

// Input read past the end of a line, kept for the next line from the same descriptor.
char g_typeahead[32];
int32_t g_typeahead_len = 0;
int32_t g_typeahead_fd = -1;
const char* g_ctl_path = "/dev/consctl";

int32_t sh_stat_path(abi::IoRing& ring, const char* path, abi::StatInfo& info) {
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(path),
                                static_cast<uint32_t>(usr::cstr_len(path)), 0, 248);
    sq.aux[0] = reinterpret_cast<uintptr_t>(&info);
    return ring_call_retry(ring, sq);
}

[[gnu::noinline]] bool sh_copy_file(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                    const char* raw, uint32_t& copied) {
    ShWordsLocal args;
    if (!args.parse(raw) || args.count != 3) return false;
    const char* src = args.words[1];
    const char* dst = args.words[2];
    if (cmd_eq(src, dst)) return false;

    abi::StatInfo source{}, dest{};
    if (sh_stat_path(ring, src, source) != 0 || source.kind != 1) return false;
    const int32_t status = sh_stat_path(ring, dst, dest);
    uint32_t flags = abi::kOpenWrite;
    if (status == abi::kErrNoEnt) {
        flags |= abi::kOpenCreate | abi::kOpenExclusive;
    } else if (status != 0 || dest.kind != 1) {
        return false;
    } else if (dest.size > source.size) {
        // Service stat omits inode numbers. Truncating only longer files
        // keeps another name for the source from erasing its contents.
        flags |= abi::kOpenTrunc;
    }

    const int32_t sfd = open_retry(ring, src, abi::kOpenRead);
    if (sfd < 0) return false;
    int32_t dfd = -1;
    do {
        const uint32_t remaining = source.size - copied;
        const uint32_t chunk = remaining < 1536 ? remaining : 1536;
        int32_t n = 0;
        if (chunk != 0) {
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(sfd),
                                        reinterpret_cast<uintptr_t>(shm_buf + 2560), chunk, 0, 86);
            // Shared-memory reads work for every source: services, NFS (real inode numbers) and /boot modules.
            rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
            rd.aux[0] = shm_id;
            rd.offset = 2560;
            rd.aux[1] = copied;
            n = ring_call_retry(ring, rd);
            if (n <= 0 || static_cast<uint32_t>(n) > chunk) break;
        }
        // Wait for the first successful read before creating or truncating dst.
        if (dfd < 0) {
            dfd = open_retry(ring, dst, flags);
            if (dfd < 0) break;
        }
        if (n == 0) break;
        abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dfd),
                                    0, static_cast<uint32_t>(n), 0, 87);
        wr.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        wr.aux[0] = shm_id;
        wr.offset = 2560;
        wr.aux[1] = copied;
        const int32_t written = ring_call_retry(ring, wr);
        if (written <= 0 || written > n) break;
        copied += static_cast<uint32_t>(written);
    } while (copied < source.size);
    usr::close(ring, sfd);
    if (dfd < 0) return false;
    return usr::close(ring, dfd) == 0 && copied == source.size;
}

bool sh_exec_path(abi::IoRing& ring, const char* name, ShBuf& path) {
    const size_t nlen = usr::cstr_len(name);
    for (const char* p = name; *p != '\0'; ++p) {
        if (*p == '/') return path.assign(name, nlen);
    }
    ShEnv env;
    const char* dir = sh_search_path(ring, env);
    for (;; ++dir) {
        size_t dlen = 0;
        while (dir[dlen] != '\0' && dir[dlen] != ':') ++dlen;
        if (!path.reserve(dlen + nlen + 2)) return false;
        for (size_t i = 0; i < dlen; ++i) path.p[i] = dir[i];
        dir += dlen;
        if (dlen > 0 && path.p[dlen - 1] != '/') path.p[dlen++] = '/';
        sh_copy(path.p + dlen, nlen + 1, name);
        abi::StatInfo info{};
        if (sh_stat_path(ring, path.p, info) == 0 && info.kind == 1) return true;
        if (*dir == '\0') return false;
    }
}

int32_t sh_open_output(abi::IoRing& ring, const ShRedirection& redir) {
    const uint32_t flags = abi::kOpenWrite | abi::kOpenCreate | (redir.append ? abi::kOpenAppend : abi::kOpenTrunc);
    return sh_open_retry(ring, redir.out, flags);
}

void sh_redirect_error(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf,
                       const char* path, int32_t error, bool input) {
    char line[128];
    size_t pos = usr::append_str(line, 0, "[sh] ");
    pos = usr::append_str(line, pos, path);
    const char* reason = error == abi::kErrNoEnt ? ": no such file or directory\n" :
                         error == abi::kErrPerm ? ": permission denied\n" :
                         input ? ": cannot read input\n" : ": cannot write output\n";
    pos = usr::append_str(line, pos, reason);
    line[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, line);
}

int32_t sh_echo(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* raw) {
    char command[192];
    ShRedirection redirect;
    if (!sh_copy(command, sizeof(command), raw) || !redirect.parse(command)) return 2;
    const char* src = command;
    char* dst = command;
    if (!sh_word(src, dst, false)) return 2;
    *dst = '\0';
    const char* text = command[4] ? command + 5 : "";
    // echo consumes no input, but opening it must succeed before we truncate output.
    if (redirect.in[0]) {
        const int32_t input = sh_open_retry(ring, redirect.in, abi::kOpenRead);
        if (input < 0) {
            sh_redirect_error(ring, cons_fd, shm_id, shm_buf, redirect.in, input, true);
            return 1;
        }
        usr::close(ring, input);
    }
    if (!redirect.out[0]) {
        char line[sizeof(command) + 7];
        size_t pos = usr::append_str(line, 0, "[sh] ");
        pos = usr::append_str(line, pos, text);
        line[pos++] = '\n';
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
        return 0;
    }
    const int32_t fd = sh_open_output(ring, redirect);
    if (fd < 0) {
        sh_redirect_error(ring, cons_fd, shm_id, shm_buf, redirect.out, fd);
        return 1;
    }
    // Keep a single write for message-oriented services such as /tmp/note.
    const int32_t n = write_text(ring, shm_id, shm_buf, fd, text, 0, true);
    usr::close(ring, fd);
    if (n == static_cast<int32_t>(usr::cstr_len(text))) return 0;
    sh_redirect_error(ring, cons_fd, shm_id, shm_buf, redirect.out, n);
    return 1;
}

bool sh_copy_output(abi::IoRing& ring, int32_t from, int32_t cons_fd,
                    char (&buf)[usr::SharedPage::kBytes], size_t* console_tail, usr::SharedPage& page) {
    size_t used = console_tail ? usr::append_str(buf, 0, "[sh] pipeline_out=") : 0;
    bool ok = true;
    for (;;) {
        const int32_t n = read_retry(ring, from, buf + used, sizeof(buf) - used);
        if (n > 0) used += static_cast<size_t>(n);
        // EOF can precede the kernel's exit log on another CPU. Keep only
        // the last console chunk for after wait, draining full buffers now.
        if (n <= 0 && console_tail) {
            *console_tail = ok ? used : 0;
            return ok && n == 0;
        }
        // Keep the old flush threshold for slow producers, but drain a full page when available.
        if (n <= 0 || used >= 512) {
            if (ok) ok = usr::write_all(ring, cons_fd, buf, used, page);
            if (n <= 0) return ok && n == 0;
            used = 0;
        }
    }
}

int32_t sh_spawn_module(abi::IoRing& ring, const char* name, const char* args, uint32_t mode,
                        int32_t infile, int32_t outfile, int32_t errfile) {
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kSpawn, 0, reinterpret_cast<uintptr_t>(name),
                                static_cast<uint32_t>(usr::cstr_len(name)), mode, 81);
    if (args && *args != '\0') {
        sq.aux[0] = reinterpret_cast<uintptr_t>(args);
        sq.aux[1] = usr::cstr_len(args);
    }
    sq.aux[2] = abi::spawn_stdio(infile, outfile, errfile);
    return usr::ring_call(ring, sq);
}

int32_t sh_launch(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const ShWords& words,
                  int32_t infile, int32_t outfile, bool pipeline, int32_t errfile) {
    const char* name = words.words[0];
    if (pipeline && cmd_eq(name, "upper")) return sh_spawn_module(ring, "hello", nullptr, 4, infile, outfile, errfile);
    ShText path;
    if (!sh_exec_path(ring, name, path)) return abi::kErrNoEnt;
    return spawn_file_elf_bg(ring, shm_id, shm_buf, path.p, words.text.p, infile, outfile, words.bytes, errfile);
}

void sh_start_error(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* name, int32_t error) {
    char line[160];
    const char* const reason = error == abi::kErrNoMem ? "out of memory" : error == abi::kErrPerm ? "permission denied" :
                               error == abi::kErrTooBig ? "arguments too long" :
                               error == abi::kErrInval ? "not a program for this machine" : "cannot be read or started";
    size_t pos = usr::append_str(line, 0, "[sh] ");
    for (size_t i = 0; name[i] && i < 96; ++i) line[pos++] = name[i];
    pos = usr::append_str(line, pos, ": ");
    pos = usr::append_str(line, pos, reason);
    line[pos++] = '\n';
    line[pos] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, line);
}

bool sh_pipeline_source(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const ShWords& words,
                        char (&source)[241], size_t& source_len) {
    if (cmd_eq(words.words[0], "echo")) {
        // Like echo: words separated by spaces and a final newline unless -n is given.
        const bool newline = !(words.count > 1 && cmd_eq(words.words[1], "-n"));
        const size_t cap = sizeof(source) - (newline ? 2u : 1u);
        const size_t first = newline ? 1u : 2u;
        for (size_t i = first; i < words.count; ++i) {
            if (i > first && source_len < cap) source[source_len++] = ' ';
            for (const char* c = words.words[i]; *c && source_len < cap; ++c) source[source_len++] = *c;
        }
        if (newline) source[source_len++] = '\n';
        source[source_len] = '\0';
        return true;
    }
    if (!cmd_eq(words.words[0], "cat") || words.count != 2) return false;
    ShText path;
    if (sh_exec_path(ring, "cat", path)) return false;
    const int32_t fd = sh_open_retry(ring, words.words[1], abi::kOpenRead);
    if (fd < 0) return false;
    shm_buf[2560] = '\0';
    abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0, sizeof(source) - 1, 0, 51);
    rd.flags = abi::kSqeFlagShm;
    rd.aux[0] = shm_id;
    rd.offset = 2560;
    (void)ring_call_retry(ring, rd);
    usr::close(ring, fd);
    while (source_len + 1 < sizeof(source) && shm_buf[2560 + source_len] != '\0') {
        source[source_len] = shm_buf[2560 + source_len];
        ++source_len;
    }
    return true;
}

[[gnu::noinline]] int32_t sh_run_pipeline(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf,
                        const char* raw, bool pipeline, bool* missing, bool background) {
    constexpr size_t kMaxStages = 4;
    static ShBuf stage[kMaxStages];
    static char source[241];
    static ShWords words;
    size_t count = 0;
    for (const char* start = raw;;) {
        while (sh_space(*start)) ++start;
        const char* end = sh_find_operator(start, "|");
        size_t len = end ? static_cast<size_t>(end - start) : usr::cstr_len(start);
        while (len > 0 && sh_space(start[len - 1])) --len;
        if (len == 0 || count == kMaxStages) return 2;
        if (!stage[count].assign(start, len)) return 2;
        ++count;
        if (!end) break;
        start = end + 1;
    }

    ShRedirection redirect;
    if (count == 1) {
        if (!redirect.parse(stage[0].p)) return 2;
    } else {
        ShRedirection input;
        if (!input.parse(stage[0].p) || !redirect.parse(stage[count - 1].p) || input.out[0] != '\0' || redirect.in[0] != '\0') return 2;
        sh_copy(redirect.in, sizeof(redirect.in), input.in);
        for (size_t i = 1; i + 1 < count; ++i) if (sh_find_operator(stage[i].p, "<>")) return 2;
    }
    if (!words.parse(stage[0].p) || words.count == 0) return 2;
    size_t source_len = 0;
    const bool shell_source = pipeline && sh_pipeline_source(ring, shm_id, shm_buf, words, source, source_len);

    int32_t infile = -1, outfile = -1, pipe_source = -1;
    if (redirect.in[0] != '\0') {
        infile = sh_open_retry(ring, redirect.in, abi::kOpenRead);
        if (infile < 0) return 1;
    }
    // The terminal's input is for the program in front.
    if (background && infile < 0) infile = sh_open_retry(ring, "/dev/null", abi::kOpenRead);
    if (redirect.out[0] != '\0') {
        outfile = sh_open_output(ring, redirect);
        if (outfile < 0) {
            sh_redirect_error(ring, cons_fd, shm_id, shm_buf, redirect.out, outfile);
            if (infile >= 0) usr::close(ring, infile);
            return 1;
        }
    }
    int32_t pids[kMaxStages] = {-1, -1, -1, -1};
    int32_t status = 0;
    bool fg = false;
    for (size_t i = 0; i < count; ++i) {
        if (!words.parse(stage[i].p) || words.count == 0) { status = 2; break; }
        const bool last = i + 1 == count;
        // An interactive shell gives the last stage the terminal, so pagers can draw and read keys;
        // the headless self-test captures it as pipeline_out.
        const bool to_term = last && outfile < 0 && !g_pipe_stdout && (!pipeline || background || g_interactive || g_std[1] >= 0);
        const bool capture = !last || (pipeline && outfile < 0 && !to_term && !g_pipe_stdout);
        int32_t pair[2] = {-1, -1};
        if (capture && usr::pipe(ring, pair) != 0) { status = 1; break; }
        if (i == 0 && shell_source) pipe_source = pair[1];
        else {
            const bool single = count == 1 && !pipeline;
            const bool front = !background && last && (single || to_term);
            if (front) sh_return_typeahead(ring, cons_fd);
            const int32_t output = capture ? pair[1] : outfile >= 0 ? outfile : g_pipe_stdout ? 1 : g_std[1];
            pids[i] = sh_launch(ring, shm_id, shm_buf, words, i == 0 ? std_or(infile, 0) : infile, output,
                                pipeline, g_std[2]);
            if (background && count == 1 && pids[i] == abi::kErrNoEnt) { // a program of the boot image
                pids[i] = sh_spawn_module(ring, words.words[0], words.count > 1 ? stage[0].p : nullptr, 2, infile, output, g_std[2]);
                if (pids[i] < 0) pids[i] = abi::kErrNoEnt;
            }
            if (pair[1] >= 0) usr::close(ring, pair[1]);
            if (missing && pids[i] == abi::kErrNoEnt) *missing = true;
            if (pids[i] < 0 && pids[i] != abi::kErrNoEnt) sh_start_error(ring, cons_fd, shm_id, shm_buf, words.words[0], pids[i]);
            if (pids[i] < 0) status = pids[i] == abi::kErrNoEnt ? 127 : 126;
            else if (front) {
                fg = true;
                sh_set_fg_pid(ring, pids[i]);
            }
        }
        if (infile >= 0) usr::close(ring, infile);
        infile = pair[0];
        if (status != 0) break;
    }
    if (pipe_source >= 0) {
        // The shell's fallback producer always fits into one pipe buffer.
        if (status == 0) (void)usr::write_all(ring, pipe_source, source, source_len);
        usr::close(ring, pipe_source);
    }
    static char output[usr::SharedPage::kBytes];
    usr::SharedPage page(ring);
    const bool capture_console = status == 0 && infile >= 0 && outfile < 0;
    size_t tail = 0;
    if (status == 0 && infile >= 0) {
        if (!sh_copy_output(ring, infile, cons_fd, output, capture_console ? &tail : nullptr, page)) status = 1;
    }
    if (infile >= 0) usr::close(ring, infile);
    if (outfile >= 0) usr::close(ring, outfile);
    if (background) {
        for (size_t i = 0; i < count; ++i) if (pids[i] >= 0 && (status != 0 || i + 1 < count)) (void)g_job_parts.push(pids[i]);
        if (status == 0 && !job_add(pids[count - 1], raw)) status = 1;
        return status;
    }
    for (size_t i = 0; i < count; ++i) {
        if (pids[i] < 0) continue;
        const int32_t result = wait_retry(ring, pids[i]);
        if (fg && i + 1 == count) sh_set_fg_pid(ring, 0);
        if (i + 1 == count && status == 0) status = result;
    }
    if (capture_console) {
        if (tail && !usr::write_all(ring, cons_fd, output, tail, page)) status = 1;
        sh_print(ring, cons_fd, shm_id, shm_buf, "\n");
    }
    return status;
}

void print_job_end(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* what, int32_t pid, int32_t code) {
    char line[96];
    size_t pos = usr::append_str(line, 0, what);
    pos = usr::append_uint(line, pos, static_cast<uint64_t>(pid > 0 ? pid : 0));
    pos = usr::append_str(line, pos, " exit=");
    pos = usr::append_uint(line, pos, static_cast<uint64_t>(code >= 0 ? code : 99));
    line[usr::append_str(line, pos, "\n")] = '\0';
    sh_print(ring, cons_fd, shm_id, shm_buf, line);
}

// Jobs that have ended are forgotten once the user has been told.
[[gnu::noinline]] void print_jobs(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, bool ended_only) {
    jobs_poll(ring);
    for (size_t i = 0; i < g_jobs.size(); ++i) {
        Job& j = g_jobs[i];
        if (j.pid == 0 || (ended_only && j.code < 0)) continue;
        ShText text;
        if (!text.reserve(usr::cstr_len(j.cmd.p) + 96)) return;
        size_t pos = usr::append_str(text.p, 0, "[sh] [");
        pos = usr::append_uint(text.p, pos, i + 1);
        pos = usr::append_str(text.p, pos, j.code >= 0 ? "] Done exit=" : "] Running pid=");
        pos = usr::append_uint(text.p, pos, static_cast<uint64_t>(j.code >= 0 ? j.code : j.pid));
        pos = usr::append_str(text.p, pos, " ");
        pos = usr::append_str(text.p, pos, j.cmd.p);
        text.p[usr::append_str(text.p, pos, "\n")] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, text.p);
        if (j.code >= 0) j.pid = 0;
    }
}

// In place of the server of init, at the mount point it has beside a root volume.
int32_t respawn_tmpfs(abi::IoRing& ring) {
    static constexpr char kName[] = "tmpfs-srv", kMountPoint[] = "/tmp";
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kSpawn, 0, reinterpret_cast<uintptr_t>(kName), sizeof(kName) - 1, abi::kSpawnServer, 91);
    sq.aux[0] = reinterpret_cast<uintptr_t>(kMountPoint);
    sq.aux[1] = sizeof(kMountPoint) - 1;
    return usr::ring_call(ring, sq);
}

// Opens a file of a server that is starting up; on a loaded host that takes far longer than on an idle one.
int32_t open_when_served(abi::IoRing& ring, const char* path) {
    constexpr uint32_t kStepMs = 2, kLimitMs = 10000;
    int32_t fd = usr::p9_open(ring, path, abi::kOpenRead);
    for (uint32_t ms = 0; fd < 0 && ms < kLimitMs; ms += kStepMs) {
        usr::sleep_ms(ring, kStepMs);
        fd = usr::p9_open(ring, path, abi::kOpenRead);
    }
    return fd;
}

[[gnu::noinline]] void run_cmd_single(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
                                      uint32_t shm_id, char* shm_buf, const char* cmd, const char* quoted) {
    const char* raw = quoted ? quoted : cmd;
    static char line[256];
    static int32_t tmpfs_pid = -1;  // Local server spawned by restarttest or watchdogtest.
    size_t pos = 0;

    const size_t cmd_len = usr::cstr_len(cmd);
    if (const char* const amp = sh_find_operator(raw, "&"); amp && !amp[1]) {
        ShText job;
        size_t len = static_cast<size_t>(amp - raw);
        while (len > 0 && sh_space(raw[len - 1])) --len;
        const bool many = sh_find_operator(raw, "|") != nullptr;
        bool missing = false;
        g_last_status = job.assign(raw, len) ? sh_run_pipeline(ring, cons_fd, shm_id, shm_buf, job.p, many, &missing, true) : 1;
        pos = usr::append_str(line, pos, g_last_status == 0 ? "[sh] bg pid=" : missing ? "[sh] bg FAIL: no such program\n" : "[sh] bg FAIL\n");
        if (g_last_status == 0) pos = usr::append_uint(line, pos, static_cast<uint64_t>(job_number("")->pid)), line[pos++] = '\n';
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
        return;
    }

    if (sh_find_operator(raw, "|")) {
        g_last_status = sh_run_pipeline(ring, cons_fd, shm_id, shm_buf, raw, true);
        return;
    }

    const char* ls_path = nullptr;
    if (starts_with(cmd, "ls ") || starts_with(cmd, "ls\t")) {
        ls_path = cmd + 3;
        while (*ls_path == ' ' || *ls_path == '\t') ++ls_path;
    }

    if (cmd_eq(cmd, "help")) {
        sh_print(ring, cons_fd, shm_id, shm_buf,
                 "[sh] commands: help ls [ls /] cat <p> cp <s> <d> exec <p> stat <p> mkdir <p> rm <p> echo <t> [> <p>] <cmd>|<cmd> [><p>] <cmd>& wait [pid] ps ping 10.0.2.2 ticks kexec </path/to/image> reboot poweroff exit\n");
    } else if (cmd_eq(cmd, "kexec") || starts_with(cmd, "kexec ") || starts_with(cmd, "kexec\t")) {
        ShWordsLocal args;
        constexpr char request[] = "kexec ";
        g_last_status = 1;
        if (!args.parse(raw) || args.count != 2 || args.words[1][0] != '/' ||
            usr::cstr_len(args.words[1]) > sizeof(line) - sizeof(request)) {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] usage: kexec /path/to/image\n");
            return;
        }
        sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] kexec requested\n");
        pos = usr::append_str(line, 0, request);
        line[usr::append_str(line, pos, args.words[1])] = 0;
        const int32_t rc = write_service_command(ring, shm_id, shm_buf, "/proc/svc", line);
        pos = usr::append_str(line, 0, "[sh] kexec failed (");
        if (rc < 0) line[pos++] = '-';
        pos = usr::append_uint(line, pos, static_cast<uint32_t>(rc < 0 ? -rc : rc));
        line[usr::append_str(line, pos, ")\n")] = 0;
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "reboot") || cmd_eq(cmd, "poweroff") || cmd_eq(cmd, "shutdown") || cmd_eq(cmd, "halt")) {
        const bool is_reboot = cmd_eq(cmd, "reboot");
        const char* act = is_reboot ? "reboot" : "poweroff";
        sh_print(ring, cons_fd, shm_id, shm_buf, is_reboot ? "[sh] rebooting...\n" : "[sh] powering off...\n");
        (void)usr::sync_volumes(ring);
        const int32_t pfd = usr::p9_open(ring, "/dev/power", abi::kOpenWrite);
        if (pfd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(pfd),
                                               reinterpret_cast<uintptr_t>(act),
                                               static_cast<uint32_t>(usr::cstr_len(act)), 0, 94));
            usr::close(ring, pfd);
        } else {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] /dev/power unavailable\n");
        }
        g_last_status = 0;
    } else if (cmd_eq(cmd, "jobs")) {
        print_jobs(ring, cons_fd, shm_id, shm_buf, false);
        g_last_status = 0;
    } else if (cmd_eq(cmd, "fg") || (starts_with(cmd, "fg ") && cmd[3] != '\0')) {
        jobs_poll(ring);
        Job* const j = job_number(cmd + 2);
        if (j) {
            const int32_t pid = j->pid;
            if (j->code < 0) {
                sh_set_fg_pid(ring, pid);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSignal, static_cast<uint32_t>(pid), 0, 0, abi::kSigCont, 95));
            }
            g_last_status = job_wait(ring, *j);
            sh_set_fg_pid(ring, 0);
            print_job_end(ring, cons_fd, shm_id, shm_buf, "[sh] fg pid=", pid, g_last_status);
        } else {
            g_last_status = 1;
        }
    } else if (cmd_eq(cmd, "bg") || (starts_with(cmd, "bg ") && cmd[3] != '\0')) {
        jobs_poll(ring);
        Job* const j = job_number(cmd + 2);
        g_last_status = j && j->code < 0 ? 0 : 1;
        if (g_last_status == 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSignal, static_cast<uint32_t>(j->pid), 0, 0, abi::kSigCont, 95));
            pos = usr::append_str(line, pos, "[sh] bg pid=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(j->pid));
            pos = usr::append_str(line, pos, " resumed\n");
            line[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, line);
        }
    } else if (cmd_eq(cmd, "wait")) {
        g_last_status = 0;
        for (Job& j : g_jobs) {
            if (j.pid == 0) continue;
            const int32_t pid = j.pid;
            g_last_status = job_wait(ring, j);
            print_job_end(ring, cons_fd, shm_id, shm_buf, "[sh] wait pid=", pid, g_last_status);
        }
    } else if (starts_with(cmd, "wait ") && cmd[5] != '\0') {
        Job* j = cmd[5] == '%' ? job_number(cmd + 5) : nullptr;
        const int32_t pid = j ? j->pid : static_cast<int32_t>(parse_u32(cmd + 5));
        for (Job& k : g_jobs) if (pid > 0 && k.pid == pid) j = &k;
        const int32_t code = j ? job_wait(ring, *j) : pid > 0 ? wait_retry(ring, pid) : -1;
        g_last_status = code >= 0 ? code : 99;
        print_job_end(ring, cons_fd, shm_id, shm_buf, "[sh] wait pid=", pid, g_last_status);
    } else if (cmd_eq(cmd, "ls")) {
        char cwd[64]{};
        const int32_t cfd = usr::p9_open(ring, "/proc/cwd", abi::kOpenRead);
        if (cfd >= 0) {
            const int32_t n = usr::p9_read(ring, cfd, cwd, sizeof(cwd) - 1);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cfd), 0, 0, 0, 70));
            if (n > 0) cwd[n] = '\0';
        }
        if (cwd[0] == '\0') { cwd[0] = '/'; cwd[1] = '\0'; }
        g_last_status = list_path(ring, cons_fd, shm_id, shm_buf, cwd);
    } else if (cmd_eq(cmd, "ls /")) {
        g_last_status = list_path(ring, cons_fd, shm_id, shm_buf, "/");
    } else if (cmd_eq(cmd, "mounts")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/mounts");
    } else if (ls_path && *ls_path != '\0' && *ls_path != '-') {
        g_last_status = list_path(ring, cons_fd, shm_id, shm_buf, ls_path);
    } else if (starts_with(cmd, "cp ") && cmd[3] != '\0') {
        uint32_t copied = 0;
        const bool ok = sh_copy_file(ring, shm_id, shm_buf, raw, copied);
        g_last_status = ok ? 0 : 1;
        pos = 0;
        pos = usr::append_str(line, pos, ok ? "[sh] cp OK (bytes=" : "[sh] cp FAIL (bytes=");
        pos = usr::append_uint(line, pos, copied);
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "exec ") && cmd[5] != '\0') {
        const char* p = cmd + 5;
        while (*p && *p != ' ') ++p;
        usr::Vec<char> name, out;
        const bool named = name.append(cmd + 5, static_cast<size_t>(p - (cmd + 5))) && name.push('\0');
        const char* path = named ? name.data() : "";
        const size_t pi = usr::cstr_len(path);
        const char* args = cmd + 5; // Include program path as argv[0] for libc main(argc, argv)
        const size_t args_len = usr::cstr_len(args);

        abi::StatInfo st{};
        abi::Sqe sq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(path),
                                    static_cast<uint32_t>(pi), 0, 86);
        sq.aux[0] = reinterpret_cast<uintptr_t>(&st);
        int32_t sr = ring_call_retry(ring, sq);
        size_t total = (sr == 0 && st.kind == 1) ? st.size : 0;
        int32_t exit_code = 400;
        if (total >= 52) {
            abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, 0, 0, 0, 2u, 88);
            if (args_len > 0) {
                sp.aux[0] = reinterpret_cast<uintptr_t>(args);
                sp.aux[1] = args_len;
            }
            sp.aux[2] = abi::spawn_stdio(g_std[0], g_std[1], g_std[2]);
            const int32_t efd = usr::open_program(ring, path, sp);
            const int32_t child = efd < 0 ? efd : usr::ring_call(ring, sp);
            if (efd >= 0) usr::close(ring, efd);
            if (child >= 0) {
                sh_set_fg_pid(ring, child);
                exit_code = wait_retry(ring, child);
                sh_set_fg_pid(ring, 0);
            } else exit_code = (efd < 0 ? 300 : 1000) - child;
        }
        pos = 0;
        pos = usr::append_str(line, pos, (exit_code == 0) ? "[sh] disk_exec OK (" : "[sh] disk_exec FAIL (");
        (void)(out.append(line, pos) && out.append(path, pi));
        pos = usr::append_str(line, 0, ", bytes=");
        pos = usr::append_uint(line, pos, total);
        pos = usr::append_str(line, pos, ", exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(exit_code >= 0 ? exit_code : 99));
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        (void)out.append(line, pos + 1);
        sh_print(ring, cons_fd, shm_id, shm_buf, out.failed() ? "[sh] out of memory\n" : out.data());
    } else if (cmd_eq(cmd, "exectest")) {
        const int32_t efd = usr::p9_open(ring, "/boot/hello", abi::kOpenRead);
        uint8_t* elf_buf = static_cast<uint8_t*>(usr::malloc(163840));
        size_t total = 0;
        if (efd >= 0 && elf_buf != nullptr) {
            while (total < 163840) {
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(efd),
                                            reinterpret_cast<uintptr_t>(elf_buf + total),
                                            static_cast<uint32_t>(163840 - total), 0, 86);
                rd.aux[1] = total;
                const int32_t n = usr::ring_call(ring, rd);
                if (n <= 0) break;
                total += static_cast<size_t>(n);
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(efd), 0, 0, 0, 87));
        }
        int32_t exit_code = -1;
        if (total >= 52) {
            const abi::Sqe start = usr::make_sqe(abi::OpCode::kSpawn, 0, reinterpret_cast<uintptr_t>(elf_buf),
                                                 static_cast<uint32_t>(total), 2u | abi::kSpawnElfBuf, 88);
            const int32_t child = usr::ring_call(ring, start);
            if (child >= 0) exit_code = wait_retry(ring, child);
            elf_buf[18] ^= 0xFFu; // e_machine: for no machine at all
            if (usr::ring_call(ring, start) != abi::kErrInval) exit_code = 98;
        }
        if (elf_buf) usr::free(elf_buf);
        pos = 0;
        pos = usr::append_str(line, pos, (exit_code == 0) ? "[sh] elf_exec OK (bytes=" : "[sh] elf_exec FAIL (bytes=");
        pos = usr::append_uint(line, pos, total);
        pos = usr::append_str(line, pos, ", exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(exit_code >= 0 ? exit_code : 99));
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "cat ") && cmd[4] != '\0') {
        g_last_status = cat_path(ring, cons_fd, shm_id, shm_buf, cmd + 4) ? 0 : 1;
    } else if (starts_with(cmd, "stat ") && cmd[5] != '\0') {
        const char* path = cmd + 5;
        abi::StatInfo st{};
        const int32_t r = sh_stat_path(ring, path, st);
        g_last_status = r == 0 ? 0 : 1;
        ShText text;
        if (!text.reserve(cmd_len + 64)) return;
        pos = usr::append_str(text.p, 0, "[sh] stat ");
        pos = usr::append_str(text.p, pos, path);
        if (r == 0) {
            pos = usr::append_str(text.p, pos, " kind=");
            pos = usr::append_uint(text.p, pos, st.kind);
            pos = usr::append_str(text.p, pos, " size=");
            pos = usr::append_uint(text.p, pos, st.size);
        } else {
            pos = usr::append_str(text.p, pos, " ENOENT");
        }
        pos = usr::append_str(text.p, pos, "\n");
        text.p[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, text.p);
    } else if (starts_with(cmd, "mkdir ") && cmd[6] != '\0') {
        const char* path = cmd + 6;
        // An explicit mode reports an existing entry as an error.
        constexpr uint32_t flags = abi::kCreateMode | (0755u << abi::kCreateModeShift);
        const abi::Sqe sq = usr::make_sqe(abi::OpCode::kMkdir, 0, reinterpret_cast<uintptr_t>(path),
                                           static_cast<uint32_t>(usr::cstr_len(path)), flags, 81);
        g_last_status = ring_call_retry(ring, sq) == 0 ? 0 : 1;
    } else if (starts_with(cmd, "rm ") && cmd[3] != '\0') {
        g_last_status = unlink_retry(ring, cmd + 3) == 0 ? 0 : 1;
    } else if (cmd_eq(cmd, "ping 10.0.2.2")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/net/ping");
    } else if (starts_with(cmd, "ping ") && cmd[5] != '\0') {
        write_path(ring, shm_id, shm_buf, "/dev/net/ping", cmd + 5);
        cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/net/ping");
    } else if (cmd_eq(cmd, "smptest")) {
        static constexpr char kMod[] = "hello";
        const int32_t child = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                 reinterpret_cast<uintptr_t>(kMod),
                                                                 sizeof(kMod) - 1,
                                                                 2u | abi::kSpawnCore1, 89));
        int32_t exit_code = -1;
        if (child >= 0) exit_code = wait_retry(ring, child);
        pos = 0;
        pos = usr::append_str(line, pos, (exit_code == 0) ? "[sh] smp_spawn OK (tid=" : "[sh] smp_spawn FAIL (tid=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(child >= 0 ? child : 0));
        pos = usr::append_str(line, pos, ", exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(exit_code >= 0 ? exit_code : 99));
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "smpschedtest")) {
        int32_t p[2] = {-1, -1};
        usr::pipe(ring, p);
        static constexpr char kMod[] = "hello";
        static constexpr char kMsg[] = "hello-from-core1!";
        abi::Sqe sp = usr::make_sqe(abi::OpCode::kSpawn, 0, reinterpret_cast<uintptr_t>(kMod),
                                    sizeof(kMod) - 1, 3u | abi::kSpawnCore1, 90);
        sp.aux[0] = reinterpret_cast<uintptr_t>(kMsg);
        sp.aux[1] = sizeof(kMsg) - 1;
        sp.aux[2] = (1ULL << 32) | (0xFFFFULL << 16) | static_cast<uint64_t>(p[1]);
        const int32_t child = usr::ring_call(ring, sp);
        usr::close(ring, p[1]);
        char rx[64]{};
        size_t total = 0;
        for (;;) {
            int32_t n = read_retry(ring, p[0], rx + total, sizeof(rx) - 1 - total);
            if (n <= 0) break;
            total += static_cast<size_t>(n);
            if (total + 1 >= sizeof(rx)) break;
        }
        rx[total] = '\0';
        usr::close(ring, p[0]);
        const int32_t ec = (child >= 0) ? wait_retry(ring, child) : -1;
        pos = 0;
        pos = usr::append_str(line, pos, (ec == 0 && cmd_eq(rx, kMsg))
                                         ? "[sh] smp_xcore_pipe OK (rx=" : "[sh] smp_xcore_pipe FAIL (rx=");
        pos = usr::append_str(line, pos, rx);
        pos = usr::append_str(line, pos, " exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(ec >= 0 ? ec : 99));
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "vmtest")) {
        static constexpr char kMod[] = "hello";
        const int32_t c1 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                              reinterpret_cast<uintptr_t>(kMod),
                                                              sizeof(kMod) - 1, 7u, 91));
        const int32_t rc1 = (c1 >= 0) ? wait_retry(ring, c1) : -1;
        const int32_t c2 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                              reinterpret_cast<uintptr_t>(kMod),
                                                              sizeof(kMod) - 1, 8u, 92));
        const int32_t rc2 = (c2 >= 0) ? wait_retry(ring, c2) : -1;
        pos = 0;
        if (rc1 >= 128 && rc2 >= 128) {
            pos = usr::append_str(line, pos, "[sh] vm_wx OK (wx=EPERM ro_fault=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc1));
            pos = usr::append_str(line, pos, " unmap_fault=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc2));
            pos = usr::append_str(line, pos, ")\n");
        } else {
            pos = usr::append_str(line, pos, "[sh] vm_wx FAIL (rc1=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc1 >= 0 ? rc1 : 999));
            pos = usr::append_str(line, pos, " rc2=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc2 >= 0 ? rc2 : 999));
            pos = usr::append_str(line, pos, ")\n");
        }
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "threadtest")) {
        uint64_t stk1 = 0, stk2 = 0;
        abi::Sqe m1 = usr::make_sqe(abi::OpCode::kMap, 0, 0, 4096, abi::kProtRead | abi::kProtWrite, 156);
        m1.aux[0] = reinterpret_cast<uintptr_t>(&stk1);
        abi::Sqe m2 = usr::make_sqe(abi::OpCode::kMap, 0, 0, 4096, abi::kProtRead | abi::kProtWrite, 157);
        m2.aux[0] = reinterpret_cast<uintptr_t>(&stk2);
        const int32_t rm1 = usr::ring_call(ring, m1);
        const int32_t rm2 = usr::ring_call(ring, m2);

        static ThreadTestState st{};
        st.lock.state = 0;
        st.go = 0;
        st.counter = 0;
        st.done = 0;
        for (volatile uint32_t& e : st.exited) e = 1u;

        int32_t t1 = -1, t2 = -1, woke = 0, rc1 = -1, rc2 = -1;
        if (rm1 == abi::kErrOk && rm2 == abi::kErrOk && stk1 != 0 && stk2 != 0) {
            const uintptr_t entry = reinterpret_cast<uintptr_t>(&thread_test_worker);
            const uintptr_t arg = reinterpret_cast<uintptr_t>(&st);
            t1 = usr::thread_spawn(ring, entry, usr::stack_start(reinterpret_cast<void*>(static_cast<uintptr_t>(stk1)), 4096), arg);
            t2 = usr::thread_spawn(ring, entry, usr::stack_start(reinterpret_cast<void*>(static_cast<uintptr_t>(stk2)), 4096), arg);
            // A worker can be preempted between announcing readiness and
            // entering the kernel. Keep the gate closed until a single wake
            // actually finds both waiters. Early wakeups simply wait again.
            for (int tries = 0; t1 >= 0 && t2 >= 0 && tries < 100; ++tries) {
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 1, 158));
                woke = usr::futex_wake(ring, &st.go, 2u);
                if (woke == 2 || woke < 0) break;
            }
            __atomic_store_n(&st.go, 1u, __ATOMIC_RELEASE);
            // On SMP a woken worker may have already gone back to sleep.
            usr::futex_wake(ring, &st.go, 2u);
            auto join = [&](volatile uint32_t* exited) {
                while (__atomic_load_n(exited, __ATOMIC_ACQUIRE) != 0u) usr::futex_wait(ring, exited, 1u);
                return 0;
            };
            if (t1 >= 0) rc1 = join(&st.exited[0]);
            if (t2 >= 0) rc2 = join(&st.exited[1]);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, static_cast<uintptr_t>(stk1), 4096, 0, 160));
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0, static_cast<uintptr_t>(stk2), 4096, 0, 161));
        }
        pos = 0;
        if (rc1 == 0 && rc2 == 0 && st.counter == 40u && woke == 2) {
            pos = usr::append_str(line, pos, "[sh] thread_futex OK (threads=2 counter=");
            pos = usr::append_uint(line, pos, st.counter);
            pos = usr::append_str(line, pos, " wake=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(woke));
            pos = usr::append_str(line, pos, ")\n");
        } else {
            pos = usr::append_str(line, pos, "[sh] thread_futex FAIL (c=");
            pos = usr::append_uint(line, pos, st.counter);
            pos = usr::append_str(line, pos, " w=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(woke >= 0 ? woke : 99));
            pos = usr::append_str(line, pos, " rc1=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc1 >= 0 ? rc1 : 99));
            pos = usr::append_str(line, pos, " rc2=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(rc2 >= 0 ? rc2 : 99));
            pos = usr::append_str(line, pos, ")\n");
        }
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "mount ")) {
        // Resolve relative file paths against /proc/cwd so init can loop-mount files like "mount game.iso /mnt".
        auto resolve_abs = [&](const char* in, char* out, size_t cap) {
            if (!in || !*in || in[0] == '/') {
                const size_t n = usr::cstr_len(in ? in : "");
                const size_t cp = n + 1 < cap ? n : cap - 1;
                if (cp) __builtin_memcpy(out, in, cp);
                out[cp] = '\0';
                return;
            }
            char cwd[128]{};
            const int32_t cfd = usr::p9_open(ring, "/proc/cwd", abi::kOpenRead);
            if (cfd >= 0) {
                const int32_t n = usr::p9_read(ring, cfd, cwd, sizeof(cwd) - 1);
                usr::close(ring, cfd);
                if (n > 0) cwd[n] = '\0';
            }
            size_t cl = usr::cstr_len(cwd);
            while (cl > 0 && (cwd[cl - 1] == '\n' || cwd[cl - 1] == '\r')) cwd[--cl] = '\0';
            if (cl == 0) { cwd[0] = '/'; cwd[1] = '\0'; cl = 1; }
            const char* rel = in;
            if (rel[0] == '.' && rel[1] == '/') rel += 2;
            size_t o = 0;
            for (size_t i = 0; i < cl && o + 1 < cap; ++i) out[o++] = cwd[i];
            if (o > 0 && out[o - 1] != '/' && o + 1 < cap) out[o++] = '/';
            for (size_t i = 0; rel[i] && o + 1 < cap; ++i) out[o++] = rel[i];
            out[o] = '\0';
        };
        const char* p = cmd + 6;
        char toks[8][128]{};
        size_t ntok = 0;
        while (*p && ntok < 8u) {
            while (*p == ' ') ++p;
            if (!*p) break;
            size_t tl = 0;
            while (*p && *p != ' ' && tl + 1 < sizeof(toks[0])) toks[ntok][tl++] = *p++;
            toks[ntok][tl] = '\0';
            ++ntok;
        }
        bool volume = false;
        size_t src_idx = ntok;
        for (size_t i = 0; i < ntok; ++i) {
            if ((cmd_eq(toks[i], "-t") || cmd_eq(toks[i], "-o")) && i + 1u < ntok) {
                volume = true;
                ++i;
            } else if (cmd_eq(toks[i], "rw") || cmd_eq(toks[i], "ro")) {
                volume = true;
            } else if (src_idx == ntok) {
                src_idx = i;
            }
        }
        char abs_src[192]{};
        if (src_idx < ntok) {
            const char* s = toks[src_idx];
            if (starts_with(s, "/dev/") || starts_with(s, "/") || starts_with(s, "./") || starts_with(s, "../")) {
                volume = true;
            } else {
                for (const char* q = s; *q; ++q) if (*q == '=' || *q == '/') volume = true;
            }
            resolve_abs(s, abs_src, sizeof(abs_src));
            if (!volume) {
                abi::StatInfo st{};
                abi::Sqe ssq = usr::make_sqe(abi::OpCode::kStat, 0, reinterpret_cast<uintptr_t>(abs_src),
                                             static_cast<uint32_t>(usr::cstr_len(abs_src)), 0, 161);
                ssq.aux[0] = reinterpret_cast<uintptr_t>(&st);
                if (usr::ring_call(ring, ssq) == 0 && st.kind == 1) volume = true;
            }
        }
        if (volume) { // a disk volume or regular image file: init starts its service (and loop-srv if file)
            char full[256]{};
            size_t fl = usr::append_str(full, 0, "mount");
            for (size_t i = 0; i < ntok && fl + 2 < sizeof(full); ++i) {
                full[fl++] = ' ';
                const char* piece = (i == src_idx && !starts_with(toks[i], "UUID=") &&
                                     !starts_with(toks[i], "LABEL=") && !starts_with(toks[i], "PARTUUID="))
                                    ? abs_src : toks[i];
                const size_t pl = usr::cstr_len(piece);
                const size_t cp = (fl + pl < sizeof(full)) ? pl : (sizeof(full) - 1u - fl);
                __builtin_memcpy(full + fl, piece, cp);
                fl += cp;
            }
            full[fl] = '\0';
            const int32_t r = write_service_command(ring, shm_id, shm_buf, "/proc/svc", full);
            g_last_status = r < 0;
            sh_print(ring, cons_fd, shm_id, shm_buf, r >= 0 ? "[sh] mount OK\n" : r == abi::kErrNoEnt ? "[sh] mount: no such volume or file\n" :
                     r == abi::kErrPerm ? "[sh] mount: permission denied\n" : "[sh] mount: no known file system, or in use\n");
            return;
        }
        const char* srv = ntok > 0 ? toks[0] : "";
        const char* mnt = ntok > 1 ? toks[1] : "";
        const size_t sl = usr::cstr_len(srv), ml = usr::cstr_len(mnt);
        abi::Sqe mq = usr::make_sqe(abi::OpCode::kMount, 0, reinterpret_cast<uintptr_t>(mnt),
                                    static_cast<uint32_t>(ml), 0, 162);
        mq.aux[0] = reinterpret_cast<uintptr_t>(srv);
        mq.aux[1] = ml > 0 ? sl : 0;
        const int32_t r = usr::ring_call(ring, mq);
        sh_print(ring, cons_fd, shm_id, shm_buf, (r == abi::kErrOk) ? "[sh] mount OK\n" : "[sh] mount FAIL\n");
    } else if (cmd_eq(cmd, "losetup") || starts_with(cmd, "losetup ")) {
        const char* p = cmd + 7;
        while (*p == ' ') ++p;
        if (!*p) {
            cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/loop.ctl");
            g_last_status = 0;
            return;
        }
        char lcmd[256]{};
        if (starts_with(p, "-d ")) {
            p += 3;
            while (*p == ' ') ++p;
            (void)usr::fmt_buf(lcmd, "detach %s", p);
        } else {
            bool ro = false;
            if (starts_with(p, "-r ")) { ro = true; p += 3; while (*p == ' ') ++p; }
            char abs[192]{};
            if (*p == '/') {
                (void)usr::fmt_buf(abs, "%s", p);
            } else {
                char cwd[128]{};
                const int32_t cfd = usr::p9_open(ring, "/proc/cwd", abi::kOpenRead);
                if (cfd >= 0) {
                    const int32_t n = usr::p9_read(ring, cfd, cwd, sizeof(cwd) - 1);
                    usr::close(ring, cfd);
                    if (n > 0) cwd[n] = '\0';
                }
                size_t cl = usr::cstr_len(cwd);
                while (cl > 0 && (cwd[cl - 1] == '\n' || cwd[cl - 1] == '\r')) cwd[--cl] = '\0';
                if (cl == 0) { cwd[0] = '/'; cwd[1] = '\0'; cl = 1; }
                const char* rel = (p[0] == '.' && p[1] == '/') ? p + 2 : p;
                (void)usr::fmt_buf(abs, cwd[cl - 1] == '/' ? "%s%s" : "%s/%s", cwd, rel);
            }
            (void)usr::fmt_buf(lcmd, "%s %s", ro ? "attach_ro" : "attach_rw", abs);
        }
        const int32_t r = write_service_command(ring, shm_id, shm_buf, "/dev/loop.ctl", lcmd);
        g_last_status = r < 0;
        if (r >= 0) {
            cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/loop.ctl");
        } else {
            sh_print(ring, cons_fd, shm_id, shm_buf, r == abi::kErrBusy ? "[sh] losetup: busy\n" :
                     r == abi::kErrNoEnt ? "[sh] losetup: not found\n" :
                     r == abi::kErrPerm ? "[sh] losetup: permission denied\n" : "[sh] losetup: failed\n");
        }
    } else if (starts_with(cmd, "umount ")) {
        const char* mnt = cmd + 7;
        size_t ml = 0;
        while (mnt[ml] != '\0') ++ml;
        int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmount, 0,
                                                       reinterpret_cast<uintptr_t>(mnt),
                                                       static_cast<uint32_t>(ml), 0, 163));
        if (r == abi::kErrNoEnt) { // the service of a disk ends
            const int32_t fd = usr::p9_open(ring, "/proc/svc", abi::kOpenWrite);
            abi::Sqe q = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd), reinterpret_cast<uintptr_t>(cmd), static_cast<uint32_t>(usr::cstr_len(cmd)), 0, 163);
            q.flags = abi::kSqeFlagWaitReply;
            if (fd >= 0) r = usr::call_service(ring, q);
            if (fd >= 0) usr::close(ring, fd);
        }
        sh_print(ring, cons_fd, shm_id, shm_buf, r >= 0 ? "[sh] umount OK\n" : r == abi::kErrBusy ? "[sh] umount: in use\n" : "[sh] umount FAIL\n");
    } else if (starts_with(cmd, "touch ") && cmd[6] != '\0') {
        const int32_t fd = open_retry(ring, cmd + 6, abi::kOpenWrite | abi::kOpenCreate);
        if (fd >= 0) usr::close(ring, fd);
        sh_print(ring, cons_fd, shm_id, shm_buf, fd >= 0 ? "[sh] touch OK\n" : "[sh] touch FAIL\n");
    } else if (cmd_eq(cmd, "id")) {
        const int32_t cur = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, 0xFFFFFFFFu, 0, 0, 0, 188));
        pos = 0;
        pos = usr::append_str(line, pos, "[sh] uid=");
        pos = usr::append_uint(line, pos, static_cast<uint32_t>(cur) & 0xFFFFu);
        pos = usr::append_str(line, pos, " gid=");
        pos = usr::append_uint(line, pos, (static_cast<uint32_t>(cur) >> 16) & 0xFFFFu);
        pos = usr::append_str(line, pos, "\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "su ") && cmd[3] != '\0') {
        const uint32_t u = parse_u32(cmd + 3);
        const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, u, 0, 0, u, 189));
        sh_print(ring, cons_fd, shm_id, shm_buf, r == abi::kErrOk ? "[sh] su OK\n" : "[sh] su EPERM\n");
    } else if (cmd_eq(cmd, "date")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/rtc");
    } else if (cmd_eq(cmd, "forktest")) {
        run_forktest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "constest")) {
        run_constest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "cowtest")) {
        run_cowtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "sigtest")) {
        run_sigtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "history")) {
        const size_t total = g_hist_count;
        const size_t start = (total > 16) ? (total - 16) : 0;
        ShText hl;
        for (size_t idx = start; idx < total; ++idx) {
            if (!hl.reserve(usr::cstr_len(g_history[idx % 16].p) + 24)) break;
            pos = usr::append_uint(hl.p, 0, idx + 1);
            pos = usr::append_str(hl.p, pos, " ");
            pos = usr::append_str(hl.p, pos, g_history[idx % 16].p);
            hl.p[pos++] = '\n';
            hl.p[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, hl.p);
        }
        g_last_status = 0;
    } else if (cmd_eq(cmd, "true")) {
        g_last_status = 0;
    } else if (cmd_eq(cmd, "false")) {
        g_last_status = 1;
    } else if (starts_with(cmd, "sh ") && cmd[3] != '\0') {
        run_script_file(ring, cons_fd, ticks_fd, shm_id, shm_buf, cmd + 3);
    } else if (starts_with(cmd, "source ") && cmd[7] != '\0') {
        run_script_file(ring, cons_fd, ticks_fd, shm_id, shm_buf, cmd + 7);
    } else if (starts_with(cmd, ". ") && cmd[2] != '\0') {
        run_script_file(ring, cons_fd, ticks_fd, shm_id, shm_buf, cmd + 2);
    } else if (cmd_eq(cmd, "test") || starts_with(cmd, "test ") || cmd_eq(cmd, "[") || starts_with(cmd, "[ ")) {
        static ShWords args;
        if (!args.parse(raw) || args.count == 0) {
            g_last_status = 2;
            return;
        }
        char* const* toks = args.words + 1;
        size_t nt = args.count - 1;
        if (cmd[0] == '[') {
            if (nt == 0 || !cmd_eq(toks[nt - 1], "]")) {
                g_last_status = 2;
                return;
            }
            --nt;
        }
        if (nt > 3) {
            g_last_status = 2;
            return;
        }
        bool cond = false;
        auto parse_i32 = [](const char* s) -> int32_t {
            bool neg = false;
            if (*s == '-') { neg = true; ++s; }
            int32_t v = 0;
            while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); ++s; }
            return neg ? -v : v;
        };
        if (nt == 1) {
            cond = (toks[0][0] != '\0');
        } else if (nt == 2) {
            if (cmd_eq(toks[0], "-n")) cond = (toks[1][0] != '\0');
            else if (cmd_eq(toks[0], "-z")) cond = (toks[1][0] == '\0');
            else if (cmd_eq(toks[0], "-f") || cmd_eq(toks[0], "-d") || cmd_eq(toks[0], "-e")) {
                abi::StatInfo st{};
                if (sh_stat_path(ring, toks[1], st) == 0) {
                    if (cmd_eq(toks[0], "-f")) cond = (st.kind == 1);
                    else if (cmd_eq(toks[0], "-d")) cond = (st.kind == 2);
                    else cond = true;
                }
            }
        } else if (nt == 3) {
            if (cmd_eq(toks[1], "=") || cmd_eq(toks[1], "==")) cond = cmd_eq(toks[0], toks[2]);
            else if (cmd_eq(toks[1], "!=")) cond = !cmd_eq(toks[0], toks[2]);
            else if (cmd_eq(toks[1], "-eq")) cond = (parse_i32(toks[0]) == parse_i32(toks[2]));
            else if (cmd_eq(toks[1], "-ne")) cond = (parse_i32(toks[0]) != parse_i32(toks[2]));
            else if (cmd_eq(toks[1], "-lt")) cond = (parse_i32(toks[0]) < parse_i32(toks[2]));
            else if (cmd_eq(toks[1], "-gt")) cond = (parse_i32(toks[0]) > parse_i32(toks[2]));
        }
        g_last_status = cond ? 0 : 1;
    } else if (starts_with(cmd, "source ") && cmd[7] != '\0') {
        run_script_file(ring, cons_fd, ticks_fd, shm_id, shm_buf, cmd + 7);
    } else if (cmd_eq(cmd, "scripttest")) {
        run_scripttest(ring, cons_fd, ticks_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "whoami")) {
        const int32_t cur = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetUid, 0xFFFFFFFFu, 0, 0, 0, 212));
        const uint32_t uid = static_cast<uint32_t>(cur) & 0xFFFFu;
        usr::Accounts accounts;
        usr::Account a;
        const bool known = accounts.load(ring) && accounts.by_uid(uid, a);
        const char* const uname = known ? a.name : uid == 0 ? "root" : "unknown";
        sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] ");
        sh_print(ring, cons_fd, shm_id, shm_buf, uname);
        sh_print(ring, cons_fd, shm_id, shm_buf, "\n");
    } else if (cmd_eq(cmd, "svc status")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/services");
    } else if (starts_with(cmd, "svc ") && cmd[4] != '\0') {
        if (write_service_command(ring, shm_id, shm_buf, "/proc/svc", cmd + 4) < 0)
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] svc command failed\n");
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/svc");
    } else if (cmd_eq(cmd, "svcdtest")) {
        run_svcdtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "nctest")) {
        run_nctest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "mmaptest")) {
        run_mmaptest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "socktest")) {
        run_socktest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "pietest")) {
        run_pietest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "demandtest")) {
        run_demandtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "schedtest")) {
        run_schedtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "nstest")) {
        run_nstest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "net2test")) {
        run_net2test(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "vmstress")) {
        run_vmstress(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "libctest")) {
        run_libctest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "smttest")) {
        run_smttest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "tasktest")) {
        run_tasktest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "filetest")) {
        run_filetest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "waittest")) {
        run_waittest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "pthreadtest")) {
        run_pthreadtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "debugtest")) {
        run_debugtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "cxxtest")) {
        run_cxxtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "ext2test")) {
        run_ext2test(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "lspci")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/pci");
    } else if (cmd_eq(cmd, "lsdrv")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/drivers");
    } else if (cmd_eq(cmd, "pcitest")) {
        run_pcitest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "hidtest")) {
        run_hidtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "fbtest")) {
        run_fbtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "ipctest")) {
        run_ipctest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "sync")) {
        g_last_status = usr::sync_volumes(ring) ? 0 : 1;
        sh_print(ring, cons_fd, shm_id, shm_buf, g_last_status ? "[sh] sync FAIL\n" : "[sh] sync OK\n");
    } else if (starts_with(cmd, "nice ") && cmd[5] != '\0') {
        bool neg = (cmd[5] == '-');
        const char* p = neg ? cmd + 6 : cmd + 5;
        int32_t v = 0;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); ++p; }
        if (neg) v = -v;
        const int32_t rc = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSetPrio, 0, 0, 0, static_cast<uint32_t>(v), 226));
        sh_print(ring, cons_fd, shm_id, shm_buf, (rc == 0) ? "[sh] nice OK\n" : "[sh] nice FAIL\n");
    } else if (cmd_eq(cmd, "rtctest")) {
        run_rtctest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "dmesg")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/klog");
    } else if (cmd_eq(cmd, "syslogtest")) {
        run_syslogtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "mounttest")) {
        run_mounttest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "captest")) {
        static constexpr char kMod[] = "hello";
        const int32_t child = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                 reinterpret_cast<uintptr_t>(kMod),
                                                                 sizeof(kMod) - 1,
                                                                 5u | abi::kSpawnNoCaps, 82));
        int32_t exit_code = -1;
        if (child >= 0) {
            exit_code = wait_retry(ring, child);
        }
        pos = 0;
        pos = usr::append_str(line, pos, (exit_code == 0)
            ? "[sh] cap_attenuate OK (sandbox child: dev=EPERM spawn=EPERM bind=EPERM)\n"
            : "[sh] cap_attenuate FAIL\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "ps")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/ps");
    } else if (cmd_eq(cmd, "bind /my/note /tmp/note")) {
        usr::bind(ring, "/my/note", "/tmp/note");
        cat_path(ring, cons_fd, shm_id, shm_buf, "/my/note");
    } else if (cmd_eq(cmd, "heaptest")) {
        auto* a = static_cast<uint32_t*>(usr::malloc(64));
        auto* b = static_cast<uint32_t*>(usr::malloc(128));
        if (a && b && a != b) {
            a[0] = 0x12345678u;
            b[0] = 0xCAFEBABEu;
            usr::free(a);
            auto* c = static_cast<uint32_t*>(usr::malloc(48));
            if (c == a && b[0] == 0xCAFEBABEu) {
                usr::free(c);
                usr::free(b);
                sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] kmap_heap OK (libusr malloc/free/coalesce)\n");
            }
        }
    } else if (cmd_eq(cmd, "faulttest")) {
        const int32_t cid = usr::spawn(ring, "hello", 1);
        if (cid >= 0) {
            const int32_t code = wait_retry(ring, cid);
            pos = 0;
            pos = usr::append_str(line, pos, "[sh] fault_child reaped (exit=");
            pos = usr::append_uint(line, pos, static_cast<uint64_t>(code));
            pos = usr::append_str(line, pos, ")\n");
            line[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, line);
        }
    } else if (cmd_eq(cmd, "vfstest")) {
        write_path(ring, shm_id, shm_buf, "/var/tmp/alpha.txt", "alpha-block-data");
        write_path(ring, shm_id, shm_buf, "/var/tmp/beta.txt", "beta-block-data");
        cat_path(ring, cons_fd, shm_id, shm_buf, "/var/tmp/beta.txt");
        const int32_t ur = unlink_retry(ring, "/var/tmp/alpha.txt");
        const int32_t after = open_retry(ring, "/var/tmp/alpha.txt", abi::kOpenRead);
        if (ur == 0 && after == abi::kErrNoEnt) {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] vfs_unlink OK (alpha=ENOENT)\n");
        }
    } else if (cmd_eq(cmd, "reaptest")) {
        // Repeated temporary ELF-sized mappings exceed the mac99 heap if not reclaimed.
        constexpr uint32_t kBufferBytes = 256u * 1024u;
        int reaped = 0;
        for (int i = 0; i < 12; ++i) {
            const int32_t cid = usr::spawn(ring, "hello", 2);
            if (cid < 0) break;
            if (wait_retry(ring, cid) == 0) ++reaped;
        }
        int unmapped = 0;
        for (; unmapped < 12; ++unmapped) {
            void* p = usr::map_pages(ring, kBufferBytes);
            if (!p || usr::ring_call(ring, usr::make_sqe(abi::OpCode::kUnmap, 0,
                    reinterpret_cast<uintptr_t>(p), kBufferBytes, 0, 79)) != 0) break;
        }
        if (reaped == 12 && unmapped == 12) {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] reap_stress OK (reaped=12, unmap=OK)\n");
        }
    } else if (cmd_eq(cmd, "polltest")) {
        int32_t pfds[2] = {-1, -1};
        bool out_ok = false, in_ok = false, hup_ok = false, epoll_ok = false;
        if (usr::pipe(ring, pfds) == 0) {
            abi::PollFd p1[2] = {
                {pfds[0], abi::kPollIn, 0},
                {pfds[1], abi::kPollOut, 0},
            };
            const int32_t r1 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kPoll, 0,
                                                                  reinterpret_cast<uintptr_t>(p1), 2, 0, 96));
            out_ok = (r1 == 1 && p1[0].revents == 0 && (p1[1].revents & abi::kPollOut) != 0);

            usr::write(ring, pfds[1], "hi", 2);
            abi::PollFd p2[1] = {{pfds[0], abi::kPollIn, 0}};
            const int32_t r2 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kPoll, 0,
                                                                  reinterpret_cast<uintptr_t>(p2), 1, 0, 97));
            in_ok = (r2 == 1 && (p2[0].revents & abi::kPollIn) != 0);

            char tmp[4];
            usr::read(ring, pfds[0], tmp, 2);
            usr::close(ring, pfds[1]);
            abi::PollFd p3[1] = {{pfds[0], abi::kPollIn, 0}};
            const int32_t r3 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kPoll, 0,
                                                                  reinterpret_cast<uintptr_t>(p3), 1, 0, 98));
            hup_ok = (r3 == 1 && (p3[0].revents & abi::kPollHup) != 0);
            usr::close(ring, pfds[0]);
        }
        // Persistent O(ready) kEventSet (epoll): level, edge, one-shot, nested set, close auto-detach + lock-free fast syscalls.
        {
            int32_t ep = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kEventSet, 0, 0, 0, abi::kEventSetCreate, 100));
            int32_t ep2 = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kEventSet, 0, 0, 0, abi::kEventSetCreate, 101));
            int32_t ep_pipe[2] = {-1, -1};
            if (ep >= 0 && ep2 >= 0 && usr::pipe(ring, ep_pipe) == 0) {
                abi::Sqe add = usr::make_sqe(abi::OpCode::kEventSet, static_cast<uint32_t>(ep), 0, 0, abi::kEventSetAdd, 102);
                add.aux[0] = static_cast<uint32_t>(ep_pipe[0]);
                add.aux[1] = abi::kPollIn;
                add.offset = 0x1122334455667788ULL;
                abi::Sqe nest = usr::make_sqe(abi::OpCode::kEventSet, static_cast<uint32_t>(ep2), 0, 0, abi::kEventSetAdd, 103);
                nest.aux[0] = static_cast<uint32_t>(ep);
                nest.aux[1] = abi::kPollIn;
                nest.offset = 0x99ULL;
                abi::EventItem ev[2]{};
                abi::Sqe wt = usr::make_sqe(abi::OpCode::kEventSet, static_cast<uint32_t>(ep),
                                            reinterpret_cast<uintptr_t>(ev), 2, abi::kEventSetWait, 104);
                wt.aux[0] = 0;
                abi::Sqe wt2 = usr::make_sqe(abi::OpCode::kEventSet, static_cast<uint32_t>(ep2),
                                             reinterpret_cast<uintptr_t>(ev), 2, abi::kEventSetWait, 105);
                wt2.aux[0] = 0;

                bool ok = (usr::ring_call(ring, add) == 0 && usr::ring_call(ring, nest) == 0 &&
                           usr::ring_call(ring, wt) == 0 && usr::ring_call(ring, wt2) == 0);
                // Write -> level-triggered + nested ep2 ready!
                usr::write(ring, ep_pipe[1], "ab", 2);
                ok = ok && (usr::ring_call(ring, wt2) == 1 && ev[0].user_data == 0x99ULL);
                ok = ok && (usr::ring_call(ring, wt) == 1 && ev[0].fd == ep_pipe[0] &&
                            ev[0].user_data == 0x1122334455667788ULL && (ev[0].events & abi::kPollIn));
                // Level-triggered stays ready on second wait before drain.
                ok = ok && (usr::ring_call(ring, wt) == 1);
                // Switch to edge-triggered (kPollEdge): fires once, then 0 until new write.
                abi::Sqe mod = usr::make_sqe(abi::OpCode::kEventSet, static_cast<uint32_t>(ep), 0, 0, abi::kEventSetMod, 106);
                mod.aux[0] = static_cast<uint32_t>(ep_pipe[0]);
                mod.aux[1] = abi::kPollIn | abi::kPollEdge;
                mod.offset = 0xCAFEULL;
                ok = ok && (usr::ring_call(ring, mod) == 0 &&
                            usr::ring_call(ring, wt) == 1 && ev[0].user_data == 0xCAFEULL &&
                            usr::ring_call(ring, wt) == 0);
                usr::write(ring, ep_pipe[1], "c", 1);
                ok = ok && (usr::ring_call(ring, wt) == 1 && ev[0].user_data == 0xCAFEULL);
                // Switch to one-shot (kPollOneShot): disarms after 1 delivery even across new writes.
                mod.aux[1] = abi::kPollIn | abi::kPollOneShot;
                mod.offset = 0xBEEFULL;
                ok = ok && (usr::ring_call(ring, mod) == 0 &&
                            usr::ring_call(ring, wt) == 1 && ev[0].user_data == 0xBEEFULL);
                usr::write(ring, ep_pipe[1], "d", 1);
                ok = ok && (usr::ring_call(ring, wt) == 0);
                // Auto-detach on close(ep_pipe[0]).
                usr::close(ring, ep_pipe[0]);
                abi::Sqe del = usr::make_sqe(abi::OpCode::kEventSet, static_cast<uint32_t>(ep), 0, 0, abi::kEventSetDel, 107);
                del.aux[0] = static_cast<uint32_t>(ep_pipe[0]);
                ok = ok && (usr::ring_call(ring, del) == abi::kErrNoEnt);
                usr::close(ring, ep_pipe[1]);
                // Verify lock-free fast-path syscalls (kNop, kGetId, kClockRead, uncontended kFutexWake).
                abi::ClockTime ct{};
                uint32_t fword = 0;
                ok = ok && (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kNop, 0, 0, 0, 0, 108)) == 0) &&
                           (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kGetId, 0, 0, 0, 0, 109)) > 0) &&
                           (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClock, 0, reinterpret_cast<uintptr_t>(&ct), 0, abi::kClockRead, 110)) == 0) &&
                           (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kFutexWake, 0, reinterpret_cast<uintptr_t>(&fword), 0, 1, 111)) == 0);
                epoll_ok = ok;
            }
            if (ep2 >= 0) usr::close(ring, ep2);
            if (ep >= 0) usr::close(ring, ep);
        }
        pos = 0;
        pos = usr::append_str(line, pos, (out_ok && in_ok && hup_ok && epoll_ok)
                                         ? "[sh] poll OK (out=1 in=1 hup=1 epoll=1)\n"
                                         : "[sh] poll FAIL\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "pipetest")) {
        int32_t pfds[2] = {-1, -1};
        if (usr::pipe(ring, pfds) == 0) {
            static constexpr char kPipeMsg[] = "hello-via-kpipe!";
            usr::write(ring, pfds[1], kPipeMsg, sizeof(kPipeMsg) - 1);
            usr::close(ring, pfds[1]);
            char pbuf[64];
            const int32_t n = usr::read(ring, pfds[0], pbuf, sizeof(pbuf) - 1);
            const int32_t eof = usr::read(ring, pfds[0], pbuf, sizeof(pbuf) - 1);
            usr::close(ring, pfds[0]);
            if (n > 0 && eof == 0) {
                pbuf[n] = '\0';
                pos = 0;
                pos = usr::append_str(line, pos, "[sh] pipe_rx=");
                pos = usr::append_str(line, pos, pbuf);
                pos = usr::append_str(line, pos, "\n");
                line[pos] = '\0';
                sh_print(ring, cons_fd, shm_id, shm_buf, line);
            }
        }
    } else if (cmd_eq(cmd, "ticks")) {
        uint64_t t = 0;
        usr::p9_read(ring, ticks_fd, &t, sizeof(t));
        pos = 0;
        pos = usr::append_str(line, pos, "[sh] ticks=");
        pos = usr::append_uint(line, pos, t);
        pos = usr::append_str(line, pos, "\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "audit")) {
        auto check_caps = [&](const char* path, const char* expect) -> bool {
            const int32_t fd = usr::p9_open(ring, path, abi::kOpenRead);
            if (fd < 0) return false;
            char b[128]{};
            const int32_t n = usr::p9_read(ring, fd, b, sizeof(b) - 1);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 99));
            if (n <= 0) return false;
            b[n] = '\0';
            for (int32_t i = 0; i < n; ++i) {
                if (starts_with(b + i, expect)) return true;
            }
            return false;
        };
        char self[32]{};
        usr::append_str(self, usr::append_uint(self, usr::append_str(self, 0, "/proc/"), g_task_id), "/status");
        const bool ok = check_caps("/proc/0/status", "caps=0x1ff") &&
                        check_caps("/proc/1/status", "caps=0x3") &&
                        check_caps("/proc/2/status", "caps=0x6") &&
                        check_caps("/proc/3/status", "caps=0xa") &&
                        check_caps(self, "caps=0x170");
        sh_print(ring, cons_fd, shm_id, shm_buf,
                 ok ? "[sh] cap_audit OK (init=0x1ff cons=0x3 blk=0x6 net=0xa sh=0x170)\n"
                    : "[sh] cap_audit FAIL\n");
    } else if (cmd_eq(cmd, "env")) {
        ShEnv env;
        env_load(ring, env);
        for (char& c : env) if (c == '\0') c = '\n';
        if (env.push('\0')) sh_print(ring, cons_fd, shm_id, shm_buf, env.data());
    } else if (starts_with(cmd, "export ") && cmd[7] != '\0') {
        ShWordsLocal args;
        bool ok = args.parse(raw);
        for (size_t i = 1; ok && i < args.count; ++i) {
            const char* word = args.words[i];
            const size_t name_len = sh_name_len(word);
            if (word[name_len] == '=') ok = env_change(ring, word, name_len, word + name_len + 1, usr::cstr_len(word + name_len + 1));
            else ok = name_len > 0 && word[name_len] == '\0'; // every variable is exported
        }
        g_last_status = ok ? 0 : 1;
    } else if (cmd_eq(cmd, "rshtest")) {
        run_rshtest(ring, cons_fd, shm_id, shm_buf);
    } else if (cmd_eq(cmd, "httptest")) {
        static constexpr char kMod[] = "httpd";
        const int32_t hpid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                reinterpret_cast<uintptr_t>(kMod),
                                                                sizeof(kMod) - 1, 0, 96));
        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 20, 96));
        auto http_get = [&](const char* req, char* out, size_t cap) {
            out[0] = '\0';
            const int32_t cl = open_retry(ring, "/dev/net/tcp/clone", abi::kOpenRead);
            if (cl < 0) return;
            char* s = shm_buf + 2560;
            s[0] = '\0';
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cl), 0, 16, 0, 96);
            rd.flags = abi::kSqeFlagShm;
            rd.aux[0] = shm_id;
            rd.offset = 2560;
            (void)ring_call_retry(ring, rd);
            const uint32_t cid = parse_u32(s);
            char p[48];
            auto mkp = [&](const char* leaf) {
                size_t k = 0;
                k = usr::append_str(p, k, "/dev/net/tcp/");
                k = usr::append_uint(p, k, cid);
                k = usr::append_str(p, k, "/");
                k = usr::append_str(p, k, leaf);
                p[k] = '\0';
            };
            mkp("ctl");
            const int32_t ctl = open_retry(ring, p, abi::kOpenWrite);
            if (ctl >= 0) {
                static constexpr char kConn[] = "connect 127.0.0.1!8081";
                abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(ctl),
                                            reinterpret_cast<uintptr_t>(kConn), sizeof(kConn) - 1, 0, 96);
                (void)ring_call_retry(ring, wr);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ctl), 0, 0, 0, 96));
            }
            mkp("data");
            const int32_t dat = open_retry(ring, p, abi::kOpenRead | abi::kOpenWrite);
            if (dat >= 0) {
                const size_t rlen = usr::cstr_len(req);
                abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(dat),
                                            reinterpret_cast<uintptr_t>(req), static_cast<uint32_t>(rlen), 0, 96);
                (void)ring_call_retry(ring, wr);
                for (uint32_t tries = 0; tries < 100; ++tries) {
                    s[0] = '\0';
                    abi::Sqe drd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(dat), 0, static_cast<uint32_t>(cap - 1), 0, 96);
                    drd.flags = abi::kSqeFlagShm;
                    drd.aux[0] = shm_id;
                    drd.offset = 2560;
                    (void)usr::ring_call(ring, drd); // no data yet: this loop waits
                    if (s[0] != '\0') break;
                    if (tries < 15) {
                        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 96));
                    } else {
                        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10, 96));
                    }
                }
                size_t k = 0;
                while (k + 1 < cap && s[k] != '\0') { out[k] = s[k]; ++k; }
                out[k] = '\0';
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(dat), 0, 0, 0, 96));
            }
            mkp("ctl");
            const int32_t ctl2 = open_retry(ring, p, abi::kOpenWrite);
            if (ctl2 >= 0) {
                static constexpr char kCl[] = "close";
                abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(ctl2),
                                            reinterpret_cast<uintptr_t>(kCl), sizeof(kCl) - 1, 0, 96);
                (void)ring_call_retry(ring, wr);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ctl2), 0, 0, 0, 96));
            }
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cl), 0, 0, 0, 96));
        };
        auto has_sub = [&](const char* hay, const char* pat) -> bool {
            for (size_t i = 0; hay[i] != '\0'; ++i) {
                if (starts_with(hay + i, pat)) return true;
            }
            return false;
        };
        char r1[256], r2[256], r3[128];
        for (uint32_t attempt = 0; attempt < 6; ++attempt) {
            http_get("GET /proc/meminfo HTTP/1.1\r\n\r\n", r1, sizeof(r1));
            if (starts_with(r1, "HTTP/1.1")) break;
            (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 20, 96));
        }
        for (uint32_t attempt = 0; attempt < 3; ++attempt) {
            http_get("GET /persist HTTP/1.1\r\n\r\n", r2, sizeof(r2));
            if (starts_with(r2, "HTTP/1.1")) break;
            (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 20, 96));
        }
        http_get("GET /quit HTTP/1.1\r\n\r\n", r3, sizeof(r3));
        if (!starts_with(r3, "HTTP/1.1") && hpid >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kKill, static_cast<uint32_t>(hpid), 0, 0, 0, 96));
        }
        const int32_t hexit = (hpid >= 0) ? wait_retry(ring, hpid) : -1;
        const bool ok1 = starts_with(r1, "HTTP/1.1 200 OK") && has_sub(r1, "free_pages=");
        const bool ok2 = starts_with(r2, "HTTP/1.1 200 OK") && has_sub(r2, "persistent-disk-ok");
        pos = 0;
        pos = usr::append_str(line, pos, (ok1 && ok2 && hexit == 0)
                                         ? "[sh] httpd OK (meminfo=200 fs=200 exit="
                                         : "[sh] httpd FAIL (exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(hexit >= 0 ? hexit : 99));
        if (!(ok1 && ok2 && hexit == 0)) {
            pos = usr::append_str(line, pos, " r1=");
            pos = usr::append_str(line, pos, r1);
            pos = usr::append_str(line, pos, " r2=");
            pos = usr::append_str(line, pos, r2);
        }
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "svc")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/svc");
    } else if (cmd_eq(cmd, "svctest")) {
        if (write_service_command(ring, shm_id, shm_buf, "/proc/svc", "restart tmpfs-srv") < 0) {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] svc_mgr FAIL\n");
            return;
        }
        tmpfs_pid = -1;  // init now owns the replacement.
        const int32_t rfd = open_when_served(ring, "/tmp/note");
        bool ok = false;
        if (rfd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd), 0, 0, 0, 93));
            const int32_t sfd = usr::p9_open(ring, "/proc/svc", abi::kOpenRead);
            if (sfd >= 0) {
                char* sbuf = shm_buf + 2560;
                sbuf[0] = '\0';
                abi::Sqe srd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(sfd), 0, 190, 0, 94);
                srd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
                srd.aux[0] = shm_id;
                srd.offset = 2560;
                const int32_t sn = usr::ring_call(ring, srd);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(sfd), 0, 0, 0, 94));
                if (sn > 0) {
                    sbuf[sn < 190 ? sn : 190] = '\0';
                    for (int32_t i = 0; i < sn && sbuf[i] != '\0'; ++i) {
                        if (starts_with(sbuf + i, " restarts=1")) {
                            const char next = sbuf[i + sizeof(" restarts=1") - 1];
                            ok = next == '\0' || next == ' ';
                            break;
                        }
                    }
                }
            }
        }
        sh_print(ring, cons_fd, shm_id, shm_buf,
                 ok ? "[sh] svc_mgr OK (/proc/svc restarts=1)\n" : "[sh] svc_mgr FAIL\n");
    } else if (cmd_eq(cmd, "ttytest")) {
        auto ctl_write = [&](const char* s) {
            const int32_t cfd = usr::p9_open(ring, "/dev/consctl", abi::kOpenWrite);
            if (cfd >= 0) {
                abi::Sqe wr = usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(cfd),
                                            reinterpret_cast<uintptr_t>(s), usr::cstr_len(s), 0, 95);
                wr.flags = abi::kSqeFlagWaitReply;
                (void)ring_call_retry(ring, wr);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(cfd), 0, 0, 0, 95));
            }
        };
        // 1. Cooked backspace line editing via /dev/consctl inject.
        ctl_write("inject ab\bc\n");
        char* rbuf = shm_buf + 2560;
        rbuf[0] = '\0';
        abi::Sqe crd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cons_fd), 0, 32, 0, 95);
        crd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        crd.aux[0] = shm_id;
        crd.offset = 2560;
        const int32_t cooked = usr::ring_call(ring, crd);
        const bool edit_ok = cooked >= 0 && usr::str_eq(rbuf, static_cast<size_t>(cooked), "ac\n");

        // 2. Raw/cooked mode toggle via /dev/consctl.
        ctl_write("baud 115200");
        ctl_write("rawon");
        const int32_t ctl_fd = usr::p9_open(ring, "/dev/consctl", abi::kOpenRead);
        bool raw_ok = false;
        if (ctl_fd >= 0) {
            rbuf[0] = '\0';
            abi::Sqe q = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(ctl_fd), 0, 48, 0, 96);
            q.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
            q.aux[0] = shm_id;
            q.offset = 2560;
            const int32_t n = usr::ring_call(ring, q);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ctl_fd), 0, 0, 0, 96));
            if (n > 0 && n <= 48) {
                rbuf[n] = '\0';
                raw_ok = starts_with(rbuf, "mode=raw") && str_contains(rbuf, "baud=115200");
            }
        }
        ctl_write("rawoff");

        // 3. Foreground task SIGINT via Ctrl-C (/dev/consctl "fg <pid>" + "ctrlc").
        static constexpr char kMod[] = "hello";
        const int32_t child = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSpawn, 0,
                                                                 reinterpret_cast<uintptr_t>(kMod),
                                                                 sizeof(kMod) - 1, 6u, 97));
        int32_t sig_exit = -1;
        if (child >= 0) {
            char fgcmd[24];
            size_t fp = 0;
            fp = usr::append_str(fgcmd, fp, "fg ");
            fp = usr::append_uint(fgcmd, fp, static_cast<uint64_t>(child));
            fgcmd[fp] = '\0';
            ctl_write(fgcmd);
            ctl_write("ctrlc");
            sig_exit = wait_retry(ring, child);
            ctl_write("fg 0");
        }
        // 4. Interactive line editing over /dev/pts/0: history, cursor movement, forward delete, and Tab completion.
        bool lineedit_ok = false;
        ShText e1, e2;
        const char* e1_dbg = "";
        const char* e2_dbg = "";
        {
            int32_t pm = open_retry(ring, "/dev/pts/0/master", abi::kOpenRead | abi::kOpenWrite);
            int32_t ps = open_retry(ring, "/dev/pts/0/slave", abi::kOpenRead | abi::kOpenWrite);
            int32_t pc = open_retry(ring, "/dev/pts/0/ctl", abi::kOpenWrite);
            if (pm >= 0 && ps >= 0 && pc >= 0) {
                static constexpr char kRst[] = "reset";
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(pc),
                                                          reinterpret_cast<uintptr_t>(kRst), sizeof(kRst) - 1, 0, 98));
                static constexpr char kTabSeq[] = "hist\t\n";
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(pm),
                                                          reinterpret_cast<uintptr_t>(kTabSeq), sizeof(kTabSeq) - 1, 0, 98));
                if (read_interactive_line(ring, ps, "/dev/pts/0/ctl", shm_id, shm_buf, "$ ", e1)) e1_dbg = e1.p;

                record_history("hxi");
                static constexpr char kHistSeq[] = "\x1b[A\x1b[D\x1b[D\x1b[3~!\n";
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(pm),
                                                          reinterpret_cast<uintptr_t>(kHistSeq), sizeof(kHistSeq) - 1, 0, 98));
                if (read_interactive_line(ring, ps, "/dev/pts/0/ctl", shm_id, shm_buf, "$ ", e2)) e2_dbg = e2.p;
                lineedit_ok = cmd_eq(e1_dbg, "history") && cmd_eq(e2_dbg, "h!i");
                (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(pc),
                                                          reinterpret_cast<uintptr_t>(kRst), sizeof(kRst) - 1, 0, 98));
            }
            if (pc >= 0) usr::close(ring, pc);
            if (ps >= 0) usr::close(ring, ps);
            if (pm >= 0) usr::close(ring, pm);
        }

        pos = 0;
        pos = usr::append_str(line, pos, (edit_ok && raw_ok && sig_exit == 130 && lineedit_ok)
                                         ? "[sh] tty_sigint OK (edit=ac raw=OK sigint_exit="
                                         : "[sh] tty_sigint FAIL (sigint_exit=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(sig_exit >= 0 ? sig_exit : 0));
        if (!lineedit_ok) {
            pos = usr::append_str(line, pos, " e1=");
            pos = usr::append_str(line, pos, e1_dbg);
            pos = usr::append_str(line, pos, " e2=");
            pos = usr::append_str(line, pos, e2_dbg);
        }
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "mv") || starts_with(cmd, "mv ")) {
        static ShWords args;
        g_last_status = 2;
        if (args.parse(raw) && args.count == 3 && cmd_eq(args.words[0], "mv")) {
            const char* src = args.words[1];
            const char* dst = args.words[2];
            abi::Sqe sq = usr::make_sqe(abi::OpCode::kRename, 0, reinterpret_cast<uintptr_t>(src),
                                        static_cast<uint32_t>(usr::cstr_len(src)), 0, 95);
            sq.aux[0] = reinterpret_cast<uintptr_t>(dst);
            sq.aux[1] = usr::cstr_len(dst);
            g_last_status = ring_call_retry(ring, sq) == 0 ? 0 : 1;
        }
        sh_print(ring, cons_fd, shm_id, shm_buf, g_last_status == 0 ? "[sh] mv OK\n" : "[sh] mv FAIL\n");
    } else if (cmd_eq(cmd, "free")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/meminfo");
    } else if (cmd_eq(cmd, "shmtest")) {
        const int32_t sid = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 0, 0, 96));
        int32_t mr = -1, ur = -1;
        bool rw_ok = false;
        if (sid > 0) {
            const uintptr_t sva = usr::shm_map(ring, static_cast<uint32_t>(sid), 4096);
            mr = sva != 0 ? 0 : -1;
            if (mr == 0) {
                volatile uint32_t* p = reinterpret_cast<volatile uint32_t*>(sva);
                *p = 0xCAFEBABEu;
                rw_ok = (*p == 0xCAFEBABEu);
            }
            ur = usr::shm_unmap(ring, static_cast<uint32_t>(sid));
        }
        pos = 0;
        pos = usr::append_str(line, pos, (sid > 0 && mr == 0 && rw_ok && ur == 0)
                                         ? "[sh] shm_refcount OK (id=" : "[sh] shm_refcount FAIL (id=");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(sid > 0 ? sid : 0));
        pos = usr::append_str(line, pos, " unmap=OK)\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "pwd")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/cwd");
    } else if (starts_with(cmd, "cd ") && cmd[3] != '\0') {
        const char* dir = cmd + 3;
        int32_t r = ring_call_retry(ring, usr::make_sqe(abi::OpCode::kChdir, 0, reinterpret_cast<uintptr_t>(dir),
                                                   static_cast<uint32_t>(usr::cstr_len(dir)), 0, 95));
        if (r < 0) {
            pos = 0;
            pos = usr::append_str(line, pos, "[sh] cd: ");
            pos = usr::append_str(line, pos, dir);
            pos = usr::append_str(line, pos, (r == abi::kErrNoEnt) ? ": no such directory\n" : ": not a directory\n");
            line[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, line);
            g_last_status = 1;
        } else {
            g_last_status = 0;
        }
    } else if (starts_with(cmd, "sleep ") && cmd[6] != '\0') {
        const uint32_t ms = parse_u32(cmd + 6);
        uint64_t t0 = 0, t1 = 0;
        usr::p9_read(ring, ticks_fd, &t0, sizeof(t0));
        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, ms, 94));
        usr::p9_read(ring, ticks_fd, &t1, sizeof(t1));
        pos = 0;
        pos = usr::append_str(line, pos, "[sh] sleep ");
        pos = usr::append_uint(line, pos, ms);
        pos = usr::append_str(line, pos, "ms OK (dt_ticks=");
        pos = usr::append_uint(line, pos, t1 >= t0 ? (t1 - t0) : 0);
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (starts_with(cmd, "kill ") && cmd[5] != '\0') {
        const uint32_t pid = parse_u32(cmd + 5);
        const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kKill, pid, 0, 0, 0, 89));
        pos = 0;
        pos = usr::append_str(line, pos, r == 0 ? "[sh] killed pid=" : "[sh] kill FAIL pid=");
        pos = usr::append_uint(line, pos, pid);
        pos = usr::append_str(line, pos, "\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "restarttest")) {
        // Kill live tmpfs-srv (#4), verify /tmp/note is ENOENT, respawn tmpfs-srv, and verify recovery.
        const int32_t kr = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kKill, 4, 0, 0, 0, 89));
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWait, 4, 0, 0, 0, 90));
        const int32_t dead_fd = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
        const int32_t new_pid = respawn_tmpfs(ring);
        tmpfs_pid = new_pid;
        const int32_t rfd = open_when_served(ring, "/tmp/note");
        bool read_ok = false;
        if (rfd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd), 0, 0, 0, 93));
            static constexpr char kExpected[] = "recovered-tmpfs-ok";
            write_path(ring, shm_id, shm_buf, "/tmp/note", kExpected);
            const int32_t rfd2 = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
            if (rfd2 >= 0) {
                char* buf = shm_buf + 2560;
                buf[0] = '\0';
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd2), 0, 64, 0, 92);
                rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
                rd.aux[0] = shm_id;
                rd.offset = 2560;
                const int32_t n = usr::ring_call(ring, rd);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd2), 0, 0, 0, 93));
                read_ok = n == static_cast<int32_t>(sizeof(kExpected) - 1) && starts_with(buf, kExpected);
            }
        }
        pos = 0;
        pos = usr::append_str(line, pos,
            (kr == 0 && dead_fd == abi::kErrNoEnt && new_pid >= 0 && read_ok)
                ? "[sh] server_restart OK (killed=#4, dead=ENOENT, respawned=#"
                : "[sh] server_restart FAIL (killed=#4, respawned=#");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(new_pid >= 0 ? new_pid : 0));
        pos = usr::append_str(line, pos, ", read=");
        pos = usr::append_str(line, pos, read_ok ? "OK)\n" : "FAIL)\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "watchdogtest")) {
        if (tmpfs_pid <= 0) {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] watchdog FAIL (run restarttest first)\n");
            return;
        }
        // Trigger a real null-pointer page fault inside live tmpfs-srv, detect via kWait(0), and auto-respawn.
        if (write_service_command(ring, shm_id, shm_buf, "/tmp/note", "__CRASH__") != abi::kErrReset) {
            sh_print(ring, cons_fd, shm_id, shm_buf, "[sh] watchdog FAIL (expected server reset)\n");
            return;
        }
        uint32_t crashed_pid = 0;
        uint32_t crashed_code = 0;
        for (uint32_t tries = 0; tries < 16; ++tries) {
            uint32_t code = 0;
            abi::Sqe any = usr::make_sqe(abi::OpCode::kWait, 0, 0, 0, 0, 99);
            any.aux[0] = reinterpret_cast<uintptr_t>(&code);
            const int32_t got = ring_call_retry(ring, any);
            if (got > 0) {
                const uint32_t tid = static_cast<uint32_t>(got);
                // kWait(0) can also reap a task that exited before this test.
                if (tid == static_cast<uint32_t>(tmpfs_pid)) {
                    crashed_pid = tid;
                    crashed_code = code;
                    break;
                }
            }
        }
        const int32_t dead_fd = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
        const int32_t new_pid = respawn_tmpfs(ring);
        tmpfs_pid = new_pid;
        const int32_t rfd = open_when_served(ring, "/tmp/note");
        bool io_ok = false;
        if (rfd >= 0) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd), 0, 0, 0, 101));
            static constexpr char kExpected[] = "watchdog-recovered";
            write_path(ring, shm_id, shm_buf, "/tmp/note", kExpected);
            const int32_t rfd2 = usr::p9_open(ring, "/tmp/note", abi::kOpenRead);
            if (rfd2 >= 0) {
                char* buf = shm_buf + 2560;
                buf[0] = '\0';
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(rfd2), 0, 64, 0, 102);
                rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
                rd.aux[0] = shm_id;
                rd.offset = 2560;
                const int32_t n = usr::ring_call(ring, rd);
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(rfd2), 0, 0, 0, 103));
                io_ok = n == static_cast<int32_t>(sizeof(kExpected) - 1) && starts_with(buf, kExpected);
            }
        }
        pos = 0;
        pos = usr::append_str(line, pos,
            (crashed_pid > 0 && crashed_code >= 128 && dead_fd == abi::kErrNoEnt && new_pid >= 0 && io_ok)
                ? "[sh] watchdog OK (crashed=#" : "[sh] watchdog FAIL (crashed=#");
        pos = usr::append_uint(line, pos, crashed_pid);
        pos = usr::append_str(line, pos, " exit=");
        pos = usr::append_uint(line, pos, crashed_code);
        pos = usr::append_str(line, pos, " respawned=#");
        pos = usr::append_uint(line, pos, static_cast<uint64_t>(new_pid >= 0 ? new_pid : 0));
        pos = usr::append_str(line, pos, " io=");
        pos = usr::append_str(line, pos, io_ok ? "OK)\n" : "FAIL)\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);
    } else if (cmd_eq(cmd, "nslookup") || starts_with(cmd, "nslookup ")) {
        cat_path(ring, cons_fd, shm_id, shm_buf, "/dev/net/dns");
    } else if (cmd_eq(cmd, "nettest")) {
        auto shm_rd = [&](int32_t fd, char* out, size_t max_len) {
            char* buf = shm_buf + 2560;
            buf[0] = '\0';
            abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(fd), 0,
                                        static_cast<uint32_t>(max_len - 1), 0, 51);
            rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
            rd.aux[0] = shm_id;
            rd.offset = 2560;
            usr::ring_call(ring, rd);
            size_t i = 0;
            while (i + 1 < max_len && buf[i] != '\0') { out[i] = buf[i]; ++i; }
            out[i] = '\0';
        };
        auto wr_str = [&](int32_t fd, const char* s) {
            size_t n = usr::cstr_len(s);
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(fd),
                                               reinterpret_cast<uintptr_t>(s), static_cast<uint32_t>(n), 0, 53));
        };
        auto cl_fd = [&](int32_t fd) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(fd), 0, 0, 0, 52));
        };
        // Conversation directories are numbered by the clone file; other services may already hold low numbers.
        auto open_conv = [&](const char* proto, const char* id, const char* leaf, uint32_t flags) {
            char path[48];
            size_t p = usr::append_str(path, 0, "/dev/net/");
            p = usr::append_str(path, p, proto);
            p = usr::append_str(path, p, "/");
            for (size_t i = 0; id[i] >= '0' && id[i] <= '9' && p + 1 < sizeof(path); ++i) path[p++] = id[i];
            path[p] = '\0';
            p = usr::append_str(path, p, "/");
            p = usr::append_str(path, p, leaf);
            path[p] = '\0';
            return open_retry(ring, path, flags);
        };
        auto is_id = [](const char* id) { return id[0] >= '0' && id[0] <= '9'; };

        int32_t tcp_clone = abi::kErrNoEnt;
        while (tcp_clone < 0) tcp_clone = open_retry(ring, "/dev/net/tcp/clone", abi::kOpenRead);
        char cid[16]{};
        shm_rd(tcp_clone, cid, sizeof(cid));
        int32_t tcp_ctl = open_conv("tcp", cid, "ctl", abi::kOpenRead | abi::kOpenWrite);
        wr_str(tcp_ctl, "connect 127.0.0.1!80");
        int32_t tcp_data = open_conv("tcp", cid, "data", abi::kOpenRead | abi::kOpenWrite);
        wr_str(tcp_data, "GET / HTTP/1.0\r\n\r\n");
        char http_rx[64]{};
        shm_rd(tcp_data, http_rx, sizeof(http_rx));
        wr_str(tcp_ctl, "close");
        cl_fd(tcp_data);
        cl_fd(tcp_ctl);
        cl_fd(tcp_clone);

        int32_t udp_clone = open_retry(ring, "/dev/net/udp/clone", abi::kOpenRead);
        char ucid[16]{};
        shm_rd(udp_clone, ucid, sizeof(ucid));
        int32_t udp_ctl = open_conv("udp", ucid, "ctl", abi::kOpenRead | abi::kOpenWrite);
        wr_str(udp_ctl, "connect 127.0.0.1!9000");
        int32_t udp_data = open_conv("udp", ucid, "data", abi::kOpenRead | abi::kOpenWrite);
        wr_str(udp_data, "hello-udp-clone");
        char udp_rx[48]{};
        shm_rd(udp_data, udp_rx, sizeof(udp_rx));
        cl_fd(udp_data);
        cl_fd(udp_ctl);
        cl_fd(udp_clone);

        int32_t w_clone = open_retry(ring, "/dev/net/tcp/clone", abi::kOpenRead);
        char wcid[16]{};
        shm_rd(w_clone, wcid, sizeof(wcid));
        int32_t w_ctl = open_conv("tcp", wcid, "ctl", abi::kOpenRead | abi::kOpenWrite);
#if defined(KRNL_INTERACTIVE) || defined(KRNL_GUI)
        wr_str(w_ctl, "connect 10.0.2.2!80");
#else
        // QEMU's guestfwd sink accepts the test payload without a host listener.
        wr_str(w_ctl, "connect 10.0.2.100!80");
#endif
        int32_t w_data = open_conv("tcp", wcid, "data", abi::kOpenRead | abi::kOpenWrite);
        wr_str(w_data, "GET / HTTP/1.0");
        char wctl_st[64]{};
        shm_rd(w_ctl, wctl_st, sizeof(wctl_st));
        wr_str(w_ctl, "close");
        cl_fd(w_data);
        cl_fd(w_ctl);
        cl_fd(w_clone);

        const bool tcp_ok = (is_id(cid) && usr::starts_with(http_rx + 9, "200"));
        pos = 0;
        pos = usr::append_str(line, pos, tcp_ok ? "[sh] net_clone OK (tcp=200 udp=" : "[sh] net_clone FAIL (udp=");
        pos = usr::append_str(line, pos, udp_rx);
        pos = usr::append_str(line, pos, " ");
        pos = usr::append_str(line, pos, wctl_st);
        pos = usr::append_str(line, pos, ")\n");
        line[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, line);

        // Plan 9 TCP server socket test: announce 8080 -> connect -> listen -> data exchange, over IPv4 and IPv6.
        for (uint32_t v6 = 0; v6 < 2; ++v6) {
            int32_t l_clone = open_retry(ring, "/dev/net/tcp/clone", abi::kOpenRead);
            char lcid[16]{};
            shm_rd(l_clone, lcid, sizeof(lcid));
            int32_t l_ctl = open_conv("tcp", lcid, "ctl", abi::kOpenRead | abi::kOpenWrite);
            wr_str(l_ctl, "announce 8080");
            cl_fd(l_ctl);

            int32_t c_clone = open_retry(ring, "/dev/net/tcp/clone", abi::kOpenRead);
            char ccid[16]{};
            shm_rd(c_clone, ccid, sizeof(ccid));
            int32_t c_ctl = open_conv("tcp", ccid, "ctl", abi::kOpenRead | abi::kOpenWrite);
            wr_str(c_ctl, v6 ? "connect [::1]!8080" : "connect 127.0.0.1!8080");
            cl_fd(c_ctl);

            int32_t l_lis = open_conv("tcp", lcid, "listen", abi::kOpenRead);
            char acc_id[16]{};
            shm_rd(l_lis, acc_id, sizeof(acc_id));
            cl_fd(l_lis);

            int32_t c_data = open_conv("tcp", ccid, "data", abi::kOpenRead | abi::kOpenWrite);
            int32_t a_data = open_conv("tcp", acc_id, "data", abi::kOpenRead | abi::kOpenWrite);
            wr_str(c_data, "ping-server");
            char srv_rx[32]{};
            shm_rd(a_data, srv_rx, sizeof(srv_rx));
            wr_str(a_data, "pong-client");
            char cli_rx[32]{};
            shm_rd(c_data, cli_rx, sizeof(cli_rx));
            cl_fd(a_data);
            cl_fd(c_data);
            int32_t a_ctl = open_conv("tcp", acc_id, "ctl", abi::kOpenWrite);
            wr_str(a_ctl, "close");
            cl_fd(a_ctl);
            int32_t c_ctl2 = open_conv("tcp", ccid, "ctl", abi::kOpenWrite);
            wr_str(c_ctl2, "close");
            cl_fd(c_ctl2);
            int32_t l_ctl2 = open_conv("tcp", lcid, "ctl", abi::kOpenWrite);
            wr_str(l_ctl2, "close");
            cl_fd(l_ctl2);
            cl_fd(c_clone);
            cl_fd(l_clone);

            pos = 0;
            pos = usr::append_str(line, pos, (is_id(acc_id) && cmd_eq(srv_rx, "ping-server") && cmd_eq(cli_rx, "pong-client"))
                                             ? (v6 ? "[sh] tcp6_listen OK (accepted=" : "[sh] tcp_listen OK (accepted=")
                                             : (v6 ? "[sh] tcp6_listen FAIL (accepted=" : "[sh] tcp_listen FAIL (accepted="));
            pos = usr::append_str(line, pos, acc_id);
            pos = usr::append_str(line, pos, " rx=");
            pos = usr::append_str(line, pos, srv_rx);
            pos = usr::append_str(line, pos, " reply=");
            pos = usr::append_str(line, pos, cli_rx);
            pos = usr::append_str(line, pos, ")\n");
            line[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, line);
        }
    } else if (starts_with(cmd, "echo ") && cmd[5] != '\0') {
        g_last_status = sh_echo(ring, cons_fd, shm_id, shm_buf, raw);
    } else if (cmd[0] != '\0') {
        const char* ext_cmd = cmd;
        char prog[64]{};
        size_t plen = 0;
        while (ext_cmd[plen] != '\0' && ext_cmd[plen] != ' ' && ext_cmd[plen] != '\t' && plen + 1 < sizeof(prog)) {
            prog[plen] = ext_cmd[plen];
            ++plen;
        }
        prog[plen] = '\0';
        if (cmd_eq(prog, "shift")) {
            size_t n = 1;
            const char* sp = ext_cmd + plen;
            while (*sp == ' ' || *sp == '\t') ++sp;
            if (*sp >= '0' && *sp <= '9') {
                n = 0;
                while (*sp >= '0' && *sp <= '9') { n = n * 10 + static_cast<size_t>(*sp - '0'); ++sp; }
            }
            if (n > g_pos_argc) {
                g_last_status = 1;
            } else {
                for (size_t a = n; a < g_pos_argc; ++a) {
                    for (size_t k = 0; k < sizeof(g_pos_args[0]); ++k) g_pos_args[a - n][k] = g_pos_args[a][k];
                }
                g_pos_argc -= n;
                g_last_status = 0;
            }
            return;
        }
        if (cmd_eq(prog, "unset")) {
            ShWordsLocal args;
            bool ok = args.parse(raw);
            for (size_t i = 1; ok && i < args.count; ++i) ok = env_change(ring, args.words[i], usr::cstr_len(args.words[i]), nullptr, 0);
            g_last_status = ok ? 0 : 1;
            return;
        }
        if (cmd_eq(prog, "set") && starts_with(ext_cmd + plen, " --")) {
            const char* ap = ext_cmd + plen + 3;
            g_pos_argc = 0;
            while (*ap != '\0' && g_pos_argc < 9) {
                while (*ap == ' ' || *ap == '\t') ++ap;
                if (*ap == '\0') break;
                size_t al = 0;
                while (*ap != '\0' && *ap != ' ' && *ap != '\t' && al + 1 < sizeof(g_pos_args[0])) {
                    g_pos_args[g_pos_argc][al++] = *ap++;
                }
                g_pos_args[g_pos_argc][al] = '\0';
                ++g_pos_argc;
            }
            g_last_status = 0;
            return;
        }
        if (cmd_eq(prog, "read")) {
            const char* rp = ext_cmd + plen;
            while (*rp == ' ' || *rp == '\t') ++rp;
            char vname[32]{};
            size_t vl = 0;
            while (*rp != '\0' && *rp != ' ' && *rp != '\t' && *rp != '<' && vl + 1 < sizeof(vname)) vname[vl++] = *rp++;
            vname[vl] = '\0';
            while (*rp == ' ' || *rp == '\t') ++rp;
            const char* in_path = nullptr;
            char ipbuf[64]{};
            if (*rp == '<') {
                ++rp;
                while (*rp == ' ' || *rp == '\t') ++rp;
                size_t il = 0;
                while (*rp != '\0' && *rp != ' ' && *rp != '\t' && il + 1 < sizeof(ipbuf)) ipbuf[il++] = *rp++;
                ipbuf[il] = '\0';
                if (il == 0 || (*rp != '\0' && !sh_space(*rp))) {
                    g_last_status = 2;
                    return;
                }
                in_path = ipbuf;
            }
            char val[96]{};
            size_t val_len = 0;
            if (in_path) {
                const int32_t ifd = open_retry(ring, in_path, abi::kOpenRead);
                if (ifd < 0) {
                    g_last_status = 1;
                    return;
                }
                abi::Sqe rd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(ifd), 0, sizeof(val) - 1, 0, 265);
                rd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
                rd.aux[0] = shm_id;
                rd.offset = 2560;
                const int32_t n = ring_call_retry(ring, rd);
                usr::close(ring, ifd);
                if (n <= 0 || static_cast<uint32_t>(n) > rd.len) {
                    g_last_status = 1;
                    return;
                }
                while (val_len < static_cast<size_t>(n)) {
                    const char c = shm_buf[rd.offset + val_len];
                    if (c == '\0' || c == '\n' || c == '\r') break;
                    val[val_len++] = c;
                }
            } else {
                val_len = read_console_line(ring, cons_fd, shm_id, shm_buf, val, sizeof(val));
            }
            val[val_len] = '\0';
            g_last_status = vl == 0 || env_change(ring, vname, vl, val, val_len) ? 0 : 1;
            return;
        }
        if (const ShFunc* fn = func_find(prog)) {
            char saved_args[9][48]{};
            const size_t saved_argc = g_pos_argc;
            for (size_t a = 0; a < saved_argc; ++a) {
                for (size_t k = 0; k < sizeof(saved_args[0]); ++k) saved_args[a][k] = g_pos_args[a][k];
            }
            g_pos_argc = 0;
            const char* ap = ext_cmd + plen;
            while (*ap != '\0' && g_pos_argc < 9) {
                while (*ap == ' ' || *ap == '\t') ++ap;
                if (*ap == '\0') break;
                size_t al = 0;
                while (*ap != '\0' && *ap != ' ' && *ap != '\t' && al + 1 < sizeof(g_pos_args[0])) {
                    g_pos_args[g_pos_argc][al++] = *ap++;
                }
                g_pos_args[g_pos_argc][al] = '\0';
                ++g_pos_argc;
            }
            run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, fn->body);
            g_pos_argc = saved_argc;
            for (size_t a = 0; a < saved_argc; ++a) {
                for (size_t k = 0; k < sizeof(saved_args[0]); ++k) g_pos_args[a][k] = saved_args[a][k];
            }
            return;
        }
        bool missing = false;
        g_last_status = sh_run_pipeline(ring, cons_fd, shm_id, shm_buf, raw, false, &missing);
        if (missing && cmd_eq(raw, "top")) {
            // The built-in snapshot is still available on boot images without a disk utility.
            g_last_status = cat_path(ring, cons_fd, shm_id, shm_buf, "/proc/top") ? 0 : 1;
        } else if (missing) {
            ShText text;
            if (!text.reserve(cmd_len + 64)) return;
            pos = usr::append_str(text.p, 0, "[sh] unknown command: ");
            pos = usr::append_str(text.p, pos, cmd);
            pos = usr::append_str(text.p, pos, " (try 'help')\n");
            text.p[pos] = '\0';
            sh_print(ring, cons_fd, shm_id, shm_buf, text.p);
        }
    }
}

bool glob_match(const char* pat, size_t plen, const char* str, size_t slen) {
    const char *p = pat, *const pend = pat + plen, *s = str, *const send = str + slen;
    const char *star = nullptr, *star_at = nullptr; // where to go on after the last "*"
    while (s < send) {
        const char* next = s;
        const uint32_t c = utf8::take(next, send);
        const char* after = nullptr; // the pattern behind what matches c
        if (p < pend && *p == '*') {
            star = ++p;
            star_at = s;
            continue;
        }
        if (p < pend && *p == '?') {
            after = p + 1;
        } else if (p < pend && *p == '[') {
            const char* q = p + 1;
            const bool neg = q < pend && (*q == '!' || *q == '^');
            q += neg;
            bool matched = false;
            for (bool first = true; q < pend && (first || *q != ']'); first = false) {
                const uint32_t low = utf8::take(q, pend);
                const bool is_range = pend - q >= 2 && *q == '-' && q[1] != ']';
                const uint32_t high = is_range ? utf8::take(++q, pend) : low;
                matched = matched || (c >= low && c <= high);
            }
            if (q < pend && matched != neg) after = q + 1;
        } else if (p < pend) {
            const char* q = p;
            if (utf8::take(q, pend) == c && q - p == next - s && __builtin_memcmp(p, s, static_cast<size_t>(next - s)) == 0) after = q;
        }
        if (after) p = after, s = next;
        else if (star) p = star, (void)utf8::take(star_at, send), s = star_at;
        else return false;
    }
    while (p < pend && *p == '*') ++p;
    return p == pend;
}

bool append_quoted_word(ShBuf& out, size_t& olen, const char* s, size_t n) {
    bool need_q = (n == 0);
    for (size_t i = 0; i < n && !need_q; ++i) {
        const char c = s[i];
        if (c == ' ' || c == '\t' || c == '\'' || c == '"' || c == '\\' ||
            c == '|' || c == '<' || c == '>' || c == '&' || c == ';' ||
            c == '*' || c == '?' || c == '[' || c == '$') {
            need_q = true;
        }
    }
    if (!need_q) {
        if (!out.reserve(olen + n + 2)) return false;
        __builtin_memcpy(out.p + olen, s, n);
        olen += n;
        return true;
    }
    if (!out.reserve(olen + 2)) return false;
    out.p[olen++] = '\'';
    for (size_t i = 0; i < n; ++i) {
        if (s[i] == '\'') {
            if (!out.reserve(olen + 5)) return false;
            __builtin_memcpy(out.p + olen, "'\\''", 4);
            olen += 4;
        } else {
            if (!out.reserve(olen + 2)) return false;
            out.p[olen++] = s[i];
        }
    }
    if (!out.reserve(olen + 2)) return false;
    out.p[olen++] = '\'';
    return true;
}

bool expand_globs(abi::IoRing& ring, const char* src, ShBuf& out) {
    size_t olen = 0;
    if (!out.reserve(usr::cstr_len(src) + 1)) return false;
    size_t i = 0;
    while (src[i] != '\0') {
        while (src[i] == ' ' || src[i] == '\t') {
            if (!out.reserve(olen + 2)) return false;
            out.p[olen++] = src[i++];
        }
        if (src[i] == '\0') break;
        if (src[i] == '|' || src[i] == '<' || src[i] == '>' || src[i] == '&') {
            if (!out.reserve(olen + 2)) return false;
            out.p[olen++] = src[i++];
            continue;
        }
        const size_t wstart = i;
        bool sq = false, dq = false, has_glob = false;
        ShText unq;
        size_t ulen = 0;
        while (src[i] != '\0') {
            const char c = src[i];
            if (!sq && !dq && (c == ' ' || c == '\t' || c == '|' || c == '<' || c == '>' || c == '&')) break;
            if (c == '\\' && !sq && src[i + 1] != '\0') {
                if (!unq.reserve(ulen + 2)) return false;
                unq.p[ulen++] = src[i + 1];
                i += 2;
                continue;
            }
            if (c == '\'' && !dq) { sq = !sq; ++i; continue; }
            if (c == '"' && !sq) { dq = !dq; ++i; continue; }
            if (!sq && !dq && (c == '*' || c == '?' || c == '[')) has_glob = true;
            if (!unq.reserve(ulen + 2)) return false;
            unq.p[ulen++] = c;
            ++i;
        }
        const size_t wlen = i - wstart;
        if (!has_glob || ulen == 0) {
            if (!out.reserve(olen + wlen + 2)) return false;
            __builtin_memcpy(out.p + olen, src + wstart, wlen);
            olen += wlen;
            continue;
        }
        unq.p[ulen] = '\0';
        size_t slash = ~size_t{0};
        for (size_t k = 0; k < ulen; ++k) if (unq.p[k] == '/') slash = k;
        ShText dir;
        const char* pat = unq.p;
        size_t plen = ulen;
        const char* pfx = "";
        size_t pfx_len = 0;
        if (slash != ~size_t{0}) {
            if (slash == 0) {
                if (!dir.assign("/", 1)) return false;
            } else {
                if (!dir.assign(unq.p, slash)) return false;
            }
            pfx = unq.p;
            pfx_len = slash + 1;
            pat = unq.p + slash + 1;
            plen = ulen - slash - 1;
        } else {
            if (!dir.assign(".", 1)) return false;
        }
        usr::Vec<char> listing;
        usr::Vec<size_t> moff, mlen;
        if (plen > 0 && usr::read_all(ring, dir.p, listing) && !listing.empty()) {
            const char* lp = listing.data();
            const size_t lsz = listing.size();
            for (size_t p = 0; p < lsz;) {
                while (p < lsz && lp[p] == '\0') ++p;
                if (p >= lsz) break;
                const size_t st = p;
                while (p < lsz && lp[p] != '\0') ++p;
                size_t el = p - st;
                if (el > 0 && lp[st + el - 1] == '/') --el;
                if (el == 0) continue;
                if (lp[st] == '.' && pat[0] != '.') continue;
                if (glob_match(pat, plen, lp + st, el)) {
                    (void)moff.push(st);
                    (void)mlen.push(el);
                }
            }
            // Insertion sort matches in byte order (POSIX).
            for (size_t a = 1; a < moff.size(); ++a) {
                const size_t ao = moff[a], al = mlen[a];
                size_t b = a;
                while (b > 0) {
                    const size_t bo = moff[b - 1], bl = mlen[b - 1];
                    const size_t mn = al < bl ? al : bl;
                    const int cmp = __builtin_memcmp(lp + bo, lp + ao, mn);
                    if (cmp < 0 || (cmp == 0 && bl <= al)) break;
                    moff[b] = bo;
                    mlen[b] = bl;
                    --b;
                }
                moff[b] = ao;
                mlen[b] = al;
            }
        }
        if (moff.empty()) {
            if (!out.reserve(olen + wlen + 2)) return false;
            __builtin_memcpy(out.p + olen, src + wstart, wlen);
            olen += wlen;
        } else {
            ShText full;
            for (size_t m = 0; m < moff.size(); ++m) {
                if (m > 0) {
                    if (!out.reserve(olen + 2)) return false;
                    out.p[olen++] = ' ';
                }
                if (!full.reserve(pfx_len + mlen[m] + 1)) return false;
                if (pfx_len) __builtin_memcpy(full.p, pfx, pfx_len);
                __builtin_memcpy(full.p + pfx_len, listing.data() + moff[m], mlen[m]);
                full.p[pfx_len + mlen[m]] = '\0';
                if (!append_quoted_word(out, olen, full.p, pfx_len + mlen[m])) return false;
            }
        }
    }
    if (!out.reserve(olen + 1)) return false;
    out.p[olen] = '\0';
    return true;
}

void run_cmd_chain(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
                   uint32_t shm_id, char* shm_buf, const char* cmdline) {
    static int g_cmd_depth = 0;
    constexpr int kMaxCmdDepth = 64;
    if (g_cmd_depth >= kMaxCmdDepth) {
        g_last_status = 1;
        return;
    }
    struct DepthGuard {
        DepthGuard() { ++g_cmd_depth; }
        ~DepthGuard() { --g_cmd_depth; }
    } depth_guard;

    auto find_kw = [](const char* s, const char* kw) -> const char* {
        const size_t kl = usr::cstr_len(kw);
        for (size_t i = 0; s[i] != '\0'; ++i) {
            size_t j = 0;
            while (j < kl && s[i + j] == kw[j]) ++j;
            if (j == kl) return s + i;
        }
        return nullptr;
    };

    // Trim leading whitespace.
    while (*cmdline == ' ' || *cmdline == '\t') ++cmdline;
    if (*cmdline == '\0' || *cmdline == '#') return;

    // Shell function definition: <name>() { <body> }
    {
        size_t fn_len = 0;
        while (((cmdline[fn_len] >= 'A' && cmdline[fn_len] <= 'Z') ||
                (cmdline[fn_len] >= 'a' && cmdline[fn_len] <= 'z') ||
                (cmdline[fn_len] >= '0' && cmdline[fn_len] <= '9') ||
                cmdline[fn_len] == '_') && fn_len < 31) {
            ++fn_len;
        }
        if (fn_len > 0 && cmdline[fn_len] == '(' && cmdline[fn_len + 1] == ')') {
            const char* p = cmdline + fn_len + 2;
            while (*p == ' ' || *p == '\t') ++p;
            if (*p == '{') {
                ++p;
                while (*p == ' ' || *p == '\t') ++p;
                const char* end = p;
                const char* close_brace = nullptr;
                while (*end != '\0') {
                    if (*end == '}') close_brace = end;
                    ++end;
                }
                if (close_brace && close_brace > p) {
                    char fname[32]{};
                    for (size_t k = 0; k < fn_len; ++k) fname[k] = cmdline[k];
                    fname[fn_len] = '\0';
                    char fbody[160]{};
                    size_t bl = static_cast<size_t>(close_brace - p);
                    while (bl > 0 && (p[bl - 1] == ' ' || p[bl - 1] == '\t' || p[bl - 1] == ';')) --bl;
                    if (bl >= sizeof(fbody)) bl = sizeof(fbody) - 1;
                    for (size_t k = 0; k < bl; ++k) fbody[k] = p[k];
                    fbody[bl] = '\0';
                    func_define(fname, fbody);
                    g_last_status = 0;
                    return;
                }
            }
        }
    }

    // Inline conditional: if <cond>; then <body1>[; else <body2>]; fi
    if (starts_with(cmdline, "if ")) {
        const char* p_then = find_kw(cmdline + 3, "; then ");
        const char* p_fi   = find_kw(cmdline + 3, "; fi");
        if (p_then && p_fi && p_then < p_fi) {
            char cond_buf[160]{};
            size_t cl = static_cast<size_t>(p_then - (cmdline + 3));
            if (cl >= sizeof(cond_buf)) cl = sizeof(cond_buf) - 1;
            for (size_t k = 0; k < cl; ++k) cond_buf[k] = cmdline[3 + k];
            cond_buf[cl] = '\0';
            run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, cond_buf);

            const char* body_start = p_then + 7;
            const char* p_else = find_kw(body_start, "; else ");
            char branch[160]{};
            const char* bsrc = nullptr;
            size_t blen = 0;
            if (g_last_status == 0) {
                bsrc = body_start;
                blen = static_cast<size_t>(((p_else && p_else < p_fi) ? p_else : p_fi) - body_start);
            } else if (p_else && p_else < p_fi) {
                bsrc = p_else + 7;
                blen = static_cast<size_t>(p_fi - bsrc);
            }
            if (bsrc && blen > 0) {
                if (blen >= sizeof(branch)) blen = sizeof(branch) - 1;
                for (size_t k = 0; k < blen; ++k) branch[k] = bsrc[k];
                branch[blen] = '\0';
                run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, branch);
            }
            return;
        }
    }

    // Inline loop: for <var> in <w1> <w2> ...; do <body>; done
    if (starts_with(cmdline, "for ")) {
        const char* p = cmdline + 4;
        while (*p == ' ' || *p == '\t') ++p;
        char var_name[32]{};
        size_t vl = 0;
        while (*p != '\0' && *p != ' ' && *p != '\t' && vl + 1 < sizeof(var_name)) var_name[vl++] = *p++;
        var_name[vl] = '\0';
        while (*p == ' ' || *p == '\t') ++p;
        const char* p_do   = find_kw(p, "; do ");
        const char* p_done = find_kw(p, "; done");
        if (vl > 0 && starts_with(p, "in ") && p_do && p_done && p_do < p_done) {
            const char* list_p = p + 3;
            char body_buf[160]{};
            size_t bl = static_cast<size_t>(p_done - (p_do + 5));
            if (bl >= sizeof(body_buf)) bl = sizeof(body_buf) - 1;
            for (size_t k = 0; k < bl; ++k) body_buf[k] = p_do[5 + k];
            body_buf[bl] = '\0';

            while (list_p < p_do) {
                while (list_p < p_do && (*list_p == ' ' || *list_p == '\t')) ++list_p;
                if (list_p >= p_do) break;
                const char* item = list_p;
                while (list_p < p_do && *list_p != ' ' && *list_p != '\t') ++list_p;
                if (!env_change(ring, var_name, vl, item, static_cast<size_t>(list_p - item))) { g_last_status = 1; return; }
                run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, body_buf);
            }
            return;
        }
    }

    // Inline case: case <word> in <pat>) <body> ;; ... esac
    if (starts_with(cmdline, "case ")) {
        const char* p_in   = find_kw(cmdline + 5, " in ");
        const char* p_esac = find_kw(cmdline + 5, " esac");
        if (p_in && p_esac && p_in < p_esac) {
            size_t wl = static_cast<size_t>(p_in - (cmdline + 5));
            while (wl > 0 && (cmdline[5 + wl - 1] == ' ' || cmdline[5 + wl - 1] == '\t')) --wl;
            ShText raw_w, word;
            if (!raw_w.assign(cmdline + 5, wl) || !expand_vars(ring, shm_id, shm_buf, raw_w.p, word)) { g_last_status = 1; return; }

            auto pat_match = [](const char* pat, const char* str) -> bool {
                if (pat[0] == '*' && pat[1] == '\0') return true;
                size_t pl = usr::cstr_len(pat);
                size_t sl = usr::cstr_len(str);
                if (pl > 0 && pat[pl - 1] == '*') {
                    if (sl < pl - 1) return false;
                    for (size_t k = 0; k < pl - 1; ++k) if (pat[k] != str[k]) return false;
                    return true;
                }
                if (pl > 0 && pat[0] == '*') {
                    if (sl < pl - 1) return false;
                    for (size_t k = 0; k < pl - 1; ++k) if (pat[1 + k] != str[sl - (pl - 1) + k]) return false;
                    return true;
                }
                return cmd_eq(pat, str);
            };

            const char* p = p_in + 4;
            while (p < p_esac) {
                while (p < p_esac && (*p == ' ' || *p == '\t' || *p == ';')) ++p;
                if (p >= p_esac) break;
                const char* rparen = p;
                while (rparen < p_esac && *rparen != ')') ++rparen;
                if (rparen >= p_esac) break;
                const char* body_start = rparen + 1;
                const char* semi2 = body_start;
                while (semi2 + 1 < p_esac && !(semi2[0] == ';' && semi2[1] == ';')) ++semi2;
                const char* body_end = (semi2 + 1 < p_esac && semi2[0] == ';' && semi2[1] == ';') ? semi2 : p_esac;

                // Test '|'-separated alternatives in [p, rparen).
                bool matched = false;
                const char* ap = p;
                while (ap < rparen && !matched) {
                    const char* bar = ap;
                    while (bar < rparen && *bar != '|') ++bar;
                    char alt[48]{};
                    size_t al = static_cast<size_t>(bar - ap);
                    while (al > 0 && (ap[al - 1] == ' ' || ap[al - 1] == '\t')) --al;
                    size_t lead = 0;
                    while (lead < al && (ap[lead] == ' ' || ap[lead] == '\t')) ++lead;
                    size_t cl = al - lead;
                    if (cl >= sizeof(alt)) cl = sizeof(alt) - 1;
                    for (size_t k = 0; k < cl; ++k) alt[k] = ap[lead + k];
                    alt[cl] = '\0';
                    if (pat_match(alt, word.p)) matched = true;
                    ap = (bar < rparen) ? (bar + 1) : rparen;
                }
                if (matched) {
                    char body_buf[160]{};
                    size_t bl = static_cast<size_t>(body_end - body_start);
                    if (bl >= sizeof(body_buf)) bl = sizeof(body_buf) - 1;
                    for (size_t k = 0; k < bl; ++k) body_buf[k] = body_start[k];
                    body_buf[bl] = '\0';
                    run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, body_buf);
                    return;
                }
                p = (body_end + 1 < p_esac && body_end[0] == ';' && body_end[1] == ';') ? (body_end + 2) : p_esac;
            }
            return;
        }
    }

    // Inline loop: while <cond>; do <body>; done
    if (starts_with(cmdline, "while ")) {
        const char* p_do   = find_kw(cmdline + 6, "; do ");
        const char* p_done = find_kw(cmdline + 6, "; done");
        if (p_do && p_done && p_do < p_done) {
            char cond_buf[160]{};
            size_t cl = static_cast<size_t>(p_do - (cmdline + 6));
            if (cl >= sizeof(cond_buf)) cl = sizeof(cond_buf) - 1;
            for (size_t k = 0; k < cl; ++k) cond_buf[k] = cmdline[6 + k];
            cond_buf[cl] = '\0';
            char body_buf[160]{};
            size_t bl = static_cast<size_t>(p_done - (p_do + 5));
            if (bl >= sizeof(body_buf)) bl = sizeof(body_buf) - 1;
            for (size_t k = 0; k < bl; ++k) body_buf[k] = p_do[5 + k];
            body_buf[bl] = '\0';
            for (int iter = 0; iter < 64; ++iter) {
                run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, cond_buf);
                if (g_last_status != 0) break;
                run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, body_buf);
            }
            return;
        }
    }

    size_t i = 0;
    int prev_op = 0; // 0 = start, 1 = ';', 2 = '&&', 3 = '||'
    ShText seg, expanded, globbed, plain;
    while (cmdline[i] != '\0') {
        while (cmdline[i] == ' ' || cmdline[i] == '\t') ++i;
        if (cmdline[i] == '\0' || cmdline[i] == '#') break;
        size_t sl = 0;
        int next_op = 0;
        bool sq = false, dq = false;
        int paren = 0;
        while (cmdline[i] != '\0') {
            const char quote = sq ? '\'' : dq ? '"' : '\0';
            if (cmdline[i] == '\\' && sh_quoted_escape(quote, cmdline[i + 1])) {
                if (!seg.reserve(sl + 3)) { g_last_status = 1; return; }
                seg.p[sl++] = cmdline[i];
                seg.p[sl++] = cmdline[i + 1];
                i += 2;
                continue;
            }
            if (cmdline[i] == '\'' && !dq) { sq = !sq; }
            else if (cmdline[i] == '"' && !sq) { dq = !dq; }
            else if (!sq && cmdline[i] == '(') { ++paren; }
            else if (!sq && cmdline[i] == ')' && paren > 0) { --paren; }
            if (!sq && !dq && paren == 0) {
                if (cmdline[i] == ';') { next_op = 1; ++i; break; }
                if (cmdline[i] == '&' && cmdline[i + 1] == '&') { next_op = 2; i += 2; break; }
                if (cmdline[i] == '|' && cmdline[i + 1] == '|') { next_op = 3; i += 2; break; }
                if (cmdline[i] == '&') { // stays with its command
                    if (!seg.reserve(sl + 2)) { g_last_status = 1; return; }
                    seg.p[sl++] = cmdline[i++];
                    next_op = 1;
                    break;
                }
            }
            if (!seg.reserve(sl + 2)) { g_last_status = 1; return; }
            seg.p[sl++] = cmdline[i];
            ++i;
        }
        while (sl > 0 && (seg.p[sl - 1] == ' ' || seg.p[sl - 1] == '\t')) --sl;
        if (!seg.reserve(sl + 1)) { g_last_status = 1; return; }
        seg.p[sl] = '\0';
        const bool should_run = (prev_op == 0 || prev_op == 1 ||
                                 (prev_op == 2 && g_last_status == 0) ||
                                 (prev_op == 3 && g_last_status != 0));
        if (should_run && sl > 0) {
            if (!expand_vars(ring, shm_id, shm_buf, seg.p, expanded, true) ||
                !expand_globs(ring, expanded.p, globbed) ||
                !plain.reserve(usr::cstr_len(globbed.p) + 1)) { g_last_status = 1; return; }
            const char* src = globbed.p;
            char* dst = plain.p;
            if (!sh_word(src, dst, false)) { g_last_status = 2; return; }
            *dst = '\0';
            run_cmd_single(ring, cons_fd, ticks_fd, shm_id, shm_buf, plain.p, globbed.p);
        }
        prev_op = next_op;
    }
}

void run_cmd(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
             uint32_t shm_id, char* shm_buf, const char* cmd) {
    static ShBuf pfx;
    if (pfx.reserve(usr::cstr_len(cmd) + 9)) {
        size_t pos = usr::append_str(pfx.p, 0, "[sh] $ ");
        pos = usr::append_str(pfx.p, pos, cmd);
        pos = usr::append_str(pfx.p, pos, "\n");
        pfx.p[pos] = '\0';
        sh_print(ring, cons_fd, shm_id, shm_buf, pfx.p);
    }
    record_history(cmd);
    run_cmd_chain(ring, cons_fd, ticks_fd, shm_id, shm_buf, cmd);
}

} // namespace sh_int

using namespace sh_int;

extern "C" [[gnu::section(".text.user_entry")]] void _start(uintptr_t task_id) {
    g_task_id = static_cast<uint32_t>(task_id);
    static abi::IoRing ring;
    usr::ring_init(ring);
    usr::init_heap(&ring);
    // A pipeline reader that exits early must not end the shell.
    usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSigAction, abi::kSigPipe, abi::kSigIgn, 0, 0, 0));
    // Probe inherited streams before opening any descriptors of our own.
    for (int32_t i = 0; i < 3; ++i)
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kFileStatus, static_cast<uint32_t>(i), 0, 0, 0, 0)) >= 0) g_std[i] = i;
    g_pipe_stdout = ring_call_retry(ring, usr::make_sqe(abi::OpCode::kIsatty, 1, 0, 0, 0, 0)) == 0;

    int32_t cons_fd = abi::kErrNoEnt;
    while (cons_fd < 0) cons_fd = usr::p9_open(ring, "/dev/cons", abi::kOpenRead | abi::kOpenWrite);
    const int32_t ticks_fd = usr::p9_open(ring, "/dev/ticks", abi::kOpenRead);

    const int32_t shm_id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 0, 0, 10));
    char* shm_buf = shm_id > 0 ? reinterpret_cast<char*>(usr::shm_map(ring, static_cast<uint32_t>(shm_id), 4096)) : nullptr;

    const int32_t tx_shm_id = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, 0, 0, 12));
    if (tx_shm_id > 0) {
        if (const uintptr_t tx_va = usr::shm_map(ring, static_cast<uint32_t>(tx_shm_id), 4096)) {
            g_tx_shm_id = static_cast<uint32_t>(tx_shm_id);
            g_tx_shm_buf = reinterpret_cast<char*>(tx_va);
        }
    }

    env_default(ring, "PATH", kDefaultPath);
    env_default(ring, "TMPDIR", "/tmp");

    // Check /proc/args for CLI modes: "sh -c <cmd>", "sh --pty <slave>", or "sh <script>".
    ShText cli_args;
    if (cli_args.reserve(256)) cli_args.p[0] = '\0';
    {
        const int32_t afd = usr::p9_open(ring, "/proc/args", abi::kOpenRead);
        if (afd >= 0) {
            size_t total = 0;
            for (;;) {
                abi::Sqe rsq = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(afd), 0, 4095, 0, 15);
                rsq.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
                rsq.aux[0] = static_cast<uint32_t>(shm_id);
                rsq.offset = 0;
                rsq.aux[1] = static_cast<uint32_t>(total);
                const int32_t an = usr::ring_call(ring, rsq);
                if (an <= 0) break;
                const size_t chunk = static_cast<size_t>(an);
                if (!cli_args.reserve(total + chunk + 1)) break;
                for (size_t k = 0; k < chunk; ++k) cli_args.p[total + k] = shm_buf[k];
                total += chunk;
                cli_args.p[total] = '\0';
            }
            usr::close(ring, afd);
        }
    }
    const char* argp = cli_args.p ? cli_args.p : "";
    while (*argp == ' ' || *argp == '\t') ++argp;
    // Skip argv[0] ("sh") if present.
    if (argp[0] == 's' && argp[1] == 'h' && (argp[2] == ' ' || argp[2] == '\t' || argp[2] == '\0')) {
        argp += 2;
        while (*argp == ' ' || *argp == '\t') ++argp;
    }

    if (starts_with(argp, "-c ") && argp[3] != '\0') {
        if (g_std[1] >= 0 && !g_pipe_stdout) {
            usr::close(ring, cons_fd);
            cons_fd = g_std[1];
        }
        run_cmd_chain(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, argp + 3);
        usr::queue_close(ring, ticks_fd, 60);
        usr::queue_close(ring, cons_fd, 61);
        usr::queue_exit(ring, static_cast<uint32_t>(g_last_status));
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }
    if (starts_with(argp, "--pty ") && argp[6] != '\0') {
        g_interactive = true;
        const int32_t pfd = open_retry(ring, argp + 6, abi::kOpenRead | abi::kOpenWrite);
        if (pfd >= 0) {
            usr::close(ring, cons_fd);
            cons_fd = g_tty_fd = g_std[0] = g_std[1] = g_std[2] = pfd;
            g_pipe_stdout = false;
        }
        char pty_ctl[48]{};
        size_t pcl = usr::cstr_len(argp + 6);
        if (pcl > 5 && cmd_eq(argp + 6 + pcl - 5, "slave") && pcl < sizeof(pty_ctl)) {
            for (size_t k = 0; k < pcl - 5; ++k) pty_ctl[k] = argp[6 + k];
            size_t cp = usr::append_str(pty_ctl, pcl - 5, "ctl");
            pty_ctl[cp] = '\0';
        }
        g_ctl_path = pty_ctl[0] ? pty_ctl : "";
        sh_print(ring, cons_fd, static_cast<uint32_t>(shm_id), shm_buf,
                 "krnl sh (type 'help' or 'exit')\n");
        ShText rx;
        for (;;) {
            print_jobs(ring, cons_fd, static_cast<uint32_t>(shm_id), shm_buf, true);
            const size_t rn = read_interactive_line(ring, cons_fd, pty_ctl,
                                                    static_cast<uint32_t>(shm_id), shm_buf, "$ ", rx);
            const char* rx_cmd = rn ? rx.p : "";
            if (g_input_eof || cmd_eq(rx_cmd, "exit") || cmd_eq(rx_cmd, "quit")) break;
            if (rn > 0) {
                record_history(rx_cmd);
                run_cmd_chain(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, rx_cmd);
            }
        }
        usr::queue_close(ring, ticks_fd, 60);
        usr::queue_close(ring, cons_fd, 61);
        usr::queue_exit(ring, 0);
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }
    if (argp[0] == '/') {
        usr::Vec<char> spath;
        size_t sl = 0;
        while (argp[sl] != '\0' && argp[sl] != ' ' && argp[sl] != '\t') ++sl;
        const bool named = spath.append(argp, sl) && spath.push('\0');
        const char* ap = argp + sl;
        g_pos_argc = 0;
        while (*ap != '\0' && g_pos_argc < 9) {
            while (*ap == ' ' || *ap == '\t') ++ap;
            if (*ap == '\0') break;
            size_t al = 0;
            while (*ap != '\0' && *ap != ' ' && *ap != '\t' && al + 1 < sizeof(g_pos_args[0])) {
                g_pos_args[g_pos_argc][al++] = *ap++;
            }
            g_pos_args[g_pos_argc][al] = '\0';
            ++g_pos_argc;
        }
        run_script_file(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, named ? spath.data() : "");
        usr::queue_close(ring, ticks_fd, 60);
        usr::queue_close(ring, cons_fd, 61);
        usr::queue_exit(ring, static_cast<uint32_t>(g_last_status));
        abi::sys_ring_enter(&ring, 0);
        for (;;) {}
    }

#ifdef KRNL_INTERACTIVE
    g_interactive = true;
    sh_print(ring, cons_fd, static_cast<uint32_t>(shm_id), shm_buf,
             "\n[sh] krnl planB interactive shell (type 'help', or 'exit' to shutdown)\n");
    ShText rx;
    for (;;) {
        print_jobs(ring, cons_fd, static_cast<uint32_t>(shm_id), shm_buf, true);
        const size_t rn = read_interactive_line(ring, cons_fd, "/dev/consctl",
                                                static_cast<uint32_t>(shm_id), shm_buf, "krnl$ ", rx);
        const char* rx_cmd = rn ? rx.p : "";
        if (cmd_eq(rx_cmd, "exit") || cmd_eq(rx_cmd, "quit")) {
            sh_print(ring, cons_fd, static_cast<uint32_t>(shm_id), shm_buf, "[sh] exit 0\n");
            break;
        }
        if (rn > 0) {
            run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, rx_cmd);
        }
    }
#else
    // Execute built-in Plan 9 shell session commands.
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ls");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "mounts");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/bus");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/pci");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/isa");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/dt");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /etc/motd");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /proc/version");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo hello from planB tmpfs! > /tmp/note");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /tmp/note");
    for (int tries = 0; tries < 600; ++tries) {
        const int32_t mfd = usr::p9_open(ring, "/dev/net/mac", abi::kOpenRead);
        if (mfd >= 0) { usr::close(ring, mfd); break; }
        (void)ring_call_retry(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10, 15));
    }
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/net/mac");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/net/dhcp");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/net/arp");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ping 10.0.2.2");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/net/dns");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/net/ip");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/net/route");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "nettest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/net/interfaces");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ps");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "bind /my/note /tmp/note");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "heaptest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "faulttest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "pipetest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "polltest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo persistent-disk-ok > /persist");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /persist");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo line1 > /var/tmp/log");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo +line2 >> /var/tmp/log");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "mv /var/tmp/log /var/tmp/log2");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /var/tmp/log2");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "vfstest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "exectest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "mkdir /var/tmp/bin");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cp /boot/hello /var/tmp/bin/hello");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "exec /var/tmp/bin/hello");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cp /boot/wc /var/tmp/bin/wc");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /etc/motd | /var/tmp/bin/wc");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "smptest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "smpschedtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "vmtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "exec /boot/vmtest");
#if defined(__i860__)
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "exec /bin/fptest");
#endif
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "vmstress");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "threadtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "mounttest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "syslogtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "rtctest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "forktest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cowtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "sigtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "scripttest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "svcdtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "nctest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "mmaptest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "socktest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "pietest");
    {
        // root= mounts the disk at /
        const char* dl_cmd = "exec /bin/dltest";
        int32_t dlfd = open_retry(ring, dl_cmd + 5, abi::kOpenRead);
        if (dlfd < 0) {
            dl_cmd = "exec /bin/dltest";
            dlfd = open_retry(ring, dl_cmd + 5, abi::kOpenRead);
        }
        if (dlfd >= 0) {
            usr::close(ring, dlfd);
            run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, dl_cmd);
            run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, dl_cmd);
        } else {
            sh_print(ring, cons_fd, static_cast<uint32_t>(shm_id), shm_buf, "[sh] dltest SKIP\n");
        }
    }
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "demandtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "schedtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "smttest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "tasktest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "filetest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "pthreadtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "debugtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "waittest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "nstest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "net2test");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cxxtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ext2test");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "sync");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf,
            "dbg -c 'b main' -c c -c bt -c 's 3' -c 'd main' -c c /bin/env");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "libctest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "pcitest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "hidtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "fbtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ipctest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo last-line-ok | tail -n 1");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "captest");

    // Exercise cons-srv RX line ring buffer (/dev/consctl inject -> /dev/cons read -> sh parser).
    const int32_t ctl_fd = open_retry(ring, "/dev/consctl", abi::kOpenWrite);
    if (ctl_fd >= 0) {
        static constexpr char kInj[] = "inject stat /etc\n";
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kWrite, static_cast<uint32_t>(ctl_fd),
                                           reinterpret_cast<uintptr_t>(kInj), sizeof(kInj) - 1, 0, 83));
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kClose, static_cast<uint32_t>(ctl_fd), 0, 0, 0, 84));
        shm_buf[2560] = '\0';
        abi::Sqe crd = usr::make_sqe(abi::OpCode::kRead, static_cast<uint32_t>(cons_fd), 0, 64, 0, 85);
        crd.flags = abi::kSqeFlagShm | abi::kSqeFlagWaitReply;
        crd.aux[0] = static_cast<uint32_t>(shm_id);
        crd.offset = 2560;
        const int32_t received = usr::ring_call(ring, crd);
        char rx_cmd[64];
        size_t rn = 0;
        while (static_cast<int32_t>(rn) < received && rn + 1 < sizeof(rx_cmd) &&
               shm_buf[2560 + rn] != '\0' && shm_buf[2560 + rn] != '\n') {
            rx_cmd[rn] = shm_buf[2560 + rn];
            ++rn;
        }
        rx_cmd[rn] = '\0';
        if (rn > 0) {
            run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, rx_cmd);
        }
    }
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "reaptest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo multi-proc-pipe! | upper");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo pipe-to-file | upper > /var/tmp/pipeout");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /var/tmp/pipeout");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "hello &");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "wait");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "test a = b & wait"); // arguments, exit code
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "timeout 9 env"); // other programs use the search path
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "restarttest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "watchdogtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /dev/time");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "sleep 20");
    static constexpr const char* kOwnFiles[] = {"/status", "/fds"};
    for (const char* file : kOwnFiles) {
        char own[40]{};
        usr::append_str(own, usr::append_uint(own, usr::append_str(own, 0, "cat /proc/"), g_task_id), file);
        run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, own);
    }
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /proc/perf");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /proc/cpuidle");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat /proc/top");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "audit");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "svc");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "svctest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ttytest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "export USER=krnl");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "env");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo hello-grep-ok | grep grep");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo first-line | head -n 1");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "echo krnl | hexdump -C");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "httptest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "rshtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ls /proc");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ls /dev");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cd /nonexistent");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cd /persist");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cd /");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "pwd");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ls");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "free");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "shmtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cat persist");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "cd ..");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "pwd");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "free");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "shmtest");
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "ticks");
    // The disk holds files written after the first sync; the host checks it with e2fsck.
    run_cmd(ring, cons_fd, ticks_fd, static_cast<uint32_t>(shm_id), shm_buf, "sync");
    sh_print(ring, cons_fd, static_cast<uint32_t>(shm_id), shm_buf, "[sh] exit 0\n");
#endif

    usr::queue_close(ring, ticks_fd, 60);
    usr::queue_close(ring, cons_fd, 61);
    usr::queue_exit(ring, 0);
    abi::sys_ring_enter(&ring, 0);
    for (;;) {}
}
