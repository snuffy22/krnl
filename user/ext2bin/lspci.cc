// PCI bus device listing utility (/dev/pci)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "libc/stdio.h"

extern "C" int main(int /*argc*/, char** /*argv*/) {
    FILE* f = fopen("/dev/pci", "r");
    if (!f) {
        fprintf(stderr, "lspci: cannot open /dev/pci\n");
        return 1;
    }
    char buf[1024];
    bool wrote = false;
    for (;;) {
        const size_t n = fread(buf, 1, sizeof(buf), f);
        if (n == 0) break;
        if (fwrite(buf, 1, n, stdout) != n) {
            fclose(f);
            return 1;
        }
        wrote = true;
        if (n < sizeof(buf)) break;
    }
    fclose(f);
    return wrote ? 0 : 1;
}
