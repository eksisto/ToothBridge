#!/usr/bin/env python3
"""Capture the board's UART0 console to a file.

The firmware logs to UART0 (GPIO43/44) at 115200. This reads the adapter and
writes as it goes, so the file is usable while the capture is still running:
start it, then reset the board by hand.

    tools/uart_capture.py --seconds 240 --out /tmp/boot.log

This adapter is receive-only in the current rig (board TX -> adapter RX;
DTR/RTS are not wired to EN or GPIO0), so --reset does nothing there. Keep it
for adapters that do have the EN line wired; otherwise the RESET button is the
only way to get a boot log, and download mode always needs BOOT + RESET.
"""

from __future__ import annotations

import argparse
import pathlib
import sys
import time

import serial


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
    ap.add_argument("--out", type=pathlib.Path, help="write the log here instead of stdout")
    args = ap.parse_args()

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

    deadline = time.monotonic() + args.seconds
    total = 0
    sink = args.out.open("wb") if args.out else None
    if args.out:
        print(f"capturing {args.seconds:g}s to {args.out} (Ctrl-C to stop early)", file=sys.stderr)
    try:
        while time.monotonic() < deadline:
            data = port.read(4096)
            if not data:
                continue
            total += len(data)
            if sink:
                sink.write(data)
                sink.flush()  # keep the file usable while the capture runs
            else:
                sys.stdout.write(data.decode("utf-8", "replace"))
                sys.stdout.flush()
    except KeyboardInterrupt:
        pass
    finally:
        port.close()
        if sink:
            sink.close()
            print(f"{total} bytes -> {args.out}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
