/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <ntddk.h>
#include <windef.h>
#include <ks.h>
#include <ksmedia.h>
#include "cam_kernel_interface.h"
#include "isp_bayer.h"
#include "isp_3a.h"

#define AVS_TAG                 'vAcS'
#define AVS_FRAME_TIME_30FPS    333333LL    /* 100 ns units -> 30.000 fps */
#define AVS_FRAME_TIME_60FPS    166666LL    /* 100 ns units -> 60.000 fps */
#define AVS_FMT_NV12            1u          /* SunxiVinFmtNv12 (HW ISP0 + VIPP0 output) */
#define AVS_FMT_RAW10           4u          /* SunxiVinFmtRaw10 */
#define AVS_MAX_WORKERS         6u          /* + calling thread = up to 7 active cores on 8-core A733 */
#define AVS_MAX_BANDS           (AVS_MAX_WORKERS + 1u)
#define AVS_MIN_MT_HEIGHT       480u        /* enable work-stealing pool for 720p/1080p/4K */

typedef struct _AVS_DEVICE_CTX {
    PKSDEVICE KsDevice;
    SUNXI_CAMERA_KERNEL_INTERFACE Cam;
    BOOLEAN HaveCam;
    SUNXI_CAMERA_CAPS Caps;
    SUNXI_ISP_PARAMS Isp;
    SUNXI_ISP_3A_STATE Ae;
    LONG ManualExposureEv;      /* cached user EV [-11..-1] when ManualExposure is true */
    KSPIN_LOCK CtrlLock;
    /* Coalescing async 3A I2C workitem (all state protected by CtrlLock) */
    PIO_WORKITEM AeWorkItem;
    BOOLEAN AeWorkPending;
    BOOLEAN AeWorkRunning;
    BOOLEAN AeWorkShutdown;
    BOOLEAN AeRetry;
    BOOLEAN AeStreaming;
    KEVENT AeWorkIdleEvent;
} AVS_DEVICE_CTX;

typedef struct _AVS_ISP_JOB {
    const uint8_t *SrcRaw;
    uint32_t SrcW;
    uint32_t SrcH;
    uint32_t SrcStrideBytes;
    uint8_t *DstY;
    uint8_t *DstUv;
    uint32_t DstW;
    uint32_t DstH;
    uint32_t DstStrideY;
    uint32_t DstStrideUv;
    SUNXI_ISP_PARAMS Params;
    uint32_t ChunkH;
    volatile LONG NextBandY;
} AVS_ISP_JOB;

struct _AVS_PIN_CTX;

typedef struct _AVS_ISP_WORKER {
    struct _AVS_PIN_CTX *Pin;
    PKTHREAD ThreadObj;
    KEVENT StartEvent;
    KEVENT DoneEvent;
    volatile LONG StopFlag;
    BOOLEAN Ok;
    SUNXI_ISP_STATS Stats;
} AVS_ISP_WORKER;

typedef struct _AVS_PIN_CTX {
    AVS_DEVICE_CTX *Dev;
    PKSPIN Pin;
    ULONG OutWidth;
    ULONG OutHeight;
    ULONG RawWidth;
    ULONG RawHeight;
    ULONG TargetFps;
    LONGLONG FrameDuration;     /* 100 ns units */
    ULONG FrameBytes;
    ULONG FrameIndex;
    BOOLEAN Running;
    BOOLEAN NotifyOnFrame;        /* V4 parent wakes KS when DMA completes */
    BOOLEAN UseHwIsp;           /* TRUE when parent streams HW ISP0+VIPP0 NV12 directly */
    EX_RUNDOWN_REF ProcessRundown;
    BOOLEAN ProcessRundownArmed;
    /* Hardware timestamp & drop tracking */
    LARGE_INTEGER QpcFreq;
    ULONGLONG BaseQpc;
    BOOLEAN HaveBaseQpc;
    LONGLONG LastPts;
    ULONG LastSequence;
    BOOLEAN HaveLastSequence;
    ULONGLONG TotalSeqDrops;
    ULONG BaseDriverDrops;
    BOOLEAN HaveBaseDriverDrops;
    /* Persistent multi-core ISP band worker pool */
    ULONG WorkerCount;
    AVS_ISP_JOB IspJob;
    AVS_ISP_WORKER Workers[AVS_MAX_WORKERS];
} AVS_PIN_CTX;

/* Queue a coalesced asynchronous SetExposureGain I2C transaction. */
VOID AvsQueueExposureGain(_Inout_ AVS_DEVICE_CTX *Dev);

/* KS property sets for CameraControl + VideoProcAmp (defined in cam_avs_props.c). */
extern const KSPROPERTY_SET g_AvsFilterPropSets[2];
