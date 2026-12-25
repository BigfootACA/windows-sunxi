/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AIC8800 access point: the control plane of one BSS, either a plain access
 * point or a Wi-Fi Direct group owner (which is what the Windows mobile
 * hotspot uses).
 *
 * Who does what:
 *   operating system  accepts or rejects an association, runs the WPA2 4-way
 *                     and group handshakes and the arithmetic of SAE, supplies
 *                     the keys, asks for
 *                     disconnections
 *   this code         beacon template, probe responses, open system
 *                     authentication, association responses, association
 *                     identifiers, the station table, the 802.1X port, the
 *                     order of SAE exchanges, SA Query, the
 *                     count of frames held for sleeping stations
 *   firmware          sends the beacon and updates its TIM, notices when a
 *                     station sleeps, wakes, polls or disappears, sends group
 *                     frames after the DTIM beacon, encrypts, retries,
 *                     aggregates and moves the BSS after a channel switch
 *                     announcement
 *
 * The rules of aic_sta.h apply: an event-driven machine without locks,
 * allocation or OS calls; the caller serialises all calls and does not call
 * back from a callback; one request is outstanding at a time. The firmware's
 * limit is one request for all machines together: see aic_share.h.
 *
 * What the caller can rely on:
 *  - start -> started or failed; stop -> stopped or failed; associate ->
 *    association_done; add_key -> key_done; move -> moved; query ->
 *    station_info. Exactly once, and not at all when the function returned an
 *    error. A stop during the start leaves out started.
 *  - An association_done that reports success is followed by exactly one left.
 *  - peer(present) and peer(gone) come in pairs. Between them the station
 *    index is valid for the data path.
 *  - After failed the firmware has to be loaded again.
 *
 * Messages and sequences follow the vendor driver (radxa-pkg/aic8800;
 * Copyright (C) RivieraWaves, AICSemi).
 */
#pragma once
#include "aic_msg.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Messages that only an access point needs. */
enum {
    AIC_TASK_APM = 7,
    AIC_MM_SET_EDCA_REQ = 26,
    AIC_MM_SET_EDCA_CFM = 27,
    AIC_MM_BCN_CHANGE_REQ = 63,
    AIC_MM_BCN_CHANGE_CFM = 64,
    AIC_MM_P2P_VIF_PS_CHANGE_IND = 77, /* notice of absence begins or ends */
    AIC_MM_APM_STALOSS_IND = 125,
    AIC_ME_STA_ADD_REQ = 5127,
    AIC_ME_STA_ADD_CFM = 5128,
    AIC_ME_STA_DEL_REQ = 5129,
    AIC_ME_STA_DEL_CFM = 5130,
    AIC_APM_START_REQ = 7168,
    AIC_APM_START_CFM = 7169,
    AIC_APM_STOP_REQ = 7170,
    AIC_APM_STOP_CFM = 7171,
    AIC_APM_SET_BEACON_IE_REQ = 7176,
    AIC_APM_SET_BEACON_IE_CFM = 7177
};

enum {
    AIC_APM_START_SIZE = 52,
    AIC_BEACON_MAX = 512,      /* USB and SDIO */
    AIC_BEACON_MAX_PCIE = 480,
    AIC_BEACON_CHANGE_SIZE = 12,
    AIC_CSA_COUNTERS = 2,      /* in one beacon */
    AIC_STA_ADD_SIZE = 136,
    AIC_EDCA_SIZE = 8,
    AIC_TIM_SIZE = 6,          /* the firmware fills in the bitmap */
    AIC_RATES_MAX = 12,
    AIC_HT_CAP_SIZE = 26,
    AIC_VHT_CAP_SIZE = 12
};

typedef enum {
    AIC_ROLE_STATION = 0,
    AIC_ROLE_P2P_DEVICE, /* a station without the P2P flag, as in the vendor */
    AIC_ROLE_P2P_CLIENT,
    AIC_ROLE_AP,
    AIC_ROLE_P2P_GO
} aic_role;

