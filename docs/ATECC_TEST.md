# ATECC608B 测试指南

本文说明如何验证板上的 ATECC608B 是否可用。适用于新焊芯片来料核验、换片后复测和 ATECC 相关故障排查。

测试默认只读：不写配置区，不上锁，不生成持久密钥。写入配置区和锁定配置区是单独的步骤，不在只读测试里做。

## 基本事实

- 目标芯片：ATECC608B，I2C 地址默认 7-bit `0x60`（8-bit `0xC0`），见 `firmware/sdkconfig.defaults` 的 `CONFIG_ATCA_I2C_ADDRESS`。
- I2C 引脚：默认 SDA=GPIO41、SCL=GPIO40、100 kHz，见 `firmware/sdkconfig.defaults` 的 `CONFIG_ATCA_I2C_*`。换板时以对应变体的配置为准。
- 固件用法：`SecureSession` 使用 `atcab_genkey()`、`atcab_ecdh_base()`、`atcab_random()`、`atcab_kdf()`。`SlotManager` 的 `ATECC_SLOTS` 是 slot 0–7，见 `firmware/components/SecureSession/SlotManager.h`。
- 新芯片默认状态：配置区和数据区通常都未锁定（`LockConfig=0x55`、`LockValue=0x55`），槽位是出厂默认配置。固件需要的 8 个 ECC 槽必须先按模板写入配置并锁定，才能使用。
- CryptoAuthLib 组件位于 `firmware/components/esp-cryptoauthlib`，版本由子模块锁定。

## 准备工作

### 探针固件

准备一个独立的 ESP-IDF 探针工程，依赖 `esp-cryptoauthlib`。探针只跑测试，不参与 ToothBridge 主构建。可以放在 gitignore 的 `.debug/atecc_probe` 下。

探针至少完成以下检查：

1. I2C 扫描 `0x08..0x77`，记录应答地址。
2. `atcab_info()`：确认 `status=0`，记录 4 字节。
3. `atcab_read_serial_number()`：确认 `status=0`，连续读 100 次，每次与第一次逐字节比较。
4. `atcab_read_config_zone()`：读 128 字节配置区并打印全部字节。
5. `atcab_selftest(SELFTEST_MODE_ALL, 0, &result)`：确认 `status=0` 且 `result=0`。
6. `atcab_sha(3, "abc", digest)`：与标准 `SHA-256("abc")` 比较。
7. `atcab_verify_extern()`：用主机生成的 P-256 有效签名和篡改签名各测一次。
8. `atcab_random()`：记录返回值和 `LockConfig` 状态，按下一节解释，不要直接判故障。
9. `atcab_get_pubkey()`、`atcab_genkey()`：记录状态。出厂默认配置下返回 `-12` 属于预期，见「常见误判」。

`ATCAIfaceCfg` 必须放在静态或全局存储里。`atcab_init()` 保存的是配置指针，不是拷贝：

```cpp
static ATCAIfaceCfg s_cfg;

static ATCA_STATUS init_device(uint8_t address, uint8_t info[4])
{
    s_cfg = cfg_ateccx08a_i2c_default;
    s_cfg.atcai2c.address = address;
    ATCA_STATUS st = atcab_init(&s_cfg);
    if (st != ATCA_SUCCESS) return st;
    return atcab_info(info);
}
```

如果把 `ATCAIfaceCfg` 定义在辅助函数栈上，`atcab_init()` 返回后配置对象失效。表现通常是第一条命令正常，后续命令返回 `-13`（收到的响应像 wake token）或 `-16`（I2C 通信失败）。不要把它误判成芯片或焊接故障。

探针的 `sdkconfig.defaults` 要打开目标芯片需要的 ATECC 配置。项目代码里 `cfg_ateccx08a_i2c_default` 的地址、引脚和速率来自 `CONFIG_ATCA_I2C_*`。如果探针同时用 `driver/i2c_master.h` 做地址扫描，不要再启用 `CONFIG_ATCA_I2C_USE_LEGACY_DRIVER`，ESP-IDF 会拒绝在同一构建里混用两套 I2C 驱动。

### 烧录前备份

探针会覆盖板子的 app 分区。烧录前先读取并保存原 app 分区内容：

