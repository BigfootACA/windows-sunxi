/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../../lib/sunxi_common/sunxi_common.h"
NTSTATUS EtValidateFirmware(WDFDEVICE device, BOOLEAN *passive)
{
    static const SUNXI_VARIANT variants[] = {{"etek,et7304", NULL}};
    const SUNXI_VARIANT *match = NULL;
    SUNXI_DSD dsd = NULL;
    SUNXI_ARG arg = NULL;
    ULONGLONG locked = 0;
    *passive = FALSE;
    NTSTATUS status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device), &dsd);
    if (!NT_SUCCESS(status)) return status;
    status = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(status)) status = SunxiMatchCompatible(dsd, variants, 1, &match);
    if (NT_SUCCESS(status)) status = SunxiProperty(dsd, "sunxi,usb-device-role-locked", &arg);
    if (NT_SUCCESS(status)) status = SunxiInteger(arg, &locked);
    // Starting the policy manager may renegotiate power and data roles.
    // On a pinned port the firmware policy stays in charge: the device starts
    // passive, without opening I2C or connecting the (level, asserted until
    // cleared) alert interrupt, so it reports working and touches nothing.
    if (NT_SUCCESS(status) && locked) *passive = TRUE;
    ExFreePool(dsd);
    return status;
}
