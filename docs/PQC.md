# 后量子密码

本文说明 ToothBridge 的密码学设计、后量子迁移结果与固件真实性边界。算法选择参照 NIST FIPS 203/204/205 与 NSA CNSA 2.0，但不声称 CNSA 2.0 合规：本项目不是国家安全系统（NSS），CNSA 2.0 只作为目标形态和时间节奏的参照。

## 当前状态

- 唯一暴露在量子风险下的长期密钥是静态 ECDH。AES-256-GCM 与 SHA-256 不需要更换，AES-256 正是 CNSA 2.0 指定的对称算法。
- 新配对走 suite 2（纯后量子套件）：ML-KEM-1024 密钥建立加 ML-DSA-65 身份签名，握手不含 ECDH。固件 0.15.0 起两种加密构建都支持。
- 升级前已配对的设备仍可按旧套件重连：suite 1（v2）是 ML-KEM-768 加 P-256 混合密钥交换，v1 是 P-256。兼容窗口关闭后只保留 suite 2。
- 发布清单用 ML-DSA-65 签名，网页端和命令行工具用内置公钥验证，验证不通过就拒绝刷写。它防的是下载资产被替换，不保护启动过程。
- ESP32-S3 的 ROM 只认 RSA-3072，本代芯片做不出抗量子的启动根。默认发布固件不启用安全启动与 flash encryption。
- 自己编译的固件用 `idf.py flash` 或 esptool 直接写，不经过发布签名验证。

## 威胁模型

| 角色 | 能力 | 目标 |
|---|---|---|
| 蓝牙范围内的被动监听者 | 可录制全部空口流量，可长期保存 | 录下的键盘内容、文件名、文件内容 |
| 蓝牙范围内的主动攻击者 | 可注入、可替换握手消息 | 向已配对主机注入按键 |
| 拿到设备或主机的人 | 可读 flash、可读 IndexedDB 或钥匙串 | 长期密钥，以及用它解开历史流量 |
| 恶意发布源 | 可替换固件下载资产 | 让用户刷入带后门的固件 |

「先收集、后解密」对应第一类角色。这是本次迁移要消除的主要风险。

## 密码学资产

| 资产 | 代码位置 | 算法 | 量子风险 | 现状 |
|---|---|---|---|---|
| 新配对身份与密钥建立 | `ble/ble_v3.cpp`、`ble/v3_transcript.cpp`、`ble/identity_package.cpp`、`ble/pqc_identity.cpp` | ML-DSA-65 签名，ML-KEM-1024 | 按 NIST 3 类设计，抗 Shor | suite 2，新配对默认（0.15.0 起） |
| 旧配对身份与密钥建立 | `ble/ble_v2.cpp`、`SecureSession/SecureSession.cpp` | suite 1 为 ML-KEM-768 + ECDH P-256，v1 为 ECDH P-256 | 静态 ECDH 可被 Shor 解出私钥 | 只服务升级前已配对设备，兼容窗口结束后移除 |
| 会话密钥派生 | `SecureSession.cpp`、`ble_v2.cpp`、`ble_v3.cpp` | HKDF-SHA256，32 字节随机盐 | 无实质风险 | 保留，扩充组合器输入 |
| 数据加密 | `SecureSession.cpp` | AES-256-GCM，每包随机 IV | Grover 后仍有 128 位强度 | 保留 |
| 配对身份标签 | `SecureSession/pairing_label.{h,cpp}` | SHA-256 截断 128 位 | 无实质风险 | 已从 MD5 48 位迁移，旧标签失效 |
| 文件完整性 | `ble/ble_taskexec.cpp` | SHA-256 | 无实质风险 | 保留 |
| 固件分发 | `tools/sign_firmware.py`、`web/src/services/firmware/manifest.ts` | ML-DSA-65 签名清单，SHA-256 覆盖二进制 | 抗量子 | 已实施，只覆盖下载路径 |
| BLE 链路加密 | `sdkconfig` 中 `CONFIG_BT_NIMBLE_SM_LVL=0` | 未启用 LE Secure Connections 强制 | 不作为安全边界 | 明确继续不依赖 |

### 静态 ECDH 没有前向保密

迁移前，双方每次连接都用同一对静态公钥算出同一个共享秘密，会话密钥等于 HKDF(公开 salt, 共享秘密)。salt 通过 CHALLENGE 明文下发，所以拿到静态私钥或共享秘密的人能解开任何一次录制的会话。换成量子攻击也是同一条路径：录下流量，等 ECDH 可破，全部解开。这是本次迁移的主因。

发射端本地对共享秘密的保护不足，进一步放大了这个问题。桌面端优先存 OS 钥匙串，没有 secret-service 时回退到加密 IndexedDB。网页端把秘密加密后存 IndexedDB，口令模式用 Argon2id 派生密钥，passwordless 模式用硬编码密钥（`web/src/services/localSecurity/EncryptedStorage.ts` 的 `insecure-key`），等于不设防。

suite 2 的新配对不再生成静态 ECDH 密钥。旧配对在兼容窗口内仍可用 v2 的临时 ML-KEM-768 获得前向保密，或按 v1 重连。

### 配对身份标签

迁移前 `hashKey()` 用 MD5 取前 12 个十六进制字符，标签直接决定板子用槽位里哪把私钥做 ECDH。要利用它，攻击者还需要板子侧的静态公钥，而这把公钥不在空口传输，所以不是现成的远程漏洞。但身份绑定的强度不该由 48 位决定。

现在标签是 `SHA-256(base64(对端未压缩公钥))` 的前 16 字节，输出 32 个小写十六进制字符。截断与格式化抽成纯函数 `firmware/components/SecureSession/pairing_label.{h,cpp}`，主机测试 `tools/test_pairing_label.sh`（ASan + UBSan）覆盖 128 位截断、长度和大小写。

迁移同时修掉一个旧缺陷：AUTH 公钥的 base64 有 88 字符，旧代码把它复制到 70 字节缓冲再算标签，实际只哈希了前 69 字符。配对与重连都截断，所以表面上能用，但标签没有覆盖完整公钥。缓冲改为 96 字节（`BLE_CLIENT_PUBKEY_B64_SIZE`），新标签哈希完整 base64。旧标签本来就随本次迁移全部失效，不影响兼容。

