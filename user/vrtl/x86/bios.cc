// vrtl: the BIOS of real-mode programs: start, services, clock and memory
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "bios_data.h"
#include "dos.h"

#include "hw/i8259.h"
#include "hw/x86_regs.h"
#include "libc/string.h"
#include "libc/time.h"

namespace vrtl {

using namespace hw;

static uint8_t bcd(int n) { return static_cast<uint8_t>(n / 10 << 4 | n % 10); }

void Bios::install(Machine& machine) {
    _machine = &machine;
    for (uint32_t v = 0; v < kVectors; ++v) {
        const uint8_t stub[kStub] = {0xE6, kFirmwarePort, 0xCF, 0xFB, 0xF4, 0xEB, 0xF9, 0x90}; // OUT; IRET; and to wait: STI; HLT; JMP to the OUT
        _vm.put(linear(kRom, v * kStub), stub);
        const bool master = v >= 0x08 && v < 0x10, slave = v >= 0x70 && v < 0x78;
        const uint32_t handler = v == 0x08 ? kTimer : v == 0x09 ? kKeyboard : v == 0x70 ? kRtcHandler : v == 0x75 ? kFpu : master ? kMasterEoi : kSlaveEoi;
        const uint16_t to[2] = {static_cast<uint16_t>(master || slave ? kHandlers + handler * kHandler : v * kStub), kRom};
        _vm.put(v * 4u, to);
    }
    const uint8_t handlers[][kHandler] = {
        {0xE6, kFirmwarePort, 0xCD, 0x1C, 0x50, 0xB0, 0x20, 0xE6, 0x20, 0x58, 0xCF}, // OUT; INT 1Ch; PUSH AX; MOV AL,20h; OUT 20h,AL; POP AX; IRET
        {0xE6, kFirmwarePort, 0x50, 0xB0, 0x20, 0xE6, 0x20, 0x58, 0xCF},
        {0x50, 0xB0, 0x20, 0xE6, 0x20, 0x58, 0xCF},
        {0x50, 0xB0, 0x20, 0xE6, 0xA0, 0xE6, 0x20, 0x58, 0xCF},
        {0x50, 0xB0, 0x20, 0xE6, 0xF0, 0xE6, 0xA0, 0xE6, 0x20, 0x58, 0xCD, 0x02, 0xCF}, // as an NMI
        {0x50, 0xB0, 0x0C, 0xE6, 0x70, 0xE4, 0x71, 0xB0, 0x20, 0xE6, 0xA0, 0xE6, 0x20, 0x58, 0xCF}, // RTC IRQ 8: read CMOS 0Ch + EOI
    };
    _vm.put(linear(kRom, kHandlers), handlers);
    // Default INT 1Ch does nothing: plain IRET avoids a VM exit on every timer tick when unhooked.
    _vm.put(linear(kRom, 0x1Cu * kStub), static_cast<uint8_t>(0xCF));
    // In-guest real-mode ROM fast paths for high-frequency polling BIOS/DOS calls (0 VM exits).
    // INT 16h: AH=01/11 (peek BDA kHead/kTail), AH=02/12 (read BDA kShift); else JMP to 0x00B0.
    static constexpr uint8_t fast16[] = {
        0x80, 0xFC, 0x01, 0x74, 0x12,       // cmp ah, 0x01; je .peek (0x17)
        0x80, 0xFC, 0x11, 0x74, 0x0D,       // cmp ah, 0x11; je .peek (0x17)
        0x80, 0xFC, 0x02, 0x74, 0x2E,       // cmp ah, 0x02; je .shift (0x3D)
        0x80, 0xFC, 0x12, 0x74, 0x29,       // cmp ah, 0x12; je .shift (0x3D)
        0xE9, 0x99, 0xF6,                   // jmp 0x00B0 (0x0A17 + 0xF699 = 0x00B0)
        // .peek (0x17):
        0x55, 0x89, 0xE5, 0x1E, 0x53,       // push bp; mov bp, sp; push ds; push bx
        0xBB, 0x40, 0x00, 0x8E, 0xDB,       // mov bx, 0x0040; mov ds, bx
        0x8B, 0x1E, 0x1A, 0x00,             // mov bx, [0x001A] (kHead)
        0x3B, 0x1E, 0x1C, 0x00,             // cmp bx, [0x001C] (kTail)
        0x74, 0x0A,                         // je .empty (0x35)
        0x8B, 0x07,                         // mov ax, [bx]
        0x83, 0x66, 0x06, 0xBF,             // and word [bp+6], ~0x40 (clear ZF)
        0x5B, 0x1F, 0x5D, 0xCF,             // pop bx; pop ds; pop bp; iret
        // .empty (0x35):
        0x83, 0x4E, 0x06, 0x40,             // or word [bp+6], 0x40 (set ZF)
        0x5B, 0x1F, 0x5D, 0xCF,             // pop bx; pop ds; pop bp; iret
        // .shift (0x3D):
        0x1E, 0x53, 0xBB, 0x40, 0x00, 0x8E, 0xDB, // push ds; push bx; mov bx, 0x0040; mov ds, bx
        0xA0, 0x17, 0x00,                   // mov al, [0x0017] (kShift)
        0x5B, 0x1F, 0xCF,                   // pop bx; pop ds; iret
    };
    static constexpr uint8_t fast1a[] = {
        0x80, 0xFC, 0x00, 0x74, 0x03,       // cmp ah, 0x00; je +3
        0xE9, 0x68, 0xF6,                   // jmp 0x00D0 (0x0A68 + 0xF668 = 0x00D0)
        0x55, 0x89, 0xE5, 0x1E, 0x53,       // push bp; mov bp, sp; push ds; push bx
        0xBB, 0x40, 0x00, 0x8E, 0xDB,       // mov bx, 0x0040; mov ds, bx
        0x8B, 0x16, 0x6C, 0x00,             // mov dx, [0x006C] (kTicks lo)
        0x8B, 0x0E, 0x6E, 0x00,             // mov cx, [0x006E] (kTicks hi)
        0x30, 0xC0,                         // xor al, al
        0x83, 0x66, 0x06, 0xFE,             // and word [bp+6], ~0x01 (clear CF)
        0x5B, 0x1F, 0x5D, 0xCF,             // pop bx; pop ds; pop bp; iret
    };
    _vm.put(linear(kRom, kFastInt16), fast16);
    _vm.put(linear(kRom, kFastInt1A), fast1a);
    const uint16_t ivt16[2] = {kFastInt16, kRom}, ivt1a[2] = {kFastInt1A, kRom};
    _vm.put(0x16u * 4u, ivt16);
    _vm.put(0x1Au * 4u, ivt1a);
    memcpy(_vm.at(linear(kRom, kRomFont16), kFont16), g_font16, kFont16);
    memcpy(_vm.at(linear(kRom, kRomFont8), kFont8), g_font8, kFont8);
    const uint16_t upper[2] = {kRomFont8 + kFont8 / 2u, kRom};
    _vm.put(0x1F * 4u, upper);
    constexpr uint16_t kSysConfig = 0xE6F5;
    static constexpr uint8_t kSysConfigTable[10] = {0x08, 0x00, 0xFC, 0x01, 0x00, 0x70, 0x00, 0x00, 0x00, 0x00};
    _vm.put(linear(kRom, kSysConfig), kSysConfigTable);
    _vm.put(linear(kRom, 0xFE00), "BIOS (C) 1992 VRTL Virtual PC."); // classic ROM copyright string (expected by BIOS scanners e.g. SPEEDSYS)
    _vm.put(linear(kRom, 0xFFF5), "01/01/92"); // its zero falls onto the byte before the model
    _vm.put(linear(kRom, 0xFFFE), static_cast<uint8_t>(0xFC)); // AT

    uint16_t equip = 0x0022; // 80 columns, a coprocessor
    if (!_floppies.empty()) equip |= 0x0001u | static_cast<uint16_t>(((_floppies.size() - 1u) & 3u) << 6);
    set_bda(kEquipment, equip);
    set_bda(kMemory, static_cast<uint16_t>(640));
    set_bda(kHead, static_cast<uint16_t>(kKeys)), set_bda(kTail, static_cast<uint16_t>(kKeys));
    set_bda(kKeysStart, static_cast<uint16_t>(kKeys)), set_bda(kKeysStop, static_cast<uint16_t>(kKeysEnd));
    set_bda(kTicks, static_cast<uint32_t>(static_cast<uint64_t>(time(nullptr)) % 86400u * kTicksPerDay / 86400u));
    set_bda(kHardDisks, static_cast<uint8_t>(_disks.size()));
    install_video();
    _mouse.install();
    set_mode(3);
    machine.start_devices();
}

void Bios::set_flag(uint64_t flag, bool on) {
    const uint32_t at = linear(_g->ss.selector, _g->rsp + 4u); // behind the return address
    const uint16_t f = _vm.get<uint16_t>(at);
    _vm.put(at, static_cast<uint16_t>(on ? f | flag : f & ~flag));
}

void Bios::service(Machine& machine, abi::x86::VmRegs& regs) {
    const bool in_rom = (regs.cr0 & kCr0Pe) ? (regs.cs.base == (static_cast<uint64_t>(kRom) << 4)) : (regs.cs.selector == kRom);
    if (!in_rom) return;
    _machine = &machine, _g = &regs;
    const uint32_t at = static_cast<uint16_t>(regs.rip);
    auto dirty = [&] {
        if (_vm.software()) machine.cpu(0).interpreter().jit().invalidate_code();
    };
    if (at >= kRomEms) return rom_call(at);
    if (at >= kDpmiStubs) return dpmi((at - kDpmiStubs) / kDpmiStub);
    if (at >= kHandlers) {
        const uint32_t which = (at - kHandlers) / kHandler;
        if (which == kKeyboard) return keyboard_irq();
        if (which == kMouseHandler) return _mouse.interrupt(machine, regs);
        const uint32_t ticks = bda<uint32_t>(kTicks) + 1u;
        set_bda(kTicks, ticks < kTicksPerDay ? ticks : 0u);
        // DOS programs also use the BIOS floppy motor countdown as a tick timer.
        constexpr uint32_t kMotorTimeout = 0x40;
        if (const uint8_t remaining = bda<uint8_t>(kMotorTimeout)) set_bda(kMotorTimeout, static_cast<uint8_t>(remaining - 1u));
        constexpr uint32_t kDefault1c = (static_cast<uint32_t>(kRom) << 16) | (0x1Cu * kStub);
        if (which == kTimer && (at - kHandlers) % kHandler == 2u && !(regs.cr0 & kCr0Pe) && !takes(0x1Cu) &&
            _vm.get<uint32_t>(0x1Cu * 4u) == kDefault1c && _vm.get<uint8_t>(linear(kRom, 0x1Cu * kStub)) == 0xCFu) {
            uint32_t eoi = kPicEoi;
            machine.port_io(kPic1Cmd, false, 1u, eoi);
            regs.rip = kHandlers + kTimer * kHandler + 10u; // skip unhooked INT 1Ch + OUT 20h,AL -> IRET
        }
        return;
    }
    const uint32_t vector = at / kStub;
    switch (vector) {
    case 0x10: return video();
    case 0x11: return set16(regs.rax, bda<uint16_t>(kEquipment));
    case 0x12: return set16(regs.rax, bda<uint16_t>(kMemory));
    case 0x13: return disk();
    case Mouse::kVector: return _mouse.call(machine, regs);
    case 0x14: return set_high(regs.rax, 0x80); // timeout
    case 0x15: return system();
    case 0x16: {
        uint16_t code = 0;
        switch (ah() & 0xEFu) {
        case 0x00: return key(true, code) ? set16(regs.rax, code) : again();
        case 0x01: {
            const bool any = key(false, code);
            if (any) set16(regs.rax, code);
            return set_flag(kEflagsZf, !any);
        }
        case 0x02: return set_low(regs.rax, bda<uint8_t>(kShift));
        case 0x05: return push_key(static_cast<uint16_t>(regs.rcx)), set_low(regs.rax, 0);
        default: return;
        }
    }
    case 0x17: return set_high(regs.rax, 0x01); // no printer
    case 0x19: return machine.stop(Machine::Stop::kReset);
    case 0x1A: return clock();
    default: {
        const uint8_t fn = ah();
        dos(vector);
        if (vector == 0x21 && fn == 0x4B) dirty();
        return;
    }
    }
}

// --- Clock and system ---

void Bios::clock() {
    set_flag(kEflagsCf, false);
    switch (ah()) {
    case 0x00: {
        const uint32_t ticks = bda<uint32_t>(kTicks);
        set16(_g->rcx, ticks >> 16), set16(_g->rdx, ticks);
        return set_low(_g->rax, 0);
    }
    case 0x01: return set_bda(kTicks, static_cast<uint32_t>(_g->rcx << 16) | static_cast<uint16_t>(_g->rdx));
    case 0x02: {
        const time_t now = time(nullptr);
        tm t{};
        localtime_r(&now, &t);
        return set16(_g->rcx, static_cast<uint32_t>(bcd(t.tm_hour) << 8 | bcd(t.tm_min))), set16(_g->rdx, static_cast<uint32_t>(bcd(t.tm_sec) << 8));
    }
    case 0x04: {
        const time_t now = time(nullptr);
        tm t{};
        localtime_r(&now, &t);
        return set16(_g->rcx, static_cast<uint32_t>(bcd(19 + t.tm_year / 100) << 8 | bcd(t.tm_year % 100))), set16(_g->rdx, static_cast<uint32_t>(bcd(t.tm_mon + 1) << 8 | bcd(t.tm_mday)));
    }
    default: return set_flag(kEflagsCf, true);
    }
}

// INT 15h, AH=87h: words between any addresses, by the descriptors at ES:SI
void Bios::move_block() {
    const uint32_t gdt = linear(_g->es.selector, _g->rsi), n = static_cast<uint16_t>(_g->rcx) * 2u;
    auto base = [&](uint32_t at) { return (_vm.get<uint32_t>(at + 2u) & 0xFFFFFFu) | static_cast<uint32_t>(_vm.get<uint8_t>(at + 7u)) << 24; };
    const uint32_t dst_gpa = base(gdt + 0x18u);
    const uint8_t* from = _vm.at(base(gdt + 0x10u), n);
    uint8_t* to = _vm.at(dst_gpa, n);
    if (from && to) {
        memmove(to, from, n);
        if (_vm.software() && n) _machine->cpu(0).interpreter().jit().invalidate_range(dst_gpa, n);
    }
    set_high(_g->rax, from && to ? 0 : 1);
    set_flag(kEflagsCf, !from || !to);
}

void Bios::system() {
    const uint64_t above = _extended && _vm.ram_size() > 0x100000u ? (_vm.ram_size() - 0x100000u) >> 10 : 0; // KiB
    switch (ah()) {
    case 0x24: // A20 is always open
        if (al() == 2) set_low(_g->rax, 1);
        if (al() == 3) set16(_g->rbx, 3);
        set_high(_g->rax, 0);
        return set_flag(kEflagsCf, false);
    case 0x84: { // Gameport / analog joystick BIOS
        if (!_machine->gameport()) {
            set_high(_g->rax, 0x86u);
            return set_flag(kEflagsCf, true);
        }
        const uint16_t dx = static_cast<uint16_t>(_g->rdx);
        if (dx == 0) set_low(_g->rax, 0xF0u);
        else if (dx == 1) set16(_g->rax, 128u), set16(_g->rbx, 128u), set16(_g->rcx, 128u), set16(_g->rdx, 128u);
        else return set_flag(kEflagsCf, true);
        return set_flag(kEflagsCf, false);
    }
    case 0x86: {
        const uint64_t now = now_ns();
        if (!_wait_until) _wait_until = now + ((_g->rcx & 0xFFFFu) << 16 | (_g->rdx & 0xFFFFu)) * 1000u;
        if (now < _wait_until) return again();
        _wait_until = 0;
        return set_flag(kEflagsCf, false);
    }
    case 0x87: return move_block();
    case 0x88: return set16(_g->rax, static_cast<uint32_t>(above < 0xFC00u ? above : 0xFC00u)), set_flag(kEflagsCf, false);
    case 0xC0: { // Return System Configuration Parameters
        constexpr uint16_t kSysConfig = 0xE6F5;
        set_seg(_g->es, kRom);
        set16(_g->rbx, kSysConfig);
        set_high(_g->rax, 0);
        return set_flag(kEflagsCf, false);
    }
    case 0xE8:
        if (al() == 0x01) {
            const uint32_t low = static_cast<uint32_t>(above < 0x3C00u ? above : 0x3C00u), high = static_cast<uint32_t>((above - low) >> 6); // up to 16 MiB in KiB, the rest in 64 KiB
            set16(_g->rax, low), set16(_g->rcx, low), set16(_g->rbx, high), set16(_g->rdx, high);
            return set_flag(kEflagsCf, false);
        }
        if (al() == 0x20) { // Query System Address Map (E820h)
            constexpr uint32_t kSmap = 0x534D4150u;
            struct [[gnu::packed]] E820Entry {
                uint64_t base;
                uint64_t length;
                uint32_t type;
            };
            static_assert(sizeof(E820Entry) == 20);
            if (static_cast<uint32_t>(_g->rdx) != kSmap || static_cast<uint32_t>(_g->rcx) < sizeof(E820Entry)) {
                set_high(_g->rax, 0x86);
                return set_flag(kEflagsCf, true);
            }
            E820Entry entries[3] = {
                {0x00000000ull, 0x000A0000ull, 1u}, // 640 KiB conventional RAM
                {0x000F0000ull, 0x00010000ull, 2u}, // 64 KiB BIOS ROM
                {0x00100000ull, _vm.ram_size() > 0x100000ull ? _vm.ram_size() - 0x100000ull : 0ull, 1u},
            };
            const uint32_t count = _vm.ram_size() > 0x100000ull ? 3u : 2u;
            const uint32_t idx = static_cast<uint32_t>(_g->rbx);
            const uint32_t dst = linear(_g->es.selector, _g->rdi);
            if (idx >= count || !_vm.put(dst, entries[idx])) {
                set_high(_g->rax, 0x86);
                return set_flag(kEflagsCf, true);
            }
            _g->rax = kSmap;
            _g->rbx = idx + 1u < count ? idx + 1u : 0u;
            _g->rcx = sizeof(E820Entry);
            return set_flag(kEflagsCf, false);
        }
        [[fallthrough]];
    default:
        set_high(_g->rax, 0x86); // no such function
        return set_flag(kEflagsCf, true);
    }
}

} // namespace vrtl
