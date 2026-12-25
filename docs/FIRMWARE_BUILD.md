# 手工编译固件指南

固件在 `firmware/`，是 ESP-IDF 工程。变体系统与 Kconfig 选项见 [FIRMWARE.md](FIRMWARE.md)，串口调试见 [SERIAL_DEBUG.md](SERIAL_DEBUG.md)。

> 2026-11-22 在 ESP32-S3 SuperMini（4 MB flash + 2 MB quad PSRAM，见 [ESP32-S3-SuperMini.md](ESP32-S3-SuperMini.md)）上按本文步骤编译成功，2026-11-25 完整走了一遍烧录流程。当时用的 ESP-IDF 版本是 5.5.4。

## 编译方式是怎么回事

构建用 ESP-IDF，Arduino 以组件形式参与编译（`firmware/main/idf_component.yml` 声明了 `espressif/arduino-esp32`）。配置由一组 `sdkconfig.defaults.*` 文件表达；`firmware/sdkconfig` 是一份被跟踪的本地快照，不是配置来源（见 [FIRMWARE.md](FIRMWARE.md)「构建变体」）。

编译一个变体，就是把基线文件和该变体的 defaults 文件按顺序传给 `idf.py`。文件用分号连接。后面的文件覆盖前面的同名选项。

SuperMini 依次叠加三个 defaults 文件：

| 顺序 | 文件 | 加进来的设置 |
|---|---|---|
| 1 | `sdkconfig.defaults` | 基线：目标芯片 esp32s3、NimBLE 蓝牙、CPU 240 MHz、octal PSRAM |
| 2 | `sdkconfig.defaults.4mb_mbedtls_led48` | 4 MB flash（QIO、80 MHz）、软件加密、WS2812 接 GPIO 48 |
| 3 | `sdkconfig.defaults.4mb_mbedtls_led48_msc` | quad PSRAM、USB MSC 存储分区、分区表 `partitions_4mb_storage.csv`、BLE MTU 517 |

第三个文件只给 SuperMini 用。SuperMini 的 PSRAM 是 2 MB quad，基线假设的是 octal，必须覆盖。这个文件也关掉了 `IGNORE_NOTFOUND`：PSRAM 缺失时固件直接启动失败，不会悄悄降级。

三个文件一起编出的固件：1.5 MB 应用分区 + 2.4 MB FAT 存储分区（来源 `firmware/partitions_4mb_storage.csv`）。

## 准备环境

1. 安装 ESP-IDF 5.5 或更高（官方安装指南：https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/ ）。装在哪个目录都行。
2. 每个新终端先激活环境。激活脚本要知道两个位置：IDF 源码（`IDF_PATH`）和工具链（`IDF_TOOLS_PATH`，默认 `~/.espressif`）。

   Linux/macOS 默认安装的激活方式：

   ```bash
   . $HOME/esp/esp-idf/export.sh
   ```

   路径按实际安装位置替换。Windows 安装器用户从开始菜单打开 "ESP-IDF CMD"，环境已自动激活。

   如果安装器把工具链放在别处（home 分区空间小、多版本共存时常见），先设好这两个变量再激活，路径按实际安装位置替换：

   ```bash
   export IDF_PATH=<你的 esp-idf 目录>
   export IDF_TOOLS_PATH=<你的 ESP-IDF 工具链目录>   # 默认 $HOME/.espressif
   . "$IDF_PATH/export.sh"
   ```

   确认方式：`echo $IDF_PATH` 指向的目录里应有 `export.sh`，`echo $IDF_TOOLS_PATH` 指向的目录里应有 `python_env/` 与 `tools/`。两者都设好再跑 `idf.py`，否则同一条命令会找不到工具链。

3. 确认版本：

   ```bash
   idf.py --version
   ```

   输出应为 `ESP-IDF v5.5.x`。低于 5.5 时，`sdkconfig.defaults` 的选项可能不兼容（来源 `docs/FIRMWARE.md` 环境要求一节）。

   常见报错：`ESP-IDF Python virtual environment ".../python_env/idf5.5_py3.X_env" not found`。激活脚本按当前系统 Python 版本拼环境目录名，系统 Python 升级后旧目录名对不上。在 `IDF_TOOLS_PATH` 指向的目录里重新运行 ESP-IDF 的 `install.sh` 重建环境即可。

