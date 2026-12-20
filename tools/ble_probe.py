#!/usr/bin/env python3
"""
ToothBridge 板侧自检探针(独立于手机/网页,直接扮演 BLE 发射端)

用途:验证 板子固件整条链路 —— BLE 写入 → protobuf 解析 → ECDH 认证 →
HKDF 会话密钥派生 → AES-256-GCM 解密 → USB HID 键盘/消费控制输出。

依赖(Python 3.10+,仅 Linux 蓝牙经 bluez 测试过):
    python3 -m venv .venv && . .venv/bin/activate
    pip install -r tools/ble-probe-requirements.txt

用法:
    # 常规自检(身份已配对过,一条命令,约 20 秒)
    python3 tools/ble_probe.py

    # 首次对某块新板子使用(需要配对):
    #   1. 手机 ToothBridge 网页断开(板子单客户端)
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

    # 同一进程内连续两次建连,验证固件清理了上一个连接的握手状态:
    # 连接 → VERIFY/PONG → 断开 → 等待 → 重连 → VERIFY/PONG
    python3 tools/ble_probe.py --two-connections

    # 拒绝路径回归:发一条 合法frag0 → 431B frag1 → 合法frag1 的序列。
    # 固件必须丢弃整条消息,之后真正的握手仍能完成(PROTOCOL.md「不能续传」)。
    # (只在 v2/suite 2 下有效:需要在真实握手序列中插入被拒绝的分片)
    python3 tools/ble_probe.py --verify-only --handshake-fault

    # 数据门禁回归:发 num_frames>frames_count 的鼠标包与套件降级包。
    # 固件必须全部拒绝、不得产生 HID 输出。只在 --verify-only 下有效。
    python3 tools/ble_probe.py --verify-only --test-data-gate

    # 开机窗口(PH-01):连上后不发 AUTH,直接用全 0 密钥封一个键盘包。
    # 固件必须在解密之前丢弃(`DATA dropped: no session key ...`)
    python3 tools/ble_probe.py --all-zero-key

    # v2 混合握手(旧固件路径):AUTH 声明 suite 1,收到 KEM_PUB 后回 KEM_CT,
    # VERIFY 带 transcript hash。--v1 强制旧路径,--v2 要求 v2。
    python3 tools/ble_probe.py --verify-only
    python3 tools/ble_probe.py --verify-only --v2

    # suite 2 纯 PQC(0.15.0+ 默认):读取只读身份分片,校验 44 字符配对码,
    # 生成 ML-DSA-65 身份;握手为 CLIENT_IDENTITY/KEM_PUB/BOARD_SIG/
    # KEM_CT/CLIENT_SIG。--v1 / --v2 可强制旧路径。
    python3 tools/ble_probe.py --verify-only

    # 固件 0.14.0 起配对标签改为 SHA-256/128,0.15.0 起新配对只支持 suite 2:
    # 丢弃已存身份/设备身份/能力钉扎,按首次配对流程重来
    python3 tools/ble_probe.py --re-pair --pubkey-file /tmp/toothpaste_pubkey.txt

成功判据(自动):
    - 有 pactl(PipeWire/PulseAudio)时自动对比发送前后系统音量,
      音量精确上涨一格 → 链路全通,打印 PASS,退出码 0;
    - 同时 --text(默认 TP-TEST-OK)会被打进当时聚焦的窗口,可人工确认。

状态与文件:
    身份私钥:~/.config/toothpaste-ble-probe/identity.pem   (旧 v1/v2 路径;首次运行自动生成)
    suite-2 身份:~/.config/toothpaste-ble-probe/identity_v3.json (ML-DSA-65 seed + 身份包)
    板子身份包:~/.config/toothpaste-ble-probe/board_identity.bin (配对时钉扎,重连时比对)
    设备公钥:~/.config/toothpaste-ble-probe/device_pubkey.txt (旧路径配对成功后自动保存)
    板子重刷/清 NVS 后身份会失效:删除上面目录或加 --re-pair 后重新走配对流程。

注意:
    - 写入已限速(每 5 秒最多 1 个 AUTH 包)。勿改回无节流重试——实测会把
      BLE 连接打断(write-without-response 轰炸)。
    - 运行中板子灯出现 黄→青→红闪 循环属脚本重连行为,非故障。
    - 解密失败时板子灯会闪蓝(DROP),本脚本的音量判据会报 FAIL。
"""

import argparse
import asyncio
import base64
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

from bleak import BleakClient, BleakScanner
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, mlkem, mldsa
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF

SERVICE_UUID = "19b10000-e8f2-537e-4f6c-d104768a1214"
TX_CHAR      = "6856e119-2c7b-455a-bf42-cf7ddd2c5907"   # DataPacket 写入(WRITE_NR)

# AUTH 的 clientSessionId 只用于日志关联:固件把它打到本连接每条第一方日志的
# `s=` 上(docs/OBSERVABILITY.md)。固定值让串口日志可以直接 grep `s=9001`,
# 不参与鉴权,也不影响握手结果。
PROBE_SESSION_ID = 9001
RESP_CHAR    = "6856e119-2c7b-455a-bf42-cf7ddd2c5908"   # ResponsePacket 通知

CONFIG_DIR       = Path(os.environ.get("XDG_CONFIG_HOME", Path.home() / ".config")) / "toothpaste-ble-probe"
IDENTITY_FILE    = CONFIG_DIR / "identity.pem"
DEVICE_PUBKEY    = CONFIG_DIR / "device_pubkey.txt"
DEVICE_CAPS      = CONFIG_DIR / "device_caps.txt"
IDENTITY_V3      = CONFIG_DIR / "identity_v3.json"
BOARD_IDENTITY   = CONFIG_DIR / "board_identity.bin"

HKDF_INFO   = b"aes-gcm-256"   # 必须与固件 SecureSession.cpp / 网页 ECDHContext.tsx 一致
PUBKEY_RE   = re.compile(r"[A-Za-z0-9+/=]{44}")  # 44-char pairing code / legacy public key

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

# v2 混合密钥交换(与固件 ble_v2.cpp、网页 v2.ts 逐字节一致)
V2_KEX_INFO         = b"toothpaste-v2-kex"
V2_AEAD_INFO        = b"toothpaste-v2 aead"
V2_TRANSCRIPT_LABEL = b"toothpaste-v2 transcript"
V2_KEM_PUB_BYTES    = 1184
V2_KEM_CT_BYTES     = 1088
V2_SS_BYTES         = 32
V2_SUITE            = 1

# ---------------- suite 2:纯 PQC 身份(PQC_PLAN.md 批次 5) ----------------
V3_SUITE            = 2
V3_BOARD_SIG_LABEL  = b"toothpaste-v3 board"
V3_CLIENT_SIG_LABEL = b"toothpaste-v3 client"
V3_TRANSCRIPT_LABEL = b"toothpaste-v3 transcript"
V3_AEAD_INFO        = b"toothpaste-v3 aead"
V3_IDENTITY_MAGIC   = b"TPQ1"
V3_IDENTITY_VERSION = 1
V3_SIG_ALG_MLDSA65  = 1
V3_KEM_ALG_MLKEM1024 = 2
V3_IDENTITY_HEADER  = 12
V3_IDENTITY_MAX     = 2048
V3_DSA_PK_BYTES     = 1952
V3_DSA_SIG_BYTES    = 3309
V3_KEM_PK_BYTES     = 1568
V3_KEM_CT_BYTES     = 1568
V3_SALT_BYTES       = 32

HANDSHAKE_TYPE_CLIENT_IDENTITY = 3
HANDSHAKE_TYPE_BOARD_SIG       = 4
HANDSHAKE_TYPE_CLIENT_SIG      = 5

IDENTITY_CHUNK_UUIDS = [
    "19b10003-e8f2-537e-4f6c-d104768a1214",
    "19b10004-e8f2-537e-4f6c-d104768a1214",
    "19b10005-e8f2-537e-4f6c-d104768a1214",
    "19b10006-e8f2-537e-4f6c-d104768a1214",
    "19b10007-e8f2-537e-4f6c-d104768a1214",
    "19b10008-e8f2-537e-4f6c-d104768a1214",
    "19b10009-e8f2-537e-4f6c-d104768a1214",
    "19b1000a-e8f2-537e-4f6c-d104768a1214",
    "19b1000b-e8f2-537e-4f6c-d104768a1214",
    "19b1000c-e8f2-537e-4f6c-d104768a1214",
    "19b1000d-e8f2-537e-4f6c-d104768a1214",
    "19b1000e-e8f2-537e-4f6c-d104768a1214",
    "19b1000f-e8f2-537e-4f6c-d104768a1214",
]

