# 发布：触发固件与桌面端的构建

固件和桌面端（ToothBrush）各由一个 GitHub Actions 工作流构建。两者都靠推送 tag 触发，但前缀不同。下面的命令用 GitHub CLI（`gh`）。

| 要发布的东西 | tag 前缀 | 工作流 | Release 里的资产 |
|---|---|---|---|
| 固件 | `fw-v` | `.github/workflows/firmware-release.yml` | 四个 `ToothBridgeFirmware_*.bin`、`manifest.json`、`manifest.json.sig` |
| 桌面端 | `app-v` | `.github/workflows/desktop-release.yml` | Linux 安装包（deb / rpm）、Windows 安装包（NSIS `.exe`） |

共用一个 `v*` 前缀时，两个工作流会被同一个 tag 触发，并都去创建那个 tag 的 Release，后写入的一方拿到 422 already_exists 失败。现在每个工作流只认自己的前缀，各建各的 Release。

推 `v1.2.3` 这种不带前缀的 tag 不会触发任何工作流，也不会有任何提示。

## 准备

### 共同前提

- tag 指向的 commit 就是要发布的 commit。工作流 checkout 这个 commit 的内容，与分支头无关。先推 commit 再推 tag，不容易搞错。
- Actions 已启用。
- 本地校验固件产物要用 `tools/sign_firmware.py`，它需要 `cryptography >= 50`（ML-DSA-65）。发行版自带的 `python3` 通常低于这个版本，导入 `mldsa` 时会报 `ImportError`。先建 venv：`python3 -m venv .venv && .venv/bin/pip install -r tools/firmware-signing-requirements.txt`，下文命令里的 `.venv/bin/python` 都指这个环境。

### 固件要的

`FIRMWARE_SIGNING_KEY` secret 已配置。secret 的值是签名私钥 JSON 文件的全部内容。没配时 sign job 会失败，Release 不会产生。

sign job 运行在 `environment: firmware-release` 下。在 Settings → Environments 里给这个环境配 required reviewers，并把 secret 作为 **environment secret** 存入，而不是仓库 secret——否则任何能推 `fw-v*` tag 的人都能让私钥进入自己的进程。

另外，tag 名必须匹配 `^fw-v\d+\.\d+\.\d+([-.][0-9A-Za-z.-]+)?(\+[0-9A-Za-z.-]+)?$`。`fw-v1.0.0+build` 合这条规则；`fw-v1/hotfix`、`fw-v1.0+build` 之类会被 sign job 在签名之前拒掉——目的是防止发出一个所有客户端都读不进来的 Release。

secret 里的私钥还必须与仓库里的公钥配对。检查公钥：

```bash
python3 tools/firmware_signing_key.py show \
  --public-key web/src/services/firmware/firmwarePublicKey.json
```

命令打印公钥指纹。私钥与公钥的配对、轮换、泄露处理见 [FIRMWARE_SIGNING_KEY.md](FIRMWARE_SIGNING_KEY.md)。

### 桌面端要的

先有一个 `fw-v*` Release。桌面端的构建会跑 `web/scripts/fetch-firmware.mjs`，取最新的 `fw-v*` Release 里的固件清单并验证签名。没有这个 Release 时脚本报 `No fw-v* release found`，构建失败。

版本号写在四个文件里：`package.json`、`web/package.json`、`src-tauri/tauri.conf.json`、`src-tauri/Cargo.toml`。安装包的版本取自 `src-tauri/tauri.conf.json`；`Cargo.toml` 的版本不影响安装包，但要跟着改，否则 crate 版本和应用版本对不上。两份 lock 文件里的根包版本同步改。tag 名只决定 Release 的名字，不改变安装包版本，改版本要另提 commit。四个文件写同一个版本号，`app-v` 后面的数字也用这个值。

## 发布固件

1. 确认 secret 已配。在 Settings → Secrets and variables → Actions 里能看到 `FIRMWARE_SIGNING_KEY`。

2. 打 tag 并推送。tag 名带 `fw-v` 前缀，后面的版本号自己定：

   ```bash
   git tag -a fw-v3.2.0 -m "firmware 3.2.0"
   git push origin fw-v3.2.0
   ```

3. 看这次运行的三个 job。

   | job | 做什么 | 失败时 |
   |---|---|---|
   | build | 按矩阵编译四个变体，每个变体合并成一个镜像 | 该变体失败，其它变体继续（`fail-fast: false`）。整个 job 判失败，sign 和 release 跳过 |
   | sign | 检查合并镜像的布局，写 `manifest.json` 并签名，用内置公钥复验 | 中止，不产生 Release |
   | release | 再验一次签名与哈希，创建 tag 对应的 Release，上传资产 | 中止，Release 里没有资产 |

   sign 和 release 只在 tag 触发时运行。

4. 看结果：

   ```bash
   gh run list --workflow=firmware-release.yml --limit 3
   gh release view fw-v3.2.0
   ```

5. 校验下载到的资产。这一步与网页端做的事相同，密钥是仓库里的公钥：

   ```bash
   gh release download fw-v3.2.0 --pattern '*.bin' --pattern 'manifest.json*' --dir /tmp/fw-release   # 下载目录自己换
   .venv/bin/python tools/sign_firmware.py verify /tmp/fw-release
   ```

   输出里每个 bin 一行 `PASS`，最后一行是清单的 tag 和板型数量。签名或哈希对不上时退出码非 0。

变体名与 defaults 文件的对应关系见 [FIRMWARE.md](FIRMWARE.md)。

### 只构建，不发布

`firmware-release.yml` 也支持手动运行。Actions → Build and Release Firmware → Run workflow，选一个分支。手动运行没有 tag，sign 和 release 会跳过，只留下四个 build artifact，用来检查编译是否通过。

