#!/usr/bin/env bash
# Build and run SecureSession host tests.
#
# Compiles the real SecureSession.cpp and SlotManager.cpp against host stubs:
# OpenSSL-backed mbedTLS md/gcm and SHA-256/base64, in-memory Preferences, and
# a minimal Arduino/pb surface. Covers the HKDF RFC 5869 vector, every
# mbedtls failure path, the n <= 255 block bound, and a handshake result that
# arrives after the connection epoch changed.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SEC="$ROOT/firmware/components/SecureSession"
STUBS="$ROOT/tools/host_tests/stubs"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-secure-session.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

CXX="${CXX:-g++}"
CXXFLAGS=(
  -std=c++17
  -O1
  -g
  -Wall
  -Wextra
  -Werror
  -Wno-unused-parameter
  -fsanitize=address,undefined
  -fno-omit-frame-pointer
  -fno-sanitize-recover=all
  -pthread
  -ffunction-sections
  -fdata-sections
  -DUSE_SOFTWARE_CRYPTO
  -DSECURE_SESSION_TEST_HOOKS
  -I "$SEC"
  -I "$STUBS"
  -I "$ROOT/firmware/components/stateManager"
  -I "$ROOT/firmware/components/espHID"
  -I "$ROOT/firmware/components/toothPacket"
)

if ! echo '#include <openssl/evp.h>' | "$CXX" -E -x c++ - >/dev/null 2>&1; then
  echo "FAIL: OpenSSL headers not found; install libssl-dev" >&2
  exit 1
fi

"$CXX" "${CXXFLAGS[@]}" -Wl,--gc-sections \
  "$ROOT/tools/host_tests/secure_session_test.cpp" \
  "$SEC/SecureSession.cpp" \
  "$SEC/SlotManager.cpp" \
  "$SEC/pairing_label.cpp" \
  -lcrypto -o "$BUILD_DIR/secure_session_test"

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/secure_session_test"
