# 固件签名密钥：备份、轮换与泄露应急

发布流程用一把 ML-DSA-65 私钥给 `manifest.json` 签名，应用内置对应公钥验证签名。签名覆盖哪些字节、验证签名在哪里跑，见 [FIRMWARE_BUILD.md](FIRMWARE_BUILD.md)「签名」一节和 [PQC_PLAN.md](PQC_PLAN.md)「固件真实性」。

本文只讲这把密钥本身：放在哪、怎么备份、怎么换、换完会发生什么。读者是维护发布流程的人。

## 密钥在哪

| 用途 | 位置 | 入库 |
|---|---|---|
| 发布私钥 | 仓库外的文件，示例路径 `~/.config/toothbridge/firmware-signing.json` | 否 |
| CI 用的私钥拷贝 | 仓库 secret `FIRMWARE_SIGNING_KEY` | 否 |
| 公钥与指纹 | `web/src/services/firmware/firmwarePublicKey.json` | 是 |

`firmware-release.yml` 的 `sign` job 跑在 `environment: firmware-release` 下。这个 environment 必须在仓库 Settings → Environments 里配置 **required reviewers**，并把这个 secret 放在该 environment 而不是仓库级：否则任何能推 `fw-v*` tag 的人都能让签名密钥进入自己的进程，受保护环境是这段流程里唯一的人工闸门。不是 environment secret 时也能运行，但审计上应视为未受保护。

私钥文件只有三个字段：

```json
{
  "algorithm": "ML-DSA-65",
  "comment": "Firmware signing secret. Never commit. Losing it means a key rollover.",
  "seed": "<32 字节 seed 的 base64，44 个字符>"
}
```

seed 是 32 字节（256 bit）随机数。完整私钥有 4032 字节，由 seed 确定性展开得到，所以备份 seed 就等于备份签名身份。文件按 `600` 权限存放，不要放进同步盘、备份仓库或任何会复制它的目录。

### 用哪个 Python

下面的命令都用 `python3`。`init`、`sign`、`verify` 需要 `cryptography >= 50`（ML-DSA-65 在这个版本才进标准库包装）。先确认版本：

```bash
python3 -c "import cryptography; print(cryptography.__version__)"
```

输出小于 50 时，调用会以 `ImportError: cannot import name 'mldsa'` 结束。这时改用仓库里装了新版依赖的解释器，其余参数不变：

```bash
.venv/bin/python tools/firmware_signing_key.py init ...
```

没有现成的 venv 时，先建一个再装依赖：

```bash
python3 -m venv .venv && .venv/bin/pip install -r tools/firmware-signing-requirements.txt
```

### 确认当前指纹

```bash
python3 tools/firmware_signing_key.py show \
  --public-key web/src/services/firmware/firmwarePublicKey.json
```

输出公钥长度（1952 B）和 SHA-256。这个命令同时核对 JSON 里记录的 `sha256` 与公钥字节是否一致，不一致时退出码非 0。CI 的 `firmware-manifest` job 跑同一个检查。

要确认手上某把私钥是不是发布密钥，从 seed 派生公钥再比指纹：

```bash
python3 - <<'EOF'
import base64, hashlib, json
from cryptography.hazmat.primitives.asymmetric import mldsa

seed = base64.b64decode(json.load(open("<私钥文件>"))["seed"])
raw = mldsa.MLDSA65PrivateKey.from_seed_bytes(seed).public_key().public_bytes_raw()
print("derived:", hashlib.sha256(raw).hexdigest())
print("pinned :", json.load(open("web/src/services/firmware/firmwarePublicKey.json"))["sha256"])
EOF
```

这段脚本同样需要 `cryptography >= 50`。`.venv/` 已在 `.gitignore` 里，用它不会带到版本库里。

## 备份

- 至少存两份：一份离线介质，一份密码管理器。两处都要记下对应的指纹。
- 备份文件与线上私钥同等敏感。存进网盘或同步目录等于把私钥多复制了几份。
- 不要为了“备份”重新跑 `init`。新 seed 就是新密钥，旧发布全部签名验证失败。
- 私钥丢失的处理与泄露相同：走下面的轮换流程，代价是用户必须更新应用。

