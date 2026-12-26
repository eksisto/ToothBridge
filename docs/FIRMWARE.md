# 固件开发指南

目标硬件是 ESP32-S3。代码在 `firmware/`，组件职责与依赖见 [ARCHITECTURE.md](ARCHITECTURE.md)，线上协议见 [PROTOCOL.md](PROTOCOL.md)。

## 环境要求

- [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/get-started/index.html) 5.5 及以上（`sdkconfig.defaults` 由 5.5.4 生成）。
- 修改 Protobuf 包时另需 protoc 与 nanopb，见下文「生成 ToothPacket 代码」。

## 构建变体

仓库用多个 `sdkconfig.defaults.*` 文件支持不同硬件。`sdkconfig.defaults` 是基线（NimBLE、PSRAM、ATECC I2C 引脚等），变体文件在其上叠加：

| 变体文件 | flash | 加密路径 | RGB LED 引脚 |
|---|---|---|---|
| `sdkconfig.defaults.8mb_mbedtls_sd` | 8 MB | 软件（mbedTLS PSA） | GPIO 2 |
| `sdkconfig.defaults.8mb_atecc_sd` | 8 MB | 硬件（ATECC608B）+ 身份包装 | GPIO 2 |
| `sdkconfig.defaults.8mb_mbedtls_sd_efuse` | 8 MB | 软件 + eFuse HMAC 主密钥 | GPIO 2 |
| `sdkconfig.defaults.8mb_mbedtls_sd_flashenc` | 8 MB | 软件 + 硬件 flash encryption | GPIO 2 |
| `sdkconfig.defaults.8mb_mbedtls_sd_flashenc_release` | 8 MB | 软件 + flash encryption（release）+ eFuse HMAC + NVS 加密 | GPIO 2 |
| `sdkconfig.defaults.16mb_mbedtls_sd` | 16 MB | 软件 | GPIO 2 |
| `sdkconfig.defaults.16mb_atecc_sd` | 16 MB | 硬件（ATECC608B）+ 身份包装 | GPIO 2 |
| `sdkconfig.defaults.16mb_mbedtls_sd_efuse` | 16 MB | 软件 + eFuse HMAC 主密钥 | GPIO 2 |
| `sdkconfig.defaults.16mb_mbedtls_sd_flashenc` | 16 MB | 软件 + 硬件 flash encryption | GPIO 2 |
| `sdkconfig.defaults.16mb_mbedtls_sd_flashenc_release` | 16 MB | 软件 + flash encryption（release）+ eFuse HMAC + NVS 加密 | GPIO 2 |
| `sdkconfig.defaults.4mb_mbedtls_led48` | 4 MB | 软件 | GPIO 48 |
| `sdkconfig.defaults.4mb_mbedtls_led48_msc` | 4 MB | 软件 | GPIO 48 |

SuperMini 开发板没有 ATECC608B 和 microSD 卡槽，它的变体只走软件加密，不带 ATECC 与 SD 配置。`4mb_mbedtls_led48_msc` 和 `8mb_atecc_sd`、`16mb_atecc_sd` 不单独使用。SuperMini 依次叠加三个 defaults 文件：`sdkconfig.defaults`、`4mb_mbedtls_led48`、`4mb_mbedtls_led48_msc`。

[ToothBridge 定制板](../hardware/ToothBridge/)有 8 MB 和 16 MB flash 两个版本（`ESP32-S3-WROOM-1-N8R8` / `N16R8`），都带 ATECC608B 和 TF-123 microSD。每个 16 MB 变体都有对应的 8 MB 变体，文件名只把 `16mb` 换成 `8mb`，加密路径和存储配置相同。默认变体分别为 `8MB_ATECC_SD` 和 `16MB_ATECC_SD`，叠加 `sdkconfig.defaults`、对应的 `*_mbedtls_sd`、对应的 `*_atecc_sd`；最后一个文件关闭软件加密、启用 ATECC608B 路径和 suite 2 身份包装。编译命令见 [FIRMWARE_BUILD.md](FIRMWARE_BUILD.md)。

`8mb_mbedtls_sd` 和 `16mb_mbedtls_sd` 叠加在 `sdkconfig.defaults` 上，给 ToothBridge 定制板用。它们同时启用 MSC、SD 后端，并填入 TF-123 参考接线的引脚与状态 LED 的 GPIO 2，区别只在 flash 容量和分区表（`partitions_8mb_storage.csv` / `partitions_16mb_storage.csv`）。换板时只改 SD 配置文件里的引脚。板级接线与评审见 [HARDWARE_SD.md](HARDWARE_SD.md)。

`8mb_mbedtls_sd_efuse` / `16mb_mbedtls_sd_efuse` 叠加在对应 SD 变体上，把主密钥来源换成 eFuse HMAC。它需要先烧录 eFuse 密钥，步骤见 [STORAGE_PROVISIONING.md](STORAGE_PROVISIONING.md)。`8mb_mbedtls_sd_flashenc` / `16mb_mbedtls_sd_flashenc` 也叠加在对应 SD 变体上，改用 ESP32-S3 flash encryption 加密 `storage` 分区。内部卷跳过软件 XTS，SD 卡保留软件 XTS。它把 NVS 移到 0x10000，配对身份会丢，第一次启动后要重新配对。换掉主密钥来源（NVS 与 eFuse 互换）会让设备改用另一把主密钥，NVS 密钥源下 NVS 分区移到 0x10000 也一样，旧 SD 卡需要格式化。从 eFuse 变体切到 flashenc + eFuse 时主密钥不变，卡可以继续用。

`8mb_mbedtls_sd_flashenc_release` / `16mb_mbedtls_sd_flashenc_release` 叠加在对应 `*_flashenc` 变体上，把 flash encryption 切到 release 模式，并启用 NVS 加密和 eFuse 主密钥。它要求 `BLOCK_KEY0` 先烧好存储主密钥，NVS 使用 `BLOCK_KEY3`，首次启动时生成并烧写该 block。步骤见 [STORAGE_PROVISIONING.md](STORAGE_PROVISIONING.md)。

部署时把对应 flash 容量的 `*_mbedtls_sd_efuse` 接在 flashenc 文件后面，就是软件加密板的加固组合：硬件加密内部 flash + eFuse 主密钥。ToothBridge 定制板的最高防护组合还要保留 ATECC 路径，再把 `*_atecc_sd` 放在 `*_mbedtls_sd` 之后、flashenc 和 efuse 文件之前。CI 里这两个组合叫 `8MB_ATECC_SD_FLASHENC_EFUSE` 和 `16MB_ATECC_SD_FLASHENC_EFUSE`，叠加顺序是 `sdkconfig.defaults` + `*_mbedtls_sd` + `*_atecc_sd` + `*_mbedtls_sd_flashenc` + `*_mbedtls_sd_efuse`。`*_atecc_sd` 必须排在 `*_mbedtls_sd` 后面，否则软件加密会被重新打开。加固变体只给部署使用，不作为 Release 资产发布。

Release 产物（`ToothBridgeFirmware_*.bin`）与变体文件的对应关系：

