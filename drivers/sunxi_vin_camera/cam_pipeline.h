/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include "vin_hw.h"
#include "mipi_csi_hw.h"
#include "isp_hw.h"
#include "vipp_hw.h"
#include "imx214.h"

#define FILE_DEVICE_SUNXI_CAM           0x802Bu
#define IOCTL_SUNXI_CAM_CAPTURE         CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_CAM_START_STREAM    CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_CAM_DEQUEUE_FRAME   CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_CAM_STOP_STREAM     CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_CAM_QUERY_STATS     CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_CAM_DIAG            CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_CAM_SENSOR_CTRL     CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

typedef struct _SUNXI_CAM_DIAG_OUT {
    ULONG SensorChipId;
    ULONG MipiId;
    ULONG CsiId;
    ULONG DmaIndex;
    ULONG HasFrontEnd;          /* bit0=CCU, bit1=MipiTop, bit2=MipiPhy, bit3=MipiPort, bit4=Csi, bit5=I2c, bit6=Isp0, bit7=Vipp0 */
    ULONG IommuActive;
    SUNXI_MIPI_CSI_DIAG Front;
    ULONG DmaTop;
    ULONG DmaCh0En;
    ULONG DmaCh0CapSta;
    ULONG DmaCh0IntEn;
    ULONG DmaCh0IntSta;
    ULONG DmaCh0LineCnt;
    ULONG DmaCh0F0Bufa;
    /* Hardware ISP0 + VIPP0 diagnostics (zero if absent) */
    ULONG IspVerRaw;
    ULONG IspMaxSize;
    ULONG IspFeatures;
    ULONG IspIntSta;
    ULONG IspInter0;
    ULONG IspInter1;
    ULONG IspInter2;
    ULONG VippVerRaw;
    ULONG VippFeatures;
    ULONG VippIntSta;
    ULONG HwIspActive;
} SUNXI_CAM_DIAG_OUT;

typedef struct _SUNXI_CAM_SENSOR_CTRL_REQ {
    ULONG Op;                   /* 0=SetExpGain, 1=ReadReg, 2=WriteReg */
    ULONG Param1;               /* ExposureLines (Op=0) or RegAddr (Op=1,2) */
    ULONG Param2;               /* Gain16 (Op=0) or RegVal (Op=2) */
} SUNXI_CAM_SENSOR_CTRL_REQ;

typedef struct _SUNXI_CAM_SENSOR_CTRL_OUT {
    ULONG Value;
} SUNXI_CAM_SENSOR_CTRL_OUT;

typedef struct _CAM_MMIO {
    PUCHAR Va;
    SIZE_T Bytes;
} CAM_MMIO;

typedef struct _CAM_PIPELINE {
    CAM_MMIO Ccu;
    CAM_MMIO Top;
    CAM_MMIO MipiTop;
    CAM_MMIO MipiPhy;
    CAM_MMIO MipiPort;
    CAM_MMIO CsiParser;
    CAM_MMIO Isp0;
    CAM_MMIO Vipp0;
    ULONG MipiId;
    ULONG CsiId;
    IMX214_SENSOR Sensor;
    BOOLEAN FrontActive;
    BOOLEAN IspActive;
    SUNXI_ISP_VERSION IspVer;
    ULONG VippVerRaw;
    ULONG VippFeatures;
} CAM_PIPELINE;

uint32_t CamMmioRead32(void *ctx, uint32_t off);
void CamMmioWrite32(void *ctx, uint32_t off, uint32_t val);

static __inline SUNXI_VIN_HW_IO CamMakeIo(CAM_MMIO *m)
{
    SUNXI_VIN_HW_IO io = { m, CamMmioRead32, CamMmioWrite32 };
    return io;
}

NTSTATUS CamPipelinePrepare(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST Raw,
    _In_ WDFCMRESLIST Translated,
    _Inout_ CAM_PIPELINE *Pipe,
    _Out_ CAM_MMIO *DmaOut,
    _Out_ PULONG DmaIndexOut);

VOID CamPipelineRelease(
    _Inout_ CAM_PIPELINE *Pipe,
    _Inout_ CAM_MMIO *Dma);

VOID CamPipelineProbeIsp(_Inout_ CAM_PIPELINE *Pipe);

NTSTATUS CamPipelineStartFront(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ ULONG DmaIndex,
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ ULONG Format,
    _In_ BOOLEAN Continuous);

struct _CAM_FRAME_MGR;

NTSTATUS CamPipelinePrepareIspBuffers(
    _Inout_ struct _CAM_FRAME_MGR *FrameMgr,
    _In_ ULONG SensorW,
    _In_ ULONG SensorH,
    _In_ ULONG OutW,
    _In_ ULONG OutH,
    _Out_ SUNXI_VIN_ISP600_ADDRS *IspAddrsOut);

NTSTATUS CamPipelineStartFrontIsp0(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ ULONG DmaIndex,
    _In_ const SUNXI_VIN_ISP600_ADDRS *IspAddrs,
    _In_ ULONGLONG VippLoadDma);

VOID CamPipelineStartCsiParser(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ BOOLEAN Continuous);

NTSTATUS CamPipelineStartSensor(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ ULONG Width,
    _In_ ULONG Height);

VOID CamPipelineStop(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ BOOLEAN Powered);

VOID CamPipelineReadDiag(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ CAM_MMIO *Dma,
    _In_ ULONG DmaIndex,
    _In_ BOOLEAN IommuActive,
    _Out_ SUNXI_CAM_DIAG_OUT *Out);
