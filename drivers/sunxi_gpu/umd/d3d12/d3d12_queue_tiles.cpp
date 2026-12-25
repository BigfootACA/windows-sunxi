/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_queue_tiles.cpp - Async multi-queue fast path, CopyTiles / CopyTex2D
 * queue execution helpers, and UpdateTileMappings / CopyTileMappings DDIs.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

static void SyncCpuPtr(GpuUmdDevice *dev, void *ptr, bool invalidateAfter)
{
    if (dev->PvrCtx && dev->PvrBridge.SyncCpu) {
        dev->PvrBridge.SyncCpu(dev->PvrCtx, ptr, invalidateAfter ? 1u : 0u);
    }
}

static void EnsureSharedImport(GpuUmdDevice *dev, GpuUmdResource *r)
{
    if (r && r->ShareImportPending && r->ShareToken && r->CpuBase &&
        dev->PvrCtx && dev->PvrBridge.ShareImport) {
        if (dev->PvrBridge.ShareImport(
                dev->PvrCtx, r->CpuBase, r->ShareToken,
                r->Width, r->Height, r->SharePitch, r->RowPitch,
                static_cast<UINT32>(r->Format)) == 0) {
            r->ShareImportPending = false;
        }
    }
}

/* CPU copies of the buffers and textures of an encoder operation; done: the outputs were written. */
static void SyncVideoOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op, bool encode, bool done)
{
    if (!dev->PvrCtx) return;
    EnterCriticalSection(&dev->ExecLock);
    if (!done && op.Src && op.Src->CpuBase) SyncCpuPtr(dev, op.Src->CpuBase, false);
    if (op.Dst && op.Dst->CpuBase) SyncCpuPtr(dev, op.Dst->CpuBase, done);
    if (encode && op.CountBuf && op.CountBuf->CpuBase) SyncCpuPtr(dev, op.CountBuf->CpuBase, done);
    LeaveCriticalSection(&dev->ExecLock);
}

