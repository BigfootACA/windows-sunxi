/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AIC8800 Wi-Fi Direct: the device role, that is everything outside a group.
 *
 * Roles:
 *   device        this file: a firmware interface of its own (type station)
 *                 that listens on a channel and exchanges action frames
 *   group owner   an access point; not in this file
 *   client        an ordinary connection of aic_sta.h on an interface that was
 *                 added with the P2P flag
 *
 * The operating system runs the negotiation: it decides which action frame is
 * sent and what it says. This code finds the time and the channel for it,
 * repeats it until the other side acknowledges, and writes and reads the P2P
 * elements. Searching is an ordinary scan and belongs to aic_sta; discovery
 * here only alternates it with listening.
 *
 * The rules of aic_sta.h apply (serialised calls, no calls from callbacks, no
 * allocation). The firmware takes one request at a time from all machines
 * together: see aic_share.h.
 *
 * Messages and sequences follow the vendor driver (radxa-pkg/aic8800;
 * Copyright (C) RivieraWaves, AICSemi).
 */
#pragma once
#include "aic_msg.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    AIC_MM_REMAIN_ON_CHANNEL_REQ = 70,
    AIC_MM_REMAIN_ON_CHANNEL_CFM = 71,
    AIC_MM_REMAIN_ON_CHANNEL_EXP_IND = 72,
    AIC_MM_SET_P2P_NOA_REQ = 81,
    AIC_MM_SET_P2P_OPPPS_REQ = 82,
    AIC_MM_SET_P2P_NOA_CFM = 83,
    AIC_MM_SET_P2P_OPPPS_CFM = 84,
    AIC_MM_P2P_NOA_UPD_IND = 85
};

enum {
    AIC_REMAIN_SIZE = 20, /* USB and SDIO */
    AIC_REMAIN_SIZE_PCIE = 16,
    AIC_NOA_SIZE = 16,
    AIC_OPPPS_SIZE = 2
};

typedef struct {
    uint8_t vif, instance, type, count;
    uint32_t duration_us, interval_us, start;
} aic_noa_update;

/* Encoders and decoders with the conventions of aic_msg.h. */
size_t aic_put_remain(uint8_t *out, size_t capacity, aic_abi abi, uint8_t vif,
                      const aic_channel *channel, uint32_t duration_ms);
size_t aic_put_remain_cancel(uint8_t *out, size_t capacity, aic_abi abi);
/*
 * Notice of absence of a group owner: count absences (255: endless, 0: end)
 * of duration out of every interval, both in TU. The vendor's driver sends it
 * from a debug file only.
 */
size_t aic_put_noa(uint8_t *out, size_t capacity, uint8_t vif, uint8_t count,
                   uint16_t interval, uint16_t duration, int dynamic);
/* Opportunistic power save; window in TU, 0: off. */
size_t aic_put_oppps(uint8_t *out, size_t capacity, uint8_t vif,
                     uint8_t window);
int aic_get_remain(const uint8_t *in, size_t length, uint8_t *status);
int aic_get_remain_expired(const uint8_t *in, size_t length, uint8_t *vif);
int aic_get_noa_update(const uint8_t *in, size_t length,
                       aic_noa_update *update);

/* What the firmware's feature word (aic_version.features) says. The vendor's
 * trees number the bits differently, and no code of theirs reads these two. */
enum { AIC_FEATURE_P2P = 1, AIC_FEATURE_P2P_GO = 2 };
int aic_p2p_features(aic_abi abi, uint32_t features);

/* ------------------------------------------------------------ elements --- */

