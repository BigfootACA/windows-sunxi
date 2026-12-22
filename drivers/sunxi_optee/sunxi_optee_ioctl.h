/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// sunxi_optee control interface (SYSTEM and Administrators only, see the INF).
// {5f0c7a57-3e7b-4c8e-9a51-2b6f0d4c8e31}
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_OPTEE,
    0x5f0c7a57, 0x3e7b, 0x4c8e, 0x9a, 0x51, 0x2b, 0x6f, 0x0d, 0x4c, 0x8e, 0x31);

// Write the fTPM NV back to the raw area now (TA_FTPM_NV_FLUSH). No buffers.
#define IOCTL_SUNXI_OPTEE_FLUSH \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// State for diagnostics: output SUNXI_OPTEE_STATUS.
#define IOCTL_SUNXI_OPTEE_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x901, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct {
    ULONG Version;            // 1
    ULONG Session;            // fTPM TA session, 0 = none
    LONG  OpenStatus;         // NTSTATUS of the last start attempt
    ULONG LastFlushResult;    // TEE_Result of the last flush
    ULONGLONG Flushes;
    ULONGLONG ShmBase, ShmSize;
    ULONGLONG AreaOffset, AreaSize;
} SUNXI_OPTEE_STATUS;
