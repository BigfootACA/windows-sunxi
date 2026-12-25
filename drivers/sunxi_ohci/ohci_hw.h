/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef INT32  int32_t;
#ifndef __cplusplus
typedef BOOLEAN bool;
#ifndef true
#define true TRUE
#endif
#ifndef false
#define false FALSE
#endif
#endif
#else
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* OpenHCI 1.0a Register Offsets (within 0x400-byte window) */
#define OHCI_REG_REVISION         0x00u
#define OHCI_REG_CONTROL          0x04u
#define OHCI_REG_CMDSTATUS        0x08u
#define OHCI_REG_INTRSTATUS       0x0Cu
#define OHCI_REG_INTRENABLE       0x10u
#define OHCI_REG_INTRDISABLE      0x14u
#define OHCI_REG_HCCA             0x18u
#define OHCI_REG_PERIODCURRENTED  0x1Cu
#define OHCI_REG_CONTROLHEADED    0x20u
#define OHCI_REG_CONTROLCURRENTED 0x24u
#define OHCI_REG_BULKHEADED       0x28u
#define OHCI_REG_BULKCURRENTED    0x2Cu
#define OHCI_REG_DONEHEAD         0x30u
#define OHCI_REG_FMINTERVAL       0x34u
#define OHCI_REG_FMREMAINING      0x38u
#define OHCI_REG_FMNUMBER         0x3Cu
#define OHCI_REG_PERIODICSTART    0x40u
#define OHCI_REG_LSTHRESHOLD      0x44u
#define OHCI_REG_RHDESCRIPTORA    0x48u
#define OHCI_REG_RHDESCRIPTORB    0x4Cu
#define OHCI_REG_RHSTATUS         0x50u
#define OHCI_REG_RHPORTSTATUS(p)  (0x54u + 4u * (p))
#define OHCI_MIN_MMIO_BYTES       0x100u
#define OHCI_MAX_PORTS            15u
#define OHCI_INT_TREE_NODES       63u

/* HcControl bits */
#define OHCI_CTRL_CBSR_1_4        0x00000003u
#define OHCI_CTRL_PLE             (1u << 2)
#define OHCI_CTRL_IE              (1u << 3)
#define OHCI_CTRL_CLE             (1u << 4)
#define OHCI_CTRL_BLE             (1u << 5)
#define OHCI_CTRL_HCFS_MASK       (3u << 6)
#define OHCI_CTRL_HCFS_RESET      (0u << 6)
#define OHCI_CTRL_HCFS_RESUME     (1u << 6)
#define OHCI_CTRL_HCFS_OPER       (2u << 6)
#define OHCI_CTRL_HCFS_SUSPEND    (3u << 6)
#define OHCI_CTRL_IR              (1u << 8)
#define OHCI_CTRL_RWC             (1u << 9)
#define OHCI_CTRL_RWE             (1u << 10)

/* HcCommandStatus bits */
#define OHCI_CMD_HCR              (1u << 0)
#define OHCI_CMD_CLF              (1u << 1)
#define OHCI_CMD_BLF              (1u << 2)
#define OHCI_CMD_OCR              (1u << 3)

/* HcInterruptStatus / Enable / Disable bits */
#define OHCI_INTR_SO              (1u << 0)
#define OHCI_INTR_WDH             (1u << 1)
#define OHCI_INTR_SF              (1u << 2)
#define OHCI_INTR_RD              (1u << 3)
#define OHCI_INTR_UE              (1u << 4)
#define OHCI_INTR_FNO             (1u << 5)
#define OHCI_INTR_RHSC            (1u << 6)
#define OHCI_INTR_OC              (1u << 30)
#define OHCI_INTR_MIE             (1u << 31)

/* HcRhDescriptorA / HcRhStatus / HcRhPortStatus bits */
#define OHCI_RHA_NDP_MASK         0xFFu
#define OHCI_RHS_LPSC             (1u << 16)
#define OHCI_RHS_LPS              (1u << 0)

#define OHCI_RH_PS_CCS            (1u << 0)
#define OHCI_RH_PS_PES            (1u << 1)
#define OHCI_RH_PS_PSS            (1u << 2)
#define OHCI_RH_PS_POCI           (1u << 3)
#define OHCI_RH_PS_PRS            (1u << 4)
#define OHCI_RH_PS_PPS            (1u << 8)
#define OHCI_RH_PS_LSDA           (1u << 9)
#define OHCI_RH_PS_CSC            (1u << 16)
#define OHCI_RH_PS_PESC           (1u << 17)
#define OHCI_RH_PS_PSSC           (1u << 18)
#define OHCI_RH_PS_OCIC           (1u << 19)
#define OHCI_RH_PS_PRSC           (1u << 20)

/* OpenHCI 1.0a Hardware Endpoint Descriptor (16-byte aligned) */
typedef struct {
    uint32_t Control;
    uint32_t TailP;
    uint32_t HeadP;   /* bit 0 = Halted, bit 1 = ToggleCarry */
    uint32_t NextED;
} OHCI_ED;

