// vrtl: the BIOS: VBE 2.0, INT 10h with AH=4Fh
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "bios_data.h"
#include "dos.h"
#include "hw/vbe.h"
#include "libc/poll.h"
#include "libc/string.h"

#include <algorithm>

namespace vrtl {

using namespace hw;

// The ROM: what INT 10h, AH=1Bh points to, and behind it the pieces of VBE
constexpr uint32_t kOem = kRomVideo + 0x10, kWindowCode = kRomVideo + 0x20, kProtected = kRomVideo + 0x30, kModeList = kRomVideo + 0x60;

void Bios::install_video() {
    for (uint32_t c = 0; c < 256; ++c) _vm.copy_to(linear(kRom, kRomFont14 + c * 14u), g_font16 + c * 16u + kFont14Skip, 14);
    const uint8_t functions[16] = {0xFF, 0xE0, 0x0F, 0, 0, 0, 0, 7, 8, 2, 0xFF, 0x0E}; // modes, lines, 8 fonts of which 2 at once; the last byte is kRomNothing
    _vm.put(linear(kRom, kRomVideo), functions);
    _vm.put(linear(kRom, kOem), "vrtl VBE");
    const uint8_t window[] = {0xB8, 0x05, 0x4F, 0xCD, 0x10, 0xCB}; // MOV AX,4F05h; INT 10h; RETF
    _vm.put(linear(kRom, kWindowCode), window);
    // For protected mode: offsets of three functions and none of ports. PUSH EAX; MOV AL,function; OUT; POP EAX; RET
    const uint16_t table[4] = {8, 16, 24, 0};
    _vm.put(linear(kRom, kProtected), table);
    for (uint32_t i = 0; i < 3; ++i) {
        const uint8_t code[8] = {0x50, 0xB0, static_cast<uint8_t>(i == 0 ? 5 : i == 1 ? 7 : 9), 0xE6, kVideoPort, 0x58, 0xC3, 0x90};
        _vm.put(linear(kRom, kProtected + table[i]), code);
    }
    uint32_t count = 0;
    const VbeMode* const modes = Vbe::modes(count);
    for (uint32_t i = 0; i <= count; ++i) _vm.put(linear(kRom, kModeList + i * 2u), i < count ? modes[i].number : static_cast<uint16_t>(0xFFFF));
    set_bda(kVideoControl, static_cast<uint8_t>(0x60)), set_bda(kVideoSwitches, static_cast<uint8_t>(0xF9)), set_bda(kVideoLines, static_cast<uint8_t>(0x11)), set_bda(kDisplay, static_cast<uint8_t>(0x0B));
}

void Bios::vbe_info(uint32_t at) {
    const bool second = _vm.get<uint32_t>(at) == 0x32454256; // "VBE2"
    VbeInfo info{};
    memcpy(info.signature, "VESA", 4);
    info.version = 0x0200;
    info.oem[0] = static_cast<uint16_t>(kOem), info.oem[1] = kRom;
    info.capabilities = 1; // the DAC can have 8 bits
    // Keep the offset small for DOS clients that shift the entire far pointer right by 12 to obtain the segment base.
    info.modes[0] = kModeList & 15u, info.modes[1] = kRom + (kModeList >> 4);
    info.memory = static_cast<uint16_t>(_machine->vga().vbe().open(_vm) ? _machine->vga().vbe().bytes() / Vbe::kBank : 4u);
    if (second) {
        info.revision = 0x0100;
        memcpy(info.vendor, info.oem, sizeof(info.oem)), memcpy(info.product, info.oem, sizeof(info.oem)), memcpy(info.product_revision, info.oem, sizeof(info.oem));
    }
    const size_t copy_size = second ? sizeof(info) : offsetof(VbeInfo, revision);
    if (uint8_t* p = _vm.at(at, copy_size)) memcpy(p, &info, copy_size);
}

bool Bios::vbe_mode_info(uint32_t number, uint32_t at) {
    const VbeMode* const m = Vbe::find(number & kVbeModeNumber);
    if (!m) return false;
    Vbe& vbe = _machine->vga().vbe();
    const bool text = m->bits == VbeMode::kText, planes = m->bits == VbeMode::kPlanes, memory = vbe.open(_vm), fits = memory && vbe.fits(*m);
    VbeModeInfo i{};
    i.attributes = static_cast<uint16_t>((fits || !m->linear() ? kVbeSupported : 0) | kVbeInfo | kVbeText | kVbeColor | (text ? 0 : kVbeGraphics) | (m->linear() && vbe.address() ? kVbeLinear : 0));
    i.window_a = kVbeWindow;
    i.granularity = i.window_size = text ? 32 : 64;
    i.segment_a = text ? kText >> 4 : kGraphics >> 4;
    i.function[0] = static_cast<uint16_t>(kWindowCode), i.function[1] = kRom;
    i.pitch = static_cast<uint16_t>(text ? m->width * 2u : planes ? m->width / 8u : m->width * m->bytes());
    i.width = m->width, i.height = m->height;
    i.cell_width = 8, i.cell_height = text && m->height == 25 ? 16 : !text && m->height >= 400 ? 16 : 8;
    i.planes = text || planes ? 4 : 1, i.bits = text ? 4 : m->bits == 15 ? 16 : m->bits;
    i.banks = i.one = 1;
    i.model = text ? kVbeModelText : planes ? kVbeModelPlanes : m->bits == 8 ? kVbeModelPacked : kVbeModelDirect;
    if (m->linear() && fits) i.pages = static_cast<uint8_t>(std::min(vbe.bytes() / (uint32_t{i.pitch} * m->height) - 1u, 255u));
    if (m->bits == 15) i.red = {5, 10}, i.green = {5, 5}, i.blue = {5, 0}, i.rest = {1, 15};
    if (m->bits == 16) i.red = {5, 11}, i.green = {6, 5}, i.blue = {5, 0};
    if (m->bits >= 24) i.red = {8, 16}, i.green = {8, 8}, i.blue = {8, 0};
    if (m->bits == 32) i.rest = {8, 24};
    i.address = m->linear() ? static_cast<uint32_t>(vbe.address()) : 0;
    return _vm.put(at, i);
}

bool Bios::vbe_set_mode(uint32_t number) {
    const uint32_t n = number & kVbeModeNumber;
    const bool clear = !(number & kVbeModeKeep);
    if (n < 0x100) return set_mode(static_cast<uint8_t>(n | (clear ? 0 : 0x80u))), bda<uint8_t>(kMode) == (n & 0x7Fu);
    const VbeMode* const m = Vbe::find(n);
    Vga& vga = _machine->vga();
    if (!m || ((number & kVbeModeLinear) && (!m->linear() || !vga.vbe().open(_vm) || !vga.vbe().address())) || !vga.set_mode(_vm, *m)) return false;
    vga.set_bank(0);
    constexpr uint8_t kNumber = 0x6A; // of 102h, which is a mode of INT 10h, AH=00h too
    const bool text = m->bits == VbeMode::kText;
    const uint32_t char_height = text ? (m->height == 25 ? 16 : 8) : m->height >= 400 ? 16 : 8;
    enter_mode(kNumber, text ? Layout::kText : m->linear() ? Layout::kLinear : Layout::kPlanes, m->width, text ? m->height * char_height : m->height, char_height, clear);
    _vbe_mode = static_cast<uint16_t>(number & (kVbeModeNumber | kVbeModeLinear));
    return true;
}

bool Bios::vbe_window(bool wide) {
    Vga& vga = _machine->vga();
    const uint32_t bx = static_cast<uint16_t>(_g->rbx), banks = (_layout == Layout::kPlanes ? vga.plane_bytes() : vga.vbe().bytes()) / Vbe::kBank, dx = static_cast<uint16_t>(_g->rdx);
    if ((bx & 0xFFu) != 0 || (_layout != Layout::kLinear && _layout != Layout::kPlanes)) return false; // there is only window A
    if (bx >> 8 == 1 && !wide) return set16(_g->rdx, vga.bank()), true;
    if (bx >> 8 != 0 || dx >= banks) return false;
    vga.set_bank(dx);
    _machine->update_window();
    return true;
}

bool Bios::vbe_pitch() {
    Vga& vga = _machine->vga();
    Vbe& vbe = vga.vbe();
    const uint8_t bl = static_cast<uint8_t>(_g->rbx);
    const uint32_t cx = static_cast<uint16_t>(_g->rcx);
    if (bl > 3 || (_layout != Layout::kLinear && _layout != Layout::kPlanes)) return false;
    const bool planes = _layout == Layout::kPlanes;
    if ((!planes && !vbe.mode()) || !_height) return false;
    const uint32_t memory = planes ? vga.plane_bytes() : vbe.bytes(), most = planes ? 510 : std::min(memory / _height, 0xFFF8u) & ~7u;
    auto pixels = [&](uint32_t bytes) { return planes ? bytes * 8u : bytes / vbe.mode()->bytes(); };
    uint32_t pitch = planes ? vga.crtc(kVgaCrtcOffset) * 2u : vbe.pitch();
    if (bl == 0 || bl == 2) {
        const uint32_t bytes = bl == 2 ? cx : planes ? (cx + 7u) / 8u : cx * vbe.mode()->bytes();
        pitch = planes ? (bytes + 1u) & ~1u : (bytes + 3u) & ~3u;
        if (!pitch || (planes ? pitch < _width / 8u || pitch > most : !vbe.set_pitch(pitch))) return false;
        if (planes) vga.set_crtc(kVgaCrtcOffset, static_cast<uint8_t>(pitch / 2u));
    } else if (bl == 3) {
        pitch = most;
    }
    if (!pitch) return false;
    set16(_g->rbx, pitch), set16(_g->rcx, pixels(pitch)), set16(_g->rdx, std::min(memory / pitch, 0xFFFFu));
    return true;
}

bool Bios::vbe_start() {
    Vga& vga = _machine->vga();
    Vbe& vbe = vga.vbe();
    const uint8_t bl = static_cast<uint8_t>(_g->rbx);
    const uint32_t x = static_cast<uint16_t>(_g->rcx), y = static_cast<uint16_t>(_g->rdx);
    if ((bl & 0x7Fu) > 1 || (_layout != Layout::kLinear && _layout != Layout::kPlanes)) return false;
    const bool planes = _layout == Layout::kPlanes;
    if (!planes && !vbe.mode()) return false;
    const uint32_t pitch = planes ? vga.crtc(kVgaCrtcOffset) * 2u : vbe.pitch(), start = planes ? vga.start() : vbe.start();
    if (!pitch) return false;
    if ((bl & 0x7Fu) == 1) {
        set16(_g->rbx, 0), set16(_g->rdx, start / pitch);
        return set16(_g->rcx, planes ? start % pitch * 8u : start % pitch / vbe.mode()->bytes()), true;
    }
    if (planes) vga.set_start(y * pitch + x / 8u);
    else {
        const uint64_t off = uint64_t{y} * pitch + uint64_t{x} * vbe.mode()->bytes();
        if (off > vbe.bytes() || !vbe.set_start(static_cast<uint32_t>(off))) return false;
    }
    if (bl & 0x80u) wait_retrace();
    return true;
}

// Programs pace themselves by this.
void Bios::wait_retrace() {
    constexpr uint64_t kMaxWaitNs = 20'000'000, kSliceNs = 2'000'000;
    uint64_t now = now_ns(), until = _machine->vga().retrace(now);
    if (until <= now) return;
    if (until - now > kMaxWaitNs) until = now + kMaxWaitNs;
    while (now < until && !_machine->stopped()) {
        uint64_t due = kNever;
        if (_machine->tick(now, due)) break; // let pending IRQs run promptly
        const uint64_t target = std::min(until, std::min(due, now + kSliceNs));
        if (target < now + 1'000'000u) break;
        poll(nullptr, 0, static_cast<int>((target - now) / 1'000'000u));
        now = now_ns();
    }
}

// Entries of blue, green, red and an unused byte
void Bios::vbe_palette(uint32_t at) {
    Vga& vga = _machine->vga();
    const uint8_t mask = vga.dac_bits() == 8 ? 0xFF : 0x3F;
    const uint32_t first = static_cast<uint16_t>(_g->rdx), n = std::min(static_cast<uint32_t>(static_cast<uint16_t>(_g->rcx)), 256u);
    const bool get = (_g->rbx & 0x7Fu) == 1;
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t(&c)[3] = vga.dac(first + i);
        if (get) {
            const uint8_t e[4] = {c[2], c[1], c[0], 0};
            _vm.put(at + i * 4u, e);
        } else {
            const uint32_t e = _vm.get<uint32_t>(at + i * 4u);
            c[0] = static_cast<uint8_t>(e >> 16 & mask), c[1] = static_cast<uint8_t>(e >> 8 & mask), c[2] = static_cast<uint8_t>(e & mask);
        }
    }
}

