// Interactive shell and comprehensive kernel/server selftest runner
// Copyright (C) 2026-2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "common/pci_client.h"
#include "../../include/abi/pci.h"
#include "../common/env_text.h"
#include "../common/file_position.h"
#include "../common/read_all.h"
#include "../common/ring_client.h"
#include "abi/endian.h"
#include "abi/input.h"
#include "abi/utf8.h"
#include "usr/usr.h"


#pragma once

namespace sh_int {


constexpr int kYieldRetries = 64; // quick retries, then one every 10 ms
constexpr int kMaxRingRetries = kYieldRetries + 200;
struct ShFunc {
    bool used;
    char name[32];
    char body[160];
};

// Heap buffer for command text and argv, grown at runtime instead of a fixed cap. Trivially
// destructible so function statics can keep and reuse it; locals use ShText.
struct ShBuf {
    char* p = nullptr;
    size_t cap = 0;

    bool reserve(size_t want) {
        if (want <= cap) return true;
        size_t next = cap ? cap : 256;
        while (next < want) next = next * 2 > next ? next * 2 : want;
        char* grown = static_cast<char*>(usr::malloc(next));
        if (!grown) return false;
        for (size_t i = 0; i < cap; ++i) grown[i] = p[i];
        usr::free(p);
        p = grown;
        cap = next;
        return true;
    }
    bool assign(const char* s, size_t len) {
        if (!reserve(len + 1)) return false;
        for (size_t i = 0; i < len; ++i) p[i] = s[i];
        p[len] = '\0';
        return true;
    }
    void release() {
        usr::free(p);
        p = nullptr;
        cap = 0;
    }
};

// A local ShBuf, freed at the end of its scope.
struct ShText : ShBuf {
    ShText() = default;
    ShText(const ShText&) = delete;
    ShText& operator=(const ShText&) = delete;
    ~ShText() { release(); }
};

struct Job {
    int32_t pid = 0; // of the last program of the pipeline, 0 for a free number
    int32_t code = -1; // once it has ended
    ShBuf cmd{};
};

// Shell words decoded back to back as NUL-terminated strings: text is the packed argv block.
bool sh_space(char c);
bool sh_copy(char* dst, size_t cap, const char* src);
bool sh_word(const char*& src, char*& dst, bool split);
const char* sh_find_operator(const char* p, const char* operators);

struct ShWords {
    ShBuf text{};
    ShBuf slots{}; // char* per word, into text
    char** words = nullptr;
    size_t bytes = 0;
    size_t count = 0;

    bool parse(const char* input) {
        count = bytes = 0;
        if (!text.assign(input, usr::cstr_len(input))) return false;
        words = reinterpret_cast<char**>(slots.p);
        const char* src = text.p;
        char* dst = text.p;
        while (*src != '\0') {
            while (sh_space(*src)) ++src;
            if (*src == '\0') break;
            if (!slots.reserve((count + 1) * sizeof(char*))) return false;
            words = reinterpret_cast<char**>(slots.p);
            words[count++] = dst;
            if (!sh_word(src, dst, true)) return false;
            if (*src != '\0') ++src;
            *dst++ = '\0';
        }
        bytes = static_cast<size_t>(dst - text.p);
        return true;
    }
    void release() {
        text.release();
        slots.release();
        words = nullptr;
        bytes = count = 0;
    }
};

struct ShWordsLocal : ShWords {
    ShWordsLocal() = default;
    ShWordsLocal(const ShWordsLocal&) = delete;
    ShWordsLocal& operator=(const ShWordsLocal&) = delete;
    ~ShWordsLocal() { release(); }
};

struct ThreadTestState {
    usr::Mutex lock;
    volatile uint32_t go{0};
    volatile uint32_t counter{0};
    volatile uint32_t done{0};
    volatile uint32_t exited[2]{};
};

using ShEnv = usr::Vec<char>; // as in common/env_text.h
#if defined(__i386__)
#define SH_ARCH "x86"
#elif defined(__x86_64__)
#define SH_ARCH "x86_64"
#elif defined(__riscv)
#define SH_ARCH "riscv64"
#elif defined(__aarch64__)
#define SH_ARCH "aarch64"
#elif defined(__arm__)
#define SH_ARCH "arm"
#elif defined(__powerpc64__)
#if defined(__LITTLE_ENDIAN__)
#define SH_ARCH "ppc64le"
#else
#define SH_ARCH "ppc64"
#endif
#elif defined(__powerpc__)
#define SH_ARCH "ppc"
#elif defined(__mips64)
#define SH_ARCH "mips64"
#elif defined(__mips__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define SH_ARCH "mipsel"
#elif defined(__mips__)
#define SH_ARCH "mips"
#elif defined(__sparc__)
#define SH_ARCH "sparc64"
#elif defined(__ia64__)
#define SH_ARCH "ia64"
#elif defined(__alpha__)
#define SH_ARCH "alpha"
#elif defined(__hppa__) && defined(__LP64__)
#define SH_ARCH "hppa64"
#elif defined(__hppa__)
#define SH_ARCH "hppa"
#elif defined(__bfin__)
#define SH_ARCH "bfin"
#elif defined(__m68k__)
#define SH_ARCH "m68k"
#elif defined(__i860__)
#define SH_ARCH "i860"
#endif
constexpr char kDefaultPath[] = "/bin:/ext2/bin:/boot:/nfs/" SH_ARCH "/bin:/nfs/bin";
#undef SH_ARCH

// Shared window program images are read through, kept for the shell's lifetime.
struct LoadWindow {
    uint32_t id = 0, bytes = 0, off = 0;
    const char* va = nullptr;
};

struct ShRedirection {
    char in[65]{}, out[65]{};
    bool append = false;