`SlotManager::LABEL_LEN` 从 12 改为 32，NVS 表加 `labelver=2`。旧表在 `load()` 时整张丢弃，软件模式同时清空 `swpkeys` 命名空间里无法再寻址的私钥。ATECC 芯片里的旧槽位不做批量擦除，旧登记在兼容窗口内仍可重连。软件模式私钥的 NVS 键改为按物理槽位命名（`pk0`…`pk7`）。ESP-IDF 的 NVS 键名上限是 15 字符，32 字符标签本身不能当键，标签仍完整保存在 `SlotManager` 的表里。LRU（最近最少使用）的容量与淘汰顺序未改：容量是 8 槽（`SlotManager::CAPACITY=8`，对应 ATECC slot 0–7），`SecureSession::MAX_PAIRED_DEVICES=5` 是未被引用的常量。

### 固件没有签名

迁移前 `fetch-firmware.mjs` 只比对文件长度，网页端用 esptool-js 直接写 flash。`CONFIG_SECURE_BOOT` 没有启用，也没有 OTA 分区。发布资产或下载链路被替换，用户就会刷入任意固件。发布资产签名现已实施，见「固件真实性」。设备侧启动验证仍未实施，受硬件约束。

### 硬件与平台约束

| 约束 | 事实 | 对方案的影响 |
|---|---|---|
| 芯片 | ESP32-S3，8 MB flash，八线 PSRAM | RAM 和 flash 足够跑 ML-KEM-768/1024 与 ML-DSA-65 |
| ROM 安全启动 | ESP32-S3 只验 RSA-3072（IDF 5.5.4 的 S3 无 ECDSA SBv2 方案） | 这代芯片做不出抗量子的启动根 |
| 默认构建 | `CONFIG_TOOTHPASTE_SOFTWARE_CRYPTO=y` | 私钥已存在 NVS，PQC 继续走软件 |
| ATECC608B（可选构建） | 只支持 ECC P-256、AES-128-GCM、SHA-256 | 无法承载 ML-KEM/ML-DSA。ATECC 发布变体默认启用身份包装（`TOOTHPASTE_ATECC_IDENTITY_WRAP=y`）：KEK 存芯片数据槽，AES-256-GCM 包装 NVS 中的 ML-DSA 私钥。芯片须按模板配置并锁定配置区、数据区和 KEK 槽。配置区未锁时 ATECC 固件在 RNG 自检处拒绝启动，配置区已锁但数据区未锁或 KEK 槽不可用时拒绝该 KEK。已有 v1 明文身份保留原身份并输出 `WARN`，新身份生成和 `ver=2` 加载失败。所有 ATECC 构建的应用层密钥、盐、nonce、IV 和存储卷参数随机数来自芯片 RNG。ATECC 继续承载旧 ECDH 槽位 |
| ATT MTU | 固件请求 517，单包载荷 514 字节 | ML-KEM 公钥 1184/1568 字节、ML-DSA 签名 3309 字节，必须分片 |
| 现有包上限 | `encryptedData` 460 字节，响应 `challengeData` 150 字节 | 握手消息需要新包类型和分片，不能复用数据包 |

ATECC 这一条要写明：采用硬件模式并不等于 PQC 私钥受芯片内算法保护。suite 2 的临时 ML-KEM-1024 私钥会落在 RAM 里（用完擦除）。长期 ML-DSA-65 身份私钥用芯片数据槽 KEK 包装后存 NVS，防的是只拿到 flash 的人，不防能在这块板上运行代码或操作 I2C 的人。配置区未锁时 ATECC 固件拒绝启动。配置区已锁但数据区未锁或 KEK 槽不可用时拒绝该 KEK：已有 v1 明文身份保留原身份并输出 `WARN`，新身份生成和 `ver=2` 加载失败。所有 ATECC 构建的应用层随机数来自芯片 RNG，自检失败时拒绝启动，不回落到 ESP32 RNG。

## 密钥建立与握手

### Suite 2

Suite 2 是 `cryptoSuite=2`（`pqc-mlkem1024-mldsa65`），固件 0.15.0 起两种加密构建都支持。该套件不含 ECDH。

身份是 ML-DSA-65（FIPS 204）。选 65 而不是 87：公钥 1952 B、签名 3309 B，已经足够覆盖 BLE 一次握手的预算。87 的公钥 2592 B、签名 4627 B，在 32 片上限下会把最小 MTU 推得更高，收益不明显。将来需要 CNSA 2.0 级别时按算法 ID 升 87，不改传输层。身份包 = 12 B 头（`TPQ1`、版本、算法 ID、公钥长度）+ 1952 B 公钥。配对标签 = `SHA-256(身份包)` 截断 128 位，沿用 32 字符十六进制格式，因此和 ECDH 标签共用 `SlotManager`，不需要再迁移表。

带外信道是承诺制：板子经 HID 输出 `base64(SHA-256(身份包))` 的 44 字符。身份包本体走 13 个 160 B 只读 GATT 特征值（`19b10003`–`19b1000f`）。发射端拼接后自己算哈希比对。选 160 B 而不是 512 B，是为了让 MTU 185/256 的主机一次读响应取完一片，不依赖 Read Blob。它与网页端 suite-2 握手分片大小无关：后者按 MTU 计算，拿不到 MTU 时用 104 B。Caps Lock 导致的大小写翻转仍做反转重试。

握手全部使用明文 `HandshakePacket`，由 salt 和签名保护：

```
发射端                                                  板子
  |--- AUTH（32 字符标签，cryptoSuite=2）------------->|
  |<-- CHALLENGE(salt0, caps) --------------------------|
  |--- CLIENT_IDENTITY（type 3）---------------------->|
  |<-- KEM_PUB（type 1，ML-KEM-1024，1568 B）----------|
  |<-- BOARD_SIG（type 4）----------------------------|
  |--- KEM_CT（type 2）-------------------------------|
  |--- CLIENT_SIG（type 5）--------------------------->|
  |--- VERIFY(nonce, transcript_hash) ----------------->|
  |<-- PONG(nonce) ------------------------------------|
```

BOARD_SIG 绑定 salt、双方身份包和 KEM_PUB。CLIENT_SIG 再绑定 KEM_CT。替换任一环节都会让签名验证失败。`K_sess = HKDF-SHA256(salt0 || transcript_hash, ikm = ss_kem, info = "toothpaste-v3 aead")`。transcript 布局和签名载荷见 [PROTOCOL.md](PROTOCOL.md)「Suite 2」。

固件在 CLIENT_SIG 验证通过后才把发射端标签写入配对槽。失败、超时、断连都不留登记。新配对不再生成 ECDH 密钥，配对模式只打印承诺值。