bool TryExecuteAsyncQueueFastPath(
    GpuUmdCommandQueue *q,
    UINT count,
    CONST D3D12DDI_HCOMMANDLIST *pCmdLists,
    bool marker)
{
    /* Async multi-queue fast path (#78 / #79):
     * Dedicated VIDEO_DECODE (Node 3), VIDEO_PROCESS (Node 4), VIDEO_ENCODE (Node 5), and pure CPU-backed
     * COPY (Node 2) command lists execute WITHOUT holding Device->ExecLock across
     * Cedar VE/VE2 hardware calls, bulk copies, or WDDM VidSch marker submission. */
    if (q->NodeOrdinal < 2u) {
        return false;
    }

    /* decoding and processing: both work on the CPU memory and publish their output themselves */
    bool allVideoDec = (q->NodeOrdinal == 3u || q->NodeOrdinal == 4u);
    bool allVideoEnc = (q->NodeOrdinal == 5u);
    bool allPureCopy = (q->NodeOrdinal == 2u) && q->Device->PvrCtx;
    UINT fastOps = 0u;
    for (UINT i = 0u; i < count && (allVideoDec || allVideoEnc || allPureCopy); ++i) {
        auto *cl = static_cast<GpuUmdCommandList *>(pCmdLists[i].pDrvPrivate);
        if (!cl) continue;
        fastOps += cl->OpCount;
        for (UINT k = 0u; k < cl->OpCount; ++k) {
            const auto &op = cl->Ops[k];
            if (allVideoDec) {
                /* a surface of another process is presented by RunCommandLists */
                if (op.Kind != GpuUmdRecordedOp::OpVideoDecode &&
                    !(op.Kind == GpuUmdRecordedOp::OpVideoProcess && op.Dst && !op.Dst->ShareToken)) {
                    allVideoDec = false;
                }
            }
            if (allVideoEnc) {
                if (op.Kind != GpuUmdRecordedOp::OpVideoEncode &&
                    op.Kind != GpuUmdRecordedOp::OpVideoResolveEncMeta) {
                    allVideoEnc = false;
                }
            }
            if (allPureCopy) {
                if (op.Kind == GpuUmdRecordedOp::OpCopyBuffer && op.Dst && op.Src &&
                    op.Dst->CpuBase && op.Src->CpuBase && !op.Dst->ShareToken && !op.Src->ShareToken) {
                    continue;
                }
                allPureCopy = false;
            }
        }
    }

    if (allVideoDec && count > 0u) {
        for (UINT i = 0u; i < count; ++i) {
            auto *cl = static_cast<GpuUmdCommandList *>(pCmdLists[i].pDrvPrivate);
            if (!cl) continue;
            for (UINT k = 0u; k < cl->OpCount; ++k) {
                const auto &op = cl->Ops[k];
                if (op.Kind == GpuUmdRecordedOp::OpVideoDecode) ExecuteVideoDecodeOp(q->Device, op);
                else ExecuteVideoProcessOp(q->Device, op);
            }
        }
        HRESULT hr = marker ? SubmitVirtualMarker(q, fastOps) : S_OK;
        if (FAILED(hr)) {
            TraceFmt(L"sunxi_gpu_d3d12: SubmitVirtualMarker(viddec) failed 0x%08lx", hr);
            q->Failed = true;
            q->Device->UMCallbacks.pfnSetErrorCb(q->Device->hRTDevice, hr);
        }
        return true;
    }

    if (allVideoEnc && count > 0u) {
        for (UINT i = 0u; i < count; ++i) {
            auto *cl = static_cast<GpuUmdCommandList *>(pCmdLists[i].pDrvPrivate);
            if (!cl) continue;
            for (UINT k = 0u; k < cl->OpCount; ++k) {
                const auto &op = cl->Ops[k];
                /* The encoder reads and writes the CPU memory. Fetch what the GPU wrote, and tell the
                 * bridge afterwards that the CPU copy of the outputs is the newer one: a later copy
                 * of a DEFAULT buffer reads its GPU buffer. */
                const bool encode = op.Kind == GpuUmdRecordedOp::OpVideoEncode;
                SyncVideoOp(q->Device, op, encode, false);
                if (encode) ExecuteVideoEncodeOp(op);
                else ExecuteVideoResolveEncMetaOp(op);
                SyncVideoOp(q->Device, op, encode, true);
            }
        }
        HRESULT hr = marker ? SubmitVirtualMarker(q, fastOps) : S_OK;
        if (FAILED(hr)) {
            TraceFmt(L"sunxi_gpu_d3d12: SubmitVirtualMarker(videnc) failed 0x%08lx", hr);
            q->Failed = true;
            q->Device->UMCallbacks.pfnSetErrorCb(q->Device->hRTDevice, hr);
        }
        return true;
    }

    if (allPureCopy && count > 0u) {
        for (UINT i = 0u; i < count; ++i) {
            auto *cl = static_cast<GpuUmdCommandList *>(pCmdLists[i].pDrvPrivate);
            if (!cl) continue;
            for (UINT k = 0u; k < cl->OpCount; ++k) {
                const auto &op = cl->Ops[k];
                if (op.Kind == GpuUmdRecordedOp::OpCopyBuffer && op.Dst && op.Src &&
                    op.Dst->CpuBase && op.Src->CpuBase && op.SizeBytes) {
                    EnterCriticalSection(&q->Device->ExecLock);
                    ExecuteCopyBufferOp(q->Device, op);
                    LeaveCriticalSection(&q->Device->ExecLock);
                }
            }
        }
        if (q->Device->PvrCtx) {
            EnterCriticalSection(&q->Device->ExecLock);
            ClearEmptyTiles(q->Device);
            q->Device->PvrBridge.EndExecute(q->Device->PvrCtx);
            LeaveCriticalSection(&q->Device->ExecLock);
        }
        HRESULT hr = marker ? SubmitVirtualMarker(q, fastOps) : S_OK;
        if (FAILED(hr)) {
            TraceFmt(L"sunxi_gpu_d3d12: SubmitVirtualMarker(copy) failed 0x%08lx", hr);
            q->Failed = true;
            q->Device->UMCallbacks.pfnSetErrorCb(q->Device->hRTDevice, hr);
        }
        return true;
    }

    return false;
}

void ExecuteCopyTilesOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op)
{
    GpuUmdResource *res = op.Dst;
    GpuUmdResource *buf = op.Src;
    const bool toBuf = (op.TileCopyFlags & D3D12DDI_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER) != 0u;
    const bool swizzled = (op.TileCopyFlags & (D3D12DDI_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE |
                                               D3D12DDI_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER)) != 0u;
    if (toBuf) {
        SyncCpuPtr(dev, res->CpuBase, false);
        SyncCpuPtr(dev, buf->CpuBase, true);
    } else {
        SyncCpuPtr(dev, buf->CpuBase, false);
        SyncCpuPtr(dev, res->CpuBase, true);
    }
    const auto &sc = op.TileCoord;
    const auto &rs = op.TileRegion;
    auto *bufBase = static_cast<BYTE *>(buf->CpuBase);
    auto *resBase = static_cast<BYTE *>(res->CpuBase);
    if (swizzled && rs.UseBox && res->Type != D3D12DDI_RT_BUFFER) {
        /* Linear buffer spans entire box (boxW * tileW x boxH * tileH x boxD) */
        const UINT bw = rs.Width ? rs.Width : 1u;
        const UINT bh = rs.Height ? rs.Height : 1u;
        const UINT bd = rs.Depth ? rs.Depth : 1u;
        const UINT mips = res->MipLevels ? res->MipLevels : 1u;
        const bool is3d = (res->Type == D3D12DDI_RT_TEXTURE3D);
        const bool isBc = IsBlockCompressedFormat(res->Format);
        const UINT bpb = isBc ? BlockBytes(res->Format) : (res->Bpp ? res->Bpp : 4u);
        const UINT tw = res->TileWidth ? res->TileWidth : 128u;
        const UINT th = (res->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : (res->TileHeight ? res->TileHeight : 128u);
        const UINT tileCols = isBc ? (tw / 4u) : tw;
        const UINT tileRows = isBc ? (th / 4u) : th;
        const UINT boxCols = bw * tileCols;
        const UINT boxRows = bh * tileRows;
        const UINT64 bufRowBytes = static_cast<UINT64>(boxCols) * bpb;
        const UINT64 bufSliceBytes = bufRowBytes * boxRows;
        for (UINT dz = 0u; dz < bd; ++dz) {
            const UINT curSub = is3d ? sc.Subresource : (sc.Subresource + dz * mips);
            const UINT curZ = is3d ? (sc.Z + dz) : 0u;
            GpuSubresLayout sl = CalcResourceSubresLayout(res, curSub);
            const UINT subCols = isBc ? ((sl.Width + 3u) / 4u) : sl.Width;
            const UINT subRows = isBc ? ((sl.Height + 3u) / 4u) : sl.Height;
            for (UINT dy = 0u; dy < bh; ++dy) {
                for (UINT dx = 0u; dx < bw; ++dx) {
                    UINT tIdx = 0u, cw = 0u, ch = 0u, cd = 0u;
                    bool isPack = false;
                    const bool validIdx = TileCoordToLinearIndex(
                        res, curSub, sc.X + dx, sc.Y + dy, curZ, tIdx, cw, ch, cd, isPack);
                    const bool isNullTile = res->IsReserved && res->TileMap &&
                        (!validIdx || tIdx >= res->TotalTiles || !res->TileMap[tIdx].Heap);
                    const UINT x0 = (sc.X + dx) * tileCols;
                    const UINT y0 = (sc.Y + dy) * tileRows;
                    if (x0 >= subCols || y0 >= subRows) continue;
                    const UINT copyCols = (x0 + tileCols <= subCols) ? tileCols : (subCols - x0);
                    const UINT copyRows = (y0 + tileRows <= subRows) ? tileRows : (subRows - y0);
                    const UINT copyBytes = copyCols * bpb;
                    for (UINT row = 0u; row < copyRows; ++row) {
                        const UINT64 bOff = op.SrcOffset + static_cast<UINT64>(dz) * bufSliceBytes +
                                            static_cast<UINT64>(dy * tileRows + row) * bufRowBytes +
                                            static_cast<UINT64>(dx * tileCols) * bpb;
                        const UINT64 rOff = sl.Offset + static_cast<UINT64>(curZ) * sl.SlicePitch +
                                            static_cast<UINT64>(y0 + row) * sl.RowPitch +
                                            static_cast<UINT64>(x0) * bpb;
                        if (bOff + copyBytes > buf->AllocBytes || rOff + copyBytes > res->AllocBytes) break;
                        if (toBuf) {
                            if (isNullTile) memset(bufBase + bOff, 0, copyBytes);
                            else memcpy(bufBase + bOff, resBase + rOff, copyBytes);
                        } else if (!isNullTile) {
                            memcpy(resBase + rOff, bufBase + bOff, copyBytes);
                        }
                    }
                    if (!toBuf && !isNullTile && validIdx && res->IsReserved) {
                        FlushTileToHeap(res, tIdx);
                    }
                }
            }
        }
    } else {
        /* Tile-by-tile 64 KiB traversal (UseBox==FALSE or raw tile copy or buffer) */
        UINT startIdx = 0u, cw = 0u, ch = 0u, cd = 0u;
        bool startPack = false;
        if (TileCoordToLinearIndex(res, sc.Subresource, sc.X, sc.Y, sc.Z, startIdx, cw, ch, cd, startPack)) {
            const UINT numTiles = rs.NumTiles ? rs.NumTiles : 1u;
            const UINT bw = rs.UseBox ? (rs.Width ? rs.Width : 1u) : 1u;
            const UINT bh = rs.UseBox ? (rs.Height ? rs.Height : 1u) : 1u;
            const UINT bd = rs.UseBox ? (rs.Depth ? rs.Depth : 1u) : 1u;
            const UINT mips = res->MipLevels ? res->MipLevels : 1u;
            const bool is3d = (res->Type == D3D12DDI_RT_TEXTURE3D);
            UINT seq = 0u;
            auto doTile = [&](UINT tIdx) {
                const UINT64 bOff = op.SrcOffset + static_cast<UINT64>(seq++) * kTileBytes;
                if (bOff >= buf->AllocBytes) return;
                const bool isNullTile = res->IsReserved && res->TileMap &&
                    (tIdx >= res->TotalTiles || !res->TileMap[tIdx].Heap);
                UINT sub = 0u, tx = 0u, ty = 0u, tz = 0u;
                bool isPack = false;
                if (!LinearIndexToTileCoord(res, tIdx, sub, tx, ty, tz, isPack)) return;
                if (toBuf) {
                    if (isNullTile) {
                        const SIZE_T clen = static_cast<SIZE_T>(MinSize(static_cast<size_t>(kTileBytes),
                                                                        static_cast<size_t>(buf->AllocBytes - bOff)));
                        memset(bufBase + bOff, 0, clen);
                    } else {
                        TransferSingleTile(res, sub, tx, ty, tz, isPack, bufBase + bOff, false);
                    }
                } else if (!isNullTile) {
                    TransferSingleTile(res, sub, tx, ty, tz, isPack, bufBase + bOff, true);
                    if (res->IsReserved) FlushTileToHeap(res, tIdx);
                }
            };
            if (rs.UseBox) {
                for (UINT dz = 0u; dz < bd; ++dz) {
                    const UINT curSub = is3d ? sc.Subresource : (sc.Subresource + dz * mips);
                    const UINT curZ = is3d ? (sc.Z + dz) : 0u;
                    for (UINT dy = 0u; dy < bh; ++dy) {
                        for (UINT dx = 0u; dx < bw; ++dx) {
                            UINT tIdx = 0u, tw2 = 0u, th2 = 0u, td2 = 0u;
                            bool pk = false;
                            if (TileCoordToLinearIndex(res, curSub, sc.X + dx, sc.Y + dy, curZ, tIdx, tw2, th2, td2, pk)) {
                                doTile(tIdx);
                            } else {
                                ++seq;
                            }
                        }
                    }
                }
            } else {
                for (UINT ti = 0u; ti < numTiles && (startIdx + ti) < res->TotalTiles; ++ti) {
                    doTile(startIdx + ti);
                }
            }
        }
    }
    if (!toBuf && dev->PvrCtx) {
        dev->PvrBridge.SyncCpu(dev->PvrCtx, res->CpuBase, 1u);
    }
}

/* One side of a copy: a subresource, or the rows of a buffer from the first texel on. */
static void CopySide(const GpuUmdResource *r, bool isBuffer, UINT subres, UINT64 offset, UINT pitch, UINT slicePitch,
                     UINT x, UINT y, UINT z, UINT texelBytes, SunxiD12CopySide *s)
{
    if (!isBuffer) {
        s->tex = TextureOf(r);
        s->subresource = subres;
        s->x = x;
        s->y = y;
        s->z = z;
        return;
    }
    s->row_pitch = pitch;
    s->slice_pitch = slicePitch;
    s->buf = BufferRange(r, offset + static_cast<UINT64>(z) * slicePitch + static_cast<UINT64>(y) * pitch +
                         static_cast<UINT64>(x) * texelBytes, ~0ULL);
}

void ExecuteCopyTex2DOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op)
{
    EnsureSharedImport(dev, op.Src);
    EnsureSharedImport(dev, op.Dst);
    /* The texel of a plane: 4 bytes of depth or 1 of stencil. */
    const GpuUmdResource *t = op.SrcIsBuf ? op.Dst : op.Src;
    const UINT sub = op.SrcIsBuf ? op.DstSubres : op.SrcSubres;
    const UINT perPlane = (t->MipLevels ? t->MipLevels : 1u) *
        ((t->Type == D3D12DDI_RT_TEXTURE3D || !t->DepthOrArraySize) ? 1u : t->DepthOrArraySize);
    UINT texel = t->Bpp ? t->Bpp : 4u;
    if (t->Format == DXGI_FORMAT_R24G8_TYPELESS || t->Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
        t->Format == DXGI_FORMAT_R32G8X24_TYPELESS || t->Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
        texel = (sub >= perPlane) ? 1u : 4u;
    }
    SunxiD12CopyDesc d = {};
    CopySide(op.Dst, op.DstIsBuf, op.DstSubres, op.DstOffset, op.DstPitch, op.DstSlicePitch, op.DstX, op.DstY, op.DstZ, texel, &d.dst);
    CopySide(op.Src, op.SrcIsBuf, op.SrcSubres, op.SrcOffset, op.SrcPitch, op.SrcSlicePitch, op.SrcX, op.SrcY, op.SrcZ, texel, &d.src);
    d.width = op.Width;
    d.height = op.Height;
    d.depth = op.Depth ? op.Depth : 1u;
    const int rc = dev->PvrBridge.CopyTexture(dev->PvrCtx, &d);
    if (rc < 0) {
        TraceFmt(L"sunxi_gpu_d3d12: texture copy %ux%ux%u format %u rc=%d", d.width, d.height, d.depth, static_cast<UINT>(t->Format), rc);
    } else if (rc > 0) {
        /* Block compressed and planar formats: the CPU memory has the contents. */
        SyncCpuPtr(dev, op.Src->CpuBase, false);
        SyncCpuPtr(dev, op.Dst->CpuBase, true);
        const DXGI_FORMAT cFmt = op.SrcIsBuf ? op.Dst->Format : op.Src->Format;
        const bool isBc = IsBlockCompressedFormat(cFmt);
        const UINT bpp = isBc ? BlockBytes(cFmt)
            : (op.SrcIsBuf ? (op.Dst->Bpp ? op.Dst->Bpp : 4u) : (op.Src->Bpp ? op.Src->Bpp : 4u));
        const UINT rowBytes = isBc ? (((op.Width + 3u) / 4u) * bpp) : (op.Width * bpp);
        const UINT numRows = isBc ? ((op.Height + 3u) / 4u) : op.Height;
        const UINT srcY0 = isBc ? (op.SrcY / 4u) : op.SrcY;
        const UINT dstY0 = isBc ? (op.DstY / 4u) : op.DstY;
        const UINT srcXBytes = isBc ? ((op.SrcX / 4u) * bpp) : (op.SrcX * bpp);
        const UINT dstXBytes = isBc ? ((op.DstX / 4u) * bpp) : (op.DstX * bpp);
        const UINT sPitch = op.SrcPitch ? op.SrcPitch : rowBytes;
        const UINT dPitch = op.DstPitch ? op.DstPitch : rowBytes;
        const UINT64 sSlice = op.SrcSlicePitch ? static_cast<UINT64>(op.SrcSlicePitch)
                                               : static_cast<UINT64>(sPitch) * numRows;
        const UINT64 dSlice = op.DstSlicePitch ? static_cast<UINT64>(op.DstSlicePitch)
                                               : static_cast<UINT64>(dPitch) * numRows;
        const UINT depth = op.Depth ? op.Depth : 1u;
        for (UINT z = 0u; z < depth; ++z) {
            for (UINT r = 0u; r < numRows; ++r) {
                const UINT64 sOff = op.SrcOffset + static_cast<UINT64>(op.SrcZ + z) * sSlice +
                                    static_cast<UINT64>(srcY0 + r) * sPitch + srcXBytes;
                const UINT64 dOff = op.DstOffset + static_cast<UINT64>(op.DstZ + z) * dSlice +
                                    static_cast<UINT64>(dstY0 + r) * dPitch + dstXBytes;
                if (sOff + rowBytes <= op.Src->AllocBytes && dOff + rowBytes <= op.Dst->AllocBytes) {
                    memcpy(static_cast<BYTE *>(op.Dst->CpuBase) + dOff,
                           static_cast<const BYTE *>(op.Src->CpuBase) + sOff, rowBytes);
                }
            }
        }
    }
}

