#include "btop_shared.hpp"
#include "btop_config.hpp"
#include "btop_tools.hpp"
#include "btop_draw.hpp"
#include "btop_theme.hpp"
#include <algorithm>
#include <charconv>
#include <ctime>
#include "telemetry.hpp"

extern "C" bool disk_space(const char *, int64_t *, int64_t *);

extern "C" long read_snapshot(const char *, void *, size_t);
extern "C" int screen_size(int *, int *);
extern "C" int read_key(int);
extern "C" int keyboard(int enable);

static uint64_t uptime, memory;
uint64_t Mem::get_totalMem() { return memory; }
double Tools::system_uptime() { return uptime / 1e6; }
static bool interactive;
static void restore() {
    if (interactive) {
        keyboard(0);
        printf("\033[0m\033[?25h\033[?1049l");
        fflush(stdout);
        interactive = false;
    }
}
void clean_quit(int sig) {
    restore();
    exit(sig);
}

static string snapshot(const char *path) {
    string buffer(4096, 0);
    for (;;) {
        auto n = read_snapshot(path, buffer.data(), buffer.size());
        if (n < 0)
            return {};
        if (size_t(n) < buffer.size()) {
            buffer.resize(n);
            return buffer;
        }
        buffer.resize(buffer.size() * 2);
    }
}

static void record(deque<long long> &values, long long value) {
    values.push_back(value);
    while (values.size() > size_t(std::max(80, Term::width.load()) * 2))
        values.pop_front();
}

struct Times {
    unsigned long long busy = 0, idle = 0;
    int update(unsigned long long b, unsigned long long i) {
        auto elapsed = b + i - busy - idle;
        int percent = elapsed && b >= busy && i >= idle ? 100 * (b - busy) / elapsed : 0;
        busy = b;
        idle = i;
        return percent;
    }
};

struct Network {
    std::unordered_map<string, Net::net_info> devices;
    vector<string> names;
    void cycle(int direction) {
        if (names.empty())
            return;
        int i = std::find(names.begin(), names.end(), Net::selected_iface) - names.begin();
        int count = names.size();
        Net::selected_iface = names[(i + direction + count) % count];
    }
    void refresh(uint64_t elapsed) {
        auto data = snapshot("/dev/net/interfaces");
        names.clear();
        string name;
        for (size_t start = 0; start < data.size();) {
            auto end = data.find('\n', start);
            if (end == string::npos)
                break;
            auto line = data.substr(start, end - start);
            start = end + 1;
            if (line.empty())
                continue;
            if (line[0] != ' ') {
                name = line.substr(0, line.find(' '));
                devices[name].ipv4.clear();
                devices[name].connected = line.contains(" up");
            } else if (line.starts_with("  inet ")) {
                devices[name].ipv4 = line.substr(7, line.find('/') - 7);
            } else if (line.starts_with("  rx ")) {
                unsigned long long rx, tx, packets;
                if (sscanf(line.c_str(), " rx %llu frames %llu bytes, tx %llu frames %llu bytes", &packets, &rx,
                           &packets, &tx) != 4)
                    continue;
                names.push_back(name);
                auto &net = devices[name];
                for (const string &direction : {"download"s, "upload"s}) {
                    auto &counter = net.stat[direction];
                    auto total = direction == "download" ? rx : tx;
                    auto &history = net.bandwidth[direction];
                    counter.speed = elapsed && !history.empty() && total >= counter.last
                                        ? (total - counter.last) * 1000000 / elapsed
                                        : 0;
                    counter.total = counter.last = total;
                    counter.top = std::max(counter.top, counter.speed);
                    record(history, counter.speed);

                }
            }
        }
        if (names.empty())
            Net::selected_iface.clear();
        else if (std::find(names.begin(), names.end(), Net::selected_iface) == names.end())
            Net::selected_iface = names.size() > 1 ? names[1] : names.front();
    }
};

