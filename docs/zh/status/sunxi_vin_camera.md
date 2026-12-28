# `sunxi_vin_camera` 相机驱动

> 中文 | [English](../../en/status/sunxi_vin_camera.md) · [返回仓库总览](../../../README.zh.md)

[相机驱动](../../../drivers/sunxi_vin_camera/)的 KMDF 父设备 `ACPI\RADXA930` 管理 IMX214、MIPI CSI-2、ISP0、VIPP0 和 DMA。AVStream 子设备 `SUNXI\VIN_AVSTREAM` 在 Windows 的 Camera 类下提供逐行 NV12。两个驱动随同一份 INF 安装，需要一起更新。

## A7A 实测

在 Radxa Cubie A7A、Radxa Camera 13MP（Sony IMX214）和 `sunxi_iommu 1.0.0.11` 上验证相机驱动 `1.0.0.22`。下表使用原生 Media Foundation 采集和 `UseHwIsp=1`。整机 CPU 包含测试程序，负载会随系统状态变化。

| 请求模式 | 实际路径 | 帧率 | 整机 CPU | DMA 字节数／帧 | 测量帧数 |
|---|---|---:|---:|---:|---:|
| 1080p30 | ISP0 + VIPP0 | 30.03 | 5.25% | 3,110,400 | 600 |
| 1080p60 | ISP0 + VIPP0 | 60.00 | 9.47% | 3,110,400 | 1200 |
| 720p30 | ISP0 + VIPP0 | 30.03 | 3.51% | 1,382,400 | 600 |
| 3840×2160 | RAW10 + 软件 ISP | 20.41 | 63.54% | 16,588,800 | 1200 |

- A7A 的 ISP602 报告 `MAX_SIZE=0x42243328`，按十进制数字编码，单路最大输入宽度为 3328。原先 3840 像素输入会破坏画面右侧约 512 列。驱动在缩放前检查输入尺寸，超出上限就走完整 RAW10 和 NEON 软件 ISP，保留原视场。
- 4K 仍按 30 fps 协商，以兼容现有应用。IMX214 的帧长是 3130 行，每行 15.65 微秒，实际约 20.41 fps。AVStream 使用 DMA 时间戳和传感器的实际帧时长。
- 13 MP 仅为原始采集模式。4208×3120 RAW10 连续采集 24 帧，在两档传感器纯色上各逐像素核验 8 帧，未发现不匹配或丢帧。

## 处理路径

- 硬件路径由 ISP0 完成黑电平校正、去马赛克、白平衡和 sRGB 伽马校正，由 VIPP0 输出 NV12 并按需缩至 720p。参数加载中断切换白平衡缓冲页。自动白平衡只在增益稳定后取样，先反算色彩矩阵、伽马和已应用的增益。自动曝光在用户调色前测光。亮度、对比度和饱和度调整随 NV12 复制完成。这里仍有一次 DMA 缓冲区到 KS 样本的复制。
- 软件路径保留坏点校正、镜头阴影补偿、颜色矩阵和锐化。NEON 在去马赛克时共用邻域求和结果，用定点乘法合并增益计算。超出向量计算范围的增益改用标量运算。3,552 组测试的 30,476,448 字节与标量参考完全一致。硬件路径的镜头校准、坏点校正和多通道 4K 仍待验证。内置测试图能检查传递曲线和三原色通道，不能替代真实光源和镜头的色彩标定。
- VIN 在 DMA 完成后通知 AVStream。没有新帧时，处理回调保留输出缓冲区并返回等待。停流先撤销通知并等待借用结束，再停 DMA、缩放器、ISP、CSI、MIPI 和传感器。ETW 记录了 CSI 主设备 1 与 ISP 主设备 2 对 IOMMU 实例 0 的启用和释放。
- 在 `HKLM\SYSTEM\CurrentControlSet\Services\sunxi_vin_camera\Parameters` 下配置 DWORD `UseHwIsp`。缺省或 `0` 使用软件，`1` 优先使用硬件。更改后重新打开流即可。缺少硬件资源或参数加载中断时回退软件。

## 编码联测

VE2 `22.0.0.117` 采用全帧内编码，MP4 在板上内存中封装。按送入编码器的样本时间戳计算，H.264 和 HEVC 在 1080p30 均为 30.03 fps，在 1080p60 分别为 55.03 和 53.55 fps，在 4K 分别为 15.28 和 16.09 fps。7 组测试的 MP4 样本数都与送入帧数相符。高负载时应用会跳过部分相机帧，实际速度还受编码排队和封装收尾影响。

## 复测

在仓库根目录执行 `python3 tests/system/test-camera-isp.py --arm64 --sanitize`。ARM64 比较需要交叉编译器和 `qemu-aarch64`。

用 ARM64 开发者命令行编译[采集测试工具](../../../tests/video/camera-isp-test.cpp)。关闭其他相机应用后，在已经设置 `UseHwIsp=1` 的 A7A 上运行以下命令。

```bat
cl /std:c++17 /EHsc /O2 /W4 /WX tests\video\camera-isp-test.cpp
camera-isp-test all 900 hybrid
camera-isp-test chart 8 hybrid
camera-isp-test controls-all 12 hybrid
camera-isp-test exposure 8 hybrid
camera-isp-test raw13
```

`hybrid` 要求前三档由硬件处理，4K 走 RAW10。`sw` 要求全软件路径。测试工具不更改注册表，不保存画面。后四项需要相机控制器的写权限，会临时设置传感器测试图，并读回确认恢复。连续采集把大于正常周期 1.5 倍的时间戳间隔单独计为 `gaps`。

参考 [Radxa BSP 的 ISP600 寄存器定义](https://github.com/radxa/allwinner-bsp/blob/65cfe558f1b1fee58e1f128378b98e3ac206500f/drivers/vin/vin-isp/isp600/isp600_reg_cfg.h) 和 [DMA140 启动流程](https://github.com/radxa/allwinner-bsp/blob/65cfe558f1b1fee58e1f128378b98e3ac206500f/drivers/vin/vin-video/vin_video.c)。
