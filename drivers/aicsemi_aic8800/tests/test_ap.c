/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * core/aic_ap.c between a synthetic firmware, which checks every request
 * against its own state, and a synthetic operating system, which checks that
 * all reports come in pairs. Time is a counter; nothing here waits.
 */
#include "../core/aic_ap.h"
#include "../core/aic_data.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* One for each thread: see AIC_AP_THREADS at the end. */
static _Thread_local unsigned long checks;
#define CHECK(c)                                                             \
    do {                                                                     \
        checks++;                                                            \
        if (!(c)) {                                                          \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);          \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

static _Thread_local uint32_t seed = 1;
static uint32_t rnd(uint32_t n)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed % n;
}

#ifdef AIC_VENDOR_ABI
/* ----------------------------------------------- the vendor's messages --- */

size_t vendor_interface(uint8_t *out, const uint8_t *mac, int ap, int p2p);
size_t vendor_beacon(uint8_t *out, int vif, const uint8_t *beacon, int length);
size_t vendor_start(uint8_t *out, const uint8_t *rates, int count, int freq,
                    int band, int power, int center, int width, int length,
                    int tim, int interval, int flags, int vif);
size_t vendor_stop(uint8_t *out, int vif);
size_t vendor_change(uint8_t *out, int vif, int length, int tim, int csa,
                     int extended);
size_t vendor_edca(uint8_t *out, int vif, int queue, unsigned value);
size_t vendor_peer(uint8_t *out, const uint8_t *mac, const uint8_t *rates,
                   int count, const uint8_t *ht, const uint8_t *vht,
                   int flags, int aid, int queues, int period, int opmode,
                   int vif);
size_t vendor_peer_delete(uint8_t *out, int station);
size_t vendor_start_confirm(uint8_t *out);
size_t vendor_peer_confirm(uint8_t *out);
size_t vendor_lost(uint8_t *out);
size_t vendor_absent(uint8_t *out);
extern const int vendor_ids[21];

static uint8_t ours[1024], theirs[1024];
#define EQUAL(a, b)                                                          \
    do {                                                                     \
        memset(ours, 0xaa, sizeof(ours));                                    \
        const size_t a_ = (a), b_ = (b);                                     \
        CHECK(a_ && a_ == b_);                                               \
        CHECK(!memcmp(ours, theirs, a_));                                    \
    } while (0)
#define OUT ours, sizeof(ours)

int main(void)
{
    static const int ids[21] = {
        AIC_MM_SET_EDCA_REQ, AIC_MM_SET_EDCA_CFM, AIC_MM_BCN_CHANGE_REQ,
        AIC_MM_BCN_CHANGE_CFM, AIC_MM_APM_STALOSS_IND, AIC_ME_STA_ADD_REQ,
        AIC_ME_STA_ADD_CFM, AIC_ME_STA_DEL_REQ, AIC_ME_STA_DEL_CFM,
        AIC_APM_START_REQ, AIC_APM_START_CFM, AIC_APM_STOP_REQ,
        AIC_APM_STOP_CFM, AIC_APM_SET_BEACON_IE_REQ,
        AIC_APM_SET_BEACON_IE_CFM, AIC_MM_P2P_VIF_PS_CHANGE_IND,
        AIC_PEER_QOS, AIC_PEER_HT, AIC_PEER_VHT, AIC_PEER_MFP,
        AIC_PEER_OPMODE};
    const aic_abi abi = AIC_VENDOR_ABI;
    uint8_t bytes[512], a, b, c;

    for (int i = 0; i < 21; i++)
        CHECK(ids[i] == vendor_ids[i]);
    for (int round = 0; round < 2000; round++) {
        const uint8_t vif = (uint8_t)rnd(4);
        aic_ap_start_request s = {0};
        aic_peer_request p = {0};

        for (size_t i = 0; i < sizeof(bytes); i++)
            bytes[i] = (uint8_t)rnd(256);
        for (int role = AIC_ROLE_STATION; role <= AIC_ROLE_P2P_GO; role++)
            EQUAL(aic_put_interface(OUT, bytes, (aic_role)role),
                  vendor_interface(theirs, bytes, role >= AIC_ROLE_AP,
                                   role == AIC_ROLE_P2P_CLIENT ||
                                       role == AIC_ROLE_P2P_GO));
        const size_t length = 36 + rnd((uint32_t)aic_beacon_limit(abi) - 35);
        EQUAL(aic_put_beacon(OUT, abi, vif, bytes, length),
              vendor_beacon(theirs, vif, bytes, (int)length));

        static const uint8_t offsets[AIC_CSA_COUNTERS] = {77, 80};
        s.vif = vif;
        s.rate_count = (uint8_t)rnd(AIC_RATES_MAX + 1);
        memcpy(s.rates, bytes, s.rate_count);
        s.channel.frequency = (uint16_t)(2412 + rnd(3000));
        s.channel.band = (uint8_t)rnd(2);
        s.channel.max_power = (int8_t)rnd(30);
        s.center1 = (uint16_t)rnd(6000);
        s.width = (uint8_t)rnd(3);
        s.beacon_length = (uint16_t)length;
        s.tim_offset = (uint16_t)rnd((uint32_t)length - 6);
        s.beacon_interval = (uint16_t)rnd(1000);
        s.flags = rnd(16);
        EQUAL(aic_put_ap_start(OUT, &s),
              vendor_start(theirs, s.rates, s.rate_count, s.channel.frequency,
                           s.channel.band, s.channel.max_power, s.center1,
                           s.width, s.beacon_length, s.tim_offset,
                           s.beacon_interval, (int)s.flags, vif));
        EQUAL(aic_put_ap_stop(OUT, vif), vendor_stop(theirs, vif));
        EQUAL(aic_put_beacon_change(OUT, vif, s.beacon_length, s.tim_offset,
                                    length > 80 ? offsets : NULL),
              vendor_change(theirs, vif, s.beacon_length, s.tim_offset,
                            length > 80 ? 77 : 0, length > 80 ? 80 : 0));
        const uint32_t aifs = rnd(16), low = rnd(16), txop = rnd(65536);
        const uint32_t high = low + rnd(16 - low), queue = rnd(4);
        EQUAL(aic_put_edca(OUT, vif, (uint8_t)queue, (uint8_t)aifs,
                           (uint8_t)low, (uint8_t)high, (uint16_t)txop),
              vendor_edca(theirs, vif, (int)queue,
                          aifs | low << 4 | high << 8 | txop << 12));

        memcpy(p.mac, bytes, 6);
        p.rate_count = s.rate_count;
        memcpy(p.rates, s.rates, sizeof(p.rates));
        memcpy(p.ht, bytes + 20, sizeof(p.ht));
        memcpy(p.vht, bytes + 60, sizeof(p.vht));
        p.flags = AIC_PEER_HT | AIC_PEER_VHT | AIC_PEER_OPMODE | rnd(2);
        p.aid = (uint16_t)rnd(2008);
        p.uapsd_queues = (uint8_t)rnd(16);
        p.max_service_period = (uint8_t)rnd(4);
        p.opmode = (uint8_t)rnd(256);
        p.vif = vif;
        EQUAL(aic_put_peer_add(OUT, &p),
              vendor_peer(theirs, p.mac, p.rates, p.rate_count, p.ht, p.vht,
                          (int)p.flags, p.aid, p.uapsd_queues,
                          p.max_service_period, p.opmode, vif));
        EQUAL(aic_put_peer_delete(OUT, (uint8_t)(round % AIC_STATION_MAX)),
              vendor_peer_delete(theirs, round % AIC_STATION_MAX));
    }
    CHECK(aic_get_ap_start(theirs, vendor_start_confirm(theirs), &a, &b, &c));
    CHECK(!a && b == 2 && c == 33);
    CHECK(aic_get_peer_add(theirs, vendor_peer_confirm(theirs), &a, &b, &c));
    CHECK(!a && b == 7 && c == 1);
    CHECK(aic_get_peer_lost(theirs, vendor_lost(theirs), &a, &b));
    CHECK(a == 3 && b == 9);
    CHECK(vendor_absent(theirs) == 2 && theirs[0] == 2 && theirs[1] == 1);
    printf("access point messages, %s: %lu checks passed\n",
           abi == AIC_ABI_USB ? "USB" : abi == AIC_ABI_SDIO ? "SDIO" :
           abi == AIC_ABI_PCIE ? "PCIe" : "PCIe D80X2", checks);
    return 0;
}

#else
/* ------------------------------------------------------- the other side --- */

enum { MACS = 24, FRAME = 1024, VIF = 2, CONTEXT = 1, GROUP = 34 };
enum { T_UNKNOWN = 0, T_ADDED };

typedef struct {
    int used;
    uint8_t mac[6];
    int keys;
    int port;
    int waits; /* the beacon says so: bit 0 normal, bit 1 U-APSD */
    int mfp;
} fw_station;

typedef struct {
    aic_ap ap;
    uint32_t now, timer; /* 0: no timer */

    /* Firmware */
    int vif, on_air, beacon, outstanding, edca;
    uint16_t id, confirm;
    uint8_t request[AIC_REQUEST_MAX];
    size_t request_length;
    fw_station stations[AIC_STATION_MAX];
    int group_keys;
    uint8_t beacon_bytes[512];
    size_t beacon_length;
    int refuse;      /* the bus takes no request */
    uint32_t listen; /* interval in the association requests */
    int status;      /* of the next confirmation that has one */
    int requests, changes, traffics, last_csa, last_extended, last_tim;
    int plain_owed; /* a move has ended: next a beacon without counts */
    int cut_info; /* the next answer about a station is too short */
    uint8_t last_traffic[4];

    /* Air */
    uint8_t frame[FRAME];
    size_t length;
    uint32_t token;
    uint8_t station, no_cck, robust;
    int frames, refuse_frames;
    int chosen, choices; /* see os_choose */

    /* Operating system */
    int started, start_status, stopped, failed, fail_reason;
    int present[AIC_STATION_MAX], group;
    int asked[MACS], linked[MACS], done[MACS];
    int asks, dones, lefts, left_reason, left_local, done_ok, done_status;
    int keys_done, keys_ok, key_index;
    int asking, queries, infos, known_infos, info_station;
    aic_station_info info;
    int moves, move_ok, actions, slept, woke, released, release_uapsd, on;
    int done_sae, done_mfp, shielded; /* the last: encrypted frames */
    int saes, sae_ends, sae_transaction;
    int sae_open[MACS]; /* 1: commit, 2: confirm has come up */
    uint8_t sae_body[FRAME];
    size_t sae_length;
    uint32_t signed_token, signed_at; /* of the last signed farewell */
    size_t done_response;
    uint8_t request_frame[FRAME];
} world;

/* Everything that has gone to the firmware and on the air, in order. */
static _Thread_local uint64_t trail = 14695981039346656037u; /* FNV-1a */
#define UNCHANGED 0x97361c47c4c3718au

/* The frames with their descriptors, as they leave the driver. The number is
 * that of the data path when it still refused every frame to the entry of the
 * group; those are counted instead. */
static _Thread_local uint64_t leaving = 14695981039346656037u;
static _Thread_local unsigned long to_everybody;
#define LEAVING_UNCHANGED 0x595982e81c0ddb37u

static uint64_t sum(uint64_t value, const uint8_t *p, size_t length)
{
    for (; length; length--)
        value = (value ^ *p++) * 1099511628211u;
    return value;
}

static void record(uint32_t kind, const uint8_t *p, size_t length)
{
    size_t i;

    for (i = 0; i < 4; i++)
        trail = (trail ^ (kind >> 8 * i & 0xff)) * 1099511628211u;
    for (i = 0; i < length; i++)
        trail = (trail ^ p[i]) * 1099511628211u;
}

static const uint8_t own[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t all[6] = {255, 255, 255, 255, 255, 255};

static void mac_of(int n, uint8_t mac[6])
{
    memcpy(mac, own, 6);
    mac[0] = 0x0a;
    mac[5] = (uint8_t)n;
}

static int number_of(const uint8_t *mac)
{
    uint8_t want[6];

    CHECK(mac && mac[5] < MACS);
    mac_of(mac[5], want);
    CHECK(!memcmp(mac, want, 6));
    return mac[5];
}

static uint32_t get16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }

/* What a beacon or a response has to look like. */
static const uint8_t *element(const uint8_t *p, size_t length, int id)
{
    const uint8_t *found = NULL;

    while (length) {
        CHECK(length >= 2 && p[1] + 2u <= length);
        if (p[0] == id && !found)
            found = p;
        length -= p[1] + 2u;
        p += p[1] + 2u;
    }
    return found;
}

/* The firmware finds both counts of a channel switch where they are. */
static void check_counts(const world *w)
{
    const uint8_t *body = w->beacon_bytes + 36;
    const uint8_t *e = element(body, w->beacon_length - 36, 37);

    CHECK(w->last_csa == (e ? e + 4 - w->beacon_bytes : 0));
    e = element(body, w->beacon_length - 36, 60);
    CHECK(w->last_extended == (e ? e + 5 - w->beacon_bytes : 0));
    CHECK(!w->last_csa == !w->last_extended);
    CHECK(!w->last_csa || w->beacon_bytes[w->last_csa] ==
                              w->beacon_bytes[w->last_extended]);
}

static int fw_send(void *owner, uint16_t id, uint16_t confirm,
                   const uint8_t *p, size_t length)
{
    world *w = owner;
    fw_station *s;

    CHECK(!w->outstanding && confirm == id + 1);
    CHECK(p && length && length <= AIC_REQUEST_MAX);
    if (w->refuse)
        return 0;
    w->requests++;
    record(id, p, length);
    w->outstanding = 1;
    w->id = id;
    w->confirm = confirm;
    w->request_length = length;
    memcpy(w->request, p, length);
    switch (id) {
    case AIC_MM_ADD_IF_REQ:
        CHECK(!w->vif && p[0] == 2 && !memcmp(p + 2, own, 6));
        CHECK(p[8] == w->ap.config.group_owner);
        break;
    case AIC_APM_SET_BEACON_IE_REQ:
        CHECK(w->vif && p[0] == VIF);
        w->beacon = 1;
        w->beacon_length = get16(p + 2);
        CHECK(length == aic_beacon_limit(w->ap.config.abi) + 4 &&
              w->beacon_length <= length - 4);
        memcpy(w->beacon_bytes, p + 4, w->beacon_length);
        element(p + 4 + 36, w->beacon_length - 36, 0);
        break;
    case AIC_APM_START_REQ:
        w->plain_owed = 0; /* a new beacon */
        CHECK(w->vif && w->beacon && !w->on_air && p[51] == VIF);
        CHECK(get16(p + 36) == w->beacon_length);
        CHECK(w->beacon_bytes[get16(p + 38)] == 5);
        CHECK(p[0] == (w->ap.config.channel.channel.band ||
                       !w->ap.config.allow_cck ? 3 : 4));
        for (int i = 1; i <= p[0]; i++)
            CHECK(p[i] & 0x80);
        break;
    case AIC_MM_SET_EDCA_REQ:
        CHECK(w->on_air && p[6] == VIF && p[5] == w->edca);
        w->edca++;
        break;
    case AIC_MM_BCN_CHANGE_REQ:
        CHECK(w->on_air && p[9] == VIF);
        CHECK(get16(p + 4) == w->beacon_length);
        CHECK(w->beacon_bytes[get16(p + 6)] == 5);
        CHECK(!w->plain_owed || (!p[10] && !p[11]));
        w->plain_owed = 0;
        w->last_csa = p[10];
        w->last_extended = p[11];
        check_counts(w);
        w->changes++;
        break;
    case AIC_ME_STA_ADD_REQ:
        CHECK(w->on_air && p[129] == VIF && get16(p + 124) >= 1 &&
              get16(p + 124) <= AIC_AP_STATIONS);
        number_of(p);
        for (int i = 0; i < AIC_STATION_MAX; i++)
            CHECK(!w->stations[i].used || memcmp(w->stations[i].mac, p, 6));
        break;
    case AIC_ME_STA_DEL_REQ:
        CHECK(p[0] < AIC_STATION_MAX && w->stations[p[0]].used);
        CHECK(!w->stations[p[0]].keys && !p[1]);
        CHECK(!w->stations[p[0]].waits);
        break;
    case AIC_MM_KEY_ADD_REQ:
        CHECK(p[43] == (p[1] != AIC_STATION_GROUP) && p[41] == VIF);
        CHECK(p[1] == AIC_STATION_GROUP ? p[0] : !p[0]);
        break;
    case AIC_MM_KEY_DEL_REQ:
        CHECK(p[0] < 104 || !w->signed_token ||
              w->now - w->signed_at >= AIC_AP_GOODBYE_MS);
        CHECK(p[0] >= 100 ? w->group_keys > 0
                          : w->stations[p[0]].used && w->stations[p[0]].keys);
        break;
    case AIC_ME_SET_CONTROL_PORT_REQ:
        s = &w->stations[p[0]];
        CHECK(p[0] < AIC_STATION_MAX && s->used && s->port != p[1]);
        CHECK(!p[1] || !w->ap.config.protect || s->keys);
        break;
    case AIC_ME_TRAFFIC_IND_REQ:
        CHECK(p[0] == GROUP || w->stations[p[0]].used);
        memcpy(w->last_traffic, p, 3);
        if (p[0] != GROUP) {
            CHECK(!!(w->stations[p[0]].waits & 1 << p[2]) != p[1]);
            w->stations[p[0]].waits ^= 1 << p[2];
        }
        w->traffics++;
        break;
    case AIC_APM_STOP_REQ:
        CHECK(w->on_air && p[0] == VIF && !w->group_keys);
        for (int i = 0; i < AIC_STATION_MAX; i++)
            CHECK(!w->stations[i].used);
        break;
    case AIC_MM_REMOVE_IF_REQ:
        CHECK(w->vif && !w->on_air && p[0] == VIF);
        break;
    case AIC_MM_GET_STA_INFO_REQ:
        CHECK(w->on_air && p[0] < AIC_STATION_MAX && w->stations[p[0]].used);
        CHECK(w->ap.config.station_marker
                  ? length == 4 && !memcmp(p + 1, "sta", 3)
                  : length == 1);
        break;
    default:
        CHECK(!"an unknown request");
    }
    return 1;
}

static uint32_t os_now(void *owner) { return ((world *)owner)->now; }

static void os_timer(void *owner, uint32_t delay)
{
    world *w = owner;

    CHECK(delay < 700000);
    w->timer = delay;
}

static int os_frame(void *owner, const aic_ap_frame *f)
{
    world *w = owner;

    CHECK(f->vif == VIF && f->length >= 26 && f->length <= FRAME);
    CHECK(!(f->frame[0] & 0x0f) && !memcmp(f->frame + 10, own, 6) &&
          !memcmp(f->frame + 16, own, 6));
    CHECK(f->no_cck == (w->ap.config.channel.channel.band == AIC_BAND_2G4 &&
                        !w->ap.config.allow_cck));
    CHECK(f->station == AIC_STA_NONE || f->station == GROUP ||
          (f->station < AIC_STATION_MAX && w->stations[f->station].used));
    /* A farewell to somebody who has a key for it has to be encrypted. */
    if (f->station == AIC_STA_NONE)
        CHECK(!f->robust);
    else if (f->station == GROUP)
        CHECK(f->robust == !!(w->group_keys & 0x30));
    else
        CHECK(f->robust == (w->stations[f->station].mfp &&
                            w->stations[f->station].keys));
    CHECK(!f->robust || w->ap.config.protect >= AIC_AP_TRANSITION);
    {
        /* What the data path makes of it. */
        const aic_tx_route route = {.access_point = 1, .vif = f->vif,
                                    .station = f->station,
                                    .station_limit = AIC_REMOTE_STA};
        const int flags = (f->robust ? AIC_TXD_MGMT_ROBUST : 0) |
                          (f->no_cck ? AIC_TXD_MGMT_NO_CCK : 0);
        uint8_t prefix[64];
        aic_tx_plan plan;
        const int result = (int)aic_tx_prepare_mgmt(
            aic_tx_layout_get(AIC_TX_USB), f->frame, f->length, f->length,
            &route, (uint16_t)flags, 1, prefix, sizeof(prefix), &plan);

        if (f->station == GROUP) {
            /* The data path once refused these: deauthentication of all. */
            CHECK(f->frame[0] == 0xc0 && f->length == 26 &&
                  !memcmp(f->frame + 4, all, 6));
            CHECK(result == AIC_TX_OK);
            to_everybody++;
        } else {
            CHECK(result == AIC_TX_OK);
            leaving = sum(leaving, prefix, plan.prefix_length);
            leaving = sum(leaving, f->frame + plan.payload_offset,
                          plan.payload_length);
        }
    }
    if (w->ap.ops->choose_key && f->robust && f->station != GROUP) {
        /* The firmware would take the key of w->chosen. */
        CHECK(w->chosen == f->station && !w->stations[f->station].port);
        CHECK(f->token);
    }
    w->frames++;
    if (w->refuse_frames)
        return 0;
    record(0x10000u | (uint32_t)f->station << 8 | f->no_cck, f->frame,
           f->length);
    memcpy(w->frame, f->frame, f->length);
    w->length = f->length;
    w->station = f->station;
    w->no_cck = f->no_cck;
    w->robust = f->robust;
    w->shielded += f->robust;
    if (f->robust && f->station == GROUP && f->token) {
        w->signed_token = f->token;
        w->signed_at = w->now;
    }
    if (f->token)
        w->token = f->token;
    return 1;
}

/* The firmware takes the key of the station whose frames went through its
 * shared place last. */
