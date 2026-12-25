/* SPDX-License-Identifier: GPL-2.0-only */
/* Host test of core/aic_sta.c against a small simulated firmware. */
#undef NDEBUG
#include "../core/aic_sta.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t own_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t ap_mac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
static const uint8_t key_bytes[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9};

typedef struct {
    uint16_t id;
    size_t length;
    uint8_t bytes[AIC_CONNECT_RESULT_SIZE];
} message;

/* The simulated firmware and the callbacks' record of what happened. */
static struct {
    aic_sta *sta;
    uint32_t time;
    uint32_t timer_at;
    int timer_on;

    message inbox[64]; /* messages on their way to the driver */
    size_t head, tail;
    uint16_t outstanding; /* confirmation the driver waits for */

    /* What the firmware does. */
    int random;                /* ignore all requests */
    int refuse_send;           /* id + 1 of a request the bus refuses */
    int no_confirm;            /* id + 1 of a request that is never answered */
    int hold_connect;          /* do not answer SM_CONNECT_REQ by itself */
    int no_scan_end;           /* a scan never ends by itself */
    int no_cancel_end;         /* a cancelled scan does not report its end */
    int no_disconnect_ind;
    int sae;
    uint8_t connect_confirm;
    uint16_t connect_status;
    uint8_t key_status;
    int linked;

    /* What the driver has sent. */
    uint16_t sent[512];
    size_t sent_count;
    uint8_t last[AIC_REQUEST_MAX]; /* payload of the last request */
    uint8_t scan_payload[AIC_SCAN_START_SIZE];
    uint8_t connect_payload[AIC_CONNECT_SIZE];

    int started, stopped, failed, fail_reason;
    int entries, scans, scans_ok, scan_status;
    int connects, outcome, connected;
    uint16_t status;
    int disconnects, local;
    uint16_t reason;
    int auths;
    int keys, keys_ok;
    int ports, port_ok;
    int stations, stations_ok;
    int events;
    aic_link_event event;
    size_t request_ies, response_ies;
} sim;

static void put16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static message *queue_message(uint16_t id, size_t length)
{
    message *m = &sim.inbox[sim.tail++ % 64];

    assert(sim.tail - sim.head <= 64 && length <= sizeof(m->bytes));
    memset(m, 0, sizeof(*m));
    m->id = id;
    m->length = length;
    return m;
}

static void queue_connect_result(uint16_t status)
{
    message *m = queue_message(AIC_SM_CONNECT_IND, AIC_CONNECT_RESULT_SIZE);
    uint8_t *p = m->bytes;

    put16(p, status);
    memcpy(p + 2, ap_mac, 6);
    p[9] = 1;  /* VIF */
    p[10] = 5; /* station */
    p[11] = 1;
    p[12] = 1;
    put16(p + 14, 4);
    put16(p + 16, 6);
    memcpy(p + 20, "reqaresponse", 12);
    p[820] = 7;
    put16(p + 824, 2437);
}

static void queue_disconnect(uint16_t reason)
{
    message *m = queue_message(AIC_SM_DISCONNECT_IND, 6);

    put16(m->bytes, reason);
    m->bytes[2] = 1;
}

static void queue_beacon(uint16_t frequency)
{
    message *m = queue_message(AIC_SCANU_RESULT_IND, 12 + 40);

    put16(m->bytes, 40);
    put16(m->bytes + 2, 0x80);
    put16(m->bytes + 4, frequency);
    m->bytes[6] = frequency > 5000;
    m->bytes[9] = (uint8_t)-50;
    m->bytes[12] = 0x80;
}

static void queue_scan_end(uint8_t status)
{
    message *m = queue_message(AIC_SCANU_START_CFM, 3);

    m->bytes[1] = status;
}

static int fw_send(void *owner, uint16_t id, uint16_t confirm,
                   const uint8_t *payload, size_t length)
{
    message *m;

    assert(owner == &sim && length <= AIC_REQUEST_MAX);
    /* One request at a time. */
    assert(!sim.outstanding);
    if (sim.refuse_send == id + 1)
        return 0;
    sim.outstanding = confirm;
    assert(sim.sent_count < 512 || sim.random);
    sim.sent[sim.sent_count++ % 512] = id;
    memcpy(sim.last, payload, length);
    if (sim.random || sim.no_confirm == id + 1)
        return 1;
    if (!confirm) {
        if (id == AIC_SM_EXTERNAL_AUTH_RSP)
            queue_connect_result(payload[2] ? 1 : sim.connect_status);
        return 1;
    }
    m = queue_message(confirm, 4);
    switch (id) {
    case AIC_MM_SET_STACK_START_REQ:
        m->bytes[0] = 1;
        break;
    case AIC_MM_GET_FW_VERSION_REQ:
        memcpy(m->bytes, "\3sim", 4);
        break;
    case AIC_MM_GET_MAC_ADDR_REQ:
        m->length = 6;
        memcpy(m->bytes, own_mac, 6);
        break;
    case AIC_MM_VERSION_REQ:
        m->length = 28;
        m->bytes[26] = 4;
        break;
    case AIC_MM_ADD_IF_REQ:
        assert(!memcmp(payload + 2, own_mac, 6));
        m->bytes[1] = 1;
        break;
    case AIC_SCANU_START_REQ:
        memcpy(sim.scan_payload, payload, length);
        if (!sim.no_scan_end) {
            queue_beacon(2437);
            queue_beacon(5180);
            queue_scan_end(0);
        }
        break;
    case AIC_SCANU_CANCEL_REQ:
        if (!sim.no_cancel_end)
            queue_scan_end(1);
        break;
    case AIC_SM_CONNECT_REQ:
        memcpy(sim.connect_payload, payload, length);
        m->bytes[0] = sim.connect_confirm;
        if (sim.connect_confirm || sim.hold_connect)
            break;
        if (sim.sae) {
            m = queue_message(AIC_SM_EXTERNAL_AUTH_IND, 44);
            m->bytes[0] = 1;
            m->bytes[1] = 4;
            memcpy(m->bytes + 2, "test", 4);
            memcpy(m->bytes + 34, ap_mac, 6);
        } else {
            queue_connect_result(sim.connect_status);
            sim.linked = !sim.connect_status;
        }
        break;
    case AIC_SM_DISCONNECT_REQ:
        if (!sim.no_disconnect_ind)
            queue_disconnect(3);
        sim.linked = 0;
        break;
    case AIC_MM_KEY_ADD_REQ:
        m->bytes[0] = sim.key_status;
        m->bytes[1] = payload[43] ? 9 : (uint8_t)(20 + payload[0]);
        break;
    case AIC_MM_GET_STA_INFO_REQ:
        m->length = 32;
        put16(m->bytes, 7 | 2 << 11); /* HT, MCS 7, 20 MHz, long GI */
        m->bytes[8] = (uint8_t)-42;
        break;
    default:
        break;
    }
    return 1;
}

static uint32_t fw_now(void *owner)
{
    (void)owner;
    return sim.time;
}

static void fw_timer(void *owner, uint32_t delay)
{
    (void)owner;
    sim.timer_on = delay != 0;
    sim.timer_at = sim.time + delay;
}

static void on_started(void *owner, const aic_sta_identity *identity)
{
    (void)owner;
    sim.started++;
    if (!sim.random)
        assert(!memcmp(identity->mac, own_mac, 6) && identity->vif == 1);
}

static void on_stopped(void *owner)
{
    (void)owner;
    sim.stopped++;
}

static void on_failed(void *owner, int reason, uint32_t detail)
{
    (void)owner;
    (void)detail;
    sim.failed++;
    sim.fail_reason = reason;
}

