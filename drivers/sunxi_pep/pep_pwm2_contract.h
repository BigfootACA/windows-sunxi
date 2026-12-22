/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

/* Include after Windows kernel headers. Time values are in 100 ns. */
#define SUNXI_PEP_PWM2_COMPONENT_GUID \
    {0x92bf90c7, 0x7503, 0x4891, {0x81, 0xb1, 0x5f, 0xa3, 0xe7, 0x81, 0xa5, 0x83}}
#define SUNXI_PEP_PWM2_ENROLL_GUID \
    {0xc049cb0d, 0x4636, 0x4f93, {0xa3, 0x37, 0x8d, 0x76, 0xb1, 0x82, 0xd4, 0x8e}}
#define SUNXI_PEP_PWM2_DISARM_GUID \
    {0x9b1d8052, 0xa4c9, 0x47b2, {0xa2, 0x32, 0x58, 0xa1, 0x25, 0x62, 0x23, 0xef}}
#define SUNXI_PEP_PWM2_CLOCK_FAULT_GUID \
    {0x61456847, 0x3880, 0x47b5, {0xb3, 0x34, 0xbe, 0x26, 0x76, 0xb7, 0xb1, 0x46}}
#define SUNXI_PEP_PWM2_QUERY_GUID \
    {0x48c1107a, 0x986c, 0x4c68, {0xad, 0x28, 0xbd, 0x1b, 0xf1, 0x3e, 0x1a, 0x62}}

// Query has no input. Output must fit this structure; Reserved is zero.
#define SUNXI_PEP_PWM2_STATUS_VERSION       1u
#define SUNXI_PEP_PWM2_STATUS_ALLOW_ENROLL  (1u << 0)
#define SUNXI_PEP_PWM2_STATUS_ALLOW_F1      (1u << 1)
#define SUNXI_PEP_PWM2_STATUS_DEVICE_STARTED (1u << 2)
#define SUNXI_PEP_PWM2_STATUS_IN_D0         (1u << 3)
#define SUNXI_PEP_PWM2_STATUS_ENROLLED      (1u << 4)
#define SUNXI_PEP_PWM2_STATUS_BACKEND_READY (1u << 5)
#define SUNXI_PEP_PWM2_STATUS_FAULTED       (1u << 6)
#define SUNXI_PEP_PWM2_STATUS_BLOCKED       (1u << 7)
#define SUNXI_PEP_PWM2_STATUS_OWNS_OFF      (1u << 8)
#define SUNXI_PEP_PWM2_STATUS_INITIAL_D0_PROOF_ALLOWED (1u << 9)

typedef struct {
    ULONG Size;
    ULONG Version;
    ULONG Flags;
    ULONG Reserved;
} SUNXI_PEP_PWM2_STATUS_V1;

/* Optional ENROLL input only after the bound PWM driver completed WDF D0Entry
   and holds both references. Legacy ENROLL uses no input. */
#define SUNXI_PEP_PWM2_ENROLL_VERSION    1u
#define SUNXI_PEP_PWM2_ENROLL_INITIAL_D0 (1u << 0)

typedef struct {
    ULONG Size;
    ULONG Version;
    ULONG Flags;
    ULONG Reserved;
} SUNXI_PEP_PWM2_ENROLL_V1;

#define SUNXI_PEP_PWM2_F1_LATENCY 10000ULL
#define SUNXI_PEP_PWM2_F1_RESIDENCY 100000ULL
