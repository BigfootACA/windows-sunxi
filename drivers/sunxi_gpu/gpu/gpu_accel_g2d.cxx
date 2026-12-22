/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "gpu_accel_internal.hxx"
#include "gpu_bo.hxx"
#include "gpu_log.hxx"

namespace {

/* ---- checks of a G2D escape --------------------------------------------- */

bool IsRgb(uint32_t fmt)
{
    return fmt == SUNXI_GPU_ACCEL_FMT_BGRA8 || fmt == SUNXI_GPU_ACCEL_FMT_RGB565;
}

/* Bytes per pixel of plane 0, and whether there is a UV plane at half height. */
bool FormatLayout(uint32_t fmt, ULONG *bpp0, bool *twoPlanes)
{
    switch (fmt) {
    case SUNXI_GPU_ACCEL_FMT_BGRA8:  *bpp0 = 4u; *twoPlanes = false; return true;
    case SUNXI_GPU_ACCEL_FMT_RGB565: *bpp0 = 2u; *twoPlanes = false; return true;
    case SUNXI_GPU_ACCEL_FMT_YUYV:   *bpp0 = 2u; *twoPlanes = false; return true;
    case SUNXI_GPU_ACCEL_FMT_NV12:
    case SUNXI_GPU_ACCEL_FMT_NV21:   *bpp0 = 1u; *twoPlanes = true;  return true;
    default: return false;
    }
}

struct PINNED_SURFACE {
    ULONG Handle;           /* 0 = nothing pinned */
    ULONG Bpp0;
    ULONGLONG Phys[2];      /* of each plane */
    ULONGLONG Bytes[2];     /* that the plane covers; 0 = no such plane */
};

/*
 * Pins the BO of a surface and checks that every byte of every plane lies
 * inside it. On failure nothing stays pinned.
 */
NTSTATUS PinSurface(
    SUNXI_GPU_MEM_MGR *mem,
    const SUNXI_GPU_ACCEL_SURFACE *s,
    ULONG maxWidth,
    ULONG maxHeight,
    PINNED_SURFACE *out)
{
    RtlZeroMemory(out, sizeof(*out));
    ULONG bpp0 = 0u;
    bool twoPlanes = false;
    if (!FormatLayout(s->format, &bpp0, &twoPlanes)) return STATUS_INVALID_PARAMETER;
    if (s->width == 0u || s->height == 0u || s->width > maxWidth || s->height > maxHeight) return STATUS_INVALID_PARAMETER;

    const ULONGLONG row0 = static_cast<ULONGLONG>(s->width) * bpp0;
    if (s->pitch[0] < row0 || s->pitch[0] > sunxi_gpu_accel::kMaxPitch || (s->pitch[0] % bpp0) != 0u) return STATUS_INVALID_PARAMETER;
    if ((s->offset[0] % bpp0) != 0ULL) return STATUS_INVALID_PARAMETER;
    const ULONGLONG bytes0 = static_cast<ULONGLONG>(s->height - 1u) * s->pitch[0] + row0;

    ULONGLONG bytes1 = 0ULL;
    if (twoPlanes) {
        /* 4:2:0: even size, one UV pair per two pixels, so a row is as wide as the luma row. */
        if ((s->width & 1u) != 0u || (s->height & 1u) != 0u) return STATUS_INVALID_PARAMETER;
        if (s->pitch[1] < s->width || s->pitch[1] > sunxi_gpu_accel::kMaxPitch) return STATUS_INVALID_PARAMETER;
        bytes1 = static_cast<ULONGLONG>(s->height / 2u - 1u) * s->pitch[1] + s->width;
    } else if (s->format == SUNXI_GPU_ACCEL_FMT_YUYV && (s->width & 1u) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    ULONGLONG base = 0ULL, size = 0ULL;
    const NTSTATUS st = SunxiGpuBoPinContiguous(mem, s->bo_handle, &base, &size);
    if (!NT_SUCCESS(st)) return st;

    const bool fits0 = s->offset[0] <= size && bytes0 <= size - s->offset[0];
    const bool fits1 = !twoPlanes || (s->offset[1] <= size && bytes1 <= size - s->offset[1]);
    if (!fits0 || !fits1) {
        SunxiGpuBoUnpin(mem, s->bo_handle);
        return STATUS_BUFFER_OVERFLOW;
    }

    out->Handle = s->bo_handle;
    out->Bpp0 = bpp0;
    out->Phys[0] = base + s->offset[0];
    out->Bytes[0] = bytes0;
    if (twoPlanes) {
        out->Phys[1] = base + s->offset[1];
        out->Bytes[1] = bytes1;
    }
    return STATUS_SUCCESS;
}

VOID UnpinSurface(SUNXI_GPU_MEM_MGR *mem, PINNED_SURFACE *p)
{
    if (p->Handle != 0u) {
        SunxiGpuBoUnpin(mem, p->Handle);
        p->Handle = 0u;
    }
}

bool RangesOverlap(ULONGLONG a, ULONGLONG aBytes, ULONGLONG b, ULONGLONG bBytes)
{
    return aBytes != 0ULL && bBytes != 0ULL && a < b + bBytes && b < a + aBytes;
}

/* Whether any plane of a shares a byte with any plane of b. */
bool SurfacesOverlap(const PINNED_SURFACE &a, const PINNED_SURFACE &b)
{
    for (ULONG i = 0u; i < 2u; ++i) {
        for (ULONG j = 0u; j < 2u; ++j) {
            if (RangesOverlap(a.Phys[i], a.Bytes[i], b.Phys[j], b.Bytes[j])) return true;
        }
    }
    return false;
}

bool RectInside(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const SUNXI_GPU_ACCEL_SURFACE &s)
{
    return w != 0u && h != 0u &&
           static_cast<ULONGLONG>(x) + w <= s.width &&
           static_cast<ULONGLONG>(y) + h <= s.height;
}

/* First byte and size of a rectangle of plane 0. */
VOID RectRange(const PINNED_SURFACE &p, const SUNXI_GPU_ACCEL_SURFACE &s,
               uint32_t x, uint32_t y, uint32_t w, uint32_t h, ULONGLONG *start, ULONGLONG *bytes)
{
    *start = p.Phys[0] + static_cast<ULONGLONG>(y) * s.pitch[0] + static_cast<ULONGLONG>(x) * p.Bpp0;
    *bytes = static_cast<ULONGLONG>(h - 1u) * s.pitch[0] + static_cast<ULONGLONG>(w) * p.Bpp0;
}

template <typename FN, typename DESC>
NTSTATUS CallG2d(SUNXI_GPU_ACCEL_CLIENTS *c, FN SUNXI_G2D_INTERFACE::*member, const DESC *desc)
{
    if (!c || !c->Initialized || !desc) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    NTSTATUS st = STATUS_DEVICE_NOT_READY;
    if (c->G2dBound && (c->G2dIface.*member) != nullptr) {
        st = (c->G2dIface.*member)(c->G2dIface.Header.Context, desc);
    }
    KeReleaseMutex(&c->Lock, FALSE);
    if (NT_SUCCESS(st)) {
        InterlockedIncrement64(&c->G2dJobs);
    } else {
        InterlockedIncrement64(&c->G2dFailures);
    }
    return st;
}

} // namespace

NTSTATUS SunxiGpuAccelG2dFillPhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_FILL_DESC *desc)
{
    return CallG2d(c, &SUNXI_G2D_INTERFACE::SubmitFillPhys, desc);
}

