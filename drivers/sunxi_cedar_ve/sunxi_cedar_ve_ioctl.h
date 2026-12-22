/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif
#include "ve_hw.h"

/*
 * Bring-up interface of sunxi_cedar_ve: decodes H.264 slices into frames
 * that live in the driver's own memory, so that the engine can be tried
 * from a user-mode test without the display driver. User mode never names
 * a physical address: it names frame slots, and the driver fills in where
 * they are.
 *
 * The sequence is: CONFIGURE for the stream, then per slice DECODE_SLICE
 * (parameters as in ve_hw.h, followed by the NAL unit), then READ_FRAME to
 * get a decoded picture as NV12.
 */

/* {A3C49E20-CE00-4E7A-8B41-5572F1000900} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_CEDAR_VE,
    0xa3c49e20, 0xce00, 0x4e7a, 0x8b, 0x41, 0x55, 0x72, 0xf1, 0x00, 0x09, 0x00);

#define FILE_DEVICE_SUNXI_VE              0x8022u
#define IOCTL_SUNXI_VE_QUERY              CTL_CODE(FILE_DEVICE_SUNXI_VE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_VE_RESET              CTL_CODE(FILE_DEVICE_SUNXI_VE, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_VE_H264_CONFIGURE     CTL_CODE(FILE_DEVICE_SUNXI_VE, 0x810, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_VE_H264_DECODE_SLICE  CTL_CODE(FILE_DEVICE_SUNXI_VE, 0x811, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_VE_H264_READ_FRAME    CTL_CODE(FILE_DEVICE_SUNXI_VE, 0x812, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_SUNXI_VE_DUMP_REGS          CTL_CODE(FILE_DEVICE_SUNXI_VE, 0x813, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * DUMP_REGS: the first SUNXI_VE_DUMP_WORDS registers as ULONGs, read while
 * no slice runs. The table port (SRAM_OFFSET / SRAM_DATA) is not read and
 * comes back as 0: reading it moves the engine's table pointer.
 */
#define SUNXI_VE_DUMP_WORDS               (0x300u / 4u)

/*
 * PROBE_VC1 (bring-up): is there a VC-1 block at VE+0x300 on this IP
 * (out/ref/ve-notes/vc1-a733-programming.md §6.3)? Under the job lock the
 * engine is reset with VE_MODE[3:0] = 2, VE+0x300..0x3FC are read, a test
 * pattern is written to PICSIZE (V+20), FSIZE (V+1C) and the current luma
 * address (V+40) and read back, the three are cleared again and the next job
 * resets the engine for its own codec. Nothing is started.
 */
#define IOCTL_SUNXI_VE_PROBE_VC1          CTL_CODE(FILE_DEVICE_SUNXI_VE, 0x814, METHOD_BUFFERED, FILE_READ_ACCESS)
#define SUNXI_VE_PROBE_VC1_WORDS          (0x100u / 4u)
typedef struct _SUNXI_VE_PROBE_VC1_OUT {
    ULONG ModeAfterReset;                       /* VE_MODE right after the reset */
    ULONG Before[SUNXI_VE_PROBE_VC1_WORDS];     /* VE+0x300.. after the reset */
    ULONG Written[3];                           /* V+20, V+1C, V+40: what was written */
    ULONG ReadBack[3];                          /* and what came back */
    ULONG ModeOtherEngine;                      /* VE_MODE[3:0] = H.264: */
    ULONG PicSizeOtherEngine;                   /* V+20 read with the H.264 engine selected */
} SUNXI_VE_PROBE_VC1_OUT;

#define SUNXI_VE_IOCTL_ABI                2u
#define SUNXI_VE_QUIRKS_KEEP              0xFFFFFFFFu   /* CONFIGURE: leave the driver's quirks as they are */

typedef struct _SUNXI_VE_QUERY_OUT {
    ULONG     Abi;                  /* SUNXI_VE_IOCTL_ABI */
    ULONG     SupportedCodecs;      /* bit 0 = H.264 */
    ULONGLONG IpVersion;            /* SunxiVeHwReadVersion; 0 = the engine did not answer */
    ULONG     Quirks;               /* SUNXI_VE_QUIRK_* in effect */
    ULONG     PoolBytes;            /* bytes the bring-up buffers hold now (0 before CONFIGURE) */
    ULONG     MaxBitstreamBytes;    /* of one NAL unit */
    ULONG     SlicesCompleted;
    ULONG     Faults;               /* decode errors and timeouts */
    ULONG     Reserved;
} SUNXI_VE_QUERY_OUT;

/* In and out: Frames is lowered to what fits into the pool. */
typedef struct _SUNXI_VE_H264_CONFIGURE {
    ULONG PicWidthInMbs;
    ULONG PicHeightInMapUnits;
    ULONG FrameMbsOnly;
    ULONG Direct8x8Inference;
    ULONG Frames;                   /* in: slots wanted (1..18); out: slots there are */
    ULONG Quirks;                   /* SUNXI_VE_QUIRK_*, or SUNXI_VE_QUIRKS_KEEP */
    ULONG FrameBytes;               /* out: of one NV12 frame as READ_FRAME returns it */
    ULONG Reserved;
} SUNXI_VE_H264_CONFIGURE;

/*
 * Input: this, then NalBytes bytes of the NAL unit (header byte first, no
 * start code). In Params.Frames only the order counts, Structure and the
 * reference flags are used, and LumaPhys != 0 says "this slot is in use";
 * every address is replaced by the driver.
 */
typedef struct _SUNXI_VE_H264_DECODE_SLICE {
    ULONG NalBytes;
    ULONG SliceDataBitOffset;
    SUNXI_VE_H264_PARAMS Params;
} SUNXI_VE_H264_DECODE_SLICE;

typedef struct _SUNXI_VE_H264_DECODE_RESULT {
    ULONG Check;                    /* SUNXI_VE_SLICE_CHECK: not 0 = refused before the engine saw it */
    ULONG IrqStatus;                /* SUNXI_VE_H264_STAT_*; 0 with a failure = timeout */
    ULONG DecodedMbs;               /* of the picture so far */
    ULONG Reserved;
} SUNXI_VE_H264_DECODE_RESULT;

/*
 * Input of READ_FRAME: the slot. Output buffer: FrameBytes bytes, the whole
 * coded frame (width and height in whole macroblocks; crop it yourself):
 * the luma rows, then the rows of interleaved CbCr, both PicWidthInMbs * 16
 * bytes wide.
 */
typedef struct _SUNXI_VE_H264_READ_FRAME {
    ULONG Slot;
} SUNXI_VE_H264_READ_FRAME;
