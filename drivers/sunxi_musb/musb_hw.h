/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_MUSB_HW_H
#define SUNXI_MUSB_HW_H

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
#include <stddef.h>
#include <stdint.h>
#endif

/*
 * Allwinner Mentor MUSB OTG controller (USB0 on sun50i/55i/60i/65i, A733: 0x04100000/0x1000, GSIV 188).
 * Includes Allwinner-remapped common/indexed registers and +0x400 OTG PHY glue.
 */
#define SUNXI_MUSB_MIN_MMIO_BYTES       0x0430u
#define SUNXI_MUSB_MAX_EPS              5u      /* EP0 + EP1..EP4 */
#define SUNXI_MUSB_FIFO_RAM_BYTES       8192u   /* 8 KB internal FIFO RAM */
#define SUNXI_MUSB_EP0_MAX_PACKET       64u

/* FIFO & common registers */
#define MUSB_REG_FIFO(ep)               (0x00u + ((ep) * 4u))
#define MUSB_REG_POWER                  0x40u   /* 8-bit */
#define MUSB_REG_DEVCTL                 0x41u   /* 8-bit */
#define MUSB_REG_INDEX                  0x42u   /* 8-bit */
#define MUSB_REG_VEND0                  0x43u   /* 8-bit: 0 = PIO FIFO access */
#define MUSB_REG_INTRTX                 0x44u   /* 16-bit W1C */
#define MUSB_REG_INTRRX                 0x46u   /* 16-bit W1C */
#define MUSB_REG_INTRTXE                0x48u   /* 16-bit */
#define MUSB_REG_INTRRXE                0x4Au   /* 16-bit */
#define MUSB_REG_INTRUSB                0x4Cu   /* 8-bit W1C */
#define MUSB_REG_INTRUSBE               0x50u   /* 8-bit */
#define MUSB_REG_FRAME                  0x54u   /* 16-bit */
#define MUSB_REG_EPINFO                 0x78u   /* 8-bit */
#define MUSB_REG_RAMINFO                0x79u   /* 8-bit */
#define MUSB_REG_TESTMODE               0x7Cu   /* 8-bit */

/* Indexed endpoint registers */
#define MUSB_REG_TXMAXP                 0x80u   /* 16-bit */
#define MUSB_REG_TXCSR                  0x82u   /* 16-bit (CSR0 when INDEX=0) */
#define MUSB_REG_RXMAXP                 0x84u   /* 16-bit */
#define MUSB_REG_RXCSR                  0x86u   /* 16-bit */
#define MUSB_REG_RXCOUNT                0x88u   /* 16-bit (COUNT0 when INDEX=0) */
#define MUSB_REG_TXTYPE                 0x8Cu   /* 8-bit (Host mode; TYPE0 when INDEX=0) */
#define MUSB_REG_TXINTERVAL             0x8Du   /* 8-bit (Host mode; NAKLIMIT0 when INDEX=0) */
#define MUSB_REG_RXTYPE                 0x8Eu   /* 8-bit (Host mode) */
#define MUSB_REG_RXINTERVAL             0x8Fu   /* 8-bit (Host mode) */
#define MUSB_REG_TXFIFOSZ               0x90u   /* 8-bit */
#define MUSB_REG_TXFIFOADD              0x92u   /* 16-bit (units of 8 bytes) */
#define MUSB_REG_RXFIFOSZ               0x94u   /* 8-bit */
#define MUSB_REG_RXFIFOADD              0x96u   /* 16-bit (units of 8 bytes) */
#define MUSB_REG_FADDR                  0x98u   /* 8-bit (TXFUNCADDR in Host) */
#define MUSB_REG_TXHUBADDR              0x9Au   /* 8-bit */
#define MUSB_REG_TXHUBPORT              0x9Bu   /* 8-bit */
#define MUSB_REG_RXFUNCADDR             0x9Cu   /* 8-bit */
#define MUSB_REG_RXHUBADDR              0x9Eu   /* 8-bit */
#define MUSB_REG_RXHUBPORT              0x9Fu   /* 8-bit */

