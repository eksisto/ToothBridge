# 客户端 UI 开发指南（ToothBrush）

代码在 `web/`。它是 ToothBrush 桌面客户端（Tauri 2，壳在仓库根目录 `src-tauri/`）的 React UI，也可以脱离桌面壳直接在浏览器里跑。本仓库不再部署独立网页（上游仓库仍托管 www.toothpasteapp.com）。

## 技术栈

- React 19 + TypeScript + Vite
- Tailwind CSS + @material-tailwind/react，基础组件在 `src/components/ui/`
- PWA：vite-plugin-pwa（autoUpdate，Workbox 运行时缓存；仅浏览器版注册 service worker，见下）
- Lexical（富文本）、react-three/fiber + drei（关于页 3D 模型）、@heroicons/react
- 协议：@bufbuild/protobuf，生成文件在 `src/services/packetService/toothpacket/`
- Web 平台 API：Web Bluetooth（Web BLE）、Web Serial（固件更新）、WebCrypto、IndexedDB；桌面端由 Rust 侧（btleplug）提供 BLE，宿主检测见 `services/transport`

## 命令

在 `web/` 目录执行：

| 命令 | 作用 |
|---|---|
| `npm run dev` | 开发服务器，监听 0.0.0.0:1420（端口必须与 `src-tauri/tauri.conf.json` 的 `devUrl` 一致） |
| `npm run build` | 生产构建，产物在 `dist/`（Tauri 打包经 `beforeBuildCommand` 调用） |
| `npm run typecheck` | 对 `tsconfig.json` 与 `tsconfig.node.json` 各跑一次 `tsc --noEmit` |
| `npm test` | vitest 单测（协议解包、版本检查） |
| `npm run protoc` | 从 `shared/toothpacket.proto` 重新生成 TS 协议代码（protoc-gen-es） |

浏览器只在 secure context（HTTPS 或 localhost）暴露 Web Bluetooth。Firefox 不支持。Brave 桌面版默认关闭 Web Bluetooth，需在设置中开启（`navigator.bluetooth` 为 undefined 时会报 `Cannot read properties of undefined`）。

## 构建期固件拉取与签名校验

`predev` 和 `prebuild` 先执行 `npm run fetch-firmware`（`scripts/fetch-firmware.mjs`）：

1. 取最新的固件 Release（`eksisto/ToothBridge`）的 `manifest.json` 与 `manifest.json.sig`，用内置的 ML-DSA-65 公钥验证签名。签名不通过直接失败。“最新固件 Release”指 tag 以 `fw-v` 开头的那个。
2. 逐个下载清单里的 `ToothBridgeFirmware_*.bin`，比对长度与 SHA-256。任一项不符即失败。
3. 通过后把二进制写到 `public/firmware/<tag>/`，把清单加 `signature` 字段写成 `public/firmware/manifest.json`。

UpdateOverlay 加载时用同一套逻辑再验一次签名，刷写前对下载到的字节再验一次哈希。签名验证失败时板型列表为空，选不到镜像。代码在 `src/services/firmware/manifest.ts`，测试在 `manifest.test.ts`。

之所以在构建期做：Release 下载域名没有 CORS 头，浏览器拿不到文件内容。tag 在文件路径里，保证 PWA 运行时缓存不会用旧版本二进制冒充新版本。清单与二进制不预缓存（`vite.config.ts` 的 `globIgnores` 含 `firmware/**`），否则应用更新后会拿到旧签名清单。`index.html` 同样不进预缓存，理由见下一节。

清单与二进制在构建时打包进应用，所以**每个 app 版本只提供它构建时最新的那个 `fw-v*` Release 的固件**。要让用户通过应用内更新拿到新固件，必须重建并发布 app，只发固件不够。手动烧录不受这个限制：`idf.py flash`、esptool 和「本地固件文件」都不读这份清单。

签名只保护下载路径：ESP32-S3 的 ROM 只验 RSA-3072，设备被物理改写 flash 后仍能启动。UI 和发布说明都不把这件事说成启动保护。

