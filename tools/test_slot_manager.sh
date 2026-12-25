#!/usr/bin/env bash
# Build and run the host-side SlotManager tests (docs/PQC.md "配对身份标签").
#
# Runs the real SlotManager.cpp against an in-memory Preferences stub, so the
# LRU order, slot reuse and the v1 -> v2 label-table migration are exercised
# with ASan + UBSan and no ESP32.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-slot-manager.XXXXXX")"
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
  -I "$ROOT/tools/host_tests/stubs"
  -I "$ROOT/firmware/components/SecureSession"
)

"$CXX" "${CXXFLAGS[@]}" \
  "$ROOT/tools/host_tests/slot_manager_test.cpp" \
  "$ROOT/firmware/components/SecureSession/SlotManager.cpp" \
  -o "$BUILD_DIR/slot_manager_test"

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/slot_manager_test"
