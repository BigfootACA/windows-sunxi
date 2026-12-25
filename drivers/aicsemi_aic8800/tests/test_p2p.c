/* SPDX-License-Identifier: GPL-2.0-only */
/* Host test of core/aic_p2p.c and core/aic_share.c; see test_p2p.sh. */
#include "../core/aic_data.h"
#include "../core/aic_p2p.h"
#include "../core/aic_share.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks;
#define CHECK(condition)                                                      \
    do {                                                                      \
        checks++;                                                             \
        if (!(condition)) {                                                   \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);   \
            exit(1);                                                          \
        }                                                                     \
    } while (0)

static uint32_t seed = 1;
static uint32_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}


#ifdef AIC_VENDOR_ABI
/* ----------------------------------------------- the vendor's messages --- */

int vendor_remain(uint8_t vif, int band, uint16_t frequency, int power,
                  unsigned duration);
int vendor_cancel(void);
int vendor_noa(uint8_t vif, int count, int interval, int duration, int dynamic);
int vendor_oppps(uint8_t vif, uint8_t window);
int vendor_feature_bits(void);
size_t vendor_expired_size(void);
size_t vendor_remain_confirm_size(void);
size_t vendor_noa_update(uint8_t *out);
extern const int vendor_ids[3];

static struct { uint16_t id, confirm; size_t length; uint8_t payload[64]; } theirs;

void sent(uint16_t id, uint16_t confirm, const void *payload, size_t length)
{
    CHECK(length <= sizeof(theirs.payload));
    theirs.id = id;
    theirs.confirm = confirm;
    theirs.length = length;
    memcpy(theirs.payload, payload, length);
}

static void equal(uint16_t id, uint16_t confirm, const uint8_t *p, size_t n)
{
    CHECK(id == theirs.id);
    CHECK(confirm == theirs.confirm);
    CHECK(n && n == theirs.length);
    CHECK(!memcmp(p, theirs.payload, n));
}

int main(void)
{
    static const uint16_t frequencies[] = {2412, 2437, 2462, 5180, 5745, 5825};
    const aic_abi abi = AIC_VENDOR_ABI;
    uint8_t p[64];
    aic_noa_update u;
    unsigned i, vif, bits = (unsigned)vendor_feature_bits();

    for (i = 0; i < 6; i++)
        for (vif = 0; vif < AIC_VIF_COUNT; vif++) {
            aic_channel c = {0};
            unsigned duration = rnd() % 5000;

            c.frequency = frequencies[i];
            c.band = c.frequency > 3000;
            c.max_power = (int8_t)(i * 5);
            CHECK(!vendor_remain((uint8_t)vif, c.band, c.frequency,
                                 c.max_power, duration));
            equal(AIC_MM_REMAIN_ON_CHANNEL_REQ, AIC_MM_REMAIN_ON_CHANNEL_CFM,
                  p, aic_put_remain(p, sizeof(p), abi, (uint8_t)vif, &c,
                                    duration));
        }
    CHECK(!vendor_cancel());
    equal(AIC_MM_REMAIN_ON_CHANNEL_REQ, AIC_MM_REMAIN_ON_CHANNEL_CFM, p,
          aic_put_remain_cancel(p, sizeof(p), abi));
    for (i = 0; i < 2000; i++) {
        unsigned count = rnd() % 256, interval = 11 + rnd() % 1000;
        unsigned duration = 1 + rnd() % (interval - 10);

        vif = i % 4;
        CHECK(!vendor_noa((uint8_t)vif, (int)count, (int)interval,
                          (int)duration, i & 1));
        equal(AIC_MM_SET_P2P_NOA_REQ, AIC_MM_SET_P2P_NOA_CFM, p,
              aic_put_noa(p, sizeof(p), (uint8_t)vif, (uint8_t)count,
                          (uint16_t)interval, (uint16_t)duration, i & 1));
    }
    for (i = 0; i < 128; i++) {
        CHECK(!vendor_oppps((uint8_t)(i % 4), (uint8_t)i));
        equal(AIC_MM_SET_P2P_OPPPS_REQ, AIC_MM_SET_P2P_OPPPS_CFM, p,
              aic_put_oppps(p, sizeof(p), (uint8_t)(i % 4), (uint8_t)i));
    }
    CHECK(vendor_ids[0] == AIC_MM_REMAIN_ON_CHANNEL_EXP_IND);
    CHECK(vendor_ids[1] == AIC_MM_P2P_NOA_UPD_IND);
    CHECK(vendor_ids[2] == AIC_MM_CHANNEL_SWITCH_IND);
    CHECK(vendor_expired_size() >= 2 && vendor_remain_confirm_size() == 3);
    CHECK(aic_get_noa_update(p, vendor_noa_update(p), &u));
    CHECK(u.vif == 1 && u.instance == 2 && u.type == 3 && u.count == 4);
    CHECK(u.duration_us == 0x11223344 && u.interval_us == 0x55667788 &&
          u.start == 0x99aabbcc);
    CHECK(aic_p2p_features(abi, 1u << (bits & 255)) == AIC_FEATURE_P2P);
    CHECK(aic_p2p_features(abi, 1u << (bits >> 8)) == AIC_FEATURE_P2P_GO);
    CHECK(!aic_p2p_features(abi, ~(1u << (bits & 255) | 1u << (bits >> 8))));
    printf("Wi-Fi Direct messages, %s: %lu checks passed\n",
           abi == AIC_ABI_USB ? "USB" : abi == AIC_ABI_SDIO ? "SDIO" :
           abi == AIC_ABI_PCIE ? "PCIe" : "PCIe D80X2", checks);
    return 0;
}

#else
/* ------------------------------------------------------------ elements --- */

