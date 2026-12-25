/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
typedef UCHAR  uint8_t;
typedef USHORT uint16_t;
typedef SIZE_T size_t;
#else
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#endif

#define GT911_MAX_CONTACTS       5u
#define GT911_REPORT_ID_TOUCH    1u
#define GT911_REPORT_ID_MAXCNT   2u
#define GT911_REPORT_ID_THQA     3u

#define GT911_REG_CONFIG_START   0x8047u
#define GT911_REG_X_MAX_LO       0x8048u
#define GT911_REG_Y_MAX_LO       0x804Au
#define GT911_REG_PRODUCT_ID     0x8140u
#define GT911_REG_STATUS         0x814Eu
#define GT911_REG_POINTS         0x814Fu

#pragma pack(push, 1)
typedef struct _GT911_HID_CONTACT {
    uint8_t  Flags;     /* bit 0 = Tip Switch */
    uint8_t  ContactId;
    uint16_t X;
    uint16_t Y;
} GT911_HID_CONTACT;

typedef struct _GT911_HID_TOUCH_REPORT {
    uint8_t           ReportId;
    GT911_HID_CONTACT Contacts[GT911_MAX_CONTACTS];
    uint16_t          ScanTime;
    uint8_t           ContactCount;
} GT911_HID_TOUCH_REPORT;
#pragma pack(pop)

typedef struct _GT911_POINT {
    uint8_t  TrackId;
    uint16_t X;
    uint16_t Y;
} GT911_POINT;

typedef struct _GT911_STATE {
    uint16_t    MaxX;
    uint16_t    MaxY;
    uint8_t     PrevCount;
    GT911_POINT Prev[GT911_MAX_CONTACTS];
} GT911_STATE;

/*
 * Standard Windows Multi-Touch Digitizer HID Report Descriptor (5 contacts,
 * Scan Time, Contact Count, Contact Count Maximum feature, THQA feature).
 * Logical max X/Y defaults to 799/1279 and can be patched in-place per device.
 */
#define GT911_FINGER_DESC(xLo, xHi, yLo, yHi) \
    0x09, 0x22,                         /* Usage (Finger) */ \
    0xA1, 0x02,                         /* Collection (Logical) */ \
    0x09, 0x42,                         /*   Usage (Tip Switch) */ \
    0x15, 0x00,                         /*   Logical Minimum (0) */ \
    0x25, 0x01,                         /*   Logical Maximum (1) */ \
    0x75, 0x01,                         /*   Report Size (1) */ \
    0x95, 0x01,                         /*   Report Count (1) */ \
    0x81, 0x02,                         /*   Input (Data,Var,Abs) */ \
    0x95, 0x07,                         /*   Report Count (7) */ \
    0x81, 0x03,                         /*   Input (Const,Var,Abs) */ \
    0x75, 0x08,                         /*   Report Size (8) */ \
    0x95, 0x01,                         /*   Report Count (1) */ \
    0x09, 0x51,                         /*   Usage (Contact Identifier) */ \
    0x15, 0x00,                         /*   Logical Minimum (0) */ \
    0x26, 0xFF, 0x00,                   /*   Logical Maximum (255) */ \
    0x81, 0x02,                         /*   Input (Data,Var,Abs) */ \
    0x05, 0x01,                         /*   Usage Page (Generic Desktop) */ \
    0x75, 0x10,                         /*   Report Size (16) */ \
    0x95, 0x01,                         /*   Report Count (1) */ \
    0x15, 0x00,                         /*   Logical Minimum (0) */ \
    0x26, (xLo), (xHi),                 /*   Logical Maximum (MaxX - 1) */ \
    0x09, 0x30,                         /*   Usage (X) */ \
    0x81, 0x02,                         /*   Input (Data,Var,Abs) */ \
    0x15, 0x00,                         /*   Logical Minimum (0) */ \
    0x26, (yLo), (yHi),                 /*   Logical Maximum (MaxY - 1) */ \
    0x09, 0x31,                         /*   Usage (Y) */ \
    0x81, 0x02,                         /*   Input (Data,Var,Abs) */ \
    0x05, 0x0D,                         /*   Usage Page (Digitizer) */ \
    0xC0                                /* End Collection */

static const uint8_t Gt911ReportDescriptorTemplate[] = {
    0x05, 0x0D,                         /* Usage Page (Digitizer) */
    0x09, 0x04,                         /* Usage (Touch Screen) */
    0xA1, 0x01,                         /* Collection (Application) */
    0x85, GT911_REPORT_ID_TOUCH,        /*   Report ID (1) */
    GT911_FINGER_DESC(0x1F, 0x03, 0xFF, 0x04),
    GT911_FINGER_DESC(0x1F, 0x03, 0xFF, 0x04),
    GT911_FINGER_DESC(0x1F, 0x03, 0xFF, 0x04),
    GT911_FINGER_DESC(0x1F, 0x03, 0xFF, 0x04),
    GT911_FINGER_DESC(0x1F, 0x03, 0xFF, 0x04),
    0x05, 0x0D,                         /*   Usage Page (Digitizer) */
    0x09, 0x56,                         /*   Usage (Scan Time) */
    0x15, 0x00,                         /*   Logical Minimum (0) */
    0x27, 0xFF, 0xFF, 0x00, 0x00,       /*   Logical Maximum (65535) */
    0x75, 0x10,                         /*   Report Size (16) */
    0x95, 0x01,                         /*   Report Count (1) */
    0x81, 0x02,                         /*   Input (Data,Var,Abs) */
    0x09, 0x54,                         /*   Usage (Contact Count) */
    0x15, 0x00,                         /*   Logical Minimum (0) */
    0x25, GT911_MAX_CONTACTS,           /*   Logical Maximum (5) */
    0x75, 0x08,                         /*   Report Size (8) */
    0x95, 0x01,                         /*   Report Count (1) */
    0x81, 0x02,                         /*   Input (Data,Var,Abs) */
    /* Feature Report ID 2: Contact Count Maximum */
    0x85, GT911_REPORT_ID_MAXCNT,       /*   Report ID (2) */
    0x09, 0x55,                         /*   Usage (Contact Count Maximum) */
    0x15, 0x00,                         /*   Logical Minimum (0) */
    0x25, GT911_MAX_CONTACTS,           /*   Logical Maximum (5) */
    0x75, 0x08,                         /*   Report Size (8) */
    0x95, 0x01,                         /*   Report Count (1) */
    0xB1, 0x02,                         /*   Feature (Data,Var,Abs) */
    /* Feature Report ID 3: Windows Touch THQA Certification Blob (256 bytes) */
    0x06, 0x00, 0xFF,                   /*   Usage Page (Vendor 0xFF00) */
    0x85, GT911_REPORT_ID_THQA,         /*   Report ID (3) */
    0x09, 0xC5,                         /*   Usage (0xC5) */
    0x15, 0x00,                         /*   Logical Minimum (0) */
    0x26, 0xFF, 0x00,                   /*   Logical Maximum (255) */
    0x75, 0x08,                         /*   Report Size (8) */
    0x96, 0x00, 0x01,                   /*   Report Count (256) */
    0xB1, 0x02,                         /*   Feature (Data,Var,Abs) */
    0xC0                                /* End Collection */
};

