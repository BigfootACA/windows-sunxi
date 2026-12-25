# `sunxi_optee` — OP-TEE 安全世界通信与 fTPM / StMM 支持驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_optee.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_optee/`](../../../drivers/sunxi_optee/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA040` |
| **Windows 安装类** | SecurityDevices (`{d94ee5d8-d189-4994-83d2-f68d7d41b0e6}`) |
| **驱动模型** | KMDF ARM64 SMC 客户端（对接 OP-TEE BL32、fTPM TA 与 StMM UEFI NV 变量） |
| **验证状态** | Radxa Cubie A7Z（fTPM 与 StMM UEFI 变量运行期读写、跨重启持久化实机通过）；CM-A7 待固件 BL32 |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| OP-TEE SMC 会话与共享内存通信 | ✅ | A7Z 实机验证会话建立与安全世界往返通信正常 |
| Microsoft fTPM 就绪与 NV 写回 | ✅ | A7Z UFS 启动后 fTPM 就绪，NV 存储写回验证通过 |
| StMM UEFI 运行期非易失变量持久化（联动 `lib/optee_rawfs`） | ✅ | A7Z FEL 实机验证运行期读写与跨重启保留（UFS 分区需 16 MiB 起始布局防覆盖原始区） |
| UEFI Secure Boot 认证变量与 Capsule 更新 | 🚧 | 固件侧已实现初版框架，正式密钥与运行期 `UpdateCapsule` 待完善 |

## 已知限制与备注

- 依赖固件侧存在 OP-TEE BL32 与对应 TA；CM-A7 当前默认固件未合入 BL32。
- 执行 TPM 命令的那颗处理器会一直停到命令结束，因为 `tpm.sys` 不会接续被中断的调用，安全世界便不开放一般中断。A7Z 实测：在 TPM 里创建 RSA-2048 密钥时最长约 1.6 秒，ECDSA P-256 约 0.5 秒；签名平均 30–123 毫秒。创建、签名、验证与删除都正常。
