# 存储密钥配置与加固变体

本文说明怎么为 ToothBridge 配置设备主密钥和可选的 flash encryption，以及换密钥、丢密钥和格式化后怎么恢复。设计与威胁模型见 [SD_STORAGE_PLAN.md](SD_STORAGE_PLAN.md) 第 5 节。

> 2026-12-14 在 16 MB 板 + 32 GB microSD 上验证了 eFuse 烧录、eFuse 主密钥启动、AES-256 flash encryption 首次加密、development 模式重新加密刷写、NVS 迁移恢复、SD/内部卷格式化和热插拔。8 MB 板尚未在真机验证。release 模式、丢失 eFuse 或 flash encryption 密钥、Windows/macOS 未验证。

## 选择密钥来源

设备主密钥包装每张卡和内部卷的卷密钥。主密钥丢了，所有卷都打不开。来源由 `ToothBridge storage → Device master key source` 选择：

| 选项 | 适用场景 | 防偷卡 | 防偷设备 | 可逆 |
|---|---|---|---|---|
| `TOOTHBRIDGE_KEYSTORE_NVS` | 开发、台架 | 是 | 否。dump flash 能得到主密钥 | 是 |
| `TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC` | 部署 | 是 | 是。eFuse 密钥不能被 CPU 读出 | 否。烧录后不能改 |

两种来源生成的卷互不兼容。切换来源后，旧卷会被判为外来卷。内部卷自动重建，SD 卡要求重新格式化。

## 用 eFuse HMAC 保护主密钥

固件不保存主密钥。启动时它调用 `esp_hmac_calculate()`，用 eFuse 里的 32 字节密钥和固定字符串 `ToothBridge storage master key v1` 算出主密钥。CPU 只能得到 HMAC 结果，读不到 eFuse 密钥。

### 前置检查

1. 确认芯片还没有占用目标 key block。下面的命令列出所有 eFuse：

   ```bash
   espefuse.py --chip esp32s3 --port <端口> summary
   ```

   找到 `BLOCK_KEY0` 到 `BLOCK_KEY5` 和对应的 `KEY_PURPOSE_0` 到 `KEY_PURPOSE_5`。目标 block 必须是空的，`KEY_PURPOSE_n` 为 `USER`。已经写了别的用途的 block 不能复用。换一个空 block，并同步修改固件里的 key id。

2. 芯片进入下载模式。按住 BOOT，点一下 RESET，再松开 BOOT。端口名称按系统不同，Linux 常见 `/dev/ttyACM*`，Windows 是 `COMx`。

3. 确认固件变体里的 `CONFIG_TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC_KEY_ID` 与将要烧录的 block 编号一致。默认是 0，对应 `BLOCK_KEY0`。

### 生成密钥

在离线机器上生成 32 字节随机数：

```bash
openssl rand -out hmac_master.key 32
```

不要用可预测的值，不要复用别的设备的密钥。这个文件决定设备能打开哪些卷。烧录前确认它不是全 0：`burn_key` 只校验 32 字节长度，不校验内容。全 0 会派生出一个任何人都能算出的主密钥。

### 烧录密钥

```bash
espefuse.py --chip esp32s3 --port <端口> \
  burn_key BLOCK_KEY0 hmac_master.key HMAC_UP
```

`burn_key` 默认同时设置读保护和写保护。不要加 `--no-read-protect`。读保护打开后，`espefuse.py dump` 和固件都读不到密钥本身。

烧录完成后按 RESET 退出下载模式。此时设备还没有运行新固件，旧固件仍使用 NVS 主密钥，内部卷和 SD 卡都还能打开。下一次刷入 eFuse 变体后，旧卷才会变成“外来卷”。

### 验证

```bash
espefuse.py --chip esp32s3 --port <端口> summary
```

确认两件事：

- `KEY_PURPOSE_0` 显示 `HMAC_UP`。
- `RD_DIS` 的第 0 位为 1，`WR_DIS` 的 `BLOCK_KEY0` 位为 1。不同 espefuse 版本的显示格式不同，看到这两个字段为“已保护”即可。

这两项只能证明 key block 已写入并受保护，不能证明 key 不是全 0。读保护打开后 `espefuse.py dump` 和固件都读不到内容，所以唯一能拦住全 0 key 的检查在烧录之前。

### 编译和烧录固件

