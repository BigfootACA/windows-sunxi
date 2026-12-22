/*
 * UFSHCI (JESD223) registers, transfer request descriptors and UPIUs
 * (JESD220), plus the DesignWare UniPro attributes sunxi_dw_ufs uses.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <ntddk.h>
#include <storport.h>

/*
 * Host controller registers.
 */
#define UFS_CAP          0x00
#define   UFS_CAP_NUTRS(c)    (((c) & 0x1F) + 1)
#define   UFS_CAP_NUTMRS(c)   ((((c) >> 16) & 0x7) + 1)
#define   UFS_CAP_64AS        (1u << 24)
#define UFS_VER          0x08
#define UFS_IS           0x20
#define UFS_IE           0x24
#define   UFS_INT_UTRCS       (1u << 0)   /* transfer request completion */
#define   UFS_INT_UDEPRI      (1u << 1)
#define   UFS_INT_UE          (1u << 2)   /* UIC error */
#define   UFS_INT_UTMS        (1u << 3)
#define   UFS_INT_UPMS        (1u << 4)   /* power mode status */
#define   UFS_INT_UHXS        (1u << 5)
#define   UFS_INT_UHES        (1u << 6)
#define   UFS_INT_ULLS        (1u << 7)
#define   UFS_INT_ULSS        (1u << 8)
#define   UFS_INT_UTMRCS      (1u << 9)
#define   UFS_INT_UCCS        (1u << 10)  /* UIC command completion */
#define   UFS_INT_DFES        (1u << 11)  /* device fatal error */
#define   UFS_INT_UTPES       (1u << 12)  /* UTP error */
#define   UFS_INT_HCFES       (1u << 16)  /* host controller fatal error */
#define   UFS_INT_SBFES       (1u << 17)  /* system bus fatal error */
#define   UFS_INT_CEFES       (1u << 18)  /* crypto engine fatal error */
#define   UFS_INT_FATAL       (UFS_INT_DFES | UFS_INT_UTPES | UFS_INT_HCFES | UFS_INT_SBFES | UFS_INT_CEFES)
#define UFS_HCS          0x30
#define   UFS_HCS_DP          (1u << 0)   /* device present */
#define   UFS_HCS_UTRLRDY     (1u << 1)
#define   UFS_HCS_UTMRLRDY    (1u << 2)
#define   UFS_HCS_UCRDY       (1u << 3)
#define   UFS_HCS_UPMCRS(h)   (((h) >> 8) & 0x7)
#define   UFS_UPMCRS_LOCAL    1
#define UFS_HCE          0x34
#define UFS_UECPA        0x38
#define UFS_UECDL        0x3C
#define UFS_UECN         0x40
#define UFS_UECT         0x44
#define UFS_UECDME       0x48
#define UFS_UTRIACR      0x4C
#define UFS_UTRLBA       0x50
#define UFS_UTRLBAU      0x54
#define UFS_UTRLDBR      0x58
#define UFS_UTRLCLR      0x5C
#define UFS_UTRLRSR      0x60
#define UFS_UTMRLBA      0x70
#define UFS_UTMRLBAU     0x74
#define UFS_UTMRLDBR     0x78
#define UFS_UTMRLCLR     0x7C
#define UFS_UTMRLRSR     0x80
#define UFS_UICCMD       0x90
#define UFS_UCMDARG1     0x94
#define UFS_UCMDARG2     0x98
#define UFS_UCMDARG3     0x9C

/*
 * UIC commands.
 */
#define UIC_DME_GET          0x01
#define UIC_DME_SET          0x02
#define UIC_DME_PEER_GET     0x03
#define UIC_DME_PEER_SET     0x04
#define UIC_DME_LINKSTARTUP  0x16

/*
 * UniPro / M-PHY attributes.
 */
