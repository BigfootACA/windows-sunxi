/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include "ve_clock_policy.h"
int main(void)
{
    const unsigned long rates[] = {180000000u,270000000u,540000000u};
    const unsigned long twoRates[] = {200000000u,600000000u};
    unsigned int quiet = 0;

    /* Empty / NULL table guards. */
    quiet = 3;
    assert(VeDemandLevel(1920,1080,0,0,0,&quiet,rates,0) == 0 && quiet == 0);
    quiet = 2;
    assert(VeDemandLevel(1280,720,0,0,0,&quiet,NULL,3) == 0 && quiet == 0);
    assert(VeDemandLevel(1280,720,0,0,0,NULL,NULL,0) == 0);

    /* Resolution thresholds (720p exact vs above 720p and 32-bit overflow width*height). */
    assert(VeDemandLevel(1920,1080,0,0,0,&quiet,rates,3) == 2 && quiet == 0);
    assert(VeDemandLevel(1280,721,0,0,0,&quiet,rates,3) == 2 && quiet == 0);
    assert(VeDemandLevel(70000,70000,0,0,0,&quiet,rates,3) == 2 && quiet == 0);
    assert(VeDemandLevel(1280,720,0,0,0,&quiet,rates,3) == 1 && quiet == 0);

    /* Exact 70% upshift threshold: capacity = 270e6 * 10000 = 2.7e12, 70% = 1.89e12. */
    assert(VeDemandLevel(1280,720,rates[1],7000,10000,&quiet,rates,3) == 2 && quiet == 0);
    assert(VeDemandLevel(1280,720,rates[1],6999,10000,&quiet,rates,3) == 1 && quiet == 0);
    assert(VeDemandLevel(1280,720,rates[1],8000,10000,&quiet,rates,3) == 2 && quiet == 0);

    /* Peak-to-middle 45% hysteresis: 3 quiet frames stay peak, 1 busy resets counter, then 4 drop. */
    for (int i=0; i<3; ++i)
        assert(VeDemandLevel(320,240,rates[2],300,30000,&quiet,rates,3) == 2);
    assert(quiet == 3);
    /* Busy frame (> 45% of 270e6 * 10000 = 1.215e12; 540e6 * 2251 = 1.21554e12) resets quiet. */
    assert(VeDemandLevel(320,240,rates[2],2251,10000,&quiet,rates,3) == 2 && quiet == 0);
    /* Exactly 45% (540e6 * 2250 = 1.215e12) counts as quiet; 4 frames drop to middle. */
    for (int i=0; i<3; ++i)
        assert(VeDemandLevel(320,240,rates[2],2250,10000,&quiet,rates,3) == 2);
    assert(VeDemandLevel(320,240,rates[2],2250,10000,&quiet,rates,3) == 1 && quiet == 0);

    /* Idle interval boundary: 199999 us stays in active path, 200000 us resets to middle. */
    quiet = 0;
    assert(VeDemandLevel(320,240,rates[2],300,199999,&quiet,rates,3) == 2 && quiet == 1);
    assert(VeDemandLevel(320,240,rates[2],300,200000,&quiet,rates,3) == 1 && quiet == 0);

    /* Single-rate and two-rate tables. */
    assert(VeDemandLevel(1920,1080,0,0,0,&quiet,rates,1) == 0);
    assert(VeDemandLevel(1280,720,0,0,0,&quiet,twoRates,2) == 1);
    assert(VeDemandLevel(1920,1080,0,0,0,&quiet,twoRates,2) == 1);

    puts("PASS VE clock policy bounds, thresholds, hysteresis and idle reset");
    return 0;
}
