/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include "ve_internal.h"
#include "sunxi_cedar_ve_enc_ioctl.h"   /* GUID_DEVINTERFACE_SUNXI_CEDAR_VE_ENC is instantiated here */

/*
 * sunxi_cedar_ve (ACPI\RADXA900): the video engine of the A733, H.264
 * decoding. The firmware powers and clocks the engine before it publishes
 * the device; this driver only talks to the engine's registers.
 *
 * Two ways in:
 *  - the kernel interface for sunxi_gpu (sunxi_cedar_ve_interface.h):
 *    slices on physical addresses (SubmitSlicePhys, SubmitSliceChecked),
 *    or, version 3, on IOVAs of the shared IOMMU page table
 *    (SubmitSliceCheckedEx with SUNXI_VE_SLICE_IOVA); version 4 adds HEVC
 *    slice segments (SubmitHevcSlice, physical or IOVA, ve_hw_hevc.c);
 *  - the bring-up IOCTLs (sunxi_cedar_ve_ioctl.h): slices decoded into
 *    frames in a pool of this driver, for a user-mode test.
 * One slice at a time, under Lock.
 */

#define VE_DMA_MAX_BYTES        (32u * 1024u * 1024u)   /* the DMA enabler's transfer limit */
#define VE_SLICE_TIMEOUT_MS     1000LL
#define VE_CCU_VE_BGR_PHYS      0x02002A8CULL   /* A733 CCU VE_BGR_REG */
#define VE_CCU_DEC_RST          (1u << 18)

/* All calls run at PASSIVE_LEVEL with the decoder lock held. The provider
 * selects its own OPP. Older firmware has no decoder clock interface. */
static VOID VeDecoderIdle(VE_DEVICE *d)
{
    if (!d->ClockPending) return;
    d->ClockPending = FALSE;
    d->Pep.Report(d->Pep.Header.Context,VeClockIdle,0,0,0,&d->Clock);
}

static EVT_WDF_TIMER VeDecoderIdleTimer;
static VOID VeDecoderIdleTimer(WDFTIMER timer)
{
    VE_DEVICE *d = VeDev(WdfTimerGetParentObject(timer));
    KeWaitForSingleObject(&d->Lock,Executive,KernelMode,FALSE,NULL);
    if (d->ClockPending && d->ClockOnline) {
        const ULONGLONG now = KeQueryInterruptTime();
        if (now >= d->ClockDeadline) VeDecoderIdle(d);
        else WdfTimerStart(timer,-(LONGLONG)(d->ClockDeadline - now));
    }
    KeReleaseMutex(&d->Lock,FALSE);
}

static EVT_WDF_DEVICE_D0_ENTRY VeDecoderEnter;
static NTSTATUS VeDecoderEnter(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
    VE_DEVICE *d = VeDev(device);
    KeWaitForSingleObject(&d->Lock,Executive,KernelMode,FALSE,NULL);
    d->ClockOnline = d->ClockTimer != NULL;
    KeReleaseMutex(&d->Lock,FALSE);
    return STATUS_SUCCESS;
}

static EVT_WDF_DEVICE_D0_EXIT VeDecoderExit;
static NTSTATUS VeDecoderExit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
    VE_DEVICE *d = VeDev(device);
    KeWaitForSingleObject(&d->Lock,Executive,KernelMode,FALSE,NULL);
    d->ClockOnline = FALSE;
    VeDecoderIdle(d);
    if (d->PepFile) {
        d->Pep.Header.InterfaceDereference(d->Pep.Header.Context);
        ObDereferenceObject(d->PepFile);
        d->PepFile = NULL;
        RtlZeroMemory(&d->Pep,sizeof(d->Pep));
        RtlZeroMemory(&d->Clock,sizeof(d->Clock));
    }
    d->ClockRetryAt = 0;
    KeReleaseMutex(&d->Lock,FALSE);
    if (d->ClockTimer) WdfTimerStop(d->ClockTimer,TRUE);
    return STATUS_SUCCESS;
}

uint32_t VeRead32(void *ctx, uint32_t off)
{
    VE_DEVICE *d = (VE_DEVICE *)ctx;
    if (!d || !d->Regs || (SIZE_T)off + 4u > d->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(d->Regs + off));
}

void VeWrite32(void *ctx, uint32_t off, uint32_t val)
{
    VE_DEVICE *d = (VE_DEVICE *)ctx;
    if (!d || !d->Regs || (SIZE_T)off + 4u > d->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->Regs + off), val);
}

