/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntstrsafe.h>
#define MEDIA_CLK_FIELDS 0x0700001fu
#define MEDIA_CLK_GATE   0x80000000u
#define MEDIA_MAX_OPPS   8u
typedef struct {
    ULONG Hz[MEDIA_MAX_OPPS], Config[MEDIA_MAX_OPPS];
    ULONG Boot, Count;
} MEDIA_OPPS;

static BOOLEAN MediaOppRead(PDEVICE_OBJECT pdo, PCSTR key, BOOLEAN ve, MEDIA_OPPS *out)
{
    SUNXI_DSD dsd;
    SUNXI_ARG rates, configs, arg, uv = NULL, targets = NULL;
    BOOLEAN npu = strcmp(key, "npu") == 0;
    ULONGLONG rail = 0, ceiling = 0;
    CHAR name[64];
    ULONGLONG boot;
    MEDIA_OPPS table = {0};
    if (!pdo || !NT_SUCCESS(SunxiEvaluateDsd(pdo, &dsd))) return FALSE;
    BOOLEAN valid = FALSE;
    if (ve && (!NT_SUCCESS(RtlStringCbPrintfA(name,sizeof(name),"sunxi,%s-vf-limit-hz",key)) ||
               !NT_SUCCESS(SunxiProperty(dsd,name,&arg)) || !NT_SUCCESS(SunxiInteger(arg,&ceiling)) ||
               !ceiling || ceiling > MAXULONG)) goto done;
    if (!NT_SUCCESS(RtlStringCbPrintfA(name,sizeof(name),"sunxi,%s-opp-hz",key)) ||
        !NT_SUCCESS(SunxiProperty(dsd,name,&rates)) ||
        !NT_SUCCESS(RtlStringCbPrintfA(name,sizeof(name),"sunxi,%s-opp-config",key)) ||
        !NT_SUCCESS(SunxiProperty(dsd,name,&configs)) ||
        !NT_SUCCESS(RtlStringCbPrintfA(name,sizeof(name),"sunxi,%s-opp-boot",key)) ||
        !NT_SUCCESS(SunxiProperty(dsd,name,&arg)) || !NT_SUCCESS(SunxiInteger(arg,&boot))) goto done;
    if (npu && (!NT_SUCCESS(SunxiProperty(dsd,"sunxi,npu-rail-uv",&arg)) ||
        !NT_SUCCESS(SunxiInteger(arg,&rail)) || !rail ||
        !NT_SUCCESS(SunxiProperty(dsd,"sunxi,npu-opp-uv",&uv)) ||
        !NT_SUCCESS(SunxiProperty(dsd,"sunxi,npu-opp-target-hz",&targets)))) goto done;
    for (ULONG i=0; i<=MEDIA_MAX_OPPS; ++i) {
        SUNXI_ARG rate, config;
        ULONGLONG hz, word;
        BOOLEAN r = NT_SUCCESS(SunxiElement(rates,i,&rate)), c = NT_SUCCESS(SunxiElement(configs,i,&config));
        if (r != c) goto done;
        if (!r) break;
        if (i == MEDIA_MAX_OPPS || !NT_SUCCESS(SunxiInteger(rate,&hz)) ||
            !NT_SUCCESS(SunxiInteger(config,&word)) || hz == 0 || hz > MAXULONG ||
            (ve && hz > ceiling) || (i && hz <= table.Hz[i-1]) || (word & ~(ULONGLONG)MEDIA_CLK_FIELDS) ||
            (npu ? ((word >> 24) < 1 || (word >> 24) > 3) :
                   ve ? (word >> 24) != 3 : (word >> 24) > 1)) goto done;
        if (npu) {
            ULONGLONG target, required;
            if (!NT_SUCCESS(SunxiElement(uv,i,&arg)) || !NT_SUCCESS(SunxiInteger(arg,&required)) ||
                !required || required > rail || !NT_SUCCESS(SunxiElement(targets,i,&arg)) ||
                !NT_SUCCESS(SunxiInteger(arg,&target)) || hz > target) goto done;
        }
        for (ULONG j=0; j<i; ++j) {
            if (word == table.Config[j]) goto done;
            if ((word >> 24) == (table.Config[j] >> 24) &&
                hz * ((word & 31u)+1u) != (ULONGLONG)table.Hz[j] * ((table.Config[j]&31u)+1u)) goto done;
        }
        table.Hz[i] = (ULONG)hz;
        table.Config[i] = (ULONG)word;
        ++table.Count;
    }
    if (boot >= table.Count) goto done;
    table.Boot = (ULONG)boot;
    *out = table;
    valid = TRUE;
done:
    ExFreePool(dsd);
    return valid;
}

static ULONG MediaOppHz(const MEDIA_OPPS *table, ULONG reg)
{
    if (reg & MEDIA_CLK_GATE)
        for (ULONG i=0; i<table->Count; ++i)
            if ((reg & MEDIA_CLK_FIELDS) == table->Config[i]) return table->Hz[i];
    return 0;
}