static void on_entry(void *owner, const aic_scan_result *entry)
{
    (void)owner;
    assert(entry->frame_length >= 36);
    sim.entries++;
}

static void on_scan_done(void *owner, int status)
{
    (void)owner;
    sim.scans++;
    sim.scans_ok += status == AIC_STA_SCAN_OK;
    sim.scan_status = status;
}

static void on_connect_done(void *owner, const aic_sta_connect_report *report)
{
    (void)owner;
    sim.connects++;
    sim.outcome = report->outcome;
    sim.status = report->status;
    assert(!report->link == (report->outcome != AIC_STA_CONNECTED));
    if (report->link) {
        sim.connected++;
        assert(sim.connected == sim.disconnects + 1);
        sim.request_ies = report->link->request_length;
        sim.response_ies = report->link->response_length;
        assert(report->link->request_ies + sim.request_ies ==
               report->link->response_ies);
    }
}

static void on_disconnected(void *owner, uint16_t reason, int local)
{
    (void)owner;
    sim.disconnects++;
    assert(sim.connected == sim.disconnects);
    sim.reason = reason;
    sim.local = local;
}

static void on_auth(void *owner, const aic_external_auth *auth)
{
    (void)owner;
    assert(auth->ssid.length <= AIC_SSID_MAX);
    sim.auths++;
}

static void on_key(void *owner, uint8_t index, int pairwise, int ok)
{
    (void)owner;
    (void)index;
    (void)pairwise;
    sim.keys++;
    sim.keys_ok += ok;
}

static void on_port(void *owner, int open, int ok)
{
    (void)owner;
    (void)open;
    sim.ports++;
    sim.port_ok = ok;
}

static void on_station(void *owner, const aic_station_info *info)
{
    (void)owner;
    sim.stations++;
    if (info) {
        sim.stations_ok++;
        if (!sim.random)
            assert(info->rssi == -42 && info->tx_rate == 650);
    }
}

static void on_link(void *owner, const aic_link_event *event)
{
    (void)owner;
    sim.events++;
    sim.event = *event;
}

static const aic_sta_ops ops = {
    fw_send,   fw_now,       fw_timer,        on_started,      on_stopped,
    on_failed, on_entry,     on_scan_done,    on_connect_done, on_disconnected,
    on_auth,   on_key,       on_port,         on_station,      on_link,
    NULL
};

/* Deliver one message from an exact-size heap copy. */
static void deliver(uint16_t id, const uint8_t *bytes, size_t length)
{
    uint8_t *copy = malloc(length ? length : 1);

    assert(copy);
    memcpy(copy, bytes, length);
    if (sim.outstanding == id)
        sim.outstanding = 0;
    aic_sta_on_event(sim.sta, id, copy, length);
    free(copy);
}

static int deliver_next(void)
{
    message m;

    if (sim.head == sim.tail)
        return 0;
    m = sim.inbox[sim.head++ % 64];
    deliver(m.id, m.bytes, m.length);
    return 1;
}

static void settle(void)
{
    while (deliver_next())
        ;
}

static void pass_time(uint32_t milliseconds)
{
    uint32_t end = sim.time + milliseconds;

    while (sim.timer_on && (int32_t)(end - sim.timer_at) >= 0) {
        if ((int32_t)(sim.timer_at - sim.time) > 0)
            sim.time = sim.timer_at;
        sim.timer_on = 0;
        aic_sta_on_timeout(sim.sta);
        settle();
    }
    sim.time = end;
}

static size_t count_sent(uint16_t id)
{
    size_t count = 0, i;

    for (i = 0; i < sim.sent_count; i++)
        count += sim.sent[i] == id;
    return count;
}

static aic_sta *create(uint32_t time)
{
    aic_channel channels[AIC_SCAN_CHANNEL_MAX];
    aic_sta_config config;
    size_t count = aic_channels_world(channels, AIC_SCAN_CHANNEL_MAX);
    aic_sta *sta = malloc(sizeof(*sta));

    assert(sta && count == 39);
    memset(&sim, 0, sizeof(sim));
    sim.sta = sta;
    sim.time = time;
    aic_sta_config_d80(&config, AIC_ABI_USB,
                       AIC_MODE_HT | AIC_MODE_VHT | AIC_MODE_HE, AIC_WIDTH_80);
    assert(aic_sta_init(sta, &ops, &sim, &config, channels, count) ==
           AIC_STA_OK);
    return sta;
}

static aic_sta *create_started(void)
{
    /* The clock wraps during the test. */
    aic_sta *sta = create(0xffffff00u);

    assert(aic_sta_start(sta) == AIC_STA_OK);
    settle();
    assert(sim.started == 1 && sta->state == AIC_STA_IDLE);
    return sta;
}

static void check_dead(aic_sta *sta, int reason)
{
    aic_sta_scan_request scan = {0};

    assert(sta->state == AIC_STA_FAILED && sim.failed == 1);
    assert(sim.fail_reason == reason && !sim.timer_on);
    assert(sim.connected == sim.disconnects);
    assert(aic_sta_scan(sta, &scan) == AIC_STA_E_DEAD);
    assert(aic_sta_start(sta) == AIC_STA_E_DEAD);
    assert(aic_sta_stop(sta) == AIC_STA_E_DEAD);
}

static aic_sta_connect_request request_for(uint8_t cipher)
{
    aic_sta_connect_request request = {0};

    request.ssid.length = 4;
    memcpy(request.ssid.bytes, "test", 4);
    request.bssid = ap_mac;
    request.frequency = 2437;
    request.pairwise_cipher = cipher;
    return request;
}

static void connect_and_settle(aic_sta *sta, uint8_t cipher)
{
    aic_sta_connect_request request = request_for(cipher);

    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    assert(sim.outcome == AIC_STA_CONNECTED && sta->state == AIC_STA_LINKED);
}

/* An EAPOL-Key frame with the given key information. */
static size_t eapol(uint8_t *out, unsigned info, size_t data)
{
    memset(out, 0, 99 + data);
    out[0] = 2;
    out[1] = 3;
    out[3] = (uint8_t)(95 + data);
    out[4] = 2;
    out[5] = (uint8_t)(info >> 8);
    out[6] = (uint8_t)info;
    out[98] = (uint8_t)data;
    return 99 + data;
}

static void send_message4(aic_sta *sta)
{
    uint8_t frame[160];

    aic_sta_eapol_sent(sta, frame, eapol(frame, 0x030a, 0));
}