SUNXI_VE_HW_IO MakeVeIo(VE_DEVICE *d)
{
    SUNXI_VE_HW_IO io = { d, VeRead32, VeWrite32 };
    return io;
}

static EVT_WDF_INTERRUPT_ISR VeIsr;
static EVT_WDF_INTERRUPT_DPC VeDpc;

static BOOLEAN VeIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    VE_DEVICE *d = VeDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Regs) return FALSE;

    SUNXI_VE_HW_IO io = MakeVeIo(d);
    /* Both blocks report done / error / data request in the low three bits of their status. */
    const LONG codec = d->ActiveCodec;
    const uint32_t st = codec == (LONG)SunxiVeCodecHevc     ? SunxiVeHwHevcAckIrq(&io)
                        : codec == (LONG)SunxiVeCodecMpeg12 ? SunxiVeHwMpeg12AckIrq(&io)
                        : codec == (LONG)SunxiVeCodecMpeg4  ? SunxiVeHwMpeg12AckIrq(&io)   /* the same MPEG-engine status */
                        : codec == (LONG)SunxiVeCodecJpeg   ? SunxiVeHwJpegAckIrq(&io)
                        : codec == (LONG)SunxiVeCodecVp9    ? SunxiVeHwHevcAckIrq(&io)     /* VP9 runs on the H.265 block */
                        : codec == (LONG)SunxiVeCodecVc1    ? SunxiVeHwVc1AckIrq(&io)
                                                            : SunxiVeHwAckIrq(&io);
    if (st == 0u) return FALSE;

    InterlockedOr(&d->LastIrqStatus, (LONG)st);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

/* A slice is good when the engine says "done" and nothing else. */
static BOOLEAN VeSliceFailed(ULONG irqStatus)
{
    return (irqStatus & (SUNXI_VE_H264_STAT_ERROR | SUNXI_VE_H264_STAT_DATA_REQ)) != 0u ||
           (irqStatus & SUNXI_VE_H264_STAT_SLICE_DONE) == 0u;
}

static VOID VeDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    VE_DEVICE *d = VeDev(AssociatedObject);
    if (!d) return;

    PFN_SUNXI_VE_DONE_CALLBACK cb = NULL;
    PVOID cbCtx = NULL;
    ULONGLONG token = 0ULL;
    const ULONG irqSt = (ULONG)InterlockedCompareExchange(&d->LastIrqStatus, 0, 0);

    KIRQL oldIrql;
    KeAcquireSpinLock(&d->CbLock, &oldIrql);
    if (d->ActiveAsyncCb && d->DoneCb) {
        cb = d->DoneCb;
        cbCtx = d->DoneCbCtx;
        token = d->ActiveFenceToken;
        d->ActiveAsyncCb = FALSE;
    }
    KeReleaseSpinLock(&d->CbLock, oldIrql);

    if (cb) {
        const BOOLEAN failed = VeSliceFailed(irqSt);
        InterlockedIncrement(failed ? &d->Faults : &d->SlicesCompleted);
        cb(cbCtx, token, failed ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS, irqSt);
    }
    KeSetEvent(&d->DoneEvent, IO_NO_INCREMENT, FALSE);
}

uint32_t VeSliceWidth(const VE_ANY_SLICE *s)
{
    switch (s->Codec) {
    case SunxiVeCodecHevc: return (uint32_t)s->Hevc->Hevc.PicWidth;
    case SunxiVeCodecMpeg12: return (uint32_t)s->Mpeg12->Mpeg.WidthInMbs * 16u;
    case SunxiVeCodecVp8: return ((uint32_t)s->Vp8->Vp8.Width + 15u) & ~15u;
    case SunxiVeCodecMpeg4: return (uint32_t)s->Mpeg4->Mpeg4.WidthInMbs * 16u;
    case SunxiVeCodecJpeg: return s->Jpeg->Jpeg.McuColumns * SunxiVeHwJpegMcuWidth(s->Jpeg->Jpeg.Format);
    case SunxiVeCodecVp9: return ((uint32_t)s->Vp9->Vp9.Width + 15u) & ~15u;
    case SunxiVeCodecVc1: return (uint32_t)s->Vc1->Vc1.WidthInMbs * 16u;
    default: return (uint32_t)s->H264->H264.PicWidthInMbs * 16u;
    }
}

