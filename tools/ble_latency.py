#!/usr/bin/env python3
"""只读测量 ToothBridge BLE 链路的 ATT 往返时延。

用途:在同一块板子上对比连接参数更新前后的读耗时。脚本只连接、读 MAC
特征并打印结果,不发 AUTH,不写任何固件状态。

对 MAC 只读特征连续读多轮:连接后立刻测一轮,等待若干秒后再测一轮。
固件会在连接后 1.5 s 请求更短的连接间隔(7.5-15 ms),两轮数据才能看出
宿主是否接受了请求。实际生效的间隔以固件 UART 日志里的 `interval updated`
行为准。

依赖:tools/ble-probe-requirements.txt(bleak + cryptography)。

用法:
    python3 tools/ble_latency.py
    python3 tools/ble_latency.py --address AA:BB:CC:DD:EE:FF
    python3 tools/ble_latency.py --reads 10 --delay 2
"""

import argparse
import asyncio
import statistics
import sys
import time

from bleak import BleakClient, BleakScanner

SERVICE_UUID = "19b10000-e8f2-537e-4f6c-d104768a1214"
MAC_CHAR = "19b10002-e8f2-537e-4f6c-d104768a1214"


async def find_device(address: str | None, scan_timeout: float):
    if address:
        return await BleakScanner.find_device_by_address(address, timeout=scan_timeout)
    devices = await BleakScanner.discover(timeout=scan_timeout, return_adv=True)
    for device, adv in devices.values():
        if SERVICE_UUID.lower() in [uuid.lower() for uuid in adv.service_uuids]:
            return device
    return None


async def negotiated_mtu(client) -> int | None:
    """读取协商后的 ATT MTU,读不到返回 None。

    bleak 3.x 的 mtu_size 在主动读取前是默认值 23。BlueZ 后端要先调用
    私有接口 _acquire_mtu() 才会填入真实值,失败时不能把 23 当结果。
    """
    backend = getattr(client, "_backend", None)
    if backend is not None:
        acquire = getattr(backend, "_acquire_mtu", None)
        if acquire is not None:
            try:
                await acquire()
            except Exception:
                return None
            mtu = getattr(backend, "_mtu_size", None)
            return int(mtu) if mtu else None
    try:
        mtu = int(getattr(client, "mtu_size", 0) or 0)
    except Exception:
        return None
    return mtu or None


async def measure_round(client, label: str, reads: int) -> float | None:
    durations: list[float] = []
    print(f"[{label}]", flush=True)
    for index in range(reads):
        start = time.perf_counter()
        try:
            await client.read_gatt_char(MAC_CHAR)
        except Exception as exc:
            print(f"  read {index + 1}/{reads}: failed: {exc}", flush=True)
            return None
        elapsed_ms = (time.perf_counter() - start) * 1000.0
        durations.append(elapsed_ms)
        print(f"  read {index + 1}/{reads}: {elapsed_ms:.1f} ms", flush=True)
    median_ms = statistics.median(durations)
    print(f"  median: {median_ms:.1f} ms (min {min(durations):.1f}, max {max(durations):.1f})",
          flush=True)
    return median_ms


async def run(args) -> int:
    device = await find_device(args.address, args.scan_timeout)
    if device is None:
        print("error: no ToothBridge device found", file=sys.stderr)
        return 1

    print(f"connecting to {device.name or '?'} [{device.address}]", flush=True)
    async with BleakClient(device) as client:
        mtu = await negotiated_mtu(client)
        print(f"ATT MTU: {mtu if mtu is not None else 'unknown'}", flush=True)

        connected_at = time.monotonic()
        if await measure_round(client, "immediate", args.reads) is None:
            return 1

        elapsed = time.monotonic() - connected_at
        remaining = args.delay - elapsed
        if remaining > 0:
            await asyncio.sleep(remaining)
        if await measure_round(client, f"after {args.delay:.1f} s", args.reads) is None:
            return 1
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Measure ToothBridge BLE read latency (read-only)")
    parser.add_argument("--address", default=None,
                        help="device Bluetooth address; skip scanning when given")
    parser.add_argument("--scan-timeout", type=float, default=10.0,
                        help="scan duration in seconds (default: 10)")
    parser.add_argument("--reads", type=int, default=10,
                        help="reads per round (default: 10)")
    parser.add_argument("--delay", type=float, default=2.0,
                        help="seconds after connect before the second round (default: 2)")
    args = parser.parse_args()
    if args.reads < 1:
        parser.error("--reads must be >= 1")
    if args.scan_timeout <= 0:
        parser.error("--scan-timeout must be > 0")
    if args.delay < 0:
        parser.error("--delay must be >= 0")
    try:
        return asyncio.run(run(args))
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())