| 产物 | 依次叠加的 defaults 文件 |
|---|---|
| `16MB_ATECC_SD` | `sdkconfig.defaults` + `sdkconfig.defaults.16mb_mbedtls_sd` + `sdkconfig.defaults.16mb_atecc_sd`（ToothBridge 定制板默认） |
| `8MB_ATECC_SD` | `sdkconfig.defaults` + `sdkconfig.defaults.8mb_mbedtls_sd` + `sdkconfig.defaults.8mb_atecc_sd`（ToothBridge 定制板默认） |
| `4MB_MBEDTLS_LED48` | `sdkconfig.defaults` + `sdkconfig.defaults.4mb_mbedtls_led48`（SuperMini） |
| `4MB_MBEDTLS_LED48_MSC` | `sdkconfig.defaults` + `sdkconfig.defaults.4mb_mbedtls_led48` + `sdkconfig.defaults.4mb_mbedtls_led48_msc`（SuperMini，带内部存储卷） |

发布由 `.github/workflows/firmware-release.yml` 完成，由 `fw-v*` tag 触发。工作流先把每个变体的三部分合并成一个镜像，用 `tools/check_firmware_layout.py` 检查布局，再用 ML-DSA-65 对 `manifest.json` 签名（`tools/sign_firmware.py`）。网页端和桌面端的更新界面只列出签名验证通过的镜像，见 [PROTOCOL.md](PROTOCOL.md)「发布清单」。自己编译的固件不经过这些检查，用 `idf.py flash`、esptool 或更新界面的「本地固件文件」入口写入，见 [FIRMWARE_BUILD.md](FIRMWARE_BUILD.md)「自己编译的固件不需要签名」。

构建命令（以 4 MB LED48 变体为例）：

```bash
idf.py -B build_4mb -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.4mb_mbedtls_led48" build
idf.py -B build_4mb flash monitor
```

**`firmware/sdkconfig` 是被跟踪的本地快照，不是配置来源。** 它记录的是维护者机器上一次 8 MB + octal PSRAM 构建的结果，`git ls-files` 能看到，`idf.py build`（不传 `-D SDKCONFIG=`）会就地改写它。因此：

- 改配置请改 `sdkconfig.defaults.*`，这是唯一的配置来源；
- 构建本板固件时显式传 `-D SDKCONFIG=`（[FIRMWARE_BUILD.md](FIRMWARE_BUILD.md) 的命令已经这么写），避免把本机配置混进这个快照；
- PR 里不要包含 `firmware/sdkconfig` 的 diff。变体构建生成的 `sdkconfig_*` 由根目录 `.gitignore` 忽略，不入库。

SuperMini 的完整手工编译与烧录步骤见 [FIRMWARE_BUILD.md](FIRMWARE_BUILD.md)。

## Kconfig 自定义选项

定义在 `main/Kconfig.projbuild`：

| 选项 | 作用 |
|---|---|
| `TOOTHPASTE_SOFTWARE_CRYPTO` | y：ECDH 全部在软件（mbedTLS PSA）完成。n：私钥操作走 ATECC608B，需链接 esp-cryptoauthlib |
| `TOOTHPASTE_RGB_LED_PIN` | WS2812 数据线 GPIO，默认 12 |
| `TOOTHPASTE_MSC_SPIKE` | 暴露只读 USB MSC 卷。同时 `select MBEDTLS_HKDF_C`，因为 `storage` 组件用 HKDF-SHA256 派生卷密钥的包装密钥 |
| `TOOTHPASTE_ATECC_DIAG` | 只在 ATECC 构建可见，默认 n。启动时只读打印配置区、序列号、计数器初值和两次 `atcab_random()` 结果，用于来料与配置区诊断 |
| `TOOTHPASTE_ATECC_IDENTITY_WRAP` | 只在 ATECC 构建可见，Kconfig 默认 n；`sdkconfig.defaults.8mb_atecc_sd` 和 `sdkconfig.defaults.16mb_atecc_sd` 置 y。把 suite 2 的 ML-DSA-65 身份私钥用 ATECC 数据槽里的 KEK 包装后存 NVS。芯片需按 [ATECC_TEST.md](ATECC_TEST.md) 配置并锁定配置区、数据区和 KEK 槽；配置区未锁时固件在 RNG 自检处拒绝启动 |
| `TOOTHPASTE_ATECC_KEK_SLOT` | 身份包装使用的数据槽，范围 8–15，默认 15。槽位须由配置模板配成可读数据槽，KEK 在数据区锁定前写入并单独锁槽。槽位不匹配、未写入或未锁定时固件拒绝该 KEK。已有 v1 明文身份保留原身份并输出 `WARN`，新身份生成和 `ver=2` 加载失败 |
| `TOOTHBRIDGE_SD_ENABLE` | 启用 microSD 后端。只在 `TOOTHPASTE_MSC_SPIKE=y` 时出现。引脚、总线宽度、频率和卡检测见其下子选项 |
| `TOOTHBRIDGE_SD_FORMAT_ON_BOOT` | 台架专用，每次启动格式化 SD 卡，会清卡。发布构建保持 n |
| `TOOTHBRIDGE_SD_STAGING_MB` | 卷尾暂存区大小，默认 256 MiB。文件传输先写这里再复制到卷，单文件上限由它决定。0 关闭暂存区，回到 PSRAM 整文件路径。它是卡上布局的一部分，改值后旧卡要重新格式化 |
| `TOOTHBRIDGE_STORAGE_ENCRYPT` | 卷扇区是否经软件 AES-256-XTS 加密，默认 y。关闭后所有卷都以明文落盘，只用于调试。flash encryption 变体保持 y，内部卷按分区表自动跳过 XTS |
| `TOOTHBRIDGE_KEYSTORE` | 主密钥来源。`TOOTHBRIDGE_KEYSTORE_NVS` 是开发默认，明文存 NVS。`TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC` 从 eFuse HMAC 派生，CPU 读不到 eFuse 密钥 |
| `TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC_KEY_ID` | eFuse key block 编号，0–5。必须与烧录的 `BLOCK_KEYn` 一致 |

选项启用时，构建系统给 `SecureSession` 组件定义 `USE_SOFTWARE_CRYPTO` 宏。`rgbRMT` 组件从选项读取引脚号。两条路径的代码差异见 [ARCHITECTURE.md](ARCHITECTURE.md)「双加密路径」。

### ATECC 身份包装

`TOOTHPASTE_ATECC_IDENTITY_WRAP=y` 时，`ble` 组件编译 `identity_wrap` 与 `atecc_kek`，把 suite 2 的 ML-DSA-65 私钥用 AES-256-GCM 包装后写入 NVS：包装密钥由 ATECC608B 数据槽中的每芯片 KEK 经 HKDF-SHA256 派生，salt 与 AAD 绑定芯片序列号。软件构建和非包装 ATECC 构建不链接这些源文件。`8mb_atecc_sd` 与 `16mb_atecc_sd` 发布变体默认启用；`8mb_mbedtls_sd`、`16mb_mbedtls_sd`、4 MB 和加固变体不启用。启用前按 [ATECC_TEST.md](ATECC_TEST.md) 的配置边界写入模板、锁定配置区、写入 KEK、锁定数据区和 KEK 槽；`tools/atecc_provision` 提供完成这套流程的烧录固件，用法见该目录的 `README.md`。

