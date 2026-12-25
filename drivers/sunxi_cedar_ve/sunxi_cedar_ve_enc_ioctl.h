/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif

/*
 * A733 VE2 encoder (ACPI\RADXA901). Encoding calls return one Annex B
 * AVC/HEVC access unit or one complete baseline JPEG image.
 * User mode never names a physical address.
 */

/* {06E9EB3F-7263-46BF-875E-5B353352B0B9} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_CEDAR_VE_ENC,
    0x06e9eb3f, 0x7263, 0x46bf, 0x87, 0x5e, 0x5b, 0x35, 0x33, 0x52, 0xb0, 0xb9);

#define FILE_DEVICE_SUNXI_VE_ENC          0x8023u
#define IOCTL_SUNXI_VE_ENC_QUERY          CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_VE_ENC_DUMP_REGS      CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_VE_ENC_QUERY_CLOCK    CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_VE_ENC_TEST_IDR       CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x810, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_SUNXI_VE_ENC_ENCODE_NV12    CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x811, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_VE_ENC_MAP           CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x812, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_VE_ENC_SUBMIT        CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x813, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_VE_ENC_UNMAP         CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x814, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
/* ABI 5: MAP_PAIR takes MAP_IN and returns MAP_OUT[2]. Submit one ID
 * at a time. Only the other slot may be read/written concurrently.
 * One UNMAP revokes both. MAP retains its ABI 4 contract. */
#define IOCTL_SUNXI_VE_ENC_MAP_PAIR      CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x815, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
/* Interactive applications can submit packed NV12 on a write-only handle. */
#define IOCTL_SUNXI_VE_ENC_APP_NV12      CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x816, METHOD_BUFFERED, FILE_WRITE_ACCESS)
/* ABI 8. GPU input only. MAP_IN -> MAP_OUT[2], all input fields zero.
 * Only read-only bitstream pages are exposed. Close releases both slots. */
#define IOCTL_SUNXI_VE_ENC_APP_STREAM    CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x817, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_VE_ENC_HEVC_STREAM   CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x818, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_VE_ENC_JPEG_STREAM   CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x81A, METHOD_BUFFERED, FILE_WRITE_ACCESS)
/* ABI 16. Same layout as MAP_PAIR, accepts JPEG submissions only. */
#define IOCTL_SUNXI_VE_ENC_JPEG_PAIR     CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x81B, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
/* ABI 17. A buffered NV12_IN descriptor and a read/write direct I/O
 * buffer containing NV12_OUT space followed by the packed NV12 image.
 * On success the coded frame replaces the image. Keep both buffers
 * stable until completion. No DMA pages are mapped into the caller. */
#define IOCTL_SUNXI_VE_ENC_APP_INPLACE   CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x81C, METHOD_OUT_DIRECT, FILE_WRITE_ACCESS)
/* ABI 19. Like APP_STREAM / HEVC_STREAM, but returns two read-only
 * 8 MiB banks for progressive all-IDR GPU input through 1920x1088.
 * For a page-aligned offset, submit MappingId + offset / 4096.
 * Keep one unused page between packets. Each submission must have at
 * least 4 MiB left. Do not reset a bank while its outputs are live. */
#define IOCTL_SUNXI_VE_ENC_AVC_QUEUE     CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x81D, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_VE_ENC_HEVC_QUEUE    CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x81E, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define SUNXI_VE_ENC_QUEUE_PAGE          4096u
#define SUNXI_VE_ENC_QUEUE_TAIL          (4u * 1024u * 1024u)
#define SUNXI_VE_ENC_QUEUE_PAGES         ((SUNXI_VE_ENC_MAX_BITSTREAM - SUNXI_VE_ENC_QUEUE_TAIL) / SUNXI_VE_ENC_QUEUE_PAGE)
/* ABI 20. Change the quality of an existing JPEG_STREAM mapping.
 * Pass its first MappingId. The next GPU submission uses the new tables.
 * JPEG_PAIR and buffered paths already carry quality on each submission. */
#define IOCTL_SUNXI_VE_ENC_JPEG_QUALITY  CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x81F, METHOD_BUFFERED, FILE_WRITE_ACCESS)
typedef struct _SUNXI_VE_ENC_JPEG_QUALITY_IN {
    ULONGLONG MappingId;
    ULONG Quality, Reserved;
} SUNXI_VE_ENC_JPEG_QUALITY_IN;
#define SUNXI_VE_ENC_IOCTL_ABI           20u
/* ABI 13. Standalone baseline JPEG, one complete JFIF per submission.
 * ENCODE_NV12 and SUBMIT, plus packed APP_NV12 in ABI 14.
 * Qp is quality 1..100, Cabac must be zero.
 * No inter frames, rate control, GPU input or other frame flags. */
