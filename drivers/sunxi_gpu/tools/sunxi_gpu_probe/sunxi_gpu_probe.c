/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <windows.h>
#include "../../umd/sunxi_wddm_escape.h"
#include "../../gpu/pvr_mmu.h"
#include "../../gpu/pvr_fwif_submit.h"

static void PrintUsage(void)
{
    printf("Usage: sunxi_gpu_probe [--all | --query | --planes | --ping | --submit | --cdm]\n"
           "                       [--resetinfo | --stats | --stall | --recover | --accel | --foreign]\n"
           "  --foreign    the driver must refuse the BOs of other processes (1.0.0.166 on):\n"
           "               tries the handles below this process's first BO, changes nothing\n"
           "  --accel      G2D / video engine binding, a contiguous BO, and a G2D fill and\n"
           "               copy between two such BOs when the G2D is bound\n"
           "  --resetinfo  GPU watchdog statistics (hard resets, dropped jobs)\n"
           "  --stats      firmware objects and firmware heap in use, for all processes\n"
           "  --stall      fake a job that never completes and wait for the watchdog to\n"
           "               hard-reset the GPU (needs Parameters\\GpuDebugEscapes = 1)\n"
           "  --recover    ask for a hard reset now (needs Parameters\\GpuDebugEscapes = 1)\n");
}

static int RunNopPing(SUNXI_WDDM_ADAPTER *a);
static int RunSubmitRoundTrip(SUNXI_WDDM_ADAPTER *a);

static void PrintResetInfo(const char *tag, int32_t s, const SUNXI_GPU_ESC_RESET_INFO *r)
{
    printf("[%s] status=0x%08" PRIX32 " resets=%u failures=%u dropped_jobs=%u banned_ctxs=%u device_lost=%u job_stall_ms=%u\n",
           tag, (uint32_t)s, r->reset_count, r->reset_failures, r->dropped_jobs,
           r->banned_contexts, r->device_lost, r->job_stall_ms);
}

static int32_t ResetInfo(SUNXI_WDDM_ADAPTER *a, uint32_t op, SUNXI_GPU_ESC_RESET_INFO *r)
{
    memset(r, 0, sizeof(*r));
    return SunxiWddmEscape(a, op, r, (uint32_t)sizeof(*r));
}

static int RunStats(SUNXI_WDDM_ADAPTER *a)
{
    static const char *const kinds[SUNXI_GPU_STATS_KINDS] = { "memctx", "freelist", "hwrt", "context" };
    SUNXI_GPU_ESC_STATS r;
    memset(&r, 0, sizeof(r));
    int32_t s = SunxiWddmEscape(a, SunxiGpuEscStats, &r, (uint32_t)sizeof(r));
    if (s != 0) {
        printf("[STATS ] status=0x%08" PRIX32 "\n", (uint32_t)s);
        return 1;
    }
    for (uint32_t k = 0; k < SUNXI_GPU_STATS_KINDS; ++k) {
        printf("[STATS ] %-8s in_use=%u peak=%u limit=%u table_full=%u alloc_failed=%u\n",
               kinds[k], r.in_use[k], r.peak[k], r.limit[k], r.table_full[k], r.alloc_failed[k]);
    }
    printf("[STATS ] fw_heap  pages_used=%u peak=%u total=%u\n",
           r.fw_heap_pages_used, r.fw_heap_pages_peak, r.fw_heap_pages_total);
    printf("[STATS ] mem      bos=%u vms=%u ctxs=%u\n", r.bos, r.mem_vms, r.mem_ctxs);
    return 0;
}

static int RunResetInfo(SUNXI_WDDM_ADAPTER *a)
{
    SUNXI_GPU_ESC_RESET_INFO r;
    int32_t s = ResetInfo(a, SunxiGpuEscResetQuery, &r);
    PrintResetInfo("RESET ", s, &r);
    return (s == 0) ? 0 : 1;
}

/*
 * Watchdog end-to-end test. A fake fence makes the oldest job in flight
 * never complete; the watchdog must notice (job_stall_ms), hard-reset the
 * GPU, complete the fence, and the firmware must answer afterwards.
 * forceNow = true asks for the reset at the next watchdog tick instead.
 */
