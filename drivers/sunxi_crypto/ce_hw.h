/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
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

/* Allwinner A733 (sun60iw2) CE v2.3 / v5 Non-Secure MMIO Registers (0xA0 bytes @ 0x04603000) */
#define SUNXI_CE_MMIO_BYTES        0xA0u
#define SUNXI_CE_REG_TSK0          0x00u /* Task Descriptor Queue addr low 32 */
#define SUNXI_CE_REG_TSK1          0x04u /* Task Descriptor Queue addr high [7:0] */
#define SUNXI_CE_REG_ICR           0x08u /* Interrupt Control Register */
#define SUNXI_CE_REG_ISR           0x0Cu /* Interrupt Status Register (W1C) */
#define SUNXI_CE_REG_TLR           0x10u /* Task Load Register */
#define SUNXI_CE_REG_TSR           0x14u /* Task Status Register */
#define SUNXI_CE_REG_ESR           0x18u /* Error Status Register */
#define SUNXI_CE_REG_CSSGR         0x1Cu /* DMA Burst Config */
#define SUNXI_CE_REG_TRNG          0x20u /* TRNG Control */
#define SUNXI_CE_REG_VER           0x28u /* Hardware Version */

/* TLR task type bits */
#define SUNXI_CE_TLR_SYMM_TYPE     (1u << 0)
#define SUNXI_CE_TLR_HASH_TYPE     (1u << 1)
#define SUNXI_CE_TLR_ASYM_TYPE     (1u << 2)

/* CE v5 algorithm method codes */
#define SUNXI_CE_METHOD_AES         0x00u
#define SUNXI_CE_METHOD_SHA1        0x11u
#define SUNXI_CE_METHOD_SHA224      0x13u
#define SUNXI_CE_METHOD_SHA256      0x14u
#define SUNXI_CE_METHOD_SHA384      0x15u
#define SUNXI_CE_METHOD_SHA512      0x16u
#define SUNXI_CE_METHOD_HMAC_SHA256 0x19u
#define SUNXI_CE_METHOD_TRNG        0x31u

/* CE v5 cipher modes */
#define SUNXI_CE_MODE_ECB          0x00u
#define SUNXI_CE_MODE_CBC          0x01u
#define SUNXI_CE_MODE_CTR          0x02u
#define SUNXI_CE_MODE_XTS          0x09u
#define SUNXI_CE_DIR_ENCRYPT       0x00u
#define SUNXI_CE_DIR_DECRYPT       0x01u

/* CE v5 CTR width (SymmCtl bits [3:2]) */
#define SUNXI_CE_CTR_WIDTH_128     (3u << 2)

/* CE v5 key sizes */
#define SUNXI_CE_KEYSIZE_128       0x00u
#define SUNXI_CE_KEYSIZE_192       0x01u
#define SUNXI_CE_KEYSIZE_256       0x02u

#define SUNXI_CE_MAX_SG            8u

/* Packed 8-byte scatter/gather entry (40-bit addr + 24-bit word/byte length in v5) */
typedef struct {
    uint32_t AddrLo;
    uint32_t LenAndAddrHi; /* [23:0]=len, [31:24]=addr[39:32] */
} SUNXI_CE_SG_DESC;

typedef struct {
    uint64_t PhysAddr;
    uint32_t Length;
} SUNXI_CE_SG_ENTRY;

/* CE v5 Hardware Task Descriptor (64-byte aligned in DMA memory) */
typedef struct {
    uint32_t ChanId;
    uint32_t CommonCtl;    /* [7:0]=method, [8]=dir, [15]=iv_mode/final_pad, [31]=irq_en */
    uint32_t SymmCtl;      /* [1:0]=key_size, [3:2]=ctr_width, [11:8]=op_mode */
    uint32_t AsymCtl;
    uint32_t KeyAddrLo;
    uint32_t KeyAddrHi;
    uint32_t IvAddrLo;
    uint32_t IvAddrHi;
    uint32_t CtrAddrLo;
    uint32_t CtrAddrHi;
    uint32_t DataLen;      /* in bytes (hash/TRNG) or words (cipher) */
    uint32_t Reserved0;
    SUNXI_CE_SG_DESC Src[SUNXI_CE_MAX_SG];
    SUNXI_CE_SG_DESC Dst[SUNXI_CE_MAX_SG];
    uint32_t NextDescLo;
    uint32_t NextDescHi;
} SUNXI_CE_TASK_DESC;

typedef struct {
    void *Context;
    uint32_t (*Read32)(void *ctx, uint32_t off);
    void (*Write32)(void *ctx, uint32_t off, uint32_t val);
} SUNXI_CE_HW_IO;

/* Pack a 40-bit physical address & <= 16 MiB length into CE v5 SG descriptor */
bool SunxiCePackSg(SUNXI_CE_SG_DESC *sg, uint64_t physAddr, uint32_t length);

/* Pack a multi-segment SG array (1..SUNXI_CE_MAX_SG) */
bool SunxiCePackSgList(SUNXI_CE_SG_DESC dst[SUNXI_CE_MAX_SG], const SUNXI_CE_SG_ENTRY *entries, uint32_t count);

/* Chain desc->NextDesc to nextDescPhys (clears IRQ on first descriptor so only tail signals). */
bool SunxiCeChainDesc(SUNXI_CE_TASK_DESC *desc, uint64_t nextDescPhys);

/* Return digest length in bytes for a hash method, or 0 if unsupported. */
uint32_t SunxiCeHashDigestBytes(uint32_t method);

/* Build CE v5 hardware descriptors for AES (ECB/CBC/CTR/XTS), SHA-1/224/256/384/512, HMAC-SHA256, TRNG */
bool SunxiCeBuildAesModeDesc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    uint32_t mode,
    bool decrypt,
    uint32_t keyBytes,
    uint64_t keyPhys,
    uint64_t ivPhys,
    uint64_t ctrOutPhys,
    uint64_t srcPhys,
    uint64_t dstPhys,
    uint32_t dataBytes);

bool SunxiCeBuildAesDesc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    bool decrypt,
    bool cbcMode,
    uint32_t keyBytes,
    uint64_t keyPhys,
    uint64_t ivPhys,
    uint64_t srcPhys,
    uint64_t dstPhys,
    uint32_t dataBytes);

bool SunxiCeBuildHashDesc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    uint32_t method,
    uint64_t srcPhys,
    uint32_t srcBytes,
    uint64_t digestPhys);

bool SunxiCeBuildHmacSha256Desc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    uint64_t keyPhys,
    uint32_t keyBytes,
    uint64_t srcPhys,
    uint32_t srcBytes,
    uint64_t digestPhys);

bool SunxiCeBuildSha256Desc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    uint64_t srcPhys,
    uint32_t srcBytes,
    uint64_t digestPhys);

bool SunxiCeBuildTrngDesc(
    SUNXI_CE_TASK_DESC *desc,
    uint32_t chanId,
    uint64_t dstPhys,
    uint32_t dstBytes);

/* Submit task descriptor to CE MMIO registers (enables flow IRQ and triggers TLR). */
void SunxiCeHwSubmit(const SUNXI_CE_HW_IO *io, uint32_t chanId, uint64_t descPhys, uint32_t tlrType);

/* Acknowledge flow interrupt and return per-flow error code (0 = no error). */
uint32_t SunxiCeHwAckFlow(const SUNXI_CE_HW_IO *io, uint32_t chanId);

/* Quiesce CE interrupts and clear status. */
void SunxiCeHwQuiesce(const SUNXI_CE_HW_IO *io);

#ifdef __cplusplus
}
#endif
