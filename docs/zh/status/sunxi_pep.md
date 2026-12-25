# `sunxi_pep` — Allwinner 平台电源引擎插件（PoFx PEP）状态矩阵

> 中文 | [English](../../en/status/sunxi_pep.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_pep/`](../../../drivers/sunxi_pep/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA001` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | WDM PoFx PEP（集中管理时钟、复位、电源域、供电轨、CPU/GPU/VE/DMC/NSI 调频） |
| **验证状态** | Radxa Cubie A7Z & CM-A7（全栈运行核心组件，实机长期压测通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 设备时钟 / 复位 / 电源域 / PMIC 供电轨租约 | ✅ | 为 GPU、VE、NPU、存储、外设统一提供按需时钟/电源门控，支持 `DisableMask` 故障隔离 |
| CPU 集群与 GPU / VE 动态调频（DVFS） | ✅ | 支持 A76/A55 集群、PowerVR GPU 与 Cedar VE 600 MHz 频点动态升降频与热区联动 |
| DRAM / DSU / NSI 动态调频（DMC DVFS） | 🚧 | 一小时压测与 NSI 独立升频已通过，空闲采样频次降约 74%，待进一步实测整机功耗与默认阈值收敛 |
| NSI 带宽 / QoS 控制 | 🟡 | 由固件在交接时设置总线优先级，驱动不参与。A7Z 实测：显示、eink、去交错、G2D、三个 VE、ISP、CSI 与两个 IOMMU 共 11 个端口全部写入设备树给出的值（此前的固件只写入两个 IOMMU，其余被误判为断电）；负载下收益很小：GPU 满载时 1080p 编码每帧引擎时间约快 0.4%，GPU 跑分不变；尚未写入 UFS，CM-A7／A7A 未测 |

## 已知限制与备注

- PEP 依赖固件 ACPI `_DSD` 下发 OPP/PLL/域数据，新 SoC 只需在固件补齐表项无需重编译驱动。
