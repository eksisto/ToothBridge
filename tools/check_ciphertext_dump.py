#!/usr/bin/env python3
"""Check that the storage partition dump holds ciphertext, not a filesystem.

Feed this the flash image of the storage partition, not the block device the
host sees over USB MSC. The MSC read path decrypts per sector, so the host
volume is plaintext by construction and always fails these checks.

    python3 tools/check_ciphertext_dump.py storage_dump.bin

Take the dump with the board in download mode:

    esptool.py --chip esp32s3 --port PORT erase_region  # never, for a read
    esptool.py --chip esp32s3 --port PORT read_flash OFFSET SIZE storage_dump.bin

For a partition encrypted by ESP32 flash encryption, add --flash-encrypted.
The volume header is then ciphertext too, so the plaintext-header check is
replaced by "the magic must not appear".

OFFSET and SIZE come from the partition table; the script reads them from
firmware/partitions_4mb_storage.csv unless --partition-offset/--partition-size
are given, so a changed partition table does not silently check the wrong
region.

Exit status: 0 = ciphertext confirmed, 1 = check failed, 2 = usage or geometry.
"""

from __future__ import annotations

import argparse
import collections
import math
import pathlib
import re
import sys

# Layout of the header area, from components/storage/include/storage/VolumeHeader.h.
# The header lives at the END of the partition and is the only plaintext in it:
# copies occupy LBA N-HEADER_SECTORS .. N-1, one 512-byte header in the first
# sector of each 8-sector copy.
HEADER_SECTORS = 16
HEADER_COPY_SECTORS = 8
HEADER_MAGIC = b"TBSTOR01"

SECTOR = 512
ENTROPY_THRESHOLD = 7.0

# Plaintext that a FAT volume cannot avoid containing. Six or more ASCII bytes
# never appear in AES-XTS output by accident.
FAT_MARKERS = (
    b"MSDOS5.0",
    b"FAT12",
    b"FAT16",
    b"FAT32",
    b"NO NAME",
)

MARKERS_FROM_TEST_FILES = (
    b"README.TXT",
    b"PATTERN.BIN",
    b"IMAGE.BMP",
    b"INSIDE.TXT",
    b"ToothBridge MSC spike",
)

CSV = pathlib.Path(__file__).resolve().parent.parent / "firmware" / \
    "partitions_4mb_storage.csv"


def partition_from_csv(name: str = "storage", path: pathlib.Path = CSV):
    for line in path.read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        fields = [f.strip() for f in line.split(",")]
        if len(fields) < 5 or fields[0] != name:
            continue
        return int(fields[3], 0), int(fields[4], 0)
    raise SystemExit(f"no {name!r} row in {path}")


def entropy(data: bytes) -> float:
    counts = collections.Counter(data)
    n = len(data)
    return -sum((c / n) * math.log2(c / n) for c in counts.values())


