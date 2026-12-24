# 后量子密码迁移计划

本文规划 ToothBridge 从 P-256 ECDH 迁移到抗量子密钥建立与固件签名的路线。参照 NIST FIPS 203/204/205 与 NSA CNSA 2.0，但不声称 CNSA 2.0 合规：本项目不是国家安全系统（NSS），CNSA 2.0 只作为目标形态和时间节奏的参照。

## 结论摘要

- 唯一暴露在量子风险下的是静态 ECDH。AES-256-GCM 与 SHA-256 不需要更换，AES-256 正是 CNSA 2.0 指定的对称算法。
- 目标是混合密钥交换：每次连接生成临时 ML-KEM 密钥对，会话密钥由「静态 ECDH 共享秘密 + 临时 KEM 共享秘密」共同派生。这样即使 ECDH 将来被破解，已录制的流量也解不开。
- 第一步不是写密码代码，而是给协议加握手分片和能力协商。ML-KEM 公钥 1184 字节，装不进现在 460 字节的 `encryptedData`，没有分片就无从谈起。
- 批次 5 已把新配对切到 suite 2：ML-KEM-1024 密钥交换 + ML-DSA-65 身份签名，握手不含 ECDH。静态 ECDH 只保留给升级前已配对的设备，直到兼容窗口关闭。
- 批次 4 已补上「发布资产真实性」：发布清单用 ML-DSA-65 签名，浏览器和命令行工具用内置公钥验证签名，验证不通过就拒绝刷写。它防的是下载内容被替换，不保护启动过程——ESP32-S3 的 ROM 只认 RSA-3072，这条硬件约束不变。签名只约束「网页端和桌面端从 Release 下载再写入」这一条路径；自己编译的固件用 `idf.py flash` / esptool 直接写，不经过签名验证。
- 批次 0 到 5 已全部实施。批次 5 用 ML-DSA-65 身份 + ML-KEM-1024 取代 ECDH 握手；旧套件只为已配对设备保留兼容窗口，新配对只走 suite 2。

## 背景

NSA 公告要求 NSS 的运营方立即加速向量子抗性算法迁移，并把固件签名和硬件信任根单列为难点。公告没有给出所谓「近期发现」的具体算法或攻击细节，本文不据此调整算法选择。无论那个发现的具体性质如何，工程结论一致：缩短 ECC 密钥的使用寿命，引入混合 PQC，把密码学敏捷性做进协议。

本项目的威胁模型：

| 角色 | 能力 | 目标 |
|---|---|---|
| 蓝牙范围内的被动监听者 | 可录制全部空口流量，可长期保存 | 录下的键盘内容、文件名、文件内容 |
| 蓝牙范围内的主动攻击者 | 可注入、可替换握手消息 | 向已配对主机注入按键 |
| 拿到设备或主机的人 | 可读 flash、可读 IndexedDB 或钥匙串 | 长期密钥，以及用它解开历史流量 |
| 恶意发布源 | 可替换固件下载资产 | 让用户刷入带后门的固件 |

「先收集、后解密」对应第一类角色。这是本次迁移要消除的主要风险。

## 现状盘点

### 密码学资产

| 资产 | 代码位置 | 算法 | 量子风险 | 处置 |
|---|---|---|---|---|
| 静态身份密钥对 | `SecureSession.cpp:132-157`、`SecureSession.cpp:314-342` | ECDH P-256 | Shor 算法直接解出私钥 | 降级为认证分量，长期移除 |
| 会话密钥派生 | `SecureSession.cpp:348-425` | HKDF-SHA256，32 字节随机 salt | 无实质风险 | 保留，扩充组合器输入 |
| 数据加密 | `SecureSession.cpp:428-492` | AES-256-GCM，每包随机 IV | Grover 后仍有 128 位强度 | 保留 |
| 配对身份标签 | `SecureSession.cpp:684-697` | MD5 截断到 48 位 | 与量子无关，碰撞成本约 2^24 | 换 SHA-256 截断 128 位 |
| 文件完整性 | `ble_taskexec.cpp:259-267` | SHA-256 | 无实质风险 | 保留 |
| 固件分发 | `web/scripts/fetch-firmware.mjs:52-56` | HTTPS 加长度校验，无签名 | 供应链风险，与量子无关 | 本轮不处理，风险接受（见风险表） |
| BLE 链路加密 | `sdkconfig` 中 `CONFIG_BT_NIMBLE_SM_LVL=0` | 未启用 LE Secure Connections 强制 | 不作为安全边界 | 明确继续不依赖 |

### 三个结构性问题

**静态-静态 ECDH 没有前向保密。** 双方每次连接都用同一对公钥算出同一个共享秘密，会话密钥等于 HKDF(公开 salt, 共享秘密)。代码见 `SecureSession.cpp:594` 与 `ECDHContext.tsx:350-356`。salt 通过 CHALLENGE 明文下发，所以拿到静态私钥或共享秘密的人能解开任何一次录制的会话。换成量子攻击也是同一条路径：录下流量，等 ECDH 可破，全部解开。这是本次迁移的主因。

发射端本地对共享秘密的保护不足，进一步放大了这个问题。桌面端优先存 OS 钥匙串，没有 secret-service 时回退到加密 IndexedDB。网页端把秘密加密后存 IndexedDB，口令模式用 Argon2id 派生密钥，passwordless 模式用硬编码密钥（`EncryptedStorage.ts:175-176`），等于不设防。

**身份标签只有 48 位。** `hashKey()` 用 MD5 取前 12 个十六进制字符，标签直接决定板子用槽位里哪把私钥做 ECDH。要利用它，攻击者还需要板子侧的静态公钥，而这把公钥不在空口传输，所以不是现成的远程漏洞。但身份绑定的强度不该由 48 位决定，迁移时会改到这段代码，顺手换成 SHA-256 截断 128 位，成本几乎为零。

**固件没有签名。** `fetch-firmware.mjs` 只比对文件长度，网页端用 esptool-js 直接写 flash。`CONFIG_SECURE_BOOT` 没有启用，也没有 OTA 分区。发布资产或下载链路被替换，用户就会刷入任意固件。这对应公告里「固件签名与硬件信任根」那一段。本轮不修这项，风险接受条件见风险表。

### 硬件与平台约束

| 约束 | 事实 | 对方案的影响 |
|---|---|---|
| 芯片 | ESP32-S3，8 MB flash，八线 PSRAM | RAM 和 flash 足够跑 ML-KEM-768 |
| ROM 安全启动 | ESP32-S3 只验 RSA-3072（IDF 5.5.4 的 S3 无 ECDSA SBv2 方案） | 这代芯片做不出抗量子的启动根 |
| 默认构建 | `CONFIG_TOOTHPASTE_SOFTWARE_CRYPTO=y` | 私钥已存在 NVS，PQC 继续走软件 |
| ATECC608B（可选构建） | 只支持 ECC P-256、AES-128-GCM、SHA-256 | 无法承载 ML-KEM/ML-DSA；ATECC 发布变体默认启用身份包装（`TOOTHPASTE_ATECC_IDENTITY_WRAP=y`）：KEK 存芯片数据槽，AES-256-GCM 包装 NVS 中的 ML-DSA 私钥。芯片须按模板配置并锁定配置区、数据区和 KEK 槽；配置区未锁时 ATECC 固件在 RNG 自检处拒绝启动，配置区已锁但数据区未锁或 KEK 槽不可用时拒绝该 KEK。已有 v1 明文身份保留原身份并打 `WARN`，新身份生成和 `ver=2` 加载失败。所有 ATECC 构建的应用层密钥、盐、nonce、IV 和存储卷参数随机数来自芯片 RNG。ATECC 继续承载旧 ECDH 槽位 |
| ATT MTU | 固件请求 517，单包载荷 514 字节 | ML-KEM-768 公钥 1184 字节，必须分片 |
| 现有包上限 | `encryptedData` 460 字节，响应 `challengeData` 150 字节 | 握手消息需要新包类型，不能复用数据包 |

