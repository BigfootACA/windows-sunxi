/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_AXP_BATTERY_TELEMETRY_H
#define SUNXI_AXP_BATTERY_TELEMETRY_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT32 uint32_t;
typedef INT32 int32_t;
typedef UINT64 uint64_t;
typedef INT64 int64_t;
#define UINT32_MAX 0xffffffffu
#define UINT64_MAX 0xffffffffffffffffull
#define INT32_MAX 2147483647
#define INT32_MIN (-INT32_MAX - 1)
#else
#include <stdint.h>
#endif

#define SUNXI_BATTERY_TELEMETRY_VERSION 1u
#define SUNXI_BATTERY_UNKNOWN_U32 UINT32_MAX
#define SUNXI_BATTERY_UNKNOWN_I32 INT32_MIN

typedef enum {
    SunxiBatteryPresenceUnknown = 0,
    SunxiBatteryPresenceAbsent = 1,
    SunxiBatteryPresencePresent = 2
} SUNXI_BATTERY_PRESENCE;

enum {
    SUNXI_BATTERY_VALID_VOLTAGE_UV = 1u << 0,
    SUNXI_BATTERY_VALID_REMAINING_UWH = 1u << 1,
    SUNXI_BATTERY_VALID_FULL_UWH = 1u << 2,
    SUNXI_BATTERY_VALID_RATE_UW = 1u << 3,
    SUNXI_BATTERY_VALID_INPUT = 1u << 4,
    SUNXI_BATTERY_VALID_SOC_PERMILLE = 1u << 5
};

typedef struct {
    uint32_t Version;
    uint32_t Size;
    uint64_t PackGeneration;
    uint64_t SampleTime100ns;
    uint32_t Valid;
    SUNXI_BATTERY_PRESENCE Presence;
    uint32_t VoltageMicrovolts;
    uint32_t RemainingMicrowattHours;
    uint32_t FullChargedMicrowattHours;
    int64_t RateMicrowatts;
    uint32_t StateOfChargePermille;
    uint32_t InputPresent;
} SUNXI_BATTERY_TELEMETRY;

typedef struct {
    uint64_t PackGeneration;
    uint32_t VoltageMillivolts;
    uint32_t RemainingMilliwattHours;
    uint32_t FullChargedMilliwattHours;
    int32_t RateMilliwatts;
    uint32_t PowerState;
} SUNXI_BATTERY_REPORT;

enum {
    SUNXI_BATTERY_POWER_ON_BATTERY = 1u << 0,
    SUNXI_BATTERY_POWER_CHARGING = 1u << 1,
    SUNXI_BATTERY_POWER_DISCHARGING = 1u << 2
};

typedef struct {
    uint64_t Generation;
    uint32_t LastPresence;
    uint32_t HasGeneration;
} SUNXI_BATTERY_PACK_TRACKER;

typedef enum {
    SunxiBatterySampleOk = 0,
    SunxiBatterySampleUnknown,
    SunxiBatterySampleAbsent,
    SunxiBatterySampleStale,
    SunxiBatterySampleInvalid
} SUNXI_BATTERY_SAMPLE_RESULT;

SUNXI_BATTERY_SAMPLE_RESULT SunxiBatteryValidateAndConvert(
    const SUNXI_BATTERY_TELEMETRY *sample,
    uint64_t expectedGeneration,
    uint64_t now100ns,
    uint64_t maxAge100ns,
    SUNXI_BATTERY_REPORT *report);
uint64_t SunxiBatteryObservePresence(SUNXI_BATTERY_PACK_TRACKER *tracker,
    SUNXI_BATTERY_PRESENCE presence);

#endif
