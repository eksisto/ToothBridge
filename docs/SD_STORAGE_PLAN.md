# microSD 存储与整卷加密实施计划

> 范围：固件存储层、USB MSC、BLE 文件传输、Kconfig、分区表、测试。
> 不在范围：Secure Boot、固件签名、Web 界面大改。

## 结论摘要

1. **卷密钥由谁保护。** 头部里存"被包装的卷密钥"只是第一步。包装用的设备主密钥必须存在设备侧。放 NVS 明文只能防"只偷卡"，防不了"偷设备后 dump flash"。生产构建需要 NVS 加密或 eFuse HMAC 派生密钥。
2. **扇区加密用什么模式。** 必须用 AES-XTS，不能只写"AES 加密"。ECB 会泄漏明文模式，CBC/CTR 可被篡改。XTS 是磁盘扇区加密的标准选择。
3. **头部要双副本并认证。** 单份头部在掉电或坏块时会永久丢密钥。A/B 两份、序号、AES-GCM 标签是底线。
4. **内部 FLASH 的加密方式。** ESP32-S3 支持 XTS-AES flash encryption，但它是 eFuse 级、整机级、release 模式不可逆的功能，不是"在 FAT 分区上加一层"这么简单。默认建议内部 FAT 也走同一套软件块加密，硬件 flash encryption 只作为可选生产变体。
5. **大文件不是 SD 卡自动解决的。** 当前固件把整个文件放在 PSRAM，`max_file` 受 PSRAM 限制。换 SD 卡只解决"存哪里"，不解决"单文件多大"或"传多久"。要传大文件，必须改成流式写入，App 也要改成流式读取和增量哈希。按 14.2 KiB/s 算，256 MB 要 5.2 小时，所以阶段 4 还要做 BLE 吞吐优化和断点续传。
6. **热插拔和回退需要存储管理器。** 卡拔出后要停 MSC、卸载 FAT、切内部卷、重新枚举 USB。这个状态机不在 Agent 的图里。
7. **IO 必须做成配置。** 所有 SD 引脚、卡检测引脚、总线宽度、时钟都进 Kconfig，并提供板级 profile 文件。代码里不出现具体 GPIO。
8. **SD 卡不能自动格式化。** 卡里可能是用户数据。只有 App 明确确认后才能格式化。内部存储分区可以自动重建，因为它是设备专用缓存。

推荐分两阶段交付：

| 阶段 | 内容 | 解决什么 |
|---|---|---|
| 第一阶段 | 存储抽象 + 内部/外部整卷 XTS 加密 + SD 启动选择 + 拔出回退 + 格式化命令 | 文件存到 SD，新写入的数据在卡上无明文，内部 FLASH 也有加密 |
| 第二阶段（必须） | 流式写入 + BLE 吞吐优化 + 断点续传 + App 流式读取/增量 SHA-256 | 单文件不再受 PSRAM 限制，传输速度可用，断开可续传 |

第一阶段的单文件上限仍是 `min(PSRAM 缓冲, 目标卷剩余空间)`。SuperMini 约 1.7 MB，8 MB PSRAM 板约 6 MB。这一点必须在文档和 UI 里写清楚，不能宣称"有 SD 卡就能传任意大文件"。

## 1. 需求与威胁模型

### 1.1 功能需求

| 编号 | 需求 | 验收方式 |
|---|---|---|
| F1 | 插入 microSD 时，BLE 传来的文件存到 SD 卡 | 目标机在 MSC 卷 `UPLOADS/` 看到文件，SHA-256 一致 |
| F2 | 拔出 SD 时，自动回退到内部 FLASH 卷 | 拔出后数秒内主机重新枚举，看到内部卷，设备可继续收发文件 |
| F3 | SD 卡上只有密文 | 直接读卡找不到 FAT 签名、文件名、文件内容 |
| F4 | 固件在 diskio 与 MSC 读回调中透明加解密 | FatFS 和主机都只看到普通 FAT32 只读盘 |
| F5 | SD 引脚可由用户配置 | 改 Kconfig 或板级 defaults 即可换 IO，不改代码 |
| F6 | 内部 FLASH 文件分区也加密 | 直接 dump `storage` 分区看不到文件名和内容 |
| F7 | 支持用户主动格式化 SD 卡 | App 二次确认后，旧数据不可恢复，新卷可用 |
| F8 | 卡上卷密钥不能脱离设备使用 | 把卡插到另一台设备，固件拒绝解密并要求格式化 |

### 1.2 威胁模型

| 角色 | 能力 | 目标 | 本方案 |
|---|---|---|---|
| 只拿到 SD 卡的人 | 可读、可复制、可改卡上任意扇区 | 读出用户传过的文件 | 卷密钥被设备主密钥包装，卡上无明文密钥，读不出 |
| 拿到设备的人 | 可拆 flash、可 dump 固件和 NVS | 读出 SD 卡与内部文件 | 主密钥在 NVS 明文时防不住。生产构建用 NVS 加密或 eFuse HMAC |
| 能运行代码的人 | 可在设备上执行任意固件 | 读出密钥 | 超出本方案范围。eFuse HMAC 可挡住直接读 key，挡不住合法固件调用 |
| 改卡的人 | 可翻转比特、换扇区、回滚整卡 | 破坏文件或伪造内容 | XTS 不提供数据完整性。头部有 GCM 认证。数据篡改只会导致损坏，不会泄漏明文 |

结论：本方案优先保证**机密性**。数据完整性只保护头部，不保护每个扇区。若以后需要防篡改，再增加按扇区或按簇的 MAC 表，见 5.6。

### 1.3 非目标

- 不支持把加密卡拿到 PC 上直接挂载。PC 只看到密文。
- 不支持跨设备共享同一张卡。卡与设备主密钥绑定。
- 不支持 exFAT。ESP-IDF FatFS 的 `FF_FS_EXFAT` 固定为 0，见 `components/fatfs/src/ffconf.h:282`。SDXC 卡首次使用会格式化成 FAT32。
- 不支持超大卡。`sdmmc_card_t.csd.capacity` 是 32 位有符号整数，驱动实际支持到约 1 TiB。FAT32 本身可到 2 TiB，但受这个字段限制。
- 默认格式化不擦除卡上原有的明文数据。需要彻底清除时用 `secure_erase`，见 5.9。
- 不默认开启 ESP-IDF flash encryption。原因见 5.7。

## 2. 现状与约束

### 2.1 现有 mscSpike 数据流

当前实现全部在 `firmware/components/mscSpike/mscSpike.cpp`：

| 位置 | 行为 |
|---|---|
| `:116-160` | 自定义 `ff_diskio_impl_t`，直接读写 `storage` 分区，4 KB 读改写缓存 |
| `:349-371` | 首次启动 `f_mkfs` 成 FAT16，生成 MBR 分区 |
| `:529-601` | BLE 文件先整文件放 PSRAM，`EndTransfer` 时断开 USB、写 `UPLOADS/`、重连 |
| `:917-954` | `tud_msc_read10_cb` 从 `storage` 分区直接读，没有加密 |
| `:605-705` | 启动时挂载、写测试文件、卸载，之后 MSC 回调直接读裸分区 |

关键点：FatFS 和 MSC 读的是同一份明文。加密层必须同时插入这两条路径，不能只改一条。

### 2.2 构建与运行环境

| 项目 | 现状 | 影响 |
|---|---|---|
| 目标芯片 | ESP32-S3 | 支持 SDMMC、AES 硬件加速、XTS-AES flash encryption |
| SuperMini | 4 MB flash + 2 MB quad PSRAM | 台架验证用，内部存储分区 2.4 MB |
| [ToothBridge 定制板](../hardware/ToothBridge/) | 16 MB flash，4-bit SDMMC 接线 | 引脚全部可配，见第 12 节。分区表用 16 MB 版 |
| ESP-IDF | 5.5.4 | SDMMC 支持 GPIO matrix，mbedTLS 有 XTS |
| FatFS | `CONFIG_FATFS_SECTOR_4096=y`，`FF_MIN_SS=512` | 512 B 扇区可以工作 |
| FatFS 卷数 | `CONFIG_FATFS_VOLUME_COUNT=2` | 内部 + SD 两个卷够用 |
| TinyUSB MSC | `CFG_TUD_MSC_EP_BUFSIZE=4096` | MSC 回调每次最多 4 KB |
| USB | ESP32-S3 全速 12 Mbps | MSC 读吞吐上限约 1 MB/s，20 MHz SD 足够 |
| BLE 文件吞吐 | 0.11.1 实测 14.2 KiB/s | 加密开销可以忽略 |

### 2.3 ESP-IDF 能力核对

| 能力 | 结论 | 依据 |
|---|---|---|
| SDMMC 任意 GPIO | 支持 | `sdmmc_host.h:60` 的 `sdmmc_slot_config_t` 有 clk/cmd/d0..d3 字段，`SOC_SDMMC_USE_GPIO_MATRIX=1` |
| SDMMC 默认频率 | 20 MHz，可配到 40 MHz | `sd_protocol_types.h:215`，`sdmmc_host.rst:118-127` |
| 卡容量 | `sdmmc_card_t.csd.capacity`，单位是扇区 | `sd_protocol_types.h:43` |
| FatFS 大卡 | `f_mkfs` 用 `FM_ANY` 可自动选 FAT16/FAT32 | `ff.c:6050` 起 |
| exFAT | 不支持，`FF_FS_EXFAT 0` | `ffconf.h:282` |
| AES-XTS | mbedTLS 有 `mbedtls_aes_crypt_xts` | `mbedtls/aes.h:340` |
| XTS 硬件加速 | 走 ESP AES ECB 硬件，逐块调用 | `port/aes/esp_aes_xts.c` |
| flash encryption | 支持 XTS-AES-128/256，分区可标记 `encrypted` | `soc_caps.h:531-534`，`flash-encryption.rst:893-914` |
| NVS 加密 | 支持 flash-encryption 方案和 HMAC eFuse 方案 | `nvs_encryption.rst:113-151` |
| HMAC 外设 | `esp_hmac_calculate()` 可用 | `esp_hmac.h:43` |

### 2.4 关键约束

1. **当前单文件上限由 PSRAM 决定。** `mscSpikeInit()` 分配 `psram_free - 256 KB`，上限 6 MB。SD 卡不会改变这个值，除非改成流式写入。
2. **FAT32 文件上限 4 GB。** 协议里的 `uint32 size` 也是 4 GB 上限。即使做流式，单文件也不能超过 4 GB - 1。
3. **MSC 是只读的。** 主机不能写卷。所有写入只来自 BLE。这简化了并发，但也意味着格式化、清空只能由 App 触发。
4. **卡拔出时 FatFS 可能正在写。** 必须能检测、放弃、切换，并防止半写状态被当作正常卷挂载。
5. **内部存储分区只有 2.4 MB（SuperMini）。** 回退卷只能放小文件。ToothBridge 定制板可以给更大的分区。
6. **GPIO3 和 GPIO46 是 strapping 引脚。** ToothBridge 定制板把 CLK 放在 GPIO46，把卡检测放在 GPIO3。上电瞬间的电平会影响启动模式或 JTAG 源选择，需要硬件确认。见 12.3。

## 3. Agent 规划评审

| 规划点 | 判断 | 说明 |
|---|---|---|
| 分层：FatFS → SecureBlockDevice → SD | 正确 | 加密放在 diskio 之下，FatFS 继续看明文 |
| 整卷加密，包括 FAT 表、目录、文件名 | 正确 | 只加密文件内容会泄漏文件名和大小 |
| MSC 读回调先读密文再解密 | 正确 | 主机看到普通只读 FAT32 |
| 头部放在卡尾，MSC 容量减去头部 | 可行 | 本文沿用。需要双副本、认证、序号，见 5.3 |
| "mscSpike 逻辑几乎不用改" | 不准确 | 存储后端、挂载/卸载、MSC 容量、格式化、热插拔都要改。大文件还要改 BLE 暂存模型 |
| 头部存"被包装的卷密钥" | 不完整 | 没写包装密钥从哪来。必须有设备主密钥，且主密钥不能明文放卡上 |
| 头部存 HMAC | 不完整 | 只认证头部的 HMAC 不保护数据扇区。本文用 AES-GCM 认证头部，数据完整性单列 |
| 内部 FLASH 加密 | 概念混淆 | ESP32-S3 的 flash encryption 是 eFuse/整机功能，不是分区内的软件层。两种方案要分开选 |
| 没有提到 IO 配置 | 缺口 | 所有 SD 引脚必须进 Kconfig |
| 没有提到热插拔/回退 | 缺口 | 需要卡检测、状态机、USB 重新枚举 |
| 没有提到大文件 | 缺口 | SD 不改变 PSRAM 整文件缓冲的上限 |
| 没有提到格式化策略 | 缺口 | 用户卡不能自动格式化，必须显式确认 |
| 没有提到性能/掉电 | 缺口 | XTS 吞吐、A/B 头部、dirty 标记都要设计 |

## 4. 目标架构

### 4.1 分层

```
App / BLE / Web
      │ 明文文件（BLE 分片）
      ▼
   mscSpike（BLE 暂存 + USB MSC 外观）
      │ FatFS API / MSC sector API
      ▼
 StorageManager（选卷、挂载、热插拔、格式化、容量）
      │
      ├── SecureBlockDevice（AES-256-XTS，按 512 B 扇区）
      │        │
      │        ├── SdBackend（SDMMC 4-bit，密文扇区）
      │        └── InternalBackend（esp_partition，密文扇区 + 4 KB 缓存）
      │
      └── KeyStore（主密钥：NVS / NVS 加密 / eFuse HMAC）
               │
               └── Volume header（卡尾 A/B 双副本，包装卷密钥）
```

主机侧：

```
目标机 → USB MSC READ(10) → mscSpike → StorageManager.readSectors()
       → SecureBlockDevice.decrypt() → 明文 512 B 扇区 → TinyUSB
```

FatFS 侧：

```
mscSpike / BLE → FatFS → diskio.read/write → SecureBlockDevice
             → SdBackend / InternalBackend
```

### 4.2 组件拆分

新增 `firmware/components/storage/`。下表列出本计划涉及的全部文件。

| 文件 | 职责 | 状态 |
|---|---|---|
| `BlockDevice.h` | 密文块设备接口 | 已实现 |
| `StorageError.h/.cpp` | 错误码与错误名。单独一个头，因为 `SdBackend` 要返回这些码而不该反过来包含 `StorageManager.h` | 已实现 |
| `StorageCrypto.h` | `XtsCipher`、`KeyWrapper` 接口与密钥常量 | 已实现 |
| `VolumeHeader.h/.cpp` | 头部序列化、A/B 读写、GCM 包装/解包、序号选择 | 已实现 |
| `SecureBlockDevice.h/.cpp` | XTS 加解密、扇区 I/O、卷密钥生命周期。下文简称 SBD | 已实现 |
| `MbedTlsCrypto.h/.cpp` | mbedTLS / 硬件 AES 实现 | 已实现 |
| `StorageCryptoSelfTest.h/.cpp` | 开机自检，用同一组向量验证设备侧密码学 | 已实现 |
| `CardWatcher.h/.cpp` | 卡检测去抖。调用方给电平和单调时钟，它只报告稳定后的插入/拔出 | 已实现 |
| `StorageManager.h/.cpp` | 选卷、挂载/卸载、格式化、容量、卡电平与格式化结论。热插拔的切换策略在 `mscSpike` 的存储轮询里 | 已实现（内部卷 + SD 启动选择、热插拔入口、格式化与安全擦除） |
| `KeyStore.h/.cpp` | 主密钥读取/生成。NVS 明文与 eFuse HMAC 两种来源，阶段 5 完成 | 已实现 |
| `SdBackend.h/.cpp` | SDMMC host/card 初始化、读扇区、写扇区、卡信息 | 已实现 |
| `InternalBackend.h/.cpp` | 4 KB 读改写、裸头部读写。底层是可注入的 `FlashRegion` | 已实现 |
| `PartitionFlashRegion.h/.cpp` | `FlashRegion` 的 esp_partition 实现（仅固件） | 已实现 |
| `StorageManagerDevice.h/.cpp` | 设备版平台注入：`storage` 分区、mbedTLS、KeyStore、SDMMC 与卡检测引脚 | 已实现 |
| `StorageConfig.h` | 从 sdkconfig 读取引脚和选项，编译期校验 | 已实现 |