suite 2 的端到端下限是 ATT MTU 200：ML-DSA-65 签名 3309 B 在 32 片上限下需要每片至少 104 B，固件按 `mtu - 96` 分片。网页端按协商 MTU 取 `min(420, mtu-96)`，浏览器拿不到 MTU 时用 104 B。探针同样按协商 MTU 取 `min(420, mtu-96)`。MTU 185 的链路会停在握手，继续使用旧套件。

旧登记仍可按 v1/v2 重连，`--v1` 探针路径保留。旧发射端无法再做 v1/v2 新配对，这是退役 ECDH 的兼容边界。

### 旧套件（兼容窗口）

Suite 1（v2）是混合密钥交换，静态 ECDH 负责身份认证，临时 KEM 负责前向保密：

```
ss_static = ECDH(设备静态私钥, 发射端静态公钥)        # 与 v1 相同
ss_kem    = ML-KEM-768 封装/解封装结果                # 每次连接新生成

K_sess = HKDF-SHA256(
           salt = salt0 || transcript_hash,
           ikm  = ss_static || ss_kem,
           info = "toothpaste-v2 aead",
           len  = 32)
```

两个共享秘密缺一不可。派生方式与 hybrid TLS 的 `X25519MLKEM768` 一致，不自行设计组合逻辑。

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

与 v1 相比只多了两步：板子下发临时 KEM 公钥，发射端回封装密文。AUTH 与 CHALLENGE 完全复用。对端是旧固件时，CHALLENGE 里没有 `caps`，发射端按 v1 继续，不发新消息。

KEM_PUB 用 K0 加密，目的是让主动攻击者无法替换它。没有这个绑定，中间人可以插入自己的公钥，让双方各算各的。

v2 只在软件加密构建提供。ATECC 构建不启用 v2：`ss_static` 留在 TempKey，组合器需要它在 RAM，caps 只声明分片传输位。硬件模式仍是 v1，直到评估导出共享秘密或换支持 PQC 的安全芯片。

新配对在 v2 完成前不写入配对槽。PAIRING 状态下收到 `cryptoSuite=1` 的 AUTH 时，固件算完 ECDH、发出 CHALLENGE / KEM_PUB，但把登记写盘推迟到 KEM_CT 解封装成功之后（`SecureSession::commitDeferredPairing`）。v2 失败、超时或连接中断都调用 `abortDeferredPairing`，释放预留槽位并擦除临时 ECDH 私钥，不留下可走 v1 的登记。旧客户端（AUTH 不带 suite 1）与 ATECC 构建保持立即登记，兼容窗口内仍可配对/连接。重连路径在 `authenticateClient` 入口清掉可能残留的 deferred 状态，避免把上一次配对的标签和本次加载的私钥拼在一起。

发射端按 MAC 固化 v2 能力：见过 v2 后再收到 v1 caps 直接拒绝，重新配对清除固化。固件在 KEM_CT 完成前拒绝数据包，完成后只接受 suite 1。transcript 编码抽成纯函数 `v2_transcript.{h,cpp}`，C/TS/Python 共用同一向量（`9bc779...`），`tools/test_v2_transcript.sh` 在主机上校验 C 侧输出。

v1 是原始 P-256 静态 ECDH 流程，只服务升级前已配对的设备。

### 配对带外信道

Suite 2 的配对使用承诺制：

1. 板子生成身份密钥包，放进新增的只读 GATT 特征值。
2. 板子把 `SHA-256(公钥包)` 的 base64（44 字符）经 HID 输出。
3. 发射端读特征值，自己算哈希，与设备输出的值比对。一致才接受。

带外信道的带宽从此与密钥长度无关。用户的动作从「复制粘贴 44 个字符」变成「确认」，少一步出错机会。Caps Lock 导致的大小写翻转在 base64 承诺值上仍会出现，保留现有的反转重试逻辑。

P-256 公钥粘贴流程只存在于 0.15.0 之前的固件配对。发射端按已保存的旧公钥重连旧登记仍走 v1/v2，不需要再次粘贴公钥。0.15.0 起不再接受 v1/v2 新配对。

### 安全边界

混合方案（v2）抗的是「先收集、后解密」，不抗「连接时就在线的量子攻击者」。后者的做法是先破解 ECDH 解出 K0，再替换 KEM_PUB，于是两半都落到攻击者手里。这与 hybrid TLS 的边界相同。要抗活跃量子攻击，必须让身份本身抗量子，也就是 suite 2 的 ML-DSA 身份。

临时 KEM 只保护会话内容，不保护身份。静态私钥泄露后，攻击者仍能冒充该主机向板子注入按键，只是解不开过去的会话。身份的抗量子由 suite 2 提供。

Suite 2 的握手不依赖任何经典公钥：被动录制的流量在 ML-KEM-1024 被破前不可解，身份替换由 ML-DSA-65 签名阻止。它仍不保护「配对时被完全冒充」的场景。发射端只有板子的 HID 承诺值作为带外锚点。如果用户跳过承诺值比对，安全性退化为 TOFU（首次使用即信任）。UI 必须把承诺值比对做成配对流程的必经步骤。

BLE 链路层不作为安全边界。`CONFIG_BT_NIMBLE_SM_LVL=0` 保持不变，安全仍在应用层。

### 密码学敏捷性

三处改动让后续换算法不用再改协议：

- `DataPacket` 增加 `cryptoSuite` 字段。接收方按 suite 选实现，未知 suite 回明确错误，不静默降级。
- `ResponsePacket` 增加 `caps` 位域，随 CHALLENGE 一起下发。发射端据此判断对端是否支持 v2 握手、支持哪些 suite。位域缺失表示 v1，不需要额外的往返，也不必靠固件版本字符串猜能力（`supportsVerify` 那种模式保留，用于旧固件兼容）。
- 握手分片带 `fragIndex` 和 `fragCount`，长度上限独立于数据包，将来 HQC 或 ML-KEM-1024 不用重新设计传输层。

## 协议字段

现有包上限 `encryptedData` 460 字节、响应 `challengeData` 150 字节，装不下 ML-KEM 公钥（768 为 1184 B，1024 为 1568 B）和 ML-DSA 签名（3309 B），所以握手消息使用独立的分片传输层。

