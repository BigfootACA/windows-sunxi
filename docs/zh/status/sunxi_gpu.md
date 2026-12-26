# `sunxi_gpu` — 显示引擎与 GPU 驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_gpu.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_gpu/`](../../../drivers/sunxi_gpu/)（UMD 跨平台部分位于 `external/mesa`、`external/dxbc-spirv`、`external/dxil-spirv`） |
| **ACPI 硬件 ID** | `ACPI\RADXA800`（仅显示）、`ACPI\RADXA801`（DE352 + PowerVR BXM-4-64 MC1）、`ACPI\RADXA802`（预留 Mali） |
| **Windows 安装类** | `Display` (`{4d36e968-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | Full WDDM 3.2（`0x3200`，DDI `0x11008`）+ 40-bit 3 级 PowerVR GpuMmu + 6 节点原生 VidSch 调度器 |
| **多架构支持** | ARM64 内核/用户态 + 32 位 x86（WOW64）全栈用户态 UMD（D3D9/D3D11/D3D12/Vulkan/OpenGL/OpenCL/Video MFT）；64 位用户态库为 ARM64X，模拟执行的 x64 程序也能使用 GPU |
| **实机验证平台** | Radxa Cubie A7Z / CM-A7（Allwinner A733 / `sun60iw2`，PowerVR BXM-4-64 MC1 `BVNC 36.56.104.183`，Windows 11 ARM64） |
| **内置固件** | PowerVR MIPS 固件随驱动包一起打包分发，无需额外外置固件目录 |

状态图例：✅ 已实机验证 · 🟡 部分实现 / 受限 · 🚧 进行中 · ⏸️ 已暂停 · ❌ 硬件不支持（如实上报）

---

## 1. WDDM 内核架构与调度子系统

| 子功能 | 状态 | 实机验收与说明 |
|---|---|---|
| WDDM 3.2 适配器（`0x3200` / DDI `0x11008`） | ✅ | 默认注册表零 Code 43 启动；内置 `DxgkServicesFeature::IsFeatureEnabled` OS 特性握手与安全版本回退梯队 |
| 40-bit 3 级 PowerVR GpuMmu（每进程独立页表） | ✅ | 跨进程同 40-bit VA 严格隔离与零泄漏验证通过 |
| WDDM 原生 `VidSch` 提交与 Monitored Fence | ✅ | 3D / Compute / Copy / Vulkan / DWM 全走 `DxgkDdiSubmitCommandVirtual` + Monitored Fence，零丢包 |
| 6 节点独立引擎拓扑与任务管理器遥测 | ✅ | Node 0（3D）、Node 1（Compute）、Node 2（Copy/TQ3D）、Node 3（Video Decode）、Node 4（Video Processing）、Node 5（Video Encode），`HwQueuePacketCap=8`，任务管理器逐引擎负载准确上报 |
| WDDM 2.7+ HAGS 与 WDDM 3.2 Native GPU Fence DDI | 🟡 | 已实现 17 项 HAGS HwContext/HwQueue DDI 与 8 项 Native Fence DDI 并接入 `GUID_WDDM_INTERFACE_FEATURE` 握手，但当前 OS 策略未启用（`HwSchEnabled=0`，硬件上下文与原生围栏未激活，实际走 6 节点 VidSch） |
| 细粒度硬件抢占（Preemption / CSW） | ✅ | 开启 PowerVR `GEOM\|FRAG\|CDM` 硬件上下文切换；高优 3D 延迟降 24×、高优 CDM 延迟降 66× |
| 多进程安全隔离与 KMD Escape 安全硬化 | ✅ | 审计 60 个 Escape opcode，跨进程越权拦截、边界校验与 1,536 包 Fuzz 零崩溃通过 |
| 跨驱动重启零孤儿内存残留 | ✅ | 内核持久段 + 进程级孤儿队列，连续多轮热重启 `orphan_bytes` 新增 `0 B/次` |
| TDR 死循环硬件复位与 UMA 显存驱逐 | ✅ | 真实死循环着色器触发 PowerVR HWR 强杀并 0 蓝屏恢复；`Evict`/`MakeResident`/`Trim` 与热插拔恢复通过 |
| 运行期电源管理（Runtime PM / PoFx）与 DVFS 温控 | ✅ | 闲置 F1 门控关断时钟/电压轨（不中断 HDMI 扫描），唤醒 `~171–209 µs`；30 ms DVFS 突发升频 + 90 °C 温控封顶 |

---

## 2. DE352 显示引擎与视频输出

| 子功能 | 状态 | 实机验收与说明 |
|---|---|---|
| HDMI 2.0 最高 `3840×2160@30Hz` 扫描输出 | ✅ | 4K30 / 1080p60 稳定输出，支持 0° / 90° / 180° / 270° 旋转与模式热切换 |
| DE352 TFBD（PowerVR FBCDC `16×4`）无损压缩直扫 | ✅ | `VI0`/`UI0` 硬件解压直扫支持最高 4K30，显著降低内存带宽并提升 1080p/4K 渲染帧率与温控表现 |
| WDDM 多平面叠加（MPO3 / DirectFlip / 独立翻转） | ✅ | DE352 `UI0` + `VI0` 硬件多平面零拷贝合成，DWM 卸载零死锁；A7Z HDMI 冷启动后 MPO 开启桌面正常（`1.0.0.705`；`1.0.0.700` 漏编修正，桌面全黑）；默认由视频和自家 OpenGL／Vulkan 窗口使用叠加平面，其他窗口由 DWM 合成（`1.0.0.719`，A7Z：AIO Graphics Test 的 D3D12 窗口 63 → 657 fps，桌面恢复 62 Hz） |
| GDI 硬件加速与 `IDXGISurface1::GetDC` 互操作 | ✅ | GpuMmu 下默认开启；GDI 与 D3D9／D3D11 双向读写逐像素正确，包括 GDI 兼容交换链（`1.0.0.754`，A7Z；CM-A7 未测）。限制：GDI 画完后本设备不再使用的共享表面，其他进程看不到 GDI 的内容 |
| 硬件鼠标光标平面（`UI1`）与 10-bit 硬件 Gamma / CMU | ✅ | 64×64 ARGB32/1bpp 硬件光标；1024×10-bit Gamma LUT + 3×4 Q10 色彩矩阵（支持 Night Light 与 ICC） |
| HDR10（10-bit `R10G10B10A2`）/ scRGB（FP16）与 VRR | 🟡 | D3D11 / D3D12 / Vulkan 10-bit HDR10 + scRGB 扫出、HDMI Deep Color/InfoFrame 与动态刷新率切换均已实测通过；物理 HDR/VRR 面板光学实拍待外接对应显示器 |
| DE352 硬件回写（Write-Back / RTWB） | ✅ | 支持 IOMMU 下的连续/分散页零拷贝 GPU BO 回写（ARGB / BT.709 NV12 全通道 0 LSB 误差） |
| DE352 AWonder 1.1 后处理五引擎 | ✅ | Deband / Sharp / SNR / CDC 3D LUT / FCM 硬件寄存器编程与回读实测通过 |
| DXGI 桌面复制（Desktop Duplication API / DDA） | ✅ | 4K30 实时零拷贝桌面捕获 + GPU Compute 4K→1080p BT.709 NV12，双架构实测通过 |
| HDMI HDCP 1.4 控制器与 DDC 探测 | 🟡 | DW HDMI HDCP 1.4 硬件探测与接收端 `Bksv`/`BCaps` 读取通过（不含闭源 PlayReady/PMP DRM 认证链） |
| MIPI DSI（+ VESA DSC 1.1）/ 双通道 LVDS / Parallel RGB | 🟡 | 时序计算与硬件编程路径已合入 KMD 并通过主机单测；物理面板点亮待外接对应屏幕 |

---

## 3. 3D / 计算图形 API 栈

| API | 版本 / 级别 | ARM64 | x86 (WOW64) | 实机验收与核心特性 |
|---|---|---|---|---|
| **Direct3D 12** | **Feature Level `12_0`**，**SM 6.5 (DXIL)**，DDI `0080` / `0101` | ✅ | ✅ | Placed Resource 堆别名、BC1–BC7、`Texture1D`/`RWTexture3D`、Tiled Resources Tier 2、Native TBDR RenderPass Tier 2、GPU 零回读间接 Dispatch、多队列无锁并发（3 队列最高 `2.56×` 重叠加速）、`PipelineLibrary` 磁盘缓存、零拷贝 Flip-Model Present、跨进程共享与 D3D11 互操作、DirectML 算子验证、软 FP64/INT64 & 16-bit Ops。`1.0.0.808`（A7Z）：根签名、描述符、拷贝和队列的转换重写，并与 WARP 逐字节比较：`g1-d3d12-edges` 46/46、`g1-d3d12-edges2` 18/18，ARM64 与 32 位都通过（`1.0.0.793` 在第一组里约一半失败）；其他寄存器空间、运行时索引的缓冲区数组（最多 16 个）、直接传递控制点的 Hull Shader、`Wait` 早于 `Signal` 的多队列顺序现在都正常。已知限制：每个着色器阶段最多 16 个着色器缓冲区；空磁贴的写入只在保留缓冲区上会被丢弃，保留纹理不会；共用同一块内存的磁贴在映射改变时才看到彼此的内容，不是立即 |
| **Direct3D 11** | **Feature Level `11_0` / `11_1`**（默认开启） | ✅ | ✅ | 16 种 `OutputMergerLogicOp`、CB 局部偏移、`min16float`、`ClearView`、`Discard11_1`、`UpdateSubresource1`、FL 11.1 TIR（DWM 零崩溃）、1024 线程 CS、UAV Counters、BC1–BC7、硬件 4× MSAA；未绑定资源、只读深度、TYPELESS 视图、`A8_UNORM` 渲染目标、几何着色器、曲面细分、stream output、深度偏移、压缩纹理与越界访问等 311 种边界用法与 WARP 比对，301 种一致、10 种为已知差异，随机命令序列（`tests/gpu/g1-d3d-fuzz.cpp`）也一致（A7Z、CM-A7、A7A 均为 `1.0.0.793`）。硬件的顶点坐标精度为 1/16 像素（Direct3D 规定 1/256），三角形边缘可能差一个像素 |
| **Direct3D 9 / D3D9Ex / DirectDraw** | **SM 3.0 + FFP** | ✅ | ✅ | 原生 Gallium WDDM D3D9 UMD（非转发层），支持 MRT、Depth/AlphaTest、`INTZ`/`DF24`/`DF16` 深度纹理、CubeMap、VolumeTexture、硬件 Instancing、D3D9Ex↔D3D11 共享纹理及 `IDirectDraw7` |
| **Vulkan** | **Vulkan `1.4.348`**（106 项设备扩展） | ✅ | ✅ | 完整 1.4 特性（`dynamicRenderingLocalRead`、`pushDescriptor`、`maintenance5/6`、`synchronization2`、`timeline_semaphore`）、Win32 外部内存/信号量（NT & KMT）、`VK_EXT_memory_budget`、`VK_KHR_calibrated_timestamps`、`VK_EXT_full_screen_exclusive`、BC1–BC7、零拷贝 DXGI Flip-Model WSI（HDR10 / scRGB / Immediate Tearing）、支持 Session 0（SSH/服务）与 Session 1（桌面） |
| **OpenGL (WGL)** | **OpenGL `4.0` Core & Compatibility**（叠加 GL 4.2–4.4 ARB） | ✅ | ✅ | 原生 PowerVR WGL ICD，支持软 FP64/INT64、`ARB_tessellation_shader`、`ARB_draw_indirect`、`ARB_base_instance`、`ARB_texture_query_lod`、SSBO/ImageStore/Atomic、`ARB_timer_query` 与磁盘着色器缓存 |
| **OpenCL** | **OpenCL `3.0` / `1.2`**（PowerVR CDM） | ✅ | ✅ | Universal DCH OpenCL ICD，内置 OpenCL C → NIR 与 SPIR-V 1.5 IL，支持 2D/3D Image、`cl_khr_d3d11_sharing`、`cl_khr_gl_sharing` |

模拟执行的 x64 程序（`1.0.0.817`，A7Z）：D3D9、D3D11、D3D12、OpenGL 与 OpenCL 都能创建硬件设备并得到正确的绘制或计算结果；Vulkan 的计算、清除、HDR、零拷贝窗口输出与图形管线绘制测试（`tests/gpu/g1-vk-draw.c`，逐像素比对）通过；D3D12 与 D3D11 的边界测试也全部通过。x64 程序的硬件视频解码与 ARM64 逐帧一致：H.264（3 段共 800 帧）、HEVC、VP8、VP9、MPEG-1/2、MJPEG、MPEG-4 与 H.263（各 60 帧）；硬件视频编码需要 `sunxi_cedar_ve` `22.0.0.117`。CPU 端开销（`tests/gpu/g1-d3d-drawrate.cpp`，D3D11，每次绘制更新一次常量，A7Z、`1.0.0.821`）：固定在 A76 大核上每次绘制 ARM64 约 3.8 µs、x64 约 4.1 µs、x86 约 10.2 µs；固定在 A55 小核上约 12.9、14.1、35.9 µs。即 x64 程序只慢约一成，32 位 x86 程序因整个用户态驱动都在模拟执行，约为 ARM64 的 2.7 倍。

`1.0.0.821` 修复 Vulkan 单个命令缓冲区绘制数千次后报 `VK_ERROR_OUT_OF_DEVICE_MEMORY` 的问题：着色器的溢出与暂存内存改为整个命令缓冲区共用，不再每次绘制各占一块。A7Z 上录制 3000 次绘制由约 938 ms 降为约 28 ms，10 万次绘制通过。同时存在的 GPU 缓冲区上限由整个系统 4096 个提高到 16384 个，分配与查找不再逐项扫描；`tests/gpu/g1-vk-many-bo.c` 在 ARM64 上同时分配 12000 块、x64 与 x86 各 6000 块，全部通过。

`1.0.0.822` 更正 OpenCL 报告的信息：设备名称与其他接口一致（`PowerVR BXM-4-64 MC1`），`CL_DRIVER_VERSION` 为实际安装的驱动版本，此前固定为 `1.0.0.556`。

---

## 4. 视频编解码与后处理集成（联动 Cedar VE / DI）

| 路径 | 状态 | 实机验收与说明 |
|---|---|---|
| D3D11 DXVA 硬件视频解码 + 视频处理器（含 DI） | ✅ | H.264 / HEVC（含 Main 10）/ VP8 / VP9 / VC-1 等对接 `sunxi_cedar_ve`；`VideoProcessorBlt` 对接 `sunxi_deinterlacer`（含缺参考帧 Bob 回退）；异步解码，Edge 1080p60 约 62 fps，开头约 5 秒会丢帧（`1.0.0.762`，A7Z；CM-A7 未测） |
| D3D9 DXVA2 硬件视频解码 + `VideoProcessBlt` | ✅ | 15 个 Cedar VE Profile + BT.601/BT.709 CSC / ProcAmp / 缩放与子流混合，H.264 逐比特一致 |
| D3D12 `ID3D12VideoDecoder`（H.264 / HEVC） | ✅ | 双架构实测对接 Cedar VE 硬解，像素误差 `MAE Y=0.00–0.12` |
| D3D12 `ID3D12VideoEncoder`（H.264 / HEVC） | ✅ | 双架构实测对接 VE2 硬件编码（IDR + P 帧、CQP/CBR），与 D3D12/Vulkan 解码端到端交叉闭环通过 |
| D3D12 `ID3D12VideoProcessor` | ✅ | NV12 / P010 / 8 位与 10 位 RGB、双流混合、缩放、旋转／翻转、Bob；没有色调映射（如实报告不支持）。由 CPU 计算，一帧 1080p 约需 30–85 ms（A7Z、CM-A7、A7A 均为 `1.0.0.812`） |
| Vulkan `VK_KHR_video_decode_queue`（H.264 / HEVC） | ✅ | 独立解码队列族（`qfam=2`），双架构实测硬解像素精确 |
| Vulkan `VK_KHR_video_encode_queue`（H.264 / HEVC） | ✅ | 独立编码队列族（`qfam=3`），双架构实测对接 VE2 硬编，与 Vulkan/D3D12 解码端到端交叉闭环通过 |

---

## 5. 已知限制与硬件边界（如实说明）

| 项目 | 分类 | 说明 |
|---|---|---|
| 光线追踪 / Mesh Shader / VRS / Sampler Feedback / Depth Bounds / Work Graphs / 宽子群 `WaveOps` / 8× MSAA / `fillModeNonSolid` / `multiViewport` / `occlusionQueryPrecise` | ❌ 硬件不支持 | PowerVR BXM-4-64 MC1 硬件不具备上述单元（标量 1-lane 架构、ISP 8192 RT 上限、最高 4× MSAA），驱动严格遵循诚实上报原则，均置 `FALSE` / `NOT_SUPPORTED` |
| D3D12 `DEFAULT` 堆按需懒提交（减少工作集占用） | 🟡 部分完成 / 暂停 | GPU→GPU 设备侧 `CopyBufferRegion`/`OpCopyTex2D` 已双架构验证通过；`AllocResourceBacking` 提前提交后备内存的深度重构已暂停以保稳定 |
| 非提权用户直调 D3D12 硬件编码（`RADXA901` ACL） | 🟡 权限受限 | 设备对象访问控制归属 `sunxi_cedar_ve`，普通用户直开返回 `ERROR_ACCESS_DENIED (5)` |
| 真实大型生态栈专项验收（D3D9On12 / DirectML 全算子 / Edge WebGPU） | ⏸️ 暂停 | 系统库已确认就绪，待仓库整理公开后再推进 |
| Mali（`sun55i` / `sun50i`）后端 | 🚧 规划中 | KMD 采用与后端解耦的 WDDM 框架与 `RADXA802` 预留，当前仅 PowerVR（`sun60i`）完成全栈实机验证 |
