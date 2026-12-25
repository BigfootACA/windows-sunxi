/* SPDX-License-Identifier: GPL-2.0-only */
/* Host test of core/aic_data.c. With -DAIC_VENDOR_HEADERS the layouts are also
 * compared with the vendor's ipc_shared.h. */
#undef NDEBUG
#include "../core/aic_data.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t ap[6] = {0x02, 0xaa, 0, 0, 0, 1};
static const uint8_t me[6] = {0x02, 0xbb, 0, 0, 0, 2};
static const uint8_t peer[6] = {0x02, 0xcc, 0, 0, 0, 3};

/* A To DS data frame; tid < 0: without QoS. */
static size_t frame(uint8_t *p, int tid, unsigned type, size_t payload)
{
    size_t n = 24;

    memset(p, 0, 40);
    p[0] = tid < 0 ? 0x08 : 0x88;
    p[1] = 1;
    memcpy(p + 4, ap, 6);
    memcpy(p + 10, me, 6);
    memcpy(p + 16, peer, 6);
    if (tid >= 0) {
        p[24] = (uint8_t)tid;
        n = 26;
    }
    memcpy(p + n, "\xaa\xaa\x03\0\0\0", 6);
    p[n + 6] = (uint8_t)(type >> 8);
    p[n + 7] = (uint8_t)type;
    n += 8;
    for (size_t i = 0; i < payload; i++)
        p[n + i] = (uint8_t)(i + 1);
    return n + payload;
}

static aic_tx_result parse(const uint8_t *p, size_t n, aic_tx_msdu *msdu)
{
    /* Exact size, so that the sanitizer sees every overread. */
    size_t head = n < 40 ? n : 40;
    uint8_t *copy = malloc(head ? head : 1);
    aic_tx_result result;

    memcpy(copy, p, head);
    result = aic_tx_parse(copy, head, n, 0, msdu);
    free(copy);
    return result;
}

static void test_parse(void)
{
    uint8_t p[2400];
    aic_tx_msdu m;
    size_t n = frame(p, -1, 0x0800, 100);

    assert(parse(p, n, &m) == AIC_TX_OK);
    assert(!memcmp(m.destination, peer, 6) && !memcmp(m.source, me, 6));
    assert(m.ethertype == 0x0800 && m.tid == AIC_TID_NONE && !m.group);
    assert(m.payload_offset == 32 && m.payload_length == 100);
    n = frame(p, 6, 0x86dd, 0);
    assert(parse(p, n, &m) == AIC_TX_OK);
    assert(m.tid == 6 && m.payload_offset == 34 && m.payload_length == 0);
    /* HT control */
    n = frame(p, 5, 0x0800, 20);
    memmove(p + 30, p + 26, n - 26);
    p[1] |= 0x80;
    assert(parse(p, n + 4, &m) == AIC_TX_OK);
    assert(m.payload_offset == 38 && m.payload_length == 20 && m.tid == 5);
    /* Access point */
    n = frame(p, 0, 0x0800, 20);
    p[1] = 2;
    assert(aic_tx_parse(p, n, n, 1, &m) == AIC_TX_OK);
    assert(!memcmp(m.destination, ap, 6) && !memcmp(m.source, peer, 6));
    /* 802.1H: AppleTalk ARP keeps its header with RFC 1042 only. */
    n = frame(p, -1, 0x80f3, 20);
    assert(parse(p, n, &m) == AIC_TX_OK);
    assert(m.ethertype == 28 && m.payload_offset == 24);
    p[29] = 0xf8;
    assert(parse(p, n, &m) == AIC_TX_OK);
    assert(m.ethertype == 0x80f3 && m.payload_offset == 32);
    /* Plain LLC: spanning tree */
    n = frame(p, -1, 0, 30);
    memcpy(p + 24, "\x42\x42\x03", 3);
    assert(parse(p, n, &m) == AIC_TX_OK);
    assert(m.ethertype == 38 && m.payload_length == 38);

#define REJECT(change, result)                                                \
    do {                                                                      \
        n = frame(p, 0, 0x0800, 64);                                          \
        change;                                                               \
        assert(parse(p, n, &m) == (result));                                  \
    } while (0)
    REJECT(p[0] |= 1, AIC_TX_BAD_TYPE);
    REJECT(p[0] = 0x80, AIC_TX_BAD_TYPE);
    REJECT(p[0] = 0xc8, AIC_TX_BAD_TYPE);
    REJECT(p[1] = 0, AIC_TX_BAD_DIRECTION);
    REJECT(p[1] = 2, AIC_TX_BAD_DIRECTION);
    REJECT(p[1] = 3, AIC_TX_BAD_DIRECTION);
    REJECT(p[1] |= 0x40, AIC_TX_PROTECTED);
    REJECT(p[1] |= 0x04, AIC_TX_FRAGMENT);
    REJECT(p[22] = 1, AIC_TX_FRAGMENT);
    REJECT(p[24] = 0x80, AIC_TX_AMSDU);
    REJECT(p[24] = 8, AIC_TX_BAD_TID);
    REJECT(p[10] |= 1, AIC_TX_BAD_ADDRESS);
    REJECT(n = 33, AIC_TX_BAD_LENGTH);
    REJECT(n = 25, AIC_TX_BAD_LENGTH);
    REJECT(n = 23, AIC_TX_BAD_LENGTH);
    REJECT(n = 0, AIC_TX_BAD_LENGTH);
#undef REJECT
    n = frame(p, -1, 0x0800, 64);
    p[1] |= 0x80;
    assert(parse(p, n, &m) == AIC_TX_BAD_TYPE);
    n = frame(p, 0, 0x0800, AIC_TX_PAYLOAD_MAX);
    assert(parse(p, n, &m) == AIC_TX_OK);
    n = frame(p, 0, 0x0800, AIC_TX_PAYLOAD_MAX + 1);
    assert(parse(p, n, &m) == AIC_TX_BAD_LENGTH);
}

