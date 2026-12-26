#!/usr/bin/env bash
# Host checks for the suite-2 identity NVS state machine (docs/FIRMWARE.md,
# "ATECC 身份包装") and the real pqc_mldsa65_public_key_matches.
#
# Runs the real pqc_identity.cpp against the in-memory Preferences stub with
# ASan + UBSan, in two builds: ATECC identity wrap enabled (mocked ATECC KEK)
# and disabled (software variant reading ver=2). No ESP32 or ATECC hardware.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BLE="$ROOT/firmware/components/ble"
SEC="$ROOT/firmware/components/SecureSession"
PQC="$ROOT/firmware/components/pqc"
HOST="$ROOT/tools/host_tests"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-pqc-identity.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

CXX="${CXX:-g++}"
CC="${CC:-gcc}"
CXXFLAGS=(
  -std=c++17
  -O1
  -g
  -Wall
  -Wextra
  -Werror
  -fsanitize=address,undefined
  -fno-omit-frame-pointer
  -fno-sanitize-recover=all
  -pthread
  -I "$HOST/stubs"
  -I "$BLE"
  -I "$SEC"
  -I "$PQC"
  -I "$PQC/common"
  -I "$ROOT/firmware/components/secureMem"
  -I "$HOST"
)

if ! echo '#include <openssl/evp.h>' | "$CXX" -E -x c++ - >/dev/null 2>&1; then
  echo "FAIL: OpenSSL headers not found; install libssl-dev" >&2
  exit 1
fi

COMMON_SRC=(
  "$HOST/pqc_identity_test.cpp"
  "$BLE/pqc_identity.cpp"
  "$BLE/identity_package.cpp"
  "$BLE/identity_wrap.cpp"
  "$SEC/pairing_label.cpp"
  "$HOST/identity_wrap_host_crypto.cpp"
)

"$CXX" "${CXXFLAGS[@]}" \
  -DCONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP=1 \
  "${COMMON_SRC[@]}" -lcrypto \
  -o "$BUILD_DIR/wrap_test"
"$CXX" "${CXXFLAGS[@]}" \
  "${COMMON_SRC[@]}" -lcrypto \
  -o "$BUILD_DIR/software_test"

run_scenarios() {
  local bin="$1"
  shift
  for scenario in "$@"; do
    ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
    UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
      "$bin" "$scenario"
  done
}

run_scenarios "$BUILD_DIR/wrap_test" \
  fresh_wrap \
  fresh_no_kek \
  migrate_v1 \
  migrate_v1_no_kek \
  migrate_v1_write_fail \
  v2_load_cleanup \
  v2_wrong_kek \
  v2_missing_kek \
  v2_pk_mismatch \
  unknown_version \
  v1_corrupt

run_scenarios "$BUILD_DIR/software_test" \
  software_reads_v2 \
  software_v1 \
  software_fresh

# The scenarios above mock pqc_mldsa65_public_key_matches. Compile the real
# implementation against the vendored ML-DSA sources instead.
MATCH_DIR="$BUILD_DIR/match"
mkdir -p "$MATCH_DIR"
RNG="$ROOT/firmware/components/toothRng"
# Put the real toothRng header ahead of the storage stub in stubs/.
"$CXX" -I "$RNG" "${CXXFLAGS[@]}" -c "$HOST/pqc_mldsa65_match_test.cpp" \
  -o "$MATCH_DIR/pqc_mldsa65_match_test.o"
"$CXX" "${CXXFLAGS[@]}" -c "$PQC/pqc_mldsa65.cpp" \
  -o "$MATCH_DIR/pqc_mldsa65.o"
"$CC" -std=c99 -O1 -g -Wall -Wextra \
  -fsanitize=address,undefined -fno-omit-frame-pointer \
  -I "$RNG" -I "$PQC" -I "$PQC/common" \
  -c "$PQC/pqc_randombytes.c" -o "$MATCH_DIR/pqc_randombytes.o"
for src in "$PQC"/mldsa65/*.c "$PQC"/common/fips202.c; do
  "$CC" -std=c99 -O1 -g -Wall -Wextra \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I "$PQC" -I "$PQC/common" \
    -c "$src" -o "$MATCH_DIR/$(basename "${src%.c}").o"
done
"$CXX" "${CXXFLAGS[@]}" "$MATCH_DIR"/*.o \
  -o "$BUILD_DIR/pqc_mldsa65_match_test"
ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
  "$BUILD_DIR/pqc_mldsa65_match_test"

echo "PQC identity NVS state machine and ML-DSA public-key check: PASS"
