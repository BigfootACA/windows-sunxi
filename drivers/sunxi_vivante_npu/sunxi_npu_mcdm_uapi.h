/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_NPU_MCDM_UAPI_H
#define SUNXI_NPU_MCDM_UAPI_H

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
#else
#include <stdint.h>
#endif

/*
 * Shared MCDM KMD <-> D3D12 Compute-Only UMD <-> Windows ML / ORT EP protocol
 * for Allwinner A733 Vivante VIP9000 NPU (ACPI\RADXA920).
 */

#define SUNXI_NPU_UAPI_MAGIC          0x55504E53u /* 'SNPU' */
#define SUNXI_NPU_UAPI_VERSION        4u

/* Capabilities bitmask reported in SUNXI_NPU_ADAPTER_PRIVATE_DATA */
#define SUNXI_NPU_CAP_MCDM_GPUVA      (1u << 0)
#define SUNXI_NPU_CAP_VIP_FE_STREAM   (1u << 1)
#define SUNXI_NPU_CAP_NBG_GRAPH       (1u << 2)
#define SUNXI_NPU_CAP_DML_METACOMMAND (1u << 3)
#define SUNXI_NPU_CAP_WINML_ORT_EP    (1u << 4)
#define SUNXI_NPU_CAP_V83_GPUVA       (1u << 6) /* Internal PDMODE address space */
#define SUNXI_NPU_CAP_WIDE            (1u << 8)
#define SUNXI_NPU_CAP_TILE_BATCH      (1u << 9)
#define SUNXI_NPU_CAP_COMPACT_TILES   (1u << 10)
#define SUNXI_NPU_CAP_GPUVA_TILES     (1u << 11)
#define SUNXI_NPU_CAP_ORDERED_COPY    (1u << 12)
#define SUNXI_NPU_CAP_NBG_TENSORS     (1u << 13)
#define SUNXI_NPU_CAP_NBG_REUSE       (1u << 14)
#define SUNXI_NPU_CAP_CLOCK_STATUS    (1u << 15)
#define SUNXI_NPU_CAP_CLOCK_TRACE     (1u << 16)
#define SUNXI_NPU_CAP_FILTER_BANK     (1u << 17)
#define SUNXI_NPU_CAP_BANK_INPUTS     (1u << 18)
#define SUNXI_NPU_CAP_NBG_LARGE       (1u << 19)
#define SUNXI_NPU_CAP_HEALTH          (1u << 20)
#define SUNXI_NPU_CAP_MEMORY          (1u << 21)
#define SUNXI_NPU_CAP_ORDERED_FILL    (1u << 22)
#define SUNXI_NPU_CAP_FILTER_BANK_LARGE (1u << 23)
#define SUNXI_NPU_CAP_FILTER_BANK_DYN   (1u << 24)
#define SUNXI_NPU_CAP_POINTWISE_BANK    (1u << 25)
#define SUNXI_NPU_CAP_LARGE_3X3         (1u << 26)
#define SUNXI_NPU_CAP_PW_INT16_MULTI    (1u << 27)
#define SUNXI_NPU_CAP_CONV3X3_MULTI     (1u << 28)
#define SUNXI_NPU_CAP_QCONV3          (1u << 7)
#define SUNXI_NPU_CAP_FE_PING         (1u << 5) /* Kernel-generated event only */

/* Returned by DxgkDdiQueryAdapterInfo(DXGKQAITYPE_UMDRIVERPRIVATE) */
typedef struct _SUNXI_NPU_ADAPTER_PRIVATE_DATA {
    uint32_t Magic;
    uint32_t Version;
    uint32_t ChipId;
    uint32_t ChipRev;
    uint32_t CustomerId;
    uint32_t ProductId;
    uint32_t EcoId;
    uint32_t ChipDate;
    uint32_t Capabilities;
    uint32_t VirtualAddressBits;
    uint32_t NodeCount;
    uint32_t Reserved;
    uint64_t ReservedAddress;
    uint64_t DmaPoolBytes;
    uint64_t SharedSysMemBytes;
} SUNXI_NPU_ADAPTER_PRIVATE_DATA;

/* Allocation usage flags in SUNXI_NPU_ALLOC_PRIVATE_DATA */
#define SUNXI_NPU_ALLOC_FLAG_CPU_VISIBLE  (1u << 0)
#define SUNXI_NPU_ALLOC_FLAG_CMD_BUFFER   (1u << 1)
#define SUNXI_NPU_ALLOC_FLAG_TENSOR       (1u << 2)
#define SUNXI_NPU_ALLOC_FLAG_WEIGHT       (1u << 3)
#define SUNXI_NPU_ALLOC_FLAG_NBG_BINARY   (1u << 4)
#define SUNXI_NPU_ALLOC_FLAG_FENCE        (1u << 5)

typedef struct _SUNXI_NPU_ALLOC_PRIVATE_DATA {
    uint32_t Magic;
    uint32_t Version;
    uint32_t Flags;
    uint32_t Alignment;
    uint64_t SizeBytes;
} SUNXI_NPU_ALLOC_PRIVATE_DATA;

/* DMA command packet header submitted through MCDM SubmitCommandVirtual or Escape */
#define SUNXI_NPU_CMD_MAGIC           0x5043504Eu /* 'NPCP' */

