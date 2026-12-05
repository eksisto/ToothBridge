#!/usr/bin/env python3
"""C <-> Python interoperability check for suite 2 (ML-KEM-1024, ML-DSA-65).

Run with the CLI built by tools/test_pq_interop.sh:
    python tools/pqc_test/interop.py /path/to/pqc_cli

Requires cryptography >= 50.
"""

import subprocess
import sys

from cryptography.hazmat.primitives.asymmetric import mldsa, mlkem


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
        print("usage: interop.py <pqc_cli>", file=sys.stderr)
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

    # --- ML-KEM-1024 ---
    seed = bytes(range(64))
    message = bytes(range(0x80, 0xA0))
    c_keys = run(cli, "kem-keygen", seed.hex())
    priv = mlkem.MLKEM1024PrivateKey.from_seed_bytes(seed)
    pub = priv.public_key()
    check(pub.public_bytes_raw().hex() == c_keys["pk"], "ML-KEM-1024 keygen: public key matches C")

    ss, ct = pub.encapsulate()
    check(run(cli, "kem-decaps", ct.hex(), c_keys["sk"])["ss"] == ss.hex(),
          "ML-KEM-1024: C decapsulates Python ciphertext")

    c_enc = run(cli, "kem-encaps", c_keys["pk"], message.hex())
    check(priv.decapsulate(bytes.fromhex(c_enc["ct"])).hex() == c_enc["ss"],
          "ML-KEM-1024: Python decapsulates C ciphertext")

    # --- ML-DSA-65 ---
    dsa_seed = bytes((i * 3) & 0xFF for i in range(32))
    msg = b"toothpaste-v3 interop vector"
    c_dsa = run(cli, "dsa-keygen", dsa_seed.hex())
    dsa_priv = mldsa.MLDSA65PrivateKey.from_seed_bytes(dsa_seed)
    check(dsa_priv.public_key().public_bytes_raw().hex() == c_dsa["pk"],
          "ML-DSA-65 keygen: public key matches C")

    c_sig = bytes.fromhex(run(cli, "dsa-sign", c_dsa["sk"], msg.hex())["sig"])
    dsa_priv.public_key().verify(c_sig, msg)
    check(True, "ML-DSA-65: Python verifies C signature")

    py_sig = dsa_priv.sign(msg)
    check(run(cli, "dsa-verify", c_dsa["pk"], msg.hex(), py_sig.hex())["ok"] == "1",
          "ML-DSA-65: C verifies Python signature")

    tampered = bytes([msg[0] ^ 1]) + msg[1:]
    check(run(cli, "dsa-verify", c_dsa["pk"], tampered.hex(), py_sig.hex())["ok"] == "0",
          "ML-DSA-65: C rejects a signature over a modified message")
    try:
        dsa_priv.public_key().verify(py_sig, tampered)
        check(False, "ML-DSA-65: Python rejects a signature over a modified message")
    except Exception:
        check(True, "ML-DSA-65: Python rejects a signature over a modified message")

    if failures:
        print(f"Suite-2 C<->Python interop: FAILED ({failures})", file=sys.stderr)
        return 1
    print("Suite-2 C<->Python interop: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
