#!/usr/bin/env python3
"""
ToothPaste 板侧自检探针(独立于手机/网页,直接扮演 BLE 发射端)

用途:验证 板子固件整条链路 —— BLE 写入 → protobuf 解析 → ECDH 认证 →
HKDF 会话密钥派生 → AES-256-GCM 解密 → USB HID 键盘/消费控制输出。

依赖(Python 3.10+,仅 Linux 蓝牙经 bluez 测试过):
    python3 -m venv .venv && . .venv/bin/activate
    pip install -r tools/ble-probe-requirements.txt

用法:
    # 常规自检(身份已配对过,一条命令,约 20 秒)
    python3 tools/ble_probe.py

    # 首次对某块新板子使用(需要配对):
    #   1. 手机 ToothPaste 网页断开(板子单客户端)
    #   2. 新开终端运行(并保持该终端聚焦,别点其他窗口):
    #        rm -f /tmp/toothpaste_pubkey.txt && cat > /tmp/toothpaste_pubkey.txt
    #   3. 运行本脚本,长按板子 BOOT 键 10 秒进入配对模式;
    #      公钥会被板子打进上面的终端,脚本自动读取并完成握手。
    python3 tools/ble_probe.py --pubkey-file /tmp/toothpaste_pubkey.txt

    # 指定设备蓝牙地址(跳过扫描);或直接传入设备公钥
    python3 tools/ble_probe.py --address 10:20:BA:32:6E:52
    python3 tools/ble_probe.py --pubkey At1S00N/rYRYzQ1ExEElCt6GSd83x+uNTuv5wgg29IuB

    # 握手分片传输自检(不连板子):分片/重组/超时/越界
    python3 tools/ble_probe.py --selftest

    # 连上后额外发一条 1200 字节的假握手消息(验证固件重组与超时,
    # 结果看固件 UART 日志里的 "HANDSHAKE complete/rejected")
    python3 tools/ble_probe.py --handshake-dummy 1200

    # 免 HID 的链路验证:只做 AUTH → CHALLENGE → VERIFY/PONG,
    # 不敲键盘、不发音量包;打印固件版本与 caps
    python3 tools/ble_probe.py --verify-only
    python3 tools/ble_probe.py --verify-only --handshake-dummy 1200
    python3 tools/ble_probe.py --verify-only --handshake-partial
    python3 tools/ble_probe.py --verify-only --test-unsupported-suite

成功判据(自动):
    - 有 pactl(PipeWire/PulseAudio)时自动对比发送前后系统音量,
      音量精确上涨一格 → 链路全通,打印 PASS,退出码 0;
    - 同时 --text(默认 TP-TEST-OK)会被打进当时聚焦的窗口,可人工确认。

状态与文件:
    身份私钥:~/.config/toothpaste-ble-probe/identity.pem   (首次运行自动生成,
                                                             对应板子里的一个配对槽)
    设备公钥:~/.config/toothpaste-ble-probe/device_pubkey.txt(配对成功后自动保存;
                                                             之后每次运行直接复用)
    板子重刷/清 NVS 后身份会失效:删除上面目录后重新走配对流程。

注意:
    - 写入已限速(每 5 秒最多 1 个 AUTH 包)。勿改回无节流重试——实测会把
      BLE 连接打断(write-without-response 轰炸)。
    - 运行中板子灯出现 黄→青→红闪 循环属脚本重连行为,非故障。
    - 解密失败时板子灯会闪蓝(DROP),本脚本的音量判据会报 FAIL。
"""

import argparse
import asyncio
import base64
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

from bleak import BleakClient, BleakScanner
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF

SERVICE_UUID = "19b10000-e8f2-537e-4f6c-d104768a1214"
TX_CHAR      = "6856e119-2c7b-455a-bf42-cf7ddd2c5907"   # DataPacket 写入(WRITE_NR)
RESP_CHAR    = "6856e119-2c7b-455a-bf42-cf7ddd2c5908"   # ResponsePacket 通知

CONFIG_DIR       = Path(os.environ.get("XDG_CONFIG_HOME", Path.home() / ".config")) / "toothpaste-ble-probe"
IDENTITY_FILE    = CONFIG_DIR / "identity.pem"
DEVICE_PUBKEY    = CONFIG_DIR / "device_pubkey.txt"