| 变更 | 位置 | 体积 | 兼容性 |
|---|---|---|---|
| `PacketID.HANDSHAKE_PACKET = 2` | `shared/toothpacket.proto` | 1 字节 | 旧固件应忽略未知 packetID，按代码路径确认，0.11.x 未做真机实测 |
| `HandshakePacket{type, fragIndex, fragCount, data}` | 同上 | ≤ 430 字节 | 新增 |
| `DataPacket.cryptoSuite` | 同上 | 1–2 字节 | 旧固件忽略未知字段 |
| `ResponsePacket.caps` | 同上 | 2–4 字节 | 随 CHALLENGE 下发，旧发射端忽略未知字段 |
| `ResponsePacket.handshakeData` | 同上 | ≤ 480 字节 | 新增，板子 → 发射端的握手指令分片，含 iv/tag |
| `ResponseType.UNSUPPORTED_SUITE / HANDSHAKE_FRAGMENT` | 同上 | 0 | 新增枚举值，旧发射端忽略未知通知 |
| `ResponseType.HANDSHAKE_MTU_TOO_SMALL (13)` | 同上 | 0 | 新增枚举值。链路装不下握手时提前回报，`handshakeData = mtu u16 + maxFragments u8` |
| 分片字段 `DataPacket.packetNumber/totalPackets` 启用 | 同上 | 0 | 字段已存在，此前固定填 1 |
| `cryptoSuite=2` | `DataPacket.cryptoSuite` | 1–2 字节 | 旧固件回 `UNSUPPORTED_SUITE`，不降级 |
| `caps` 的 `PAIRING_LABEL_SHA256 (1 << 2)`、`PQC_IDENTITY (1 << 3)`、suite 1 位（位 8）、suite 2 位（位 9） | `ResponsePacket.caps` | 0 | 旧发射端忽略未知位 |
| 只读身份分片 13 × 160 B | GATT `19b10003`–`19b1000f` | 1964 B | 旧发射端不读。旧固件没有这些特征 |
| `HandshakePacket.type` 3/4/5 | CLIENT_IDENTITY / BOARD_SIG / CLIENT_SIG | — | 传输层只校验 ≤255，未知类型在消费方丢弃 |
| AUTH 载荷改为 32 字符身份标签 | `AUTH_PACKET.encryptedData` | 32 字节 | 仅 `cryptoSuite=2` 时生效。旧路径不变 |
| 配对身份标签 | `SecureSession::hashKey` | 0 | 换算法后旧登记失效，需重新配对 |

握手分片的重组状态只在单连接内有效，断开即丢。上限为单次握手总字节数 8192 B、单分片 430 B、分片数 32、重组超时 5000 ms。固件、TypeScript、Python 使用同一组上限。

## 固件真实性

| 层 | 做法 | 能防什么 |
|---|---|---|
| 发布资产（已实施） | 发布流程用 ML-DSA-65 签 `manifest.json`，内含每个二进制的 SHA-256 | 资产被替换、CDN 被污染 |
| 刷机前（已实施） | 网页端和 CLI 工具用内置公钥验证签名，失败拒绝刷写 | 用户刷入被替换的固件、下载损坏 |
| 启动（未实施） | 可选启用 secure boot v2（RSA-3072）加 flash encryption | 物理改写 flash 后启动 |
| 启动根的抗量子（硬件限制） | 本代芯片做不到 | 需要下一代硬件或外挂安全芯片 |

表格最后一行的意思是：ML-DSA 只能验到「应用层」。ESP32-S3 的 ROM 不认 ML-DSA 和 LMS，所以启动链的根仍是经典算法。这是硬件约束，不是实现选择，验收时不要把它算成「已支持 PQ 固件签名」。

已实施的签名只保护下载路径。设备被物理写入恶意 flash 后仍能启动，因为 ROM 不验 ML-DSA。发布说明不要写成「固件签名已验证完整性」。

### 发布资产签名

发布流程对 `manifest.json` 签名，二进制经清单里的 SHA-256 被覆盖：一个 3.3 KB 签名保护整轮发布。不单独给每个二进制签名。清单至少包含 tag、板型、文件名、长度、SHA-256。签名算法用 ML-DSA-65，签名密钥与设备身份密钥分开。

- `tools/sign_firmware.py sign` 读发布二进制，生成 `manifest.json`（`version`、`tag`、每个板型的 `board`/`file`/`label`/`flashSize`/`size`/`sha256`）与 `manifest.json.sig`（ML-DSA-65，base64，3309 B）。
- 被签字节是清单的规范化形式：键排序、无空白、字段限可打印 ASCII。`tools/sign_firmware.py` 与 `web/src/services/firmware/manifest.ts` 各实现一份，`tools/test_firmware_manifest.sh` 逐字节比对两侧输出。签名前先自检一次，签完再验一次，两次都用内置公钥。非 ASCII 字符串与未知字段两侧都直接拒绝：前者会因 `ensure_ascii` 与 `JSON.stringify` 的转义规则不同而算出不同字节，后者会在丢弃字段后改变规范化结果。
- `tools/sign_firmware.py verify` 检查签名、文件列表、长度与 SHA-256。公钥默认取仓库内 pinned 文件（漏参数不会变成「跳过签名验证」），`--expected-fingerprint` 可再锁定指纹。同一命令可用于发布产物和用户手里的下载目录。
- `tools/firmware_signing_key.py init` 生成 ML-DSA-65 密钥对。私钥文件只存 32 字节 seed（ML-DSA 的密钥生成对该 seed 是确定性的，备份 seed 即备份签名身份），权限 600，不入库。公钥连同其 SHA-256 指纹写入 `web/src/services/firmware/firmwarePublicKey.json`，随应用发布。发布用私钥放在仓库外（本机为 `~/.config/toothbridge/firmware-signing.json`），CI 从 `FIRMWARE_SIGNING_KEY` secret 读取。公钥指纹写入发布说明。
- `web/scripts/fetch-firmware.mjs` 在构建期取最新的 `fw-v*` Release，先验 `manifest.json` 的签名，再逐个下载二进制并比对 SHA-256。签名或哈希不通过就整轮失败，不回退到旧清单：回退会让被篡改的发布源更容易绕过检查。离线开发用 `FIRMWARE_SOURCE_DIR=<dir>` 读本地目录，走同一套校验。校验用内置公钥，所以本地目录里的清单也得由对应私钥签，没有发布私钥的贡献者要换成自己的密钥对（[WEBAPP.md](WEBAPP.md)「用自己的密钥离线联调」）。
- `UpdateOverlay` 在加载时再验一次签名（`/firmware/manifest.json` 里带 `signature` 字段），刷写前对下载到的字节再验一次哈希。签名验证不通过时板型列表为空，无法选中任何镜像。
- `UpdateOverlay` 另有一个「本地固件文件」来源，给自建固件用。它和 Release 镜像只能选一个，不共享状态，写入后清空选择，所以不会留下「关了校验忘了开」的状态。本地文件没有签名可验，只做结构检查（`web/src/services/firmware/image.ts`：镜像头、分区表魔数、头部声明的 flash 容量、文件大小），Release 镜像的验证强度不变。
- 刷写前读一次 flash 容量，与所选镜像声明的 `flashSize` 比对（`matchesDetectedFlashSize()`：esptool-js 的 `getFlashSize()` 返回的是 KB，清单里存的是 `"4MB"` 这类字符串），不一致就断开并拒绝写入。读不到容量时在 UI 上明示「未校验板型」，不当作匹配。合并镜像带 `--flash_size`，选错板型不会报错，只会写坏分区表。
- 清单与二进制在 PWA 里不预缓存（`workbox.globIgnores: ['firmware/**']`），避免应用更新后拿到旧签名清单。

