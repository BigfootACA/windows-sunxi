/* SPDX-License-Identifier: GPL-2.0-only */
#include "aic_sta.h"
#include "../chip/aic_start.h"
#include <string.h>

enum { DL_COMMAND = 0, DL_SCAN, DL_LINK, DL_MESSAGE4, DL_COUNT };

enum {
    START_STACK = 0,
    START_FW_VERSION,
    START_POWER_LEVELS,
    START_POWER_ADJUST,
    START_POWER_OFFSET,
    START_RF_CALIBRATION,
    START_RADIO,
    START_MAC,
    START_RESET,
    START_VERSION,
    START_CONFIG,
    START_CHANNELS,
    START_MM,
    START_RUNNING,
    START_COEX,
    START_ADD_IF,
    START_DONE
};

enum { STOP_REMOVE_IF = 0, STOP_RESET, STOP_DONE };

enum { REASON_LEAVING = 3, STATUS_UNSPECIFIED = 1 };

/*
 * Power limits for an unknown country, from the "UNSET" column of the
 * vendor's aic_powerlimit_8800d80.txt (20 MHz tables). Those are the limits
 * of the vendor's reference module, which it derives from the Linux
 * regulatory database; a board with another antenna may need less.
 */
static const aic_channel_rule world_rules[] = {
    {2412, 2412, 0, 15},
    {2417, 2462, 0, 16},
    {2467, 2472, AIC_CHANNEL_PASSIVE, 12},
    {5180, 5240, AIC_CHANNEL_PASSIVE, 15},
    {5260, 5320, AIC_CHANNEL_PASSIVE | AIC_CHANNEL_RADAR, 15},
    {5500, 5720, AIC_CHANNEL_PASSIVE | AIC_CHANNEL_RADAR, 15},
    {5745, 5825, AIC_CHANNEL_PASSIVE, 11}
};

/* Centre frequencies the firmware knows, as first, last, step. */
static const uint16_t known_channels[][3] = {
    {2412, 2472, 5}, {2484, 2484, 5},   {5180, 5320, 20},
    {5500, 5720, 20}, {5745, 5825, 20}
};

static const uint8_t no_payload[1] = {0};
static const uint8_t no_mac[AIC_ETH_ALEN] = {0};

size_t aic_channels_apply(aic_channel *out, size_t capacity,
                          const aic_channel_rule *rules, size_t count)
{
    size_t used = 0, group, i;

    if (!out || (count && !rules))
        return 0;
    for (group = 0; group < sizeof(known_channels) / sizeof(known_channels[0]);
         group++) {
        uint16_t frequency = known_channels[group][0];

        for (; frequency <= known_channels[group][1];
             frequency = (uint16_t)(frequency + known_channels[group][2])) {
            aic_channel *channel;

            if (used == capacity)
                return 0;
            channel = &out[used++];
            channel->frequency = frequency;
            channel->band =
                (uint8_t)(frequency < 5000 ? AIC_BAND_2G4 : AIC_BAND_5G);
            channel->flags = AIC_CHANNEL_DISABLED;
            channel->max_power = 0;
            for (i = 0; i < count; i++) {
                if (frequency < rules[i].first || frequency > rules[i].last)
                    continue;
                channel->flags = rules[i].flags;
                channel->max_power = rules[i].max_power;
                break;
            }
        }
    }
    return used;
}

size_t aic_channels_world(aic_channel *out, size_t capacity)
{
    return aic_channels_apply(out, capacity, world_rules,
                              sizeof(world_rules) / sizeof(world_rules[0]));
}

uint8_t aic_channel_number(uint16_t frequency)
{
    if (frequency == 2484)
        return 14;
    if (frequency >= 2412 && frequency <= 2472 && (frequency - 2407) % 5 == 0)
        return (uint8_t)((frequency - 2407) / 5);
    if (frequency >= 5180 && frequency <= 5885 && frequency % 5 == 0)
        return (uint8_t)((frequency - 5000) / 5);
    return 0;
}

void aic_sta_config_d80(aic_sta_config *config, aic_abi abi, uint8_t modes,
                        uint8_t max_width)
{
    /*
     * The transmit power of the firmware package (aic8800D80/
     * aic_userconfig_8800d80.txt). The driver's built-in values are 2 dB
     * higher and only meant for a missing file.
     */
    static const aic_power_levels levels = {
        {18, 18, 18, 18, 18, 18, 18, 18, 16, 16, 15, 15},
        {18, 18, 18, 18, 16, 16, 15, 15, 14, 14},
        {18, 18, 18, 18, 16, 16, 15, 15, 14, 14, 13, 13},
        {-128, -128, -128, -128, 18, 18, 18, 18, 16, 16, 15, 15},
        {18, 18, 18, 18, 16, 16, 15, 15, 14, 14},
        {18, 18, 18, 18, 16, 16, 14, 14, 13, 13, 12, 12}
    };
    aic_radio radio = {AIC_WIDTH_80, 1, 11, 1};

    if (!config)
        return;
    memset(config, 0, sizeof(*config));
    config->abi = abi;
    config->vendor_info = 0x20;
    config->station_marker = abi == AIC_ABI_USB || abi == AIC_ABI_SDIO;
    config->uapsd_queues = 1; /* voice */
    radio.max_width = max_width;
    aic_default_capabilities(&config->capabilities, modes, &radio);
    config->has_power_levels = 1;
    config->power_levels = levels;
    config->has_rf_calibration = 1;
    config->rf_calibration.calibrate_2g4 = 0x0f8f;
    config->rf_calibration.calibrate_5g = 0x0f0f;
    config->rf_calibration.alpha = 0x0c34c008;
    config->rf_calibration.bt_parameter = 0x00264203;
}


int aic_sta_config_device(aic_sta_config *config, const aic_device_id *device,
                          int h_variant, uint8_t modes, uint8_t max_width)
{
    aic_radio radio;

    if (!config || !aic_device_radio(device, &radio))
        return 0;
    memset(config, 0, sizeof(*config));
    config->abi = (aic_abi)aic_device_abi(device);
    config->vendor_info = aic_chip_get(device->chip)->vendor_info;
    config->uapsd_queues = 1; /* voice */
    config->has_chip = 1;
    config->chip = device->chip;
    config->h_variant = h_variant != 0;
    config->station_marker = device->chip != AIC_CHIP_D80X2;
    if (max_width < radio.max_width)
        radio.max_width = max_width;
    aic_default_capabilities(&config->capabilities, modes, &radio);
    return 1;
}

int aic_eapol_message(const uint8_t *eapol, size_t length)
{
    size_t body;
    uint32_t info;

    /* 95: an EAPOL-Key body with a 16 byte MIC and no key data. */
    if (!eapol || length < 4 + 95 || eapol[1] != 3)
        return 0;
    body = ((size_t)eapol[2] << 8) | eapol[3];
    if (body < 95 || body > length - 4 || (eapol[4] != 2 && eapol[4] != 254))
        return 0;
    info = ((uint32_t)eapol[5] << 8) | eapol[6];
    if (!(info & 0x0008) || (info & 0x0c00)) /* group; error or request */
        return 0;
    if (info & 0x0080)
        return info & 0x0100 ? 3 : 1;
    if (!(info & 0x0100))
        return 0;
    /* Message 2 carries the RSN or WPA element. With RSN its Secure bit is
     * only set when keys are renewed. A MIC may be 24 bytes long. */
    if (eapol[4] == 2 && !(info & 0x0200))
        return 2;
    return body <= 103 ? 4 : 2;
}

static void note(aic_sta *sta, int level, const char *text, uint32_t a,
                 uint32_t b)
{
    if (sta->ops->log)
        sta->ops->log(sta->owner, level, text, a, b);
}

static void ignore(aic_sta *sta, const char *text, uint32_t id)
{
    sta->ignored++;
    note(sta, AIC_STA_LOG_INFO, text, id, (uint32_t)sta->state);
}

/* An indication for the interface of another machine is no fault. */
static int foreign(const aic_sta *sta, uint8_t vif)
{
    return vif != sta->identity.vif;
}

static void arm(aic_sta *sta, int which, uint32_t delay)
{
    sta->deadlines[which].armed = 1;
    sta->deadlines[which].at = sta->ops->now(sta->owner) + delay;
}

static void disarm(aic_sta *sta, int which)
{
    sta->deadlines[which].armed = 0;
}

