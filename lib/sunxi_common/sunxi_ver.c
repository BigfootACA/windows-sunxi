/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_common.h"
NTSTATUS SunxiCheckInterface(SUNXI_DSD dsd)
{
    SUNXI_ARG arg;
    ULONGLONG version;
    NTSTATUS s = SunxiProperty(dsd, "sunxi,acpi-interface", &arg);
    if (!NT_SUCCESS(s)) return s;
    s = SunxiInteger(arg, &version);
    if (!NT_SUCCESS(s)) return s;
    return version == 1 ? STATUS_SUCCESS : STATUS_REVISION_MISMATCH;
}
