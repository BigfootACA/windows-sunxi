/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "npu_hw.h"
#include "sunxi_npu_mcdm_uapi.h"

/* The private arena is outside the segment exposed to the video memory manager.
 * 0..16 MiB is reserved by the SRAM remapper. The remaining mapped pages
 * contain only the current serialized transaction, with one writable output. */
#define VIP_ARENA_BYTES  0x10000u
#define VIP_ROOT_OFFSET  0x0000u
#define VIP_SRAM_OFFSET  0x1000u
#define VIP_STLB_OFFSET  0x4000u
#define VIP_CMD_OFFSET   0x8000u
#define VIP_DESC_OFFSET  0x9000u
#define VIP_COEF_OFFSET  0xa000u
#define VIP_INPUT_OFFSET 0xb000u
#define VIP_OUT_OFFSET   0xc000u
#define VIP_EXTRA_OFFSET 0xd000u
#define VIP_CMD_VA       0x01000000u
#define VIP_VA(offset)   (VIP_CMD_VA + ((offset) - VIP_CMD_OFFSET))

// Lives in nonpaged, cacheable memory and is serialized by the adapter's
// hardware lock. The mapping is private to VIP. Clear Count whenever the
// arena or its MMU is reinitialized.
typedef struct _VIP_COEFF_CACHE {
    uint32_t Count;
    int WeightSum; // sum of signed coefficient bytes
    uint8_t BiasBlock; // 64-byte index in Encoded and the private DMA page
    uint8_t Filter[SUNXI_WIDE_WEIGHTS];
    uint32_t Encoded[(VIP_INPUT_OFFSET - VIP_COEF_OFFSET) / sizeof(uint32_t)];
} VIP_COEFF_CACHE;

uint32_t Vip83PrepareBatch(void *arena, const SUNXI_NPU_ESCAPE_BATCH *batch, uint32_t bytes,
                           uint32_t eventId, uint8_t poison, VIP_COEFF_CACHE *cache);
bool Vip83ReadBatch(const void *arena, SUNXI_NPU_ESCAPE_BATCH *batch, uint32_t bytes, bool verify);
uint32_t Vip83PrepareCached(void *arena, const SUNXI_QCONV_WIDE *conv, uint32_t eventId,
                            uint8_t poison, VIP_COEFF_CACHE *cache);
// The graph input and output windows are scratch between graph jobs.
// The command page, immutable graph image and MMU mappings stay separate.
bool Vip83StageBank(void *graph, const SUNXI_NPU_BANK *p, const uint8_t *payload,
                    SUNXI_QCONV_WIDE *tmp, uint32_t *encoded);
uint32_t Vip83LaunchBank(void *arena, void *graph, const SUNXI_NPU_BANK *p, uint32_t eventId, uint8_t poison);
bool Vip83ReadResult(const volatile uint8_t *src, uint8_t *dst, unsigned n, bool verify);
bool Vip83ReadBank(const void *graph, const SUNXI_NPU_BANK *p, uint8_t *saved, bool verify);
// KMD-owned cache of encoded V83 coefficient streams (serialized by HwLock).
// Exact raw weight comparison guarantees zero hash-collision risk while avoiding
// repeated Huffman encoding of constant model filters across strips and runs.
#define VIP_COEFF_BANK_SLOTS      32768u
#define VIP_COEFF_MULTI_SLOTS     1024u
#define VIP_COEFF_BANK_RAW_BYTES  (6u * 1024u * 1024u)
#define VIP_COEFF_BANK_ENC_BYTES  (10u * 1024u * 1024u)
typedef struct _VIP_BANK_COEFF_ENTRY {
    uint64_t Hash;
    uint32_t RawOff;
    uint32_t EncOff;
    int      WeightSum;
    uint16_t RawBytes;
    uint16_t EncBytes;
    uint8_t  BiasBlock;
    uint8_t  Is1x1;
    uint8_t  Valid;
    uint8_t  Pad;
} VIP_BANK_COEFF_ENTRY;

typedef struct _VIP_BANK_MULTI_ENTRY {
    uint64_t Hash;
    uint32_t RawOff;
    uint32_t EncOff;
    uint32_t RawBytes;
    uint32_t EncBytes;
    uint16_t Taps;
    uint8_t  Filters;
    uint8_t  GroupSize;
    uint8_t  InputZero;
    uint8_t  Depthwise;
    uint8_t  Valid;
    uint8_t  Pad;
} VIP_BANK_MULTI_ENTRY;

typedef struct _VIP_BANK_COEFF_CACHE {
    uint32_t RawUsed;
    uint32_t EncUsed;
    uint32_t Entries;
    uint32_t MultiEntries;
    VIP_BANK_COEFF_ENTRY Table[VIP_COEFF_BANK_SLOTS];
    VIP_BANK_MULTI_ENTRY MultiTable[VIP_COEFF_MULTI_SLOTS];
    uint8_t RawPool[VIP_COEFF_BANK_RAW_BYTES];
    uint8_t EncPool[VIP_COEFF_BANK_ENC_BYTES];
} VIP_BANK_COEFF_CACHE;

#define VIP_LARGE_BANK_CMD   VIP_NBG_INPUT
uint32_t Vip83StageBankLarge(void *graph, const SUNXI_NPU_BANK_LARGE *p, const uint8_t *payload,
                             SUNXI_QCONV_WIDE *tmp, uint32_t *encoded, VIP_BANK_COEFF_CACHE *cache);
uint32_t Vip83LaunchBankLarge(void *graph, uint32_t *cmdScratch, const SUNXI_NPU_BANK_LARGE *p, uint32_t eventId, uint8_t poison);
bool Vip83ReadBankLarge(const void *graph, const SUNXI_NPU_BANK_LARGE *p, uint8_t *saved, bool verify);
uint32_t Vip83StagePwBank(void *graph, const SUNXI_NPU_PW_BANK *p, const uint8_t *payload,
                          uint32_t *encoded, VIP_BANK_COEFF_CACHE *cache);
uint32_t Vip83LaunchPwBank(void *graph, uint32_t *cmdScratch, const SUNXI_NPU_PW_BANK *p, uint32_t eventId, uint8_t poison);
bool Vip83ReadPwBank(const void *graph, const SUNXI_NPU_PW_BANK *p, uint8_t *saved, bool verify);
bool Vip83Identity(const SUNXI_NPU_CHIP_INFO *chip);
bool Vip83BuildTables(void *arena, uint64_t bus);
bool Vip83Idle(const SUNXI_NPU_HW_IO *io);
bool Vip83Enable(const SUNXI_NPU_HW_IO *io, uint64_t bus);
bool Vip83MapGraph(void *arena, uint64_t bus);
struct VIP_LARGE_MAP;
bool Vip83MapLarge(void *arena, const struct VIP_LARGE_MAP *map);
uint32_t Vip83FinishGraph(void *graph, uint32_t bytes, uint32_t eventId);
uint32_t Vip83PrepareInit(void *arena, uint32_t eventId);
uint32_t Vip83OutputBytes(const SUNXI_QCONV_WIDE *conv);
uint32_t Vip83OutputBytesLarge(const SUNXI_QCONV_WIDE *conv);
uint32_t Vip83Prepare(void *arena, const SUNXI_QCONV_WIDE *conv, uint32_t eventId, uint8_t poison);