/* ---- request queue ---- */

/* The next free entry; it only counts after post(). */
static aic_sta_command *reserve(aic_sta *sta, uint16_t id, uint16_t confirm,
                                int urgent)
{
    size_t limit = urgent ? AIC_STA_QUEUE
                          : AIC_STA_QUEUE - AIC_STA_QUEUE_RESERVE;
    aic_sta_command *command;

    if (sta->queued >= limit)
        return NULL;
    command = &sta->queue[sta->queued];
    command->id = id;
    command->confirm = confirm;
    command->length = 0;
    command->index = 0;
    command->pairwise = 0;
    command->dropped = 0;
    return command;
}

static void post(aic_sta *sta, aic_sta_command *command, size_t length)
{
    command->length = (uint16_t)length;
    sta->queued++;
}

static void remove_command(aic_sta *sta, size_t index)
{
    sta->queued--;
    if (index < sta->queued)
        memmove(&sta->queue[index], &sta->queue[index + 1],
                (sta->queued - index) * sizeof(sta->queue[0]));
    /* The entry may have held a key. */
    memset(&sta->queue[sta->queued], 0, sizeof(sta->queue[0]));
}

/* Index of a request that has not been sent yet, or queued. */
static size_t find_unsent(const aic_sta *sta, uint16_t id)
{
    size_t i;

    for (i = sta->active ? 1 : 0; i < sta->queued; i++)
        if (sta->queue[i].id == id)
            break;
    return i < sta->queued ? i : sta->queued;
}

/* Unsent or not confirmed yet. */
static int is_queued(const aic_sta *sta, uint16_t id)
{
    size_t i;

    for (i = 0; i < sta->queued; i++)
        if (sta->queue[i].id == id)
            return 1;
    return 0;
}

static int drop_unsent(aic_sta *sta, uint16_t id)
{
    size_t i = find_unsent(sta, id);

    if (i == sta->queued)
        return 0;
    remove_command(sta, i);
    return 1;
}

static void report_key(aic_sta *sta, uint8_t index, uint8_t pairwise, int ok)
{
    if (sta->ops->key_done)
        sta->ops->key_done(sta->owner, index, pairwise, ok);
}

static void report_port(aic_sta *sta, uint8_t open, int ok)
{
    if (sta->ops->port_done)
        sta->ops->port_done(sta->owner, open, ok);
}

static void report_station(aic_sta *sta, const aic_station_info *info)
{
    if (sta->ops->station_info)
        sta->ops->station_info(sta->owner, info);
}

/* Requests that make no sense once the link is gone. */
static int belongs_to_link(uint16_t id)
{
    return id == AIC_MM_KEY_ADD_REQ || id == AIC_ME_SET_CONTROL_PORT_REQ ||
           id == AIC_SM_EXTERNAL_AUTH_RSP || id == AIC_MM_GET_STA_INFO_REQ ||
           id == AIC_ME_TRAFFIC_IND_REQ || id == AIC_SM_DISCONNECT_REQ;
}

static void report_dropped(aic_sta *sta, uint16_t id, uint8_t index,
                           uint8_t pairwise)
{
    if (id == AIC_MM_KEY_ADD_REQ)
        report_key(sta, index, pairwise, 0);
    else if (id == AIC_ME_SET_CONTROL_PORT_REQ)
        report_port(sta, index, 0);
    else if (id == AIC_MM_GET_STA_INFO_REQ)
        report_station(sta, NULL);
}

/* Complete and remove them. One that is with the firmware has to keep its
 * place until it is confirmed. */
static void drop_link_requests(aic_sta *sta)
{
    size_t i = 0;

    while (i < sta->queued) {
        aic_sta_command *command = &sta->queue[i];
        uint16_t id = command->id;
        uint8_t index = command->index, pairwise = command->pairwise;
        int in_firmware = i == 0 && sta->active;

        if (!belongs_to_link(id) || command->dropped) {
            i++;
            continue;
        }
        if (in_firmware) {
            command->dropped = 1;
            i++;
        } else {
            remove_command(sta, i);
        }
        report_dropped(sta, id, index, pairwise);
    }
    disarm(sta, DL_MESSAGE4);
}

/* ---- failure ---- */

static void report_connect(aic_sta *sta, int outcome, uint16_t status,
                           const aic_connect_result *link)
{
    aic_sta_connect_report report;

    sta->connect_owed = 0;
    report.outcome = outcome;
    report.status = status;
    report.link = link;
    if (sta->ops->connect_done)
        sta->ops->connect_done(sta->owner, &report);
}

static void clear_link(aic_sta *sta)
{
    memset(&sta->link, 0, sizeof(sta->link));
    sta->connect_sent = 0;
    sta->auth_pending = 0;
    sta->port_open = 0;
    sta->pairwise_ready = 0;
    sta->message4_sent = 0;
    disarm(sta, DL_LINK);
    disarm(sta, DL_MESSAGE4);
}

static void fail(aic_sta *sta, int reason, uint32_t detail)
{
    int scanning = sta->scan != AIC_STA_SCAN_NONE;
    int i;

    if (sta->state == AIC_STA_FAILED || sta->state == AIC_STA_STOPPED)
        return;
    note(sta, AIC_STA_LOG_ERROR, "firmware lost: reason, detail",
         (uint32_t)reason, detail);
    sta->state = AIC_STA_FAILED;
    sta->scan = AIC_STA_SCAN_NONE;
    sta->active = 0;
    sta->loaded = 0;
    sta->vif_added = 0;
    drop_link_requests(sta);
    memset(sta->queue, 0, sizeof(sta->queue));
    sta->queued = 0;
    memset(sta->group_keys, 0, sizeof(sta->group_keys));
    clear_link(sta);
    for (i = 0; i < DL_COUNT; i++)
        disarm(sta, i);
    if (scanning && sta->ops->scan_done)
        sta->ops->scan_done(sta->owner, AIC_STA_SCAN_ABORTED);
    if (sta->connect_owed)
        report_connect(sta, AIC_STA_DEAD, 0, NULL);
    if (sta->disconnect_owed) {
        sta->disconnect_owed = 0;
        if (sta->ops->disconnected)
            sta->ops->disconnected(sta->owner, REASON_LEAVING, 1);
    }
    if (sta->ops->failed)
        sta->ops->failed(sta->owner, reason, detail);
}

/* ---- scan ---- */

static int usable(const aic_sta *sta, const aic_channel *channel)
{
    return !(channel->flags & AIC_CHANNEL_DISABLED) &&
           (channel->band == AIC_BAND_2G4 || sta->identity.has_5g);
}

static const aic_channel *find_channel(const aic_sta *sta, uint16_t frequency)
{
    size_t i;

    for (i = 0; i < sta->channel_count; i++)
        if (sta->channels[i].frequency == frequency)
            return usable(sta, &sta->channels[i]) ? &sta->channels[i] : NULL;
    return NULL;
}

static void end_scan(aic_sta *sta, int status)
{
    drop_unsent(sta, AIC_SCANU_CANCEL_REQ);
    sta->scan = AIC_STA_SCAN_NONE;
    disarm(sta, DL_SCAN);
    if (sta->ops->scan_done)
        sta->ops->scan_done(sta->owner, status);
}

static void abort_scan(aic_sta *sta, int status)
{
    aic_sta_command *command;

    if (sta->scan != AIC_STA_SCAN_STARTING &&
        sta->scan != AIC_STA_SCAN_RUNNING)
        return;
    if (sta->scan == AIC_STA_SCAN_STARTING &&
        drop_unsent(sta, AIC_SCANU_START_REQ)) {
        drop_unsent(sta, AIC_SCANU_VENDOR_IE_REQ);
        end_scan(sta, status);
        return;
    }
    command = reserve(sta, AIC_SCANU_CANCEL_REQ, AIC_SCANU_CANCEL_CFM, 1);
    if (!command) {
        fail(sta, AIC_STA_FAIL_SEND, AIC_SCANU_CANCEL_REQ);
        return;
    }
    post(sta, command, 0);
    sta->scan = AIC_STA_SCAN_ABORTING;
    sta->scan_result = status;
    disarm(sta, DL_SCAN);
}