1. 从当前板型的 `partitions_*.csv` 查 app 偏移和大小。例如 16 MB flashenc 布局的 `factory` app 在 `0x20000`，见 `firmware/partitions_16mb_storage_flashenc.csv`；8 MB 版见 `firmware/partitions_8mb_storage_flashenc.csv`。
2. 进入下载模式后，用 esptool `read_flash` 备份 app 分区到本地文件。加密板上读回的是 flash 原始字节。
3. 烧入明文探针时，加密板必须带 `--encrypt`。偏移使用对应 `flash_args` 里的 app 偏移。
4. 测试结束后把备份写回 app 分区。备份已是原始字节，写回时**不要**再加 `--encrypt`。也可以改用同配置变体编译出的 `ToothBridge.bin` 加 `--encrypt` 重刷。

恢复后确认板子回到原固件：UART 启动日志出现 `Project name: ToothBridge`，`lsusb` 出现 `cafe:0001`。`cafe:0001` 是固件自定义的 USB 身份，定义在 `firmware/components/espHID/tudconfig.cpp`，只说明当前在跑 ToothBridge 固件。

板子正常跑 ToothBridge 时原生 USB 是 HID 设备。探针不初始化 HID 时，原生 USB 保持 USB-Serial/JTAG 枚举。进入下载模式可以用 BOOT+RESET，也已经枚举出 USB-Serial/JTAG 时可以用 esptool 的 `usb_reset`。BOOT+RESET 进入的下载模式需要按板子的 RESET 键退出。

串口日志走 UART0，波特率 115200。用 USB 转串口适配器连接 UART0，并在复位前启动抓取：

```bash
python tools/uart_capture.py --port <串口设备> --seconds 30 --out .debug/uart_atecc_probe.log
```

`--port` 按实际设备替换。适配器没有接入 EN/DTR 时，`--reset` 无效，需要手动按 RESET。

## 只读检查项

### 身份与配置区

在探针日志里按顺序检查：

| 检查项 | 预期 | 说明 |
|---|---|---|
| I2C 扫描 | 仅 `0x60` 应答 | 其它地址应答时先确认总线上还有哪些器件 |
| `atcab_info` | `status=0` | ATECC608 系列的 `revision[2]` 是 `0x60`。实测 ATECC608B 为 `00 00 60 03` |
| 序列号 | `status=0`，9 字节 | 不同芯片值不同，只需每次读取稳定一致 |
| 配置区 | 128 字节全部可读，`status=0` | 配置区只有 88 字节可读说明不是 ATECC608 系列 |
| 锁定字节 | 读配置区偏移 `0x56`、`0x57` | `0x55` 表示未锁，非 `0x55` 表示已锁 |
| 自检 | `atcab_selftest` 状态 0，`result=0x00` | `result` 是失败位图，0 表示全部通过 |

读取锁定状态时用 `atcab_is_locked(LOCK_ZONE_CONFIG, ...)` 和 `atcab_is_locked(LOCK_ZONE_DATA, ...)`。这两个常量定义在 `calib_command.h`。直接传 `ATCA_ZONE_DATA` 等 zone 常量会返回 `-30`（`ATCA_BAD_PARAM`），这是调用参数错误，不是芯片错误。

出厂默认配置里只有 slot 0–2 配成 ECC 私钥槽。它们的 `SlotConfig` 默认值包含 ECC 签名位，但没有启用 `ATECC_SLOT_CONFIG_GEN_KEY_MASK`。slot 3–7 的 `KeyConfig.KeyType` 不是 P-256 ECC 类型。固件需要 slot 0–7 全部作为 ECC 私钥槽，并且启用 GenKey 和 ECDH，因此必须先写入配置并锁定。

### 密码算法

用已知答案验证计算路径：

- `SHA-256("abc")` 应为 `ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad`。
- 用主机生成一组 P-256 密钥和签名。`atcab_verify_extern(hash, signature, public_key, &verified)` 的 `hash` 参数是待验消息的 32 字节 SHA-256 摘要。有效签名应返回 `status=0`、`verified=true`。把签名翻 1 bit 后应返回 `verified=false`。
- 主机可以用 Python `cryptography` 生成测试向量。公钥取 X、Y 各 32 字节拼接成 64 字节。签名把 DER 的 r、s 各转成 32 字节大端后拼接。

