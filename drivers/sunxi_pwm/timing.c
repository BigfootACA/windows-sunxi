/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pwm_hw.h"

// Counter product stays below 2^32. Supported source rates are at least
// 1 kHz and at most 1 GHz, bounding both quotient and remainder products.
static PWM_PERIOD PeriodFromCounts(const PWM_CHANNEL *channel, ULONG prescaler, ULONG cycles)
{
    ULONGLONG ticks = (ULONGLONG)channel->Divider * prescaler * cycles;
    ULONG hz = channel->ClockHz;
    return ticks * (PWM_PS_PER_SECOND / hz) +
        (ticks * (PWM_PS_PER_SECOND % hz) + hz / 2) / hz;
}

PWM_PERIOD PwmMinimum(const PWM_CHANNEL *channel)
{
    return PeriodFromCounts(channel, 1, 1);
}

PWM_PERIOD PwmMaximum(const PWM_CHANNEL *channel)
{
    return PeriodFromCounts(channel, PWM_MAX_PRESCALER, PWM_MAX_CYCLES);
}

PWM_PERIOD PwmActual(const PWM_CHANNEL *channel)
{
    return PeriodFromCounts(channel, channel->Timing.Prescaler, channel->Timing.Cycles);
}

PWM_PERIOD PwmChooseTiming(const PWM_CHANNEL *channel, PWM_PERIOD desired, PWM_TIMING *timing)
{
    PWM_PERIOD bestError = MAXULONGLONG;
    PWM_PERIOD best = 0;

    for (ULONG prescaler = 1; prescaler <= PWM_MAX_PRESCALER; ++prescaler) {
        ULONG first = 1, last = PWM_MAX_CYCLES;
        while (first < last) {
            ULONG middle = first + (last - first) / 2;
            if (PeriodFromCounts(channel, prescaler, middle) < desired) first = middle + 1;
            else last = middle;
        }
        PWM_PERIOD period = PeriodFromCounts(channel, prescaler, first);
        if (first > 1 && period > desired) {
            PWM_PERIOD lower = PeriodFromCounts(channel, prescaler, first - 1);
            if (desired - lower <= period - desired) {
                period = lower;
                --first;
            }
        }
        PWM_PERIOD error = period > desired ? period - desired : desired - period;
        if (error < bestError) {
            timing->Prescaler = prescaler;
            timing->Cycles = first;
            bestError = error;
            best = period;
        }
        if (!error) break;
    }
    return best;
}

ULONG PwmDutyCounts(PWM_PERCENTAGE duty, ULONG cycles)
{
    if (duty == MAXULONGLONG) return cycles;
    // Round the high half of the 64-bit fraction times the 16-bit count.
    ULONGLONG high = (duty >> 32) * cycles;
    ULONGLONG low = (duty & MAXULONG) * cycles;
    return (ULONG)((high + (low >> 32) + (1ULL << 31)) >> 32);
}

PWM_PERCENTAGE PwmDutyFraction(ULONG count, ULONG cycles)
{
    return (MAXULONGLONG / cycles) * count + ((MAXULONGLONG % cycles) * count) / cycles;
}
