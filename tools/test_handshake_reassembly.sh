#!/usr/bin/env bash
# Build and run the host-side handshake reassembler tests.
#
# The reassembler is plain C++ with no ESP-IDF dependencies, so it can be
# compiled natively with ASan + UBSan. CI runs this script (see
# .github/workflows/ci.yml); local use:
#
#     tools/test_handshake_reassembly.sh
#
# The suite also replays shared/handshake_vectors.txt. The web and Python
# tests read the same file, which is what keeps the three implementations
# from drifting apart.
#
# The build artifacts go to a temporary directory, never into the repository.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-handshake-test.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

CXX="${CXX:-g++}"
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
  -I "$ROOT/firmware/components/ble"
  -I "$ROOT/firmware/components/secureMem"
)

"$CXX" "${CXXFLAGS[@]}" \
  "$ROOT/tools/host_tests/handshake_reassembly_test.cpp" \
  "$ROOT/firmware/components/ble/handshake_reassembly.cpp" \
  -o "$BUILD_DIR/handshake_reassembly_test"

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/handshake_reassembly_test" "$ROOT/shared/handshake_vectors.txt"
