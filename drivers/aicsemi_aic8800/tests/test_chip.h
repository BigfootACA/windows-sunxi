/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * A simulated AIC8800 for the host tests: memory that the debug messages of
 * the boot ROM read and write, and a record of every change. Both our loader
 * and the vendor's run against it.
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

/* A radio table in the message after the start of the AIC8800DC. */
void sim_rf_table(uint8_t offset, uint8_t select, const uint8_t *bytes,
                  uint32_t size);

/* The vendor's loader. The return value is 0 on success. */
int vendor_boot(uint8_t chip);
int vendor_rom(uint16_t product);
int vendor_rf(int h_variant);
/* Entry number index of the id tables; 0 past the end. */
int vendor_boot_id(int index, uint16_t *vendor, uint16_t *product, int *boot);
int vendor_wifi_id(int index, uint16_t *vendor, uint16_t *product,
                   int single[2]); /* one frame per transfer: high, super */

#ifdef AIC_VENDOR_SHIM
/*
 * Just enough of a kernel for the code that test_chip.sh cuts out of the
 * vendor driver. Its messages go to the simulated chip. Nothing of the
 * driver itself is contained here.
 */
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
struct mm_set_rf_calib_cfm { int unused; };

#define printk(...) ((void)0)
#define AICWFDBG(...) ((void)0)
#define RWNX_DBG(...) ((void)0)
#define kzalloc(size, flags) calloc(1, size)
#define kfree free
#define vmalloc malloc
#define vfree free
#define mdelay(n) ((void)0)

static inline int load_file(u32 **buffer, const char *name)
{
    uint32_t size = 0;
    uint8_t *copy = sim_file(name, &size);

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
#define rwnx_send_dbg_start_app_req(d, a, t) ((void)(d), sim_start(a, t), 0)

struct usb_device_id { u16 idVendor, idProduct; };
struct usb_device { int speed; };
enum { USB_SPEED_HIGH = 3, USB_SPEED_SUPER = 5 };
#define USB_DEVICE(vendor, product) vendor, product
#define USB_DEVICE_AND_INTERFACE_INFO(vendor, product, c, s, p) vendor, product
#endif
