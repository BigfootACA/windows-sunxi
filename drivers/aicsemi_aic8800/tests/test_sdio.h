/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * A simulated AIC8800 on SDIO for the host tests: memory that the debug
 * messages of the boot ROM read and write, and a record of every change. Our
 * loader and the vendor's run against it.
 */
#pragma once
#include <stdint.h>

enum { SIM_WRITE = 1, SIM_MASK, SIM_BLOCK, SIM_START };

uint32_t sim_read(uint32_t address);
void sim_write(uint32_t address, uint32_t value);
void sim_mask(uint32_t address, uint32_t mask, uint32_t value);
void sim_block(uint32_t address, const uint8_t *bytes, uint32_t size);
void sim_start(uint32_t address, uint32_t type);
/* A copy for free(); NULL if there is no such file. */
uint8_t *sim_file(const char *name, uint32_t *size);

/* The vendor's loader; 0: success. */
int vendor_load(uint16_t vendor, uint16_t product);

#ifdef AIC_VENDOR_SHIM
/* Just enough of a kernel for the code that test_sdio.sh cuts out of the
 * vendor driver. Nothing of the driver itself is contained here. */
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8, u8_l;
typedef uint16_t u16, u16_l;
typedef uint32_t u32, u32_l;
typedef int8_t s8, s8_l;

struct device;
struct dbg_mem_read_cfm { u32 memaddr, memdata; };
struct dbg_start_app_cfm { u32 bootstatus; };
struct aic_sdio_dev { int chipid; u32 fw_version_uint; struct device *dev; };

#define printk(...) ((void)0)
#define pr_err(...) ((void)0)
#define sdio_err(...) ((void)0)
#define AICWFDBG(...) ((void)0)
#define EXPORT_SYMBOL(name) extern int sim_no_module
#define RWNX_DBG(...) ((void)0)
#define kzalloc(size, flags) calloc(1, size)
#define kmalloc(size, flags) malloc(size)
#define kfree free
#define vmalloc malloc
#define vfree free
#define mdelay(n) ((void)0)

static inline int rwnx_load_firmware(u32 **buffer, const char *name,
                                     struct device *device)
{
    uint32_t size = 0;
    uint8_t *copy = sim_file(name, &size);

    (void)device;
    *buffer = (u32 *)(void *)copy;
    return copy ? (int)size : -1;
}

#define rwnx_send_dbg_mem_read_req(d, a, c) \
    ((void)(d), (c)->memaddr = (a), (c)->memdata = sim_read(a), 0)
#define rwnx_send_dbg_mem_write_req(d, a, v) ((void)(d), sim_write(a, v), 0)
#define rwnx_send_dbg_mem_mask_write_req(d, a, m, v) \
    ((void)(d), sim_mask(a, m, v), 0)
#define rwnx_send_dbg_mem_block_write_req(d, a, n, b) \
    ((void)(d), sim_block(a, (const uint8_t *)(b), n), 0)
#define rwnx_send_dbg_start_app_req(d, a, t, c) \
    ((void)(d), (void)(c), sim_start(a, t), 0)
#endif
