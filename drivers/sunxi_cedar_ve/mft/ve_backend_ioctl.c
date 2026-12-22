/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ve_backend over sunxi_cedar_ve's bring-up IOCTLs (sunxi_cedar_ve_ioctl.h).
 *
 * The sequence, the buffer layout and the checks are those of
 * tools/ve-h264-test.c, which decoded 8 test streams pixel-exact on the
 * board: find the device interface with CM_Get_Device_Interface_ListW,
 * CreateFileW with share mode 0, QUERY and CONFIGURE for every stream
 * geometry, DECODE_SLICE with SUNXI_VE_H264_DECODE_SLICE followed by the
 * NAL unit, READ_FRAME of the whole coded frame and a crop here. The
 * tool's printf lines are the error texts here, word for word where they
 * apply.
 *
 * One difference: the driver keeps one pool and one configuration for the
 * device, not per handle, and does not refuse a second handle (no
 * exclusive flag, no create callback in driver.c). Two decoders on the
 * engine would reconfigure each other's pool. So open() first takes a
 * named semaphore with a count of 1, which every instance of this back end
 * (in any process of any session) asks for, and reports VE_BACKEND_BUSY if
 * another has it. ve-h264-test.exe does not take it.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <stdlib.h>
#include <string.h>
#include "../sunxi_cedar_ve_ioctl.h"
#include "ve_backend.h"

#define VE_ENGINE_LOCK_NAME L"Global\\sunxi_cedar_ve.h264_decoder"

typedef struct {
    ve_backend base;
    uint32_t quirks;
    HANDLE dev;
    HANDLE engineLock;          /* the named semaphore, held while dev is open */
    uint8_t *ioBuf;             /* SUNXI_VE_H264_DECODE_SLICE + the NAL unit */
    uint32_t maxNal;
    uint8_t *frame;             /* one coded frame from READ_FRAME */
    uint32_t frameBytes;
    uint32_t widthMbs;
    int configured;
} IOCTL_BACKEND;

static IOCTL_BACKEND *Self(ve_backend *b) { return (IOCTL_BACKEND *)b; }

static void CloseDevice(IOCTL_BACKEND *s)
{
    if (s->dev != INVALID_HANDLE_VALUE) CloseHandle(s->dev);
    s->dev = INVALID_HANDLE_VALUE;
    if (s->engineLock) {
        ReleaseSemaphore(s->engineLock, 1, NULL);
        CloseHandle(s->engineLock);
        s->engineLock = NULL;
    }
    s->configured = 0;
}

static int OpenEngineLock(IOCTL_BACKEND *s)
{
    /* Global\ so that decoders in other sessions count too; if that is refused (an app container), Local\. */
    HANDLE h = CreateSemaphoreW(NULL, 1, 1, VE_ENGINE_LOCK_NAME);
    if (!h) h = CreateSemaphoreW(NULL, 1, 1, L"Local\\sunxi_cedar_ve.h264_decoder");
    if (!h) {
        ve_backend_set_error(&s->base, "cannot create the engine lock (error %lu)", GetLastError());
        return VE_BACKEND_ERR;
    }
    if (WaitForSingleObject(h, 0) != WAIT_OBJECT_0) {
        CloseHandle(h);
        ve_backend_set_error(&s->base, "the video engine is in use by another decoder (engine lock held)");
        return VE_BACKEND_BUSY;
    }
    s->engineLock = h;
    return VE_BACKEND_OK;
}

static int IoOpen(ve_backend *b)
{
    IOCTL_BACKEND *s = Self(b);
    if (s->dev != INVALID_HANDLE_VALUE) return VE_BACKEND_OK;
    int rc = OpenEngineLock(s);
    if (rc != VE_BACKEND_OK) return rc;

    /* as OpenVe() of ve-h264-test.c */
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, (LPGUID)&GUID_DEVINTERFACE_SUNXI_CEDAR_VE, NULL,
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || len < 2) {
        CloseDevice(s);
        ve_backend_set_error(b, "cannot open the video engine: no sunxi_cedar_ve device interface is present "
                                "(is sunxi_cedar_ve started?)");
        return VE_BACKEND_NO_DEVICE;
    }
    WCHAR *list = (WCHAR *)calloc(len, sizeof(WCHAR));
    if (!list) {
        CloseDevice(s);
        ve_backend_set_error(b, "out of memory");
        return VE_BACKEND_NO_MEMORY;
    }
    HANDLE h = INVALID_HANDLE_VALUE;
    DWORD err = ERROR_FILE_NOT_FOUND;
    if (CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_SUNXI_CEDAR_VE, NULL, list, len,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS && list[0]) {
        h = CreateFileW(list, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) err = GetLastError();
    }
    free(list);
    if (h == INVALID_HANDLE_VALUE) {
        CloseDevice(s);
        ve_backend_set_error(b, "cannot open the video engine (error %lu): is sunxi_cedar_ve started, and is this "
                                "an elevated process?", err);
        return err == ERROR_ACCESS_DENIED ? VE_BACKEND_ACCESS_DENIED :
               err == ERROR_SHARING_VIOLATION || err == ERROR_BUSY ? VE_BACKEND_BUSY : VE_BACKEND_NO_DEVICE;
    }
    s->dev = h;
    s->configured = 0;
    return VE_BACKEND_OK;
}