ATECC 这一条要写明：采用硬件模式并不等于 PQC 私钥受芯片内算法保护。suite 2 的临时 ML-KEM-1024 私钥会落在 RAM 里（用完擦除）；长期 ML-DSA-65 身份私钥用芯片数据槽 KEK 包装后存 NVS，防的是只拿到 flash 的人，不防能在这块板上运行代码或操作 I2C 的人。配置区未锁时 ATECC 固件拒绝启动。配置区已锁但数据区未锁或 KEK 槽不可用时拒绝该 KEK：已有 v1 明文身份保留原身份并打 `WARN`，新身份生成和 `ver=2` 加载失败。所有 ATECC 构建的应用层随机数来自芯片 RNG，自检失败时拒绝启动，不回落到 ESP32 RNG。

## 目标架构

### 密钥建立

目标形态是混合密钥交换，静态 ECDH 负责身份认证，临时 KEM 负责前向保密：

```
ss_static = ECDH(设备静态私钥, 发射端静态公钥)        # 与今天相同
ss_kem    = ML-KEM-768 封装/解封装结果                # 每次连接新生成

K_sess = HKDF-SHA256(
           salt = salt0 || transcript_hash,
           ikm  = ss_static || ss_kem,
           info = "toothpaste-v2 aead",
           len  = 32)
```

两个共享秘密缺一不可。派生方式与 hybrid TLS 的 `X25519MLKEM768` 一致，不自行设计组合逻辑。

### 握手时序

```
发射端                                          板子
  |--- AUTH（静态 P-256 公钥，明文）------------>|
  |<-- CHALLENGE(salt0, caps) ------------------|   双方可算 ss_static
  |    K0 = HKDF(salt0, ss_static, "v2-kex")    |
  |<-- KEM_PUB（用 K0 加密的临时 ML-KEM 公钥）---|   按 420 字节分片
  |--- KEM_CT（封装密文，1088 字节）------------>|   按 420 字节分片
  |    K_sess = HKDF(salt0||transcript, ...)    |
  |--- VERIFY(nonce || transcript_hash) ------->|
  |<-- PONG(nonce) -----------------------------|
  |    后续数据包全部用 K_sess                   |
```

与今天相比只多了两步：板子下发临时 KEM 公钥，发射端回封装密文。AUTH 与 CHALLENGE 完全复用。对端是旧固件时，CHALLENGE 里没有 `caps`，发射端按 v1 继续，不发新消息。

KEM_PUB 用 K0 加密，目的是让主动攻击者无法替换它。没有这个绑定，中间人可以塞入自己的公钥，让双方各算各的。

### 安全边界要写清楚

混合方案抗的是「先收集、后解密」，不抗「连接时就在线的量子攻击者」。后者的做法是先破解 ECDH 解出 K0，再替换 KEM_PUB，于是两半都落到攻击者手里。这与 hybrid TLS 的边界相同。要抗活跃量子攻击，必须让身份本身抗量子，也就是批次 5 的 ML-DSA 身份。文档和 UI 不要把批次 2 说成「已经量子安全」。

临时 KEM 只保护会话内容，不保护身份。静态私钥泄露后，攻击者仍能冒充该主机向板子注入按键，只是解不开过去的会话。身份的抗量子要等批次 5。

### 配对带外信道的改造

现在板子通过 USB HID 打字输出完整公钥，44 个字符。ML-KEM 公钥 1184 字节，base64 后约 1600 字符，ML-DSA 公钥更大，这条信道撑不住。

改为承诺制：

1. 板子生成身份密钥包，放进新增的只读 GATT 特征值。
2. 板子把 `SHA-256(公钥包)` 的 base64（44 字符）经 HID 打出。
3. 发射端读特征值，自己算哈希，与打出来的值比对。一致才接受。

带外信道的带宽从此与密钥长度无关。同时用户的动作从「复制粘贴 44 个字符」变成「确认」，少一步出错机会。Caps Lock 导致的大小写翻转在 base64 承诺值上仍会出现，保留现有的反转重试逻辑。

### 固件真实性

发布资产签名的部分已实施（批次 4）。启动链与设备侧强制的部分仍未做，见下面的表与实施草案。

| 层 | 做法 | 能防什么 |
|---|---|---|
| 发布资产（已实施） | 发布流程用 ML-DSA-65 签 `manifest.json`，内含每个二进制的 SHA-256 | 资产被替换、CDN 被污染 |
| 刷机前（已实施） | 网页端和 CLI 工具用内置公钥验证签名，失败拒绝刷写 | 用户刷入被替换的固件、下载损坏 |
| 启动（未实施） | 可选启用 secure boot v2（RSA-3072）加 flash encryption | 物理改写 flash 后启动 |
| 启动根的抗量子（硬件限制） | 本代芯片做不到 | 需要下一代硬件或外挂安全芯片 |

表格最后一行的意思是：ML-DSA 只能验到「应用层」。ESP32-S3 的 ROM 不认 ML-DSA 和 LMS，所以启动链的根仍是经典算法。这是硬件约束，不是实现选择，验收时不要把它算成「已支持 PQ 固件签名」。

已实施的签名只保护下载路径。设备被物理写入恶意 flash 后仍能启动，因为 ROM 不验 ML-DSA。发布说明不要写成「固件签名已验证完整性」。

#### 实施草案

目标是把「发布资产真实性」和「设备侧执行授权」分开：前者已在批次 4 完成，后者只作为可选的生产锁定变体，不改变默认刷机方式。

**信任链与容量预算**

- 当前启动链是 ROM → IDF 二级 bootloader（Secure Boot V2，下称 SBv2；RSA-3072）→ app。ROM 不认 ML-DSA/LMS，PQ 签名验证只能从应用层开始。
- IDF 二级 bootloader 默认分区表偏移 0x8000，空间上限 32 KB；当前 8 MB 构建的 bootloader 为 22,272 B，开 SBv2 后只剩约 6 KB。放不下签名验证代码时，先把分区表挪到 0x11000（上限 64 KB）；仍不够再做第三级 boot manager，不要硬塞。
- 第三级 boot manager 要自己完成镜像加载、MMU/cache 配置和跳转，工作量大；只有需要 A/B 或 ML-DSA-65 时才采用。
- ESP32-S3 的 SBv2 只有 RSA-3072，不要按 ECDSA 设计。

**签名覆盖范围**

- 只签一个明确的字节范围：镜像头、镜像体、受保护元数据（板型、版本、安全计数器）。
- 安全相关字段必须来自签名区；未签名区只允许白名单字段。出现未知的未签名字段直接拒绝，避免解析歧义。
- 板型和变体写入签名元数据，刷写工具在写 flash 前比对，防止把 8 MB 镜像刷进 4 MB 板。

**密钥职责分离**

- bootloader 只持公钥；应用侧 updater 和刷写工具不持私钥。
- 刷写前验一次，启动/handoff 前再验一次，两次使用同一套策略。
- 公钥可以有多个（轮换），按 key ID 选择；私钥只在 CI 的受保护环境或外部 signer 中。

**发布签名**

- 发布流程对 `manifest.json` 签名，二进制经清单里的 SHA-256 被覆盖：一个 3.3 KB 签名保护整轮发布。不单独给每个二进制签名。manifest 至少包含 tag、板型、文件名、长度、SHA-256。
- 签名算法用 ML-DSA-65；签名密钥与设备身份密钥分开。
- 构建时（`web/scripts/fetch-firmware.mjs`）和刷写前（网页/桌面端）都用内置公钥验证签名；公钥指纹写进仓库并在发布说明中公布。
- 开发密钥与发布密钥分离；发布密钥只在受保护环境使用，签完由独立步骤验证签名。
- 网页发布源被篡改时，前端内置公钥也可能被替换；文档要写明签名 manifest 不是硬件信任根，桌面端和可选的锁定变体才是更强的边界。

