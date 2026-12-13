# 文件传输

文件传输的目标：在 ToothBrush 里拖入/粘贴/选择文件，经现有的 AES-GCM 加密 BLE 连接传到
ToothBridge，落到只读 MSC 卷的 `UPLOADS/` 目录，目标机打开磁盘即可取用。

> 状态：**断线复位、取消、256 KB / 1 MB 端到端已在 0.11.1 真机验收通过**（2026-11-26，
> SuperMini + Linux，P0 修复后 6/6 项 PASS，吞吐 14.2 KiB/s）。
> 小文件 / 图片 / 粘贴 / 清空 / 超限 / MTU 256 / App 本体计时仍待补；详见下方「实测记录」。

## 组成

| 层 | 位置 | 内容 |
|---|---|---|
| 协议 | `shared/toothpacket.proto` / `.options` | FileBegin/Chunk/End/Abort/Caps/Clear；`encryptedData` 上限 460 B；`fileData` 64 B |
| 固件 | `components/mscSpike/` | PSRAM 缓冲、SHA-256、`UPLOADS/` 写盘、USB 断开/重连、只读 MSC |
| 固件 BLE | `components/ble/` | MTU 517、2M PHY、文件分发、FILE_ACK/CAPS/OK/ERROR |
| App | `web/src/views/Files.tsx` + `context/BLEContext.tsx` | 拖入/粘贴/选择、分片窗口、进度、容量、清空 |
| 桌面壳 | `src-tauri/tauri.conf.json` | `dragDropEnabled: false`，让 WebView 接收 HTML5 拖放 |

## 数据流

```
ToothBrush Files 视图
  │ ① FILE_CAPS（查 MTU / maxChunk / PSRAM / 空间）
  │ ② FILE_BEGIN（name, size, sha256）
  │ ③ FILE_CHUNK × N（每片 ≈420 B，每 8 片等一次 FILE_ACK）
  │ ④ FILE_END
  ▼
ESP32-S3
  ├─ 分片复制到 PSRAM 整文件缓冲；增量 SHA-256
  ├─ END：校验 SHA → tud_disconnect() → 写 FAT16 UPLOADS/<name> → tud_connect()
  └─ 回 FILE_OK
  ▼
目标机：ToothBridge 磁盘 / UPLOADS/<name>
```

- 写入期间 USB 复合设备会短暂断开，HID 键盘/鼠标也会消失几秒；BLE 连接不受影响。
- 目标机重新枚举后看到新的 `UPLOADS/` 内容；根目录的兼容性测试文件保留。
- 卷仍然是只读 MSC；只能通过 App 写入/清空。
- 固件启用 microSD 后端时，`UPLOADS/` 写在当前活动卷上：插卡启动就用 SD 卡，否则用内部存储分区。`FILE_CAPS` 的容量和剩余空间来自当前卷；卷大于 4 GiB 时这两个字段是 `UINT32_MAX` 窐兵，App 显示为 `≥ 4.0 GB`（见 [PROTOCOL.md](PROTOCOL.md)），不是真实容量。SD 卡没有本设备的卷时固件不自动格式化，会留在内部卷。

### 实测记录（2026-11-22，SuperMini + Debian 13）

- 板子：ESP32-S3 SuperMini，固件 0.11.0。
- 客户端：ToothBrush Tauri release，复用既有配对；`CHALLENGE → VERIFY → PONG`，
  firmware `0.11.0`。
- FILE_CAPS：MTU **517**、PHY **2M**、分片 **420 B**、单文件上限 **1.83 MB**、
  空闲 **2.17 MB**、总容量 **2.4 MB**。
- 测试文件：256 KB 随机数据，源 SHA-256
  `2e43d21a3448f3fa522d55900abedb5f3f95412fb64451cfcba0afa2465c2f13`。
- 目标机：文件出现在 ToothBridge 卷的 `UPLOADS/toothpaste_send_256k.bin`，
  大小 262144 B，SHA-256 与源文件一致。
- USB：传输后重新枚举为 4 接口，HID `event-kbd`/`event-mouse`/consumer 恢复；
  BLE 连接保持；根目录兼容性测试文件完好；卷剩余约 1.8 MB。
