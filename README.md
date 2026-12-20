# A7R5 固件构建与工具工程（当前版本：4.51）

面向 **Sony A7R V / ILCE-7RM5、指定官方 4.00 固件前像（可选附加官方 A7CR 2.01 供体）、macOS Apple Silicon** 的固件构建与相机维护脚本工程。

当前对外最新稳定主线版本为 **4.51**（已通过实机全功能验收，完整集成 **连续阶段曝光「自动 HDR 合成」61MP 3 核+NEON 极速流式引擎与横/竖屏自适应 OSD**、**自定义滤镜 100% 隔离原厂全部 12 种创意外观与 6 个原厂自定义外观（含历史 `R5TUNE.BIN` 自动刷新）**、**A7CR 2.01 → A7R V 4.00 AI Auto 自动主体识别**、**LA-EA5 A 口转接镜头视频 AF 解锁**、**实时曝光波形图 V2 + 「直方图水平线」独立菜单开关**、**6 档自定义照片纵横比 + 四种构图网格横竖屏自动跟随裁切**、**F01–F24 高清重绘菜单/取景图标 + 18 项原生字体拼接回放 MP 图标**，以及完整 **`4.34` 高稳画质基线**：`R5CUST6` 24 槽扩展色彩协议 + 固定 ST 高光基线 + 逐槽 Knee/YGain + AP 8 项质感预设、CP 零堆 Gamma 三点挂载与 4.76 上游实时 3D LUT 防闪烁、`R5TUNE` 128 满额自动淘汰、照片/视频/S&Q 全模式自定义滤镜与原厂创意外观双向无缝切换；亦支持 `--no-auto` 一键构建不含 Auto/DMM 改动的 `4.35` 纯 P0 安全恢复包），并提供一键构建固件、一键更新信任环境、一键启动 SSH、一键清理 `/tmp/jiritsu/` 残留以及 RAM Fastboot 快速脚本。

> **本项目仅限个人非商业研究使用，禁止商用。当前仅适配 macOS Apple Silicon，尚未适配 Windows、Linux 和 Intel Mac。** 用途限制适用于作者有权授权的原创内容；第三方代码继续遵循各自许可证，详见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)。

> **验证状态：** 4.51 已完成**离线全量回读校验与真机安装全功能验收**；未纳入主线的实验性固件模块归档于 [`a7r5-firmware-features/research/`](a7r5-firmware-features/research/README.md)。

---

## 目录

