#!/usr/bin/env bash
# Release layout gate: every variant with a storage partition table must have
# its app section checked against that table's app partition. A key mismatch
# between the asset name and VARIANT_PARTITIONS silently turns the check off, so
# each mapped variant is exercised with an oversized synthetic image and must
# fail, then with a small image and must pass.
#
#     tools/test_firmware_layout.sh

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-fw-layout.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

PYTHON="${PYTHON:-python3}"

fail() { echo "FAIL: $*" >&2; exit 1; }

make_image() {
  local path="$1" size="$2"
  "$PYTHON" - "$path" "$size" <<'PY'
import sys
from pathlib import Path

path = Path(sys.argv[1])
size = int(sys.argv[2], 0)
data = bytearray(size)
data[0] = 0xE9
data[0x8000:0x8002] = b"\xaa\x50"
path.write_bytes(data)
PY
}

variants=$("$PYTHON" - "$ROOT/tools/check_firmware_layout.py" <<'PY'
import importlib.util
import sys

spec = importlib.util.spec_from_file_location("check_firmware_layout", sys.argv[1])
module = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = module
spec.loader.exec_module(module)
for key in sorted(module.VARIANT_PARTITIONS):
    print(key)
PY
)
[[ -n "$variants" ]] || fail "no VARIANT_PARTITIONS entries found"

# 3 MB + 0x10000 header + 4 KB: exceeds every mapped app partition (largest is
# 3 MB) while still fitting inside the smallest flash (4 MB).
OVERSIZED=$((0x300000 + 0x10000 + 0x1000))
VALID=$((0x10000 + 0x1000))

while IFS= read -r variant; do
  [[ -n "$variant" ]] || continue
  asset="ToothBridgeFirmware_${variant}.bin"

  dir="$WORK/$variant/oversized"
  mkdir -p "$dir"
  make_image "$dir/$asset" "$OVERSIZED"
  if out=$("$PYTHON" "$ROOT/tools/check_firmware_layout.py" \
      --assets "$dir" --partitions-dir "$ROOT/firmware" 2>&1); then
    fail "$variant: oversized app image accepted (partition table not checked)"
  fi
  [[ "$out" == *"app section is"* ]] \
    || fail "$variant: failed for the wrong reason: $out"
  echo "PASS $variant rejects oversized app section"

  dir="$WORK/$variant/valid"
  mkdir -p "$dir"
  make_image "$dir/$asset" "$VALID"
  "$PYTHON" "$ROOT/tools/check_firmware_layout.py" \
    --assets "$dir" --partitions-dir "$ROOT/firmware" > /dev/null \
    || fail "$variant: valid layout rejected"
  echo "PASS $variant accepts fitting app section"
done <<< "$variants"
