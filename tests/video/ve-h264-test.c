/* SPDX-License-Identifier: MIT */
/*
 * ve-h264-test: decode an H.264 elementary stream (Annex B) with the video
 * engine through the bring-up IOCTLs of sunxi_cedar_ve, and compare every
 * picture with a reference made on another machine.
 *
 *   ve-h264-test.exe in.h264 [--gpu [--g2d [WxH] [--g2d-bmp out.bmp]]] [-r ref.nv12] [-o out.nv12] [-q quirks] [-n pictures] [-v]
 *   ve-h264-test     in.h264 --parse        headers, order counts, reference lists and output order only
 *
 *   --gpu  go through sunxi_gpu instead (SunxiGpuEscAccelVeH264): the same
 *       slices decoded into GPU buffer objects of this process, as a
 *       user-mode video driver would do it. -q does not apply.
 *   --g2d  with --gpu: after each picture the G2D converts the picture's BO
 *       (NV12, the whole coded frame) to BGRA in another BO of this process
 *       (SunxiGpuEscAccelG2d, SCALE_CSC, BT.601), the way a video player
 *       would hand a decoded frame to the desktop. At the coded size the
 *       result is compared with a conversion done here; WxH scales instead
 *       (only timed). --g2d-bmp writes the first converted picture.
 *   -r  reference: the stream decoded to raw NV12 in display order, e.g.
 *       ffmpeg -i in.h264 -pix_fmt nv12 -f rawvideo ref.nv12
 *       The k-th picture the decoder outputs is compared with its k-th frame.
 *   -o  write what the engine decoded, NV12, cropped, in display order
 *   -q  SUNXI_VE_QUIRK_* bits for this run (ve_hw.h); default: the driver's
 *   -n  decode only the first so many pictures (in decoding order)
 *   -v  print every slice; dump the engine's registers after a failed one
 *
 * The parsing is done by the user-mode library
 * drivers/sunxi_cedar_ve/umd/sunxi_h264_dec.c, as a DXVA or
 * Media Foundation decoder would use it: parameter sets, slice headers,
 * picture order counts, reference marking and lists, and the output of
 * pictures in display order. This tool feeds it the file in chunks with
 * odd sizes and gives it one of three back ends: the driver's IOCTLs,
 * sunxi_gpu (--gpu), or none (--parse; with -DVE_HOST_CHECK the driver's
 * checks and register sequence run here against a register file that
 * swallows everything).
 * Handled: frames (progressive or MBAFF), I/P/B slices, CAVLC and CABAC,
 * weighted prediction, scaling lists, long-term references. Not handled:
 * field pictures, slice groups, SP/SI slices, data partitioning, gaps in
 * frame_num, anything but 8-bit 4:2:0.
 *
 * Build (llvm-mingw): aarch64-w64-mingw32-clang -O2 -o ve-h264-test.exe
 *   ve-h264-test.c ../../drivers/sunxi_cedar_ve/umd/sunxi_h264_dec.c
 *   ../../drivers/sunxi_cedar_ve/ve_hw.c
 *   ../../drivers/sunxi_gpu/umd/sunxi_wddm_escape.c
 *   -I../../drivers/sunxi_cedar_ve -I../../drivers/sunxi_gpu/umd -lcfgmgr32
 * Host build, --parse only: cc -O2 -o ve-h264-test ve-h264-test.c
 *   ../../drivers/sunxi_cedar_ve/umd/sunxi_h264_dec.c -I../../drivers/sunxi_cedar_ve
 *   (add -DVE_HOST_CHECK and ../../drivers/sunxi_cedar_ve/ve_hw.c for the driver's checks)
 */
#define _CRT_SECURE_NO_WARNINGS
#define _FILE_OFFSET_BITS 64
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L     /* fseeko */
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include "sunxi_cedar_ve_ioctl.h"
#include "sunxi_wddm_escape.h"
#define fseek64 _fseeki64
#else
#include "ve_hw.h"
#define fseek64 fseeko
#endif
#include "umd/sunxi_h264_dec.h"

/* ---- state of the run ------------------------------------------------------------ */

#define MAX_SLOTS SUNXI_VE_H264_MAX_FRAMES

/* What the back ends need of the stream; set by the library's configure callback. */
static struct {
    int slots;
    int width_mbs, height_map_units, frame_mbs_only, mbaff, direct_8x8, maxRefs;
    int cropX, cropY, cropW, cropH;
    uint32_t decodedMbs, irqStatus;     /* of the picture being decoded */
    int configures;
    int pictures;                       /* decoded */
    int outputs;                        /* compared, written: in display order */
} g;

/* What a decoded picture was, kept until it is output (the slot is not reused before). */
typedef struct {
    int index, sliceType, idr, frameNum, poc, slices, badSlices;
    uint32_t decodedMbs;
} PICSTAT;
static PICSTAT g_stat[MAX_SLOTS];

/* what the run does */
static int g_parseOnly, g_verbose, g_fail, g_exact, g_maxPictures = -1;
static FILE *g_ref, *g_out;
static uint8_t *g_frame, *g_cropped, *g_refFrame;
static uint32_t g_frameBytes;
static const char *g_inName;
static uint32_t g_quirks = 0xFFFFFFFFu;     /* SUNXI_VE_QUIRKS_KEEP */
static int g_configFailed;

/* ---- the engine ---------------------------------------------------------------- */

#ifdef _WIN32
static HANDLE g_dev = INVALID_HANDLE_VALUE;
static uint8_t *g_ioBuf;
static uint32_t g_maxNal;

static HANDLE OpenVe(void)
{
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, (LPGUID)&GUID_DEVINTERFACE_SUNXI_CEDAR_VE, NULL,
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || len < 2) {
        return INVALID_HANDLE_VALUE;
    }
    WCHAR *list = (WCHAR *)calloc(len, sizeof(WCHAR));
    if (!list) return INVALID_HANDLE_VALUE;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_SUNXI_CEDAR_VE, NULL, list, len,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS && list[0]) {
        h = CreateFileW(list, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    }
    free(list);
    return h;
}

static void DumpRegs(void)
{
    static ULONG regs[SUNXI_VE_DUMP_WORDS];
    DWORD got = 0;
    if (!DeviceIoControl(g_dev, IOCTL_SUNXI_VE_DUMP_REGS, NULL, 0, regs, sizeof(regs), &got, NULL)) {
        printf("  register dump failed: %lu\n", GetLastError());
        return;
    }
    for (unsigned i = 0; i < SUNXI_VE_DUMP_WORDS; i += 4) {
        if ((regs[i] | regs[i + 1] | regs[i + 2] | regs[i + 3]) == 0) continue;
        printf("  +%03x: %08lx %08lx %08lx %08lx\n", i * 4, regs[i], regs[i + 1], regs[i + 2], regs[i + 3]);
    }
}

