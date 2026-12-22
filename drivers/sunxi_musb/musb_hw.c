/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "musb_hw.h"

static uint8_t EncodeSpeedType(SUNXI_MUSB_SPEED speed)
{
    switch (speed) {
    case SunxiMusbSpeedHigh: return MUSB_TYPE_SPEED_HIGH;
    case SunxiMusbSpeedLow:  return MUSB_TYPE_SPEED_LOW;
    default:                 return MUSB_TYPE_SPEED_FULL;
    }
}

static uint8_t EncodeProtoType(uint8_t xferType)
{
    switch (xferType & 0x03u) {
    case 0u: return MUSB_TYPE_PROTO_CTRL;
    case 1u: return MUSB_TYPE_PROTO_ISO;
    case 2u: return MUSB_TYPE_PROTO_BULK;
    default: return MUSB_TYPE_PROTO_INTR;
    }
}

void SunxiMusbHwSenseRole(const SUNXI_MUSB_HW_IO *io, SUNXI_MUSB_ROLE_STATUS *out)
{
    if (!io || !out) return;
    uint32_t iscr = io->Read32(io->Context, SUNXI_U2_ISCR);
    uint8_t devctl = io->Read8(io->Context, MUSB_REG_DEVCTL);

    out->RawIscr = iscr;
    out->RawDevCtl = devctl;
    out->IdGrounded = ((iscr & ISCR_ID_STAT) == 0u);
    out->VbusValid = ((iscr & ISCR_VBUS_STAT) != 0u) || ((devctl & MUSB_DEVCTL_VBUS_MASK) == MUSB_DEVCTL_VBUS_VALID);
    out->HostModeActive = ((devctl & MUSB_DEVCTL_HM) != 0u);

    if (out->IdGrounded) {
        out->DetectedRole = SunxiMusbRoleHost;
    } else if (out->VbusValid) {
        out->DetectedRole = SunxiMusbRoleDevice;
    } else {
        out->DetectedRole = SunxiMusbRoleNone;
    }
}

void SunxiMusbHwSetRole(const SUNXI_MUSB_HW_IO *io, SUNXI_MUSB_ROLE role, bool highSpeed)
{
    if (!io) return;
    if (role == SunxiMusbRoleHost) {
        SunxiMusbHwEnterHostMode(io, highSpeed);
    } else if (role == SunxiMusbRoleDevice) {
        SunxiMusbHwEnterDeviceMode(io, highSpeed);
    } else {
        SunxiMusbHwQuiesce(io);
    }
}

void SunxiMusbHwQuiesce(const SUNXI_MUSB_HW_IO *io)
{
    if (!io) return;
    io->Write8(io->Context, MUSB_REG_INTRUSBE, 0u);
    io->Write16(io->Context, MUSB_REG_INTRTXE, 0u);
    io->Write16(io->Context, MUSB_REG_INTRRXE, 0u);
    io->Write8(io->Context, MUSB_REG_POWER, 0u);
    io->Write8(io->Context, MUSB_REG_DEVCTL, 0u);
    /* W1C pending interrupts */
    (void)io->Read8(io->Context, MUSB_REG_INTRUSB);
    io->Write8(io->Context, MUSB_REG_INTRUSB, 0xFFu);
    io->Write16(io->Context, MUSB_REG_INTRTX, 0xFFFFu);
    io->Write16(io->Context, MUSB_REG_INTRRX, 0xFFFFu);

    uint32_t iscr = io->Read32(io->Context, SUNXI_U2_ISCR);
    iscr &= ~(ISCR_FORCE_ID_MASK | ISCR_FORCE_VBUS_MASK | ISCR_CHANGE_DETECT);
    iscr |= ISCR_FORCE_ID_HIGH | ISCR_FORCE_VBUS_LOW;
    io->Write32(io->Context, SUNXI_U2_ISCR, iscr);
}

void SunxiMusbHwAckIrqs(const SUNXI_MUSB_HW_IO *io, uint8_t *intrUsb, uint16_t *intrTx, uint16_t *intrRx)
{
    if (!io) return;
    uint8_t u = io->Read8(io->Context, MUSB_REG_INTRUSB);
    uint16_t tx = io->Read16(io->Context, MUSB_REG_INTRTX);
    uint16_t rx = io->Read16(io->Context, MUSB_REG_INTRRX);

    if (u)  io->Write8(io->Context, MUSB_REG_INTRUSB, u);
    if (tx) io->Write16(io->Context, MUSB_REG_INTRTX, tx);
    if (rx) io->Write16(io->Context, MUSB_REG_INTRRX, rx);

    if (intrUsb) *intrUsb = u;
    if (intrTx)  *intrTx = tx;
    if (intrRx)  *intrRx = rx;
}

uint32_t SunxiMusbHwAckIscr(const SUNXI_MUSB_HW_IO *io)
{
    if (!io) return 0u;
    uint32_t v = io->Read32(io->Context, SUNXI_U2_ISCR);
    uint32_t chg = v & ISCR_CHANGE_DETECT;
    if (chg != 0u) {
        io->Write32(io->Context, SUNXI_U2_ISCR, v);
    }
    return chg;
}

