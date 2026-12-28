/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <spb.h>
#include <gpio.h>
#include "imx214.h"

typedef struct _IMX214_REGVAL {
    USHORT Reg;
    UCHAR Val;
} IMX214_REGVAL;

/* Default tuning and MIPI timing registers (BSP imx214.c sensor_default_regs). */
static const IMX214_REGVAL g_Imx214DefaultRegs[] = {
    {0x0101, 0x03}, {0x0105, 0x01}, {0x0106, 0x01}, {0x4550, 0x02},
    {0x4601, 0x04}, {0x4642, 0x01}, {0x6227, 0x11}, {0x6276, 0x00},
    {0x900E, 0x06}, {0xA802, 0x90}, {0xA803, 0x11}, {0xA804, 0x62},
    {0xA805, 0x77}, {0xA806, 0xAE}, {0xA807, 0x34}, {0xA808, 0xAE},
    {0xA809, 0x35}, {0xA80A, 0x62}, {0xA80B, 0x83}, {0xAE33, 0x00},
    {0x4174, 0x00}, {0x4175, 0x11}, {0x4612, 0x29}, {0x461B, 0x2C},
    {0x461F, 0x06}, {0x4635, 0x07}, {0x4637, 0x30}, {0x463F, 0x18},
    {0x4641, 0x0D}, {0x465B, 0x2C}, {0x465F, 0x2B}, {0x4663, 0x2B},
    {0x4667, 0x24}, {0x466F, 0x24}, {0x470E, 0x09}, {0x4909, 0xAB},
    {0x490B, 0x95}, {0x4915, 0x5D}, {0x4A5F, 0xFF}, {0x4A61, 0xFF},
    {0x4A73, 0x62}, {0x4A85, 0x00}, {0x4A87, 0xFF}, {0x583C, 0x04},
    {0x620E, 0x04}, {0x6EB2, 0x01}, {0x6EB3, 0x00}, {0x9300, 0x02},
    {0x080B, 119},  {0x080D, 55},   {0x080F, 103},  {0x0811, 55},
    {0x0813, 55},   {0x0815, 55},   {0x0817, 223},  {0x0819, 47},
};

/*
 * 1920x1080 @ 30fps RAW10, 4-lane, 24 MHz MCLK (BSP sensor_1080p_regs).
 * PLL: pre=3, mult=100 (0x64) -> VCO=800 MHz -> 800 Mbps/lane (0x0820=0x0C80 = 3200 Mbps).
 * Pixel clock: 4 * 800 / (2 * 5) = 320 MHz.
 * HTS = 5008 (0x1390), VTS = 2128 (0x0850) -> LineTime = 15650 ns, FPS = 30.03.
 */
static const IMX214_REGVAL g_Imx214Mode1080p[] = {
    {0x0114, 0x03}, {0x0220, 0x00}, {0x0221, 0x11}, {0x0222, 0x01},
    {0x0340, 0x08}, {0x0341, 0x50}, {0x0342, 0x13}, {0x0343, 0x90},
    {0x0344, 0x00}, {0x0345, 0xB8}, {0x0346, 0x01}, {0x0347, 0xE0},
    {0x0348, 0x0F}, {0x0349, 0xB7}, {0x034A, 0x0A}, {0x034B, 0x4F},
    {0x0381, 0x01}, {0x0383, 0x01}, {0x0385, 0x01}, {0x0387, 0x01},
    {0x0900, 0x01}, {0x0901, 0x22}, {0x0902, 0x02}, {0x3000, 0x35},
    {0x3054, 0x01}, {0x305C, 0x11}, {0x0112, 0x0A}, {0x0113, 0x0A},
    {0x034C, 0x07}, {0x034D, 0x80}, {0x034E, 0x04}, {0x034F, 0x38},
    {0x0401, 0x00}, {0x0404, 0x00}, {0x0405, 0x10}, {0x0408, 0x00},
    {0x0409, 0x00}, {0x040A, 0x00}, {0x040B, 0x00}, {0x040C, 0x07},
    {0x040D, 0x80}, {0x040E, 0x04}, {0x040F, 0x38}, {0x0301, 0x05},
    {0x0303, 0x02}, {0x0305, 0x03}, {0x0306, 0x00}, {0x0307, 0x64},
    {0x0309, 0x0A}, {0x030B, 0x01}, {0x0310, 0x00}, {0x0820, 0x0C},
    {0x0821, 0x80}, {0x0822, 0x00}, {0x0823, 0x00}, {0x3A03, 0x06},
    {0x3A04, 0x28}, {0x3A05, 0x04}, {0x0B06, 0x01}, {0x30A2, 0x00},
    {0x30B4, 0x00}, {0x3A02, 0xFF}, {0x3011, 0x00}, {0x3013, 0x01},
    {0x0202, 0x08}, {0x0203, 0x46}, {0x0224, 0x01}, {0x0225, 0xF4},
    {0x0204, 0x00}, {0x0205, 0x00}, {0x020E, 0x01}, {0x020F, 0x00},
    {0x0210, 0x01}, {0x0211, 0x00}, {0x0212, 0x01}, {0x0213, 0x00},
    {0x0214, 0x01}, {0x0215, 0x00}, {0x0216, 0x00}, {0x0217, 0x00},
    {0x4170, 0x00}, {0x4171, 0x10}, {0x4176, 0x00}, {0x4177, 0x3C},
    {0xAE20, 0x04}, {0xAE21, 0x5C}, {0x0138, 0x01},
};