/*
 * --gpu: the same slices through sunxi_gpu (SunxiGpuEscAccelVeH264), decoded
 * into GPU buffer objects that this process allocates and maps. Nothing of
 * the video engine driver's own pool or IOCTLs is used.
 */
static int g_viaGpu;
static SUNXI_WDDM_ADAPTER *g_gpu;
typedef struct {
    uint32_t handle;
    uint8_t *map;
    uint64_t bytes;
} GPU_BO;
static GPU_BO g_gpuBitstream, g_gpuWork, g_gpuPicture[SUNXI_VE_H264_MAX_FRAMES], g_gpuMvCol[SUNXI_VE_H264_MAX_FRAMES];
static uint32_t g_gpuPicInfoOff, g_gpuNeighborOff, g_gpuDeblockOff, g_gpuIntraPredOff, g_gpuMvColFieldBytes;
static uint8_t *g_gpuReq;
#define GPU_BITSTREAM_BYTES (2u * 1024u * 1024u)
#define GPU_BITSTREAM_TAIL 64u

static uint32_t GpuPage(uint32_t v) { return (v + 0xFFFu) & ~0xFFFu; }

static int GpuBo(GPU_BO *bo, uint64_t bytes, const char *what)
{
    uint64_t phys = 0;
    int32_t st = SunxiWddmBoCreate(g_gpu, bytes, SUNXI_GPU_BO_FLAG_CONTIGUOUS | SUNXI_GPU_BO_FLAG_BELOW_4G,
                                   &bo->handle, &phys);
    if (st < 0) {
        printf("BO for %s (%llu bytes): 0x%08lx\n", what, (unsigned long long)bytes, (unsigned long)st);
        return -1;
    }
    void *p = NULL;
    st = SunxiWddmBoCpuMap(g_gpu, bo->handle, &p);
    if (st < 0 || !p) {
        printf("mapping the BO for %s: 0x%08lx\n", what, (unsigned long)st);
        return -1;
    }
    bo->map = (uint8_t *)p;
    bo->bytes = bytes;
    return 0;
}

static void GpuBoFree(GPU_BO *bo)
{
    if (!bo->handle) return;
    if (bo->map) SunxiWddmBoCpuUnmap(g_gpu, bo->handle);
    SunxiWddmBoDestroy(g_gpu, bo->handle);
    memset(bo, 0, sizeof(*bo));
}

static int g_g2d;
static GPU_BO g_gpuRgb;
static int GpuG2dConfigure(const SUNXI_GPU_ESC_ACCEL_QUERY *aq);

/* Called again when the stream changes its size: the buffer objects of the last configuration go first. */
static int GpuConfigure(void)
{
    if (!g_gpu) {
        SUNXI_GPU_ESC_DEV_QUERY dq;
        g_gpu = SunxiWddmOpenAdapter(&dq);
        if (!g_gpu) {
            printf("no sunxi_gpu adapter answers\n");
            return -1;
        }
    }
    GpuBoFree(&g_gpuBitstream);
    GpuBoFree(&g_gpuWork);
    GpuBoFree(&g_gpuRgb);
    for (unsigned i = 0; i < SUNXI_VE_H264_MAX_FRAMES; i++) {
        GpuBoFree(&g_gpuPicture[i]);
        GpuBoFree(&g_gpuMvCol[i]);
    }
    SUNXI_GPU_ESC_ACCEL_QUERY aq;
    memset(&aq, 0, sizeof(aq));
    const int32_t qst = SunxiWddmEscape(g_gpu, SunxiGpuEscAccelQuery, &aq, (uint32_t)sizeof(aq));
    printf("sunxi_gpu: accelerators abi %u (0x%08lx), video engine %s, IP version 0x%08x, codecs 0x%x\n",
           aq.abi, (unsigned long)qst, aq.ve_bound ? "bound" : "NOT bound", aq.ve_ip_version, aq.ve_codecs);
    if (qst < 0 || !aq.ve_bound) return -1;

    /* Motion data sized for streams without direct_8x8_inference, the larger case. */
    SUNXI_VE_H264_BUFFER_SIZES sz;
    SunxiVeHwH264BufferSizes((uint32_t)g.width_mbs, (uint32_t)g.height_map_units, g.frame_mbs_only != 0, false, &sz);
    g_gpuMvColFieldBytes = sz.MvColFieldBytes;
    g_gpuPicInfoOff = 0;
    g_gpuNeighborOff = g_gpuPicInfoOff + GpuPage(sz.PicInfoBytes);
    /* 16 KiB of slack: the kernel moves this address up to a 16 KiB boundary of physical memory. */
    g_gpuDeblockOff = g_gpuNeighborOff + 0x4000u + GpuPage(sz.NeighborBytes);
    g_gpuIntraPredOff = g_gpuDeblockOff + GpuPage(sz.DeblockBytes);
    const uint32_t workBytes = g_gpuIntraPredOff + GpuPage(sz.IntraPredBytes);

    if (GpuBo(&g_gpuBitstream, GPU_BITSTREAM_BYTES, "the bitstream") != 0) return -1;
    if (GpuBo(&g_gpuWork, workBytes, "the work memory") != 0) return -1;
    memset(g_gpuWork.map, 0, workBytes);
    for (int i = 0; i < g.slots; i++) {
        if (GpuBo(&g_gpuPicture[i], GpuPage(g_frameBytes), "a picture") != 0) return -1;
        if (GpuBo(&g_gpuMvCol[i], GpuPage(sz.MvColFieldBytes * 2u), "motion data") != 0) return -1;
        memset(g_gpuMvCol[i].map, 0, (size_t)g_gpuMvCol[i].bytes);
    }
    g_maxNal = GPU_BITSTREAM_BYTES - GPU_BITSTREAM_TAIL;
    if (!g_gpuReq) g_gpuReq = (uint8_t *)calloc(1, sizeof(SUNXI_GPU_ESC_ACCEL_VE_H264) + sizeof(SUNXI_VE_SLICE_DESC));
    printf("GPU buffer objects: %d pictures of %u bytes, %u bytes of work memory, %u of motion data a field\n",
           g.slots, g_frameBytes, workBytes, sz.MvColFieldBytes);
    if (g_g2d && GpuG2dConfigure(&aq) != 0) return -1;
    return g_gpuReq ? 0 : -1;
}