void SunxiMusbFifoReset(SUNXI_MUSB_FIFO_ALLOC *alloc)
{
    if (!alloc) return;
    alloc->NextOffsetUnits8 = 8u; /* Reserve first 64 bytes for EP0 */
    alloc->MaxUnits8 = (uint16_t)(SUNXI_MUSB_FIFO_RAM_BYTES / 8u);
}

bool SunxiMusbFifoAlloc(
    SUNXI_MUSB_FIFO_ALLOC *alloc,
    uint16_t maxPacket,
    bool doubleBuf,
    uint8_t *outSzReg,
    uint16_t *outAddReg)
{
    if (!alloc || !outSzReg || !outAddReg || maxPacket == 0u) return false;
    uint8_t szCode = 0u;
    uint32_t slotBytes = 8u;
    while (slotBytes < (uint32_t)maxPacket && szCode < 9u) {
        slotBytes <<= 1;
        ++szCode;
    }
    if (slotBytes < (uint32_t)maxPacket) return false;

    uint16_t needUnits8 = (uint16_t)((slotBytes / 8u) * (doubleBuf ? 2u : 1u));
    /* Align offset to slot size in 8-byte units */
    uint16_t alignUnits8 = (uint16_t)(slotBytes / 8u);
    uint16_t start = (uint16_t)((alloc->NextOffsetUnits8 + alignUnits8 - 1u) & ~(alignUnits8 - 1u));
    if ((uint32_t)start + (uint32_t)needUnits8 > (uint32_t)alloc->MaxUnits8) {
        return false;
    }

    *outSzReg = (uint8_t)(szCode | (doubleBuf ? MUSB_FIFOSZ_DPB : 0u));
    *outAddReg = start;
    alloc->NextOffsetUnits8 = (uint16_t)(start + needUnits8);
    return true;
}

void SunxiMusbHwWriteFifo(const SUNXI_MUSB_HW_IO *io, uint8_t ep, const uint8_t *data, uint32_t len)
{
    if (!io || ep >= SUNXI_MUSB_MAX_EPS || (!data && len > 0u)) return;
    uint32_t fifoReg = MUSB_REG_FIFO(ep);
    uint32_t i = 0u;
    while (i + 4u <= len) {
        uint32_t w = (uint32_t)data[i] |
                     ((uint32_t)data[i + 1u] << 8) |
                     ((uint32_t)data[i + 2u] << 16) |
                     ((uint32_t)data[i + 3u] << 24);
        io->Write32(io->Context, fifoReg, w);
        i += 4u;
    }
    while (i < len) {
        io->Write8(io->Context, fifoReg, data[i]);
        ++i;
    }
}

void SunxiMusbHwReadFifo(const SUNXI_MUSB_HW_IO *io, uint8_t ep, uint8_t *data, uint32_t len)
{
    if (!io || ep >= SUNXI_MUSB_MAX_EPS || (!data && len > 0u)) return;
    uint32_t fifoReg = MUSB_REG_FIFO(ep);
    uint32_t i = 0u;
    while (i + 4u <= len) {
        uint32_t w = io->Read32(io->Context, fifoReg);
        data[i]      = (uint8_t)(w & 0xFFu);
        data[i + 1u] = (uint8_t)((w >> 8) & 0xFFu);
        data[i + 2u] = (uint8_t)((w >> 16) & 0xFFu);
        data[i + 3u] = (uint8_t)((w >> 24) & 0xFFu);
        i += 4u;
    }
    while (i < len) {
        data[i] = io->Read8(io->Context, fifoReg);
        ++i;
    }
}

/* ---------- Device (UFX Function) mode ---------- */