static void test_tables(void)
{
    aic_channel channels[AIC_SCAN_CHANNEL_MAX];
    aic_channel_rule rule = {5180, 5240, 0, 20};
    uint8_t frame[160];
    size_t count = aic_channels_world(channels, AIC_SCAN_CHANNEL_MAX), i;

    assert(count == 39 && !aic_channels_world(channels, 38));
    for (i = 0; i < count; i++) {
        uint8_t number = aic_channel_number(channels[i].frequency);

        assert(number);
        if (number <= 11)
            assert(channels[i].flags == 0);
        else if (number == 14)
            assert(channels[i].flags & AIC_CHANNEL_DISABLED);
        else
            assert(channels[i].flags & AIC_CHANNEL_PASSIVE);
        assert(!!(channels[i].flags & AIC_CHANNEL_RADAR) ==
               (number >= 52 && number <= 144));
        assert(channels[i].max_power <= 16);
    }
    assert(aic_channel_number(2412) == 1 && aic_channel_number(2472) == 13);
    assert(aic_channel_number(5180) == 36 && aic_channel_number(5825) == 165);
    assert(!aic_channel_number(2413) && !aic_channel_number(0));

    assert(aic_channels_apply(channels, AIC_SCAN_CHANNEL_MAX, &rule, 1) == 39);
    for (i = 0; i < count; i++)
        assert(channels[i].flags == (channels[i].frequency >= 5180 &&
                                             channels[i].frequency <= 5240
                                         ? 0
                                         : AIC_CHANNEL_DISABLED));

    assert(aic_eapol_message(frame, eapol(frame, 0x008a, 0)) == 1);
    assert(aic_eapol_message(frame, eapol(frame, 0x010a, 22)) == 2);
    assert(aic_eapol_message(frame, eapol(frame, 0x13ca, 56)) == 3);
    assert(aic_eapol_message(frame, eapol(frame, 0x030a, 0)) == 4);
    assert(aic_eapol_message(frame, eapol(frame, 0x030a, 22)) == 2);
    assert(aic_eapol_message(frame, eapol(frame, 0x0302, 0)) == 0);
    assert(aic_eapol_message(frame, eapol(frame, 0x030a, 0) - 1) == 0);
}

static void test_start_stop(void)
{
    static const uint16_t expected[] = {
        AIC_MM_SET_STACK_START_REQ, AIC_MM_GET_FW_VERSION_REQ,
        AIC_MM_SET_TXPWR_LVL_REQ,   AIC_MM_SET_RF_CALIB_REQ,
        AIC_MM_GET_MAC_ADDR_REQ,    AIC_MM_RESET_REQ,
        AIC_MM_VERSION_REQ,         AIC_ME_CONFIG_REQ,
        AIC_ME_CHAN_CONFIG_REQ,     AIC_MM_START_REQ,
        AIC_MM_ADD_IF_REQ
    };
    aic_channel channels[AIC_SCAN_CHANNEL_MAX];
    size_t count = aic_channels_world(channels, AIC_SCAN_CHANNEL_MAX);
    size_t steps = sizeof(expected) / sizeof(expected[0]), i;
    aic_sta_config config;
    aic_sta *sta = create_started();

    assert(sim.sent_count == steps && !memcmp(sim.sent, expected,
                                              sizeof(expected)));
    assert(!strcmp(sta->identity.firmware, "sim") && sta->identity.has_5g);
    assert(aic_sta_start(sta) == AIC_STA_E_STATE);
    assert(aic_sta_set_channels(sta, channels, count) == AIC_STA_OK);
    settle();
    assert(sim.last[252] == 14 && sim.last[253] == 25);

    /* The second start skips what the firmware already has. */
    assert(aic_sta_stop(sta) == AIC_STA_OK);
    settle();
    assert(sim.stopped == 1 && sta->state == AIC_STA_STOPPED);
    assert(sim.sent[sim.sent_count - 2] == AIC_MM_REMOVE_IF_REQ &&
           sim.sent[sim.sent_count - 1] == AIC_MM_RESET_REQ && !sim.timer_on);
    sim.sent_count = 0;
    assert(aic_sta_start(sta) == AIC_STA_OK);
    settle();
    assert(sim.started == 2 && sim.sent_count == steps - 5);
    assert(sim.sent[0] == AIC_MM_RESET_REQ);
    free(sta);

    /* Stop in the middle of the start. */
    for (i = 0; i < steps; i++) {
        size_t n;

        sta = create(0);
        assert(aic_sta_start(sta) == AIC_STA_OK);
        for (n = 0; n < i; n++)
            deliver_next();
        assert(aic_sta_stop(sta) == AIC_STA_OK);
        assert(aic_sta_stop(sta) == AIC_STA_E_STATE);
        settle();
        assert(sim.stopped == 1 && !sim.started && !sim.failed);
        free(sta);
    }

    /* Every step fails, by silence and by the bus. */
    for (i = 0; i < steps; i++) {
        sta = create(0);
        sim.no_confirm = expected[i] + 1;
        assert(aic_sta_start(sta) == AIC_STA_OK);
        settle();
        pass_time(AIC_STA_COMMAND_MS - 1);
        assert(!sim.failed);
        pass_time(1);
        check_dead(sta, AIC_STA_FAIL_TIMEOUT);
        assert(!sim.started);
        /* A late confirmation changes nothing. */
        queue_message((uint16_t)(expected[i] + 1), 4);
        settle();
        check_dead(sta, AIC_STA_FAIL_TIMEOUT);
        free(sta);

        sta = create(0);
        sim.refuse_send = expected[i] + 1;
        assert(aic_sta_start(sta) == AIC_STA_OK);
        settle();
        check_dead(sta, AIC_STA_FAIL_SEND);
        free(sta);
    }

    /* With the identity known, and without 5 GHz. */
    sta = create(0);
    config = sta->config;
    config.has_identity = 1;
    memcpy(config.mac, own_mac, 6);
    assert(aic_sta_init(sta, &ops, &sim, &config, channels, count) ==
           AIC_STA_OK);
    assert(aic_sta_start(sta) == AIC_STA_OK);
    settle();
    assert(sim.started == 1 && sim.sent[0] == AIC_MM_SET_TXPWR_LVL_REQ);
    assert(!count_sent(AIC_MM_GET_MAC_ADDR_REQ));
    {
        uint16_t high = 5180;
        aic_sta_scan_request scan = {0};

        scan.frequencies = &high;
        scan.frequency_count = 1;
        assert(aic_sta_scan(sta, &scan) == AIC_STA_E_PARAMETER);
    }
    /* All optional settings, in the layout of the largest interface. */
    config.has_identity = 0;
    config.has_power_adjust = config.has_power_offset = 1;
    config.coexistence = 1;
    config.abi = AIC_ABI_PCIE_X2;
    sim.sent_count = 0;
    assert(aic_sta_init(sta, &ops, &sim, &config, channels, count) ==
           AIC_STA_OK);
    assert(aic_sta_start(sta) == AIC_STA_OK);
    settle();
    /* The address is configured, so one request less than usual. */
    assert(sim.started == 2 && sim.sent_count == steps - 1 + 3);
    assert(sim.sent[3] == AIC_MM_SET_TXPWR_LVL_ADJ_REQ &&
           sim.sent[4] == AIC_MM_SET_TXPWR_OFST_REQ);
    assert(sim.sent[sim.sent_count - 2] == AIC_MM_SET_COEX_REQ);
    channels[0].frequency = 2413;
    assert(aic_sta_set_channels(sta, channels, count) == AIC_STA_E_PARAMETER);
    free(sta);
}

