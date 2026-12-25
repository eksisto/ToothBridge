# 文件传输

文件传输的目标：在 ToothBrush 里拖入/粘贴/选择文件，经现有的 AES-GCM 加密 BLE 连接传到
ToothBridge，落到只读 MSC 卷的 `UPLOADS/` 目录，目标机打开磁盘即可取用。

> 状态：0.11.1 小文件路径通过（2026-11-26，14.2 KiB/s）。0.17.0 增加 SD 卡暂存区、
> 大文件流式写入、断点续传和连接参数调优。**64 MB 真机验收通过**（2026-12-14，
> 53.3 KiB/s，SHA-256 一致），明细见「阶段 4 实测」。小文件 / 图片 / 粘贴 / 超限 /
> MTU 256 / App 本体计时仍待补。
>
> **固件 0.17.0 起提供流式文件传输；当前 App 要求固件 0.18.0 或更新。** 0.17.0 协议新增的
> `FileBeginPacket.offset`、`FileEndPacket.sha256` 和 `FileCapsRequest.streaming` 是文件传输
> 所需；低于 0.17.0 的固件会回 PSRAM 上限而不是暂存区上限，传输必然失败。0.18.0 新增握手
> 分片大小协商。App 在握手阶段就把低于最低版本的设备判为不兼容并提示升级，清单、界面表现
> 和迁移步骤见 [WEBAPP.md](WEBAPP.md)「固件版本兼容」。

## 组成

| 层 | 位置 | 内容 |
|---|---|---|
| 协议 | `shared/toothpacket.proto` / `.options` | FileBegin/Chunk/End/Abort/Caps/Clear；`encryptedData` 上限 460 B；`fileData` 64 B |
| 固件 | `components/mscSpike/` | PSRAM 整文件缓冲（内部卷）、SD 暂存区（卡）、SHA-256、`UPLOADS/` 写盘、USB 断开/重连、只读 MSC |
| 存储 | `components/storage/` | 暂存区几何、暂存日志、暂存扇区读写（AES-XTS，tweak 用物理 LBA） |
| 固件 BLE | `components/ble/` | MTU 517、2M PHY、文件分发、FILE_ACK/CAPS/OK/ERROR |
| App | `web/src/views/Files.tsx` + `context/BLEContext.tsx` | 拖入/粘贴/选择、分片窗口、进度、容量、清空 |
| 桌面壳 | `src-tauri/tauri.conf.json` | `dragDropEnabled: false`，让 WebView 接收 HTML5 拖放 |

## 静态加密与密钥来源

文件落到卷上之前，`StorageManager` 按 512 B 扇区做 AES-256-XTS 加密。FatFS 和 MSC 读回调只看到明文，直接读卡或读 flash 分区只看到密文。卷密钥由设备主密钥包装，主密钥来源由固件变体决定：

| 变体 | 主密钥 | 适用场景 |
|---|---|---|
| 默认 | 32 字节随机数，存 NVS 明文 | 开发、台架。防偷卡，不防偷设备 |
| eFuse HMAC | eFuse 密钥 + HMAC-SHA256，NVS 不存密钥 | 部署。CPU 读不到 eFuse 密钥 |
| flash encryption | 内部卷由硬件加密，跳过软件 XTS；SD 卡仍用软件 XTS | 可选生产加固。分区表带 `encrypted` |

`FILE_CAPS.flags` 的 bit0 表示卷已加密，App 用它在文件页标注。主密钥来源变了，旧卷会变成“外来卷”：内部卷自动重建，SD 卡要求格式化。配置和迁移步骤见 [STORAGE_PROVISIONING.md](STORAGE_PROVISIONING.md)。

## 数据流