**防回滚**

- 仅在做 OTA 时启用。ESP32-S3 的 eFuse `SECURE_VERSION` 为 16 位；IDF anti-rollback 要求两个 OTA 槽且不能有 factory 分区；SuperMini 在保留 2.4 MB 存储时放不下。
- 计数器只用于安全修复版本，不要每次发布都烧；烧写前再次验证签名，烧写后读回确认。

**算法选择**

| 算法 | 标准状态 | 签名 / 公钥 | 签名验证开销 | 状态性 | 适用位置 |
|---|---|---|---|---|---|
| ML-DSA-65 | FIPS 204 正式 | 3309 B / 1952 B | 本机 `-fstack-usage` 实测 verify 约 56.4 KiB | 无状态 | manifest、第三级 boot manager |
| LMS/HSS | SP 800-208 | 约 1–3 KB / 56–112 B | 验证器小、栈小 | 有状态 | 二级 bootloader |
| FN-DSA-512 | FIPS 206 草案 | 666 B / 897 B | 约 5 KiB 栈 | 无状态 | 不作为生产候选：草案未定稿、依赖浮点、S3 上要另测 |

**实施顺序**

1. 先做签名 manifest，不动 bootloader。发布流程用 ML-DSA-65 签 `manifest.json`；`fetch-firmware.mjs` 构建时验证签名，网页/桌面端刷写前再验一次；公钥 pin 在源码和桌面二进制里。这一步能挡资产替换和下载损坏，挡不住网页发布源被篡改。
2. 需要设备侧强制时再做锁定变体。8/16 MB 板可在 IDF 二级 bootloader 里叠加 LMS/HSS 验证签名：app 保留 IDF 的 RSA 签名，bootloader 再用 LMS 验一次；SBv2 锚定 bootloader，容量不够时把分区表挪到 0x11000。需要 ML-DSA-65 时走第三级 boot manager 加 PSRAM 栈，若要 A/B 再接受双槽布局。4 MB SuperMini 不做双槽。
3. 锁定变体单独发布、单独密钥、单独文档，默认构建保持开放；不要让普通用户无意中烧 eFuse。

以上方案不改变一个事实：ESP32-S3 的 ROM 启动根仍是 RSA-3072；PQ 签名只覆盖应用层，验收时不要写成「已支持 PQ 启动链」。

### 密码学敏捷性

三处改动让后续换算法不用再改协议：

- `DataPacket` 增加 `cryptoSuite` 字段。接收方按 suite 选实现，未知 suite 回明确错误，不静默降级。
- `ResponsePacket` 增加 `caps` 位域，随 CHALLENGE 一起下发。发射端据此判断对端是否支持 v2 握手、支持哪些 suite。位域缺失表示 v1，不需要额外的往返，也不必靠固件版本字符串猜能力（`supportsVerify` 那种模式保留，用于旧固件兼容）。
- 握手分片带 `fragIndex` 和 `fragCount`，长度上限独立于数据包，将来 HQC 或 ML-KEM-1024 不用重新设计传输层。

## 协议变更清单

| 变更 | 位置 | 体积 | 兼容性 |
|---|---|---|---|
| `PacketID.HANDSHAKE_PACKET = 2` | `shared/toothpacket.proto` | 1 字节 | 旧固件应忽略未知 packetID，需实测确认 |
| `HandshakePacket{type, fragIndex, fragCount, data}` | 同上 | ≤ 430 字节 | 新增 |
| `DataPacket.cryptoSuite` | 同上 | 1–2 字节 | 旧固件忽略未知字段 |
| `ResponsePacket.caps` | 同上 | 2–4 字节 | 随 CHALLENGE 下发，旧发射端忽略未知字段 |
| `ResponsePacket.handshakeData` | 同上 | ≤ 480 字节 | 新增，板子 → 发射端的握手指令分片，含 iv/tag（批次 1 补充） |
| `ResponseType.UNSUPPORTED_SUITE / HANDSHAKE_FRAGMENT` | 同上 | 0 | 新增枚举值，旧发射端忽略未知通知 |
| `ResponseType.HANDSHAKE_MTU_TOO_SMALL (13)` | 同上 | 0 | 新增枚举值；链路装不下握手时提前回报，`handshakeData = mtu u16 + maxFragments u8` |
| 分片字段真正启用 | `DataPacket.packetNumber/totalPackets` | 0 | 字段已存在，`ECDHContext.tsx:339-340` 目前固定填 1 |
| 配对身份标签 | `SecureSession::hashKey` | 0 | 换算法后旧登记失效，需重新配对 |

握手分片的重组状态只在单连接内有效，断开即丢。要设三道上限：单次握手总字节数、分片数、重组超时。否则半包堆积会变成新的内存耗尽入口。
批次 5 追加的协议面（不新增 protobuf 字段）：

| 变更 | 位置 | 兼容性 |
|---|---|---|
| `cryptoSuite=2` | `DataPacket.cryptoSuite` | 旧固件回 `UNSUPPORTED_SUITE`，不降级 |
| caps `PQC_IDENTITY`（位 3）与 suite 2 位（位 9） | `ResponsePacket.caps` | 旧发射端忽略未知位 |
| 只读身份分片 13 × 160 B | GATT `19b10003`–`19b1000f` | 旧发射端不读；旧固件没有这些特征 |
| `HandshakePacket.type` 3/4/5 | CLIENT_IDENTITY / BOARD_SIG / CLIENT_SIG | 传输层只校验 ≤255，未知类型在消费方丢弃 |
| AUTH 载荷改为 32 字符身份标签 | `AUTH_PACKET.encryptedData` | 仅 `cryptoSuite=2` 时生效；旧路径不变 |


## 实施批次

| 批次 | 内容 | 产出 | 验收 |
|---|---|---|---|
| 0 盘点与护栏 | 本文档评审定稿。CI 加规则：禁止新增 MD5、SHA-1、RSA-2048 以下。协议扩展草案写进 `PROTOCOL.md` | 本文档、协议草案 | 评审通过 |
| 1 分片与协商 | proto 扩展。固件分片重组加超时。`caps` 位域。TS 与 Python probe 同步。旧路径行为不变 | 可承载任意长度握手消息的传输层 | v1 连接全部回归通过。分片 fuzz 不崩溃。半包按时释放 |
| 2 混合密钥交换 | 固件引入 ML-KEM-768 实现。每次连接生成临时密钥对。KEM_PUB 用 K0 加密。组合器与 transcript 绑定。VERIFY 扩展 | v2 握手可用，可由 `caps` 位域开关 | 泄露静态私钥后，录制流量仍无法解开。降级测试通过。性能基线记录 |
| 3 默认启用与迁移 | 新配对强制 v2（对端支持时）。旧配对提示重新配对。标签改 SHA-256 截断 128 位 | 默认走 v2 | 5 槽 LRU 行为不变。旧配对可重配。三个平台的回归测试通过 |
| 4 固件真实性（发布资产） | 发布流程用 ML-DSA-65 签 `manifest.json`。构建期与刷机前都验证签名，公钥内置 | 签名清单、验证工具、拒绝未签名资产 | 篡改清单/二进制/签名都被拒绝；三个客户端结论一致 |
| 5 纯 PQC 身份 | ML-DSA 身份签名。ML-KEM-1024。退役 ECDH | 不含 ECC 的握手 | 无 ECC 互操作通过。活跃量子攻击模型下的替换测试通过 |

批次 0 和 1 不动现有握手，可以单独发布。批次 2 的代码量最大，建议单独开分支，避免与文件传输的改动混在一起。本轮按 0 → 1 → 2 → 3 → 4 → 5 的顺序推进。

### 实施记录（2026-12-04）