typedef enum _SUNXI_NPU_CMD_OP {
    SunxiNpuCmdNop           = 0,
    SunxiNpuCmdPingFe        = 1,
    SunxiNpuCmdVipFeStream   = 2,
    SunxiNpuCmdNbgExecute    = 3,
    SunxiNpuCmdDmlConv       = 4,
    SunxiNpuCmdDmlGemm       = 5,
    SunxiNpuCmdDmlPool       = 6,
    SunxiNpuCmdDmlActivation = 7,
    SunxiNpuCmdDmlElementWise = 8,
    SunxiNpuCmdDmlNormalize  = 9,
    SunxiNpuCmdCopyBuffer    = 10, /* InputGpuVa, OutputGpuVa and DimW byte count only */
    SunxiNpuCmdFillBuffer    = 11 /* output VA, DimW bytes, Param1 period, DimN/C/H and Param0 pattern */
} SUNXI_NPU_CMD_OP;

typedef struct _SUNXI_NPU_CMD_PACKET {
    uint32_t Magic;
    uint32_t Op;           /* SUNXI_NPU_CMD_OP */
    uint32_t CmdDwords;    /* Vivante FE DWORDs immediately following this header */
    uint32_t Flags;       /* DmlConv, bit 11 capable adapters only: full H:W, zero for legacy */
    uint64_t InputGpuVa;
    uint64_t WeightGpuVa;
    uint64_t OutputGpuVa;
    uint64_t AuxGpuVa;
    uint32_t DimN;
    uint32_t DimC;
    uint32_t DimH;
    uint32_t DimW;
    uint32_t Param0;       /* e.g. kernel/stride/activation kind */
    uint32_t Param1;
} SUNXI_NPU_CMD_PACKET;

/* DxgkDdiEscape / D3DKMTEscape protocol */
#define SUNXI_NPU_ESCAPE_MAGIC        0x45504E53u /* 'SNPE' */

typedef enum _SUNXI_NPU_ESCAPE_OP {
    SunxiNpuEscQueryChip      = 1,
    SunxiNpuEscPingFe         = 2,
    SunxiNpuEscResetHw        = 3,
    SunxiNpuEscFaultDiag      = 4,
    SunxiNpuEscSubmitFeStream = 5,
    SunxiNpuEscSubmitNbg      = 6,
    SunxiNpuEscQueryStats     = 7,
    SunxiNpuEscQConv3         = 8,
    SunxiNpuEscWide           = 9,
    SunxiNpuEscRunNbg         = 10,
    SunxiNpuEscTileBatch      = 11,
    SunxiNpuEscCompactTiles   = 12,
    SunxiNpuEscNbgTensors     = 13,
    SunxiNpuEscNbgReuse       = 14,
    SunxiNpuEscClockStatus    = 15,
    SunxiNpuEscFilterBank     = 16,
    SunxiNpuEscHealth         = 17,
    SunxiNpuEscMemory         = 18,
    SunxiNpuEscFilterBankLarge = 19,
    SunxiNpuEscPointwiseBank   = 20
} SUNXI_NPU_ESCAPE_OP;

typedef struct _SUNXI_NPU_ESCAPE_HEADER {
    uint32_t Magic;
    uint32_t Version;
    uint32_t Op;           /* SUNXI_NPU_ESCAPE_OP */
    uint32_t Status;       /* NTSTATUS returned by KMD */
    uint32_t PayloadBytes; /* bytes following this header */
    uint32_t Reserved;
} SUNXI_NPU_ESCAPE_HEADER;

// Extended graph allocation diagnostics. No CPU or bus addresses.
typedef struct _SUNXI_NPU_MEMORY_INFO {
    uint64_t Uploads, ModelFailures, DmaFailures, SnapshotFailures;
    uint32_t FailedDmaBytes, BlockBytes, BlockCount, TableBytes;
    uint32_t Fallbacks, Reserved;
} SUNXI_NPU_MEMORY_INFO;

typedef struct _SUNXI_NPU_ESCAPE_MEMORY {
    SUNXI_NPU_ESCAPE_HEADER Header;
    SUNXI_NPU_MEMORY_INFO Info;
} SUNXI_NPU_ESCAPE_MEMORY;

// Read-only device lifetime counters. Recovery counts only repairs of
// failed escapes. MMU installation and normal D0 transitions are separate.
#define SUNXI_NPU_HEALTH_ONLINE       0x01u
#define SUNXI_NPU_HEALTH_D0           0x02u
#define SUNXI_NPU_HEALTH_FAULTED      0x04u
#define SUNXI_NPU_HEALTH_DMA          0x08u
#define SUNXI_NPU_HEALTH_VERIFY_BUILD 0x10u
typedef struct _SUNXI_NPU_ESCAPE_HEALTH {
    SUNXI_NPU_ESCAPE_HEADER Header;
    uint64_t Submitted, Completed, Faults;
    uint64_t Timeouts, BadWritebacks, Recovered, RecoveryFailed, BankFallbacks;
    uint32_t LastOp, LastFailure, LastRecovery, Flags;
    uint32_t Sequence, Reserved;
} SUNXI_NPU_ESCAPE_HEALTH;

