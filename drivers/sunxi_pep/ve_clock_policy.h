/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#define SUNXI_VE_ENC_IDLE_MS 200u
/* Active middle and peak are indices into a validated firmware list.
 * Use cycles per submission period, with 70%/45% hysteresis. */
static unsigned int VeDemandLevel(unsigned int width, unsigned int height, unsigned int lastHz,
                                  unsigned int busyUs, unsigned int intervalUs, unsigned int *quietFrames,
                                  const unsigned long *rates, unsigned int count)
{
    if (!rates || !count) {
        if (quietFrames) *quietFrames = 0;
        return 0;
    }
    const unsigned int peak = count - 1u, middle = count / 2u;
    if ((unsigned long long)width * height > 1280u * 720u) {
        *quietFrames = 0;
        return peak;
    }
    if (!intervalUs || intervalUs >= SUNXI_VE_ENC_IDLE_MS * 1000u) {
        *quietFrames = 0;
        return middle;
    }
    const unsigned long long work = (unsigned long long)lastHz * busyUs;
    const unsigned long long capacity = (unsigned long long)rates[middle] * intervalUs;
    if (work >= capacity * 70u / 100u) {
        *quietFrames = 0;
        return peak;
    }
    if (lastHz == rates[peak]) {
        if (work > capacity * 45u / 100u) *quietFrames = 0;
        else ++*quietFrames;
        if (*quietFrames < 4u) return peak;
    }
    *quietFrames = 0;
    return middle;
}