| 批次 | 状态 | 已完成的内容 |
|---|---|---|
| 0 | 已实施，评审待维护者确认 | 本文档；`tools/check_crypto_policy.py` + `.github/crypto-policy-allowlist.json` + `.github/workflows/ci.yml`；[PROTOCOL.md](PROTOCOL.md) 的「握手分片传输」「v2 密钥交换草案」两节 |
| 1 | 已实施，真机回归通过 | proto 扩展；固件 `handshake_reassembly.{h,cpp}` + caps + suite 校验；`web/src/services/packetService/handshake.ts` + vitest；`tools/ble_probe.py` 的 caps/分片/重组/`--selftest`，以及无 HID 的 `--verify-only` 验证模式 |
| 2 | 已实施，真机 v2 通过 | `firmware/components/pqc`（PQClean ML-KEM-768）；`ble_v2.{h,cpp}` + K0/K_sess/transcript；分片传输复用；noble / cryptography 客户端；caps 固化与降级拒绝 |
| 3 | 已实施，真机通过 | 配对标签改 SHA-256 截断 128 位；`SlotManager` 标签版本迁移；新配对在 v2 完成前不写入配对槽；caps 增加 `PAIRING_LABEL_SHA256`；网页端旧配对状态与重配提示；探针 `--re-pair`；固件 0.14.0 |
| 5 | 已实施，真机通过 | suite 2：ML-DSA-65 身份签名 + ML-KEM-1024；身份包经只读 GATT 分片读取、HID 输出 44 字符承诺值；新配对不再生成 ECDH 密钥；固件 0.15.0 |
| 4 | 已实施（发布资产部分），真机写入通过 | `tools/sign_firmware.py` + `tools/firmware_signing_key.py` + `tools/check_firmware_layout.py`；`web/src/services/firmware/manifest.ts` + vitest；`fetch-firmware.mjs` 与 `UpdateOverlay` 两处都验证签名；发布工作流分 build、sign、release 三个 job；变体列表补上 SuperMini 的 MSC 变体 |

相对本文原草案，批次 0/1 补了两处协议字段：

- `ResponsePacket.handshakeData`。板子 → 发射端的 KEM_PUB 只能走 notify 特征，`challengeData` 的 150 B 装不下 1184 B 公钥。新增字段承载 `iv(12) || ciphertext || tag(16)` 分片，避免再开一条 GATT 特征。
- `ResponseType.UNSUPPORTED_SUITE (11)` 与 `HANDSHAKE_FRAGMENT (12)`。前者让「未知 suite 回明确错误」有具体报文，后者给板子发出的握手分片一个独立通知类型。

验收状态：

- 分片 fuzz：`tools/test_handshake_reassembly.sh` 通过（200000 次随机操作，ASan + UBSan）。
- 半包释放：主机测试覆盖 5000 ms 边界；固件的 packetTask 以 100 ms 粒度轮询超时，实际释放延迟 ≤ 100 ms。断连时立即清零。
- 真机（SuperMini，0.12.0，ATT MTU 517，2026-12-04）：
  - v1 回归：AUTH → CHALLENGE → HKDF → VERIFY/PONG 全部通过，响应携带 `fw=0.12.0`、`caps=0x00000001`（HANDSHAKE_FRAGMENT）。
  - 分片重组：一条 1200 B 测试消息按 420 B 切成 3 片（线上 476/476/416 B），固件日志 `HANDSHAKE complete type=240 bytes=1200 fragments=3`。
  - 半包释放：只发 1/2 片并保持连接，固件在 5010 ms 时打印 `HANDSHAKE reassembly timeout (5000 ms), partial message dropped`。
  - 未知 suite：发送 `cryptoSuite=1` 的数据包，固件回 `UNSUPPORTED_SUITE` 并打印 `Unsupported cryptoSuite=1, packet dropped`。
- 旧路径：v1 握手代码未改，0.12.0 固件构建通过。旧固件（0.11.x）收到 `packetID=2` 的行为按代码路径确认会被忽略（nanopb 不校验枚举范围，旧分发无匹配分支），但未做回刷旧固件的实测，留待有旧版本二进制时补测。
- 跨端一致性：固件、TypeScript、Python 使用同一组上限（8192 B / 430 B / 32 片 / 5000 ms），各自的测试覆盖同一组边界；尚未做三端同一随机流的逐字节互通测试。

### 批次 2 实施记录（2026-12-04）

- ML-KEM-768：vendored PQClean `clean` 实现（经 `pqcrypto-mlkem 0.1.1` 取得），放在 `firmware/components/pqc`。NIST KAT 哈希与 PQClean `META.yml` 一致（`535253...`），`tools/test_mlkem_kat.sh` 固化该检查。
- 三端互通：同一 64 字节 seed 的 pk/sk、同一 32 字节 message 的 ct/ss 在 C / noble(TypeScript) / cryptography(Python) 逐字节一致；`tools/test_mlkem_interop.sh` 覆盖 C↔TS、C↔Python 双向解封装。
- 握手：AUTH `cryptoSuite=1` 表示请求 v2；板子生成临时 ML-KEM 密钥对、派生 K0、经 `HANDSHAKE_FRAGMENT` 分片发 KEM_PUB；发射端回 KEM_CT（`HANDSHAKE_PACKET`，K0 加密）；双方按 `salt0||transcript_hash` / `ss_static||ss_kem` 派生 K_sess；VERIFY 携带 `transcriptHash`。
- 降级：发射端按 MAC 固化 v2 能力；见过 v2 后再收到 v1 caps 直接拒绝，重新配对清除固化。固件在 KEM_CT 完成前拒绝数据包，完成后只接受 suite 1。
- transcript 编码抽成纯函数 `v2_transcript.{h,cpp}`，C/TS/Python 共用同一向量（`9bc779...`），`tools/test_v2_transcript.sh` 在主机上校验 C 侧输出。
- ATECC 构建不启用 v2：`ss_static` 留在 TempKey，组合器需要它在 RAM；caps 只声明分片传输位。硬件模式仍是 v1，直到评估导出共享秘密或换支持 PQC 的安全芯片。
- 体积：0.13.0 相对 0.12.0，应用 flash +16,288 B（约 15.9 KiB，预算 40 KiB）；静态 RAM +3.7 KiB（KEM pk/sk/K0/transcript）；PacketWorker 任务栈 16→32 KiB，实测 v2 峰值余量 15.1 KiB。

批次 2 真机结果（SuperMini，MTU 517，2026-12-04）：

| 指标 | 目标 | 实测 |
|---|---|---|
| 握手新增流量 | ≤ 4 KB | 约 2.8 KB（KEM_PUB 1184 + KEM_CT 1088 + 分片/加密开销） |
| 连接建立耗时增量 | ≤ 500 ms | 约 230 ms（CHALLENGE 后 KEM 交换 + VERIFY 往返） |
| 解封装耗时 | ≤ 20 ms | 11.8 ms |
| 固件 RAM 增量 | ≤ 32 KB | 静态 +3.7 KB；PacketWorker 栈 16→32 KB，v2 峰值余量 15.1 KB，实际增量约 16 KB |
| 固件 flash 增量 | ≤ 40 KB | +16,288 B（约 15.9 KiB，0.12.0 → 0.13.0） |
| 旧客户端兼容 | 可连接 | `--v1` 真机 VERIFY/PONG 通过（transcript=0） |
| 前向保密 | 静态私钥泄露不可解 | `v2.test.ts`：缺 ss_kem 派生的密钥无法解密 v2 密文 |
| 降级防护 | v2 后收到 v1 应答即中断 | `chooseHandshake` 单测覆盖 + 发射端 caps 固化 |

真机日志要点：`v2 offered: keygen=8356us send=65926us frag=420B x 3`；`v2 active: decaps=11828us total=12453us (stack headroom 15064 B)`；suite 1 的 CONSUMER 包解密 385 µs 并成功调音量。