static const uint8_t own[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t other[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};

static const uint8_t secondary[16] = {0, 1, 0, 0x50, 0xf2, 4, 0, 1,
                                      0, 7, 0, 0x50, 0xf2, 4, 0, 5};
static uint8_t channel_list[512];

static void full(aic_p2p_info *i)
{
    memset(i, 0, sizeof(*i));
    i->present = 0x000683ffu | 1u << AIC_P2P_CHANNEL_LIST |
                 1u << AIC_P2P_DEVICE_INFO;
    i->subtype = AIC_P2P_GO_REQUEST;
    i->dialog_token = 7;
    i->status = 1;
    i->minor_reason = 2;
    i->device_capability = 0x25;
    i->group_capability = 0x0b;
    memcpy(i->device_id, other, 6);
    i->go_intent = 15;
    i->tie_breaker = 1;
    i->go_timeout = 100;
    i->client_timeout = 20;
    memcpy(i->listen.country, "XX\x04", 3);
    i->listen.operating_class = 81;
    i->listen.number = 6;
    i->operating = i->listen;
    i->operating.number = 11;
    memcpy(i->group_bssid, own, 6);
    i->listen_period = 500;
    i->listen_interval = 1000;
    memcpy(i->interface_address, own, 6);
    i->channel_list = channel_list;
    i->channel_list_length = 300; /* more than one element */
    memcpy(i->device.address, own, 6);
    i->device.config_methods = 0x0188;
    memcpy(i->device.type, secondary, 8);
    i->device.secondary_types = secondary;
    i->device.secondary_count = 2;
    i->device.name = (const uint8_t *)"windows";
    i->device.name_length = 7;
    memcpy(i->group.address, own, 6);
    memcpy(i->group.ssid.bytes, "DIRECT-ab", 9);
    i->group.ssid.length = 9;
    i->invitation_flags = 1;
}

static void compare_info(const aic_p2p_info *a, const aic_p2p_info *b)
{
    CHECK(a->present == b->present);
    CHECK(a->status == b->status && a->minor_reason == b->minor_reason);
    CHECK(a->device_capability == b->device_capability &&
          a->group_capability == b->group_capability);
    CHECK(!memcmp(a->device_id, b->device_id, 6));
    CHECK(a->go_intent == b->go_intent && a->tie_breaker == b->tie_breaker);
    CHECK(a->go_timeout == b->go_timeout &&
          a->client_timeout == b->client_timeout);
    CHECK(!memcmp(&a->listen, &b->listen, sizeof(a->listen)));
    CHECK(!memcmp(&a->operating, &b->operating, sizeof(a->listen)));
    CHECK(!memcmp(a->group_bssid, b->group_bssid, 6));
    CHECK(a->listen_period == b->listen_period &&
          a->listen_interval == b->listen_interval);
    CHECK(!memcmp(a->interface_address, b->interface_address, 6));
    CHECK(a->channel_list_length == b->channel_list_length);
    CHECK(!memcmp(a->channel_list, b->channel_list, a->channel_list_length));
    CHECK(!memcmp(a->device.address, b->device.address, 6));
    CHECK(a->device.config_methods == b->device.config_methods);
    CHECK(!memcmp(a->device.type, b->device.type, 8));
    CHECK(a->device.secondary_count == b->device.secondary_count);
    CHECK(!memcmp(a->device.secondary_types, b->device.secondary_types,
                  8u * a->device.secondary_count));
    CHECK(a->device.name_length == b->device.name_length);
    CHECK(!memcmp(a->device.name, b->device.name, a->device.name_length));
    CHECK(!memcmp(a->group.address, b->group.address, 6));
    CHECK(a->group.ssid.length == b->group.ssid.length);
    CHECK(!memcmp(a->group.ssid.bytes, b->group.ssid.bytes,
                  a->group.ssid.length));
    CHECK(a->invitation_flags == b->invitation_flags);
}

static void test_elements(void)
{
    /* Written by hand from the tables of the specification. */
    static const uint8_t expected[] = {
        4, 9, 0x50, 0x6f, 0x9a, 9, 4, 9,
        221, 13, 0x50, 0x6f, 0x9a, 9, 0, 1, 0, 0, 5, 2, 0, 100, 20,
        221, 3, 1, 2, 3};
    static const uint8_t tail[] = {221, 3, 1, 2, 3};
    uint8_t out[1200], scratch[1200];
    const uint8_t *ies;
    aic_p2p_info in, back;
    size_t n, i, ies_length;

    for (i = 0; i < sizeof(channel_list); i++)
        channel_list[i] = (uint8_t)(i * 7);
    memset(&in, 0, sizeof(in));
    in.subtype = AIC_P2P_INVITATION_RESPONSE;
    in.dialog_token = 9;
    in.go_timeout = 100;
    in.client_timeout = 20;
    in.present = 1u << AIC_P2P_STATUS | 1u << AIC_P2P_CONFIG_TIMEOUT;
    n = aic_p2p_put_action(out, sizeof(out), &in, tail, sizeof(tail));
    CHECK(n == sizeof(expected) && !memcmp(out, expected, n));

    full(&in);
    n = aic_p2p_put_action(out, sizeof(out), &in, tail, sizeof(tail));
    CHECK(n > 255 + 8);
    CHECK(out[8] == 221 && out[9] == 255 && out[8 + 257] == 221);
    CHECK(aic_p2p_get_action(&back, out, n, &ies, &ies_length, scratch,
                             sizeof(scratch)));
    CHECK(back.subtype == in.subtype && back.dialog_token == 7);
    CHECK(ies == out + 8 && ies_length == n - 8);
    compare_info(&in, &back);
    for (i = 0; i < n; i++) { /* does not fit; exact buffer for the sanitizer */
        uint8_t *small = malloc(i ? i : 1);

        CHECK(!aic_p2p_put_action(small, i, &in, tail, sizeof(tail)));
        free(small);
    }
    /* Every attribute that a request needs is demanded. */
    for (i = 0; i < 19; i++) {
        static const uint32_t needed = 0x00022a74;

        full(&in);
        in.present &= ~(1u << i);
        CHECK((aic_p2p_put_action(out, sizeof(out), &in, NULL, 0) == 0) ==
              ((needed >> i) & 1));
    }
    full(&in);
    in.present |= 1u << 14;
    CHECK(!aic_p2p_put_elements(out, sizeof(out), &in));
    full(&in);
    in.go_intent = 16;
    CHECK(!aic_p2p_put_elements(out, sizeof(out), &in));

    /* Damaged input: never outside the buffer, and all cuts are refused or
     * harmless. */
    full(&in);
    n = aic_p2p_put_action(out, sizeof(out), &in, tail, sizeof(tail));
    for (i = 0; i < 200000; i++) {
        size_t length = i < n ? i : rnd() % (n + 1), room = rnd() % (n + 1);
        uint8_t *copy = malloc(length ? length : 1);
        uint8_t *space = malloc(room ? room : 1);
        unsigned k;

        memcpy(copy, out, length);
        for (k = rnd() % 4; k && length > 8; k--)
            copy[8 + rnd() % (length - 8)] = (uint8_t)rnd();
        if (aic_p2p_get_action(&back, copy, length, NULL, NULL, space, room)) {
            CHECK(back.device.name_length <= 32);
            CHECK(back.group.ssid.length <= 32);
            if (back.present & 1u << AIC_P2P_CHANNEL_LIST)
                CHECK(back.channel_list >= space &&
                      back.channel_list + back.channel_list_length <=
                          space + room);
        }
        free(space);
        free(copy);
    }
}

/* --------------------------------------------------------------- share --- */

static struct {
    unsigned count;
    int refuse;
    uint16_t id;
    uint8_t first;
} bus;

static int bus_send(void *owner, uint16_t id, uint16_t confirm,
                    const uint8_t *payload, size_t length)
{
    (void)owner;
    (void)confirm;
    if (bus.refuse)
        return 0;
    bus.count++;
    bus.id = id;
    bus.first = length ? payload[0] : 0;
    return 1;
}

static void test_share(void)
{
    aic_share s;
    uint8_t p[4] = {0x11, 0, 0, 0};
    unsigned i;

    aic_share_init(&s, bus_send, NULL);
    CHECK(aic_share_send(&s, 0, 10, 11, p, 4) && bus.count == 1);
    p[0] = 0x22;
    CHECK(aic_share_send(&s, 1, 20, 21, p, 4) && bus.count == 1);
    p[0] = 0x33;
    CHECK(aic_share_send(&s, 2, 30, 31, p, 4) && bus.count == 1);
    CHECK(aic_share_receive(&s, 99) == AIC_SHARE_NOBODY && bus.count == 1);
    CHECK(aic_share_receive(&s, 21) == AIC_SHARE_NOBODY && bus.count == 1);
    CHECK(aic_share_receive(&s, 11) == 0);
    CHECK(bus.count == 2 && bus.id == 20 && bus.first == 0x22);
    CHECK(aic_share_receive(&s, 21) == 1 && bus.id == 30);
    CHECK(aic_share_receive(&s, 31) == 2 && bus.count == 3);
    CHECK(aic_share_receive(&s, 31) == AIC_SHARE_NOBODY);
    /* The bus refuses the request that was held. */
    CHECK(aic_share_send(&s, 0, 10, 11, p, 4));
    CHECK(aic_share_send(&s, 3, 40, 41, p, 4) && !s.lost);
    bus.refuse = 1;
    CHECK(aic_share_receive(&s, 11) == 0 && s.lost == 1u << 3);
    CHECK(!aic_share_send(&s, 1, 20, 21, p, 4));
    bus.refuse = 0;
    /* Nobody waits for ever for its turn. */
    aic_share_init(&s, bus_send, NULL);
    CHECK(aic_share_send(&s, 0, 10, 11, p, 4));
    CHECK(aic_share_send(&s, 1, 20, 21, p, 4));
    CHECK(aic_share_send(&s, 2, 30, 31, p, 4));
    for (i = 0; i < 9; i++) {
        unsigned who = i % 3;

        CHECK(aic_share_receive(&s, (uint16_t)(11 + 10 * who)) == who);
        CHECK(aic_share_send(&s, (uint8_t)who, (uint16_t)(10 + 10 * who),
                             (uint16_t)(11 + 10 * who), p, 4));
    }
}

/* Clients that follow the rules, a bus that sometimes refuses. Every request
 * that was accepted reaches the bus once, unchanged, one at a time, or is
 * reported as lost or was forgotten. */
static struct {
    int outstanding, refuse;
    unsigned client, sent;
    uint16_t confirm;
    uint32_t value[AIC_SHARE_CLIENTS];
    int waits[AIC_SHARE_CLIENTS];
} line;

static int line_send(void *owner, uint16_t id, uint16_t confirm,
                     const uint8_t *payload, size_t length)
{
    unsigned client = id / 100;
    uint32_t value;

    CHECK(owner == &line && !line.outstanding && client < AIC_SHARE_CLIENTS);
    CHECK(length == sizeof(value) && line.waits[client]);
    memcpy(&value, payload, sizeof(value));
    CHECK(value == line.value[client]);
    if (line.refuse)
        return 0;
    line.outstanding = 1;
    line.client = client;
    line.confirm = confirm;
    line.sent++;
    return 1;
}

static void test_share_random(void)
{
    static uint8_t big[AIC_REQUEST_MAX + 1];
    aic_share s;
    unsigned i, k, lost = 0, forgotten = 0, accepted = 0;

    aic_share_init(&s, bus_send, NULL);
    memset(&bus, 0, sizeof(bus));
    CHECK(!aic_share_send(&s, AIC_SHARE_CLIENTS, 1, 2, big, 4));
    CHECK(!aic_share_send(&s, 0, 1, 2, big, sizeof(big)));
    CHECK(!aic_share_send(&s, 0, 1, 2, NULL, 4));
    CHECK(aic_share_send(&s, 0, 1, 2, NULL, 0) && bus.count == 1);
    /* One request is held for a client, a second one is refused. */
    memset(big, 0x5a, sizeof(big));
    CHECK(aic_share_send(&s, 1, 3, 4, big, AIC_REQUEST_MAX));
    CHECK(!aic_share_send(&s, 1, 5, 6, big, 4));
    CHECK(aic_share_send(&s, 2, 7, 8, big, 32));
    aic_share_forget(&s, 2);
    aic_share_forget(&s, AIC_SHARE_CLIENTS);
    CHECK(aic_share_receive(&s, 2) == 0 && bus.id == 3 && bus.first == 0x5a);
    /* No key stays behind, sent or forgotten. */
    for (i = 0; i < AIC_SHARE_CLIENTS; i++)
        for (k = 0; k < AIC_REQUEST_MAX; k++)
            CHECK(!s.held[i].payload[k]);
    CHECK(aic_share_receive(&s, 4) == 1 && bus.count == 2 && !s.busy);
    /* Without a confirmation nobody is kept waiting. */
    CHECK(aic_share_send(&s, 0, 1, 0, big, 4) && !s.busy);
    /* A client's own next request leaves too, but after the others. */
    CHECK(aic_share_send(&s, 1, 3, 4, big, 4) && s.busy);
    CHECK(aic_share_send(&s, 1, 5, 6, big, 4));
    CHECK(aic_share_send(&s, 0, 1, 2, big, 4));
    CHECK(aic_share_receive(&s, 4) == 1 && bus.id == 1);
    CHECK(aic_share_receive(&s, 2) == 0 && bus.id == 5);
    CHECK(aic_share_receive(&s, 6) == 1 && !s.busy);
    CHECK(aic_share_send(&s, 1, 3, 4, big, 4));
    CHECK(aic_share_send(&s, 1, 5, 6, big, 4));
    CHECK(aic_share_receive(&s, 4) == 1 && bus.id == 5 && s.busy);
    CHECK(aic_share_receive(&s, 6) == 1 && !s.busy);

    memset(&line, 0, sizeof(line));
    aic_share_init(&s, line_send, &line);
    for (i = 0; i < 300000; i++) {
        unsigned client = rnd() % AIC_SHARE_CLIENTS;
        /* The same number for all, as with MM_ADD_IF_CFM. */
        uint16_t confirm = 7, id = (uint16_t)(client * 100);

        line.refuse = rnd() % 16 == 0;
        if (rnd() & 1) {
            if (line.waits[client])
                continue;
            line.value[client] = rnd();
            line.waits[client] = 1;
            if (aic_share_send(&s, client, id, confirm,
                               (const uint8_t *)&line.value[client], 4))
                accepted++;
            else
                line.waits[client] = 0;
        } else if (rnd() % 8 == 0) {
            /* Gives up, but not on what the firmware already has. */
            if (line.waits[client] &&
                !(line.outstanding && line.client == client)) {
                line.waits[client] = 0;
                forgotten++;
            }
            aic_share_forget(&s, client);
        } else if (rnd() % 8 == 0) {
            CHECK(aic_share_receive(&s, 8) == AIC_SHARE_NOBODY);
        } else if (line.outstanding) {
            unsigned who = line.client;

            CHECK(line.confirm == confirm);
            line.outstanding = 0;
            line.waits[who] = 0;
            CHECK(aic_share_receive(&s, confirm) == who);
            for (k = 0; k < AIC_SHARE_CLIENTS; k++)
                if (s.lost & 1u << k) {
                    CHECK(line.waits[k]);
                    line.waits[k] = 0;
                    lost++;
                    aic_share_forget(&s, k);
                }
        } else {
            CHECK(aic_share_receive(&s, confirm) == AIC_SHARE_NOBODY);
            for (k = 0; k < AIC_SHARE_CLIENTS; k++)
                CHECK(!line.waits[k]); /* nothing is stuck */
        }
    }
    line.refuse = 0;
    while (line.outstanding) {
        line.outstanding = 0;
        line.waits[line.client] = 0;
        aic_share_receive(&s, 7);
    }
    CHECK(line.sent + lost + forgotten == accepted && lost && forgotten);
}

/* ------------------------------------------------- a modelled firmware --- */

typedef struct {
    aic_p2p p2p;
    uint32_t now, timer;
    int timer_on;
    /* the request that waits for its confirmation */
    int pending;
    uint16_t id, confirm;
    uint8_t payload[AIC_REQUEST_MAX];
    uint32_t confirm_at;
    /* the radio */
    int remaining, on_channel;
    uint16_t frequency;
    uint32_t switch_at, end_at, stays;
    /* a frame in the air */
    int flying;
    uint32_t token, result_at;
    unsigned frames, probes, repeats;
    size_t last_length;
    uint8_t last[1600];
    /* the other device answers on this channel after so many attempts */
    uint16_t peer_frequency;
    unsigned deaf;
    int searching;
    uint32_t search_end;
    unsigned searches;
    uint16_t list[AIC_SCAN_CHANNEL_MAX]; /* of the last search */
    size_t list_count;
    uint32_t visit_ms, search_start; /* 0: 120 ms for all channels */
    unsigned finds, scans;
    /* faults */
    int silent, refuse_send, refuse_stay, refuse_frame, no_expiry, no_switch,
        refuse_search;
    uint8_t context;
    /* callbacks */
    int started, start_ok, stopped, failed, reason, sent, result, discovered,
        aborted, actions, begun, over;
    aic_p2p_stay_report report;
} world;

static int w_send(void *owner, uint16_t id, uint16_t confirm,
                  const uint8_t *payload, size_t length)
{
    world *w = owner;

    CHECK(!w->pending); /* the firmware takes one at a time */
    CHECK(length && length <= sizeof(w->payload));
    if (w->refuse_send)
        return 0;
    w->pending = 1;
    w->id = id;
    w->confirm = confirm;
    memcpy(w->payload, payload, length);
    w->confirm_at = w->now + 1 + rnd() % 3;
    return 1;
}

static uint32_t w_now(void *owner) { return ((world *)owner)->now; }
static uint32_t w_random(void *owner) { (void)owner; return rnd(); }

static void w_timer(void *owner, uint32_t delay)
{
    world *w = owner;

    CHECK(delay <= 0x7fffffffu);
    w->timer_on = delay != 0;
    w->timer = w->now + delay;
}

static int w_frame(void *owner, const aic_p2p_frame *f)
{
    world *w = owner;

    CHECK(f->vif == 2 && f->station == AIC_STA_NONE);
    CHECK(w->on_channel); /* never on somebody else's channel */
    CHECK(f->no_cck == (w->frequency < 3000));
    CHECK(f->length <= sizeof(w->last) && f->length >= 24);
    if (w->refuse_frame)
        return 0;
    memcpy(w->last, f->frame, f->length);
    w->last_length = f->length;
    if ((f->token & 0xff) == 1) {
        CHECK(!w->flying);
        w->flying = 1;
        w->token = f->token;
        w->result_at = w->now + 2;
        w->frames++;
    } else { /* its result is given by the test */
        CHECK((f->token & 0xff) == 2);
        w->probes++;
        w->token = f->token;
    }
    return 1;
}

static int w_search(void *owner, const uint16_t *frequencies, size_t count)
{
    world *w = owner;

    CHECK(count && count <= AIC_SCAN_CHANNEL_MAX && !w->searching);
    CHECK(!w->remaining); /* the radio is free */
    if (w->refuse_search)
        return 0;
    memcpy(w->list, frequencies, count * sizeof(*frequencies));
    w->list_count = count;
    w->searching = 1;
    w->search_start = w->now;
    w->search_end = w->now + (w->visit_ms ? w->visit_ms * (uint32_t)count : 120);
    w->searches++;
    if (count == 3 && frequencies[0] == 2412 && frequencies[2] == 2462)
        w->finds++;
    else
        w->scans++;
    return 1;
}

static void w_started(void *o, int ok) { ((world *)o)->started++; ((world *)o)->start_ok = ok; }
static void w_stopped(void *o) { ((world *)o)->stopped++; }
static void w_failed(void *o, int reason, uint32_t detail)
{ (void)detail; ((world *)o)->failed++; ((world *)o)->reason = reason; }
static void w_sent(void *o, int result) { ((world *)o)->sent++; ((world *)o)->result = result; }
static void w_discovered(void *o, int aborted)
{ ((world *)o)->discovered++; ((world *)o)->aborted = aborted; }
static void w_action(void *o, uint16_t frequency, const uint8_t *frame, size_t length)
{ CHECK(frequency && frame[0] == 0xd0 && length >= 26); ((world *)o)->actions++; }

/* Every stay is reported once when it begins, if it does, and once when it is
 * over. */
static void w_stay(void *o, const aic_p2p_stay_report *r)
{
    world *w = o;

    CHECK(r->asked_ms >= 100 && r->asked_ms <= 500 && r->frequency);
    CHECK(r->purpose <= AIC_P2P_FOR_AVAILABILITY);
    CHECK(r->probes >= r->mute + r->unsuited + r->answers + r->not_taken);
    CHECK(r->there || (!r->on_ms && !r->probes));
    if (r->event == AIC_P2P_STAY_BEGINS) {
        CHECK(r->there && !r->on_ms && !r->probes && w->begun == w->over);
        w->begun++;
    } else {
        CHECK(w->begun - w->over == r->there);
        w->begun = w->over = w->over + 1;
        CHECK((r->event == AIC_P2P_STAY_REFUSED) == (r->status != 0));
    }
    w->report = *r;
}

static const aic_p2p_ops ops = {
    w_send, w_now, w_timer, w_frame, w_random, w_search, w_started, w_stopped,
    w_failed, w_sent, w_discovered, w_action, w_stay};

static void event(world *w, uint16_t id, const void *payload, size_t length)
{
    uint8_t *copy = malloc(length ? length : 1);

    if (length)
        memcpy(copy, payload, length);
    aic_p2p_on_event(&w->p2p, id, copy, length);
    free(copy);
}

static void confirm(world *w)
{
    uint8_t answer[4] = {0};

    w->pending = 0;
    switch (w->id) {
    case AIC_MM_ADD_IF_REQ:
        CHECK(w->payload[0] == 0 && !memcmp(w->payload + 2, own, 6));
        CHECK(!w->payload[8]);
        answer[1] = 2;
        event(w, w->confirm, answer, 2);
        break;
    case AIC_MM_REMOVE_IF_REQ:
        CHECK(w->payload[0] == 2 && !w->remaining);
        event(w, w->confirm, NULL, 0);
        break;
    case AIC_MM_REMAIN_ON_CHANNEL_REQ:
        if (w->payload[0]) { /* cancel */
            event(w, w->confirm, answer, 3);
            if (w->remaining)
                w->end_at = w->now + 1;
            break;
        }
        CHECK(!w->remaining && !w->searching && w->payload[1] == 2);
        if (w->refuse_stay) {
            answer[1] = 1;
            event(w, w->confirm, answer, 3);
            break;
        }
        w->remaining = 1;
        w->stays++;
        w->frequency = (uint16_t)(w->payload[4] | w->payload[5] << 8);
        {
            uint32_t duration = w->payload[12] | (uint32_t)w->payload[13] << 8;

            CHECK(duration >= 100 && duration <= 500 && !w->payload[14]);
            w->switch_at = w->now + 4;
            w->end_at = w->switch_at + duration;
        }
        event(w, w->confirm, answer, 3);
        break;
    default:
        CHECK(!"unknown request");
    }
}

static void run(world *w, uint32_t ms)
{
    while (ms--) {
        w->now++;
        if (w->pending && !w->silent && w->now == w->confirm_at)
            confirm(w);
        if (w->remaining && !w->on_channel && w->now == w->switch_at &&
            !w->no_switch) {
            uint8_t p[4] = {1, 1, 2, 0};

            p[0] = w->context ? w->context : 1;
            w->on_channel = 1;
            event(w, AIC_MM_CHANNEL_SWITCH_IND, p, 4);
        }
        if (w->remaining && w->now == w->end_at) {
            uint8_t p[2] = {2, 1};

            w->remaining = w->on_channel = 0;
            if (!w->no_expiry)
                event(w, AIC_MM_REMAIN_ON_CHANNEL_EXP_IND, p, 2);
        }
        if (w->flying && w->now == w->result_at) {
            int heard = w->on_channel && w->frequency == w->peer_frequency &&
                        !w->deaf;

            if (w->deaf)
                w->deaf--;
            w->flying = 0;
            aic_p2p_on_sent(&w->p2p, w->token, heard);
        }
        if (w->searching && w->now == w->search_end) {
            w->searching = 0;
            aic_p2p_search_done(&w->p2p);
        }
        if (w->timer_on && w->now == w->timer) {
            w->timer_on = 0;
            aic_p2p_on_timeout(&w->p2p);
        }
        CHECK(w->timer_on || !w->p2p.active.kind);
    }
}

static void create(world *w, aic_abi abi)
{
    aic_p2p_config c;
    static const uint16_t frequencies[] = {2412, 2437, 2462, 5180};
    unsigned i;

    memset(w, 0, sizeof(*w));
    w->now = 0xffffff00u; /* wraps early */
    memset(&c, 0, sizeof(c));
    c.abi = abi;
    memcpy(c.mac, own, 6);
    c.listen_frequency = 2437;
    for (i = 0; i < 4; i++) {
        c.channels[i].frequency = frequencies[i];
        c.channels[i].band = frequencies[i] > 3000;
        c.channels[i].max_power = 20;
    }
    c.channels[4].frequency = 5260;
    c.channels[4].band = 1;
    c.channels[4].flags = AIC_CHANNEL_PASSIVE;
    c.channel_count = 5;
    CHECK(aic_p2p_init(&w->p2p, &ops, w, &c) == AIC_P2P_OK);
}

static void create_ready(world *w)
{
    create(w, AIC_ABI_USB);
    CHECK(aic_p2p_start(&w->p2p) == AIC_P2P_OK);
    CHECK(aic_p2p_start(&w->p2p) == AIC_P2P_E_STATE);
    run(w, 10);
    CHECK(w->started == 1 && w->start_ok && w->p2p.state == AIC_P2P_READY);
}

static void finish(world *w)
{
    CHECK(aic_p2p_stop(&w->p2p) == AIC_P2P_OK);
    run(w, 2000);
    CHECK(w->stopped == 1 && !w->failed && !w->pending && !w->remaining);
    CHECK(w->p2p.state == AIC_P2P_STOPPED && !w->timer_on);
}

static const uint8_t body[] = {4, 9, 0x50, 0x6f, 0x9a, 9, 7, 1, 221, 0};

static void test_action(void)
{
    world w;
    unsigned stays;

    create_ready(&w);
    /* Acknowledged at the third attempt, then it listens for the answer. */
    w.peer_frequency = 2412;
    w.deaf = 2;
    CHECK(aic_p2p_send(&w.p2p, 2412, other, body, sizeof(body), 1000, 150) ==
          AIC_P2P_OK);
    CHECK(aic_p2p_send(&w.p2p, 2412, other, body, sizeof(body), 1, 0) ==
          AIC_P2P_E_BUSY);
    run(&w, 120);
    CHECK(w.sent == 1 && w.result == AIC_P2P_SENT && w.frames == 3);
    CHECK(w.last[0] == 0xd0 && w.last_length == 24 + sizeof(body));
    CHECK(!memcmp(w.last + 4, other, 6) && !memcmp(w.last + 10, own, 6) &&
          !memcmp(w.last + 16, other, 6));
    CHECK(!memcmp(w.last + 24, body, sizeof(body)));
    CHECK(w.on_channel);
    {   /* the answer */
        uint8_t f[24 + sizeof(body)] = {0xd0};

        memcpy(f + 4, own, 6);
        memcpy(f + 10, other, 6);
        memcpy(f + 16, other, 6);
        memcpy(f + 24, body, sizeof(body));
        aic_p2p_on_frame(&w.p2p, 2412, f, sizeof(f));
        CHECK(w.actions == 1);
        f[1] = 0x40; /* encrypted: not possible here */
        aic_p2p_on_frame(&w.p2p, 2412, f, sizeof(f));
        CHECK(w.actions == 1 && w.p2p.dropped == 1);
    }
    run(&w, 200);
    CHECK(!w.remaining && w.stays == 1); /* and gives the channel back */

    /* Nobody there: the stay is renewed until the time is over. */
    w.peer_frequency = 0;
    stays = w.stays;
    CHECK(aic_p2p_send(&w.p2p, 5180, other, body, sizeof(body), 1200, 100) ==
          AIC_P2P_OK);
    run(&w, 1190);
    CHECK(w.sent == 1 && w.stays >= stays + 2 && w.frames > 20);
    run(&w, 200);
    CHECK(w.sent == 2 && w.result == AIC_P2P_NOT_SENT && !w.remaining);

    /* The channel is refused, then the frame is refused. */
    w.refuse_stay = 1;
    CHECK(!aic_p2p_send(&w.p2p, 2412, other, body, sizeof(body), 300, 0));
    run(&w, 400);
    CHECK(w.sent == 3 && w.result == AIC_P2P_NOT_SENT);
    w.refuse_stay = 0;
    w.refuse_frame = 1;
    CHECK(!aic_p2p_send(&w.p2p, 2412, other, body, sizeof(body), 300, 0));
    run(&w, 700);
    CHECK(w.sent == 4 && w.result == AIC_P2P_NOT_SENT && !w.remaining);
    w.refuse_frame = 0;

    /* The end of a stay is not reported. */
    w.no_expiry = 1;
    CHECK(!aic_p2p_send(&w.p2p, 2412, other, body, sizeof(body), 300, 0));
    run(&w, 3000);
    CHECK(w.sent == 5 && w.p2p.stay.state == AIC_STAY_NONE);
    w.no_expiry = 0;

    CHECK(aic_p2p_send(&w.p2p, 5260, other, body, sizeof(body), 1, 0) ==
          AIC_P2P_E_PARAMETER); /* listen only */
    CHECK(aic_p2p_send(&w.p2p, 2422, other, body, sizeof(body), 1, 0) ==
          AIC_P2P_E_PARAMETER);
    /* Stopped with a frame outstanding. */
    CHECK(!aic_p2p_send(&w.p2p, 2412, other, body, sizeof(body), 3000, 0));
    run(&w, 50);
    CHECK(aic_p2p_stop(&w.p2p) == AIC_P2P_OK);
    CHECK(w.sent == 6 && w.result == AIC_P2P_ABORTED);
    run(&w, 50);
    CHECK(w.stopped == 1 && !w.remaining && !w.pending && !w.timer_on);
    /* And again. */
    CHECK(aic_p2p_start(&w.p2p) == AIC_P2P_OK);
    run(&w, 10);
    CHECK(w.started == 2);
    w.stopped = 0;
    finish(&w);
}

static size_t probe(uint8_t *f, const uint8_t *id, const char *ssid)
{
    aic_p2p_info i;
    size_t n = 24;

    memset(f, 0, 24);
    f[0] = 0x40;
    memset(f + 4, 0xff, 6);
    memcpy(f + 10, other, 6);
    memset(f + 16, 0xff, 6);
    f[n++] = 0;
    f[n++] = (uint8_t)strlen(ssid);
    memcpy(f + n, ssid, strlen(ssid));
    n += strlen(ssid);
    memset(&i, 0, sizeof(i));
    i.present = 1u << AIC_P2P_CAPABILITY;
    if (id) {
        i.present |= 1u << AIC_P2P_DEVICE_ID;
        memcpy(i.device_id, id, 6);
    }
    return n + aic_p2p_put_elements(f + n, 200, &i);
}

static void test_discovery(void)
{
    static const uint8_t ies[] = {221, 4, 0x50, 0x6f, 0x9a, 9};
    world w;
    aic_p2p_discovery d;
    uint8_t f[300];
    size_t n;
    unsigned searches;

    create_ready(&w);
    memset(&d, 0, sizeof(d));
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_E_PARAMETER);
    d.frequencies[0] = 2412;
    d.frequencies[1] = 2437;
    d.frequency_count = 2;
    d.rounds = 3;
    d.pause_ms = 50;
    d.listen = 1;
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_OK);
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_E_BUSY);
    run(&w, 3000);
    CHECK(w.searches == 3 && w.stays == 3);
    CHECK(w.discovered == 1 && !w.aborted);

    /* Found by others while listening, and only then. */
    CHECK(aic_p2p_set_ies(&w.p2p, ies, sizeof(ies) - 1) == AIC_P2P_E_PARAMETER);
    CHECK(aic_p2p_set_ies(&w.p2p, ies, sizeof(ies)) == AIC_P2P_OK);
    n = probe(f, NULL, "DIRECT-");
    aic_p2p_on_frame(&w.p2p, 2437, f, n);
    CHECK(!w.probes);
    CHECK(aic_p2p_set_availability(&w.p2p, 1000, 300) == AIC_P2P_OK);
    run(&w, 100);
    CHECK(w.on_channel && w.frequency == 2437);
    aic_p2p_on_frame(&w.p2p, 2437, f, n);
    CHECK(w.probes == 1 && w.last[0] == 0x50);
    aic_p2p_on_sent(&w.p2p, w.token, 1);
    aic_p2p_on_sent(&w.p2p, w.token + 256, 1); /* of another stay */
    CHECK(!memcmp(w.last + 4, other, 6) && !memcmp(w.last + 16, own, 6));
    CHECK(w.last_length == 24 + 12 + 9 + 10 + 3 + sizeof(ies));
    CHECK(w.last[24 + 12 + 9 + 10 + 2] == 6);
    n = probe(f, own, "DIRECT-");
    aic_p2p_on_frame(&w.p2p, 2437, f, n);
    CHECK(w.probes == 2);
    aic_p2p_on_sent(&w.p2p, w.token, 0);
    n = probe(f, other, "DIRECT-");
    aic_p2p_on_frame(&w.p2p, 2437, f, n);
    n = probe(f, NULL, "home");
    aic_p2p_on_frame(&w.p2p, 2437, f, n);
    CHECK(w.probes == 2);
    {   /* a flood is limited */
        unsigned i;

        n = probe(f, NULL, "DIRECT-");
        for (i = 0; i < 1000; i++)
            aic_p2p_on_frame(&w.p2p, 2437, f, n);
        CHECK(w.probes == 32);
    }
    run(&w, 400);
    CHECK(w.report.event == AIC_P2P_STAY_ENDED && w.report.there &&
          !w.report.implied && w.report.vif == 2 && w.report.context == 1 &&
          w.report.purpose == AIC_P2P_FOR_AVAILABILITY);
    CHECK(w.report.asked_ms == 300 && w.report.on_ms == 300 &&
          w.report.wait_ms >= 4 && w.report.wait_ms < 20);
    CHECK(w.report.probes == 1003 && w.report.answers == 32 &&
          w.report.unsuited == 1 && !w.report.mute && !w.report.not_taken &&
          w.report.acknowledged == 1 && w.report.unacknowledged == 1 &&
          w.report.outside == 1);
    w.stays = 0;
    run(&w, 4600);
    CHECK(w.stays >= 4 && w.stays <= 6);
    /* A frame interrupts listening on another channel, and uses it on the
     * same one. */
    w.peer_frequency = 2412;
    run(&w, 1000);
    CHECK(!aic_p2p_send(&w.p2p, 2412, other, body, sizeof(body), 900, 0));
    run(&w, 50);
    CHECK(w.sent == 1 && w.result == AIC_P2P_SENT);
    CHECK(aic_p2p_set_availability(&w.p2p, 0, 0) == AIC_P2P_OK);
    run(&w, 600);
    CHECK(!w.remaining);

    /* Until aborted. */
    d.rounds = 0;
    w.discovered = 0;
    searches = w.searches;
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_OK);
    run(&w, 5000);
    CHECK(w.searches > searches + 5 && !w.discovered);
    CHECK(aic_p2p_abort_discovery(&w.p2p) == AIC_P2P_OK);
    CHECK(aic_p2p_abort_discovery(&w.p2p) == AIC_P2P_E_STATE);
    CHECK(w.discovered == 1 && w.aborted);
    run(&w, 1000);
    CHECK(!w.remaining && !w.searching);
    finish(&w);
}

