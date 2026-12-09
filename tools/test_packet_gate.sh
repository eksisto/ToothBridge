#!/usr/bin/env bash
# Build and run the host-side data-path gate tests (FIX_PLAN PH-01/PH-03).
#
# packet_gate.h is the admission rule the firmware applies before it decrypts a
# DATA_PACKET: a session key must exist, the packet's suite must match the
# session's, and a MousePacket's num_frames must equal the decoded frames_count.
# Both rules were reachable from an unpaired peer, so the boundaries are pinned
# natively with ASan + UBSan, no board required.
#
#     tools/test_packet_gate.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-packet-gate.XXXXXX")"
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
)

"$CXX" "${CXXFLAGS[@]}" \
  "$ROOT/tools/host_tests/packet_gate_test.cpp" \
  -o "$BUILD_DIR/packet_gate_test"

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/packet_gate_test"
