/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntifs.h>
#include <sdport.h>
#include "sunxi_common.h"
#include "sunxi_dma_mem.h"
#include "../sunxi_gpio/voltage.h"

#define MMC_MAX_BLOCK_SIZE 512
// sdport does not honour caps MaximumBlockCount: it sent 160 blocks under a
// 128 limit (A7Z SD) and 1847 (945664 bytes) under 512 (CM-A7 eMMC boot,
// 0xED). 4096 blocks = 2 MiB (Linux sunxi-mmc allows 8192).
#define MMC_MAX_BLOCKS 4096
#define MMC_MAX_DATA (MMC_MAX_BLOCK_SIZE * MMC_MAX_BLOCKS)
#define MMC_ACPI_PATH 128

#define BIT32(n) (1UL << (n))
#define GctrlAhb BIT32(31)
#define ClockMaskData0 BIT32(31)
#define CmdStart BIT32(31)
#define IntCardRemove BIT32(31)

enum {
    SmGctrl = 0x00, SmClock = 0x04, SmTimeout = 0x08, SmWidth = 0x0c,
    SmBlockSize = 0x10, SmByteCount = 0x14, SmCommand = 0x18, SmArgument = 0x1c,
    SmResponse = 0x20, SmImask = 0x30, SmMint = 0x34, SmRint = 0x38,
    SmStatus = 0x3c, SmFifoTrigger = 0x40, SmTiming = 0x5c,
    SmDmac = 0x80, SmDlba = 0x84, SmIdst = 0x88, SmIdie = 0x8c,
    SmCrcDetect = 0x54, SmThreshold = 0x100, SmEmmcDdr = 0x10c, SmDriveDelay = 0x140,
    SmSampleDelay = 0x144, SmStrobeDelay = 0x148, SmVersion = 0x300
};

enum {
    GctrlSoftReset = BIT32(0), GctrlFifoReset = BIT32(1),
    GctrlDmaReset = BIT32(2), GctrlInterrupt = BIT32(4),
    GctrlDma = BIT32(5), GctrlDdr = BIT32(10),
    ClockDivider = 0xff, ClockEnable = BIT32(16),
    CmdResponse = BIT32(6), CmdLong = BIT32(7), CmdCrc = BIT32(8),
    CmdData = BIT32(9), CmdWrite = BIT32(10), CmdAutoStop = BIT32(12),
    CmdWaitData = BIT32(13), CmdAbort = BIT32(14), CmdInit = BIT32(15),
    CmdUpdateClock = BIT32(21), CmdVoltage = BIT32(28),
    IntResponseError = BIT32(1), IntCommandDone = BIT32(2),
    IntDataDone = BIT32(3), IntTxRequest = BIT32(4), IntRxRequest = BIT32(5),
    IntResponseCrc = BIT32(6), IntDataCrc = BIT32(7), IntResponseTimeout = BIT32(8),
    IntDataTimeout = BIT32(9), IntVoltageDone = BIT32(10), IntFifoError = BIT32(11),
    IntHardwareLock = BIT32(12), IntStartBit = BIT32(13), IntAutoDone = BIT32(14),
    IntEndBit = BIT32(15), IntSdio = BIT32(16), IntCardInsert = BIT32(30),
    StatusFifoEmpty = BIT32(2), StatusFifoFull = BIT32(3),
    StatusCardPresent = BIT32(8), StatusCardBusy = BIT32(9),
    TimingNew = BIT32(31), DmacReset = BIT32(0), DmacBurst = BIT32(1),
    DmacOn = BIT32(7), IdTx = BIT32(0), IdRx = BIT32(1), IdBusError = BIT32(2),
    IdInvalid = BIT32(4), IdAbnormal = BIT32(9)
};

#define MMC_INT_CARD (IntCardInsert | IntCardRemove)
#define MMC_INT_ERROR (IntResponseError | IntResponseCrc | IntDataCrc | IntResponseTimeout | IntDataTimeout | IntFifoError | IntHardwareLock | IntStartBit | IntEndBit)
#define MMC_ID_ERROR (IdBusError | IdInvalid | IdAbnormal)

typedef struct {
    ULONG FifoOffset;
    ULONG DescriptorLimit;
    ULONG FifoTrigger;
    UCHAR FixedAddressShift;
    BOOLEAN ReadVersion;
    BOOLEAN NewTiming;
    BOOLEAN MaskData0;
    BOOLEAN HasCalibration;
} MMC_VARIANT;

