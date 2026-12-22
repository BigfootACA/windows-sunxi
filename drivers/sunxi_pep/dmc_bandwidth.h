/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

/* The two TA counters cover peripheral traffic. CPU direct traffic has
 * separate counters and continues to vote through PPM. Hz is ordered
 * fastest first. Work entirely in bytes per sample, without truncating
 * the utilization to integer percentages. A733 has a 32-bit DDR bus. */
static ULONG DmcBandwidthId(const ULONG *hz, ULONG count, ULONG active,
                            ULONGLONG bytes, ULONG ms, ULONG up, ULONG diff)
{
    ULONGLONG load = bytes * 100;
    ULONGLONG capacity = (ULONGLONG)hz[active] * 8 * ms / 1000;
    if (load > capacity * up) {
        while (active && load > capacity * up) {
            --active;
            capacity = (ULONGLONG)hz[active] * 8 * ms / 1000;
        }
    } else if (load < capacity * (up - diff)) {
        /* Reject a downshift that would immediately cross the upper
         * threshold. The worker still drops only one step per hold. */
        while (active + 1 < count && load < capacity * (up - diff)) {
            capacity = (ULONGLONG)hz[active + 1] * 8 * ms / 1000;
            if (load > capacity * up) break;
            ++active;
        }
    }
    return active;
}

/* Leave the PMU integration window unchanged. Only skip worker polls
 * after four consecutive quiet windows at the slowest trained state.
 * Do not extend already long firmware intervals beyond 100 ms. */
static ULONG DmcPollMs(ULONG *quiet, ULONG ms, ULONG feedback, ULONG atFloor,
                       ULONG floorHz, ULONGLONG bytes, ULONG lowPercent)
{
    ULONGLONG capacity = (ULONGLONG)floorHz * 8 * ms / 1000;
    if (!feedback || !atFloor || bytes * 100 >= capacity * lowPercent || ms > 50) {
        *quiet = 0;
        return ms;
    }
    if (*quiet < 4) ++*quiet;
    if (*quiet < 4) return ms;
    return ms * (ms <= 25 ? 4 : 2);
}
