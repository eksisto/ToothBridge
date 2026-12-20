---
name: app-firmware-release
description: 把 ToothBrush 桌面端和 ToothBridge 固件发布到 GitHub Release 时必须使用。适用于打 fw-v* / app-v* tag、改 App 版本号、更新发布说明、重跑发布工作流、校验 Release 资产。用户说"发版""发布 Release""更新 App 和固件""打 tag""bump 版本""重发"时触发。
---

# 发布：固件先，App 后

## 先读

- `docs/RELEASING.md`：完整命令、secret 配置、失败表。
- `docs/FIRMWARE_SIGNING_KEY.md`：密钥配对、轮换、泄露处理。动公钥前必读。

两者是权威参考。本 skill 只补文档里没写的判据和纪律。冲突时先确认文档是否过期，不要默默按旧的做。

## 发布到哪个仓库

发布目标 = `web/scripts/fetch-firmware.mjs` 里的 `REPO`。仓库同时有 `origin` 和 `upstream` 时，`gh` 可能解析到没有写权限的 `upstream`。所有 `gh` 命令显式带 `--repo`：

```bash
REPO=$(sed -n 's/^const REPO = "\(.*\)";/\1/p' web/scripts/fetch-firmware.mjs)
```

tag 推 `origin`。`origin` 与 `REPO` 指向不同仓库时停下，先问用户。

## 前置判定（打 tag 前逐条确认）

| 检查 | 命令 / 判据 |
|---|---|
| 工作区干净 | `git status --porcelain` 无输出 |
| 分支已推 | `git log --oneline origin/dev..dev` 无输出 |
| 目标 commit 的 CI 全绿 | Dev 检查 success，不是别的 commit 的 |
| 签名 secret | `gh api "repos/$REPO/actions/secrets"` 列出 `FIRMWARE_SIGNING_KEY`，或它在 environment 里 |
| 审查闸门 | `gh api "repos/$REPO/environments"` 有 `firmware-release`，且配有 required reviewers |
| 公钥配对 | `python3 tools/firmware_signing_key.py show --public-key web/src/services/firmware/firmwarePublicKey.json` 的指纹与最新 `fw-v*` Release 说明里的一致 |
| App 的前提 | 最新的 `fw-v*` Release 已发布，且验签通过 |

environment 不存在或没有 reviewers 时，sign job 会直接跑。这不阻断发布，但先告诉用户。

## 版本号

**App**

- 安装包版本取自 `src-tauri/tauri.conf.json`。
- 这些文件写同一个版本：`package.json`、`web/package.json`、`src-tauri/tauri.conf.json`、`src-tauri/Cargo.toml`，以及两份 npm lock 和 `src-tauri/Cargo.lock` 的根包条目。
- tag 名等于包版本：`app-v<version>`。
- 两份 npm 用 `npm version <v> --no-git-tag-version` 改。Cargo 两个文件和 lock 手改根包版本，然后 `cargo check --locked` 验证 lock 一致。

**固件**

- `FIRMWARE_VERSION`（`firmware/components/ble/ble.h`）是设备向 App 上报的版本，和 tag 号无关。
- 协议或最低版本要求变了才动 `FIRMWARE_VERSION`。动了就同步 `MIN_FIRMWARE_VERSION`（`web/src/services/packetService/packetFunctions.ts`）和发布说明里的版本要求。
- `fw-v*` 的 tag 号按发布序列递增。`fw-v1.0.0` 的固件当时自报 0.15.0，不要因为两者不一致就去"修正"。
- tag 名必须匹配 `^fw-v\d+\.\d+\.\d+([-.][0-9A-Za-z.-]+)?(\+[0-9A-Za-z.-]+)?$`。sign job 会拒掉不合规的 tag。

不要复用任何 tag 名。

## 发布说明

- 摘要写在 workflow 里，不手改 GitHub 网页：`desktop-release.yml` 的 `releaseBody`，`firmware-release.yml` 的 `body`。
- 只用英文。
- 每条要能指到一个 commit。写之前跑 `git log --oneline <上一个 tag>..HEAD -- <目录>`，不凭印象。
- 每个版本更新 "Changes since <上一个 tag>" 列表。workflow 里已有注释提醒。
- 固件说明必须写明设备自报版本。
- 发布资产里没有的功能要明说。例如 microSD 后端只在源码构建的 16 MB 变体里，不在 Release 矩阵中。
- 保留验证命令、指纹占位符、签名不保护启动链的说明。
- 不写营销词和无法复核的"显著提升"。

固件 Release 的 `generate_release_notes: true` 以上一个 Release 为基线。上一个 Release 是 `app-v*` 时，自动 notes 会混进 App 的 commit。发布说明里的手动摘要才是给人看的版本。

## 顺序

1. 改版本号和发布说明，commit，推 `dev`。
2. 等目标 commit 的 CI 绿。
3. 打 `fw-v*` tag 并推。等 build → sign → release。有 required reviewer 时在 Actions 页面批准。
4. 校验固件 Release，见「验证」。
5. `cd web && npm run fetch-firmware` 通过。它证明 App 构建能读到新清单并验签。
6. 打 `app-v*` tag 并推。等打包和上传。
7. 校验 App Release。