static int RunWatchdogTest(SUNXI_WDDM_ADAPTER *a, bool forceNow)
{
    SUNXI_GPU_ESC_RESET_INFO before, r;
    int32_t s = ResetInfo(a, SunxiGpuEscResetQuery, &before);
    PrintResetInfo("RESET ", s, &before);
    if (s != 0) return 1;

    s = ResetInfo(a, forceNow ? SunxiGpuEscDebugRecover : SunxiGpuEscDebugStall, &r);
    printf("[%s] request status=0x%08" PRIX32 " fence=%" PRIu64 "%s\n",
           forceNow ? "RECOVR" : "STALL ", (uint32_t)s, r.fence_seq,
           (s == (int32_t)0xC00000BBu) ? " (set Parameters\\GpuDebugEscapes = 1 and restart the device)" : "");
    if (s != 0) return 1;
    const uint64_t stallFence = r.fence_seq;

    const uint32_t budgetMs = (forceNow ? 0u : before.job_stall_ms) + 8000u;
    uint32_t waited = 0u;
    for (;;) {
        s = ResetInfo(a, SunxiGpuEscResetQuery, &r);
        if (s != 0 || r.reset_count != before.reset_count || waited >= budgetMs) break;
        Sleep(100);
        waited += 100u;
    }
    PrintResetInfo("RESET ", s, &r);
    printf("[WDOG  ] reset seen after %u ms (budget %u ms): %s\n", waited, budgetMs,
           (s == 0 && r.reset_count != before.reset_count) ? "yes" : "NO");
    if (s != 0 || r.reset_count == before.reset_count) return 1;
    if (r.reset_failures != before.reset_failures || r.device_lost) {
        printf("[WDOG  ] firmware reboot FAILED\n");
        return 1;
    }

    int rc = 0;
    if (!forceNow) {
        /* The fence that could not complete by itself must be completed by the reset. */
        bool signaled = false;
        uint64_t done = 0ULL;
        s = SunxiWddmFenceQuery(a, stallFence, &done, &signaled);
        printf("[WDOG  ] stalled fence %" PRIu64 ": status=0x%08" PRIX32 " signaled=%u completed=%" PRIu64 " (%s)\n",
               stallFence, (uint32_t)s, signaled ? 1u : 0u, done,
               (s == 0 && signaled) ? "PASS" : "FAIL");
        if (s != 0 || !signaled) rc = 1;
    }
    /* The firmware must be alive and take work again. */
    rc |= RunNopPing(a);
    rc |= RunSubmitRoundTrip(a);
    return rc;
}

static int RunPlanesQuery(SUNXI_WDDM_ADAPTER *a)
{
    SUNXI_GPU_ESC_DISPLAY_PLANES_QUERY pq;
    int32_t s = SunxiWddmDisplayPlanesQuery(a, 0u, &pq);
    printf("[PLANES] status=0x%08" PRIX32 " max_planes=%u active_overlays=%u hw_cursor=%u visible=%u max_cursor=%u fmts=0x%x\n",
           (uint32_t)s, pq.max_planes, pq.active_overlays,
           pq.hw_cursor_enabled, pq.hw_cursor_visible, pq.max_cursor_dim, pq.supported_formats);
    return (s == 0) ? 0 : 1;
}

static int RunNopPing(SUNXI_WDDM_ADAPTER *a)
{
    SUNXI_GPU_ESC_NOP_PING p;
    int32_t s = SunxiWddmNopPing(a, &p);
    printf("[PING]   status=0x%08" PRIX32 " seq=%u kccb_slot=%u fw_acked=%u\n",
           (uint32_t)s, p.ping_seq, p.kccb_slot, p.fw_acked);
    return (s == 0 && p.fw_acked != 0u) ? 0 : 1;
}

/*
 * --accel: which accelerators sunxi_gpu has bound (G2D, Cedar video engine),
 * a physically contiguous BO, and, when the G2D is bound, a fill and a copy
 * between two such BOs checked through their CPU mappings.
 */
#define ACCEL_W 256u
#define ACCEL_H 128u