NTSTATUS SunxiGpuAccelG2dBlitPhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_BLIT_DESC *desc)
{
    return CallG2d(c, &SUNXI_G2D_INTERFACE::SubmitBlitPhys, desc);
}

NTSTATUS SunxiGpuAccelG2dBlendPhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_BLEND_DESC *desc)
{
    return CallG2d(c, &SUNXI_G2D_INTERFACE::SubmitBlendPhys, desc);
}

NTSTATUS SunxiGpuAccelG2dRotatePhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_ROT_DESC *desc)
{
    return CallG2d(c, &SUNXI_G2D_INTERFACE::SubmitRotatePhys, desc);
}

NTSTATUS SunxiGpuAccelG2dScaleCscPhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_SCALE_CSC_DESC *desc)
{
    return CallG2d(c, &SUNXI_G2D_INTERFACE::SubmitScaleCscPhys, desc);
}

/* Interface 2 video path; STATUS_NOT_SUPPORTED when the G2D driver has no interface 2. */
NTSTATUS SunxiGpuAccelG2dVideoPhys(SUNXI_GPU_ACCEL_CLIENTS *c, const SUNXI_G2D_VIDEO_DESC *desc)
{
    if (!c || !c->Initialized || !desc) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
    NTSTATUS st = STATUS_DEVICE_NOT_READY;
    if (c->G2dBound) {
        st = c->G2dIface2.SubmitVideoPhys ? c->G2dIface2.SubmitVideoPhys(c->G2dIface2.Header.Context, desc)
                                          : STATUS_NOT_SUPPORTED;
    }
    KeReleaseMutex(&c->Lock, FALSE);
    if (NT_SUCCESS(st)) {
        InterlockedIncrement64(&c->G2dJobs);
    } else {
        InterlockedIncrement64(&c->G2dFailures);
    }
    return st;
}

