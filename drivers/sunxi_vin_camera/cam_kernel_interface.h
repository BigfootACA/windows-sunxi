/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <ntddk.h>

/*
 * Kernel-mode stream interface exported by sunxi_vin_camera.sys (ACPI\RADXA930)
 * on its static child PDO (SUNXI\VIN_AVSTREAM) for consumption by
 * sunxi_cam_avstream.sys (Windows AVStream / FrameServer camera minidriver).
 */

/* {C930F202-9300-4E12-8B93-557200000930} */
DEFINE_GUID(GUID_SUNXI_CAMERA_KERNEL_INTERFACE,
    0xc930f202, 0x9300, 0x4e12, 0x8b, 0x93, 0x55, 0x72, 0x00, 0x00, 0x09, 0x30);

#define SUNXI_CAMERA_KERNEL_INTERFACE_VERSION   4u
#define SUNXI_CAMERA_AVSTREAM_HWID              L"SUNXI\\VIN_AVSTREAM"

typedef struct _SUNXI_CAMERA_CAPS {
    ULONG SensorChipId;
    ULONG HasSensor;
    ULONG NativeWidth;
    ULONG NativeHeight;
    ULONG NativeVts;
    ULONG NativeLineTimeNs;
    ULONG HwIspAvailable;       /* 1 if ISP0 + VIPP0 ACPI resources mapped */
    ULONG HwIspEnabled;         /* 1 if HwIspAvailable and registry UseHwIsp != 0 */
} SUNXI_CAMERA_CAPS;

typedef struct _SUNXI_CAMERA_MODE_INFO {
    ULONG Width;
    ULONG Height;
    ULONG Fps;
    ULONG Vts;
    ULONG Hts;
    ULONG LineTimeNs;
    ULONG RawStrideBytes;
    ULONG FrameBytes;
} SUNXI_CAMERA_MODE_INFO;

/* Version 1 callbacks */
typedef NTSTATUS (*PFN_SUNXI_CAM_START_STREAM)(
    _In_ PVOID Context,
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ ULONG Format);

typedef VOID (*PFN_SUNXI_CAM_STOP_STREAM)(
    _In_ PVOID Context);

typedef NTSTATUS (*PFN_SUNXI_CAM_DEQUEUE_FRAME)(
    _In_ PVOID Context,
    _In_ ULONG TimeoutMs,
    _Out_writes_bytes_(BufferBytes) PVOID OutBuffer,
    _In_ ULONG BufferBytes,
    _Out_ PULONG SequenceOut,
    _Out_ PULONGLONG TimestampQpcOut,
    _Out_ PULONG BytesUsedOut);

typedef NTSTATUS (*PFN_SUNXI_CAM_SET_EXP_GAIN)(
    _In_ PVOID Context,
    _In_ ULONG ExposureLines,
    _In_ ULONG Gain16);

typedef VOID (*PFN_SUNXI_CAM_QUERY_CAPS)(
    _In_ PVOID Context,
    _Out_ SUNXI_CAMERA_CAPS *CapsOut);

/* Version 2 zero-copy & multi-mode callbacks */
typedef NTSTATUS (*PFN_SUNXI_CAM_START_STREAM_EX)(
    _In_ PVOID Context,
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ ULONG Fps,
    _In_ ULONG Format);

typedef NTSTATUS (*PFN_SUNXI_CAM_ACQUIRE_FRAME)(
    _In_ PVOID Context,
    _In_ ULONG TimeoutMs,
    _Out_ PULONG SlotIndexOut,
    _Out_ PVOID *RawPtrOut,
    _Out_ PULONG RawStrideBytesOut,
    _Out_ PULONG BytesUsedOut,
    _Out_ PULONG SequenceOut,
    _Out_ PULONGLONG TimestampQpcOut,
    _Out_ PULONG DroppedCountOut);

typedef VOID (*PFN_SUNXI_CAM_RELEASE_FRAME)(
    _In_ PVOID Context,
    _In_ ULONG SlotIndex);

typedef NTSTATUS (*PFN_SUNXI_CAM_QUERY_MODE_INFO)(
    _In_ PVOID Context,
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ ULONG Fps,
    _Out_ SUNXI_CAMERA_MODE_INFO *ModeOut);

/* V3. Call between AcquireFrame and ReleaseFrame. TRUE means this frame
 * can be used for feedback with the supplied Q8 gains. Never waits on I2C. */
typedef BOOLEAN (*PFN_SUNXI_CAM_SET_WB)(
    _In_ PVOID Context, _In_ ULONG Red, _In_ ULONG Green, _In_ ULONG Blue);

/* V4. The callback runs at DISPATCH_LEVEL. AcquireFrame with TimeoutMs
 * zero polls the ring. StopStream unregisters and drains notifications. */
typedef VOID (*PFN_SUNXI_CAM_FRAME_READY)(_In_ PVOID NotifyContext);
typedef NTSTATUS (*PFN_SUNXI_CAM_REGISTER_READY)(
    _In_ PVOID Context, _In_ PFN_SUNXI_CAM_FRAME_READY Notify, _In_ PVOID NotifyContext);

typedef struct _SUNXI_CAMERA_KERNEL_INTERFACE {
    INTERFACE Header;
    PFN_SUNXI_CAM_START_STREAM StartStream;
    PFN_SUNXI_CAM_STOP_STREAM StopStream;
    PFN_SUNXI_CAM_DEQUEUE_FRAME DequeueFrame;
    PFN_SUNXI_CAM_SET_EXP_GAIN SetExposureGain;
    PFN_SUNXI_CAM_QUERY_CAPS QueryCaps;
    /* Version 2 extensions */
    PFN_SUNXI_CAM_START_STREAM_EX StartStreamEx;
    PFN_SUNXI_CAM_ACQUIRE_FRAME AcquireFrame;
    PFN_SUNXI_CAM_RELEASE_FRAME ReleaseFrame;
    PFN_SUNXI_CAM_QUERY_MODE_INFO QueryModeInfo;
    /* Version 3 extension */
    PFN_SUNXI_CAM_SET_WB SetWhiteBalance;
    /* Version 4 extension */
    PFN_SUNXI_CAM_REGISTER_READY RegisterFrameReady;
} SUNXI_CAMERA_KERNEL_INTERFACE;