static void on_scan_end(aic_sta *sta, const uint8_t *payload, size_t length)
{
    uint8_t status;

    /* Before the request is accepted this can only belong to the scan
     * before it. */
    if (sta->scan != AIC_STA_SCAN_RUNNING &&
        sta->scan != AIC_STA_SCAN_ABORTING) {
        ignore(sta, "late scan end", AIC_SCANU_START_CFM);
        return;
    }
    if (sta->scan == AIC_STA_SCAN_ABORTING)
        end_scan(sta, sta->scan_result);
    else if (!aic_get_scan_end(payload, length, &status) || status)
        end_scan(sta, AIC_STA_SCAN_REFUSED);
    else
        end_scan(sta, AIC_STA_SCAN_OK);
}

static void on_scan_result(aic_sta *sta, const uint8_t *payload,
                           size_t length)
{
    aic_scan_result result;

    /* 36: management header, timestamp, interval and capabilities. */
    if (sta->scan != AIC_STA_SCAN_RUNNING ||
        !aic_get_scan_result(payload, length, &result) ||
        result.frame_length < 36 ||
        (result.frame[0] != 0x80 && result.frame[0] != 0x50) ||
        !find_channel(sta, result.frequency)) {
        ignore(sta, "scan entry dropped", AIC_SCANU_RESULT_IND);
        return;
    }
    if (sta->ops->scan_entry)
        sta->ops->scan_entry(sta->owner, &result);
}

/* ---- link ---- */

/* The outcome is known, so a confirmation that is still due must not be
 * taken for the answer to the next connect request. */
static void settle_connect(aic_sta *sta)
{
    if (sta->active && sta->queue[0].id == AIC_SM_CONNECT_REQ)
        sta->queue[0].dropped = 1;
}

/*
 * The firmware has no link any more. requested: a disconnect has been sent;
 * only then do the reference drivers delete the group keys, otherwise the
 * firmware has released them already.
 */
static void link_down(aic_sta *sta, int outcome, uint16_t status,
                      uint16_t reason, int local, int requested)
{
    uint8_t i;

    drop_link_requests(sta);
    clear_link(sta);
    settle_connect(sta);
    sta->state = AIC_STA_IDLE;
    for (i = 0; i < AIC_STA_GROUP_KEYS; i++) {
        aic_sta_command *command;

        if (!sta->group_keys[i].valid)
            continue;
        sta->group_keys[i].valid = 0;
        if (!requested)
            continue;
        command = reserve(sta, AIC_MM_KEY_DEL_REQ, AIC_MM_KEY_DEL_CFM, 0);
        if (command)
            post(sta, command,
                 aic_put_key_delete(command->payload, sizeof(command->payload),
                                    sta->group_keys[i].hw_index));
    }
    if (sta->connect_owed)
        report_connect(sta, outcome, status, NULL);
    if (sta->disconnect_owed) {
        sta->disconnect_owed = 0;
        if (sta->ops->disconnected)
            sta->ops->disconnected(sta->owner, reason, local);
    }
}

static void begin_disconnect(aic_sta *sta, uint16_t reason, int outcome,
                             uint16_t status)
{
    aic_sta_command *command;

    /* A connect request that still waits for a scan never existed. */
    if (sta->state == AIC_STA_CONNECTING &&
        drop_unsent(sta, AIC_SM_CONNECT_REQ)) {
        link_down(sta, outcome, status, reason, 1, 0);
        return;
    }
    drop_link_requests(sta);
    sta->state = AIC_STA_DISCONNECTING;
    sta->auth_pending = 0;
    sta->port_open = 0;
    sta->end_outcome = outcome;
    sta->end_status = status;
    disarm(sta, DL_LINK);
    command = reserve(sta, AIC_SM_DISCONNECT_REQ, AIC_SM_DISCONNECT_CFM, 1);
    if (!command) {
        fail(sta, AIC_STA_FAIL_SEND, AIC_SM_DISCONNECT_REQ);
        return;
    }
    post(sta, command,
         aic_put_disconnect(command->payload, sizeof(command->payload),
                            sta->identity.vif, reason));
}

static void queue_port(aic_sta *sta, aic_sta_command *command, int open)
{
    command->index = open ? 1 : 0;
    if (!open)
        sta->port_open = 0;
    post(sta, command,
         aic_put_control_port(command->payload, sizeof(command->payload),
                              sta->link.station, open));
}

static void link_up(aic_sta *sta, const aic_connect_result *result)
{
    aic_sta_command *command;

    disarm(sta, DL_LINK);
    settle_connect(sta);
    sta->state = AIC_STA_LINKED;
    sta->auth_pending = 0;
    sta->late_disconnect = 0;
    memcpy(sta->link.bssid, result->bssid, AIC_ETH_ALEN);
    sta->link.station = result->station;
    sta->link.context = result->context;
    sta->link.qos = result->qos;
    sta->link.acm = result->acm;
    sta->link.association_id = result->association_id;
    memcpy(sta->link.edca, result->edca, sizeof(sta->link.edca));
    sta->disconnect_owed = 1;
    report_connect(sta, AIC_STA_CONNECTED, 0, result);
    if (sta->protected_link)
        return;
    command = reserve(sta, AIC_ME_SET_CONTROL_PORT_REQ,
                      AIC_ME_SET_CONTROL_PORT_CFM, 1);
    if (command)
        queue_port(sta, command, 1);
    else
        fail(sta, AIC_STA_FAIL_SEND, AIC_ME_SET_CONTROL_PORT_REQ);
}

static void on_connect_result(aic_sta *sta, const uint8_t *payload,
                              size_t length)
{
    aic_connect_result result;

    if (!aic_get_connect_result(payload, length, &result)) {
        /* The connect deadline deals with a connection that got lost here. */
        ignore(sta, "bad connect indication", AIC_SM_CONNECT_IND);
        return;
    }
    if (foreign(sta, result.vif))
        return;
    if (sta->state == AIC_STA_CONNECTING && sta->connect_sent) {
        if (result.status)
            link_down(sta, AIC_STA_REJECTED, result.status, REASON_LEAVING, 0,
                      0);
        else if (sta->want_bssid &&
                 memcmp(sta->bssid, result.bssid, AIC_ETH_ALEN))
            begin_disconnect(sta, REASON_LEAVING, AIC_STA_REJECTED,
                             STATUS_UNSPECIFIED);
        else
            link_up(sta, &result);
        return;
    }
    if (sta->state == AIC_STA_DISCONNECTING && sta->connect_owed) {
        if (result.status) {
            link_down(sta, sta->end_outcome, sta->end_status, REASON_LEAVING,
                      1, 0);
        } else if (!is_queued(sta, AIC_SM_DISCONNECT_REQ)) {
            /*
             * The firmware confirmed the disconnect before it associated, so
             * that request had nothing to end. When it is not confirmed yet,
             * the two messages have only crossed.
             */
            begin_disconnect(sta, REASON_LEAVING, sta->end_outcome,
                             sta->end_status);
        }
        return;
    }
    if (sta->state == AIC_STA_IDLE && !result.status) {
        note(sta, AIC_STA_LOG_WARNING, "undoing an unexpected association",
             result.station, 0);
        begin_disconnect(sta, REASON_LEAVING, AIC_STA_ABORTED, 0);
        return;
    }
    ignore(sta, "unexpected connect indication", AIC_SM_CONNECT_IND);
}

static void on_disconnect(aic_sta *sta, const uint8_t *payload, size_t length)
{
    aic_disconnect event;

    if (!aic_get_disconnect(payload, length, sta->config.abi, &event)) {
        ignore(sta, "bad disconnect indication", AIC_SM_DISCONNECT_IND);
        return;
    }
    if (foreign(sta, event.vif))
        return;
    switch (sta->state) {
    case AIC_STA_LINKED:
        /* A reassociation is reported as well: the caller never asks for one,
         * and its keys are gone either way. */
        link_down(sta, AIC_STA_LOST, event.reason, event.reason, 0, 0);
        return;
    case AIC_STA_DISCONNECTING:
        /* An unsent request means that the AP was faster. */
        link_down(sta, sta->end_outcome, sta->end_status, event.reason, 1,
                  find_unsent(sta, AIC_SM_DISCONNECT_REQ) == sta->queued);
        return;
    case AIC_STA_CONNECTING:
        if (sta->connect_sent && !sta->late_disconnect) {
            link_down(sta, AIC_STA_LOST, event.reason, event.reason, 0, 0);
            return;
        }
        break;
    default:
        break;
    }
    sta->late_disconnect = 0;
    ignore(sta, "late disconnect indication", AIC_SM_DISCONNECT_IND);
}

