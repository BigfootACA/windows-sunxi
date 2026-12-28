/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cam_pipeline.h"
#include "cam_frames.h"
#include "../../lib/sunxi_common/sunxi_common.h"

/* Default parser/ISP routing when ACPI only provides CSIC_TOP + CSIC_DMA. */
#define CAM_ROUTE_DEFAULT_PARSER    1u
#define CAM_ROUTE_DEFAULT_ISP       1u

uint32_t CamMmioRead32(void *ctx, uint32_t off)
{
    CAM_MMIO *m = (CAM_MMIO *)ctx;
    if (!m || !m->Va || off + 4u > m->Bytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(m->Va + off));
}

void CamMmioWrite32(void *ctx, uint32_t off, uint32_t val)
{
    CAM_MMIO *m = (CAM_MMIO *)ctx;
    if (!m || !m->Va || off + 4u > m->Bytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(m->Va + off), val);
}

static VOID CamUnmap(CAM_MMIO *m)
{
    if (m->Va) MmUnmapIoSpace(m->Va, m->Bytes);
    m->Va = NULL;
    m->Bytes = 0u;
}

static NTSTATUS CamMap(CAM_MMIO *m, PCM_PARTIAL_RESOURCE_DESCRIPTOR mem)
{
    if (m->Va) return STATUS_SUCCESS;
    m->Va = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!m->Va) return STATUS_INSUFFICIENT_RESOURCES;
    m->Bytes = mem->u.Memory.Length;
    return STATUS_SUCCESS;
}