## 轮换前必须知道的三件事

**1. 应用只认一把公钥。** 清单里没有 key ID 字段，`manifest.ts` 与 `sign_firmware.py` 都只读内置的那一个公钥。旧密钥和新密钥不能并行，轮换是硬切换。

**2. 公钥编译进应用。** 公钥以 `import` 方式打进包，装好的应用不会去网上取。换公钥等于换信任锚，只有新版应用认识新密钥。

**3. 顺序错了会锁死升级路径。** 新固件配旧应用，旧应用拒绝刷写。新应用配旧固件，新应用也拒绝。所以必须先把新版应用发出去，再发新固件。

具体表现：

| 消费点 | 换密钥后不升级的后果 |
|---|---|
| `web/scripts/fetch-firmware.mjs`（构建期） | 取最新的 `fw-v*` Release 后签名验证失败。CI 里退出码 1，本地且已有旧清单时只打印警告并保留旧清单 |
| `web/src/services/firmware/manifest.ts`（运行时） | 更新界面的板型列表为空，选不到任何镜像 |
| `tools/sign_firmware.py`（默认 `--public-key`） | 旧签名验不过 |
| `ci.yml`、`firmware-release.yml` | 签名前自检、签完复验、上传前复验全部失败，发布中止 |

多公钥与 key ID 在 [PQC_PLAN.md](PQC_PLAN.md)「密钥职责分离」里是设计意图，发布清单这条路径没有实现。要做平滑轮换，得先改清单字段和两侧的签名验证代码。

## 常规轮换步骤

准备：工作区干净，待提交的改动只有公钥和版本号。

```bash
python3 tools/firmware_signing_key.py show \
  --public-key web/src/services/firmware/firmwarePublicKey.json
install -m 600 "<旧私钥文件>" "<备份目录>/fwsign-$(date +%F).json"
```

第 1 步先把旧私钥存档。旧私钥丢了就无法离线复查历史版本，也无法回滚公钥。

```bash
python3 tools/firmware_signing_key.py init \
  --private-key "<新私钥文件>" \
  --public-key web/src/services/firmware/firmwarePublicKey.json
```

第 2 步生成新密钥对，直接覆盖仓库里的公钥文件。目标私钥路径已存在时 `init` 会拒绝并要求显式 `--force`，这道保护用于防误覆盖，不是障碍。命令打印新的 `Public key SHA-256`，记下来。

```bash
gh secret set FIRMWARE_SIGNING_KEY --repo <owner>/<repo> < "<新私钥文件>"
```

第 3 步更新 CI secret。secret 值是整个 JSON 文件内容。没装 `gh` 时在 Settings → Secrets and variables → Actions 里替换同名 secret。

secret 与 tag 上的公钥必须成对。两种错配都会在 sign job 失败，且在写出任何文件之前失败（`sign_command` 先验证签名再写文件）：

- 换了 secret、没提交公钥：新私钥签出的签名，用 tag 上的旧公钥验，失败。
- 提交了公钥、没换 secret：旧私钥签出的签名，用新公钥验，失败。

release job 上传前的复验只防 artifact 在作业之间被改，不防密钥错配。

```bash
python3 tools/firmware_signing_key.py show \
  --public-key web/src/services/firmware/firmwarePublicKey.json
tools/test_firmware_manifest.sh
```

第 4 步本地自检。`test_firmware_manifest.sh` 用一次性密钥做签名与验证往返，不碰发布私钥。

```bash
git add web/src/services/firmware/firmwarePublicKey.json
git commit -m "chore(firmware): rotate release signing key"
git push
```

第 5 步提交公钥，同时提升应用版本号。版本号在 `web/package.json`、`package.json`、`src-tauri/tauri.conf.json`。轮换要求用户换到新版应用，这次提交应当带上版本号变更，否则桌面安装包的版本仍是旧值。tag 只能指向已推送的 commit，先推 commit 再打 tag。