- BLE：日志记录 632 次 write，外层 DataPacket 480 B（MTU 517）。
- 吞吐：本次未记录精确耗时（App/Rust 日志此前没有时间戳）。已加入分段计时日志并
  移除 Tauri 逐包完整 hex 日志；下次 1 MB 文件测试即可给出稳定 KiB/s。

### 只读修复后复验（2026-11-23）

- Linux MSC 只读复验 PASS：`/dev/sda1` 的 `lsblk RO=1`、挂载 `ro`、写入报
  “只读文件系统”；4 接口和根目录测试文件正常。
- `tools/ble_file_probe.py` 连接成功但返回 `PEER_UNKNOWN`（探针身份不在设备的
  配对槽中），因此本轮没有重跑文件传输。MTU 517 下 `maxChunk` 仍是 420 B，
  该路径未改；需要用 Tauri 或重新配对的探针复测。
- MTU 256 回退已编译并刷入板子，但仍需要能协商 256 的中心设备实测。

### 断线复位与取消验收（2026-11-26，固件 0.11.1）

0.11.1 修复：BLE 断开时固件主动复位传输状态（`onDisconnect` →
`mscSpikeAbortActive()` + ACK 计数清零），App 侧 Files 视图在发送阶段提供
取消按钮（`FILE_ABORT`）。旧固件（≤0.11.0）传输中断开 BLE 后，
下一次 FILE_BEGIN 会被 "transfer already active" 拒绝，只能重启板子。

真机测试以 ToothBrush 桌面端自己的身份运行（密钥运行时从 OS 钥匙串读取，
bleak 客户端），SuperMini + Debian 13，MTU 517 / 2M PHY / 420 B 分片：

| 项 | 结果 |
|---|---|
| 固件版本 | PASS：FILE_CAPS 协商确认 fw=0.11.1 |
| P0 断线复位 | PASS：BEGIN + 4 分片后强制断开 → 重连 → 新 BEGIN 被接受 |
| 取消 | PASS：FILE_ABORT 回 code=0x10 "aborted"；随后新 BEGIN 立即被接受 |
| 256 KB 全流程 | PASS：发送 18.05 s，总 22.73 s，目标机文件 SHA-256 一致 |
| 1 MB 全流程 | PASS：发送 72.09 s（**14.2 KiB/s**），总 88.06 s（含 USB 重枚举），SHA-256 一致 |
| 卷健康 | PASS：多次传输/取消/重枚举后 `verify_msc.sh` 全项通过（RO=1、只读挂载、写被拒） |
| 暂存语义 | PASS：中断/取消的文件未出现在 UPLOADS/（只留完整传输的两个测试文件） |

吞吐说明：14.2 KiB/s 是 bleak 探针路径（每批 8 片等 ACK、逐片串行写）。
ToothBrush 桌面端（Tauri + btleplug，WRITE_WINDOW=1 同样串行）的分段计时
仍待用 App 本体补测一次 1 MB；当前两种路径结构相同，预期同一量级。
远低于 MTU 517 / 2M PHY 的链路上限，主要受每片一次 GATT 写 + 每 8 片一次
ACK 往返限制，后续调优方向是加大在途窗口（`WRITE_WINDOW`）与 ACK 间隔。

## 容量与缓冲区

- PSRAM 整文件缓冲在启动时分配：`psram_free - 256 KB`，上限 6 MB。
  - SuperMini 2 MB PSRAM：实际约 1.7 MB，`FILE_CAPS.maxFile` 还会受 FAT 剩余空间限制。
  - V2 N16R8（8 MB PSRAM）：可支持更大的单文件，后续只需放宽 `max_file`。
- 当前是**整文件缓冲**，不支持超过缓冲区的大文件/断点续传。
- 一次只允许一个传输；App 串行发送多个文件。
- SHA-256 在固件端增量计算，与 App 发来的值比对；不一致会回 FILE_ERROR 并丢弃。

## BLE 参数