NTSTATUS CamPipelinePrepare(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST Raw,
    _In_ WDFCMRESLIST Translated,
    _Inout_ CAM_PIPELINE *Pipe,
    _Out_ CAM_MMIO *DmaOut,
    _Out_ PULONG DmaIndexOut)
{
    RtlZeroMemory(Pipe, sizeof(*Pipe));
    RtlZeroMemory(DmaOut, sizeof(*DmaOut));
    *DmaIndexOut = 0u;
    Pipe->MipiId = CAM_ROUTE_DEFAULT_PARSER;
    Pipe->CsiId = CAM_ROUTE_DEFAULT_PARSER;

    ULONG memIdx = 0u;
    BOOLEAN foundDma = FALSE;
    NTSTATUS status = STATUS_SUCCESS;

    for (;;) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR memT = SunxiResource(Translated, CmResourceTypeMemory, 0, memIdx);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR memR = SunxiResource(Raw, CmResourceTypeMemory, 0, memIdx);
        if (!memT || !memR) break;
        ++memIdx;

        const uint64_t phys = (uint64_t)memR->u.Memory.Start.QuadPart;
        const ULONG len = memT->u.Memory.Length;
        uint32_t dmaIdx = 0u;

        if (SunxiVinDmaIndexFromPhys(phys, &dmaIdx) && len >= CSIC_DMA_WINDOW_MIN) {
            status = CamMap(DmaOut, memT);
            if (!NT_SUCCESS(status)) goto Fail;
            *DmaIndexOut = dmaIdx;
            foundDma = TRUE;
        } else if (phys == CSIC_TOP_PHYS && len >= CSIC_TOP_WINDOW_MIN) {
            status = CamMap(&Pipe->Top, memT);
            if (!NT_SUCCESS(status)) goto Fail;
        } else if (phys == CSIC_CCU_PHYS && len >= CSIC_CCU_WINDOW_MIN) {
            status = CamMap(&Pipe->Ccu, memT);
            if (!NT_SUCCESS(status)) goto Fail;
        } else if (phys == MIPI_COMBO_TOP_PHYS && len >= MIPI_COMBO_TOP_WINDOW_MIN) {
            status = CamMap(&Pipe->MipiTop, memT);
            if (!NT_SUCCESS(status)) goto Fail;
        } else if (phys >= MIPI_COMBO_PHY0_PHYS &&
                   phys < MIPI_COMBO_PHY0_PHYS + (uint64_t)MIPI_COMBO_MAX * MIPI_COMBO_PHY_STRIDE &&
                   ((phys - MIPI_COMBO_PHY0_PHYS) % MIPI_COMBO_PHY_STRIDE) == 0u &&
                   len >= MIPI_COMBO_PHY_WINDOW_MIN) {
            status = CamMap(&Pipe->MipiPhy, memT);
            if (!NT_SUCCESS(status)) goto Fail;
            Pipe->MipiId = (ULONG)((phys - MIPI_COMBO_PHY0_PHYS) / MIPI_COMBO_PHY_STRIDE);
        } else if (phys >= MIPI_COMBO_PORT0_PHYS &&
                   phys < MIPI_COMBO_PORT0_PHYS + (uint64_t)MIPI_COMBO_MAX * MIPI_COMBO_PORT_STRIDE &&
                   ((phys - MIPI_COMBO_PORT0_PHYS) % MIPI_COMBO_PORT_STRIDE) == 0u &&
                   len >= MIPI_COMBO_PORT_WINDOW_MIN) {
            status = CamMap(&Pipe->MipiPort, memT);
            if (!NT_SUCCESS(status)) goto Fail;
            Pipe->MipiId = (ULONG)((phys - MIPI_COMBO_PORT0_PHYS) / MIPI_COMBO_PORT_STRIDE);
        } else if (phys >= CSI_PARSER0_PHYS &&
                   phys < CSI_PARSER0_PHYS + (uint64_t)CSI_PARSER_MAX * CSI_PARSER_STRIDE &&
                   ((phys - CSI_PARSER0_PHYS) % CSI_PARSER_STRIDE) == 0u &&
                   len >= CSI_PARSER_WINDOW_MIN) {
            status = CamMap(&Pipe->CsiParser, memT);
            if (!NT_SUCCESS(status)) goto Fail;
            Pipe->CsiId = (ULONG)((phys - CSI_PARSER0_PHYS) / CSI_PARSER_STRIDE);
        } else if (phys == ISP0_PHYS && len >= ISP0_WINDOW_MIN) {
            status = CamMap(&Pipe->Isp0, memT);
            if (!NT_SUCCESS(status)) goto Fail;
        } else if (phys == VIPP0_PHYS && len >= VIPP0_WINDOW_MIN) {
            status = CamMap(&Pipe->Vipp0, memT);
            if (!NT_SUCCESS(status)) goto Fail;
        }
    }

    if (!foundDma) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Fail;
    }

    status = Imx214OpenResources(Device, Translated, &Pipe->Sensor);
    if (!NT_SUCCESS(status)) goto Fail;

    TraceLoggingWrite(SunxiTrace, "SunxiCamResources",
        TraceLoggingUInt32(*DmaIndexOut, "Dma"),
        TraceLoggingUInt32(Pipe->MipiId, "Mipi"),
        TraceLoggingUInt32(Pipe->CsiId, "Csi"),
        TraceLoggingBoolean(Pipe->Top.Va != NULL, "CsicTop"),
        TraceLoggingBoolean(Pipe->Ccu.Va != NULL, "CsicCcu"),
        TraceLoggingBoolean(Pipe->MipiPhy.Va != NULL, "MipiPhy"),
        TraceLoggingBoolean(Pipe->MipiPort.Va != NULL, "MipiPort"),
        TraceLoggingBoolean(Pipe->CsiParser.Va != NULL, "CsiParser"),
        TraceLoggingBoolean(Pipe->Isp0.Va != NULL, "Isp0"),
        TraceLoggingBoolean(Pipe->Vipp0.Va != NULL, "Vipp0"),
        TraceLoggingBoolean(Pipe->Sensor.I2c != NULL, "SensorI2c"));
    return STATUS_SUCCESS;

Fail:
    CamPipelineRelease(Pipe, DmaOut);
    return status;
}