def describe(data: bytes) -> str:
    return repr(data[:16])


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dump", type=pathlib.Path, help="flash image of the storage partition")
    ap.add_argument("--partition-offset", help="override, e.g. 0x190000")
    ap.add_argument("--partition-size", help="override, e.g. 0x270000")
    ap.add_argument("--threshold", type=float, default=ENTROPY_THRESHOLD,
                    help=f"minimum bits per 512-byte sector (default {ENTROPY_THRESHOLD})")
    ap.add_argument("--flash-encrypted", action="store_true",
                    help="the partition is encrypted by ESP32 flash encryption, "
                         "so the volume header is ciphertext too")
    args = ap.parse_args()

    if args.partition_offset or args.partition_size:
        if not (args.partition_offset and args.partition_size):
            print("need both --partition-offset and --partition-size", file=sys.stderr)
            return 2
        offset, size = int(args.partition_offset, 0), int(args.partition_size, 0)
    else:
        offset, size = partition_from_csv()

    data = args.dump.read_bytes()
    print(f"partition: offset {offset:#x}, size {size} bytes ({size // SECTOR} sectors)")
    print(f"dump:      {args.dump}, {len(data)} bytes")

    if len(data) != size:
        print(f"FAIL: dump is {len(data)} bytes, the partition is {size} bytes", file=sys.stderr)
        volume_bytes = size - HEADER_SECTORS * SECTOR
        if len(data) == volume_bytes:
            print("  this is the MSC volume (partition minus the header area). The host", file=sys.stderr)
            print("  volume is decrypted by the firmware; dump the flash instead.", file=sys.stderr)
        return 2
    if len(data) % SECTOR:
        print("FAIL: not a whole number of 512-byte sectors", file=sys.stderr)
        return 2

    sectors = len(data) // SECTOR
    data_sectors = sectors - HEADER_SECTORS
    data_end = data_sectors * SECTOR

    # --- layer 0: is this the right region, and does it carry a header? ---
    # --- layer 1: no plaintext filesystem markers anywhere ---
    # Runs before the header check so a dump of the host-visible volume is
    # named as such instead of "the header is missing".
    print("\nplaintext markers:")
    found = []
    for marker in FAT_MARKERS + MARKERS_FROM_TEST_FILES:
        count = data.count(marker)
        print(f"  {marker.decode():24} {count}")
        if count:
            found.append(marker)
    if found:
        print("FAIL: plaintext in the dump:", file=sys.stderr)
        for marker in found:
            at = data.index(marker)
            where = f"header area" if at >= data_end else f"data sector {at // SECTOR}"
            print(f"  {marker.decode()} at byte {at} ({where})", file=sys.stderr)
        if data[0] == 0xEB and data[510:512] == b"\x55\xAA":
            print("  sector 0 is a FAT boot sector: this dump is the volume the host sees,",
                  file=sys.stderr)
            print("  which the firmware decrypts. Dump the flash partition instead.",
                  file=sys.stderr)
        return 1

    # --- layer 2: software-XTS header, or no plaintext header when the
    # partition is encrypted by the flash layer ---
    if args.flash_encrypted:
        a = data_end
        b = a + HEADER_COPY_SECTORS * SECTOR
        has_a = data[a:a + len(HEADER_MAGIC)] == HEADER_MAGIC
        has_b = data[b:b + len(HEADER_MAGIC)] == HEADER_MAGIC
        print(f"\nheader: flash-encrypted partition; plaintext magic at "
              f"sector {a // SECTOR}: {has_a}, sector {b // SECTOR}: {has_b}")
        if has_a or has_b:
            print("FAIL: a plaintext volume header is present in a partition that")
            print("  should be encrypted by flash encryption.")
            return 1
        entropy_sectors = range(sectors)
    else:
        a = data_end
        b = a + HEADER_COPY_SECTORS * SECTOR
        has_a = data[a:a + len(HEADER_MAGIC)] == HEADER_MAGIC
        has_b = data[b:b + len(HEADER_MAGIC)] == HEADER_MAGIC
        print(f"\nheader: copy A at sector {a // SECTOR}: {has_a}, "
              f"copy B at sector {b // SECTOR}: {has_b}")
        if not (has_a or has_b):
            print("FAIL: no volume header at the end of the partition.")
            print("  Either this is not the storage partition, or the device never created a")
            print("  volume. Boot it once, then dump again.")
            return 1
        entropy_sectors = range(data_sectors)

    # --- layer 3: every sector that is not erased must look random ---
    checked = erased = 0
    worst = (99.0, -1)
    failures = []
    for lba in entropy_sectors:
        sector = data[lba * SECTOR:(lba + 1) * SECTOR]
        if sector == b"\xff" * SECTOR:
            erased += 1
            continue  # never written since the partition was erased
        checked += 1
        bits = entropy(sector)
        if bits < worst[0]:
            worst = (bits, lba)
        if bits < args.threshold:
            failures.append((lba, bits, sector))

    print(f"\nentropy: {checked} non-erased sectors of {len(entropy_sectors)} "
          f"({erased} erased, threshold {args.threshold:.1f} bits)")
    if not checked:
        print("FAIL: every sector is erased; the device has not written a volume yet.")
        print("  Boot the device once so it creates one, then dump again.")
        return 1
    print(f"  lowest: {worst[0]:.2f} bits at sector {worst[1]}")
    if failures:
        print(f"FAIL: {len(failures)} sector(s) are below the threshold:", file=sys.stderr)
        for lba, bits, sector in failures[:10]:
            print(f"  sector {lba}: {bits:.2f} bits, starts with {describe(sector)}",
                  file=sys.stderr)
        return 1

    if args.flash_encrypted:
        print("\nRESULT: PASS - the flash-encrypted partition holds high-entropy data,")
        print("        no plaintext volume header, and no FAT or test-file strings.")
    else:
        print("\nRESULT: PASS - the partition holds a volume header and high-entropy data,")
        print("        and none of the FAT or test-file strings appear in plaintext.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