HKDF_INFO   = b"aes-gcm-256"   # 必须与固件 SecureSession.cpp / 网页 ECDHContext.tsx 一致
PUBKEY_RE   = re.compile(r"[A-Za-z0-9+/]{44}")  # 33B 压缩公钥的 base64,44 字符无填充

# ---------------- 握手分片传输(PQC_PLAN.md 批次 1) ----------------
# 与固件 firmware/components/ble/handshake_reassembly.h、网页
# web/src/services/packetService/handshake.ts 保持一致。
HANDSHAKE_MAX_MESSAGE_BYTES  = 8192
HANDSHAKE_MAX_FRAGMENT_BYTES = 430
HANDSHAKE_MAX_RESPONSE_BLOB_BYTES = 480   # ResponsePacket.handshakeData(含 iv/tag)
HANDSHAKE_PREFERRED_FRAGMENT = 420   # MTU 517 下的建议值
HANDSHAKE_MAX_FRAGMENTS      = 32
HANDSHAKE_TIMEOUT_MS         = 5000

HANDSHAKE_TYPE_KEM_PUB = 1
HANDSHAKE_TYPE_KEM_CT  = 2
HANDSHAKE_TYPE_TEST    = 0xF0   # 只用于自检;固件会重组后丢弃未知类型

# ResponsePacket.caps 位(与 ble.h / handshake.ts 一致)
CAPS_HANDSHAKE_FRAGMENT = 1 << 0
CAPS_HANDSHAKE_V2       = 1 << 1   # 批次 2;0.12.0 固件不置位


def caps_suite_bit(suite: int) -> int:
    """suite 1..8 对应的 caps 位(位 8..15);suite 0 无需能力位。"""
    if not 1 <= suite <= 8:
        return 0
    return 1 << (7 + suite)


def max_handshake_fragment_bytes(mtu: int) -> int:
    """按协商 MTU 算分片载荷上限;链路太窄时返回 0。"""
    if mtu <= 0:
        return 0
    return max(0, min(HANDSHAKE_PREFERRED_FRAGMENT, mtu - 96))


async def negotiated_mtu(client) -> int:
    """读取实际协商的 ATT MTU。

    bleak 3.x 的 mtu_size 在未主动读取前返回默认值 23,必须调用后端
    _acquire_mtu()(BlueZ 后端私有接口)才会拿到真实值;失败时返回 0,
    调用方应跳过需要 MTU 的测试。
    """
    backend = getattr(client, "_backend", None)
    acquire = getattr(backend, "_acquire_mtu", None)
    if acquire is not None:
        try:
            await acquire()
        except Exception:
            pass
    try:
        return int(getattr(client, "mtu_size", 0) or 0)
    except Exception:
        return 0


def log(msg: str) -> None:
    print(f"[{time.strftime('%H:%M:%S')}] {msg}", flush=True)


# ---------------- 极简 protobuf 编解码(proto3,按 toothpacket.proto 字段号) ----------------
def _varint(n: int) -> bytes:
    out = b""
    while True:
        b = n & 0x7F
        n >>= 7
        out += bytes([b | (0x80 if n else 0)])
        if not n:
            return out

def _tag(field: int, wire: int) -> bytes:
    return _varint((field << 3) | wire)

def _ld(field: int, data: bytes) -> bytes:
    return _tag(field, 2) + _varint(len(data)) + data

def _vi(field: int, n: int) -> bytes:
    return _tag(field, 0) + _varint(n)

def build_auth_packet(pub_b64_ascii: bytes) -> bytes:
    """未加密 AUTH 包:encryptedData=自身公钥 base64 ASCII,dataLen 必须等于其长度。"""
    p  = _vi(1, 1)                    # packetID = AUTH_PACKET
    p += _vi(2, 1)                    # packetNumber
    p += _vi(4, 1)                    # slowMode = true
    p += _ld(5, b"\x00" * 12)         # iv 占位
    p += _vi(6, len(pub_b64_ascii))   # dataLen(固件配对路径依赖此值)
    p += _ld(7, pub_b64_ascii)        # encryptedData
    p += _ld(8, b"\x00" * 16)         # tag 占位
    return p

def build_encrypted_packet(iv: bytes, ct: bytes, tag: bytes,
                           packet_id: int = 0, packet_number: int = 1,
                           total_packets: int = 1, crypto_suite: int = 0) -> bytes:
    """DataPacket。packet_id: 0=DATA, 1=AUTH(不加密时另走 build_auth_packet), 2=HANDSHAKE。"""
    p  = _vi(1, packet_id) + _vi(2, packet_number) + _vi(3, total_packets) + _vi(4, 1)
    p += _ld(5, iv) + _vi(6, len(ct)) + _ld(7, ct) + _ld(8, tag)
    if crypto_suite:
        p += _vi(9, crypto_suite)
    return p

