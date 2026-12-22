/* SPDX-License-Identifier: MIT */
/*
 * Per-job overhead of sunxi_gpu below the 3D API (issue 12). Talks to the
 * kernel driver through the same escapes as the user-mode driver and times
 * single jobs with QPC:
 *
 *   ping      KCCB health-check command (the escape waits until the firmware
 *             ran it): host -> firmware -> host round trip, no GPU work.
 *   null      NULL command in a CDM client CCB plus the fence update: kick,
 *             firmware CCB processing, fence write. No hardware DM runs.
 *   cdm       Compute job with an empty control stream: like null, plus a
 *             CDM kick and its completion interrupt in the firmware.
 *
 * Completion is seen either by spinning on FENCE_QUERY (-poll, no interrupt
 * on the host path) or by FENCE_WAIT (-wait, interrupt, DPC and wake-up).
 *
 *   g1-jobbench.exe [-n N] [-gap US] mode...   (modes: ping null-poll
 *       null-wait cdm-poll cdm-wait all)
 *
 * -gap spins that long between jobs (GPU idle), to see idle power effects.
 * trace-null / trace-cdm write a firmware trace of n jobs (see RunTrace).
 * Medians, P90, P99 and maxima are in microseconds.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <stddef.h>
#include <windows.h>
#include "../../drivers/sunxi_gpu/umd/sunxi_wddm_escape.h"
#include "../../drivers/sunxi_gpu/gpu/pvr_mmu.h"
#include "../../drivers/sunxi_gpu/gpu/pvr_fwif_submit.h"

static LARGE_INTEGER g_qpf;
static uint32_t g_chunk = SUNXI_GPU_FW_TRACE_CHUNK;   /* -chunk: dwords per FW_TRACE escape */