```
ToothBrush Files 视图
  │ ① FILE_CAPS(streaming=true)（查 MTU / maxChunk / 单文件上限）
  │ ② 分块读文件并增量算 SHA-256
  │ ③ FILE_BEGIN（name, size, offset=0）
  │ ④ FILE_CHUNK × N（每片 ≈420 B，每 8 片等一次 FILE_ACK）
  │ ⑤ FILE_END（sha256）
  ▼
ESP32-S3
  ├─ 内部卷：分片复制到 PSRAM 整文件缓冲
  ├─ SD 卡：分片写入卷尾暂存区，每 8 片写一次日志
  ├─ END：摘要校验 → 断开 USB → 复制到 UPLOADS/<name> → 重新枚举
  └─ 回 FILE_OK
  ▼
目标机：ToothBridge 磁盘 / UPLOADS/<name>
```

- 写入期间 USB 复合设备会断开，HID 键盘/鼠标暂时不可用；BLE 连接不受影响。SD 卡的 END 拷贝时长与文件大小成正比，见「已知限制」。
- App 只连接固件 ≥ 0.18.0 的设备；更旧的固件在握手阶段就被拒绝，文件页显示升级提示。
- 目标机重新枚举后看到新的 `UPLOADS/` 内容；根目录的兼容性测试文件保留。
- 卷仍然是只读 MSC；只能通过 App 写入/清空。
- 固件启用 microSD 后端时，`UPLOADS/` 写在当前活动卷上：插卡启动就用 SD 卡，否则用内部存储分区。运行中插入或拔出卡会自动切换卷并重新枚举 USB。`FILE_CAPS` 的容量和剩余空间来自当前卷；固件 0.16.0 起 `protocol = 2`，在 22 B 前缀之后带 64 位字段、`backend` 和 `flags`。只读前 22 B 的旧 App 看到的是 `UINT32_MAX` 哨兵，会显示为 `≥ 4.0 GB`（见 [PROTOCOL.md](PROTOCOL.md)），不是真实容量。SD 卡没有本设备的卷时固件不自动格式化，会留在内部卷，App 显示“需要格式化”。

## 热插拔与格式化（固件 ≥ 0.16.0）

- 卡检测引脚（TF-123 是 IO3，高有效）接双边沿中断。主任务的存储轮询去抖 150 ms 后确认电平，再决定是否切换。
- 拔出当前 SD 卷：MSC 立即回 NOT READY，进行中的传输收到 `storage medium removed` 并以 `FILE_ERROR` 结束。存储轮询释放 SD 卷，打开内部卷，`tud_disconnect()/tud_connect()` 让主机重新枚举。
- 释放 SD 卷时同时停止 SDMMC host/slot（停 CLK、归还槽位引脚）。不释放时，卡会在时钟仍在输出的状态下重新上电，下一次 `sdmmc_card_init()` 可能在 `send_scr` 返回 `0xffffffff` 或超时，表现为“插回卡后仍留在内部卷”。
- 插入有效 SD 卷：没有进行中的传输时自动切到 SD 并重新枚举。正在传输时等这次传输结束再切。
- 插入空白卡或外来卷：留在内部卷，`FILE_CAPS` 的 flags 置“需要格式化”或“外来卷”，App 提供格式化入口。
- 没有卡检测引脚时不跟踪插拔，只在下次 `open()` 时探测。格式化请求仍然可用。

格式化由 App 二次确认后发 `FileFormatRequest{confirm=true, secureErase}`。固件在主任务的存储轮询里执行，期间 MSC 回 NOT READY，HID 保持可用。格式化结束后回 `FILE_FORMATTED`，再发新的 `FILE_CAPS`，主机看到新容量。`FILE_CAPS` 的 flags 位 7 表示本构建是否接受格式化请求；禁用了格式化的 kiosk 构建把它清零，App 据此隐藏入口。

安全擦除（`secureErase=true`）先写 FORMATTING 头部，再分两段调用 `sdmmc_erase_sectors(..., SDMMC_ERASE_ARG)`（数据区，然后头部区），重新初始化卡后写新卷。擦除中途断电时，下次启动只会看到 FORMATTING 标记或没有头部，会要求重新格式化。它可能耗时数分钟。部分卡只在控制器内部标记块，所以 App 文案写成“尽力擦除”，不承诺物理覆写。