/*
 * 1920x1080 @ 60fps RAW10, 4-lane, 24 MHz MCLK.
 * Derived from proven 1080p30 2x2-binned readout:
 * PLL: pre=3, mult=120 (0x78) -> VCO=960 MHz -> 960 Mbps/lane (0x0820=0x0F00 = 3840 Mbps).
 * Pixel clock: 4 * 960 / (2 * 5) = 384 MHz.
 * HTS = 5008 (0x1390), VTS = 1278 (0x04FE, 198 lines VBlank) -> LineTime = 13042 ns, FPS = 60.00.
 * Initial coarse exposure = 1268 (0x04F4 = VTS - 10).
 */
static const IMX214_REGVAL g_Imx214Mode1080p60[] = {
    {0x0114, 0x03}, {0x0220, 0x00}, {0x0221, 0x11}, {0x0222, 0x01},
    {0x0340, 0x04}, {0x0341, 0xFE}, {0x0342, 0x13}, {0x0343, 0x90},
    {0x0344, 0x00}, {0x0345, 0xB8}, {0x0346, 0x01}, {0x0347, 0xE0},
    {0x0348, 0x0F}, {0x0349, 0xB7}, {0x034A, 0x0A}, {0x034B, 0x4F},
    {0x0381, 0x01}, {0x0383, 0x01}, {0x0385, 0x01}, {0x0387, 0x01},
    {0x0900, 0x01}, {0x0901, 0x22}, {0x0902, 0x02}, {0x3000, 0x35},
    {0x3054, 0x01}, {0x305C, 0x11}, {0x0112, 0x0A}, {0x0113, 0x0A},
    {0x034C, 0x07}, {0x034D, 0x80}, {0x034E, 0x04}, {0x034F, 0x38},
    {0x0401, 0x00}, {0x0404, 0x00}, {0x0405, 0x10}, {0x0408, 0x00},
    {0x0409, 0x00}, {0x040A, 0x00}, {0x040B, 0x00}, {0x040C, 0x07},
    {0x040D, 0x80}, {0x040E, 0x04}, {0x040F, 0x38}, {0x0301, 0x05},
    {0x0303, 0x02}, {0x0305, 0x03}, {0x0306, 0x00}, {0x0307, 0x78},
    {0x0309, 0x0A}, {0x030B, 0x01}, {0x0310, 0x00}, {0x0820, 0x0F},
    {0x0821, 0x00}, {0x0822, 0x00}, {0x0823, 0x00}, {0x3A03, 0x06},
    {0x3A04, 0x28}, {0x3A05, 0x04}, {0x0B06, 0x01}, {0x30A2, 0x00},
    {0x30B4, 0x00}, {0x3A02, 0xFF}, {0x3011, 0x00}, {0x3013, 0x01},
    {0x0202, 0x04}, {0x0203, 0xF4}, {0x0224, 0x01}, {0x0225, 0xF4},
    {0x0204, 0x00}, {0x0205, 0x00}, {0x020E, 0x01}, {0x020F, 0x00},
    {0x0210, 0x01}, {0x0211, 0x00}, {0x0212, 0x01}, {0x0213, 0x00},
    {0x0214, 0x01}, {0x0215, 0x00}, {0x0216, 0x00}, {0x0217, 0x00},
    {0x4170, 0x00}, {0x4171, 0x10}, {0x4176, 0x00}, {0x4177, 0x3C},
    {0xAE20, 0x04}, {0xAE21, 0x5C}, {0x0138, 0x01},
};