/* Allwinner USB0 PHY / OTG glue inside the 0x1000 MUSB MMIO window */
#define SUNXI_U2_ISCR                   0x400u
#define   ISCR_DPDM_CHANGE              (1u << 4)
#define   ISCR_ID_CHANGE                (1u << 5)
#define   ISCR_VBUS_CHANGE              (1u << 6)
#define   ISCR_CHANGE_DETECT            (ISCR_DPDM_CHANGE | ISCR_ID_CHANGE | ISCR_VBUS_CHANGE)
#define   ISCR_FORCE_VBUS_MASK          (3u << 12)
#define   ISCR_FORCE_VBUS_LOW           (2u << 12)
#define   ISCR_FORCE_VBUS_HIGH          (3u << 12)
#define   ISCR_FORCE_ID_MASK            (3u << 14)
#define   ISCR_FORCE_ID_LOW             (2u << 14) /* A-device: Host */
#define   ISCR_FORCE_ID_HIGH            (3u << 14) /* B-device: Peripheral */
#define   ISCR_DPDM_PULLUP_EN           (1u << 16)
#define   ISCR_ID_PULLUP_EN             (1u << 17)
#define   ISCR_VBUS_STAT                (1u << 30)
#define   ISCR_ID_STAT                  (1u << 31) /* 0=Ground(Host), 1=Float(Device) */

#define SUNXI_U2_OTG_ROUTE              0x420u
#define   OTG_ROUTE_MUSB                0x01u   /* Route USB0 PHY to MUSB (not EHCI0) */

/* TESTMODE bits */
#define MUSB_TEST_SE0_NAK               0x01u
#define MUSB_TEST_J                     0x02u
#define MUSB_TEST_K                     0x04u
#define MUSB_TEST_PACKET                0x08u
#define MUSB_TEST_FORCE_HS              0x10u
#define MUSB_TEST_FORCE_FS              0x20u
#define MUSB_TEST_FIFO_ACCESS           0x40u
#define MUSB_TEST_FORCE_HOST            0x80u

/* POWER bits */
#define MUSB_POWER_SUSPENDM             0x01u
#define MUSB_POWER_RESUME               0x04u
#define MUSB_POWER_RESET                0x08u
#define MUSB_POWER_HSMODE               0x10u
#define MUSB_POWER_HSENAB               0x20u
#define MUSB_POWER_SOFTCONN             0x40u
#define MUSB_POWER_ISOUPDATE            0x80u

/* DEVCTL bits */
#define MUSB_DEVCTL_SESSION             0x01u
#define MUSB_DEVCTL_HR                  0x02u
#define MUSB_DEVCTL_HM                  0x04u   /* Host Mode active */
#define MUSB_DEVCTL_VBUS_MASK           0x18u
#define MUSB_DEVCTL_VBUS_VALID          0x18u
#define MUSB_DEVCTL_LSDEV               0x20u
#define MUSB_DEVCTL_FSDEV               0x40u
#define MUSB_DEVCTL_BDEVICE             0x80u

/* INTRUSB / INTRUSBE bits */
#define MUSB_INTR_SUSPEND               0x01u
#define MUSB_INTR_RESUME                0x02u
#define MUSB_INTR_RESET                 0x04u   /* Device: Reset; Host: Babble */
#define MUSB_INTR_SOF                   0x08u
#define MUSB_INTR_CONNECT               0x10u   /* Host: Connect */
#define MUSB_INTR_DISCONNECT            0x20u
#define MUSB_INTR_SESSREQ               0x40u
#define MUSB_INTR_VBUSERROR             0x80u

/* CSR0 bits (Device & Host) */
#define MUSB_CSR0_RXPKTRDY              0x0001u
#define MUSB_CSR0_TXPKTRDY              0x0002u
#define MUSB_CSR0_P_SENTSTALL           0x0004u
#define MUSB_CSR0_H_RXSTALL             0x0004u
#define MUSB_CSR0_P_DATAEND             0x0008u
#define MUSB_CSR0_H_SETUPPKT            0x0008u
#define MUSB_CSR0_P_SETUPEND            0x0010u
#define MUSB_CSR0_H_ERROR               0x0010u
#define MUSB_CSR0_P_SENDSTALL           0x0020u
#define MUSB_CSR0_H_REQPKT              0x0020u
#define MUSB_CSR0_P_SVDRXPKTRDY         0x0040u
#define MUSB_CSR0_H_STATUSPKT           0x0040u
#define MUSB_CSR0_P_SVDSETUPEND         0x0080u
#define MUSB_CSR0_H_NAKTIMEOUT          0x0080u
#define MUSB_CSR0_FLUSHFIFO             0x0100u