App 的格式化等待上限是 15 分钟（`web/src/services/fileTransfer/timeouts.ts` 的 `FORMAT_TIMEOUT_MS`）。超时只结束 App 的等待，固件仍会把格式化做完；下一次 `FILE_CAPS` 会反映结果。

### 热插拔与格式化实测（2026-12-13，16 MB 板 + 32 GB 卡）

- 普通格式化：App 二次确认后 24.2 s 完成；新卷 `backend=2`、`flags=0xA3`，主机重新枚举后为 29.7 GiB + `UPLOADS/`。
- 安全擦除：25.7 s 完成；预先写在卡上 100 MiB 处的明文标记，擦除后用读卡器读回该扇区为全 0x00，头部 A/B 仍有 `TBSTOR01`。
- 传输中拔卡：4 MB 传输中途拔卡，App 收到 `storage medium removed (code 3)`；固件 0.6 s 切到内部卷，重插后新 64 KiB 传输成功，SHA-256 一致。
- 格式化中断电：普通与安全擦除各一次；下次启动 `SD volume was mid-format; rebuild required`，只挂内部卷，App 显示需要格式化。
- 主机：格式化/擦除期间 `lsusb` 一直是 `cafe:0001`；HID 只在结束时的 `tud_disconnect()/connect()` 内短暂消失（约 1 s），没有 `usb-storage` 复位整机。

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

## 大文件：SD 卡暂存区（固件 ≥ 0.17.0）

启用 SD 后端时，卷尾保留一块暂存区，主机和 FatFS 都看不到：

```
[ FAT 卷 volume_sectors ][ 暂存区 staging_sectors ][ 卷头 16 扇区 ]
```

暂存区第 0 扇区是日志，其余扇区按顺序存文件字节。日志记录 `transferId`、总大小、
已落盘字节数和文件名哈希，不含明文文件名。暂存区和 FAT 卷用同一个卷密钥，但 XTS tweak 用
物理 LBA，所以扇区不能在两者之间搬运。

传输期间主机继续看到旧卷：MSC 读的是 FAT 卷，暂存区的写入不经过它。`FILE_END` 时固件断开
USB、把暂存区复制到 `UPLOADS/<name>`、重新枚举。拷贝时按写入的字节重新计算 SHA-256，
所以暂存区读错或写错都会被摘要发现。

暂存区大小由 `CONFIG_TOOTHBRIDGE_SD_STAGING_MB` 决定，默认 256 MiB。它是卡上布局的一部分：

- 换一个不同值的固件（包括 0 与非 0 之间切换）拒绝打开旧固件建的卷。卷头记录格式化时的
  `volume_sectors` / `staging_sectors`，两者都在 AAD 里，挂载前逐项比对，不相等就报“需要格式化”，
  不挂载、也不自动改写。旧固件写的 v1 头部在解码阶段就被拒，表现相同。
  FatFS 自己会挂载这种卷（它不比对 BPB 和设备容量），所以拒绝发生在固件里，不在挂载中。
- 0 关闭暂存区，回到旧布局和 PSRAM 整文件路径。
- 配置值超过卡容量的一半时按一半算。放不下头部区和暂存区的卡完全没有暂存区。

单文件上限：

| 活动卷 | 上限 |
|---|---|
| SD 卡 | `min(暂存区数据字节, FAT 剩余空间, 4 GiB - 1) - 64 KiB`，默认约 255.9 MiB |
| 内部闪存 | `min(PSRAM 缓冲, FAT 剩余空间) - 64 KiB` |

64 KiB 是留给 FatFS 自身（FAT 副本、根目录、簇增长）的余量，见
`StorageManager::kFatMetadataMarginBytes`。

### 断点续传

固件在每次 FILE_ACK 之前把暂存日志写到“已落盘的字节数”。App 记录最后一个 ACK 的 offset。
BLE 断开时暂存区保留，App 重发 FILE_BEGIN：

