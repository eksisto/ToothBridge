# ToothPacket 线上协议

本文是发射端与接收端之间的协议参考。定义源：

- `shared/toothpacket.proto`：包结构（权威来源）
- `shared/toothpacket.options`：变长字段的静态数组上限（权威来源，proto 内注释可能滞后）
- `firmware/components/ble/ble.h`：UUID、固件版本号、包长上限
- `firmware/components/SecureSession/`：加密参数

`tools/ble_probe.py` 按本协议实现了独立的发射端，整条数据路径经实测验证。

## GATT 布局

| 名称 | UUID | 用途 |
|---|---|---|
| 服务 | `19b10000-e8f2-537e-4f6c-d104768a1214` | 设备广播该服务，网页端按此过滤扫描 |
| 数据写入 | `6856e119-2c7b-455a-bf42-cf7ddd2c5907` | 发射端 → 板子，write-without-response，载荷为 `DataPacket` |
| 响应通知 | `6856e119-2c7b-455a-bf42-cf7ddd2c5908` | 板子 → 发射端，notify，载荷为 `ResponsePacket` |
| MAC 读取 | `19b10002-e8f2-537e-4f6c-d104768a1214` | 返回真实 MAC。Web BLE 对 MAC 做混淆，本地存储键需要真实 MAC |
| 身份分片 0–12 | `19b10003` … `19b1000f`（后缀同服务） | suite 2 只读身份包，每片 160 B（固件 ≥ 0.15.0） |

UUID 在固件 `ble.h` 与网页 `BLEContext.tsx` 各定义一份，必须同步。

身份分片是**只读**特征值，按 0–12 拼接后是 `IdentityPackage`（见「Suite 2」）。单特征值上限 512 B，身份包约 1964 B；选 160 B 是为了让常见的低 MTU（185/256）主机一次读响应就能取完一片，不依赖 Read Blob。旧固件没有这些特征值，发射端读不到就回退到 v1/v2 配对。

## 密钥协商

曲线 P-256（secp256r1）。分两种流程。

### 配对（首次，公钥带外交换）

1. 用户长按 BOOT 键 10 秒，固件进入 PAIRING，生成新的 ECDH 密钥对。
2. 约 5 秒后，固件把本机公钥（压缩格式 33 字节，base64 后 44 字符）以打字方式经 USB 输出到所插主机。
3. 用户把这段公钥粘进网页端配对弹窗。
4. 网页端解压公钥，生成自己的密钥对，把**未压缩公钥（65 字节，0x04 开头）的 base64（88 字符）**作为 AUTH 包（`packetID = AUTH_PACKET`）的 `encryptedData` 发送，`dataLen` 必须等于该 base64 的长度。
5. 双方做 ECDH 得到共享密钥并各自保存。固件把对端公钥的配对标签登记进配对槽。

**AUTH 载荷的字节形式（必须逐字节一致）**：65 字节未压缩公钥（首字节固定 `0x04`），标准 base64 字母表（`A-Z a-z 0-9 + /`），**含末尾 padding**，共 88 字符，纯 ASCII、无空白、无换行、无前缀。这串 ASCII 字符本身（不是解码后的 65 字节）就是下一步标签的哈希输入，所以任何"等价"的重新编码——去掉 `=`、URL-safe 字母表、大小写字母表混用、多一个空格——都会得到不同的标签，固件无法区分"同一把钥匙换了写法"与"陌生设备"。

**配对标签（固件 ≥ 0.14.0）**：标签是 `SHA-256(base64(对端未压缩公钥))` 的前 16 字节，转成 32 个小写十六进制字符——即对上面那串 88 字符 ASCII 直接做 SHA-256。0.13.0 及更早使用 48 位旧标签，升级后旧登记无法换算，固件会丢弃整张配对表，发射端必须重新配对。`ResponsePacket.caps` 的 `PAIRING_LABEL_SHA256` 位表示设备使用新标签，发射端据此区分「从未配对」和「旧配对已失效」。

**Suite 2 配对（固件 ≥ 0.15.0）**：新配对不再生成或传输 P-256 公钥。板子把 ML-DSA-65 身份包放在只读身份分片里，经 HID 只输出 `base64(SHA-256(身份包))` 的 44 字符承诺值。发射端读分片、自己算哈希、与用户输入的承诺值比对（Caps Lock 导致的大小写翻转仍做反转重试），一致后生成自己的 ML-DSA-65 身份并开始 suite 2 握手。身份包格式与握手见「Suite 2 纯 PQC 身份」。旧发射端仍可按上面的 P-256 流程连接 0.15.0 之前的登记，但 0.15.0 起不再接受 v1/v2 **新配对**。

### 重连（已配对）

1. 网页端从本地存储读出 SelfPublicKey，原样作为 AUTH 包发送。
2. 固件用同一套标签算法查配对登记，命中后生成新盐。标签不匹配时回 PEER_UNKNOWN，发射端提示重新配对。
3. 固件经 CHALLENGE 通知下发 32 字节随机盐——**每次连接都重新生成**。
4. 双方各自派生会话密钥，之后正常收发。

**Suite 2 重连（固件 ≥ 0.15.0）**：AUTH 的 `cryptoSuite=2`，`encryptedData` 是 32 个小写十六进制字符的身份标签（`SHA-256(身份包)` 前 16 字节），不是 base64 公钥。固件查 `SlotManager`，未命中回 PEER_UNKNOWN；命中后发 CHALLENGE，随后走「Suite 2」的签名握手。发射端不发送静态公钥；完整 ML-DSA 身份包在 `CLIENT_IDENTITY` 里，固件用 AUTH 标签校验它。

### 连接验证（VERIFY/PONG，固件 ≥ 0.10.0）

派生出会话密钥不等于双方派生出**同一个**密钥。公钥粘错、NVS 损坏都会让两侧各算各的，之后所有加密包在板子上 GCM 认证失败。连接验证在握手时刻暴露这种不一致：

1. 发射端收到 CHALLENGE（或 PEER_KNOWN）后派生密钥，随即发一个加密 VERIFY 包，载荷为 16 字节随机 nonce（`VerifyPacket`，oneof 分支 8）。v2 与 suite 2 还会携带 32 字节 `transcriptHash`，板子比对自身算出的 transcript 后才回 PONG。
2. 板子解密成功则回 PONG 通知，nonce 原样放在 `challengeData` 回传。回传不加密：板子能解开 VERIFY 已证明两侧密钥一致，明文回传不减少证明力。
3. 发射端 3 秒内收到 nonce 一致的 PONG 才把连接置为可用（ready）。超时或收到 DECRYPT_FAILED 都判定密钥不匹配，界面引导重新配对。
4. 固件版本低于 0.10.0 时发射端不发 VERIFY，收到 CHALLENGE 直接可用（旧行为）。

VERIFY 包的明文大小：v1 为 22 字节（`packetID` 之外的 16 字节 nonce）；v2 与 suite 2 为 52 字节（`VerifyPacket` 内 `nonce` 16 + `transcriptHash` 32），加上 oneof 分支头共 54 字节。加密后连 DataPacket 外层（iv 12 + tag 16 + protobuf 头）约 90–100 字节，远低于 253 字节上限。