```bash
cd firmware
idf.py -B build_16mb_sd_efuse \
  -D SDKCONFIG=sdkconfig_16mb_sd_efuse \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_mbedtls_sd_efuse" \
  build
idf.py -B build_16mb_sd_efuse -p <端口> flash
```

8 MB [ToothBridge 定制板](../hardware/ToothBridge/)使用同名的 `8mb_*` 文件：`8mb_mbedtls_sd` + `8mb_mbedtls_sd_efuse`，其余步骤相同。使用 ATECC608B 的定制板在 `*_mbedtls_sd` 后再叠 `*_atecc_sd`，否则会退回软件加密路径；与 flash encryption 同时使用时再依次叠 `*_mbedtls_sd_flashenc` 和 `*_mbedtls_sd_efuse`。

烧录前把板子切到下载模式，步骤见 [FIRMWARE_BUILD.md](FIRMWARE_BUILD.md)「烧录」。

首次启动的串口日志应出现：

```text
device master key derived from eFuse HMAC key block 0
```

如果没有烧 key，或 block 的用途不是 `HMAC_UP`，日志是：

```text
master key unavailable: efuse hmac key unavailable or not HMAC_UP
```

这时固件不会挂载或格式化任何卷。HID 和 BLE 仍然工作，文件页没有可用卷。

### 迁移已有设备

1. 在切换前通过 MSC 卷导出需要保留的文件。
2. 烧录 eFuse 密钥。
3. 刷入 eFuse 变体并重启。内部卷会自动重建，SD 卡在 App 里显示“属于其他设备”，确认格式化后才能用。
4. 确认文件页格式化 SD 卡后，重新写入文件。

NVS 里的旧主密钥不会被删除。切回 NVS 变体时，旧固件能重新打开旧卷，但打不开 eFuse 变体写过的卷。eFuse 只换主密钥，不移动 NVS，配对身份保留。flashenc 变体会移动 NVS，配对身份会丢，见下文。

## 可选 flash encryption 变体

这个变体让 ESP32-S3 的 flash encryption 硬件加密 `storage` 分区。内部卷因此跳过软件 XTS 层，避免每个扇区加密两次。SD 卡不受 flash encryption 覆盖，继续用软件 XTS。

### 取舍

- flash encryption 是芯片级功能。eFuse 密钥只在首次启动生成或烧录，release 模式不可逆。
- 标记为 `encrypted` 的分区由硬件透明解密。应用继续用普通 `esp_partition_read/write`。
- 变体只加密 `storage`，`nvs` 仍是明文。要保护 NVS，另开 NVS 加密，见下文「NVS 与配对」。
- 变体不发布到 Release。它需要单独的分区表和烧录步骤，装错会锁住设备。
- 卷头仍然用设备主密钥包装卷密钥。主密钥来源至少要和 flash 密钥一样强。建议叠加 eFuse HMAC 变体。

### NVS 与配对

flashenc 分区表把 `nvs` 从 `0x9000` 移到 `0x10000`，并把 app 移到 `0x20000`。旧 NVS 不在新分区位置，配对身份会丢失，设备需要重新配对。

IDF 在 `CONFIG_SECURE_FLASH_ENC_ENABLED=y` 时默认打开 `CONFIG_NVS_ENCRYPTION`。`*_flashenc` 变体的分区表没有 `nvs_keys` 分区，`nvs_flash_init()` 会返回 `ESP_ERR_INVALID_ARG`，配对和设备名都写不进去。这个变体显式设置 `CONFIG_NVS_ENCRYPTION=n`，保持 NVS 明文。

如果确实要加密 NVS，二选一：

1. 在分区表加 `nvs_keys` 分区，让 flash-encryption 方案存放 NVS 密钥。这会占用额外的 flash。
2. 保留 `CONFIG_NVS_ENCRYPTION=y`，启用 `CONFIG_NVS_SEC_KEY_PROTECT_USING_HMAC=y`，并给 `CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID` 选一个与存储主密钥不同的 eFuse block。

`*_flashenc_release` 变体使用第 2 种方案。它在 `*_flashenc` 上叠加，把 flash encryption 切到 release 模式，并设置 `CONFIG_NVS_ENCRYPTION=y`、`CONFIG_NVS_SEC_KEY_PROTECT_USING_HMAC=y`、`CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID=3`、`CONFIG_TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC=y`、`CONFIG_TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC_KEY_ID=0`。分区表没有 `nvs_keys`，默认的 flash encryption 方案会让 `nvs_flash_init()` 失败，所以必须使用 HMAC 方案。