static int GpuDecode(const SUNXI_VE_H264_PARAMS *p, const uint8_t *nal, size_t nalBytes, uint32_t headerBits,
                     double *ms)
{
    memcpy(g_gpuBitstream.map, nal, nalBytes);
    memset(g_gpuBitstream.map + nalBytes, 0, GPU_BITSTREAM_TAIL);
    MemoryBarrier();

    SUNXI_GPU_ESC_ACCEL_VE_H264 *req = (SUNXI_GPU_ESC_ACCEL_VE_H264 *)g_gpuReq;
    SUNXI_VE_SLICE_DESC *d = (SUNXI_VE_SLICE_DESC *)(req + 1);
    memset(g_gpuReq, 0, sizeof(*req) + sizeof(*d));
    req->desc_abi = SUNXI_VE_SLICE_DESC_ABI;
    req->desc_bytes = (uint32_t)sizeof(*d);
    req->bitstream_bo = g_gpuBitstream.handle;
    req->pic_info_bo = g_gpuWork.handle;
    req->neighbor_bo = g_gpuWork.handle;
    req->deblock_bo = g_gpuWork.handle;
    req->intra_pred_bo = g_gpuWork.handle;

    /* Every address is an offset into the BO named for it. */
    d->Codec = SunxiVeCodecH264;
    d->BitstreamPhys = 0;
    d->BitstreamBytes = (uint32_t)nalBytes;
    d->SliceDataBitOffset = headerBits;
    d->PicInfoPhys = g_gpuPicInfoOff;
    d->NeighborPhys = g_gpuNeighborOff;
    d->DeblockPhys = g_gpuDeblockOff;
    d->IntraPredPhys = g_gpuIntraPredOff;
    d->H264 = *p;
    for (unsigned i = 0; i < SUNXI_VE_H264_MAX_FRAMES; i++) {
        SUNXI_VE_H264_FRAME *f = &d->H264.Frames[i];
        if (p->Frames[i].LumaPhys == 0) continue;   /* the caller marks a filled slot with a nonzero address */
        if ((int)i >= g.slots) {
            printf("  frame slot %u is beyond the %d this run allocated\n", i, g.slots);
            return -1;
        }
        req->frames[i].picture_bo = g_gpuPicture[i].handle;
        req->frames[i].mv_col_bo = g_gpuMvCol[i].handle;
        f->LumaPhys = 0;
        f->ChromaPhys = g_frameBytes / 3u * 2u;
        f->MvColPhys = 0;
        f->MvColFieldBytes = g_gpuMvColFieldBytes;
    }

    LARGE_INTEGER t0, t1, fq;
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&t0);
    const int32_t st = SunxiWddmEscape(g_gpu, SunxiGpuEscAccelVeH264, g_gpuReq,
                                       (uint32_t)(sizeof(*req) + sizeof(*d)));
    QueryPerformanceCounter(&t1);
    *ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
    if (st != 0) {
        printf("  decode escape failed: 0x%08lx%s\n", (unsigned long)st,
               (uint32_t)st == 0xC00000BBu ? " (a sunxi_gpu without this escape)" :
               (uint32_t)st == 0xC0000059u ? " (sunxi_gpu was built with another SUNXI_VE_SLICE_DESC)" : "");
        return -1;
    }
    g.decodedMbs = req->decoded_mbs;
    g.irqStatus |= req->irq_status;
    if (req->check != 0) {
        static const char *const names[] = { "ok", "bad argument", "unsupported", "address above 4 GiB",
                                             "bad alignment", "value out of range", "bad frame slot" };
        printf("  the driver refused the slice: %s\n", req->check < 7 ? names[req->check] : "?");
        return -1;
    }
    if (!req->fits) {
        printf("  the driver refused the slice: a buffer is too small for this stream\n");
        return -1;
    }
    if ((req->irq_status & 7u) != 1u) {
        printf("  engine status 0x%x (%s), %u macroblocks\n", req->irq_status,
               req->irq_status == 0 ? "no interrupt within the time limit" :
               (req->irq_status & 2u) ? "decode error" : "wants more data", req->decoded_mbs);
        return -1;
    }
    return 0;
}

static int GpuReadFrame(int slot)
{
    if (slot < 0 || slot >= g.slots || !g_gpuPicture[slot].map) return -1;
    MemoryBarrier();
    memcpy(g_frame, g_gpuPicture[slot].map, g_frameBytes);
    return 0;
}

/*
 * --g2d: the picture's BO, NV12, converted by the G2D into a BGRA BO.
 * The G2D filters chroma with its own taps and phase, so the comparison is
 * statistical: a wrong plane offset, pitch or matrix gives errors of tens
 * or hundreds on most pixels, while filtering differences stay small and
 * sit on chroma edges.
 */
static int g_g2dW, g_g2dH, g_g2dRuns, g_g2dBad, g_g2dWorstMax;
static double g_g2dMs, g_g2dMaxMs, g_g2dWorstMean;
static const char *g_g2dBmp;
static uint32_t *g_rgb;
static int g_g2dCodedSize = -1;     /* no WxH given: convert at the coded size, whatever it is now */

static int GpuG2dConfigure(const SUNXI_GPU_ESC_ACCEL_QUERY *aq)
{
    const int cw = g.width_mbs * 16, ch = (int)(g_frameBytes / 3u * 2u) / cw;
    printf("sunxi_gpu: G2D %s, capabilities 0x%x, up to %ux%u\n", aq->g2d_bound ? "bound" : "NOT bound",
           aq->g2d_caps, aq->g2d_max_width, aq->g2d_max_height);
    if (!aq->g2d_bound || !(aq->g2d_caps & SUNXI_GPU_ACCEL_G2D_CAP_SCALE_CSC)) return -1;
    if (g_g2dCodedSize < 0) g_g2dCodedSize = !g_g2dW;
    if (g_g2dCodedSize) g_g2dW = cw, g_g2dH = ch;
    if (GpuBo(&g_gpuRgb, GpuPage((uint32_t)g_g2dW * (uint32_t)g_g2dH * 4u), "the BGRA picture") != 0) return -1;
    free(g_rgb);
    g_rgb = (uint32_t *)malloc((size_t)g_g2dW * (size_t)g_g2dH * 4u);
    printf("G2D: NV12 %dx%d -> BGRA %dx%d%s\n", cw, ch, g_g2dW, g_g2dH,
           g_g2dW == cw && g_g2dH == ch ? ", compared with a conversion done here" : ", timed only");
    return g_rgb ? 0 : -1;
}

static uint8_t G2dClamp(double v) { return v < 0.0 ? 0 : v > 255.0 ? 255 : (uint8_t)(v + 0.5); }

