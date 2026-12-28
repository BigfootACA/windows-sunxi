/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "musb_hw.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint8_t  Regs[0x500];
    uint16_t EpTxCsr[SUNXI_MUSB_MAX_EPS];
    uint16_t EpRxCsr[SUNXI_MUSB_MAX_EPS];
    uint16_t EpRxCount[SUNXI_MUSB_MAX_EPS];
    uint16_t EpTxMaxP[SUNXI_MUSB_MAX_EPS];
    uint16_t EpRxMaxP[SUNXI_MUSB_MAX_EPS];
    uint8_t  EpTxFifoSz[SUNXI_MUSB_MAX_EPS];
    uint16_t EpTxFifoAdd[SUNXI_MUSB_MAX_EPS];
    uint8_t  EpRxFifoSz[SUNXI_MUSB_MAX_EPS];
    uint16_t EpRxFifoAdd[SUNXI_MUSB_MAX_EPS];
    uint8_t  EpTxType[SUNXI_MUSB_MAX_EPS];
    uint8_t  EpRxType[SUNXI_MUSB_MAX_EPS];
    uint8_t  EpTxFuncAddr[SUNXI_MUSB_MAX_EPS];
    uint8_t  EpRxFuncAddr[SUNXI_MUSB_MAX_EPS];
    uint32_t EpTxFlushCount[SUNXI_MUSB_MAX_EPS];
    uint32_t EpRxFlushCount[SUNXI_MUSB_MAX_EPS];
    uint32_t EpTxDepth[SUNXI_MUSB_MAX_EPS]; /* Simulated queued packets for gated double-flush */
    uint32_t EpRxDepth[SUNXI_MUSB_MAX_EPS];
    uint32_t EpTxReqCount[SUNXI_MUSB_MAX_EPS];
    uint32_t EpRxReqCount[SUNXI_MUSB_MAX_EPS];
    uint8_t  TxFifo[SUNXI_MUSB_MAX_EPS][128];
    uint8_t  RxFifo[SUNXI_MUSB_MAX_EPS][128];
    uint32_t FifoRdPos[SUNXI_MUSB_MAX_EPS];
    uint32_t FifoWrPos[SUNXI_MUSB_MAX_EPS];
    uint32_t DelayCount;
    bool     AutoCompleteHost;
    bool     InjectStall;
    bool     InjectError;
    bool     InjectNakTimeout;
    bool     ForceTimeout;
    uint32_t DropHostAfterDelays;
} FAKE_MUSB;

static uint8_t FkRd8(void *ctx, uint32_t off)
{
    FAKE_MUSB *m = (FAKE_MUSB *)ctx;
    uint8_t idx = m->Regs[MUSB_REG_INDEX];
    if (off < 0x14u) {
        uint8_t ep = (uint8_t)(off / 4u);
        assert(m->FifoRdPos[ep] < sizeof(m->RxFifo[ep]));
        return m->RxFifo[ep][m->FifoRdPos[ep]++];
    }
    if (off == MUSB_REG_TXFIFOSZ)   return m->EpTxFifoSz[idx];
    if (off == MUSB_REG_RXFIFOSZ)   return m->EpRxFifoSz[idx];
    if (off == MUSB_REG_TXTYPE)     return m->EpTxType[idx];
    if (off == MUSB_REG_RXTYPE)     return m->EpRxType[idx];
    if (off == MUSB_REG_FADDR)      return m->EpTxFuncAddr[idx];
    if (off == MUSB_REG_RXFUNCADDR) return m->EpRxFuncAddr[idx];
    return m->Regs[off];
}

static uint16_t FkRd16(void *ctx, uint32_t off)
{
    FAKE_MUSB *m = (FAKE_MUSB *)ctx;
    uint8_t idx = m->Regs[MUSB_REG_INDEX];
    if (off == MUSB_REG_TXCSR)     return m->EpTxCsr[idx];
    if (off == MUSB_REG_RXCSR)     return m->EpRxCsr[idx];
    if (off == MUSB_REG_RXCOUNT)   return m->EpRxCount[idx];
    if (off == MUSB_REG_TXMAXP)    return m->EpTxMaxP[idx];
    if (off == MUSB_REG_RXMAXP)    return m->EpRxMaxP[idx];
    if (off == MUSB_REG_TXFIFOADD) return m->EpTxFifoAdd[idx];
    if (off == MUSB_REG_RXFIFOADD) return m->EpRxFifoAdd[idx];
    return (uint16_t)((uint16_t)m->Regs[off] | (uint16_t)((uint16_t)m->Regs[off + 1u] << 8));
}

static uint32_t FkRd32(void *ctx, uint32_t off)
{
    FAKE_MUSB *m = (FAKE_MUSB *)ctx;
    if (off < 0x14u) {
        uint8_t ep = (uint8_t)(off / 4u);
        uint32_t p = m->FifoRdPos[ep];
        assert(p + 4u <= sizeof(m->RxFifo[ep]));
        m->FifoRdPos[ep] += 4u;
        return (uint32_t)m->RxFifo[ep][p] |
               ((uint32_t)m->RxFifo[ep][p + 1u] << 8) |
               ((uint32_t)m->RxFifo[ep][p + 2u] << 16) |
               ((uint32_t)m->RxFifo[ep][p + 3u] << 24);
    }
    return (uint32_t)m->Regs[off] |
           ((uint32_t)m->Regs[off + 1u] << 8) |
           ((uint32_t)m->Regs[off + 2u] << 16) |
           ((uint32_t)m->Regs[off + 3u] << 24);
}