4. 克隆仓库后拉子模块：

   ```bash
   git submodule update --init --recursive
   ```

   `firmware/components/esp-cryptoauthlib` 是 git 子模块（声明在根目录 `.gitmodules`），普通 clone 不带下来。用 `idf.py add-dependency "espressif/esp-cryptoauthlib"` 从组件仓库补拉也能编过，但子模块锁定的是特定 git 提交，组件仓库给的是发布版本，两者不对应。

不需要装 protoc 和 nanopb。固件侧 protobuf 代码已提交在 `firmware/components/toothPacket/`。只有改 `shared/toothpacket.proto` 时才重新生成，见 [FIRMWARE.md](FIRMWARE.md)。

首次构建需要联网。组件管理器按 `firmware/dependencies.lock` 下载 32 个依赖（含 arduino-esp32 3.3.6、esp_tinyusb），存到 `firmware/managed_components/`。该目录不入库。

## 编译 ToothBridge 定制板固件（ATECC SD）

[ToothBridge 定制板](../hardware/ToothBridge/)有 16 MB 和 8 MB 两个 flash 版本：`ESP32-S3-WROOM-1-N16R8`（16 MB flash）和 `N8R8`（8 MB flash），两者都是 8 MB octal PSRAM + ATECC608B + TF-123 microSD。默认变体分别为 `16MB_ATECC_SD` 和 `8MB_ATECC_SD`，在对应的 `*_mbedtls_sd` 布局和 SD 引脚之上关闭软件加密、启用 ATECC608B 路径和 suite 2 身份包装。每个 16 MB 构建都有对应的 8 MB 构建，文件名只把 `16mb` 换成 `8mb`。

16 MB 版：

```bash
cd firmware
idf.py -B build_16mb_atecc_sd \
  -D SDKCONFIG=sdkconfig_16mb_atecc_sd \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_atecc_sd" \
  build
```

8 MB 版：

```bash
idf.py -B build_8mb_atecc_sd \
  -D SDKCONFIG=sdkconfig_8mb_atecc_sd \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.8mb_mbedtls_sd;sdkconfig.defaults.8mb_atecc_sd" \
  build
```

烧录前先按 [ATECC_TEST.md](ATECC_TEST.md) 用 `tools/atecc_provision` 配置并锁定 ATECC608B。配置区未锁的芯片无法启动 ATECC 固件：固件在 RNG 自检处停止，红灯常亮，不枚举 HID，也不广播 BLE。要只读查看未配置芯片，先刷带 `TOOTHPASTE_ATECC_DIAG` 的构建；诊断会在 RNG 自检之前打印配置区、锁定状态和两次随机数结果。16 MB 版使用 `partitions_16mb_storage.csv`，8 MB 版使用 `partitions_8mb_storage.csv`；应用偏移都是 `0x10000`。

## 编译 SuperMini 固件

在 `firmware/` 目录执行：

```bash
idf.py -B build_supermini \
  -D SDKCONFIG=sdkconfig_supermini \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.4mb_mbedtls_led48;sdkconfig.defaults.4mb_mbedtls_led48_msc" \
  build
```

三个参数的作用：

| 参数 | 作用 |
|---|---|
| `-B build_supermini` | 产物放独立目录。`firmware/build*/` 都被 gitignore，不同变体互不覆盖 |
| `-D SDKCONFIG=sdkconfig_supermini` | 生成的完整配置写到这个独立文件。不传的话 idf.py 会改写被跟踪的 `firmware/sdkconfig`（那是 8 MB 板的本机快照，与这里的三个 defaults 冲突） |
| `-D SDKCONFIG_DEFAULTS=…` | 上一节的三个 defaults 文件 |

首次编译要编完整个 IDF 和 Arduino 组件，耗时几分钟到十几分钟，取决于机器。构建成功后产物在 `build_supermini/`：

- `ToothBridge.bin`：应用固件
- `bootloader/bootloader.bin`、`partition_table/partition-table.bin`：烧录时 idf.py 一并写入

日志里的 `NOTICE: Processing 32 dependencies` 是组件管理器在核对依赖版本，不是错误。

## 烧录

固件正常运行时，原生 USB 被 HID 键盘和 MSC U 盘占用，没有串口接口。`idf.py` 无法让芯片自动复位进下载模式，所以烧录分三步：先按键进下载模式，再烧录，最后复位运行。

### 第 1 步：让芯片进入下载模式

