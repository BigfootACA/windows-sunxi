/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_npu_ep.h"
#include "../vip_nbg.h"
#include <string.h>

static bool StrEq(const char *a, const char *b)
{
    if (!a || !b) return false;
    return strcmp(a, b) == 0;
}

SUNXI_EP_OP_KIND SunxiEpClassifyNode(const SUNXI_EP_NODE_DESC *node)
{
    if (!node || !node->OpType || node->InputCount == 0u || node->OutputCount == 0u) {
        return SunxiEpOpUnsupported;
    }

    const bool isDefaultDomain = (!node->Domain || node->Domain[0] == '\0' || StrEq(node->Domain, "ai.onnx"));

    // Classification is a candidate only. The ORT provider also checks
    // source, embedded stream, port shapes and device capabilities.
    if (StrEq(node->Domain, "com.microsoft") && StrEq(node->OpType, "EPContext") &&
        node->InputCount <= VIP_NBG_MAX_PORTS && node->OutputCount <= VIP_NBG_MAX_PORTS)
        return SunxiEpOpVipNbg;

    /* Custom Vivante NBG precompiled subgraph nodes */
    if ((node->Domain && (StrEq(node->Domain, "com.verisilicon") || StrEq(node->Domain, "com.sunxi"))) &&
        (StrEq(node->OpType, "NbgNode") || StrEq(node->OpType, "Vip9000Nbg"))) {
        return SunxiEpOpVipNbg;
    }

    if (!isDefaultDomain) return SunxiEpOpUnsupported;

    /* VIP9000 supports FP32 (via EP/host), FP16, INT8, UINT8 */
    if (node->DataType != SunxiEpDtypeFp32 &&
        node->DataType != SunxiEpDtypeFp16 &&
        node->DataType != SunxiEpDtypeInt8 &&
        node->DataType != SunxiEpDtypeUint8) {
        return SunxiEpOpUnsupported;
    }

    if (StrEq(node->OpType, "Conv"))               return SunxiEpOpConv2d;
    if (StrEq(node->OpType, "Gemm"))               return SunxiEpOpGemm;
    if (StrEq(node->OpType, "MatMul"))             return SunxiEpOpMatMul;
    if (StrEq(node->OpType, "MaxPool"))            return SunxiEpOpMaxPool2d;
    if (StrEq(node->OpType, "AveragePool"))        return SunxiEpOpAvgPool2d;
    if (StrEq(node->OpType, "Relu"))               return SunxiEpOpRelu;
    if (StrEq(node->OpType, "Clip"))               return SunxiEpOpClip;
    if (StrEq(node->OpType, "Add"))                return SunxiEpOpAdd;
    if (StrEq(node->OpType, "Sub") &&
        (node->DataType == SunxiEpDtypeFp16 || node->DataType == SunxiEpDtypeFp32)) return SunxiEpOpSub;
    if (StrEq(node->OpType, "Mul"))                return SunxiEpOpMul;
    if (StrEq(node->OpType, "BatchNormalization")) return SunxiEpOpBatchNorm;
    if (StrEq(node->OpType, "QuantizeLinear"))     return SunxiEpOpQuantize;
    if (StrEq(node->OpType, "DequantizeLinear"))   return SunxiEpOpDequantize;

    return SunxiEpOpUnsupported;
}

bool SunxiEpParseNbgHeader(const uint8_t *blob, size_t bytes, SUNXI_NBG_INFO *outInfo)
{
    VIP_NBG_INFO info;
    if (!outInfo || !VipNbgReadInfo(blob, bytes, &info)) return false;
    outInfo->Version = info.Version;
    outInfo->HardwareTarget = info.Target;
    outInfo->InputCount = info.Inputs;
    outInfo->OutputCount = info.Outputs;
    outInfo->TotalBytes = (uint32_t)bytes;
    return true;
}

