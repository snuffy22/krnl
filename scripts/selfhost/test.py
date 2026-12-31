#!/usr/bin/env python3
"""Rebuild krnl in a writable development guest and boot its own kernel and root."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from rivr_console import RivrConsole


def boot(kernel, disk, commands, timeout):
    with subprocess.Popen([HERE / "run.sh", disk, kernel], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as guest:
        try:
            console = RivrConsole(guest)
            for line in ["export PATH=/bin:/boot TMPDIR=/tmp", *commands, "sync"]:
                print("$", line, flush=True)
                output, body = console.command(line, timeout)
                sys.stdout.buffer.write(body)
                sys.stdout.flush()
                if console.status():
                    raise RuntimeError(f"guest command failed: {line}")
                if line == "make all":
                    for name, count in (("rivr", 2), ("userspace", 1), ("kernel", 1)):
                        if body.count(f"{name}.plan complete".encode()) != count:
                            raise RuntimeError(f"incomplete {name} build")
                if line == "rivr --host-target" and b"x86-64-krnl" not in output:
                    raise RuntimeError("unexpected native compiler target")
        finally:
            guest.terminate()
            try:
                guest.wait(timeout=10)
            except subprocess.TimeoutExpired:
                guest.kill()


def extract(disk, dest):
    for path in ("stage1", "stage2", "x86_64/root.img", "x86_64-efi/krnl.bzImage",
                 "x86_64-efi/krnl64.elf", "x86_64-efi/esp/EFI/BOOT/BOOTX64.EFI"):
        name = Path(path).name
        subprocess.run([shutil.which("debugfs") or "/sbin/debugfs", "-R",
                        f"dump /src/krnl/build/{path} {name}", disk], cwd=dest, check=True)
        if not (dest / name).stat().st_size:
            raise RuntimeError(f"empty {name}")
    if (dest / "stage1").read_bytes() != (dest / "stage2").read_bytes():
        raise RuntimeError("compiler stages differ")
    subprocess.run([shutil.which("e2fsck") or "/sbin/e2fsck", "-fn", dest / "root.img"], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("disk", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--timeout", type=int, default=3600, help="seconds per guest command")
    args = parser.parse_args()
    args.output.mkdir(parents=True)
    boot(HERE.parents[1] / "build/x86_64-efi/krnl.bzImage", args.disk,
         ["cd /src/krnl", "make all", "cmp build/stage1 build/stage2"], args.timeout)
    extract(args.disk.absolute(), args.output)
    boot(args.output / "krnl.bzImage", args.output / "root.img",
         ["rivr --host-target", "hello_rivr", "dltest",
          "echo 'import std.crypto; fn isize main() { return 0; }' > /tmp/test.rv",
          "rivr /tmp/test.rv -o /tmp/test", "/tmp/test"], args.timeout)
    print("x86-64 native bootstrap and reboot passed")


if __name__ == "__main__":
    main()
