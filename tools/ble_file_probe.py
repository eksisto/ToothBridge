#!/usr/bin/env python3
"""
ToothBridge file-transfer probe (independent of the UI).

Reuses the identity and device public key saved by tools/ble_probe.py:
    ~/.config/toothpaste-ble-probe/identity.pem       (legacy v1 ECDH)
    ~/.config/toothpaste-ble-probe/identity_v3.json    (suite-2 ML-DSA)
    ~/.config/toothpaste-ble-probe/board_identity.bin  (suite-2 board pin)
    ~/.config/toothpaste-ble-probe/device_pubkey.txt   (legacy v1 board key)

Suite-2 is tried first when the board exposes its identity chunks and a
suite-2 identity is stored; the legacy ECDH path remains for old firmware.

Usage:
    .venv/bin/python tools/ble_file_probe.py
    .venv/bin/python tools/ble_file_probe.py --file ./photo.jpg --clear
    .venv/bin/python tools/ble_file_probe.py --size 1048576

It connects, authenticates, requests FILE_CAPS, sends a file through the
existing encrypted protocol, waits for FILE_OK, then reads the file back from
the mounted ToothBridge volume and compares SHA-256.
"""

import argparse
import asyncio
import base64
import hashlib
import os
import random
import struct
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ble_probe as bp  # noqa: E402

from bleak import BleakClient  # noqa: E402
from cryptography.hazmat.primitives import hashes, serialization  # noqa: E402
from cryptography.hazmat.primitives.asymmetric import ec  # noqa: E402
from cryptography.hazmat.primitives.ciphers.aead import AESGCM  # noqa: E402
from cryptography.hazmat.primitives.kdf.hkdf import HKDF  # noqa: E402

RESPONSE_NAMES = {
    0: "KEEPALIVE", 1: "PEER_UNKNOWN", 2: "PEER_KNOWN", 3: "CHALLENGE",
    4: "DECRYPT_FAILED", 5: "PONG", 6: "FILE_ACK", 7: "FILE_CAPS",
    8: "FILE_OK", 9: "FILE_ERROR", 10: "FILE_CLEARED",
}


def file_caps_inner(streaming: bool = True) -> bytes:
    # FileCapsRequest.streaming (field 1) tells firmware 0.17.0+ to report the
    # staging-area limit. Without it the answer is capped at the PSRAM size, so
    # a probe testing large files must set it.
    inner = bp._vi(1, 1) if streaming else b""
    return bp._vi(1, 6) + bp._ld(13, inner)


def file_clear_inner() -> bytes:
    return bp._vi(1, 6) + bp._ld(14, b"")


def file_begin_inner(tid: int, name: str, size: int, sha: bytes | None,
                     mime: str, offset: int = 0) -> bytes:
    inner = (
        bp._vi(1, tid)
        + bp._ld(2, name.encode("utf-8"))
        + bp._vi(3, size)
    )
    if sha is not None:
        inner += bp._ld(4, sha)
    inner += bp._ld(5, mime.encode("utf-8"))
    if offset:
        inner += bp._vi(6, offset)
    return bp._vi(1, 6) + bp._ld(9, inner)


def file_chunk_inner(tid: int, offset: int, data: bytes) -> bytes:
    inner = bp._vi(1, tid) + bp._vi(2, offset) + bp._ld(3, data)
    return bp._vi(1, 6) + bp._ld(10, inner)


def file_end_inner(tid: int, sha: bytes | None = None) -> bytes:
    inner = bp._vi(1, tid)
    if sha is not None:
        inner += bp._ld(3, sha)
    return bp._vi(1, 6) + bp._ld(11, inner)


