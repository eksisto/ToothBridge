# AGENTS.md

## 项目概览

- 目标：把可信设备的输入经 BLE 加密送到 ESP32-S3，由它模拟 USB 键鼠，向不装软件的目标主机输入文字、控制鼠标和传文件。
- 背景与索引：`PROJECT_SUMMARY.md` 是项目总览，`README_zh.md` 与 `README.md` 面向人。
- 技术栈：ESP-IDF 5.5 + C++（NimBLE、TinyUSB、nanopb），Tauri 2 + Rust，React 19 + TypeScript（strict）+ Vite + Tailwind，Python 工具脚本。
- 包管理器：npm（根目录与 `web/` 各自锁版本，不要混用 pnpm / yarn）。
- 环境：开工前读 `.agents/environment.local.md`（本机档案，已 gitignore）。缺失时问用户，不要猜。本机的工具链路径、串口、板子与烧录信息只进这个文件。

## 目录结构

- `firmware/`：ESP32-S3 固件，按 `components/` 分层（BLE、SecureSession、toothPacket、espHID、storage）。
- `web/`：客户端 UI。`src/components/` 放复用组件，`src/services/` 放协议、传输、固件更新与本地加密。
- `src-tauri/`：桌面客户端。`ble.rs` 访问 BLE，`secrets.rs` 用系统钥匙串，`input.rs` 是可选全局捕获。
- `shared/`：Protobuf 线协议唯一来源。
- `tools/`：BLE 探针、主机回归、烧录与签名脚本。
- `docs/`：协议、固件、构建、存储与安全的权威文档，只放长期知识。
- `plans/`：临时文档，已 gitignore。放进行中的实施计划与跨会话交接文档。结论要并入 `docs/`，计划不再需要时删文件。
- `docs/reports/`、`TODO.md` 是本地草稿，已 gitignore。
- `hardware/`：PCB 生产文件，无代码。

## 常用命令

- 所有命令都在新 shell 跑。固件命令必须在同一条命令里 `source` 本机档案记录的 ESP-IDF 环境脚本。
- 主机回归：`bash tools/test_<name>.sh`（`ls tools/test_*.sh` 是全集）。
- BLE 探针自检：`<本机档案里的 python> tools/ble_probe.py --selftest`。
- Web 检查：`cd web && npm run typecheck && npm test`。验证构建用 `npx vite build`，它不触发联网拉固件。`npm run build` 的 prebuild 会先拉最新的固件 Release。
- 桌面客户端：根目录 `npm run dev`。打包 `npm run build`，带全局捕获用 `npm run build:full`。
- Rust 检查：`cd src-tauri && cargo check --all-targets --locked && cargo test --locked`。
- 全局捕获检查：`cd src-tauri && cargo check --all-targets --locked --features global-input`。
- 固件构建 / 烧录：按 [docs/FIRMWARE_BUILD.md](docs/FIRMWARE_BUILD.md)。烧录前读 `.agents/skills/esp32-flashing`。

## 编码规范

- 改动最小：只碰任务相关的代码。发现无关问题记进 `docs/reports/`，不要顺手重构或格式化整个文件。
- 不过度设计：没有第二个调用方就不加抽象层，不为假想需求预留开关。
- 错误要显式：不吞异常、不返回看似成功的默认值。错误信息要能定位到失败层。

## 明确禁忌

- 不读取、打印、修改或提交 `.env*`、签名私钥、设备密钥、配对材料。
- 不把机器相关值写进提交里的文档、脚本默认值或测试判据。
- 不手改生成或拉取的目录：`web/src/services/packetService/toothpacket/`、`firmware/components/toothPacket/*.pb.*`、`firmware/managed_components/`。

## 交付前检查

- Web 改动：`cd web && npm run typecheck && npm test && npx vite build` 通过。
- Rust 改动：`cd src-tauri` 后跑 `cargo check --all-targets --locked` 与 `cargo test --locked`，两者通过。动 `global-input` 时加跑 feature 版本。
- 协议或共享逻辑改动：跑相关 `tools/test_*.sh`。
- 涉及握手时：`cd web && npx vitest run src/services/packetService/handshake.vectors.test.ts`，再跑探针自检。
- 固件改动：至少编译受影响的变体。动密码学时跑 `python3 tools/check_crypto_policy.py`。
- 核心逻辑变更补测试。只改文档时不补测试。
- 改文档前读 `.agents/skills/tech-writing` 与 `.agents/skills/portable-docs`，提交前读 `.agents/skills/commit-messages`。交付说明写改了什么、为什么、验证了什么，不写排查流水账。
- 完整门禁以 `.github/workflows/ci.yml` 为准，本地至少跑上面与改动相关的项。