static void test_scan(void)
{
    aic_ssid wildcard = {0};
    uint16_t some[2] = {2412, 5180};
    aic_sta_scan_request scan = {0}, passive = {0};
    aic_sta *sta = create_started();
    size_t i;

    scan.ssids = &wildcard;
    scan.ssid_count = 1;
    scan.ies = key_bytes;
    scan.ies_length = 5;
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    assert(sim.last[0] == 5 && sim.last[2] == 1 && sim.last[3] == 1);
    assert(aic_sta_scan(sta, &scan) == AIC_STA_E_BUSY);
    {
        static const uint8_t survey[12] = {0x6c, 0x09, 0xa8, 0, 30, 0,
                                           0,    0,    7,    0, 0,  0};
        uint32_t ignored = sta->ignored;
        int events = sim.events;

        deliver(AIC_MM_CHANNEL_SURVEY_IND, survey, sizeof(survey));
        assert(sim.events == events + 1 && sta->ignored == ignored);
        assert(sim.event.type == AIC_LINK_SURVEY &&
               sim.event.u.survey.frequency == 2412 &&
               sim.event.u.survey.noise == -88 &&
               sim.event.u.survey.time_ms == 30 &&
               sim.event.u.survey.busy_ms == 7);
    }
    settle();
    assert(sim.scans == 1 && sim.scan_status == AIC_STA_SCAN_OK);
    assert(sim.entries == 2 && sta->scan == AIC_STA_SCAN_NONE);
    /* Channel 14 is left out; only 1-11 are active. */
    assert(sim.scan_payload[367] == 38 && sim.scan_payload[368] == 1);
    for (i = 0; i < 38; i++)
        assert(!(sim.scan_payload[6 * i + 3] & 1) == (i < 11));

    /* No SSID: nothing is transmitted anywhere. */
    passive.frequencies = some;
    passive.frequency_count = 2;
    assert(aic_sta_scan(sta, &passive) == AIC_STA_OK);
    settle();
    assert(sim.scans == 2 && sim.scan_payload[367] == 2);
    assert(sim.scan_payload[3] & 1 && sim.scan_payload[9] & 1);

    /* Results and an end that nobody waits for. */
    queue_beacon(2437);
    queue_scan_end(0);
    settle();
    assert(sim.entries == 4 && sim.scans == 2 && sta->ignored == 2);

    /* Abort, with and without a report of the end. */
    sim.no_scan_end = 1;
    assert(aic_sta_abort_scan(sta) == AIC_STA_E_STATE);
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    settle();
    assert(aic_sta_abort_scan(sta) == AIC_STA_OK);
    settle();
    assert(sim.scans == 3 && sim.scan_status == AIC_STA_SCAN_ABORTED);
    sim.no_cancel_end = 1;
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    settle();
    assert(aic_sta_abort_scan(sta) == AIC_STA_OK);
    settle();
    assert(sim.scans == 3);
    pass_time(AIC_STA_SCAN_ABORT_MS);
    assert(sim.scans == 4 && sim.scan_status == AIC_STA_SCAN_ABORTED);

    /* The late end must not finish the next scan. */
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    {
        message late = {AIC_SCANU_START_CFM, 3, {0}};

        deliver(late.id, late.bytes, late.length);
    }
    assert(sta->scan == AIC_STA_SCAN_STARTING && sim.scans == 4);
    settle();
    /* A scan that never ends is cancelled. */
    pass_time(5000 + 38 * 400 + 200);
    assert(sim.scans == 5 && sim.scan_status == AIC_STA_SCAN_TIMEOUT);

    /* Abort before the request has been sent. */
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    assert(aic_sta_abort_scan(sta) == AIC_STA_OK);
    assert(sim.scans == 6 && sta->state == AIC_STA_IDLE);
    settle();
    assert(count_sent(AIC_SCANU_START_REQ) == 5 && !sim.failed);

    scan.ssid_count = 4;
    assert(aic_sta_scan(sta, &scan) == AIC_STA_E_PARAMETER);
    free(sta);
}

static void test_open(void)
{
    aic_sta *sta = create_started();
    aic_sta_connect_request request = request_for(AIC_SUITE_NONE);
    aic_ssid wildcard = {0};
    aic_sta_scan_request scan = {0};
    message *m;

    assert(aic_sta_disconnect(sta, 3) == AIC_STA_E_STATE);
    connect_and_settle(sta, AIC_SUITE_NONE);
    assert(sim.connect_payload[0] == 4 && sim.connect_payload[61] == 1);
    assert(!memcmp(sim.connect_payload + 34, ap_mac, 6));
    assert(sim.connect_payload[48] == (1 | 8)); /* flags */
    assert(sim.request_ies == 4 && sim.response_ies == 6);
    /* The port opens by itself. */
    assert(sim.ports == 1 && sim.port_ok && sta->port_open);
    assert(sta->link.station == 5 && sta->link.association_id == 7);
    assert(aic_sta_connect(sta, &request) == AIC_STA_E_STATE);
    assert(aic_sta_add_key(sta, 0, 1, AIC_SUITE_CCMP, key_bytes, 16) ==
           AIC_STA_E_STATE);

    /* A duplicate indication is ignored. */
    queue_connect_result(0);
    settle();
    assert(sim.connects == 1 && sta->ignored == 1);

    /* Work while connected. */
    scan.ssids = &wildcard;
    scan.ssid_count = 1;
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    assert(aic_sta_query_station(sta) == AIC_STA_OK);
    assert(aic_sta_set_power_save(sta, AIC_POWER_SAVE_DYNAMIC) == AIC_STA_OK);
    assert(aic_sta_set_power_save(sta, 3) == AIC_STA_E_PARAMETER);
    assert(aic_sta_set_rssi_threshold(sta, -70, 4) == AIC_STA_OK);
    assert(aic_sta_report_traffic(sta, 1, 0) == AIC_STA_OK);
    settle();
    assert(sim.scans == 1 && sim.stations_ok == 1);
    assert(sim.last[0] == 5 && sim.last[1] == 1); /* traffic */

    m = queue_message(AIC_MM_TRAFFIC_REQ_IND, 3);
    m->bytes[0] = 5;
    m->bytes[1] = 2;
    settle();
    assert(sim.events == 1 && sim.event.type == AIC_LINK_TRAFFIC_REQUEST &&
           sim.event.u.traffic.packets == 2);
    m = queue_message(AIC_MM_TRAFFIC_REQ_IND, 3);
    m->bytes[0] = 6; /* somebody else */
    settle();
    assert(sim.events == 1);
    queue_message(AIC_MM_CHANNEL_PRE_SWITCH_IND, 1);
    settle();
    assert(sim.events == 2 && sim.event.type == AIC_LINK_CHANNEL_LEAVE);
    {
        /* The Wi-Fi Direct device comes and goes: no news, and no fault. */
        uint32_t ignored = sta->ignored;

        queue_message(AIC_MM_CHANNEL_PRE_SWITCH_IND, 1)->bytes[0] = 4;
        m = queue_message(AIC_MM_CHANNEL_SWITCH_IND, 4);
        m->bytes[0] = 4;
        m->bytes[1] = 1;
        settle();
        assert(sim.events == 2 && sta->ignored == ignored);
        queue_message(AIC_MM_CHANNEL_SWITCH_IND, 4)->bytes[0] = 4;
        settle();
        assert(sim.events == 2 && sta->ignored == ignored + 1);
    }

    /* The AP ends it. */
    queue_disconnect(8);
    queue_disconnect(8);
    settle();
    assert(sim.disconnects == 1 && sim.reason == 8 && !sim.local);
    assert(sta->state == AIC_STA_IDLE && !sta->port_open);

    /* The caller ends it. */
    connect_and_settle(sta, AIC_SUITE_NONE);
    assert(aic_sta_disconnect(sta, 3) == AIC_STA_OK);
    assert(aic_sta_disconnect(sta, 3) == AIC_STA_E_BUSY);
    assert(aic_sta_connect(sta, &request) == AIC_STA_E_BUSY);
    settle();
    assert(sim.disconnects == 2 && sim.local && sta->state == AIC_STA_IDLE);

    /* Without the indication the link is given up after a while; when it
     * comes during the next connection it is not taken for that one. */
    connect_and_settle(sta, AIC_SUITE_NONE);
    sim.no_disconnect_ind = 1;
    assert(aic_sta_disconnect(sta, 3) == AIC_STA_OK);
    settle();
    assert(sim.disconnects == 2);
    {
        static const uint8_t credits[3] = {5, 0, 4};
        uint32_t ignored = sta->ignored;
        int events = sim.events;

        /* The last credits of the link are neither news nor a fault. */
        assert(sta->state == AIC_STA_DISCONNECTING);
        deliver(AIC_ME_TX_CREDITS_UPDATE_IND, credits, sizeof(credits));
        assert(sim.events == events && sta->ignored == ignored);
        deliver(AIC_ME_TX_CREDITS_UPDATE_IND, credits, 2);
        assert(sta->ignored == ignored + 1);
    }
    pass_time(AIC_STA_DISCONNECT_MS);
    assert(sim.disconnects == 3 && sta->state == AIC_STA_IDLE);
    sim.hold_connect = 1;
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    queue_disconnect(3);
    settle();
    assert(sta->state == AIC_STA_CONNECTING && sim.connects == 3);
    queue_connect_result(0);
    settle();
    assert(sim.connects == 4 && sta->state == AIC_STA_LINKED);

    /* Stop takes the connection down first. */
    sim.no_disconnect_ind = 0;
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    assert(aic_sta_stop(sta) == AIC_STA_OK);
    assert(aic_sta_scan(sta, &scan) == AIC_STA_E_STATE);
    settle();
    assert(sim.stopped == 1 && sim.disconnects == 4 && sim.scans == 2);
    assert(!sim.failed);
    free(sta);
}