不要在只读阶段用 `atcab_ecdh_tempkey()` 或 `atcab_genkey()` 判断 ECC 是否正常。默认配置下这两类命令会返回 `-12`（`ATCA_EXECUTION_ERROR`），原因是槽位策略和命令前提条件不满足。只读阶段用 `atcab_verify_extern()` 验证 ECC 引擎。

### 焊接与总线稳定性

连续做 100 次 `atcab_read_serial_number()`。每次 `status` 都为 0，且返回内容完全一致，说明当前 I2C 链路和焊接稳定。

出现偶发 `-16`、CRC 错误或内容不一致时，按以下顺序排查：

1. 检查 GND、VCC、SDA、SCL 的焊接和上拉电阻。
2. 检查 I2C 引脚是否与当前变体配置一致。
3. 确认 UART 抓包线和调试线没有松动，日志缺行不等于芯片错误。
4. 降低 I2C 速率或缩短连线后复测。

### 随机数

配置区未锁定时，`atcab_random()` 返回固定的 `FF FF 00 00 FF FF 00 00 ...` 序列。`atcab_nonce_rand()` 和不同 Random mode 也返回同一序列。这是 ATECC608 的文档化行为，不是 RNG 故障。

ATECC608 数据手册的 Random Command 一节写明：配置区锁定前，RNG 输出 `0xFF, 0xFF, 0x00, 0x00` 用于测试，配置区锁定后才输出真实随机数。Ledger 的 N3xt 研究报告和开源项目 `electronicayciencia/ATECC608-Tools` 也记录了这个行为。

要验证真实随机数，必须先把配置区永久锁定。只读测试不执行锁定，因此只记录“未锁定芯片返回固定测试序列”。

## 结果判读

| 现象 | 含义 | 下一步 |
|---|---|---|
| I2C 地址 `0x64` 应答，`Info` 返回 `00 02 00 09`，配置区只能读到 88 字节，GenKey 返回 `-46` | 芯片行为像 ATSHA204A，不是 ATECC608B | 退回供方换片 |
| `0x60` 应答，`Info` 返回 `00 00 60 03`，配置区 128 字节可读 | ATECC608B 身份与配置区正常 | 继续做算法检查和稳定性检查 |
| 第一条命令成功，后续命令返回 `-13` 或 `-16` | 探针的 `ATCAIfaceCfg` 生命周期错误或总线/唤醒异常 | 把配置对象改为静态/全局后复测 |
| 未锁定状态下 `Random` 返回 `FF FF 00 00...` | 正常的前锁定测试模式 | 不要判 RNG 故障。锁定配置后再验证真实随机数 |
| 未锁定状态下 `atcab_genkey()`、`atcab_ecdh_base()` 返回 `-12` | 默认槽位配置未启用 GenKey/ECDH | 完成配置写入和锁定后再测 |
| 连续 100 次读序列号全部成功且内容一致 | 焊接和 I2C 链路稳定 | 可继续后续测试 |
| 连续读出现 CRC、`-16` 或内容漂移 | 焊接、接线、上拉或速率问题 | 检查硬件连接后复测 |
| 状态码 `-30` | 主机侧参数错误 | 检查 zone、长度和常量 |
| 状态码 `-46` | 器件拒绝 opcode 或参数 | 先确认芯片型号和命令参数 |

常用状态码来自 `firmware/components/esp-cryptoauthlib/cryptoauthlib/lib/atca_status.h`：

- `0`：`ATCA_SUCCESS`
- `-12`：`ATCA_EXECUTION_ERROR`，芯片拒绝执行，通常是状态或配置策略不满足
- `-13`：`ATCA_WAKE_SUCCESS`，响应帧被解析成 wake token
- `-16`：`ATCA_COMM_FAIL`，I2C 传输失败
- `-30`：`ATCA_BAD_PARAM`，主机侧参数错误
- `-46`：`ATCA_PARSE_ERROR`，芯片认为 opcode 或参数非法

## 已知误判

- **把未锁定芯片的固定 RNG 序列当成芯片坏。** 配置区未锁定时这是正常行为，先读 `LockConfig` 和 `LockValue`。
- **把 GenKey 返回 `-12` 当成 ECC 坏。** 出厂默认槽位没有开 GenKey 和 ECDH，先查 `SlotConfig` 和 `KeyConfig`。只读阶段用 `atcab_verify_extern()` 验证 ECC 引擎。
- **把探针的 `ATCAIfaceCfg` 野指针当成芯片或焊接故障。** 它会让第一条命令通过，后续命令全部异常。先确认配置对象生命周期。
- **把 UART 线断开期间的空白日志当成测试失败。** 抓包前确认适配器连接，抓包后确认日志里有探针开始标记。
- **把 `-30` 当成芯片错误。** `atcab_is_locked()` 要求 `LOCK_ZONE_CONFIG` 和 `LOCK_ZONE_DATA`，不是 `ATCA_ZONE_*`。

