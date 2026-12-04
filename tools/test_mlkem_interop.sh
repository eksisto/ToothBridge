#!/usr/bin/env bash
# ML-KEM-768 cross-implementation interoperability check.
#
# Builds a small CLI from the vendored C sources, then checks:
#   C <-> TypeScript (noble, web/node_modules)
#   C <-> Python (cryptography >= 50, .venv)
#
#     tools/test_mlkem_interop.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PQ="$ROOT/firmware/components/pqc"
TEST="$ROOT/tools/mlkem_test"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-mlkem-interop.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

CC="${CC:-gcc}"
CFLAGS=(-O2 -std=c99 -Wall -Wextra
        -I "$PQ/common" -I "$PQ/mlkem768")

"$CC" "${CFLAGS[@]}" \
  "$TEST/mlkem_cli.c" \
  "$PQ"/mlkem768/*.c "$PQ/common/fips202.c" \
  -o "$BUILD_DIR/mlkem_cli"

command -v node >/dev/null 2>&1 || {
  echo "error: node is required for the TypeScript interop check" >&2
  exit 1
}
if [[ -x "$ROOT/.venv/bin/python" ]]; then
  PYTHON="$ROOT/.venv/bin/python"
else
  PYTHON="${PYTHON:-python3}"
fi

( cd "$ROOT/web" && node scripts/mlkem-interop.mjs "$BUILD_DIR/mlkem_cli" )
"$PYTHON" "$TEST/interop.py" "$BUILD_DIR/mlkem_cli"
