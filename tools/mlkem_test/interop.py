#!/usr/bin/env python3
"""C <-> Python ML-KEM-768 interoperability check.

Run with the C CLI built by tools/test_mlkem_interop.sh:

    python tools/mlkem_test/interop.py /path/to/mlkem_cli

Uses `cryptography` >= 50 (ML-KEM-768 support). Note its encapsulate()
returns (shared_secret, ciphertext).
"""

import subprocess
import sys

from cryptography.hazmat.primitives.asymmetric import mlkem


def run(cli: str, *args: str) -> dict[str, str]:
    out = subprocess.run([cli, *args], check=True, capture_output=True, text=True).stdout
    fields: dict[str, str] = {}
    for line in out.strip().splitlines():
        key, _, value = line.partition("=")
        if value:
            fields[key] = value
    return fields


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: interop.py <mlkem_cli>", file=sys.stderr)
        return 2
    cli = sys.argv[1]

    failures = 0

    def check(cond: bool, what: str) -> None:
        nonlocal failures
        if cond:
            print(f"PASS {what}")
        else:
            failures += 1
            print(f"FAIL {what}", file=sys.stderr)

    seed = bytes(range(64))
    message = bytes(range(0x80, 0xA0))

    # 1. Same 64-byte seed -> same public key.
    c_keys = run(cli, "keygen", seed.hex())
    priv = mlkem.MLKEM768PrivateKey.from_seed_bytes(seed)
    pub = priv.public_key()
    check(pub.public_bytes_raw().hex() == c_keys["pk"], "keygen(seed): public key matches C")

    # 2. Python encapsulates, C decapsulates.
    ss, ct = pub.encapsulate()
    c_dec = run(cli, "decaps", ct.hex(), c_keys["sk"])
    check(c_dec["ss"] == ss.hex(), "C decapsulates Python ciphertext")

    # 3. C encapsulates deterministically, Python decapsulates.
    c_enc = run(cli, "encaps", c_keys["pk"], message.hex())
    check(priv.decapsulate(bytes.fromhex(c_enc["ct"])).hex() == c_enc["ss"],
          "Python decapsulates C ciphertext")

    if failures:
        print(f"ML-KEM-768 C<->Python interop: FAILED ({failures})", file=sys.stderr)
        return 1
    print("ML-KEM-768 C<->Python interop: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