def build_handshake_packet(type_: int, frag_index: int, frag_count: int, data: bytes) -> bytes:
    """HandshakePacket{type, fragIndex, fragCount, data}(作为加密前的明文)。"""
    return (_vi(1, type_) + _vi(2, frag_index) + _vi(3, frag_count) + _ld(4, data))

def fragment_handshake(type_: int, payload: bytes,
                       max_fragment: int = HANDSHAKE_PREFERRED_FRAGMENT) -> list[bytes]:
    """把一条握手消息切成 HandshakePacket 序列(已序列化)。"""
    if not 0 <= type_ <= 0xFF:
        raise ValueError(f"handshake type must be 0..255, got {type_}")
    if not 1 <= max_fragment <= HANDSHAKE_MAX_FRAGMENT_BYTES:
        raise ValueError(f"fragment size must be 1..{HANDSHAKE_MAX_FRAGMENT_BYTES}, got {max_fragment}")
    if len(payload) > HANDSHAKE_MAX_MESSAGE_BYTES:
        raise ValueError(f"message is {len(payload)} B, max {HANDSHAKE_MAX_MESSAGE_BYTES} B")
    count = max(1, (len(payload) + max_fragment - 1) // max_fragment)
    if count > HANDSHAKE_MAX_FRAGMENTS:
        raise ValueError(f"message needs {count} fragments, max {HANDSHAKE_MAX_FRAGMENTS}")
    return [
        build_handshake_packet(type_, i, count, payload[i * max_fragment:(i + 1) * max_fragment])
        for i in range(count)
    ]


class HandshakeReassembler:
    """接收端重组状态机,规则与固件 handshake_reassembly.cpp 相同。"""

    def __init__(self) -> None:
        self.reset()

    def reset(self) -> None:
        self._buffer = bytearray()
        self._type = 0
        self._frag_count = 0
        self._next_index = 0
        self._started_ms = 0
        self.active = False

    def push(self, type_: int, frag_index: int, frag_count: int, data: bytes,
             now_ms: float | None = None) -> tuple[str, bytes | None]:
        """返回 ("need-more"|"complete"|"error", 完整消息或 None)。"""
        now = time.monotonic() * 1000 if now_ms is None else now_ms
        if (len(data) > HANDSHAKE_MAX_FRAGMENT_BYTES
                or not 1 <= frag_count <= HANDSHAKE_MAX_FRAGMENTS
                or not 0 <= frag_index < frag_count
                or not 0 <= type_ <= 0xFF):
            self.reset()
            return "error", None

        if frag_index == 0:
            self.reset()
            self.active = True
            self._type = type_
            self._frag_count = frag_count
            self._next_index = 1
            self._started_ms = now
        else:
            if not self.active:
                self.reset()
                return "error", None
            if now - self._started_ms > HANDSHAKE_TIMEOUT_MS:
                self.reset()
                return "error", None
            if (type_ != self._type or frag_count != self._frag_count
                    or frag_index != self._next_index):
                self.reset()
                return "error", None

        if len(data) > HANDSHAKE_MAX_MESSAGE_BYTES - len(self._buffer):
            self.reset()
            return "error", None

        self._buffer.extend(data)

        if frag_index == 0 and frag_count == 1:
            return self._finish()
        if frag_index != 0:
            self._next_index += 1
            if self._next_index == self._frag_count:
                return self._finish()
        return "need-more", None

    def poll(self, now_ms: float | None = None) -> bool:
        """超时释放半包。返回是否真的释放了。"""
        if not self.active:
            return False
        now = time.monotonic() * 1000 if now_ms is None else now_ms
        if now - self._started_ms > HANDSHAKE_TIMEOUT_MS:
            self.reset()
            return True
        return False

    def _finish(self) -> tuple[str, bytes]:
        message = bytes(self._buffer)
        self.reset()
        return "complete", message


def parse_handshake_packet(data: bytes) -> tuple[int, int, int, bytes]:
    """解析 HandshakePacket 线格式(与 parse_response 共用通用字段解析)。"""
    f = parse_response(data)
    return (int(f.get(1, [0])[0]), int(f.get(2, [0])[0]),
            int(f.get(3, [0])[0]), bytes(f.get(4, [b""])[0]))


def transport_selftest() -> int:
    """不连板子的分片/重组自检;规则与固件、网页端一致。"""
    failures = 0

    def check(cond: bool, msg: str) -> None:
        nonlocal failures
        if not cond:
            failures += 1
            log(f"FAIL: {msg}")

    for size, chunk in ((0, 420), (1, 420), (1184, 420), (1088, 420), (8192, 430)):
        payload = os.urandom(size)
        fragments = fragment_handshake(HANDSHAKE_TYPE_KEM_PUB, payload, chunk)
        reassembler = HandshakeReassembler()
        status, message = "need-more", None
        for i, raw in enumerate(fragments):
            type_, index, count, data = parse_handshake_packet(raw)
            status, message = reassembler.push(type_, index, count, data, now_ms=1000 + i)
        check(status == "complete" and message == payload,
              f"round-trip size={size} chunk={chunk} status={status}")
        check(not reassembler.active, f"reassembler released after size={size}")

    # 乱序必须丢弃整条消息
    fragments = fragment_handshake(HANDSHAKE_TYPE_KEM_CT, os.urandom(900), 420)
    r = HandshakeReassembler()
    t, i, c, d = parse_handshake_packet(fragments[0])
    check(r.push(t, i, c, d, now_ms=0)[0] == "need-more", "first fragment buffered")
    t, i, c, d = parse_handshake_packet(fragments[2])
    check(r.push(t, i, c, d, now_ms=1)[0] == "error", "out-of-order fragment rejected")
    check(not r.active, "out-of-order releases state")

    # 超时释放;边界值仍有效
    t, i, c, d = parse_handshake_packet(fragments[0])
    r.push(t, i, c, d, now_ms=1000)
    check(not r.poll(1000 + HANDSHAKE_TIMEOUT_MS), "poll at exact timeout keeps message")
    check(r.poll(1000 + HANDSHAKE_TIMEOUT_MS + 1), "poll past timeout releases message")
    check(not r.active, "timeout drops partial message")

    # 越界:分片过大 / 片数超限 / 总字节超限
    r.reset()
    check(r.push(1, 0, 1, b"\x00" * (HANDSHAKE_MAX_FRAGMENT_BYTES + 1), now_ms=0)[0] == "error",
          "oversized fragment rejected")
    check(r.push(1, 0, HANDSHAKE_MAX_FRAGMENTS + 1, b"", now_ms=0)[0] == "error",
          "too many fragments rejected")
    try:
        fragment_handshake(1, os.urandom(8193), 430)
        check(False, "oversized message rejected")
    except ValueError:
        pass

    if failures:
        log(f"=== FAIL: {failures} 项握手传输自检失败 ===")
        return 1
    log("=== PASS: 握手分片/重组/超时/越界自检通过 ===")
    return 0


def keyboard_inner(message: str) -> bytes:
    kb = _ld(1, message.encode()) + _vi(2, len(message))
    return _vi(1, 0) + _ld(2, kb)     # packetType=KEYBOARD_STRING + oneof field 2

def consumer_inner(code: int) -> bytes:
    cc = _ld(1, _varint(code)) + _vi(2, 1)
    return _vi(1, 4) + _ld(6, cc)     # packetType=CONSUMER_CONTROL + oneof field 6

def verify_inner(nonce: bytes) -> bytes:
    """VERIFY 包:VerifyPacket{nonce},固件解密成功回 PONG 并原样回传 nonce。"""
    vp = _ld(1, nonce)
    return _vi(1, 5) + _ld(8, vp)     # packetType=COMPOSITE + oneof field 8

def parse_response(data: bytes) -> dict:
    fields, i = {}, 0
    while i < len(data):
        key, shift = 0, 0
        while True:
            b = data[i]; i += 1; key |= (b & 0x7F) << shift; shift += 7
            if not (b & 0x80):
                break
        f, w = key >> 3, key & 7
        if w == 0:
            v, shift = 0, 0
            while True:
                b = data[i]; i += 1; v |= (b & 0x7F) << shift; shift += 7
                if not (b & 0x80):
                    break
            fields.setdefault(f, []).append(v)
        elif w == 2:
            ln, shift = 0, 0
            while True:
                b = data[i]; i += 1; ln |= (b & 0x7F) << shift; shift += 7
                if not (b & 0x80):
                    break
            fields.setdefault(f, []).append(bytes(data[i:i + ln])); i += ln
        else:
            raise ValueError(f"unexpected wire type {w}")
    return fields

RESPONSE_TYPE = {
    0: "KEEPALIVE", 1: "PEER_UNKNOWN", 2: "PEER_KNOWN", 3: "CHALLENGE",
    4: "DECRYPT_FAILED", 5: "PONG", 6: "FILE_ACK", 7: "FILE_CAPS",
    8: "FILE_OK", 9: "FILE_ERROR", 10: "FILE_CLEARED",
    11: "UNSUPPORTED_SUITE", 12: "HANDSHAKE_FRAGMENT",
}


# ---------------- 音量判据(仅 Linux,尽力而为) ----------------
def get_volume() -> int | None:
    if not shutil.which("pactl"):
        return None
    try:
        out = subprocess.run(["pactl", "get-sink-volume", "@DEFAULT_SINK@"],
                             capture_output=True, text=True, timeout=5).stdout
        m = re.search(r"front-left:\s*(\d+)", out)
        return int(m.group(1)) if m else None
    except Exception:
        return None


# ---------------- 设备发现 ----------------
async def find_device(address: str | None):
    if address:
        return await BleakScanner.find_device_by_address(address, timeout=15)
    devices = await BleakScanner.discover(timeout=10, return_adv=True)
    for d, adv in devices.values():
        name = d.name or ""
        if SERVICE_UUID.lower() in [u.lower() for u in adv.service_uuids] or "tooth" in name.lower():
            return d
    return None


def read_pubkey_sources(args) -> tuple[str | None, str]:
    """返回 (公钥, 来源说明)。优先级:--pubkey > 已存 device_pubkey.txt > --pubkey-file。"""
    if args.pubkey:
        return args.pubkey.strip(), "--pubkey 参数"
    if DEVICE_PUBKEY.exists():
        m = PUBKEY_RE.findall(DEVICE_PUBKEY.read_text(errors="replace"))
        if m:
            return m[-1], str(DEVICE_PUBKEY)
    return None, ("--pubkey-file(等待写入)" if args.pubkey_file else "无(需要 --pubkey-file / 已存公钥)")


def watch_pubkey_file(path: Path, timeout_s: int = 60) -> str | None:
    """轮询等待公钥出现在文件里(板子经 USB 把公钥打进聚焦的 `cat > 文件` 终端)。"""
    for _ in range(timeout_s):
        if path.exists():
            m = PUBKEY_RE.findall(path.read_text(errors="replace"))
            if m:
                return m[-1]
        time.sleep(1)
    return None


# ---------------- 主流程 ----------------
async def run(args) -> int:
    CONFIG_DIR.mkdir(parents=True, exist_ok=True)

    # 本方身份(固定复用,对应板子里一个配对槽)
    if IDENTITY_FILE.exists():
        my_priv = serialization.load_pem_private_key(IDENTITY_FILE.read_bytes(), password=None)
        log(f"复用身份: {IDENTITY_FILE}")
    else:
        my_priv = ec.generate_private_key(ec.SECP256R1())
        IDENTITY_FILE.write_bytes(my_priv.private_bytes(
            serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
            serialization.NoEncryption()))
        IDENTITY_FILE.chmod(0o600)
        log(f"生成新身份: {IDENTITY_FILE}")
    my_pub65 = my_priv.public_key().public_bytes(
        serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
    auth_pkt = build_auth_packet(base64.b64encode(my_pub65))

    dev_pub_b64, src = read_pubkey_sources(args)
    if dev_pub_b64:
        log(f"设备公钥(来自 {src}): {dev_pub_b64}")
    elif args.pubkey_file:
        log(f"无已存公钥,将监听 {args.pubkey_file}(请保持 cat 终端聚焦并长按 BOOT 10 秒)")
    else:
        log("!! 没有任何公钥来源:首次使用请加 --pubkey-file 并按脚本头部说明配对")
        return 2

    vol_before = get_volume()
    if vol_before is not None:
        log(f"音量基线: {vol_before}")

    overall_deadline = time.time() + args.timeout
    attempt = 0
    while time.time() < overall_deadline:
        attempt += 1
        try:
            log(f"=== 第 {attempt} 次连接 ===")
            dev = await find_device(args.address)
            if not dev:
                log("未扫描到设备(手机网页若连着请先断开),5 秒后重试")
                await asyncio.sleep(5)
                continue
            log(f"连接 {dev.name} [{dev.address}]")

            notifications: asyncio.Queue = asyncio.Queue()

            def on_notify(_c, data: bytearray):
                try:
                    f = parse_response(bytes(data))
                    notifications.put_nowait((
                        RESPONSE_TYPE.get(f.get(1, [None])[0], "?"),
                        bytes(f.get(2, [b""])[0]),
                        f.get(3, [b""])[0].decode(errors="replace"),
                        int(f.get(5, [0])[0])))
                except Exception:
                    notifications.put_nowait(("PARSE_ERR", b"", "", 0))

            async with BleakClient(dev.address) as client:
                await client.start_notify(RESP_CHAR, on_notify)
                mtu = await negotiated_mtu(client)
                log(f"已连接并订阅通知(ATT MTU={mtu})")

                # 限速握手循环:每 5 秒最多写一个 AUTH(严禁提速,见脚本头部说明)
                salt = None
                peer_unknown = 0
                while time.time() < overall_deadline:
                    await client.write_gatt_char(TX_CHAR, auth_pkt, response=False)
                    cycle_end = time.time() + 5
                    while time.time() < cycle_end:
                        try:
                            name, cd, fw, caps = await asyncio.wait_for(
                                notifications.get(), timeout=max(0.1, cycle_end - time.time()))
                        except asyncio.TimeoutError:
                            break
                        if name == "CHALLENGE" and len(cd) >= 32:
                            salt = cd[:32]
                            caps_desc = "v1(无 caps)"
                            if caps:
                                caps_desc = f"caps=0x{caps:08x}"
                                if caps & CAPS_HANDSHAKE_FRAGMENT:
                                    caps_desc += " [handshake-fragment]"
                                if caps & CAPS_HANDSHAKE_V2:
                                    caps_desc += " [handshake-v2]"
                            log(f"<== CHALLENGE! salt={salt.hex()} (fw={fw}, {caps_desc})")
                            break
                        if name == "PEER_UNKNOWN":
                            peer_unknown += 1
                            if peer_unknown % 10 == 1:
                                log(f"<== PEER_UNKNOWN × {peer_unknown}(等待配对模式:长按 BOOT 10 秒)")
                        else:
                            log(f"<== {name}")
                    if salt:
                        break
                if not salt:
                    log("!! 未等到 CHALLENGE(身份可能已失效——板子重刷过?删掉 "
                        f"{CONFIG_DIR} 后重新配对)")
                    return 4

                # 解析设备公钥(必要时等待文件出现)
                if not dev_pub_b64 and args.pubkey_file:
                    log(f"等待公钥写入 {args.pubkey_file} ...")
                    dev_pub_b64 = await asyncio.to_thread(
                        watch_pubkey_file, Path(args.pubkey_file))
                if not dev_pub_b64:
                    log("!! 未拿到设备公钥(终端焦点丢了?)")
                    return 5
                dev_pub_b64 = dev_pub_b64.strip()

                dev_pub = ec.EllipticCurvePublicKey.from_encoded_point(
                    ec.SECP256R1(), base64.b64decode(dev_pub_b64))
                shared = my_priv.exchange(ec.ECDH(), dev_pub)
                aes_key = HKDF(algorithm=hashes.SHA256(), length=32,
                               salt=salt, info=HKDF_INFO).derive(shared)
                log("会话密钥派生完成")

                async def send_inner(inner: bytes, desc: str):
                    iv = os.urandom(12)
                    ct_tag = AESGCM(aes_key).encrypt(iv, inner, None)
                    pkt = build_encrypted_packet(iv, ct_tag[:-16], ct_tag[-16:])
                    await client.write_gatt_char(TX_CHAR, pkt, response=False)
                    log(f"==> 已发送加密{desc} ({len(pkt)}B)")

                # 握手分片传输测试:发一条随机内容的假消息,固件应重组后丢弃。
                # 判据在固件 UART 日志里(本地 USB 没有控制台,见 SERIAL_DEBUG.md)。
                async def send_handshake_dummy() -> None:
                    mtu = await negotiated_mtu(client)
                    max_frag = max_handshake_fragment_bytes(mtu)
                    if max_frag < 50:
                        log(f"!! MTU={mtu} 太小,无法发送握手测试分片(需要 MTU >= 146)")
                        return
                    payload = os.urandom(args.handshake_dummy)
                    fragments = fragment_handshake(
                        HANDSHAKE_TYPE_TEST, payload, max_frag)
                    log(f"==> 握手指令测试: {len(payload)}B / {len(fragments)} 片 / "
                        f"每片 ≤{max_frag}B (MTU={mtu})")
                    for i, frag in enumerate(fragments):
                        iv = os.urandom(12)
                        ct_tag = AESGCM(aes_key).encrypt(iv, frag, None)
                        pkt = build_encrypted_packet(
                            iv, ct_tag[:-16], ct_tag[-16:],
                            packet_id=2, packet_number=i + 1,
                            total_packets=len(fragments))
                        await client.write_gatt_char(TX_CHAR, pkt, response=False)
                        # 固件接收队列 32 槽;小步放慢,避免写速超过 packetTask
                        await asyncio.sleep(0.05)
                    log("==> 握手测试消息发送完毕;看固件日志 "
                        "'HANDSHAKE complete ... (batch 1: no consumer, dropped)'")

                # 只发第 1 片,验证固件 5000 ms 后释放半包并打超时日志。
                async def send_handshake_partial() -> None:
                    mtu = await negotiated_mtu(client)
                    max_frag = max_handshake_fragment_bytes(mtu)
                    if max_frag < 50:
                        log(f"!! MTU={mtu} 太小,无法发送握手测试分片(需要 MTU >= 146)")
                        return
                    payload = os.urandom(max(600, max_frag + 1))
                    fragments = fragment_handshake(
                        HANDSHAKE_TYPE_TEST, payload, max_frag)
                    iv = os.urandom(12)
                    ct_tag = AESGCM(aes_key).encrypt(iv, fragments[0], None)
                    pkt = build_encrypted_packet(
                        iv, ct_tag[:-16], ct_tag[-16:],
                        packet_id=2, packet_number=1,
                        total_packets=len(fragments))
                    await client.write_gatt_char(TX_CHAR, pkt, response=False)
                    log(f"==> 半包测试:只发 1/{len(fragments)} 片;"
                        "固件应在约 5000ms 后打印 "
                        "'HANDSHAKE reassembly timeout ... partial message dropped'")
                    # 保持连接,否则断连会直接复位重组状态,看不到超时日志
                    await asyncio.sleep(6.5)
                    log("==> 半包等待 6.5s 结束,可以检查固件日志了")

                # 免 HID 的链路验证:发 VERIFY,等 PONG 原样回传 nonce。
                # 不敲键盘、不发音量包,适合无人值守回归。
                if args.verify_only:
                    nonce = os.urandom(16)
                    await send_inner(verify_inner(nonce), "VERIFY")
                    pong_nonce = None
                    pong_fw = ""
                    pong_caps = 0
                    pong_deadline = time.time() + 3
                    while time.time() < pong_deadline:
                        try:
                            name, cd, fw_n, caps_n = await asyncio.wait_for(
                                notifications.get(),
                                timeout=max(0.1, pong_deadline - time.time()))
                        except asyncio.TimeoutError:
                            break
                        if name == "PONG":
                            pong_nonce, pong_fw, pong_caps = cd, fw_n, caps_n
                            break
                        log(f"<== {name}")
                    if pong_nonce != nonce:
                        log("!! VERIFY/PONG 失败:超时或 nonce 不一致——两侧密钥不匹配,"
                            f"删除 {DEVICE_PUBKEY} 后重新配对")
                        return 6
                    caps_desc = (f"caps=0x{pong_caps:08x}" if pong_caps
                                 else "caps=0(v1 固件)")
                    log(f"=== PASS: VERIFY/PONG 一致, fw={pong_fw}, {caps_desc} ===")
                    if not (pong_caps & CAPS_HANDSHAKE_FRAGMENT):
                        log("!! 固件未声明 HANDSHAKE_FRAGMENT 能力,0.12.0 应置位")
                    DEVICE_PUBKEY.write_text(dev_pub_b64 + "\n")
                    if args.handshake_dummy > 0:
                        await send_handshake_dummy()
                    if args.handshake_partial:
                        await send_handshake_partial()
                    if args.test_unsupported_suite:
                        # 发一个 cryptoSuite=1 的数据包;固件必须回
                        # UNSUPPORTED_SUITE 并丢弃,不能静默降级。
                        iv = os.urandom(12)
                        ct_tag = AESGCM(aes_key).encrypt(iv, verify_inner(os.urandom(16)), None)
                        pkt = build_encrypted_packet(
                            iv, ct_tag[:-16], ct_tag[-16:], crypto_suite=1)
                        await client.write_gatt_char(TX_CHAR, pkt, response=False)
                        log("==> 已发送 cryptoSuite=1 数据包,等待 UNSUPPORTED_SUITE")
                        suite_deadline = time.time() + 2
                        suite_reply = None
                        while time.time() < suite_deadline:
                            try:
                                name, cd, fw_n, caps_n = await asyncio.wait_for(
                                    notifications.get(),
                                    timeout=max(0.1, suite_deadline - time.time()))
                            except asyncio.TimeoutError:
                                break
                            if name == "UNSUPPORTED_SUITE":
                                suite_reply = name
                                break
                            log(f"<== {name}")
                        if suite_reply != "UNSUPPORTED_SUITE":
                            log("!! 未收到 UNSUPPORTED_SUITE,未知 suite 没有被明确拒绝")
                            return 6
                        log("=== PASS: 固件明确拒绝未知 cryptoSuite ===")
                    return 0

                await send_inner(keyboard_inner(args.text + "\n"), f"打字包 '{args.text}'")
                await asyncio.sleep(1.5)
                if not args.no_volume:
                    try:
                        await send_inner(consumer_inner(0x00E9), "音量+ 包")
                    except Exception as e:
                        log(f"(音量包发送失败: {e})")
                await asyncio.sleep(2)

                if args.handshake_dummy > 0:
                    await send_handshake_dummy()
                if args.handshake_partial:
                    await send_handshake_partial()

                # 保存公钥供下次直接使用
                DEVICE_PUBKEY.write_text(dev_pub_b64 + "\n")
                log(f"设备公钥已保存到 {DEVICE_PUBKEY}")

                vol_after = get_volume()
                if vol_before is not None and vol_after is not None:
                    if vol_after > vol_before:
                        log(f"=== PASS:音量 {vol_before} → {vol_after},"
                            "加密链路端到端验证通过 ===")
                        return 0
                    log(f"=== FAIL:音量未变化({vol_before} → {vol_after})——"
                        "板子可能闪了蓝灯(DROP),多为公钥不匹配,删除 "
                        f"{DEVICE_PUBKEY} 后重新配对 ===")
                    return 6
                log(f"=== 完成:{args.text} 应已打入聚焦窗口(无 pactl,音量判据不可用)===")
                return 0

        except Exception as e:
            log(f"连接异常: {type(e).__name__}: {e},3 秒后重试")
            await asyncio.sleep(3)

    log("!! 总超时,未完成")
    return 4


def main() -> int:
    ap = argparse.ArgumentParser(
        description="ToothPaste 板侧自检探针(详见脚本头部文档)",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    ap.add_argument("--address", default=None,
                    help="板子蓝牙地址(不给则按服务 UUID/名称扫描)")
    ap.add_argument("--pubkey", default=None,
                    help="直接指定设备公钥(44 字符 base64)")
    ap.add_argument("--pubkey-file", default=None,
                    help="首次配对时监听的公钥文件(配合 `cat > 文件` 使用)")
    ap.add_argument("--text", default="TP-TEST-OK", help="测试打入的字符串")
    ap.add_argument("--no-volume", action="store_true", help="不发音量+包")
    ap.add_argument("--timeout", type=int, default=300, help="总超时秒数")
    ap.add_argument("--handshake-dummy", type=int, default=0, metavar="BYTES",
                    help="连上后额外发一条该字节数的假握手消息(0=不发);"
                         "分片规则与固件一致,结果看固件 UART 日志")
    ap.add_argument("--selftest", action="store_true",
                    help="只跑本地握手分片/重组自检,不连接板子")
    ap.add_argument("--test-unsupported-suite", action="store_true",
                    help="发送 cryptoSuite=1 的数据包,验证固件回 UNSUPPORTED_SUITE")
    ap.add_argument("--handshake-partial", action="store_true",
                    help="只发一条握手消息的第 1 片,再保持连接 6.5s,"
                         "验证固件 5000ms 超时释放半包")
    ap.add_argument("--verify-only", action="store_true",
                    help="连上后只做 VERIFY/PONG 验证,不敲键盘、不发音量包;"
                         "可与其他测试参数组合")
    args = ap.parse_args()
    if args.selftest:
        return transport_selftest()
    try:
        return asyncio.run(run(args))
    except KeyboardInterrupt:
        return 1


if __name__ == "__main__":
    sys.exit(main())
