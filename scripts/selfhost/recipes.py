#!/usr/bin/env python3
"""Export x86-64 Makefile compile and link commands for the native krnl builder."""
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
import argparse
from pathlib import Path
import shlex
import subprocess

RIVR = "rivr/build/rivr"
BASE = "build/x86_64"
USER = BASE + "/user"
EFI = BASE + "-efi"
COMPILER = USER + "/rivr_native.elf"
LIBRARIES = {BASE + "/" + name for name in ("libc.a", "libcxx.a", "libusr.a")}


def output(argv):
    if argv[1] == "ar":
        return argv[3]
    if "-o" in argv:
        return argv[argv.index("-o") + 1]
    return next(a[5:] for a in argv if a.startswith("/out:"))


def commands():
    # Make supplies the exact dependency order, target flags and object lists.
    disk = BASE + "/test-disk.img"
    run = subprocess.run(["rivr/scripts/krnl-x86-64.sh", "-B", "-n", "-j1", "INTERACTIVE=1",
                          "DISK_IMG=" + disk, "all", disk], check=True, stdout=subprocess.PIPE, text=True)
    for line in run.stdout.splitlines():
        if line.startswith("rm -rf " + disk + " "):
            break  # the host's filesystem packaging commands
        if line.startswith("rm -f ") and " && " in line:
            line = line.split(" && ", 1)[1]
        if line.startswith("if [ -s ") and "; then " + RIVR + " strip " in line:
            line = line.split("; then ", 1)[1].split(";", 1)[0]
        if line.startswith(RIVR + " ") and not line.startswith(RIVR + " nm "):
            argv = shlex.split(line)
            argv[0] = "@rivr"
            if argv[1] == "krnl-cc":
                i = argv.index("-c")
                if not argv[i + 1].endswith(".S"):
                    # Use the same header search path with /bin/rivr and its rebuild.
                    argv[i:i] = ["-nostdinc", "-Irivr/lib/c"]
            yield argv
        elif line.startswith("cp " + USER + "/"):
            yield ["/bin/cp", *shlex.split(line)[1:]]
        elif line.startswith("python3 scripts/mk_bzimage64.py "):
            yield ["@mkbz", *shlex.split(line)[2:]]


def plans():
    compiler, kernel, userspace, libraries = [], [], [], []
    objects = {}
    pack = compile_flags = link_flags = None
    for argv in commands():
        if argv[0] == "@mkbz":
            pack = argv
            continue
        if argv[0] == "/bin/cp":
            userspace.append(argv)
            continue
        path = output(argv)
        if path in LIBRARIES:
            libraries.extend(objects[arg] for arg in argv if arg.endswith(".o"))
            libraries.append(argv)
        if path == COMPILER:
            # The native link uses a subset of the objects in librivr.a.
            # Follow its inputs so no unrelated JIT objects enter the bootstrap.
            compiler = [objects[arg] for arg in argv if arg.endswith(".o")] + [argv]
        if path.startswith((EFI + "/", BASE + "/kern/")) or path == BASE + "/libkern.a":
            if not path.endswith("/boot_mods_zst.o"):
                # Use the same uncompressed module object as the bzImage.
                kernel.append([a.replace("/boot_mods_zst.o", "/boot_mods.o") for a in argv])
            continue
        if path.endswith(".o"):
            objects[path] = argv
        # Compile the packager with the flags of an ordinary libc utility.
        if path == USER + "/ext2_sysinfo.o":
            compile_flags = argv[:argv.index("-c")] + ["-Iinclude/libc"]
        if path == USER + "/ext2_sysinfo.elf":
            link_flags = argv[:argv.index("-o")]
        userspace.append(argv)
    if {output(c) for c in libraries if c[1] == "ar"} != LIBRARIES:
        raise SystemExit("missing bootstrap libraries in Makefile")
    if not (compiler and kernel and pack and compile_flags and link_flags):
        raise SystemExit("incomplete native build recipes from Makefile")
    def utility(source, out):
        return [[*compile_flags, "-c", "scripts/selfhost/" + source, "-o", out + ".o"],
                [*link_flags, "-o", out, out + ".o", BASE + "/libc.a"]]

    libraries.extend(utility("build.cc", "build/krnl-build"))
    return {"libraries": libraries, "rivr": compiler, "userspace": userspace,
            "kernel": [*kernel, *utility("mkbz.cc", USER + "/mkbz.elf"), pack]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    args.directory.mkdir(parents=True, exist_ok=True)
    build = plans()
    # The library commands fit in the guest shell. Build the command runner
    # here so the development disk needs only a stock krnl toolset.
    with (args.directory / "bootstrap.sh").open("w") as f:
        print("set -e", file=f)
        print("rm -f", *sorted(LIBRARIES), file=f)
        for argv in build.pop("libraries"):
            print(shlex.join(["/bin/rivr", *argv[1:]]), file=f)
    for name, steps in build.items():
        with (args.directory / (name + ".plan")).open("w") as f:
            for argv in steps:
                if any(not arg or "\t" in arg or "\n" in arg for arg in argv):
                    raise SystemExit(f"cannot encode {argv!r}")
                print(*argv, sep="\t", file=f)


if __name__ == "__main__":
    main()