static uint32_t VeSliceHeight(const VE_ANY_SLICE *s)
{
    switch (s->Codec) {
    case SunxiVeCodecHevc: return s->Hevc->Hevc.PicHeight;
    case SunxiVeCodecMpeg12: return s->Mpeg12->Mpeg.HeightInMbs * 16u;
    case SunxiVeCodecVp8: return s->Vp8->Vp8.Height;
    case SunxiVeCodecMpeg4: return s->Mpeg4->Mpeg4.HeightInMbs * 16u;
    case SunxiVeCodecJpeg: return s->Jpeg->Jpeg.McuRows * SunxiVeHwJpegMcuHeight(s->Jpeg->Jpeg.Format);
    case SunxiVeCodecVp9: return s->Vp9->Vp9.Height;
    case SunxiVeCodecVc1: return s->Vc1->Vc1.HeightInMbs * 16u;
    default: return s->H264->H264.PicHeightInMapUnits * (s->H264->H264.FrameMbsOnly ? 16u : 32u);
    }
}

static bool VeAnyStart(const SUNXI_VE_HW_IO *io, uint32_t quirks, const VE_ANY_SLICE *s)
{
    switch (s->Codec) {
    case SunxiVeCodecHevc: return SunxiVeHwHevcStartSlice(io, quirks, s->Hevc);
    case SunxiVeCodecMpeg12: return SunxiVeHwMpeg12StartPicture(io, quirks, s->Mpeg12);
    case SunxiVeCodecVp8: return SunxiVeHwVp8StartFrame(io, quirks, s->Vp8);
    case SunxiVeCodecMpeg4: return SunxiVeHwMpeg4StartPacket(io, quirks, s->Mpeg4);
    case SunxiVeCodecJpeg: return SunxiVeHwJpegStartPicture(io, quirks, s->Jpeg);
    case SunxiVeCodecVp9: return SunxiVeHwVp9StartFrame(io, quirks, s->Vp9);
    case SunxiVeCodecVc1: return SunxiVeHwVc1StartPicture(io, quirks, s->Vc1);
    default: return SunxiVeHwStartSlice(io, quirks, s->H264);
    }
}

/* The status register of the block a codec runs on (diagnostics). */
uint32_t VeAnyStatusRegister(SUNXI_VE_CODEC codec)
{
    switch (codec) {
    case SunxiVeCodecHevc:
    case SunxiVeCodecVp9: return SUNXI_VE_HEVC_STATUS;
    case SunxiVeCodecMpeg12:
    case SunxiVeCodecMpeg4:
    case SunxiVeCodecJpeg: return SUNXI_VE_MPEG_STATUS;
    case SunxiVeCodecVc1: return SUNXI_VE_VC1_STATUS;
    default: return SUNXI_VE_H264_STATUS;   /* H.264, VP8 */
    }
}

/* Lock held, engine idle or wedged. The decoder's bus reset asserted and released (VE_ENC0's bits untouched). */
static VOID VeCcuResetLocked(VE_DEVICE *d, const char *why)
{
    if (!d->CcuVeBgr) return;
    const ULONG v = READ_REGISTER_ULONG((PULONG)d->CcuVeBgr);
    WRITE_REGISTER_ULONG((PULONG)d->CcuVeBgr, v & ~VE_CCU_DEC_RST);
    KeStallExecutionProcessor(10);
    WRITE_REGISTER_ULONG((PULONG)d->CcuVeBgr, v | VE_CCU_DEC_RST);
    KeStallExecutionProcessor(10);
    const LONG n = InterlockedIncrement(&d->CcuResets);
    TraceLoggingWrite(SunxiTrace, "CedarVeCcuReset",
        TraceLoggingString(why, "Reason"),
        TraceLoggingHexUInt32(v, "VeBgrBefore"),
        TraceLoggingHexUInt32(READ_REGISTER_ULONG((PULONG)d->CcuVeBgr), "VeBgrAfter"),
        TraceLoggingInt32(n, "Count"));
}

/*
 * Diagnostics: the block's bitstream registers (whether the bit reader
 * moved: offset / length as the engine left them) and its progress, read
 * when the wait ended. H.264/VP8: VLD addr, offset, len, end, MB count,
 * CTRL; H.265/VP9: bits addr, offset, len, end, CTB count, CTRL; MPEG/JPEG:
 * VLD addr, offset, len, end, MB count, CTRL; VC-1: VBV base, offset, len,
 * end, STATUS (no MB counter is known), DEC_CTRL.
 */
