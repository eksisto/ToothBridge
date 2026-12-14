# microSD 板级接线与评审

本文记录 microSD 插槽的参考接线、引脚约束和换板时要重新确认的项目。固件只从 Kconfig 读取引脚，代码里没有板级常量。原理图和 PCB 的最终值以实际设计文件为准。

> 参考接线在 16 MB 板上按本文跑过 32 GB 卡的热插拔、格式化和安全擦除（2026-12-13/14，见 [SD_STORAGE_PLAN.md](SD_STORAGE_PLAN.md) 阶段 3/4）。换板后仍要按「换板检查表」重新验证。

## 参考接线

参考板用 TF-123-ARP9H17 9P 插槽。信号进入 Kconfig 的 `TOOTHBRIDGE_SD_PIN_*`：

| 插槽管脚 | 信号 | Kconfig | 参考 GPIO | 外部元件 |
|---|---|---|---|---|
| PIN1 | DAT2 | `TOOTHBRIDGE_SD_PIN_D2` | 21 | 10 kΩ 上拉到 3V3 |
| PIN2 | CD/DAT3 | `TOOTHBRIDGE_SD_PIN_D3` | 14 | 4-bit 模式用作 DAT3，10 kΩ 上拉 |
| PIN3 | CMD | `TOOTHBRIDGE_SD_PIN_CMD` | 13 | 10 kΩ 上拉到 3V3 |
| PIN4 | VDD | — | 3V3 | 10 µF + 100 nF 去耦 |
| PIN5 | CLK | `TOOTHBRIDGE_SD_PIN_CLK` | 46 | 源端 22–33 Ω 串联 |
| PIN6 | VSS | — | GND | |
| PIN7 | DAT0 | `TOOTHBRIDGE_SD_PIN_D0` | 11 | 10 kΩ 上拉到 3V3 |
| PIN8 | DAT1 | `TOOTHBRIDGE_SD_PIN_D1` | 9 | 10 kΩ 上拉到 3V3 |
| G1（9） | SWITCH | `TOOTHBRIDGE_SD_CD_PIN` | 3 | 10 kΩ 下拉到 GND |
| SHELL | — | — | GND | 金属壳接地 |

参考 GPIO 只是这块板的 profile 值，不是协议常量。换板时改 `sdkconfig.defaults.<board>` 或 `menuconfig`，不要改代码。

## 卡检测

TF-123 的 G1 与 PIN4 VDD 组成常开开关。无卡时 G1 悬空，外部下拉读到低。插卡后 G1 通过内部开关接到 VDD，读到高。

```
G1/9 ── IO3 ── 10 kΩ ── GND
```

对应 Kconfig：

```text
CONFIG_TOOTHBRIDGE_SD_CD_PIN=3
CONFIG_TOOTHBRIDGE_SD_CD_ACTIVE_LEVEL=1
CONFIG_TOOTHBRIDGE_SD_CD_PULL=0
```

- `ACTIVE_LEVEL=1` 表示高电平是“有卡”。极性接反的症状是插卡后固件认为无卡，或者拔卡后仍试图访问卡。
- `PULL=0` 表示板上已有外部下拉。省掉外部电阻时改成 `PULL=2` 打开内部下拉。
- 不要用 `SDMMC_SLOT_NO_CD` 让 SDMMC 驱动管卡检测。固件自己采样电平和去抖，才能在运行中切卷。
- 开关另一端是 PIN4 的 3V3，不是 SHELL。插卡后 10 kΩ 下拉只流过约 0.33 mA，不会造成大电流。

## Strapping 与启动

参考板把两个 strapping 引脚用在 SD 上，换板时要单独确认：

| 引脚 | 用途 | 风险 | 确认方法 |
|---|---|---|---|
| GPIO3 | 卡检测输入 | 复位时参与 JTAG 信号源选择，不影响普通启动 | 插卡和不插卡各上电一次，确认都能启动 |
| GPIO46 | SDMMC CLK 输出 | 复位时影响启动模式选择。内部弱下拉，外部卡 CLK 为高阻 | 普通上电和按住 BOOT 上电各一次，确认启动模式正确 |

示波器确认 GPIO46 在 20 MHz 下有清晰时钟，幅度到 3.3 V，无明显过冲。没有波形时先查焊接和串联电阻，再考虑换脚。

## 信号完整性与电源

- 默认 20 MHz。40 MHz 只在走线短、地回流好、探头实测无振铃时使用。Kconfig 的 `TOOTHBRIDGE_SD_FREQ_KHZ` 上限是 40000。
- CMD 和 DAT0–DAT3 需要上拉。省掉外部上拉时打开 `SDMMC_SLOT_FLAG_INTERNAL_PULLUP`，代价是信号质量变差，典型症状是能识别卡但读写随机失败。
- CLK 源端串联 22–33 Ω，抑制振铃。走线尽量短，CLK 与其他数据线之间留出地。
- 3V3 在卡写入瞬间会有电流尖峰。参考板用 10 µF + 100 nF 去耦。换 LDO 或加大电容前先测写入时 3V3 的跌落，确认不是线缆或 USB 供电的问题。
- SD 信号线不要和 USB D+/D−、天线馈线长距离并行。

## 换板检查表

1. 按原理图填写 `sdkconfig.defaults.<board>` 的 `TOOTHBRIDGE_SD_PIN_*`、`TOOTHBRIDGE_SD_BUS_WIDTH`、`TOOTHBRIDGE_SD_FREQ_KHZ`、`TOOTHBRIDGE_SD_CD_*`。
2. 确认 4-bit 模式下 D1、D2、D3 都已连接并上拉。只用 1-bit 时把 `TOOTHBRIDGE_SD_BUS_WIDTH` 设为 1，D1–D3 可以留空。
3. 编译。`StorageConfig.h` 会在编译期拒绝缺 CLK/CMD/D0、重复引脚、非法总线宽度和非法频率的配置。
4. 插卡启动，确认串口出现 `SD volume ready: <扇区数> sectors`，主机看到 `TOOTHBRIDGE` 卷。
5. 拔卡启动，确认回退内部卷，`tools/verify_msc.sh` 通过。
6. 运行中拔卡和插回，确认 5 秒内切换完成，主机重新枚举。
7. 按 [SD_STORAGE_PLAN.md](SD_STORAGE_PLAN.md) 10.3 测 20/40 MHz、不同容量和品牌的卡、strapping 上电和写入时电源跌落。
8. 卡座金属壳接地。G1 只接卡检测 GPIO 和下拉电阻，不要接其他负载。

## 不在这块板上的前提

- 不是所有卡座都有 G1 开关。没有开关时把 `TOOTHBRIDGE_SD_CD_PIN` 设为 -1，固件只在 `open()` 时探测，运行中不跟踪插拔。
- 不是所有板子都能把 CLK 放在 GPIO46。换脚时同时确认该脚在复位时的电平，并重新跑上电测试。
- 卡容量上限受 `sdmmc_card_t.csd.capacity` 的 32 位有符号字段限制，约 1 TiB。超过这个范围的卡不在支持范围。
