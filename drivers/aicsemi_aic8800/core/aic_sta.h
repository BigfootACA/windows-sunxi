/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AIC8800 station: the control plane of one infrastructure connection.
 *
 * An event-driven state machine without locks, allocation or OS calls. The
 * caller serialises all calls for one aic_sta and does not call back into it
 * from a callback; callbacks may run before the function that causes them
 * returns.
 *
 * What the caller can rely on:
 *  - An operation that returns AIC_STA_OK gets exactly one completion:
 *      start -> started or failed          stop -> stopped or failed
 *      scan -> scan_done                   connect -> connect_done
 *      add_key -> key_done                 open_port -> port_done
 *      query_station -> station_info
 *    An error return gets none. A stop during the start leaves out started;
 *    the port of an open network causes a port_done of its own.
 *  - A connect_done with AIC_STA_CONNECTED is followed by exactly one
 *    disconnected callback, whoever ends the connection.
 *  - Only one request is outstanding in the firmware at a time.
 *  - After failed() the firmware has to be loaded again: call aic_sta_init
 *    and aic_sta_start once that is done. All operations fail until then.
 *
 * Races, and what happens:
 *  - connect during a scan: the scan is aborted, the connect request waits
 *    until the firmware has ended it.
 *  - scan while connecting, or before the port is open: AIC_STA_E_BUSY.
 *  - disconnect while connecting: connect_done reports AIC_STA_ABORTED. If
 *    the association succeeds at the same moment, it is not reported and the
 *    firmware is told to disconnect again.
 *  - late or duplicate confirmations and indications are counted in
 *    aic_sta.ignored and dropped. A success for a connection nobody waits
 *    for is undone.
 *  - a request without a confirmation, a transfer that fails, a firmware
 *    panic and a bus error all end in failed().
 *
 * More than one aic_sta may share a firmware (send through aic_share.h, one
 * client each). The first one starts and stops it; the others are secondary
 * and only add and remove an interface in between. Every indication goes to all
 * of them, and each takes what names its own interface.
 *
 * The sequences follow the vendor driver and its upstream submission
 * (Copyright (C) RivieraWaves, AICSemi).
 */
#pragma once
#include "aic_msg.h"
#include "../chip/aic_chip.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Results of the operations. */
enum {
    AIC_STA_OK = 0,
    AIC_STA_E_PARAMETER = -1,
    AIC_STA_E_STATE = -2, /* not possible in this state */
    AIC_STA_E_BUSY = -3,  /* try again after the current operation */
    AIC_STA_E_DEAD = -4   /* the firmware has failed */
};

typedef enum {
    AIC_STA_STOPPED = 0,
    AIC_STA_STARTING,
    AIC_STA_IDLE,
    AIC_STA_CONNECTING,
    AIC_STA_LINKED, /* associated; the port may still be closed */
    AIC_STA_DISCONNECTING,
    AIC_STA_STOPPING,
    AIC_STA_FAILED
} aic_sta_state;

typedef enum {
    AIC_STA_SCAN_NONE = 0,
    AIC_STA_SCAN_STARTING,
    AIC_STA_SCAN_RUNNING,
    AIC_STA_SCAN_ABORTING
} aic_sta_scan_state;

/* Why the firmware is considered lost. */
enum {
    AIC_STA_FAIL_START = 1, /* detail: the message that was refused */
    AIC_STA_FAIL_SEND,      /* detail: the message */
    AIC_STA_FAIL_TIMEOUT,   /* detail: the message */
    AIC_STA_FAIL_FIRMWARE,  /* panic or assertion; the text is logged */
    AIC_STA_FAIL_BUS
};

enum {
    AIC_STA_SCAN_OK = 0,
    AIC_STA_SCAN_ABORTED,
    AIC_STA_SCAN_TIMEOUT,
    AIC_STA_SCAN_REFUSED
};

/* Outcome of a connect. */
enum {
    AIC_STA_CONNECTED = 0,
    AIC_STA_REJECTED, /* status: IEEE 802.11 status code from the AP */
    AIC_STA_REFUSED,  /* status: AIC_CO_* from the firmware */
    AIC_STA_LOST,     /* status: IEEE 802.11 reason code */
    AIC_STA_TIMEOUT,
    AIC_STA_ABORTED,  /* by disconnect or stop */
    AIC_STA_DEAD      /* failed() follows */
};

/* Outcome of a request that was handed over to the bus. */
enum {
    AIC_STA_COMMAND_OK = 0,
    AIC_STA_COMMAND_NOT_SENT,
    AIC_STA_COMMAND_NO_ANSWER
};

enum { AIC_STA_LOG_ERROR = 0, AIC_STA_LOG_WARNING, AIC_STA_LOG_INFO };

