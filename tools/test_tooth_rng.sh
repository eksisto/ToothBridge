#!/usr/bin/env bash
# Host checks for components/toothRng.
#
# Builds two ASan + UBSan binaries:
#   * software backend against the deterministic ESP RNG stub,
#   * ATECC backend against a fake cryptoauthlib that injects failures, test
#     patterns and overlapping calls.
#
# No ESP32 or ATECC hardware is needed.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RNG="$ROOT/firmware/components/toothRng"
HOST="$ROOT/tools/host_tests"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-tooth-rng.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

CC="${CC:-gcc}"
CXX="${CXX:-g++}"
CFLAGS=(
  -std=c99
  -O1
  -g
  -Wall
  -Wextra
  -Werror
  -fsanitize=address,undefined
  -fno-omit-frame-pointer
  -fno-sanitize-recover=all
  -I "$RNG"
)
CXXFLAGS=(
  -std=c++17
  -O1
  -g
  -Wall
  -Wextra
  -Werror
  -fsanitize=address,undefined
  -fno-omit-frame-pointer
  -fno-sanitize-recover=all
  -pthread
  -I "$RNG"
  -I "$HOST"
  -I "$HOST/stubs"
)

"$CC" "${CFLAGS[@]}" -c "$RNG/toothRng_status.c" \
  -o "$BUILD_DIR/toothRng_status.o"

"$CXX" "${CXXFLAGS[@]}" -DTEST_SOFTWARE_BACKEND \
  "$BUILD_DIR/toothRng_status.o" \
  "$RNG/toothRng_soft.cpp" \
  "$HOST/tooth_rng_test.cpp" \
  -o "$BUILD_DIR/tooth_rng_soft_test"

"$CXX" "${CXXFLAGS[@]}" \
  "$BUILD_DIR/toothRng_status.o" \
  "$RNG/toothRng_atecc.cpp" \
  "$HOST/tooth_rng_test.cpp" \
  -o "$BUILD_DIR/tooth_rng_atecc_test"

for bin in tooth_rng_soft_test tooth_rng_atecc_test; do
  ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
  UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
    "$BUILD_DIR/$bin"
done

echo "toothRng host tests: PASS"