/*
 * One G2D operation between contiguous BOs. Everything user mode sent is
 * checked here before a physical address reaches the engine: the engine has
 * no IOMMU, so a rectangle outside its BO would be a write into somebody
 * else's memory. The BOs stay pinned until the engine is done.
 */
NTSTATUS SunxiGpuAccelEscG2d(SUNXI_GPU_ACCEL_CLIENTS *c, SUNXI_GPU_MEM_MGR *mem, const SUNXI_GPU_ESC_ACCEL_G2D *r)
{
    if (!c || !c->Initialized || !mem || !r) return STATUS_DEVICE_NOT_READY;
    if (!c->G2dBound) return STATUS_DEVICE_NOT_READY;

    /* Racy reads of what the provider reported; the call itself checks the binding again under the lock. */
    const ULONG caps = c->G2dCaps.Capabilities;
    const ULONG maxInW = sunxi_gpu_accel::MinNonZero(sunxi_gpu_accel::kMixerMaxIn, c->G2dCaps.MaxWidth);
    const ULONG maxInH = sunxi_gpu_accel::MinNonZero(sunxi_gpu_accel::kMixerMaxIn, c->G2dCaps.MaxHeight);
    const ULONG maxOutW = sunxi_gpu_accel::MinNonZero(sunxi_gpu_accel::kMixerMaxOut, c->G2dCaps.MaxWidth);
    const ULONG maxOutH = sunxi_gpu_accel::MinNonZero(sunxi_gpu_accel::kMixerMaxOut, c->G2dCaps.MaxHeight);
    const ULONG maxRot = sunxi_gpu_accel::MinNonZero(sunxi_gpu_accel::kRotateMax, c->G2dCaps.MaxRotDim);

    PINNED_SURFACE src = {}, bg = {}, dst = {};
    NTSTATUS st = STATUS_INVALID_PARAMETER;

    switch (r->op) {
    case SUNXI_GPU_ACCEL_G2D_FILL: {
        if ((caps & SUNXI_GPU_ACCEL_G2D_CAP_FILL) == 0u) { st = STATUS_NOT_SUPPORTED; break; }
        if (!IsRgb(r->dst.format)) break;
        st = PinSurface(mem, &r->dst, maxOutW, maxOutH, &dst);
        if (!NT_SUCCESS(st)) break;
        if (!RectInside(r->dst_x, r->dst_y, r->width, r->height, r->dst)) { st = STATUS_INVALID_PARAMETER; break; }
        SUNXI_G2D_FILL_DESC d = {};
        d.DstPhys = dst.Phys[0];
        d.Width = r->width;
        d.Height = r->height;
        d.DstPitch = r->dst.pitch[0];
        d.Format = r->dst.format;
        d.FillArgb = r->fill_argb;
        d.DstX = r->dst_x;
        d.DstY = r->dst_y;
        st = SunxiGpuAccelG2dFillPhys(c, &d);
        break;
    }
    case SUNXI_GPU_ACCEL_G2D_BLIT: {
        if ((caps & SUNXI_GPU_ACCEL_G2D_CAP_BLIT) == 0u) { st = STATUS_NOT_SUPPORTED; break; }
        if (!IsRgb(r->src.format) || r->src.format != r->dst.format) break;
        st = PinSurface(mem, &r->src, maxInW, maxInH, &src);
        if (!NT_SUCCESS(st)) break;
        st = PinSurface(mem, &r->dst, maxOutW, maxOutH, &dst);
        if (!NT_SUCCESS(st)) break;
        if (!RectInside(r->src_x, r->src_y, r->width, r->height, r->src) ||
            !RectInside(r->dst_x, r->dst_y, r->width, r->height, r->dst)) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        ULONGLONG sStart = 0ULL, sBytes = 0ULL, dStart = 0ULL, dBytes = 0ULL;
        RectRange(src, r->src, r->src_x, r->src_y, r->width, r->height, &sStart, &sBytes);
        RectRange(dst, r->dst, r->dst_x, r->dst_y, r->width, r->height, &dStart, &dBytes);
        if (RangesOverlap(sStart, sBytes, dStart, dBytes)) { st = STATUS_INVALID_PARAMETER; break; }
        SUNXI_G2D_BLIT_DESC d = {};
        d.SrcPhys = src.Phys[0];
        d.DstPhys = dst.Phys[0];
        d.Width = r->width;
        d.Height = r->height;
        d.SrcPitch = r->src.pitch[0];
        d.DstPitch = r->dst.pitch[0];
        d.Format = r->dst.format;
        d.SrcX = r->src_x;
        d.SrcY = r->src_y;
        d.DstX = r->dst_x;
        d.DstY = r->dst_y;
        st = SunxiGpuAccelG2dBlitPhys(c, &d);
        break;
    }
    case SUNXI_GPU_ACCEL_G2D_BLEND: {
        if ((caps & SUNXI_GPU_ACCEL_G2D_CAP_BLEND) == 0u) { st = STATUS_NOT_SUPPORTED; break; }
        if (!IsRgb(r->dst.format) || r->src.format != r->dst.format || r->bg.format != r->dst.format) break;
        if (r->src.width != r->dst.width || r->src.height != r->dst.height ||
            r->bg.width != r->dst.width || r->bg.height != r->dst.height) break;
        if (r->blend_mode > static_cast<uint32_t>(SunxiG2dBlendAdd) || r->alpha_mode > 2u || r->global_alpha > 255u) break;
        st = PinSurface(mem, &r->src, maxOutW, maxOutH, &src);
        if (!NT_SUCCESS(st)) break;
        st = PinSurface(mem, &r->bg, maxOutW, maxOutH, &bg);
        if (!NT_SUCCESS(st)) break;
        st = PinSurface(mem, &r->dst, maxOutW, maxOutH, &dst);
        if (!NT_SUCCESS(st)) break;
        /* Blending onto the background in place is the usual case: allowed only when the two are the same surface. */
        const bool inPlace = bg.Phys[0] == dst.Phys[0] && r->bg.pitch[0] == r->dst.pitch[0];
        if (SurfacesOverlap(src, dst) || (!inPlace && SurfacesOverlap(bg, dst))) { st = STATUS_INVALID_PARAMETER; break; }
        SUNXI_G2D_BLEND_DESC d = {};
        d.SrcPhys = src.Phys[0];
        d.BgPhys = bg.Phys[0];
        d.DstPhys = dst.Phys[0];
        d.Width = r->dst.width;
        d.Height = r->dst.height;
        d.SrcPitch = r->src.pitch[0];
        d.BgPitch = r->bg.pitch[0];
        d.DstPitch = r->dst.pitch[0];
        d.Format = r->dst.format;
        d.Mode = static_cast<SUNXI_G2D_BLEND_MODE>(r->blend_mode);
        d.GlobalAlpha = static_cast<uint8_t>(r->global_alpha);
        d.UseGlobalAlpha = static_cast<uint8_t>(r->alpha_mode);
        st = SunxiGpuAccelG2dBlendPhys(c, &d);
        break;
    }
    case SUNXI_GPU_ACCEL_G2D_ROTATE: {
        if ((caps & SUNXI_GPU_ACCEL_G2D_CAP_ROTATE) == 0u) { st = STATUS_NOT_SUPPORTED; break; }
        if (!IsRgb(r->src.format) || r->src.format != r->dst.format) break;
        if (r->rotate_mode > static_cast<uint32_t>(SunxiG2dFlipV)) break;
        const bool swaps = r->rotate_mode == static_cast<uint32_t>(SunxiG2dRot90) ||
                           r->rotate_mode == static_cast<uint32_t>(SunxiG2dRot270);
        if (r->dst.width != (swaps ? r->src.height : r->src.width) ||
            r->dst.height != (swaps ? r->src.width : r->src.height)) break;
        st = PinSurface(mem, &r->src, maxRot, maxRot, &src);
        if (!NT_SUCCESS(st)) break;
        st = PinSurface(mem, &r->dst, maxRot, maxRot, &dst);
        if (!NT_SUCCESS(st)) break;
        if (SurfacesOverlap(src, dst)) { st = STATUS_INVALID_PARAMETER; break; }
        SUNXI_G2D_ROT_DESC d = {};
        d.SrcPhys = src.Phys[0];
        d.DstPhys = dst.Phys[0];
        d.SrcWidth = r->src.width;
        d.SrcHeight = r->src.height;
        d.SrcPitch = r->src.pitch[0];
        d.DstPitch = r->dst.pitch[0];
        d.Format = r->src.format;
        d.Mode = static_cast<SUNXI_G2D_ROT_MODE>(r->rotate_mode);
        st = SunxiGpuAccelG2dRotatePhys(c, &d);
        break;
    }
    case SUNXI_GPU_ACCEL_G2D_SCALE_CSC: {
        if ((caps & SUNXI_GPU_ACCEL_G2D_CAP_SCALE_CSC) == 0u) { st = STATUS_NOT_SUPPORTED; break; }
        if (!IsRgb(r->dst.format) && r->dst.format != SUNXI_GPU_ACCEL_FMT_NV12) break;
        st = PinSurface(mem, &r->src, maxInW, maxInH, &src);
        if (!NT_SUCCESS(st)) break;
        st = PinSurface(mem, &r->dst, maxOutW, maxOutH, &dst);
        if (!NT_SUCCESS(st)) break;
        if (SurfacesOverlap(src, dst)) { st = STATUS_INVALID_PARAMETER; break; }
        SUNXI_G2D_SCALE_CSC_DESC d = {};
        d.SrcPhys0 = src.Phys[0];
        d.SrcPhys1 = src.Phys[1];
        d.DstPhys0 = dst.Phys[0];
        d.DstPhys1 = dst.Phys[1];
        d.SrcWidth = r->src.width;
        d.SrcHeight = r->src.height;
        d.DstWidth = r->dst.width;
        d.DstHeight = r->dst.height;
        d.SrcPitch0 = r->src.pitch[0];
        d.SrcPitch1 = r->src.pitch[1];
        d.DstPitch0 = r->dst.pitch[0];
        d.DstPitch1 = r->dst.pitch[1];
        d.SrcFormat = r->src.format;
        d.DstFormat = r->dst.format;
        d.Bt709 = (r->flags & SUNXI_GPU_ACCEL_G2D_FLAG_BT709) != 0u;
        st = SunxiGpuAccelG2dScaleCscPhys(c, &d);
        break;
    }
    default:
        st = STATUS_INVALID_PARAMETER;
        break;
    }

    UnpinSurface(mem, &src);
    UnpinSurface(mem, &bg);
    UnpinSurface(mem, &dst);

    if (!NT_SUCCESS(st)) {
        /* The engine wrappers count their own failures; these are the ones the checks refused. */
        if (st == STATUS_INVALID_PARAMETER || st == STATUS_BUFFER_OVERFLOW || st == STATUS_NOT_FOUND ||
            st == STATUS_INVALID_DEVICE_REQUEST || st == STATUS_NOT_SUPPORTED) {
            InterlockedIncrement64(&c->G2dFailures);
        }
        static volatile LONG logged = 0;
        const LONG n = InterlockedIncrement(&logged);
        if (n <= 16 || (n & 1023) == 0) {
            SunxiGpuLog(
                "SUNXI_GPU: accel: G2D op %u failed 0x%08lx (#%ld): src bo %u %ux%u fmt %u, dst bo %u %ux%u fmt %u, rect %u,%u -> %u,%u %ux%u\n",
                r->op, static_cast<ULONG>(st), n,
                r->src.bo_handle, r->src.width, r->src.height, r->src.format,
                r->dst.bo_handle, r->dst.width, r->dst.height, r->dst.format,
                r->src_x, r->src_y, r->dst_x, r->dst_y, r->width, r->height);
        }
    }
    return st;
}