发布工作流：

- `.github/workflows/firmware-release.yml` 拆成 build、sign、release 三个 job。build 产出各变体的合并镜像。sign 在 tag 构建时用 secret 里的私钥签名，再用内置公钥验一遍，打印指纹。release 在上传前再验一次。
- `tools/check_firmware_layout.py` 在签名前检查合并镜像：0x0 处是 ESP 镜像头、0x8000 处是分区表（防止把未合并的 app 镜像发出去）、大小不超过所在 flash、MSC 变体的分区表不越界且不重叠。
- 固件发布由 `fw-v*` tag 触发，桌面发布由 `app-v*` tag 触发。二者不共用一个 `v*` 前缀：共用一个前缀时两个工作流会为同一个 tag 同时创建或更新同一个 Release，后写入的那一边会拿到 422 already_exists 失败。`fetch-firmware.mjs` 不读 `releases/latest`，改为取最新的 `fw-v*` Release。拆分前发的 `v*` Release 不再被认得，下一次固件发布用 `fw-v*` 打就重新接上。
- 变体列表补上 `4MB_MBEDTLS_LED48_MSC`（SuperMini 的 MSC 变体），此前只发布用单个 defaults 文件的四个变体。
- 签名工具依赖分两套：持有私钥的 sign job 读 `tools/firmware-signing-lock.txt` 的精确版本（含 `cffi`/`pycparser`，cryptography 导入时需要）。只做验证的环境读 `tools/firmware-signing-requirements.txt` 的下限版本，能继续收到安全修复。

网页发布源被篡改时，前端内置公钥也可能被替换。签名 manifest 不是硬件信任根，桌面端和可选的锁定变体才是更强的边界。

### 设备侧启动验证（未实施）

目标是把「发布资产真实性」和「设备侧执行授权」分开：前者已在上文完成，后者只作为可选的生产锁定变体，不改变默认刷机方式。

**信任链与容量预算**

- 当前启动链是 ROM → IDF 二级 bootloader（Secure Boot V2，下称 SBv2，RSA-3072）→ app。ROM 不认 ML-DSA/LMS，PQ 签名验证只能从应用层开始。
- IDF 二级 bootloader 默认分区表偏移 0x8000，空间上限 32 KB。当前 8 MB 构建的 bootloader 为 22,272 B，开 SBv2 后只剩约 6 KB。放不下签名验证代码时，先把分区表挪到 0x11000（上限 64 KB）。仍不够再做第三级 boot manager，不要强行放入。
- 第三级 boot manager 要自己完成镜像加载、MMU/cache 配置和跳转，工作量大。只有需要 A/B 或 ML-DSA-65 时才采用。
- ESP32-S3 的 SBv2 只有 RSA-3072，不要按 ECDSA 设计。

**签名覆盖范围**

- 只签一个明确的字节范围：镜像头、镜像体、受保护元数据（板型、版本、安全计数器）。
- 安全相关字段必须来自签名区。未签名区只允许白名单字段。出现未知的未签名字段直接拒绝，避免解析歧义。
- 板型和变体写入签名元数据，刷写工具在写 flash 前比对，防止把 8 MB 镜像刷进 4 MB 板。

**密钥职责分离**

- bootloader 只持公钥。应用侧 updater 和刷写工具不持私钥。
- 刷写前验一次，启动/handoff 前再验一次，两次使用同一套策略。
- 公钥可以有多个（轮换），按 key ID 选择。私钥只在 CI 的受保护环境或外部 signer 中。发布清单这条路径目前只用单把公钥。

**防回滚**

- 仅在做 OTA 时启用。ESP32-S3 的 eFuse `SECURE_VERSION` 为 16 位。IDF anti-rollback 要求两个 OTA 槽且不能有 factory 分区。SuperMini 在保留 2.4 MB 存储时放不下。
- 计数器只用于安全修复版本，不要每次发布都烧。烧写前再次验证签名，烧写后读回确认。

**算法选择**

| 算法 | 标准状态 | 签名 / 公钥 | 签名验证开销 | 状态性 | 适用位置 |
|---|---|---|---|---|---|
| ML-DSA-65 | FIPS 204 正式 | 3309 B / 1952 B | 本机 `-fstack-usage` 实测 verify 约 56.4 KiB | 无状态 | manifest、第三级 boot manager |
| LMS/HSS | SP 800-208 | 约 1–3 KB / 56–112 B | 验证器小、栈小 | 有状态 | 二级 bootloader |
| FN-DSA-512 | FIPS 206 草案 | 666 B / 897 B | 约 5 KiB 栈 | 无状态 | 不作为生产候选：草案未定稿、依赖浮点、S3 上要另测 |

**实施条件**

1. 发布清单签名已完成。
2. 需要设备侧强制时再做锁定变体。8/16 MB 板可在 IDF 二级 bootloader 里叠加 LMS/HSS 验证签名：app 保留 IDF 的 RSA 签名，bootloader 再用 LMS 验一次。SBv2 锚定 bootloader，容量不够时把分区表挪到 0x11000。需要 ML-DSA-65 时走第三级 boot manager 加 PSRAM 栈，若要 A/B 再接受双槽布局。4 MB SuperMini 不做双槽。
3. 锁定变体单独发布、单独密钥、单独文档，默认构建保持开放，不要让普通用户无意中烧 eFuse。

以上方案不改变一个事实：ESP32-S3 的 ROM 启动根仍是 RSA-3072。PQ 签名只覆盖应用层，验收时不要写成「已支持 PQ 启动链」。

