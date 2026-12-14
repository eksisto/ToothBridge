#!/usr/bin/env python3
"""Generate the storage known-answer vectors.

This is an independent implementation of the layout in
docs/SD_STORAGE_PLAN.md 5.2 and 5.3, written from the spec rather than from the
firmware sources. Its output is committed as
firmware/components/storage/include/storage/CryptoVectors.h and checked on two
implementations:

  * host tests, where the firmware core runs against OpenSSL;
  * the device boot self-test, where the same core runs against mbedTLS /
    the ESP32-S3 AES engine.

A mismatch means the firmware layout, the tweak construction or the key wrap
drifted away from the spec.

Usage:
  tools/storage_vectors.py            # print the header
  tools/storage_vectors.py --write    # rewrite CryptoVectors.h
"""

import argparse
import pathlib
import sys

from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF

MAGIC = b"TBSTOR01"
VERSION = 2
HEADER_BYTES = 512
KEY_BYTES = 64
CIPHER_XTS_AES_256 = 1
KEK_INFO = b"ToothBridge storage KEK v1"
NONCE_BYTES = 12
# AAD = offsets 0..75, i.e. everything before the wrapped key. The layout
# fields sit before the nonce so they are covered too.
AAD_BYTES = 76

# Geometry recorded in the header and checked before the volume is mounted.
# Arbitrary but realistic values: a 1 MiB volume plus a 256 KiB staging area.
HEADER_VOLUME_SECTORS = 2048
HEADER_STAGING_SECTORS = 512


def encode_header(seq, flags, volume_sectors, staging_sectors, volume_id, salt,
                  nonce, wrapped, tag):
    """Serialize a v2 header, per the field table in SD_STORAGE_PLAN.md 5.3."""
    out = bytearray(HEADER_BYTES)
    out[0:8] = MAGIC
    out[8:10] = VERSION.to_bytes(2, "little")
    out[10:12] = HEADER_BYTES.to_bytes(2, "little")
    out[12:16] = seq.to_bytes(4, "little")
    out[16:18] = KEY_BYTES.to_bytes(2, "little")
    out[18:20] = CIPHER_XTS_AES_256.to_bytes(2, "little")
    out[20:36] = volume_id
    out[36:40] = flags.to_bytes(4, "little")
    out[40:56] = salt
    out[56:60] = volume_sectors.to_bytes(4, "little")
    out[60:64] = staging_sectors.to_bytes(4, "little")
    out[64:76] = nonce
    out[76:140] = wrapped
    out[140:156] = tag
    return bytes(out)


def derive_nonce(seq):
    """GCM nonce of the header copy with this sequence number.

    Mirrors storage::DeriveNonce(): le32(seq) followed by zeroes. Deriving it
    from the monotonic sequence number is what keeps the A/B copies from
    sharing a nonce.
    """
    return seq.to_bytes(4, "little") + bytes(NONCE_BYTES - 4)


def xts_encrypt(key, tweak, data):
    encryptor = Cipher(algorithms.AES(key), modes.XTS(tweak)).encryptor()
    return encryptor.update(data) + encryptor.finalize()


def wrap_key(master, salt, nonce, aad, volume_key):
    kek = HKDF(algorithm=hashes.SHA256(), length=32, salt=salt, info=KEK_INFO).derive(master)
    sealed = AESGCM(kek).encrypt(nonce, volume_key, aad)
    return sealed[:-16], sealed[-16:]


def check_rfc5869_case1():
    """RFC 5869 A.1, so a broken HKDF wiring fails here and not on the device."""
    ikm = bytes.fromhex("0b" * 22)
    salt = bytes.fromhex("000102030405060708090a0b0c")
    info = bytes.fromhex("f0f1f2f3f4f5f6f7f8f9")
    okm = HKDF(algorithm=hashes.SHA256(), length=42, salt=salt, info=info).derive(ikm)
    expected = bytes.fromhex(
        "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
        "34007208d5b887185865"
    )
    if okm != expected:
        raise SystemExit("RFC 5869 test case 1 mismatch")
    return ikm, salt, info, expected


def cpp_array(name, data, indent="inline constexpr uint8_t "):
    lines = [f"{indent}{name}[{len(data)}] = {{"]
    for i in range(0, len(data), 12):
        row = ", ".join(f"0x{b:02x}" for b in data[i:i + 12])
        lines.append(f"    {row},")
    lines.append("};")
    return "\n".join(lines)