#define PA_ACTIVETXDATALANES       0x1560
#define PA_CONNECTEDTXDATALANES    0x1561
#define PA_TXGEAR                  0x1568
#define PA_TXTERMINATION           0x1569
#define PA_HSSERIES                0x156A
#define PA_PWRMODE                 0x1571
#define PA_ACTIVERXDATALANES       0x1580
#define PA_CONNECTEDRXDATALANES    0x1581
#define PA_RXGEAR                  0x1583
#define PA_RXTERMINATION           0x1584
#define PA_MAXRXHSGEAR             0x1587
#define PA_PWRMODEUSERDATA0        0x15B0
#define PA_TXHSADAPTTYPE           0x15D4
#define DME_LOCALFC0PROTTIMEOUT    0xD041
#define DME_LOCALTC0REPLAYTIMEOUT  0xD042
#define DME_LOCALAFC0REQTIMEOUT    0xD043
#define T_CONNECTIONSTATE          0x4020
#define T_CPORTFLAGS               0x4025

#define PA_INITIAL_ADAPT  1
#define PA_NO_ADAPT       3
#define PA_HS_MODE_A      1
#define PA_HS_MODE_B      2
#define PA_FAST_MODE      1
#define PA_SLOWAUTO_MODE  5

/* DesignWare UniPro vendor attributes */
#define DW_VS_POWERSTATE            0xD083
#define   DW_VS_POWERSTATE_LINK_UP  2
#define DW_VS_MPHYDISABLE           0xD0C1
#define DW_VS_DEBUGSAVECONFIGTIME   0xD0A0
#define DW_VS_CLKMUXSWITCHINGTIMER  0xD0FB
/* Synopsys M-PHY clock block: rate series select (0 = A, 1 = B) */
#define DW_CBRATSEL                 0x8114

/*
 * UTP transfer request descriptor (UFSHCI 2.1 §6.1.1), 32 bytes.
 */
#define UTRD_CT_UFS_STORAGE   (1u << 28)
#define UTRD_DD_NONE          (0u << 25)
#define UTRD_DD_WRITE         (1u << 25)  /* system memory to device */
#define UTRD_DD_READ          (2u << 25)  /* device to system memory */
#define UTRD_INTERRUPT        (1u << 24)
#define OCS_SUCCESS           0x0
#define OCS_INVALID           0xF

typedef struct _UTP_TRD {
    ULONG Dw0;          /* CT, DD, I */
    ULONG Dunl;
    ULONG Ocs;          /* bits 7:0 */
    ULONG Dunu;
    ULONG UcdBaLo;      /* 128-byte aligned */
    ULONG UcdBaHi;
    ULONG Response;     /* 31:16 offset, 15:0 length (dwords) */
    ULONG Prdt;         /* 31:16 offset (dwords), 15:0 entries */
} UTP_TRD, *PUTP_TRD;

C_ASSERT(sizeof(UTP_TRD) == 32);

/*
 * UTP task management request descriptor, 80 bytes. The driver does not
 * issue task management requests yet; the list only has to exist.
 */
#define UTMRD_SIZE  80

/*
 * Physical region description table entry, 16 bytes.
 */
typedef struct _UFS_PRDT {
    ULONG AddrLo;
    ULONG AddrHi;
    ULONG Reserved;
    ULONG ByteCount;    /* bits 17:0 = bytes - 1 */
} UFS_PRDT, *PUFS_PRDT;

C_ASSERT(sizeof(UFS_PRDT) == 16);

#define UFS_PRDT_MAX_BYTES  (256 * 1024)

/*
 * UPIU transaction codes.
 */
#define UPIU_NOP_OUT     0x00
#define UPIU_COMMAND     0x01
#define UPIU_QUERY_REQ   0x16
#define UPIU_NOP_IN      0x20
#define UPIU_RESPONSE    0x21
#define UPIU_QUERY_RSP   0x36
#define UPIU_REJECT      0x3F

#define UPIU_FLAG_READ   0x40
#define UPIU_FLAG_WRITE  0x20
#define UPIU_FLAG_O      0x40   /* response: residual overflow */
#define UPIU_FLAG_U      0x20   /* response: residual underflow */