### 密钥派生参数

| 参数 | 值 |
|---|---|
| 共享密钥 | ECDH 输出的 X 坐标，32 字节（PSA `psa_raw_key_agreement` 与 WebCrypto `deriveBits(256)` 结果一致） |
| 派生函数 | HKDF-SHA256 |
| salt | 固件本次连接生成的 32 字节随机盐 |
| info | ASCII 字符串 `aes-gcm-256` |
| 输出 | 32 字节 AES-256-GCM 密钥 |

会话密钥每次连接都变。发射端**必须**收到 CHALLENGE 通知才能派生出匹配密钥，收不到就派生不出。连接验证（见上节）把"两侧各算各的"这类静默失败提前到连接时暴露。会话中途仍可能出现解密失败（如密钥中途失效），由 DECRYPT_FAILED 通知处理（见下文 ResponsePacket）。

## 数据包格式

### DataPacket（外层，BLE 线上格式）

| 字段 | 类型 | 上限 | 说明 |
|---|---|---|---|
| packetID | enum | — | DATA_PACKET = 0（数据）/ AUTH_PACKET = 1（认证）/ HANDSHAKE_PACKET = 2（握手指令分片） |
| packetNumber | uint32 | — | 分包序号。普通数据包固定为 1；HANDSHAKE_PACKET 填 1 基分片序号 |
| totalPackets | uint32 | — | 分包总数。普通数据包固定为 1；HANDSHAKE_PACKET 填分片总数 |
| slowMode | bool | — | 为 true 时固件在按键间加延时（`SLOWMODE_DELAY_MS`，5 ms，见 `espHID.h`） |
| iv | bytes | 12 B | AES-GCM IV，AUTH 包为空（12 个 0） |
| dataLen | uint32 | — | 发送端声明的载荷字节数（AUTH 包为公钥 base64 / 标签长度，suite-2 AUTH 必须为 32）。加密数据包的解码只看 `encryptedData` 实际长度 |
| encryptedData | bytes | 460 B | 密文，或 AUTH 包的 base64 公钥，或一个握手指令分片 |
| tag | bytes | 16 B | GCM tag，AUTH 包为空（16 个 0） |
| cryptoSuite | uint32 | — | 报文保护套件，缺省 0；未知值必须拒绝，见「cryptoSuite」 |
| clientSessionId | uint64 | — | 仅用于日志关联，只在 AUTH 包上有语义。发射端填入本次连接的 `s<n>`，固件把它打印在本连接第一方日志行的 `s=` 上。缺省 0 表示未提供，固件打印 `s=-` |

`packetNumber`/`totalPackets` 只在 HANDSHAKE_PACKET 上有语义。分片重组以
`HandshakePacket.fragIndex/fragCount` 为准，外层字段是给抓包和旧实现看的提示，
两者不一致时按内层处理。

suite 2 的 HANDSHAKE_PACKET 例外：`encryptedData` 直接是明文 `HandshakePacket`，
`dataLen` 等于序列化长度，`iv`/`tag` 为空，`cryptoSuite=2`。此时还没有共享密钥，
消息由 CHALLENGE 盐和 ML-DSA 签名保护；板子发出的明文分片放在
`ResponsePacket.handshakeData` 里。

### 数据接收条件（DATA_PACKET）

固件在接触密文之前先判三件事，任一不满足就丢弃整包（LED 蓝灯，不回加密内容）：

1. **本连接已安装会话密钥。** 会话密钥只由 AUTH 成功后的握手写入，断连即清空。
   新连接在没有完成握手之前，数据包一律丢弃——不存在“用默认密钥能解开”的窗口。
2. **`cryptoSuite` 与会话一致。** v1 会话只收 suite 0，v2 只收 suite 1，
   suite 2 只收 suite 2。在同一会话里换成更弱的套件视为降级尝试，丢弃而不报错。
3. **v2/suite 2 会话必须已完成 VERIFY/PONG。** 密钥相同不等于对端就是登记的那个，
   VERIFY 成功后才允许 HID 与文件分支。v1 会话不强制：0.10.0 之前的发射端不发 VERIFY。

同一条路径上，`MousePacket.num_frames` 必须等于实际解码出的 `frames_count`
（上限 20）。两字段不一致的包被视为畸形包整包丢弃，不做截断。

`dataLen` 只在 AUTH 包上有语义（suite-2 标签长度必须是 32）。加密数据包的解密输出
恒等于 `encryptedData.size`，固件用后者做 `pb_decode` 的可读长度；`dataLen` 写大了
既不会引起越界读，也不会被当成明文长度。

`clientSessionId` 同样只在 AUTH 包上有语义，其余报文忽略。它不加密、不签名，也不参与
任何决定：固件只把十进制值写入自己的日志，用来把 WebView、Rust、固件三层按同一个
`s<n>` 过滤（见 [OBSERVABILITY.md](OBSERVABILITY.md)）。它是客户端提供的值，不能当作
身份。旧固件忽略这个未知字段，新固件收到缺省值打印 `s=-`，两种情况的握手结果都不变。

固件优先协商 ATT MTU 517，此时整个 DataPacket 上限约 514 字节，接收缓冲
`BLE_MAX_RAW_PACKET` 为 600 字节（`ble.h`）。中心设备的 MTU 更低时必须按
`maxChunk = min(420, mtu - 96)` 缩小文件分片，并按 MTU 截断 FileBegin
的 name/mime；文件能力由 FILE_CAPS 下发（见下）。suite 2 的握手分片下限与
三个 MTU 数字见「Suite 2」一节的阈值表。

### EncryptedData（内层，解密后的明文）

字段 `packetType` 的枚举：KEYBOARD_STRING = 0、KEYBOARD_KEYCODE = 1、MOUSE = 2、RENAME = 3、CONSUMER_CONTROL = 4、COMPOSITE = 5、FILE_TRANSFER = 6。

实际分发按 oneof 分支识别（固件 `ble_taskexec.cpp` 的 `which_packetData`），分支与上限：

| oneof 分支（字段号） | 载荷 | 用途 |
|---|---|---|
| keyboardPacket (2) | `KeyboardPacket{message, length}`，message ≤ 190 B | 文本输入 |
| keycodePacket (3) | `KeycodePacket{code, length}`，code ≤ 190 B | 原始键码序列 |
| mousePacket (4) | `MousePacket{num_frames, frames[], l_click, r_click, wheel, m_click}`，frames 上限 20，`num_frames` 必须等于 `frames_count` | 鼠标移动曲线 + 左/中/右键 + 滚轮 |
| renamePacket (5) | `RenamePacket{message, length}` | 改设备名 |
| consumerControlPacket (6) | `ConsumerControlPacket{code[], length}` | 消费控制（标准 HID Usage，如音量+ `0x00E9`、音量− `0x00EA`、电源 `0x0030`） |
| mouseJigglePacket (7) | `MouseJigglePacket{enable}` | 鼠标抖动开关 |
| verifyPacket (8) | `VerifyPacket{nonce, transcriptHash}`，nonce 16 B，transcriptHash 32 B（仅 v2） | 连接验证，固件 ≥ 0.10.0，回 PONG |
| fileBeginPacket (9) | `FileBeginPacket{transferId, name, size, sha256, mime, offset}`，name ≤ 120 B、mime ≤ 40 B（均为 UTF-8 字节数），sha256 32 B 或空，offset 为已暂存字节数 | 开始文件传输，固件 ≥ 0.11.0。0.17.0 起 sha256 可省，offset 用于续传。本 App 要求固件 ≥ 0.18.0 |
| fileChunkPacket (10) | `FileChunkPacket{transferId, offset, data}`，data ≤ 420 B | 文件分片 |
| fileEndPacket (11) | `FileEndPacket{transferId, sha256}`，sha256 32 B 或空 | 校验 SHA、写盘、USB 重新枚举 |
| fileAbortPacket (12) | `FileAbortPacket{transferId}` | 放弃当前传输 |
| fileCapsRequest (13) | `FileCapsRequest{streaming}` | 查询 MTU、分片和单文件上限。`streaming=true` 表示客户端支持暂存大文件 |
| fileClearRequest (14) | 空消息 | 清空 `UPLOADS/` 下的用户文件 |
| fileFormatRequest (15) | `FileFormatRequest{confirm, secureErase}` | 格式化 SD 卡，固件 ≥ 0.16.0。`confirm` 必须为 true |