`BlockDevice`、`StorageCrypto`、`VolumeHeader`、`SecureBlockDevice`、`InternalBackend`、`SdBackend` 都不依赖 IDF，可以在主机上编译测试。`SdBackend` 通过 `SdCardOps` 的函数指针拿卡，设备侧由 `StorageManagerDevice.cpp` 填 SDMMC 实现，主机侧由内存卡替换。`KeyStore` 的逻辑也是平台中立的，但它经 Arduino 的 `Preferences` 读 NVS、用 `toothRngFill()` 取熵、用 `ESP_LOGx` 输出日志，所以主机侧靠 `tools/host_tests/stubs/` 里的内存实现替换这三个头，跑的是同一份 `KeyStore.cpp`。`tools/test_storage.sh` 用 OpenSSL、一块假 NOR flash 和内存版 `Preferences` 实现同一组接口，把同一份核心源码原生跑一遍。只有 `MbedTlsCrypto`、`PartitionFlashRegion` 与 `StorageCryptoSelfTest` 是设备专用（无主机替代）。

`mscSpike` 保留：

- USB MSC 回调（inquiry/capacity/read/test unit ready/writable）
- BLE 文件暂存与 `FILE_*` 处理
- USB 断开/重连
- `UPLOADS/` 文件写入、清空

`mscSpike` 不再直接碰 `esp_partition` 和 SDMMC。盘符和路径集中在一处：`mscSpikeDiskio.cpp` 注册 diskio、持有 pdrv 与 `"<n>:"`，其余文件通过 `mscdisk::Path()` 拼路径；容量和剩余空间只向 `StorageManager` 要，不在别处缓存第二份。

`mscSpike` 的源文件按职责拆开，避免一个文件同时承担卷生命周期、FatFS 接线和测试夹具。跨文件的共享状态和内部函数声明在 `mscSpikeInternal.h`：

| 文件 | 职责 |
|---|---|
| `mscSpike.cpp` | 启动流程、事件回调与日志会话前缀、HID-only 构建的桩 |
| `mscSpikeStorage.cpp` | 卷打开与重建、卡事件、格式化请求、`mscSpikeStoragePoll()` |
| `mscSpikeTransfer.cpp` | BLE 暂存、`UPLOADS/` 写盘、`FILE_CAPS` |
| `mscSpikeMsc.cpp` | TinyUSB MSC 回调 |
| `mscSpikeDiskio.cpp` | diskio 驱动、pdrv 与盘符、`Path()`、`GET_SECTOR_COUNT` |
| `mscSpikeTestFiles.cpp` | 首次建卷时写入的兼容性测试文件 |

**启动顺序不能换。** diskio 必须在 `open()` / `format()` 之前注册：

```
自检 → ff_diskio_get_drive + setDrive + ff_diskio_register
     → StorageManager::open() →（必要时）format() → f_mount()
```

`format()` 在内部同步调用 `f_mkfs`，而 `f_mkfs` 会经 diskio 问 `GET_SECTOR_COUNT`。驱动没注册时 IDF 的 `ff_diskio_*` 会解引用 `s_impls[]` 里的空槽；`GET_SECTOR_COUNT` 若返回 0，`f_mkfs` 直接 `FR_MKFS_ABORTED`。所以这两条也一并成立：

- `diskIoctl(GET_SECTOR_COUNT)` 返回 `StorageManager::volumeSectors()`，不读本地缓存；
- 卷几何在 `mkfs` 钩子执行前就已就位（`state()` 为 `kReady`），`storage_manager_test.cpp` 的 `testMkfsHookWritesThroughTheVolume` 钉住这一条。

### 4.3 建议 API

下面的签名是规划时的形态。实际签名以 `components/storage/include/storage/StorageManager.h` 为准，阶段 3 的增补见本节末尾。

```cpp
enum class StorageBackend { kNone, kInternal, kSd };
enum class StorageState { kAbsent, kReady, kNeedsFormat, kForeign, kError };
enum class StorageTarget { kActive, kInternal, kSd };

struct StorageStatus {
  StorageBackend backend;
  StorageState state;
  bool sd_present;
  StorageState sd_state;   // 最近一次卡探测/格式化的结论，与 state 分开
  bool encrypted;
  uint32_t volume_sectors;
  uint64_t total_bytes;
  uint64_t free_bytes;
  uint64_t max_file;
};

class StorageManager {
 public:
  esp_err_t init();
  void start();                           // 启动卡检测任务，必须在 tudsetup() 之后
  StorageStatus status() const;
  uint32_t volumeSectors() const;
  const char* drive() const;              // "0:"
  esp_err_t readSectors(uint32_t lba, void* buf, size_t count);
  esp_err_t writeSectors(uint32_t lba, const void* buf, size_t count);
  esp_err_t format(StorageTarget target, bool confirmed);
  void setVolumeChangedCallback(VolumeChangedCallback cb);
};
```

阶段 2 已实现 `open` / `close` / `status` / `readSectors` / `writeSectors` / `flush` / `format`。阶段 3 没有把任务放进 `StorageManager`：卡电平、去抖和切换策略依赖传输状态和 USB，这些只有 `mscSpike` 知道。manager 只增加 `hasCardDetect()`、`cardPresent()`、`waitForCardEvent()`、`noteCardPresence()`、`noteSdState()`、`supportsSecureErase()`、`tryStatus()`（不阻塞的 `status()`，格式化期间供 FILE_CAPS 使用），以及 `format(..., secure_erase)`；`StorageStatus` 多一个 `supports_secure_erase` 字段，免得调用方为能力位再取一次锁。

`SecureBlockDevice` 只暴露 `readSectors/writeSectors`。头部读写不经过 SBD，直接落在 backend 上。目前 `VolumeHeaderStore` 用的是普通 `read/write/sync`：每个副本写一个 512 B 扇区，走 `InternalBackend` 的 4 KB 缓存。`rawRead/rawWrite` 已经提供（由 `StorageManager` 的格式化、重建路径使用），把头部也改成裸接口是后续步骤。裸写入在动任何块之前先 flush 4 KB 数据缓存并失效缓存，避免丢掉还没写入介质的卷扇区，也避免失败后用陈旧缓存重建块。

### 4.4 读、写、格式化、切换

**启动：**

```
mscSpikeInit()
  → storage.init()
      → keystore.loadMasterKey()
      → if SD enabled: sd.probe()
          → header valid: mount SD
          → absent/invalid: open internal, mount internal
      → if SD disabled: open internal, mount internal
      → create UPLOADS/
  → mscSpike 记录 drive、容量、caps
tudsetup() 枚举 USB
  → storage.start() 启动卡检测任务
```

阶段 2 的实际顺序（`mscSpike.cpp` 的 `mscSpikeInit`，diskio 先于任何卷操作）：

```
自检 runCryptoSelfTest()            → 失败则整机不挂载、不格式化
mscdisk::bind(manager)              → ff_diskio_get_drive + setDrive + register
[TOOTHBRIDGE_SD_FORMAT_ON_BOOT] format(kSd)  → 台架建卷，失败只输出日志
bringUpVolume()                     → open(kActive)，必要时 format 内部卷，然后挂载
createTestFiles() / UPLOADS/        → 测试文件只写内部卷
updateFreeBytes() → setFreeBytes()  → 供 FILE_CAPS 与 max_file
f_mount(nullptr) + flush()          → MSC 之后只经 manager 读
tudsetup() 枚举 USB
```

`open(kActive)` 先试 SD：卡检测引脚说有卡（或没配检测引脚）时调用 `SdBackend::init()`，卷头能读且能解开就用卡。无卡、卷头缺失、卷属于别的设备、初始化失败都回退内部卷，卡的结论留在 `status().sd_state`。

`bringUpVolume()` 是唯一决定"要不要重建"的地方：`kNoVolume` / `kNeedsFormat` / `kForeign` 且后端是内部卷时重建，`kNoMedium` / `kIo` / `kCrypto` 只报告并停在 not-ready。**SD 卷从不在这里格式化**，包括卷头有效但 FAT 挂不上的情况：启动路径改开内部卷并输出日志，格式化必须等 App 确认。

卡检测在阶段 3 实现，见 `mscSpikeStorageInit()` 和 `mscSpikeStoragePoll()`。数据路径上的 `open()` 仍然每次读一次 CD 电平，所以轮询和启动路径对“卡在不在”的结论一致。

**BLE 写文件（第一阶段，整文件 PSRAM）：**

```
BEGIN → 收到分片，写 PSRAM，增量 SHA-256
END → 校验 SHA → tud_disconnect()
    → f_open(tmp) / f_write / f_sync / f_close / f_rename
    → StorageManager.flush()
    → tud_connect()
```

`StorageManager` 启动后保持 FatFS 挂载。MSC 读直接走 SBD，不经过 FatFS。文件写入只发生在 USB 断开期间，所以两边不会并发。写完后必须 flush 内部 4 KB 缓存再连 USB，否则主机可能读到旧扇区。

**MSC 读：**

```
READ(10) → s_ready? → range check against volume_sectors
         → storage.tryReadSectors(lba, buf, count)
         → SBD: 读密文到内部 bounce → XTS 解密 → 复制给 TinyUSB
```

`offset != 0` 或 `bufsize` 不是 512 的整数倍时，先读整扇区到 bounce，再按 offset 切片。保留当前 `tud_msc_read10_cb` 的这个安全路径。

MSC 用 `tryReadSectors()` 而不是 `readSectors()`：格式化在持有 manager 锁的情况下跑完整个 `f_mkfs`，阻塞读会让 TinyUSB 任务（以及 HID）停上几分钟。拿不到锁时直接回 NOT READY，主机重试。FatFS 的 diskio 仍用阻塞的 `readSectors()`，因为 `f_mkfs` 在持有递归锁的同一个任务里调用它。

**卡切换：**

```
CD 中断/去抖 → storage task
  → 若正在传输：abort，回 FILE_ERROR
  → s_ready = false
  → tud_disconnect()
  → f_mount(NULL) + flush
  → 卸载当前 backend
  → 初始化目标 backend + header + mount
  → s_ready = true
  → tud_connect()
```

## 5. 卷格式与加密

### 5.1 磁盘布局

采用 Agent 建议的卡尾头部。容量关系：

```
N = backend 总扇区数（SD 卡 CSD capacity，或内部 storage 分区大小 / 512）
H = 16 个保留扇区（8 KB）
volume_sectors = N - H
volume LBA 0..volume_sectors-1  →  物理 LBA 0..volume_sectors-1
header A = 物理 LBA N-H
header B = 物理 LBA N-H+8
header 区 = 物理 LBA N-H .. N-1
```

MSC 报告的容量是 `volume_sectors`，所以主机看不到头部。FatFS 的 `GET_SECTOR_COUNT` 也返回 `volume_sectors`。

内部存储分区大小是 4 KB 的整数倍，`N-H` 也是 4 KB 对齐。A 和 B 分别落在不同的 4 KB 擦除块，掉电时不会互相破坏。

### 5.2 扇区加密

| 项目 | 选择 | 理由 |
|---|---|---|
| 算法 | AES-256-XTS | 磁盘扇区加密标准，确定性、无需每扇区 IV 存储 |
| 数据单元 | 512 B | 与 MSC 和 FatFS 的扇区一致 |
| tweak | `volume_id[0..7] || lba_le64` | 包含卷 ID，防止同设备不同卷之间换扇区 |
| 密钥 | 每卷 64 B 随机 | AES-256-XTS 需要两个 256-bit 密钥 |
| 上下文 | 加密、解密各一个 `mbedtls_aes_xts_context` | 避免每次切换方向重新 setkey |

每个扇区独立加密。多扇区读写按扇区循环，不把连续扇区当成一个 XTS 数据单元。否则 FatFS 的单扇区改写会破坏相邻扇区。

实现注意：

- 读：密文读到内部 bounce 缓冲，XTS 解密后复制给调用方。MSC 的 4 KB 缓冲可以直接作为输出。
- 写：调用方缓冲先复制到 bounce 缓冲再加密，不修改 FatFS 的缓冲区。
- bounce 缓冲为 8 个扇区（4 KB），多扇区读写按 8 扇区分批。
- 所有 SBD 操作加互斥锁。卡切换时先拿锁，避免 MSC 回调和 FatFS 同时访问。
- 卸载时清掉卷密钥、bounce 缓冲和 XTS 上下文。

已实现于 `components/storage/src/SecureBlockDevice.cpp`。头部里的 `volume_id` 字段是 16 字节，但 tweak 只用前 8 字节（tweak 总共 16 字节，另一半留给 LBA）。后 8 字节仍然在 AAD 里被 GCM 认证，所以改 `volume_id` 的任一字节都会导致解包失败。

### 5.3 头部格式

每个副本固定 512 B，字段按小端序列化：

| 偏移 | 长度 | 字段 | 说明 |
|---:|---:|---|---|
| 0 | 8 | magic | `"TBSTOR01"` |
| 8 | 2 | version | 2 |
| 10 | 2 | header_bytes | 512 |
| 12 | 4 | seq | 单调递增，A/B 选新 |
| 16 | 2 | key_bytes | 64 |
| 18 | 2 | cipher | 1 = AES-256-XTS |
| 20 | 16 | volume_id | 随机，参与 XTS tweak |
| 36 | 4 | flags | bit0 dirty，bit1 formatting，bit2 数据未过软件 XTS |
| 40 | 16 | hkdf_salt | 随机，每卷固定 |
| 56 | 4 | volume_sectors | 格式化时的 FAT 卷扇区数 |
| 60 | 4 | staging_sectors | 格式化时预留的暂存区扇区数 |
| 64 | 12 | gcm_nonce | `le32(seq) \|\| 0`，由 seq 派生 |
| 76 | 64 | wrapped_key | AES-256-GCM 密文 |
| 140 | 16 | gcm_tag | GCM 标签 |
| 156 | 356 | reserved | 全 0，忽略 |

AAD 是偏移 0..75 的 76 字节，包含 magic、version、header_bytes、seq、key_bytes、cipher、volume_id、flags、hkdf_salt、volume_sectors、staging_sectors、gcm_nonce。GCM 同时认证 AAD 和 `wrapped_key`。攻击者改任一字段都会导致解包失败。

flags 的 bit2（`kHeaderFlagNoSoftwareXts`）表示这个卷的数据扇区没有经过软件 XTS：内部卷由 flash encryption 加密，或构建把 `TOOTHBRIDGE_STORAGE_ENCRYPT` 设为 n。旧卷没有这一位，按软件 XTS 处理。例外是这个位出现之前、由已经跳过软件 XTS 的构建写的卷（flashenc 内部卷，或 `TOOTHBRIDGE_STORAGE_ENCRYPT=n` 构建写的所有卷），它们会被判为需要格式化。`openVolumeLocked` 拿它与当前 backend 的期望比较，不一致就返回 `kStorageErrNeedsFormat`，不让 FatFS 去读另一层加密后的字节。

**布局字段是格式的一部分。** `volume_sectors` 与 `staging_sectors` 记录 FAT 卷和暂存区各占多少扇区。`StorageManager::openVolumeLocked()` 在挂载前把它们与本次构建算出的几何逐项比对，不相等就报“需要格式化”，既不挂载也不自动改写。FatFS 挂载时不比对 BPB 的总扇区数和设备容量，所以没有这个字段时，换过 `CONFIG_TOOTHBRIDGE_SD_STAGING_MB` 的卡会照常挂载，而暂存区的写入会覆盖旧卷尾部仍被 FAT 当作数据簇的扇区。

**version 从 1 升到 2 表示引入这两个字段。** 旧固件写的 v1 头部在 `DecodeHeader()` 阶段就被拒，表现为 `kNoVolume` → 需要格式化。以后改动布局规则必须同时升 version，否则旧卷会被按新几何挂载。

