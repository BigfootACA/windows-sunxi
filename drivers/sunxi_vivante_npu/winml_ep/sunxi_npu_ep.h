/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_NPU_EP_H
#define SUNXI_NPU_EP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../sunxi_npu_mcdm_uapi.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && defined(SUNXI_NPU_EP_BUILD_DLL)
#define SUNXI_EP_API __declspec(dllexport)
#elif defined(_WIN32) && !defined(SUNXI_NPU_EP_STATIC)
#define SUNXI_EP_API __declspec(dllimport)
#else
#define SUNXI_EP_API
#endif

#define SUNXI_NPU_EP_NAME        "SunxiVivanteNpuExecutionProvider"
#define SUNXI_NPU_EP_VENDOR      "ClassFun"
#define SUNXI_NPU_EP_API_VERSION 2u

/* Classifier vocabulary. SupportedOpMask reports hardware execution separately. */
#define SUNXI_EP_UNSUPPORTED (-8)
typedef enum _SUNXI_EP_OP_KIND {
    SunxiEpOpUnsupported = 0,
    SunxiEpOpConv2d      = 1,
    SunxiEpOpGemm        = 2,
    SunxiEpOpMatMul      = 3,
    SunxiEpOpMaxPool2d   = 4,
    SunxiEpOpAvgPool2d   = 5,
    SunxiEpOpRelu        = 6,
    SunxiEpOpClip        = 7,
    SunxiEpOpAdd         = 8,
    SunxiEpOpMul         = 9,
    SunxiEpOpBatchNorm   = 10,
    SunxiEpOpQuantize    = 11,
    SunxiEpOpDequantize  = 12,
    SunxiEpOpQLinearConv = 14,
    SunxiEpOpSub         = 15,
    SunxiEpOpVipNbg      = 13 /* com.verisilicon::NbgNode / com.sunxi::Vip9000Nbg */
} SUNXI_EP_OP_KIND;

typedef enum _SUNXI_EP_DTYPE {
    SunxiEpDtypeFp32 = 1,
    SunxiEpDtypeFp16 = 2,
    SunxiEpDtypeInt8 = 3,
    SunxiEpDtypeUint8 = 4
} SUNXI_EP_DTYPE;

typedef struct _SUNXI_EP_NODE_DESC {
    const char    *OpType;
    const char    *Domain;
    SUNXI_EP_DTYPE DataType;
    uint32_t       InputCount;
    uint32_t       OutputCount;
} SUNXI_EP_NODE_DESC;

typedef struct _SUNXI_EP_CONV2D_PARAMS {
    uint32_t N, CIn, HIn, WIn;
    uint32_t COut, KH, KW;
    uint32_t StrideH, StrideW;
    uint32_t PadH, PadW;
    bool     FuseRelu;
} SUNXI_EP_CONV2D_PARAMS;

typedef struct _SUNXI_EP_GEMM_PARAMS {
    uint32_t M, N, K;
    float    Alpha;
    float    Beta;
    bool     TransA;
    bool     TransB;
    bool     FuseRelu;
} SUNXI_EP_GEMM_PARAMS;

typedef struct _SUNXI_EP_POOL2D_PARAMS {
    uint32_t N, C, HIn, WIn;
    uint32_t KH, KW;
    uint32_t StrideH, StrideW;
    uint32_t PadH, PadW;
    bool     IsMaxPool;
} SUNXI_EP_POOL2D_PARAMS;

/* Vivante NBG (Network Binary Graph) header validator (magic "VPMN") */
#define SUNXI_NBG_MAGIC 0x4E4D5056u /* 'VPMN' */

typedef struct _SUNXI_NBG_INFO {
    uint32_t Version;
    uint32_t HardwareTarget;
    uint32_t InputCount;
    uint32_t OutputCount;
    uint32_t TotalBytes;
} SUNXI_NBG_INFO;

// One VPMN tensor table entry in file dimension order. DataType and
// Quantization use the original VIPLite codes. Bytes excludes DMA padding.
typedef struct _SUNXI_NBG_TENSOR_INFO {
    uint32_t Rank, Dimensions[6], Format, DataType, Quantization;
    int32_t FixedPoint;
    float Scale;
    int32_t ZeroPoint;
    uint32_t Bytes;
    char Name[65];
} SUNXI_NBG_TENSOR_INFO;

