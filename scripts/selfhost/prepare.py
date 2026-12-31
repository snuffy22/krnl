#!/usr/bin/env python3
"""Create a native x86-64 development disk from a full interactive krnl build."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
BUILD = Path("build/x86_64")


def stage(root):
    user = BUILD / "user"
    if (user / ".interactive_mode").read_text().strip() != "1:0:x86-64-krnl":
        raise SystemExit("build the interactive x86-64 seed first")
    shutil.copytree(BUILD / "image/ext2root", root, symlinks=True)
    for tool in ("rivr", "make", "sh", "mkfs.ext2", "losetup"):
        if not (root / "bin" / tool).is_file():
            raise SystemExit(f"missing seed tool {tool}")
    src = root / "src/krnl"
    src.mkdir(parents=True)
    paths = subprocess.check_output(["git", "ls-files", "-z"]).split(b"\0")
    for path in paths:
        if not path or path in (b"rivr", b"ports") or path.startswith(b"scripts/selfhost/"):
            continue
        dest = src / os.fsdecode(path)
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(os.fsdecode(path), dest, follow_symlinks=False)
    shutil.copytree(HERE, src / "scripts/selfhost", ignore=shutil.ignore_patterns("__pycache__"))
    for name in ("comp", "front", "codegen", "tests", "lib"):
        shutil.copytree(Path("rivr") / name, src / "rivr" / name, symlinks=True)
    shutil.copytree("rivr/lib", root / "lib/rivr", dirs_exist_ok=True)
    (src.parent / "rivr").symlink_to("krnl/rivr")
    (src / "rivr/Makefile").write_text("selfhost:\n\tcd /src/krnl && make bootstrap\n")
    (src / "Makefile").rename(src / "Makefile.host")
    shutil.copy2(HERE / "Native.mk", src / "Makefile")
    (src / user / "boot").mkdir(parents=True)
    for header in ("bnx2_firmware.h", "rtl8822ce_firmware.h"):
        if (user / header).stat().st_size:
            raise SystemExit("native build requires the default firmware configuration")
        (src / user / header).touch()
    subprocess.run(["python3", HERE / "recipes.py", src], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    image = parser.parse_args().image.absolute()
    os.chdir(HERE.parents[1])
    image.parent.mkdir(parents=True, exist_ok=True)
    if image.exists():
        raise SystemExit(f"refusing to replace {image}")
    with tempfile.TemporaryDirectory(dir=image.parent) as work:
        root = Path(work) / "root"
        stage(root)
        disk = root.parent / "dev.img"
        subprocess.run([shutil.which("mke2fs") or "/sbin/mke2fs", "-q", "-t", "ext2", "-F",
                        "-b", "4096", "-E", "root_owner=0:0", "-d", root, disk, "1024M"], check=True)
        os.link(disk, image)


if __name__ == "__main__":
    main()