def parse_caps(fd: bytes) -> dict:
    if len(fd) < 22:
        raise ValueError(f"short FILE_CAPS: {len(fd)}")
    protocol, phy, mtu, max_chunk, free_bytes, max_file, buffer_bytes, total_bytes = \
        struct.unpack_from("<BBHHIIII", fd)
    caps = {
        "protocol": protocol, "phy": phy, "mtu": mtu, "maxChunk": max_chunk,
        "freeBytes": free_bytes, "maxFile": max_file,
        "bufferBytes": buffer_bytes, "totalBytes": total_bytes,
    }
    # v2 extension: 64-bit sizes, backend and flags (docs/PROTOCOL.md).
    if len(fd) >= 48:
        caps["freeBytes"] = struct.unpack_from("<Q", fd, 22)[0]
        caps["maxFile"] = struct.unpack_from("<Q", fd, 30)[0]
        caps["totalBytes"] = struct.unpack_from("<Q", fd, 38)[0]
        caps["backend"] = fd[46]
        caps["flags"] = fd[47]
    return caps


def parse_ack(fd: bytes) -> tuple[int, int, int]:
    if len(fd) < 9:
        raise ValueError(f"short FILE_ACK: {len(fd)}")
    return struct.unpack_from("<IIB", fd)


def parse_error(fd: bytes) -> tuple[int, int, str]:
    if len(fd) < 6:
        return 0, 0, "short FILE_ERROR"
    tid, code, msg_len = struct.unpack_from("<IBB", fd)
    msg = fd[6:6 + msg_len].decode("utf-8", errors="replace")
    return tid, code, msg


def find_mount() -> Path | None:
    # Where the desktop auto-mounts the volume is host-specific (udisks puts it
    # under /media/<user>/, macOS under /Volumes/, a headless box wherever it
    # was mounted by hand), so the default is a lookup instead of a guessed
    # path: any mount point whose last component is TOOTHBRIDGE. Set
    # TOOTHBRIDGE_MOUNT when the volume is mounted under another name.
    override = os.environ.get("TOOTHBRIDGE_MOUNT")
    if override:
        p = Path(override)
        return p if (p / "UPLOADS").is_dir() else None
    try:
        for line in Path("/proc/mounts").read_text().splitlines():
            parts = line.split()
            if len(parts) < 2:
                continue
            p = Path(parts[1].replace("\\040", " "))
            if p.name.upper() == "TOOTHBRIDGE" and (p / "UPLOADS").is_dir():
                return p
    except OSError:
        pass
    return None


async def wait_event(queue: asyncio.Queue, predicate, timeout: float):
    deadline = time.monotonic() + timeout
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return None
        try:
            event = await asyncio.wait_for(queue.get(), timeout=remaining)
        except asyncio.TimeoutError:
            return None
        if predicate(event):
            return event


async def send_inner(client: BleakClient, key: bytes, inner: bytes,
                     label: str | None = None, suite: int = 0):
    iv = os.urandom(12)
    ct_tag = AESGCM(key).encrypt(iv, inner, None)
    pkt = bp.build_encrypted_packet(iv, ct_tag[:-16], ct_tag[-16:],
                                    crypto_suite=suite)
    await client.write_gatt_char(bp.TX_CHAR, pkt, response=False)
    if label:
        bp.log(f"==> {label} ({len(pkt)}B)")