def build():
    master = bytes(range(0x00, 0x20))
    volume_key = bytes(range(0x20, 0x60))
    volume_id = bytes(range(0x60, 0x70))
    salt = bytes(range(0x70, 0x80))
    seq = 5
    flags = 0
    # The nonce is derived from seq, not drawn at random: a GCM nonce must never
    # repeat under one key, and the A/B copies differ only by seq.
    nonce = derive_nonce(seq)

    # XTS vector: one 512-byte sector at LBA 0 of a volume whose ID is
    # volume_id, i.e. tweak = volume_id[0..8) || le64(0).
    tweak = volume_id[0:8] + (0).to_bytes(8, "little")
    plaintext = bytes(range(256)) * 2
    ciphertext = xts_encrypt(volume_key, tweak, plaintext)

    # Header vector: the AAD is bytes 0..75 of the encoded header, which now
    # includes the layout fields the volume is checked against.
    placeholder = encode_header(
        seq, flags, HEADER_VOLUME_SECTORS, HEADER_STAGING_SECTORS, volume_id,
        salt, nonce, bytes(KEY_BYTES), bytes(16)
    )
    wrapped, tag = wrap_key(master, salt, nonce, placeholder[0:AAD_BYTES], volume_key)
    header = encode_header(
        seq, flags, HEADER_VOLUME_SECTORS, HEADER_STAGING_SECTORS, volume_id,
        salt, nonce, wrapped, tag
    )
    assert header[0:AAD_BYTES] == placeholder[0:AAD_BYTES]

    ikm, hkdf_salt, hkdf_info, okm = check_rfc5869_case1()

    parts = [
        "// Generated by tools/storage_vectors.py -- do not edit by hand.",
        "//",
        "// Known-answer vectors for the storage crypto layer. The same constants",
        "// drive tools/host_tests/storage_*_test.cpp and the device boot self-test",
        "// (storage/StorageCryptoSelfTest.cpp), so the layout in",
        "// docs/SD_STORAGE_PLAN.md 5.2/5.3 is checked against mbedTLS and against",
        "// OpenSSL with one source of truth.",
        "",
        "#pragma once",
        "",
        "#include <cstdint>",
        "",
        "namespace storage::vectors {",
        "",
        "// AES-256-XTS, one 512-byte sector, tweak = volume_id[0..8) || le64(0).",
        cpp_array("kXtsKey", volume_key),
        "",
        cpp_array("kXtsTweak", tweak),
        "",
        cpp_array("kXtsPlaintext", plaintext),
        "",
        cpp_array("kXtsCiphertext", ciphertext),
        "",
        "// Header copy at seq = 5, flags = 0.",
        cpp_array("kMasterKey", master),
        "",
        cpp_array("kVolumeId", volume_id),
        "",
        cpp_array("kHkdfSalt", salt),
        "",
        cpp_array("kGcmNonce", nonce),
        "",
        "// le32(seq) || zeros; the same rule the firmware applies.",
        "inline constexpr uint32_t kGcmNonceSeq = 5;",
        "",
        cpp_array("kVolumeKey", volume_key),
        "",
        "inline constexpr uint32_t kHeaderSeq = 5;",
        "inline constexpr uint32_t kHeaderFlags = 0;",
        "",
        "// Geometry the header was built with; also part of the AAD.",
        f"inline constexpr uint32_t kHeaderVolumeSectors = {HEADER_VOLUME_SECTORS};",
        f"inline constexpr uint32_t kHeaderStagingSectors = {HEADER_STAGING_SECTORS};",
        "",
        cpp_array("kWrappedKey", wrapped),
        "",
        cpp_array("kGcmTag", tag),
        "",
        "// RFC 5869 appendix A.1 (HKDF-SHA256).",
        cpp_array("kRfc5869IkM", ikm),
        "",
        cpp_array("kRfc5869Salt", hkdf_salt),
        "",
        cpp_array("kRfc5869Info", hkdf_info),
        "",
        cpp_array("kRfc5869Output", okm),
        "",
        "}  // namespace storage::vectors",
        "",
    ]
    return "\n".join(parts).rstrip("\n") + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--write",
        action="store_true",
        help="write CryptoVectors.h instead of printing it",
    )
    args = parser.parse_args()

    text = build()
    target = (
        pathlib.Path(__file__).resolve().parent.parent
        / "firmware/components/storage/include/storage/CryptoVectors.h"
    )
    if args.write:
        target.write_text(text)
        print(f"wrote {target}")
    else:
        sys.stdout.write(text)


if __name__ == "__main__":
    main()