static int IoQuery(ve_backend *b, ve_backend_info *info)
{
    IOCTL_BACKEND *s = Self(b);
    if (s->dev == INVALID_HANDLE_VALUE) {
        ve_backend_set_error(b, "the video engine is not open");
        return VE_BACKEND_ERR;
    }
    SUNXI_VE_QUERY_OUT q;
    DWORD got = 0;
    if (!DeviceIoControl(s->dev, IOCTL_SUNXI_VE_QUERY, NULL, 0, &q, sizeof(q), &got, NULL) || got != sizeof(q)) {
        ve_backend_set_error(b, "query failed: %lu", GetLastError());
        return VE_BACKEND_ERR;
    }
    memset(info, 0, sizeof(*info));
    info->abi = q.Abi;
    info->supported_codecs = q.SupportedCodecs;
    info->ip_version = q.IpVersion;
    info->quirks = q.Quirks;
    info->pool_bytes = q.PoolBytes;
    info->max_nal_bytes = q.MaxBitstreamBytes;
    info->slices_completed = q.SlicesCompleted;
    info->faults = q.Faults;
    return VE_BACKEND_OK;
}

/* DeviceConfigure() of ve-h264-test.c */
static int IoConfigure(ve_backend *b, ve_backend_config *cfg)
{
    IOCTL_BACKEND *s = Self(b);
    s->configured = 0;
    ve_backend_info q;
    int rc = IoQuery(b, &q);
    if (rc != VE_BACKEND_OK) return rc;
    if (q.abi != SUNXI_VE_IOCTL_ABI) {
        ve_backend_set_error(b, "the driver has interface %u; this decoder is built for interface %u", q.abi,
                             SUNXI_VE_IOCTL_ABI);
        return VE_BACKEND_UNSUPPORTED;
    }
    s->maxNal = q.max_nal_bytes;
    cfg->ip_version = q.ip_version;

    SUNXI_VE_H264_CONFIGURE c;
    memset(&c, 0, sizeof(c));
    c.PicWidthInMbs = cfg->width_mbs;
    c.PicHeightInMapUnits = cfg->height_map_units;
    c.FrameMbsOnly = cfg->frame_mbs_only;
    c.Direct8x8Inference = cfg->direct_8x8_inference;
    c.Frames = cfg->slots;
    c.Quirks = s->quirks;
    DWORD got = 0;
    if (!DeviceIoControl(s->dev, IOCTL_SUNXI_VE_H264_CONFIGURE, &c, sizeof(c), &c, sizeof(c), &got, NULL)) {
        ve_backend_set_error(b, "configure failed: %lu", GetLastError());
        return VE_BACKEND_ERR;
    }
    cfg->slots_granted = c.Frames;
    cfg->quirks_in_effect = c.Quirks;
    if (c.Frames < cfg->slots) {
        ve_backend_set_error(b, "the stream needs %u frame slots; the driver's pool holds %lu at this size", cfg->slots,
                             c.Frames);
        return VE_BACKEND_UNSUPPORTED;
    }
    if (c.FrameBytes != cfg->frame_bytes) {
        ve_backend_set_error(b, "frame size disagrees: %lu here %u", c.FrameBytes, cfg->frame_bytes);
        return VE_BACKEND_ERR;
    }
    free(s->ioBuf);             /* configured again: the stream changed its size */
    free(s->frame);
    s->ioBuf = (uint8_t *)malloc(sizeof(SUNXI_VE_H264_DECODE_SLICE) + s->maxNal);
    s->frame = (uint8_t *)malloc(cfg->frame_bytes);
    if (!s->ioBuf || !s->frame) {
        ve_backend_set_error(b, "out of memory");
        return VE_BACKEND_NO_MEMORY;
    }
    s->frameBytes = cfg->frame_bytes;
    s->widthMbs = cfg->width_mbs;
    s->configured = 1;
    return VE_BACKEND_OK;
}