- 固件优先协商 MTU 517（`BLEDevice::setMTU(517)` + Kconfig），请求 2M PHY。
- App 从 FILE_CAPS 读取实际 MTU/PHY/`maxChunk`：
  - MTU 517：420 B 分片；FileBegin 的 name ≤120 B、mime ≤40 B；
  - MTU 256：160 B 分片（`mtu - 96`）；name ≤64 B、mime ≤24 B；
  - MTU <240：name ≤32 B、mime 为空；
  - 更低 MTU 自动降到 ≥64 B；低于 160 不启用文件传输。
- name 与 mime 的上限都是 **UTF-8 字节数**，不是字符数，截断必须落在码点边界上。
  name 截断时先保留最后一个 `.` 起的扩展名，再按剩余字节数截断主体：40 个汉字加
  `.xlsx` 超过 120 B 时，卷上是截短的主体加 `.xlsx`，不是无后缀文件。没有扩展名、
  以 `.` 结尾、或扩展名本身超过上限时，退回“只保留前 N 个字节”。实现见
  `web/src/lib/utf8.ts` 的 `truncateFileName`（有单测）。
  固件侧数组是 `char name[121]` / `char mime[41]`：nanopb 的 `max_size` 含结尾 NUL，
  所以 `shared/toothpacket.options` 写 121/41，实际容纳 120/40 字节。写小了会让
  `pb_dec_string` 报 `string overflow`、整个 EncryptedData 解码失败，而固件只打一行日志、
  不回任何响应——App 只能等到 5 s 的 begin 超时。边界由
  `tools/test_file_begin_bounds.sh` 钉住（`docs/FIRMWARE.md` 的「主机侧回归测试」）。
- 发送窗口：每批 8 片，等固件 FILE_ACK 后再发下一批；固件收包队列 32，避免溢出。
- 桌面端（btleplug）不暴露 MTU，以固件回报值为准；Web BLE 的实际写入上限也由固件回报的 MTU 约束。
- FILE_ABORT 只有在确实取消了一条活动传输时才回 `0x10`；没有活动传输时回 `0x11`
  （见 [PROTOCOL.md](PROTOCOL.md) 的 FILE_ERROR 代码表）。App 必须按 `transferId` 过滤
  FILE_ERROR，并把 `0x11` 当作"无事发生"。

### 取消与错误归因

- 用户点“取消传输”后，App 立即用 `FileTransferCancelledError` 结束等待，不再等固件回包，
  同时发 FILE_ABORT。固件有活动传输时回 `0x10 aborted`；传输已结束或不存在时回 `0x11`，
  App 当作无事发生。
- 取消是正常结果。`Files.tsx` 用中性提示 `files.cancelled` 显示，不进入红色失败条。
- 本地在发出 FILE_BEGIN 前就能判定的失败由 `FileTransferError` 携带 code：设备未就绪、
  未连接、空文件、设备不支持、链路 MTU 过小、超过单文件上限。界面按
  `files.errors.<code>` 翻译，`files.error` 模板只给没有 code 的传输或固件错误兜底。
- 固件的 FILE_ERROR 按 `transferId` 归因。别的传输 id 和 `0x11` 不会 reject 当前传输的
  等待者，避免取消后残留分片的 `0x03` 覆盖真正的 `0x10`。

## 超时预算

写盘发生在 END 之后、由固件独占：断 USB（500 ms）→ 挂载 → 16 KiB 分块写 + AES-XTS 逐扇区
加密 → `f_sync` → `f_close` → `f_rename` → 卸载 → 重新枚举。实测约 16 s/MB，所以预算不能写死：

| 等待 | 预算 | 依据 |
|---|---|---|
| FILE_BEGIN 的 ACK | 5 s | 固件在收包任务上直接回，不涉及 flash |
| 每批 8 片的 FILE_ACK | 5 s | 同上；实测每批约 0.24 s |
| END 之后的 FILE_OK | `20 s + ceil(size / 1 MB) × 25 s` | 20 s 覆盖断 USB/挂载/改名/重枚举，25 s/MB 是实测 16 s/MB 上留约 50% 余量 |

预算见 `web/src/services/fileTransfer/timeouts.ts`（有单测）。写死 30 s 时，自称上限
1.83 MB 的文件需要约 29 s，落在断言的边上；存储层改用 AES-XTS 后只会更慢，
近上限的传输会被报成 `File store timeout`，而文件其实已经正确落盘。

## 构建与刷机

固件：