/* Flags of ME_STA_ADD_REQ. */
enum {
    AIC_PEER_QOS = 1,
    AIC_PEER_HT = 2,
    AIC_PEER_VHT = 4,
    AIC_PEER_MFP = 8,
    AIC_PEER_OPMODE = 16
};

typedef struct {
    uint8_t mac[AIC_ETH_ALEN];
    uint8_t rate_count;
    uint8_t rates[AIC_RATES_MAX]; /* as in the elements, basic bits included */
    uint8_t ht[AIC_HT_CAP_SIZE];  /* element bodies, valid with the flags */
    uint8_t vht[AIC_VHT_CAP_SIZE];
    uint32_t flags;
    uint16_t aid;
    uint8_t uapsd_queues;
    uint8_t max_service_period; /* 0-3 from the WMM element */
    uint8_t opmode;
    uint8_t vif;
} aic_peer_request;

typedef struct {
    aic_channel channel;
    uint8_t width; /* AIC_WIDTH_* */
    uint16_t center1;
    uint8_t vif;
    uint8_t rate_count;
    uint8_t rates[AIC_RATES_MAX]; /* basic rates */
    uint16_t beacon_length, tim_offset, beacon_interval;
    uint32_t flags; /* AIC_CONNECT_PORT_HOST, _PORT_CLEAR, _WPA */
} aic_ap_start_request;

/* Encoders and decoders with the conventions of aic_msg.h. */
size_t aic_put_interface(uint8_t *out, size_t capacity,
                         const uint8_t mac[AIC_ETH_ALEN], aic_role role);
size_t aic_beacon_limit(aic_abi abi);
/* Gives the firmware the bytes of the next beacon request. */
size_t aic_put_beacon(uint8_t *out, size_t capacity, aic_abi abi, uint8_t vif,
                      const uint8_t *beacon, size_t length);
size_t aic_put_ap_start(uint8_t *out, size_t capacity,
                        const aic_ap_start_request *request);
size_t aic_put_ap_stop(uint8_t *out, size_t capacity, uint8_t vif);
/* csa_offsets: of the counts in the announcement of a channel switch, which the
 * firmware lowers together; 0: not there. NULL without an announcement. The
 * firmware looks at the second only when there is a first. */
size_t aic_put_beacon_change(uint8_t *out, size_t capacity, uint8_t vif,
                             uint16_t length, uint16_t tim_offset,
                             const uint8_t csa_offsets[AIC_CSA_COUNTERS]);
/* queue: 0 background, 1 best effort, 2 video, 3 voice. The windows are given
 * as exponents: 4 stands for 15 slots. txop in units of 32 us. */
size_t aic_put_edca(uint8_t *out, size_t capacity, uint8_t vif, uint8_t queue,
                    uint8_t aifs, uint8_t cwmin, uint8_t cwmax,
                    uint16_t txop);
size_t aic_put_peer_add(uint8_t *out, size_t capacity,
                        const aic_peer_request *peer);
size_t aic_put_peer_delete(uint8_t *out, size_t capacity, uint8_t station);
int aic_get_ap_start(const uint8_t *in, size_t length, uint8_t *status,
                     uint8_t *context, uint8_t *group_station);
int aic_get_peer_add(const uint8_t *in, size_t length, uint8_t *status,
                     uint8_t *station, uint8_t *asleep);
int aic_get_peer_lost(const uint8_t *in, size_t length, uint8_t *vif,
                      uint8_t *station);

/* Results of the operations. */
enum {
    AIC_AP_OK = 0,
    AIC_AP_E_PARAMETER = -1,
    AIC_AP_E_STATE = -2,
    AIC_AP_E_BUSY = -3,
    AIC_AP_E_DEAD = -4
};

/* Channel selection. */
typedef struct {
    aic_channel channel;
    uint8_t width;
    uint16_t center1;
} aic_ap_channel;
/* Centre of the 20, 40 or 80 MHz channel around a 20 MHz channel, 0 if there
 * is none. 2.4 GHz: 20 MHz only, wider needs a scan for overlapping BSSs. */