/* Rounds of a find phase and a scan phase. */
static void test_find(void)
{
    world w;
    aic_p2p_discovery d;
    uint32_t before;

    create_ready(&w);
    memset(&d, 0, sizeof(d));
    d.rounds = 1;
    d.listen = 1;
    d.find_ms = AIC_P2P_FIND_MAX_MS + 1;
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_E_PARAMETER);
    d.find_ms = 3000;
    d.frequencies[0] = 5260; /* passive: a scan may still go there */
    d.frequencies[1] = 2412;
    d.frequency_count = 2;
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_OK);
    /* Each turn is 120 ms of searching and 103-309 ms of listening. */
    run(&w, 2500);
    CHECK(w.finds >= 5 && !w.scans && w.stays + 1 >= w.finds);
    run(&w, 1500);
    CHECK(w.discovered == 1 && !w.aborted && w.scans == 1);
    CHECK(w.list_count == 2 && w.list[0] == 5260 && w.list[1] == 2412);
    CHECK(w.finds <= 14 && w.stays == w.searches);
    CHECK(w.p2p.discovery.finds == w.finds && w.p2p.discovery.scans == 1);

    /* Only the find phase, twice; without listening. */
    d.frequency_count = 0;
    d.rounds = 2;
    d.listen = 0;
    d.pause_ms = 700;
    d.find_ms = 1000;
    w.finds = w.scans = 0;
    w.stays = 0;
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_OK);
    run(&w, 2700);
    CHECK(w.discovered == 1);
    run(&w, 500);
    CHECK(w.discovered == 2 && !w.scans && w.finds >= 16 && w.finds <= 20);
    CHECK(!w.stays);

    /* The station does not let it search. The find phase ends all the same;
     * the scan is wanted once in any case. */
    d.rounds = 1;
    d.frequencies[0] = 2412;
    d.frequency_count = 1;
    w.finds = 0;
    w.refuse_search = 1;
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_OK);
    run(&w, 3000);
    CHECK(w.discovered == 2 && w.p2p.discovery.scan_phase);
    w.refuse_search = 0;
    run(&w, 700);
    CHECK(w.discovered == 3 && w.scans == 1 && !w.finds);
    d.frequency_count = 0;
    w.refuse_search = 1;
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_OK);
    run(&w, 1600);
    CHECK(w.discovered == 4 && !w.aborted);
    w.refuse_search = 0;

    /* The firmware refuses to stay: the searches go on. */
    w.refuse_stay = 1;
    d.listen = 1;
    w.finds = 0;
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_OK);
    run(&w, 1500);
    CHECK(w.discovered == 5 && w.finds >= 4 && !w.report.there);
    CHECK(w.report.event == AIC_P2P_STAY_REFUSED && w.report.status == 1 &&
          w.report.purpose == AIC_P2P_FOR_DISCOVERY);
    w.refuse_stay = 0;

    /* Endless rounds begin with the find phase again. */
    d.rounds = 0;
    d.frequencies[0] = 2412;
    d.frequency_count = 1;
    d.pause_ms = 10;
    w.finds = w.scans = 0;
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_OK);
    run(&w, 10000);
    CHECK(w.scans >= 5 && w.finds >= 3 * w.scans && w.discovered == 5);
    CHECK(aic_p2p_abort_discovery(&w.p2p) == AIC_P2P_OK && w.discovered == 6);
    before = w.searches;
    run(&w, 2000);
    CHECK(w.searches == before);
    finish(&w);
}