按住 BOOT 键不放，短按一下 RESET 键，然后松开 BOOT。板子全程不用拔线。

进入成功的标志：芯片以 ROM bootloader 枚举出调试单元和串口。

| 系统 | 下载模式串口 | 怎么确认 |
|---|---|---|
| Linux | `/dev/ttyACM*` | `ls /dev/ttyACM*`；当前用户需在 `dialout` 组 |
| Windows | `COMx` | 设备管理器 → 端口列表 |
| macOS | `/dev/cu.usbmodem*` | `ls /dev/cu.usbmodem*` |

Linux 上还可以看 `lsusb`：下载模式出现 `Espressif USB JTAG/serial debug unit`（芯片固化的身份）。固件正常运行时它不是这个样子，见「烧完怎么确认」。

若端口始终不出现：先插 USB 再按住 BOOT 短按 RESET 重试（来源 [ESP32-S3-SuperMini.md](ESP32-S3-SuperMini.md)「刷机救砖」一节）。

### 第 2 步：烧录

仍在 `firmware/` 目录执行：

```bash
idf.py -B build_supermini -p /dev/ttyACM0 flash   # 端口按实际情况替换
```

`-D` 参数已缓存在构建目录的 CMakeCache 里，后续 flash 可以省略。删掉构建目录后重新构建时，要重新带上完整命令。

烧录约半分钟。esptool 写入三块内容并逐块校验：bootloader（0x0）、分区表（0x8000）、应用（0x10000）。应用约 0.78 MB，应用分区容量 1.5 MB。

不想精确把握按键时机的话，先运行一个等待端口的循环，再去做按键动作：

```bash
while [ -z "$port" ]; do port=$(ls /dev/ttyACM* 2>/dev/null | head -1); sleep 1; done
idf.py -B build_supermini -p "$port" flash
```

### 第 3 步：复位运行

烧录结束的自动复位可能仍停在下载模式（2026-11-25 实测发生过：设备停在 `Espressif USB JTAG/serial debug unit`，不跑固件）。这些软件手段都无效：`esptool run --after hard_reset` 复位后芯片又弹回下载模式，`--after no_reset` 的 stub 跳转也不行（经 USB 线的 RTS/DTR 复位只会把芯片重新拉进下载模式）。只有物理操作能退出：

- 按一下 RESET 键；
- 或者把板子 USB 拔掉重插（不用按板子上的键，同样有效）。

烧录纪律的完整版见 `.agents/skills/esp32-flashing/SKILL.md`。

运行成功的标志见下一节。

### 不用 idf.py 时

`build_supermini/flasher_args.json` 记录了烧录布局：bootloader 在 0x0，分区表在 0x8000，应用在 0x10000（与 `partitions_4mb_storage.csv` 一致）。芯片已在下载模式时，在 `build_supermini/` 目录执行等价的 esptool 命令：

```bash
esptool --chip esp32s3 -p <端口> -b 460800 \
  --before default_reset --after hard_reset \
  write_flash --flash_mode dio --flash_freq 80m --flash_size 4MB \
  0x0 bootloader/bootloader.bin \
  0x8000 partition_table/partition-table.bin \
  0x10000 ToothBridge.bin
```

## 烧完怎么确认

日志不走原生 USB。要看串口日志，需接 USB 转串口适配器到 UART0（GPIO43/44，115200 8N1），接法和验证步骤见 [SERIAL_DEBUG.md](SERIAL_DEBUG.md)。

最快的确认方式是看板载 RGB LED（GPIO 48）：

| 颜色 | 含义 |
|---|---|
| 橙 | 正常启动，广播中等待连接 |
| 红常亮约 3 秒 | 处理出错，之后自动回到橙 |

完整状态表见 [FIRMWARE.md](FIRMWARE.md)。不想看灯的话，用命令确认（Linux，2026-11-25 实测命令）：

```bash
lsusb | grep -i cafe
# 应出现 ToothBridge Receiver。cafe:0001 是固件自定义的 USB 身份，
# 来自 TinyUSB 描述符，与板卡硬件无关，换固件就可能变。
ls /dev/hidraw*      # 应出现若干 hidraw 设备（HID 键盘功能）
grep TOOTHBRIDGE /proc/mounts   # U 盘应挂载，选项含 ro（固件以只读方式暴露 MSC 卷）
```

