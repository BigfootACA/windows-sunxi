/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_res.h"
#ifndef SUNXI_WDM
PCM_PARTIAL_RESOURCE_DESCRIPTOR SunxiResource(WDFCMRESLIST resources, UCHAR type,
    UCHAR connectionClass, ULONG index)
{
    ULONG i;
    for (i = 0; i < WdfCmResourceListGetCount(resources); ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(resources, i);
        if (!d || d->Type != type) continue;
        if (type == CmResourceTypeConnection && d->u.Connection.Class != connectionClass) continue;
        if (index-- == 0) return d;
    }
    return NULL;
}
#endif