## 实现结构

### 固件

- ML-KEM/ML-DSA 用组件隔离，放进 `components/pqc`，对外只暴露三个 KEM 函数与 ML-DSA 接口：`keypair`、`encaps`、`decaps`。将来 mbedTLS 或 PSA 提供原生实现时整块替换。
- 实现来自 vendored PQClean `clean`，经 `pqcrypto-mlkem 0.1.1` 取得，放在 `firmware/components/pqc`：`mlkem768/`、`mlkem1024/`、`mldsa65/`，上游提交 `0586a82`。ML-KEM-768/1024 的 `KYBER_*` 宏冲突，分到独立翻译单元 `pqc.cpp` / `pqc_kem1024.cpp` / `pqc_mldsa65.cpp`。NIST KAT 哈希与 PQClean `META.yml` 一致（ML-KEM-768 `535253...`，ML-KEM-1024 `f580d851...`），`tools/test_mlkem_kat.sh` 与 `tools/test_mlkem1024_kat.sh` 固化该检查。
- 选参考实现而不是手写。常数时间检查要覆盖解封装路径，KyberSlash 一类问题都出在除法与分支的编译结果上。临时密钥对在连接建立后立即擦除，断开时再擦一次。PSRAM 里不留明文副本。组合器只接受定长输入，长度不符直接失败，不做截断。
- ML-DSA 的实际栈需求远超最初的 48 KiB 估算：主机 `-fstack-usage` 实测 keypair 59.7 KiB、sign 78.3 KiB、verify 56.4 KiB。`PqcWorker` 从 PSRAM 分配 96 KiB 栈，只做 ML-DSA 纯计算。PSRAM 栈不能执行 NVS/flash 操作（`esp_task_stack_is_sane_cache_disabled()` 断言），所以身份 NVS 读写留在 24 KiB 内部栈任务上。PacketWorker 保持 32 KiB 内部栈并负责 NVS、FatFS/MSC。
- `ble_v3.{h,cpp}` 是 suite 2 状态机。`v3_transcript.{h,cpp}` 与 `identity_package.{h,cpp}` 是纯编码模块，主机测试直接编译。`ble_v2.{h,cpp}` 是 suite 1 状态机，`v2_transcript.{h,cpp}` 编码 transcript。`handshake_reassembly.{h,cpp}` 管理单连接重组状态。
- 板子身份私钥（4032 B）与公钥存 NVS `pqcident`。`pqc_identity.{h,cpp}` 管理其加载与生成。ATECC 身份包装由 `identity_wrap.{h,cpp}`、`atecc_kek.{h,cpp}` 实现，行为见 [FIRMWARE.md](FIRMWARE.md)「ATECC 身份包装」。
- `SecureSession` 增加 `isLabelEnrolled` / `enrollPeerLabel`，不触碰 ECDH 材料。`SlotManager` 用 LRU 维护「对端身份 → 密钥槽」映射，迁移后标签为 32 字符。

### 客户端与工具

- 网页新增 `web/src/services/packetService/v3.ts`，`v2.ts` 处理 suite 1，`handshake.ts` 处理分片传输。`ECDHContext` 保存 ML-DSA seed 与钉扎的板子身份包。`BLEContext` 负责读身份分片、承诺值比对、明文握手与降级拒绝。
- 配对弹窗先尝试 suite 2，读不到身份分片才回退旧 P-256 流程。`ECDHContext` 用两阶段身份：`createPendingPqcIdentity()` 只写 `PqcIdentitySeedPending` / `BoardIdentityPending`，握手加载时优先用 pending。只有 suite-2 PONG 通过后，`commitPendingPqcIdentity()` 才把 pending 提升为已提交的 `PqcIdentitySeed` / `BoardIdentity` 并删掉 pending。板子回 `PEER_UNKNOWN`（不在配对模式）时删掉 pending，保留旧的已提交身份，重连仍能用原登记。`clearPqcIdentity()` 两套都删。
- 固件 `ResponsePacket.caps` 的 `PAIRING_LABEL_SHA256` 在两种固件构建都置位。网页端记录每个设备的配对标签方案：配对开始时写 `pending`，PONG 成功后按 caps 写 `sha256-128` 或 `legacy`。收到 `PEER_UNKNOWN` 且本地方案不是 `sha256-128`（旧固件升级前的配对）时进入 `ConnectionStatus.legacyPairing (8)`，横幅明确提示重新配对，而不是泛泛的「设备未识别」。
- `tools/ble_probe.py` 新增 `--re-pair`：清除本地身份、设备公钥与 caps 钉扎，走首次配对流程。探针默认检测身份分片并走 suite 2，`--v1` / `--v2` 强制旧路径，`--selftest` 和 `--verify-only` 提供主机自检与无 HID 验证模式。身份文件为 `identity_v3.json` / `board_identity.bin`。
- 发布资产与验证器：`tools/sign_firmware.py`、`tools/firmware_signing_key.py`、`tools/check_firmware_layout.py`，以及 `web/src/services/firmware/manifest.ts`、`releases.ts`、`image.ts`。
- 密码策略护栏：`tools/check_crypto_policy.py` + `.github/crypto-policy-allowlist.json` + `.github/workflows/ci.yml` 的检查步骤，禁止新增 MD5、SHA-1、RSA-2048 以下算法。

### 版本时间线

| 固件 / 组件 | 引入内容 |
|---|---|
| 0.12.0 | 握手分片传输、`caps` 位域、重组超时。旧路径行为不变 |
| 0.13.0 | suite 1（v2）：ML-KEM-768 + P-256 混合密钥交换，软件加密构建提供，ATECC 构建仍是 v1 |
| 0.14.0 | 配对标签改 SHA-256 截断 128 位（旧表迁移）。新配对在 v2 完成前不写入配对槽 |
| 0.15.0 | suite 2：ML-DSA-65 身份 + ML-KEM-1024，身份分片与 HID 承诺值，新配对不再生成 ECDH 密钥 |
| 发布工具 | ML-DSA-65 清单签名、构建期与刷机前验证、build/sign/release 工作流、SuperMini MSC 变体 |

## 验证与实测

### 算法与协议测试

