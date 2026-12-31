#!/bin/sh
# Compare both native image formats with the x86-64 Python packager.
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$(dirname "$0")/../.."
dir=${1:-build/x86_64-efi}
setup=$dir/hal/bzimage_setup.bin
pe=$dir/krnl_bz.pe
work=$(mktemp -d "$dir/test-mkbz.XXXXXX")
trap 'rm -rf "$work"' EXIT
"${RIVR:-rivr/build/rivr}" -O2 -std=c++20 -lc scripts/selfhost/mkbz.cc -o "$work/mkbz"
python3 scripts/mk_bzimage64.py "$setup" "$pe" "$work/ref.bz" "$work/ref.elf"
"$work/mkbz" "$setup" "$pe" "$work/out.bz" "$work/out.elf"
cmp "$work/ref.bz" "$work/out.bz"
cmp "$work/ref.elf" "$work/out.elf"

# A short section read must fail before either output is created.
head -c 4096 "$pe" > "$work/short.pe"
if "$work/mkbz" "$setup" "$work/short.pe" "$work/bad.bz" 2>"$work/error"; then
    echo 'mkbz accepted a truncated PE' >&2
    exit 1
fi
grep -q 'truncated file' "$work/error"
test ! -e "$work/bad.bz"
echo 'mkbz: bzImage and Multiboot images match'