/* All UPIUs start with this 12-byte header. */
typedef struct _UPIU_HEADER {
    UCHAR  TransactionType;
    UCHAR  Flags;
    UCHAR  Lun;
    UCHAR  TaskTag;
    UCHAR  CommandSetType;  /* query: reserved */
    UCHAR  Function;        /* query: query function */
    UCHAR  Response;
    UCHAR  Status;
    UCHAR  EhsLength;
    UCHAR  DeviceInfo;
    UCHAR  DataSegmentLength[2];    /* big endian */
} UPIU_HEADER;

C_ASSERT(sizeof(UPIU_HEADER) == 12);

typedef struct _UPIU_COMMAND_T {
    UPIU_HEADER Header;
    UCHAR       ExpectedDataTransferLength[4];  /* big endian */
    UCHAR       Cdb[16];
} UPIU_COMMAND_T;

C_ASSERT(sizeof(UPIU_COMMAND_T) == 32);

typedef struct _UPIU_RESPONSE_T {
    UPIU_HEADER Header;
    UCHAR       ResidualTransferCount[4];       /* big endian */
    UCHAR       Reserved[16];
    UCHAR       SenseDataLength[2];             /* big endian */
    UCHAR       SenseData[18];
} UPIU_RESPONSE_T;

C_ASSERT(sizeof(UPIU_RESPONSE_T) == 52);

/* Query request / response (JESD220 §10.7.8 / §10.7.9) */
#define QUERY_FUNC_STD_READ    0x01
#define QUERY_FUNC_STD_WRITE   0x81
#define QUERY_OP_READ_DESC     0x01
#define QUERY_OP_READ_ATTR     0x03
#define QUERY_OP_READ_FLAG     0x05
#define QUERY_OP_SET_FLAG      0x06
#define QUERY_FLAG_DEVICE_INIT 0x01
#define QUERY_DESC_DEVICE      0x00
#define QUERY_DESC_UNIT        0x02
#define QUERY_DESC_GEOMETRY    0x07

typedef struct _UPIU_QUERY_T {
    UPIU_HEADER Header;
    UCHAR       Opcode;
    UCHAR       Idn;
    UCHAR       Index;
    UCHAR       Selector;
    UCHAR       Reserved1[2];
    UCHAR       Length[2];      /* big endian, descriptors */
    UCHAR       Value[4];       /* big endian, attributes / flags */
    UCHAR       Reserved2[4];
    UCHAR       Reserved3[4];
} UPIU_QUERY_T;

C_ASSERT(sizeof(UPIU_QUERY_T) == 32);

/*
 * UTP command descriptor layout used by the driver (one per slot):
 *   0x000  request UPIU (command or query, up to 512 bytes with data)
 *   0x200  response UPIU (up to 512 bytes)
 *   0x400  PRDT (UFS_MAX_PRDT entries)
 */
#define UCD_REQUEST_OFFSET    0x000
#define UCD_RESPONSE_OFFSET   0x200
#define UCD_RESPONSE_SIZE     0x200
#define UCD_PRDT_OFFSET       0x400
#define UFS_MAX_PRDT          128
#define UCD_SIZE              (UCD_PRDT_OFFSET + UFS_MAX_PRDT * sizeof(UFS_PRDT))

C_ASSERT((UCD_SIZE % 128) == 0);

static __forceinline ULONG UfsBe32(const UCHAR *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) | ((ULONG)p[2] << 8) | p[3];
}

static __forceinline USHORT UfsBe16(const UCHAR *p)
{
    return (USHORT)(((USHORT)p[0] << 8) | p[1]);
}

static __forceinline void UfsPutBe32(UCHAR *p, ULONG v)
{
    p[0] = (UCHAR)(v >> 24);
    p[1] = (UCHAR)(v >> 16);
    p[2] = (UCHAR)(v >> 8);
    p[3] = (UCHAR)v;
}

static __forceinline void UfsPutBe16(UCHAR *p, USHORT v)
{
    p[0] = (UCHAR)(v >> 8);
    p[1] = (UCHAR)v;
}
