# 诊断日志（客户端与桌面端）

桌面端把 WebView、Rust 和（可选的）串口抓包写进同一行格式，目的是事后读一次完整的会话，而不是重跑一遍。`web/src/lib/diagnostics.ts` 与 `src-tauri/src/logging.rs` 是这套格式的两个实现。

固件 UART 一侧由 `tools/uart_capture.py` 逐行加宿主机时间戳，默认写入 `.debug/uart_latest.log`，格式与这里相同，前缀是 `[fw]`。`tools/merge_logs.py` 按时间合并两份文件。串口接线见 [SERIAL_DEBUG.md](SERIAL_DEBUG.md)。

## 行格式

```text
2026-12-11T10:15:02.134Z [ble s3] [info] connect device=<id>
2026-12-11T10:15:02.140Z [web s3 t2] [warn] transport: LINK_LOST
2026-12-11T10:15:02.141Z [web s3] [info] ble: link up mtu=247
2026-12-11T10:15:02.142Z [fw] I (1234) BLE: s=- conn=1 connected
2026-12-11T10:15:02.600Z [fw] I (1692) BLE_V3: s=3 Suite-2 AUTH accepted
```

| 段 | 含义 |
|---|---|
| 时间戳 | 宿主机时钟，ISO-8601 UTC，毫秒精度。板子重启只影响固件自己的 RTOS 计数，不影响这列。页面送来的时间戳会被 Rust 换成自己的，所以它决定不了行的排序 |
| `[ble s<n>]` | Rust 侧。`s<n>` 是这次连接的会话编号，没有活跃链路时不带 |
| `[web s<n> t<m>]` | WebView 侧。`s<n>` 同上，`t<m>` 是传输层实例编号（每次 `new TauriTransport()` 递增） |
| `[fw]` | 固件串口。时间戳由 `tools/uart_capture.py` 在收到整行时打上，板子的 RTOS 计数留在行内。AUTH 之后的第一方行带 `s=<id>`，其余不带 |
| `[info]` / `[warn]` / `[error]` | 级别。`error` 表示功能已经失败，`warn` 表示需要看一眼 |
| `tag: message` | 来源模块与事件。字段跟在后面，形如 `mtu=247` |

一行一个事件。换行、回车、ESC 及其余所有控制字符在落盘和打印前都被转义，页面写不出第二条记录，也不能改写终端。

## 会话编号

`ble_connect` 在 Rust 侧分配 `s<n>`，通过 `ConnectedDevice.sessionId` 交给前端，`ble-notification` 与 `ble-disconnected` 事件的 payload 也带着它。前端不自己计数，所以 Vite 热更新不会让两端错位。

连接失败时拿不到编号：Rust 只在成功返回值里给。要串起一次失败的尝试，用设备标识：

```bash
grep "device=<id>" .debug/latest.log
```

Rust 的 `connect device=<id>` 与前端的 `connect started device=<id>` 用同一个值。失败尝试也会消耗一个编号，所以日志里 `s<n>` 缺号本身表示有一次失败的连接。

### 设备标识与 MAC

`device=<id>` 是 btleplug 的设备标识，不保证等于 GATT 读到的 MAC。Linux 上它是 BlueZ 的 object path（形如 `{"object_path":"/org/bluez/hci0/dev_..."}`），Windows 上是冒号分隔的十六进制地址（形如 `AA:BB:CC:DD:EE:FF`）。两端只把它当作关联键，格式不保证稳定，所以按设备过滤时用从日志里复制的完整值：

```bash
# 用从日志复制的完整 device= 值，不要自己拼 MAC
grep -F 'device={"object_path":"/org/bluez/hci0/dev_' .debug/latest.log
```

连接成功并读完 MAC 特征之后，Rust 在 `connected to ...` 行加 `mac=<mac>`，那才是 GATT 读到的设备地址：

```text
[ble s3] [info] connected to {"object_path":"..."} mac=<mac> (target ATT MTU 517, ...)
```

`<mac>` 是 MAC 特征的 6 个字节按小写十六进制拼接，没有分隔符，和前端 `ConnectedDevice.macAddress` 是同一个值。旧日志没有 `mac=`，按 `device=` 关联的写法不变。

固件不分配编号。AUTH 包带着 `DataPacket.clientSessionId`（见 [PROTOCOL.md](PROTOCOL.md)），固件把它写进本连接后续第一方日志行的 `s=`。规则如下：

- 连接建立到 AUTH 之间是 `s=-`。客户端没提供也是 `s=-`。
- 断开行保留编号，之后回到 `s=-`。所以一条断链能归到会话。
- 只有 `BLE`、`BLE_TASK`、`BLE_AUTH`、`BLE_V2`、`BLE_V3`、`MSC_SPIKE` 六个 tag 带这个前缀。NimBLE 自己的行（`NimBLE`、`host` 等）不带。
- 旧固件整段没有 `s=`，旧客户端不发这个字段。三层同号只在两端都升级后成立。