失败行为：签名或哈希不通过时整轮失败，不回退到旧清单。`GITHUB_TOKEN` 可避免匿名限流（60 次/小时）。其他错误（断网、限流、API 变更）在 CI（设置了 `CI` 环境变量）中直接导致构建失败；本地运行时若已有 `public/firmware/manifest.json` 则保留并警告，否则失败——离线开发要求至少成功拉取过一次。找不到任何 `fw-v*` Release 属于校验类错误，一律退出码 1，不会退到 `app-v*` 或 `v*` Release 上。`public/firmware/` 已 gitignore。

本地复用旧清单时注意 tag 格式：`UpdateOverlay` 按 `^fw-v…` 校验清单的 `tag`，不符合的
（例如手写的 `v-local-test` 占位文件）会被判成“签名校验失败”而不是“暂时不可用”。
验收离线分支前，先删掉 `public/firmware/` 或把占位清单改成合法 tag。

发布侧用 `tools/sign_firmware.py` 签名与验证，密钥用 `tools/firmware_signing_key.py` 生成。公钥固定在 `src/services/firmware/firmwarePublicKey.json`，指纹随发布说明公布。

该脚本直接导入 `src/services/firmware/manifest.ts`（签名验证逻辑只有一份），因此 Node 需 22.18+（内置类型剥离）。`npm run dev` 与 `npm run build` 同样受此限制。

### 自己编译的固件怎么刷

更新界面里有两个镜像来源，只能选一个：

- **Release 镜像**（界面上叫「选择板型」）：只能从签名验证通过的清单里选，写入前再验证一次签名与 SHA-256。
- **本地固件文件**：选自己编译的 `.bin`。本地文件没有签名可验，所以只做结构检查（见下）。界面会展示文件名、大小、它声明的 flash 容量和算出的 SHA-256，你可以和自己的 `sha256sum` 结果对比。

两个来源只能选一个：选了 Release 镜像就清掉本地文件，反之亦然。本地文件不共享任何状态，写入完成后清空选择，所以不会出现「关掉校验后忘了打开」。Release 镜像的验证代码没有因此改动。

本地文件的结构检查在 `src/services/firmware/image.ts`，检查项与 `tools/check_firmware_layout.py` 相同：

1. `0x0` 处必须是 ESP 镜像头（`0xE9`）；
2. `0x8000` 处必须是分区表魔数 `AA 50`。单独编出来的应用镜像也有同样的头部，靠这一项区分；否则刷进去只会静默重启循环；
3. 镜像头第 4 字节的高半字节是合并时的 `--flash_size`（`0x00`=1MB … `0x40`=16MB），与芯片实测容量比对；
4. 文件大小不超过实测容量。

也可以不用网页，直接 `idf.py flash` 或 esptool 写入，见 [FIRMWARE_BUILD.md](FIRMWARE_BUILD.md)。固件本身不验证签名（安全启动与 flash encryption 都未启用），三种方式写入的固件行为相同。

### 用自己的密钥离线联调

`FIRMWARE_SOURCE_DIR=<目录> npm run fetch-firmware` 会读本地目录，但不跳过校验：验证签名用的是内置公钥，所以目录里的清单必须由对应私钥签。没有发布私钥时，做法是换成自己的密钥对——

```bash
python3 tools/firmware_signing_key.py init \
  --private-key ~/my-firmware-key.json \
  --public-key web/src/services/firmware/firmwarePublicKey.json
```

公钥文件既是构建期脚本验证签名的依据，也是应用运行时验证签名的依据，改这一处就够。这是 fork 的正常做法；直接改官方仓库里的这个文件等于换掉信任锚，不应提交。签名与验证命令见 [FIRMWARE_BUILD.md](FIRMWARE_BUILD.md)。

## Service worker 与离线缓存

桌面窗口与浏览器页面共用 `web/` 产物，但 service worker 只属于浏览器——桌面窗口不是「不该装」，是根本装不上：Linux 上 Tauri 用 `tauri://localhost` 加载页面，WebKit 拒绝非 HTTP(S) 的 worker 脚本（`TypeError: serviceWorker.register() must be called with a script URL whose protocol is either HTTP or HTTPS`，WebKitGTK 2.54.3 / Tauri 2.12.5 实测）。注册必然抛错，`getRegistrations()` 恒为空，应用数据目录里也不会出现 `serviceworkers/`。所以 `src/lib/serviceWorker.ts` 只在浏览器宿主调用注册，免得每次启动白抛一次错。

