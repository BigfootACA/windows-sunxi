/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_VIDEO_MFT_H
#define SUNXI_VIDEO_MFT_H

/*
 * sunxi_video_mft.dll: Media Foundation decoder transforms for the formats
 * whose inbox Windows decoders cannot use the video engine
 * (dxva-d3d12-plan.md §18). It parses each picture itself and decodes it
 * through the public D3D11 video API on the sunxi_gpu UMD's DXVA profiles,
 * on the pipeline's D3D11 device (MFT_MESSAGE_SET_D3D_MANAGER) or on a
 * device of its own (system-memory output).
 *
 * Formats: MJPEG, MPEG-4 Part 2 (SP / ASP), baseline H.263, Sorenson Spark
 * (FLV1) -> NV12.
 *
 * Two classes on the same code:
 *  - CLSID_SunxiVideoDecoderMFT: synchronous (ProcessInput / ProcessOutput
 *    driven by the caller); not registered with MFTRegister.
 *  - CLSID_SunxiVideoDecoderHwMFT: the hardware MFT (MF_TRANSFORM_ASYNC,
 *    METransformNeedInput / METransformHaveOutput events, unlocked with
 *    MF_TRANSFORM_ASYNC_UNLOCK), registered with MFT_ENUM_FLAG_HARDWARE so
 *    that topologies with a D3D manager pick it before software decoders.
 */
#include <windows.h>

/* {F49BBA49-5889-4EF4-B9E7-FB193E6F8A2A} */
static const GUID CLSID_SunxiVideoDecoderMFT =
    { 0xf49bba49, 0x5889, 0x4ef4, { 0xb9, 0xe7, 0xfb, 0x19, 0x3e, 0x6f, 0x8a, 0x2a } };

/* {CF04BCAC-7FFB-4570-83EF-17162838920D} */
static const GUID CLSID_SunxiVideoDecoderHwMFT =
    { 0xcf04bcac, 0x7ffb, 0x4570, { 0x83, 0xef, 0x17, 0x16, 0x28, 0x38, 0x92, 0x0d } };

#define SUNXI_VIDEO_MFT_NAME L"Allwinner Video Engine Decoder MFT"
#define SUNXI_VIDEO_MFT_HW_NAME L"Allwinner Video Engine Hardware Decoder"
/* MFT_ENUM_HARDWARE_URL_Attribute of the hardware class */
#define SUNXI_VIDEO_MFT_HW_URL L"SunxiVideoEngine"
/* MFT_CODEC_MERIT_Attribute of the hardware registration (sorting ahead of the software decoders). */
#define SUNXI_VIDEO_MFT_MERIT 8u

/* Optional UINT32 on the output media type and on directly delivered samples.
 * 1 exposes a read-only decoder slice. 2 also requests VIDEO_ENCODER binding
 * for VE2. Keep the buffer alive until the device finishes reading the slice.
 * An absent sample attribute means the normal allocator copy was used. */
static const GUID SUNXI_VIDEO_DIRECT_OUTPUT =
    { 0x0312b405, 0xe0ff, 0x4cdb, { 0xb1, 0x80, 0x3a, 0x87, 0xbe, 0x78, 0xa8, 0x83 } };

/* TRUE on the output type requests this QPC tick blob on direct outputs.
 * Measure per DPB slice so display-order output retains the right data. */
static const GUID SUNXI_VIDEO_DECODE_TIMING =
    { 0xff40929f, 0xa5c2, 0x4d86, { 0xbc, 0xc6, 0x1a, 0xe7, 0xf4, 0xf5, 0xea, 0x7e } };
typedef struct SunxiVideoDecodeTiming {
    UINT64 beginFrame, fillBuffers, submitBuffers, endFrame;
} SunxiVideoDecodeTiming;

/* The project's ETW provider; the DLL's lines start with "sunxi_video_mft:". */
/* {683e834b-e81c-4186-9817-3345f4de2081} */
static const GUID SUNXI_VIDEO_MFT_ETW_PROVIDER =
    { 0x683e834b, 0xe81c, 0x4186, { 0x98, 0x17, 0x33, 0x45, 0xf4, 0xde, 0x20, 0x81 } };

#endif
