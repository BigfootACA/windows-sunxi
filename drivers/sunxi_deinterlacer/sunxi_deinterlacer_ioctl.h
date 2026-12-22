/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#endif

/*
 * Test IOCTLs of sunxi_deinterlacer (tools/deinterlacer-ioctl-test.c): frames are copied in and
 * out through staging buffers the driver allocates per call, so the engine
 * can be checked on the board before sunxi_gpu binds the kernel interface.
 * One stream per open handle (its motion history follows the calls of that
 * handle). Not a production path.
 */

/* {C8E1419A-2D00-4A31-9B12-7E520A733940} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_DEINTERLACER,
    0xc8e1419a, 0x2d00, 0x4a31, 0x9b, 0x12, 0x7e, 0x52, 0x0a, 0x73, 0x39, 0x40);

#define FILE_DEVICE_SUNXI_DEINTERLACER        0x802Eu
#define IOCTL_SUNXI_DEINTERLACER_QUERY        CTL_CODE(FILE_DEVICE_SUNXI_DEINTERLACER, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_DEINTERLACER_PROCESS      CTL_CODE(FILE_DEVICE_SUNXI_DEINTERLACER, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

typedef struct _SUNXI_DEINTERLACER_QUERY_OUT {
    ULONG InterfaceVersion;
    ULONG IpVersion;
    ULONG Functions;
    ULONG CapFlags;         /* SUNXI_DEINTERLACER_CAP_* */
    ULONG MaxWidth;
    ULONG MaxHeight;
    ULONG JobsCompleted;
    ULONG Timeouts;
} SUNXI_DEINTERLACER_QUERY_OUT;

/*
 * Input: this header, then the input frames the mode reads, in the order
 * Previous, Current, Next (each present only if the mode reads it), each
 * tightly packed: luma Width x Height bytes, then the chroma plane(s)
 * (NV12/NV21: Width x Height/2; YUV420 planar: Cb then Cr, Width/2 x
 * Height/2 each; YUV422 planar: Width/2 x Height each).
 * Output: SUNXI_DEINTERLACER_IOCTL_RESULT, then the frames the mode writes, in the
 * order Output[0], Output[1], TnrOutput, packed the same way.
 * Width must be a multiple of 16 here (packed planar chroma pitch Width/2
 * must stay 8-byte aligned).
 */
typedef struct _SUNXI_DEINTERLACER_IOCTL_PROCESS {
    ULONG Mode;             /* SUNXI_DEINTERLACER_MODE */
    ULONG Flags;            /* SUNXI_DEINTERLACER_FLAG_* */
    ULONG Width;
    ULONG Height;
    ULONG TnrLevel;
    ULONG InFormat;         /* SUNXI_DEINTERLACER_FORMAT of every input */
    ULONG OutFormat;        /* SUNXI_DEINTERLACER_FORMAT of the DIT output(s) */
    ULONG TnrFormat;        /* SUNXI_DEINTERLACER_FORMAT of the TNR output (planar) */
    UCHAR WeavePhase[2];
    USHORT Reserved;
} SUNXI_DEINTERLACER_IOCTL_PROCESS;

typedef struct _SUNXI_DEINTERLACER_IOCTL_RESULT {
    LONG Status;            /* NTSTATUS of the process call */
    ULONG Check;
    ULONG IrqStatus;
    ULONG TnrGain;
    ULONG ElapsedUs;
    ULONG Reserved;
    ULONGLONG Sequence;
    ULONG Stats[24];        /* SUNXI_DEINTERLACER_HW_STATS as 32-bit words */
} SUNXI_DEINTERLACER_IOCTL_RESULT;
