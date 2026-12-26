#!/usr/bin/env bash
#
# Verify the read-only ToothBridge MSC volume on this Linux host.
# Run after tools/flash_supermini.sh and after the board re-enumerates.
#
# Works for both volume kinds: the internal partition carries the compatibility
# test files at the root, an SD card carries only UPLOADS/ (docs/FILE_TRANSFER.md).
# The test-file block is skipped when README.TXT is absent; UPLOADS/ is required
# on both.
#
# Usage: tools/verify_msc.sh [BLOCK_DEVICE]
#   If no device is given, a volume labelled TOOTHBRIDGE is used; the first
#   spike build has no label yet, so it falls back to a 2.4 MB vfat partition.
set -u

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothbridge-verify-msc.XXXXXX")" || exit 1
trap 'rm -rf "$WORK_DIR"' EXIT

DEV="${1:-}"

if [[ -z "$DEV" ]]; then
  for _ in $(seq 1 30); do
    DEV="$(lsblk -P -o NAME,LABEL,FSTYPE,SIZE -n -p \
      | grep 'LABEL="TOOTHBRIDGE"' \
      | sed -n 's/.*NAME="\([^"]*\)".*/\1/p' | head -1)"
    [[ -n "$DEV" ]] && break
    sleep 1
  done
fi

if [[ -z "$DEV" ]]; then
  # First spike build: no volume label. Match the 2.4 MB vfat volume.
  DEV="$(lsblk -P -o NAME,LABEL,FSTYPE,SIZE -n -p \
    | grep 'FSTYPE="vfat"' | grep 'SIZE="2.4M"' \
    | sed -n 's/.*NAME="\([^"]*\)".*/\1/p' | head -1)"
fi

if [[ -z "$DEV" ]]; then
  echo "FAIL: no ToothBridge block device found" >&2
  echo "USB device:" >&2
  lsusb -d cafe:0001 -v 2>/dev/null | grep -E "bNumInterfaces|bInterfaceClass" >&2 || true
  exit 1
fi

echo "Device: $DEV"
lsblk -f "$DEV"
lsblk -o NAME,LABEL,FSTYPE,SIZE,RO,TRAN -p "$DEV"

# The MSC volume must report write-protection at the block layer. This is
# what tud_msc_is_writable_cb() drives in the firmware; RO=0 means the fix is
# missing or the host is still using a stale mount.
RO="$(lsblk -no RO "$DEV" | head -1 | tr -d '[:space:]')"
if [[ "$RO" != "1" ]]; then
  echo "FAIL: block device is not read-only (RO=${RO:-?}); expected RO=1" >&2
  exit 1
fi
echo "PASS: block device reports RO=1"

MNT="$(findmnt -no TARGET "$DEV" 2>/dev/null || true)"
if [[ -z "$MNT" ]] && command -v udisksctl >/dev/null 2>&1; then
  udisksctl mount -b "$DEV" -o ro >"$WORK_DIR/mount_out" 2>&1 || udisksctl mount -b "$DEV" >"$WORK_DIR/mount_out" 2>&1
  cat "$WORK_DIR/mount_out"
  MNT="$(findmnt -no TARGET "$DEV" 2>/dev/null || true)"
fi
if [[ -z "$MNT" ]]; then
  echo "FAIL: volume not mounted; mount it manually and inspect" >&2
  exit 1
fi

echo "Mount: $MNT"
findmnt -no TARGET,OPTIONS "$DEV"
OPTIONS="$(findmnt -no OPTIONS "$DEV" 2>/dev/null || true)"
if ! tr ',' '\n' <<<"$OPTIONS" | grep -qx 'ro'; then
  echo "FAIL: mount is not read-only: $OPTIONS" >&2
  exit 1
fi
echo "PASS: mounted read-only"
echo
ls -la "$MNT"
echo

if [[ -f "$MNT/README.TXT" ]]; then
  cp "$MNT/README.TXT" "$WORK_DIR/toothpaste_readme.txt" && echo "PASS: README copied"
  cp "$MNT/PATTERN.BIN" "$WORK_DIR/toothpaste_pattern.bin" && echo "PASS: PATTERN.BIN copied ($(stat -c%s "$WORK_DIR/toothpaste_pattern.bin") bytes)"
  cp "$MNT/IMAGE.BMP" "$WORK_DIR/toothpaste_image.bmp" && echo "PASS: IMAGE.BMP copied"
  cp "$MNT/Long File Name - Test 0123456789.txt" "$WORK_DIR/toothpaste_long.txt" && echo "PASS: long filename copied"
  cp "$MNT/FOLDER/INSIDE.TXT" "$WORK_DIR/toothpaste_inside.txt" && echo "PASS: subdirectory copied"
  echo -n "BMP type: "; file -b "$WORK_DIR/toothpaste_image.bmp"
else
  # SD volumes do not get the compatibility files: they belong to the internal
  # cache and would pollute a user's card (docs/SD_STORAGE_PLAN.md 5.9).
  echo "SKIP: compatibility test files absent (SD-style volume)"
fi

if [[ -d "$MNT/UPLOADS" ]]; then
  echo "PASS: UPLOADS/ present"
else
  echo "FAIL: UPLOADS/ missing" >&2
  exit 1
fi

echo
# With tud_msc_is_writable_cb() returning false the kernel should mount the
# volume read-only, so this fails immediately with EROFS. If an older firmware
# is still running, the volume may mount rw and only fail at fsync with EIO.
if dd if=/dev/zero of="$MNT/should-fail.bin" bs=4096 count=1 conv=fsync 2>"$WORK_DIR/write_err"; then
  echo "FAIL: write unexpectedly succeeded; volume is not read-only" >&2
  exit 1
else
  echo "PASS: write rejected: $(grep -m1 -i 'read-only\|fsync\|input/output\|只读\|输入/输出' "$WORK_DIR/write_err" || tail -1 "$WORK_DIR/write_err")"
fi

echo
echo "USB interfaces:"
lsusb -d cafe:0001 -v 2>/dev/null | grep -E "bNumInterfaces|bInterfaceClass|bInterfaceSubClass|bInterfaceProtocol"