static void on_external_auth(aic_sta *sta, const uint8_t *payload,
                             size_t length)
{
    aic_external_auth event;
    aic_sta_command *command;
    int known = aic_get_external_auth(payload, length, &event);

    if (known && foreign(sta, event.vif))
        return;
    if (!known || sta->state != AIC_STA_CONNECTING || !sta->connect_sent ||
        (sta->auth_pending &&
         !memcmp(sta->auth_bssid, event.bssid, AIC_ETH_ALEN))) {
        ignore(sta, "unexpected authentication request",
               AIC_SM_EXTERNAL_AUTH_IND);
        return;
    }
    if (sta->auth == AIC_AUTH_SAE && sta->ops->external_auth) {
        sta->auth_pending = 1;
        memcpy(sta->auth_bssid, event.bssid, AIC_ETH_ALEN);
        arm(sta, DL_LINK, AIC_STA_AUTH_MS);
        sta->ops->external_auth(sta->owner, &event);
        return;
    }
    command = reserve(sta, AIC_SM_EXTERNAL_AUTH_RSP, 0, 0);
    if (command)
        post(sta, command,
             aic_put_external_auth(command->payload, sizeof(command->payload),
                                   sta->identity.vif, STATUS_UNSPECIFIED));
}

static int needs_link(aic_link_event_type type)
{
    return type != AIC_LINK_CHANNEL_LEAVE && type != AIC_LINK_CHANNEL_ENTER &&
           type != AIC_LINK_SURVEY;
}

static void on_link_event(aic_sta *sta, uint16_t id, const uint8_t *payload,
                          size_t length)
{
    aic_link_event event;
    uint8_t vif = sta->identity.vif, context = 0;
    int linked = sta->state == AIC_STA_LINKED;
    int ok = 0;

    memset(&event, 0, sizeof(event));
    switch (id) {
    case AIC_MM_TRAFFIC_REQ_IND:
        event.type = AIC_LINK_TRAFFIC_REQUEST;
        ok = linked &&
             aic_get_traffic_request(payload, length, &event.u.traffic) &&
             event.u.traffic.station == sta->link.station;
        break;
    case AIC_MM_PS_CHANGE_IND:
        event.type = AIC_LINK_PS_CHANGE;
        ok = linked && aic_get_ps_change(payload, length, &event.u.power) &&
             event.u.power.station == sta->link.station;
        break;
    case AIC_ME_TX_CREDITS_UPDATE_IND:
        event.type = AIC_LINK_TX_CREDITS;
        ok = linked && aic_get_tx_credits(payload, length, &event.u.credits) &&
             event.u.credits.station == sta->link.station;
        /* The firmware sends one for each link that ends. */
        if (sta->state == AIC_STA_DISCONNECTING &&
            aic_get_tx_credits(payload, length, &event.u.credits))
            return;
        break;
    case AIC_MM_CHANNEL_PRE_SWITCH_IND:
        event.type = AIC_LINK_CHANNEL_LEAVE;
        /* A visit of the Wi-Fi Direct device to a channel has a context of its
         * own, behind those of connections. */
        if (length && payload[0] >= AIC_CONTEXT_MAX)
            return;
        ok = aic_get_channel_pre_switch(payload, length, &event.u.context);
        break;
    case AIC_MM_CHANNEL_SWITCH_IND:
        event.type = AIC_LINK_CHANNEL_ENTER;
        if (length >= 4 && payload[0] >= AIC_CONTEXT_MAX && payload[1])
            return;
        ok = aic_get_channel_switch(payload, length, &event.u.channel);
        break;
    case AIC_MM_CSA_TRAFFIC_IND:
        event.type = AIC_LINK_CSA_TRAFFIC;
        ok = aic_get_csa_traffic(payload, length, &vif, &event.u.traffic_on);
        break;
    case AIC_MM_CSA_FINISH_IND:
        event.type = AIC_LINK_CSA_FINISH;
        ok = aic_get_csa_finish(payload, length, &vif, &event.u.csa_status,
                                &context);
        if (ok && linked && !foreign(sta, vif) && !event.u.csa_status)
            sta->link.context = context;
        break;
    case AIC_MM_CHANNEL_SURVEY_IND:
        event.type = AIC_LINK_SURVEY;
        ok = aic_get_channel_survey(payload, length, &event.u.survey);
        break;
    case AIC_MM_PKTLOSS_IND:
        event.type = AIC_LINK_PACKET_LOSS;
        ok = aic_get_packet_loss(payload, length, &event.u.loss);
        if (ok)
            vif = event.u.loss.vif;
        break;
    case AIC_MM_RSSI_STATUS_IND:
        event.type = AIC_LINK_RSSI;
        ok = aic_get_rssi_event(payload, length, &event.u.rssi);
        if (ok)
            vif = event.u.rssi.vif;
        break;
    case AIC_ME_TKIP_MIC_FAILURE_IND:
        event.type = AIC_LINK_MIC_FAILURE;
        ok = aic_get_mic_failure(payload, length, &event.u.mic);
        if (ok)
            vif = event.u.mic.vif;
        break;
    default:
        break;
    }
    if (ok && foreign(sta, vif))
        return;
    if (!ok || (!linked && needs_link(event.type))) {
        ignore(sta, "message dropped", id);
        return;
    }
    if (sta->ops->link_event)
        sta->ops->link_event(sta->owner, &event);
}

/* ---- start and stop ---- */

static size_t put_usable_channels(const aic_sta *sta, uint8_t *out,
                                  size_t capacity)
{
    aic_channel list[AIC_SCAN_CHANNEL_MAX];
    size_t count = 0, i;

    for (i = 0; i < sta->channel_count; i++)
        if (sta->channels[i].band == AIC_BAND_2G4 || sta->identity.has_5g)
            list[count++] = sta->channels[i];
    return aic_put_channels(out, capacity, list, count);
}

static int needs_mac(const aic_sta *sta)
{
    return !memcmp(sta->identity.mac, no_mac, AIC_ETH_ALEN);
}

