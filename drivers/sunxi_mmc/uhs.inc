// Removable SD UHS-I and non-removable eMMC DDR52/HS200.
static BOOLEAN MmcUhsCapable(const MMC_SLOT *s)
{
    return s->UhsSdr50 || s->UhsSdr104 || s->UhsDdr50 || s->EmmcDdr52 || s->EmmcHs200;
}

static BOOLEAN NeedsTuning(const MMC_SLOT *s)
{
    return s->Speed == SdBusSpeedSDR50 || s->Speed == SdBusSpeedSDR104 || s->Speed == SdBusSpeedHS200;
}

// sdport may probe at 1.8 V, cycle the slot, then replay its cached CMD6
// selection without another check or CMD11. The supply of the card stays on
// (it also feeds VCC-IO), so a card that took CMD11 is still at 1.8 V then:
// CardAt18, and SetSpeed brings the IO to 1.8 V as well. For a memory card at
// known 3.3 V translate group 1. This excludes ACMD6, SDIO and MMC.
static BOOLEAN StaleUhsSwitch(const MMC_SLOT *s, const SDPORT_COMMAND *cmd)
{
    ULONG function = cmd->Argument & 15;
    return MmcUhsCapable(s) && s->HighSpeed && !s->AtIo18 && !s->VoltageUnknown &&
        !s->CardAt18 && cmd->Index == 6 && cmd->Class != SdCommandClassApp && (cmd->Argument & BIT32(31)) &&
        function >= 2 && function <= 4 && cmd->TransferDirection == SdTransferDirectionRead &&
        cmd->Length == 64 && cmd->TransferMethod == SdTransferMethodPio && cmd->DataBuffer;
}

static ULONG SpeedLimit(SDPORT_BUS_SPEED speed)
{
    switch (speed) {
    case SdBusSpeedSDR104: return 208000000;
    case SdBusSpeedHS200: return 200000000;
    case SdBusSpeedSDR50: return 100000000;
    case SdBusSpeedHigh:
    case SdBusSpeedSDR25:
    case SdBusSpeedDDR50: return 52000000;
    default: return 25000000;
    }
}

static VOID SetReadThreshold(MMC_SLOT *s, ULONG bytes)
{
    // SDR50/104 cannot pause mid-block. Wait for space for a complete block,
    // bounded to 512 bytes (within FIFO depth minus RX trigger; BSP SDXC_CARD_RD_THLD_SIZE).
    ULONG v = MmcRead(s, SmThreshold) & ~0x0fff0001UL;
    MmcWrite(s, SmThreshold, (bytes && bytes <= 512u) ? v | (bytes << 16) | 1u : v);
}

static VOID SampleDelay(MMC_SLOT *s, ULONG tap)
{
    if (tap > 0x3fu) tap = 0x3fu;
    if (s->Tm4) {
        // TM4 phase and CRC mode are already set while the bus clock is gated.
        MmcWrite(s, SmSampleDelay, (MmcRead(s, SmSampleDelay) & ~0x3fu) | BIT32(7) | tap);
        return;
    }
    MmcWrite(s, SmTiming, MmcRead(s, SmTiming) & ~(TimingNew | 0x330u));
    MmcWrite(s, SmCrcDetect, (MmcRead(s, SmCrcDetect) & ~15u) | 3u);
    MmcWrite(s, SmSampleDelay, BIT32(7) | tap);
}

// BSP TM4 speed mode 3 packs four taps per word, least significant
// byte first. Bins 3, 4 and 5 cover HS200 clocks above legacy HS.
static ULONG Tm4Seed(const MMC_SLOT *s, ULONG hz)
{
    if (hz <= 100000000u) return s->Tm4Sm3[0] >> 24;
    return (s->Tm4Sm3[1] >> (hz <= 150000000u ? 0 : 8)) & 0xffu;
}