## 配置写入与锁定边界

只读测试通过后，芯片可以认为硬件正常。要用于 `8MB_ATECC_SD` / `16MB_ATECC_SD` 固件，还需要写入并锁定配置区：

1. 按目标策略生成完整 128 字节配置。固件需要 slot 0–7 为 ECC 私钥槽，`KeyConfig` 包含 `Private=1`、`KeyType=4`（P-256），`SlotConfig` 至少启用 `GEN_KEY`、`ECDH` 和 `IS_SECRET`。
2. ATECC 发布变体默认启用 `TOOTHPASTE_ATECC_IDENTITY_WRAP`，配置模板必须把 `TOOTHPASTE_ATECC_KEK_SLOT`（默认 15，范围 8–15）配成可读的数据槽：`KeyConfig.Private=0`，`SlotConfig.IsSecret=0`、`EncryptRead=0`、`WriteConfig.Encrypt=0`，`KeyConfig.Lockable=1`。2026-12-20 的新芯片是出厂默认配置：slot 8–14 是 `SlotConfig=0x0000`、`KeyConfig=0x003c` 的普通数据槽，slot 15 是 `SlotConfig=0x8faf`（`IsSecret=1`、`LimitedUse=1`、`WriteConfig=0x8`），不能直接当 KEK 槽，必须在锁定配置区前按模板改写。默认槽位不可用、配置不匹配或槽未锁定时，固件拒绝该 KEK。已有 v1 明文身份时保留原身份并在启动日志输出 `WARN`。新身份生成或 `ver=2` 加载失败，日志写明原因，suite 2 不可用。
3. 写入配置区，读回逐字节确认。
4. 单独锁定配置区。锁定不可逆，锁定前确认模板。
5. 锁定配置区后重新执行 `atcab_random()`，确认两次输出不同且不是固定测试序列（`FF FF 00 00` 重复）。配置区未锁时不能生成 KEK，否则每块板得到同一把 KEK。
6. 配置区锁定后、数据区锁定前，用 `atcab_random()` 生成每芯片 KEK 并写入 `TOOTHPASTE_ATECC_KEK_SLOT`。
7. 锁定数据区。锁定不可逆。数据槽 `Read` 和 `ECDH` 都要求数据区已锁；未锁时二者返回 `-12`。**数据区锁定不会单独锁住槽位**，未锁的槽在 `WriteConfig=0` 时仍可被 Write 覆盖。数据区锁定后 `GenKey` 不再生成新私钥，只返回已有私钥对应的公钥，slot 0–7 的私钥固定；当前固件的新配对走 suite 2，不调用 `GenKey`，旧 v1/v2 重连只对已有槽位做 ECDH。
8. 单独锁定 KEK 槽：`atcab_lock_data_slot(TOOTHPASTE_ATECC_KEK_SLOT)`。锁定后写该槽返回 `-12`，`SlotLocked` 对应位清零。
9. 数据区与 KEK 槽锁定后读回 KEK 逐字节比对，再测 `atcab_ecdh_base()` 和 `atcab_genkey()`，确认槽位路径可用。
10. 打开 `TOOTHPASTE_ATECC_DIAG` 的构建会在启动时只读打印上述配置区字段、序列号、计数器初值和两次 `atcab_random()` 结果，可用于确认模板和锁定状态。诊断代码不写配置区、不锁槽、不碰数据区。