- 三端互通：同一 64 字节 seed 的 pk/sk、同一 32 字节 message 的 ct/ss 在 C / noble(TypeScript) / cryptography(Python) 逐字节一致。`tools/test_mlkem_interop.sh` 覆盖 C↔TS、C↔Python 的双向解封装。`tools/test_pq_interop.sh` 覆盖 ML-KEM-1024 确定性 keygen/encaps 逐字节一致，ML-DSA-65 keygen 一致，签名双向互验，篡改消息双方都拒绝。
- transcript 与身份包：`tools/test_v3_transcript.sh` 校验 identity package 编解码与三个签名/transcript 编码向量，与 Python/TypeScript 独立生成的 SHA-256 一致。
- 降级与前向保密：`v2.test.ts` 覆盖缺 `ss_kem` 派生的密钥无法解密 v2 密文、`chooseHandshake` 降级判断。`v3.test.ts` 覆盖身份包解析、transcript 向量、KEM 会话密钥，以及活跃量子攻击模型下的替换测试：替换 KEM_PUB / 板子身份 / 客户端身份 / salt / KEM_CT 全部签名验证失败，caps 协商对 suite 2 降级返回 `downgrade`。
- 分片 fuzz：`tools/test_handshake_reassembly.sh` 通过（200000 次随机操作，ASan + UBSan）。半包释放：主机测试覆盖 5000 ms 边界。固件的 packetTask 以 100 ms 粒度轮询超时，实际释放延迟 ≤ 100 ms，断连时立即清零。
- 主机回归：`tools/test_slot_manager.sh`（LRU 顺序、槽位复用、v1 表迁移，`findSlot()` 不写 NVS、`touch()` 才更新 LRU）、`tools/test_secure_session.sh`（HKDF-SHA256 向量与失败路径、断连代际拒绝旧握手安装密钥）、`tools/test_pairing_label.sh`、`tools/test_firmware_manifest.sh`、`tools/test_v2_transcript.sh`、`tools/test_v3_transcript.sh`、`tools/test_mlkem_kat.sh`、`tools/test_mlkem1024_kat.sh`、`tools/test_pq_interop.sh`、`tools/test_mlkem_interop.sh`。`tools/test_firmware_manifest.sh` 覆盖签名与验证往返、清单字段、改长度后拒绝、改二进制后拒绝、缺文件后拒绝、未知字段与非 ASCII 值被拒（先改后签，排除签名失效这个混淆变量）、Python 签名器与 TypeScript 验证器输出逐字节一致。`web/src/services/firmware/manifest.test.ts`（28 项）覆盖规范化编码、换密钥/改长度/截断签名与公钥长度被拒、指纹不匹配时拒绝、非 ASCII 与未知字段被拒、解析边界、flash 容量换算与 KB 比对、二进制长度与哈希。

### 真机实测

下列数字来自具体固件版本和板子，换板或升级后要重新测。

- 0.12.0（SuperMini，ATT MTU 517，2026-12-04）：v1 回归 AUTH → CHALLENGE → HKDF → VERIFY/PONG 通过，`caps=0x00000001`。1200 B 测试消息按 420 B 切成 3 片（线上 476/476/416 B），固件日志 `HANDSHAKE complete type=240 bytes=1200 fragments=3`。只发 1/2 片时在 5010 ms 打印 `HANDSHAKE reassembly timeout (5000 ms), partial message dropped`。`cryptoSuite=1` 回 `UNSUPPORTED_SUITE`。
- suite 1（0.13.0，SuperMini，MTU 517，2026-12-04）：握手新增流量约 2.8 KB（目标 ≤ 4 KB），连接建立增量约 230 ms（目标 ≤ 500 ms），解封装 11.8 ms（目标 ≤ 20 ms），静态 RAM +3.7 KB、PacketWorker 栈 16→32 KiB（v2 峰值余量 15.1 KiB），应用 flash +16,288 B（0.12.0 → 0.13.0，目标 ≤ 40 KB）。日志记录 `v2 offered: keygen=8356us send=65926us frag=420B x 3` 与 `v2 active: decaps=11828us total=12453us (stack headroom 15064 B)`。suite 1 的 CONSUMER 包解密 385 µs 并成功调音量。首次真机测试发现 PacketWorker 16 KB 栈在 decaps 时溢出（keygen 后只剩 2.7 KB），已将任务栈提升到 32 KB，这是 ML-KEM clean 实现的实测需求。
- 0.14.0（SuperMini，2026-12-05）：启动日志出现 `Dropping 160-byte pre-v2 pairing table`、`swpkeys` 擦除与配对表重置。caps 从 `0x103` 变为 `0x107`。旧配对收到 `PEER_UNKNOWN` 并打印 `fw=0.14.0` 与 SHA-256 标签迁移提示。`--re-pair` 后 v2 VERIFY/PONG 通过（握手增量约 106–157 ms）。重启后 `labelver=2` 正常加载，探针 v2 重连通过（118.7 ms）。同一身份 `--v1` 重连通过。新身份请求 v2 后在 KEM_CT 前断开，同身份 v1 重连得到 `PEER_UNKNOWN`，原有探针配对不受影响。
- suite 2（0.15.0，SuperMini，4 MB，MTU 517，2026-12-05）：身份包 13 个 160 B 分片读完共 1964 B，承诺值与探针本地计算一致。首次配对 caps `0x0000030f`（fragment/v2/label-sha256/pqc-identity/suite-1/suite-2），握手约 762 ms，VERIFY 往返 225.6 ms。重连握手约 809 ms，VERIFY 往返 182.9 ms。suite 3 收到 `UNSUPPORTED_SUITE`。suite 2 会话发送音量+ 后系统音量 19656 → 22932。板上没有旧探针登记时 v1 重连返回 `PEER_UNKNOWN`。
- 发布签名（0.15.0，SuperMini 4 MB，2026-12-06）：用已签名清单里的合并镜像写入，写入后 `sha256sum` 与清单一致，板子重新枚举为 `cafe:0001`，MSC 卷 `TOOTHBRIDGE` 2.4 MB 挂载。`FIRMWARE_SOURCE_DIR` 路径下把二进制改动 1 字节、把签名改动 1 字节，构建期脚本分别以退出码 1 结束且不写盘。
- 构建体积（0.15.0）：默认 8 MB 构建应用 `0xBE280` B（26% 空闲），SuperMini `0xC8050` B，ATECC 8 MB `0xC1AA0` B（24% 空闲）。

### 未覆盖的验证项