static void start_step(aic_sta *sta)
{
    const aic_sta_config *config = &sta->config;
    aic_sta_command *command = reserve(sta, 0, 0, 1);
    uint8_t *out;
    size_t capacity, length = 0;
    uint16_t id = 0, confirm = 0;
    int empty = 0, more;
    aic_start_message message = {0, 0, 0};

    if (!command)
        return;
    out = command->payload;
    capacity = sizeof(command->payload);
    /* Find the next step that applies. */
    while (sta->step < START_DONE) {
        switch (sta->step) {
        case START_STACK:
            if (sta->loaded || config->has_identity)
                break;
            id = AIC_MM_SET_STACK_START_REQ;
            confirm = AIC_MM_SET_STACK_START_CFM;
            length = aic_put_stack_start(out, capacity, 1,
                                         config->vendor_info);
            break;
        case START_FW_VERSION:
            if (sta->loaded || config->has_identity)
                break;
            id = AIC_MM_GET_FW_VERSION_REQ;
            confirm = AIC_MM_GET_FW_VERSION_CFM;
            empty = 1;
            break;
        case START_POWER_LEVELS:
            if (sta->loaded || !config->has_power_levels)
                break;
            id = AIC_MM_SET_TXPWR_LVL_REQ;
            confirm = AIC_MM_SET_TXPWR_LVL_CFM;
            length = aic_put_power_levels(out, capacity, config->abi,
                                          &config->power_levels);
            break;
        case START_POWER_ADJUST:
            if (sta->loaded || !config->has_power_adjust)
                break;
            id = AIC_MM_SET_TXPWR_LVL_ADJ_REQ;
            confirm = AIC_MM_SET_TXPWR_LVL_ADJ_CFM;
            length = aic_put_power_adjust(out, capacity, config->abi,
                                          &config->power_adjust);
            break;
        case START_POWER_OFFSET:
            if (sta->loaded || !config->has_power_offset)
                break;
            id = AIC_MM_SET_TXPWR_OFST_REQ;
            confirm = AIC_MM_SET_TXPWR_OFST_CFM;
            length = aic_put_power_offset(out, capacity, config->abi,
                                          &config->power_offset);
            break;
        case START_RF_CALIBRATION:
            if (sta->loaded || !config->has_rf_calibration)
                break;
            id = AIC_MM_SET_RF_CALIB_REQ;
            confirm = AIC_MM_SET_RF_CALIB_CFM;
            length = aic_put_rf_calibration(out, capacity, config->abi,
                                            &config->rf_calibration);
            break;
        case START_RADIO:
        case START_RUNNING:
            if (!config->has_chip || (sta->step == START_RADIO && sta->loaded))
                break;
            more = sta->step == START_RADIO
                       ? aic_start_radio(config->chip, config->h_variant,
                                         sta->part, &message, out, capacity)
                       : aic_start_running(config->chip, sta->part, &message,
                                           out, capacity);
            if (more < 0) {
                fail(sta, AIC_STA_FAIL_START, sta->step);
                return;
            }
            if (!more)
                break;
            id = message.id;
            confirm = message.confirm;
            length = message.length;
            break;
        case START_MAC:
            if (!needs_mac(sta))
                break;
            id = AIC_MM_GET_MAC_ADDR_REQ;
            confirm = AIC_MM_GET_MAC_ADDR_CFM;
            length = aic_put_get_mac(out, capacity);
            break;
        case START_RESET:
            sta->loaded = 1;
            id = AIC_MM_RESET_REQ;
            confirm = AIC_MM_RESET_CFM;
            empty = 1;
            break;
        case START_VERSION:
            id = AIC_MM_VERSION_REQ;
            confirm = AIC_MM_VERSION_CFM;
            empty = 1;
            break;
        case START_CONFIG:
            id = AIC_ME_CONFIG_REQ;
            confirm = AIC_ME_CONFIG_CFM;
            length = aic_put_config(out, capacity, &config->capabilities);
            break;
        case START_CHANNELS:
            id = AIC_ME_CHAN_CONFIG_REQ;
            confirm = AIC_ME_CHAN_CONFIG_CFM;
            length = put_usable_channels(sta, out, capacity);
            break;
        case START_MM:
            id = AIC_MM_START_REQ;
            confirm = AIC_MM_START_CFM;
            length = aic_put_start(out, capacity, 300, 20);
            break;
        case START_COEX:
            if (!config->coexistence)
                break;
            id = AIC_MM_SET_COEX_REQ;
            confirm = AIC_MM_SET_COEX_CFM;
            length = aic_put_coex(out, capacity, 1);
            break;
        default: /* START_ADD_IF */
            id = AIC_MM_ADD_IF_REQ;
            confirm = AIC_MM_ADD_IF_CFM;
            length = config->p2p_client
                         ? aic_put_add_p2p_client(out, capacity,
                                                  sta->identity.mac)
                         : aic_put_add_station(out, capacity,
                                               sta->identity.mac);
            break;
        }
        /* RESET is message 0, so confirm tells whether a step was found. */
        if (confirm)
            break;
        sta->step++;
        sta->part = 0;
    }
    if (!confirm) {
        sta->state = AIC_STA_IDLE;
        if (sta->ops->started)
            sta->ops->started(sta->owner, &sta->identity);
        return;
    }
    if (!length && !empty) {
        fail(sta, AIC_STA_FAIL_START, id);
        return;
    }
    command->id = id;
    command->confirm = confirm;
    post(sta, command, length);
}

static void on_start_confirm(aic_sta *sta, uint16_t id, const uint8_t *payload,
                             size_t length)
{
    int ok = 1;

    switch (id) {
    case AIC_MM_SET_STACK_START_REQ:
        ok = aic_get_stack_start(payload, length, &sta->identity.has_5g);
        break;
    case AIC_MM_GET_FW_VERSION_REQ:
        /* Only informative. */
        if (!aic_get_fw_version(payload, length, sta->identity.firmware,
                                sizeof(sta->identity.firmware)))
            sta->identity.firmware[0] = 0;
        break;
    case AIC_MM_GET_MAC_ADDR_REQ:
        ok = aic_get_mac_address(payload, length, sta->identity.mac);
        break;
    case AIC_MM_VERSION_REQ:
        ok = aic_get_version(payload, length, &sta->identity.version);
        break;
    case AIC_MM_ADD_IF_REQ:
        ok = aic_get_add_if(payload, length, &sta->identity.vif) &&
             sta->identity.vif < AIC_VIF_COUNT;
        sta->vif_added = ok ? 1 : 0;
        break;
    default:
        break;
    }
    if (ok && sta->config.has_chip &&
        (sta->step == START_RADIO || sta->step == START_RUNNING))
        sta->part++;
    else if (ok)
        sta->step++;
    else
        fail(sta, AIC_STA_FAIL_START, id);
}

static void stop_step(aic_sta *sta)
{
    aic_sta_command *command;

    if (sta->step == STOP_REMOVE_IF && !sta->vif_added)
        sta->step = STOP_RESET;
    if (sta->step == STOP_RESET && sta->config.secondary)
        sta->step = STOP_DONE;
    if (sta->step == STOP_DONE) {
        sta->state = AIC_STA_STOPPED;
        sta->stop_requested = 0;
        if (sta->ops->stopped)
            sta->ops->stopped(sta->owner);
        return;
    }
    if (sta->step == STOP_REMOVE_IF) {
        command = reserve(sta, AIC_MM_REMOVE_IF_REQ, AIC_MM_REMOVE_IF_CFM, 1);
        if (command)
            post(sta, command,
                 aic_put_remove_if(command->payload, sizeof(command->payload),
                                   sta->identity.vif));
    } else {
        command = reserve(sta, AIC_MM_RESET_REQ, AIC_MM_RESET_CFM, 1);
        if (command)
            post(sta, command, 0);
    }
}

/* ---- engine ---- */

static void on_confirm(aic_sta *sta, const uint8_t *payload, size_t length)
{
    uint16_t id = sta->queue[0].id;
    uint8_t index = sta->queue[0].index, pairwise = sta->queue[0].pairwise;
    uint8_t dropped = sta->queue[0].dropped, status = 1, hw_index = 0;
    aic_station_info info;

    disarm(sta, DL_COMMAND);
    remove_command(sta, 0);
    sta->active = 0;
    if (sta->state == AIC_STA_STARTING) {
        on_start_confirm(sta, id, payload, length);
        return;
    }
    if (sta->state == AIC_STA_STOPPING) {
        if (id == AIC_MM_REMOVE_IF_REQ)
            sta->vif_added = 0;
        sta->step++;
        return;
    }
    if (dropped)
        return;
    switch (id) {
    case AIC_SCANU_START_REQ:
        if (sta->scan == AIC_STA_SCAN_STARTING) {
            sta->scan = AIC_STA_SCAN_RUNNING;
            arm(sta, DL_SCAN, sta->scan_ms);
        }
        break;
    case AIC_SCANU_CANCEL_REQ:
        if (sta->scan == AIC_STA_SCAN_ABORTING)
            arm(sta, DL_SCAN, AIC_STA_SCAN_ABORT_MS);
        break;
    case AIC_SM_CONNECT_REQ:
        /* The indication may already have settled the matter. */
        if (!sta->connect_owed ||
            !aic_get_connect_confirm(payload, length, &status) ||
            status == AIC_CO_OK)
            break;
        if (sta->state == AIC_STA_CONNECTING)
            link_down(sta, AIC_STA_REFUSED, status, REASON_LEAVING, 1, 0);
        else if (sta->state == AIC_STA_DISCONNECTING)
            link_down(sta, sta->end_outcome, sta->end_status, REASON_LEAVING,
                      1, 0);
        break;
    case AIC_MM_KEY_ADD_REQ:
        if (!aic_get_key_confirm(payload, length, &status, &hw_index))
            status = 1;
        if (!status && pairwise) {
            sta->pairwise_ready = 1;
            sta->message4_sent = 0;
        } else if (!status) {
            sta->group_keys[index].valid = 1;
            sta->group_keys[index].hw_index = hw_index;
        }
        report_key(sta, index, pairwise, !status);
        break;
    case AIC_ME_SET_CONTROL_PORT_REQ:
        sta->port_open = index;
        report_port(sta, index, 1);
        break;
    case AIC_MM_GET_STA_INFO_REQ:
        report_station(sta, aic_get_station_info(payload, length,
                                                 sta->config.abi, &info)
                                ? &info
                                : NULL);
        break;
    default:
        break;
    }
}