static int AccelG2d(SUNXI_WDDM_ADAPTER *a, SUNXI_GPU_ESC_ACCEL_G2D *r, const char *what)
{
    const int32_t s = SunxiWddmEscape(a, SunxiGpuEscAccelG2d, r, (uint32_t)sizeof(*r));
    printf("[ACCEL ] G2D %-6s status=0x%08" PRIX32 "\n", what, (uint32_t)s);
    return s == 0 ? 0 : 1;
}

static void AccelSurface(SUNXI_GPU_ACCEL_SURFACE *s, uint32_t bo)
{
    memset(s, 0, sizeof(*s));
    s->bo_handle = bo;
    s->format = SUNXI_GPU_ACCEL_FMT_BGRA8;
    s->width = ACCEL_W;
    s->height = ACCEL_H;
    s->pitch[0] = ACCEL_W * 4u;
}

static int RunAccel(SUNXI_WDDM_ADAPTER *a)
{
    SUNXI_GPU_ESC_ACCEL_QUERY q;
    memset(&q, 0, sizeof(q));
    int32_t s = SunxiWddmEscape(a, SunxiGpuEscAccelQuery, &q, (uint32_t)sizeof(q));
    if (s != 0 || q.abi == 0u) {
        printf("[ACCEL ] query status=0x%08" PRIX32 " abi=%u: this kernel driver has no accelerator support\n",
               (uint32_t)s, q.abi);
        return 1;
    }
    printf("[ACCEL ] enabled=0x%x\n", q.enabled);
    printf("[ACCEL ] G2D   bound=%u ip=0x%08x caps=0x%x mixer<=%ux%u rotator<=%u jobs=%" PRIu64 " failures=%" PRIu64 "\n",
           q.g2d_bound, q.g2d_ip_version, q.g2d_caps, q.g2d_max_width, q.g2d_max_height, q.g2d_max_rot_dim,
           q.g2d_jobs, q.g2d_failures);
    printf("[ACCEL ] VE    bound=%u ip=0x%08x codecs=0x%x max=%ux%u done=%" PRIu64 "\n",
           q.ve_bound, q.ve_ip_version, q.ve_codecs, q.ve_max_width, q.ve_max_height, q.ve_done);

    int rc = 0;
    const uint32_t bytes = ACCEL_W * ACCEL_H * 4u;
    uint32_t bo[2] = { 0u, 0u };
    uint64_t phys[2] = { 0ULL, 0ULL };
    uint32_t *px[2] = { NULL, NULL };
    for (int i = 0; i < 2; ++i) {
        void *p = NULL;
        s = SunxiWddmBoCreate(a, bytes, SUNXI_GPU_BO_FLAG_WC | SUNXI_GPU_BO_FLAG_CONTIGUOUS, &bo[i], &phys[i]);
        printf("[ACCEL ] contiguous BO %d: status=0x%08" PRIX32 " handle=%u phys=0x%" PRIx64 " bytes=%u\n",
               i, (uint32_t)s, bo[i], phys[i], bytes);
        if (s != 0) { rc = 1; goto cleanup; }
        s = SunxiWddmBoCpuMap(a, bo[i], &p);
        if (s != 0 || !p) {
            printf("[ACCEL ] cpumap %d status=0x%08" PRIX32 "\n", i, (uint32_t)s);
            rc = 1;
            goto cleanup;
        }
        px[i] = (uint32_t *)p;
    }
    for (uint32_t i = 0; i < ACCEL_W * ACCEL_H; ++i) {
        px[0][i] = 0xFF000000u | (i * 2654435761u >> 8);
        px[1][i] = 0x11223344u;
    }

    if (!q.g2d_bound) {
        printf("[ACCEL ] G2D not bound: fill and copy skipped\n");
        goto cleanup;
    }

    {
        /* Fill a rectangle of BO 1, then check the rectangle and that nothing around it changed. */
        const uint32_t fx = 16u, fy = 8u, fw = 100u, fh = 50u, colour = 0xFF3366CCu;
        SUNXI_GPU_ESC_ACCEL_G2D r;
        memset(&r, 0, sizeof(r));
        r.op = SUNXI_GPU_ACCEL_G2D_FILL;
        AccelSurface(&r.dst, bo[1]);
        r.dst_x = fx; r.dst_y = fy; r.width = fw; r.height = fh;
        r.fill_argb = colour;
        if (AccelG2d(a, &r, "fill") != 0) {
            rc = 1;
        } else {
            uint32_t bad = 0u;
            for (uint32_t y = 0; y < ACCEL_H; ++y) {
                for (uint32_t x = 0; x < ACCEL_W; ++x) {
                    const bool in = x >= fx && x < fx + fw && y >= fy && y < fy + fh;
                    if (px[1][y * ACCEL_W + x] != (in ? colour : 0x11223344u)) ++bad;
                }
            }
            printf("[ACCEL ] G2D fill   %u of %u pixels wrong (%s)\n", bad, ACCEL_W * ACCEL_H, bad ? "FAIL" : "PASS");
            if (bad) rc = 1;
        }

        /* Copy a rectangle of BO 0 into BO 1 at another position. */
        const uint32_t sx = 32u, sy = 16u, dx = 120u, dy = 60u, cw = 96u, ch = 48u;
        uint32_t before[ACCEL_W];
        memcpy(before, &px[1][(dy - 1u) * ACCEL_W], sizeof(before));
        memset(&r, 0, sizeof(r));
        r.op = SUNXI_GPU_ACCEL_G2D_BLIT;
        AccelSurface(&r.src, bo[0]);
        AccelSurface(&r.dst, bo[1]);
        r.src_x = sx; r.src_y = sy; r.dst_x = dx; r.dst_y = dy; r.width = cw; r.height = ch;
        if (AccelG2d(a, &r, "copy") != 0) {
            rc = 1;
        } else {
            uint32_t bad = 0u;
            for (uint32_t y = 0; y < ch; ++y) {
                for (uint32_t x = 0; x < cw; ++x) {
                    if (px[1][(dy + y) * ACCEL_W + dx + x] != px[0][(sy + y) * ACCEL_W + sx + x]) ++bad;
                }
            }
            if (memcmp(before, &px[1][(dy - 1u) * ACCEL_W], sizeof(before)) != 0) ++bad; /* the row above */
            printf("[ACCEL ] G2D copy   %u of %u pixels wrong (%s)\n", bad, cw * ch, bad ? "FAIL" : "PASS");
            if (bad) rc = 1;
        }

        /* A rectangle that leaves the surface must be refused, not clipped or run. */
        memset(&r, 0, sizeof(r));
        r.op = SUNXI_GPU_ACCEL_G2D_FILL;
        AccelSurface(&r.dst, bo[1]);
        r.dst_x = ACCEL_W - 4u; r.dst_y = 0u; r.width = 8u; r.height = 8u;
        s = SunxiWddmEscape(a, SunxiGpuEscAccelG2d, &r, (uint32_t)sizeof(r));
        printf("[ACCEL ] G2D out-of-bounds fill status=0x%08" PRIX32 " (%s)\n", (uint32_t)s, s != 0 ? "refused, PASS" : "accepted, FAIL");
        if (s == 0) rc = 1;
    }

cleanup:
    for (int i = 0; i < 2; ++i) {
        if (px[i]) (void)SunxiWddmBoCpuUnmap(a, bo[i]);
        if (bo[i]) (void)SunxiWddmBoDestroy(a, bo[i]);
    }
    return rc;
}

