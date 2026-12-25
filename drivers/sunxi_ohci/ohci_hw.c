/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ohci_hw.h"

#define OHCI_DEFAULT_FI 0x2EDFu

bool OhciHwCheckRevision(const OHCI_HW_IO *io, uint32_t *outRevision)
{
    if (!io || !io->Read32) return false;
    uint32_t rev = io->Read32(io->Context, OHCI_REG_REVISION);
    if (outRevision) *outRevision = rev;
    return ((rev & 0xFFu) == 0x10u);
}

uint32_t OhciComputeFmInterval(uint32_t frameInterval)
{
    if (frameInterval == 0u || frameInterval > 0x3FFFu) {
        frameInterval = OHCI_DEFAULT_FI;
    }
    const uint32_t fsmps = ((frameInterval - 210u) * 6u) / 7u;
    return (fsmps << 16) | (frameInterval & 0x3FFFu);
}

uint32_t OhciComputePeriodicStart(uint32_t frameInterval)
{
    if (frameInterval == 0u || frameInterval > 0x3FFFu) {
        frameInterval = OHCI_DEFAULT_FI;
    }
    return (frameInterval * 9u) / 10u;
}

bool OhciHwStart(const OHCI_HW_IO *io, uint32_t hccaPhys, uint32_t *outNumPorts)
{
    if (!io || !io->Read32 || !io->Write32 || (hccaPhys & 0xFFu) != 0u || hccaPhys == 0u) {
        return false;
    }
    if (!OhciHwCheckRevision(io, NULL)) {
        return false;
    }

    /* 1. Disable all interrupts and save frame interval */
    io->Write32(io->Context, OHCI_REG_INTRDISABLE, OHCI_INTR_MIE | 0x7FFFFFFFu);
    uint32_t oldFi = io->Read32(io->Context, OHCI_REG_FMINTERVAL) & 0x3FFFu;
    if (oldFi < 0x2000u || oldFi > 0x3FFFu) {
        oldFi = OHCI_DEFAULT_FI;
    }

    /* 2. Assert Host Controller Reset (must complete within 10 us per OpenHCI 1.0a) */
    io->Write32(io->Context, OHCI_REG_CMDSTATUS, OHCI_CMD_HCR);
    bool resetDone = false;
    for (uint32_t i = 0; i < 100u; ++i) {
        if ((io->Read32(io->Context, OHCI_REG_CMDSTATUS) & OHCI_CMD_HCR) == 0u) {
            resetDone = true;
            break;
        }
        if (io->DelayUs) io->DelayUs(io->Context, 10u);
    }
    if (!resetDone) {
        return false;
    }

    /* 3. Program HCCA, list heads, frame timing */
    io->Write32(io->Context, OHCI_REG_HCCA, hccaPhys);
    io->Write32(io->Context, OHCI_REG_CONTROLHEADED, 0u);
    io->Write32(io->Context, OHCI_REG_CONTROLCURRENTED, 0u);
    io->Write32(io->Context, OHCI_REG_BULKHEADED, 0u);
    io->Write32(io->Context, OHCI_REG_BULKCURRENTED, 0u);
    io->Write32(io->Context, OHCI_REG_FMINTERVAL, OhciComputeFmInterval(oldFi));
    io->Write32(io->Context, OHCI_REG_PERIODICSTART, OhciComputePeriodicStart(oldFi));
    io->Write32(io->Context, OHCI_REG_LSTHRESHOLD, 0x0628u);

    /* 4. Clear pending interrupts and enter USBOPERATIONAL with Control/Bulk/Periodic/Isochronous enabled */
    io->Write32(io->Context, OHCI_REG_INTRSTATUS, 0x7FFFFFFFu);
    const uint32_t ctrl =
        OHCI_CTRL_CBSR_1_4 |
        OHCI_CTRL_PLE | OHCI_CTRL_IE | OHCI_CTRL_CLE | OHCI_CTRL_BLE |
        OHCI_CTRL_HCFS_OPER;
    io->Write32(io->Context, OHCI_REG_CONTROL, ctrl);

    /* 5. Power on Root Hub ports (Global power) */
    uint32_t rha = io->Read32(io->Context, OHCI_REG_RHDESCRIPTORA);
    uint32_t ports = rha & OHCI_RHA_NDP_MASK;
    if (ports > OHCI_MAX_PORTS) ports = OHCI_MAX_PORTS;
    io->Write32(io->Context, OHCI_REG_RHSTATUS, OHCI_RHS_LPSC);
    for (uint32_t p = 0; p < ports; ++p) {
        io->Write32(io->Context, OHCI_REG_RHPORTSTATUS(p), OHCI_RH_PS_PPS);
    }

    /* 6. Enable WDH, RHSC, UE, and master interrupt */
    io->Write32(io->Context, OHCI_REG_INTRENABLE,
                OHCI_INTR_MIE | OHCI_INTR_WDH | OHCI_INTR_RHSC | OHCI_INTR_UE);

    if (outNumPorts) *outNumPorts = ports;
    return true;
}