void SunxiMusbHwEnterDeviceMode(const SUNXI_MUSB_HW_IO *io, bool highSpeed)
{
    if (!io) return;

    /* Route USB0 PHY to MUSB */
    uint32_t route = io->Read32(io->Context, SUNXI_U2_OTG_ROUTE);
    io->Write32(io->Context, SUNXI_U2_OTG_ROUTE, route | OTG_ROUTE_MUSB);

    /* Force B-device (peripheral) ID=high, VBUS=valid, pullups enabled */
    uint32_t iscr = io->Read32(io->Context, SUNXI_U2_ISCR);
    iscr &= ~(ISCR_FORCE_ID_MASK | ISCR_FORCE_VBUS_MASK | ISCR_CHANGE_DETECT);
    iscr |= ISCR_FORCE_ID_HIGH | ISCR_FORCE_VBUS_HIGH | ISCR_DPDM_PULLUP_EN | ISCR_ID_PULLUP_EN;
    io->Write32(io->Context, SUNXI_U2_ISCR, iscr);

    io->Write8(io->Context, MUSB_REG_DEVCTL, 0u);
    io->Write8(io->Context, MUSB_REG_VEND0, 0u); /* PIO FIFO access */
    io->Write8(io->Context, MUSB_REG_FADDR, 0u);

    /* Clear pending interrupts */
    io->Write8(io->Context, MUSB_REG_INTRUSB, 0xFFu);
    io->Write16(io->Context, MUSB_REG_INTRTX, 0xFFFFu);
    io->Write16(io->Context, MUSB_REG_INTRRX, 0xFFFFu);

    /* Enable device USB interrupts + EP0 TX interrupt */
    io->Write8(io->Context, MUSB_REG_INTRUSBE,
               MUSB_INTR_RESET | MUSB_INTR_SUSPEND | MUSB_INTR_RESUME | MUSB_INTR_DISCONNECT);
    io->Write16(io->Context, MUSB_REG_INTRTXE, 0x0001u);
    io->Write16(io->Context, MUSB_REG_INTRRXE, 0x0000u);

    uint8_t pwr = MUSB_POWER_SOFTCONN | (highSpeed ? MUSB_POWER_HSENAB : 0u);
    io->Write8(io->Context, MUSB_REG_POWER, pwr);
}

void SunxiMusbHwDisconnectDevice(const SUNXI_MUSB_HW_IO *io)
{
    if (!io) return;
    uint8_t pwr = io->Read8(io->Context, MUSB_REG_POWER);
    io->Write8(io->Context, MUSB_REG_POWER, (uint8_t)(pwr & ~MUSB_POWER_SOFTCONN));
    io->Write8(io->Context, MUSB_REG_INTRUSBE, 0u);
    io->Write16(io->Context, MUSB_REG_INTRTXE, 0u);
    io->Write16(io->Context, MUSB_REG_INTRRXE, 0u);
}

SUNXI_MUSB_SPEED SunxiMusbHwDevGetSpeed(const SUNXI_MUSB_HW_IO *io)
{
    if (!io) return SunxiMusbSpeedUnknown;
    uint8_t pwr = io->Read8(io->Context, MUSB_REG_POWER);
    return (pwr & MUSB_POWER_HSMODE) ? SunxiMusbSpeedHigh : SunxiMusbSpeedFull;
}

void SunxiMusbHwDevReset(const SUNXI_MUSB_HW_IO *io, SUNXI_MUSB_FIFO_ALLOC *alloc)
{
    if (!io) return;
    io->Write8(io->Context, MUSB_REG_FADDR, 0u);
    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
    io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_CSR0_FLUSHFIFO);

    for (uint8_t ep = 1u; ep < SUNXI_MUSB_MAX_EPS; ++ep) {
        io->Write8(io->Context, MUSB_REG_INDEX, ep);
        io->Write16(io->Context, MUSB_REG_TXMAXP, 0u);
        io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_TXCSR_FLUSHFIFO | MUSB_TXCSR_CLRDATATOG);
        io->Write16(io->Context, MUSB_REG_RXMAXP, 0u);
        io->Write16(io->Context, MUSB_REG_RXCSR, MUSB_RXCSR_FLUSHFIFO | MUSB_RXCSR_CLRDATATOG);
    }
    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
    io->Write16(io->Context, MUSB_REG_INTRTXE, 0x0001u);
    io->Write16(io->Context, MUSB_REG_INTRRXE, 0x0000u);
    if (alloc) SunxiMusbFifoReset(alloc);
}

void SunxiMusbHwDevSetAddress(const SUNXI_MUSB_HW_IO *io, uint8_t addr)
{
    if (!io) return;
    io->Write8(io->Context, MUSB_REG_FADDR, (uint8_t)(addr & 0x7Fu));
}

bool SunxiMusbHwDevConfigureEp(
    const SUNXI_MUSB_HW_IO *io,
    SUNXI_MUSB_FIFO_ALLOC *alloc,
    uint8_t epNum,
    bool isIn,
    uint8_t xferType,
    uint16_t maxPacket)
{
    if (!io || !alloc || epNum == 0u || epNum >= SUNXI_MUSB_MAX_EPS || maxPacket == 0u) return false;

    uint8_t szReg = 0u;
    uint16_t addReg = 0u;
    bool dpb = (maxPacket <= 512u);
    if (!SunxiMusbFifoAlloc(alloc, maxPacket, dpb, &szReg, &addReg)) {
        if (!SunxiMusbFifoAlloc(alloc, maxPacket, false, &szReg, &addReg)) {
            return false;
        }
    }

    io->Write8(io->Context, MUSB_REG_INDEX, epNum);
    bool isIso = ((xferType & 0x03u) == 1u);
    if (isIn) {
        io->Write16(io->Context, MUSB_REG_TXMAXP, maxPacket);
        io->Write8(io->Context, MUSB_REG_TXFIFOSZ, szReg);
        io->Write16(io->Context, MUSB_REG_TXFIFOADD, addReg);
        uint16_t csr = MUSB_TXCSR_MODE | MUSB_TXCSR_CLRDATATOG | MUSB_TXCSR_FLUSHFIFO | (isIso ? MUSB_TXCSR_P_ISO : 0u);
        io->Write16(io->Context, MUSB_REG_TXCSR, csr);
        uint16_t txe = io->Read16(io->Context, MUSB_REG_INTRTXE);
        io->Write16(io->Context, MUSB_REG_INTRTXE, (uint16_t)(txe | (1u << epNum)));
    } else {
        io->Write16(io->Context, MUSB_REG_RXMAXP, maxPacket);
        io->Write8(io->Context, MUSB_REG_RXFIFOSZ, szReg);
        io->Write16(io->Context, MUSB_REG_RXFIFOADD, addReg);
        uint16_t csr = MUSB_RXCSR_CLRDATATOG | MUSB_RXCSR_FLUSHFIFO | (isIso ? MUSB_RXCSR_P_ISO : 0u);
        io->Write16(io->Context, MUSB_REG_RXCSR, csr);
        uint16_t rxe = io->Read16(io->Context, MUSB_REG_INTRRXE);
        io->Write16(io->Context, MUSB_REG_INTRRXE, (uint16_t)(rxe | (1u << epNum)));
    }
    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
    return true;
}