# ResponsePacket.caps 位(与 ble.h / handshake.ts 一致)
CAPS_HANDSHAKE_FRAGMENT = 1 << 0
CAPS_HANDSHAKE_V2       = 1 << 1   # 批次 2;0.12.0 固件不置位
CAPS_PAIRING_LABEL_SHA256 = 1 << 2  # 批次 3;0.14.0 起配对标签为 SHA-256/128
CAPS_PQC_IDENTITY       = 1 << 3   # 批次 5;suite 2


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


V3_MIN_FRAGMENT_BYTES = 104


def choose_v3_fragment_bytes(announced: int, mtu: int) -> tuple[int, str]:
    """选择 suite 2 客户端方向的分片大小,返回 (字节数, 来源)。

    CHALLENGE 下发的字段非 0 时优先使用并夹到 104..430;字段为 0 或缺失时,
    本机读到 MTU 就按 max_handshake_fragment_bytes 计算,否则回退 104 B。
    规则与 web/src/services/packetService/v3.ts 的 chooseV3HandshakeFragmentBytes 一致。
    """
    if announced > 0:
        clamped = max(V3_MIN_FRAGMENT_BYTES,
                      min(HANDSHAKE_MAX_FRAGMENT_BYTES, int(announced)))
        return clamped, "announced"
    if mtu > 0:
        return max_handshake_fragment_bytes(mtu), "mtu"
    return V3_MIN_FRAGMENT_BYTES, "fallback"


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

def build_auth_packet(pub_b64_ascii: bytes, crypto_suite: int = 0,
                      client_session_id: int = 0) -> bytes:
    """未加密 AUTH 包:encryptedData=自身公钥 base64 或 suite-2 标签,dataLen 等于其长度。

    cryptoSuite 在 AUTH 上表示握手意图:0 = v1,1 = 请求 v2 混合握手,
    2 = 请求 suite 2(载荷是 32 字符十六进制身份标签)。

    clientSessionId:日志关联号。固件把它打到本连接每条第一方日志的 `s=`
    上(见 docs/OBSERVABILITY.md),脚本固定用 PROBE_SESSION_ID 便于 grep。
    它不参与鉴权,固件只写日志。
    """
    p  = _vi(1, 1)                    # packetID = AUTH_PACKET
    p += _vi(2, 1)                    # packetNumber
    p += _vi(4, 1)                    # slowMode = true
    p += _ld(5, b"\x00" * 12)         # iv 占位
    p += _vi(6, len(pub_b64_ascii))   # dataLen(固件配对路径依赖此值)
    p += _ld(7, pub_b64_ascii)        # encryptedData
    p += _ld(8, b"\x00" * 16)         # tag 占位
    if crypto_suite:
        p += _vi(9, crypto_suite)
    if client_session_id:
        p += _vi(10, client_session_id)  # clientSessionId:仅日志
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

    @property
    def buffered_bytes(self) -> int:
        """已接收但尚未完成重组的字节数。"""
        return len(self._buffer)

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
            if (type_ != self._type or frag_count != self._frag_count):
                self.reset()
                return "error", None
            # 重复片已收进缓冲:忽略而不是丢弃整条；断序仍是错误。
            if frag_index < self._next_index:
                return "need-more", None
            if frag_index != self._next_index:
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


# ---------------- v2 混合密钥交换 ----------------
def transcript_sha256(auth_pub: bytes, salt: bytes, kem_pub: bytes, kem_ct: bytes) -> bytes:
    """与固件 ble_v2.cpp buildTranscript() 完全相同的 transcript。"""
    h = hashlib.sha256()
    h.update(V2_TRANSCRIPT_LABEL)
    h.update(len(auth_pub).to_bytes(2, "little"))
    h.update(auth_pub)
    h.update(salt)
    h.update(len(kem_pub).to_bytes(4, "little"))
    h.update(kem_pub)
    h.update(len(kem_ct).to_bytes(4, "little"))
    h.update(kem_ct)
    return h.digest()


def derive_hkdf(ikm: bytes, salt: bytes, info: bytes) -> bytes:
    return HKDF(algorithm=hashes.SHA256(), length=32, salt=salt, info=info).derive(ikm)


def decrypt_handshake_blob(key: bytes, blob: bytes) -> bytes:
    """解密 ResponsePacket.handshakeData:iv(12) || ciphertext || tag(16)。"""
    if len(blob) < 12 + 16:
        raise ValueError(f"handshake blob too short: {len(blob)}")
    return AESGCM(key).decrypt(blob[:12], blob[12:], None)


# ---------------- suite 2 身份与握手(PQC_PLAN.md 批次 5) ----------------
def build_identity_package(pk: bytes) -> bytes:
    if len(pk) != V3_DSA_PK_BYTES:
        raise ValueError(f"ML-DSA public key must be {V3_DSA_PK_BYTES} B")
    return (V3_IDENTITY_MAGIC + bytes([V3_IDENTITY_VERSION, V3_SIG_ALG_MLDSA65,
                                      V3_KEM_ALG_MLKEM1024, 0])
            + len(pk).to_bytes(2, "little") + b"\x00\x00" + pk)


def parse_identity_package(data: bytes) -> bytes:
    if len(data) < V3_IDENTITY_HEADER:
        raise ValueError("identity package too short")
    if data[:4] != V3_IDENTITY_MAGIC:
        raise ValueError("identity package magic mismatch")
    if data[4] != V3_IDENTITY_VERSION:
        raise ValueError("unsupported identity package version")
    if data[5] != V3_SIG_ALG_MLDSA65 or data[6] != V3_KEM_ALG_MLKEM1024:
        raise ValueError("unsupported identity algorithms")
    pk_len = int.from_bytes(data[8:10], "little")
    if pk_len != V3_DSA_PK_BYTES or len(data) != V3_IDENTITY_HEADER + pk_len:
        raise ValueError("identity package length mismatch")
    return data[V3_IDENTITY_HEADER:]


def identity_label(package: bytes) -> str:
    return hashlib.sha256(package).hexdigest()[:32]


def identity_commitment(package: bytes) -> str:
    return base64.b64encode(hashlib.sha256(package).digest()).decode()


def v3_board_sig_data(salt: bytes, id_t: bytes, id_b: bytes, kem_pub: bytes) -> bytes:
    return (V3_BOARD_SIG_LABEL + salt
            + len(id_t).to_bytes(2, "little") + id_t
            + len(id_b).to_bytes(2, "little") + id_b
            + len(kem_pub).to_bytes(4, "little") + kem_pub)


def v3_client_sig_data(salt: bytes, id_t: bytes, id_b: bytes,
                       kem_pub: bytes, kem_ct: bytes) -> bytes:
    return (V3_CLIENT_SIG_LABEL + salt
            + len(id_t).to_bytes(2, "little") + id_t
            + len(id_b).to_bytes(2, "little") + id_b
            + len(kem_pub).to_bytes(4, "little") + kem_pub
            + len(kem_ct).to_bytes(4, "little") + kem_ct)


def v3_transcript(salt: bytes, id_t: bytes, id_b: bytes,
                  kem_pub: bytes, kem_ct: bytes) -> bytes:
    return (V3_TRANSCRIPT_LABEL + salt
            + len(id_t).to_bytes(2, "little") + id_t
            + len(id_b).to_bytes(2, "little") + id_b
            + len(kem_pub).to_bytes(4, "little") + kem_pub
            + len(kem_ct).to_bytes(4, "little") + kem_ct)


def load_v3_identity():
    """读取本机 ML-DSA 身份;返回 (seed, private, package, label) 或 None。"""
    try:
        data = json.loads(IDENTITY_V3.read_text())
        seed = bytes.fromhex(data["seed"])
        package = bytes.fromhex(data["package"])
        priv = mldsa.MLDSA65PrivateKey.from_seed_bytes(seed)
        if priv.public_key().public_bytes_raw() != parse_identity_package(package):
            raise ValueError("stored seed and package disagree")
        return seed, priv, package, identity_label(package)
    except FileNotFoundError:
        return None
    except Exception as e:
        log(f"!! 读取 suite-2 身份失败: {e}")
        return None