static VOID ApplyTiming(MMC_SLOT *s, ULONG hz)
{
    // Same default phases as SunxiSmhcDxe. Change while SDCLK is gated.
    BOOLEAN high = hz > 26000000 && hz <= 52000000;
    ULONG drive = MmcRead(s, SmDriveDelay) & ~(BIT32(16) | BIT32(17));
    ULONG phase = MmcRead(s, SmTiming) & ~(TimingNew | 0x330u);
    ULONG control = MmcRead(s, SmGctrl) & ~(GctrlDdr | GctrlSoftReset | GctrlFifoReset | GctrlDmaReset);
    if (s->Speed == SdBusSpeedDDR50) control |= GctrlDdr;
    MmcWrite(s, SmGctrl, control);
    MmcWrite(s, SmDriveDelay, drive | BIT32(16) | (high ? BIT32(17) : 0));
    if (s->Tm4 && hz > SpeedLimit(SdBusSpeedHigh)) {
        // CMD at 180 degrees, DAT at 90. Select 1x before the first
        // HS200 command, even if sdport sets the speed after the clock.
        MmcWrite(s, SmTiming, phase);
        MmcWrite(s, SmEmmcDdr, MmcRead(s, SmEmmcDdr) & ~BIT32(31));
        MmcWrite(s, SmCrcDetect, (MmcRead(s, SmCrcDetect) & ~15u) | 3u);
        MmcWrite(s, SmStrobeDelay, (MmcRead(s, SmStrobeDelay) & ~0x3fu) | BIT32(7));
        SampleDelay(s,s->Tuned ? s->Sample : Tm4Seed(s,hz));
        return;
    }
    if (s->Tuned && NeedsTuning(s)) {
        SampleDelay(s, s->Sample);
    } else {
        if (high) phase |= 0x110;
        MmcWrite(s, SmSampleDelay, MmcRead(s, SmSampleDelay) & ~BIT32(7));
        MmcWrite(s, SmTiming, phase);
        MmcWrite(s, SmTiming, phase | TimingNew);
    }
}

static NTSTATUS SetSpeed(MMC_SLOT *s, SDPORT_BUS_SPEED speed)
{
    switch (speed) {
    case SdBusSpeedNormal: case SdBusSpeedSDR12: case SdBusSpeedSDR25: break;
    case SdBusSpeedHigh: if (!s->HighSpeed) return STATUS_NOT_SUPPORTED; break;
    case SdBusSpeedSDR50: if (!s->UhsSdr50) return STATUS_NOT_SUPPORTED; break;
    case SdBusSpeedSDR104: if (!s->UhsSdr104) return STATUS_NOT_SUPPORTED; break;
    case SdBusSpeedDDR50: if (!s->UhsDdr50 && !s->EmmcDdr52) return STATUS_NOT_SUPPORTED; break;
    case SdBusSpeedHS200: if (!s->EmmcHs200) return STATUS_NOT_SUPPORTED; break;
    default: return STATUS_NOT_SUPPORTED;
    }
    if (!MmcUhsCapable(s)) return STATUS_SUCCESS;
    if (speed >= SdBusSpeedSDR50 && s->CardAt18 && !s->AtIo18 && !s->HsFallback) {
        // CMD6 has just selected the mode. No CMD11: the card is at 1.8 V.
        NTSTATUS status = MmcPowerVoltage(s, TRUE);
        ULONG requested = (ULONG)speed;
        TraceLoggingWrite(SunxiTrace,"SdCardAt18",TraceLoggingUInt32(requested,"Speed"),
            TraceLoggingHexInt32(status,"Status"));
        if (!NT_SUCCESS(status)) {
            // Windows does not know that the slot needs the PMIC: at boot its
            // driver may start after this one.
            // While it is not there the IO stays as it is, and the card
            // works at 50 MHz as after a failed tuning. sdport sets the speed
            // again when it starts the card: the next try. An error here would
            // leave sdport without the clock of the card.
            if (s->VoltageUnknown || speed == SdBusSpeedDDR50) return status;
            s->Tuned = FALSE;
            s->TuningFallback = TRUE;
            s->Speed = SdBusSpeedSDR25;
            return s->RequestedHz ? MmcClock(s, s->RequestedHz) : STATUS_SUCCESS;
        }
    }
    if (speed >= SdBusSpeedSDR50 && (!s->AtIo18 || s->VoltageUnknown)) {
        if (!s->HsFallback || s->VoltageUnknown) return STATUS_INVALID_DEVICE_STATE;
        speed = SdBusSpeedHigh;
    }
    if (speed != s->Speed) s->Tuned = FALSE;
    s->TuningFallback = FALSE;
    s->Speed = speed;
    return s->RequestedHz ? MmcClock(s, s->RequestedHz) : STATUS_SUCCESS;
}