注意：`MouseJigglePacket` 与 `VerifyPacket` 在 oneof 里，但 `packetType` 枚举没有对应值。
发射端构造这两类包时 `packetType` 填 COMPOSITE（5）。文件类包填 FILE_TRANSFER（6），
固件只按 oneof 分支分发。

文本输入（`keyboardPacket`）只承载 US ASCII。固件把每个字节当作 US 布局的字符码查表
（`IDFHIDKeyboard::press` 与 `keyboardLayout/KeyboardLayout_en_US.cpp`）：`0x80`–`0x87` 被当成单独的
修饰位，`0x88` 及以上减去 `0x88` 后当作 HID usage 直接按下（`0xE4` → `0x5C`、`0xB0` → Enter），
所以输出的是无关按键。可输出的字节是可打印 ASCII（`0x20`–`0x7E`）加上 `\b`、`\t`、`\n`
三个编辑控制符。发射端先剔除其余码点并提示用户，再按 UTF-8 字节切块，每包不超过 180 B
（字段容量 190 B 含结尾 NUL）。`length` 是实际字节数。

### ResponsePacket（响应通知，另一条特征）

| responseType | 含义 |
|---|---|
| KEEPALIVE (0) | 保活 |
| PEER_UNKNOWN (1) | 认证被拒：公钥未登记，需重新配对 |
| PEER_KNOWN (2) | 认证成功 |
| CHALLENGE (3) | `challengeData` 携带 32 字节会话盐（上限 150 B），`caps` 携带能力位域 |
| DECRYPT_FAILED (4) | 收到数据包但 GCM 认证失败，密钥不匹配。每次连接只发第一条，断开后重新计数 |
| PONG (5) | VERIFY 包解密成功，`challengeData` 原样回传 nonce |
| FILE_ACK (6) | 文件进度/开始确认，`fileData` 见下 |
| FILE_CAPS (7) | 文件能力，`fileData` 见下 |
| FILE_OK (8) | 文件已写入并通过 MSC 暴露，`fileData` = transferId (u32 LE) |
| FILE_ERROR (9) | 传输失败，`fileData` = id u32 + code u8 + len u8 + message |
| FILE_CLEARED (10) | 清空结果，`fileData[0]` = 0 成功 / 1 失败 |
| UNSUPPORTED_SUITE (11) | 收到本固件不支持的 `DataPacket.cryptoSuite`。每次连接只发第一条 |
| HANDSHAKE_FRAGMENT (12) | 板子 → 发射端的握手指令分片，载荷在 `handshakeData`，见「握手分片传输」 |
| HANDSHAKE_MTU_TOO_SMALL (13) | 当前链路的 ATT MTU 装不下这次握手：单条消息会超过 32 片。`handshakeData` = `mtu u16` + `maxFragments u8`（当前恒 32）。发射端应提示「本机蓝牙链路太小」，而不是重试或重新配对 |
| FILE_FORMATTED (14) | SD 格式化结束，`fileData` = status u8 + code u8 + len u8 + message。14 而不是 13：13 已被 HANDSHAKE_MTU_TOO_SMALL 占用 |

新增 `responseType` 前先定边界。帧结构、状态机与资源类错误可以走这条明文通知，解密、MAC 与签名校验失败不行。后者的具体原因只进 UART，不进 BLE，否则攻击者能把错误码当预言机，逐字节试探密钥与签名。旧客户端遇到未知 `responseType` 必须忽略而不是报错，改协议前先补上这条兼容性用例。

`ResponsePacket.maxHandshakeFragmentBytes`（字段 7）只在 CHALLENGE 中填写。它是发射端 → 板子握手分片（CLIENT_IDENTITY / KEM_CT / CLIENT_SIG）允许的明文 `data` 字节数，由板子按当前 MTU 算成 `min(420, mtu - 96)`。MTU 交换未完成或 MTU 小于 146 时填 0。0 或字段缺失表示固件没有下发，发射端回退到本机 MTU 公式或 104 B。

`fileData` 上限 64 B；`challengeData` 仍只用于认证。文件响应的二进制布局：

- FILE_ACK：`id u32` + `received u32` + `status u8`（1 = BEGIN ready，0 = 分片进度）。
- FILE_CAPS：`protocol u8` + `phy u8`（0 未知/1 1M/2 2M）+ `mtu u16` + `maxChunk u16` +
  `freeBytes u32` + `maxFile u32` + `bufferBytes u32` + `totalBytes u32`，全部小端，共 22 B。
  固件 0.16.0 起 `protocol = 2`，并在偏移 22 追加 26 B：

  | 偏移 | 类型 | 字段 |
  |---:|---|---|
  | 22 | u64 | `freeBytes` |
  | 30 | u64 | `maxFile` |
  | 38 | u64 | `totalBytes` |
  | 46 | u8 | `backend`（0 无卷，1 内部闪存，2 SD 卡） |
  | 47 | u8 | `flags` |

  总长 48 B，仍在 `fileData` 的 64 B 上限内。`freeBytes`、`totalBytes` 和 `maxFile` 的前
  22 B 仍是 32 位字段。卷大于 4 GiB 时固件填 `UINT32_MAX`（`0xFFFFFFFF`）表示“比这更大”，
  而不是截断或回绕：

  `maxFile` 还取决于请求里的 `FileCapsRequest.streaming`。固件 0.17.0 起，SD 卡可以把文件
  先写入暂存区再复制到卷，单文件上限是该区和剩余空间的较小值。只有 `streaming=true` 的请求
  拿到这个上限。不带该标志（或整个请求为空，即 0.16.x 的客户端）得到的是不超过 PSRAM 缓冲
  的值，旧 App 的固定超时不会因为卡大而被拉长。

  - 只读前 22 B 的旧 App 必须把哨兵显示成下界（例如 `≥ 4.0 GB`）。当成真实容量会告诉
    用户 64 GB 卡只有 4 GB。
  - 新 App 检查 `fileData.length >= 48` 后读 64 位字段。长度不足 48 时按 v1 处理，
    不要把缺失的扩展当成 0。
  - `flags` 位定义：位 0 卷已加密，位 1 SD 卡存在，位 2 SD 需要格式化，位 3 SD 是外来卷
    或密钥不匹配，位 4 活动卷带暂存区（支持流式大文件，固件 0.17.0 起），位 5 支持安全擦除，
    位 6 SD 卡头可读但文件系统挂不上，位 7 本构建接受格式化请求
    （`TOOTHBRIDGE_STORAGE_ALLOW_FORMAT_SD`）。位 6 不在原计划的表里：没有它，App 只能把
    “卡存在但活动卷在内部卷上”同时解释成“正在切换”和“文件系统坏了”。位 7 让 kiosk 构建
    不必提供一个永远被拒绝的入口：App 只在置位时显示格式化。