static int os_choose(void *owner, uint8_t station, const uint8_t *mac,
                     uint32_t token)
{
    world *w = owner;
    const fw_station *s = &w->stations[station];

    CHECK(token && s->used && s->keys && s->mfp && !s->port);
    CHECK(!memcmp(mac, s->mac, 6));
    w->choices++;
    if (w->refuse_frames)
        return 0;
    w->chosen = station;
    w->token = token;
    return 1;
}
static void os_started(void *owner, int status)
{
    world *w = owner;

    w->started++;
    w->start_status = status;
}
static void os_stopped(void *owner) { ((world *)owner)->stopped++; }
static void os_failed(void *owner, int reason, uint32_t detail)
{
    world *w = owner;

    (void)detail;
    w->failed++;
    w->fail_reason = reason;
}
static void os_peer(void *owner, const aic_ap_peer *p, int present)
{
    world *w = owner;

    CHECK(p->station < AIC_STATION_MAX);
    if (p->group) {
        CHECK(!p->mac && p->station == GROUP && w->group != present);
        w->group = present;
        return;
    }
    number_of(p->mac);
    CHECK(w->present[p->station] != present);
    w->present[p->station] = present;
}
static void os_request(void *owner, const uint8_t *mac, int again,
                       const uint8_t *frame, size_t length)
{
    world *w = owner;
    const int n = number_of(mac);

    CHECK(!w->linked[n] && frame && length >= 28);
    CHECK((frame[0] == 0x20) == again);
    w->sae_open[n] = 0;
    w->asked[n] = 1;
    w->asks++;
}
static void os_association(void *owner, const aic_ap_association *a)
{
    world *w = owner;
    const int n = number_of(a->mac);

    CHECK(w->asked[n] == 2 && !w->linked[n]); /* once per decision */
    w->asked[n] = 0;
    w->linked[n] = a->ok;
    w->dones++;
    w->done_ok = a->ok;
    w->done_status = a->status;
    w->done_response = a->response_length;
    w->done_sae = a->sae;
    w->done_mfp = a->mfp;
    CHECK(!a->ok || (!a->status && a->response &&
                     a->station < AIC_STATION_MAX &&
                     w->present[a->station]));
    CHECK(a->beacon_length == w->ap.beacon_length - 24u);
}
static void os_left(void *owner, const uint8_t *mac, uint16_t reason, int local)
{
    world *w = owner;
    const int n = number_of(mac);

    CHECK(w->linked[n]);
    w->linked[n] = 0;
    w->lefts++;
    w->left_reason = reason;
    w->left_local = local;
}
static void os_key(void *owner, const uint8_t *mac, uint8_t index, int ok)
{
    world *w = owner;

    if (mac)
        number_of(mac);
    CHECK(mac ? !index : index >= 1 && index <= 5);
    w->keys_done++;
    w->keys_ok += ok;
    w->key_index = index;
}
static void os_moved(void *owner, int ok)
{
    world *w = owner;

    w->moves++;
    w->plain_owed = w->last_csa != 0;
    w->move_ok = ok;
}
static void os_action(void *owner, const uint8_t *frame, size_t length)
{
    (void)frame;
    CHECK(length >= 24);
    ((world *)owner)->actions++;
}
static void os_doze(void *owner, uint8_t station, int asleep)
{
    world *w = owner;

    CHECK(station == GROUP || w->present[station]);
    if (asleep)
        w->slept++;
    else
        w->woke++;
}
static void os_release(void *owner, uint8_t station, int uapsd, unsigned count)
{
    world *w = owner;

    CHECK(station == GROUP || w->present[station]);
    w->released = (int)count;
    w->release_uapsd = uapsd;
}
static void os_channel(void *owner, int on)
{
    world *w = owner;

    CHECK(w->on != on);
    w->on = on;
}

static void os_info(void *owner, uint8_t station, const aic_station_info *info)
{
    world *w = owner;

    CHECK(w->present[station]); /* its peer(gone) comes later */
    w->infos++;
    CHECK(w->infos == w->queries || w->asking);
    w->info_station = station;
    if (!info)
        return;
    w->known_infos++;
    w->info = *info;
    CHECK(info->ack_succeeded == 256u + station && info->ack_failed == 3);
}
static void os_sae(void *owner, const uint8_t *mac, uint16_t transaction,
                   const uint8_t *body, size_t length)
{
    world *w = owner;
    const int n = number_of(mac);

    CHECK(length >= 6 && length <= AIC_AP_SAE_MAX);
    CHECK(get16(body) == 3 && get16(body + 2) == transaction);
    CHECK(w->sae_open[n] == transaction - 1);
    w->sae_open[n] = transaction;
    w->sae_transaction = transaction;
    memcpy(w->sae_body, body, length);
    w->sae_length = length;
    w->saes++;
}
static void os_sae_ended(void *owner, const uint8_t *mac)
{
    world *w = owner;
    const int n = number_of(mac);

    CHECK(w->sae_open[n]);
    w->sae_open[n] = 0;
    w->sae_ends++;
}
static const aic_ap_ops ops = {
    fw_send, os_now, os_timer, os_frame, NULL, os_started, os_stopped, os_failed,
    os_peer, os_request, os_association, os_left, os_key, os_moved, os_action,
    os_doze, os_release, os_channel, NULL, os_info, os_sae, os_sae_ended};
/* With a firmware that has one place for the key of all stations. */
static const aic_ap_ops choosing = {
    fw_send, os_now, os_timer, os_frame, os_choose, os_started, os_stopped,
    os_failed, os_peer, os_request, os_association, os_left, os_key, os_moved,
    os_action, os_doze, os_release, os_channel, NULL, os_info, os_sae,
    os_sae_ended};
static const aic_ap_ops minimal = {.send = fw_send, .now = os_now,
                                   .set_timer = os_timer,
                                   .send_frame = os_frame};

/* The confirmation of the outstanding request. */
static void answer(world *w)
{
    uint8_t c[32] = {0};
    const uint8_t *p = w->request;
    const uint8_t status = (uint8_t)w->status;
    size_t length = 1;
    int i;

    CHECK(w->outstanding);
    w->outstanding = 0;
    w->status = 0;
    switch (w->id) {
    case AIC_MM_ADD_IF_REQ:
        c[0] = status;
        c[1] = VIF;
        length = 2;
        w->vif = !status;
        break;
    case AIC_APM_START_REQ:
        c[0] = status;
        c[1] = VIF;
        c[2] = CONTEXT;
        c[3] = GROUP;
        length = 4;
        w->on_air = !status;
        w->edca = 0;
        w->on = 1;
        break;
    case AIC_ME_STA_ADD_REQ:
        for (i = (int)rnd(32); w->stations[i].used; i = (i + 1) % 32)
            ;
        c[0] = (uint8_t)i;
        c[1] = status;
        length = 4;
        if (!status) {
            memset(&w->stations[i], 0, sizeof(w->stations[i]));
            w->stations[i].used = 1;
            w->stations[i].mfp = (p[120] & AIC_PEER_MFP) != 0;
            memcpy(w->stations[i].mac, p, 6);
        }
        break;
    case AIC_ME_STA_DEL_REQ:
        w->stations[p[0]].used = 0;
        break;
    case AIC_MM_KEY_ADD_REQ:
        /* key_idx, sta_idx, key, cipher, inst, spp, pairwise */
        c[0] = status;
        if (p[1] == AIC_STATION_GROUP) {
            c[1] = (uint8_t)(100 + p[0]);
            w->group_keys |= status ? 0 : 1 << p[0];
        } else {
            CHECK(w->stations[p[1]].used);
            c[1] = p[1];
            w->stations[p[1]].keys |= !status;
        }
        length = 2;
        break;
    case AIC_MM_KEY_DEL_REQ:
        if (p[0] >= 100)
            w->group_keys &= ~(1 << (p[0] - 100));
        else
            w->stations[p[0]].keys = 0;
        break;
    case AIC_ME_SET_CONTROL_PORT_REQ:
        w->stations[p[0]].port = p[1];
        if (p[1])
            w->chosen = p[0]; /* its first data frames */
        break;
    case AIC_APM_STOP_REQ:
        w->on_air = 0;
        break;
    case AIC_MM_REMOVE_IF_REQ:
        w->vif = 0;
        break;
    case AIC_MM_GET_STA_INFO_REQ:
        c[0] = 7 | 1 << 7;          /* MCS 7, 40 MHz */
        c[1] = 1 << 1 | 2 << 3;     /* short guard interval, HT */
        c[8] = (uint8_t)-50;
        c[20] = 3;
        c[24] = p[0];
        c[25] = 1;
        length = w->cut_info ? 27 : 32;
        w->cut_info = 0;
        break;
    default:
        break;
    }
    aic_ap_on_event(&w->ap, w->confirm, c, length);
}

static void settle(world *w)
{
    for (int i = 0; w->outstanding; i++) {
        CHECK(i < 200);
        answer(w);
    }
}

static void pass(world *w, uint32_t milliseconds)
{
    w->now += milliseconds;
    aic_ap_on_timeout(&w->ap);
}

/* ---------------------------------------------------------- the setting --- */

static const aic_channel channels[] = {
    {.frequency = 2412, .band = 0, .max_power = 20},
    {.frequency = 2437, .band = 0, .max_power = 20},
    {.frequency = 2467, .band = 0, .max_power = 20, .flags = 1},
    {.frequency = 5180, .band = 1, .max_power = 20},
    {.frequency = 5200, .band = 1, .max_power = 20},
    {.frequency = 5220, .band = 1, .max_power = 20},
    {.frequency = 5240, .band = 1, .max_power = 20},
    {.frequency = 5745, .band = 1, .max_power = 20},
    {.frequency = 5765, .band = 1, .max_power = 20},
    {.frequency = 5785, .band = 1, .max_power = 20, .flags = 1},
    {.frequency = 5805, .band = 1, .max_power = 20},
};
enum { CHANNELS = sizeof(channels) / sizeof(channels[0]) };

static aic_ap_config configuration(uint16_t frequency, uint8_t width)
{
    aic_ap_config c;

    memset(&c, 0, sizeof(c));
    c.abi = AIC_ABI_USB;
    memcpy(c.mac, own, 6);
    c.group_owner = 1;
    memcpy(c.ssid.bytes, "DIRECT-test", 11);
    c.ssid.length = 11;
    c.protect = 1;
    c.modes = AIC_MODE_HT | (frequency > 3000 ? AIC_MODE_VHT : 0);
    c.capabilities.max_width = AIC_WIDTH_80;
    c.capabilities.ht_info = 0x01ef;
    c.capabilities.ht_mcs[0] = 0xff;
    c.capabilities.vht_info = 0x03800132;
    CHECK(!aic_ap_choose(channels, CHANNELS, frequency, width, NULL, 0,
                         &c.channel));
    return c;
}

static world *world_new(const aic_ap_config *c)
{
    world *w = calloc(1, sizeof(*w));

    CHECK(!aic_ap_init(&w->ap, &ops, w, c));
    w->listen = 10;
    return w;
}

static world *world_running(const aic_ap_config *c)
{
    world *w = world_new(c);

    CHECK(!aic_ap_start(&w->ap));
    settle(w);
    CHECK(w->started == 1 && !w->start_status && w->on_air && w->group);
    CHECK(w->ap.state == AIC_AP_RUNNING && w->edca == 4);
    return w;
}

static void balanced(const world *w)
{
    for (int i = 0; i < AIC_STATION_MAX; i++)
        CHECK(!w->present[i]);
    for (int i = 0; i < MACS; i++)
        CHECK(!w->linked[i] && w->asked[i] != 2 && !w->sae_open[i]);
    CHECK(!w->group && !w->timer);
}

static void world_end(world *w)
{
    if (w->ap.state != AIC_AP_STOPPED && w->ap.state != AIC_AP_FAILED) {
        const int stopped = w->stopped;

        if (!w->ap.stop_requested)
            CHECK(!aic_ap_stop(&w->ap));
        settle(w);
        if (w->signed_token) {
            CHECK(w->stopped == stopped && w->timer);
            pass(w, w->timer);
            settle(w);
        }
        CHECK(w->stopped == stopped + 1 && !w->vif && !w->on_air);
    }
    balanced(w);
    free(w);
}

/* ------------------------------------------------ frames from a station --- */

static size_t header(uint8_t *f, int type, const uint8_t *mac)
{
    memset(f, 0, 24);
    f[0] = (uint8_t)type;
    memcpy(f + 4, own, 6);
    memcpy(f + 10, mac, 6);
    memcpy(f + 16, own, 6);
    return 24;
}

static void air_authenticate(world *w, int n)
{
    uint8_t f[30] = {0}, mac[6];

    mac_of(n, mac);
    header(f, 0xb0, mac);
    f[26] = 1;
    aic_ap_on_frame(&w->ap, f, sizeof(f));
}

enum { Q_WMM = 1, Q_HT = 2, Q_VHT = 4, Q_CCK = 8, Q_LONG = 16, Q_OPMODE = 32,
       Q_AGAIN = 64, Q_WRONG = 128, Q_NORATE = 256 };

static size_t make_request(const world *w, uint8_t *f, int n, int how)
{
    static const uint8_t ofdm[8] = {12, 18, 24, 36, 48, 72, 96, 108};
    static const uint8_t cck[4] = {0x82, 0x84, 0x8b, 0x96};
    static const uint8_t wmm[7] = {0, 0x50, 0xf2, 2, 0, 1, 0x0f};
    uint8_t mac[6];
    size_t at;

    mac_of(n, mac);
    at = header(f, how & Q_AGAIN ? 0x20 : 0, mac);
    f[at++] = 0x11;
    f[at++] = how & Q_LONG ? 0 : 0x04;
    f[at++] = (uint8_t)w->listen;
    f[at++] = (uint8_t)(w->listen >> 8);
    if (how & Q_AGAIN) {
        memcpy(f + at, own, 6);
        at += 6;
    }
    f[at++] = 0;
    f[at++] = w->ap.config.ssid.length;
    memcpy(f + at, w->ap.config.ssid.bytes, w->ap.config.ssid.length);
    if (how & Q_WRONG)
        f[at] ^= 1;
    at += w->ap.config.ssid.length;
    f[at++] = 1;
    if (how & Q_CCK) {
        f[at++] = 4;
        memcpy(f + at, cck, 4);
        at += 4;
    } else {
        f[at++] = how & Q_NORATE ? 7 : 8;
        memcpy(f + at, how & Q_NORATE ? ofdm + 1 : ofdm,
               how & Q_NORATE ? 7 : 8);
        at += how & Q_NORATE ? 7 : 8;
    }
    if (how & Q_HT) {
        f[at++] = 45;
        f[at++] = 26;
        for (int i = 0; i < 26; i++)
            f[at++] = (uint8_t)(0xf0 + i);
    }
    if (how & Q_VHT) {
        f[at++] = 191;
        f[at++] = 12;
        for (int i = 0; i < 12; i++)
            f[at++] = (uint8_t)(0x80 + i);
    }
    if (how & Q_OPMODE) {
        f[at++] = 199;
        f[at++] = 1;
        f[at++] = 0x12;
    }
    if (how & Q_WMM) {
        f[at++] = 221;
        f[at++] = 7;
        memcpy(f + at, wmm, 7);
        at += 7;
    }
    return at;
}

static void air_request(world *w, int n, int how)
{
    uint8_t f[256];
    const size_t length = make_request(w, f, n, how);

    aic_ap_on_frame(&w->ap, f, length);
}

static int decide(world *w, int n, uint16_t status)
{
    uint8_t mac[6];
    int result;
    const int before = w->asked[n];

    mac_of(n, mac);
    w->asked[n] = 2;
    result = aic_ap_associate(&w->ap, mac, status, NULL, 0);
    if (result) {
        CHECK(!before || w->ap.state != AIC_AP_RUNNING || before == 1);
        w->asked[n] = before;
    }
    return result;
}

static const aic_ap_station *station(const world *w, int n)
{
    uint8_t mac[6];

    mac_of(n, mac);
    return aic_ap_find(&w->ap, mac);
}

static void acknowledge(world *w, int ok)
{
    const uint32_t token = w->token;

    CHECK(token);
    w->token = 0;
    if (token == w->signed_token)
        w->signed_token = 0;
    aic_ap_on_sent(&w->ap, token, ok);
}

static int join(world *w, int n, int how)
{
    const int dones = w->dones;

    air_authenticate(w, n);
    CHECK(w->frame[0] == 0xb0 && get16(w->frame + 28) == 0);
    air_request(w, n, how);
    CHECK(w->asked[n] == 1);
    CHECK(!decide(w, n, 0));
    settle(w);
    CHECK(w->dones == dones && w->frame[0] == (how & Q_AGAIN ? 0x30 : 0x10));
    acknowledge(w, 1);
    CHECK(w->dones == dones + 1 && w->done_ok && w->linked[n]);
    settle(w);
    CHECK(station(w, n)->state == AIC_PEER_JOINED);
    CHECK(w->stations[station(w, n)->index].port == !w->ap.config.protect);
    return station(w, n)->index;
}

static void give_key(world *w, int n)
{
    static const uint8_t key[16] = {1, 2, 3};
    uint8_t mac[6];
    const int ok = w->keys_ok;

    mac_of(n, mac);
    CHECK(!aic_ap_add_key(&w->ap, mac, 0, AIC_SUITE_CCMP, key, 16));
    CHECK(aic_ap_add_key(&w->ap, mac, 0, AIC_SUITE_CCMP, key, 16) ==
          AIC_AP_E_BUSY);
    settle(w);
    CHECK(w->keys_ok == ok + 1);
    CHECK(w->stations[station(w, n)->index].port);
}

/* ---------------------------------------------------------------- tests --- */

static void test_messages(void)
{
    uint8_t out[600], beacon[512] = {0}, a, b, c;
    aic_ap_start_request s = {.beacon_length = 100, .tim_offset = 94};
    aic_peer_request p = {0};

    CHECK(!aic_put_interface(out, 9, own, AIC_ROLE_AP));
    CHECK(!aic_put_interface(out, 10, own, (aic_role)5));
    CHECK(aic_put_beacon(out, 516, AIC_ABI_USB, 0, beacon, 512) == 516);
    CHECK(!aic_put_beacon(out, 515, AIC_ABI_USB, 0, beacon, 512));
    CHECK(!aic_put_beacon(out, 516, AIC_ABI_USB, 0, beacon, 513));
    CHECK(!aic_put_beacon(out, 516, AIC_ABI_USB, 4, beacon, 512));
    CHECK(!aic_put_beacon(out, 516, AIC_ABI_COUNT, 0, beacon, 100));
    CHECK(aic_put_beacon(out, 484, AIC_ABI_PCIE, 0, beacon, 480) == 484);
    CHECK(!aic_put_beacon(out, 600, AIC_ABI_PCIE_X2, 0, beacon, 481));
    CHECK(aic_put_ap_start(out, 52, &s) == 52);
    CHECK(!aic_put_ap_start(out, 51, &s));
    s.tim_offset = 95;
    CHECK(!aic_put_ap_start(out, 52, &s));
    s.tim_offset = 40;
    s.rate_count = 13;
    CHECK(!aic_put_ap_start(out, 52, &s));
    CHECK(!aic_put_beacon_change(out, 12, 0, 100, 95, NULL));
    CHECK(!aic_put_beacon_change(out, 12, 0, 100, 40, (uint8_t[]){100, 0}));
    CHECK(!aic_put_beacon_change(out, 12, 0, 100, 40, (uint8_t[]){50, 100}));
    CHECK(!aic_put_beacon_change(out, 12, 0, 100, 40, (uint8_t[]){0, 50}));
    CHECK(!aic_put_beacon_change(out, 11, 0, 100, 40, NULL));
    CHECK(!aic_put_edca(out, 8, 0, 4, 1, 1, 2, 0));
    CHECK(!aic_put_edca(out, 8, 0, 3, 16, 1, 2, 0));
    CHECK(!aic_put_edca(out, 8, 0, 3, 1, 3, 2, 0));
    CHECK(!aic_put_edca(out, 7, 0, 3, 1, 1, 2, 0));
    CHECK(aic_put_peer_add(out, 136, &p) == 136 &&
          !aic_put_peer_add(out, 135, &p));
    p.rate_count = 13;
    CHECK(!aic_put_peer_add(out, 136, &p));
    CHECK(!aic_put_peer_delete(out, 2, 36) && !aic_put_peer_delete(out, 1, 0));
    CHECK(!aic_get_ap_start((const uint8_t *)"\0\0\3\1", 4, &a, &b, &c));
    CHECK(!aic_get_ap_start((const uint8_t *)"\0\0\1\44", 4, &a, &b, &c));
    CHECK(!aic_get_ap_start((const uint8_t *)"\0\0\1", 3, &a, &b, &c));
    CHECK(aic_get_ap_start((const uint8_t *)"\5\0\377\377", 4, &a, &b, &c));
    CHECK(!aic_get_peer_add((const uint8_t *)"\44\0\0", 3, &a, &b, &c));
    CHECK(!aic_get_peer_add((const uint8_t *)"\1\0", 2, &a, &b, &c));
    CHECK(!aic_get_peer_lost(beacon, 7, &a, &b));
    beacon[1] = 4;
    CHECK(!aic_get_peer_lost(beacon, 8, &a, &b));
}

static void test_channels(void)
{
    aic_ap_channel r, link;

    CHECK(aic_channel_center(5180, AIC_WIDTH_40) == 5190);
    CHECK(aic_channel_center(5200, AIC_WIDTH_40) == 5190);
    CHECK(aic_channel_center(5240, AIC_WIDTH_80) == 5210);
    CHECK(aic_channel_center(5260, AIC_WIDTH_80) == 5290);
    CHECK(aic_channel_center(5500, AIC_WIDTH_80) == 5530);
    CHECK(aic_channel_center(5805, AIC_WIDTH_80) == 5775);
    CHECK(aic_channel_center(5785, AIC_WIDTH_40) == 5795);
    CHECK(aic_channel_center(5825, AIC_WIDTH_20) == 5825);
    CHECK(!aic_channel_center(5825, AIC_WIDTH_40));
    CHECK(!aic_channel_center(2412, AIC_WIDTH_40));
    CHECK(!aic_channel_center(5180, 3) && !aic_channel_center(5190, 1));

    CHECK(!aic_ap_choose(channels, CHANNELS, 5180, 2, NULL, 0, &r));
    CHECK(r.width == 2 && r.center1 == 5210);
    CHECK(!aic_ap_choose(channels, CHANNELS, 2437, 2, NULL, 0, &r));
    CHECK(r.width == 0 && r.center1 == 2437);
    /* 5785 needs radar detection or is disabled: only 40 MHz are left. */
    CHECK(!aic_ap_choose(channels, CHANNELS, 5745, 2, NULL, 0, &r));
    CHECK(r.width == 1 && r.center1 == 5755);
    CHECK(!aic_ap_choose(channels, CHANNELS, 5805, 2, NULL, 0, &r));
    CHECK(r.width == 0);
    CHECK(aic_ap_choose(channels, CHANNELS, 2467, 2, NULL, 0, &r) ==
          AIC_AP_E_PARAMETER);
    CHECK(aic_ap_choose(channels, CHANNELS, 2462, 2, NULL, 0, &r) ==
          AIC_AP_E_PARAMETER);
    CHECK(aic_ap_choose(channels, CHANNELS, 5180, 3, NULL, 0, &r));
    /* With a station connection. */
    CHECK(!aic_ap_choose(channels, CHANNELS, 5180, 1, NULL, 0, &link));
    CHECK(!aic_ap_choose(channels, CHANNELS, 5180, 2, &link, 0, &r));
    CHECK(r.width == 1 && r.center1 == 5190);
    CHECK(aic_ap_choose(channels, CHANNELS, 5180, 0, &link, 0, &r) ==
          AIC_AP_E_STATE);
    CHECK(aic_ap_choose(channels, CHANNELS, 5200, 2, &link, 0, &r) ==
          AIC_AP_E_STATE);
    CHECK(!aic_ap_choose(channels, CHANNELS, 2412, 2, &link, 1, &r));
}

static void test_configuration(void)
{
    aic_ap_config good = configuration(5180, 2), c;
    aic_ap_ops bad = ops;
    aic_ap *ap = calloc(1, sizeof(*ap));
    world *w;

#define REFUSED(change)                                                      \
    do {                                                                     \
        c = good;                                                            \
        change;                                                              \
        CHECK(aic_ap_configure(ap, &c) == AIC_AP_E_PARAMETER);               \
    } while (0)
    CHECK(!aic_ap_init(ap, &ops, NULL, &good));
    CHECK(ap->config.max_stations == AIC_AP_STATIONS &&
          ap->config.beacon_interval == 100 && ap->config.dtim_period == 2);
    REFUSED(c.abi = AIC_ABI_COUNT);
    REFUSED(c.mac[0] = 1);
    REFUSED(memset(c.mac, 0, 6));
    REFUSED(c.ssid.length = 0);
    REFUSED(c.ssid.length = 33);
    REFUSED(c.max_stations = AIC_AP_STATIONS + 1);
    REFUSED(c.modes = AIC_MODE_VHT);
    REFUSED(c.modes = AIC_MODE_HT);
    REFUSED(c.modes = 7);
    REFUSED(c.channel.center1 = 5230);
    REFUSED(c.channel.channel.flags = 1);
    REFUSED(c.channel.channel.band = 0);
    REFUSED(c.capabilities.max_width = 1);
    CHECK(aic_ap_configure(ap, NULL) == AIC_AP_E_PARAMETER);
    bad.send = NULL;
    CHECK(aic_ap_init(ap, &bad, NULL, &good));
    CHECK(aic_ap_init(ap, NULL, NULL, &good));
    free(ap);
    /* Nothing without a configuration. */
    w = world_new(NULL);
    CHECK(aic_ap_start(&w->ap) == AIC_AP_E_PARAMETER);
    CHECK(aic_ap_stop(&w->ap) == AIC_AP_E_STATE);
    aic_ap_on_timeout(&w->ap);
    aic_ap_on_bus_error(&w->ap);
    CHECK(!w->failed && !w->requests);
    free(w);
}

