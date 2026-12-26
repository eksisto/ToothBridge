#!/usr/bin/env bash
# Build and run the mscSpike upload-name tests.
#
# The sanitizer is header-only so the host test compiles the same code the
# firmware uses, without IDF, FatFS or USB.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-msc-names.XXXXXX")"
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
  -I "$ROOT/firmware/components/mscSpike"
)

"$CXX" "${CXXFLAGS[@]}" \
  "$ROOT/tools/host_tests/msc_spike_name_test.cpp" \
  -o "$BUILD_DIR/msc_spike_name_test"

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/msc_spike_name_test"