- FILE_ERROR：`id u32` + `code u8` + `len u8` + `message[len]`。code 取值：

  | code | 含义 |
  |---|---|
  | 0x01 | 缺 sha256 |
  | 0x02 | BEGIN 被拒（已有活动传输、超出缓冲/空间、名字非法） |
  | 0x03 | CHUNK 被拒（无匹配传输、offset 不连续、越界） |
  | 0x04 | END 失败（长度不符、SHA 不符、落盘失败） |
  | 0x10 | 传输被 ABORT 取消 |
  | 0x11 | ABORT 时没有匹配的活动传输（文件已落盘或从未开始）——**不是错误**，发射端应忽略 |

  发射端必须按 `id` 与当前传输比对后再处理：取消或超时之后，固件会为队列里残留的分片各回一条
  0x03，这些回应属于上一轮传输。0x11 表示"没东西可取消"，只在客户端超时迟到时出现，
  把它当成失败会把一次已成功的落盘报成错误。

- FILE_FORMATTED：`status u8`（0 成功，1 失败）+ `code u8` + `len u8` + `message[len]`。code：

  | code | 含义 |
  |---:|---|
  | 0 | 成功 |
  | 1 | 设备忙，本构建没有存储轮询，或格式化被 `TOOTHBRIDGE_STORAGE_ALLOW_FORMAT_SD=n` 禁用 |
  | 2 | 没有卡 |
  | 3 | 介质 I/O 失败 |
  | 4 | 密码学失败 |
  | 5 | 不支持（例如没有安全擦除能力） |
  | 6 | 需要重新格式化 |
  | 7 | 外来卷 |
  | 8 | 没有卷 |
  | 9 | 参数非法（例如 `confirm=false`） |
  | 10 | 扇区范围超出卷（卡容量信息异常） |
  | 0xFF | 其他 |

DECRYPT_FAILED 的节流按连接计。密钥不一致时按键连发会让失败成串出现，逐条通知会刷爆特征，所以每次连接只发第一条。

`firmwareVersion` 字段（上限 50 B）随通知下发，网页端据此做兼容性检查（见 [WEBAPP.md](WEBAPP.md)）。

### 文件传输流程（固件 ≥ 0.11.0，暂存路径 ≥ 0.17.0）

**版本门槛。** ToothBrush App 只接受固件 ≥ 0.18.0（`MIN_FIRMWARE_VERSION`）。旧固件仍按下面第 2 步的旧形状工作，但 App 不会连它。兼容范围与升级步骤见 [WEBAPP.md](WEBAPP.md)「固件版本兼容」。

1. App 加密发送 `fileCapsRequest{streaming=true}`，固件回 `FILE_CAPS`。`maxFile` 是本次
   传输的实际上限。
2. App 用 `file.slice()` 分块读文件并增量计算 SHA-256。读完整个文件后才发
   `fileBeginPacket`（`sha256` 为空，`offset=0`），摘要随第 4 步的 `fileEndPacket` 到达。
   固件检查空间并回 FILE_ACK（`received` = 起始 offset）。
3. App 按 `maxChunk` 分片发送。内部卷把分片复制进 PSRAM。SD 卡写入卷尾的暂存区，
   主机看到的仍是旧卷。每 8 片（或最后一片）固件先写暂存数据并写暂存日志，再回 FILE_ACK。
   ACK 里的 `received` 是被接受的 offset，App 记录下来作为断点。
4. App 发 `fileEndPacket{sha256}`。内部卷校验摘要后写盘。SD 卡把暂存区的字节复制到
   `UPLOADS/<name>`，边拷贝边算摘要。写完后断开 USB MSC、重新枚举，回 FILE_OK。
5. App 刷新 FILE_CAPS；目标机打开 ToothBridge 磁盘即可看到 `UPLOADS/` 下的文件。

**续传。** BLE 断开后暂存区和日志保留。App 重发 `fileBeginPacket`，带同一个 `transferId`
和一个非零 `offset`（它最后收到的 ACK 值）。固件在下列条件全部成立时接受：

- 暂存日志的 `transferId`、`size` 和文件名哈希与请求一致。
- `offset` 不大于日志里的 `received`。日志在它描述的数据写出之后才写，所以 `received`
  是一个按顺序写过的前缀。它不证明掉电后仍在：`SdBackend::sync()` 在板上是空实现，
  真正的落盘由卡的写缓存决定。

否则回 FILE_ERROR（code 2），App 从 0 重新开始。接受后续传从 ACK 回的 offset 继续。
`fileEndPacket` 仍带整个文件的 SHA-256，所以固件不信任暂存内容本身。

续传实测只覆盖跨 BLE 断线（2026-12-14，2 MB 文件从 527,520 B 续完，SHA 一致）。掉电续传依赖卡的写缓存，未验证。

`fileBeginPacket` 和 `fileEndPacket` 至少要有一个 32 B 的 `sha256`。两者都有时都要匹配。

### SD 卡格式化流程（固件 ≥ 0.16.0）

1. App 发送 `fileFormatRequest{confirm=true, secureErase}`。
2. 固件检查 `confirm`、卡槽和格式化权限。拒绝时立刻回 `FILE_FORMATTED`，`status=1`。
   构建里禁用了格式化（`TOOTHBRIDGE_STORAGE_ALLOW_FORMAT_SD=n`）时，`FILE_CAPS` 的 flags
   位 7 不置位；App 必须据此隐藏格式化入口。
3. 接受后固件在主任务的存储轮询里释放活动卷、格式化卡、挂载新卷并重新枚举 USB。期间 MSC 回
   NOT READY，HID 保持可用。
4. 完成后回 `FILE_FORMATTED`，随后主动发一条新的 `FILE_CAPS`。

`secureErase=true` 调用卡的 CMD38 `ERASE`，可能耗时数分钟。部分卡只在控制器内部标记块，
因此文案必须写成“尽力擦除”，不能承诺物理覆写。格式化需要用户二次确认，固件不会自动格式化
SD 卡。

完整实现与限制见 [FILE_TRANSFER.md](FILE_TRANSFER.md)。

## 握手分片传输（固件 ≥ 0.12.0）

这一层把任意长度的握手消息切成有上限的分片，接收端在单连接内重组。0.12.0 只实现传输（重组后记日志丢弃）；0.13.0 起 KEM_PUB / KEM_CT 通过它完成 v2 混合握手；0.15.0 起 suite 2 的五个握手消息也走这里，但**明文**承载（尚未有共享密钥，消息由签名和 salt 保护，见「Suite 2」）。