static void disks(Mem::mem_info &mem) {
    mem.disks.clear();
    mem.disks_order.clear();
    auto mounts = snapshot("/proc/mounts");
    for (size_t start = 0; start < mounts.size();) {
        auto end = mounts.find('\n', start);
        if (end == string::npos)
            break;
        auto line = mounts.substr(start, end - start);
        start = end + 1;
        auto first = line.find(' ');
        if (first == string::npos)
            continue;
        auto path = line.substr(first + 1, line.find(' ', first + 1) - first - 1);
        if (path.empty() || path[0] != '/' || mem.disks.contains(path))
            continue;
        auto file = path == "/" ? "/.fsinfo"s : path + "/.fsinfo";
        Mem::disk_info disk;
        if (!disk_space(file.c_str(), &disk.total, &disk.free))
            continue;
        disk.name = path;
        disk.used = disk.total - disk.free;
        disk.used_percent = int(100.0 * disk.used / disk.total);
        disk.free_percent = 100 - disk.used_percent;
        mem.disks.emplace(path, std::move(disk));
        mem.disks_order.push_back(path);
    }
}

// Navi 23 exports the SMU table as zero-padded hexadecimal fields.
// Read once per refresh so clock, power and load come from the same transfer.
static bool gpu_sample(vector<Gpu::gpu_info> &devices) {
    char buffer[4096];
    auto n = read_snapshot("/dev/fb0/ctl", buffer, sizeof buffer);
    if (n <= 0)
        return false;
    std::string_view ctl(buffer, n);
    if (!ctl.contains(" drv=amd-navi23 "))
        return false;
    auto metric = [&](std::string_view key) -> int {
        auto pos = ctl.find(key);
        if (pos == ctl.npos)
            return -1;
        auto field = ctl.substr(pos + key.size(), 8);
        int value;
        auto end = field.data() + field.size();
        auto parsed = std::from_chars(field.data(), end, value, 16);
        return field.size() == 8 && parsed.ec == std::errc{} && parsed.ptr == end ? value : -1;
    };
    int busy = metric(" gfx_busy="), clock = metric(" gfx_mhz="), watts = metric(" socket_w=");
    int temp = metric(" edge_c="), mib = metric(" mem_mib="), hotspot = metric(" hotspot_c=");
    if (busy < 0 || busy > 100 || clock <= 0 || watts < 0 || temp < 0 || hotspot < 0 || mib <= 0)
        return false;
    // gpu-srv reports open VRAM buffer objects in decimal KiB. free_kib
    // only describes the visible heap and cannot be subtracted from mem_mib.
    constexpr std::string_view key = " bo_vram_kib=";
    long long kib = -1;
    if (auto pos = ctl.find(key); pos != ctl.npos) {
        auto start = ctl.data() + pos + key.size();
        auto end = ctl.data() + ctl.size();
        auto parsed = std::from_chars(start, end, kib);
        if (parsed.ec != std::errc{} || parsed.ptr == end || *parsed.ptr != ' ' || kib > mib * 1024LL)
            kib = -1;
    }
    if (devices.empty()) {
        devices.resize(1);
        Gpu::gpu_b_height_offsets.clear();
        Gpu::gpu_names = {"AMD Navi 23"};
        auto &caps = devices.front().supported_functions;
        caps.pwr_state = caps.pcie_txrx = caps.decoder_utilization = caps.encoder_utilization = false;
        caps.mem_utilization = false;
    }
    auto &gpu = devices.front();
    gpu.gpu_clock_speed = clock;
    gpu.mem_total = mib * 1048576LL;
    gpu.fan_rpm = metric(" fan_rpm=");
    gpu.video_pct = metric(" vcn_busy=");
    const int height = (kib >= 0 ? 5 : 3) + (gpu.fan_rpm >= 0 || gpu.video_pct >= 0);
    if (Gpu::gpu_b_height_offsets.empty() || Gpu::gpu_b_height_offsets.front() != height) {
        gpu.supported_functions.mem_used = kib >= 0;
        Gpu::gpu_b_height_offsets = {height};
        Runner::redraw = true;
    }
    auto &history = gpu.gpu_percent.at("gpu-vram-totals");
    if (kib >= 0) {
        gpu.mem_used = kib * 1024;
        record(history, (100 * gpu.mem_used + gpu.mem_total / 2) / gpu.mem_total);
    } else {
        history.clear();
    }
    gpu.mem_clock_speed = metric(" mem_mhz=");
    gpu.supported_functions.mem_clock = gpu.mem_clock_speed > 0;
    gpu.pwr_usage = watts * 1000LL;
    record(gpu.temp, temp);
    record(gpu.gpu_percent.at("gpu-totals"), busy);
    gpu.hotspot = hotspot;
    return true;
}

