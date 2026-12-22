/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_NPU_HW_H
#define SUNXI_NPU_HW_H

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
#ifndef __cplusplus
typedef BOOLEAN bool;
#ifndef true
#define true  TRUE
#define false FALSE
#endif
#endif
#else
#include <stdbool.h>
#include <stdint.h>
#endif

/* Vivante VIP9000 / GC NPU standard register map (A733: 0x03600000/0x1000, GSIV 97) */
#define SUNXI_NPU_MIN_MMIO_BYTES       0x1000u

#define VIP_REG_HI_CLOCK_CONTROL       0x0000u
#define VIP_REG_HI_IDLE                0x0004u
#define VIP_REG_AXI_STATUS             0x000Cu
#define VIP_REG_INTR_ACKNOWLEDGE       0x0010u
#define VIP_REG_INTR_ENBL              0x0014u
#define VIP_REG_CHIP_ID                0x0020u
#define VIP_REG_CHIP_REV               0x0024u
#define VIP_REG_CHIP_DATE              0x0028u
#define VIP_REG_CHIP_TIME              0x002Cu
#define VIP_REG_CHIP_CUSTOMER_ID       0x0030u
#define VIP_REG_PRODUCT_ID             0x0088u
#define VIP_REG_CHIP_ECO_ID            0x00A8u
#define VIP_REG_RESET_COUNTERS         0x003Cu
#define VIP_REG_PM_POWER               0x0100u
#define VIP_REG_PM_MODULE              0x0104u
#define VIP_REG_PM_PULSE               0x010Cu
#define VIP_REG_MC_BUS                 0x0414u
#define VIP_REG_MMU_FAULT_ADDRESS      0x0380u
#define VIP_REG_MMU_STATUS             0x0384u
#define VIP_REG_MMU_SEC_CTRL           0x0388u
#define VIP_REG_MMU_CONFIG             0x0184u
#define VIP_REG_MMU_AHB_CONTROL        0x03A8u
#define VIP_REG_FE_CMD_ADDR            0x0654u
/* A733 VIP2 uses the secure front-end trigger alongside the reset control. */
#define VIP_REG_RESET_CONTROL          0x03A8u
#define VIP_REG_FE_CMD_CTRL            0x03A4u
#define VIP_REG_FE_STATUS              0x0660u
#define VIP_REG_FE_DMA_ADDRESS         0x0664u

#define VIP_CLK_SOFT_RESET             (1u << 12)
#define VIP_CLK_IDLE_MASK              (3u << 16)
#define VIP_CLK_ISOLATE_GPU            (1u << 19)
#define VIP_CLK_FSCALE_VAL(v)          (((v) & 0x7Fu) << 2)
#define VIP_CLK_FSCALE_CMD_LOAD        (1u << 9)

#define VIP_INTR_AXI_BUS_ERROR         (1u << 31)
#define VIP_INTR_MMU_EXCEPTION         (1u << 30)
#define VIP_INTR_EVENT_MASK            0x3FFFFFFFu
#define VIP_INTR_ALL_MASK              0xFFFFFFFFu

#define VIP_FE_CTRL_ENABLE             (1u << 16)
#define VIP_FE_CTRL_PREFETCH(words64)  ((words64) & 0xFFFFu)

/* Vivante FE command stream opcodes (64-bit aligned DWORD pairs) */
#define VIP_FE_OP_LOAD_STATE(reg, cnt) (0x08000000u | (((cnt) & 0x3FFu) << 16) | (((reg) >> 2) & 0xFFFFu))
#define VIP_FE_OP_END                  0x10000000u
#define VIP_FE_OP_NOP                  0x18000000u
#define VIP_FE_OP_WAIT(delay)          (0x38000000u | ((delay) & 0xFFFFu))
#define VIP_FE_OP_LINK(prefetch)       (0x40000000u | ((prefetch) & 0xFFFFu))
#define VIP_STATE_EVENT                0x3804u /* AQEvent: bits [4:0]=eventId, bit 6=FROM_PE */

typedef struct {
    void *Context;
    uint32_t (*Read32)(void *ctx, uint32_t offset);
    void (*Write32)(void *ctx, uint32_t offset, uint32_t value);
    void (*DelayUs)(void *ctx, uint32_t us);
} SUNXI_NPU_HW_IO;

typedef struct {
    uint32_t ChipId;
    uint32_t ChipRev;
    uint32_t CustomerId;
    uint32_t ProductId;
    uint32_t EcoId;
    uint32_t ChipDate;
} SUNXI_NPU_CHIP_INFO;

typedef struct {
    uint32_t AxiStatus;
    uint32_t MmuStatus;
    uint32_t MmuExcepAddr;
    uint32_t FeDmaAddress;
    uint32_t FeStatus;
    uint32_t IrqStatus;
} SUNXI_NPU_FAULT_DIAG;

void SunxiNpuHwProbe(const SUNXI_NPU_HW_IO *io, SUNXI_NPU_CHIP_INFO *info);
bool SunxiNpuHwMatches(const SUNXI_NPU_CHIP_INFO *info, uint32_t cid);
bool SunxiNpuHwEventComplete(uint32_t eventId, uint32_t irq);
void SunxiNpuHwReadFaultDiag(const SUNXI_NPU_HW_IO *io, SUNXI_NPU_FAULT_DIAG *diag);
bool SunxiNpuHwSoftReset(const SUNXI_NPU_HW_IO *io);
void SunxiNpuHwQuiesce(const SUNXI_NPU_HW_IO *io);
bool SunxiNpuHwIsIdle(const SUNXI_NPU_HW_IO *io);

/* Builds a minimal FE command buffer that signals eventId (0..29) and halts cleanly.
   Returns byte length written (multiple of 8), or 0 on error. */
uint32_t SunxiNpuHwBuildPingCmdBuf(uint32_t *buf, uint32_t capacityDwords, uint32_t eventId);

/* Starts Front-End DMA execution of a 64-bit aligned command buffer. */
bool SunxiNpuHwSubmitCmdBuf(const SUNXI_NPU_HW_IO *io, uint64_t cmdPhys, uint32_t cmdBytes);

/* Read-to-clear interrupt status register. */
uint32_t SunxiNpuHwAckIrq(const SUNXI_NPU_HW_IO *io);

/* The VidMm segment excludes the private command page. */
bool SunxiNpuSegmentOffset(uint64_t base, uint64_t size, uint64_t address,
    uint64_t transferOffset, uint64_t length, uint64_t *offset);

#endif