/* Another tile may have the memory that a tile is about to get: its contents are
 * in the memory of its resource, bring them to the heap first. */
static void FlushTilesAt(GpuUmdDevice *dev, const GpuUmdResource *heap, UINT heapTile)
{
    AcquireSRWLockShared(&dev->ResLock);
    for (GpuUmdResource *r = dev->ResHead; r; r = r->ListNext) {
        if (!r->IsReserved || !r->TileMap) continue;
        for (UINT t = 0u; t < r->TotalTiles; ++t) {
            if (r->TileMap[t].Heap != heap || r->TileMap[t].HeapTileOffset != heapTile) continue;
            if (dev->PvrCtx) dev->PvrBridge.SyncCpu(dev->PvrCtx, r->CpuBase, 0u);
            FlushTileToHeap(r, t);
        }
    }
    ReleaseSRWLockShared(&dev->ResLock);
}

VOID APIENTRY CqUpdateTileMappings(
    D3D12DDI_HCOMMANDQUEUE hQueue, D3D12DDI_HRESOURCE hRes, UINT numRegions,
    const D3D12DDI_TILED_RESOURCE_COORDINATE *pRegionStartCoords,
    const D3D12DDI_TILE_REGION_SIZE *pRegionSizes,
    D3D12DDI_HHEAP hHeap, UINT numRanges,
    const D3D12DDI_TILE_RANGE_FLAGS *pRangeFlags,
    const UINT *pHeapStartOffsets, const UINT *pRangeTileCounts,
    D3D12DDI_TILE_MAPPING_FLAGS)
{
    auto *q = static_cast<GpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    auto *res = static_cast<GpuUmdResource *>(hRes.pDrvPrivate);
    auto *heap = static_cast<GpuUmdResource *>(hHeap.pDrvPrivate);
    if (!q || !q->Device || !res || !res->IsReserved || !res->TileMap || !res->TotalTiles) return;
    SettleQueue(q);

    if (res->CpuBase && q->Device->PvrCtx && q->Device->PvrBridge.SyncCpu) {
        q->Device->PvrBridge.SyncCpu(q->Device->PvrCtx, res->CpuBase, 0u);
    }

    const UINT effRegions = numRegions ? numRegions : 1u;
    const UINT mips = res->MipLevels ? res->MipLevels : 1u;
    const bool is3d = (res->Type == D3D12DDI_RT_TEXTURE3D);

    UINT curRange = 0u;
    UINT curRangePos = 0u;
    UINT nextSeqHeapTile = 0u;

    auto applyNextRangeToTile = [&](UINT tileIdx) {
        if (tileIdx >= res->TotalTiles) return;
        D3D12DDI_TILE_RANGE_FLAGS rFlag = heap ? D3D12DDI_TILE_RANGE_FLAG_NONE : D3D12DDI_TILE_RANGE_FLAG_NULL;
        UINT heapTile = 0u;
        if (numRanges > 0u) {
            while (curRange < numRanges) {
                const UINT cnt = pRangeTileCounts ? pRangeTileCounts[curRange] : res->TotalTiles;
                if (curRangePos < cnt) break;
                ++curRange;
                curRangePos = 0u;
            }
            if (curRange >= numRanges) return;
            rFlag = pRangeFlags ? pRangeFlags[curRange]
                                : (heap ? D3D12DDI_TILE_RANGE_FLAG_NONE : D3D12DDI_TILE_RANGE_FLAG_NULL);
            const UINT baseOff = pHeapStartOffsets ? pHeapStartOffsets[curRange] : nextSeqHeapTile;
            if (rFlag & D3D12DDI_TILE_RANGE_FLAG_REUSE_SINGLE_TILE) {
                heapTile = baseOff;
            } else {
                heapTile = baseOff + curRangePos;
                if (!pHeapStartOffsets) ++nextSeqHeapTile;
            }
            ++curRangePos;
        } else {
            heapTile = nextSeqHeapTile++;
        }

        if (rFlag & D3D12DDI_TILE_RANGE_FLAG_SKIP) return;

        auto &slot = res->TileMap[tileIdx];
        if ((rFlag & D3D12DDI_TILE_RANGE_FLAG_NULL) || !heap) {
            if (slot.Heap) FlushTileToHeap(res, tileIdx);
            slot.Heap = nullptr;
            slot.HeapTileOffset = 0u;
            LoadTileFromHeapOrZero(res, tileIdx);
            return;
        }

        if (slot.Heap != heap || slot.HeapTileOffset != heapTile) {
            if (slot.Heap) FlushTileToHeap(res, tileIdx);
            FlushTilesAt(q->Device, heap, heapTile);
            slot.Heap = heap;
            slot.HeapTileOffset = heapTile;
            LoadTileFromHeapOrZero(res, tileIdx);
        }
    };

    for (UINT r = 0u; r < effRegions; ++r) {
        D3D12DDI_TILED_RESOURCE_COORDINATE sc = { 0u, 0u, 0u, 0u };
        if (numRegions && pRegionStartCoords) sc = pRegionStartCoords[r];
        D3D12DDI_TILE_REGION_SIZE rs = {};
        if (!numRegions) {
            rs.NumTiles = res->TotalTiles;
            rs.UseBox = FALSE;
        } else if (pRegionSizes) {
            rs = pRegionSizes[r];
        } else {
            rs.NumTiles = 1u;
            rs.UseBox = FALSE;
        }

        if (rs.UseBox) {
            const UINT bw = rs.Width ? rs.Width : 1u;
            const UINT bh = rs.Height ? rs.Height : 1u;
            const UINT bd = rs.Depth ? rs.Depth : 1u;
            for (UINT dz = 0u; dz < bd; ++dz) {
                const UINT curSub = is3d ? sc.Subresource : (sc.Subresource + dz * mips);
                const UINT curZ = is3d ? (sc.Z + dz) : 0u;
                for (UINT dy = 0u; dy < bh; ++dy) {
                    for (UINT dx = 0u; dx < bw; ++dx) {
                        UINT tIdx = 0u, cw = 0u, ch = 0u, cd = 0u;
                        bool pk = false;
                        if (TileCoordToLinearIndex(res, curSub, sc.X + dx, sc.Y + dy, curZ, tIdx, cw, ch, cd, pk)) {
                            applyNextRangeToTile(tIdx);
                        }
                    }
                }
            }
        } else {
            UINT startIdx = 0u, cw = 0u, ch = 0u, cd = 0u;
            bool pk = false;
            if (TileCoordToLinearIndex(res, sc.Subresource, sc.X, sc.Y, sc.Z, startIdx, cw, ch, cd, pk)) {
                const UINT n = rs.NumTiles ? rs.NumTiles : 1u;
                for (UINT i = 0u; i < n && (startIdx + i) < res->TotalTiles; ++i) {
                    applyNextRangeToTile(startIdx + i);
                }
            }
        }
    }

    if (res->CpuBase && q->Device->PvrCtx) {
        q->Device->PvrBridge.SyncCpu(q->Device->PvrCtx, res->CpuBase, 1u);
    }
    TraceFmt(L"sunxi_gpu_d3d12: UpdateTileMappings res=%p heap=%p regions=%u ranges=%u",
             res, heap, numRegions, numRanges);
}