// Read-only snapshot. Scale values are the last confirmed register ratios
// in units of 1/64 of the firmware clock, never measured frequency samples.
#define SUNXI_NPU_CLOCK_ELIGIBLE      0x01u
#define SUNXI_NPU_CLOCK_REGISTERED    0x02u
#define SUNXI_NPU_CLOCK_IDLE_REQUEST  0x04u
#define SUNXI_NPU_CLOCK_STABLE        0x08u
#define SUNXI_NPU_CLOCK_FIXED         0x10u
#define SUNXI_NPU_CLOCK_HELD          0x20u
#define SUNXI_NPU_CLOCK_SAW_F1        0x40u
#define SUNXI_NPU_CLOCK_SAW_F0        0x80u
#define SUNXI_NPU_CLOCK_BUSY_IDLE     0x100u
#define SUNXI_NPU_CLOCK_PEP           0x200u  /* IdleScale and RestoreScale report module Hz */
typedef struct _SUNXI_NPU_ESCAPE_CLOCK {
    SUNXI_NPU_ESCAPE_HEADER Header;
    uint32_t HandoffHz;
    uint32_t Scale;
    uint32_t Flags;
    uint32_t Reserved;
    uint64_t IdleCount;
    uint64_t RestoreCount;
    uint64_t Errors;
} SUNXI_NPU_ESCAPE_CLOCK;

// Optional longer ClockStatus response. All fields are from a single
// snapshot, including transitions shorter than a user-mode sampling period.
typedef struct _SUNXI_NPU_ESCAPE_CLOCK_TRACE {
    SUNXI_NPU_ESCAPE_CLOCK Status;
    uint32_t IdleScale;
    uint32_t RestoreScale;
    uint64_t LastIdle100ns;
    uint64_t SuspendCount;
    uint64_t ResumeCount;
} SUNXI_NPU_ESCAPE_CLOCK_TRACE;

// File, dense inputs and dense outputs are consecutive inline byte
// arrays following this header. No client pointers or physical addresses.
typedef struct _SUNXI_NPU_ESCAPE_GRAPH {
    SUNXI_NPU_ESCAPE_HEADER Header;
    uint32_t ModelBytes;
    uint32_t InputBytes;
    uint32_t OutputBytes;
    uint32_t EventId;
    uint32_t IrqStatus;
    uint32_t BytesWritten;
    uint32_t Sequence;
    uint32_t Reserved;
} SUNXI_NPU_ESCAPE_GRAPH;

// Opcode 14 only. Exactly one of ModelBytes and Generation is nonzero
// on input. A generation can be used only on the same KMT device after
// successful execution. Authorization is always checked by the KMD.
// NEED_MODEL is a pre-dispatch response with no execution or output.
#define SUNXI_NBG_REUSE_DONE       1u
#define SUNXI_NBG_REUSE_NEED_MODEL 2u
typedef struct _SUNXI_NPU_ESCAPE_REUSE {
    SUNXI_NPU_ESCAPE_GRAPH Graph;
    uint64_t RequestId;
    uint64_t Generation;
    uint32_t Reply;
    uint32_t Reserved;
} SUNXI_NPU_ESCAPE_REUSE;

typedef struct _SUNXI_NPU_ESCAPE_CHIP_INFO {
    SUNXI_NPU_ESCAPE_HEADER Header;
    uint32_t ChipId;
    uint32_t ChipRev;
    uint32_t CustomerId;
    uint32_t ProductId;
    uint32_t EcoId;
    uint32_t ChipDate;
    uint32_t IsIdle;
    uint32_t Capabilities;
    uint64_t JobsSubmitted;
    uint64_t JobsCompleted;
    uint64_t FaultCount;
} SUNXI_NPU_ESCAPE_CHIP_INFO;

typedef struct _SUNXI_NPU_ESCAPE_PING {
    SUNXI_NPU_ESCAPE_HEADER Header;
    uint32_t EventId;
    uint32_t IrqStatus;
    uint32_t FeDmaAddress;
    uint32_t Reserved;
} SUNXI_NPU_ESCAPE_PING;

typedef struct _SUNXI_NPU_ESCAPE_FAULT_DIAG {
    SUNXI_NPU_ESCAPE_HEADER Header;
    uint32_t AxiStatus;
    uint32_t MmuStatus;
    uint32_t MmuExcepAddr;
    uint32_t FeDmaAddress;
    uint32_t FeStatus;
    uint32_t LastIrqStatus;
} SUNXI_NPU_ESCAPE_FAULT_DIAG;

typedef struct _SUNXI_NPU_ESCAPE_SUBMIT_FE {
    SUNXI_NPU_ESCAPE_HEADER Header;
    uint32_t CmdDwords;    /* follows this struct */
    uint32_t EventId;      /* out */
    uint32_t IrqStatus;    /* out */
    uint32_t FeDmaAddress; /* out */
} SUNXI_NPU_ESCAPE_SUBMIT_FE;

/* NCHW, N=M=1, C=1..16, 3x3, unit stride, valid padding. No addresses cross the ABI.
 * ScaleBits is the binary32 bit pattern of x_scale*w_scale/y_scale.
 * BiasBits is a two's complement int32 in accumulator units. */