**nonce 由 seq 派生，不是随机值。** `gcm_nonce = le32(seq) || 8 个 0`。原因：GCM 的 nonce 在同一个 KEK 下必须唯一。同一卷的 `hkdf_salt` 是固定的，所以 KEK 也是固定的；如果 nonce 取随机值或由调用方提供，同一次 `store()` 写的 A/B 两份就会共用同一对 `(KEK, nonce)`，此时两份 `wrapped_key` 完全相同（两次一密），而 `tag_A ^ tag_B` 变成 GHASH 密钥 H 的低次多项式，攻击者拿到卡就能解出 H 并伪造任意 tag——AAD 保护的 `seq`/`flags`/`volume_id` 全部失效。

`seq` 由 `VolumeHeaderStore::store()` 保证严格递增，所以 nonce 也严格递增，不需要额外计数器。序列号用尽（`> UINT32_MAX - 2`）时 `store()` 返回失败而不是回绕，因为回绕会重用已落盘的 `(KEK, nonce)`；调用方此时只能重新格式化，而那会生成新的卷密钥。

密钥包装：

```
KEK = HKDF-SHA256(ikm = master_key, salt = hkdf_salt,
                  info = "ToothBridge storage KEK v1", len = 32)
wrapped_key || tag = AES-256-GCM(KEK, nonce = gcm_nonce,
                                 plaintext = volume_key,
                                 aad = header[0..75])
```

头部本身不加密。它不是用户数据，只含 magic、随机 ID、盐、nonce、包装后的密钥和标签，没有明文密钥、文件名或文件内容。卡上的用户数据区全部是密文。
### 5.4 密钥层级

```
生产：eFuse HMAC key（不可读）──HMAC-SHA256──┐
开发：NVS master key（32 B 随机）────────────┤
                                             ▼
                                       KEK (32 B)
                                             │ AES-256-GCM
                                             ▼
                              header.wrapped_key（64 B 卷密钥）
                                             │ AES-256-XTS
                                             ▼
                                  扇区密文（volume_id + LBA 作为 tweak）
```

每个卷（内部、每张 SD 卡）有独立卷密钥。设备主密钥只有一个。换卡不会复用卷密钥。

### 5.5 A/B 与掉电恢复

写入规则：

1. 读 A、B 两份，校验 magic、version、GCM 标签。
2. 两份都有效时选 `seq` 大的。一份有效时用有效的那份。
3. **读失败不等于无卷。** 如果两份都没通过认证，要先区分“介质读不到”（`kIoError`）和“数据本身不是本机卷头”（`kNoVolume` / `kAuthFailed`）。前者是总线或卡的问题，不能当作空卡去格式化——否则一张被拔掉或接触不良的用户卡会被当成新卡抹掉。`HeaderLoad` 为此有 `kIoError` 状态，`store()` 在拿到 `kIoError` 时也拒绝写入（猜 `seq` 会重发 `(KEK, nonce)`）。
4. 更新时先写 `seq` 较小的那份，再写另一份，`seq` 递增。写完读回校验。
5. 格式化时先写 `flags=FORMATTING` 的新头部，再 `f_mkfs`，最后写 `flags=FORMATTED` 的新头部。中途掉电时，下次启动看到 FORMATTING，不会把半格式化的卷当正常卷挂载。

格式化流程：

```
内部卷：擦除整个 storage 分区（头部也在分区尾部，先擦掉）
生成新 volume_id / volume_key
  → 写 A/B: flags=FORMATTING, seq+1/+2
  → f_mkfs（经 SBD 加密）
  → 写 A/B: flags=FORMATTED, seq+3/+4
  → 挂载
```

SD 卷不擦全卡，只覆盖头部和 FAT 元数据。旧数据没有新卷密钥，解不开。

如果 A 写成功、B 失败，A 的 seq 更大，启动时选 A。两份都写成功才认为格式完成。

dirty 标记：

- 开始写文件前，把 `flags |= DIRTY` 写回头部。
- `f_sync`、`f_close`、重命名完成后，清除 DIRTY。
- 启动时如果 DIRTY，先挂载。挂载失败就要求格式化。挂载成功则允许只读，并清理 `UPLOADS/*.TMP`。

dirty 标记会多两次头部写入。文件传输频率低，可以接受。只有 dirty 头部至少一份写入成功后，才开始写文件。两份都写失败时放弃本次传输。

### 5.6 完整性边界

AES-XTS 只提供机密性，不提供数据认证。攻击者可以：

- 翻转密文比特，导致对应明文块随机损坏。
- 交换两个扇区，导致 FAT 或文件内容错乱。
- 回滚整张卡到旧副本。

这些都不会泄漏明文，但会造成文件损坏。头部有 GCM 认证，攻击者不能替换卷密钥或元数据。

如果以后要求防篡改，增加按 16 KB 分组的 HMAC 表：

- 每 32 个数据扇区（16 KB）配 16 B HMAC-SHA256 截断。
- HMAC 表放在独立的保留区，不暴露给主机。
- 写一个扇区要重算整个 16 KB 组的 HMAC，需要读改写。
- 开销约 0.1%，但写入路径复杂，第一版不做。

### 5.7 内部 FLASH 的两种方案

**方案 A：同一套软件 SBD（默认推荐）**

- 内部 `storage` 分区头部在分区尾部，卷密钥由设备主密钥包装。
- 与 SD 共用代码、密钥层级、格式化流程。
- 可逆，不需要 eFuse，不影响 OTA、烧录、开发流程。
- 缺点：如果主密钥明文放 NVS，dump flash 的人能解出内部卷。
- 配合 NVS 加密或 eFuse HMAC 主密钥，可以挡住 flash dump。

**方案 B：ESP-IDF flash encryption（可选生产变体）**

- 打开 `CONFIG_SECURE_FLASH_ENC_ENABLED`，把 `storage` 分区在 CSV 里标记 `encrypted`。
- 首次启动时 bootloader 用 eFuse 里的 XTS-AES 密钥原地加密 bootloader、app、分区表和标记的分区。之后硬件透明解密。
- `esp_partition_read/write` 透明解密/加密，SBD 不再用于内部卷。
- 缺点：
  - eFuse 密钥一次性烧写，release 模式不可逆。
  - NVS 不会被 flash encryption 自动加密，需要单独开 NVS 加密。
  - 开发模式可以重刷，但安全性弱于 release。
  - 已有明文数据的分区首次启动会被原地加密，不能中途断电。
  - 与 SBD 同时开启会双重加密，必须二选一。
- 结论：不放进默认发布。作为独立 `sdkconfig.defaults.*_flashenc` 变体和文档，给明确知道后果的用户。

本计划第一阶段实现方案 A。方案 B 放到第五阶段的可选加固。

**写放大与擦除次数。** InternalBackend 要把 512 B 扇区写入 4 KB 擦除块，只能"读整块 → 改 → 擦 → 编程"。写满整块时跳过那次读；写不满一块时该块留在缓存里，直到下一个块被载入或调用 `sync()`。代价取决于工作负载：

- 顺序写整块（MSC 一次写 4 KB 就是这种）：每 8 个扇区一次擦除 + 一次编程。
- 交错写两个块（FatFS 每次写文件都先改 FAT 扇区再写数据扇区）：**每写 512 B 就要一次擦除**，8 倍写放大。

`tools/host_tests/storage_internal_backend_test.cpp` 用假 flash 数到过这两个数字：交错写 128 个扇区 = 128 次擦除 + 128 次编程；顺序写 64 个扇区 = 8 次擦除。4 KB 擦除是几十毫秒级，所以内部卷的写吞吐上限大致是"每个扇区一次擦除的时间"。第一阶段够用（BLE 侧只有 14.2 KiB/s），阶段 4 如果要提吞吐，先把缓存改成 2 块 write-back（多 4 KB RAM），再在真机上量一遍。

### 5.8 主密钥存储

| 方案 | 防"只偷卡" | 防"偷设备 + dump flash" | 防"设备上跑代码" | 成本 |
|---|---|---|---|---|
| NVS 明文 | 是 | 否 | 否 | 最低，开发默认 |
| NVS 加密（HMAC eFuse 方案） | 是 | 是 | 否 | 首次启动烧一个 eFuse key block |
| eFuse HMAC 派生 KEK | 是 | 是 | 否 | 需要预置 eFuse key，丢失不可恢复 |
| ATECC608B 数据槽 | 是 | 是 | 否 | 仅 V2 板有，槽位有限，本轮不做 |

开发默认用 NVS 明文，日志里明确打印警告。生产构建提供两种选择：

1. `CONFIG_NVS_ENCRYPTION=y` + `CONFIG_NVS_SEC_KEY_PROTECT_USING_HMAC=y`，主密钥 blob 存加密 NVS。首次启动自动生成并烧写 HMAC eFuse key。`CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID` 必须选一个未使用的 `BLOCK_KEYn`。
2. `CONFIG_TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC=y`，直接 `esp_hmac_calculate()` 派生 KEK，NVS 里不存主密钥。

主密钥和卷密钥都用 `toothRngFill()` 生成（软件构建取 ESP32 RNG，ATECC 构建取芯片 RNG）。`hkdf_salt` 每卷生成一次，之后固定。GCM nonce 不随机生成，由 `seq` 派生（见 5.3），由结构保证不复用。

**已实现的 KeyStore 行为**（`components/storage/src/KeyStore.cpp`，主机测试 `tools/host_tests/storage_keystore_test.cpp` 与 `storage_keystore_efuse_test.cpp`）：

| 场景 | 结果 |
|---|---|
| 首次启动，NVS 里没有命名空间 | 生成 32 B 主密钥，写入 `storage/masterkey`，读回比对通过后才返回 |
| 已有主密钥 | 从 NVS 读出，之后由实例缓存，不再访问 NVS |
| NVS 打不开 | 返回 `kReadFailed`，不生成、不覆盖，也不交出密钥 |
| 条目存在但长度不对，或 magic/version 不匹配 | 返回 `kReadFailed` / `kCorrupt`，不覆盖 |
| 写入失败或读回不一致 | 返回 `kWriteFailed`，不交出只在内存里的密钥 |
| NVS 分区只读（命名空间已存在） | 返回 `kWriteFailed`，不交出密钥 |
| RNG 返回全 0 | 返回 `kNoEntropy`，不落盘 |
| 调用方传空指针 | 返回 `kInvalidArgument`，不访问 NVS |
| eFuse HMAC 来源，block 未烧（purpose=USER）或 purpose 不是 HMAC_UP | 返回 `kHmacUnavailable`，不挂载任何卷 |
| eFuse HMAC 来源，purpose=HMAC_UP 但烧录的 key 为全 0 | 派生出的主密钥可被公开计算。读保护生效后固件无法检测，属 provisioning 错误 |
| eFuse HMAC 来源，反复调用 | 第一次派生后缓存，后续不再调 HMAC |
| eFuse HMAC 来源，HMAC 输出全 0 | 返回 `kNoEntropy`，不交出密钥 |

存储格式：`"TBMK"` + 2 B 版本 + 2 B 密钥长度 + 32 B 密钥，共 40 B。magic 和版本防止把别的工具或未来格式写的条目当成密钥。NVS 自带校验，没有再做一层校验和。

有两种情况在 NVS 里长得一样：命名空间不存在（首次启动）和 NVS 整个打不开。`nvs_open(NVS_READONLY)` 对两者都返回 `NOT_FOUND`。`ensureMasterKey()` 用一次写入模式打开来区分：能创建命名空间说明是真正的空盘，可以生成；仍然失败则报错。这次探测本身会写一条命名空间记录（NVS 在创建命名空间时落盘），但绝不写密钥：只有探测成功返回 `kNoKey` 之后 `generateLocked()` 才会写，所以“读失败”不会变成“换一把新密钥”。

`KeyStore` 因此只提供 `ensureMasterKey()`，没有“只在已存在时读取”的入口。这种入口无法区分上面两种情况，调用方拿到歧义的答案没有安全动作可做，只会在错误分支里生成新密钥。

**锁和「只生成一次」的关系。** 读取-生成-缓存整个过程在一把**进程级**互斥锁内完成（`KeyStore::mutex()`，不是对象成员），所以并发场景分两种都只生成一把密钥：两个任务同时调同一实例，以及两个不同实例各自发现 NVS 为空。后一种用每对象一把锁也能通过「同一实例并发」的测试，但会真的生成两把密钥、后写的覆盖先写的，于是先返回的那个调用方拿到的是重启后就不存在的密钥。

`testTwoInstancesGenerateOnce` 钉住这一条，而且是确定性的：它装一个“等第二个生成者”的 RNG 填充器，生成时最多等 150 ms。正确实现串行化生成，第二个调用者永远进不来，等到超时；把锁改回成员变量则每轮都会让两个调用者同时进生成、记下两次调用并失败。无需依赖调度器偶尔撞上那条毫秒级窗口。

随机源的测试钩子 `setRandomFillerForTest()` 只在定义了 `STORAGE_KEYSTORE_TEST_HOOKS` 时编译（只有 `tools/test_storage.sh` 定义），生产镜像里没有这个开关。

`StorageManager` 接进来时只用 `KeyStore::instance()`：另建实例不会出错，但会多一次 NVS 读、多一份主密钥副本，而且 `generated()` 只在真正生成密钥的那个实例上为真。

两种方案都会烧 eFuse，必须提供 provisioning 文档和恢复说明。eFuse key 丢失等于所有加密卷永久不可读。

**阶段 5 的选择：** 实现第 2 种，`TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC`。主密钥 = HMAC-SHA256(eFuse key, `ToothBridge storage master key v1`)，NVS 里不存密钥。第 1 种（NVS 加密）没有做单独的构建变体，但可以和 eFuse 方案叠加：`CONFIG_NVS_ENCRYPTION=y` 与 `CONFIG_NVS_SEC_KEY_PROTECT_USING_HMAC=y`，NVS 的 key block 用 `CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID` 另选一个，不要占主密钥的 block。NVS 加密与存储主密钥是两件事：前者保护 NVS 里的配对身份，后者保护卷密钥。provisioning 与恢复步骤见 `docs/STORAGE_PROVISIONING.md`。

切换主密钥存储方案会让已有卷无法解包。NVS 加密也要在设备首次部署时开启，已有 NVS 数据可能需要先迁移或重刷。升级前先导出文件，或接受重新格式化。

### 5.9 格式化与擦除

- **内部卷**：头部无效或主密钥不匹配时自动重建。内部卷是设备缓存，数据丢失可接受，但日志要写清楚。格式化前擦除整个 `storage` 分区，避免旧密文残留。
- **SD 卷**：绝不自动格式化。头部无效、主密钥不匹配、FAT 损坏时，状态置为 `kNeedsFormat` 或 `kForeign`，回退内部卷，App 显示提示。只有 `FileFormatRequest(confirm=true)` 才格式化。
- 格式化 SD 时生成新卷密钥，旧密钥被覆盖，旧密文不可恢复。
- **旧明文可能残留。** 如果这张卡以前是相机或电脑用的普通卡，数据区可能有明文文件。只写新的头部和 FAT 不会覆盖这些扇区。格式化不能宣称"整张卡从此只有密文"，除非先做安全擦除。
  - 默认格式化只保证**新写入**的数据是密文。App 的确认文案必须说明旧明文可能残留。
  - 提供 `secure_erase` 选项：格式化前调用 `sdmmc_erase_sectors(card, 0, capacity, SDMMC_ERASE_ARG)`，或全卡覆写。耗时取决于卡，App 要显示进度并放宽超时。
  - `SDMMC_DISCARD_ARG` 只告诉卡可以回收，不保证物理擦除，不能当作安全擦除。
  - 如果卡对 `ERASE` 也只在控制器内部标记，唯一可靠方式是全卡覆写。App 要如实说明，不能把"安全擦除"说成绝对保证。
  - 擦除后重新 `sdmmc_card_init()` 再写头部和 FAT，兼容对 erase 后状态敏感的卡。
