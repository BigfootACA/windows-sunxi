/* SPDX-License-Identifier: GPL-2.0-or-later */
// The caller holds HwLock and the engine power reference. Reuse the
// transient graph windows, leaving any resident model and grant intact.
static NTSTATUS NpuRunBank(NPU_ADAPTER *a, SUNXI_NPU_BANK *p, UINT bytes)
{
    if (!a->V83 || !NpuReady(a) || a->DmaOutstanding || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_DEVICE_NOT_READY;
    if (bytes < sizeof(*p)) return STATUS_INVALID_PARAMETER;
    SUNXI_NPU_BANK h = *p;
    if (bytes != SunxiBankBytes(&h) || !h.RequestId || h.Result || h.Sequence || h.EventId ||
        h.IrqStatus || h.BytesWritten || h.Reserved[0] || h.Reserved[1])
        return STATUS_INVALID_PARAMETER;
    SUNXI_QCONV_WIDE *tmp = &a->VerifyTile;
    tmp->ExtraChannels = (UCHAR)(h.Depth-1u);
    tmp->Width = h.Width;
    tmp->Height = h.Height;
    tmp->FilterZero = 128;
    for (unsigned f = 0; f < h.Filters; ++f) {
        tmp->ScaleBits = h.Scale[f];
        tmp->BiasBits = h.Bias[f];
        if (!Vip83OutputBytesLarge(tmp)) return STATUS_INVALID_PARAMETER;
    }
    NTSTATUS st;
#ifdef SUNXI_NPU_BOARD_VERIFY
    if (a->TestCase == 3u && !a->Graph) st = STATUS_INSUFFICIENT_RESOURCES;
    else
#endif
    st = NpuEnsureGraphArena(a);
    if (!NT_SUCCESS(st)) {
        // Only an allocation failure before any hardware operation may
        // select the small-arena path. Never retry a dispatched bank.
        if (!a->Graph && (st == STATUS_INSUFFICIENT_RESOURCES || st == STATUS_CONFLICTING_ADDRESSES)) {
            ++a->BankFallbacks;
            p->Result = SUNXI_BANK_NO_ARENA;
            return STATUS_SUCCESS;
        }
        return st;
    }
    if (!a->NnInitialized ||
        !(a->VerifiedDepths[(h.Depth-1u)/32u] & (1u << ((h.Depth-1u)%32u)))) {
        st = NpuVerifyConv(a,h.Depth);
        if (!NT_SUCCESS(st)) return st;
    }
    {
        NTSTATUS tst = NpuThermalGate(a);
        if (!NT_SUCCESS(tst)) return tst;
    }
    if (!Vip83StageBank(a->Graph,&h,(const UCHAR *)(p+1),tmp,a->Work.BankCoefficients))
        return STATUS_INVALID_PARAMETER;
    const unsigned passes = a->DualPassVerify ? 2u : 1u;
    for (unsigned pass = 0; pass < passes; ++pass) {
        if (!NpuReady(a) || a->DmaOutstanding) return STATUS_DEVICE_NOT_READY;
        const UCHAR poison = a->DualPassVerify ? (pass ? 0x5a : 0xa5) : 0u;
        h.EventId = a->NextEventId;
        a->CommandAddress = VIP_CMD_VA;
        const SUNXI_NPU_BANK *launch = &h;
#ifdef SUNXI_NPU_BOARD_VERIFY
        SUNXI_NPU_BANK partial;
        if (a->TestCase == 2u && pass && h.Filters >= 3u) {
            // Omit only the last filter from the second hardware pass.
            // The normal verifier still checks ALL requested outputs.
            partial = h;
            --partial.Filters;
            launch = &partial;
            RtlFillMemory(a->Graph+VIP_NBG_OUTPUT+partial.Filters*h.Tiles*1024u,
                          h.Tiles*1024u,poison);
        }
#endif
        a->CommandBytes = Vip83LaunchBank(a->Buffer,a->Graph,launch,h.EventId,poison);
        NpuGraphFlush(a, VIP_NBG_INPUT, VIP_NBG_OUTPUT - VIP_NBG_INPUT);
        if (poison) NpuGraphFlush(a, VIP_NBG_OUTPUT, (ULONG)h.Tiles * h.Filters * 1024u);
        st = NpuSubmitPrepared(a,FALSE,tmp,poison,h.EventId,&h.IrqStatus);
        if (!NT_SUCCESS(st)) return st;
        NpuGraphFlush(a, VIP_NBG_OUTPUT, (ULONG)h.Tiles * h.Filters * 1024u);
        KeMemoryBarrier();
        if (!Vip83ReadBank(a->Graph,&h,a->Work.BankOutput,pass != 0)) {
            a->Coefficients.Count = 0;
            RtlZeroMemory(a->VerifiedDepths,sizeof(a->VerifiedDepths));
            InterlockedIncrement64(&a->FaultCount);
            return STATUS_DEVICE_DATA_ERROR;
        }
    }
    h.BytesWritten = (h.Width-2u)*(h.Height-2u)*h.Filters*h.Tiles;
    if (++a->Sequence == 0) ++a->Sequence;
    h.Sequence = a->Sequence;
    RtlCopyMemory(p+1,a->Work.BankOutput,h.BytesWritten);
    *p = h;
    return STATUS_SUCCESS;
}

static NTSTATUS NpuRunBankLarge(NPU_ADAPTER *a, SUNXI_NPU_BANK_LARGE *p, UINT bytes)
{
    if (!a->V83 || !NpuReady(a) || a->DmaOutstanding || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_DEVICE_NOT_READY;
    if (bytes < sizeof(*p)) return STATUS_INVALID_PARAMETER;
    SUNXI_NPU_BANK_LARGE h = *p;
    if (bytes != SunxiLargeBankBytes(&h) || !h.RequestId || h.Result || h.Sequence || h.EventId ||
        h.IrqStatus || h.BytesWritten || h.Reserved[0] || h.Reserved[1])
        return STATUS_INVALID_PARAMETER;
    SUNXI_QCONV_WIDE *tmp = &a->VerifyTile;
    tmp->ExtraChannels = (UCHAR)(h.Depth - 1u);
    tmp->Width = h.Width;
    tmp->Height = h.Height;
    tmp->FilterZero = 128;
    for (unsigned f = 0; f < h.Filters; ++f) {
        tmp->ScaleBits = h.Scale[f];
        tmp->BiasBits = h.Bias[f];
        if (!Vip83OutputBytesLarge(tmp)) return STATUS_INVALID_PARAMETER;
    }
    NTSTATUS st = NpuEnsureGraphArena(a);
    if (!NT_SUCCESS(st)) {
        if (!a->Graph && (st == STATUS_INSUFFICIENT_RESOURCES || st == STATUS_CONFLICTING_ADDRESSES)) {
            ++a->BankFallbacks;
            p->Result = SUNXI_BANK_NO_ARENA;
            return STATUS_SUCCESS;
        }
        return st;
    }
    if (!a->NnInitialized ||
        !(a->VerifiedDepths[(h.Depth - 1u) / 32u] & (1u << ((h.Depth - 1u) % 32u)))) {
        st = NpuVerifyConv(a, h.Depth);
        if (!NT_SUCCESS(st)) return st;
    }
    {
        NTSTATUS tst = NpuThermalGate(a);
        if (!NT_SUCCESS(tst)) return tst;
    }
    const ULONG stagedBytes = Vip83StageBankLarge(
        a->Graph, &h, (const UCHAR *)(p + 1), tmp, a->Work.BankCoefficients, a->BankCoeffCache);
    if (!stagedBytes)
        return STATUS_INVALID_PARAMETER;
    const ULONG outBytes = (h.Width - 2u) * (h.Height - 2u) * h.Filters * h.Tiles;
    UCHAR *verifyBuf = NULL;
    const unsigned passes = a->DualPassVerify ? 2u : 1u;
    if (passes > 1u) {
        verifyBuf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, outBytes, NPU_POOL_TAG);
        if (!verifyBuf) return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (unsigned pass = 0; pass < passes; ++pass) {
        if (!NpuReady(a) || a->DmaOutstanding) {
            if (verifyBuf) ExFreePoolWithTag(verifyBuf, NPU_POOL_TAG);
            return STATUS_DEVICE_NOT_READY;
        }
        const UCHAR poison = a->DualPassVerify ? (pass ? 0x5a : 0xa5) : 0u;
        h.EventId = a->NextEventId;
        a->CommandAddress = VIP_NBG_GRAPH_VA + VIP_LARGE_BANK_CMD;
        a->CommandBytes = Vip83LaunchBankLarge(
            a->Graph, a->GraphCached ? NULL : a->Work.BankCmd, &h, h.EventId, poison);
        const ULONG outWin = (ULONG)h.Filters * h.Tiles * SunxiLargeBankOutStride(&h);
        NpuGraphFlush(a, VIP_NBG_INPUT, pass == 0 ? stagedBytes : a->CommandBytes);
        if (poison) NpuGraphFlush(a, VIP_NBG_OUTPUT, outWin);
        st = NpuSubmitPrepared(a, FALSE, tmp, poison, h.EventId, &h.IrqStatus);
        if (!NT_SUCCESS(st)) {
            if (verifyBuf) ExFreePoolWithTag(verifyBuf, NPU_POOL_TAG);
            return st;
        }
        NpuGraphFlush(a, VIP_NBG_OUTPUT, outWin);
        KeMemoryBarrier();
        UCHAR *dst = verifyBuf ? verifyBuf : (UCHAR *)(p + 1);
        if (!Vip83ReadBankLarge(a->Graph, &h, dst, pass != 0)) {
            if (verifyBuf) ExFreePoolWithTag(verifyBuf, NPU_POOL_TAG);
            a->Coefficients.Count = 0;
            RtlZeroMemory(a->VerifiedDepths, sizeof(a->VerifiedDepths));
            InterlockedIncrement64(&a->FaultCount);
            return STATUS_DEVICE_DATA_ERROR;
        }
    }
    if (verifyBuf) {
        RtlCopyMemory(p + 1, verifyBuf, outBytes);
        ExFreePoolWithTag(verifyBuf, NPU_POOL_TAG);
    }
    h.BytesWritten = outBytes;
    if (++a->Sequence == 0) ++a->Sequence;
    h.Sequence = a->Sequence;
    *p = h;
    return STATUS_SUCCESS;
}

// Self-test native V83 1x1 pointwise execution on real silicon before
// accepting any user 1x1 bank. Tests non-multiple-of-9 depth (20), non-zero
// input/output zero points, two asymmetric filters, and exact dot products.
static NTSTATUS NpuVerifyPointwise(NPU_ADAPTER *a)
{
    enum { PW_W = 7, PW_H = 7, PW_D = 20, PW_F = 2, PW_N = PW_W * PW_H };
    SUNXI_NPU_PW_BANK *pkt = (SUNXI_NPU_PW_BANK *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*pkt) + PW_F * PW_D + PW_D * PW_N + 64u, NPU_POOL_TAG);
    if (!pkt) return STATUS_INSUFFICIENT_RESOURCES;
    pkt->Width = PW_W;
    pkt->Height = PW_H;
    pkt->Depth = PW_D;
    pkt->Filters = PW_F;
    pkt->InputZero = 100;
    pkt->OutputZero = 128;
    pkt->Scale[0] = 0x3f800000u; // 1.0f
    pkt->Scale[1] = 0x3f000000u; // 0.5f
    pkt->Bias[0] = 3u;
    pkt->Bias[1] = (uint32_t)(-4);

    UCHAR *payload = (UCHAR *)(pkt + 1);
    UCHAR *w0 = payload;
    UCHAR *w1 = payload + PW_D;
    UCHAR *in = payload + PW_F * PW_D;
    for (unsigned c = 0; c < PW_D; ++c) {
        w0[c] = (UCHAR)(128 + ((c % 5u == 0u) ? 2 : (c % 5u == 1u) ? -1 : (c == PW_D - 1u) ? 1 : 0));
        w1[c] = (UCHAR)(128 + ((c & 1u) ? 1 : -1));
    }
    for (unsigned c = 0; c < PW_D; ++c) {
        for (unsigned p = 0; p < PW_N; ++p) {
            in[c * PW_N + p] = (UCHAR)(92 + ((p * 3u + c * 5u) % 17u));
        }
    }

    NTSTATUS st = STATUS_SUCCESS;
    if (!a->NnInitialized) {
        uint32_t initId = 0, initIrq = 0;
        st = NpuRunTransaction(a, TRUE, NULL, 0, &initId, &initIrq);
        if (NT_SUCCESS(st)) a->NnInitialized = TRUE;
    }
    if (NT_SUCCESS(st)) {
        const ULONG stagedBytes = Vip83StagePwBank(a->Graph, pkt, payload, a->Work.BankCoefficients, NULL);
        if (!stagedBytes) {
            st = STATUS_INVALID_PARAMETER;
        } else {
            const ULONG eid = a->NextEventId;
            uint32_t irq = 0;
            a->CommandAddress = VIP_NBG_GRAPH_VA + VIP_LARGE_BANK_CMD;
            a->CommandBytes = Vip83LaunchPwBank(
                a->Graph, a->GraphCached ? NULL : a->Work.BankCmd, pkt, eid, 0xa5);
            const ULONG outWin = (ULONG)PW_F * SunxiPwBankOutStride(pkt);
            NpuGraphFlush(a, VIP_NBG_INPUT, stagedBytes);
            NpuGraphFlush(a, VIP_NBG_OUTPUT, outWin);
            st = NpuSubmitPrepared(a, FALSE, NULL, 0xa5, eid, &irq);
            if (NT_SUCCESS(st)) {
                NpuGraphFlush(a, VIP_NBG_OUTPUT, outWin);
                KeMemoryBarrier();
                UCHAR out[PW_F * PW_N];
                if (!Vip83ReadPwBank(a->Graph, pkt, out, FALSE)) {
                    st = STATUS_DEVICE_DATA_ERROR;
                } else {
                    for (unsigned f = 0; f < PW_F && NT_SUCCESS(st); ++f) {
                        const UCHAR *wf = f ? w1 : w0;
                        const LONG bias = (LONG)pkt->Bias[f];
                        for (unsigned p = 0; p < PW_N; ++p) {
                            LONG acc = bias;
                            for (unsigned c = 0; c < PW_D; ++c) {
                                acc += ((LONG)in[c * PW_N + p] - (LONG)pkt->InputZero) *
                                       ((LONG)wf[c] - 128);
                            }
                            LONG q;
                            if (f == 0) {
                                q = acc + (LONG)pkt->OutputZero;
                            } else {
                                // Exact round-to-nearest-even for acc * 0.5
                                LONG half = acc / 2;
                                LONG rem = acc - half * 2;
                                if (rem > 0 && (half & 1)) ++half;
                                else if (rem < 0 && (half & 1)) --half;
                                q = half + (LONG)pkt->OutputZero;
                            }
                            if (q < 0) q = 0;
                            if (q > 255) q = 255;
                            if (out[f * PW_N + p] != (UCHAR)q) {
                                TraceLoggingWrite(SunxiTrace, "NpuPointwiseVerifyMismatch",
                                    TraceLoggingUInt32(f, "Filter"),
                                    TraceLoggingUInt32(p, "Pixel"),
                                    TraceLoggingUInt32((ULONG)q, "Expected"),
                                    TraceLoggingUInt32((ULONG)out[f * PW_N + p], "Actual"));
                                st = STATUS_DEVICE_DATA_ERROR;
                                break;
                            }
                        }
                    }
                }
            }
        }
    }
    ExFreePoolWithTag(pkt, NPU_POOL_TAG);
    if (NT_SUCCESS(st)) {
        // Also verify 8-core INT16 multi-filter + superblock (group_size=4) path,
        // including negative values and exact signed 16-bit saturation.
        enum { MP_W = 7, MP_H = 7, MP_D = 20, MP_F = 32, MP_N = MP_W * MP_H };
        const ULONG mBytes = sizeof(SUNXI_NPU_PW_BANK) +
                             ((MP_F * MP_N * 2u > MP_F * MP_D + MP_D * MP_N
                               ? MP_F * MP_N * 2u : MP_F * MP_D + MP_D * MP_N) + 3u) & ~3u;
        SUNXI_NPU_PW_BANK *mpkt = (SUNXI_NPU_PW_BANK *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, mBytes, NPU_POOL_TAG);
        if (!mpkt) {
            st = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            mpkt->Width = MP_W;
            mpkt->Height = MP_H;
            mpkt->Depth = MP_D;
            mpkt->Filters = MP_F;
            mpkt->InputZero = 100;
            mpkt->Flags = SUNXI_PW_BANK_FLAG_INT16_MULTI;
            UCHAR *mpay = (UCHAR *)(mpkt + 1);
            RtlFillMemory(mpay, MP_F * MP_D, 128);
            for (unsigned f = 0; f < MP_F; ++f) {
                mpay[f * MP_D] = 128 + 16; // +16
                LONG b = (LONG)f * 100 - 1500;
                if (f == 2u) b = -40000;
                if (f == 3u) b = 40000;
                mpkt->Bias[f] = (uint32_t)b;
                mpkt->Scale[f] = 0x3f800000u;
            }
            RtlFillMemory(mpay + MP_F * MP_D, MP_D * MP_N, 101);
            const ULONG mStaged = Vip83StagePwBank(
                a->Graph, mpkt, mpay, a->Work.BankCoefficients, NULL);
            if (!mStaged) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                const ULONG eid = a->NextEventId;
                uint32_t irq = 0;
                a->CommandAddress = VIP_NBG_GRAPH_VA + VIP_LARGE_BANK_CMD;
                a->CommandBytes = Vip83LaunchPwBank(
                    a->Graph, a->GraphCached ? NULL : a->Work.BankCmd, mpkt, eid, 0xa5);
                const ULONG outWin = ((MP_F * MP_N * 2u) + 63u) & ~63u;
                NpuGraphFlush(a, VIP_NBG_INPUT, mStaged);
                NpuGraphFlush(a, VIP_NBG_OUTPUT, outWin);
                st = NpuSubmitPrepared(a, FALSE, NULL, 0xa5, eid, &irq);
                if (NT_SUCCESS(st)) {
                    NpuGraphFlush(a, VIP_NBG_OUTPUT, outWin);
                    KeMemoryBarrier();
                    if (!Vip83ReadPwBank(a->Graph, mpkt, mpay, FALSE)) {
                        st = STATUS_DEVICE_DATA_ERROR;
                    } else {
                        const SHORT *o16 = (const SHORT *)mpay;
                        for (unsigned f = 0; f < MP_F && NT_SUCCESS(st); ++f) {
                            LONG acc = 16 + (LONG)mpkt->Bias[f];
                            if (acc < -32768) acc = -32768;
                            if (acc > 32767) acc = 32767;
                            for (unsigned p = 0; p < MP_N; ++p) {
                                if (o16[f * MP_N + p] != (SHORT)acc) {
                                    st = STATUS_DEVICE_DATA_ERROR;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            ExFreePoolWithTag(mpkt, NPU_POOL_TAG);
        }
    }
    if (NT_SUCCESS(st)) {
        // Verify 8-core INT16 3x3 (stride 1/2) and depthwise 3x3 (stride 1/2) modes.
        const struct {
            USHORT w, h, d;
            UCHAR nf, flags;
        } cases3x3[] = {
            { 10, 10, 3, 16, SUNXI_PW_BANK_FLAG_INT16_MULTI | SUNXI_PW_BANK_FLAG_K3X3 },
            { 18, 10, 3, 16, SUNXI_PW_BANK_FLAG_INT16_MULTI | SUNXI_PW_BANK_FLAG_K3X3 | SUNXI_PW_BANK_FLAG_STRIDE2 },
            { 10, 10, 1, 16, SUNXI_PW_BANK_FLAG_INT16_MULTI | SUNXI_PW_BANK_FLAG_K3X3 | SUNXI_PW_BANK_FLAG_DEPTHWISE },
            { 18, 10, 1, 16, SUNXI_PW_BANK_FLAG_INT16_MULTI | SUNXI_PW_BANK_FLAG_K3X3 | SUNXI_PW_BANK_FLAG_DEPTHWISE | SUNXI_PW_BANK_FLAG_STRIDE2 },
        };
        for (unsigned ci = 0; ci < RTL_NUMBER_OF(cases3x3) && NT_SUCCESS(st); ++ci) {
            const unsigned cw = cases3x3[ci].w, ch = cases3x3[ci].h, cd = cases3x3[ci].d;
            const unsigned cnf = cases3x3[ci].nf;
            const UCHAR cfl = cases3x3[ci].flags;
            const BOOLEAN cdw = (cfl & SUNXI_PW_BANK_FLAG_DEPTHWISE) != 0u;
            const unsigned stride = (cfl & SUNXI_PW_BANK_FLAG_STRIDE2) ? 2u : 1u;
            const unsigned ow = (cw - 2u) / stride, oh = (ch - 2u) / stride;
            const unsigned taps = 9u * cd;
            const unsigned inCh = cdw ? cnf : cd;
            const ULONG srcB = cnf * taps + inCh * cw * ch;
            const ULONG dstB = cnf * ow * oh * 2u;
            const ULONG cBytes = sizeof(SUNXI_NPU_PW_BANK) + (((srcB > dstB ? srcB : dstB) + 3u) & ~3u);
            SUNXI_NPU_PW_BANK *cp = (SUNXI_NPU_PW_BANK *)ExAllocatePool2(POOL_FLAG_NON_PAGED, cBytes, NPU_POOL_TAG);
            if (!cp) { st = STATUS_INSUFFICIENT_RESOURCES; break; }
            cp->Width = (USHORT)cw;
            cp->Height = (USHORT)ch;
            cp->Depth = (USHORT)cd;
            cp->Filters = (UCHAR)cnf;
            cp->InputZero = 100;
            cp->Flags = cfl;
            UCHAR *cpay = (UCHAR *)(cp + 1);
            RtlFillMemory(cpay, cnf * taps, 128);
            for (unsigned f = 0; f < cnf; ++f) {
                // Place distinct weight on center tap (tap 4) and top-left tap (tap 0)
                cpay[f * taps + 0u] = (UCHAR)(128 + 2);
                cpay[f * taps + 4u] = (UCHAR)(128 + 1 + (f & 7u));
                cp->Bias[f] = (uint32_t)((LONG)f * 10 - 50);
                cp->Scale[f] = 0x3f800000u;
            }
            UCHAR *cin = cpay + cnf * taps;
            for (unsigned chI = 0; chI < inCh; ++chI) {
                for (unsigned y = 0; y < ch; ++y) {
                    for (unsigned x = 0; x < cw; ++x) {
                        cin[(chI * ch + y) * cw + x] = (UCHAR)(100 + ((x + 2u * y + chI) % 7u) - 3);
                    }
                }
            }
            const ULONG cStaged = Vip83StagePwBank(a->Graph, cp, cpay, a->Work.BankCoefficients, NULL);
            if (!cStaged) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                const ULONG eid = a->NextEventId;
                uint32_t irq = 0;
                a->CommandAddress = VIP_NBG_GRAPH_VA + VIP_LARGE_BANK_CMD;
                a->CommandBytes = Vip83LaunchPwBank(a->Graph, a->GraphCached ? NULL : a->Work.BankCmd, cp, eid, 0xa5);
                const ULONG outWin = (dstB + 63u) & ~63u;
                NpuGraphFlush(a, VIP_NBG_INPUT, cStaged);
                NpuGraphFlush(a, VIP_NBG_OUTPUT, outWin);
                st = NpuSubmitPrepared(a, FALSE, NULL, 0xa5, eid, &irq);
                if (NT_SUCCESS(st)) {
                    NpuGraphFlush(a, VIP_NBG_OUTPUT, outWin);
                    KeMemoryBarrier();
                    if (!Vip83ReadPwBank(a->Graph, cp, cpay, FALSE)) {
                        st = STATUS_DEVICE_DATA_ERROR;
                    } else {
                        const SHORT *o16 = (const SHORT *)cpay;
                        for (unsigned f = 0; f < cnf && NT_SUCCESS(st); ++f) {
                            const unsigned c0 = cdw ? f : 0u;
                            for (unsigned oy = 0; oy < oh && NT_SUCCESS(st); ++oy) {
                                for (unsigned ox = 0; ox < ow; ++ox) {
                                    const unsigned iy = oy * stride;
                                    const unsigned ix = ox * stride;
                                    // Expected: 2 * (in[c0, iy, ix]-100) + (1+(f&7)) * (in[c0, iy+1, ix+1]-100) + bias[f]
                                    const LONG v0 = (LONG)(((ix + 2u * iy + c0) % 7u)) - 3;
                                    const LONG v4 = (LONG)((((ix + 1u) + 2u * (iy + 1u) + c0) % 7u)) - 3;
                                    const LONG exp = 2 * v0 + (LONG)(1u + (f & 7u)) * v4 + (LONG)cp->Bias[f];
                                    const SHORT got = o16[(f * oh + oy) * ow + ox];
                                    if (got != (SHORT)exp) {
                                        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                                            "NPU_3X3_VERIFY_FAIL ci=%u f=%u ox=%u oy=%u exp=%d got=%d\n",
                                            ci, f, ox, oy, (int)exp, (int)got);
                                        st = STATUS_DEVICE_DATA_ERROR;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            ExFreePoolWithTag(cp, NPU_POOL_TAG);
        }
    }
    if (NT_SUCCESS(st)) {
        a->PwVerified = TRUE;
        TraceLoggingWrite(SunxiTrace, "NpuPointwiseVerified", TraceLoggingUInt32(PW_D, "Depth"));
    }
    return st;
}

static NTSTATUS NpuRunPwBank(NPU_ADAPTER *a, SUNXI_NPU_PW_BANK *p, UINT bytes)
{
    if (!a->V83 || !NpuReady(a) || a->DmaOutstanding || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_DEVICE_NOT_READY;
    if (bytes < sizeof(*p)) return STATUS_INVALID_PARAMETER;
    SUNXI_NPU_PW_BANK h = *p;
    if (bytes != SunxiPwBankBytes(&h) || !h.RequestId || h.Result || h.Sequence || h.EventId ||
        h.IrqStatus || h.BytesWritten || h.Reserved != 0u ||
        (h.Flags & ~SUNXI_PW_BANK_FLAGS_MASK) != 0u)
        return STATUS_INVALID_PARAMETER;
    if (a->PwUnsupported) {
        p->Result = SUNXI_BANK_NO_ARENA;
        return STATUS_SUCCESS;
    }
    NTSTATUS st = NpuEnsureGraphArena(a);
    if (!NT_SUCCESS(st)) {
        if (!a->Graph && (st == STATUS_INSUFFICIENT_RESOURCES || st == STATUS_CONFLICTING_ADDRESSES)) {
            ++a->BankFallbacks;
            p->Result = SUNXI_BANK_NO_ARENA;
            return STATUS_SUCCESS;
        }
        return st;
    }
    if (!a->PwVerified) {
        st = NpuVerifyPointwise(a);
        if (!NT_SUCCESS(st)) {
            a->PwUnsupported = TRUE;
            if (a->Faulted) (void)NpuRecover(a);
            p->Result = SUNXI_BANK_NO_ARENA;
            return STATUS_SUCCESS;
        }
    }
    {
        NTSTATUS tst = NpuThermalGate(a);
        if (!NT_SUCCESS(tst)) return tst;
    }
    const ULONG stagedBytes = Vip83StagePwBank(
        a->Graph, &h, (const UCHAR *)(p + 1), a->Work.BankCoefficients, a->BankCoeffCache);
    if (!stagedBytes)
        return STATUS_INVALID_PARAMETER;
    const BOOLEAN isInt16 = (h.Flags & SUNXI_PW_BANK_FLAG_INT16_MULTI) != 0u;
    const ULONG outBytes = isInt16
        ? ((ULONG)SunxiPwBankOutW(&h) * SunxiPwBankOutH(&h) * h.Filters * 2u)
        : ((ULONG)h.Width * h.Height * h.Filters * SunxiPwBankTiles(&h));
    UCHAR *verifyBuf = NULL;
    const unsigned passes = a->DualPassVerify ? 2u : 1u;
    if (passes > 1u) {
        verifyBuf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, outBytes, NPU_POOL_TAG);
        if (!verifyBuf) return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (unsigned pass = 0; pass < passes; ++pass) {
        if (!NpuReady(a) || a->DmaOutstanding) {
            if (verifyBuf) ExFreePoolWithTag(verifyBuf, NPU_POOL_TAG);
            return STATUS_DEVICE_NOT_READY;
        }
        const UCHAR poison = a->DualPassVerify ? (pass ? 0x5a : 0xa5) : 0u;
        h.EventId = a->NextEventId;
        a->CommandAddress = VIP_NBG_GRAPH_VA + VIP_LARGE_BANK_CMD;
        a->CommandBytes = Vip83LaunchPwBank(
            a->Graph, a->GraphCached ? NULL : a->Work.BankCmd, &h, h.EventId, poison);
        const ULONG outWin = isInt16 ? ((outBytes + 63u) & ~63u)
                                     : ((ULONG)h.Filters * SunxiPwBankTiles(&h) * SunxiPwBankOutStride(&h));
        NpuGraphFlush(a, VIP_NBG_INPUT, pass == 0 ? stagedBytes : a->CommandBytes);
        if (poison) NpuGraphFlush(a, VIP_NBG_OUTPUT, outWin);
        st = NpuSubmitPrepared(a, FALSE, NULL, poison, h.EventId, &h.IrqStatus);
        if (!NT_SUCCESS(st)) {
            if (verifyBuf) ExFreePoolWithTag(verifyBuf, NPU_POOL_TAG);
            return st;
        }
        NpuGraphFlush(a, VIP_NBG_OUTPUT, outWin);
        KeMemoryBarrier();
        UCHAR *dst = verifyBuf ? verifyBuf : (UCHAR *)(p + 1);
        if (!Vip83ReadPwBank(a->Graph, &h, dst, pass != 0)) {
            if (verifyBuf) ExFreePoolWithTag(verifyBuf, NPU_POOL_TAG);
            a->Coefficients.Count = 0;
            a->PwVerified = FALSE;
            RtlZeroMemory(a->VerifiedDepths, sizeof(a->VerifiedDepths));
            InterlockedIncrement64(&a->FaultCount);
            return STATUS_DEVICE_DATA_ERROR;
        }
    }
    if (verifyBuf) {
        RtlCopyMemory(p + 1, verifyBuf, outBytes);
        ExFreePoolWithTag(verifyBuf, NPU_POOL_TAG);
    }
    h.BytesWritten = outBytes;
    if (++a->Sequence == 0) ++a->Sequence;
    h.Sequence = a->Sequence;
    *p = h;
    return STATUS_SUCCESS;
}