bool SunxiEpGetNbgTensorInfo(const uint8_t *blob, size_t bytes, uint32_t output,
                              uint32_t index, SUNXI_NBG_TENSOR_INFO *tensor)
{
    VIP_NBG_INFO info;
    if (!tensor || output > 1 || !VipNbgReadInfo(blob, bytes, &info) ||
        index >= (output ? info.Outputs : info.Inputs)) return false;
    const uint32_t offset = VipNbgU32(blob + 376u + 8u * output);
    const size_t entryOffset = (size_t)offset + index * VIP_NBG_PORT_ENTRY;
    if (entryOffset > bytes || VIP_NBG_PORT_ENTRY > bytes - entryOffset) return false;
    uint8_t entry[VIP_NBG_PORT_ENTRY];
    memcpy(entry, blob + entryOffset, sizeof(entry));
    if (VipNbgU32(entry) > 6u) return false;
    memset(tensor, 0, sizeof(*tensor));
    tensor->Rank = VipNbgU32(entry);
    for (uint32_t i = 0; i < tensor->Rank; ++i)
        tensor->Dimensions[i] = VipNbgU32(entry + 4u + i*4u);
    tensor->Format = VipNbgU32(entry + 28);
    tensor->DataType = VipNbgU32(entry + 32);
    tensor->Quantization = VipNbgU32(entry + 36);
    memcpy(&tensor->FixedPoint, entry + 40, 4);
    memcpy(&tensor->Scale, entry + 44, 4);
    memcpy(&tensor->ZeroPoint, entry + 48, 4);
    tensor->Bytes = output ? info.Out[index].Bytes : info.In[index].Bytes;
    memcpy(tensor->Name, entry + 52, 64);
    return true;
}

bool SunxiEpExecConv2dFp32(
    const SUNXI_EP_CONV2D_PARAMS *p,
    const float *input,
    const float *weights,
    const float *bias,
    float *output)
{
    if (!p || !input || !weights || !output) return false;
    if (p->N == 0u || p->CIn == 0u || p->HIn == 0u || p->WIn == 0u ||
        p->COut == 0u || p->KH == 0u || p->KW == 0u || p->StrideH == 0u || p->StrideW == 0u) {
        return false;
    }
    if (p->HIn + 2u * p->PadH < p->KH || p->WIn + 2u * p->PadW < p->KW) return false;

    const uint32_t hOut = (p->HIn + 2u * p->PadH - p->KH) / p->StrideH + 1u;
    const uint32_t wOut = (p->WIn + 2u * p->PadW - p->KW) / p->StrideW + 1u;

    for (uint32_t n = 0u; n < p->N; ++n) {
        for (uint32_t oc = 0u; oc < p->COut; ++oc) {
            const float bVal = bias ? bias[oc] : 0.0f;
            for (uint32_t oy = 0u; oy < hOut; ++oy) {
                for (uint32_t ox = 0u; ox < wOut; ++ox) {
                    float acc = bVal;
                    for (uint32_t ic = 0u; ic < p->CIn; ++ic) {
                        for (uint32_t ky = 0u; ky < p->KH; ++ky) {
                            int32_t iy = (int32_t)(oy * p->StrideH + ky) - (int32_t)p->PadH;
                            if (iy < 0 || (uint32_t)iy >= p->HIn) continue;
                            for (uint32_t kx = 0u; kx < p->KW; ++kx) {
                                int32_t ix = (int32_t)(ox * p->StrideW + kx) - (int32_t)p->PadW;
                                if (ix < 0 || (uint32_t)ix >= p->WIn) continue;
                                size_t inIdx = (((size_t)n * p->CIn + ic) * p->HIn + (uint32_t)iy) * p->WIn + (uint32_t)ix;
                                size_t wIdx  = (((size_t)oc * p->CIn + ic) * p->KH + ky) * p->KW + kx;
                                acc += input[inIdx] * weights[wIdx];
                            }
                        }
                    }
                    if (p->FuseRelu && acc < 0.0f) acc = 0.0f;
                    size_t outIdx = (((size_t)n * p->COut + oc) * hOut + oy) * wOut + ox;
                    output[outIdx] = acc;
                }
            }
        }
    }
    return true;
}