/* P2P attributes; bit numbers in aic_p2p_info.present. */
enum {
    AIC_P2P_STATUS = 0,
    AIC_P2P_MINOR_REASON = 1,
    AIC_P2P_CAPABILITY = 2,
    AIC_P2P_DEVICE_ID = 3,
    AIC_P2P_GO_INTENT = 4,
    AIC_P2P_CONFIG_TIMEOUT = 5,
    AIC_P2P_LISTEN_CHANNEL = 6,
    AIC_P2P_GROUP_BSSID = 7,
    AIC_P2P_LISTEN_TIMING = 8,
    AIC_P2P_INTERFACE_ADDRESS = 9,
    AIC_P2P_CHANNEL_LIST = 11,
    AIC_P2P_DEVICE_INFO = 13,
    AIC_P2P_GROUP_ID = 15,
    AIC_P2P_OPERATING_CHANNEL = 17,
    AIC_P2P_INVITATION_FLAGS = 18
};

/* Public action frames. */
enum {
    AIC_P2P_GO_REQUEST = 0,
    AIC_P2P_GO_RESPONSE = 1,
    AIC_P2P_GO_CONFIRMATION = 2,
    AIC_P2P_INVITATION_REQUEST = 3,
    AIC_P2P_INVITATION_RESPONSE = 4,
    AIC_P2P_DISCOVERABILITY_REQUEST = 5,
    AIC_P2P_DISCOVERABILITY_RESPONSE = 6,
    AIC_P2P_PROVISION_REQUEST = 7,
    AIC_P2P_PROVISION_RESPONSE = 8
};

typedef struct {
    uint8_t country[3];
    uint8_t operating_class;
    uint8_t number;
} aic_p2p_channel;

/* Pointers belong to the caller when writing; after reading they point into
 * the scratch buffer. */
typedef struct {
    uint32_t present;
    uint8_t subtype; /* of an action frame */
    uint8_t dialog_token;
    uint8_t status;
    uint8_t minor_reason;
    uint8_t device_capability, group_capability;
    uint8_t device_id[AIC_ETH_ALEN];
    uint8_t go_intent; /* 0-15 */
    uint8_t tie_breaker;
    uint8_t go_timeout, client_timeout; /* 10 ms */
    aic_p2p_channel listen, operating;
    uint8_t group_bssid[AIC_ETH_ALEN];
    uint16_t listen_period, listen_interval; /* ms */
    uint8_t interface_address[AIC_ETH_ALEN];
    const uint8_t *channel_list; /* country string and entries */
    uint16_t channel_list_length;
    struct {
        uint8_t address[AIC_ETH_ALEN];
        uint16_t config_methods;
        uint8_t type[8];
        const uint8_t *secondary_types; /* eight bytes each */
        uint8_t secondary_count;
        const uint8_t *name;
        uint8_t name_length;
    } device;
    struct {
        uint8_t address[AIC_ETH_ALEN];
        aic_ssid ssid;
    } group;
    uint8_t invitation_flags;
} aic_p2p_info;

/* Writes the attributes in present as one or more P2P elements. */
size_t aic_p2p_put_elements(uint8_t *out, size_t capacity,
                            const aic_p2p_info *info);
/* The body of a public action frame: category, P2P elements, then ies (the
 * WSC element and others). 0 also when an attribute is missing that this
 * frame must have. */
size_t aic_p2p_put_action(uint8_t *out, size_t capacity,
                          const aic_p2p_info *info, const uint8_t *ies,
                          size_t length);
/* 1: at least one P2P element, all well formed. scratch holds the attributes
 * of all elements joined; length bytes are always enough. */
int aic_p2p_get_elements(aic_p2p_info *info, const uint8_t *ies, size_t length,
                         uint8_t *scratch, size_t capacity);
/* body: from the category on. ies: what follows the fixed fields. */
int aic_p2p_get_action(aic_p2p_info *info, const uint8_t *body, size_t length,
                       const uint8_t **ies, size_t *ies_length,
                       uint8_t *scratch, size_t capacity);

/* What a list of elements has for Wi-Fi Direct. Without the WSC element,
 * others may answer a search but do not take the sender for a device. */
