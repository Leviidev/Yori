#!/bin/bash
# usage: build.sh <build-dir-with-libdynarmic> <out> [extra clang args]
set -e
B=$1; OUT=$2; shift 2
D=$(cd "$(dirname "$0")" && pwd)
ROOT=${DYNARMIC_SRC:?set DYNARMIC_SRC to the dynarmic checkout}
find_lib() { find "$B" -name "$1" | head -1; }
xcrun clang++ -std=c++20 -O2 "$@" -I"$D" -I"$ROOT/src" -I"$ROOT/externals/mcl/include" -I"$ROOT/externals/fmt/include" \
  -I"$ROOT/externals/oaknut/include" -I"$ROOT/externals/robin-map/include" -I"$B/src" \
  "$D/harness.cpp" "$(find_lib libdynarmic.a)" "$(find_lib libmcl.a)" "$(find_lib libfmt.a)" $(find "$B" -name libZydis.a -o -name libZycore.a) -o "$OUT"