static VOID VeAnyDiagRegisters(const SUNXI_VE_HW_IO *io, SUNXI_VE_CODEC codec, ULONG out[6])
{
    static const uint32_t h264[6] = { SUNXI_VE_H264_VLD_ADDR, SUNXI_VE_H264_VLD_OFFSET, SUNXI_VE_H264_VLD_LEN,
                                      SUNXI_VE_H264_VLD_END, SUNXI_VE_H264_CUR_MB_NUM, SUNXI_VE_H264_CTRL };
    static const uint32_t hevc[6] = { SUNXI_VE_HEVC_BITS_ADDR, SUNXI_VE_HEVC_BITS_OFFSET, SUNXI_VE_HEVC_BITS_LEN,
                                      SUNXI_VE_HEVC_BITS_END_ADDR, SUNXI_VE_HEVC_CTB_NUM, SUNXI_VE_HEVC_CTRL };
    static const uint32_t mpeg[6] = { SUNXI_VE_MPEG_VLD_ADDR, SUNXI_VE_MPEG_VLD_OFFSET, SUNXI_VE_MPEG_VLD_LEN,
                                      SUNXI_VE_MPEG_VLD_END, SUNXI_VE_MPEG_CRT_MB, SUNXI_VE_MPEG_CTRL };
    static const uint32_t vc1[6] = { SUNXI_VE_VC1_VBV_BASE, SUNXI_VE_VC1_VLD_OFFSET, SUNXI_VE_VC1_VLD_LEN,
                                     SUNXI_VE_VC1_VBV_END, SUNXI_VE_VC1_STATUS, SUNXI_VE_VC1_DEC_CTRL };
    const uint32_t *r = h264;
    switch (codec) {
    case SunxiVeCodecHevc:
    case SunxiVeCodecVp9: r = hevc; break;
    case SunxiVeCodecMpeg12:
    case SunxiVeCodecMpeg4:
    case SunxiVeCodecJpeg: r = mpeg; break;
    case SunxiVeCodecVc1: r = vc1; break;
    default: break;
    }
    for (ULONG i = 0u; i < 6u; ++i) out[i] = io->Read32(io->Context, r[i]);
}

/* Lock held. The engine back to a known state after a slice that failed or never finished. */
static VOID VeResetAfterSliceLocked(VE_DEVICE *d, const VE_ANY_SLICE *s)
{
    SUNXI_VE_HW_IO io = MakeVeIo(d);
    /* The whole decoder through the CCU first: a stuck bitstream DMA survives the VE's own reset bit. */
    VeCcuResetLocked(d, "job failed or timed out");
    if (s->Codec == SunxiVeCodecHevc || s->Codec == SunxiVeCodecVp9) SunxiVeHwHevcQuiesce(&io);
    if (s->Codec == SunxiVeCodecMpeg12 || s->Codec == SunxiVeCodecMpeg4) SunxiVeHwMpeg12Quiesce(&io);
    if (s->Codec == SunxiVeCodecJpeg) SunxiVeHwJpegQuiesce(&io);
    if (s->Codec == SunxiVeCodecVc1) SunxiVeHwVc1Quiesce(&io);
    SunxiVeHwReset(&io, d->Quirks, VeSliceWidth(s));
    InterlockedExchange(&d->ActiveCodec, (LONG)SunxiVeCodecH264);   /* the reset leaves the H.264 block selected */
    d->IfaceWidthInMbs = 0u;
}

/*
 * Lock held. Starts a checked slice. Without a callback it waits for the
 * engine and returns how the slice went, with the raw status in *irqStatus.
 */