#define SUNXI_QCONV_MAX_SIDE 32u
#define SUNXI_QCONV_MAX_CHANNELS 16u
#define SUNXI_QCONV_MAX_INPUT 2048u
#define SUNXI_QCONV_MAX_WEIGHTS (9u * SUNXI_QCONV_MAX_CHANNELS)
#define SUNXI_QCONV_CHANNELS(op) (1u + (unsigned)(op)->ExtraChannels)
#define SUNXI_QCONV_MAX_OUTPUT ((SUNXI_QCONV_MAX_SIDE - 2u) * (SUNXI_QCONV_MAX_SIDE - 2u))
typedef struct _SUNXI_QCONV3 {
    uint32_t Width;
    uint32_t Height;
    uint32_t ScaleBits;
    uint32_t BiasBits;
    uint8_t InputZero;
    uint8_t FilterZero;
    uint8_t OutputZero;
    uint8_t ExtraChannels; /* depth minus one, zero for a single plane */
    uint8_t Filter[SUNXI_QCONV_MAX_WEIGHTS]; /* [C][3][3] */
    uint8_t Input[SUNXI_QCONV_MAX_INPUT];
} SUNXI_QCONV3;

typedef struct _SUNXI_NPU_ESCAPE_QCONV3 {
    SUNXI_NPU_ESCAPE_HEADER Header;
    SUNXI_QCONV3 Conv;
    uint32_t EventId;
    uint32_t IrqStatus;
    uint32_t BytesWritten;
    uint32_t Sequence;
    uint8_t Output[SUNXI_QCONV_MAX_OUTPUT];
} SUNXI_NPU_ESCAPE_QCONV3;

/* Additional escape, negotiated by capability. Keep the ABI v4 packet
 * and opcode 8 intact for installed clients. Both use the same arena. */
#define SUNXI_WIDE_CHANNELS 160u
#define SUNXI_WIDE_WEIGHTS (9u * SUNXI_WIDE_CHANNELS)
typedef struct _SUNXI_QCONV_WIDE {
    uint32_t Width;
    uint32_t Height;
    uint32_t ScaleBits;
    uint32_t BiasBits;
    uint8_t InputZero;
    uint8_t FilterZero;
    uint8_t OutputZero;
    uint8_t ExtraChannels; /* depth minus one, zero for a single plane */
    uint8_t Filter[SUNXI_WIDE_WEIGHTS]; /* [C][3][3] */
    uint8_t Input[SUNXI_QCONV_MAX_INPUT];
} SUNXI_QCONV_WIDE;

typedef struct _SUNXI_NPU_ESCAPE_WIDE {
    SUNXI_NPU_ESCAPE_HEADER Header;
    SUNXI_QCONV_WIDE Conv;
    uint32_t EventId;
    uint32_t IrqStatus;
    uint32_t BytesWritten;
    uint32_t Sequence;
    uint8_t Output[SUNXI_QCONV_MAX_OUTPUT];
} SUNXI_NPU_ESCAPE_WIDE;

// Tiles share one filter, bias, scale and geometry. The first tile uses
// the v4 wide layout. Only Count - 1 additional slots cross the boundary.
// All input and output offsets are implicit. No GPU addresses are accepted.
#define SUNXI_BATCH_MAX 8u
typedef struct _SUNXI_NPU_TILE_DATA {
    uint8_t Input[SUNXI_QCONV_MAX_INPUT];
    uint8_t Output[SUNXI_QCONV_MAX_OUTPUT];
} SUNXI_NPU_TILE_DATA;

typedef struct _SUNXI_NPU_ESCAPE_BATCH {
    SUNXI_NPU_ESCAPE_WIDE First;
    uint32_t Count;
    SUNXI_NPU_TILE_DATA Extra[SUNXI_BATCH_MAX - 1u];
} SUNXI_NPU_ESCAPE_BATCH;

static inline uint32_t SunxiBatchPacketBytes(uint32_t count)
{
    if (count < 2u || count > SUNXI_BATCH_MAX) return 0;
    return (uint32_t)(sizeof(SUNXI_NPU_ESCAPE_BATCH) -
                      (SUNXI_BATCH_MAX - count) * sizeof(SUNXI_NPU_TILE_DATA));
}

// Allow for the additional DMA rows required by short, single-plane
// V83 jobs. Each output begins at a separate, aligned 512 or 1024 byte slot.
static inline uint32_t SunxiTileLimit(uint32_t width, uint32_t height, uint32_t depth)
{
    if (width < 3u || width > SUNXI_QCONV_MAX_SIDE ||
        height < 3u || height > SUNXI_QCONV_MAX_SIDE ||
        !depth || depth > SUNXI_WIDE_CHANNELS ||
        width * height * depth > SUNXI_QCONV_MAX_INPUT) return 0;
    uint32_t rows = depth == 1 && height <= 6u ? 8u : height;
    return (width - 2u) * (rows - 2u) <= 512u ? SUNXI_BATCH_MAX : 4u;
}

static inline uint32_t SunxiBatchLimit(const SUNXI_QCONV_WIDE *op)
{
    return op ? SunxiTileLimit(op->Width, op->Height, SUNXI_QCONV_CHANNELS(op)) : 0u;
}

