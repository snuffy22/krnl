// Keep the native terminal ABI separate from the host C++ headers.
#include "abi/ring.h"
#include "libc/termios.h"
#include "libc/signal.h"
#include "libc/poll.h"
#include "libc/unistd.h"
#include "libc/sys/ioctl.h"
#include "libc/fcntl.h"

static volatile sig_atomic_t interrupted;
static void stop(int) { interrupted = 1; }

extern "C" int keyboard(int enable) {
    static termios saved;
    if (!enable)
        return tcsetattr(0, TCSANOW, &saved);
    if (tcgetattr(0, &saved))
        return -1;
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    signal(SIGHUP, stop);
    signal(SIGQUIT, stop);
    termios raw = saved;
    raw.c_lflag &= ~(ICANON | ECHO | ISIG);
    raw.c_cc[VMIN] = 1;
    return tcsetattr(0, TCSANOW, &raw);
}
extern "C" int read_key(int timeout) {
    pollfd fd{0, POLLIN, 0};
    int result = poll(&fd, 1, timeout);
    if (interrupted || result < 0 || (fd.revents & (POLLHUP | POLLNVAL)))
        return -1;
    if (!result)
        return 0;
    unsigned char key;
    return read(0, &key, 1) == 1 ? key : -1;
}
extern "C" int screen_size(int *cols, int *rows) {
    winsize size{};
    if (ioctl(1, TIOCGWINSZ, &size) < 0)
        return -1;
    *cols = size.ws_col;
    *rows = size.ws_row;
    return 0;
}
extern "C" long read_snapshot(const char *path, void *data, size_t capacity) {
    return readfile(AT_FDCWD, path, data, capacity, 0);
}
extern "C" bool disk_space(const char *file, int64_t *total, int64_t *free) {
    abi::FsSpace info{};
    if (read_snapshot(file, &info, sizeof info) != sizeof info || !info.blocks || !info.block_size ||
        info.free_blocks > info.blocks || info.blocks > INT64_MAX / info.block_size)
        return false;
    *total = info.blocks * info.block_size;
    *free = info.free_blocks * info.block_size;
    return true;
}

#include "power/cpu/perf.h"

extern "C" bool cpu_counters(unsigned cpu, uint64_t *actual, uint64_t *base, uint64_t *tsc) {
    static abi::IoRing ring;
    static const power::CpuPerf perf((usr::ring_init(ring), ring));
    return perf.counters(cpu, *actual, *base) && perf.ticks(cpu, *tsc);
}