async def authenticate_v3(client: BleakClient, queue: asyncio.Queue,
                          deadline: float, mtu: int
                          ) -> tuple[bytes, bytes] | None:
    """Suite-2 reconnect/pair handshake. None = board has no suite-2 identity."""
    v3 = bp.load_v3_identity()
    if v3 is None:
        return None
    _seed, v3_priv, client_package, v3_label = v3

    board_package = await bp.read_board_identity(client)
    if board_package is None:
        return None
    try:
        stored = bp.BOARD_IDENTITY.read_bytes()
    except FileNotFoundError:
        stored = None
    if stored is not None and stored != board_package:
        raise RuntimeError("board identity changed (NVS cleared / reflashed); "
                           "re-pair with tools/ble_probe.py --re-pair")
    if stored is None:
        bp.BOARD_IDENTITY.write_bytes(board_package)

    auth_pkt = bp.build_auth_packet(v3_label.encode(), bp.V3_SUITE,
                                    bp.PROBE_SESSION_ID)
    salt = None
    while time.monotonic() < deadline:
        await client.write_gatt_char(bp.TX_CHAR, auth_pkt, response=False)
        cycle_end = time.monotonic() + 5
        while time.monotonic() < cycle_end:
            event = await wait_event(
                queue, lambda e: e[0] in (1, 2, 3),
                max(0.1, cycle_end - time.monotonic()))
            if event is None:
                break
            rtype, challenge, fw, _fd, _hd = event
            if rtype == 3 and len(challenge) >= 32:
                salt = challenge[:32]
                bp.log(f"<== CHALLENGE fw={fw} (suite-2 label={v3_label})")
                break
            if rtype == 1:
                bp.log("<== PEER_UNKNOWN (suite-2 label not enrolled; "
                       "long-press BOOT 10 s, then rerun)")
                return b"", b""
        if salt:
            break
    if not salt:
        raise RuntimeError("no CHALLENGE; suite-2 identity/pairing is stale")

    if mtu <= 23:
        raise RuntimeError(f"ATT MTU {mtu} is unusable for the suite-2 handshake")
    max_frag = bp.max_handshake_fragment_bytes(mtu) or 160
    await bp.send_plain_handshake(client, bp.HANDSHAKE_TYPE_CLIENT_IDENTITY,
                                  client_package, max_frag)
    kem_pub = await collect_handshake(queue, bp.HANDSHAKE_TYPE_KEM_PUB)
    board_sig = await collect_handshake(queue, bp.HANDSHAKE_TYPE_BOARD_SIG)
    if len(kem_pub) != bp.V3_KEM_PK_BYTES or len(board_sig) != bp.V3_DSA_SIG_BYTES:
        raise RuntimeError(f"bad suite-2 message sizes: kem_pub={len(kem_pub)} "
                           f"sig={len(board_sig)}")

    board_pk = bp.parse_identity_package(board_package)
    bp.mldsa.MLDSA65PublicKey.from_public_bytes(board_pk).verify(
        board_sig, bp.v3_board_sig_data(salt, client_package, board_package, kem_pub))
    bp.log(f"<== KEM_PUB {len(kem_pub)}B + BOARD_SIG verified")

    kem_public = bp.mlkem.MLKEM1024PublicKey.from_public_bytes(kem_pub)
    ss_kem, kem_ct = kem_public.encapsulate()
    transcript_hash = hashlib.sha256(
        bp.v3_transcript(salt, client_package, board_package, kem_pub, kem_ct)).digest()
    k_sess = bp.derive_hkdf(ss_kem, salt + transcript_hash, bp.V3_AEAD_INFO)
    client_sig = v3_priv.sign(
        bp.v3_client_sig_data(salt, client_package, board_package, kem_pub, kem_ct))
    await bp.send_plain_handshake(client, bp.HANDSHAKE_TYPE_KEM_CT, kem_ct, max_frag)
    await bp.send_plain_handshake(client, bp.HANDSHAKE_TYPE_CLIENT_SIG,
                                  client_sig, max_frag)
    bp.log("suite-2 session key derived")
    return k_sess, transcript_hash


async def collect_handshake(queue: asyncio.Queue, expected_type: int,
                            timeout: float = 10.0) -> bytes:
    """Reassemble one plaintext suite-2 handshake message."""
    reassembler = bp.HandshakeReassembler()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            event = await asyncio.wait_for(
                queue.get(), timeout=max(0.05, deadline - time.monotonic()))
        except asyncio.TimeoutError:
            break
        rtype, _challenge, _fw, _fd, hd = event
        if rtype != 12 or not hd:  # HANDSHAKE_FRAGMENT
            bp.log(f"<== {bp.RESPONSE_TYPE.get(rtype, rtype)}")
            continue
        type_, index, count, fragment = bp.parse_handshake_packet(bytes(hd))
        status, message = reassembler.push(type_, index, count, fragment)
        if status == "error":
            raise RuntimeError("handshake fragment rejected")
        if status == "complete":
            if type_ != expected_type:
                raise RuntimeError(
                    f"expected handshake type {expected_type}, got {type_}")
            return message or b""
    raise TimeoutError(f"handshake type {expected_type} timeout")


