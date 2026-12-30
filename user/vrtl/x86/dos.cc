// vrtl: DOS: start and the functions of INT 21h
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "dos.h"
#include "dos_data.h"

#include "hw/x86_regs.h"
#include "libc/errno.h"
#include "libc/fcntl.h"
#include "libc/stdio.h"
#include "libc/string.h"
#include "libc/strings.h"
#include "libc/sys/stat.h"
#include "libc/time.h"
#include "libc/unistd.h"

namespace vrtl {

using namespace hw;

bool Dos::start(Machine& machine, const char* path, int argc, char** argv) {
    if (!_drives[2].mounted && !add_drive('C', ".")) return false;
    install(machine);
    // Leave DOS user interrupt vectors free. DOS/4GW needs a null vector
    // to install its protected-mode mouse callback bridge. INT 67h is EMS.
    for (uint32_t v = 0x60; v < 0x67; ++v) _vm.put(v * 4u, uint32_t{0});
    _ems.install(_ems_mib);
    const bool want_dpmi = _dpmi_mode > 0 || (_dpmi_mode == 0 && Dpmi::wanted(_vm.caps()));
    if (want_dpmi) _dpmi.install(machine);
    if (_vm.ram_size() > kRealMemory) _xms.install();
    _extended = false; // XMS has it
    _vm.put(linear(kFirstBlock, 0), Mcb{'M', kSystem, static_cast<uint16_t>(kProgramArea - kFirstBlock - 1u), {}, {}});
    _vm.put(linear(kProgramArea, 0), Mcb{'Z', 0, static_cast<uint16_t>(kMemoryTop - kProgramArea - 1u), {}, {}});
    _vm.put(linear(kDosData, kLists - 2u), kFirstBlock);
    // DOS 3+ List of Lists, ES:BX+4. Loaders such as Wing Commander IV
    // walk the system file table headers to check CONFIG.SYS FILES.
    // File state lives in _files. Reserve room for 32 DOS 5 entries after the country tables.
    constexpr uint16_t kSlots = 32;
    static_assert(kSft + 6u + kSlots * 59u <= (kFirstBlock - kDosData) * 16u);
    const uint16_t sft_ptr[2] = {static_cast<uint16_t>(kSft), kDosData};
    _vm.put(linear(kDosData, kLists + 4u), sft_ptr);
    _vm.put(linear(kDosData, kSft), uint32_t{0xFFFFFFFF});
    _vm.put(linear(kDosData, kSft + 4u), kSlots);
    // DOS drivers check both InDOS and the critical-error byte at ES:[BX-1] before reading from an IRQ.
    _vm.put(linear(kDosData, kCritErr), static_cast<uint16_t>(0));
    // In-guest INT 21h fast path for empty-buffer AH=0Bh and AH=06h/DL=FFh polls (0 VM exits).
    _vm.put(linear(kDosData, kFastKeySlow), static_cast<uint8_t>(_console.is_terminal() ? 0u : 1u));
    static constexpr uint8_t fast21[] = {
        0x80, 0xFC, 0x0B, 0x74, 0x0D,       // cmp ah, 0x0B; je .f0b (0x12)
        0x80, 0xFC, 0x06, 0x75, 0x05,       // cmp ah, 0x06; jne .slow (0x0F)
        0x80, 0xFA, 0xFF, 0x74, 0x24,       // cmp dl, 0xFF; je .f06 (0x33)
        // .slow (0x0F):
        0xE9, 0x56, 0xF6,                   // jmp 0x0108 (0x0AB2 + 0xF656 = 0x0108)
        // .f0b (0x12):
        0x1E, 0x53, 0xBB, 0x40, 0x00, 0x8E, 0xDB, // push ds; push bx; mov bx, 0x0040; mov ds, bx
        0x80, 0x3E, 0x01, 0x02, 0x00,       // cmp byte [0x0201], 0 (0060:0001 kFastKeySlow)
        0x75, 0x0F,                         // jne .pop_slow (0x2F)
        0x8B, 0x1E, 0x1A, 0x00,             // mov bx, [0x001A] (kHead)
        0x3B, 0x1E, 0x1C, 0x00,             // cmp bx, [0x001C] (kTail)
        0x75, 0x05,                         // jne .pop_slow (0x2F)
        0x30, 0xC0, 0x5B, 0x1F, 0xCF,       // xor al, al; pop bx; pop ds; iret
        // .pop_slow (0x2F):
        0x5B, 0x1F, 0xEB, 0xDC,             // pop bx; pop ds; jmp short .slow (0x0F)
        // .f06 (0x33):
        0x55, 0x89, 0xE5, 0x1E, 0x53,       // push bp; mov bp, sp; push ds; push bx
        0xBB, 0x40, 0x00, 0x8E, 0xDB,       // mov bx, 0x0040; mov ds, bx
        0x80, 0x3E, 0x01, 0x02, 0x00,       // cmp byte [0x0201], 0
        0x75, 0x14,                         // jne .pop3_slow (0x58)
        0x8B, 0x1E, 0x1A, 0x00,             // mov bx, [0x001A]
        0x3B, 0x1E, 0x1C, 0x00,             // cmp bx, [0x001C]
        0x75, 0x0A,                         // jne .pop3_slow (0x58)
        0x30, 0xC0, 0x83, 0x4E, 0x06, 0x40, // xor al, al; or word [bp+6], 0x40 (set ZF)
        0x5B, 0x1F, 0x5D, 0xCF,             // pop bx; pop ds; pop bp; iret
        // .pop3_slow (0x58):
        0x5B, 0x1F, 0x5D, 0xEB, 0xB2,       // pop bx; pop ds; pop bp; jmp short .slow (0x0F)
    };
    _vm.put(linear(kRom, kFastInt21), fast21);
    const uint16_t ivt21[2] = {kFastInt21, kRom};
    _vm.put(0x21u * 4u, ivt21);
    install_country();

    _files.resize(3);
    _files[0] = {File::kConsole, -1, 2, {}};
    _files[1] = {File::kNull, -1, 2, {}};
    _files[2] = {File::kConsole, 2, 1, {}};
    std::string run_path = path;
    std::string tail;
    for (int i = 0; i < argc; ++i) tail += ' ', tail += argv[i];

    // Minimal .BAT launcher: handles @echo, rem, cd, set K=V, %1..%9, and launches the target executable.
    const size_t plen = run_path.size();
    if (plen >= 4 && !strcasecmp(run_path.c_str() + plen - 4, ".bat")) {
        Image bat;
        if (bat.read(run_path.c_str())) {
            std::string dir;
            if (const size_t sl = run_path.rfind('/'); sl != std::string::npos) dir = run_path.substr(0, sl + 1u);
            const char* p = reinterpret_cast<const char*>(bat.data);
            const char* end = p + bat.size;
            while (p < end) {
                const char* nl = static_cast<const char*>(memchr(p, '\n', static_cast<size_t>(end - p)));
                std::string line(p, nl ? static_cast<size_t>(nl - p) : static_cast<size_t>(end - p));
                p = nl ? nl + 1 : end;
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
                size_t s = 0;
                while (s < line.size() && (line[s] == ' ' || line[s] == '\t' || line[s] == '@')) ++s;
                line.erase(0, s);
                if (line.empty() || line[0] == ':') continue;
                // Expand %1..%9 from argv
                std::string exp;
                for (size_t i = 0; i < line.size(); ++i) {
                    if (line[i] == '%' && i + 1u < line.size() && line[i + 1u] >= '1' && line[i + 1u] <= '9') {
                        const int idx = line[++i] - '1';
                        if (idx < argc) exp += argv[idx];
                    } else {
                        exp += line[i];
                    }
                }
                size_t sp = exp.find_first_of(" \t");
                std::string cmd = exp.substr(0, sp), rest = sp == std::string::npos ? std::string() : exp.substr(sp);
                while (!rest.empty() && (rest[0] == ' ' || rest[0] == '\t')) rest.erase(0, 1);
                if (!strcasecmp(cmd.c_str(), "rem") || !strcasecmp(cmd.c_str(), "echo") || !strcasecmp(cmd.c_str(), "cls") || !strcasecmp(cmd.c_str(), "pause")) continue;
                if (!strcasecmp(cmd.c_str(), "set")) {
                    if (rest.find('=') != std::string::npos) _extra_env.push_back(rest);
                    continue;
                }
                if (!strcasecmp(cmd.c_str(), "cd") || !strcasecmp(cmd.c_str(), "chdir")) {
                    bool switch_drv = false;
                    if (rest.size() >= 2 && (rest[0] == '/' || rest[0] == '-') && (rest[1] == 'd' || rest[1] == 'D') &&
                        (rest.size() == 2 || rest[2] == ' ' || rest[2] == '\t')) {
                        switch_drv = true;
                        rest.erase(0, 2);
                        while (!rest.empty() && (rest[0] == ' ' || rest[0] == '\t')) rest.erase(0, 1);
                    }
                    if (!rest.empty()) {
                        uint8_t drv = _cur_drive;
                        std::string canon;
                        if (canonical(rest, canon, &drv)) {
                            _drives[drv].cwd = canon;
                            if (switch_drv) _cur_drive = drv;
                        }
                    }
                    continue;
                }
                if (!strcasecmp(cmd.c_str(), "call") && !rest.empty()) {
                    sp = rest.find_first_of(" \t");
                    cmd = rest.substr(0, sp), rest = sp == std::string::npos ? std::string() : rest.substr(sp);
                    while (!rest.empty() && (rest[0] == ' ' || rest[0] == '\t')) rest.erase(0, 1);
                }
                if (cmd.size() == 2 && cmd[1] == ':') {
                    const uint8_t d = static_cast<uint8_t>(upper(cmd[0]) - 'A');
                    if (d < 26 && _drives[d].mounted) _cur_drive = d;
                    continue;
                }
                std::string cand = dir + cmd;
                struct stat st{};
                auto try_ext = [&](const std::string& base) -> std::string {
                    for (const char* ext : {"", ".exe", ".EXE", ".com", ".COM"}) {
                        const std::string c = base + ext;
                        if (stat(c.c_str(), &st) == 0 && S_ISREG(st.st_mode)) return c;
                    }
                    return {};
                };
                std::string found = try_ext(cand);
                if (found.empty()) found = try_ext(cmd);
                if (!found.empty()) {
                    run_path = found;
                    tail = rest.empty() ? std::string() : (" " + rest);
                    break;
                }
            }
        }
    }

    abi::x86::VmRegs regs{};
    if (!_vm.get_regs(regs)) return false;
    _machine = &machine, _g = &regs;
    const uint16_t error = execute(run_path, 0, tail, true, 0);
    if (error) {
        fprintf(stderr, "vrtl: cannot start %s: %s\n", run_path.c_str(), error == kNoMemory ? "it needs more memory" : error == kBadFormat ? "it is no DOS program" : "no such file");
        return false;
    }
    return _vm.set_regs(regs);
}

std::string Dos::text(uint32_t at, char end) const {
    std::string s;
    for (char c; _vm.at(at, 1) && (c = _vm.get<char>(at)) != end && s.size() < 0x10000u; ++at) s += c;
    return s;
}

void Dos::fail(uint16_t error) {
    _last_error = error;
    set16(_g->rax, error);
    set_flag(kEflagsCf, true);
}

// --- INT 21h ---

void Dos::rom_call(uint32_t at) {
    if (at - Xms::kEntry < Xms::kEntryBytes) {
        _xms.call(*_g);
        uint64_t gpa = 0, bytes = 0;
        if (_vm.software() && _xms.take_dirty(gpa, bytes)) _machine->cpu(0).interpreter().jit().invalidate_range(gpa, bytes);
    } else if (at - Ems::kVcpiEntry < Ems::kVcpiEntryBytes) {
        _ems.call(*_g);
        uint64_t gpa = 0, bytes = 0;
        if (_vm.software() && _ems.take_dirty(gpa, bytes)) _machine->cpu(0).interpreter().jit().invalidate_range(gpa, bytes);
    }
}

void Dos::dos(uint32_t vector) {
    switch (vector) {
    case 0x00:
    case 0x02:
    case 0x06: {
        const uint32_t sp = linear(_g->ss.selector, _g->rsp);
        _console.flush();
        const uint16_t ip = _vm.get<uint16_t>(sp), cs = _vm.get<uint16_t>(sp + 2u);
        fprintf(stderr, "\r\nvrtl: %s at %04X:%04X:", vector == 6 ? "invalid instruction" : vector ? "floating-point error" : "division error", cs, ip);
        constexpr uint32_t kShown = 8;
        for (uint32_t i = 0; i < kShown; ++i) fprintf(stderr, " %02X", _vm.get<uint8_t>(linear(cs, ip + i)));
        fputs("\r\n", stderr);
        return end(255, 2);
    }
    case Ems::kVector:
        if (_ems.installed()) {
            _ems.call(*_g);
            uint64_t gpa = 0, bytes = 0;
            if (_vm.software() && _ems.take_dirty(gpa, bytes)) _machine->cpu(0).interpreter().jit().invalidate_range(gpa, bytes);
        }
        return;
    case 0x20: return end(0, 0);
    case 0x21: return remember(), int21();
    case 0x23: return end(0, 1);
    case 0x24: return set_low(_g->rax, 3); // fail
    case 0x27: return end(0, 3, static_cast<uint32_t>((_g->rdx & 0xFFFFu) + 15u) / 16u);
    case 0x28: { // DOS Idle
        uint16_t code = 0;
        if (_machine && !_machine->pic_pending() && _input_at >= _input.size() && !key(false, code)) _machine->wait();
        return;
    }
    case 0x29: return put_char(al());
    case 0x2F: {
        const uint16_t ax = static_cast<uint16_t>(_g->rax);
        if (ax == 0x1680) { // release VM time-slice
            set_low(_g->rax, 0);
            uint16_t code = 0;
            if (_machine && !_machine->pic_pending() && _input_at >= _input.size() && !key(false, code)) _machine->wait();
            return;
        }
        if (ax == 0x1A00) return set_low(_g->rax, 0xFF); // ANSI.SYS installed
        if (ax == 0x1687 && _dpmi.installed()) _dpmi.describe(*_g);
        else if (!mscdex()) (void)_xms.multiplex(*_g);
        return;
    }
    default: return;
    }
}

void Dos::int21() {
    const uint32_t ds_dx = linear(_g->ds.selector, _g->rdx);
    const uint16_t bx = static_cast<uint16_t>(_g->rbx), cx = static_cast<uint16_t>(_g->rcx), dx = static_cast<uint16_t>(_g->rdx);
    uint16_t largest = 0, handle = 0;
    switch (ah()) {
    case 0x00: return end(0, 0);
    case 0x01:
    case 0x07:
    case 0x08: {
        uint8_t c = 0;
        if (!read_char(c)) return;
        if (ah() == 0x01) echo(c);
        return set_low(_g->rax, c);
    }
    case 0x02: return put_char(static_cast<uint8_t>(dx)), set_low(_g->rax, dx);
    case 0x06: {
        if (static_cast<uint8_t>(dx) != 0xFF) return put_char(static_cast<uint8_t>(dx)), set_low(_g->rax, dx);
        uint16_t code = 0;
        const bool any = !_console.is_terminal() || _input_at < _input.size() || key(false, code);
        uint8_t c = 0;
        if (any && !read_char(c)) return;
        set_low(_g->rax, c);
        return set_flag(kEflagsZf, !any);
    }
    case 0x09:
        for (const char c : text(ds_dx, '$')) put_char(static_cast<uint8_t>(c));
        return set_low(_g->rax, '$');
    case 0x0A: return read_line();
    case 0x0B: {
        uint16_t code = 0;
        return set_low(_g->rax, !_console.is_terminal() || _input_at < _input.size() || key(false, code) ? 0xFF : 0);
    }
    case 0x0C: { // empties the buffer, then one of the inputs
        const uint8_t next = al();
        uint16_t code = 0;
        while (_console.is_terminal() && key(true, code)) {}
        _input.clear(), _input_at = 0;
        _vm.put(linear(kDosData, kFastKeySlow), static_cast<uint8_t>(_console.is_terminal() ? 0u : 1u));
        if (next != 0x01 && next != 0x06 && next != 0x07 && next != 0x08 && next != 0x0A) return;
        set_high(_g->rax, next); // waiting comes back as this function
        return int21();
    }
    case 0x0D: return;
    case 0x0E: {
        const uint8_t d = static_cast<uint8_t>(dx);
        if (d < 26 && _drives[d].mounted) _cur_drive = d;
        return set_low(_g->rax, 26); // LASTDRIVE=Z
    }
    case 0x19: return set_low(_g->rax, _cur_drive);
    case 0x1A:
        _dta[0] = _g->ds.selector, _dta[1] = dx;
        return;
    case 0x1B: // Get allocation information for the default or specified drive
    case 0x1C: {
        const uint8_t dl = ah() == 0x1B ? 0 : static_cast<uint8_t>(dx);
        const uint8_t d = dl ? static_cast<uint8_t>(dl - 1u) : _cur_drive;
        if (d >= 26 || !_drives[d].mounted) return set_low(_g->rax, 0xFF);
        _vm.put(linear(kDosData, kMediaId), static_cast<uint8_t>(d < 2 ? 0xF0 : 0xF8));
        set_seg(_g->ds, kDosData), set16(_g->rbx, kMediaId);
        return set_low(_g->rax, 64), set16(_g->rcx, 512), set16(_g->rdx, 0xFFFE); // same geometry as AH=36h
    }
    case 0x25: {
        const uint16_t to[2] = {dx, _g->ds.selector};
        _vm.put(al() * 4u, to);
        return;
    }
    case 0x26: return make_psp(dx, _psp, _vm.get<uint16_t>(linear(_psp, kPspTop)));
    case 0x29: return parse_name();
    case 0x0F: case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17: case 0x21: case 0x22: case 0x23: case 0x24: case 0x27: case 0x28: return fcb();
    case 0x2A:
    case 0x2C: {
        timespec now{};
        clock_gettime(CLOCK_REALTIME, &now);
        tm t{};
        localtime_r(&now.tv_sec, &t);
        if (ah() == 0x2A) {
            set16(_g->rcx, static_cast<uint32_t>(t.tm_year + 1900));
            set16(_g->rdx, static_cast<uint32_t>((t.tm_mon + 1) << 8 | t.tm_mday));
            return set_low(_g->rax, static_cast<uint32_t>(t.tm_wday));
        }
        set16(_g->rcx, static_cast<uint32_t>(t.tm_hour << 8 | t.tm_min));
        return set16(_g->rdx, static_cast<uint32_t>(t.tm_sec << 8 | now.tv_nsec / 10'000'000));
    }
    case 0x2B:
    case 0x2D: return set_low(_g->rax, 0xFF); // the clock is the host's
    case 0x2E: return;
    case 0x2F: return set_seg(_g->es, _dta[0]), set16(_g->rbx, _dta[1]);
    case 0x30: return set16(_g->rax, 0x0005), set16(_g->rbx, 0), set16(_g->rcx, 0); // DOS 5.0
    case 0x31: return end(al(), 3, dx > 6u ? dx : 6u);
    case 0x33:
        if (al() == 0x00) set_low(_g->rdx, 0);
        if (al() == 0x05) set_low(_g->rdx, 3); // boot drive
        if (al() == 0x06) set16(_g->rbx, 0x0005), set16(_g->rdx, 0);
        return;
    case 0x34: return set_seg(_g->es, kDosData), set16(_g->rbx, kInDos);
    case 0x35: return set_seg(_g->es, _vm.get<uint16_t>(al() * 4u + 2u)), set16(_g->rbx, _vm.get<uint16_t>(al() * 4u));
    case 0x36: { // 32 KiB clusters, 1 GiB free of 2 GiB: what DOS can tell
        const uint8_t dl = static_cast<uint8_t>(dx);
        const uint8_t d = dl ? static_cast<uint8_t>(dl - 1u) : _cur_drive;
        if (d >= 26 || !_drives[d].mounted) return set16(_g->rax, 0xFFFF);
        return set16(_g->rax, 64), set16(_g->rbx, _drives[d].read_only ? 0u : 0x7FFFu), set16(_g->rcx, 512), set16(_g->rdx, 0xFFFE);
    }
    case 0x37:
        if (al() == 0) set_low(_g->rdx, '/');
        return set_low(_g->rax, 0);
    case 0x38: {
        if (dx == 0xFFFF) return set_flag(kEflagsCf, false);
        const uint8_t* const country = _vm.at(linear(kDosData, kCountry), kCountryBytes);
        if (!country || !_vm.copy_to(ds_dx, country, kCountryBytes)) return fail(kDenied);
        set16(_g->rbx, 1);
        return result(1);
    }
    case 0x48: {
        const uint16_t segment = allocate(bx, _psp, largest);
        if (segment) return result(segment);
        set16(_g->rbx, largest);
        return fail(kNoMemory);
    }
    case 0x49: return answer(release(_g->es.selector));
    case 0x4A: {
        const uint16_t error = resize(_g->es.selector, bx, largest);
        if (error) set16(_g->rbx, largest);
        return answer(error);
    }
    case 0x4B: {
        const uint32_t block = linear(_g->es.selector, bx);
        const std::string path = text(ds_dx);
        if (al() == 3) return answer(overlay(path, _vm.get<uint16_t>(block), _vm.get<uint16_t>(block + 2u)));
        if (al() > 1) return fail(kBadFunction);
        const uint32_t tail = linear(_vm.get<uint16_t>(block + 4u), _vm.get<uint16_t>(block + 2u));
        std::string arguments;
        for (uint32_t i = 0, n = _vm.get<uint8_t>(tail); i < n; ++i) arguments += _vm.get<char>(tail + 1u + i);
        const uint32_t names[2] = {_vm.get<uint32_t>(block + 6u), _vm.get<uint32_t>(block + 10u)};
        if (const uint16_t error = execute(path, _vm.get<uint16_t>(block), arguments, al() == 0, block)) return fail(error);
        for (uint32_t i = 0; i < 2; ++i) { // the file names of its first arguments
            const uint8_t* from = _vm.at(linear(static_cast<uint16_t>(names[i] >> 16), names[i]), 16);
            if (from) _vm.copy_to(linear(_psp, 0x5Cu + i * 16u), from, 16);
        }
        return al() == 1 ? set_flag(kEflagsCf, false) : void();
    }
    case 0x4C: return end(al(), 0);
    case 0x4D: return result(_child_code), void(_child_code = 0);
    case 0x50: _psp = bx; return;
    case 0x51:
    case 0x62: return set16(_g->rbx, _psp);
    case 0x52: return set_seg(_g->es, kDosData), set16(_g->rbx, kLists);
    case 0x58:
        if (al() == 0) return result(_strategy);
        if (al() == 1) return _strategy = bx, set_flag(kEflagsCf, false);
        if (al() == 2) return result(_umb_link ? 1 : 0);
        if (al() == 3) return _umb_link = bx != 0, set_flag(kEflagsCf, false);
        return fail(kBadFunction);
    case 0x59:
        set16(_g->rax, _last_error);
        set16(_g->rbx, _last_error == kNoFile || _last_error == kNoPath ? 0x0803 : 0x0D04); // not found: ask again; unknown: give up
        return set16(_g->rcx, 0x0200);
    case 0x39:
    case 0x3A:
    case 0x3B:
    case 0x41:
    case 0x43:
    case 0x56: {
        struct FdGuard {
            int fd = -1;
            ~FdGuard() {
                if (fd >= 0) close(fd);
            }
        };
        const std::string name = text(ds_dx);
        std::string canon;
        uint8_t drv = _cur_drive;
        if (!canonical(name, canon, &drv)) return fail(kNoPath);
        if (ah() == 0x3B) {
            if (_drives[drv].iso_fd >= 0) {
                uint32_t lba = 0, sz = 0;
                bool is_dir = false;
                if (!iso_lookup(drv, canon, lba, sz, is_dir) || !is_dir) return fail(kNoPath);
                _drives[drv].cwd = canon;
                return set_flag(kEflagsCf, false);
            }
            int dir_fd = -1;
            if (const uint16_t error = resolve_dir_fd(drv, canon, dir_fd)) return fail(error == kNoFile ? kNoPath : error);
            close(dir_fd);
            _drives[drv].cwd = canon;
            return set_flag(kEflagsCf, false);
        }
        if (ah() == 0x43 && _drives[drv].iso_fd >= 0) {
            uint32_t lba = 0, sz = 0;
            bool is_dir = false;
            if (!iso_lookup(drv, canon, lba, sz, is_dir)) return fail(kNoFile);
            if (al() != 0) return fail(kDenied);
            const uint16_t attr = is_dir ? 0x11u : 0x21u;
            return set16(_g->rcx, attr), result(attr);
        }
        if (_drives[drv].read_only && (ah() != 0x43 || al() != 0)) return fail(kDenied);
        if (_drives[drv].iso_fd >= 0) return fail(kDenied);
#if defined(__linux__)
        if (ah() == 0x43 && canon == "\\") {
            struct stat st{};
            if (fstat(_drives[drv].dir_fd, &st) != 0) return fail(dos_error());
            const uint16_t attributes = static_cast<uint16_t>(0x10u | ((st.st_mode & 0200u) && !_drives[drv].read_only ? 0u : 1u));
            if (al() == 0) return set16(_g->rcx, attributes), result(attributes);
            return fail(al() != 1 ? kBadFunction : kDenied);
        }
        if (canon == "\\") return fail(kDenied);
        FdGuard parent;
        std::string leaf;
        if (const uint16_t error = resolve_parent_fd(drv, canon, parent.fd, leaf, ah() == 0x39)) return fail(error);
        if (ah() == 0x43) {
            struct stat st{};
            if (fstatat(parent.fd, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) return fail(dos_error());
            if (S_ISLNK(st.st_mode)) return fail(kDenied);
            const uint16_t attributes = static_cast<uint16_t>((S_ISDIR(st.st_mode) ? 0x10u : 0x20u) | ((st.st_mode & 0200u) && !_drives[drv].read_only ? 0u : 1u));
            if (al() == 0) return set16(_g->rcx, attributes), result(attributes);
            if (al() != 1) return fail(kBadFunction);
            const mode_t mode = cx & 1u ? st.st_mode & ~0222u : st.st_mode | 0200u;
            if (mode == st.st_mode) return answer(kOk);
            const int fd = openat(parent.fd, leaf.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | (S_ISDIR(st.st_mode) ? O_DIRECTORY : O_NONBLOCK));
            if (fd >= 0) {
                const int rc = fchmod(fd, mode & 07777u);
                const int saved = errno;
                close(fd);
                errno = saved;
                return answer(rc == 0 ? kOk : dos_error());
            }
            if (errno == EACCES) {
                struct stat st2{};
                if (fstatat(parent.fd, leaf.c_str(), &st2, AT_SYMLINK_NOFOLLOW) != 0 || S_ISLNK(st2.st_mode)) return fail(kDenied);
                return answer(fchmodat(parent.fd, leaf.c_str(), mode & 07777u, 0) == 0 ? kOk : dos_error());
            }
            return fail(dos_error());
        }
        if (ah() == 0x56) {
            struct stat st{};
            if (fstatat(parent.fd, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) return fail(dos_error());
            if (S_ISLNK(st.st_mode)) return fail(kDenied);
            std::string to_canon;
            uint8_t to_drv = _cur_drive;
            if (!canonical(text(linear(_g->es.selector, _g->rdi)), to_canon, &to_drv)) return fail(kNoPath);
            if (to_drv != drv || _drives[to_drv].read_only || to_canon == "\\") return fail(kDenied);
            FdGuard to_parent;
            std::string to_leaf;
            if (const uint16_t error = resolve_parent_fd(to_drv, to_canon, to_parent.fd, to_leaf, true)) return fail(error);
            if (fstatat(to_parent.fd, to_leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) return fail(kDenied);
            return answer(renameat(parent.fd, leaf.c_str(), to_parent.fd, to_leaf.c_str()) == 0 ? kOk : dos_error());
        }
        struct stat st{};
        const bool exists = fstatat(parent.fd, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0;
        if (exists && S_ISLNK(st.st_mode)) return fail(kDenied);
        const bool is_dir = exists && S_ISDIR(st.st_mode);
        if (ah() == 0x41 && is_dir) return fail(kDenied);
        if (ah() == 0x3A && !is_dir) return fail(kNoPath);
        return answer((ah() == 0x39 ? mkdirat(parent.fd, leaf.c_str(), 0777) : unlinkat(parent.fd, leaf.c_str(), ah() == 0x3A ? AT_REMOVEDIR : 0)) == 0 ? kOk : dos_error());
#else
        std::string path, to;
        if (canon != "\\") {
            FdGuard parent;
            std::string leaf;
            if (const uint16_t error = resolve_parent_fd(drv, canon, parent.fd, leaf, ah() == 0x39)) return fail(error);
        }
        if (const uint16_t error = host_path(name, path, ah() == 0x39, &drv)) return fail(error);
        if (ah() == 0x43) {
            struct stat st{};
            if (lstat(path.c_str(), &st) != 0) return fail(dos_error());
            if (S_ISLNK(st.st_mode)) return fail(kDenied);
            const uint16_t attributes = static_cast<uint16_t>((S_ISDIR(st.st_mode) ? 0x10u : 0x20u) | ((st.st_mode & 0200u) && !_drives[drv].read_only ? 0u : 1u));
            if (al() == 0) return set16(_g->rcx, attributes), result(attributes);
            if (al() != 1) return fail(kBadFunction);
            if (path == _drives[drv].root) return fail(kDenied);
            const mode_t mode = cx & 1u ? st.st_mode & ~0222u : st.st_mode | 0200u;
            if (mode == st.st_mode) return answer(kOk);
            if (S_ISREG(st.st_mode)) {
                uint16_t err = kOk;
                const int fd = open_host(path, O_RDONLY | O_NONBLOCK, err, drv);
                if (fd < 0) return fail(err);
                const int rc = fchmod(fd, mode & 07777u);
                const int saved = errno;
                close(fd);
                errno = saved;
                return answer(rc == 0 ? kOk : dos_error());
            }
            return answer(chmod(path.c_str(), mode & 07777u) == 0 ? kOk : dos_error());
        }
        if (path == _drives[drv].root) return fail(kDenied);
        if (ah() == 0x56) {
            struct stat st{};
            if (lstat(path.c_str(), &st) != 0) return fail(dos_error());
            if (S_ISLNK(st.st_mode)) return fail(kDenied);
            std::string to_canon;
            uint8_t to_drv = _cur_drive;
            const std::string to_name = text(linear(_g->es.selector, _g->rdi));
            if (!canonical(to_name, to_canon, &to_drv)) return fail(kNoPath);
            if (to_drv != drv || _drives[to_drv].read_only || to_canon == "\\") return fail(kDenied);
            FdGuard to_parent;
            std::string to_leaf;
            if (const uint16_t error = resolve_parent_fd(to_drv, to_canon, to_parent.fd, to_leaf, true)) return fail(error);
            if (const uint16_t error = host_path(to_name, to, true, &to_drv)) return fail(error);
            if (to == _drives[to_drv].root || lstat(to.c_str(), &st) == 0) return fail(kDenied);
            return answer(rename(path.c_str(), to.c_str()) == 0 ? kOk : dos_error());
        }
        struct stat st{};
        const bool exists = lstat(path.c_str(), &st) == 0;
        if (exists && S_ISLNK(st.st_mode)) return fail(kDenied);
        const bool is_dir = exists && S_ISDIR(st.st_mode);
        if (ah() == 0x41 && is_dir) return fail(kDenied);
        if (ah() == 0x3A && !is_dir) return fail(kNoPath);
        return answer((ah() == 0x39 ? mkdir(path.c_str(), 0777) : ah() == 0x3A ? rmdir(path.c_str()) : unlink(path.c_str())) == 0 ? kOk : dos_error());
#endif
    }
    case 0x3C:
    case 0x5B: {
        const uint16_t error = open_file(text(ds_dx), 2, O_CREAT | (ah() == 0x5B ? O_EXCL : O_TRUNC), handle);
        return error ? fail(error) : result(handle);
    }
    case 0x5A: { // a name of its own in a directory
        std::string name = text(ds_dx);
        if (!name.empty() && name.back() != '\\' && name.back() != '/') name += '\\';
        const size_t at = name.size();
        uint16_t error = kExists;
        uint32_t n = static_cast<uint32_t>(now_ns() >> 10);
        for (uint32_t tries = 0; error == kExists && tries < 4096u; ++n, ++tries) {
            char unique[16];
            snprintf(unique, sizeof(unique), "%08X", static_cast<unsigned>(n));
            name.replace(at, std::string::npos, unique);
            error = open_file(name, 2, O_CREAT | O_EXCL, handle);
        }
        if (error) return fail(error);
        if (!_vm.copy_to(ds_dx, name.c_str(), name.size() + 1u)) {
            close_handle(handle);
            return fail(kDenied);
        }
        return result(handle);
    }
    case 0x3D: {
        const uint16_t error = open_file(text(ds_dx), al() & 7u, 0, handle);
        return error ? fail(error) : result(handle);
    }
    case 0x6C: return extended_open();
    case 0x3E: return answer(close_handle(bx));
    case 0x3F: return read_file();
    case 0x40: return write_file();
    case 0x42: {
        File* f = file(bx);
        if (!f) return fail(kBadHandle);
        if (al() > 2) return fail(kBadFunction);
        const uint32_t offset = static_cast<uint32_t>(cx) << 16 | dx;
        off_t at = 0;
        if (f->kind == File::kHost) {
            at = lseek(f->fd, al() ? static_cast<off_t>(static_cast<int32_t>(offset)) : static_cast<off_t>(offset), al() == 0 ? SEEK_SET : al() == 1 ? SEEK_CUR : SEEK_END);
            if (at < 0) return fail(kBadFunction);
        } else if (f->kind == File::kIso) {
            int64_t next = al() == 0 ? static_cast<int64_t>(offset) : al() == 1 ? static_cast<int64_t>(f->iso_pos) + static_cast<int32_t>(offset) : static_cast<int64_t>(f->iso_size) + static_cast<int32_t>(offset);
            if (next < 0) return fail(kBadFunction);
            f->iso_pos = static_cast<uint32_t>(next);
            at = static_cast<off_t>(f->iso_pos);
        }
        set16(_g->rdx, static_cast<uint32_t>(at) >> 16);
        return result(static_cast<uint16_t>(at));
    }
    case 0x44: return device_control();
    case 0x45: {
        uint32_t at = 0;
        if (!file(bx)) return fail(kBadHandle);
        jft(_psp, at);
        const uint8_t index = _vm.get<uint8_t>(at + bx);
        const uint16_t error = new_handle(index, handle);
        if (error) return fail(error);
        ++_files[index].refs;
        return result(handle);
    }
    case 0x46: {
        uint32_t at = 0;
        if (!file(bx) || cx >= jft(_psp, at)) return fail(kBadHandle);
        const uint8_t index = _vm.get<uint8_t>(at + bx);
        if (cx == bx) return set_flag(kEflagsCf, false);
        ++_files[index].refs;
        close_handle(cx);
        _vm.put(at + cx, index);
        return set_flag(kEflagsCf, false);
    }
    case 0x47: {
        const uint8_t dl = static_cast<uint8_t>(dx);
        const uint8_t d = dl ? static_cast<uint8_t>(dl - 1u) : _cur_drive;
        if (d >= 26 || !_drives[d].mounted) return fail(kBadDrive);
        const std::string& cwd = _drives[d].cwd;
        if (!_vm.copy_to(linear(_g->ds.selector, _g->rsi), cwd.c_str() + 1, cwd.size())) return fail(kDenied);
        return result(0x0100);
    }
    case 0x4E: return answer(find(true));
    case 0x4F: return answer(find(false));
    case 0x57: return file_time();
    case 0x5C: return set_flag(kEflagsCf, false); // nobody else is here to lock out
    case 0x60: {
        std::string name;
        uint8_t d = _cur_drive;
        if (!canonical(text(linear(_g->ds.selector, _g->rsi)), name, &d)) return fail(kNoPath);
        name = std::string(1, static_cast<char>('A' + d)) + ":" + name;
        if (!_vm.copy_to(linear(_g->es.selector, _g->rdi), name.c_str(), name.size() + 1u)) return fail(kDenied);
        return set_flag(kEflagsCf, false);
    }
    case 0x55:
        make_psp(dx, _psp, static_cast<uint16_t>(_g->rsi));
        _psp = dx;
        return;
    case 0x63:
        if (al() == 0) set_seg(_g->ds, kDosData), set16(_g->rsi, kNoLeadBytes + 2u);
        return set_low(_g->rax, 0);
    case 0x65: return national();
    case 0x69: { // the serial number of a drive
        struct [[gnu::packed]] {
            uint16_t level;
            uint32_t serial;
            char label[11], type[8];
        } constexpr kInfo{0, 0, {'N', 'O', ' ', 'N', 'A', 'M', 'E', ' ', ' ', ' ', ' '}, {'F', 'A', 'T', '1', '6', ' ', ' ', ' '}};
        if (al() != 0 || !_vm.at(ds_dx, sizeof(kInfo))) return fail(kBadFunction);
        _vm.put(ds_dx, kInfo);
        return set_flag(kEflagsCf, false);
    }
    case 0x71: return long_names();
    case 0x67: { // a larger table of handles
        uint32_t at = 0;
        const uint16_t n = jft(_psp, at);
        if (bx <= n) return set_flag(kEflagsCf, false);
        const uint16_t segment = allocate((bx + 15u) / 16u, _psp, largest);
        if (!segment) return fail(kNoMemory);
        const uint32_t to = linear(segment, 0);
        for (uint32_t i = 0; i < bx; ++i) _vm.put(to + i, i < n ? _vm.get<uint8_t>(at + i) : static_cast<uint8_t>(0xFF));
        const uint16_t table[2] = {0, segment};
        _vm.put(linear(_psp, kPspCount), bx), _vm.put(linear(_psp, kPspTable), table);
        return set_flag(kEflagsCf, false);
    }
    case 0x68: return answer(file(bx) ? kOk : kBadHandle);
    default:
        _console.flush();
        fprintf(stderr, "\r\nvrtl: DOS function %02Xh is not implemented\r\n", ah());
        set_low(_g->rax, 0);
        return fail(kBadFunction);
    }
}

} // namespace vrtl
