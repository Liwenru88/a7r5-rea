# 稳定版构建资源（当前版本：4.51 稳定版 / 4.35 纯 P0 恢复包）

仓库统一从官方 4.00 `BODYDATA.DAT`（及可选官方 A7CR 2.01 `BODYDATA.DAT` 供体）构建最新固件。版本号来自 [KNOWN-ISSUES.json](KNOWN-ISSUES.json)，亦可通过 `--version-override` 指定。

```sh
# 1. 构建 4.51 全功能版（自动 HDR 合成 + 自定义滤镜全隔离 + AI Auto + 波形图水平线 + 6 档网格裁切 + 高清图标）
./scripts/build_from_400.sh \
  a7r5-firmware-images/官方升级包/BODYDATA.DAT \
  --a7cr-dat a7r5-firmware-images/官方升级包/A7CR_2.01_BODYDATA.DAT \
  -o .local/build-451

# 2. 构建不含 AI Auto / DMM 改动的纯 P0 安全恢复包（4.35）
./scripts/build_from_400.sh \
  a7r5-firmware-images/官方升级包/BODYDATA.DAT \
  --no-auto --version-override 4.35 \
  -o .local/build-435-rescue

# 3. 随包附带指定的 24 槽 R5CUST6 滤镜包
./scripts/build_from_400.sh \
  a7r5-firmware-images/官方升级包/BODYDATA.DAT \
  --filter-bin /path/to/R5NATIVE.BIN \
  -o .local/build-451-custom
```

| 路径 | 用途 |
|---|---|
| `build.py`、`container_package.py` | 编译编排、多分区封包和独立回读（支持 `--a7cr-dat`、`--no-auto`、`--filter-bin`、`--version-override`） |
| `source-tree/` | 完整可审计源码树，包含 `hdr/` 连续阶段曝光自动 HDR 合成引擎与横竖屏 OSD、`runtime/` `R5CUST6` 滤镜与全外观隔离层、`waveform/` 波形图 V2 + 直方图水平线、`aspect/` 6 档画幅与网格裁切、高清图标构建器及 `af_port/` AI Auto 叠加层 |
| `filters/` | 默认 24 槽配方源码和导出审计，未传 `--filter-bin` 时编译并核对 `R5NATIVE.BIN` |
| `PACKAGE-README.md`、`KNOWN-ISSUES.json` | 随包说明和版本验证状态 |

后续更新沿用此目录和 `scripts/build_from_400.sh`。调整版本号时更新 `KNOWN-ISSUES.json`，并按实际验收更新随包说明。[构建输入说明](../../../docs/build-inputs.md)