enum {
    AIC_STA_QUEUE = 16,
    AIC_STA_QUEUE_RESERVE = 3, /* for disconnect, scan cancel and shutdown */
    AIC_STA_GROUP_KEYS = 8,
    /* The vendor driver waits 4 s for a confirmation. */
    AIC_STA_COMMAND_MS = 4000,
    AIC_STA_CONNECT_MS = 10000,
    AIC_STA_AUTH_MS = 10000,
    AIC_STA_DISCONNECT_MS = 2000,
    AIC_STA_SCAN_BASE_MS = 5000,
    AIC_STA_SCAN_CHANNEL_MS = 400,
    /* The vendor driver allows 35 ms for a cancelled scan to end. */
    AIC_STA_SCAN_ABORT_MS = 100,
    AIC_STA_MESSAGE4_MS = 500
};

typedef struct {
    aic_abi abi;
    uint8_t vendor_info; /* SET_STACK_START; 0x20 for the D80 */
    uint8_t coexistence; /* tell the firmware that Bluetooth is in use */
    uint8_t uapsd_queues;
    uint8_t skip_group_traffic;
    uint16_t listen_interval;
    aic_capabilities capabilities;
    /* RF settings are sent once per firmware load; unset ones are skipped. */
    uint8_t has_power_levels, has_power_adjust, has_power_offset;
    uint8_t has_rf_calibration;
    aic_power_levels power_levels;
    aic_power_adjust power_adjust;
    aic_power_offset power_offset;
    aic_rf_calibration rf_calibration;
    /* Set when the caller has already sent SET_STACK_START and has read the
     * address; the machine then does not ask again. */
    uint8_t has_identity;
    uint8_t has_5g;            /* only read with has_identity */
    uint8_t mac[AIC_ETH_ALEN]; /* zero: use the fused address */
    /* Set by aic_sta_config_device: the RF settings, and what has to follow each
     * AIC_MM_START_REQ, are those of chip/aic_start.h for this chip. */
    uint8_t has_chip;
    uint8_t chip, h_variant;
    uint8_t station_marker; /* see aic_put_station_info */
    uint8_t secondary;  /* needs has_identity and mac */
    uint8_t p2p_client; /* the interface joins Wi-Fi Direct groups */
} aic_sta_config;

typedef struct {
    uint8_t mac[AIC_ETH_ALEN];
    uint8_t has_5g;
    uint8_t vif;
    aic_version version;
    char firmware[64]; /* empty with has_identity */
} aic_sta_identity;

typedef struct {
    const uint16_t *frequencies; /* MHz; NULL: every usable channel */
    size_t frequency_count;
    /* No SSID: passive scan. An SSID of length 0 is the wildcard. Channels
     * that must be passive stay passive in every case. */
    const aic_ssid *ssids;
    size_t ssid_count;
    const uint8_t *bssid; /* NULL: any */
    const uint8_t *ies;   /* added to the probe requests */
    size_t ies_length;
    uint32_t dwell_us; /* 0: firmware default */
    uint8_t other_vif; /* scan with vif, another machine's interface */
    uint8_t vif;
    uint8_t no_cck; /* no 802.11b rates, as Wi-Fi Direct demands */
} aic_sta_scan_request;

typedef struct {
    aic_ssid ssid;
    const uint8_t *bssid;    /* NULL: the firmware selects */
    uint16_t frequency;      /* 0: the firmware searches */
    uint8_t auth;            /* AIC_AUTH_OPEN, _FT or _SAE */
    uint8_t pairwise_cipher; /* AIC_SUITE_NONE: open network */
    uint8_t mfp; /* management frame protection is in use, required or not */
    const uint8_t *ies; /* RSN and vendor elements of the request */
    size_t ies_length;
} aic_sta_connect_request;

typedef struct {
    int outcome;
    uint16_t status;
    const aic_connect_result *link; /* only for AIC_STA_CONNECTED */
} aic_sta_connect_report;

typedef enum {
    AIC_LINK_TRAFFIC_REQUEST, /* release frames held for a dozing peer */
    AIC_LINK_PS_CHANGE,       /* the peer dozes or wakes up */
    AIC_LINK_TX_CREDITS,
    AIC_LINK_CHANNEL_LEAVE, /* hold data of this channel context */
    AIC_LINK_CHANNEL_ENTER, /* resume; remain_on_channel: other channel */
    AIC_LINK_CSA_TRAFFIC,   /* traffic of the VIF on or off */
    AIC_LINK_CSA_FINISH,
    AIC_LINK_PACKET_LOSS,
    AIC_LINK_RSSI,
    AIC_LINK_MIC_FAILURE,
    AIC_LINK_SURVEY /* also without a link: one channel of a scan */
} aic_link_event_type;