/* Send requests until one has to wait. */
static void pump(aic_sta *sta)
{
    while (sta->queued && !sta->active) {
        aic_sta_command *command = &sta->queue[0];
        uint16_t id = command->id;

        /* The firmware ends the scan first. */
        if (id == AIC_SM_CONNECT_REQ && sta->scan != AIC_STA_SCAN_NONE)
            return;
        if (id == AIC_MM_KEY_ADD_REQ && command->pairwise &&
            sta->deadlines[DL_MESSAGE4].armed)
            return;
        if (id == AIC_ME_SET_CONTROL_PORT_REQ && command->index &&
            sta->protected_link && !sta->pairwise_ready) {
            remove_command(sta, 0);
            report_port(sta, 1, 0);
            continue;
        }
        if (!sta->ops->send(sta->owner, id, command->confirm, command->payload,
                            command->length)) {
            fail(sta, AIC_STA_FAIL_SEND, id);
            return;
        }
        if (id == AIC_SM_CONNECT_REQ) {
            sta->connect_sent = 1;
            arm(sta, DL_LINK, AIC_STA_CONNECT_MS);
        } else if (id == AIC_SM_DISCONNECT_REQ) {
            arm(sta, DL_LINK, AIC_STA_DISCONNECT_MS);
        }
        if (command->confirm) {
            sta->active = 1;
            arm(sta, DL_COMMAND, AIC_STA_COMMAND_MS);
        } else {
            remove_command(sta, 0);
        }
    }
}

/* Every entry point ends here. */
static void run(aic_sta *sta)
{
    uint32_t now, next = 0;
    int i;

    do {
        if (!sta->queued && sta->stop_requested &&
            sta->scan == AIC_STA_SCAN_NONE &&
            (sta->state == AIC_STA_IDLE || sta->state == AIC_STA_STARTING)) {
            sta->state = AIC_STA_STOPPING;
            sta->step = STOP_REMOVE_IF;
        }
        if (!sta->queued && sta->state == AIC_STA_STARTING)
            start_step(sta);
        else if (!sta->queued && sta->state == AIC_STA_STOPPING)
            stop_step(sta);
        pump(sta);
        /* Requests without a confirmation may have emptied the queue. */
    } while (!sta->queued && sta->stop_requested &&
             sta->state == AIC_STA_IDLE && sta->scan == AIC_STA_SCAN_NONE);

    now = sta->ops->now(sta->owner);
    for (i = 0; i < DL_COUNT; i++) {
        uint32_t left;

        if (!sta->deadlines[i].armed)
            continue;
        left = sta->deadlines[i].at - now;
        if (!left || left > 0x7fffffffu)
            left = 1; /* overdue */
        if (!next || left < next)
            next = left;
    }
    sta->ops->set_timer(sta->owner, next);
}

/* ---- operations ---- */

static int channels_valid(const aic_channel *channels, size_t count)
{
    size_t low = 0, high = 0, i;

    if (!channels || !count || count > AIC_SCAN_CHANNEL_MAX)
        return 0;
    for (i = 0; i < count; i++) {
        if (!aic_channel_number(channels[i].frequency) ||
            channels[i].band !=
                (channels[i].frequency < 5000 ? AIC_BAND_2G4 : AIC_BAND_5G))
            return 0;
        if (channels[i].band == AIC_BAND_2G4)
            low++;
        else
            high++;
    }
    return low && low <= AIC_MAX_CHANNELS_2G4 && high <= AIC_MAX_CHANNELS_5G;
}

int aic_sta_init(aic_sta *sta, const aic_sta_ops *ops, void *owner,
                 const aic_sta_config *config, const aic_channel *channels,
                 size_t channel_count)
{
    if (!sta || !ops || !ops->send || !ops->now || !ops->set_timer ||
        !config || (unsigned)config->abi >= AIC_ABI_COUNT ||
        config->capabilities.max_width > AIC_WIDTH_80 ||
        (config->mac[0] & 1) || !channels_valid(channels, channel_count))
        return AIC_STA_E_PARAMETER;
    if (config->secondary &&
        (!config->has_identity ||
         !memcmp(config->mac, no_mac, AIC_ETH_ALEN)))
        return AIC_STA_E_PARAMETER;
    memset(sta, 0, sizeof(*sta));
    sta->ops = ops;
    sta->owner = owner;
    sta->config = *config;
    memcpy(sta->channels, channels, channel_count * sizeof(channels[0]));
    sta->channel_count = channel_count;
    memcpy(sta->identity.mac, config->mac, AIC_ETH_ALEN);
    if (config->has_identity)
        sta->identity.has_5g = config->has_5g ? 1 : 0;
    return AIC_STA_OK;
}

/* Whether a started machine may take a new operation. */
static int check(const aic_sta *sta)
{
    if (!sta || !sta->ops)
        return AIC_STA_E_PARAMETER;
    if (sta->state == AIC_STA_FAILED)
        return AIC_STA_E_DEAD;
    if (sta->state == AIC_STA_STOPPED || sta->state == AIC_STA_STARTING ||
        sta->state == AIC_STA_STOPPING || sta->stop_requested)
        return AIC_STA_E_STATE;
    return AIC_STA_OK;
}

int aic_sta_start(aic_sta *sta)
{
    if (!sta || !sta->ops)
        return AIC_STA_E_PARAMETER;
    if (sta->state == AIC_STA_FAILED)
        return AIC_STA_E_DEAD;
    if (sta->state != AIC_STA_STOPPED)
        return AIC_STA_E_STATE;
    sta->state = AIC_STA_STARTING;
    sta->step = sta->config.secondary ? START_ADD_IF : START_STACK;
    sta->part = 0;
    run(sta);
    return AIC_STA_OK;
}

int aic_sta_stop(aic_sta *sta)
{
    if (!sta || !sta->ops)
        return AIC_STA_E_PARAMETER;
    if (sta->state == AIC_STA_FAILED)
        return AIC_STA_E_DEAD;
    if (sta->state == AIC_STA_STOPPED || sta->stop_requested)
        return AIC_STA_E_STATE;
    sta->stop_requested = 1;
    abort_scan(sta, AIC_STA_SCAN_ABORTED);
    if (sta->state == AIC_STA_CONNECTING || sta->state == AIC_STA_LINKED)
        begin_disconnect(sta, REASON_LEAVING, AIC_STA_ABORTED, 0);
    run(sta);
    return AIC_STA_OK;
}

int aic_sta_set_channels(aic_sta *sta, const aic_channel *channels,
                         size_t count)
{
    aic_sta_command *command = NULL;

    if (!sta || !sta->ops || !channels_valid(channels, count))
        return AIC_STA_E_PARAMETER;
    /* The firmware has them from the first machine. */
    if (sta->state != AIC_STA_STOPPED && !sta->config.secondary) {
        int result = check(sta);

        if (result != AIC_STA_OK)
            return result;
        if (sta->state != AIC_STA_IDLE || sta->scan != AIC_STA_SCAN_NONE)
            return AIC_STA_E_BUSY;
        command = reserve(sta, AIC_ME_CHAN_CONFIG_REQ, AIC_ME_CHAN_CONFIG_CFM,
                          0);
        if (!command)
            return AIC_STA_E_BUSY;
    }
    memcpy(sta->channels, channels, count * sizeof(channels[0]));
    sta->channel_count = count;
    if (command) {
        post(sta, command,
             put_usable_channels(sta, command->payload,
                                 sizeof(command->payload)));
        run(sta);
    }
    return AIC_STA_OK;
}