static int RunSubmitRoundTrip(SUNXI_WDDM_ADAPTER *a)
{
    int rc = 0;
    uint32_t bo = 0u, vm = 0u, fl = 0u, ctx = 0u;
    uint64_t boPhys = 0ULL, pcPhys = 0ULL;
    void *cpuPtr = NULL;

    int32_t s = SunxiWddmBoCreate(a, 64u * 1024u, SUNXI_GPU_BO_FLAG_WC, &bo, &boPhys);
    printf("[BO]     create status=0x%08" PRIX32 " handle=%u phys=0x%" PRIx64 "\n", (uint32_t)s, bo, boPhys);
    if (s != 0) return 1;

    s = SunxiWddmBoCpuMap(a, bo, &cpuPtr);
    printf("[BO]     cpumap status=0x%08" PRIX32 " user_va=%p\n", (uint32_t)s, cpuPtr);
    if (s == 0 && cpuPtr) {
        volatile uint32_t *words = (volatile uint32_t *)cpuPtr;
        words[0] = 0x53584750u;
        words[1] = 0x12345678u;
        const uint32_t r0 = words[0], r1 = words[1];
        printf("[BO]     wc-rw  verify: 0x%08x 0x%08x (%s)\n", r0, r1,
               (r0 == 0x53584750u && r1 == 0x12345678u) ? "PASS" : "FAIL");
        if (r0 != 0x53584750u || r1 != 0x12345678u) rc = 1;
        (void)SunxiWddmBoCpuUnmap(a, bo);
    } else {
        rc = 1;
    }

    s = SunxiWddmVmCreate(a, &vm, &pcPhys);
    printf("[VM]     create status=0x%08" PRIX32 " handle=%u pc_phys=0x%" PRIx64 "\n", (uint32_t)s, vm, pcPhys);
    if (s != 0) { rc = 1; goto cleanup; }

    s = SunxiWddmVmMap(a, vm, bo, 0x0001000000ULL, 0ULL, 64u * 1024u, 0u);
    printf("[VM]     map    status=0x%08" PRIX32 " gpu_va=0x1000000 size=65536\n", (uint32_t)s);
    if (s != 0) { rc = 1; goto cleanup; }

    s = SunxiWddmMmuFlush(a, 0u);
    printf("[MMU]    flush  status=0x%08" PRIX32 "\n", (uint32_t)s);
    if (s != 0) { rc = 1; goto cleanup; }

    SUNXI_GPU_ESC_FREELIST_CREATE flReq;
    memset(&flReq, 0, sizeof(flReq));
    flReq.vm_handle = vm;
    flReq.init_pages = 32u;
    flReq.max_pages = 64u;
    flReq.grow_pages = 16u;
    flReq.base_dev_addr = 0x0001000000ULL;
    s = SunxiWddmFreeListCreate(a, &flReq);
    fl = flReq.freelist_handle;
    printf("[FL]     create status=0x%08" PRIX32 " handle=%u\n", (uint32_t)s, fl);
    if (s != 0) { rc = 1; goto cleanup; }

    s = SunxiWddmCtxCreate(a, vm, 2u /* Compute/CDM */, 1u, &ctx);
    printf("[CTX]    create status=0x%08" PRIX32 " handle=%u (CDM)\n", (uint32_t)s, ctx);
    if (s != 0) { rc = 1; goto cleanup; }

    SUNXI_GPU_ESC_SUBMIT sub;
    memset(&sub, 0, sizeof(sub));
    sub.ctx_handle = ctx;
    sub.dm = SunxiGpuDmCdm;
    sub.ext_job_ref = 1u;
    sub.cmd_bytes = 0u; /* NULL task + fence UPDATE round-trip through live MIPS FW! */
    uint64_t sigFence = 0ULL;
    s = SunxiWddmSubmit(a, &sub, NULL, NULL, &sigFence);
    printf("[SUBMIT] null   status=0x%08" PRIX32 " signal_fence=%" PRIu64 "\n", (uint32_t)s, sigFence);
    if (s != 0) { rc = 1; goto cleanup; }

    uint64_t completed = 0ULL;
    s = SunxiWddmFenceWait(a, sigFence, 2000u, &completed);
    printf("[FENCE]  wait   status=0x%08" PRIX32 " target=%" PRIu64 " completed=%" PRIu64 "\n",
           (uint32_t)s, sigFence, completed);
    if (s != 0) rc = 1;

cleanup:
    if (ctx) (void)SunxiWddmCtxDestroy(a, ctx);
    if (fl)  (void)SunxiWddmFreeListDestroy(a, fl);
    if (vm) {
        (void)SunxiWddmVmUnmap(a, vm, 0x0001000000ULL, 64u * 1024u);
        (void)SunxiWddmVmDestroy(a, vm);
    }
    if (bo)  (void)SunxiWddmBoDestroy(a, bo);
    return rc;
}