/* The template, for each channel and with and without its options. */
static void test_beacon(void)
{
    static const struct {
        uint16_t frequency;
        uint8_t width, cck, open, hidden;
    } cases[] = {{2437, 0, 1, 0, 0}, {2437, 0, 0, 1, 0}, {5180, 0, 0, 0, 1},
                 {5200, 1, 0, 0, 0}, {5220, 2, 0, 1, 0}};

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        aic_ap_config c = configuration(cases[i].frequency, cases[i].width);
        const int low = cases[i].frequency < 3000;
        const uint8_t *e, *body;
        size_t length;
        world *w;

        c.allow_cck = cases[i].cck;
        c.protect = !cases[i].open;
        c.hidden = cases[i].hidden;
        c.dtim_period = 3;
        w = world_running(&c);
        CHECK(w->beacon_bytes[0] == 0x80);
        CHECK(!memcmp(w->beacon_bytes + 4, all, 6));
        CHECK(get16(w->beacon_bytes + 32) == 100);
        CHECK(get16(w->beacon_bytes + 34) ==
              (1u | (c.protect ? 0x10 : 0) | (c.allow_cck ? 0x20 : 0) |
               (low ? 0x400 : 0)));
        body = w->beacon_bytes + 36;
        length = w->beacon_length - 36;
        e = element(body, length, 0);
        CHECK(e[1] == (c.hidden ? 0 : 11));
        e = element(body, length, 1);
        CHECK(e[1] == 8 && e[2] == (c.allow_cck ? 0x82 : 0x8c));
        CHECK(!element(body, length, 50) == !c.allow_cck);
        e = element(body, length, 3);
        CHECK(!e == !low && (!e || e[2] == 6));
        e = element(body, length, 5);
        CHECK(e == w->beacon_bytes + w->ap.tim_offset && e[1] == 4 &&
              e[3] == 3);
        CHECK(!element(body, length, 37));
        CHECK(!element(body, length, 48) == !c.protect);
        e = element(body, length, 45);
        CHECK(e[1] == 26 && ((e[2] & 0x42) != 0) == (cases[i].width > 0));
        e = element(body, length, 61);
        CHECK(e[1] == 22);
        CHECK(e[2] == (cases[i].frequency - (low ? 2407 : 5000)) / 5);
        CHECK((e[3] & 7) == (cases[i].width == 0 ? 0 :
                             cases[i].frequency == 5200 ? 7 : 5));
        CHECK((element(body, length, 191) != NULL) != low);
        e = element(body, length, 192);
        CHECK((e != NULL) != low);
        if (e)
            CHECK(e[1] == 5 && e[2] == (cases[i].width == 2) &&
                  e[3] == (cases[i].width == 2 ? 42 : 0));
        e = element(body, length, 221);
        CHECK(e[1] == 24 && !(e[8] & 0x80));
        world_end(w);
    }
}

static void test_elements(void)
{
    static _Thread_local uint8_t ies[AIC_AP_IES + 2];
    aic_ap_config c = configuration(5180, 2);
    world *w = world_running(&c);
    const size_t before = w->beacon_length;
    size_t most;

    ies[0] = 221;
    ies[1] = 10;
    CHECK(!aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, 12));
    settle(w);
    CHECK(w->beacon_length == before + 12 && w->changes == 1 && !w->last_csa);
    CHECK(aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, 11) ==
          AIC_AP_E_PARAMETER);
    CHECK(aic_ap_set_ies(&w->ap, 2, ies, 12) == AIC_AP_E_PARAMETER);
    CHECK(aic_ap_set_ies(&w->ap, 0, NULL, 12) == AIC_AP_E_PARAMETER);
    /* As long as the beacon allows, with an announcement in it. */
    for (most = 254; most > 12; most--) {
        ies[1] = (uint8_t)(most - 2);
        if (!aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, most))
            break;
    }
    settle(w);
    CHECK(before + most + 21 <= 512 &&
          (most == 254 || before + most + 21 == 512));
    CHECK(!aic_ap_move(&w->ap, &c.channel, 5));
    settle(w);
    CHECK(w->ap.state == AIC_AP_RUNNING);
    CHECK(w->beacon_length == before + most + 21);
    CHECK(w->beacon_bytes[w->last_csa] == 5);
    CHECK(!aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, NULL, 0));
    CHECK(!aic_ap_set_ies(&w->ap, AIC_AP_PROBE_IES, ies, 12) ==
          (ies[1] == 10));
    world_end(w);

    /* During the start it comes with the first change. */
    w = world_new(&c);
    CHECK(!aic_ap_start(&w->ap));
    answer(w);
    ies[1] = 10;
    CHECK(!aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, 12));
    settle(w);
    CHECK(w->beacon_length == before + 12 && w->started == 1);
    world_end(w);
}

static void test_start_stop(void)
{
    aic_ap_config c = configuration(2437, 0);
    int steps;
    world *w = world_running(&c);

    CHECK(aic_ap_start(&w->ap) == AIC_AP_E_STATE);
    CHECK(aic_ap_configure(&w->ap, &c) == AIC_AP_E_STATE);
    steps = w->requests;
    CHECK(steps == 7);
    /* Again, after a stop. */
    CHECK(!aic_ap_stop(&w->ap) && aic_ap_stop(&w->ap) == AIC_AP_E_STATE);
    settle(w);
    CHECK(w->stopped == 1 && !w->frames);
    balanced(w);
    CHECK(!aic_ap_start(&w->ap));
    settle(w);
    CHECK(w->started == 2 && w->on_air);
    world_end(w);

    for (int at = 0; at < steps; at++) {
        /* A stop at every step of the start. */
        w = world_new(&c);
        CHECK(!aic_ap_start(&w->ap));
        for (int i = 0; i < at; i++)
            answer(w);
        CHECK(!aic_ap_stop(&w->ap));
        settle(w);
        CHECK(!w->started && w->stopped == 1 && !w->vif && !w->on_air);
        world_end(w);

        /* The transfer or the answer of one step fails. */
        for (int kind = 0; kind < 3; kind++) {
            w = world_new(&c);
            w->refuse = kind == 0 && !at;
            CHECK(!aic_ap_start(&w->ap));
            for (int i = 0; i < at; i++) {
                w->refuse = kind == 0 && i == at - 1;
                answer(w);
            }
            if (kind == 1) {
                CHECK(w->timer == AIC_AP_COMMAND_MS);
                pass(w, AIC_AP_COMMAND_MS - 1);
                CHECK(!w->failed && w->timer == 1);
                pass(w, 1);
            }
            if (kind == 2)
                aic_ap_on_bus_error(&w->ap);
            CHECK(w->failed == 1 && !w->started && !w->stopped);
            CHECK(w->fail_reason == (kind == 0 ? AIC_AP_FAIL_SEND :
                                     kind == 1 ? AIC_AP_FAIL_TIMEOUT
                                               : AIC_AP_FAIL_BUS));
            CHECK(aic_ap_start(&w->ap) == AIC_AP_E_DEAD &&
                  aic_ap_stop(&w->ap) == AIC_AP_E_DEAD);
            aic_ap_on_bus_error(&w->ap);
            CHECK(w->failed == 1);
            world_end(w);
        }
    }
    /* The firmware refuses the interface or the start. */
    for (int at = 0; at < 3; at += 2) {
        w = world_new(&c);
        CHECK(!aic_ap_start(&w->ap));
        for (int i = 0; i < at; i++)
            answer(w);
        w->status = 8;
        settle(w);
        CHECK(w->started == 1 && w->start_status && !w->vif && !w->stopped);
        CHECK(w->ap.state == AIC_AP_STOPPED);
        CHECK(at == 0 || w->start_status == 8);
        CHECK(!aic_ap_start(&w->ap));
        settle(w);
        CHECK(w->started == 2 && !w->start_status);
        world_end(w);
    }
    /* A malformed confirmation: it is taken down in any case. */
    w = world_new(&c);
    CHECK(!aic_ap_start(&w->ap));
    answer(w);
    answer(w);
    w->outstanding = 0;
    w->on_air = 1;
    aic_ap_on_event(&w->ap, AIC_APM_START_CFM, (const uint8_t *)"\0\0", 2);
    settle(w);
    CHECK(w->started == 1 && w->start_status && !w->on_air && !w->vif);
    world_end(w);
    /* Only the callbacks that have to exist. */
    w = world_new(&c);
    w->ap.ops = &minimal;
    CHECK(!aic_ap_start(&w->ap));
    settle(w);
    CHECK(w->ap.state == AIC_AP_RUNNING);
    air_authenticate(w, 1);
    air_request(w, 1, Q_WMM);
    CHECK(!decide(w, 1, 0));
    settle(w);
    acknowledge(w, 1);
    CHECK(!aic_ap_stop(&w->ap));
    settle(w);
    CHECK(w->ap.state == AIC_AP_STOPPED);
    free(w);
}

static void test_join(void)
{
    aic_ap_config c = configuration(5180, 2);
    world *w = world_running(&c);
    uint8_t mac[6], f[256];
    const aic_ap_station *s;
    int index;

    /* The whole way with everything. */
    index = join(w, 3, Q_WMM | Q_HT | Q_VHT | Q_OPMODE);
    s = station(w, 3);
    CHECK(w->present[index] && !w->stations[index].port);
    CHECK(s->request.flags == (AIC_PEER_QOS | AIC_PEER_HT | AIC_PEER_VHT |
                               AIC_PEER_OPMODE));
    CHECK(!s->request.uapsd_queues && s->request.opmode == 0x12);
    /* The common part of both. */
    CHECK(s->request.ht[0] == (0xf0 & (0xef | 0x8c)));
    CHECK(s->request.ht[1] == 0xf1);
    CHECK(w->length == w->done_response);
    CHECK(get16(w->frame + 26) == 0 && get16(w->frame + 28) == 0xc001);
    CHECK(element(w->frame + 30, w->length - 30, 45) &&
          element(w->frame + 30, w->length - 30, 191) &&
          element(w->frame + 30, w->length - 30, 221));
    give_key(w, 3);
    CHECK(w->stations[index].port && w->stations[index].keys);

    /* Repeated authentication does no harm, a new association replaces. */
    air_authenticate(w, 3);
    CHECK(w->linked[3]);
    air_request(w, 3, Q_AGAIN);
    CHECK(w->lefts == 1 && !w->left_local && w->asked[3] == 1);
    CHECK(!w->present[index]);
    CHECK(!decide(w, 3, 0));
    settle(w);
    acknowledge(w, 1);
    settle(w);
    CHECK(w->linked[3] && w->frame[0] == 0x30);
    CHECK(!element(w->frame + 30, w->length - 30, 45) &&
          !element(w->frame + 30, w->length - 30, 221));
    CHECK(!station(w, 3)->request.flags);
    give_key(w, 3); /* the old one went with the old entry */

    /* It says goodbye. */
    mac_of(3, mac);
    header(f, 0xc0, mac);
    f[24] = 8;
    f[25] = 0;
    aic_ap_on_frame(&w->ap, f, 25);
    CHECK(w->linked[3] && w->ap.dropped == 1);
    aic_ap_on_frame(&w->ap, f, 26);
    settle(w);
    CHECK(w->lefts == 2 && w->left_reason == 8 && !station(w, 3));

    /* Refused by us. */
    air_authenticate(w, 4);
    air_request(w, 4, 0);
    CHECK(decide(w, 5, 0) == AIC_AP_E_STATE);
    CHECK(!decide(w, 4, 30));
    CHECK(get16(w->frame + 26) == 30 && !get16(w->frame + 28));
    acknowledge(w, 1);
    CHECK(!w->done_ok && w->done_status == 30 && !station(w, 4));
    /* Refused by the firmware. */
    air_authenticate(w, 4);
    air_request(w, 4, 0);
    CHECK(!decide(w, 4, 0));
    w->status = 1;
    answer(w);
    CHECK(get16(w->frame + 26) == 17);
    acknowledge(w, 1);
    settle(w);
    CHECK(!w->done_ok && w->done_status == 17 && !station(w, 4));
    /* No acknowledgement, no result, no transmission. */
    for (int kind = 0; kind < 3; kind++) {
        const int dones = w->dones;

        air_authenticate(w, 4);
        air_request(w, 4, 0);
        CHECK(!decide(w, 4, 0));
        w->refuse_frames = kind == 2;
        answer(w);
        w->refuse_frames = 0;
        if (kind == 0) {
            acknowledge(w, 0);
        } else if (kind == 1) {
            CHECK(w->timer == AIC_AP_ANSWER_MS);
            pass(w, AIC_AP_ANSWER_MS);
            aic_ap_on_sent(&w->ap, w->token, 1); /* too late */
        }
        CHECK(w->dones == dones + 1 && !w->done_ok && !w->done_status);
        settle(w);
        CHECK(!station(w, 4));
    }
    /* No decision. */
    air_authenticate(w, 4);
    air_request(w, 4, 0);
    CHECK(w->timer == AIC_AP_DECISION_MS);
    pass(w, AIC_AP_DECISION_MS);
    CHECK(!station(w, 4) && decide(w, 4, 0) == AIC_AP_E_STATE);
    w->asked[4] = 0;

    /* Requests that are wrong get their status and change nothing. */
    air_request(w, 5, 0);
    CHECK(w->frame[0] == 0xc0 && get16(w->frame + 24) == 6);
    index = join(w, 5, Q_WMM);
    air_request(w, 5, Q_WRONG);
    CHECK(w->frame[0] == 0x10 && get16(w->frame + 26) == 1 && w->linked[5]);
    air_request(w, 5, Q_NORATE);
    CHECK(get16(w->frame + 26) == 18 && w->linked[5]);
    /* An AP that asks for shared keys, a wrong sequence. */
    mac_of(6, mac);
    memset(f, 0, sizeof(f));
    header(f, 0xb0, mac);
    f[24] = 1;
    f[26] = 1;
    aic_ap_on_frame(&w->ap, f, 30);
    CHECK(get16(w->frame + 28) == 13 && !station(w, 6));
    f[24] = 0;
    f[26] = 3;
    aic_ap_on_frame(&w->ap, f, 30);
    CHECK(!station(w, 6));
    /* A frame from a stranger, and one from a friend. */
    aic_ap_on_stray(&w->ap, mac);
    CHECK(w->frame[0] == 0xc0 && get16(w->frame + 24) == 7);
    CHECK(!memcmp(w->frame + 4, mac, 6));
    w->length = 0;
    mac_of(5, mac);
    aic_ap_on_stray(&w->ap, mac);
    CHECK(!w->length);

    /* The firmware loses it. */
    f[0] = (uint8_t)index;
    f[1] = VIF + 1;
    aic_ap_on_event(&w->ap, AIC_MM_APM_STALOSS_IND, f, 8);
    CHECK(w->linked[5]);
    f[1] = VIF;
    aic_ap_on_event(&w->ap, AIC_MM_APM_STALOSS_IND, f, 8);
    CHECK(!w->linked[5] && w->left_reason == 4 && !w->left_local);
    settle(w);
    CHECK(!station(w, 5) && !w->stations[index].used);
    world_end(w);

    /* An open network: the port opens at once. */
    c.protect = 0;
    w = world_running(&c);
    index = join(w, 1, Q_WMM);
    CHECK(w->stations[index].port);
    mac_of(1, mac);
    CHECK(aic_ap_add_key(&w->ap, mac, 0, AIC_SUITE_CCMP, f, 16) ==
          AIC_AP_E_STATE);
    world_end(w);
}

static void test_full(void)
{
    aic_ap_config c = configuration(5180, 2);
    world *w;

    c.max_stations = 3;
    w = world_running(&c);
    join(w, 0, 0);
    join(w, 1, 0);
    /* The third place goes to whoever came last without joining. */
    for (int n = 2; n < 8; n++) {
        air_authenticate(w, n);
        w->now++;
        CHECK(station(w, n) && (n == 2 || !station(w, n - 1)));
    }
    CHECK(join(w, 7, 0) >= 0);
    air_authenticate(w, 8);
    CHECK(get16(w->frame + 28) == 17 && !station(w, 8));
    CHECK(w->linked[0] && w->linked[1] && w->linked[7]);
    /* One leaves, another one comes. */
    uint8_t mac[6];
    mac_of(1, mac);
    CHECK(!aic_ap_disconnect(&w->ap, mac, 5));
    CHECK(w->frame[0] == 0xc0 && w->station < 32 && w->left_local);
    CHECK(w->timer == AIC_AP_FAREWELL_MS && !w->outstanding);
    CHECK(aic_ap_disconnect(&w->ap, mac, 5) == AIC_AP_E_STATE);
    air_authenticate(w, 1); /* too early: no answer */
    CHECK(w->frame[0] == 0xc0);
    acknowledge(w, 1);
    settle(w);
    join(w, 8, 0);
    /* The result of the farewell does not come. */
    mac_of(8, mac);
    CHECK(!aic_ap_disconnect(&w->ap, mac, 5));
    pass(w, AIC_AP_FAREWELL_MS);
    CHECK(w->outstanding && w->id == AIC_ME_STA_DEL_REQ);
    settle(w);
    /* All of them. */
    CHECK(!aic_ap_disconnect(&w->ap, all, 9));
    CHECK(w->station == GROUP && !memcmp(w->frame + 4, all, 6));
    CHECK(!w->linked[0] && !w->linked[7] && w->left_reason == 9);
    settle(w);
    for (int i = 0; i < AIC_STATION_MAX; i++)
        CHECK(!w->stations[i].used);
    world_end(w);

    /* Gone while the firmware adds it. */
    w = world_running(&c);
    for (int kind = 0; kind < 2; kind++) {
        air_authenticate(w, 1);
        air_request(w, 1, 0);
        CHECK(!decide(w, 1, 0) && w->id == AIC_ME_STA_ADD_REQ);
        mac_of(1, mac);
        CHECK(!aic_ap_disconnect(&w->ap, mac, 5));
        CHECK(w->dones == kind + 1 && !w->done_ok);
        w->status = kind;
        settle(w);
        CHECK(!station(w, 1));
        for (int i = 0; i < AIC_STATION_MAX; i++)
            CHECK(!w->stations[i].used);
    }
    world_end(w);
}

static void test_keys(void)
{
    static const uint8_t key[32] = {9, 8, 7};
    aic_ap_config c = configuration(5180, 2);
    world *w = world_running(&c);
    uint8_t mac[6];
    int index;

    mac_of(1, mac);
    CHECK(aic_ap_add_key(&w->ap, mac, 0, AIC_SUITE_CCMP, key, 16) ==
          AIC_AP_E_STATE);
    CHECK(aic_ap_add_key(&w->ap, mac, 1, AIC_SUITE_CCMP, key, 16) ==
          AIC_AP_E_PARAMETER);
    CHECK(aic_ap_add_key(&w->ap, mac, 0, AIC_SUITE_TKIP, key, 32) ==
          AIC_AP_E_PARAMETER);
    CHECK(aic_ap_add_key(&w->ap, NULL, 0, AIC_SUITE_CCMP, key, 16) ==
          AIC_AP_E_PARAMETER);
    CHECK(aic_ap_add_key(&w->ap, NULL, 4, AIC_SUITE_CCMP, key, 16) ==
          AIC_AP_E_PARAMETER);
    CHECK(aic_ap_add_key(&w->ap, NULL, 1, AIC_SUITE_CCMP, key, 32) ==
          AIC_AP_E_PARAMETER);
    for (int i = 1; i < 4; i++) {
        CHECK(!aic_ap_add_key(&w->ap, NULL, (uint8_t)i, AIC_SUITE_CCMP, key,
                              16));
        CHECK(aic_ap_add_key(&w->ap, NULL, (uint8_t)i, AIC_SUITE_CCMP, key,
                             16) == AIC_AP_E_BUSY);
        settle(w);
        CHECK(w->keys_ok == i && w->key_index == i);
    }
    CHECK(w->group_keys == 0xe);
    /* No key stays behind in memory that is only used in passing. */
    for (size_t i = 0; i + 3 <= sizeof(w->ap.scratch); i++)
        CHECK(memcmp(w->ap.scratch + i, key, 3));
    for (int i = 1; i < 4; i++)
        CHECK(!w->ap.group_keys[i].key[0]);

    index = join(w, 1, Q_WMM);
    /* Refused: the port stays closed. */
    CHECK(!aic_ap_add_key(&w->ap, mac, 0, AIC_SUITE_CCMP, key, 16));
    w->status = 1;
    settle(w);
    CHECK(w->keys_done == 4 && w->keys_ok == 3 && !w->stations[index].port);
    give_key(w, 1);
    CHECK(w->stations[index].port && !station(w, 1)->key[0]);
    /* The station leaves with a key on its way. */
    CHECK(!aic_ap_add_key(&w->ap, mac, 0, AIC_SUITE_CCMP, key, 16));
    CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
    CHECK(w->keys_done == 6 && w->keys_ok == 4);
    acknowledge(w, 1);
    settle(w);
    CHECK(w->keys_done == 6 && !station(w, 1));
    /* And with one that has not been sent yet, at a stop. */
    join(w, 1, Q_WMM);
    CHECK(!aic_ap_add_key(&w->ap, NULL, 1, AIC_SUITE_CCMP, key, 16));
    CHECK(!aic_ap_add_key(&w->ap, mac, 0, AIC_SUITE_CCMP, key, 16));
    CHECK(!aic_ap_add_key(&w->ap, NULL, 2, AIC_SUITE_CCMP, key, 16));
    CHECK(!aic_ap_stop(&w->ap));
    CHECK(w->keys_done == 9 && w->keys_ok == 4);
    settle(w);
    CHECK(w->keys_done == 9 && w->stopped == 1);
    world_end(w);
}

