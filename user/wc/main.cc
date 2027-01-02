// Line, word, and byte count utility
// Copyright (C) 2026-2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "libc/stdio.h"
#include "libc/string.h"
#include "libc/unistd.h"

extern "C" int main(void) {
    uint64_t lines = 0, words = 0, bytes = 0;
    bool in_word = false;

    static char buf[16 * 1024];
    for (;;) {
        const ssize_t n = read(0, buf, sizeof(buf));
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; ++i) {
            const char c = buf[i];
            ++bytes;
            if (c == '\n') ++lines;
            const bool is_ws = (c == ' ' || c == '\t' || c == '\n' || c == '\r');
            if (is_ws) {
                in_word = false;
            } else if (!in_word) {
                in_word = true;
                ++words;
            }
        }
    }
    if (bytes > 0 && lines == 0) lines = 1;

    char out[96];
    const int n = snprintf(out, sizeof(out), "lines=%u words=%u bytes=%u",
                           static_cast<unsigned>(lines),
                           static_cast<unsigned>(words),
                           static_cast<unsigned>(bytes));
    if (n > 0) write(1, out, static_cast<size_t>(n));
    close(0);
    close(1);
    return 0;
}
