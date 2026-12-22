# `sunxi_gpu` — Display Engine & GPU Driver Status Matrix

> [中文](../../zh/status/sunxi_gpu.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_gpu/`](../../../drivers/sunxi_gpu/) (user-mode stacks also span `external/mesa`, `external/dxbc-spirv`, `external/dxil-spirv`) |
| **ACPI Hardware IDs** | `ACPI\RADXA800` (display-only), `ACPI\RADXA801` (DE352 + PowerVR BXM-4-64 MC1), `ACPI\RADXA802` (reserved for Mali) |
| **Windows Setup Class** | `Display` (`{4d36e968-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | Full WDDM 3.2 (`0x3200`, DDI `0x11008`) + 40-bit 3-level PowerVR GpuMmu + 6-node native VidSch scheduler |
| **Architecture Support** | ARM64 KMD/UMD + full 32-bit x86 (WOW64) UMD stack (D3D9/D3D11/D3D12/Vulkan/OpenGL/OpenCL/Video MFT) |
| **Verified Hardware** | Radxa Cubie A7Z / CM-A7 (Allwinner A733 / `sun60iw2`, PowerVR BXM-4-64 MC1 `BVNC 36.56.104.183`, Windows 11 ARM64) |
| **Firmware Packaging** | PowerVR MIPS firmware is bundled directly inside the driver package (no external firmware path required) |

Legend: ✅ Board-verified · 🟡 Partial / Hardware- or scope-limited · 🚧 In progress · ⏸️ Paused · ❌ Not supported by hardware (reported honestly)

---

## 1. WDDM Kernel Architecture & Scheduling

| Feature | Status | Verification & Notes |
|---|---|---|
| WDDM 3.2 Adapter (`0x3200` / DDI `0x11008`) | ✅ | Clean boot with default registry settings (zero Code 43); implements `DxgkServicesFeature::IsFeatureEnabled` OS handshake with safe fallback ladder |
| 40-bit 3-level PowerVR GpuMmu (per-process page tables) | ✅ | Strict cross-process isolation verified at identical 40-bit virtual addresses with zero leaks |
| Native WDDM `VidSch` Submission & Monitored Fences | ✅ | 3D, Compute, Copy, Vulkan, and DWM submit through `DxgkDdiSubmitCommandVirtual` + Monitored Fences with zero drops |
| 6-Node Engine Topology & Task Manager Telemetry | ✅ | Node 0 (3D), Node 1 (Compute), Node 2 (Copy/TQ3D), Node 3 (Video Decode), Node 4 (Video Processing), Node 5 (Video Encode), `HwQueuePacketCap=8`, accurate per-engine utilization |
| WDDM 2.7+ HAGS & WDDM 3.2 Native GPU Fence DDIs | 🟡 | All 17 HAGS HwContext/HwQueue DDIs and 8 Native GPU Fence DDIs are implemented behind `GUID_WDDM_INTERFACE_FEATURE` negotiation, but OS policy keeps them disabled (`HwSchEnabled=0`, `CreateHwContext`/`CreateNativeFence` inactive; uses 6-node VidSch) |
| Fine-Grained Hardware Preemption (CSW) | ✅ | PowerVR `GEOM\|FRAG\|CDM` context switch enabled; high-priority 3D latency reduced 24× and CDM latency reduced 66× under heavy background load |
| Multi-Process Isolation & KMD Escape Hardening | ✅ | Audited all 60 escape opcodes; cross-process access checks, bounds validation, and 1,536-packet fuzzing pass with zero crashes |
| Zero Orphan-Memory Growth Across Driver Restarts | ✅ | Kernel persistent vault + process-heap orphan queue; repeated adapter restarts show `0 B` net growth per cycle |
| TDR Hang Recovery & UMA Memory Eviction | ✅ | Infinite-loop compute shader triggers PowerVR HWR recovery with zero bugchecks; `Evict`/`MakeResident`/`Trim` and hotplug recovery verified |
| Runtime Power Management (PoFx) & Thermal DVFS | ✅ | Idle F1 clock/voltage gating without interrupting HDMI scanout (`~171–209 µs` wake); 30 ms burst-aware DVFS + 90 °C thermal ceiling |

---

## 2. DE352 Display Engine & Scanout

| Feature | Status | Verification & Notes |
|---|---|---|
| HDMI 2.0 up to `3840×2160@30Hz` | ✅ | Stable 4K30 / 1080p60 output with 0° / 90° / 180° / 270° rotation and dynamic mode switching |
| DE352 TFBD (PowerVR FBCDC `16×4`) Compressed Scanout | ✅ | Hardware-decompressed `VI0`/`UI0` scanout up to 4K30; measurably reduces memory bandwidth, improves 1080p/4K frame rates, and lowers SoC temperature |
| WDDM Multi-Plane Overlay (MPO3 / DirectFlip / Independent Flip) | ✅ | DE352 `UI0` + `VI0` zero-copy multi-plane composition; DWM teardown deadlock eliminated |
| Hardware Cursor Plane (`UI1`) & 10-bit Gamma / CMU LUT | ✅ | 64×64 ARGB32/1bpp hardware cursor; 1024×10-bit Gamma LUT + 3×4 Q10 color matrix (Night Light & ICC profiles) |
| HDR10 (10-bit `R10G10B10A2`), scRGB (FP16) & VRR | 🟡 | D3D11/D3D12/Vulkan 10-bit HDR10 + scRGB swapchains, HDMI Deep Color/InfoFrame, and glitch-free refresh switching verified; optical validation on native HDR/VRR monitors pending hardware |
| DE352 Hardware Write-Back (RTWB) | ✅ | IOMMU-aware contiguous/scattered zero-copy GPU BO write-back (ARGB and BT.709 NV12 verified with 0 LSB error) |
| DE352 AWonder 1.1 Post-Processing (5 Engines) | ✅ | Deband, Sharp (LTI+PEAK), SNR, CDC 3D LUT, and FCM hardware programming verified |
| DXGI Desktop Duplication API (DDA) | ✅ | Zero-copy 4K30 live capture + GPU compute 4K→1080p BT.709 NV12 conversion verified on ARM64 & x86 |
| HDMI HDCP 1.4 Controller & DDC Probe | 🟡 | DW HDMI HDCP 1.4 hardware and sink `Bksv`/`BCaps` probe verified (proprietary PlayReady/PMP DRM chain out of scope) |
| MIPI DSI (+ VESA DSC 1.1), Dual-Channel LVDS & Parallel RGB | 🟡 | Timing calculation and register programming integrated in KMD and unit-tested on host; physical panel bring-up pending attached panels |

---

## 3. 3D & Compute Graphics APIs

| API | Level / Version | ARM64 | x86 (WOW64) | Verified Capabilities |
|---|---|---|---|---|
| **Direct3D 12** | **Feature Level `12_0`**, **SM 6.5 (DXIL)**, DDI `0080` / `0101` | ✅ | ✅ | Placed Resource aliasing, BC1–BC7, `Texture1D`/`RWTexture3D`, Tiled Resources Tier 2, Native TBDR RenderPass Tier 2, zero-readback GPU indirect dispatch, lock-free multi-queue concurrency (up to `2.56×` 3-queue overlap), `PipelineLibrary` disk cache, zero-copy Flip-Model Present, cross-process sharing & D3D11 interop, DirectML op verification, software FP64/INT64 & 16-bit ops |
| **Direct3D 11** | **Feature Level `11_0` / `11_1`** (enabled by default) | ✅ | ✅ | All 16 `OutputMergerLogicOp` modes, CB partial offsets, `min16float`, `ClearView`, `Discard11_1`, `UpdateSubresource1`, FL 11.1 TIR (crash-free Win11 DWM), 1024-thread CS, UAV counters, BC1–BC7, hardware 4× MSAA |
| **Direct3D 9 / D3D9Ex / DirectDraw** | **SM 3.0 + FFP** | ✅ | ✅ | Native Gallium WDDM D3D9 UMD with MRT, Depth/AlphaTest, `INTZ`/`DF24`/`DF16` depth textures, CubeMap, VolumeTexture, hardware instancing, D3D9Ex↔D3D11 sharing, and `IDirectDraw7` |
| **Vulkan** | **Vulkan `1.4.348`** (106 device extensions) | ✅ | ✅ | Vulkan 1.4 core (`dynamicRenderingLocalRead`, `pushDescriptor`, `maintenance5/6`, `synchronization2`, `timeline_semaphore`), Win32 external memory/semaphore (NT & KMT), `VK_EXT_memory_budget`, `VK_KHR_calibrated_timestamps`, `VK_EXT_full_screen_exclusive`, BC1–BC7, zero-copy DXGI Flip-Model WSI (HDR10 / scRGB / Immediate tearing), works in both Session 0 (SSH/services) and Session 1 (desktop) |
| **OpenGL (WGL)** | **OpenGL `4.0` Core & Compatibility** (+ GL 4.2–4.4 ARB) | ✅ | ✅ | Native PowerVR WGL ICD with software FP64/INT64, `ARB_tessellation_shader`, `ARB_draw_indirect`, `ARB_base_instance`, `ARB_texture_query_lod`, SSBO/ImageStore/Atomic, `ARB_timer_query`, and persistent shader cache |
| **OpenCL** | **OpenCL `3.0` / `1.2`** (PowerVR CDM) | ✅ | ✅ | Universal DCH OpenCL ICD with OpenCL C → NIR & SPIR-V 1.5 IL, 2D/3D Images, `cl_khr_d3d11_sharing`, and `cl_khr_gl_sharing` |

---

## 4. Video Acceleration Integration (Cedar VE / DI)

| Path | Status | Verification & Notes |
|---|---|---|
| D3D11 DXVA Decode & Video Processor (incl. DI) | ✅ | H.264 / HEVC (incl. Main 10) / VP8 / VP9 / VC-1 via `sunxi_cedar_ve`; `VideoProcessorBlt` wired to `sunxi_deinterlacer` with Bob fallback |
| D3D9 DXVA2 Decode & `VideoProcessBlt` | ✅ | All 15 Cedar VE profiles + BT.601/BT.709 CSC, ProcAmp, scaling, and substream blending; bit-exact H.264 output |
| D3D12 `ID3D12VideoDecoder` (H.264 / HEVC) | ✅ | Hardware decode via Cedar VE verified on ARM64 & x86 (`MAE Y=0.00–0.12`) |
| D3D12 `ID3D12VideoEncoder` (H.264 / HEVC) | ✅ | Hardware encode via VE2 (IDR + P frames, CQP/CBR), cross-verified with both D3D12 and Vulkan decoders |
| Vulkan `VK_KHR_video_decode_queue` (H.264 / HEVC) | ✅ | Dedicated decode queue family (`qfam=2`), verified on ARM64 & x86 |
| Vulkan `VK_KHR_video_encode_queue` (H.264 / HEVC) | ✅ | Dedicated encode queue family (`qfam=3`) wired to VE2, cross-verified with both Vulkan and D3D12 decoders |

---

## 5. Known Limitations & Hardware Boundaries

| Item | Status | Notes |
|---|---|---|
| Ray Tracing, Mesh Shaders, VRS, Sampler Feedback, Depth Bounds, Work Graphs, wide-subgroup `WaveOps`, 8× MSAA, `fillModeNonSolid`, `multiViewport`, `occlusionQueryPrecise` | ❌ Hardware unsupported | PowerVR BXM-4-64 MC1 lacks these hardware blocks (1-lane scalar architecture, 8192 RT limit, max 4× MSAA); honestly reported as `FALSE` / `NOT_SUPPORTED` |
| D3D12 `DEFAULT` Heap Lazy Backing Commit | 🟡 Partial / Paused | GPU→GPU `CopyBufferRegion` & `OpCopyTex2D` verified on both architectures; allocator rewrite to avoid upfront backing working-set commit is deferred for release stability |
| Non-elevated D3D12 Hardware Encode (`RADXA901` ACL) | 🟡 Permission-limited | Device ACL belongs to `sunxi_cedar_ve`; non-elevated open returns `ERROR_ACCESS_DENIED (5)` |
| Full Ecosystem Suite (D3D9On12 / DirectML full ops / Edge WebGPU) | ⏸️ Paused | Inbox libraries verified present; end-to-end ecosystem testing deferred until after public repo cleanup |
| Mali (`sun55i` / `sun50i`) Backend | 🚧 Planned | KMD uses a backend-agnostic WDDM core (`RADXA802` reserved); only PowerVR (`sun60i`) is fully implemented and board-verified today |