### 线格式

发射端 → 板子：

- `DataPacket.packetID = HANDSHAKE_PACKET (2)`。
- `iv` / `encryptedData` / `tag` 是一个 AES-256-GCM 加密的 `HandshakePacket` 分片。
- `packetNumber` / `totalPackets` 同步填 1 基分片序号 / 分片总数。

板子 → 发射端：

- `ResponsePacket.responseType = HANDSHAKE_FRAGMENT (12)`。
- `handshakeData` 是 `iv(12) || ciphertext || tag(16)`，明文同样是 `HandshakePacket`，字段上限 480 B。响应特征没有独立的 iv/tag 字段，所以把三者拼进同一个字段。430 B 的满额分片加密后约 466 B，加上响应包固定开销仍在 ATT 514 B 以内。
- `ResponsePacket` 的另外两个字段（`challengeData`、`fileData`）保持原有用途，不混用。

`HandshakePacket` 定义（`shared/toothpacket.proto`）：

| 字段 | 类型 | 说明 |
|---|---|---|
| type | uint32 | 消息类型。1 = KEM_PUB（板子 → 发射端），2 = KEM_CT（发射端 → 板子），3 = CLIENT_IDENTITY（suite 2，发射端 → 板子），4 = BOARD_SIG（suite 2，板子 → 发射端），5 = CLIENT_SIG（suite 2，发射端 → 板子）。0 保留。传输层只校验 ≤ 255，0 与未知类型在重组完成后由消费方丢弃 |
| fragIndex | uint32 | 0 基分片序号 |
| fragCount | uint32 | 分片总数，同一条消息的所有分片重复该值 |
| data | bytes | 分片载荷，≤ 430 B |

### 分片规则与上限

| 项 | 值 | 说明 |
|---|---|---|
| 单分片 data | ≤ 430 B | 协议硬上限（`toothpacket.options`） |
| 建议分片 | 420 B | MTU 517 下；低 MTU 用 `min(420, mtu - 96)`，与文件分片同一套余量 |
| suite-2 最小分片 | 104 B | `ceil(3309 / 32)`；低于此值签名无法在 32 片内传完 |
| 单消息总字节 | ≤ 8192 B | 覆盖 ML-KEM-1024（1568 B）与未来的 HQC-128 |
| 单消息分片数 | ≤ 32 | 8192 / 430 最坏 20 片 |
| 重组超时 | 5000 ms | 从 fragIndex 0 起算，后续分片不续期 |

分片必须按 `fragIndex` 从 0 连续到达。跳号、中途改变 type/fragCount、越界、超过总字节或分片数上限、超过超时，都会丢弃整条消息并把已收字节清零；被丢弃的消息不能续传。已收片的重发（`fragIndex < nextFragIndex_` 且 type/fragCount 未变）按重复片忽略并返回 need-more，不丢弃消息。新消息只能从 `fragIndex = 0` 开始。

发射端 → 板子的分片大小以 CHALLENGE 的 `ResponsePacket.maxHandshakeFragmentBytes` 为准，夹在 104–430 之间：低于 104 无法在 32 片内传完 suite 2 的签名，高于 430 超过 `HandshakePacket.data` 上限。字段为 0 或缺失（旧固件、MTU 交换未完成）时，发射端按本机 MTU 用 `min(420, mtu - 96)` 计算，拿不到 MTU 时回退 104 B。板子 → 发射端的分片由板子按当前 MTU 现算，发射端仍取自己分片与板子首个 KEM_PUB 分片中的较小值用于后续消息。

这些上限在固件（`handshake_reassembly.h`）、网页端（`handshake.ts`）和 Python 探针（`ble_probe.py`）各实现一份，三处必须同步。跨实现一致性向量在 `shared/handshake_vectors.txt`：固件主机测试、`handshake.vectors.test.ts` 和 `ble_probe.py --selftest` 都直接回放同一个文件，任何一侧单独改边界都会让 CI 失败。主机侧测试见 `tools/test_handshake_reassembly.sh`（ASan + UBSan + fuzz）。

旧固件（< 0.12.0）没有 `HANDSHAKE_PACKET` 分支：nanopb 把 `packetID=2` 解成未知枚举值后不匹配 DATA/AUTH，整包被忽略，不影响后续 v1 数据。这条结论来自代码路径，真机仍应按 [PQC.md](PQC.md)「验证与实测」的验收项确认一次。

0.13.0 起只在 AUTH 声明 v2（`cryptoSuite=1`）且已发出 KEM_PUB 之后接受 `HANDSHAKE_PACKET`；v1 会话或 v2 完成后的握手分片一律丢弃。

### 能力位域（caps）

`ResponsePacket.caps` 随 CHALLENGE 下发。字段缺省或值为 0 表示 v1 固件。0.12.0 起的固件在所有响应里都填同一个值，发射端以 CHALLENGE 中的值为准。

| 位 | 名称 | 含义 |
|---|---|---|
| 0 | HANDSHAKE_FRAGMENT | 接收端支持 `HANDSHAKE_PACKET` 分片传输（0.12.0 起） |
| 1 | HANDSHAKE_V2 | 支持 v2 混合密钥交换握手（0.13.0 软件加密构建起置位；ATECC 构建不置位） |
| 2 | PAIRING_LABEL_SHA256 | 配对标签为 SHA-256 截断 128 位（0.14.0 起，两种加密构建都置位）。置位表示旧配对登记已失效，发射端应提示重新配对 |
| 3 | PQC_IDENTITY | 支持 suite 2：ML-DSA-65 身份签名 + ML-KEM-1024（0.15.0 起，两种加密构建都置位） |
| 4–7 | — | 保留给握手流程 |
| 8–15 | SUITE_* | 套件支持位：位 8 = suite 1（hybrid-mlkem768），位 9 = suite 2（pqc-mlkem1024-mldsa65），依此类推 |
| 16–31 | — | 未来扩展 |

套件支持位与 `cryptoSuite` 数值的对应关系：`caps & (1 << (7 + suite))`，suite 取 1–8。

`HANDSHAKE_MTU_TOO_SMALL (13)` 是能力位的运行时补充：位 3 只说明「固件支持 suite 2」，不说明「这条链路能跑完」。固件在真正发送握手消息之前按当前 MTU 算分片数，超过 32 片就回 13 而不是静默（具体检查点见「Suite 2」一节的链路阈值段）。发射端收到 13 必须按「链路太小」处理，不停在 `connected`，也不落到 `mismatch`。

发射端只在对应位存在时才启用新流程；未知位必须忽略。旧发射端忽略未知 protobuf 字段，行为不变。

位 0 只描述传输能力，不描述“重组后有消费者”。0.12.0 固件置位 0 但把重组结果直接丢弃，所以发射端要发握手分片，必须同时看到位 0 和消息级能力位（0.13.0+ 的位 1 或 0.15.0+ 的位 3）。只置位 0 的对端不应当被发分片；当前两层能力位在 0.13.0 起必然同时置位，这条约束是给未来的。

### cryptoSuite

