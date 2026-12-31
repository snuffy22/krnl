#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
disk=${1:-build/selfhost/dev.img}
kernel=${2:-build/selfhost/krnl.bzImage}
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    set -- -accel kvm -cpu host
else
    set -- -accel tcg -cpu max
fi
exec qemu-system-x86_64 -machine pc "$@" -m 1024M -smp 2 -nographic -monitor none \
    -no-reboot -net none -drive "file=$disk,format=raw,if=none,id=hd0" \
    -device virtio-blk-pci,drive=hd0,disable-modern=on -kernel "$kernel" -append root=/dev/blk0