真正装到过 worker 的是 **dev 源**：`tauri dev` 把窗口指向 `http://localhost:1420`，那是合法 HTTP 源，旧配置（`devOptions.enabled: true`）会在那里注册 `dev-sw.js` 并按内容哈希缓存整个 bundle；重建替换文件后它继续供旧副本，现象就是页面起不来。现在 `devOptions.enabled` 已关闭，宿主检查在 dev 窗口里也会跳过注册。

浏览器版仍注册 worker，但：

- `index.html` 不进预缓存（`vite.config.ts` 的 `globIgnores`）。它按构建产物的 chunk 哈希引用资源，预缓存副本会比它引用的 chunk 活得久；旧副本一旦被拿来回导航，chunk 404，React 无法挂载，窗口显示空白页且没有报错。
- `navigateFallback` 显式置为 `null`。`vite-plugin-pwa` 默认会注入 `index.html`，而 Workbox 把这条 fallback 路由注册在 `runtimeCaching` 之前、先匹配先赢，NetworkFirst 会被完全绕过，stale index 又回来了。
- 导航走 NetworkFirst，缓存副本只在离线时使用。

`index.html` 里的内联横幅把「加载失败」说出来（新的 `index.html` 引用了不存在的 chunk），而不是留下空白页；它覆盖不了「文档本身就是旧的」——那份 HTML 里还没有这段脚本。

将来若发布 Windows 桌面版（源是 `http://tauri.localhost`，HTTP 允许注册 worker），这条结论要重新审视：宿主判断仍然正确，但「桌面端永远没有 worker」不再成立。

## 目录结构

| 路径 | 职责 |
|---|---|
| `src/App.tsx` | 入口。state 切换视图（live / paste / about）与弹窗（pair / update / quickstart），无路由库 |
| `src/views/LiveCapture.tsx` | 实时键鼠控制页：键盘捕获、触控板、屏上键盘、预设按键、鼠标抖动 |
| `src/views/BulkSend.tsx` | 批量发送页：整段文本发送、Duckyscript 脚本选择与执行 |
| `src/views/about/` | 产品介绍页，演示区的输入是模拟的（`sections/demo/`） |
| `src/i18n/` + `src/locales/` | i18next 双语文案（en / zh-CN），初始化在 `i18n/index.ts` |
| `src/context/BLEContext.tsx` | 连接状态机、GATT 特征发现（带重试）、发包、通知处理、固件版本兼容检查；实际传输由 `services/transport` 按宿主注入 |
| `src/services/transport/` | 传输层抽象（`types.ts`）：`WebTransport` 走 Web BLE，`TauriTransport` 走 Tauri IPC 调 Rust；`index.ts` 检测 `__TAURI_INTERNALS__` 自动选择 |
| `src/services/connection/` | 连接失败归因表（`failure.ts`）：每个失败分支唯一的 `step`、它对应的 `category` 与可执行操作。`BLEContext` 写入，`FailureNotice` 供 Navbar 与配对对话框共用 |
| `src/lib/diagnostics.ts` | 诊断日志唯一格式：宿主机时间戳、`[web s<n> t<m>]` 前缀、字段白名单、最近 200 条环形缓冲。桌面端无条件转发给 Rust，每次启动新建 `.debug/latest.log`（上一次转 `prev.log`），格式与落盘位置见 [OBSERVABILITY.md](OBSERVABILITY.md) |
| `src/context/ECDHContext.tsx` | ECDH P-256 密钥对、公钥压缩/解压、HKDF 派生 AES 密钥、加解密、完整握手 |
| `src/context/DuckyscriptContext.tsx` | 脚本文件管理，数据来自 DuckyscriptService |
| `src/context/ThemeContext.tsx` | 亮色/暗色主题的存储键与切换。配色值在 `src/styles/index.css`，见下文「主题」 |
| `src/services/packetService/` | ToothPacket 构造（`packetFunctions.ts`）、生产者-消费者队列（`PacketQueue.ts`） |
| `src/services/inputHandlers/` | 键盘鼠标事件转 HID 包（`HIDMap`、`keyboardHandler`、`mouseHandler`）、屏上键盘键位解析（`screenKeyboard.ts`）、实时输入 hooks（`liveCaptureHooks.ts`） |
| `src/services/localSecurity/` | `EncryptedStorage.ts`（IndexedDB 加密）、`AuthStateManager.ts`（认证状态机） |
| `src/services/duckyscript/` | Duckyscript 解析器与脚本存储 |
| `src/components/overlays/` | 配对（ECDHOverlay）、固件更新（UpdateOverlay）、引导（QuickStartOverlay）、认证（AuthenticationOverlay，由 Navbar 挂载） |
| `src/services/firmware/` | 发布清单解析、ML-DSA-65 签名验证、二进制哈希比对（`manifest.ts`）；内置公钥 `firmwarePublicKey.json` |