static void FkWr8(void *ctx, uint32_t off, uint8_t val)
{
    FAKE_MUSB *m = (FAKE_MUSB *)ctx;
    uint8_t idx = m->Regs[MUSB_REG_INDEX];
    if (off < 0x14u) {
        uint8_t ep = (uint8_t)(off / 4u);
        assert(m->FifoWrPos[ep] < sizeof(m->TxFifo[ep]));
        m->TxFifo[ep][m->FifoWrPos[ep]++] = val;
        return;
    }
    if (off == MUSB_REG_INTRUSB) {
        m->Regs[off] = (uint8_t)(m->Regs[off] & (uint8_t)~val);
        return;
    }
    if (off == MUSB_REG_TXFIFOSZ)   { m->EpTxFifoSz[idx] = val; return; }
    if (off == MUSB_REG_RXFIFOSZ)   { m->EpRxFifoSz[idx] = val; return; }
    if (off == MUSB_REG_TXTYPE)     { m->EpTxType[idx] = val; return; }
    if (off == MUSB_REG_RXTYPE)     { m->EpRxType[idx] = val; return; }
    if (off == MUSB_REG_FADDR)      { m->EpTxFuncAddr[idx] = val; m->Regs[off] = val; return; }
    if (off == MUSB_REG_RXFUNCADDR) { m->EpRxFuncAddr[idx] = val; return; }
    m->Regs[off] = val;
}

static void FkWr16(void *ctx, uint32_t off, uint16_t val)
{
    FAKE_MUSB *m = (FAKE_MUSB *)ctx;
    uint8_t idx = m->Regs[MUSB_REG_INDEX];
    if (off == MUSB_REG_INTRTX || off == MUSB_REG_INTRRX) {
        uint16_t cur = (uint16_t)((uint16_t)m->Regs[off] | (uint16_t)((uint16_t)m->Regs[off + 1u] << 8));
        cur = (uint16_t)(cur & ~val);
        m->Regs[off] = (uint8_t)(cur & 0xFFu);
        m->Regs[off + 1u] = (uint8_t)(cur >> 8);
        return;
    }
    if (off == MUSB_REG_TXMAXP)    { m->EpTxMaxP[idx] = val; return; }
    if (off == MUSB_REG_RXMAXP)    { m->EpRxMaxP[idx] = val; return; }
    if (off == MUSB_REG_TXFIFOADD) { m->EpTxFifoAdd[idx] = val; return; }
    if (off == MUSB_REG_RXFIFOADD) { m->EpRxFifoAdd[idx] = val; return; }
    if (off == MUSB_REG_TXCSR) {
        if (idx == 0u && (val & MUSB_CSR0_FLUSHFIFO)) {
            m->EpTxFlushCount[0]++;
            m->EpTxCsr[0] = (uint16_t)(val & ~(MUSB_CSR0_FLUSHFIFO | MUSB_CSR0_TXPKTRDY | MUSB_CSR0_RXPKTRDY));
            return;
        }
        if (idx > 0u && (val & MUSB_TXCSR_FLUSHFIFO)) {
            m->EpTxFlushCount[idx]++;
            if (m->EpTxDepth[idx] > 0u) m->EpTxDepth[idx]--;
            uint16_t next = (uint16_t)(val & ~(MUSB_TXCSR_FLUSHFIFO | MUSB_TXCSR_TXPKTRDY | MUSB_TXCSR_FIFONOTEMPTY));
            if (m->EpTxDepth[idx] > 0u) next |= MUSB_TXCSR_FIFONOTEMPTY;
            m->EpTxCsr[idx] = next;
            return;
        }
        if (idx > 0u && (val & MUSB_TXCSR_H_WR_DATATOGGLE)) {
            m->EpTxCsr[idx] = (uint16_t)((val & ~MUSB_TXCSR_H_WR_DATATOGGLE));
            return;
        }

        if (m->AutoCompleteHost && idx == 0u && (val & (MUSB_CSR0_H_REQPKT | MUSB_CSR0_TXPKTRDY))) {
            m->EpTxReqCount[0]++;
            if (m->ForceTimeout) {
                m->EpTxCsr[0] = val;
            } else if (m->InjectStall) {
                m->EpTxCsr[0] = (uint16_t)(val | MUSB_CSR0_H_RXSTALL);
            } else if (m->InjectError) {
                m->EpTxCsr[0] = (uint16_t)(val | MUSB_CSR0_H_ERROR);
            } else if (m->InjectNakTimeout) {
                m->EpTxCsr[0] = (uint16_t)(val | MUSB_CSR0_H_NAKTIMEOUT);
            } else if (val & MUSB_CSR0_H_REQPKT) {
                m->EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
            } else {
                m->EpTxCsr[0] = 0u; /* TXPKTRDY auto-cleared */
            }
        } else if (m->AutoCompleteHost && idx > 0u && (val & MUSB_TXCSR_TXPKTRDY)) {
            m->EpTxReqCount[idx]++;
            if (m->ForceTimeout) {
                m->EpTxCsr[idx] = val;
            } else if (m->InjectStall) {
                m->EpTxCsr[idx] = (uint16_t)(val | MUSB_TXCSR_H_RXSTALL);
            } else if (m->InjectError) {
                m->EpTxCsr[idx] = (uint16_t)(val | MUSB_TXCSR_H_ERROR);
            } else if (m->InjectNakTimeout) {
                m->EpTxCsr[idx] = (uint16_t)(val | MUSB_TXCSR_H_NAKTIMEOUT);
            } else {
                m->EpTxCsr[idx] = (uint16_t)(val & ~MUSB_TXCSR_TXPKTRDY);
            }
        } else {
            m->EpTxCsr[idx] = val;
        }
        return;
    }
    if (off == MUSB_REG_RXCSR) {
        if (idx > 0u && (val & MUSB_RXCSR_FLUSHFIFO)) {
            m->EpRxFlushCount[idx]++;
            if (m->EpRxDepth[idx] > 0u) m->EpRxDepth[idx]--;
            uint16_t next = (uint16_t)(val & ~(MUSB_RXCSR_FLUSHFIFO | MUSB_RXCSR_RXPKTRDY));
            if (m->EpRxDepth[idx] > 0u) next |= MUSB_RXCSR_RXPKTRDY;
            m->EpRxCsr[idx] = next;
            return;
        }
        if (idx > 0u && (val & MUSB_RXCSR_H_WR_DATATOGGLE)) {
            m->EpRxCsr[idx] = (uint16_t)(val & ~MUSB_RXCSR_H_WR_DATATOGGLE);
            return;
        }
        if (m->AutoCompleteHost && idx > 0u && (val & MUSB_RXCSR_H_REQPKT)) {
            m->EpRxReqCount[idx]++;
            if (m->ForceTimeout) {
                m->EpRxCsr[idx] = val;
            } else if (m->InjectStall) {
                m->EpRxCsr[idx] = (uint16_t)(val | MUSB_RXCSR_H_RXSTALL);
            } else if (m->InjectError) {
                m->EpRxCsr[idx] = (uint16_t)(val | MUSB_RXCSR_H_ERROR);
            } else if (m->InjectNakTimeout) {
                m->EpRxCsr[idx] = (uint16_t)(val | MUSB_RXCSR_DATAERROR);
            } else {
                m->EpRxCsr[idx] = MUSB_RXCSR_RXPKTRDY;
            }
        } else {
            m->EpRxCsr[idx] = val;
        }
        return;
    }
    m->Regs[off] = (uint8_t)(val & 0xFFu);
    m->Regs[off + 1u] = (uint8_t)(val >> 8);
}