def save_v3_identity(seed: bytes, package: bytes) -> None:
    IDENTITY_V3.write_text(json.dumps({
        "seed": seed.hex(),
        "package": package.hex(),
        "label": identity_label(package),
    }))
    IDENTITY_V3.chmod(0o600)


def invert_case(text: str) -> str:
    return "".join(c.lower() if c.isupper() else c.upper() if c.islower() else c
                   for c in text)


async def read_board_identity(client) -> bytes | None:
    """读取板子的只读身份分片;旧固件没有这些特征值,返回 None。"""
    chunks = []
    try:
        for uuid in IDENTITY_CHUNK_UUIDS:
            chunks.append(bytes(await client.read_gatt_char(uuid)))
    except Exception:
        return None
    data = b"".join(chunks)
    if len(data) < V3_IDENTITY_HEADER:
        return None
    pk_len = int.from_bytes(data[8:10], "little")
    total = V3_IDENTITY_HEADER + pk_len
    if total > len(data):
        return None
    package = data[:total]
    parse_identity_package(package)
    return package


def fragment_handshake_plain(type_: int, payload: bytes,
                             max_fragment: int) -> list[bytes]:
    """suite 2:分片本身是明文,装在 HANDSHAKE_PACKET 的 encryptedData 里。"""
    return fragment_handshake(type_, payload, max_fragment)


async def send_plain_handshake(client, type_: int, payload: bytes,
                               max_fragment: int) -> None:
    fragments = fragment_handshake_plain(type_, payload, max_fragment)
    log(f"==> suite-2 handshake type={type_} {len(payload)}B / {len(fragments)} 片")
    for i, fragment in enumerate(fragments):
        pkt = build_encrypted_packet(b"\x00" * 12, fragment, b"\x00" * 16,
                                     packet_id=2, packet_number=i + 1,
                                     total_packets=len(fragments),
                                     crypto_suite=V3_SUITE)
        await client.write_gatt_char(TX_CHAR, pkt, response=False)
        await asyncio.sleep(0.02)


async def collect_board_message(notifications: asyncio.Queue,
                                expected_type: int, timeout: float = 5.0) -> bytes:
    """等待一条明文 HANDSHAKE_FRAGMENT 消息并重组。"""
    reassembler = HandshakeReassembler()
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            name, _cd, _fw, _caps, hd, _frag = await asyncio.wait_for(
                notifications.get(), timeout=max(0.05, deadline - time.time()))
        except asyncio.TimeoutError:
            break
        if name != "HANDSHAKE_FRAGMENT" or not hd:
            log(f"<== {name}")
            continue
        try:
            type_, index, count, data = parse_handshake_packet(bytes(hd))
        except Exception as e:
            raise RuntimeError(f"handshake fragment parse failed: {e}") from e
        status, message = reassembler.push(type_, index, count, data)
        if status == "error":
            raise RuntimeError("handshake fragment rejected")
        if status == "complete":
            if type_ != expected_type:
                raise RuntimeError(f"expected type {expected_type}, got {type_}")
            return message or b""
    raise TimeoutError(f"handshake message type {expected_type} timeout")


def read_device_caps() -> int:
    try:
        return int(DEVICE_CAPS.read_text().strip() or "0")
    except Exception:
        return 0


def save_device_caps(caps: int) -> None:
    try:
        DEVICE_CAPS.write_text(f"{caps}\n")
    except Exception as e:
        log(f"(device caps not saved: {e})")


async def wait_for_kem_pub(client, notifications: asyncio.Queue, k0: bytes,
                           timeout: float = 5.0) -> tuple[bytes, int]:
    """等待并重组板子的 KEM_PUB;返回 (公钥, 分片载荷大小)。"""
    reassembler = HandshakeReassembler()
    deadline = time.time() + timeout
    first_frag = 0
    while time.time() < deadline:
        try:
            name, _cd, _fw, _caps, hd, _frag = await asyncio.wait_for(
                notifications.get(), timeout=max(0.05, deadline - time.time()))
        except asyncio.TimeoutError:
            break
        if name != "HANDSHAKE_FRAGMENT" or not hd:
            log(f"<== {name}")
            continue
        try:
            plaintext = decrypt_handshake_blob(k0, hd)
            type_, index, count, data = parse_handshake_packet(plaintext)
        except Exception as e:
            log(f"!! KEM_PUB 分片解密/解析失败: {e}")
            continue
        if first_frag == 0 and len(data) > 0:
            first_frag = len(data)
        status, message = reassembler.push(type_, index, count, data)
        if status == "error":
            raise RuntimeError("KEM_PUB fragment rejected")
        if status == "complete":
            if type_ != HANDSHAKE_TYPE_KEM_PUB or len(message or b"") != V2_KEM_PUB_BYTES:
                raise RuntimeError(f"unexpected handshake message type={type_} len={len(message or b'')}")
            log(f"<== KEM_PUB {len(message)}B (frag={first_frag}B)")
            return message, max(1, first_frag)
    raise TimeoutError("KEM_PUB timeout")


async def send_kem_ct(client, k0: bytes, kem_ct: bytes, max_fragment: int) -> None:
    fragments = fragment_handshake(HANDSHAKE_TYPE_KEM_CT, kem_ct, max_fragment)
    log(f"==> KEM_CT {len(kem_ct)}B / {len(fragments)} 片 / 每片 ≤{max_fragment}B")
    for i, fragment in enumerate(fragments):
        iv = os.urandom(12)
        ct_tag = AESGCM(k0).encrypt(iv, fragment, None)
        pkt = build_encrypted_packet(iv, ct_tag[:-16], ct_tag[-16:],
                                     packet_id=2, packet_number=i + 1,
                                     total_packets=len(fragments))
        await client.write_gatt_char(TX_CHAR, pkt, response=False)
        await asyncio.sleep(0.02)


async def send_handshake_fault(client, suite: int, k0: bytes | None = None) -> None:
    """验证被拒绝的分片会丢弃整条消息(PROTOCOL.md「不能续传」)。

    发送 合法的 frag0 → 431B 的 frag1(超过单包 430 上限,固件在 nanopb
    层就拒绝)→ 合法的 frag1。正确实现会先清空半包,然后第三包报 error;
    之后真正的握手仍能从 frag0 开始。若固件保留半包,第三包会拼完一条
    200B 的假消息并让消费方失败,后续握手无法继续。
    """
    type_ = HANDSHAKE_TYPE_CLIENT_IDENTITY if suite == V3_SUITE else HANDSHAKE_TYPE_KEM_CT
    first = build_handshake_packet(type_, 0, 2, b"A" * 100)
    too_big = build_handshake_packet(
        type_, 1, 2, b"B" * (HANDSHAKE_MAX_FRAGMENT_BYTES + 1))
    second = build_handshake_packet(type_, 1, 2, b"C" * 100)

    for description, fragment in (
            ("frag0", first), ("431B frag1", too_big), ("valid frag1", second)):
        if suite == V3_SUITE:
            pkt = build_encrypted_packet(b"\x00" * 12, fragment, b"\x00" * 16,
                                         packet_id=2, crypto_suite=V3_SUITE)
        else:
            if k0 is None:
                raise ValueError("v2 fault injection needs K0")
            iv = os.urandom(12)
            ct_tag = AESGCM(k0).encrypt(iv, fragment, None)
            pkt = build_encrypted_packet(iv, ct_tag[:-16], ct_tag[-16:], packet_id=2)
        await client.write_gatt_char(TX_CHAR, pkt, response=False)
        log(f"==> 握手拒绝路径测试: {description} ({len(fragment)}B)")
        await asyncio.sleep(0.05)


