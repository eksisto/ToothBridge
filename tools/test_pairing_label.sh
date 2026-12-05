#!/usr/bin/env bash
# Build and run the host-side pairing-label tests (PQC_PLAN.md batch 3).
#
# pairing_label.cpp is the pure truncation/hex part of
# SecureSession::hashKey(); SHA-256 comes from mbedTLS on the device. The test
# has no ESP-IDF dependency, so CI compiles it natively with ASan + UBSan.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-pairing-label.XXXXXX")"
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
  -I "$ROOT/firmware/components/SecureSession"
)

"$CXX" "${CXXFLAGS[@]}" \
  "$ROOT/tools/host_tests/pairing_label_test.cpp" \
  "$ROOT/firmware/components/SecureSession/pairing_label.cpp" \
  -o "$BUILD_DIR/pairing_label_test"

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/pairing_label_test"