/*
 * 3840x2160 RAW10, 4-lane (BSP sensor_4k_videos).
 * PLL: 800 Mbps/lane -> 320 MHz pixel clock, HTS=5008, VTS=3130 -> LineTime=15650 ns.
 */
static const IMX214_REGVAL g_Imx214Mode4k[] = {
    {0x0114, 0x03}, {0x0220, 0x00}, {0x0221, 0x11}, {0x0222, 0x01},
    {0x0340, 0x0C}, {0x0341, 0x3A}, {0x0342, 0x13}, {0x0343, 0x90},
    {0x0344, 0x00}, {0x0345, 0xB8}, {0x0346, 0x01}, {0x0347, 0xE0},
    {0x0348, 0x0F}, {0x0349, 0xB7}, {0x034A, 0x0A}, {0x034B, 0x4F},
    {0x0381, 0x01}, {0x0383, 0x01}, {0x0385, 0x01}, {0x0387, 0x01},
    {0x0900, 0x00}, {0x0901, 0x00}, {0x0902, 0x00}, {0x3000, 0x35},
    {0x3054, 0x01}, {0x305C, 0x11}, {0x0112, 0x0A}, {0x0113, 0x0A},
    {0x034C, 0x0F}, {0x034D, 0x00}, {0x034E, 0x08}, {0x034F, 0x70},
    {0x0401, 0x00}, {0x0404, 0x00}, {0x0405, 0x10}, {0x0408, 0x00},
    {0x0409, 0x00}, {0x040A, 0x00}, {0x040B, 0x00}, {0x040C, 0x0F},
    {0x040D, 0x00}, {0x040E, 0x08}, {0x040F, 0x70}, {0x0301, 0x05},
    {0x0303, 0x02}, {0x0305, 0x03}, {0x0306, 0x00}, {0x0307, 0x64},
    {0x0309, 0x0A}, {0x030B, 0x01}, {0x0310, 0x00}, {0x0820, 0x0C},
    {0x0821, 0x80}, {0x0822, 0x00}, {0x0823, 0x00}, {0x3A03, 0x09},
    {0x3A04, 0xA0}, {0x3A05, 0x04}, {0x0B06, 0x01}, {0x30A2, 0x00},
    {0x30B4, 0x00}, {0x3A02, 0xFF}, {0x3011, 0x00}, {0x3013, 0x01},
    {0x0202, 0x09}, {0x0203, 0x32}, {0x0224, 0x01}, {0x0225, 0xF4},
    {0x0204, 0x00}, {0x0205, 0x00}, {0x020E, 0x01}, {0x020F, 0x00},
    {0x0210, 0x01}, {0x0211, 0x00}, {0x0212, 0x01}, {0x0213, 0x00},
    {0x0214, 0x01}, {0x0215, 0x00}, {0x0216, 0x00}, {0x0217, 0x00},
    {0x4170, 0x00}, {0x4171, 0x10}, {0x4176, 0x00}, {0x4177, 0x3C},
    {0xAE20, 0x04}, {0xAE21, 0x5C}, {0x0138, 0x01},
};

/*
 * 4208x3120 RAW10, 4-lane (BSP sensor_13mega_regs).
 * PLL: 800 Mbps/lane -> 320 MHz pixel clock, HTS=5008, VTS=3194 -> LineTime=15650 ns.
 */
