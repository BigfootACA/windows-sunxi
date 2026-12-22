# `sunxi_debugport` — 调试保留端口占位 INF 包状态矩阵

> 中文 | [English](../../en/status/sunxi_debugport.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_debugport/`](../../../drivers/sunxi_debugport/) |
| **硬件 ID / 匹配方式** | ACPI\RADXA300（USB0 KDNET）、ACPI\HISI0031（UART0 SPCR） |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | INF-Only 空服务包（防止设备管理器对调试占用端口报黄叹号） |
| **验证状态** | Radxa Cubie A7Z & CM-A7（实机使用中） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 占位绑定 DBG2 USB0 与 SPCR UART0 | ✅ | 不加载任何驱动代码、不写任何寄存器，设备管理器干净显示正常 |

## 已知限制与备注

- 纯 INF 占位包；若后续在对应端口启用正常功能驱动，需更高版本号替代。