static int RunCdmHwTest(SUNXI_WDDM_ADAPTER *a)
{
    int rc = 0;
    uint32_t bo = 0u, vm = 0u, ctx = 0u;
    uint64_t boPhys = 0ULL, pcPhys = 0ULL;
    void *cpuPtr = NULL;

    /* 64 KiB WC BO mapped inside Rogue GENERAL_HEAP (40-bit VA 0x0080010000):
     *   Page 0 (0x0080010000): CDMCTRL_STREAM_LINK -> 0x0080011000
     *   Page 1 (0x0080011000): CDMCTRL_STREAM_TERMINATE
     *   Page 2 (0x0080012000): CDM context state buffer (zeroed)
     *   Page 3 (0x0080013000): TPU border colour table (zeroed)
     */
    const uint64_t baseVa    = 0x0080010000ULL;
    const uint64_t page1Va   = baseVa + 0x1000ULL;
    const uint64_t stateVa   = baseVa + 0x2000ULL;
    const uint64_t borderVa  = baseVa + 0x3000ULL;
    const uint32_t boSize    = 64u * 1024u;

    int32_t s = SunxiWddmBoCreate(a, boSize, SUNXI_GPU_BO_FLAG_WC, &bo, &boPhys);
    printf("[CDM]    bo     status=0x%08" PRIX32 " handle=%u phys=0x%" PRIx64 "\n", (uint32_t)s, bo, boPhys);
    if (s != 0) return 1;

    s = SunxiWddmBoCpuMap(a, bo, &cpuPtr);
    if (s != 0 || !cpuPtr) {
        printf("[CDM]    cpumap FAILED status=0x%08" PRIX32 "\n", (uint32_t)s);
        rc = 1;
        goto cleanup;
    }

    memset(cpuPtr, 0, boSize);
    volatile uint32_t *p0 = (volatile uint32_t *)((uint8_t *)cpuPtr + 0x0000u);
    volatile uint32_t *p1 = (volatile uint32_t *)((uint8_t *)cpuPtr + 0x1000u);
    p0[0] = PVR_CDMCTRL_STREAM_LINK0(page1Va);
    p0[1] = PVR_CDMCTRL_STREAM_LINK1(page1Va);
    p1[0] = PVR_CDMCTRL_STREAM_TERMINATE;
    /* WC readback barrier before kicking GPU */
    const uint32_t rb0 = p0[0], rb1 = p0[1], rb2 = p1[0];
    printf("[CDM]    csb    p0=[0x%08x 0x%08x] -> p1=[0x%08x]\n", rb0, rb1, rb2);
    (void)SunxiWddmBoCpuUnmap(a, bo);

    s = SunxiWddmVmCreate(a, &vm, &pcPhys);
    printf("[CDM]    vm     status=0x%08" PRIX32 " handle=%u pc_phys=0x%" PRIx64 "\n", (uint32_t)s, vm, pcPhys);
    if (s != 0) { rc = 1; goto cleanup; }

    s = SunxiWddmVmMap(a, vm, bo, baseVa, 0ULL, boSize, 0u);
    printf("[CDM]    map    status=0x%08" PRIX32 " gpu_va=0x%" PRIx64 " size=%u\n", (uint32_t)s, baseVa, boSize);
    if (s != 0) { rc = 1; goto cleanup; }

    s = SunxiWddmMmuFlush(a, 0u);
    printf("[CDM]    mmu    status=0x%08" PRIX32 "\n", (uint32_t)s);
    if (s != 0) { rc = 1; goto cleanup; }

    s = SunxiWddmCtxCreate(a, vm, 2u /* Compute/CDM */, 1u, &ctx);
    printf("[CDM]    ctx    status=0x%08" PRIX32 " handle=%u\n", (uint32_t)s, ctx);
    if (s != 0) { rc = 1; goto cleanup; }

    PVR_FWIF_CMD_COMPUTE cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmn.frame_num = 1u;
    cmd.regs.tpu_border_colour_table = borderVa >> 2;
    cmd.regs.cdm_ctrl_stream_base = baseVa;
    cmd.regs.cdm_context_state_base_addr = stateVa;
    cmd.execute_count = 0u; /* single-core BXM-4-64 MC1 */

    SUNXI_GPU_ESC_SUBMIT sub;
    memset(&sub, 0, sizeof(sub));
    sub.ctx_handle = ctx;
    sub.dm = SunxiGpuDmCdm;
    sub.ext_job_ref = 0x43444D31u; /* 'CDM1' */
    sub.cmd_bytes = (uint32_t)sizeof(cmd);
    uint64_t sigFence = 0ULL;
    s = SunxiWddmSubmit(a, &sub, &cmd, NULL, &sigFence);
    printf("[CDM]    submit status=0x%08" PRIX32 " cmd_bytes=%u signal_fence=%" PRIu64 "\n",
           (uint32_t)s, (uint32_t)sizeof(cmd), sigFence);
    if (s != 0) { rc = 1; goto cleanup; }

    uint64_t completed = 0ULL;
    s = SunxiWddmFenceWait(a, sigFence, 3000u, &completed);
    printf("[CDM]    fence  status=0x%08" PRIX32 " target=%" PRIu64 " completed=%" PRIu64 " (%s)\n",
           (uint32_t)s, sigFence, completed, (s == 0 && completed >= sigFence) ? "HW-PASS" : "FAIL");
    if (s != 0 || completed < sigFence) rc = 1;

cleanup:
    if (ctx) (void)SunxiWddmCtxDestroy(a, ctx);
    if (vm) {
        (void)SunxiWddmVmUnmap(a, vm, baseVa, boSize);
        (void)SunxiWddmVmDestroy(a, vm);
    }
    if (bo)  (void)SunxiWddmBoDestroy(a, bo);
    return rc;
}

