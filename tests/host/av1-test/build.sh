#!/bin/sh
# build.sh: AV1 decoder tests -> objs/host/av1-test/{av1_cmp,av1_gen,av1_fuzz}
# Copyright (C) 2026-2027 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
# Usage: build.sh [run [photo.y4m]]; run needs the programs of streams.sh and compares all pictures with dav1d
cd "$(dirname "$0")/../../.." || exit 1
T=tests/host/av1-test O=objs/host/av1-test; mkdir -p "$O"
F="-std=c++20 -pthread -g1 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -Iinclude -Iuser -Ilib"
for p in av1_cmp av1_gen; do rm -f $O/$p; clang++ $F -O2 $T/$p.cc -o $O/$p || exit 1; done
[ "$1" = run ] || exit 0
rm -f $O/av1_fuzz
g++ $F -O1 -fsanitize=address,undefined -fno-sanitize-recover=all $T/av1_fuzz.cc -o $O/av1_fuzz || exit 1
$T/streams.sh "$O/streams" ${2:+"$2"} || exit 1
{
    for f in "$O"/streams/*.obu; do timeout 60 "$O/av1_cmp" "$f" "${f%.obu}.yuv"; done
    $T/known.sh "$O"
    # Random pictures with values that the transforms must not reach can differ, the first of them is 529
    $T/random.sh "$O" 1 500
    timeout 500 "$O/av1_fuzz" 1 1000 "$O"/streams/*.obu || echo "FAIL damaged pictures"
} > "$O/result.txt" 2>&1
grep FAIL "$O/result.txt" && exit 1
echo "all $(grep -c ^OK "$O/result.txt") AV1 tests passed"