static void FkWr32(void *ctx, uint32_t off, uint32_t val)
{
    FAKE_MUSB *m = (FAKE_MUSB *)ctx;
    if (off < 0x14u) {
        uint8_t ep = (uint8_t)(off / 4u);
        uint32_t p = m->FifoWrPos[ep];
        assert(p + 4u <= sizeof(m->TxFifo[ep]));
        m->TxFifo[ep][p]      = (uint8_t)(val & 0xFFu);
        m->TxFifo[ep][p + 1u] = (uint8_t)((val >> 8) & 0xFFu);
        m->TxFifo[ep][p + 2u] = (uint8_t)((val >> 16) & 0xFFu);
        m->TxFifo[ep][p + 3u] = (uint8_t)((val >> 24) & 0xFFu);
        m->FifoWrPos[ep] += 4u;
        return;
    }
    if (off == SUNXI_U2_ISCR) {
        /* Emulate W1C for ISCR_CHANGE_DETECT bits while writing other config bits */
        uint32_t cur = FkRd32(ctx, off);
        uint32_t chgRemaining = (cur & ISCR_CHANGE_DETECT) & ~(val & ISCR_CHANGE_DETECT);
        val = (val & ~ISCR_CHANGE_DETECT) | chgRemaining;
    }
    m->Regs[off]      = (uint8_t)(val & 0xFFu);
    m->Regs[off + 1u] = (uint8_t)((val >> 8) & 0xFFu);
    m->Regs[off + 2u] = (uint8_t)((val >> 16) & 0xFFu);
    m->Regs[off + 3u] = (uint8_t)((val >> 24) & 0xFFu);
}

static void FkDelay(void *ctx, uint32_t us)
{
    FAKE_MUSB *m = (FAKE_MUSB *)ctx;
    (void)us;
    m->DelayCount++;
    if (m->DropHostAfterDelays > 0u && m->DelayCount >= m->DropHostAfterDelays) {
        m->Regs[MUSB_REG_DEVCTL] = 0u; /* Simulate babble/disconnect dropping HM */
    }
}

static void SetRawReg32(FAKE_MUSB *m, uint32_t off, uint32_t val)
{
    m->Regs[off]      = (uint8_t)(val & 0xFFu);
    m->Regs[off + 1u] = (uint8_t)((val >> 8) & 0xFFu);
    m->Regs[off + 2u] = (uint8_t)((val >> 16) & 0xFFu);
    m->Regs[off + 3u] = (uint8_t)((val >> 24) & 0xFFu);
}

