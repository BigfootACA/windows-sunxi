/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#include <initguid.h>
#else
#include <stdint.h>
#include <winioctl.h>
#endif

/* {4F91C6A2-7D31-4E58-92A1-A00053554E58} */
#ifdef _KERNEL_MODE
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_CE,
    0x4f91c6a2, 0x7d31, 0x4e58, 0x92, 0xa1, 0xa0, 0x00, 0x53, 0x55, 0x4e, 0x58);
#endif

#define FILE_DEVICE_SUNXI_CE         0x8020u
#define IOCTL_SUNXI_CE_QUERY         CTL_CODE(FILE_DEVICE_SUNXI_CE, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SUNXI_CE_TRNG          CTL_CODE(FILE_DEVICE_SUNXI_CE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_CE_SHA256        CTL_CODE(FILE_DEVICE_SUNXI_CE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_CE_AES_CBC       CTL_CODE(FILE_DEVICE_SUNXI_CE, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_CE_HASH          CTL_CODE(FILE_DEVICE_SUNXI_CE, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_CE_HMAC_SHA256   CTL_CODE(FILE_DEVICE_SUNXI_CE, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_CE_AES_CIPHER    CTL_CODE(FILE_DEVICE_SUNXI_CE, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define SUNXI_CE_MAX_IOCTL_DATA      65536u

#define SUNXI_CE_CAP_AES_CBC         (1u << 0)
#define SUNXI_CE_CAP_SHA256          (1u << 1)
#define SUNXI_CE_CAP_TRNG            (1u << 2)
#define SUNXI_CE_CAP_SHA1_384_512    (1u << 3)
#define SUNXI_CE_CAP_HMAC_SHA256     (1u << 4)
#define SUNXI_CE_CAP_AES_ECB_CTR_XTS (1u << 5)

typedef struct _SUNXI_CE_QUERY_OUT {
    UINT32 Version;
    UINT32 HwVersion;
    UINT32 Capabilities;
    UINT32 MaxDataBytes;
} SUNXI_CE_QUERY_OUT;

typedef struct _SUNXI_CE_AES_CBC_HEADER {
    UINT32 Decrypt;      /* 0=encrypt, 1=decrypt */
    UINT32 KeyBytes;     /* 16, 24, or 32 */
    UINT32 DataBytes;    /* multiple of 16, <= SUNXI_CE_MAX_IOCTL_DATA */
    UINT32 Reserved;
    UCHAR  Key[32];
    UCHAR  Iv[16];
    /* Followed immediately by DataBytes of input payload; output buffer receives DataBytes */
} SUNXI_CE_AES_CBC_HEADER;

typedef struct _SUNXI_CE_HASH_HEADER {
    UINT32 Method;       /* SUNXI_CE_METHOD_SHA1 / SHA224 / SHA256 / SHA384 / SHA512 */
    UINT32 DataBytes;    /* 1..SUNXI_CE_MAX_IOCTL_DATA */
    /* Followed by DataBytes; output buffer receives digest (20/28/32/48/64 bytes) */
} SUNXI_CE_HASH_HEADER;

typedef struct _SUNXI_CE_HMAC_HEADER {
    UINT32 KeyBytes;     /* 1..64 */
    UINT32 DataBytes;    /* 1..SUNXI_CE_MAX_IOCTL_DATA */
    UCHAR  Key[64];
    /* Followed by DataBytes; output buffer receives 32-byte HMAC-SHA256 */
} SUNXI_CE_HMAC_HEADER;

typedef struct _SUNXI_CE_AES_CIPHER_HEADER {
    UINT32 Mode;         /* SUNXI_CE_MODE_ECB / CBC / CTR / XTS */
    UINT32 Decrypt;      /* 0=encrypt, 1=decrypt */
    UINT32 KeyBytes;     /* 16/24/32 (or 32/64 for XTS) */
    UINT32 DataBytes;    /* multiple of 16, <= SUNXI_CE_MAX_IOCTL_DATA */
    UCHAR  Key[64];      /* up to 64 bytes for AES-256-XTS */
    UCHAR  Iv[16];       /* IV / counter / XTS tweak */
    /* Followed by DataBytes; output buffer receives DataBytes */
} SUNXI_CE_AES_CIPHER_HEADER;