uint16_t aic_channel_center(uint16_t frequency, uint8_t width);
/*
 * Checks one candidate. An access point starts transmitting by itself, so
 * passive, radar and disabled channels are refused.
 *
 * link: the channel of the station connection, NULL without one. The access
 * point then has to share it, width included. other_channel lifts that: the
 * vendor's driver lets this firmware serve several channels in turn, but
 * neither side can be reached while it serves the other.
 */
int aic_ap_choose(const aic_channel *table, size_t count, uint16_t frequency,
                  uint8_t max_width, const aic_ap_channel *link,
                  int other_channel, aic_ap_channel *result);

/* How a group is protected. TRANSITION: SAE or the pre-shared key; with WPA3
 * management frames are protected, with TRANSITION for those that can. */
enum { AIC_AP_OPEN = 0, AIC_AP_WPA2, AIC_AP_TRANSITION, AIC_AP_WPA3 };

typedef struct {
    aic_abi abi;
    uint8_t mac[AIC_ETH_ALEN]; /* not the address of another interface */
    uint8_t group_owner;       /* Wi-Fi Direct */
    uint8_t max_stations;      /* 0: AIC_AP_STATIONS */
    aic_ssid ssid;
    uint8_t hidden;
    /* 2.4 GHz: serve 802.11b. Wi-Fi Direct forbids these rates among its own
     * devices; the Windows hotspot asks for them. */
    uint8_t allow_cck;
    uint8_t protect;           /* AIC_AP_OPEN, _WPA2, _TRANSITION or _WPA3 */
    /* The caller promises that send_frame obeys aic_ap_frame.robust. Without
     * that, and without ops.sae, the two kinds of WPA3 are refused. */
    uint8_t can_protect;
    aic_ap_channel channel;
    uint16_t beacon_interval; /* TU; 0: 100 */
    uint8_t dtim_period;      /* 0: 2 */
    uint8_t modes;            /* AIC_MODE_HT, _VHT; HE is not offered */
    aic_capabilities capabilities;
    uint8_t station_marker; /* see aic_put_station_info */
} aic_ap_config;

enum {
    AIC_AP_STATIONS = 16,
    AIC_AP_GROUP_KEYS = 6, /* 1-3: data, 4 and 5: management frames */
    AIC_AP_IES = 256,
    AIC_AP_FRAME_MAX = 1024,
    AIC_AP_COMMAND_MS = 4000,
    AIC_AP_DECISION_MS = 3000, /* the operating system answers */
    AIC_AP_ANSWER_MS = 1000,   /* a frame is acknowledged */
    /* A station is told to leave until it acknowledges that. One that dozes may
     * wake only once in its listen interval, so the time follows that, between
     * these limits. */
    AIC_AP_FAREWELL_MS = 1500,
    AIC_AP_FAREWELL_MAX_MS = 3000,
    AIC_AP_FAREWELL_AGAIN_MS = 50,
    AIC_AP_MOVE_EXTRA_MS = 2000,
    AIC_AP_PROBES = 50,        /* answers per second */
    AIC_AP_GOODBYE_MS = 200,   /* the protected farewell to all has left */
    AIC_AP_SPEECH_MS = 300,    /* choose the key and send one protected frame */
    /* SAE: the body of a frame, exchanges at a time, without progress, and from
     * the acceptance to the association. The limit on exchanges is above the
     * number from which others usually ask for a token (5), so that the
     * operating system gets to do that. */
    AIC_AP_SAE_MAX = 512,
    AIC_AP_SAE_OPEN = 8,
    AIC_AP_SAE_MS = 5000,
    AIC_AP_SAE_ACCEPTED_MS = 10000,
    /* SA Query: the defaults of the standard, in time units there. */
    AIC_AP_QUERY_AGAIN_MS = 206,
    AIC_AP_QUERY_MS = 1024,
    AIC_AP_QUERIES = 5
};