协议常量（服务 UUID、特征 UUID）在 `BLEContext.tsx` 与固件 `ble.h` 各定义了一份，改动协议时两处同步，详见 [PROTOCOL.md](PROTOCOL.md)。

## 主题（亮色 / 暗色）

默认暗色。Navbar 右侧、语言切换器左边的太阳/月亮按钮切换主题，选择存在 `localStorage` 的 `toothpaste.theme`。

颜色只在一处定义：`src/styles/index.css` 给两种主题各写一块 CSS 变量（`--c-<name>`）。`src/styles/colors.ts` 把调色板名映射到这些变量，`tailwind.config.js` 再把它们挂到 `colors`。`bg-ink`、`text-dust/90` 这类类名在两种主题下都成立，不需要 `dark:` 变体。

- 变量存空格分隔的 RGB 通道（`59 130 246`），不是现成的颜色。Tailwind 的透明度修饰符（`bg-ash/60`）靠这个格式拼出 `rgb(var(--c-ash) / 0.6)`。
- 新增一个颜色：在 index.css 两个主题块里各加一行 `--c-<name>`，再在 colors.ts 加同名映射。`ThemeContext.test.ts` 会校验两个块的键集一致、`--c-*` 与 colors.ts 一一对应，漏一处测试就红。
- 状态色的底色上不要写 `text-text`。`--c-text` 跟着主题翻（暗色近白、亮色近黑），而状态色是按**白色前景**调的：亮色版压暗到 `text-white` 有 5.3–6.7:1，换成 `text-text` 只剩 2.7–3.4:1。写 `bg-primary` 或 `bg-success` 就配 `text-white`，与其余状态色按钮保持一致。
- 品牌强调色是 `primary`（蓝色，用于按钮、焦点、选中态），状态色是 `success`（绿色，就绪/成功）、`secondary`（红）、`orange`、`blueish`（青）。状态色在两种主题下含义相同，对应固件 LED 的语义；亮色版是压暗的同色相，作为正文压在白色面板上也不低于 4.5:1。
- 状态点光晕（`--glow-*`）和连接进度条（`--progress-fill`）是辅助 token：只写在 index.css 两个块里，不进 colors.ts（它们自带透明度，做不成 Tailwind 色板项）。亮色下 alpha 更低，否则在白色面板上看着像污渍。
- 子树可以单独锁一套配色：根元素加 `data-theme="dark"` 或 `"light"` 即可，变量按 DOM 继承。关于页演示区的「已配对设备」固定在暗色，它画的是目标主机的桌面，不是客户端自己的界面。
- 两个主题块的先后顺序不影响结果：暗色选择器写成 `:root:not([data-theme="light"])`，不会和 `<html data-theme="light">` 同时命中。别把两条变回普通 `:root` + `[data-theme="light"]`，那样谁在前谁生效。
- 切换是瞬时的。`applyTheme` 改 `data-theme` 时给 `<html>` 加 `theme-switching`，这两帧内关掉所有 `transition`。不加这一步，带 `transition-colors` 的面板会各自淡出，其余面板直接变色，看起来是半套动画。
- 主题写入只走一条路径：`ThemeProvider` 里的 `useLayoutEffect` 调 `applyTheme`，切换时 `toggleTheme` 只写 `localStorage`。改成被动 `useEffect` 会让图标比配色早一帧。
- `index.html` 的内联脚本在首次绘制前把存储的主题写到 `<html>` 上，亮色用户加载时不会先闪一下暗色；同一个脚本把 `theme_color` 也改成亮色背景，否则浏览器/PWA 外框要等到 React 挂载才跟上。这个 key 和亮色背景值都和 `ThemeContext` 重复了一份，`ThemeContext.test.ts` 会对照两边。
- `vite.config.ts` 的 PWA `theme_color` 是静态值，保持暗色背景。`index.html` 的 `<meta name="theme-color">` 初值同样是暗色，切换主题时由 `applyTheme` 改写。