static void test_probe(void)
{
    aic_ap_config c = configuration(2437, 0);
    uint8_t f[128], mac[6];
    static const uint8_t rates[8] = {12, 18, 24, 36, 48, 72, 96, 108};
    static const uint8_t slow[4] = {2, 4, 11, 22};

    mac_of(9, mac);
    for (int group = 0; group < 2; group++) {
        for (int hidden = 0; hidden < 2; hidden++) {
            for (int cck = 0; cck < 2; cck++) {
                static const char *names[] = {"", "DIRECT-", "DIRECT-test",
                                              "DIRECT-none"};
                world *w;

                c.group_owner = (uint8_t)group;
                c.hidden = (uint8_t)hidden;
                c.allow_cck = (uint8_t)cck;
                w = world_running(&c);
                for (int i = 0; i < 24; i++) {
                    const char *name = names[i % 4];
                    const int old = (i / 4) % 2, channel = i / 8;
                    size_t at = header(f, 0x40, mac);
                    const int want =
                        ((i % 4 == 0 && !hidden) || (i % 4 == 1 && group) ||
                         i % 4 == 2) &&
                        (!old || cck) && channel != 1;
                    const int frames = w->frames;

                    memcpy(f + 4, all, 6);
                    memcpy(f + 16, all, 6);
                    f[at++] = 0;
                    f[at++] = (uint8_t)strlen(name);
                    memcpy(f + at, name, strlen(name));
                    at += strlen(name);
                    f[at++] = 1;
                    f[at++] = old ? 4 : 8;
                    memcpy(f + at, old ? slow : rates, old ? 4 : 8);
                    at += old ? 4 : 8;
                    if (channel) {
                        f[at++] = 3;
                        f[at++] = 1;
                        f[at++] = channel == 1 ? 1 : 6;
                    }
                    aic_ap_on_frame(&w->ap, f, at);
                    CHECK(w->frames == frames + want);
                    if (want) {
                        const uint8_t *e;

                        CHECK(w->frame[0] == 0x50);
                        CHECK(!memcmp(w->frame + 4, mac, 6));
                        e = element(w->frame + 36, w->length - 36, 0);
                        CHECK(e[1] == 11); /* also when it is hidden */
                        CHECK(!element(w->frame + 36, w->length - 36, 5));
                    }
                }
                /* Not more than a certain number in a second. */
                w->now += 1000;
                const int frames = w->frames;
                size_t at = header(f, 0x40, mac);
                f[at++] = 0;
                f[at++] = 11;
                memcpy(f + at, names[2], 11);
                at += 11;
                f[at++] = 1;
                f[at++] = 8;
                memcpy(f + at, rates, 8);
                at += 8;
                for (int i = 0; i < 200; i++)
                    aic_ap_on_frame(&w->ap, f, at);
                CHECK(w->frames == frames + AIC_AP_PROBES);
                w->now += 1000;
                aic_ap_on_frame(&w->ap, f, at);
                CHECK(w->frames == frames + AIC_AP_PROBES + 1);
                world_end(w);
            }
        }
    }
}

/* What the stations need decides about the beacon. */
static void test_protection(void)
{
    aic_ap_config c = configuration(2437, 0);
    world *w;
    const uint8_t *body;
    uint8_t mac[6];

    c.allow_cck = 1;
    w = world_running(&c);
    body = w->beacon_bytes + 36;
#define BODY body, w->beacon_length - 36
    CHECK(!element(BODY, 42)[2] && !(element(BODY, 61)[4] & 3));
    /* 802.11b, with the long slot time. The basic rates are its own. */
    join(w, 1, Q_CCK | Q_LONG);
    settle(w);
    CHECK(element(BODY, 42)[2] == 3 && (element(BODY, 61)[4] & 3) == 3);
    CHECK(!(get16(w->beacon_bytes + 34) & 0x400) && w->changes == 1);
    mac_of(1, mac);
    CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
    acknowledge(w, 1);
    settle(w);
    CHECK(!element(BODY, 42)[2] && !(element(BODY, 61)[4] & 3));
    CHECK((get16(w->beacon_bytes + 34) & 0x400) && w->changes == 2);
#undef BODY
    world_end(w);
}

static void doze(world *w, int index, int asleep)
{
    uint8_t p[2] = {(uint8_t)index, (uint8_t)asleep};

    aic_ap_on_event(&w->ap, AIC_MM_PS_CHANGE_IND, p, 2);
}

static void ask(world *w, int index, int packets, int uapsd)
{
    uint8_t p[3] = {(uint8_t)index, (uint8_t)packets, (uint8_t)uapsd};

    w->released = -1;
    aic_ap_on_event(&w->ap, AIC_MM_TRAFFIC_REQ_IND, p, 3);
}

static void test_power(void)
{
    aic_ap_config c = configuration(5180, 2);
    world *w = world_running(&c);
    const int index = join(w, 1, Q_WMM);

    CHECK(aic_ap_queue(&w->ap, (uint8_t)index, 0) == 1);
    CHECK(aic_ap_queue(&w->ap, 35, 0) == 0);
    CHECK(aic_ap_take(&w->ap, (uint8_t)index, 0) == 0);
    doze(w, index, 1);
    CHECK(w->slept == 1);
    ask(w, index, 1, 0);
    CHECK(w->released == -1); /* nothing is waiting */
    for (int i = 0; i < 3; i++)
        CHECK(!aic_ap_queue(&w->ap, (uint8_t)index, 6));
    settle(w);
    CHECK(w->traffics == 1 && w->last_traffic[0] == index &&
          w->last_traffic[1] == 1 && !w->last_traffic[2]);
    ask(w, index, 1, 0);
    CHECK(w->released == 1);
    ask(w, index, 1, 0);
    CHECK(w->released == -1); /* the first one is not done */
    CHECK(aic_ap_take(&w->ap, (uint8_t)index, 6) == AIC_TXD_MORE_DATA);
    ask(w, index, 0, 0);
    CHECK(w->released == 2);
    CHECK(aic_ap_take(&w->ap, (uint8_t)index, 6) == AIC_TXD_MORE_DATA);
    CHECK(aic_ap_take(&w->ap, (uint8_t)index, 6) == 0);
    settle(w);
    CHECK(w->traffics == 2 && !w->last_traffic[1]);
    /* Dropped frames count as gone. */
    CHECK(!aic_ap_queue(&w->ap, (uint8_t)index, 6));
    CHECK(!aic_ap_queue(&w->ap, (uint8_t)index, 6));
    settle(w);
    aic_ap_drop(&w->ap, (uint8_t)index, 6, 1);
    CHECK(!w->outstanding);
    aic_ap_drop(&w->ap, (uint8_t)index, 6, 5);
    settle(w);
    CHECK(w->traffics == 4 && !w->last_traffic[1]);
    /* Awake again: everything goes. */
    CHECK(!aic_ap_queue(&w->ap, (uint8_t)index, 6));
    settle(w);
    doze(w, index, 0);
    settle(w);
    CHECK(w->woke == 1 && w->traffics == 6 && !w->last_traffic[1]);
    CHECK(aic_ap_queue(&w->ap, (uint8_t)index, 6) == 1);
    /* The group entry. */
    doze(w, GROUP, 1);
    CHECK(w->slept == 2 && !aic_ap_queue(&w->ap, GROUP, 0));
    settle(w);
    CHECK(w->last_traffic[0] == GROUP && w->last_traffic[1] == 1);
    ask(w, GROUP, 0, 0);
    CHECK(w->released == 1 && !aic_ap_take(&w->ap, GROUP, 0));
    settle(w);
    /* Malformed and unknown. */
    const uint32_t ignored = w->ap.ignored;
    aic_ap_on_event(&w->ap, AIC_MM_PS_CHANGE_IND, w->frame, 1);
    aic_ap_on_event(&w->ap, AIC_MM_TRAFFIC_REQ_IND, NULL, 3);
    CHECK(w->ap.ignored == ignored + 2);
    doze(w, 20 == index ? 21 : 20, 1);
    CHECK(w->slept == 2);

    /* Asleep before the confirmation of its entry arrives. */
    air_authenticate(w, 2);
    air_request(w, 2, 0);
    CHECK(!decide(w, 2, 0));
    for (int i = 0; i < 32; i++)
        if (i != index)
            doze(w, i, 1);
    settle(w);
    CHECK(station(w, 2)->sleep.asleep);
    acknowledge(w, 1);
    settle(w);
    CHECK(!aic_ap_queue(&w->ap, station(w, 2)->index, 0));
    settle(w);
    world_end(w);
}

static void test_radio(void)
{
    aic_ap_config c = configuration(5180, 2);
    world *w = world_running(&c);
    uint8_t p[12] = {0};

    CHECK(w->on == 1);
    p[0] = CONTEXT;
    aic_ap_on_event(&w->ap, AIC_MM_CHANNEL_PRE_SWITCH_IND, p, 1);
    CHECK(!w->on);
    p[0] = CONTEXT + 1;
    aic_ap_on_event(&w->ap, AIC_MM_CHANNEL_SWITCH_IND, p, 12);
    CHECK(!w->on);
    p[0] = CONTEXT;
    aic_ap_on_event(&w->ap, AIC_MM_CHANNEL_SWITCH_IND, p, 12);
    CHECK(w->on);
    /* Notice of absence, of this interface and of another one. */
    p[0] = VIF + 1;
    p[1] = 1;
    aic_ap_on_event(&w->ap, AIC_MM_P2P_VIF_PS_CHANGE_IND, p, 2);
    CHECK(w->on);
    p[0] = VIF;
    aic_ap_on_event(&w->ap, AIC_MM_P2P_VIF_PS_CHANGE_IND, p, 2);
    CHECK(!w->on);
    p[1] = 0;
    aic_ap_on_event(&w->ap, AIC_MM_P2P_VIF_PS_CHANGE_IND, p, 2);
    CHECK(w->on);
    world_end(w);
}

static void test_move(void)
{
    aic_ap_config c = configuration(5180, 2);
    world *w = world_running(&c);
    aic_ap_channel to;
    uint8_t p[4] = {VIF, 0, 2, 0};
    const uint8_t *e;

    CHECK(!aic_ap_choose(channels, CHANNELS, 5745, 2, NULL, 0, &to));
    join(w, 1, Q_WMM | Q_HT);
    for (int kind = 0; kind < 3; kind++) {
        CHECK(!aic_ap_move(&w->ap, &to, 10));
        CHECK(aic_ap_move(&w->ap, &to, 10) == AIC_AP_E_BUSY);
        settle(w);
        CHECK(w->last_csa && w->beacon_bytes[w->last_csa] == 10);
        e = element(w->beacon_bytes + 36, w->beacon_length - 36, 37);
        CHECK(e && e[1] == 3 && e[3] == 149);
        e = element(w->beacon_bytes + 36, w->beacon_length - 36, 62);
        CHECK(e && e[2] == 1);
        /* Neither a new station nor new elements restart the count. */
        const int changes = w->changes;
        join(w, 2, 0);
        CHECK(w->changes == changes);
        if (kind == 0) {
            p[1] = 1; /* it did not work */
            aic_ap_on_event(&w->ap, AIC_MM_CSA_FINISH_IND, p, 3);
        } else if (kind == 1) {
            CHECK(w->timer == 2000 + 1024);
            pass(w, 3024); /* it never came */
        } else {
            p[1] = 0;
            aic_ap_on_event(&w->ap, AIC_MM_CSA_FINISH_IND, p, 3);
        }
        CHECK(w->moves == kind + 1 && w->move_ok == (kind == 2));
        settle(w);
        CHECK(!w->last_csa &&
              !element(w->beacon_bytes + 36, w->beacon_length - 36, 37));
        CHECK(element(w->beacon_bytes + 36, w->beacon_length - 36, 61)[2] ==
              (kind == 2 ? 149 : 36));
        uint8_t mac[6];
        mac_of(2, mac);
        CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
        acknowledge(w, 1);
        settle(w);
    }
    CHECK(w->ap.context == 2 && w->linked[1]);
    /* A stop in the middle. */
    CHECK(!aic_ap_move(&w->ap, &c.channel, 0));
    settle(w);
    CHECK(w->beacon_bytes[w->last_csa] == 2);
    CHECK(!aic_ap_stop(&w->ap));
    CHECK(w->moves == 4 && !w->move_ok);
    settle(w);
    to.channel.flags = 1;
    CHECK(aic_ap_move(&w->ap, &to, 1) == AIC_AP_E_PARAMETER);
    CHECK(aic_ap_move(&w->ap, &c.channel, 1) == AIC_AP_E_STATE);
    world_end(w);
}

static int query(world *w, int index)
{
    int result;

    w->asking = 1;
    result = aic_ap_query(&w->ap, (uint8_t)index);
    w->asking = 0;
    w->queries += !result;
    return result;
}

/* What the announcement says about each channel, by the tables of the
 * standard, on the way from the other band. */
static void test_targets(void)
{
    static const struct {
        uint16_t frequency;
        uint8_t width, number, operating, second;
    } cases[] = {
        {2412, 0, 1, 81, 0},     {2472, 0, 13, 81, 0},   {2484, 0, 14, 82, 0},
        {5180, 0, 36, 115, 0},   {5240, 0, 48, 115, 0},  {5180, 1, 36, 116, 1},
        {5200, 1, 40, 117, 3},   {5180, 2, 36, 128, 1},  {5200, 2, 40, 128, 3},
        {5745, 0, 149, 124, 0},  {5805, 0, 161, 124, 0}, {5825, 0, 165, 125, 0},
        {5745, 1, 149, 126, 1},  {5765, 1, 153, 127, 3}, {5805, 2, 161, 128, 3},
        {5260, 0, 52, 118, 0},   {5320, 1, 64, 120, 3},  {5500, 1, 100, 122, 1},
        {5520, 1, 104, 123, 3},  {5700, 0, 140, 121, 0}};

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const int low = cases[i].frequency < 3000;
        aic_ap_config c = configuration(low ? 5180 : 2437, low ? 2 : 0);
        aic_ap_channel to;
        const uint8_t *e, *at[5];
        const uint8_t *body;
        size_t length;
        world *w;

        c.modes = AIC_MODE_HT | AIC_MODE_VHT;
        w = world_running(&c);
        memset(&to, 0, sizeof(to));
        to.channel.frequency = cases[i].frequency;
        to.channel.band = (uint8_t)!low;
        to.width = cases[i].width;
        to.center1 = aic_channel_center(to.channel.frequency, to.width);
        CHECK(!aic_ap_move(&w->ap, &to, 7));
        settle(w);
        body = w->beacon_bytes + 36;
        length = w->beacon_length - 36;
        e = element(body, length, 37);
        CHECK(e && e[1] == 3 && !e[2] && e[3] == cases[i].number && e[4] == 7);
        e = element(body, length, 60);
        CHECK(e && e[1] == 4 && !e[2] && e[3] == cases[i].operating &&
              e[4] == cases[i].number && e[5] == 7);
        /* After the TIM, between RSN and HT capabilities. */
        at[0] = element(body, length, 37);
        at[1] = element(body, length, 48);
        at[2] = e;
        at[3] = element(body, length, 45);
        at[4] = element(body, length, 127);
        for (int k = 1; k < 5; k++)
            CHECK(at[k - 1] && at[k - 1] < at[k]);
        e = element(body, length, 62);
        CHECK(!e == !cases[i].second && (!e || e[2] == cases[i].second));
        e = element(body, length, 196);
        CHECK(!e == (cases[i].width != 2));
        CHECK(!e || (e[2] == 194 && e[4] == 1 &&
                     e[5] == (to.center1 - 5000) / 5));
        world_end(w);
    }
}

/* Questions about a station: one answer each, whatever happens. */
static void test_query(void)
{
    aic_ap_config c = configuration(5180, 2);
    world *w;
    uint8_t mac[6];
    int a, b;

    for (int marker = 0; marker < 2; marker++) {
        c.station_marker = (uint8_t)marker;
        w = world_new(&c);
        CHECK(aic_ap_query(&w->ap, 1) == AIC_AP_E_STATE);
        CHECK(!aic_ap_start(&w->ap));
        settle(w);
        CHECK(aic_ap_query(&w->ap, 1) == AIC_AP_E_STATE);
        CHECK(aic_ap_query(&w->ap, GROUP) == AIC_AP_E_STATE);
        CHECK(aic_ap_query(&w->ap, 0xff) == AIC_AP_E_STATE);
        a = join(w, 1, Q_WMM | Q_HT);
        b = join(w, 2, Q_WMM);

        CHECK(!query(w, a) && w->outstanding);
        CHECK(query(w, a) == AIC_AP_E_BUSY && query(w, b) == AIC_AP_E_BUSY);
        settle(w);
        CHECK(w->infos == 1 && w->known_infos == 1 && w->info_station == a);
        CHECK(w->info.format == 2 && w->info.mcs == 7 && w->info.width == 1 &&
              w->info.tx_rate == 1500 && w->info.rssi == -50);
        w->cut_info = 1;
        CHECK(!query(w, b));
        settle(w);
        CHECK(w->infos == 2 && w->known_infos == 1 && w->info_station == b);

        /* Behind a request that is outstanding. */
        CHECK(!aic_ap_move(&w->ap, &c.channel, 3));
        CHECK(!query(w, b) && w->id != AIC_MM_GET_STA_INFO_REQ);
        settle(w);
        CHECK(w->infos == 3 && w->known_infos == 2);

        /* It leaves with the question under way. The late answer belongs to
         * nobody, also when the next question already waits. */
        mac_of(1, mac);
        CHECK(!query(w, a));
        CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
        CHECK(w->infos == 4 && w->known_infos == 2 && w->info_station == a);
        CHECK(query(w, a) == AIC_AP_E_STATE);
        CHECK(!query(w, b));
        answer(w);
        CHECK(w->infos == 4 && w->id == AIC_MM_GET_STA_INFO_REQ &&
              w->request[0] == b);
        settle(w);
        CHECK(w->infos == 5 && w->known_infos == 3 && w->info_station == b);
        acknowledge(w, 1);
        settle(w);

        /* The end of the access point, by a stop and by a failure. */
        CHECK(!query(w, b));
        if (marker) {
            CHECK(!aic_ap_stop(&w->ap));
        } else {
            aic_ap_on_bus_error(&w->ap);
            CHECK(aic_ap_query(&w->ap, (uint8_t)b) == AIC_AP_E_DEAD);
            w->outstanding = 0;
        }
        CHECK(w->infos == 6 && w->known_infos == 3);
        world_end(w);
    }

    /* The bus refuses the question: the answer comes during the call. */
    w = world_running(&c);
    a = join(w, 1, Q_WMM);
    w->refuse = 1;
    CHECK(!query(w, a));
    CHECK(w->infos == 1 && !w->known_infos && w->failed == 1);
    world_end(w);
}

/* Something changes while an older template is on its way to the firmware. */
static void test_overtaken(void)
{
    aic_ap_config c = configuration(5180, 2);
    static const uint8_t first[] = {7, 6, 'D', 'E', ' ', 1, 13, 20};
    static const uint8_t second[] = {7, 6, 'F', 'R', ' ', 1, 13, 20};
    aic_ap_channel to;
    const uint8_t *e;

    CHECK(!aic_ap_choose(channels, CHANNELS, 2437, 0, NULL, 0, &to));
    /* 0: the template is sent, 1: it is being activated */
    for (int late = 0; late < 2; late++) {
        for (int move = 0; move < 2; move++) {
            world *w = world_running(&c);

            CHECK(!aic_ap_set_ies(&w->ap, 0, first, sizeof(first)));
            CHECK(w->id == AIC_APM_SET_BEACON_IE_REQ);
            if (late)
                answer(w);
            CHECK(!late || w->id == AIC_MM_BCN_CHANGE_REQ);
            if (move)
                CHECK(!aic_ap_move(&w->ap, &to, 4));
            else
                CHECK(!aic_ap_set_ies(&w->ap, 0, second, sizeof(second)));
            settle(w);
            e = element(w->beacon_bytes + 36, w->beacon_length - 36, 7);
            CHECK(e && e[2] == (move ? 'D' : 'F'));
            CHECK(!w->last_csa == !move && !w->ap.beacon_due);
            CHECK(!move || w->beacon_bytes[w->last_csa] == 4);
            world_end(w);
        }
    }
}

/* The association response: the caller's elements, and one element with the
 * extended capabilities, whoever brings it. */
static void test_response(void)
{
    static const uint8_t ies[] = {221, 4, 1, 2, 3, 4, 127, 2, 0x10, 9,
                                  221, 4, 5, 6, 7, 8};
    aic_ap_config c = configuration(5180, 2);
    uint8_t mac[6];

    mac_of(1, mac);
    for (int kind = 0; kind < 4; kind++) {
        world *w = world_running(&c);
        const uint8_t *body, *e, *ht;
        const int refused = kind == 3, given = kind != 1;
        size_t length;

        air_authenticate(w, 1);
        air_request(w, 1, kind == 2 ? 0 : Q_WMM | Q_HT | Q_VHT);
        w->asked[1] = 2;
        CHECK(!aic_ap_associate(&w->ap, mac, refused ? 30 : 0,
                                given ? ies : NULL, given ? sizeof(ies) : 0));
        settle(w);
        CHECK(w->frame[0] == 0x10);
        body = w->frame + 30;
        length = w->length - 30;
        e = element(body, length, 127);
        CHECK(e && element(e + 2 + e[1], length - (size_t)(e - body) - 2 - e[1],
                           127) == NULL);
        if (refused) /* as given */
            CHECK(e[1] == 2 && e[2] == 0x10 && e[3] == 9);
        else if (given)
            CHECK(e[1] == 2 && e[2] == 0x14 && e[3] == 9);
        else
            CHECK(e[1] == 1 && e[2] == 4);
        ht = element(body, length, 61);
        CHECK(!ht == (refused || kind == 2));
        CHECK(!ht || (ht < e && e < element(body, length, 191)));
        if (given)
            CHECK(!memcmp(w->frame + w->length - 6, ies + 10, 6));
        acknowledge(w, 1);
        settle(w);
        world_end(w);
    }
}

/* A move to the other band as the Windows layer does it: all stations are
 * sent away right before it, or the silent ones some time after it. */
static void test_move_and_disconnect(void)
{
    aic_ap_config c = configuration(5180, 2);
    aic_ap_channel to;
    uint8_t mac[6], p[3] = {VIF, 0, 2};

    CHECK(!aic_ap_choose(channels, CHANNELS, 2437, 0, NULL, 0, &to));
    for (int before = 0; before < 2; before++) {
        world *w = world_running(&c);
        const int a = join(w, 1, Q_WMM | Q_HT);
        int frames, lefts;

        join(w, 2, Q_WMM);
        give_key(w, 1);
        CHECK(!query(w, a));
        frames = w->frames;
        lefts = w->lefts;
        if (before) {
            CHECK(!aic_ap_disconnect(&w->ap, all, 4));
            CHECK(w->frames == frames + 1 && w->frame[0] == 0xc0 &&
                  !memcmp(w->frame + 4, all, 6) && w->lefts == lefts + 2);
            CHECK(w->infos == 1 && !w->known_infos);
        }
        CHECK(!aic_ap_move(&w->ap, &to, 5));
        settle(w);
        CHECK(w->beacon_bytes[w->last_csa] == 5 && w->last_extended);
        CHECK(w->stations[a].used == !before);
        if (before) /* back at once, on the old channel */
            join(w, 1, Q_WMM);
        aic_ap_on_event(&w->ap, AIC_MM_CSA_FINISH_IND, p, 3);
        settle(w);
        CHECK(w->moves == 1 && w->move_ok && !w->last_csa);
        mac_of(1, mac);
        CHECK(!aic_ap_disconnect(&w->ap, mac, 4));
        CHECK(aic_ap_disconnect(&w->ap, mac, 4) == AIC_AP_E_STATE);
        CHECK(w->frame[0] == 0xc0 && !w->linked[1]);
        pass(w, AIC_AP_FAREWELL_MS); /* it is gone: no acknowledgement */
        settle(w);
        CHECK(!station(w, 1) && w->ap.state == AIC_AP_RUNNING);
        join(w, 1, Q_WMM);
        world_end(w);
    }
}