/* BT.601, limited range; chroma bilinear, sited left horizontally and between rows vertically. */
static uint32_t RefPixel(const uint8_t *frame, int cw, int ch, int x, int y)
{
    const uint8_t *uv = frame + (size_t)cw * ch;
    double sx = x / 2.0, sy = (y + 0.5) / 2.0 - 0.5;
    if (sy < 0) sy = 0;
    if (sx > cw / 2 - 1) sx = cw / 2 - 1;
    if (sy > ch / 2 - 1) sy = ch / 2 - 1;
    const int x0 = (int)sx, y0 = (int)sy;
    const int x1 = x0 + 1 < cw / 2 ? x0 + 1 : x0, y1 = y0 + 1 < ch / 2 ? y0 + 1 : y0;
    const double tx = sx - x0, ty = sy - y0;
    double c[2];
    for (int k = 0; k < 2; ++k) {
        const double a = uv[(size_t)y0 * cw + 2 * x0 + k] * (1 - tx) + uv[(size_t)y0 * cw + 2 * x1 + k] * tx;
        const double b = uv[(size_t)y1 * cw + 2 * x0 + k] * (1 - tx) + uv[(size_t)y1 * cw + 2 * x1 + k] * tx;
        c[k] = a * (1 - ty) + b * ty - 128.0;
    }
    const double kr = 0.299, kb = 0.114, kg = 1.0 - kr - kb;
    const double yy = (frame[(size_t)y * cw + x] - 16.0) * 255.0 / 219.0;
    const double r = yy + 255.0 / 224.0 * 2 * (1 - kr) * c[1];
    const double gg = yy - 255.0 / 224.0 * (2 * (1 - kb) * kb / kg * c[0] + 2 * (1 - kr) * kr / kg * c[1]);
    const double b = yy + 255.0 / 224.0 * 2 * (1 - kb) * c[0];
    return 0xFF000000u | ((uint32_t)G2dClamp(r) << 16) | ((uint32_t)G2dClamp(gg) << 8) | G2dClamp(b);
}

static void WriteBmp(const char *name, const uint32_t *px, int w, int h)
{
    FILE *f = fopen(name, "wb");
    if (!f) { printf(", cannot write %s", name); return; }
    uint8_t hdr[54] = { 'B', 'M' };
    const uint32_t bytes = (uint32_t)w * (uint32_t)h * 4u, fields[] = { 54u + bytes, 0, 54, 40 };
    memcpy(hdr + 2, fields, sizeof(fields));
    const int32_t dims[2] = { w, -h };      /* top-down */
    memcpy(hdr + 18, dims, sizeof(dims));
    hdr[26] = 1; hdr[28] = 32;
    memcpy(hdr + 34, &bytes, 4);
    fwrite(hdr, 1, sizeof(hdr), f);
    fwrite(px, 1, bytes, f);
    fclose(f);
}

/* Called with g_frame holding what the engine wrote into this slot's BO. */
static void GpuG2dPicture(int slot)
{
    const int cw = g.width_mbs * 16, ch = (int)(g_frameBytes / 3u * 2u) / cw;
    SUNXI_GPU_ESC_ACCEL_G2D r;
    memset(&r, 0, sizeof(r));
    r.op = SUNXI_GPU_ACCEL_G2D_SCALE_CSC;
    r.src.bo_handle = g_gpuPicture[slot].handle;
    r.src.format = SUNXI_GPU_ACCEL_FMT_NV12;
    r.src.width = (uint32_t)cw;
    r.src.height = (uint32_t)ch;
    r.src.pitch[0] = r.src.pitch[1] = (uint32_t)cw;
    r.src.offset[1] = (uint64_t)cw * (uint64_t)ch;
    r.dst.bo_handle = g_gpuRgb.handle;
    r.dst.format = SUNXI_GPU_ACCEL_FMT_BGRA8;
    r.dst.width = (uint32_t)g_g2dW;
    r.dst.height = (uint32_t)g_g2dH;
    r.dst.pitch[0] = (uint32_t)g_g2dW * 4u;

    LARGE_INTEGER t0, t1, fq;
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&t0);
    const int32_t st = SunxiWddmEscape(g_gpu, SunxiGpuEscAccelG2d, &r, (uint32_t)sizeof(r));
    QueryPerformanceCounter(&t1);
    const double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
    g_g2dRuns++;
    if (st != 0) {
        printf(", G2D FAILED 0x%08lx", (unsigned long)st);
        g_g2dBad++;
        return;
    }
    g_g2dMs += ms;
    if (ms > g_g2dMaxMs) g_g2dMaxMs = ms;
    printf(", g2d %.2f ms", ms);
    MemoryBarrier();
    memcpy(g_rgb, g_gpuRgb.map, (size_t)g_g2dW * (size_t)g_g2dH * 4u);
    if (g_g2dBmp) {
        WriteBmp(g_g2dBmp, g_rgb, g_g2dW, g_g2dH);
        g_g2dBmp = NULL;
    }
    if (g_g2dW != cw || g_g2dH != ch) return;

    uint64_t sum = 0;
    size_t over = 0, badAlpha = 0;
    int worst = 0;
    const size_t n = (size_t)cw * (size_t)ch;
    for (int y = 0; y < ch; ++y) {
        for (int x = 0; x < cw; ++x) {
            const uint32_t got = g_rgb[(size_t)y * cw + x], want = RefPixel(g_frame, cw, ch, x, y);
            if ((got >> 24) != 0xFFu) badAlpha++;
            int pixWorst = 0;
            for (int k = 0; k < 24; k += 8) {
                const int d = abs((int)((got >> k) & 0xFFu) - (int)((want >> k) & 0xFFu));
                sum += (uint64_t)d;
                if (d > pixWorst) pixWorst = d;
            }
            if (pixWorst > 6) over++;
            if (pixWorst > worst) worst = pixWorst;
        }
    }
    const double mean = (double)sum / (3.0 * (double)n), overPct = 100.0 * (double)over / (double)n;
    if (mean > g_g2dWorstMean) g_g2dWorstMean = mean;
    if (worst > g_g2dWorstMax) g_g2dWorstMax = worst;
    /* Measured with sunxi_g2d 1.0.0.4: mean 0.24-0.28, a few pixels above 6
     * at the frame edges. Chroma sited a quarter of a chroma pixel off
     * (sunxi_g2d 1.0.0.3) gave mean 0.75 and 2.9% above 6 on the same stream. */
    const int ok = mean <= 1.0 && overPct <= 0.01 && badAlpha == 0;
    printf(", rgb mean err %.2f max %d, %.2f%% over 6%s", mean, worst, overPct, ok ? "" : " -> BAD");
    if (badAlpha) printf(", %zu pixels with alpha != 255", badAlpha);
    if (!ok) g_g2dBad++;
}

