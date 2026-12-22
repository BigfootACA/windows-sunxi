/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_MSGBOX_HW_H
#define SUNXI_MSGBOX_HW_H

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT32 uint32_t;
typedef BOOLEAN bool;
#ifndef true
#define true  TRUE
#define false FALSE
#endif
#else
#include <stdbool.h>
#include <stdint.h>
#endif

/* Allwinner A733 (sun60iw2) Msgbox (4 channels, 8x32-bit FIFO words/ch) */
#define SUNXI_MSGBOX_CHANNELS          4u
#define SUNXI_MSGBOX_FIFO_DEPTH        8u
#define SUNXI_MSGBOX_RD_IRQ_EN         0x20u
#define SUNXI_MSGBOX_RD_IRQ_STATUS     0x24u
#define SUNXI_MSGBOX_WR_IRQ_EN         0x30u
#define SUNXI_MSGBOX_WR_IRQ_STATUS     0x34u
#define SUNXI_MSGBOX_MSG_STATUS(ch)    (0x60u + ((ch) * 4u))
#define SUNXI_MSGBOX_MSG_FIFO(ch)      (0x70u + ((ch) * 4u))

typedef struct {
    void *Context;
    uint32_t (*Read32)(void *ctx, uint32_t offset);
    void (*Write32)(void *ctx, uint32_t offset, uint32_t value);
} SUNXI_MSGBOX_HW_IO;

bool SunxiMsgboxSendWord(const SUNXI_MSGBOX_HW_IO *io, uint32_t channel, uint32_t word);
bool SunxiMsgboxRecvWord(const SUNXI_MSGBOX_HW_IO *io, uint32_t channel, uint32_t *outWord);
uint32_t SunxiMsgboxAckRxIrq(const SUNXI_MSGBOX_HW_IO *io);

#endif
