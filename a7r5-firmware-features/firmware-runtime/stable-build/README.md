# 稳定版构建资源（当前定版：4.34）

仓库统一从官方 4.00 `BODYDATA.DAT` 构建当前稳定版。稳定版的版本号来自 [KNOWN-ISSUES.json](KNOWN-ISSUES.json)，用于构建输出、DAT 容器和验证回执。

```sh
# 默认打包（使用 filters/ 目录内置配置）
./scripts/build_from_400.sh /path/to/4.00/BODYDATA.DAT -o .local/build-434

# 随包附带指定的 24 槽人像/街拍 R5CUST6 滤镜包
./scripts/build_from_400.sh /path/to/4.00/BODYDATA.DAT --filter-bin .local/r5native-24-portrait-street-v6/R5NATIVE.BIN -o .local/build-434
```

| 路径 | 用途 |
|---|---|
| `build.py`、`container_package.py` | 编译编排、封包和独立回读（支持 `--filter-bin` 附带外部 `R5NATIVE.BIN`） |
| `source-tree/` | 当前 `4.34` 稳定版的直接编译输入，包含 Wave 1/2 运行时、波形图 V2、画幅源码及配套编译依赖 |
| `filters/` | 默认 24 槽配方源码和导出审计，未传 `--filter-bin` 时编译并核对 `R5NATIVE.BIN` |
| `PACKAGE-README.md`、`KNOWN-ISSUES.json` | 随包说明和 `4.34` 版本状态 |

后续更新沿用此目录和 `scripts/build_from_400.sh`。调整稳定版版本号时更新 `KNOWN-ISSUES.json`，并按实际验收更新随包说明。公共 DAT 工具、原厂输入与本机研究签名材料沿用现有位置。[构建输入说明](../../../docs/build-inputs.md)
