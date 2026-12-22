/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "msgbox_hw.h"

bool SunxiMsgboxSendWord(const SUNXI_MSGBOX_HW_IO *io, uint32_t channel, uint32_t word)
{
    if (!io || !io->Read32 || !io->Write32 || channel >= SUNXI_MSGBOX_CHANNELS) return false;
    uint32_t used = io->Read32(io->Context, SUNXI_MSGBOX_MSG_STATUS(channel)) & 0xFu;
    if (used >= SUNXI_MSGBOX_FIFO_DEPTH) return false;
    io->Write32(io->Context, SUNXI_MSGBOX_MSG_FIFO(channel), word);
    return true;
}

bool SunxiMsgboxRecvWord(const SUNXI_MSGBOX_HW_IO *io, uint32_t channel, uint32_t *outWord)
{
    if (!io || !io->Read32 || !outWord || channel >= SUNXI_MSGBOX_CHANNELS) return false;
    uint32_t avail = io->Read32(io->Context, SUNXI_MSGBOX_MSG_STATUS(channel)) & 0xFu;
    if (avail == 0u) return false;
    *outWord = io->Read32(io->Context, SUNXI_MSGBOX_MSG_FIFO(channel));
    return true;
}

uint32_t SunxiMsgboxAckRxIrq(const SUNXI_MSGBOX_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return 0u;
    uint32_t st = io->Read32(io->Context, SUNXI_MSGBOX_RD_IRQ_STATUS) & 0xFu;
    if (st != 0u) {
        io->Write32(io->Context, SUNXI_MSGBOX_RD_IRQ_STATUS, st);
    }
    return st;
}