ATECC 固件启动时先执行诊断（若启用 `TOOTHPASTE_ATECC_DIAG`），再执行 RNG 自检。自检要求配置区已锁，并连续调用两次 `atcab_random()`：两次都必须成功、非全零、不是固定测试序列 `FF FF 00 00` 重复，且两次结果不同。配置区未锁、芯片缺失、I2C 失败或自检失败时，`SecureSession::init()` 失败并停止启动：红灯常亮，不初始化 HID，不广播 BLE，串口日志写明 `toothRngStatusName()` 返回的原因和具体 `atcab` 状态。配置区已锁但数据区未锁或 KEK 槽为空、未锁定时，RNG 可用，固件继续启动。已有 v1 明文身份时保留原身份并输出 `WARN`，新身份生成失败且不写明文身份，suite 2 不可用。运行期 `toothRngFill()` 从芯片取样失败（I2C 错误、全零或固定测试序列）时，当前操作失败且整个输出缓冲区清零，不回落到 ESP32 RNG；未初始化或参数错误直接返回错误、不触碰输出缓冲区。所有第一方 `atcab_*` 调用经 `toothRng` 的同一把递归互斥锁串行化。诊断变体在 RNG 自检之前运行，因此未锁配置区的芯片仍能在 UART 上看到配置区和两次随机数输出。

自动化工具 `tools/atecc_provision` 固化了第 1–9 步：写入并校验模板、锁定配置区、生成并写入 KEK、锁定数据区和 KEK 槽、读回校验；对已配置芯片只做校验不覆盖。构建、烧录和板型差异处理见该目录的 `README.md`。

2026-12-20 在 ATECC608B 上验证过的 128 字节配置模板如下，其余字段保持出厂值：

| 槽位 | SlotConfig | KeyConfig | 说明 |
|---|---|---|---|
| 0–7 | `0x2187` | `0x0033` | `ExtSig + IntSig + ECDH + IsSecret + GenKey`，`WriteConfig=2`；`Private=1`、`PubInfo=1`、`KeyType=4`（P-256）、`Lockable=1` |
| 8–14 | `0x0000` | `0x003c` | 保持默认普通数据槽 |
| 15 | `0x0000` | `0x003c` | KEK 数据槽：可读，`Private=0`、`IsSecret=0`、`EncryptRead=0`、`WriteConfig.Encrypt=0`、`Lockable=1` |

锁定阶段对命令的影响（同一颗 ATECC608B 实测，返回码单位为 CryptoAuthLib `ATCA_STATUS`）：

| 状态 | 数据槽 `Read`/`Write` | `GenKey` | `ECDH` | `atcab_random()` |
|---|---|---|---|---|
| 配置区、数据区均未锁 | `Read -12`，`Write -12` | `-12` | `-12` | 固定 `FF FF 00 00` 序列 |
| 配置区已锁、数据区未锁 | `Read -12`，`Write 0`（对未单锁槽） | slot 0–7 成功 | `-12` | 真实随机数 |
| 配置区、数据区已锁、槽未单锁 | `Read 0`，`Write 0`（仍可覆盖） | 成功，但只返回已有私钥的公钥，不生成新私钥 | `0` | 真实随机数 |
| 配置区、数据区已锁、该槽已单锁 | `Read 0`，`Write -12` | 不变 | `0` | 真实随机数 |

- `atcab_is_locked(LOCK_ZONE_CONFIG/LOCK_ZONE_DATA)` 为 true 时，`LockConfig`/`LockValue` 读数为 `0x00`；未锁为 `0x55`。
- `SlotLocked` 字段每个槽一位，**位为 1 表示未锁，位为 0 表示已锁**（`atcab_is_slot_locked()` 取反）。`atcab_lock_data_zone()` 不会自动把各槽的 `SlotLocked` 位清零。
- 锁定单个槽用 `atcab_lock_data_slot(slot)`，要求 `KeyConfig.Lockable=1`。该操作不可逆；锁定后 `Write` 返回 `-12`，只读命令仍可用。不要为了验证写保护拿还要保留数据的槽做试验。

不要在只读来料测试里顺手锁定配置区或槽位。锁定后槽位策略和现有密钥都不可修改。

## 参考资料

- Microchip ATECC608B 数据手册，Random Command 一节：配置区锁定前 RNG 返回固定测试序列。
- Ledger N3xt 研究报告：`https://www.ledger.com/academy/series/n3xt/research-hardware-wallet-privacy-gap`
- `electronicayciencia/ATECC608-Tools`：`https://github.com/electronicayciencia/ATECC608-Tools`
- 项目 ATECC 实现：`firmware/components/SecureSession/SecureSession.cpp`、`firmware/components/SecureSession/SlotManager.h`
- CryptoAuthLib 源码：`firmware/components/esp-cryptoauthlib`