VOID CamPipelineRelease(
    _Inout_ CAM_PIPELINE *Pipe,
    _Inout_ CAM_MMIO *Dma)
{
    Imx214CloseResources(&Pipe->Sensor);
    CamUnmap(&Pipe->Vipp0);
    CamUnmap(&Pipe->Isp0);
    CamUnmap(&Pipe->CsiParser);
    CamUnmap(&Pipe->MipiPort);
    CamUnmap(&Pipe->MipiPhy);
    CamUnmap(&Pipe->MipiTop);
    CamUnmap(&Pipe->Top);
    CamUnmap(&Pipe->Ccu);
    CamUnmap(Dma);
    Pipe->FrontActive = FALSE;
    Pipe->IspActive = FALSE;
}

VOID CamPipelineProbeIsp(_Inout_ CAM_PIPELINE *Pipe)
{
    if (!Pipe) return;
    /* Ensure CSIC internal ISP/POST0 sub-clocks are open before touching ISP0/VIPP0 MMIO. */
    if (Pipe->Ccu.Va) {
        SUNXI_VIN_HW_IO ccuIo = CamMakeIo(&Pipe->Ccu);
        SUNXI_VIN_HW_IO topIo = CamMakeIo(&Pipe->Top);
        SunxiVinCsicEnable(&ccuIo, Pipe->Top.Va ? &topIo : NULL, Pipe->MipiId, Pipe->CsiId, 0u);
    }
    if (Pipe->Isp0.Va) {
        SUNXI_VIN_HW_IO ispIo = CamMakeIo(&Pipe->Isp0);
        if (SunxiIspReadVersion(&ispIo, &Pipe->IspVer)) {
            TraceLoggingWrite(SunxiTrace, "SunxiCamIspProbe",
                TraceLoggingHexUInt32(Pipe->IspVer.RawVer, "IspVerRaw"),
                TraceLoggingUInt32(Pipe->IspVer.BigVer, "IspBigVer"),
                TraceLoggingUInt32(Pipe->IspVer.SmallVer, "IspSmallVer"),
                TraceLoggingUInt32(Pipe->IspVer.MaxWidth, "IspMaxW"),
                TraceLoggingUInt32(Pipe->IspVer.MaxHeight, "IspMaxH"),
                TraceLoggingHexUInt32(Pipe->IspVer.Features, "IspFeatures"));
        }
    }
    if (Pipe->Vipp0.Va) {
        SUNXI_VIN_HW_IO vippIo = CamMakeIo(&Pipe->Vipp0);
        uint32_t big = 0u, small = 0u, feat = 0u;
        if (SunxiVippReadVersion(&vippIo, &big, &small, &feat)) {
            Pipe->VippVerRaw = (big << 12u) | (small & 0xFFFu);
            Pipe->VippFeatures = feat;
            TraceLoggingWrite(SunxiTrace, "SunxiCamVippProbe",
                TraceLoggingHexUInt32(Pipe->VippVerRaw, "VippVerRaw"),
                TraceLoggingUInt32(big, "VippBigVer"),
                TraceLoggingUInt32(small, "VippSmallVer"),
                TraceLoggingHexUInt32(feat, "VippFeatures"));
        }
    }
}

static uint32_t MipiDtForFormat(ULONG Format)
{
    switch ((SUNXI_VIN_FORMAT)Format) {
    case SunxiVinFmtRaw10:  return MIPI_CSI2_DT_RAW10;
    case SunxiVinFmtRgb565: return MIPI_CSI2_DT_RGB565;
    case SunxiVinFmtYuyv:   return MIPI_CSI2_DT_YUV422_8;
    default:                return MIPI_CSI2_DT_RAW10;
    }
}

