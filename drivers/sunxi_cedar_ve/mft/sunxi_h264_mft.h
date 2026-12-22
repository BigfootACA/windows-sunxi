/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_H264_MFT_H
#define SUNXI_H264_MFT_H

/*
 * sunxi_h264_mft.dll: a synchronous Media Foundation decoder transform,
 * H.264 (Annex B) in, NV12 in system memory out, decoding on the A733's
 * video engine through sunxi_cedar_ve's IOCTLs. Shared by the DLL and
 * tools/ve-mft-test.
 */
#include <windows.h>

/* {B541679E-86DF-4888-AEB9-802C7CA64BC9} */
static const GUID CLSID_SunxiH264DecoderMFT =
    { 0xb541679e, 0x86df, 0x4888, { 0xae, 0xb9, 0x80, 0x2c, 0x7c, 0xa6, 0x4b, 0xc9 } };

#define SUNXI_H264_MFT_NAME L"Allwinner Video Engine H.264 Decoder MFT"

/* The project's ETW provider; the DLL's lines start with "sunxi_h264_mft:". */
/* {683e834b-e81c-4186-9817-3345f4de2081} */
static const GUID SUNXI_ETW_PROVIDER =
    { 0x683e834b, 0xe81c, 0x4186, { 0x98, 0x17, 0x33, 0x45, 0xf4, 0xde, 0x20, 0x81 } };

/*
 * Not in llvm-mingw's headers (mfidl.h of the Windows SDK, Windows 8 and
 * later). Values from Microsoft's documentation pages, Wine's mfidl.idl
 * and MFTrace output quoted online; not checked against an SDK header here.
 */
/* MF_NALU_LENGTH_SET {A7911D53-12A4-4965-AE70-6EADD6FF0551}: UINT32 on the input type; each sample is one
   complete primary picture and carries MF_NALU_LENGTH_INFORMATION */
static const GUID SUNXI_MF_NALU_LENGTH_SET =
    { 0xa7911d53, 0x12a4, 0x4965, { 0xae, 0x70, 0x6e, 0xad, 0xd6, 0xff, 0x05, 0x51 } };
/* MF_NALU_LENGTH_INFORMATION {19124E7C-AD4B-465F-BB18-20186287B6AF}: blob of one DWORD per NAL unit */
static const GUID SUNXI_MF_NALU_LENGTH_INFORMATION =
    { 0x19124e7c, 0xad4b, 0x465f, { 0xbb, 0x18, 0x20, 0x18, 0x62, 0x87, 0xb6, 0xaf } };

#endif
