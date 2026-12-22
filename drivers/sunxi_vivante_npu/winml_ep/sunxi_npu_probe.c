/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * On-device ARM64 verification tool for sunxi_vivante_npu (MCDM KMD + UMD12 + Windows ML EP).
 */
#include <windows.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
#include "sunxi_npu_ep.h"

int CheckGpuVa(SUNXI_NPU_EP_HANDLE handle, int queuesOnly);
int CheckKmt(SUNXI_NPU_EP_HANDLE handle, int stress);
int CheckDml(SUNXI_NPU_EP_HANDLE handle, int standard);

static int CheckDevice(SUNXI_NPU_EP_HANDLE h, bool pingOnly)
{
    SUNXI_NPU_EP_DEVICE_INFO info = { 0 };
    int rc = SunxiNpuEpQueryDeviceInfo(h, &info);
    if (rc || !info.ChipId || !info.ChipRev || !info.CustomerId) {
        printf("NPU identity check failed (rc=%d)\n", rc);
        return 3;
    }
    printf("MCDM LUID=%08x:%08x chip=%08x rev=%08x CID=%08x caps=%08x\n",
           (unsigned)info.AdapterLuidHigh, info.AdapterLuidLow, info.ChipId,
           info.ChipRev, info.CustomerId, info.Capabilities);

    uint32_t ev = 0u, irq = 0u;
    rc = SunxiNpuEpPingHardware(h, &ev, &irq);
    printf("FE Ping rc=%d EventId=%u IrqStatus=0x%08x\n", rc, ev, irq);
    if (rc || ev >= 30u || irq != (1u << ev)) return 4;
    if (pingOnly) return 0;

    SUNXI_QCONV3 conv = {0};
    conv.Width = conv.Height = 8;
    conv.InputZero = conv.FilterZero = conv.OutputZero = 128;
    conv.ScaleBits = 0x3f000000u; // 0.5, all accumulators are even
    uint32_t sequence = 0;
    for (unsigned test = 0; test < 3; ++test) {
        uint8_t output[36];
        memset(conv.Filter, 128, sizeof(conv.Filter));
        conv.Filter[test] = 130;
        conv.Filter[8 - test] = 126;
        conv.BiasBits = 2u * test;
        for (unsigned i = 0; i < 64; ++i)
            conv.Input[i] = (uint8_t)(100 + (i * (7 + test) + i / 8) % 51);
        uint32_t previous = sequence;
        rc = SunxiNpuEpRunQConv3(h, &conv, output, sizeof(output), &sequence);
        if (rc || !sequence || sequence == previous) {
            printf("QLinearConv submission %u failed (rc=%d)\n", test, rc);
            return 5;
        }
        for (unsigned i = 0; i < 36; ++i) {
            unsigned offset = (i / 6) * 8 + i % 6;
            int reference = 128 + (int)test + conv.Input[offset + test] - conv.Input[offset + 18 - test];
            if (output[i] != reference) {
                printf("Mismatch at %u: device=%u expected=%d\n", i, output[i], reference);
                return 6;
            }
        }
        printf("QLinearConv sequence=%u, all 36 device results matched\n", sequence);
    }
    SUNXI_NPU_EP_DEVICE_INFO after = {0};
    if (SunxiNpuEpQueryDeviceInfo(h, &after) || after.FaultCount != info.FaultCount ||
        after.JobsCompleted < info.JobsCompleted + 7u) return 7;
    puts("VIP9000 QLinearConv passed");
    return 0;
}

// Binary16 halves of small signed integers. Hardware answers can
// therefore be checked bit-for-bit without a host conversion library.
static uint16_t ProbeHalf(int twice)
{
    static const uint16_t values[] = {0,0x3800,0x3c00,0x3e00,0x4000,0x4100,0x4200};
    const unsigned index = (unsigned)(twice < 0 ? -twice : twice);
    if (index >= ARRAYSIZE(values)) return 0x7e00;
    return (uint16_t)(values[index] | (twice < 0 ? 0x8000 : 0));
}

