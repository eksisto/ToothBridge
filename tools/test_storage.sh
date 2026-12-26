#!/usr/bin/env bash
# Build and run the host-side storage tests.
#
# The firmware storage core (volume header, A/B store, XTS block device) is
# IDF-free, so it runs natively here. The crypto backend is swapped for an
# OpenSSL implementation (tools/host_tests/storage_crypto_openssl.cpp); the
# device uses mbedTLS and checks the same vectors in its boot self-test.
#
# The expected values in storage/CryptoVectors.h are generated from the spec by
# tools/storage_vectors.py, so a mismatch means the layout, the XTS tweak or the
# key wrap drifted from docs/SD_STORAGE_PLAN.md.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/toothpaste-storage.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

CXX="${CXX:-g++}"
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
  # KeyStore's RNG hook is compiled out of production images; the host tests
  # are the only build that defines it.
  -DSTORAGE_KEYSTORE_TEST_HOOKS
  -I "$ROOT/firmware/components/storage/include"
  -I "$ROOT/firmware/components/secureMem"
  -I "$ROOT/tools/host_tests"
  -I "$ROOT/tools/host_tests/stubs"
)

if ! echo '#include <openssl/evp.h>' | "$CXX" -E -x c++ - >/dev/null 2>&1; then
  echo "FAIL: OpenSSL headers not found; install libssl-dev" >&2
  exit 1
fi

STORAGE_PORTABLE_SRC=()
while IFS= read -r src; do
  [ -n "$src" ] && STORAGE_PORTABLE_SRC+=("$ROOT/firmware/components/storage/$src")
done < <(
  sed -n '/^set(STORAGE_PORTABLE_SRC/,/^)/p' \
    "$ROOT/firmware/components/storage/storage_sources.cmake" \
    | grep -E '^\s+src/' | sed -E 's/^\s+//; s/\s+$//'
)

if [ ${#STORAGE_PORTABLE_SRC[@]} -eq 0 ]; then
  echo "FAIL: could not read STORAGE_PORTABLE_SRC from storage_sources.cmake" >&2
  exit 1
fi

# STORAGE_PORTABLE_SRC is the platform-neutral set. MbedTlsCrypto.cpp and
# PartitionFlashRegion.cpp need IDF, so the host build substitutes
# storage_crypto_openssl.cpp and storage_fake_flash.h for them. KeyStore.cpp
# includes <Preferences.h>, <esp_log.h> and toothRng.h, which
# tools/host_tests/stubs/ provides in memory.
STORAGE_SOURCES=(
  "${STORAGE_PORTABLE_SRC[@]}"
  "$ROOT/tools/host_tests/storage_crypto_openssl.cpp"
)

run_test() {
  local name="$1"
  local source="$2"

  "$CXX" "${CXXFLAGS[@]}" \
    "${STORAGE_SOURCES[@]}" \
    "$source" \
    -lcrypto -o "$BUILD_DIR/$name"

  ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
  UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
    "$BUILD_DIR/$name"
}

# KeyStore compiles its source branch in, so the eFuse path needs a second build
# of the same sources with the Kconfig macros the device build defines. The
# fake HMAC peripheral in stubs_efuse/ is the only substitute.
run_efuse_test() {
  local name="$1"
  local source="$2"

  "$CXX" "${CXXFLAGS[@]}" \
    -DTOOTHBRIDGE_KEYSTORE_EFUSE_HMAC=1 \
    -DTOOTHBRIDGE_HMAC_KEY_ID=0 \
    -I "$ROOT/tools/host_tests/stubs_efuse" \
    "${STORAGE_SOURCES[@]}" \
    "$source" \
    -lcrypto -o "$BUILD_DIR/$name"

  ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}" \
  UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
    "$BUILD_DIR/$name"
}

run_test storage_card_watcher_test "$ROOT/tools/host_tests/storage_card_watcher_test.cpp"
run_test storage_keystore_test "$ROOT/tools/host_tests/storage_keystore_test.cpp"
run_efuse_test storage_keystore_efuse_test \
  "$ROOT/tools/host_tests/storage_keystore_efuse_test.cpp"
run_test storage_manager_test "$ROOT/tools/host_tests/storage_manager_test.cpp"
run_test storage_header_test "$ROOT/tools/host_tests/storage_header_test.cpp"
run_test storage_sbd_test "$ROOT/tools/host_tests/storage_sbd_test.cpp"
run_test storage_internal_backend_test \
  "$ROOT/tools/host_tests/storage_internal_backend_test.cpp"
run_test storage_sd_test "$ROOT/tools/host_tests/storage_sd_test.cpp"

# The vectors are generated from the spec, so the committed header must match
# what the generator produces today. Catches a hand-edited vector.
if command -v python3 >/dev/null 2>&1 && python3 -c "import cryptography" >/dev/null 2>&1; then
  python3 "$ROOT/tools/storage_vectors.py" > "$BUILD_DIR/CryptoVectors.h"
  if ! diff -u "$ROOT/firmware/components/storage/include/storage/CryptoVectors.h" \
               "$BUILD_DIR/CryptoVectors.h" >&2; then
    echo "FAIL: CryptoVectors.h is out of date; run tools/storage_vectors.py --write" >&2
    exit 1
  fi
  echo "storage vectors: PASS (match tools/storage_vectors.py)"
else
  echo "storage vectors: SKIP (python3 + cryptography not available)"
fi
