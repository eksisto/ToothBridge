#!/usr/bin/env python3
"""Merge the client log and the UART capture into one timeline.

Both inputs start each line with the host clock in the same format:

    2026-12-11T10:15:02.134Z [web s3 t2] [warn] transport: LINK_LOST
    2026-12-11T10:15:02.140Z [fw] I (1234) BLE: disconnect conn=1 reason=8

The default inputs are `.debug/latest.log` and `.debug/uart_latest.log`.
Lines are merged by that timestamp, so a board reboot (whose own RTOS clock
restarts at zero) does not reorder the two sides. When the two files cover
disjoint periods, the merge still runs but warns on stderr: interleaving two
unrelated sessions looks plausible and is worse than no merge at all.

The USB-UART bridge buffers bytes before the host reads them, so two lines
within roughly 5 ms of each other may appear in either order. Treat that
window as unordered and confirm causality with the session id and protocol
sequence numbers, not with the last digit of the timestamp.

    tools/merge_logs.py
    tools/merge_logs.py --host /tmp/latest.log --uart /tmp/uart.log --out /tmp/merged.log
"""

from __future__ import annotations

import argparse
import heapq
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
DEFAULT_HOST = ROOT / ".debug" / "latest.log"
DEFAULT_UART = ROOT / ".debug" / "uart_latest.log"

TIMESTAMP_PREFIX = re.compile(r"^(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z) ")

HEADER = (
    "# merged client and UART logs\n"
    "# timestamps are host clock, ISO-8601 UTC with milliseconds\n"
    "# the USB-UART bridge adds roughly 5 ms of buffering jitter: lines closer\n"
    "# than that may appear in either order\n"
)


def records(path: pathlib.Path, source: int):
    """Yield (timestamp, source, sequence, line) for one log file.

    A line without a timestamp (a wrapped traceback, for example) inherits the
    timestamp of the line before it and stays next to it in file order.
    """
    last_timestamp = ""
    with path.open("r", encoding="utf-8", errors="replace") as stream:
        for sequence, raw in enumerate(stream):
            line = raw.rstrip("\r\n")
            match = TIMESTAMP_PREFIX.match(line)
            if match:
                last_timestamp = match.group(1)
            yield (last_timestamp, source, sequence, line)


def time_range(path: pathlib.Path) -> tuple[str, str] | None:
    """First and last timestamp prefix in a log file, or None when it has none."""
    first = last = None
    with path.open("r", encoding="utf-8", errors="replace") as stream:
        for raw in stream:
            match = TIMESTAMP_PREFIX.match(raw)
            if match:
                if first is None:
                    first = match.group(1)
                last = match.group(1)
    if first is None:
        return None
    return first, last


def warn_on_disjoint_ranges(args) -> None:
    """Both logs are host-clock, so string order is time order in this format."""
    ranges = []
    for path in (args.host, args.uart):
        if path.is_file():
            span = time_range(path)
            if span is not None:
                ranges.append((path, span))
    if len(ranges) != 2:
        return
    (first_path, (first_begin, first_end)), (second_path, (second_begin, second_end)) = ranges
    if first_end < second_begin or second_end < first_begin:
        print(f"warning: {first_path.name} covers {first_begin}..{first_end} but "
              f"{second_path.name} covers {second_begin}..{second_end}; "
              "these look like different runs, so the merge order is meaningless",
              file=sys.stderr)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", type=pathlib.Path, default=DEFAULT_HOST,
                    help="client/Rust log")
    ap.add_argument("--uart", type=pathlib.Path, default=DEFAULT_UART,
                    help="timestamped UART capture")
    ap.add_argument("--out", type=pathlib.Path,
                    help="write the merged log here instead of stdout")
    args = ap.parse_args()

    streams = []
    for path, source in ((args.host, 0), (args.uart, 1)):
        if path.is_file():
            streams.append(records(path, source))
        else:
            print(f"warning: {path} does not exist, skipping", file=sys.stderr)
    if not streams:
        print("error: neither input log exists", file=sys.stderr)
        return 2

    out = args.out.open("w", encoding="utf-8") if args.out else sys.stdout
    warn_on_disjoint_ranges(args)
    try:
        out.write(HEADER)
        for _timestamp, _source, _sequence, line in heapq.merge(*streams):
            out.write(line + "\n")
    finally:
        if args.out:
            out.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
