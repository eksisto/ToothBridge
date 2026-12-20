# ATECC608B 配置与锁定工具

一次性完成 ATECC608B 的模板写入、KEK 生成写入和锁定，供 `TOOTHPASTE_ATECC_IDENTITY_WRAP` 使用。
适用于未配置或半配置的 ATECC608B；已经配置过的芯片先读回校验，不会覆盖已有 KEK。

## 注意

- 配置区锁定、数据区锁定和 KEK 槽锁定都**不可逆**。运行前确认目标芯片和板型。
- 工具不打印 KEK 明文。
- 需要先初始化仓库子模块 `firmware/components/esp-cryptoauthlib`。
- 默认按 [ToothBridge 定制板](../../hardware/ToothBridge/) `ESP32-S3-WROOM-1(N16R8)` 配置：16 MB flash、ATECC608B 在
  `SDA=GPIO41`、`SCL=GPIO40`、I2C 地址 `0xC0`。8 MB ToothBridge 定制板把 `CONFIG_ESPTOOLPY_FLASHSIZE_*`
  改成 8 MB；其他板型同时改 `CONFIG_ATCA_I2C_*`，再构建。
- 如果主固件改了 `TOOTHPASTE_ATECC_KEK_SLOT`，同步修改 `main/main.cpp` 的 `kKekSlot`。

## 构建与烧录

在仓库根目录执行：

```bash
cd tools/atecc_provision
idf.py -B build build
```

烧录时只把应用二进制写到板子现有固件的 app 分区，保留原 bootloader、分区表和 NVS：

- 标准 16 MB / 8 MB 板（`partitions_16mb_storage.csv` / `partitions_8mb_storage.csv`）和 4 MB 变体，app 偏移为 `0x10000`：

  ```bash
  python -m esptool --chip esp32s3 --port <端口> -b 460800 \
    write_flash 0x10000 build/atecc_provision.bin
  ```

- 16 MB / 8 MB flash encryption 变体 app 偏移为 `0x20000`，必须按 [docs/FIRMWARE_BUILD.md](../../docs/FIRMWARE_BUILD.md)
  带 `--encrypt` 烧录，不要按明文方式覆盖加密镜像（`--flash_size` 按板子改为 16MB 或 8MB）：

  ```bash
  python -m esptool --chip esp32s3 --port <端口> -b 460800 \
    --before no_reset --after no_reset write_flash --encrypt \
    --flash_mode dio --flash_freq 80m --flash_size 16MB \
    0x20000 build/atecc_provision.bin
  ```

  先按 [docs/FIRMWARE_BUILD.md](../../docs/FIRMWARE_BUILD.md) 烧好 ToothBridge 的 bootloader 和分区表；
  不要用本工程自己的分区表覆盖现有 16 MB 布局。

运行完成后，用原来的 ToothBridge 固件重新写入 app 分区。如果板子是空白的，先按
[docs/FIRMWARE_BUILD.md](../../docs/FIRMWARE_BUILD.md) 烧一次 ToothBridge 固件建立 bootloader 和分区表，
再刷本工具做配置。串口输出为 `ATECC_PROV` 日志。

## 日志与结果

串口输出以 `ATECC_PROV` 开头，成功时最后一行是：

```
ATECC_PROV: PROVISIONING COMPLETE: KEK slot 15 is populated and locked
```

完成后再刷回 ToothBridge 固件。要启用身份包装，构建时打开 `CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP=y`，
并确保 `CONFIG_TOOTHPASTE_ATECC_KEK_SLOT` 与本工具使用的槽位一致（默认 15）。

如果配置区已锁但与模板不符，工具会拒绝修改并报错；这种芯片需要换芯片或改回对应模板，无法在本工具里修复。