NTSTATUS CamPipelineStartFront(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ ULONG DmaIndex,
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ ULONG Format,
    _In_ BOOLEAN Continuous)
{
    /* 1. Put sensor in standby (LP-11) before arming MIPI PHY and CSI parser. */
    if (Pipe->Sensor.I2c) {
        (VOID)Imx214Standby(&Pipe->Sensor);
    }

    /* 2. Enable CSIC internal CCU sub-clocks and CSIC_TOP bridge/route. */
    SUNXI_VIN_HW_IO ccuIo = CamMakeIo(&Pipe->Ccu);
    SUNXI_VIN_HW_IO topIo = CamMakeIo(&Pipe->Top);
    SunxiVinCsicEnable(Pipe->Ccu.Va ? &ccuIo : NULL,
                       Pipe->Top.Va ? &topIo : NULL,
                       Pipe->MipiId, Pipe->CsiId, DmaIndex);
    if (Pipe->Top.Va) {
        (VOID)SunxiVinTopRoute(&topIo, DmaIndex, CAM_ROUTE_DEFAULT_ISP, 0u, Pipe->CsiId, 0u);
    }

    /* 3. Enable CSI Parser (MCSI mode, FMT_RAW=0, output size). */
    if (Pipe->CsiParser.Va) {
        SUNXI_VIN_HW_IO csiIo = CamMakeIo(&Pipe->CsiParser);
        SunxiCsiParserStart(&csiIo, Width, Height, 0u, Continuous ? true : false);
    }

    /* 4. Enable MIPI Combo Top + PHY + Port (4-lane D-PHY, RAW10 DT=0x2B, settle=0x28). */
    if (Pipe->MipiPhy.Va && Pipe->MipiPort.Va) {
        SUNXI_VIN_HW_IO mtopIo = CamMakeIo(&Pipe->MipiTop);
        SUNXI_VIN_HW_IO mphyIo = CamMakeIo(&Pipe->MipiPhy);
        SUNXI_VIN_HW_IO mprtIo = CamMakeIo(&Pipe->MipiPort);
        SunxiMipiComboStart(Pipe->MipiTop.Va ? &mtopIo : NULL,
                            &mphyIo, &mprtIo,
                            Pipe->MipiId, 4u, MipiDtForFormat(Format), 0x28u);
    }

    Pipe->FrontActive = TRUE;
    Pipe->IspActive = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS CamPipelinePrepareIspBuffers(
    _Inout_ CAM_FRAME_MGR *FrameMgr,
    _In_ ULONG SensorW,
    _In_ ULONG SensorH,
    _In_ ULONG OutW,
    _In_ ULONG OutH,
    _Out_ SUNXI_VIN_ISP600_ADDRS *IspAddrsOut)
{
    RtlZeroMemory(IspAddrsOut, sizeof(*IspAddrsOut));
    NTSTATUS status = CamFrameMgrAllocIspWorkspace(FrameMgr, VIN_ISP600_WORKSPACE_BYTES);
    if (!NT_SUCCESS(status) ||
        !SunxiVinIsp600Addresses(FrameMgr->IspWs.Dma, FrameMgr->IspWs.Bytes, IspAddrsOut)) {
        CamFrameMgrFreeIspWorkspace(FrameMgr, TRUE);
        return NT_SUCCESS(status) ? STATUS_INSUFFICIENT_RESOURCES : status;
    }

    SUNXI_ISP_CFG ispCfg;
    SunxiIspDefaultCfg(&ispCfg, SensorW, SensorH);
    ispCfg.ModuleBypass1 |= ISP600_MOD1_GAMMA_EN;
    PUCHAR wsVa = FrameMgr->IspWs.Va;
    PUCHAR tmplVa = wsVa + VIN_ISP600_TEMPLATE_OFFSET;
    PUCHAR load0Va = wsVa + VIN_ISP600_LOAD0_OFFSET;
    PUCHAR load1Va = wsVa + VIN_ISP600_LOAD1_OFFSET;
    PUCHAR sharedVa = wsVa + VIN_ISP600_SAVE_BYTES;
    /* Use the same daylight preset as AVStream until the first WB update. */
    if (!SunxiIspBuildLoadBuf((uint32_t *)tmplVa, VIN_ISP600_IMAGE_BYTES, &ispCfg) ||
        !SunxiIspSetWbGains((uint32_t *)tmplVa, VIN_ISP600_IMAGE_BYTES, 360u, 256u, 256u, 410u) ||
        !SunxiIspBuildSaveLoadBuf((uint32_t *)sharedVa, VIN_ISP600_SHARED_BYTES, ispCfg.BayerFmt)) {
        CamFrameMgrFreeIspWorkspace(FrameMgr, TRUE);
        return STATUS_INVALID_PARAMETER;
    }
    RtlCopyMemory(load0Va, tmplVa, VIN_ISP600_IMAGE_BYTES);
    RtlCopyMemory(load1Va, tmplVa, VIN_ISP600_IMAGE_BYTES);
    if (FrameMgr->IspWs.Kind == CamFramesIommu) {
        CamCacheCleanInvalidate(wsVa, FrameMgr->IspWs.Bytes);
    }
    KeMemoryBarrier();

    SUNXI_VIPP_CFG vippCfg;
    SunxiVippDefaultCfg(&vippCfg, SensorW, SensorH, OutW, OutH);
    PUCHAR vippVa = CamFrameMgrVippLoadVa(FrameMgr);
    if (!vippVa || !SunxiVippBuildLoadBuf((uint32_t *)vippVa, VIPP200_LOAD_BUF_BYTES, &vippCfg)) {
        CamFrameMgrFreeIspWorkspace(FrameMgr, TRUE);
        return STATUS_INVALID_PARAMETER;
    }
    if (FrameMgr->Frames.Kind == CamFramesIommu) {
        CamCacheCleanInvalidate(vippVa, VIPP200_LOAD_BUF_BYTES);
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

NTSTATUS CamPipelineStartFrontIsp0(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ ULONG DmaIndex,
    _In_ const SUNXI_VIN_ISP600_ADDRS *IspAddrs,
    _In_ ULONGLONG VippLoadDma)
{
    if (!Pipe || !Pipe->Isp0.Va || !Pipe->Vipp0.Va || !Pipe->Top.Va || !IspAddrs || !VippLoadDma) {
        return STATUS_NOT_SUPPORTED;
    }

    /* 1. Put sensor in standby (LP-11) before arming MIPI/ISP0/VIPP0. */
    if (Pipe->Sensor.I2c) {
        (VOID)Imx214Standby(&Pipe->Sensor);
    }

    /* 2. Enable CSIC internal CCU sub-clocks, CSIC_TOP, ISP0 route, and F2S0/S2F0 bridge. */
    SUNXI_VIN_HW_IO ccuIo = CamMakeIo(&Pipe->Ccu);
    SUNXI_VIN_HW_IO topIo = CamMakeIo(&Pipe->Top);
    SunxiVinCsicEnable(Pipe->Ccu.Va ? &ccuIo : NULL, &topIo, Pipe->MipiId, Pipe->CsiId, DmaIndex);
    if (!SunxiVinTopRouteIsp0(&topIo, DmaIndex, 0u, Pipe->CsiId, 0u)) {
        return STATUS_INVALID_PARAMETER;
    }
    SunxiVinCsicIspBridgeEnable(Pipe->Ccu.Va ? &ccuIo : NULL, &topIo, true);

    /* 3. Enable MIPI Combo Top + PHY + Port (4-lane D-PHY, sensor always emits RAW10). */
    if (Pipe->MipiPhy.Va && Pipe->MipiPort.Va) {
        SUNXI_VIN_HW_IO mtopIo = CamMakeIo(&Pipe->MipiTop);
        SUNXI_VIN_HW_IO mphyIo = CamMakeIo(&Pipe->MipiPhy);
        SUNXI_VIN_HW_IO mprtIo = CamMakeIo(&Pipe->MipiPort);
        SunxiMipiComboStart(Pipe->MipiTop.Va ? &mtopIo : NULL,
                            &mphyIo, &mprtIo,
                            Pipe->MipiId, 4u, MIPI_CSI2_DT_RAW10, 0x28u);
    }

    /* 4. Start ISP0 (ONLINE) and VIPP0 (ONLINE) before DMA0 and CSI Parser. */
    SUNXI_VIN_HW_IO ispIo = CamMakeIo(&Pipe->Isp0);
    SUNXI_VIN_HW_IO vippIo = CamMakeIo(&Pipe->Vipp0);
    if (!SunxiIspStart(&ispIo, IspAddrs, ISP600_AHB_GAMMA_UPDATE)) {
        SunxiVinCsicIspBridgeEnable(Pipe->Ccu.Va ? &ccuIo : NULL, &topIo, false);
        return STATUS_INVALID_PARAMETER;
    }
    if (!SunxiVippStart(&vippIo, VippLoadDma)) {
        SunxiIspStop(&ispIo);
        SunxiVinCsicIspBridgeEnable(Pipe->Ccu.Va ? &ccuIo : NULL, &topIo, false);
        return STATUS_INVALID_PARAMETER;
    }

    Pipe->FrontActive = TRUE;
    Pipe->IspActive = TRUE;
    return STATUS_SUCCESS;
}

VOID CamPipelineStartCsiParser(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ BOOLEAN Continuous)
{
    if (!Pipe || !Pipe->CsiParser.Va) return;
    SUNXI_VIN_HW_IO csiIo = CamMakeIo(&Pipe->CsiParser);
    SunxiCsiParserStart(&csiIo, Width, Height, 0u, Continuous ? true : false);
}

NTSTATUS CamPipelineStartSensor(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ ULONG Width,
    _In_ ULONG Height)
{
    if (!Pipe->Sensor.I2c) return STATUS_SUCCESS;
    NTSTATUS st = Imx214StartStream(&Pipe->Sensor, Width, Height);
    TraceLoggingWrite(SunxiTrace, "SunxiCamSensorStart",
        TraceLoggingUInt32(Width, "Width"),
        TraceLoggingUInt32(Height, "Height"),
        TraceLoggingNTStatus(st, "Status"));
    return st;
}

VOID CamPipelineStop(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ BOOLEAN Powered)
{
    /* BSP ONLINE close order: DMA is drained by the caller. Stop the
     * scaler, ISP, parser and MIPI before putting the sensor in standby.
     * Otherwise the ISP can observe a truncated final input frame. */
    if (Powered && Pipe->IspActive) {
        if (Pipe->Vipp0.Va) {
            SUNXI_VIN_HW_IO vippIo = CamMakeIo(&Pipe->Vipp0);
            SunxiVippStop(&vippIo);
        }
        if (Pipe->Isp0.Va) {
            SUNXI_VIN_HW_IO ispIo = CamMakeIo(&Pipe->Isp0);
            SunxiIspStop(&ispIo);
        }
    }
    if (Powered && Pipe->FrontActive) {
        if (Pipe->CsiParser.Va) {
            SUNXI_VIN_HW_IO csiIo = CamMakeIo(&Pipe->CsiParser);
            SunxiCsiParserStop(&csiIo);
        }
        if (Pipe->MipiPhy.Va || Pipe->MipiPort.Va) {
            SUNXI_VIN_HW_IO mphyIo = CamMakeIo(&Pipe->MipiPhy);
            SUNXI_VIN_HW_IO mprtIo = CamMakeIo(&Pipe->MipiPort);
            SunxiMipiComboStop(Pipe->MipiPhy.Va ? &mphyIo : NULL,
                               Pipe->MipiPort.Va ? &mprtIo : NULL);
        }
    }
    if (Powered && Pipe->IspActive) {
        SUNXI_VIN_HW_IO ccuIo = CamMakeIo(&Pipe->Ccu);
        SUNXI_VIN_HW_IO topIo = CamMakeIo(&Pipe->Top);
        SunxiVinCsicIspBridgeEnable(Pipe->Ccu.Va ? &ccuIo : NULL,
                                    Pipe->Top.Va ? &topIo : NULL, false);
    }
    if (Powered && Pipe->Sensor.I2c && Pipe->Sensor.Streaming) {
        (VOID)Imx214Standby(&Pipe->Sensor);
    }
    Pipe->FrontActive = FALSE;
    Pipe->IspActive = FALSE;
}

VOID CamPipelineReadDiag(
    _Inout_ CAM_PIPELINE *Pipe,
    _In_ CAM_MMIO *Dma,
    _In_ ULONG DmaIndex,
    _In_ BOOLEAN IommuActive,
    _Out_ SUNXI_CAM_DIAG_OUT *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));
    Out->MipiId = Pipe->MipiId;
    Out->CsiId = Pipe->CsiId;
    Out->DmaIndex = DmaIndex;
    Out->IommuActive = IommuActive ? 1u : 0u;
    Out->HasFrontEnd =
        (Pipe->Ccu.Va ? 1u : 0u) |
        (Pipe->MipiTop.Va ? 2u : 0u) |
        (Pipe->MipiPhy.Va ? 4u : 0u) |
        (Pipe->MipiPort.Va ? 8u : 0u) |
        (Pipe->CsiParser.Va ? 16u : 0u) |
        (Pipe->Sensor.I2c ? 32u : 0u) |
        (Pipe->Isp0.Va ? 64u : 0u) |
        (Pipe->Vipp0.Va ? 128u : 0u);

    if (Pipe->Sensor.I2c) {
        USHORT id = 0u;
        if (NT_SUCCESS(Imx214Probe(&Pipe->Sensor, &id))) {
            Out->SensorChipId = id;
        }
    }

    SUNXI_VIN_HW_IO ccuIo = CamMakeIo(&Pipe->Ccu);
    SUNXI_VIN_HW_IO topIo = CamMakeIo(&Pipe->Top);
    SUNXI_VIN_HW_IO mphyIo = CamMakeIo(&Pipe->MipiPhy);
    SUNXI_VIN_HW_IO mprtIo = CamMakeIo(&Pipe->MipiPort);
    SUNXI_VIN_HW_IO csiIo = CamMakeIo(&Pipe->CsiParser);
    SunxiMipiCsiReadDiag(Pipe->Ccu.Va ? &ccuIo : NULL,
                         Pipe->Top.Va ? &topIo : NULL,
                         Pipe->MipiPhy.Va ? &mphyIo : NULL,
                         Pipe->MipiPort.Va ? &mprtIo : NULL,
                         Pipe->CsiParser.Va ? &csiIo : NULL,
                         &Out->Front);

    if (Dma && Dma->Va) {
        Out->DmaTop = CamMmioRead32(Dma, CSIC_DMA_TOP_REG);
        Out->DmaCh0En = CamMmioRead32(Dma, CSIC_DMA_CH0_EN_REG);
        Out->DmaCh0CapSta = CamMmioRead32(Dma, CSIC_DMA_CH0_CAP_STA_REG);
        Out->DmaCh0IntEn = CamMmioRead32(Dma, CSIC_DMA_CH0_INT_EN_REG);
        Out->DmaCh0IntSta = CamMmioRead32(Dma, CSIC_DMA_CH0_INT_STA_REG);
        Out->DmaCh0LineCnt = CamMmioRead32(Dma, CSIC_DMA_CH0_LINE_CNT_REG);
        Out->DmaCh0F0Bufa = CamMmioRead32(Dma, CSIC_DMA_CH0_F0_BUFA_REG);
    }

    Out->HwIspActive = Pipe->IspActive ? 1u : 0u;
    if (Pipe->Isp0.Va) {
        Out->IspVerRaw = Pipe->IspVer.RawVer;
        Out->IspMaxSize = (Pipe->IspVer.MaxHeight << 16u) | Pipe->IspVer.MaxWidth;
        Out->IspFeatures = Pipe->IspVer.Features;
        Out->IspIntSta = CamMmioRead32(&Pipe->Isp0, ISP600_AHB0_INT_STATUS_REG);
        Out->IspInter0 = CamMmioRead32(&Pipe->Isp0, ISP600_AHB0_INTER_STATUS0_REG);
        Out->IspInter1 = CamMmioRead32(&Pipe->Isp0, ISP600_AHB0_INTER_STATUS1_REG);
        Out->IspInter2 = CamMmioRead32(&Pipe->Isp0, ISP600_AHB0_INTER_STATUS2_REG);
    }
    if (Pipe->Vipp0.Va) {
        Out->VippVerRaw = Pipe->VippVerRaw;
        Out->VippFeatures = Pipe->VippFeatures;
        Out->VippIntSta = CamMmioRead32(&Pipe->Vipp0, VIPP200_INT_STATUS_REG);
    }
}