/* What the firmware may do differently from what is expected. */
static void test_stay(void)
{
    static const uint8_t ies[] = {221, 4, 0x50, 0x6f, 0x9a, 9};
    world w;
    uint8_t f[300];
    size_t n = probe(f, NULL, "DIRECT-");

    /* A context of its own for the stay. */
    create_ready(&w);
    w.context = 5;
    CHECK(aic_p2p_set_availability(&w.p2p, 1000, 500) == AIC_P2P_OK);
    run(&w, 100);
    CHECK(w.p2p.stay.state == AIC_STAY_ON && w.report.context == 5);
    aic_p2p_on_frame(&w.p2p, 2437, f, n);
    CHECK(!w.probes && w.p2p.stay.report.mute == 1);
    CHECK(aic_p2p_set_ies(&w.p2p, ies, sizeof(ies)) == AIC_P2P_OK);
    memcpy(f + n, "\x01\x09\x03\x04", 4); /* a check sum, or damage */
    aic_p2p_on_frame(&w.p2p, 2437, f, n + 4);
    CHECK(w.probes == 1);
    w.refuse_frame = 1;
    aic_p2p_on_frame(&w.p2p, 2437, f, n);
    w.refuse_frame = 0;
    CHECK(w.p2p.stay.report.not_taken == 1 && w.probes == 1);
    CHECK(aic_p2p_set_availability(&w.p2p, 0, 0) == AIC_P2P_OK);
    run(&w, 20);
    CHECK(w.report.event == AIC_P2P_STAY_CANCELLED && w.report.on_ms < 150);
    CHECK(w.report.probes == 3 && !w.remaining);

    /* No message says that the radio is there, but a frame shows it. */
    w.no_switch = 1;
    CHECK(aic_p2p_set_availability(&w.p2p, 1000, 500) == AIC_P2P_OK);
    run(&w, 100);
    CHECK(w.p2p.stay.state == AIC_STAY_SWITCHING && w.remaining);
    aic_p2p_on_frame(&w.p2p, 5180, f, n); /* from the station's channel */
    CHECK(w.p2p.stay.state == AIC_STAY_SWITCHING && w.probes == 1);
    w.on_channel = 1;
    aic_p2p_on_frame(&w.p2p, 2437, f, n);
    CHECK(w.p2p.stay.state == AIC_STAY_ON && w.probes == 2);
    CHECK(w.report.implied && w.report.event == AIC_P2P_STAY_BEGINS);
    run(&w, 500);
    CHECK(w.report.event == AIC_P2P_STAY_ENDED && w.report.outside == 0);
    run(&w, 600);
    CHECK(w.p2p.stay.report.outside == 1); /* that of channel 36 */
    run(&w, 400);
    CHECK(w.report.event == AIC_P2P_STAY_ENDED && !w.report.there);
    CHECK(w.over >= 3);
    /* Nor that it is over. */
    w.no_expiry = 1;
    run(&w, 2500);
    CHECK(w.report.event == AIC_P2P_STAY_FORGOTTEN);
    CHECK(!w.report.outside);
    w.no_switch = 0;
    for (n = 0; n < 3000 && w.p2p.stay.state != AIC_STAY_ON; n++)
        run(&w, 1);
    aic_p2p_on_bus_error(&w.p2p);
    CHECK(w.failed && w.begun == w.over && w.report.there &&
          w.report.event == AIC_P2P_STAY_LOST);
}