static int DeviceConfigure(uint32_t quirks)
{
    if (g_viaGpu) return GpuConfigure();
    SUNXI_VE_QUERY_OUT q;
    DWORD got = 0;
    if (!DeviceIoControl(g_dev, IOCTL_SUNXI_VE_QUERY, NULL, 0, &q, sizeof(q), &got, NULL) || got != sizeof(q)) {
        printf("query failed: %lu\n", GetLastError());
        return -1;
    }
    printf("engine: IP version 0x%016llx, quirks 0x%lx, interface %lu\n", q.IpVersion, q.Quirks, q.Abi);
    if (q.Abi != SUNXI_VE_IOCTL_ABI) {
        printf("this tool is built for interface %u\n", SUNXI_VE_IOCTL_ABI);
        return -1;
    }
    if (q.IpVersion == 0) printf("warning: the engine did not answer when the driver started (clock, reset, power?)\n");
    g_maxNal = q.MaxBitstreamBytes;

    SUNXI_VE_H264_CONFIGURE c;
    memset(&c, 0, sizeof(c));
    c.PicWidthInMbs = (ULONG)g.width_mbs;
    c.PicHeightInMapUnits = (ULONG)g.height_map_units;
    c.FrameMbsOnly = (ULONG)g.frame_mbs_only;
    c.Direct8x8Inference = (ULONG)g.direct_8x8;
    c.Frames = (ULONG)g.slots;
    c.Quirks = quirks;
    if (!DeviceIoControl(g_dev, IOCTL_SUNXI_VE_H264_CONFIGURE, &c, sizeof(c), &c, sizeof(c), &got, NULL)) {
        printf("configure failed: %lu\n", GetLastError());
        return -1;
    }
    printf("configured: %lu frame slots, quirks 0x%lx, %lu bytes a frame\n", c.Frames, c.Quirks, c.FrameBytes);
    if ((int)c.Frames < g.slots) {
        printf("the stream needs %d frame slots; the driver's pool holds %lu at this size\n", g.slots, c.Frames);
        return -1;
    }
    if (c.FrameBytes != g_frameBytes) {
        printf("frame size disagrees: %lu here %u\n", c.FrameBytes, g_frameBytes);
        return -1;
    }
    free(g_ioBuf);                  /* configured again: the stream changed its size */
    g_ioBuf = (uint8_t *)malloc(sizeof(SUNXI_VE_H264_DECODE_SLICE) + g_maxNal);
    return g_ioBuf ? 0 : -1;
}

/* 0 = the engine decoded the slice. */
static int DeviceDecode(const SUNXI_VE_H264_PARAMS *p, const uint8_t *nal, size_t nalBytes, uint32_t headerBits,
                        double *ms)
{
    if (nalBytes > g_maxNal) {
        printf("  slice of %zu bytes: more than the driver takes (%u)\n", nalBytes, g_maxNal);
        return -1;
    }
    if (g_viaGpu) return GpuDecode(p, nal, nalBytes, headerBits, ms);
    SUNXI_VE_H264_DECODE_SLICE *req = (SUNXI_VE_H264_DECODE_SLICE *)g_ioBuf;
    req->NalBytes = (ULONG)nalBytes;
    req->SliceDataBitOffset = headerBits;
    req->Params = *p;
    memcpy(g_ioBuf + sizeof(*req), nal, nalBytes);

    SUNXI_VE_H264_DECODE_RESULT res;
    DWORD got = 0;
    LARGE_INTEGER t0, t1, f;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    const BOOL ok = DeviceIoControl(g_dev, IOCTL_SUNXI_VE_H264_DECODE_SLICE, g_ioBuf,
                                    (DWORD)(sizeof(*req) + nalBytes), &res, sizeof(res), &got, NULL);
    QueryPerformanceCounter(&t1);
    *ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
    if (!ok || got != sizeof(res)) {
        printf("  decode request failed: %lu\n", GetLastError());
        return -1;
    }
    g.decodedMbs = res.DecodedMbs;
    g.irqStatus |= res.IrqStatus;
    if (res.Check != 0) {
        static const char *const names[] = { "ok", "bad argument", "unsupported", "address above 4 GiB",
                                             "bad alignment", "value out of range", "bad frame slot" };
        printf("  the driver refused the slice: %s\n", res.Check < 7 ? names[res.Check] : "?");
        return -1;
    }
    if ((res.IrqStatus & 7u) != 1u) {
        printf("  engine status 0x%lx (%s), %lu macroblocks\n", res.IrqStatus,
               res.IrqStatus == 0 ? "no interrupt within the time limit" :
               (res.IrqStatus & 2u) ? "decode error" : "wants more data", res.DecodedMbs);
        if (g_verbose) DumpRegs();
        return -1;
    }
    return 0;
}

static int DeviceReadFrame(int slot)
{
    if (g_viaGpu) return GpuReadFrame(slot);
    SUNXI_VE_H264_READ_FRAME in = { (ULONG)slot };
    DWORD got = 0;
    if (!DeviceIoControl(g_dev, IOCTL_SUNXI_VE_H264_READ_FRAME, &in, sizeof(in), g_frame, g_frameBytes, &got, NULL) ||
        got != g_frameBytes) {
        printf("  reading frame slot %d failed: %lu\n", slot, GetLastError());
        return -1;
    }
    return 0;
}
#else
static int DeviceConfigure(uint32_t quirks) { (void)quirks; return -1; }
static int DeviceDecode(const SUNXI_VE_H264_PARAMS *p, const uint8_t *nal, size_t nalBytes, uint32_t headerBits,
                        double *ms)
{
    (void)p; (void)nal; (void)nalBytes; (void)headerBits; (void)ms;
    return -1;
}
static int DeviceReadFrame(int slot) { (void)slot; return -1; }
#endif

#ifdef VE_HOST_CHECK
/*
 * Host build with ve_hw.c linked in (-DVE_HOST_CHECK): every slice goes
 * through the driver's check and its register sequence against a register
 * file that swallows everything, with addresses made up the way the driver
 * makes them. Says whether this tool and the driver agree on the
 * parameters; nothing about the engine.
 */
static uint32_t NullRead(void *ctx, uint32_t off) { (void)ctx; (void)off; return 0; }
static void NullWrite(void *ctx, uint32_t off, uint32_t val) { (void)ctx; (void)off; (void)val; }
static int g_hostBad;

