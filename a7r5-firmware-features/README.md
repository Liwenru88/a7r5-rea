# A7R5 固件功能主线（当前稳定版本：4.51）

当前对外稳定主线版本为 **4.51**（已通过实机全功能验收），在原厂 4.00 基础上集成 **连续阶段曝光自动 HDR 合成**、**自定义滤镜全原厂外观（含 6 个原厂自定义外观）100% 隔离**、**A7CR 2.01 AI Auto 主体识别**、**LA-EA5 视频 AF 解锁**、**实时曝光波形图 V2 + 直方图水平线**、**6 档自定义照片纵横比与构图网格跟随**、**高清图标** 与 **24 槽 `R5CUST6` 高稳色彩基线**。

- 唯一原厂基底：**Sony ILCE-7RM5 / A7R V 官方 4.00 `BODYDATA.DAT`**（754,525,608 字节，SHA-256 `51e1176a255a9a4b4782dfbcfa6c5f332b71173bdfe9ed2bcf4fca6bcbc6c2e2`）；启用 AI Auto 时附加官方 **A7CR 2.01 `BODYDATA.DAT`** 供体。
- 4.51 流水线与说明见 [`firmware-runtime/stable-build/PACKAGE-README.md`](firmware-runtime/stable-build/PACKAGE-README.md)、[`KNOWN-ISSUES.json`](firmware-runtime/stable-build/KNOWN-ISSUES.json) 与 [`自动 HDR 合成设计与实机验收说明`](../docs/自动HDR合成设计与实机验收说明.md)。
- 未经完整实机验收的实验性模块、历史多模块组合框架（`compose.py`）与历史规格已统一归档至 [`research/`](research/README.md)。

## 4.51 包含内容

| 模块 / 能力 | 说明 |
|---|---|
| `hdr`（连续阶段曝光自动 HDR 合成） | 位于「阶段曝光设置」第 4 项（`mkey=0x012a / apid=0x05ee`，用户/NVRAM 槽 `0x07f1f068` 掉电记忆，四语 4 档：关/自然/增强/防重影）；纯 C 零依赖 61MP 3 核+NEON+Loeffler 流式金字塔引擎与 SIDB 即时回放注册；横/竖屏自适应 OSD（`0x08014ed8`）支持 MENU 切后台胶囊、S1 秒退透传、DELETE 取消与 `WidgetMode=2` 触控穿透 |
| `look24` + `R5CUST6` 全隔离自定义滤镜 | 24 槽固定 ST 高光基线 + 逐槽 Knee/YGain + AP 8 项质感预设 + CP 零堆 Gamma（`486,352 B`）+ 实时 3D LUT 防闪烁 + `R5TUNE` 128 满额自动淘汰 + 照片/视频/S&Q 全模式无缝切换；激活期间统一归一化非 `ST(0)`/`0xff` 底座并自动刷新旧 `R5TUNE.BIN` 非 ST 初始基准，100% 隔离 12 种原厂外观及 6 个原厂自定义外观 |
| `af_port`（AI Auto 自动主体识别） | A7CR 2.01 → A7R V 4.00 完整移植（双端 40+40 MiB DMM、CP 三池 69/178/49 MiB、ADAM 1.25 MiB 堆与 `default.nab`）；支持 `--no-auto` 构建纯 P0 恢复包（4.35） |
| `lens-af-compat` + LA-EA5 视频 AF | CP `.text` 安全区保留镜头自身 AF 能力位 + AP `0x515C7A8` 1 字节补丁解锁 LA-EA5 A 口转接镜头视频待机 AF |
| `waveform` V2 + 直方图水平线 | CP 迁至 `0x01af9000..0x01afb000`（严格清空 Core 0 早启栈）+ 新增「直方图水平线」独立开关（`mkey=0x446 / apid=0x081d`） |
| `aspect-431` + 构图网格 + 高清图标 | `17:6`、`65:24`、`5:4`、`7:6`、`1.91:1`、`2.35:1` 全画幅/APS-C JPEG/HEIF/RAW 裁切、四种构图网格横竖屏自动跟随、F01–F24 与 18 项回放 MP 图标高清重绘 |

**底层不变式**：严格保持 `WBI3`（`nflasha5` 首扇区偏移 `0x3` 为 `0x33`）、`nflasha15` 修改 5 个文件（`appFw.so`、`libmpr.so`、2 个 `.uxc`、`default.nab`）、`nflasha8` 更新 `cpapp-b.bin` + `dmmcfg.bin`、`nflasha3` 更新 `AV-CAM.BIN` + `adam_app.bin`、`0800_appli/setting/DmmCfg.bin`。

## 一键构建 4.51

在仓库根目录执行：

```sh
./scripts/build_from_400.sh /path/to/4.00/BODYDATA.DAT -o ~/Desktop/a7r5-4.51
```

若本机已在 `a7r5-firmware-images/官方升级包/` 放置原厂 4.00 与 A7CR 2.01 包，可直接运行 `./scripts/build_from_400.sh`。

## 当前验证范围

- **已完成（离线与实机）**：
  - **离线校验**：双次确定性构建（`runtime` 与 `rebuild` 全部 7 组件一致）、RSA 研究签名、736,841 帧全量解密回读、`e2fsck -fn` 检查，以及 22 项 Unicorn AArch64 机器码与原生 C 回归测试（`hdr/tests/`、`test_build.py`、`test_runtime_sources.py`）。
  - **实机验证**：已由项目作者完成 **4.51** 实机安装与全功能验收，确认连续阶段曝光自动 HDR 合成（含横竖屏 OSD 与后台切换、触控穿透、即时回放）、自定义滤镜全外观隔离、AI Auto、波形图水平线、6 档画幅与构图网格均正常。
