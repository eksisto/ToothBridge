# PROJECT_SUMMARY

> 本文件是 AI 与新成员了解项目的索引入口。只保留概览和链接，实现细节在对应文档里。

## 项目定位

ToothBridge 是一个硬件级 BLE 剪贴板，解决「在不装任何软件的设备上输入密码」的问题。它是 Brisk4t 的 ToothPaste 的大幅修改分支；本仓库继续开发 ESP32-S3 固件，并提供 ToothBrush 桌面客户端。用户在 ToothBrush 客户端（本仓库的 Tauri 桌面应用）里打字或控制鼠标，输入经 BLE 传给一个 ESP32-S3 小设备。设备以 USB 键盘和鼠标的身份，把内容「敲」进目标主机。BIOS、物理隔离（air-gapped）系统、公用电脑等只有键盘可用的场景都能用。

数据全程用 AES-256-GCM 加密。密钥经 ECDH（P-256）与带外公钥交换协商，公钥不经 BLE 明文传输。V2.0 硬件把旧 ECDH 私钥放进 ATECC608B 安全芯片，私钥不写入 ESP32 的 flash；suite 2（纯后量子套件）的 ML-DSA-65 身份私钥在 NVS（ESP32 非易失存储）中以 ATECC 数据槽 KEK（密钥加密密钥）包装（`TOOTHPASTE_ATECC_IDENTITY_WRAP=y`）。配置区未锁的芯片无法启动 ATECC 固件，配置区已锁但数据区或 KEK 不可用时保留 v1 明文并输出 `WARN`。ATECC 构建的应用层随机数来自芯片 RNG（随机数发生器）。

系统完全本地运行：无服务器、无账号、无云同步。风险边界见下文「安全模型」。

## 仓库组成

| 目录 | 内容 | 详细文档 |
|---|---|---|
| `web/` | ToothBrush 客户端 UI（React + Vite，en / zh-CN 双语），不再单独部署网页 | [docs/WEBAPP.md](docs/WEBAPP.md) |
| `src-tauri/` | ToothBrush 桌面壳（Tauri 2 + Rust：btleplug BLE、OS 钥匙串、可选全局输入捕获） | — |
| `firmware/` | ESP32-S3 固件（ESP-IDF，组件见 `firmware/components/`） | [docs/FIRMWARE.md](docs/FIRMWARE.md) |
| `shared/` | 前后端共享的 Protobuf 协议定义（`toothpacket.proto` + `.options`） | [docs/PROTOCOL.md](docs/PROTOCOL.md) |
| `tools/` | `ble_probe.py`：不经浏览器、直接连板子做自检的探针（Python） | [docs/PROTOCOL.md](docs/PROTOCOL.md) 末节 |
| `hardware/` | PCB 生产文件（Gerber、PDF、渲染图、3D 模型）与外壳 STL，无代码 | [外壳 STL 说明](hardware/ToothBridge/enclosure/README_zh.md) |
| `docs/` | 项目文档 | 下文「文档索引」 |

## 核心数据流

```
ToothBrush 客户端 UI（发射端，`web/` 前端跑在 Tauri WebView 或浏览器）
   │  AES-256-GCM 加密的 Protobuf 包，BLE write-without-response（桌面：Rust btleplug；浏览器：Web BLE）
   ▼
ESP32-S3 固件（接收端）：解密，按包类型分发
   │  USB HID（BOOT 键盘 + BOOT 鼠标 + 消费控制）
   ▼
目标主机（BIOS / PC / iPad / Linux……）
```

端到端流程与固件组件依赖见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。GATT UUID、包格式、密钥协商见 [docs/PROTOCOL.md](docs/PROTOCOL.md)。

## 技术栈

- **固件**：ESP-IDF 5.5+，Arduino（arduino-esp32 组件）+ NimBLE + TinyUSB，C++
- **固件加密**：mbedTLS PSA（软件路径）或 ATECC608B + CryptoAuthLib（硬件路径），编译期切换
- **客户端 UI**：React 19、TypeScript、Vite、Tailwind CSS、i18next（en / zh-CN），浏览器形态保留 PWA
- **桌面壳**：Tauri 2 + Rust（btleplug BLE、keyring 钥匙串；全局输入捕获为可选 feature `global-input`）
- **UI 加密**：WebCrypto（ECDH / HKDF / AES-GCM）、IndexedDB 本地存储（可选 Argon2id 加密）；桌面端密钥另可走 OS 钥匙串（`src-tauri/src/secrets.rs`）
- **协议**：Protobuf（proto3）。固件用 nanopb，客户端用 protoc-gen-es
- **工具链**：Python（bleak + cryptography）用于 BLE 探针

## 常用命令

