/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Internal declarations shared across sunxi_g2d translation units.
 */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "blit_validate.h"
#include "g2d_hw.h"
#include "sunxi_g2d_ioctl.h"
#include "sunxi_g2d_interface.h"
#include "../sunxi_iommu/sunxi_iommu_interface.h"
#include "sunxi_g2d_clock_interface.h"

#define G2D_STAGING_BYTES      (2u * 1024u * 1024u) /* 2 MiB src + 2 MiB dst */
#define G2D_DMA_POOL_BYTES     (2u * G2D_STAGING_BYTES)
#define G2D_JOB_TIMEOUT_MS     1000LL
#define G2D_CLOCK_IDLE_MS      200LL   /* idle this long: the clock steps down (sunxi_pep, G2D DVFS) */

typedef struct _G2D_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    WDFDMAENABLER DmaEnabler;
    WDFCOMMONBUFFER CommonBuf;
    PUCHAR Regs;
    SIZE_T RegBytes;
    PUCHAR DmaVa;
    PHYSICAL_ADDRESS DmaPa;
    ULONG IpVersion;
    KMUTEX JobLock;
    KEVENT DoneEvent;
    volatile LONG CompletedMask;
    volatile LONG JobsCompleted;
    volatile LONG Timeouts;
    BOOLEAN HardwareActive;
    BOOLEAN Faulted;

    /*
     * The IOMMU (sunxi_iommu), when there is one and Parameters\UseIommu
     * is not 0: G2D then translates, physical (DRAM) addresses mapped at
     * themselves for each job, and callers may also name IOVAs (buffers
     * mapped through the IOMMU, below DRAM). Without it an address below
     * DRAM is refused: it could only be a register block.
     */
    SUNXI_IOMMU_INTERFACE Iommu;
    PFILE_OBJECT IommuFile;
    BOOLEAN IommuTried;
    BOOLEAN Translating;

    /*
     * G2D clock levels from sunxi_pep (GUID_SUNXI_G2D_CLOCK_INTERFACE),
     * unless Parameters\ClockGovernor is 0: the top level while jobs flow,
     * the lowest after G2D_CLOCK_IDLE_MS without one. Changed only with the
     * job lock held and the engine idle. ClockLevel = MAXULONG: unknown.
     */
    SUNXI_G2D_CLOCK_INTERFACE Clock;
    PFILE_OBJECT ClockFile;
    BOOLEAN ClockTried;
    BOOLEAN ClockArmed;
    ULONG ClockLevel;
    ULONG ClockHz;
    ULONGLONG LastJob;          /* KeQueryInterruptTime of the last job */
    WDFTIMER ClockTimer;        /* passive, one-shot */
    volatile LONG ClockChanges;
} G2D_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(G2D_DEVICE, G2dDev)

/* driver.c */
SUNXI_G2D_HW_IO MakeG2dIo(G2D_DEVICE *d);
NTSTATUS G2dWaitCompletion(G2D_DEVICE *d, ULONG expectedBit);
BOOLEAN G2dStartFill(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_FILL_DESC *x);
BOOLEAN G2dStartBlit(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_BLIT_DESC *x);
BOOLEAN G2dStartRotate(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_ROT_DESC *x);
BOOLEAN G2dStartBlend(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_BLEND_DESC *x);
BOOLEAN G2dStartScaleCsc(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_SCALE_CSC_DESC *x);
BOOLEAN G2dStartVideo(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_VIDEO_DESC *x);

/* g2d_ioctl.c */
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL G2dIoDeviceControl;