// Opcode 16. Independent=0 shares one set of tiles across all filters.
// Independent=1 requires bit 18 and supplies one set per filter.
// The payload is Filters OIHW byte strings followed by Tiles NCHW byte
// strings. Output replaces that payload in filter-major, tile-minor order.
// The sender supplies neither commands, strides nor hardware addresses.
#define SUNXI_BANK_FILTERS 8u
#define SUNXI_BANK_MAX_BYTES 65536u
#define SUNXI_BANK_NO_ARENA 1u
typedef struct _SUNXI_NPU_BANK {
    SUNXI_NPU_ESCAPE_HEADER Header;
    uint32_t Width, Height;
    uint8_t Depth, Filters, Tiles, InputZero;
    uint8_t OutputZero, Independent, Reserved[2];
    uint32_t Scale[SUNXI_BANK_FILTERS];
    uint32_t Bias[SUNXI_BANK_FILTERS];
    uint32_t EventId, IrqStatus, Sequence, BytesWritten;
    uint32_t Result, RequestId;
} SUNXI_NPU_BANK;

static inline uint32_t SunxiBankInputs(const SUNXI_NPU_BANK *p)
{
    return (p->Independent ? p->Filters : 1u) * p->Tiles;
}

static inline uint32_t SunxiBankBytes(const SUNXI_NPU_BANK *p)
{
    if (!p || p->Independent > 1u || !p->Tiles || p->Tiles > SUNXI_BATCH_MAX ||
        p->Filters < 2 || p->Filters > SUNXI_BANK_FILTERS ||
        !SunxiTileLimit(p->Width,p->Height,p->Depth)) return 0;
    const uint32_t src = p->Depth * (9u * p->Filters + p->Width * p->Height * SunxiBankInputs(p));
    const uint32_t dst = p->Filters * p->Tiles * (p->Width-2u) * (p->Height-2u);
    const uint32_t bytes = (uint32_t)sizeof(*p) + (((src > dst ? src : dst) + 3u) & ~3u);
    return bytes <= SUNXI_BANK_MAX_BYTES ? bytes : 0;
}

// Opcode 19 (requires bit 23; dynamic layout / Filters>=1 / >32 tiles / >256
// jobs requires bit 24). Extended filter bank up to 64 filters, 255 tiles,
// 768 jobs in a single hardware command buffer inside the existing 4 MiB graph
// arena's 256 KiB input + 256 KiB output transient window.
#define SUNXI_LARGE_BANK_FILTERS     64u
#define SUNXI_LARGE_BANK_TILES       250u
#define SUNXI_LARGE_BANK_JOBS        768u
#define SUNXI_LARGE_BANK_MAX_SIDE    66u
#define SUNXI_LARGE_BANK_MAX_INPUT   16384u
#define SUNXI_LARGE_BANK_MAX_BYTES   524288u
#define SUNXI_LARGE_BANK_INPUT_BYTES 0x40000u
#define SUNXI_LARGE_BANK_OUTPUT_BYTES 0x40000u
typedef struct _SUNXI_NPU_BANK_LARGE {
    SUNXI_NPU_ESCAPE_HEADER Header;
    uint32_t Width, Height;
    uint8_t Depth, Filters, Tiles, InputZero;
    uint8_t OutputZero, Independent, Reserved[2];
    uint32_t Scale[SUNXI_LARGE_BANK_FILTERS];
    uint32_t Bias[SUNXI_LARGE_BANK_FILTERS];
    uint32_t EventId, IrqStatus, Sequence, BytesWritten;
    uint32_t Result, RequestId;
} SUNXI_NPU_BANK_LARGE;

static inline uint32_t SunxiLargeBankInputs(const SUNXI_NPU_BANK_LARGE *p)
{
    return (uint32_t)(p->Independent ? p->Filters : 1u) * p->Tiles;
}

static inline uint32_t SunxiLargeBankCmdBytes(uint32_t jobs)
{
    return ((jobs * 24u + 128u) + 63u) & ~63u;
}

static inline uint32_t SunxiLargeBankDescBytes(uint32_t jobs)
{
    return (jobs * 192u + 63u) & ~63u;
}

static inline uint32_t SunxiLargeBankOutStride(const SUNXI_NPU_BANK_LARGE *p)
{
    const uint32_t hwRows = (p->Depth == 1u && p->Height <= 6u) ? 6u : (p->Height - 2u);
    return ((p->Width - 2u) * hwRows + 255u) & ~255u;
}

