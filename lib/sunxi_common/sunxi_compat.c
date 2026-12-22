/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_common.h"
#include <string.h>
NTSTATUS SunxiMatchCompatible(SUNXI_DSD dsd, const SUNXI_VARIANT *table, ULONG count, const SUNXI_VARIANT **match)
{
    SUNXI_ARG list;
    ULONG i, j;
    NTSTATUS s;
    if (!table || !match) return STATUS_INVALID_PARAMETER;
    *match = NULL;
    s = SunxiProperty(dsd, "compatible", &list);
    if (!NT_SUCCESS(s)) return s;
    for (i = 0; ; ++i) {
        SUNXI_ARG item;
        PCSTR text;
        s = SunxiElement(list, i, &item);
        if (s == STATUS_NO_MORE_ENTRIES) return STATUS_NOT_SUPPORTED;
        if (!NT_SUCCESS(s)) return s;
        s = SunxiString(item, &text);
        if (!NT_SUCCESS(s)) return s;
        for (j = 0; j < count; ++j) {
            if (strcmp(text, table[j].Compatible) == 0) {
                *match = table + j;
                return STATUS_SUCCESS;
            }
        }
    }
}
