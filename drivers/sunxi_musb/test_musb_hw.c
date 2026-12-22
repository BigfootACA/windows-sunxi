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
    uint8_t  TxFifo[SUNXI_MUSB_MAX_EPS][64];
    uint8_t  RxFifo[SUNXI_MUSB_MAX_EPS][64];
    uint32_t FifoRdPos[SUNXI_MUSB_MAX_EPS];
    uint32_t FifoWrPos[SUNXI_MUSB_MAX_EPS];
    bool     AutoCompleteHost;
    bool     InjectStall;
} FAKE_MUSB;

static uint8_t FkRd8(void *ctx, uint32_t off)
{
    FAKE_MUSB *m = (FAKE_MUSB *)ctx;
    if (off < 0x14u) {
        uint8_t ep = (uint8_t)(off / 4u);
        return m->RxFifo[ep][m->FifoRdPos[ep]++];
    }
    return m->Regs[off];
}

static uint16_t FkRd16(void *ctx, uint32_t off)
{
    FAKE_MUSB *m = (FAKE_MUSB *)ctx;
    uint8_t idx = m->Regs[MUSB_REG_INDEX];
    if (off == MUSB_REG_TXCSR)   return m->EpTxCsr[idx];
    if (off == MUSB_REG_RXCSR)   return m->EpRxCsr[idx];
    if (off == MUSB_REG_RXCOUNT) return m->EpRxCount[idx];
    return (uint16_t)m->Regs[off] | ((uint16_t)m->Regs[off + 1u] << 8);
}

