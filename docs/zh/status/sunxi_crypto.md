# `sunxi_crypto` — Allwinner CE v2.3 硬件加解密引擎驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_crypto.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_crypto/`](../../../drivers/sunxi_crypto/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXAA00` |
| **Windows 安装类** | SecurityAccelerator (`{268c95a1-edfe-11d3-95c3-0010dc4050a5}`) |
| **驱动模型** | KMDF 硬件加密驱动（非安全 CE v5 描述符 DMA + 私有 IOCTL） |
| **验证状态** | Radxa Cubie A7Z（已加载绑定 `SecurityAccelerator`，提供私有 IOCTL 加密） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 非安全 CE 设备枚举、AES/GCM 与 SHA 硬件卸载 | ✅ | A7Z 实机正常加载并可经 CE 私有 IOCTL 调用（A733 无 RSA 硬件，如实不上报） |
| Windows CNG / BCrypt 系统级加密提供程序集成 | ⏳ | 当前仅提供私有 IOCTL，尚未实现用户态/内核态 CNG Provider |

## 已知限制与备注

- 安全世界 CE 窗口与密钥槽归属固件安全侧；本驱动仅操作非安全窗口。
