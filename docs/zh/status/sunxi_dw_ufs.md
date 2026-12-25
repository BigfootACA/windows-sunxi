# `sunxi_dw_ufs` — DesignWare UFS 主控制器驱动（系统启动盘）状态矩阵

> 中文 | [English](../../en/status/sunxi_dw_ufs.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_dw_ufs/`](../../../drivers/sunxi_dw_ufs/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA200` |
| **Windows 安装类** | SCSIAdapter (`{4d36e97b-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | Storport Miniport（启动关键驱动，解决收件箱 `storufs.sys` 非一致性缓存问题） |
| **验证状态** | Radxa Cubie A7Z（UFS 启动 Windows 11 ARM64 实机长期运行验证） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| UFSHCI 2.x/3.x 主机控制与系统盘启动 | ✅ | A7Z 上 HS-G3 Rate B 双通道稳定安装并引导 Windows 11 ARM64 |
| TRIM / UNMAP 与吞吐性能调优 | ✅ | TRIM 功能正常；A7Z（64 GB UFS，HS-G3B 双通道）无缓存文件实测：1 MB 顺序读 `957 MB/s`（QD8）、顺序写 `175 MB/s`、4K 随机读 `50.9K IOPS`、4K 随机写 `22.8K IOPS`（QD32）。顺序写不随队列深度变化，受限于存储颗粒 |
| 内核崩溃转储（Crash Dump / Hibernate）路径 | 🟡 | A7Z 实测：强制崩溃后小型转储和内核转储（4 GB 内存，706 MB `MEMORY.DMP`）都能写入 UFS，板子自行重启。完整转储与休眠尚未测试 |

## 已知限制与备注

- CM-A7 无 UFS 存储颗粒（使用 NVMe/SD），相关板测全部在 A7Z 完成。
