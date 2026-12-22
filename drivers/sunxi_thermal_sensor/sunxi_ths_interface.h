/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
/*
 * Owner (RADXA510) -> channel devices (RADXA512): the latest complete sample
 * of all THS channels. Kernel-mode only (internal device control).
 *
 * The owner registers GUID_SUNXI_THS_CHANNELS while started; a channel
 * device opens the single instance and sends IOCTL_SUNXI_THS_READ_CHANNELS
 * with an output buffer of exactly sizeof(SUNXI_THS_CHANNELS). The owner
 * fails with STATUS_DEVICE_NOT_READY unless it has a complete sample no
 * older than 250 ms. SampleTime is KeQueryInterruptTime() of that sample.
 */

// {6B2A2D51-3F84-4C7E-9A3C-5354485331A1}
DEFINE_GUID(GUID_SUNXI_THS_CHANNELS, 0x6b2a2d51, 0x3f84, 0x4c7e, 0x9a, 0x3c, 0x53, 0x54, 0x48, 0x53, 0x31, 0xa1);

#define IOCTL_SUNXI_THS_READ_CHANNELS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x951, METHOD_BUFFERED, FILE_READ_DATA)
#define SUNXI_THS_CHANNELS_VERSION 1u
#define SUNXI_THS_MAX_CHANNELS 8u

typedef struct _SUNXI_THS_CHANNELS {
    ULONG Version;                          /* SUNXI_THS_CHANNELS_VERSION */
    ULONG Count;                            /* valid entries in DeciKelvin (5 on the A733) */
    ULONGLONG SampleTime;                   /* interrupt time, 100 ns */
    ULONG DeciKelvin[SUNXI_THS_MAX_CHANNELS]; /* physical channel order: 0 A55, 1 DDR, 2 NPU, 3 A76, 4 GPU (sun60iw2p1 DT) */
} SUNXI_THS_CHANNELS;