typedef struct _SUNXI_NBG_INPUT {
    const void *Data;
    size_t Bytes;
} SUNXI_NBG_INPUT;
typedef struct _SUNXI_NBG_OUTPUT {
    void *Data;
    size_t Bytes;
} SUNXI_NBG_OUTPUT;

SUNXI_EP_API bool SunxiEpGetNbgTensorInfo(const uint8_t *blob, size_t bytes,
    uint32_t output, uint32_t index, SUNXI_NBG_TENSOR_INFO *tensor);

/* Core portable partitioner, NBG parser, and verified tensor execution kernels */
SUNXI_EP_API SUNXI_EP_OP_KIND SunxiEpClassifyNode(const SUNXI_EP_NODE_DESC *node);
SUNXI_EP_API bool SunxiEpParseNbgHeader(const uint8_t *blob, size_t bytes, SUNXI_NBG_INFO *outInfo);

SUNXI_EP_API bool SunxiEpExecConv2dFp32(
    const SUNXI_EP_CONV2D_PARAMS *p,
    const float *input,
    const float *weights,
    const float *bias,
    float *output);

SUNXI_EP_API bool SunxiEpExecGemmFp32(
    const SUNXI_EP_GEMM_PARAMS *p,
    const float *a,
    const float *b,
    const float *c,
    float *y);

SUNXI_EP_API bool SunxiEpExecPool2dFp32(
    const SUNXI_EP_POOL2D_PARAMS *p,
    const float *input,
    float *output);

SUNXI_EP_API void SunxiEpExecReluFp32(const float *in, float *out, size_t count);
SUNXI_EP_API void SunxiEpExecAddFp32(const float *a, const float *b, float *out, size_t count);
SUNXI_EP_API void SunxiEpExecMulFp32(const float *a, const float *b, float *out, size_t count);

/* Windows MCDM D3DKMT + Windows ML EP runtime API (implemented in sunxi_npu_ep.cpp) */
typedef struct _SUNXI_NPU_EP_HANDLE *SUNXI_NPU_EP_HANDLE;

typedef struct _SUNXI_NPU_EP_DEVICE_INFO {
    uint32_t AdapterLuidLow;
    int32_t  AdapterLuidHigh;
    uint32_t ChipId;
    uint32_t ChipRev;
    uint32_t ProductId;
    uint32_t CustomerId;
    uint32_t Capabilities;
    uint32_t IsIdle;
    uint64_t JobsSubmitted;
    uint64_t JobsCompleted;
    uint64_t FaultCount;
} SUNXI_NPU_EP_DEVICE_INFO;

typedef struct _SUNXI_NPU_EP_PLUGIN_INFO {
    uint32_t    ApiVersion;
    const char *EpName;
    const char *VendorName;
    uint32_t    SupportedOpMask;
    bool        McdmAvailable;
} SUNXI_NPU_EP_PLUGIN_INFO;

SUNXI_EP_API bool SunxiNpuEpGetPluginInfo(SUNXI_NPU_EP_PLUGIN_INFO *outInfo);
// Without an identifier an ambiguous adapter set fails closed.
SUNXI_EP_API int  SunxiNpuEpOpen(SUNXI_NPU_EP_HANDLE *outHandle);
SUNXI_EP_API int  SunxiNpuEpOpenByLuid(uint64_t luid, SUNXI_NPU_EP_HANDLE *outHandle);
SUNXI_EP_API void SunxiNpuEpClose(SUNXI_NPU_EP_HANDLE handle);
SUNXI_EP_API int  SunxiNpuEpQueryDeviceInfo(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_EP_DEVICE_INFO *outInfo);
SUNXI_EP_API int  SunxiNpuEpPingHardware(SUNXI_NPU_EP_HANDLE handle, uint32_t *outEventId, uint32_t *outIrqStatus);
/* Keep earlier binaries from passing a shorter v3 packet to this entry point. */
#define SunxiNpuEpRunQConv3 SunxiNpuEpRunQConv3V4
SUNXI_EP_API int SunxiNpuEpRunQConv3(SUNXI_NPU_EP_HANDLE handle, const SUNXI_QCONV3 *conv,
    uint8_t *output, size_t capacity, uint32_t *sequence);