按会话过滤三层日志：

```bash
.venv/bin/python tools/merge_logs.py | grep -E '\[(ble|web) s3\]|s=3 '
```

## 落盘位置

调试构建默认开启。每行同时写 stdout 和仓库根目录的 `.debug/latest.log`。进程启动时，已存在的 `latest.log` 先改名为 `prev.log`，然后新建一个空的 `latest.log`：一次应用运行对应一个文件，日志里的 `s<n>` 不会跨运行重复。单次运行仍会在写满 5 MiB 时轮转到 `prev.log`。

- `.debug/` 已在 `.gitignore` 里，不要提交。
- `prev.log` 只保留一份，可能是上一次启动，也可能是本次启动的上一段。要长期保留某次运行的日志，运行前先复制一份 `.debug/latest.log`。
- 改名失败时（例如同一个工作目录里开了两个实例，后启动的拿到的是正在被占用的文件），启动时打印一条 `warning: cannot move the previous log aside`，然后追加写。此时 `latest.log` 里有多次运行的 `s<n>`，过滤会话号前先看有没有这条警告。
- 文件不缓冲：`tail -f .debug/latest.log` 能实时看到新行。改成正缓冲的代价是这条用法失效。
- 运行 `src-tauri` 时工作目录通常是 `src-tauri/`，`logging.rs` 会向上找到同时含 `src-tauri/` 与 `web/` 的目录作为仓库根。

串口抓包默认写到 `.debug/uart_latest.log`，每次启动覆盖。单文件写满 5 MiB 时改名为 `.debug/uart_prev.log`，再开新文件继续写（见 [SERIAL_DEBUG.md](SERIAL_DEBUG.md)）。

## 合并串口抓包

先运行 `tools/uart_capture.py`，再运行客户端，然后把两边按时间合并：

```bash
.venv/bin/python tools/merge_logs.py
```

默认读取 `.debug/latest.log` 与 `.debug/uart_latest.log`，`--host`、`--uart`、`--out` 可改路径。抓包轮转过时前半段在 `.debug/uart_prev.log`，合并前先按 [SERIAL_DEBUG.md](SERIAL_DEBUG.md) 的合并一节把两段接起来。两边时间范围不重叠时，脚本在 stderr 警告：这多半是两次不同的运行，合并出来的顺序没有意义。USB 转串口芯片会缓冲字节，两行相差约 5 ms 以内时顺序可能相反。判断因果时用会话编号与协议序号，不要只看毫秒末位。

## 环境变量

| 变量 | 作用 |
|---|---|
| `TOOTHBRUSH_LOG_FILE=1` | 发布构建也写文件。默认只有调试构建写 |
| `TOOTHBRUSH_DEBUG_DIR=<路径>` | 改落盘目录，不使用 `<仓库根>/.debug/` |
| `TOOTHBRUSH_LOG_NOTIFY=1` | 打开逐条通知日志。默认关闭，见下文 |

三个变量都在进程启动时读一次，运行中改变无效。

## 通知日志默认关闭

`notify uuid=<uuid> len=<n>` 每个 BLE 通知一行，打开后只记长度，不记载荷（载荷是用户输入）。文件传输每秒产生几十条，是唯一随协议流量增长的日志量：1 MB 文件约 4600 行，连续传输约 15 分钟写满 5 MiB 并轮转。所以它默认关闭，排查「通知到底到没到」时再用 `TOOTHBRUSH_LOG_NOTIFY=1` 打开。

## 字段白名单

只有下列名字能进字段位。其余键、对象、`Uint8Array` 一律丢弃，所以页面没法把密钥材料或输入明文塞进日志。

`len`、`index`、`count`、`mtu`、`caps`、`label`、`reason`、`step`、`device`、`active_listeners`、`expected_session`、`actual_session`

`label` 只放配对标签这类公开值，`reason` 会被折叠空白并截断到 120 字符，`device` 是 btleplug 的设备标识（Linux 上是 BlueZ object path，Windows 上是冒号分隔的十六进制地址，不保证等于 GATT 读到的 MAC，GATT 读到的地址见上文的 `mac=`）。这些值会出现在一份常常被贴进工单或对话的文件里，贴出去之前自己判断一下。

## 复制诊断

桌面版导航栏的「复制诊断」把 WebView 环形缓冲里最后 200 行放到剪贴板，用于把一段日志粘进工单。缓冲收生命周期事件，也收镜像进来的 `console.warn` / `console.error` 行，未捕获异常走后者。`console.log` 不进缓冲，它只在 `localStorage.debugLog=1` 时转发，放进来会把 200 行冲掉。只包含 `[web ...]` 行：Rust 与串口的行在 `.debug/latest.log` 和 `.debug/uart_latest.log`，菜单项拿不到。