/* Some stations are sent away one by one, then the move starts: they are gone
 * long before it ends, answered or not, and the others stay. */
static void test_move_without_some(void)
{
    aic_ap_config c = configuration(5180, 2);
    aic_ap_channel to;
    uint8_t mac[6], p[3] = {VIF, 0, 2};
    uint32_t token;
    world *w = world_running(&c);
    int index[4], requests;

    CHECK(!aic_ap_choose(channels, CHANNELS, 2437, 0, NULL, 0, &to));
    for (int n = 1; n < 4; n++) {
        /* The first is the only one without HT: the beacon changes as well
         * when it goes, right in front of the announcement. */
        index[n] = join(w, n, n == 1 ? Q_WMM : Q_WMM | Q_HT);
        give_key(w, n);
    }
    mac_of(1, mac);
    CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
    token = w->token;
    CHECK(token && w->frame[0] == 0xc0 && w->station == index[1]);
    mac_of(2, mac);
    CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
    CHECK(w->token && w->token != token && w->station == index[2]);
    CHECK(!aic_ap_move(&w->ap, &to, 5));
    settle(w);
    /* The announcement does not wait for them, and they still have their
     * entries for the frames under way. */
    CHECK(w->last_csa && w->beacon_bytes[w->last_csa] == 5);
    CHECK(w->stations[index[1]].used && w->stations[index[2]].used);
    requests = w->changes;
    aic_ap_on_sent(&w->ap, token, 1);
    settle(w);
    CHECK(!w->stations[index[1]].used && w->stations[index[2]].used);
    pass(w, AIC_AP_FAREWELL_MS);
    settle(w);
    CHECK(!w->stations[index[2]].used && w->stations[index[3]].used);
    CHECK(w->changes == requests); /* the count goes on */
    aic_ap_on_event(&w->ap, AIC_MM_CSA_FINISH_IND, p, 3);
    settle(w);
    CHECK(w->moves == 1 && w->move_ok && w->linked[3]);
    CHECK(!w->linked[1] && !w->linked[2]);
    world_end(w);
}

/* A station that dozes does not hear the first farewell. */
static void test_farewell(void)
{
    aic_ap_config c = configuration(5180, 2);
    uint8_t mac[6], f[64];
    world *w = world_running(&c);
    uint32_t token;

    mac_of(1, mac);
    for (int kind = 0; kind < 7; kind++) {
        const int index = join(w, 1, Q_WMM);
        const uint32_t start = w->now = kind == 6 ? 0xffffff80u : w->now + 1;
        int frames;

        give_key(w, 1);
        settle(w);
        /* Windows gives no reason, and 0 is not one. */
        CHECK(!aic_ap_disconnect(&w->ap, mac, kind ? 5 : 0));
        CHECK(get16(w->frame + 24) == (kind ? 5u : 3u) && w->station == index);
        CHECK(w->left_reason == (kind ? 5 : 0) && !w->linked[1]);
        CHECK(w->timer == AIC_AP_FAREWELL_MS);
        /* A request for a frame changes nothing while one is under way. */
        frames = w->frames;
        ask(w, index, 1, 0);
        CHECK(w->frames == frames);
        settle(w); /* the beacon changes without its only old station */
        token = w->token;
        w->now += 10;
        acknowledge(w, 0);
        CHECK(w->outstanding && w->id == AIC_ME_TRAFFIC_IND_REQ);
        settle(w);
        CHECK(w->stations[index].waits == 1 && w->frames == frames);
        CHECK(w->timer == AIC_AP_FAREWELL_AGAIN_MS);
        switch (kind) {
        case 0:
        case 1: /* it asks for the frame that waits */
            ask(w, index, 1, kind);
            CHECK(w->frames == frames + 1 && w->frame[0] == 0xc0);
            CHECK(w->released == -1);
            acknowledge(w, 1);
            break;
        case 2: /* it is awake without a word */
            pass(w, AIC_AP_FAREWELL_AGAIN_MS - 1);
            CHECK(w->frames == frames);
            pass(w, 1);
            CHECK(w->frames == frames + 1);
            aic_ap_on_sent(&w->ap, token, 1); /* that one is over */
            CHECK(w->stations[index].used && station(w, 1)->armed);
            acknowledge(w, 0);
            pass(w, AIC_AP_FAREWELL_AGAIN_MS);
            CHECK(w->frames == frames + 2);
            acknowledge(w, 1);
            break;
        case 3: /* it comes back, so it knows */
            air_authenticate(w, 1);
            CHECK(w->frames == frames);
            break;
        case 4: /* it leaves by itself */
            header(f, 0xc0, mac);
            f[24] = 3;
            aic_ap_on_frame(&w->ap, f, 26);
            break;
        case 5: /* the access point stops */
            CHECK(!aic_ap_stop(&w->ap));
            settle(w);
            CHECK(w->stopped == 1 && !w->stations[index].used);
            CHECK(!aic_ap_start(&w->ap));
            break;
        default: /* it never answers */
            while (station(w, 1)) {
                CHECK(w->now - start < AIC_AP_FAREWELL_MS);
                pass(w, w->timer);
                if (w->token)
                    acknowledge(w, 0);
                settle(w);
            }
            CHECK(w->now - start == AIC_AP_FAREWELL_MS);
            CHECK(w->frames - frames <=
                  AIC_AP_FAREWELL_MS / AIC_AP_FAREWELL_AGAIN_MS);
            break;
        }
        settle(w);
        CHECK(!station(w, 1) && !w->stations[index].used && !w->timer);
    }
    world_end(w);
}

/* How long a deaf station is told to leave, and that the beacon calls it all
 * the time. */
static void test_farewell_time(void)
{
    static const struct {
        uint32_t listen, interval, time;
    } t[] = {{0, 100, AIC_AP_FAREWELL_MS},      {1, 100, AIC_AP_FAREWELL_MS},
             {10, 100, AIC_AP_FAREWELL_MS},     {12, 100, AIC_AP_FAREWELL_MS},
             {13, 100, 1536},                   {20, 100, 2252},
             {27, 100, 2969},                   {28, 100, AIC_AP_FAREWELL_MAX_MS},
             {256, 100, AIC_AP_FAREWELL_MAX_MS},
             {65534, 64, AIC_AP_FAREWELL_MAX_MS},
             {65535, 65535, AIC_AP_FAREWELL_MAX_MS},
             {10, 200, 2457}};
    uint8_t mac[6];

    mac_of(1, mac);
    for (size_t i = 0; i < 2 * sizeof(t) / sizeof(t[0]); i++) {
        const size_t k = i / 2;
        aic_ap_config c = configuration(5180, 2);
        uint32_t start;
        world *w;
        int index, traffics;

        c.beacon_interval = (uint16_t)t[k].interval;
        w = world_running(&c);
        w->listen = t[k].listen;
        index = join(w, 1, Q_WMM | Q_HT | (i & 1 ? Q_AGAIN : 0));
        start = w->now;
        traffics = w->traffics;
        CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
        settle(w);
        CHECK(w->timer == t[k].time);
        while (station(w, 1)) {
            if (w->token)
                acknowledge(w, 0);
            settle(w);
            CHECK(!station(w, 1) || w->stations[index].waits == 1);
            CHECK(w->traffics == traffics + 1 || !station(w, 1));
            if (station(w, 1))
                pass(w, w->timer);
            if (w->now - start >= t[k].time)
                settle(w);
        }
        CHECK(w->now - start == t[k].time);
        CHECK(w->traffics == traffics + 2 && !w->stations[index].used);
        world_end(w);
    }
}

/* Every length of a good frame, and frames with one wrong byte. */
static void test_malformed(void)
{
    aic_ap_config c = configuration(5180, 2);
    world *w = world_running(&c);
    uint8_t f[256], *exact;
    size_t length;

    for (int n = 0; n < 2; n++) {
        air_authenticate(w, 1);
        length = make_request(w, f, 1, Q_WMM | Q_HT | Q_VHT | Q_OPMODE |
                                           (n ? Q_AGAIN : 0));
        for (size_t i = 0; i < length; i++) {
            const int asks = w->asks;

            exact = malloc(i ? i : 1); /* so that every read is checked */
            memcpy(exact, f, i);
            aic_ap_on_frame(&w->ap, exact, i);
            free(exact);
            if (w->asks != asks) { /* cut behind an element: valid */
                pass(w, AIC_AP_DECISION_MS);
                w->asked[1] = 0;
                air_authenticate(w, 1);
            }
        }
        for (int i = 0; i < 20000; i++) {
            uint8_t mac[6];

            exact = malloc(length);
            memcpy(exact, f, length);
            for (uint32_t k = 1 + rnd(3); k; k--) {
                const uint32_t at = rnd(2) ? rnd((uint32_t)length)
                                           : 24 + rnd((uint32_t)length - 24);

                exact[at] = (uint8_t)rnd(256);
            }
            memcpy(mac, exact + 10, 6);
            mac_of(1, exact + 10); /* the other side knows only these */
            aic_ap_on_frame(&w->ap, exact, length);
            free(exact);
            if (w->asked[1]) {
                pass(w, AIC_AP_DECISION_MS);
                w->asked[1] = 0;
            }
            air_authenticate(w, 1);
        }
    }
    settle(w);
    aic_ap_on_frame(&w->ap, NULL, 100);
    CHECK(w->ap.state == AIC_AP_RUNNING);
    world_end(w);
}

/* What the other tests do not reach. */
static void test_rest(void)
{
    aic_ap_config c = configuration(5180, 2);
    uint8_t ies[AIC_AP_IES] = {221, 0}, f[128], mac[6], *exact;
    world *w;
    size_t length;
    int index, frames;

    /* The longest template that fits into the smaller buffer of PCIe fits
     * also with the announcement of a channel switch. */
    c.abi = AIC_ABI_PCIE;
    memset(c.ssid.bytes, 'x', 32);
    c.ssid.length = 32;
    w = world_running(&c);
    ies[1] = AIC_AP_IES - 2 - 6;
    CHECK(aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, AIC_AP_IES - 6) ==
          AIC_AP_E_PARAMETER);
    ies[1]--;
    CHECK(!aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, AIC_AP_IES - 7));
    settle(w);
    length = w->beacon_length;
    CHECK(length + 21 == AIC_BEACON_MAX_PCIE);
    CHECK(!aic_ap_move(&w->ap, &c.channel, 3));
    settle(w);
    CHECK(w->beacon_length == length + 21);
    /* An action frame for the layer above. */
    mac_of(1, mac);
    header(f, 0xd0, mac);
    f[24] = 4;
    aic_ap_on_frame(&w->ap, f, 26);
    CHECK(w->actions == 1);
    f[4] ^= 4; /* for somebody else */
    aic_ap_on_frame(&w->ap, f, 26);
    CHECK(w->actions == 1);

    /* The farewell cannot be sent: tried again until the time is over. */
    index = join(w, 1, Q_WMM);
    w->refuse_frames = 1;
    frames = w->frames;
    CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
    for (int i = 0; station(w, 1); i++) {
        CHECK(w->stations[index].used);
        settle(w);
        CHECK(i < 40 && w->timer && w->timer <= AIC_AP_FAREWELL_AGAIN_MS);
        pass(w, w->timer);
        settle(w);
    }
    CHECK(w->frames - frames == AIC_AP_FAREWELL_MS / AIC_AP_FAREWELL_AGAIN_MS);
    w->refuse_frames = 0;

    /* Confirmations that make no sense: malformed, or the entry of another
     * station. That station keeps its place. */
    index = join(w, 1, Q_WMM);
    for (int kind = 0; kind < 3; kind++) {
        uint8_t p[4] = {(uint8_t)(kind == 2 ? GROUP : index), 0, 0, 0};

        air_authenticate(w, 2);
        air_request(w, 2, 0);
        CHECK(!decide(w, 2, 0) && w->id == AIC_ME_STA_ADD_REQ);
        w->outstanding = 0;
        aic_ap_on_event(&w->ap, AIC_ME_STA_ADD_CFM, p, kind ? 4 : 1);
        CHECK(get16(w->frame + 26) == 17);
        acknowledge(w, 1);
        CHECK(!w->done_ok && !station(w, 2) && !w->outstanding);
        CHECK(w->linked[1] && w->stations[index].used);
    }
    /* A service period is cut short by dropped frames, or by our absence. */
    doze(w, index, 1);
    for (int i = 0; i < 4; i++)
        CHECK(!aic_ap_queue(&w->ap, (uint8_t)index, 0));
    ask(w, index, 0, 0);
    CHECK(w->released == 4);
    aic_ap_drop(&w->ap, (uint8_t)index, 0, 3);
    CHECK(aic_ap_take(&w->ap, (uint8_t)index, 0) == 0);
    CHECK(!aic_ap_queue(&w->ap, (uint8_t)index, 0));
    ask(w, index, 1, 0);
    CHECK(w->released == 1);
    ask(w, index, 0xff, 1);
    CHECK(w->released == 0 && w->release_uapsd == 1);
    settle(w);

    /* Probe requests of every length and with any content. */
    memset(f, 0, sizeof(f));
    mac_of(9, mac);
    length = header(f, 0x40, mac);
    memcpy(f + 16, all, 6);
    f[length++] = 0;
    f[length++] = 32;
    memset(f + length, 'x', 32);
    length += 32;
    f[length++] = 1;
    f[length++] = 2;
    f[length++] = 12;
    f[length++] = 24;
    f[length++] = 3;
    f[length++] = 1;
    f[length++] = 36;
    frames = w->frames;
    aic_ap_on_frame(&w->ap, f, length);
    CHECK(w->frames == frames + 1 && w->frame[0] == 0x50);
    for (int i = 0; i < 20000; i++) {
        const size_t part = i < (int)length ? (size_t)i
                                            : 24 + rnd((uint32_t)length - 23);

        exact = malloc(part ? part : 1);
        memcpy(exact, f, part);
        if (i >= (int)length && part > 24) {
            const uint32_t at = 24 + rnd((uint32_t)part - 24);

            exact[at] = (uint8_t)rnd(256);
        }
        w->now += 20;
        aic_ap_on_frame(&w->ap, exact, part);
        free(exact);
    }
    settle(w);
    CHECK(w->ap.dropped > 1000);
    world_end(w);
}

/* Order and time: late results, repetitions, and one thing during another. */
static void test_order(void)
{
    static const uint8_t key[16] = {0x5a, 0xa5, 0x5a};
    aic_ap_config c = configuration(5180, 2);
    uint8_t mac[6], other[6], f[256], ies[12] = {221, 10}, *exact;
    world *w;
    uint32_t old;
    size_t length;
    int index, frames, changes;

    /* The result of an old frame must not count for the next station that
     * gets the same place. */
    c.max_stations = 1;
    w = world_running(&c);
    air_authenticate(w, 1);
    air_request(w, 1, 0);
    CHECK(!decide(w, 1, 30));
    old = w->token;
    w->token = 0;
    pass(w, AIC_AP_ANSWER_MS + 500); /* also later than expected */
    CHECK(w->dones == 1 && !station(w, 1));
    air_authenticate(w, 2);
    air_request(w, 2, 0);
    CHECK(!decide(w, 2, 0));
    settle(w);
    CHECK(w->token && w->token != old);
    aic_ap_on_sent(&w->ap, old, 1);
    CHECK(w->dones == 1 && !w->linked[2]);
    acknowledge(w, 1);
    CHECK(w->linked[2]);
    /* The place is taken until the firmware has forgotten the station. */
    mac_of(2, mac);
    CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
    acknowledge(w, 1);
    settle(w);
    air_authenticate(w, 1);
    air_request(w, 1, 0);
    CHECK(!decide(w, 1, 0) && w->outstanding);
    mac_of(1, mac);
    CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
    air_authenticate(w, 2);
    CHECK(w->frame[0] == 0xb0 && get16(w->frame + 28) == 17);
    settle(w);
    join(w, 2, 0);
    world_end(w);

    /* A decision ends the wait for it, however long the firmware takes. */
    c.max_stations = 4;
    w = world_running(&c);
    w->now = 0xffffff00; /* and the clock may wrap */
    air_authenticate(w, 1);
    air_request(w, 1, 0);
    CHECK(!decide(w, 1, 0));
    pass(w, AIC_AP_DECISION_MS + 1);
    CHECK(!w->dones && station(w, 1)->state == AIC_PEER_ADDING);
    settle(w);
    acknowledge(w, 1);
    CHECK(w->linked[1]);
    index = station(w, 1)->index;

    /* The key of a station that leaves does not stay in memory. */
    mac_of(1, mac);
    CHECK(!aic_ap_add_key(&w->ap, NULL, 1, AIC_SUITE_CCMP, key, 16));
    CHECK(!aic_ap_add_key(&w->ap, mac, 0, AIC_SUITE_CCMP, key, 16));
    CHECK(!memcmp(station(w, 1)->key, key, 3));
    CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
    CHECK(station(w, 1) && !station(w, 1)->key[0]);
    /* Its farewell is not cut short by one to everybody. */
    settle(w);
    CHECK(!aic_ap_disconnect(&w->ap, all, 3));
    CHECK(!w->outstanding && w->stations[index].used);
    acknowledge(w, 1);
    settle(w);
    CHECK(!w->stations[index].used);

    /* Only the first two steps: a data frame brings a rejection. */
    air_authenticate(w, 1);
    aic_ap_on_stray(&w->ap, mac);
    CHECK(w->frame[0] == 0xc0 && get16(w->frame + 24) == 7);
    /* The one that has waited longest makes room. */
    for (int n = 2; n < 5; n++) {
        w->now += 10;
        air_authenticate(w, n);
    }
    w->now += 10;
    air_authenticate(w, 1); /* again: now 2 is the oldest */
    w->now += 10;
    air_authenticate(w, 5);
    CHECK(station(w, 1) && !station(w, 2) && station(w, 3) &&
          station(w, 4) && station(w, 5));

    /* Asleep in an earlier attempt, awake in this one. */
    for (int kind = 0; kind < 2; kind++) {
        air_authenticate(w, 1);
        air_request(w, 1, 0);
        CHECK(!decide(w, 1, 0));
        for (int i = 0; i < 32 && !kind; i++)
            doze(w, i, 1);
        w->status = !kind;
        settle(w);
        acknowledge(w, 1);
        settle(w);
    }
    CHECK(w->linked[1] && !station(w, 1)->sleep.asleep);
    index = station(w, 1)->index;
    /* A repeated report changes nothing, waking up ends all waiting. */
    doze(w, index, 1);
    CHECK(!aic_ap_queue(&w->ap, (uint8_t)index, 0));
    CHECK(!aic_ap_queue(&w->ap, (uint8_t)index, 0));
    doze(w, index, 1);
    CHECK(w->slept == 1);
    ask(w, index, 5, 0);
    CHECK(w->released == 2); /* not more than there are */
    doze(w, index, 0);
    doze(w, index, 1);
    ask(w, index, 1, 0);
    CHECK(w->released == -1 && w->slept == 2 && w->woke == 1);
    settle(w);

    /* New elements while the firmware takes over the last ones. */
    changes = w->changes;
    CHECK(!aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, 12));
    answer(w);
    CHECK(w->id == AIC_MM_BCN_CHANGE_REQ && w->outstanding);
    ies[2] = 0x77;
    CHECK(!aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, 12));
    settle(w);
    CHECK(w->changes == changes + 2);
    CHECK(!memcmp(w->beacon_bytes + w->beacon_length - 12, ies, 12));
    /* While a channel switch is announced they have to wait. */
    CHECK(!aic_ap_move(&w->ap, &c.channel, 3));
    settle(w);
    changes = w->changes;
    ies[2] = 0x78;
    CHECK(!aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, 12));
    CHECK(!w->outstanding && w->changes == changes);
    f[0] = VIF;
    f[1] = 0;
    f[2] = CONTEXT;
    aic_ap_on_event(&w->ap, AIC_MM_CSA_FINISH_IND, f, 3);
    settle(w);
    CHECK(w->changes == changes + 1 && w->move_ok);
    CHECK(!memcmp(w->beacon_bytes + w->beacon_length - 12, ies, 12));
    /* No traffic during the switch. */
    f[1] = 0;
    aic_ap_on_event(&w->ap, AIC_MM_CSA_TRAFFIC_IND, f, 2);
    CHECK(!w->on);
    f[1] = 1;
    aic_ap_on_event(&w->ap, AIC_MM_CSA_TRAFFIC_IND, f, 2);
    CHECK(w->on);
    /* The end is announced to the stations that are there. */
    frames = w->frames;
    CHECK(!aic_ap_stop(&w->ap));
    CHECK(w->frames == frames + 1 && w->frame[0] == 0xc0 &&
          !memcmp(w->frame + 4, all, 6) && w->station == GROUP);
    world_end(w);

    /* What a station claims counts only with what it needs for it. */
    w = world_running(&c);
    join(w, 1, Q_HT | Q_VHT | Q_OPMODE);
    CHECK(!station(w, 1)->request.flags);
    join(w, 2, Q_WMM | Q_VHT | Q_OPMODE);
    CHECK(station(w, 2)->request.flags == AIC_PEER_QOS);
    join(w, 3, Q_WMM | Q_HT | Q_OPMODE);
    CHECK(station(w, 3)->request.flags == (AIC_PEER_QOS | AIC_PEER_HT));
    /* Elements that are too short, at the very end of the buffer. */
    for (int kind = 0; kind < 3; kind++) {
        static const uint8_t tail[3][6] = {
            {221, 4, 0, 0x50, 0xf2, 2}, {199, 0}, {45, 1, 0xff}};
        static const uint8_t tails[3] = {6, 2, 3};

        air_authenticate(w, 4);
        length = make_request(w, f, 4, kind ? Q_WMM | Q_HT | Q_VHT : 0);
        if (kind == 2)
            length = make_request(w, f, 4, Q_WMM);
        exact = malloc(length + tails[kind]);
        memcpy(exact, f, length);
        memcpy(exact + length, tail[kind], tails[kind]);
        aic_ap_on_frame(&w->ap, exact, length + tails[kind]);
        free(exact);
        CHECK(w->asked[4] == 1);
        CHECK(station(w, 4)->request.flags ==
              (kind == 0 ? 0u : kind == 2 ? (uint32_t)AIC_PEER_QOS :
               (uint32_t)(AIC_PEER_QOS | AIC_PEER_HT | AIC_PEER_VHT)));
        CHECK(!decide(w, 4, 30));
        acknowledge(w, 1);
    }
    for (length = 0; length < 30; length++) { /* authentication, cut */
        mac_of(6, mac);
        memset(f, 0, 30);
        header(f, 0xb0, mac);
        f[26] = 1;
        exact = malloc(length + 1);
        memcpy(exact + 1, f, length);
        aic_ap_on_frame(&w->ap, exact + 1, length);
        free(exact);
        CHECK(!station(w, 6));
    }
    world_end(w);

    /* A station of 802.11g with short slots asks for nothing special. */
    c = configuration(2437, 0);
    c.allow_cck = 1;
    w = world_running(&c);
    join(w, 1, Q_CCK | Q_LONG); /* sets both, and another one ends it */
    settle(w);
    mac_of(1, other);
    CHECK(!aic_ap_disconnect(&w->ap, other, 3));
    acknowledge(w, 1);
    settle(w);
    changes = w->changes;
    air_authenticate(w, 2);
    length = make_request(w, f, 2, Q_CCK | Q_WMM | Q_HT);
    f[length++] = 50;
    f[length++] = 1;
    f[length++] = 12;
    aic_ap_on_frame(&w->ap, f, length);
    CHECK(!decide(w, 2, 0));
    settle(w);
    acknowledge(w, 1);
    settle(w);
    CHECK(w->linked[2] && w->changes == changes);
    world_end(w);

    /* Refused by the firmware, and then a stop: that is what is reported. */
    w = world_new(&c);
    CHECK(!aic_ap_start(&w->ap));
    answer(w);
    answer(w);
    w->status = 8;
    answer(w);
    CHECK(w->outstanding && !aic_ap_stop(&w->ap));
    settle(w);
    CHECK(w->stopped == 1 && !w->started);
    world_end(w);
}

