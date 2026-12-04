# pqc — ML-KEM-768 (FIPS 203)

Vendored reference implementation for the v2 hybrid key exchange
(`docs/PQC_PLAN.md`, batch 2). Only the KEM primitives live here; the
handshake state machine is in `components/ble`.

## Source and provenance

- Implementation: PQClean `crypto_kem/ml-kem-768/clean`, the portable C
  ("clean") variant. No AVX2/AArch64 code is vendored.
- Obtained from the `pqcrypto-mlkem` 0.1.1 crate (crates.io), which bundles
  PQClean. Upstream implementation commit recorded in `META.yml`
  (`pq-crystals/kyber` 10b478fc3cc4ff6215eb0b6a11bd758bf0929cbd).
- License: CC0 / public domain (`LICENSE`). Keccak code is public domain.

Do not hand-edit the vendored `.c`/`.h` files. Regenerate by copying a newer
PQClean tree, then rerun `tools/test_mlkem_kat.sh`.

The only local deviation is `common/compat.h`: upstream includes
`<features.h>`, which ESP-IDF's newlib toolchain does not provide at the top
level. Our copy keeps only the `PQCLEAN_PREVENT_BRANCH_HACK`/VLA macros the
clean implementation actually uses.

## API

`pqc.h` exposes exactly three functions:

```c
int pqc_keypair(uint8_t *pk, uint8_t *sk);          // 1184 B / 2400 B
int pqc_encaps(uint8_t *ct, uint8_t *ss, const uint8_t *pk);  // 1088 B / 32 B
int pqc_decaps(uint8_t *ss, const uint8_t *ct, const uint8_t *sk);
```

Randomness comes from `esp_fill_random` via the derand entry points, so
callers never depend on PQClean's `randombytes` policy. `pqc_randombytes.c`
exists only to satisfy the non-derand symbols in the vendored `kem.c`.

## Validation

- `tools/test_mlkem_kat.sh` builds PQClean's `nistkat` harness against these
  sources and checks the output SHA-256 against `META.yml`
  (`5352539586b6c3df58be6158a6250aeff402bd73060b0a3de68850ac074c17c3`).
- `tools/test_mlkem_interop.sh` checks C ↔ TypeScript ↔ Python
  compatibility: keygen from the same 64-byte seed, encaps/decaps across
  implementations.
