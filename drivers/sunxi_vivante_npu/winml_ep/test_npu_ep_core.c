/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunxi_npu_ep.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void WriteLe32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

int main(void)
{
    /* 1. Node classification / Windows ML ORT EP partitioning */
    SUNXI_EP_NODE_DESC conv = { "Conv", "ai.onnx", SunxiEpDtypeFp32, 3u, 1u };
    assert(SunxiEpClassifyNode(&conv) == SunxiEpOpConv2d);

    SUNXI_EP_NODE_DESC gemm = { "Gemm", "", SunxiEpDtypeInt8, 2u, 1u };
    assert(SunxiEpClassifyNode(&gemm) == SunxiEpOpGemm);

    SUNXI_EP_NODE_DESC nbg = { "Vip9000Nbg", "com.sunxi", SunxiEpDtypeUint8, 1u, 1u };
    assert(SunxiEpClassifyNode(&nbg) == SunxiEpOpVipNbg);
    SUNXI_EP_NODE_DESC context = { "EPContext", "com.microsoft", SunxiEpDtypeUint8, 2u, 3u };
    assert(SunxiEpClassifyNode(&context) == SunxiEpOpVipNbg);
    context.OutputCount = 17;
    assert(SunxiEpClassifyNode(&context) == SunxiEpOpUnsupported);

    SUNXI_EP_NODE_DESC bad = { "Loop", "ai.onnx", SunxiEpDtypeFp32, 1u, 1u };
    assert(SunxiEpClassifyNode(&bad) == SunxiEpOpUnsupported);

    /* 2. Vivante NBG header validation */
    uint8_t nbgBuf[960] = {0};
    WriteLe32(nbgBuf, SUNXI_NBG_MAGIC);
    WriteLe32(nbgBuf + 4, 0x0001001eu);
    WriteLe32(nbgBuf + 8, 0x1000003bu);
    memcpy(nbgBuf + 12, "network_name", 12);
    for (unsigned i = 0; i < 4; ++i) WriteLe32(nbgBuf + 76 + i*4, 1);
    const uint32_t starts[] = {592,708,824,900};
    const uint32_t sizes[] = {116,116,76,32};
    for (unsigned i = 0; i < 4; ++i) {
        WriteLe32(nbgBuf + 376 + 8*i, starts[i]);
        WriteLe32(nbgBuf + 380 + 8*i, sizes[i]);
    }
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t *t = nbgBuf + starts[i];
        WriteLe32(t, 1);
        WriteLe32(t + 4, 10);
        WriteLe32(t + 28, 2);
    }
    SUNXI_NBG_INFO info;
    assert(SunxiEpParseNbgHeader(nbgBuf, sizeof(nbgBuf), &info));
    assert(info.HardwareTarget == 0x1000003bu && info.InputCount == 1 && info.OutputCount == 1);
    assert(info.TotalBytes == sizeof(nbgBuf));
    assert(!SunxiEpParseNbgHeader(nbgBuf, 32, &info));
    assert(!SunxiEpParseNbgHeader(nbgBuf, 931, &info));
    WriteLe32(nbgBuf + 384, 596); // overlapping tables
    assert(!SunxiEpParseNbgHeader(nbgBuf, sizeof(nbgBuf), &info));
    WriteLe32(nbgBuf + 384, 708);
    WriteLe32(nbgBuf + 596, 0xffffffffu);
    assert(!SunxiEpParseNbgHeader(nbgBuf, sizeof(nbgBuf), &info));

    /* 3. Conv2D + fused ReLU numerical check (1x1x3x3 conv 1x1x2x2 stride 1) */
    const float img[9] = { 1, 2, 3,  4, 5, 6,  7, 8, 9 };
    const float w[4]   = { 1, -1, 0, 1 };
    const float bias[1] = { -4.0f };
    float out[4] = { 0 };
    SUNXI_EP_CONV2D_PARAMS cp = { 1u, 1u, 3u, 3u, 1u, 2u, 2u, 1u, 1u, 0u, 0u, true };
    assert(SunxiEpExecConv2dFp32(&cp, img, w, bias, out));
    /* [1-2+5-4=0, 2-3+6-4=1, 4-5+8-4=3, 5-6+9-4=4] */
    assert(fabsf(out[0] - 0.0f) < 1e-5f);
    assert(fabsf(out[1] - 1.0f) < 1e-5f);
    assert(fabsf(out[2] - 3.0f) < 1e-5f);
    assert(fabsf(out[3] - 4.0f) < 1e-5f);

    /* 4. GEMM numerical check */
    const float a[4] = { 1, 2, 3, 4 };
    const float b[4] = { 5, 6, 7, 8 };
    const float c[4] = { 1, 1, 1, 1 };
    float y[4] = { 0 };
    SUNXI_EP_GEMM_PARAMS gp = { 2u, 2u, 2u, 1.0f, 1.0f, false, false, false };
    assert(SunxiEpExecGemmFp32(&gp, a, b, c, y));
    assert(fabsf(y[0] - 20.0f) < 1e-5f);
    assert(fabsf(y[1] - 23.0f) < 1e-5f);
    assert(fabsf(y[2] - 44.0f) < 1e-5f);
    assert(fabsf(y[3] - 51.0f) < 1e-5f);

    /* 5. MaxPool2D + ReLU + Add + Mul */
    SUNXI_EP_POOL2D_PARAMS pp = { 1u, 1u, 2u, 2u, 2u, 2u, 2u, 2u, 0u, 0u, true };
    float pooled = 0.0f;
    assert(SunxiEpExecPool2dFp32(&pp, y, &pooled));
    assert(fabsf(pooled - 51.0f) < 1e-5f);

    float vecA[3] = { -2.0f, 0.5f, 3.0f };
    float vecB[3] = { 1.0f, 2.0f, 4.0f };
    float vecR[3] = { 0 };
    SunxiEpExecReluFp32(vecA, vecR, 3u);
    assert(vecR[0] == 0.0f && fabsf(vecR[1] - 0.5f) < 1e-5f && fabsf(vecR[2] - 3.0f) < 1e-5f);
    SunxiEpExecAddFp32(vecR, vecB, vecR, 3u);
    assert(fabsf(vecR[0] - 1.0f) < 1e-5f && fabsf(vecR[1] - 2.5f) < 1e-5f && fabsf(vecR[2] - 7.0f) < 1e-5f);
    SunxiEpExecMulFp32(vecR, vecB, vecR, 3u);
    assert(fabsf(vecR[2] - 28.0f) < 1e-5f);

    puts("test_npu_ep_core PASS");
    return 0;
}