void SunxiMusbHwDevSetStall(const SUNXI_MUSB_HW_IO *io, uint8_t epNum, bool isIn, bool stall)
{
    if (!io || epNum >= SUNXI_MUSB_MAX_EPS) return;
    io->Write8(io->Context, MUSB_REG_INDEX, epNum);
    if (epNum == 0u) {
        if (stall) {
            io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_CSR0_P_SVDRXPKTRDY | MUSB_CSR0_P_SENDSTALL);
        } else {
            uint16_t csr = io->Read16(io->Context, MUSB_REG_TXCSR);
            io->Write16(io->Context, MUSB_REG_TXCSR, (uint16_t)(csr & ~(MUSB_CSR0_P_SENDSTALL | MUSB_CSR0_P_SENTSTALL)));
        }
    } else if (isIn) {
        uint16_t csr = io->Read16(io->Context, MUSB_REG_TXCSR);
        if (stall) {
            csr = (uint16_t)((csr | MUSB_TXCSR_P_WZC_BITS | MUSB_TXCSR_P_SENDSTALL) & ~MUSB_TXCSR_P_SENTSTALL);
        } else {
            csr = (uint16_t)((csr & ~(MUSB_TXCSR_P_SENDSTALL | MUSB_TXCSR_P_SENTSTALL)) | MUSB_TXCSR_CLRDATATOG);
        }
        io->Write16(io->Context, MUSB_REG_TXCSR, csr);
    } else {
        uint16_t csr = io->Read16(io->Context, MUSB_REG_RXCSR);
        if (stall) {
            csr = (uint16_t)((csr | MUSB_RXCSR_P_WZC_BITS | MUSB_RXCSR_P_SENDSTALL) & ~MUSB_RXCSR_P_SENTSTALL);
        } else {
            csr = (uint16_t)((csr & ~(MUSB_RXCSR_P_SENDSTALL | MUSB_RXCSR_P_SENTSTALL)) | MUSB_RXCSR_CLRDATATOG);
        }
        io->Write16(io->Context, MUSB_REG_RXCSR, csr);
    }
    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
}

bool SunxiMusbHwDevEp0ReadSetup(const SUNXI_MUSB_HW_IO *io, uint8_t setupOut[8])
{
    if (!io || !setupOut) return false;
    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
    uint16_t csr0 = io->Read16(io->Context, MUSB_REG_TXCSR);
    if (csr0 & MUSB_CSR0_P_SENTSTALL) {
        io->Write16(io->Context, MUSB_REG_TXCSR, (uint16_t)(csr0 & ~MUSB_CSR0_P_SENTSTALL));
    }
    if (csr0 & MUSB_CSR0_P_SETUPEND) {
        io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_CSR0_P_SVDSETUPEND);
    }
    if ((csr0 & MUSB_CSR0_RXPKTRDY) == 0u) return false;

    uint16_t cnt = io->Read16(io->Context, MUSB_REG_RXCOUNT) & 0x7Fu;
    if (cnt < 8u) return false;

    SunxiMusbHwReadFifo(io, 0u, setupOut, 8u);
    /* Acknowledge SETUP packet reception; DATAEND set later by status stage */
    io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_CSR0_P_SVDRXPKTRDY);
    return true;
}

void SunxiMusbHwDevEp0WriteIn(const SUNXI_MUSB_HW_IO *io, const uint8_t *data, uint16_t len, bool dataEnd)
{
    if (!io) return;
    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
    if (len > 0u && data) {
        SunxiMusbHwWriteFifo(io, 0u, data, len);
    }
    uint16_t csr = MUSB_CSR0_TXPKTRDY | (dataEnd ? MUSB_CSR0_P_DATAEND : 0u);
    io->Write16(io->Context, MUSB_REG_TXCSR, csr);
}