/* TXCSR bits */
#define MUSB_TXCSR_TXPKTRDY             0x0001u
#define MUSB_TXCSR_FIFONOTEMPTY         0x0002u
#define MUSB_TXCSR_P_UNDERRUN           0x0004u
#define MUSB_TXCSR_H_ERROR              0x0004u
#define MUSB_TXCSR_FLUSHFIFO            0x0008u
#define MUSB_TXCSR_P_SENDSTALL          0x0010u
#define MUSB_TXCSR_P_SENTSTALL          0x0020u
#define MUSB_TXCSR_H_RXSTALL            0x0020u
#define MUSB_TXCSR_CLRDATATOG           0x0040u
#define MUSB_TXCSR_H_NAKTIMEOUT         0x0080u
#define MUSB_TXCSR_P_INCOMPTX           0x0080u
#define MUSB_TXCSR_H_DATATOGGLE         0x0100u
#define MUSB_TXCSR_H_WR_DATATOGGLE      0x0200u
#define MUSB_TXCSR_MODE                 0x2000u
#define MUSB_TXCSR_P_ISO                0x4000u
#define MUSB_TXCSR_P_WZC_BITS           (MUSB_TXCSR_P_INCOMPTX | MUSB_TXCSR_P_SENTSTALL | MUSB_TXCSR_P_UNDERRUN | MUSB_TXCSR_FIFONOTEMPTY)

/* RXCSR bits */
#define MUSB_RXCSR_RXPKTRDY             0x0001u
#define MUSB_RXCSR_FIFOFULL             0x0002u
#define MUSB_RXCSR_P_OVERRUN            0x0004u
#define MUSB_RXCSR_H_ERROR              0x0004u
#define MUSB_RXCSR_DATAERROR            0x0008u
#define MUSB_RXCSR_FLUSHFIFO            0x0010u
#define MUSB_RXCSR_H_REQPKT             0x0020u
#define MUSB_RXCSR_P_SENDSTALL          0x0020u
#define MUSB_RXCSR_P_SENTSTALL          0x0040u
#define MUSB_RXCSR_H_RXSTALL            0x0040u
#define MUSB_RXCSR_CLRDATATOG           0x0080u
#define MUSB_RXCSR_H_DATATOGGLE         0x0200u
#define MUSB_RXCSR_H_WR_DATATOGGLE      0x0400u
#define MUSB_RXCSR_P_ISO                0x4000u
#define MUSB_RXCSR_P_WZC_BITS           (MUSB_RXCSR_P_SENTSTALL | MUSB_RXCSR_P_OVERRUN | MUSB_RXCSR_RXPKTRDY)

/* TXTYPE / RXTYPE bits (Host mode) */
#define MUSB_TYPE_SPEED_HIGH            (1u << 6)
#define MUSB_TYPE_SPEED_FULL            (2u << 6)
#define MUSB_TYPE_SPEED_LOW             (3u << 6)
#define MUSB_TYPE_PROTO_CTRL            (0u << 4)
#define MUSB_TYPE_PROTO_ISO             (1u << 4)
#define MUSB_TYPE_PROTO_BULK            (2u << 4)
#define MUSB_TYPE_PROTO_INTR            (3u << 4)

#define MUSB_FIFOSZ_DPB                 0x10u

typedef enum _SUNXI_MUSB_ROLE {
    SunxiMusbRoleNone   = 0,
    SunxiMusbRoleHost   = 1,
    SunxiMusbRoleDevice = 2
} SUNXI_MUSB_ROLE;

typedef enum _SUNXI_MUSB_SPEED {
    SunxiMusbSpeedUnknown = 0,
    SunxiMusbSpeedLow     = 1,
    SunxiMusbSpeedFull    = 2,
    SunxiMusbSpeedHigh    = 3
} SUNXI_MUSB_SPEED;