static void test_look(void)
{
    static const uint8_t wsc[] = {221, 5, 0, 0x50, 0xf2, 4, 0x10};
    static const uint8_t cut[] = {221, 6, 0x50, 0x6f, 0x9a, 9, 2, 2};
    aic_p2p_info ours, back;
    uint8_t in[600], out[600], scratch[600];
    uint8_t *copy;
    size_t n, k;
    unsigned i;

    CHECK(!aic_p2p_look(NULL, 0));
    CHECK(aic_p2p_look(cut, sizeof(cut)) ==
          (AIC_P2P_HAS_P2P | AIC_P2P_HAS_DAMAGE));
    n = probe(in, own, "DIRECT-");
    CHECK(aic_p2p_look(in + 24, n - 24) ==
          (AIC_P2P_HAS_NAME | AIC_P2P_HAS_P2P | AIC_P2P_HAS_CAPABILITY |
           AIC_P2P_HAS_DEVICE));
    n = probe(in, NULL, "DIRECT-ab");
    CHECK(aic_p2p_look(in + 24, n - 24) ==
          (AIC_P2P_HAS_P2P | AIC_P2P_HAS_CAPABILITY));
    CHECK(aic_p2p_look(in + 24, n - 25) & AIC_P2P_HAS_DAMAGE);

    /* The system brings WSC only, everything, or half of it. */
    memset(&ours, 0, sizeof(ours));
    ours.present = 1u << AIC_P2P_CAPABILITY | 1u << AIC_P2P_LISTEN_CHANNEL;
    ours.device_capability = 4;
    ours.listen.operating_class = 81;
    ours.listen.number = 6;
    n = aic_p2p_complete(out, sizeof(out), wsc, sizeof(wsc), &ours);
    CHECK(n > sizeof(wsc) && !memcmp(out, wsc, sizeof(wsc)));
    CHECK(aic_p2p_look(out, n) ==
          (AIC_P2P_HAS_WSC | AIC_P2P_HAS_P2P | AIC_P2P_HAS_CAPABILITY |
           AIC_P2P_HAS_LISTEN));
    CHECK(aic_p2p_complete(out, sizeof(out), out, n, &ours) == n);
    CHECK(aic_p2p_complete(out, n - 1, wsc, sizeof(wsc), &ours) == 0);
    CHECK(aic_p2p_complete(out, 3, wsc, sizeof(wsc), &ours) == 0);
    n = probe(in, NULL, "DIRECT-");
    k = aic_p2p_complete(out, sizeof(out), in + 24, n - 24, &ours);
    CHECK(k == n - 24 + 6 + 8);
    CHECK(aic_p2p_get_elements(&back, out, k, scratch, sizeof(scratch)));
    CHECK(back.present == ours.present && back.listen.number == 6);
    CHECK(!back.device_capability); /* theirs stays */
    CHECK(aic_p2p_complete(out, sizeof(out), in + 24, n - 25, &ours) == 0);

    /* An attribute across two elements: the look and the reader agree. */
    full(&ours);
    n = aic_p2p_put_elements(in, sizeof(in), &ours);
    CHECK(n > 257);
    CHECK(aic_p2p_look(in, n) ==
          (AIC_P2P_HAS_P2P | AIC_P2P_HAS_CAPABILITY | AIC_P2P_HAS_LISTEN |
           AIC_P2P_HAS_DEVICE));
    for (i = 0; i < 100000; i++) {
        k = rnd() % (n + 1);
        copy = malloc(k ? k : 1);
        memcpy(copy, in, k);
        for (unsigned j = rnd() % 4; j && k; j--)
            copy[rnd() % k] = (uint8_t)rnd();
        if (aic_p2p_get_elements(&back, copy, k, scratch, sizeof(scratch)))
            CHECK((aic_p2p_look(copy, k) &
                   (AIC_P2P_HAS_P2P | AIC_P2P_HAS_DAMAGE)) == AIC_P2P_HAS_P2P);
        else
            aic_p2p_look(copy, k);
        free(copy);
    }
}