KEK 在配置区锁定后用 `atcab_random()` 生成并写入 `TOOTHPASTE_ATECC_KEK_SLOT`，然后锁定数据区并单独锁定 KEK 槽（`atcab_lock_data_slot`）。数据区锁定不会锁住未锁的槽，必须单独锁 KEK 槽才能阻止后续 Write 覆盖。固件运行期只读取已写入的 KEK，要求配置区和数据区都已锁定：配置区未锁时固件在启动的 RNG 自检处停止，不进入身份加载；配置区已锁但数据区未锁时 `atcab_read_zone()` 返回 `-12`，`atecc_kek` 记录错误并拒绝该 KEK。KEK 槽未单独锁定或配置不匹配时，`atecc_kek` 也拒绝该 KEK。已有 `ver=1` 身份时 `pqc_identity` 输出 `WARN` 并保留明文，不阻塞启动。没有可用身份或加载 `ver=2` 时，身份初始化失败，不写明文回退。数据区锁定后 `GenKey` 只返回已有私钥对应的公钥，不生成新私钥；当前固件的新配对走 suite 2，不调用 `GenKey`。

NVS `pqcident` 格式：

| 版本 | 键 | 内容 |
|---|---|---|
| 1 | `ver=1`、`sk`、`pk` | 明文私钥 |
| 2 | `ver=2`、`skw`、`pk` | 包装后的 blob（`ver(1) \|\| nonce(12) \|\| ciphertext \|\| tag(16)`） |

加载行为：

- `ver=2` 且有 `skw`：读 KEK 解包并校验公钥。解包失败、公钥不匹配或 KEK 不可用时不生成新身份、不覆盖 NVS，`pqcIdentityReady()` 为 false，运行期 `deviceCaps()` 去掉 `PQC_IDENTITY`，suite 2 被拒，旧 v1 重连不受影响。
- `ver=1` 且有 `sk`：有可用 KEK 时先写 `skw`、改 `ver=2`、再删 `sk`；任何一步失败保留 v1 下次启动重试。没有可用 KEK 时保留 v1 明文并输出 `WARN`，不阻断启动。
- 两者都没有：生成新身份。有可用 KEK 时先包装并写入 `ver=2`。没有可用 KEK 时 `pqcIdentityInit()` 返回 false，不写 `pk`、`sk`、`skw` 或 `ver`，suite 2 不可用。
- 软件变体读到 `ver=2` 时不生成新身份，也不写 `pk`、`sk`、`ver`，日志说明需要 ATECC 固件，suite 2 不可用。

恢复流程是显式操作，固件不会自动执行：擦除 NVS 的 `pqcident` 命名空间和配对表（`slotmgr`），重启后重新生成身份并重新配对。升级到包装版本后降级到不认识 `ver=2` 的旧固件会重建身份，所有发射端需要重新配对。

2026-12-20 在 16 MB 加密板 + ATECC608B 上实测：配置区、数据区和 KEK 槽都锁定后，`ver=1` 身份首启迁移到 `ver=2`，重启后日志为 `Loaded wrapped ML-DSA-65 identity (ver=2) from NVS`，身份标签不变。已有 v1 身份且数据区未锁时，包装固件记录 `ATECC data zone is unlocked` 错误和 `keeping ML-DSA-65 identity plaintext (ver=1)` 警告后正常启动，不写 `ver=2`。软件变体读到 `ver=2` 时不修改 NVS，suite 2 不可用，刷回包装固件后仍加载同一身份。

2026-12-21 在 16 MB ATECC608B + flash encryption + eFuse-HMAC 组合（`16MB_ATECC_SD_FLASHENC_EFUSE`）上验证：启动日志出现 `ATECC608B hardware RNG self-test pass`，加载 `ver=2` 包装身份，eFuse 主密钥派生成功并挂载内部卷；探针连续两次 suite 2 重连都通过 VERIFY/PONG，两次 CHALLENGE 盐不同。

## BLE 设备名

广播名和 GAP 特征 0x2A00 必须来自同一个值。`bleSetup()` 先调用 `BLEDevice::init(name)`，再调用 `BLEDevice::createServer()`。后者会执行 `ble_gatts_reset()` 和 `ble_svc_gap_init()`。本仓库的 IDF 配置开了 `CONFIG_BT_NIMBLE_STATIC_TO_DYNAMIC=1`，`ble_svc_gap_init()` 会把 GAP 名重新设成 Kconfig 默认值 `CONFIG_BT_NIMBLE_SVC_GAP_DEVICE_NAME`，覆盖刚设置的名字。广播名仍取 `BLEDevice::getDeviceName()`，于是广播叫 `ToothBridge`，0x2A00 却叫 `nimble`。

所以 `bleSetup()` 在 `createServer()` 之后要再调用一次 `ble_svc_gap_device_name_set(name)`。`name` 为空时用 `BLE_DEVICE_DEFAULT_NAME`。重命名（`RenamePacket` → NVS `blename` → 重启）走同一条 `bleSetup()`，不需要另写路径。只改 Kconfig 能让默认名一致，但修不了重命名后的不一致。

## 存储加密层

`components/storage` 是存储加密的核心，目前包含卷密钥包装、A/B 卷头、XTS 扇区块设备和卷生命周期。设计与验收标准见 [SD_STORAGE_PLAN.md](SD_STORAGE_PLAN.md)；上板之后怎么确认“分区里确实是密文”，由 `tools/check_ciphertext_dump.py`（闪存分区镜像的明文特征与逐扇区熵）和 `tools/compare_boot_dumps.py`（两次启动的卷头密钥材料对比）承担，判据写在脚本头部。软件 XTS 的卷头是明文，硬件加密的卷头也是密文：后者加 `--flash-encrypted`，判据变成“明文 magic 必须不存在”。

| 文件 | 作用 | IDF 依赖 |
|---|---|---|
| `BlockDevice.h` | 密文块设备接口（`read` / `write` / `sync` / `sectorCount`） | 无 |
| `StorageError.h/.cpp` | 存储错误码与错误名。`SdBackend` 要返回这些码，所以单独放一个头，避免后端反向包含 `StorageManager.h` | 无 |
| `StorageCrypto.h` | `XtsCipher`、`KeyWrapper` 接口与密钥长度常量 | 无 |
| `VolumeHeader.h/.cpp` | 卷头序列化（version 2，含 `volume_sectors`/`staging_sectors` 布局字段，均在 AAD 内）、A/B 双副本、seq 选择、掉电恢复。同时定义卷/头部/暂存区三段的几何计算 | 无 |
| `SecureBlockDevice.h/.cpp` | 扇区 XTS 加解密、tweak 构造、范围检查。可绑定任意一段物理扇区，暂存区用同一实现 | 无 |
| `StagingArea.h/.cpp` | 暂存区日志的编码/解码、文件名哈希、CRC-32 | 无 |
| `InternalBackend.h/.cpp` | 把 4 KB 擦除粒度的 flash 呈现为 512 B 扇区；分区必须是 4 KB 的整数倍，否则构造后 `valid()` 为 false、所有 I/O 失败 | 无（底层 `FlashRegion` 可注入） |
| `SdBackend.h/.cpp` | 把 SD 卡呈现为 512 B 扇区；卡操作由 `SdCardOps` 函数指针注入，主机测试用内存卡 | 无（设备侧由 `StorageManagerDevice.cpp` 填 SDMMC） |
| `StorageConfig.h` | 从 sdkconfig 读 SD 引脚、总线宽度、频率，编译期检查缺引脚和重复引脚 | sdkconfig |
| `MbedTlsCrypto.h/.cpp` | mbedTLS/硬件 AES 的 `XtsCipher` 与 `KeyWrapper` 实现 | mbedTLS |
| `StorageCryptoSelfTest.h/.cpp` | 启动自检 | mbedTLS |
| `KeyStore.h/.cpp` | 设备主密钥的读取/生成。默认存 NVS 明文，可选从 eFuse HMAC 派生 | Preferences（Arduino）、`toothRng`、`esp_hmac` |
| `StorageManager.h/.cpp` | 打开/关闭卷、扇区读写、格式化、容量、状态。平台相关部分由 `StoragePlatform` 注入 | `esp_log`（主机测试用 stub） |
| `CardWatcher.h/.cpp` | 卡检测去抖，输入是对齐过极性的电平和单调毫秒时钟 | 无 |
| `StorageManagerDevice.h/.cpp` | 设备版平台注入：`storage` 分区、mbedTLS、KeyStore、SDMMC、卡检测电平和双边沿中断 | esp_partition、mbedTLS、esp_driver_sdmmc、esp_driver_gpio |
| `PartitionFlashRegion.h/.cpp` | `FlashRegion` 的 esp_partition 实现 | esp_partition |
| `CryptoVectors.h` | 由 `tools/storage_vectors.py` 生成的测试向量 | 无 |