- [当前版本：4.51](#当前版本451)
- [快速脚本使用指南](#快速脚本使用指南)
- [环境准备与固定输入](#环境准备与固定输入)
- [存储卡升级与滤镜导入](#存储卡升级与滤镜导入)
- [工程结构](#工程结构)
- [离线测试与发布检查](#离线测试与发布检查)
- [交给 AI Agent 的完整提示词](#交给-ai-agent-的完整提示词)
- [参考项目、滤镜来源与许可](#参考项目滤镜来源与许可)

---

## 当前版本：4.51

4.51 从官方 4.00 升级包（及可选官方 A7CR 2.01 供体）和稳定版源码构建，在 4.40 基础上新增**连续阶段曝光「自动 HDR 合成」极速流式引擎与横/竖屏交互 OSD**，并完成**自定义滤镜对原厂全部创意外观及 6 个原厂自定义外观的 100% 色彩隔离**。

| 项目 | 说明与身份 |
|---|---|
| 目标机型与原厂基底 | Sony ILCE-7RM5 / A7R V，官方 **4.00** `BODYDATA.DAT`（754,525,608 字节，SHA-256 `51e1176a255a9a4b4782dfbcfa6c5f332b71173bdfe9ed2bcf4fca6bcbc6c2e2`）；启用 AI Auto 时附加官方 **A7CR 2.01** `BODYDATA.DAT` 供体（1,140,252,120 字节，SHA-256 `6f0e088e2aea121fcb6fc32bf57b225c68705939a284741d529d477f0ad90128`） |
| 4.51 核心能力 | **连续阶段曝光「自动 HDR 合成」**（阶段曝光设置第 4 项 `mkey=0x012a/apid=0x05ee`，用户槽 `0x07f1f068` 掉电记忆，四语 4 档：关/自然/增强/防重影；纯 C 零依赖 61MP 3 核+NEON+Loeffler 流式金字塔融合与 SIDB 即时回放注册；横/竖屏自适应 OSD 支持 MENU 切后台胶囊、S1 秒退透传、DELETE 取消与触控穿透）、**自定义滤镜全原厂外观 100% 隔离**（归一化全部非 `ST(0)`/`0xff` 底座并自动刷新历史 `R5TUNE.BIN` 非 ST 基准，隔离 12 种原厂外观与 6 个原厂自定义外观）、**A7CR 2.01 → A7R V 4.00 AI Auto 自动主体识别**、**LA-EA5 A 口视频 AF 解锁**、**实时曝光波形图 V2 + 「直方图水平线」独立开关**、**6 档自定义照片纵横比 + 四种构图网格横竖屏跟随裁切**、**F01–F24 高清重绘与 18 项原生字体回放 MP 图标**；完整保留 `4.34` 高稳画质基线 |
| 底层不变式 | `WBI3`（`nflasha5` 首扇区偏移 `0x3` 为 `0x33`）、`nflasha15` 修改 5 个文件（`appFw.so`、`libmpr.so`、2 个 `.uxc`、`default.nab`）、`nflasha8` 更新 `cpapp-b.bin` + `dmmcfg.bin`、`nflasha3` 更新 `AV-CAM.BIN` + `adam_app.bin`、`0800_appli/setting/DmmCfg.bin`（`--no-auto` 纯 P0 恢复包不修改 DMM/ADAM/`default.nab`） |
| 输出 `R5NATIVE.BIN` | 默认由 `stable-build/filters/` 编译为 58,976 字节（SHA-256：`c8777b689e9c37506abbee49a5dc3964d0000e37b27ef033625122eaf5b77e4f`）；亦可通过 `--filter-bin` 随包附带 `R5CUST6` 定制滤镜包 |
| 详细说明 | [`stable-build/PACKAGE-README.md`](a7r5-firmware-features/firmware-runtime/stable-build/PACKAGE-README.md) · [`自动 HDR 合成设计与实机验收说明`](docs/自动HDR合成设计与实机验收说明.md) · [`总体实施规划`](docs/自定义滤镜色彩还原极限组合研究与实施规划.md) |

---

## 快速脚本使用指南

仓库在 `scripts/`（以及 `a7r5-fastboot/`）提供了开箱即用的快速脚本，默认在仓库根目录执行。

### 1. 一键从原厂 4.00 构建 4.51 升级包

```sh
# 显式传入原厂 4.00 BODYDATA.DAT（与可选 A7CR 2.01 供体），并导出到指定新目录
./scripts/build_from_400.sh /path/to/4.00/BODYDATA.DAT --a7cr-dat /path/to/A7CR_2.01_BODYDATA.DAT -o ~/Desktop/a7r5-4.51

# 构建不含 AI Auto / DMM 改动的纯 P0 安全恢复包（4.35）
./scripts/build_from_400.sh /path/to/4.00/BODYDATA.DAT --no-auto --version-override 4.35 -o ~/Desktop/a7r5-4.35

# 随包附带自定义的 R5CUST6/v5 24 槽 R5NATIVE.BIN（例如人像/街拍定制包）
./scripts/build_from_400.sh /path/to/4.00/BODYDATA.DAT --filter-bin /path/to/R5NATIVE.BIN -o ~/Desktop/a7r5-4.51

# 若已将原厂 4.00 与 A7CR 2.01 放置于 a7r5-firmware-images/官方升级包/，可直接无参执行
./scripts/build_from_400.sh
```

统一入口始终构建当前稳定版，资源集中维护在 [`stable-build/`](a7r5-firmware-features/firmware-runtime/stable-build/README.md)。

脚本会自动完成环境自检、原厂 4.00 解包、稳定版双次编译、RSA 研究签名、736,841 帧回读与 `e2fsck -fn`，并核对输出 `BODYDATA.DAT` 与 `R5NATIVE.BIN` 的构建状态。

### 2. 一键更新研究签名信任环境（`scripts/trust_update/`）

用于将当前仓库的研究签名公钥写入相机更新器分区（`/dev/cnflasha1`，258 扇区 / 132,096 字节），使相机可校验并接纳由本项目研究私钥签名的自定义 `BODYDATA.DAT`。

默认**全自动**：进入服务通道先把机内 `/dev/cnflasha1` 只读转存到本机 `.local/trust-update-*/cnflasha1.img`（含 `.receipt.json` 摘要回执），再用这份刚取回的真实镜像现场计算写入计划并完成写入。**不再需要预先准备 `cnflasha1.img` 或 `prepared/engine/` 材料。**

- **双击 / 快捷入口**：`scripts/trust_update/一键更新信任环境.command`（默认使用 `kit` 全自动，零写入 `/tmp/jiritsu/`；也可命令行传入 `libjit` 切换：`scripts/trust_update/一键更新信任环境.command libjit`）
- **4.00 只读预检**：新 Mac 安装 Python 3 后，可从干净仓库使用同一个 `.command` 入口。预检只使用 Python 标准库和 macOS 自带的 USB 枚举，不需要 `.venv/`、`prepared/` 或 `.local/`。自动识别唯一接入的 `ILCE-7RM5` 和当前 USB 端口。固件版本请以相机菜单为准，预检会注明版本由用户提供。

```sh
# 实时预检，版本参数填相机菜单显示的值
./scripts/trust_update/一键更新信任环境.command --check-only --firmware-version 4.00

# 离线复查已有 ioreg plist，不枚举当前 USB
./scripts/trust_update/一键更新信任环境.command --check-only --firmware-version 4.00 --usb-snapshot /path/to/usb.plist
```

预检退出码 `0` 表示 USB 连接和所填版本符合预检条件，`1` 表示 USB 检测失败，`2` 表示版本未提供或不匹配。通过预检后，机内加载库、预加载状态和分区布局仍待核验。已有更新流程继续使用原有本机依赖。

```sh
# 全自动：转存 cnflasha1 → 现场计算写入计划 → 写入 → 双重校验 → 恢复普通 MSC（默认 kit）
.venv/bin/python -B scripts/trust_update/update_trust.py --engine kit
.venv/bin/python -B scripts/trust_update/update_trust.py --engine libjit

# 只转存镜像，不写入信任环境（结果在 .local/trust-update-*/cnflasha1.img）
.venv/bin/python -B scripts/trust_update/update_trust.py --capture-only

# 若转存中途因 USB 超时中断，可断点接续上次未完成目录（补下剩余分块并清理机内 RAM）
.venv/bin/python -B scripts/trust_update/update_trust.py --resume .local/trust-update-<时间>-<会话>

# 复用已有镜像离线现算计划（不再触发转存）；--no-capture 则改用 prepared/engine/ 既有材料
.venv/bin/python -B scripts/trust_update/update_trust.py --preimage .local/trust-update-*/cnflasha1.img
.venv/bin/python -B scripts/trust_update/update_trust.py --no-capture

# 若相机滞留在 0336 服务模式，仅发送 STOP 恢复为普通 MSC 模式
.venv/bin/python -B scripts/trust_update/update_trust.py --restore-only
```

脚本特性：

- **自动转存与断点接续**：机内把 `/dev/cnflasha1` 分 96 块（256 KiB，末块 192 KiB）只读取到 `/tmp_wbshd`，两次整分区读取摘要一致才成功；主机按 8 KiB 单次读接收全部 96 块（遇到 USB 超时中断时，可用 `--resume` 或直接重跑按提示断点接续补下剩余分块），合并为 `cnflasha1.img` 执行 `F_FULLFSYNC` 并重新读取整镜像复核。只有本机镜像完整落盘并复核后，才允许用本次转存模板清理机内 RAM 副本（清理回执与本机镜像摘要绑定，`deleted=96 directory_removed=1`）。
- **写入计划绑定真实前像**：自动模式下写入计划的前像就是刚转存的镜像。写入会话结束时，机内上报的整分区摘要必须等于计划候选 `candidate_sha256`——这等价于落盘分区与计划目标逐字节一致；不相等立即中止且不发送 STOP（保留现场）。若机内前像在两次会话之间被其它进程改动、但落盘结果仍与目标一致（差异只落在被整体覆盖的计划扇区内），会在 `result.json` 的 `preimage_drift` 中留下证据并给出警告，不误判为失败。
- **幂等**：先判定一号分区状态；若已是目标信任态（`already_updated`），只做转存与判定，不再写入，退出码仍为 `0`。
- **其余特性**：通过 macOS `ioreg` 动态识别任意 USB 端口、自动处理 `0336 -> STOP -> 0e0a` 预恢复、32 MiB 内存与 9 块计划扇区写入、机内整分区 SHA-256 与主机 9 块回读双重校验，并在完成后发送 `STOP` 恢复普通 MSC 模式。`kit` 引擎的转存、清理与信任写入全部走 `/tmp_wbshd/` 内存盘，**零写入 `/tmp/jiritsu/`**。执行设备操作时会申请本机 `sudo` 管理员权限，请保持相机供电稳定与 MSC 连接，切勿中途拔线。

失败语义：转存阶段失败时相机保留在 `0336` 现场、不自动 STOP（可执行 `--restore-only` 恢复）；转存成功但机内 RAM 清理失败时仍会 STOP 恢复普通 MSC，但本次运行不会继续写入信任环境。所有证据与 `result.json` 都保存在 `.local/trust-update-*/`。

### 3. 一键启动相机 SSH 服务（`scripts/ssh_start/`）

用于通过 USB 服务通道在相机内存中按需拉起 `sshd`（监听 `0.0.0.0:2222`，默认 `ttl=0` 直至关机），并在结束后自动恢复相机为普通 MSC 模式。程序（`.service`/`.session`/`.sftp`）与 `kit` 触发载荷均平铺于 `/tmp_wbshd/` 内存盘，`kit` 引擎实现**零写入 `/tmp/jiritsu/` 持久分区**。

- **双击 / 快捷入口**：`scripts/ssh_start/一键启动SSH.command`（默认 `libjit`；命令行可传参数切换：`scripts/ssh_start/一键启动SSH.command kit`）
- **命令行入口**：

```sh
# 4.00 只读预检，版本参数填相机菜单显示的值
./scripts/ssh_start/一键启动SSH.command --check-only --firmware-version 4.00

# 交互输入 8~128 位密码并一键启动 SSH（推荐 kit 或 libjit，不留明文密码）
.venv/bin/python -B scripts/ssh_start/start_ssh.py --engine kit
.venv/bin/python -B scripts/ssh_start/start_ssh.py --engine libjit

# 指定相机 IPv4 与限时（秒）直接生成免确认 ssh 登录命令
.venv/bin/python -B scripts/ssh_start/start_ssh.py --engine kit --ip 192.168.1.100 --ttl 3600
```

- **重复启动说明**：相机重启后可随时重新启动 SSH（会生成新公钥与新 `known_hosts`，请使用当次输出的新 `login_command`）。若相机未重启且原有 `sshd` 仍在运行，重复执行不会破坏现有会话（约 40 秒等待超时退出且不发送 `STOP`，相机停留在 `0336` 模式；随后执行 `.venv/bin/python -B scripts/trust_update/update_trust.py --restore-only` 或重启即可恢复普通 MSC）。
- 完成后终端会输出带专属 `known_hosts` 的完整 `/usr/bin/ssh ... -p 2222 root@CAMERA_IPV4` 登录命令；连上 SSH 后还可使用只读诊断脚本 [`scripts/ssh_start/dump_filter_diag.py`](scripts/ssh_start/dump_filter_diag.py) 抓取 `appFw.so` 滤镜状态。

### 4. 一键扫描与清理 `/tmp/jiritsu/` 残留（`scripts/clean_jiritsu/`）

相机 `/tmp/jiritsu` 挂载自持久化分区 `/dev/nflasha6`（FAT12 文件系统，根目录固定仅 512 个目录槽位）。若历史研究或失败任务留下的文件占满槽位，写入 `/tmp/jiritsu/`（含 `libjit` 必需的 `/tmp/jiritsu/libJit.so`）会报 `0x10000008`（断电重启不会清空该分区）。本工具通过 **`kit` + `/tmp_wbshd/` 内存盘**执行，可在槽位已满状态下直接运行并恢复普通 MSC。

- **双击 / 快捷入口**：`scripts/clean_jiritsu/一键清理Jiritsu.command`
- **命令行入口**：

```sh
# 4.00 只读预检，版本参数填相机菜单显示的值
./scripts/clean_jiritsu/一键清理Jiritsu.command --check-only --firmware-version 4.00

# 1) 只读扫描：枚举 /tmp/jiritsu/ 文件清单与 FAT12 槽位占用情况，不删除任何文件
.venv/bin/python -B scripts/clean_jiritsu/clean_jiritsu.py --scan-only

# 2) 一键白名单安全清理（仅删除匹配 libJit.so 或 a7r5-[jit-|ljssh-]<32hex>.* 的普通文件）
.venv/bin/python -B scripts/clean_jiritsu/clean_jiritsu.py

# 3) 若扫描清单中还有明确需要移除的其他单级研究残留文件名，可额外指定
.venv/bin/python -B scripts/clean_jiritsu/clean_jiritsu.py --extra-name 残留文件名
```

安全边界：原生载荷仅对普通文件（跳过所有目录与符号链接）执行精确白名单删除，**不会删除任何原厂系统文件、子目录或未匹配规则的文件**；每次执行前后完整文件列表与统计结果均保存在 `.local/clean-jiritsu-*/entries.json`。

### 5. RAM Fastboot 快速脚本（`a7r5-fastboot/`）

用于结合 RP2040-Zero 硬件触发 RAM Fastboot，进行分区只读采集与 SD 卡强制升级触发（详见 [`a7r5-fastboot/README.md`](a7r5-fastboot/README.md) 与 [`FASTBOOT操作与诊断总结.md`](a7r5-fastboot/FASTBOOT操作与诊断总结.md)）：

- `a7r5-fastboot/1_enter_fastboot.sh`：自动查找 RP2040（`0x2E8A`）串口并循环触发 RAM Fastboot 直至 USB 激活成功。
- `a7r5-fastboot/2_activate_usb.sh`：激活 Sony Fastboot USB 接口（`18d1:4ee0`）并读取分区表、SDM2 与 `nflasha2` 状态（支持 `--quick`）。
- `a7r5-fastboot/3_trigger_sd_update.sh`：受限写入 `nflasha2` 的 `/updater/mode5` 触发标志并重启进入 SD 卡强制升级流程。

### 6. 新 Mac 的只读设备预检

信任更新、SSH 和 Jiritsu 清理的 `.command`，以及 [USB 恢复](scripts/restore-usb.md)和上述三个 Fastboot 快捷脚本，都可把 `--check-only` 放在首位。预检使用 Python 3 标准库和 macOS USB 枚举，干净仓库即可运行。加 `--usb-snapshot /path/to/usb.plist` 可离线复查。USB 恢复及 Fastboot 预检只确认设备枚举，执行操作继续使用原有环境要求。

`--check-only` 通过只表示本机 USB 枚举符合预检条件。实际操作的安装要求如下。

| 操作 | 干净仓库外需要准备的材料 |
|---|---|
| 信任更新 | 项目 Python 环境、本机 `libusb` 与交叉编译工具链（`clang` / `ld.lld`）；机内 `cnflasha1` 由脚本自动转存，无需预置镜像（离线复用时可加 `--preimage`） |
| Jiritsu `--scan-only` 和清理 | 项目 Python 环境、本机 `libusb` 与交叉编译工具链（`clang` / `ld.lld`），不依赖 `prepared/engine/` |
| 启动 SSH | 项目 Python 环境、本机 `libusb` 与交叉编译工具链（`clang` / `ld.lld` / `openssl`）；通用 `libc-2.25.so` 与 `sftp-server.arm64` 已随仓库提供 |
| 恢复普通 USB | 项目 Python 环境和本机 `libusb`。PyUSB 源码随仓库提供 |
| 执行 Fastboot | 通用 `fastboot.bin`、`uart_boot.ino.uf2`、`pyserial` wheel 及 Apple Silicon `host/` USB 工具已随仓库提供（Intel Mac 需从 `native/` 编译） |

---

## 环境准备与固定输入

### 1. 宿主机工具链（macOS Apple Silicon）

安装 Xcode Command Line Tools 与 Homebrew 依赖：

```sh
xcode-select --install
brew install uv llvm lld e2fsprogs libusb
```

### 2. 初始化 Python 3.14 虚拟环境

在仓库根目录执行：

```sh
uv python install 3.14
A7R5_BUILD_PYTHON="$(uv python find 3.14)" sh scripts/bootstrap.sh
chmod 600 a7r5-dat-tool/keys/research-signing-private.pem
```

- `.venv/`：用于稳定版固件构建、快速设备脚本与离线测试。
- `a7r5-dat-tool/.venv/`：用于 DAT 解析、加解密与验签工具。

### 3. 准备固定输入

| 材料 | 默认位置 / 来源 | 要求 |
|---|---|---|
| 官方 4.00 `BODYDATA.DAT` | `a7r5-firmware-images/官方升级包/BODYDATA.DAT`（或构建时传入路径） | 754,525,608 字节，SHA-256 `51e1176a255a9a4b4782dfbcfa6c5f332b71173bdfe9ed2bcf4fca6bcbc6c2e2` |
| 一号明文分区前像（用于信任材料重建和独立对比） | `a7r5-firmware-images/标准固件_19项/明文分区_17项/cnflasha1.img` | 25,100,288 字节，SHA-256 `acf32d30dd883ed349738e66fb081e85e0d6a3c746f5e3ca169031e8d69ed731` |
| 目标 `libc` SDK 与 SFTP | `a7r5-exec/sdk/libc-2.25.so`、`a7r5-ssh/ssh-service/original-view/vendor/sftp-server.arm64` | 按 [`scripts/local-inputs.json`](scripts/local-inputs.json) 校验；SFTP 可用 `scripts/prepare_sftp.py` 从 Debian 包提取 |

---

## 存储卡升级与滤镜导入

1. 先通过 `scripts/trust_update/update_trust.py` 完成与当前研究公钥配对的更新器信任配置（推荐 `--engine kit` 或清理后用 `libjit`）。
2. 备份存储卡资料，确认相机电池电量充足（建议取下竖拍手柄）。
3. 将构建生成的 4.51 **`BODYDATA.DAT`** 复制到已格式化 SD 卡的**根目录**（不要放入 `DCIM`，不要修改文件名），安全弹出后插入相机 **SLOT1**。
4. 开机进入 `MENU → 设置 → 设置选项 → 版本 → 软件更新`，按屏幕提示确认并等待升级完成重启；升级过程中切勿断电或拔卡。
5. 固件升级完成后，将随包生成的 **`R5NATIVE.BIN`** 复制到 SD 卡（按 `look24` 模块说明进行冷启动导入），即可在机内创意外观自定义组中使用 24 槽滤镜（`sony-r5-colorlab/filters/` 亦收录了配套滤镜预设库与样张）。

---

## 工程结构

```text
.
├── scripts/
│   ├── build_from_400.sh           从官方 4.00 构建当前稳定版
│   ├── trust_update/               一键转存 cnflasha1 并更新研究签名信任环境（libjit / kit）
│   ├── ssh_start/                  一键启动相机 SSH 服务（libjit / kit）与只读诊断脚本
│   ├── clean_jiritsu/              一键扫描与白名单安全清理 /tmp/jiritsu/（kit）
│   ├── bootstrap.sh                创建并初始化 Python 3.14 虚拟环境
│   └── release_check.py            源码发布边界与凭据检查
├── a7r5-firmware-features/
│   ├── firmware-runtime/stable-build/  稳定版源码、封包与滤镜配方
│   ├── look24/                     24 槽自定义滤镜模块
│   ├── look-fl2-fl3/               FL2 / FL3 与 RAW 12 项备选目录
│   ├── lens-af-compat/             镜头 AF 能力过滤适配
│   └── research/                   未实机验证的实验模块与历史研究归档
├── a7r5-dat-tool/                  DAT 容器解包、验签、组件替换与签名封包
├── a7r5-desktop/                   桌面客户端工程（macOS Apple Silicon）
├── a7r5-fastboot/                  RAM Fastboot 救砖、诊断与快速脚本
├── a7r5-exec/                      短命令与脚本执行工具
├── a7r5-libjit/                    libJit 加载协议与恢复研究
├── a7r5-ssh/                       SSH 服务载荷与旧版分阶段入口
├── a7r5-updater-trust/             更新器信任算法与专用部署器
├── a7r5-implementation-kit/        分区转存与受限 root 执行研究
├── a7r5-qemu/                      QEMU 菜单与协议模拟研究
├── sony-r5-colorlab/               Color Lab 色彩训练、Web 工作台、滤镜库与 R5NATIVE.BIN 工具
├── a7r5-firmware-images/           本地官方固件与分区镜像目录（不入 Git）
├── docs/                           构建输入说明与 AI Agent 提示词
└── tests/                          仓库发布边界与研究路径测试
```

---

## 离线测试与发布检查

以下测试仅在本地运行，不连接相机、不枚举 USB：

```sh
# 根目录发布边界与路径测试
.venv/bin/python -B -m unittest discover -s tests -v

# 稳定版构建、自动 HDR 引擎与源码不变式测试
.venv/bin/python -B -m pytest -p no:cacheprovider \
  a7r5-firmware-features/firmware-runtime/stable-build/test_build.py \
  a7r5-firmware-features/firmware-runtime/stable-build/test_runtime_sources.py \
  a7r5-firmware-features/firmware-runtime/stable-build/source-tree/a7r5-firmware-features/firmware-runtime/hdr/tests/test_hdr_ap_patch.py \
  a7r5-firmware-features/firmware-runtime/stable-build/source-tree/a7r5-firmware-features/firmware-runtime/hdr/tests/test_hdr_engine.py -q

# 快速脚本离线单元测试（更新信任 / SSH 启动 / Jiritsu 清理）
.venv/bin/python -B scripts/trust_update/test_trust_update.py
.venv/bin/python -B scripts/ssh_start/test_ssh_start.py
.venv/bin/python -B scripts/clean_jiritsu/test_clean_jiritsu.py

# DAT 工具测试与发布检查
.venv/bin/python -B -m pytest -p no:cacheprovider a7r5-dat-tool/tests -q
.venv/bin/python -B scripts/release_check.py
```

---

## 交给 AI Agent 的完整提示词

用于引导 AI Agent 从源码分析开始，完成 **4.51** 构建、离线校验以及在获得明确授权后执行快速脚本与相机维护操作。完整文本同步维护于 [`docs/AI_AGENT_PROMPT.md`](docs/AI_AGENT_PROMPT.md)。

<details>
<summary>展开完整 Prompt：4.51 构建与快速脚本操作引导</summary>

````text
你是本次 Sony A7R V (ILCE-7RM5) 固件研究与工具工程 Agent。请从源码分析出发，围绕当前最新稳定主线 **4.51** 开展固件构建、离线校验，并按需在获得设备授权后执行相机快速维护脚本。用简体中文沟通，所有结论必须对应当前代码、实际命令输出或实机日志。

任务参数（未填写则使用括号中的默认值）：
- 仓库：https://github.com/Liwenru88/a7r5-rea.git
- 工作目录：（新建 a7r5-rea；已有目录则保留全部改动）
- 稳定版本：4.51（集成连续阶段曝光自动 HDR 合成 61MP 3 核+NEON 极速流式引擎与横/竖屏自适应 OSD、自定义滤镜对原厂 12 种创意外观及 6 个原厂自定义外观的 100% 隔离、A7CR 2.01 AI Auto 主体识别、LA-EA5 视频 AF 解锁、直方图水平线、6 档构图网格跟随、高清 F01-F24/回放 MP 图标，以及 R5CUST6 固定 ST 基线、CP 零堆 Gamma 与实时 3D LUT 防闪烁、实时曝光波形图 V2、6 档自定义画幅含 APS-C S、R5TUNE 自动淘汰与视频模式全支持；支持 --no-auto 构建 4.35 纯 P0 安全恢复包）
- 原厂 BODYDATA.DAT：（先查本地默认输入路径；缺失时向用户确认合法取得的文件路径）
- 本轮设备授权：（无；默认仅做离线工作，不连接 USB、不连 SSH、不写卡、不操作相机）

一、获取与理解工程
1. 新目录使用 git clone 拉取上述仓库，记录分支与提交 SHA。目录已存在时先检查工作区和未提交改动；不得擅自 reset、丢弃或覆盖用户已有改动。
2. 先读根 `README.md`、`THIRD_PARTY_NOTICES.md`，按任务需要再查看：
   - `docs/build-inputs.md`、`docs/source-publication.md`、`scripts/release_check.py`；
   - `a7r5-firmware-features/README.md`；
   - `a7r5-firmware-features/firmware-runtime/stable-build/PACKAGE-README.md` 与 `build.py`；
   - `a7r5-firmware-features/firmware-runtime/stable-build/README.md`（构建资源目录）；
   - `scripts/trust_update/update_trust.py`、`scripts/ssh_start/start_ssh.py` 与 `scripts/clean_jiritsu/clean_jiritsu.py`；
   - `a7r5-fastboot/README.md`（仅当涉及 Fastboot 诊断或救砖时）。
   `a7r5-firmware-features/research/` 下存放的是未实机验证的实验模块与历史研究归档，不要把其中的未验证模块当作当前稳定主线推荐。
3. 保护已有研究包边界：除非用户明确要求，不要随意改动 `a7r5-desktop`、`a7r5-exec`、`a7r5-updater-trust`、`a7r5-ssh` 下的封存源码。

二、离线准备与 4.51 构建（在授权范围内完成）
4. 优先复用项目 `.venv/bin/python`；缺少依赖时按仓库说明准备环境，不全局污染系统 Python。当前主线主要适配 macOS Apple Silicon，固件构建依赖 `/opt/homebrew/opt/llvm/bin/clang`、`/opt/homebrew/opt/lld/bin/ld.lld`、`/opt/homebrew/opt/e2fsprogs/sbin/e2fsck`、`/usr/bin/openssl` 与 Xcode Command Line Tools (`clang`)。
5. 原厂基底采用适配的 ILCE-7RM5 4.00 `BODYDATA.DAT`（由构建脚本按当前工程逻辑自行识别和校验，不在提示词中硬编码固定哈希或字节数）；核对研究公私钥工具链存在且权限正确（`a7r5-dat-tool/keys/`），不随意替换机内或仓库现有身份，不在输出中泄露私钥或密码。
6. 使用仓库根目录一键脚本构建 4.51：
   ```sh
   ./scripts/build_from_400.sh /path/to/4.00/BODYDATA.DAT -o /new/output/dir
```
   以构建脚本实际通过状态与生成的 `BODYDATA.DAT`、`R5NATIVE.BIN` 产物路径为准（不强行写死校验固定哈希）。
7. 保持各模块当前源码设计原则与对应单元测试一致（如 `WBI3` 分区策略、`nflasha3` 原簇链更新、早期引导区不变等），一切具体偏移与结构约束以当前版本源码和单元测试为准。
8. 按需运行离线单元测试并记录实际执行命令与结果：
   - `a7r5-firmware-features/firmware-runtime/stable-build/test_build.py`
   - `a7r5-firmware-features/firmware-runtime/stable-build/test_runtime_sources.py`
   - `a7r5-firmware-features/firmware-runtime/stable-build/source-tree/a7r5-firmware-features/firmware-runtime/hdr/tests/`
   - `scripts/trust_update/test_trust_update.py`、`scripts/ssh_start/test_ssh_start.py`、`scripts/clean_jiritsu/test_clean_jiritsu.py`
   - 根目录 `tests/` 与 `scripts/release_check.py`

三、快速设备脚本与授权门禁
9. 仅在用户明确授权连接或操作相机后，才可执行以下快速脚本：
   - **4.00 只读兼容预检**：`./scripts/trust_update/一键更新信任环境.command --check-only --firmware-version 4.00`，版本由用户从相机菜单确认。
   - **一键更新信任环境**：`.venv/bin/python -B scripts/trust_update/update_trust.py --engine kit`（默认 `kit` 引擎，零写入 `/tmp/jiritsu/`；亦支持 `--engine libjit` 或双击 `scripts/trust_update/一键更新信任环境.command`）：全自动，先把机内 `/dev/cnflasha1` 只读转存为本机 `.local/trust-update-*/cnflasha1.img`，再用该镜像现场计算写入计划并写入，支持动态 `ioreg` 端口识别与 `0336` 预恢复、`--resume` 断点接续、`--capture-only` 只转存以及 `--preimage` 离线复用已有镜像）
   - **一键启动 SSH**：`.venv/bin/python -B scripts/ssh_start/start_ssh.py --engine kit --ttl 0`（亦支持 `libjit` 或双击 `scripts/ssh_start/一键启动SSH.command`；如已有 SSH 在运行会超时退出并保留原会话，不发送 `STOP`，可通过 `update_trust.py --restore-only` 恢复普通 MSC）
   - **一键扫描/清理 `/tmp/jiritsu/` 残留**：`.venv/bin/python -B scripts/clean_jiritsu/clean_jiritsu.py --scan-only`（只读查看 FAT12 512 槽位与文件清单；去掉 `--scan-only` 按严格白名单清理研究残留文件以恢复 `libjit` 槽位）
   - **RAM Fastboot 快速脚本**（仅在救砖/诊断并获得明确授权时）：`a7r5-fastboot/1_enter_fastboot.sh`、`2_activate_usb.sh`、`3_trigger_sd_update.sh`
10. 设备操作过程中遇到协议失步、短读/短写、校验失败或异常错误时，立即停止后续动作并保留 `.local/` 日志现场，如实汇报原因与相机当前模式，不要盲目重试写入或伪造成功。
11. 存储卡升级流程：将构建生成的 `BODYDATA.DAT` 复制到已格式化 SD 卡根目录，插回相机 **SLOT1**，在充足供电下通过 `MENU → 设置 → 设置选项 → 版本 → 软件更新` 升级；完成后将 `R5NATIVE.BIN` 放入 SD 卡按 `look24` 说明冷启动导入。

四、输出汇报
汇报应真实、简明、可执行：说明改动内容、实际运行过的构建/测试命令及真实结果、是否涉及真实相机连接与操作、当前未验证项与下一步建议；严格区分「离线验证通过」与「实机验证通过」。
````

</details>

---

## 参考项目、滤镜来源与许可

### 1. 主要参考项目

本工程的固件功能、容器工具、色彩训练及维护脚本参考或整合了以下开源与逆向研究项目：

| 参考项目                                                     | 对应模块与参考内容                                           |
| ------------------------------------------------------------ | ------------------------------------------------------------ |
| [`Hearts-Ace/sony-a7r5-custom-firmware`](https://github.com/Hearts-Ace/sony-a7r5-custom-firmware) | A7R V 4.00 原生色彩参数、24 槽网格生命周期、FL2/FL3 色彩整合、镜头 AF 能力过滤、自定义照片纵横比（AP/CP/`AV-CAM.BIN`/`libmpr.so`）、实时 3D LUT 接管防闪烁、实时曝光波形图 V2 + 直方图水平线（`mkey=0x446 / apid=0x081d`）、6 档构图网格跟随与 Core 0 早启栈保护策略参考 |
| [`Aestate/A7R5-Toolbox`](https://github.com/Aestate/A7R5-Toolbox) | A7CR 2.01 → A7R V 4.00 AI Auto 自动主体识别移植规则（`af_port/recipe/`，PolyForm Noncommercial 1.0.0）、LA-EA5 A 口视频 AF 菜单解锁（`0x515C7A8`）、F01–F24 高清图标与 18 项原生字体拼接回放 MP 图标设计参考 |
| [`Hearts-Ace/sony-r5-colorlab`](https://github.com/Hearts-Ace/sony-r5-colorlab) | `R5ColorLab` 色彩训练工作台、`R5GridCalibrator` 网格标定、24 槽 `R5NATIVE.BIN` 打包与公开滤镜预设库（本仓库额外集成 Apple Silicon Metal/MPS 训练适配） |
| [`Erlla/sony-a7m4-custom-firmware`](https://github.com/Erlla/sony-a7m4-custom-firmware) | 自定义纵横比 CP 侧逐张任务锁存、HEIF/JPEG 裁切边界与部分相机维护工具思路参考 |
| [`QAQLeonard/a7c2-fl23-research`](https://github.com/QAQLeonard/a7c2-fl23-research) | FL2 / FL3 创意外观移植与默认六档参数研究（[`materials/upstream-default-six/`](a7r5-firmware-features/materials/NOTICE.txt)） |
| [`DavidBuchanan314/ILCE-7M4-RE`](https://github.com/DavidBuchanan314/ILCE-7M4-RE) · [`ma1co/Sony-PMCA-RE`](https://github.com/ma1co/Sony-PMCA-RE) · [`chocotan/a7c2-re`](https://github.com/chocotan/a7c2-re) | Sony 固件容器解包、USB/Fastboot 引导及服务通道协议研究       |
| 其他开源依赖                                                 | Tauri、libusb 等基础组件（详见各子目录清单与许可证文件）     |

### 2. 滤镜来源说明

- **随 4.51 更新包默认输出的 `R5NATIVE.BIN`（58,976 字节，24 槽精选）**：由 [稳定版滤镜配方](a7r5-firmware-features/firmware-runtime/stable-build/filters/native_config.json) 编译并按 [导出审计](a7r5-firmware-features/firmware-runtime/stable-build/filters/export_audit.json) 校验（SHA-256：`c8777b689e9c37506abbee49a5dc3964d0000e37b27ef033625122eaf5b77e4f`），由 [`sony-r5-colorlab/filters/`](sony-r5-colorlab/filters/README.md) 中的 24 款单款滤镜按 `format_version=5` 打包而成，覆盖富士（`RA`、`CC`、`NC`、`AS`、`PRO400H`、`NN`、`ET`、`VN`）、徕卡（`LM9S`、`LLCHR`、`LLTEA`、`LL100M`）、尼康（`NRTP`、`NDRE`、`NDEN`）、柯达（`P400`、`Gold200`、`PORTRA800`、`500T`、`E100`）与理光（`RRETRO`、`RP`、`RN`、`RCIN-G`）。
- **多品牌单款滤镜库与自训练工作台**：完整单款 `.bin` / `.json` 预设收录于 [`sony-r5-colorlab/filters/`](sony-r5-colorlab/filters/README.md)（源自 [`Hearts-Ace/sony-r5-colorlab`](https://github.com/Hearts-Ace/sony-r5-colorlab) 与 [`Hearts-Ace/sony-a7r5-custom-firmware`](https://github.com/Hearts-Ace/sony-a7r5-custom-firmware) 公开滤镜库），可通过 [`sony-r5-colorlab/`](sony-r5-colorlab/README.md) 自由选配 24 槽打包导出 `R5NATIVE.BIN`，或基于 Apple Silicon MPS 自行训练新滤镜。

### 3. 许可声明

- 本仓库原创代码、文档与整合实现**仅限个人非商业研究使用，禁止商用**。
- 上游参考与第三方代码、工具及滤镜预设继续遵循其原有许可证（如 `R5ColorLab` 与 `R5GridCalibrator` 使用 GNU AGPL v3 等），详见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) 与各模块许可文件。