static void test_connect_errors(void)
{
    aic_sta *sta = create_started();
    aic_sta_connect_request request = request_for(AIC_SUITE_CCMP), bad;
    aic_ssid wildcard = {0};
    aic_sta_scan_request scan = {0};
    size_t before;

    scan.ssids = &wildcard;
    scan.ssid_count = 1;
    bad = request;
    bad.pairwise_cipher = AIC_SUITE_WEP40;
    assert(aic_sta_connect(sta, &bad) == AIC_STA_E_PARAMETER);
    bad = request;
    bad.ssid.length = 33;
    assert(aic_sta_connect(sta, &bad) == AIC_STA_E_PARAMETER);
    bad = request;
    bad.frequency = 2484; /* disabled */
    assert(aic_sta_connect(sta, &bad) == AIC_STA_E_PARAMETER);
    bad = request;
    bad.ies = key_bytes;
    bad.ies_length = 257;
    assert(aic_sta_connect(sta, &bad) == AIC_STA_E_PARAMETER);

    /* The AP refuses. */
    sim.connect_status = 17;
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    assert(aic_sta_scan(sta, &scan) == AIC_STA_E_BUSY);
    settle();
    assert(sim.connects == 1 && sim.outcome == AIC_STA_REJECTED &&
           sim.status == 17 && sta->state == AIC_STA_IDLE);
    sim.connect_status = 0;

    /* The firmware refuses. */
    sim.connect_confirm = AIC_CO_BUSY;
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    assert(sim.connects == 2 && sim.outcome == AIC_STA_REFUSED &&
           sim.status == AIC_CO_BUSY && sta->state == AIC_STA_IDLE);
    sim.connect_confirm = 0;

    /* No answer at all. */
    sim.hold_connect = 1;
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    pass_time(AIC_STA_CONNECT_MS - 1);
    assert(sim.connects == 2);
    pass_time(1);
    settle();
    assert(sim.connects == 3 && sim.outcome == AIC_STA_TIMEOUT);
    assert(sta->state == AIC_STA_IDLE && !sim.failed);

    /* The AP drops us before the association completes. */
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    queue_disconnect(2);
    settle();
    assert(sim.connects == 4 && sim.outcome == AIC_STA_LOST &&
           sim.status == 2 && !sim.disconnects);

    /* Disconnect while the request is on its way. */
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    assert(aic_sta_disconnect(sta, 3) == AIC_STA_OK);
    settle();
    assert(sim.connects == 5 && sim.outcome == AIC_STA_ABORTED);

    /* The success crosses the disconnect. */
    sim.hold_connect = 0;
    before = count_sent(AIC_SM_DISCONNECT_REQ);
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    deliver_next(); /* the confirmation; the result is still in the inbox */
    assert(aic_sta_disconnect(sta, 3) == AIC_STA_OK);
    settle();
    assert(sim.connects == 6 && sim.outcome == AIC_STA_ABORTED);
    assert(count_sent(AIC_SM_DISCONNECT_REQ) == before + 1);
    assert(!sim.connected && sta->state == AIC_STA_IDLE);

    /* The disconnect comes too early and has to be repeated. */
    sim.hold_connect = 1;
    sim.no_disconnect_ind = 1;
    before = count_sent(AIC_SM_DISCONNECT_REQ);
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    assert(aic_sta_disconnect(sta, 3) == AIC_STA_OK);
    settle();
    sim.no_disconnect_ind = 0;
    queue_connect_result(0);
    settle();
    assert(sim.connects == 7 && sim.outcome == AIC_STA_ABORTED);
    assert(count_sent(AIC_SM_DISCONNECT_REQ) == before + 2);
    assert(!sim.connected && sta->state == AIC_STA_IDLE);

    /* A success nobody waits for is undone. */
    queue_connect_result(0);
    settle();
    assert(count_sent(AIC_SM_DISCONNECT_REQ) == before + 3);
    assert(sim.connects == 7 && !sim.connected && !sim.disconnects);
    assert(sta->state == AIC_STA_IDLE);

    /* Another AP than the requested one. */
    request.bssid = own_mac;
    sim.hold_connect = 0;
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    assert(sim.connects == 8 && sim.outcome == AIC_STA_REJECTED);
    request.bssid = ap_mac;

    /* Connect during a scan: the scan ends first. */
    sim.no_scan_end = 1;
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    settle();
    before = count_sent(AIC_SM_CONNECT_REQ);
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    assert(count_sent(AIC_SM_CONNECT_REQ) == before && sim.scans == 0);
    settle();
    assert(sim.scans == 1 && sim.scan_status == AIC_STA_SCAN_ABORTED);
    assert(sim.connects == 9 && sta->state == AIC_STA_LINKED);
    assert(aic_sta_disconnect(sta, 3) == AIC_STA_OK);
    settle();

    /* And a disconnect while the connect still waits for the scan. */
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    settle();
    before = count_sent(AIC_SM_CONNECT_REQ);
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    assert(aic_sta_disconnect(sta, 3) == AIC_STA_OK);
    assert(sim.connects == 10 && sim.outcome == AIC_STA_ABORTED);
    settle();
    assert(count_sent(AIC_SM_CONNECT_REQ) == before && sim.scans == 2);

    /* The result overtakes the confirmation. A bad confirmation that comes
     * later must not end the connect after it. */
    {
        uint8_t refused = AIC_CO_FAIL;

        sim.hold_connect = 1;
        sim.no_confirm = AIC_SM_CONNECT_REQ + 1;
        assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
        queue_connect_result(17);
        settle();
        assert(sim.connects == 11 && sim.outcome == AIC_STA_REJECTED);
        assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
        sim.no_confirm = 0;
        sim.hold_connect = 0;
        deliver(AIC_SM_CONNECT_CFM, &refused, 1);
        assert(sta->state == AIC_STA_CONNECTING && sim.connects == 11);
        settle();
        assert(sim.connects == 12 && sta->state == AIC_STA_LINKED);
    }
    assert(aic_sta_disconnect(sta, 3) == AIC_STA_OK);
    settle();

    /* The end of a cancelled scan is not reported: the connect waits. */
    sim.no_cancel_end = 1;
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    settle();
    before = count_sent(AIC_SM_CONNECT_REQ);
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    assert(count_sent(AIC_SM_CONNECT_REQ) == before && sim.scans == 2);
    pass_time(AIC_STA_SCAN_ABORT_MS);
    settle();
    assert(sim.scans == 3 && sta->state == AIC_STA_LINKED);
    assert(!sim.failed);
    free(sta);
}

