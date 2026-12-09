#!/usr/bin/env bash
# Build and run the FileBeginPacket string-capacity regression (FIX_PLAN B07-R1).
#
# nanopb sizes a `string` field by its array length *including* the NUL, so
# `max_size:120` only accepted 119 content bytes and a 120 B file name failed
# the whole EncryptedData decode. The test links the real nanopb decoder and the
# real generated schema, so it fails if shared/toothpacket.options drifts below
# what docs/PROTOCOL.md promises while the web client keeps sending that much.
#
# nanopb is not vendored (managed_components/ is a gitignored IDF directory), so
# the script skips with exit 0 and says why when it is absent. CI runs it only
# where nanopb has been fetched; see tools/test_file_begin_bounds.sh in
# docs/FIRMWARE.md "主机侧回归测试".
#
#     tools/test_file_begin_bounds.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NANOPB="$ROOT/firmware/managed_components/nikas-belogolov__nanopb"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-file-begin.XXXXXX")"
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
  "$ROOT/tools/host_tests/file_begin_bounds_test.cpp" \
  "$BUILD_DIR/toothpacket.pb.o" "$BUILD_DIR/pb_decode.o" \
  "$BUILD_DIR/pb_encode.o" "$BUILD_DIR/pb_common.o" \
  -o "$BUILD_DIR/file_begin_bounds_test"

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/file_begin_bounds_test"