```
FILE_BEGIN{transferId: 原 id, name: 原文件名, size: 原大小, offset: 最后 ACK}
```

固件检查日志里的 id、大小和文件名哈希，再检查 `offset <= received`。全部成立才从该 offset
继续，否则回 FILE_ERROR（code 2），App 从 0 重来。App 的 `sendFile` 自动处理这个回退，用户
重新点“发送”即可。

续传不保存 SHA-256 的中间状态。App 在重新发送前会把整个文件重新哈希一遍。64 MB 文件在
浏览器里哈希约 1 秒，相对 BLE 传输可以忽略。

**耐用性边界。** `SdBackend::sync()` 在板上是空实现：`sdmmc_write_sectors()` 返回即认为卡
已接收，协议里没有能真正刷卡的命令。checkpoint 只能保证暂存数据按顺序先于日志发出，
不能保证掉电后仍在。**BLE 断线续传实测可用（2026-12-14，2 MB 文件在 527,520 B 处断开后续传完成，SHA 一致）；掉电续传未验证。**

### 吞吐

0.11.1 实测 14.2 KiB/s 的瓶颈是“每次 GATT 写等一个连接事件”。0.17.0 在连接建立后请求
7.5–15 ms 的连接间隔（默认常见 30 ms），并在日志里打印实际生效的间隔：

```
BLE: connected conn=... interval=7 ms latency=0 timeout=4000 ms
```

间隔由中心设备决定，可能被拒绝或改成别的值。日志会打印 `interval update ... rejected`。
HID 只需要每个间隔最多一个报文，缩短间隔不会影响输入。

### 阶段 4 实测（2026-12-14，16 MB 板 + 32 GB 卡，INFO 日志）

测试路径是 `tools/ble_file_probe.py`（与 App 使用同一套协议和加密，串行发送、每 8 片等 ACK）。
App 本体的 64 MB 计时仍待补。

| 项 | 结果 |
|---|---|
| 卷几何 | 卡 62,333,952 扇区 − 16 头部 − 524,288 暂存 = 61,809,648 扇区（29.47 GiB） |
| 连接间隔 | 45 ms → 15 ms（连接后 1.5 s 请求，第 1 次接受） |
| 64 MB 发送 | 1228.9 s，53.3 KiB/s |
| 64 MB 落盘 | 365 s（暂存区复制到 FAT，边复制边校验） |
| 64 MB SHA-256 | PASS（`f7213b1f…`） |
| 16 MB 发送 / 落盘 | 306.5 s，53.5 KiB/s / 107.7 s |
| 断点续传 | 发到 8,386,560 B 断开，重连后从该 offset 续完，SHA PASS |
| 旧客户端（sha 在 BEGIN） | 1 MB，53.9 KiB/s，SHA PASS。固件仍接受这种形状，但 App 0.17.0 起只随 END 发并拒绝 <0.17.0 的固件 |
| 内部卷（PSRAM） | 256 KB，71.1 KiB/s，SHA PASS |
| 主机只读 | `verify_msc.sh`：RO=1、只读挂载、写被拒、`UPLOADS/` 存在 |

卷头 version 2 的迁移在 2026-12-14 另外验证过：v1 卡报“需要格式化”后被拒挂载、
格式化后卷为 61,809,648 扇区、正式变体重新挂载成功、`FILE_CAPS` 报 `flags=0x00B3`。
1 MB 与 2 MB（断线后从 527,520 B 续传）的 SHA-256 都一致。细节见
[SD_STORAGE_PLAN.md](SD_STORAGE_PLAN.md)「阶段 4」末尾。

64 MB 落盘约 180 KiB/s，比发送慢得多，但它只发生在 END 之后，App 的 store 预算
（`20 s + 25 s/MB`）覆盖 6 分钟绰绰有余。

## BLE 参数

- 固件优先协商 `CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU`（默认 517，经 `BLEDevice::setMTU()` 生效），请求 2M PHY。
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
  App 每批只读一次文件（8 × 分片，约 3.3 KiB），峰值内存不随文件大小增长。