static NTSTATUS VeExecuteSliceLocked(
    VE_DEVICE *d, const VE_ANY_SLICE *s, ULONGLONG fenceToken, BOOLEAN asyncCallback, ULONG *irqStatus)
{
    SUNXI_VE_HW_IO io = MakeVeIo(d);
    if (irqStatus) *irqStatus = 0u;

    InterlockedExchange(&d->LastIrqStatus, 0);
    KeClearEvent(&d->DoneEvent);

    KIRQL oldIrql;
    KeAcquireSpinLock(&d->CbLock, &oldIrql);
    d->ActiveFenceToken = fenceToken;
    d->ActiveAsyncCb = asyncCallback;
    KeReleaseSpinLock(&d->CbLock, oldIrql);

    /* Before the engine can interrupt: the ISR reads the status of the block that runs. */
    InterlockedExchange(&d->ActiveCodec, (LONG)s->Codec);
    const bool started = VeAnyStart(&io, d->Quirks, s);
    d->DiagStarted = started ? TRUE : FALSE;
    d->DiagMode = io.Read32(io.Context, SUNXI_VE_MODE);
    d->DiagStatusReg = io.Read32(io.Context, VeAnyStatusRegister(s->Codec));
    VeAnyDiagRegisters(&io, s->Codec, d->DiagRegs);
    if (!started) {
        /* The bit reader did not come back: nothing was started. */
        KeAcquireSpinLock(&d->CbLock, &oldIrql);
        d->ActiveAsyncCb = FALSE;
        KeReleaseSpinLock(&d->CbLock, oldIrql);
        InterlockedIncrement(&d->Faults);
        VeResetAfterSliceLocked(d, s);
        return STATUS_IO_DEVICE_ERROR;
    }
    if (asyncCallback) return STATUS_SUCCESS;

    LARGE_INTEGER timeout;
    timeout.QuadPart = -10000LL * VE_SLICE_TIMEOUT_MS;
    const NTSTATUS wst = KeWaitForSingleObject(&d->DoneEvent, Executive, KernelMode, FALSE, &timeout);
    const ULONG irqSt = (ULONG)InterlockedCompareExchange(&d->LastIrqStatus, 0, 0);
    if (irqStatus) *irqStatus = irqSt;
    d->DiagStatusReg = io.Read32(io.Context, VeAnyStatusRegister(s->Codec));
    VeAnyDiagRegisters(&io, s->Codec, d->DiagRegs);
    if (wst == STATUS_TIMEOUT || VeSliceFailed(irqSt)) {
        /* Every address register of the top and of the block, before any reset (only the decoder's 4 KiB: VE+0x800 up is the encoder). */
        const uint32_t block = VeAnyStatusRegister(s->Codec) & ~0xFFu;
        for (ULONG i = 0u; i < 64u; ++i) {
            d->DiagTop[i] = io.Read32(io.Context, 4u * i);
            d->DiagBlock[i] = io.Read32(io.Context, block + 4u * i);
        }
    }
    if (wst == STATUS_TIMEOUT) {
        InterlockedIncrement(&d->Faults);
        VeResetAfterSliceLocked(d, s);
        return STATUS_IO_TIMEOUT;
    }
    if (VeSliceFailed(irqSt)) {
        InterlockedIncrement(&d->Faults);
        /*
         * An error interrupt too gets the full reset: on the A7Z an HEVC
         * job that ended in an error (with an IOMMU L2 fault of the VE)
         * left the decoder unusable for H.264 until a reboot.
         */
        VeResetAfterSliceLocked(d, s);
        return STATUS_IO_DEVICE_ERROR;
    }
    InterlockedIncrement(&d->SlicesCompleted);
    return STATUS_SUCCESS;
}

/* An H.264 slice (the bring-up IOCTLs, SubmitSlicePhys, SubmitSliceChecked[Ex]). */
NTSTATUS VeRunAnySliceLocked(
    VE_DEVICE *d, const VE_ANY_SLICE *s, ULONGLONG fenceToken, BOOLEAN asyncCallback, ULONG *irqStatus)
{
    // The legacy callback can outlive the lock. Retire any pending idle
    // transition before starting it and leave that path at the boot OPP.
    if (!d->ClockOnline || asyncCallback || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        if (asyncCallback && KeGetCurrentIrql() == PASSIVE_LEVEL) VeDecoderIdle(d);
        return VeExecuteSliceLocked(d,s,fenceToken,asyncCallback,irqStatus);
    }
    const ULONGLONG now = KeQueryInterruptTime();
    if (!d->PepFile && now >= d->ClockRetryAt) {
        d->ClockRetryAt = now + 10000000ull;
        VeOpenPep(&GUID_SUNXI_VE_DEC_CLOCK_INTERFACE,&d->Pep,&d->PepFile);
    }
    if (!d->PepFile) return VeExecuteSliceLocked(d,s,fenceToken,FALSE,irqStatus);
    const ULONG width = VeSliceWidth(s), height = VeSliceHeight(s);
    NTSTATUS st = d->Pep.Report(d->Pep.Header.Context,VeClockBegin,width,height,0,&d->Clock);
    if (!NT_SUCCESS(st) || !d->Clock.Enabled) {
        VeDecoderIdle(d);
        return VeExecuteSliceLocked(d,s,fenceToken,FALSE,irqStatus);
    }
    d->ClockPending = TRUE;
    LARGE_INTEGER freq, start = KeQueryPerformanceCounter(&freq);
    st = VeExecuteSliceLocked(d,s,fenceToken,FALSE,irqStatus);
    const LONGLONG ticks = KeQueryPerformanceCounter(NULL).QuadPart - start.QuadPart;
    const ULONG us = (ULONG)(ticks * 1000000LL / freq.QuadPart);
    if (NT_SUCCESS(st) &&
        NT_SUCCESS(d->Pep.Report(d->Pep.Header.Context,VeClockDone,width,height,us,&d->Clock)) &&
        d->Clock.Enabled && d->Clock.IdleMs) {
        d->ClockDeadline = KeQueryInterruptTime() + 10000ull * d->Clock.IdleMs;
        WdfTimerStart(d->ClockTimer,WDF_REL_TIMEOUT_IN_MS(d->Clock.IdleMs));
    } else VeDecoderIdle(d);
    TraceLoggingWrite(SunxiTrace,"CedarVeDecodeClock",
        TraceLoggingUInt32(s->Codec,"Codec"),TraceLoggingUInt32(width,"Width"),
        TraceLoggingUInt32(height,"Height"),TraceLoggingUInt32(us,"ElapsedUs"),
        TraceLoggingUInt32(d->Clock.LastFrameMHz,"FrameMHz"),
        TraceLoggingUInt32(d->Clock.Errors,"ClockErrors"),TraceLoggingNTStatus(st,"Status"));
    return st;
}

