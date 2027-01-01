#!/bin/sh
# Build the AArch64 playback probe after a full krnl userland build.
# Copyright (C) 2027 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$(dirname "$0")/../.."
libs=build/aarch64
out=${OUT:-$libs/videoplay}
mkdir -p "$out"
for name in SDL GL rivr cxx c usr; do
    if [ ! -f "$libs/lib$name.a" ]; then
        echo "Missing $libs/lib$name.a. Build an AArch64 image with full rivr tools first." >&2
        exit 1
    fi
done
target="--target=aarch64-unknown-none-elf -ffreestanding -fno-pic -fno-pie -ftls-model=local-exec -ffunction-sections -fdata-sections"
clang++ $target -Iinclude -Iuser -Ilib -Iinclude/c++ -Iinclude/libc -Igpu \
    ${MEDIA_CXXFLAGS:-} \
    -std=c++20 -O2 -fno-exceptions -fno-rtti -fno-use-cxa-atexit -fno-c++-static-destructors \
    -nostdinc++ -c tests/videoplay/main.cc -o "$out/main.o"
clang++ $target -Iinclude -Iuser -Ilib -Iinclude/c++ -Iinclude/libc -Igpu \
    -std=c++20 -O2 -fno-exceptions -fno-rtti -nostdinc++ \
    -c user/common/video.cc -o "$out/video.o"
# The SDK may also install shared libraries alongside the static archives.
ld.lld -static -T user/user64.ld -z max-page-size=4096 --gc-sections -nostdlib -o "$out/videoplay" \
    "$out/main.o" "$out/video.o" ${MEDIA_LIBS:-} -L"$libs" -lSDL -lGL -lrivr -lcxx -lc -lusr
echo "Built $out/videoplay"