复制前每行重新过一遍字段白名单，不直接复用写入时的字符串。同一套规则在 `web/src/lib/diagnostics.ts`：新增字段必须先进 `DIAG_FIELD_NAMES`，否则日志与复制都拿不到它。环形缓冲为空、或 WebView 拒绝写剪贴板时，菜单项原地报错，不写空文本、不弹错误。

写剪贴板走两条路。先试 `navigator.clipboard.writeText`，它要求 Async Clipboard API 和安全上下文。打包版加载 `tauri://localhost`，wry 在 `wry-*/src/webkitgtk/web_context.rs` 把该 scheme 注册为 secure，页面因此是安全上下文。较老的 WebKitGTK 没有这个 API。没有用户手势时调用也会被拒。这两种情况退回隐藏 textarea 加 `document.execCommand("copy")`。两条都失败，菜单项才报「剪贴板不可用」。两条路径在 WebKitGTK 2.54 上实测通过。改动这段后在桌面版手点一次确认，单测里的 `document` 是 stub，覆盖不到真实 WebView。

## 运行时不变量

这两条不是普通日志，是「代码不该进入的状态」的自报。看到它们说明有 bug，不是环境问题。

| 行 | 含义 | 先查什么 |
|---|---|---|
| `INVARIANT_VIOLATION ... active_listeners=2` | 同时存在两个传输实例或两套监听器，每个通知会被处理两遍 | 意外断连后旧实例有没有释放。`[ble s1] link lost; notifying the frontend` 之后的下一次连接是否只建了一个实例 |
| `STALE_EVENT_DROPPED ... expected_session / actual_session` | 收到了属于上一个会话的事件，已丢弃 | 正常情况下不该出现。出现说明 Rust 侧或前端漏了会话切换，`actual_session` 指的是已被替换的旧链路 |

监听器计数器是模块级的：Vite 热更新会把它清零，而旧监听器仍留在 Tauri 侧。开发时这类泄漏看不见，要重启窗口复现。

## 日志里不该出现什么

- 私钥、身份种子、AES 会话密钥：任何情况下都不打印。ECDH 共享密钥与会话盐默认也不打印，只有打开 menuconfig 的 `CONFIG_TOOTHPASTE_LOG_UNSAFE_CRYPTO_SECRETS` 才会出现；打开后产生的日志不能外传。
- 用户输入明文：`notify` 只记长度，`console.log` 只在 `debugLog=1` 时转发，输入路径的逐键日志已删除。固件的 `KEYBOARD` / `KEYCODE` 日志只留长度与 `slow` 标志，`FILE_BEGIN` 只留 `id`、文件名长度与文件大小。
- 载荷十六进制：旧格式打印整包，既泄漏明文又拖慢吞吐，已删除。

`[failure]` 行带失败分类与 `step`（见 `web/src/services/connection/failure.ts`），`step` 能唯一对应到代码分支，用它定位，不要靠文案。

## 断链的两条路径

- 用户主动断开：WebView 在清理会话作用域之前写 `[web s<n>] ... link closed on request`。这条生命周期行带会话号，能和三层的其余行一起过滤。只有开过链路才写：设备选择阶段那个已扫描但未连接的 transport，以及握手失败横幅上根本没有 transport 的情况，只写 `disconnect requested`。
- 意外断链：Rust 写 `[ble s<n>] link lost; notifying the frontend`，WebView 收到事件后写 `[web s<n>] ... LINK_LOST`。两条都带会话号。

`ble_disconnect` 的 Rust 命令参数是 `expectedSessionId`（必填）：只有当前会话号等于它时才关闭，旧 transport 迟到的断开不会关掉新链路。前端没有会话号（只扫描过，或连接在拿到编号前失败）时不调用它；下一次 `ble_connect` 会清理遗留状态。命令层不接受“关掉当前链路”的无参调用，清理只发生在 `ble_connect` 自己内部。

## 断链后的失败提示

失败发生时，导航栏先显示失败分类和 `step`。链路随即断开时，`failure` 会被清掉，但同一份归因会保留成「上次连接失败」条：分类文案、`step`、以及失败所在设备的名称。

- 断链状态下只给「重新连接」和「关闭」。重试验证需要活链路，重新配对也要先连上，所以都不出现。
- 新的一次连接开始时清掉，避免把上一台设备的失败带到新设备。
- 链路进入 `ready` 后清掉。用户点「关闭」也清掉。
- 主动断开且之前没有失败时不显示。

`[failure]` 行仍在失败发生处只写一次，保留和清除不再写日志。判断界面为什么显示「上次连接失败」，看 `.debug/latest.log` 里最后一条 `[failure]` 与之后的 `link lost`。规则实现在 `web/src/services/connection/lastFailure.ts`。