    bool parse(char* command) {
        const char* first = sh_find_operator(command, "<>");
        const char* op = first;
        while (op) {
            const bool reading = *op == '<';
            char* path = reading ? in : out;
            if (*path != '\0') return false;
            ++op;
            if (!reading && *op == '>') { append = true; ++op; }
            const char* next = sh_find_operator(op, "<>");
            const size_t len = next ? static_cast<size_t>(next - op) : usr::cstr_len(op);
            char operand[192];
            if (len >= sizeof(operand)) return false;
            for (size_t i = 0; i < len; ++i) operand[i] = op[i];
            operand[len] = '\0';
            ShWordsLocal words;
            if (!words.parse(operand) || words.count != 1 || !sh_copy(path, sizeof(in), words.words[0]) || *path == '\0') return false;
            op = next;
        }
        if (first) {
            size_t len = static_cast<size_t>(first - command);
            while (len > 0 && sh_space(command[len - 1])) --len;
            command[len] = '\0';
        }
        return *command != '\0';
    }
};

extern uint32_t g_task_id;
extern size_t g_tx_off;
extern uint32_t g_tx_shm_id;
extern char* g_tx_shm_buf;
extern bool g_interactive;
extern bool g_pipe_stdout;
extern ShFunc g_funcs[8];
extern char g_pos_args[9][48];
extern size_t g_pos_argc;
extern usr::Vec<Job> g_jobs;
extern usr::Vec<int32_t> g_job_parts;
extern int32_t g_tty_fd;
extern bool g_input_eof;
extern int32_t g_std[3];
extern int32_t g_last_status;
extern ShBuf g_history[16];
extern size_t g_hist_count;
extern char g_typeahead[32];
extern int32_t g_typeahead_len;
extern int32_t g_typeahead_fd;
extern const char* g_ctl_path;

bool cmd_eq(const char* a, const char* b);
bool starts_with(const char* s, const char* pfx);
int32_t ring_call_retry(abi::IoRing& ring, const abi::Sqe& sq, int max_tries = kMaxRingRetries);
int32_t open_retry(abi::IoRing& ring, const char* path, uint32_t flags, int max_tries = kMaxRingRetries);
int32_t read_retry(abi::IoRing& ring, int32_t fd, void* buf, size_t len, int max_tries = kMaxRingRetries);
int32_t unlink_retry(abi::IoRing& ring, const char* path, int max_tries = kMaxRingRetries);
int32_t wait_retry(abi::IoRing& ring, int32_t tid, int max_tries = kMaxRingRetries);
bool sh_space(char c);
bool sh_copy(char* dst, size_t cap, const char* src);
bool sh_quoted_escape(char quote, char next);
bool sh_word(const char*& src, char*& dst, bool split);
size_t job_add(int32_t pid, const char* cmd);
void jobs_poll(abi::IoRing& ring);
int32_t job_wait(abi::IoRing& ring, Job& j);
Job* job_number(const char* arg);
const char* sh_find_operator(const char* p, const char* operators);
void func_define(const char* name, const char* body);
const ShFunc* func_find(const char* name);
extern "C" void thread_test_worker(uintptr_t arg);
uint32_t parse_u32(const char* s);
void run_mounttest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
bool str_contains(const char* hay, const char* needle);
void run_rshtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_syslogtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_rtctest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_constest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_forktest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
uint32_t read_cow_faults(abi::IoRing& ring);
void run_cowtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_sigtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void sh_print(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* s);
int32_t list_path(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* path);
bool cat_path(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* path);
int32_t write_text(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, int32_t fd,
                   const char* text, uint32_t offset, bool wait_reply);
int32_t write_service_command(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                              const char* path, const char* command);
void write_path(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const char* path, const char* text,
                bool append = false);
void record_history(const char* cmd);
size_t read_console_line(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, char* val,
                         size_t cap);
bool sh_command_separator(char c);
bool sh_completion_separator(char c);
size_t read_interactive_line(abi::IoRing& ring, int32_t cons_fd, const char* ctl_path,
                                               uint32_t shm_id, char* shm_buf, const char* prompt,
                                               ShBuf& line);
void sh_set_fg_pid(abi::IoRing& ring, int32_t pid);
void sh_return_typeahead(abi::IoRing& ring, int32_t cons_fd);
[[gnu::noinline]] int32_t exec_file_elf(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                        const char* path, const char* args,
                                        char* out_buf, size_t out_cap, const char* input = nullptr);

void env_load(abi::IoRing& ring, ShEnv& env);
const char* sh_search_path(abi::IoRing& ring, ShEnv& env);
bool env_store(abi::IoRing& ring, const char* env, size_t len);
bool sh_name_char(char c, bool first);
size_t sh_name_len(const char* s);
bool env_change(abi::IoRing& ring, const char* name, size_t name_len, const char* value, size_t value_len);
void env_default(abi::IoRing& ring, const char* name, const char* value);
void eval_cmd_capture(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                        const char* subcmd, char* out, size_t out_cap);
bool expand_vars(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                   const char* src, ShBuf& dst, bool keep_quotes = false);
void run_script_file(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
                                       uint32_t shm_id, char* shm_buf, const char* path);
void run_scripttest(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
                                      uint32_t shm_id, char* shm_buf);
void run_svcdtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_nctest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_mmaptest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_socktest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_pietest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_demandtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_schedtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_nstest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_net2test(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_vmstress(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_libctest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_smttest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
int32_t spawn_plain_and_super(abi::IoRing& ring, const char* mod, uint32_t len, const char* args, size_t args_len);
void run_tasktest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_filetest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_pthreadtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_debugtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_waittest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void run_cxxtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
LoadWindow load_window(abi::IoRing& ring, uint32_t shm_id, const char* shm_buf);
uint32_t sh_program_caps(const char* path);
int32_t spawn_file_elf_bg(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                            const char* path, const char* args,
                                            int32_t infile = -1, int32_t outfile = -1, size_t argv_bytes = 0,
                                            int32_t errfile = -1);
int32_t exec_file_elf(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                        const char* path, const char* args,
                                        char* out_buf, size_t out_cap, const char* input);
void run_ext2test(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
uint64_t read_time_us(abi::IoRing& ring);
void run_ipctest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
int32_t open_device_when_ready(abi::IoRing& ring, const char* path, uint32_t flags);
void run_fbtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
void print_hid_events(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* path);
void run_hidtest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
bool file_has(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const char* path, const char* text);
bool write_ctl(abi::IoRing& ring, const char* ctl, const char* cmd);
bool release_spare(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const char* status, const char* driver,
                   const char* ctl, const char* cmd);
void run_pcitest(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf);
int32_t sh_open_retry(abi::IoRing& ring, const char* path, uint32_t flags);
int32_t sh_stat_path(abi::IoRing& ring, const char* path, abi::StatInfo& info);
bool sh_copy_file(abi::IoRing& ring, uint32_t shm_id, char* shm_buf,
                                    const char* raw, uint32_t& copied);
bool sh_exec_path(abi::IoRing& ring, const char* name, ShBuf& path);
int32_t sh_open_output(abi::IoRing& ring, const ShRedirection& redir);
void sh_redirect_error(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf,
                       const char* path, int32_t error, bool input = false);
int32_t sh_echo(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* raw);
bool sh_copy_output(abi::IoRing& ring, int32_t from, int32_t cons_fd,
                    char (&buf)[usr::SharedPage::kBytes], size_t* console_tail, usr::SharedPage& page);
int32_t sh_spawn_module(abi::IoRing& ring, const char* name, const char* args, uint32_t mode,
                        int32_t infile, int32_t outfile, int32_t errfile = -1);
int32_t sh_launch(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const ShWords& words,
                  int32_t infile, int32_t outfile, bool pipeline, int32_t errfile = -1);
bool sh_pipeline_source(abi::IoRing& ring, uint32_t shm_id, char* shm_buf, const ShWords& words,
                        char (&source)[241], size_t& source_len);
int32_t sh_run_pipeline(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf,
                        const char* raw, bool pipeline, bool* missing = nullptr, bool background = false);
void print_job_end(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, const char* what, int32_t pid, int32_t code);
void print_jobs(abi::IoRing& ring, int32_t cons_fd, uint32_t shm_id, char* shm_buf, bool ended_only);
void run_cmd_single(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
                                      uint32_t shm_id, char* shm_buf, const char* cmd, const char* quoted = nullptr);
void run_cmd_chain(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
                   uint32_t shm_id, char* shm_buf, const char* cmdline);
void run_cmd(abi::IoRing& ring, int32_t cons_fd, int32_t ticks_fd,
             uint32_t shm_id, char* shm_buf, const char* cmd);


inline int32_t std_or(int32_t fd, int i) { return fd >= 0 ? fd : g_std[i]; }

} // namespace sh_int