这个变体第一次启动前要满足两个条件：

- `BLOCK_KEY0` 已烧入存储主密钥，用途为 `HMAC_UP`，步骤见上文「烧录密钥」。
- `BLOCK_KEY3` 为空，或已烧入用途为 `HMAC_UP` 的密钥。block 为空时，NVS security provider 在第一次启动时生成并烧写密钥。这个 block 不能已有其他用途。

NVS 加密和存储主密钥不能共用同一个 eFuse block。AES-256 flash encryption 占用两个空闲 key block。`BLOCK_KEY0` 已烧入存储主密钥时，这两个 block 是 `BLOCK_KEY1` 和 `BLOCK_KEY2`，所以 NVS 默认使用 `BLOCK_KEY3`。

`main.cpp` 在 `nvs_flash_init()` 返回 `NO_FREE_PAGES` 或 `NEW_VERSION_FOUND` 时擦除并重试。分区表移动后 NVS 区可能残留旧 app 数据，这个恢复路径让设备能重新建立配对身份。擦除 NVS 会丢失旧配对。`TOOTHBRIDGE_KEYSTORE_NVS` 下 NVS 还存着存储主密钥，擦除后旧 SD 卡需要格式化。叠了 eFuse 主密钥的变体不受影响，只丢配对。

### 编译

```bash
cd firmware
idf.py -B build_16mb_sd_flashenc \
  -D SDKCONFIG=sdkconfig_16mb_sd_flashenc \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_mbedtls_sd_flashenc" \
  build
```

推荐同时把 eFuse 主密钥叠上：

```bash
idf.py -B build_16mb_sd_flashenc_efuse \
  -D SDKCONFIG=sdkconfig_16mb_sd_flashenc_efuse \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_mbedtls_sd_flashenc;sdkconfig.defaults.16mb_mbedtls_sd_efuse" \
  build
```

release 模式变体把 flash encryption、NVS 加密和 eFuse 主密钥叠在一起：

```bash
idf.py -B build_16mb_sd_flashenc_release \
  -D SDKCONFIG=sdkconfig_16mb_sd_flashenc_release \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_mbedtls_sd_flashenc;sdkconfig.defaults.16mb_mbedtls_sd_flashenc_release" \
  build
```

ToothBridge 定制板的最高防护组合保留 ATECC608B 路径，把 `*_atecc_sd` 插在 `*_mbedtls_sd` 之后、flashenc 和 efuse 之前：

```bash
idf.py -B build_16mb_atecc_sd_flashenc_efuse \
  -D SDKCONFIG=sdkconfig_16mb_atecc_sd_flashenc_efuse \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_atecc_sd;sdkconfig.defaults.16mb_mbedtls_sd_flashenc;sdkconfig.defaults.16mb_mbedtls_sd_efuse" \
  build
```

8 MB 板把 `16mb` 换成 `8mb`。`*_atecc_sd` 必须排在 `*_mbedtls_sd` 后面，否则软件加密会重新打开。

`*_flashenc` 变体默认使用 development 模式，`*_flashenc_release` 使用 release 模式。分区表在 `partitions_16mb_storage_flashenc.csv`（8 MB 板是 `partitions_8mb_storage_flashenc.csv`），`storage` 行带 `encrypted`。bootloader 约 0x8160 字节，放不进默认的 0x8000，所以分区表偏移改成 0x9000，nvs 和 app 一起后移。烧录命令由 `idf.py` 自动生成，不要手动套用其他变体的 0x8000 布局。8 MB 板把命令里的 `16mb` 换成 `8mb`。

### 首次烧录

development 模式允许 ROM 下载模式接收明文。第一次烧录和普通变体一样：

```bash
idf.py -B build_16mb_sd_flashenc -p <端口> flash
```

首次启动时 bootloader 生成 flash encryption 密钥并加密 bootloader、分区表、app 和标记为 `encrypted` 的 `storage` 分区。这个过程可能持续一分钟，期间不要断电。之后：

- 串口日志出现 `storage crypto self-test: pass`。
- 内部卷自动重建为明文 FAT，但它在 flash 上是硬件密文。
- `esp_partition` 读 `storage` 得到明文，直接 dump 整片 flash 得到密文。
- 配对身份丢失，App 里重新配对。换掉主密钥来源（NVS 与 eFuse 互换）会让设备改用另一把主密钥，NVS 密钥源下 NVS 分区移到 0x10000 也一样。旧 SD 卡需要格式化。从 eFuse 变体切到 flashenc + eFuse 时主密钥不变，卡可以继续用。