static int CheckFloating(SUNXI_NPU_EP_HANDLE h)
{
    const SUNXI_EP_CONV2D_PARAMS p = {1,2,9,11,2,3,3,1,1,1,1,false};
    int x[198], taps[36] = {0};
    float a[198], w[36], b[] = {0.5f,-0.5f}, dst[198];
    uint16_t ah[198], wh[36], bh[] = {0x3800,0xb800}, dh[198];
    for (unsigned i = 0; i < 198; ++i) {
        x[i] = (int)((i*13 + i/11) % 5u)-2;
        a[i] = (float)x[i];
        ah[i] = ProbeHalf(2*x[i]);
    }
    // Both filters reference the second depth block. Use different
    // spatial taps so padding and the final partial tile are observable.
    taps[4] = 1;
    taps[17] = -1;
    taps[18] = -1;
    taps[31] = 1;
    for (unsigned i = 0; i < 36; ++i) {
        w[i] = 0.5f*(float)taps[i];
        wh[i] = ProbeHalf(taps[i]);
    }
    for (unsigned pass = 0; pass < 2; ++pass) {
        SUNXI_NPU_EP_DEVICE_INFO before = {0}, after = {0};
        if (SunxiNpuEpQueryDeviceInfo(h,&before)) return 15;
        memset(dst,0xa5,sizeof(dst));
        memset(dh,0x5a,sizeof(dh));
        const int rc = pass ? SunxiNpuEpRunConv2dFp16(h,&p,ah,wh,bh,dh) :
                              SunxiNpuEpRunConv2dFp32(h,&p,a,w,b,dst);
        if (rc || SunxiNpuEpQueryDeviceInfo(h,&after) || after.FaultCount != before.FaultCount ||
            before.AdapterLuidLow != after.AdapterLuidLow || before.AdapterLuidHigh != after.AdapterLuidHigh ||
            after.JobsSubmitted < before.JobsSubmitted+2 || after.JobsCompleted < before.JobsCompleted+2) {
            printf("Floating Conv FP%u failed, rc=%d or invalid counters\n",pass ? 16 : 32,rc);
            return 15;
        }
        for (unsigned i = 0; i < 99; ++i) {
            const unsigned row = i/11, col = i%11;
            const int left = x[i]+1 - ((row<8 && col<10) ? x[99+i+12] : 0);
            const int right = x[99+i]-1 - ((row && col) ? x[i-12] : 0);
            if (pass ? (dh[i] != ProbeHalf(left) || dh[99+i] != ProbeHalf(right)) :
                       (dst[i] != 0.5f*(float)left || dst[99+i] != 0.5f*(float)right)) {
                printf("Floating Conv FP%u mismatch at pixel %u\n",pass ? 16 : 32,i);
                return 16;
            }
        }
        printf("PASS FP%u Conv 198/198, %llu VIP completions\n",pass ? 16 : 32,
               (unsigned long long)(after.JobsCompleted-before.JobsCompleted));
    }
    return 0;
}

static int PrintClock(SUNXI_NPU_EP_HANDLE h, SUNXI_NPU_ESCAPE_CLOCK *s)
{
    int rc = SunxiNpuEpQueryClock(h,s);
    if (rc) {
        printf("VIP9000 clock status unavailable (%d)\n",rc);
        return 11;
    }
    printf("Firmware %u Hz, confirmed scale %u/64, flags 0x%02x, idle %llu, full %llu, errors %llu\n",
           s->HandoffHz, s->Scale, s->Flags, (unsigned long long)s->IdleCount,
           (unsigned long long)s->RestoreCount, (unsigned long long)s->Errors);
    return 0;
}