/*
 * A device as wpa_supplicant makes it: it asks on channels 1, 6 and 11, then
 * listens on channel 1 for one to three times 100 TU. Returns whether anybody
 * has heard the other. A model of times only: every frame is heard.
 */
static int meets(uint32_t find_ms, size_t channels, int *asked, int *answered)
{
    world w;
    aic_p2p_discovery d;
    uint32_t phase, listen, t = 0, length;
    unsigned i;

    create_ready(&w);
    w.visit_ms = 125; /* of the board: 4.75 s for 38 channels */
    memset(&d, 0, sizeof(d));
    d.frequencies[0] = 2412;
    for (i = 1; i < channels; i++)
        d.frequencies[i] = 5180; /* somewhere else */
    d.frequency_count = channels;
    d.rounds = 1;
    d.listen = 1;
    d.find_ms = find_ms;
    *asked = *answered = 0;
    CHECK(aic_p2p_discover(&w.p2p, &d) == AIC_P2P_OK);
    phase = rnd() % 700;
    listen = 102 * (1 + rnd() % 3);
    length = 0;
    while (!w.discovered && t++ < 20000) {
        run(&w, 1);
        if (++phase >= 400 + listen) {
            phase = 0;
            listen = 102 * (1 + rnd() % 3);
        }
        if (phase == 130 && w.on_channel) /* its request on channel 6 */
            *asked = 1;
        if (w.searching && (w.now - w.search_start) % w.visit_ms == 1) {
            length = (w.now - w.search_start) / w.visit_ms;
            if (length < w.list_count && w.list[length] == 2412 &&
                phase >= 400)
                *answered = 1;
        }
    }
    CHECK(w.discovered == 1);
    return *asked || *answered;
}