`DataPacket.cryptoSuite` 描述**当前报文**的保护方式，缺省 0。AUTH 包是唯一例外：它未加密，这个字段表示发射端的握手意图。

| 值 | 名称 | 状态 |
|---|---|---|
| 0 | legacy | P-256 ECDH 派生会话密钥 + AES-256-GCM |
| 1 | hybrid-mlkem768 | v2 混合握手；0.13.0 软件加密构建实现。AUTH 上表示“请求 v2” |
| 2 | pqc-mlkem1024-mldsa65 | suite 2 纯 PQC 身份与密钥交换；0.15.0 两种构建都实现。AUTH 上表示“请求 suite 2” |

未知 suite 必须回 `UNSUPPORTED_SUITE` 并丢弃，不允许降级。v1 连接只认 0；v2 会话建立后只认 1；suite 2 会话建立后只认 2。握手分片在 v2 完成前用 suite 0 保护（密钥是 K0）；suite 2 的握手分片用 `cryptoSuite=2` 标记，但载荷是明文。

## v2 混合密钥交换（固件 ≥ 0.13.0）

0.13.0 的软件加密构建实现本流程；ATECC 构建不提供（`ss_static` 留在 TempKey，组合器需要它在 RAM，见 [PQC.md](PQC.md)「硬件与平台约束」）。0.14.0 起，新配对的登记推迟到 KEM_CT 被接受之后（见「降级防护」）。

```
发射端                                          板子
  |--- AUTH(cryptoSuite=1, 静态 P-256 公钥)----->|
  |<-- CHALLENGE(salt0, caps) ------------------|   双方算 ss_static
  |    K0 = HKDF(salt0, ss_static, "v2-kex")    |
  |<-- KEM_PUB（K0 加密，HandshakePacket type=1）|   分片走 HANDSHAKE_FRAGMENT
  |--- KEM_CT（K0 加密，type=2）---------------->|   分片走 HANDSHAKE_PACKET
  |    K_sess = HKDF(salt0 || transcript_hash,  |
  |                  ss_static || ss_kem, ...)  |
  |--- VERIFY(nonce, transcript_hash) --------->|   DATA_PACKET, cryptoSuite=1
  |<-- PONG(nonce) -----------------------------|
  |    后续 DATA_PACKET 使用 cryptoSuite = 1     |
```

### 密钥与 transcript 定义

```
K0     = HKDF-SHA256(salt=salt0,
                     ikm=ss_static,
                     info="toothpaste-v2-kex",
                     len=32)

transcript = "toothpaste-v2 transcript" ||
             u16le(len(auth_pub)) || auth_pub ||
             salt0 ||
             u32le(len(kem_pub)) || kem_pub ||
             u32le(len(kem_ct)) || kem_ct

transcript_hash = SHA-256(transcript)

K_sess = HKDF-SHA256(salt=salt0 || transcript_hash,
                     ikm=ss_static || ss_kem,
                     info="toothpaste-v2 aead",
                     len=32)
```

- `auth_pub` 是 AUTH 里的 65 字节未压缩 P-256 公钥；`salt0` 是 CHALLENGE 的 32 字节盐；`kem_pub` 1184 B，`kem_ct` 1088 B，`ss_kem` 32 B。
- 所有长度前缀小端。组合器只接受定长输入，长度不符直接失败，不做截断。
- KEM_PUB 用 K0 加密，防止主动攻击者替换板子的临时公钥。
- 会话建立后，VERIFY 与所有数据包用 `cryptoSuite = 1` 和 K_sess 保护。VERIFY 的 `transcriptHash` 必须与板子算出的值一致，否则不回 PONG。

### 降级防护

发射端（网页 / 探针）按设备 MAC 记住最近一次成功 v2 连接的 `caps`：

- 设备本次声明 v2 且套件位 1 存在 → 走 v2。
- 以前见过 v2、这次没有 → 判定降级，中断连接并在 UI 提示安全降级。
- 从未见过 v2 → 允许首次接触回退 v1（兼容旧固件）。
- 用户主动重新配对会清除这条记录，给合法回刷旧固件的设备一条出路。

固件侧在收到 AUTH `cryptoSuite=1` 后进入 v2 待完成状态：KEM_CT 完成前不接受任何数据包，完成后只接受 suite 1。KEM_CT 必须在 15 秒内到达（固件 `v2Poll`）；超时进入失败状态并丢弃延迟登记，断开或新的 AUTH 才能重来。这样攻击者即使剥掉 caps，也无法把已声明 v2 的连接拖回 v1。

0.14.0 起，固件在 PAIRING 状态下收到 `cryptoSuite=1` 的 AUTH 时，先算 ECDH、下发 CHALLENGE 和 KEM_PUB，但**不把新登记写入 NVS**；只有 KEM_CT 解封装成功、K_sess 派生完成后才提交登记。v2 中断、失败或超时都会丢弃这次登记与临时 ECDH 私钥。旧客户端（AUTH 不带 suite 1）和 ATECC 构建仍按原有流程立即登记，保持一个版本周期的兼容。

### 安全边界

该方案抗「先收集、后解密」，不抗连接时在线的量子攻击者：后者可以先破 ECDH 得到 K0，再替换 KEM_PUB。身份的抗量子化由 suite 2 的 ML-DSA-65 身份提供。UI 和文档不得把 v2 混合握手描述成「已经量子安全」。

## Suite 2 纯 PQC 身份（固件 ≥ 0.15.0）

Suite 2 不再使用 ECDH：身份是 ML-DSA-65（FIPS 204）签名，密钥交换是临时 ML-KEM-1024（FIPS 203）。AUTH 的 `cryptoSuite=2` 表示请求本套件；两种加密构建都支持（身份私钥存 NVS，会话密钥在 RAM，不依赖 ATECC 的 ECDH 能力）。

### 身份包

板子首次启动生成 ML-DSA-65 密钥对并存入 NVS。身份包是公开数据，按小端布局：

| 偏移 | 长度 | 内容 |
|---|---|---|
| 0 | 4 | 魔数 `"TPQ1"` |
| 4 | 1 | 版本 `1` |
| 5 | 1 | 签名算法 `1`（ML-DSA-65） |
| 6 | 1 | KEM 算法 `2`（ML-KEM-1024） |
| 7 | 1 | flags，保留 0 |
| 8 | 2 | ML-DSA 公钥长度（u16le，1952） |
| 10 | 2 | 保留 0 |
| 12 | 1952 | ML-DSA-65 公钥 |

- **配对标签** = `SHA-256(身份包)` 的前 16 字节，32 个小写十六进制字符。与 ECDH 配对标签共用 `SlotManager` 的 32 字符格式。
- **配对承诺值** = `base64(SHA-256(身份包))`，44 字符（含末尾 `=`）。板子经 HID 输出，用户输入到发射端；发射端读 13 个身份分片、拼接、算同一哈希并比对。Caps Lock 翻转仍做大小写反转重试。
- 板子身份包经只读 GATT 分片读取；发射端的身份包在握手消息 `CLIENT_IDENTITY` 里发送。板子只保存发射端的标签，不保存其公钥。

### 握手时序

