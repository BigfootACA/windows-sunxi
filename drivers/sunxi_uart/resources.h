/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
typedef struct { PULONG Base; ULONG Length, Clock, Depth; BOOLEAN Flow; } UART_RESOURCES;
NTSTATUS UartCheckSpcr(PHYSICAL_ADDRESS raw,PHYSICAL_ADDRESS translated,ULONG length);
NTSTATUS UartPrepareResources(WDFDEVICE,WDFCMRESLIST,WDFCMRESLIST,UART_RESOURCES *);