## 发布桌面端

1. 确认已有一个 `fw-v*` Release。

2. 提一个版本号 commit 并推送：

   ```bash
   git add package.json package-lock.json web/package.json web/package-lock.json \
     src-tauri/tauri.conf.json src-tauri/Cargo.toml src-tauri/Cargo.lock
   git commit -m "chore: release ToothBrush 0.2.0"
   git push
   ```

3. 打 tag 并推送：

   ```bash
   git tag -a app-v0.2.0 -m "ToothBrush 0.2.0"
   git push origin app-v0.2.0
   ```

4. 看这次运行。有两个构建 job：`build-linux` 在 ubuntu-22.04 上装 Linux 依赖和 Tauri CLI，`build-windows` 在 windows-latest 上构建。两个 job 都装 web 依赖并执行 `npm run build`（即 `tauri build`）。`tauri build` 的 `beforeBuildCommand` 会跑 `fetch-firmware` 和 `vite build`，然后 Linux 打包 deb/rpm，Windows 打包 NSIS `.exe`。两个构建 job 只上传 workflow artifact，最后的 `release` job 下载两边的安装包并创建 Release。工作流不带 `global-input` feature，Release 安装包不含全局输入捕获，界面会显示「当前构建未包含全局捕获」。

   日志里的 `[fetch-firmware] <tag>: manifest signature verified` 说明这份安装包内嵌了哪个固件版本的清单。

5. 看结果：

   ```bash
   gh run list --workflow=desktop-release.yml --limit 3
   gh release view app-v0.2.0
   ```

安装包也挂在这次运行的 Artifacts 里（`bundles-linux` 与 `bundles-windows`）。`release` job 出问题时从 Artifacts 取。

桌面端没有手动触发。工作流只在 `app-v*` tag 推送时运行。要在本地出安装包，见下一节。

## 本地构建，不发 Release

网页端：

```bash
cd web
npm ci
npm run build      # prebuild 先跑 fetch-firmware
```

桌面端：

```bash
npm install
npm --prefix web ci
npm run build      # tauri build，安装包在 src-tauri/target/release/bundle/
```

Linux 上产出 deb/rpm，Windows 上产出 NSIS `.exe`。Windows 构建需要 MSVC 生成工具，WebView2 运行时由安装包在缺失时引导安装。打包目标写在平台配置里：`src-tauri/tauri.linux.conf.json` 与 `src-tauri/tauri.windows.conf.json`。

`npm run build` 的安装包不含全局输入捕获。需要该功能时用 `npm run build:full`（`--features global-input`），Linux 上还需安装 `libevdev-dev`。

在仓库根目录跑 `npm run dev` 起开发窗口，同样先跑 `fetch-firmware`。

`fetch-firmware` 通过 GitHub API 读最新 `fw-v*` Release。没网或想用别的清单时，把 `FIRMWARE_SOURCE_DIR` 指向一个放着 `manifest.json`、`manifest.json.sig` 和各 bin 的目录。目录里的清单必须由内置公钥对应的私钥签，否则照样验不过。做法见 [WEBAPP.md](WEBAPP.md)「用自己的密钥离线联调」。

不要手写 `web/public/firmware/manifest.json` 充当本地 mock。清单的 `tag` 必须匹配 `fw-v…`，否则更新界面按“未通过验签”处理，显示“签名校验失败”。要么用上面的流程生成合法清单，要么不放清单，界面会显示“固件列表暂不可用”。

## 常见失败

| 现象 | 原因 | 处理 |
|---|---|---|
| 推 tag 后 Actions 里没有新运行 | tag 没有前缀或前缀写错，例如 `v1.2.3`、`Fw-v1.2.3` | 用 `fw-v`/`app-v` 小写前缀重打；远端已有同名 tag 时先删：`git push --delete origin <tag>` |
| 同上，但前缀写对了 | tag 打在拆分前缀之前的旧 commit 上，那个 commit 里的工作流还认 `v*` | 把 tag 打在当前分支头的 commit 上 |
| sign job 报 `FIRMWARE_SIGNING_KEY is not set` | secret 没配或名字不符 | 检查 secret，见 [FIRMWARE_SIGNING_KEY.md](FIRMWARE_SIGNING_KEY.md) |
| sign job 报指纹不符 | secret 里的私钥与仓库公钥不配对 | 配对后再打新 tag，不要复用旧 tag |
| 桌面构建在 `fetch-firmware` 处退出 1，提示 `No fw-v* release found` | 还没有 `fw-v*` Release | 先发布固件，再打 `app-v*` tag |
| 桌面构建在 `fetch-firmware` 处验签失败 | 最新的 `fw-v*` Release 由旧公钥签的 | 换密钥时的顺序问题，见 [FIRMWARE_SIGNING_KEY.md](FIRMWARE_SIGNING_KEY.md)「常规轮换步骤」 |
| 同一个 tag 推了两次 | 两次运行向同一个 Release 上传资产，可能互相覆盖或并发 | 等上一次跑完；失败时用 `gh run rerun <run-id>` 重跑，不要重推 tag |
| 推分支后没有任何发布 | 分支推送只在 `dev` / `main` 上跑 `ci.yml` 的检查，其它分支只在开 PR 时跑 | 要发布就推 tag |

## 相关文档

- [FIRMWARE_SIGNING_KEY.md](FIRMWARE_SIGNING_KEY.md)：签名密钥的备份、轮换、泄露处理
- [FIRMWARE_BUILD.md](FIRMWARE_BUILD.md)：手工编译、合并镜像、签名命令
- [WEBAPP.md](WEBAPP.md)：构建期固件拉取与签名校验
- [PROTOCOL.md](PROTOCOL.md)「发布清单」：`manifest.json` 的字段与签名范围