static uint32_t FkRd32(void *ctx, uint32_t off)
{
    FAKE_MUSB *m = (FAKE_MUSB *)ctx;
    if (off < 0x14u) {
        uint8_t ep = (uint8_t)(off / 4u);
        uint32_t p = m->FifoRdPos[ep];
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
    if (off < 0x14u) {
        uint8_t ep = (uint8_t)(off / 4u);
        m->TxFifo[ep][m->FifoWrPos[ep]++] = val;
        return;
    }
    m->Regs[off] = val;
}

static void FkWr16(void *ctx, uint32_t off, uint16_t val)
{
    FAKE_MUSB *m = (FAKE_MUSB *)ctx;
    uint8_t idx = m->Regs[MUSB_REG_INDEX];
    if (off == MUSB_REG_TXCSR) {
        if (m->AutoCompleteHost && idx == 0u) {
            if (m->InjectStall) {
                m->EpTxCsr[0] = MUSB_CSR0_H_RXSTALL;
            } else if (val & MUSB_CSR0_H_REQPKT) {
                m->EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
            } else {
                m->EpTxCsr[0] = 0u; /* TXPKTRDY auto-cleared */
            }
        } else if (m->AutoCompleteHost && idx > 0u && (val & MUSB_TXCSR_TXPKTRDY)) {
            m->EpTxCsr[idx] = m->InjectStall ? MUSB_TXCSR_H_RXSTALL : 0u;
        } else {
            m->EpTxCsr[idx] = val;
        }
        return;
    }
    if (off == MUSB_REG_RXCSR) {
        if (m->AutoCompleteHost && idx > 0u && (val & MUSB_RXCSR_H_REQPKT)) {
            m->EpRxCsr[idx] = m->InjectStall ? MUSB_RXCSR_H_RXSTALL : MUSB_RXCSR_RXPKTRDY;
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
        m->TxFifo[ep][p]      = (uint8_t)(val & 0xFFu);
        m->TxFifo[ep][p + 1u] = (uint8_t)((val >> 8) & 0xFFu);
        m->TxFifo[ep][p + 2u] = (uint8_t)((val >> 16) & 0xFFu);
        m->TxFifo[ep][p + 3u] = (uint8_t)((val >> 24) & 0xFFu);
        m->FifoWrPos[ep] += 4u;
        return;
    }
    m->Regs[off]      = (uint8_t)(val & 0xFFu);
    m->Regs[off + 1u] = (uint8_t)((val >> 8) & 0xFFu);
    m->Regs[off + 2u] = (uint8_t)((val >> 16) & 0xFFu);
    m->Regs[off + 3u] = (uint8_t)((val >> 24) & 0xFFu);
}

static void FkDelay(void *ctx, uint32_t us) { (void)ctx; (void)us; }

int main(void)
{
    FAKE_MUSB m;
    memset(&m, 0, sizeof(m));
    SUNXI_MUSB_HW_IO io = { &m, FkRd8, FkRd16, FkRd32, FkWr8, FkWr16, FkWr32, FkDelay };

    /* 1. Role sensing via ISCR */
    FkWr32(&m, SUNXI_U2_ISCR, ISCR_VBUS_STAT); /* ID=0 (grounded) -> Host */
    SUNXI_MUSB_ROLE_STATUS rs;
    SunxiMusbHwSenseRole(&io, &rs);
    assert(rs.DetectedRole == SunxiMusbRoleHost && rs.IdGrounded && rs.VbusValid);

    FkWr32(&m, SUNXI_U2_ISCR, ISCR_ID_STAT | ISCR_VBUS_STAT); /* ID=1 + VBUS -> Device */
    SunxiMusbHwSenseRole(&io, &rs);
    assert(rs.DetectedRole == SunxiMusbRoleDevice && !rs.IdGrounded && rs.VbusValid);

    FkWr32(&m, SUNXI_U2_ISCR, ISCR_ID_STAT); /* ID=1, no VBUS -> Detached */
    SunxiMusbHwSenseRole(&io, &rs);
    assert(rs.DetectedRole == SunxiMusbRoleNone);

    /* 2. Dynamic 8KB FIFO allocator */
    SUNXI_MUSB_FIFO_ALLOC fa;
    SunxiMusbFifoReset(&fa);
    uint8_t sz = 0u; uint16_t add = 0u;
    assert(SunxiMusbFifoAlloc(&fa, 512u, true, &sz, &add));
    assert(sz == (6u | MUSB_FIFOSZ_DPB) && add == 64u);
    assert(SunxiMusbFifoAlloc(&fa, 512u, true, &sz, &add));
    assert(add == 192u);
    /* Requesting huge FIFO beyond 8KB fails cleanly */
    assert(!SunxiMusbFifoAlloc(&fa, 8192u, false, &sz, &add));

    /* 3. Device mode bringup + EP configuration + SETUP/IN/OUT */
    SunxiMusbHwSetRole(&io, SunxiMusbRoleDevice, true);
    assert((FkRd32(&m, SUNXI_U2_OTG_ROUTE) & OTG_ROUTE_MUSB) != 0u);
    assert((FkRd32(&m, SUNXI_U2_ISCR) & ISCR_FORCE_ID_MASK) == ISCR_FORCE_ID_HIGH);
    assert((FkRd8(&m, MUSB_REG_POWER) & (MUSB_POWER_SOFTCONN | MUSB_POWER_HSENAB)) ==
           (MUSB_POWER_SOFTCONN | MUSB_POWER_HSENAB));

    SunxiMusbHwDevReset(&io, &fa);
    assert(SunxiMusbHwDevConfigureEp(&io, &fa, 1u, true, 2u, 512u));
    assert(SunxiMusbHwDevConfigureEp(&io, &fa, 2u, false, 2u, 512u));
    assert((FkRd16(&m, MUSB_REG_INTRTXE) & 0x0003u) == 0x0003u);
    assert((FkRd16(&m, MUSB_REG_INTRRXE) & 0x0004u) == 0x0004u);

    /* Simulate EP0 SETUP packet */
    const uint8_t pkt[8] = { 0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x12, 0x00 };
    memcpy(m.RxFifo[0], pkt, 8u);
    m.FifoRdPos[0] = 0u;
    m.EpTxCsr[0] = MUSB_CSR0_RXPKTRDY;
    m.EpRxCount[0] = 8u;
    uint8_t gotSetup[8] = { 0 };
    assert(SunxiMusbHwDevEp0ReadSetup(&io, gotSetup));
    assert(memcmp(gotSetup, pkt, 8u) == 0);

    /* 4. Host mode bringup + port reset + Host EP0 + Host Bulk */
    SunxiMusbHwSetRole(&io, SunxiMusbRoleHost, true);
    assert((FkRd32(&m, SUNXI_U2_ISCR) & ISCR_FORCE_ID_MASK) == ISCR_FORCE_ID_LOW);
    assert((FkRd8(&m, MUSB_REG_DEVCTL) & MUSB_DEVCTL_SESSION) != 0u);

    SunxiMusbHwHostPortReset(&io, true);
    assert((FkRd8(&m, MUSB_REG_POWER) & MUSB_POWER_RESET) != 0u);
    SunxiMusbHwHostPortReset(&io, false);
    FkWr8(&m, MUSB_REG_POWER, MUSB_POWER_HSENAB | MUSB_POWER_HSMODE);
    FkWr8(&m, MUSB_REG_DEVCTL, MUSB_DEVCTL_SESSION | MUSB_DEVCTL_HM | MUSB_DEVCTL_FSDEV);
    assert(SunxiMusbHwHostIsConnected(&io));
    assert(SunxiMusbHwHostGetSpeed(&io) == SunxiMusbSpeedHigh);

    m.AutoCompleteHost = true;
    m.FifoRdPos[0] = 0u;
    m.FifoWrPos[0] = 0u;
    m.EpRxCount[0] = 4u;
    const uint8_t descBytes[4] = { 0x12, 0x01, 0x00, 0x02 };
    memcpy(m.RxFifo[0], descBytes, 4u);
    uint8_t rxBuf[8] = { 0 };
    uint32_t actual = 0u;
    assert(SunxiMusbHwHostEp0Transfer(&io, 0u, SunxiMusbSpeedHigh, 64u, pkt, rxBuf, 4u, true, &actual, 100u) == SunxiMusbXferOk);
    assert(actual == 4u && memcmp(rxBuf, descBytes, 4u) == 0);

    /* Stall injection check */
    m.InjectStall = true;
    assert(SunxiMusbHwHostBulkIntrTransfer(&io, 1u, 512u, true, rxBuf, 4u, &actual, 100u) == SunxiMusbXferStall);

    /* 5. Quiesce check */
    SunxiMusbHwQuiesce(&io);
    assert(FkRd8(&m, MUSB_REG_POWER) == 0u && FkRd8(&m, MUSB_REG_DEVCTL) == 0u);

    puts("test_musb_hw PASS");
    return 0;
}