uint16_t SunxiMusbHwDevEp0ReadOut(const SUNXI_MUSB_HW_IO *io, uint8_t *data, uint16_t maxLen, bool dataEnd)
{
    if (!io) return 0u;
    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
    uint16_t csr0 = io->Read16(io->Context, MUSB_REG_TXCSR);
    if ((csr0 & MUSB_CSR0_RXPKTRDY) == 0u) return 0u;
    uint16_t cnt = io->Read16(io->Context, MUSB_REG_RXCOUNT) & 0x7Fu;
    uint16_t take = (cnt < maxLen) ? cnt : maxLen;
    if (take > 0u && data) {
        SunxiMusbHwReadFifo(io, 0u, data, take);
    }
    uint16_t ack = MUSB_CSR0_P_SVDRXPKTRDY | (dataEnd ? MUSB_CSR0_P_DATAEND : 0u);
    io->Write16(io->Context, MUSB_REG_TXCSR, ack);
    return take;
}

void SunxiMusbHwDevEp0StatusStage(const SUNXI_MUSB_HW_IO *io, bool inDirection)
{
    if (!io) return;
    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
    if (inDirection) {
        io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_CSR0_P_SVDRXPKTRDY | MUSB_CSR0_P_DATAEND);
    } else {
        io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_CSR0_TXPKTRDY | MUSB_CSR0_P_DATAEND);
    }
}

bool SunxiMusbHwDevEpWriteIn(const SUNXI_MUSB_HW_IO *io, uint8_t epNum, const uint8_t *data, uint16_t len)
{
    if (!io || epNum == 0u || epNum >= SUNXI_MUSB_MAX_EPS) return false;
    io->Write8(io->Context, MUSB_REG_INDEX, epNum);
    uint16_t csr = io->Read16(io->Context, MUSB_REG_TXCSR);
    if (csr & MUSB_TXCSR_TXPKTRDY) {
        io->Write8(io->Context, MUSB_REG_INDEX, 0u);
        return false;
    }
    if (len > 0u && data) {
        SunxiMusbHwWriteFifo(io, epNum, data, len);
    }
    csr = (uint16_t)((csr | MUSB_TXCSR_P_WZC_BITS | MUSB_TXCSR_TXPKTRDY) & ~MUSB_TXCSR_P_UNDERRUN);
    io->Write16(io->Context, MUSB_REG_TXCSR, csr);
    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
    return true;
}

uint16_t SunxiMusbHwDevEpReadOut(const SUNXI_MUSB_HW_IO *io, uint8_t epNum, uint8_t *data, uint16_t maxLen)
{
    if (!io || epNum == 0u || epNum >= SUNXI_MUSB_MAX_EPS) return 0u;
    io->Write8(io->Context, MUSB_REG_INDEX, epNum);
    uint16_t csr = io->Read16(io->Context, MUSB_REG_RXCSR);
    if ((csr & MUSB_RXCSR_RXPKTRDY) == 0u) {
        io->Write8(io->Context, MUSB_REG_INDEX, 0u);
        return 0u;
    }
    uint16_t cnt = io->Read16(io->Context, MUSB_REG_RXCOUNT) & 0x1FFFu;
    uint16_t take = (cnt < maxLen) ? cnt : maxLen;
    if (take > 0u && data) {
        SunxiMusbHwReadFifo(io, epNum, data, take);
    }
    csr = (uint16_t)((csr | MUSB_RXCSR_P_WZC_BITS) & ~MUSB_RXCSR_RXPKTRDY);
    io->Write16(io->Context, MUSB_REG_RXCSR, csr);
    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
    return take;
}

/* ---------- Host (UCX / OTG Host) mode ---------- */

void SunxiMusbHwEnterHostMode(const SUNXI_MUSB_HW_IO *io, bool highSpeed)
{
    if (!io) return;

    uint32_t route = io->Read32(io->Context, SUNXI_U2_OTG_ROUTE);
    io->Write32(io->Context, SUNXI_U2_OTG_ROUTE, route | OTG_ROUTE_MUSB);

    /* Force A-device (Host): ID=low, VBUS=valid */
    uint32_t iscr = io->Read32(io->Context, SUNXI_U2_ISCR);
    iscr &= ~(ISCR_FORCE_ID_MASK | ISCR_FORCE_VBUS_MASK | ISCR_CHANGE_DETECT);
    iscr |= ISCR_FORCE_ID_LOW | ISCR_FORCE_VBUS_HIGH | ISCR_DPDM_PULLUP_EN | ISCR_ID_PULLUP_EN;
    io->Write32(io->Context, SUNXI_U2_ISCR, iscr);

    io->Write8(io->Context, MUSB_REG_VEND0, 0u);
    io->Write8(io->Context, MUSB_REG_INTRUSB, 0xFFu);
    io->Write16(io->Context, MUSB_REG_INTRTX, 0xFFFFu);
    io->Write16(io->Context, MUSB_REG_INTRRX, 0xFFFFu);

    io->Write8(io->Context, MUSB_REG_POWER, highSpeed ? MUSB_POWER_HSENAB : 0u);
    io->Write8(io->Context, MUSB_REG_INTRUSBE,
               MUSB_INTR_CONNECT | MUSB_INTR_DISCONNECT | MUSB_INTR_RESET | MUSB_INTR_SESSREQ | MUSB_INTR_VBUSERROR);
    io->Write16(io->Context, MUSB_REG_INTRTXE, 0x001Fu);
    io->Write16(io->Context, MUSB_REG_INTRRXE, 0x001Eu);

    /* Start OTG Host session */
    io->Write8(io->Context, MUSB_REG_DEVCTL, MUSB_DEVCTL_SESSION);
}