```
发射端                                                  板子
  |--- AUTH(cryptoSuite=2, 32-hex 身份标签)------------>|   配对或查表
  |<-- CHALLENGE(salt0, caps) --------------------------|   caps 含 PQC_IDENTITY + suite 2
  |--- CLIENT_IDENTITY（type=3，明文，1964 B）--------->|
  |<-- KEM_PUB（type=1，明文，ML-KEM-1024 pk 1568 B）---|
  |<-- BOARD_SIG（type=4，明文，ML-DSA-65 签名 3309 B）--|
  |    VERIFY BOARD_SIG; encaps(ss_kem, kem_ct)         |
  |--- KEM_CT（type=2，明文，1568 B）------------------>|
  |--- CLIENT_SIG（type=5，明文，3309 B）-------------->|
  |    K_sess = HKDF(salt0||transcript_hash, ss_kem)    |
  |--- VERIFY(nonce, transcript_hash), suite=2 -------->|
  |<-- PONG(nonce) -------------------------------------|
  |    后续 DATA_PACKET 使用 cryptoSuite=2               |
```

顺序是固定的：板子必须收到 `CLIENT_IDENTITY` 才能把客户端身份写入 BOARD_SIG。所有 suite 2 握手分片都是明文 `HandshakePacket`，装在 `HANDSHAKE_PACKET`（发射端 → 板子）或 `HANDSHAKE_FRAGMENT`（板子 → 发射端）里，`cryptoSuite=2`。此时还没有共享密钥，消息由 salt 和签名保护。

整套 suite 2 握手有 15 秒总时限（固件 `v3Poll`），单条消息仍受 5000 ms 重组超时限制；超时后固件进入失败状态并拒绝数据，断开或新的 AUTH 才能重来。

Suite 2 的端到端下限是 **ATT MTU 200**。ML-DSA-65 签名 3309 B，在 32 片上限下每片至少要 `ceil(3309 / 32) = 104 B`；固件按 `min(420, mtu - 96)` 分片，MTU 200 正好给出 104 B，MTU 185 只有 89 B（需要 38 片，超过上限）。

链路装不下时固件**主动回报**而不是静默超时，两个套件的检查点不同：

- **suite 2**：AUTH 之后、CHALLENGE 之前，用 `kV3MaxMessageBytes`（3328 B，最大消息即 ML-DSA-65 签名 3309 B）预检。超 32 片就回 `HANDSHAKE_MTU_TOO_SMALL (13)` 并丢弃这次 AUTH，握手保持 `kIdle`，发射端收到后直接提示链路太小。发送途中（`sendBoardMessage()`）如果才发现同一问题，也回 13，此时状态机转 `kFailed`。
- **v2**：AUTH 已被接受，ECDH 与 K0 已经完成，检查在 `v2Offer()` 里做（KEM_PUB 是第一条要发的大消息）。`mtu - 96` 小于 50 B 或 KEM_PUB 超过 32 片，都回 13 再 `failV2()`；**一个 KEM_PUB 分片都不会发**。

`handshakeData` 是 `mtu u16 LE + maxFragments u8`（当前恒 32，与接收端重组上限同源）。

客户端优先使用 CHALLENGE 下发的 `maxHandshakeFragmentBytes`（字段 7，夹在 104–430）。字段为 0 或缺失时按本机 MTU 计算，拿不到 MTU 时使用保守的 **104 B** 分片：104 B 明文分片序列化后约 154 B，ATT MTU 157 即可写入。旧实现固定 160 B（约 213 B 线长），要求 MTU ≥ 216，0.15.x 起不再使用。拿得到 MTU 时按同一 `mtu - 96` 公式计算，结果低于 104 B 就报“本机 MTU 过小”，不进入握手。

兼容性：旧客户端忽略字段 7，仍按自己的规则分片；新客户端对旧固件读到 0，回退到 MTU 公式或 104 B。字段未经签名：中间人可以把它改小，代价只是握手变慢；改大则客户端写入超过链路或协议上限会被拒绝，握手失败。两种结果都不比中间人直接丢包更糟，不改变安全属性。字段由固件按当前 MTU 现算，不能写死 420，MTU 185 的链路仍按 `HANDSHAKE_MTU_TOO_SMALL (13)` 拒绝 suite 2。

| 数字 | 含义 | 推导 |
|---|---|---|
| 200 | 固件端到端下限 | `104 + 96`；104 B 是 3309 B 签名放进 32 片的最小值 |
| 216 | 旧网页端下限（已废弃） | 固定 160 B 分片 → 213 B 线长 → `160 + 53`，仅用于解释历史行为 |
| 104 | 客户端保守分片 | 拿不到下发值与 MTU 时的回退值；104 B 是 32 片上限允许的最小值 |

### 签名与 transcript

所有长度前缀小端，`salt0` 是 CHALLENGE 的 32 字节盐，`id_t`/`id_b` 是发射端/板子的完整身份包（含 12 B 头）：

```
board_sig_data  = "toothpaste-v3 board" || salt0 ||
                  u16le(len(id_t)) || id_t ||
                  u16le(len(id_b)) || id_b ||
                  u32le(len(kem_pub)) || kem_pub

client_sig_data = "toothpaste-v3 client" || salt0 ||
                  u16le(len(id_t)) || id_t ||
                  u16le(len(id_b)) || id_b ||
                  u32le(len(kem_pub)) || kem_pub ||
                  u32le(len(kem_ct)) || kem_ct

transcript      = "toothpaste-v3 transcript" || salt0 ||
                  u16le(len(id_t)) || id_t ||
                  u16le(len(id_b)) || id_b ||
                  u32le(len(kem_pub)) || kem_pub ||
                  u32le(len(kem_ct)) || kem_ct

transcript_hash = SHA-256(transcript)

K_sess = HKDF-SHA256(salt = salt0 || transcript_hash,
                     ikm  = ss_kem,
                     info = "toothpaste-v3 aead",
                     len  = 32)
```

- BOARD_SIG 绑定板子身份、发射端身份、本次 salt 和临时 KEM 公钥。替换 KEM_PUB、重放旧 KEM_PUB 或换掉任一身份包都会让签名验证失败。
- 发射端在每次 suite-2 连接开始时重新读取板子的 13 个身份分片。BOARD_SIG 和 transcript 都用这次读到的身份包，不用配对时固化的副本。读到的包与配对时保存的包不同，说明板子换过身份（NVS 被清或被替换）。发射端提示重新配对，不报签名失败。
- CLIENT_SIG 绑定到 KEM_CT，板子验证通过后才把发射端标签写入配对槽。因此中途失败不会留下可用的登记。
- 签名是 FIPS 204 的纯 ML-DSA-65（无 context 字符串），签名与 noble / cryptography 的实现互通。
- VERIFY 的 `transcriptHash` 必须与板子算出的值一致，否则不回 PONG。

### 降级防护与兼容