extern "C" bool cpu_counters(unsigned, uint64_t *, uint64_t *, uint64_t *);

struct CpuTelemetry {
    vector<uint64_t> core_ids;
    vector<telemetry::Counters> clocks;
    telemetry::Energy energy;

    void identify(unsigned count) {
        Cpu::cpuName = telemetry::model(snapshot("/dev/cpu/cpu0/info"));
        // Reading the driver list starts providers on demand. Do not wait for them.
        char first[64];
        read_snapshot("/dev/drivers", first, sizeof first);
        // intel-temp numbers zones in ascending die order. Sibling threads
        // share one sensor, and core IDs can repeat across dies.
        vector<unsigned> dies;
        core_ids.clear();
        for (unsigned i = 0; i < count; ++i) {
            auto topo = snapshot(("/dev/cpu/cpu" + std::to_string(i) + "/topology").c_str());
            auto die = telemetry::number(topo, " die="), core = telemetry::number(topo, " core=");
            if (die && core)
                dies.push_back(*die);
            core_ids.push_back(die && core ? (uint64_t(*die) << 32) | *core : UINT64_MAX);
        }
        std::sort(dies.begin(), dies.end());
        dies.erase(std::unique(dies.begin(), dies.end()), dies.end());
        for (auto &id : core_ids) {
            if (id == UINT64_MAX)
                continue;
            auto zone = std::lower_bound(dies.begin(), dies.end(), unsigned(id >> 32)) - dies.begin();
            id = (uint64_t(zone) << 32) | uint32_t(id);
        }
        clocks.clear();
        energy.previous.clear();
        Runner::redraw = true;
    }

    void refresh(Cpu::cpu_info &cpu, unsigned count, uint64_t elapsed) {
        if (core_ids.size() != count)
            identify(count);
        vector<telemetry::Counters> next(count);
        for (unsigned i = 0; i < count; ++i) {
            auto &s = next[i];
            if (!cpu_counters(i, &s.actual, &s.base, &s.tsc))
                s = {};
        }
        auto mhz = telemetry::clock_mhz(clocks, next, elapsed);
        clocks.swap(next);
        if (!mhz)
            mhz = telemetry::driver_mhz(snapshot("/dev/cpupower"));
        auto watts = energy.sample(snapshot("/dev/intel-power"), elapsed);
        auto sensors = snapshot("/dev/hwmon/intel-temp");
        if (sensors.empty())
            sensors = snapshot("/dev/hwmon/amd-temp");
        telemetry::Temperatures temps(sensors);
        auto total = temps.total();
        bool package_only = true;
        for (unsigned i = 0; i < count; ++i) {
            auto it = temps.cores.find(core_ids[i]);
            if (it == temps.cores.end())
                cpu.temp[i + 1].clear();
            else {
                record(cpu.temp[i + 1], it->second);
                package_only = false;
            }
        }
        if (total >= 0)
            record(cpu.temp[0], total);
        else
            cpu.temp[0].clear();
        if (Cpu::got_sensors != (total >= 0) || Cpu::cpu_temp_only != package_only ||
            Cpu::supports_watts != watts.has_value() || Cpu::cpuHz.empty() != (mhz == 0))
            Runner::redraw = true;
        Cpu::got_sensors = total >= 0;
        Cpu::cpu_temp_only = package_only;
        Cpu::supports_watts = watts.has_value();
        cpu.usage_watts = watts.value_or(0);
        Cpu::cpuHz = mhz ? std::to_string(mhz) + "MHz" : "";
    }
};