/* ED Control bits */
#define OHCI_ED_FA(addr)          ((uint32_t)(addr) & 0x7Fu)
#define OHCI_ED_EN(ep)            (((uint32_t)(ep) & 0xFu) << 7)
#define OHCI_ED_DIR_FROM_TD       (0u << 11)
#define OHCI_ED_DIR_OUT           (1u << 11)
#define OHCI_ED_DIR_IN            (2u << 11)
#define OHCI_ED_LOWSPEED          (1u << 13)
#define OHCI_ED_SKIP              (1u << 14)
#define OHCI_ED_ISO               (1u << 15)
#define OHCI_ED_MPS(mps)          (((uint32_t)(mps) & 0x7FFu) << 16)
#define OHCI_ED_HEAD_HALTED       (1u << 0)
#define OHCI_ED_HEAD_CARRY        (1u << 1)
#define OHCI_ED_HEAD_ADDR_MASK    0xFFFFFFF0u

/* OpenHCI 1.0a Hardware General Transfer Descriptor (16-byte aligned) */
typedef struct {
    uint32_t Control;
    uint32_t CurrentBufferPointer;
    uint32_t NextTD;
    uint32_t BufferEnd;
} OHCI_TD;

/* TD Control bits */
#define OHCI_TD_R                 (1u << 18) /* Buffer Rounding */
#define OHCI_TD_DP_SETUP          (0u << 19)
#define OHCI_TD_DP_OUT            (1u << 19)
#define OHCI_TD_DP_IN             (2u << 19)
#define OHCI_TD_DI_IMMEDIATE      (0u << 21)
#define OHCI_TD_DI_NONE           (7u << 21)
#define OHCI_TD_T_FROM_ED         (0u << 24)
#define OHCI_TD_T_DATA0           (2u << 24)
#define OHCI_TD_T_DATA1           (3u << 24)
#define OHCI_TD_CC_SHIFT          28u
#define OHCI_TD_CC_MASK           (0xFu << 28)
#define OHCI_TD_CC_NOT_ACCESSED   (0xFu << 28)

/* OpenHCI 1.0a Condition Codes (Table 4-7) */
#define OHCI_TD_CC_NOERROR             0x0u
#define OHCI_TD_CC_CRC                 0x1u
#define OHCI_TD_CC_BITSTUFFING         0x2u
#define OHCI_TD_CC_DATATOGGLEMISMATCH  0x3u
#define OHCI_TD_CC_STALL               0x4u
#define OHCI_TD_CC_DEVICENOTRESPONDING 0x5u
#define OHCI_TD_CC_PIDCHECKFAILURE     0x6u
#define OHCI_TD_CC_UNEXPECTEDPID       0x7u
#define OHCI_TD_CC_DATAOVERRUN         0x8u
#define OHCI_TD_CC_DATAUNDERRUN        0x9u
#define OHCI_TD_CC_BUFFEROVERRUN       0xCu
#define OHCI_TD_CC_BUFFERUNDERRUN      0xDu
#define OHCI_TD_CC_NOTACCESSED_LO      0xEu
#define OHCI_TD_CC_NOTACCESSED_HI      0xFu

/* OpenHCI 1.0a HCCA (256-byte aligned, 256 bytes) */
typedef struct {
    uint32_t InterruptTable[32];
    uint16_t FrameNumber;
    uint16_t Pad1;
    uint32_t DoneHead;
    uint8_t  Reserved[120];
} OHCI_HCCA;

typedef struct {
    void *Context;
    uint32_t (*Read32)(void *ctx, uint32_t offset);
    void (*Write32)(void *ctx, uint32_t offset, uint32_t val);
    void (*DelayUs)(void *ctx, uint32_t us);
} OHCI_HW_IO;

/* Verify OpenHCI 1.0a revision (0x10). */
bool OhciHwCheckRevision(const OHCI_HW_IO *io, uint32_t *outRevision);

/* Compute default HcFmInterval & HcPeriodicStart values (FI = 0x2EDF). */
uint32_t OhciComputeFmInterval(uint32_t frameInterval);
uint32_t OhciComputePeriodicStart(uint32_t frameInterval);

/* Reset and start OHCI controller into USBOPERATIONAL state with HCCA physical address. */
bool OhciHwStart(const OHCI_HW_IO *io, uint32_t hccaPhys, uint32_t *outNumPorts);

/* Quiesce and reset OHCI controller (masks all IRQs, stops DMA lists). */
void OhciHwStop(const OHCI_HW_IO *io);

/* Build ED and TD control fields cleanly. */
uint32_t OhciMakeEdControl(uint8_t devAddr, uint8_t epNum, uint16_t maxPacket, bool lowSpeed, bool skip);
void OhciInitTd(
    OHCI_TD *td,
    uint32_t dirPid,
    uint32_t toggle,
    bool shortOk,
    bool irqImmediate,
    uint32_t bufPhys,
    uint32_t length,
    uint32_t nextTdPhys);

/* Compute actual bytes transferred for a completed TD using a contiguous bounce buffer. */
uint32_t OhciTdTransferredBytes(const OHCI_TD *td, uint32_t origBufPhys, uint32_t origLen);

/* Initialize the 63-node static periodic interrupt schedule tree and HCCA InterruptTable[32]. */
void OhciInitPeriodicTree(OHCI_HCCA *hcca, OHCI_ED intTree[OHCI_INT_TREE_NODES], uint32_t treePhys);

/* Select tree node index (0..62) for an interrupt polling interval (ms) and slot hint. */
uint32_t OhciSelectPeriodicNode(uint8_t intervalMs, uint32_t phaseHint);

#ifdef __cplusplus
}
#endif