/* Everything in any order. */
/* again: also moves right behind another one, before the beacon without counts
 * has gone to the firmware. */
static void test_random(int again)
{
    static const uint16_t frequencies[] = {2437, 5180, 5200, 5745};
    unsigned long associations = 0, failures = 0, informed = 0;

    for (int round = 0; round < 3000; round++) {
        const uint16_t frequency = frequencies[rnd(4)];
        aic_ap_config c = configuration(frequency, (uint8_t)rnd(3));
        world *w;
        int keys = 0, moves = 0, starts = 0, stops = 0, fragile = !rnd(4);
        uint8_t mac[6], p[16];

        c.protect = (uint8_t)rnd(2);
        c.allow_cck = (uint8_t)rnd(2);
        c.max_stations = (uint8_t)rnd(17);
        c.station_marker = (uint8_t)rnd(2);
        c.abi = (aic_abi)rnd(4);
        w = world_new(&c);
        for (int step = 0; step < 400; step++) {
            const int n = (int)rnd(rnd(4) ? 5 : MACS);
            const int index = (int)rnd(AIC_STATION_MAX);
            int how;
            uint32_t a, b, d;
            aic_ap_channel to;

            mac_of(n, mac);
            switch (rnd(25)) {
            case 0:
                if (!aic_ap_start(&w->ap))
                    starts++;
                break;
            case 1:
                if (!rnd(12) && !aic_ap_stop(&w->ap))
                    stops++;
                break;
            case 2: case 3: case 4: case 5: case 6:
                if (w->outstanding) {
                    w->status = !rnd(12);
                    answer(w);
                }
                break;
            case 7: case 8:
                air_authenticate(w, n);
                break;
            case 9: case 10: case 11:
                how = (int)rnd(rnd(4) ? 128 : 512);
                how &= ~(rnd(4) ? Q_CCK : 0);
                air_request(w, n, how);
                break;
            case 12: case 13: case 14:
                for (int i = 0; i < MACS; i++)
                    if (w->asked[i] == 1)
                        decide(w, i, rnd(8) ? 0 : 30);
                break;
            case 15: case 16:
                if (w->token)
                    acknowledge(w, rnd(8) != 0);
                break;
            case 17:
                aic_ap_disconnect(&w->ap, rnd(20) ? mac : all, 3);
                break;
            case 18:
                a = rnd(3);
                b = rnd(4);
                keys += !aic_ap_add_key(&w->ap, a ? mac : NULL, (uint8_t)b,
                                        AIC_SUITE_CCMP, w->frame, 16);
                break;
            case 19:
                if ((again || !w->plain_owed) &&
                    !aic_ap_choose(channels, CHANNELS, frequencies[rnd(4)], 2,
                                   NULL, 0, &to))
                    moves += !aic_ap_move(&w->ap, &to, (uint8_t)rnd(5));
                p[0] = (uint8_t)rnd(5);
                p[1] = (uint8_t)rnd(2);
                p[2] = (uint8_t)rnd(3);
                aic_ap_on_event(&w->ap, AIC_MM_CSA_FINISH_IND, p, 3);
                break;
            case 20:
                a = rnd(4); /* the order of arguments is not defined */
                b = rnd(2);
                doze(w, a ? index : GROUP, (int)b);
                a = rnd(256);
                b = rnd(2);
                ask(w, index, (int)a, (int)b);
                break;
            case 21:
                aic_ap_queue(&w->ap, (uint8_t)index, (uint8_t)rnd(256));
                aic_ap_take(&w->ap, (uint8_t)index, (uint8_t)rnd(256));
                a = rnd(256);
                b = rnd(4);
                aic_ap_drop(&w->ap, (uint8_t)index, (uint8_t)a, b);
                break;
            case 22:
                /* Any message with any content, but no confirmation. */
                for (size_t i = 0; i < sizeof(p); i++)
                    p[i] = (uint8_t)rnd(rnd(2) ? 4 : 256);
                {
                    static const uint16_t ids[] = {
                        AIC_MM_PS_CHANGE_IND, AIC_MM_TRAFFIC_REQ_IND,
                        AIC_MM_APM_STALOSS_IND, AIC_MM_CHANNEL_PRE_SWITCH_IND,
                        AIC_MM_CHANNEL_SWITCH_IND, AIC_MM_CSA_TRAFFIC_IND,
                        AIC_MM_CSA_FINISH_IND, AIC_MM_P2P_VIF_PS_CHANGE_IND};

                    d = rnd(8);
                    aic_ap_on_event(&w->ap, ids[d], p, rnd(17));
                }
                break;
            case 23:
                w->cut_info = !rnd(8);
                query(w, index);
                for (int i = 0; i < MACS; i++) {
                    const aic_ap_station *s = station(w, i);

                    if (s && s->announced && !rnd(4))
                        query(w, s->index);
                }
                break;
            default:
                if (fragile && !rnd(40)) {
                    if (rnd(2))
                        aic_ap_on_bus_error(&w->ap);
                    else
                        pass(w, AIC_AP_COMMAND_MS);
                    break;
                }
                w->now += rnd(2) ? rnd(50) : rnd(1500);
                if (fragile || !w->outstanding || w->timer > 1500)
                    aic_ap_on_timeout(&w->ap);
                break;
            }
            CHECK(w->stopped + w->failed <= starts);
        }
        associations += (unsigned long)w->dones;
        failures += (unsigned long)w->failed;
        if (w->ap.state != AIC_AP_FAILED && w->ap.state != AIC_AP_STOPPED &&
            !w->ap.stop_requested)
            CHECK(!aic_ap_stop(&w->ap) && ++stops);
        settle(w);
        CHECK(w->keys_done == keys && w->moves == moves);
        CHECK(w->infos == w->queries);
        informed += (unsigned long)w->known_infos;
        CHECK(w->ap.state == AIC_AP_FAILED || (!w->vif && !w->on_air));
        balanced(w);
        free(w);
    }
    CHECK(associations > 10000 && failures > 50 && informed > 1000);
}

/* ---------------------------------------------------------------- WPA3 --- */

static aic_ap_config configuration3(uint8_t mode)
{
    aic_ap_config c = configuration(5180, 2);

    c.protect = mode;
    c.can_protect = 1;
    return c;
}

/* An RSN element of a client: the usual one with this AKM and capabilities. */
static size_t rsn_of(uint8_t *e, int akm, int capabilities)
{
    static const uint8_t usual[22] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0,
                                      0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac};

    memcpy(e, usual, 22);
    e[19] = (uint8_t)akm;
    e[20] = (uint8_t)capabilities;
    e[21] = 0;
    return 22;
}

static void air_request3(world *w, int n, int how, const uint8_t *rsn,
                         size_t size)
{
    uint8_t f[1024];
    size_t length = make_request(w, f, n, how);

    CHECK(length + size <= sizeof(f));
    memcpy(f + length, rsn, size);
    aic_ap_on_frame(&w->ap, f, length + size);
}

static void air_sae(world *w, int n, int transaction, int status, int fill,
                    size_t length)
{
    uint8_t f[24 + 1024], mac[6];
    size_t at;

    mac_of(n, mac);
    at = header(f, 0xb0, mac);
    memset(f + at, fill, sizeof(f) - at);
    f[at] = 3;
    f[at + 1] = 0;
    f[at + 2] = (uint8_t)transaction;
    f[at + 3] = 0;
    f[at + 4] = (uint8_t)status;
    f[at + 5] = 0;
    aic_ap_on_frame(&w->ap, f, at + length);
}

/* What the operating system wants to be sent. */
static int say(world *w, int n, int transaction, int status, int fill,
               size_t length)
{
    uint8_t body[1024], mac[6];
    int result;

    mac_of(n, mac);
    memset(body, fill, sizeof(body));
    body[0] = 3;
    body[1] = 0;
    body[2] = (uint8_t)transaction;
    body[3] = 0;
    body[4] = (uint8_t)status;
    body[5] = 0;
    result = aic_ap_sae_send(&w->ap, mac, body, length);
    if (!result && status && (transaction != 1 || status != 126))
        w->sae_open[n] = 0;
    return result;
}

static int verdict(world *w, int n, int status)
{
    uint8_t mac[6];
    int result;

    mac_of(n, mac);
    result = aic_ap_sae_done(&w->ap, mac, (uint16_t)status);
    if (!result && status)
        w->sae_open[n] = 0;
    return result;
}

static void check_sae_frame(const world *w, int n, int transaction, int status,
                            int fill, size_t length)
{
    uint8_t mac[6];

    mac_of(n, mac);
    CHECK(w->frame[0] == 0xb0 && !w->frame[1] && !w->robust);
    CHECK(!memcmp(w->frame + 4, mac, 6) && w->station == AIC_STA_NONE);
    CHECK(w->length == 24 + length && get16(w->frame + 24) == 3);
    CHECK((int)get16(w->frame + 26) == transaction);
    CHECK((int)get16(w->frame + 28) == status);
    for (size_t i = 6; i < length; i++)
        CHECK(w->frame[24 + i] == fill);
}

static void do_sae(world *w, int n)
{
    const int saes = w->saes;
    const int fill = 1 + saes % 200; /* another commit every time */

    air_sae(w, n, 1, 126, fill, 104);
    CHECK(w->saes == saes + 1 && w->sae_transaction == 1);
    CHECK(w->sae_length == 104 && w->sae_body[50] == fill);
    CHECK(!say(w, n, 1, 126, 0x40 + n, 104));
    check_sae_frame(w, n, 1, 126, 0x40 + n, 104);
    air_sae(w, n, 2, 0, 0x20 + n, 40);
    CHECK(w->saes == saes + 2 && w->sae_transaction == 2);
    CHECK(!say(w, n, 2, 0, 0x50 + n, 40));
    check_sae_frame(w, n, 2, 0, 0x50 + n, 40);
    CHECK(!verdict(w, n, 0));
}

static int finish_join(world *w, int n)
{
    const int dones = w->dones;

    CHECK(w->asked[n] == 1);
    CHECK(!decide(w, n, 0));
    settle(w);
    CHECK(w->dones == dones && (w->frame[0] & 0xdf) == 0x10);
    acknowledge(w, 1);
    CHECK(w->dones == dones + 1 && w->done_ok && w->linked[n]);
    settle(w);
    return station(w, n)->index;
}

/* sae: with SAE, otherwise with the pre-shared key and these capabilities. */
static int join3(world *w, int n, int sae, int capabilities)
{
    uint8_t e[22];
    int index;

    if (sae)
        do_sae(w, n);
    else
        air_authenticate(w, n);
    air_request3(w, n, Q_WMM, e,
                 rsn_of(e, sae ? 8 : 2, sae ? 0x80 : capabilities));
    index = finish_join(w, n);
    CHECK(w->done_sae == sae);
    CHECK(w->done_mfp == (sae || (capabilities & 0x80)));
    CHECK(w->stations[index].mfp == w->done_mfp);
    give_key(w, n);
    settle(w);
    return index;
}

static void give_igtk(world *w)
{
    static const uint8_t key[16] = {9, 8, 7};
    const int ok = w->keys_ok;

    CHECK(!aic_ap_add_key(&w->ap, NULL, 1, AIC_SUITE_CCMP, key, 16));
    CHECK(!aic_ap_add_key(&w->ap, NULL, 2, AIC_SUITE_CCMP, key, 16));
    CHECK(!aic_ap_add_key(&w->ap, NULL, 3, AIC_SUITE_CCMP, key, 16));
    CHECK(!aic_ap_add_key(&w->ap, NULL, 4, AIC_SUITE_BIP_CMAC, key, 16));
    CHECK(!aic_ap_add_key(&w->ap, NULL, 5, AIC_SUITE_BIP_CMAC, key, 16));
    CHECK(aic_ap_add_key(&w->ap, NULL, 5, AIC_SUITE_BIP_CMAC, key, 16) ==
          AIC_AP_E_BUSY);
    settle(w);
    CHECK(w->keys_ok == ok + 5 && w->group_keys == 0x3e);
}

/* An action, deauthentication or disassociation frame. */
static void air_short(world *w, int n, int type, int protect,
                      const uint8_t *body, size_t length)
{
    uint8_t f[64], mac[6];

    mac_of(n, mac);
    header(f, type, mac);
    f[1] = protect ? 0x40 : 0;
    memcpy(f + 24, body, length);
    aic_ap_on_frame(&w->ap, f, 24 + length);
}

/* The two WPA3 modes differ from WPA2 in the RSN element and one more. */
static void test_wpa3_beacon(void)
{
    static const uint8_t transition[26] = {
        48, 24, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
        2, 0, 0, 0x0f, 0xac, 2, 0, 0x0f, 0xac, 8, 0x80, 0};
    static const uint8_t only[22] = {
        48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
        1, 0, 0, 0x0f, 0xac, 8, 0xc0, 0};
    static const uint8_t rsnx[3] = {244, 1, 0x20};
    static const uint8_t wpa2[22] = {
        48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
        1, 0, 0, 0x0f, 0xac, 2, 0, 0};
    /* What a caller adds: the second one is not taken where we have our own. */
    static const uint8_t extra[8] = {244, 1, 0x7f, 221, 3, 1, 2, 3};
    static const uint16_t frequencies[] = {2437, 5180};

    for (int kind = 0; kind < 4; kind++) {
        uint8_t plain[2][512];
        size_t plain_length[2] = {0, 0};

        for (uint8_t mode = AIC_AP_WPA2; mode <= AIC_AP_WPA3; mode++) {
            aic_ap_config c = configuration(frequencies[kind & 1], 0);
            uint8_t f[64], mac[6];
            size_t at;
            world *w;

            c.protect = mode;
            c.can_protect = 1;
            w = world_new(&c);
            if (kind & 2) {
                CHECK(!aic_ap_set_ies(&w->ap, 0, extra, sizeof(extra)));
                CHECK(!aic_ap_set_ies(&w->ap, 1, extra, sizeof(extra)));
            }
            CHECK(!aic_ap_start(&w->ap));
            settle(w);
            mac_of(3, mac);
            at = header(f, 0x40, mac);
            memcpy(f + 16, all, 6);
            f[at++] = 0;
            f[at++] = 0;
            f[at++] = 1;
            f[at++] = 1;
            f[at++] = 12;
            aic_ap_on_frame(&w->ap, f, at);
            CHECK(w->frame[0] == 0x50);
            for (int probe = 0; probe < 2; probe++) {
                const uint8_t *frame = probe ? w->frame : w->beacon_bytes;
                const size_t length = probe ? w->length : w->beacon_length;
                const uint8_t *e = element(frame + 36, length - 36, 48);
                const uint8_t *x = element(frame + 36, length - 36, 244);
                size_t head;

                if (mode == AIC_AP_WPA2) {
                    memcpy(plain[probe], frame, length);
                    plain_length[probe] = length;
                    CHECK(!memcmp(e, wpa2, sizeof(wpa2)));
                    CHECK(!x == !(kind & 2));
                    continue;
                }
                CHECK(mode == AIC_AP_WPA3
                          ? !memcmp(e, only, sizeof(only))
                          : !memcmp(e, transition, sizeof(transition)));
                CHECK(x && !memcmp(x, rsnx, 3));
                CHECK(!element(x + 3, (size_t)(frame + length - x) - 3, 244));
                CHECK(get16(frame + 34) & 0x10);
                /* Everything before and behind is the same. */
                head = (size_t)(e - frame);
                CHECK(!memcmp(frame, plain[probe], head));
                at = (size_t)(x - e) - e[1] - 2u;
                CHECK(!memcmp(e + 2 + e[1], plain[probe] + head + 22, at));
                CHECK(length == plain_length[probe] + e[1] - 20u + 3 -
                                    (kind & 2 ? 3 : 0));
                CHECK(!memcmp(x + 3, plain[probe] + head + 22 + at, 26));
            }
            /* The start request says no more than with WPA2. */
            world_end(w);
        }
    }
}

static void test_wpa3_configuration(void)
{
    static const uint8_t key[16] = {1};
    aic_ap_ops blind = ops;
    aic_ap ap;

    blind.sae = NULL;
    for (uint8_t mode = 0; mode < 6; mode++) {
        aic_ap_config c = configuration3(mode);
        const int good = mode <= AIC_AP_WPA3 ? 0 : AIC_AP_E_PARAMETER;
        const int locked = mode < AIC_AP_TRANSITION ? 0 : AIC_AP_E_PARAMETER;

        CHECK(aic_ap_init(&ap, &ops, NULL, &c) == good);
        CHECK(aic_ap_init(&ap, &blind, NULL, &c) == locked);
        c.can_protect = 0;
        CHECK(aic_ap_init(&ap, &ops, NULL, &c) == locked);
    }
    for (uint8_t mode = 0; mode < 4; mode++) {
        aic_ap_config c = configuration3(mode);
        world *w = world_running(&c);
        const int state = mode ? 0 : AIC_AP_E_STATE;

        for (uint8_t index = 0; index < 8; index++) {
            const int data = index >= 1 && index <= 3;
            const int management = index == 4 || index == 5;

            CHECK(aic_ap_add_key(&w->ap, NULL, index, AIC_SUITE_CCMP, key,
                                 16) == (data ? state : AIC_AP_E_PARAMETER));
            CHECK(aic_ap_add_key(&w->ap, NULL, index, AIC_SUITE_BIP_CMAC, key,
                                 16) ==
                  (!management ? AIC_AP_E_PARAMETER
                   : mode >= AIC_AP_TRANSITION ? 0 : AIC_AP_E_STATE));
        }
        settle(w);
        CHECK(w->group_keys == (mode >= 2 ? 0x3e : mode ? 0x0e : 0));
        CHECK(!w->token);
        world_end(w);
    }
}

/* What an association request may say, and what is answered. */
static void test_wpa3_request(void)
{
    static const struct {
        uint8_t length, status[2]; /* transition, WPA3 only; 0: goes up */
        uint8_t e[48];
        uint8_t sae;
    } cases[] = {
        /* the usual ones */
        {22, {0, 43}, {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                       1, 0, 0, 15, 172, 2, 0, 0}, 0},
        {22, {0, 43}, {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                       1, 0, 0, 15, 172, 2, 0x80, 0}, 0},
        {22, {0, 0}, {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                      1, 0, 0, 15, 172, 8, 0x80, 0}, 1},
        {28, {0, 0}, {48, 26, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                      1, 0, 0, 15, 172, 8, 0xc0, 0, 0, 0, 0, 15, 172, 6}, 1},
        /* none at all, too short, another version */
        {0, {40, 40}, {0}, 0},
        {2, {40, 40}, {48, 0}, 0},
        {4, {44, 44}, {48, 2, 2, 0}, 0},
        /* everything left out means a server */
        {4, {43, 43}, {48, 2, 1, 0}, 0},
        /* TKIP for all, for one; GCMP */
        {22, {41, 41}, {48, 20, 1, 0, 0, 15, 172, 2, 1, 0, 0, 15, 172, 4,
                        1, 0, 0, 15, 172, 2, 0, 0}, 0},
        {22, {42, 42}, {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 2,
                        1, 0, 0, 15, 172, 2, 0, 0}, 0},
        {22, {42, 42}, {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 8,
                        1, 0, 0, 15, 172, 8, 0x80, 0}, 1},
        /* a suite of somebody else, two AKMs, none */
        {22, {43, 43}, {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                        1, 0, 0, 80, 242, 2, 0, 0}, 0},
        {26, {40, 40}, {48, 24, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                        2, 0, 0, 15, 172, 2, 0, 15, 172, 8, 0x80, 0}, 1},
        {18, {40, 40}, {48, 16, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                        0, 0, 0, 0}, 0},
        /* SAE for a server, and one that wants 802.1X */
        {22, {43, 43}, {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                        1, 0, 0, 15, 172, 1, 0x80, 0}, 1},
        /* SAE needs protection; required but not possible; wrong cipher */
        {22, {31, 31}, {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                        1, 0, 0, 15, 172, 8, 0, 0}, 1},
        {22, {45, 45}, {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                        1, 0, 0, 15, 172, 8, 0x40, 0}, 1},
        {28, {46, 46}, {48, 26, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                        1, 0, 0, 15, 172, 8, 0x80, 0, 0, 0, 0, 15, 172, 13},
         1},
        /* SAE without an exchange, the same with a key of earlier */
        {22, {13, 13}, {48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                        1, 0, 0, 15, 172, 8, 0x80, 0}, 0},
        {40, {53, 53}, {48, 38, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                        1, 0, 0, 15, 172, 8, 0x80, 0, 1, 0, 1, 2, 3, 4, 5, 6,
                        7, 8, 9, 10, 11, 12, 13, 14, 15, 16}, 0},
        /* after an exchange the key does not matter; more than there is */
        {40, {0, 0}, {48, 38, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                      1, 0, 0, 15, 172, 8, 0x80, 0, 1, 0, 1, 2, 3, 4, 5, 6,
                      7, 8, 9, 10, 11, 12, 13, 14, 15, 16}, 1},
        {40, {40, 40}, {48, 38, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4,
                        1, 0, 0, 15, 172, 8, 0x80, 0, 2, 0, 1, 2, 3, 4, 5, 6,
                        7, 8, 9, 10, 11, 12, 13, 14, 15, 16}, 1},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (int again = 0; again < 2; again++) {
            for (uint8_t mode = AIC_AP_WPA2; mode <= AIC_AP_WPA3; mode++) {
                aic_ap_config c = configuration3(mode);
                world *w = world_running(&c);
                const int status = mode == AIC_AP_WPA2
                                       ? 0 : cases[i].status[mode - 2];

                if (cases[i].sae && mode != AIC_AP_WPA2)
                    do_sae(w, 1);
                else
                    air_authenticate(w, 1);
                air_request3(w, 1, Q_WMM | (again ? Q_AGAIN : 0), cases[i].e,
                             cases[i].length);
                CHECK(w->asks == !status);
                if (status) {
                    CHECK(w->frame[0] == (again ? 0x30 : 0x10));
                    CHECK((int)get16(w->frame + 26) == status);
                    /* It may try again in another way. */
                    CHECK(station(w, 1)->state == AIC_PEER_AUTHENTICATED);
                } else {
                    finish_join(w, 1);
                    CHECK(w->done_sae == (mode != AIC_AP_WPA2 &&
                                          cases[i].e[19] == 8));
                }
                world_end(w);
            }
        }
    }
    /* Cut off anywhere, with the length right or wrong. */
    for (size_t cut = 0; cut < 28; cut++) {
        aic_ap_config c = configuration3(AIC_AP_WPA3);
        world *w = world_running(&c);
        uint8_t e[28];

        do_sae(w, 1);
        memcpy(e, cases[3].e, 28);
        air_request3(w, 1, Q_WMM, e, cut);
        if (cut == 0)
            CHECK(get16(w->frame + 26) == 40);
        CHECK(!w->asks);
        if (cut >= 2) {
            /* Ends after a whole field: the rest has its defaults. */
            const int whole = cut == 22 || cut == 24;

            e[1] = (uint8_t)(cut - 2);
            air_request3(w, 1, Q_WMM, e, cut);
            CHECK(w->asks == whole);
        }
        world_end(w);
    }
}

