/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <wdf.h>
#include "musb_hw.h"

/* {A7339300-4D55-5342-9300-53554E584900} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_MUSB_OTG,
    0xa7339300, 0x4d55, 0x5342, 0x93, 0x00, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x00);

#define FILE_DEVICE_SUNXI_MUSB         0x8030u
#define IOCTL_SUNXI_MUSB_QUERY_ROLE    CTL_CODE(FILE_DEVICE_SUNXI_MUSB, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_MUSB_SET_ROLE      CTL_CODE(FILE_DEVICE_SUNXI_MUSB, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct _SUNXI_MUSB_ROLE_INFO_OUT {
    ULONG CurrentRole;    /* SUNXI_MUSB_ROLE: 0=None, 1=Host, 2=Device */
    ULONG DetectedRole;   /* Hardware sensed role */
    ULONG RawIscr;
    ULONG IdGrounded;
    ULONG VbusValid;
    ULONG RoleSwitches;
} SUNXI_MUSB_ROLE_INFO_OUT;

typedef struct _SUNXI_MUSB_MMIO {
    PUCHAR Regs;
    SIZE_T RegBytes;
} SUNXI_MUSB_MMIO;

static __inline uint8_t MusbMmioRead8(void *ctx, uint32_t off)
{
    SUNXI_MUSB_MMIO *m = (SUNXI_MUSB_MMIO *)ctx;
    if (!m || !m->Regs || off >= m->RegBytes) return 0u;
    return READ_REGISTER_UCHAR((volatile UCHAR *)(m->Regs + off));
}

static __inline uint16_t MusbMmioRead16(void *ctx, uint32_t off)
{
    SUNXI_MUSB_MMIO *m = (SUNXI_MUSB_MMIO *)ctx;
    if (!m || !m->Regs || off + 2u > m->RegBytes) return 0u;
    return READ_REGISTER_USHORT((volatile USHORT *)(m->Regs + off));
}

static __inline uint32_t MusbMmioRead32(void *ctx, uint32_t off)
{
    SUNXI_MUSB_MMIO *m = (SUNXI_MUSB_MMIO *)ctx;
    if (!m || !m->Regs || off + 4u > m->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(m->Regs + off));
}

static __inline void MusbMmioWrite8(void *ctx, uint32_t off, uint8_t val)
{
    SUNXI_MUSB_MMIO *m = (SUNXI_MUSB_MMIO *)ctx;
    if (!m || !m->Regs || off >= m->RegBytes) return;
    WRITE_REGISTER_UCHAR((volatile UCHAR *)(m->Regs + off), val);
}

static __inline void MusbMmioWrite16(void *ctx, uint32_t off, uint16_t val)
{
    SUNXI_MUSB_MMIO *m = (SUNXI_MUSB_MMIO *)ctx;
    if (!m || !m->Regs || off + 2u > m->RegBytes) return;
    WRITE_REGISTER_USHORT((volatile USHORT *)(m->Regs + off), val);
}

static __inline void MusbMmioWrite32(void *ctx, uint32_t off, uint32_t val)
{
    SUNXI_MUSB_MMIO *m = (SUNXI_MUSB_MMIO *)ctx;
    if (!m || !m->Regs || off + 4u > m->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(m->Regs + off), val);
}

static __inline void MusbMmioDelayUs(void *ctx, uint32_t us)
{
    UNREFERENCED_PARAMETER(ctx);
    KeStallExecutionProcessor(us);
}

static __inline SUNXI_MUSB_HW_IO MusbMakeIo(SUNXI_MUSB_MMIO *m)
{
    SUNXI_MUSB_HW_IO io = {
        m,
        MusbMmioRead8,
        MusbMmioRead16,
        MusbMmioRead32,
        MusbMmioWrite8,
        MusbMmioWrite16,
        MusbMmioWrite32,
        MusbMmioDelayUs
    };
    return io;
}

/* Role-specific EvtDriverDeviceAdd handlers */
NTSTATUS MusbAddUrsDualRole(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit);
NTSTATUS MusbAddUfxFunction(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit);
NTSTATUS MusbAddUcxHost(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit);
