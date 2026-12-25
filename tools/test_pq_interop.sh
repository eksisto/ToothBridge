#!/usr/bin/env bash
# Suite-2 cross-implementation interoperability (docs/PQC.md "Suite 2").
#
# Builds the C CLI from the vendored PQClean sources, then checks:
#   C <-> TypeScript (noble ML-KEM-1024 / ML-DSA-65)
#   C <-> Python (cryptography >= 50)
#
#     tools/test_pq_interop.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PQ="$ROOT/firmware/components/pqc"
TEST="$ROOT/tools/pqc_test"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-pq-interop.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

CC="${CC:-gcc}"
CFLAGS=(-O2 -std=c99 -Wall -Wextra
        -I "$PQ" -I "$PQ/common")

"$CC" "${CFLAGS[@]}" \
  "$TEST/pqc_cli.c" \
  "$PQ"/mlkem1024/*.c "$PQ"/mldsa65/*.c "$PQ/common/fips202.c" \
  -o "$BUILD_DIR/pqc_cli"

command -v node >/dev/null 2>&1 || {
  echo "error: node is required for the TypeScript interop check" >&2
  exit 1
}
if [[ -x "$ROOT/.venv/bin/python" ]]; then
  PYTHON="$ROOT/.venv/bin/python"
else
  PYTHON="${PYTHON:-python3}"
fi

( cd "$ROOT/web" && node scripts/pqc-interop.mjs "$BUILD_DIR/pqc_cli" )
"$PYTHON" "$TEST/interop.py" "$BUILD_DIR/pqc_cli"