- 格式化不能放在 BLE 包任务里。安全擦除可能跑几分钟，期间用进度通知或延长超时。执行格式化的任务要定期 yield，避免触发任务看门狗。阶段 3 的实际实现是在主任务轮询里执行（见阶段 3），因为主任务已有 16 KiB 内部栈，新建任务会挤压 hwUI。
- 格式化非活动卷（例如 SD 无效、当前在内部卷上，用户要格式化 SD）时，用临时 pdrv 和临时 `FATFS` 对象。`FF_VOLUMES=2` 提供第二个槽位。格式化完立即卸载，不打扰活动卷。
- 格式化期间暂停卡检测任务，忽略插拔事件。格式化完成后再恢复，避免中途切换卷。
- 格式化后写卷标 `TOOTHBRIDGE` 和 `UPLOADS/`。SD 上不写 256 KB 的兼容性测试文件，避免污染用户卡。内部卷保留现有测试文件。
- `mscSpikeInit` 的 README 检查要按后端分支。内部卷缺 README 时重建测试文件。SD 卷只保证 `UPLOADS/` 存在，可选写一个很小的 README。

## 6. SD 卡、热插拔与回退

### 6.1 SDMMC 初始化

```cpp
sdmmc_host_t host = SDMMC_HOST_DEFAULT();      // slot 1, 4-bit capable
host.max_freq_khz = CONFIG_TOOTHBRIDGE_SD_FREQ_KHZ;
host.flags &= ~SDMMC_HOST_FLAG_DDR;            // 只跑 SDR

sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
slot.clk = (gpio_num_t)CONFIG_TOOTHBRIDGE_SD_PIN_CLK;
slot.cmd = (gpio_num_t)CONFIG_TOOTHBRIDGE_SD_PIN_CMD;
slot.d0  = (gpio_num_t)CONFIG_TOOTHBRIDGE_SD_PIN_D0;
slot.d1  = (gpio_num_t)CONFIG_TOOTHBRIDGE_SD_PIN_D1;
slot.d2  = (gpio_num_t)CONFIG_TOOTHBRIDGE_SD_PIN_D2;
slot.d3  = (gpio_num_t)CONFIG_TOOTHBRIDGE_SD_PIN_D3;
slot.width = CONFIG_TOOTHBRIDGE_SD_BUS_WIDTH;
slot.cd = SDMMC_SLOT_NO_CD;                    // CD 由 StorageManager 自己管
slot.wp = SDMMC_SLOT_NO_WP;
slot.flags = 0;                                // 外部已有上拉
```

- 默认 20 MHz。40 MHz 需要更短的线和更好的信号完整性，只作为 Kconfig 可选值。
- 4-bit 模式需要 DAT0..DAT3 全部连接。1-bit 模式只接 CLK/CMD/D0，Kconfig 改成 1。
- `slot.cd` 不交给 SDMMC 驱动。卡检测 GPIO 由 StorageManager 单独配置，这样才能做热插拔和去抖。
- `slot.flags = 0` 是板级前提，不是默认值：CMD 和 DAT 线必须有外部上拉（参考接线见 12.1）。
  省掉上拉时改成 `SDMMC_SLOT_FLAG_INTERNAL_PULLUP`，否则典型的症状是卡能识别但读写随机失败。
- 初始化失败时不要重试到死循环。记录错误，回退内部卷。

### 6.2 卡检测

两种模式：

| 模式 | 条件 | 行为 |
|---|---|---|
| GPIO 中断 | `CONFIG_TOOTHBRIDGE_SD_CD_PIN >= 0` | 按 `TOOTHBRIDGE_SD_CD_PULL` 配置上拉/下拉，双边沿中断，100–200 ms 去抖，任务里确认电平后再等 100 ms 做 `sdmmc_card_init()` |
| 轮询 | CD 引脚为 -1 | 每 2 s 调一次 `sdmmc_get_status()`，连续 2 次失败视为拔出。插入需要重新 `sdmmc_card_init()`，开销较大。拔卡回退约 2–4 s |

TF-123 用 GPIO 中断：CD 引脚 IO3，G1 与 PIN4 VDD 组成常开开关，无卡低、插卡高。`CD_ACTIVE_LEVEL=1`，外部 10 kΩ 下拉到 GND。SuperMini 台架如果没有 CD 引脚，用轮询。

CD 极性做成 Kconfig：

```
CONFIG_TOOTHBRIDGE_SD_CD_ACTIVE_LEVEL=0  // 低电平 = 卡存在
CONFIG_TOOTHBRIDGE_SD_CD_ACTIVE_LEVEL=1  // 高电平 = 卡存在
```

TF-123 实测无卡低、插卡高，用 1。

`gpio_install_isr_service()` 可能已被 Arduino 或其他组件调用。返回 `ESP_ERR_INVALID_STATE` 时直接继续，不要重复安装。ISR 里只投递事件，去抖和切换放在任务里。

### 6.3 回退状态机

```
   boot → probe
           ├─ 卡有效 ──────────────► kSd
           └─ 无卡/无效 ───────────► kInternal

                 ┌──────────────┐   卡插入且卷有效   ┌──────────────┐
                 │  kInternal   │◄──────────────────│     kSd      │
                 └──────┬───────┘   卡拔出/错误      └──────┬───────┘
                        │                                 │
                        │ 卡存在但头部/FAT 无效            │
                        ▼                                 │
                 ┌──────────────┐                         │
                 │ kNeedsFormat │── 用户确认格式化 ────────┘
                 └──────────────┘
```

规则：

- 当前卷在 SD 上时，卡拔出立即中止传输，回 FILE_ERROR。轮询模式下拔出检测有 2–4 s 延迟，写操作可能先报错。
- 切换前 `s_ready=false`，MSC 回调返回 NOT READY。
- 切换后 `tud_disconnect()/tud_connect()`，让主机重新枚举容量。
- 卡插入时如果卷有效且没有进行中的传输，自动切到 SD。如果正在传输，等传输结束或下一次空闲再切。
- 卡存在但无效时留在内部卷，App 显示"SD 卡需要格式化"。
- 内部卷也没有时，MSC 不暴露卷，HID/BLE 继续工作。

### 6.4 错误处理

| 场景 | 行为 |
|---|---|
| 无卡或 SD 初始化失败 | 回退内部，状态 `kAbsent` 或 `kError` |
| 头部 GCM 校验失败 | 视为 foreign/损坏，不挂载，要求格式化 |
| FAT 挂载失败 | 内部卷自动重建，SD 要求格式化 |
| 卡在写文件时拔出 | 写调用返回错误，切换内部，FILE_ERROR。重插后检查暂存元数据，完整则允许续传，不完整则丢弃 |
| 卡在读 MSC 时拔出 | 返回 MEDIUM ERROR，切换内部，重新枚举 |
| 头部两份都坏 | 无卷。SD 要求格式化，内部自动重建 |
| 主密钥丢失 | 所有卷不可解。内部重建，SD 要求格式化 |
| 格式化中断电 | 头部 FORMATTING，下次要求重新格式化 |

### 6.5 容量与格式

- MSC 容量 = `volume_sectors * 512`，不含 8 KB 头部区。
- `f_getfree` 对大卡可能扫描 FAT，耗时。缓存结果，在文件写入/删除/格式化后刷新。不要每次 FILE_CAPS 都重新扫描。
- `f_mkfs` 参数：
  - 内部卷沿用当前做法：`opt.fmt = FM_FAT`，`opt.au_size = 512`，`opt.n_root = 512`。2.4 MB 卷保持 FAT16。卷小于约 2.1 MB 时 512 B 簇会落进 FAT12，需要把 `au_size` 提到 1 KB/2 KB。
  - SD 卷：`opt.fmt = FM_ANY`，`opt.n_fat = 2`，`opt.align = 1`，`opt.n_root = 512`（FAT12/16 用，FAT32 忽略），`opt.au_size = 0` 让 FatFS 自动选。FatFS 把簇大小限制在 128 个 512 B 扇区（64 KB）。exFAT 未启用，`FM_ANY` 只会落到 FAT16 或 FAT32。
- 结果：约 8 GB 以上的卡选 FAT32，小卡由 FatFS 选 FAT16。64 GB 卡用 32 KB 簇时约 2 M 个簇，单个 FAT 约 8 MB，双 FAT 约 16 MB。
- FAT32 单文件上限 4 GB - 1。协议 `uint32 size` 同上限。
- 卡容量上限受 `sdmmc_csd_t.capacity` 的 `int` 类型限制，约 1 TiB。测试卡不要超过这个范围。
- 格式化后写卷标 `f_setlabel("0:TOOTHBRIDGE")`，创建 `UPLOADS/`。

**32 位容量字段会溢出。** 当前 `MscSpikeCaps` 的 `total_bytes`、`free_bytes`、`max_file` 都是 `uint32_t`，`FILE_CAPS` 布局也用 32 位。64 GB 卡的总量超过 4 GiB，旧字段会截断或饱和。处理方式：

- 固件内部结构改成 `uint64_t`。
- `FILE_CAPS` 的 v1 前缀保持原布局。`free_bytes` 和 `total_bytes` 超过 4 GiB 时填 `UINT32_MAX`，表示"看扩展字段"。`max_file` 填实际值，超过 4 GiB 时封顶到 `UINT32_MAX`，避免旧 App 过度承诺。
- 在偏移 22 追加 v2 扩展：`free_bytes u64`、`max_file u64`、`total_bytes u64`、`backend u8`、`flags u8`，共 26 字节，总长 48 字节，仍在 `fileData` 的 64 字节上限内。
- 新 App 检查 `fd.length >= 48` 后读扩展。旧 App 继续读前 22 字节，显示饱和值，不会崩溃。
- `FILE_CAPS.protocol` 升到 2。

`flags` 位定义：

| 位 | 含义 |
|---:|---|
| 0 | 卷已加密 |
| 1 | SD 卡存在 |
| 2 | SD 需要格式化 |
| 3 | SD 是外来卷或密钥不匹配 |
| 4 | 支持流式大文件 |
| 5 | 支持安全擦除 |
| 6 | SD 卡头可读但文件系统挂不上 |
| 7 | 本构建接受格式化请求（`TOOTHBRIDGE_STORAGE_ALLOW_FORMAT_SD`） |

## 7. 大文件

### 7.1 现有上限

当前 `mscSpike` 的 `s_file_buf` 是整文件缓冲：

```
want = psram_free - 256 KB，上限 6 MB
max_file = min(buffer_bytes, free_bytes - 65536)
```

SuperMini 2 MB PSRAM 实际约 1.7 MB。8 MB PSRAM 板约 6 MB。SD 卡容量再大，`max_file` 也不会超过这个值。Agent 的"mscSpike 几乎不用改"在大文件场景下不成立。

### 7.2 方案 A：预留原始暂存区（推荐，先做）

在卷尾、头部之前预留 `S` 个扇区作为暂存区，不暴露给主机：

```
[ FAT 卷 volume_sectors ][ staging S 个扇区 ][ header 16 个扇区 ]
```

流程：

1. `FILE_BEGIN` 时检查 `staging_size >= file_size` 且 FAT 剩余空间 `>= file_size + margin`。
2. 分片到达时顺序写入暂存区，经 SBD 加密。PSRAM 只保留一个小缓冲。
3. `FILE_END` 时校验 SHA，断开 USB，从暂存区读出并写入 `UPLOADS/<name>`，重命名，清空暂存标记，重连 USB。
4. 失败或 `FILE_ABORT` 时丢弃暂存区，不影响 FAT。BLE 断开时保留暂存区，等待 resume。超过超时时间（例如 24 小时）或用户明确取消才丢弃。重启后暂存区元数据还在，App 可以查询并续传。

优点：

- 主机在整个传输期间看到的是稳定的旧卷。
- FAT 只在最后写入，不会出现半更新的目录。
- 掉电后暂存区可丢弃，FAT 不受影响。

缺点：

- 需要 `file_size + file_size` 的空间（暂存 + 目标文件）。
- 写入两次，SD 磨损翻倍。
- 最后拷贝大文件需要几十秒，App 的 `File store timeout` 要加长或增加进度通知。
- 拷贝期间 USB 断开，HID 短暂消失。这和现有 1 MB 传输的行为一致。

适合第一版大文件。暂存区大小做成 Kconfig（默认 256 MB，可按卡容量调）。`max_file` 取 `min(staging_size, free_bytes - margin, 4GB-1)`。

暂存区只在 SD 卷启用。内部 storage 只有约 12.94 MB，放不下 256 MB 暂存区，继续走 PSRAM 整文件路径。`FILE_CAPS` 的流式 bit 只在 SD 卷置 1，内部卷的 `max_file` 仍受 PSRAM 和内部剩余空间限制。

暂存区用同一卷密钥加密，tweak 用暂存区的物理 LBA。卷布局需要知道暂存区大小。**已实现：**头部 version 2 记录 `volume_sectors` 与 `staging_sectors`，两者都在 AAD 里（见 5.3）。换 `CONFIG_TOOTHBRIDGE_SD_STAGING_MB` 后旧卷挂载前就被判为布局不符，报“需要格式化”，不会把旧卷尾部当暂存区写。

### 7.3 方案 B：直接流式写 FAT（需要主机兼容性测试）

不预留暂存区，直接写目标文件。传输期间把 MSC 标为 NOT READY，但不 `tud_disconnect()`，这样 HID 不消失。`FILE_END` 时再断开/重连，强制主机重新挂载。

优点：

- 不需要双倍空间，不需要写两次。
- 单文件上限只受 FAT 剩余空间和 4 GB 限制。

风险：

- 主机对长时间 NOT READY 的反应因操作系统而异。Linux 的 `usb-storage` 可能重试或复位设备，复位会影响 HID。
- 主机可能缓存旧 FAT，重新枚举前读不到新文件。
- 卡拔出或掉电时，FAT 可能处于半写状态。需要 DIRTY 标记和临时文件恢复。
- BLE 断开回调只置 pause/abort 标志。流式暂存保留等待 resume，整文件 PSRAM 传输丢弃。不要在回调里关闭文件或释放 SHA 上下文，清理放在包任务或存储任务里，避免跨任务访问 FatFS 和 SHA 上下文。

结论：先在 SuperMini 上做原型，测试 Linux/Windows/macOS。如果主机稳定，方案 B 更优雅。否则用方案 A。

### 7.4 协议变更（第二阶段）

当前 `FileBeginPacket` 带 `sha256`，`FileEndPacket` 只有 `transferId`。流式发送时 App 不应该把整个文件读进内存再哈希。两个改法：

1. **SHA 移到 END。** `FileBeginPacket.sha256` 变可选，`FileEndPacket` 增加 `bytes sha256 = 3`，并在 `shared/toothpacket.options` 加 `toothpaste.FileEndPacket.sha256 max_size:32`。App 边读边算，END 时发摘要。固件增量算 SHA，END 校验。旧 App 仍可发 BEGIN SHA，固件兼容。
2. **App 预哈希两遍。** 先流式读一遍算 SHA，再读一遍发送。不改协议，但读盘两次。

推荐第 1 种。`FILE_CAPS.protocol` 在阶段 3 已经升到 2，阶段 4 用 `flags` 的 bit4 表示支持流式。

> 实际实现放弃了上面这条兼容分支。App 只随 FILE_END 发摘要，也不在 caps 不满足时退回旧行为；它直接要求固件 ≥ 0.17.0（`MIN_FIRMWARE_VERSION`）。旧固件在握手阶段就被拒，文件页提示升级。原因：退回旧行为需两套传输路径与两套超时，而 0.17.0 本身已要求重新格式化卡，升级门槛不再额外增加成本。

固件 API 相应调整：`mscSpikeBeginTransfer` 允许 `sha256 = nullptr`，`mscSpikeEndTransfer` 增加 `expected_sha` 参数。BEGIN 和 END 至少有一个 32 B 摘要。两者都有时都要匹配。

断点续传可以给 `FileBeginPacket` 加 `uint32 offset = 6`。`offset=0` 表示新传输，非 0 表示从暂存区已有 offset 继续。也可以新增独立的 `FileResumeRequest`，实现时二选一。

### 7.5 App 侧改动

- `web/src/context/BLEContext.tsx` 的 `file.arrayBuffer()` 改成按 4 MB 切片读取。单文件仍受 `FileBeginPacket.size` 的 `uint32` 限制，最大 4 GB - 1。
- 用增量 SHA-256。Web Crypto 不支持增量。仓库已有 `crypto-js`，可以用 `CryptoJS.algo.SHA256.create()`。也可以新增 `@noble/hashes` 直接依赖，后者更快。
- 大文件传输的 `waitForDone` 超时从 30 s 提高到可配置值。存储阶段增加进度通知（复用 `FILE_ACK` 的 status 或新增 `FILE_STORING`）。
- App 记录 transfer id、文件名、总大小和最后确认的 offset。BLE 重连后可以选择断点续传，而不是从 0 重发。
- UI 显示当前存储后端（SD/内部）、SD 需要格式化、传输期间目标盘不可用等状态。
- 格式化按钮必须二次确认，文案说明会永久删除卡上数据。

