# `sunxi_gmac` — Allwinner DesignWare GMAC 千兆以太网驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_gmac.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_gmac/`](../../../drivers/sunxi_gmac/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA400` |
| **Windows 安装类** | Net (`{4d36e972-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF + NDIS 6.x 微型端口驱动（支持 GMAC / GMAC-210） |
| **验证状态** | 仅编译构建验证（A7Z 无板载网口，CM-A7 使用 PCIe RTL8125；目标验证板为 Radxa Cubie A5E 等带 GMAC 板卡） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| NDIS 6.x 收发队列、DMA 描述符与 MDIO/PHY | 🟡 | 驱动实现与编译通过，待带物理 GMAC 网口的板卡（如 A5E）实机测吞吐与链路协商 |

## 已知限制与备注

- 尚未在具备板载 GMAC PHY 的硬件上实机跑通网络流量。