typedef enum {
    AIC_AP_STOPPED = 0,
    AIC_AP_STARTING,
    AIC_AP_RUNNING,
    AIC_AP_STOPPING,
    AIC_AP_FAILED
} aic_ap_state;

typedef enum {
    AIC_PEER_FREE = 0,
    AIC_PEER_AUTHENTICATED,
    AIC_PEER_ASKED,    /* the operating system decides */
    AIC_PEER_ADDING,   /* accepted; the firmware gets to know it */
    AIC_PEER_ANSWERED, /* the response waits for its acknowledgement */
    AIC_PEER_JOINED,
    AIC_PEER_LEAVING   /* being removed */
} aic_peer_state;

/*
 * Frames for a sleeping station. [0]: normal power save, [1]: queues with
 * automatic delivery (U-APSD).
 */
typedef struct {
    uint8_t asleep;
    uint8_t told[2];     /* the firmware knows that frames wait */
    uint16_t waiting[2];
    uint16_t period[2];  /* left to send in this service period */
} aic_peer_sleep;

typedef struct {
    aic_peer_state state;
    aic_peer_request request;
    uint16_t capability;
    uint16_t listen_interval; /* beacons it may miss while it dozes */
    uint8_t reassociation;
    uint8_t known;    /* index is valid */
    uint8_t index;    /* the firmware's */
    uint8_t remove;   /* tell the firmware to forget it */
    uint8_t refused;  /* status of the response, 0: accepted */
    uint8_t announced; /* peer(present) has been reported */
    uint8_t keyed, hw_key;
    uint8_t key_state, key_cipher, key_length;
    uint8_t key[AIC_KEY_MAX];
    uint8_t port, port_set; /* wanted and present state of the port */
    uint8_t left_owed;
    uint8_t token; /* number of the frame that waits for its result */
    uint8_t armed;
    uint32_t deadline;
    uint8_t unheard; /* leaving, and has to be told again */
    uint16_t farewell_reason;
    uint32_t farewell_end;
    uint32_t seen; /* time of the authentication */
    uint8_t by_sae;  /* associated with SAE, not with the pre-shared key */
    uint8_t proven;  /* the operating system has accepted its SAE */
    struct {
        uint8_t open;  /* under way, or done and waits for its association */
        uint8_t heard; /* the confirm of the station */
        uint8_t said;  /* ours */
        uint8_t accepted; /* by the operating system */
        uint16_t commit_length; /* of ours in response; our confirm follows */
        uint16_t length;        /* of both */
        uint32_t commit;        /* checksum of the last one of the station */
        uint32_t deadline;
    } sae;
    struct {
        uint8_t state; /* asking, or gone: it has not answered */
        uint8_t count;
        uint32_t again, end;
    } sa_query;
    uint8_t say;           /* protected frames that are due */
    uint16_t say_number[2]; /* of our SA Query request and response */
    aic_peer_sleep sleep;
    uint16_t response_length;
    uint8_t response[(size_t)AIC_BEACON_MAX + AIC_AP_IES];
} aic_ap_station;

typedef struct {
    uint8_t vif;
    uint8_t station; /* 0xff: none */
    uint8_t no_cck;  /* AIC_TXD_MGMT_NO_CCK */
    uint8_t robust;  /* it has to be encrypted (aic_tx_shield), or signed if it
                      * is for everybody (AIC_TXD_MGMT_ROBUST) */
    uint32_t token;  /* 0: nobody waits; otherwise aic_ap_on_sent is due */
    const uint8_t *frame; /* 802.11 header included; valid during the call */
    size_t length;
} aic_ap_frame;

typedef struct {
    const uint8_t *mac;
    uint8_t ok;     /* accepted by us and acknowledged by the station */
    uint16_t status; /* of the response; 0 with !ok: no acknowledgement */
    uint8_t reassociation;
    uint8_t station;
    uint8_t qos, ht, vht;
    const uint8_t *response; /* whole frame, NULL if none was sent */
    size_t response_length;
    const uint8_t *beacon;   /* body: from the timestamp on, TIM included */
    size_t beacon_length;
    uint8_t sae; /* SAE; otherwise the pre-shared key, or open */
    uint8_t mfp; /* its management frames are protected */
} aic_ap_association;

