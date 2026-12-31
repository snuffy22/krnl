// Execute generated x86-64 build recipes on krnl without shell command length limits.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void fail(const char* path) {
    fprintf(stderr, "selfhost: %s (errno %d)\n", path, errno);
    exit(1);
}

static void parents(char* path) {
    for (char* p = path + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(path, 0755) && errno != EEXIST) fail(path);
        *p = '/';
    }
}

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: build PLAN COMPILER\n");
        return 2;
    }
    FILE* f = fopen(argv[1], "r");
    if (!f) fail(argv[1]);
    char* line = nullptr;
    size_t capacity = 0;
    char** args = nullptr;
    size_t allocated = 0;
    int step = 0;
    for (;;) {
        ssize_t length = getline(&line, &capacity, f);
        if (length < 0) break;
        if (length && line[length-1] == '\n') line[--length] = 0;
        if (!length || *line == '#') continue;
        size_t n = 0;
        for (char* p = line; p;) {
            if (n + 1 >= allocated) {
                allocated = allocated ? allocated * 2 : 64;
                args = (char**)realloc(args, sizeof(char*) * allocated);
                if (!args) fail("arguments");
            }
            args[n++] = p;
            p = strchr(p, '\t');
            if (p) *p++ = 0;
        }
        args[n] = nullptr;
        char* output = args[n-1];
        if (!strcmp(args[0], "@rivr")) args[0] = argv[2];
        else if (!strcmp(args[0], "@mkbz")) args[0] = (char*)"build/x86_64/user/mkbz.elf";
        else if (strcmp(args[0], "/bin/cp")) fail(args[0]);
        for (size_t i = 1; i < n; ++i) {
            if (!strcmp(args[i], "-o") && i + 1 < n) output = args[++i];
            else if (!strncmp(args[i], "/out:", 5)) output = args[i] + 5;
        }
        if (n > 3 && !strcmp(args[1], "ar")) {
            output = args[3];
            if (unlink(output) && errno != ENOENT) fail(output);
        }
        parents(output);
        printf("[build] %s %d %s\n", argv[1], ++step, output);
        fflush(stdout);
        pid_t pid = fork();
        if (pid < 0) fail("fork");
        if (!pid) {
            execv(args[0], args);
            fprintf(stderr, "exec %s failed (errno %d)\n", args[0], errno);
            _exit(127);
        }
        int status;
        while (waitpid(pid, &status, 0) < 0)
            if (errno != EINTR) fail("waitpid");
        if (!WIFEXITED(status) || WEXITSTATUS(status)) {
            fprintf(stderr, "selfhost: %s step %d failed (%d)\n", argv[1], step, status);
            return 1;
        }
    }
    if (ferror(f) || !step) fail(argv[1]);
    fclose(f);
    sync();
    printf("[build] %s complete (%d commands)\n", argv[1], step);
    return 0;
}