static const IMX214_REGVAL g_Imx214Mode13mp[] = {
    {0x0114, 0x03}, {0x0220, 0x00}, {0x0221, 0x11}, {0x0222, 0x01},
    {0x0340, 0x0C}, {0x0341, 0x7A}, {0x0342, 0x13}, {0x0343, 0x90},
    {0x0344, 0x00}, {0x0345, 0x00}, {0x0346, 0x00}, {0x0347, 0x00},
    {0x0348, 0x10}, {0x0349, 0x6F}, {0x034A, 0x0C}, {0x034B, 0x2F},
    {0x0381, 0x01}, {0x0383, 0x01}, {0x0385, 0x01}, {0x0387, 0x01},
    {0x0900, 0x00}, {0x0901, 0x00}, {0x0902, 0x00}, {0x3000, 0x35},
    {0x3054, 0x01}, {0x305C, 0x11}, {0x0112, 0x0A}, {0x0113, 0x0A},
    {0x034C, 0x10}, {0x034D, 0x70}, {0x034E, 0x0C}, {0x034F, 0x30},
    {0x0401, 0x00}, {0x0404, 0x00}, {0x0405, 0x10}, {0x0408, 0x00},
    {0x0409, 0x00}, {0x040A, 0x00}, {0x040B, 0x00}, {0x040C, 0x10},
    {0x040D, 0x70}, {0x040E, 0x0C}, {0x040F, 0x30}, {0x0301, 0x05},
    {0x0303, 0x02}, {0x0305, 0x03}, {0x0306, 0x00}, {0x0307, 0x64},
    {0x0309, 0x0A}, {0x030B, 0x01}, {0x0310, 0x00}, {0x0820, 0x0C},
    {0x0821, 0x80}, {0x0822, 0x00}, {0x0823, 0x00}, {0x3A03, 0x08},
    {0x3A04, 0xD0}, {0x3A05, 0x02}, {0x0B06, 0x01}, {0x30A2, 0x00},
    {0x30B4, 0x00}, {0x3A02, 0xFF}, {0x3011, 0x00}, {0x3013, 0x01},
    {0x0202, 0x0C}, {0x0203, 0x70}, {0x0224, 0x01}, {0x0225, 0xF4},
    {0x0204, 0x00}, {0x0205, 0x00}, {0x020E, 0x01}, {0x020F, 0x00},
    {0x0210, 0x01}, {0x0211, 0x00}, {0x0212, 0x01}, {0x0213, 0x00},
    {0x0214, 0x01}, {0x0215, 0x00}, {0x0216, 0x00}, {0x0217, 0x00},
    {0x4170, 0x00}, {0x4171, 0x10}, {0x4176, 0x00}, {0x4177, 0x3C},
    {0xAE20, 0x04}, {0xAE21, 0x5C}, {0x0138, 0x01},
};

typedef struct _IMX214_MODE_DESC {
    IMX214_MODE_TIMING Timing;
    const IMX214_REGVAL *Table;
    ULONG Count;
} IMX214_MODE_DESC;

static const IMX214_MODE_DESC g_Imx214Modes[] = {
    { { 1920u, 1080u, 30u, 2128u, 5008u, 15650u }, g_Imx214Mode1080p,   RTL_NUMBER_OF(g_Imx214Mode1080p)   },
    { { 1920u, 1080u, 60u, 1278u, 5008u, 13042u }, g_Imx214Mode1080p60, RTL_NUMBER_OF(g_Imx214Mode1080p60) },
    { { 3840u, 2160u, 30u, 3130u, 5008u, 15650u }, g_Imx214Mode4k,      RTL_NUMBER_OF(g_Imx214Mode4k)      },
    { { 4208u, 3120u, 30u, 3194u, 5008u, 15650u }, g_Imx214Mode13mp,    RTL_NUMBER_OF(g_Imx214Mode13mp)    },
};

static const IMX214_MODE_DESC *Imx214SelectMode(_In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Fps)
{
    const ULONG targetFps = (Fps == 0u) ? 30u : ((Fps >= 50u) ? 60u : 30u);
    const IMX214_MODE_DESC *fallback = NULL;
    for (ULONG i = 0u; i < RTL_NUMBER_OF(g_Imx214Modes); ++i) {
        const IMX214_MODE_DESC *m = &g_Imx214Modes[i];
        if (m->Timing.Width == Width && m->Timing.Height == Height) {
            if (m->Timing.Fps == targetFps) return m;
            if (!fallback) fallback = m;
        }
    }
    return fallback;
}

BOOLEAN Imx214GetModeTiming(
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ ULONG Fps,
    _Out_ IMX214_MODE_TIMING *TimingOut)
{
    if (!TimingOut) return FALSE;
    RtlZeroMemory(TimingOut, sizeof(*TimingOut));
    const IMX214_MODE_DESC *m = Imx214SelectMode(Width, Height, Fps);
    if (!m) return FALSE;
    *TimingOut = m->Timing;
    return TRUE;
}