static inline void Gt911PatchDescriptorBounds(uint8_t *desc, size_t len, uint16_t maxX, uint16_t maxY)
{
    uint16_t xLim = (maxX > 1u) ? (uint16_t)(maxX - 1u) : 799u;
    uint16_t yLim = (maxY > 1u) ? (uint16_t)(maxY - 1u) : 1279u;
    if (xLim > 0x7FFFu) xLim = 0x7FFFu;
    if (yLim > 0x7FFFu) yLim = 0x7FFFu;
    for (size_t i = 0; i + 6u < len; ++i) {
        if (desc[i] == 0x26u && desc[i + 3u] == 0x09u && desc[i + 4u] == 0x30u) {
            desc[i + 1u] = (uint8_t)(xLim & 0xFFu);
            desc[i + 2u] = (uint8_t)(xLim >> 8);
        } else if (desc[i] == 0x26u && desc[i + 3u] == 0x09u && desc[i + 4u] == 0x31u) {
            desc[i + 1u] = (uint8_t)(yLim & 0xFFu);
            desc[i + 2u] = (uint8_t)(yLim >> 8);
        }
    }
}

/*
 * Parse raw GT911 point records (count * 8 bytes from 0x814F) into a Windows
 * Multi-Touch HID report, emitting explicit Tip=0 lift-off entries for any
 * previously-active track IDs that disappeared since the last frame.
 * Returns 1 if a report should be submitted, 0 if idle with no state change.
 */
static inline int Gt911BuildReport(
    GT911_STATE *state,
    const uint8_t *rawPoints,
    uint8_t rawCount,
    uint16_t scanTime100us,
    GT911_HID_TOUCH_REPORT *out)
{
    GT911_POINT cur[GT911_MAX_CONTACTS];
    uint8_t nCur = (rawCount > GT911_MAX_CONTACTS) ? GT911_MAX_CONTACTS : rawCount;
    uint16_t xLim = (state->MaxX > 1u) ? (uint16_t)(state->MaxX - 1u) : 799u;
    uint16_t yLim = (state->MaxY > 1u) ? (uint16_t)(state->MaxY - 1u) : 1279u;

    memset(out, 0, sizeof(*out));
    out->ReportId = GT911_REPORT_ID_TOUCH;
    out->ScanTime = scanTime100us;

    for (uint8_t i = 0; i < nCur; ++i) {
        const uint8_t *p = rawPoints + (size_t)i * 8u;
        uint16_t x = (uint16_t)p[1] | ((uint16_t)p[2] << 8);
        uint16_t y = (uint16_t)p[3] | ((uint16_t)p[4] << 8);
        if (x > xLim) x = xLim;
        if (y > yLim) y = yLim;
        cur[i].TrackId = p[0];
        cur[i].X = x;
        cur[i].Y = y;
    }

    if (nCur == 0u && state->PrevCount == 0u) {
        return 0;
    }

    uint8_t slot = 0u;
    for (uint8_t i = 0; i < nCur && slot < GT911_MAX_CONTACTS; ++i) {
        out->Contacts[slot].Flags = 0x01u; /* Tip Switch = 1 */
        out->Contacts[slot].ContactId = cur[i].TrackId;
        out->Contacts[slot].X = cur[i].X;
        out->Contacts[slot].Y = cur[i].Y;
        slot++;
    }

    for (uint8_t j = 0; j < state->PrevCount && slot < GT911_MAX_CONTACTS; ++j) {
        int stillDown = 0;
        for (uint8_t i = 0; i < nCur; ++i) {
            if (cur[i].TrackId == state->Prev[j].TrackId) {
                stillDown = 1;
                break;
            }
        }
        if (!stillDown) {
            out->Contacts[slot].Flags = 0x00u; /* Tip Switch = 0 (lift-off) */
            out->Contacts[slot].ContactId = state->Prev[j].TrackId;
            out->Contacts[slot].X = state->Prev[j].X;
            out->Contacts[slot].Y = state->Prev[j].Y;
            slot++;
        }
    }

    out->ContactCount = slot;
    state->PrevCount = nCur;
    for (uint8_t i = 0; i < nCur; ++i) {
        state->Prev[i] = cur[i];
    }
    return 1;
}
