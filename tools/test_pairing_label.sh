#!/usr/bin/env bash
# Build and run the host-side pairing-label tests (docs/PQC.md "配对身份标签").
#
# pairing_label.cpp is the pure truncation/hex part of
# SecureSession::hashKey(); SHA-256 comes from mbedTLS on the device. The test
# has no ESP-IDF dependency, so CI compiles it natively with ASan + UBSan.
#
# The label definition is pinned by shared/pairing_label_vectors.txt: this
# script computes SHA-256 over each AUTH payload with coreutils (independent of
# both the firmware and the browser) and feeds the digest to the C++ test, which
# checks the rendering. A test that only re-renders a hard-coded digest would
# still pass if hashKey() started hashing the decoded key bytes instead of the
# base64 string (B03-O6).

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VECTORS="$ROOT/shared/pairing_label_vectors.txt"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-pairing-label.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

if ! command -v sha256sum >/dev/null 2>&1 && ! command -v openssl >/dev/null 2>&1; then
  echo "FAIL: need sha256sum or openssl to pin the label vectors" >&2
  exit 1
fi

sha256_hex() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum | awk '{print $1}'
  else
    openssl dgst -sha256 -hex | awk '{print $NF}'
  fi
}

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

# One `<payload> <label>` per line; `#` lines are comments.
args=()
while read -r payload label; do
  [[ -z "${payload:-}" || "$payload" == \#* ]] && continue
  [[ -n "${label:-}" ]] || { echo "FAIL: vector line without a label: $payload" >&2; exit 1; }

  # The canonical form is part of the contract: the firmware hashes the ASCII
  # string it received, so an unpadded or re-encoded variant of the same key is
  # a different identity. Decode/re-encode round trip, and require the one
  # prefix the protocol allows (0x04 = uncompressed P-256 point).
  if command -v base64 >/dev/null 2>&1; then
    reencoded="$(printf '%s' "$payload" | base64 -d 2>/dev/null | base64 | tr -d '\n')"
    [[ "$reencoded" == "$payload" ]] \
      || { echo "FAIL: $payload is not canonical padded base64 (got $reencoded)" >&2; exit 1; }
    [[ "$(printf '%s' "$payload" | base64 -d | head -c1 | od -An -tu1 | tr -d ' ')" == "4" ]] \
      || { echo "FAIL: $payload does not decode to a 0x04-prefixed key" >&2; exit 1; }
  fi

  # The payload is the ASCII base64 string itself, not the decoded key: that
  # is what the firmware hashes (docs/PROTOCOL.md, "AUTH 载荷的字节形式").
  digest="$(printf '%s' "$payload" | sha256_hex)"
  [[ "${digest:0:32}" == "$label" ]] \
    || { echo "FAIL: SHA-256($payload) = ${digest:0:32}, vector says $label" >&2; exit 1; }
  args+=("$digest" "$label")
done < "$VECTORS"

ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/pairing_label_test" "${args[@]}"