struct Sample {
    CpuTelemetry telemetry;
    vector<Gpu::gpu_info> gpus;
    Network network;
    Cpu::cpu_info cpu;
    Mem::mem_info mem;
    vector<Proc::proc_info> tasks;
    vector<Times> times;
    std::unordered_map<uint64_t, unsigned> ticks;
    unsigned long long old_idle = 0;

    bool refresh() {
        if (!gpu_sample(gpus))
            gpus.clear();
        if (Gpu::count != int(gpus.size())) {
            Gpu::count = gpus.size();
            Runner::redraw = true;
        }
        auto data = snapshot("/proc/taskstats");
        unsigned long long now, idle, total, free;
        unsigned count, page, loads[3];
        if (sscanf(data.c_str(), "%llu %llu %u %u %llu %llu %u %u %u", &now, &idle, &count, &page, &total, &free,
                   &loads[0], &loads[1], &loads[2]) != 9 ||
            !count || !total)
            return false;
        auto elapsed = now - uptime;
        uptime = now;
        memory = total * 1024;
        Shared::coreCount = count;
        for (int i = 0; i < 3; i++)
            cpu.load_avg[i] = loads[i] / 100.;
        auto interval = elapsed * count;
        auto idle_pct = interval ? std::min(100ULL, 100 * (idle - old_idle) / interval) : 0;
        old_idle = idle;
        record(cpu.cpu_percent["total"], 100 - idle_pct);
        record(cpu.cpu_percent["idle"], idle_pct);
        times.resize(count);
        cpu.core_percent.resize(count);
        cpu.temp.resize(count + 1);
        telemetry.refresh(cpu, count, elapsed);
        auto cores = snapshot("/proc/cpuidle");
        size_t pos = 0;
        for (unsigned i = 0; i < count; i++) {
            pos = cores.find(" busy_us=", pos);
            unsigned long long b, t;
            if (pos == string::npos || sscanf(cores.c_str() + pos, " busy_us=%llu idle_us=%llu", &b, &t) != 2)
                return false;
            record(cpu.core_percent[i], times[i].update(b, t));
            ++pos;
        }
        mem.stats["free"] = mem.stats["available"] = free * 1024;
        mem.stats["used"] = (total - free) * 1024;
        for (auto &[name, values] : mem.percent)
            record(values, 100 * mem.stats[name] / memory);
        network.refresh(elapsed);
        if (Config::getB("show_disks"))
            disks(mem);
        decltype(ticks) current;
        tasks.clear();
        for (auto p = strchr(data.c_str(), '\n'); p && p[1]; p = strchr(p + 1, '\n')) {
            unsigned pid, gen, uid, time;
            long long rss;
            char state;
            int offset = 0;
            if (sscanf(p + 1, "%u %u %u %c %u %lld %n", &pid, &gen, &uid, &state, &time, &rss, &offset) != 6 ||
                !offset)
                continue;
            auto &task = tasks.emplace_back();
            auto key = (uint64_t(gen) << 32) | pid;
            current[key] = time;
            task.pid = pid;
            task.name = task.cmd = string(p + 1 + offset, strcspn(p + 1 + offset, "\n"));
            task.user = uid ? std::to_string(uid) : "root";
            task.state = state;
            task.mem = std::max(0LL, rss) * page * 1024;
            if (elapsed && ticks.contains(key))
                task.cpu_p = 1e6 * (time - ticks[key]) / elapsed / count;
        }
        ticks.swap(current);
        Proc::numpids = tasks.size();
        return true;
    }
};

