#!/usr/bin/env bash
# Host check for the suite-2 rejection state policy (incremental audit L-04).
#
# A rejected suite-2 handshake message during PAIRING must leave the pairing
# window open for a retry; every other device state still drops the link. The
# policy is header-only so the state transition can be tested without NimBLE.
#
#     tools/test_ble_handshake_policy.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-ble-reject-policy.XXXXXX")"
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
  -I "$ROOT/firmware/components/stateManager"
  -I "$ROOT/tools/host_tests/stubs"
)

"$CXX" "${CXXFLAGS[@]}" \
  "$ROOT/tools/host_tests/ble_handshake_policy_test.cpp" \
  -o "$BUILD_DIR/ble_handshake_policy_test"

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/ble_handshake_policy_test"
