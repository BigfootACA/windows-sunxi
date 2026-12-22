/* SPDX-License-Identifier: GPL-2.0-or-later */
// Include after NpuVaPage. The real KMD resolves every fragment against
// its current VidMm tables. The offline test substitutes a page map.
static BOOLEAN NpuResolveSpan(NPU_CONTEXT_OBJ *ctx, UINT64 va, SIZE_T bytes,
    BOOLEAN write, NPU_SPAN *out)
{
    if (!va || !bytes || bytes > PAGE_SIZE || va > 0x100000000ULL - bytes) return FALSE;
    NPU_SPAN span = {NULL, NULL, 0, 0};
    span.Size = bytes;
    span.Head = min(bytes, PAGE_SIZE - (SIZE_T)(va & (PAGE_SIZE - 1u)));
    span.First = NpuVaPage(ctx, va, span.Head, write);
    if (!span.First) return FALSE;
    if (span.Head < bytes) {
        span.Second = NpuVaPage(ctx, va + span.Head, bytes - span.Head, write);
        if (!span.Second) return FALSE;
    }
    *out = span;
    return TRUE;
}

static BOOLEAN NpuVaRead(NPU_CONTEXT_OBJ *ctx, UINT64 va, SIZE_T bytes, void *dest)
{
    NPU_SPAN span;
    if (!NpuResolveSpan(ctx, va, bytes, FALSE, &span)) return FALSE;
    RtlCopyMemory(dest, span.First, span.Head);
    if (span.Second) RtlCopyMemory((PUCHAR)dest + span.Head, span.Second, bytes - span.Head);
    return TRUE;
}

static void NpuWriteSpan(const NPU_SPAN *span, const UCHAR *src)
{
    RtlCopyMemory(span->First, src, span->Head);
    if (span->Second) RtlCopyMemory(span->Second, src + span->Head, span->Size - span->Head);
}

static NTSTATUS NpuPrepareVaJob(NPU_CONTEXT_OBJ *ctx, const SUNXI_NPU_CMD_PACKET *cmd,
    SUNXI_NPU_ESCAPE_WIDE *job, NPU_VA_OUTPUT *dest)
{
    SUNXI_GPU_LAYOUT layout;
    if (!SunxiGpuLayout(cmd, &layout)) return STATUS_INVALID_PARAMETER;
    SUNXI_QCONV_WIDE *op = &job->Conv;
    op->Height = cmd->DimH;
    op->Width = cmd->DimW;
    op->ScaleBits = cmd->Param0;
    op->InputZero = (UCHAR)cmd->Param1;
    op->FilterZero = (UCHAR)(cmd->Param1 >> 8);
    op->OutputZero = (UCHAR)(cmd->Param1 >> 16);
    op->ExtraChannels = (UCHAR)(cmd->DimC - 1);
    op->BiasBits = 0;
    if (cmd->AuxGpuVa && !NpuVaRead(ctx, cmd->AuxGpuVa, sizeof(op->BiasBits), &op->BiasBits))
        return STATUS_INVALID_PARAMETER;
    const uint32_t bytes = Vip83OutputBytes(op);
    if (!bytes || !NpuVaRead(ctx, cmd->WeightGpuVa, 9u * cmd->DimC, op->Filter))
        return STATUS_INVALID_PARAMETER;

    // Resolve every row before starting DMA. A missing or read-only tail
    // must leave even the first output fragment untouched.
    const uint32_t rows = layout.OutputPitch == op->Width - 2u ? 1u : op->Height - 2u;
    for (uint32_t r = 0; r < rows; ++r) {
        if (!NpuResolveSpan(ctx, cmd->OutputGpuVa + r * layout.OutputPitch,
                            bytes / rows, TRUE, &dest->Rows[r])) return STATUS_INVALID_PARAMETER;
    }
    if (layout.InputPitch == op->Width && layout.PlaneBytes == op->Width * op->Height) {
        if (!NpuVaRead(ctx, cmd->InputGpuVa, op->Width * op->Height * cmd->DimC, op->Input))
            return STATUS_INVALID_PARAMETER;
    } else {
        for (uint32_t c = 0; c < cmd->DimC; ++c) {
            for (uint32_t r = 0; r < op->Height; ++r) {
                const UINT64 va = cmd->InputGpuVa + c * layout.PlaneBytes + r * layout.InputPitch;
                if (!NpuVaRead(ctx, va, op->Width, op->Input + (c * op->Height + r) * op->Width))
                    return STATUS_INVALID_PARAMETER;
            }
        }
    }
    dest->Count = rows;
    dest->Bytes = bytes;
    return STATUS_SUCCESS;
}

static NTSTATUS NpuPublishVaJob(const NPU_VA_OUTPUT *dest, const SUNXI_NPU_ESCAPE_WIDE *job)
{
    if (!dest->Count || dest->Count > SUNXI_QCONV_MAX_SIDE - 2u || !job->Sequence ||
        job->BytesWritten != dest->Bytes) return STATUS_DEVICE_DATA_ERROR;
    const UCHAR *src = job->Output;
    for (uint32_t i = 0; i < dest->Count; ++i) {
        NpuWriteSpan(&dest->Rows[i], src);
        src += dest->Rows[i].Size;
    }
    return STATUS_SUCCESS;
}

// Resolve both destination fragments before any write. A command can
// only read and write the caller's mapped local segment through NpuVaPage.
static NTSTATUS NpuCaptureVaFill(NPU_CONTEXT_OBJ *ctx, const SUNXI_NPU_CMD_PACKET *cmd,
                                 NPU_VA_COPY *copy)
{
    if (!SunxiGpuValidFill(cmd) ||
        !NpuResolveSpan(ctx, cmd->OutputGpuVa, cmd->DimW, TRUE, &copy->Dest))
        return STATUS_INVALID_PARAMETER;
    const uint32_t pattern[4] = {cmd->DimN,cmd->DimC,cmd->DimH,cmd->Param0};
    SIZE_T done = cmd->Param1;
    RtlCopyMemory(copy->Data, pattern, done);
    while (done < cmd->DimW) {
        const SIZE_T count = min(done,cmd->DimW-done);
        RtlCopyMemory(copy->Data+done, copy->Data, count);
        done += count;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS NpuCaptureVaCopy(NPU_CONTEXT_OBJ *ctx, const SUNXI_NPU_CMD_PACKET *cmd,
                                 NPU_VA_COPY *copy)
{
    if (!SunxiGpuValidCopy(cmd) ||
        !NpuResolveSpan(ctx, cmd->OutputGpuVa, cmd->DimW, TRUE, &copy->Dest) ||
        !NpuVaRead(ctx, cmd->InputGpuVa, cmd->DimW, copy->Data)) return STATUS_INVALID_PARAMETER;
    return STATUS_SUCCESS;
}