// Older krnl framebuffer terminals advance one cell per byte. Map the
// renderer’s UTF-8 symbols to single cells without changing ANSI escapes.
static void ascii_frame(string &frame) {
    size_t out = 0;
    for (size_t i = 0; i < frame.size();) {
        if (static_cast<unsigned char>(frame[i]) < 128) {
            frame[out++] = frame[i++];
            continue;
        }
        size_t start = i++;
        while (i < frame.size() && (frame[i] & 0xc0) == 0x80)
            ++i;
        std::string_view glyph(frame.data() + start, i - start);
        char cell = '+';
        for (auto [symbol, replacement] : {
                 std::pair{"─", '-'}, {"│", '|'}, {"╎", '|'}, {"░", '.'}, {"▒", ':'}, {"█", '#'},
                 {"■", '='}, {"↑", '^'}, {"↓", 'v'}, {"←", '<'}, {"→", '>'}, {"°", ' '},
                 {"▲", '^'}, {"▼", 'v'}, {"⁰", '0'}, {"¹", '1'}, {"²", '2'}, {"³", '3'},
                 {"⁴", '4'}, {"⁵", '5'}}) {
            if (glyph == symbol) {
                cell = replacement;
                break;
            }
        }
        frame[out++] = cell;
    }
    frame.resize(out);
}

struct View {
    bool ascii = false, repaint = true;
    int sort = 0;
    bool help = false, filtering = false, compact_gpu = false;
    string filter;
    const array<string, 4> sorts{"cpu direct", "memory", "pid", "program"};

