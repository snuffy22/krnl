// Pack krnl's x86-64 PE image for Linux boot protocol and Multiboot 1.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
constexpr uint32_t base = 0x100000;

[[noreturn]] void fail(const char* why) {
    fprintf(stderr, "mkbz: %s\n", why);
    exit(1);
}

FILE* open_file(const char* path, const char* mode) {
    FILE* f = fopen(path, mode);
    if (!f) fail(path);
    return f;
}

void read_at(FILE* f, long offset, void* data, size_t n) {
    if (fseek(f, offset, SEEK_SET) || fread(data, 1, n, f) != n)
        fail("cannot read input, or truncated file");
}

void write_bytes(FILE* f, const void* data, size_t n) {
    if (fwrite(data, 1, n, f) != n) fail("cannot write image");
}

// Both the packager and the output formats are little endian. PE fields
// and the near jump displacement need not be naturally aligned.
template<class T> T get(const uint8_t* p) {
    T x;
    memcpy(&x, p, sizeof(x));
    return x;
}
template<class T> void put(uint8_t* p, T x) { memcpy(p, &x, sizeof(x)); }

uint32_t adler32(uint32_t seed, const uint8_t* p, size_t n) {
    uint32_t a = seed & 65535, b = seed >> 16;
    while (n) {
        // Reduce before the second sum can overflow a 32-bit word.
        size_t k = n < 4096 ? n : 4096;
        n -= k;
        while (k--) {
            a += *p++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return (b << 16) | a;
}

void multiboot(const char* path, uint8_t* flat, uint32_t size, uint32_t entry, uint32_t memsz) {
    // A 32-bit loader enters the protected-mode stub in the same flat image.
    constexpr uint32_t magic = 0x1badb002, flags = 3;
    const uint32_t mb[] = {magic, flags, 0u - magic - flags};
    memcpy(flat + 0x40, mb, sizeof(mb));

    const uint32_t pad = (0u - size) & 3;
    uint8_t hdr[4096] = {0x7f, 'E', 'L', 'F', 1, 1, 1};
    const uint32_t shoff = sizeof(hdr) + size + pad;
    put<uint16_t>(hdr + 16, 2); // ET_EXEC
    put<uint16_t>(hdr + 18, 3); // EM_386
    put<uint32_t>(hdr + 20, 1);
    put(hdr + 24, entry);
    put<uint32_t>(hdr + 28, 52);
    put(hdr + 32, shoff);
    const uint16_t sizes[] = {52, 32, 1, 40, 2, 0};
    memcpy(hdr + 40, sizes, sizeof(sizes));
    const uint32_t load[] = {1, 4096, base, base, size, memsz, 7, 4096};
    memcpy(hdr + 52, load, sizeof(load));
    // GRUB validates both the null section and SHT_PROGBITS.
    const uint32_t section[] = {0, 1, 7, base, 4096, size, 0, 0, 4096, 0};
    FILE* f = open_file(path, "wb");
    write_bytes(f, hdr, sizeof(hdr));
    write_bytes(f, flat, size);
    write_bytes(f, hdr + 128, pad + 40);
    write_bytes(f, section, sizeof(section));
    if (fclose(f)) fail(path);
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 4 && argc != 5)
        fail("usage: mkbz setup.bin krnl_bz.pe out.bzImage [out.elf]");
    uint8_t setup[0x600];
    FILE* f = open_file(argv[1], "rb");
    read_at(f, 0, setup, sizeof(setup));
    if (fgetc(f) != EOF || ferror(f)) fail("invalid setup length");
    fclose(f);

    // Read sections into their final positions so a second kernel-sized
    // allocation is unnecessary while building inside krnl.
    f = open_file(argv[2], "rb");
    uint32_t off;
    read_at(f, 0x3c, &off, sizeof(off));
    uint8_t pe[4096 - 0x100];
    read_at(f, off, pe, 24);
    if (memcmp(pe, "PE\0\0", 4) || get<uint16_t>(pe + 4) != 0x8664)
        fail("expected an x86-64 PE image");
    const uint32_t count = get<uint16_t>(pe + 6), opt_size = get<uint16_t>(pe + 20);
    const uint32_t table = 24 + opt_size, end = table + count * 40;
    if (opt_size < 160 || !count || end > sizeof(pe)) fail("bad PE section table");
    read_at(f, off, pe, end);
    const uint8_t* opt = pe + 24;
    if (get<uint16_t>(opt) != 0x20b || get<uint64_t>(opt + 24) != base)
        fail("expected PE32+ at 0x100000");
    const uint32_t entry = get<uint32_t>(opt + 16);
    const uint32_t reloc = get<uint32_t>(opt + 152), reloc_size = get<uint32_t>(opt + 156);
    uint32_t size = 0, memsz = 0;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t* s = pe + table + i * 40;
        const uint32_t virt = get<uint32_t>(s + 8), addr = get<uint32_t>(s + 12);
        const uint32_t raw = get<uint32_t>(s + 16);
        const uint32_t len = virt && virt < raw ? virt : raw;
        const uint64_t limit = uint64_t(addr) + (virt > raw ? virt : raw);
        if (addr < 0x100 + end || limit + base + 4095 > UINT32_MAX)
            fail("PE section outside boot address range");
        if (limit > memsz) memsz = limit;
        if (len && addr + len > size) size = addr + len;
    }
    memsz = (memsz + 4095) & ~4095u;
    if (entry >= size || entry > 0x80000004u || !reloc || !reloc_size ||
        reloc > size || reloc_size > size - reloc)
        fail("invalid PE entry or relocations");

    auto* flat = static_cast<uint8_t*>(calloc(1, size));
    if (!flat) fail("cannot allocate kernel image");
    // The HAL needs the PE section table to set page rights.
    put<uint32_t>(flat + 0x3c, 0x100);
    memcpy(flat + 0x100, pe, end);
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t* s = pe + table + i * 40;
        const uint32_t virt = get<uint32_t>(s + 8), raw = get<uint32_t>(s + 16);
        if (raw) read_at(f, get<uint32_t>(s + 20), flat + get<uint32_t>(s + 12),
                         virt && virt < raw ? virt : raw);
    }
    fclose(f);

    // bzimage_entry.S only supports ABSOLUTE, HIGHLOW and DIR64.
    for (uint32_t pos = reloc; pos < reloc + reloc_size;) {
        uint32_t left = reloc + reloc_size - pos;
        if (left < 8) fail("truncated PE base relocation");
        uint32_t block = get<uint32_t>(flat + pos + 4);
        if (block < 8 || block > left || (block & 1)) fail("bad PE relocation block");
        for (uint32_t j = 8; j < block; j += 2) {
            unsigned type = get<uint16_t>(flat + pos + j) >> 12;
            if (type != 0 && type != 3 && type != 10) fail("unexpected PE base relocation");
        }
        pos += block;
    }
    const uint64_t meta[] = {0x4b524e4c425a3634ULL, 0, 0, 0};
    uint32_t idx = 0;
    for (uint32_t i = 0; i <= size - sizeof(meta); ++i) {
        if (flat[i] != 0x34 || memcmp(flat + i, meta, sizeof(meta))) continue;
        if (idx) fail("duplicate g_bz_meta");
        idx = i;
    }
    if (!idx) fail("missing g_bz_meta");
    put<uint64_t>(flat + idx + 8, base + ((size + 3) & ~3u));
    put<uint64_t>(flat + idx + 16, base + memsz);
    put<uint64_t>(flat + idx + 24, base + memsz);

    // Linux protocol 2.10 and the direct entry jump for kexec.
    setup[0] = 0xeb;
    setup[1] = 0xfe;
    put<uint32_t>(setup + 0x1f4, (size + 15) / 16);
    put<uint16_t>(setup + 0x206, 0x20a);
    put(setup + 0x214, base + entry);
    setup[0x234] = 1;
    setup[0x235] = 12;
    put<uint64_t>(setup + 0x258, base);
    put(setup + 0x260, memsz);
    flat[0] = 0xe9;
    put<uint32_t>(flat + 1, entry - 5);

    // Warm boot checks both parts with the checksum field initially zero.
    memcpy(flat + 0x80, "KRNLFB01", 8);
    put(flat + 0x88, base + memsz);
    put(flat + 0x8c, idx);
    put(flat + 0x94, reloc);
    put(flat + 0x98, reloc_size);
    put(flat + 0x90, adler32(adler32(1, setup, sizeof(setup)), flat, size));
    f = open_file(argv[3], "wb");
    write_bytes(f, setup, sizeof(setup));
    write_bytes(f, flat, size);
    if (fclose(f)) fail(argv[3]);
    if (argc == 5) multiboot(argv[4], flat, size, base + entry, memsz);
    free(flat);
    return 0;
}
