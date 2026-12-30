// Host test: the video modes of vrtl, from INT 10h, ports and memory to the picture
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// video_test [DIRECTORY]: also writes a picture of each mode there, as PPM

#include "host_vm.h"
#include "hw/vbe.h"
#include "vrtl/x86/bios_data.h"
#include "vrtl/x86/dos.h"

#include <random>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <string>

using namespace vrtl;
using namespace hw;

namespace {

constexpr uint32_t kRam = 0x200000, kBuffer = 0x20000, kBufferSeg = kBuffer >> 4;

struct Test {
    Vm vm{};
    Console console{};
    PciBus pci{};
    Bios bios{vm, console};
    Machine* machine = nullptr;
    Picture p{};
    const char* directory = nullptr;
    uint32_t failed = 0, checks = 0;
    std::mt19937 random{1};
    uint32_t below(uint32_t n) { return static_cast<uint32_t>(random() % n); }

    void start() {
        vm.create(kRam);
        machine = new Machine(vm, console, pci, &bios);
        bios.install(*machine);
    }
    abi::x86::VmRegs int10(uint32_t ax, uint32_t bx = 0, uint32_t cx = 0, uint32_t dx = 0, uint32_t di = 0) {
        abi::x86::VmRegs r{};
        r.rax = ax, r.rbx = bx, r.rcx = cx, r.rdx = dx, r.rdi = di;
        r.cs.selector = kRom, r.rip = 0x10 * kStub + 2u, r.es.selector = kBufferSeg, r.es.base = kBuffer, r.ss.selector = 0x3000, r.rsp = 0x100;
        bios.service(*machine, r);
        return r;
    }
    void out(uint16_t port, uint32_t v, uint32_t bytes = 2) { (void)machine->port_io(port, false, bytes, v); }
    void poke(uint32_t at, uint8_t v) {
        if (machine->device(at)) machine->device_store(at, 1, v);
        else vm.put(at, v);
    }
    uint8_t peek(uint32_t at) { return machine->device(at) ? static_cast<uint8_t>(machine->device_load(at, 1)) : vm.get<uint8_t>(at); }
    void draw() { machine->vga().render(vm, 0, p); }
    uint32_t shown(uint32_t x, uint32_t y) const {
        if (x >= p.width || y >= p.height) return 0xFF000000;
        const size_t idx = size_t{y} * p.width + x;
        if (p.format == abi::Fmt2d::kXrgb1555) {
            const uint16_t v = p.pixels16[idx];
            const uint32_t r = (v >> 10) & 31u, g = (v >> 5) & 31u, b = v & 31u;
            return ((r << 3 | r >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (b << 3 | b >> 2);
        }
        if (p.format == abi::Fmt2d::kRgb565) {
            const uint16_t v = p.pixels16[idx];
            const uint32_t r = (v >> 11) & 31u, g = (v >> 5) & 63u, b = v & 31u;
            return ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
        }
        return p.pixels[idx];
    }

    [[gnu::format(printf, 3, 4)]] bool check(bool ok, const char* format, ...) {
        ++checks;
        if (ok) return true;
        va_list args;
        va_start(args, format);
        printf("FAILED: "), vprintf(format, args), printf("\n");
        va_end(args);
        return ++failed, false;
    }
    void size(uint32_t mode, uint32_t w, uint32_t h, uint32_t sx, uint32_t sy) {
        draw();
        check(p.width == w && p.height == h && p.sx == sx && p.sy == sy, "mode %Xh: %ux%u, pixels of %ux%u", mode, p.width, p.height, p.sx, p.sy);
    }
    void save(const std::string& name) {
        if (!directory) return;
        draw();
        FILE* f = fopen((std::string(directory) + "/" + name + ".ppm").c_str(), "w");
        if (!f) return;
        fprintf(f, "P6 %u %u 255\n", p.width * p.sx, p.height * p.sy);
        for (uint32_t y = 0; y < p.height * p.sy; ++y)
            for (uint32_t x = 0; x < p.width * p.sx; ++x)
                for (const uint32_t v = shown(x / p.sx, y / p.sy); int shift : {16, 8, 0}) fputc(static_cast<int>(v >> shift & 0xFFu), f);
        fclose(f);
    }
    void text(const char* s, uint8_t color) {
        for (; *s; ++s) int10(0x0E00u | static_cast<uint8_t>(*s), color);
    }

    void pixels(uint32_t mode, uint32_t w, uint32_t h, uint32_t colors);
    void standard_modes();
    void text_modes();
    void mode_x();
    void planes();
    void vbe_modes();
    void vbe_window_and_start();
    void states();
};

// Pixels by the BIOS are where the picture has them, and nothing else is there.
void Test::pixels(uint32_t mode, uint32_t w, uint32_t h, uint32_t colors) {
    struct Dot { uint32_t x, y, color; };
    std::vector<Dot> dots{{0, 0, colors - 1u}, {w - 1u, h - 1u, colors - 1u}};
    for (uint32_t i = 0; i < 200; ++i) dots.push_back({below(w), below(h), below(colors - 1u) + 1u});
    std::vector<uint32_t> want(size_t{w} * h);
    for (const Dot& d : dots) int10(0x0C00u | d.color, 0, d.x, d.y), want[size_t{d.y} * w + d.x] = d.color;
    draw();
    if (!check(p.width == w && p.height == h, "mode %Xh has %ux%u", mode, p.width, p.height)) return;
    std::vector<uint32_t> rgb(colors, 0xFF000000);
    uint32_t wrong = 0, read = 0;
    for (size_t i = 0; i < want.size(); ++i) { // each color is the same everywhere
        uint32_t& c = rgb[want[i]];
        if (c == 0xFF000000) c = p.pixels[i];
        wrong += c != p.pixels[i];
    }
    for (const Dot& d : dots) read += static_cast<uint8_t>(int10(0x0D00, 0, d.x, d.y).rax) != want[size_t{d.y} * w + d.x];
    check(!wrong && !read, "mode %Xh: %u wrong pixels shown, %u read", mode, wrong, read);
    if (colors <= 16) check(rgb[0] == 0 && rgb[colors - 1] != 0, "mode %Xh: colors %06X, %06X", mode, rgb[0], rgb[colors - 1]);
}

void Test::standard_modes() {
    struct Mode { uint32_t number, width, height, sx, sy, colors, hz; };
    constexpr Mode kModes[] = {{0x00, 360, 400, 2, 1, 0, 70}, {0x01, 360, 400, 2, 1, 0, 70}, {0x02, 720, 400, 1, 1, 0, 70}, {0x03, 720, 400, 1, 1, 0, 70}, {0x04, 320, 200, 2, 2, 4, 70},
                               {0x05, 320, 200, 2, 2, 4, 70}, {0x06, 640, 200, 1, 2, 2, 70}, {0x07, 720, 400, 1, 1, 0, 70}, {0x0D, 320, 200, 2, 2, 16, 70}, {0x0E, 640, 200, 1, 2, 16, 70},
                               {0x0F, 640, 350, 1, 1, 0, 70}, {0x10, 640, 350, 1, 1, 16, 70}, {0x11, 640, 480, 1, 1, 0, 60}, {0x12, 640, 480, 1, 1, 16, 60}, {0x13, 320, 200, 2, 2, 256, 70}};
    for (const Mode& m : kModes) {
        int10(m.number);
        size(m.number, m.width, m.height, m.sx, m.sy);
        check(static_cast<uint8_t>(int10(0x0F00).rax) == m.number, "mode %Xh is not the current one", m.number);
        const Vga& vga = machine->vga();
        const uint64_t first = vga.retrace(1), frame = vga.retrace(first) - first;
        check((1'000'000'000u + frame / 2u) / frame == m.hz, "mode %Xh: a frame of %llu ns", m.number, static_cast<unsigned long long>(frame));
        if (m.colors) pixels(m.number, m.width, m.height, m.colors);
        int10(0x0200, 0, 0, 0x0102);
        text("Hello, VGA", 14);
        save("mode" + std::to_string(m.number));
    }
}

void Test::text_modes() {
    auto glyph = [&](uint32_t column, uint32_t row, uint8_t c, const uint8_t* font, uint32_t height, uint32_t dots, uint32_t fore, uint32_t back) {
        uint32_t wrong = 0;
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < dots; ++x) {
                const bool set = x < 8 ? font[c * (height == 8 ? 8u : 16u) + y] & 0x80u >> x : (c & 0xE0u) == 0xC0u && (font[c * 16u + y] & 1u);
                wrong += shown(column * dots + x, row * height + y) != (set ? fore : back);
            }
        return wrong == 0;
    };
    int10(3);
    vm.put(kText + (2 * 80 + 3) * 2u, static_cast<uint16_t>(0x1E41)), vm.put(kText + (2 * 80 + 4) * 2u, static_cast<uint16_t>(0x1EC4));
    draw();
    check(glyph(3, 2, 'A', g_font16, 16, 9, 0xFFFF55, 0x0000AA) && glyph(4, 2, 0xC4, g_font16, 16, 9, 0xFFFF55, 0x0000AA), "80x25 characters");
    int10(0x1112); // 8x8
    vm.put(kText + (49 * 80 + 79) * 2u, static_cast<uint16_t>(0x4F42));
    draw();
    check(p.height == 400 && vm.get<uint8_t>(0x484) == 49 && glyph(79, 49, 'B', g_font8, 8, 9, 0xFFFFFF, 0xAA0000), "80x50 characters");
    int10(0x1201, 0x30), int10(3); // 350 lines
    vm.put(kText, static_cast<uint16_t>(0x0743));
    draw();
    check(p.height == 350 && vm.get<uint8_t>(0x485) == 14 && glyph(0, 0, 'C', g_font16 + kFont14Skip, 14, 9, 0xAAAAAA, 0), "80x25 characters of 14 lines");
    int10(0x1112);
    check(vm.get<uint8_t>(0x484) == 42, "80x43 has %u rows", vm.get<uint8_t>(0x484) + 1u);
    int10(0x1202, 0x30), int10(3);

    // A second font through the memory at A0000, for characters with bit 3 of the color
    out(kVgaSeqIndex, 0x0402), out(kVgaSeqIndex, 0x0704), out(kVgaGcIndex, 0x0204), out(kVgaGcIndex, 0x0005), out(kVgaGcIndex, 0x0406);
    for (uint32_t y = 0; y < 16; ++y) poke(Vga::kWindow + 0x4000 + 'A' * 32u + y, 0xF0);
    out(kVgaSeqIndex, 0x0302), out(kVgaSeqIndex, 0x0304), out(kVgaGcIndex, 0x0004), out(kVgaGcIndex, 0x1005), out(kVgaGcIndex, 0x0E06);
    int10(0x1103, 0x04); // A: block 1, B: block 0
    vm.put(kText, static_cast<uint16_t>(0x0F41)), vm.put(kText + 2, static_cast<uint16_t>(0x0741));
    draw();
    check(shown(0, 3) == 0xFFFFFF && shown(4, 3) == 0 && glyph(1, 0, 'A', g_font16, 16, 9, 0xAAAAAA, 0), "two fonts");

    int10(7);
    vm.put(kMonoText, static_cast<uint16_t>(0x0141));
    draw();
    uint32_t line = 0;
    for (uint32_t x = 0; x < 9; ++x) line += shown(x, 15) != 0;
    check(line == 9 && vm.get<uint16_t>(0x463) == 0x3B4, "underlined character of mode 7: %u dots", line);
    int10(3);
}

void Test::mode_x() {
    int10(0x13);
    out(kVgaSeqIndex, 0x0604); // no chain 4
    out(kVgaCrtcIndex, 0x0014), out(kVgaCrtcIndex, 0xE317);
    // 240 lines, as Michael Abrash published it
    out(kVgaMiscWrite, 0xE3, 1);
    out(kVgaCrtcIndex, 0x2C11);
    for (const uint32_t v : {0x0D06, 0x3E07, 0x4109, 0xEA10, 0xAC11, 0xDF12, 0xE715, 0x0616}) out(kVgaCrtcIndex, v);
    size(0x13, 320, 240, 2, 2);
    out(kVgaSeqIndex, 0x0F02);
    for (uint32_t i = 0; i < 0x10000; ++i) poke(Vga::kWindow + i, 0);
    std::vector<uint8_t> want(320 * 480);
    for (uint32_t i = 0; i < want.size(); ++i) want[i] = static_cast<uint8_t>(random());
    for (uint32_t plane = 0; plane < 4; ++plane) {
        out(kVgaSeqIndex, 2u | 0x100u << plane);
        for (uint32_t i = plane; i < want.size(); i += 4) poke(Vga::kWindow + i / 4u, want[i]);
    }
    auto wrong = [&](uint32_t from, uint32_t line, uint32_t lines) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < lines * 320u; ++i) {
            const uint8_t(&c)[3] = machine->vga().dac(want[from + i]);
            const uint32_t rgb = static_cast<uint32_t>(c[0] << 2 | c[0] >> 4) << 16 | static_cast<uint32_t>(c[1] << 2 | c[1] >> 4) << 8 | static_cast<uint32_t>(c[2] << 2 | c[2] >> 4);
            n += shown(i % 320u, line + i / 320u) != rgb;
        }
        return n;
    };
    draw();
    check(wrong(0, 0, 240) == 0, "mode X: %u wrong pixels", wrong(0, 0, 240));
    save("modex");
    out(kVgaCrtcIndex, 0x4B0C), out(kVgaCrtcIndex, 0x000D); // the second page
    draw();
    check(wrong(320 * 240, 0, 240) == 0, "mode X, page 1: %u wrong pixels", wrong(320 * 240, 0, 240));
    // From line 200 of the picture on, address 0
    out(kVgaCrtcIndex, 0x8F18), out(kVgaCrtcIndex, 0x3E07), out(kVgaCrtcIndex, 0x0109);
    draw();
    check(wrong(320 * 240, 0, 200) == 0 && wrong(0, 200, 40) == 0, "mode X, split: %u, %u wrong pixels", wrong(320 * 240, 0, 200), wrong(0, 200, 40));
    out(kVgaCrtcIndex, 0xFF18), out(kVgaCrtcIndex, 0x000C);
    machine->vga().set_attr(kVgaAttrPan, 4);
    draw();
    check(shown(0, 0) == shown(0, 0) && [&] {
        const uint8_t(&c)[3] = machine->vga().dac(want[2]);
        return shown(0, 0) >> 16 == static_cast<uint32_t>(c[0] << 2 | c[0] >> 4);
    }(), "mode X, panning");
    int10(3);
}

// The write modes in 640x480 with 16 colors
void Test::planes() {
    int10(0x12);
    out(kVgaGcIndex, 0x0205); // write mode 2, 4 pixels of a byte
    out(kVgaGcIndex, 0xF008);
    (void)peek(Vga::kWindow + 80 * 10 + 5), poke(Vga::kWindow + 80 * 10 + 5, 12);
    draw();
    check(shown(40, 10) == 0xFF5555 && shown(43, 10) == 0xFF5555 && shown(44, 10) == 0, "mode 12h, write mode 2: %06X", shown(40, 10));
    check(static_cast<uint8_t>(int10(0x0D00, 0, 41, 10).rax) == 12, "mode 12h: pixel read");
    int10(0x0D), int10(0x0501); // page 1
    int10(0x0C07, 0x100, 5, 6);
    draw();
    check(shown(5, 6) == 0xAAAAAA && static_cast<uint8_t>(int10(0x0D00, 0, 5, 6).rax) == 0, "mode 0Dh, page 1");
    int10(3);
}

void Test::vbe_modes() {
    memcpy(vm.at(kBuffer, 4), "VBE2", 4);
    VbeInfo info{};
    check(static_cast<uint16_t>(int10(0x4F00).rax) == kVbeOk, "VBE information");
    info = vm.get<VbeInfo>(kBuffer);
    check(!memcmp(info.signature, "VESA", 4) && info.version == 0x200 && info.memory == 128, "VBE information: %u blocks", info.memory);
    uint32_t count = 0;
    for (uint32_t at = linear(info.modes[1], info.modes[0]);; at += 2, ++count) {
        const uint32_t number = vm.get<uint16_t>(at);
        if (number == 0xFFFF) break;
        if (!check(static_cast<uint16_t>(int10(0x4F01, 0, number).rax) == kVbeOk, "VBE mode %Xh: information", number)) continue;
        const VbeModeInfo m = vm.get<VbeModeInfo>(kBuffer);
        const bool linear = m.attributes & kVbeLinear, text_mode = !(m.attributes & kVbeGraphics);
        check(static_cast<uint16_t>(int10(0x4F02, number | (linear ? kVbeModeLinear : 0u)).rax) == kVbeOk && static_cast<uint16_t>(int10(0x4F03).rbx) == (number | (linear ? kVbeModeLinear : 0u)), "VBE mode %Xh: not set", number);
        draw();
        const uint32_t w = text_mode ? p.width / m.width * m.width : m.width, h = text_mode ? m.height * m.cell_height : m.height;
        check(p.width == w && p.height == h, "VBE mode %Xh: %ux%u instead of %ux%u", number, p.width, p.height, w, h);
        if (text_mode) {
            check(vm.get<uint16_t>(0x44A) == m.width && vm.get<uint8_t>(0x484) + 1u == m.height, "VBE mode %Xh: %ux%u characters", number, vm.get<uint16_t>(0x44A), vm.get<uint8_t>(0x484) + 1u);
        } else if (m.bits <= 8) {
            pixels(number, w, h, 1u << m.bits);
        } else {
            if (number >= 0x10D && number <= 0x11A && (number - 0x10D) % 3 != 2) {
                const bool rgb555 = (number - 0x10D) % 3 == 0;
                check(m.bits == (rgb555 ? 15 : 16) && m.pitch == w * 2, "VBE mode %Xh: %u bpp, pitch %u", number, m.bits, m.pitch);
                check(m.red.bits == 5 && m.green.bits == (rgb555 ? 5 : 6) && m.blue.bits == 5 && m.rest.bits == (rgb555 ? 1 : 0), "VBE mode %Xh: color masks", number);
            }
            // Red, green and blue at the last pixel: by the bank, and the linear address has the same.
            const uint32_t bytes = (m.bits + 7u) / 8u, at = m.pitch * (h - 1u) + (w - 1u) * bytes;
            for (const VbeModeInfo::Field& f : {m.red, m.green, m.blue}) {
                const uint32_t v = ((1u << f.bits) - 1u) << f.at, want = 0xFF0000u >> (&f - &m.red) * 8u;
                (void)want;
                for (uint32_t i = 0; i < bytes; ++i) {
                    int10(0x4F05, 0, 0, (at + i) >> 16);
                    poke(Vga::kWindow + ((at + i) & 0xFFFFu), static_cast<uint8_t>(v >> i * 8u));
                }
                uint32_t back = 0;
                memcpy(&back, vm.at(m.address + at, bytes), bytes);
                draw();
                const uint32_t color = f.at == m.red.at ? 0xFF0000 : f.at == m.green.at ? 0xFF00 : 0xFF;
                check(back == v && shown(w - 1, h - 1) == color, "VBE mode %Xh: %06X shown as %06X, read as %06X", number, v, shown(w - 1, h - 1), back);
            }
        }
        int10(0x0200, 0, 0, 0x0102), text("Hello, VBE", 15);
        save("vbe" + std::to_string(number));
    }
    check(count == 45, "%u VBE modes", count);
    check(static_cast<uint16_t>(int10(0x4F02, 0x1FE).rax) != kVbeOk, "a missing VBE mode is set");
    int10(3);
}

void Test::vbe_window_and_start() {
    int10(0x4F02, 0x101);
    check(static_cast<uint16_t>(int10(0x4F05, 0, 0, 128).rax) != kVbeOk, "a window behind the memory");
    check(static_cast<uint16_t>(int10(0x4F06, 0, 1024).rbx) == 1024, "pitch of 1024 bytes");
    check(static_cast<uint16_t>(int10(0x4F07, 0, 16, 480).rax) == kVbeOk, "start of the picture");
    machine->vga().vbe().at(1024 * 480 + 16, 1)[0] = 15;
    draw();
    check(shown(0, 0) == 0xFFFFFF, "scrolled picture: %06X", shown(0, 0));
    const abi::x86::VmRegs at = int10(0x4F07, 1);
    check(static_cast<uint16_t>(at.rcx) == 16 && static_cast<uint16_t>(at.rdx) == 480, "start of the picture read back");
    // The palette with 8 bits, and the code for protected mode
    int10(0x4F08, 0x0800);
    vm.put(kBuffer, 0x00123456u);
    int10(0x4F09, 0, 1, 15);
    draw();
    check(shown(0, 0) == 0x123456, "color of 8 bits: %06X", shown(0, 0));
    const abi::x86::VmRegs code = int10(0x4F0A);
    check(static_cast<uint16_t>(code.rax) == kVbeOk && vm.get<uint8_t>(linear(code.es.selector, code.rdi + vm.get<uint16_t>(linear(code.es.selector, code.rdi)))) == 0x50, "code for protected mode");
    abi::x86::VmRegs r{};
    r.rcx = 256, r.rdx = 0; // in units of 4 bytes
    bios.video_service(*machine, r, 7);
    check(machine->vga().vbe().start() == 1024, "start by the code for protected mode: %u", machine->vga().vbe().start());
    int10(3);
}

void Test::states() {
    int10(0x4F02, 0x103);
    machine->vga().vbe().at(0, 1)[0] = 14;
    draw();
    const uint32_t color = shown(0, 0);
    const uint32_t blocks = static_cast<uint16_t>(int10(0x4F04, 0, 15, 0).rbx);
    check(blocks > 0 && blocks < 64, "state of %u blocks", blocks);
    int10(0x4F04, 0, 15, 1);
    int10(3);
    draw();
    check(p.width == 720 && !machine->vga().graphics(), "text after VBE");
    int10(0x4F04, 0, 15, 2);
    draw();
    check(p.width == 800 && shown(0, 0) == color, "restored VBE mode: %ux%u, %06X", p.width, p.height, shown(0, 0));
    int10(3);
}

} // namespace

int main(int argc, char** argv) {
    Test test;
    test.directory = argc > 1 ? argv[1] : nullptr;
    test.start();
    test.standard_modes(), test.text_modes(), test.mode_x(), test.planes(), test.vbe_modes(), test.vbe_window_and_start(), test.states();
    printf("vrtl video: %u checks, %u failed\n", test.checks, test.failed);
    return test.failed ? 1 : 0;
}
