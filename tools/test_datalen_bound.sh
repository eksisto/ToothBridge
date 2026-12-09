#!/usr/bin/env bash
# Build and run the dataLen / plaintext-buffer regression (FIX_PLAN PH-02).
#
# The test links the real nanopb decoder and the real generated schema, so it
# exercises the same code the firmware runs: a DATA_PACKET whose dataLen is far
# larger than its encryptedData must not be decodable by trusting dataLen.
#
# nanopb is not vendored into the repository (managed_components/ is a
# gitignored IDF component-manager directory), so the test builds against
# whatever the local IDF checkout already downloaded. Without it the script
# skips with exit 0 and says why: CI runs the script only where nanopb is
# present.
#
#     tools/test_datalen_bound.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NANOPB="$ROOT/firmware/managed_components/nikas-belogolov__nanopb"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-datalen.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

if [[ ! -f "$NANOPB/include/pb_decode.h" ]]; then
  echo "SKIP: nanopb not present at firmware/managed_components/nikas-belogolov__nanopb"
  echo "      (run 'idf.py reconfigure' in firmware/ once to fetch it)"
  exit 0
fi

CXX="${CXX:-g++}"
CC="${CC:-gcc}"
SAN=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
CFLAGS=(-std=c11 -O1 -g "${SAN[@]}" -I "$NANOPB/include")
CXXFLAGS=(-std=c++17 -O1 -g -Wall -Wextra -Werror "${SAN[@]}"
          -I "$ROOT/firmware/components/toothPacket" -I "$NANOPB/include")

"$CC" "${CFLAGS[@]}" -c "$NANOPB/pb_decode.c" -o "$BUILD_DIR/pb_decode.o"
"$CC" "${CFLAGS[@]}" -c "$NANOPB/pb_encode.c" -o "$BUILD_DIR/pb_encode.o"
"$CC" "${CFLAGS[@]}" -c "$NANOPB/pb_common.c" -o "$BUILD_DIR/pb_common.o"
"$CC" "${CFLAGS[@]}" -c "$ROOT/firmware/components/toothPacket/toothpacket.pb.c" \
  -o "$BUILD_DIR/toothpacket.pb.o"

"$CXX" "${CXXFLAGS[@]}" \
  "$ROOT/tools/host_tests/datalen_bound_test.cpp" \
  "$BUILD_DIR/toothpacket.pb.o" "$BUILD_DIR/pb_decode.o" \
  "$BUILD_DIR/pb_encode.o" "$BUILD_DIR/pb_common.o" \
  -o "$BUILD_DIR/datalen_bound_test"

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/datalen_bound_test"