SUNXI_EP_API int SunxiNpuEpRunWide(SUNXI_NPU_EP_HANDLE handle, const SUNXI_QCONV_WIDE *conv,
    uint8_t *output, size_t capacity, uint32_t *sequence);
SUNXI_EP_API int SunxiNpuEpQueryClock(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_ESCAPE_CLOCK *out);
SUNXI_EP_API int SunxiNpuEpQueryClockTrace(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_ESCAPE_CLOCK_TRACE *out);
SUNXI_EP_API int SunxiNpuEpQueryMemory(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_MEMORY_INFO *out);
SUNXI_EP_API int SunxiNpuEpQueryHealth(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_ESCAPE_HEALTH *out);
SUNXI_EP_API int SunxiNpuEpQueryFault(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_ESCAPE_FAULT_DIAG *out);
SUNXI_EP_API int  SunxiNpuEpSubmitFeStream(SUNXI_NPU_EP_HANDLE handle, const uint32_t *cmdDwords, uint32_t dwordCount, uint32_t *outEventId);
// Per-open graph escape statistics. Bytes count KMT private packet
// lengths, including headers, model bytes and both tensor directions.
typedef struct _SUNXI_NPU_NBG_STATS {
    uint64_t Uploads, References, Hits, Misses, PacketBytes;
} SUNXI_NPU_NBG_STATS;
SUNXI_EP_API int SunxiNpuEpQueryGraphStats(SUNXI_NPU_EP_HANDLE handle, SUNXI_NPU_NBG_STATS *stats);

// Supply one dense input and output in the original NBG tensor encodings.
SUNXI_EP_API int SunxiNpuEpRunNbg(SUNXI_NPU_EP_HANDLE handle,
    const uint8_t *model, size_t modelBytes, const void *input, size_t inputBytes,
    void *output, size_t outputBytes, uint32_t *sequence);
// Bind all ports in file order. Each output must have its own exact-size
// buffer. No output buffer is modified until the full graph succeeds.
SUNXI_EP_API int SunxiNpuEpRunNbgTensors(SUNXI_NPU_EP_HANDLE handle,
    const uint8_t *model, size_t modelBytes, const SUNXI_NBG_INPUT *inputs, uint32_t inputCount,
    const SUNXI_NBG_OUTPUT *outputs, uint32_t outputCount, uint32_t *sequence);
SUNXI_EP_API int  SunxiNpuEpSubmitNbg(SUNXI_NPU_EP_HANDLE handle, const uint8_t *nbgBlob, size_t nbgBytes, uint32_t *outEventId);
/* NCHW and OIHW binary16 bit patterns. A device is required. */
SUNXI_EP_API int SunxiNpuEpRunConv2dFp16(SUNXI_NPU_EP_HANDLE handle,
    const SUNXI_EP_CONV2D_PARAMS *params, const uint16_t *input, const uint16_t *weights,
    const uint16_t *bias, uint16_t *output);

/* A null handle explicitly selects the portable reference implementation.
   An open device must execute on that device or return an error. */
SUNXI_EP_API int  SunxiNpuEpRunConv2dFp32(
    SUNXI_NPU_EP_HANDLE handle,
    const SUNXI_EP_CONV2D_PARAMS *params,
    const float *input,
    const float *weights,
    const float *bias,
    float *output);
SUNXI_EP_API int  SunxiNpuEpRunGemmFp32(
    SUNXI_NPU_EP_HANDLE handle,
    const SUNXI_EP_GEMM_PARAMS *params,
    const float *a,
    const float *b,
    const float *c,
    float *y);

/* C entry points use the ORT plugin ABI.
   Signatures match CreateEpApiFactoriesFn and ReleaseEpApiFactoryFn. */
struct OrtStatus;
struct OrtApiBase;
struct OrtLogger;
struct OrtEpFactory;
SUNXI_EP_API struct OrtStatus *CreateEpFactories(
    const char *registrationName, const struct OrtApiBase *api,
    const struct OrtLogger *logger, struct OrtEpFactory **factories,
    size_t capacity, size_t *count);
SUNXI_EP_API struct OrtStatus *ReleaseEpFactory(struct OrtEpFactory *factory);

#ifdef __cplusplus
}
#endif

#endif /* SUNXI_NPU_EP_H */