typedef enum _SUNXI_MUSB_XFER_STATUS {
    SunxiMusbXferOk         = 0,
    SunxiMusbXferStall      = 1,
    SunxiMusbXferError      = 2,
    SunxiMusbXferNakTimeout = 3,
    SunxiMusbXferTimeout    = 4,
    SunxiMusbXferInvalid    = 5
} SUNXI_MUSB_XFER_STATUS;

typedef enum _SUNXI_MUSB_EP0_STAGE {
    SunxiMusbEp0Idle      = 0,
    SunxiMusbEp0DataIn    = 1,
    SunxiMusbEp0DataOut   = 2,
    SunxiMusbEp0StatusIn  = 3,
    SunxiMusbEp0StatusOut = 4
} SUNXI_MUSB_EP0_STAGE;

typedef struct _SUNXI_MUSB_HW_IO {
    void *Context;
    uint8_t  (*Read8)(void *ctx, uint32_t offset);
    uint16_t (*Read16)(void *ctx, uint32_t offset);
    uint32_t (*Read32)(void *ctx, uint32_t offset);
    void     (*Write8)(void *ctx, uint32_t offset, uint8_t value);
    void     (*Write16)(void *ctx, uint32_t offset, uint16_t value);
    void     (*Write32)(void *ctx, uint32_t offset, uint32_t value);
    void     (*DelayUs)(void *ctx, uint32_t us);
} SUNXI_MUSB_HW_IO;

typedef struct _SUNXI_MUSB_ROLE_STATUS {
    SUNXI_MUSB_ROLE DetectedRole;
    uint32_t        RawIscr;
    uint8_t         RawDevCtl;
    bool            IdGrounded;
    bool            VbusValid;
    bool            HostModeActive;
} SUNXI_MUSB_ROLE_STATUS;

typedef struct _SUNXI_MUSB_FIFO_ALLOC {
    uint16_t NextOffsetUnits8; /* Next free FIFO offset in 8-byte units (starts at 8 = 64B after EP0) */
    uint16_t MaxUnits8;        /* Total FIFO RAM in 8-byte units (1024 = 8192B) */
} SUNXI_MUSB_FIFO_ALLOC;

/* Role sensing & dual-role switching */
void SunxiMusbHwSenseRole(const SUNXI_MUSB_HW_IO *io, SUNXI_MUSB_ROLE_STATUS *out);
void SunxiMusbHwSetRole(const SUNXI_MUSB_HW_IO *io, SUNXI_MUSB_ROLE role, bool highSpeed);
void SunxiMusbHwQuiesce(const SUNXI_MUSB_HW_IO *io);
void SunxiMusbHwAckIrqs(const SUNXI_MUSB_HW_IO *io, uint8_t *intrUsb, uint16_t *intrTx, uint16_t *intrRx);
uint32_t SunxiMusbHwAckIscr(const SUNXI_MUSB_HW_IO *io);

/* Dynamic 8KB FIFO allocator & PIO helpers */
void SunxiMusbFifoReset(SUNXI_MUSB_FIFO_ALLOC *alloc);
bool SunxiMusbFifoAlloc(SUNXI_MUSB_FIFO_ALLOC *alloc, uint16_t maxPacket, bool doubleBuf, uint8_t *outSzReg, uint16_t *outAddReg);
void SunxiMusbHwWriteFifo(const SUNXI_MUSB_HW_IO *io, uint8_t ep, const uint8_t *data, uint32_t len);
void SunxiMusbHwReadFifo(const SUNXI_MUSB_HW_IO *io, uint8_t ep, uint8_t *data, uint32_t len);

/* Device (Function / UFX) hardware operations */
void SunxiMusbHwEnterDeviceMode(const SUNXI_MUSB_HW_IO *io, bool highSpeed);
void SunxiMusbHwDisconnectDevice(const SUNXI_MUSB_HW_IO *io);
SUNXI_MUSB_SPEED SunxiMusbHwDevGetSpeed(const SUNXI_MUSB_HW_IO *io);
void SunxiMusbHwDevReset(const SUNXI_MUSB_HW_IO *io, SUNXI_MUSB_FIFO_ALLOC *alloc);
void SunxiMusbHwDevSetAddress(const SUNXI_MUSB_HW_IO *io, uint8_t addr);
bool SunxiMusbHwDevConfigureEp(
    const SUNXI_MUSB_HW_IO *io,
    SUNXI_MUSB_FIFO_ALLOC *alloc,
    uint8_t epNum,
    bool isIn,
    uint8_t xferType,
    uint16_t maxPacket);