#define SUNXI_VE_ENC_JPEG                0x20u
/* Diagnostic opt-in for mapped SUBMIT only. Never accepted on a GPU or
 * buffered submission. Scans the entire private reserve on GOP frames. */
#define SUNXI_VE_ENC_SCAN_RESERVE        0x10u
/* ABI 11. Set per-handle Annex B byte pacing and restart the sequence.
 * All zero disables CBR. A frame that cannot fit at QP 51 fails.
 * ABI 18: zero BitsPerSecond with a positive frame rate signals VUI
 * timing without enabling CBR, HRD, picture timing SEI or padding. */
#define IOCTL_SUNXI_VE_ENC_RATE CTL_CODE(FILE_DEVICE_SUNXI_VE_ENC, 0x819, METHOD_BUFFERED, FILE_WRITE_ACCESS)
typedef struct _SUNXI_VE_ENC_RATE_IN {
    ULONG BitsPerSecond, FrameRateNum, FrameRateDen;
} SUNXI_VE_ENC_RATE_IN;

/* One mapping per encoder, owned by the calling process and file. Both
 * addresses are user virtual addresses, valid until UNMAP/close/removal.
 * Fill only the visible rows (Y then UV) at the reported offsets/stride.
 * Finish writing before SUBMIT, then consume BitstreamBytes from the
 * read-only output before submitting again. Serialize all use of a map. */
typedef struct _SUNXI_VE_ENC_MAP_IN {
    ULONG Width, Height;
} SUNXI_VE_ENC_MAP_IN;

/* ABI 15. JPEG_STREAM returns the same two read-only output slots as
 * APP_STREAM. The GPU only supplies a pinned NV12 source (QP=Flags=0). */
typedef struct _SUNXI_VE_ENC_JPEG_MAP_IN {
    SUNXI_VE_ENC_MAP_IN Dimensions;
    ULONG Quality;
} SUNXI_VE_ENC_JPEG_MAP_IN;

typedef struct _SUNXI_VE_ENC_MAP_OUT {
    ULONGLONG InputVa, BitstreamVa;
    ULONG Stride, UvOffset, InputBytes, BitstreamCapacity;
    ULONGLONG MappingId;
} SUNXI_VE_ENC_MAP_OUT;

/* SUBMIT returns SUNXI_VE_ENC_NV12_OUT only. No pixel or stream payload. */
typedef struct _SUNXI_VE_ENC_SUBMIT_IN {
    ULONGLONG MappingId;
    ULONG Qp, Cabac, Flags, Reserved;
} SUNXI_VE_ENC_SUBMIT_IN;

#define SUNXI_VE_ENC_MAX_WIDTH            3840u
#define SUNXI_VE_ENC_MAX_HEIGHT           2160u
#define SUNXI_VE_ENC_MAX_STRIDE           8192u
#define SUNXI_VE_ENC_MAX_BITSTREAM        (8u * 1024u * 1024u)
#define SUNXI_VE_ENC_NV12_HIGH_PROFILE    0x1u

/* ABI 7 opt-in. START emits IDR + SPS/PPS and retains its reconstruction.
 * P requires the previous reference on this file and the same profile/size.
 * A failed submission or interrupted stream requires a new START. */
/* Largest picture with inter prediction (now the same as all-IDR). Keep the policy
 * shared between media-type negotiation and the final kernel check. */
#define SUNXI_VE_ENC_GOP_MAX_WIDTH SUNXI_VE_ENC_MAX_WIDTH
#define SUNXI_VE_ENC_GOP_MAX_HEIGHT SUNXI_VE_ENC_MAX_HEIGHT
#define SUNXI_VE_ENC_GOP_MAX 30u
#define SUNXI_VE_ENC_GOP_START           0x2u
#define SUNXI_VE_ENC_P_FRAME             0x4u
#define SUNXI_VE_ENC_HEVC                0x8u /* Main, QP 0..51, optional GOP */
#define SUNXI_VE_ENC_FRAME_FLAGS (SUNXI_VE_ENC_HEVC | SUNXI_VE_ENC_NV12_HIGH_PROFILE | SUNXI_VE_ENC_GOP_START | SUNXI_VE_ENC_P_FRAME)

