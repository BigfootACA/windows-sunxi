# `sunxi_vivante_npu` — Vivante VIP9000 NPU Driver & Inference Stack Status Matrix

> [中文](../../zh/status/sunxi_vivante_npu.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_vivante_npu/`](../../../drivers/sunxi_vivante_npu/) |
| **Hardware ID / Binding** | `ACPI\RADXA920` |
| **Windows Setup Class** | ComputeAccelerator (`{f01a9d53-3ff6-48d2-9f97-c8a7004be10c}`) |
| **Driver Model** | WDDM ComputeAccelerator KMD + D3D12 UMD12 (GPUVA MetaCommand) + ONNX Runtime EP / Windows ML |
| **Verification** | The A55 build passed the CM-A7 regression suite. The Cubie A7Z results below cover 32.0.34.16. The A53 build has only been compiled. |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| VIP9000 initialization, private MMU and WDDM GPUVA queues | ✅ | The driver supports thermal protection and fault recovery. A7Z tests covered KMT upload, fill, convolution, readback and cross-queue waits. All 16,668 outputs matched. |
| INT8 Quantized Conv & Classification Ops | ✅ | 1×1 / 3×3 pointwise/grouped/depthwise/stride-2/dilated conv, activations, pooling, Add/Mul & residuals verified |
| MobileNetV2 INT8 inference | ✅ | CM-A7 tests covered all 68 nodes. With CPU fallback disabled on the A7Z, all 9,000 classification scores matched the CPU reference across three sets of runs. Each inference completed 203 hardware jobs. |
| FP16 / FP32 Ops & Windows ML (MNIST-12) | ✅ | 5×5/7×7 float conv, dynamic broadcast, 4-thread shared session, WinRT/C `PREFER_NPU` dynamic shapes pass |
| Generic NBG Execution & Inbox DirectML Auto-Selection | 🚧 | Generic shader dispatch, automatic inbox DirectML selection, and native NBG execution remain TODO |

## Cubie A7Z results

Tests on December 26–27, 2026 used driver 32.0.34.16, Windows App Runtime 2.7.2.0 and ONNX Runtime 1.28.3 with CPU fallback disabled. The board had no optional VIP9000 framework package installed.

- After the application registered the execution provider from the DriverStore, `PREFER_NPU`, explicit VIP9000 selection and selection by current LUID all passed. Three convolution runs checked 108 values. The previous LUID was rejected. A single dynamic session passed four input shapes and all 21 outputs.
- The MobileNetV2 INT8 median over three runs per affinity setting was 136.4 ms with default affinity, 69.6 ms on the big cores (`0xC0`) and 146.2 ms on the little cores (`0x3F`). A single CPU reference run on the big cores took 37.3 ms.
- `--dml-mapped` passed the tests for operators mapped to the NPU. With the system DirectML API, GEMM `CompileOperator` returned `0x887A0004` both with default settings and with metacommands disabled. The device exposed no private metacommand. All six tested typed UAV formats were unavailable.

## Windows ML catalog

The [test client](../../../drivers/sunxi_vivante_npu/winml_ep/test_winml.cpp) lists system providers with `--catalog`. On this A7Z it listed only WebGPU and `--require-ready` returned `0x80070490`. For catalog discovery, use the [optional framework package](../../../drivers/sunxi_vivante_npu/winml_ep/package/) and the client built by [Build-WinML.ps1](../../../drivers/sunxi_vivante_npu/winml_ep/package/Build-WinML.ps1). A message about missing `SUNXI_WINML_CATALOG` means the client was compiled without catalog support.