// SD Physical Layer 4-bit tuning pattern, least significant byte first.
static const ULONG SdPattern[] = {
    0x00ff0fff, 0xccc3ccff, 0xffcc3cc3, 0xeffefffe,
    0xddffdfff, 0xfbfffbff, 0xff7fffbf, 0xefbdf777,
    0xf0fff0ff, 0x3cccfc0f, 0xcfcc33cc, 0xeeffefff,
    0xfdfffdff, 0xffbfffdf, 0xfff7ffbb, 0xde7b7ff7
};

// JEDEC 8-bit CMD21 tuning block in FIFO word order.
static const ULONG MmcPattern[] = {
    0xff00ffff, 0x0000ffff, 0xccccffff, 0xcccc33cc,
    0xcc3333cc, 0xffffcccc, 0xffffeeff, 0xffeeeeff,
    0xffddffff, 0xddddffff, 0xbbffffff, 0xbbffffff,
    0xffffffbb, 0xffffff77, 0x77ff7777, 0xffeeddbb,
    0x00ffffff, 0x00ffffff, 0xccffff00, 0xcc33cccc,
    0x3333cccc, 0xffcccccc, 0xffeeffff, 0xeeeeffff,
    0xddffffff, 0xddffffff, 0xffffffdd, 0xffffffbb,
    0xffffbbbb, 0xffff77ff, 0xff7777ff, 0xeeddbb77
};

typedef struct _MMC_TUNING_FAILURES {
    ULONG Late;         // Blocks that ended by the deadline
    ULONG Errors;       // Blocks that ended by an error flag
    ULONG FirstRaw;     // RINT of the first failed block
    ULONG FirstWords;   // Words the first failed block delivered
    ULONG LastRaw;
    ULONG LastWords;
} MMC_TUNING_FAILURES;

// The card still works on a tuning command that failed at the host, and it
// ignores the next command until its block is out (0.3 ms on a tested card,
// 150 ms / 40 at most).
static VOID TuningSettle(VOID)
{
    LARGE_INTEGER wait;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        wait.QuadPart = -40000;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &wait);
    } else {
        for (ULONG i = 0; i < 80; ++i) KeStallExecutionProcessor(50);
    }
}

// A block that failed can leave the data state machine busy, and a FIFO reset
// alone does not end that: every later sample point then fails too. Reset the
// host and put back what the reset loses, as SunxiSmhcDxe does. The clock of
// the card runs on, so the card can finish.
static BOOLEAN TuningReset(MMC_SLOT *s, ULONG raw, ULONG words, MMC_TUNING_FAILURES *f)
{
    static const ULONG Kept[] = {
        SmTimeout, SmWidth, SmBlockSize, SmByteCount, SmFifoTrigger,
        SmThreshold, SmCrcDetect, SmEmmcDdr, SmDriveDelay, SmSampleDelay,
        SmStrobeDelay, SmTiming
    };
    ULONG value[RTL_NUMBER_OF(Kept)];
    const ULONG bits = GctrlSoftReset | GctrlFifoReset | GctrlDmaReset;
    if (f->Late + f->Errors == 0) {
        f->FirstRaw = raw;
        f->FirstWords = words;
    }
    f->LastRaw = raw;
    f->LastWords = words;
    if (raw & MMC_INT_ERROR) ++f->Errors; else ++f->Late;
    for (ULONG i = 0; i < RTL_NUMBER_OF(Kept); ++i) value[i] = MmcRead(s, Kept[i]);
    MmcWrite(s, SmGctrl, MmcRead(s, SmGctrl) | bits);
    if (!NT_SUCCESS(SunxiPoll32(&s->Mmio, SmGctrl, bits, 0, 10000))) return FALSE;
    for (ULONG i = 0; i < RTL_NUMBER_OF(Kept); ++i) MmcWrite(s, Kept[i], value[i]);
    if (!NT_SUCCESS(MmcUpdateClock(s, FALSE))) return FALSE;
    TuningSettle();
    MmcWrite(s, SmRint, MAXULONG & ~(IntSdio | MMC_INT_CARD));
    return TRUE;
}

