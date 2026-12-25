# pqc — ML-KEM and ML-DSA (FIPS 203/204)

Vendored reference implementations for the v2 hybrid key exchange and the
suite-2 pure-PQC handshake (`docs/PQC.md`, "旧套件（兼容窗口）" and "Suite 2"). Only the
primitives live here; the handshake state machines are in `components/ble`.

## Source and provenance

- Implementations: PQClean `clean`, pinned at commit
  `0586a824fc0d49df0b6b6e9179d8d15d06d0974f`.
  - `mlkem768/`: `crypto_kem/ml-kem-768/clean`
  - `mlkem1024/`: `crypto_kem/ml-kem-1024/clean`
  - `mldsa65/`: `crypto_sign/ml-dsa-65/clean`
- License: CC0 / public domain. Every tree carries its own `LICENSE` and
  `META.yml` (`mlkem768/`, `mlkem1024/`, `mldsa65/`).
- Each tree's `META.yml` records the upstream implementation commit and the
  NIST KAT hash.

Do not hand-edit the vendored `.c`/`.h` files. Regenerate by copying a newer
PQClean tree, then rerun `tools/test_mlkem_kat.sh`,
`tools/test_mlkem1024_kat.sh` and `tools/test_pq_interop.sh`.

The only local deviation is `common/compat.h`: upstream includes
`<features.h>`, which ESP-IDF's newlib toolchain does not provide at the top
level. Our copy keeps only the `PQCLEAN_PREVENT_BRANCH_HACK`/VLA macros the
clean implementation actually uses.

## API

`pqc.h` exposes:

```c
// ML-KEM-768 (suite 1)
int pqc_keypair(uint8_t *pk, uint8_t *sk);          // 1184 B / 2400 B
int pqc_encaps(uint8_t *ct, uint8_t *ss, const uint8_t *pk);  // 1088 B / 32 B
int pqc_decaps(uint8_t *ss, const uint8_t *ct, const uint8_t *sk);

// ML-KEM-1024 (suite 2)
int pqc_kem1024_keypair(uint8_t *pk, uint8_t *sk);  // 1568 B / 3168 B
int pqc_kem1024_encaps(uint8_t *ct, uint8_t *ss, const uint8_t *pk);  // 1568 B / 32 B
int pqc_kem1024_decaps(uint8_t *ss, const uint8_t *ct, const uint8_t *sk);

// ML-DSA-65 identity (suite 2)
int pqc_mldsa65_keypair(uint8_t *pk, uint8_t *sk);  // 1952 B / 4032 B
int pqc_mldsa65_sign(uint8_t *sig, size_t *siglen, const uint8_t *msg,
                     size_t msg_len, const uint8_t *sk);  // 3309 B
int pqc_mldsa65_verify(const uint8_t *sig, size_t sig_len, const uint8_t *msg,
                       size_t msg_len, const uint8_t *pk);
```

Randomness comes from `toothRngFill()` via the derand entry points and the
`randombytes()` bridge, so callers never depend on PQClean's `randombytes`
policy. ATECC builds read the chip RNG; software builds keep
`esp_fill_random()`. `pqc_randombytes.c` records a failure flag and zeroes the
output because PQClean's `sign.c` ignores the return value; the
`pqc_mldsa65.cpp` wrappers check the flag and reject/zero keypair and signature
outputs.

ML-KEM-768 and ML-KEM-1024 define the same `KYBER_*` macros, so they live in
separate translation units (`pqc.cpp`, `pqc_kem1024.cpp`) that include only
their own tree. Do not add both include directories globally.

## Stack requirements and PqcWorker

ML-DSA-65 is stack-hungry. Measured with host `gcc -fstack-usage -O2`:

| operation | stack |
|---|---|
| `crypto_sign_keypair` | 59,680 B |
| `crypto_sign_signature` | 78,304 B |
| `crypto_sign_verify` | 56,384 B |

`pqc_worker.cpp` therefore runs keygen/sign/verify on a dedicated 96 KiB
task stack allocated from PSRAM. A PSRAM stack must not perform NVS or flash
operations: ESP-IDF asserts in
`esp_task_stack_is_sane_cache_disabled()` when flash caches are disabled.
The worker does pure computation only; identity NVS reads/writes stay on the
24 KiB internal-stack identity task, and `PacketWorker` (32 KiB internal)
keeps FatFS/MSC work.

If you change the vendored ML-DSA parameter set, re-measure these numbers and
update `kWorkerStackBytes` before flashing.

## Validation

- `tools/test_mlkem_kat.sh` / `tools/test_mlkem1024_kat.sh`: PQClean NIST KAT
  hashes match `META.yml` (`535253...` / `f580d8...`).
- `tools/test_mlkem_interop.sh`: ML-KEM-768 C ↔ TypeScript ↔ Python.
- `tools/test_pq_interop.sh`: ML-KEM-1024 and ML-DSA-65 C ↔ TypeScript ↔
  Python; deterministic keygen equality, bidirectional signature verification.
