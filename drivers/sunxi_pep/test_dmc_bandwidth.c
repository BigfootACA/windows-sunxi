/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
#include "dmc_bandwidth.h"

int main(void)
{
    /* Captured PEP0 training data. Use 64-bit math even for saturated
     * PMU counters and the largest accepted sampling interval. */
    static const ULONG hz[]={1800000000,1200000000,800000000,400000000};
    for (ULONG id=0; id<4; ++id) {
        assert(DmcBandwidthId(hz,4,id,0,25,50,20)==3);
        assert(DmcBandwidthId(hz,4,id,4ull*UINT32_MAX*256,1000,50,20)==0);
        ULONG previous=3;
        for (ULONGLONG bytes=0; bytes<=400000000; bytes+=10000) {
            ULONG pick=DmcBandwidthId(hz,4,id,bytes,25,50,20);
            assert(pick<=previous);
            assert(DmcBandwidthId(hz,4,pick,bytes,25,50,20)==pick);
            previous=pick;
        }
    }
    assert(DmcBandwidthId(hz,4,3,40000000,25,50,20)==3);
    assert(DmcBandwidthId(hz,4,3,40000001,25,50,20)==2);
    assert(DmcBandwidthId(hz,4,2,40000001,25,50,20)==2);
    assert(DmcBandwidthId(hz,4,2,40000000,25,50,20)==3);
    assert(DmcBandwidthId(hz,4,1,72000000,25,50,20)==1);
    assert(DmcBandwidthId(hz,4,1,71999999,25,50,20)==2);
    ULONG quiet=0;
    for (ULONG i=0; i<12; ++i)
        assert(DmcPollMs(&quiet,25,1,1,hz[3],23999999,30)==(i<3 ? 25 : 100));
    assert(DmcPollMs(&quiet,25,1,1,hz[3],24000000,30)==25 && !quiet);
    for (ULONG i=0; i<4; ++i)
        assert(DmcPollMs(&quiet,40,1,1,hz[3],0,30)==(i<3 ? 40 : 80));
    assert(DmcPollMs(&quiet,40,1,0,hz[3],0,30)==40 && !quiet);
    for (ULONG i=0; i<20; ++i) {
        assert(DmcPollMs(&quiet,25,0,1,hz[3],0,30)==25 && !quiet);
        assert(DmcPollMs(&quiet,1000,1,1,hz[3],0,30)==1000 && !quiet);
    }
    /* Defensive boundary checks: empty table, out-of-range active, diff > up, overflow saturation. */
    assert(DmcBandwidthId(NULL,0,0,0,25,50,20)==0);
    assert(DmcBandwidthId(hz,0,3,1000,25,50,20)==0);
    assert(DmcBandwidthId(hz,4,99,0,25,50,20)==3);
    assert(DmcBandwidthId(hz,4,99,UINT64_MAX,25,50,20)==0);
    assert(DmcBandwidthId(hz,4,3,UINT64_MAX/100+1,25,50,20)==0);
    assert(DmcBandwidthId(hz,4,2,0,25,10,50)==2);
    assert(DmcBandwidthId(hz,1,0,0,25,50,20)==0);
    assert(DmcBandwidthId(hz,1,0,UINT64_MAX,25,50,20)==0);

    /* DmcPollMs saturation and interval edge cases (ms=0, 25, 26, 50, 51, UINT64_MAX). */
    quiet=3;
    assert(DmcPollMs(&quiet,25,1,1,hz[3],UINT64_MAX,30)==25 && !quiet);
    quiet=3;
    assert(DmcPollMs(&quiet,0,1,1,hz[3],0,30)==0 && !quiet);
    quiet=3;
    assert(DmcPollMs(&quiet,25,1,1,hz[3],0,30)==100 && quiet==4);
    quiet=3;
    assert(DmcPollMs(&quiet,26,1,1,hz[3],0,30)==52 && quiet==4);
    quiet=3;
    assert(DmcPollMs(&quiet,50,1,1,hz[3],0,30)==100 && quiet==4);
    quiet=3;
    assert(DmcPollMs(&quiet,51,1,1,hz[3],0,30)==51 && !quiet);
    quiet=3;
    assert(DmcPollMs(&quiet,25,1,1,0,0,30)==25 && !quiet);
    puts("PASS DMC thresholds, monotonicity, hysteresis, saturation and idle poll deadlines");
    return 0;
}
