/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_HDMI_READINESS_H
#define SUNXI_HDMI_READINESS_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef BOOLEAN bool;
#ifndef true
#define true TRUE
#endif
#ifndef false
#define false FALSE
#endif
#else
#include <stdint.h>
#include <stdbool.h>
#endif
#define HDMI_SNAPSHOT_VERSION 1u
typedef struct {
 uint32_t version, size; uint64_t generation;
 const void *i2s_provider, *display_provider;
 bool connected, eld_verified, lpcm_verified, clock_verified;
 uint32_t channels, sample_rate, sample_bits, slot_bits, slots;
} HDMI_SNAPSHOT;
bool HdmiEligible(const HDMI_SNAPSHOT *snapshot,uint64_t expected_generation);
void HdmiInvalidate(HDMI_SNAPSHOT *snapshot);
#endif