NTSTATUS VeRunSliceLocked(
    VE_DEVICE *d, const SUNXI_VE_SLICE_DESC *desc, ULONGLONG fenceToken, BOOLEAN asyncCallback, ULONG *irqStatus)
{
    VE_ANY_SLICE s = { SunxiVeCodecH264, desc, NULL, NULL, NULL, NULL, NULL, NULL, NULL };
    return VeRunAnySliceLocked(d, &s, fenceToken, asyncCallback, irqStatus);
}

/* ---- parameters & IOMMU -------------------------------------------------- */

/* A DWORD under the service's Parameters key, or fallback. */
ULONG VeReadParameter(PCWSTR valueName, ULONG fallback)
{
    ULONG result = fallback;
    WDFKEY key = NULL;
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        UNICODE_STRING name;
        RtlInitUnicodeString(&name, valueName);
        ULONG value = 0u;
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value))) result = value;
        WdfRegistryClose(key);
    }
    return result;
}

/*
 * Passive, no lock held: finds sunxi_iommu's interface (once). Its device
 * object stays referenced through IommuFile until the device is released.
 */
NTSTATUS VeOpenIommu(SUNXI_IOMMU_INTERFACE *result, PFILE_OBJECT *owner)
{
    PWSTR list = NULL;
    NTSTATUS status = IoGetDeviceInterfaces(&GUID_SUNXI_IOMMU_INTERFACE, NULL, 0, &list);
    if (!NT_SUCCESS(status) || !list || !list[0]) {
        if (list) ExFreePool(list);
        TraceLoggingWrite(SunxiTrace, "CedarVeIommu", TraceLoggingString("no device interface", "State"));
        return NT_SUCCESS(status) ? STATUS_NOT_SUPPORTED : status;
    }
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, list);
    PFILE_OBJECT file = NULL;
    PDEVICE_OBJECT dev = NULL;
    status = IoGetDeviceObjectPointer(&name, FILE_READ_DATA, &file, &dev);
    ExFreePool(list);
    if (!NT_SUCCESS(status)) {
        TraceLoggingWrite(SunxiTrace, "CedarVeIommu", TraceLoggingString("open failed", "State"),
            TraceLoggingNTStatus(status, "Status"));
        return status;
    }

    PDEVICE_OBJECT top = IoGetAttachedDeviceReference(dev);
    KEVENT done;
    IO_STATUS_BLOCK iosb;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    SUNXI_IOMMU_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, top, NULL, 0, NULL, &done, &iosb);
    if (irp) {
        irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        PIO_STACK_LOCATION sl = IoGetNextIrpStackLocation(irp);
        sl->MinorFunction = IRP_MN_QUERY_INTERFACE;
        sl->Parameters.QueryInterface.InterfaceType = &GUID_SUNXI_IOMMU_INTERFACE;
        sl->Parameters.QueryInterface.Size = sizeof(iface);
        sl->Parameters.QueryInterface.Version = SUNXI_IOMMU_INTERFACE_VERSION;
        sl->Parameters.QueryInterface.Interface = (PINTERFACE)&iface;
        sl->Parameters.QueryInterface.InterfaceSpecificData = NULL;
        status = IoCallDriver(top, irp);
        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
            status = iosb.Status;
        }
    } else {
        status = STATUS_INSUFFICIENT_RESOURCES;
    }
    ObDereferenceObject(top);

    if (!NT_SUCCESS(status) || !iface.MapPages || !iface.Unmap || !iface.MapIdentity || !iface.SetTranslation) {
        ObDereferenceObject(file);
        TraceLoggingWrite(SunxiTrace, "CedarVeIommu", TraceLoggingString("no interface", "State"),
            TraceLoggingNTStatus(status, "Status"));
        return NT_SUCCESS(status) ? STATUS_NOT_SUPPORTED : status;
    }
    *result = iface;
    *owner = file;
    return STATUS_SUCCESS;
}