/*
 * BO handles are one space for all processes, and since 1.0.0.166 an escape
 * may only name a BO its own process made. This process has just started, so
 * every handle below its first BO belongs to another process, or to none, or
 * is not a BO. Each is tried with BO_SYNC, which changes nothing whatever
 * the driver answers: an older driver answers it for anybody's BO.
 */
static int RunForeign(SUNXI_WDDM_ADAPTER *a)
{
    uint32_t mine = 0;
    uint64_t phys = 0;
    int32_t s = SunxiWddmBoCreate(a, 4096, 0, &mine, &phys);
    if (s < 0 || mine == 0) {
        printf("[FOREIGN] cannot create a BO: 0x%08" PRIX32 "\n", (uint32_t)s);
        return 1;
    }
    const uint32_t span = mine - 1u < 8192u ? mine - 1u : 8192u;
    unsigned refused = 0, absent = 0, answered = 0, other = 0;
    uint32_t firstAnswered = 0, otherStatus = 0;
    for (uint32_t i = 1u; i <= span; ++i) {
        SUNXI_GPU_ESC_BO_SYNC r;
        memset(&r, 0, sizeof(r));
        r.bo_handle = mine - i;
        s = SunxiWddmEscape(a, SunxiGpuEscBoSync, &r, (uint32_t)sizeof(r));
        if ((uint32_t)s == 0xC0000022u) {               /* STATUS_ACCESS_DENIED */
            refused++;
        } else if ((uint32_t)s == 0xC0000225u) {        /* STATUS_NOT_FOUND */
            absent++;
        } else if (s == 0 || (uint32_t)s == 0xC0000184u) {  /* done, or "not mapped by you": it looked at the BO */
            if (!answered) firstAnswered = mine - i;
            answered++;
        } else {
            if (!other) otherStatus = (uint32_t)s;
            other++;
        }
    }
    SUNXI_GPU_ESC_BO_SYNC own;
    memset(&own, 0, sizeof(own));
    own.bo_handle = mine;
    const int32_t ownStatus = SunxiWddmEscape(a, SunxiGpuEscBoSync, &own, (uint32_t)sizeof(own));
    const int32_t destroyed = SunxiWddmBoDestroy(a, mine);

    printf("[FOREIGN] handles %u..%u: %u refused, %u not BOs, %u answered, %u other", mine - span, mine - 1u,
           refused, absent, answered, other);
    if (answered) printf(" (first answered: BO %u)", firstAnswered);
    if (other) printf(" (first other status 0x%08" PRIX32 ")", otherStatus);
    printf("; own BO %u: sync 0x%08" PRIX32 ", destroy 0x%08" PRIX32 "\n", mine, (uint32_t)ownStatus,
           (uint32_t)destroyed);
    if (answered) printf("[FOREIGN] the driver let this process name another process's BO\n");
    if (!refused && !answered) printf("[FOREIGN] no BO of another process in that range: nothing was tested\n");
    return answered == 0 && refused != 0 && other == 0 && ownStatus == 0 && destroyed == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    bool doPlanes = true, doPing = false, doSubmit = false, doCdm = false;
    bool doResetInfo = false, doStall = false, doRecover = false, doStats = false, doAccel = false;
    bool doForeign = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--all") == 0) { doPlanes = doPing = doSubmit = doCdm = true; }
        else if (strcmp(argv[i], "--foreign") == 0) { doPlanes = false; doForeign = true; }
        else if (strcmp(argv[i], "--resetinfo") == 0) { doPlanes = false; doResetInfo = true; }
        else if (strcmp(argv[i], "--stats") == 0) { doPlanes = false; doStats = true; }
        else if (strcmp(argv[i], "--accel") == 0) { doPlanes = false; doAccel = true; }
        else if (strcmp(argv[i], "--stall") == 0) { doPlanes = false; doStall = true; }
        else if (strcmp(argv[i], "--recover") == 0) { doPlanes = false; doRecover = true; }
        else if (strcmp(argv[i], "--query") == 0) { doPlanes = false; }
        else if (strcmp(argv[i], "--planes") == 0) { doPlanes = true; }
        else if (strcmp(argv[i], "--ping") == 0) { doPing = true; }
        else if (strcmp(argv[i], "--submit") == 0) { doPing = true; doSubmit = true; }
        else if (strcmp(argv[i], "--cdm") == 0) { doPing = true; doCdm = true; }
        else { PrintUsage(); return 2; }
    }

    SUNXI_GPU_ESC_DEV_QUERY q;
    memset(&q, 0, sizeof(q));
    SUNXI_WDDM_ADAPTER *a = SunxiWddmOpenAdapter(&q);
    if (!a) {
        fprintf(stderr, "ERROR: sunxi_gpu WDDM adapter not found (D3DKMTEscape DevQuery failed).\n");
        return 1;
    }

    printf("[QUERY]  arch=%u feature_mask=0x%08x power_ready=%u fw_booted=%u\n",
           q.arch, q.feature_mask, q.power_ready, q.fw_booted);
    printf("[QUERY]  bvnc=0x%016" PRIx64 " core_clk=%u Hz bus=%u/%u slc=%uB clusters=%u coherent=%u\n",
           q.bvnc, q.core_clock_hz, q.phys_bus_width, q.virt_bus_width,
           q.slc_cache_line_bytes, q.num_clusters, q.cache_coherent);
    printf("[QUERY]  core_id=\"%s\" fw_name=\"%s\"\n", q.core_name, q.fw_name);

    int rc = 0;
    if (doPlanes) rc |= RunPlanesQuery(a);
    if (doPing) {
        if (q.fw_booted) rc |= RunNopPing(a);
        else printf("[PING]   skipped (fw_booted=0)\n");
    }
    if (doSubmit) {
        if (q.fw_booted) rc |= RunSubmitRoundTrip(a);
        else printf("[SUBMIT] skipped (fw_booted=0)\n");
    }
    if (doCdm) {
        if (q.fw_booted) rc |= RunCdmHwTest(a);
        else printf("[CDM]    skipped (fw_booted=0)\n");
    }
    if (doResetInfo) rc |= RunResetInfo(a);
    if (doStats) rc |= RunStats(a);
    if (doAccel) rc |= RunAccel(a);
    if (doForeign) rc |= RunForeign(a);
    if (doStall) {
        if (q.fw_booted) rc |= RunWatchdogTest(a, false);
        else printf("[STALL ] skipped (fw_booted=0)\n");
    }
    if (doRecover) {
        if (q.fw_booted) rc |= RunWatchdogTest(a, true);
        else printf("[RECOVR] skipped (fw_booted=0)\n");
    }

    SunxiWddmCloseAdapter(a);
    printf("[RESULT] %s\n", rc == 0 ? "PASS" : "FAIL");
    return rc;
}