### ToothBrush UI（在 `web/` 目录）

| 命令 | 作用 |
|---|---|
| `npm run dev` | 启动开发服务器（0.0.0.0:1420，端口与 `src-tauri/tauri.conf.json` 的 `devUrl` 绑定）。前置脚本先从最新的 `fw-v*` GitHub Release 拉取固件二进制 |
| `npm run build` | 生产构建，产物在 `dist/`（同样先拉固件；Tauri 打包时自动调用） |
| `npm run typecheck` | TypeScript 类型检查（两个 tsconfig 各跑一次） |
| `npm test` | vitest 单测（协议解包、版本检查） |
| `npm run protoc` | 从 `shared/toothpacket.proto` 重新生成 TS 协议代码 |

### ToothBrush 桌面客户端（在仓库根目录）

| 命令 | 作用 |
|---|---|
| `npm install` | 安装 Tauri CLI（根目录 `devDependencies`，首次需要） |
| `npm run dev` | `tauri dev`：构建 UI（vite 1420）并打开桌面窗口 |
| `npm run build` | `tauri build`：Linux 产出 deb / rpm，Windows 产出 NSIS 安装包（`src-tauri/target/release/bundle/`） |
| `npm run build:full` | 同上，带 `global-input` feature（Linux X11 / Windows 低级钩子全局键鼠捕获；Linux 无 X11 时回退 rdev，需 libevdev） |

首次使用先在 `web/` 里 `npm ci` 安装 UI 依赖；Rust 工具链与 Tauri 系统依赖（Linux 需要 WebKitGTK 等）按 Tauri 2 官方文档安装。固件拉取失败时：本地已有 `public/firmware/manifest.json` 则保留并继续构建，否则失败。机制见 [docs/WEBAPP.md](docs/WEBAPP.md)。

### 固件（在 `firmware/` 目录，先安装 ESP-IDF）

```bash
# 以 4 MB flash、软件加密、LED 在 GPIO48 的变体为例
idf.py -B build_4mb -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.4mb_mbedtls_led48" build
idf.py -B build_4mb flash monitor
```

构建变体与 `sdkconfig.defaults.*` 文件的对应关系见 [docs/FIRMWARE.md](docs/FIRMWARE.md)。

### BLE 探针

```bash
python3 -m venv .venv && . .venv/bin/activate
pip install -r tools/ble-probe-requirements.txt
python3 tools/ble_probe.py
```

首次使用需配对（长按板子 BOOT 键 10 秒），用法与判据见 `tools/ble_probe.py` 头部说明。

## 重要约定与限制

- **浏览器形态依赖 Web BLE，只有 Chromium 内核浏览器支持**。Firefox 不可用。Brave 桌面版默认不暴露 `navigator.bluetooth`。桌面端走 Rust btleplug，无浏览器限制。
- **发射端与接收端必须先配对**。公钥交换是带外的：板子把公钥以键盘打字的方式输出到所插主机，人工粘贴到网页端。长按 BOOT 键 10 秒进入配对模式。
- **连接经 VERIFY/PONG 验证后可用**。密钥不匹配时网页显示重新配对提示，设备菜单的 Re-pair Device 入口随时可重配，不需要清浏览器数据。
- **板子是单客户端设备**。已连接时，BLE 探针等其它客户端无法同时连接。
- **桌面端与浏览器共用同一份 UI**。宿主检测在 `web/src/services/transport/index.ts`（Tauri → Rust 传输，浏览器 → Web BLE），改 UI 时两种形态都要测一遍。
- **协议对包大小有硬限制**，改 `shared/toothpacket.proto` 前先读 [docs/PROTOCOL.md](docs/PROTOCOL.md)。
- **固件有两条加密路径**：软件（mbedTLS PSA）与硬件（ATECC608B），由 `CONFIG_TOOTHPASTE_SOFTWARE_CRYPTO` 切换，`SecureSession.cpp` 用 `USE_SOFTWARE_CRYPTO` 宏区分。改加密相关代码时两条路径都要验证。
- **固件日志默认不输出原始密钥材料**。日志模式由 menuconfig 的 `ToothBridge → Log build mode` 选择，默认 `Production`（只输出 ERROR）。共享密钥与会话盐要打开 `CONFIG_TOOTHPASTE_LOG_UNSAFE_CRYPTO_SECRETS` 才会打印。调试时选 `Debug`。
- **文件传输从固件 0.17.0 起支持，当前 App 要求固件 0.18.0+**。内部卷仍把整个文件放 PSRAM（SuperMini 约 1.7 MB）。SD 卡把分片写入卷尾暂存区，支持断点续传，64 MB 已实测；PSRAM 占用保持在小缓冲水平。细节和测试步骤见 [docs/FILE_TRANSFER.md](docs/FILE_TRANSFER.md)。

