/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include "ve_clock_policy.h"
int main(void)
{
    const unsigned long rates[] = {180000000u,270000000u,540000000u};
    unsigned int quiet = 0;
    assert(VeDemandLevel(1920,1080,0,0,0,&quiet,rates,3) == 2);
    assert(VeDemandLevel(1280,720,0,0,0,&quiet,rates,3) == 1);
    assert(VeDemandLevel(1280,720,rates[1],8000,10000,&quiet,rates,3) == 2);
    for (int i=0; i<3; ++i)
        assert(VeDemandLevel(320,240,rates[2],300,30000,&quiet,rates,3) == 2);
    assert(VeDemandLevel(320,240,rates[2],300,30000,&quiet,rates,3) == 1);
    assert(VeDemandLevel(320,240,rates[2],300,200000,&quiet,rates,3) == 1);
    assert(VeDemandLevel(1920,1080,0,0,0,&quiet,rates,1) == 0);
    return 0;
}