int aic_sta_scan(aic_sta *sta, const aic_sta_scan_request *request)
{
    aic_channel channels[AIC_SCAN_CHANNEL_MAX];
    aic_scan scan;
    aic_sta_command *command;
    size_t count = 0, length, i, j;
    uint32_t per_channel;
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    if (!request || (request->frequency_count && !request->frequencies) ||
        request->ssid_count > AIC_SCAN_SSID_MAX ||
        (request->ssid_count && !request->ssids) ||
        request->ies_length > AIC_IE_MAX ||
        (request->ies_length && !request->ies) ||
        (request->other_vif && request->vif >= AIC_VIF_COUNT) ||
        request->dwell_us > 1000000)
        return AIC_STA_E_PARAMETER;
    if (sta->scan != AIC_STA_SCAN_NONE ||
        !(sta->state == AIC_STA_IDLE ||
          (sta->state == AIC_STA_LINKED && sta->port_open)) ||
        sta->queued + 2 > AIC_STA_QUEUE - AIC_STA_QUEUE_RESERVE)
        return AIC_STA_E_BUSY;

    for (i = 0; i < sta->channel_count; i++) {
        if (!usable(sta, &sta->channels[i]))
            continue;
        if (request->frequencies) {
            for (j = 0; j < request->frequency_count; j++)
                if (request->frequencies[j] == sta->channels[i].frequency)
                    break;
            if (j == request->frequency_count)
                continue;
        }
        channels[count] = sta->channels[i];
        /* Nothing to ask for: listen only, as the reference drivers do. */
        if (!request->ssid_count)
            channels[count].flags |= AIC_CHANNEL_PASSIVE;
        count++;
    }
    memset(&scan, 0, sizeof(scan));
    scan.channels = channels;
    scan.channel_count = count;
    scan.ssids = request->ssids;
    scan.ssid_count = request->ssid_count;
    scan.bssid = request->bssid;
    scan.vif = request->other_vif ? request->vif : sta->identity.vif;
    scan.no_cck = request->no_cck;
    scan.dwell_us = request->dwell_us;

    /* The elements stay in the firmware, so an empty set is sent as well. */
    command = &sta->queue[sta->queued + 1];
    length = aic_put_scan(command->payload, sizeof(command->payload), &scan);
    if (!length)
        return AIC_STA_E_PARAMETER;
    command = reserve(sta, AIC_SCANU_VENDOR_IE_REQ, AIC_SCANU_VENDOR_IE_CFM, 0);
    post(sta, command,
         aic_put_scan_ies(command->payload, sizeof(command->payload),
                          scan.vif, request->ies, request->ies_length));
    command = reserve(sta, AIC_SCANU_START_REQ, AIC_SCANU_START_ACCEPTED, 0);
    post(sta, command, length);

    per_channel = AIC_STA_SCAN_CHANNEL_MS;
    per_channel += request->dwell_us / 1000 * (uint32_t)(scan.ssid_count + 1);
    sta->scan_ms = AIC_STA_SCAN_BASE_MS + (uint32_t)count * per_channel;
    sta->scan = AIC_STA_SCAN_STARTING;
    run(sta);
    return AIC_STA_OK;
}

int aic_sta_abort_scan(aic_sta *sta)
{
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    if (sta->scan == AIC_STA_SCAN_NONE)
        return AIC_STA_E_STATE;
    abort_scan(sta, AIC_STA_SCAN_ABORTED);
    run(sta);
    return AIC_STA_OK;
}

int aic_sta_connect(aic_sta *sta, const aic_sta_connect_request *request)
{
    aic_sta_command *command;
    aic_connect connect;
    uint8_t cipher;
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    if (!request)
        return AIC_STA_E_PARAMETER;
    cipher = request->pairwise_cipher;
    /* WEP needs its keys before the association; it is not supported. */
    if (!request->ssid.length || request->ssid.length > AIC_SSID_MAX ||
        request->ies_length > AIC_IE_MAX ||
        (request->ies_length && !request->ies) ||
        (request->auth != AIC_AUTH_OPEN && request->auth != AIC_AUTH_FT &&
         request->auth != AIC_AUTH_SAE) ||
        (cipher != AIC_SUITE_NONE && cipher != AIC_SUITE_TKIP &&
         cipher != AIC_SUITE_CCMP && cipher != AIC_SUITE_GCMP &&
         cipher != AIC_SUITE_GCMP_256 && cipher != AIC_SUITE_CCMP_256) ||
        (cipher == AIC_SUITE_NONE && request->auth != AIC_AUTH_OPEN) ||
        (request->bssid && (request->bssid[0] & 1)))
        return AIC_STA_E_PARAMETER;
    if (sta->state == AIC_STA_LINKED)
        return AIC_STA_E_STATE;
    if (sta->state != AIC_STA_IDLE)
        return AIC_STA_E_BUSY;

    memset(&connect, 0, sizeof(connect));
    connect.ssid = request->ssid;
    connect.bssid = request->bssid;
    if (request->frequency) {
        connect.channel = find_channel(sta, request->frequency);
        if (!connect.channel)
            return AIC_STA_E_PARAMETER;
    }
    /* The reference drivers set the WPA flag for open networks as well. */
    connect.flags = AIC_CONNECT_PORT_HOST | AIC_CONNECT_WPA;
    if (cipher == AIC_SUITE_TKIP)
        connect.flags |= AIC_CONNECT_NO_HT;
    if (request->mfp)
        connect.flags |= AIC_CONNECT_MFP;
    connect.auth = request->auth;
    connect.vif = sta->identity.vif;
    connect.uapsd_queues = sta->config.uapsd_queues;
    connect.skip_group_traffic = sta->config.skip_group_traffic;
    connect.listen_interval = sta->config.listen_interval;
    connect.ies = request->ies;
    connect.ies_length = request->ies_length;

    /* Room for the cancellation of a scan, which has to go out first. */
    if (sta->queued + 2 > AIC_STA_QUEUE - AIC_STA_QUEUE_RESERVE)
        return AIC_STA_E_BUSY;
    abort_scan(sta, AIC_STA_SCAN_ABORTED);
    command = reserve(sta, AIC_SM_CONNECT_REQ, AIC_SM_CONNECT_CFM, 0);
    if (!command)
        return AIC_STA_E_BUSY;
    post(sta, command,
         aic_put_connect(command->payload, sizeof(command->payload),
                         &connect));
    clear_link(sta);
    sta->state = AIC_STA_CONNECTING;
    sta->connect_owed = 1;
    sta->protected_link = cipher != AIC_SUITE_NONE ? 1 : 0;
    sta->auth = request->auth;
    sta->want_bssid = request->bssid ? 1 : 0;
    if (request->bssid)
        memcpy(sta->bssid, request->bssid, AIC_ETH_ALEN);
    run(sta);
    return AIC_STA_OK;
}

int aic_sta_disconnect(aic_sta *sta, uint16_t reason)
{
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    if (sta->state == AIC_STA_DISCONNECTING)
        return AIC_STA_E_BUSY;
    if (sta->state != AIC_STA_CONNECTING && sta->state != AIC_STA_LINKED)
        return AIC_STA_E_STATE;
    begin_disconnect(sta, reason, AIC_STA_ABORTED, 0);
    run(sta);
    return AIC_STA_OK;
}

int aic_sta_external_auth_done(aic_sta *sta, uint16_t status)
{
    aic_sta_command *command;
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    if (sta->state != AIC_STA_CONNECTING || !sta->auth_pending)
        return AIC_STA_E_STATE;
    /* The firmware also sends a confirmation; the reference drivers do not
     * wait for it. */
    command = reserve(sta, AIC_SM_EXTERNAL_AUTH_RSP, 0, 0);
    if (!command)
        return AIC_STA_E_BUSY;
    post(sta, command,
         aic_put_external_auth(command->payload, sizeof(command->payload),
                               sta->identity.vif, status));
    sta->auth_pending = 0;
    arm(sta, DL_LINK, AIC_STA_CONNECT_MS);
    run(sta);
    return AIC_STA_OK;
}

int aic_sta_add_key(aic_sta *sta, uint8_t index, int pairwise, uint8_t cipher,
                    const uint8_t *key, size_t length)
{
    aic_sta_command *command;
    aic_key request;
    size_t size;
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    if (index >= AIC_STA_GROUP_KEYS || cipher == AIC_SUITE_WEP40 ||
        cipher == AIC_SUITE_WEP104 || cipher == AIC_SUITE_SMS4)
        return AIC_STA_E_PARAMETER;
    if (sta->state != AIC_STA_LINKED || !sta->protected_link)
        return AIC_STA_E_STATE;
    command = reserve(sta, AIC_MM_KEY_ADD_REQ, AIC_MM_KEY_ADD_CFM, 0);
    if (!command)
        return AIC_STA_E_BUSY;
    request.vif = sta->identity.vif;
    request.station = pairwise ? sta->link.station : AIC_STATION_GROUP;
    request.index = index;
    request.pairwise = pairwise ? 1 : 0;
    request.cipher = cipher;
    request.key = key;
    request.key_length = length;
    size = aic_put_key(command->payload, sizeof(command->payload), &request);
    if (!size)
        return AIC_STA_E_PARAMETER;
    command->index = index;
    command->pairwise = request.pairwise;
    post(sta, command, size);
    if (pairwise && !sta->message4_sent)
        arm(sta, DL_MESSAGE4, AIC_STA_MESSAGE4_MS);
    run(sta);
    return AIC_STA_OK;
}

