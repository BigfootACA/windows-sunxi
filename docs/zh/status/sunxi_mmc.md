# `sunxi_mmc` — Allwinner SMHC SD / MMC / SDIO 主控制器驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_mmc.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_mmc/`](../../../drivers/sunxi_mmc/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA210` |
| **Windows 安装类** | SDHost (`{a0a588a4-c46f-4b37-b7ea-c82fe89870c6}`) |
| **驱动模型** | sdport Miniport（支持 SD、eMMC 与 SDIO 协议及子设备枚举） |
| **验证状态** | Radxa Cubie A7Z & CM-A7（SD 卡启动、读写、热插拔实机验证通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| SD / eMMC 基础读写与全内存启动 | ✅ | A7Z 与 CM-A7 双板稳定挂载与读写，同步 4K 写提速 `21.8×`（`24.6 → 535.4 IOPS`）；`24.1.0.17` 补齐非 UHS 时序相位与 IDMA/FIFO 复位，CM-A7 四线程 160 MB 混合块压测 SHA256 全匹配、零存储警告 |
| SD 卡运行时热插拔 | ✅ | 实测插拔后盘符自动恢复，4 MiB 读回校验完全一致 |
| 1.8 V 信号切换（UHS-I SDR50/SDR104/DDR50 & eMMC HS200） | 🚧 | CMD11 切换与 400 MHz 时钟交接已验证，但二轮初始化 1.8 V 保持及 `SDC2`（`v4p6x`）`tm4` 延时线标定仍在收敛 |

## 已知限制与备注

- 目前默认以稳定高速模式运行，UHS-I SDR104 与 eMMC HS200 完整标定待继续收敛。