### 7.6 BLE 吞吐与断点续传

大文件不只是存储问题，还是链路时间问题。

- 0.11.1 实测 14.2 KiB/s。按这个速度，256 MB 约 5.2 小时，64 MB 约 1.3 小时。阶段 4 如果只做流式写入，实际体验仍然不可用。
- 当前瓶颈是每片一次 GATT 写 + 每 8 片一次 ACK，不是 BLE 链路上限。阶段 4 要同时做吞吐优化：
  - 加大在途窗口（`WRITE_WINDOW`）从 1 到 4–8。
  - 降低 ACK 频率，或改成按窗口确认。
  - 确认 MTU 517、2M PHY 在实际客户端上生效。
  - 目标先定 50 KiB/s，再按实测调整。
- 大文件必须支持断点续传，否则 BLE 在 90% 断开就重传几小时：
  - 暂存区元数据保存 transfer id、文件名哈希、总大小、已接收字节、CRC/HMAC。**不要明文存文件名**，只存 `name_hash`，App 在 resume 时重发文件名并校验。
  - 元数据用卷密钥派生的 HMAC 认证，防止有人改 offset/size。暂存数据本身由 XTS 加密，最终 SHA 会抓出篡改。
  - App 重连后带 `offset` 重新发 `FILE_BEGIN`，或新增 `FILE_RESUME` 查询。
  - 固件校验 id/name_hash/size，截断到 App 的 offset，继续接收。
  - SHA 可以在 resume 时重读暂存区重算，或定期把 SHA 中间状态持久化。先实现重算，简单可靠。
- 如果吞吐优化后仍达不到可用速度，要考虑换传输方式（Wi-Fi/串口/其他），这不是存储层能解决的。

## 8. Kconfig、分区与构建变体

### 8.1 Kconfig 选项

放在 `firmware/main/Kconfig.projbuild` 的新 menu `ToothBridge storage`。阶段 2 实现前九项和 `TOOTHBRIDGE_SD_FORMAT_ON_BOOT`，阶段 3 增加 `TOOTHBRIDGE_STORAGE_ALLOW_FORMAT_SD`。其余选项留给后续阶段：

| 选项 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `TOOTHBRIDGE_SD_ENABLE` | bool | n | 启用 microSD |
| `TOOTHBRIDGE_SD_PIN_CLK` | int | -1 | SDMMC CLK GPIO，-1 表示未配置 |
| `TOOTHBRIDGE_SD_PIN_CMD` | int | -1 | CMD |
| `TOOTHBRIDGE_SD_PIN_D0..D3` | int | -1 | 数据线 |
| `TOOTHBRIDGE_SD_BUS_WIDTH` | int | 4 | 1 或 4 |
| `TOOTHBRIDGE_SD_FREQ_KHZ` | int | 20000 | 400–40000 |
| `TOOTHBRIDGE_SD_CD_PIN` | int | -1 | 卡检测 GPIO，-1 关闭 |
| `TOOTHBRIDGE_SD_CD_ACTIVE_LEVEL` | int | 0 | 0 低有效，1 高有效 |
| `TOOTHBRIDGE_SD_CD_PULL` | int | 0 | 0 不配置，1 内部上拉，2 内部下拉。TF-123 用外部下拉，PULL=0；省掉外部电阻时用 2 |
| `TOOTHBRIDGE_STORAGE_ENCRYPT` | bool | y | 软件加密总开关。关闭后所有卷（包括 SD 卡）都以明文落盘，只用于调试。flash encryption 变体保持 y，内部卷按分区表跳过 XTS |
| `TOOTHBRIDGE_KEYSTORE` | choice | NVS | `TOOTHBRIDGE_KEYSTORE_NVS`（开发默认）/ `TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC`（生产） |
| `TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC_KEY_ID` | int | 0 | eFuse key block 编号 0–5，必须与烧录的 `BLOCK_KEYn` 一致 |
| `TOOTHBRIDGE_STORAGE_ALLOW_FORMAT_SD` | bool | y | 允许 App 触发 SD 格式化 |
| `TOOTHBRIDGE_SD_FORMAT_ON_BOOT` | bool | n | 台架专用，启动时格式化 SD，会清卡 |
| `TOOTHBRIDGE_SD_STAGING_MB` | int | 256 | 大文件暂存区大小，第二阶段使用。按卡容量和目标文件调整 |

`StorageConfig.h` 做编译期检查：

- CLK/CMD/D0 不能是 -1。
- 引脚不能重复。
- 启用 4-bit 时 D1/D2/D3 不能是 -1。
- 总线宽度只能是 1 或 4，频率在 400–40000 kHz。
- 注释里列出需要硬件评审的引脚：GPIO19/20（USB）、GPIO26–32（flash/PSRAM）、GPIO43/44（UART0）、GPIO33–37（octal PSRAM 型号）、GPIO0/3/45/46（strapping）。参考板的卡检测和 CLK 就在 strapping 引脚上，所以这条只写注释，不做编译失败。

### 8.2 板级 profile 示例

仓库已带 `sdkconfig.defaults.16mb_mbedtls_sd`，叠加在 `sdkconfig.defaults` 之上。引脚按原理图改这个文件，不改 C++：

```
CONFIG_TOOTHPASTE_MSC_SPIKE=y
CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y
CONFIG_ESPTOOLPY_FLASHSIZE="16MB"
CONFIG_PARTITION_TABLE_CUSTOM=y
CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_16mb_storage.csv"
CONFIG_PARTITION_TABLE_FILENAME="partitions_16mb_storage.csv"
CONFIG_TOOTHBRIDGE_SD_ENABLE=y
CONFIG_TOOTHBRIDGE_SD_PIN_CLK=46
CONFIG_TOOTHBRIDGE_SD_PIN_CMD=13
CONFIG_TOOTHBRIDGE_SD_PIN_D0=11
CONFIG_TOOTHBRIDGE_SD_PIN_D1=9
CONFIG_TOOTHBRIDGE_SD_PIN_D2=21
CONFIG_TOOTHBRIDGE_SD_PIN_D3=14
CONFIG_TOOTHBRIDGE_SD_BUS_WIDTH=4
CONFIG_TOOTHBRIDGE_SD_FREQ_KHZ=20000
# TF-123：G1 与 PIN4 VDD 组成常开开关，无卡低，插卡高，外部 10 kΩ 下拉
CONFIG_TOOTHBRIDGE_SD_CD_PIN=3
CONFIG_TOOTHBRIDGE_SD_CD_ACTIVE_LEVEL=1
CONFIG_TOOTHBRIDGE_SD_CD_PULL=0
```

这些值只是原理图对应的示例。换板时改这个文件，不改 C++。TF-123 用 GPIO 中断，CD 引脚 IO3，G1 加 10 kΩ 下拉到 GND，`CD_ACTIVE_LEVEL=1`。CLK 在 IO46。`PULL=0` 表示用外部下拉；省掉外部电阻时改成 `PULL=2` 打开内部下拉。

### 8.3 分区表

- SuperMini 继续用 `partitions_4mb_storage.csv`：1.5 MB app + 2.4 MB storage。
- ToothBridge 定制板是 16 MB flash，用 `partitions_16mb_storage.csv`：

```
# 16 MB flash, app 3 MB, internal storage ~12.94 MB
# Name,   Type, SubType, Offset,   Size,     Flags
nvs,      data, nvs,     0x9000,   0x6000,
phy_init, data, phy,     0xf000,   0x1000,
factory,  app,  factory, 0x10000,  0x300000,
storage,  data, fat,     0x310000, 0xCF0000,
```

`0x310000 + 0xCF0000 = 0x1000000`，正好到 16 MB 末尾。应用 3 MB 足够当前约 0.82 MB 的固件加上 SD/XTS 代码。内部存储约 12.94 MB，卡不在时也能回退存中等文件。如果以后要加 OTA，再从 storage 或 app 里划区域。

- 如果模块是 16 MB flash + 8 MB octal PSRAM（常见 N16R8），沿用基线 `sdkconfig.defaults` 的 octal PSRAM 配置，只覆盖 flash size 和分区表。
- 如果模块是 N16R2/R4（quad PSRAM），按 4 MB 变体的 `CONFIG_SPIRAM_MODE_QUAD` 配置改。PSRAM 模式选错会导致启动时找不到 PSRAM，文件缓冲分配失败。
- 8 MB ToothBridge 定制板用 `partitions_8mb_storage.csv`（app 3 MB + storage 约 4.94 MB）：

```
# Name,   Type, SubType, Offset,   Size,     Flags
nvs,      data, nvs,     0x9000,   0x6000,
phy_init, data, phy,     0xf000,   0x1000,
factory,  app,  factory, 0x10000,  0x300000,
storage,  data, fat,     0x310000, 0x4F0000,
```

`storage` 分区必须存在，否则卡拔出后没有回退卷。如果选择硬件 flash encryption 变体，`storage` 行加 `encrypted` 标记，并确认 bootloader 配置匹配。

### 8.4 构建与发布

- SuperMini 台架沿用三个 defaults 文件：`sdkconfig.defaults` + `sdkconfig.defaults.4mb_mbedtls_led48` + `sdkconfig.defaults.4mb_mbedtls_led48_msc`。
- ToothBridge 定制板变体：`sdkconfig.defaults.8mb_mbedtls_sd` / `sdkconfig.defaults.16mb_mbedtls_sd` 分别用于 8 MB 和 16 MB flash 版本，设置 flash size 和 `partitions_8mb_storage.csv` / `partitions_16mb_storage.csv`，并填入板级 SD 引脚。
- 生产加固变体叠加在 SD 变体上：`sdkconfig.defaults.8mb_mbedtls_sd_efuse` / `16mb_mbedtls_sd_efuse`（eFuse HMAC 主密钥）与 `sdkconfig.defaults.8mb_mbedtls_sd_flashenc` / `16mb_mbedtls_sd_flashenc`（flash encryption，`partitions_8mb_storage_flashenc.csv` / `partitions_16mb_storage_flashenc.csv`）。flash encryption 变体保持软件加密开启，内部卷因分区标记 `encrypted` 自动跳过 XTS，SD 卡继续用软件 XTS。两个加固变体不进入 Release 资产，只由 CI 编译并在部署时手工刷入。
- flash encryption 的 bootloader 约 0x8160 字节，超过默认 0x8000 间隔，所以该变体的分区表偏移是 0x9000，nvs 从 0x10000、app 从 0x20000 开始。合并镜像的命令与其他变体不同。
- `storage` 组件只在 `CONFIG_TOOTHPASTE_MSC_SPIKE=y` 时参与编译。HID-only 构建继续用 `mscSpike` 的桩，不把 SD/FatFS/XTS 代码带进来。
- `FIRMWARE_VERSION` 从 0.15.0 升到 0.16.0。`FILE_CAPS.protocol` 在阶段 3 升到 2，阶段 4 用 flags bit4 表示流式，不另升协议。
- 默认发布的变体不启用 SD 和 flash encryption，避免影响现有板子。
- 发布说明写清楚：哪个变体支持 SD、需要什么分区表、卡上数据与设备绑定、主密钥来源和恢复步骤。

## 9. 分阶段实施计划

### 阶段 0：调研与台架（1–2 天）

- 用 SuperMini + 3.3 V microSD 转接板验证 4-bit SDMMC 接线。线尽量短，先 20 MHz。
- 跑 `sdmmc_card_init`，打印 CID/CSD/容量/实际频率。
- 测顺序读、顺序写、XTS 加解密吞吐。确认 MSC 全速 USB 下 1 MB/s 是否够用。
- 头部布局已由 `tools/storage_vectors.py` 实现并验证（XTS 扇区往返、错 key 失败、扇区换 LBA 失败、A/B 头部单副本损坏恢复、GCM 篡改检测），板子到了以后用同一套向量做交叉验证。
- 确认卡座 CD 开关的常态和极性。

验收：能稳定读写一张 8/16 GB 卡，记录吞吐和错误率。

### 阶段 1：存储抽象 + 内部卷加密（3–5 天）

**已完成（2026-12）：全部代码。** 前七项与硬件无关，板子焊好之前就能验收；`StorageManager` 与 `mscSpike` 的接线能编译、主机测试通过，但真正跑起来需要一块烧好固件的板子。

| 交付 | 位置 | 验收 |
|---|---|---|
| `BlockDevice`、`XtsCipher`、`KeyWrapper` 接口 | `components/storage/include/storage/` | — |
| 卷头编码/解码、A/B 双副本、seq 选择、掉电恢复 | `src/VolumeHeader.cpp` | `tools/host_tests/storage_header_test.cpp` |
| 内部 flash 的 4 KB 读改写、裸头部读写、整分区擦除 | `src/InternalBackend.cpp` | `tools/host_tests/storage_internal_backend_test.cpp` |
| 扇区 XTS、tweak 构造、范围检查 | `src/SecureBlockDevice.cpp` | `tools/host_tests/storage_sbd_test.cpp` |
| 参考向量（Python `cryptography`，按本文 5.2/5.3 独立实现） | `tools/storage_vectors.py` → `CryptoVectors.h` | `tools/test_storage.sh` 检查生成结果未漂移 |
| mbedTLS / 硬件 AES 路径 | `src/MbedTlsCrypto.cpp` | 设备开机自检打印 `storage crypto self-test: pass` |
| 设备主密钥读取/生成（NVS 明文） | `src/KeyStore.cpp` | `tools/host_tests/storage_keystore_test.cpp` |
| 内部卷生命周期：打开、扇区 I/O、格式化、故障区分 | `src/StorageManager.cpp` | `tools/host_tests/storage_manager_test.cpp` |

头部、XTS 和密钥包装三方用同一份 `CryptoVectors.h`：主机侧用 OpenSSL 跑固件源码，设备侧用 mbedTLS 跑同一组向量，向量本身由 Python 独立实现生成。任一处偏离本文的布局都会失败。测试命令 `tools/test_storage.sh`，已接入 CI。

`StorageManager` 和 `mscSpike` 的接线也已完成，代码层面阶段 1 的全部条目都已就位。**设备侧验收未做**：`tools/verify_msc.sh`、dump `storage` 分区看明文、两次启动确认主密钥只生成一次，都要一块烧好固件的 SuperMini。

剩余步骤（都需要硬件）：

- 现有 `tools/verify_msc.sh` 全部通过。
- 直接 dump `storage` 分区，确认没有文件名/内容明文。
- 串口日志确认 `generated a device master key` 只在首次启动出现。

验收：不插 SD 时功能与当前固件一致，内部卷已加密。

### 阶段 2：SD 后端 + 启动选择（3–4 天）

**已完成（2026-12），主机侧和设备侧都已验证。** 固件变体都编译通过：不启用 SD 的 4 MB MSC 变体、HID-only 变体和启用 SD 的 16 MB 变体。`tools/test_storage.sh` 覆盖 SD 后端、启动选卷、回退和格式化确认。

| 交付 | 位置 | 验收 |
|---|---|---|
| SD 卡作为可注入的 `BlockDevice` | `SdBackend.h/.cpp` | `tools/host_tests/storage_sd_test.cpp` |
| 引脚与选项的编译期校验 | `StorageConfig.h` | 构建时 `static_assert` |
| 设备侧 SDMMC 初始化、扇区读写、卡检测电平 | `StorageManagerDevice.cpp` | 固件编译 |
| 启动选卷：卡可用则用卡，否则回退内部 | `StorageManager::open(kActive)` | 同上 |
| SD 卷无效时只报告，不自动格式化 | `StorageManager::open/format` | 同上 |
| 台架选项：启动时格式化 SD | `TOOTHBRIDGE_SD_FORMAT_ON_BOOT` | 固件编译（`=y` 与 `=n` 各编一次） |
| 8 MB / 16 MB 板的分区表与 defaults | `partitions_8mb_storage.csv` / `partitions_16mb_storage.csv`、`sdkconfig.defaults.8mb_mbedtls_sd` / `16mb_mbedtls_sd` | 8 MB / 16 MB 变体编译 |

