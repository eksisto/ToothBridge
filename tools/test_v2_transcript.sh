#!/usr/bin/env bash
# Host check for the firmware's v2 transcript encoding.
#
# tools/host_tests/v2_transcript_test.cpp emits the encoded transcript for the
# shared fixed vector; its SHA-256 must match the TypeScript/Python vector.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-v2-transcript.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

CXX="${CXX:-g++}"
CXXFLAGS=(-std=c++17 -O2 -Wall -Wextra -Werror
          -I "$ROOT/firmware/components/ble")

"$CXX" "${CXXFLAGS[@]}" \
  "$ROOT/tools/host_tests/v2_transcript_test.cpp" \
  "$ROOT/firmware/components/ble/v2_transcript.cpp" \
  -o "$BUILD_DIR/v2_transcript_test"

"$BUILD_DIR/v2_transcript_test" > "$BUILD_DIR/transcript.bin"

EXPECTED="9bc7798a59f787e5aad1b45ca16d201290a616df765e5a759c42dde7b042cad7"
if command -v sha256sum >/dev/null 2>&1; then
  ACTUAL="$(sha256sum "$BUILD_DIR/transcript.bin" | awk '{print $1}')"
else
  ACTUAL="$(shasum -a 256 "$BUILD_DIR/transcript.bin" | awk '{print $1}')"
fi

if [[ "$ACTUAL" != "$EXPECTED" ]]; then
  echo "FAIL: v2 transcript vector mismatch" >&2
  echo "  expected $EXPECTED" >&2
  echo "  actual   $ACTUAL" >&2
  exit 1
fi

echo "v2 transcript vector: PASS ($ACTUAL)"