v2 会话中发送 `cryptoSuite=2`：固件回 `UNSUPPORTED_SUITE` 并打印 `Unsupported cryptoSuite=2, packet dropped`；suite 0 在 v2 会话中按降级丢弃。

首次真机测试发现 PacketWorker 16 KB 栈在 decaps 时溢出（keygen 后只剩 2.7 KB），已将任务栈提升到 32 KB；这是 ML-KEM clean 实现的实测需求。

### 批次 2 的实现要点

- ML-KEM 用组件隔离，放进 `components/pqc`，对外只暴露三个函数：`keypair`、`encaps`、`decaps`。将来 mbedTLS 或 PSA 提供原生实现时整块替换。
- 选参考实现而不是手写。常数时间检查要覆盖解封装路径，KyberSlash 一类问题都出在除法与分支的编译结果上。
- 临时密钥对在连接建立后立即擦除，断开时再擦一次。PSRAM 里不留副本。
- 组合器只接受定长输入，长度不符直接失败，不做截断。

### 批次 3 实施记录（2026-12-04）

配对标签：

- `SecureSession::hashKey` 改为 `SHA-256(base64(对端未压缩公钥))` 取前 16 字节，输出 32 个小写十六进制字符。截断与格式化抽成纯函数 `firmware/components/SecureSession/pairing_label.{h,cpp}`，主机测试 `tools/test_pairing_label.sh`（ASan + UBSan）覆盖 128 位截断、长度、大小写。
- 同时修掉一个旧缺陷：AUTH 公钥的 base64 有 88 字符，旧代码把它拷进 70 字节缓冲再算标签，实际只哈希了前 69 字符。配对与重连都截断，所以表面上能用，但标签没有覆盖完整公钥。缓冲改为 96 字节（`BLE_CLIENT_PUBKEY_B64_SIZE`），新标签哈希完整 base64。旧标签本来就随本次迁移全部失效，不影响兼容。
- `SlotManager::LABEL_LEN` 12 → 32，NVS 表加 `labelver=2`。旧表在 `load()` 时整张丢弃，软件模式同时清空 `swpkeys` 命名空间里无法再寻址的私钥。ATECC 芯片里的旧槽位不做批量擦除，新配对复用槽位时由 `atcab_genkey` 覆盖。
- 软件模式私钥的 NVS 键改为按物理槽位命名（`pk0`…`pk7`）。ESP-IDF 的 NVS 键名上限是 15 字符，32 字符标签本身不能当键；标签仍然完整保存在 `SlotManager` 的表里。
- LRU 容量与淘汰顺序未改。现有代码容量是 8 槽（`SlotManager::CAPACITY=8`，对应 ATECC slot 0–7）；`SecureSession::MAX_PAIRED_DEVICES=5` 是未被引用的常量。验收里写的「5 槽」与当前实现不一致，本批次按「行为不变」处理，没有改容量。

新配对强制 v2：

- PAIRING 状态下收到 `cryptoSuite=1` 的 AUTH 时，固件算完 ECDH、发出 CHALLENGE / KEM_PUB，但把登记写盘推迟到 KEM_CT 解封装成功之后（`SecureSession::commitDeferredPairing`）。v2 失败、超时或连接中断都调用 `abortDeferredPairing`，释放预留槽位并擦除临时 ECDH 私钥，不留下可走 v1 的登记。
- 旧客户端（AUTH 不带 suite 1）与 ATECC 构建保持立即登记，兼容窗口内仍可配对/连接。
- 重连路径在 `authenticateClient` 入口清掉可能残留的 deferred 状态，避免把上一次配对的标签和本次加载的私钥拼在一起。

发射端与探针：

- `ResponsePacket.caps` 新增 `PAIRING_LABEL_SHA256 (1 << 2)`，两种固件构建都置位。旧发射端忽略未知位。
- 网页端记录每个设备的配对标签方案：配对开始时写 `pending`，PONG 成功后按 caps 写 `sha256-128` 或 `legacy`。收到 PEER_UNKNOWN 且本地方案不是 `sha256-128`（旧固件升级前的配对）时进入新的 `ConnectionStatus.legacyPairing (8)`，横幅明确提示重新配对，而不是泛泛的「设备未识别」。
- `tools/ble_probe.py` 新增 `--re-pair`：清除本地身份、设备公钥与 caps 钉扎，走首次配对流程；收到 PEER_UNKNOWN 且固件声明 SHA-256 标签时给出明确提示。
- 固件版本 0.14.0。

验证状态：

- 主机：`tools/test_pairing_label.sh`、`tools/test_slot_manager.sh`（LRU 顺序、槽位复用、v1 表迁移）、`tools/test_handshake_reassembly.sh`、`tools/test_v2_transcript.sh` 通过；`tools/check_crypto_policy.py` 通过（旧哈希白名单已删除）。
- 网页：`npm run typecheck`、`npm test`（58 项）通过。
- 构建：默认软件加密构建、SuperMini 构建与 ATECC 构建编译通过。
- 真机（SuperMini，0.13.0 → 0.14.0，4 MB，软件加密，2026-12-05）：
  - 迁移：启动日志出现 `Dropping 160-byte pre-v2 pairing table`、`swpkeys` 擦除与 `Peer registrations were reset...`；caps 从 `0x103` 变为 `0x107`（新增 `PAIRING_LABEL_SHA256`）。
  - 旧配对：0.13.0 配对的探针身份收到 `PEER_UNKNOWN`，探针打印 `fw=0.14.0` 与 SHA-256 标签迁移提示。
  - 重新配对：`--re-pair` 后 v2 VERIFY/PONG 通过（caps `0x107`，握手增量约 106–157 ms）。
  - 重启持久化：重启后 `labelver=2` 正常加载，迁移日志不再出现；探针 v2 重连 PASS（118.7 ms），说明 deferred commit 已写入存储，且 `pk<slot>` 私钥可读。
  - v1 兼容：同一身份 `--v1` 重连 VERIFY/PONG PASS（固件仍接受旧客户端）。
  - 中断 v2：新身份请求 v2，收到 CHALLENGE 后在 KEM_CT 前断开；同身份 v1 重连得到 `PEER_UNKNOWN`，证明没有留下 v1 可用登记；原有探针配对不受影响，随后 v2 重连仍 PASS。
- 未完成：网页端通过 Web Bluetooth 的真机端到端（浏览器原生设备选择器无法自动操作）；v1 **新配对**（只验证了 v1 重连）；多设备 LRU 淘汰的真机覆盖。

### 批次 5 实施记录（2026-12-05）

范围：`cryptoSuite=2`（pqc-mlkem1024-mldsa65），固件 0.15.0。该套件不含 ECDH，两种加密构建都支持。

协议：