static void HostCheck(const SUNXI_VE_H264_PARAMS *p, size_t nalBytes, uint32_t headerBits)
{
    static SUNXI_VE_SLICE_DESC d;
    const SUNXI_VE_HW_IO io = { NULL, NullRead, NullWrite };
    SUNXI_VE_H264_BUFFER_SIZES sz;
    SunxiVeHwH264BufferSizes(p->PicWidthInMbs, p->PicHeightInMapUnits, p->FrameMbsOnly != 0, false, &sz);
    memset(&d, 0, sizeof(d));
    d.Codec = SunxiVeCodecH264;
    d.BitstreamPhys = 0x40000000u;
    d.BitstreamBytes = (uint32_t)nalBytes;
    d.SliceDataBitOffset = headerBits;
    d.PicInfoPhys = 0x41000000u;
    d.NeighborPhys = 0x42000000u;
    d.DeblockPhys = 0x43000000u;
    d.IntraPredPhys = 0x44000000u;
    d.H264 = *p;
    for (uint32_t i = 0; i < SUNXI_VE_H264_MAX_FRAMES; ++i) {
        SUNXI_VE_H264_FRAME *f = &d.H264.Frames[i];
        if (!f->LumaPhys) continue;
        f->LumaPhys = 0x50000000u + 0x01000000u * i;
        f->ChromaPhys = f->LumaPhys + 0x00800000u;
        f->MvColPhys = f->LumaPhys + 0x00C00000u;
        f->MvColFieldBytes = sz.MvColFieldBytes;
    }
    const SUNXI_VE_SLICE_CHECK c = SunxiVeHwCheckSlice(&d);
    if (c != SunxiVeSliceOk || !SunxiVeHwStartSlice(&io, SUNXI_VE_QUIRKS_DEFAULT, &d)) {
        printf("  HOST CHECK: the driver would refuse this slice (check %d)\n", (int)c);
        g_hostBad++;
    }

    /*
     * The buffers of --gpu, as the kernel sees them: what follows each
     * address in its buffer object (pages; the neighbour buffer after the
     * worst case of being moved up to a 16 KiB boundary).
     */
    static SUNXI_VE_SLICE_EXTENTS e;
    const uint32_t page = 0xFFFu;
    const uint32_t picInfo = (sz.PicInfoBytes + page) & ~page, neighbor = (sz.NeighborBytes + page) & ~page;
    const uint32_t deblock = (sz.DeblockBytes + page) & ~page, intraPred = (sz.IntraPredBytes + page) & ~page;
    memset(&e, 0, sizeof(e));
    e.Bitstream = 2u * 1024u * 1024u;
    e.PicInfo = (uint64_t)picInfo + 0x4000u + neighbor + deblock + intraPred;
    e.Neighbor = (uint64_t)neighbor + deblock + intraPred + 1u;     /* moved up by 0x3FFF */
    e.Deblock = (uint64_t)deblock + intraPred;
    e.IntraPred = intraPred;
    for (uint32_t i = 0; i < SUNXI_VE_H264_MAX_FRAMES; ++i) {
        if (!d.H264.Frames[i].LumaPhys) continue;
        e.Frames[i].Luma = (g_frameBytes + page) & ~page;
        e.Frames[i].Chroma = e.Frames[i].Luma - g_frameBytes / 3u * 2u;
        e.Frames[i].MvCol = (sz.MvColFieldBytes * 2u + page) & ~page;
    }
    if (nalBytes <= e.Bitstream - 64u && !SunxiVeHwSliceFits(&d, &e)) {
        printf("  HOST CHECK: the buffers of --gpu would be too small for this slice\n");
        g_hostBad++;
    }
}
#endif


/* ---- pictures -------------------------------------------------------------------- */

static uint32_t Crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

/* The visible part of the frame the engine wrote, as tight NV12. */
static void CropFrame(const sunxi_h264_output *o)
{
    const int cw = g.width_mbs * 16;
    const int ch = (int)(g_frameBytes / 3u * 2u) / cw;
    const int cropX = (int)o->crop_x, cropY = (int)o->crop_y, cropW = (int)o->width, cropH = (int)o->height;
    uint8_t *out = g_cropped;
    for (int y = 0; y < cropH; ++y, out += cropW) memcpy(out, g_frame + (size_t)(cropY + y) * cw + cropX, (size_t)cropW);
    const uint8_t *chroma = g_frame + (size_t)cw * ch;
    for (int y = 0; y < cropH / 2; ++y, out += cropW) {
        memcpy(out, chroma + (size_t)(cropY / 2 + y) * cw + cropX, (size_t)cropW);
    }
}

static int64_t g_refOffset;     /* of the next reference frame: they are taken in display order */

/* A picture the library outputs, in display order: compare, write, show; then give the slot back. */
static void OutputPicture(sunxi_h264_dec *dec, const sunxi_h264_output *o)
{
    static const char kType[] = "PBI";
    const PICSTAT *st = &g_stat[o->slot];
    const int display = (int)o->display_index;
    g.outputs++;
    if (g_parseOnly) {
        printf("output %d: order %d picture %u slot %u tag %llu%s\n", display, (int)o->poc, o->decode_index, o->slot,
               (unsigned long long)o->tag, o->error ? " (decoded with errors)" : "");
        sunxi_h264_dec_release(dec, o->slot);
        return;
    }
    const int expectMbs = g.width_mbs * g.height_map_units * (g.frame_mbs_only ? 1 : 2);
    printf("picture %d (%c%s, frame_num %d, order %d, display %d, slot %u): %d slice%s, %u of %d macroblocks",
           st->index, kType[st->sliceType], st->idr ? " IDR" : "", st->frameNum, st->poc, display, o->slot, st->slices,
           st->slices == 1 ? "" : "s", st->decodedMbs, expectMbs);
    if (st->badSlices) {
        printf(", %d slice%s FAILED", st->badSlices, st->badSlices == 1 ? "" : "s");
        g_fail++;
    } else if (o->error) {
        printf(", decoded with errors");
        g_fail++;
    }
    if (DeviceReadFrame((int)o->slot) == 0) {
        CropFrame(o);
        const size_t lumaBytes = (size_t)o->width * o->height, bytes = lumaBytes * 3 / 2;
        printf(", crc %08x", Crc32(g_cropped, bytes));
        if (g_out) fwrite(g_cropped, 1, bytes, g_out);
        if (g_ref) {
            const int64_t at = g_refOffset;
            g_refOffset += (int64_t)bytes;
            if (fseek64(g_ref, at, SEEK_SET) != 0 || fread(g_refFrame, 1, bytes, g_ref) != bytes) {
                printf(", no reference frame %d", display);
                g_fail++;
            } else {
                size_t badY = 0, badC = 0, first = bytes;
                int maxDiff = 0;
                for (size_t i = 0; i < bytes; ++i) {
                    const int dlt = abs((int)g_cropped[i] - (int)g_refFrame[i]);
                    if (!dlt) continue;
                    if (i < lumaBytes) badY++; else badC++;
                    if (dlt > maxDiff) maxDiff = dlt;
                    if (first == bytes) first = i;
                }
                if (badY + badC == 0) {
                    printf(", exact");
                    g_exact++;
                } else {
                    const size_t row = first < lumaBytes ? first / (size_t)o->width : (first - lumaBytes) / (size_t)o->width;
                    printf(", DIFFERS: %zu luma and %zu chroma bytes, largest %d, first in %s row %zu column %zu",
                           badY, badC, maxDiff, first < lumaBytes ? "luma" : "chroma", row, first % (size_t)o->width);
                    g_fail++;
                }
            }
        }
#ifdef _WIN32
        if (g_viaGpu && g_g2d) GpuG2dPicture((int)o->slot);
#endif
    } else {
        g_fail++;
    }
    printf("\n");
    sunxi_h264_dec_release(dec, o->slot);
}

