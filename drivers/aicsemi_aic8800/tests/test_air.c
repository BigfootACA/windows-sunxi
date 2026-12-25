/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What core/aic_ap.c puts on the air for the hotspot of Windows: the beacon
 * and the probe response, read by a parser that knows nothing of the code
 * that wrote them and refuses whatever a strict receiver might refuse. With
 * an argument it also prints both frames.
 */
#include "../core/aic_ap.h"
#include "../core/aic_p2p.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks;
#define CHECK(c)                                                             \
    do {                                                                     \
        checks++;                                                            \
        if (!(c)) {                                                          \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);          \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

static const uint8_t own[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t device[6] = {0x06, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t phone[6] = {0x0a, 1, 2, 3, 4, 5};
static const uint8_t all[6] = {255, 255, 255, 255, 255, 255};
static const char ssid[] = "Test-net";

typedef struct {
    aic_ap ap;
    uint32_t now;
    uint16_t confirm;
    uint8_t beacon[512], answer[1024], shown[2][1024];
    size_t beacon_length, answer_length, shown_length[2];
    uint16_t start_length, start_tim, change_length, change_tim;
    int shows[2], started, refuse;
} world;

static uint32_t le16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }

static int send(void *owner, uint16_t id, uint16_t confirm, const uint8_t *p,
                size_t length)
{
    world *w = owner;

    CHECK(!w->confirm && length);
    w->confirm = confirm;
    if (id == AIC_APM_SET_BEACON_IE_REQ) {
        w->beacon_length = le16(p + 2);
        memcpy(w->beacon, p + 4, w->beacon_length);
        for (size_t i = 4 + w->beacon_length; i < length; i++)
            CHECK(!p[i]);
    } else if (id == AIC_APM_START_REQ) {
        w->start_length = (uint16_t)le16(p + 36);
        w->start_tim = (uint16_t)le16(p + 38);
        CHECK(p[50] == 6 && le16(p + 14) == 2437 && le16(p + 40) == 100);
    } else if (id == AIC_MM_BCN_CHANGE_REQ) {
        w->change_length = (uint16_t)le16(p + 4);
        w->change_tim = (uint16_t)le16(p + 6);
        CHECK(p[8] == 6 && !p[10]);
    }
    return 1;
}

static uint32_t now(void *owner) { return ((world *)owner)->now; }
static void timer(void *owner, uint32_t delay) { (void)owner; (void)delay; }
static void started(void *owner, int status)
{
    CHECK(!status);
    ((world *)owner)->started++;
}

static int send_frame(void *owner, const aic_ap_frame *f)
{
    world *w = owner;

    if (w->refuse)
        return 0;
    CHECK(f->length <= sizeof(w->answer) && f->frame[0] == 0x50);
    CHECK((f->no_cck != 0) != (w->ap.config.allow_cck != 0));
    memcpy(w->answer, f->frame, f->length);
    w->answer_length = f->length;
    return 1;
}

static void on_air(void *owner, int which, const uint8_t *frame, size_t length)
{
    world *w = owner;

    CHECK((which == 0 || which == 1) && length <= sizeof(w->shown[0]));
    memcpy(w->shown[which], frame, length);
    w->shown_length[which] = length;
    w->shows[which]++;
}

static void settle(world *w)
{
    while (w->confirm) {
        const uint16_t id = w->confirm;
        uint8_t p[8] = {0};
        size_t length = 0;

        w->confirm = 0;
        if (id == 7) {
            p[1] = 2;
            length = 2;
        } else if (id == AIC_APM_START_CFM) {
            p[1] = 2;
            p[2] = 1;
            p[3] = 34;
            length = 4;
        }
        aic_ap_on_event(&w->ap, id, p, length);
    }
}

/* ------------------------------------------------------------- a parser --- */

/* The order of the elements in IEEE 802.11-2020, tables 9-32 and 9-39, and
 * the lengths that receivers insist on. */
static const struct {
    uint8_t id, least, most, rank;
} known[] = {
    {0, 0, 32, 1},    {1, 1, 8, 2},      {3, 1, 1, 3},     {5, 4, 254, 4},
    {7, 6, 254, 5},   {37, 3, 3, 6},     {42, 1, 1, 7},    {50, 1, 255, 8},
    {48, 20, 254, 9}, {60, 4, 4, 10},    {45, 26, 26, 11}, {61, 22, 22, 12},
    {127, 1, 255, 13}, {191, 12, 12, 14}, {192, 5, 5, 15}, {221, 4, 255, 16}};
enum { KNOWN = sizeof(known) / sizeof(known[0]) };

typedef struct {
    const uint8_t *first[256];
    const uint8_t *wmm, *wsc, *p2p, *other;
    int count;
} found;

static void dump(const char *name, const uint8_t *f, size_t length)
{
    printf("%s, %zu bytes\n  header ", name, length);
    for (size_t i = 0; i < 24; i++)
        printf("%02x", f[i]);
    printf("\n  time, interval %u, capability 0x%04x\n",
           (unsigned)le16(f + 32), (unsigned)le16(f + 34));
    for (size_t at = 36; at < length; at += 2u + f[at + 1]) {
        printf("  %3zu: id %3d, %2d bytes:", at, f[at], f[at + 1]);
        for (int i = 0; i < f[at + 1]; i++)
            printf(" %02x", f[at + 2 + (size_t)i]);
        printf("\n");
    }
}

static found read_frame(const uint8_t *f, size_t length, int probe)
{
    static const uint8_t wmm[4] = {0, 0x50, 0xf2, 2}, wsc[4] = {0, 0x50, 0xf2,
                                                                4};
    static const uint8_t p2p[4] = {0x50, 0x6f, 0x9a, 9};
    found r;
    int rank = 0;
    size_t at;

    memset(&r, 0, sizeof(r));
    CHECK(length > 36 && f[0] == (probe ? 0x50 : 0x80) && !f[1]);
    for (at = 36; at < length; at += 2u + f[at + 1]) {
        const uint8_t *e = f + at;
        size_t i = 0;

        CHECK(length - at >= 2 && e[1] <= length - at - 2);
        while (i < KNOWN && known[i].id != e[0])
            i++;
        CHECK(i < KNOWN);
        CHECK(e[1] >= known[i].least && e[1] <= known[i].most);
        CHECK(known[i].rank > rank || (e[0] == 221 && rank == known[i].rank));
        rank = known[i].rank;
        if (e[0] != 221) {
            r.first[e[0]] = e;
        } else {
            const uint8_t **slot = !memcmp(e + 2, wmm, 4)   ? &r.wmm
                                   : !memcmp(e + 2, wsc, 4) ? &r.wsc
                                   : !memcmp(e + 2, p2p, 4) ? &r.p2p
                                                            : &r.other;
            CHECK(!*slot);
            *slot = e;
        }
        r.count++;
    }
    CHECK(at == length); /* nothing left over */
    return r;
}

/* The attribute of a P2P element, whose lengths have to add up. */
static const uint8_t *attribute(const uint8_t *e, int id)
{
    const uint8_t *hit = NULL;
    size_t at = 6;

    for (; at < 2u + e[1]; at += 3 + le16(e + at + 1)) {
        CHECK(2u + e[1] - at >= 3 && le16(e + at + 1) <= 2u + e[1] - at - 3);
        if (e[at] == id)
            hit = e + at;
    }
    CHECK(at == 2u + e[1]);
    return hit;
}

/* What does not depend on the caller's elements. */
static void check_frame(const world *w, const uint8_t *f, size_t length,
                        int probe)
{
    static const uint8_t low[] = {1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12,
                                  0x18, 0x24};
    static const uint8_t high[] = {50, 4, 0x30, 0x48, 0x60, 0x6c};
    static const uint8_t no_cck[] = {1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48,
                                     0x60, 0x6c};
    static const uint8_t rsn[] = {48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0,
                                  0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0};
    static const uint8_t tim[] = {5, 4, 0, 1, 0, 0};
    /* The defaults of the WMM specification, as hostapd sends them. */
    static const uint8_t wmm[] = {221, 24, 0, 0x50, 0xf2, 2, 1, 1, 0, 0,
                                  0x03, 0xa4, 0, 0, 0x27, 0xa4, 0, 0,
                                  0x42, 0x43, 0x5e, 0, 0x62, 0x32, 0x2f, 0};
    static const uint8_t zero[8] = {0};
    const int cck = w->ap.config.allow_cck;
    const found r = read_frame(f, length, probe);
    const uint8_t *e;

    CHECK(!memcmp(f + 4, probe ? phone : all, 6));
    CHECK(!memcmp(f + 10, own, 6) && !memcmp(f + 16, own, 6));
    CHECK(!memcmp(f + 2, zero, 2) && !memcmp(f + 22, zero, 2));
    CHECK(!memcmp(f + 24, zero, 8) && le16(f + 32) == 100);
    /* ESS, privacy, short slot time; short preamble only with 802.11b */
    CHECK(le16(f + 34) == (0x0411u | (cck ? 0x20u : 0u)));
    e = r.first[0];
    CHECK(e[1] == sizeof(ssid) - 1 && !memcmp(e + 2, ssid, sizeof(ssid) - 1));
    CHECK(!memcmp(r.first[1], cck ? low : no_cck, 10));
    CHECK(cck ? !memcmp(r.first[50], high, 6) : !r.first[50]);
    CHECK(r.first[3][2] == 6);
    CHECK(probe ? !r.first[5] : !memcmp(r.first[5], tim, 6));
    CHECK(!r.first[42][2] && !memcmp(r.first[48], rsn, sizeof(rsn)));
    e = r.first[45];
    CHECK(!(le16(e + 2) & 0x4042) && e[5] == 0xff && !e[6]);
    e = r.first[61];
    CHECK(e[2] == 6 && !e[3]); /* no 40 MHz, no second channel */
    CHECK(!r.first[191] && !r.first[192] && !r.first[7] && !r.first[37]);
    /* It can announce a switch with element 60. */
    CHECK(!r.first[60] && (r.first[127][2] & 4));
    CHECK(!memcmp(r.wmm, wmm, sizeof(wmm)));
}

/* ------------------------------------------------- what Windows gives us --- */

static size_t put_wsc(uint8_t *out, int probe, size_t length)
{
    static const uint8_t type[] = {221, 0, 0x00, 0x50, 0xf2, 0x04,
                                   0x10, 0x4a, 0, 1, 0x10,
                                   0x10, 0x44, 0, 1, 2,
                                   0x10, 0x47, 0, 16, 0x9a, 0x9b, 0x9c, 0x9d,
                                   0x9e, 0x9f, 0xa0, 0xa1, 0xa2, 0xa3, 0x33,
                                   0x44, 0x55, 0xa7, 0xa8, 0xa9};
    size_t n = sizeof(type);

    memcpy(out, type, n);
    if (probe) {
        static const uint8_t name[] = {0x10, 0x11, 0, 6, 's', 'e', 'c', 'r',
                                       'e', 't'};
        memcpy(out + n, name, sizeof(name));
        n += sizeof(name);
    }
    /* A model name fills it up. */
    CHECK(length >= n + 4);
    out[n] = 0x10;
    out[n + 1] = 0x23;
    out[n + 2] = 0;
    out[n + 3] = (uint8_t)(length - n - 4);
    memset(out + n + 4, 'm', length - n - 4);
    out[1] = (uint8_t)(length - 2);
    return length;
}

/* As wifi/direct.cpp completes them. */
static size_t direct_elements(uint8_t *out, int probe, int more)
{
    aic_p2p_info ours;
    uint8_t theirs[AIC_AP_IES];
    size_t n = put_wsc(theirs, probe, probe ? 119 : 45);

    if (more) { /* 26 bytes of a vendor that nobody knows */
        memset(theirs + n, 0x5a, 26);
        theirs[n] = 221;
        theirs[n + 1] = 24;
        n += 26;
    }
    memset(&ours, 0, sizeof(ours));
    ours.device_capability = 0x25;
    ours.group_capability = 0x01; /* group owner */
    if (probe) {
        memcpy(ours.device.address, device, 6);
        ours.device.config_methods = 0x0188;
        ours.device.name = (const uint8_t *)"abc";
        ours.device.name_length = 3;
        ours.present = 1u << AIC_P2P_CAPABILITY | 1u << AIC_P2P_DEVICE_INFO;
    } else {
        memcpy(ours.device_id, device, 6);
        ours.present = 1u << AIC_P2P_CAPABILITY | 1u << AIC_P2P_DEVICE_ID;
    }
    n = aic_p2p_complete(out, AIC_AP_IES, theirs, n, &ours);
    /* The lengths of the board. */
    CHECK(n == (probe ? 157u : 65u) + (more ? 26u : 0u));
    return n;
}

static void set_both(world *w, int more)
{
    uint8_t ies[AIC_AP_IES];

    for (int which = 0; which < 2; which++)
        CHECK(!aic_ap_set_ies(&w->ap, which, ies,
                              direct_elements(ies, which, more)));
}

static void ask(world *w)
{
    static const uint8_t body[] = {0, 0, 1, 8, 12, 18, 24, 36, 48, 72, 96, 108,
                                   3, 1, 6, 127, 4, 1, 0, 0, 0x40};
    uint8_t f[24 + sizeof(body)] = {0x40};

    memcpy(f + 4, all, 6);
    memcpy(f + 10, phone, 6);
    memcpy(f + 16, all, 6);
    memcpy(f + 24, body, sizeof(body));
    w->answer_length = 0;
    aic_ap_on_frame(&w->ap, f, sizeof(f));
}

static int contains(const uint8_t *p, size_t length, const void *what,
                    size_t size)
{
    for (size_t i = 0; i + size <= length; i++) {
        if (!memcmp(p + i, what, size))
            return 1;
    }
    return 0;
}

/* For the log: the same frame without names and addresses. */
static void check_shown(const world *w, int which, const uint8_t *real,
                        size_t length)
{
    const uint8_t *s = w->shown[which];
    found r;

    CHECK(w->shown_length[which] == length);
    r = read_frame(s, length, which);
    for (size_t at = 36; at < length; at += 2u + s[at + 1]) {
        CHECK(s[at] == real[at] && s[at + 1] == real[at + 1]);
        if (s[at] && s[at] != 221)
            CHECK(!memcmp(s + at, real + at, 2u + s[at + 1]));
    }
    CHECK(!memcmp(s + 24, real + 24, 12));
    CHECK(!contains(s, length, ssid, sizeof(ssid) - 1));
    CHECK(!contains(s, length, own + 3, 3)); /* the UUID has it as well */
    CHECK(!contains(s, length, phone, 6));
    CHECK(!contains(s, length, "secret", 6) && !contains(s, length, "abc", 3));
    CHECK(!r.wsc || contains(s, length, "mmmm", 4));
    if (r.p2p)
        CHECK(attribute(r.p2p, AIC_P2P_CAPABILITY)[4] == 1);
}

static world *run(int group, int cck)
{
    static const aic_ap_ops ops = {.send = send, .now = now,
                                   .set_timer = timer,
                                   .send_frame = send_frame,
                                   .started = started, .on_air = on_air};
    static const aic_radio radio = {AIC_WIDTH_80, 1, 11, 1};
    world *w = calloc(1, sizeof(*w));
    aic_ap_config c;

    CHECK(w);
    memset(&c, 0, sizeof(c));
    c.abi = AIC_ABI_USB;
    memcpy(c.mac, own, 6);
    c.group_owner = (uint8_t)group;
    c.ssid.length = sizeof(ssid) - 1;
    memcpy(c.ssid.bytes, ssid, sizeof(ssid) - 1);
    c.allow_cck = (uint8_t)cck;
    c.protect = 1;
    c.dtim_period = 1;
    c.beacon_interval = 100;
    c.modes = AIC_MODE_HT | AIC_MODE_VHT;
    aic_default_capabilities(&c.capabilities, c.modes, &radio);
    c.channel.channel.frequency = c.channel.center1 = 2437;
    CHECK(!aic_ap_init(&w->ap, &ops, w, &c));
    return w;
}

static void test_hotspot(int group, int cck, int print)
{
    world *w = run(group, cck);
    found r;
    size_t before;

    set_both(w, 0);
    CHECK(!w->shows[0] && !w->shows[1]); /* nothing is on the air yet */
    CHECK(!aic_ap_start(&w->ap));
    settle(w);
    CHECK(w->started == 1 && w->shows[0] == 1 && w->shows[1] == 1);
    CHECK(w->start_length == w->beacon_length);
    CHECK(w->beacon[w->start_tim] == 5 && w->beacon[w->start_tim + 1] == 4);
    check_frame(w, w->beacon, w->beacon_length, 0);
    before = w->beacon_length;

    /* Later Windows adds something, and says so twice. */
    set_both(w, 1);
    settle(w);
    set_both(w, 1);
    settle(w);
    CHECK(w->beacon_length == before + 26);
    CHECK(w->change_length == w->beacon_length);
    CHECK(w->change_tim == w->start_tim && w->beacon[w->change_tim] == 5);
    CHECK(w->shows[0] == 2 && w->shows[1] == 2);

    ask(w);
    CHECK(w->answer_length && w->ap.probes == 1 && w->ap.answers == 1);
    w->refuse = 1;
    ask(w);
    CHECK(w->ap.probes == 2 && w->ap.answers == 1);
    w->refuse = 0;
    ask(w);
    CHECK(w->ap.probes == 3 && w->ap.answers == 2);
    for (int probe = 0; probe < 2; probe++) {
        const uint8_t *f = probe ? w->answer : w->beacon;
        const size_t length = probe ? w->answer_length : w->beacon_length;

        check_frame(w, f, length, probe);
        check_shown(w, probe, f, length);
        r = read_frame(f, length, probe);
        CHECK(r.other && r.other[1] == 24 && r.other[2] == 0x5a);
        /* Only a group owner says that it is one. */
        CHECK(!r.p2p == !group && !r.wsc == !group);
        if (group) {
            CHECK(attribute(r.p2p, AIC_P2P_CAPABILITY)[4] == 1);
            CHECK((attribute(r.p2p, AIC_P2P_DEVICE_ID) != NULL) == !probe);
            CHECK(!attribute(r.p2p, AIC_P2P_DEVICE_INFO) == !probe);
            /* The notice of absence is an element of the firmware. */
            CHECK(!attribute(r.p2p, 12));
        }
        if (print) {
            dump(probe ? "probe response" : "beacon", f, length);
            dump("  for the log", w->shown[probe], w->shown_length[probe]);
        }
    }
    free(w);
}

/* What the caller must not double, and what it may add. */
static void test_doubles(void)
{
    static const uint8_t ids[] = {0, 1, 3, 5, 37, 42, 45, 48, 50, 60, 61, 62,
                                  191, 192, 196};
    static const uint8_t wmm[] = {221, 7, 0, 0x50, 0xf2, 2, 0, 1, 0};
    static const uint8_t display[] = {221, 5, 0x50, 0x6f, 0x9a, 0x0a, 0};
    static const uint8_t country[] = {7, 6, 'D', 'E', ' ', 1, 13, 20};
    uint8_t ies[AIC_AP_IES];

    for (int group = 0; group < 2; group++) {
        world *w = run(group, 1);
        size_t n = 0, plain;

        CHECK(!aic_ap_start(&w->ap));
        settle(w);
        plain = w->beacon_length;
        for (size_t i = 0; i < sizeof(ids); i++) {
            ies[n++] = ids[i];
            ies[n++] = 2;
            ies[n++] = 1;
            ies[n++] = 1;
        }
        memcpy(ies + n, wmm, sizeof(wmm));
        n += sizeof(wmm);
        CHECK(!aic_ap_set_ies(&w->ap, 0, ies, n));
        CHECK(!aic_ap_set_ies(&w->ap, 1, ies, n));
        settle(w);
        CHECK(w->beacon_length == plain && w->shows[0] == 1);
        check_frame(w, w->beacon, w->beacon_length, 0);
        ask(w);
        check_frame(w, w->answer, w->answer_length, 1);

        memcpy(ies, country, sizeof(country));
        memcpy(ies + sizeof(country), display, sizeof(display));
        CHECK(!aic_ap_set_ies(&w->ap, 0, ies,
                              sizeof(country) + sizeof(display)));
        settle(w);
        CHECK(w->beacon_length ==
              plain + sizeof(country) + (group ? sizeof(display) : 0));
        free(w);
    }
}

/* The extended capabilities of the caller and ours in one element. */
static void test_capabilities(void)
{
    static const uint8_t cases[][16] = {
        {0}, {2, 127, 0}, {3, 127, 1, 0}, {3, 127, 1, 4}, {3, 127, 1, 0x41},
        {10, 127, 8, 1, 2, 3, 4, 5, 6, 7, 8},
        {8, 127, 0, 127, 2, 0x10, 9, 127, 0},
        {9, 127, 2, 0x10, 9, 127, 3, 1, 1, 1}};
    static const uint8_t wanted[][10] = {
        {127, 1, 4}, {127, 1, 4}, {127, 1, 4}, {127, 1, 4}, {127, 1, 0x45},
        {127, 8, 5, 2, 3, 4, 5, 6, 7, 8}, {127, 2, 0x14, 9},
        {127, 2, 0x14, 9}};

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        world *w = run(1, 1);
        const uint8_t *f, *e;

        CHECK(!aic_ap_set_ies(&w->ap, 0, cases[i] + 1, cases[i][0]));
        CHECK(!aic_ap_set_ies(&w->ap, 1, cases[i] + 1, cases[i][0]));
        CHECK(!aic_ap_start(&w->ap));
        settle(w);
        ask(w);
        for (int probe = 0; probe < 2; probe++) {
            f = probe ? w->answer : w->beacon;
            /* The parser refuses a second one: the ranks have to rise. */
            e = read_frame(f, probe ? w->answer_length : w->beacon_length,
                           probe).first[127];
            CHECK(e && !memcmp(e, wanted[i], 2u + wanted[i][1]));
        }
        free(w);
    }
}

/* Damaged frames: no byte outside may be touched. */
static void test_hide(void)
{
    uint8_t ies[AIC_AP_IES];
    const size_t n = direct_elements(ies, 1, 1);
    uint32_t seed = 1;

    aic_ap_hide_names(NULL, 100);
    for (int round = 0; round < 20000; round++) {
        const size_t length = (size_t)(seed >> 8) % (36 + n + 1);
        uint8_t *f = malloc(length ? length : 1);

        CHECK(f);
        for (size_t i = 0; i < length; i++)
            f[i] = i < 36 ? (uint8_t)i : ies[i - 36];
        for (int i = 0; i < round % 4 && length; i++) {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            f[seed % length] = (uint8_t)(seed >> 16);
        }
        aic_ap_hide_names(f, length);
        checks++;
        free(f);
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
    }
}

int main(int argc, char **argv)
{
    (void)argv;
    for (int i = 0; i < 4; i++)
        test_hotspot(i & 1, i >> 1, argc > 1 && i > 1);
    test_doubles();
    test_capabilities();
    test_hide();
    printf("access point on the air: %lu checks passed\n", checks);
    return 0;
}