## 输入流水线

实时输入的关键设计在 `services/inputHandlers/liveCaptureHooks.ts`：

- 输入先进缓冲区，20 ms debounce 后计算与上次发送的差量（diff），只发增量，减少包数量。
- IME 组合期间的事件被过滤（compositionStart / compositionEnd），避免自动纠错产生幽灵输入。
- 实时捕获输入框用 `type="password"`，移动端会弹系统安全键盘，属设计内行为。
- 发送统一走 `BLEContext.sendEncrypted`：生产者加密入队，消费者 BLE 写出（PacketQueue）。
- 屏上键盘上的按键可直接点击/触摸输入：`services/inputHandlers/screenKeyboard.ts` 把键位解析为 `KEYBOARD_KEYCODE` 包（可打印字符走 ASCII + 固件 US 布局，特殊键与小键盘符号走 `HIDMap`）。小键盘数字与小数点按顶排字符发送：keypad 区数字的解读取决于主机侧 NumLock 状态，无实体小键盘的主机（手机等）默认 NumLock 关，会把它当导航键。Shift 折进字符本身；Ctrl/Alt/Shift/Meta 点击后锁定，随下一次按键一起发送一次后自动解锁。连接状态不是 `ready` 时按键不发送。

## 本地加密存储

- 每台设备按真实 MAC 存三项：SelfPublicKey、PeerPublicKey、sharedSecret（`services/Storage.ts` 提供裸 IndexedDB 读写，`EncryptedStorage.ts` 在其上加解密）。suite 2 配对额外存 `PqcIdentitySeed`（32 B ML-DSA 种子）和 `BoardIdentity`（钉扎的板子身份包），以及 `IdentityScheme`。
- EncryptedStorage 两种解锁模式：
  - 密码模式：Argon2id 派生 AES-GCM 会话密钥（参数 time=3、mem=64 MiB，见源码）。
  - 无密码模式：固定开发密钥，仅开发用，不安全。
- 上述三项都经会话密钥加密后写入（`encryptValue`）。新记录带 `v1:` 版本前缀，并用 `v1|clientID|key` 作为 AES-GCM 的 AAD。旧的无 AAD 记录在第一次读取时用同一会话密钥解密，再按新格式写回。密码模式的验证 token 也在第一次成功解锁时迁移到新格式。
- 密码模式下不再回退到无密码模式的固定密钥，以免伪造的 IndexedDB 记录被静默接受。未解锁时读写直接抛错（`loadBase64` 捕获后返回 null）。
- 密码模式首次设置要求至少 8 个字符。错误密码按指数退避等待，从 250 ms 起每次翻倍，上限 30 s。退避计数保存在内存中，成功解锁后清零。
- `AuthStateManager.ts` 是认证流程唯一状态源：未初始化 / 加载中 / 首次使用 / 待密码 / 待无密码验证 / 已解锁 / 存储损坏。

## Protobuf 生成

Web 侧生成物是 `src/services/packetService/toothpacket/toothpacket_pb.js`（protoc-gen-es 生成，不要手改），源文件是仓库根目录 `shared/toothpacket.proto`。

