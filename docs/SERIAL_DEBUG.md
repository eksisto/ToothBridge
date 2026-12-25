# 串口调试指南（USB 转串口 → UART0）

## 背景

固件把原生 USB 占用为 HID 键盘（ToothBridge Receiver），日志不走 USB，板子本身不产生串口。调试输出在 UART0：ESP32-S3 默认 GPIO43 = TX，GPIO44 = RX，115200 8N1。用 USB 转串口适配器查看。

SuperMini 这类不带转串口芯片的板卡必须外接适配器；DevKitC 这类自带 CP2102/CH340 的板卡直接用板上串口，烧录和看日志共用一个口。

## 接线

| ESP32-S3 板 | USB 转串口适配器 |
|---|---|
| UART0 TX (GPIO43) | RXD |
| UART0 RX (GPIO44) | TXD |
| GND | GND |

- 不接电源引脚。板子由自身 USB 供电，两路电源并联有风险。
- 适配器电平跳线拨到 3.3V。5V 档发出的信号进 GPIO44 会超过 ESP32-S3 上限。

## 验证步骤

前提：适配器和板子都能被系统识别，串口设备存在，当前用户在 `dialout` 组。抓包脚本需要 pyserial，装法和版本下限见 `tools/uart-capture-requirements.txt`：

```bash
.venv/bin/pip install -r tools/uart-capture-requirements.txt
```

### 第 1 步：确认设备

```bash
lsusb
ls /dev/ttyUSB* /dev/ttyACM* 2>/dev/null
groups | grep dialout
```

`lsusb` 编号怎么解读：

| 设备 | 编号 | 含义 |
|---|---|---|
| CH340 | `1a86:7523` | 芯片固化的身份，所有 CH340 相同 |
| CH341 | `1a86:5523` | 同厂另一颗芯片 |
| CH9102 | `1a86:7522` | CH340 的后继型号 |
| CP210x | `10c4:ea60` | Silicon Labs 转串口芯片 |
| FT232 | `0403:6001` | FTDI 转串口芯片 |
| 板子 | `cafe:0001` | 固件自定义的 VID:PID（定义在 `components/espHID/tudconfig.cpp`），含义是"在跑 ToothBridge 固件"，不是板子的硬件身份 |

适配器换了芯片型号，编号和驱动会变，后面的步骤不变。要区分具体哪块板，看 `lsusb -v` 的 iSerialNumber 或 BLE MAC。

### 第 2 步：抓包 30 秒

空闲时 UART 没有输出，这是正常的：ESP-IDF 只在事件时输出日志。不要把没有输出当成通信失败。

`tools/uart_capture.py` 给每一行加上宿主机时间戳，并默认写入仓库根目录的 `.debug/uart_latest.log`。抓包期间可以用 `tail -f` 看文件。

```bash
.venv/bin/python tools/uart_capture.py --seconds 30
```

`--port` 按实际情况替换，默认 `/dev/ttyUSB0`。`--quiet` 只写文件、不打印到终端，`--no-file` 只打印，`--out` 改落盘路径。

文件写满 5 MiB 时轮转：先改名为 `uart_prev.log`（覆盖上一份），再新建一个空的 `uart_latest.log`，新文件第一行是 `[capture] rotated at ...`。这样两个文件就是一次抓包的全部磁盘占用。`--max-bytes` 改阈值，`0` 表示不轮转，小于 4096 的值在启动时报错。轮转后最早的日志会被下一次轮转覆盖，所以要长期保留某一段，运行前先复制一份。

落盘的行格式：

```text
2026-12-11T10:15:02.140Z [fw] I (1234) BLE: s=- conn=1 connected
```

`BLE:` 后面的 `s=-` 表示这次连接还没收到带会话编号的 AUTH。客户端发过 AUTH 之后，第一方行会变成 `s=3`（见 [OBSERVABILITY.md](OBSERVABILITY.md)「会话编号」）。

时间戳来自宿主机，板子重启不会让时间倒流。`--reset` 只在适配器的 DTR/RTS 接到 EN 时有效，见开头的接线说明。

### 第 3 步：触发日志（抓包运行期间执行，二选一）

默认固件使用 `Production` 日志模式，只输出 ERROR。BLE 连接不会产生日志。抓包前先选 `Debug`。运行 `idf.py menuconfig`，进入 `ToothBridge → Log build mode` 选 `Debug`，重新编译并烧录。日志模式说明见 [FIRMWARE.md](FIRMWARE.md) 的「日志级别」一节。

方法 A（推荐，无副作用）：在 `Debug` 日志模式下 BLE 连接一次，固件会输出连接和状态日志。按固件广播的服务 UUID 找设备，与具体板子无关（UUID 定义在 `components/ble/ble.h`）。bleak 装在 venv 里：

```bash
python3 -m venv /tmp/bleprobe-venv \
  && /tmp/bleprobe-venv/bin/pip install -q -r tools/ble-probe-requirements.txt
/tmp/bleprobe-venv/bin/python - <<'EOF'
import asyncio
from bleak import BleakScanner, BleakClient

SERVICE_UUID = "19b10000-e8f2-537e-4f6c-d104768a1214"

async def main():
    dev = await BleakScanner.find_device_by_filter(
        lambda d, ad: SERVICE_UUID in ad.service_uuids, timeout=10)
    if not dev:
        print("未找到广播 ToothBridge 服务的设备（板子不在广播中？先拔插一次板子 USB）")
        return
    async with BleakClient(dev) as client:
        print(f"已连接 {dev.address}，保持连接 4 秒")
        await asyncio.sleep(4)
    print("已断开")

asyncio.run(main())
EOF
```

