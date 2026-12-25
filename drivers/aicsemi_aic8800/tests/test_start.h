/* SPDX-License-Identifier: GPL-2.0-only */
/* Between test_start.c and what test_start.sh cuts out of the vendor driver. */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* The names of the vendor's chip numbers, which are its own. */
typedef enum {
    IC_8801, IC_DC, IC_DW, IC_DLN, IC_D80, IC_D80N, IC_D80X2, IC_D89X2,
    IC_COUNT
} vendor_ic;

/* What the vendor's driver sends; aic8800_fdrv's rwnx_send_msg(). */
void sent(uint16_t id, uint16_t destination, uint16_t confirm,
          const void *payload, size_t length);
/* A file of the vendor's package, for free(); NULL if there is none. */
uint8_t *package_file(const char *name, uint32_t *size);

/* The parts of the vendor's start that depend on the chip, in its order. The
 * return value is 0 on success. */
int vendor_stack_start(vendor_ic ic);
int vendor_radio(vendor_ic ic, uint8_t chip_id, uint8_t sub_id);
int vendor_running(vendor_ic ic);

#ifdef AIC_VENDOR_SHIM
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8, u8_l, __u8;
typedef uint16_t u16, u16_l, __le16, __be16;
typedef uint32_t u32, u32_l, __le32;
typedef uint64_t u64, u64_l;
typedef int8_t s8, s8_l;
typedef int16_t s16, s16_l;
typedef int32_t s32, s32_l;
typedef int64_t s64, s64_l;
typedef bool bool_l;

#define BIT(n) (1u << (n))
#define __packed __attribute__((packed))
#define __aligned(n) __attribute__((aligned(n)))
#define __ALIGN4 __aligned(4)
#define ETH_ALEN 6
#define EXPORT_SYMBOL(name) extern int unused_symbol
#define KERNEL_VERSION(a, b, c) ((a) * 65536 + (b) * 256 + (c))
#define LINUX_VERSION_CODE KERNEL_VERSION(6, 6, 0)
#define printk(...) ((void)0)
#define AICWFDBG(...) ((void)0)
#define RWNX_DBG(...) ((void)0)
#define vfree free

struct device;

static inline int load_package_file(u32 **buffer, const char *name)
{
    uint32_t size = 0;

    *buffer = (u32 *)(void *)package_file(name, &size);
    return *buffer ? (int)size : -1;
}
#endif