void SunxiMusbHwDevSetStall(const SUNXI_MUSB_HW_IO *io, uint8_t epNum, bool isIn, bool stall);
void SunxiMusbHwDevCancelInEp(const SUNXI_MUSB_HW_IO *io, uint8_t epNum);
uint8_t SunxiMusbHwDevEncodeTestMode(uint32_t selector);
SUNXI_MUSB_EP0_STAGE SunxiMusbEp0NextStageFromSetup(const uint8_t setup[8]);
bool SunxiMusbHwDevEp0ReadSetup(const SUNXI_MUSB_HW_IO *io, uint8_t setupOut[8]);
void SunxiMusbHwDevEp0WriteIn(const SUNXI_MUSB_HW_IO *io, const uint8_t *data, uint16_t len, bool dataEnd);
uint16_t SunxiMusbHwDevEp0ReadOut(const SUNXI_MUSB_HW_IO *io, uint8_t *data, uint16_t maxLen, bool dataEnd);
uint16_t SunxiMusbHwDevEp0ReadOutHoldLast(
    const SUNXI_MUSB_HW_IO *io,
    uint8_t *data,
    uint16_t maxLen,
    uint32_t remainingTotal,
    uint16_t maxPacket,
    bool *outIsLast);
void SunxiMusbHwDevEp0StatusStage(const SUNXI_MUSB_HW_IO *io, bool inDirection);
bool SunxiMusbHwDevEpWriteIn(const SUNXI_MUSB_HW_IO *io, uint8_t epNum, const uint8_t *data, uint16_t len);
uint16_t SunxiMusbHwDevEpReadOut(const SUNXI_MUSB_HW_IO *io, uint8_t epNum, uint8_t *data, uint16_t maxLen);

/* Host (UCX / OTG Host) hardware operations */
void SunxiMusbHwEnterHostMode(const SUNXI_MUSB_HW_IO *io, bool highSpeed);
void SunxiMusbHwHostPortReset(const SUNXI_MUSB_HW_IO *io, bool assertReset);
SUNXI_MUSB_SPEED SunxiMusbHwHostGetSpeed(const SUNXI_MUSB_HW_IO *io);
bool SunxiMusbHwHostIsConnected(const SUNXI_MUSB_HW_IO *io);
void SunxiMusbHwHostRecoverBabble(const SUNXI_MUSB_HW_IO *io);
void SunxiMusbHwHostResetEp(const SUNXI_MUSB_HW_IO *io, uint8_t localEp, bool isIn);
bool SunxiMusbHwHostGetToggle(const SUNXI_MUSB_HW_IO *io, uint8_t localEp, bool isIn);
void SunxiMusbHwHostSetToggle(const SUNXI_MUSB_HW_IO *io, uint8_t localEp, bool isIn, bool toggle);
void SunxiMusbHwHostSelectEp(
    const SUNXI_MUSB_HW_IO *io,
    uint8_t localEp,
    uint8_t devAddr,
    uint8_t remoteEp,
    bool isIn,
    uint8_t xferType,
    SUNXI_MUSB_SPEED speed,
    uint16_t maxPacket,
    uint8_t interval,
    bool resetToggle);
bool SunxiMusbHwHostConfigEp(
    const SUNXI_MUSB_HW_IO *io,
    SUNXI_MUSB_FIFO_ALLOC *alloc,
    uint8_t localEp,
    uint8_t devAddr,
    uint8_t remoteEp,
    bool isIn,
    uint8_t xferType,
    SUNXI_MUSB_SPEED speed,
    uint16_t maxPacket,
    uint8_t interval);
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
    uint32_t pollBudget);
SUNXI_MUSB_XFER_STATUS SunxiMusbHwHostBulkIntrTransfer(
    const SUNXI_MUSB_HW_IO *io,
    uint8_t localEp,
    uint16_t maxPacket,
    bool isIn,
    uint8_t *data,
    uint32_t dataLen,
    uint32_t *actualLen,
    uint32_t pollBudget);

#endif /* SUNXI_MUSB_HW_H */