/* Follow immediately with Height Y rows and Height/2 interleaved UV rows.
 * Both planes have the same positive pitch. No gap between planes. */
typedef struct _SUNXI_VE_ENC_NV12_IN {
    ULONG Width, Height;        /* even, at least 16 */
    ULONG Stride;               /* bytes per row including padding */
    ULONG FrameBytes;           /* Stride * (Height + Height/2) */
    ULONG Qp;                   /* 0..51, JPEG quality 1..100 */
    ULONG Cabac;                /* 0 baseline CAVLC, 1 main CABAC */
    ULONG Flags;                /* NV12_HIGH_PROFILE selects High with either entropy mode */
} SUNXI_VE_ENC_NV12_IN;

/* Optional read-only clock telemetry. Rates are derived from CCU readback.
 * Zero means unknown. Frame counters are cumulative for this device. */
typedef struct _SUNXI_VE_ENC_CLOCK_OUT {
    ULONG CurrentMHz, LastFrameMHz, MaxMHz, IdleMs;
    ULONG Changes, Errors, Frames200, Frames300, Frames600, Enabled;
} SUNXI_VE_ENC_CLOCK_OUT;

typedef struct _SUNXI_VE_ENC_QUERY_OUT {
    ULONG Abi;                  /* SUNXI_VE_ENC_IOCTL_ABI */
    ULONG IpVersion;            /* encoder top +0xE4 */
    ULONG Top0;                 /* encoder top +0x00 */
    ULONG RegBytes;             /* mapped window */
    ULONG Encoded;              /* pictures that completed */
    ULONG Faults;               /* errors and timeouts */
} SUNXI_VE_ENC_QUERY_OUT;

/* DUMP_REGS: window +0x800..+0xBFF (top, VCU, ISP, AVC) as ULONGs, no picture running.
   The VCU block +0x900..+0x9FF is not read (a read there hangs the SoC): 0xDEADDEAD. */
#define SUNXI_VE_ENC_DUMP_BASE            0x800u
#define SUNXI_VE_ENC_DUMP_WORDS           (0x400u / 4u)

#define SUNXI_VE_ENC_PATTERN_GRADIENT     0u    /* luma ramps left to right, chroma neutral */
#define SUNXI_VE_ENC_PATTERN_BARS         1u    /* eight colour bars */

typedef struct _SUNXI_VE_ENC_TEST_IDR_IN {
    ULONG Width;                /* even, 16..1920 (bring-up buffers) */
    ULONG Height;               /* even, 16..1088 */
    ULONG Qp;                   /* 0..51, or JPEG quality 1..100 for TEST_JPEG */
    ULONG Cabac;                /* 0 baseline CAVLC, 1 main CABAC */
    ULONG Pattern;              /* SUNXI_VE_ENC_PATTERN_* */
    ULONG TimeoutMs;            /* 0: 3000, maximum 3000 */
    ULONG Flags;                /* SUNXI_VE_ENC_TEST_* */
} SUNXI_VE_ENC_TEST_IDR_IN;

/* Stop after SPS + PPS: the picture is not started (bring-up, one stage at a time). */
#define SUNXI_VE_ENC_TEST_HEVC           0x2u /* Main IDR */
#define SUNXI_VE_ENC_TEST_JPEG           0x4u /* test pattern only, baseline JFIF */
#define SUNXI_VE_ENC_TEST_HEADERS_ONLY    0x1u

/*
 * Buffered calls return this output followed by BitstreamBytes bytes.
 * Status is the NTSTATUS of the attempt; the registers are captured after the
 * picture ends (or times out) for the bring-up log.
 */
typedef struct _SUNXI_VE_ENC_TEST_IDR_OUT {
    LONG  Status;
    ULONG IrqStatus;            /* AVC +0x1C bits seen by the interrupt */
    ULONG HeaderBytes;          /* parameter sets or JFIF header through SOS */
    ULONG BitstreamBytes;       /* headers + picture, copied after this struct */
    ULONG LenBits;              /* AVC +0x90 raw */
    ULONG AvcStatus;            /* AVC +0x1C after the wait */
    ULONG ElapsedUs;
    ULONG Reserved;
} SUNXI_VE_ENC_TEST_IDR_OUT;

typedef SUNXI_VE_ENC_TEST_IDR_OUT SUNXI_VE_ENC_NV12_OUT;

#define SUNXI_VE_ENC_TEST_MAX_BITSTREAM   (1024u * 1024u)