- 身份是 ML-DSA-65（FIPS 204）。选 65 而不是 87：公钥 1952 B、签名 3309 B，已经足够覆盖 BLE 一次握手的预算。87 的公钥 2592 B、签名 4627 B，在 32 片上限下会把最小 MTU 推得更高，收益不明显。将来需要 CNSA 2.0 级别时按算法 ID 升 87，不改传输层。身份包 = 12 B 头（`TPQ1`、版本、算法 ID、公钥长度）+ 1952 B 公钥。配对标签 = `SHA-256(身份包)` 截断 128 位，沿用 32 字符十六进制格式，因此和批次 3 的 ECDH 标签共用 `SlotManager`，不需要再迁移表。
- 带外信道改成承诺制：板子经 HID 输出 `base64(SHA-256(身份包))` 的 44 字符；身份包本体走 13 个 160 B 只读 GATT 特征值（`19b10003`–`19b1000f`），发射端拼接后自己算哈希比对。选 160 B 而不是 512 B，是为了让 MTU 185/256 的主机一次读响应取完一片，不依赖 Read Blob。它与网页端 suite-2 握手分片大小无关（后者按 MTU 计算，拿不到 MTU 时用 104 B）。
- 握手（全部明文 `HandshakePacket`，由 salt 和签名保护）：AUTH（32 字符标签）→ CHALLENGE(salt0) → CLIENT_IDENTITY（type 3）→ KEM_PUB（type 1，ML-KEM-1024，1568 B）+ BOARD_SIG（type 4）→ KEM_CT（type 2）+ CLIENT_SIG（type 5）→ VERIFY/PONG（suite 2）。BOARD_SIG 绑定 salt、双方身份包和 KEM_PUB；CLIENT_SIG 再绑定 KEM_CT。替换任一环节都会让签名验证失败。
- `K_sess = HKDF-SHA256(salt0 || transcript_hash, ikm = ss_kem, info = "toothpaste-v3 aead")`。transcript 布局和签名载荷见 [PROTOCOL.md](PROTOCOL.md)「Suite 2」。
- 固件在 CLIENT_SIG 验证通过后才把发射端标签写入配对槽；失败、超时、断连都不留登记。新配对不再生成 ECDH 密钥，配对模式只打印承诺值。
- suite 2 的端到端下限是 ATT MTU 200：ML-DSA-65 签名 3309 B 在 32 片上限下需要每片 ≥104 B，固件按 `mtu - 96` 分片。网页端按协商 MTU 取 `min(420, mtu-96)`（浏览器拿不到 MTU 时用 104 B），探针同样按协商 MTU 取 `min(420, mtu-96)`。MTU 185 的链路会停在握手，继续使用旧套件。
- 旧登记仍可按 v1/v2 重连；`--v1` 探针路径保留。旧发射端无法再做 v1/v2 新配对，这是「退役 ECDH」的兼容边界。

实现：

- `firmware/components/pqc` 增加 PQClean ML-KEM-1024 与 ML-DSA-65（同一提交 `0586a82`）。ML-KEM-768/1024 的 `KYBER_*` 宏冲突，分到独立翻译单元 `pqc.cpp` / `pqc_kem1024.cpp` / `pqc_mldsa65.cpp`。
- 板子身份私钥（4032 B）与公钥存 NVS `pqcident`。ML-DSA 的实际栈需求（主机 `-fstack-usage`：keypair 59.7 KiB、sign 78.3 KiB、verify 56.4 KiB）远超最初的 48 KiB 估算，因此新增 `PqcWorker`：96 KiB 栈从 PSRAM 分配，只做 ML-DSA 纯计算。PSRAM 栈不能执行 NVS/flash 操作（`esp_task_stack_is_sane_cache_disabled()` 断言），所以身份 NVS 读写留在 24 KiB 内部栈任务上，PacketWorker 保持 32 KiB 内部栈并负责 NVS、FatFS/MSC。
- `ble_v3.{h,cpp}`：suite 2 状态机。`v3_transcript.{h,cpp}` 与 `identity_package.{h,cpp}` 是纯编码模块，主机测试直接编译。
- `SecureSession` 增加 `isLabelEnrolled` / `enrollPeerLabel`，不触碰 ECDH 材料。
- 网页新增 `web/src/services/packetService/v3.ts`；`ECDHContext` 保存 ML-DSA seed 与钉扎的板子身份包；`BLEContext` 负责读身份分片、承诺值比对、明文握手与降级拒绝。配对弹窗先尝试 suite 2，读不到身份分片才回退旧 P-256 流程。
- 身份写入分两阶段。`createPendingPqcIdentity()` 只写 `PqcIdentitySeedPending` / `BoardIdentityPending`，握手加载时优先用 pending。只有 suite-2 PONG 通过后，`commitPendingPqcIdentity()` 才把 pending 提升为已提交的 `PqcIdentitySeed` / `BoardIdentity` 并删掉 pending。板子回 `PEER_UNKNOWN`（不在配对模式）时删掉 pending，保留旧的已提交身份，重连仍能用原登记。`clearPqcIdentity()` 两套都删。
- 探针新增 `identity_v3.json` / `board_identity.bin`，默认检测身份分片并走 suite 2；`--v1` / `--v2` 强制旧路径，`--re-pair` 清除全部身份。

验证：

- `tools/test_v3_transcript.sh`：identity package 编解码 + 三个签名/transcript 编码向量，与 Python/TypeScript 独立生成的 SHA-256 一致。
- `tools/test_pq_interop.sh`：C ↔ noble、C ↔ Python 的 ML-KEM-1024 确定性 keygen/encaps 逐字节一致；ML-DSA-65 keygen 一致，签名双向互验，篡改消息双方都拒绝。
- `tools/test_mlkem1024_kat.sh`：PQClean NIST KAT 哈希 `f580d851...` 与 `META.yml` 一致。
- 网页 `v3.test.ts` 覆盖身份包解析、transcript 向量、KEM 会话密钥，以及活跃量子攻击模型下的替换测试：替换 KEM_PUB / 板子身份 / 客户端身份 / salt / KEM_CT 全部签名验证失败；caps 协商对 suite 2 降级返回 `downgrade`。
- 构建：默认 8 MB、SuperMini 4 MB、ATECC 8 MB 三种配置编译通过。默认构建应用 0xBE280 B（26% 空闲），SuperMini 0xC8050 B，ATECC 0xC1AA0 B（24% 空闲）。
- 真机（SuperMini，0.15.0，4 MB，MTU 517，2026-12-05）：
  - 身份包：13 个 160 B 分片完整读出，共 1964 B；承诺值与探针本地计算一致。
  - suite 2 首次配对：caps `0x0000030f`（fragment/v2/label-sha256/pqc-identity/suite-1/suite-2），KEM_PUB + BOARD_SIG 验证通过，握手约 762 ms，VERIFY 往返 225.6 ms。
  - suite 2 重连：握手约 809 ms，VERIFY 往返 182.9 ms。
  - 未知 suite：suite 3 收到 `UNSUPPORTED_SUITE`。
  - 数据路径：suite 2 会话中发送音量+，系统音量 19656 → 22932。
  - 旧 v1 重连：板上没有该探针的旧登记，返回 `PEER_UNKNOWN`；这是迁移边界，不是 0.15.0 回归。
- 未完成：网页端通过 Web Bluetooth 的真机端到端（浏览器原生选择器无法自动操作）；三端同板互通（C 固件 ↔ 网页 ↔ 探针）只完成了固件 ↔ 探针；PacketWorker/PqcWorker 峰值栈高水位未打印。

### 批次 4 实施记录（2026-12-06）

范围：发布资产签名的完整流程，不含设备侧启动验证。

清单与签名：

- `tools/sign_firmware.py sign` 读发布二进制，生成 `manifest.json`（`version`、`tag`、每个板型的 `board`/`file`/`label`/`flashSize`/`size`/`sha256`）与 `manifest.json.sig`（ML-DSA-65，base64，3309 B）。
- 被签字节是清单的规范化形式：键排序、无空白、字段限可打印 ASCII。`tools/sign_firmware.py` 与 `web/src/services/firmware/manifest.ts` 各实现一份，`tools/test_firmware_manifest.sh` 逐字节比对两侧输出。签名前先自检一次，签完再验一次，两次都用内置公钥。非 ASCII 字符串与未知字段两侧都直接拒绝：前者会因 `ensure_ascii` 与 `JSON.stringify` 的转义规则不同而算出不同字节，后者会在丢弃字段后改变规范化结果。
- `tools/sign_firmware.py verify` 检查签名、文件列表、长度与 SHA-256；公钥默认取仓库内 pinned 文件（漏参数不会变成「跳过签名验证」），`--expected-fingerprint` 可再锁定指纹。同一命令可用于发布产物和用户手里的下载目录。

密钥：

