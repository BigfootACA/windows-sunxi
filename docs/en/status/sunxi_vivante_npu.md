# `sunxi_vivante_npu` — Vivante VIP9000 NPU Driver & Inference Stack Status Matrix

> [中文](../../zh/status/sunxi_vivante_npu.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_vivante_npu/`](../../../drivers/sunxi_vivante_npu/) |
| **Hardware ID / Binding** | `ACPI\RADXA920` |
| **Windows Setup Class** | ComputeAccelerator (`{f01a9d53-3ff6-48d2-9f97-c8a7004be10c}`) |
| **Driver Model** | WDDM ComputeAccelerator KMD + D3D12 UMD12 (GPUVA MetaCommand) + ONNX Runtime EP / Windows ML |
| **Verification** | Radxa CM-A7 (A55 build board-verified); A53 build compile-tested; A7Z pending independent test |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| VIP9000 Init, Private MMU & WDDM GPUVA Queue | ✅ | Supports native escape, WDDM GPUVA meta-commands, thermal throttle (90 °C / 110 °C) & fault recovery |
| INT8 Quantized Conv & Classification Ops | ✅ | 1×1 / 3×3 pointwise/grouped/depthwise/stride-2/dilated conv, activations, pooling, Add/Mul & residuals verified |
| MobileNetV2 INT8 End-to-End ONNX Runtime | ✅ | 68 nodes offloaded with exact 1,000-class scores; `0.1859 s` on A76 (`21.2×` speedup) |
| FP16 / FP32 Ops & Windows ML (MNIST-12) | ✅ | 5×5/7×7 float conv, dynamic broadcast, 4-thread shared session, WinRT/C `PREFER_NPU` dynamic shapes pass |
| Generic NBG Execution & Inbox DirectML Auto-Selection | 🚧 | Generic shader dispatch, automatic inbox DirectML selection, and native NBG execution remain TODO |

## Known Limitations & Notes

- The full regression ran on the CM-A7 with the A55 build. On the A7Z, Windows ML (CPU fallback off, 108/108) and the `--kmt` probe (16668 values, 0 mismatches) pass; the other tests and the A53 build are pending.
- The Windows ML catalog lists the NPU only after the optional framework package (`drivers/sunxi_vivante_npu/winml_ep/package`) is installed; without it, an application has to register the `sunxi_npu_ep.dll` that comes with the driver.