/* DeviceDecode() of ve-h264-test.c */
static int IoDecodeSlice(ve_backend *b, const SUNXI_VE_H264_PARAMS *p, const uint8_t *nal, size_t nalBytes,
                         uint32_t headerBits, ve_slice_result *out)
{
    IOCTL_BACKEND *s = Self(b);
    ve_slice_result dummy;
    if (!out) out = &dummy;
    memset(out, 0, sizeof(*out));
    if (!s->configured) {
        ve_backend_set_error(b, "slice before the engine was configured");
        return VE_BACKEND_ERR;
    }
    if (nalBytes > s->maxNal) {
        ve_backend_set_error(b, "slice of %zu bytes: more than the driver takes (%u)", nalBytes, s->maxNal);
        return VE_BACKEND_ERR;
    }
    SUNXI_VE_H264_DECODE_SLICE *req = (SUNXI_VE_H264_DECODE_SLICE *)s->ioBuf;
    req->NalBytes = (ULONG)nalBytes;
    req->SliceDataBitOffset = headerBits;
    req->Params = *p;
    memcpy(s->ioBuf + sizeof(*req), nal, nalBytes);

    SUNXI_VE_H264_DECODE_RESULT res;
    DWORD got = 0;
    LARGE_INTEGER t0, t1, f;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    const BOOL ok = DeviceIoControl(s->dev, IOCTL_SUNXI_VE_H264_DECODE_SLICE, s->ioBuf,
                                    (DWORD)(sizeof(*req) + nalBytes), &res, sizeof(res), &got, NULL);
    QueryPerformanceCounter(&t1);
    out->ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
    if (!ok || got != sizeof(res)) {
        ve_backend_set_error(b, "decode request failed: %lu", GetLastError());
        return VE_BACKEND_ERR;
    }
    out->check = res.Check;
    out->irq_status = res.IrqStatus;
    out->decoded_mbs = res.DecodedMbs;
    if (res.Check != 0) {
        static const char *const names[] = { "ok", "bad argument", "unsupported", "address above 4 GiB",
                                             "bad alignment", "value out of range", "bad frame slot" };
        ve_backend_set_error(b, "the driver refused the slice: %s", res.Check < 7 ? names[res.Check] : "?");
        return VE_BACKEND_ERR;
    }
    if ((res.IrqStatus & 7u) != 1u) {
        ve_backend_set_error(b, "engine status 0x%lx (%s), %lu macroblocks", res.IrqStatus,
                             res.IrqStatus == 0 ? "no interrupt within the time limit" :
                             (res.IrqStatus & 2u) ? "decode error" : "wants more data", res.DecodedMbs);
        return VE_BACKEND_ERR;
    }
    return VE_BACKEND_OK;
}

/* DeviceReadFrame() and CropFrame() of ve-h264-test.c, into the caller's planes */
static int IoReadFrame(ve_backend *b, uint32_t slot, const ve_crop *crop, uint8_t *y, size_t yPitch, uint8_t *uv,
                       size_t uvPitch)
{
    IOCTL_BACKEND *s = Self(b);
    if (!s->configured) {
        ve_backend_set_error(b, "frame read before the engine was configured");
        return VE_BACKEND_ERR;
    }
    const uint32_t cw = s->widthMbs * 16u;
    const uint32_t ch = s->frameBytes / 3u * 2u / cw;
    if (crop->x + crop->width > cw || crop->y + crop->height > ch || (crop->y | crop->height) & 1u ||
        yPitch < crop->width || uvPitch < crop->width) {
        ve_backend_set_error(b, "crop %ux%u at %u,%u does not fit the %ux%u frame or the pitch", crop->width,
                             crop->height, crop->x, crop->y, cw, ch);
        return VE_BACKEND_ERR;
    }
    SUNXI_VE_H264_READ_FRAME in = { (ULONG)slot };
    DWORD got = 0;
    if (!DeviceIoControl(s->dev, IOCTL_SUNXI_VE_H264_READ_FRAME, &in, sizeof(in), s->frame, s->frameBytes, &got,
                         NULL) || got != s->frameBytes) {
        ve_backend_set_error(b, "reading frame slot %u failed: %lu", slot, GetLastError());
        return VE_BACKEND_ERR;
    }
    for (uint32_t r = 0; r < crop->height; ++r) {
        memcpy(y + (size_t)r * yPitch, s->frame + (size_t)(crop->y + r) * cw + crop->x, crop->width);
    }
    const uint8_t *chroma = s->frame + (size_t)cw * ch;
    for (uint32_t r = 0; r < crop->height / 2u; ++r) {
        memcpy(uv + (size_t)r * uvPitch, chroma + (size_t)(crop->y / 2u + r) * cw + crop->x, crop->width);
    }
    return VE_BACKEND_OK;
}

static void IoClose(ve_backend *b)
{
    CloseDevice(Self(b));
}

static void IoDestroy(ve_backend *b)
{
    IOCTL_BACKEND *s = Self(b);
    CloseDevice(s);
    free(s->ioBuf);
    free(s->frame);
    free(s);
}

static const ve_backend_ops kIoctlOps = { IoOpen, IoQuery, IoConfigure, IoDecodeSlice, IoReadFrame, IoClose, IoDestroy };

int ve_backend_ioctl_create(uint32_t quirks, ve_backend **out)
{
    *out = NULL;
    IOCTL_BACKEND *s = (IOCTL_BACKEND *)calloc(1, sizeof(*s));
    if (!s) return VE_BACKEND_NO_MEMORY;
    s->base.ops = &kIoctlOps;
    s->quirks = quirks;
    s->dev = INVALID_HANDLE_VALUE;
    *out = &s->base;
    return VE_BACKEND_OK;
}
