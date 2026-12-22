/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
// Allwinner GPADC v101. The caller serializes MMIO with the interrupt.
// GP_READ and GP_WRITE are also used by the host register tests.
#define GP_SR         0x00u
#define GP_CTRL       0x04u
#define GP_SELECT     0x08u
#define GP_FIFO_IE    0x0cu
#define GP_FIFO_IS    0x10u
#define GP_LOW_IE     0x20u
#define GP_HIGH_IE    0x24u
#define GP_DATA_IE    0x28u
#define GP_LOW_IS     0x30u
#define GP_HIGH_IS    0x34u
#define GP_DATA_IS    0x38u
#define GP_VALUE(n)   (0x80u + 4u*(n))
#define GP_START      (1u << 16)
#define GP_CALIBRATE  (1u << 17)
#define GP_MODE       (3u << 18)
#define GP_AUTO_CAL   (1u << 23)
#define GP_IRQS       0x7fu
#define GP_DRQ        (1u << 18)
#define GP_FIFO_IRQS  (3u << 16)
#define GP_RAW_MAX    4095u
#define GP_VREF_UV    1800000u
#define GP_CLOCK_HZ   24000000u
#define GP_CYCLES     (GP_CLOCK_HZ / 1000u)

typedef struct {
    unsigned Mask;
    unsigned Armed;
    unsigned Raw;
    unsigned Ready;
} GP_TRANSACTION;

static int GpValidParameters(unsigned count, unsigned mask, unsigned clock, unsigned vref)
{
    return count >= 1 && count <= 7 && mask && mask < (1u << count) &&
           clock == GP_CLOCK_HZ && vref == GP_VREF_UV;
}

static unsigned GpMicrovolts(unsigned raw)
{
    return (unsigned)(((unsigned long long)raw * GP_VREF_UV + GP_RAW_MAX / 2) / GP_RAW_MAX);
}

static void GpQuiesce(GP_IO *io, GP_TRANSACTION *state)
{
    GP_WRITE(io,GP_DATA_IE,0);
    GP_WRITE(io,GP_LOW_IE,0);
    GP_WRITE(io,GP_HIGH_IE,0);
    GP_WRITE(io,GP_FIFO_IE,GP_READ(io,GP_FIFO_IE) & ~GP_FIFO_IRQS);
    GP_WRITE(io,GP_CTRL,GP_READ(io,GP_CTRL) & ~(GP_START | GP_MODE | GP_AUTO_CAL | GP_CALIBRATE));
    GP_WRITE(io,GP_SELECT,0);
    GP_WRITE(io,GP_DATA_IS,GP_IRQS);
    GP_WRITE(io,GP_LOW_IS,GP_IRQS);
    GP_WRITE(io,GP_HIGH_IS,GP_IRQS);
    GP_WRITE(io,GP_FIFO_IS,GP_FIFO_IRQS);
    (void)GP_READ(io,GP_CTRL);
    state->Armed = 0;
    state->Ready = 0;
    state->Raw = 0;
}

static int GpInitialize(GP_IO *io, GP_TRANSACTION *state)
{
    // Reject an ADC still running under another owner's configuration.
    if ((GP_READ(io,GP_CTRL) & (GP_START | GP_CALIBRATE)) || GP_READ(io,GP_SELECT) ||
        (GP_READ(io,GP_FIFO_IE) & (GP_FIFO_IRQS | GP_DRQ)) ||
        GP_READ(io,GP_DATA_IE) || GP_READ(io,GP_LOW_IE) || GP_READ(io,GP_HIGH_IE)) return 0;
    GpQuiesce(io,state);
    // A733 V0.91 pp. 1593, 1598. Allow 100 us for acquisition, plus
    // the 13 conversion cycles and >3 guard cycles within 1 ms.
    const unsigned rate = ((GP_CYCLES - 1u) << 16) | (GP_CLOCK_HZ / 10000u - 1u);
    GP_WRITE(io,GP_SR,rate);
    return GP_READ(io,GP_SR) == rate;
}

static int GpStart(GP_IO *io, GP_TRANSACTION *state, unsigned channel)
{
    if (channel >= 7 || !(state->Mask & (1u << channel)) || state->Armed || state->Ready)
        return 0;
    unsigned ctrl = GP_READ(io,GP_CTRL);
    if (ctrl & (GP_START | GP_CALIBRATE)) return 0;
    ctrl &= ~(GP_MODE | GP_AUTO_CAL);
    state->Armed = 1u << channel;
    GP_WRITE(io,GP_SELECT,state->Armed);
    GP_WRITE(io,GP_DATA_IS,GP_IRQS);
    GP_WRITE(io,GP_DATA_IE,state->Armed);
    // Single mode with the default automatic calibration. Manual
    // calibration is a separate operation and can outlive DATA_INTS.
    GP_WRITE(io,GP_CTRL,ctrl | GP_AUTO_CAL | GP_START);
    return 1;
}

// Data ready can precede the end of this channel's ADC cycle.
// Leave the selection in place until the ADC has actually gone idle.
static int GpFinish(GP_IO *io, GP_TRANSACTION *state)
{
    if (!state->Ready || (GP_READ(io,GP_CTRL) & (GP_START | GP_CALIBRATE))) return 0;
    GP_WRITE(io,GP_SELECT,0);
    state->Ready = 0;
    return 1;
}

static int GpInterrupt(GP_IO *io, GP_TRANSACTION *state)
{
    const unsigned pending = GP_READ(io,GP_DATA_IS) & GP_IRQS;
    if (!pending) return 0;
    const unsigned channelBit = state->Armed;
    if (!(pending & channelBit)) {
        GP_WRITE(io,GP_DATA_IS,pending);
        return 1;
    }
    GP_WRITE(io,GP_DATA_IE,0);
    unsigned channel = 0;
    while ((channelBit >> channel) != 1u) ++channel;
    const unsigned data = GP_READ(io,GP_VALUE(channel));
    GP_WRITE(io,GP_DATA_IS,pending);
    state->Raw = data;
    state->Armed = 0;
    state->Ready = 1;
    return 2;
}
