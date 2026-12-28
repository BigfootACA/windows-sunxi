# `sunxi_vivante_npu` — Vivante VIP9000 NPU 驱动与推理栈状态矩阵

> 中文 | [English](../../en/status/sunxi_vivante_npu.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_vivante_npu/`](../../../drivers/sunxi_vivante_npu/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA920` |
| **Windows 安装类** | ComputeAccelerator (`{f01a9d53-3ff6-48d2-9f97-c8a7004be10c}`) |
| **驱动模型** | WDDM ComputeAccelerator KMD + D3D12 UMD12（GPUVA MetaCommand）+ ONNX Runtime EP / Windows ML |
| **验证状态** | CM-A7 已完成 A55 构建的回归测试。Cubie A7Z 已验证下列 32.0.34.16 功能。A53 构建只做了编译检查。 |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| VIP9000 初始化、私有 MMU 与 WDDM GPUVA 队列 | ✅ | 驱动支持热保护和故障恢复。A7Z 已验证 KMT 上传、填充、卷积、读回和跨队列等待，16,668 个输出全部匹配。 |
| INT8 量化卷积与常见分类算子 | ✅ | 1×1 / 3×3 逐点/分组/深度/步长 2/空洞卷积、ReLU/ReLU6/Clip/Sigmoid/SiLU、Pool、Add/Mul/残差全通 |
| MobileNetV2 INT8 端到端推理 | ✅ | CM-A7 验证了全部 68 个节点。A7Z 禁用 CPU 回退后，三组共 9,000 个分类分数与 CPU 参考结果相同，每次推理完成 203 次硬件作业。 |
| FP16 / FP32 算子与 Windows ML（MNIST-12） | ✅ | 5×5/7×7 浮点卷积、动态广播、共享会话四线程并发、WinRT/C 目录 `PREFER_NPU` 动态形状切换通过 |
| 通用 NBG 执行与系统 DirectML 自动接管 | 🚧 | 通用着色器分派、系统 DirectML 自动选用及原生 NBG 执行尚未覆盖 |

## Cubie A7Z 实测范围

2026-12-26 至 27 日在 A7Z 上使用驱动 32.0.34.16、Windows App Runtime 2.7.2.0 和 ONNX Runtime 1.28.3，关闭 CPU 回退。测试期间没有安装额外的 Windows ML 框架包。

- 应用从 DriverStore 注册执行提供程序后，`PREFER_NPU`、指定 VIP9000 和按当前 LUID 选卡均通过。三轮卷积共核对 108 个值。旧 LUID 被拒绝。同一动态会话的 4 组输入形状和 21 个输出均通过。
- MobileNetV2 INT8 每组运行三次。默认进程亲和掩码、`0xC0`（大核）和 `0x3F`（小核）的中位用时分别为 136.4、69.6 和 146.2 毫秒。大核组的 CPU 参考单次用时为 37.3 毫秒。
- `--dml-mapped` 通过了映射到 NPU 的算子测试。直接调用系统 DirectML 时，GEMM 的 `CompileOperator` 在默认和禁用元命令两种配置下均返回 `0x887A0004`。设备未公开私有元命令，测试的 6 种带类型 UAV 均不可用。

## Windows ML 目录

[测试客户端](../../../drivers/sunxi_vivante_npu/winml_ep/test_winml.cpp) 的 `--catalog` 枚举系统目录。此次 A7Z 只列出 WebGPU，`--require-ready` 返回 `0x80070490`。需要系统目录发现时，使用[可选框架包](../../../drivers/sunxi_vivante_npu/winml_ep/package/)和其中的 [Build-WinML.ps1](../../../drivers/sunxi_vivante_npu/winml_ep/package/Build-WinML.ps1) 构建的客户端。若程序提示缺少 `SUNXI_WINML_CATALOG`，说明本次构建没有目录查询功能。