VOID APIENTRY CqCopyTileMappings(
    D3D12DDI_HCOMMANDQUEUE hQueue,
    D3D12DDI_HRESOURCE hDst, const D3D12DDI_TILED_RESOURCE_COORDINATE *pDstCoord,
    D3D12DDI_HRESOURCE hSrc, const D3D12DDI_TILED_RESOURCE_COORDINATE *pSrcCoord,
    const D3D12DDI_TILE_REGION_SIZE *pSize, D3D12DDI_TILE_MAPPING_FLAGS)
{
    auto *q = static_cast<GpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    auto *dst = static_cast<GpuUmdResource *>(hDst.pDrvPrivate);
    auto *src = static_cast<GpuUmdResource *>(hSrc.pDrvPrivate);
    if (!q || !q->Device || !dst || !src || !pDstCoord || !pSrcCoord || !pSize) return;
    if (!dst->IsReserved || !src->IsReserved || !dst->TileMap || !src->TileMap) return;
    SettleQueue(q);

    if (src->CpuBase && q->Device->PvrCtx && q->Device->PvrBridge.SyncCpu) {
        q->Device->PvrBridge.SyncCpu(q->Device->PvrCtx, src->CpuBase, 0u);
    }
    if (dst->CpuBase && q->Device->PvrCtx && q->Device->PvrBridge.SyncCpu) {
        q->Device->PvrBridge.SyncCpu(q->Device->PvrCtx, dst->CpuBase, 0u);
    }

    auto copyOne = [&](UINT dIdx, UINT sIdx) {
        if (dIdx >= dst->TotalTiles || sIdx >= src->TotalTiles) return;
        if (src->TileMap[sIdx].Heap) FlushTileToHeap(src, sIdx);
        if (dst->TileMap[dIdx].Heap) FlushTileToHeap(dst, dIdx);
        dst->TileMap[dIdx] = src->TileMap[sIdx];
        LoadTileFromHeapOrZero(dst, dIdx);
    };

    if (pSize->UseBox) {
        const UINT bw = pSize->Width ? pSize->Width : 1u;
        const UINT bh = pSize->Height ? pSize->Height : 1u;
        const UINT bd = pSize->Depth ? pSize->Depth : 1u;
        const UINT dmips = dst->MipLevels ? dst->MipLevels : 1u;
        const UINT smips = src->MipLevels ? src->MipLevels : 1u;
        const bool d3d = (dst->Type == D3D12DDI_RT_TEXTURE3D);
        const bool s3d = (src->Type == D3D12DDI_RT_TEXTURE3D);
        for (UINT dz = 0u; dz < bd; ++dz) {
            const UINT dSub = d3d ? pDstCoord->Subresource : (pDstCoord->Subresource + dz * dmips);
            const UINT sSub = s3d ? pSrcCoord->Subresource : (pSrcCoord->Subresource + dz * smips);
            const UINT dZ = d3d ? (pDstCoord->Z + dz) : 0u;
            const UINT sZ = s3d ? (pSrcCoord->Z + dz) : 0u;
            for (UINT dy = 0u; dy < bh; ++dy) {
                for (UINT dx = 0u; dx < bw; ++dx) {
                    UINT dIdx = 0u, sIdx = 0u, cw = 0u, ch = 0u, cd = 0u;
                    bool pk = false;
                    if (TileCoordToLinearIndex(dst, dSub, pDstCoord->X + dx, pDstCoord->Y + dy, dZ, dIdx, cw, ch, cd, pk) &&
                        TileCoordToLinearIndex(src, sSub, pSrcCoord->X + dx, pSrcCoord->Y + dy, sZ, sIdx, cw, ch, cd, pk)) {
                        copyOne(dIdx, sIdx);
                    }
                }
            }
        }
    } else {
        UINT dStart = 0u, sStart = 0u, cw = 0u, ch = 0u, cd = 0u;
        bool pk = false;
        if (TileCoordToLinearIndex(dst, pDstCoord->Subresource, pDstCoord->X, pDstCoord->Y, pDstCoord->Z, dStart, cw, ch, cd, pk) &&
            TileCoordToLinearIndex(src, pSrcCoord->Subresource, pSrcCoord->X, pSrcCoord->Y, pSrcCoord->Z, sStart, cw, ch, cd, pk)) {
            const UINT n = pSize->NumTiles ? pSize->NumTiles : 1u;
            for (UINT i = 0u; i < n; ++i) {
                copyOne(dStart + i, sStart + i);
            }
        }
    }

    if (dst->CpuBase && q->Device->PvrCtx) {
        q->Device->PvrBridge.SyncCpu(q->Device->PvrCtx, dst->CpuBase, 1u);
    }
}

} // namespace sunxi_d3d12