void OhciHwStop(const OHCI_HW_IO *io)
{
    if (!io || !io->Write32) return;
    io->Write32(io->Context, OHCI_REG_INTRDISABLE, OHCI_INTR_MIE | 0x7FFFFFFFu);
    io->Write32(io->Context, OHCI_REG_CONTROL, OHCI_CTRL_HCFS_RESET);
    io->Write32(io->Context, OHCI_REG_HCCA, 0u);
    io->Write32(io->Context, OHCI_REG_INTRSTATUS, 0x7FFFFFFFu);
}

uint32_t OhciMakeEdControl(uint8_t devAddr, uint8_t epNum, uint16_t maxPacket, bool lowSpeed, bool skip)
{
    uint32_t c = OHCI_ED_FA(devAddr) | OHCI_ED_EN(epNum) | OHCI_ED_DIR_FROM_TD | OHCI_ED_MPS(maxPacket);
    if (lowSpeed) c |= OHCI_ED_LOWSPEED;
    if (skip) c |= OHCI_ED_SKIP;
    return c;
}

void OhciInitTd(
    OHCI_TD *td,
    uint32_t dirPid,
    uint32_t toggle,
    bool shortOk,
    bool irqImmediate,
    uint32_t bufPhys,
    uint32_t length,
    uint32_t nextTdPhys)
{
    if (!td) return;
    uint32_t ctrl = dirPid | toggle | OHCI_TD_CC_NOT_ACCESSED;
    if (shortOk) ctrl |= OHCI_TD_R;
    ctrl |= irqImmediate ? OHCI_TD_DI_IMMEDIATE : OHCI_TD_DI_NONE;
    td->Control = ctrl;
    td->CurrentBufferPointer = (length > 0u) ? bufPhys : 0u;
    td->NextTD = nextTdPhys;
    td->BufferEnd = (length > 0u) ? (bufPhys + length - 1u) : 0u;
}

uint32_t OhciTdTransferredBytes(const OHCI_TD *td, uint32_t origBufPhys, uint32_t origLen)
{
    if (!td || origLen == 0u) return 0u;
    if (td->CurrentBufferPointer == 0u) return origLen;
    if (td->CurrentBufferPointer < origBufPhys) return 0u;
    uint32_t done = td->CurrentBufferPointer - origBufPhys;
    return (done > origLen) ? origLen : done;
}

void OhciInitPeriodicTree(OHCI_HCCA *hcca, OHCI_ED intTree[OHCI_INT_TREE_NODES], uint32_t treePhys)
{
    if (!hcca || !intTree || (treePhys & 0xFu) != 0u) return;

    /* 6-level binary periodic tree:
     *   [0..31]  32ms -> [32..47] 16ms -> [48..55] 8ms -> [56..59] 4ms -> [60..61] 2ms -> [62] 1ms
     */
    for (uint32_t i = 0u; i < OHCI_INT_TREE_NODES; ++i) {
        intTree[i].Control = OHCI_ED_SKIP;
        intTree[i].TailP = 0u;
        intTree[i].HeadP = 0u;
        intTree[i].NextED = 0u;
    }
    for (uint32_t i = 0u; i < 32u; ++i) {
        intTree[i].NextED = treePhys + (32u + (i & 15u)) * (uint32_t)sizeof(OHCI_ED);
        hcca->InterruptTable[i] = treePhys + i * (uint32_t)sizeof(OHCI_ED);
    }
    for (uint32_t i = 0u; i < 16u; ++i) {
        intTree[32u + i].NextED = treePhys + (48u + (i & 7u)) * (uint32_t)sizeof(OHCI_ED);
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        intTree[48u + i].NextED = treePhys + (56u + (i & 3u)) * (uint32_t)sizeof(OHCI_ED);
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
        intTree[56u + i].NextED = treePhys + (60u + (i & 1u)) * (uint32_t)sizeof(OHCI_ED);
    }
    intTree[60u].NextED = treePhys + 62u * (uint32_t)sizeof(OHCI_ED);
    intTree[61u].NextED = treePhys + 62u * (uint32_t)sizeof(OHCI_ED);
    intTree[62u].NextED = 0u;
}

uint32_t OhciSelectPeriodicNode(uint8_t intervalMs, uint32_t phaseHint)
{
    if (intervalMs >= 32u) return (phaseHint & 31u);
    if (intervalMs >= 16u) return 32u + (phaseHint & 15u);
    if (intervalMs >= 8u)  return 48u + (phaseHint & 7u);
    if (intervalMs >= 4u)  return 56u + (phaseHint & 3u);
    if (intervalMs >= 2u)  return 60u + (phaseHint & 1u);
    return 62u;
}
