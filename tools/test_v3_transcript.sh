#!/usr/bin/env bash
# Host checks for the suite-2 identity package and transcript encoders
# (docs/PQC.md "Suite 2").
#
# The transcript hashes are cross-checked against Python/TypeScript vectors so
# a field-order change on one side cannot pass unnoticed.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BLE="$ROOT/firmware/components/ble"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-v3.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

CXX="${CXX:-g++}"
CXXFLAGS=(-std=c++17 -O1 -g -Wall -Wextra -Werror
          -fsanitize=address,undefined -fno-omit-frame-pointer
          -fno-sanitize-recover=all
          -I "$BLE")

"$CXX" "${CXXFLAGS[@]}" \
  "$ROOT/tools/host_tests/identity_package_test.cpp" \
  "$BLE/identity_package.cpp" \
  -o "$BUILD_DIR/identity_package_test"

"$CXX" "${CXXFLAGS[@]}" \
  "$ROOT/tools/host_tests/v3_transcript_test.cpp" \
  "$BLE/v3_transcript.cpp" \
  -o "$BUILD_DIR/v3_transcript_test"

hash() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  else
    shasum -a 256 "$1" | awk '{print $1}'
  fi
}

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/identity_package_test"

declare -A EXPECTED=(
  [board]=68a0dd778f5f2f4bf10c7f162d5961bf9872a45cd1dda20a023f948695e25bc9
  [client]=062ee48e09057faad01148ee7cec701f1daf9b496826e223f35187965b33322c
  [transcript]=76abe19943b4c86b812c58d271f597183ce09e99cdf1b699401c78aecf864868
)

for mode in board client transcript; do
  "$BUILD_DIR/v3_transcript_test" "$mode" > "$BUILD_DIR/$mode.bin"
  actual="$(hash "$BUILD_DIR/$mode.bin")"
  if [[ "$actual" != "${EXPECTED[$mode]}" ]]; then
    echo "FAIL: v3 $mode vector mismatch" >&2
    echo "  expected ${EXPECTED[$mode]}" >&2
    echo "  actual   $actual" >&2
    exit 1
  fi
  echo "v3 $mode vector: PASS ($actual)"
done

echo "Suite-2 encoding vectors: PASS"