void SunxiMusbHwHostPortReset(const SUNXI_MUSB_HW_IO *io, bool assertReset)
{
    if (!io) return;
    uint8_t pwr = io->Read8(io->Context, MUSB_REG_POWER);
    if (assertReset) {
        pwr |= MUSB_POWER_RESET;
    } else {
        pwr &= (uint8_t)((~MUSB_POWER_RESET) & 0xFFu);
    }
    io->Write8(io->Context, MUSB_REG_POWER, pwr);
}

SUNXI_MUSB_SPEED SunxiMusbHwHostGetSpeed(const SUNXI_MUSB_HW_IO *io)
{
    if (!io) return SunxiMusbSpeedUnknown;
    uint8_t pwr = io->Read8(io->Context, MUSB_REG_POWER);
    uint8_t devctl = io->Read8(io->Context, MUSB_REG_DEVCTL);
    if (pwr & MUSB_POWER_HSMODE) return SunxiMusbSpeedHigh;
    if (devctl & MUSB_DEVCTL_FSDEV) return SunxiMusbSpeedFull;
    if (devctl & MUSB_DEVCTL_LSDEV) return SunxiMusbSpeedLow;
    return SunxiMusbSpeedUnknown;
}

bool SunxiMusbHwHostIsConnected(const SUNXI_MUSB_HW_IO *io)
{
    if (!io) return false;
    uint8_t devctl = io->Read8(io->Context, MUSB_REG_DEVCTL);
    return ((devctl & MUSB_DEVCTL_HM) != 0u) &&
           (((devctl & (MUSB_DEVCTL_FSDEV | MUSB_DEVCTL_LSDEV)) != 0u));
}

void SunxiMusbHwHostConfigEp(
    const SUNXI_MUSB_HW_IO *io,
    SUNXI_MUSB_FIFO_ALLOC *alloc,
    uint8_t localEp,
    uint8_t devAddr,
    uint8_t remoteEp,
    bool isIn,
    uint8_t xferType,
    SUNXI_MUSB_SPEED speed,
    uint16_t maxPacket,
    uint8_t interval)
{
    if (!io || localEp == 0u || localEp >= SUNXI_MUSB_MAX_EPS) return;
    uint8_t szReg = 0u;
    uint16_t addReg = 0u;
    if (alloc && !SunxiMusbFifoAlloc(alloc, maxPacket, false, &szReg, &addReg)) {
        szReg = 6u; /* 512B fallback */
        addReg = (uint16_t)(8u + (uint16_t)localEp * 64u);
    }

    uint8_t typeReg = (uint8_t)(EncodeSpeedType(speed) | EncodeProtoType(xferType) | (remoteEp & 0x0Fu));
    io->Write8(io->Context, MUSB_REG_INDEX, localEp);
    if (isIn) {
        io->Write8(io->Context, MUSB_REG_RXFUNCADDR, (uint8_t)(devAddr & 0x7Fu));
        io->Write8(io->Context, MUSB_REG_RXHUBADDR, 0u);
        io->Write8(io->Context, MUSB_REG_RXHUBPORT, 0u);
        io->Write16(io->Context, MUSB_REG_RXMAXP, maxPacket);
        io->Write8(io->Context, MUSB_REG_RXTYPE, typeReg);
        io->Write8(io->Context, MUSB_REG_RXINTERVAL, interval);
        if (alloc) {
            io->Write8(io->Context, MUSB_REG_RXFIFOSZ, szReg);
            io->Write16(io->Context, MUSB_REG_RXFIFOADD, addReg);
        }
        io->Write16(io->Context, MUSB_REG_RXCSR, MUSB_RXCSR_FLUSHFIFO | MUSB_RXCSR_CLRDATATOG);
    } else {
        io->Write8(io->Context, MUSB_REG_FADDR, (uint8_t)(devAddr & 0x7Fu));
        io->Write8(io->Context, MUSB_REG_TXHUBADDR, 0u);
        io->Write8(io->Context, MUSB_REG_TXHUBPORT, 0u);
        io->Write16(io->Context, MUSB_REG_TXMAXP, maxPacket);
        io->Write8(io->Context, MUSB_REG_TXTYPE, typeReg);
        io->Write8(io->Context, MUSB_REG_TXINTERVAL, interval);
        if (alloc) {
            io->Write8(io->Context, MUSB_REG_TXFIFOSZ, szReg);
            io->Write16(io->Context, MUSB_REG_TXFIFOADD, addReg);
        }
        io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_TXCSR_FLUSHFIFO | MUSB_TXCSR_CLRDATATOG);
    }
    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
}