方法 B（终极判定）：抓包窗口内**只拔插板子的供电 USB**。板子断电重启后，ROM 横幅 `ESP-ROM:esp32s3-...` 必现。不要拔适配器的 USB，否则串口设备消失，抓包进程死掉。

### 第 4 步：判读

| 现象 | 结论 |
|---|---|
| 看到 BLE / STATE / NimBLE 等日志 | 通信正常，可以调试 |
| 全程 0 字节，且固件是默认 `Production` 构建 | 正常，按第 3 步选 `Debug` 后重新抓包 |
| 看到 ROM 横幅，之后无输出 | 通信正常，应用日志要等事件 |
| `Debug` 构建下全程 0 字节 | 依次查：TX/RX 是否交叉、杜邦线接触、适配器丝印可能印反（对调两根信号线再试） |

## 抓包出错时

- 端口不提供 DTR/RTS 控制：打印一次 `warning: cannot control DTR/RTS ... continuing without them`，抓包继续。`--reset` 在这种情况下被忽略并给出警告。
- 端口打不开（被另一个抓包进程占用、设备不在）：打印 `cannot open <port>: <原因>` 并以退出码 1 结束。原因里含 `multiple access` 或 `busy` 时会多一句“先停掉另一个抓包进程”。
- 读到一半适配器掉线：打印 `serial read failed: <原因>`，关闭文件并以退出码 1 结束。出错前已经写入的行保留在 `.debug/uart_latest.log` 里，不会回滚。
- 轮转时改名失败（权限、挂载点只读）：打印一次 `warning: cannot move ...; continuing in the current file`，继续写当前文件。已抓的行不丢，文件会超过 `--max-bytes`，每条记录都会重试改名。

这四种情况都不打印 traceback。主机侧可以用 `tools/test_uart_capture.py` 自检（pty 模拟串口，不需要硬件，Linux 之外跳过）：

```bash
.venv/bin/python tools/test_uart_capture.py
```

测试覆盖七项：无 DTR/RTS 仍能抓包、8192 字符切分、跨 read 的 UTF-8 重组、端口掉线保留已写行、超 `--max-bytes` 轮转到 `uart_prev.log` 且不丢行、改名失败时不丢行、`--max-bytes` 小于一条记录时报错。

## 合并客户端与串口日志

客户端（Web + Rust）和串口抓包都使用宿主机毫秒时间戳。先启动串口抓包，再运行客户端，然后合并：

```bash
.venv/bin/python tools/merge_logs.py
```

默认合并 `.debug/latest.log` 与 `.debug/uart_latest.log`，按时间输出到终端。`--host`、`--uart`、`--out` 可改路径。

抓包轮转过就有两份文件：`uart_prev.log` 是前半段，`uart_latest.log` 是后半段。合并前先按时间把两段接起来：

```bash
cat .debug/uart_prev.log .debug/uart_latest.log > /tmp/uart.log 2>/dev/null
.venv/bin/python tools/merge_logs.py --uart /tmp/uart.log
```

没有轮转过时 `uart_prev.log` 不存在，这条命令会跳过它（`2>/dev/null` 吞掉那一句报错），`/tmp/uart.log` 仍是完整的 `uart_latest.log`。

USB 转串口芯片会缓冲字节，两行相差约 5 ms 以内时顺序可能相反。判断因果时用 `[web s<n>]` / `[ble s<n>]` 的会话编号、固件行里的 `s=<id>` 和协议序号，不要只看毫秒末位。

## 日常监视

```bash
cd firmware && idf.py -p /dev/ttyUSB0 monitor   # Ctrl+] 退出
# 或者：
python3 -m serial.tools.miniterm /dev/ttyUSB0 115200
```

## 已知问题

- **默认调试日志不再输出原始密钥或用户输入。** 日志模式由 menuconfig 的 `ToothBridge → Log build mode` 选择，默认 `Production`。切到 `Debug` 后输出包元数据与握手计时，但共享密钥、会话盐仍需要打开 `CONFIG_TOOTHPASTE_LOG_UNSAFE_CRYPTO_SECRETS` 才会打印。键盘包只记长度与 `slow` 标志，文件传输只记 `id`、文件名长度与大小，不记内容。打开该开关后得到的日志不能外传。
- **PSRAM 不可用**：当前构建开了 OPI 模式，SuperMini 的 QSPI PSRAM 初始化失败，固件无 PSRAM 运行（启动日志有 `octal_psram: PSRAM chip is not connected`）。换板卡时需核对 sdkconfig 的 PSRAM 模式与实际存储芯片匹配。
- **ble_probe.py 副作用**：全量自检会向当前聚焦窗口打入 "TP-TEST-OK"，音量 +1。只想触发串口日志时用上面方法 A（`Debug` 日志模式下）。
