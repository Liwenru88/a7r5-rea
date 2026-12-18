# `af_port/` 第三方材料与来源说明

本目录用于将 **A7CR 2.01 AI Auto 自动主体识别** 与 **LA-EA5 A 口视频 AF 菜单解锁** 以可开关叠加层的方式集成到 `a7r5-rea` 稳定构建主线。

- `recipe/{auto.txt,cp.txt,appFw.txt,features.txt,targets.json}` 取自开源项目 [`Aestate/A7R5-Toolbox`](https://github.com/Aestate/A7R5-Toolbox)（`v0.8.4` / `7dda084`，PolyForm Noncommercial 1.0.0），仅包含静态偏移与重定位规则，不含任何索尼官方固件、AI 模型或私钥。
- AP/CP 集成架构与 Core 0 早启栈保护策略参考 [`Hearts-Ace/sony-a7r5-custom-firmware`](https://github.com/Hearts-Ace/sony-a7r5-custom-firmware)（`4.78` / `8f675a5`）。
- 实际构建启用 AI Auto 时，需在本地提供合法取得的官方 **Sony ILCE-7CR 2.01 `BODYDATA.DAT`**（`1,140,252,120` 字节，SHA-256 `6f0e088e2aea121fcb6fc32bf57b225c68705939a284741d529d477f0ad90128`）。
- 仅供个人非商业研究使用，禁止商用。