### 更新已加密设备

development 模式下可以用预加密写入更新 app：

```bash
cd firmware/build_16mb_sd_flashenc
python -m esptool --chip esp32s3 --port <端口> -b 460800 \
  --before no_reset --after no_reset write_flash --encrypt @flash_args
```

或者用 `idf.py -B build_16mb_sd_flashenc -p <端口> encrypted-flash`。不要直接写明文镜像。2026-12-14 在 development 模式实测 `write_flash --encrypt` 成功，重刷后 SD 卷保留。

这版固件给卷头加了 `kHeaderFlagNoSoftwareXts`。旧的内部卷没有这一位，会判为布局不符并重建一次。内部卷是设备缓存，SD 卷不受影响。

### 生产 release 模式

确认 development 模式在目标板上完整跑通后，使用 `sdkconfig.defaults.*_mbedtls_sd_flashenc_release` 构建 release 变体（`16mb` 或 `8mb`）。它在 `*_flashenc` 的基础上设置：

```text
CONFIG_SECURE_FLASH_ENCRYPTION_MODE_RELEASE=y
# CONFIG_SECURE_FLASH_ENCRYPTION_MODE_DEVELOPMENT is not set
CONFIG_NVS_ENCRYPTION=y
CONFIG_NVS_SEC_KEY_PROTECT_USING_HMAC=y
CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID=3
CONFIG_TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC=y
CONFIG_TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC_KEY_ID=0
```

第一次启动前先烧好 `BLOCK_KEY0` 的存储主密钥。`BLOCK_KEY3` 留给 NVS，首次启动时由固件生成并烧写。release 模式会烧写 `DIS_DOWNLOAD_MANUAL_ENCRYPT` 等 eFuse。之后：

- 不能再向 ROM 下载模式发送明文镜像。
- 更新已加密设备用预加密镜像，或通过设备上的 OTA 写入明文镜像。
- development 模式下可以用 `idf.py encrypted-flash` 让 ROM 下载模式在写入时加密。release 模式烧了 `DIS_DOWNLOAD_MANUAL_ENCRYPT` 后这条路径不可用。
- 刷错变体或丢了 flash encryption 密钥，设备无法启动。eFuse 密钥不能读出，也不能重写。

不要把 release 模式固件刷到还需要反复调试的开发板。

### 从软件加密迁移

软件 XTS 卷和 flash encryption 卷的原始字节不同。给已有设备换这个变体前，先清空 `storage` 分区：

```bash
esptool.py --chip esp32s3 --port <端口> erase_region 0x320000 0xCE0000
```

偏移和长度来自 `partitions_16mb_storage_flashenc.csv`；8 MB 板是 `erase_region 0x320000 0x4E0000`，来自 `partitions_8mb_storage_flashenc.csv`。换分区表时按新表计算。也可以整片擦除：

```bash
idf.py -B build_16mb_sd_flashenc -p <端口> erase-flash
```

8 MB 板把 `build_16mb_sd_flashenc` 换成 `build_8mb_sd_flashenc`。

整片擦除会一起删除 NVS、配对身份和 app。擦除后重新烧录并重新配对。

SD 卡不受 flash encryption 影响，仍由软件 XTS 加密。换掉主密钥来源（NVS 与 eFuse 互换）会让设备改用另一把主密钥，NVS 密钥源下 NVS 分区移到 0x10000 也一样。旧卡会被判为外来卷，App 显示“属于其他设备”，确认格式化后才能用。从 eFuse 变体切到 flashenc + eFuse 时主密钥不变，卡可以继续用。

flashenc 分区表把 NVS 从 0x9000 移到 0x10000，旧配对身份不在新分区里，第一次启动后要重新配对。旧 NVS 区（0x9000 开始）不再使用，里面的配对材料不能再被固件读取。

### 验证

1. 启动后内部卷可挂载，`UPLOADS/` 可写。
2. `espefuse.py --chip esp32s3 --port <端口> summary` 显示 `SPI_BOOT_CRYPT_CNT` 已启用，`KEY_PURPOSE_1/2` 为 `XTS_AES_256_KEY_1/2`。
3. 用 `esptool.py read_flash` 读 `storage` 分区，再用工具检查：

   ```bash
   python3 tools/check_ciphertext_dump.py storage_dump.bin --flash-encrypted \
     --partition-offset 0x320000 --partition-size 0xCE0000
   ```

   上面是 16 MB 板的参数。8 MB 板把 `--partition-size` 换成 `0x4E0000`，来自 `partitions_8mb_storage_flashenc.csv`。

   硬件加密会把卷头也加密，所以检查方式是“明文 magic 必须不存在”，不是软件 XTS 那种“卷头 magic 必须存在”。