**设备侧已验证（2026-12-13，16 MB 板 + 32 GB microSD）。** 接线是 TF-123 参考接法：CLK IO46、CMD IO13、D0/D1/D2/D3 IO11/IO9/IO21/IO14、CD IO3 高有效、外部 10 kΩ 下拉。

| 项 | 实测 |
|---|---|
| 插卡启动 | 串口 `SD volume ready: 62333936 sectors`（32 GB 卡减去 16 个头部扇区）；主机看到 29.7 GiB、FAT32、卷标 `TOOTHBRIDGE`、RO=1，根目录有 `UPLOADS/` |
| 主机只读 | `udisksctl` 以 `ro` 挂载，写文件报“只读文件系统” |
| 拔卡启动 | 回退内部卷 26,480 扇区（12.9 MiB），`tools/verify_msc.sh` 全部 PASS |
| 台架格式化 | `TOOTHBRIDGE_SD_FORMAT_ON_BOOT=y` 的固件输出 `SD volume formatted: 62333936 sectors`；随后正常固件直接打开同一张卡，不再格式化 |
| MSC 容量 | 62,333,936 × 512 B，与卡容量减 8 KB 头部区一致 |

上板时发现并修复两处实现问题：

- `f_mkfs` 结束后立即再调 `sdmmc_card_init()` 会在 `send_scr` 返回 `0xffffffff`，导致刚格式化好的卡被当成 I/O 错误。台架路径改为格式化成功后直接挂载刚建好的卷，正常启动仍然只初始化一次。
- SD 写入按时间限流让出 CPU（每 500 ms 一个 tick），避免长时间同步写饿死 idle 任务、触发任务看门狗。
  用时间而不是“每 N 个块”是因为调用方有 4 KB 和 8 KB 两种块大小，按次数计会让实际间隔随调用方变化；
  500 ms 一次在 100 Hz tick 下最多损失约 2% 吞吐，离默认 5 s 看门狗超时很远。

**调试日志会让卡变慢。** Debug 日志模式（`CONFIG_TOOTHPASTE_LOG_DEBUG`）下 SDMMC 驱动用 `ESP_EARLY_LOGV` 对每个 4 KB 读写打约 30 行日志，115200 波特率下格式化 32 GB 卡要几十秒，主机 udev/udisks 探测也会明显延迟。台架格式化固件用 `CONFIG_LOG_MAXIMUM_LEVEL_INFO` 编译；发布用的 SD 变体需要单独评估这个设置。

**INFO 固件的主机侧时间线（2026-12-13 实测）：** 固件从复位到 `MSC ready` 1.1 s，`f_getfree` 3 ms（FSInfo 有效，没有扫 FAT）。插拔 USB 后主机用约 1.3 s 完成复合设备枚举，`sda` 块设备再晚约 3.9 s，`sda1` 分区再晚约 2.8 s，文件系统属性在 0.1 s 后出现。文件管理器在等这段 udev/usb-storage 分区扫描；它不是固件存储路径的问题。32 GB 卷比内部卷明显慢，合计约 8.2 秒才能挂载。阶段 3 没有实现 MSC unit attention；如果实测发现主机保留旧分区表，再补上。启动枚举这段由主机控制。

**阶段 3 验收补测（2026-12-13）：**

- 直接读卡：安全擦除后从读卡器读原始扇区，100 MiB 处的已知明文标记读回全 0x00；头部 A/B 副本仍有 `TBSTOR01`。主机看到的 MSC 明文不能当密文判据。
- 通过 BLE 写 SD：128 KiB 与 64 KiB 文件写入后主机 SHA-256 一致。

验收：插卡启动看到 SD 卷，拔卡启动看到内部卷，两者都能被主机只读挂载。

### 阶段 3：热插拔、回退与格式化（3–5 天）

**已完成（2026-12-13），主机侧、编译与设备侧均已验证。**

| 交付 | 位置 | 验收 |
|---|---|---|
| 卡检测去抖 | `storage/CardWatcher.h/.cpp` | `tools/host_tests/storage_card_watcher_test.cpp` |
| GPIO 中断 + 主任务轮询 | `StorageManagerDevice.cpp`、`mscSpikeStorageInit()` / `mscSpikeStoragePoll()` | 固件编译（4 MB MSC、16 MB SD、16 MB 台架格式化） |
| 插拔切换、回退与 USB 重新枚举 | `mscSpikeStorage.cpp` 的 `mscSpikeStoragePoll()` / `switchVolumeNow()` | 主机侧状态机测试、固件编译 |
| SD 格式化与安全擦除 | `StorageManager::format(..., secure_erase)`、`SdBackend::erase()` | `storage_sd_test.cpp` |
| 协议入口 | `FileFormatRequest` (15)、`FILE_FORMATTED` (14)、`FILE_CAPS` v2 | `tools/test_storage.sh` + Web 单测 |
| App 入口 | `Files.tsx`、`caps.ts` | `npm run typecheck && npm test && npx vite build` |

**设备侧已验证（2026-12-13，16 MB 板 + 32 GB microSD）：**

> 下表的数字来自**加暂存区之前**的布局（卷头 version 1，无暂存区，
> `SD volume ready: 62333936 sectors`）。它们验证的是热插拔、格式化和安全擦除，这些行为没有变；
> 但卷扇区数和 `flags` 已经与 0.17.0 不同，不要把这里的数值当作当前格式的样例。
> 暂存区与卷头 version 2 的实测见「阶段 4」末尾。

| 项 | 实测 |
|---|---|
| 插卡启动 | `SD volume ready: 62333936 sectors`（卷扇区；卡容量 62333952 减 16 个头部扇区），seq=10；主机 29.7 GiB、FAT32、`TOOTHBRIDGE`、RO=1、根目录 `UPLOADS/` |
| `FILE_CAPS` v2 | 48 B：`protocol=2`、`backend=2`、`flags=0xA3`（加密、SD、支持安全擦除、允许格式化）；64 位总容量 31,914,975,232 B，空闲 31,906,988,032 B |
| 空闲拔卡 | `SD card removed` → `SD host released` → 内部卷；固件 0.65–0.80 s 完成切换，主机约 3 s 后看到 12.9 MiB 内部卷（USB 重新枚举） |
| 插回卡 | `SD card inserted` → `SD volume ready`（+200 ms）→ `active volume is now SD`（+801 ms），主机恢复 29.7 GiB |
| 无卡启动 | 内部卷 26,480 扇区（12.9 MiB），`tools/verify_msc.sh` 全部 PASS |
| App 普通格式化 | `format request finished: ok in 24213 ms`；新卷 `backend=2`、`flags=0xA3`；主机 29.7 GiB + `UPLOADS/`；BLE 64 KiB 写入 SHA-256 一致 |
| 传输中拔卡 | 4 MB 传输中拔卡：App 收到 `storage medium removed (code 3)`；固件 0.6 s 切内部卷；重插后新 64 KiB 传输 747 ms，SHA-256 一致 |
| 安全擦除 | 勾选安全擦除，25,742 ms 完成；100 MiB 处的明文标记擦除后读回全 0x00；头部 A/B 副本仍有 `TBSTOR01`；新卷 64 KiB 写入 SHA-256 一致 |
| 格式化中断电 | 普通与安全擦除各一次：启动 `SD volume was mid-format; rebuild required` + `SD card verdict: needs format`，主机只见内部卷，App 提供格式化入口 |
| 主机反应 | 格式化/擦除期间 `lsusb` 一直 `cafe:0001`；HID 只在结束后 `tud_disconnect()/connect()` 的 1 秒内短暂消失（`hidraw` 5→2→5）；没有 `usb-storage` 复位整机 |

**上板验收发现并修复：热插拔回来的卡无法初始化。** 拔卡后 SDMMC host/slot 仍保持初始化，CLK 继续输出；卡插回时 `sdmmc_card_init()` 在 `send_scr` 返回 `0xffffffff` 或超时，固件留在内部卷并置 flags bit6。修复：`SdCardOps` 增加可选的 `release`，`SdBackend` 在销毁和每次 `init()` 前调用；设备侧用 `sdmmc_host_deinit_slot()` / `sdmmc_host_deinit()` 停止总线并归还槽位引脚。修复后插回 200 ms 内初始化成功。主机测试 `testSdBackendReleasesTheHostAroundInit` 覆盖调用顺序。

实现细节与计划的差异：

- **`FILE_FORMATTED` 是 14，不是 13。** 13 已被 `HANDSHAKE_MTU_TOO_SMALL` 占用，protobuf 不能把两个含义放在同一个值上。
- **格式化期间保留 USB 枚举，只让 MSC 返回 NOT READY。** 计划里的“临时 pdrv + 不打扰活动卷”没有实现：活动卷在格式化开始时被释放，主机在格式化结束前读不到它。HID 一直可用，安全擦除跑几分钟也不会让键盘消失。格式结束后 `tud_disconnect()/tud_connect()` 让主机看到新容量。
- **卡轮询和格式化放在主任务，不新建 6 KiB 的 Storage 任务。** 计划要求格式化不阻塞 BLE 包任务，主任务本来就有 16 KiB 内部栈，满足这一点。单独建任务会和 hwUI 争最大内部块，重演 0.15.0 BOOT 键失效的预算问题。
- **没有检测引脚时不跟踪热插拔。** 存储轮询仍然存在并处理格式化请求，但插拔只在下次 `open()` 时被发现。计划 §6.2 的 `sdmmc_get_status` 轮询没有做。TF-123 有 CD 引脚，这条不影响参考板。
- **安全擦除只发 CMD38 `SDMMC_ERASE_ARG`，并分两段擦。** 顺序是：写 FORMATTING 头部 → 擦数据区 → 擦头部区 → 重新初始化卡 → 写新卷。计划里的单段全卡擦除在擦除中途断电时，头部区可能还是旧卷头，下次启动会挂载一个半擦除的卷。分两段后，任何时刻断电都只会看到 FORMATTING 标记或没有头部，下次要求重新格式化。没有全卡覆写作为备用手段，App 文案写明“部分卡只标记块”。
- **`flags` 多出两位。** 计划里的位 1–3 只有“存在 / 需要格式化 / 外来卷”：bit 6（SD 文件系统错误）用来区分“卡刚插入、正在等切换”和“卡头可读但 FAT 挂不上”；bit 7（本构建允许格式化）让禁用了 `TOOTHBRIDGE_STORAGE_ALLOW_FORMAT_SD` 的 kiosk 构建不显示一个永远被拒的入口。

验收：拔卡后 5 s 内主机看到内部卷，插回后恢复 SD 卷。卡上无明文。格式化需要确认。

**仍未验证或未覆盖：**

- 全卡 `strings` 扫描（32 GB）没有跑完，用 100 MiB 定向扇区检查代替；结论只覆盖该扇区，不能排除卡内其他位置残留。
- 安全擦除的总耗时见上表（25.7 s，含重新初始化卡、写新卷、挂载和 USB 重新枚举）；读回被擦扇区为 0x00。其他卡是否只做块标记、以及几分钟级擦除时主机的行为，仍需换卡复测。
- 主机侧只测了 Linux（`usb-storage` + udev）；Windows/macOS 的枚举和 NOT READY 行为未测。
- 大文件吞吐、断点续传属于阶段 4，不在本次验收范围。

### 阶段 4：大文件流式与吞吐（8–12 天，必须）

用户已确认需要大文件，这一阶段不是可选。

- 先做方案 A（原始暂存区），保证主机在整个传输期间看到稳定旧卷。
- 方案 B（直接流式写 FAT + MSC NOT READY）作为后续优化，先在 Linux/Windows/macOS 上测主机行为。
- 固件增加流式写接口，暂存区或 MSC NOT READY 路径。
- 协议在 END 增加 SHA-256，`FILE_CAPS.flags` 的 bit4 置 1。
- Web 改成切片读取、增量 SHA、进度和超时。
- 做 BLE 吞吐优化：加大在途窗口、降低 ACK 频率、确认 MTU/PHY。目标 ≥ 50 KiB/s。
- 做断点续传：暂存区保留 transfer id/offset，App 重连后续传。
- 测试 16 MB / 64 MB 文件（64 MB 在 50 KiB/s 下约 22 分钟），主机 SHA 一致，浏览器内存不随文件大小线性增长。256 MB 作为设计上限，实测按时间安排。暂存区大小按 16 MB 板的 SD 容量配置，默认 256 MB。

验收：64 MB 实测成功，吞吐 ≥ 50 KiB/s，断点续传可用。PSRAM 占用保持在小缓冲水平。协议上限仍是 4 GB - 1。

**已完成（2026-12-14），主机侧与设备侧均已验证。** 采用方案 A（卷尾暂存区），不做方案 B。

| 交付 | 位置 | 验收 |
|---|---|---|
| 暂存区几何（卷 / 暂存区 / 卷头三段） | `storage/VolumeHeader.h` 的 `StagingSectors` / `VolumeSectors` | `tools/host_tests/storage_sd_test.cpp` |
| 布局记录在卷头（version 2，AAD 覆盖），旧卡报“需要格式化” | `VolumeGeometry`、`StorageManager::openVolumeLocked` | `storage_header_test.cpp`、`storage_sd_test.cpp` + 设备侧 |
| 暂存日志（id、大小、已落盘字节、文件名哈希、CRC-32） | `storage/StagingArea.h/.cpp` | 同上 |
| 续传判定（无日志 / 不匹配 / offset 超前 / 接受） | `storage::CheckResume` | `storage_sd_test.cpp` |
| XTS 视图可绑定任意物理扇区段 | `SecureBlockDevice::begin(..., first_sector, sector_count)` | `storage_sbd_test.cpp` |
| 暂存区读写（AES-XTS，tweak 用物理 LBA） | `StorageManager::stagingRead/stagingWrite/stagingSync` | 同上 |
| 流式接收、END 复制并同时校验 SHA-256 | `mscSpikeTransfer.cpp` | 设备侧，见下表 |
| 断点续传（BEGIN 带 offset，日志校验 id/大小/文件名哈希） | `mscSpikeBeginTransfer`、`mscSpikeCheckpointTransfer` | 设备侧 |
| App 侧分块读取、增量 SHA-256、自动续传 | `web/src/services/fileTransfer/sha256.ts`、`BLEContext.tsx` | `npm test` + `npx vite build` |
| 协议：BEGIN 可省 sha，END 带 sha，BEGIN 带 offset，Caps 请求带 streaming | `shared/toothpacket.proto` | 固件/前端生成代码 + 设备侧 |
| 协议：App 只随 END 发摘要，并要求固件 0.17.0 | `MIN_FIRMWARE_VERSION`、`BLEContext.tsx` | `npm test` + 设备侧 |
| 连接参数请求 7.5–15 ms（延迟 1.5 s、最多 3 次） | `ble.cpp` | 设备侧 |
| 台架工具：`--stop-after` / `--resume-tid` / `--resume-offset` | `tools/ble_file_probe.py` | 设备侧 |

**设备侧实测（2026-12-14，16 MB 板 + 32 GB microSD，INFO 日志）**

| 项 | 实测 |
|---|---|
| 卷几何 | 卡 62,333,952 扇区 − 16 头部 − 524,288 暂存 = 61,809,648 扇区（29.47 GiB），FAT32，32 KB 簇 |
| 连接间隔 | 45 ms → **15 ms**（1.5 s 后请求，第 1 次被接受） |
| 64 MB 发送 | 1228.9 s，**53.3 KiB/s** |
| 64 MB 落盘（暂存区 → FAT） | 365 s（约 180 KiB/s） |
| 64 MB SHA-256 | PASS（`f7213b1f…`） |
| 16 MB 发送 / 落盘 | 306.5 s，53.5 KiB/s / 107.7 s |
| 断点续传 | 发到 8,386,560 B 断开，重连后从该 offset 续完，SHA PASS |
| 旧客户端（sha 在 BEGIN） | 1 MB，53.9 KiB/s，SHA PASS。固件仍接受这种形状，但 App 0.17.0 起只随 END 发并拒绝 <0.17.0 的固件 |
| 内部卷（PSRAM 路径） | 256 KB，71.1 KiB/s，SHA PASS |
| 主机 | `verify_msc.sh`：RO=1、只读挂载、写被拒、`UPLOADS/` 存在 |
| FILE_CLEAR | 在暂存卷上成功，`UPLOADS/` 清空 |

