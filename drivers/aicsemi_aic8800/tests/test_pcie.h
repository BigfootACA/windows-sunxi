/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * A simulated AIC8800 on PCIe for the host tests: windows, DMA engine, shared
 * memory and a record of every word that the loader writes. Our loader and the
 * vendor's run against it.
 */
#pragma once
#include <stdint.h>

uint32_t sim_read(uint32_t address);
void sim_write(uint32_t address, uint32_t value);
/* A copy for free(); NULL if there is no such file. */
uint8_t *sim_file(const char *name, uint32_t *size);

/* The vendor's loaders; 0: success. */
int vendor_load_d80(uint16_t subsystem_vendor);
int vendor_load_d80x2(void);

#ifdef AIC_VENDOR_SHIM
/* Just enough of a kernel for the code that test_pcie.sh cuts out of the
 * vendor drivers. Nothing of the drivers themselves is contained here. */
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8, u8_l;
typedef uint16_t u16, u16_l;
typedef uint32_t u32, u32_l;
typedef int8_t s8, s8_l;
typedef int64_t ktime_t;

struct device;
struct pci_dev { uint16_t subsystem_vendor; };
struct aic_pci_dev {
    struct pci_dev *pci_dev;
    uint16_t chip_id;
    int bar_count;
    u8 *emb_sctl, *emb_mbox;
    u8 *pci_bar0_vaddr, *pci_bar1_vaddr, *pci_bar2_vaddr;
    u32 fw_version_uint;
};
struct rwnx_hw {
    struct aic_pci_dev *pcidev;
    struct device *dev;
};

#define printk(...) ((void)0)
#define AICWFDBG(...) ((void)0)
#define kzalloc(size, flags) calloc(1, size)
#define kmalloc(size, flags) malloc(size)
#define kfree free
#define vmalloc malloc
#define vfree free
#define mdelay(n) ((void)0)
#define writel(value, at) sim_write((uint32_t)(uintptr_t)(at), value)

enum { AIC_TRAN_DRV2EMB, AIC_TRAN_EMB2DRV };
static inline int aicwf_pcie_tran(struct aic_pci_dev *dev, void *at,
                                  void *buffer, u32 size, u8 direction, u8 rem)
{
    const uint32_t address = (uint32_t)(uintptr_t)at;

    for (u32 i = 0; i < size; i += 4) {
        const u32 left = size - i < 4 ? size - i : 4;
        uint32_t word = 0;

        if (direction == AIC_TRAN_DRV2EMB) {
            memcpy(&word, (u8 *)buffer + i, left);
            sim_write(address + i, word);
        } else {
            word = sim_read(address + i);
            memcpy((u8 *)buffer + i, &word, left);
        }
    }
    return 0;
}
static inline ktime_t ktime_get_boottime(void)
{
    static ktime_t now;

    return now += 1000000;
}
static inline int rwnx_request_firmware_common(struct rwnx_hw *hw,
                                               u32 **buffer, const char *name)
{
    uint32_t size = 0;

    *buffer = (u32 *)sim_file(name, &size);
    return (int)size;
}
static inline void rwnx_release_firmware_common(u32 **buffer)
{
    free(*buffer);
    *buffer = NULL;
}
#endif