typedef struct {
    uint8_t station;
    uint8_t group;  /* the entry for broadcast and multicast */
    const uint8_t *mac; /* NULL for the group */
    uint8_t qos;
    uint8_t asleep; /* already sleeping when it was added */
} aic_ap_peer;

enum { AIC_AP_BEACON_IES = 0, AIC_AP_PROBE_IES = 1 };
enum { AIC_AP_FAIL_SEND = 1, AIC_AP_FAIL_TIMEOUT, AIC_AP_FAIL_BUS };

/* Everything except send, now, set_timer and send_frame may be NULL. */
typedef struct {
    int (*send)(void *owner, uint16_t id, uint16_t confirm,
                const uint8_t *payload, size_t length); /* as in aic_sta_ops */
    uint32_t (*now)(void *owner);
    void (*set_timer)(void *owner, uint32_t delay_ms); /* 0: cancel */
    /* 0: not sent. */
    int (*send_frame)(void *owner, const aic_ap_frame *frame);
    /* The firmware takes the key for our protected frame to one station from a
     * place that all stations share, and it fills that place when it sends an
     * EAPOL frame to a station whose port is closed. So: send one that the
     * station ignores; its port is closed already. aic_ap_on_sent is due with
     * token. 0: not sent. NULL: every frame gets the right key by itself. */
    int (*choose_key)(void *owner, uint8_t station, const uint8_t *mac,
                      uint32_t token);

    /* status: AIC_CO_*, 0 on success. On failure the machine is stopped. */
    void (*started)(void *owner, int status);
    void (*stopped)(void *owner);
    void (*failed)(void *owner, int reason, uint32_t detail);
    void (*peer)(void *owner, const aic_ap_peer *peer, int present);
    /* Answer with aic_ap_associate. frame is the whole request. */
    void (*association_request)(void *owner, const uint8_t *mac,
                                int reassociation, const uint8_t *frame,
                                size_t length);
    void (*association_done)(void *owner, const aic_ap_association *result);
    void (*left)(void *owner, const uint8_t *mac, uint16_t reason, int local);
    void (*key_done)(void *owner, const uint8_t *mac, uint8_t index, int ok);
    void (*moved)(void *owner, int ok); /* !ok: stop the access point */
    /* An action frame from anybody, header included. */
    void (*action)(void *owner, const uint8_t *frame, size_t length);
    /* The station sleeps (hold its frames) or is awake (send them all). */
    void (*sleeping)(void *owner, uint8_t station, int asleep);
    /* Send this many held frames now, each after aic_ap_take. 0: stop. */
    void (*release)(void *owner, uint8_t station, int uapsd, unsigned count);
    /* The radio leaves or returns to our channel: hold everything or not. */
    void (*on_channel)(void *owner, int on);
    /* What the firmware sends (AIC_AP_BEACON_IES) or this code answers
     * (AIC_AP_PROBE_IES) from now on, header included and only when it has
     * changed; for a log, so without addresses and names: see
     * aic_ap_hide_names. The firmware adds the sequence number, the time, the
     * bitmap of the TIM and for a group owner that is absent at times a P2P
     * element. Valid during the call. */
    void (*on_air)(void *owner, int which, const uint8_t *frame,
                   size_t length);
    /* The answer to aic_ap_query. info: NULL when the station has left, the
     * access point has ended or the answer is malformed; otherwise valid
     * during the call. The counters of the firmware for USB run on: it does
     * not clear them when it is asked, and tx_failed is always 0 there. */
    void (*station_info)(void *owner, uint8_t station,
                         const aic_station_info *info);
    /* An authentication frame of a station that wants SAE: a commit
     * (transaction 1) or a confirm (2) for the operating system, from the
     * algorithm number on, valid during the call. We answer repetitions.
     * Later: aic_ap_sae_send and aic_ap_sae_done. */
    void (*sae)(void *owner, const uint8_t *mac, uint16_t transaction,
                const uint8_t *body, size_t length);
    /* That exchange has ended: too slow, begun again by the station (the new
     * commit follows at once), no association, or the end of the access point.
     * Not after a refusal by the caller, nor when association_request comes. */
    void (*sae_ended)(void *owner, const uint8_t *mac);
} aic_ap_ops;