static VOID Imx214SleepMs(_In_ ULONG Ms)
{
    LARGE_INTEGER delay;
    delay.QuadPart = -(LONGLONG)Ms * 10000LL;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

static NTSTATUS OpenConnectionTarget(
    _In_ WDFDEVICE Device,
    _In_ const CM_PARTIAL_RESOURCE_DESCRIPTOR *Desc,
    _In_ ACCESS_MASK Access,
    _Out_ WDFIOTARGET *OutTarget)
{
    *OutTarget = NULL;
    DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_SIZE);
    NTSTATUS status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path, Desc->u.Connection.IdLowPart, Desc->u.Connection.IdHighPart);
    if (!NT_SUCCESS(status)) return status;

    WDFIOTARGET target = NULL;
    status = WdfIoTargetCreate(Device, WDF_NO_OBJECT_ATTRIBUTES, &target);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_TARGET_OPEN_PARAMS open;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &path, Access);
    status = WdfIoTargetOpen(target, &open);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(target);
        return status;
    }
    *OutTarget = target;
    return STATUS_SUCCESS;
}

static VOID CloseTarget(_Inout_ WDFIOTARGET *Target)
{
    if (*Target) {
        WdfIoTargetClose(*Target);
        WdfObjectDelete(*Target);
        *Target = NULL;
    }
}

static NTSTATUS WriteGpioPin(_In_ WDFIOTARGET Target, _In_ UCHAR Level)
{
    if (!Target) return STATUS_SUCCESS;
    UCHAR val = Level ? 1u : 0u;
    UCHAR echo = 0u;
    WDF_MEMORY_DESCRIPTOR inDesc, outDesc;
    WDF_REQUEST_SEND_OPTIONS opt;
    ULONG_PTR bytes = 0;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &val, sizeof(val));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, &echo, sizeof(echo));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opt, WDF_REL_TIMEOUT_IN_MS(250));
    return WdfIoTargetSendIoctlSynchronously(Target, NULL, IOCTL_GPIO_WRITE_PINS, &inDesc, &outDesc, &opt, &bytes);
}

NTSTATUS Imx214OpenResources(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST Translated,
    _Inout_ IMX214_SENSOR *Sensor)
{
    RtlZeroMemory(Sensor, sizeof(*Sensor));
    if (!Translated) return STATUS_SUCCESS;

    const ULONG count = WdfCmResourceListGetCount(Translated);
    ULONG gpioIdx = 0u;
    for (ULONG i = 0u; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(Translated, i);
        if (!r || r->Type != CmResourceTypeConnection) continue;

        if (r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C &&
            !Sensor->I2c) {
            NTSTATUS st = OpenConnectionTarget(Device, r, GENERIC_READ | GENERIC_WRITE, &Sensor->I2c);
            if (!NT_SUCCESS(st)) {
                Imx214CloseResources(Sensor);
                return st;
            }
        } else if (r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
                   r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO) {
            WDFIOTARGET *slot = (gpioIdx == 0u) ? &Sensor->PwdnGpio :
                                (gpioIdx == 1u) ? &Sensor->ResetGpio : NULL;
            if (slot) {
                NTSTATUS st = OpenConnectionTarget(Device, r, GENERIC_WRITE, slot);
                if (!NT_SUCCESS(st)) {
                    Imx214CloseResources(Sensor);
                    return st;
                }
            }
            ++gpioIdx;
        }
    }
    return STATUS_SUCCESS;
}

VOID Imx214CloseResources(_Inout_ IMX214_SENSOR *Sensor)
{
    CloseTarget(&Sensor->I2c);
    CloseTarget(&Sensor->PwdnGpio);
    CloseTarget(&Sensor->ResetGpio);
    Sensor->Powered = FALSE;
    Sensor->Streaming = FALSE;
}