static double Us(LONGLONG a, LONGLONG b) { return (double)(b - a) * 1e6 / (double)g_qpf.QuadPart; }
static LONGLONG Now(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

static int CmpD(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void Report(const char *mode, const char *what, double *v, int n)
{
    if (n <= 0) return;
    qsort(v, (size_t)n, sizeof(double), CmpD);
    double sum = 0.0;
    for (int i = 0; i < n; ++i) sum += v[i];
    printf("%-10s %-18s n=%4d  med %8.1f  p90 %8.1f  p99 %8.1f  max %8.1f  mean %8.1f  min %8.1f\n",
           mode, what, n, v[n / 2], v[(n * 9) / 10], v[(n * 99) / 100], v[n - 1], sum / n, v[0]);
}

static void Spin(double us)
{
    if (us <= 0.0) return;
    const LONGLONG end = Now() + (LONGLONG)(us * (double)g_qpf.QuadPart / 1e6);
    while (Now() < end) YieldProcessor();
}

typedef struct {
    uint32_t bo, vm, ctx;
    void *cpu;
} BENCH_CDM;

static const uint64_t kBaseVa = 0x0080010000ULL;
static const uint32_t kBoSize = 64u * 1024u;

static int CdmSetup(SUNXI_WDDM_ADAPTER *a, BENCH_CDM *c)
{
    uint64_t phys = 0, pc = 0;
    memset(c, 0, sizeof(*c));
    int32_t s = SunxiWddmBoCreate(a, kBoSize, SUNXI_GPU_BO_FLAG_WC, &c->bo, &phys);
    if (s) { printf("bo create 0x%08x\n", (unsigned)s); return 1; }
    s = SunxiWddmBoCpuMap(a, c->bo, &c->cpu);
    if (s || !c->cpu) { printf("bo map 0x%08x\n", (unsigned)s); return 1; }
    memset(c->cpu, 0, kBoSize);
    volatile uint32_t *p0 = (volatile uint32_t *)c->cpu;
    volatile uint32_t *p1 = (volatile uint32_t *)((uint8_t *)c->cpu + 0x1000u);
    p0[0] = PVR_CDMCTRL_STREAM_LINK0(kBaseVa + 0x1000ULL);
    p0[1] = PVR_CDMCTRL_STREAM_LINK1(kBaseVa + 0x1000ULL);
    p1[0] = PVR_CDMCTRL_STREAM_TERMINATE;
    (void)p0[0];
    s = SunxiWddmVmCreate(a, &c->vm, &pc);
    if (s) { printf("vm create 0x%08x\n", (unsigned)s); return 1; }
    s = SunxiWddmVmMap(a, c->vm, c->bo, kBaseVa, 0ULL, kBoSize, 0u);
    if (s) { printf("vm map 0x%08x\n", (unsigned)s); return 1; }
    s = SunxiWddmMmuFlush(a, 0u);
    if (s) { printf("mmu flush 0x%08x\n", (unsigned)s); return 1; }
    s = SunxiWddmCtxCreate(a, c->vm, 2u /* compute */, 1u, &c->ctx);
    if (s) { printf("ctx create 0x%08x\n", (unsigned)s); return 1; }
    return 0;
}

static void CdmTeardown(SUNXI_WDDM_ADAPTER *a, BENCH_CDM *c)
{
    if (c->ctx) (void)SunxiWddmCtxDestroy(a, c->ctx);
    if (c->vm) {
        (void)SunxiWddmVmUnmap(a, c->vm, kBaseVa, kBoSize);
        (void)SunxiWddmVmDestroy(a, c->vm);
    }
    if (c->cpu) (void)SunxiWddmBoCpuUnmap(a, c->bo);
    if (c->bo) (void)SunxiWddmBoDestroy(a, c->bo);
}

/* GPU interrupts and DPCs so far (FW_TRACE escape of 1.0.0.346+; -1 when unavailable). */
static void IrqCounts(SUNXI_WDDM_ADAPTER *a, long *irq, long *dpc)
{
    static SUNXI_GPU_ESC_FW_TRACE t;
    memset(&t, 0, sizeof(t));
    *irq = *dpc = -1;
    if (SunxiWddmEscape(a, SunxiGpuEscFwTrace, &t, (uint32_t)offsetof(SUNXI_GPU_ESC_FW_TRACE, data) + 32u) == 0) {
        *irq = (long)t.irq_count;
        *dpc = (long)t.dpc_count;
    }
}

static void ReportIrqs(SUNXI_WDDM_ADAPTER *a, const char *mode, long irq0, long dpc0, int jobs)
{
    long irq1, dpc1;
    IrqCounts(a, &irq1, &dpc1);
    if (irq0 >= 0 && irq1 >= 0)
        printf("%-10s interrupts %ld, DPCs %ld for %d jobs (whole system)\n", mode, irq1 - irq0, dpc1 - dpc0, jobs);
}

static int RunPing(SUNXI_WDDM_ADAPTER *a, int n, double gap)
{
    double *t = calloc((size_t)n, sizeof(double));
    int k = 0, bad = 0;
    for (int i = -5; i < n; ++i) {
        SUNXI_GPU_ESC_NOP_PING p;
        Spin(gap);
        const LONGLONG t0 = Now();
        const int32_t s = SunxiWddmNopPing(a, &p);
        const LONGLONG t1 = Now();
        if (s || !p.fw_acked) { ++bad; continue; }
        if (i >= 0) t[k++] = Us(t0, t1);
    }
    Report("ping", "escape round trip", t, k);
    if (bad) printf("ping: %d failed\n", bad);
    free(t);
    return bad != 0;
}

static int RunJobs(SUNXI_WDDM_ADAPTER *a, BENCH_CDM *c, const char *mode, bool hw, bool wait, int n, double gap)
{
    double *sub = calloc((size_t)n, sizeof(double));
    double *done = calloc((size_t)n, sizeof(double));
    double *tot = calloc((size_t)n, sizeof(double));
    double *polls = calloc((size_t)n, sizeof(double));
    int k = 0, bad = 0;
    PVR_FWIF_CMD_COMPUTE cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmn.frame_num = 1u;
    cmd.regs.tpu_border_colour_table = (kBaseVa + 0x3000ULL) >> 2;
    cmd.regs.cdm_ctrl_stream_base = kBaseVa;
    cmd.regs.cdm_context_state_base_addr = kBaseVa + 0x2000ULL;
    cmd.execute_count = 0u;
    long irq0, dpc0;
    IrqCounts(a, &irq0, &dpc0);

    for (int i = -5; i < n; ++i) {
        SUNXI_GPU_ESC_SUBMIT r;
        memset(&r, 0, sizeof(r));
        r.ctx_handle = c->ctx;
        r.dm = SunxiGpuDmCdm;
        r.ext_job_ref = (uint32_t)(i + 100);
        r.cmd_bytes = hw ? (uint32_t)sizeof(cmd) : 0u;
        uint64_t fence = 0, completed = 0;
        Spin(gap);
        const LONGLONG t0 = Now();
        int32_t s = SunxiWddmSubmit(a, &r, hw ? &cmd : NULL, NULL, &fence);
        const LONGLONG t1 = Now();
        if (s) { ++bad; printf("%s submit 0x%08x\n", mode, (unsigned)s); if (bad > 4) break; continue; }
        unsigned np = 0;
        if (wait) {
            /* One kernel FENCE_WAIT, as the user-mode driver does (SunxiWddmFenceWait
             * of this copy of the escape library polls with Sleep(2)). */
            SUNXI_GPU_ESC_FENCE_WAIT w;
            memset(&w, 0, sizeof(w));
            w.fence_seq = fence;
            w.timeout_ms = 2000u;
            s = SunxiWddmEscape(a, SunxiGpuEscFenceWait, &w, (uint32_t)sizeof(w));
            if (s || !w.signaled) { ++bad; continue; }
        } else {
            bool sig = false;
            const LONGLONG limit = t1 + 2 * g_qpf.QuadPart;
            for (;;) {
                ++np;
                s = SunxiWddmFenceQuery(a, fence, &completed, &sig);
                if (s || sig || Now() > limit) break;
            }
            if (s || !sig) { ++bad; continue; }
        }
        const LONGLONG t2 = Now();
        if (i >= 0) {
            sub[k] = Us(t0, t1);
            done[k] = Us(t1, t2);
            tot[k] = Us(t0, t2);
            polls[k] = np;
            ++k;
        }
    }
    Report(mode, "submit call", sub, k);
    Report(mode, "return->signaled", done, k);
    Report(mode, "total", tot, k);
    if (!wait) Report(mode, "fence queries", polls, k);
    ReportIrqs(a, mode, irq0, dpc0, n + 5);
    if (bad) printf("%s: %d failed\n", mode, bad);
    free(sub); free(done); free(tot); free(polls);
    return bad != 0;
}

/*
 * trace: firmware trace of n jobs. Sets the trace log type (driver with the
 * FW_TRACE escape and GpuDebugEscapes=1), runs the jobs, writes the host
 * times of each job, two CR_TIMER/QPC pairs and the whole trace buffer to
 * the file, then turns the trace off again. Decode with
 * tools/analyze-fwtrace-jobs.py.
 */
static int FwTrace(SUNXI_WDDM_ADAPTER *a, SUNXI_GPU_ESC_FW_TRACE *t, bool set, uint32_t logType, uint32_t start,
                   uint32_t count)
{
    memset(t, 0, sizeof(*t));
    t->set_log_type = set ? 1u : 0u;
    t->log_type = logType;
    t->start = start;
    t->count = count;
    if (count > g_chunk) t->count = g_chunk;
    return SunxiWddmEscape(a, SunxiGpuEscFwTrace, t,
                           (uint32_t)(offsetof(SUNXI_GPU_ESC_FW_TRACE, data) + g_chunk * sizeof(uint32_t)));
}

static int RunTrace(SUNXI_WDDM_ADAPTER *a, BENCH_CDM *c, bool hw, int n, double gap, uint32_t logType,
                    const char *path)
{
    SUNXI_GPU_ESC_FW_TRACE *t = calloc(1, sizeof(*t));
    LONGLONG (*job)[3] = calloc((size_t)n, sizeof(*job));
    uint64_t *fences = calloc((size_t)n, sizeof(uint64_t));
    FILE *f = fopen(path, "w");
    int rc = 1;
    if (!t || !job || !fences || !f) goto out;
    int32_t s = FwTrace(a, t, true, logType, 0, 0);
    if (s) { printf("trace: FW_TRACE set 0x%08x (driver too old or GpuDebugEscapes off?)\n", (unsigned)s); goto out; }
    fprintf(f, "logtype %08x size %u pointer %u\n", t->log_type, t->size_dwords, t->trace_pointer);
    fprintf(f, "sync %llu %llu %llu %llu\n", (unsigned long long)t->qpc_before, (unsigned long long)t->qpc_after,
            (unsigned long long)t->cr_timer, (unsigned long long)t->qpc_freq);

    PVR_FWIF_CMD_COMPUTE cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmn.frame_num = 1u;
    cmd.regs.tpu_border_colour_table = (kBaseVa + 0x3000ULL) >> 2;
    cmd.regs.cdm_ctrl_stream_base = kBaseVa;
    cmd.regs.cdm_context_state_base_addr = kBaseVa + 0x2000ULL;
    int k = 0;
    for (int i = 0; i < n; ++i) {
        SUNXI_GPU_ESC_SUBMIT r;
        memset(&r, 0, sizeof(r));
        r.ctx_handle = c->ctx;
        r.dm = SunxiGpuDmCdm;
        r.ext_job_ref = (uint32_t)(i + 1000);
        r.cmd_bytes = hw ? (uint32_t)sizeof(cmd) : 0u;
        uint64_t fence = 0, completed = 0;
        bool sig = false;
        Spin(gap);
        job[k][0] = Now();
        s = SunxiWddmSubmit(a, &r, hw ? &cmd : NULL, NULL, &fence);
        job[k][1] = Now();
        if (s) { printf("trace submit 0x%08x\n", (unsigned)s); break; }
        const LONGLONG limit = job[k][1] + 2 * g_qpf.QuadPart;
        do {
            s = SunxiWddmFenceQuery(a, fence, &completed, &sig);
        } while (!s && !sig && Now() < limit);
        job[k][2] = Now();
        fences[k++] = fence;
        if (s || !sig) { printf("trace fence 0x%08x\n", (unsigned)s); break; }
    }
    s = FwTrace(a, t, false, 0, 0, 0);
    const uint32_t size = t->size_dwords, ptr = t->trace_pointer;
    fprintf(f, "sync %llu %llu %llu %llu\n", (unsigned long long)t->qpc_before, (unsigned long long)t->qpc_after,
            (unsigned long long)t->cr_timer, (unsigned long long)t->qpc_freq);
    for (int i = 0; i < k; ++i)
        fprintf(f, "job %d %llu %lld %lld %lld\n", i, (unsigned long long)fences[i], job[i][0], job[i][1], job[i][2]);
    fprintf(f, "pointer %u\n", ptr);
    for (uint32_t start = 0; start < size; start += g_chunk) {
        s = FwTrace(a, t, false, 0, start, g_chunk);
        if (s) { printf("trace read 0x%08x\n", (unsigned)s); break; }
        for (uint32_t i = 0; i < t->count; i += 8) {
            fprintf(f, "tb %05u", start + i);
            for (uint32_t j = i; j < i + 8 && j < t->count; ++j) fprintf(f, " %08x", t->data[j]);
            fputc('\n', f);
        }
    }
    s = FwTrace(a, t, true, 0, 0, 0);
    printf("trace: %d jobs, %s, written to %s (log type restored: 0x%08x)\n", k, hw ? "cdm" : "null", path,
           (unsigned)s);
    rc = 0;
out:
    if (f) fclose(f);
    free(t); free(job); free(fences);
    return rc;
}

/* trace-on / trace-dump: trace another program's jobs (no job lines in the file). */
static int TraceOn(SUNXI_WDDM_ADAPTER *a, uint32_t logType, const char *path)
{
    SUNXI_GPU_ESC_FW_TRACE *t = calloc(1, sizeof(*t));
    if (!t) return 1;
    int32_t s = FwTrace(a, t, true, logType, 0, 0);
    FILE *f = s ? NULL : fopen(path, "w");
    if (f) {
        fprintf(f, "logtype %08x size %u pointer %u\n", t->log_type, t->size_dwords, t->trace_pointer);
        fprintf(f, "sync %llu %llu %llu %llu\n", (unsigned long long)t->qpc_before, (unsigned long long)t->qpc_after,
                (unsigned long long)t->cr_timer, (unsigned long long)t->qpc_freq);
        fclose(f);
    }
    printf("trace-on: 0x%08x log type 0x%08x\n", (unsigned)s, t->log_type);
    free(t);
    return s != 0 || !f;
}

static int TraceDump(SUNXI_WDDM_ADAPTER *a, const char *path)
{
    SUNXI_GPU_ESC_FW_TRACE *t = calloc(1, sizeof(*t));
    FILE *f = fopen(path, "a");
    if (!t || !f) { free(t); if (f) fclose(f); return 1; }
    int32_t s = FwTrace(a, t, false, 0, 0, 0);
    const uint32_t size = t->size_dwords, ptr = t->trace_pointer;
    fprintf(f, "sync %llu %llu %llu %llu\n", (unsigned long long)t->qpc_before, (unsigned long long)t->qpc_after,
            (unsigned long long)t->cr_timer, (unsigned long long)t->qpc_freq);
    fprintf(f, "pointer %u\n", ptr);
    for (uint32_t start = 0; !s && start < size; start += g_chunk) {
        s = FwTrace(a, t, false, 0, start, g_chunk);
        for (uint32_t i = 0; !s && i < t->count; i += 8) {
            fprintf(f, "tb %05u", start + i);
            for (uint32_t j = i; j < i + 8 && j < t->count; ++j) fprintf(f, " %08x", t->data[j]);
            fputc('\n', f);
        }
    }
    fclose(f);
    const int32_t off = FwTrace(a, t, true, 0, 0, 0);
    printf("trace-dump: 0x%08x to %s, trace off 0x%08x\n", (unsigned)s, path, (unsigned)off);
    free(t);
    return s != 0;
}

/* irq: when does the interrupt of a job arrive, relative to its fence? */
static int RunIrqOrder(SUNXI_WDDM_ADAPTER *a, BENCH_CDM *c, bool hw, int n)
{
    double *tirq = calloc((size_t)n, sizeof(double)), *tsig = calloc((size_t)n, sizeof(double));
    double *tirq2 = calloc((size_t)n, sizeof(double));
    int k = 0, before = 0, after = 0, none = 0, two = 0;
    PVR_FWIF_CMD_COMPUTE cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmn.frame_num = 1u;
    cmd.regs.tpu_border_colour_table = (kBaseVa + 0x3000ULL) >> 2;
    cmd.regs.cdm_ctrl_stream_base = kBaseVa;
    cmd.regs.cdm_context_state_base_addr = kBaseVa + 0x2000ULL;
    for (int i = 0; i < n; ++i) {
        SUNXI_GPU_ESC_SUBMIT r;
        memset(&r, 0, sizeof(r));
        r.ctx_handle = c->ctx;
        r.dm = SunxiGpuDmCdm;
        r.cmd_bytes = hw ? (uint32_t)sizeof(cmd) : 0u;
        long irq0, dpc0, irq, dpc;
        IrqCounts(a, &irq0, &dpc0);
        if (irq0 < 0) { printf("irq: needs 1.0.0.346+\n"); break; }
        uint64_t fence = 0, completed = 0;
        const LONGLONG t0 = Now();
        if (SunxiWddmSubmit(a, &r, hw ? &cmd : NULL, NULL, &fence)) break;
        double fi = -1, fi2 = -1, fs = -1;
        const LONGLONG limit = t0 + g_qpf.QuadPart / 50;   /* 20 ms */
        while (Now() < limit && (fs < 0 || Us(t0, Now()) < fs + 300.0)) {
            bool sig = false;
            IrqCounts(a, &irq, &dpc);
            const double t = Us(t0, Now());
            if (fi < 0 && irq > irq0) fi = t;
            if (fi2 < 0 && irq > irq0 + 1) fi2 = t;
            if (fs < 0 && !SunxiWddmFenceQuery(a, fence, &completed, &sig) && sig) fs = Us(t0, Now());
        }
        if (fs < 0) continue;
        tsig[k] = fs;
        tirq[k] = fi < 0 ? 1e9 : fi;
        tirq2[k] = fi2 < 0 ? 1e9 : fi2;
        if (fi < 0) ++none; else if (fi <= fs) ++before; else ++after;
        if (fi2 >= 0) ++two;
        ++k;
    }
    Report(hw ? "irq-cdm" : "irq-null", "first interrupt", tirq, k);
    Report(hw ? "irq-cdm" : "irq-null", "second interrupt", tirq2, k);
    Report(hw ? "irq-cdm" : "irq-null", "fence signalled", tsig, k);
    printf("first interrupt before fence %d, after %d, none %d; second interrupt in %d jobs (1e9 = none)\n",
           before, after, none, two);
    free(tirq); free(tirq2); free(tsig);
    return 0;
}

/*
 * waitlist: a job with SUNXI_GPU_SUBMIT_FLAG_WAIT_LIST must not run before
 * the fences of its list. DEBUG_STALL (GpuDebugEscapes=1) makes a fence that
 * never completes; a NULL job waiting for it in its list must still be
 * pending 500 ms later (the watchdog then hard-resets the GPU after
 * GpuJobStallMs, completing it as dropped). A job without the list in the
 * same state must complete at once.
 */
static int RunWaitListTest(SUNXI_WDDM_ADAPTER *a, BENCH_CDM *c)
{
    SUNXI_GPU_ESC_RESET_INFO ri;
    memset(&ri, 0, sizeof(ri));
    int32_t s = SunxiWddmEscape(a, SunxiGpuEscDebugStall, &ri, (uint32_t)sizeof(ri));
    if (s || !ri.fence_seq) { printf("waitlist: DEBUG_STALL 0x%08x\n", (unsigned)s); return 1; }
    const uint64_t stall = ri.fence_seq;

    SUNXI_GPU_ESC_SUBMIT r;
    memset(&r, 0, sizeof(r));
    r.ctx_handle = c->ctx;
    r.dm = SunxiGpuDmCdm;
    SUNXI_GPU_ESC_WAIT_LIST w;
    memset(&w, 0, sizeof(w));
    w.count = 2;
    w.fences[0] = stall - 1;   /* an earlier, completed fence: must be ignored */
    w.fences[1] = stall;
    uint64_t blocked = 0, free_ = 0, completed = 0;
    bool sig = false;
    s = SunxiWddmSubmitWaitList(a, &r, &w, NULL, NULL, &blocked);
    if (s) { printf("waitlist: submit with list 0x%08x (driver without DEV_CAP_WAIT_LIST?)\n", (unsigned)s); return 1; }
    /* Another context: its queue does not hold the blocked job's. */
    BENCH_CDM c2;
    if (CdmSetup(a, &c2)) return 1;
    r.ctx_handle = c2.ctx;
    s = SunxiWddmSubmit(a, &r, NULL, NULL, &free_);
    const LONGLONG t0 = Now();
    bool freeDone = false, blockedDone = false;
    while (Us(t0, Now()) < 500000.0) {
        if (!freeDone && !SunxiWddmFenceQuery(a, free_, &completed, &sig) && sig) {
            freeDone = true;
            printf("waitlist: job without list (fence %llu) done after %.0f us\n", (unsigned long long)free_, Us(t0, Now()));
        }
        if (!SunxiWddmFenceQuery(a, blocked, &completed, &sig) && sig) { blockedDone = true; break; }
    }
    printf("waitlist: stall fence %llu, job with list (fence %llu) %s after %.0f ms -> %s\n",
           (unsigned long long)stall, (unsigned long long)blocked, blockedDone ? "COMPLETED" : "still pending",
           Us(t0, Now()) / 1000.0, (!blockedDone && freeDone) ? "PASS" : "FAIL");
    /* The watchdog resets the GPU within GpuJobStallMs; wait for the job to be dropped. */
    s = 0;
    {
        SUNXI_GPU_ESC_FENCE_WAIT fw;
        memset(&fw, 0, sizeof(fw));
        fw.fence_seq = blocked;
        fw.timeout_ms = 10000u;
        s = SunxiWddmEscape(a, SunxiGpuEscFenceWait, &fw, (uint32_t)sizeof(fw));
        printf("waitlist: after the watchdog: status 0x%08x signalled %u, %.1f s\n", (unsigned)s, fw.signaled,
               Us(t0, Now()) / 1e6);
    }
    CdmTeardown(a, &c2);
    return (!blockedDone && freeDone) ? 0 : 1;
}

/*
 * light: a desktop-like load for n seconds: every ~16 ms four empty compute
 * jobs, each waited for (polling). Reports the per-job time, the share of
 * time at each core clock and the governor's clock changes (1.0.0.348+), to
 * compare Parameters\GpuDvfsFloorKhz settings.
 */
static int RunLight(SUNXI_WDDM_ADAPTER *a, BENCH_CDM *c, int seconds)
{
    const int maxJobs = seconds * 64 * 4 + 64;
    double *t = calloc((size_t)maxJobs, sizeof(double));
    unsigned clkCount[4] = {0};   /* <=400, <=600, <=800, more */
    static SUNXI_GPU_ESC_FW_TRACE ft;
    PVR_FWIF_CMD_COMPUTE cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmn.frame_num = 1u;
    cmd.regs.tpu_border_colour_table = (kBaseVa + 0x3000ULL) >> 2;
    cmd.regs.cdm_ctrl_stream_base = kBaseVa;
    cmd.regs.cdm_context_state_base_addr = kBaseVa + 0x2000ULL;
    memset(&ft, 0, sizeof(ft));
    (void)SunxiWddmEscape(a, SunxiGpuEscFwTrace, &ft, (uint32_t)offsetof(SUNXI_GPU_ESC_FW_TRACE, data) + 32u);
    const uint32_t changes0 = ft.dvfs_changes;
    const LONGLONG end = Now() + (LONGLONG)seconds * g_qpf.QuadPart;
    int k = 0, frames = 0;
    while (Now() < end && k + 4 <= maxJobs) {
        for (int j = 0; j < 4; ++j) {
            SUNXI_GPU_ESC_SUBMIT r;
            memset(&r, 0, sizeof(r));
            r.ctx_handle = c->ctx;
            r.dm = SunxiGpuDmCdm;
            r.cmd_bytes = (uint32_t)sizeof(cmd);
            uint64_t fence = 0, completed = 0;
            bool sig = false;
            const LONGLONG t0 = Now();
            if (SunxiWddmSubmit(a, &r, &cmd, NULL, &fence)) break;
            while (!SunxiWddmFenceQuery(a, fence, &completed, &sig) && !sig) {}
            t[k++] = Us(t0, Now());
        }
        memset(&ft, 0, sizeof(ft));
        (void)SunxiWddmEscape(a, SunxiGpuEscFwTrace, &ft, (uint32_t)offsetof(SUNXI_GPU_ESC_FW_TRACE, data) + 32u);
        const unsigned mhz = ft.core_clock_hz / 1000000u;
        clkCount[mhz <= 400 ? 0 : mhz <= 600 ? 1 : mhz <= 800 ? 2 : 3]++;
        ++frames;
        Sleep(16);
    }
    Report("light", "job submit->done", t, k);
    printf("light: %d frames, clock <=400 %u, <=600 %u, <=800 %u, >800 %u frames; dvfs changes %u; floor %u kHz\n",
           frames, clkCount[0], clkCount[1], clkCount[2], clkCount[3], ft.dvfs_changes - changes0, ft.dvfs_floor_khz);
    free(t);
    return 0;
}

static int RunQueryCost(SUNXI_WDDM_ADAPTER *a, int n)
{
    double *t = calloc((size_t)n, sizeof(double));
    for (int i = 0; i < n; ++i) {
        uint64_t completed = 0;
        bool sig = false;
        const LONGLONG t0 = Now();
        (void)SunxiWddmFenceQuery(a, 1, &completed, &sig);
        t[i] = Us(t0, Now());
    }
    Report("query", "FENCE_QUERY call", t, n);
    free(t);
    return 0;
}

int main(int argc, char **argv)
{
    int n = 200;
    double gap = 0.0;
    int nmodes = 0;
    const char *modes[16];
    uint32_t logType = 0x217u;   /* trace on, MAIN, MTS, CSW, POW */
    const char *out = "fwtrace.txt";
    int warmMs = 0, cpu = -1;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) n = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-gap") && i + 1 < argc) gap = atof(argv[++i]);
        else if (!strcmp(argv[i], "-log") && i + 1 < argc) logType = (uint32_t)strtoul(argv[++i], NULL, 16);
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "-warm") && i + 1 < argc) warmMs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-cpu") && i + 1 < argc) cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-chunk") && i + 1 < argc) {
            g_chunk = (uint32_t)atoi(argv[++i]);
            if (g_chunk < 8 || g_chunk > SUNXI_GPU_FW_TRACE_CHUNK) g_chunk = SUNXI_GPU_FW_TRACE_CHUNK;
        }
        else if (nmodes < 16) modes[nmodes++] = argv[i];
    }
    if (n < 1 || nmodes == 0) {
        fprintf(stderr, "usage: g1-jobbench [-n N] [-gap US] [-log HEX] [-o FILE] [-chunk DWORDS] [-warm MS] [-cpu N] "
                        "ping|query|null-poll|null-wait|cdm-poll|cdm-wait|all|trace-null|trace-cdm|irq-null|irq-cdm|waitlist|light ... | trace-on | trace-dump | substats | power\n");
        return 2;
    }
    QueryPerformanceFrequency(&g_qpf);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    if (cpu >= 0) SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << cpu);

    SUNXI_GPU_ESC_DEV_QUERY q;
    memset(&q, 0, sizeof(q));
    SUNXI_WDDM_ADAPTER *a = SunxiWddmOpenAdapter(&q);
    if (!a) { fprintf(stderr, "sunxi_gpu adapter not found\n"); return 1; }
    printf("core_clk=%u Hz fw_booted=%u n=%d gap=%.0f us qpf=%lld\n", q.core_clock_hz, q.fw_booted, n, gap,
           (long long)g_qpf.QuadPart);
    if (!q.fw_booted) { SunxiWddmCloseAdapter(a); return 1; }

    if (!strcmp(modes[0], "power")) {
        /* power [-n SECONDS]: once a second the core clock, the GPU temperature and the
         * governor's clock changes so far (1.0.0.348+), for idle/light-load comparisons. */
        static SUNXI_GPU_ESC_FW_TRACE t;
        uint32_t first = 0, minK = 0, maxK = 0;
        double sumK = 0, sumMhz = 0;
        int k = 0;
        for (int i = 0; i < n; ++i) {
            memset(&t, 0, sizeof(t));
            if (SunxiWddmEscape(a, SunxiGpuEscFwTrace, &t, (uint32_t)offsetof(SUNXI_GPU_ESC_FW_TRACE, data) + 32u)) break;
            if (!i) first = t.dvfs_changes;
            if (t.gpu_deci_kelvin) {
                if (!minK || t.gpu_deci_kelvin < minK) minK = t.gpu_deci_kelvin;
                if (t.gpu_deci_kelvin > maxK) maxK = t.gpu_deci_kelvin;
                sumK += t.gpu_deci_kelvin;
                ++k;
            }
            sumMhz += t.core_clock_hz / 1e6;
            if (i % 30 == 0)
                printf("t=%4d s clk %4u MHz temp %5.1f C dvfs changes %u floor %u kHz\n", i, t.core_clock_hz / 1000000u,
                       t.gpu_deci_kelvin ? (t.gpu_deci_kelvin - 2731) / 10.0 : 0.0, t.dvfs_changes, t.dvfs_floor_khz);
            Sleep(1000);
        }
        printf("power: %d s, mean clk %.0f MHz, temp mean %.1f C min %.1f max %.1f, dvfs changes %u\n", n,
               sumMhz / (n ? n : 1), k ? sumK / k / 10.0 - 273.1 : 0.0, minK ? (minK - 2731) / 10.0 : 0.0,
               maxK ? (maxK - 2731) / 10.0 : 0.0, t.dvfs_changes - first);
        SunxiWddmCloseAdapter(a);
        return 0;
    }
    if (!strcmp(modes[0], "substats")) {
        /* Submit path timing of every process since the last call, then zeroed. */
        static SUNXI_GPU_ESC_FW_TRACE t;
        memset(&t, 0, sizeof(t));
        t.reset_stats = 1u;
        const int32_t s = SunxiWddmEscape(a, SunxiGpuEscFwTrace, &t, (uint32_t)offsetof(SUNXI_GPU_ESC_FW_TRACE, data) + 32u);
        const double n = (double)t.sub_stats[0], us = 1e6 / (double)g_qpf.QuadPart;
        if (s || !n) printf("substats: 0x%08x, %llu submits\n", (unsigned)s, (unsigned long long)t.sub_stats[0]);
        else
            printf("substats: %.0f submits, %.0f B/submit; mean us: mmu flush %.1f, room+lock %.1f, build %.1f, kick %.1f, total %.1f\n",
                   n, (double)t.sub_stats[1] / n, t.sub_stats[2] * us / n, t.sub_stats[3] * us / n,
                   t.sub_stats[4] * us / n, t.sub_stats[5] * us / n, t.sub_stats[6] * us / n);
        SunxiWddmCloseAdapter(a);
        return s != 0;
    }
    if (!strcmp(modes[0], "trace-on") || !strcmp(modes[0], "trace-dump")) {
        const int r = modes[0][6] == 'o' ? TraceOn(a, logType, out) : TraceDump(a, out);
        SunxiWddmCloseAdapter(a);
        return r;
    }
    BENCH_CDM c;
    int rc = CdmSetup(a, &c);
    if (!rc && warmMs > 0) {
        /* Keep the GPU busy so that the DVFS governor raises the clock. */
        const LONGLONG end = Now() + (LONGLONG)warmMs * g_qpf.QuadPart / 1000;
        int jobs = 0;
        while (Now() < end && !rc) {
            SUNXI_GPU_ESC_SUBMIT r;
            memset(&r, 0, sizeof(r));
            r.ctx_handle = c.ctx;
            r.dm = SunxiGpuDmCdm;
            uint64_t fence = 0, completed = 0;
            rc = SunxiWddmSubmit(a, &r, NULL, NULL, &fence) != 0;
            bool sig = false;
            ++jobs;
            while (!rc && !sig) rc = SunxiWddmFenceQuery(a, fence, &completed, &sig) != 0;
        }
        SUNXI_GPU_ESC_DEV_QUERY w;
        memset(&w, 0, sizeof(w));
        if (SunxiWddmDevQuery(a, &w) == 0) printf("warm-up %d ms, %d jobs: core_clk=%u Hz\n", warmMs, jobs, w.core_clock_hz);
    }
    for (int m = 0; m < nmodes && !rc; ++m) {
        const char *s = modes[m];
        const bool all = !strcmp(s, "all");
        if (all || !strcmp(s, "query")) rc |= RunQueryCost(a, n);
        if (all || !strcmp(s, "ping")) rc |= RunPing(a, n, gap);
        if (all || !strcmp(s, "null-poll")) rc |= RunJobs(a, &c, "null-poll", false, false, n, gap);
        if (all || !strcmp(s, "null-wait")) rc |= RunJobs(a, &c, "null-wait", false, true, n, gap);
        if (all || !strcmp(s, "cdm-poll")) rc |= RunJobs(a, &c, "cdm-poll", true, false, n, gap);
        if (all || !strcmp(s, "cdm-wait")) rc |= RunJobs(a, &c, "cdm-wait", true, true, n, gap);
        if (!strcmp(s, "light")) rc |= RunLight(a, &c, n);
        if (!strcmp(s, "waitlist")) rc |= RunWaitListTest(a, &c);
        if (!strcmp(s, "irq-null")) rc |= RunIrqOrder(a, &c, false, n);
        if (!strcmp(s, "irq-cdm")) rc |= RunIrqOrder(a, &c, true, n);
        if (!strcmp(s, "trace-null")) rc |= RunTrace(a, &c, false, n, gap, logType, out);
        if (!strcmp(s, "trace-cdm")) rc |= RunTrace(a, &c, true, n, gap, logType, out);
    }
    SUNXI_GPU_ESC_DEV_QUERY q2;
    memset(&q2, 0, sizeof(q2));
    if (SunxiWddmDevQuery(a, &q2) == 0) printf("core_clk after=%u Hz\n", q2.core_clock_hz);
    CdmTeardown(a, &c);
    SunxiWddmCloseAdapter(a);
    return rc;
}