/* No key stays behind in the queue. */
static void check_wiped(const aic_sta *sta)
{
    const uint8_t *bytes = (const uint8_t *)sta->queue;
    size_t i;

    for (i = 0; i + 9 <= sizeof(sta->queue); i++)
        assert(memcmp(bytes + i, key_bytes, 9));
}

static void test_wpa2(void)
{
    aic_sta *sta = create_started();
    uint8_t frame[160];
    aic_ssid wildcard = {0};
    aic_sta_scan_request scan = {0};

    scan.ssids = &wildcard;
    scan.ssid_count = 1;
    connect_and_settle(sta, AIC_SUITE_CCMP);
    assert(!sim.ports && !sta->port_open);
    /* Nothing else during the handshake. */
    assert(aic_sta_scan(sta, &scan) == AIC_STA_E_BUSY);
    aic_sta_eapol_sent(sta, frame, eapol(frame, 0x010a, 22));

    /* The keys arrive before message 4 has left. */
    assert(aic_sta_add_key(sta, 0, 1, AIC_SUITE_CCMP, key_bytes, 16) ==
           AIC_STA_OK);
    assert(aic_sta_add_key(sta, 1, 0, AIC_SUITE_CCMP, key_bytes, 16) ==
           AIC_STA_OK);
    assert(aic_sta_open_port(sta, 1) == AIC_STA_OK);
    settle();
    assert(!count_sent(AIC_MM_KEY_ADD_REQ) && !sim.keys);
    send_message4(sta);
    assert(count_sent(AIC_MM_KEY_ADD_REQ) == 1);
    assert(sim.last[1] == 5 && sim.last[43] == 1 && sim.last[40] == 2 &&
           sim.last[4] == 16 && !memcmp(sim.last + 8, key_bytes, 16));
    settle();
    assert(sim.keys == 2 && sim.keys_ok == 2);
    assert(sim.ports == 1 && sim.port_ok && sta->port_open);
    assert(sta->group_keys[1].valid && sta->group_keys[1].hw_index == 21);

    check_wiped(sta);

    /* Renewed keys wait again. Nobody reports message 4 this time. */
    assert(aic_sta_add_key(sta, 0, 1, AIC_SUITE_CCMP, key_bytes, 16) ==
           AIC_STA_OK);
    settle();
    assert(sim.keys == 2);
    pass_time(AIC_STA_MESSAGE4_MS);
    assert(sim.keys == 3);
    /* A renewed group key does not wait. */
    assert(aic_sta_add_key(sta, 2, 0, AIC_SUITE_CCMP, key_bytes, 16) ==
           AIC_STA_OK);
    settle();
    assert(sim.keys == 4 && sim.last[0] == 2 && sim.last[1] == 0xff);
    check_wiped(sta);
    assert(aic_sta_add_key(sta, 4, 0, AIC_SUITE_BIP_CMAC, key_bytes, 16) ==
           AIC_STA_OK);
    settle();
    assert(aic_sta_delete_key(sta, 1, 0) == AIC_STA_OK);
    assert(!count_sent(AIC_MM_KEY_DEL_REQ));

    assert(aic_sta_add_key(sta, 8, 0, AIC_SUITE_CCMP, key_bytes, 16) ==
           AIC_STA_E_PARAMETER);
    assert(aic_sta_add_key(sta, 1, 0, AIC_SUITE_CCMP, key_bytes, 15) ==
           AIC_STA_E_PARAMETER);

    /* A requested disconnect removes the three group keys. */
    assert(aic_sta_disconnect(sta, 3) == AIC_STA_OK);
    settle();
    assert(count_sent(AIC_MM_KEY_DEL_REQ) == 3 && sim.disconnects == 1);
    assert(sta->state == AIC_STA_IDLE);

    /* Message 4 first, then the keys; the AP then leaves. */
    sim.keys = sim.ports = 0;
    connect_and_settle(sta, AIC_SUITE_CCMP);
    send_message4(sta);
    assert(aic_sta_add_key(sta, 0, 1, AIC_SUITE_CCMP, key_bytes, 16) ==
           AIC_STA_OK);
    assert(sim.sent[sim.sent_count - 1] == AIC_MM_KEY_ADD_REQ);
    assert(aic_sta_open_port(sta, 1) == AIC_STA_OK);
    {
        message gone = {AIC_SM_DISCONNECT_IND, 6, {15, 0, 1}};

        /* The key is with the firmware, the port request is not. */
        deliver(gone.id, gone.bytes, gone.length);
    }
    assert(sim.disconnects == 2 && sim.reason == 15 && !sim.local);
    assert(sim.keys == 1 && sim.ports == 1 && !sim.port_ok);
    settle();
    assert(sim.keys == 1 && !sta->pairwise_ready && !sta->queued);

    /* A key the firmware refuses keeps the port closed. */
    sim.keys = sim.keys_ok = sim.ports = 0;
    connect_and_settle(sta, AIC_SUITE_CCMP);
    sim.key_status = 1;
    send_message4(sta);
    assert(aic_sta_add_key(sta, 0, 1, AIC_SUITE_CCMP, key_bytes, 16) ==
           AIC_STA_OK);
    assert(aic_sta_open_port(sta, 1) == AIC_STA_OK);
    settle();
    assert(sim.keys == 1 && !sim.keys_ok);
    assert(sim.ports == 1 && !sim.port_ok && !sta->port_open);
    free(sta);
}

static void test_sae(void)
{
    aic_sta *sta = create_started();
    aic_sta_connect_request request = request_for(AIC_SUITE_CCMP);
    message again = {AIC_SM_EXTERNAL_AUTH_IND, 44, {1, 4}};

    memcpy(again.bytes + 34, ap_mac, 6);
    sim.sae = 1;
    request.auth = AIC_AUTH_SAE;
    request.mfp = 1;
    assert(aic_sta_external_auth_done(sta, 0) == AIC_STA_E_STATE);
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    assert(sim.connect_payload[59] == 3 && sim.connect_payload[48] & 0x10);
    assert(sim.auths == 1 && sta->auth_pending && !sim.connects);
    deliver(again.id, again.bytes, again.length);
    assert(sim.auths == 1);
    pass_time(AIC_STA_AUTH_MS - 1);
    assert(aic_sta_external_auth_done(sta, 0) == AIC_STA_OK);
    settle();
    assert(sim.connects == 1 && sta->state == AIC_STA_LINKED);
    assert(aic_sta_disconnect(sta, 3) == AIC_STA_OK);
    settle();

    /* SAE fails, then nobody answers. */
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    assert(aic_sta_external_auth_done(sta, 1) == AIC_STA_OK);
    settle();
    assert(sim.connects == 2 && sim.outcome == AIC_STA_REJECTED);
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    pass_time(AIC_STA_AUTH_MS);
    settle();
    assert(sim.connects == 3 && sim.outcome == AIC_STA_TIMEOUT);

    /* The firmware asks although another method was requested. */
    request.auth = AIC_AUTH_OPEN;
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    assert(sim.auths == 3 && sim.connects == 4 &&
           sim.outcome == AIC_STA_REJECTED);
    free(sta);
}