在 `web/` 目录执行 `npm run protoc` 重新生成。脚本解析 `../shared`（协议文件在仓库根目录），protoc 二进制经 `npx` 自动下载。生成目标固定为 `target=js+dts`：仓库里提交的是 `.js` + `.d.ts` 两份文件，不加这个参数会生成 `.ts`，与现有导入路径不匹配。

握手分片传输的常量、分片/重组实现和 caps 位在 `src/services/packetService/handshake.ts`，与固件 `handshake_reassembly.h`、Python 探针 `ble_probe.py` 三处同步，测试在 `handshake.test.ts`。

## 诊断日志

- 生命周期、状态迁移与不变量事件走 `src/lib/diagnostics.ts` 的 `diag(level, tag, message, fields)`。它同时写 devtools 和（桌面端）Rust 日志文件，不受 `localStorage.debugLog` 影响：失败发生前用户来不及打开这个开关。
- 普通 `console.*` 保持原策略：`warn` / `error` 转发，`console.log` 只在 `debugLog=1` 时转发，避免输入路径的明文进终端。
- `diag()` 已经把行给了 `diag_log`，`main.tsx` 的 console 桥用 `isDiagnosticLine()` 认出这类行并跳过，否则每个事件都会在文件里出现两次。
- 加新事件时只用白名单字段（长度、数量、MTU、caps、公开标签、reason、step、device），不要把对象、`Uint8Array` 或用户文本写入日志。
- 失败后链路若立即断开，导航栏保留「上次连接失败」条，显示分类、`step` 与设备名。它只提供重新连接和关闭，规则见 `src/services/connection/lastFailure.ts`。
- 桌面版导航栏的「复制诊断」把环形缓冲（最近 200 行）写到剪贴板，供贴进工单。复制前按同一套字段白名单重新过滤，规则在 `src/lib/copyDiagnostics.ts`，测试在 `copyDiagnostics.test.ts`。菜单项只在桌面版出现。

格式、字段白名单、落盘位置、环境变量与两条运行时不变量见 [OBSERVABILITY.md](OBSERVABILITY.md)。

## v2 混合握手（固件 ≥ 0.13.0）

- `ECDHContext.tsx` 在 AUTH 上带 `cryptoSuite=1` 请求 v2；`BLEContext.tsx` 收到 CHALLENGE 后按 `services/packetService/v2.ts` 的 `chooseHandshake()` 决定走 v2、回退 v1 还是拒绝降级。
- v2 流程：派生 K0 → 收 `HANDSHAKE_FRAGMENT` 里的 KEM_PUB → noble ML-KEM-768 封装 → 用 K0 发 KEM_CT → 派生 K_sess → 发带 transcript hash 的 VERIFY。之后所有数据包 `cryptoSuite=1`。
- 设备能力按 MAC 存在 `localStorage`（`toothpaste.caps.<mac>`）。见过 v2 后再收到 v1 caps 会置 `ConnectionStatus.downgrade` 并提示重新配对；重新配对会清除该记录。
- 算法向量与 k0/K_sess/transcript 的单测在 `v2.test.ts`；ML-KEM 与固件的字节级互通由 `tools/test_mlkem_interop.sh` 覆盖。
- ATECC 构建不声明 v2；ATECC 构建的新配对仍走 suite 2，旧 v1 配对按兼容窗口重连。

## Suite 2 纯 PQC 身份（固件 ≥ 0.15.0）

