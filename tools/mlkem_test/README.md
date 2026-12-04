# ML-KEM host test harness

Test-only files, not part of the firmware build.

- `nistkat.c`, `nistkatrng.c`, `aes.c/h`: PQClean's NIST KAT harness, copied
  from the same PQClean tree as `firmware/components/pqc/mlkem768`
  (via the `pqcrypto-mlkem 0.1.1` crate). Public domain / CC0.
- `mlkem_cli.c`: small CLI over the vendored `derand` entry points, used by
  `tools/test_mlkem_interop.sh` to check C ↔ TypeScript ↔ Python.
- `interop.py`: Python side of the interop check (`cryptography` >= 50).

Runners:

| Script | What it checks |
|---|---|
| `tools/test_mlkem_kat.sh` | NIST KAT SHA-256 against PQClean `META.yml` |
| `tools/test_mlkem_interop.sh` | Same seed/message produces identical pk/sk/ct/ss across C, noble, cryptography; cross-decapsulation works |

Do not edit the copied PQClean files; replace them from a newer upstream tree
and rerun both scripts.
