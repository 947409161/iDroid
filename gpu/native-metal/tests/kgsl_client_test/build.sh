#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the standalone KGSL client test for Android arm64 (static), from a Linux host with
# aarch64-linux-gnu-g++ (Debian's cross g++). kernel/native_adreno.{h,cpp} is compiled with
# stub log.h/vm.h beside it, so the ikernel process it runs in is replaced by this process.
set -e
here=$(cd "$(dirname "$0")" && pwd)
kernel=$(cd "$here/../../../../kernel" && pwd)
out=${OUT:-$here}
work=${TMPDIR:-/tmp}/nm_kgsl_client_test
rm -rf "$work"
mkdir -p "$work"
cp "$kernel/native_adreno.cpp" "$kernel/native_adreno.h" "$here/main.cpp" "$work/"
cp "$here/stub/"*.h "$work/"
"${CXX:-aarch64-linux-gnu-g++}" -std=c++20 -O2 -Wall -Wextra -static \
  "$work/native_adreno.cpp" "$work/main.cpp" -o "$out/kgsl_client_test"
echo "built $out/kgsl_client_test (push to the phone and run as root: /data/local/tmp/kgsl_client_test)"
