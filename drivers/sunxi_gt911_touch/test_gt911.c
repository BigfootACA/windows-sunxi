/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include "gt911_hid.h"

int main(void)
{
    assert(sizeof(GT911_HID_CONTACT) == 6u);
    assert(sizeof(GT911_HID_TOUCH_REPORT) == 34u);

    uint8_t desc[sizeof(Gt911ReportDescriptorTemplate)];
    memcpy(desc, Gt911ReportDescriptorTemplate, sizeof(desc));
    Gt911PatchDescriptorBounds(desc, sizeof(desc), 800u, 1280u);

    GT911_STATE st = { 800u, 1280u, 0u, { { 0 } } };
    GT911_HID_TOUCH_REPORT rep;
    uint8_t raw[40];
    memset(raw, 0, sizeof(raw));

    /* Idle -> idle produces no report */
    assert(Gt911BuildReport(&st, raw, 0u, 100u, &rep) == 0);

    /* 2 fingers down (with out-of-range clamp test) */
    raw[0] = 0u; raw[1] = 0x90u; raw[2] = 0x01u; raw[3] = 0x58u; raw[4] = 0x02u; /* (400, 600) */
    raw[8] = 3u; raw[9] = 0xE8u; raw[10] = 0x03u; raw[11] = 0xD0u; raw[12] = 0x07u; /* (1000->799, 2000->1279) */
    assert(Gt911BuildReport(&st, raw, 2u, 200u, &rep) == 1);
    assert(rep.ReportId == GT911_REPORT_ID_TOUCH);
    assert(rep.ContactCount == 2u);
    assert(rep.Contacts[0].Flags == 1u && rep.Contacts[0].ContactId == 0u && rep.Contacts[0].X == 400u && rep.Contacts[0].Y == 600u);
    assert(rep.Contacts[1].Flags == 1u && rep.Contacts[1].ContactId == 3u && rep.Contacts[1].X == 799u && rep.Contacts[1].Y == 1279u);

    /* Finger 3 lifts while finger 0 moves -> 1 down + 1 explicit Tip=0 lift */
    raw[0] = 0u; raw[1] = 0x96u; raw[2] = 0x01u; raw[3] = 0x5Au; raw[4] = 0x02u; /* (406, 602) */
    assert(Gt911BuildReport(&st, raw, 1u, 300u, &rep) == 1);
    assert(rep.ContactCount == 2u);
    assert(rep.Contacts[0].Flags == 1u && rep.Contacts[0].ContactId == 0u && rep.Contacts[0].X == 406u);
    assert(rep.Contacts[1].Flags == 0u && rep.Contacts[1].ContactId == 3u && rep.Contacts[1].X == 799u);

    /* Finger 0 lifts -> 1 explicit Tip=0 lift */
    assert(Gt911BuildReport(&st, raw, 0u, 400u, &rep) == 1);
    assert(rep.ContactCount == 1u);
    assert(rep.Contacts[0].Flags == 0u && rep.Contacts[0].ContactId == 0u && rep.Contacts[0].X == 406u);

    /* Next idle -> no report */
    assert(Gt911BuildReport(&st, raw, 0u, 500u, &rep) == 0);

    printf("test_gt911: ALL PASS (desc=%zu bytes, report=%zu bytes)\n", sizeof(desc), sizeof(rep));
    return 0;
}