enum {
    AIC_P2P_HAS_NAME = 0x01, /* the SSID is "DIRECT-": a device, no group */
    AIC_P2P_HAS_WSC = 0x02,
    AIC_P2P_HAS_P2P = 0x04,
    AIC_P2P_HAS_CAPABILITY = 0x08,
    AIC_P2P_HAS_LISTEN = 0x10,
    AIC_P2P_HAS_DEVICE = 0x20, /* device information or device ID */
    AIC_P2P_HAS_DAMAGE = 0x80  /* cut off; the rest is about what came before */
};
unsigned aic_p2p_look(const uint8_t *ies, size_t length);
/*
 * Copies ies to out and adds the attributes of ours that ies does not have; a
 * receiver joins the P2P elements. ies may be out. Returns the length, 0 when
 * there is no room or ies is damaged.
 */
size_t aic_p2p_complete(uint8_t *out, size_t capacity, const uint8_t *ies,
                        size_t length, const aic_p2p_info *ours);

/* ------------------------------------------------------------- machine --- */

enum {
    AIC_P2P_OK = 0,
    AIC_P2P_E_PARAMETER = -1,
    AIC_P2P_E_STATE = -2, /* not possible now */
    AIC_P2P_E_BUSY = -3,  /* one of these is running already */
    AIC_P2P_E_DEAD = -4   /* failed: initialise again */
};

/* A management frame for the data path. */
typedef struct {
    uint8_t vif;
    uint8_t station;      /* 0xff: none */
    uint8_t no_cck;       /* AIC_TXD_MGMT_NO_CCK */
    /* 0: nobody waits; otherwise aic_p2p_on_sent is due. A probe response has
     * one as well, but its result is only counted. */
    uint32_t token;
    const uint8_t *frame; /* with the 802.11 header; valid during the call */
    size_t length;
    uint8_t robust; /* as in aic_ap_frame, for these only */
} aic_p2p_frame;

enum {
    AIC_P2P_ACTION_MAX = 1024,
    AIC_P2P_IES_MAX = 512,
    AIC_P2P_SEARCH_MAX = AIC_SCAN_CHANNEL_MAX,
    AIC_P2P_COMMAND_MS = 4000,
    /* The vendor's limits for one stay on a channel. Its driver turns every
     * stay below 100 ms into one of 200 ms. */
    AIC_P2P_STAY_MIN_MS = 100,
    AIC_P2P_STAY_SHORT_MS = 200,
    AIC_P2P_STAY_MAX_MS = 500,
    AIC_P2P_STAY_EXTRA_MS = 1000, /* until an end that is not reported */
    AIC_P2P_CANCEL_MS = 200,
    AIC_P2P_RESULT_MS = 300, /* a frame's result */
    AIC_P2P_FIND_MAX_MS = 60000,
    AIC_P2P_REPEAT_MS = 30,
    AIC_P2P_REFUSED_MS = 100 /* before asking for the channel again */
};

typedef enum {
    AIC_P2P_STOPPED = 0,
    AIC_P2P_STARTING,
    AIC_P2P_READY,
    AIC_P2P_STOPPING,
    AIC_P2P_FAILED
} aic_p2p_state;

typedef enum {
    AIC_STAY_NONE = 0,
    AIC_STAY_REQUESTED,
    AIC_STAY_SWITCHING, /* accepted; the radio is not there yet */
    AIC_STAY_ON,
    AIC_STAY_ENDING
} aic_stay_state;

enum { AIC_P2P_SENT = 0, AIC_P2P_NOT_SENT, AIC_P2P_ABORTED };
enum { AIC_P2P_FAIL_SEND = 1, AIC_P2P_FAIL_TIMEOUT, AIC_P2P_FAIL_BUS };