除 `MbedTlsCrypto`、`StorageCryptoSelfTest`、`PartitionFlashRegion` 和 `StorageConfig.h` 外，其余源文件都能在主机上跑。`SdBackend` 通过 `SdCardOps` 拿卡，主机侧是内存卡，设备侧是 SDMMC。`KeyStore` 的默认分支通过 Arduino 的 `Preferences` 读 NVS、用 `toothRngFill()` 取熵、用 `ESP_LOGx` 输出日志，主机侧由 `tools/host_tests/stubs/` 替换这三个头。eFuse HMAC 分支直接调用 `esp_hmac_calculate()`，`storage_keystore_efuse_test` 用 `tools/host_tests/stubs_efuse/esp_hmac.h` 编译同一份源码。`tools/test_storage.sh` 用 OpenSSL 替换 crypto 后端、用一块假 NOR flash 替换 esp_partition（假 flash 会拒绝未擦除就写入，所以漏擦会直接失败）、用内存版 `Preferences` 替换 NVS，把同一份源码原生跑一遍（ASan + UBSan）。哪些源文件算“同一份”由 `components/storage/storage_sources.cmake` 定义，固件和主机测试都从它读，所以新增文件只需加一次。

`KeyStore` 管全局唯一的设备主密钥：卷头的包装密钥由它经 HKDF 派生，主密钥丢了所有卷都解不开。**读失败时不生成新密钥**，只在确认 NVS 为空盘时才生成。“只生成一次”靠一把进程级互斥锁保证，所以并发调同一实例或多个实例都只会得到同一把密钥。调用方用 `KeyStore::instance()`。存储格式和失败码见 [SD_STORAGE_PLAN.md](SD_STORAGE_PLAN.md) 5.8，部署配置见 [STORAGE_PROVISIONING.md](STORAGE_PROVISIONING.md)。

主密钥有两种来源，由功能选项 `TOOTHBRIDGE_KEYSTORE` 选择。`TOOTHBRIDGE_KEYSTORE_NVS` 生成 32 字节随机数存 NVS，保护被偷的卡，不保护被偷的设备。`TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC` 调用 `esp_hmac_calculate()`，用 eFuse 里用途为 `HMAC_UP` 的密钥和固定字符串派生主密钥，NVS 里不存密钥。两种来源的卷互不兼容。

`KeyStore.cpp` 对 Arduino 的依赖是 `PRIV_REQUIRES`（不是 `REQUIRES`）：`KeyStore.h` 不 include 任何 Arduino 头，所以这个依赖不需要传播给使用方，只有本组件的源文件需要那个 include 路径。

`InternalBackend` 只有一块 4 KB 缓存：写不满一块时数据留在缓存里，读该块也走缓存；块是干净的（已经 flush）或换了块，读就落回 flash，所以 `sync()` 之后的回读是真在验证介质。写放大和擦除次数见 [SD_STORAGE_PLAN.md](SD_STORAGE_PLAN.md) 5.7。

`mscSpike` 不再直接碰 `esp_partition`，也不再自带宽带缓存。它按职责分成六个文件：`mscSpike.cpp`（启动流程、事件回调、日志会话前缀、16 KiB 暂存窗口、HID-only 构建的桩）、`mscSpikeStorage.cpp`（打开或重建卷、卡事件、格式化请求）、`mscSpikeTransfer.cpp`（PSRAM 整文件路径、SD 暂存区写入与拷贝、断点续传、`UPLOADS/` 写盘、`FILE_CAPS`）、`mscSpikeMsc.cpp`（TinyUSB MSC 回调）、`mscSpikeDiskio.cpp`（diskio 驱动、pdrv 与盘符、`mscdisk::Path()`）、`mscSpikeTestFiles.cpp`（首次建卷的兼容性测试文件）。共享状态和内部函数声明放在 `mscSpikeInternal.h`。容量、剩余空间和 `max_file` 只向 `StorageManager` 要，没有第二份缓存。

文件传输有两条路径。内部卷把整个文件放进 PSRAM，END 时一次写入，和不启用 SD 时的行为相同。SD 卡把分片按顺序写入卷尾暂存区，每次 FILE_ACK 前落盘并写日志，END 时复制到 `UPLOADS/` 并边复制边算 SHA-256。暂存区、日志格式和续传规则见 [FILE_TRANSFER.md](FILE_TRANSFER.md)「大文件：SD 卡暂存区」。

启动顺序不能换：自检 → `mscdisk::bind()` → `open()`（必要时 `format()`）→ `f_mount()`。`format()` 内部同步调用 `f_mkfs`，而 `f_mkfs` 会经 diskio 问 `GET_SECTOR_COUNT`；驱动没注册时 IDF 的 `ff_diskio_*` 会解引用空槽，返回 0 则 `f_mkfs` 直接 `FR_MKFS_ABORTED`。`diskIoctl(GET_SECTOR_COUNT)` 因此直接转发 `StorageManager::volumeSectors()`，不读本地副本。

启用 `TOOTHBRIDGE_SD_ENABLE` 时，`open(kActive)` 先探测 SD 卡：卡检测引脚说有卡（或没配检测引脚）时初始化卡并读卷头。卡可用就用 SD 卷，无卡、卷头无效、卷属于别的设备或卡初始化失败都回退内部卷，卡的结论留在 `StorageStatus::sd_state`。**SD 卷不会被自动格式化：** 卷头有效但 FAT 挂不上时，启动路径改开内部卷并输出日志。只有 App 的格式化请求或台架的 `TOOTHBRIDGE_SD_FORMAT_ON_BOOT` 会重建卡。

`hidSetup()` 在 `tudsetup()` 之后调用 `mscSpikeStorageInit()`，它只分配一个小队列；`app_main` 的主循环每次调用 `mscSpikeStoragePoll()`。卡事件和格式化请求跑在主任务已有的 16 KiB 内部栈上。单独建一个 6 KiB 的 Storage 任务会和 hwUI 争抢最大内部块，正是 0.15.0 BOOT 键失效那类内部 RAM 预算问题（见上文「hwUI 任务与内部 RAM 预算」）。BLE、USB 和 hwUI 各有自己的任务，格式化期间照常运行。