/* ---- the library's callbacks --------------------------------------------------- */

static int CbConfigure(void *ctx, const sunxi_h264_format *f)
{
    (void)ctx;
    g.slots = (int)f->slots;
    g.width_mbs = (int)f->width_mbs;
    g.height_map_units = (int)f->height_map_units;
    g.frame_mbs_only = (int)f->frame_mbs_only;
    g.mbaff = (int)f->mbaff;
    g.direct_8x8 = (int)f->direct_8x8_inference;
    g.maxRefs = (int)f->max_num_ref_frames;
    g.cropX = (int)f->crop_x;
    g.cropY = (int)f->crop_y;
    g.cropW = (int)f->width;
    g.cropH = (int)f->height;
    g_frameBytes = f->frame_bytes;
    printf("%s: %s%dx%d (coded %dx%d%s), %d reference frames\n", g_inName, g.configures ? "now " : "", g.cropW, g.cropH,
           g.width_mbs * 16, g.height_map_units * 16 * (g.frame_mbs_only ? 1 : 2),
           g.frame_mbs_only ? "" : g.mbaff ? ", MBAFF" : ", interlaced", g.maxRefs);
    printf("decoder: %u frame slots (DPB of %u frames%s, %u reordered, %u held by this tool)\n", f->slots, f->dpb_frames,
           f->dpb_capped ? " lowered to fit" : "", f->num_reorder_frames, f->extra_slots);
    g.configures++;
    if (g_parseOnly) return 0;

    free(g_frame);
    free(g_cropped);
    free(g_refFrame);
    g_frame = (uint8_t *)malloc(g_frameBytes);
    g_cropped = (uint8_t *)malloc(g_frameBytes);
    g_refFrame = (uint8_t *)malloc(g_frameBytes);
    if (!g_frame || !g_cropped || !g_refFrame || DeviceConfigure(g_quirks) != 0) {
        g_configFailed = 1;
        return -1;
    }
    return 0;
}

static int CbDecodeSlice(void *ctx, const SUNXI_VE_H264_PARAMS *p, const uint8_t *nal, size_t nalBytes,
                         uint32_t headerBits, const sunxi_h264_slice_info *si)
{
    (void)ctx;
    if (si->slice_index == 0) g.decodedMbs = g.irqStatus = 0;
    if (g_parseOnly || g_verbose) {
        printf("  slice: %c first_mb %u qp %d header %u bits, %zu bytes", "PBI"[si->slice_type], si->first_mb,
               (int)si->slice_qp, headerBits, nalBytes);
        for (int l = 0; l < 2; ++l) {
            const int num = l == 0 ? p->NumRefIdxL0Active : p->NumRefIdxL1Active;
            if (!num) continue;
            printf(", L%d:", l);
            for (int i = 0; i < num; ++i) {
                const int lt = (int)si->ref_long_term_idx[l][i];
                printf(" %d%s", lt >= 0 ? lt : (int)si->ref_poc[l][i], lt >= 0 ? "L" : "");
            }
        }
        if (si->use_weights) printf(", weights");
        if (p->UseScalingLists) printf(", scaling lists");
        printf("\n");
    }
#ifdef VE_HOST_CHECK
    HostCheck(p, nalBytes, headerBits);
#endif
    if (g_parseOnly) return 0;

    double ms = 0.0;
    const int rc = DeviceDecode(p, nal, nalBytes, headerBits, &ms);
    if (rc == 0 && g_verbose) printf("    decoded in %.2f ms\n", ms);
    return rc;
}

static int CbPictureDone(void *ctx, const sunxi_h264_picture_info *pi)
{
    static const char kType[] = "PBI";
    (void)ctx;
    PICSTAT *st = &g_stat[pi->slot];
    st->index = (int)pi->decode_index;
    st->sliceType = (int)pi->slice_type;
    st->idr = (int)pi->idr;
    st->frameNum = (int)pi->frame_num;
    st->poc = pi->top_poc < pi->bottom_poc ? (int)pi->top_poc : (int)pi->bottom_poc;
    st->slices = (int)pi->slices;
    st->badSlices = (int)pi->failed_slices;
    st->decodedMbs = g.decodedMbs;
    g.pictures++;
    if (g_parseOnly) {
        printf("picture %u: %c%s frame_num %u order %d/%d slot %u slices %u%s\n", pi->decode_index,
               kType[pi->slice_type], pi->idr ? " IDR" : "", pi->frame_num, (int)pi->top_poc, (int)pi->bottom_poc,
               pi->slot, pi->slices, pi->nal_ref_idc ? "" : " (not a reference)");
    }
    return g_maxPictures >= 0 && g.pictures >= g_maxPictures;     /* -n: that was the last one */
}

/* ---- feeding the stream ----------------------------------------------------------- */

/* Chunk sizes, used in turn: up to about 64 KiB, with boundaries that fall anywhere. */
static const size_t kChunks[] = { 4093, 65536 - 13, 3, 65536 + 7, 1, 40961, 2, 65536 };
static int g_abort;

static void TakeOutputs(sunxi_h264_dec *dec)
{
    sunxi_h264_output o;
    while (sunxi_h264_dec_get_output(dec, &o) == SUNXI_H264_OK) OutputPicture(dec, &o);
}

/* What feed or drain returned, until the decoder has used what it was given. */
static void Settle(sunxi_h264_dec *dec, int rc, int draining)
{
    while (rc != SUNXI_H264_OK && !g_abort) {
        if (rc == SUNXI_H264_STOPPED) {
            if (!draining) return;      /* -n reached: no more input */
        } else if (rc == SUNXI_H264_BLOCKED || rc == SUNXI_H264_FORMAT_CHANGE) {    /* this tool holds no slot */
            TakeOutputs(dec);
        } else if (rc == SUNXI_H264_ERR_BACKEND && !g_configFailed) {
            /* a slice failed: the back end said why, the picture counts it */
        } else {
            if (rc == SUNXI_H264_ERR_UNSUPPORTED) printf("not handled: %s\n", sunxi_h264_dec_error_text(dec));
            else if (rc != SUNXI_H264_ERR_BACKEND) printf("%s\n", sunxi_h264_dec_error_text(dec));
            g_abort = 1;
            return;
        }
        rc = draining ? sunxi_h264_dec_drain(dec) : sunxi_h264_dec_feed(dec, NULL, 0, 0);
    }
}