static int CheckPower(SUNXI_NPU_EP_HANDLE h, bool statusOnly)
{
    SUNXI_NPU_ESCAPE_CLOCK before = {0}, idle = {0}, after = {0};
    if (PrintClock(h,&before)) return 11;
    if (statusOnly) return 0;
    const uint32_t required = SUNXI_NPU_CLOCK_ELIGIBLE | SUNXI_NPU_CLOCK_REGISTERED;
    if ((before.Flags & required) != required ||
        (before.Flags & (SUNXI_NPU_CLOCK_FIXED | SUNXI_NPU_CLOCK_STABLE))) {
        puts("No active F-state policy or full speed is pinned");
        return 12;
    }
    int rc = CheckDevice(h,false);
    if (rc) return rc;
    // Runtime Dx can restore F0 before user mode can sample F1. Require
    // fresh, hardware-confirmed divider readbacks across the two jobs.
    SUNXI_NPU_ESCAPE_CLOCK_TRACE trace = {0};
    for (unsigned i = 0; i < 15; ++i) {
        Sleep(1000);
        if (SunxiNpuEpQueryClockTrace(h,&trace)) return 11;
        idle = trace.Status;
        if (idle.IdleCount > before.IdleCount) break;
    }
    const bool pep = (before.Flags & SUNXI_NPU_CLOCK_PEP) != 0;
    if (idle.Errors != before.Errors || idle.IdleCount <= before.IdleCount ||
        (pep ? trace.IdleScale != before.HandoffHz : (trace.IdleScale != 32 || !(idle.Flags & SUNXI_NPU_CLOCK_SAW_F1)))) return 13;
    rc = CheckDevice(h,false);
    if (rc) return rc;
    if (SunxiNpuEpQueryClockTrace(h,&trace)) return 11;
    after = trace.Status;
    printf(pep ? "PEP readbacks idle=%u Hz busy=%u Hz, last idle %llu x 100ns, Dx=%llu D0=%llu\n" : "Readbacks idle=%u/64 full=%u/64, last F1 %llu x 100ns, Dx=%llu D0=%llu\n",
        trace.IdleScale, trace.RestoreScale, (unsigned long long)trace.LastIdle100ns,
        (unsigned long long)trace.SuspendCount, (unsigned long long)trace.ResumeCount);
    if (after.HandoffHz != before.HandoffHz || after.RestoreCount <= before.RestoreCount ||
        after.Errors != before.Errors || (!pep && !(after.Flags & SUNXI_NPU_CLOCK_SAW_F0)) ||
        !trace.LastIdle100ns || (pep ? (trace.RestoreScale <= trace.IdleScale || trace.IdleScale != before.HandoffHz) :
        (trace.RestoreScale != 64 || trace.IdleScale != 32)) ||
        (after.Flags & (SUNXI_NPU_CLOCK_STABLE | SUNXI_NPU_CLOCK_FIXED))) return 14;
    if (PrintClock(h,&after)) return 11;
    puts(pep ? "PASS PEP idle and busy transitions with 216 checked hardware output values" :
         "PASS VIP9000 F1 to F0 and 216 checked hardware output values");
    return 0;
}

static int CheckMemory(SUNXI_NPU_EP_HANDLE h)
{
    SUNXI_NPU_MEMORY_INFO s = {0};
    int rc = SunxiNpuEpQueryMemory(h,&s);
    if (rc) return 19;
    printf("large_uploads=%llu model_failures=%llu dma_failures=%llu snapshot_failures=%llu\n",
           (unsigned long long)s.Uploads,(unsigned long long)s.ModelFailures,
           (unsigned long long)s.DmaFailures,(unsigned long long)s.SnapshotFailures);
    printf("last_failed_bytes=%u block_bytes=%u blocks=%u table_bytes=%u fallbacks=%u\n",
           s.FailedDmaBytes,s.BlockBytes,s.BlockCount,s.TableBytes,s.Fallbacks);
    return 0;
}

