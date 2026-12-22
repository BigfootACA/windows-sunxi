/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <d3d11.h>
#include <wrl/client.h>

#if defined(_M_IX86) || defined(__i386__)
inline constexpr wchar_t SunxiVeEncoderDll[] = L"sunxi_ve_encoder_x86.dll";
inline constexpr wchar_t SunxiVeGpuUmd[] = L"sunxi_gpu_umd_x86.dll";
#else
inline constexpr wchar_t SunxiVeEncoderDll[] = L"sunxi_ve_encoder.dll";
inline constexpr wchar_t SunxiVeGpuUmd[] = L"sunxi_gpu_umd.dll";
#endif

// IOCTL mapping replies always use 64-bit addresses, including under WOW64.
inline constexpr bool SunxiVeMappingFits(ULONGLONG address, ULONG bytes)
{
    constexpr ULONGLONG last = static_cast<ULONG_PTR>(-1);
    return address && bytes && address <= last && bytes - 1u <= last - address;
}

inline constexpr GUID CLSID_SunxiVeH264Encoder =
    {0x2bc15c57,0x3d76,0x4951,{0xa7,0x5d,0xe0,0x25,0x83,0xeb,0x01,0xb3}};

// Optional, in-process ABI 5 path. After METransformNeedInput, acquire
// up to two NV12 buffers. Submit each once in acquisition order, one per
// NeedInput event. While encoding one, fill the other. Fill visible rows at
// the returned stride and UV offset. SetCurrentLength to GetMaxLength.
// The resulting H.264 buffer is read-only. You can fill a prefetched input
// while reading that slot's previous H.264 output. Release the output before
// submitting the input. Busy slots return MF_E_NOTACCEPTING.
inline constexpr GUID IID_ISunxiVeMappedInput =
    {0x225a3028,0x9214,0x4226,{0xb0,0x1b,0x1b,0x7c,0x09,0xd2,0x07,0x4f}};
struct ISunxiVeMappedInput : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE AcquireInput(IMFMediaBuffer **buffer, UINT *stride, UINT *uvOffset) = 0;
};

// Set TRUE on the NV12 input type for direct encoder-bound D3D11 texture
// input and mapped read-only output. Set visible width/height on the type.
// Round each texture dimension up to 16 and extend the last Y and UV samples
// and rows into the padding. Requires VE 63, GPU 401 and write access.
inline constexpr GUID SUNXI_VE_DIRECT_TEXTURE =
    {0x41faee2b,0x70f6,0x49df,{0xb7,0x14,0x5b,0x08,0x7b,0xeb,0x4c,0xaa}};

// Diagnostic input attribute for mapped DMA GOP tests on ABI 12.
inline constexpr GUID SUNXI_VE_SCAN_RESERVE =
    {0x6106c980,0xb370,0x4f15,{0x88,0x17,0xb0,0x16,0xb9,0xd1,0x3b,0x4a}};

// Copy an ordinary NV12 sample directly into the mapped DMA input.
// Requires the same exclusive device access as AcquireInput.
inline constexpr GUID SUNXI_VE_MAPPED_UPLOAD =
    {0x99d73140,0x0353,0x49a6,{0xa9,0x21,0xf3,0x04,0x09,0xb6,0x58,0xb3}};

// ABI 17. One private read/write staging buffer, shared write-only handle.
inline constexpr GUID SUNXI_VE_INPLACE =
    {0x78438cff,0x7425,0x464f,{0xa3,0x76,0x2b,0x0a,0xcc,0x9d,0xf5,0x1c}};

// TRUE on input requests a QPC timing blob on each output sample.
inline constexpr GUID SUNXI_VE_TIMING =
    {0x35352a0b,0x1211,0x479f,{0x94,0x45,0xba,0x91,0x53,0xd1,0xa2,0xae}};
struct SunxiVeTiming {
    UINT64 select, upload, submit, output;
};

// TRUE on direct texture input requests queued, read-only bitstream
// windows (ABI 19). Each resulting sample carries the same attribute.
inline constexpr GUID SUNXI_VE_OUTPUT_QUEUE =
    {0xf9f1f2cf,0xbac3,0x4170,{0xb3,0x07,0x78,0x29,0xc0,0xcb,0x1b,0x64}};

// TRUE on AVC/HEVC output requests SPS frame timing even outside CBR.
// Requires VE2 ABI 18. CBR always includes timing, regardless of this flag.
inline constexpr GUID SUNXI_VE_VUI_TIMING =
    {0x42bc4dc6,0xf81c,0x4be0,{0xb0,0xd9,0x14,0x1b,0xfa,0x60,0xe1,0x58}};

// CODECAPI_AVEncCommonRateControlMode as a UINT32 output media type key.
// Set to eAVEncCommonRateControlMode_CBR (0) with MF_MT_AVG_BITRATE.
// Leave the key absent for the existing average bitrate / fixed QP mode.
inline constexpr GUID SUNXI_VE_RATE_CONTROL_MODE =
    {0x1c0608e9,0x370c,0x4710,{0x8a,0x58,0xcb,0x61,0x81,0xc4,0x24,0x23}};