首次开机时，mscSpike 组件会把 storage 分区格式化为 FAT（来源 `partitions_4mb_storage.csv` 头部注释），之后插到电脑上才会出现这个 U 盘。

## 编其他变体

把命令里的 defaults 文件和两个文件名换成对应变体即可，`-B` 目录名也换新。可选变体表见 [FIRMWARE.md](FIRMWARE.md)。

ToothBridge 定制板的软件加密 SD 变体用 `16mb_mbedtls_sd`（8 MB 版把 `16mb` 换成 `8mb`），分区表是 `partitions_16mb_storage.csv`（8 MB 版 `partitions_8mb_storage.csv`）：

```bash
idf.py -B build_16mb_sd \
  -D SDKCONFIG=sdkconfig_16mb_sd \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd" \
  build
```

SD 引脚写在对应的 `sdkconfig.defaults.*_mbedtls_sd` 里。换板时改那个文件，不要改代码。接线和 strapping 评审见 [HARDWARE_SD.md](HARDWARE_SD.md)。第一次使用前卡上没有本设备的卷，固件不会自动格式化：插卡后打开 App 的文件页，确认后点「格式化 SD 卡」。台架也可以临时加 `CONFIG_TOOTHBRIDGE_SD_FORMAT_ON_BOOT=y` 建卷（会清卡），但发布固件不要带这个选项。

这个变体把 `CONFIG_LOG_MAXIMUM_LEVEL` 固定成 INFO，覆盖基线的 VERBOSE。原因有两个：SDMMC 驱动在 VERBOSE 下每 4 KB 打约 30 行，32 GB 卡的格式化会从 24 秒拖到几十秒；更严重的是套件 2 握手期间 UART 被日志占满，NimBLE 通知缓冲区分配失败（`BLE_INIT: Malloc failed`、GATT rc=6），BOARD_SIG 分片丢失，握手直接失败。不要为了调试把这个变体改回 VERBOSE 再做连接测试。

### 加固变体

这些加固变体只在部署时使用，不进入 Release。下面的命令以 16 MB 板为例；8 MB 板把 `16mb` 换成 `8mb`，分区表是 `partitions_8mb_storage.csv` / `partitions_8mb_storage_flashenc.csv`。完整步骤和恢复办法见 [STORAGE_PROVISIONING.md](STORAGE_PROVISIONING.md)。

用 eFuse HMAC 保护主密钥：

```bash
idf.py -B build_16mb_sd_efuse \
  -D SDKCONFIG=sdkconfig_16mb_sd_efuse \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_mbedtls_sd_efuse" \
  build
```

烧录固件前先烧 eFuse 密钥。没有密钥时固件不挂载任何卷。

用 flash encryption 加密 `storage` 分区：

```bash
idf.py -B build_16mb_sd_flashenc \
  -D SDKCONFIG=sdkconfig_16mb_sd_flashenc \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_mbedtls_sd_flashenc" \
  build
```

推荐的软件加密部署组合再把 eFuse 主密钥叠上：

```bash
idf.py -B build_16mb_sd_flashenc_efuse \
  -D SDKCONFIG=sdkconfig_16mb_sd_flashenc_efuse \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_mbedtls_sd_flashenc;sdkconfig.defaults.16mb_mbedtls_sd_efuse" \
  build
```

release 模式变体再把 NVS 加密打开，并把 flash encryption 切到 release 模式：

```bash
idf.py -B build_16mb_sd_flashenc_release \
  -D SDKCONFIG=sdkconfig_16mb_sd_flashenc_release \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_mbedtls_sd_flashenc;sdkconfig.defaults.16mb_mbedtls_sd_flashenc_release" \
  build
```

ToothBridge 定制板的最高防护组合保留 ATECC608B 路径，在 `*_mbedtls_sd` 后先叠 `*_atecc_sd`，再叠 flashenc 和 efuse：

```bash
idf.py -B build_16mb_atecc_sd_flashenc_efuse \
  -D SDKCONFIG=sdkconfig_16mb_atecc_sd_flashenc_efuse \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_atecc_sd;sdkconfig.defaults.16mb_mbedtls_sd_flashenc;sdkconfig.defaults.16mb_mbedtls_sd_efuse" \
  build
```