static int CheckHealth(SUNXI_NPU_EP_HANDLE h)
{
    SUNXI_NPU_ESCAPE_HEALTH s = {0};
    int rc = SunxiNpuEpQueryHealth(h,&s);
    if (rc) {
        printf("Health status unavailable (%d)\n",rc);
        return 17;
    }
    printf("flags=0x%02x sequence=%u submitted=%llu completed=%llu faults=%llu\n",
           s.Flags,s.Sequence,(unsigned long long)s.Submitted,(unsigned long long)s.Completed,
           (unsigned long long)s.Faults);
    printf("timeouts=%llu bad_writebacks=%llu recovered=%llu recovery_failed=%llu bank_fallbacks=%llu\n",
           (unsigned long long)s.Timeouts,(unsigned long long)s.BadWritebacks,(unsigned long long)s.Recovered,
           (unsigned long long)s.RecoveryFailed,(unsigned long long)s.BankFallbacks);
    printf("last_op=%u last_failure=0x%08x last_recovery=0x%08x\n",
           s.LastOp,s.LastFailure,s.LastRecovery);
    return (s.Flags & (SUNXI_NPU_HEALTH_FAULTED|SUNXI_NPU_HEALTH_DMA)) ? 18 : 0;
}

int main(int argc, char **argv)
{
    bool memory = argc == 2 && strcmp(argv[1], "--memory") == 0;
    bool health = argc == 2 && strcmp(argv[1], "--health") == 0;
    bool floating = argc == 2 && strcmp(argv[1], "--float") == 0;
    bool clockOnly = argc == 2 && strcmp(argv[1], "--clock") == 0;
    bool power = argc == 2 && strcmp(argv[1], "--power") == 0;
    bool pingOnly = argc == 2 && strcmp(argv[1], "--ping") == 0;
    bool stress = argc == 2 && strcmp(argv[1], "--kmt-stress") == 0;
    bool kmt = stress || (argc == 2 && strcmp(argv[1], "--kmt") == 0);
    bool typed = argc == 2 && strcmp(argv[1], "--typed") == 0;
    bool queues = typed || (argc == 2 && strcmp(argv[1], "--queues") == 0);
    bool gpuVa = queues || (argc == 2 && strcmp(argv[1], "--gpuva") == 0);
    bool dml = argc == 2 && strcmp(argv[1], "--directml") == 0;
    bool mapped = argc == 2 && strcmp(argv[1], "--dml-mapped") == 0;
    if (argc > 1 && !kmt && !memory && !health && !pingOnly && !gpuVa && !dml && !mapped && !clockOnly && !power && !floating) {
        puts("Usage: sunxi_npu_probe [--ping | --gpuva | --kmt | --kmt-stress | --queues | --typed | --directml | --dml-mapped | --clock | --memory | --health | --power | --float]");
        return 1;
    }
    SUNXI_NPU_EP_PLUGIN_INFO pinfo;
    if (!SunxiNpuEpGetPluginInfo(&pinfo)) {
        printf("SunxiNpuEpGetPluginInfo failed\n");
        return 1;
    }
    printf("EP=%s Vendor=%s Api=%u OpMask=0x%x McdmAvailable=%d\n",
           pinfo.EpName, pinfo.VendorName, pinfo.ApiVersion,
           pinfo.SupportedOpMask, pinfo.McdmAvailable ? 1 : 0);

    SUNXI_NPU_EP_HANDLE h = NULL;
    int rc = SunxiNpuEpOpen(&h);
    if (rc != 0 || !h) {
        printf("SunxiNpuEpOpen failed (rc=%d) - MCDM adapter not active yet\n", rc);
        return 2;
    }

    if (memory) rc = CheckMemory(h);
    else if (health) rc = CheckHealth(h);
    else if (power || clockOnly) rc = CheckPower(h, clockOnly);
    else if (floating) rc = CheckFloating(h);
    else rc = CheckDevice(h, pingOnly || gpuVa || kmt || dml || mapped);
    if (!rc && (dml || mapped)) rc = CheckDml(h, dml ? 1 : 0);
    if (!rc && gpuVa) rc = CheckGpuVa(h, typed ? 2 : (int)queues);
    if (!rc && kmt) rc = CheckKmt(h, stress);
    SunxiNpuEpClose(h);
    return rc;
}