static BOOLEAN ReadTuningBlock(MMC_SLOT *s, BOOLEAN emmc8, MMC_TUNING_FAILURES *f, BOOLEAN *fatal)
{
    ULONG i = 0;
    const ULONG *pattern = emmc8 ? MmcPattern : SdPattern;
    const ULONG words = emmc8 ? RTL_NUMBER_OF(MmcPattern) : RTL_NUMBER_OF(SdPattern);
    const ULONG cmdIdx = emmc8 ? 21u : 19u;
    ULONG ctrl = (MmcRead(s, SmGctrl) & ~(GctrlDma | GctrlSoftReset | GctrlFifoReset | GctrlDmaReset)) | GctrlAhb;
    MmcWrite(s, SmGctrl, ctrl | GctrlFifoReset);
    if (!NT_SUCCESS(SunxiPoll32(&s->Mmio, SmGctrl, GctrlFifoReset, 0, 100))) return FALSE;
    MmcWrite(s, SmRint, MAXULONG & ~(IntSdio | MMC_INT_CARD));
    MmcWrite(s, SmArgument, 0);
    MmcWrite(s, SmCommand, CmdStart | CmdWaitData | CmdResponse | CmdCrc | CmdData | cmdIdx);
    BOOLEAN match = TRUE;
    // 40 blocks take at most 150 ms. KeQueryInterruptTime moves in clock ticks
    // that are longer than this limit, so use the precise time.
    ULONGLONG counter, start = KeQueryInterruptTimePrecise(&counter);
    ULONG raw;
    do {
        raw = MmcRead(s, SmRint);
        if (raw & MMC_INT_ERROR) {
            if (!TuningReset(s, raw, i, f)) *fatal = TRUE;
            return FALSE;
        }
        if (i < words && !(MmcRead(s, SmStatus) & StatusFifoEmpty)) {
            ULONG val = MmcRead(s, s->Variant->FifoOffset);
            if (val != pattern[i]) match = FALSE;
            ++i;
        }
        if (i == words &&
            (raw & (IntCommandDone | IntDataDone)) == (IntCommandDone | IntDataDone))
            return match;
    } while (KeQueryInterruptTimePrecise(&counter) - start < 40000u);
    if (!TuningReset(s, raw, i, f)) *fatal = TRUE;
    return FALSE;
}