static void test_sae(void)
{
    aic_ap_config c = configuration3(AIC_AP_WPA3);
    world *w = world_running(&c);
    uint8_t e[22], f[64], mac[6];
    const size_t size = rsn_of(e, 8, 0x80);
    int frames, saes, ends;

    mac_of(1, mac);
    /* The operating system has nothing to say without an exchange. */
    CHECK(say(w, 1, 1, 0, 1, 100) == AIC_AP_E_STATE);
    CHECK(verdict(w, 1, 0) == AIC_AP_E_STATE);
    CHECK(verdict(w, 1, 1) == AIC_AP_E_STATE);
    air_sae(w, 1, 2, 0, 1, 40); /* nobody has asked for a confirm */
    CHECK(!station(w, 1) && !w->saes && !w->frames);

    /* One exchange with everything lost once. */
    air_sae(w, 1, 1, 0, 0x11, 104);
    air_sae(w, 1, 1, 0, 0x11, 104); /* the system is still at work */
    CHECK(w->saes == 1 && !w->frames);
    CHECK(verdict(w, 1, 0) == AIC_AP_E_STATE);
    CHECK(say(w, 1, 2, 0, 0x33, 40) == AIC_AP_E_STATE);
    CHECK(say(w, 1, 3, 0, 0x33, 40) == AIC_AP_E_PARAMETER);
    CHECK(say(w, 1, 1, 0, 0x33, 5) == AIC_AP_E_PARAMETER);
    CHECK(say(w, 1, 1, 0, 0x33, AIC_AP_SAE_MAX + 1) == AIC_AP_E_PARAMETER);
    CHECK(!say(w, 1, 1, 0, 0x33, 104));
    check_sae_frame(w, 1, 1, 0, 0x33, 104);
    air_sae(w, 1, 1, 0, 0x11, 104);
    CHECK(w->frames == 2 && w->saes == 1);
    check_sae_frame(w, 1, 1, 0, 0x33, 104);
    air_request3(w, 1, Q_WMM, e, size); /* too early */
    CHECK(get16(w->frame + 26) == 13 && !w->asks);
    air_sae(w, 1, 2, 0, 0x22, 40);
    air_sae(w, 1, 2, 0, 0x23, 40);
    CHECK(w->saes == 2 && w->sae_body[20] == 0x22 && w->frames == 3);
    air_request3(w, 1, Q_WMM, e, size); /* ours is still missing */
    CHECK(get16(w->frame + 26) == 13 && !w->asks && w->frames == 4);
    CHECK(!say(w, 1, 2, 0, 0x44, 40));
    air_sae(w, 1, 2, 0, 0x24, 40);
    CHECK(w->frames == 6 && w->saes == 2);
    check_sae_frame(w, 1, 2, 0, 0x44, 40);
    /* The verdict is late; the station does not wait for it. */
    air_request3(w, 1, Q_WMM, e, size);
    CHECK(w->asks == 1 && !w->sae_ends);
    air_sae(w, 1, 1, 0, 0x12, 104); /* not now */
    CHECK(w->saes == 2);
    CHECK(say(w, 1, 2, 0, 0x44, 40) == AIC_AP_E_STATE);
    CHECK(!verdict(w, 1, 0));
    CHECK(verdict(w, 1, 0) == AIC_AP_E_STATE);
    finish_join(w, 1);
    CHECK(w->done_sae && w->done_mfp);
    give_key(w, 1);
    CHECK(verdict(w, 1, 15) == AIC_AP_E_STATE && w->linked[1]);

    /* Another exchange does not touch the link, however it ends. */
    for (int kind = 0; kind < 5; kind++) {
        saes = w->saes;
        ends = w->sae_ends;
        air_sae(w, 1, 1, 126, 0x60 + kind, 104);
        CHECK(w->saes == saes + 1);
        CHECK(!say(w, 1, 1, 126, 0x61, 104));
        switch (kind) {
        case 0:
            CHECK(!say(w, 1, 1, 76, 0x61, 40));
            break;
        case 1:
            CHECK(!verdict(w, 1, 1));
            check_sae_frame(w, 1, 1, 1, 0, 6);
            break;
        case 2:
            air_sae(w, 1, 2, 15, 0, 6);
            CHECK(w->sae_ends == ends + 1);
            break;
        case 3:
            pass(w, AIC_AP_SAE_MS - 1);
            CHECK(w->sae_ends == ends && w->timer == 1);
            pass(w, 1);
            CHECK(w->sae_ends == ends + 1);
            break;
        default: /* begins again, twice */
            air_sae(w, 1, 1, 126, 0x71, 104);
            CHECK(w->sae_ends == ends + 1 && w->saes == saes + 2);
            CHECK(!say(w, 1, 1, 0, 0x61, 104));
            air_sae(w, 1, 2, 0, 0x71, 40);
            CHECK(!verdict(w, 1, 15)); /* the wrong password */
            check_sae_frame(w, 1, 2, 15, 0, 6);
            break;
        }
        CHECK(!w->sae_open[1] && w->linked[1]);
        CHECK(station(w, 1)->state == AIC_PEER_JOINED && station(w, 1)->port);
        CHECK(!w->timer);
    }
    CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
    settle(w);
    air_sae(w, 1, 1, 126, 0x71, 104); /* it is told to leave: not now */
    settle(w);
    CHECK(!station(w, 1));

    /* Without a link, whatever ends the exchange frees the place. */
    for (int kind = 0; kind < 6; kind++) {
        ends = w->sae_ends;
        air_sae(w, 2, 1, 126, 0x60, 104);
        CHECK(station(w, 2) && w->sae_open[2]);
        switch (kind) {
        case 0: /* a token is wanted */
            CHECK(!say(w, 2, 1, 76, 0x61, 40));
            check_sae_frame(w, 2, 1, 76, 0x61, 40);
            CHECK(say(w, 2, 1, 0, 0x61, 104) == AIC_AP_E_STATE);
            break;
        case 1: /* another group is wanted */
            CHECK(!say(w, 2, 1, 77, 0x61, 8));
            break;
        case 2:
            CHECK(!verdict(w, 2, 1));
            break;
        case 3:
            pass(w, AIC_AP_SAE_MS);
            CHECK(w->sae_ends == ends + 1);
            break;
        case 4: /* it does not like our confirm */
            CHECK(!say(w, 2, 1, 0, 0x61, 104));
            air_sae(w, 2, 2, 0, 0x61, 40);
            CHECK(!say(w, 2, 2, 0, 0x61, 40));
            air_sae(w, 2, 2, 1, 0, 6);
            CHECK(w->sae_ends == ends + 1);
            break;
        default: /* accepted, but it does not associate */
            CHECK(!say(w, 2, 1, 0, 0x61, 104));
            air_sae(w, 2, 2, 0, 0x61, 40);
            CHECK(!say(w, 2, 2, 0, 0x61, 40));
            CHECK(!verdict(w, 2, 0));
            CHECK(w->timer == AIC_AP_SAE_ACCEPTED_MS);
            pass(w, AIC_AP_SAE_ACCEPTED_MS);
            CHECK(w->sae_ends == ends + 1);
            break;
        }
        CHECK(!station(w, 2) && !w->timer && !w->sae_open[2]);
    }

    /* The system says commit and confirm at once, and both get lost. */
    air_sae(w, 3, 1, 0, 0x60, AIC_AP_SAE_MAX);
    CHECK(!say(w, 3, 1, 0, 0x61, AIC_AP_SAE_MAX));
    CHECK(!say(w, 3, 2, 0, 0x62, 72));
    CHECK(say(w, 3, 2, 0, 0x62, 300) == AIC_AP_E_PARAMETER); /* no room */
    air_request3(w, 3, Q_WMM, e, size); /* it has not proven anything yet */
    CHECK(get16(w->frame + 26) == 13 && w->asked[3] != 1);
    frames = w->frames;
    air_sae(w, 3, 1, 0, 0x60, AIC_AP_SAE_MAX);
    CHECK(w->frames == frames + 2);
    check_sae_frame(w, 3, 2, 0, 0x62, 72);
    air_sae(w, 3, 2, 0, 0x63, 72);
    CHECK(w->sae_open[3] == 2);
    air_request3(w, 3, Q_WMM, e, size);
    CHECK(w->asked[3] == 1);
    CHECK(!verdict(w, 3, 15)); /* it guessed wrong: out, before a decision */
    CHECK(w->frame[0] == 0xc0 && get16(w->frame + 24) == 2);
    CHECK(!station(w, 3) && decide(w, 3, 0) == AIC_AP_E_STATE);
    w->asked[3] = 0;

    /* The same later on the way. */
    for (int kind = 0; kind < 3; kind++) {
        const int dones = w->dones, lefts = w->lefts;

        air_sae(w, 3, 1, 0, 0x60, 104);
        CHECK(!say(w, 3, 1, 0, 0x61, 104) && !say(w, 3, 2, 0, 0x62, 40));
        air_sae(w, 3, 2, 0, 0x63, 40);
        air_request3(w, 3, Q_WMM, e, size);
        CHECK(!decide(w, 3, 0)); /* is being added */
        if (kind)
            settle(w); /* waits for the acknowledgement */
        if (kind == 2)
            acknowledge(w, 1);
        CHECK(!verdict(w, 3, 15));
        CHECK(w->dones == dones + 1 && w->done_ok == (kind == 2));
        CHECK(w->lefts == lefts + (kind == 2));
        settle(w);
        if (w->token)
            acknowledge(w, 1);
        settle(w);
        CHECK(!station(w, 3) && !w->linked[3]);
    }

    /* Malformed: nothing of it goes up. */
    saes = w->saes;
    mac_of(5, mac);
    for (size_t length = 0; length < 8; length++)
        air_sae(w, 5, 1, 0, 1, length);
    air_sae(w, 5, 1, 1, 1, 104);
    air_sae(w, 5, 1, 76, 1, 104);
    air_sae(w, 5, 0, 0, 1, 104);
    air_sae(w, 5, 3, 0, 1, 104);
    air_sae(w, 5, 1, 0, 1, AIC_AP_SAE_MAX + 1);
    header(f, 0xb0, mac);
    CHECK(w->saes == saes && !station(w, 5));

    /* The end of the access point ends them all; so does the bus. */
    air_sae(w, 4, 1, 0, 0x60, 104);
    do_sae(w, 5);
    ends = w->sae_ends;
    CHECK(!aic_ap_stop(&w->ap));
    CHECK(w->sae_ends == ends + 2);
    world_end(w);
    w = world_running(&c);
    air_sae(w, 4, 1, 0, 0x60, 104);
    aic_ap_on_bus_error(&w->ap);
    CHECK(w->sae_ends == 1 && w->failed == 1);
    CHECK(say(w, 4, 1, 0, 1, 104) == AIC_AP_E_DEAD);
    CHECK(verdict(w, 4, 0) == AIC_AP_E_DEAD);
    world_end(w);

    /* With WPA2 it is an algorithm that we do not know. */
    c.protect = AIC_AP_WPA2;
    w = world_running(&c);
    air_sae(w, 4, 1, 0, 0x60, 104);
    CHECK(!w->saes && w->length == 30 && get16(w->frame + 28) == 13);
    world_end(w);
}

/* Commits from everywhere. */
static void test_sae_flood(void)
{
    aic_ap_config c = configuration3(AIC_AP_TRANSITION);
    uint8_t e[22];
    world *w;
    int saes;

    c.max_stations = 16;
    w = world_running(&c);
    for (int n = 0; n < 6; n++)
        join3(w, n, n & 1, 0);
    saes = w->saes;
    for (int n = 6; n < MACS; n++)
        air_sae(w, n, 1, 126, 0x30, 104);
    CHECK(w->saes == saes + AIC_AP_SAE_OPEN);
    for (int n = 0; n < 6; n++)
        CHECK(w->linked[n] && station(w, n)->port);
    /* The two free places are still there for others. */
    air_authenticate(w, 20);
    CHECK(!get16(w->frame + 28));
    air_authenticate(w, 21);
    CHECK(!get16(w->frame + 28));
    air_authenticate(w, 22); /* takes one of those, not an exchange */
    CHECK(!get16(w->frame + 28));
    CHECK(w->sae_open[6] && !w->sae_ends);
    /* Those that are asked for a token make room at once. */
    for (int n = 6; n < 6 + AIC_AP_SAE_OPEN; n++) {
        CHECK(!say(w, n, 1, 76, 1, 40));
        CHECK(!station(w, n));
    }
    do_sae(w, 23);
    air_request3(w, 23, Q_WMM, e, rsn_of(e, 8, 0x80));
    finish_join(w, 23);
    /* Nobody answers these: they end by themselves. */
    for (int n = 6; n < MACS - 1; n++)
        air_sae(w, n, 1, 126, 0x30, 104);
    pass(w, AIC_AP_SAE_MS);
    CHECK(w->sae_ends == AIC_AP_SAE_OPEN);
    world_end(w);

    /* Full of joined stations. */
    c.max_stations = 2;
    w = world_running(&c);
    join3(w, 0, 1, 0);
    join3(w, 1, 0, 0);
    saes = w->saes;
    air_sae(w, 2, 1, 126, 0x30, 104);
    CHECK(w->saes == saes);
    check_sae_frame(w, 2, 1, 17, 0, 6);
    air_sae(w, 0, 1, 126, 0x30, 104); /* has a place */
    CHECK(w->saes == saes + 1);
    world_end(w);
}

static void test_pmf(void)
{
    static const uint8_t why[2] = {8, 0};
    static const uint8_t query[4] = {8, 0, 0x34, 0x12};
    static const uint8_t public_action[3] = {4, 9, 0x50};
    static const uint8_t block_ack[3] = {3, 0, 1};

    for (int kind = 0; kind < 4; kind++) {
        /* SAE in both modes; the pre-shared key with and without. */
        aic_ap_config c =
            configuration3(kind ? AIC_AP_TRANSITION : AIC_AP_WPA3);
        world *w = world_running(&c);
        const int sae = kind < 2, mfp = kind < 3;
        const int index = join3(w, 1, sae, kind == 2 ? 0x80 : 0);
        uint8_t mac[6], e[22];
        const size_t size = rsn_of(e, sae ? 8 : 2, mfp ? 0x80 : 0);
        int frames, asks;

        mac_of(1, mac);
        give_igtk(w);
        /* Frames that were not encrypted. */
        air_short(w, 1, 0xd0, 0, block_ack, 3);
        CHECK(w->actions == !mfp);
        air_short(w, 1, 0xd0, 0, public_action, 3);
        CHECK(w->actions == 1 + !mfp);
        frames = w->frames;
        air_short(w, 1, 0xd0, 0, query, 4);
        CHECK(w->frames == frames);
        if (!mfp) {
            /* Nothing can be encrypted without a key for it. */
            air_short(w, 1, 0xc0, 1, why, 2);
            CHECK(w->linked[1]);
            air_short(w, 1, 0xc0, 0, why, 2);
            CHECK(!w->linked[1]);
            world_end(w);
            continue;
        }
        air_short(w, 1, 0xc0, 0, why, 2);
        air_short(w, 1, 0xa0, 0, why, 2);
        CHECK(w->linked[1] && w->ap.forged == 4);
        /* Encrypted ones. */
        air_short(w, 1, 0xd0, 1, block_ack, 3);
        CHECK(w->actions == 2);
        frames = w->frames;
        air_short(w, 1, 0xd0, 1, query, 4);
        CHECK(w->frames == frames + 1 && w->frame[0] == 0xd0 && w->robust);
        CHECK(w->station == index && w->length == 28);
        CHECK(w->frame[24] == 8 && w->frame[25] == 1 &&
              get16(w->frame + 26) == 0x1234);
        air_short(w, 1, 0xd0, 1, query, 3);
        air_short(w, 1, 0xd0, 1, query, 0);
        air_short(w, 1, 0xb0, 1, query, 4);
        air_short(w, 2, 0xc0, 1, why, 2); /* nobody */
        CHECK(w->frames == frames + 1 && w->linked[1]);

        /* Somebody else asks to associate; the station is still there. */
        asks = w->asks;
        w->now = 0xfffffe00u; /* the clock starts again meanwhile */
        if (sae)
            do_sae(w, 1);
        frames = w->frames;
        air_request3(w, 1, Q_WMM, e, size);
        CHECK(w->frames == frames + 2 && w->asks == asks && w->linked[1]);
        CHECK(w->frame[0] == 0x10 && get16(w->frame + 26) == 30);
        CHECK(get16(w->frame + 28) == 0);
        {
            const uint8_t *t = element(w->frame + 30, w->length - 30, 56);

            CHECK(t && t[1] == 5 && t[2] == 3 && get16(t + 3) == 1001 &&
                  !get16(t + 5));
        }
        CHECK(w->timer == AIC_AP_QUERY_AGAIN_MS);
        pass(w, AIC_AP_QUERY_AGAIN_MS);
        CHECK(w->frames == frames + 3 && w->robust && w->frame[0] == 0xd0);
        CHECK(w->frame[24] == 8 && !w->frame[25] && w->station == index);
        air_request3(w, 1, Q_WMM, e, size); /* one question is enough */
        CHECK(w->frames == frames + 4 && w->frame[0] == 0x10);
        {
            uint8_t reply[4] = {8, 1, 0, 0};

            air_short(w, 1, 0xd0, 0, reply, 4); /* that one is not */
            CHECK(w->timer == AIC_AP_QUERY_AGAIN_MS);
            air_short(w, 1, 0xd0, 1, reply, 4);
        }
        CHECK(!w->ap.stations[0].sa_query.state && w->linked[1]);
        CHECK(w->frames == frames + 4);

        /* It has forgotten its keys and comes back. */
        if (sae)
            do_sae(w, 1);
        frames = w->frames;
        air_request3(w, 1, Q_WMM | Q_AGAIN, e, size);
        CHECK(w->frame[0] == 0x30 && get16(w->frame + 26) == 30);
        for (uint32_t spent = 0; spent < AIC_AP_QUERY_MS;) {
            const uint32_t step = w->timer;

            CHECK(step && step <= AIC_AP_QUERY_AGAIN_MS);
            spent += step;
            pass(w, step);
            CHECK(w->linked[1] && spent <= AIC_AP_QUERY_MS);
        }
        CHECK(w->frames == frames + 1 + AIC_AP_QUERIES);
        CHECK(w->linked[1]); /* that alone does not end the link */
        air_request3(w, 1, Q_WMM, e, size);
        CHECK(!w->linked[1] && w->asks == asks + 1);
        finish_join(w, 1);
        CHECK(w->done_sae == sae && w->done_mfp);
        /* Before the keys nothing can be encrypted. */
        frames = w->frames;
        air_request3(w, 1, Q_WMM, e, sae ? 0 : size);
        if (sae) {
            CHECK(w->linked[1] && get16(w->frame + 26) == 40);
        } else {
            CHECK(!w->linked[1]);
            finish_join(w, 1);
        }
        CHECK(!aic_ap_disconnect(&w->ap, mac, 3) && !w->robust);
        acknowledge(w, 1);
        settle(w);
        CHECK(!station(w, 1));

        /* Our farewells: the model checks that they are encrypted. */
        join3(w, 1, sae, 0x80);
        CHECK(!aic_ap_disconnect(&w->ap, mac, 3) && w->robust);
        acknowledge(w, 0);
        settle(w);
        pass(w, AIC_AP_FAREWELL_AGAIN_MS);
        CHECK(w->robust && w->frame[0] == 0xc0);
        acknowledge(w, 1);
        settle(w);
        CHECK(!station(w, 1));
        join3(w, 1, sae, 0x80);
        CHECK(!aic_ap_disconnect(&w->ap, all, 3) && w->robust &&
              w->station == GROUP);
        settle(w);
        CHECK(!station(w, 1));
        join3(w, 1, sae, 0x80);
        CHECK(!aic_ap_stop(&w->ap));
        CHECK(w->robust && w->signed_token);
        settle(w);
        CHECK(!w->stopped && w->timer == AIC_AP_GOODBYE_MS);
        CHECK(w->stations[station(w, 1)->index].keys);
        aic_ap_on_sent(&w->ap, w->signed_token + 0x100, 1); /* another */
        CHECK(!w->outstanding);
        if (kind) {
            acknowledge(w, kind == 1);
            settle(w);
            CHECK(w->stopped == 1);
        }
        world_end(w); /* otherwise it does not wait longer than that */
    }
    /* The bus does not take the farewell: nothing to wait for. */
    {
        aic_ap_config c = configuration3(AIC_AP_WPA3);
        world *w = world_running(&c);

        join3(w, 1, 1, 0);
        give_igtk(w);
        w->refuse_frames = 1;
        CHECK(!aic_ap_stop(&w->ap));
        settle(w);
        CHECK(w->stopped == 1);
        world_end(w);
    }
}

/* The firmware has one place for the key of protected frames to a station: it
 * has to be filled for each of them, and by one station at a time. The checks of
 * the key are in os_choose and os_frame. */
