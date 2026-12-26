#!/usr/bin/env bash
#
# Flash the SuperMini MSC-spike firmware over the native USB ROM bootloader
# or the CH340 UART adapter.
#
# Usage:
#   tools/flash_supermini.sh [PORT] [--watch SECONDS] [--erase-storage]
#
# Set BUILD_DIR to flash a different variant from the same script:
#   BUILD_DIR=firmware/build_16mb_sd tools/flash_supermini.sh --watch 300
#
# If PORT is omitted, /dev/ttyACM0 (native USB-Serial/JTAG) and
# /dev/ttyUSB0 (CH340) are probed. The board must be in download mode:
#   - native USB: hold BOOT, tap RESET, release BOOT (or replug with BOOT held)
#   - CH340: hold BOOT, tap RESET, release BOOT
# --watch keeps probing until the board shows up (default 0, probe once).
# --erase-storage erases the internal storage partition at 0x190000, which is
# sized for the 4 MB variant. It only applies to that layout; the 16 MB board
# keeps its volume and reformats it from the App instead.
set -u

PROBE_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothbridge-flash-supermini.XXXXXX")" || exit 1
trap 'rm -rf "$PROBE_DIR"' EXIT

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# The build directory defaults to the SuperMini variant. The 16 MB custom
# board with the SD backend is flashed from build_16mb_sd, so allow an override.
BUILD_DIR="${BUILD_DIR:-$ROOT/firmware/build_supermini}"
# ESP-IDF location. Override IDF_EXPORT with the export.sh of your install; the
# default covers the ESP-IDF installer's standard location. IDF_TOOLS_PATH only
# needs setting when the toolchain lives somewhere other than ~/.espressif.
IDF_EXPORT="${IDF_EXPORT:-$HOME/esp/esp-idf/export.sh}"
export IDF_TOOLS_PATH="${IDF_TOOLS_PATH:-$HOME/.espressif}"

if [[ ! -f "$BUILD_DIR/ToothBridge.bin" ]]; then
  echo "error: $BUILD_DIR/ToothBridge.bin not found; build first:" >&2
  echo "  cd firmware && idf.py -B build_supermini -D SDKCONFIG=sdkconfig_supermini -D SDKCONFIG_DEFAULTS='sdkconfig.defaults;sdkconfig.defaults.4mb_mbedtls_led48;sdkconfig.defaults.4mb_mbedtls_led48_msc' build" >&2
  exit 1
fi

# shellcheck disable=SC1091
source "$IDF_EXPORT" >/dev/null 2>&1

PORT=""
WATCH=0
ERASE_STORAGE=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    --watch) WATCH="${2:-300}"; shift 2 ;;
    --erase-storage) ERASE_STORAGE=1; shift ;;
    -*) echo "unknown option: $1" >&2; exit 2 ;;
    *) PORT="$1"; shift ;;
  esac
done

probe() {
  local port="$1" before="$2"
  esptool.py --chip esp32s3 --port "$port" --before "$before" --baud 115200 \
    --connect-attempts 2 chip_id >"$PROBE_DIR/probe.log" 2>&1
}

find_board() {
  local ports=()
  if [[ -n "$PORT" ]]; then
    ports=("$PORT")
  else
    [[ -e /dev/ttyACM0 ]] && ports+=(/dev/ttyACM0)
    [[ -e /dev/ttyUSB0 ]] && ports+=(/dev/ttyUSB0)
  fi
  for p in "${ports[@]}"; do
    [[ -e "$p" ]] || continue
    if probe "$p" no_reset; then
      echo "$p no_reset"
      return 0
    fi
    if probe "$p" default_reset; then
      echo "$p default_reset"
      return 0
    fi
  done
  return 1
}

echo "Looking for ESP32-S3 in download mode..."
deadline=$((SECONDS + WATCH))
while true; do
  if found="$(find_board)"; then
    port="${found%% *}"
    before="${found##* }"
    echo "Found board on $port (--before $before)"
    if [[ "$ERASE_STORAGE" == "1" ]]; then
      echo "Erasing storage partition (0x190000..0x400000)..."
      esptool.py --chip esp32s3 --port "$port" --before "$before" --after no_reset \
        erase_region 0x190000 0x270000
    fi
    echo "Flashing..."
    ( cd "$BUILD_DIR" && esptool.py --chip esp32s3 --port "$port" -b 460800 \
        --before "$before" --after hard_reset write_flash @flash_args )
    rc=$?
    if [[ $rc -eq 0 ]]; then
      echo "Flash OK. Waiting for USB re-enumeration..."
      sleep 12
      lsusb -d cafe:0001 -v 2>/dev/null | grep -E "bNumInterfaces|bInterfaceClass" || true
      echo
      echo "Block devices with label TOOTHBRIDGE:"
      lsblk -o NAME,LABEL,FSTYPE,SIZE,TRAN -p -n | grep -i toothbridge || true
      echo
      echo "Next: tools/verify_msc.sh"
      exit 0
    fi
    echo "Flash failed (esptool exit $rc)" >&2
    exit $rc
  fi
  if (( SECONDS >= deadline )); then
    break
  fi
  sleep 2
done

echo "No board in download mode." >&2
echo "Put the board into download mode:" >&2
echo "  - hold BOOT, tap RESET, release BOOT" >&2
echo "  - native USB re-enumerates as /dev/ttyACM0; CH340 stays /dev/ttyUSB0" >&2
echo "Then rerun: $0 --watch 300" >&2
exit 1