- 卡检测 GPIO 配成双边沿中断。ISR 只 give 一个二值信号量，去抖和切换都在主任务里做。
- 主循环每 10 ms 轮询一次，用 `CardWatcher` 确认电平稳定 150 ms 后才报告插入或拔出。GPIO 双边沿中断仍然配置并记录边沿，主循环是它的消费者；10 ms 的轮询就是最长延迟。
- 拔出时如果活动卷在 SD 上，轮询先把 `s_ready` 置 false，MSC 回 NOT READY。进行中的传输在下一片看到 `s_card_gone`，以 `FILE_ERROR` 结束。轮询等到 `s_storage_busy` 释放后打开内部卷。
- 插入时如果卷有效且没有传输，轮询打开 SD 卷并 `tud_disconnect()/tud_connect()` 让主机重新枚举。空白或外来卷留在内部卷，只更新 `FILE_CAPS` 的 flags。
- 没有检测引脚时轮询仍处理格式化，但不跟踪热插拔。

格式化请求进入同一个轮询。格式化期间 MSC 回 NOT READY，USB 保持枚举，所以安全擦除跑几分钟也不会让 HID 消失。结束前轮询重新挂载卷并 `tud_disconnect()/tud_connect()`，然后发 `FILE_FORMATTED` 和新的 `FILE_CAPS`。安全擦除先写 FORMATTING 头部，再分两段 `sdmmc_erase_sectors(..., SDMMC_ERASE_ARG)`（数据区、头部区），擦完再 `sdmmc_card_init()`。这样擦除中途断电不会留下一个能挂载的半擦除卷。部分卡只标记块，App 文案写明这是尽力擦除。

`mscSpikeInit()` 在开机时对同一组向量跑一遍 mbedTLS 路径。**自检失败是硬性条件：** 密码学路径与向量不一致时，固件不会挂载或格式化任何卷，USB 卷也不会出现——打印 `storage disabled; not mounting or formatting any volume` 后直接返回。日志里的成功行是 `storage crypto self-test: pass`。

**改密码学参数时要一起改。** tweak 构造、AAD 的范围、HKDF 的 info 字符串、字段偏移，任何一处改动都会让已格式化的卷无法解开，同时必须重新生成测试向量：

```bash
python3 tools/storage_vectors.py --write   # 重写 CryptoVectors.h
tools/test_storage.sh                      # 主机侧交叉验证
```

`storage` 组件只在 `CONFIG_TOOTHPASTE_MSC_SPIKE=y` 时编译源码，其他变体只拿到头文件，不会把 XTS 代码带进镜像。

`TOOTHBRIDGE_STORAGE_ENCRYPT=n` 时 `StorageManager` 对所有后端使用 `PassthroughXtsCipher`，扇区原样读写。`FILE_CAPS` 和串口状态里的“加密”只在软件层开启，或内部卷由 flash encryption 加密时为真。flash encryption 变体不关闭这个选项：`StorageManager` 看到 `storage` 分区标记为 `encrypted` 时只让内部卷跳过 XTS，SD 卡仍走软件加密。单独关闭会让卡和内部卷都以明文落盘。

上板调试时遇到的五个问题，改这几处之前先看一眼：

- **`f_mkfs()` 不需要挂载，`f_setlabel()` 需要。** `f_setlabel()` 内部调 `mount_volume()`，第一句是 `if (!FatFs[vol]) return FR_NOT_ENABLED;`，而这个工作区只有 `f_mount()` 会建。格式化钩子里两者相邻，很容易想当然 —— 症状是卷建好了但卷标永远为空，日志里 `f_setlabel failed: 12`。
- **FAT 卷序列号不能当“卷是否重建”的判据。** FatFS 拿 `get_fattime()` 当卷序列号，板子没有 RTC，每次建卷都得到同一个 UUID。判断是否重建看日志里的 `rebuilding` / `formatted`。
- **验密文要看 flash 分区，不要看主机可见的块设备。** MSC 读路径逐扇区解密，`/dev/sdX` 拿到的就是明文 FAT，拿它做熵判据必然失败。
- **flashenc 变体要选对 NVS 加密方案。** IDF 在 flash encryption 开启时默认打开 `CONFIG_NVS_ENCRYPTION`，分区表没有 `nvs_keys` 时 `nvs_flash_init()` 返回 `ESP_ERR_INVALID_ARG`，配对和设备名全部失败。`*_flashenc` 变体设 `CONFIG_NVS_ENCRYPTION=n`。`*_flashenc_release` 变体改用 HMAC 方案：设置 `CONFIG_NVS_SEC_KEY_PROTECT_USING_HMAC=y` 和 `CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID=3`。分区表移动 NVS 后旧配对身份也会丢，需要重新配对。
- **格式化很慢。** 4976 扇区建卷实测 23.4 s，写 307 KB 测试文件 7.1 s（≈ 43 KB/s）。阶段 2 的写文件路径在写盘期间断开 USB，阶段 3 的格式化不这样做：MSC 只是回 NOT READY，HID 一直可用。

**组件只注册一次。** `components/storage/CMakeLists.txt` 调用一次 `idf_component_register()`，用条件化的 `SRCS` 决定是否编译源码。不要改成先注册再 `return()` 的写法：在同一个 `CMakeLists.txt` 里第二次调用会覆盖第一次记录的 `REQUIRES`，mbedtls 和 esp_partition 的头文件路径会静默消失。依赖走 `REQUIRES`（不是 `PRIV_REQUIRES`），因为 `MbedTlsCrypto.h` 和 `PartitionFlashRegion.h` 的 include 必须传给使用方。

## 随机数与熵源

固件自己取随机数统一调用 `toothRngFill()`（`firmware/components/toothRng`）。构建用 `CONFIG_TOOTHPASTE_SOFTWARE_CRYPTO` 选择后端：

- 软件构建编译 `toothRng_soft.cpp`，调用 `esp_fill_random()`。它不链接 `esp-cryptoauthlib` 或 ATECC 后端。
- ATECC 构建编译 `toothRng_atecc.cpp`，每次取数都调用 `atcab_random()`。它不缓存、不扩展，也不回落到 ESP32 RNG。密钥、盐、nonce、IV 和存储卷参数的随机数都走这个接口。

ATECC 构建在 `SecureSession::init()` 中依次调用 `atcab_init()`、`atcab_info()`、只读诊断（启用 `TOOTHPASTE_ATECC_DIAG` 时）和 `toothRngInit()`。诊断在 RNG 自检之前执行，因此配置区未锁的芯片也能在 UART 上留下配置区、锁定状态和两次随机数输出。`toothRngInit()` 检查配置区已锁，并连续调用两次 `atcab_random()`。两次调用都必须成功、非全零、不是 `FF FF 00 00` 重复测试序列，且两次结果不同。自检通过时打印 `RNG: ATECC608B hardware RNG self-test pass`。自检失败时 `SecureSession::init()` 返回错误，`app_main()` 关闭 SAR ADC 熵源、红灯常亮并返回。此时没有初始化 HID，也不广播 BLE。配置区未锁的芯片必须先按 [ATECC_TEST.md](ATECC_TEST.md) 用 `tools/atecc_provision` 配置并锁定。配置区已锁但数据区未锁或 KEK 槽不可用时，RNG 可用，固件继续启动。已有 v1 明文身份保留原身份并输出 `WARN`，新身份生成和 `ver=2` 加载失败。