static SUNXI_MUSB_XFER_STATUS WaitEp0Host(const SUNXI_MUSB_HW_IO *io, uint16_t waitBit, bool waitClear, uint32_t budget)
{
    for (uint32_t i = 0u; i < budget; ++i) {
        uint16_t csr0 = io->Read16(io->Context, MUSB_REG_TXCSR);
        if (csr0 & MUSB_CSR0_H_RXSTALL) {
            io->Write16(io->Context, MUSB_REG_TXCSR, (uint16_t)(csr0 & ~MUSB_CSR0_H_RXSTALL));
            return SunxiMusbXferStall;
        }
        if (csr0 & MUSB_CSR0_H_ERROR) {
            io->Write16(io->Context, MUSB_REG_TXCSR, (uint16_t)(csr0 & ~MUSB_CSR0_H_ERROR));
            return SunxiMusbXferError;
        }
        if (csr0 & MUSB_CSR0_H_NAKTIMEOUT) {
            io->Write16(io->Context, MUSB_REG_TXCSR, (uint16_t)(csr0 & ~MUSB_CSR0_H_NAKTIMEOUT));
            return SunxiMusbXferNakTimeout;
        }
        bool ready = waitClear ? ((csr0 & waitBit) == 0u) : ((csr0 & waitBit) != 0u);
        if (ready) return SunxiMusbXferOk;
        if (io->DelayUs) io->DelayUs(io->Context, 10u);
    }
    return SunxiMusbXferTimeout;
}

SUNXI_MUSB_XFER_STATUS SunxiMusbHwHostEp0Transfer(
    const SUNXI_MUSB_HW_IO *io,
    uint8_t devAddr,
    SUNXI_MUSB_SPEED speed,
    uint16_t maxPacket,
    const uint8_t setup[8],
    uint8_t *data,
    uint32_t dataLen,
    bool dataIn,
    uint32_t *actualLen,
    uint32_t pollBudget)
{
    if (!io || !setup || maxPacket == 0u) return SunxiMusbXferInvalid;
    if (actualLen) *actualLen = 0u;
    if (pollBudget == 0u) pollBudget = 1000u;

    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
    io->Write8(io->Context, MUSB_REG_FADDR, (uint8_t)(devAddr & 0x7Fu));
    io->Write8(io->Context, MUSB_REG_TXTYPE, EncodeSpeedType(speed));
    io->Write8(io->Context, MUSB_REG_TXINTERVAL, 0u);

    /* 1. SETUP stage */
    SunxiMusbHwWriteFifo(io, 0u, setup, 8u);
    io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_CSR0_H_SETUPPKT | MUSB_CSR0_TXPKTRDY);
    SUNXI_MUSB_XFER_STATUS st = WaitEp0Host(io, MUSB_CSR0_TXPKTRDY, true, pollBudget);
    if (st != SunxiMusbXferOk) return st;

    /* 2. Optional DATA stage */
    uint32_t done = 0u;
    if (dataLen > 0u && data) {
        if (dataIn) {
            while (done < dataLen) {
                io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_CSR0_H_REQPKT);
                st = WaitEp0Host(io, MUSB_CSR0_RXPKTRDY, false, pollBudget);
                if (st != SunxiMusbXferOk) return st;

                uint16_t cnt = io->Read16(io->Context, MUSB_REG_RXCOUNT) & 0x7Fu;
                uint32_t take = (cnt < (dataLen - done)) ? cnt : (dataLen - done);
                SunxiMusbHwReadFifo(io, 0u, data + done, take);
                io->Write16(io->Context, MUSB_REG_TXCSR, 0u); /* Clear RXPKTRDY */
                done += take;
                if (cnt < maxPacket) break; /* Short packet ends DATA stage */
            }
        } else {
            while (done < dataLen) {
                uint32_t chunk = ((dataLen - done) > maxPacket) ? maxPacket : (dataLen - done);
                SunxiMusbHwWriteFifo(io, 0u, data + done, chunk);
                io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_CSR0_TXPKTRDY);
                st = WaitEp0Host(io, MUSB_CSR0_TXPKTRDY, true, pollBudget);
                if (st != SunxiMusbXferOk) return st;
                done += chunk;
            }
        }
    }
    if (actualLen) *actualLen = done;

    /* 3. STATUS stage (opposite direction to DATA, or IN if no DATA) */
    if (dataLen > 0u && dataIn) {
        io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_CSR0_H_STATUSPKT | MUSB_CSR0_TXPKTRDY);
        st = WaitEp0Host(io, MUSB_CSR0_TXPKTRDY, true, pollBudget);
    } else {
        io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_CSR0_H_STATUSPKT | MUSB_CSR0_H_REQPKT);
        st = WaitEp0Host(io, MUSB_CSR0_RXPKTRDY, false, pollBudget);
        if (st == SunxiMusbXferOk) {
            io->Write16(io->Context, MUSB_REG_TXCSR, 0u);
        }
    }
    return st;
}

