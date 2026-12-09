#!/usr/bin/env python3
"""Signed firmware manifest for ToothBridge (PQC_PLAN.md batch 4).

Two subcommands:

    sign    read the release binaries, write manifest.json + manifest.json.sig
    verify  re-read the binaries, check the signature, the file list and hashes

Both take the pinned public key from web/src/services/firmware/firmwarePublicKey.json
unless --public-key says otherwise, so verification never runs unsigned by accident.

The manifest is a JSON document. Its canonical bytes are what ML-DSA-65 signs:
UTF-8 JSON with sorted keys, no whitespace, no trailing newline. The same bytes
are produced by web/src/services/firmware/manifest.ts, so the browser can verify
without re-serializing.

Trust model (see docs/PQC_PLAN.md, "固件真实性"):

- The signing key never leaves the release environment. Only the public key is
  committed (web/src/services/firmware/firmwarePublicKey.json) and documented.
- A signature over the manifest covers every binary through its SHA-256, so a
  single 3.3 KB signature covers the whole release.
- This does not make secure boot quantum-safe: the ESP32-S3 ROM only verifies
  RSA-3072. The signature protects the download path, not the flash contents.

Requires cryptography >= 50 (ML-DSA-65).
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import re
import sys
from pathlib import Path

MANIFEST_NAME = "manifest.json"
SIGNATURE_NAME = "manifest.json.sig"
MANIFEST_VERSION = 1
ALGORITHM = "ML-DSA-65"
BOARD_PREFIX = "ToothBridgeFirmware_"

MANIFEST_FIELDS = {"version", "tag", "boards"}
BOARD_FIELDS = {"board", "file", "label", "flashSize", "size", "sha256"}
# Added by web/scripts/fetch-firmware.mjs to the copy it serves; not signed.
SERVED_ONLY_FIELDS = {"signature"}

# The tag is a git tag (firmware-release.yml passes $GITHUB_REF_NAME straight
# through) and the browser uses it as a URL path segment (`/firmware/<tag>/`),
# so it may not contain `/`, `..`, whitespace or any character the client
# rejects. web/src/services/firmware/manifest.ts carries the same pattern.
# \Z rather than $: Python's $ also matches before a trailing newline, and
# JavaScript's does not. Without this a tag with a stray "\n" would pass the
# release gate and be rejected by every client.
TAG_PATTERN = re.compile(r"^fw-v\d+\.\d+\.\d+(?:[-.][0-9A-Za-z.-]+)?(?:\+[0-9A-Za-z.-]+)?\Z")
# The browser stores size as a JS number, so anything above 2**53 - 1 cannot be
# represented there and would fail the round trip through JSON.
SIZE_LIMIT = 2**53 - 1
# Mirrors validateBoard()'s /^\d+MB$/ in web/src/services/firmware/manifest.ts.
FLASH_SIZE = re.compile(r"^\d+MB$")
SHA256_HEX = re.compile(r"^[0-9a-f]{64}$")

# json.dumps(ensure_ascii=True) escapes non-ASCII characters while
# JSON.stringify emits them raw, so the two canonical forms would differ.
PRINTABLE_ASCII = re.compile(r"^[\x20-\x7e]*$")

# Where the pinned public key lives next to this script. Both subcommands default
# to it, so `verify <dir>` cannot silently run without a signature check.
DEFAULT_PUBLIC_KEY = Path(__file__).resolve().parent.parent / "web" / "src" / "services" / "firmware" / "firmwarePublicKey.json"


def require_ascii(value: object, where: str = "manifest") -> None:
    """Reject anything the TypeScript verifier cannot canonicalize identically."""
    if isinstance(value, str):
        if not PRINTABLE_ASCII.match(value):
            raise SystemExit(f"error: {where} must be printable ASCII: {value!r}")
    elif isinstance(value, dict):
        for key, item in value.items():
            require_ascii(key, where)
            require_ascii(item, f"{where}.{key}")
    elif isinstance(value, list):
        for index, item in enumerate(value):
            require_ascii(item, f"{where}[{index}]")


def check_manifest_shape(manifest: dict) -> None:
    """Reject any manifest the browser would reject.

    This is the release-side gate. `verify` runs it before checking the
    signature and `sign` runs it before writing anything, so a shape the client
    refuses can never reach a release: the browser's rules are duplicated here
    on purpose, and tools/test_firmware_manifest.sh holds the two in sync.
    """
    unknown = set(manifest) - MANIFEST_FIELDS - SERVED_ONLY_FIELDS
    if unknown:
        raise SystemExit(f"error: manifest.json has unknown field(s): {', '.join(sorted(unknown))}")
    version = manifest.get("version")
    if isinstance(version, bool) or not isinstance(version, int) or version != MANIFEST_VERSION:
        raise SystemExit(f"error: manifest.json version must be {MANIFEST_VERSION}, got {version!r}")
    tag = manifest.get("tag")
    if not isinstance(tag, str) or not TAG_PATTERN.match(tag):
        raise SystemExit(
            f"error: manifest.json tag {tag!r} is not a fw-v<major>.<minor>.<patch> tag; "
            "the release workflow passes $GITHUB_REF_NAME and the browser reads it as a path segment"
        )
    boards = manifest.get("boards")
    if not isinstance(boards, list):
        raise SystemExit("error: manifest.json has no boards list")
    if not boards:
        raise SystemExit("error: manifest.json lists no boards")
    seen: set[str] = set()
    for index, board in enumerate(boards):
        if not isinstance(board, dict):
            raise SystemExit(f"error: manifest.json board #{index} is not an object")
        unknown = set(board) - BOARD_FIELDS
        if unknown:
            raise SystemExit(
                f"error: manifest.json board #{index} has unknown field(s): {', '.join(sorted(unknown))}"
            )
        missing = BOARD_FIELDS - set(board)
        if missing:
            raise SystemExit(
                f"error: manifest.json board #{index} is missing field(s): {', '.join(sorted(missing))}"
            )
        _check_board(board, index, seen)


def _check_board(board: dict, index: int, seen: set[str]) -> None:
    """Board-level rules, mirroring validateBoard() in the browser."""
    where = f"manifest.json board #{index}"
    name = board["file"]
    if not isinstance(name, str) or not name:
        raise SystemExit(f"error: {where} file must be a non-empty string")
    if not name.startswith(BOARD_PREFIX) or not name.endswith(".bin"):
        raise SystemExit(f'error: {where}: file name must be "{BOARD_PREFIX}*.bin", got {name!r}')
    if "/" in name or "\\" in name or ".." in name:
        raise SystemExit(f"error: {where}: file name must not contain a path, got {name!r}")
    if name in seen:
        raise SystemExit(f"error: {where}: duplicate file {name}")
    seen.add(name)

    digest = board["sha256"]
    if not isinstance(digest, str) or not SHA256_HEX.fullmatch(digest.lower()):
        raise SystemExit(f"error: {where}: sha256 must be 64 hex characters, got {digest!r}")

    size = board["size"]
    if isinstance(size, bool) or not isinstance(size, int) or size <= 0 or size > SIZE_LIMIT:
        raise SystemExit(f"error: {where}: size must be a positive integer, got {size!r}")

    flash_size = board["flashSize"]
    if not isinstance(flash_size, str) or not FLASH_SIZE.match(flash_size):
        raise SystemExit(f'error: {where}: flashSize must look like "4MB", got {flash_size!r}')

    for field in ("board", "label"):
        value = board[field]
        if not isinstance(value, str) or not value:
            raise SystemExit(f"error: {where} {field} must be a non-empty string")


def canonical_bytes(manifest: dict) -> bytes:
    """Bytes covered by the signature: sorted keys, compact separators, ASCII-only."""
    require_ascii(manifest)
    return json.dumps(manifest, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode()


def format_manifest(manifest: dict) -> str:
    """On-disk form: pretty-printed, same values as the canonical bytes."""
    return json.dumps(manifest, indent=2, sort_keys=True, ensure_ascii=False) + "\n"


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def label_for(name: str) -> str:
    """"ToothBridgeFirmware_4MB_MBEDTLS_LED10.bin" -> "4MB MBEDTLS LED10"."""
    stem = name[len(BOARD_PREFIX):]
    if stem.endswith(".bin"):
        stem = stem[: -len(".bin")]
    return stem.replace("_", " ")


def flash_size_for(name: str) -> str:
    """The release workflow merges each image with --flash_size NMB."""
    parts = name.split("_")
    for part in parts:
        if part.endswith("MB") and part[:-2].isdigit():
            return part
    raise ValueError(f'Cannot find a flash size in asset name "{name}"')


def board_key_for(name: str) -> str:
    """Stable board id: the asset suffix, e.g. "4MB_MBEDTLS_LED48"."""
    stem = name[len(BOARD_PREFIX):] if name.startswith(BOARD_PREFIX) else name
    return stem[: -len(".bin")] if stem.endswith(".bin") else stem


def load_public_key(path: Path):
    from cryptography.hazmat.primitives.asymmetric import mldsa

    doc = json.loads(path.read_text())
    if doc.get("algorithm") != ALGORITHM:
        raise SystemExit(f"{path}: unsupported algorithm {doc.get('algorithm')!r}")
    raw = base64.b64decode(doc["publicKey"])
    # The browser refuses a key whose recorded fingerprint does not match, so a
    # stale pin has to fail here instead of after a release is published.
    fingerprint = hashlib.sha256(raw).hexdigest()
    if doc.get("sha256") != fingerprint:
        raise SystemExit(f"{path}: recorded fingerprint {doc.get('sha256')!r} does not match "
                         f"the key bytes ({fingerprint})")
    return mldsa.MLDSA65PublicKey.from_public_bytes(raw)


def load_private_key(path: Path):
    from cryptography.hazmat.primitives.asymmetric import mldsa

    doc = json.loads(path.read_text())
    if doc.get("algorithm") != ALGORITHM:
        raise SystemExit(f"{path}: unsupported algorithm {doc.get('algorithm')!r}")
    seed = base64.b64decode(doc["seed"])
    if len(seed) != 32:
        raise SystemExit(f"{path}: seed must be 32 bytes, got {len(seed)}")
    return mldsa.MLDSA65PrivateKey.from_seed_bytes(seed)


def build_manifest(tag: str, binaries: list[Path]) -> dict:
    if not binaries:
        raise SystemExit("no binaries given")
    boards = []
    for path in sorted(binaries, key=lambda p: p.name):
        if not path.is_file():
            raise SystemExit(f"{path}: not found")
        name = path.name
        if not name.startswith(BOARD_PREFIX):
            raise SystemExit(f'{name}: expected the "{BOARD_PREFIX}" prefix')
        boards.append({
            "board": board_key_for(name),
            "file": name,
            "label": label_for(name),
            "flashSize": flash_size_for(name),
            "size": path.stat().st_size,
            "sha256": sha256_file(path),
        })
    return {"version": MANIFEST_VERSION, "tag": tag, "boards": boards}


def sign_command(args: argparse.Namespace) -> int:
    manifest = build_manifest(args.tag, args.binaries)
    # Same gate the browser applies before it accepts a manifest. Running it
    # before signing means a shape the client refuses never gets a signature.
    check_manifest_shape(manifest)
    key = load_private_key(args.private_key)
    payload = canonical_bytes(manifest)
    signature = key.sign(payload)

    public_key = load_public_key(args.public_key)
    public_key.verify(signature, payload)  # fail before writing anything

    args.out_dir.mkdir(parents=True, exist_ok=True)
    (args.out_dir / MANIFEST_NAME).write_text(format_manifest(manifest), encoding="utf-8")
    (args.out_dir / SIGNATURE_NAME).write_text(base64.b64encode(signature).decode() + "\n", encoding="ascii")

    fingerprint = hashlib.sha256(public_key.public_bytes_raw()).hexdigest()
    print(f"Signed {len(manifest['boards'])} board(s) for {args.tag}")
    for board in manifest["boards"]:
        print(f"  {board['board']:24s} {board['size']:>9d} B  {board['sha256']}")
    print(f"Signature {len(signature)} B -> {args.out_dir / SIGNATURE_NAME}")
    print(f"Public key SHA-256: {fingerprint}")
    return 0


def verify_command(args: argparse.Namespace) -> int:
    manifest_path = args.binaries_or_dir / MANIFEST_NAME
    signature_path = args.binaries_or_dir / SIGNATURE_NAME
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        print(f"error: {manifest_path} not found", file=sys.stderr)
        return 1
    try:
        signature = base64.b64decode(signature_path.read_text(encoding="ascii").strip(), validate=True)
    except FileNotFoundError:
        print(f"error: {signature_path} not found", file=sys.stderr)
        return 1
    except ValueError:
        print(f"error: {signature_path} is not valid base64", file=sys.stderr)
        return 1

    check_manifest_shape(manifest)
    key = load_public_key(args.public_key)
    fingerprint = hashlib.sha256(key.public_bytes_raw()).hexdigest()
    if args.expected_fingerprint and fingerprint != args.expected_fingerprint:
        print(f"error: public key fingerprint {fingerprint} does not match "
              f"{args.expected_fingerprint}", file=sys.stderr)
        return 1
    try:
        key.verify(signature, canonical_bytes(manifest))
    except Exception:
        print("error: manifest signature does not verify", file=sys.stderr)
        return 1
    print(f"Signature: PASS (public key SHA-256 {fingerprint})")

    failures = 0
    for board in manifest.get("boards", []):
        path = args.binaries_or_dir / board["file"]
        if not path.is_file():
            print(f"FAIL {board['file']}: missing", file=sys.stderr)
            failures += 1
            continue
        size = path.stat().st_size
        digest = sha256_file(path)
        if size != board["size"] or digest != board["sha256"]:
            print(f"FAIL {board['file']}: size {size} / sha256 {digest} do not match the manifest",
                  file=sys.stderr)
            failures += 1
            continue
        print(f"PASS {board['file']} ({size} B)")
    if failures:
        return 1
    print(f"Manifest for {manifest.get('tag')}: PASS ({len(manifest.get('boards', []))} board(s))")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    sign = sub.add_parser("sign", help="write manifest.json and manifest.json.sig")
    sign.add_argument("--tag", required=True, help="release tag, e.g. fw-v3.1.0")
    sign.add_argument("--private-key", required=True, type=Path,
                      help="signing key JSON (CI secret MATERIAL); never commit it")
    sign.add_argument("--public-key", type=Path, default=DEFAULT_PUBLIC_KEY,
                      help=f"pinned public key JSON (default: {DEFAULT_PUBLIC_KEY}); "
                           "used to self-check the signature")
    sign.add_argument("--out-dir", required=True, type=Path, help="directory for the two output files")
    sign.add_argument("binaries", nargs="+", type=Path, help="ToothBridgeFirmware_*.bin files")
    sign.set_defaults(func=sign_command)

    verify = sub.add_parser("verify", help="check a signature and every listed binary")
    verify.add_argument("--public-key", type=Path, default=DEFAULT_PUBLIC_KEY,
                        help=f"pinned public key JSON (default: {DEFAULT_PUBLIC_KEY})")
    verify.add_argument("--expected-fingerprint", default=None,
                        help="fail unless the public key SHA-256 matches")
    verify.add_argument("binaries_or_dir", type=Path,
                        help="directory holding manifest.json, manifest.json.sig and the binaries")
    verify.set_defaults(func=verify_command)
    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
