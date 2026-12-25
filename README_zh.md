<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/toothbridge-dark.svg">
    <img alt="ToothBridge" src="docs/brand/toothbridge-light.svg" width="88" height="88">
  </picture>
  <h1>ToothBridge</h1>
  <p><strong>硬件级 BLE 剪贴板、键盘与文件桥。</strong></p>
  <p>
    <img alt="C++" src="https://img.shields.io/badge/c%2B%2B-00599C?style=for-the-badge&logo=c%2B%2B&logoColor=white"/>
    <img alt="ESP32-S3" src="https://img.shields.io/badge/ESP32--S3-E7352C?style=for-the-badge&logo=espressif&logoColor=white"/>
    <img alt="Rust" src="https://img.shields.io/badge/Rust-000000?style=for-the-badge&logo=rust&logoColor=white"/>
    <img alt="React" src="https://img.shields.io/badge/React-20232A?style=for-the-badge&logo=react&logoColor=61DAFB"/>
    <img alt="AGPL-3.0" src="https://img.shields.io/badge/license-AGPL--3.0-blue?style=for-the-badge"/>
  </p>
  <p><a href="README.md">English</a> | 中文版</p>
</div>

> [!IMPORTANT]
> **ToothBridge 衍生自 [ToothPaste](https://github.com/Brisk4t/ToothPaste)。**
> ToothPaste 由 [Brisk4t](https://github.com/Brisk4t) 创建；本项目的 ESP32-S3 固件、BLE 协议和原始网页应用都源自该项目。ToothBridge 是独立的大幅修改分支，**不是**上游项目本身。

<div align="center">
  <img alt="ToothBridge 硬件：AI 生成的产品渲染图" src="docs/brand/toothbridge-render-ai.jpg" width="720">
  <br>
  <sub>AI 生成的产品渲染图，仅作概念展示，不是实物照片。</sub>
</div>

## ToothBridge 是什么

ToothBridge 让一台可信设备扮演无线键盘、鼠标和文件源，向只接受 USB 输入的目标主机发送内容。中间是一块 ESP32-S3：它通过 BLE（低功耗蓝牙）接收 AES-256-GCM 加密的 Protobuf 包，解密后转成普通 USB HID（人机接口设备）报文。目标机看到的只是一个键盘和鼠标，带存储的固件还会多出一个只读 U 盘。目标端不需要安装任何软件。

典型场景：BIOS/UEFI 设置、物理隔离（air-gapped）机器、恢复控制台、借来的电脑、自助终端——凡是只有键盘可用、或者不允许安装软件的地方。

## 功能

- **传输加密**：AES-256-GCM，会话密钥经 HKDF-SHA256 派生，每次连接使用新盐。配对是带外的（不经过 BLE）：设备通过 USB HID 输出身份材料。
- **后量子路径**：suite 2（纯后量子套件）的握手使用 ML-KEM-1024 密钥建立和 ML-DSA-65 身份签名（固件 ≥ 0.15.0）；新配对只走 suite 2。迁移前已配对的设备仍可走混合 ML-KEM-768 + P-256 或旧 P-256 套件。
- **硬件密钥存储**：ATECC608B 构建保护旧 ECDH 槽位，私钥保存在安全元件内；同时用芯片数据槽中的每芯片 KEK（密钥加密密钥）对 suite 2 的 ML-DSA-65 身份做 AES-256-GCM 包装（芯片需按 [docs/ATECC_TEST.md](docs/ATECC_TEST.md) 配置并锁定），固件用到的所有随机数来自芯片 RNG（随机数发生器）。配置区未锁的芯片无法启动 ATECC 固件，固件会在 RNG 自检处停止。配置区已锁但 KEK 或数据区不可用时，固件输出 `WARN` 并保留 v1 明文身份。软件构建走 mbedTLS PSA 和 NVS（ESP32 非易失存储）。
- **USB HID 输出**：BOOT 键盘、鼠标、消费控制；可选只读 MSC（USB 大容量存储）卷。
- **文件传输**：从 ToothBrush 经加密 BLE 链路发送文件，落到设备只读 FAT 卷的 `UPLOADS/`，目标机看到的就是普通 U 盘。
- **ToothBrush 桌面客户端**：Tauri 2 + Rust（btleplug 访问 BLE），操作系统钥匙串存储，可选全局输入捕获（Linux X11 / Windows 低级钩子），应用内固件更新，中英双语界面。
- **浏览器 UI**：同一套 React UI 可在 Chromium 浏览器里通过 Web Bluetooth 运行，并支持 PWA（可安装的网页应用）安装。
- **完全本地**：无服务器、无账号、无云同步。本地 DuckyScript 脚本库可选择用密码派生的 Argon2id 密钥加密。

## 仓库结构

| 目录 | 内容 | 文档 |
|---|---|---|
| `firmware/` | ESP32-S3 固件（ESP-IDF 5.5.x、NimBLE、TinyUSB、nanopb） | [docs/FIRMWARE.md](docs/FIRMWARE.md) |
| `web/` | React + Vite UI，ToothBrush 与浏览器形态共用 | [docs/WEBAPP.md](docs/WEBAPP.md) |
| `src-tauri/` | ToothBrush 桌面壳（Tauri 2 + Rust） | [docs/WEBAPP.md](docs/WEBAPP.md) |
| `shared/` | Protobuf 线协议定义 | [docs/PROTOCOL.md](docs/PROTOCOL.md) |
| `tools/` | BLE 探针、主机测试、烧录与 MSC 辅助脚本 | [docs/PROTOCOL.md](docs/PROTOCOL.md) |
| `hardware/` | 板卡的原理图、Gerber、渲染图、3D 模型和外壳 STL | [外壳 STL](hardware/ToothBridge/enclosure/README_zh.md) |
| `docs/` | 架构、协议、固件、安全与构建文档 | [PROJECT_SUMMARY.md](PROJECT_SUMMARY.md) |

## 工作原理

```
ToothBrush 桌面客户端 / 浏览器 UI
   │  AES-256-GCM 加密的 Protobuf，BLE write-without-response
   ▼
运行 ToothBridge 固件的 ESP32-S3
   │  USB HID 键盘 + 鼠标 + 消费控制；只读 MSC 卷
   ▼
目标主机（BIOS、PC、iPad、Linux……）
```

首次使用需要配对。长按 BOOT 键 10 秒进入配对模式，设备通过 USB HID 输出公钥或身份承诺值，用户在客户端里粘贴回去。之后每次连接都会用设备生成的新盐派生会话密钥，并通过加密的 VERIFY/PONG 交换验证这条连接，验证通过后才进入可用状态。GATT（BLE 通用属性配置文件）布局、包格式和握手套件见 [docs/PROTOCOL.md](docs/PROTOCOL.md)。

客户端要求固件 **0.18.0 或更新**。固件 0.18.0 通过 `ResponsePacket.maxHandshakeFragmentBytes` 协商握手分片大小，并建立在 0.17.0 的文件传输路径之上（续传偏移、END 摘要和暂存区容量查询都在 0.17.0 引入）；更旧的固件在握手阶段就被判为不兼容，文件页会提示升级而不是半途失败。从低于 0.17.0 的固件升级还会改动 TF 卡的卷头布局，升级后 SD 卡需要在本 App 里重新格式化一次。清单与迁移步骤见 [docs/WEBAPP.md](docs/WEBAPP.md)「固件版本兼容」。

## 快速开始

### ToothBrush 桌面客户端（推荐）

需要 Node 22.18+、Rust 工具链、蓝牙，以及对应平台的 Tauri 2 系统依赖（Linux 上主要是 WebKitGTK 等，Windows 上需要 MSVC 生成工具）。

```bash
npm install
npm --prefix web ci
npm run dev          # 开发窗口
npm run build        # Linux deb/rpm 安装包或 Windows NSIS 安装包
```

`npm run build` 的安装包不含全局输入捕获。需要该功能时用 `npm run build:full` 构建。

构建时会从最新的固件 Release（tag 为 `fw-v*`）拉取 `ToothBridgeFirmware_*.bin`，供应用内通过 Web Serial 烧录。Release 里的镜像必须通过签名验证：清单必须由 `web/src/services/firmware/firmwarePublicKey.json` 里固定的公钥签过，更新界面也只列出 Release 里的镜像。自己编译的固件在同一个对话框里另有入口：选「本地固件文件」中的合并 `.bin`。本地文件没有签名可验，这个入口只检查镜像头、分区表、镜像声明的 flash 容量和文件大小，不匹配的文件会被拒绝。也可以用 `idf.py flash` 或 esptool 刷；固件本身不验证签名。详见 [docs/WEBAPP.md](docs/WEBAPP.md)。

### 浏览器 UI

```bash
cd web
npm ci
npm run dev
```

Web Bluetooth 仅 Chromium 内核支持（Brave 可能需要手动开启）。桌面客户端通过 Rust 访问 BLE，不依赖浏览器能力。

### 固件

需要 ESP-IDF 5.5.x。[ToothBridge 定制板](hardware/ToothBridge/)默认构建（16 MB flash、ATECC608B、microSD）：

```bash
cd firmware
idf.py -B build_16mb_atecc_sd \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_atecc_sd" \
  build
idf.py -B build_16mb_atecc_sd flash
```

8 MB ToothBridge 定制板把命令里的 `16mb` 换成 `8mb`（`8mb_mbedtls_sd` + `8mb_atecc_sd`）。部署前用 `tools/atecc_provision` 一次性配置并锁定 ATECC608B（步骤见 [docs/ATECC_TEST.md](docs/ATECC_TEST.md)）。配置区未锁的芯片无法启动 ATECC 固件。发布变体覆盖 8 MB / 16 MB ToothBridge 定制板和 4 MB SuperMini（含或不含 MSC）。仓库另带 eFuse HMAC 主密钥和 flash encryption 部署变体，不进入 Release。构建变体、Kconfig 选项和烧录细节见 [docs/FIRMWARE.md](docs/FIRMWARE.md) 与 [docs/FIRMWARE_BUILD.md](docs/FIRMWARE_BUILD.md)。

## 安全说明

- 会话密钥每次连接重新派生，不复用；AES-256-GCM 为每个包提供机密性和完整性。
- 配对是带外的，被动 BLE 监听者看不到长期身份材料。suite 2 的新配对完全不含静态 ECDH。
- ATECC608B 硬件上，旧 ECDH 私钥在安全元件内生成和保存。ATECC608B 构建把 suite 2 的 ML-DSA-65 身份用 AES-256-GCM 包装，包装密钥来自芯片内已锁定的数据槽 KEK；这能防止只拿到 flash 的人恢复身份私钥，不防能在这块板上运行代码或操作 I2C 的人。配置区未锁的芯片无法启动 ATECC 固件；配置区已锁但 KEK 不可用时固件输出 `WARN` 并保留 v1 明文身份。ATECC 构建的应用层随机数全部来自芯片 RNG。软件加密构建在物理接触板子时也可能被读出 NVS 中的密钥。
- 存储卷默认按 512 B 扇区做 AES-256-XTS。卡上只有密文，卷密钥由设备主密钥包装。开发变体把主密钥存 NVS 明文；部署用 `8mb_mbedtls_sd_efuse` / `16mb_mbedtls_sd_efuse` 从 eFuse HMAC 派生，CPU 读不到 eFuse 密钥。另有可选的 flash encryption 变体，步骤见 [docs/STORAGE_PROVISIONING.md](docs/STORAGE_PROVISIONING.md)。
- ToothBrush 把密钥放在操作系统钥匙串里。本地脚本库可选择用 Argon2id 加密；免密模式有意不加密本地数据。
- 发布清单用 ML-DSA-65 签名，网页端和命令行工具都用内置公钥验证签名。验证不通过的清单或二进制不会被应用内更新界面刷进设备。这道检查防的是下载内容被替换，不保护启动过程：ESP32-S3 的 ROM 只验 RSA-3072。默认发布固件不启用安全启动与 flash encryption，仓库另带不发布的 flash encryption 加固变体。自己编译的固件用 `idf.py flash` 或 esptool 直接写，不经过这道检查。
- 设备同一时间只接受一个 BLE 客户端。USB MSC 是只读的，文件只能通过加密 BLE 链路写入。

完整威胁模型和后量子密码说明见 [docs/PQC.md](docs/PQC.md) 与 [PROJECT_SUMMARY.md](PROJECT_SUMMARY.md)。

## 文档

| 文档 | 主题 |
|---|---|
| [PROJECT_SUMMARY.md](PROJECT_SUMMARY.md) | 项目概览、仓库地图、常用命令、约束 |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | 系统架构、数据流、固件组件 |
| [docs/PROTOCOL.md](docs/PROTOCOL.md) | GATT 布局、包格式、配对、握手套件 |
| [docs/FIRMWARE.md](docs/FIRMWARE.md) | 构建变体、Kconfig、日志、LED 状态 |
| [docs/FIRMWARE_BUILD.md](docs/FIRMWARE_BUILD.md) | 固件构建与烧录步骤 |
| [docs/WEBAPP.md](docs/WEBAPP.md) | ToothBrush UI、传输层、本地存储 |
| [docs/FILE_TRANSFER.md](docs/FILE_TRANSFER.md) | 加密文件传输与 MSC 卷 |
| [docs/STORAGE_PROVISIONING.md](docs/STORAGE_PROVISIONING.md) | eFuse 主密钥、flash encryption、恢复步骤 |
| [docs/HARDWARE_SD.md](docs/HARDWARE_SD.md) | microSD 板级接线与评审 |
| [docs/SERIAL_DEBUG.md](docs/SERIAL_DEBUG.md) | UART 日志与 USB 身份 |
| [docs/ATECC_TEST.md](docs/ATECC_TEST.md) | ATECC608B 来料核验与故障排查 |
| [docs/PQC.md](docs/PQC.md) | 后量子密码与威胁模型 |

## 许可证

ToothBridge 采用 **GNU Affero General Public License v3.0 only**（AGPL-3.0-only）。见 [LICENSE](LICENSE)。ToothPaste 的版权声明和许可条款均予保留。如果你把修改版作为网络服务运行，AGPL-3.0 要求你向用户提供对应的源代码。

## 致谢

没有 [ToothPaste](https://github.com/Brisk4t/ToothPaste) 就没有 ToothBridge。该项目由 [Brisk4t](https://github.com/Brisk4t) 创建，ToothPaste V1 硬件设计、原始固件、BLE 协议和网页应用都源自那里。也感谢 ESP-IDF、NimBLE、TinyUSB、nanopb、Tauri、btleplug 和 React 等上游项目。