typedef struct {
    SUNXI_MMIO Mmio;
    const MMC_VARIANT *Variant;
    PDEVICE_OBJECT Pdo;
    ULONG InputHz;
    ULONG MaxHz;
    ULONG BusWidth;
    ULONG AddressShift;
    SUNXI_DMA_ALLOCATION Descriptors;
    volatile LONG AsyncInterrupts;
    volatile LONG RequestInterrupts;
    ULONG VoltageBank;
    BOOLEAN NonRemovable;
    BOOLEAN Sdio;
    BOOLEAN NativeCardDetect;
    BOOLEAN HighSpeed;
    // UHS-I modes the board allows (_DSD sd-uhs-*, no no-1-8-v, a 1.8 V
    // switch path and enough module clock), plus non-removable 8-bit eMMC
    // DDR52 / HS200 on v5p3x and HS200 with TM4 data on v4p6x.
    BOOLEAN UhsSdr50, UhsDdr50, UhsSdr104;
    BOOLEAN EmmcDdr52, EmmcHs200;
    BOOLEAN Tm4;
    ULONG Tm4Sm3[2];
    BOOLEAN HsFallback;                 // confirmed CMD6 function 1 after a stale UHS request
    SDPORT_BUS_SPEED Speed;
    ULONG RequestedHz;
    ULONG ActualHz;
    BOOLEAN Tuned;
    ULONG Sample;
    BOOLEAN FixedIo18;
    BOOLEAN AtIo18;
    BOOLEAN VoltageUnknown;
    BOOLEAN CardAt18;                   // the card signals at 1.8 V, whatever the IO is at
    BOOLEAN TuningFallback;             // no sample point found: SDR50/SDR104 at 50 MHz
    BOOLEAN VoltageArmed;
    BOOLEAN TransferDone;
    BOOLEAN Dma;
    BOOLEAN AutoStop;
    BOOLEAN VoltageCommand;
    BOOLEAN BusyResponse;
    BOOLEAN BusyWait;                   // R1b done, waiting for DAT0 from the request timer
    ULONGLONG BusyStart;
    ULONG DataOffset;
    KSPIN_LOCK RequestLock;
    KTIMER RequestTimer;
    KDPC RequestTimerDpc;
    PEX_TIMER BusyTimer;
    ULONGLONG RequestDeadline;
    DECLSPEC_ALIGN(8) volatile LONG64 InterruptResult;
    NTSTATUS ResetStatus;
    BOOLEAN Stopping;
    BOOLEAN RecoveryRequired;
    PSDPORT_REQUEST Current;
    CHAR RailName[64];
    CHAR Rail18[64];
    CHAR Rail33[64];
    CHAR PmicPath[MMC_ACPI_PATH];
    CHAR GpioPath[MMC_ACPI_PATH];
    // External card detect: sdport keeps the GpioInt (insert/remove events),
    // the level is read here through the GPIO provider, polarity from _DSD.
    CHAR CdPath[MMC_ACPI_PATH];
    ULONG CdBank;
    ULONG CdPin;
    BOOLEAN CdActiveHigh;
    volatile BOOLEAN CdPresent;         // last successful sample, also read above PASSIVE_LEVEL
    SUNXI_GPIO_PIN_INTERFACE CdGpio;
    // Telemetry only: request sequence numbers pairing DbgIssue/DbgDone.
    volatile LONG DbgSeq;
    ULONG DbgCurSeq;
} MMC_SLOT;

// Telemetry only. The miniport exposes a single slot (GetSlotCount == 1).
#define MMC_DBG_SLOT 0
// EtwWrite is not allowed above DISPATCH_LEVEL (ToggleEvents/ClearEvents may
// be called at DIRQL), so such calls skip their event.
#define MMC_DBG_OK() (KeGetCurrentIrql() <= DISPATCH_LEVEL)

__forceinline ULONG MmcRead(MMC_SLOT *Slot, ULONG Offset)
{
    return SdPortReadRegisterUlong(Slot->Mmio.Base,Offset);
}

__forceinline VOID MmcWrite(MMC_SLOT *Slot, ULONG Offset, ULONG Value)
{
    SdPortWriteRegisterUlong(Slot->Mmio.Base,Offset,Value);
}

NTSTATUS MmcClock(MMC_SLOT *Slot, ULONG Hertz);
NTSTATUS MmcPowerVoltage(MMC_SLOT *Slot, BOOLEAN Io18);
NTSTATUS MmcReadFirmware(MMC_SLOT *Slot);
NTSTATUS MmcReadCardDetect(MMC_SLOT *Slot, PBOOLEAN Present);
VOID MmcReleaseCardDetect(MMC_SLOT *Slot);
BOOLEAN MmcHasExternalCardDetect(PDEVICE_OBJECT Pdo);
NTSTATUS MmcUpdateClock(MMC_SLOT *Slot, BOOLEAN VoltageSwitch);
VOID MmcApplyInterrupts(MMC_SLOT *Slot);