顺序反了时，App 构建在 `fetch-firmware` 处失败，因为那里读最新的 `fw-v*` Release。

## 验证

**固件**

```bash
# 按实际 tag 替换
VERSION=1.1.0
gh release view "fw-v$VERSION" --repo "$REPO"
gh release download "fw-v$VERSION" --repo "$REPO" \
  --pattern '*.bin' --pattern 'manifest.json*' --dir /tmp/fw-release
.venv/bin/python tools/sign_firmware.py verify /tmp/fw-release
```

判据：

- Release 里有 `manifest.json`、`manifest.json.sig`，以及 manifest 列出的每个 `ToothBridgeFirmware_*.bin`（当前 5 个）。
- verify 为每个 bin 打一行 PASS，退出码 0。最后一行 `PASS (N board(s))` 的 N 等于 manifest 里的板型数。
- 说明里的指纹等于内置公钥的指纹。

**App**

```bash
# 按实际 tag 替换
APP_VERSION=0.3.0
gh release view "app-v$APP_VERSION" --repo "$REPO"
```

判据：

- 有 `.deb`、`.rpm` 和 Windows 的 NSIS `.exe`。
- 构建日志有 `[fetch-firmware] <fw tag>: manifest signature verified`。
- 安装包版本等于 tag 号。

可以装上包，打开固件更新界面，确认列出的板型与 manifest 一致。这是唯一能覆盖内置清单读取路径的检查。

## 提前发现构建失败

发布矩阵构建 4 个变体（`16MB_ATECC_SD`、`8MB_ATECC_SD`、`4MB_MBEDTLS_LED48`、`4MB_MBEDTLS_LED48_MSC`），CI 矩阵全部覆盖，另加 8 MB / 16 MB 的 `*_mbedtls_sd` 和三个加固变体各一对。打 tag 前先在目标分支手动跑一次发布工作流：

```bash
gh workflow run firmware-release.yml --repo "$REPO" --ref dev
gh run list --workflow=firmware-release.yml --repo "$REPO" --limit 1
```

手动运行没有 tag，sign 和 release 跳过，只编译 4 个变体。全绿后再打 tag。改过 workflow 时另外跑 `tools/test_workflows.sh`。

## 失败处理

| 现象 | 原因 | 做法 |
|---|---|---|
| 推 tag 后没有运行 | 前缀错，或 tag 打在拆分前缀之前的 commit | 用小写 `fw-v` / `app-v`；必要时删远端 tag 重打，已发布过的不要删 |
| sign 报 `FIRMWARE_SIGNING_KEY is not set` | secret 没配或不在 environment | 补 secret，重跑 run |
| sign 报指纹不符 | 私钥与内置公钥不配对 | 按签名文档处理，不要发 |
| App 构建报 `No fw-v* release found` | 固件还没发 | 先发固件 |
| App 构建验签失败 | 最新 `fw-v*` 是旧密钥签的 | 轮换顺序问题，见签名文档 |
| 422 already_exists | 两个 workflow 抢同一 Release，或重复推了 tag | 确认前缀；重跑 run，不重推 tag |
| 运行卡在 waiting | environment 有 required reviewer | 在 Actions 页面批准 |

重跑用 `gh run rerun <run-id> --repo "$REPO"`。不要重推 tag。

## 硬禁止

- 不用 `v*` 前缀，不发没有前缀的 tag。
- 不重推已发布的 tag，不手删已发布的 Release。
- 不手建或手改 Release，不手传资产，不手写 `web/public/firmware/`。
- 不把私钥、seed、secret 内容写进仓库、日志或发布说明。
- 不改 `firmwarePublicKey.json`，除非按轮换流程走完。
- 不擅自把 `*_mbedtls_sd*` 软件 SD 变体加进发布矩阵。卡检测引脚绑定一块参考板接线，要加先改文档并确认用户要发。
- 不发布需要预置 eFuse 的加固变体。
- 用户要求先审查时，停在未推送状态，给出 `git diff` 和 tag 计划。

## 自检

- [ ] 所有 `gh` 命令都带了 `--repo "$REPO"`，目标是 fetch-firmware 读的那个仓库？
- [ ] 四份版本号和 lock 的根包版本一致，App tag 等于包版本？
- [ ] 发布说明是英文，每条能指到 commit，且没把资产里没有的功能写成可直接刷？
- [ ] 目标 commit 的 CI 绿，已推到 origin，且两个 tag 都打在这个 commit 上？
- [ ] 固件 Release 先发，`tools/sign_firmware.py verify` PASS，之后才打 App tag？
- [ ] App Release 有 deb/rpm 和 Windows 的 NSIS `.exe`，构建日志里有 `manifest signature verified`？
- [ ] 敏感材料没有进入仓库、日志或 Release 说明？