SUNXI_MUSB_XFER_STATUS SunxiMusbHwHostBulkIntrTransfer(
    const SUNXI_MUSB_HW_IO *io,
    uint8_t localEp,
    uint16_t maxPacket,
    bool isIn,
    uint8_t *data,
    uint32_t dataLen,
    uint32_t *actualLen,
    uint32_t pollBudget)
{
    if (!io || localEp == 0u || localEp >= SUNXI_MUSB_MAX_EPS || maxPacket == 0u) return SunxiMusbXferInvalid;
    if (actualLen) *actualLen = 0u;
    if (pollBudget == 0u) pollBudget = 1000u;

    io->Write8(io->Context, MUSB_REG_INDEX, localEp);
    uint32_t done = 0u;
    SUNXI_MUSB_XFER_STATUS st = SunxiMusbXferOk;

    if (isIn) {
        while (done < dataLen) {
            io->Write16(io->Context, MUSB_REG_RXCSR, MUSB_RXCSR_H_REQPKT);
            bool gotPkt = false;
            for (uint32_t i = 0u; i < pollBudget; ++i) {
                uint16_t csr = io->Read16(io->Context, MUSB_REG_RXCSR);
                if (csr & MUSB_RXCSR_H_RXSTALL) {
                    io->Write16(io->Context, MUSB_REG_RXCSR, (uint16_t)(csr & ~MUSB_RXCSR_H_RXSTALL));
                    st = SunxiMusbXferStall;
                    break;
                }
                if (csr & MUSB_RXCSR_H_ERROR) {
                    io->Write16(io->Context, MUSB_REG_RXCSR, (uint16_t)(csr & ~MUSB_RXCSR_H_ERROR));
                    st = SunxiMusbXferError;
                    break;
                }
                if (csr & MUSB_RXCSR_RXPKTRDY) {
                    gotPkt = true;
                    break;
                }
                if (io->DelayUs) io->DelayUs(io->Context, 10u);
            }
            if (st != SunxiMusbXferOk) break;
            if (!gotPkt) { st = SunxiMusbXferTimeout; break; }

            uint16_t cnt = io->Read16(io->Context, MUSB_REG_RXCOUNT) & 0x1FFFu;
            uint32_t take = (cnt < (dataLen - done)) ? cnt : (dataLen - done);
            if (take > 0u && data) SunxiMusbHwReadFifo(io, localEp, data + done, take);
            io->Write16(io->Context, MUSB_REG_RXCSR, 0u);
            done += take;
            if (cnt < maxPacket) break;
        }
    } else {
        while (done < dataLen) {
            uint32_t chunk = ((dataLen - done) > maxPacket) ? maxPacket : (dataLen - done);
            if (chunk > 0u && data) SunxiMusbHwWriteFifo(io, localEp, data + done, chunk);
            io->Write16(io->Context, MUSB_REG_TXCSR, MUSB_TXCSR_TXPKTRDY);
            bool sent = false;
            for (uint32_t i = 0u; i < pollBudget; ++i) {
                uint16_t csr = io->Read16(io->Context, MUSB_REG_TXCSR);
                if (csr & MUSB_TXCSR_H_RXSTALL) {
                    io->Write16(io->Context, MUSB_REG_TXCSR, (uint16_t)(csr & ~MUSB_TXCSR_H_RXSTALL));
                    st = SunxiMusbXferStall;
                    break;
                }
                if (csr & MUSB_TXCSR_H_ERROR) {
                    io->Write16(io->Context, MUSB_REG_TXCSR, (uint16_t)(csr & ~MUSB_TXCSR_H_ERROR));
                    st = SunxiMusbXferError;
                    break;
                }
                if (csr & MUSB_TXCSR_H_NAKTIMEOUT) {
                    io->Write16(io->Context, MUSB_REG_TXCSR, (uint16_t)(csr & ~MUSB_TXCSR_H_NAKTIMEOUT));
                    st = SunxiMusbXferNakTimeout;
                    break;
                }
                if ((csr & MUSB_TXCSR_TXPKTRDY) == 0u) {
                    sent = true;
                    break;
                }
                if (io->DelayUs) io->DelayUs(io->Context, 10u);
            }
            if (st != SunxiMusbXferOk) break;
            if (!sent) { st = SunxiMusbXferTimeout; break; }
            done += chunk;
        }
    }

    io->Write8(io->Context, MUSB_REG_INDEX, 0u);
    if (actualLen) *actualLen = done;
    return st;
}