**实现细节与计划的差异**

- **暂存区大小写入卷头（头部 version 2）并纳入 AAD。** 换 `CONFIG_TOOTHBRIDGE_SD_STAGING_MB`（包括 0 与非 0 互换）后旧卷挂不上：固件在挂载前比对卷头记录的 `volume_sectors` / `staging_sectors`，不等就报“需要格式化”，不自动改写。旧固件写的 v1 头部在解码阶段就被拒绝，表现相同。默认 256 MiB，超过卡容量一半时按一半算。
- **暂存日志用 CRC-32，不用 HMAC。** 日志和暂存数据都在 XTS 范围内，卡上只有密文。改动 offset/size 只能让续传落到错误的字节上，最终 SHA-256 会拒绝，不会泄漏明文。XTS 本身不提供数据完整性（5.6 节），单独给日志加 HMAC 不改变这个边界。
- **续传 offset 放在 `FileBeginPacket.offset`，没有新增 `FILE_RESUME`。** 计划里两种做法二选一。
- **吞吐靠连接参数，不靠加大写窗口。** 分片必须按 offset 顺序到达，加大在途写窗口会让并发写乱序。实测把连接间隔从 45 ms 降到 15 ms 就达到 53.3 KiB/s。ACK 仍是每 8 片一次。
- **`FILE_CAPS` 长度不变（48 B），新增 `FileCapsRequest.streaming`。** 只有声明支持暂存的客户端才拿到暂存区大小的 `maxFile`。旧客户端继续看到 PSRAM 上限，它的固定 30 s 超时不会因为卡大而失效。
- **正常 SD 变体固定 INFO 日志。** 原先继承基线的 VERBOSE：SDMMC 每 4 KB 打约 30 行，套件 2 握手期间 NimBLE 通知分配失败（`Malloc failed`、GATT rc=6），BOARD_SIG 分片丢失，握手失败。台架格式化变体本来就用 INFO。
- **上板发现并修复：XTS 视图的物理地址。** `SecureBlockDevice` 原来用 `first_sector + lba` 算 tweak，却用 `lba` 读写介质，暂存区的第一个扇区覆盖了卷的 MBR。`storage_sbd_test.cpp` 的 `testRegionViewAddressesTheMedium` 和 `storage_sd_test.cpp` 的卷快照断言钉住这一点。

仍未覆盖：App 本体的 64 MB 计时（本次是 `ble_file_probe.py` 路径）；Windows/macOS；暂存区 256 MB 上限的满额写入。

**卷头 version 2 的设备侧验证（2026-12-14）。** 在 16 MB 板 + 32 GB 卡上刷入 0.17.0：

- `storage crypto self-test: pass`：新的 v2 测试向量（含布局字段的 AAD）在 mbedTLS 上通过。
- v1 卡启动时报 `no SD volume on a 62333952-sector medium`，`SD card verdict: needs format`，内部卷自动重建。这正是迁移路径：旧卡不被挂载、不被改写。
- 用 `build_16mb_sd_fmt` 格式化后：`SD volume formatted: 61809648 sectors`（= 62,333,952 − 16 − 524,288），重启直接挂载。
- 正式变体（无 `FORMAT_ON_BOOT`）刷回后卷照常挂载，`FILE_CAPS` 报 `flags=0x00B3`（含 bit4 streaming）、`maxFile=268369408`（255.94 MiB）。
- 64 KB 与 1 MB 传输 SHA-256 一致；2 MB 文件在 527,520 B 处断线，用同一个 transfer id 续传完成，SHA 一致。

**续传的耐用性边界。** `SdBackend::sync()` 在板上是空实现：`sdmmc_write_sectors()` 返回即认为卡已接收，协议里没有能真正刷卡的命令（`CTRL_SYNC` 也一样）。所以 checkpoint 只能保证“数据按顺序先于日志发出”，不能保证“掉电后仍在”。BLE 断线续传在 2026-12-14 实测可用（2 MB 文件在 527,520 B 处断开，用同一 transfer id 续传完成，SHA 一致）；掉电续传依赖卡自己的写缓存，**未验证**。

### 阶段 5：加固、文档、发布（2–4 天）

**已完成（2026-12-14），主机侧、编译和上板验证通过。** release 模式、丢密钥恢复和 Windows/macOS 未验证。

| 交付 | 位置 | 验收 |
|---|---|---|
| eFuse HMAC 主密钥来源 | `storage/KeyStore.cpp`、`main/Kconfig.projbuild` | `storage_keystore_efuse_test.cpp` + 真机 eFuse 烧录与启动 |
| NVS 明文来源保持默认 | `TOOTHBRIDGE_KEYSTORE_NVS` | 现有 `storage_keystore_test.cpp` |
| 主密钥来源选择与 key block 编号 | `TOOTHBRIDGE_KEYSTORE`、`TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC_KEY_ID` | 变体编译，真机 eFuse summary |
| 软件 XTS 可跳过由硬件加密的内部卷 | `internal_data_encrypted_by_platform`、`PassthroughXtsCipher` | `storage_manager_test.cpp` + 真机内部卷格式化 |
| 可选 flash encryption 变体 | `partitions_8mb_storage_flashenc.csv` / `partitions_16mb_storage_flashenc.csv`、`sdkconfig.defaults.8mb_mbedtls_sd_flashenc` / `16mb_mbedtls_sd_flashenc` | 真机首次加密、`--encrypt` 重刷、SD/内部卷 |
| NVS 迁移恢复 | `main/main.cpp`、`CONFIG_NVS_ENCRYPTION=n` | 真机 NVS 页头重建，配对身份可写入 |
| 硬件加密分区检查 | `tools/check_ciphertext_dump.py --flash-encrypted` | 真机 dump PASS |
| provisioning、烧录、迁移和恢复步骤 | `docs/STORAGE_PROVISIONING.md` | 文档步骤与真机操作一致 |
| 板级接线与评审 | `docs/HARDWARE_SD.md` | 引脚表、卡检测、strapping、电源和换板检查表 |
| 文档更新 | `FIRMWARE.md`、`FILE_TRANSFER.md`、`ARCHITECTURE.md`、`FIRMWARE_BUILD.md` | 交叉链接和 Kconfig 名一致 |
| CI 编译加固变体 | `.github/workflows/ci.yml` 的 `firmware-build` 矩阵 | 本地编译 4MB no-MSC、4MB MSC、16MB SD、16MB SD eFuse、16MB SD flash encryption、16MB SD flash encryption + eFuse |

**上板实测（2026-12-14，16 MB 板 + 32 GB microSD）：**

| 项 | 实测 |
|---|---|
| eFuse 烧录 | `KEY_PURPOSE_0=HMAC_UP`，`BLOCK_KEY0` 读回 `?? -/-`，`RD_DIS` 与 `WR_DIS` 已置位 |
| eFuse 启动 | `device master key derived from eFuse HMAC key block 0`；SD 卷 61,809,648 扇区 |
| eFuse 文件传输 | 64 KiB 和 128 KiB BLE 传输 SHA-256 一致（约 53 KiB/s）；64 KiB 文件在重启后保留 |
| flash encryption | `SPI_BOOT_CRYPT_CNT=Enable`，`KEY_PURPOSE_1/2=XTS_AES_256_KEY_1/2` |
| 原始 `storage` | 857 个非擦除扇区，最低熵 7.48 bit/字节；FAT 标记、测试文件名和 `TBSTOR01` 均为 0；`check_ciphertext_dump.py --flash-encrypted` PASS |
| 已加密重刷 | `esptool write_flash --encrypt` 成功，重启后 SD 卷和文件保留 |
| flashenc 下 SD 格式化 | `SD volume formatted: 61,809,648 sectors`，主机看到 29.5 GiB |
| 热插拔回退 | 拔卡后内部卷 26,352 扇区重建，主机看到 13.46 MB；插回后 0.8 s 内 `SD volume ready`，再 0.6 s 切到 SD |
| 内部卷 | `verify_msc.sh` 全部 PASS：README、PATTERN.BIN、IMAGE.BMP、长文件名、子目录 |
| 主机只读 | `verify_msc.sh` PASS：RO=1、只读挂载、写入被拒 |

**实现细节与计划的差异：**

- **选 eFuse HMAC，不做单独的 NVS 加密变体。** 计划允许二选一。NVS 加密仍可作为叠加项开启，用另一个 `CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID`，文档写明不要和主密钥共用一个 block。
- **eFuse 主密钥用固定标签派生。** 标签是 `ToothBridge storage master key v1`，与 HKDF 的 info 字符串分开。eFuse 密钥只做 HMAC 输入，CPU 读不到。主机测试用假的 HMAC 外设编译同一份 `KeyStore.cpp`。
- **flash encryption 变体只让内部卷跳过软件 XTS。** `StorageManager` 根据 `storage` 分区的 `encrypted` 标记为内部卷选 `PassthroughXtsCipher`，SD 卡继续用 XTS。`FILE_CAPS` 的加密位在软件层开启，或内部卷由平台加密时为真。
- **flash encryption 的分区表偏移改成 0x9000。** bootloader 实测 0x8160 字节，默认 0x8000 间隔放不下。CSV 把 nvs 移到 0x10000、app 移到 0x20000，`storage` 为 0x320000 + 0xCE0000。这个变体不进入 Release，烧录命令由 `idf.py` 生成。
- **flashenc 变体显式关闭 NVS 加密。** IDF 在 `SECURE_FLASH_ENC_ENABLED=y` 时默认打开 `CONFIG_NVS_ENCRYPTION`，但分区表没有 `nvs_keys`，`nvs_flash_init()` 返回 `ESP_ERR_INVALID_ARG`。变体设 `CONFIG_NVS_ENCRYPTION=n`，保持 NVS 明文。
- **分区表移动 NVS 会丢配对身份。** flashenc 把 nvs 从 0x9000 移到 0x10000，旧 NVS 不在新位置，必须重新配对。`main.cpp` 在 `nvs_flash_init()` 返回 `NO_FREE_PAGES` / `NEW_VERSION_FOUND` 时擦除重试，避免旧 app 数据让 NVS 永久不可用。
- **`check_ciphertext_dump.py` 增加 `--flash-encrypted`。** 硬件加密会把卷头也加密，原来的“卷头 magic 必须存在”判据只适用于软件 XTS。新分支要求 magic 不存在，其余明文标记和熵检查不变。
- **两个加固变体都不发布。** CI 只编译，防止 Kconfig 或 CMake 破坏悄悄进入 PR。发布说明和 `STORAGE_PROVISIONING.md` 写明手工部署步骤。

**仍未验证：**

- release 模式 flash encryption、`DIS_DOWNLOAD_MANUAL_ENCRYPT` 烧写后的更新路径。
- 丢失 eFuse HMAC 密钥或 flash encryption 密钥后的恢复。
- 首次加密过程中断电，以及 flash encryption eFuse 只剩一次明文刷写时的边界。
- NVS 加密（`nvs_keys` 或 HMAC NVS）与存储主密钥叠加的真机组合。
- Windows/macOS 主机行为。

验收：构建命令、烧录步骤、格式化/恢复步骤齐全，主机测试、编译和真机加固流程均通过。

## 10. 测试计划

### 10.1 主机侧

已实现，运行 `tools/test_storage.sh`。

- Python `cryptography` 做参考实现（`tools/storage_vectors.py`），生成头部和扇区测试向量到 `CryptoVectors.h`。
- `tools/host_tests/storage_header_test.cpp` 覆盖：
  - 头部字段偏移逐字节比对本文 5.3 的表。
  - 解码拒绝错 magic/version/header_bytes/key_bytes/cipher，忽略 reserved 尾部。
  - 包装结果与 Python 向量逐字节一致。
  - 错 master key、翻转 tag、翻转 wrapped key、改 volume_id、改 flags、改 seq 均解包失败。
  - A 坏、B 好时能恢复；B 坏、A 好时能恢复；两份都坏时视为无卷。
  - seq 大的副本被选中。
  - 第一次写就掉电不留下半成品；两次写之间掉电后保留副本可用，且后续 seq 继续递增。
  - 换 master key 后旧副本无法认证，新卷从 seq 1 重新开始。
  - 头部区小于一个扇区时拒绝写入。
- `tools/host_tests/storage_internal_backend_test.cpp` 覆盖，跑在一块假 NOR flash 上（假 flash 拒绝未擦除就编程的写入）：
  - 单扇区写入后同块其它扇区仍是 0xFF，不会被误擦。
  - 写入未满一个 4 KB 块时读回能看到待写入数据。
  - 写满块边界立即 flush 到介质。
  - 同一扇区重写必须先擦除，否则失败。
  - 跨 3 个擦除块的多扇区读写正确。
  - 越界读写被拒。
  - `rawRead` 先 flush 缓存；`rawWrite` 不破坏同块邻居。
  - 零长度的 `rawRead`/`rawWrite` 是 no-op，不擦任何块。
  - `rawWrite` 中途失败后缓存失效，随后写同块邻居不会把旧字节写回介质。
  - `sync()` 之后的读走介质：介质被改坏时读到的是介质，不是缓存副本。
  - 整块写入跳过 4 KB 读，只写部分块时仍然先读。
  - 头部区（最后 16 扇区，跨 2 个擦除块）可写。
  - `eraseAll` 后整分区为 0xFF。
  - 介质故障上报后恢复可用。
  - 擦除块非 4 KB、分区不是整块数、空分区都拒绝工作（`valid()` 为 false，所有 I/O 失败）。
  - 端到端：`InternalBackend` → `VolumeHeaderStore`，以及 `InternalBackend` → `SecureBlockDevice`。
- `tools/host_tests/storage_sbd_test.cpp` 覆盖：
  - XTS 512 B 与 Python 向量逐字节一致，往返正确。
  - 同一明文在不同 LBA 得到不同密文。
  - 把密文从 LBA X 移到 LBA Y 解密后不是原文。
  - 同密钥不同 `volume_id` 无法解密。
  - 跨 bounce 边界（21 扇区）读写正确。
  - 越过 `volume_sectors` 的读写被拒，头部区始终为 0。
  - `end()` 后密钥被丢弃，未 `begin()` 的 cipher 拒绝工作。
  - 全部测试在 ASan + UBSan 下运行。
- `tools/host_tests/storage_sd_test.cpp` 覆盖，用一块内存卡和一个可切换电平的卡检测输入：
  - `SdBackend` 拒绝不完整的操作集、传播初始化错误、拒绝容量装不下头部区的卡。
  - 越界和空指针读写被拒，零长度调用是 no-op，`sync` 为空时返回成功。
  - 检测引脚为低时不初始化卡，`kActive` 留在内部卷。
  - 没配检测引脚时由 `sdmmc_card_init` 回答“有没有卡”。
  - 卡的卷头有效时 `kActive` 选卡，容量报告为卡容量减 8 KB。
  - 空白卡只报告 `kNeedsFormat`，`open()` 不写任何扇区。
  - 外来卷（另一把主密钥）不覆盖，内部卷继续可用，`sd_state` 为 `kForeign`。
  - 卡初始化失败（`kStorageErrIo`）时回退内部卷，`sd_state` 为 `kError`。
  - `format(kSd)` 不确认时返回错误且不碰卡；确认后只重写 4 个头部扇区，数据扇区仍是密文。
  - `format(kActive)` 在卡是活动卷时只碰卡，不擦内部分区；没有已打开的卷时返回 `kStorageErrNotReady`，
    不猜目标（否则会在调用方背后重建内部卷，或格式化一张没人要求格式化的卡）。
  - 没有卡槽、或插座里没卡时 `format(kSd)` 返回 `kNoMedium` 但不碰已打开的卷：`status()`、`sectors()`
    和扇区路径必须仍然一致。
  - `open(kInternal)` 保留 `sd_state`（包括 `close()` 之后），插卡电平变低时又清回 `kAbsent`。