- `services/packetService/v3.ts` 实现身份包编解码、ML-DSA-65 签名载荷、transcript 与 K_sess 派生；noble 提供 ML-KEM-1024 封装和 ML-DSA-65 签名。
- 配对弹窗先调 `BLEContext.pairPqcDevice()`：读 13 个只读身份分片（`19b10003`–`19b1000f`）→ 与用户输入的 44 字符承诺值比对（含 Caps Lock 反转重试）→ 生成 ML-DSA 身份并保存 → AUTH 带 32 字符标签。首片读取会重试瞬态失败；只有确实没有该特征（`NotFoundError`）才返回 false 回退旧的 P-256 粘贴流程，读失败则报错并保留已确认的 suite-2 身份。
- 连接时若本地有 `PqcIdentitySeed`，AUTH 直接请求 `cryptoSuite=2`。`chooseHandshake()` 把「意图 × 历史 caps × 本次 caps × 本地身份」映射成 `v3`/`v2`/`v1`/`downgrade`/`refuse` 动作：有 ML-DSA 身份且板子支持 suite 2 才走 v3；旧 P-256 配对没有 ML-DSA 身份时留在 v2（B05-R1）；见过更强的握手后再缺失则 `downgrade`，不会被静默降级。客户端首条握手分片以 CHALLENGE 下发的 `maxHandshakeFragmentBytes` 为准（夹在 104–430）；字段为 0 或缺失时按本机 MTU 计算，拿不到 MTU 时用保守的 104 B。实际取值写入 diag `v3.handshake.fragment_size` 的 `bytes` 与 `source`。
- 握手消息是明文 `HandshakePacket`：客户端发 CLIENT_IDENTITY，收 KEM_PUB + BOARD_SIG 并验证签名，再发 KEM_CT + CLIENT_SIG，最后发带 transcript hash 的 VERIFY。BOARD_SIG 失败会按「身份或 KEM_PUB 被替换」中止。
- `v3.test.ts` 覆盖身份包、transcript 向量、KEM 会话密钥和主动替换测试。C ↔ noble 的字节级互通由 `tools/test_pq_interop.sh` 覆盖。

## 配对标签迁移（固件 ≥ 0.14.0）

- 固件把对端公钥的标签从 48 位旧哈希换成 SHA-256 截断 128 位（32 个小写十六进制字符）。升级固件会丢弃整张旧配对表，已配对过的设备必须重配。
- 每个设备的本地记录多一个 `LabelScheme`：配对开始时写 `pending`，PONG 成功后按 `caps.PAIRING_LABEL_SHA256` 写 `sha256-128` 或 `legacy`。
- 收到 PEER_UNKNOWN 时，`v2.ts` 的 `classifyPairingLabel()` 比较本地记录与设备 caps：设备已用新标签而本地不是 `sha256-128`，置 `ConnectionStatus.legacyPairing (8)`，横幅提示「配对早于 SHA-256 标签迁移，请重新配对」。`pending`（配对没完成）仍按普通未配对处理。
- 重新配对会清除该设备的 v2 caps 钉扎，并重新写入标签方案；旧配对通过一次正常配对即可迁移。

## 固件版本兼容

- 固件版本号定义在 `firmware/components/ble/ble.h`（`FIRMWARE_VERSION`），随响应通知下发。
- **最低支持 0.18.0**。常量是 `packetFunctions.ts` 的 `MIN_FIRMWARE_VERSION`。`BLEContext.tsx` 用它在 `supportedFirmwareVersions` 里拼出 `` `${MIN_FIRMWARE_VERSION}^` ``。`^` 表示「不低于」，所以 0.18.0 之后的版本都接受。
- 为什么是 0.18.0：文件传输依赖 `FileBeginPacket.offset`、`FileEndPacket.sha256` 和 `FileCapsRequest.streaming`（0.17.0 新增），握手依赖 `ResponsePacket.maxHandshakeFragmentBytes`（0.18.0 新增）。低于最低版本的固件不具备这些能力，App 在握手阶段就拒绝连接。
- 不兼容时：连接状态置 `ConnectionStatus.unsupported`，导航栏标签是「固件版本过低」。文件页横幅显示设备上报的版本号和需要达到的最低版本，发送按钮禁用。
- 升级要求：固件 0.17.0 改了卷头布局（version 2，见 [SD_STORAGE_PLAN.md](SD_STORAGE_PLAN.md) 5.3）。从低于 0.17.0 的固件升级后，**现有 SD 卡需要在 App 里格式化一次**，卡上原有文件会丢失。内部卷会在启动时自动重建。升级步骤见 [FIRMWARE_BUILD.md](FIRMWARE_BUILD.md)。
- 连接验证（VERIFY/PONG）另有版本检查 `supportsVerify`，固件低于 0.10.0 不发 VERIFY。最低版本已经是 0.18.0，这项检查只剩探针和旧版本兼容测试在用。单测在 `packetFunctions.test.ts`（`npm test`）。