static void test_failures(void)
{
    aic_sta_connect_request request = request_for(AIC_SUITE_NONE);
    aic_ssid wildcard = {0};
    aic_sta_scan_request scan = {0};
    aic_sta *sta;
    message *m;

    scan.ssids = &wildcard;
    scan.ssid_count = 1;

    /* The connect request is never confirmed. */
    sta = create_started();
    sim.no_confirm = AIC_SM_CONNECT_REQ + 1;
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    pass_time(AIC_STA_COMMAND_MS);
    check_dead(sta, AIC_STA_FAIL_TIMEOUT);
    assert(sim.connects == 1 && sim.outcome == AIC_STA_DEAD);
    free(sta);

    /* A panic while connected and scanning. */
    sta = create_started();
    connect_and_settle(sta, AIC_SUITE_NONE);
    sim.no_scan_end = 1;
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    settle();
    m = queue_message(AIC_MM_FW_ASSERT_IND, 12);
    memcpy(m->bytes, "\377\377\377\377oops\n", 9);
    settle();
    check_dead(sta, AIC_STA_FAIL_FIRMWARE);
    assert(sim.scans == 1 && sim.scan_status == AIC_STA_SCAN_ABORTED);
    assert(sim.disconnects == 1 && sim.local);
    free(sta);

    /* The device disappears; keys and queries are still answered. */
    sta = create_started();
    connect_and_settle(sta, AIC_SUITE_CCMP);
    assert(aic_sta_query_station(sta) == AIC_STA_OK);
    assert(aic_sta_add_key(sta, 0, 1, AIC_SUITE_CCMP, key_bytes, 16) ==
           AIC_STA_OK);
    assert(aic_sta_open_port(sta, 1) == AIC_STA_OK);
    aic_sta_on_bus_error(sta);
    aic_sta_on_bus_error(sta);
    check_dead(sta, AIC_STA_FAIL_BUS);
    assert(sim.stations == 1 && !sim.stations_ok);
    assert(sim.keys == 1 && !sim.keys_ok && sim.ports == 1 && !sim.port_ok);
    free(sta);

    /* A caller that matches the confirmations itself. */
    sta = create(0);
    assert(aic_sta_start(sta) == AIC_STA_OK);
    aic_sta_on_command_result(sta, AIC_MM_RESET_REQ, AIC_STA_COMMAND_OK,
                              (const uint8_t *)"", 0);
    assert(sta->ignored == 1);
    aic_sta_on_command_result(sta, AIC_MM_SET_STACK_START_REQ,
                              AIC_STA_COMMAND_OK, NULL, 0);
    assert(sim.sent_count == 1);
    sim.outstanding = 0;
    aic_sta_on_command_result(sta, AIC_MM_SET_STACK_START_REQ,
                              AIC_STA_COMMAND_OK, (const uint8_t *)"\1", 2);
    assert(sim.sent_count == 2);
    aic_sta_on_command_result(sta, AIC_MM_GET_FW_VERSION_REQ,
                              AIC_STA_COMMAND_NO_ANSWER, NULL, 0);
    check_dead(sta, AIC_STA_FAIL_TIMEOUT);
    free(sta);
}

/* ---- another machine has the firmware ---- */

static void queue_foreign(uint16_t id, size_t length, size_t vif_at)
{
    queue_message(id, length)->bytes[vif_at] = 2;
}

static void test_secondary(void)
{
    static const uint16_t channel = 2437;
    static const aic_ssid direct = {7, {'D', 'I', 'R', 'E', 'C', 'T', '-'}};
    aic_channel channels[AIC_SCAN_CHANNEL_MAX];
    size_t count = aic_channels_world(channels, AIC_SCAN_CHANNEL_MAX);
    aic_sta_connect_request request = request_for(AIC_SUITE_CCMP);
    aic_sta_scan_request scan = {0};
    aic_sta_config config;
    aic_sta *sta = create(0);

    config = sta->config;
    config.secondary = config.p2p_client = 1;
    assert(aic_sta_init(sta, &ops, &sim, &config, channels, count) ==
           AIC_STA_E_PARAMETER);
    config.has_identity = config.has_5g = 1;
    assert(aic_sta_init(sta, &ops, &sim, &config, channels, count) ==
           AIC_STA_E_PARAMETER);
    memcpy(config.mac, own_mac, 6);
    assert(aic_sta_init(sta, &ops, &sim, &config, channels, count) ==
           AIC_STA_OK);

    /* Only the interface, and it is that of a client. */
    assert(aic_sta_start(sta) == AIC_STA_OK);
    settle();
    assert(sim.started == 1 && sim.sent_count == 1);
    assert(sim.sent[0] == AIC_MM_ADD_IF_REQ && sim.last[8] == 1);
    assert(aic_sta_set_channels(sta, channels, count) == AIC_STA_OK);
    assert(sim.sent_count == 1);

    /* A search in the name of another interface. */
    scan.frequencies = &channel;
    scan.frequency_count = 1;
    scan.ssids = &direct;
    scan.ssid_count = 1;
    scan.other_vif = scan.no_cck = 1;
    scan.vif = AIC_VIF_COUNT;
    assert(aic_sta_scan(sta, &scan) == AIC_STA_E_PARAMETER);
    scan.vif = 0;
    assert(aic_sta_scan(sta, &scan) == AIC_STA_OK);
    settle();
    assert(sim.scans_ok == 1 && !sim.scan_payload[366] &&
           sim.scan_payload[369] == 1 && !(sim.scan_payload[3] & 1));

    /* Nobody else's link is ours, and none of it is worth a count. */
    assert(aic_sta_connect(sta, &request) == AIC_STA_OK);
    settle();
    assert(sim.connected == 1 && !sta->ignored);
    queue_foreign(AIC_SM_CONNECT_IND, AIC_CONNECT_RESULT_SIZE, 9);
    queue_foreign(AIC_SM_DISCONNECT_IND, 6, 2);
    queue_foreign(AIC_SM_EXTERNAL_AUTH_IND, 44, 0);
    queue_foreign(AIC_MM_PKTLOSS_IND, 12, 0);
    settle();
    assert(sta->state == AIC_STA_LINKED && !sim.disconnects && !sim.auths);
    assert(!sta->ignored && !sim.events);

    /* The firmware goes on without this interface. */
    assert(aic_sta_stop(sta) == AIC_STA_OK);
    settle();
    assert(sim.stopped == 1 && sim.disconnects == 1);
    assert(count_sent(AIC_MM_REMOVE_IF_REQ) == 1 &&
           !count_sent(AIC_MM_RESET_REQ));
    assert(aic_sta_start(sta) == AIC_STA_OK);
    settle();
    assert(sim.started == 2 && count_sent(AIC_MM_ADD_IF_REQ) == 2);
    free(sta);
}

/* ---- random operations, messages and timing ---- */

static uint32_t random_state;

static uint32_t next_random(uint32_t limit)
{
    random_state = random_state * 1664525u + 1013904223u;
    return (random_state >> 8) % limit;
}

