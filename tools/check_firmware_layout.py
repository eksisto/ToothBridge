#!/usr/bin/env python3
"""Check consistency between firmware release asset names and partition tables.

Run before signing a manifest (tools/sign_firmware.py sign). Each asset must
either declare a merged image size that fits its flash, or -- for the SuperMini
variant that ships with a storage partition -- a partition table whose
partitions fit inside the flash it will be written to.

    tools/check_firmware_layout.py --assets DIR --partitions-dir firmware

Exits 1 when a check fails. Asset names follow the release convention
`ToothBridgeFirmware_<flash>MB_<variant>.bin`; see
.github/workflows/firmware-release.yml.
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path

ASSET_RE = re.compile(r"^ToothBridgeFirmware_(?P<flash>\d+MB)_(?P<variant>[A-Z0-9_]+)\.bin$")

# Partition table chosen by each release variant, keyed by the full asset suffix
# "<flash>_<variant>". Variants not listed use the IDF default layout from
# sdkconfig.defaults (no storage partition).
VARIANT_PARTITIONS = {
    "4MB_MBEDTLS_LED48_MSC": "partitions_4mb_storage.csv",
    "8MB_ATECC_SD": "partitions_8mb_storage.csv",
    "16MB_ATECC_SD": "partitions_16mb_storage.csv",
}

FLASH_BYTES = {"2MB": 2 << 20, "4MB": 4 << 20, "8MB": 8 << 20, "16MB": 16 << 20}

# Merged layout: bootloader at 0x0, partition table at 0x8000, app at 0x10000.
PARTITION_TABLE_OFFSET = 0x8000
APP_OFFSET = 0x10000

# IDF partition types that live in the first 0x8000 bytes or are managed by
# the chip itself.
PARTITION_TYPE_APP = "app"
PARTITION_TYPE_DATA = "data"


class CheckError(Exception):
    pass


@dataclass
class Partition:
    name: str
    ptype: str
    subtype: str
    offset: int
    size: int

    @property
    def end(self) -> int:
        return self.offset + self.size


def parse_partitions(path: Path) -> list[Partition]:
    partitions: list[Partition] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        fields = [f.strip() for f in line.split(",") if f.strip()]
        if len(fields) != 5:
            raise CheckError(f"{path}: cannot parse partition line {line!r}")
        name, ptype, subtype, offset, size = fields
        partitions.append(Partition(name, ptype, subtype, int(offset, 0), int(size, 0)))
    if not partitions:
        raise CheckError(f"{path}: no partitions")
    partitions.sort(key=lambda p: p.offset)
    return partitions


def check_partition_table(path: Path, flash_bytes: int) -> list[Partition]:
    """Validates the table and returns its partitions for the caller to reuse."""
    partitions = parse_partitions(path)
    if partitions[0].offset != 0x9000:
        raise CheckError(f"{path}: first partition must start at 0x9000, found "
                         f"0x{partitions[0].offset:x}")
    if partitions[0].ptype != PARTITION_TYPE_DATA or partitions[0].subtype != "nvs":
        raise CheckError(f"{path}: first partition must be the NVS data partition")

    # Starts at the end of the partition table, so a partition overlapping the
    # table or the bootloader is caught by the overlap check below.
    previous_end = 0x9000
    for partition in partitions:
        if partition.offset < previous_end:
            raise CheckError(f"{path}: partition {partition.name} overlaps the previous one "
                             f"(ends at 0x{previous_end:x})")
        if partition.offset % 0x1000:
            raise CheckError(f"{path}: partition {partition.name} is not 4 KB aligned")
        previous_end = partition.end

    if previous_end > flash_bytes:
        raise CheckError(f"{path}: partitions end at 0x{previous_end:x}, beyond the "
                         f"{flash_bytes >> 20} MB flash")
    apps = [p for p in partitions if p.ptype == PARTITION_TYPE_APP]
    if len(apps) != 1:
        raise CheckError(f"{path}: expected exactly one app partition, found {len(apps)}")
    return partitions


def check_asset(path: Path, partitions_dir: Path) -> None:
    match = ASSET_RE.match(path.name)
    if not match:
        raise CheckError(f'{path.name}: expected "ToothBridgeFirmware_<flash>MB_<variant>.bin"')
    flash = match.group("flash")
    if flash not in FLASH_BYTES:
        raise CheckError(f"{path.name}: unknown flash size {flash}")
    flash_bytes = FLASH_BYTES[flash]

    size = path.stat().st_size
    if size > flash_bytes:
        raise CheckError(f"{path.name}: {size} B does not fit in {flash}")

    # The asset must be the merged image (bootloader at 0x0, partition table at
    # 0x8000, app at 0x10000). A plain app image has an image header at 0x0 too,
    # so check the partition table magic as well: the ROM boots a wrong merge
    # with nothing but a silent reset loop.
    data = path.read_bytes()[: PARTITION_TABLE_OFFSET + 2]
    if data[0] != 0xE9:
        raise CheckError(f"{path.name}: no ESP image magic at 0x0 (not a merged bootable image)")
    if data[PARTITION_TABLE_OFFSET:PARTITION_TABLE_OFFSET + 2] != b"\xaa\x50":
        raise CheckError(f"{path.name}: no partition table magic at 0x8000 (app image, not merged)")

    variant = f'{flash}_{match.group("variant")}'
    table = VARIANT_PARTITIONS.get(variant)
    if not table:
        return
    partitions = check_partition_table(partitions_dir / table, flash_bytes)

    # The merged image starts at 0x0, so the app section is size - 0x10000 and
    # must stay inside the app partition.
    app = next(p for p in partitions if p.ptype == PARTITION_TYPE_APP)
    app_bytes = size - APP_OFFSET
    if app_bytes > app.size:
        raise CheckError(f"{path.name}: app section is {app_bytes} B but the app partition "
                         f"({app.name}) holds {app.size} B")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--assets", required=True, type=Path, help="directory with ToothBridgeFirmware_*.bin")
    parser.add_argument("--partitions-dir", type=Path, default=Path("firmware"),
                        help="directory holding partitions_*.csv")
    args = parser.parse_args(argv)

    assets = sorted(args.assets.glob("ToothBridgeFirmware_*.bin"))
    if not assets:
        print(f"error: no ToothBridgeFirmware_*.bin in {args.assets}", file=sys.stderr)
        return 1

    failures = 0
    for asset in assets:
        try:
            check_asset(asset, args.partitions_dir)
            print(f"PASS {asset.name} ({asset.stat().st_size} B)")
        except CheckError as err:
            print(f"FAIL {err}", file=sys.stderr)
            failures += 1
    if failures:
        return 1
    print(f"Firmware layout: PASS ({len(assets)} asset(s))")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