NTSTATUS Imx214ReadReg(_In_ const IMX214_SENSOR *Sensor, _In_ USHORT Reg, _Out_ PUCHAR Value)
{
    *Value = 0u;
    if (!Sensor || !Sensor->I2c) return STATUS_DEVICE_NOT_READY;

    UCHAR addr[2] = { (UCHAR)(Reg >> 8), (UCHAR)(Reg & 0xFFu) };
    SPB_TRANSFER_LIST_AND_ENTRIES(2) list;
    SPB_TRANSFER_LIST_INIT(&list.List, 2);
    list.List.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, addr, sizeof(addr));
    list.ExtraTransfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, Value, 1);

    WDF_MEMORY_DESCRIPTOR desc;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&desc, &list, sizeof(list));
    WDF_REQUEST_SEND_OPTIONS opt;
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opt, WDF_REL_TIMEOUT_IN_MS(500));

    ULONG_PTR transferred = 0;
    NTSTATUS status = WdfIoTargetSendIoctlSynchronously(
        Sensor->I2c, NULL, IOCTL_SPB_EXECUTE_SEQUENCE, &desc, NULL, &opt, &transferred);
    if (NT_SUCCESS(status) && transferred != 3) status = STATUS_DEVICE_DATA_ERROR;
    return status;
}

NTSTATUS Imx214WriteReg(_In_ const IMX214_SENSOR *Sensor, _In_ USHORT Reg, _In_ UCHAR Value)
{
    if (!Sensor || !Sensor->I2c) return STATUS_DEVICE_NOT_READY;

    UCHAR buf[3] = { (UCHAR)(Reg >> 8), (UCHAR)(Reg & 0xFFu), Value };
    WDF_MEMORY_DESCRIPTOR desc;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&desc, buf, sizeof(buf));
    WDF_REQUEST_SEND_OPTIONS opt;
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opt, WDF_REL_TIMEOUT_IN_MS(500));

    ULONG_PTR transferred = 0;
    NTSTATUS status = WdfIoTargetSendWriteSynchronously(Sensor->I2c, NULL, &desc, NULL, &opt, &transferred);
    if (NT_SUCCESS(status) && transferred != sizeof(buf)) status = STATUS_DEVICE_DATA_ERROR;
    return status;
}