4. 断电重启后卷仍可打开。

2026-12-14 实测：`SPI_BOOT_CRYPT_CNT=Enable`，`storage` 的 857 个非擦除扇区最低熵 7.48 bit/字节，FAT 标记、测试文件名和 `TBSTOR01` 均为 0 次，`check_ciphertext_dump.py --flash-encrypted` PASS。

## 恢复与故障

| 现象 | 原因 | 处理 |
|---|---|---|
| 串口反复打印 `invalid header` 或 `flash read err` | flash encryption 已开启，却刷入了明文镜像 | development 模式用 `idf.py encrypted-flash` 或 `write_flash --encrypt` 重刷。release 模式用预加密镜像，或通过 OTA |
| `NVS unavailable (ESP_ERR_INVALID_ARG)` / `nvs_open failed: NOT_INITIALIZED` | NVS 加密方案和分区表不匹配：`*_flashenc` 打开了 NVS 加密，或 `*_flashenc_release` 没有使用 HMAC 方案，而分区表没有 `nvs_keys`，或 NVS 分区被旧数据占用 | `*_flashenc` 保持 `CONFIG_NVS_ENCRYPTION=n`。需要 NVS 加密时用 `*_flashenc_release` 的 HMAC 方案，或加 `nvs_keys`。必要时擦除 `nvs` 分区后重新配对 |
| `Failed to write the HMAC key to eFuse` | `CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID` 指向的 block 已有其他用途 | 换一个空 block，并同步修改配置 |
| 配对身份丢失 | flashenc 分区表移动了 NVS，或 NVS 被擦除 | 重新配对。`TOOTHBRIDGE_KEYSTORE_NVS` 下主密钥也在 NVS，旧 SD 卷需要格式化。efuse 变体只丢配对，卷不受影响 |
| `master key unavailable: efuse hmac key unavailable or not HMAC_UP` | eFuse block 没烧、用途不对，或固件 key id 与 block 不一致 | 烧正确的 block，或改固件 key id 后重刷。已有卷可能仍打不开 |
| SD 卡显示“属于其他设备” | 主密钥变了 | 导出旧数据已不可能。确认后格式化卡 |
| 内部卷被自动重建 | 主密钥变了，或分区被擦除 | 内部卷是设备缓存。重新写文件 |
| 写错 eFuse 密钥且已写保护 | 无法恢复 | 只能接受卷数据丢失，格式化后继续使用设备 |

**丢失 eFuse 密钥等于丢失所有卷。** 不要指望从 flash 或卡上恢复。需要克隆设备或留备份时，把 `hmac_master.key` 放进受控的离线保管处。备份和 flash dump 放在一起会让备份失去意义。

## 发布前检查清单

- [ ] 固件是 `TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC` 变体，key id 与已烧录 block 一致。
- [ ] `hmac_master.key` 由 `openssl rand` 生成，烧录前确认不是全 0。
- [ ] `espefuse.py summary` 显示目标 block 的用途是 `HMAC_UP`，读写保护已打开。
- [ ] 如果使用 flashenc 变体，`SPI_BOOT_CRYPT_CNT` 已启用，`check_ciphertext_dump.py --flash-encrypted` PASS。
- [ ] 如果使用 `*_flashenc` 变体，`CONFIG_NVS_ENCRYPTION=n`，串口没有 `NVS unavailable`。
- [ ] 如果使用 `*_flashenc_release` 变体，存储主密钥 block 0 已烧好，NVS HMAC 使用 block 3，串口没有 `NVS unavailable`。
- [ ] 串口首次启动出现 `device master key derived from eFuse HMAC key block N`。
- [ ] 内部卷能挂载，SD 卡格式化后能写入并读回，SHA-256 一致。
- [ ] 直接读 flash 分区看不到文件名和文件内容。
- [ ] 关掉 flash encryption 的变体不要和 flash encryption 变体混刷。
- [ ] 发布说明写明密钥来源、分区表、烧录命令和恢复步骤。