async def send_zero_key_packets(client) -> None:
    """未认证连接上发一条全 0 密钥的 DATA_PACKET,验证数据门禁(PH-01)。

    这是「开机窗口」那条判据的可执行形式:不配对、不发 AUTH,直接用固件
    在会话建立前持有的全 0 aesKey 封装一个键盘包。正确行为是固件在解密之前
    就丢弃(`DATA dropped: no session key on this connection`),既不解密也
    不产生 HID 动作——所以这里判据是"没有任何响应",HID 由人工确认。

    旧固件会用全 0 密钥成功解出明文并真的打字,这是 P0 漏洞本身。
    """
    inner = keyboard_inner("GATE-ZERO-KEY")
    iv = os.urandom(12)
    ct_tag = AESGCM(b"\x00" * 32).encrypt(iv, inner, None)
    pkt = build_encrypted_packet(iv, ct_tag[:-16], ct_tag[-16:])
    await client.write_gatt_char(TX_CHAR, pkt, response=False)
    log("==> 已发全 0 密钥 DATA_PACKET(未认证连接);固件应打 "
        "'DATA dropped: no session key on this connection',且目标机不该出现 "
        "'GATE-ZERO-KEY'")


async def send_gate_faults(client, aes_key: bytes, suite: int) -> None:
    """发送固件必须拒绝的数据包,验证 PROTOCOL.md「数据门禁」的两条规则。

    期望都不产生 HID 动作,判据在固件 UART 日志:
      1. num_frames=1000、frames 1 条        -> `MOUSE rejected`
      2. num_frames=21、frames 20 条         -> `MOUSE rejected`
      3. v2/suite 2 会话里发 cryptoSuite=0   -> `downgrade attempt`

    "没有会话密钥"那条门禁在已认证的连接上无法模拟:用 --all-zero-key
    在发 AUTH 之前单独跑,主机侧矩阵仍由 tools/test_packet_gate.sh 覆盖。
    """
    cases = [
        (mouse_gate_inner(1000, 1), "num_frames=1000 frames=1", suite),
        (mouse_gate_inner(21, 20), "num_frames=21 frames=20", suite),
    ]
    if suite == 0:
        log("(v1 会话跳过套件降级包:suite 0 在 v1 里是合法的,发了会真打字)")
    else:
        cases.append((keyboard_inner("GATE-LEAK"), "cryptoSuite=0 键盘包", 0))
    for inner, description, packet_suite in cases:
        iv = os.urandom(12)
        ct_tag = AESGCM(aes_key).encrypt(iv, inner, None)
        pkt = build_encrypted_packet(iv, ct_tag[:-16], ct_tag[-16:],
                                     crypto_suite=packet_suite)
        await client.write_gatt_char(TX_CHAR, pkt, response=False)
        log(f"==> 门禁测试: {description} (suite={packet_suite})")
        await asyncio.sleep(0.05)
    log("==> 门禁测试发送完毕;固件日志应出现 'MOUSE rejected'"
        + (" 与 'downgrade attempt'" if suite != 0 else "")
        + ", 且无 HID 输出")


async def wait_for_pong(notifications: asyncio.Queue, nonce: bytes,
                        timeout: float = 3.0) -> tuple[bool, str, int]:
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            name, cd, fw, caps, _hd, _frag = await asyncio.wait_for(
                notifications.get(), timeout=max(0.1, deadline - time.time()))
        except asyncio.TimeoutError:
            break
        if name == "PONG":
            return cd == nonce, fw, caps
        log(f"<== {name}")
    return False, "", 0


def handshake_vector_selftest() -> int:
    """回放 shared/handshake_vectors.txt。

    固件主机测试、网页单测和本探针读同一份文件,任何一侧单独改边界都会失败。
    文件格式见该文件头部。
    """
    path = Path(__file__).resolve().parent.parent / "shared" / "handshake_vectors.txt"
    failures = 0

    def fail(line_no: int, message: str) -> None:
        nonlocal failures
        failures += 1
        log(f"FAIL: {path.name}:{line_no}: {message}")

    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError as e:
        log(f"FAIL: 无法读取 {path}: {e}")
        return 1

    def fragment_bytes(frag_index: int, length: int) -> bytes:
        return bytes((frag_index * 53 + i * 31 + 7) & 0xFF for i in range(length))

    reassembler = HandshakeReassembler()
    expected = bytearray()
    for line_no, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        op = parts[0]

        if op == "feed":
            if len(parts) != 7:
                fail(line_no, "malformed feed line")
                continue
            try:
                type_ = int(parts[1])
                frag_index = int(parts[2])
                frag_count = int(parts[3])
                data_len = int(parts[4])
                now_ms = int(parts[5])
            except ValueError:
                fail(line_no, "malformed feed fields")
                continue
            want = parts[6]
            if not 0 <= type_ <= 0xFF or data_len < 0:
                fail(line_no, "feed field out of range")
                continue

            data = fragment_bytes(frag_index, data_len)
            if frag_index == 0:
                expected.clear()
            # fragIndex 0 重启缓冲，基线为 0。
            before = 0 if frag_index == 0 else reassembler.buffered_bytes
            status, message = reassembler.push(
                type_, frag_index, frag_count, data, now_ms=now_ms)
            # 重复片已收进缓冲：重复追加会让偏移检查错位。
            if status == "complete" or (
                    status == "need-more"
                    and reassembler.buffered_bytes == before + len(data)):
                expected.extend(data)

            if want == "need-more":
                if status != "need-more":
                    fail(line_no, f"expected need-more, got {status}")
                elif not reassembler.active:
                    fail(line_no, "need-more left the reassembler inactive")
                elif reassembler.buffered_bytes != len(expected):
                    fail(line_no, "need-more state does not hold the accepted bytes")
            elif want == "error":
                if status != "error":
                    fail(line_no, f"expected error, got {status}")
                elif reassembler.active or reassembler._buffer:
                    fail(line_no, "error did not release the partial message")
                expected.clear()
            elif want.startswith("complete:"):
                try:
                    want_bytes = int(want[len("complete:"):])
                except ValueError:
                    fail(line_no, f"malformed expectation {want}")
                    continue
                if status != "complete":
                    fail(line_no, f"expected complete, got {status}")
                elif (message is None or len(message) != want_bytes
                      or len(expected) != want_bytes or bytes(expected) != message):
                    fail(line_no, "completed message differs from the accepted fragments")
                expected.clear()
            else:
                fail(line_no, f"unknown expectation {want}")
            continue

        if op == "poll":
            if len(parts) != 3:
                fail(line_no, "malformed poll line")
                continue
            try:
                now_ms = int(parts[1])
                want = int(parts[2])
            except ValueError:
                fail(line_no, "malformed poll fields")
                continue
            if want not in (0, 1):
                fail(line_no, "malformed poll expectation")
                continue
            released = reassembler.poll(now_ms)
            if released != bool(want):
                fail(line_no, "poll released, expected retained" if released
                     else "poll retained, expected released")
            if released:
                expected.clear()
            continue

        fail(line_no, f"unknown operation {op}")

    if failures == 0:
        log(f"handshake vectors: {path.name} PASS")
    return failures