static void random_message(aic_sta *sta)
{
    static const uint16_t ids[] = {
        AIC_SCANU_RESULT_IND, AIC_SCANU_START_CFM, AIC_SM_CONNECT_IND,
        AIC_SM_CONNECT_IND, AIC_SM_DISCONNECT_IND, AIC_SM_EXTERNAL_AUTH_IND,
        AIC_MM_TRAFFIC_REQ_IND, AIC_MM_PS_CHANGE_IND,
        AIC_ME_TX_CREDITS_UPDATE_IND, AIC_MM_CHANNEL_PRE_SWITCH_IND,
        AIC_MM_CHANNEL_SWITCH_IND, AIC_MM_CSA_TRAFFIC_IND,
        AIC_MM_CSA_FINISH_IND, AIC_MM_PKTLOSS_IND, AIC_MM_RSSI_STATUS_IND,
        AIC_MM_CHANNEL_SURVEY_IND,
        AIC_ME_TKIP_MIC_FAILURE_IND
    };
    message m;
    uint32_t kind = next_random(8), i;
    size_t head = sim.head;

    memset(&m, 0, sizeof(m));
    if (kind < 4 && sta->active) {
        m.id = sim.outstanding;
        m.length = 32;
        /* Mostly plausible: success, small indices, a valid address. */
        for (i = 0; i < 32; i++)
            m.bytes[i] = (uint8_t)(next_random(6) ? 0 : next_random(4));
        if (sta->queue[0].id == AIC_MM_GET_MAC_ADDR_REQ)
            m.bytes[0] = 2;
    } else if (kind == 4) {
        queue_connect_result((uint16_t)(next_random(3) ? 0 : 1));
        m = sim.inbox[head % 64];
    } else if (kind == 7 && sta->scan) {
        queue_scan_end((uint8_t)(next_random(4) == 0));
        m = sim.inbox[head % 64];
    } else if (kind == 5) {
        queue_disconnect((uint16_t)next_random(20));
        m = sim.inbox[head % 64];
    } else {
        m.id = ids[next_random(sizeof(ids) / sizeof(ids[0]))];
        m.length = next_random(60);
        for (i = 0; i < m.length; i++)
            m.bytes[i] = (uint8_t)(next_random(3) ? next_random(6)
                                                  : next_random(256));
        if (!next_random(200))
            m.id = (uint16_t)next_random(65536);
    }
    sim.head = sim.tail;
    /* The VIF number is random in this test. */
    if (kind == 4 || (kind == 6 && m.id == AIC_SM_CONNECT_IND))
        m.bytes[9] = sta->identity.vif;
    if (kind == 5)
        m.bytes[2] = sta->identity.vif;
    /* Truncation and damage. */
    if (!next_random(12) && m.length)
        m.length = next_random((uint32_t)m.length);
    if (!next_random(12) && m.length)
        m.bytes[next_random((uint32_t)m.length)] = (uint8_t)next_random(256);
    deliver(m.id, m.bytes, m.length);
}

static void test_random(void)
{
    static const uint8_t ciphers[] = {AIC_SUITE_NONE, AIC_SUITE_CCMP,
                                      AIC_SUITE_TKIP, AIC_SUITE_GCMP_256};
    unsigned linked = 0, stopped = 0, scanned = 0;
    int round;

    random_state = 8800;
    for (round = 0; round < 4000; round++) {
        int starts = 0, stops = 0, scans = 0, connects = 0, keys = 0;
        int ports = 0, stations = 0, step;
        aic_sta *sta = create(next_random(0xffffff) << 8);
        aic_ssid wildcard = {0};

        sim.random = 1;
        sta->config.abi = (aic_abi)next_random(AIC_ABI_COUNT);
        for (step = 0; step < 250; step++) {
            aic_sta_scan_request scan = {0};
            aic_sta_connect_request request =
                request_for(ciphers[next_random(4)]);
            uint8_t frame[160];
            uint32_t pairwise;

            /* The start is long; give it a chance. */
            if (sta->state == AIC_STA_STARTING && next_random(60)) {
                random_message(sta);
                continue;
            }
            switch (next_random(24)) {
            case 0:
                starts += aic_sta_start(sta) == AIC_STA_OK;
                break;
            case 1:
                if (!next_random(8))
                    stops += aic_sta_stop(sta) == AIC_STA_OK;
                break;
            case 2:
                scan.ssids = &wildcard;
                scan.ssid_count = next_random(2);
                scans += aic_sta_scan(sta, &scan) == AIC_STA_OK;
                break;
            case 3:
                aic_sta_abort_scan(sta);
                break;
            case 4:
            case 5:
                if (request.pairwise_cipher != AIC_SUITE_NONE &&
                    next_random(2))
                    request.auth = AIC_AUTH_SAE;
                if (next_random(2))
                    request.bssid = NULL;
                connects += aic_sta_connect(sta, &request) == AIC_STA_OK;
                break;
            case 6:
                if (!next_random(3))
                    aic_sta_disconnect(sta, (uint16_t)next_random(40));
                break;
            case 7:
                aic_sta_external_auth_done(sta, (uint16_t)next_random(2));
                break;
            case 8:
            case 9:
                pairwise = next_random(2);
                keys += aic_sta_add_key(sta, (uint8_t)next_random(9),
                                        (int)pairwise, AIC_SUITE_CCMP,
                                        key_bytes, 16) == AIC_STA_OK;
                break;
            case 10:
                ports += aic_sta_open_port(sta, (int)next_random(3)) ==
                         AIC_STA_OK;
                break;
            case 11:
                if (next_random(2))
                    send_message4(sta);
                else
                    aic_sta_eapol_sent(sta, frame, eapol(frame, 0x010a, 22));
                break;
            case 12:
                stations += aic_sta_query_station(sta) == AIC_STA_OK;
                break;
            case 13:
                aic_sta_set_power_save(sta, (uint8_t)next_random(4));
                aic_sta_report_traffic(sta, 1, 0);
                aic_sta_delete_key(sta, 1, 0);
                break;
            case 14:
                sim.time += next_random(3000);
                aic_sta_on_timeout(sta);
                break;
            case 15:
                aic_sta_on_timeout(sta); /* too early */
                break;
            default:
                random_message(sta);
                break;
            }
            assert(sta->queued <= AIC_STA_QUEUE);
            assert(!sta->active || sta->queued);
            assert(sta->active == (sim.outstanding != 0) ||
                   sta->state == AIC_STA_FAILED);
            assert(!sta->port_open || sta->state == AIC_STA_LINKED);
            assert(!sta->port_open || !sta->protected_link ||
                   sta->pairwise_ready);
            assert((sta->state == AIC_STA_LINKED) <=
                   (sim.connected == sim.disconnects + 1));
            /* Something always leads on, unless nothing is going on. */
            assert(sim.timer_on || (!sta->queued && !sta->scan &&
                                    (sta->state == AIC_STA_STOPPED ||
                                     sta->state == AIC_STA_IDLE ||
                                     sta->state == AIC_STA_LINKED ||
                                     sta->state == AIC_STA_FAILED)));
            linked += sta->state == AIC_STA_LINKED;
        }
        stopped += (unsigned)sim.stopped;
        scanned += (unsigned)sim.scans_ok;
        aic_sta_on_bus_error(sta);

        /* Every accepted operation has been completed once. */
        assert(sta->state == AIC_STA_FAILED || sta->state == AIC_STA_STOPPED);
        assert(sim.scans == scans && sim.connects == connects);
        assert(sim.keys == keys && sim.stations == stations);
        assert(sim.ports >= ports && sim.ports <= ports + sim.connected);
        assert(sim.connected == sim.disconnects);
        assert(sim.stopped <= stops && sim.stopped + sim.failed >= stops);
        assert(sim.started + sim.stopped + sim.failed >= starts);
        free(sta);
    }
    /* The rounds must really reach the interesting states. */
    assert(linked > 10000 && stopped > 100 && scanned > 100);
}

int main(void)
{
    test_tables();
    test_start_stop();
    test_scan();
    test_open();
    test_connect_errors();
    test_wpa2();
    test_sae();
    test_failures();
    test_secondary();
    test_random();
    puts("AIC8800 station: passed");
    return 0;
}