VOID VeFindIommu(VE_DEVICE *d)
{
    if (d->IommuTried) return;
    d->IommuTried = TRUE;
    if (VeReadParameter(L"UseIommu", 1u) == 0u) return;

    SUNXI_IOMMU_INTERFACE iface;
    PFILE_OBJECT file;
    NTSTATUS status = VeOpenIommu(&iface, &file);
    if (!NT_SUCCESS(status)) return;
    /* A started sunxi_iommu that left the hardware off answers STATUS_DEVICE_NOT_READY: work without it. */
    status = iface.SetTranslation(iface.Header.Context, SUNXI_IOMMU_MASTER_VE_DEC0, FALSE);
    if (!NT_SUCCESS(status)) {
        ObDereferenceObject(file);
        TraceLoggingWrite(SunxiTrace, "CedarVeIommu", TraceLoggingString("not enabled", "State"),
            TraceLoggingNTStatus(status, "Status"));
        return;
    }
    d->Iommu = iface;
    d->IommuFile = file;
    TraceLoggingWrite(SunxiTrace, "CedarVeIommu", TraceLoggingString("found", "State"));
}

/* Lock held, engine idle. VE_DEC0/1 on IOVAs (bring-up slices) or physical addresses (kernel interface). */
VOID VeTranslateLocked(VE_DEVICE *d, BOOLEAN translate)
{
    if (d->Translating == translate || !d->Iommu.SetTranslation) return;
    const NTSTATUS s0 = d->Iommu.SetTranslation(d->Iommu.Header.Context, SUNXI_IOMMU_MASTER_VE_DEC0, translate);
    const NTSTATUS s1 = d->Iommu.SetTranslation(d->Iommu.Header.Context, SUNXI_IOMMU_MASTER_VE_DEC1, translate);
    d->Translating = translate && NT_SUCCESS(s0) && NT_SUCCESS(s1);
}

/* ---- device --------------------------------------------------------------- */

static ULONG VeReadQuirks(VOID)
{
    return VeReadParameter(L"Quirks", SUNXI_VE_QUIRKS_DEFAULT);
}

static EVT_WDF_DEVICE_PREPARE_HARDWARE VePrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE VeRelease;

static NTSTATUS VePrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    VE_DEVICE *d = VeDev(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < SUNXI_VE_MIN_MMIO_BYTES) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    d->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    d->RegBytes = mem->u.Memory.Length;

    /* 32-bit addresses: the engine has no register for more. */
    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfilePacket, VE_DMA_MAX_BYTES);
    NTSTATUS status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &d->DmaEnabler);
    if (!NT_SUCCESS(status)) {
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
        return status;
    }

    SUNXI_VE_HW_IO io = MakeVeIo(d);
    d->Version = SunxiVeHwReadVersion(&io);
    d->Quirks = VeReadQuirks();
    /* The vendor sets mode bit 10 on these IP versions (decoder << 32 | encoder). */
    if (d->Version == 0x0003331000021320ULL || d->Version == 0x0003321000012011ULL ||
        d->Version == 0x0003332100021321ULL) {
        d->Quirks |= SUNXI_VE_QUIRK_MODE_BIT10;
    }
    /* The decoder's bus reset in the CCU, for VeCcuResetLocked (Parameters\CcuVeReset, default on). */
    if (VeReadParameter(L"CcuVeReset", 1u) != 0u && !d->CcuVeBgr) {
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)VE_CCU_VE_BGR_PHYS;
        d->CcuVeBgr = (volatile ULONG *)MmMapIoSpaceEx(pa, sizeof(ULONG), PAGE_READWRITE | PAGE_NOCACHE);
    }
    /* A decoder an earlier instance left wedged (a reload did not recover it on the A7Z): the bus reset first. */
    VeCcuResetLocked(d, "driver start");
    SunxiVeHwReset(&io, d->Quirks, 0u);
    TraceLoggingWrite(SunxiTrace, "CedarVeStart",
        TraceLoggingHexUInt64(d->Version, "IpVersion"),
        TraceLoggingHexUInt32(d->Quirks, "Quirks"),
        TraceLoggingHexUInt32(VeRead32(d, SUNXI_VE_MODE), "Mode"));
    d->Active = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS VeRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    VE_DEVICE *d = VeDev(Device);
    d->Active = FALSE;
    d->Configured = FALSE;
    if (d->Regs) {
        SUNXI_VE_HW_IO io = MakeVeIo(d);
        SunxiVeHwReset(&io, d->Quirks, 0u);
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
    }
    if (d->CcuVeBgr) {
        MmUnmapIoSpace((PVOID)d->CcuVeBgr, sizeof(ULONG));
        d->CcuVeBgr = NULL;
    }
    VeFreeBuffersLocked(d);     /* nothing else runs during release; translation off */
    if (d->DmaEnabler) { WdfObjectDelete(d->DmaEnabler); d->DmaEnabler = NULL; }
    if (d->IommuFile) {
        ObDereferenceObject(d->IommuFile);
        d->IommuFile = NULL;
    }
    RtlZeroMemory(&d->Iommu, sizeof(d->Iommu));
    d->IommuTried = FALSE;
    d->UseIommu = FALSE;
    return STATUS_SUCCESS;
}