- 连接间隔：固件在连接建立后请求 7.5–15 ms（`ble_gap_update_params`）。写无响应由连接间隔
  节流，所以这个值直接决定吞吐。实际生效值打印在 `BLE: interval updated` 日志里。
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
  `files.errors.<code>` 翻译，`files.error` 模板只用于没有 code 的传输或固件错误。
- 固件的 FILE_ERROR 按 `transferId` 归因。别的传输 id 和 `0x11` 不会 reject 当前传输的
  等待者，避免取消后残留分片的 `0x03` 覆盖真正的 `0x10`。

## 超时预算

写盘发生在 END 之后、由固件独占：断 USB（500 ms）→ 挂载 → 写 `UPLOADS/`（内部卷读 PSRAM，
SD 卡读暂存区并逐扇区解密）→ AES-XTS 逐扇区写 → `f_sync` → `f_close` → `f_rename` → 卸载 →
重新枚举。内部卷实测约 16 s/MB，SD 卡还要多一次读和一次写，所以预算不能写死：

| 等待 | 预算 | 依据 |
|---|---|---|
| FILE_BEGIN 的 ACK | 5 s | 固件在收包任务上直接回，最多读一个暂存区日志扇区 |
| 每批 8 片的 FILE_ACK | 5 s | 每批写约 3.3 KiB 暂存区加一个日志扇区 |
| END 之后的 FILE_OK | `20 s + ceil(size / 1 MB) × 25 s` | 20 s 覆盖断 USB/挂载/改名/重枚举，25 s/MB 在内部卷实测 16 s/MB 上留约 50% 余量。SD 卡的拷贝比这快，同一预算仍成立 |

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
| 吞吐 | 记录 App 分段计时 | 0.11.1 探针路径 PASS：14.2 KiB/s。0.17.0 见「阶段 4 实测」 |
| 大文件 | 16 MB / 64 MB | 见「阶段 4 实测」 |
| 断点续传 | `ble_file_probe.py --stop-after` 后重跑 | 见「阶段 4 实测」 |
| 峰值内存 | DevTools Memory，传 64 MB | 不随文件大小线性增长 |

建议用 Linux `sha256sum`、Windows `Get-FileHash` 对比目标机 `UPLOADS/` 文件与源文件。

## 已知限制

1. **内部卷仍是整文件 PSRAM 缓冲**：SuperMini 单文件约 1.7 MB。只有 SD 卡有暂存区。
2. **SD 卡要格式化一次**：0.17.0 的暂存区改变了卷布局，旧固件建的卡会被报成“需要格式化”，
   不会自动改写。格式化会丢掉卡上的文件。
3. **USB 重枚举**：`tud_disconnect/connect` 已在 256 KB 传输验证：卷重新挂载，HID 恢复，
   BLE 连接保持。Windows 修复后复验确认只读卷重新枚举正常（`IsReadOnly=True`，
   拔插/重启后内容一致）。暂存路径的 END 拷贝同样只在结束时断开一次。
4. **HID 在 END 拷贝期间不可用**：暂存区 → FAT 的拷贝在 BLE 收包任务上同步执行，时长与文件大小成正比（64 MB 约 6 分钟）。这段时间键盘/鼠标报文不处理。接收阶段不断开，不受影响。把拷贝挪到存储任务需要一条 store 进度通知，尚未实现。
5. **文件名**：固件会过滤路径/非法字符、Windows 保留名，并覆盖同名文件；App 的列表是本地列表，没有设备端文件枚举。
6. **清空范围**：只清 `UPLOADS/`，兼容性测试文件保留。清空不丢弃暂存区里未完成传输的日志。
7. **CH340 日志**：本机 CH340 收不到 UART0 输出；刷机/验证走原生 USB。吞吐调优需要先修好日志接线。
8. **连接间隔由中心设备决定**：固件只请求 7.5–15 ms。拒绝时回落到对方的值，吞吐也回到旧水平。