def transport_selftest() -> int:
    """不连板子的分片/重组自检;规则与固件、网页端一致。"""
    failures = 0

    def check(cond: bool, msg: str) -> None:
        nonlocal failures
        if not cond:
            failures += 1
            log(f"FAIL: {msg}")

    # 跨实现一致性向量(固件 C++ / 网页 TS / 本探针共用)。
    failures += handshake_vector_selftest()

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

    # --test-data-gate 的鼠标包必须用 varint wiretype:写错都会被 nanopb 在
    # 解码阶段拒包,门禁就测不到 num_frames 的边界。测的是出货路径用的那个
    # 构造函数本身,而不是再抄一份编码逻辑。
    gate = mouse_gate_inner(1000, 1)
    check(gate[:2] == b"\x08\x02", "gate packet carries EncryptedData.packetType=MOUSE")
    check(gate[4:7] == b"\x08\xe8\x07",
          "MousePacket.num_frames is a varint field (wiretype 0)")
    check(gate[7] == 0x12, "MousePacket.frames is length-delimited (wiretype 2)")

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

    # v2 transcript / HKDF 向量:与固件、TypeScript 单测使用同一组输入。
    auth_pub = bytes([0x04]) + bytes(range(64))
    v2_salt = bytes(range(32))
    kem_pub = bytes((i * 7 + 1) & 0xFF for i in range(V2_KEM_PUB_BYTES))
    kem_ct = bytes((i * 11 + 3) & 0xFF for i in range(V2_KEM_CT_BYTES))
    ss_static = bytes(range(32))
    ss_kem = bytes(range(32, 64))
    th = transcript_sha256(auth_pub, v2_salt, kem_pub, kem_ct)
    check(th.hex() == "9bc7798a59f787e5aad1b45ca16d201290a616df765e5a759c42dde7b042cad7",
          f"v2 transcript vector ({th.hex()})")
    k0 = derive_hkdf(ss_static, v2_salt, V2_KEX_INFO)
    check(k0.hex() == "24535f557d563269c1c7568d4d9112d21987d0329a2cb3b85b467db91e82a6e1",
          "v2 K0 vector")
    k_sess = derive_hkdf(ss_static + ss_kem, v2_salt + th, V2_AEAD_INFO)
    check(k_sess.hex() == "cd29a1f6cf472d7915dc719821972f5e8725e633361957d044b24e05dfe0a79c",
          "v2 K_sess vector")

    # suite 2 向量:与固件 v3_transcript.cpp、网页 v3.test.ts 相同。
    pk_t = bytes(i & 0xFF for i in range(V3_DSA_PK_BYTES))
    pk_b = bytes((i + 0x80) & 0xFF for i in range(V3_DSA_PK_BYTES))
    pkg_t = build_identity_package(pk_t)
    pkg_b = build_identity_package(pk_b)
    v3_salt = bytes(range(32))
    v3_kem_pub = bytes((i * 7) & 0xFF for i in range(V3_KEM_PK_BYTES))
    v3_kem_ct = bytes((i * 11) & 0xFF for i in range(V3_KEM_CT_BYTES))
    check(identity_label(pkg_t) == "4457d7c81a223ec19b3ccf77ec9fff27", "v3 client label vector")
    check(identity_commitment(pkg_t) == "RFfXyBoiPsGbPM937J//J+wVYbGleE7GVQKndk2Cq4I=",
          "v3 client commitment vector")
    check(hashlib.sha256(v3_board_sig_data(v3_salt, pkg_t, pkg_b, v3_kem_pub)).hexdigest()
          == "68a0dd778f5f2f4bf10c7f162d5961bf9872a45cd1dda20a023f948695e25bc9",
          "v3 board signature payload vector")
    check(hashlib.sha256(v3_client_sig_data(v3_salt, pkg_t, pkg_b, v3_kem_pub, v3_kem_ct)).hexdigest()
          == "062ee48e09057faad01148ee7cec701f1daf9b496826e223f35187965b33322c",
          "v3 client signature payload vector")
    check(hashlib.sha256(v3_transcript(v3_salt, pkg_t, pkg_b, v3_kem_pub, v3_kem_ct)).hexdigest()
          == "76abe19943b4c86b812c58d271f597183ce09e99cdf1b699401c78aecf864868",
          "v3 transcript vector")

    # CHALLENGE 下发字段的解析/夹取与回退。
    check(choose_v3_fragment_bytes(0, 0) == (104, "fallback"),
          "v3 fragment falls back to 104 B without announcement or MTU")
    check(choose_v3_fragment_bytes(420, 0) == (420, "announced"),
          "v3 fragment prefers announced 420 B")
    check(choose_v3_fragment_bytes(104, 517) == (104, "announced"),
          "v3 fragment keeps announced 104 B")
    check(choose_v3_fragment_bytes(450, 517) == (430, "announced"),
          "v3 fragment clamps announced 450 B to 430 B")
    check(choose_v3_fragment_bytes(0, 517) == (420, "mtu"),
          "v3 fragment uses MTU when announcement is 0")
    check(choose_v3_fragment_bytes(0, 256) == (160, "mtu"),
          "v3 fragment uses MTU 256 -> 160 B when announcement is 0")
    client_sig_frags = fragment_handshake_plain(
        HANDSHAKE_TYPE_CLIENT_SIG, os.urandom(V3_DSA_SIG_BYTES), 420)
    check(len(client_sig_frags) == 8,
          "420 B fragments put CLIENT_SIG (3309 B) in 8 fragments")

    # ML-DSA-65 自签自验。
    dsa_seed = bytes(range(32))
    dsa_priv = mldsa.MLDSA65PrivateKey.from_seed_bytes(dsa_seed)
    dsa_sig = dsa_priv.sign(b"toothpaste-v3 selftest")
    dsa_priv.public_key().verify(dsa_sig, b"toothpaste-v3 selftest")
    check(len(dsa_sig) == V3_DSA_SIG_BYTES, "ML-DSA-65 signature length")

    if failures:
        log(f"=== FAIL: {failures} 项握手传输自检失败 ===")
        return 1
    log("=== PASS: 握手分片/重组/超时/越界与 v2/v3 向量自检通过 ===")
    return 0


def keyboard_inner(message: str) -> bytes:
    kb = _ld(1, message.encode()) + _vi(2, len(message))
    return _vi(1, 0) + _ld(2, kb)     # packetType=KEYBOARD_STRING + oneof field 2

def mouse_gate_inner(num_frames: int, frames: int) -> bytes:
    """门禁用鼠标包:EncryptedData{packetType=MOUSE(2), mousePacket=field 4}。

    num_frames 是 uint32(field 1,wiretype 0),frames 是 repeated Frame
    (field 2,wiretype 2)。wiretype 写错会被 nanopb 在解码阶段整包拒绝,
    固件根本走不到 num_frames 的门禁,所以两条路径共用这一个构造函数。
    """
    mp = _vi(1, num_frames)
    for _ in range(frames):
        mp += _ld(2, _vi(1, 0) + _vi(2, 0))   # Frame{x=1, y=2}
    return _vi(1, 2) + _ld(4, mp)             # packetType=MOUSE + oneof field 4

def consumer_inner(code: int) -> bytes:
    cc = _ld(1, _varint(code)) + _vi(2, 1)
    return _vi(1, 4) + _ld(6, cc)     # packetType=CONSUMER_CONTROL + oneof field 6

