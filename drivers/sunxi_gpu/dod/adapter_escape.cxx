/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "adapter_internal.hxx"
#include "de352_wb.hxx"
#include "../gpu/wddm_render_ddi.hxx"

static NTSTATUS HandleDisplayPlanesEscape(Adapter *a, PVOID buf, ULONG bytes)
{
    if (!buf || bytes < sizeof(SUNXI_GPU_ESC_HEADER)) return STATUS_BUFFER_TOO_SMALL;
    auto *hdr = static_cast<SUNXI_GPU_ESC_HEADER *>(buf);
    if (hdr->magic != SUNXI_GPU_UAPI_MAGIC || hdr->version != SUNXI_GPU_UAPI_VERSION) {
        return STATUS_INVALID_PARAMETER;
    }

    LifecycleGuard guard(a);
    if (!a->Started || !a->AdapterD0) return STATUS_DEVICE_NOT_READY;

    if (hdr->op == SunxiGpuEscDisplayPlanesQuery) {
        if (bytes < sizeof(SUNXI_GPU_ESC_DISPLAY_PLANES_QUERY)) return STATUS_BUFFER_TOO_SMALL;
        auto *q = static_cast<SUNXI_GPU_ESC_DISPLAY_PLANES_QUERY *>(buf);
        if (q->source_id >= a->SourceCount) return STATUS_INVALID_PARAMETER;

        const SourceSlot &src = a->Sources[q->source_id];
        q->max_planes = (q->source_id == 0u) ? DE352_MAX_PLANES_PER_DISP : 1u;
        q->active_overlays = src.OverlayCount;
        q->hw_cursor_enabled = (q->source_id == 0u &&
                                SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR) &&
                                a->Pipe.MappedAll) ? 1u : 0u;
        q->hw_cursor_visible = (src.Cursor.Visible && src.Cursor.HasShape) ? 1u : 0u;
        q->max_cursor_dim = DE352_MAX_CURSOR_DIM;
        q->supported_formats =
            (1u << De352FmtArgb8888) | (1u << De352FmtAbgr8888) |
            (1u << De352FmtXrgb8888) | (1u << De352FmtXbgr8888) |
            (1u << De352FmtRgb565)   |
            ((q->source_id == 0u) ? ((1u << De352FmtNv12) | (1u << De352FmtNv21) | (1u << De352FmtYuyv)) : 0u);
        ULONG mpoDiag = 0u, mpoChecks = 0u, mpoCheckNo = 0u, mpoFlips = 0u, mpoMulti = 0u, mpoRejCode = 0u, mpoRejAux = 0u;
        SunxiGpuWddmMpoGetStats(&mpoDiag, &mpoChecks, &mpoCheckNo, &mpoFlips, &mpoMulti, &mpoRejCode, &mpoRejAux);
        q->hdr.reserved = mpoDiag;
        if (bytes >= sizeof(SUNXI_GPU_ESC_DISPLAY_PLANES_QUERY) + 24u) {
            auto *extra = reinterpret_cast<ULONG *>(static_cast<UCHAR *>(buf) + sizeof(SUNXI_GPU_ESC_DISPLAY_PLANES_QUERY));
            extra[0] = mpoChecks;
            extra[1] = mpoCheckNo;
            extra[2] = mpoFlips;
            extra[3] = mpoMulti;
            extra[4] = mpoRejCode;
            extra[5] = mpoRejAux;
        }
        q->hdr.status = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    }

    if (hdr->op == SunxiGpuEscDisplayPlanesCommit) {
        /*
         * Raw physical-address DE352 overlay programming is a diagnostic hook only;
         * production multi-plane overlays flow strictly through WDDM MPO3 DDIs.
         * Accepting arbitrary user-supplied physical addresses in production allows
         * unprivileged processes to trigger DE352 DMA bus faults / SoC lockups.
         */
        if ((g_SunxiGpuDebugEscapes & 1u) == 0u) {
            hdr->status = static_cast<uint32_t>(STATUS_ACCESS_DENIED);
            return STATUS_ACCESS_DENIED;
        }
        if (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES) || !a->Pipe.MappedAll) {
            return STATUS_NOT_SUPPORTED;
        }
        if (bytes < sizeof(SUNXI_GPU_ESC_DISPLAY_PLANES_COMMIT)) return STATUS_BUFFER_TOO_SMALL;
        auto *c = static_cast<SUNXI_GPU_ESC_DISPLAY_PLANES_COMMIT *>(buf);
        if (c->source_id >= a->SourceCount || c->overlay_count > DE352_MAX_PLANES_PER_DISP) {
            return STATUS_INVALID_PARAMETER;
        }

        DE352_PLANE_DESC parsed[DE352_MAX_PLANES_PER_DISP] = {};
        for (ULONG i = 0; i < c->overlay_count; ++i) {
            const SUNXI_GPU_ESC_PLANE_ITEM &it = c->overlays[i];
            if (it.channel > static_cast<ULONG>(De352ChanUi3) ||
                it.format > static_cast<ULONG>(De352FmtAbgr2101010)) {
                return STATUS_INVALID_PARAMETER;
            }
            if (it.enabled != 0u) {
                if (it.src_w == 0u || it.src_h == 0u || it.src_w > 8192u || it.src_h > 8192u ||
                    it.dst_w == 0u || it.dst_h == 0u || it.dst_w > 8192u || it.dst_h > 8192u ||
                    it.src_x > 8192u || it.src_y > 8192u ||
                    it.pitch[0] == 0u || it.pitch[0] > 65536u || it.pitch[1] > 65536u ||
                    it.phys_addr[0] < 0x40000000ULL || it.phys_addr[0] >= 0x1000000000ULL ||
                    (it.phys_addr[1] != 0ULL && (it.phys_addr[1] < 0x40000000ULL || it.phys_addr[1] >= 0x1000000000ULL))) {
                    return STATUS_INVALID_PARAMETER;
                }
            }
            parsed[i].enabled = (it.enabled != 0u);
            parsed[i].channel = static_cast<DE352_CHANNEL_ID>(it.channel);
            parsed[i].format = static_cast<DE352_PIXEL_FORMAT>(it.format);
            parsed[i].z_order = it.z_order;
            parsed[i].global_alpha = static_cast<uint8_t>(it.global_alpha & 0xFFu);
            parsed[i].ignore_pixel_alpha = (it.flags & 1u) != 0u;
            parsed[i].premultiplied = (it.flags & 2u) != 0u;
            parsed[i].src_x = it.src_x;
            parsed[i].src_y = it.src_y;
            parsed[i].src_w = it.src_w;
            parsed[i].src_h = it.src_h;
            parsed[i].dst_x = it.dst_x;
            parsed[i].dst_y = it.dst_y;
            parsed[i].dst_w = it.dst_w;
            parsed[i].dst_h = it.dst_h;
            parsed[i].phys_addr[0] = it.phys_addr[0];
            parsed[i].phys_addr[1] = it.phys_addr[1];
            parsed[i].pitch[0] = it.pitch[0];
            parsed[i].pitch[1] = it.pitch[1];
        }

        SourceSlot &src = a->Sources[c->source_id];
        const ULONG outW = src.Layout.width ? src.Layout.width : a->GopTiming.width;
        const ULONG outH = src.Layout.height ? src.Layout.height : a->GopTiming.height;
        const ULONGLONG priPhys = src.ActivePhys ? src.ActivePhys : a->Firmware.Base;
        const ULONG priPitch = src.Layout.pitch ? src.Layout.pitch : a->Firmware.Pitch;

        NTSTATUS vs = De352MpoValidateOverlays(c->source_id, outW, outH, priPhys, priPitch, parsed, c->overlay_count);
        if (!NT_SUCCESS(vs)) {
            c->hdr.status = static_cast<uint32_t>(vs);
            return vs;
        }

        RtlCopyMemory(src.Overlays, parsed, sizeof(parsed));
        src.OverlayCount = c->overlay_count;
        NTSTATUS as = ReapplySourcePlanes(a, c->source_id);
        c->hdr.status = static_cast<uint32_t>(as);
        return as;
    }

    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS HandleDisplayWritebackEscape(Adapter *a, void *buf, ULONG bytes)
{
    if (!a || !buf || bytes < sizeof(SUNXI_GPU_ESC_DISPLAY_WRITEBACK)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    auto *w = static_cast<SUNXI_GPU_ESC_DISPLAY_WRITEBACK *>(buf);
    if (w->hdr.magic != SUNXI_GPU_UAPI_MAGIC ||
        w->hdr.version != SUNXI_GPU_UAPI_VERSION ||
        w->hdr.op != SunxiGpuEscDisplayWriteback) {
        return STATUS_INVALID_PARAMETER;
    }

    /*
     * Hardware display write-back captures the active desktop framebuffer
     * directly from DE352. Deny by default so unprivileged processes cannot
     * read screen contents; production capture uses DXGI Desktop Duplication.
     */
    if ((g_SunxiGpuDebugEscapes & 1u) == 0u) {
        w->hdr.status = static_cast<uint32_t>(STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    LifecycleGuard guard(a);
    if (!a->Started || !a->AdapterD0) {
        w->hdr.status = static_cast<uint32_t>(STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }
    if (!a->Pipe.MappedAll || !a->Pipe.De) {
        w->hdr.status = static_cast<uint32_t>(STATUS_NOT_SUPPORTED);
        return STATUS_NOT_SUPPORTED;
    }

    const ULONG disp = w->disp_index;
    if (disp >= a->SourceCount || disp > 1u) {
        w->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    const SourceSlot &src = a->Sources[disp];
    ULONG inW = src.Layout.width ? src.Layout.width : a->GopTiming.width;
    ULONG inH = src.Layout.height ? src.Layout.height : a->GopTiming.height;
    for (ULONG oi = 0; oi < a->OutputCount; ++oi) {
        if (a->Outputs[oi].Present && a->Outputs[oi].Connected &&
            a->Outputs[oi].BoundSource == disp &&
            a->Outputs[oi].CurrentTiming.width > 0u && a->Outputs[oi].CurrentTiming.height > 0u) {
            inW = a->Outputs[oi].CurrentTiming.width;
            inH = a->Outputs[oi].CurrentTiming.height;
            break;
        }
    }
    if (inW == 0u || inH == 0u || inW > 8192u || inH > 8192u) {
        w->hdr.status = static_cast<uint32_t>(STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }
    w->active_width = inW;
    w->active_height = inH;

    const ULONG cropX = w->crop_x;
    const ULONG cropY = w->crop_y;
    if (cropX >= inW || cropY >= inH) {
        w->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    const ULONG cropW = w->crop_width ? w->crop_width : (inW - cropX);
    const ULONG cropH = w->crop_height ? w->crop_height : (inH - cropY);
    if (cropW == 0u || cropH == 0u || cropW > inW - cropX || cropH > inH - cropY) {
        w->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    ULONG outW = w->out_width ? w->out_width : (cropW > 2048u ? 2048u : cropW);
    ULONG outH = w->out_height ? w->out_height : ((outW == cropW) ? cropH : (cropH * outW) / cropW);
    if (outW == 0u || outH == 0u || outW > 2048u || outW > cropW || outH > cropH) {
        w->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    const DE352_WB_FORMAT fmt = static_cast<DE352_WB_FORMAT>(w->format ? w->format : De352WbFmtArgb8888);
    if (fmt != De352WbFmtArgb8888 && fmt != De352WbFmtAbgr8888 &&
        fmt != De352WbFmtRgb888 && fmt != De352WbFmtBgr888 &&
        fmt != De352WbFmtNv12 && fmt != De352WbFmtNv21 && fmt != De352WbFmtYuv420P) {
        w->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    const bool isYuv = (fmt == De352WbFmtNv12 || fmt == De352WbFmtNv21 || fmt == De352WbFmtYuv420P);
    if (isYuv) {
        outW &= ~1u;
        outH &= ~1u;
        if (outW == 0u || outH == 0u) {
            w->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
            return STATUS_INVALID_PARAMETER;
        }
    }

    ULONG bpp = 4u;
    if (fmt == De352WbFmtRgb888 || fmt == De352WbFmtBgr888) bpp = 3u;
    else if (isYuv) bpp = 1u;

    const ULONG minPitch0 = outW * bpp;
    ULONG pitch0 = w->out_pitch0 ? w->out_pitch0 : ((minPitch0 + 63u) & ~63u);
    if (pitch0 < minPitch0 || pitch0 > 65536u) {
        w->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    ULONG pitch1 = 0u;
    SIZE_T plane0Bytes = static_cast<SIZE_T>(pitch0) * outH;
    SIZE_T plane1Bytes = 0u;
    SIZE_T plane2Bytes = 0u;
    if (fmt == De352WbFmtNv12 || fmt == De352WbFmtNv21) {
        pitch1 = w->out_pitch1 ? w->out_pitch1 : pitch0;
        if (pitch1 < outW || pitch1 > 65536u) {
            w->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
            return STATUS_INVALID_PARAMETER;
        }
        plane1Bytes = static_cast<SIZE_T>(pitch1) * (outH / 2u);
    } else if (fmt == De352WbFmtYuv420P) {
        pitch1 = w->out_pitch1 ? w->out_pitch1 : ((outW / 2u + 31u) & ~31u);
        if (pitch1 < (outW / 2u) || pitch1 > 65536u) {
            w->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
            return STATUS_INVALID_PARAMETER;
        }
        plane1Bytes = static_cast<SIZE_T>(pitch1) * (outH / 2u);
        plane2Bytes = plane1Bytes;
    }
    const SIZE_T totalBytes = plane0Bytes + plane1Bytes + plane2Bytes;
    if (totalBytes == 0u || totalBytes > 32u * 1024u * 1024u) {
        w->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    w->out_width = outW;
    w->out_height = outH;
    w->out_pitch0 = pitch0;
    w->out_pitch1 = pitch1;

    ULONGLONG dstPhys = 0ULL;
    PVOID tmpAlloc = nullptr;
    PMDL tmpMdl = nullptr;
    ULONG tmpIova = 0u;
    ULONG tmpIovaPages = 0u;
    ULONG boTempIova = 0u;
    ULONG boTempPages = 0u;
    bool pinnedBo = false;

    if (w->bo_handle != 0u) {
        ULONGLONG boAddr = 0ULL, boBytes = 0ULL;
        NTSTATUS ps = SunxiGpuBoPinDisplay(&a->Gpu.Mem, w->bo_handle, &boAddr, &boBytes, &boTempIova, &boTempPages);
        if (!NT_SUCCESS(ps)) {
            w->hdr.status = static_cast<uint32_t>(ps);
            return ps;
        }
        if (w->bo_offset > boBytes || totalBytes > boBytes - w->bo_offset) {
            SunxiGpuBoUnpinDisplay(&a->Gpu.Mem, w->bo_handle, boTempIova, boTempPages);
            w->hdr.status = static_cast<uint32_t>(STATUS_BUFFER_TOO_SMALL);
            return STATUS_BUFFER_TOO_SMALL;
        }
        dstPhys = boAddr + w->bo_offset;
        pinnedBo = true;
    } else {
        const ULONG_PTR userEnd = static_cast<ULONG_PTR>(w->user_dst_va) + totalBytes;
        if (w->user_dst_va == 0ULL || w->user_dst_bytes < totalBytes ||
            userEnd < static_cast<ULONG_PTR>(w->user_dst_va) ||
            userEnd > static_cast<ULONG_PTR>(MmUserProbeAddress)) {
            w->hdr.status = static_cast<uint32_t>(STATUS_INVALID_USER_BUFFER);
            return STATUS_INVALID_USER_BUFFER;
        }
        if (SunxiGpuDisplayTranslating()) {
            /*
             * DE0 master is translating through sunxi_iommu: map a temporary
             * scattered WC MDL (<= 16 GiB IOMMU physical limit) at a 32-bit
             * IOVA so DE352 RTWB DMA writes land directly in DRAM without
             * needing a large contiguous physical run or leaking identity maps.
             */
            const SIZE_T alignedTotal = (totalBytes + PAGE_SIZE - 1u) & ~(static_cast<SIZE_T>(PAGE_SIZE) - 1u);
            const ULONG pages = static_cast<ULONG>(alignedTotal / PAGE_SIZE);
            PHYSICAL_ADDRESS low = {}, high = {}, skip = {};
            high.QuadPart = 0x3FFFFFFFFLL; /* 16 GiB IOMMU physical ceiling */
            tmpMdl = MmAllocatePagesForMdlEx(low, high, skip, alignedTotal, MmWriteCombined, MM_ALLOCATE_FULLY_REQUIRED);
            if (!tmpMdl || MmGetMdlByteCount(tmpMdl) < alignedTotal) {
                if (tmpMdl) {
                    MmFreePagesFromMdl(tmpMdl);
                    ExFreePool(tmpMdl);
                    tmpMdl = nullptr;
                }
                w->hdr.status = static_cast<uint32_t>(STATUS_INSUFFICIENT_RESOURCES);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            NTSTATUS ms = SunxiGpuIommuMapPages(MmGetMdlPfnArray(tmpMdl), pages, &tmpIova);
            if (!NT_SUCCESS(ms) || tmpIova == 0u) {
                MmFreePagesFromMdl(tmpMdl);
                ExFreePool(tmpMdl);
                tmpMdl = nullptr;
                w->hdr.status = static_cast<uint32_t>(NT_SUCCESS(ms) ? STATUS_INSUFFICIENT_RESOURCES : ms);
                return NT_SUCCESS(ms) ? STATUS_INSUFFICIENT_RESOURCES : ms;
            }
            tmpIovaPages = pages;
            dstPhys = tmpIova;
        } else {
            PHYSICAL_ADDRESS low = {}, high = {}, boundary = {};
            high.QuadPart = 0xFFFFFFFFLL;
            tmpAlloc = MmAllocateContiguousMemorySpecifyCache(totalBytes, low, high, boundary, MmWriteCombined);
            if (!tmpAlloc) {
                high.QuadPart = 0xFFFFFFFFFFLL; /* 40-bit A733 DRAM fallback */
                tmpAlloc = MmAllocateContiguousMemorySpecifyCache(totalBytes, low, high, boundary, MmWriteCombined);
            }
            if (!tmpAlloc) {
                w->hdr.status = static_cast<uint32_t>(STATUS_INSUFFICIENT_RESOURCES);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            dstPhys = static_cast<ULONGLONG>(MmGetPhysicalAddress(tmpAlloc).QuadPart);
        }
    }

    DE352_WB_REQUEST req = {};
    req.DispIndex = disp;
    req.InWidth = inW;
    req.InHeight = inH;
    req.CropX = cropX;
    req.CropY = cropY;
    req.CropWidth = cropW;
    req.CropHeight = cropH;
    req.OutWidth = outW;
    req.OutHeight = outH;
    req.Format = fmt;
    req.OutPhys[0] = dstPhys;
    req.OutPhys[1] = plane1Bytes ? (dstPhys + plane0Bytes) : 0ULL;
    req.OutPhys[2] = plane2Bytes ? (dstPhys + plane0Bytes + plane1Bytes) : 0ULL;
    req.OutPitch[0] = pitch0;
    req.OutPitch[1] = pitch1;
    req.TimeoutMs = 150u;
    req.FromDisp = (w->flags & 1u) != 0u;
    req.Flags = w->flags;

    DE352_WB_RESULT res = {};
    NTSTATUS capStatus = De352WritebackCapture(a->Pipe.De, &req, &res);
    w->wb_raw_status = res.RawStatus;
    w->elapsed_us = res.ElapsedUs;

    if (NT_SUCCESS(capStatus) && (tmpAlloc || tmpMdl)) {
        PVOID srcSys = tmpAlloc;
        if (!srcSys && tmpMdl) {
            srcSys = MmGetSystemAddressForMdlSafe(tmpMdl, NormalPagePriority | MdlMappingNoExecute);
            if (!srcSys) capStatus = STATUS_INSUFFICIENT_RESOURCES;
        }
        if (NT_SUCCESS(capStatus) && srcSys) {
            __try {
                ProbeForWrite(reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(w->user_dst_va)), totalBytes, 1);
                RtlCopyMemory(reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(w->user_dst_va)), srcSys, totalBytes);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                capStatus = GetExceptionCode();
            }
        }
    }

    if (pinnedBo) SunxiGpuBoUnpinDisplay(&a->Gpu.Mem, w->bo_handle, boTempIova, boTempPages);
    if (tmpIova && tmpIovaPages) SunxiGpuIommuUnmapPages(tmpIova, tmpIovaPages);
    if (tmpMdl) {
        MmFreePagesFromMdl(tmpMdl);
        ExFreePool(tmpMdl);
    }
    if (tmpAlloc) MmFreeContiguousMemory(tmpAlloc);

    w->hdr.status = static_cast<uint32_t>(capStatus);
    return STATUS_SUCCESS;
}

static NTSTATUS HandleDisplayQueryEscape(Adapter *a, PVOID data, ULONG size)
{
    if (!a || !data || size < sizeof(SUNXI_GPU_ESC_DISPLAY_QUERY)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    auto *q = static_cast<SUNXI_GPU_ESC_DISPLAY_QUERY *>(data);
    if (q->hdr.magic != SUNXI_GPU_UAPI_MAGIC ||
        q->hdr.version != SUNXI_GPU_UAPI_VERSION ||
        q->hdr.op != SunxiGpuEscDisplayQuery) {
        return STATUS_INVALID_PARAMETER;
    }
    const ULONG disp = q->disp_index;
    if (disp >= a->SourceCount) {
        q->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
        return STATUS_SUCCESS;
    }

    LifecycleGuard guard(a);
    const SourceSlot &src = a->Sources[disp];
    q->feature_mask = a->FeatureMask;
    q->active_width = src.Layout.width ? src.Layout.width : a->GopTiming.width;
    q->active_height = src.Layout.height ? src.Layout.height : a->GopTiming.height;

    q->cursor_allocated = src.Cursor.Allocated ? 1u : 0u;
    q->cursor_has_shape = src.Cursor.HasShape ? 1u : 0u;
    q->cursor_visible   = src.Cursor.Visible ? 1u : 0u;
    q->cursor_width     = src.Cursor.Width;
    q->cursor_height    = src.Cursor.Height;
    q->cursor_x         = src.Cursor.X;
    q->cursor_y         = src.Cursor.Y;
    q->cursor_hot_x     = src.Cursor.HotX;
    q->cursor_hot_y     = src.Cursor.HotY;

    q->gamma_type    = static_cast<uint32_t>(src.Gamma.Type);
    q->gamma_lut_en  = src.Gamma.LutEnabled ? 1u : 0u;
    q->gamma_cm_en   = src.Gamma.CmEnabled ? 1u : 0u;
    q->gamma_updates = src.Gamma.UpdateCount;

    q->hw_ui1_ctl = 0u;
    q->hw_bld_en = 0u;
    q->hw_bld_rout = 0u;
    q->hw_gamma_ctl = 0u;
    q->hw_cm_en = 0u;
    RtlZeroMemory(q->hw_lut_samples, sizeof(q->hw_lut_samples));
    RtlZeroMemory(q->hw_cm_diag, sizeof(q->hw_cm_diag));

    if (a->Started && a->AdapterD0 && a->Pipe.MappedAll && a->Pipe.De) {
        ULONG ui1Ctl = 0u, bldEn = 0u, bldRout = 0u, gammaCtl = 0u, cmEn = 0u;
        ULONG lutSamp[8] = {};
        ULONG cmDiag[3] = {};
        De352QueryLiveDisplayRegs(a->Pipe.De, disp, &ui1Ctl, &bldEn, &bldRout,
                                  &gammaCtl, &cmEn, lutSamp, cmDiag);
        q->hw_ui1_ctl = ui1Ctl;
        q->hw_bld_en = bldEn;
        q->hw_bld_rout = bldRout;
        q->hw_gamma_ctl = gammaCtl;
        q->hw_cm_en = cmEn;
        for (ULONG k = 0u; k < 8u; ++k) q->hw_lut_samples[k] = lutSamp[k];
        for (ULONG k = 0u; k < 3u; ++k) q->hw_cm_diag[k] = cmDiag[k];
    }

    q->hdr.status = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

static NTSTATUS HandleDisplayExtQueryEscape(Adapter *a, void *buf, ULONG bytes)
{
    if (!a || !buf || bytes < sizeof(SUNXI_GPU_ESC_DISPLAY_EXT_QUERY)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    auto *q = static_cast<SUNXI_GPU_ESC_DISPLAY_EXT_QUERY *>(buf);
    if (q->hdr.magic != SUNXI_GPU_UAPI_MAGIC ||
        q->hdr.version != SUNXI_GPU_UAPI_VERSION ||
        q->hdr.op != SunxiGpuEscDisplayExtQuery) {
        return STATUS_INVALID_PARAMETER;
    }

    LifecycleGuard guard(a);
    const ULONG tgt = q->target_id;
    const bool wantHdcpDdc = (q->probe_hdcp_ddc != 0u);
    if (tgt >= a->OutputCount) {
        q->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    const SUNXI_GPU_ESC_HEADER savedHdr = q->hdr;
    RtlZeroMemory(q, sizeof(*q));
    q->hdr = savedHdr;
    q->target_id = tgt;
    q->probe_hdcp_ddc = wantHdcpDdc ? 1u : 0u;

    const OutputSlot &out = a->Outputs[tgt];
    q->source_count = a->SourceCount;
    q->output_count = a->OutputCount;
    q->output_kind = static_cast<uint32_t>(out.Kind);
    q->connected = out.Connected ? 1u : 0u;
    q->active_width = out.CurrentTiming.width ? out.CurrentTiming.width : a->GopTiming.width;
    q->active_height = out.CurrentTiming.height ? out.CurrentTiming.height : a->GopTiming.height;
    if (out.CurrentTiming.hz && out.CurrentTiming.width && out.CurrentTiming.height) {
        const ULONGLONG ht = static_cast<ULONGLONG>(out.CurrentTiming.width) + out.CurrentTiming.hfront +
                             out.CurrentTiming.hsync + out.CurrentTiming.hback;
        const ULONGLONG vt = static_cast<ULONGLONG>(out.CurrentTiming.height) + out.CurrentTiming.vfront +
                             out.CurrentTiming.vsync + out.CurrentTiming.vback;
        if (ht && vt) {
            q->active_refresh_mhz = static_cast<uint32_t>(
                (static_cast<ULONGLONG>(out.CurrentTiming.hz) * 1000ULL + (ht * vt) / 2ULL) / (ht * vt));
        }
    }

    q->edid_hdr_flags =
        (out.ColorCaps.bt2020_rgb ? 1u : 0u) |
        (out.ColorCaps.dci_p3 ? 2u : 0u) |
        (out.ColorCaps.hdr_st2084 ? 4u : 0u) |
        (out.ColorCaps.hdr_hlg ? 8u : 0u) |
        (out.ColorCaps.deep_color_10b ? 16u : 0u);
    q->active_hdr_flags =
        (out.ActiveColor.Bt2020 ? 1u : 0u) |
        (out.ActiveColor.Hdr10 ? 2u : 0u) |
        (out.ActiveColor.Hlg ? 4u : 0u) |
        (out.ActiveColor.DeepColor10 ? 8u : 0u);
    q->support_10bit_fmt = 1u;

    q->vrr_supported = out.VrrCaps.vrr_capable ? 1u : 0u;
    q->vrr_source = out.VrrCaps.hdmi21_vrr ? 2u : (out.VrrCaps.freesync ? 3u : (out.VrrCaps.vrr_capable ? 1u : 0u));
    q->vrr_min_hz = out.VrrCaps.min_vfreq;
    q->vrr_max_hz = out.VrrCaps.max_vfreq;

    /* OPM connector type per Microsoft OPM spec (opmapi.h): 12=HDMI, 10=DisplayPort, 13=Internal/DSI */
    if (out.Kind == DodOutputHdmi) q->opm_connector_type = 12u;
    else if (out.Kind == DodOutputDp) q->opm_connector_type = 10u;
    else q->opm_connector_type = 13u;

    /* Supported output backends compiled into sunxi_gpu.sys: HDMI|DP1.4|DSI0|DSC1.1|LVDS|RGB */
    q->display_backends = 0x3Fu;

    if (a->Started && a->AdapterD0 && a->Pipe.MappedAll && out.Kind == DodOutputHdmi) {
        if (a->Pipe.Tv) {
            const ULONG basic1 = READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(a->Pipe.Tv + 0x98u));
            q->hw_vtotal = (basic1 & 0x1FFFu) / 2u;
        }
        if (a->Pipe.Hdmi) {
            q->hw_vp_pr_cd    = READ_REGISTER_UCHAR(a->Pipe.Hdmi + 0x0801u);
            q->hw_fc_aviconf1 = READ_REGISTER_UCHAR(a->Pipe.Hdmi + 0x101Au);
            q->hw_fc_aviconf2 = READ_REGISTER_UCHAR(a->Pipe.Hdmi + 0x101Bu);

            if (wantHdcpDdc) {
                DOD_HDCP_STATUS hs = {};
                if (NT_SUCCESS(PipelineProbeHdmiHdcp(&a->Pipe, &hs))) {
                    q->dw_design_id    = hs.DwDesignId;
                    q->dw_config1_id   = hs.DwConfig1Id;
                    q->dw_hdcp_present = hs.DwHdcpPresent ? 1u : 0u;
                    q->hw_hdcp_cfg0    = hs.HdcpCfg0;
                    q->hw_hdcp_obs0    = hs.HdcpObs0;
                    q->sink_ddc_ok     = hs.SinkDdcOk ? 1u : 0u;
                    q->sink_bksv_valid = hs.SinkBksvValid ? 1u : 0u;
                    RtlCopyMemory(q->sink_bksv, hs.SinkBksv, 5u);
                    q->sink_bcaps      = hs.SinkBcaps;
                    q->sink_bstatus    = hs.SinkBstatus;
                    q->sink_hdcp2_ver  = hs.SinkHdcp2Ver;
                    if (hs.DwHdcpPresent && hs.SinkBksvValid) q->opm_protection_caps |= 1u;
                    if (hs.DwHdcpPresent && (hs.SinkHdcp2Ver & 0x04u) != 0u) q->opm_protection_caps |= 2u;
                }
            } else {
                q->dw_design_id    = READ_REGISTER_UCHAR(a->Pipe.Hdmi + 0x0000u);
                q->dw_config1_id   = READ_REGISTER_UCHAR(a->Pipe.Hdmi + 0x0005u);
                q->dw_hdcp_present = (q->dw_config1_id & 0x02u) != 0u ? 1u : 0u;
                q->hw_hdcp_cfg0    = READ_REGISTER_UCHAR(a->Pipe.Hdmi + 0x5000u);
                q->hw_hdcp_obs0    = READ_REGISTER_UCHAR(a->Pipe.Hdmi + 0x5002u);
            }
        }
    }

    q->hdr.status = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

static NTSTATUS HandleDisplayAwonderEscape(Adapter *a, PVOID data, ULONG size)
{
    if (!a || !data || size < sizeof(SUNXI_GPU_ESC_DISPLAY_AWONDER)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    auto *q = static_cast<SUNXI_GPU_ESC_DISPLAY_AWONDER *>(data);
    if (q->hdr.magic != SUNXI_GPU_UAPI_MAGIC || q->hdr.op != SunxiGpuEscDisplayAwonder) {
        return STATUS_INVALID_PARAMETER;
    }

    if ((q->flags & (SUNXI_GPU_AWONDER_FLAG_RESET_BYPASS | SUNXI_GPU_AWONDER_FLAG_APPLY)) != 0u &&
        (g_SunxiGpuDebugEscapes & 1u) == 0u) {
        q->hdr.status = static_cast<uint32_t>(STATUS_ACCESS_DENIED);
        return STATUS_ACCESS_DENIED;
    }

    LifecycleGuard guard(a);
    const ULONG disp = q->disp_index;
    if (disp >= a->SourceCount || disp > 1u) {
        q->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    SourceSlot &src = a->Sources[disp];
    const ULONG outW = src.Layout.width ? src.Layout.width : a->GopTiming.width;
    const ULONG outH = src.Layout.height ? src.Layout.height : a->GopTiming.height;

    if (q->flags & SUNXI_GPU_AWONDER_FLAG_RESET_BYPASS) {
        const ULONG cnt = src.Awonder.UpdateCount + 1u;
        De352AwonderInitDefault(&src.Awonder);
        src.Awonder.UpdateCount = cnt;
        if (a->Started && a->AdapterD0 && a->Pipe.MappedAll && a->Pipe.De && outW && outH) {
            De352AwonderApply(a->Pipe.De, disp, outW, outH, &src.Awonder);
            (void)ReapplySourcePlanes(a, disp);
        }
    } else if (q->flags & SUNXI_GPU_AWONDER_FLAG_APPLY) {
        if ((q->enable_mask & ~DE352_AWONDER_MOD_ALL) != 0u ||
            q->sharp_lti_level > 9u || q->sharp_peak_level > 9u ||
            q->snr_strength_y > 31u || q->snr_strength_u > 31u || q->snr_strength_v > 31u ||
            q->cdc_lut_preset > DE352_AWONDER_LUT_CUSTOM || q->cdc_target_ui0 > 2u ||
            q->deband_color_space > 2u || q->deband_step_th > 63u || q->deband_edge_th > 63u ||
            q->demo_left_pct > 100u || q->demo_right_pct > 100u ||
            q->demo_top_pct > 100u || q->demo_bottom_pct > 100u) {
            q->hdr.status = static_cast<uint32_t>(STATUS_INVALID_PARAMETER);
            return STATUS_INVALID_PARAMETER;
        }
        src.Awonder.EnableMask        = q->enable_mask & DE352_AWONDER_MOD_ALL;
        src.Awonder.DemoEnableMask    = q->demo_enable_mask & DE352_AWONDER_MOD_ALL;
        src.Awonder.DemoLeftPct       = q->demo_left_pct;
        src.Awonder.DemoRightPct      = q->demo_right_pct ? q->demo_right_pct : 100u;
        src.Awonder.DemoTopPct        = q->demo_top_pct;
        src.Awonder.DemoBottomPct     = q->demo_bottom_pct ? q->demo_bottom_pct : 100u;
        src.Awonder.DebandOutputBits  = (q->deband_output_bits == 10u) ? 10u : 8u;
        src.Awonder.DebandColorSpace  = q->deband_color_space;
        src.Awonder.DebandStepTh      = q->deband_step_th ? q->deband_step_th : 16u;
        src.Awonder.DebandEdgeTh      = q->deband_edge_th ? q->deband_edge_th : 16u;
        src.Awonder.DebandDitherEn    = q->deband_dither_en ? 1u : 0u;
        src.Awonder.SharpLtiLevel     = q->sharp_lti_level;
        src.Awonder.SharpPeakLevel    = q->sharp_peak_level;
        src.Awonder.SnrStrengthY      = q->snr_strength_y;
        src.Awonder.SnrStrengthU      = q->snr_strength_u;
        src.Awonder.SnrStrengthV      = q->snr_strength_v;
        src.Awonder.SnrLineThHor      = q->snr_line_th_hor & 0xFFu;
        src.Awonder.SnrLineThVer      = q->snr_line_th_ver & 0xFFu;
        src.Awonder.CdcLutPreset      = q->cdc_lut_preset;
        src.Awonder.CdcTargetUi0      = q->cdc_target_ui0;
        src.Awonder.CdcGainRQ8        = q->cdc_gain_r_q8 ? q->cdc_gain_r_q8 : 256u;
        src.Awonder.CdcGainGQ8        = q->cdc_gain_g_q8 ? q->cdc_gain_g_q8 : 256u;
        src.Awonder.CdcGainBQ8        = q->cdc_gain_b_q8 ? q->cdc_gain_b_q8 : 256u;
        src.Awonder.CdcContrastQ8     = q->cdc_contrast_q8 ? q->cdc_contrast_q8 : 256u;
        src.Awonder.CdcSaturationQ8   = (q->cdc_lut_preset == DE352_AWONDER_LUT_CUSTOM) ? q->cdc_saturation_q8 : 256u;
        src.Awonder.CdcGtmEn          = q->cdc_gtm_en ? 1u : 0u;
        src.Awonder.UpdateCount++;
        if (a->Started && a->AdapterD0 && a->Pipe.MappedAll && a->Pipe.De && outW && outH) {
            De352AwonderApply(a->Pipe.De, disp, outW, outH, &src.Awonder);
            (void)ReapplySourcePlanes(a, disp);
        }
    }

    q->enable_mask        = src.Awonder.EnableMask;
    q->demo_enable_mask   = src.Awonder.DemoEnableMask;
    q->demo_left_pct      = src.Awonder.DemoLeftPct;
    q->demo_right_pct     = src.Awonder.DemoRightPct;
    q->demo_top_pct       = src.Awonder.DemoTopPct;
    q->demo_bottom_pct    = src.Awonder.DemoBottomPct;
    q->deband_output_bits = src.Awonder.DebandOutputBits;
    q->deband_color_space = src.Awonder.DebandColorSpace;
    q->deband_step_th     = src.Awonder.DebandStepTh;
    q->deband_edge_th     = src.Awonder.DebandEdgeTh;
    q->deband_dither_en   = src.Awonder.DebandDitherEn;
    q->sharp_lti_level    = src.Awonder.SharpLtiLevel;
    q->sharp_peak_level   = src.Awonder.SharpPeakLevel;
    q->snr_strength_y     = src.Awonder.SnrStrengthY;
    q->snr_strength_u     = src.Awonder.SnrStrengthU;
    q->snr_strength_v     = src.Awonder.SnrStrengthV;
    q->snr_line_th_hor    = src.Awonder.SnrLineThHor;
    q->snr_line_th_ver    = src.Awonder.SnrLineThVer;
    q->cdc_lut_preset     = src.Awonder.CdcLutPreset;
    q->cdc_target_ui0     = src.Awonder.CdcTargetUi0;
    q->cdc_gain_r_q8      = src.Awonder.CdcGainRQ8;
    q->cdc_gain_g_q8      = src.Awonder.CdcGainGQ8;
    q->cdc_gain_b_q8      = src.Awonder.CdcGainBQ8;
    q->cdc_contrast_q8    = src.Awonder.CdcContrastQ8;
    q->cdc_saturation_q8  = src.Awonder.CdcSaturationQ8;
    q->cdc_gtm_en         = src.Awonder.CdcGtmEn;
    q->update_count       = src.Awonder.UpdateCount;

    if (a->Started && a->AdapterD0 && a->Pipe.MappedAll && a->Pipe.De) {
        SUNXI_DE352_AWONDER_MMIO mm = {};
        De352AwonderQueryMmio(a->Pipe.De, disp, &mm);
        q->hw_deband_ctl      = mm.DebandCtl;
        q->hw_deband_size     = mm.DebandSize;
        q->hw_sharp_ctl       = mm.SharpCtl;
        q->hw_sharp_strengths = mm.SharpStrengths;
        q->hw_sharp_d0_boost  = mm.SharpD0Boost;
        q->hw_snr_ctl         = mm.SnrCtl;
        q->hw_snr_strength    = mm.SnrStrength;
        q->hw_cdc_vi0_ctl     = mm.CdcVi0Ctl;
        q->hw_cdc_ui0_ctl     = mm.CdcUi0Ctl;
        q->hw_cdc_lut0_min    = mm.CdcLutSample0;
        q->hw_cdc_lut0_mid    = mm.CdcLutSampleMid;
        q->hw_cdc_lut0_max    = mm.CdcLutSampleMax;
        q->hw_fcm_ctl         = mm.FcmCtl;
    }

    q->hdr.status = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

namespace sunxi_dod_adapter {

NTSTATUS APIENTRY Escape(HANDLE ctx, const DXGKARG_ESCAPE *e)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (!a || !e) return STATUS_INVALID_PARAMETER;
    if (e->pPrivateDriverData && e->PrivateDriverDataSize >= sizeof(SUNXI_GPU_ESC_HEADER)) {
        const auto *hdr = static_cast<const SUNXI_GPU_ESC_HEADER *>(e->pPrivateDriverData);
        if (hdr->magic == SUNXI_GPU_UAPI_MAGIC &&
            (hdr->op == SunxiGpuEscDisplayPlanesQuery || hdr->op == SunxiGpuEscDisplayPlanesCommit)) {
            return HandleDisplayPlanesEscape(a, e->pPrivateDriverData, e->PrivateDriverDataSize);
        }
        if (hdr->magic == SUNXI_GPU_UAPI_MAGIC && hdr->op == SunxiGpuEscDisplayWriteback) {
            return HandleDisplayWritebackEscape(a, e->pPrivateDriverData, e->PrivateDriverDataSize);
        }
        if (hdr->magic == SUNXI_GPU_UAPI_MAGIC && hdr->op == SunxiGpuEscDisplayQuery) {
            return HandleDisplayQueryEscape(a, e->pPrivateDriverData, e->PrivateDriverDataSize);
        }
        if (hdr->magic == SUNXI_GPU_UAPI_MAGIC && hdr->op == SunxiGpuEscDisplayExtQuery) {
            return HandleDisplayExtQueryEscape(a, e->pPrivateDriverData, e->PrivateDriverDataSize);
        }
        if (hdr->magic == SUNXI_GPU_UAPI_MAGIC && hdr->op == SunxiGpuEscDisplayAwonder) {
            return HandleDisplayAwonderEscape(a, e->pPrivateDriverData, e->PrivateDriverDataSize);
        }
        /* Shared-surface store: ops 22/23/37/38/39, SUNXI_WDDM_SHARE_ESC (sunxi_wddm_alloc_priv.h). */
        if (hdr->magic == SUNXI_GPU_UAPI_MAGIC && (hdr->op == 22u || hdr->op == 23u || hdr->op == 37u || hdr->op == 38u || hdr->op == 39u || hdr->op == 40u)) {
            return SunxiGpuWddmShareEscape(a, e->pPrivateDriverData, e->PrivateDriverDataSize);
        }
        /* A primary scanned out of the BO it was rendered into (needs the display side). */
        if (hdr->magic == SUNXI_GPU_UAPI_MAGIC && hdr->op == SunxiGpuEscScanoutBind) {
            return SunxiGpuWddmScanoutEscape(a, e->pPrivateDriverData, e->PrivateDriverDataSize);
        }
        /* WDDM native VidSch async submission statistics (#70). */
        if (hdr->magic == SUNXI_GPU_UAPI_MAGIC && hdr->op == SunxiGpuEscVidSchStats) {
            return SunxiGpuWddmQueryVidSchStats(e->pPrivateDriverData, e->PrivateDriverDataSize);
        }
        /* 6-node WDDM scheduling telemetry (#77). */
        if (hdr->magic == SUNXI_GPU_UAPI_MAGIC && hdr->op == SunxiGpuEscNodeStats) {
            return SunxiGpuWddmQueryNodeStats(e->pPrivateDriverData, e->PrivateDriverDataSize);
        }
        /* WDDM 3.2 / HAGS / Native GPU Fence telemetry (#82). */
        if (hdr->magic == SUNXI_GPU_UAPI_MAGIC && hdr->op == SunxiGpuEscSchedExtStats) {
            return SunxiGpuWddmQuerySchedExtStats(e->pPrivateDriverData, e->PrivateDriverDataSize);
        }
    }
    return SunxiGpuBackendEscape(&a->Gpu, a->FeatureMask, e->pPrivateDriverData, e->PrivateDriverDataSize);
}

} // namespace sunxi_dod_adapter
