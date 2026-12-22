/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include "../sunxi_npu_gpuva.h"

static const SUNXI_QCONV_EXECUTE views = {0x04000000,0x12000000,0x13000000,0x18000000};

static void CheckBadPackets(void)
{
    SUNXI_QCONV_CREATE op = {65,35,0x3f800000u,0x02808080u};
    SUNXI_GPU_PLAN plan;
    SUNXI_NPU_CMD_PACKET first;
    SUNXI_GPU_LAYOUT pitch;
    assert(!SunxiGpuPlan(NULL,&plan));
    assert(SunxiGpuPlan(&op,&plan) && SunxiGpuNeedsPitch(&plan));
    assert(SunxiGpuPacket(&plan,&views,0,&first) && SunxiGpuLayout(&first,&pitch));
    assert(pitch.InputPitch == 65 && pitch.OutputPitch == 63 && pitch.PlaneBytes == 65*35);
#define BAD(field, value) do { SUNXI_NPU_CMD_PACKET c = first; c.field = (value); \
    assert(!SunxiGpuLayout(&c,&pitch)); } while (0)
    BAD(Magic,0);
    BAD(Op,SunxiNpuCmdVipFeStream);
    BAD(CmdDwords,1);
    BAD(Flags,1);
    BAD(Flags,(32u<<16)|2u);
    BAD(Flags,(2u<<16)|32u);
    BAD(Flags,0xffffffffu);
    BAD(DimC,0);
    BAD(DimC,161);
    BAD(DimN,2);
    BAD(DimW,UINT32_MAX);
    BAD(DimH,UINT32_MAX);
    BAD(Param1,0x1000000u);
    BAD(InputGpuVa,0);
    BAD(InputGpuVa,0xfffffff0u);
    BAD(OutputGpuVa,0xfffffffeu);
    BAD(AuxGpuVa,0xfffffffdu);
    BAD(WeightGpuVa,UINT64_MAX);
#undef BAD
    SUNXI_QCONV_EXECUTE v = views;
    v.Input = v.Output;
    assert(!SunxiGpuBindings(&plan,&v));
    v.Input = v.Output - plan.Bytes[0];
    assert(SunxiGpuBindings(&plan,&v));
    ++v.Input;
    assert(!SunxiGpuBindings(&plan,&v));
    v = views;
    v.Output = 0x100000000ULL - plan.Bytes[3];
    assert(SunxiGpuBindings(&plan,&v));
    ++v.Output;
    assert(!SunxiGpuBindings(&plan,&v));
    op.ZeroPoints |= 1ULL << 60;
    assert(!SunxiGpuPlan(&op,&plan));
    op.ZeroPoints = 0x02808080u | (1ULL << 43);
    assert(!SunxiGpuPlan(&op,&plan)); // 2 groups, only 1 filter
    op.Width = op.Height = 4096;
    op.ZeroPoints = 0x04808080u;
    assert(!SunxiGpuPlan(&op,&plan)); // input over 64 MiB
    op.ZeroPoints = 0x00808080u | (4ULL << 32);
    assert(!SunxiGpuPlan(&op,&plan)); // output over 64 MiB
    op.ZeroPoints = 0x00808080u;
    op.ScaleBits = UINT64_MAX;
    assert(!SunxiGpuPlan(&op,&plan));
}

int main(void)
{
    CheckBadPackets();
    static const uint32_t shapes[][2] = {{3,3},{3,61},{65,4},{32,32},{33,31},{67,53},{7,124}};
    unsigned plans = 0;
    uint64_t packets = 0;
    for (uint32_t depth = 1; depth <= 160; ++depth) {
        for (unsigned j = 0; j < sizeof(shapes)/sizeof(shapes[0]); ++j) {
            const uint32_t w = shapes[j][0], h = shapes[j][1];
            const uint64_t dims = ((uint64_t)(depth-1u) << 24) | (3ULL<<32) | (1ULL<<43) | (1ULL<<54);
            const SUNXI_QCONV_CREATE create = {w,h,0x3f800000u,dims|0x00808080u};
            SUNXI_GPU_PLAN p;
            assert(SunxiGpuPlan(&create,&p) && SunxiGpuBindings(&p,&views));
            assert(p.Bytes[0] == w*h*depth*4u && p.Bytes[3] == 8u*(w-2u)*(h-2u));
            assert(p.Bytes[1] == 36u*depth && p.Bytes[2] == 16u);
            uint32_t next = 0;
            for (uint32_t i = 0; i < p.Commands; ++i) {
                SUNXI_NPU_CMD_PACKET cmd;
                SUNXI_GPU_LAYOUT layout;
                assert(SunxiGpuPacket(&p,&views,i,&cmd) && SunxiGpuLayout(&cmd,&layout));
                assert(cmd.DimC == depth && layout.InputPitch == w && layout.OutputPitch == w-2);
                const uint32_t out = (uint32_t)(cmd.OutputGpuVa - views.Output);
                const uint32_t plane = out / ((w-2u)*(h-2u));
                const uint32_t x = out % (w-2u), y = out / (w-2u) % (h-2u);
                assert(plane < 8 && x + cmd.DimW <= w && y + cmd.DimH <= h);
                assert(cmd.WeightGpuVa == views.Filter + 9u*depth*(plane%4u));
                assert(cmd.AuxGpuVa == views.Bias + 4u*(plane%4u));
                assert(cmd.InputGpuVa == views.Input + ((plane/2u)*depth*h+y)*w+x);
                assert(out == next);
                next += cmd.DimW-2u;
                if (next % (w-2u) == 0) next += (cmd.DimH-3u)*(w-2u);
                ++packets;
            }
            assert(next == p.Bytes[3]);
            ++plans;
        }
    }
    printf("PASS GPUVA layout, %u plans, %llu packets, all depths, bounds and alias checks\n",
           plans, (unsigned long long)packets);
}