- `tools/firmware_signing_key.py init` 生成 ML-DSA-65 密钥对。私钥文件只存 32 字节 seed（ML-DSA 的密钥生成对该 seed 是确定性的，备份 seed 即备份签名身份），权限 600，不入库。公钥连同其 SHA-256 指纹写进 `web/src/services/firmware/firmwarePublicKey.json`，随应用发布。
- 发布用私钥放在仓库外（本机为 `~/.config/toothbridge/firmware-signing.json`），CI 从 `FIRMWARE_SIGNING_KEY` secret 读取。当前公钥指纹见该 JSON 的 `sha256`，发布说明里也会打印。

刷机侧：

- `web/scripts/fetch-firmware.mjs` 在构建期取最新的 `fw-v*` Release，先验 `manifest.json` 的签名，再逐个下载二进制并比对 SHA-256。签名或哈希不通过就整轮失败，**不**回退到旧清单：回退会让被篡改的发布源更容易绕过检查。离线开发用 `FIRMWARE_SOURCE_DIR=<dir>` 读本地目录，走同一套校验；校验用内置公钥，所以本地目录里的清单也得由对应私钥签，没有发布私钥的贡献者要换成自己的密钥对（[WEBAPP.md](WEBAPP.md)「用自己的密钥离线联调」）。
- `UpdateOverlay` 在加载时再验一次签名（`/firmware/manifest.json` 里带 `signature` 字段），刷写前对下载到的字节再验一次哈希。签名验证不通过时板型列表为空，无法选中任何镜像。
- `UpdateOverlay` 另有一个「本地固件文件」来源，给自建固件用。它和 Release 镜像只能选一个，不共享状态，写入后清空选择，所以不会留下「关了校验忘了开」的状态。本地文件没有签名可验，只做结构检查（`src/services/firmware/image.ts`：镜像头、分区表魔数、头部声明的 flash 容量、文件大小），Release 镜像的验证强度不变。
- 刷写前读一次 flash 容量，与所选镜像声明的 `flashSize` 比对（`matchesDetectedFlashSize()`：esptool-js 的 `getFlashSize()` 返回的是 KB，清单里存的是 `"4MB"` 这类字符串），不一致就断开并拒绝写入；读不到容量时在 UI 上明示「未校验板型」，不当作匹配。合并镜像带 `--flash_size`，选错板型不会报错，只会写坏分区表。
- 清单与二进制在 PWA 里不预缓存（`workbox.globIgnores: ['firmware/**']`），避免应用更新后拿到旧签名清单。

发布工作流：

- `.github/workflows/firmware-release.yml` 拆成 build、sign、release 三个 job。build 产出各变体的合并镜像。sign 在 tag 构建时用 secret 里的私钥签名，再用内置公钥验一遍，打印指纹。release 在上传前再验一次。
- 固件发布由 `fw-v*` tag 触发，桌面发布由 `app-v*` tag 触发。二者不再共用一个 `v*` 前缀：共用一个前缀时两个工作流会为同一个 tag 同时创建或更新同一个 Release，后写入的那一边会拿到 422 already_exists 失败。`fetch-firmware.mjs` 也不再读 `releases/latest`，改为取最新的 `fw-v*` Release。拆分前发的 `v*` Release 不再被认得，下一次固件发布用 `fw-v*` 打就重新接上。
- 签名工具依赖分两套：持有私钥的 sign job 读 `tools/firmware-signing-lock.txt` 的精确版本（含 `cffi`/`pycparser`，cryptography 导入时需要）；只做验证的环境读 `tools/firmware-signing-requirements.txt` 的下限版本，能继续收到安全修复。
- 变体列表补上 `4MB_MBEDTLS_LED48_MSC`（SuperMini 的 MSC 变体）。此前只发布用单个 defaults 文件的四个变体，SuperMini 只能手工编译。
- `tools/check_firmware_layout.py` 在签名前检查合并镜像：0x0 处是 ESP 镜像头、0x8000 处是分区表（防止把未合并的 app 镜像发出去）、大小不超过所在 flash、MSC 变体的分区表不越界且不重叠。

验证：

- `tools/test_firmware_manifest.sh`：签名与验证往返、清单字段、改长度后拒绝、改二进制后拒绝、缺文件后拒绝、未知字段与非 ASCII 值被拒（先改后签，排除签名失效这个混淆变量）、Python 签名器与 TypeScript 验证器的规范化字节逐字节一致。
- `web/src/services/firmware/manifest.test.ts`（28 项）：规范化编码、换密钥/改长度/截断签名与公钥长度被拒、指纹不匹配时拒绝、非 ASCII 与未知字段被拒、解析边界（越界路径、错误前缀、非法哈希、重复文件、空清单）、flash 容量换算与 KB 比对、二进制长度与哈希。
- `web`：`npm run typecheck`、`npm test`（100 项）、`npx vite build` 通过。
- 真机（SuperMini，0.15.0，4 MB）：用已签名清单里的合并镜像写入，写入后 `sha256sum` 与清单一致；板子重新枚举为 `cafe:0001`，MSC 卷 `TOOTHBRIDGE` 2.4 MB 挂载（0.1.x 之前格式化过的卷仍叫 `TOOTHPASTE`，卷标只在首次格式化时写入）。`FIRMWARE_SOURCE_DIR` 路径下把二进制改动 1 字节、把签名改动 1 字节，构建期脚本分别以退出码 1 结束且不写盘。
- 未完成：带 tag 的真实 CI 发布（需要先配置 `FIRMWARE_SIGNING_KEY`）；网页端通过 Web Bluetooth 的端到端仍受浏览器选择器限制，本次只验证到清单与镜像层面的校验。

边界：签名只覆盖下载路径。ESP32-S3 的 ROM 只验 RSA-3072，设备被物理写入恶意 flash 后仍能启动。发布说明与 UI 都写明这一点。

## 验收标准

批次 2/3 的指标（上表沿用）之外，批次 5 追加：

| 指标 | 目标 | 现状 |
|---|---|---|
| 无 ECC 互操作 | suite 2 握手不出现 P-256 运算 | 协议与实现路径无 ECDH；主机、网页、探针三端互通测试通过 |
| 身份替换 | 替换 KEM_PUB / 板子身份 / 客户端身份 / salt / KEM_CT 均失败 | `v3.test.ts` 自动化覆盖 |
| 身份包带外绑定 | 用户输入承诺值与 GATT 身份包哈希一致才配对 | 网页与探针实现；探针真机配对通过 |
| 新配对强制 suite 2 | 0.15.0 不再生成 ECDH 配对密钥 | 固件配对模式只输出承诺值 |
| ML-KEM-1024 正确性 | NIST KAT 与 PQClean META 一致 | `tools/test_mlkem1024_kat.sh` 通过 |
| ML-DSA-65 互通 | C/TS/Python 双向签名验证 | `tools/test_pq_interop.sh` 通过 |
| 固件体积 | 应用分区留足 20% | 默认 0xBE280（26% 空闲）、SuperMini 0xC8050、ATECC 0xC1AA0（24% 空闲） |
| 真机耗时 | ML-KEM-1024 解封装 + ML-DSA 签名验证在 500 ms 预算内 | 握手 762–809 ms（含双方 ML-DSA 签名与验证、分片），VERIFY 183–226 ms；端到端可用 |

批次 4 的指标：