typedef struct {
    aic_link_event_type type;
    union {
        aic_traffic_request traffic;
        aic_ps_change power;
        aic_tx_credits credits;
        uint8_t context; /* CHANNEL_LEAVE */
        aic_channel_switch channel;
        uint8_t traffic_on; /* CSA_TRAFFIC */
        uint8_t csa_status;
        aic_packet_loss loss;
        aic_rssi_event rssi;
        aic_mic_failure mic;
        aic_channel_survey survey;
    } u;
} aic_link_event;

/* Everything except send, now and set_timer may be NULL. */
typedef struct {
    /*
     * Hand one request to the bus: destination task id >> 10, source task
     * AIC_TASK_HOST. The payload is only valid during the call and may hold
     * a key. confirm is the message that answers it, or 0 when nobody waits.
     * Return 0 when the request cannot be sent.
     */
    int (*send)(void *owner, uint16_t id, uint16_t confirm,
                const uint8_t *payload, size_t length);
    uint32_t (*now)(void *owner); /* milliseconds; may wrap */
    /* Call aic_sta_on_timeout after delay_ms; replaces the previous request.
     * 0 cancels it. An expiry that comes too late or twice does no harm. */
    void (*set_timer)(void *owner, uint32_t delay_ms);

    void (*started)(void *owner, const aic_sta_identity *identity);
    void (*stopped)(void *owner);
    void (*failed)(void *owner, int reason, uint32_t detail);
    void (*scan_entry)(void *owner, const aic_scan_result *entry);
    void (*scan_done)(void *owner, int status);
    void (*connect_done)(void *owner, const aic_sta_connect_report *report);
    /* local: the caller asked for it, or the firmware failed. */
    void (*disconnected)(void *owner, uint16_t reason, int local);
    /* Run SAE with this AP, then call aic_sta_external_auth_done. */
    void (*external_auth)(void *owner, const aic_external_auth *auth);
    void (*key_done)(void *owner, uint8_t index, int pairwise, int ok);
    void (*port_done)(void *owner, int open, int ok);
    /* info is NULL when the values could not be read. */
    void (*station_info)(void *owner, const aic_station_info *info);
    void (*link_event)(void *owner, const aic_link_event *event);
    void (*log)(void *owner, int level, const char *text, uint32_t a,
                uint32_t b);
} aic_sta_ops;

typedef struct {
    uint16_t id;
    uint16_t confirm;
    uint16_t length;
    uint8_t index;    /* key index, or the port state */
    uint8_t pairwise;
    uint8_t dropped;  /* sent, but its operation is already completed */
    uint8_t payload[AIC_REQUEST_MAX];
} aic_sta_command;

/* Treat all fields as read-only; state, scan, link and port_open are useful
 * to the data path. */
typedef struct {
    const aic_sta_ops *ops;
    void *owner;
    aic_sta_config config;
    aic_sta_identity identity;
    aic_channel channels[AIC_SCAN_CHANNEL_MAX];
    size_t channel_count;

    aic_sta_state state;
    aic_sta_scan_state scan;
    uint8_t step;   /* of starting or stopping */
    uint8_t part;   /* of a step with several messages */
    uint8_t loaded; /* identity and RF settings are done */
    uint8_t vif_added;
    uint8_t stop_requested;
    int scan_result; /* to report when an aborted scan ends */
    uint32_t scan_ms;

    uint8_t connect_owed;    /* connect_done is still due */
    uint8_t disconnect_owed; /* disconnected is still due */
    uint8_t connect_sent;
    uint8_t protected_link;
    uint8_t auth;
    uint8_t auth_pending; /* external authentication is running */
    uint8_t auth_bssid[AIC_ETH_ALEN];
    uint8_t want_bssid;
    uint8_t bssid[AIC_ETH_ALEN];
    uint8_t late_disconnect; /* drop one indication that is overdue */
    int end_outcome;         /* of a connect that is being undone */
    uint16_t end_status;

    struct {
        uint8_t bssid[AIC_ETH_ALEN];
        uint8_t station, context, qos, acm;
        uint16_t association_id;
        uint32_t edca[4];
    } link; /* valid in AIC_STA_LINKED */
    uint8_t port_open;
    uint8_t pairwise_ready;
    uint8_t message4_sent;
    struct {
        uint8_t valid, hw_index;
    } group_keys[AIC_STA_GROUP_KEYS];

    aic_sta_command queue[AIC_STA_QUEUE];
    size_t queued;
    uint8_t active; /* queue[0] waits for its confirmation */
    struct {
        uint8_t armed;
        uint32_t at;
    } deadlines[4];
    uint32_t ignored; /* unexpected or malformed messages */
} aic_sta;

