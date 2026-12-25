/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The first key message of an access point to its client: the bytes of the
 * descriptor, and whether the firmware's port filter lets the frame pass.
 */
#include "../core/aic_ap.h"
#include "../core/aic_data.h"
#include <stdio.h>
#include <string.h>
#ifdef AIC_VENDOR_HEADERS
#include "ipc_shared.h"
#endif

static unsigned checks, failures;
#define CHECK(x) do { \
        checks++; \
        if (!(x)) { \
            failures++; \
            printf("%s:%d: %s\n", __FILE__, __LINE__, #x); \
        } \
    } while (0)

enum { EAPOL = 99, VIF = 2, STATION = 1, HOST_ID = (int)0x80000005 };
static const uint8_t client[6] = {2, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t own[6] = {2, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};

static size_t build(uint8_t *f, int qos, int tid, unsigned ethertype)
{
    size_t n = 24;

    memset(f, 0, 200);
    f[0] = qos ? 0x88 : 0x08;
    f[1] = 2; /* from the access point */
    memcpy(f + 4, client, 6);
    memcpy(f + 10, own, 6);
    memcpy(f + 16, own, 6);
    if (qos) {
        f[24] = (uint8_t)tid;
        n = 26;
    }
    memcpy(f + n, "\xaa\xaa\x03\0\0", 6);
    f[n + 6] = (uint8_t)(ethertype >> 8);
    f[n + 7] = (uint8_t)ethertype;
    for (size_t i = 0; i < EAPOL; i++)
        f[n + 8 + i] = (uint8_t)(i + 1);
    return n + 8 + EAPOL;
}

static unsigned swap(unsigned v)
{
    return ((v >> 8) | (v << 8)) & 0xffff;
}

static unsigned get16(const uint8_t *p)
{
    return p[0] | (unsigned)p[1] << 8;
}

/*
 * The filter of fmacfw_8800d80_u02.bin. Adding a client (0x15de9a) stores the
 * swapped type of the start request (offset 48) and, when the host controls
 * the port (flag 0), closes it. A frame (0x16823c) passes when its swapped
 * type is the stored one or the port is open.
 */
static int passes(const uint8_t *start, const uint8_t *type, int opened)
{
    int open = opened || !(start[44] & 1);

    return swap(get16(type)) == swap(get16(start + 48)) || open;
}

static void descriptor(int qos_header, int qos, int priority, int ac)
{
    const aic_tx_layout *l = aic_tx_layout_get(AIC_TX_USB);
    uint8_t frame[200], out[256], want[32] = {
        132, 0, 1, 0,          /* length, padded to four bytes; data */
        EAPOL, 0, 0, 0,        /* without the Ethernet header; flags_ext */
        5, 0, 0, 0x80,         /* confirm, slot 5 */
    };
    size_t length = build(frame, qos_header, priority, 0x888e);
    aic_tx_route route;
    aic_tx_msdu msdu;
    aic_tx_plan plan;

    memcpy(want + 12, client, 6);
    memcpy(want + 18, own, 6);
    want[24] = 0x88;
    want[25] = 0x8e;
    want[26] = (uint8_t)ac;
    want[27] = qos ? (uint8_t)priority : AIC_TID_NONE;
    want[28] = VIF;
    want[29] = STATION;

    memset(&route, 0, sizeof(route)); /* the port is still closed */
    route.access_point = 1;
    route.vif = VIF;
    route.station = STATION;
    route.station_limit = AIC_REMOTE_STA;
    route.qos = (uint8_t)qos;
    CHECK(aic_tx_parse(frame, length, length, 1, &msdu) == AIC_TX_OK);
    CHECK(msdu.ethertype == AIC_ETHERTYPE_EAPOL && !msdu.group);
    if (msdu.tid == AIC_TID_NONE)
        msdu.tid = (uint8_t)priority; /* as wifi/data.cpp */
    CHECK(aic_tx_wants_confirm(l, &msdu));
    CHECK(aic_tx_prepare(l, &msdu, &route, 0, out, sizeof(out), &plan) ==
          AIC_TX_NO_CONFIRM);
    memset(out, 0xcc, sizeof(out));
    CHECK(aic_tx_prepare(l, &msdu, &route, (uint32_t)HOST_ID, out,
                         sizeof(out), &plan) == AIC_TX_OK);
    CHECK(aic_tx_finish(l, frame, length, &plan, out, sizeof(out)) ==
          AIC_TX_OK);
    CHECK(plan.total == 132 && plan.payload_length == EAPOL);
    CHECK(!memcmp(out, want, sizeof(want)));
    CHECK(!memcmp(out + 32, frame + length - EAPOL, EAPOL) && !out[131]);
#ifdef AIC_VENDOR_HEADERS
    /* As rwnx_start_xmit() and rwnx_tx_push() fill it. */
    struct txdesc_api d;
    memset(&d, 0, sizeof(d));
    d.host.packet_len = EAPOL;
    d.host.status_desc_addr = 1u << 31 | 5;
    memcpy(&d.host.eth_dest_addr, client, 6);
    memcpy(&d.host.eth_src_addr, own, 6);
    memcpy(&d.host.ethertype, "\x88\x8e", 2); /* h_proto */
    d.host.ac = (uint8_t)ac;
    d.host.tid = qos ? (uint8_t)priority : 0xff;
    d.host.vif_idx = VIF;
    d.host.staid = STATION;
    CHECK(sizeof(d) == 28 && !memcmp(out + 4, &d, sizeof(d)));
#endif
}

static void filter(void)
{
    uint8_t start[AIC_APM_START_SIZE], frame[200], out[256];
    const aic_tx_layout *l = aic_tx_layout_get(AIC_TX_USB);
    aic_ap_start_request r;
    aic_tx_route route;
    aic_tx_msdu msdu;
    aic_tx_plan plan;
    size_t length;

    memset(&r, 0, sizeof(r));
    r.vif = VIF;
    r.beacon_length = 100;
    r.tim_offset = 50;
    r.flags = AIC_CONNECT_PORT_HOST | AIC_CONNECT_WPA;
    CHECK(aic_put_ap_start(start, sizeof(start), &r) == sizeof(start));
    CHECK(start[48] == 0x88 && start[49] == 0x8e);

    memset(&route, 0, sizeof(route));
    route.access_point = 1;
    route.vif = VIF;
    route.station = STATION;
    route.station_limit = AIC_REMOTE_STA;
    length = build(frame, 0, 0, 0x888e);
    CHECK(aic_tx_parse(frame, length, length, 1, &msdu) == AIC_TX_OK);
    CHECK(aic_tx_prepare(l, &msdu, &route, (uint32_t)HOST_ID, out,
                         sizeof(out), &plan) == AIC_TX_OK);
    CHECK(passes(start, out + 4 + l->ethertype, 0));
    /* Other data waits for the port, here and in the firmware. */
    length = build(frame, 0, 0, 0x0800);
    CHECK(aic_tx_parse(frame, length, length, 1, &msdu) == AIC_TX_OK);
    CHECK(aic_tx_prepare(l, &msdu, &route, 0, out, sizeof(out), &plan) ==
          AIC_TX_PORT_CLOSED);
    route.port_open = 1;
    CHECK(aic_tx_prepare(l, &msdu, &route, 0, out, sizeof(out), &plan) ==
          AIC_TX_OK);
    CHECK(!passes(start, out + 4 + l->ethertype, 0));
    CHECK(passes(start, out + 4 + l->ethertype, 1));
    /* The number in host order, as it was sent before, stops the key message. */
    start[48] = 0x8e;
    start[49] = 0x88;
    CHECK(!passes(start, (const uint8_t *)"\x88\x8e", 0));
}

int main(void)
{
    for (int header = 0; header < 2; header++) {
        descriptor(header, 1, 0, AIC_AC_BE);
        descriptor(header, 1, 7, AIC_AC_VO);
        descriptor(header, 0, 0, AIC_AC_BE);
    }
    filter();
#ifdef AIC_VENDOR_HEADERS
    printf("aic8800 group key message (vendor descriptor): ");
#else
    printf("aic8800 group key message: ");
#endif
    printf("%u checks, %u failures\n", checks, failures);
    return failures != 0;
}