```bash
source <ESP-IDF>/export.sh
export IDF_TOOLS_PATH=<ESP-IDF tools>
cd firmware
idf.py -B build_supermini \
  -D SDKCONFIG=sdkconfig_supermini \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.4mb_mbedtls_led48;sdkconfig.defaults.4mb_mbedtls_led48_msc" \
  build
```

刷机（板子按住 BOOT → 点 RESET → 松开 BOOT）：

```bash
tools/flash_supermini.sh --erase-storage --watch 600
```

`--erase-storage` 会擦除 0x190000 起的 2.4 MB FAT 分区。**建议本次使用**：这样
0.11.0 首次启动会重新格式化，写入 `TOOTHBRIDGE` 卷标、UTF-8 测试文件名和
`UPLOADS/`。不擦除也能用，但旧卷标/旧 CP437 测试文件会保留。

App：

```bash
cd web
npm ci          # 首次
npm run typecheck
npm test
npm run build
# 桌面壳：
cd ..
npm run dev     # 或 npm run build
```

## 使用

1. 连接并 VERIFY 一台 0.11.0 设备；打开导航栏 **文件 / Files**。
2. 首次进入会请求 FILE_CAPS；显示容量、单文件上限、MTU/PHY/分片大小。
3. 拖入、选择或 Ctrl/⌘+V 粘贴图片；点“发送到设备”。
4. 进度先“发送中”，最后“正在写入目标机磁盘…”（USB 重新枚举）。
5. 目标机打开 ToothBridge 磁盘 → `UPLOADS/` 取文件。
6. “清空已上传文件”删除 `UPLOADS/` 下的内容；根目录测试文件不动。

## 测试计划

| 项 | 方法 | 通过标准 |
|---|---|---|
| 能力协商 | 打开 Files | PASS：MTU 517 / 2M / 420 B / 1.83 MB |
| MTU 256 回退 | 用能协商 256 的中心设备 | PENDING（`maxChunk = mtu - 96` 已编译并刷入，name/mime 截断已生效，待 256 中心） |
| 小文件 | 64 KB PNG/BIN | PENDING |
| 中文件 | 256 KB | PASS：目标文件 SHA-256 一致 |
| 大文件 | 1 MB | PASS：发送 72.09 s（14.2 KiB/s），总 88.06 s，SHA-256 一致（2026-11-26） |
| 图片 | BMP/PNG/JPEG | PENDING（拖入/粘贴路径） |
| 粘贴 | 剪贴板图片 | PENDING |
| 清空 | 清空按钮 | PENDING |
| 中断 | 传输中取消/断开 | PASS（0.11.1 真机实测：断线后新 BEGIN 被接受、FILE_ABORT 回 aborted，2026-11-26） |
| USB | 传输后 | PASS：4 接口 + HID 恢复 |
| 超限 | 文件 > maxFile | PENDING |
| 吞吐 | 记录 App 分段计时 | 探针路径 PASS：14.2 KiB/s（0.11.1，1 MB/256 KB 同速率）；App 本体计时待补 |

建议用 Linux `sha256sum`、Windows `Get-FileHash` 对比目标机 `UPLOADS/` 文件与源文件。

## 已知限制

1. **整文件 PSRAM 缓冲**：SuperMini 单文件约 1.7 MB；视频/大图需要流式写入或 V2 的 8 MB PSRAM。
2. **USB 重枚举**：`tud_disconnect/connect` 已在 256 KB 传输验证：卷重新挂载，HID 恢复，
   BLE 连接保持。Windows 修复后复验确认只读卷重新枚举正常（`IsReadOnly=True`，
   拔插/重启后内容一致）。
3. **HID 短暂消失**：写盘期间键盘/鼠标不可用；App 不应在此期间发送输入。
4. **无断点续传**：中断后需重传整个文件。
5. **文件名**：固件会过滤路径/非法字符、Windows 保留名，并覆盖同名文件；App 的列表是本地列表，没有设备端文件枚举。
6. **清空范围**：只清 `UPLOADS/`，兼容性测试文件保留。
7. **CH340 日志**：本机 CH340 收不到 UART0 输出；刷机/验证走原生 USB。吞吐调优需要先修好日志接线。