static const aic_tx_route station = {
    .station = 5, .vif = 1, .station_limit = AIC_REMOTE_STA, .qos = 1,
    .port_open = 1};

static aic_tx_result build(aic_tx_bus bus, const uint8_t *p, size_t n,
                           const aic_tx_route *route, uint32_t id, uint8_t *out,
                           aic_tx_plan *plan)
{
    const aic_tx_layout *layout = aic_tx_layout_get(bus);
    aic_tx_result result;
    aic_tx_msdu m;

    memset(out, 0xee, AIC_TX_FRAME_MAX);
    result = aic_tx_parse(p, n, n, route->access_point, &m);
    if (result == AIC_TX_OK)
        result = aic_tx_prepare(layout, &m, route, id, out, AIC_TX_FRAME_MAX,
                                plan);
    if (result == AIC_TX_OK && layout->bus_header)
        result = aic_tx_finish(layout, p, n, plan, out, AIC_TX_FRAME_MAX);
    return result;
}

/* The vendor's bit by bit version, to compare with. */
static uint8_t vendor_crc(const uint8_t *p, size_t n)
{
    uint8_t crc = 0;

    while (n--) {
        for (unsigned i = 0x80; i; i /= 2) {
            crc = (uint8_t)((crc & 0x80) ? (crc * 2) ^ 7 : crc * 2);
            if (*p & i)
                crc ^= 7;
        }
        p++;
    }
    return crc;
}

static void test_usb(void)
{
    static const uint8_t expected[] = {
        36, 0, 1, 0, /* length with header, data */
        4, 0, 0, 0, 0, 0, 0, 0,
        0x02, 0xcc, 0, 0, 0, 3, 0x02, 0xbb, 0, 0, 0, 2,
        0x08, 0x00, AIC_AC_VI, 5, 1, 5, 0, 0,
        1, 2, 3, 4};
    uint8_t p[2400], out[AIC_TX_FRAME_MAX];
    aic_tx_route route = station;
    aic_tx_plan plan;
    size_t n = frame(p, 5, 0x0800, 4);

    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(plan.total == sizeof(expected) && plan.ac == AIC_AC_VI);
    assert(!memcmp(out, expected, sizeof(expected)));
    /* Only frames with a confirmation are padded, and count the padding. */
    n = frame(p, 0, 0x0800, 5);
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(plan.total == 37 && out[0] == 37 && !plan.padding);
    n = frame(p, 0, AIC_ETHERTYPE_EAPOL, 5);
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) ==
           AIC_TX_NO_CONFIRM);
    assert(build(AIC_TX_USB, p, n, &route, 0x80000007, out, &plan) ==
           AIC_TX_OK);
    assert(plan.total == 40 && out[0] == 40 && out[4] == 5);
    assert(out[8] == 7 && out[11] == 0x80 && !out[37] && !out[39]);
    assert(out[24] == 0x88 && out[25] == 0x8e);
    /* The largest frame still fits the 12-bit length. */
    n = frame(p, 0, 0x0800, AIC_TX_PAYLOAD_MAX);
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(plan.total == AIC_TX_FRAME_MAX && out[0] == 0 && out[1] == 6);
    assert(aic_tx_needs_zlp(1024, 512) && !aic_tx_needs_zlp(1023, 512));
    assert(aic_tx_needs_zlp(1024, 1024) && !aic_tx_needs_zlp(0, 512));
    assert(!aic_tx_needs_zlp(5, 0));
}