bool Bios::vbe() {
    Vga& vga = _machine->vga();
    const uint32_t es_di = linear(_g->es.selector, _g->rdi);
    const uint8_t bl = static_cast<uint8_t>(_g->rbx), bh = static_cast<uint8_t>(_g->rbx >> 8);
    switch (al()) {
    case 0x00: return vbe_info(es_di), true;
    case 0x01: return vbe_mode_info(static_cast<uint32_t>(_g->rcx), es_di);
    case 0x02: return vbe_set_mode(static_cast<uint16_t>(_g->rbx));
    case 0x03: return set16(_g->rbx, _vbe_mode ? _vbe_mode : bda<uint8_t>(kMode)), true;
    case 0x04: {
        const uint8_t dl = static_cast<uint8_t>(_g->rdx);
        const uint32_t n = save_video(linear(_g->es.selector, _g->rbx), dl == 1, dl == 2);
        if (dl == 0) set16(_g->rbx, (n + 63u) / 64u);
        return dl <= 2;
    }
    case 0x05: return vbe_window(false);
    case 0x06: return vbe_pitch();
    case 0x07: return vbe_start();
    case 0x08:
        if (bl > 1) return false;
        if (bl == 0) vga.set_dac_bits(bh >= 8 ? 8 : 6);
        return set_high(_g->rbx, vga.dac_bits()), true;
    case 0x09:
        if ((bl & 0x7Fu) > 1) return false;
        if (bl & 0x80u) wait_retrace();
        return vbe_palette(es_di), true;
    case 0x0A:
        if (bl != 0) return false;
        set_seg(_g->es, kRom), set16(_g->rdi, kProtected), set16(_g->rcx, 32);
        return true;
    default: return false;
    }
}

// The code of function 0Ah, called in protected mode: the start is an address in units of 4 bytes, and the palette at ES:EDI.
void Bios::video_service(Machine& machine, abi::x86::VmRegs& regs, uint8_t function) {
    _machine = &machine, _g = &regs;
    Vga& vga = machine.vga();
    if (function == 5) return void(vbe_window(true));
    if (function == 7) {
        const uint32_t at = static_cast<uint32_t>(regs.rdx << 16) | static_cast<uint16_t>(regs.rcx);
        if (_layout == Layout::kPlanes) vga.set_start(at);
        else if (_layout == Layout::kLinear && at < vga.vbe().bytes()) (void)vga.vbe().set_start(at * 4u);
    }
    if ((regs.rbx & 0x80u) && (function == 7 || function == 9)) wait_retrace();
    if (function == 9) vbe_palette(static_cast<uint32_t>(regs.es.base + ((regs.cs.attrib & kSegDefault32) ? regs.rdi : regs.rdi & 0xFFFFu)));
}

} // namespace vrtl
