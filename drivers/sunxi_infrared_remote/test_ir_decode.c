/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ir_decode.h"

int main(void)
{
    SUNXI_IR_RX_PROFILE prof = { 1000000u, 1u, 64u, 256u, 20u, 100000u };

    /* Round-trip NEC encode -> decode */
    IR_SEGMENT segs[67];
    uint32_t n = SunxiIrEncodeNec(0x12u, 0x45u, segs, 67u);
    assert(n == 67u);

    SUNXI_IR_RX_RUN runs[67];
    for (uint32_t i = 0u; i < n; ++i) {
        runs[i].Level = segs[i].mark ? 1u : 0u;
        runs[i].Ticks = segs[i].duration_us;
    }
    SUNXI_IR_KEY_EVENT ev;
    memset(&ev, 0, sizeof(ev));
    assert(SunxiIrDecodeRuns(&prof, runs, n, &ev));
    assert(ev.Protocol == SunxiIrProtoNec);
    assert(ev.Address == 0x12u && ev.Command == 0x45u && ev.Repeat == 0u);
    assert(ev.Scancode == 0x1245u);

    /* NEC repeat frame */
    SUNXI_IR_RX_RUN rep[3] = { { 1u, 9000u }, { 0u, 2250u }, { 1u, 562u } };
    assert(SunxiIrDecodeRuns(&prof, rep, 3u, &ev));
    assert(ev.Protocol == SunxiIrProtoNec && ev.Repeat == 1u);

    printf("test_ir_decode PASS\n");
    return 0;
}
