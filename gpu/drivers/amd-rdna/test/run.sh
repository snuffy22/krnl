#!/bin/sh
# Host tests. Optional arguments are directories containing uncompressed firmware.
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$(dirname "$0")/../../../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
drv=gpu/drivers/amd-rdna
build_test() {
    name=$1
    shift
    "${CXX:-g++}" -std=c++20 -O2 -Wall -Wextra -Werror -ffunction-sections -Wl,--gc-sections \
        -Iinclude -Iuser -Igpu "$drv/test/${name}_test.cc" "$@" -o "$tmp/$name"
    "$tmp/$name"
}
build_test fw "$drv"/rdna_discovery.cc
build_test discovery "$drv"/rdna_discovery.cc
build_test cursor -Ii2c "$drv"/rdna_dcn.cc "$drv"/rdna_discovery.cc
for dir in "$@"; do "$tmp/fw" "$dir"; done
build_test gart
build_test queue "$drv"/rdna_queue.cc
build_test gfx11 "$drv"/rdna_gfx11.cc
build_test smu "$drv"/rdna_smu.cc "$drv"/rdna_gfx11.cc "$drv"/rdna_discovery.cc
build_test gfx_ring "$drv"/rdna_gfx_ring.cc
build_test draw "$drv"/rdna_draw.cc
build_test format "$drv"/rdna_format.cc gpu/core/pipe.cc
build_test pipe "$drv"/rdna_cg.cc "$drv"/rdna_format.cc gpu/core/shader/ir.cc gpu/core/pipe.cc
build_test plan "$drv"/rdna_format.cc gpu/core/pipe.cc
"$drv"/test/cg_test.sh
"$drv"/test/graphics_test.sh
"$drv"/test/vertex_test.sh
"$drv"/test/tess_gs_test.sh
"$drv"/test/fragment_test.sh
"$drv"/test/depth_test.sh
