#!/usr/bin/env bash
# NIST KAT check for the vendored ML-KEM-768 implementation.
#
# Builds PQClean's nistkat harness against firmware/components/pqc and
# compares the output SHA-256 with the value recorded in the vendored META.yml
# (the same hash PQClean publishes for this implementation).
#
#     tools/test_mlkem_kat.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PQ="$ROOT/firmware/components/pqc"
TEST="$ROOT/tools/mlkem_test"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-mlkem-kat.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

CC="${CC:-gcc}"
CFLAGS=(-O2 -std=c99 -Wall -Wextra -DPQCLEAN_NAMESPACE=PQCLEAN_MLKEM768_CLEAN
        -I "$PQ/common" -I "$PQ/mlkem768" -I "$TEST")

"$CC" "${CFLAGS[@]}" \
  "$TEST/nistkat.c" "$TEST/nistkatrng.c" "$TEST/aes.c" \
  "$PQ"/mlkem768/*.c "$PQ/common/fips202.c" \
  -o "$BUILD_DIR/nistkat"

"$BUILD_DIR/nistkat" > "$BUILD_DIR/mlkem768.kat"

EXPECTED="5352539586b6c3df58be6158a6250aeff402bd73060b0a3de68850ac074c17c3"
if command -v sha256sum >/dev/null 2>&1; then
  ACTUAL="$(sha256sum "$BUILD_DIR/mlkem768.kat" | awk '{print $1}')"
else
  ACTUAL="$(shasum -a 256 "$BUILD_DIR/mlkem768.kat" | awk '{print $1}')"
fi

if [[ "$ACTUAL" != "$EXPECTED" ]]; then
  echo "FAIL: ML-KEM-768 NIST KAT hash mismatch" >&2
  echo "  expected $EXPECTED" >&2
  echo "  actual   $ACTUAL" >&2
  exit 1
fi

echo "ML-KEM-768 NIST KAT: PASS ($ACTUAL)"
