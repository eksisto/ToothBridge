#!/usr/bin/env python3
"""Capture the board's UART0 console with host timestamps.

The firmware logs to UART0 (GPIO43/44) at 115200. This reads the adapter and
writes one line per event, prefixed with the host clock in the same format the
client log uses:

    2026-12-11T10:15:02.140Z [fw] I (1234) BLE: conn=1 connected

Start it, then reset the board by hand:

    tools/uart_capture.py --seconds 240

The default output is `.debug/uart_latest.log` in the repository root. Every
line is also echoed to stdout unless --quiet is given. `tools/merge_logs.py`
merges this file with `.debug/latest.log` by timestamp.

This adapter is receive-only in the current rig (board TX -> adapter RX;
DTR/RTS are not wired to EN or GPIO0), so --reset does nothing there. Keep it
for adapters that do have the EN line wired; otherwise the RESET button is the
only way to get a boot log, and download mode always needs BOOT + RESET.
"""

from __future__ import annotations

import argparse
import codecs
import datetime
import pathlib
import sys
import time

import serial

ROOT = pathlib.Path(__file__).resolve().parents[1]
DEFAULT_OUT = ROOT / ".debug" / "uart_latest.log"

# A line longer than this never got its newline: wrong baud rate, or binary
# noise from the ROM loader. Splitting keeps memory bounded and the log honest.
MAX_LINE = 8192


def host_timestamp() -> str:
    """ISO-8601 UTC at millisecond precision, e.g. 2026-12-11T10:15:02.140Z."""
    now = datetime.datetime.now(datetime.timezone.utc)
    return now.isoformat(timespec="milliseconds").replace("+00:00", "Z")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--seconds", type=float, default=8.0, help="capture window")
    ap.add_argument("--line", choices=("rts", "dtr"), default="rts",
                    help="which modem line drives EN when --reset is given")
    ap.add_argument("--reset", action="store_true",
                    help="pulse EN before capturing (no-op on a receive-only adapter)")
    ap.add_argument("--out", type=pathlib.Path, default=DEFAULT_OUT,
                    help="timestamped log file")
    ap.add_argument("--no-file", action="store_true",
                    help="print to stdout only, do not write .debug/uart_latest.log")
    ap.add_argument("--quiet", action="store_true", help="do not echo lines to stdout")
    args = ap.parse_args()

    if args.no_file and args.quiet:
        ap.error("--no-file with --quiet leaves no output; drop one of them")
    if args.no_file and args.out != DEFAULT_OUT:
        ap.error("--out is ignored with --no-file; drop one of them")

    try:
        port = serial.Serial(args.port, args.baud, timeout=0.2)
    except serial.SerialException as exc:
        print(f"cannot open {args.port}: {exc}", file=sys.stderr)
        return 1

    # Leave both lines deasserted so the chip is not held in reset and GPIO0
    # stays high. TinyUSB owns the USB PHY, so nothing else drives these.
    port.dtr = False
    port.rts = False

    if args.reset:
        line = port.rts if args.line == "rts" else port.dtr
        setattr(port, args.line, True)
        time.sleep(0.15)
        setattr(port, args.line, False)

    sink = None
    if not args.no_file:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        sink = args.out.open("w", encoding="utf-8")

    decoder = codecs.getincrementaldecoder("utf-8")("replace")
    pending = ""
    total = 0

    def emit(line: str) -> None:
        text = f"{host_timestamp()} [fw] {line}"
        if sink is not None:
            sink.write(text + "\n")
            sink.flush()  # keep the file usable while the capture runs
        if not args.quiet:
            sys.stdout.write(text + "\n")
            sys.stdout.flush()

    deadline = time.monotonic() + args.seconds
    if sink is not None:
        print(f"capturing {args.seconds:g}s to {args.out} (Ctrl-C to stop early)",
              file=sys.stderr)
    else:
        print(f"capturing {args.seconds:g}s (Ctrl-C to stop early)", file=sys.stderr)
    try:
        while time.monotonic() < deadline:
            data = port.read(4096)
            if not data:
                continue
            total += len(data)
            pending += decoder.decode(data)
            while "\n" in pending:
                line, pending = pending.split("\n", 1)
                emit(line.rstrip("\r"))
            # A wrong baud rate or binary noise arrives without newlines. Emit
            # such a run instead of buffering it forever, so a misconfigured
            # capture shows garbage rather than an empty file.
            while len(pending) > MAX_LINE:
                emit(pending[:MAX_LINE] + " [split: no newline in 8192 chars]")
                pending = pending[MAX_LINE:]
    except KeyboardInterrupt:
        pass
    finally:
        pending += decoder.decode(b"", final=True)
        remainder = pending.rstrip("\r")
        if remainder:
            emit(remainder)
        port.close()
        if sink is not None:
            sink.close()
        destination = f" -> {args.out}" if sink is not None else ""
        print(f"{total} bytes{destination}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
