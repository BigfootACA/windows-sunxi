# `sunxi_gmac` — 全志 DesignWare GMAC 以太网驱动

中文 · [English](../../en/status/sunxi_gmac.md) · [返回仓库总览](../../../README.zh.md)

[NDIS 6.30 微型端口驱动](../../../drivers/sunxi_gmac/) 在 Radxa Cubie A7A 上匹配
`ACPI\RADXA400`。GMAC0 采用 DWMAC 5.20，基址为 `0x04500000`。
固件指定的 PHY 地址为 1，ID 为 `7b74:4412`。

| 版本 | 验证环境 | 结果 |
|---|---|---|
| 1.0.0.2 | A7A 实机 | 带网线启动后，Windows 显示协商速率为 1 Gbps，网络收发正常。尚未测量实际吞吐量。 |
| 1.0.0.3 | A7A 实机 | 带网线冷启动和热重启均通过，网卡（oem93.inf）协商到 1 Gbps。板测方反馈 SSH 和 GPU 回归期间连接稳定，未观察到丢包。 |
| 1.0.0.3 | 主机测试 | 无网线启动、插拔、10/100/1000 Mbps 全双工与半双工切换、MDIO 异常、队列恢复和暂停后重启均离线通过。实机物理插拔与百兆、千兆切换待测。 |
| 1.0.0.5 | 主机测试 | 离线加固回归在 GCC 与 Clang（开启 ASan/UBSan）下通过：硬件混杂模式过滤（`PM\|PR`）、32 项组播列表、RX 过滤与丢弃统计准确性、并发 `GmacDpc` 的 `DpcActive` 解除屏蔽串行化、无网线 EQoS 复位与失败恢复（含断链上报）、严格 1000BASE-T 接收端状态（`0x3000`）校验、EQoS CTXT/多描述符/截断帧 RX 统计、总线失效 `0xFFFFFFFF` 与 MMIO 边界/移位检查，以及 `OID_PNP_SET_POWER`/`OID_PNP_QUERY_POWER` D0-D3 处理（含 `Pause -> D3 -> D0 -> Restart` 与直接 D3）。注：`RegisterAttributes` 未设置 `NDIS_MINIPORT_ATTRIBUTES_NO_HALT_ON_SUSPEND`，NDIS 6.20+ 休眠通常走 Halt/Initialize 路径。 |
| 1.0.0.5 | A7A 与 CM-A7 实机 | ARM64 WDK `10.0.28000.0` 构建在双板均已通过，系统事件日志零报错且收发零丢包。Cubie A7A（`oem138.inf`，PHY `7b74:4412`）UFS 冷启动后在严格 `0x3000` 接收端状态门限下正常协商 1 Gbps，32 MB SCP 往返 SHA-256 校验通过；CM-A7（`oem14.inf`，载板 GMAC）冷启动协商 1 Gbps，连续两次 `pnputil /restart-device` 均稳定恢复 1 Gbps，32 MB SCP 往返 SHA-256 校验通过。物理网线热插拔及百兆/千兆速率切换仍待实测。 |

## 链路恢复

首次无网线启动测试期间，内核调试器在 2 秒轮询执行前暂停了内核。
这段记录不足以确认 1.0.0.2 存在热插拔故障。1.0.0.3 在初始化时检查定时器和工作项
的分配结果，即使没有网络收发中断，也每秒安排一次工作项，在 PASSIVE_LEVEL 读取 PHY。
驱动对同一地址的 BMSR 连续读两次，读取双方协商能力后再次确认链路状态，再向 NDIS 上报变化。

断线时先停止接受新包，确认 DMA 已停止后才回收描述符。重连时重建收发环并启动两个队列。
仅速率或双工变化时，保留环形队列位置，重写收发尾指针。

在仓库根目录运行 `python3 tests/system/test-gmac-link.py` 可执行离线回归。
实机验收时先拔线启动，保持内核运行，插线后检查协商速率与双向流量。
再拔线，分别接入百兆和千兆对端复测，记录是否发生复位或需要重启网卡。