static inline uint32_t SunxiLargeBankBytes(const SUNXI_NPU_BANK_LARGE *p)
{
    if (!p || p->Independent > 1u || !p->Tiles || p->Tiles > SUNXI_LARGE_BANK_TILES ||
        !p->Filters || p->Filters > SUNXI_LARGE_BANK_FILTERS ||
        (uint32_t)p->Filters * p->Tiles > SUNXI_LARGE_BANK_JOBS ||
        p->Width < 3u || p->Width > SUNXI_LARGE_BANK_MAX_SIDE ||
        p->Height < 3u || p->Height > SUNXI_LARGE_BANK_MAX_SIDE ||
        !p->Depth || p->Depth > SUNXI_WIDE_CHANNELS ||
        p->Width * p->Height * p->Depth > SUNXI_LARGE_BANK_MAX_INPUT) return 0;
    const uint32_t jobs = (uint32_t)p->Filters * p->Tiles;
    const uint32_t cmdBytes = SunxiLargeBankCmdBytes(jobs);
    const uint32_t descBytes = SunxiLargeBankDescBytes(jobs);
    if (cmdBytes + descBytes >= SUNXI_LARGE_BANK_INPUT_BYTES) return 0;
    const uint32_t dataBudget = SUNXI_LARGE_BANK_INPUT_BYTES - cmdBytes - descBytes;
    const uint32_t inputs = SunxiLargeBankInputs(p);
    const uint32_t coeffPerFilter = (2u + ((9u * p->Depth + 7u) * 12u + 511u) / 512u) * 64u;
    const uint32_t padRows = (p->Depth == 1u && p->Height <= 6u) ? p->Width * (8u - p->Height) : 0u;
    const uint32_t tileStride = (p->Width * p->Height * p->Depth + padRows + 63u) & ~63u;
    if ((uint64_t)p->Filters * coeffPerFilter + (uint64_t)inputs * tileStride > dataBudget)
        return 0;
    const uint32_t outStride = SunxiLargeBankOutStride(p);
    if ((uint64_t)jobs * outStride > SUNXI_LARGE_BANK_OUTPUT_BYTES)
        return 0;
    const uint32_t src = p->Depth * (9u * p->Filters + p->Width * p->Height * inputs);
    const uint32_t dst = jobs * (p->Width - 2u) * (p->Height - 2u);
    const uint32_t bytes = (uint32_t)sizeof(*p) + (((src > dst ? src : dst) + 3u) & ~3u);
    return bytes <= SUNXI_LARGE_BANK_MAX_BYTES ? bytes : 0;
}

// Opcode 20 (requires bit 25). Native V83 1x1 pointwise convolution bank
// (kernel_xy_size=1, kernel_y_size=1) with direct NCHW input and output
// inside the existing 256 KiB input + 256 KiB output transient graph window.
// Tiles==0 or 1 runs 1 spatial tile; Tiles 2..250 runs multiple tiles across
// the same Filters filters (Filters * Tiles <= SUNXI_LARGE_BANK_JOBS).
#define SUNXI_PW_BANK_FILTERS      240u
#define SUNXI_PW_BANK_TILES        250u
#define SUNXI_PW_BANK_MAX_DEPTH    1440u
#define SUNXI_PW_BANK_MAX_SIDE     64u
#define SUNXI_PW_BANK_MAX_PIXELS   4096u
#define SUNXI_PW_BANK_MAX_BYTES    524288u
#define SUNXI_PW_BANK_FLAG_INT16_MULTI 0x01u
#define SUNXI_PW_BANK_FLAG_K3X3        0x02u
#define SUNXI_PW_BANK_FLAG_DEPTHWISE   0x04u
#define SUNXI_PW_BANK_FLAG_STRIDE2     0x08u
#define SUNXI_PW_BANK_FLAGS_MASK       0x0fu
#define SUNXI_PW_BANK_3X3_MAX_W        256u
#define SUNXI_PW_BANK_3X3_MAX_H        128u
typedef struct _SUNXI_NPU_PW_BANK {
    SUNXI_NPU_ESCAPE_HEADER Header;
    uint16_t Width, Height;
    uint16_t Depth;
    uint8_t Filters, InputZero;
    uint8_t OutputZero, Tiles, Flags, Reserved;
    uint32_t Scale[SUNXI_PW_BANK_FILTERS];
    uint32_t Bias[SUNXI_PW_BANK_FILTERS];
    uint32_t EventId, IrqStatus, Sequence, BytesWritten;
    uint32_t Result, RequestId;
} SUNXI_NPU_PW_BANK;

static inline uint32_t SunxiPwBankTiles(const SUNXI_NPU_PW_BANK *p)
{
    return (p && p->Tiles) ? (uint32_t)p->Tiles : 1u;
}

static inline uint32_t SunxiPwBankOutW(const SUNXI_NPU_PW_BANK *p)
{
    if (!(p->Flags & SUNXI_PW_BANK_FLAG_K3X3)) return p->Width;
    const uint32_t pre = p->Width >= 2u ? (uint32_t)p->Width - 2u : 0u;
    return (p->Flags & SUNXI_PW_BANK_FLAG_STRIDE2) ? (pre >> 1) : pre;
}

static inline uint32_t SunxiPwBankOutH(const SUNXI_NPU_PW_BANK *p)
{
    if (!(p->Flags & SUNXI_PW_BANK_FLAG_K3X3)) return p->Height;
    const uint32_t pre = p->Height >= 2u ? (uint32_t)p->Height - 2u : 0u;
    return (p->Flags & SUNXI_PW_BANK_FLAG_STRIDE2) ? (pre >> 1) : pre;
}

static inline uint32_t SunxiPwBankOutStride(const SUNXI_NPU_PW_BANK *p)
{
    return ((uint32_t)p->Width * p->Height + 255u) & ~255u;
}