def verify_inner(nonce: bytes, transcript_hash: bytes = b"") -> bytes:
    """VERIFY 包:VerifyPacket{nonce, transcriptHash?};固件解密成功回 PONG。"""
    vp = _ld(1, nonce)
    if transcript_hash:
        vp += _ld(2, transcript_hash)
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
    13: "HANDSHAKE_MTU_TOO_SMALL", 14: "FILE_FORMATTED",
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
    """返回 (公钥, 来源说明)。优先级:--pubkey > 已存 device_pubkey.txt > --pubkey-file。

    --re-pair 时跳过已存公钥:板子进入配对模式会重新生成密钥对,旧值必然失效。
    """
    if args.pubkey:
        return args.pubkey.strip(), "--pubkey 参数"
    if DEVICE_PUBKEY.exists() and not getattr(args, "re_pair", False):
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

    identity_reused = IDENTITY_FILE.exists() and not args.re_pair
    if args.re_pair:
        # 新配对换新身份并遗忘旧的设备身份、公钥与能力钉扎。
        for stale in (IDENTITY_FILE, DEVICE_PUBKEY, DEVICE_CAPS,
                      IDENTITY_V3, BOARD_IDENTITY):
            try:
                stale.unlink()
            except FileNotFoundError:
                pass
        log("--re-pair:已清除旧身份/设备身份/能力钉扎,请长按 BOOT 10 秒进入配对模式")

    # suite 2 identity (ML-DSA-65). Loaded once and reused across attempts.
    v3_identity = load_v3_identity()
    if v3_identity and not args.v1:
        log(f"复用 suite-2 身份: {IDENTITY_V3}(label={v3_identity[3]})")

    # 旧 ECDH 身份(只在旧固件路径使用)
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

    dev_pub_b64, src = read_pubkey_sources(args)
    if dev_pub_b64:
        log(f"配对码/设备公钥(来自 {src}): {dev_pub_b64}")
    elif args.pubkey_file:
        log(f"无已存配对码,将监听 {args.pubkey_file}(请保持 cat 终端聚焦并长按 BOOT 10 秒)")
    elif v3_identity and not args.v1:
        log("已存 suite-2 身份,无需配对码")
    else:
        log("!! 没有任何公钥/配对码来源:首次使用请加 --pubkey-file 并按脚本头部说明配对")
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
                        int(f.get(5, [0])[0]),
                        bytes(f.get(6, [b""])[0]),
                        int(f.get(7, [0])[0])))
                except Exception:
                    notifications.put_nowait(("PARSE_ERR", b"", "", 0, b"", 0))

            async with BleakClient(dev.address) as client:
                await client.start_notify(RESP_CHAR, on_notify)
                mtu = await negotiated_mtu(client)
                log(f"已连接并订阅通知(ATT MTU={mtu})")

                # PH-01 开机窗口:必须在发 AUTH 之前跑,否则会话里已经有密钥。
                if args.all_zero_key:
                    await send_zero_key_packets(client)
                    await asyncio.sleep(2)
                    log("=== 完成:请检查固件 UART 日志有 "
                        "'DATA dropped: no session key on this connection',"
                        "且目标机没有出现 GATE-ZERO-KEY ===")
                    return 0

                # ---- suite 2 探测:先读只读身份分片 ----
                board_package = await read_board_identity(client)
                use_v3 = board_package is not None and not args.v1 and not args.v2
                if board_package is not None and args.v1:
                    log("--v1:忽略 suite-2 身份,强制旧握手")
                elif board_package is not None and args.v2:
                    log("--v2:忽略 suite-2 身份,强制混合握手")

                if use_v3:
                    if v3_identity is not None:
                        try:
                            stored = BOARD_IDENTITY.read_bytes()
                        except FileNotFoundError:
                            stored = None
                        if stored is not None and stored != board_package:
                            log("!! 板子身份包与已存的不一致(重刷/清 NVS?)"
                                "请用 --re-pair 重新配对")
                            return 7
                        if stored is None:
                            BOARD_IDENTITY.write_bytes(board_package)
                        seed, v3_priv, client_package, v3_label = v3_identity
                        log(f"suite-2 重连:身份 label={v3_label}")
                    else:
                        if not dev_pub_b64 and args.pubkey_file:
                            log(f"等待配对码写入 {args.pubkey_file} ...")
                            dev_pub_b64 = await asyncio.to_thread(
                                watch_pubkey_file, Path(args.pubkey_file))
                        if not dev_pub_b64:
                            log("!! suite-2 首次配对需要 --pubkey/--pubkey-file 提供的 44 字符配对码")
                            return 5
                        expected = identity_commitment(board_package)
                        candidate = dev_pub_b64.strip()
                        if candidate not in (expected, invert_case(expected)):
                            log(f"!! 配对码不匹配(设备身份承诺值 {expected});"
                                "请确认长按输出的是最新配对码")
                            return 7
                        seed = os.urandom(32)
                        v3_priv = mldsa.MLDSA65PrivateKey.from_seed_bytes(seed)
                        client_package = build_identity_package(
                            v3_priv.public_key().public_bytes_raw())
                        v3_label = identity_label(client_package)
                        save_v3_identity(seed, client_package)
                        BOARD_IDENTITY.write_bytes(board_package)
                        v3_identity = (seed, v3_priv, client_package, v3_label)
                        log(f"suite-2 配对码校验通过,新身份 label={v3_label}")
                        log(f"设备身份包已保存到 {BOARD_IDENTITY}")
                    auth_pkt = build_auth_packet(v3_label.encode(), V3_SUITE,
                                                 PROBE_SESSION_ID)
                else:
                    # AUTH 的 cryptoSuite 是握手意图:默认请求 v2,旧固件忽略后回 v1。
                    auth_pkt = build_auth_packet(base64.b64encode(my_pub65),
                                                 0 if args.v1 else V2_SUITE,
                                                 PROBE_SESSION_ID)

                # 限速握手循环:每 5 秒最多写一个 AUTH(严禁提速,见脚本头部说明)
                salt = None
                challenge_fragment_bytes = 0
                peer_unknown = 0
                last_caps = 0
                last_fw = ""
                label_migration_warned = False
                while time.time() < overall_deadline:
                    await client.write_gatt_char(TX_CHAR, auth_pkt, response=False)
                    cycle_end = time.time() + 5
                    while time.time() < cycle_end:
                        try:
                            name, cd, fw, caps, _hd, _frag = await asyncio.wait_for(
                                notifications.get(), timeout=max(0.1, cycle_end - time.time()))
                        except asyncio.TimeoutError:
                            break
                        if fw:
                            last_fw = fw
                        if caps:
                            last_caps = caps
                        if name == "CHALLENGE" and len(cd) >= 32:
                            salt = cd[:32]
                            challenge_fragment_bytes = _frag
                            caps_desc = "v1(无 caps)"
                            if caps:
                                caps_desc = f"caps=0x{caps:08x}"
                                if caps & CAPS_HANDSHAKE_FRAGMENT:
                                    caps_desc += " [handshake-fragment]"
                                if caps & CAPS_HANDSHAKE_V2:
                                    caps_desc += " [handshake-v2]"
                                if caps & CAPS_PAIRING_LABEL_SHA256:
                                    caps_desc += " [pairing-label-sha256]"
                                if caps & CAPS_PQC_IDENTITY:
                                    caps_desc += " [pqc-identity]"
                                if caps & caps_suite_bit(V3_SUITE):
                                    caps_desc += " [suite-2]"
                            log(f"<== CHALLENGE! salt={salt.hex()} (fw={fw}, {caps_desc}, "
                                f"fragBytes={challenge_fragment_bytes})")
                            break
                        if name == "PEER_UNKNOWN":
                            peer_unknown += 1
                            if (identity_reused
                                    and ((caps or last_caps) & CAPS_PAIRING_LABEL_SHA256)
                                    and not label_migration_warned):
                                label_migration_warned = True
                                log("!! 固件使用 SHA-256 配对标签(fw="
                                    f"{fw or last_fw or '?'}),旧身份登记已失效。"
                                    "请用 --re-pair 和 --pubkey-file 重新配对")
                            if (v3_identity is not None and not args.re_pair
                                    and ((caps or last_caps) & CAPS_PQC_IDENTITY)
                                    and not label_migration_warned):
                                label_migration_warned = True
                                log("!! 设备不再认这个 suite-2 身份(清过 NVS/重刷?)。"
                                    "请用 --re-pair 重新配对")
                            if peer_unknown % 10 == 1:
                                log(f"<== PEER_UNKNOWN × {peer_unknown}(等待配对模式:长按 BOOT 10 秒)")
                        elif name == "HANDSHAKE_MTU_TOO_SMALL":
                            # 链路装不下这条握手:固件不再静默,直接回报实际 MTU。
                            board_mtu = (_hd[0] | (_hd[1] << 8)) if len(_hd) >= 2 else 0
                            max_frags = _hd[2] if len(_hd) >= 3 else 0
                            if args.expect_mtu_too_small:
                                log(f"=== PASS: 固件回报链路装不下握手 "
                                    f"(MTU {board_mtu}, max {max_frags} 片) ===")
                                return 0
                            log(f"!! 固件回报链路装不下握手 (MTU {board_mtu}, max {max_frags} 片);"
                                "低 MTU 链路用 --expect-mtu-too-small 作为判据")
                            return 6
                        else:
                            log(f"<== {name}")
                    if salt:
                        break
                if not salt:
                    if last_caps & CAPS_PAIRING_LABEL_SHA256:
                        log("!! 设备已切换到 SHA-256 配对标签(fw="
                            f"{last_fw or '?'}),旧身份需要重新配对:"
                            f"python3 {sys.argv[0]} --re-pair --pubkey-file <文件>")
                    log("!! 未等到 CHALLENGE(身份可能已失效——板子重刷过?删掉 "
                        f"{CONFIG_DIR} 后重新配对)")
                    return 4

                if use_v3:
                    challenge_caps = caps
                    if not (challenge_caps & CAPS_PQC_IDENTITY
                            and challenge_caps & caps_suite_bit(V3_SUITE)):
                        log(f"!! 设备暴露了身份分片但 caps=0x{challenge_caps:08x} "
                            "未声明 suite 2;拒绝降级")
                        return 6
                    v3_started = time.time()
                    max_frag, frag_source = choose_v3_fragment_bytes(
                        challenge_fragment_bytes, mtu)
                    log(f"suite-2 客户端分片={max_frag}B "
                        f"(source={frag_source}, MTU={mtu or 'unknown'}, "
                        f"announced={challenge_fragment_bytes})")
                    if max_frag < V3_MIN_FRAGMENT_BYTES:
                        log(f"!! MTU={mtu} 太小,无法发送 suite-2 分片"
                            f" (需要至少 {V3_MIN_FRAGMENT_BYTES}B)")
                        return 6

                    if args.handshake_fault:
                        await send_handshake_fault(client, V3_SUITE)

                    await send_plain_handshake(client, HANDSHAKE_TYPE_CLIENT_IDENTITY,
                                               client_package, max_frag)
                    kem_pub = await collect_board_message(
                        notifications, HANDSHAKE_TYPE_KEM_PUB, 10.0)
                    board_sig = await collect_board_message(
                        notifications, HANDSHAKE_TYPE_BOARD_SIG, 10.0)
                    if len(kem_pub) != V3_KEM_PK_BYTES or len(board_sig) != V3_DSA_SIG_BYTES:
                        log(f"!! suite-2 消息长度异常:kem_pub={len(kem_pub)} sig={len(board_sig)}")
                        return 6

                    board_pk = parse_identity_package(board_package)
                    sig_data = v3_board_sig_data(salt, client_package, board_package, kem_pub)
                    try:
                        mldsa.MLDSA65PublicKey.from_public_bytes(board_pk).verify(
                            board_sig, sig_data)
                    except Exception:
                        log("!! BOARD_SIG 验证失败:身份或 KEM_PUB 被替换")
                        return 6
                    log(f"<== KEM_PUB {len(kem_pub)}B + BOARD_SIG 验证通过")

                    try:
                        kem_public = mlkem.MLKEM1024PublicKey.from_public_bytes(kem_pub)
                        ss_kem, kem_ct = kem_public.encapsulate()
                    except Exception as e:
                        log(f"!! ML-KEM-1024 封装失败: {e}")
                        return 6
                    transcript_hash = hashlib.sha256(
                        v3_transcript(salt, client_package, board_package,
                                      kem_pub, kem_ct)).digest()
                    k_sess = derive_hkdf(ss_kem, salt + transcript_hash, V3_AEAD_INFO)
                    client_sig = v3_priv.sign(
                        v3_client_sig_data(salt, client_package, board_package,
                                           kem_pub, kem_ct))
                    await send_plain_handshake(client, HANDSHAKE_TYPE_KEM_CT,
                                               kem_ct, max_frag)
                    await send_plain_handshake(client, HANDSHAKE_TYPE_CLIENT_SIG,
                                               client_sig, max_frag)
                    aes_key = k_sess
                    suite = V3_SUITE
                    mode = "v3"
                    log(f"suite-2 会话密钥派生完成 ({(time.time() - v3_started) * 1000:.1f} ms)")
                else:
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

                    # ---- 选择 v1 / v2 ----
                    challenge_caps = caps
                    stored_caps = read_device_caps() if not args.v1 else 0
                    v2_ready = bool(challenge_caps & CAPS_HANDSHAKE_V2) and bool(
                        challenge_caps & caps_suite_bit(V2_SUITE))
                    pqc_pinned = bool(stored_caps & CAPS_PQC_IDENTITY) and bool(
                        stored_caps & caps_suite_bit(V3_SUITE))
                    if args.v1:
                        mode = "v1"
                        log("--v1:强制走 v1 握手")
                    elif pqc_pinned:
                        log(f"!! 降级检测:此前该设备声明过 suite 2"
                            f"(caps=0x{stored_caps:08x}),本次 caps=0x{challenge_caps:08x};"
                            "拒绝连接")
                        return 6
                    elif v2_ready:
                        mode = "v2"
                    elif args.v2:
                        log(f"!! --v2 要求混合握手,但固件 caps=0x{challenge_caps:08x} 未声明 v2")
                        return 6
                    elif stored_caps & CAPS_HANDSHAKE_V2:
                        log(f"!! 降级检测:此前该设备声明过 v2(caps=0x{stored_caps:08x}),"
                            f"本次 caps=0x{challenge_caps:08x};拒绝连接")
                        return 6
                    else:
                        mode = "v1"
                        log("v2 不可用,按 v1 继续(首次接触的旧固件)")

                    suite = 1 if mode == "v2" else 0
                    if mode == "v2":
                        v2_started = time.time()
                        k0 = derive_hkdf(shared, salt, V2_KEX_INFO)
                        log("K0 派生完成")
                        kem_pub, frag_size = await wait_for_kem_pub(client, notifications, k0)
                        if args.handshake_fault:
                            await send_handshake_fault(client, V2_SUITE, k0)
                        try:
                            public_key = mlkem.MLKEM768PublicKey.from_public_bytes(kem_pub)
                            ss_kem, kem_ct = public_key.encapsulate()  # (shared_secret, ciphertext)
                        except Exception as e:
                            log(f"!! ML-KEM 封装失败: {e}")
                            return 6
                        transcript_hash = transcript_sha256(my_pub65, salt, kem_pub, kem_ct)
                        k_sess = derive_hkdf(shared + ss_kem, salt + transcript_hash, V2_AEAD_INFO)
                        await send_kem_ct(client, k0, kem_ct, frag_size)
                        aes_key = k_sess
                        log(f"v2 会话密钥派生完成 ({(time.time() - v2_started) * 1000:.1f} ms)")
                    else:
                        aes_key = HKDF(algorithm=hashes.SHA256(), length=32,
                                       salt=salt, info=HKDF_INFO).derive(shared)
                        log("v1 会话密钥派生完成")

                async def send_inner(inner: bytes, desc: str):
                    iv = os.urandom(12)
                    ct_tag = AESGCM(aes_key).encrypt(iv, inner, None)
                    pkt = build_encrypted_packet(iv, ct_tag[:-16], ct_tag[-16:],
                                                 crypto_suite=suite)
                    await client.write_gatt_char(TX_CHAR, pkt, response=False)
                    log(f"==> 已发送加密{desc} ({len(pkt)}B)")

                # 握手分片传输测试(batch 1 / 0.12 固件专用):发一条随机内容的
                # 假消息,固件应重组后丢弃。判据在固件 UART 日志里。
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
                        "'HANDSHAKE complete ...'")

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

                async def test_unsupported_suite() -> bool:
                    # 0/1/2 都已定义;发 suite 3,固件必须回 UNSUPPORTED_SUITE。
                    iv = os.urandom(12)
                    ct_tag = AESGCM(aes_key).encrypt(iv, verify_inner(os.urandom(16)), None)
                    pkt = build_encrypted_packet(
                        iv, ct_tag[:-16], ct_tag[-16:], crypto_suite=3)
                    await client.write_gatt_char(TX_CHAR, pkt, response=False)
                    log("==> 已发送 cryptoSuite=3 数据包,等待 UNSUPPORTED_SUITE")
                    deadline = time.time() + 2
                    while time.time() < deadline:
                        try:
                            name, _cd, _fw, _caps, _hd, _frag = await asyncio.wait_for(
                                notifications.get(),
                                timeout=max(0.1, deadline - time.time()))
                        except asyncio.TimeoutError:
                            break
                        if name == "UNSUPPORTED_SUITE":
                            log("=== PASS: 固件明确拒绝未知 cryptoSuite ===")
                            return True
                        log(f"<== {name}")
                    log("!! 未收到 UNSUPPORTED_SUITE,未知 suite 没有被明确拒绝")
                    return False

                # v2/v3 的 VERIFY 是握手的一部分;v1 只在 --verify-only 下做。
                if mode in ("v2", "v3"):
                    nonce = os.urandom(16)
                    verify_started = time.time()
                    await send_inner(verify_inner(nonce, transcript_hash),
                                     f"{mode} VERIFY(transcript)")
                    ok, pong_fw, pong_caps = await wait_for_pong(notifications, nonce)
                    if not ok:
                        log(f"!! {mode} VERIFY/PONG 失败:nonce 不一致或超时——两侧 K_sess 不一致")
                        return 6
                    save_device_caps(pong_caps or challenge_caps)
                    caps_desc = f"caps=0x{pong_caps:08x}" if pong_caps else "caps=0"
                    log(f"=== PASS: {mode} VERIFY/PONG 一致, fw={pong_fw}, {caps_desc}, "
                        f"VERIFY 往返 {(time.time() - verify_started) * 1000:.1f} ms ===")
                elif args.verify_only:
                    nonce = os.urandom(16)
                    await send_inner(verify_inner(nonce), "VERIFY")
                    ok, pong_fw, pong_caps = await wait_for_pong(notifications, nonce)
                    if not ok:
                        log("!! VERIFY/PONG 失败:超时或 nonce 不一致——两侧密钥不匹配,"
                            f"删除 {DEVICE_PUBKEY} 后重新配对")
                        return 6
                    caps_desc = (f"caps=0x{pong_caps:08x}" if pong_caps
                                 else "caps=0(v1 固件)")
                    log(f"=== PASS: VERIFY/PONG 一致, fw={pong_fw}, {caps_desc} ===")
                    if not (pong_caps & CAPS_HANDSHAKE_FRAGMENT):
                        log("!! 固件未声明 HANDSHAKE_FRAGMENT 能力,0.12.0+ 应置位")

                if args.verify_only:
                    if mode in ("v1", "v2"):
                        DEVICE_PUBKEY.write_text(dev_pub_b64 + "\n")
                    if args.handshake_dummy > 0:
                        if mode in ("v2", "v3"):
                            log(f"({mode} 模式跳过 batch-1 dummy 测试:重组器已用于握手)")
                        else:
                            await send_handshake_dummy()
                    if args.handshake_partial:
                        if mode in ("v2", "v3"):
                            log(f"({mode} 模式跳过 batch-1 半包测试)")
                        else:
                            await send_handshake_partial()
                    if args.test_unsupported_suite:
                        if not await test_unsupported_suite():
                            return 6
                    if args.test_data_gate:
                        await send_gate_faults(client, aes_key, suite)
                    return 0

                if args.no_keyboard:
                    log("(跳过键盘包,仅发音量包)")
                else:
                    await send_inner(keyboard_inner(args.text + "\n"), f"打字包 '{args.text}'")
                    await asyncio.sleep(1.5)
                if not args.no_volume:
                    try:
                        await send_inner(consumer_inner(0x00E9), "音量+ 包")
                    except Exception as e:
                        log(f"(音量包发送失败: {e})")
                await asyncio.sleep(2)

                if args.handshake_dummy > 0:
                    if mode in ("v2", "v3"):
                        log(f"({mode} 模式跳过 batch-1 dummy 测试)")
                    else:
                        await send_handshake_dummy()
                if args.handshake_partial:
                    if mode in ("v2", "v3"):
                        log(f"({mode} 模式跳过 batch-1 半包测试)")
                    else:
                        await send_handshake_partial()

                # 保存公钥供下次直接使用(仅旧握手;suite 2 已保存身份包)
                if mode in ("v1", "v2"):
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


