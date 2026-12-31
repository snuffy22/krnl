#!/bin/sh
# Package the x86-64 userspace build on krnl. Run from the krnl source tree.
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
set -e
out=build/x86_64
user=$out/user
compiler=$user/rivr_native.elf
test -f "$compiler"
test -f "$user/ext2_sh.elf"

# Back the loop device with tmpfs so writing the image never recurses into
# the ext2 server serving the build tree. Publish only after clean detach.
work=$(mktemp -d /tmp/rootfs.XXXXXXXX)
root=$work/root
attached=
mounted=
pending=
cleanup() {
    if [ -n "$mounted" ]; then umount "$root" || return 1; fi
    if [ -n "$attached" ]; then losetup -d "$loop" || return 1; fi
    if [ -n "$pending" ]; then rm -f "$pending"; fi
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' INT TERM
mkdir "$root"
truncate -s 64M "$work/fs"
loop=$(losetup -f)
losetup "$loop" "$work/fs"
attached=1
mkfs.ext2 -b 4096 "$loop"
mount -t ext2 "$loop" "$root"
mounted=1

mkdir -p "$root/bin" "$root/drv" "$root/etc" "$root/lib/rivr" "$root/lib/firmware" \
    "$root/tmp" "$root/var/log" "$root/var/tmp" "$root/boot" "$root/dev" \
    "$root/mnt" "$root/proc" "$root/srv" "$root/usr/bin" "$root/usr/include"
echo 'Welcome to krnl planB ext2!' > "$root/etc/motd"
echo krnl > "$root/etc/hostname"
printf 'export HOSTNAME=krnl\nexport HTTPD_PORT=8082\n' > "$root/etc/rc"
cp assets/console8x16.psf "$root/etc/"
cp -r lib/firmware/bnx2 "$root/lib/firmware/"
cp rivr/lib/std.rv rivr/lib/math.rv rivr/lib/utf8.rv "$root/lib/rivr/"
cp -r rivr/lib/arch rivr/lib/std rivr/lib/krnl rivr/lib/sys rivr/lib/c "$root/lib/rivr/"
cp -r include/libc/. "$root/usr/include/"

for file in "$user"/ext2_*.elf; do
    name=${file##*/ext2_}
    cp "$file" "$root/bin/${name%.elf}"
done
ln "$root/bin/env" "$root/usr/bin/env"
for bits in 224 256 384 512; do
    ln "$root/bin/shasum" "$root/bin/sha${bits}sum"
done
for file in "$user"/bench_*.elf "$user"/dltest.elf "$user"/hello_rivr.elf; do
    name=${file##*/}
    cp "$file" "$root/bin/${name%.elf}"
done
for file in "$user"/*-drv.elf "$user"/acpi-srv.elf; do
    name=${file##*/}
    cp "$file" "$root/drv/${name%.elf}"
done
for file in "$out"/lib*.so; do
    "$compiler" strip -o "$root/lib/${file##*/}" "$file"
done
"$compiler" strip -o "$root/bin/rivr" "$compiler"
chmod 755 "$root"/bin/* "$root"/drv/* "$root"/lib/*.so

sync
umount "$root"
mounted=
losetup -d "$loop"
attached=
pending=$(mktemp "$out/root.img.XXXXXXXX")
cp "$work/fs" "$pending"
mv -f "$pending" "$out/root.img"
pending=
sync