static void test_meeting(void)
{
    unsigned i, before = 0, after = 0, by_us = 0, by_them = 0;
    int asked, answered;

    for (i = 0; i < 1000; i++) {
        before += (unsigned)meets(0, 38, &asked, &answered);
        after += (unsigned)meets(5000, 38, &asked, &answered);
        by_us += (unsigned)answered;
        by_them += (unsigned)asked;
    }
    printf("model: 1000 searches meet %u times without the find phase; with "
           "it %u, we see them %u, they see us %u\n", before, after, by_us,
           by_them);
    CHECK(before < 700 && after > 980 && by_us > 900 && by_them > 900);
}

static void test_failures(void)
{
    world w;
    static const uint8_t bad[2] = {1, 0};

    /* The firmware does not answer. */
    create_ready(&w);
    w.silent = 1;
    CHECK(!aic_p2p_send(&w.p2p, 2412, other, body, sizeof(body), 9000, 0));
    run(&w, 5000);
    CHECK(w.failed == 1 && w.reason == AIC_P2P_FAIL_TIMEOUT && w.sent == 1 &&
          w.result == AIC_P2P_ABORTED && !w.timer_on);
    CHECK(aic_p2p_send(&w.p2p, 2412, other, body, sizeof(body), 1, 0) ==
          AIC_P2P_E_DEAD);
    CHECK(aic_p2p_stop(&w.p2p) == AIC_P2P_E_DEAD);
    /* The bus refuses. */
    create_ready(&w);
    w.refuse_send = 1;
    CHECK(!aic_p2p_send(&w.p2p, 2412, other, body, sizeof(body), 9000, 0));
    CHECK(w.failed == 1 && w.reason == AIC_P2P_FAIL_SEND && w.sent == 1);
    create_ready(&w);
    aic_p2p_on_bus_error(&w.p2p);
    aic_p2p_on_bus_error(&w.p2p);
    CHECK(w.failed == 1 && w.reason == AIC_P2P_FAIL_BUS);
    /* The interface is refused; a second try works. */
    create(&w, AIC_ABI_PCIE);
    CHECK(aic_p2p_start(&w.p2p) == AIC_P2P_OK);
    w.pending = 0;
    event(&w, AIC_MM_ADD_IF_REQ + 1, bad, 2);
    CHECK(w.started == 1 && !w.start_ok && w.p2p.state == AIC_P2P_STOPPED);
    CHECK(aic_p2p_start(&w.p2p) == AIC_P2P_OK);
    run(&w, 10);
    CHECK(w.start_ok);
    finish(&w);
    /* Stopped while it starts. */
    create(&w, AIC_ABI_SDIO);
    CHECK(aic_p2p_start(&w.p2p) == AIC_P2P_OK);
    CHECK(aic_p2p_stop(&w.p2p) == AIC_P2P_OK);
    CHECK(aic_p2p_stop(&w.p2p) == AIC_P2P_E_STATE);
    run(&w, 20);
    CHECK(!w.started && w.stopped == 1 && !w.pending);
    /* The radio never gets there. */
    create_ready(&w);
    w.no_switch = 1;
    CHECK(!aic_p2p_send(&w.p2p, 2412, other, body, sizeof(body), 700, 0));
    run(&w, 2500);
    CHECK(w.sent == 1 && w.result == AIC_P2P_NOT_SENT && !w.frames);
    finish(&w);
}

