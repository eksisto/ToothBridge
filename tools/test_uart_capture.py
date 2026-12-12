#!/usr/bin/env python3
"""Host-side checks for tools/uart_capture.py, with no serial hardware.

A pty pair stands in for the adapter, so the same open/read/emit path runs as
against a real port:

  - a tty that refuses DTR/RTS still captures (the current receive-only rig);
  - a run without a newline is split at 8192 characters and the tail is kept;
  - a UTF-8 character split across two read() calls is reassembled;
  - losing the port exits non-zero, keeps the lines already written and names
    the cause instead of printing a traceback.

    .venv/bin/python tools/test_uart_capture.py

Linux only: pty semantics differ elsewhere.
"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import os
import pathlib
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools" / "uart_capture.py"


def load_capture():
    spec = importlib.util.spec_from_file_location("uart_capture", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


class NoModemControl:
    """A port whose DTR/RTS setters behave like a pty without modem lines."""

    port = "/dev/fake"

    def __setattr__(self, name: str, value) -> None:
        if name in ("dtr", "rts"):
            raise OSError(25, "Inappropriate ioctl for device")
        super().__setattr__(name, value)


def check_modem_lines_are_optional(module) -> None:
    stderr = io.StringIO()
    with contextlib.redirect_stderr(stderr):
        usable = module.deassert_modem_lines(NoModemControl())

    assert usable is False, "a port without DTR/RTS must report them unusable"
    assert "continuing without them" in stderr.getvalue(), stderr.getvalue()


def check_open_error_hint(module) -> None:
    assert "another capture process" in module.open_error_hint(
        "could not open port /dev/ttyUSB0: could not open port: [Errno 16] "
        "device reports readiness to read but returned no data "
        "(device disconnected or multiple access on port?)"
    )
    assert module.open_error_hint("no such device") == ""


def write_all(fd: int, data: bytes) -> None:
    view = memoryview(data)
    while view:
        written = os.write(fd, view)
        view = view[written:]


def start_capture(port_path: str, out_path: pathlib.Path, seconds: float) -> subprocess.Popen:
    return subprocess.Popen(
        [
            sys.executable,
            str(SCRIPT),
            "--port", port_path,
            "--seconds", str(seconds),
            "--out", str(out_path),
            "--quiet",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )


def wait_for_output(out_path: pathlib.Path, proc: subprocess.Popen) -> None:
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if out_path.exists():
            return
        if proc.poll() is not None:
            break
        time.sleep(0.02)
    raise AssertionError("capture did not open its output file")


def captured_lines(out_path: pathlib.Path) -> list[str]:
    text = out_path.read_text(encoding="utf-8")
    return [line.split("[fw] ", 1)[1] for line in text.splitlines() if "[fw] " in line]


def wait_for_line(out_path: pathlib.Path, proc: subprocess.Popen, expected: str) -> None:
    """Block until `expected` reaches the file, instead of sleeping a fixed time.

    A loaded CI runner can miss a sleep-based window; the capture writes and
    flushes each line, so the line's arrival is the ready signal.
    """
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if out_path.exists() and expected in captured_lines(out_path):
            return
        if proc.poll() is not None:
            break
        time.sleep(0.02)
    raise AssertionError(
        f"capture never emitted {expected!r}; last lines: {captured_lines(out_path)[-3:]}"
    )


def check_pty_capture(module) -> None:
    """Drive one capture through every line-shaping path the script owns."""
    max_line = module.MAX_LINE
    # No newline: the run is cut at MAX_LINE and the excess is kept for the next
    # line, so the total the script was fed must survive a split plus a newline.
    run_length = max_line + 808
    marker = f"[split: no newline in {max_line} chars]"

    master, slave = os.openpty()
    port_path = os.ttyname(slave)
    with tempfile.TemporaryDirectory() as tmp:
        out_path = pathlib.Path(tmp) / "uart.log"
        proc = start_capture(port_path, out_path, seconds=10.0)
        try:
            wait_for_output(out_path, proc)

            write_all(master, b"hello world\n")
            wait_for_line(out_path, proc, "hello world")

            # No newline yet: the run must be cut at MAX_LINE, and the tail kept
            # so the newline that arrives later terminates it.
            write_all(master, b"a" * run_length)
            wait_for_line(out_path, proc, "a" * max_line + " " + marker)
            write_all(master, b"\n")
            # The tail is run_length - max_line characters of "a".
            wait_for_line(out_path, proc, "a" * (run_length - max_line))

            # Split a multi-byte character across two writes (the decoder has to
            # keep the first two bytes until the rest arrives).
            text = "跨read重组".encode("utf-8")
            write_all(master, text[:2])
            time.sleep(0.2)
            write_all(master, text[2:] + b"\n")
            wait_for_line(out_path, proc, "跨read重组")

            _, stderr = proc.communicate(timeout=20)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()
            os.close(master)
            os.close(slave)

        assert proc.returncode == 0, f"capture exited {proc.returncode}: {stderr}"
        # The pty rejects TIOCMBIS, so this also proves DTR/RTS are optional.
        assert "cannot control DTR/RTS" in stderr, stderr

        lines = captured_lines(out_path)
        assert "hello world" in lines, lines
        split = [line for line in lines if marker in line]
        assert split == ["a" * max_line + " " + marker], [line[:40] for line in split]
        assert "a" * (run_length - max_line) in lines, [line[:20] for line in lines]
        assert "跨read重组" in lines, lines


def check_lost_port_keeps_partial_output() -> None:
    master, slave = os.openpty()
    port_path = os.ttyname(slave)
    with tempfile.TemporaryDirectory() as tmp:
        out_path = pathlib.Path(tmp) / "uart.log"
        proc = start_capture(port_path, out_path, seconds=10.0)
        try:
            wait_for_output(out_path, proc)
            write_all(master, b"before the failure\n")
            wait_for_line(out_path, proc, "before the failure")
            # The adapter was unplugged: reads on the slave now fail with EIO.
            os.close(master)
            master = -1
            _, stderr = proc.communicate(timeout=20)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()
            if master >= 0:
                os.close(master)
            os.close(slave)

        assert proc.returncode == 1, f"a lost port must exit 1, got {proc.returncode}: {stderr}"
        assert "serial read failed:" in stderr, stderr
        assert "Traceback" not in stderr, stderr
        # The line captured before the failure stays in the file.
        assert "before the failure" in captured_lines(out_path)


def main() -> int:
    if not sys.platform.startswith("linux"):
        print(f"SKIP: pty capture test is Linux-only (host is {sys.platform})")
        return 0

    module = load_capture()
    check_modem_lines_are_optional(module)
    print("PASS DTR/RTS unavailable is a warning, not an exit")
    check_open_error_hint(module)
    print("PASS open/read hint names the other capture process")
    check_pty_capture(module)
    print("PASS pty capture: split at 8192 and UTF-8 across reads")
    check_lost_port_keeps_partial_output()
    print("PASS lost port exits non-zero and keeps written lines")
    print("uart capture: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