int main(void)
{
    FAKE_MUSB m;
    memset(&m, 0, sizeof(m));
    SUNXI_MUSB_HW_IO io = { &m, FkRd8, FkRd16, FkRd32, FkWr8, FkWr16, FkWr32, FkDelay };

    /* 1. Role sensing & ISCR/IRQ W1C */
    SetRawReg32(&m, SUNXI_U2_ISCR, ISCR_VBUS_STAT | ISCR_ID_CHANGE); /* ID=0 (grounded) -> Host */
    SUNXI_MUSB_ROLE_STATUS rs;
    SunxiMusbHwSenseRole(&io, &rs);
    assert(rs.DetectedRole == SunxiMusbRoleHost && rs.IdGrounded && rs.VbusValid);
    assert(SunxiMusbHwAckIscr(&io) == ISCR_ID_CHANGE);
    assert(SunxiMusbHwAckIscr(&io) == 0u);

    SetRawReg32(&m, SUNXI_U2_ISCR, ISCR_ID_STAT | ISCR_VBUS_STAT); /* ID=1 + VBUS -> Device */
    SunxiMusbHwSenseRole(&io, &rs);
    assert(rs.DetectedRole == SunxiMusbRoleDevice && !rs.IdGrounded && rs.VbusValid);

    SetRawReg32(&m, SUNXI_U2_ISCR, ISCR_ID_STAT); /* ID=1, no VBUS -> Detached */
    SunxiMusbHwSenseRole(&io, &rs);
    assert(rs.DetectedRole == SunxiMusbRoleNone);

    /* VBUS valid via DEVCTL fallback */
    m.Regs[MUSB_REG_DEVCTL] = MUSB_DEVCTL_VBUS_VALID;
    SunxiMusbHwSenseRole(&io, &rs);
    assert(rs.DetectedRole == SunxiMusbRoleDevice && rs.VbusValid);
    m.Regs[MUSB_REG_DEVCTL] = 0u;

    /* AckIrqs W1C check */
    m.Regs[MUSB_REG_INTRUSB] = MUSB_INTR_RESET | MUSB_INTR_CONNECT;
    m.Regs[MUSB_REG_INTRTX] = 0x05u;
    m.Regs[MUSB_REG_INTRRX] = 0x02u;
    uint8_t iu = 0u; uint16_t itx = 0u, irx = 0u;
    SunxiMusbHwAckIrqs(&io, &iu, &itx, &irx);
    assert(iu == (MUSB_INTR_RESET | MUSB_INTR_CONNECT) && itx == 0x0005u && irx == 0x0002u);
    SunxiMusbHwAckIrqs(&io, &iu, &itx, &irx);
    assert(iu == 0u && itx == 0u && irx == 0u);

    /* 2. Dynamic 8KB FIFO allocator + overflow protection + DPB->single fallback */
    SUNXI_MUSB_FIFO_ALLOC fa;
    SunxiMusbFifoReset(&fa);
    uint8_t sz = 0u; uint16_t add = 0u;
    assert(!SunxiMusbFifoAlloc(&fa, 0u, false, &sz, &add));
    assert(SunxiMusbFifoAlloc(&fa, 512u, true, &sz, &add));
    assert(sz == (6u | MUSB_FIFOSZ_DPB) && add == 64u);
    assert(SunxiMusbFifoAlloc(&fa, 512u, true, &sz, &add));
    assert(add == 192u);
    assert(!SunxiMusbFifoAlloc(&fa, 8192u, false, &sz, &add));
    /* High/corrupted NextOffsetUnits8 must not wrap 16-bit alignment */
    SUNXI_MUSB_FIFO_ALLOC badFa = { 0xFFE0u, 1024u };
    assert(!SunxiMusbFifoAlloc(&badFa, 512u, false, &sz, &add));
    badFa.NextOffsetUnits8 = 0xFFF0u;
    badFa.MaxUnits8 = 0xFFFFu;
    assert(!SunxiMusbFifoAlloc(&badFa, 512u, false, &sz, &add));

    /* DPB -> single-buffer fallback when only 512B (64 units) remains */
    SUNXI_MUSB_FIFO_ALLOC tightFa = { 960u, 1024u };
    assert(SunxiMusbHwDevConfigureEp(&io, &tightFa, 3u, true, 2u, 512u));
    assert(m.EpTxFifoSz[3] == 6u && m.EpTxFifoAdd[3] == 960u); /* No MUSB_FIFOSZ_DPB */
    assert(!SunxiMusbHwDevConfigureEp(&io, &tightFa, 4u, true, 2u, 512u)); /* Exhausted */

    /* 3. Device mode bringup + gated double-flush Reset + EP configuration */
    SunxiMusbHwSetRole(&io, SunxiMusbRoleDevice, true);
    assert((FkRd32(&m, SUNXI_U2_OTG_ROUTE) & OTG_ROUTE_MUSB) != 0u);
    assert((FkRd32(&m, SUNXI_U2_ISCR) & ISCR_FORCE_ID_MASK) == ISCR_FORCE_ID_HIGH);
    assert((FkRd8(&m, MUSB_REG_POWER) & (MUSB_POWER_SOFTCONN | MUSB_POWER_HSENAB)) ==
           (MUSB_POWER_SOFTCONN | MUSB_POWER_HSENAB));

    /* Gated FLUSHFIFO: empty EP gets 0 flushes, 2-deep DPB EP gets 2 flushes */
    memset(m.EpTxFlushCount, 0, sizeof(m.EpTxFlushCount));
    memset(m.EpRxFlushCount, 0, sizeof(m.EpRxFlushCount));
    memset(m.EpTxCsr, 0, sizeof(m.EpTxCsr));
    memset(m.EpRxCsr, 0, sizeof(m.EpRxCsr));
    m.EpTxCsr[1] = MUSB_TXCSR_TXPKTRDY | MUSB_TXCSR_FIFONOTEMPTY;
    m.EpTxDepth[1] = 2u;
    m.EpRxCsr[2] = MUSB_RXCSR_RXPKTRDY;
    m.EpRxDepth[2] = 2u;
    m.Regs[MUSB_REG_INTRTX] = 0x1Fu;
    m.Regs[MUSB_REG_INTRRX] = 0x1Eu;
    SunxiMusbHwDevReset(&io, &fa);
    assert(m.EpTxFlushCount[1] == 2u && m.EpTxFlushCount[3] == 0u);
    assert(m.EpRxFlushCount[2] == 2u && m.EpRxFlushCount[4] == 0u);
    assert(FkRd16(&m, MUSB_REG_INTRTX) == 0u && FkRd16(&m, MUSB_REG_INTRRX) == 0u);

    assert(SunxiMusbHwDevConfigureEp(&io, &fa, 1u, true, 2u, 512u));
    assert(SunxiMusbHwDevConfigureEp(&io, &fa, 2u, false, 2u, 512u));
    assert((FkRd16(&m, MUSB_REG_INTRTXE) & 0x0003u) == 0x0003u);
    assert((FkRd16(&m, MUSB_REG_INTRRXE) & 0x0004u) == 0x0004u);

    /* Device CancelInEp preserves ISO + SENDSTALL, double-flushes only when non-empty */
    m.EpTxFlushCount[1] = 0u;
    m.EpTxCsr[1] = MUSB_TXCSR_MODE | MUSB_TXCSR_P_ISO | MUSB_TXCSR_P_SENDSTALL |
                   MUSB_TXCSR_TXPKTRDY | MUSB_TXCSR_FIFONOTEMPTY;
    m.EpTxDepth[1] = 2u;
    SunxiMusbHwDevCancelInEp(&io, 1u);
    assert(m.EpTxFlushCount[1] == 2u);
    assert((m.EpTxCsr[1] & (MUSB_TXCSR_P_ISO | MUSB_TXCSR_P_SENDSTALL | MUSB_TXCSR_MODE)) ==
           (MUSB_TXCSR_P_ISO | MUSB_TXCSR_P_SENDSTALL | MUSB_TXCSR_MODE));
    /* Calling CancelInEp on empty FIFO does 0 flushes */
    m.EpTxFlushCount[1] = 0u;
    m.EpTxCsr[1] = MUSB_TXCSR_MODE | MUSB_TXCSR_P_ISO;
    m.EpTxDepth[1] = 0u;
    SunxiMusbHwDevCancelInEp(&io, 1u);
    assert(m.EpTxFlushCount[1] == 0u && (m.EpTxCsr[1] & MUSB_TXCSR_P_ISO) != 0u);

    /* DevSetStall full matrix (EP0 with/without RXPKTRDY, IN/OUT stall & unstall WZC) */
    m.EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
    SunxiMusbHwDevSetStall(&io, 0u, true, true);
    assert(m.EpTxCsr[0] == (MUSB_CSR0_P_SENDSTALL | MUSB_CSR0_P_SVDRXPKTRDY));
    m.EpTxCsr[0] = 0u;
    SunxiMusbHwDevSetStall(&io, 0u, true, true);
    assert(m.EpTxCsr[0] == MUSB_CSR0_P_SENDSTALL);
    m.EpTxCsr[0] = MUSB_CSR0_P_SENDSTALL | MUSB_CSR0_P_SENTSTALL;
    SunxiMusbHwDevSetStall(&io, 0u, true, false);
    assert((m.EpTxCsr[0] & (MUSB_CSR0_P_SENDSTALL | MUSB_CSR0_P_SENTSTALL)) == 0u);

    m.EpTxCsr[1] = MUSB_TXCSR_MODE;
    SunxiMusbHwDevSetStall(&io, 1u, true, true);
    assert((m.EpTxCsr[1] & MUSB_TXCSR_P_SENDSTALL) != 0u && (m.EpTxCsr[1] & MUSB_TXCSR_P_SENTSTALL) == 0u);
    m.EpTxCsr[1] = MUSB_TXCSR_P_SENDSTALL | MUSB_TXCSR_P_SENTSTALL;
    SunxiMusbHwDevSetStall(&io, 1u, true, false);
    assert((m.EpTxCsr[1] & (MUSB_TXCSR_P_SENDSTALL | MUSB_TXCSR_P_SENTSTALL)) == 0u);
    assert((m.EpTxCsr[1] & MUSB_TXCSR_CLRDATATOG) != 0u);
    assert((m.EpTxCsr[1] & MUSB_TXCSR_FIFONOTEMPTY) != 0u);

    m.EpRxCsr[2] = 0u;
    SunxiMusbHwDevSetStall(&io, 2u, false, true);
    assert((m.EpRxCsr[2] & MUSB_RXCSR_P_SENDSTALL) != 0u && (m.EpRxCsr[2] & MUSB_RXCSR_P_SENTSTALL) == 0u);
    m.EpRxCsr[2] = MUSB_RXCSR_P_SENDSTALL | MUSB_RXCSR_P_SENTSTALL;
    SunxiMusbHwDevSetStall(&io, 2u, false, false);
    assert((m.EpRxCsr[2] & (MUSB_RXCSR_P_SENDSTALL | MUSB_RXCSR_P_SENTSTALL)) == 0u);
    assert((m.EpRxCsr[2] & MUSB_RXCSR_CLRDATATOG) != 0u);
    assert((m.EpRxCsr[2] & MUSB_RXCSR_RXPKTRDY) != 0u);

    /* Test mode selector mapping */
    assert(SunxiMusbHwDevEncodeTestMode(0u) == 0u);
    assert(SunxiMusbHwDevEncodeTestMode(1u) == MUSB_TEST_J);
    assert(SunxiMusbHwDevEncodeTestMode(2u) == MUSB_TEST_K);
    assert(SunxiMusbHwDevEncodeTestMode(3u) == MUSB_TEST_SE0_NAK);
    assert(SunxiMusbHwDevEncodeTestMode(4u) == MUSB_TEST_PACKET);
    assert(SunxiMusbHwDevEncodeTestMode(99u) == 0u);

    /* EP0 ReadSetup: cnt 0..7 must return false AND leave RXPKTRDY & FIFO intact */
    uint8_t gotSetup[8] = { 0 };
    for (uint16_t shortCnt = 0u; shortCnt < 8u; ++shortCnt) {
        m.FifoRdPos[0] = 0u;
        m.EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
        m.EpRxCount[0] = shortCnt;
        assert(!SunxiMusbHwDevEp0ReadSetup(&io, gotSetup));
        assert(m.EpTxCsr[0] == MUSB_CSR0_RXPKTRDY);
        assert(m.FifoRdPos[0] == 0u);
    }

    /* EP0 OUT-data-before-TRANSFER_OUT scenario (CDC SET_LINE_CODING, 7-byte OUT data) */
    const uint8_t setLineCoding[8] = { 0x21, 0x20, 0x00, 0x00, 0x00, 0x00, 0x07, 0x00 };
    const uint8_t lineCodingData[7] = { 0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08 };
    memcpy(m.RxFifo[0], setLineCoding, 8u);
    m.FifoRdPos[0] = 0u;
    m.EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
    m.EpRxCount[0] = 8u;
    assert(SunxiMusbHwDevEp0ReadSetup(&io, gotSetup));
    assert(memcmp(gotSetup, setLineCoding, 8u) == 0);
    assert(m.EpTxCsr[0] == MUSB_CSR0_P_SVDRXPKTRDY); /* wLength > 0 acked immediately */
    SUNXI_MUSB_EP0_STAGE stage = SunxiMusbEp0NextStageFromSetup(gotSetup);
    assert(stage == SunxiMusbEp0DataOut);
    /* Host sends 7-byte OUT payload before UFX queues TRANSFER_OUT */
    memcpy(m.RxFifo[0], lineCodingData, 7u);
    m.FifoRdPos[0] = 0u;
    m.EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
    m.EpRxCount[0] = 7u;
    /* In DataOut stage, ReadSetup is NOT called; even if called, cnt=7 leaves RXPKTRDY untouched */
    assert(!SunxiMusbHwDevEp0ReadSetup(&io, gotSetup));
    assert(m.EpTxCsr[0] == MUSB_CSR0_RXPKTRDY);
    /* When TRANSFER_OUT arrives, ReadOutHoldLast drains all 7 bytes and holds RXPKTRDY */
    uint8_t outBuf[7] = { 0 };
    bool isLast = false;
    assert(SunxiMusbHwDevEp0ReadOutHoldLast(&io, outBuf, 7u, 7u, 64u, &isLast) == 7u);
    assert(isLast && memcmp(outBuf, lineCodingData, 7u) == 0);
    assert(m.EpTxCsr[0] == MUSB_CSR0_RXPKTRDY); /* Held for HANDSHAKE_IN */
    /* HANDSHAKE_IN writes SVDRXPKTRDY | DATAEND (no TXPKTRDY, avoiding SETUPEND) */
    SunxiMusbHwDevEp0StatusStage(&io, true);
    assert(m.EpTxCsr[0] == (MUSB_CSR0_P_SVDRXPKTRDY | MUSB_CSR0_P_DATAEND));

    /* Multi-packet EP0 OUT (64B + 12B): first packet acks SVDRXPKTRDY, final packet holds RXPKTRDY */
    uint8_t bigOut[76];
    memset(bigOut, 0, sizeof(bigOut));
    for (uint8_t i = 0u; i < 64u; ++i) m.RxFifo[0][i] = (uint8_t)(0x40u + i);
    m.FifoRdPos[0] = 0u;
    m.EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
    m.EpRxCount[0] = 64u;
    assert(SunxiMusbHwDevEp0ReadOutHoldLast(&io, bigOut, 64u, 76u, 64u, &isLast) == 64u);
    assert(!isLast && m.EpTxCsr[0] == MUSB_CSR0_P_SVDRXPKTRDY && bigOut[0] == 0x40u && bigOut[63] == 0x7Fu);
    for (uint8_t i = 0u; i < 12u; ++i) m.RxFifo[0][i] = (uint8_t)(0x80u + i);
    m.FifoRdPos[0] = 0u;
    m.EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
    m.EpRxCount[0] = 12u;
    assert(SunxiMusbHwDevEp0ReadOutHoldLast(&io, bigOut + 64u, 12u, 12u, 64u, &isLast) == 12u);
    assert(isLast && m.EpTxCsr[0] == MUSB_CSR0_RXPKTRDY && bigOut[64] == 0x80u && bigOut[75] == 0x8Bu);
    SunxiMusbHwDevEp0StatusStage(&io, true);
    assert(m.EpTxCsr[0] == (MUSB_CSR0_P_SVDRXPKTRDY | MUSB_CSR0_P_DATAEND));

    /* Zero-data SETUP (SET_ADDRESS, wLength == 0): holds RXPKTRDY for StatusStage SVDRXPKTRDY|DATAEND */
    const uint8_t setAddrPkt[8] = { 0x00, 0x05, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00 };
    memcpy(m.RxFifo[0], setAddrPkt, 8u);
    m.FifoRdPos[0] = 0u;
    m.EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
    m.EpRxCount[0] = 8u;
    assert(SunxiMusbHwDevEp0ReadSetup(&io, gotSetup));
    assert(SunxiMusbEp0NextStageFromSetup(gotSetup) == SunxiMusbEp0StatusIn);
    assert(m.EpTxCsr[0] == MUSB_CSR0_RXPKTRDY); /* Held until status stage */
    SunxiMusbHwDevEp0StatusStage(&io, true);
    assert(m.EpTxCsr[0] == (MUSB_CSR0_P_SVDRXPKTRDY | MUSB_CSR0_P_DATAEND));

    /* Valid 8-byte IN SETUP (GET_DESCRIPTOR) with 2 trailing garbage bytes drained */
    const uint8_t pkt[8] = { 0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x12, 0x00 };
    memcpy(m.RxFifo[0], pkt, 8u);
    m.RxFifo[0][8] = 0xAAu; m.RxFifo[0][9] = 0xBBu;
    m.FifoRdPos[0] = 0u;
    m.EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
    m.EpRxCount[0] = 10u;
    assert(SunxiMusbHwDevEp0ReadSetup(&io, gotSetup));
    assert(SunxiMusbEp0NextStageFromSetup(gotSetup) == SunxiMusbEp0DataIn);
    assert(memcmp(gotSetup, pkt, 8u) == 0 && m.FifoRdPos[0] == 10u);

    /* StatusOut (HANDSHAKE_OUT) with a pending next 8-byte SETUP must keep FIFO & RXPKTRDY intact */
    memcpy(m.RxFifo[0], setAddrPkt, 8u);
    m.FifoRdPos[0] = 0u;
    m.EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
    m.EpRxCount[0] = 8u;
    SunxiMusbHwDevEp0StatusStage(&io, false);
    assert(m.EpTxCsr[0] == MUSB_CSR0_RXPKTRDY && m.FifoRdPos[0] == 0u);
    memset(gotSetup, 0, sizeof(gotSetup));
    assert(SunxiMusbHwDevEp0ReadSetup(&io, gotSetup));
    assert(memcmp(gotSetup, setAddrPkt, 8u) == 0);

    /* Device OUT read drains excess FIFO bytes */
    m.FifoRdPos[2] = 0u;
    for (uint8_t i = 0u; i < 10u; ++i) m.RxFifo[2][i] = (uint8_t)(0x30u + i);
    m.EpRxCsr[2] = MUSB_RXCSR_RXPKTRDY;
    m.EpRxCount[2] = 10u;
    uint8_t smallBuf[4] = { 0 };
    assert(SunxiMusbHwDevEpReadOut(&io, 2u, smallBuf, sizeof(smallBuf)) == 4u);
    assert(smallBuf[0] == 0x30u && smallBuf[3] == 0x33u && m.FifoRdPos[2] == 10u);

    /* Device IN write rejects NULL with len > 0, accepts ZLP */
    m.EpTxCsr[1] = 0u;
    assert(!SunxiMusbHwDevEpWriteIn(&io, 1u, NULL, 4u));
    assert(SunxiMusbHwDevEpWriteIn(&io, 1u, NULL, 0u));
    assert((m.EpTxCsr[1] & MUSB_TXCSR_TXPKTRDY) != 0u);
    assert(!SunxiMusbHwDevEpWriteIn(&io, 1u, smallBuf, 4u)); /* Busy */

    /* 4. Host mode bringup + non-overlapping HostConfigEp + mps>512 exhaustion */
    SunxiMusbHwSetRole(&io, SunxiMusbRoleHost, true);
    assert((FkRd32(&m, SUNXI_U2_ISCR) & ISCR_FORCE_ID_MASK) == ISCR_FORCE_ID_LOW);
    assert((FkRd8(&m, MUSB_REG_DEVCTL) & MUSB_DEVCTL_SESSION) != 0u);

    /* Exhaust allocator: <=512 uses non-overlapping fallback; >512 returns false */
    SUNXI_MUSB_FIFO_ALLOC fullFa = { 1024u, 1024u };
    assert(SunxiMusbHwHostConfigEp(&io, &fullFa, 1u, 3u, 1u, false, 2u, SunxiMusbSpeedHigh, 512u, 0u));
    assert(SunxiMusbHwHostConfigEp(&io, &fullFa, 1u, 3u, 1u, true,  2u, SunxiMusbSpeedHigh, 512u, 0u));
    assert(m.EpTxFifoAdd[1] == 64u && m.EpRxFifoAdd[1] == 128u);
    assert((m.EpTxCsr[1] & MUSB_TXCSR_MODE) != 0u);
    assert(m.EpTxFuncAddr[1] == 3u && m.EpRxFuncAddr[1] == 3u);
    assert(!SunxiMusbHwHostConfigEp(&io, &fullFa, 2u, 3u, 2u, true, 3u, SunxiMusbSpeedHigh, 1024u, 1u));

    /* Host shared LocalEp data toggle save & restore (both IN and OUT) */
    m.EpRxCsr[1] = MUSB_RXCSR_H_DATATOGGLE; /* Dev A EP1 IN at DATA1 */
    bool devATogIn = SunxiMusbHwHostGetToggle(&io, 1u, true);
    assert(devATogIn);
    SunxiMusbHwHostSelectEp(&io, 1u, 7u, 1u, true, 2u, SunxiMusbSpeedHigh, 512u, 0u, false);
    SunxiMusbHwHostSetToggle(&io, 1u, true, false); /* Dev B EP1 IN restored to DATA0 */
    assert(!SunxiMusbHwHostGetToggle(&io, 1u, true) && m.EpRxFuncAddr[1] == 7u);
    /* Switch back to Dev A and restore DATA1 */
    SunxiMusbHwHostSelectEp(&io, 1u, 3u, 1u, true, 2u, SunxiMusbSpeedHigh, 512u, 0u, false);
    SunxiMusbHwHostSetToggle(&io, 1u, true, devATogIn);
    assert(SunxiMusbHwHostGetToggle(&io, 1u, true) && m.EpRxFuncAddr[1] == 3u);

    m.EpTxCsr[1] = MUSB_TXCSR_MODE | MUSB_TXCSR_H_DATATOGGLE; /* Dev A EP1 OUT at DATA1 */
    bool devATogOut = SunxiMusbHwHostGetToggle(&io, 1u, false);
    assert(devATogOut);
    SunxiMusbHwHostSetToggle(&io, 1u, false, false);
    assert(!SunxiMusbHwHostGetToggle(&io, 1u, false) && (m.EpTxCsr[1] & MUSB_TXCSR_MODE) != 0u);
    SunxiMusbHwHostSetToggle(&io, 1u, false, true);
    assert(SunxiMusbHwHostGetToggle(&io, 1u, false));

    SunxiMusbHwHostResetEp(&io, 1u, true);
    assert((m.EpRxCsr[1] & MUSB_RXCSR_CLRDATATOG) != 0u);

    SunxiMusbHwHostPortReset(&io, true);
    assert((FkRd8(&m, MUSB_REG_POWER) & MUSB_POWER_RESET) != 0u);
    SunxiMusbHwHostPortReset(&io, false);
    FkWr8(&m, MUSB_REG_POWER, MUSB_POWER_HSENAB | MUSB_POWER_HSMODE);
    FkWr8(&m, MUSB_REG_DEVCTL, MUSB_DEVCTL_SESSION | MUSB_DEVCTL_HM | MUSB_DEVCTL_FSDEV);
    assert(SunxiMusbHwHostIsConnected(&io));
    assert(SunxiMusbHwHostGetSpeed(&io) == SunxiMusbSpeedHigh);

    /* Host EP0 IN transfer + invalid NULL buffer guard + excess byte drain */
    m.AutoCompleteHost = true;
    uint8_t rxBuf[8] = { 0 };
    uint32_t actual = 0u;
    assert(SunxiMusbHwHostEp0Transfer(&io, 0u, SunxiMusbSpeedHigh, 64u, pkt, NULL, 4u, true, &actual, 100u) == SunxiMusbXferInvalid);

    m.FifoRdPos[0] = 0u;
    m.FifoWrPos[0] = 0u;
    m.EpRxCount[0] = 6u; /* 6 bytes received into 4-byte buffer -> 2 drained */
    const uint8_t descBytes[6] = { 0x12, 0x01, 0x00, 0x02, 0xFF, 0xEE };
    memcpy(m.RxFifo[0], descBytes, 6u);
    assert(SunxiMusbHwHostEp0Transfer(&io, 0u, SunxiMusbSpeedHigh, 64u, pkt, rxBuf, 4u, true, &actual, 100u) == SunxiMusbXferOk);
    assert(actual == 4u && memcmp(rxBuf, descBytes, 4u) == 0 && m.FifoRdPos[0] == 6u);

    /* Host Bulk/Intr ZLP (dataLen == 0) IN and OUT */
    m.EpRxReqCount[1] = 0u;
    m.EpTxReqCount[1] = 0u;
    m.EpRxCount[1] = 0u;
    assert(SunxiMusbHwHostBulkIntrTransfer(&io, 1u, 512u, true, NULL, 0u, &actual, 100u) == SunxiMusbXferOk);
    assert(m.EpRxReqCount[1] == 1u && actual == 0u);
    assert(SunxiMusbHwHostBulkIntrTransfer(&io, 1u, 512u, false, NULL, 0u, &actual, 100u) == SunxiMusbXferOk);
    assert(m.EpTxReqCount[1] == 1u && actual == 0u);
    assert(SunxiMusbHwHostBulkIntrTransfer(&io, 1u, 512u, false, NULL, 4u, &actual, 100u) == SunxiMusbXferInvalid);

    /* Host Bulk IN stall, NAK timeout (DATAERROR), and timeout clear H_REQPKT */
    m.InjectStall = true;
    assert(SunxiMusbHwHostBulkIntrTransfer(&io, 1u, 512u, true, rxBuf, 4u, &actual, 100u) == SunxiMusbXferStall);
    assert((m.EpRxCsr[1] & MUSB_RXCSR_H_REQPKT) == 0u);
    m.InjectStall = false;

    m.InjectNakTimeout = true;
    assert(SunxiMusbHwHostBulkIntrTransfer(&io, 1u, 512u, true, rxBuf, 4u, &actual, 100u) == SunxiMusbXferNakTimeout);
    assert((m.EpRxCsr[1] & (MUSB_RXCSR_DATAERROR | MUSB_RXCSR_H_REQPKT)) == 0u);
    m.InjectNakTimeout = false;

    m.ForceTimeout = true;
    assert(SunxiMusbHwHostBulkIntrTransfer(&io, 1u, 512u, true, rxBuf, 4u, &actual, 5u) == SunxiMusbXferTimeout);
    assert((m.EpRxCsr[1] & MUSB_RXCSR_H_REQPKT) == 0u);

    /* Host Bulk OUT timeout flushes TX FIFO (gated on TXPKTRDY) */
    m.EpTxFlushCount[1] = 0u;
    m.EpTxDepth[1] = 1u;
    assert(SunxiMusbHwHostBulkIntrTransfer(&io, 1u, 512u, false, rxBuf, 4u, &actual, 5u) == SunxiMusbXferTimeout);
    assert(m.EpTxFlushCount[1] == 1u);

    /* Mid-transfer disconnect/babble aborts early instead of spinning full pollBudget */
    m.DelayCount = 0u;
    m.DropHostAfterDelays = 3u;
    FkWr8(&m, MUSB_REG_DEVCTL, MUSB_DEVCTL_SESSION | MUSB_DEVCTL_HM | MUSB_DEVCTL_FSDEV);
    assert(SunxiMusbHwHostBulkIntrTransfer(&io, 1u, 512u, true, rxBuf, 4u, &actual, 500u) == SunxiMusbXferError);
    assert(m.DelayCount < 10u);

    m.DelayCount = 0u;
    m.DropHostAfterDelays = 3u;
    FkWr8(&m, MUSB_REG_DEVCTL, MUSB_DEVCTL_SESSION | MUSB_DEVCTL_HM | MUSB_DEVCTL_FSDEV);
    assert(SunxiMusbHwHostEp0Transfer(&io, 0u, SunxiMusbSpeedHigh, 64u, pkt, NULL, 0u, false, &actual, 500u) == SunxiMusbXferError);
    assert(m.DelayCount < 10u);
    m.ForceTimeout = false;
    m.DropHostAfterDelays = 0u;

    /* Babble recovery clears POWER_RESET, flushes non-empty EPs, and restarts SESSION */
    FkWr8(&m, MUSB_REG_POWER, MUSB_POWER_HSENAB | MUSB_POWER_RESET);
    FkWr8(&m, MUSB_REG_DEVCTL, 0u);
    memset(m.EpTxFlushCount, 0, sizeof(m.EpTxFlushCount));
    memset(m.EpRxFlushCount, 0, sizeof(m.EpRxFlushCount));
    memset(m.EpTxCsr, 0, sizeof(m.EpTxCsr));
    memset(m.EpRxCsr, 0, sizeof(m.EpRxCsr));
    m.EpTxCsr[0] = MUSB_CSR0_TXPKTRDY;
    m.EpTxCsr[1] = MUSB_TXCSR_TXPKTRDY | MUSB_TXCSR_FIFONOTEMPTY;
    m.EpTxDepth[1] = 2u;
    m.EpRxCsr[4] = MUSB_RXCSR_RXPKTRDY;
    m.EpRxDepth[4] = 2u;
    SunxiMusbHwHostRecoverBabble(&io);
    assert((FkRd8(&m, MUSB_REG_POWER) & MUSB_POWER_RESET) == 0u);
    assert((FkRd8(&m, MUSB_REG_DEVCTL) & MUSB_DEVCTL_SESSION) != 0u);
    assert(m.EpTxFlushCount[0] == 1u && m.EpTxFlushCount[1] == 2u && m.EpTxFlushCount[2] == 0u);
    assert(m.EpRxFlushCount[4] == 2u && m.EpRxFlushCount[3] == 0u);

    /* 5. Quiesce check */
    SunxiMusbHwQuiesce(&io);
    assert(FkRd8(&m, MUSB_REG_POWER) == 0u && FkRd8(&m, MUSB_REG_DEVCTL) == 0u);

    puts("test_musb_hw PASS");
    return 0;
}