- 发射端按 MAC 固化 `caps`：见过 suite 2 后本次没有 `PQC_IDENTITY` 或 suite 2 位，判定降级并拒绝连接。用户重新配对会清除固化。
- `PEER_UNKNOWN` 只表示板子不认 AUTH 里的标签，可能来自未登记的身份，也可能来自一次没进配对模式的尝试。板子身份轮换是另一类事件，由重新读取的身份包与本机保存的包不一致判定（见「签名与 transcript」）。前者重新配对后恢复，后者说明板子侧的身份和登记一起丢了。
- 固件在 AUTH 声明 suite 2 后，KEM_CT/CLIENT_SIG 完成前拒绝数据包；完成后只接受 `cryptoSuite=2`。suite 0/1 会被当作降级丢弃。
- 旧登记（v1/v2）仍可重连；0.15.0 起不再生成新的 ECDH 密钥，**新配对只支持 suite 2**。旧发射端要重新配对时必须先升级。
- ATECC 构建也支持 suite 2，但 v2 仍不可用（见上一节）。

### 安全边界

Suite 2 的握手不依赖任何经典公钥：被动录制的流量在 ML-KEM-1024 被破前不可解，身份替换由 ML-DSA-65 签名阻止。它仍不保护「配对时被完全冒充」的场景——发射端只有板子的 HID 承诺值作为带外锚点；如果用户跳过承诺值比对，安全性退化为 TOFU。UI 必须把承诺值比对做成配对流程的必经步骤。

## 发布清单

固件发布资产旁边有两个文件，与 `ToothBridgeFirmware_*.bin` 一起放在 GitHub Release 上。它们不是 BLE 协议的一部分，但网页/桌面端的更新界面按它们判断资产来源。要刷自己编译的固件时走界面里的「本地固件文件」入口，它不读这两个文件，只对镜像本身做结构检查。

`manifest.json`：

```json
{
  "version": 1,
  "tag": "fw-v3.1.0",
  "boards": [
    {
      "board": "4MB_MBEDTLS_LED48",
      "file": "ToothBridgeFirmware_4MB_MBEDTLS_LED48.bin",
      "label": "4MB MBEDTLS LED48",
      "flashSize": "4MB",
      "size": 884816,
      "sha256": "<64 个小写十六进制字符>"
    }
  ]
}
```

`manifest.json.sig`：`base64(ML-DSA-65 签名)`，单行，无空白。

被签名的字节是清单的规范化形式：键按字典序排列、无空白。两侧各实现一份，`tools/test_firmware_manifest.sh` 逐字节比对，改字段顺序会同时让两边失败。

两个实现要在同一份字节上得出同一结论，因此清单受两条硬性约束：

- 字段值限可打印 ASCII。Python 侧用 `ensure_ascii=True`，会把非 ASCII 字符转义成 `\uXXXX`；`JSON.stringify` 输出原样 UTF-8。两者对同一字符串得到的字节不同，所以任一侧遇到非 ASCII 都直接拒绝，而不是签出一份没人能验的清单。
- 不接受未知字段。顶层额外字段会被解析器丢弃，丢弃后再算规范化字节就会和签名时的字节不一致；因此除构建期脚本附加的 `signature` 字段外，出现未知字段即拒绝。新增字段要两侧同时改，并同时升 `version`。

校验顺序固定为：解析并校验字段 → 验证签名（对校验后的对象算规范化字节）→ 比对下载文件的长度与 SHA-256。任一步失败就停止，不回退到更旧的清单。`board` 与 `file` 必须一一对应，`file` 必须以 `ToothBridgeFirmware_` 开头且不含路径分隔符。

清单的形状规则两端一致（`tools/sign_firmware.py` 的 `check_manifest_shape()` 与 `web/src/services/firmware/manifest.ts` 的 `validateManifest()`，`tools/test_firmware_manifest.sh` 逐条比对）：

| 字段 | 规则 |
|---|---|
| `version` | 恰好 `1`（整数） |
| `tag` | `^fw-v\d+\.\d+\.\d+([-.][0-9A-Za-z.-]+)?(\+[0-9A-Za-z.-]+)?$`。它是构建目录名与 URL 路径段，因此不允许 `/`、`..` 或空白；`fw-v1.0.0+build` 这类带 build metadata 的 tag 两端都接受 |
| `boards` | 非空数组，`file` 不得重复 |
| `board` / `label` | 非空可打印 ASCII |
| `file` | 以 `ToothBridgeFirmware_` 开头、以 `.bin` 结尾、不含 `/` `\` `..` |
| `flashSize` | `^\d+MB$` |
| `size` | 正整数，且不超过 2^53 − 1（JS number 的整数上限） |
| `sha256` | 64 个十六进制字符（大小写不敏感，输出统一小写） |

发布侧多一道保险：`tools/sign_firmware.py sign` 在写签名之前也跑同一套检查，`firmware-release.yml` 的 sign job 在签名之前先用同一条正则校验 `$GITHUB_REF_NAME`。

## 加密算法参数

- AES-256-GCM，IV 12 字节（每包随机），tag 16 字节，无 AAD。
- WebCrypto 的 `encrypt()` 把 tag 拼在密文尾部，网页端按前 N−16 密文 / 后 16 tag 拆开放进 DataPacket。
- AUTH 包不加密（空 IV、空 tag、明文公钥），是唯一不上锁的包。

## 验证工具

`tools/ble_probe.py` 是独立于浏览器的发射端实现（Python，bleak + cryptography），用于验证板子的整条数据路径：BLE 写入 → protobuf 解析 → 身份认证 → 密钥派生 → 解密 → USB HID 输出。首次使用需配对（`--pubkey-file` 配合长按 BOOT），之后一条命令自检，音量变化作为自动判据。固件 ≥ 0.15.0 默认走 suite 2：探针读取身份分片、校验 44 字符承诺值、生成 ML-DSA-65 身份；`--v2` / `--v1` 强制旧路径，`--re-pair` 清除整套身份重来。

`tools/ble_latency.py` 只读测量链路往返：按服务 UUID 连接，打印协商后的 ATT MTU，在连接后立即和等待 2 秒后各连续读 10 次 MAC 特征，输出每次耗时与中位数。它不发 AUTH、不改固件状态，用于对比连接参数更新前后的读时延。

不敲键盘的验证模式：`--verify-only` 只做 AUTH → CHALLENGE → VERIFY/PONG 并打印固件版本与 `caps`；`--handshake-dummy N` 发送 N 字节假握手消息验证分片重组；`--handshake-partial` 只发第一片、保持连接 6.5 秒验证超时释放；`--handshake-fault` 发 `合法frag0 → 431 B frag1 → 合法frag1`，验证被拒绝的分片会丢弃整条消息（上面「分片规则与上限」的“不能续传”）；`--test-unsupported-suite` 验证未知 `cryptoSuite` 被明确拒绝；`--test-data-gate` 发 `num_frames` 与 `frames_count` 不一致的鼠标包和弱套件数据包，验证固件按数据接收条件拒绝且无 HID 输出。均可和 `--verify-only` 组合，判据在固件 UART 日志（见 [SERIAL_DEBUG.md](SERIAL_DEBUG.md)）。`--handshake-dummy` 与 `--handshake-partial` 只在 v1 模式有效（v2/suite 2 下重组器已用于握手，脚本会跳过并说明）；`--handshake-fault` 相反只在 v2/suite 2 下有效，因为它需要在真实握手序列中插入被拒绝的分片。`--two-connections` 在同一进程内连续完成两次「连接 → VERIFY/PONG → 断开 → 重连」，验证固件清理了上一个连接的握手状态。