static EVT_WDF_DRIVER_DEVICE_ADD VeAdd;
static EVT_WDF_DRIVER_UNLOAD VeUnload;

/* Is this the VE2 encoder (ACPI\RADXA901)? Its hardware IDs name it; the decoder is RADXA900. */
static BOOLEAN VeIsEncoder(_In_ PWDFDEVICE_INIT Init)
{
    WDFMEMORY mem = NULL;
    BOOLEAN enc = FALSE;
    if (!NT_SUCCESS(WdfFdoInitAllocAndQueryProperty(Init, DevicePropertyHardwareID, NonPagedPoolNx,
                                                    WDF_NO_OBJECT_ATTRIBUTES, &mem))) {
        return FALSE;
    }
    size_t bytes = 0;
    const WCHAR *ids = (const WCHAR *)WdfMemoryGetBuffer(mem, &bytes);
    const size_t chars = bytes / sizeof(WCHAR);
    static const WCHAR want[] = L"ACPI\\RADXA901";
    const size_t wantChars = ARRAYSIZE(want) - 1u;
    for (size_t i = 0; i < chars && ids[i] != L'\0' && !enc;) {
        size_t n = 0;
        while (i + n < chars && ids[i + n] != L'\0') n++;
        if (n == wantChars && _wcsnicmp(ids + i, want, wantChars) == 0) enc = TRUE;
        i += n + 1u;
    }
    WdfObjectDelete(mem);
    return enc;
}

static NTSTATUS VeAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    if (VeIsEncoder(Init)) return VeEncAdd(Driver, Init);
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = VePrepare;
    pnp.EvtDeviceReleaseHardware = VeRelease;
    pnp.EvtDeviceD0Entry = VeDecoderEnter;
    pnp.EvtDeviceD0Exit = VeDecoderExit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_FILEOBJECT_CONFIG fcfg;
    WDF_FILEOBJECT_CONFIG_INIT(&fcfg, WDF_NO_EVENT_CALLBACK, WDF_NO_EVENT_CALLBACK, VeFileCleanup);
    WdfDeviceInitSetFileObjectConfig(Init, &fcfg, WDF_NO_OBJECT_ATTRIBUTES);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, VE_DEVICE);
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    VE_DEVICE *d = VeDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    d->Quirks = SUNXI_VE_QUIRKS_DEFAULT;
    d->CachedFrames = -1;
    KeInitializeMutex(&d->Lock, 0);
    KeInitializeSpinLock(&d->CbLock);
    KeInitializeEvent(&d->DoneEvent, SynchronizationEvent, FALSE);

    WDF_TIMER_CONFIG timer;
    WDF_TIMER_CONFIG_INIT(&timer,VeDecoderIdleTimer);
    timer.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES timerAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttrs);
    timerAttrs.ParentObject = device;
    timerAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timer,&timerAttrs,&d->ClockTimer);
    if (!NT_SUCCESS(status)) d->ClockTimer = NULL;

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, VeIsr, VeDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = VeIoDeviceControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_CEDAR_VE, NULL);
    if (!NT_SUCCESS(status)) return status;

    return VeRegisterInterfaces(device, d);
}

static VOID VeUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    SunxiLogUnregister();
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;

    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, VeAdd);
    cfg.EvtDriverUnload = VeUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}