int aic_sta_delete_key(aic_sta *sta, uint8_t index, int pairwise)
{
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    if (index >= AIC_STA_GROUP_KEYS)
        return AIC_STA_E_PARAMETER;
    /*
     * The reference drivers ignore this while connected (key_flag). The entry
     * stays, so that a group key is still removed after a disconnect.
     */
    note(sta, AIC_STA_LOG_INFO, "key stays until the link ends", index,
         pairwise ? 1 : 0);
    return AIC_STA_OK;
}

int aic_sta_open_port(aic_sta *sta, int open)
{
    aic_sta_command *command;
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    if (sta->state != AIC_STA_LINKED)
        return AIC_STA_E_STATE;
    command = reserve(sta, AIC_ME_SET_CONTROL_PORT_REQ,
                      AIC_ME_SET_CONTROL_PORT_CFM, 0);
    if (!command)
        return AIC_STA_E_BUSY;
    queue_port(sta, command, open);
    run(sta);
    return AIC_STA_OK;
}

void aic_sta_eapol_sent(aic_sta *sta, const uint8_t *eapol, size_t length)
{
    int message;

    if (check(sta) != AIC_STA_OK || sta->state != AIC_STA_LINKED)
        return;
    message = aic_eapol_message(eapol, length);
    if (message == 2) {
        sta->message4_sent = 0; /* a new handshake */
    } else if (message == 4) {
        sta->message4_sent = 1;
        disarm(sta, DL_MESSAGE4);
        run(sta);
    }
}

int aic_sta_set_power_save(aic_sta *sta, uint8_t mode)
{
    aic_sta_command *command;
    size_t length;
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    command = reserve(sta, AIC_ME_SET_PS_MODE_REQ, AIC_ME_SET_PS_MODE_CFM, 0);
    if (!command)
        return AIC_STA_E_BUSY;
    length = aic_put_power_save(command->payload, sizeof(command->payload),
                                mode);
    if (!length)
        return AIC_STA_E_PARAMETER;
    post(sta, command, length);
    run(sta);
    return AIC_STA_OK;
}

int aic_sta_set_rssi_threshold(aic_sta *sta, int8_t threshold,
                               uint8_t hysteresis)
{
    aic_sta_command *command;
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    command = reserve(sta, AIC_MM_CFG_RSSI_REQ, AIC_MM_CFG_RSSI_CFM, 0);
    if (!command)
        return AIC_STA_E_BUSY;
    post(sta, command,
         aic_put_rssi_threshold(command->payload, sizeof(command->payload),
                                sta->identity.vif, threshold, hysteresis));
    run(sta);
    return AIC_STA_OK;
}

int aic_sta_query_station(aic_sta *sta)
{
    aic_sta_command *command;
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    if (sta->state != AIC_STA_LINKED)
        return AIC_STA_E_STATE;
    command = reserve(sta, AIC_MM_GET_STA_INFO_REQ, AIC_MM_GET_STA_INFO_CFM,
                      0);
    if (!command)
        return AIC_STA_E_BUSY;
    post(sta, command,
         aic_put_station_info(command->payload, sizeof(command->payload),
                              sta->config.station_marker, sta->link.station));
    run(sta);
    return AIC_STA_OK;
}

int aic_sta_report_traffic(aic_sta *sta, int available, int uapsd)
{
    aic_sta_command *command;
    int result = check(sta);

    if (result != AIC_STA_OK)
        return result;
    if (sta->state != AIC_STA_LINKED)
        return AIC_STA_E_STATE;
    /* Not waited for: the data path calls this and must not hold up a key. */
    command = reserve(sta, AIC_ME_TRAFFIC_IND_REQ, 0, 0);
    if (!command)
        return AIC_STA_E_BUSY;
    post(sta, command,
         aic_put_traffic(command->payload, sizeof(command->payload),
                         sta->link.station, available, uapsd));
    run(sta);
    return AIC_STA_OK;
}

/* ---- events ---- */

void aic_sta_on_event(aic_sta *sta, uint16_t id, const uint8_t *payload,
                      size_t length)
{
    char text[128];

    if (!sta || !sta->ops)
        return;
    if (sta->state == AIC_STA_STOPPED || sta->state == AIC_STA_FAILED) {
        ignore(sta, "message while stopped", id);
        return;
    }
    if (!payload) {
        payload = no_payload;
        length = 0;
    }
    if (sta->active && sta->queue[0].confirm == id) {
        on_confirm(sta, payload, length);
        run(sta);
        return;
    }
    switch (id) {
    case AIC_SCANU_RESULT_IND:
        on_scan_result(sta, payload, length);
        break;
    case AIC_SCANU_START_CFM:
        on_scan_end(sta, payload, length);
        break;
    case AIC_SM_CONNECT_IND:
        on_connect_result(sta, payload, length);
        break;
    case AIC_SM_DISCONNECT_IND:
        on_disconnect(sta, payload, length);
        break;
    case AIC_SM_EXTERNAL_AUTH_IND:
        on_external_auth(sta, payload, length);
        break;
    case AIC_ME_TRAFFIC_IND_CFM:
    case AIC_SM_EXTERNAL_AUTH_CFM:
        break; /* nobody waits for these */
    case AIC_MM_FW_PANIC_IND:
    case AIC_MM_FW_ASSERT_IND:
        if (sta->config.abi == AIC_ABI_PCIE) {
            ignore(sta, "unknown message", id);
            break;
        }
        if (aic_get_fw_text(payload, length, text, sizeof(text)))
            note(sta, AIC_STA_LOG_ERROR, text, id, 0);
        fail(sta, AIC_STA_FAIL_FIRMWARE, id);
        break;
    default:
        on_link_event(sta, id, payload, length);
        break;
    }
    run(sta);
}

void aic_sta_on_command_result(aic_sta *sta, uint16_t id, int result,
                               const uint8_t *confirm, size_t length)
{
    if (!sta || !sta->ops)
        return;
    if (!sta->active || sta->queue[0].id != id) {
        ignore(sta, "late request result", id);
        return;
    }
    if (result == AIC_STA_COMMAND_OK) {
        if (!confirm)
            return; /* only the transfer is complete */
        on_confirm(sta, confirm, length);
    } else {
        fail(sta,
             result == AIC_STA_COMMAND_NOT_SENT ? AIC_STA_FAIL_SEND
                                                : AIC_STA_FAIL_TIMEOUT,
             id);
    }
    run(sta);
}

void aic_sta_on_timeout(aic_sta *sta)
{
    uint32_t now;
    int i;

    if (!sta || !sta->ops)
        return;
    now = sta->ops->now(sta->owner);
    for (i = 0; i < DL_COUNT; i++) {
        if (!sta->deadlines[i].armed ||
            sta->deadlines[i].at - now - 1 < 0x7fffffffu)
            continue;
        disarm(sta, i);
        if (i == DL_COMMAND) {
            fail(sta, AIC_STA_FAIL_TIMEOUT, sta->queue[0].id);
        } else if (i == DL_SCAN) {
            if (sta->scan == AIC_STA_SCAN_RUNNING)
                abort_scan(sta, AIC_STA_SCAN_TIMEOUT);
            else if (sta->scan == AIC_STA_SCAN_ABORTING)
                end_scan(sta, sta->scan_result);
        } else if (i == DL_LINK) {
            if (sta->state == AIC_STA_CONNECTING) {
                begin_disconnect(sta, REASON_LEAVING, AIC_STA_TIMEOUT, 0);
            } else if (sta->state == AIC_STA_DISCONNECTING) {
                /* Carry on; the indication may still come. */
                sta->late_disconnect = 1;
                link_down(sta, sta->end_outcome, sta->end_status,
                          REASON_LEAVING, 1, 1);
            }
        } else {
            note(sta, AIC_STA_LOG_WARNING, "message 4 not seen, key goes out",
                 0, 0);
        }
    }
    run(sta);
}

void aic_sta_on_bus_error(aic_sta *sta)
{
    if (!sta || !sta->ops)
        return;
    fail(sta, AIC_STA_FAIL_BUS, 0);
    run(sta);
}
