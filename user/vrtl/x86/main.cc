// vrtl: runs DOS programs, Linux and krnl in virtual machines of the kernel (VM86, AMD SVM, Intel VT-x)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "android.h"
#include "container.h"
#include "devices.h"
#include "dos.h"
#include "linux_user.h"
#include "machine.h"
#include "options.h"
#include "snapshot.h"
#include "virtio_9p.h"
#include "virtio_console.h"
#include "virtio_fs.h"
#include "virtio_gpu.h"
#include "virtio_snd.h"
#include "virtio_vsock.h"
#include "term_screen.h"
#include "vga_screen.h"
#include "win.h"

#include "libc/errno.h"
#include "libc/fcntl.h"
#include "libc/poll.h"
#include "libc/signal.h"
#include "libc/stdio.h"
#include "libc/stdlib.h"
#include "libc/string.h"
#include "libc/unistd.h"

#include <string>
#include <string_view>

using namespace vrtl;

namespace {

int usage(FILE* to) {
    fputs("usage: vrtl [OPTIONS] --kernel FILE\n"
          "       vrtl [OPTIONS] PROGRAM [ARGS]\n"
          "       vrtl run [OPTIONS] IMAGE [COMMAND [ARGS]]\n"
          "       vrtl android [OPTIONS] IMAGE [APK_OR_PACKAGE]\n"
          "Runs a Linux bzImage or a Multiboot kernel with a serial console, a Linux x86/x86-64 ELF binary,\n"
          "a Win32 PE32 executable, a DOS program whose drive C is the current directory, a Linux container\n"
          "(see vrtl run --help), or an Android app VM (see vrtl android --help).\n"
          "Ctrl-A x ends it.\n"
          "  -m, --memory MIB\n"
          "  -L, --sysroot DIR               sysroot prefix for dynamically linked Linux x86/x86-64 ELFs\n"
          "      --no-jit                    interpret what the CPU cannot run, do not translate it\n"
          "      --software                  run in the software CPU/JIT instead of hardware virtualization (e.g. for unreal mode)\n"
          "      --sound auto|none           auto has a sound card if the host has one\n"
          "  -d, --disk FILE[,ro]            an image or block device: a VirtIO disk of a kernel, a hard disk of INT 13h\n"
          "  -h, --help\n"
          "Kernels:\n"
          "  -k, --kernel FILE\n"
          "  -a, --append ARGS               the command line of the kernel\n"
          "  -i, --initrd FILE\n"
          "      --smp CPUS\n"
          "      --share NAME=DIRECTORY[,ro]    by virtio-fs\n"
          "      --9p NAME=DIRECTORY[,ro]       by 9P\n"
          "      --net none|user|bridge=INTERFACE\n"
          "      --mac ADDRESS\n"
          "      --dns IP                    upstream IPv4 DNS server for user networking\n"
          "  -p, --publish [ADDRESS:]PORT:GUEST-PORT[/udp]\n"
          "      --vsock on|[ADDRESS:]PORT:GUEST-PORT\n"
          "      --screen auto|none          auto has a graphics card with keyboard and mouse if the host has a display\n"
          "      --console serial|virtio     console device (default serial)\n"
          "      --bios FILE                 boot a BIOS / UEFI (OVMF) NOR flash image\n"
          "      --pflash-vars FILE[,ro]     attach a second writable UEFI NVRAM pflash (VARS)\n"
          "DOS / PC booting:\n"
          "  -f, --floppy FILE[,ro]          attach a floppy image (A:/B:)\n"
          "      --boot                      boot MBR/floppy from attached --disk / --floppy\n"
          "      --load-state FILE           restore VM/DOS snapshot before running\n"
          "      --save-state FILE           save VM/DOS snapshot on exit\n"
          "      --screen auto|window|term|none   auto shows graphics and text-mode menus on the GPU (or terminal\n"
          "                                  fallback); term draws all text modes on the terminal\n"
          "      --filter SPEC               post-processing upscaling filter: none|nearest|linear|sharp|epx|scanlines|\n"
          "                                  crt|trinitron|slotmask|lcd|cas|bicubic|mono|amber|green|FILE.glsl|FILE.comp|\n"
          "                                  FILE.spv (optional +compute/+fragment and :p0,p1,p2,p3)\n"
          "      --no-gameport               leave DOS joystick port disconnected\n"
          "      --mouse-scale N             multiply captured DOS mouse motion by 1 to 16 (default 1)\n"
          "      --capture-mouse             click in a DOS window to capture the mouse, Right Ctrl releases it\n"
          "      --ems MIB                   expanded memory (8), 0: none\n"
          "      --dpmi auto|on|off          DPMI 1.0 host (auto)\n"
          "  -D, --drive LETTER=DIR[,ro]     map an extra DOS drive letter\n"
          "      --cdrom ISO_CUE_OR_DIR      mount a CD-ROM ISO/CUE image or directory with MSCDEX\n"
          "      --cycles N                  throttle DOS CPU to N instructions/ms (0: full speed)\n"
          "      --tsc-max-mhz auto|N        limit Win32 timestamp rate (VT-x/SVM, 0: native)\n"
          "      --mhz N                     throttle DOS CPU to roughly N MHz (0: full speed)\n",
          to);
    return to == stdout ? 0 : 2;
}

constexpr option kOptions[] = {
    {"no-gameport", no_argument, nullptr, 0},
    {"mouse-scale", required_argument, nullptr, 0},
    {"capture-mouse", no_argument, nullptr, 0},
    {"memory", required_argument, nullptr, 'm'}, {"jit", no_argument, nullptr, 0},           {"no-jit", no_argument, nullptr, 0},       {"software", no_argument, nullptr, 0},       {"help", no_argument, nullptr, 'h'},
    {"kernel", required_argument, nullptr, 'k'}, {"append", required_argument, nullptr, 'a'}, {"initrd", required_argument, nullptr, 'i'}, {"smp", required_argument, nullptr, 0},
    {"disk", required_argument, nullptr, 'd'},   {"share", required_argument, nullptr, 0},   {"9p", required_argument, nullptr, 0},     {"net", required_argument, nullptr, 0},
    {"mac", required_argument, nullptr, 0},      {"dns", required_argument, nullptr, 0},    {"publish", required_argument, nullptr, 'p'}, {"vsock", required_argument, nullptr, 0},  {"screen", required_argument, nullptr, 0},
    {"filter", required_argument, nullptr, 0},
    {"sound", required_argument, nullptr, 0},
    {"console", required_argument, nullptr, 0},
    {"bios", required_argument, nullptr, 0},
    {"pflash", required_argument, nullptr, 0},
    {"pflash-vars", required_argument, nullptr, 0},
    {"floppy", required_argument, nullptr, 'f'},
    {"boot", no_argument, nullptr, 0},
    {"load-state", required_argument, nullptr, 0},
    {"save-state", required_argument, nullptr, 0},
    {"ems", required_argument, nullptr, 0},
    {"dpmi", required_argument, nullptr, 0},
    {"drive", required_argument, nullptr, 'D'},
    {"cdrom", required_argument, nullptr, 0},
    {"cycles", required_argument, nullptr, 0},
    {"tsc-max-mhz", required_argument, nullptr, 0},
    {"mhz", required_argument, nullptr, 0},
    {"sysroot", required_argument, nullptr, 'L'},
    {nullptr, 0, nullptr, 0},
};

int open_bios_image(const char* spec, bool force_ro, uint64_t min_bytes, const char* kind, uint64_t& bytes, bool& read_only) {
    constexpr std::string_view kReadOnly = ",ro";
    std::string path = spec;
    const bool has_ro = path.size() > kReadOnly.size() && std::string_view(path).substr(path.size() - kReadOnly.size()) == kReadOnly;
    if (has_ro) path.resize(path.size() - kReadOnly.size());
    read_only = force_ro || has_ro;
    const int fd = open(path.c_str(), (read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC);
    const off_t len = fd < 0 ? -1 : lseek(fd, 0, SEEK_END);
    if (len < static_cast<off_t>(min_bytes)) {
        fprintf(stderr, "vrtl: cannot use %s as %s: %s\n", path.c_str(), kind, len < 0 ? strerror(errno) : "it is too small");
        if (fd >= 0) close(fd);
        return -1;
    }
    bytes = static_cast<uint64_t>(len);
    return fd;
}

class VirtioConsoleRx {
public:
    VirtioConsoleRx(Console& console, VirtioConsole& vcon, Machine& machine)
        : _console(console), _vcon(vcon), _machine(machine) {}

    bool start() { return _thread.start<VirtioConsoleRx, &VirtioConsoleRx::work>(*this); }
    void join() { _thread.join(); }

private:
    static constexpr size_t kMaxPending = 4096, kChunk = 64;

    void flush_pending() {
        while (!_pending.empty() && !_machine.stopped()) {
            const size_t n = _pending.size() < kChunk ? _pending.size() : kChunk;
            if (!_vcon.push_input(_pending.data(), n)) break;
            _pending.erase(_pending.begin(), _pending.begin() + static_cast<ptrdiff_t>(n));
        }
    }

    void work() {
        while (!_machine.stopped()) {
            flush_pending();
            if (_console.at_end()) {
                if (_pending.empty()) break;
                poll(nullptr, 0, 20);
                continue;
            }
            const int c = _console.read(_pending.empty() ? 20 : 5);
            if (_console.quit()) {
                _machine.stop(Machine::Stop::kQuit);
                break;
            }
            if (c < 0) continue;
            if (_pending.size() < kMaxPending) _pending.push_back(static_cast<uint8_t>(c));
            while (_pending.size() < kMaxPending && _console.waits(0)) {
                const int next = _console.read(0);
                if (_console.quit()) {
                    _machine.stop(Machine::Stop::kQuit);
                    return;
                }
                if (next < 0) break;
                _pending.push_back(static_cast<uint8_t>(next));
            }
            flush_pending();
        }
    }

    Console& _console;
    VirtioConsole& _vcon;
    Machine& _machine;
    std::vector<uint8_t> _pending;
    Thread _thread;
};

class BiosVga {
public:
    BiosVga(Machine& machine, const char* title, bool window_text, bool term, bool auto_gpu)
        : _machine(machine), _title(title), _window_text(window_text), _term(term), _auto_gpu(auto_gpu) {
        usr::ring_init(_ring);
    }

    bool start() { return _thread.start<BiosVga, &BiosVga::work>(*this); }
    void join() { _thread.join(); }

private:
    void work() {
        if (_term) {
            Console term_console;
            TermScreen text(term_console, false);
            while (!_machine.stopped()) {
                const uint64_t now = now_ns();
                {
                    Guard lock(_machine.device_mutex());
                    if (!_machine.vga().graphics() && !_machine.vga().text_active()) _machine.vga().poll_text(_machine.vm());
                    text.frame(_machine, now);
                }
                poll(nullptr, 0, 16);
            }
            return;
        }
        if (!Window::possible(_ring)) return;
        Window win(_ring, _title);
        Picture pic{};
        constexpr struct { uint8_t code, scan; } kExtended[] = {
            {96, 0x1C}, {97, 0x1D}, {98, 0x35}, {100, 0x38}, {102, 0x47}, {103, 0x48}, {104, 0x49},
            {105, 0x4B}, {106, 0x4D}, {107, 0x4F}, {108, 0x50}, {109, 0x51}, {110, 0x52}, {111, 0x53}};
        constexpr uint8_t kPrefix = 0xE0, kRelease = 0x80, kPlainKeys = 88;
        while (!_machine.stopped()) {
            const uint64_t now = now_ns();
            bool want = false, changed = false;
            {
                Guard lock(_machine.device_mutex());
                if (!_machine.vga().graphics() && !_machine.vga().text_active()) _machine.vga().poll_text(_machine.vm());
                want = !win.failed() && (_window_text || _machine.vga().graphics() || (_auto_gpu && _machine.vga().text_active()));
                if (want) changed = _machine.vga().render_if_changed(_machine.vm(), now, pic, !win.shown());
            }
            if (want) {
                if (changed) (void)win.show(pic, true);
                uint8_t scans[32];
                uint32_t nscans = 0;
                win.events([&](const abi::WmEvent& e) {
                    if (e.type == static_cast<uint16_t>(abi::WmEvType::kClose)) {
                        _machine.stop(Machine::Stop::kQuit);
                        return;
                    }
                    if (e.type != static_cast<uint16_t>(abi::WmEvType::kKey)) return;
                    const uint8_t up = e.b ? 0 : kRelease;
                    if (e.a > 0 && e.a <= kPlainKeys && nscans < sizeof(scans)) {
                        scans[nscans++] = static_cast<uint8_t>(e.a | up);
                    }
                    for (const auto& k : kExtended) {
                        if (e.a == k.code && nscans + 2u <= sizeof(scans)) {
                            scans[nscans++] = kPrefix;
                            scans[nscans++] = static_cast<uint8_t>(k.scan | up);
                        }
                    }
                });
                if (nscans) {
                    {
                        Guard lock(_machine.device_mutex());
                        for (uint32_t i = 0; i < nscans; ++i) _machine.ps2().key(scans[i]);
                    }
                    _machine.lines_changed();
                }
            } else if (win.shown()) {
                win.hide();
            }
            poll(nullptr, 0, 16);
        }
        win.hide();
    }

    abi::IoRing _ring{};
    Machine& _machine;
    const char* _title;
    bool _window_text, _term, _auto_gpu;
    Thread _thread;
};

} // namespace

extern "C" int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc > 1 && !strcmp(argv[1], "run")) return run_container(argc - 1, argv + 1);
    if (argc > 1 && !strcmp(argv[1], "android")) return run_android(argc - 1, argv + 1);
    const char *kernel = nullptr, *append = "", *initrd = nullptr, *sysroot = nullptr;
    const char *bios_path = nullptr, *vars_path = nullptr, *load_state = nullptr, *save_state = nullptr, *filter_arg = nullptr;
    GuestSpec spec;
    bool gameport = true;
    bool window = true, window_text = false, term = false, jit = true, software = false, custom_mib = false, boot_mbr = false;
    unsigned long mouse_scale = 1, mib = 128, cpus = 1, ems = 8, cycles = 0, mhz = 0, tsc_max_mhz = 0;
    bool capture_mouse = false;
    int dpmi_mode = 0;
    std::vector<const char*> drives, cdroms, floppies;
    constexpr unsigned long kMinMib = 2;
    const char *name = nullptr, *value = nullptr;
    for (int got; (got = next_option(argc, argv, kOptions, name, value)) != 0;) {
        if (got < 0) return 2;
        auto is = [&name](const char* option) { return !strcmp(name, option); };
        if (is("help")) return usage(stdout);
        if (is("kernel")) kernel = value;
        else if (is("append")) append = value;
        else if (is("initrd")) initrd = value;
        else if (is("sysroot")) sysroot = value;
        else if (is("bios")) bios_path = value;
        else if (is("pflash")) {
            if (!bios_path) bios_path = value;
            else vars_path = value;
        } else if (is("pflash-vars")) vars_path = value;
        else if (is("load-state")) load_state = value;
        else if (is("save-state")) save_state = value;
        else if (is("floppy")) floppies.push_back(value);
        else if (is("boot")) boot_mbr = true;
        else if (is("capture-mouse")) capture_mouse = true;
        else if (is("software")) software = true;
        else if (is("drive")) drives.push_back(value);
        else if (is("cdrom")) cdroms.push_back(value);
        else if (is("dpmi") && (!strcmp(value, "auto") || !strcmp(value, "on") || !strcmp(value, "off"))) dpmi_mode = value[0] == 'a' ? 0 : value[1] == 'n' ? 1 : -1;
        else if (parse_switch(name, "jit", jit) || spec.parse(name, value)) continue;
        else if (is("no-gameport")) gameport = false;
        else if (is("screen") && (!strcmp(value, "auto") || !strcmp(value, "window") || !strcmp(value, "term") || !strcmp(value, "none"))) window = value[0] != 'n', window_text = value[0] == 'w', term = value[0] == 't';
        else if (is("tsc-max-mhz")) {
            // Legacy games such as Grand Prix Legends round the counter
            // frequency in MHz, then form 3 * MHz * 1,000,000 in a DWORD.
            if (!strcmp(value, "auto")) tsc_max_mhz = UINT32_MAX / 3'000'000u;
            else if (!parse_number(name, value, 0, UINT32_MAX / 1'000'000u, tsc_max_mhz))
                return bad_option(name, value), 2;
        }
        else if (is("filter")) filter_arg = value;
        else if (is("memory") && parse_number(name, value, kMinMib, kMaxMib, mib)) custom_mib = true;
        else if ((is("smp") && parse_number(name, value, 1, kMaxCpus, cpus)) || (is("ems") && parse_number(name, value, 0, Ems::kMostMib, ems)) ||
                 (is("mouse-scale") && parse_number(name, value, 1, 16, mouse_scale)) ||
                 (is("cycles") && parse_number(name, value, 0, 10'000'000, cycles)) || (is("mhz") && parse_number(name, value, 0, 1000, mhz))) continue;
        else return bad_option(name, value), 2;
    }
    if (!bios_path && !boot_mbr && ((kernel == nullptr) == (optind == argc))) return usage(stderr);
    if (tsc_max_mhz && (software || kernel || bios_path || boot_mbr || optind == argc || !Win::is_pe32(argv[optind])))
        return fputs("vrtl: --tsc-max-mhz requires a Win32 program on VT-x or SVM\n", stderr), 2;
    if (!spec.net.valid()) return fputs("vrtl: the options of the network do not fit together\n", stderr), 2;

    auto load_filter_file = [](const char* path, std::vector<uint8_t>& bytes) -> bool {
        const int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        const off_t sz = lseek(fd, 0, SEEK_END);
        if (sz <= 0 || sz > (1 << 20)) { close(fd); return false; }
        lseek(fd, 0, SEEK_SET);
        bytes.resize(static_cast<size_t>(sz));
        size_t got = 0;
        while (got < bytes.size()) {
            const ssize_t n = read(fd, bytes.data() + got, bytes.size() - got);
            if (n <= 0) break;
            got += static_cast<size_t>(n);
        }
        close(fd);
        return got == bytes.size();
    };
    media::FilterSpec filter_spec{};
    if (filter_arg) {
        if (!media::parse_filter_spec(filter_arg, filter_spec, load_filter_file)) {
            fprintf(stderr, "vrtl: invalid --filter '%s' (expected none|nearest|linear|sharp|epx|scanlines|crt|slotmask|lcd|cas|bicubic|mono|amber|green|FILE.glsl|FILE.spv)\n", filter_arg);
            return 2;
        }
        Window::set_default_filter(filter_spec);
    } else if (media::resolve_env_filter(filter_spec, load_filter_file, "VRTL_FILTER")) {
        Window::set_default_filter(filter_spec);
    }

    Vm vm;
    Console console;
    if (bios_path) {
        if (!(software ? vm.create_software(static_cast<uint64_t>(mib) << 20, false) : vm.create(static_cast<uint64_t>(mib) << 20))) return 1;
        Devices devices;
        if (!spec.add(vm, devices, static_cast<uint32_t>(cpus))) return 1;
        Console serial_console;
        VirtioConsole* vcon = nullptr;
        if (spec.virtio_console) {
            serial_console.record(true);
            vcon = new VirtioConsole(vm, console);
            if (!devices.add(vcon)) return 1;
        }
        VirtioGpu* gpu = nullptr;
        VirtioInput* input = nullptr;
        if (window && !term && VirtioGpu::possible(vm)) {
            gpu = new VirtioGpu(vm, bios_path), input = new VirtioInput(vm);
            if (!devices.add(gpu) || !devices.add(input)) return 1;
        }
        Machine machine(vm, vcon ? serial_console : console, devices.pci);
        if (!gameport) machine.disable_gameport();
        if (gpu) gpu->connect(machine, *input);
        for (size_t i = 0; i < cdroms.size() && i < 2; ++i) {
            uint64_t bytes = 0;
            bool ro = true;
            const int fd = open_bios_image(cdroms[i], true, 2048u, "a CD-ROM", bytes, ro);
            if (fd < 0) return 1;
            machine.ide().attach_disk(static_cast<int>(i), fd, bytes, true, true);
        }
        for (size_t i = 0; i < floppies.size() && i < 2; ++i) {
            uint64_t bytes = 0;
            bool ro = false;
            const int fd = open_bios_image(floppies[i], false, 512u, "a floppy", bytes, ro);
            if (fd < 0) return 1;
            machine.fdc().attach_floppy(static_cast<int>(i), fd, bytes, ro);
        }
        if (!machine.set_cpus(static_cast<uint32_t>(cpus)) || !machine.boot_pflash(bios_path)) return 1;
        if (vars_path) {
            constexpr std::string_view kReadOnly = ",ro";
            std::string path = vars_path;
            const bool vars_ro = path.size() > kReadOnly.size() && std::string_view(path).substr(path.size() - kReadOnly.size()) == kReadOnly;
            if (vars_ro) path.resize(path.size() - kReadOnly.size());
            if (!machine.pflash().load_vars(path.c_str(), vars_ro)) return 1;
        }
        console.open();
        std::unique_ptr<VirtioConsoleRx> vcon_rx;
        if (vcon) {
            vcon_rx = std::make_unique<VirtioConsoleRx>(console, *vcon, machine);
            (void)vcon_rx->start();
        }
        const bool auto_mode = window && !window_text && !term;
        const bool auto_gpu = auto_mode && Window::possible(vm.ring());
        std::unique_ptr<BiosVga> vga_pump;
        if (window && (term || window_text || auto_gpu)) {
            vga_pump = std::make_unique<BiosVga>(machine, bios_path, window_text, term, auto_gpu);
            (void)vga_pump->start();
        }
        machine.translate(jit);
        const Machine::Stop stop = machine.run();
        if (vga_pump) vga_pump->join();
        if (vcon_rx) vcon_rx->join();
        fprintf(stderr, "\r\nvrtl: firmware %s\r\n", Machine::stop_name(stop));
        console.close();
        exit(stop == Machine::Stop::kError ? 1 : 0);
    }
    if (!kernel) {
        const LinuxArch elf_arch = !boot_mbr ? LinuxAbi::probe_elf(argv[optind]) : LinuxArch::kNone;
        if (elf_arch == LinuxArch::kX86_64 || elf_arch == LinuxArch::kI386) {
            abi::VmCaps caps{};
            if (!software && elf_arch == LinuxArch::kX86_64 && jit && Vm::query(caps) && (caps.caps & abi::kVmCapLong64)) {
                if (!vm.create(static_cast<uint64_t>(mib) << 20, false, 0)) return 1;
                return LinuxUser::run_hw(vm, argv[optind], argc - optind, argv + optind, nullptr, sysroot);
            }
#if defined(__linux__)
            const uint64_t vm_bytes = (elf_arch == LinuxArch::kX86_64 && sizeof(uintptr_t) == 8) ? 4096ull : (static_cast<uint64_t>(mib) << 20);
#else
            const uint64_t vm_bytes = static_cast<uint64_t>(mib) << 20;
#endif
            if (!vm.create_software(vm_bytes, true)) return 1;
            PciBus none;
            LinuxUser linux_user(vm, sysroot);
            Machine machine(vm, console, none, &linux_user);
            machine.translate(jit);
            if (!linux_user.start(machine, argv[optind], argc - optind, argv + optind)) return 1;
            const Machine::Stop stop = machine.run();
            if (stop == Machine::Stop::kPowerOff) return linux_user.exit_code();
            fprintf(stderr, "vrtl: program %s\n", Machine::stop_name(stop));
            return 1;
        }
        if (!boot_mbr && (Win::is_pe32(argv[optind]) || Win::is_ne16(argv[optind]))) {
            abi::VmCaps caps{};
            const bool has_hw = !software && Vm::query(caps) && caps.backend != abi::kVmBackendNone &&
                                (caps.caps & (abi::kVmCapProtected32 | abi::kVmCapUser32));
            const bool hw_user32 = has_hw && !(caps.caps & abi::kVmCapProtected32);
            const unsigned long win_mib = custom_mib ? mib : (hw_user32 ? 96ul : 128ul);
            const uint64_t win_bytes = static_cast<uint64_t>(win_mib) << 20;
            if (!(has_hw ? vm.create(win_bytes, hw_user32, 0) : vm.create_software(win_bytes, true))) return 1;
            PciBus none;
            Win win(vm, console, window, spec.sound);
            for (const char* drv : drives) {
                if (!drv[0] || drv[1] != '=' || !drv[2]) return bad_option("drive", drv), 2;
                std::string path(drv + 2);
                bool cd = false, ro = false;
                for (;;) {
                    if (path.size() > 3 && path.compare(path.size() - 3, 3, ",ro") == 0) path.resize(path.size() - 3), ro = true;
                    else if (path.size() > 3 && path.compare(path.size() - 3, 3, ",cd") == 0) path.resize(path.size() - 3), cd = true;
                    else break;
                }
                const char l = (drv[0] >= 'a' && drv[0] <= 'z') ? static_cast<char>(drv[0] - 'a' + 'A') : drv[0];
                win.add_drive(l, path.c_str(), cd, ro);
            }
            for (size_t ci = 0; ci < cdroms.size(); ++ci) {
                if ('D' + ci <= 'Z') win.add_drive(static_cast<char>('D' + ci), cdroms[ci], true, true);
            }
            Machine machine(vm, console, none, &win);
            machine.translate(jit);
            if (!win.start(machine, argv[optind], argc - optind, argv + optind, static_cast<uint32_t>(tsc_max_mhz))) return 1;
            const Machine::Stop stop = machine.run();
            if (stop == Machine::Stop::kPowerOff) return win.exit_code();
            fprintf(stderr, "vrtl: win32 program %s\n", Machine::stop_name(stop));
            return 1;
        }
        // Default DOS RAM to 32 MiB (plenty for DOS/DPMI and keeps 32-bit multi-context JIT chaining active).
        const unsigned long dos_mib = custom_mib ? mib : 32ul;
        abi::VmCaps caps{};
        const bool extended = software || !Vm::query(caps) || caps.backend == abi::kVmBackendNone || (caps.caps & (abi::kVmCapProtected32 | abi::kVmCapUser32));
        const uint64_t dos_bytes = extended ? static_cast<uint64_t>(dos_mib) << 20 : kRealMemory;
        if (!(software ? vm.create_software(dos_bytes, true) : vm.create(dos_bytes, true))) return 1;
        PciBus none;
        Dos dos(vm, console);
        for (const char* disk : spec.disks)
            if (!dos.add_disk(disk)) return 1;
        for (const char* flp : floppies)
            if (!dos.add_floppy(flp)) return 1;
        const bool auto_mode = window && !window_text && !term;
        const bool auto_gpu = auto_mode && Window::possible(vm.ring());
        const char* title = boot_mbr ? "vrtl PC" : argv[optind];
        VgaScreen graphics(vm.ring(), title, window_text, auto_gpu, capture_mouse, static_cast<int32_t>(mouse_scale));
        TermScreen text(console, auto_mode && !auto_gpu);
        Screens screen((term || (auto_mode && !auto_gpu)) ? &text : nullptr, &graphics);
        Machine machine(vm, console, none, &dos, window ? &screen : nullptr);
        if (!gameport) machine.disable_gameport();
        for (size_t i = 0; i < dos.disk_count() && i < 2; ++i) {
            uint64_t bytes = 0;
            bool ro = false;
            const int fd = dos.disk_fd(i, bytes, ro);
            if (fd >= 0) machine.ide().attach_disk(static_cast<int>(i), fd, bytes, false, ro);
        }
        for (size_t i = 0; i < dos.floppy_count() && i < 2; ++i) {
            uint64_t bytes = 0;
            bool ro = false;
            const int fd = dos.floppy_fd(i, bytes, ro);
            if (fd >= 0) machine.fdc().attach_floppy(static_cast<int>(i), fd, bytes, ro);
        }
        machine.translate(jit);
        if (cycles || mhz) machine.set_cycles(static_cast<uint32_t>(cycles ? cycles : mhz * 400ul));
        if (spec.sound && Sb16::available()) machine.add_sound();
        dos.set_ems(static_cast<uint32_t>(ems));
        dos.set_dpmi(dpmi_mode);
        for (const char* drv : drives) {
            if (!drv[0] || drv[1] != '=' || !drv[2]) return bad_option("drive", drv), 2;
            std::string path(drv + 2);
            bool ro = false;
            if (path.size() > 3 && path.compare(path.size() - 3, 3, ",ro") == 0) path.resize(path.size() - 3), ro = true;
            if (!dos.add_drive(drv[0], path.c_str(), ro)) return 1;
        }
        for (const char* cd : cdroms)
            if (!dos.add_cdrom(cd)) return 1;
        console.open();
        if (boot_mbr) {
            if (!dos.boot_disk(machine, dos.floppy_count() ? 0x00 : 0x80)) return 1;
        } else {
            if (!dos.start(machine, argv[optind], argc - optind - 1, argv + optind + 1)) return 1;
        }
        if (load_state && !load_snapshot(machine, load_state)) return 1;
        const Machine::Stop stop = machine.run();
        if (save_state) (void)save_snapshot(machine, save_state);
        if (stop == Machine::Stop::kPowerOff) return dos.exit_code();
        console.flush();
        fprintf(stderr, "\r\nvrtl: program %s\r\n", Machine::stop_name(stop));
        return 1;
    }
    Image image, ramdisk;
    if (!image.read(kernel) || (initrd && !ramdisk.read(initrd)) || !vm.create(static_cast<uint64_t>(mib) << 20)) return 1;
    if (!can_run_kernel(vm, static_cast<uint32_t>(cpus)) || !load_kernel(vm, image, ramdisk, append)) return 1;
    Devices devices;
    VirtioInput* input = nullptr;
    if (!spec.add(vm, devices, static_cast<uint32_t>(cpus))) return 1;
    Console serial_console;
    VirtioConsole* vcon = nullptr;
    if (spec.virtio_console) {
        serial_console.record(true);
        vcon = new VirtioConsole(vm, console);
        if (!devices.add(vcon)) return 1;
    }
    VirtioGpu* gpu = nullptr;
    if (window && VirtioGpu::possible(vm)) {
        gpu = new VirtioGpu(vm, kernel), input = new VirtioInput(vm);
        if (!devices.add(gpu) || !devices.add(input)) return 1;
    }
    Machine machine(vm, vcon ? serial_console : console, devices.pci);
    if (gpu) gpu->connect(machine, *input);
    if (!machine.set_cpus(static_cast<uint32_t>(cpus))) return 1;
    console.open();
    std::unique_ptr<VirtioConsoleRx> vcon_rx;
    if (vcon) {
        vcon_rx = std::make_unique<VirtioConsoleRx>(console, *vcon, machine);
        (void)vcon_rx->start();
    }
    machine.translate(jit);
    const Machine::Stop stop = machine.run();
    if (vcon_rx) vcon_rx->join();
    fprintf(stderr, "\r\nvrtl: guest %s\r\n", Machine::stop_name(stop));
    console.close();
    exit(stop == Machine::Stop::kError ? 1 : 0); // the threads of the devices still run
}
