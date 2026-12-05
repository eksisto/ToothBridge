---
name: esp32-flashing
description: 给 ESP32 板子烧录固件时必须使用
---

# ESP32 烧录纪律

## 核心原则：下载模式进得去、出不来（靠软件）

ESP32-S3 以 "hold BOOT + tap RESET" 进入 ROM 下载模式后，**没有任何软件命令能可靠地把芯片带回到应用**：

| 手段 | 实测结果 |
|---|---|
| `esptool --after hard_reset run/flash` | 复位后芯片**又弹回下载模式**，不跑固件 |
| `esptool run --after no_reset`（stub 跳转） | 无效 |
| `idf.py monitor` 顺带的连接复位 | 同样停在 `waiting for download` |

原因：BOOT/烧录控制信号接在板子的复位逻辑上，经 USB 线触发的复位（RTS/DTR）只会把芯片重新拉进下载模式；只有物理按 RESET 键或断电重插才会走正常启动。

**结论：一旦确认设备停在下载模式（`lsusb` 显示 `Espressif USB JTAG/serial debug unit` / `303a:1001`），唯一动作是告知用户"请按一下 RESET，或拔掉重插一次 USB"。不要尝试第二次软件复位。**

## 烧录的三个阶段与人工分工

烧录分三段，其中两段必须用户动手，agent 的职责是把等待自动化、把判断自动化：

| 阶段 | 谁做 | agent 的正确姿势 |
|---|---|---|
| 1. 进下载模式 | **用户**按键：按住 BOOT → 短按 RESET → 松开 BOOT | 先挂后台监听（如 `tools/flash_supermini.sh --watch 480`），再请用户按键；端口一出现自动烧录 |
| 2. 烧录 | agent | esptool 写 bootloader / 分区表 / 应用三区并校验 |
| 3. 退出下载模式 | **用户**物理操作（RESET 或拔插 USB） | 烧录后等 10–15 秒查枚举；若仍是下载模式身份，直接请用户拔插，不要试软件复位 |

### 为什么必须用户按键

- 适配器若没接自动复位电路（本项目 CH340 只接了 TX/RX 日志线），esptool 无法自动进下载模式。
- 固件运行时原生 USB 被 HID/MSC 占用，`idf.py` 无法让芯片自动复位——`docs/FIRMWARE_BUILD.md` 记录了这个限制。
- 所以"agent 自动刷机"的上限就是：**把按键后的所有步骤自动化**。需要按键时明确告诉用户动作（按住 BOOT → 短按 RESET → 松开，板子不用拔线），不要含糊地说"把板子弄进下载模式"。

## 烧录后的枚举判读表

烧录后 10–15 秒用 `lsusb`（Linux）判断板子状态。**协议身份固定，不要拿实例值（设备序号）当判据**：

| lsusb 看到的 | 含义 | 动作 |
|---|---|---|
| `cafe:0001`（本项目固件自定义 VID:PID，出处 `components/espHID/tudconfig.cpp`）+ TOOTHBRIDGE 卷 | 固件在运行 | 继续验证（`tools/verify_msc.sh`） |
| `Espressif USB JTAG/serial debug unit`（`303a:1001`，芯片固化身份） | **停在下载模式** | 立即请用户物理复位/拔插，不要软件复位 |
| 两者都没有 | 没枚举出来 | 等几秒再查；仍没有则请用户检查线缆 |

固件运行成功的进一步判据：`lsblk` 出现 `TOOTHBRIDGE` 卷（RO=1）；板子 BLE 广播 ToothBridge 服务 UUID（`components/ble/ble.h`）。

## 其他实测经验

- **刷机不破坏用户数据**：esptool 只写 bootloader / 分区表 / 应用三个区，NVS（配对）和 FAT 存储分区都不动。给用户讲清楚，减少顾虑。
- **不要用 `idf.py monitor` 判断固件死活**：monitor 连接时主动复位目标，反而把芯片拉回下载模式打出 `waiting for download`；应用日志走 UART0（GPIO43/44），原生 USB 上没有控制台。
- **烧录脚本里 `--before no_reset`**：芯片已在下载模式时无需再复位，`default_reset` 反而可能失败。
- **单客户端 BLE 设备**：ToothBridge 固件同一时间只接受一个 BLE 连接，被占用时不广播。测试前先 `bluetoothctl info <addr>` 查连接状态；占用时可让 BlueZ 断开（App 侧会收到正常断开事件，之后可重连）。
- **等用户动作要挂后台**：按键/拔插没有精确时刻，用 `--watch`/轮询脚本后台等待，不要同步阻塞主流程。

## 自检清单

- [ ] 烧录前：已挂好等待端口的后台监听，并给了用户明确的按键动作说明？
- [ ] 烧录后 10–15 秒：查过 lsusb 枚举身份？
- [ ] 设备停在下载模式：是否**只**请用户物理复位/拔插，没有反复尝试软件复位？
- [ ] 判读用的是协议身份（VID:PID/卷标/服务 UUID），不是只有作者机器才有的值？
