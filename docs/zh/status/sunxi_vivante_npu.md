# `sunxi_vivante_npu` — Vivante VIP9000 NPU 驱动与推理栈状态矩阵

> 中文 | [English](../../en/status/sunxi_vivante_npu.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_vivante_npu/`](../../../drivers/sunxi_vivante_npu/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA920` |
| **Windows 安装类** | ComputeAccelerator (`{f01a9d53-3ff6-48d2-9f97-c8a7004be10c}`) |
| **驱动模型** | WDDM ComputeAccelerator KMD + D3D12 UMD12（GPUVA MetaCommand）+ ONNX Runtime EP / Windows ML |
| **验证状态** | Radxa CM-A7（A55 构建实机验收）；A53 构建仅编译验证；A7Z 待独立验收 |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| VIP9000 设备初始化、私有 MMU 与 WDDM GPUVA 队列 | ✅ | 支持原生逃逸、WDDM GPUVA 元命令提交、热保护（90 °C 节流 / 110 °C 保护）与故障恢复 |
| INT8 量化卷积与常见分类算子 | ✅ | 1×1 / 3×3 逐点/分组/深度/步长 2/空洞卷积、ReLU/ReLU6/Clip/Sigmoid/SiLU、Pool、Add/Mul/残差全通 |
| MobileNetV2 INT8 端到端 ONNX Runtime 推理 | ✅ | 68 节点全接管、1000 类分数与参考一致；加速后延迟 `0.1859 s`（A76，较初版提速 `21.2×`） |
| FP16 / FP32 算子与 Windows ML（MNIST-12） | ✅ | 5×5/7×7 浮点卷积、动态广播、共享会话四线程并发、WinRT/C 目录 `PREFER_NPU` 动态形状切换通过 |
| 通用 NBG 执行与系统 DirectML 自动接管 | 🚧 | 通用着色器分派、系统 DirectML 自动选用及原生 NBG 执行尚未覆盖 |

## 已知限制与备注

- 完整回归在 CM-A7 的 A55 构建上完成。A7Z 已实测 Windows ML（CPU 回退关闭，108/108）和 `--kmt` 探针（16668 个值，0 差异），其余项目与 A53 构建待补。
- Windows ML 目录只有在安装可选的框架包（`drivers/sunxi_vivante_npu/winml_ep/package`）之后才会列出 NPU；未安装时，应用需自行注册驱动附带的 `sunxi_npu_ep.dll`。