| 指标 | 目标 | 现状 |
|---|---|---|
| 签名覆盖 | 每个发布二进制都有 SHA-256 进签名清单 | 清单含 `size` + `sha256`，签名覆盖整份清单 |
| 签名验证一致性 | 签名器与浏览器对同一清单得出同一结论 | `tools/test_firmware_manifest.sh` 比对规范化字节，逐字节一致 |
| 篡改拒绝 | 改清单、改二进制、缺文件、换密钥、截断签名都失败 | 自动化测试覆盖，构建期脚本退出码 1 且不写盘 |
| 未签名发布 | 拒绝而不是降级 | 构建期找不到 `manifest.json`/`manifest.json.sig` 资产即失败 |
| 刷写前二次校验 | 下载到的字节与清单一致才写 | `UpdateOverlay` 写前比对长度与 SHA-256 |
| 自建固件不降低门槛 | 本地文件入口不得削弱 Release 镜像的验证 | 两个来源只能选一个，写入后清空；本地文件只做结构检查，Release 镜像的签名验证不变 |
| 板型误匹配 | 磁盘容量与镜像声明的 flash 不符时阻止刷写 | 刷写前读 flash 容量，不一致即拒绝写入；读不到容量时 UI 明示未校验 |
| 边界声明 | 不把发布签名说成启动保护 | 发布说明、UI、本文档三处都写明 ROM 只验 RSA-3072 |

批次 2 的指标（沿用）：

| 指标 | 目标 | 说明 |
|---|---|---|
| 握手新增流量 | ≤ 4 KB 每连接 | ML-KEM-768 两半加封装开销 |
| 连接建立耗时增量 | ≤ 500 ms | MTU 517、2M PHY 下测 |
| 解封装耗时 | 先测后定，目标 ≤ 20 ms | 在目标板实测，不引用别家数据 |
| 固件 RAM 增量 | ≤ 32 KB | 含任务栈高水位 |
| 固件 flash 增量 | ≤ 40 KB | ML-KEM-768 加分片与协商逻辑 |
| 旧客户端兼容 | 无 v2 能力仍可连接 | 强制模式作为可配置项 |
| 前向保密 | 泄露静态私钥后，录制流量不可解 | 作为自动化测试用例，不是人工验证 |
| 降级防护 | 声明支持 v2 后收到 v1 应答即中断 | 防止中间人剥掉 PQC 能力 |

算法实现的正确性用 NIST ACVP 测试向量验证。三端（固件、TypeScript、Python）对同一组向量必须得到一致结果，这同时验证了跨实现互通。

## 风险与对策

| 风险 | 影响 | 对策 |
|---|---|---|
| 引入的 ML-KEM C 实现有内存安全或侧信道问题 | 密钥泄露、崩溃 | 用参考实现。常数时间检查。组件隔离。KAT 加 fuzz。后续换官方实现 |
| ML-DSA 栈需求被低估 | 启动时身份初始化失败、身份分片为空、或栈溢出重启 | 实测 keygen 59.7 KiB / sign 78.3 KiB / verify 56.4 KiB；PqcWorker 96 KiB PSRAM 栈只做纯计算，NVS/flash 留在内部栈任务 |
| JavaScript 实现没有 FIPS 验证 | 合规场景不可用 | 消费级接受，文档标注。有合规需求时改用经过验证的 WASM 实现 |
| 活跃量子攻击者仍可中间人 | 批次 2 不能宣称「量子安全」 | 批次 2 明确边界；批次 5 的 suite 2 用 ML-DSA-65 身份阻止替换，但配对仍需用户核对承诺值 |
| 握手分片引入 DoS 面 | 内存耗尽 | 单连接状态、总字节上限、分片数上限、超时释放 |
| 协议破坏导致旧设备变砖 | 用户设备不可用 | 双栈保留一个版本周期。`caps` 位域协商。不满足时回退并提示 |
| 公告细节未知，选型反复 | 返工 | 只跟 NIST 已发布标准。传闻不改变路线 |
| ATECC 模式无法在芯片内执行 PQC 算法 | 硬件模式安全性依赖 KEK 包装的边界 | ATECC 发布变体默认启用身份包装（KEK 存锁定数据槽并用 AES-256-GCM 包装身份私钥），防 flash 提取，不防板上代码或 I2C 访问 |
| 启动链仍无签名 | 拿到设备的人改写 flash 后仍能启动 | 批次 4 只覆盖发布资产。设备侧强制需要 SBv2 加 LMS 验证签名（可选锁定变体），PQ 启动根需新硬件。触发条件：开始做 OTA、或需要物理攻击防护 |

## 非目标

- 不更换 AES-256-GCM。Grover 之后仍有 128 位强度，CNSA 2.0 本身也指定 AES-256。
- 不把 SHA-256 当成量子风险点。是否升到 SHA-384 取决于是否有合规需求，不影响本次迁移。
- 不用 SLH-DSA 做在线握手或常规签名。签名从 7856 字节起步，验证慢，只可能用于离线固件签名备份。
- 不自研算法，不自研组合器。组合方式对齐 hybrid TLS 的既有做法。
- 不把 BLE 链路层当安全边界。`SM_LVL=0` 保持不变，安全仍在应用层。
- 不声称 CNSA 2.0 合规。纯 PQC 身份路径（suite 2）已实现，但旧套件的兼容窗口尚未关闭。
- 不在本代硬件上做抗量子的启动链。批次 4 签的是发布资产，默认发布固件不启用安全启动与 flash encryption。仓库另有 16 MB 软件 SD 的部署用 flashenc 变体；它不加密 NVS（`CONFIG_NVS_ENCRYPTION=n`），不能替代身份包装。
- 不为旧配对保留无限期的弱模式。给一个版本周期的弃用窗口，之后强制重配。

## 与 CNSA 2.0 的差距

| 要求 | 现状 | 差距 | 计划 |
|---|---|---|---|
| ML-KEM-1024 密钥建立 | suite 2 已实现（0.15.0） | 旧登记仍可用 hybrid-768 / ECDH | 兼容窗口结束后只保留 suite 2 |
| ML-DSA-87 签名 | 身份与发布清单都用 ML-DSA-65 | 强度为 3 类，不是 5 类 | 需要对齐 CNSA 2.0 时升 87，签名算法 ID 走身份包字段、清单走 `algorithm` 字段 |
| AES-256 | 已有 | 无 | 保留 |
| 固件签名用 LMS 或 XMSS | 发布清单用 ML-DSA-65，启动链无签名 | 缺设备侧签名验证 | 需要设备侧强制时优先 LMS/HSS 软件验证签名；FN-DSA-512 不在 CNSA 2.0 套件内，不作为候选 |
| 2033 年前退出经典公钥 | suite 2 已无 ECC；旧套件仅兼容 | 兼容窗口未关闭 | 停止接受 v1/v2 重连后完成 |

默认 suite 的选择依据：768 是 NIST 3 类强度，对本项目的数据敏感度足够。1024 的公钥和密文各 1568 字节，握手流量增加约 40%，在 BLE 上的收益不明显。需要对齐 CNSA 2.0 时用 suite 切换，不改协议。批次 5 已把默认身份路径切到 suite 2（ML-KEM-1024 + ML-DSA-65）；768 只保留给已配对设备的兼容窗口。

## 术语

| 术语 | 含义 |
|---|---|
| ML-KEM | FIPS 203 规定的密钥封装机制，前身是 Kyber |
| ML-DSA | FIPS 204 规定的数字签名，前身是 Dilithium |
| SLH-DSA | FIPS 205 规定的基于哈希的签名，前身是 SPHINCS+ |
| FN-DSA | FIPS 206 草案规定的签名，前身是 Falcon；草案尚未定稿 |
| LMS / HSS | NIST SP 800-208 规定的有状态哈希签名，适合固件签名 |
| KEM | 密钥封装机制。一方用公钥封装出共享秘密和密文，另一方用私钥解出同一秘密 |
| 封装 / 解封装 | KEM 的两个动作，对应 encapsulate 与 decapsulate |
| 混合密钥交换 | 同时用经典算法和 PQC 算法，两个共享秘密一起派生会话密钥 |
| 前向保密 | 长期密钥泄露后，过去的会话仍然解不开 |
| 先收集后解密 | 现在录制密文，等算法可破再解密 |
| 密码学敏捷性 | 换算法时不用改协议、不用换硬件 |
| transcript hash | 握手过程中所有消息的哈希，用来绑定双方看到的握手内容 |