**卡检测中断、去抖、运行中插拔和格式化入口是阶段 3 的测试范围。** 阶段 3 增加 `tools/host_tests/storage_card_watcher_test.cpp`（去抖、抖动、时钟回绕、格式化后的 `reset()`），并在 `storage_sd_test.cpp` 里补：安全擦除按全卡范围调用并在写入头部前重新初始化卡、普通格式化不擦卡、没有擦除钩子时拒绝安全擦除且保留已打开的卷、空卡槽不初始化卡、运行中拔出回退内部卷再插回恢复 SD、格式化中断电后要求重新格式化。

### 10.2 SuperMini 台架

**开机自检（已在固件里）：** 启动日志应出现 `storage crypto self-test: pass`。这验证设备侧 mbedTLS / 硬件 AES 路径与向量一致，失败时打印具体哪一步、第几个字节不一致。它不需要 SD 卡，也不碰 storage 分区，在现有 SuperMini 上即可验证。

| 项 | 方法 | 通过标准 |
|---|---|---|
| 密码学自检 | 启动日志 | `storage crypto self-test: pass` |
| 无卡启动 | 不插卡启动 | 内部卷可见，`verify_msc.sh` 通过 |
| 有卡启动 | 插卡启动 | SD 卷可见，容量为卡容量减 8 KB 头部区 |
| 文件传输 | 256 KB / 1 MB | 目标机 SHA-256 与源一致 |
| 大文件 | 16 MB / 64 MB，断点续传一次 | SHA-256 一致，吞吐 ≥ 50 KiB/s，断开后从 offset 继续 |
| 卡上无明文 | `strings /dev/sdX` | 除了头部 magic `TBSTOR01`，找不到文件名、`UPLOADS`、文件内容 |
| 主机只读 | `lsblk RO`、挂载选项 | RO=1，写入被拒 |
| 拔出回退 | 运行中拔卡 | 5 s 内看到内部卷，HID 恢复 |
| 插入切换 | 运行中插卡 | 有效卷自动切到 SD，主机重新枚举 |
| 传输中拔卡 | BEGIN 后拔卡 | FILE_ERROR，不会无响应，重插后可继续 |
| 格式化 | App 确认后格式化 | 旧数据不可恢复，新卷可写 |
| 格式化中断电 | 格式中断电 | 下次启动要求重新格式化，不挂载半成品 |
| 掉电恢复 | 写文件中断电 | 卷可挂载或明确要求格式化，无明文 |
| 性能 | 计时 | BLE ≥ 12 KiB/s（基线 14.2 KiB/s），MSC 读 ≥ 0.8 MB/s |

`/dev/sdX` 按实际块设备替换。先用 `lsblk -o NAME,LABEL,FSTYPE,SIZE,RO,TRAN` 确认哪个是 ToothBridge 卷。

**阶段 3 实测摘要（2026-12-13）：** 拔卡后固件 0.65–0.80 s 切到内部卷，主机约 3 s 内看到 12.9 MiB；插回 200 ms 初始化、801 ms 切回 SD；普通格式化 24.2 s、安全擦除 25.7 s；传输中拔卡回 `FILE_ERROR` / `storage medium removed`，重插后可继续；普通格式化与安全擦除各断一次电，启动都报 `needs format`，不挂载半成品；格式化期间 `lsusb` 未消失，HID 只在结束时短暂重连。完整表格见阶段 3「设备侧已验证」。

### 10.3 ToothBridge 定制板

- 按原理图接 4-bit SD，20 MHz 和 40 MHz 各测一轮。
- 用不同品牌/容量卡：8 GB、32 GB、64 GB、128 GB。确认 FAT32 格式化和挂载。
- TF-123：测 IO3 上 G1 的插拔电平、去抖、插卡后 4-bit 通信不受 SWITCH 影响。
- 测上电时 IO3（CD）和 IO46（CLK）的 strapping 电平，普通上电和按住 BOOT 上电各一次。
- 测 3V3 在 SD 写入瞬间的跌落。必要时加大电容或换 LDO。
- 测长时间写入后的卡温度/错误率。

### 10.4 安全测试

- 把卡插到第二台设备，确认拒绝解密并要求格式化。
- 用一张有已知明文文件的旧卡测试默认格式化，确认数据区仍能搜到旧明文。这验证了"默认格式化不擦旧数据"的文案。
- 同一张卡再做 `secure_erase` 格式化，确认旧明文不可读。不同卡对 `ERASE` 的实现不同，记录实测结果。
- 复制整张卡到同容量卡，确认在新卡上仍能解（同一设备、同一卷密钥）。这是预期行为，记录在文档。
- 交换两个数据扇区，确认文件损坏但不泄漏明文。
- 翻转头部一个字节，确认 GCM 失败。
- dump NVS，确认开发构建能看到主密钥，生产构建看不到。
- 烧 eFuse HMAC 后 dump 整片 flash，确认 NVS 里没有主密钥，卷仍能打开。
- 把 eFuse key block 指向错误的 block，确认启动报 `master key unavailable`，不挂载也不格式化。
- dump `storage` 分区，确认没有文件名/内容。软件 XTS 用 `check_ciphertext_dump.py`；硬件加密加 `--flash-encrypted`。
- 可选：开启 flash encryption 后 dump 整片 flash，确认 app 和标记过的分区是密文，设备能正常启动。NVS 只有在同时开启 NVS 加密时才是密文。
- flashenc 变体确认 `CONFIG_NVS_ENCRYPTION=n` 或 `nvs_keys` / HMAC NVS 已就位，启动日志没有 `NVS unavailable`。
- 分区表移动 NVS 后确认设备能重新配对，NVS 页头状态有效。
- flash encryption 变体下确认 SD 卡仍是软件密文，内部卷由硬件解密。

### 10.5 掉电与热插拔组合

用可编程电源或 USB 开关，在以下时点断电：

- 头部 A 写入后、B 写入前。
- `f_mkfs` 进行中。
- 文件写入中、`f_sync` 前后。
- 卡拷贝/暂存区写入中。
- 卡拔出瞬间。

每次恢复后检查：能否挂载、是否要求格式化、有没有明文、有没有死循环。

### 10.6 性能

- XTS 单扇区加解密时间，4 KB/64 KB 批量时间。
- 内部卷写放大：交错写两个块时的擦除次数，和 §5.7 里主机侧量到的"每个扇区一次擦除"对比。超过预期就上 2 块 write-back 缓存。
- SD 顺序读/写吞吐（20/40 MHz）。
- MSC 读 1 MB 文件耗时。
- BLE 256 KB/1 MB 传输耗时，与 0.11.1 的 14.2 KiB/s 对比。
- BLE 大文件吞吐：调窗口/ACK 前后各测一次，目标 ≥ 50 KiB/s。
- 断点续传：传输 50% 后强制断开，重连后从 offset 继续，最终 SHA 一致。
- 主任务栈峰值。XTS 上下文、FatFS FIL、`f_mkfs` 工作缓冲都要算进去。必要时把主任务栈从 16 KB 提到 24 KB。

## 11. 风险与未决问题

| 风险 | 影响 | 处理 |
|---|---|---|
| XTS 吞吐不足 | MSC 读慢 | 阶段 0 实测，目标 ≥ 1 MB/s。ESP32-S3 USB 全速上限约 1 MB/s |
| 主机对 MSC 重新枚举敏感 | 拔插后盘符/挂载点变化 | Windows/Linux/macOS 各测。必要时用 `tud_msc` unit attention |
| 卡检测 IO3 是 strapping | 上电电平影响 JTAG 源选择 | 外部下拉电阻，普通上电和按住 BOOT 上电各测一次 |
| CLK IO46 是 strapping 且要输出 | 启动电平或 CLK 波形异常 | 上电确认电平，示波器确认 20 MHz CLK。没有波形就换脚 |
| 大文件方案 B 触发 USB 复位 | HID 短暂消失 | 先做方案 A。方案 B 只在主机测试通过后采用 |
| BLE 吞吐低 | 256 MB 要数小时 | 阶段 4 做窗口/ACK 优化，目标 ≥ 50 KiB/s。不够则考虑换传输方式 |
| 断点续传复杂 | 重连后重复传输 | 暂存元数据 + offset，SHA 重算。先做最简单的 resume |
| NVS 明文主密钥 | dump flash 可解内部卷 | 开发默认。生产刷对应容量的 `*_mbedtls_sd_efuse`，主密钥从 eFuse HMAC 派生 |
| eFuse 烧写不可逆 | 配错即报废密钥 | provisioning 文档 + 备份 + 只读校验 |
| FAT32 无日志 | 掉电后 FAT 可能损坏 | dirty 标记 + 临时文件 + 要求格式化 |
| XTS 无数据认证 | 卡被篡改会损坏文件 | 文档说明。需要时再加分组 MAC |
| 卡容量虚标 | 写失败/数据丢失 | 文档建议先用 `f3`/`h2testw` 验卡 |
| 40 MHz 信号完整性 | 读写错误 | 默认 20 MHz，40 MHz 只作可选 |
| SD 卡 3V3 峰值电流 | 欠压复位 | 加大 bulk 电容，测写入时电压 |

已确认（2026-12-05）：

| 项目 | 结论 | 对计划的影响 |
|---|---|---|
| ToothBridge 定制板 flash | 16 MB | 用 `partitions_16mb_storage.csv`，app 3 MB + storage 约 12.94 MB |
| 大文件 | 第二阶段必须做 | 阶段 4 从"可选"改为"必须"，64 MB 实测、256 MB 设计上限，含吞吐优化和断点续传。协议上限 4 GB - 1 |
| 跨设备用卡 | 不需要 | 保持设备主密钥绑定，换设备要求格式化 |
| 卡座开关 | 已选 TF-123-ARP9H17，9P，G1 与 PIN4 VDD 组成常开开关 | G1 接 IO3，10 kΩ 下拉到 GND。无卡低，插卡高，`CD_ACTIVE_LEVEL=1` |

仍需确认：

1. 目标主机系统有哪些？决定 MSC 热插拔/重新枚举要测哪些情况。
2. 是否接受首次使用格式化 SD 卡？当前方案不会自动格式化。
3. 内部 FLASH 只要求文件分区加密，还是整片 flash 加密？当前默认只做文件分区。
4. 16 MB 模块的 PSRAM 是 8 MB octal（N16R8）还是其他容量？决定 PSRAM 配置和第一阶段单文件上限。

建议的默认答案：

| 问题 | 建议 |
|---|---|
| 目标主机 | 至少 Linux 和 Windows，macOS 有余力再测 |
| 首次格式化 SD | 需要，App 二次确认。默认不擦旧明文，安全擦除单列选项 |
| 内部 FLASH | 先只加密文件分区。整片 flash encryption 作为可选生产变体 |
| PSRAM | 按 N16R8 的 8 MB octal 配置，第一阶段单文件上限约 6 MB |

## 12. 硬件评审

> 这一节是设计阶段的评审记录。可移植的引脚表、卡检测接法和换板检查表见 [HARDWARE_SD.md](HARDWARE_SD.md)。

### 12.1 引脚映射

原理图按 TF-123 的 9P 封装接线：

| TF-123 管脚 | 信号 | 原理图网络 | 备注 |
|---|---|---|---|
| PIN1 | DAT2 | IO21 | 10 kΩ 上拉 |
| PIN2 | CD/DAT3 | IO14 | 4-bit 模式下是 DAT3 |
| PIN3 | CMD | IO13 | 10 kΩ 上拉 |
| PIN4 | VDD | 3V3 | C12 10 µF + C13 100 nF 去耦 |
| G1（9） | SWITCH | IO3 | 与 PIN4 VDD 组成常开开关，10 kΩ 下拉到 GND |
| PIN5 | CLK | IO46 | 源端 22–33 Ω 串联 |
| PIN6 | VSS | GND | |
| PIN7 | DAT0 | IO11 | 10 kΩ 上拉 |
| PIN8 | DAT1 | IO9 | 10 kΩ 上拉 |
| SHELL | GND | GND | 金属壳接地 |

所有信号都进 Kconfig。上面的 IO 号只是这块板的 profile 示例，不是代码常量。

### 12.2 卡检测（TF-123）

选用 TF-123-ARP9H17（9P，G1=SWITCH，NORMAL OPEN）。G1 与 PIN4 VDD 是一对常开开关。

实测：无卡时 G1 悬空，10 kΩ 下拉到 GND，读到低。插卡后 G1 通过内部开关接到 PIN4 VDD，读到高。

接法：

```
G1/9 ── IO3 ── 10 kΩ ── GND
```

Kconfig：

```
CONFIG_TOOTHBRIDGE_SD_CD_PIN=3
CONFIG_TOOTHBRIDGE_SD_CD_ACTIVE_LEVEL=1   // 高 = 卡存在
CONFIG_TOOTHBRIDGE_SD_CD_PULL=0           // 外部下拉
```

如果省掉外部电阻，把 `CD_PULL=2` 打开内部下拉。

**开关另一端是 PIN4 VDD，不是 SHELL。** PIN4 已经接 3V3。插卡后 G1 通过内部开关接 VDD，外部 10 kΩ 下拉只流过约 0.33 mA，不会造成大电流。SHELL 正常接地。

**IO3 是 CD 输入，也是 strapping 引脚。** 外部 10 kΩ 下拉电阻。无卡低，插卡时 G1 接 VDD，IO3 高。上电时如果卡已插入，IO3 为高。GPIO3 参与 JTAG 信号源选择，不影响启动模式，但仍要普通上电和按住 BOOT 上电各测一次。

**IO46 是 CLK 输出，也是 strapping 引脚。** 复位时 CLK 高阻，SD 卡 CLK 输入也是高阻，IO46 内部弱下拉使之为低。普通上电和按住 BOOT 上电各测一次。ESP32-S3 datasheet 的 pin table 把 GPIO46 标为 I/O/T，可作输出。


## 附录 A：头部原型验证

规划阶段用 Python `cryptography` 做了参考实现，验证了：

- AES-256-XTS 对 512 B 扇区加密/解密往返。
- 同一明文在不同 LBA 得到不同密文。
- 把密文从 LBA 123 移到 LBA 124 解密后不是原文。
- AES-256-GCM 包装 64 B 卷密钥并认证 AAD。原型阶段 AAD 为头部前 68 B；v2 加入 `volume_sectors`/`staging_sectors` 后扩到 76 B（偏移 0..75，见 5.3）。
- 错误主密钥解包失败。
- 头部单字节篡改导致解包失败。
- A 副本损坏、B 副本有效时能恢复。

A/B 都有效时按 seq 选新，这是设计规则，原型没有单独测选择函数。实现固件时，用同一组参数生成测试向量，交叉验证 C 与 Python 的输出。头部字段偏移以 5.3 的表为准。

## 附录 B：调研依据

| 结论 | 来源 |
|---|---|
| SDMMC 任意 GPIO、slot 配置 | `esp-idf/components/esp_driver_sdmmc/include/driver/sdmmc_host.h:25-60` |
| ESP32-S3 SDMMC 默认引脚和 20 MHz | `esp_driver_sdmmc/include/driver/sdmmc_default_configs.h:101-117`，`sdmmc_host.rst:118-127` |
| 卡容量字段 | `components/sdmmc/include/sd_protocol_types.h:43` |
| XTS API | `components/mbedtls/mbedtls/include/mbedtls/aes.h:340` |
| ESP XTS 实现 | `components/mbedtls/port/aes/esp_aes_xts.c` |
| flash encryption 与 encrypted 分区 | `docs/en/security/flash-encryption.rst:35-50`、`:893-914` |
| NVS 加密 HMAC 方案 | `docs/en/api-reference/storage/nvs_encryption.rst:113-151` |
| FatFS exFAT 关闭 | `components/fatfs/src/ffconf.h:282` |
| FatFS `f_mkfs` 类型选择 | `components/fatfs/src/ff.c:6020-6300` |
| TinyUSB MSC 4 KB 回调缓冲 | `managed_components/espressif__tinyusb/src/class/msc/msc_device.c:850` |
| 当前 MSC 实现 | `firmware/components/mscSpike/` |
| 当前 USB 初始化顺序 | `firmware/components/espHID/espHID.cpp:48-55` |
| SuperMini 引脚与 PSRAM | `docs/ESP32-S3-SuperMini.md` |
| 文件传输现状与吞吐 | `docs/FILE_TRANSFER.md` |