async def authenticate(client: BleakClient, queue: asyncio.Queue,
                       deadline: float, mtu: int) -> tuple[bytes, int, bytes]:
    """Returns (session key, cryptoSuite, transcript hash). Empty key = fail."""
    v3 = await authenticate_v3(client, queue, deadline, mtu)
    if v3 is not None:
        key, transcript = v3
        return key, bp.V3_SUITE, transcript

    if not bp.IDENTITY_FILE.exists():
        raise RuntimeError(f"no identity at {bp.IDENTITY_FILE}; pair with tools/ble_probe.py first")
    if not bp.DEVICE_PUBKEY.exists():
        raise RuntimeError(f"no device pubkey at {bp.DEVICE_PUBKEY}; pair first")

    my_priv = serialization.load_pem_private_key(bp.IDENTITY_FILE.read_bytes(), password=None)
    my_pub65 = my_priv.public_key().public_bytes(
        serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
    auth_pkt = bp.build_auth_packet(base64.b64encode(my_pub65),
                                    client_session_id=bp.PROBE_SESSION_ID)

    salt = None
    while time.monotonic() < deadline:
        await client.write_gatt_char(bp.TX_CHAR, auth_pkt, response=False)
        cycle_end = time.monotonic() + 5
        while time.monotonic() < cycle_end:
            event = await wait_event(
                queue,
                lambda e: e[0] in (1, 2, 3),
                max(0.1, cycle_end - time.monotonic()),
            )
            if event is None:
                break
            rtype, challenge, fw, _fd, _hd = event
            if rtype == 3 and len(challenge) >= 32:
                salt = challenge[:32]
                bp.log(f"<== CHALLENGE fw={fw}")
                break
            if rtype == 1:
                bp.log("<== PEER_UNKNOWN (board does not know this identity; re-pair)")
                return b"", 0, b""
        if salt:
            break

    if not salt:
        raise RuntimeError("no CHALLENGE; identity/pairing is stale")

    dev_pub_b64 = bp.PUBKEY_RE.findall(bp.DEVICE_PUBKEY.read_text(errors="replace"))[-1]
    dev_pub = ec.EllipticCurvePublicKey.from_encoded_point(
        ec.SECP256R1(), base64.b64decode(dev_pub_b64))
    shared = my_priv.exchange(ec.ECDH(), dev_pub)
    key = HKDF(algorithm=hashes.SHA256(), length=32, salt=salt, info=bp.HKDF_INFO).derive(shared)
    bp.log("session key derived")
    return key, 0, b""


async def run(args) -> int:
    if args.file:
        data = Path(args.file).read_bytes()
        name = args.name or Path(args.file).name
        mime = args.mime or ""
    else:
        data = os.urandom(args.size)
        name = args.name or f"probe-{args.size}.bin"
        mime = "application/octet-stream"

    if len(data) == 0:
        raise RuntimeError("empty file")
    sha = hashlib.sha256(data).digest()
    bp.log(f"file '{name}', {len(data)} B, sha256={sha.hex()}")

    queue: asyncio.Queue = asyncio.Queue()

    def on_notify(_c, raw: bytearray):
        fields = bp.parse_response(bytes(raw))
        rtype = fields.get(1, [0])[0]
        challenge = bytes(fields.get(2, [b""])[0])
        fw = fields.get(3, [b""])[0].decode(errors="replace")
        file_data = bytes(fields.get(4, [b""])[0])
        queue.put_nowait((rtype, challenge, fw, file_data,
                          bytes(fields.get(6, [b""])[0])))

    dev = await bp.find_device(args.address)
    if dev is None:
        bp.log("device not found (another client may be connected)")
        return 2

    bp.log(f"connecting {dev.name} [{dev.address}]")
    async with BleakClient(dev.address) as client:
        await client.start_notify(bp.RESP_CHAR, on_notify)
        mtu = await bp.negotiated_mtu(client)
        bp.log(f"connected; ATT MTU={mtu or 'unknown'}")

        key, suite, transcript = await authenticate(
            client, queue, time.monotonic() + args.timeout, mtu)
        if not key:
            return 3

        # VERIFY/PONG confirms both sides derived the same K_sess before any
        # file packet is sent; the board drops suite-mismatched data silently.
        nonce = os.urandom(16)
        await send_inner(client, key, bp.verify_inner(nonce, transcript),
                         "VERIFY", suite)
        pong = await wait_event(queue, lambda e: e[0] == 5, 5)
        if pong is None or pong[1] != nonce:
            bp.log("VERIFY/PONG failed: session keys disagree")
            return 3
        bp.log("VERIFY/PONG ok")

        await send_inner(client, key, file_caps_inner(), "FILE_CAPS request", suite)
        event = await wait_event(queue, lambda e: e[0] in (7, 9), 5)
        if event is None:
            bp.log("no FILE_CAPS response; firmware older than 0.11.0?")
            return 4
        rtype, _, fw, fd, _hd = event
        if rtype == 9:
            bp.log(f"FILE_ERROR while requesting caps: {parse_error(fd)}")
            return 4
        caps = parse_caps(fd)
        bp.log(f"firmware={fw} caps={caps}")
        if caps["maxChunk"] <= 0:
            bp.log("maxChunk=0: link MTU too small or firmware bug")
            return 5
        if len(data) > caps["maxFile"]:
            bp.log(f"file too large: {len(data)} > maxFile {caps['maxFile']}")
            return 5

        tid = args.resume_tid or (random.getrandbits(32) or 1)
        resume_offset = args.resume_offset or 0
        if resume_offset > len(data):
            bp.log(f"resume offset {resume_offset} > file size {len(data)}")
            return 5
        # The App sends the digest with FILE_END only, even though it has one
        # before BEGIN: it hashes the whole file up front. Sending it with END
        # is the shape firmware 0.17.0 accepts, and keeping it out of BEGIN
        # costs nothing because BEGIN is already the size-limited packet on a
        # low-MTU link. The flags keep the other shapes testable.
        if args.legacy_begin_sha:
            begin_sha, end_sha = sha, None
        elif args.end_only_sha:
            begin_sha, end_sha = None, sha
        else:
            begin_sha, end_sha = sha, sha
        await send_inner(
            client, key,
            file_begin_inner(tid, name, len(data), begin_sha, mime, resume_offset),
            f"FILE_BEGIN id={tid} offset={resume_offset}", suite,
        )
        event = await wait_event(
            queue,
            lambda e: e[0] in (6, 9) and (e[0] == 9 or (len(e[3]) >= 9 and parse_ack(e[3])[0] == tid)),
            5,
        )
        if event is None:
            bp.log("FILE_BEGIN timeout")
            return 6
        rtype, _, _, fd, _hd = event
        if rtype == 9:
            bp.log(f"FILE_ERROR on begin: {parse_error(fd)}")
            return 6
        ack_id, ack_received, ack_status = parse_ack(fd)
        if ack_status != 1:
            bp.log(f"unexpected BEGIN ACK status={ack_status}")
            return 6
        # The ACK echoes the offset the firmware will continue from, which can
        # be smaller than the requested one when it rounds to what it staged.
        offset = ack_received
        bp.log(f"FILE_BEGIN accepted, continuing at {offset}")

        chunk_size = caps["maxChunk"]
        batch = 8
        start = time.monotonic()
        last_log = start - 1
        stop_after = args.stop_after or 0
        # The firmware acknowledges in whole batches of 8 chunks (or on the
        # last chunk of the file), so a stop offset that is not on that
        # boundary would wait for an ACK that never comes. Round the cut up to
        # the same boundary the sender and the ACK cadence use.
        if stop_after:
            step = chunk_size * batch
            stop_after = min(len(data), -(-stop_after // step) * step)
        while offset < len(data) and not (stop_after and offset >= stop_after):
            end = min(offset + chunk_size * batch, len(data))
            if stop_after and end > stop_after:
                end = max(offset, stop_after)
            for off in range(offset, end, chunk_size):
                chunk = data[off:off + chunk_size]
                await send_inner(client, key, file_chunk_inner(tid, off, chunk), suite=suite)
            batch_end = end
            event = await wait_event(
                queue,
                lambda e: e[0] in (6, 9) and (
                    e[0] == 9 or (len(e[3]) >= 9 and parse_ack(e[3])[0] == tid
                                  and parse_ack(e[3])[1] >= batch_end)
                ),
                8,
            )
            if event is None:
                bp.log(f"ACK timeout at {offset}/{len(data)}")
                return 7
            rtype, _, _, fd, _hd = event
            if rtype == 9:
                bp.log(f"FILE_ERROR at {offset}: {parse_error(fd)}")
                return 7
            offset = batch_end
            now = time.monotonic()
            if now - last_log >= 1:
                elapsed = now - start
                rate = offset / elapsed if elapsed > 0 else 0
                bp.log(f"  {offset}/{len(data)} B ({rate/1024:.1f} KiB/s)")
                last_log = now

        send_elapsed = time.monotonic() - start
        bp.log(f"chunks sent in {send_elapsed:.2f}s ({len(data)/send_elapsed/1024:.1f} KiB/s)")

        if stop_after and offset < len(data):
            # Simulate a dropped link after a checkpoint. Do not send ABORT:
            # that is the user cancelling, and it would keep the journal but a
            # real client would simply vanish. The board resets on disconnect.
            bp.log(f"stopping at {offset}/{len(data)} (--stop-after); "
                   f"resume with --resume-tid {tid} --resume-offset {offset}")
            return 0

        # A staged store copies the file out of the staging area, so the wait
        # scales with the size (docs/FILE_TRANSFER.md, timeouts).
        end_timeout = 30.0 + (len(data) / (1024 * 1024)) * 20.0
        await send_inner(client, key, file_end_inner(tid, end_sha), "FILE_END", suite)
        event = await wait_event(queue, lambda e: e[0] in (8, 9), end_timeout)
        if event is None:
            bp.log("FILE_OK timeout (USB re-enumeration / flash write)")
            return 8
        rtype, _, _, fd, _hd = event
        if rtype == 9:
            bp.log(f"FILE_ERROR on end: {parse_error(fd)}")
            return 8
        bp.log("FILE_OK: stored")

        # The firmware re-enumerated USB; the host may need a moment to remount.
        host_path = None
        for _ in range(30):
            mount = find_mount()
            if mount:
                candidate = mount / "UPLOADS" / name
                if candidate.exists():
                    host_path = candidate
                    break
            await asyncio.sleep(1)
        if host_path is None:
            bp.log("PASS (BLE) but host file not visible under UPLOADS; check mount")
            return 9
        host_sha = hashlib.sha256(host_path.read_bytes()).digest()
        if host_sha != sha:
            bp.log(f"FAIL: host sha256 mismatch {host_sha.hex()}")
            return 10
        bp.log(f"PASS: host file {host_path} sha256 matches")

        if args.clear:
            await send_inner(client, key, file_clear_inner(), "FILE_CLEAR", suite)
            event = await wait_event(queue, lambda e: e[0] in (10, 9), 15)
            if event and event[0] == 10:
                bp.log(f"cleared: status={event[3][0] if event[3] else '?'}")
            else:
                bp.log("clear timeout/error")

        return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="ToothBridge encrypted file-transfer probe")
    ap.add_argument("--address", default=None, help="BLE address (default: scan)")
    ap.add_argument("--file", default=None, help="file to send (default: random test file)")
    ap.add_argument("--size", type=int, default=256 * 1024, help="random test file size")
    ap.add_argument("--name", default=None, help="uploaded file name")
    ap.add_argument("--mime", default=None, help="MIME type")
    ap.add_argument("--clear", action="store_true", help="clear UPLOADS/ after verification")
    ap.add_argument("--timeout", type=int, default=300, help="overall timeout")
    ap.add_argument("--legacy-begin-sha", action="store_true",
                    help="send the digest only with FILE_BEGIN (pre-0.17.0 shape)")
    ap.add_argument("--end-only-sha", action="store_true",
                    help="send the digest only with FILE_END (what the App does; "
                         "the default sends both)")
    ap.add_argument("--stop-after", type=int, default=0,
                    help="stop after this many bytes without FILE_END (resume test)")
    ap.add_argument("--resume-tid", type=int, default=0,
                    help="continue a staged transfer with this id")
    ap.add_argument("--resume-offset", type=int, default=0,
                    help="staged offset to continue from")
    args = ap.parse_args()
    try:
        return asyncio.run(run(args))
    except KeyboardInterrupt:
        return 1


if __name__ == "__main__":
    sys.exit(main())