static inline uint32_t SunxiPwBankBytes(const SUNXI_NPU_PW_BANK *p)
{
    if (!p || !p->Filters || p->Filters > SUNXI_PW_BANK_FILTERS ||
        (p->Flags & ~SUNXI_PW_BANK_FLAGS_MASK) != 0u ||
        p->Reserved != 0u) return 0;
    const uint32_t tiles = SunxiPwBankTiles(p);
    if (p->Flags & SUNXI_PW_BANK_FLAG_K3X3) {
        if (!(p->Flags & SUNXI_PW_BANK_FLAG_INT16_MULTI) || tiles != 1u) return 0;
        const bool dw = (p->Flags & SUNXI_PW_BANK_FLAG_DEPTHWISE) != 0u;
        const bool s2 = (p->Flags & SUNXI_PW_BANK_FLAG_STRIDE2) != 0u;
        if (dw) {
            if (p->Depth != 1u) return 0;
        } else {
            if (!p->Depth || p->Depth > SUNXI_WIDE_CHANNELS) return 0;
        }
        if (p->Width < 3u || p->Width > SUNXI_PW_BANK_3X3_MAX_W ||
            p->Height < 3u || p->Height > SUNXI_PW_BANK_3X3_MAX_H) return 0;
        const uint32_t preW = (uint32_t)p->Width - 2u;
        const uint32_t preH = (uint32_t)p->Height - 2u;
        if (s2 && ((preW & 1u) || (preH & 1u) || preW < 2u || preH < 2u)) return 0;
        const uint32_t inPixels = (uint32_t)p->Width * p->Height;
        if (inPixels > 65535u) return 0;
        const uint32_t outW = s2 ? (preW >> 1) : preW;
        const uint32_t outH = s2 ? (preH >> 1) : preH;
        const uint32_t outPixels = outW * outH;
        if (!outPixels || outPixels * 2u > 65535u) return 0;
        const uint32_t cmdBytes = SunxiLargeBankCmdBytes(1u);
        const uint32_t descBytes = SunxiLargeBankDescBytes(1u);
        const uint32_t dataBudget = SUNXI_LARGE_BANK_INPUT_BYTES - cmdBytes - descBytes;
        const uint32_t taps = 9u * (uint32_t)p->Depth;
        const uint32_t maxCoreKernels = ((uint32_t)p->Filters + 7u) / 8u;
        const uint32_t maxCoreBits = (2u + maxCoreKernels * taps + 5u) * 12u;
        const uint32_t nCores = p->Filters < 8u ? (uint32_t)p->Filters : 8u;
        const uint32_t coeffMax = 64u + nCores * ((maxCoreBits + 511u) / 512u) * 64u +
                                  (((uint32_t)p->Filters * 4u + 63u) / 64u) * 64u + 256u;
        const uint32_t inChannels = dw ? (uint32_t)p->Filters : (uint32_t)p->Depth;
        const uint32_t inBytes = inChannels * inPixels;
        const uint32_t tileStride = (inBytes + 63u) & ~63u;
        if ((uint64_t)coeffMax + (uint64_t)tileStride > dataBudget) return 0;
        const uint64_t outTotal = (uint64_t)p->Filters * outPixels * 2u;
        if (outTotal > SUNXI_LARGE_BANK_OUTPUT_BYTES) return 0;
        const uint32_t src = (uint32_t)p->Filters * taps + inBytes;
        const uint32_t dst = (uint32_t)outTotal;
        const uint32_t bytes = (uint32_t)sizeof(*p) + (((src > dst ? src : dst) + 3u) & ~3u);
        return bytes <= SUNXI_PW_BANK_MAX_BYTES ? bytes : 0;
    }
    if ((p->Flags & (SUNXI_PW_BANK_FLAG_DEPTHWISE | SUNXI_PW_BANK_FLAG_STRIDE2)) != 0u) return 0;
    if (!p->Width || p->Width > SUNXI_PW_BANK_MAX_SIDE ||
        !p->Height || p->Height > SUNXI_PW_BANK_MAX_SIDE ||
        (uint32_t)p->Width * p->Height > SUNXI_PW_BANK_MAX_PIXELS ||
        p->Depth < 2u || p->Depth > SUNXI_PW_BANK_MAX_DEPTH) return 0;
    const uint32_t blocks = ((uint32_t)p->Depth + 8u) / 9u;
    const uint32_t pixels = (uint32_t)p->Width * p->Height;
    const uint32_t tileStride = (pixels * p->Depth + 63u) & ~63u;
    if (p->Flags & SUNXI_PW_BANK_FLAG_INT16_MULTI) {
        if (tiles != 1u) return 0;
        const uint32_t cmdBytes = SunxiLargeBankCmdBytes(1u);
        const uint32_t descBytes = SunxiLargeBankDescBytes(1u);
        const uint32_t dataBudget = SUNXI_LARGE_BANK_INPUT_BYTES - cmdBytes - descBytes;
        const uint32_t maxCoreKernels = ((uint32_t)p->Filters + 7u) / 8u;
        const uint32_t maxCoreBits = (2u + maxCoreKernels * 9u * blocks + 5u) * 12u;
        const uint32_t nCores = p->Filters < 8u ? (uint32_t)p->Filters : 8u;
        const uint32_t coeffMax = 64u + nCores * ((maxCoreBits + 511u) / 512u) * 64u +
                                  (((uint32_t)p->Filters * 4u + 63u) / 64u) * 64u + 256u;
        if ((uint64_t)coeffMax + (uint64_t)tileStride > dataBudget) return 0;
        const uint64_t outTotal = (uint64_t)p->Filters * pixels * 2u;
        if (outTotal > SUNXI_LARGE_BANK_OUTPUT_BYTES) return 0;
        const uint32_t src = (uint32_t)p->Filters * p->Depth + pixels * p->Depth;
        const uint32_t dst = (uint32_t)outTotal;
        const uint32_t bytes = (uint32_t)sizeof(*p) + (((src > dst ? src : dst) + 3u) & ~3u);
        return bytes <= SUNXI_PW_BANK_MAX_BYTES ? bytes : 0;
    }
    if (tiles > SUNXI_PW_BANK_TILES) return 0;
    const uint32_t jobs = (uint32_t)p->Filters * tiles;
    if (jobs > SUNXI_LARGE_BANK_JOBS) return 0;
    const uint32_t cmdBytes = SunxiLargeBankCmdBytes(jobs);
    const uint32_t descBytes = SunxiLargeBankDescBytes(jobs);
    if (cmdBytes + descBytes >= SUNXI_LARGE_BANK_INPUT_BYTES) return 0;
    const uint32_t dataBudget = SUNXI_LARGE_BANK_INPUT_BYTES - cmdBytes - descBytes;
    const uint32_t coeffPerFilter = (2u + ((9u * blocks + 7u) * 12u + 511u) / 512u) * 64u;
    if ((uint64_t)p->Filters * coeffPerFilter + (uint64_t)tiles * tileStride > dataBudget) return 0;
    const uint32_t outStride = SunxiPwBankOutStride(p);
    if ((uint64_t)jobs * outStride > SUNXI_LARGE_BANK_OUTPUT_BYTES) return 0;
    const uint32_t src = (uint32_t)p->Filters * p->Depth + tiles * pixels * p->Depth;
    const uint32_t dst = jobs * pixels;
    const uint32_t bytes = (uint32_t)sizeof(*p) + (((src > dst ? src : dst) + 3u) & ~3u);
    return bytes <= SUNXI_PW_BANK_MAX_BYTES ? bytes : 0;
}

