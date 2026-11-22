#!/usr/bin/env bash
#
# Verify the read-only ToothPaste MSC volume on this Linux host.
# Run after tools/flash_supermini.sh and after the board re-enumerates.
#
# Usage: tools/verify_msc.sh [BLOCK_DEVICE]
#   If no device is given, a volume labelled TOOTHPASTE is used; the first
#   spike build has no label yet, so it falls back to a 2.4 MB vfat partition.
set -u

DEV="${1:-}"

if [[ -z "$DEV" ]]; then
  for _ in $(seq 1 30); do
    DEV="$(lsblk -P -o NAME,LABEL,FSTYPE,SIZE -n \
      | grep 'LABEL="TOOTHPASTE"' \
      | sed -n 's/.*NAME="\([^"]*\)".*/\1/p' | head -1)"
    [[ -n "$DEV" ]] && break
    sleep 1
  done
fi

if [[ -z "$DEV" ]]; then
  # First spike build: no volume label. Match the 2.4 MB vfat volume.
  DEV="$(lsblk -P -o NAME,LABEL,FSTYPE,SIZE -n \
    | grep 'FSTYPE="vfat"' | grep 'SIZE="2.4M"' \
    | sed -n 's/.*NAME="\([^"]*\)".*/\1/p' | head -1)"
fi

if [[ -z "$DEV" ]]; then
  echo "FAIL: no ToothPaste block device found" >&2
  echo "USB device:" >&2
  lsusb -d cafe:0001 -v 2>/dev/null | grep -E "bNumInterfaces|bInterfaceClass" >&2 || true
  exit 1
fi

echo "Device: $DEV"
lsblk -f "$DEV"
lsblk -o NAME,LABEL,FSTYPE,SIZE,RO,TRAN -p "$DEV"

MNT="$(findmnt -no TARGET "$DEV" 2>/dev/null || true)"
if [[ -z "$MNT" ]] && command -v udisksctl >/dev/null 2>&1; then
  udisksctl mount -b "$DEV" -o ro >/tmp/mount_out 2>&1 || udisksctl mount -b "$DEV" >/tmp/mount_out 2>&1
  cat /tmp/mount_out
  MNT="$(findmnt -no TARGET "$DEV" 2>/dev/null || true)"
fi
if [[ -z "$MNT" ]]; then
  echo "FAIL: volume not mounted; mount it manually and inspect" >&2
  exit 1
fi

echo "Mount: $MNT"
findmnt -no TARGET,OPTIONS "$DEV"
echo
ls -la "$MNT"
echo

cp "$MNT/README.TXT" /tmp/toothpaste_readme.txt && echo "PASS: README copied"
cp "$MNT/PATTERN.BIN" /tmp/toothpaste_pattern.bin && echo "PASS: PATTERN.BIN copied ($(stat -c%s /tmp/toothpaste_pattern.bin) bytes)"
cp "$MNT/IMAGE.BMP" /tmp/toothpaste_image.bmp && echo "PASS: IMAGE.BMP copied"
cp "$MNT/Long File Name - Test 0123456789.txt" /tmp/toothpaste_long.txt && echo "PASS: long filename copied"
cp "$MNT/FOLDER/INSIDE.TXT" /tmp/toothpaste_inside.txt && echo "PASS: subdirectory copied"

echo -n "BMP type: "; file -b /tmp/toothpaste_image.bmp

echo
# The kernel mounts the volume rw and buffers writes, so a plain touch may
# appear to succeed. conv=fsync forces the WRITE(10) and surfaces the SCSI
# DATA PROTECT error.
if dd if=/dev/zero of="$MNT/should-fail.bin" bs=4096 count=1 conv=fsync 2>/tmp/write_err; then
  echo "FAIL: write unexpectedly succeeded; volume is not read-only" >&2
  exit 1
else
  echo "PASS: write rejected: $(grep -m1 -i 'fsync\|input/output\|输入/输出' /tmp/write_err || tail -1 /tmp/write_err)"
  echo "      (touch may look successful due to page cache; fsync is what fails)"
fi

echo
echo "USB interfaces:"
lsusb -d cafe:0001 -v 2>/dev/null | grep -E "bNumInterfaces|bInterfaceClass|bInterfaceSubClass|bInterfaceProtocol"