运行期 `toothRngFill()` 按 32 字节分块调用 `atcab_random()`。每块都检查非全零和固定测试序列。任意一块失败或 I2C 调用失败时，整个输出缓冲区清零，调用方立即失败。所有第一方 `atcab_*` 调用持有 `toothRng` 的同一把递归互斥锁（C++ 用 `AteccGuard`）。`computeSharedSecret()` 和 `loadIfEnrolled()` 从 ECDH 命令到 `deriveAESKeyFromSecret()` 的 HKDF 命令整段持锁，避免 TempKey 或 AltKeyBuf 被其他任务覆盖。后续新增 `atcab_*` 调用必须使用这把锁，或走封装接口。

`SecureSession::init()` 在 `hidSetup()` 之前执行。`hidSetup()` 经 `mscSpikeInit()` 可能生成存储主密钥和卷头，ATECC 构建必须在这之前通过 RNG 自检。

软件构建和平台层继续使用 ESP32 RNG。ESP32-S3 只在至少一个主熵源开启时保证真随机。主熵源有两个：蓝牙或 Wi-Fi 启用后由 RF 子系统打开的高速 ADC，以及 `bootloader_random_enable()` 打开的 SAR ADC。只剩 `RC_FAST_CLK` 二级源时，输出按伪随机对待。首次启动的长期密钥在蓝牙控制器打开 RF 之前就要生成，所以启动顺序固定：

1. `app_main()` 在 `nvs_flash_init()` 之后、`SecureSession::init()` 和 `hidSetup()` 之前清掉 `SYSTEM_PERIP_RST_EN0_REG` 的 `SYSTEM_APB_SARADC_RST`，再调用 `bootloader_random_enable()`。IDF 5.5 的 bootloader 关闭熵源时会把这个复位位置起，同一版本的 `bootloader_random_enable()` 不会清除它，所以只调 enable 不够：ADC 不采样，只有二级源在跑。
2. `SecureSession::init()` 在软件构建里初始化 PSA Crypto，软件构建的后续随机数由 ESP32 RNG 提供。ATECC 构建在这里初始化芯片并通过 RNG 自检。
3. `hidSetup()` 调用 `mscSpikeInit()`。启用 `CONFIG_TOOTHPASTE_MSC_SPIKE` 的变体在这里生成或派生存储主密钥、卷密钥、`volume_id` 和 `hkdf_salt`。软件构建用 ESP32 RNG，ATECC 构建用芯片 RNG。
4. `bleSetup()` 里的 `initPqcIdentity()` 生成 ML-DSA-65 身份密钥，随机数来源同第 3 步。
5. `bleSetup()` 在 `BLEDevice::init()` 之前调用 `bootloader_random_disable()`。
6. `BLEDevice::init()` 启用 RF 主熵源。NimBLE、ESP-IDF 内部和软件构建的应用层随机数由它提供。ATECC 构建的应用层随机数来自芯片 RNG，不依赖这个源。

这个源不能提前到 `nvs_flash_init()` 之前打开。开启 `CONFIG_NVS_ENCRYPTION` 且用 HMAC 方案时，`nvs_flash_init()` 首次运行会经 `nvs_sec_provider` 自己调一对 `bootloader_random_enable()`/`bootloader_random_disable()` 去生成 eFuse 里的密钥，把刚打开的源关掉并重新置起复位位；后面铸密钥时只剩二级源，而自检行早就打过去了。当前所有变体都显式关闭 NVS 加密。

`bootloader_random_disable()` 必须留在 `BLEDevice::init()` 之前，因为 SAR ADC 源和 RF 子系统不能同时开。第 5 步之后调用 ESP32 RNG 的代码必须位于 `BLEDevice::init()` 之后。这个限制覆盖 NimBLE、ESP-IDF 内部和软件构建；ATECC 构建的固件随机数走芯片 RNG。

启动日志里的 `MAIN: SAR ADC entropy source: rst=0 timer=1` 是主熵源自检。`rst` 非 0 或 `timer` 为 0 时，固件会再打一行错误，说明引导阶段的密钥生成没有 SAR ADC 源。

`KeyStore` 遇到全零主密钥或 RNG 失败时返回 `kNoEntropy`，不会落盘。格式化在 `FillHeaderSecrets()` 失败时返回 `kStorageErrCrypto`，不擦除也不写卷头。芯片配置区锁定前 `atcab_random()` 固定返回测试序列，ATECC 固件的 RNG 自检会拒绝这个序列，见 [ATECC_TEST.md](ATECC_TEST.md)。

## 主机侧回归测试

数据路径的安全边界全部抽成了纯函数或可独立编译的源文件，因此不必上板就能回归：

| 脚本 | 覆盖 | 依赖 |
|---|---|---|
| `tools/test_packet_gate.sh` | `packet_gate.h`：会话密钥/套件检查、VERIFY 前置、`num_frames` 与 `frames_count` 一致性、`ConsumerControlPacket.length` 与 `code_count` 一致性 | 无（纯 C++，CI 运行） |
| `tools/test_secure_session.sh` | `SecureSession.cpp`：HKDF-SHA256 向量、`mbedtls_md_*` 失败路径与输出清零、`n <= 255` 块上限、断连代际拒绝旧握手安装密钥 | OpenSSL 头文件（CI 运行） |
| `tools/test_msc_spike_names.sh` | `mscSpikeName.h`：`TPART.TMP` 临时文件别名与 Windows 保留名清理 | 无（纯 C++，CI 运行） |
| `tools/test_datalen_bound.sh` | 真实 nanopb + 生成的 `toothpacket.pb.c`：`dataLen` 不能当作解码长度，解密不得越界写 | nanopb（`idf.py reconfigure` 拉下来的 `managed_components/`） |
| `tools/test_file_begin_bounds.sh` | 真实 nanopb + 生成的 `toothpacket.pb.c`：`FileBeginPacket` 的 name/mime 容量必须容得下协议承诺的 120/40 字节，121/41 字节仍被拒 | nanopb（同上） |

`test_datalen_bound.sh` 与 `test_file_begin_bounds.sh` 不在 CI 里跑：nanopb 由 IDF 组件管理器下载、不入库，CI 的工作区没有它。改了 `ble_taskexec.cpp` 的数据路径、`SecureSession::decrypt*` 或 `shared/toothpacket.options` 之后，在本地 `firmware/` 下执行过一次 `idf.py reconfigure` 再跑这两个脚本。

## 日志级别

日志模式在 `idf.py menuconfig` 的 `ToothBridge → Log build mode` 选择，默认 `Production`。逐包 VERBOSE 日志会在控制台 UART 上阻塞 BLE 与 packet 任务，增加输入延迟，所以发布构建保持默认值：

| 模式 | 配置项 | 行为 |
|---|---|---|
| Debug | `CONFIG_TOOTHPASTE_LOG_DEBUG` | 全量 VERBOSE。输出包元数据、状态迁移与握手计时，不输出原始会话密钥、会话盐或键盘明文 |
| Testing | `CONFIG_TOOTHPASTE_LOG_TESTING` | INFO。SESSION 与 BLE_AUTH 两个 tag 压到 ERROR，减少配对细节 |
| Production（默认） | `CONFIG_TOOTHPASTE_LOG_PROD` | 只输出 ERROR |

调试时运行 `idf.py menuconfig`，在 `ToothBridge → Log build mode` 选 `Debug` 后重新编译。