公钥文件只应由轮换改动。开发联调换自己的密钥对时不要提交这个文件，做法见 [WEBAPP.md](WEBAPP.md)「用自己的密钥离线联调」。

第 6 步打 tag。固件用 `fw-v*`，桌面端用 `app-v*`，两个前缀各触发各的 workflow、各自创建自己的 Release，不抢同一个 Release 对象。推送命令与产物校验见 [RELEASING.md](RELEASING.md)。

轮换时两者有个依赖：桌面端的 `prebuild` 会跑 `fetch-firmware`，取最新的 `fw-v*` Release 并用内置公钥验签。新应用内置的是新公钥，如果当时最新的 `fw-v*` 还是旧公钥签的，验不过就退出码 1，桌面构建失败。两种走法：

- 固件先行：先 `git tag -a fw-v<版本>` 发出新密钥签的固件 Release，再打 `app-v<版本>`。桌面构建一次过。代价是新固件已可下载，但装好的旧应用还验不过它，要等用户更新应用才能刷。
- 应用先行：先打 `app-v<版本>`。桌面构建会在 `fetch-firmware` 处失败，等 `fw-v<版本>` 发完再 re-run 桌面 workflow。

```bash
git tag -a fw-v<版本> -m "<说明>"
git push origin fw-v<版本> # 固件 Release 先出
git tag -a app-v<版本> -m "<说明>"
git push origin app-v<版本> # 再出桌面包
```

第 7 步，两个 Release 都发布后做验证。`fw-v*` 的 build → sign → release 全绿时，Release 说明里会打印新指纹。用新应用刷一次固件，确认更新界面能列出板型。注意用 `v*` 打 tag 不会触发任何 workflow。

## 私钥泄露时的处理

立即执行上面第 2～7 步，不要等下一个版本窗口。

已发布版本无法吊销。清单没有有效期，也没有吊销列表，旧签名永久有效。旧版应用仍信任旧密钥，泄露期间别人可以用旧密钥签一份恶意清单，旧版应用会接受。唯一的补救是让用户尽快换到新应用。

同时做三件事：

1. 发安全公告，写清旧指纹作废、新指纹、下架时间。
2. 排查泄露路径：同步盘、备份、聊天记录、CI 日志、其他机器的家目录。
3. 清掉这些位置上的旧私钥副本。留着它只用于离线复查时，要么加密存放，要么删除。

## 失败与处理

| 现象 | 原因 | 处理 |
|---|---|---|
| sign job 报 `FIRMWARE_SIGNING_KEY is not set` | secret 未配置或名字不符 | 检查 secret 名，重新设置 |
| sign job 退出非 0，提示指纹不符 | tag 上的公钥与 secret 里的私钥不配对 | 公钥和私钥配对后再打新 tag，不要复用旧 tag |
| 发布完成后更新界面没有板型 | 应用内置公钥与清单签名密钥不配对 | 发匹配的应用版本 |
| 桌面构建在 `fetch-firmware` 处退出 1 | 最新的 `fw-v*` Release 还是旧密钥签的清单 | 打 `fw-v*` 固件 tag 并等它发布完成，再 re-run 桌面 workflow |

回滚公钥：用 `git revert` 撤掉公钥提交并重新发布，应用回到旧信任锚。前提是旧私钥还在备份里。没有备份就无法回滚。

旧私钥更稳妥的用途是离线复查历史版本：

```bash
.venv/bin/python tools/sign_firmware.py verify \
  --public-key "<旧公钥文件>" \
  --expected-fingerprint <旧指纹> \
  "<下载目录>"
```

## 不受影响的部分

- 设备端不验证签名。轮换密钥不影响 `idf.py flash`、esptool 和「本地固件文件」入口。
- 安全启动与 flash encryption 都没有启用。签名只保护下载路径，不保护已经写进 flash 的内容。
- 设备身份密钥（配对用的 ECDH P-256 与 ML-KEM）与发布密钥无关，轮换发布密钥不需要重新配对。