static void test_sdio_pcie(void)
{
    uint8_t p[2400], out[AIC_TX_FRAME_MAX + 4];
    aic_tx_route route = station;
    aic_tx_plan plan;
    size_t n = frame(p, 0, 0x0800, 5);
    const aic_tx_layout *layout;

    assert(build(AIC_TX_SDIO, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(plan.total == 40 && plan.padding == 3);
    assert(out[0] == 33 && out[1] == 0 && out[2] == 1);
    assert(out[3] == vendor_crc(out, 3) && out[3]);
    for (unsigned i = 1; i < 1500; i += 7) {
        n = frame(p, 0, 0x0800, i);
        assert(build(AIC_TX_SDIO, p, n, &route, 0, out, &plan) == AIC_TX_OK);
        assert(out[3] == vendor_crc(out, 3) && plan.total % 4 == 0);
    }
    n = frame(p, 0, 0x0800, 5);
    assert(build(AIC_TX_SDIO_OLD, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(plan.total == 40 && out[0] == 36 && out[3] == 0);
    assert(aic_sdio_tail(out, 40, sizeof(out)) == 44 && !out[40] && !out[43]);
    assert(aic_sdio_tail(out, 512, 512) == 512);
    assert(aic_sdio_tail(out, 510, 512) == 0);
    assert(aic_sdio_tail(out, 513, 512) == 0);

    assert(build(AIC_TX_PCIE, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    layout = aic_tx_layout_get(AIC_TX_PCIE);
    assert(plan.prefix_length == 44 && plan.total == 49 && !plan.padding);
    aic_tx_set_dma(layout, out, 0x12345678);
    assert(out[0] == 5 && out[28] == AIC_AC_BE && out[36] == 0x78);
    assert(out[40] == 0x56 && out[43] == 0xac && out[44] == 0xee);
    assert(aic_tx_finish(layout, p, n, &plan, out, sizeof(out)) ==
           AIC_TX_BAD_TYPE);
    assert(build(AIC_TX_PCIE_X2, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    layout = aic_tx_layout_get(AIC_TX_PCIE_X2);
    assert(plan.prefix_length == 52 && out[4] == 5 && out[34] == 1);
    aic_tx_set_dma(layout, out, 0x12345678);
    assert(out[0] == 0x78 && out[3] == 0x12 && out[48] == 0x56);
    assert(!aic_tx_layout_get(AIC_TX_LAYOUTS));
}

static void test_route(void)
{
    static const uint8_t queues[8] = {1, 0, 0, 1, 2, 2, 3, 3};
    uint8_t p[2400], out[AIC_TX_FRAME_MAX];
    aic_tx_route route = station;
    aic_tx_plan plan;
    aic_tx_msdu m;
    size_t n;

    for (int tid = 0; tid < 8; tid++) {
        n = frame(p, tid, 0x0800, 8);
        assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) == AIC_TX_OK);
        assert(plan.ac == queues[tid] && out[26] == queues[tid]);
        assert(out[27] == tid && aic_tx_queue((uint8_t)tid) == queues[tid]);
    }
    /* A frame without a TID to a WMM peer, and the other way round. */
    n = frame(p, -1, 0x0800, 8);
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(out[26] == AIC_AC_BE && out[27] == 0);
    route.qos = 0;
    n = frame(p, 7, 0x0800, 8);
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(out[26] == AIC_AC_BE && out[27] == AIC_TID_NONE);
    /* Admission control */
    route = station;
    route.admission = 1 << AIC_AC_VO;
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(out[26] == AIC_AC_VI && out[27] == 5);
    route.admission = 0x0f;
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(out[26] == AIC_AC_BK && out[27] == 1);
    /* Group frames: the access point's own "station" in AP mode only. */
    route = station;
    n = frame(p, 0, 0x0806, 28);
    memset(p + 16, 0xff, 6);
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(out[29] == 5);
    p[1] = 2;
    memset(p + 4, 0xff, 6);
    memcpy(p + 16, me, 6);
    route.access_point = 1;
    route.station = AIC_STA_NONE;
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(out[29] == 33 && out[26] == AIC_AC_BE && out[27] == AIC_TID_NONE);
    route.group_delay = 1;
    route.station_limit = AIC_REMOTE_STA_OLD;
    route.flags = AIC_TXD_MORE_DATA | AIC_TXD_MGMT;
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) == AIC_TX_OK);
    assert(out[29] == 9 && out[26] == AIC_AC_GROUP && out[30] == 4);
    memcpy(p + 4, peer, 6);
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) ==
           AIC_TX_NO_STATION);
    /* Closed port */
    route = station;
    route.port_open = 0;
    n = frame(p, 0, 0x0800, 8);
    assert(build(AIC_TX_USB, p, n, &route, 0, out, &plan) ==
           AIC_TX_PORT_CLOSED);
    n = frame(p, 0, AIC_ETHERTYPE_EAPOL, 8);
    assert(build(AIC_TX_USB, p, n, &route, 1u << 31, out, &plan) ==
           AIC_TX_OK);
    route.vif = AIC_VIF_MAX;
    assert(build(AIC_TX_USB, p, n, &route, 1u << 31, out, &plan) ==
           AIC_TX_NO_STATION);
    /* Space */
    route = station;
    assert(aic_tx_parse(p, n, n, 0, &m) == AIC_TX_OK);
    assert(aic_tx_prepare(aic_tx_layout_get(AIC_TX_USB), &m, &route, 1, out,
                          31, &plan) == AIC_TX_NO_SPACE);
    assert(aic_tx_prepare(aic_tx_layout_get(AIC_TX_USB), &m, &route, 1, out,
                          32, &plan) == AIC_TX_OK);
    assert(aic_tx_finish(aic_tx_layout_get(AIC_TX_USB), p, n, &plan, out,
                         plan.total - 1) == AIC_TX_NO_SPACE);
    assert(aic_tx_finish(aic_tx_layout_get(AIC_TX_USB), p, n - 1, &plan, out,
                         sizeof(out)) == AIC_TX_BAD_LENGTH);
}

static void test_mgmt(void)
{
    const aic_tx_layout *layout = aic_tx_layout_get(AIC_TX_USB);
    uint8_t p[64] = {0xd0}, out[AIC_TX_FRAME_MAX];
    aic_tx_route route = station;
    aic_tx_plan plan;

    p[63] = 0x77;
#define MGMT(length, id)                                                      \
    aic_tx_prepare_mgmt(layout, p, 24, length, &route, AIC_TXD_MGMT_ROBUST,   \
                        id, out, sizeof(out), &plan)
#define PREPARE(flags)                                                        \
    aic_tx_prepare_mgmt(layout, p, 24, 30, &route, flags, 0x80000002, out,    \
                        sizeof(out), &plan)
    assert(MGMT(63, 0) == AIC_TX_NO_CONFIRM);
    assert(MGMT(63, 0x80000001) == AIC_TX_OK);
    assert(plan.total == 96 && plan.padding == 1 && plan.payload_offset == 0);
    assert(aic_tx_finish(layout, p, 63, &plan, out, sizeof(out)) == AIC_TX_OK);
    assert(out[0] == 96 && out[4] == 63 && !out[24] && !out[25]);
    assert(out[26] == AIC_AC_VO && out[27] == AIC_TID_NONE && out[29] == 5);
    assert(out[30] == 0x88 && out[32] == 0xd0 && !out[95]);
    p[0] = 0xb0;
    route.station = AIC_STA_NONE;
    assert(MGMT(30, 0) == AIC_TX_OK && out[29] == 0xff && plan.total == 62);
    /* The entry of the group is only for three kinds of frames, only to a
     * group address, and only that of this interface. */
    for (int limit = AIC_REMOTE_STA_OLD; limit <= AIC_REMOTE_STA;
         limit += AIC_REMOTE_STA - AIC_REMOTE_STA_OLD) {
        for (int entry = 0; entry < 256; entry++) {
            for (int kind = 0; kind < 256; kind += 16) {
                const int waits = kind == 0xa0 || kind == 0xc0 || kind == 0xd0;

                route.station_limit = (uint8_t)limit;
                route.station = (uint8_t)entry;
                p[0] = (uint8_t)kind;
                for (int to = 0; to < 4; to++) {
                    const uint16_t flags = to & 1 ? AIC_TXD_MGMT_ROBUST : 0;
                    const int good = entry < limit || entry == AIC_STA_NONE ||
                                     (entry == limit + route.vif && waits &&
                                      (to & 2));

                    p[4] = to & 2 ? 0xff : 0;
                    assert(aic_tx_prepare_mgmt(layout, p, 24, 26, &route,
                                               flags, 1, out, sizeof(out),
                                               &plan) ==
                           (good ? AIC_TX_OK : AIC_TX_NO_STATION));
                    assert(!good || (out[29] == entry &&
                                     out[30] == (0x08 | flags)));
                }
            }
        }
    }
    p[4] = 0;
    route.station_limit = station.station_limit;
    p[0] = 0xb0;
    route.station = 40;
    assert(MGMT(30, 0) == AIC_TX_NO_STATION);
    route.station = 5;
    assert(MGMT(23, 0) == AIC_TX_BAD_LENGTH);
    assert(MGMT(AIC_TX_PAYLOAD_MAX + 1, 0) == AIC_TX_BAD_LENGTH);
    p[0] = 0x08;
    assert(MGMT(30, 0) == AIC_TX_BAD_TYPE);
    /* The vendor's driver asks this for PCIe only. */
    p[0] = 0xc0;
    for (int bus = 0; bus < AIC_TX_LAYOUTS; bus++) {
        layout = aic_tx_layout_get((aic_tx_bus)bus);
        assert(MGMT(30, 0) == AIC_TX_NO_CONFIRM);
        assert(MGMT(30, 0x80000002) == AIC_TX_OK);
        assert(out[layout->bus_header + layout->host_id] == 2 &&
               out[layout->bus_header + layout->host_id + 3] == 0x80);
    }
    layout = aic_tx_layout_get(AIC_TX_USB);
    p[1] = 0x40;
    assert(MGMT(30, 0) == AIC_TX_PROTECTED);
    /* The bit and the flag go together; the descriptor has no such flag. */
    p[1] = 0x40;
    assert(PREPARE(AIC_TX_SHIELDED) == AIC_TX_OK);
    assert(out[4 + layout->flags] == AIC_TXD_MGMT &&
           !out[4 + layout->flags + 1]);
    assert(PREPARE(AIC_TX_SHIELDED | AIC_TXD_MGMT_ROBUST) ==
           AIC_TX_PROTECTED);
    p[1] = 0;
    assert(PREPARE(AIC_TX_SHIELDED) == AIC_TX_PROTECTED);
    assert(PREPARE(AIC_TXD_MGMT_ROBUST) == AIC_TX_OK);
    p[1] = 4;
    assert(MGMT(30, 0) == AIC_TX_FRAGMENT);
    p[1] = 1;
    assert(MGMT(30, 0) == AIC_TX_BAD_DIRECTION);
#undef MGMT
#undef PREPARE
}

/* A frame that the chip encrypts: what it needs is there, in the right place,
 * and nothing else has changed. */
static void test_shield(void)
{
    uint8_t p[80], out[96];
    const uint64_t packet = 0x123456789abcu;

    for (int i = 0; i < 80; i++)
        p[i] = (uint8_t)(i + 1);
    p[0] = 0xc0;
    p[1] = 0x08;
    p[4] = 2;
    for (size_t length = 24; length <= 80; length++) {
        static const uint8_t ccmp[8] = {0xbc, 0x9a, 0, 0x20,
                                        0x78, 0x56, 0x34, 0x12};

        memset(out, 0xee, sizeof(out));
        assert(!aic_tx_shield(packet, p, length, out, length + 15));
        assert(out[0] == 0xee);
        assert(aic_tx_shield(packet, p, length, out, length + 16) ==
               length + AIC_TX_SHIELD_SIZE);
        assert(out[0] == 0xc0 && out[1] == 0x48 && !memcmp(out + 2, p + 2, 22));
        assert(!memcmp(out + 24, ccmp, 8));
        assert(!memcmp(out + 32, p + 24, length - 24));
        for (size_t i = length + 8; i < sizeof(out); i++)
            assert(out[i] == (i < length + 16 ? 0 : 0xee));
    }
    assert(aic_tx_shield(0xa1b2c3d4e5f6, p, 26, out, 96) == 42);
    assert(!memcmp(out + 24, "\xf6\xe5\0\x20\xd4\xc3\xb2\xa1", 8));
    assert(!aic_tx_shield((uint64_t)1 << 48, p, 26, out, 96));
    assert(!aic_tx_shield(packet, p, 23, out, 96));
    p[4] = 3; /* to a group: signed instead */
    assert(!aic_tx_shield(packet, p, 26, out, 96));
    p[4] = 2;
    p[1] = 0x40;
    assert(!aic_tx_shield(packet, p, 26, out, 96));
    p[1] = 0x80;
    assert(!aic_tx_shield(packet, p, 26, out, 96));
    p[1] = 0;
    p[0] = 0x08;
    assert(!aic_tx_shield(packet, p, 26, out, 96));
}

static void test_confirm(void)
{
    static const uint8_t body[8] = {9, 0, 0, 0, 3, 0, 0, 0x80};
    static int frames[70];
    aic_confirms c;
    aic_tx_confirm confirm;
    uint32_t id[64];

    assert(!aic_tx_get_confirm(body, 7, &confirm));
    assert(aic_tx_get_confirm(body, 8, &confirm));
    assert(confirm.status == (AIC_CONFIRM_DONE | AIC_CONFIRM_ACKED));
    assert(confirm.host_id == 0x80000003);
    aic_confirm_init(&c);
    assert(!aic_confirm_open(&c, NULL));
    for (int i = 0; i < 64; i++) {
        id[i] = aic_confirm_open(&c, &frames[i]);
        assert(id[i] == (0x80000000u | (unsigned)i));
    }
    assert(!aic_confirm_open(&c, &frames[64]));
    /* With and without the request bit. */
    assert(aic_confirm_close(&c, confirm.host_id) == &frames[3]);
    assert(!aic_confirm_close(&c, confirm.host_id));
    assert(aic_confirm_close(&c, 9) == &frames[9]);
    assert(!aic_confirm_close(&c, 64 + 5));
    assert((aic_confirm_open(&c, &frames[64]) & 63) == 3);
    assert((aic_confirm_open(&c, &frames[65]) & 63) == 9);
    for (int i = 0; i < 64; i++)
        assert(aic_confirm_drain(&c));
    assert(!aic_confirm_drain(&c));
    c.next = 0x3fffffff;
    assert(aic_confirm_open(&c, &frames[0]) == 0xbfffffff);
    assert(aic_confirm_open(&c, &frames[1]) == 0x80000000);
    assert(aic_confirm_close(&c, 0x3fffffff) == &frames[0]);
}

static void test_flow(void)
{
    aic_tx_flow f;
    int i, restarts = 0;

    assert(!aic_flow_init(&f, 0, 0, 0, 0, 0));
    assert(!aic_flow_init(&f, 10, 0, 6, 5, 0));
    assert(!aic_flow_init(&f, 10, 0, 5, 10, 0));
    assert(!aic_flow_init(&f, 10, 3, 2, 5, 0));
    /* The vendor's numbers for USB. */
    assert(aic_flow_init(&f, 200, 8, 50, 150, 0));
    for (i = 0; aic_flow_take(&f, 0); i++)
        ;
    assert(i == 151 && f.stopped);
    for (i = 0; aic_flow_take(&f, 1); i++)
        ;
    assert(i == 49 && f.outstanding == 200);
    for (i = 0; i < 200; i++) {
        if (aic_flow_give(&f)) {
            restarts++;
            assert(f.outstanding == 49);
        }
    }
    assert(restarts == 1 && !f.outstanding && !f.stopped);
    assert(!aic_flow_give(&f) && !f.outstanding);
    /* SDIO */
    assert(aic_flow_init(&f, 64, 2, 2, 4, 1));
    assert(!aic_flow_take(&f, 1));
    assert(aic_sdio_credits(2, 0) == 0 && aic_sdio_credits(5, 0) == 3);
    assert(aic_sdio_credits(0x85, 1) == 3 && aic_sdio_credits(0x85, 0) == 131);
    aic_flow_credits(&f, 2);
    assert(aic_flow_take(&f, 0) && aic_flow_take(&f, 0));
    assert(!aic_flow_take(&f, 0) && f.outstanding == 2);
}

static void test_fuzz(void)
{
    uint8_t p[1700], out[AIC_TX_FRAME_MAX];
    unsigned accepted = 0;

    srand(8800);
    for (int i = 0; i < 300000; i++) {
        size_t n = (size_t)rand() % 80;
        aic_tx_route route = station;
        aic_tx_plan plan;
        uint8_t *copy;
        aic_tx_msdu m;

        frame(p, rand() % 9 - 1, 0x0800, 60);
        if (rand() % 8 == 0)
            n += 1540;
        for (int k = rand() % 4; k > 0; k--)
            p[rand() % 40] = (uint8_t)rand();
        copy = malloc(n ? n : 1);
        memcpy(copy, p, n < sizeof(p) ? n : sizeof(p));
        route.access_point = rand() & 1;
        route.station = (uint8_t)rand();
        route.vif = rand() & 7;
        route.qos = rand() & 1;
        route.port_open = rand() & 1;
        route.admission = (uint8_t)rand();
        if (aic_tx_parse(copy, n, n, route.access_point, &m) == AIC_TX_OK) {
            const aic_tx_layout *layout =
                aic_tx_layout_get((aic_tx_bus)(rand() % AIC_TX_LAYOUTS));

            assert(m.payload_offset + m.payload_length == n);
            if (aic_tx_prepare(layout, &m, &route, 1, out, sizeof(out),
                               &plan) == AIC_TX_OK) {
                assert(plan.total <= AIC_TX_FRAME_MAX + 20);
                if (layout->bus_header)
                    assert(aic_tx_finish(layout, copy, n, &plan, out,
                                         sizeof(out)) == AIC_TX_OK);
                accepted++;
            }
        }
        aic_tx_prepare_mgmt(aic_tx_layout_get(AIC_TX_USB), copy, n, n, &route,
                            0, 1, out, sizeof(out), &plan);
        free(copy);
    }
    assert(accepted > 1000);
}

#ifdef AIC_VENDOR_HEADERS
#include "ipc_shared.h"
#ifdef AICWF_USB_SUPPORT
#define VENDOR_ID status_desc_addr
#else
#define VENDOR_ID hostid
#endif
static void test_vendor(void)
{
    const aic_tx_layout *l = aic_tx_layout_get(AIC_VENDOR_BUS);

#define SAME(ours, field) assert(l->ours == offsetof(struct hostdesc, field))
    SAME(packet_length, packet_len);
    SAME(host_id, VENDOR_ID);
    SAME(destination, eth_dest_addr);
    SAME(source, eth_src_addr);
    SAME(ethertype, ethertype);
    SAME(ac, ac);
    SAME(tid, tid);
    SAME(vif, vif_idx);
    SAME(station, staid);
    SAME(flags, flags);
#ifdef AICWF_PCIE_SUPPORT
    assert(l->size == sizeof(struct txdesc_host));
    assert(l->ready == offsetof(struct txdesc_host, ready));
    assert(l->pattern == offsetof(struct txdesc_host, pattern));
#ifdef CONFIG_RWNX_SPLIT_TX_BUF
    SAME(packet_count, packet_cnt);
    SAME(dma_address, packet_addr);
#else
    assert(l->queue == offsetof(struct txdesc_host, ctrl.hwq));
    assert(l->dma_address == offsetof(struct txdesc_host, packet_dma_addr));
#endif
#else
    assert(l->size == sizeof(struct txdesc_api));
#endif
#undef SAME
    printf("aic_data: %s layout matches, hostdesc %zu bytes\n",
           AIC_VENDOR_NAME, sizeof(struct hostdesc));
}
#endif

int main(void)
{
#ifdef AIC_VENDOR_HEADERS
    test_vendor();
    return 0;
#endif
    test_parse();
    test_usb();
    test_sdio_pcie();
    test_route();
    test_mgmt();
    test_shield();
    test_confirm();
    test_flow();
    test_fuzz();
    puts("aic_data: ok");
    return 0;
}