// Opcode 12. The prefix is followed by the active filter bytes and dense
// tile inputs, padded once to a DWORD. On success the same storage starts
// with the concatenated outputs. The sender never supplies offsets.
typedef struct _SUNXI_NPU_COMPACT {
    SUNXI_NPU_ESCAPE_HEADER Header;
    uint32_t Count;
    uint32_t Width;
    uint32_t Height;
    uint32_t ScaleBits;
    uint32_t BiasBits;
    uint8_t InputZero;
    uint8_t FilterZero;
    uint8_t OutputZero;
    uint8_t ExtraChannels;
    uint32_t EventId;
    uint32_t IrqStatus;
    uint32_t BytesWritten;
    uint32_t Sequence;
    // Echoed per call. A response from another request with identical
    // tensor geometry must not be accepted as the current operation.
    uint64_t RequestId;
} SUNXI_NPU_COMPACT;

#define SUNXI_COMPACT_PAYLOAD_MAX (SUNXI_WIDE_WEIGHTS + SUNXI_BATCH_MAX * SUNXI_QCONV_MAX_INPUT)

// Private D3D12 metacommand ABI used by the DirectML descriptor bridge.
typedef struct _SUNXI_QCONV_CREATE {
    // Low three bytes of ZeroPoints are X, W, Y. Remaining fields encode
    // depth per group [24..31], outputs [32..42], groups [43..53] and
    // images [54..59], each minus one. Bits 60..63 must be zero.
    uint64_t Width, Height, ScaleBits, ZeroPoints;
} SUNXI_QCONV_CREATE;

typedef struct _SUNXI_QCONV_EXECUTE {
    uint64_t Input, Filter, Bias, Output;
} SUNXI_QCONV_EXECUTE;
/* {41B25F41-01A0-4E38-9F53-53554E584901} SUNXI_DML_MC_CONVOLUTION */
#define SUNXI_DML_MC_CONV_GUID_INIT \
    { 0x41b25f41, 0x01a0, 0x4e38, { 0x9f, 0x53, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x01 } }
/* {41B25F41-01A0-4E38-9F53-53554E584902} SUNXI_DML_MC_GEMM */
#define SUNXI_DML_MC_GEMM_GUID_INIT \
    { 0x41b25f41, 0x01a0, 0x4e38, { 0x9f, 0x53, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x02 } }
/* {41B25F41-01A0-4E38-9F53-53554E584903} SUNXI_DML_MC_POOLING */
#define SUNXI_DML_MC_POOL_GUID_INIT \
    { 0x41b25f41, 0x01a0, 0x4e38, { 0x9f, 0x53, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x03 } }
/* {41B25F41-01A0-4E38-9F53-53554E584904} SUNXI_DML_MC_ACTIVATION */
#define SUNXI_DML_MC_ACT_GUID_INIT \
    { 0x41b25f41, 0x01a0, 0x4e38, { 0x9f, 0x53, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x04 } }
/* {41B25F41-01A0-4E38-9F53-53554E584905} SUNXI_DML_MC_NORMALIZATION */
#define SUNXI_DML_MC_NORM_GUID_INIT \
    { 0x41b25f41, 0x01a0, 0x4e38, { 0x9f, 0x53, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x05 } }
/* {41B25F41-01A0-4E38-9F53-53554E584906} SUNXI_DML_MC_NBG_GRAPH */
#define SUNXI_DML_MC_NBG_GUID_INIT \
    { 0x41b25f41, 0x01a0, 0x4e38, { 0x9f, 0x53, 0x53, 0x55, 0x4e, 0x58, 0x49, 0x06 } }

#endif /* SUNXI_NPU_MCDM_UAPI_H */