8 MB 板把命令里的 `16mb` 换成 `8mb`，对应 CI 里的 `8MB_ATECC_SD_FLASHENC_EFUSE` 和 `16MB_ATECC_SD_FLASHENC_EFUSE`。`*_atecc_sd` 必须排在 `*_mbedtls_sd` 后面，否则 `*_mbedtls_sd` 会把软件加密重新打开。这个组合同样先烧 eFuse HMAC 密钥并锁定 ATECC608B 配置区，否则启动在 RNG 自检或主密钥阶段失败。

这个变体的 bootloader 超过 0x8000，分区表偏移是 0x9000，nvs 从 0x10000 开始，app 从 0x20000 开始（8 MB 和 16 MB 相同）。用 `idf.py -p <端口> flash` 烧录，不要套用其他变体的合并命令。第一次启动时 bootloader 生成 flash encryption 密钥并加密标记过的分区，期间不要断电。development 模式可以反复调试，release 模式不可逆，切换前先读完 [STORAGE_PROVISIONING.md](STORAGE_PROVISIONING.md)。

`*_flashenc` 变体显式设置 `CONFIG_NVS_ENCRYPTION=n`。IDF 在 flash encryption 开启时默认打开 NVS 加密，但分区表没有 `nvs_keys` 分区，`nvs_flash_init()` 会返回 `ESP_ERR_INVALID_ARG`，配对和设备名都写不进去。`*_flashenc_release` 变体改用 HMAC 方案（`CONFIG_NVS_SEC_KEY_PROTECT_USING_HMAC=y`，`CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID=3`），它要求 `BLOCK_KEY0` 先烧好存储主密钥，`BLOCK_KEY3` 留给 NVS。详见 [STORAGE_PROVISIONING.md](STORAGE_PROVISIONING.md)「NVS 与配对」。

分区表把 NVS 从 0x9000 移到 0x10000，旧配对身份不在新分区里，第一次启动后需要重新配对。换掉主密钥来源（NVS 与 eFuse 互换）会让设备改用另一把主密钥，NVS 密钥源下 NVS 分区移到 0x10000 也一样，旧 SD 卡需要格式化。从 eFuse 变体切到 flashenc + eFuse 时主密钥不变，卡可以继续用。`main.cpp` 会在 NVS 返回 `NO_FREE_PAGES` / `NEW_VERSION_FOUND` 时擦除并重试。这次擦除同样会丢 NVS 里的主密钥。

已经开启 flash encryption 的板子不能直接写明文镜像。development 模式下用 `idf.py ... encrypted-flash`，或进下载模式后执行：

```bash
cd build_16mb_sd_flashenc
python -m esptool --chip esp32s3 --port <端口> -b 460800 \
  --before no_reset --after no_reset write_flash --encrypt @flash_args
```

## 打发布包并签名

Release 里发布的固件是一个 `.bin`：bootloader 在 0x0、分区表在 0x8000、应用在 0x10000。`idf.py build` 分别生成这三部分，再用 esptool 合并成一个文件：

```bash
python -m esptool --chip esp32s3 merge_bin \
  -o ToothBridgeFirmware_<变体>.bin \
  --flash_mode dio --flash_freq 80m --flash_size <4MB|8MB> \
  0x0     build_<变体>/bootloader/bootloader.bin \
  0x8000  build_<变体>/partition_table/partition-table.bin \
  0x10000 build_<变体>/ToothBridge.bin
```

变体名与 defaults 文件的对应关系见 [FIRMWARE.md](FIRMWARE.md) 的发布产物表。

合并后先检查布局，再签名：

```bash
python3 tools/check_firmware_layout.py --assets <目录>
.venv/bin/python tools/sign_firmware.py sign \
  --tag <tag> \
  --private-key <签名私钥文件> \
  --out-dir <目录> <目录>/ToothBridgeFirmware_*.bin
.venv/bin/python tools/sign_firmware.py verify <目录>
```

两个子命令默认使用 `web/src/services/firmware/firmwarePublicKey.json` 里的公钥。漏掉这个参数不会跳过验证，仍然按仓库里的公钥验。要检查别处的产物时，显式传 `--public-key`。

布局检查核对三件事：0x0 处必须是 ESP 镜像头；0x8000 处必须是分区表，否则说明这是没合并的应用镜像；文件大小必须装得进目标 flash。带存储分区的变体（8 MB / 16 MB ATECC SD、4 MB MSC）还会核对其分区表不重叠、不越界。

