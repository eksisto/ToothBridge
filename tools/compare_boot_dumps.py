#!/usr/bin/env python3
"""Compare two flash dumps of the storage partition taken across two boots.

This is the log-free way to check that the device master key is created once
and read back afterwards. A device that regenerates the master key cannot
unwrap the volume key that the existing volume header holds, so it rebuilds the
volume: the header's key material changes and the data area is rewritten.

The criterion: the header fields that carry the volume key (volume_id,
hkdf_salt, gcm_nonce, wrapped_key, gcm_tag) must be identical in both dumps, and
the data area should not change at all.

    esptool.py ... read_flash OFFSET SIZE /tmp/boot1.bin
    # power-cycle or reset the board, let it finish booting
    esptool.py ... read_flash OFFSET SIZE /tmp/boot2.bin
    python3 tools/compare_boot_dumps.py /tmp/boot1.bin /tmp/boot2.bin

Exit status: 0 = same volume key across both boots, 1 = changed, 2 = usage.
"""

from __future__ import annotations

import argparse
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from check_ciphertext_dump import (  # noqa: E402
    HEADER_COPY_SECTORS,
    HEADER_MAGIC,
    HEADER_SECTORS,
    SECTOR,
    partition_from_csv,
)

# Field offsets inside the 512-byte header, from
# components/storage/src/VolumeHeader.cpp (kOff*). The sizes come from
# components/storage/include/storage/StorageCrypto.h.
FIELDS = (
    # name, offset, length
    ("seq", 12, 4),
    ("flags", 36, 4),
    ("volume_id", 20, 16),
    ("hkdf_salt", 40, 16),
    ("gcm_nonce", 56, 12),
    ("wrapped_key", 68, 64),
    ("gcm_tag", 132, 16),
)
KEY_MATERIAL = ("volume_id", "hkdf_salt", "gcm_nonce", "wrapped_key", "gcm_tag")


def load_header(data: bytes) -> dict[str, bytes]:
    """Return the fields of the newest valid header copy in this dump."""
    data_sectors = len(data) // SECTOR - HEADER_SECTORS
    best = None
    for copy in range(2):
        start = (data_sectors + copy * HEADER_COPY_SECTORS) * SECTOR
        sector = data[start:start + SECTOR]
        if sector[:len(HEADER_MAGIC)] != HEADER_MAGIC:
            continue
        fields = {name: sector[off:off + size] for name, off, size in FIELDS}
        seq = int.from_bytes(fields["seq"], "little")
        if best is None or seq > int.from_bytes(best["seq"], "little"):
            best = fields
    if best is None:
        raise SystemExit("FAIL: no volume header (TBSTOR01) in the dump")
    return best


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("first", type=pathlib.Path, help="dump after the first boot")
    ap.add_argument("second", type=pathlib.Path, help="dump after the next boot")
    args = ap.parse_args()

    _, size = partition_from_csv()
    dumps = []
    for path in (args.first, args.second):
        data = path.read_bytes()
        if len(data) != size:
            print(f"FAIL: {path} is {len(data)} bytes, the partition is {size}",
                  file=sys.stderr)
            return 2
        dumps.append(data)
    first, second = dumps

    ha, hb = load_header(first), load_header(second)
    print("volume header:")
    changed = []
    for name, _, _ in FIELDS:
        same = ha[name] == hb[name]
        value = ha[name].hex() if name in KEY_MATERIAL else int.from_bytes(ha[name], "little")
        print(f"  {name:12} {'same' if same else 'CHANGED':8} {value}")
        if not same and name in KEY_MATERIAL:
            changed.append(name)

    data_end = (len(first) // SECTOR - HEADER_SECTORS) * SECTOR
    differing = [lba for lba in range(data_end // SECTOR)
                 if first[lba * SECTOR:(lba + 1) * SECTOR]
                 != second[lba * SECTOR:(lba + 1) * SECTOR]]
    print(f"\ndata area: {len(differing)} of {data_end // SECTOR} sectors differ")
    if differing:
        print(f"  first difference at sector {differing[0]}")

    if changed:
        print(f"\nRESULT: FAIL - the volume key material changed ({', '.join(changed)}).",
              file=sys.stderr)
        print("  Either the master key was regenerated, or the volume was rebuilt. Both",
              file=sys.stderr)
        print("  contradict \"the master key is created once and read back afterwards\".",
              file=sys.stderr)
        return 1

    if differing:
        print("\nRESULT: PASS on the master key (same volume key in both dumps), but the")
        print("        data area changed between boots. A read-only volume should not")
        print("        write anything on boot; check what the second boot modified.")
        return 0

    print("\nRESULT: PASS - same volume key and no writes between the two boots.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