static void test_one_key_place(void)
{
    static const uint8_t query[4] = {8, 0, 0x34, 0x12};
    static const uint8_t why[2] = {3, 0};
    const aic_ap_config c = configuration3(AIC_AP_WPA3);
    uint8_t first[6], second[6], e[22];
    const size_t size = rsn_of(e, 8, 0x80);

    mac_of(1, first);
    mac_of(2, second);
    for (int kind = 0; kind < 6; kind++) {
        world *w = world_running(&c);
        int a, b, frames, choices;

        w->ap.ops = &choosing;
        a = join3(w, 1, 1, 0);
        b = join3(w, 2, 1, 0);
        settle(w);
        CHECK(w->stations[a].port && w->stations[b].port && w->chosen == b);
        frames = w->frames;
        choices = w->choices;
        switch (kind) {
        case 0: /* both have to leave */
            CHECK(!aic_ap_disconnect(&w->ap, first, 3));
            CHECK(!aic_ap_disconnect(&w->ap, second, 3));
            CHECK(!w->linked[1] && !w->linked[2]);
            CHECK(w->choices == choices); /* the port is still open */
            settle(w);
            CHECK(w->choices == choices + 1 && w->frames == frames);
            CHECK(w->chosen == a);
            aic_ap_on_sent(&w->ap, w->token + 0x100, 1); /* another */
            CHECK(w->frames == frames);
            acknowledge(w, 0); /* that it was not heard does not matter */
            CHECK(w->frames == frames + 1 && w->frame[0] == 0xc0 &&
                  w->station == a && w->choices == choices + 1);
            acknowledge(w, 1);
            settle(w);
            CHECK(!station(w, 1) && station(w, 2) &&
                  w->choices == choices + 2 && w->chosen == b);
            acknowledge(w, 1);
            CHECK(w->frames == frames + 2 && w->station == b);
            /* Not heard: once more, with the key chosen again. */
            acknowledge(w, 0);
            settle(w);
            CHECK(station(w, 2) && w->choices == choices + 2);
            pass(w, AIC_AP_FAREWELL_AGAIN_MS);
            settle(w);
            CHECK(w->choices == choices + 3 && w->frames == frames + 2);
            acknowledge(w, 1);
            acknowledge(w, 1);
            settle(w);
            CHECK(!station(w, 2) && w->frames == frames + 3);
            break;
        case 1: /* a question of the station: it stays */
            air_short(w, 1, 0xd0, 1, query, 4);
            settle(w);
            CHECK(!w->stations[a].port && w->stations[b].port);
            acknowledge(w, 1);
            CHECK(w->frames == frames + 1 && w->frame[0] == 0xd0 &&
                  w->frame[25] == 1 && get16(w->frame + 26) == 0x1234);
            acknowledge(w, 1);
            settle(w);
            CHECK(w->stations[a].port && w->linked[1]);
            break;
        case 2: /* a question of ours, to a station that dozes */
            do_sae(w, 1);
            frames = w->frames;
            air_request3(w, 1, Q_WMM, e, size);
            CHECK(w->frames == frames + 1 && w->frame[0] == 0x10);
            settle(w);
            pass(w, AIC_AP_QUERY_AGAIN_MS); /* it still waits for its key */
            settle(w);
            CHECK(w->choices == choices + 1 && w->ap.speech.slot);
            acknowledge(w, 1);
            CHECK(w->frames == frames + 2 && w->frame[0] == 0xd0 &&
                  !w->frame[25] && w->station == a);
            /* The port of another one opens only after that. */
            CHECK(w->ap.speech.slot && !w->stations[a].port);
            acknowledge(w, 1);
            settle(w);
            CHECK(w->stations[a].port && !w->ap.speech.slot);
            pass(w, AIC_AP_QUERY_AGAIN_MS); /* no answer: once more */
            settle(w);
            CHECK(w->choices == choices + 2 && !w->stations[a].port);
            break;
        case 3: /* the firmware never says what became of the frame */
            CHECK(!aic_ap_disconnect(&w->ap, first, 3));
            settle(w);
            air_short(w, 2, 0xd0, 1, query, 4);
            settle(w);
            CHECK(w->choices == choices + 1);
            pass(w, AIC_AP_SPEECH_MS);
            settle(w);
            CHECK(w->choices == choices + 2 && w->chosen == b);
            acknowledge(w, 1);
            acknowledge(w, 1);
            settle(w);
            CHECK(w->stations[b].port && w->frames == frames + 1);
            pass(w, AIC_AP_FAREWELL_AGAIN_MS);
            settle(w);
            CHECK(w->chosen == a && w->choices == choices + 3);
            acknowledge(w, 1);
            acknowledge(w, 1);
            settle(w);
            CHECK(!station(w, 1) && w->frames == frames + 2);
            break;
        case 4: /* it leaves by itself meanwhile */
            CHECK(!aic_ap_disconnect(&w->ap, first, 3));
            settle(w);
            air_short(w, 1, 0xc0, 0, why, 2);
            settle(w);
            CHECK(!station(w, 1) && !w->ap.speech.slot);
            acknowledge(w, 1); /* too late */
            CHECK(w->frames == frames);
            break;
        default: /* no room for the frame: the time ends it */
            w->refuse_frames = 1;
            CHECK(!aic_ap_disconnect(&w->ap, first, 3));
            for (uint32_t spent = 0; station(w, 1);) {
                settle(w);
                if (!station(w, 1))
                    break;
                CHECK(w->timer && spent <= AIC_AP_FAREWELL_MAX_MS);
                spent += w->timer;
                pass(w, w->timer);
            }
            CHECK(w->choices > choices + 2);
            w->refuse_frames = 0;
            break;
        }
        world_end(w);
    }
}

/* Everything in any order, with a model of the system that keeps the rules. */
static void test_random3(void)
{
    static const uint8_t key[16] = {5};
    unsigned long joined = 0, protect = 0, refused = 0, robust = 0;

    seed = 77;
    for (int round = 0; round < 3000; round++) {
        aic_ap_config c =
            configuration3((uint8_t)(AIC_AP_TRANSITION + round % 2));
        const int fragile = !rnd(4);
        world *w;
        int keys = 0;

        c.max_stations = (uint8_t)rnd(17);
        w = world_running(&c);
        if (round % 4 >= 2)
            w->ap.ops = &choosing;
        for (int step = 0; step < 400 && w->ap.state != AIC_AP_FAILED;
             step++) {
            const int n = (int)rnd(rnd(4) ? 4 : MACS);
            const int transaction = 1 + (int)rnd(2);
            uint8_t mac[6], e[22];
            uint32_t a, b, d;

            mac_of(n, mac);
            switch (rnd(18)) {
            case 0: case 1: case 2: case 3:
                if (w->outstanding) {
                    w->status = !rnd(16);
                    answer(w);
                }
                break;
            case 4:
                a = rnd(3);
                b = rnd(8);
                air_sae(w, n, transaction, a ? 0 : 126, (int)b, 104);
                break;
            case 5: case 6: case 7: /* the station goes on as it should */
                b = rnd(4);
                air_sae(w, n, w->sae_open[n] ? 2 : 1, 0, (int)b, 104);
                break;
            case 8: case 9: case 10:
                for (int i = 0; i < MACS; i++) {
                    if (!w->sae_open[i] || rnd(4) == 0)
                        continue;
                    a = rnd(12);
                    say(w, i, w->sae_open[i], a ? 0 : 76, i, 104);
                    if (w->sae_open[i] == 2 && rnd(2))
                        verdict(w, i, rnd(8) ? 0 : 15);
                }
                break;
            case 11:
                verdict(w, n, rnd(2) ? 0 : 1);
                break;
            case 12: case 13:
                a = rnd(4);
                b = rnd(4);
                d = rnd(4);
                if (!a)
                    air_authenticate(w, n);
                air_request3(w, n, Q_WMM | (d ? 0 : Q_AGAIN), e,
                             rsn_of(e, a ? 8 : 2, b ? 0x80 : 0));
                for (int i = 0; i < MACS; i++)
                    if (w->asked[i] == 1 && rnd(4))
                        decide(w, i, rnd(8) ? 0 : 30);
                break;
            case 14:
                if (w->token)
                    acknowledge(w, rnd(8) != 0);
                break;
            case 15:
                a = rnd(4);
                for (int i = 0; a && i < MACS; i++) {
                    if (!w->linked[i])
                        continue;
                    mac_of(i, mac);
                    keys += !aic_ap_add_key(&w->ap, mac, 0, AIC_SUITE_CCMP,
                                            key, 16);
                }
                if (!a) {
                    b = 1 + rnd(5);
                    keys += !aic_ap_add_key(
                        &w->ap, NULL, (uint8_t)b,
                        b > 3 ? AIC_SUITE_BIP_CMAC : AIC_SUITE_CCMP, key,
                        16);
                }
                break;
            case 16: {
                uint8_t body[4];
                static const uint8_t types[] = {0xd0, 0xd0, 0xc0, 0xa0};

                body[0] = rnd(2) ? 8 : (uint8_t)rnd(32);
                body[1] = (uint8_t)rnd(3);
                body[2] = body[3] = 1;
                a = rnd(rnd(4) ? 2 : 4);
                b = rnd(3);
                d = rnd(5);
                air_short(w, n, types[a], (int)b, body, d);
                if (!rnd(30))
                    aic_ap_disconnect(&w->ap, rnd(8) ? mac : all, 3);
                break;
            }
            default:
                if (fragile && !rnd(60)) {
                    aic_ap_on_bus_error(&w->ap);
                    break;
                }
                w->now += rnd(2) ? rnd(50) : rnd(1500);
                if (!w->outstanding || w->timer > 1500)
                    aic_ap_on_timeout(&w->ap);
                break;
            }
        }
        joined += (unsigned long)w->dones;
        protect += (unsigned long)w->ap.forged;
        refused += (unsigned long)w->sae_ends;
        robust += (unsigned long)w->shielded;
        if (w->ap.state != AIC_AP_FAILED)
            CHECK(!aic_ap_stop(&w->ap));
        if (w->token && rnd(2))
            acknowledge(w, 1);
        settle(w);
        if (w->ap.state == AIC_AP_STOPPING) {
            pass(w, w->timer);
            settle(w);
        }
        CHECK(w->keys_done == keys && w->stopped + w->failed == 1);
        balanced(w);
        free(w);
    }
    CHECK(joined > 5000 && protect > 500 && refused > 5000 && robust > 2000);
}

/* The firmware says nothing about the farewell to everybody, neither when the
 * group stops nor when the system sends everybody away before that. */
static void test_stop_unconfirmed(void)
{
    for (int kind = 0; kind < 5; kind++) {
        const uint8_t mode = (uint8_t)(kind < 4 ? kind : AIC_AP_WPA3);
        const int is_signed = kind == 4;

        for (int away = 0; away < 2; away++) {
            aic_ap_config c = configuration3(mode);
            world *w = world_running(&c);
            unsigned long before;
            uint32_t begun;

            for (int n = 0; n < 2; n++) {
                if (mode >= AIC_AP_TRANSITION) {
                    join3(w, n, 1, 0);
                } else {
                    join(w, n, Q_WMM);
                    if (mode)
                        give_key(w, n);
                    settle(w);
                }
            }
            if (is_signed)
                give_igtk(w);
            before = to_everybody;
            w->token = 0;
            if (away) {
                CHECK(!aic_ap_disconnect(&w->ap, all, 3));
                CHECK(to_everybody == before + 1);
                CHECK(w->robust == is_signed && !w->token);
                CHECK(!w->linked[0] && !w->linked[1]);
                settle(w);
                CHECK(!w->timer); /* nothing is left to wait for */
                CHECK(!station(w, 0) && !station(w, 1));
            }
            begun = w->now;
            CHECK(!aic_ap_stop(&w->ap));
            CHECK(to_everybody == before + 1);
            CHECK(!w->linked[0] && !w->linked[1]);
            settle(w);
            if (is_signed && !away) {
                CHECK(!w->stopped && w->timer == AIC_AP_GOODBYE_MS);
                pass(w, w->timer - 1);
                settle(w);
                CHECK(!w->stopped && w->timer == 1);
                pass(w, 1);
                settle(w);
            }
            CHECK(w->stopped == 1 && !w->on_air && !w->vif && !w->timer);
            CHECK(w->now - begun ==
                  (is_signed && !away ? AIC_AP_GOODBYE_MS : 0u));
            /* Too late, and for nobody. */
            if (w->signed_token)
                aic_ap_on_sent(&w->ap, w->signed_token, 0);
            aic_ap_on_sent(&w->ap, 0, 0);
            CHECK(w->stopped == 1 && !w->outstanding);
            /* It can be started again, and the same station comes back. */
            w->signed_token = 0;
            w->stopped = 0;
            CHECK(!aic_ap_start(&w->ap));
            settle(w);
            CHECK(w->on_air);
            if (mode >= AIC_AP_TRANSITION)
                join3(w, 0, 1, 0);
            else
                join(w, 0, Q_WMM);
            world_end(w);
        }
    }
}

static void csa_finish(world *w, int status)
{
    const uint8_t p[4] = {VIF, (uint8_t)status, 2, 0};

    aic_ap_on_event(&w->ap, AIC_MM_CSA_FINISH_IND, p, 3);
}

/* Counts down to the channel and says how it has ended; what follows is still
 * to be sent. */
static void count_down(world *w, const aic_ap_channel *to, int status)
{
    const int moves = w->moves;

    CHECK(!aic_ap_move(&w->ap, to, 10));
    settle(w);
    CHECK(w->last_csa && w->beacon_bytes[w->last_csa] == 10);
    csa_finish(w, status);
    CHECK(w->moves == moves + 1 && w->move_ok == !status);
    CHECK(w->outstanding && w->id != AIC_MM_BCN_CHANGE_REQ);
}

/* A move right behind another one. Between the two the firmware gets a beacon
 * without counts, and has confirmed it before the next count begins. */
static void test_move_again(void)
{
    aic_ap_config c = configuration(5180, 2);
    aic_ap_channel to;
    uint8_t mac[6];

    CHECK(!aic_ap_choose(channels, CHANNELS, 5745, 2, NULL, 0, &to));
    /* when: at once; with the template on its way; with the change on its way;
     * after its confirmation. late: each confirmation takes that long. */
    for (int when = 0; when < 4; when++) {
        for (int failed = 0; failed < 2; failed++) {
            for (uint32_t late = 0; late < 4000; late += 3999) {
                world *w = world_running(&c);
                const uint8_t *e;
                int changes;
                uint32_t begun;

                join(w, 1, Q_WMM | Q_HT);
                count_down(w, &to, failed);
                changes = w->changes;
                begun = w->now;
                for (int i = 0; i < when; i++) {
                    if (i == 2)
                        CHECK(w->id == AIC_MM_BCN_CHANGE_REQ);
                    answer(w);
                    if (!w->outstanding)
                        break;
                }
                CHECK((w->changes == changes) == (when < 1));
                CHECK(!aic_ap_move(&w->ap, &c.channel, 7));
                /* Waits already like one that counts. */
                CHECK(w->ap.move.state);
                CHECK(aic_ap_move(&w->ap, &to, 3) == AIC_AP_E_BUSY);
                CHECK(w->ap.move.target.channel.frequency == 5180);
                if (when < 2) {
                    /* Finished once more, and only an echo of the first. */
                    csa_finish(w, 0);
                    CHECK(w->moves == 1);
                    for (int i = 0; w->changes == changes; i++) {
                        CHECK(i < 3);
                        pass(w, late);
                        answer(w);
                    }
                    CHECK(w->outstanding && !w->last_csa);
                    CHECK(!element(w->beacon_bytes + 36,
                                   w->beacon_length - 36, 37));
                    CHECK(element(w->beacon_bytes + 36, w->beacon_length - 36,
                                  61)[2] == (failed ? 36 : 149));
                    csa_finish(w, 0);
                    pass(w, late);
                    CHECK(w->moves == 1 && w->changes == changes + 1);
                    CHECK(w->ap.move.state && w->now - begun <= 2 * 3999);
                }
                settle(w);
                CHECK(w->changes == changes + 2);
                CHECK(w->last_csa && w->beacon_bytes[w->last_csa] == 7);
                e = element(w->beacon_bytes + 36, w->beacon_length - 36, 37);
                CHECK(e && e[3] == 36);
                /* The limit counts from here, however long it has waited. */
                CHECK(w->timer == 2000 + 7 * 1024 / 10);
                if (late) {
                    pass(w, w->timer);
                    CHECK(w->moves == 2 && !w->move_ok);
                } else {
                    csa_finish(w, 0);
                    CHECK(w->moves == 2 && w->move_ok);
                }
                settle(w);
                CHECK(!w->last_csa && !w->ap.move.state && w->linked[1]);
                CHECK(!w->timer);
                world_end(w);
            }
        }
    }

    /* The confirmation of the plain beacon never comes: the usual end. */
    for (int change = 0; change < 2; change++) {
        world *w = world_running(&c);

        count_down(w, &to, 0);
        CHECK(!aic_ap_move(&w->ap, &c.channel, 7));
        if (change)
            answer(w);
        CHECK((w->id == AIC_MM_BCN_CHANGE_REQ) == change);
        CHECK(w->timer == AIC_AP_COMMAND_MS);
        pass(w, AIC_AP_COMMAND_MS);
        CHECK(w->failed == 1 && w->moves == 2 && !w->move_ok && !w->timer);
        CHECK(!w->ap.move.state);
        world_end(w);
    }

    /* Nothing changes the beacon while it counts, so no change that still has
     * the counts can be confirmed after the end and pass for the plain one. */
    {
        static const uint8_t ies[12] = {221, 10, 0x50, 0x6f, 0x9a, 9, 1};
        world *w = world_running(&c);
        int changes;

        CHECK(!aic_ap_move(&w->ap, &to, 10));
        settle(w);
        changes = w->changes;
        CHECK(!aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, sizeof(ies)));
        CHECK(!w->outstanding);
        join(w, 1, 0); /* neither HT nor QoS: protection changes */
        CHECK(!w->outstanding && w->changes == changes && w->moves == 0);
        world_end(w);
    }

    /* Stations, keys and elements that are due at that moment go first or in
     * between, and the move still has its turn. late: every confirmation takes
     * just less than the limit; the move does not end by that. */
    for (uint32_t late = 0; late < 4000; late += 3999) {
        static const uint8_t ies[12] = {221, 10, 0x50, 0x6f, 0x9a, 9, 1};
        static const uint8_t key[16] = {7};
        world *w;
        int changes, requests, plain = 0;
        uint32_t begun;

        c.protect = 1;
        w = world_running(&c);
        join(w, 1, Q_WMM | Q_HT);
        count_down(w, &to, 0);
        changes = w->changes;
        requests = w->requests;
        begun = w->now;
        CHECK(!aic_ap_move(&w->ap, &c.channel, 7));
        mac_of(1, mac);
        CHECK(!aic_ap_add_key(&w->ap, mac, 0, AIC_SUITE_CCMP, key, 16));
        CHECK(!aic_ap_add_key(&w->ap, NULL, 1, AIC_SUITE_CCMP, key, 16));
        CHECK(!aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, sizeof(ies)));
        for (int n = 2; n < 8; n++) {
            air_authenticate(w, n);
            air_request(w, n, n & 1 ? 0 : Q_WMM | Q_HT);
            decide(w, n, 0);
        }
        for (int i = 0; !w->last_csa || !plain; i++) {
            CHECK(i < 40 && w->outstanding && w->timer);
            CHECK(w->moves == 1 && w->ap.move.state);
            CHECK(w->ap.config.channel.channel.frequency == 5745);
            pass(w, late);
            CHECK(w->moves == 1 && !w->failed);
            answer(w);
            if (w->token)
                acknowledge(w, 1);
            plain |= w->changes > changes && !w->last_csa;
        }
        CHECK(w->changes == changes + 2);
        CHECK(!late || w->now - begun > 2 * AIC_AP_COMMAND_MS);
        /* the plain template and its change, two keys, a port, six stations,
         * and the announcement; nothing is asked for twice */
        CHECK(w->requests - requests <= 2 + 3 + 6 + 2);
        while (w->outstanding || w->token) {
            if (w->token)
                acknowledge(w, 1);
            else
                answer(w);
        }
        CHECK(!memcmp(w->beacon_bytes + w->beacon_length - 12, ies, 12));
        csa_finish(w, 0);
        while (w->outstanding || w->token) {
            if (w->token)
                acknowledge(w, 1);
            else
                answer(w);
        }
        CHECK(w->moves == 2 && w->move_ok && !w->last_csa);
        CHECK(w->ap.config.channel.channel.frequency == 5180);
        for (int n = 1; n < 8; n++)
            CHECK(w->linked[n]);
        world_end(w);
        c.protect = 0;
    }

    /* The end of the access point ends a move that waits, once. */
    for (int kind = 0; kind < 4; kind++) {
        for (int change = 0; change < 2; change++) {
            world *w = world_running(&c);

            join(w, 1, Q_WMM);
            count_down(w, &to, 0);
            CHECK(!aic_ap_move(&w->ap, &c.channel, 7));
            if (change)
                answer(w);
            if (kind == 0) {
                aic_ap_on_bus_error(&w->ap);
                CHECK(w->failed == 1);
            } else if (kind == 1) {
                w->refuse = 1; /* the bus does not take the next request */
                answer(w);
                CHECK(w->failed == 1);
                w->refuse = 0;
            } else {
                CHECK(!aic_ap_stop(&w->ap));
            }
            CHECK(w->moves == 2 && !w->move_ok && !w->ap.move.state);
            if (kind >= 2) {
                settle(w);
                CHECK(w->stopped == 1);
            }
            CHECK(!w->timer);
            if (kind == 3) {
                /* Nothing of it is left in the next one. */
                w->stopped = 0;
                w->last_csa = 0;
                CHECK(!aic_ap_start(&w->ap));
                settle(w);
                CHECK(w->on_air && !w->last_csa && !w->ap.move.state);
                CHECK(!aic_ap_move(&w->ap, &to, 5));
                settle(w);
                CHECK(w->beacon_bytes[w->last_csa] == 5);
            }
            CHECK(w->moves == 2);
            world_end(w);
        }
    }

    /* What comes meanwhile is in the next template, and none is sent twice. */
    {
        static const uint8_t ies[12] = {221, 10, 0x50, 0x6f, 0x9a, 9, 1};
        world *w = world_running(&c);
        int changes;

        join(w, 1, Q_WMM | Q_HT);
        count_down(w, &to, 0);
        changes = w->changes;
        CHECK(!aic_ap_move(&w->ap, &c.channel, 7));
        CHECK(!aic_ap_set_ies(&w->ap, AIC_AP_BEACON_IES, ies, sizeof(ies)));
        mac_of(1, mac);
        CHECK(!aic_ap_disconnect(&w->ap, mac, 3));
        acknowledge(w, 1);
        settle(w);
        CHECK(w->changes == changes + 2 && w->last_csa);
        CHECK(!memcmp(w->beacon_bytes + w->beacon_length - 12, ies, 12));
        world_end(w);
    }
}

static void *run(void *unused)
{
    (void)unused;
    test_messages();
    test_channels();
    test_configuration();
    test_beacon();
    test_elements();
    test_start_stop();
    test_join();
    test_full();
    test_keys();
    test_probe();
    test_protection();
    test_power();
    test_radio();
    test_move();
    test_targets();
    test_overtaken();
    test_response();
    test_move_and_disconnect();
    test_move_without_some();
    test_farewell();
    test_farewell_time();
    test_query();
    test_malformed();
    test_rest();
    test_order();
    test_random(0);
    /* All of the above is open or WPA2, without a move right behind another
     * one. The numbers are those of the code before it kept such a move. With
     * those moves in the test that code had 0x1343b63dc6f3c64e, the same as
     * the code before WPA3. Not one byte may differ. */
    if (trail != UNCHANGED)
        fprintf(stderr, "trail: 0x%016llx\n", (unsigned long long)trail);
    CHECK(trail == UNCHANGED);
    if (leaving != LEAVING_UNCHANGED)
        fprintf(stderr, "leaving: 0x%016llx, %lu to everybody\n",
                (unsigned long long)leaving, to_everybody);
    CHECK(leaving == LEAVING_UNCHANGED && to_everybody);
    test_wpa3_configuration();
    test_wpa3_beacon();
    test_wpa3_request();
    test_sae();
    test_sae_flood();
    test_pmf();
    test_stop_unconfirmed();
    test_move_again();
    test_random(1);
    test_one_key_place();
    test_random3();
    printf("access point: %lu checks passed\n", checks);
    return NULL;
}

#ifdef AIC_AP_THREADS
#include <pthread.h>
#endif

int main(void)
{
#ifdef AIC_AP_THREADS
    /* Two that know nothing of each other: the code has no state of its own. */
    pthread_t other;

    if (pthread_create(&other, NULL, run, NULL))
        return 1;
    run(NULL);
    return pthread_join(other, NULL) != 0;
#else
    run(NULL);
    return 0;
#endif
}
#endif