/* Treat all fields as read-only. */
typedef struct {
    const aic_ap_ops *ops;
    void *owner;
    aic_ap_config config;
    aic_ap_state state;
    uint8_t step;
    uint8_t stop_requested;
    uint8_t vif, vif_added, on_air;
    uint8_t context, group_station;
    uint8_t start_failed;
    int start_status;
    aic_ap_station stations[AIC_AP_STATIONS];
    aic_peer_sleep group_sleep;
    uint8_t early_sleep[AIC_STATION_MAX]; /* while a station is added */
    struct {
        uint8_t pending, cipher, length;
        uint8_t valid, hw_index;
        uint8_t key[AIC_KEY_MAX];
    } group_keys[AIC_AP_GROUP_KEYS];
    struct {
        uint8_t kind, slot, detail;
        uint16_t id, confirm;
        uint32_t deadline;
    } active;
    uint8_t beacon_due; /* 2: template, 1: activate */
    uint8_t non_erp, non_ht, long_slot; /* what the stations need */
    struct {
        uint8_t state, count;
        uint8_t plain; /* a beacon without counts is due after the last move */
        uint8_t offsets[AIC_CSA_COUNTERS]; /* of the counts */
        aic_ap_channel target;
        uint32_t deadline;
    } move;
    struct {
        uint8_t state, station;
    } query;
    uint8_t current_context, csa_hold, absent, on_channel;
    uint32_t probe_window;
    uint32_t probe_count;
    uint32_t shown[2]; /* checksums of what on_air has reported */
    uint32_t probes;   /* probe requests heard since the start */
    uint32_t answers;  /* probe responses handed over for sending */
    uint16_t beacon_length, tim_offset;
    uint8_t beacon[AIC_BEACON_MAX];
    uint16_t ies_length[2];
    uint8_t ies[2][AIC_AP_IES];
    uint8_t scratch[AIC_AP_FRAME_MAX];
    uint32_t ignored; /* messages nobody waits for, or malformed */
    uint32_t dropped; /* frames that are malformed or not expected */
    uint32_t forged;  /* unprotected ones that had to be protected */
    uint16_t query_number; /* of the next SA Query */
    struct {
        uint8_t waits, number;
        uint32_t deadline;
    } goodbye; /* the last frame to all, before their key goes */
    /* One station at a time gets protected frames, see choose_key. */
    struct {
        uint8_t slot; /* + 1; 0: nobody */
        uint8_t step, what;
        uint32_t deadline;
    } speech;
} aic_ap;

int aic_ap_init(aic_ap *ap, const aic_ap_ops *ops, void *owner,
                const aic_ap_config *config);
/* Only while stopped. */
int aic_ap_configure(aic_ap *ap, const aic_ap_config *config);
/* The firmware must be running (aic_sta has reached started). */
int aic_ap_start(aic_ap *ap);
/* Sends a broadcast deauthentication first. */
int aic_ap_stop(aic_ap *ap);
/* More elements for the beacon or the probe response, in any state. Refused
 * when they are malformed or the beacon gets too long. Left out on the air:
 * elements that this code writes itself, such as RSN or WMM, and without
 * group_owner those of Wi-Fi Direct. */
int aic_ap_set_ies(aic_ap *ap, int which, const uint8_t *ies, size_t length);
/* Overwrites addresses and names in a beacon or probe response and keeps all
 * lengths. */
void aic_ap_hide_names(uint8_t *frame, size_t length);
/* status: IEEE 802.11 status code, 0 accepts. ies: more elements for the
 * response. */
int aic_ap_associate(aic_ap *ap, const uint8_t mac[AIC_ETH_ALEN],
                     uint16_t status, const uint8_t *ies, size_t length);