## 安全模型

- 发射端与接收端配对后，输入数据以 AES-256-GCM 加密传输。会话密钥每次连接重新派生。
- V2.0 硬件：旧 ECDH 私钥只在 ATECC608B 内生成与保存，I2C 总线上只出现会话级密钥。suite 2 的 ML-DSA-65 身份私钥由 ATECC608B 数据槽中的每芯片 KEK 经 AES-256-GCM 包装后存 NVS；需要按 [docs/ATECC_TEST.md](docs/ATECC_TEST.md) 配置并锁定芯片。配置区未锁时固件拒绝启动，配置区已锁但 KEK 不可用时保留 v1 明文并输出 `WARN`。所有 ATECC 构建的应用层随机数来自芯片 RNG（随机数发生器）。
- V1 / 开发板（软件路径）：私钥导出后存 NVS，物理攻击者可提取。
- UI 端把密钥材料存 IndexedDB，可用密码 + Argon2id 派生密钥加密（与带扩展的密码管理器同做法）。若本地数据被 dump，密钥即泄漏。README「More Security / 更多安全机制」一节有讨论。桌面客户端另有 OS 钥匙串路径（`src-tauri/src/secrets.rs`）。
- 发布清单用 ML-DSA-65 签名，二进制哈希写入清单。构建期（`web/scripts/fetch-firmware.mjs`）与刷写前（`UpdateOverlay`）各验一次，验证不通过就拒绝。签名只覆盖下载路径：ESP32-S3 的 ROM 只验 RSA-3072。默认发布固件不启用安全启动与 flash encryption，仓库另带不发布的 flash encryption 加固变体。
- 存储卷用 AES-256-XTS 按扇区加密。默认主密钥存 NVS 明文，部署用 eFuse HMAC 变体，配置与恢复见 [docs/STORAGE_PROVISIONING.md](docs/STORAGE_PROVISIONING.md)。

## 文档索引

| 文档 | 主题 |
|---|---|
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | 系统架构、端到端数据流、固件组件依赖、状态机、Web 分层 |
| [docs/PROTOCOL.md](docs/PROTOCOL.md) | BLE GATT、ToothPacket 包格式、配对流程、密钥派生参数、文件传输消息 |
| [docs/FILE_TRANSFER.md](docs/FILE_TRANSFER.md) | 文件传输：PSRAM 缓冲、UPLOADS 写盘、USB 重枚举、测试计划 |
| [docs/STORAGE_PROVISIONING.md](docs/STORAGE_PROVISIONING.md) | eFuse 主密钥、flash encryption 变体、烧录与恢复步骤 |
| [docs/HARDWARE_SD.md](docs/HARDWARE_SD.md) | microSD 板级接线、卡检测、strapping 与电源评审 |
| [docs/FIRMWARE.md](docs/FIRMWARE.md) | 固件构建变体、Kconfig、日志级别、按钮与 LED 状态、nanopb 生成 |
| [docs/WEBAPP.md](docs/WEBAPP.md) | ToothBrush UI 目录、命令、传输层抽象、输入流水线、本地加密存储、PWA 与固件拉取 |
| [docs/OBSERVABILITY.md](docs/OBSERVABILITY.md) | 诊断日志：行格式与会话编号、落盘位置与轮转、环境变量、字段白名单、运行时不变量含义 |
| [docs/ESP32-S3-SuperMini.md](docs/ESP32-S3-SuperMini.md) | 常用开发板（ESP32-S3 SuperMini）引脚与开发环境速查 |
| [README.md](README.md) / [README_zh.md](README_zh.md) | 项目背景、硬件故事、快速开始（用户视角） |
| [firmware/README.MD](firmware/README.MD) | 自制硬件 BOM、nanopb 包生成命令 |

## CI

- `firmware-release.yml`：`fw-v*` tag 推送时构建六个固件变体，把每个变体的三部分合并成一个镜像，检查布局，用 ML-DSA-65 对 `manifest.json` 签名，然后发布 Release。`web/scripts/fetch-firmware.mjs` 从最新的 `fw-v*` Release 拉取并验证签名。
- `desktop-release.yml`：`app-v*` tag 推送时分别构建 ToothBrush 的 Linux 包（deb / rpm）和 Windows 包（NSIS `.exe`），再由 release job 统一发布到 Release。
- `ci.yml`：密码策略检查、握手与 PQC（后量子密码）主机测试、Python 探针自检、网页类型检查与单测、Rust 桌面壳在 Linux 和 Windows 上的检查与单测、发布清单签名往返与篡改检测（`tools/test_firmware_manifest.sh`）。