签名需要 `cryptography >= 50`（ML-DSA-65）。发行版自带的 `python3` 通常低于这个版本，导入 `mldsa` 时会报 `ImportError`。先建 venv：`python3 -m venv .venv && .venv/bin/pip install -r tools/firmware-signing-requirements.txt`，上面的签名与校验命令都用 `.venv/bin/python`。首次使用先生成密钥对：

```bash
.venv/bin/python tools/firmware_signing_key.py init \
  --private-key <仓库外的私钥文件> \
  --public-key web/src/services/firmware/firmwarePublicKey.json
```

私钥文件只存 32 字节 seed，权限 600，不要入库，也不要放进 `--out-dir`。公钥文件入库，指纹写入发布说明。私钥一旦丢失就只能换公钥：已发布版本的清单都通不过验证，用户必须更新应用。

正式发布由 `.github/workflows/firmware-release.yml` 完成，由 `fw-v*` tag 触发，分 build、sign、release 三个 job。sign job 从 `FIRMWARE_SIGNING_KEY` secret 读私钥，签完用内置公钥验一遍。release job 在上传前再验一遍。tag 构建前必须先配好这个 secret，否则会在 sign job 失败。`fw-v` 前缀与桌面端的 `app-v` 分开，两个 workflow 各自创建自己的 Release，不会抢同一个 Release 对象。

签名工具依赖分两套。`tools/firmware-signing-lock.txt` 给持有私钥的 sign job 用，写死精确版本。`tools/firmware-signing-requirements.txt` 给只做验证的环境用，只写下限版本，能继续收到安全修复。升级 lock 里的版本要单独评审。

签名只保护下载路径。ESP32-S3 的 ROM 只验 RSA-3072，不认识 ML-DSA 签名，所以设备被物理写入恶意 flash 后仍能启动。安全启动与 flash encryption 都没有启用。

## 自己编译的固件不需要签名

上面这套流程只用于发布 Release，不是刷固件的前提。自己编译的镜像有三种写入方式。

第一种用 `idf.py`：

```bash
idf.py -B build_4mb flash monitor
```

第二种是上文「不用 idf.py 时」那组 esptool 命令，按 bootloader、分区表、应用三块写入。固件本身不验证签名，自己编译的镜像和 Release 镜像在板子上行为相同。

第三种是网页端和桌面端的更新界面：先连接设备，再在「本地固件文件」一栏选合并后的 `.bin`，点「写入固件」。本地文件没有签名可验，所以这个入口不验证签名，只检查镜像头、分区表魔数、镜像声明的 flash 容量和文件大小。不合格的文件在写入前就被拒绝。它和 Release 镜像只能选一个，不会削弱 Release 镜像的签名验证，写入完成后自动清空。检查项见 [WEBAPP.md](WEBAPP.md)「自己编译的固件怎么刷」。

合并镜像、自己签名、自己验证的完整命令在上文「打发布包并签名」。需要确认「我发出去的和我刷的是同一份」时用这些命令。只给自己刷机则不需要签名，也不需要密钥。

## 常见问题

**生成的 `sdkconfig_supermini` 会不会进 git？** 不会。根 `.gitignore` 排除了 `firmware/sdkconfig_*` 和 `firmware/build*/`。要改配置，改 `sdkconfig.defaults.*` 文件后重新构建，不要提交生成的完整配置。

**换板子了怎么办？** 先核对 flash 容量和 PSRAM 模式。SuperMini 是 4 MB flash + 2 MB quad PSRAM。对不上时换一组 defaults 文件，见上一节。

**想删掉重来？** 删 `build_supermini/` 和 `sdkconfig_supermini` 都安全，它们都是生成物。重新构建时带全 `-D` 参数。

**`idf.py monitor` 没有输出，还刷出 `waiting for download`？** 正常，别用 monitor 判断固件死活。实测（2026-11-25，ESP32-S3）：烧录后芯片本来就在 ROM 下载模式；esp-idf-monitor 连接时会主动复位目标（源码 `send_reset` 参数，默认开启），串口随之输出 `rst:0x15 (USB_UART_CHIP_RESET)` 和 `waiting for download`。经 USB 线触发的复位并不会让芯片跑进应用——它停在下载模式，直到物理按 RESET 或重新上电。另外固件日志走 UART0（GPIO43/44，115200），原生 USB 上没有控制台，monitor 里永远看不到应用日志。判断固件状态用「烧完怎么确认」一节的命令。