/* What a stay on a channel is for, and how it ended. */
enum { AIC_P2P_FOR_FRAME = 0, AIC_P2P_FOR_DISCOVERY, AIC_P2P_FOR_AVAILABILITY };
enum {
    AIC_P2P_STAY_BEGINS = 0, /* the radio is there */
    AIC_P2P_STAY_ENDED,      /* reported by the firmware */
    AIC_P2P_STAY_CANCELLED,  /* by us, before its time */
    AIC_P2P_STAY_REFUSED,    /* by the firmware; see status */
    AIC_P2P_STAY_FORGOTTEN,  /* no end was reported */
    AIC_P2P_STAY_LOST        /* the machine has failed */
};

/* One stay, for the log. No addresses. */
typedef struct {
    uint8_t event;
    uint8_t purpose;
    uint8_t there;   /* the radio got there */
    uint8_t implied; /* a frame showed it, not the firmware's message */
    uint8_t status;  /* of the confirmation */
    uint8_t context, vif; /* of the channel switch message */
    uint16_t frequency;
    uint32_t asked_ms;
    uint32_t wait_ms; /* from the request until the radio was there */
    uint32_t on_ms;   /* and from then on */
    /* Probe requests for Wi-Fi Direct devices. */
    uint32_t probes;
    uint32_t mute;      /* of these: no elements for an answer are set */
    uint32_t unsuited;  /* damaged, without P2P element, for another device */
    uint32_t answers;   /* handed to send_frame, which took them */
    uint32_t not_taken; /* it did not */
    uint32_t acknowledged, unacknowledged; /* as far as reported in time */
    uint32_t outside; /* heard since the last stay, when nobody listened */
} aic_p2p_stay_report;

typedef struct {
    aic_abi abi;
    uint8_t mac[AIC_ETH_ALEN]; /* the P2P device address */
    uint16_t listen_frequency; /* 2412, 2437 or 2462 */
    aic_channel channels[AIC_SCAN_CHANNEL_MAX];
    size_t channel_count;
} aic_p2p_config;

/*
 * A round is the find phase and then the scan phase of the specification, each
 * if wanted. The find phase searches on the social channels and listens in
 * turns: a device that does the same is on a given channel for a fraction of
 * the time only, so a single visit mostly misses it. It comes first because
 * devices are found there; the scan is for groups.
 */
typedef struct {
    uint16_t frequencies[AIC_P2P_SEARCH_MAX]; /* of the scan phase */
    size_t frequency_count; /* 0: none; needs find_ms then */
    uint8_t rounds; /* 0: until aborted */
    uint32_t pause_ms;
    uint8_t listen; /* be found, too: after each search */
    /* 0: no find phase. The last turn may exceed it. */
    uint32_t find_ms;
} aic_p2p_discovery;

/* Everything from started on may be NULL. */
typedef struct {
    int (*send)(void *owner, uint16_t id, uint16_t confirm,
                const uint8_t *payload, size_t length); /* as in aic_sta_ops */
    uint32_t (*now)(void *owner);
    void (*set_timer)(void *owner, uint32_t delay_ms); /* 0: cancel */
    int (*send_frame)(void *owner, const aic_p2p_frame *frame);
    uint32_t (*random)(void *owner);
    /* Scan for the SSID "DIRECT-" without 802.11b rates, then call
     * aic_p2p_search_done. 0: not possible now. The channels are the three
     * social ones in the find phase and those of the discovery otherwise. */
    int (*search)(void *owner, const uint16_t *frequencies, size_t count);

    void (*started)(void *owner, int ok); /* !ok: stopped again */
    void (*stopped)(void *owner);
    void (*failed)(void *owner, int reason, uint32_t detail);
    void (*sent)(void *owner, int result);
    void (*discovered)(void *owner, int aborted);
    void (*action)(void *owner, uint16_t frequency, const uint8_t *frame,
                   size_t length);
    /* Twice for a stay, once if the radio never got there. */
    void (*stay)(void *owner, const aic_p2p_stay_report *report);
} aic_p2p_ops;

