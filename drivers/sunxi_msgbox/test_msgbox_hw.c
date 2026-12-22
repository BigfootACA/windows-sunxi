/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "msgbox_hw.h"

typedef struct {
    uint32_t Fifo[SUNXI_MSGBOX_CHANNELS][SUNXI_MSGBOX_FIFO_DEPTH];
    uint32_t Depth[SUNXI_MSGBOX_CHANNELS];
    uint32_t RdIrqStatus;
} FAKE_MSGBOX;

static uint32_t FakeRead32(void *ctx, uint32_t off)
{
    FAKE_MSGBOX *m = (FAKE_MSGBOX *)ctx;
    if (off == SUNXI_MSGBOX_RD_IRQ_STATUS) return m->RdIrqStatus;
    if (off >= 0x60u && off < 0x70u) return m->Depth[(off - 0x60u) / 4u];
    if (off >= 0x70u && off < 0x80u) {
        uint32_t ch = (off - 0x70u) / 4u;
        if (m->Depth[ch] == 0u) return 0u;
        uint32_t w = m->Fifo[ch][0];
        for (uint32_t i = 1u; i < m->Depth[ch]; ++i) m->Fifo[ch][i - 1u] = m->Fifo[ch][i];
        m->Depth[ch]--;
        return w;
    }
    return 0u;
}

static void FakeWrite32(void *ctx, uint32_t off, uint32_t val)
{
    FAKE_MSGBOX *m = (FAKE_MSGBOX *)ctx;
    if (off == SUNXI_MSGBOX_RD_IRQ_STATUS) { m->RdIrqStatus &= ~val; return; }
    if (off >= 0x70u && off < 0x80u) {
        uint32_t ch = (off - 0x70u) / 4u;
        if (m->Depth[ch] < SUNXI_MSGBOX_FIFO_DEPTH) {
            m->Fifo[ch][m->Depth[ch]++] = val;
            m->RdIrqStatus |= (1u << ch);
        }
    }
}

int main(void)
{
    FAKE_MSGBOX mb;
    memset(&mb, 0, sizeof(mb));
    SUNXI_MSGBOX_HW_IO io = { &mb, FakeRead32, FakeWrite32 };

    assert(SunxiMsgboxSendWord(&io, 2u, 0xCAFEBABEu));
    assert(SunxiMsgboxAckRxIrq(&io) == (1u << 2));
    uint32_t word = 0u;
    assert(SunxiMsgboxRecvWord(&io, 2u, &word) && word == 0xCAFEBABEu);
    assert(!SunxiMsgboxRecvWord(&io, 2u, &word));
    assert(!SunxiMsgboxSendWord(&io, 4u, 1u));

    printf("test_msgbox_hw: ALL PASS\n");
    return 0;
}