static NTSTATUS TuneSd(MMC_SLOT *s)
{
    if (s->HsFallback && !s->AtIo18 && !s->VoltageUnknown && s->Speed == SdBusSpeedHigh)
        return STATUS_SUCCESS; // The negotiated HS mode does not use CMD19.
    if (s->TuningFallback) return STATUS_SUCCESS;
    const BOOLEAN emmc8 = (s->Speed == SdBusSpeedHS200) ||
        (s->EmmcHs200 && s->AtIo18 && !s->VoltageUnknown && MmcRead(s, SmWidth) == 2u && s->ActualHz > 52000000u);
    const ULONG wantWidth = emmc8 ? 2u : 1u;
    const ULONG blkBytes = emmc8 ? sizeof(MmcPattern) : sizeof(SdPattern);
    if (s->Tm4 && (!emmc8 || s->ActualHz <= SpeedLimit(SdBusSpeedHigh))) return STATUS_NOT_SUPPORTED;
    // sdport serializes this synchronous bus operation against requests.
    // Leave card-detect IRQs enabled, poll only the command/data flags.
    if ((!NeedsTuning(s) && !emmc8) || !s->AtIo18 || s->VoltageUnknown || MmcRead(s, SmWidth) != wantWidth)
        return STATUS_NOT_SUPPORTED;
    if (s->Current || s->RequestInterrupts || s->Stopping) return STATUS_DEVICE_BUSY;
    ULONG timing = MmcRead(s, SmTiming), sample = MmcRead(s, SmSampleDelay);
    ULONG crc = MmcRead(s, SmCrcDetect), ctrl = MmcRead(s, SmGctrl);
    ULONG threshold = MmcRead(s, SmThreshold);
    ULONG block = MmcRead(s, SmBlockSize), count = MmcRead(s, SmByteCount);
    ULONG best = 0, width = 0, run = 0;
    BOOLEAN fatal = FALSE;
    MMC_TUNING_FAILURES failures = { 0 };
    NTSTATUS status = STATUS_IO_DEVICE_ERROR;
    s->Tuned = FALSE;
    MmcWrite(s, SmBlockSize, blkBytes);
    MmcWrite(s, SmByteCount, blkBytes);
    SetReadThreshold(s, blkBytes);
    for (ULONG tap = 0; tap < 64; ++tap) {
        if (MediaAbsent(s)) {
            status = STATUS_NO_MEDIA_IN_DEVICE;
            break;
        }
        SampleDelay(s, tap);
        if (ReadTuningBlock(s, emmc8, &failures, &fatal) &&
            ReadTuningBlock(s, emmc8, &failures, &fatal)) {
            if (++run > width) {
                width = run;
                best = tap + 1 - run;
            }
        } else {
            run = 0;
            if (fatal) {
                s->RecoveryRequired = TRUE;
                status = STATUS_IO_TIMEOUT;
                break;
            }
        }
    }
    ULONG center = best + width / 2;
    if (status == STATUS_IO_DEVICE_ERROR && width >= 12) {
        SampleDelay(s, center);
        if (ReadTuningBlock(s, emmc8, &failures, &fatal)) status = STATUS_SUCCESS;
        else if (fatal) {
            s->RecoveryRequired = TRUE;
            status = STATUS_IO_TIMEOUT;
        }
    }
    MmcWrite(s, SmThreshold, threshold);
    MmcWrite(s, SmGctrl, ctrl | GctrlFifoReset);
    if (!NT_SUCCESS(SunxiPoll32(&s->Mmio, SmGctrl, GctrlFifoReset, 0, 100))) {
        s->RecoveryRequired = TRUE;
        status = STATUS_IO_TIMEOUT;
    }
    MmcWrite(s, SmBlockSize, block);
    MmcWrite(s, SmByteCount, count);
    MmcWrite(s, SmRint, MAXULONG & ~(IntSdio | MMC_INT_CARD));
    if (MediaAbsent(s)) status = STATUS_NO_MEDIA_IN_DEVICE;
    if (NT_SUCCESS(status)) {
        if (emmc8) s->Speed = SdBusSpeedHS200;
        s->Sample = center;
        s->Tuned = TRUE;
    } else {
        ULONG clk = MmcRead(s, SmClock) & ~ClockMaskData0;
        MmcWrite(s, SmClock, clk & ~ClockEnable);
        (void)MmcUpdateClock(s, FALSE);
        MmcWrite(s, SmTiming, timing);
        MmcWrite(s, SmCrcDetect, crc);
        MmcWrite(s, SmSampleDelay, sample);
        MmcWrite(s, SmClock, clk);
        (void)MmcUpdateClock(s, FALSE);
    }
    if (status == STATUS_IO_DEVICE_ERROR && !emmc8) {
        // sdport gives the card up when tuning fails. SDR50 and SDR104 work
        // from 0 Hz on, and up to 50 MHz the fixed phases do: go on there.
        s->TuningFallback = TRUE;
        s->Speed = SdBusSpeedSDR25;
        status = MmcClock(s, s->RequestedHz);
        if (!NT_SUCCESS(status)) s->TuningFallback = FALSE;
    }
    TraceLoggingWrite(SunxiTrace,"SdTuning",TraceLoggingUInt32(best,"First"),
        TraceLoggingUInt32(width,"Width"),TraceLoggingUInt32(center,"Tap"),
        TraceLoggingUInt32(failures.Late,"Late"),TraceLoggingUInt32(failures.Errors,"Errors"),
        TraceLoggingHexUInt32(failures.FirstRaw,"FirstRaw"),TraceLoggingUInt32(failures.FirstWords,"FirstWords"),
        TraceLoggingHexUInt32(failures.LastRaw,"LastRaw"),TraceLoggingUInt32(failures.LastWords,"LastWords"),
        TraceLoggingUInt32(s->TuningFallback,"Fallback"),
        TraceLoggingHexInt32(status,"Status"));
    return status;
}