/* mac: a station, or the broadcast address for all. */
int aic_ap_disconnect(aic_ap *ap, const uint8_t mac[AIC_ETH_ALEN],
                      uint16_t reason);
/*
 * mac NULL: a group key; index 1-3 with CCMP, or 4 and 5 with BIP-CMAC-128 for
 * management frames (IGTK), those only in a group with WPA3. Several may wait
 * at a time, one for each index. A pairwise key also opens the port once
 * the firmware has it. The operating system hands out the key after message 4
 * has arrived, so nothing of the handshake is left to be sent.
 */
int aic_ap_add_key(aic_ap *ap, const uint8_t *mac, uint8_t index,
                   uint8_t cipher, const uint8_t *key, size_t length);
/*
 * SAE, after ops.sae. The operating system does the arithmetic and gives the
 * verdict; this code keeps the exchange, repeats what the station has missed
 * and lets only those associate with SAE who have finished one.
 * AIC_AP_E_STATE: there is no such exchange (any more).
 *
 * aic_ap_sae_send: our commit or confirm, from the algorithm number on, sent at
 * once and in the order of the calls. With a status other than 0 and 126 (hash
 * to element) it is a refusal, which ends the exchange.
 *
 * aic_ap_sae_done: 0 accepts. Any other status refuses: the station is told and
 * the exchange forgotten. It may come after association_request, since the
 * station may be faster than the verdict: then one that is refused has to
 * leave, unless it already has its pairwise key or that is on its way.
 */
int aic_ap_sae_send(aic_ap *ap, const uint8_t mac[AIC_ETH_ALEN],
                    const uint8_t *body, size_t length);
int aic_ap_sae_done(aic_ap *ap, const uint8_t mac[AIC_ETH_ALEN],
                    uint16_t status);
/* Announces the new channel for count beacons, then moves there. Right behind
 * another move it is kept until the firmware has confirmed a beacon without the
 * counts of that one. AIC_AP_E_BUSY: another one is kept or under way. */
int aic_ap_move(aic_ap *ap, const aic_ap_channel *channel, uint8_t count);
/* Asks the firmware about a station that peer has reported: rate, signal and
 * acknowledgements. One question at a time, behind all other requests. */
int aic_ap_query(aic_ap *ap, uint8_t station);

/*
 * Data path. aic_ap_queue: call it once for every data frame, with the
 * station's index or the group entry; 1 means send it now, 0 means hold it
 * until sleeping or release asks for it. aic_ap_take: call it for each frame
 * that release asks for; returns the AIC_TXD_* flags of its descriptor. A group
 * frame that was held goes to the DTIM queue (aic_tx_route.group_delay).
 * aic_ap_drop: held frames were thrown away.
 */
int aic_ap_queue(aic_ap *ap, uint8_t station, uint8_t tid);
uint16_t aic_ap_take(aic_ap *ap, uint8_t station, uint8_t tid);
void aic_ap_drop(aic_ap *ap, uint8_t station, uint8_t tid, unsigned count);
const aic_ap_station *aic_ap_find(const aic_ap *ap,
                                  const uint8_t mac[AIC_ETH_ALEN]);

/* Received management frames of this interface, header included. */
void aic_ap_on_frame(aic_ap *ap, const uint8_t *frame, size_t length);
/* A data frame from an address that is not associated. */
void aic_ap_on_stray(aic_ap *ap, const uint8_t mac[AIC_ETH_ALEN]);
void aic_ap_on_sent(aic_ap *ap, uint32_t token, int acknowledged);
/* All messages from the firmware may be passed: those for other interfaces
 * are recognised and left alone. Confirmations only when they are ours. */
void aic_ap_on_event(aic_ap *ap, uint16_t id, const uint8_t *payload,
                     size_t length);
void aic_ap_on_timeout(aic_ap *ap);
void aic_ap_on_bus_error(aic_ap *ap);

#ifdef __cplusplus
}
#endif