/*
 * Channels. The world-wide table is meant for a device that does not know
 * its country: 2.4 GHz channels 1-11 are active, 12 and 13 passive, 14 is
 * disabled, 5 GHz is passive throughout.
 */
size_t aic_channels_world(aic_channel *out, size_t capacity);

typedef struct {
    uint16_t first, last; /* centre frequencies of 20 MHz channels, MHz */
    uint8_t flags;        /* AIC_CHANNEL_* */
    int8_t max_power;     /* dBm */
} aic_channel_rule;

/*
 * Build the table for a country. The first matching rule applies; a channel
 * without a rule is disabled. No country rules are included here: this
 * repository has no regulatory database, and limits must not be guessed.
 */
size_t aic_channels_apply(aic_channel *out, size_t capacity,
                          const aic_channel_rule *rules, size_t count);
uint8_t aic_channel_number(uint16_t frequency); /* 0: unknown */

/* RF settings and capabilities of the AIC8800D80. */
void aic_sta_config_d80(aic_sta_config *config, aic_abi abi, uint8_t modes,
                        uint8_t max_width);

/* The same for every device of chip/aic_chip.h, on any bus. h_variant is that of its loader, and
 * max_width can only take something away. 0 without a device. */
int aic_sta_config_device(aic_sta_config *config, const aic_device_id *device,
                          int h_variant, uint8_t modes, uint8_t max_width);

int aic_sta_init(aic_sta *sta, const aic_sta_ops *ops, void *owner,
                 const aic_sta_config *config, const aic_channel *channels,
                 size_t channel_count);
int aic_sta_start(aic_sta *sta);
/* Also ends a scan and the connection. */
int aic_sta_stop(aic_sta *sta);
/* Only while stopped, or idle without a scan. */
int aic_sta_set_channels(aic_sta *sta, const aic_channel *channels,
                         size_t count);
int aic_sta_scan(aic_sta *sta, const aic_sta_scan_request *request);
int aic_sta_abort_scan(aic_sta *sta);
int aic_sta_connect(aic_sta *sta, const aic_sta_connect_request *request);
int aic_sta_disconnect(aic_sta *sta, uint16_t reason);
int aic_sta_external_auth_done(aic_sta *sta, uint16_t status);

/*
 * Keys. The AP discards message 4 of the handshake when it arrives encrypted,
 * so a pairwise key must not reach the firmware before message 4 has left.
 * Report every EAPOL frame with aic_sta_eapol_sent when its transmission has
 * completed. A pairwise key and all requests behind it wait for message 4, or
 * AIC_STA_MESSAGE4_MS at most. The port of a protected network does not open
 * without a pairwise key; an open network's port opens by itself.
 */
int aic_sta_add_key(aic_sta *sta, uint8_t index, int pairwise, uint8_t cipher,
                    const uint8_t *key, size_t length);
/* The firmware keeps the key until it is replaced or the link ends, as with
 * the reference drivers. */
int aic_sta_delete_key(aic_sta *sta, uint8_t index, int pairwise);
int aic_sta_open_port(aic_sta *sta, int open);
void aic_sta_eapol_sent(aic_sta *sta, const uint8_t *eapol, size_t length);
/* Message 1-4 of the pairwise handshake for an EAPOL-Key frame that starts at
 * the EAPOL version; 0 for anything else. */
int aic_eapol_message(const uint8_t *eapol, size_t length);

int aic_sta_set_power_save(aic_sta *sta, uint8_t mode);
int aic_sta_set_rssi_threshold(aic_sta *sta, int8_t threshold,
                               uint8_t hysteresis);
int aic_sta_query_station(aic_sta *sta);
/* For a peer that dozes: whether frames for it are waiting. */
int aic_sta_report_traffic(aic_sta *sta, int available, int uapsd);

/*
 * Every message from the firmware, confirmations included. A caller that
 * matches confirmations itself may report them with on_command_result
 * instead; the machine accepts each confirmation once. id is the request, and
 * confirm is NULL when only the transfer has completed.
 *
 * Pass messages on by their id alone. The destination, source and pattern of
 * a received message hold garbage and must not be checked. A confirmation may
 * arrive before the transfer of its request has been reported as complete.
 */
void aic_sta_on_event(aic_sta *sta, uint16_t id, const uint8_t *payload,
                      size_t length);
void aic_sta_on_command_result(aic_sta *sta, uint16_t id, int result,
                               const uint8_t *confirm, size_t length);
void aic_sta_on_timeout(aic_sta *sta);
void aic_sta_on_bus_error(aic_sta *sta);

#ifdef __cplusplus
}
#endif
