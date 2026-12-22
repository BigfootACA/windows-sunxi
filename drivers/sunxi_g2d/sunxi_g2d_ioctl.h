/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#endif

/* {C8E1419A-2D00-4A31-9B12-7E520A733910} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_G2D,
    0xc8e1419a, 0x2d00, 0x4a31, 0x9b, 0x12, 0x7e, 0x52, 0x0a, 0x73, 0x39, 0x10);

#define FILE_DEVICE_SUNXI_G2D        0x8021u
#define IOCTL_SUNXI_G2D_QUERY        CTL_CODE(FILE_DEVICE_SUNXI_G2D, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_G2D_FILL         CTL_CODE(FILE_DEVICE_SUNXI_G2D, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_G2D_BLIT         CTL_CODE(FILE_DEVICE_SUNXI_G2D, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_G2D_ROTATE       CTL_CODE(FILE_DEVICE_SUNXI_G2D, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_G2D_BLEND        CTL_CODE(FILE_DEVICE_SUNXI_G2D, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_G2D_SCALE_CSC    CTL_CODE(FILE_DEVICE_SUNXI_G2D, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_G2D_VIDEO        CTL_CODE(FILE_DEVICE_SUNXI_G2D, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define SUNXI_G2D_CAP_FILL           (1u << 0)
#define SUNXI_G2D_CAP_BLIT           (1u << 1)
#define SUNXI_G2D_CAP_ROTATE         (1u << 2)
#define SUNXI_G2D_CAP_BLEND          (1u << 3)
#define SUNXI_G2D_CAP_SCALE_CSC      (1u << 4)
#define SUNXI_G2D_CAP_VIDEO          (1u << 5)  /* SunxiG2dHwStartVideo: planar YUV, rectangles, YUV output */

typedef struct _SUNXI_G2D_QUERY_OUT {
    ULONG Version;
    ULONG MaxStagingBytes;
    ULONG Capabilities;
    ULONG JobsCompleted;
    ULONG Timeouts;
} SUNXI_G2D_QUERY_OUT;

typedef struct _SUNXI_G2D_FILL_REQ {
    ULONG Width;
    ULONG Height;
    ULONG Pitch;
    ULONG Format;   /* SUNXI_G2D_FMT_BGRA8=1, RGB565=2 */
    ULONG FillArgb;
    /* Output buffer receives Pitch * Height filled pixels */
} SUNXI_G2D_FILL_REQ;

typedef struct _SUNXI_G2D_BLIT_REQ {
    ULONG Width;
    ULONG Height;
    ULONG SrcPitch;
    ULONG DstPitch;
    ULONG Format;
    ULONG SrcBytes;
    /* Followed immediately in input buffer by SrcBytes of source pixel data;
       output buffer receives DstPitch * Height destination pixel data. */
} SUNXI_G2D_BLIT_REQ;

typedef struct _SUNXI_G2D_ROTATE_REQ {
    ULONG SrcWidth;
    ULONG SrcHeight;
    ULONG SrcPitch;
    ULONG DstPitch;
    ULONG Format;
    ULONG Mode;     /* SUNXI_G2D_ROT_MODE */
    ULONG SrcBytes;
    /* Followed immediately in input buffer by SrcBytes of source pixel data;
       output buffer receives rotated destination pixel data. */
} SUNXI_G2D_ROTATE_REQ;

typedef struct _SUNXI_G2D_BLEND_REQ {
    ULONG Width;
    ULONG Height;
    ULONG SrcPitch;
    ULONG BgPitch;
    ULONG DstPitch;
    ULONG Format;
    ULONG Mode;           /* SUNXI_G2D_BLEND_MODE */
    ULONG GlobalAlpha;    /* 0..255 */
    ULONG UseGlobalAlpha; /* 0=pixel, 1=global, 2=mixed */
    ULONG SrcBytes;
    ULONG BgBytes;
    /* Followed by SrcBytes (foreground) + BgBytes (background); output receives DstPitch*Height. */
} SUNXI_G2D_BLEND_REQ;

typedef struct _SUNXI_G2D_SCALE_CSC_REQ {
    ULONG SrcWidth;
    ULONG SrcHeight;
    ULONG DstWidth;
    ULONG DstHeight;
    ULONG SrcPitch0;
    ULONG SrcPitch1;
    ULONG DstPitch0;
    ULONG SrcFormat;   /* SUNXI_G2D_FMT_* */
    ULONG DstFormat;   /* SUNXI_G2D_FMT_BGRA8 / RGB565 */
    ULONG Bt709;
    ULONG SrcPlane0Bytes;
    ULONG SrcPlane1Bytes;
    /* Followed by SrcPlane0Bytes + SrcPlane1Bytes; output receives DstPitch0 * DstHeight. */
} SUNXI_G2D_SCALE_CSC_REQ;

/* One surface of IOCTL_SUNXI_G2D_VIDEO (test/staging path): up to three
 * planes, each PlaneBytes long, laid out back to back. */
typedef struct _SUNXI_G2D_VIDEO_SURFACE_REQ {
    ULONG Format;          /* SUNXI_G2D_FMT_* */
    ULONG Width;
    ULONG Height;
    ULONG X;               /* rectangle */
    ULONG Y;
    ULONG W;
    ULONG H;
    ULONG Pitch[3];
    ULONG PlaneBytes[3];
} SUNXI_G2D_VIDEO_SURFACE_REQ;

typedef struct _SUNXI_G2D_VIDEO_REQ {
    SUNXI_G2D_VIDEO_SURFACE_REQ Src;
    SUNXI_G2D_VIDEO_SURFACE_REQ Dst;
    ULONG ColorSpace;      /* 0 BT.601, 1 BT.709, 2 BT.2020 */
    ULONG Flags;           /* SUNXI_G2D_VIDEO_SRC_FULL_RANGE / _DST_FULL_RANGE */
    /* Followed by the source planes, then the destination planes' initial
     * contents (pixels outside Dst's rectangle must survive); the output
     * buffer receives the destination planes. */
} SUNXI_G2D_VIDEO_REQ;
