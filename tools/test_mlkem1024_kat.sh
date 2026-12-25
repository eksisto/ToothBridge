#!/usr/bin/env bash
# NIST KAT check for the vendored ML-KEM-1024 implementation (docs/PQC.md "Suite 2").

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PQ="$ROOT/firmware/components/pqc"
TEST="$ROOT/tools/mlkem_test"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-mlkem1024-kat.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

CC="${CC:-gcc}"
CFLAGS=(-O2 -std=c99 -Wall -Wextra -DPQCLEAN_NAMESPACE=PQCLEAN_MLKEM1024_CLEAN
        -I "$PQ/common" -I "$PQ/mlkem1024" -I "$TEST")

"$CC" "${CFLAGS[@]}" \
  "$TEST/nistkat.c" "$TEST/nistkatrng.c" "$TEST/aes.c" \
  "$PQ"/mlkem1024/*.c "$PQ/common/fips202.c" \
  -o "$BUILD_DIR/nistkat"

"$BUILD_DIR/nistkat" > "$BUILD_DIR/mlkem1024.kat"

EXPECTED="f580d851e5fb27e6876e5e203fa18be4cdbfd49e05d48fec3d3992c8f43a13e6"
if command -v sha256sum >/dev/null 2>&1; then
  ACTUAL="$(sha256sum "$BUILD_DIR/mlkem1024.kat" | awk '{print $1}')"
else
  ACTUAL="$(shasum -a 256 "$BUILD_DIR/mlkem1024.kat" | awk '{print $1}')"
fi

if [[ "$ACTUAL" != "$EXPECTED" ]]; then
  echo "FAIL: ML-KEM-1024 NIST KAT hash mismatch" >&2
  echo "  expected $EXPECTED" >&2
  echo "  actual   $ACTUAL" >&2
  exit 1
fi

echo "ML-KEM-1024 NIST KAT: PASS ($ACTUAL)"
