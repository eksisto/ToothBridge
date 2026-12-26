#!/usr/bin/env bash
# Host checks for the ATECC identity wrap construction.
#
# The device backend uses mbedTLS; this test substitutes an OpenSSL backend
# implementing identity_wrap_crypto.h and runs the shared logic under ASan
# and UBSan. No ESP32 or ATECC hardware is needed.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BLE="$ROOT/firmware/components/ble"
HOST="$ROOT/tools/host_tests"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-identity-wrap.XXXXXX")"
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
  -I "$BLE"
  -I "$ROOT/firmware/components/secureMem"
  -I "$HOST"
)

if ! echo '#include <openssl/evp.h>' | "$CXX" -E -x c++ - >/dev/null 2>&1; then
  echo "FAIL: OpenSSL headers not found; install libssl-dev" >&2
  exit 1
fi

"$CXX" "${CXXFLAGS[@]}" \
  "$HOST/identity_wrap_test.cpp" \
  "$BLE/identity_wrap.cpp" \
  "$HOST/identity_wrap_host_crypto.cpp" \
  -lcrypto -o "$BUILD_DIR/identity_wrap_test"

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/identity_wrap_test"

echo "Identity wrap: PASS"