static void DecodeStream(sunxi_h264_dec *dec, const uint8_t *data, size_t size)
{
    size_t off = 0;
    for (unsigned k = 0; off < size && !g_abort; ++k) {
        size_t n = kChunks[k % (sizeof(kChunks) / sizeof(kChunks[0]))];
        if (n > size - off) n = size - off;
        const int rc = sunxi_h264_dec_feed(dec, data + off, n, (uint64_t)off);     /* tag: where the chunk starts */
        off += n;
        if (rc == SUNXI_H264_STOPPED) break;
        Settle(dec, rc, 0);
        TakeOutputs(dec);
    }
    if (!g_abort) Settle(dec, sunxi_h264_dec_drain(dec), 1);
    TakeOutputs(dec);
}

int main(int argc, char **argv)
{
    const char *in = NULL, *refName = NULL, *outName = NULL;
    for (int a = 1; a < argc; ++a) {
        if (!strcmp(argv[a], "--parse")) g_parseOnly = 1;
        else if (!strcmp(argv[a], "-v")) g_verbose = 1;
        else if (!strcmp(argv[a], "-r") && a + 1 < argc) refName = argv[++a];
        else if (!strcmp(argv[a], "-o") && a + 1 < argc) outName = argv[++a];
        else if (!strcmp(argv[a], "-q") && a + 1 < argc) g_quirks = (uint32_t)strtoul(argv[++a], NULL, 0);
        else if (!strcmp(argv[a], "-n") && a + 1 < argc) g_maxPictures = atoi(argv[++a]);
#ifdef _WIN32
        else if (!strcmp(argv[a], "--gpu")) g_viaGpu = 1;
        else if (!strcmp(argv[a], "--g2d")) {
            g_g2d = 1;
            if (a + 1 < argc && sscanf(argv[a + 1], "%dx%d", &g_g2dW, &g_g2dH) == 2) {
                a++;
                if (g_g2dW <= 0 || g_g2dH <= 0) in = NULL, a = argc;
            } else {
                g_g2dW = g_g2dH = 0;
            }
        }
        else if (!strcmp(argv[a], "--g2d-bmp") && a + 1 < argc) g_g2dBmp = argv[++a];
#endif
        else if (argv[a][0] != '-' && !in) in = argv[a];
        else in = NULL, a = argc;
    }
    if (!in) {
        printf("usage: ve-h264-test in.h264 [--gpu [--g2d [WxH] [--g2d-bmp out.bmp]]] [-r ref.nv12] [-o out.nv12] [-q quirks] [-n pictures] [-v] | --parse\n");
        return 2;
    }
#ifndef _WIN32
    if (!g_parseOnly) {
        printf("this build only parses: use --parse\n");
        return 2;
    }
#endif
    g_inName = in;

    FILE *f = fopen(in, "rb");
    if (!f) { printf("cannot open %s\n", in); return 2; }
    fseek64(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek64(f, 0, SEEK_SET);
    uint8_t *data = (uint8_t *)malloc(size > 0 ? (size_t)size : 1);
    if (size <= 0 || !data || fread(data, 1, (size_t)size, f) != (size_t)size) { printf("cannot read %s\n", in); return 2; }
    fclose(f);
    if (g_maxPictures == 0) {
        printf("no pictures this tool can decode in %s\n", in);
        return 2;
    }

    if (!g_parseOnly) {
#ifdef _WIN32
        if (!g_viaGpu) g_dev = OpenVe();
        if (!g_viaGpu && g_dev == INVALID_HANDLE_VALUE) {
            printf("cannot open the video engine (error %lu): is sunxi_cedar_ve started, and is this an elevated prompt?\n",
                   GetLastError());
            return 2;
        }
#endif
        if (refName && !(g_ref = fopen(refName, "rb"))) { printf("cannot open %s\n", refName); return 2; }
        if (outName && !(g_out = fopen(outName, "wb"))) { printf("cannot write %s\n", outName); return 2; }
    }

    sunxi_h264_dec_params prm;
    sunxi_h264_dec_default_params(&prm);
    prm.callbacks.configure = CbConfigure;
    prm.callbacks.decode_slice = CbDecodeSlice;
    prm.callbacks.picture_done = CbPictureDone;
    sunxi_h264_dec *dec = NULL;
    if (sunxi_h264_dec_create(&prm, &dec) != SUNXI_H264_OK) {
        printf("cannot create the decoder\n");
        return 2;
    }
    DecodeStream(dec, data, (size_t)size);
    sunxi_h264_dec_destroy(dec);
    free(data);
    if (g_out) fclose(g_out);
    if (g_configFailed || g.pictures == 0) {
        if (g.pictures == 0 && !g_configFailed) printf("no pictures this tool can decode in %s\n", in);
        return 2;
    }

    printf("%s: %d pictures, %d output\n", in, g.pictures, g.outputs);
#ifdef VE_HOST_CHECK
    printf("host check: the driver would refuse %d slices\n", g_hostBad);
    if (g_hostBad) return 1;
#endif
    if (g_parseOnly) return !g_abort && g.outputs == g.pictures ? 0 : 1;
    if (g_abort) g_fail++;
    if (g.outputs != g.pictures) {
        printf("%d pictures decoded, but %d output\n", g.pictures, g.outputs);
        g_fail++;
    }
#ifdef _WIN32
    if (g_g2d && !g_viaGpu) {
        printf("--g2d needs --gpu\n");
        g_fail++;
    }
    if (g_g2d && g_viaGpu) {
        printf("G2D: %d conversions, %d bad; %.2f ms mean, %.2f ms max a conversion", g_g2dRuns, g_g2dBad,
               g_g2dRuns ? g_g2dMs / g_g2dRuns : 0.0, g_g2dMaxMs);
        if (g_g2dWorstMax) printf("; worst picture: mean err %.2f, max %d", g_g2dWorstMean, g_g2dWorstMax);
        printf("\n");
        if (g_g2dBad || g_g2dRuns != g.pictures) g_fail++;
    }
#endif
    if (g_ref) {
        printf("%d of %d pictures exact -> %s\n", g_exact, g.pictures, g_fail == 0 && g_exact == g.pictures ? "PASS" : "FAIL");
        return g_fail == 0 && g_exact == g.pictures ? 0 : 1;
    }
    printf("%d pictures decoded, %s; no reference given, so nothing is known about the pixels\n", g.pictures,
           g_fail ? "with failures" : "the engine reported no error");
    return g_fail ? 1 : 0;
}