/* Random operations, frames and messages; the invariants are in the model. */
static void test_random(void)
{
    static const uint16_t ids[] = {
        AIC_MM_CHANNEL_SWITCH_IND, AIC_MM_REMAIN_ON_CHANNEL_EXP_IND,
        AIC_MM_P2P_NOA_UPD_IND, AIC_MM_REMAIN_ON_CHANNEL_CFM};
    static const uint16_t frequencies[] = {2412, 2437, 2462, 5180};
    unsigned round, i;

    for (round = 0; round < 300; round++) {
        world w;
        aic_p2p_discovery d;
        int jobs = 0, discoveries = 0;

        create_ready(&w);
        CHECK(!aic_p2p_set_ies(&w.p2p, (const uint8_t *)"\xdd\x01\x00", 3));
        w.no_expiry = round % 7 == 6;
        for (i = 0; i < 200; i++) {
            uint8_t f[300];
            size_t n;

            w.peer_frequency = frequencies[rnd() % 4];
            w.deaf = rnd() % 4;
            w.refuse_stay = rnd() % 8 == 0;
            w.refuse_frame = rnd() % 8 == 0;
            w.refuse_search = rnd() % 8 == 0;
            switch (rnd() % 8) {
            case 0:
            case 1:
                jobs += aic_p2p_send(&w.p2p, frequencies[rnd() % 4], other,
                                     body, sizeof(body), rnd() % 900,
                                     rnd() % 300) == AIC_P2P_OK;
                break;
            case 2:
                memset(&d, 0, sizeof(d));
                d.frequencies[0] = 2412;
                d.frequency_count = 1;
                d.rounds = rnd() % 4;
                d.pause_ms = rnd() % 200;
                d.listen = rnd() & 1;
                d.find_ms = rnd() & 1 ? rnd() % 1500 : 0;
                d.frequency_count = !d.find_ms || rnd() & 1;
                discoveries += aic_p2p_discover(&w.p2p, &d) == AIC_P2P_OK;
                break;
            case 3:
                aic_p2p_abort_discovery(&w.p2p);
                break;
            case 4:
                aic_p2p_set_availability(&w.p2p, 400, rnd() % 400);
                break;
            case 5: {
                uint8_t *copy;
                unsigned k;

                n = probe(f, NULL, "DIRECT-");
                for (k = rnd() % 5; k; k--)
                    f[rnd() % n] = (uint8_t)rnd();
                n = rnd() % (n + 1);
                copy = malloc(n ? n : 1);
                memcpy(copy, f, n);
                aic_p2p_on_frame(&w.p2p, w.on_channel ? w.frequency : 5745,
                                 copy, n);
                aic_p2p_on_sent(&w.p2p, rnd() % 1024 << 8 | 2, rnd() & 1);
                free(copy);
                break;
            }
            default: { /* nothing that would confirm or change the radio */
                uint8_t p[16];
                unsigned k;
                uint16_t id = ids[rnd() % 4];

                for (k = 0; k < 16; k++)
                    p[k] = (uint8_t)rnd();
                if (id == AIC_MM_REMAIN_ON_CHANNEL_CFM && w.pending)
                    break;
                event(&w, id, p,
                      id == AIC_MM_P2P_NOA_UPD_IND ||
                              id == AIC_MM_REMAIN_ON_CHANNEL_CFM
                          ? rnd() % 17 : rnd() % 2);
                aic_p2p_on_sent(&w.p2p, w.flying ? 0 : rnd(), 1);
                break;
            }
            }
            run(&w, rnd() % 200);
            CHECK(!w.failed);
        }
        finish(&w);
        CHECK(w.sent == jobs && w.discovered == discoveries);
    }
}

int main(void)
{
    test_elements();
    test_share();
    test_share_random();
    test_action();
    test_discovery();
    test_find();
    test_stay();
    test_look();
    test_meeting();
    test_failures();
    test_random();
    printf("Wi-Fi Direct: %lu checks passed\n", checks);
    return 0;
}
#endif
