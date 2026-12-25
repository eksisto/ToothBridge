#!/usr/bin/env python3
"""Create or inspect the firmware signing key pair (docs/PQC.md "发布资产签名").

    tools/firmware_signing_key.py init --private-key ~/.toothbridge/fwsign.json \\
        --public-key web/src/services/firmware/firmwarePublicKey.json

The private key file holds the 32-byte ML-DSA-65 seed and nothing else. Keep it
outside the repository (it is the release secret). The public key file is
committed: the web app and this tool both read it.

ML-DSA key generation is deterministic in the seed, so a backup of the seed
file is a full backup of the signing identity.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import sys
from pathlib import Path

ALGORITHM = "ML-DSA-65"


def public_key_document(raw: bytes) -> dict:
    return {
        "algorithm": ALGORITHM,
        "publicKey": base64.b64encode(raw).decode(),
        "sha256": hashlib.sha256(raw).hexdigest(),
    }


def init_command(args: argparse.Namespace) -> int:
    from cryptography.hazmat.primitives.asymmetric import mldsa

    if args.private_key.exists() and not args.force:
        print(f"error: {args.private_key} exists; use --force to overwrite (that invalidates "
              f"every published signature)", file=sys.stderr)
        return 1
    seed = os.urandom(32)
    private = mldsa.MLDSA65PrivateKey.from_seed_bytes(seed)
    raw = private.public_key().public_bytes_raw()

    args.private_key.parent.mkdir(parents=True, exist_ok=True)
    args.private_key.write_text(json.dumps({
        "algorithm": ALGORITHM,
        "comment": "Firmware signing secret. Never commit. Losing it means a key rollover.",
        "seed": base64.b64encode(seed).decode(),
    }, indent=2) + "\n", encoding="utf-8")
    args.private_key.chmod(0o600)

    args.public_key.parent.mkdir(parents=True, exist_ok=True)
    args.public_key.write_text(json.dumps(public_key_document(raw), indent=2) + "\n", encoding="utf-8")

    print(f"Private key: {args.private_key} (mode 600, keep it out of git)")
    print(f"Public key:  {args.public_key}")
    print(f"Public key SHA-256: {hashlib.sha256(raw).hexdigest()}")
    return 0


def show_command(args: argparse.Namespace) -> int:
    doc = json.loads(args.public_key.read_text(encoding="utf-8"))
    raw = base64.b64decode(doc["publicKey"])
    if len(raw) != 1952:
        print(f"error: public key is {len(raw)} B, expected 1952", file=sys.stderr)
        return 1
    digest = hashlib.sha256(raw).hexdigest()
    if doc.get("sha256") != digest:
        print(f"error: recorded fingerprint {doc.get('sha256')} does not match {digest}", file=sys.stderr)
        return 1
    print(f"{args.public_key}: {doc['algorithm']} public key, {len(raw)} B")
    print(f"SHA-256: {digest}")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    init = sub.add_parser("init", help="generate a key pair")
    init.add_argument("--private-key", required=True, type=Path)
    init.add_argument("--public-key", required=True, type=Path)
    init.add_argument("--force", action="store_true", help="overwrite an existing private key")
    init.set_defaults(func=init_command)

    show = sub.add_parser("show", help="print the pinned public key fingerprint")
    show.add_argument("--public-key", required=True, type=Path)
    show.set_defaults(func=show_command)

    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