/* Treat all fields as read-only. */
typedef struct {
    const aic_p2p_ops *ops;
    void *owner;
    aic_p2p_config config;
    aic_p2p_state state;
    uint8_t vif, vif_added, stop_requested;
    struct {
        uint8_t kind;
        uint16_t id, confirm;
        uint32_t deadline;
    } active;
    struct {
        aic_stay_state state;
        uint8_t answers; /* probe responses sent during this stay */
        uint32_t duration;
        uint32_t until; /* time; nothing is sent later, even if no end was
                         * reported */
        uint8_t purpose;
        uint16_t frequency;
        uint32_t deadline;
        uint8_t number, cancelled;
        uint32_t requested_at, began_at;
        aic_p2p_stay_report report;
    } stay;
    uint32_t outside;
    uint32_t retry_at; /* the firmware refused a stay */
    uint8_t retry;
    struct {
        uint8_t state;
        uint8_t token;
        uint16_t frequency, length;
        uint32_t dwell_ms;
        uint32_t give_up; /* time */
        uint32_t next;    /* time of the next step */
        uint8_t frame[24 + AIC_P2P_ACTION_MAX];
    } job;
    struct {
        uint8_t state;
        uint8_t searching; /* a scan has the radio, wanted or not */
        uint8_t round;
        uint8_t scan_phase, find_running;
        uint32_t next;
        uint32_t find_until;
        uint32_t finds, scans; /* searches of each phase, for the log */
        aic_p2p_discovery what;
    } discovery;
    struct {
        uint8_t on;
        uint32_t cycle_ms, listen_ms;
        uint32_t next;
    } availability;
    uint16_t ies_length;
    uint8_t ies[AIC_P2P_IES_MAX];
    uint8_t scratch[AIC_P2P_ACTION_MAX];
    uint32_t ignored, dropped;
} aic_p2p;

int aic_p2p_init(aic_p2p *p2p, const aic_p2p_ops *ops, void *owner,
                 const aic_p2p_config *config);
int aic_p2p_start(aic_p2p *p2p);
int aic_p2p_stop(aic_p2p *p2p);
/* Elements of the probe responses while listening: WSC and P2P. None: probe
 * requests are not answered. */
int aic_p2p_set_ies(aic_p2p *p2p, const uint8_t *ies, size_t length);
/*
 * Sends one action frame; body starts at the category. The frame is repeated
 * until it is acknowledged or timeout_ms has passed. After that the radio
 * stays on the channel for dwell_ms, to hear the answer. One at a time.
 */
int aic_p2p_send(aic_p2p *p2p, uint16_t frequency,
                 const uint8_t mac[AIC_ETH_ALEN], const uint8_t *body,
                 size_t length, uint32_t timeout_ms, uint32_t dwell_ms);
int aic_p2p_discover(aic_p2p *p2p, const aic_p2p_discovery *what);
/* discovered follows, unless nothing was running. */
int aic_p2p_abort_discovery(aic_p2p *p2p);
/* A scan of the search callback has ended, whatever its result and even when
 * the discovery has been aborted: until then no channel is asked for. */
void aic_p2p_search_done(aic_p2p *p2p);
/* Listen for listen_ms out of every cycle_ms, 0: never. */
int aic_p2p_set_availability(aic_p2p *p2p, uint32_t cycle_ms,
                             uint32_t listen_ms);

void aic_p2p_on_frame(aic_p2p *p2p, uint16_t frequency, const uint8_t *frame,
                      size_t length);
void aic_p2p_on_sent(aic_p2p *p2p, uint32_t token, int acknowledged);
void aic_p2p_on_event(aic_p2p *p2p, uint16_t id, const uint8_t *payload,
                      size_t length);
void aic_p2p_on_timeout(aic_p2p *p2p);
void aic_p2p_on_bus_error(aic_p2p *p2p);

#ifdef __cplusplus
}
#endif