static NTSTATUS Imx214WriteTable(_In_ const IMX214_SENSOR *Sensor, _In_ const IMX214_REGVAL *Table, _In_ ULONG Count)
{
    for (ULONG i = 0u; i < Count; ++i) {
        NTSTATUS st = Imx214WriteReg(Sensor, Table[i].Reg, Table[i].Val);
        if (!NT_SUCCESS(st)) return st;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS Imx214EnsurePowered(_Inout_ IMX214_SENSOR *Sensor)
{
    if (Sensor->Powered) return STATUS_SUCCESS;
    /* Firmware already raised PE8/PE9 and enabled MCLK1; assert high via GpioClx to be certain. */
    (VOID)WriteGpioPin(Sensor->PwdnGpio, 1u);
    (VOID)WriteGpioPin(Sensor->ResetGpio, 1u);
    Imx214SleepMs(10u);
    Sensor->Powered = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS Imx214Probe(_Inout_ IMX214_SENSOR *Sensor, _Out_opt_ PUSHORT ChipIdOut)
{
    if (ChipIdOut) *ChipIdOut = 0u;
    if (!Sensor || !Sensor->I2c) return STATUS_DEVICE_NOT_READY;
    (VOID)Imx214EnsurePowered(Sensor);

    UCHAR hi = 0u, lo = 0u;
    NTSTATUS st = Imx214ReadReg(Sensor, IMX214_REG_MODEL_ID_HI, &hi);
    if (NT_SUCCESS(st)) st = Imx214ReadReg(Sensor, IMX214_REG_MODEL_ID_LO, &lo);
    if (!NT_SUCCESS(st)) {
        /* Try a clean reset pulse once if the sensor was left asleep. */
        (VOID)WriteGpioPin(Sensor->PwdnGpio, 0u);
        (VOID)WriteGpioPin(Sensor->ResetGpio, 0u);
        Imx214SleepMs(5u);
        (VOID)WriteGpioPin(Sensor->PwdnGpio, 1u);
        (VOID)WriteGpioPin(Sensor->ResetGpio, 1u);
        Imx214SleepMs(30u);
        st = Imx214ReadReg(Sensor, IMX214_REG_MODEL_ID_HI, &hi);
        if (NT_SUCCESS(st)) st = Imx214ReadReg(Sensor, IMX214_REG_MODEL_ID_LO, &lo);
    }
    if (!NT_SUCCESS(st)) return st;

    const USHORT id = (USHORT)(((USHORT)hi << 8) | lo);
    Sensor->ChipId = id;
    if (ChipIdOut) *ChipIdOut = id;
    return (id == IMX214_CHIP_ID) ? STATUS_SUCCESS : STATUS_DEVICE_DOES_NOT_EXIST;
}

NTSTATUS Imx214Standby(_Inout_ IMX214_SENSOR *Sensor)
{
    if (!Sensor || !Sensor->I2c) return STATUS_SUCCESS;
    NTSTATUS st = Imx214WriteReg(Sensor, IMX214_REG_MODE_SELECT, 0x00u);
    Sensor->Streaming = FALSE;
    return st;
}

NTSTATUS Imx214StartStreamEx(
    _Inout_ IMX214_SENSOR *Sensor,
    _In_ ULONG Width,
    _In_ ULONG Height,
    _In_ ULONG Fps)
{
    if (!Sensor || !Sensor->I2c) return STATUS_SUCCESS;
    (VOID)Imx214EnsurePowered(Sensor);

    const IMX214_MODE_DESC *mode = Imx214SelectMode(Width, Height, Fps);
    if (!mode) return STATUS_NOT_SUPPORTED;

    NTSTATUS st = Imx214WriteReg(Sensor, IMX214_REG_MODE_SELECT, 0x00u);
    if (!NT_SUCCESS(st)) return st;
    st = Imx214WriteTable(Sensor, g_Imx214DefaultRegs, RTL_NUMBER_OF(g_Imx214DefaultRegs));
    if (!NT_SUCCESS(st)) return st;
    st = Imx214WriteTable(Sensor, mode->Table, mode->Count);
    if (!NT_SUCCESS(st)) return st;
    st = Imx214WriteReg(Sensor, IMX214_REG_MODE_SELECT, 0x01u);
    if (!NT_SUCCESS(st)) return st;

    Sensor->CurrentWidth = mode->Timing.Width;
    Sensor->CurrentHeight = mode->Timing.Height;
    Sensor->CurrentFps = mode->Timing.Fps;
    Sensor->CurrentVts = mode->Timing.Vts;
    Sensor->CurrentLineTimeNs = mode->Timing.LineTimeNs;
    Sensor->Streaming = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS Imx214StartStream(_Inout_ IMX214_SENSOR *Sensor, _In_ ULONG Width, _In_ ULONG Height)
{
    return Imx214StartStreamEx(Sensor, Width, Height, 30u);
}

NTSTATUS Imx214SetExposureGain(_Inout_ IMX214_SENSOR *Sensor, _In_ ULONG ExposureLines, _In_ ULONG Gain16)
{
    if (!Sensor || !Sensor->I2c) return STATUS_DEVICE_NOT_READY;
    if (Gain16 < 16u) Gain16 = 16u;
    if (Gain16 > 256u) Gain16 = 256u;
    ULONG maxExp = (Sensor->CurrentVts > 10u) ? (Sensor->CurrentVts - 10u) : 2118u;
    if (ExposureLines < 4u) ExposureLines = 4u;
    if (ExposureLines > maxExp) ExposureLines = maxExp;

    /* Analog gain register: gain_ana = 512 - 8192 / gain16 (BSP imx214.c sensor_s_gain). */
    ULONG gainAna = 512u - (8192u / Gain16);
    if (gainAna > 480u) gainAna = 480u;

    NTSTATUS st = Imx214WriteReg(Sensor, 0x0104u, 0x01u);
    if (!NT_SUCCESS(st)) return st;
    st = Imx214WriteReg(Sensor, 0x0202u, (UCHAR)((ExposureLines >> 8) & 0xFFu));
    if (NT_SUCCESS(st)) st = Imx214WriteReg(Sensor, 0x0203u, (UCHAR)(ExposureLines & 0xFFu));
    if (NT_SUCCESS(st)) st = Imx214WriteReg(Sensor, 0x0204u, (UCHAR)((gainAna >> 8) & 0xFFu));
    if (NT_SUCCESS(st)) st = Imx214WriteReg(Sensor, 0x0205u, (UCHAR)(gainAna & 0xFFu));
    /* Release group hold even on a failed payload write. A subsequent
     * full update can then recover without a sensor power cycle. */
    const NTSTATUS release = Imx214WriteReg(Sensor, 0x0104u, 0x00u);
    return NT_SUCCESS(st) ? release : st;
}