- 网页端通过 Web Bluetooth 的真机端到端验证受浏览器原生设备选择器限制，无法自动操作。
- 三端同板互通目前只完成固件 ↔ 探针。固件 ↔ 网页、网页 ↔ 探针没有同板实测。三端上限边界由各自测试与向量覆盖，未做同一随机流的逐字节三端互通测试。
- 0.11.x 旧固件收到 `packetID=2` 的行为按代码路径确认会被忽略，未做回刷旧固件的实测。
- 多设备 LRU 淘汰、v1 新配对（只验证了 v1 重连）未做真机覆盖。
- PacketWorker / PqcWorker 峰值栈高水位未打印。
- 带 tag 的真实 CI 发布未运行，需要先配置 `FIRMWARE_SIGNING_KEY` secret。

## 风险与对策

| 风险 | 影响 | 对策 |
|---|---|---|
| 引入的 ML-KEM/ML-DSA C 实现有内存安全或侧信道问题 | 密钥泄露、崩溃 | 用参考实现、常数时间检查、组件隔离、KAT 加 fuzz，后续换官方实现 |
| ML-DSA 栈需求被低估 | 启动时身份初始化失败、身份分片为空、或栈溢出重启 | 实测 keygen 59.7 KiB / sign 78.3 KiB / verify 56.4 KiB。PqcWorker 96 KiB PSRAM 栈只做纯计算，NVS/flash 留在内部栈任务 |
| JavaScript 实现没有 FIPS 验证 | 合规场景不可用 | 消费级接受，文档标注。有合规需求时改用经过验证的 WASM 实现 |
| 活跃量子攻击者仍可中间人 | 旧套件不能宣称「量子安全」 | 旧套件明确边界。suite 2 用 ML-DSA-65 身份阻止替换，但配对仍需用户核对承诺值 |
| 握手分片引入 DoS 面 | 内存耗尽 | 单连接状态、总字节上限、分片数上限、超时释放 |
| 协议破坏导致旧设备变砖 | 用户设备不可用 | 双栈保留一个版本周期，`caps` 位域协商，不满足时回退并提示 |
| 公告细节未知，选型反复 | 返工 | 只跟 NIST 已发布标准，传闻不改变路线 |
| ATECC 模式无法在芯片内执行 PQC 算法 | 硬件模式安全性依赖 KEK 包装的边界 | ATECC 发布变体默认启用身份包装：KEK 存锁定数据槽并用 AES-256-GCM 包装身份私钥，防 flash 提取，不防板上代码或 I2C 访问 |
| 启动链仍无签名 | 拿到设备的人改写 flash 后仍能启动 | 发布签名只覆盖下载路径。设备侧强制需要 SBv2 加 LMS 验证签名（可选锁定变体），PQ 启动根需新硬件。触发条件：开始做 OTA、或需要物理攻击防护 |

## 非目标

- 不更换 AES-256-GCM。Grover 之后仍有 128 位强度，CNSA 2.0 本身也指定 AES-256。
- 不把 SHA-256 当成量子风险点。是否升到 SHA-384 取决于是否有合规需求，不影响本次迁移。
- 不用 SLH-DSA 做在线握手或常规签名。签名从 7856 字节起步，验证慢，只可能用于离线固件签名备份。
- 不自研算法，不自研组合器。组合方式对齐 hybrid TLS 的既有做法。
- 不把 BLE 链路层当安全边界。`SM_LVL=0` 保持不变，安全仍在应用层。
- 不声称 CNSA 2.0 合规。纯 PQC 身份路径（suite 2）已实现，但旧套件的兼容窗口尚未关闭。
- 不在本代硬件上做抗量子的启动链。发布清单签名只覆盖下载路径，默认发布固件不启用安全启动与 flash encryption。仓库另有 16 MB 软件 SD 的部署用 flashenc 变体，它不加密 NVS（`CONFIG_NVS_ENCRYPTION=n`），不能替代身份包装。
- 不为旧配对保留无限期的弱模式。给一个版本周期的弃用窗口，之后强制重配。

## 与 CNSA 2.0 的差距

| 要求 | 现状 | 差距 | 后续 |
|---|---|---|---|
| ML-KEM-1024 密钥建立 | suite 2 已实现（0.15.0） | 旧登记仍可用 hybrid-768 / ECDH | 兼容窗口结束后只保留 suite 2 |
| ML-DSA-87 签名 | 身份与发布清单都用 ML-DSA-65 | 强度为 3 类，不是 5 类 | 需要对齐 CNSA 2.0 时升 87，签名算法 ID 走身份包字段、清单走 `algorithm` 字段 |
| AES-256 | 已有 | 无 | 保留 |
| 固件签名用 LMS 或 XMSS | 发布清单用 ML-DSA-65，启动链无签名 | 缺设备侧签名验证 | 需要设备侧强制时优先 LMS/HSS 软件验证签名。FN-DSA-512 不在 CNSA 2.0 套件内，不作为候选 |
| 2033 年前退出经典公钥 | suite 2 已无 ECC，旧套件仅兼容 | 兼容窗口未关闭 | 停止接受 v1/v2 重连后完成 |

Suite 1 用 ML-KEM-768 的依据是 768 属 NIST 3 类强度，对当时的数据敏感度足够。1024 的公钥和密文各 1568 字节，握手流量增加约 40%，在 BLE 上的收益不明显。需要对齐 CNSA 2.0 时用 suite 切换，不改协议。0.15.0 起默认身份路径切到 suite 2（ML-KEM-1024 + ML-DSA-65），768 只保留给已配对设备的兼容窗口。

## 术语

| 术语 | 含义 |
|---|---|
| ML-KEM | FIPS 203 规定的密钥封装机制，前身是 Kyber |
| ML-DSA | FIPS 204 规定的数字签名，前身是 Dilithium |
| SLH-DSA | FIPS 205 规定的基于哈希的签名，前身是 SPHINCS+ |
| FN-DSA | FIPS 206 草案规定的签名，前身是 Falcon。草案尚未定稿 |
| LMS / HSS | NIST SP 800-208 规定的有状态哈希签名，适合固件签名 |
| KEM | 密钥封装机制。一方用公钥封装出共享秘密和密文，另一方用私钥解出同一秘密 |
| 封装 / 解封装 | KEM 的两个动作，对应 encapsulate 与 decapsulate |
| 混合密钥交换 | 同时用经典算法和 PQC 算法，两个共享秘密一起派生会话密钥 |
| 前向保密 | 长期密钥泄露后，过去的会话仍然解不开 |
| 先收集后解密 | 现在录制密文，等算法可破再解密 |
| 密码学敏捷性 | 换算法时不用改协议、不用换硬件 |
| transcript hash | 握手过程中所有消息的哈希，用来绑定双方看到的握手内容 |