bool SunxiEpExecGemmFp32(
    const SUNXI_EP_GEMM_PARAMS *p,
    const float *a,
    const float *b,
    const float *c,
    float *y)
{
    if (!p || !a || !b || !y || p->M == 0u || p->N == 0u || p->K == 0u) return false;

    for (uint32_t m = 0u; m < p->M; ++m) {
        for (uint32_t n = 0u; n < p->N; ++n) {
            float acc = 0.0f;
            for (uint32_t k = 0u; k < p->K; ++k) {
                float av = p->TransA ? a[(size_t)k * p->M + m] : a[(size_t)m * p->K + k];
                float bv = p->TransB ? b[(size_t)n * p->K + k] : b[(size_t)k * p->N + n];
                acc += av * bv;
            }
            float val = p->Alpha * acc + (c ? p->Beta * c[(size_t)m * p->N + n] : 0.0f);
            if (p->FuseRelu && val < 0.0f) val = 0.0f;
            y[(size_t)m * p->N + n] = val;
        }
    }
    return true;
}

bool SunxiEpExecPool2dFp32(
    const SUNXI_EP_POOL2D_PARAMS *p,
    const float *input,
    float *output)
{
    if (!p || !input || !output) return false;
    if (p->N == 0u || p->C == 0u || p->HIn == 0u || p->WIn == 0u ||
        p->KH == 0u || p->KW == 0u || p->StrideH == 0u || p->StrideW == 0u) {
        return false;
    }
    if (p->HIn + 2u * p->PadH < p->KH || p->WIn + 2u * p->PadW < p->KW) return false;

    const uint32_t hOut = (p->HIn + 2u * p->PadH - p->KH) / p->StrideH + 1u;
    const uint32_t wOut = (p->WIn + 2u * p->PadW - p->KW) / p->StrideW + 1u;

    for (uint32_t n = 0u; n < p->N; ++n) {
        for (uint32_t ch = 0u; ch < p->C; ++ch) {
            for (uint32_t oy = 0u; oy < hOut; ++oy) {
                for (uint32_t ox = 0u; ox < wOut; ++ox) {
                    bool first = true;
                    float acc = 0.0f;
                    uint32_t cnt = 0u;
                    for (uint32_t ky = 0u; ky < p->KH; ++ky) {
                        int32_t iy = (int32_t)(oy * p->StrideH + ky) - (int32_t)p->PadH;
                        if (iy < 0 || (uint32_t)iy >= p->HIn) continue;
                        for (uint32_t kx = 0u; kx < p->KW; ++kx) {
                            int32_t ix = (int32_t)(ox * p->StrideW + kx) - (int32_t)p->PadW;
                            if (ix < 0 || (uint32_t)ix >= p->WIn) continue;
                            float v = input[(((size_t)n * p->C + ch) * p->HIn + (uint32_t)iy) * p->WIn + (uint32_t)ix];
                            if (p->IsMaxPool) {
                                if (first || v > acc) { acc = v; first = false; }
                            } else {
                                acc += v;
                            }
                            ++cnt;
                        }
                    }
                    if (!p->IsMaxPool && cnt > 0u) acc /= (float)cnt;
                    output[(((size_t)n * p->C + ch) * hOut + oy) * wOut + ox] = acc;
                }
            }
        }
    }
    return true;
}

void SunxiEpExecReluFp32(const float *in, float *out, size_t count)
{
    if (!in || !out) return;
    for (size_t i = 0u; i < count; ++i) {
        out[i] = (in[i] > 0.0f) ? in[i] : 0.0f;
    }
}

void SunxiEpExecAddFp32(const float *a, const float *b, float *out, size_t count)
{
    if (!a || !b || !out) return;
    for (size_t i = 0u; i < count; ++i) {
        out[i] = a[i] + b[i];
    }
}

void SunxiEpExecMulFp32(const float *a, const float *b, float *out, size_t count)
{
    if (!a || !b || !out) return;
    for (size_t i = 0u; i < count; ++i) {
        out[i] = a[i] * b[i];
    }
}