原始共享密钥与会话盐是独立开关，和日志级别无关。默认关闭，需要逐字节比对时用 `idf.py menuconfig` 打开 `ToothBridge → Print raw session secrets`（`CONFIG_TOOTHPASTE_LOG_UNSAFE_CRYPTO_SECRETS`）并重新编译。这个值写入当前构建的 `sdkconfig_<变体>`，那个文件已 gitignore，本机打开不会进版本库。入库的 `firmware/sdkconfig` 与 `sdkconfig.defaults*` 若打开它，`tools/check_crypto_policy.py` 会失败。打开后得到的串口日志不能外传。

`configure_log_levels()` 必须在 `initArduino()` 之后调用——Arduino 初始化会把日志级别重置（`main.cpp` 有注释说明）。

新增日志放在状态迁移与消息完成点，不要放进分片收发循环。BLE 空口有时间预算，DEBUG 构建下每片一行日志会拖慢握手。

握手分片行有一个例外：`ble_taskexec.cpp` 的 `shouldLogFragment()` 让 `HANDSHAKE fragment` 与 `Suite-2 fragment` 两条 DEBUG 行只打首个分片和每第 8 片。以 104 B 分片为例（19 + 16 + 32 片），一次 suite-2 握手原来写 64 行进度日志，占 7.6 s 握手窗口里的 0.61 s UART 时间（115200 8N1）；节流后是 9 行、约 0.09 s。固件在 CHALLENGE 下发 `maxHandshakeFragmentBytes` 后，MTU 517 的链路客户端按 420 B 分片（5 + 4 + 8 片），进度行随分片数下降。代价是一行丢失时看不出卡在第几片，`HANDSHAKE reassembly timeout` 行仍然报告超时。消息完成行（`HANDSHAKE complete` / `Suite-2 handshake complete`）和拒绝行不受节流。`packetTask` 的 `HANDSHAKE raw=` 外层包日志仍是每包一行，它记录的是 ATT 写入大小与 suite，不是重组进度。

连接参数与 MTU 的 INFO 行：`connected` / `interval updated` 报告实际生效的连接间隔，`mtu updated conn=%u mtu=%u handshakeFragment=%u` 报告协商后的 ATT MTU 和当前链路允许的握手分片字节数。MTU 交换未完成或低于 146 时 `handshakeFragment=0`。

2026-12-20 实测（16 MB flashenc + eFuse 变体，日志上限 INFO，ATT MTU 517，Python 探针作为发射端）：CHALLENGE 下发 420 B，客户端三条消息按 5 + 4 + 8 片发送；`Suite-2 begin` → `Suite-2 active` 约 0.60 s；`Suite-2 offer` 的 `send=160 ms`，其中 ML-DSA-65 签名约 85 ms，其余为通知与日志；`verify=35 ms`。7.6 s 是 104 B 分片、未请求短连接间隔时的历史基线，不能与这个数值直接相减比较。

同一配置下把 `CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU` 设为 185 和 200 的测试构建（`ble.cpp` 的 `BLEDevice::setMTU()` 使用该配置值）：MTU 185 时日志为 `mtu updated conn=1 mtu=185 handshakeFragment=89`，suite 2 在 AUTH 预检阶段回 `HANDSHAKE_MTU_TOO_SMALL (13)`；MTU 200 时下发 104 B，19 + 16 + 32 片完成 suite 2 握手。

## 日志里的会话编号

固件不分配 `s<n>`。发射端把编号放在 AUTH 的 `DataPacket.clientSessionId` 里（见 [PROTOCOL.md](PROTOCOL.md)），固件收到后写入本连接后续第一方日志行：`s=3 conn=1 disconnected`。规则如下：

- 连接建立到 AUTH 之间，以及客户端没提供时，打印 `s=-`。
- 断开行保留编号，之后回到 `s=-`。
- 只有 `BLE`、`BLE_TASK`、`BLE_AUTH`、`BLE_V2`、`BLE_V3`、`MSC_SPIKE` 六个 tag 带。NimBLE 自己的行不带。
- 这个值只用来关联日志，不参与鉴权，也不能用来决定是否接受一个包。

这六个 tag 加日志时用 `ble.h` 的 `BLE_LOGx` 或 `mscSpike.h` 的 `MSC_LOGx`。直调 `ESP_LOGx` 的行没有 `s=`，按会话过滤时会漏掉。`PQC_ID`、`MSC_DISKIO`、`MSC_FILES` 仍然直调。它们只在开机阶段输出，那时还没有连接编号。

## 按钮交互

BOOT 键（GPIO0）由 `hwUI` 组件自己的 FreeRTOS 任务 `hwUITask` 每 10 ms 轮询一次状态机。任务在 `hwUIBegin()` 里创建，回调在 `main.cpp` 注册：

| 操作 | 行为 |
|---|---|
| 单击 | 仅在 PAIRING 状态下有效：经 USB HID 重发一次本机配对码（打字输出可能不完整，这是补发手段） |
| 长按 10 秒 | 进入配对模式。约 5 秒后，suite-2 配对码（身份承诺）被输入到当前聚焦的文本框 |
| 双击 | `hwUI` 能识别该事件，当前无绑定 |

长按时长等常量在 `hwUI/hwUI.cpp` 顶部。

### hwUI 任务与内部 RAM 预算

2026-12-09 之前，SuperMini 上长按 BOOT 没有反应。根因是 `xTaskCreate` 失败，按键任务从未被创建。本节记录实测数字与两处修复。

**症状。** HEAD `0f5e80a` 的构建长按 BOOT 15 秒，LED 保持黄色（`UNPAIRED`），不进 `PAIRING`。BLE 日志只有 `Suite-2 label is not enrolled`，没有 `Entering pairing mode`。0.15.0 发布版同一操作正常。

**根因。** `hwUIBegin()` 的 `xTaskCreate(hwUITask, "hwUI", 8192, nullptr, 5, nullptr)` 返回 `-1`（`errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY`）。任务栈只从内部 RAM 分配，调用时最大连续块只有 7680 B，装不下 8192 B 栈加约 120 B TCB。任务不存在，`pinMode(GPIO0)` 也没有执行，按键没有任何代码在读。

**内部 RAM 实测。** 仪器化构建，`MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT`：

| 阶段 | `int_free` | `int_largest` |
|---|---|---|
| `app_main` 入口 | 165763 | 63488 |
| `hidSetup()` 后 | 143483 | 63488 |
| `bleSetup()` 后 | 16607 | 8704 |
| `sec.init()` 后 | 14967 | 7680 |

`hidSetup()` 这一行含 TinyUSB 和键盘任务的 13180 B。`mscSpikeInit()` 自己占 5580 B，其中 `bringUpVolume()` 一项 4872 B，加密自检 376 B，其余在 `StorageManager` 构造和 diskio 绑定时分配，部分在退出前已归还。`bleSetup()` 的 PQC 身份和 NimBLE 占约 126.9 KB，是最大的一块。

坏范围落在 `6a3dd80..0f5e80a` 的存储提交里。存储层的 5.6 KB 永久占用把预算压到刚好不够：创建任务时最大连续块 7680 B，比需要的约 8312 B 少 630 B。这不是某一行写错，而是内部 RAM 预算不足。`bleSetup()` 之后只剩 16607 B，任何一个几 KB 的新增占用都会触发问题。0.15.0 没有存储层，同一位置够一块 8 KiB 栈。

**第一次修复：让任务装得下。**