    void draw(Sample &sample) {
        int cols, rows;
        if (screen_size(&cols, &rows) < 0)
            clean_quit(1);
        bool resized = Term::width != cols || Term::height != rows;
        Term::width = cols;
        Term::height = rows;
        if (help || cols < 80 || rows < 24) {
            printf("\033[2J\033[H");
            if (help)
                puts("btop 1.4.8 on krnl\n\n"
                     "  Up / Down      Select a process\n"
                     "  Left / Right   Change sort column\n"
                     "  r              Reverse sort order\n"
                     "  f              Filter by name, user or PID (Enter to finish)\n"
                     "  Backspace      Clear filter\n"
                     "  g              Toggle full / compact GPU display\n"
                     "  d              Toggle disk usage\n"
                     "  b / n          Previous / next network interface\n"
                     "  + / -          Change refresh interval\n"
                     "  m / ?          Close help\n"
                     "  q              Quit");
            else
                puts("btop requires 80x24. Press q to quit.");
            fflush(stdout);
            return;
        }
        bool full_gpu = Gpu::count && !compact_gpu;
        auto boxes = "cpu mem proc"s;
        if (!sample.network.names.empty() && (!full_gpu || rows >= 34))
            boxes += " net";
        if (full_gpu)
            boxes += " gpu0";
        if (resized || boxes != Config::getS("shown_boxes") || Runner::redraw) {
            Config::set("shown_boxes", boxes);
            printf("\033[2J\033[H");
            Draw::calcSizes();
            repaint = true;
            Runner::redraw = false;
        }
        auto tasks = sample.tasks;
        std::erase_if(tasks, [&](auto &task) {
            return !task.name.contains(filter) && !task.user.contains(filter) &&
                   !std::to_string(task.pid).contains(filter);
        });
        Proc::numpids = tasks.size();
        Config::set("proc_sorting", sorts[sort]);
        Config::set("proc_filter", filter);
        std::stable_sort(tasks.begin(), tasks.end(), [&](auto &a, auto &b) {
            if (sort == 1)
                return a.mem > b.mem;
            if (sort == 2)
                return a.pid < b.pid;
            if (sort == 3)
                return a.name < b.name;
            return a.cpu_p > b.cpu_p;
        });
        if (Config::getB("proc_reversed"))
            std::reverse(tasks.begin(), tasks.end());
        auto frame = Cpu::draw(sample.cpu, sample.gpus, repaint);
        if (Gpu::shown)
            frame += Gpu::draw(sample.gpus.front(), 0, repaint, false);
        frame += Mem::draw(sample.mem, repaint);
        if (Net::shown) {
            auto& device = sample.network.devices.at(Net::selected_iface);
            for (const auto& [direction, counter] : device.stat)
                Net::graph_max[direction] = std::max<uint64_t>(1024, counter.top);
            frame += Net::draw(device, repaint);
        }
        frame += Proc::draw(tasks, repaint);
        repaint = false;
        if (filtering)
            frame += "\033[1;1H\033[0mFilter: " + filter + "_  Enter to finish";
        if (ascii)
            ascii_frame(frame);
        fwrite(frame.data(), 1, frame.size(), stdout);
        fflush(stdout);
    }
    bool input(int key, Sample &sample) {
        repaint = true;
        if (key < 0 || key == 3)
            return false;
        if (filtering) {
            if (key == 13 || key == 10 || key == 27)
                filtering = false;
            else if ((key == 8 || key == 127) && !filter.empty())
                filter.pop_back();
            else if (key >= 32 && key < 127 && filter.size() < 35)
                filter += char(key);
            Config::set("proc_start", 0);
            Config::set("proc_selected", 0);
            return true;
        }
        if (key == 'q' || key == 'Q')
            return false;
        if (key == 'm' || key == '?' || key == 'h' || help) {
            help = !help;
            Runner::redraw = true;
        } else if (key == 27 && read_key(50) == '[') {
            switch (read_key(50)) {
            case 'A':
                Proc::selection("up");
                break;
            case 'B':
                Proc::selection("down");
                break;
            case 'C':
                sort = (sort + 1) % 4;
                break;
            case 'D':
                sort = (sort + 3) % 4;
                break;
            }
        } else if (key == 'r')
            Config::flip("proc_reversed");
        else if (key == 'f')
            filtering = true;
        else if (key == 8 || key == 127)
            filter.clear();
        else if (key == 'n' || key == 'b')
            sample.network.cycle(key == 'n' ? 1 : -1);
        else if (key == 'g')
            compact_gpu = !compact_gpu;
        else if (key == 'd') {
            Config::flip("show_disks");
            if (Config::getB("show_disks"))
                disks(sample.mem);
            Runner::redraw = true;
        } else if (key == '+' || key == '-') {
            Config::set("update_ms",
                        std::clamp(Config::getI("update_ms") + (key == '+' ? 100 : -100), 200, 10000));
        }
        return true;
    }
};

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts("btop 1.4.8 (krnl)");
        return 0;
    }
    Config::set("tty_mode", true);
    Config::set("update_ms", 1000);
    Config::set("show_disks", false);
    Config::set("show_io_stat", false);
    Sample sample;
    if (!sample.refresh()) {
        puts("btop: unable to read CPU or process statistics");
        return 1;
    }
    if (keyboard(1)) {
        puts("btop: interactive terminal required");
        return 1;
    }
    interactive = true;
    printf("\033[?1049h\033[?25l");
    Theme::setTheme();
    View view;
    view.ascii = argc == 2 && !strcmp(argv[1], "--ascii");
    auto millis = [] {
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        return now.tv_sec * 1000 + now.tv_nsec / 1000000;
    };
    long last = millis();
    for (;;) {
        view.draw(sample);
        long remaining = last + Config::getI("update_ms") - millis();
        // A slow framebuffer may take the entire interval to paint.
        int key = read_key(remaining > 0 ? remaining : 0);
        if (key) {
            if (!view.input(key, sample))
                break;
        } else {
            last = millis();
            if (!sample.refresh()) {
                restore();
                return 1;
            }
        }
    }
    restore();
    return 0;
}