async def run_cli(args) -> int:
    """Run one probe, or two back-to-back probes for --two-connections."""
    if not args.two_connections:
        return await run(args)

    for attempt in (1, 2):
        log(f"=== --two-connections {attempt}/2 ===")
        # Each attempt is a complete connect → VERIFY/PONG → disconnect cycle.
        rc = await run(args)
        if rc != 0:
            log(f"!! 第 {attempt} 次连接失败(exit {rc})")
            return rc
        if attempt == 1:
            log("=== 第一次连接完成,等待 3 秒让固件清理断连状态 ===")
            await asyncio.sleep(3)

    log("=== PASS: 两次独立连接都完成 VERIFY/PONG ===")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(
        description="ToothBridge 板侧自检探针(详见脚本头部文档)",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    ap.add_argument("--address", default=None,
                    help="板子蓝牙地址(不给则按服务 UUID/名称扫描)")
    ap.add_argument("--pubkey", default=None,
                    help="直接指定配对码/设备公钥(44 字符 base64)")
    ap.add_argument("--pubkey-file", default=None,
                    help="首次配对时监听的配对码/公钥文件(配合 `cat > 文件` 使用)")
    ap.add_argument("--text", default="TP-TEST-OK", help="测试打入的字符串")
    ap.add_argument("--no-volume", action="store_true", help="不发音量+包")
    ap.add_argument("--no-keyboard", action="store_true",
                    help="正常模式下跳过键盘包,只测音量包(避免向焦点窗口注入按键)")
    ap.add_argument("--timeout", type=int, default=300, help="总超时秒数")
    ap.add_argument("--handshake-dummy", type=int, default=0, metavar="BYTES",
                    help="连上后额外发一条该字节数的假握手消息(0=不发);"
                         "分片规则与固件一致,结果看固件 UART 日志")
    ap.add_argument("--selftest", action="store_true",
                    help="只跑本地握手分片/重组自检,不连接板子")
    ap.add_argument("--test-unsupported-suite", action="store_true",
                    help="发送 cryptoSuite=3 的数据包,验证固件回 UNSUPPORTED_SUITE")
    ap.add_argument("--expect-mtu-too-small", action="store_true",
                    help="要求固件在 AUTH 后回 HANDSHAKE_MTU_TOO_SMALL(13),用于验证"
                         "低 MTU 链路的提前拒绝;收到 13 即 PASS")
    ap.add_argument("--all-zero-key", action="store_true",
                    help="连上后不发 AUTH,直接发一条用全 0 密钥封装的键盘包,"
                         "验证固件在建立会话前丢弃数据包(PH-01 开机窗口);"
                         "判据在固件 UART 日志,且目标机不该出现 GATE-ZERO-KEY")
    ap.add_argument("--test-data-gate", action="store_true",
                    help="发送 num_frames>frames_count 的鼠标包与套件降级包,验证"
                         "固件拒绝且不产生 HID 动作;判据在固件 UART 日志")
    ap.add_argument("--handshake-partial", action="store_true",
                    help="只发一条握手消息的第 1 片,再保持连接 6.5s,"
                         "验证固件 5000ms 超时释放半包")
    ap.add_argument("--handshake-fault", action="store_true",
                    help="AUTH 后注入 合法frag0→431B frag1→合法frag1,验证固件"
                         "拒绝超大分片时丢弃整条消息,之后握手仍能完成")
    ap.add_argument("--verify-only", action="store_true",
                    help="连上后只做 VERIFY/PONG 验证,不敲键盘、不发音量包;"
                         "可与其他测试参数组合")
    ap.add_argument("--v1", action="store_true",
                    help="强制走 v1 握手(测试旧路径)")
    ap.add_argument("--v2", action="store_true",
                    help="要求 v2 混合握手;固件不声明 v2 时失败")
    ap.add_argument("--two-connections", action="store_true",
                    help="同一进程内连两次:连接→VERIFY/PONG→断开→等待→重连→"
                         "VERIFY/PONG,验证固件清理了上一个连接的状态;隐含 "
                         "--verify-only")
    ap.add_argument("--re-pair", action="store_true",
                    help="重新配对:丢弃 v1/v2 与 suite-2 身份/设备身份/能力钉扎,需配合 "
                         "--pubkey-file 或 --pubkey")
    args = ap.parse_args()
    if args.v1 and args.v2:
        ap.error("--v1 and --v2 are mutually exclusive")
    if args.all_zero_key and any((
            args.re_pair, args.pubkey_file, args.handshake_fault,
            args.handshake_dummy, args.handshake_partial,
            args.test_data_gate, args.test_unsupported_suite, args.verify_only,
            args.expect_mtu_too_small, args.v1, args.v2, args.two_connections,
    )):
        ap.error("--all-zero-key runs on an unauthenticated connection: it cannot be "
                 "combined with another handshake or data-gate test")
    if args.two_connections and any((
            args.handshake_fault, args.handshake_dummy, args.handshake_partial,
            args.test_data_gate, args.test_unsupported_suite,
            args.expect_mtu_too_small, args.re_pair, args.selftest,
    )):
        ap.error("--two-connections only runs the VERIFY/PONG path twice; it cannot "
                 "be combined with a one-connection test, --re-pair or --selftest")
    if args.two_connections:
        args.verify_only = True
    if args.selftest:
        return transport_selftest()
    try:
        return asyncio.run(run_cli(args))
    except KeyboardInterrupt:
        return 1


if __name__ == "__main__":
    sys.exit(main())
