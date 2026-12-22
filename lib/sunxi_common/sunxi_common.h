/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "sunxi_mmio.h"
#include "sunxi_res.h"
#include "sunxi_log.h"
#include <acpiioct.h>
// PASSIVE_LEVEL. Properties, strings and package elements borrow storage from Dsd.
// Release a successful evaluation with ExFreePool. All readers accept evaluated DSD only.
typedef PACPI_EVAL_OUTPUT_BUFFER SUNXI_DSD;
typedef const ACPI_METHOD_ARGUMENT *SUNXI_ARG;
typedef struct { PCSTR Compatible; const VOID *Data; } SUNXI_VARIANT;
NTSTATUS SunxiEvaluatePackage(PDEVICE_OBJECT pdo, const CHAR name[4], SUNXI_DSD *dsd);
NTSTATUS SunxiEvaluateDsd(PDEVICE_OBJECT pdo, SUNXI_DSD *dsd);
NTSTATUS SunxiProperty(SUNXI_DSD dsd, PCSTR name, SUNXI_ARG *value);
NTSTATUS SunxiElement(SUNXI_ARG package, ULONG index, SUNXI_ARG *value);
NTSTATUS SunxiInteger(SUNXI_ARG arg, ULONGLONG *value);
NTSTATUS SunxiString(SUNXI_ARG arg, PCSTR *value);
NTSTATUS SunxiReference(SUNXI_ARG arg, PCSTR *path);
NTSTATUS SunxiMatchCompatible(SUNXI_DSD dsd, const SUNXI_VARIANT *table, ULONG count, const SUNXI_VARIANT **match);
NTSTATUS SunxiCheckInterface(SUNXI_DSD dsd);