- 任务栈改为 5120 B（`kHwUITaskStackBytes`）。实测峰值占用 2184 B，含回调与当时的诊断日志。
- `hwUIBegin()` 返回 `bool` 并检查 `xTaskCreate` 返回值。失败时打错误日志，`main.cpp` 把 LED 常红，不再静默失败。
- 删除主循环轮询的临时方案 `hwUIPoll`。

**`bleSetup()` 的内部 RAM 去向。** 2026-12-09 仪器化构建，每个调用后读一次 `MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT`。单行数字是调用返回瞬间的快照（临时任务栈可能尚未回收），首尾合计 `bleSetup()` 占 126868 B：

| 阶段 | 减少 | 占比 | 说明 |
|---|---|---|---|
| `handshakeTransportInit()` | 88 | — | 重组缓冲 |
| `createPacketTask()` | 33128 | 26.1% | PacketWorker 的 32 KiB 内部栈 + TCB |
| `startKeyboardTask()` | 0 | — | `hidSetup()` 已创建过键盘任务 |
| `initPqcIdentity()` | 25572 | 20.2% | 含 24576 B 的 PqcIdentity 临时任务栈（快照时未回收）；另有 98308 B PSRAM 给 PqcWorker 的 96 KiB 栈 |
| `BLEDevice::init()` | 53936 | 42.5% | 见下一行拆分 |
| ├ 控制器 | 8256 | 6.5% | `esp_bt_controller_init/enable` |
| ├ NimBLE 主机堆 | 36168 | 28.5% | `esp_nimble_init()`：msys 池、ACL 缓冲、主机结构 |
| └ 主机任务 + 存储 | 9520 | 7.5% | `ble_store_config_init()`、8192 B 主机任务栈、同步等待 |
| Server + Service | 1092 | 0.9% | Arduino BLE 包装对象 |
| 16 个 Characteristic | 10740 | 8.5% | 3 个功能特征 + 13 个身份分片 |
| Service start + 广播 | 2312 | 1.8% | |

主机堆和 GATT 特征是 `bt_osi_mem_*` 分配的，正是下面能搬走的部分；任务栈、控制器和 NPL 原语不在其中。

**第二次修复：把 NimBLE 主机分配移到 PSRAM。** `sdkconfig.defaults` 增加 `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y`。`bt_osi_mem_malloc/calloc` 改从 `MALLOC_CAP_SPIRAM` 取；主机任务栈（`xTaskCreate`）、控制器内存和 NPL 原语（`bt_osi_mem_malloc_internal`，带 DMA 能力）仍留在内部 RAM。

同一仪器化构建的对照：

| 指标 | 改前 | 改后 |
|---|---|---|
| `bleSetup()` 后 `int_free` | 16683 | 54031 |
| `bleSetup()` 后 `int_largest` | 8704 | 23552 |
| `bleSetup()` 总占用 | 126868 | 89540 |
| 启动完成（`hwUIBegin()` 后）`int_free` / `int_largest` | —（任务创建失败） | 46911 / 23552 |

最后一行来自 `main.cpp` 在 `hwUIBegin()` 之后的常驻日志 `internal heap after boot: free=… largest=…`，不需要重新埋点就能看到余量。8 KiB 的连续请求现在有约 2.8 倍余量。

**验收（最终固件，2026-12-09）。** 三项都通过：

1. 不接 BLE 客户端，长按 BOOT 15 秒，LED 黄变紫；日志出现 `Entering pairing mode` 与 `Pairing commitment: …`。
2. suite-2 重新认证 + VERIFY/PONG + 256 KB 文件传输 PASS，主机侧 SHA-256 一致；吞吐 14.3 KiB/s（0.11.1 基线 14.2 KiB/s，无可测退化）。
3. MSC 卷 `TOOTHBRIDGE` 枚举，RO=1，卷内文件可读。

`tools/ble_file_probe.py` 会先尝试 suite-2 认证（读只读身份分片，用 `identity_v3.json` + `board_identity.bin`），没有 suite-2 身份时才回退到旧 ECDH 路径。数据包的 `cryptoSuite` 必须与会话一致，否则固件按降级尝试丢弃。

**不要再走的路。**

- 把 `hwUIBegin()` 提前到 `hidSetup()` 之前：总占用不变，只是把同样的 8 KiB 需求挪到 BLE 之前，NimBLE 主机任务栈的余量反而更小。
- 继续缩小 hwUI 栈：5120 B 已是实测峰值 2184 B 的 2.3 倍，再缩只是把失败方式从“任务不存在”换成“栈溢出重启”。
- 换更大 flash/PSRAM 的板子：内部 SRAM 固定 512 KB，仓库里 8 MB 变体的内部 RAM 配置与 SuperMini 相同。
- 用 `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` 把普通的 4–16 KB 分配推到 PSRAM：这次没用到。NimBLE 的 `bt_osi_mem_*` 走显式 caps，不受该选项影响，收益不明确。

## LED 状态

LED 驱动是 `rgbRMT` 组件，状态由 `stateManager` 的回调着色，主循环调用 `led.blinkUpdate()` 刷新闪烁。

| 颜色 | 状态 | 含义 |
|---|---|---|
| 橙 | NOT_CONNECTED | 广播中，等待连接 |
| 黄（暗） | UNPAIRED | 已连接，对端未认证 |
| 紫闪 1 s → 常紫 | PAIRING | 配对模式：闪紫约 5 s 后配对码经 USB 输出，常紫 = 等待对端身份 |
| 青（暗） | READY | 认证完成，可接收加密数据 |
| 红闪 0.5 s | DISCONNECTED | 对端断开（异常断开自动重新广播） |
| 蓝闪 0.5 s | DROP | 包被丢弃：长度不足 / 队列满 / 解密失败——排障时最有用的信号 |
| 红常亮约 3 s → 橙 | ERROR | 处理出错后自动复位状态 |

解密失败的 DROP 同时经响应特征发一条 DECRYPT_FAILED 通知（每次连接只发第一条），网页端据此提示重新配对。

## 生成 ToothPacket 代码

固件侧 protobuf 代码在 `components/toothPacket/toothpacket.pb.c/h`，由 nanopb 从 `shared/toothpacket.proto` 生成，不要手改。

重新生成（在 `shared/` 目录执行）：

```bash
protoc -I. --nanopb_out=<仓库路径>/firmware/components/toothPacket toothpacket.proto
```

三个注意点：

- 同目录的 `toothpacket.options` 把变长字段编译成静态数组（字段上限的权威来源）。nanopb 生成命令必须在 `shared/` 目录内运行，它无法单独指定 `.options` 位置（`firmware/README.MD` 有说明）。
- **字符串字段的 `max_size` 含结尾 NUL。** `max_size:121` 生成 `char name[121]`，实际容纳 120 字节内容；`pb_dec_string` 对第 121 个内容字节报 `string overflow`，整个 EncryptedData 解码失败。所以 `.options` 里的数字总比协议文档承诺的字节数大 1。改完跑 `tools/test_file_begin_bounds.sh` 确认。
- Web 侧另有一套生成代码（`web/src/services/packetService/toothpacket/`，`npm run protoc`），生成命令与共享源文件见 [WEBAPP.md](WEBAPP.md)「Protobuf 生成」。`.options` 只影响固件；改上限时两处都要重新生成，并用上面那两个边界脚本 + `npx vitest run` 各验一次。
